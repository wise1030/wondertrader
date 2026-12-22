# WtFutuCore 期货做市 Web UI 现状审计、方案对比与修订落地（FutuConsole P1-Lite）

- **日期**：2026-12-22（2026-12-23 00:00 完成生产上线与实测）
- **状态**：已评审修订并实施上线（P1 纯只读实时版已上线；P2 控制/热参回写明确暂缓）
- **关联文档**：原设计稿 [`FUTU_UI_DESIGN_2026-12-07.md`](FUTU_UI_DESIGN_2026-12-07.md)（v1.0）；运维手册 [`../../../docs/FUTU_OPS_MANUAL.md`](../../../../docs/FUTU_OPS_MANUAL.md)；参数说明 [`../CONFIG.md`](../../CONFIG.md)

---

## 一、当前期货 Web UI 已实现方案检查（线上实测审计）

### 1.1 线上实际运行形态

当前期货做市线上 Web UI = **wtpy WtMonSvr（FastAPI 版）**：

- 进程：`runMonSvr.py --port 8080 --host 0.0.0.0 --deploy-dir /home/ubuntu/projects/wondertrader/dist`
  （`hermes-venv` Python，监听 `0.0.0.0:8080`；内建 `/mgr/login` 会话登录鉴权，另有 `/wd/alert` 回环告警桥）。
- 页面入口：`/console`（PC）与 `/mobile`（手机），路由含 `/mgr/qrypos`、`qryfunds`、`qrytrds`、`qryportpos`、`qryportfunds`、`qryportperfs`、`qrychnls`、`qrylogs` 等。
- 监控数据库：`dist/monitor/data.db` 中 `groups` 行 `path` 已指向 `/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu`（2026-12-09 收编后修正），
  `groupid=futu_mm`，`mqurl=ipc:///tmp/wt_futu_mm.ipc`（与 `config.yaml` 的 `notifier.url` 一致）。

策略侧数据桥 = `src/WtFutuCore/MonitorBridge.cpp`（`params.monitor.enabled: true`、`flushIntervalMs: 1000`）：

1. **持仓/资金快照**：在 `on_tick` 尾部与 `on_trade` 末尾调用 `maybeFlush(ctx)`，每 1s 一次在**策略回调线程内**直接：
   - 调 `_portfolio->getAllContractsSnapshot()`（持 `FutuPortfolio::_lock` 拷贝全量 `ContractState`）；
   - 用 RapidJSON `PrettyWriter` 格式化 JSON（含堆分配）；
   - `fopen/fwrite/fclose/rename` 写 `generated/stradata/<策略id>.json`（`positions` + `fund` 两段）。
2. **成交流水**：`appendTrade` 在 `on_trade` 回调线程内对每笔成交做 `BoostFile create_or_open_file` → `seek_to_end` → `write_file` → `close_file`（打开-写-关闭文件），写 `generated/outputs/<策略id>/trades.csv`。
3. **资金历史**：`onSessionEnd` 写 `funds.csv`。
4. **展示链路**：`WtMonSvr` 的 `DataMgr` 后台定时读取 `stradata/*.json`、`trades.csv`、`trade.membin`（另有 cron **每分钟**跑 `convert_trades.py` 从 `trade.membin` 重写 `trades.csv`），前端 GUI 再按 HTTP 轮询 `/mgr/qry*` 展示。

### 1.2 当前实现的优点（保留价值）

- **零 socket/网络耦合**：策略只写文件，无网络栈、无外部客户端连接，天然不会被慢连接阻塞（但文件 I/O 在回调线程仍是同步成本）。
- **日级回顾与历史查询成熟**：资金曲线、历史成交、回合统计、组合绩效、日志浏览、文件管理、运维通知面板、MonSvr 告警推送等开箱即用，已稳定运行数月。
- **运维习惯与看板兼容**：团队已熟悉 `/console`，已有 `data.db`、定时对账（`reconcile_journals.py`）和监控联动。

### 1.3 当前实现实测暴露的问题与短板

| 类别 | 实测事实与影响 |
|---|---|
| **策略热路径同步 I/O** | `MonitorBridge` 把 **JSON 格式化 + 磁盘写 + rename** 放在 `on_tick`/`_cb_mtx` 内，把**逐笔文件 open/close** 放在 `TdSpi` 成交回调内（注释写“~30 笔/日”，而 MA 活跃时每日数百上千笔），每一笔都有文件系统抖动风险。 |
| **数据延迟高且口径局限** | `DataMgr` 周期轮询（设计口径 60s）+ GUI HTTP 轮询，盘中状态秒级以下看不到；面板是 CTA 净持仓/资金模型，**看不到做市关键状态**（qphase/phase、停机类别、backlog 等级、closeout 子态、报价参数生效值与来源、`preclose` 有效性、`md_age` 行情心跳）。 |
| **实时事件面板空** | `AGENTS.md:881` 记录“引擎层事件发布点缺失（GUI 实时事件面板空）”——MonSvr 期望的事件推送模型未从策略发出。 |
| **稀疏合约快照停更** | 实测 `stradata/futu_mm_ec_live.json` 文件 mtime 停在 `15:00:00`（EC tick 稀疏，`maybeFlush` 只挂 tick/trade 回调 → 无 tick 时持仓/资金快照不再刷新）。 |
| **日界 `tdate` 易误导** | 23:00 `onSessionEnd` 写出的 `stradata` 曾出现 `tdate=20261222`（取回调传入的会话日期口径），跨夜后文件不更新；`fund.total_profit` 统计的是 `shadow_realized_pnl`（引擎镜像）而非风控同源 `daily_pnl`（昨收锚口径）。 |
| **成交 CSV 双写源** | cron 每分钟 `convert_trades.py` 用 `trade.membin` 整体原子替换 `trades.csv`，同时 `MonitorBridge` 又在追加写 `trades.csv` —— 相邻两次 cron 之间可能出现重复/覆盖交错（历史上非原子覆盖还有断行问题，原子替换已缓解覆盖撕裂，但双写源本身仍是设计冗余）。 |
| **盘中交易控制缺位** | MonSvr 的启停组合走 `WatchDog`/配置文件控制，不适合做市秒级状态观察；不过当前团队共识是**先保证只读实时可见、参数改动走 yaml 单一权威**。 |

---

## 二、UI 重新设计方案（FutuConsole v1.0 设计稿）检查与优劣

原设计文档：`src/WtFutuCore/docs/design/FUTU_UI_DESIGN_2026-12-07.md`（状态原为“设计稿 v1.0，未实施”；`AGENTS.md` 另记 v1.1 思路搁置待实施）。

### 2.1 方案核心

- **进程内**：`UiSnapshotPage`（POD 定长页 + SeqLock 双缓冲）旁写在回调尾（预算 ≤500ns）；`UiEventRing`（4096 无锁环形队列，满丢弃计数）；下行 `UiCmdRing` 在 tick 头部批顶消费（≤100µs 预算）。
- **桥进程**：独立 `UiBridge` 线程 1Hz 读页构造 JSON，监听 `127.0.0.1:8720` JSON Lines；无客户端时静默不构 JSON。
- **外部服务**：FastAPI middleware `:8003`（token、readonly、WS、静态托管）+ 复用期权组件骨架的 **React 19 + TS 前端**（仪表盘/合约报价/套利网格/风控/事件流/操作台/审计视图 7 块面板）。
- **分阶段里程碑**：M0 桥与协议（~3d）→ M1 只读前端（~4d）→ M2 操作台灰度 1（pause/resume/set_param）→ M3 操作台灰度 2（halt_resume/cancel_all/closeout_now/panic），总计约 2 周；保留 MonSvr 做日级回顾。
- **性能验收门**：UI on/off 策略 OCW p99 劣化 <2%。

### 2.2 原方案的优劣分析（结合当前项目现实）

**优势**：
1. **延迟隔离原则正确且清晰**：策略热路径只做 POD 旁写与无锁入队，IO 与 JSON 序列化全部放独立线程，慢客户端不反压交易，SeqLock/环形队列模型比“文件中转 + 60s 轮询”领先一个代际。
2. **只读优先与端口安全纪律好**：默认 `ui.enabled=false`、回测强制不启动、`127.0.0.1` 绑定、token、readonly 默认 true、事件丢弃可观测（`evt_dropped`）、快照年龄可观测。
3. **面板维度贴合做市**：报价参数、backlog、closeout、毒性、昨收锚等字段按期货做市定制，而非硬套 CTA 模板。
4. **职责划分合理**：明确不替换 MonSvr 的日级回顾，避免推翻已有运维生态。

**在当前项目现实下的阻力与风险**：
1. **P2 命令通道风险与现有裁定冲突**：
   - 方案后半段要往策略大锁内引入 `UiCmdRing` 命令执行（pause/resume、halt 恢复、`set_param`、全撤、立即 closeout、PANIC），涉及行情/交易/TdSpi 多源并发恢复语义；当前项目仍处于**大锁基线、P0 清扫与对账未做、多次因状态/并发问题复盘**的阶段，此时开放远程强平/撤单/恢复命令的收益远不抵风险。
   - `set_param` 走 UI 直写与当前明确裁定的 **“热参数持久化维持 yaml 单一权威、UI 回写 yaml v1.1 搁置”** 冲突；若只写共享内存不写文件，重启后漂移，若同时写文件又与 1Hz watcher 回读形成竞态源。
2. **多策略拓扑未细分**：设计按“单进程单桥单快照 `8720`”画（`portfolio`/`contracts` 一个数组），而线上现实是**单 `WtUftRunner` 进程内跑两个独立 `UftFutuMmStrategy`（MA 与 EC）**，各有独立 `_portfolio`、本地持仓与 `hotparams_*.yaml` —— 单一策略级快照页装不下两套独立风控组合（或混在一起重新违背“按子策略独立风控”边界）。
3. **React19 + TS + Vite 工具链成本**：
   - 远端服务器无 `node/npm`；本地开发维护一套期货独立 React 工程 + `check_protocol_sync` 同步工具，对后续日常改动（加一个字段/改个标签）都需要构建发版，而当前期货团队改动集中在 C++ 策略与 yaml 参数，纯读面板用无构建静态页即可满足 1Hz 监控，迭代快得多。
   - 原方案写“复用 option 前端组件骨架”，但期权前端围绕 greeks/IV/到期链/腿 ticket 构建（期权面板数据模型完全不同，原方案 §九自己也声明“不复用期权数据模型”），实际前端复用度主要在 WS client 封装与配色样式而非组件直接复用。
4. **验收工作量**：完整 M0–M3 约 2 周人力，且 P2 命令灰度演练成本高；而当前最迫切的是**立刻有一个不拖累策略、能看清真实持仓/报价/风控/热参状态的盘中实时面板**。

---

## 三、三方方案优劣对比表

| 维度 | 当前方案：MonSvr + 原 MonitorBridge | 原未来设计：FutuConsole v1.0 全量版 | 本次修订实施：**FutuConsole P1-Lite** |
|---|---|---|---|
| 数据刷新链路 | 回调写文件 → DataMgr ~60s 轮询 → HTTP 轮询 | 1Hz SeqLock/事件环 → TCP 8720 → WS | **1Hz SeqLock/无锁事件环 → TCP（每策略独立端口）→ WS（1Hz 合并推送）+ 2s HTTP 兜底** |
| 盘中实时性 | 秒级~分钟级（受文件轮询周期限制） | 1 秒级快照 + 事件流 | **1 秒级快照 + ≤100ms 事件帧** |
| 热路径开销 | **高**：每 1s 回调内 JSON+文件写；每成交 open/write/close 文件 | 低：设计预算旁写 ≤500ns（未实测落地） | **极低且已实测**：快照发布均值 **~80ns**，事件入队均值 **~400–550ns**；关闭时仅一次布尔分支；且把原 MonitorBridge 的文件 I/O 移出策略线程，**净开销低于原方案** |
| 行情静默/非交易时段刷新 | EC tick 稀疏时 `stradata` 停在 15:00 不更新 | 原设计同样把旁写挂在回调尾，无 tick 时段也存在停更风险（原稿未处理） | **已专门解决**：200ms 既有定时器 + `try_lock` 零阻塞心跳门控兜底（tick 静默 >300ms 时 1Hz 补发），收盘后/稀疏合约照常 1Hz 刷新 |
| 策略状态可见性 | CTA 持仓/资金/成交，缺做市细节 | 做市定制面板（引擎/报价/套利/风控/事件） | **做市核心面板**：qphase/phase/halt 分类/closeout/backlog、日亏口径徽标（`昨收锚` vs `镜像口径`）、preclose、`md_age_ms`、账本仓 vs 影子仓、pos_bod 锚、生效 `baseSpread`/`baseQty` 与**来源标签**、yaml 文件 vs 实际生效交叉对照 |
| 控制与写参数 | 通过 MonSvr 既有机制（不适合高频做市精细控制） | P2 命令台（pause/resume/set_param/halt 恢复/强平/PANIC） | **P1 完全不开放控制**：C++ 桥无命令队列，middleware 无 POST 端点，物理只读；参数改动继续走 `hotparams_*.yaml`（1s 生效） |
| 多子策略表达 | data.db 注册多 strategyid，各自独立 | 单桥快照（需自行扩展多策略） | **按策略独立桥**（MA `127.0.0.1:8721`、EC `127.0.0.1:8722`），middleware 聚合同屏展示又保留各自边界 |
| 安全鉴权 | MonSvr 会话登录（`/mgr/login`）+ `/wd/alert` 回环限制 | 桥 127.0.0.1 + token + middleware token | **三重保障**：桥仅 `127.0.0.1` 且支持 token 认证（生产已开启）+ middleware `HttpOnly` cookie token（`?token=` 一次后自动 302 隐藏 URL 口令）+ 密钥只放 `chmod 600` 的 `futu_ui.env` 不进 `ps` |
| 前端维护成本 | 官方 Vue 静态包（不可定制做市字段） | React19 + TS + Vite + Tailwind 工程 + 协议同步脚本（远端无 node） | **纯 HTML/CSS/原生 JS 三个静态文件**（零 npm 构建、零外部 CDN，改字段直接同步静态文件秒级生效） |
| 开发上线周期 | 已有 | 估 ~2 周（M0–M3） | **本次已上线生产并通过端到端实测** |

---

## 四、修订后实际落地的架构与改动明细

### 4.1 C++ 策略侧（新增 `FutuUiBridge`，`MonitorBridge` 异步化）

- **新增文件**：
  - `src/WtFutuCore/FutuUiBridge.h`：纯 POD 定义（`FutuUiSnapshotData`、`FutuUiContractItem`、`FutuUiEvent`，全部 `static_assert(is_trivially_copyable)`，无 `std::string`/堆指针），`UI_MAX_CONTRACTS = 16`。
  - `src/WtFutuCore/FutuUiBridge.cpp`：
    - **SeqLock 快照页**：单个 `alignas(64) std::atomic<uint64_t> _seqLock` 保护一次 POD `memcpy`（写侧两次原子序号 + release 屏障，读侧 acquire 重试）；首次未发布前 `readSnapshot` 返回 false 不推空数据。
    - **无锁事件环**：Vyukov 有界 MPMC 队列（`RING_CAP = 1024`），生产者 `fetch/CAS` 抢槽、满立即返回 false 并累加 `_dropped`，绝不自旋等待；IO 线程消费时分配严格递增 `seq` 下发，客户端可去重。
    - **状态差分事件**：在 1Hz `publishSnapshot` 内比较上次快照（仅工作线程读写 `_lastPub`，零锁），自动产出 `phase_change`、`halt_change`、`closeout`、`backlog`、`basis_change` 五类事件，无需在 20 处风控代码里插桩；另在 `on_trade` 既有位置接 `pushTrade` 发成交流事件。
    - **独立 IO 线程**：非阻塞 socket、`poll(100ms)`、自管道 `stop` 唤醒、仅绑定 `127.0.0.1`；每客户端 `outbuf` 上限 256KB（超则断开慢客户端），快照积压 >64KB 时合并跳帧（`_coalesced` 计数）而不发旧帧；仅序列化在 IO 线程用 RapidJSON `Writer`（紧凑 JSON，含 NaN/Inf 守卫 `safeD`）。
    - **协议命令**：只接受 `auth`（当配了 token）、`ping`、`refresh`（只读重发当前快照）；其余一切 `cmd` 回 `{"type":"error","msg":"readonly bridge: write commands disabled"}`。
- **静默期快照兜底（上线实测中发现并补齐的关键点）**：
  - 首次 23:55 上线验证时已过 23:00 夜盘收盘，`on_tick` 完全不来，只挂在 `on_tick` 尾的快照一直未发布，导致桥 `hello`/认证正常但无快照。
  - 修复：**复用现有 `closeoutTimerLoop`（200ms 周期，不新增任何线程、不改动 closeout 业务逻辑）**，在 closeout 分支提前 `continue` 之前加入独立 UI 兜底块：仅当 `ui` 启用、`nowS >= _ui_next_pub_ms`、且最近 tick steady 心跳距今 >300ms（或无 tick）时，用 `std::unique_lock<std::recursive_mutex>(..., std::try_to_lock)` **非阻塞试拿** `_cb_mtx` 调 `publishUiSnapshotIfDue`（内部 1Hz 节流）。拿不到锁立即跳过，tick 绝对优先。
  - 结果：收盘后、盘前、停机、EC 稀疏行情等任何无 tick 场景下，UI 仍稳定 1Hz 收到新快照，`md_age_ms` 如实反映距离最后 tick 的时间（从未收到 tick 显示 `-1`）。
- **`MonitorBridge` 异步化（降低现有开销）**：
  - 接口签名完全不变；`init` 时启动一个后台 writer 线程并预计算输出路径（移除热路径首次 `create_directories`）；`~MonitorBridge()` / `stop()` 幂等排空并 join（在策略析构最前面显式调用）。
  - `maybeFlush` 到点时仅在策略侧构造轻量 `BookSnap` POD（最多 32 条）丢进 `_latest_snap` 置脏并 `notify_one`（**约几微秒/秒**，临界区只有一次 POD 拷贝）；JSON `PrettyWriter` 格式化与 `tmp+rename` 写 `stradata` 全由后台 writer 线程完成，**文件 schema 与原契约逐字段一致**（`positions[]` 的 `details` 11 个字段与 `fund` 5 个字段完全保留）。
  - `appendTrade` 改为 POD `push_back` 进预留 `vector`（锁内仅一次小结构拷贝，`~百 ns`），writer 线程锁内 `swap` 预分配 vector（指针交换 O(1)），锁外批量一次 `fwrite` 写 CSV；队列上限 10 万条防磁盘故障无限涨内存。
  - `onSessionEnd` 优先采用 `ctx->stra_get_date()` 并参考最近 flush 交易日，避免传旧日期导致 `tdate` 倒退。

### 4.2 配置（`config.yaml` 各策略 `params.ui`）

```yaml
ui:
  enabled: true          # 默认 false；回测强制不启动
  port: 8721             # MA = 8721，EC = 8722（与期权 8710 错开，仅绑 127.0.0.1）
  intervalMs: 1000       # 500..5000ms 夹取
  token: "<生产口令>"     # 生产已启用；桥回环通信也要求认证
```

- 已验证 `CONFIG-AUDIT`：`config.yaml@futu_mm_ec_live` 与 `config.yaml@futu_mm_ma_live` 的 `ui` 四个键全部计入 `read`（`read` 从 81 增至 85，`present` 94），全部源 **`unknown=0 read_missing=0`**。

### 4.3 Middleware 与前端（`src/WtFutuCore/ui/futu-ui/`）

- `middleware/futu_ui_client.py`：asyncio JSON Lines 客户端（4MB 行缓冲上限，指数退避 1→30s 重连；收到 `authed ok:false` 标记 `auth_failed` 防止无意义风暴重连误导状态）。
- `middleware/main.py`：FastAPI 聚合多桥（`WTFUTU_BRIDGES` 配置），每 1s 向已连接 WS 客户端广播合并状态（带消费侧计算的 `snapshotAgeMs`、`bridgeRecvAgeMs`、增量 `midSeq` 事件流）；
  后台每 5s 用 `asyncio.to_thread` 只读解析 `hotparams_*.yaml` 与 `config.yaml` 供前端交叉对照（绝不在事件循环里同步读文件，也绝不写文件）；
  提供 `GET /api/health`、`GET /api/state`（WS 断开时前端自动降级 2s 轮询），**无任何 POST 写接口**。
- 鉴权：与期权同款 `_token_guard` —— 首次 `?token=...` 验证后种 `HttpOnly; SameSite=Strict` cookie 并 **302 重定向到无 token 干净 URL**；WS 校验 cookie；生产监听 `0.0.0.0:8003`（浏览器可直接访问），桥始终 `127.0.0.1`。
- 前端 `web/{index.html, app.js, styles.css}`：深色交易面板，零外部依赖；展示策略卡片、全局告警条（桥断线/快照陈旧/停机/日亏锚缺失）、合约明细表（含盘口宽度 t、`preclose` 缺失标黄、`md_age_ms` 颜色阈值、账本仓与影子仓差异标记、`pos_bod`、生效参数与四种来源徽标）、yaml 期望 vs 实际生效交叉对照表（按与 C++ 完全相同的四层规则推算，不一致亮琥珀色）、实时事件流（按策略/类型筛选，显示事件丢弃计数）。

### 4.4 生命周期与运维守护

- 策略析构函数 `~UftFutuMmStrategy` **最先**调用 `_ui_bridge.stop()` 与 `_mon_bridge.stop()`，再停 closeout 定时器，避免悬垂线程访问已析构对象。
- Middleware 部署在永久目录 `/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/`，`start_ui.sh` 只管理自身 `uvicorn main:app`（pid 校验进程名防误杀）；`futu_ui.env` 权限 `0600`。
- 新增 `scripts/deployment/futu_ui_guard.sh`（端口在听即活不重启；拉不起累计 5 次自动暂停防刷日志），crontab 已增加一行 `*/2 * * * *`（diff 验证仅 +1 行，原有 crontab 全部保留）。

---

## 五、性能预算与实测数据（不显著影响策略与系统性能的证据）

### 5.1 单测微基准（Release `-O2`，原生 Linux 构建）

测试 `FutuUiBridgeTest.HotPathPublishCostBenchmark` 连续 50,000 次实测均值：

| 操作 | 预算 | 实测均值 | 备注 |
|---|---|---|---|
| `FutuUiBridge::publishSnapshot`（仅 SeqLock 页写入 + 差分事件判断的纯内存步骤） | ≤500 ns（桥内步骤预算） | **80–100 ns** | 这是桥内写入步骤本身；策略侧完整组装（`getAllContractsSnapshot`、聚合并发锁、批量来源标签 map 快照等）发生在 1Hz 一次的 `_cb_mtx` 内，量级为数 µs/秒（约万分之一秒），详见 §八实测说明 |
| `pushTrade`（事件入队，含环满丢弃路径压测） | ≤500 ns（原稿目标） | **394–550 ns** | 仅在真实成交时触发（每笔一次），且替代了原来每笔几十~几百 µs 的文件 open/write/close |

### 5.2 生产进程实测（2026-12-23 00:00 上线后）

- **线程级 CPU（10 秒窗口采样 `/proc/<pid>/task/*/stat`）**：Runner 内 21 个线程中，新增的 UI 桥 IO / 异步写盘相关后台线程各自仅 **0.1%–0.3% 单核**（原有框架行情自旋线程 `~98.9%` 为既有基线行为，与 UI 无关）。
- **Middleware 进程 CPU**：连续 10s 采样约 **0.9%–1.0% 单核**（两个桥 1Hz 汇聚 + 静态托管），内存约 0.3%（几十 MB）。
- **策略热路径净收益**：虽然新增了 UI 快照旁写，但由于把原 `MonitorBridge` 的“回调线程内 JSON 序列化 + 磁盘 rename”和“逐笔 CSV open/write/close”全部移到了后台线程，**策略热路径的净 I/O 负担比改造前更低**。
- **交易与风控无损**：上线期间 0 `TRADING_HALTED`、0 `LOSS_CRITICAL`，`pos_bod` 持仓恢复重锚全部正常，7 源配置审计 `unknown=0 read_missing=0`。
- **交易时段 p99 复核建议**：当前上线时间已过夜盘收盘（无行情 tick），明早开盘后可对比 `[PERF] kpi` 行的 `t2q_p99`（或 `Tick-to-Quote` summary）与原日盘基线；若发现可见劣化，只需把对应策略 `params.ui.enabled` 改为 `false` 重启即可回退（旁写静态关闭，代码零副作用），或先调大 `intervalMs` 至 `2000`。

---

## 六、P1 之后仍需拍板的事项（本次明确未做）

1. **P2 交易/风控控制命令**（pause/resume、halt 恢复、全撤、PANIC、closeout_now）：涉及远程停机恢复与强平风险，须待 P0 稳定性收口（旧单清扫/停机撤单/账实漂移告警）后再单独评审灰度，不与本次只读 UI 混做。
2. **UI 热参编辑/写回 yaml**：当前用户已裁定热参持久化以 yaml 为单一权威，且 `hotparams` 文件 watcher 1Hz 回读共享内存；若开放 UI 写参必须同时原子写 yaml 并处理多写入者冲突，故本次只做**文件热参 vs 实际生效的只读对照**（已解决“以为改了其实被覆盖/拒收”的观测盲区）。
3. **完整 React SPA 工程化**：如未来面板复杂度超出纯静态页维护能力（例如需要多图联动 K 线、复杂表单校验），再考虑引入期权同款 Vite 工程并复用本次已稳定的快照/事件协议 schema，上层前端可平滑替换而策略侧 C++ 桥完全不用改。

---

## 七、公网可达补充与 MonSvr `/futu` 入口（2026-12-23 00:34 上线）

用户实测 `:8003` 浏览器打不开，排查确认：
1. 服务器侧 FutuConsole 中间件与策略桥完全正常（本机 `127.0.0.1:8003` 几毫秒返回），**根因是腾讯云安全组未放行入站 TCP 8003**（本机 `iptables` 无 8003 规则；公网侧 `22/8002/8080/8081` TCP 可达而 `8003` 超时）。
2. 为避免要求用户立刻去改云安全组，新增 `middleware/monsvr_proxy.py` 把只读面板反代挂载到已放行的期货 MonSvr `:8080` 的 **`/futu`** 前缀（前端静态/接口/WS 全部改为基于 `document.baseURI` 的相对解析，一套文件同时兼容 `/` 直连与 `/futu/` 子路径）。
3. **修掉一个反代安全陷阱**：初版用长驻 `httpx.AsyncClient` 转发，其内部 cookie jar 缓存了带 token 用户的 `Set-Cookie` 并自动附给后续请求，造成短暂鉴权绕过；已改为**每请求独立空 cookie jar**（同时防跨请求共享），并经公网“客户端 A 登录后再用无 cookie 客户端 B 请求必须 403 + 无 cookie WS 零消息关闭”实测验证通过。
4. 查明期货 MonSvr 由 systemd 单元 **`wt-monitor-turtle.service`** 托管（命名历史遗留，但 ExecStart 就是期货 8080 的 `runMonSvr.py`）；重启 MonSvr 统一用 `sudo systemctl restart wt-monitor-turtle.service`。

---

## 八、二次全面复核发现与修正（2026-12-23 01:01 修复上线）

按“设计 → C++ 并发 → 策略接入 → 异步写盘 → 中间件/前端 → 安全与运维闭环”逐行复核，发现并当场修复了以下真实问题（**均已通过测试并在生产验证**）：

| # | 严重度 | 复核发现的问题 | 修正方案与验证 |
|---|---|---|---|
| R1 | **中（形式 UB）** | `_ui_next_pub_ms` 为普通 `uint64_t`，在 `closeoutTimerLoop` 里**未持 `_cb_mtx`** 预读（`nowS >= _ui_next_pub_ms`），而在 `on_tick` 内持锁写——C++ 标准下构成跨线程非原子 data race（形式 UB，尽管 x86 对齐读实践上不撕裂） | 改为 `std::atomic<uint64_t>`，所有读写用 `memory_order_relaxed`；编译测试通过 |
| R2 | **中（观测失真）** | `on_tick` 中 `_channel_ready == false`（如结算卡死/断连）会**在函数前部早退 `return`**，而 tick 时间戳原放在 `on_tick` 末尾更新——行情 feed 其实还在推 tick，页面 `md_age` 却不断增长变红，并误导定时器兜底频度 | 把 per-合约 `last_tick_wall_ms` 与 steady 心跳移到 `FUTU_CB_LOCK_GUARD()` 之后、早退分支**之前**（仅 UI 开启时一次原子分支+2 次时钟读）；`publishUiSnapshotIfDue` 改为传入已读好的 `nowSteadyMs`，消除原先每 tick 读 3 次时钟的冗余（降为 2 次） |
| R3 | **中（大锁内分配开销与性能口径夸大）** | ① `getQuotingSourceTag` 每次调用内部都调 `getActivePerContractHot()` **新建 `unordered_map`**，每策略每秒 4 次 map 堆构造 + 字符串分配，发生在 `_cb_mtx` 内；② 此前基准只测了桥内 `memcpy` 的 80ns，容易让人误以为整个快照发布只占 80ns | 新增非虚 `getQuotingSourceTagsBatch`（**每次发布只构一次** activeHot 快照，返回字符串字面量指针、零字符串堆分配、输出 vector 预留容量），保持 `getQuotingSourceTag` 接口兼容；`FutuHotParamManager` 非虚接口改动不改类布局/vtable；新增一致性单测，并在上文修正性能口径表述 |
| R4 | **中（观测盲区）** | 无客户端在线时，IO 线程照常把无锁事件环 drain 掉丢弃，但**不计入任何计数**——原页面“事件丢弃=0”会让运维误以为断线/无人看期间的事件都保留了；另外新接入客户端不重放历史事件原稿也未写明 | 新增 `_evtNoClient` 原子计数与 JSON `ui_health.evt_no_client`，无客户端时 drain 后直接计数**连 JSON 都不构造**（更省 CPU）；前端明确显示“环满丢弃 X / 无监听未投递 Y”并注明不缓存历史事件。新增单测验证 5 个离线事件计入 `evt_no_client` 而 `evt_dropped` 保持 0 |
| R5 | **中（安全 fail-open 隐患）** | 中间件绑定非回环地址（`0.0.0.0`）若 `WTFUTU_UI_TOKEN` 意外为空（如 env 文件路径配错），原实现只打 WARN **照常裸奔开放不带口令面板**（且会经 MonSvr `/futu` 反代对外暴露） | 改为 **fail-closed**：lifespan 启动直接 `raise RuntimeError` 拒绝启动，端口不打开，guard 连续失败 5 次自停。在独立测试端口 `18099` 实测退出码非零、`18099` 未监听 |
| R6 | **中（健壮性/运维闭环）** | ① 卡死/慢浏览器会让 `broadcaster_loop` 的 `await ws.send_text` 无限挂起，拖慢所有其他浏览器；② `auth_failed` 口令错误时 1s 退避重连刷日志且状态在 `connecting/auth_failed` 间闪烁；③ `deploy_ui.sh` 部署 `monsvr_proxy.py` 时只重启了不用它的 futu-ui 中间件，运维会误以为 MonSvr 已加载新代理代码 | ① `ws.send_text` 包 `asyncio.wait_for(..., timeout=1.5)`；② `auth_failed` 固定 30s 慢探且状态锁定直到 `connected`（运维改对 token 后 ≤30s 自动恢复，无需重启）；③ `deploy_ui.sh` 末尾显式打印 `monsvr_proxy.py` 需 `sudo systemctl restart wt-monitor-turtle.service` 生效的提醒（仍默认绝不自动重启 MonSvr） |
| R7 | **低（C++ 边界细节）** | ① 未认证空闲 TCP 连接永不超时，理论上可占满 8 个客户端名额；② `POLLHUP` 在读取 socket 剩余缓冲前即判死，半关连接最后一行会被丢；③ `sendCurrentSnapshot` 失败不标 `dead` 延迟清理；④ 未开 TCP keepalive | ① 未认证连接 5s 未完成握手自动关闭（单测实测 5.12s 被回收且槽位释放后新认证客户端正常连入）；② `POLLHUP` 先 `recv` 读完并处理完缓冲行再关闭；③ `sendCurrentSnapshot` 失败置 `c.dead=true`；④ accept 时开启 `SO_KEEPALIVE` |
| R8 | **低（前端与对照细节）** | ① `fmtNum` 正则 `/\.?0+$/` 对 `d=0` 整数会把 `"100"` 抹成 `"1"`（地雷函数），`"1.20"` 去零不一致；② yaml 对照遇 `expBs===null`（基准未读到）判为“一致”；③ middleware 静态对照未读 snake_case 别名（`base_spread`/`base_qty`），与 C++ `readNamedDouble` 不一致会误报偏差 | ① 重写 `fmtNum` 并用 node 验证 `100/1.2/3/3006.5`；② `exp===null` 显示灰色中性“基准缺失”徽标；③ middleware 别名读取改与 C++ `has(k)` 同序的 `baseSpreadTicks>baseSpread>base_spread`、`baseQtyLots>baseQty>base_qty` |

**复核后测试与上线结果**：全量 `TestUnits` **291 过**（新增 3 个复核测试，仅历史遗留 `test_allday` 失败），`TestUnitsUft` **20/20**；01:01 收盘后重启上线，Runner 单实例、`pos_bod` 全部重锚、7 源审计 `unknown=0 read_missing=0`、0 停机告警，公网 `/futu/` 鉴权隔离与 WebSocket 测试全部通过。

---

## 九、复核后仍保留的已知局限与取舍（未强行改动，诚实列出）

以下事项属**有意的 P1 边界取舍**或**极低风险技术折中**，未在本次强行改动，列出供运维/后续设计知晓：

1. **断线/无人看期间的事件不回放**：为避免重连回放造成成交重复显示、也为了不在策略侧维护历史快照缓存，桥不做事件历史重放。补偿手段：当前状态永远由 1Hz 快照真实呈现（停机/相位/持仓不会漏），历史事件累计缺失量由 `evt_no_client` 明示；如需查断线期逐笔成交，用 `trade.membin` 或 MonSvr 历史成交查询。
2. **SeqLock 非原子 `memcpy` 的严格 ISO C++ 语义**：与 Linux 内核 `seqlock` 和高频行业快照惯例一致（原子序号 + fence + 复核在 x86 TSO 与 GCC/Clang 编译屏障下实践正确），但严格 ISO C++ 把非原子对象读写重叠定义为 UB。单测做了数千次并发读写零撕裂验证；若未来要求纯形式合规，可改为双缓冲 + `std::atomic` 索引交换（无需 SeqLock，写侧多一次缓冲切换开销）。
3. **`EventCell` 未做 64B cache line 对齐**：相邻 8 个槽位的原子 `seq` 共享 cache line，极高并发多生产者下有轻微 false-sharing。实测高压入队均值 ~0.4µs（低于预算），且本策略成交事件频率低（远低于 tick），非实际问题。
4. **MonSvr 既有 `trades.csv` 双写源**：cron 每分钟 `convert_trades.py` 用 `trade.membin` 原子重写 `trades.csv`，异步 `MonitorBridge` 同时追加写。除分钟边界附近可能短暂重复外，`os.replace` 瞬间若撞上 writer 已打开的 `fopen("ab")`，该批小量追加会落在旧 inode 上，但**下一分钟 cron 用 `trade.membin` 重写会自愈**（`trade.membin` 为引擎完整成交记录）。彻底单写源需后续确认 MonSvr `DataMgr` 读取依赖后二选一（本次保持原契约未动）。
5. **MonSvr `stradata` 触发时机仍挂 tick/trade**：异步化只把写盘移出策略线程，`maybeFlush` 的触发仍在 `on_tick`/`on_trade`（非交易时段持仓不变，文件 mtime 不刷新属合理静默；FutuConsole 则由定时器照常 1Hz 刷新，两者分工清晰）。
6. **UI guard 与手动停机维护的天然冲突**：`futu_ui_guard.sh`（与期权 `ui_middleware_guard.sh` 同设计）只要发现 `:8003` 不在听就会拉起。若需长时间手动停 UI 维护，先临时注释 crontab 里 `futu_ui_guard.sh` 那一行，维护完再放开。
7. **Token 首次 URL 可能残留浏览器历史**：`?token=` 302 跳转已清地址栏，但跳转前含 token 的初始 URL 在部分浏览器历史中仍有记录（与期权 UI 一致）。介意者可在首次访问后清除该条历史；后续若要根除可改为 URL fragment `#token=` 前端读取或表单登录。
8. **明文口令存储**：`ui.token` 存于 `config.yaml`、`futu_ui.env`（后者 0600），与服务器既有 `tdtraders.yaml` 明文交易密码同一安全基线，依赖主机与 SSH 权限保护。
9. **`baseParamsFile` 静态对照局限**：middleware 做静态期望对照时直接读 `config.yaml` 原文，未在 Python 侧复现 `baseParamsFile` C++ 合并。若未来启用了 `baseParamsFile` 且全局报价参数写在公共模板里，对照页对应“期望”会显示空并给出灰色“基准缺失”（已修成绝不误报绿“一致”）。当前生产未启用 `baseParamsFile`。
10. **交易时段 `t2q_p99` A/B 对比尚未跑**：两次上线都在夜盘收盘后完成，目前证据是微基准 + 后台线程 CPU + 逻辑无锁不反压论证；明早开盘后在正常报价期对比 `t2q_p99` 即可收尾性能验收（回退开关：`params.ui.enabled: false` 重启）。