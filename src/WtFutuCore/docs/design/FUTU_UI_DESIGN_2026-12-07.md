# WtFutuCore 期货做市 UI 项目方案（FutuConsole）

- **日期**: 2026-12-07
- **状态**: 设计稿 v1.0（**部分修订后已落地 P1 只读版，2026-12-23 00:00 上线生产**；P2 控制命令台未实施。对比评审与落地明细见同目录 [`FUTU_UI_REVISION_2026-12-22.md`](FUTU_UI_REVISION_2026-12-22.md)）
- **决策背景**: 经评估（见对话记录），期货做市 UI 放弃对齐 wtpy WtMonSvr 生态（轮询模型无法承载策略级秒级控制），**采用期权做市 optiontrader-ui 的架构蓝本一步到位**。本方案为期货独立实现，与 optiontrader-ui 无运行时耦合，仅复用其架构纪律与部分骨架。
- **第一设计约束**: 期货做市主链路为回调大锁串行基线（`FUTU_CB_LOCK_GUARD`，OCW p99≈18.5µs）——**UI 对策略热路径的延迟影响必须压到纳秒级**，任何 UI 路径不得持有策略大锁。

---

## 一、架构总览

```
WtUftRunner(WtFutuCore) 进程内
  ┌────────────────────────────────────────────────────┐
  │ 策略主链路（大锁串行：on_tick/on_trade/on_order…）  │
  │   └─ 回调尾旁写（~300-500ns/tick，无新锁）           │
  │       ├─ UiSnapshotPage（POD 双缓冲 + SeqLock）      │
  │       └─ UiEventRing（无锁 MPSC 环形队列）           │
  │   └─ tick 头部批顶消费：UiCmdRing（有命令时，预算内）│
  ├────────────────────────────────────────────────────┤
  │ UiBridge 线程（独立，1Hz）                           │
  │   读稳定页→JSON / drain 事件环 / 收命令→入 UiCmdRing │
  └──────────────┬─────────────────────────────────────┘
                 │ 127.0.0.1:8720 (JSON Lines, 仿 option 8710)
  fastapi middleware :8003 (token/readonly/WS/静态托管)
                 │ WS /ws
  React 前端（期货面板集，复用 option 组件骨架）
```

与 optiontrader-ui 的复用映射：

| 组件 | 复用方式 |
|---|---|
| middleware 骨架（fastapi/WS/token/静态托管） | **直接复用**（改连接目标与协议 schema） |
| 前端 WS 服务层/布局框架/组件库 | **骨架复用**（面板按期货需求新建） |
| 命令审计/readonly 门控/CommandBus 线格式 | **纪律复用**（命令集重定义） |
| `check_protocol_sync.py` 协议同步检查 | **工具复用**（双项目共享校验逻辑） |
| 期权快照数据模型（golden/腿/greek） | **不复用**（期货独立 schema，见 §四） |

---

## 二、延迟隔离设计（第一约束的落地）

### 2.1 三条 UI 路径的延迟预算总表

| 路径 | 机制 | 每次开销 | 频率 | 对策略 p99 影响 |
|---|---|---|---|---|
| **上行·状态** | 回调尾旁写 POD 双缓冲（SeqLock 写侧） | ~300-500ns | 每 tick | **<2%**（18.5µs p99 下） |
| **上行·事件** | 无锁 MPSC 环形队列 enqueue | ~100-200ns | 每 order/trade 事件 | <1% |
| **下行·命令** | tick 头部批顶消费（仅队列非空时） | ≤100µs 预算/批 | 仅有人工命令时 | 事件性，可接受 |
| UI 线程读 | SeqLock 读稳定页 + drain | 0（对策略） | 1Hz | **零** |

**设计红线**：UI 线程永不持有 `FUTU_CB_LOCK_GUARD`/`FutuPortfolio::_lock`/任何组件锁；策略热路径永不等待 UI（环形队列满则丢事件并计数，不阻塞）。

### 2.2 上行快照：SeqLock 双缓冲（核心机制）

- `UiSnapshotPage`：**POD 固定布局**（无 std::string/堆指针，定长数组），容量按配置合约数上限（如 16 合约）静态分配；
- 写侧（回调尾，`on_tick`/`on_trade`/`on_order` 现有 `MonitorBridge.maybeFlush` 同位置追加）：
  - SeqLock 写序号 +1（奇=写中）→ `memcpy` 字段块 → 写序号 +1（偶=稳定）；
  - 预算 ~300-500ns（几十个字段的对象拷贝，非全量 JSON）；
- 读侧（UiBridge 线程）：读序号→拷贝→复验序号（不等则重试，1Hz 下几乎必成）；
- **慢变化字段**（配置/hotparam/积压等级/session 状态）由对应慢路径（`applyAll`/`on_session_begin`/积压判定处）写同一页——写频极低，同 SeqLock。

**与备选方案的取舍记录**：
- ❌ UI 线程持大锁拷贝（1Hz×20-50µs 锁持有 = 周期性 p99 抖动源，违背第一约束）；
- ❌ UI 线程持组件细锁——锁竞争面不可控；
- ❌ MonitorBridge 文件中转——文件介质 1Hz 写盘 + GUI 60s 轮询的延迟天花板；
- ✅ 回调尾旁写：热路径增量最小，且**写点与既有 TSC 埋点/积压降级门控同位**，可纳入既有门控体系。

### 2.3 上行事件：无锁 MPSC 环形队列

- `UiEventRing`（容量 4096，单生产者——回调串行化后实为 SPSC，原子读写游标）；
- 事件类型（见 §四 schema）：order/trade/reject/zombie_escalation/halt_change/backlog_change/seed_result；
- **溢出策略**：队列满 → 丢弃 + `_ui_evt_dropped` 计数进快照（前端显示丢失标记，不回压）——UI 观测永远不反压交易主链路；
- 写点：`UnifiedOrderTracker`/`StrategyCoordinator` 的既有状态变更处（回调路径内，enqueue ~100-200ns）。

### 2.4 下行命令：tick 头部批顶消费

- UiBridge 收到命令 → 校验（readonly/白名单/参数）→ **入 `UiCmdRing`（无锁 SPSC）**→ 审计落盘（桥线程写 `commands_audit.csv`）；
- 策略侧 `on_tick` **头部**（`MonitorBridge` 检查之前）drain 命令环：**单 tick 批顶预算 ≤100µs**（超预算剩余命令留待下 tick——命令是人工操作，百 ms 级延迟无感）；
- 命令执行复用既有组件入口（`RiskResumeHelper`/`quoter pause`/`hotparam apply`），**不新增策略内部状态路径**；
- **积压降级对齐**：backlog≥L1 时命令消费照常（人工命令优先于降级省略项——与"报价/硬风控/closeout 永不降级"同级对待）。

### 2.5 生命周期与回退

- 桥仅在 `params.ui.enabled=true` 时创建（**默认 false**）——回测/golden 加载同一 .so 零影响（对齐 option）；
- 快照旁写点用同一 `enabled` 门控（静态分支，关闭时代价为零）；
- 紧急回退：配置关 enabled → 重启即回到纯 MonitorBridge 状态；旁写点代码留痕但静态不可达。

---

## 三、组件设计

### 3.1 UiBridge（策略插件内，新增 `UiBridge.h/.cpp`）

- 独立 `std::thread`，1Hz 主循环：SeqLock 读稳定页 → 组装 JSON（**JSON 构造在 UI 线程**，不在策略路径）→ 写 8720 socket；
- TCP Server（JSON Lines，一行一消息，`seq` 水位去重——协议纪律对齐 option）；
- 重连语义：客户端重连后先发快照再补事件；事件环带游标握手；
- **静默模式**：无客户端时不构造 JSON（快照旁写仍在——纳秒级，可配置 `ui.enabled` 关闭）；回测/golden 强制无客户端；
- 监听 `127.0.0.1:8720`（与 option 8710 错开，同一台机可双 UI 并存）。

### 3.2 middleware（fastapi :8003）

- 复用 optiontrader-ui 的 middleware 骨架：token 鉴权、WS 广播、静态托管、`X-Forwarded-*`；
- `wt_futu_client.py`（对齐 `wt_option_client.py`）：连 8720、seq 去重、断线重连、fills/事件历史补发；
- **安全默认**：`bind 127.0.0.1` + token 必填（吸取 MonSvr 无 token 教训）+ `readonly: true` 默认。

### 3.3 frontend（React，期货面板集）

| 面板 | 内容 | 数据源 |
|---|---|---|
| **仪表盘** | 引擎状态灯（phase/halt 分类/积压等级）、昨收口径日亏 + close_basis 可信标志、行情心跳（EC2701/2612 各自最后 tick 年龄）、preclose 状态 | 快照 |
| **合约报价** | 双腿盘口（bid/ask/量）、持仓（net/avail）、活跃报价层、sticky 状态 | 快照+事件 |
| **套利/网格** | pair z-score、theta 网格带、spread_position、in_flight | 快照+事件 |
| **风控** | VPIN/毒性读数、撤单率/下单流控用量、日亏 vs max_loss 利用率、closeout 状态机 | 快照 |
| **事件流** | 订单/成交/拒单/zombie/halt/backlog 变更实时流（带丢弃计数标记） | 事件环 |
| **操作台（P2）** | 暂停报价/恢复、halt 恢复（RiskResume）、热参编辑（对齐 hotparams_ec.yaml 键）、PANIC 撤单、closeout 触发 | 命令 |
| **审计视图** | 命令历史（谁/何时/什么/结果） | commands_audit.csv 经 middleware |

---

## 四、协议 schema（期货数据模型，独立于 option）

### 4.1 快照（1Hz 全量）

```json
{ "seq": 123456, "ts": 1733568000123, "tdate": 20261208,
  "engine": { "phase": "QUOTING", "halt_category": "REVERSIBLE", "halt_reason": "",
              "backlog_level": 0, "session": "FD0900" },
  "portfolio": { "daily_pnl": -1200.5, "daily_pnl_basis": "close",
                 "close_basis_valid": true, "pos_bod": 5.0,
                 "total_delta": 3.0, "max_delta": 24.0 },
  "contracts": [ { "code": "INE.ec2701", "last": 1077.5, "bid": 1077.0, "ask": 1078.0,
                   "bid_qty": 12, "ask_qty": 8, "net_pos": 3, "avail_pos": 3,
                   "preclose": 1070.0, "md_age_ms": 240,
                   "quotes": { "bid_active": 2, "ask_active": 2, "sticky": false } } ],
  "arb": [ { "pair": "ec2701_2612", "z": 0.42, "spread_pos": 2, "in_flight": 0,
             "grid_band": [1.1, -1.1], "theta_exit": 0.2 } ],
  "risk": { "vpin": 0.31, "toxicity": 0.22, "cancel_util": 0.4, "order_util": 0.3,
            "closeout": "IDLE", "max_loss": 50000, "loss_util": 0.024 },
  "ui_health": { "evt_dropped": 0, "md_feed_ok": true, "td_login_ok": false,
                 "preclose_ok": true, "snapshot_age_ms": 900 }
}
```

（字段集为设计稿；落地时与 `check_protocol_sync.py` 双向校验。）

### 4.2 事件（增量，环形队列 drain）

`order` / `trade` / `reject(errcode)` / `zombie_escalation` / `halt_change(category,reason)` / `backlog_change(level)` / `md_feed_change(ok)` / `closeout_state` / `seed_result`——每个事件带 `seq/ts/code`。

### 4.3 命令（下行，P2 灰度）

| 阶段 | 命令 | 执行点（复用既有入口） |
|---|---|---|
| P1 | `refresh` | 无（桥重发快照） |
| P2-灰度1 | `pause_quoting` / `resume_quoting` | TradingState phase（既有 pause 语义） |
| P2-灰度1 | `set_param(key,value)` | 白名单键 = hotparams 键集（复用 FutuHotParamManager 校验） |
| P2-灰度2 | `halt_resume` | RiskResumeHelper（U3.3） |
| P2-灰度2 | `cancel_all(code)` | stra_cancel_all(fullCode)（B+ 链既有） |
| P2-灰度3 | `closeout_now` / `panic` | CloseoutOrchestrator 触发 + 全撤（最高风险命令，双人确认 UI 交互） |

每命令：readonly 时除 refresh 全拒答；审计行 `{ts,user,cmd,params,rc}` 落 `commands_audit.csv`。

---

## 五、延迟预算与验收测量

| 测量点 | 预算 | 方法 |
|---|---|---|
| 回调尾旁写（SeqLock 写） | ≤500ns | 既有 TSC 埋点体系（test 旁路基准，禁用门控一致） |
| 事件 enqueue | ≤200ns | 同上 |
| 命令批顶消费 | ≤100µs/批 | tick 头部消费处打点（有命令才触发） |
| 快照 JSON 构造（UI 线程） | ≤2ms/秒 | 桥线程自测，与策略无关 |
| p99 回归门 | 策略 p99 劣化 <2% | OCW 基线对比（UI on/off A/B） |

验收门：**UI on/off 的 OCW p99 差异 <2%**，否则旁写点回炉。

## 六、安全设计

- middleware `bind 127.0.0.1` + token 必填（默认拒绝无 token 启动）；
- `readonly: true` 默认；P2 命令需显式 `readonly:false` + 命令白名单 + 双人确认（PANIC/closeout_now 前端二次确认）；
- 命令审计 CSV 永久落盘；
- 端口规划：8720（桥，127.0.0.1）/8003（middleware，127.0.0.1 或 SSH 隧道访问）；
- 与 MonSvr :8080 的关系不变（日级回顾/资金曲线），**职责分工写入运维手册**：MonSvr=回顾、FutuConsole=盘中实时与控制。

## 七、里程碑

| 阶段 | 内容 | 验收 |
|---|---|---|
| M0（~3 天） | UiSnapshotPage/SeqLock + UiEventRing + UiBridge 线程 + 协议冻结 | 延迟预算测量达标；回测 golden 零影响 |
| M1（~4 天） | middleware 改造 + React 仪表盘/合约/事件流（只读） | 实盘只读试运行 ≥1 交易日 |
| M2（~3 天） | 操作台 P2 灰度 1（pause/resume/set_param）+ 审计 | 影子验证（readonly 下 dry-run 记录）→ 灰度 |
| M3（~3 天） | halt_resume/cancel_all/closeout_now/panic + 双人确认 | 演练通过后启用 |

总工期 ~2 周（对齐 option 项目 P1→P2 节奏）。

## 八、风险与回退

| 风险 | 缓解 |
|---|---|
| 旁写点引入热路径回归 | 静态门控 + OCW A/B p99 验收门（§五） |
| 双缓冲布局演进破坏协议 | POD 定长 + 版本号字段 + `check_protocol_sync.py` |
| 命令误操作 | readonly 默认 + 白名单 + 双人确认 + 审计 |
| 桥线程崩溃影响策略 | 线程隔离，策略侧仅原子写（写侧不感知读侧死活）；桥崩溃仅丢 UI |
| UI 观测与真实状态偏差 | 快照带 `snapshot_age_ms`/`md_age_ms` 心跳，事件带 seq（丢弃可见） |
| 与 hotparams 文件通道冲突 | `set_param` 复用 FutuHotParamManager 同一校验/应用路径，单一权威 |

---

## 九、明确不做（边界）

- 不做期权数据模型兼容（golden/greek 不出现在期货协议）；
- 不做 optiontrader-ui 代码级共享运行时（只共享骨架与工具，两 UI 独立部署）；
- 不做 WtMonSvr 替换（保留日级回顾/资金曲线职责）；
- 不做 UI 直接写数据库/绕过 CommandBus 的任何路径。
