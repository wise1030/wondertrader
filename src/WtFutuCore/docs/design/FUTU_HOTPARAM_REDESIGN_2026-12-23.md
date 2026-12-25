# WtFutuCore 热参数方案终稿（UI 主导型 · 单一命令执行内核 + 自管快照持久化）

- **日期**：2026-12-23
- **状态**：已拍板并上线终版（2026-12-23；**文末实施记录为最终口径**——正文早稿中的 yaml 种子导入、过渡期 `legacyFileWatcher` 开关、shmem 回退等过渡建议已在后续「原方案彻底下线」轮全部删除实现，不再保留任何双轨回退开关）
- **一句话方案**：**热参运行期不再使用 YAML 文件做热更（退役文件 watcher 与 `sync_param` 共享内存输入），常规修改全部走 FutuConsole UI（命令通道）；持久化由策略进程自己写本地 JSON 快照（与 UI 进程死活无关）；重启从该 JSON 快照恢复；本地 CLI 与“文件导入”作为共用同一执行器的应急后备入口（被动触发、不轮询）。**

---

## 一、核心判断：为什么“UI 主导”比“yaml + UI 并存”更合理

前几版方案之所以越讨论越复杂，根本原因不在存储格式，而在于**热参有两个地位对等的写入口**（人改 yaml 文件 + UI 改内存）。为了协调这两个入口，被迫引入了 `ui_overrides` 覆盖表、`yaml_value_at_set` 比较、`resumeOverrides` 开关、“文件删行算不算删除覆盖”等一整套规则 —— 这正是维护性差的根源。

如果**运行期常规热参只走命令入口（UI 为主）**，模型立刻变得极其干净：

- **一个权威状态**：策略内存中的当前生效参数（`cur`）；
- **一个写者执行器**：策略 `_cb_mtx` 内的 `executeBatch()`（所有修改请求——无论来自 UI 还是 CLI 后备——都变成同一种参数设置命令进这里执行）；
- **一份持久化快照**：由策略进程自己写的 JSON 快照文件（记录当前全部生效热参值与版本号），**只从内存往磁盘单向写，从不回读用于运行期同步**；
- **UI 只是最上层的图形客户端，不是权威存储**：
  - UI 进程挂了、重启了、甚至根本不开 UI，**策略照常按内存里的参数报价，重启后照常从本地 JSON 快照恢复参数**；
  - 这与“UI 进程存数据库、策略重启去 UI 拉参数”是完全不同的架构（那种做法让交易核心依赖展示层，坚决不能采用）。

> **关键概念区分**：
> - **不健康的是“多个权威数据源并存”**（yaml 一份、UI 覆盖表一份，需要合并优先级）；
> - **健康且稳健的是“一个权威状态 + 一个执行器 + 多个薄客户端”**。UI 是主客户端（80%~95% 操作走它），本地 CLI 和“导入文件”是备用客户端（应急或批量投产时用），它们地位相同、都是往同一个 `executeBatch` 发命令，**按到达执行器的先后顺序串行执行，没有双数据源合并问题**。

---

## 二、“完全以 UI 为唯一入口、连后备都不要”的优缺点评估

| 方面 | 收益（为什么吸引人） | 风险（为什么不能做得太极端） |
|---|---|---|
| **操作体验** | 中文表单、单位与范围提示、当前值/基线值对比、套参下拉、二次确认；不用 SSH 登录服务器改文件 | 若浏览器/端口/安全组异常（如本次 8003 未放行事件），盘中急需避险调参时**入口被堵死** → 需保留**不经 Web 页面的本地 CLI**（直连策略桥）作逃生门 |
| **即时性与事务** | 命令直达策略执行器，毫秒~百毫秒返回 ack（含 `version` 与逐键 old→new），成组参数整批原子生效；支持 dry-run、Undo、套参 | 无（对比 yaml 轮询有秒级延迟且无法确认应用结果，明显更优） |
| **并发与防覆盖** | 命令按到达执行器顺序串行执行，天然避免“两人同时编辑同一文件互相覆盖丢修改” | 多人同时点击后操作覆盖先操作属正常语义，通过审计记录+UI 显示当前最新值即可清晰追溯 |
| **审计与权限** | 统一在 API 层鉴权（独立写口令 `controlToken`），强制填操作原因，记录 actor/old/new/version；可分级权限与限流 | 共享口令分不清个人时，表单加一个“操作人”字段（必填或默认用户名）即可落审计 |
| **批量投产 / 回测对齐** | 一键导出当前参数包 | 若完全没有文件导入导出能力，几十组参数无法批量 diff、无法把仿真调好的参数快速导入回测验证 → 提供**显式“导出参数包 / 导入参数包”按钮**（文件只做导入导出载体，不做后台轮询监听） |
| **持久化介质** | 比 yaml 更适合程序自动读写，无缩进/字符串化问题 | 若用 SQLite 对几十键快照过重且引 C++ 依赖；用共享内存则不可读不可审计。**最优：RapidJSON 原生读写 JSON 快照（tmp+fsync+rename 原子替换）** |

**结论**：推荐 **“UI 主导（UI-primary）+ 本地 CLI 与文件导入共用同一执行器做后备”**，而不是砍掉所有后备的“绝对纯 UI 单入口”。

---

## 三、各层职责与存储格式（全部明确无歧义）

### 3.1 配置与参数的四层位置（用途清晰分离）
| 层 | 载体 | 写者 | 作用与生效时机 |
|---|---|---|---|
| **静态基线（Baseline）** | 现有 `config.yaml`（`quoting` 等）与 `coordinator_*.yaml` | 人/部署发布 | 启动默认初值；**回测唯一参数源**；在 UI 执行“恢复基线”时的回落目标 |
| **运行态持久化快照（Live State）** | `generated/param_store/hotparam_state_<sid>.json` | **只有策略后台写盘线程**（tmp+fsync+rename 原子写） | 记录当前全部生效热参值与 `version`；**重启恢复唯一来源**（受 `restorePersisted` 开关控制） |
| **审计流水（Audit Log）** | `generated/param_store/hotparam_audit_<sid>.jsonl` + `history/v_<version>.json`（保留最近 50 份） | **只有后台写盘线程** | 每次变更/回滚/拒绝留档：谁、何时、原因、old→new、版本；回滚读取来源 |
| **参数包文件（仅导入/导出）** | 用户任意路径的 `.yaml` 或 `.json` 文件 | 导出时程序写一次 / 导入时程序读一次 | **被动一次性读取或写出**，用完即走，**绝不启动文件 watcher 轮询** |

### 3.2 JSON 快照格式示例（简洁、自描述）
`hotparam_state_<sid>.json`：
```json
{
  "schema_version": 1,
  "sid": "futu_mm_ma_live",
  "version": 128,
  "updated_wall_ms": 1797963000123,
  "fixed": {
    "base_spread": 4.5,
    "base_qty": 10.0,
    "phi": 0.22
  },
  "per_contract": {
    "CZCE.MA705": { "base_spread": 2.5, "base_qty": 4.0 }
  }
}
```
- 用 JSON 不用 YAML 的理由：这是**程序自写的机器快照**，RapidJSON 原生保持 double/int 类型、无 `yaml_to_variant` 全转字符串的失真、无缩进歧义，写入/解析速度极快；运维 `cat` 同样一目了然。
- **重启逻辑只需一句话**（删掉上一版所有 `yaml_value_at_set`/`template_hash` 规则）：
  - `restorePersisted=true`（默认）：启动时“静态基线 → 叠加 `hotparam_state` 里的覆盖值（键级合法值）” → **与停机前内存完全一致**；
  - `restorePersisted=false`：忽略快照按静态基线启动（快照文件自动改名 `.bak` 留档不删）。

---

## 四、架构与现有组件复用（不新造桥、不造手写无锁队列）

```
  FutuConsole UI（主入口）           应急 CLI / 参数包导入（后备入口）
   cookie+独立写口令鉴权              python3 hotparam_cli.py（直连 127.0.0.1:8721）
              └───────────┬────────────────────┘
                          ▼
       现有 FutuUiBridge（同一端口 8721/8722；只扩展默认关闭的写分支）
       • IO 线程已有：非阻塞 socket、poll、auth、连接管理、queueLine 回包
       • 新增仅：两个普通小队列（std::mutex + std::deque，容量上限 32）
         req_q（POD 命令请求） / ack_q（POD 回执结果）
                          │（策略侧在 _cb_mtx 内 drain；IO 线程绝不执行参数写）
                          ▼
       策略统一执行器 executeBatch（全程在 _cb_mtx 内，唯一写者）
       • UI 请求与 CLI 请求都是同一种 POD 命令（{cmd_type, req_id, items[], actor[], reason[]}）
       • 流程：栈上拷贝当前状态 → 应用变更 → 交叉校验 → dry_run? 直接回预览 : 正式生效
       • 正式生效：内存 Undo 快照(prev)保存 → 复用分组刷新代码刷组件 → version+1 → 投递持久化队列
                          │
                          ▼
       后台持久化小线程（复用 MonitorBridge 异步写盘模式：mutex+cv+原子写文件）
       • 原子写 hotparam_state_<sid>.json（留 .bak 与最近 50 份 history/v_<version>.json）
       • 追加 param_audit_<sid>.jsonl
       • 更新 persisted_version 并通过 FutuUiBridge 向在线 UI 推送 param_state 通知
```

### 现有组件复用清单与精简决策
1. **直接复用 `FutuUiBridge`（含其 IO 线程与客户端表）**：把原本放在新进程桥的请求收发浓缩成两个普通 `mutex+deque` 小队列（`std::deque` 容量上限 32，超出直接回 `{type:"param_ack", ok:false, code:"busy"}`）。**用手写无锁 MPMC 无意义——这里操作者是人和低频脚本，小 mutex 临界区仅几十纳秒，维护简单度完胜。**
2. **执行时机**：在策略 `on_tick` 已有 drain 检查点（一次原子标志检查 ~1ns）与既有 200ms `closeoutTimerLoop` 的 `try_lock` 兜底 drain 中调用 `drainHotParamCmds()`。**IO 线程永不执行参数 apply** —— 收盘没行情时由定时器在 200ms 内执行，保证收盘期调参也能 1 秒内生效并落盘。
3. **保留按组件分组的 `applyAll` 刷新骨架**：把 `applyAll` 拆成“读当前状态值 → 调 `flushToComponents(Targets&, const HotState&)`”，内部仍是权重组包一次 `updateWeights`、GLFT 组包 `updateParams`、quoter 参数分组更新，**原子一批刷完所有相关组件**。
4. **退役两条旧通道**：
   - 退役 `FutuHotParamWatcher` 文件热更监听与 `_pending_apply`（`params.hotparamsEnableFileWatcher` 可留过渡期开关默认 false，稳定后删）；
   - 退役 `sync_param` / `commit_param_watcher` 输入（停止 shmem 幽灵值与错域无用注册，不再吃 shmem 残留）。

---

## 五、核心数据结构（简洁自描述，维护轻松）

```cpp
enum HpFixedId : int32_t { HP_BASE_SPREAD = 0, HP_BASE_QTY, /* ... */ HP_FIXED_COUNT };

struct HotParamSpec {   // 参数规格表（供校验、UI 表单生成、范围与文案）
    HpFixedId   id;
    const char* key;          // "base_spread"
    double      lo, hi;       // 引用 param_spec 常量或现有区间
    const char* unit;         // "ticks" / "手"
    const char* group;        // "报价宽度" / "报价数量" / "信号权重" / "波动与保护"
    uint8_t     per_contract; // 1 表示允许 "<key>.<code>"（如 base_spread.CZCE.MA705）
    uint8_t     risk_tier;    // 0=常规报价/权重参数；1=风控敞口敏感参数（默认禁 UI 写）
};

struct HotState {                 // 内存中的完整参数状态（纯定长 POD，无堆分配）
    double vals[HP_FIXED_COUNT];  // 当前生效固定键值（未覆盖的键等于启动静态基线 base_defaults）
    uint8_t overridden[HP_FIXED_COUNT]; // 是否与静态基线不同（用于 UI 高亮“临时覆盖中”）
    struct PcItem { int32_t contract_idx; double bs; double bq; uint8_t has_bs; uint8_t has_bq; } pc[64];
    uint32_t pc_count;
};
```

- **IO 线程完成所有“脏活”**：把客户端发来的字符串键（如 `"base_spread.CZCE.MA705"`）在 IO 线程解析映射为 `(spec_idx, contract_idx)` 整数对，并做数值范围初检；策略执行器收到的只是定长 POD 命令，**在 `_cb_mtx` 内零字符串解析、零 `unordered_map` 构表、零堆分配**。
- **执行器 `executeBatch`（在 `_cb_mtx` 内）**：
  1. 栈上复制 `cur` 到临时 `next`（几百字节）；
  2. 在 `next` 上应用本批所有变更项（同批多条同键取最后一条，天然去重）；
  3. 运行**交叉约束检查**（`min_spread_mult <= max_spread_mult`、`min_conf <= max_conf`、五权重和合理范围、义务深度等）：
     - `risk_tier` 权限检查（UI 写默认只放行 `risk_tier=0`）；
     - 致命交叉冲突（区间倒置）→ 整批拒绝，ack 回具体键与原因；
  4. `dry_run=true`：仅回 `{ok:true, dry_run:true, diff:[{key, old, new}...], warnings:[...]}`，**不改任何状态**；
  5. 正式执行：保存 `prev = cur`（供内存级 `undo_last` 零 IO 撤回）→ `cur = next` → 调分组刷新 `flushToComponents` → `version += 1` → 生成 ack（`req_id/ok/version/diff`）推入 `ack_q` 并把新 `HotState` 投递给持久化线程。

### 业务命令集（精简 6 条，全部走同一个执行器）
| 命令 | 说明 | 备注 |
|---|---|---|
| `set_params` | `values: {"key": val, "base_spread.CZCE.MA705": val2}`, `reason`, `actor`, `dry_run` | 原子批设置；`dry_run` 只出 diff 不落状态 |
| `apply_preset` | `preset_name`, `actor`, `reason`, `dry_run` | 读取 `presets/<sid>/<name>.yaml` 文件内容后**转成普通 `set_params` 批**走同一执行器（套参零特殊逻辑） |
| `undo_last` | `actor`, `reason` | 直接用内存 `prev` 回退上一批（1 秒内生效，零 IO） |
| `rollback_to` | `target_version` | 从 `history/v_<target_version>.json` 读出参数状态 → **转成 `set_params` 批重走执行器**（回滚也是新版本、新审计） |
| `reset_to_base` | `keys`（空=全部）, `actor`, `reason` | 指定键或全部回落静态基线值，并清掉对应临时覆盖标记 |
| `import_params` | `path`（受控目录白名单内或 middleware 接收上传内容） | 读取用户指定 yaml/json 参数包 → 校验后**转成 `set_params` 批**走同一执行器（用完即走，不监听文件） |

> 配合 UI 的“**导出参数包 / 导出为回测可用 yaml**”按钮，完整打通“UI 调参 → 导出到回测验证 → 导入投产”的业务闭环。

---

## 六、权限与 UI 安全设计（清晰可落地）

1. **三层开关，默认全安全**：
   - `params.hotparam.controlEnabled`（**默认 `false`**）：false 时 `FutuUiBridge` 与现有只读 P1-Lite 行为逐字节一致；
   - `params.hotparam.restorePersisted`（**默认 `true`**）：重启是否恢复 `hotparam_state` 快照（`false` 则回静态基线并备份旧快照）；
   - `params.hotparam.allowRiskHotUpdate`（**默认 `false`**）：`risk_tier=1`（含 `max_delta` 等影响敞口的软限）默认禁 UI 写。
2. **双口令隔离**：连接必须先过现有查看 `token` 认证，再单独发 `admin_auth(controlToken)` 才获得写权限；`controlEnabled=true` 而 `controlToken` 为空则拒绝开启写功能（fail-closed）。本地 CLI 直连时同样要带 `controlToken`（运维放在服务器本地 0600 权限配置里读取，无需手敲）。
3. **限流与防误触**：每个连接写命令限流（如每秒最多 3 批）；UI 上修改弹窗显示 old→new 确认、`reason` 原因输入、`risk_tier=1` 需额外勾选确认、回滚/重置需二次确认。
4. **UI 界面核心展示**：
   - 表格按业务分组展示参数：**当前生效值 | 静态基线值 | 是否被覆盖 | 单位/允许范围**（凡与基线不同的键高亮“临时覆盖”徽标，旁边一键恢复单键基线）；
   - 场景套参下拉（预置 `pre_open_defense`、`normal_mm`、`inventory_unwind`、`pre_close_tighten`，可在 `presets/` 目录用 yaml 增删）；
   - 醒目大按钮：**「Undo 撤销上一批」**、**「全部恢复基线」**；
   - 审计历史表（最近 50 条：时间/操作人/原因/old→new/版本，每行带“回滚到此版本”）；
   - 顶栏实时显示 `版本 vN · 已落盘 vM`（不一致超过 2s 亮黄/红提醒持久化异常）。

---

## 七、回测与持久化可靠性边界

1. **回测 100% 不受 UI 热参影响**：`isBacktest=true` 时不启动持久化写盘线程、不开启桥写分支、不读 `hotparam_state` 快照 —— 回测永远按回测配置/基线运行。若要把仿真里调好的参数用于回测，用 UI 的**“导出回测参数 yaml”**按钮生成配置片段贴入回测 yaml 即可。
2. **写盘原子性与崩溃窗口**：
   - 快照文件采用 `tmp → fsync → rename`，后台写盘中途 `kill -9` 也不会留下半个 JSON（tmp 文件下次启动忽略）；
   - 策略在内存生效后、后台落盘前（通常 <20ms 窗口）被 `kill -9` → 最多丢失最后一批尚未落盘的变更，前序状态完整恢复，UI 上有 `persisted_version` 可观测；
   - JSON 快照损坏（极端磁盘故障）时：备份 `.bak` 兜底加载；两者都损坏则回静态基线启动并 ERROR 告警，绝不启动失败或读垃圾值交易。

---

## 八、迁移路径与验收计划

### 阶段 1：内核 + 持久化快照（`controlEnabled` 保持 false 即可上线替换旧热参内核）
- 实现 `HotParamSpec`、`HotState`、统一 `executeBatch`（含 dry-run/Undo/reset）、分组刷新抽取、后台持久化线程与 JSON 快照/审计；
- 退役 `sync_param` 输入与文件 watcher（过渡期保留配置回退开关）；
- **单测**：静态基线恢复 vs 快照恢复优先级、快照 JSON 损坏回退 `.bak`/基线、跨重启恢复一致性、越界整批拒、交叉约束拒绝、dry-run 与正式 diff 一致、Undo 正确性；
- **收盘窗口上线验收**：确认启动只加载一次参数（无 shmem 跳变）、重启后参数完全按快照恢复（无 yaml 文件参与）、落盘文件内容与实际生效一致。

### 阶段 2：开放 UI / CLI 写（通过现有 `FutuUiBridge` 受控扩展）
- 桥加受控写分支（复用现有 socket/客户端/token 循环 + 两个普通小队列）、CLI 工具 `hotparam_cli.py`、middleware `/api/params/*` 接口与前端“热参工作台”页；
- 仿真演练全场景后打开 `controlEnabled: true` 正式使用。

---

## 九、需要用户拍板的 4 个点（附推荐默认）

1. **是否正式取消 yaml 文件作为运行期热更通道**（退役 watcher，yaml 只在静态基线和手动“导入参数包”时出现）—— **推荐取消运行期 yaml 监听**。
2. **持久化介质**用**策略自写的 JSON 快照**（不引 SQLite、不用共享内存、不让 UI 存数据库）—— **推荐认可**。
3. **后备入口保留范围**：保留**本地 CLI**（应急调参，直连策略桥不依赖 Web 页面）与**显式参数包导入导出**（被动读写文件，不轮询），但不保留后台 yaml 自动监听 —— **推荐认可**。
4. **重启恢复默认**：`restorePersisted` 默认 `true`（重启保留上次 UI 调好的热参），另提供一键“恢复基线”按钮和 `restorePersisted=false` 开关用于需要回静态基线的重启 —— **推荐默认 true**。

---

## 附：与 WtOptionCore 热参实现的源码对照与吸收修正（2026-12-23 复核追加）

对照文件：`src/WtOptionCore/config/{HotParamStore.h, ParamRegistry.h, ParamRegistry.cpp}`、`HftOptionStrategy.cpp`（`replayHotParams` :1075、`on_batch_complete` :2392、`hooks.setHotParam` :6651、`applyHotParams` :7062）、`ui/UiBridge.cpp`（`drainCommands` :466、`handleLine` :551）、`ui/optiontrader-ui/middleware/main.py`（`/api/param` :313、`index_no_cache` :339、`__main__` 非回环无 token 拒启）、`analysis/hot-params-alignment-plan-20261128.md`（v3 持久语义决策）、`docs/OPTION_OPS_MANUAL.md` §5。

### 1. 期权实际方案概要（源码核实）
- **存储分层**：`config.yaml` 为基线；`generated/hot_params.json`（v2 格式 `{tdate, params:{key:{v,ts,by}}}`，兼容 v1 裸数值）为热参覆盖快照。v3 决策（2026-11-28 用户拍板）**全部热参跨日、跨重启持久有效直到显式修改，tdate 不参与失效判断**；**无 yaml 热更监听**，常规写入口为 UI / CommandBus（`SETPARAM`/`PARAMRESET`）。
- **注册表 `ParamRegistry`**：`ParamDesc` 含 `base/min/max/perExpiry/persist` + `write`（写）/`read`（读当前实际生效值）/`erase`（删覆盖）/`defaultRead`（读 config 基线）四个回调；严格校验键后缀（如 `YYYYMM` 必须 6 位数字、月份 1~12，防 `stoul` 吞 `"202607x"` 或负号回绕）；统一负责白名单、范围/业务校验、stamps 溯源（`ts`/`by`）、持久化、`param_audit.log`（5MB 轮转单代）、快照 schema/echo。
- **执行与确认链**：IO 线程 `handleLine` 把 JSON 译成 CommandBus CSV → `std::mutex+std::deque`（上限 1024，满回 `busy` ack）→ `_wakeWorker`（`_async->enqueue_control()`，条件变量唤醒 AEP worker 并优先消费 control 事件）→ worker `on_batch_complete` **最开头** `drainCommands(handler)` → handler 调 `ParamRegistry::setHotParam`（更新 hot map/成员、置 `_hotUpdatePending`、写持久化与审计）→ `on_batch_complete` **后段**才 `_hotUpdatePending.exchange(false)` 调 `applyHotParams()` 真正推入组件。middleware `POST /api/param` 用单一 `_next_cmd_seq()` 强制重盖 `cmdSeq`，关联 `Future` 以 2.5s 超时等待策略 ack（超时 HTTP 504）。
- **风险护栏（v3 后主力防线）**：C1 分级检查（区间越界/义务底线 `max_qsize < min_quote_qty` 硬拒；量纲合理性如价差过窄仅 WARN + UI toast 不硬拦）、回放路径豁免运行时 tick 类检查并抑制 toast（`m_replaying`）、UI 面板“与 config 默认的差异徽标”、启动逐键 replay 打印。

### 2. 值得期货借鉴的（直接吸收进本方案）
1. **“UI 写 + 程序自管 JSON 快照回放”模型本身已在期权实盘验证可行**，证明去掉 yaml 热更监听、改为 `config` 基线 + JSON 覆盖快照的分层在 UFT/高频策略里可行。
2. **`ParamDesc` 同时带 `read` / `defaultRead` / `erase` / `write`**：吸收到期货参数表，让每个键既能写入，又能读回**组件里实际生效值**和**静态基线值**，单测与 UI 徽标直接对比三者，杜绝“以为自己改了组件其实没读到新值”（期权曾因参数只在成员改了但没重推 `erc` 导致不生效，见 `hot-params-alignment-plan` §A P0-1）。
3. **普通 `mutex + deque` 有界队列 + `cmdSeq` Future 等 ack（超时 504）**：期权跑的就是普通 mutex+deque 而非手写无锁队列；期货照搬 middleware 的 `_pending_acks` `cmdSeq` 关联与 2.5s 超时返回机制（约 25 行 Python），HTTP 调用一次直接拿到成败与错误原因。
4. **跨日持久不按 `tdate` 自动失效（期权 v3 决策经验）**：期权曾讨论按交易日 tdate 分层失效，后因**周五夜盘与周一同属一个交易日（20261130）**的交易日历坑放弃；期货同样**不按日历日 tdate 自动清热参**，默认跨重启持久，靠显式 `reset` 或 `restorePersisted=false` 回基线。
5. **C1 分级护栏哲学**：区间/底线硬拒（如区间倒置、义务量底线）+ 量纲合理性仅告警不硬拦（给极端行情交易员保留操作空间）+ 回放/启动加载走同一个校验写入函数但置 `replaying` 标志抑制 toast 风暴、跳过依赖运行上下文（如盘口 tick）的检查。
6. **溯源与可见性五件套**：`HotParamStamp{ts, by}`、审计日志、UI 差异徽标（对比 `read` vs `defaultRead`）、**启动逐键打印恢复/被覆盖参数清单**、回放成功后若某键校验失败则从 `stamps` 回滚移除（期权 `replayHotParams` 已有此回滚，防“stamps 以为生效实际失败”）。
7. **三个低成本工程保险**：
   - 静态入口页加 `Cache-Control: no-cache, must-revalidate`（期权注释记载旧缓存页面导致连不上数日；我们 FutuConsole 的 `app.js` 无 hash 更该加）；
   - 协议字段漂移自动检查脚本（对应期权 `check_protocol_sync.py`：对期货则核对 C++ 快照键集合与前端 `app.js` 访问字段集合）；
   - 纯函数编解码（`encode/decode` 脱离策略实例独立单测）+ 专门的 registry/范围/坏文件单测。

### 3. 期权已踩坑、期货坚决不能照搬的（5 条避坑）
1. **非原子 `ofstream(trunc)` 直写覆盖文件**：`ParamRegistry::writeHotParams` 直接 `ios::trunc` 覆盖 `hot_params.json`（`:173`），其自身 `replayHotParams` 注释已承认写坏会“operator-tuned values lost this restart”。期货**必须 `tmp + fsync + rename` 原子替换 + `.bak` 完好副本兜底**。
2. **`PARAMRESET` 只支持 per-expiry、全局键拒绝 reset**：`resetHotParam`（`ParamRegistry.cpp:46`）对全局键直接报错 `"PARAMRESET supports per-expiry keys only"`，但 v3 又全部持久——结果全局键永久遮蔽 config，运维手册 §5 专门列为故障项（“改 config.yaml 重启后未生效”）。期货主力参数全是全局键，**必须支持全局和 per-合约键的单键 `reset` 与全局 `reset_all`**。
3. **ack 早于组件真正刷新**：期权 `drainCommands` 先执行 handler（只置 `_hotUpdatePending`）并发 ack，组件 `applyHotParams()` 要到 `on_batch_complete` 后段才跑，所以期权自己注明回显措辞只能是“**已接受，下一拍生效**”（文档 :85）。期货应改为 **在同一 `_cb_mtx` drain 块内先 `flushToComponents` 刷完组件、再往 ack 队列放入成功回执**，做到收到 `ok` 即已在组件生效（或若采用分批下拍刷新则如实返回 `pending_apply` 状态码并在下拍完成后二次确认）。
4. **JSON → CSV wire → 再解析的二次转换**：期权把 JSON 翻成 CSV 进 `CommandBus` 是因为期权已有 `CommandBus` 体系；期货无此总线需求，IO 线程直接解析成 POD 整数参数项进队列，避免多一次字符串格式化与解析开销。
5. **同步在 worker 内写盘与审计**：期权 `setHotParam` 在 worker 内同步写 `hot_params.json` 和 `param_audit.log`（`file_size` 检查+开关文件）。期货沿用后台写盘线程落盘，保持 `_cb_mtx`/worker 内零磁盘 I/O，并以 `persisted_version` 暴露落盘进度。

### 4. 对上文主方案的正式修订点（与本附吸收结论对齐）
- 参数表结构升级为 **`HotParamDesc`**：含 `id/key/lo/hi/unit/per_contract/risk_tier` + `write`（或由分组刷新统一读状态数组）与 **`defaultRead`（读启动静态基线）**、**`erase`（清除单键覆盖回基线）**，使全局键与 per-合约键的 reset、基线差异徽标完全一致。
- REST/桥回执采用 **middleware `cmdSeq` 关联 Future（2.5s 超时 504）**，策略侧保证**组件刷新完成后才入队 ok ack**。
- 审计与快照持久化记录 **`ts` / `by`（ui/cli/import/session）+ `actor` + `reason`**，`jsonl` 格式替代固定 5MB 截断式 CSV（轮转保留最近 5 代防无限增长）。
- 增加 `index.html` 与 `app.js` 的 **`Cache-Control: no-cache, must-revalidate`** 响应头，并补一个前后端字段比对自检脚本（`src/WtFutuCore/ui/futu-ui/check_fields_sync.py`）。

---

## 附 2：UI 主导热参对期货 tick-to-quote 延迟的影响测算（2026-12-23 对照源码与实盘 KPI）

期货 UFT 是 MdSpi 线程 `on_tick` 在 `_cb_mtx` 大锁内同步跑 `processTick` 直链到发单（不同于期权 AEP 独立异步 worker 攒批循环），因此**绝不能照搬期权的异步 worker 执行拓扑**。本方案只借期权的“管理层”（表驱动参数描述、JSON 快照、`cmdSeq` ack），执行仍放在期货原有的 `_cb_mtx` tick/drain 路径内。

### 1. 区分三种“延迟”（混为一谈会误判）
1. **稳态 tick-to-quote 延迟（99.99% 无参数变更的 tick）**：必须与 yaml 方案持平，红线是**不得劣化**；
2. **单次热参应用对单个 tick 的瞬时锁内占用（抖动尖刺）**：只在参数真正变更的那极少数 tick 发生；
3. **热参生效延迟（操作员点击→参数生效的等待时间）**：业务体感延迟，与报价延迟是两回事。

### 2. 报价热路径读取位置两方案完全一致（稳态 0ns 差别依据）
- `SpreadOptimizer` 读参走 SeqLock `snapshotParams()`（`SpreadOptimizer.h:244` 注释实测读侧无锁 ~20ns），`setParams` 为 SeqLock 写（`:227-233`）；`FutuQuoter` 读 `_cfg`/`_level_qtys` 普通成员。参数写入组件后都落在**同一批组件本地字段**上。
- 若 UI 写请求入队后复用现有 `_pending_apply` 原子标志并在 `on_tick` 原有 `consumePendingApply()` 检查点触发，**无参数变更的 tick 执行的是与现在完全相同的指令序列**（字符串解析、JSON、HTTP、TCP 收发全在其它进程/线程，tick 调用栈内无文件 I/O、无 JSON、无字符串分配）。

### 3. 单次参数应用的锁内瞬时开销对比
- **当前 yaml 路径 `applyAll` 在 `_cb_mtx` 内除刷组件外还做**：
  - 构 `hot_ov`/`static_ov` 两个 `unordered_map`（堆分配+string，`FutuHotParamManager.cpp:94-104`）；
  - `crossCheck` 中 `getAllContractsSnapshot()` 拷贝含 `std::string` 的 `ContractState` vector + `max_positions` vector（`:233-238`）；
  - 每次对所有 quoter 逐行做 fmt `WTSLogger::info("Effective ...")`（`:128-140`）；
  - `FutuQuoter::updateQuotingParams` 内 `std::pow` 重算 `_level_qtys` 并拿 `RecursiveSpinGuard`（`FutuQuoter.h:129-139`）。
  源码估算单次锁内耗时约 **20–80µs**（*未插桩实测的估算，实施时加 `steady_clock` 打点给出实测均值/最大值*）。
- **UI 精简执行**：JSON 解析与键映射在 IO 线程提前做成整数下标 POD；锁内只做几百字节栈上状态拷贝 + 分组刷组件（SeqLock 写几十 ns/个 + 少量 `pow`）+ 无堆 map 分配、日志格式放锁外 → 估算锁内 **5–20µs**（若直接原样复用旧 `applyAll` 读数组则与 yaml 持平、不增加）。
- **占比与 p99 实测参照**：期货今天实盘 `[PERF] kpi` 的 `t2q_p99`（5min 窗口）在 **~142µs 至 ~2635µs 之间，中位数约 778µs**（瓶颈在报价发出/网关/行情积压环节，非参数计算）。人工改参一天几次~几十次，对应参数刷新的 tick 数占全天数百万 tick 的 **<0.001%**，进不了 p99 分位（p99 取尾部 1%）。

### 4. 三条必须遵守的防干扰红线（决定成败的不是协议而是执行纪律）
1. **IO 线程只做解析+入队，绝不在 IO 线程持 `_cb_mtx` 刷组件**：避免 IO 线程在 tick 前一刻占住大锁导致 tick 在锁外干等（队头阻塞会直接变成 tick-to-quote 延迟）。
2. **热路径不碰队列 mutex，只看原子标志**：tick 热路径只检查原子 `_pending_apply`（或复用现有检查点），为 false 时绝不 `lock` `std::mutex` 队列（防止每 tick 与 IO 线程抢同一 mutex cache line）。建议 `consumePendingApply` 可优化为先 `load(relaxed)` 为 false 直接返回，省去稳态每 tick 一次 `lock xchg`（`exchange` 指令）。
3. **参数写限流防风暴**：middleware/桥侧把写事务限到每策略每秒最多 2~5 批（同窗口连点合并为最新一批执行一次），焊死 `flushToComponents` 最高触发频率，使后台即使异常刷请求也不会把微秒级小抖动放大成持续抖动源。

### 5. 热参生效延迟（人的操作等待时间）对比 —— UI 方案显著更快
| 场景 | yaml 文件热更现状 | UI 命令方案（`FutuUiBridge` + 检查点 drain + 200ms 定时器兜底） |
|---|---|---|
| 行情活跃时改参 | 平均 ~500ms（watcher 轮询间隔硬编码 1000ms）+ 下一 tick drain；**无 ack 回执**，只能看日志猜 | **平均约 2–15ms** 端到端收到“组件已生效” ack（回环 HTTP+TCP <1ms，队列 drain 下一 tick，锁内几 µs） |
| 收盘/停机/稀疏合约无 tick 时改参 | **一直挂到下一个行情 tick 才 drain**（当前 `consumePendingApply` 只在 `on_tick` 执行，可能隔一整夜） | **≤200ms 由定时器 `try_lock` 兜底 drain**，正常收到 ack |

### 6. 上线实测验收（用数据说话）
- 在参数刷新区间加 `steady_clock` 打点，把 `last_hot_apply_us` 与 `max_hot_apply_us` 放进 KPI/参数状态输出，直接测出真实锁内耗时；
- 验收对比：开 UI 写前后交易时段同窗口的 `t2q_p99` 与 `crit_ep`（KPI 已有字段）差异应无统计学增长（预算门控 `<2%`）；
- 出问题一键关闭：`params.hotparam.controlEnabled: false` 或桥回只读，报价链路即刻回到零写入口状态。

---

## 附 3：实施落地记录（2026-12-23 编码与互操作测试实证后的精确落地约定）

代码入口：
- 纯 POD/编解码/状态转移：`src/WtFutuCore/FutuHotParamLive.h/.cpp`（24 项 `HotLiveSpec` 单一规格/边界表，旧 `parseHotParamFile` 也引用同一 `hotLiveSpecs()`）；
- 分组刷组件、组件回读校验与回滚、后台写盘线程：`src/WtFutuCore/FutuHotParamManager.h/.cpp`（`initLiveParams`/`executeLiveCommand`/`startLivePersistence`/`livePersistenceLoop`）；
- 桥受控写通道：`src/WtFutuCore/FutuUiBridge.h/.cpp`（`param_control_enabled` + `control_token` fail-closed，`admin_auth` 双口令，`HotLiveCommand`/`HotLiveAck` 普通 mutex+deque 队列容量 32/256，写令牌桶 3 批/秒 burst 3，dry-run 不占写令牌；POD `FutuUiParamStatePOD` SeqLock 槽）；
- 策略接线：`UftFutuMmStrategy.cpp`（`on_tick` 原子标志快路径检查 + `closeoutTimerLoop` 200ms `try_lock` 兜底 drain，锁内 `drainLiveHotParamsLocked` 先执行刷组件回读再给 `pushParamAck`）；
- UI/CLI：`src/WtFutuCore/ui/futu-ui/`（middleware 独立 `writer_client` 与监控长连接隔离 + `X-WT-Control-Token` 逐请求双口令 + `cmd_seq` Future 超时；原生 JS「热参工作台」页签；CLI `scripts/deployment/hotparam_cli.py`）。

编码与真实进程互操作测试中实证修正（与主文草稿的差异，以此为准）：
1. **`fixed` 只写显式覆盖键**：快照 `fixed` 只包含 `overridden[i]=1` 的键；未覆盖键重启跟随最新静态基线（比正文 §3.2 示例更进一步防 config 遮蔽）。首次 legacy 种子导入时值全部原样导入，但只把与静态基线不同的键标 `overridden=1`（保证切换瞬间线上值分毫不差，又不让 yaml 里恰好等于基线的普通键永久遮蔽 config）。
2. **静态哨兵与热写边界分离**：线上静态 `protect_ticks=-1` 是合法静态基线，边界硬校验只针对显式覆盖值，因此 `reset_to_base`/`undo` 回落 `-1` 不会被热写 `protect_ticks>=0.5` 边界误拒。
3. **`risk_forbidden` 只把守 `set_params`**：`reset_to_base`/`undo_last`/`restore_state` 属显式恢复/撤回，允许恢复历史遗留的 risk 值（否则 legacy 种子 `max_delta=24` 时「全部恢复基线」按钮会被卡死）；所有恢复动作在 UI 强制 dry-run diff 弹窗确认 + 非空 reason，CLI 强制 `--reason`，并落审计。
4. **history 目录与单调版本号**：history 按策略分目录 `generated/param_store/<sid>/history/v_<version>.json`（防 MA/EC 版本号碰撞）；`startLivePersistence` 初始版本也补齐 `history/v_<version>.json`（保证 v1 初始态可回滚）；重启续接版本不低于磁盘最大 history 版本，`restorePersisted=false` 从 `maxHistoryVer+1` 起算，绝不复用旧版本号覆盖归档。
5. **中间件写连接故障隔离**：监控 `FutuUiClient` 永不发 `admin_auth`（纯查看 token）；写操作走独立 `writer_client`（`admin_auth` 失败断连也只重连 writer，绝不影响监控推流）。`monsvr_proxy.py` 仅放行 `/futu/api/*` 的 POST，其它子路径 POST 一律 405，且保持每请求独立空 cookie jar `AsyncClient` 铁律。

测试基线（本机 Linux 原生 `/root/build/u2rel`）：
- 新增 `src/TestUnits/test_futu_hotparam_live.cpp`（16 个测试，含真实组件刷写回读、原子快照/.bak/双损坏回退/首次种子单调版本、桥双口令 socket 全链路、写限流、idle 原子快路径）；
- 全量 `TestUnits`：**307 过 + 1 历史 `test_session.test_allday` 失败**（基线 291+1 → 净增 16 个新用例全过）；`TestUnitsUft` **20/20**；
- 中间件/`/futu` POST 反代隔离集成测试：`src/WtFutuCore/ui/futu-ui/middleware/test_hotparam_api.py`（6 项全过）；
- 真实 C++ 双进程（内核+桥）↔ 真实 `hotparam_cli.py` ↔ 真实 middleware HTTP 互操作测试：覆盖种子保真、dry-run、越界/倒置/risk 拒批、reset/undo、跨进程重启快照优先于改过的 yaml、HTTP set/preset/rollback(v1)/audit，全部通过；
- 协议字段自检 `src/WtFutuCore/ui/futu-ui/check_fields_sync.py` 通过；新 `.so` 与线上旧 `.so` 相比无新增框架未定义符号，线上 `ldd -r` 对照完全一致（仅由 Runner 二进制 `-rdynamic` 提供的 `WTSCfgLoader` 符号在 standalone `ldd` 下同样显示未定义）。

### 生产部署与验证记录（2026-12-23 午间窗口）

- 12:09 部署上线：仅原子替换 `dist/WtRunnerFutu/uft/libWtFutuCore.so`（原文件备份 `.bak_20261223_120535_pre_ui_hp`）+ 手术式新增两策略 `params.hotparam` 配置（`config.yaml.bak_20261223_120507_hotparam_ui`）+ `futu_ui.env` 增 `WTFUTU_CONTROL_TOKEN`（0600）与存储/套参目录 + 生成 `presets/{MA,EC}/normal_mm.yaml` + 更新 `futu-ui` 中间件/前端与 `monsvr_proxy.py`（重启 `wt-monitor-turtle.service`）。
- **首次切换零参数跳变**：MA/EC 均从 `hotparams_*.yaml` 一次性导入种子，`overlaid_fixed=2`（仅真漂移的 `max_delta=24`、`protect_ticks=1` 标为覆盖，其余 22 键等于静态基线不遮蔽 config）；`hotparams_ma/ec.yaml` mtime 保持原值未动，watcher 与 shmem 注册退出运行路径。
- **配置审计**：5 个新审计源全部 `unknown=0 read_missing=0`；桥 8721/8722 监听正常且 `param_control=true`；`pos_bod` 持仓恢复锚正常（柜台净仓 MA701 +1 / ec2612 -1 / ec2701 +6 与本地净仓一致）。
- **生产可逆验证（真实进程）**：CLI `set`+`undo` 在 MA/EC 上实测生效并精确恢复原 24 参数（锁内实测 `last_apply_us` **29~36µs**，首次冷启动 `max` 47.8µs）；HTTP 经 `127.0.0.1:8080/futu`（反代 POST）与 `:8003` 双路径验证 403 双口令隔离、dry-run 不改值、正式 set、回滚 `v1` 恢复精确原值、审计读取；公网 `http://129.211.5.54:8080/futu` 无 cookie/无写口令均 403，字段自检与静态页 `no-cache` 正常。
- **真实 Chromium 公网 UI 测试（CDP）**：「热参工作台」渲染 24 行与实时锁内耗时、MA/EC 切换、未解锁 403 拦截提示、输入撤销恢复；输入正确写口令解锁后改 `phi=0.35` 弹 dry-run diff 确认框，点「取消」后 `phi=0.2` 与版本号均不变，零 JS 异常。
- **午休孤儿单收尾编排**：11:29:51 `SECTION_BREAK` 时与撤单并发穿过留在柜台的 4 笔买入开仓单（共 22 手）因 Esunny 仿真柜台午休拒绝撤单（`85002` 非连续时段拒单）无法于午休提前清掉；已挂服务器本地定时编排 `/tmp/lunch_cutover_1330.sh` 于 13:29:45 停 Runner，让清理工具的撤单轮次横跨 13:30:00 连续交易恢复点撤光残留单并确认 `CANCEL_OK`（含重试与最终必启动兜底）后重启，验证二次重启 `restored_from_snapshot=true` 且热参仍为原值。

### UI 复核两轮改进与第二轮对抗性安全修复记录（2026-12-23 午间）

第一轮 UI 复核（用户反馈 yaml 残留与多品种不可动态加）：
- 彻底移除前端「yaml 静态种子/配置对照」面板、中间件 5s `hotparams_*.yaml` 轮询与 WS `yaml` 字段；
- 中间件改为 `config.yaml` 驱动的动态桥注册表（每 `DISCOVER_INTERVAL_SEC` 秒增量增删连接、每策略独立 `ui.token`、label 推导 `ui.label` > anchorCode 品种字母 > id 段，与 CLI 同源）；线上 `WTFUTU_BRIDGES` 置空实现纯 config 单源；回调闭包绑定 `entry` 对象隔离迟到帧；
- 前端新增全品种概览横条（点击卡片切换）与覆盖项数徽标；输入框改为「留空=不修改」并动态 placeholder，预览 diff 只含填入项。

第二轮对抗性复核修复（8 项，全部经测试验证）：
- config 读取/结构异常返回 `None` 跳过本轮 reconcile（不拆任何现有连接）；
- 桥 `sid` 身份核验：与 config 期望 `id` 不符进入 `sid_mismatch` 隔离（不覆盖展示缓存、HTTP 409 拒写、页面红条）；写连接 `on_frame` 置空消除绕过核验旁路；
- 前端选择与 API 目标改用唯一 `sid`（label 仅展示）+ 弹窗明示目标 sid/预览时间，杜绝同名标签重排或下线后绑错策略；
- CLI 取消缺失 `ui.port` 回落 8721 的隐患，并在连接后核验 `hello.sid` 一致才允许操作；
- 修复 `<input type=number>` `badInput`（如输入 `-`）被当留空跳过的浏览器陷阱；补焦点宽限期与 `hpActionBusy` 流程互斥；区分 `control_disabled`/`bad_token` 精确提示并对 `bad_token` 30s 慢重试。

验证：`test_hotparam_api.py` **9/9 通过**（新增 config 损坏保留连接、`active` 开关自动下线重连、sid 不匹配隔离与 409 拒写、CLI 无 8721 回落/拒绝错 sid 共 4 类新测试）；线上公网真实 Chromium 全按钮回归（注入 `error`/`unhandledrejection` 收集）0 异常、`badInput` 拦截生效、预览取消后版本与数值不变。

### 原方案代码与文件彻底下线及第三轮设计复核修正（2026-12-23 午间）

1. **代码级彻底删除原方案（不再保留回退开关或死分支）**：
   - 删除 `FutuHotParamWatcher.h/.cpp`（CMake GLOB 同步移除）与 `src/WtFutuCore/config/hotparams.yaml` 样例文件、`test_hot_param_manager.cpp` 旧 watcher 测试；
   - `FutuHotParamManager` 从 1777 行收敛为约 1130 行纯 live 实现：删除 `registerParams`/`registerPerContractHotParams`/`applyAll`/`syncFromFile`/`parseHotParamFile`/`collectDriftLines`/`logDriftSummary`/`hotValRaw`/`_hot_params`/共享内存指针及 shmem 分支来源标签；
   - 删除 `FutuMmConfig::hotparams_file` 与 `params.hotparamsFile` 加载、删除 `legacyFileWatcher`/`seedFromLegacyYaml`/`LiveOptions::legacy_yaml_path` 与首次 yaml 种子导入分支；参数边界纯函数收敛为 `isHotParamValueInBounds`（与执行器同用 `hotLiveSpecs` 单一表），保留当前仍在用的 `crossCheckIssues`、`resolveQuotingParams`、`paramNames()`（直接取自 `hotLiveSpecs`）。参数包导入导出一律在 UI/CLI 转 `set_params`，C++ 零热参 yaml 解析。
   - 线上 `config.yaml` 移除 `hotparamsFile` 与 `legacyFileWatcher`/`seedFromLegacyYaml` 后 `params.hotparam` 仅 5 键；Runner 目录内 `hotparams*.yaml*` 全部移入 `dist/backup/retired_hotparams_<TS>/` 归档（不再出现在运行目录）；`futu_ui.env` 移除 `WTFUTU_HOTPARAMS`。配置审计保持 5 源 `unknown=0 read_missing=0`。
2. **本轮新发现的当前内核设计缺陷与修复**：
   - **快照写失败不重试缺陷**：旧版写盘线程主快照写失败只记 ERROR 不重试（无后续变更时 `persisted_version` 永久落后、重启丢最后一批）。已改为：审计与 history 每批只写一次，主快照写失败每 **2 秒**自动重试最新未落盘状态直至成功（失败 ERROR 10 秒节流；停机排空后兜底再试一次）；初始写失败同样纳入重试。新增占位目录导致 `rename(EISDIR)` 失败的实测单测验证（无新命令 2.1s 自动落盘成功）。
   - **Undo 单级翻转语义反直觉缺陷**：单级 `prev` 快照 A↔B 翻转使连续第二次点「Undo」实际变成重做，而按钮文案仍是“撤销上一批”。已加 `last_was_undo` 与 `param_state.undo_is_redo` 字段，UI 在上一批为 Undo 时自动把按钮改为 **「Redo 重做（恢复撤回前）」** 并附说明（跨重启回撤用版本回滚）。
   - **跨连接聚合限流缺口**：原仅有每连接 3 批/秒，多浏览器/CLI 合计可超频。桥 `ioLoop` 内新增**单策略聚合 5 批/秒令牌桶**（跨连接共享、纯局部变量零锁），多连接突发并发实测合计入队不超过 5。

### 原监控 UI（MonSvr）与 P1 桥写死配置彻底退役记录（2026-12-23 13:20）

1. **原 MonSvr UI 彻底下线**：
   - FutuConsole 顶部「MonSvr 日级回顾 ↗」链接、`MONSVR_URL`/`monsvrUrl` 字段全部移除；
   - 将 FutuConsole 中间件改为**直接监听 `0.0.0.0:8080`**（利用安全组已放行 8080），不再经 MonSvr `/futu` 反代；`monsvr_proxy.py` 与 `patch_monsvr_futu_proxy.py` 从仓库与线上运行时移除并归档至 `dist/backup/retired_monsvr_<TS>/`，`runMonSvr.py` 中注入的反代块已清除（`py_compile` 通过）；
   - systemd 服务 `wt-monitor-turtle.service`（期货 MonSvr）已 **`stop` + `disable`**（`inactive` / `disabled`，开机不自启）。`:8081` turtle 监控、`:8002` 期权监控、`MonitorBridge` 落盘均不受影响；
   - 原 MonSvr `/wd/alert` 本地巡检告警入口（`channel_watchdog.sh`、`wt_update_contracts.sh` 依赖）由 FutuConsole **同契约接管**（回环 IP 强校验、免 Cookie 返回 `{"result":0}`），告警在页面「巡检 / 看门狗告警」面板实时显示；`futu_ui_guard.sh` 改为 source `futu_ui.env` 按 `WTFUTU_LISTEN_PORT` 判活（实测 `guard rc=0`）；
   - 兼容旧书签：内置 `/futu` 与 `/futu/` 302 重定向到 `/`（保留查询参数）；`8003` 不再监听。
   - 公网新入口：`http://129.211.5.54:8080/?token=<查看口令>`（实测公网直连 200、无 cookie 403、无 MonSvr 字样）。
2. **多品种显示不再固定两个策略**：
   - 中间件对 `config.yaml` 中存在但未接入活桥的策略（如 `active:false` 的 `futu_mm_ao_live`）下发 `inactiveStrategies`，前端显示灰色虚线「未启用」卡（现网实测 2 张在线卡 + 1 张灰色 AO 卡，全部配置策略可见）；
   - 新增 C++ 桥自注册表 `generated/param_store/ui_bridges.json`（纯函数 `upsertUiBridgeRegistryJson` 按 sid 去重、按存活 PID 剔除死进程残留，`hotAtomicWriteTextFile` 原子落盘）；
   - `params.ui.enabled` 默认改为 `true`、`params.ui.port` 默认改为 `0`（OS 自动分配空闲端口）——新增活跃品种**无需写 `ui` 块、无需手工分配端口**即可自动起桥、自注册并被中间件连接显示（写热参仍需显式 `controlEnabled`+`controlToken`）。测试 `HotUiBridgeRegistryTest` 与中间件 `test_06b` 均验证通过。

### 13:30 午休边界孤儿单成交事件与方案 B 恢复实录（2026-12-23 14:05 闭环）

**事件经过（如实复盘）**：
- 编排脚本按计划于 13:29:45 停掉旧 Runner，13:29:54 拉起 `esunny_cleanup --mode cancel`。就在**停机后、清理工具完成登录查询前的几秒内**，上午 11:29:51 `SECTION_BREAK` 并发残留的 4 笔买单（共 22 手：MA701 11 手、MA705 11 手）在午后开盘撮合中**全部成交**。因此清理工具查到 `initial working orders = 0` 并返回 `CANCEL_OK`（无单可撤），随后于 13:30:11 启动了新 Runner。
- 新 Runner（PID 2130911）的热参内核本身完全正常（新 `.so` sha256 `e85eb46c` 自注册 `ui_bridges.json`、参数 `restored_from_snapshot=true` 且原值恢复、5 审计源 `unknown=0`），但**本地持仓账本从旧 `position.membin` 恢复（MA701=1、MA705=0）**，未包含停机窗口成交的 22 手，造成策略账本与柜台严重背离（策略误以为自己低库存而继续挂买单，叠加保证金被占，EC 2.5 分钟内累计 440+ 笔 `ErrCode=20018` 拒单；而当前策略内**未实现** `POSITION-DRIFT` 柜台对账告警；UI 的 `position`、`shadow_net`、`pos_bod` 均派生自同一本地账本，三者相等只代表本地账本自洽、不代表与柜台账实相符，因此当时没有任何策略内柜台对账告警能发现这一背离）。
- **保护处置**：13:32:58 立即停机 Runner（未改任何持仓），13:33:39 用 `cancel` 撤光场内全部剩余挂单（撤单前后快照确认持仓未变），把系统冻结在“Runner 停机 + 场内挂单 0 笔”的无新成交安全态。停机后柜台精确持仓为 MA701 多 14、MA705 多 21（期间剩余挂单又成交了少量）、EC 空 1/多 6；本地账本 MA701=1/MA705=0。

**按用户拍板的方案 B 恢复（14:03–14:05 完成）**：
1. Runner 保持停机，`esunny_cleanup --mode clean` 仅指定 `CZCE.MA701:...:0` 与 `CZCE.MA705:...:0`（不传 EC）平掉全部净多仓：一轮 FAK 即成交（MA701 14 手 @3434.00、MA705 21 手 @2989.00，成交价优于原持仓均价），`CLEAN_OK`；独立二次 `check` 确认**柜台 MA701=0、MA705=0、场内挂单=0，且 EC 持仓（`ec2612` 空 1 / `ec2701` 多 6）分毫未变**；
2. 在停机状态下把本地 MA 旧的 `position.membin` 与 `order.membin` 移入备份归档 `/home/ubuntu/projects/wondertrader/dist/backup/ma_zero_recovery_20261223_140515/`（**不删除可回退**；`trade.membin` 与 `trades.csv` 不动，成交历史完整保留），使本地 MA 账本从 0 干净重建；
3. `wt_restart.sh` 启动新纯热参 Runner（新 PID 2146900）：实测 **MA701/MA705 三方（策略账本 `position`、引擎 `shadow_net`、柜台同步锚 `pos_bod`）全部 = 0**，`MA close_basis_valid=True`、`phase=QUOTING`、`qphase=NORMAL`、`halted=False`；**EC 三方均为 6 / -1 完全一致**；热参恢复 `restored_from_snapshot=true`（MA v13 / EC v7 原值不变）；`ui_bridges.json` 自注册 PID 正确；**未实现** `POSITION-DRIFT` 柜台对账告警（故不存在「0 条 POSITION-DRIFT」可作证——UI 的 `position`、`shadow_net`、`pos_bod` 均派生自同一本地账本，三者相等不代表与柜台账实相符，账实核对须停机确认进程退出后独立查柜台持仓与本地 `position.membin` 比对）；MA 拒单归零，残留少量 `20018` 仅来自 EC 且与今早（09 时 5710 笔 / 10 时 2728 笔）既有仿真资金模型现象同源；`t2q_p99` 约 600–704µs（正常基线内）。
4. **口径说明**：因本地 MA `position.membin` 清零重锚，FutuConsole 上 MA 的本地日盈亏显示从 14:05 恢复锚点（0 仓基准）起算；晨间及当日真实成交与柜台结算盈亏仍以柜台结算和本地保留的 `trade.membin`/`trades.csv` 为准。

**以后必须遵守的重启/清场铁律（已同步写入运维手册）**：
1. **绝不在交易时段边界（含午休开盘前 13:29–13:30、早盘开盘前 09:00、10:30 复开等）带着未确认的挂单重启**：边界撤单可能被柜台以 `85002` 拒绝，停进程到重启的十几秒窗口内旧单即会成交且新进程本地账本不会包含它们。
2. 计划外重启优先选 **15:00 收盘后清场完成**或既定 cron 非交易时段；如必须非收盘重启，流程必须是：停 Runner → 在非交易时段之外或确认柜台接受撤单的时刻 `cancel` 到 `working orders = 0` → **`check` 核对柜台持仓与本地 `position.membin` 一致** → 一致才允许 `wt_restart.sh`（绝不把 `CANCEL_OK` 等同于“原来的挂单没成交”，成交也要计入本地账本一致性检查）。
