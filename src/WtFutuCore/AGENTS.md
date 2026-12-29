# WtFutuCore 工作规则、现状与遗留任务清单（精简现行版）

> **2026-12-29 精简说明**：经用户明确指令「分析一下 AGENTS.md，对照项目现状哪些遗留任务还没完成，同时简化文件，对于过时的方案设计以及问题等可以简化」对本文件做整体重构精简。
> - 精简前原文件共 **1,035,688 字节 / 9,317 行**，逐字节 sha256：`f41bd51eb25d41e8d6f6bfe0728638dbfdae57a24ff9b24347504f895914dca3`，已完整备份于：
>   - 仓库归档：`src/WtFutuCore/docs/archive/AGENTS_FULL_BACKUP_PRE_SIMPLIFY_2026-12-29.md`
>   - 本机备份：`/root/AGENTS_FULL_BACKUP_PRE_SIMPLIFY_2026-12-29.md`
> - 所有 8–12 月逐批方案正文、旧诊断过程与已闭环记录均保存在上述备份及 `docs/` 各报告中；本文件只保留**现行有效规则、v2.2 代码现状、经代码核实的未闭环遗留任务与构建部署规程**。
> - **同日复核修正（2026-12-29，用户指令「按复核结果修正 AGENTS.md」）**：在独立复核后补回精简时漏写的 3 条现行规则（delta/position 语义边界 §1.4、`esunny_cleanup` 禁自动清场红线、`src/WtFutuCore/config/` 权威来源），修正遗留项 B-2（降级为 P3 死输出/口径残留）与 B-5（改用 v2.1 最新实测拒单数），补充 B-1 精确行号链。修正前版本 sha256：`cebbeb41987e22ee750d19be8046e32e3186722b6999a9b392629cfd83d4b2ea`（另存 `/root/AGENTS_v23_pre_review_fix_2026-12-29.md`）。
> - **后续维护纪律（替代旧的「按日期无限纯追加」做法）**：本文件采用**就地更新对应章节**保持单一事实源；新的详细方案与实施报告写入 `docs/design/` 或 `docs/review/` 独立文档，本文件只登记链接、关键结论、现行规则变化与遗留项状态流转。禁止再把整段代码/逐行 diff 方案追加进本文件。

---

## 当前执行计划（2026-12-29 用户已拍板执行：A-1~A-6 本地先行 → B 组修复 → 非交易窗口一次性上线）

> 详细分文件方案、根因证据、测试矩阵与上线/回滚步骤见 **`docs/design/EXEC_PLAN_A1_A6_B_GROUP_2026-12-29.md`**（本块在完成全部阶段后收敛状态更新至 §3 对应条目）。
> 用户已确认的 5 项决策：
> 1. 所有线上写动作（A-2 5 件套上线重启、A-4 线上 config 修改、A-5 UI 同步重启中间件、A-6 远端旧 staging 清理）**全部放到 B 组修复验证完成后，在同一安全非交易窗口一次性执行**；此前对线上只做只读核查与 scp 拉取副本。
> 2. 上线前必修 **B-1 + B-3 + B-4 + B-7**；B-8 只读核查只挑零风险小项；B-5/B-6 另立专项不阻塞上线；B-2 不改公式。
> 3. 仓内模板写 `baseSpread=15.0, protectTicks=1.0, obligationMaxSpreadTicks=20`；线上 B 组后窗口中 **EC 用优选全套（含 `retreatTicks=3/5000`）、MA 保持现有报价与 retreat 参数不变**（均显式 `quoteMode: "B1"`）；EC 因先修 B-1 P0 保持原套利开启，MA 保持原关闭。
> 4. 线上 EC/MA `portfolio.maxDelta` 改 `20`（`< maxPosition=24`），`baseQty` 保持 `10`，`maxConsecutiveSameSide=5` 不动；仿真保证金由用户线下补足。
> 5. SSH 密码由用户本人线下 `passwd` 修改（密钥免密已实测可用）；`:8080` 保持现状；A-6 远端清理绝不碰 `WtRunnerFutu/bak_*` 回滚备份。
> 进度跟踪（2026-12-29 更新）：A-1（3 个本地 commit `cb60e3bf`/`f92f0ad4`/`1001548c`，未 push）✅ → A-3 模板 `15/1/20` 与 `CONFIG.md` 已改并验证、本地 commit `0b3b3357`（未 push）✅ → A-4 补丁脚本本地 dry-run/apply/幂等演练通过、A-5 配套 6 文件集（含 `futu_ui_client.py` 与仓库版 `start_ui.sh`）pytest 16/16 与字段同步通过、A-6 清理脚本就绪（脚本在 `/root/go_live_prep/`，未碰线上）✅ → **B-1/B-3/B-4/B-7 代码已实施、B-8 只读核查完成（8 项均非零风险小项，不改代码），正在 ext4 全量构建/测试/旧逻辑反向验证/多区间回测** → B 组全绿后本地 commit（不 push）并在安全非交易窗口一次性执行线上切换。

---

## 1. 工作纪律与硬红线（用户多次拍板，未经明确授权不得突破）

### 1.1 先规划后执行与修改范围
- **先查原因 → 设计方案 → 写计划 → 用户确认后再改代码**；禁止在调查过程中直接改代码、禁止「改一下试试」式试错修复。
- 修改计划写入本文件临时计划小节或 `docs/design/` 方案文档，用户明确确认后方可实施；完成后将计划小节收敛为结果摘要并同步 §3 遗留清单状态。
- **默认源码修改仅限 `src/WtFutuCore/` 目录**；修改 `src/TestUnits/`、`scripts/` 或框架层（`WtUftCore`、`WtBtCore`、`WtCore`、`Includes`、`Share`、`WTSTools` 等）、网关（`TraderEsunny`、`TraderCTP`、`ParserEsunny` 等）**必须由用户当次明确授权**（历史某次任务获得的越界授权不代表后续自动放开）。
- **公共接口虚表槽序不改**：`IUftStraCtx.h`、`ITraderApi.h`、`ITraderSpi.h` 等接口虚函数不得增删或改序。改动非虚类的私有成员/布局后，必须全量重编相关 `.so` 与全部测试二进制，不得新旧混跑。
- **配置权威来源**：仓内静态配置权威来源全路径为 **`src/WtFutuCore/config/`**（`config.yaml`、`coordinator.yaml`、`spread_arbitrage.yaml`）。运行目录（如线上 `dist/WtRunnerFutu/config.yaml` 或回测隔离副本目录）的调参允许，但**仓内模板与线上活体配置当前存在差异**（见 §3 A-3），二者不得默认同源；同步方向与定稿值须由用户拍板后显式同步。

### 1.2 柜台、回报与风控逃生红线
- **策略层绝不解析柜台错误码/错误文本**（如平今/平昨不足、资金不足分类与重试降级是框架层职责）。策略只消费 `on_entrust(false)` 事件本身、`bool` 成败与 `localid`、以及框架枚举 `WTSCancelRejectType`（撤单被拒）。
- **绝不伪造 `on_entrust(true)` 或伪造 `on_order`/`on_trade` 回报**；回测/策略均不得绕过真实回报链制造假状态。
- **`pre_settle` 绝不顶替 `pre_close`**；日亏锚缺失时宁可抑制失真数值日亏强平并告警，也不拿结算价冒充昨收。
- **强平 / `closeout` / taker 紧急减仓 / 纯平仓逃生通道永不被 MM 门禁卡死**（`evaluateQuoteGate`、`qphase` 停报、`pendingCancel`、STP 普通冲突不得拦住纯平仓逃生；紧急源冲突由 `_mm_cancel_hook` 先撤冲突侧 MM 后发出纯平仓）。
- **不拆 `_cb_mtx`**；后台自建线程（如 closeout timer）对 `_cb_mtx` 只能 `try_lock` 获取，**锁内禁止 join 线程**。下单/撤单 API 统一经 `orderApiCall`（`orderApiMutex`）包裹，锁序单向：**结构锁 → `orderApiMutex`**，`orderApiMutex` 内不得再取任何结构锁。
- **不拆持仓归属红线**：`is_my_order`/`on_position` 归属过滤与本地 `position.membin` 子策略独立持仓账本裁定不动；不加「柜台净仓 == 本地 membin 净仓」硬闸、不做 `POSITION-DRIFT` 匹配告警硬闸（持仓匹配 P0 四项用户裁定暂缓）。
- **线上 `maxConsecutiveSameSide = 5` 数值不动**；`SideFillBreaker` 触发后**双边全撤全停**语义维持现状（用户已拍板，不得改为只停单侧）。

### 1.3 Git、线上与测试环境边界
- **未获用户当次明确指令，不执行 `git add` / `commit` / `push`**，不改 git index（文件移动用普通文件系统移动，由用户日后自行暂存并让 git 识别 rename）。
- **不部署线上、不重启线上 Runner、不改线上配置/yaml/进程/crontab、不删线上文件**。线上任何单文件或整包修改均须用户单独批准窗口与方案。
- **构建只在 Linux 原生 ext4**（如 `/root/...`）全新目录执行：`/mnt/d`（9p/drvfs）时间戳不可靠，严禁在 `/mnt/d` 增量 make 混布局 `.o`。源码头文件布局变更后必须全量重编 `.so` 与全部测试二进制再跑回归。
- **回测必须与验证代码同源自洽**：`WtBtRunner` 可执行文件、`libWtUftCore.so`、`libWtFutuCore.so` 与存储库必须来自同一构建产物目录，严禁新旧库混跑（框架私有类布局曾因 F1–F5 改变，混跑会 ABI 错位）。
- **禁止自动清场红线**：`wt_restart.sh` 等值守/重启脚本**不得添加自动平仓或持仓匹配硬闸**；Runner 运行期间绝不自动执行清场工具（`scripts/deployment/esunny_cleanup/` 或远程 `/tmp/es_clean/` 下的 `esunny_cleanup`）。任何手工清场均须用户当次明确批准，并先确认通道状态与账户持仓，绝不在重启过程中顺带执行。


### 1.4 delta 与 position 语义边界（2026-08-19 用户明确拍板的顶层架构原则）
- **策略逻辑 = delta 口径**：报价计算策略环节（skew、库存调节、穿越授权、retreat 等策略软逻辑）使用 delta：`contract delta = position × hedge_ratio`、portfolio delta；策略归一化分母**只用 delta 软限**（`contract_max_delta` / `portfolio_max_delta`）。
- **风控逻辑 = position 口径**：`maxPosition` 等持仓硬限制只用于风险闸门（触发 `halt_quoting` / `pending_drain` / `side_pause` / taker reduce 等风控动作）。
- **禁止混用**：风控硬顶（`maxPosition`）不得作为策略报价参数的归一化分母或触发阈值；策略软限不得直接触发风控硬停止。同一概念（如 portfolio delta）全链路必须单一定义（原始/净口径只选一种）。
- **当前代码口径备注（不改变上述原则，防误接消费方）**：v2.0 起三模式主手数统一满 `base_qty`，已不再按 `util` 衰减手数；GLFT 主 skew 实际读取的是已实现口径 `contract_position_util`（带符号 `position*hedge_ratio` / `contract_max_delta`），而非 projected `contract_delta_util`（口径分离由 `test_skew_dimensionality.cpp` 锁定）。因此下文的 projected `contract_delta_util`/`force_*_obligation`/`block_add_*` 输出链当前属零读取或极窄消费（见 §3 B-2），将来若重新接线须先评审是否符合本原则。

---

## 2. 当前架构与代码现状（v2.2，2026-12-29 对照代码核实）

### 2.1 目录结构与文件归属速查（模块根目录 0 平铺源码）
C++ 源码共 **134 个文件**（82 个头文件含 `LockFreeQueue.hpp` + 52 个 `.cpp`），按业务分入下表目录。**所有文件名本身未改**，旧文档中的 `src/WtFutuCore/<文件名>` 可按本表文件名定位新目录；完整 134 行旧→新路径对照表亦见原文备份文末。

| 目录（相对 `src/WtFutuCore/`） | 文件数 | 职责与包含文件（便于旧文件名速查） |
|---|---|---|
| `core/` | 17 | 策略入口与主流程编排：`UftFutuMmStrategy`、`StrategyCoordinator`、`FutuRuntimeOps`、`FutuModuleAssembler`、`FutuComponentFactory`、`ApplicationDeps`、`FutuEnginePort`、`FutuPortfolio`、`TradingState`（前 8 对 `.h/.cpp` + `TradingState.h`） |
| `config/` | 13 C++（+4 yaml） | 配置与热参：`FutuConfig`、`FutuConfigLoader`、`FutuConfigMap`、`FutuConfigAudit`、`FutuHotParamManager`、`FutuHotParamLive`（6 对）+ `FutuConfigValidator.h`。原 `config.yaml`、`coordinator.yaml`、`spread_arbitrage.yaml`、`config_demo_prod.yaml` 原地不动 |
| `quoting/` | 13 | 报价内核：`FutuQuoter.h/.cpp` + 同成员拆分 `FutuQuoterB1.cpp`、`FutuQuoterB2.cpp`、`FutuQuoterNativeA.cpp`、`FutuQuoterScout.cpp` + `QuoteMode.h`、`SpreadOptimizer.h/.cpp`、`QuotePolicyChain.h`、`QuoteGate.h`、`BilateralQuoteStats.h`、`PreTradeDecision.h` |
| `signals/` | 14 | 信号与盘口：`SignalAggregator.h`、`ISignalSource.h`、`ICWeightTracker.h`、`MarketDataContext.h/.cpp`、`OFISignalSource.h`、`BookImbalanceSignalSource.h`、`TradeFlowSignalSource.h`、`MomentumSignalSource.h`、`LeadLagSignalSource.h`、`VolatilitySignalSource.h/.cpp`、`TickTransactionInferer.h/.cpp` |
| `toxicity/` | 9 | 毒性检测：`ToxicFlowDetector.h/.cpp`、`PredictiveToxicity.h/.cpp`、`RealizedToxicity.h/.cpp`、`SelfTradeCalibrator.h/.cpp`、`AlphaTypes.h`（活跃输入 DTO，非废弃文件） |
| `arb/` | 17 | 套利核心：`ArbExecutionBridge.h/.cpp`、`AsyncArbitrageExecutor.h/.cpp`、`CrossLegContext.h`、`SpreadArbitrageManager.h/.cpp` + `SpreadArbitrageManagerInit.cpp`（同类拆分，勿分开目录）、`SpreadArbitrageTypes.h`、`SpreadCalculator.h/.cpp`、`SpreadRiskManager.h/.cpp`、`CorrelationManager.h/.cpp`、`MarketMakingEnhancer.h/.cpp` |
| `arb/strategies/` | 11 | 套利策略：`ISpreadStrategy.h` + `MeanReversionStrategy`、`PairsTradingStrategy`、`StatisticalArbStrategy`、`ThetaGridStrategy`、`TrendFollowingStrategy`（各 `.h/.cpp`） |
| `order/` | 10 | 订单执行：`UnifiedOrderTracker.h/.cpp`、`OrderRouter.h/.cpp`、`SelfTradePrevention.h/.cpp`、`OrderTypes.h`、`IOrderSink.h`、`OrderIdUtils.h`、`OrderApiGuard.h` |
| `risk/` | 9 | 风控：`FutuRiskMonitor.h/.cpp`、`RiskCoordinator.h/.cpp`、`RiskLiquidator.h`、`RiskLimitsConfig.h`、`RiskResumeHelper.h`、`SideFillBreaker.h`、`ZombieLatchPolicy.h` |
| `closeout/` | 6 | 收盘减仓与时段：`CloseoutOrchestrator.h/.cpp`、`CloseoutExecutor.h/.cpp`、`SessionPhaseManager.h/.cpp` |
| `monitor/` | 9 | 观测与桥：`PerformanceMonitor.h/.cpp`、`PerformanceAnalyzer.h/.cpp`、`MonitorBridge.h/.cpp`、`FutuUiBridge.h/.cpp`、`TscClock.h` |
| `infra/` | 6 | 基础工具：`SpinLockGuard.h`、`LockFreeQueue.hpp`、`FutuTime.h`、`HotLogGate.h`、`TdSpiOffload.h`（定义 SPSC 日志队列类型，非 `TdSpiOffload` 类）、`EventDispatcher.h`（C10 预留骨架） |

- **非 C++ 目录**：`ui/futu-ui/`（Python middleware / 前端 web / presets 说明；**目录层级固定不可动**：`test_hotparam_api.py` 用 `__file__` 向上 5 级 `..` 定位 `scripts/deployment/hotparam_cli.py`）；`docs/`（`design/`、`review/`、`archive/`）。
- **include 规则（方案 II）**：`WtFutuCore` 内部互引写**模块根相对路径** `"<子目录>/<Name>.h"`（如 `"quoting/FutuQuoter.h"`）；外部相对 include 写相对本文件新位置的路径（如 `"../../Includes/IUftStraCtx.h"`）。`TestUnits` 写 `"../WtFutuCore/<子目录>/<Name>.h"`。
- **CMake**：`WtFutuCore/CMakeLists.txt` 用显式业务子目录 GLOB（不用 `GLOB_RECURSE` 防吸入杂目录），include 目录靠原有模块根 `${CMAKE_CURRENT_SOURCE_DIR}` 解析；`TestUnits/CMakeLists.txt` 的 `INCS` 已含 `../WtFutuCore` 无需改。`libWtFutuCore.so` 输出路径固定为 `bin/WtUftRunner/futu/libWtFutuCore.so`。

### 2.2 三报价内核与 Scout 插件（v2.1 契约）
- **三主模式互斥（`quoting.quoteMode`，缺省 `B1`，只接受 `A`/`B1`/`B2` 大小写精确值，无 legacy/多层混排）**：
  - **A（原生 quote 义务）**：走 `stra_quote` 整对原子报入与 `stra_cancel_quote` 整对撤；状态机 `IDLE → WORKING → CANCEL_PENDING`（CANCEL_PENDING 未确认双腿终态前绝不叠新对、按 `quote_cancel_retry_ms` 节流重试撤；`WORKING` 任一腿单独终态立即撤整对；新发对受 `quote_min_interval_ms` 限速与失败指数退避）。腿 ID 不进普通 MM tracker，用 `_nq_tracked_lids` 做 `onOrder` 状态机识别；手数统一满手数且双腿等量，含 `W_max` 成对宽度考核与 `band.valid` 检查。
  - **B1（普通单做市义务，默认）**：单层主槽 `_ob_bid_level`/`_ob_ask_level`；手数满 `base_qty` 且不低于 `min_valid_qty` 整数手（无 util 手数衰减）。内钳 teenie `pt_eff`（为装下 `W_max` 可在 `[pt_base, pt_cap]` 上调，不放宽 retreat）+ 非对称保有护栏 + 成对正价差 `<= W_max`。**宽度风控（`band.valid=false`）**：暂停双边新发；场上仍有同时满足宽度与 retreat 硬检验的完整合规存量对则保留（选 A），否则撤残余非 pending 违规单并计 `riskp`。
  - **B2（普通单自由做市可挂单边）**：手数 `q_ob`、retreat 公式、单腿非对称保有判据与 B1 **共用同源 helper**（`mainQtyObUnlocked`/`mainGuardTicksUnlocked`/`fillMainBandInputUnlocked`/`mainSingleLegKeepOkUnlocked`），唯一区别是**单腿独立准入与保有、不设 `W_max` 成对联考**（teenie 执行名义 `pt_base` 不放宽），某腿区间装不出只停该腿；`allow=false`/`pending_drain` 仍走保守风控甲撤被禁侧并计 `riskp`。
  - **路径与配置锁**：`useBilateralQuote: true` 在 loader 直接 fail-closed 拒绝（引导改 `quoteMode: "A"`）；`obligationLevel` 仅 `read` 记账忽略；`numLevels`/`levelQtyMultiplier`/`levelStep`/`stickyThreshold`/`improveRetreatRatio` 仅为 24 槽热参镜像保留读取（`QuoterConfig` 中对应 5 个字段已删，主报价零消费）。
- **Scout 可选插件（A/B1/B2 均可开启，默认全 `false`）**：
  - 固定 `scoutQty`（整数 `[1, baseQty]`），子参数三模式统一校验（`scoutOffsetTicks>=0`、`scoutMoveCancelTicks>0`、`0<scoutCancelBudgetRatio<=1`），子参数无条件 `read` 记账（`scoutEnabled:false` 配子键也不产生 `unknown`）。
  - 独立槽位（tracker `level_index=200`），包络严格低于自家主卖价与对手卖一/高于自家主买价与对手买一，并经 `tracker->checkSelfTrade` 显式检查；盘口逆向移动超阈值或掉出包络**立即快撤（不受预算/间隔节流）**；预算 `scoutCancelBudgetRatio` 只节流新发 scout。
  - **scout 成交**：立即快撤全部剩余 scout 并**强制连带整对撤主做市剩余**（A 走 `sendNativeCancelUnlocked`/`stra_cancel_quote`），**不写主 retreat 锚**，不在回报线程重挂。旧键 `scoutCancelOnFill`/`scoutEscalateMain` 已删除代码读取。

### 2.3 统一 Retreat 硬业务检验（三模式同源）
- 状态存于 `FutuQuoter` 普通成员（`_ret_buy_px/_ret_buy_until_ms`、`_ret_sell_px/_ret_sell_until_ms`），受 Quoter 锁保护。
- 主腿买成交写**买价硬上限** `price - ceil(ret_ticks)*tick`，主腿卖成交写**卖价硬下限** `price + ceil(ret_ticks)*tick`；冷却 `retreatCooldownMs` 到期自动清空（超 T 不再检验，`retreatCooldownMs=0` 禁用）。
- 内钳 `computeObligationBand` / 单腿 `solveSingleLegBounds` 与保有 `keep_ok` 硬不等式**统一取交集**，`pt_eff` 增大绝不放宽 retreat 边界；内钳选点为中心保持精确 O(1) 投影。
- 参数注入：装配层直接从 `coordinator.yaml` 的 `modules.selfTradeCalibrator.retreatTicks/retreatCooldownMs` 读取（默认 2.0 / 3000）调 `setMainRetreatParams` 注入各 Quoter；`SelfTradeCalibrator` 类本身只做毒性校准，不再持有 retreat 配置字段。

### 2.4 成交路由、报价入口与唯一门禁（v2.1）
- **成交回报路由（防实盘乱序漏接）**：实盘 `on_order` 与 `on_trade` 无顺序保证。`FutuQuoter` 维护容量 **4096 环形 FIFO** 近期发单元数据表 `_recent_order_info`（发单时登记 `{kind, is_bid}`，A 腿用 `KIND_A_QUOTE` 记精确方向），终态 `onOrder` 清活动槽/tracker 但**不删本表**，按 FIFO 自然覆盖，支持同一订单多笔部分成交多次触发。
- **唯一 `onTrade` 入口**：`FutuQuoter::onTrade` 返回 `bool`，内部一次 `_lock`、一次 `orderApiMutex`、一次查表分流：非本 Quoter 近期单返回 `false`；scout 分支做快撤+连带撤主；主腿分支写本方向主 retreat 锚 + 整对撤主剩余。`processTradeFill` 遍历 quoter 调 `onTrade` 遇 `true` 即止，**不再用终态即删的 `isMyOrder` 预拦截**（`isMyOrder` 只用于活动槽的 `onOrder`/`onEntrust`/重扫/STALE 管理）。成交回报线程**绝不发新报价单**。
- **报价重算唯一入口**：行情线程下一 tick `processQuoting` → 私有 `runFreshQuoteCore`（`requoteAfterFill` 及其配置/`_last_requote_ms`/`_pause_quoting_codes` 已整体退役删除；撤成回报只做清理，下一 tick 补挂）。
- **唯一 MM 报价门禁**：`StrategyCoordinator::evaluateQuoteGate`（纯无状态 `quoting/QuoteGate.h`，纯只读 O(1)，无日志/计数/时钟副作用；不含 closeout/section break/rate limit；`SpreadOptimizer pause_quoting` 由 `runFreshQuoteCore` 内消费撤单停报，不进 `evaluateQuoteGate` 以免入口早退自锁）。方向软禁 `long_blocked`/`short_blocked` 单源在 `TradingState` 原子位，只影响对应侧 `allow`，不整轮停报；`HaltGate`/`HaltReasons`/`halt_shadow` 已删除。

### 2.5 时钟、配置审计与其他子系统真实现状
- **三时钟域分离**：replay（业务行情回放时间）、wall（墙钟 epoch ms）、steady（单调时钟 ms）各司其职。**回测回放时钟注入**：装配层在 `_is_backtest` 时向 Quoter、Coordinator（维护/报价节流）、`RiskCoordinator`（强平节流）、Closeout、`SelfTradeCalibrator`/错误衰减等统一注入纯回放时钟源（实盘 `_is_backtest=false` 保持原 wall/steady；单测显式 `set*ClockForTest` 钩子恒最高优先）。回测 `backlog` 恒 0 不随真实 CPU 快慢跳级。
- **回测撮合确定性**：框架 `HftMocker`/`UftMocker` 已去 `srand(time(NULL))`，固定种子（默认 42，`WT_BT_SEED` 可指定）下标准单进程单次回测原生可复现（不需要 `LD_PRELOAD` 时钟 shim，但仍建议固定 `WT_BT_SEED`）。`UftMocker` 撮合顺序为**先 `on_trade` 后 `on_order`**，不能覆盖实盘乱序，乱序正确性靠 `OutOfOrderFillRoute` 等 mock 单测保障。
- **配置审计 `[CONFIG-AUDIT]`**：启动报告 `present/read/unknown/read_missing`；`unknown` **只 WARN 不阻断加载**。白名单按精确路径或 `前缀.` 跨源全局匹配（注意必须写全路径，如 `quoting.qtyDecay`）；`noteRead` 记录相对于 `beginSource` 根节点的路径。未登记 `beginSource` 的临时 variant 不污染审计。
- **v2.1 已废止代码读取但加白名单兼容旧 yaml 的键**（旧 yaml 残留 `unknown=0`，**绝不假生效**）：
  - `quoting.qtyDecayFactor`：**历史 F1 手数衰减参数（线上历史曾配 `0.7`）自 v2.0 手数统一拍板后已不再生效**；v2.1 连 loader 读取一并删除，白名单兼容仅保证不报错。要改主手数只能改 `baseQty` 或热参 `base_qty`。
  - `quoting.obligTargetSpreadTicks`（连同超范围拒绝加载死校验一并删除）、`quoting.scoutCancelOnFill`、`quoting.scoutEscalateMain`。
  - coordinator 根级 `requoteAfterFillMinIntervalMs`（随 `requoteAfterFill` 退役；`coordinator:` 节点为 `beginSource` 根，路径为裸键名）。
- **毒性默认安全态**：`vpinShadowOnly` 代码默认 **`true`**（`toxicity/ToxicFlowDetector.h:72`），只计算 VPIN/毒性分与观测统计，`is_toxic` 强制 false，**不触发 TOXICITY 硬停**。仓内 `coordinator.yaml` 未显式写该键（靠默认值），修改配置时严禁误置 `false`（内核缺陷未修，见 §3 C-1）。
- **其余活跃子系统定位**（防止误判为死代码）：
  - `CorrelationManager` 由 `UftFutuMmStrategy` 持有并每 tick `onTick`，算对冲比/相关性写 `FutuPortfolio` 相关库存；`StrategyCoordinator` 曾有的同名指针成员因零读取已在 v2.2 删除。
  - `MarketMakingEnhancer` 是 `SpreadArbitrageManager` 成员 `_mm_enhancer`，经 `QuotePolicyChain` 调用 `getQuotingAdjustmentForLeg` 运行（当前为**观测模式**：算 adjustment 记日志，不注入 skew）。
  - `TdSpiOffload.h` 定义的 `_tdspi_log_queue` 活跃：成交路径 push debug 日志，`on_tick` 前 `drainTdSpiLogs` 消费，减少成交热路径 fmt+写文件开销。
  - `SideFillBreaker` 已改为**手数口径**（`adds_inventory=false` 减仓方向只打断不累计，`max_window_qty` 优先于同侧阈值，皆 0 禁用），触发后在 Quoter 入口仍 `cancelAll` 双停（双停是拍板保留红线）。
  - `arb/` 下 5 个策略（`mean_reversion`、`trend_following`、`pairs_trading`、`statistical_arb`、`theta_grid`）均注册于 `SpreadStrategyRegistry` 且有单测，属可配置休眠策略而非死代码；`EventDispatcher` 仅在 `processTick` 入口 dispatch `TickReceived` 且生产 0 订阅者，属保留骨架。

---

## 3. 当前遗留任务清单（2026-12-29 对照代码与线上记录逐项核实）

> 本节为**唯一权威遗留任务清单**（替代旧 `docs/TODO.md` 与旧 `AGENTS.md` 各段过时的「待执行/未做」记录）。每条均标明状态性质与卡点；标注「待立项前复核」的细项在正式开工前仍须按 §1.1 逐行确认。

### A. 部署、Git 与线上安全类（最优先，多需用户拍板或线下操作）

| 编号 | 遗留事项与当前证据 | 状态与卡点 / 建议下一步 |
|---|---|---|
| **A-1** | **大量本地改动未 commit（含框架 `WtUftCore` 未提交改动）**：当前 `HEAD=8fdb528c`（12-26 23:36，已包含 V3 QuoteGate 提交）。工作树未 commit：`src/WtUftCore/TraderAdapter.cpp`、`TraderAdapter.h`（**`TraderAdapter` 类布局已变**）、`UftStraContext.cpp` 的 **UFT 双 localid 报价配对**支持（合计 224 行插入/51 行删除）；以及 12-27 三报价内核+Scout、强平逃生链第三批、v2.0、v2.1、v2.2 全部改动与 `scripts/check_config_schema.py` 路径适配 | **未 commit / 未 push**。风险：任何 `git checkout`/`git archive HEAD` 都会丢失双 localid 配对和三模式内核。建议用户拍板按主题分 2–4 个 commit 提交（先提交 UFT 配对+策略框架适配，再提交报价 v2.0/v2.1 与 v2.2 目录迁移），是否 push 由用户定 |
| **A-2** | **线上 Runner 仍跑 12-25 旧版 5 件套，且不能单独换 `libWtFutuCore.so` 上线**：线上最后一次受控整包切换是 **2026-12-25 23:06**（提交 `280cac95` 构建的 5 件套，`WtUftRunner`+`libWtUftCore.so`+`uft/libWtFutuCore.so`+`libTraderEsunny.so`+`libParserEsunny.so`，当时验收 PID `3165531`、`unknown=0 read_missing=0`）。线上不含 V3 QuoteGate（`8fdb528c` 已 commit 未部署）及 A-1 全部未 commit 改动 | **未上线**。本地改了 `TraderAdapter` 布局且模式 A 依赖新 `libWtUftCore` 双 localid 配对 → 上线必须用 `scripts/deployment/build_futu_release.sh` 从已确认源码在 ext4 全量构建 **5 件套整包**，备份旧件后原子同批替换，在非交易时段用官方 `wt_restart.sh` 只执行一次重启。**严禁只换 `libWtFutuCore.so`** |
| **A-3** | **上线前报价参数与套利开关未拍板（当前权威模板直接上线风险高）**：① 仓内 `config/config.yaml` 仍是 `baseSpread: 2.0, protectTicks: 1.0, obligationMaxSpreadTicks: 10, baseQty: 10`，回测窄宽/原参数对照组周亏（`bs15,pt1,W10` 组 **-22.91 万**、`baseSpread=2.5` 的 `orig_bs2p5_w10` 组 **-97.92 万**；模板原值 `baseSpread=2.0` 未单独跑矩阵）；回测相对优选 B1 为 `baseSpread=15, protectTicks=1, obligationMaxSpreadTicks=20, retreat 3跳/5s`（第 1 周 +20.83 万，**周外 3 天仍 -3.05 万**），优选值**未写入模板**。② 仓内 `coordinator.yaml` `useSpreadArbitrage: true`、`spread_arbitrage.yaml` `enabled: true` **默认开着价差套利**，而 B-1 的 Arb 队列 P0 门禁缺口未修 | **待用户拍板参数与开关**。上线前必须定稿：报价写哪套参数；套利是先修 B-1 P0 还是临时关 `useSpreadArbitrage`/`spread_arbitrage.enabled`；`quoteMode` 建议显式写 `B1`（线上 `useBilateralQuote` 必须 `false`，配 `true` 新 loader 拒启动）。另注意：若线上残留 `qtyDecayFactor: 0.7` 已被废止不生效，手数以 `baseQty` 为准 |
| **A-4** | **线上 `baseQty` 与保证金/`maxPosition` 匹配及静态软限关系（报告二-4）**：12-26 审计线上 `baseQty` 为 10、`maxPosition` 为 24，仿真保证金不足触发 `ErrCode 20018` 拒单微循环；静态参数关系 `portfolio_max_delta(30) > contract maxPosition(24)` 未确认（`crossCheckIssues` 会持续告警） | **待用户拍板数值与账户处理**：补足仿真账户保证金，或评估下调 `baseQty`（如 2–4，改变建仓速度需评估）与 `maxDelta`/`maxPosition` 关系。数值未定前不改配置 |
| **A-5** | **线上 FutuConsole UI 前后端与仓库分叉**：12-26 四轮 UI 升级虽已上线，但线上 `web/` 三件套是**在旧版 `main.py` 兼容基线上打的补丁版**，线上 `middleware/main.py` 也是旧版未重启；仓库版 `main.py` 与 `web/` 含 `ref_version` CAS（`ref_version` 在仓库 `main.py` 出现 16 次）等更完整保护。线上静态文件与仓库不同源 | **未对齐上线**。若要让线上用上仓库完整版（含 `ref_version` CAS 防并发覆盖），需同步线上 `middleware/main.py` 与 `web/` 三件套并**重启一次 UI 中间件**（Runner 可不动，但须批准窗口） |
| **A-6** | **线下安全与运维杂项**：① git 历史曾推送明文 SSH 密码（当前 `deploy-futu.sh` 文件内已清理、强制显式 `SSHPASS` 环境变量）；② FutuConsole `:8080` 为明文 HTTP（`main.py` 无 SSL），仅回环/公网监听安全依赖外部控制，主动告警推送（企业微信/邮件 webhook）未对接（现有文件日志与 `logs/watchdog_alerts.jsonl`）；③ 远端首轮遗留 staging 目录与 `remote_cutover_f1f5.sh` SIGPIPE 打印小尾巴（备份回滚目录保留） | **需用户线下操作/低优运维**：① 用户尽快轮换线上 SSH 密码并改密钥认证（git 历史无法靠改文件消除）；② 公网访问收敛安全组 IP、走 SSH 隧道/WireGuard 或加 HTTPS 反代；③ 远端目录整理安排在非交易窗口 |

### B. 策略层已确认未修的代码缺陷（当前代码行级实证）

| 编号 | 遗留缺陷与当前代码证据 | 影响与修复方向（须先写方案确认） |
|---|---|---|
| **B-1** | **【P0】异步套利队列缺少风控相位/时段/年龄硬门禁**（12-26 审计阶段 1-1 未实施；复核补全精确行号链）：① `core/UftFutuMmStrategy.cpp:1444–1447` 调 `_arb_bridge.onTick` 外层只判 `!_startup_aborted`、`_spread_arb_manager`、`use_spread_arbitrage`、`_trading_state.phase != MmPhase::CLOSEOUT` 与 `!isSectionBreakActive()` —— 只判 `MmPhase` 的 `CLOSEOUT`，**未判 `qphase`（`RISK_HALTED` 等风控相位）**；② `arb/ArbExecutionBridge.cpp:33–44` 内层只判 `use_spread_arbitrage` 与 `isCloseoutFlattening()`；③ `arb/AsyncArbitrageExecutor.cpp:131–161` `processPendingOrders` 直接 pop 执行，`:115` 起回调只查同价挂单去重与平仓过冲，未读 `order.timestamp` 查请求年龄；④ 下游 `order/OrderRouter.cpp:87–90,143–146` `submitBuy/Sell` 只查参数、`checkRateLimit`、`checkSelfTradeForSource`，不查相位/交易时段 | 风控 HALT 或非交易时段时，已在异步队列里的套利单仍可能发出。与 A-3 联动：**未修好前若上线，建议先拍板关闭套利开关**。修复方向：关闭/停牌清队 + `processPendingOrders` 与回调 `enabled`/相位/时段/年龄硬门（不能阻塞 closeout/强平对冲链） |
| **B-2**（复核降为 P3） | **【P3 低优先·死输出/口径残留，非报价 bug】`projected_long` 截负公式未改，但下游报价消费已基本断链**：`risk/FutuRiskMonitor.cpp:1562` 仍为 `projected_long = (delta > 0 ? delta : 0) + pending_buy * hr`（`projected_short` 对称），但当前 `force_ask/bid_obligation` 与 `block_add_long/short` 在 `quoting/` 均 **0 读取**；`p_ctx.contract_delta_util` 在 `SpreadOptimizer.cpp` 中也不被代码读取（skew 用 `contract_position_util`，`test_skew_dimensionality.cpp:155` 明确「projected 有效但非消费口径」） | **当前活消费仅 2 处且不改变手数/不撤单**：① `util >= 1.0` 软告警日志与计数（`FutuRiskMonitor.cpp:1574,1588`，可能打出软 WARN，无交易副作用）；② B1 非侧坏仅组合超宽时 `long_delta_util >= short_delta_util` 选优先调整侧比较（`FutuQuoterB1.cpp:89`）。**不建议为改公式单独做业务重构**；可在后续顺手清理中评估收敛 `force_*_obligation`/`block_add_*` 等只写不读字段（须先核查现有测试），不排入优先安全修复包 |
| **B-3** | **【P1】GLFT `maxSpreadMult` 与 runaway 停报线重叠导致自停报**：`quoting/SpreadOptimizer.cpp:255` `pause_quoting` 含 `spread_mult >= max_spread_mult * pause_spread_mult_ratio`；`pauseSpreadMultRatio` 默认 `0.9`（`coordinator.yaml:165` 亦 `0.9`），而 `spread_mult` 本身 clamp 在 `[min_spread_mult, max_spread_mult]`（`:307–308`） | 报价宽度被放大到上限的 0.9 倍（默认 2.7 倍）时就自触发 `pause_quoting` 撤光停报，在 `[2.7, 3.0]` 区间形成自震/撤单离场（12-26 审计「确认缺陷」未修）。需将 runaway 检测放到加宽前 raw 值或解耦 `pause` 阈值与上限 |
| **B-4** | **【P1】锁板/单边盘口 `preCheck` 早退残留存量单**：`core/StrategyCoordinator.cpp:1107–1119` `tc.bid_px<=0 或 tc.ask_px<=0` 分支只节流打日志并跳过报价循环，注释自承「存量单残留」；`_price_stale` 心跳在断流 timer 路径的主动停报兜底（阶段 2-5）未完整落地 | 开盘/跳空锁板无前置触板 tick 时，旧挂单挂在板价队列上不被撤。需在该早退分支先撤存量/侧并继续锚与盯市，补 timer 断流判 stale 门 |
| **B-5** | **【P2 低量级残余】今/昨仓本地估算桶未建，`RiskLiquidator` 偶发平昨无仓拒单（优选组已为 0）**：第三批（12-27）已修 `CloseoutExecutor` 游标异步拒单翻转与 STP 逃生，但本地今/昨持仓估算桶（原建议 `CloseBucketPlanner`）与装配 `coverMode` 缓存未建（全代码无 `CloseBucketPlanner`）。**最新 v2.1 实测（`/root/bt_v21` 各组 `run.out` 统计 `no enough available old position`）**：优选 B1（`bs15,pt1,W20`）各区间 `no_old_pos_err` **全为 0**，22 组里非零仅 4 组特定错配/原参数区间 —— `B1_orig_bs2p5_w10_w5`=**43**、同 tag `xw3`=**27**、`A_bs15_pt10_w10_w5`=**35**、`B1_bs15_pt10_w10_xw3`=**16**（均取自当前 v2.1 回测二进制实测，非 12-27 旧基线旧数字） | 本地无法精确区分今仓/昨仓可平量，多策略共享账户与柜台今昨校验错位时仍有无昨仓拒单损耗。需先写今昨估算桶方案并拍板（不读柜台错误码，只靠本地成交开平记账与拒单 `bool` 翻转） |
| **B-6** | **【P2】策略四账本同步回调延迟队列（D-01 策略侧方案）未实施**：框架 `UftStraContext` 在 `registerOrder` 时即回放 `_pending_orphans`，早于策略侧 Quoter / `UnifiedOrderTracker` / `OrderRouter` / `FutuPortfolio` 在 `ctx->stra_*` 返回后的账本登记；策略侧回调深度 RAII 延迟队列代码中不存在（`callback_depth`/`_in_callback`/`defer_*` 等 grep 0 匹配） | 柜台同步回调先于策略内部账本登记到达时仍可能漏归属或错账（实盘异步回报下窗口小，但同步/仿真网关下存在）。需设计策略最外层入口延迟入队+出口排空机制，配同步重入 mock 单测 |
| **B-7** | **【P2】zombie 撤单与温和重探仍用 `stra_cancel_all` 扫本 ctx 全量登记单**：`core/StrategyCoordinator.cpp:1792,1834` 调 `ctx->stra_cancel_all(orig_code)`。注：引擎自 2026-10-18 起已只撤本 ctx `_order_codes`（**已不株连其他策略**，且按登记原串比对 localid 撤单），但同 ctx 内非 MM 来源单仍会被扫 | 波及面比旧版小但非零。若拍板收窄，改为按 tracker zombie MM `localid` 定向 `stra_cancel`；需与 closeout/arb 同 ctx 订单隔离验证 |
| **B-8** | **【P2·待立项前复核细项】12-26 路线图其余未见专项完成记录的条目**：taker 冷却按实际成交/在途驱动、`_forceFlatPass` 在途扣减含 grace 内 pending、受控人工恢复 IRREVERSIBLE 完整入口、信号 `valid` 全链真实传播与 Vol gap 清 `vol_tier`、非 anchor 随 anchor 跳价保护撤单、`CorrelationManager` 精简同品种跨期与 `_agg_dirty`/`smoothUpdateHedgeRatio` EMA、`BilateralQuoteStats` 全天/段内累加器分离、性能 C1 项（`bilateral_stats` 独立线程异步落盘 —— 当前 `appendBilateralLine` 仍在行情线程同步写文件、`FutuRiskMonitor` 3 个 `atomic_flag` 自旋锁开销） | **本次未逐行展开复核全部子项**，不保证其中个别小点已在其它批次顺带覆盖。立项时按 §1.1 逐条对照当前代码核实，剔除已修/误报项后再写方案 |

### C. 默认关闭模块开启前必修 / 显示与配置闭环小项

| 编号 | 遗留事项与当前证据 | 约束与卡点 |
|---|---|---|
| **C-1** | **毒性硬停开启前必修内核（当前 `vpinShadowOnly=true` 默认安全，仅 shadow 观测）**：① 单实例跨合约混桶 + 恢复时间跨合约共享：`FutuModuleAssembler` 每策略只建 1 个 `ToxicFlowDetector`，`_toxic_resume_time`/`_toxic_pause_active` 仍为协调器单标量（`core/StrategyCoordinator.cpp:1272–1297`）；② VPIN 桶未重构：`toxicity/PredictiveToxicity.cpp:72` 仍为单次 `if` 闭桶按比例结转（非 `while` 精确桶量切分），未做 BVC 连续方向与 ADV 自适应桶；③ `RealizedToxicity` 仅成交时推快照断链/自锁、`SelfTradeCalibrator` 母单未聚合与样本门槛跳变等内核项未重构；④ `coordinator.yaml` 未显式写 `vpinShadowOnly: true`（靠代码默认 true 保护） | **硬红线：上述 per-code 隔离、VPIN/Realized 重构与 1–2 周 shadow 标定未完成前，严禁将 `vpinShadowOnly` 改为 `false` 开启毒性硬停**。顺手小项（需拍板）：在 `coordinator.yaml` 显式写 `vpinShadowOnly: true` 并清理过时阈值注释，防运维误改 |
| **C-2** | **热参面板仍展示 4 个对主报价无效的热参槽**：`level_qty_multiplier`、`level_step`、`sticky_threshold`、`improve_retreat_ratio` 在 `QuoterConfig` 已删、Quoter 零消费，但仍留在 24 槽 `HP_*` 表与 UI 热参面板，可热写进 `FutuMmConfig` 镜像（`updateQuotingParams` 已不接收这 4 项） | **UI 未隐藏也未标废弃**（12-26 阶段 3-1 未做）。彻底退役需改 `HP_*` 槽表/`HP_COUNT`、快照解码兼容（旧 JSON 残留键跳过）与 UI 测试；若做，不得改变 `HP_COUNT` 导致存量槽位索引错位（建议末尾隐藏/标记废弃而非中间删槽，方案需专项评审） |
| **C-3** | **`closeout_failed_final` 快照字段前端已读、后端未输出**：`ui/futu-ui/web/app.js` 有 9 处读 `closeout_failed_final`（顶部红点与红色横幅判据 `snap.closeout_failed_final`），但 `monitor/FutuUiBridge.cpp` 快照 JSON **不输出该键**（`closeout_failed` 字符串计数为 0） | 当前仅靠 `CLOSEOUT_FAILED_FINAL` 文本事件匹配（`app.js` `hitFinalEvt`）兜底点亮；若事件滚动出窗口而快照无字段，持续失败红标可能弱化。小改：在 `FutuUiBridge` 快照 JSON 补 `closeout_failed_final`（从 `FutuRiskMonitor`/`Closeout` 终态状态读取）并加 `check_fields_sync.py`/UI 测试 |
| **C-4** | **无外部 `preClose` 回测（D1）的自算日亏口径未做**：当回测无 `replayer.preClose` 且行情 `preclose=0` 时，数值日亏 `DAILY_LOSS` 仍按安全设计抑制（有 `replayer.preClose` 的回测与外部映射日亏已正常触发） | **未获单独批准实现策略自算 `daily_pnl` 新口径**（属安全抑制默认）。只有希望无外部 `preClose` 数据也能做数值日亏强平时才立项；实盘 `preclose` 缺失时维持抑制不误强平 |

### D. 框架层待授权项与保留契约（策略层禁止越界修）

1. **待用户授权的框架修复项**：
   - **CTP 50/51 与账户级资源拒单分类/负反馈**（`TraderCTP`/`TraderAdapter`/`ActionPolicyMgr`）：平今/平昨可用缓存与柜台不一致（共享账户并发或缓存滞后）时，需要框架层拒单负反馈修正缓存并自动降级平今/平昨重报，以及账户级资金不足拒单的识别通道；策略层继续**禁解析错误码文本**。
   - **`WtCore`（CTA 侧）`ActionPolicyMgr::getActionRules` 缺组保护**：`WtCore/ActionPolicyMgr.cpp:108` 仍只有 `assert`（Release 失效）；**UFT 侧 `WtUftCore/ActionPolicyMgr.cpp:131` 已在 F2 修复**。
   - **框架小修候选**：`WTSObject::allocate` 对 `pool.construct()` OOM 返回 `nullptr` 未判空；`WTSLogger::initLogger` 对畸形 `logcfg.yaml` 缺结构 fail-safe 校验；测试退出期 LSan 全局缓存驻留治理。
   - **网关停机演练与 CTA 侧版本**：`TraderCTP`/`TraderCTPOpt`「在途查询未回包时停机 <3s」联网专项演练未做（F1–F5 R-03 建议）；线上 CTA `WtRunner`/`WtRunnerOption` 与未启用的 CTP 网关 `.so` 仍为旧版（各自自洽运行；若升级须各自整包同批替换）。
2. **用户已裁决「搁置不立项」（需新论据重提，不当未完成 bug 强推）**：
   - `TraderCTP` settlement-confirm 超时进程内自愈：曾裁「不立项、人工重启」（watchdog 只告警推页面，无人盯仍慢；如需 WatchDog 探针级进程内重查/自重启须重新拍板）。
   - 启动清扫交易所旧挂单 / 优雅停机撤净 / `POSITION-DRIFT` 账实匹配（P0 持仓匹配全家暂缓，属 §1.2 硬边界）。
   - 19.31 控制文件优雅退出：用户已裁「先不立项」（重启孤儿由认领播种治理兜住）。
3. **框架有意保留架构契约（防误改说明）**：
   - `WTSPoolObject` 的 `_pool`/`_mutex` 指向分配线程的 `thread_local` 池：分配线程须长于所有可能 `release` 的线程存活，且同一所有权引用只能 `release` 一次（`release` 本身非并发安全）。
   - `SignalHook` 致命 handler 已去锁/堆分配并解阻塞重投保证信号死亡产 core，但仍调 `backtrace`/`backtrace_symbols_fd` 未配 `sigaltstack`（彻底 async-signal-safe 手写帧扫描 + 替代栈未立项）。
   - `TraderAdapter::release()` 对自加载网关实例与 dlopen 句柄采用**每通道一次有界驻留不 delete/free_library**（规避第三方网关析构未 join 线程导致 `std::terminate` 或卸载后残余栈帧 UAF），属有意保守设计非泄漏 bug。
   - `onRspOrders` 快照生成 T0 到适配器替换 T1 之间存在固有时序重叠窗口，现有缓解为按 lid 封顶扣减、平仓冻结 exactly-once 与节流 `requestPosRefresh` 持仓再基线；100% 闭合需柜台查询协议支持序号回放。
   - 标准 Runner 停机链要求先 `adapter.release()` join 完网关回调线程再 `detachContextsOnly`/`removeSink` 销毁 ctx（`removeSink` 不保护运行期单独热拔正在回调的 ctx；策略热插拔需引用计数句柄方案）。
   - `HftMocker` TLS `mt19937` 在单进程单次标准回测下确定，但多线程并发撮合调度或同进程连续多次回测延续 RNG 状态不承诺逐比特一致（策略回测纪律为一次进程跑一次回测）。

### E. 业务灰度、仿真验证与策略表现类（非单点代码 bug）

| 编号 | 事项与现状 | 需要的动作/拍板 |
|---|---|---|
| **E-1** | **模式 A（原生 quote）仿真柜台实测未做**：模式 A 回测经 `UftMocker::stra_quote`（普通买卖单模拟，返回两个不同 localid）验证了状态机与撤补节奏，不代表实盘 Esunny 交易所原生 quote 撮合优先级与 `quoteInsert`/`quoteAction` 配对回报表现 | 上线 A 前**先在仿真柜台做专项实测**（且线上必须先有未上线的 `libWtUftCore` 双 localid 配对库）；未实测前线上建议保持 `B1` |
| **E-2** | **ThetaGrid / toxicity 灰度推进链未推进**（旧 `TODO.md` 11 月未勾项中仍成立部分）：① `ThetaGrid` 未 live 灰度、`arb_close` 出厂 `enabled: false`，19.29 arb 批 B/批 C 优化未启动；② 转真实做市账户前向券商/交易所书面确认 `ec2612` MM 费率豁免（**P3 硬卡**）；③ maker 入场变体决策（信号级回放 taker 入场净期望 ≈ -4/笔为负）；④ 离线 `scripts/analyze_toxicity_markout.py` 已存在且含 mid 序列 `bisect`，但 step-2 分布/markout/重叠率分析报告未见产出评审，无法做 step-3 阈值数据化；⑤ shadow CSV 日期列/按日轮转归档与止损参数回测评估（11 月记录后无完成凭证） | 均属业务方向与数据执行决策。推进前先由用户确认 ThetaGrid 是否仍是当前主线；若保留则先跑 ④ 离线报告评审，再做费率确认与 maker 形态决策 |
| **E-3** | **策略表现与残余敞口边界（已知业务风险，回测已证实）**：优选 B1 第 1 周盈利（+20.83 万）但跨周区间（周外 3 天）仍亏 -3.05 万；A 优选第 1 周 +10.06 万但周外 -16.51 万；窄宽 `W_max=10` 与错配参数负边缘未根除；存在净仓为 0 但多空各 1–2 手的**对锁残余**及偶发单腿过夜残余（如 A 周外曾有 5 手净空过夜次日平） | 上线后必须按报价占空比、库存 util 驻留、滑点、锁仓残余与 `side_pause`/`zombie`/`maxPosition` 时长灰度盯盘，不能只看单周回测收益决定直接全量上线 |

---

## 4. 经核查已闭环或作废的旧任务（防旧文本误导重复开工）

> 旧 `AGENTS.md`（已归档）与 11 月版 `docs/TODO.md` 中大量「待执行/未部署/未修复」描述是**当时时点快照**。以下条目经本次代码核查**已完成或已作废，不再列入 §3 遗留清单**：

1. **回测随机拆单与混读真实时钟不可复现**：`HftMocker` `srand(time(NULL))` 已在 F1–F5 去除（`WT_BT_SEED` 固定种子）；策略侧回放时钟混读（一-4，含强平 500ms 节流与 `RiskCoordinator`）与首拍 `markToMarket` 提前锁存假告警（一-5）已于 12-25 修复并上线，D2/CPU 争抢/`jitter` shim 下多次回测 4 CSV 逐字节一致。
2. **`wt_strcpy` 源越界（9 处误用第 3 参）、`WTSObject.hpp:104` destroy 后 unlock UBSan `invalid vptr`、`WTSSessionInfo` 午夜 bug（`test_allday` 失败）**：均已在 F1–F5 修复；当前 `test_allday` 正常全过，**跑 `TestUnits` 不再需要排除 `test_allday` 或 `*QuoteRfq*`**。
3. **`membin` 容量无写保护导致换日 `memset` 崩溃**：`UftStraContext` 活跃 membin 写块已加 `_size < _capacity` 守卫、`load_local_data` 已做原子导入安全（F1–F5）；运维保留 membin 容量水位巡检即可，非代码未修缺口。
4. **`UftStraContext` 先发后登丢回报（引擎层）与 `stra_cancel_all` code 匹配口径不一致**：引擎层已加 `_pending_orphans` 在 `registerOrder` 回放；`stra_cancel_all` 已改为锁内按本 ctx `_order_codes` 匹配原串收集 ids、锁外逐 `localid` 撤单（自 2026-10-18 起），旧的「三段式 stdCode 永不匹配」问题已不存在（策略侧四账本时序残余另见 B-6）。
5. **UFT 侧 `ActionPolicyMgr` `assert` 野引用 UB**：`WtUftCore/ActionPolicyMgr.cpp:131` 已修（F2）；CTA `WtCore` 侧未修已单列在 §3 D。
6. **`WtUftEngine::on_session_end` 生产不触发**：已过时，`src/WtUftCore/WtUftTicker.cpp:198–201` 在收盘 offset 分钟生产调用 `_engine->on_session_end()`。
7. **`HaltGate` 三模式/`halt_shadow`/`HaltReasons` 位图及「P1-6 影子期零分歧后再切 `HaltGate` 激活」TODO**：`HaltGate`/`HaltReasons`/`halt_shadow` 已于 V3 整套删除，由 `evaluateQuoteGate` 取代（`8fdb528c` 已 commit）。**该 TODO 正式作废关闭**（线上旧 yaml `haltGate.mode: legacy` 仅作兼容读取静默忽略）。
8. **线上 `wt_restart.sh` 登录检测漏检（二-2）与线上 7 个 `read_missing`（二-3）**：已于 2026-12-25 同步上线（含 `STATE_DIR` trap 修复），12-25 23:06 官方重启实测输出「登录成功」、`fail_count=0`，两策略 `present=106 read=96 unknown=0 read_missing=0`。
9. **线上 FutuConsole UI 日亏锚黄条误报与布局重构/20–30 品种矩阵下钻/一交易所一进程自适应布局**：均已上线（12-25 23:30 至 12-26，零进程重启）；上线版本与仓库版的差异不是未开发，而是「线上刻意基于旧 `main.py` 打补丁」导致的版本分叉，已归入 A-5。
10. **zombie 闩锁超 `maxHold` PERSISTENT 后永久停探无复活路径（11 月批 C 候选）**：已由 `CORE-07-6` 实现超 `maxHoldMs` 后 **30s 一次温和重探 + 60s `ZOMBIE_PERSISTENT` 告警**（`StrategyCoordinator.cpp:1820` 起，代码注释明确「不再永久停探」），11-09 的「停报 3.3h 直到断连」路径已消除（重探用 `stra_cancel_all` 的域收窄小项另见 B-7）。
11. **`closeout` 预算耗尽后 `manual intervention` 每 tick 刷屏与跨节卡死**：已加 `max_retry_reported` 单次 `FAILED_FINAL` 幂等告警（`CloseoutOrchestrator.cpp:144,790`）与 `FAILED` 跨节复位/重试预算重置（`:223–233`）；仅剩快照字段 `closeout_failed_final` 未输出见 C-3。
12. **`deploy-futu.sh` 文件内硬编码明文密码**：文件内已清理（强制显式 `SSHPASS` 环境变量、密码不进 `ps`）；只剩 git 历史密码轮换这一线下动作（A-6）。
13. **`stra_get_undone` 注释误导**：`Includes/IUftStraCtx.h:276–287` 已补实盘账户级非负与回测单策略净额双视角说明（数值口径保留为 §5 裁定项）。
14. **`ISignalCombiner` 假接口、`onScoutFillCancelObligation` 双入口、`requoteAfterFill`、`updateStickyParams`、`QuoterConfig` 多层死字段、`obligTargetSpreadTicks` 死链**：均已在 v2.1/v2.2 删除并全量验证（`TestUnits` 521/521、回测 sha 与 v2.0 基线 100% 一致）。
15. **`TestUnitsUft` 排除项/失败基线（35 个用例等）**：当前已扩展至 **37 个用例且全量 37/37 可过**；但下述一个既有偶发并发测试崩溃仍需单独授权排查（见 §5.2 测试节）。

---

## 5. 构建、测试、回测与部署规程（现行有效）

### 5.1 构建纪律
- 源码同步到原生 ext4 后用 `diff -rq` 或 sha256 校验同步真实性（排除 `build_*`）。参考构建命令：
  ```bash
  rsync -a --exclude='build_*' <repo>/src/ /root/vXX_src/
  cmake /root/vXX_src -DCMAKE_BUILD_TYPE=Release -B /root/vXX_build
  cmake --build /root/vXX_build --target WtFutuCore TestUnits TestUnitsCore TestUnitsUft WtBtRunner WtDataStorageAD -j 8
  ```
- **并行度注意**：本机约 15GB RAM（4GB swap），`-j 16` 冷编 `WtCore`/`WtUftCore` 依赖时曾因内存/swap 压力超过 600s；建议默认 `-j 8` 并给足超时（冷构建全量含依赖建议 ≥20 分钟或后台长超时）。
- 测试二进制与回测验证必须使用同一构建树中的 `libWtFutuCore.so`（位于 `<build>/build_x64/Release/bin/WtUftRunner/futu/libWtFutuCore.so`）与对应 `libWtUftCore.so`。

### 5.2 测试基线与运行方式
- 运行测试用独立 cwd、`stdin` 重定向 `< /dev/null`（非 TTY 不卡 `getchar`），设置 `LD_LIBRARY_PATH=<bin>:<bin>/WtUftRunner/futu`（构建产物自带 RPATH 通常亦可直接运行）：
  - `TestUnits`：**521/521 全过**（无 `test_allday` 排除项；无 `TraderAdapter` 强 `T` 符号 —— 构建已自动跑 `CheckTestUnitsNoWtCoreSymbols.cmake`）。
  - `TestUnitsCore`：**52/52 全过**。
  - `TestUnitsUft`：**37/37 全过**。
    - **已知既有偶发并发 flake（非 v2.0–v2.2 引入）**：`ReviewTraderAdapter.ConcurrentRejectStrictOrderExactlyOnceAcrossSinks` 在非 ASan Release 全量二进制多次连跑时有约 4%–15% 概率触发 glibc `malloc` 堆断言（rc=134）或 SIGSEGV（rc=139）。已用 25 次对照实测证明 v2.0 原版二进制同样崩（2/25）且位置完全相同；过滤单跑 `ReviewTraderAdapter.*` 及 ASan 下稳定通过。按红线未改 `WtUftCore` 业务实现/测试；若用户想根治须**单独授权排查 `WtUftCore` 并发测试与回报路径堆内存问题**，不得靠偷偷跳过该用例掩盖。
- **Python / 脚本测试**（均加 `PYTHONDONTWRITEBYTECODE=1`，pytest 加 `-p no:cacheprovider`，避免在仓内写 `__pycache__`）：
  - UI 测试：`src/WtFutuCore/ui/futu-ui/middleware/test_hotparam_api.py`（**16 passed**）。由于脚本内向上 5 级 `..` 找 `scripts/deployment/hotparam_cli.py`，若拷贝到 ext4 隔离目录跑，必须保留 `<root>/src/WtFutuCore/ui/futu-ui/middleware` 深度并将 `scripts/` 放在 `<root>/scripts`。
  - ops 测试：`scripts/deployment/tests/test_ops_scripts.py`（**49 项 OK**），建议在 ext4 带可执行位的拷贝树运行，脚本用注入 mock 环境不碰真实 crontab。
  - 只读自检脚本（目录迁移后已适配）：
    - `python3 scripts/check_config_schema.py`：其启发式提取器基线本身打印 `RESULT: 6 file(s) with issues`（默认模式 `rc=0`，`--strict` 基线本来就是 `rc=1`），**不能拿 `--strict rc=0` 当门禁**；有效门禁是输出中 `Keys in source` 保持 **`config: 100` 与 `coordinator: 44`**（`Keys in source` 变 0 表示路径断链静默空提取）。
    - `python3 src/WtFutuCore/ui/futu-ui/check_fields_sync.py`：期望 `rc=0` 且输出 `PROTOCOL FIELD SYNC OK`。

### 5.3 回测验证纪律
- 回测配置必须显式 `isBacktest: true`，且 `coordinator` `useAsyncArbThread: false`（主线程同步，保证回测可复现与回调安全）。使用仓内 `config/` 作为权威模板，运行副本在独立目录（如 `/root/bt_*`）生成。
- 每组配置跑 **≥2 次**，校验 `trades.csv`/`closes.csv`/`funds.csv`/`positions.csv` sha256 逐字节一致、`[CONFIG-AUDIT]` `unknown=0`、有效参数日志（如 `baseSpread`）确已生效、独立盈亏勾稽误差为 0（`dynbalance == closeprofit + positionprofit - fee`；平今平昨 close 列累计口径注意按相邻日 `dynbalance` 差值算日度净盈亏）。
- 纯搬家/死代码清理用「同参数回测 CSV sha 与基线 100% 逐字节一致」证明零行为漂移；`.so` 二进制自身 sha 不要求一致（GLOB 顺序改变链接 `.o` 排列会影响二进制 hash，不影响业务行为）。
- 评估报价策略必须跑**多个独立区间（至少一周 5 日 + 跨周区间）**，固定参数同时披露第 1 周与周外收益、最大库存、强平次数与锁仓残余，不能只报单周最优。

### 5.4 线上部署与远程操作纪律
- **自包含布局**：期货做市全部收编在远端 `dist/WtRunnerFutu/`（cwd、配置、`common/`、`generated/`、`Logs/`、`EsunnyTDFlow/` 均在内）。库位置严格区分：
  - `libWtUftCore.so` → `WtRunnerFutu/libWtUftCore.so`（根目录）；
  - `libWtFutuCore.so` → `WtRunnerFutu/uft/libWtFutuCore.so`（`uft/` 子目录；**严禁把策略库放根目录或把旧 `libWtUftCore.so` 放进 `uft/` 造成遮蔽**）；
  - 网关 `libParserEsunny.so`/`libTraderEsunny.so` 在 `parsers/`、`traders/`。
- **5 件套整包原子替换**：凡涉及 Runner 可执行、`libWtUftCore.so`、`libWtFutuCore.so`、网关 `.so` 任一组配套关系，一律 5 件套同一构建整包备份、同目录 `.new_<TS>` 写入核 sha256 后原子 `mv`、整包回滚。窗口选在非交易时段且避开 **21:00 开盘撮合与 22:58 closeout 窗口**；切换后只用官方新 `wt_restart.sh` 执行**一次**重启（失败不自动重试、不自动回滚，转人工）。
- **多进程与 kill 纪律**：同一账户同一策略严禁双实例并存（线上有 `08:40`/`20:40` cron 值守与 `wt_restart.sh` 自动重建，手工 kill 前必须确认接续方）。ssh 命令行里 `pgrep -f`/`pkill -f` 会匹配自身命令文本导致自杀：**远程 kill/pgrep 写成脚本 scp 执行，或用字符类避开模式文本且同命令行不含会被模式命中的配置串**。
- **配置与密码纪律**：线上配置修改先备份再原子替换；`active` 预检遵循 F5 `WTSVariant::asBoolean` 真值表（`check_strategy_uniqueness.py`、shell heredoc 内嵌核心块三处须逐字节一致，ops 测试会断言）。密码只走环境变量 `SSHPASS` + `sshpass -e`，禁止写入命令行 `--pass` 或脚本常量。同步运维脚本用 `sync_ops_scripts.sh` 前先跑 `SYNC_OPS_PRECHECK_ONLY=1` 与本地 49 项测试，禁止全量 `--apply` 冲掉线上特化补丁（如曾单独热修的 `channel_watchdog.sh`）。

---

## 6. 仍成立的已知外部限制与接口口径（精简，已剔除已修复项）

1. **Esunny 仿真 `preclose`/`pre_settle` 特性**：`ParserEsunny` 已映射 `pre_close`/`pre_settle`/`upper_limit`/`lower_limit`，但仿真服务端常下发 `QPreClose=0`（真 `preclose=0` 而非字段未映射）。此时策略抑制数值日亏 `DAILY_LOSS` 强平并打 `CLOSE_BASIS_MISSING` 诊断（持仓硬顶/敞口/其他风控仍生效），`pre_settle` 绝不顶替。有外部 `replayer.preClose` 的回测可正常触发日亏链。
2. **Esunny 仿真行情按品种断供与订阅日志不对称**：仿真夜盘部分品种（如 INE/EC 或 CZCE 部分时段）可能零推送或零星断供，服务端问题策略无法补救；监控已按合约 section 过滤 `md_age_ms` 告警（`channel_watchdog.sh` 12-24 版已上线，误报率实测显著下降），但主动通知仍依赖页面/人工查看日志（见 A-6）。`Logs/esunny_md/<date>/EventOutPut` 只记错误事件（如 EC24xx `UNKNOWN_PROTOCOL`），**不能用它判断订阅成功/被忽略**，数据流正常性以 QUOTE/batch 行情到达为准；过期远月合约（如 `errCode:-13`）每次启动的订阅报错属既有常态噪音。
3. **`mannual.yaml` 是唯一清本地持仓账本的手工通道**：`UftStraContext::load_local_data` 支持 `outputs/.../mannual.yaml`（`details` 显式导入，空 `details: []` 清零重建 `position.membin`）。`FutuConfigLoader.cpp` 旧注释提到的「初始本地持仓覆盖（`localNet`）」**从未实现**，`ContractInfo` 无该字段，勿误配。
4. **实盘与回测 `stra_get_undone` 双视角口径不同（用户拍板保留数值）**：实盘 `UftStraContext -> TraderAdapter::getUndoneQty` 为**通道账户级未完成挂单总手数绝对值之和**（恒 `>=0`，含 MM/arb/平仓多来源，买卖不做正负抵消）；回测 `UftMocker` 为本策略沙盒**买正卖负净在途手数**（可为负）。注释已在 `IUftStraCtx.h:276–287` 写明；当前 Futu 主链路不依赖其返回值（arb 用 `localid` 台账判在途），跨环境共用逻辑严禁依赖正负号。
5. **`UftStraContext::stra_cancel_all` 与 `TraderAdapter` 回报契约**：`stra_cancel_all(stdCode)` 只撤**本策略 ctx** `_order_codes` 中 `it->second == stdCode`（下单登记原串）或空串全撤本 ctx，调用方传码须与下单登记格式一致（Quoter 内已用 `ci.code` 原串对齐）；纯 `orderInsert`/`quoteInsert` 同步返回 `<0` 且无回调时接口返回失败哨兵 `UINT_MAX` 不发 `on_entrust(false)`，调用方须同时处理返回值哨兵与异步 `on_entrust(false)` 两条失败路径（框架契约）。
6. **策略热更配置的 `active` 与热参恢复口径**：`WtUftRunner` 预检 `active` 只认 `true/yes/on/1` 与非零数值；`restorePersisted` 持久化快照按设计只恢复非 `risk_tier` 参数，旧 JSON 中出现已不在规格表的废弃键会跳过并记 warning。

---

## 7. 用户已拍板保留的裁定与历史演进速查

### 7.1 已拍板保留裁定集中备查（防后续误当 bug 改掉）
除 §1 红线外，以下均已由用户明确拍板或裁决保留现状：
- **三主模式与 scout**：主报价全部单对，A/B1/B2 手数/retreat/价格同源（B2 唯一区别是允许单腿、无 `W_max` 成对联考）；scout 默认全关（实测开启会摊薄主做市利润），scout 成交恒强制连带撤主做市剩余单且不改写主 retreat 锚。
- **`qtyDecayFactor` 手数衰减废止**：主手数统一满 `baseQty` 整数手，不按 util 衰减（旧 `0.7` 参数已不再生效，白名单兼容旧 yaml）。
- **手数与风险边界**：`maxConsecutiveSameSide=5` 线上值不动；`SideFillBreaker` 触发双停不动；`force_obligation` 未拍板附录项不动；`allowRiskHotUpdate=false` 下热参快照含 `risk_tier` 整批拒恢（防风险敞口暗中放大）保留。
- **账户与撤单口径**：多子策略本地持仓隔离（`position.membin`）是设计前提，账户级挂单/孤儿成交不改变子策略本地账本（其副作用如 `20031` 平仓受限由 §3 D 搁置项记录）；实盘 `getUndoneQty` 账户级非负口径保留；热参 `model.type` 只支持 `"linear"`（`computeAlpha` 内联计算）。
- **运维安全**：线上回滚备份目录保留（回滚须 5 件套连同配套 `config.yaml` 备份整包回退）；`restorePersisted` 回测默认关、实盘按配置。

### 7.2 历史演进极简年表（详细过程见归档原文与各专项报告）
| 时间 | 里程碑与最终状态 |
|---|---|
| 2026-08 中下旬 | 拒单策略越界分类回滚（确立策略不解析错误码红线）；B+ 订单槽状态机（终态才清槽）；`delta`（策略软逻辑）与 `position`（风控硬顶）语义分离；`srand`/路径问题随后续批次迭代 |
| 2026-08~09 初 | V8–V10 诊断批次、毒性简化为单层检测（后于 12 月改 `vpinShadowOnly` 默认只观测）、R12 配置审计与 ConfigAudit 机制建立；`_cb_mtx` 保留并加 `orderApiMutex` 单向锁序；A/B2 旧 Path A 后来废弃删除 |
| 2026-09 中下旬 | F-core 平今/平昨可用量冻结与账本 v3.1；§19 配置单一来源、热参 live 内核（24 固定键 + JSON 快照/版本审计）与风控收敛；zombie 闩锁退避（§20.8 批 B） |
| 2026-10 | 跨期/跨品种套利治理（B-3 防自成交、孤儿腿对冲、19.29/19.30）；ThetaGrid 网格立项（`mean_reversion` 主线，ThetaGrid 未 live 灰度）；`stra_cancel_all` 改为本 ctx 范围（10-18）；撤单被拒契约与 Esunny 状态机对齐（12 月下旬收口） |
| 2026-11 | `HaltReasons` 由 static 改实例（`HaltGate` 已于 12-26 删除）；`ZombieLatchPolicy` steady 计时；FutuConsole 取代旧 MonSvr 监控（鉴权口令分离、热参版本持久化） |
| 2026-12-09 ~ 12-22 | 部署收编至 `dist/WtRunnerFutu/` 自包含目录；MA/EC 拆分独立策略实例；Esunny 仿真首日问题治理（幽灵持仓 `mannual.yaml` 清零、席位 20033、断线自愈、MA `Init` 重试）；12-21/12-22 P1/P2 批上线（`P0` 持仓匹配四项裁定暂缓） |
| 2026-12-23 ~ 12-24 | 五维审计复核落地（Wave 1/2 + `SideFillBreaker` 手数口径 + 撤单维护解耦）；12-24 F1–F5 框架/网关/回测/Runner 五阶段改造与 33 项复核闭环（含虚表 0 槽序变化证明、停机 8 步链、确定性撮合）；提交推送至 `b2ead813` 等；线上 `channel_watchdog.sh` 12-24 13:07 单文件上线 |
| 2026-12-25 | 一-4（回放时钟统一）与一-5（首拍 `preclose` 播种）本地实现、二-2（`wt_restart.sh`）与二-3（7 键）上线；提交 `280cac95` 推送；**12-25 23:06 线上 5 件套整包切换至 `280cac95` 并一次官方重启成功**（当前线上策略基线） |
| 2026-12-26 | UI 日亏锚三态与 3 轮布局升级上线（零重启，线上基于旧 `main.py` 补丁，仓库另保留 `ref_version` 版）；**V3 QuoteGate**（废 `HaltGate` 与影子位图）实施完成并提交 `8fdb528c`（已 commit、未上线） |
| 2026-12-27 | 三报价内核 A/B1/B2 + Scout 首批重构 + **UFT 双 localid 报价配对**（改 `WtUftCore` 获用户当次授权，未 commit）；retreat 第二批；第三批强平/紧急减仓逃生链修复（游标异步拒单翻转、STP 纯平仓逃生）+ 多日回测；v2.0 三模式单层统一与统一 Retreat 硬检验（未 commit） |
| 2026-12-28 ~ 29 | **v2.1**：P0 实盘乱序防漏接（4096 近期单路由保留环 + 单一 `onTrade`）、P1 死配置清理与 B1/B2 去重、A/B2 开放 scout、`requoteAfterFill` 退役（未 commit）；**v2.2**：`WtFutuCore` 134 个源码文件迁入 11 个业务子目录（12 个存放目录）、删 `ISignalCombiner.h` 死接口、归档过期报告、README §1 重写（未 commit） |

### 7.3 关键参考文档与备份索引
- **本文件精简前完整备份（含全部历史批次计划与 134 行新旧路径对照表）**：`docs/archive/AGENTS_FULL_BACKUP_PRE_SIMPLIFY_2026-12-29.md`（sha256 `f41bd51eb25d41e8d6f6bfe0728638dbfdae57a24ff9b24347504f895914dca3`）。
- **11 月旧 TODO 备份（已作废，仅存档）**：`docs/archive/TODO_2026-11-09_snapshot_2026-12-29.md`。当前 `docs/TODO.md` 仅保留运维例行 SOP 与指向本文件 §3 的索引，不再维护第二套冲突技术待办。
- **v2.0/v2.1 报价与 retreat 定稿与实测报告**：`docs/review/WT_FUTUCORE_QUOTE_MODES_RETREAT_PLAN_REVIEW_2026-12-27.md`（§9 为 v2.0 实测、§10 为 v2.1 实测；文中旧根文件名按本文件 §2.1 映射定位）。
- **12-26 业务审计与优化路线图（§3 B/C/E 多项来源）**：`docs/review/WT_FUTUCORE_BUSINESS_LOGIC_AUDIT_2026-12-26.md`（含附录 C 记录 V3 与首批三内核实施；其中「阶段 1–3」未覆盖项已映射到 §3 B/C）。
- **F1–F5 框架改造与 12-25/12-26 上线闭环报告**：`docs/review/WT_F1_F5_FRAMEWORK_REFACTOR_REPORT_2026-12-24.md`（§9.5 保留契约、§10.2–10.9 线上部署与 UI 上线实测记录）。
- **12-23 五维审计整改台账**：`docs/review/AUDIT_REMEDIATION_LEDGER_2026-12-23.md` 与 `AUDIT_REMEDIATION_RECHECK_2026-12-24.md`（用于追溯 12-23 具体条目去向；未完成项已收敛进本文件 §3）。
