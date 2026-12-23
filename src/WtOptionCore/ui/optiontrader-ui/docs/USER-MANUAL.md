# WtOption 监控 UI 操作功能手册

> 适用版本：P1–P3 全量交付 + 2026-12-13 信号健康卡与 cmdSeq 统一重写。设计文档见
> `src/WtOptionCore/analysis/ui-migration-design-2026-11-16.md`；运维发布见 `docs/OPTION_OPS_MANUAL.md`。

---

## 1. 接入方式

### 1.1 公网直连（推荐，服务器已配置）

```
首次（种 cookie）：  http://129.211.5.54:8002/?token=ws-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
之后（直接收藏）：  http://129.211.5.54:8002
```

> ⚠️ **不要带尖括号 `< >`**：`token=` 后只填 token 字符串本身（如 `ws-aimY...`，以服务器 `middleware.env` 中 `WTOPTION_UI_TOKEN` 为准）。若把占位符的 `<` `>` 一起复制进 URL（变成 `?token=%3Cws-...%3E`），鉴权必然失败并返回 **HTTP 403**。

- token 仅首次需要；cookie 有效期 7 天，过期后再带一次 token 即可。
- 无 token 直接打开会显示 `unauthorized`（HTTP 403），属正常拦截。

### 1.2 SSH 隧道（备用，不经过公网）

```bash
ssh -N -o ServerAliveInterval=30 -L 8002:127.0.0.1:8002 ubuntu@129.211.5.54
# 浏览器 http://localhost:8002
```

注意：服务器已启用 token 认证，走隧道也需先访问
`http://localhost:8002/?token=<token>` 一次。

### 1.3 「disconnected」排查（按序）

| 现象 | 原因 | 处理 |
|---|---|---|
| 页面能开但顶部红色 disconnected | 旧标签页（隧道时代打开）停留在失效 origin，或 cookie 未种 | **关闭所有旧标签页**，用 §1.1 首次 URL 重新打开 |
| 浏览器显示 unauthorized 文字 | 未带 token 且 cookie 缺失 | 访问 `/?token=<token>` |
| 首次 URL 也打不开（转圈/超时） | 云安全组未放行 TCP 8002 或本地断网 | 控制台检查安全组；`curl http://129.211.5.54:8002/` 应返回 403 |
| 曾正常，稍后变 disconnected | 网络抖动 | 前端每 3 秒自动重连，通常自愈；长期不治按第一条处理 |

---

## 2. 界面总览

```
┌────────────────────────────────────────────────────────────┐
│ 状态横幅（交易状态色块/RFQ待回应灯/session倒计时/快照龄期）    │
│ 希腊条 + PnL 条（组合希腊值 / 当前/已实现/成交额）              │
│ 健康卡（连接/批延迟/AEP计数/drop计数/TPS/报单统计）           │
│ 到期选择(F1–F8) │ 到期摘要(fwd/atmVol/books/fit) │ 对冲腿     │
├────────────────────────────────────────────────────────────┤
│ [Grid] [Trades] [Analysis] [RFQ]（RFQ 有待办时带红色角标）    │
├────────────────────────────────────────────────────────────┤
│ 命令面板（Refresh/STOP/RESUME/PANIC/qmode/Hot params/日志）   │
└────────────────────────────────────────────────────────────┘
```

数据流：策略进程（1Hz 全量快照 + 事件增量）→ middleware → 浏览器。
订单/成交事件实时推送；快照为权威全量，事件丢失可由下一帧自愈。

---

## 3. 顶部状态区

### 3.1 状态横幅

| 元素 | 含义 |
|---|---|
| 色块大字 | TradingState：`Normal` 绿 / `Recovering` 黄 / `Panic` 红 / `SessionStopped`、`Disabled` 灰 |
| (reason) | 进入该状态的原因（如 `session_stop`、`hotcmd_stop`） |
| channel 灯 | 交易通道（TD）就绪状态 |
| underlying 灯 | 标的行情有效（收到有效 tick） |
| `RFQ 待回应` 灯 / 按钮 | 无待办显示绿灯 + `RFQ 待回应: 0`；有待回应显示黄灯按钮；任一待回应满足紧急条件（`remainMs < 1000ms` 或 `waitMs > rfq_warn_ms`）时变红色闪烁按钮并显示 `⚠紧急数`，**点击可直达 RFQ 页**。有待回应期间按品种播放提示音（`sound.rfq` 每品种 5s 节流、浏览器标签页隐藏时静音） |
| PANICKED 徽标 | 风控熔断中 |
| session stop in m:ss | 距本节收盘撤单线的倒计时（无本节时隐藏） |
| 右侧 age | 快照龄期（middleware 注入）；**>3s 变红** 意味着数据链路异常 |

### 3.2 希腊 / PnL 条

- 组合希腊：Δ Γ ν νTW Θ（`OptionRisk` 权威聚合；无数据时显示 `-`）。
- PnL：当前浮动 / 已实现 / 成交额；红绿着色。
- `LIMITS BREACHED` 红色脉冲徽标 = 风控限位熔断（Greeks/日内亏损/保证金）。

### 3.3 健康卡（四列，2026-12-13 更新）

| 列 | 字段 | 含义 / 告警阈值 |
|---|---|---|
| 组件与信号 | pricer / predictor | 当前定价器类型；方向预测器状态（`ready` / `warmup` / `load_error` 标红） |
| 组件与信号 | alpha signals / risk signals | 已加载信号及权重；**`stale`（输入超时）或 `fault`（连续 3 批非有限输出被摘除）会追加状态后缀并整行标红** |
| 组件与信号 | pred bps / conf / noise、dirPred resolved/hit/mae | 方向预测输出与校准指标（命中数 / 命中率 / MAE） |
| 连接与性能 | conn、snapshot age | 浏览器↔middleware 连接；快照龄期 >3000ms 标红 |
| 连接与性能 | batch p50/p95/p99 µs、aep events | AEP worker 批处理延迟与事件总量 |
| 连接与性能 | queue drops、md overflow / trader depth | 丢数（>0 标红）与队列瞬时深度 |
| 连接与性能 | ui event drops / coalesced | UI 事件 FIFO 溢出 / 快照合并（持续 >10 关注） |
| 交易与风控 | TPS、orders/fills/cxl/rej、fillRatio / cancelRatio | 事务限流与报单生命周期计数 |
| 交易与风控 | risk severity、guard notOK/total、reconcile unknownLive、pnl unreconciled | 风控严重度（≥1 标红）、持仓护栏禁用数、无日志在途单、重启未对账 PnL 合约数 |

### 3.4 到期选择器 / 到期摘要 / 对冲腿

- 到期条：每个到期一个按钮（`F1`–`F8` 快捷键），右侧圆点 =
  **fit 就绪灯**：绿=已拟合，黄=forward 就绪，红=门未开。
  悬停显示 fwdReady/fitReady/books 明细。
- 到期摘要：DTE、远期、ATM vol、vol sprd、分到期 Δ/ν、
  **booksWithBid/booksTotal**（fit 门核心诊断，0 标红）、
  fwd/fit/und 三个就绪 chip。
- 对冲腿：该到期 hedge 合约的买/卖/持仓。

---

## 4. Grid 页（核心盯盘）

### 4.1 列含义（每侧：Call 左 / Put 右）

| 列 | 含义 |
|---|---|
| bidSz / bid | 市场最优买量 / 买价（点击开卖出 Ticket） |
| last | 最新成交价 |
| theo | 理论价（未定价显示 `-`） |
| iv | 隐含波动率 |
| ask / askSz | 市场最优卖价 / 卖量（点击开买入 Ticket） |
| delta | 理论 delta（4 位小数） |
| vshift | `theoVol − atmVol`（Ctrl+V 切换显隐） |
| pos | 净持仓（含 offsets）；**单元格底色=qmode 状态** |
| pnl | 该腿当前浮动盈亏 |

### 4.2 qmode 着色（单元格底色）

| 颜色 | qmode | 含义 |
|---|---|---|
| 深绿底白字 | on (1) | 强制报价 |
| 蓝底 | auto (0) | 自动（默认） |
| 浅绿底 | close (2) | 平仓模式 |
| 红底 | off (-1) | 停报 |

### 4.3 交互

| 操作 | 效果 |
|---|---|
| 点击 bid/ask 价 | 打开 Ticket（带合约/方向/参考价） |
| 双击 pos 单元格 | **单码 qmode 切换**（off↔on；`readonly` 时提示） |
| `F1`–`F8` | 切换到期月 |
| `Ctrl+V` | 显示/隐藏 vshift 列 |
| `↑`/`↓` | 移动选中行 |
| `Esc` | 取消选中 |
| 表头复选框 | vshift 列 |
| `+`/`-`（选中行） | 快速开买/卖 Ticket（以 call 腿为对象） |
| 行单击 | 选中行（高亮） |

### 4.4 readonly 行为

`readonly:true`（当前生产配置）时：Ticket 的价格/数量输入禁用并显示
黄色提示条；双击 qmode 仅提示；命令面板的写按钮置灰。Refresh 永远可用。

---

## 5. Trades 页

- **活跃订单表**（快照权威）：id / 合约 / 方向 / 价 / 量 / 已成交 / 剩余。
  - 双击行 或 点行尾 **✕** → `cancel_order` 撤单（readonly 时隐藏）。
  - 表头 **Cancel all** → 整活单全撤（有确认语义：当前直接执行，P3 版本无二次弹窗，谨慎）。
- **成交卡**：最近 500 笔（新→旧），买绿卖红；含 fills 历史回放
  （重连/refresh 后由桥重发）。

---

## 6. Analysis 页

| 面板 | 内容 |
|---|---|
| Vol smile | 选中到期：C/P 市场 iv（实线）+ theo vol（虚线 = atmVol+vshift）+ atmVol 水平虚线；悬停数据见到期摘要 |
| PnL | 组合 cur/realized 曲线（快照流环形缓冲，约 10 分钟窗） |
| Batch latency | 批处理 p50/p95/p99 曲线（µs） |

回放/复盘时同样可用（快照流天然覆盖回放期）。

---

## 7. 命令面板

### 7.1 按钮

| 按钮 | 命令 | 说明 |
|---|---|---|
| Refresh | `refresh` | 强制立即快照 + 重发 fills 历史（幂等，永远允许） |
| STOP / RESUME / PANIC | `stop`/`resume`/`panic` | 状态机控制；PANIC 后仍可撤单（风控减仓通道保持） |
| qmode on/off/close | `qmode` | **全网格**报价模式（注意影响面） |

### 7.2 Hot params（热参数）

- 白名单 6 键：`wgt_vegaflow / wgt_frontfut_skew / wgt_deltaflow /
  wgt_atmsig / wgt_rollema`（范围 [0,10]）与 `max_tps`（[1,10000]）。
- 输入框 placeholder 显示**当前值**（快照 params 回显）；回车或点 set 提交。
- `sticky_base / improve_retreat_ratio` 等**非热参数被拒绝**（init 期读取，
  热改不生效，白名单直接拦截）。
- 写入走既有热更新通道（有 `share_domain` 时写共享内存指针，否则写成员 +
  同批 `applyHotParams()` 应用），下帧快照即可见新值。

### 7.3 消息日志

ack / 错误 / 快照 / fills / 拒绝 等事件倒序滚动显示（保留 200 条）。

---

## 8. 命令协议参考（运维/调试）

浏览器→middleware 为 JSON；middleware 将浏览器命令的 `cmdSeq` **统一重写为中间件单调递增序号**（2026-12-13 S0-11：与 REST `/api/param` 共用同一序号域，防止浏览器 `Date.now()%100000` 与在途 REST 请求撞号误唤醒；前端 ACK 仅记日志不依赖原序号关联），再转发到桥（127.0.0.1:8710）；桥内翻译成 CommandBus 线格式由 worker 执行，ack 带回 `cmdSeq`。

| JSON | 线格式 | 说明 |
|---|---|---|
| `{"cmd":"refresh"}` | 内置 | 强制快照+fills |
| `{"cmd":"stop"}` / `"resume"` / `"panic"` | `STOP` / `RESUME` / `PANIC` | 状态机 |
| `{"cmd":"qmode","mode":"on\|off\|close\|auto"}` | `QMODE,<mode>` | 全网格报价模式 |
| `{"cmd":"qmode_code","code":...,"mode":...}` | `QMODES,<code>,<mode>` | 单合约报价模式 |
| `{"cmd":"expiry_enable","expiry":YYYYMM,"enable":bool}` | `EXPIRYENABLE,<exp>,<on\|off>` | 单到期月启停 |
| `{"cmd":"qmode_expiry","expiry":YYYYMM,"mode":...}` | `QMODEE,<exp>,<mode>` | 单到期月报价模式 |
| `{"cmd":"fut_qmode","code":"...或ALL","mode":"on\|off"}` | `FUTQMODE,<code\|ALL>,<mode>` | 期货对冲腿开关（`off` 同步撤单） |
| `{"cmd":"order","code":...,"side":"B\|S","price":...,"qty":...}` | `ORDER,<B\|S>,<code>,<px>,<qty>` | 手动下单（全套风控门） |
| `{"cmd":"cancel","code":...}` | `CANCEL,<code>` | 按合约撤 |
| `{"cmd":"cancel_order","id":<localid>}` | `CANCELO,<localid>` | 按单撤（双击撤单） |
| `{"cmd":"cancel_all"}` | `CANCELALL` | 全撤活单 |
| `{"cmd":"set_param","key":...,"value":...}` | `SETPARAM,<key>,<value>` | 热参白名单 + 范围/收窄校验（支持 `key:YYYYMM` 分月参数） |
| `{"cmd":"reset_param","key":...}` | `PARAMRESET,<key>` | 删除单个热参覆盖 |
| `{"cmd":"rfq_respond","rfqKey":"...","cmdSeq":N}` | `RFQRESPOND,<rfqKey>` | 人工优先回应询价（策略实时定价，拒绝传价）；含 `cmdSeq` 时走 JSON 精确 ack 关联（注意浏览器 middleware 会重编 `cmdSeq`，见表下说明） |
| `{"cmd":"rfq_ignore","rfqKey":"...","cmdSeq":N}` | `RFQIGNORE,<rfqKey>` | 人工忽略询价（停止该笔自动回应，在场则撤 pair 并记审计） |

**RFQ 命令的两点协议细节**：
- **线格式（裸 CSV）**：`RFQRESPOND,<rfqKey>`、`RFQIGNORE,<rfqKey>`。`<rfqKey>` 是完整身份键 `交易日|stdCode|rfqId`（如 `20261222|SHFE.cu2701C70000|FQ001`，`day` 与 `rfqId` 之间用 `|` 连接、无逗号）。前端 RFQ 页按钮目前发送的是**裸 CSV**，因此桥回 ack 的 `cmdSeq` 恒为 `0`，前端无法按序号关联（见下方 §11 的红条提示规则）。
- **JSON 方式与 `cmdSeq`**：向 `UiBridge`（`127.0.0.1:8710`）直接发送 JSON `{"cmd":"rfq_respond","rfqKey":"...","cmdSeq":1001}` 时，桥内翻译为线格式并回带 `cmdSeq:1001` 的 ack（直连桥脚本可按 `cmdSeq` 精确配对）。桥会拒绝 `rfqKey` 缺失、长度 `>200` 或含 `,`/`\r`/`\n`/`\t` 的请求并回 `ok:false`。若经过浏览器 middleware，middleware 会把带 `cmdSeq` 的浏览器 JSON `cmdSeq` 统一重编为中间件单调序号再发给桥，前端对 ACK 仍只记日志不按浏览器原序号配对（见 §8 首段）。

REST 入口：`POST /api/param`（body `{"key":"...","value":...}`，需 token cookie），由中间件分配 `cmdSeq` 并等待策略 ack（2.5s 超时）。

下行帧：`hello / snapshot / order / trade / reject / fills / ack / alert / conn_state`（均带 `seq`
或 `cmdSeq`；前端按快照 seq 水位丢弃过期事件）。Analysis 页 `PredChips` 中方向预测命中率标签为 `dirPred hit`（来自真实 `DirectionPredictor` 评估）。

调试：服务器上 `nc 127.0.0.1 8710` 可直接发 `REFRESH` 或线格式命令。

---

## 9. 安全模型

| 层 | 机制 |
|---|---|
| 网络 | UiBridge 仅绑 127.0.0.1（硬编码拒绝非回环，除非 `allow_remote`）；公网仅暴露 middleware |
| 认证 | middleware token（cookie，7 天）；无 token 拒绝非回环绑定 |
| 写门 | 策略侧 `readonly:true`：除 refresh 外全部拒答（桥 IO 层硬门） |
| 参数 | SETPARAM 白名单 + 范围校验；未知/非热键拒答 |
| 审计 | 每条写命令记 `UI cmd: <线格式> -> <结果> (<耗时>us)`（策略日志） |
| 持仓/风控 | 下单走 `executeOrder` 全套风控门（限位/通道/TPS），UI 无旁路 |

---

## 10. 常见问题速查

| 问题 | 答案 |
|---|---|
| 某列全是 `-` | 该字段引擎暂无数据（如未定价 theo/iv）——P1 设计：缺失即 null，不编造 |
| fit 灯红 | 看到期摘要 `books x/y`：x=0 说明无买一行情（fit 门核心）；fwd chip 红说明远期未就绪 |
| age 变灰/红 | >1s 黄、>3s 红：检查策略进程与 middleware 日志 |
| 改 max_tps 不生效 | 确认 ack ok；生效于**下一个 TPS 窗口**；`share_domain` 部署走共享内存 |
| 想临时开放写命令 | 服务器配置 `params.ui.readonly:false` 并重启策略；**验证后立即恢复 true** |
| 服务进程 | 策略 `WtRunner`（dist/WtRunnerOption）；UI `start_ui.sh [start\|stop]`（~/projects/wondertrader/src/WtOptionCore/ui/optiontrader-ui） |

---

## 11. RFQ 询价回应面板与人工接管说明（2026-12-23 新增）

> 位置：顶部标签页第 4 个 **`RFQ`**（与 `Grid` / `Trades` / `Analysis` 并列；各 Tab 常驻挂载仅隐藏切换，切走再切回不会清空表格状态）。参数配置、量纲与单位见 [`docs/OPTION_CONFIG_GUIDE.md` §5.3](../../../../../docs/OPTION_CONFIG_GUIDE.md)，灰度与回退 SOP 见 [`docs/OPTION_OPS_MANUAL.md` §8](../../../../../docs/OPTION_OPS_MANUAL.md)。

### 11.1 顶部义务摘要 chips（全部直接来自后端快照 `rfqObligation`）

| chip | 字段 | 量纲/含义 |
|---|---|---|
| `待回应 N (紧急 M)` | 前端按快照 `rfqs` 过滤 `isRfqPending`（`Received`/`Queued`/`Sending`） | 待回应条数 `N`；其中 `remainMs < 1000ms` 或 `waitMs > rfq_warn_ms` 的为紧急数 `M`（`M>0` 时红底闪烁，`M=0` 黄底）。未开启自动回应时后端直接把新询价置 `Unsupported` 终态，不显示为待回应 |
| `收到` | `received`（当日 `receivedTotal`） | 当日已入账的新询价总笔数（整数笔，跨交易日清零；含因未开开关/非管理合约而标 `Unsupported` 的记录） |
| `已回应` | `answered`（当日 `sentTotal`） | 当日实际发出回应的笔数（含 CFFEX `CoveredByContinuous` 连续覆盖笔数；同一笔只计首次，重复状态迁移不重复计数） |
| `按时` | `onTime`（当日 `onTimeTotal`） | 其中在窗口内发出（`sentMs - recvMs <= rfq_response_window_ms`）的笔数 |
| `回应率` | `responseRate` | `answered / received`（百分比显示，`received=0` 时为 null 显示 `-` 兜底） |
| `按时率` | `onTimeRate` | `onTime / received`（百分比显示） |
| `超时` | `expired` | 窗口到期未发出的笔数（红色警示条件：`>0`） |
| `被拒` | `rejected` | 拒绝类笔数（`Rejected` + `Unsupported`；红色警示条件：`>0`） |
| `拦截` | `blocked` | 风控/限流/溢出拦截笔数（`BlockedByRisk` + `BlockedByRateLimit` + `Overflow`；`Manual` 忽略不计入此项） |
| `p50` / `p95` | `p50Ms` / `p95Ms` | 已发出回应（`sentMs > 0`）延迟 `sentMs - recvMs` 的 P50 / P95 分位数，单位 **ms**（无已发出记录显示 `-`） |
| `连续报价` | `continuousPairs` | 当前持有连续报价 pair 的 OQM 个数（去重统计在场 OQM） |
| `RFQ活跃` | `rfqActivePairs` | 当前有活跃 RFQ pair（`hasActiveRfqPair()`）的 OQM 个数 |
| 右侧 `(readonly — 人工命令已禁用)` | `readonly` | 策略配置 `ui.readonly=true` 时显示，回应/忽略按钮同时禁用 |

> **关于 CFFEX `CoveredByContinuous` 的指标呈现**：CFFEX 由连续覆盖结清时也会记 `sentMs` 并计入 `已回应(answered)` 与 `按时(onTime)`（因为它完成了交易所回应义务，而非发了一笔新 pair），行状态显示绿色 `CoveredByContinuous`，原因列写明 `covered by live continuous quote (CFFEX window rule)`。

### 11.2 逐笔表格列含义（最多展示后端快照给出的 200 条，非终态优先、再按接收时间倒序）

| 列 | 内容 | 高亮 / 提示 |
|---|---|---|
| `合约` | `stdCode`（如 `SHFE.cu2701C70000`） | 等宽字体 |
| `询价号` | `rfqId`（柜台原始询价号字符串） | 鼠标悬停显示完整 `rfqKey` 与接收时间（本地时区 `HH:MM:SS`） |
| `方向` | `direct` 映射：`0`→`双边`（蓝字），`66('B')`→`买`（绿字），`83('S')`→`卖`（红字），其它未知值兜底显示 `双边` | CTP 询价无方向字段恒为 `0`；Esunny `'N'`/`未知` 归一化为 `0`。当前仅展示/审计，不改双边报价性质 |
| `状态` | `rfqStateName(state)` 字符串 | 颜色见 §11.3，悬停显示 `reason` 或状态名 |
| `已等待ms` | `waitMs`（ms） | 超过 **`rfq_warn_ms`**（后端 `rfqObligation.warnMs` 下发，默认 2000ms）红色加粗（表头悬停显示当前阈值） |
| `剩余ms` | `remainMs = rfq_response_window_ms - waitMs`（ms） | `<1000` 变红加粗并浅红底（已超窗口时为负值） |
| `买 价×量` / `卖 价×量` | 回应价量（尚未出单时字段为 `0`/`null`，统一显示 `-`） | 行内 hover 提示 `bidLocalId`/`askLocalId` |
| `reason` | 最近一次状态迁移原因 | 列宽截断，完整内容悬停查看 |
| `操作` | 仅待回应（`isRfqPending`：`Received`/`Queued`/`Sending`）显示 `回应` / `忽略` 两个按钮 | `readonly` 或未连接时禁用；其余状态（含 `Quoted` 留场中）不显示按钮 |

### 11.3 状态徽标配色速查（`rfqStateClass`）

| 颜色 | 状态 |
|---|---|
| 绿色 `bg-green-600`（已回应/成交/窗口覆盖） | `Quoted`（回应 pair 已发在场）、`Acked`（预留，生产不主动发射）、`Filled`（含成交且 pair 终态）、**`CoveredByContinuous`**（CFFEX 由在场连续报价覆盖结清，属终态） |
| 黄色 `bg-yellow-400`（待回应队列中） | `Received`、`Queued`、`Sending`（`Sending` 表示人工优先入队待发送，仍是非终态待回应） |
| 红色 `bg-red-600`（失败/未达成终态） | `Expired`（超窗口未发出）、`Rejected`（被拒/OQM 入队拒绝）、`Unsupported`（模式/开关/合约/网关不支持）、`BlockedByRisk`（风控或价差/最小量义务拦截）、`BlockedByRateLimit`（切换中全局并发预算耗尽）、`Overflow`（单合约队列超 64 溢出） |
| 灰色（取消/人工） | `Canceled`（浅灰 `bg-gray-400`：撤单终态/重置清空）、`Manual`（深灰 `bg-gray-500`：人工忽略） |

### 11.4 `回应` / `忽略` 按钮的前端行为与限制

1. **不弹价格框、绝不传价**：点击 `回应` 弹出 `window.confirm` 二次确认框（文案明确提示“The strategy worker prices from live theo/risk — the browser never sends a price”）；确认后发送 `RFQRESPOND,<完整rfqKey>`。点击 `忽略` 同理发送 `RFQIGNORE,<完整rfqKey>`。策略端 `handleRfqCommand` 用 OQM 当前理论价与风控生成价量。
2. **前置条件与拒绝场景**：桥未连接或 readonly 时按钮禁用（若被强制触发也只弹本地提示、不发送）。后端接受 `RFQRESPOND` 前会校验：策略 `orderManager.option` 开启 RFQ 且 quote 模式、账本存在该 `rfqKey` 且**非终态**、未处于 `Quoted`/`Acked`/`Sending`、未超过 `rfq_response_window_ms`、全局切换预算 `rfq_max_inflight_replaces` 未满、且该笔仍在 OQM 待回应队列（可 `prioritizeRfq` 置顶）。不满足时在 ack 中回错误原因（如 `rfq expired`、`global RFQ inflight budget exhausted`、`rfq not in pending queue` 等）。
3. **失败提示红条的精确规则**（因按钮走裸 CSV，`ack.cmdSeq=0` 无法精确配对）：
   - 前端记录发送时间 `at`，消费全局 `lastAckError` 时只接受 `lastAckError.ms` 落在 `[at - 500ms, at + 10000ms]` 时间窗内的报错；
   - 匹配上则在面板上方显示红底错误条 `RFQRESPOND/RFQIGNORE <rfqId> failed — <ack.err>`，**8 秒后自动消失**，并在发送成功提交浏览器命令时发一条本地 toast（注意 toast 表示命令已交给 WS 发出，不代表策略一定执行成功，需结合 ack 红条/状态变化确认）。
4. **账本只保留近 200 条 UI 展示**：出现大量历史 RFQ 时，较早的非活跃终态记录可能被 200 条展示上限截断（不影响账本当日累计指标 `received`/`answered` 等）；完整逐笔历史应以策略审计日志与柜台回报为准。
