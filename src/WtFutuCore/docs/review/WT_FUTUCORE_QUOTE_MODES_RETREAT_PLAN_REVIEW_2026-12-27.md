# WtFutuCore 三报价模式（A/B1/B2）单层统一与 Retreat 硬检验定稿方案（v2.0）

- **文档版本**：**v2.0（当前唯一有效定稿）**
- **文档日期**：2026-12-27
- **状态**：**v2.0 已按拍板实施完成 · C++/Python 单测与确定性回测矩阵全部通过（结果见文末第 9 节） · 未 commit / 未 push / 未部署线上**
- **取代说明**：本版本**完全取代**同文件 v1.0 / v1.1 中的业务设计（旧版中「A/B1 剥离 retreat」「B2 保留多层 flexible 梯子」「B2 使用层内退锚」「`fill_retreat_enabled` 开关」等表述**全部作废**；本版严格以用户最新拍板的统一 retreat 硬检验与主/ scout 归位为准）。
- **适用路径**：业务规则仅涉及 `src/WtFutuCore/` 与 `src/TestUnits/`；不改框架/柜台目录（`WtBtCore`、`WtCore`、`TraderEsunny`、`TraderCTP`），不改 `IUftStraCtx` 虚表，不拆 `_cb_mtx`。

### 全局红线纪律（全程不变）
- 不 commit、不 push、不部署线上、不改线上配置/文件/进程；
- `maxConsecutiveSameSide` 线上数值 **`5` 不动**（本版不捆绑任何同侧熔断行为变更）；`pre_settle` 绝不顶替 `pre_close`；不解析柜台错误码/错误文本；不伪造 `on_entrust(true)`；`is_my_order` 跨策略隔离与 `position.membin` 不动；强平/closeout/taker/纯平仓通道永不被 MM 门禁卡死；
- 策略报价价格与库存信号遵守 `AGENTS.md` 的 **delta 口径**边界，报价触发不拿 `maxPosition` 作归一化分母；
- `AGENTS.md` 只**纯追加**（断言前缀字节与 sha256 不变）；文件修改用同目录临时文件校验后 `os.replace` 原子替换；头文件/类布局变更后在 Linux 原生 ext4 **全新空目录全量重编 `.so` 与全部测试二进制**。

---

## 1. 用户拍板定稿要点总览（本版一切设计以本节为准）

1. **主报价结构全部单对化**：A、B1、B2 的主做市报价都只有**一对主报价（一买一卖两条主腿）**，主报价不存在多层梯子。**多层问题属于可选的 scout 探测单**，scout 有自己的独立业务逻辑，与主做市业务分离。
2. **三模式本质差异只在「做市义务刚性 / 通道 / 单腿能力」**：
   - **A**：原生 `stra_quote` 原子报价对（双腿等量满手数，物理上不能单腿 0 手）；
   - **B1**：普通 `stra_buy`/`stra_sell` 限价单，**标准双边做市义务**（非豁免时段满手数挂出，受 `W_max` 宽度约束）；
   - **B2**：普通 `stra_buy`/`stra_sell` 限价单，**不需要完全满足做市义务、可以挂单边**——**价格来源、手数规则、retreat 逻辑、保有判据与 B1 完全一样，唯一区别是 B2 按单腿独立准入/保有/停报（允许只挂一条腿、不要求两腿装进 `W_max`）**。
3. **A/B1（以及 B2 主腿）必须有 retreat 业务逻辑硬检验（三主模式同一套公式）**：
   - 某一边主腿成交后，**该方向单腿**往保守方向退后 **N 个 ticks**（买成交 → 该方向买价上限 `最新买成交价 - N*t`；卖成交 → 该方向卖价下限 `最新卖成交价 + N*t`）；
   - 这是一个**必须满足的硬业务逻辑检验**，**保持时间 T**（冷却期内同方向再成交则刷新最新成交价并续期）；
   - **超出时间 T，清空该方向最新成交价，不再检验该逻辑**（两侧方向相互独立，互不覆盖、互不清除）；
   - retreat 不是上游 `l0` 软压参考，而是**内钳与保有检查的硬不等式边界**。
4. **因 retreat 后退导致装不进允许最大报价宽度 `W_max` 时的处理（A / B1）**：
   - 触发风控逻辑：**暂停双边报单**；
   - **由下一个 tick 在行情线程（`processQuoting`）驱动重新定价、检验是否符合要求；如果再次符合就开始报单**；不符合则继续暂停，直到某 tick 检验符合或 retreat 冷却 T 到期清空后恢复；
   - B2 因允许单腿、无 `W_max` 成对宽度联考，不发生「成对超宽整对停」：仅单腿自身价格区间无法满足（如 retreat 与 teenie/硬防穿冲突）时**只停该单腿**，另一腿照常。
5. **部分成交整对撤与重算线程分工（A / B1 / B2 主报价一致）**：
   - 部分成交（含全成）后**立即整对撤主报价双腿剩余挂单**（防继续逆向成交）；
   - **撤单逻辑在成交回报线程触发**（成交回调只记 retreat 锚、发撤单/记状态，**绝不发新报价单、不重算挂单**）；
   - **重算并挂单统一放在下一个 tick 到来的行情线程 `processQuoting`**（用最新盘口 + 成交后已入账最新持仓 skew + retreat 硬检验计算；撤单未确认前由槽位/状态机自动拦截不叠单，撤成清槽后下一拍检验通过即挂）。
6. **Scout 单规则（可选插件，默认全部关闭）**：
   - scout 是可选配置，**默认全部模式关闭**（`scoutEnabled=false`）；
   - **一旦配置了 scout 单，scout 成交时必须把主做市逻辑报单一同撤掉**（强制连带撤，不再由旧 `scoutEscalateMain=false` 关闭）；同时快撤剩余 scout 单；
   - scout 成交**不触发主报价 retreat 锚**（主 retreat 只由主做市腿自己的成交刷新）；scout 成交后**不在成交回报线程立即重挂主单**，主报价重挂统一交下一 tick 行情线程 `processQuoting`。

---

## 2. 为什么这样设计是对的：已核实的根因与实证数据（保留有效证据）

### 2.1 内钳「先定买、再挤卖」的顺序挤压造成系统性报价偏斜（必须用中心保持投影）
- 源码（现 `QuoteMode.h:166-176`）：可行域 `[b_min_feas, b_max_feas]` 不含 `raw`（只由 `Bb_t, Ba_t, pt, W_max` 和涨跌停决定），故 **`pt_eff` 与可行性只取决于盘口自然价差 `S_mkt` 与 `W_max`（在无 retreat 硬边界时）**；但选点先定 `b` 再把 `a` 挤进 `b + W_max`：
  - 当上游 `raw` 宽于 `W_max`（`bs15` 组实测 100% 成立，`raw_w` 均值约 20~29 跳）时，`a` 被压到 `b + W_max` 或钉在 `a_floor`；
  - 实测有效摆位中（`bs15, pt10, W10` 组）：报价中心偏离 `raw` 中心平均 **-8.73 跳**，**85.3% 卖价插进市场卖一以下**，**62.5% 出现「卖腿在价差内抢卖、买腿在盘口外挂着」的畸形对**，导致开空/开多手数达 **5560 / 92（60:1）**；盘口不动仅 `raw` 变时内钳买卖双双冻结最高达 **88.1%**（`bs15_pt1_w10`）。
- 只把选点改为「保持上游 `raw` 中心优先」的精确 O(1) 投影（`pt_eff` 与 `valid` 规则不变），实测错配组 5 日净盈亏由 **-162.87 万改善到 -59.81 万**，`IRREVERSIBLE` 停机由 **3 天降到 0 天**，开多/开空恢复 **3604 / 3361（≈1:1）**，日均净库存 `sum|netpos|` 由 **104~132 手降到 19~23 手**。说明中心保持摆位是正确的基础几何修正。

### 2.2 旧上游软 retreat（`FillRetreatPolicy` 改 `l0`）既不生效又与内钳逻辑错位
- `SelfTradeCalibrator` 只按合约存最后成交价，`FillRetreatPolicy` 只把 `l0_bid` 往下压/`l0_ask` 往上抬；送进内钳后 `b = clamp(rb_t, b_min_feas, b_max_feas)` 在 `rb_t < b_min_feas` 时**会把买价抬回高于 retreat 价**——退价检验被悄悄破坏。
- 实测在 B1 24.4 万拍里 retreat 实际截买价仅 50 拍、抬卖价 118 拍，最终内钳价被改变仅 **11 / 23,602 拍（0.05%）**。因此**必须去掉上游软改价路径，把 retreat 做成内钳硬边界与保有硬条件**——这正是用户强调的「业务逻辑检验」。

### 2.3 用户新规则（retreat 硬检验 + 超 `W_max` 暂停 + 下一 tick 重算恢复）的原型实测验证
已在隔离沙盒按「retreat 硬边界放进内钳 + `keep_ok` 检验 + `valid=false` 暂停新发 + 下拍重算」跑过原型回测（主工作树未改，无实验开关时与基线 `trades.csv` sha256 100% 一致，`unknown=0`）：

- **恢复闭环（有效报价时间口径，剔除午休与停报间隙）**：
  - 所有测试组的暂停片段**100% 恢复，无一永久卡死**；
  - B1 优选组（`W_max=20`）暂停片段约 68%~73% 在 **0.5~2 秒内恢复**，约 84% 在 **5 秒内恢复**；
  - A IDLE 暂停片段约 50% 在 **2 秒内恢复**、约 72% 在 **5 秒内恢复**（A 另受原生 `CANCEL_PENDING` 双腿终态与最小发对间隔约束）；
  - 少数 >5s 的片段是因为冷却期内又有残余成交刷新了最新成交价、续期了 T——符合「不断挨成交就继续退后，停止成交满 T 即恢复」的业务本意。
- **原型 B1 参考结果（中心保持内钳 + 全 MM 主腿方向 retreat 3跳/5s）**：
  - 优选 `bs15, pt1, W_max=20`：第 1 周 **+20.83 万**（基线 +19.33 万，毛利/手 3.74t vs 3.35t）；周外 06-22~06-24 **-2.91 万**（基线 -7.25 万，逐日 -1.54 / -1.25 / -0.13 万收敛）。
  - 错配 `bs15, pt10, W_max=10` 第 1 周：**-49.95 万**（基线 -162.87 万，`IRREVERSIBLE` 3 天→0）。
  - 窄 `bs2.5, pt10, W_max=10` 第 1 周：-100.91 万（基线 -121.60 万，窄宽度的固有逆向成本仍需注意）。
- **A 模式参考结果**：机制验证可运行、无卡死（中心保持内钳 + 加仓掩码 retreat 3跳/5s 在第 1 周优选组跑出 +21.40 万），但**周外 A 优选组表现弱于基线**（-21.09 万 vs -11.07 万），如实记录为「机制可行、A 最优参数需单独标定，不作单周盈利承诺」。

### 2.4 日亏 -162.87 万的账实勘误（已与日志/源码核对）
- 06-08 未触发日亏停机：回测首日 `preclose=0` → `hasInvalidCloseBasis()` 为 true → `FutuRiskMonitor.cpp:327-341` 按红线禁止 `pre_settle` 顶替而抑制 `DAILY_LOSS` 熔断（当天 184 条 suppressed 日志），单日亏 `-1,117,451.4` 元（占 5 日亏损 68.6%）；第 2 天起 `fillPreCloseIfNeeded` 补齐 `preclose` 熔断恢复。
- 首次 `IRREVERSIBLE` 在 **06-09 `09:59:52.5`**，后续 06-10、06-12 各一次（共 **3 天**）；回测 `autoClearIrreversibleOnReset: true`（生产默认 false）使 `IRREVERSIBLE` 每日 `resetDaily` 复位，并非跨日不复位。
- 逐日独立净盈亏：06-08 `-1,117,451.4`、06-09 `-203,740.0`、06-10 `-227,999.6`、06-11 `+191,640.0`、06-12 `-271,146.6`，合计精确等于 `-1,628,697.6`。
- 止损后强平慢（51~56s）的执行层原因之一：`RiskLiquidator.h:105-114` 游标默认平昨且每次无条件交替翻转，今仓强平约一半机会白拒平昨（319 次控制台 `no enough available old position` 全部紧跟 `RiskLiquidator` 的 `PERSISTENT FORCE FLAT`，非 `CloseoutExecutor` 故障）；叠加 `UftMocker` 一档量 FAK 撮合与在途预留扣减。本项列入附录「未拍板可选项」，**不捆绑进本次主报价实施**，只记录事实与实盘警示（线上若某合约 `pre_close` 缺失同样会触发熔断抑制）。

### 2.5 其他已核实的周边事实（指导本次清理）
- **`BilateralQuoteStats` 回调污染**：`onOrder`（`FutuQuoter.cpp:484,540`）与 `onEntrustAck`（`:546`）硬编码 `sampleBilateralStatsUnlocked(..., false)`，在风控豁免窗口把 `_is_risk_paused` 覆盖为 false（`BilateralQuoteStats.h:204-223,386-398`），污染 `ratio` 与 `riskp`。属纯统计 bug，本次一并修复（不改报价行为）。
- **回测撤单时序（`UftMocker`）**：`match_this_tick: true` 时单合约 tick 处理顺序为 ① 策略 `on_tick`（`processQuoting`）→ ② `procTask()`（执行队列撤单 `cancelOrderNow` 与 FAK/FOK）→ ③ `matchExistingOrders()`（快照遍历 GFD 单撮合，`UftMocker.cpp:279-299`）。`stra_cancel` 只 `postTask` 入队（`:502`），`procTask` 非重入 FIFO（`:70-114`）。因此回测里成交后撤单往往要到下一次 `procTask` 才从 `_orders` 删除并回调 `on_order` 清槽，**比实盘异步撤成确认还多半拍到一拍确认延迟**——这属于回测撮合器固有模型（不改框架），在行情线程 `processQuoting` 重算挂单能天然与该槽位释放节拍对齐而不叠单。
- **线程序**：策略 `_cb_mtx`（`UftFutuMmStrategy.cpp:143,576`）串行化所有 MdSpi/TdSpi/timer 回调（红线不拆）；在 Td 成交/撤成回调里跑完整重算会拉长 `_cb_mtx` 占用，且 `onOrder` 不带新盘口。因此**成交回调只撤/记锚、下一 tick 行情线程重算挂单**是最优解。

---

## 3. v2.0 三主模式统一业务契约

### 3.1 三模式职责对照表（主报价全部单层）

| 维度 | **A（原生 quote 做市义务）** | **B1（普通单做市义务，缺省）** | **B2（普通单自由做市，可挂单边）** |
|---|---|---|---|
| 主报价结构 | 单对（原生 `stra_quote` 对） | 单对（普通 GFD 单双腿） | **单对结构、双腿可独立存在**（普通 GFD 单） |
| 做市义务 | 有（交易所原生双边等量） | 有（标准双边义务） | **无强制双边义务，允许挂单边** |
| 下单/撤单接口 | `stra_quote` / `stra_cancel_quote` | `stra_buy` / `stra_sell` / `stra_cancel` | 同 B1（普通 `stra_buy/sell`） |
| 手数规则 | `Q = max(normalize(base_qty), min_valid_qty)` 整数手，双腿等量 | 同一公式 `q_ob` 满手数 | **与 B1 完全相同**（`q_ob` 满手数；无 `util` 手数衰减、无层乘数） |
| 价格来源 | 上游 `l0_bid/l0_ask`（GLFT 最新持仓 delta skew + alpha + 风控一次对称拉宽） | 同 A | **与 B1 完全相同**（取消 `level*level_step` 多层偏移） |
| **retreat 硬检验** | **三模式完全相同的公式**（见 3.2） | **同 A（一字不差）** | **同 A（一字不差）** |
| Teenie | `pt_eff ∈ [pt_base, pt_cap]` 内最小可行整数，严格执行 `bid ≤ best_bid + pt_eff*t`、`ask ≥ best_ask - pt_eff*t` | 同 A | 与 B1 同一 teenie 边界规则（单腿求值，见 3.4；不再用旧裸 `protect_ticks` 单独一套） |
| **`W_max`（`obligationMaxSpreadTicks`）** | **成对硬风控上限**（全宽 `≤ W_max`） | **成对硬风控上限**（同 A） | **不设成对 `W_max` 硬约束**（B2 不背双边宽度义务；两腿都在但间距 > `W_max` 是合法自由状态） |
| 冲突准入裁决 | 在 `teenie(pt)` ∩ `retreat` 硬交集下必须凑出 `1 ≤ 全宽 ≤ W_max` 的对才报；装不进 `valid=false` → **暂停双边报单** | **与 A 相同的成对准入规则**：装不进 → **暂停双边报单** | **各腿独立准入**：买腿满足自己的 retreat + teenie + 防穿 + 涨跌停就挂买；卖腿同理独立挂；一腿不满足只停该腿，另一腿照挂 |
| 保有判据 | 场内价满足：非 pending 深度达标、宽度 `≤ W_max`、非对称护栏、**retreat 硬不等式** | 同 A | 每条腿独立用与 B1 **完全相同的单腿保有判据**（非 pending 深度、非对称护栏、本腿 retreat + teenie/防穿硬检验），买腿合格保买腿、卖腿合格保卖腿 |
| 部分成交动作 | 成交回报线程立即 `stra_cancel_quote` 整对撤剩余 → 等双腿终态回 IDLE | 成交回报线程立即撤主双腿剩余（B+ `pendingCancel`） | **与 B1 相同**（整对撤主双腿剩余，清掉旧价） |
| 重算与挂单时机 | **下一 tick 行情线程 `processQuoting`**（需 IDLE + 过 `quote_min_interval_ms`） | **下一 tick 行情线程 `processQuoting`**（槽位已清空才挂） | **下一 tick 行情线程 `processQuoting`**（槽位已清空的腿才按各自准入重挂） |
| 非主退锚/补挂入口 | 无（上游 `FillRetreatPolicy` 删除；`onOrder` 外部撤成不调独立平移补挂） | 同 A | 同 A |

> 关于 `W_target` / `obligTargetSpreadTicks`：沿用已拍板规则，`W_target` 仅软参考不作硬压上限（loader 保留读取保证 `unknown=0`）。上游 `l0` 宽度在 teenie 与 `W_max` 内被尊重，中心保持投影不强行把宽度压窄到 `W_target`。

### 3.2 统一 Retreat 状态机与精确硬检验（A/B1/B2 共用一份实现）

- **参数源**：`modules.selfTradeCalibrator.retreatTicks`（模板实配 3 跳）与 `retreatCooldownMs`（模板实配 5000 ms）。键读取保留在 `SelfTradeCalibratorConfig::fromVariant`（保证 `unknown=0`），装配层从 `getConfig()` 经非虚 setter 注入各 Quoter。
- **状态存储（放在每个合约自己的 `FutuQuoter` 实例内，普通成员由 `_lock` 保护）**：
  - `double _ret_ticks; uint32_t _ret_cooldown_ms;`
  - `double _ret_buy_px = 0.0; uint64_t _ret_buy_until_ms = 0;`（买腿最新成交价与到期时刻）
  - `double _ret_sell_px = 0.0; uint64_t _ret_sell_until_ms = 0;`（卖腿最新成交价与到期时刻）
  - 三模式共用这同一对买卖锚成员——B2 单层化后**不需要**单独的 `_b2_retreat` 层数组。
- **写锚触发（只在 `onTrade` 主腿分支，成交回报线程）**：
  - 仅主做市腿成交触发（B1 主槽 `KIND_B1_OBLIGATION`、B2 主槽 `KIND_B2_LEVEL`、A `_nq_tracked_lids`）；**scout 单成交不进入本分支、不刷新主 retreat 锚**；非 MM 成交不进 `onTrade`；
  - 买成交：`aligned_ticks = ceil(clamp_finite(_ret_ticks, 0, 1e6) - 1e-9)`，`offset = aligned_ticks * t`（`t = _cfg.tick_size` 本合约跳价）：
    - 若 `_ret_cooldown_ms > 0` 且 `offset` 有限 → `_ret_buy_px = price - offset`、`_ret_buy_until_ms = now_ms + _ret_cooldown_ms`；
    - 若 `_ret_cooldown_ms == 0`（冷却 0 表示不启用退锚）→ 不写有效锚（保持清空态）；
  - 卖成交对称写 `_ret_sell_px = price + offset`、`_ret_sell_until_ms = now_ms + _ret_cooldown_ms`；
  - **只更新本方向字段，绝不触碰另一方向已有锚**。
- **读取与到期清空（在 `refreshQuotes` 持锁路径开头执行，每拍先检查过期）**：
  - 当前业务时间 `now_ms = (req.now > 0) ? req.now : effectiveNowLocked()`；
  - 若 `_ret_buy_until_ms != 0 && now_ms >= _ret_buy_until_ms` → 执行**清空**：`_ret_buy_px = 0.0; _ret_buy_until_ms = 0;`；
  - 卖侧对称清空；`_ret_cooldown_ms == 0` 时也强制视为未激活；
  - 得到有效硬边界：`bid_ret_active = (_ret_buy_px > 0.0)`（即未过期且未清空）、`bid_ret_px = _ret_buy_px`；卖侧 `ask_ret_active`、`ask_ret_px` 同理。
- **硬不等式形式**：
  - 买锚有效时硬约束：`bid ≤ floorTick(bid_ret_px)`（以 tick 整数索引比较，杜绝浮点误差导致差 1 tick 违规）；
  - 卖锚有效时硬约束：`ask ≥ ceilTick(ask_ret_px)`。

### 3.3 A / B1 成对内钳（`computeObligationBand`）精确数学定义

1. **前置守卫、teenie `pt_base`/`pt_cap` 与 `for (pt = pt_base; pt <= pt_cap; ++pt)` 递增求最小可行 `pt_eff` 的外层循环保持不变**（`pt_base = max(0, round(protect_ticks))` 当 `price_protection && protect_ticks >= 0`，否则 teenie 关闭 `pt=-1`；`pt_cap = max(2, floor(W_max/4))` 且若 `< pt_base` 取 `pt_base`）。
2. `solveAtPt` 内，先算 teenie 边界：
   - `b_cap = (pt >= 0) ? min(B_hi_hard, Bb_t + pt) : B_hi_hard`；
   - `a_floor = (pt >= 0) ? max(A_lo_hard, Ba_t - pt) : A_lo_hard`；
3. **叠加 retreat 硬交集（关键新增）**：
   - 若 `in.bid_retreat_active && in.bid_retreat_price > 0`：`b_cap = min(b_cap, floorTick(in.bid_retreat_price))`；
   - 若 `in.ask_retreat_active && in.ask_retreat_price > 0`：`a_floor = max(a_floor, ceilTick(in.ask_retreat_price))`；
   - 其余 `B_lo, B_hi_hard, A_lo_hard, A_hi_hard`（涨跌停与硬防穿）不变。
4. 可行区间消元不变：`b_min_feas = max(B_lo, a_floor - w_max)`、`b_max_feas = min(b_cap, A_hi_hard - 1)`；若 `b_min_feas > b_max_feas` 则该 `pt` 不可行（**此时 `valid` 与 `pt_eff` 会因 retreat 硬边界而变化——这正是拍板的「retreat 导致超宽触发暂停」语义；无 retreat 激活时则与旧实现 100% 一致**）。
5. 在可行整数 `b ∈ [b_min_feas, b_max_feas]` 上用**中心保持精确 O(1) 投影**选 `(b, a)`：
   - 令 `S_target = rb_t + ra_t`（整数，代表上游 `raw` 中心），`w_des = min(w_max, max(1LL, ra_t - rb_t))`；
   - 对每个候选 `b` 取其最优唯一 `a*(b) = clamp(S_target - b, max(a_floor, b+1), min(A_hi_hard, b+w_max))`；
   - 候选 `b` 集合取以下 9 个实数点 `{b_min_feas, b_max_feas, S_target-a_floor, (S_target-1)/2, S_target-w_max, S_target-A_hi_hard, a_floor-1, A_hi_hard-w_max, (S_target-w_des)/2}` 各自 `floor(x)+{-1,0,1,2}` 并全部 clamp 到 `[b_min_feas, b_max_feas]`、去重（≤40 个整数点，O(1) 常数时间）；
   - 对每个候选 `b` 计算 `cerr = |(b+a*(b)) - S_target|` 与 `werr = |(a*(b)-b) - w_des|`，按字典序 `(cerr, werr)` 最小、再平局取 `b` 小者选出唯一 `(b, a)`；
   - 保证 `valid=true` 时：`bid < ask`、全宽 `1..W_max`、硬防穿、涨跌停内、严格 `bid ≤ best_bid + used_pt*t` 且 `ask ≥ best_ask - used_pt*t`、**且严格满足所有激活的 retreat 硬不等式**。
6. **暂停与恢复闭环**：
   - 当外层循环到 `pt_cap` 仍无可行解 → `band.valid=false`；
   - B1（在 `keep_ok` 为 false 重算时）：**暂停双边报单**——不发任何新主报价单；若场上还留有非 `pendingCancel` 的主报价残余单（已不满足保有/retreat 检验），调用 `cancelLevelOrdersUnlocked` 幂等撤掉（撤单在途则 tracker 去重不重复发），确保暂停期间场上不留违规报价；`risk_exempt = true`（属 `W_max`+retreat 风控暂停，计 `riskp`）；
   - A（IDLE 且 `band.valid=false`）：不发新对，保持 IDLE，`risk_exempt = true`；A 的 WORKING 若因 retreat 检验不过掉出 `keep_ok` → `sendNativeCancelUnlocked` 撤整对进 `CANCEL_PENDING` 等双腿终态回 IDLE，再受上述 IDLE 检验；
   - 下一拍行情 tick `processQuoting` 自动重走上述流程：**检验符合且槽位/状态机允许即恢复报单，不符合继续暂停**；T 到期自动清空锚恢复常规宽度检验。

### 3.4 B2 单腿自由准入（与 B1 同源，唯一区别在「可单腿、无 `W_max` 成对约束」）

- 提供与内钳同源的内部辅助（在 `QuoteMode.h` 或 `FutuQuoterB2.cpp` 内共享 `ObligationBandInput` 基础边界计算，纯函数零副作用），计算**每条腿各自在 teenie + retreat + 硬防穿 + 涨跌停下的合法闭区间**：
  - 买腿区间：下界 `b_lo = max(B_lo, hard floor)`，上界 `b_cap = min(B_hi_hard, Bb_t + pt_eff_single)` 再与 retreat 买上限 `floorTick(bid_ret_px)` 取 `min`（买锚激活时）；
    - 这里 B2 的 `pt_eff_single` 取 **`pt_base`**（`price_protection && protect_ticks >= 0` 时 `max(0, round(protect_ticks))`；teenie 关闭则无 teenie 上限）——**B2 不为单腿放宽 teenie 上限，也不再像旧 B2 那样无边界地只把价格外拉**，保证 teenie 语义与 A/B1 完全一致（严格不超 `best_bid + pt_base*t`）。若你希望 B2 也用 `pt_eff` 内最值，因无 `W_max` 约束 `pt_base` 本身永远可行，无需放宽，取 `pt_base` 最自然。
  - 卖腿区间：下界 `a_floor = max(A_lo_hard, Ba_t - pt_base)` 再与 retreat 卖下限 `ceilTick(ask_ret_px)` 取 `max`（卖锚激活时），上界 `A_hi_hard`。
- **目标价**：在各自合法闭区间内对上游 `raw` 做单腿夹紧：
  - 买腿若 `b_lo <= b_hi` 且盘口正常 → `b = clamp(rb_t, b_lo, b_hi)`（其中 `rb_t = floorTick(raw_bid)`；若想让 B2 更贴近 B1 内钳中心也可取同一 `solveSingle` 夹紧——统一写成 `clamp(rb_t, b_lo, b_hi)` 简单透明）；
  - 卖腿若 `a_lo <= a_hi` → `a = clamp(ra_t, a_lo, a_hi)`（`ra_t = ceilTick(raw_ask)`）。
- **准入与保有**：
  - 先按 `allow`/`pending_drain`/全局 `halt_quoting` 处理风控侧停（风控抑制照常撤对应侧或双腿并计 `risk_exempt=true`，与 B1 保守风控甲同源）；
  - **非风控正常区**：买腿 `keep_b = bid_side_ok`（与 B1 同式深度 + 非对称护栏 + 本腿 retreat/防穿检验），卖腿 `keep_a = ask_side_ok`；对需要换价的腿，仅当该腿区间非空且槽位已空（`order_ids.empty()`）时以手数 `q_ob` 挂出新价；若某腿区间为空（如 retreat 压得过深与 teenie/防穿区间无交）→ **只撤/不挂该腿，另一腿完全不受影响照挂**；
  - 因此 B2 可以出现「只挂买」「只挂卖」「买卖都挂但全宽 > `W_max`」三种自由状态——完全符合「和 B1 一样，除了单腿」。
- **B2 统计口径说明**：B2 不背双边义务，其单腿自由停挂属正常业务模式（非 `riskp` 风控豁免）；`risk_exempt` 只在硬风控 `halt_quoting`/`side_pause`、流控、`allow=false`/`pending_drain` 抑制时置 true（修复现有 B2 漏标问题），统计回调污染一并修复。

### 3.5 成交回报线程与行情线程分工（时序定稿）

- **成交回报线程（`processTradeFill`）**：
  1. 风控/账本/`recordFill` 7 参毒性样本记录（与 MM 报价定价无关，照原逻辑）；
  2. 路由 Quoter：先判断 scout（`onScoutFillCancelObligation(ctx, localid)` 返回 true 表示是 scout 单已按 scout 规则处置），否则是主腿/非本 Quoter 单时调主 `onTrade` 或跳过（精确顺序见第 5 节 `FutuRuntimeOps.cpp` 项）：
     - **主腿成交**：Quoter `onTrade` 内先写对应方向 retreat 锚，再触发**整对撤主双腿剩余**（B1/B2 `cancelLevelOrdersUnlocked` 双腿；A `sendNativeCancelUnlocked`）——**只撤不发、不重算价格**；
     - **scout 成交**：`onScoutFillCancelObligation` 内快撤全部剩余 scout + **强制连带整对撤主做市剩余报单**，**不写主 retreat 锚、不重挂主单**；
  3. **删除 `processTradeFill` 第 242-255 行旧 `_is_backtest` 补挂/`cancelAll` 双轨块**，所有模式成交后不在回报回调里补挂。
- **行情线程（下一 tick `processTick` → `processQuoting`）**：
  - 沿用 `processTick` 内风控/Taker 先跑、`processQuoting` 后跑的既有优先级（`StrategyCoordinator.cpp:822-839`）与全部 preCheck/`evaluateQuoteGate`/流控门禁；
  - 用最新 tick 盘口 + 最新入账持仓计算 `l0` 与 retreat 有效边界 → B1/A 重算内钳 `band` 并检验 `keep_ok`、B2 逐腿独立检验重挂；
  - **撤单未确认保护**：B1/B2 在槽位 `order_ids` 未清空时不发新单（现有 `order_ids.empty()` 硬门），A 在 `CANCEL_PENDING` 只节流重试撤不发新对；
  - `requoteAfterFill` 保留原方法签名与全部既有入口硬门禁/节流/缓存（兼容 20+ 门禁单测），但内部改为调用与 `processQuoting` 共用的新算辅助函数（彻底去掉缓存 `mid_delta` 平移和二次 `getFillRetreat`）；tracker `STALE` 撤单补 Quoter `noteSelfCancelled` 归属标记，避免实盘外部撤成补挂分支被日常超时撤单误触发。

---

## 4. Scout 探测插件独立契约（可选、默认全关、成交强制连带撤主做市单）

1. **默认关闭**：`scoutEnabled` 缺省 `false`（代码 loader 与默认配置均为 false；三种主模式默认都不带 scout 运行）。
2. **与主模式解耦的槽位与多层归属**：
   - scout 用普通 `stra_buy`/`stra_sell` GFD 小单，独立于 A 的原生 `stra_quote` 对与 B1/B2 主普通单；
   - scout 容器放在 Quoter 的 **scout 专属结构**里（主报价只认一对主槽 `_ob_bid_level`/`_ob_ask_level`，不再背 `_bid_levels[]` 多层数组）。默认单层与现有 `_scout_bid_level`/`_scout_ask_level` 行为兼容；若未来启用 scout 多层探测梯队，多层向量/每层偏移手数参数**只定义在 scout 专属子配置与 scout 内部结构内**，主报价不消费任何层数参数。
3. **价格包络与防自成交（沿用现有安全内核，泛化主报价参考价）**：
   - 买 scout 目标价 `sbid = min(floorTick(best_bid + scout_offset_ticks*t), floorTick(bid_cap_px))`，其中 `bid_cap_px = min(best_ask - t, 主卖实时价 - t)`；
   - 卖 scout 目标价 `sask = max(ceilTick(best_ask - scout_offset_ticks*t), ceilTick(ask_floor_px))`，其中 `ask_floor_px = max(best_bid + t, 主买实时价 + t)`；
   - **主买/主卖实时价**通过统一内部 helper 获取：B1/B2 读主槽非 pending 加权均价（无则在保目标价回退 `band`/目标参考价），A 若配置开启则读 `_nq_bid_price/_nq_ask_price` 实时非终态腿价（保证任何模式下 scout 与自家主报价之间至少留 1 跳间隔，绝不自成交）；发单前仍过 `tracker->checkSelfTrade`。
4. **快撤优先、预算与间隔只节流新发**：
   - 盘口逆向移动超 `scoutMoveCancelTicks` 或 scout 掉出价格包络 → 立即撤对应 scout（`cancelLevelOrdersUnlocked` 自带 `pendingCancel` 去重），不受预算或间隔节流影响；
   - 新发 scout 受 `scoutCancelBudgetRatio` 撤单窗口使用率阈值与 `kScoutMinPlaceIntervalMs`（100ms）最小间隔保护。
5. **scout 成交处置（本版拍板硬规则）**：
   - 触发 `onScoutFillCancelObligation(ctx, localid)`（识别 `KIND_SCOUT`）：
     - ① **立即撤全部剩余 scout**（买卖所有 scout 槽）；
     - ② **强制连带整对撤主做市报单**（B1/B2 撤主买、主卖双腿剩余单；A 若显式配置开启 scout 则发 `stra_cancel_quote` 撤主报价对）——**无条件执行，不再读 `_cfg.scout_escalate_main` 决定是否撤主单**（`scoutEscalateMain` yaml 键继续被 loader 读取以保证 `unknown=0` 和旧 yaml 兼容，注释标注「兼容读取键，现行拍板契约下 scout 成交始终连带撤主做市报单」）；
     - ③ **不写主报价 retreat 锚**（主 retreat 只由主做市腿成交刷新）；④ **不在回调里重挂主报价**，返回 `true` 告知上层本单已按 scout 规则处理完毕，主报价重挂留给下一 tick 行情线程 `processQuoting` 按最新盘口、skew 与仍有效的 retreat 锚统一计算。

---

## 5. 分文件/分函数详细实施清单（获批后按此执行）

> 纪律提醒：以下涉及 `FutuQuoter`、`OrderLevelInfo` 内部使用、`SelfTradeCalibrator` 接口与 `QuotePolicyContext` 头文件变更，**必须 ext4 全新目录全量重编 `.so` 与全部测试二进制**；不改任何虚表、不改 `IUftStraCtx`、不动 `WtBtCore`/`WtUftCore`/`TraderEsunny`。

### 5.1 `src/WtFutuCore/QuoteMode.h`
- `ObligationBandInput` 尾部新增 4 个带默认初始化的字段（不影响现有聚合初始化）：
  `bool bid_retreat_active = false; double bid_retreat_price = 0.0; bool ask_retreat_active = false; double ask_retreat_price = 0.0;`
- `computeObligationBand`：按 3.3 节修改 `solveAtPt`（retreat 硬交集 + 中心保持精确 O(1) 候选投影），前置守卫/`pt_base`/`pt_cap`/`for pt` 循环保持原语义；`ObligationBandResult` 字段不变。
- 新增纯辅助函数（纯头内联，零副作用）：
  - `struct SingleLegBandInput`（或复用 `ObligationBandInput`）与 `solveSingleLegBounds`：给定 `pt_base`（teenie 开关与 `protect_ticks`）、`tick_size`、`best_bid/best_ask`、上下限、单侧 retreat 激活与价格，返回该腿整数闭区间 `[lo_tick, hi_tick]` 与是否非空（同时用于 A/B1 内钳 `solveAtPt` 的 teenie 边界构造或至少保证公式完全一致，B2 直接调用它保证同源）。
  - 提供内部公共的 `floorTickInt`/`ceilTickInt` 对齐 lambda（沿用现有 `1e-9` epsilon 规则）。

### 5.2 `src/WtFutuCore/SelfTradeCalibrator.h` / `.cpp`（死退锚状态彻底清理，保留毒性资产）
- **删除**：`FillRetreat` struct（150-159 行）、`getFillRetreat` 声明与定义（`.cpp:446-501`）、`RetreatState` struct 与 `_retreat_states` map（`.h:271-282`）及 `reset/clear` 中的 `_retreat_states.clear()`（`.cpp:79`）、`recordFill` 内 `_retreat_states` 写锚块（`.cpp:160-172`）；
- `recordFill` 签名去掉第 8 参 `int retreat_anchor_mask = 3`，恢复纯 7 参（`.h:194-201` 与 `.cpp` 定义同步）；
- 更新 `_lock` 与线程安全注释去掉 `_retreat_states`/`getFillRetreat` 字样；
- **保留**：`setContractTickSize`/`getContractTickSize`/`tickSizeForCode`（毒性 `getCalibration` 在 `.cpp:226,345` 使用）、`fill_history` 与 `getCalibration`/`onTick`/`decayCalibration`；**保留 `SelfTradeCalibratorConfig` 的 `retreat_ticks`/`retreat_cooldown_ms` 字段与 `fromVariant` 读取**（仅作 `modules.selfTradeCalibrator` yaml 键读取载体，注释标明供装配层注入 Quoter）。

### 5.3 `src/WtFutuCore/QuotePolicyChain.h`
- 删除 `FillRetreatPolicy` 类（392-417 行）、`QuotePolicyChain::_fill_retreat` 私有成员与 `run()` 中 `_fill_retreat.apply(ctx, st);` 调用、更新 `run()` 上方顺序注释；
- 删除 `QuotePolicyContext::calibrator` 字段（第 70 行）；`SelfTradeCalibrator.h` include 若无其他类型使用可移除。

### 5.4 `src/WtFutuCore/FutuQuoter.h`（类内部结构与成员收敛，普通方法非虚）
- **多层数组退役**：删除 `std::vector<QuoteLevel> _bid_levels, _ask_levels;`、`std::vector<double> _level_qtys;`、`computeQty`、`checkStickyUpdate`（已核实仅旧 B2 多层实现调用；`UnifiedOrderTracker.h:573` 旧注释顺手更新）；
- **主槽统一**：B1 与 B2 主报价共用 `_ob_bid_level`/`_ob_ask_level` 一对主槽（或保留名 `_ob_*` 作为普通主槽通用名，注释改为「主报价买卖槽（B1/B2 普通单共用）」）；B2 主腿登记 `kind = KIND_B2_LEVEL, level = 0`（保留枚举整数值不变，兼容 `test_futu_bt_clock_preclose.cpp:57` 白盒构造）：
  - `resolveOwnedLevelUnlocked` 中 `KIND_B2_LEVEL` 改为返回 `_ob_bid_level`/`_ob_ask_level`（不再访问 `_bid_levels`）；
  - `init`（`FutuQuoter.cpp:33-42`）删除 `_bid_levels.assign` 等初始化，保留 `_ob_*` 初始化；
  - `cancelAll`（189-192 行）、`cancelSide`（213 行）、`collectOrdinaryLevelsUnlocked`（346-348 行）、`getValidQuoteSnapshotUnlocked`（596-647 行 B2 分支）统一改为操作主槽 `_ob_bid_level`/`_ob_ask_level`（B1/B2 快照计算规则一致；scout 是否计入义务快照保持 B1 原规则——不凑数不污染主价）。
- **新增主 retreat 与统计成员**：
  - 3.2 节主 retreat 字段（`_ret_ticks=2.0`、`_ret_cooldown_ms=3000`、`_ret_buy_px/_ret_buy_until_ms`、`_ret_sell_px/_ret_sell_until_ms`）；
  - 非虚 setter `void setMainRetreatParams(double ticks, uint32_t cooldown_ms)`（加 `_lock`）；
  - 锁内辅助 `void expireRetreatLocked(uint64_t now_ms)`（执行到期清空）与 `void fillRetreatBandInputUnlocked(ObligationBandInput& in, uint64_t now_ms) const`（填充激活硬边界）；
  - `bool _cur_risk_exempt_state = false;`（统计回调采样用，见 5.9）；
  - 非虚加锁封装 `void noteExternalManagerCancelId(uint32_t id)`（内部 `RecursiveSpinGuard` 加 `_lock` 调 `noteSelfCancelledLocked`，供 tracker `STALE` 撤单标记）；
- `onTrade` 签名保持 `(uint32_t localid, double vol, double price, uint32_t uTime, uint32_t sec)` **不变**（去掉 `price` 参数注释名启用它计算成交价偏移即可，调用点零改动）。

### 5.5 `src/WtFutuCore/FutuQuoter.cpp`
- `computeObligationBandForReq(const QuoteRequest& req)`：调用 `expireRetreatLocked(req.now)` 后用 `fillRetreatBandInputUnlocked` 把激活的 retreat 硬边界填入 `in`（注意此函数为 `const`，故将 `expireRetreatLocked` 放在 `refreshQuotes` 入口 `const_cast` 不需要——改为在 `refreshQuotes` 非 const 入口调用一次 `expireRetreatLocked(now)`，`computeObligationBandForReq` 保持 `const` 只读当前锚状态并判 `now >= until` 双保险；设计为干净非 const/const 职责分离）；
- `refreshQuotes`：
  - 开头更新 `_cur_risk_exempt_state`（在 `sampleBilateralStatsUnlocked` 主调用点同步更新）；
  - `halt_quoting`/`side_pause` 全局硬分支保持现状（第一批不改 `SideFillBreaker` 分侧契约，见附录未拍板项），并确保 `_cur_risk_exempt_state = true`；
  - 先 `expireRetreatLocked` 再分发 B1/B2/A；B2 分支将 `risk_exempt` 引用传给新版 `refreshB2FlexibleUnlocked`（使 `allow`/`pending_drain` 抑制正确标 `risk_exempt=true`）。
- `onTrade`（主腿分支，只处理非 scout 主腿）：当 `localid` 在 `_order_id_to_level` 且 `kind` 为主腿（B1 `KIND_B1_OBLIGATION` 或 B2 `KIND_B2_LEVEL`）时，写对应方向主 retreat 锚，然后**整对撤 `_ob_bid_level`、`_ob_ask_level` 剩余单**；A 分支（`localid` 在 `_nq_tracked_lids`）写对应方向主 retreat 锚（根据该 lid 是 `_nq_bid_lid` 还是 `_nq_ask_lid` 判定买卖方向，或查 `_order_id_to_level`/持仓方向——A 腿方向用 `localid == _nq_bid_lid` 判买腿最准）后 `sendNativeCancelUnlocked` 整对撤。

### 5.6 `src/WtFutuCore/FutuQuoterB1.cpp`（B1 义务内核）
- `bid_side_ok`/`ask_side_ok` 各增加 retreat 硬不等式：`!bid_ret_active || (bpx > 0 && bpx <= floorTick(bid_ret_px)*t + 1e-6)`（注意直接用 tick 整数比较最准），卖侧对称 `apx >= ceilTick(ask_ret_px)*t - 1e-6`；
- 非对称保有 `guard_pt` 与 `keep_ok` 其余规则暂保留原逻辑（如需调 guard 额外 slack 属于未拍板可选项，不在本版默认捆绑，保持单变量验证 retreat）；
- `keep_ok` false 进内钳：`band.valid=true` 时按原单腿修/整对换与 `order_ids.empty()` 槽位检查挂 `q_ob`；`band.valid=false` 时执行 3.3 节「**暂停双边报单 + 幂等撤掉场上非合规残余单 + `risk_exempt=true`**」。

### 5.7 `src/WtFutuCore/FutuQuoterB2.cpp`（重写为「与 B1 同源、但单腿独立准入」）
- 整个文件不再使用 `_bid_levels` 循环、`level_offset`、`computeQty`、`qty_decay_factor` 衰减、`checkStickyUpdate`；
- 手数：直接复用与 B1 完全相同的 `q_ob` 计算（`max(normalizeQuoteLots(_cfg.base_qty), min_valid_qty)`）；
- 风控/侧向阻断优先（与 B1 同源）：`!req.allow_bid || req.verdict.pending_drain_bid` → 撤主买侧并记录该侧抑制（卖侧不受其影响继续独立处理；`risk_exempt=true`）；
- 正常区买腿独立流程（与 B1 判据同源）：
  - 用 `solveSingleLegBounds` 求本腿 teenie(`pt_base`) + retreat + 防穿 + 涨跌停合法区间 `[b_lo, b_hi]`；
  - 计算本腿 `bid_side_ok`（沿用 B1 同式深度与非对称护栏判据 + 本腿 retreat 硬检验）；
  - 若 `bid_side_ok` → 保有买腿不动；
  - 否则若本腿区间非空 → 目标价 `b = clamp(rb_t, b_lo, b_hi)`，撤该侧旧残余，槽空时以 `q_ob` `stra_buy` 挂出并登记 `KIND_B2_LEVEL, level=0`；
  - 若本腿区间为空 → 只撤/不挂买腿（单腿停报），**不触碰卖腿**；
- 卖腿完全镜像对称处理。返回本拍实际新挂出的订单数。

### 5.8 `src/WtFutuCore/FutuQuoterNativeA.cpp`（A 原生 quote 内核）
- WORKING `keep_ok` 的 `pos_ok` 增加 retreat 硬检验（`_nq_bid_price` 对买上限、`_nq_ask_price` 对卖下限），场上报价对持续受 retreat 检验；
- IDLE 发新对前 `computeObligationBandForReq` 已带 retreat 硬边界；`band.valid=false` 时维持现有 `risk_exempt = true; return 0;`（不发新对暂停、下一 tick 重算检验），`CANCEL_PENDING` 与 `min_quote_interval_ms` 安全机原样不动。

### 5.9 `src/WtFutuCore/FutuQuoterScout.cpp` + `FutuRuntimeOps.cpp`（scout 独立规则与 `processTradeFill` 清理）
- `FutuQuoterScout.cpp`：
  - `maintainScoutUnlocked` 主报价参考价改用统一 helper 取主实时价（B1/B2 主槽实时非 pending 价或参数传入的当前有效主报价价；A 若配置 scout 读 `_nq_*` 实时价），包络 `best_ask - t` / `主卖 - t` 与 `best_bid + t` / `主买 + t` 逻辑保留；
  - `onScoutFillCancelObligation`：保留方法签名与 `KIND_SCOUT` 识别，内部改为**① 快撤全部剩余 scout（`cancelScoutUnlocked`）+ ② 强制整对撤主做市剩余报单**（B1/B2 撤 `_ob_bid_level`、`_ob_ask_level`；A 走 `sendNativeCancelUnlocked`）——**删除第 207-210 行 `if (_cfg.scout_escalate_main)` 条件，强制执行**；不写主 retreat 锚、不发任何新单，返回 `true`；
- `FutuRuntimeOps.cpp`（`processTradeFill`）：
  - 第 195-255 行报价相关块整体简化：
    - 循环找到 `quoter->isMyOrder(localid)` 的 quoter 后，**先调用 `quoter->onScoutFillCancelObligation(ctx, localid)`**：若返回 `true`（scout 单），直接结束 Quoter 路由（scout 已自行快撤+连撤主单，绝不再进主 `onTrade` 写主 retreat 锚）；若为 `false`（非 scout 主腿），调用 `quoter->onTrade(localid, vol, price, uTime_HHMM, sec_in_min)`（主腿内部写 retreat 锚 + 整对撤）；
    - 彻底删除 `matched_mm_quoter`、`pair_retreat_mode`、`scout_filled`、`anchor_mask` 变量及第 242-255 行旧补挂双轨块（已核实删除 `if` 块后无其他后续消费者，实施时再 grep 函数体复核一遍）；
  - `recordFill` 调用（原第 231-238 行）改为纯 7 参 `_self_trade_calibrator->recordFill(stdCode, price, vol, is_buy, fill_mid, fill_spread, fill_ts);`（保留 `fill_mid/fill_spread` 毒性样本参数，删除 `anchor_mask` 组装）；
  - 删除第 324-350 行 `(void)` 死变量壳，合并为 `if (_self_trade_calibrator && _config.modules.use_toxicity_detector && _toxicity_detector)` 包原 `getCalibration`/`onSelfTradeCalibration` 两行原调用。

### 5.10 `src/WtFutuCore/StrategyCoordinator.cpp`（及 `.h` 私有声明）
- 删除 `pctx.calibrator = _self_trade_calibrator;`（第 1618 行）；
- 抽取内部非虚私有辅助 `computeFreshQuoteInputs(...)` 供 `processQuoting` 与净化后的 `requoteAfterFill` 共用（负责 GLFT `l0`、PolicyChain、最新 `decision`/`allow` 计算），保持 `_last_quote_params` 缓存更新不变；
- `requoteAfterFill`（1972-2200 行）保留全部入口门禁与节流/缓存语义，内部删除 `mid_delta` 平移（2071-2072 行）与 `getFillRetreat` 二次退价（2117-2129 行），改用 `computeFreshQuoteInputs` 输出调 `refreshQuotes`（`.h` 同步加私有非虚方法声明）；
- tracker `STALE` 撤单发送处（1909-1913 行）：`ctx->stra_cancel(action.order_id)` 成功且本合约 quoter `isMyOrder(id)` 时调用 `quoter->noteExternalManagerCancelId(id)`；
- 核查 `processTick` 其他未进入 `processQuoting` 的风控/停报早退路径，确认均已调用 `sample_risk_pause`（`recordRiskExemptSample`）。

### 5.11 统计回调污染修复（`FutuQuoter.cpp`）
- 主采样路径（`refreshQuotes` 的 137/154 行调用点与 `recordRiskExemptSample`）在调用 `sampleBilateralStatsUnlocked` 前更新 `_cur_risk_exempt_state`（或在 `sampleBilateralStatsUnlocked` 增加默认参数 `bool update_exempt_state = true`，回调传 `false` 只读状态，避免签名歧义——采用显式重载/参数标志均可，内部私有锁内实现）；
- `onOrder`（484、540 行）与 `onEntrustAck`（546 行）改为使用 `_cur_risk_exempt_state` 采样，不再硬编码 `false` 覆盖豁免状态。

### 5.12 配置兼容（`FutuConfigLoader.cpp` / `FutuModuleAssembler.cpp`）
- `scoutEnabled` 默认保持 `false`；三模式默认全关闭 scout；
- `scoutEscalateMain` 键继续 `readBool` 读取（保证 `unknown=0` 与旧 yaml 加载），但注释标明 Quoter 已按拍板强制连带撤主单、不消费该布尔开关；
- `numLevels`、`levelStep`、`levelQtyMultiplier`/`qtyDecay`、`stickyThreshold`、`improveRetreatRatio`、`obligationLevel`、`obligationOnlyL0` 等旧键**全部保留 loader 读取与原有基础范围校验**（防止已有回测/线上 yaml 出现 `unknown` 或加载失败），在主报价内核中不再消费多层含义（`FutuConfigLoader.cpp:579-595` B2 各档手数预览日志改为打印单层自由模式手数与 scout 开关状态，避免误导性多层日志）；
- 在 `FutuModuleAssembler` 创建 Quoter 处（`qcfg` 装配附近，285-325 行一带）调用 `q->setMainRetreatParams(cal_cfg.retreat_ticks, cal_cfg.retreat_cooldown_ms)` 注入退锚参数；
- `FutuModuleAssembler.cpp:684` 注释里的 `getFillRetreat` 字样更新为 `getCalibration`（`setContractTickSize` 注入循环保留不动）。

---

## 6. 单测修改与新增验证清单

### 6.1 现有测试文件对齐（全量重编后必须全绿）

| 测试文件 | 现有相关点（已 grep 核实） | 对齐方案 |
|---|---|---|
| `test_quote_modes.cpp` | 217-325 行 `computeObligationBand` 用例；412-434 行 `RetreatAnchorMask` 直接测 `recordFill(mask)`+`getFillRetreat`；684-717 行 scout 测试断言 `scoutEscalateMain=false` 不动主腿 | ① 内钳无 retreat 激活用例继续断言与原契约一致（含 `valid`/`pt_eff`），个别写死旧顺序挤压精确价的用例更新为中心保持契约期望；② `RetreatAnchorMask` 改为测 Quoter 主腿 `onTrade` 写主 retreat 锚与 B2 单腿价格检验（或非 MM 不写锚由 `processTradeFill` 路由测试覆盖）；③ scout 用例改为断言 **`scoutEscalateMain=false` 设置下 scout 成交也强制快撤 scout 且连带整对撤主双腿剩余**，并验证 scout 成交不写主 retreat 锚（返回 true） |
| `test_futu_bt_clock_preclose.cpp` | 第 57 行白盒注入 `_order_id_to_level[localid] = {KIND_B2_LEVEL, 0, true}` | 因 `KIND_B2_LEVEL` 保留且映射到主槽 `_ob_bid_level`（`level=0`），该白盒注入若原指向 `_bid_levels` 槽位，实施时检查该测试后续是否检查对应 `QuoteLevel` 状态，必要时同步改为指向统一主槽 `_ob_bid_level`（保持原测试业务意图） |
| `test_u3_1206_module_tests.cpp` | 192-235 行测 `FillRetreatPolicy`/`ctx.calibrator`；395-397 行毒性测试设置 `cfg.retreat_ticks/cooldown_ms` | 删除/替换 ③c 为对 Quoter 统一 retreat 硬检验或 `computeObligationBand` retreat 硬边界的纯测试（删除 209 行 `ctx.calibrator`）；395-397 行因 config 字段保留而**零改动通过** |
| `test_v9_r6a.cpp` | `ConcurrentFillTickNoCrash`（195-241 行）并发调 `getFillRetreat` 并断言 `FillRetreat` | 删除 `getFillRetreat` 并发调用与尾部 `FillRetreat` 断言，保留 Td `recordFill/getCalibration` 与 Md `onTick/decayCalibration` 并发主体和 `getSampleCount <= 128` 守恒断言（毒性 map 并发保护完整覆盖） |
| `test_fix_signal_time_toxic.cpp` | `EcVsMaTickSizeRetreatAndAdverseMove`（1060-1117 行）用 `getFillRetreat` 测 EC/MA tick_size | 保留 `set/getContractTickSize` 校验与后半段毒性 `move_ticks` per-code 断言原样不动；1081-1093 段迁移为 Quoter 主 retreat 在 `tick_size=0.5` 与 `1.0` 下退 3 跳的等价价差断言（98.5 / 201.5 与 97.0，通过 Quoter `setMainRetreatParams` + `onTrade` + `onTrade` 后暴露的只读测试 helper 或下拍内钳价验证） |
| `test_fix_coordinator_guards.cpp` | 20+ 处调用 `requoteAfterFill` 测硬门与节流 | 签名与门禁全保留；核对依赖 `orders_placed > 0` 写节流戳的正向用例（1920-1960、2072、2111、2220 附近），调整夹具初始槽空确保门禁放行必发单，不放宽原门禁断言 |
| `test_fix_runtime_lifecycle.cpp` | 953-954 行拒单伴生不触发补挂 | 现在所有模式 `processTradeFill` 均不在回调补挂，测试更严格成立，预期直接通过 |

### 6.2 新增核心单测（不变量写准）

1. **内钳无 retreat 等价与带 retreat 暴力对拍（≥20 万随机 + 小规模全枚举）**：
   - retreat 全不激活时：新 `computeObligationBand` 的 `valid`、`used_pt_ticks`、`pt_relaxed` 与「原无 retreat 可行性/最小 `pt` 参考实现」**100% 相同**；
   - 任意 retreat 组合下：凡 `valid=true` 必满足 `bid ≤ R_bid`（激活时）、`ask ≥ R_ask`（激活时）、teenie `used_pt` 上下限、防穿、涨跌停、`1 ≤ w ≤ W_max`；
   - 在小范围可行域暴力枚举所有整数 `(b, a)`：断言新实现的 `valid` 与最小可行 `pt_eff` 与「带 retreat 硬交集的可行域暴力判定结果」**完全一致**，且选点的 `(cerr, werr)` 等于字典序全局最优值。
2. **统一 Retreat 状态机测试（三模式共用公式）**：
   - 主腿买成交写买锚、不影响卖锚；冷却 T 内同方向新买成交刷新最新价并续期；`now < until` 时严格激活，`now >= until` 后读取自动清空最新成交价（`_ret_buy_px` 清 0）并不再限制买价；
   - 买锚激活时验证内钳输出的买价**绝不会因凑 `W_max` 被抬到 `R_bid` 之上**（若装不下则 `valid=false`）；卖锚镜像对称。
3. **B1/A 超宽暂停与下 tick 恢复闭环测试**：
   - 构造 retreat 锚使当前盘口下 `band.valid=false` → 断言 B1 不发新单、不保留非合规残单且 `risk_exempt=true`、A IDLE 不发对且 `risk_exempt=true`；
   - 推进模拟时间/盘口使 `band.valid=true`（或推进时钟超过 T 清空锚）且槽位已释放 → 下一次 `refreshQuotes` 立即恢复报单；撤单在途（槽位非空/A `CANCEL_PENDING`）时即使 `band.valid=true` 也不叠新单。
4. **B2 单层自由准入与 B1 同源性测试**：
   - 相同 `req`、相同 retreat 状态下，B2 目标价与手数基准与 B1 同源；当构造 `raw` 宽导致两腿间距 > `W_max` 但各自满足 retreat/teenie 时：**B1 `valid=false` 双停，B2 双腿各自照挂**；
   - 构造仅买腿 retreat 区间非法（与 teenie/防穿冲突）而卖腿合法 → B2 **只挂卖腿、不挂买腿**；B2 手数恒为 `q_ob` 不随 `util` 衰减。
5. **Scout 插件规则测试**：
   - 默认配置 `scoutEnabled=false` 时无 scout 单发出；
   - 开启 scout 后 scout 目标价严格满足对主报价与市场对手价的 ≥1 跳防自成交包络；快撤不受预算/间隔节流；
   - **scout 成交：无论 `scoutEscalateMain` 配 true 还是 false，都快撤全部剩余 scout 且连带整对撤主做市双腿剩余；不写主 retreat 锚；回调内不发新主单**。
6. **统计回调不打断豁免测试**：进入 `risk_exempt=true` 后插入 `onOrder`/`onEntrustAck` 回调采样，经过 2s 再采样确认 `riskp` 连续累计且未虚增 `bilateral` 分子。

---

## 7. 构建纪律与回测验证矩阵

### 7.1 构建纪律
- 修改头文件（`QuoteMode.h`、`QuotePolicyChain.h`、`FutuQuoter.h`、`SelfTradeCalibrator.h`）与 `FutuQuoter`/`SelfTradeCalibrator` 类布局后：在 Linux 原生 ext4 **全新空目录** `rsync` 源码并全新 `cmake` Release 全量重编 `libWtFutuCore.so` 与**所有测试二进制**；
- 跑齐 `TestUnits`、`TestUnitsCore`、`TestUnitsUft` 及 UI/ops pytest；核验禁改目录与虚表零改动、`AGENTS.md` 纯追加断言通过、无 `.tmp` 残留；
- 全程不 commit、不 push、不部署、不动线上。

### 7.2 回测验证矩阵（固定时钟 shim `full_clock2_a.so` + `WT_BT_SEED=42`，每组 2 次 sha 一致）

1. **B1 主矩阵**：4 组参数（优选 `bs15,pt1,W20`；错配 `bs15,pt10,W10`；隔离 `bs15,pt1,W10`；原模板 `bs2.5,pt10,W10`）× 3 时段（`06-08` 单日、`06-08~06-12` 5 日、`06-22~06-24` 周外 3 日）；统一使用拍板 retreat 参数 `retreatTicks=3, retreatCooldownMs=5000` 并加做一组 `2跳/2000ms` 对照（仅改回测 yaml，不改线上配置）。
2. **A 模式对照矩阵**：`bs15,pt1,W20` 与 `bs15,pt10,W10` 两配置 × 两个时段，观察原生对状态机与 retreat 暂停恢复交互（含撤单确认延迟对恢复的影响）。
3. **B2 自由模式验证**：`bs15,pt1,W20` 与 `bs15,pt10,W10` 下确认 B2 在 retreat/宽度冲突时能正常单腿报价、手数与 B1 同源、无多层残留重挂。
4. **scout 专项小矩阵**：`scoutEnabled: true` 默认单层参数下跑 B1（及显式验证的配置模式），确认 scout 成交后**主做市双腿报单均被连带撤掉**、无即时回调重挂（下一 tick 才重挂）、无自成交与无撤单风暴；默认关闭组确认零 scout 单。
5. **统一检查项**：`rc=0`、2 次运行 `trades/closes/funds/positions` sha256 100% 一致、`CONFIG-AUDIT` 三源 `unknown=0`、独立盈亏勾稽（误差 <0.01）；汇报净盈亏（日均值及逐日）、毛利跳/手、分持仓时长平仓毛利、日均 `sum|netpos|` 与单合约 `≥30` 手分钟数、retreat 超宽暂停次数与有效时间恢复时长分布（分离市休市间隙）、`maxPosition` 停报、日亏强平触发与强平成交、收盘持仓（含多空分方向列示）以及净化后的 `ratio/riskp`。如实披露所有盈亏区间，不只挑盈利窗口。

---

## 8. 实施顺序与仍未拍板的可选项边界（防止擅自捆绑）

### 本次 v2.0 用户已拍板、获批后即可实施的定稿范围
- 三主模式主报价全部单层单对化（B2 手数/价格/retreat/保有与 B1 同源，仅单腿独立准入、无 `W_max` 成对约束）；
- 三模式统一 retreat 硬检验（分方向最新价、退后 N 跳、T 到期清空、主腿成交触发、scout 成交不触发）；上游 `FillRetreatPolicy` 删除，内钳与保有统一硬边界；
- A/B1 因 retreat 装不进 `W_max` 暂停双边报单，下一 tick 行情线程重算检验恢复；
- 部分成交整对撤剩余，成交回报线程只撤/记锚，下一 tick 行情线程 `processQuoting` 重算挂单；
- Scout 可选默认全关、成交强制快撤 scout 并连带整对撤主做市报单、scout 与主 retreat 隔离；
- 配套清理：多层主数组退役、`SelfTradeCalibrator` 死退锚状态与 `processTradeFill` 死壳清理、`requoteAfterFill` 内部算法统一净化与 STALE 归属标记、报价统计回调污染修复。

### 附录：以下事项本轮**未拍板**，默认**不做、不捆绑**进本次实施
1. B1/A 接入 `force_obligation` 做库存单腿减负（以及 `force_exit_hold_ms` 滞回等）；
2. `SideFillBreaker` 改为按触发方向单腿停（线上 `maxConsecutiveSameSide=5` 数值不动，暂停作用域变更需单独拍板）；
3. Taker 30s 部分成交冷却缩短 / 在途扣除调整；
4. `RiskLiquidator.h` 平今/平昨游标改为今仓优先 + 看门狗翻转（虽属强平优化，仍单列待拍板）；
5. 多空各 1 手净仓 0 残余锁仓：维持**只记录为已知外部限制**（`UftMocker::stra_get_position` `iFlag=3` 返回净仓，而 `positions.csv` 按方向记录；实盘 `stra_get_position(1/2)` 为账户级持仓，**严禁用其自动平仓**以免平掉其他策略仓位），框架根治需用户另行专项授权。


---

## 9. v2.0 实施与验证结果记录（2026-12-27 实测）

### 9.1 构建、单测与红线核验（全部通过）

- **构建环境**：Linux 原生 ext4 全新空目录 `/root/v20_src`（rsync 源码）与 `/root/v20_build`（全新 cmake Release）。期间仅修正 `StrategyCoordinator.cpp` 两处纯 `.cpp` 作用域/重复声明笔误（未再改头文件），重编 `TestUnits` 时修正测试 lambda 捕获与 2 处测试期望（验证后确认实现输出即暴力全局最优解，系手算期望误读同函数内前一行 `raw_ask=111`）。
- **源码一致性**：编译完成后 `diff -rq src /root/v20_src` 差异数为 **0**（编译源码与工作树全树逐字节一致），`libWtFutuCore.so` sha256 = `f0add18f6d8ee956913bb0d5d52e53592dc5cdc54982debf41be42aae9ddef1c`。
- **C++ 单测**（同一构建树产出的测试二进制与 `.so`，无 ABI 混用）：
  - `TestUnits`：**518 / 518 通过**（含新增/重写 v2.0 用例：2 万组带 retreat 硬边界暴力对拍 `valid`/`pt_eff`/选点最优精确相等、超宽暂停提前恢复与到期清空恢复、买卖锚互不覆盖、A 原生对 retreat、B2 同源手数与单腿准入、scout 强制连撤、统计回调不污染豁免）；
  - `TestUnitsCore`：**52 / 52 通过**；
  - `TestUnitsUft`：**37 / 37 通过**。
- **Python 测试**：`futu-ui/middleware` UI pytest **16 / 16 通过**；`scripts/deployment/tests/test_ops_scripts.py` **49 / 49 通过**。
- **红线与未拍板项边界核验（零改动确认）**：
  - `src/Includes/IUftStraCtx.h`（虚表）、`src/TraderEsunny`、`src/TraderCTP`、`src/WtBtCore`、`src/WtCore` 本轮 **零改动**（`git diff` 为空）；`src/WtUftCore/` 本轮未触碰（保留此前批次已改内容原样）；
  - 未拍板附录项全部未动：`RiskLimitsConfig.h`（`maxConsecutiveSameSide` 5）、`SideFillBreaker.h` 与 `FutuRiskMonitor.cpp` 双停语义、`RiskLiquidator.h` 游标、`CloseoutExecutor`、Taker 冷却、`force_obligation` 消费逻辑均保持原状；
  - 全程未 commit、未 push、未部署、未改线上任何文件/配置/进程；源码写入全为同目录临时文件 + `os.replace` 原子替换，无 `.tmp` 残留；`AGENTS.md` 只纯追加。

### 9.2 回测矩阵总体质量核验（22 组 × 2 次 = 44 轮全部通过）

统一固定时钟 shim（`full_clock2_a.so`）+ `WT_BT_SEED=42`；每组独立目录跑 2 次：
- **22 / 22 组两次运行 `trades/closes/funds/positions` 四个 CSV sha256 100% 一致**（完全确定性）；
- **22 / 22 组 `rc=0`、`CONFIG-AUDIT` 全部来源 `unknown=0`**、`FutuHotParam` `baseSpread` 生效值断言通过；
- **22 / 22 组独立盈亏勾稽全部精确为 0**：`funds.csv` 末行 `closeprofit + positionprofit - fee = dynbalance`（误差 0.0），`closes.csv` `profit` 汇总与累计 `closeprofit` 差值误差 0.0；
- 默认 scout 关闭的 20 个非 scout 组日志中 scout 成交计数全部为 **0**（确认默认全关生效）；B2 两组运行均打印新版单层自由日志（`b2log=1`，确认单层 B2 内核生效）。

### 9.3 B1 主矩阵结果与基线对比（`retreat = 3 跳 / 5s` 为模板默认参数）

| B1 参数组 | 时段 | 基线净盈亏 | v2.0 净盈亏 | 逐日独立净盈亏（元） | 日均 `sum\|netpos\|` | 最大单合约净仓 | `IRREVERSIBLE` 天数 | 每日收盘净仓 |
|---|---|---:|---:|---|---:|---:|---:|---|
| **优选 `bs15, pt1, W20`** | 06-08 单日 | 基线约 +14.32 万* | **+124,164.6（+12.42 万）** | +124,164.6 | 19.66 | 49 | 0 | 净仓 0（无残余） |
| **优选 `bs15, pt1, W20`** | 第 1 周 5 日 | **+193,325.8** | **+208,279.4（+20.83 万）** | +124,164.6 / +271.6 / -7,304.4 / +35,279.2 / +55,868.4 | **18.28** | 49 | 0 | **每天净仓全 0** |
| **优选 `bs15, pt1, W20`** | 周外 3 日 | **-72,475.0** | **-30,529.6（-3.05 万，少亏 4.19 万）** | -16,756.4 / -12,461.8 / -1,311.4 | 24.85 | **30** | 0 | **每天净仓全 0** |
| 优选参数 retreat 敏感性 `2跳/2s` | 第 1 周 5 日 | +193,325.8 | **+202,077.0（5 天每日全正）** | +126,446.4 / +8,828.4 / +6,871.2 / +7,777.2 / +52,153.8 | 18.23 | 50 | 0 | **每天净仓全 0** |
| 优选参数 retreat 敏感性 `2跳/2s` | 周外 3 日 | -72,475.0 | -85,225.2（比 3跳/5s 差，参数敏感） | -84,046.0 / -8,079.0 / +6,899.8 | 27.13 | 34 | 0 | **每天净仓全 0** |
| 错配 `bs15, pt10, W10` | 06-08 单日 | -1,117,451.4 | **-120,713.8（首日改善约 100 万）** | -120,713.8 | 19.71 | 52 | 0 | 净仓 0（无残余） |
| 错配 `bs15, pt10, W10` | 第 1 周 5 日 | **-1,628,697.6** | **-508,662.0（少亏 112 万，-68.8%）** | -120,713.8 / -137,019.4 / -108,848.0 / -95,961.8 / -46,119.0 | **21.39**（原 104~132） | 52 | **0**（原 3 天） | **每天净仓全 0** |
| 错配 `bs15, pt10, W10` | 周外 3 日 | -305,786.4 | **-417,829.0（周外错配组变差，如实披露）** | -148,613.8 / -216,766.4 / -52,448.8 | 29.36 | 43 | 1 | **每天净仓全 0** |
| 窄宽 `bs15, pt1, W10` | 第 1 周 5 日 | -1,057,670.6 | **-229,110.8（少亏 78.3%）** | -84,023.2 / -84,140.8 / -22,525.8 / -53,272.2 / +14,851.2 | 19.86 | 44 | **0** | **每天净仓全 0** |
| 窄宽 `bs15, pt1, W10` | 周外 3 日 | — | **-207,298.4** | -58,661.2 / -129,231.8 / -19,405.4 | 27.73 | 38 | **0** | **每天净仓全 0** |
| 原模板 `bs2.5, pt10, W10` | 第 1 周 5 日 | **-1,216,016.6** | **-979,153.0（少亏 23.69 万）** | -231,994.2 / -239,334.8 / -224,978.6 / -191,987.8 / -90,857.6 | 25.18 | 54 | **2**（原 3 天） | **每天净仓全 0** |
| 原模板 `bs2.5, pt10, W10` | 周外 3 日 | -710,294.6 | **-634,258.2（少亏 7.60 万）** | -278,670.0 / -229,565.2 / -126,023.0 | 36.07 | 54 | 1 | **每天净仓全 0** |

\* 注：06-08 单日优选基线在该时段单独运行值不在本次重跑组内，5 日首日基线分项为 +143,163.6（单日独立配置可能与 5 日连续回放 pre_close/跨日状态略有差异）；错配 06-08 单日基线 `-1,117,451.4` 与第三批单日基线 `dynbalance` 完全一致。

**B1 收盘持仓精确口径**：所有 B1 组**每天收盘净持仓均为 0**。部分交易日 `positions.csv` 留有 `LONG k / SHORT k` 相等的多空分方向小残余（如 1+1、2+2 手，净敞口为 0）——即此前已记录的外部持仓口径限制（closeout/强平按净仓判平不会平净 0 对锁腿），本批按拍板不改动 closeout 逻辑，已如实列示。`maxPosition` 停报次数在错配组第 1 周由基线 **729 次降到 1 次**。

### 9.4 A（原生 quote）与 B2（单层自由）对照结果

| 模式/参数组 | 时段 | 基线净盈亏 | v2.0 净盈亏 | `IRREVERSIBLE` 天数 | 日均 `sum\|netpos\|` | 收盘净仓情况（如实披露） |
|---|---|---:|---:|---:|---:|---|
| **A 优选 `bs15, pt1, W20`** | 第 1 周 5 日 | -17,345.6 | **+100,615.0（+10.06 万）** | **0**（基线 1 天） | 21.58 | 每天净仓全 0 |
| **A 优选 `bs15, pt1, W20`** | 周外 3 日 | -110,714.6 | **-165,054.4（周外弱于基线）** | **0** | 39.44 | 最后一天净仓 0；中间日 06-23 有 **5 手净空残余过夜**（次日平掉） |
| A 错配 `bs15, pt10, W10` | 第 1 周 5 日 | -1,313,972.8 | **-506,349.0（少亏 80.76 万）** | 1（基线 2 天） | 24.86 | 每天净仓全 0 |
| A 错配 `bs15, pt10, W10` | 周外 3 日 | -253,858.2 | **-390,341.2（周外净亏变大）** | **0**（基线 2 天） | 38.56 | 最后一天净仓 0；中间日 06-23 有 5 手净残余（次日平掉） |
| **B2 优选 `bs15, pt1, W20`** | 第 1 周 5 日 | —（B2 已全新单层化） | **+89,745.2（+8.97 万）** | **0** | 19.85 | **每天净仓全 0**；最大单合约 35 手，开多/开空 1025/1171 手 |
| **B2 错配 `bs15, pt10, W10`** | 第 1 周 5 日 | — | **+143,288.0（+14.33 万，4 盈 1 小亏）** | **0** | 19.47 | **每天净仓全 0**；最大单合约 43 手，开多/开空 1299/1316 手（≈1:1），毛利 +2.74t/手 |

### 9.5 Scout 开启专项与结论

- **scout 开启组（B1 `scoutEnabled: true`）**：`scout` 小单成交日志极多（含日志双写计数约 1.9 万次/5 日），**scout 成交强制连带整对撤主做市报单确实生效**（主单开平周转手数由无 scout 时的约 1.2k/1.4k 手激增至 3.0k/3.8k 手以上），导致：
  - `B1 scoutOn 优选 w5`：净盈亏从默认关闭时的 **+20.83 万** 变为 **+797.6 元（基本打平）**；
  - `B1 scoutOn 错配 w5`：净盈亏 **-817,780.2 元**。
- **结论**：开启 scout 后探测小单频繁被成交并连带撤主做市对，会大幅放大主报价撤换周转、稀释主做市价差利润——**实证完全支持用户拍板的「scout 作为可选配置、默认全部关闭、成交强制连撤主单」设计**。单测 `ScoutFillForceCancelsMainPairEvenWhenEscalateConfigFalse` 直接断言了 scout 成交时买、卖两条主腿剩余单均被撤且回调内不发新主单。

### 9.6 总体结论与产物索引

- **v2.0 定稿业务规则已完整落地并经全量测试与确定性回测验证**；主报价单层统一、retreat 作为内钳/保有硬业务检验、T 到期清空、超宽暂停下一 tick 恢复、成交回报只撤/下拍行情线程重算、scout 独立可选默认关闭且强制连撤主单等契约均有单测或回测证据支撑。
- **风险端改善确定性强**：裸仓滚雪球基本消除（B1 各组日均总净库存降到 ~18~36 手量级），多数此前触发日亏强平的参数组不再触发 `IRREVERSIBLE`，B1/B2 每日收盘净仓全部清零。
- **收益端如实说明**：优选 B1（`bs15, pt1, W_max=20`）在默认 `retreat 3跳/5s` 下两周表现均优于原基线（+20.83 万 vs +19.33 万；周外 -3.05 万 vs -7.25 万）；但错配组、窄 `baseSpread` 组和 A 模式在部分周外区间仍亏损或弱于基线，**本方案不宣称所有参数所有时段都盈利**。线上是否切换参数仍须结合线上实盘盘口与风控偏好另行评估（本轮未改线上配置/进程）。
- **产物索引**：
  - 构建与测试二进制：`/root/v20_build/build_x64/Release/bin/`；单测日志：`/root/v20_test_units.log`、`/root/v20_test_units_core.log`、`/root/v20_test_units_uft.log`；Python 测试日志：`/root/v20_ui_pytest.log`、`/root/v20_ops_test.log`；
  - 回测汇总 JSON：`/root/v20_bt_summary.json`；每轮回测独立产物目录：`/root/bt_v20/<tag>_r0` 与 `_r1`；回测脚本：`/root/run_v20_bt.py`；
  - 本轮修改的源码文件共 15 个（`src/WtFutuCore/` 内，不含此前批次已有改动），修改测试文件共 6 个（`src/TestUnits/` 内），未新增或删除任何 yaml 配置键。


---

# 10. v2.1 实施与全量验证结果（P0 乱序漏接修复 + P1 死配置清理 + A/B2 开放 scout + `requoteAfterFill` 退役）

> 用户批复原话：「认可，其次A和B2也能开 scout和requoteAfterFill 退役」。
> 本节为追加记录；方案与验收口径事前已按纪律纯追加进 `AGENTS.md`（v2.1 实施计划段），随后才动代码。
> 全程未 commit、未 push、未部署线上、未改线上 yaml/配置/进程，未触碰 `IUftStraCtx` 虚表、`WtCore`、`WtBtCore`、`WtUftCore`、`TraderEsunny`、`TraderCTP`，未拆 `_cb_mtx`，未改 `maxConsecutiveSameSide=5`。

## 10.1 改动摘要

1. **P0 实盘乱序/迟到成交漏接修复**：
   - 根因：实盘 `TraderAdapter` 的 `on_order` 与 `on_trade` 为独立同步推送无排序缓冲；终态 `onOrder`（`left==0`/`isCanceled`）会立即删 `_order_id_to_level`（模式 A 也会在新对挂出时覆盖 `_nq_tracked_lids`），而旧 `processTradeFill` 以易失的 `isMyOrder` 作唯一入口门，导致「先终态 `on_order` 后 `on_trade`」或撤后在途迟到成交被静默丢弃（漏写 retreat 锚、漏整对撤兄弟腿、scout 漏连带撤主单）。
   - 实现：`FutuQuoter` 新增容量固定 **4096 环形 FIFO 近期发单路由保留表** `_recent_order_info`（与 `_self_cancel_ring` 同款 map+ring 淘汰，绝不无界增长），在 `registerPlacedOrderUnlocked`（B1/B2 主腿、scout）与模式 A `stra_quote` 成功处登记 `{kind, level, is_bid}`（A 腿新增内部 `KIND_A_QUOTE=3` 精确记录买卖方向，不依赖当前 `_nq_bid_lid` 反推）；`onOrder` 终态清理活动槽与 `_order_id_to_level` 逻辑不变，但**不删保留表**，支持一张单多笔部分成交的多次 `onTrade`。
   - 统一入口：`FutuQuoter::onTrade` 返回 `bool`（是否本 Quoter 近期单并已处理），**内部一次 `_lock` + 一次 `orderApiMutex` + 一次查表**完成分流：非本 Quoter 返回 `false`；scout 命中执行快撤全部 scout + 强制连带撤主（A 走 `sendNativeCancelUnlocked`），**不写主 retreat 锚**；主腿命中写本方向主 retreat 锚 + 整对撤主剩余。删除公开 `onScoutFillCancelObligation`，废除外部调用顺序契约。`FutuRuntimeOps::processTradeFill` 简化为遍历 quoter 调 `if (quoter->onTrade(...)) break;`；`isMyOrder` 仅保留给活动槽管理（`onOrder`/`onEntrust`/重扫/STALE 标记）。
2. **P1 假配置/死参数彻底清理与 B1/B2 去重**：
   - 全链删除字段与 loader 读取（并加 `quoting.*` / coordinator 根白名单保证旧 yaml 残留 `unknown=0` 且不假生效）：`obligTargetSpreadTicks`（含超范围拒绝加载死校验与 `resolveObligationTargetSpreadTicks`/`target_spread_ticks`）、`qtyDecayFactor`（历史 F1 手数衰减参数，自 v2.0 手数统一拍板起在 Quoter 已不生效；白名单注释、`CONFIG.md` 与汇报中均明示废止，绝不靠假读取掩盖）、`scoutCancelOnFill`、`scoutEscalateMain`。
   - `QuoterConfig` 删除 5 个主内核零消费字段：`num_levels`、`level_step`、`level_qty_multiplier`、`sticky_threshold`、`improve_retreat_ratio`；`updateQuotingParams` 精简为只写 `base_spread/base_qty` 两参；删除 `updateStickyParams`；`verifyLiveOnComponents` 同步只校验 Quoter 真实生效的 4 项 readback。`FutuMmConfig.quoting` 中这 5 个镜像字段仅为 24 槽 `HP_*` 固定热参数组与 UI 契约保留（loader 继续读取故 `unknown=0`），24 槽表与 UI 契约未动。
   - `ObligationBandInput` 删除从不读取的 `target_spread_ticks` 与 `prefer_tighten_ask`。
   - `retreatTicks`/`retreatCooldownMs` 从 `SelfTradeCalibratorConfig` 剥离（字段、`fromVariant` 读取、`setConfig` 清洗全部移除）：由 `FutuModuleAssembler` 直接从 `modules.selfTradeCalibrator` 节点经 `FutuConfig::readDouble/readUInt32` 读取并按原规则清洗后注入 `Quoter::setMainRetreatParams`（`noteRead` 路径不变，`modules` 白名单覆盖，读入值与 v2.0 完全一致）。
   - `FutuHotParamManager::crossCheckIssues` 第 2 项由废弃多层/scout 混排深度公式改为单层主手数口径 `round(base_qty)` vs `obligation_min_qty`（告警文案 `single-leg main depth`），不再在实盘热参初始化/调整时因多层公式发出错误告警。
   - B1/B2/A 共用私有非虚 helper：`mainQtyObUnlocked()`、`mainGuardTicksUnlocked()`、`fillMainBandInputUnlocked()`、`mainSingleLegKeepOkUnlocked()`，手数/护栏/带输入/单腿保有判据代码级同源；B1 额外保留 `pair_spread_ok` 成对 `W_max` 考核，B2 不加。
   - 删除零调用 `retreatPairOnFill()` 与转发壳 `cancelSideByDirection`（保留 `useBilateralQuote()`、`OrderLevelInfo.level` 避免无意义白盒聚合测试破坏）。`requoteThrottleAllow` 纯函数保留给 `test_v10_r9.cpp` 独立单测，`requoteWallNowMs`/`setRequoteClockForTest` 保留给回测时钟一致性单测。
   - 仓内权威模板 `config/config.yaml`、`config/config_demo_prod.yaml`、`config/coordinator.yaml` 与 `CONFIG.md` 同步更新注释并移除已退役死键（保留 `test_futu_config_contract.cpp` 要求的全部键）；未触碰线上任何文件。
3. **A 与 B2 开放 scout（默认仍全 `false`）**：
   - 删除 loader 对 B2 和 A 的 `scoutEnabled` 拒绝分支；scout 子参数读取改为**无条件 `readDouble`**（`scoutEnabled:false` 配子键也不产生 `unknown`），`scoutQty` 整数 `[1,baseQty]` 与 offset/move/budget 范围校验提升到公共作用域对 **A/B1/B2 三模式统一生效**；`quoteMinIntervalMs`/`quoteCancelRetryMs` 也改为无条件读取记账。
   - 模式 A 接入 scout 闭环：`refreshQuotes` A 分支在原生对刷新后维护 scout（参考当前非终态 `_nq_bid_price/_nq_ask_price` 回退 `req.mid` 做包络内界），`risk_exempt`（宽度风控或 allow/pending_drain 抑制）或 `scout_enabled=false` 时幂等撤净 scout；`cancelAll`/`cancelSide` A 分支同步撤 scout；A 模式 `collectOrdinaryLevelsUnlocked` 只含 scout 槽使 `reconcileSlotsWithTracker` 在 A 下只收敛 scout 普通单（原生对仍由专属状态机管理）。A 的 scout 成交经统一 `onTrade` 快撤 scout 并 `stra_cancel_quote` 连带撤原生对。
4. **`requoteAfterFill` 彻底退役（报价唯一入口 = 行情线程 `processQuoting`）**：
   - 删除 `FutuRuntimeOps.cpp` `onOrder` 撤成回调中的 `requoteAfterFill` 调用与 `is_self_cancel` 临时块（下方 `untrackOrder`/closeout/router/arb 清理原样保留），`StrategyCoordinator::requoteAfterFill` 方法与声明整体删除。
   - 删除 `CoordinatorConfig.requote_after_fill_min_interval_ms`、`_last_requote_ms` 与 `getLastRequoteMsForTest`、只供事件补挂查询的 `_pause_quoting_codes` 集合（含 `runFreshQuoteCore` 内 insert/erase 和 `resetSession` clear），消除 SpreadOptimizer `pause_quoting` 集合残留面。
   - `_last_quote_params`/`CachedQuote` 精简为 `{l0_bid, l0_ask, spread_mult, cold_start, valid}`（仅保留给 `getLastColdStartForTest` 与 `getCachedQuoteForTest` 测试只读 getter），去掉每拍 `decision` 深拷贝及 `allow_*`/盘口/上下限等事件补挂缓存字段。

## 10.2 构建与单元/脚本测试证据

- 构建：ext4 全新空目录 `/root/v21_src` + `/root/v21_build`（`/mnt/d` 源树 `rsync` 后 `cmake -DCMAKE_BUILD_TYPE=Release`）。首次全量构建仅 `test_fix_coordinator_guards.cpp` 一处漏删 3 行 `QuoterConfig` 死字段测试赋值报错（其余目标含 `libWtFutuCore.so` 均已通过），修复后完成全量构建。完成后核验 `/root/v21_src` 与当前工作树 **全部 `.cpp/.h` 文件逐字节 0 差异**；v2.1 相对 v2.0 源码快照 `diff -rq` 改动文件全部位于 `src/WtFutuCore` 与 `src/TestUnits`（另有报告文档本身），框架/网关/`WtUftCore` 零改动（`src/WtUftCore/TraderAdapter.*` 的工作树 mtime 为 `2026-12-27 01:00/01:35`，早于本轮 v2.1 一天，属既有历史改动）。
- C++ 测试：
  - `TestUnits` **524/524 全过**（原 518 + 新增 6：4 个 `OutOfOrderFillRoute.*` 乱序专项 + 2 个 `ScoutModeOpenV21.*` A/B2 scout 专项；另迁移了 `test_fix_coordinator_guards.cpp` 全部 `requoteAfterFill` 测试到 `processQuoting`/B+ 槽位防叠单验证，更新了 scout 连带撤、单层深度交叉校验与三模式 scout loader 准入测试）。
  - `TestUnitsCore` **52/52 全过**；`TestUnitsUft` **37/37 全过**（`/root/v21_test_units_uft.log` rc=0）。
  - **如实披露 `TestUnitsUft` 既有偶发并发崩溃**：首轮整包 `TestUnitsUft` 曾以 rc=134（glibc `sysmalloc` 断言）崩在 `ReviewTraderAdapter.ConcurrentRejectStrictOrderExactlyOnceAcrossSinks`。为定责做了 25+25 次全量循环对照（同一台机器、相同环境）：**未改动的 v2.0 原版二进制 25 跑崩 2 次**（1 次 SIGSEGV rc=139、1 次 malloc 断言 rc=134，均停在该同一用例入口），v2.1 二进制 25 跑崩 1 次（rc=134 同一用例）。两版 `WtUftCore` 源码逐字节相同、本批未触碰任何 `TraderAdapter`/上下文代码，证明该崩溃为 `TestUnitsUft` 既有跨用例/并发内存竞态 flake（约 4%~8% 触发率），与 v2.1 无关。按框架红线未改 `WtUftCore`；单独全绿存档日志为 `/root/v21_test_units_uft.log`，对照统计留存于 `/tmp/opencode/uft_stress_result.txt`。是否另行立项排查该 `TestUnitsUft` 并发用例请用户决定。
  - `TestUnits` 动态符号表无 `TraderAdapter` 强定义符号；`FutuRiskMonitor` 仅注释差异。
- Python / 脚本测试：UI middleware `test_hotparam_api.py` pytest **16/16 通过**（在 ext4 保留仓库层级的 `/root/v21_repo_mirror` 拷贝树运行）；ops `scripts/deployment/tests/test_ops_scripts.py` **49/49 通过**（在 ext4 拷贝树 `/root/v21_scripts_test` 运行）。
- Git/线上边界：`git diff --cached` 为 0，`HEAD=8fdb528c5e0c182914798da52b745007de83267b` 不变；`AGENTS.md` 全程仅纯追加（前缀 sha256 校验通过）。

## 10.3 回测矩阵验证（共 28 组 × 2 = 56 轮，固定时钟 shim + `WT_BT_SEED=42`）

脚本：`/root/run_v21_bt.py`；结果 JSON：`/root/v21_bt_summary.json`；每组输出目录 `/root/bt_v21/`（未覆盖 `/root/bt_v20` 的 v2.0 基线产物）。

### A. 原 v2.0 22 组与 v2.0 基线逐字节 sha256 对拍（`trades.csv`/`closes.csv`/`funds.csv`/`positions.csv`）

结果：**22/22 组全部 `det_ok=True`（v2.1 两次运行逐字节一致）、`same_sha_as_v20=True`（与 v2.0 基线 CSV 四个文件 sha256 100% 逐字节一致）、`unk0=True`、`eff_bs_ok=True`、`rc=0`、`identity_err=0`、`cp_match_err=0`**。证明 P0 正序路径重构、P1 死代码清理、B1/B2 去重、`retreat` 参数直读注入与 `requoteAfterFill` 退役对全部既有报价/scout/retreat 回测行为零漂移（连 scout 开启的 2 个 B1 组也逐字节一致）。

| 组 | 模式 | 周净盈亏(元) | 分日盈亏 | det | sha==v2.0 | unknown=0 |
|---|---|---|---|---|---|---|
| `B1_bs15_pt1_w20_d1` | B1 | 124164.60 | [124164.6] | True | True | True |
| `B1_bs15_pt1_w20_w5` | B1 | 208279.40 | [124164.6, 271.6, -7304.4, 35279.2, 55868.4] | True | True | True |
| `B1_bs15_pt1_w20_xw3` | B1 | -30529.60 | [-16756.4, -12461.8, -1311.4] | True | True | True |
| `B1_bs15_pt10_w10_d1` | B1 | -120713.80 | [-120713.8] | True | True | True |
| `B1_bs15_pt10_w10_w5` | B1 | -508662.00 | [-120713.8, -137019.4, -108848.0, -95961.8, -46119.0] | True | True | True |
| `B1_bs15_pt10_w10_xw3` | B1 | -417829.00 | [-148613.8, -216766.4, -52448.8] | True | True | True |
| `B1_bs15_pt1_w10_d1` | B1 | -84023.20 | [-84023.2] | True | True | True |
| `B1_bs15_pt1_w10_w5` | B1 | -229110.80 | [-84023.2, -84140.8, -22525.8, -53272.2, 14851.2] | True | True | True |
| `B1_bs15_pt1_w10_xw3` | B1 | -207298.40 | [-58661.2, -129231.8, -19405.4] | True | True | True |
| `B1_orig_bs2p5_w10_d1` | B1 | -231994.20 | [-231994.2] | True | True | True |
| `B1_orig_bs2p5_w10_w5` | B1 | -979153.00 | [-231994.2, -239334.8, -224978.6, -191987.8, -90857.6] | True | True | True |
| `B1_orig_bs2p5_w10_xw3` | B1 | -634258.20 | [-278670.0, -229565.2, -126023.0] | True | True | True |
| `B1_bs15_pt1_w20_R2T2s_w5` | B1 | 202077.00 | [126446.4, 8828.4, 6871.2, 7777.2, 52153.8] | True | True | True |
| `B1_bs15_pt1_w20_R2T2s_xw3` | B1 | -85225.20 | [-84046.0, -8079.0, 6899.8] | True | True | True |
| `A_bs15_pt1_w20_w5` | A | 100615.00 | [-3408.0, -102794.4, 51211.4, 86297.0, 69309.0] | True | True | True |
| `A_bs15_pt1_w20_xw3` | A | -165054.40 | [-154349.6, -70728.5, 60023.7] | True | True | True |
| `A_bs15_pt10_w10_w5` | A | -506349.00 | [-45747.4, -225781.4, -137430.2, -108855.4, 11465.4] | True | True | True |
| `A_bs15_pt10_w10_xw3` | A | -390341.20 | [-235044.8, -135032.9, -20263.5] | True | True | True |
| `B2_bs15_pt1_w20_w5` | B2 | 89745.20 | [107825.6, -25761.8, -23939.8, 8478.0, 23143.2] | True | True | True |
| `B2_bs15_pt10_w10_w5` | B2 | 143288.00 | [103755.0, -13044.8, 8726.6, 36614.6, 7236.6] | True | True | True |
| `B1_scoutOn_bs15_pt1_w20_w5` | B1 | 797.60 | [16568.4, -61625.2, -33566.2, 8335.6, 71085.0] | True | True | True |
| `B1_scoutOn_bs15_pt10_w10_w5` | B1 | -817780.20 | [-256696.4, -172246.0, -197136.6, -177923.0, -13778.2] | True | True | True |

### B. v2.1 新增专项组（全死键/非法死值白名单兼容 + A/B2 开 scout 新能力）

- 死键兼容组在 `quoting` 中故意注入全部已废止键（含 **`obligTargetSpreadTicks: 999`** 这一在 v2.0 会被 loader 直接拒绝启动的超范围值、`qtyDecayFactor: 0.7`、`scoutCancelOnFill: false`、`scoutEscalateMain: true`、未开 scout 时的 scout 子参数与节奏参数），并在 `coordinator.yaml` 的 `coordinator:` 根节点注入 `requoteAfterFillMinIntervalMs: 123`。两组均正常启动完成回测、`unknown=0`，且成交/平仓/资金/持仓 CSV 与对应无死键干净 B1 组 **sha256 100% 逐字节一致**。

| 组 | 类型/对照 | 检验1 | 检验2 | 检验3 | 补充指标 |
|---|---|---|---|---|---|
| `B1_deadkeys_compat_w5` | 对照 `B1_bs15_pt1_w20_w5` | sha==无死键组=True | det=True | unk0=True | net=208279.40 |
| `B1_deadkeys_compat_xw3` | 对照 `B1_bs15_pt1_w20_xw3` | sha==无死键组=True | det=True | unk0=True | net=-30529.60 |
| `A_scoutOn_bs15_pt1_w20_w5` | 新开放能力 (scoutOn) | det=True | unk0=True | net=-81106.80 (daily=[-5421.6, -115913.8, -30879.6, -20411.6, 91519.8]) | scout成交处置日志=19836；开买/开卖=3372/3868手；idErr=0.0 |
| `A_scoutOn_bs15_pt1_w20_xw3` | 新开放能力 (scoutOn) | det=True | unk0=True | net=-337558.00 (daily=[-268230.4, -59431.6, -9896.0]) | scout成交处置日志=12186；开买/开卖=1823/2215手；idErr=0.0 |
| `B2_scoutOn_bs15_pt1_w20_w5` | 新开放能力 (scoutOn) | det=True | unk0=True | net=37084.20 (daily=[4624.4, -41376.6, -28319.8, 21348.4, 80807.8]) | scout成交处置日志=19896；开买/开卖=2515/3910手；idErr=0.0 |
| `B2_scoutOn_bs15_pt1_w20_xw3` | 新开放能力 (scoutOn) | det=True | unk0=True | net=-258175.00 (daily=[-262510.2, -28874.6, 33209.8]) | scout成交处置日志=12188；开买/开卖=1894/1731手；idErr=0.0 |

## 10.4 业务使用提示（不变红线）

- `scoutEnabled` 现已在 A/B1/B2 三模式均可配置开启，但**默认仍为 `false`**；v2.0 与 v2.1 实测均表明 scout 开启会摊薄主做市利润（详见上文 scout 对照组净盈亏），是否开启须由用户按具体合约自行拍板，线上配置未做任何改动。
- `qtyDecayFactor` 在 v2.0 手数统一拍板后已不再控制主手数，v2.1 连 loader 假读取与配置字段一并删除（yaml 残留 `0.7` 只会被白名单静默豁免，不会生效也不会报错）。线上若希望主手数变化只能改 `baseQty`（热参 `base_qty` 仍实时生效）。
- `requoteAfterFill` 退役后，实盘外部非主动撤成后的补挂统一等到下一 tick 行情 `processQuoting`（成交回报线程仍即时写主 retreat 锚并整对撤剩余，风控防线不延迟）。
- `maxConsecutiveSameSide=5`、强平/closeout/taker/纯平仓不受 MM 门禁卡死、不拆 `_cb_mtx`、不解析柜台错误码、不伪造 `on_entrust(true)` 等长期红线全部保持原样。
