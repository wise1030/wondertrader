# WonderTrader 框架对齐·全面提升方案（2026-12-04，v1.5 源码级证据终审版）

> **v1.1（同日复核）**：补全 `ui/optiontrader-ui/` 交互层分析（新增 §2.11，UI-1~UI-8 八项）；
> 修正 §2.10——快照 seq 水位三层早已存在（UiBridge seq / middleware snapshotAgeMs / 前端
> lastSnapshotSeq），QoS 真实缺口是事件域序号、alert 投递与可见性面板，非"补 seq"；
> §0 雷达表、§1.4、§3.3、§4、§5、§6 随之更新。
>
> **v1.2（同日夜盘实况校验）**：结合远程 SimNow 测试环境 12-04 全天+夜盘日志与源码复核，
> 新增 **§7 实况校验与证据**（8 项发现）；据此升级 P0-6（运维守护缺口）、修正 §1.3 限位
> 行动语义、§2.2 对账证据、§2.11 UI 面板清单、§4 路线图、§5 衔接表。
>
> **v1.3（架构事实更正）**：WtOptionCore 宿主为 **HFT 引擎**（`HftOptionStrategy : HftStrategy`），
> 不是 UFT——UFT 是兄弟套利系统（WtUftRunner/coordinator_ec）的宿主。§1.6 由"宿主迁移
> 评估"改写为"宿主决策记录"，P3 撤销 UFT 延迟对比项，§3.5 模式出处更正。
>
> **v1.4（全量证据复核）**：逐条核对方案全部事实性论断的源码/日志/在册文档依据，修正 7 处：
> ①log_by_cat 计数 343→**336**（实测）；②ShareManager 引用 :601→**:602**（`if(_is_hft)` 分支）；
> ③**save_datas 在 on_session_end（WtEngine.cpp:354）而非 session begin**（:358 为空壳）；
> ④分区行数校准（回调主体 :1942-3722 ≈1780 / 热参数 :5108-5773 ≈665）；⑤**§7-7 更正：
> middleware 实际在运行**（11-23 起，token 闸实测 403，经历 12-04 两次策略重启重连验证）；
> ⑥§1.3 panic 源清单对齐 live-pressure ⑫（feedPanic 为 C4 候选而非已实现源）；⑦p50 出处
> 改为 12-01/12-04 batch 日志实测，§3.4/§1.3 补精确行号（AlphaSignals.cpp:24-30、
> OptionValues.h:80-105、HftOptionStrategy.cpp:2177）。
> 复核方法：框架引用逐条 sed 到行核验（WtEngine/WtRunner/EventNotifier/WTSLogger/
> MatchEngine/CtaMocker/ExecuteDefs/WtFilterMgr/TraderAdapter/ParserCTP/WTSObject/
> WTSDataFactory/UftStraContext/WtLocalExecuter），WtOptionCore 侧 grep 计数与分区边界核验，
> 远端 ss/curl 实测。
>
> **v1.5（源码级证据终审）**：对 v1.4 遗留的"仅调研报告/在册文档背书、未亲验源码"的论断
> 补做逐条源码核验，推翻/修正 3 处：
> ①**MatchEngine 有基础排队位置模型**（`_queue` 一档量初始化 :249/282、挂单时一次性
> 撤单率扣减 :254、价格相等按 tick 量消耗队列 :91-106、部分成交逐笔 handle_trade）——
> 原"无排队位置"论断（源自调研报告）错误，§1.5/§0 改为精确缺口（单档深度/静态撤单率/
> 无改单延迟）；②**panic 链行号过期**：live-pressure ⑫ 的 :2177 已漂移，实际四族五触发点
> （:603/:2301-2319/:4921/:6142 + pricer checkRiskSignals/isPanicked），§1.3 重写；
> ③底账文件统计 82头/48源→实测 **100头/76源/43,178行**。
> 本轮新增亲验项（此前仅有文档背书）：三引擎继承结构（WtCtaEngine.h:22/WtSelEngine.h:43/
> WtHftEngine.h:23）、WtRunner main.cpp 60 行纯装配、WtExeFact 算法单元清单（TWAP/VWAP/
> MinImpact）、WtLocalExecuter 线程池（threadpool.hpp+poolsize 日志）、extractKlineData
> 签名（:43，session 对齐参数）、AEP `std::thread _worker`（:208）+ on_tick 只入队
> （enqueue_tick 首行）、GarchLite RiskMetrics EWMA（头注释+λ=0.94）、UiBridge FIFO 256
> （:78）+ 命令 CAP 1024（:136）+ latest-wins 快照槽（:122-124）、add_test=13、
> PredictionEvaluator.h 存在、ConfigValidator 覆盖面（signals 在册 :33/:157，
> predictor/caps 未覆盖——§2.9 论断成立）、AEP worker try/catch（:496）、
> IBaseDataMgr 实盘注入/回测 null（:1017-1024）。
>
> **定位**：本方案是"框架级"总纲。方法为两轮对照调研：
> ①框架本体优秀模式盘点（WtCore/WtUftCore/WtBtCore/WtDtCore/基础库/Runner/插件体系，含"框架自身做得不好的部分"清单）；
> ②本项目现状底账（模块清单、框架接缝、线程模型、测试、在册技术债、54 篇 analysis 文档脉络）。
> 与既有专项 roadmap（quantbox 借鉴线、多合一技术债、alpha 分维设计）**整合衔接而非重复**，衔接映射见 §5。
>
> **不变约束**：
> - 生产稳定优先：所有改造分期推进、行为等价优先、每期可独立回滚；
> - `src/WtFutuCore/`、`src/ParserEsunny/`、`src/TraderEsunny/` 为用户文件，永不出现在任何改动中；
> - alpha 权重不做日常热更（既定要求）；信号重启用前必须回放标定（§4-P0 前置项）；
> - 发布构建走 Linux 原生文件系统（`~/wt_src` → `~/build/rel`），公共头改动后全量重编 test 二进制再跑 ctest。

---

## 0. 对照结论总览

| 领域 | 本项目现状 | 框架标杆（出处） | 差距判定 |
|---|---|---|---|
| 装配/生命周期 | `HftOptionStrategy.cpp` 6454 行上帝类，init 500 行 + setupPricer ~570 行（:1125-1695） + 回调主体 ~1780 行（:1942-3722）+ 热参数 ~665 行（:5108-5773） | WtEngine 模板方法基类：三引擎只写差异（`WtCore/WtEngine.cpp:358`）；纯配置装配 main 无业务（`WtRunner/WtRunner.cpp:161-641`） | **落后（最大差距）** |
| 事件模型 | 三线程格局：回调只入队 + worker 单写者（README.md:266-290） | 引擎单线程事件循环，策略层无锁 | **已对齐/互有千秋** |
| 执行分层 | 报价级完备（OQM/CTG/OrderGateway）；对冲执行仅 `DeltaHedgeExecutor` 单点 | 目标仓位语义 + ExecuteUnit 拆单算法插件化（`Includes/ExecuteDefs.h:148,261`），TWAP/VWAP/MinImpact 可替换 | **落后（对冲/减仓侧）** |
| 风控架构 | RiskFilterChain + RiskLimitsEx + TradingStateArbiter 单写者，severity 已有 | IRiskMonFact 风控工厂（`WtEngine.cpp:1120`）+ WtFilterMgr 过滤表（静态，框架弱项） | **部分领先**（热更新领先；缺统一风险源注册链） |
| 数据层 | tick-only；GARCH 用 tick EWMA（C7 在册）；信号 kappa 耦合 print 率 | DataManager 订阅式 + WTSDataFactory 唯一重采样中心（`WTSTools/WTSDataFactory.h:15`） | **落后** |
| 事件外发 | 五出口散装：WTSLogger 单 category 336 处（实测计数） + UiBridge + AttributePublisher + OptionValueWriter + AnalysisRecorder | EventNotifier 单出口六类事件（`WtCore/EventNotifier.cpp:111-395`）；动态日志分类（`WTSTools/WTSLogger.cpp:35` DYN_PATTERN） | **落后** |
| 回测/实盘同构 | replay 引擎级 golden（`replay/`，`run_option_replay.sh`），撮合沿用框架 MatchEngine（v1.5 核实：有一档排队位置+部分成交，缺多档深度/动态撤单流/改单往返延迟） | Mocker 即 ctx（`WtBtCore/CtaMocker.h:66`）保证同构；框架撮合对 MM 精度不够用（缺口见 §1.5） | **同构有、保真精度不足** |
| 配置体系 | OptionConfigLoader + ConfigValidator schema 校验（B33）——**领先** | WTSVariant 静默失败（拼错 key 返回 NULL，`WTSVariant.hpp:158-334`）——**反面教材** | **领先，需扩面** |
| 热更新 | 自建 CommandBus + 参数注册表 + HotParamStore + UI 回写——完整 GUI 级体系 | 仅 HFT 有 ShareManager 2s 轮询（`WtRunner.cpp:602`（`if(_is_hft)` 分支内）） | **大幅领先（保持）** |
| 时钟语义 | OptionTimeService 连续时间线（框架秒-of-day 午夜回绕是历史事故源） | 框架自身不解决（08-24 诊断记录在案） | **领先（补两缺口即可）** |
| 持仓 | PositionBook 权威簿 + 成交桥接 | TraderAdapter 昨/今快照 | **领先（自建正确）** |
| 插件化 | Signals/Scanners/DirectionPredictor 三处工厂——但定价器二选一硬编码（`_pricerType`） | 接口+工厂+动态库三级解耦贯穿全部模块 | **部分** |
| 测试 | 13 个 ctest + golden 回放——**框架引擎层零单测，本项目大幅领先**；但定价核心无直接单测 | TestUnits 仅工具层 | **领先（补定价单测）** |
| 内存 | shared_ptr + 不可变值快照 | WTSObject 手动引用计数（retain/release 人肉配对，`WTSObject.hpp:75` 自认析构顺序坑） | **领先（不采纳框架）** |
| UI/交互层 | 三层链路质量高（seq 水位/auth/readonly 硬闸/命令审计/golden 场景）；但**零前端测试、协议 C++/TS 双份手写、可见性面板缺口**（alpha/unknown-live/severity 后端有数据前端无展示） | 框架无 UI 通道；EventNotifier 无 QoS 是反面教材——本项目已规避 | **结构领先、工程化与覆盖面落后** |

**总体结论**：本项目"业务纵深"（报价/持仓/风控/热参数/时钟/测试）全面深于框架，**"结构纪律"**（装配分层、执行分层、事件外发、数据分层）落后于框架的架构模式。提升方向 = 用框架的结构模式重组本项目的业务资产，同时明确拒绝框架的六个反面模式（§3.7 黑名单）。

---

## 1. 业务架构维度

### 1.1 上帝类解体：装配层 vs 组件层（对标 WtEngine 模板方法）

**借鉴**：`WtEngine` 把"公共生命周期"（session 切换、数据落地、风控初始化）留在基类，三个引擎只写差异；策略只见 ctx 接口（`CtaStraBaseCtx.cpp:670` → `CtaStraContext.cpp:34` 一跳转发）。公共逻辑不复制，差异逻辑有归属。

**现状**：`HftOptionStrategy` 同时扮演引擎（回调路由/状态机）、装配器（2400 行 setup*）、组件（对冲/flatten/保证金）三种角色。六大分区中只有"框架回调薄壳"（:4061-4128，68 行）是对的，其余都是待拆组件。

**目标形态**（行为等价重组，非重写）：

```
HftOptionStrategy（装配层，只保留：框架回调薄壳 + on_init 装配 + 组件编排）
├── ChannelRecoveryController   ← setupAsyncCallbacks 的 channel/session/恢复状态机（:4129-4203）
├── QuotePipelineHost           ← tick→grid→pricer→CTG 的批处理编排（:1942-3722）
├── SignalHost                  ← setupSignals/setupPredictor + 派发 + setSignalTime 时钟注入
├── HedgeController             ← 对冲/收盘 flatten（:5774-5878）+ OptionHedgeCoordinator 归口
├── ParamRegistry（独立类）      ← 热参数注册表+持久化+SETPARAM（:5108-5773，~665 行整体迁出）
├── RiskController              ← 保证金/PnL/限额/fill 检查归口（:4544-4679）+ severity 出口
└── （已有组件不动）OQM/CTG/PositionBook/Registry/UiBridge…
```

**收益**：①单一职责后每个组件可独立单测（现在 HftOptionStrategy 整体无单测）；②`nm -D` 可审计面缩小；③新成员定位成本从"读 6454 行"降到"读目录"。
**风险控制**：逐分区搬迁、每次搬迁后 replay golden 全 diff 通过才进下一步（golden 基线已有：`replay/golden/default.golden`）。

### 1.2 执行分层：目标仓位语义 + 可插拔执行算法（对标 Executer 体系）

**借鉴**：`ExecuteDefs.h:148` ExecuteUnit 工厂（`WtExeFact` 内 TWAP/VWAP/MinImpact），策略输出目标仓位、拆单算法插件可换；`WtLocalExecuter.cpp:107-127` 多路复用 + 下单线程池。

**现状差距**：报价执行完备，但**库存处置执行**只有 `DeltaHedgeExecutor` 一个算法点；到期 flatten（`OptionExpiryLifecycle`）、A1 类遗留库存清理、vega 超限减仓（A3）目前都是"一次性逻辑写死在策略里"。

**落点**：
- 新增 `IHedgeExecuteUnit`（目标仓位/目标风险输入 → 订单序列输出），`DeltaHedgeExecutor` 成为首个实现；
- 到期 flatten、遗留库存清理、vega 减仓各自成为 ExecuteUnit（TWAP 化、最小冲击化），复用 `OrderGateway` 出口与 `RiskFilterChain` 前置；
- 执行算法注册进既有 `SignalFactory` 同款工厂模式，配置驱动选择（对齐"一切配置驱动"原则）。
**直接受益在册项**：live-pressure-review ②"可平量即预留(50)根治"（执行器可见可用量语义）、A1 遗留持仓平仓工具化。

### 1.3 风控架构：统一风险源注册链（对标 IRiskMonFact，超越 WtFilterMgr）

**借鉴**：`WtEngine.cpp:1120` 风控从动态库工厂加载、`_stopped/_limited` 熔断语义与引擎解耦；**反面**：`WtFilterMgr.cpp:13` 过滤规则静态加载不可热启停——本项目热参数体系已领先，不照搬。

**落点**：已实现 panic 源**四族五触发点**（v1.5 源码核实，行号为 2026-12-04 master）：
- risk-signal 族（Toxicity/PnlLimit）：pricer 侧 `checkRiskSignals()`（`CompositeOptionPricer.cpp:2114`）→ `isPanicked()`（:1992）→ 策略侧 OR 链（`HftOptionStrategy.cpp:2301-2319`：`_fillPriceChecker->isPanicked() || _pricer->isPanicked()` → "Auto-panic triggered by market risk signal"）；
- fill-price 族：`setState(Panic, "fill_price_deviation")`（:603）；
- stress 族：`setState(Panic, "stress_limit")`（:4921，AsyncStress 越限）；
- hotcmd 族：`setState(Panic, "hotcmd_panic")`（:6142，UI/命令触发）。
feedPanic **尚未是 panic 源**——行情 stale 目前只停刷新（marketFresh 门），升级为 panic 源是 C4 待评估项；`_limitsBreached` 闩不进上述任何一路（见 §7-1）。统一为 `IRiskSource` 注册链：
- 每个 risk source 声明 `severity()`，单一出口对接 `TradingStateArbiter` 与 `_riskSeverity`（C6 前端展示顺带解决）；
- 可配置的 panic 信号类型扩展（C5）从此只是"注册新实现"，不动策略主体；
- 保留现有单写者/单向闩不变量（TradingStateArbiter 已是正确形态）。
- **（v1.2）限位行动语义决策纳入注册链设计**：12-04 夜盘实证 `RiskLimitsEx GREEKS/DAILYLOSS BREACH`（max_vega -10,781/10,000、max_loss_per_day -121,230/-100,000）全天多次触发而策略保持 `Normal/enabled` 持续报价——源码核实 `_limitsBreached` 闩仅消费于 margin 闩（`HftOptionStrategy.cpp:5013`）/告警/UI，**不进 panic 链**（live-pressure-review ⑫ 在案，注释过时）。"全停锁死降险通道"的批评与"停增险保降险"的 L3 分级方案在 quote-shift-design-proposal v2 已提出但未落地；IRiskSource 落地时必须一并拍板限位 breach 的行动语义（告警-only / 停增险 / 分级），否则注册链只是把"无行动"组织得更好看。

### 1.4 数据与事件架构：单出口 telemetry + bar 重采样层

**借鉴**：
- `EventNotifier.cpp:111-395` 六类事件（LOG/TRD_NOTIFY/TRD_TRADE/TRD_ORDER/CHART_INDEX/STRA_TRADE）单出口外发，通道（MQ DLL）与业务解耦——**但框架无 QoS（publisher 空即静默丢，:135-136），本项目要带序号与断流检测，做得比框架好**；
- `WtDtMgr.cpp:416-455` 订阅式 tick→多周期 K 线增量合成，消费按需订阅非全量广播。

**落点 A（事件总线）**：UiBridge / AttributePublisher / OptionValueWriter / AnalysisRecorder / pushUiAlert 五出口收敛为统一 `TelemetryBus`：带全局序号（解决 multilayer §4.1 unknown-live 可观测性）、latest-wins 语义沿用 UiBridge 既有界队列、UI 端检测序号断流即告警。
**边界澄清（v1.1）**：`UiBridge` **不重写**——它已是 latest-wins 有界队列 + seq 水位 + readonly/auth 双闸的正确实现（框架 EventNotifier 无 QoS 的教训已在设计期规避）；收敛对象是策略进程内的其余四个出口，收敛后 UiBridge 只是 TelemetryBus 的一个订阅者（下游仍是现有 middleware→浏览器链路）。AnalysisRecorder 因 `/api/series` 已被 UI 消费（vol cone/attribution 面板），**保留并规范化**为 TelemetryBus 的文件落盘订阅者，不砍。
**落点 B（bar 层）**：分钟 bar 重采样中心（复用框架 `WTSDataFactory::extractKlineData` 的 session 对齐逻辑，或 60 行自实现）挂在 tick batch 尾部——GARCH-lite 改分钟收益序列（C7 关闭）、信号 kappa 的 print 率耦合（12-04 alpha 评审发现）用"单位时间流量"量纲解决、ExpirationSimulator 的 session 级统计同源受益。

### 1.5 回测/实盘同构与撮合保真（对标 Mocker-as-ctx，补框架 MatchEngine 的不足）

**借鉴**：`CtaMocker.h:66` 回测撮合器实现与实盘同一 ctx 接口——"同一份策略代码"由结构保证，本项目 replay 已经吃到了这个红利（策略零改动跑 golden）。
**框架撮合的真实能力与缺口（v1.5 源码复核更正）**：`MatchEngine.cpp:85-160` 实际已实现——限价单排队位置撮合（`ordInfo._queue` 挂单时以**一档量**初始化（:249/282）、按 `_cancelrate` **挂单时一次性**扣减（:254）、价格相等时按 tick 成交量消耗队列（:91-106））、部分成交（`min(volume,_left)` 逐笔 `handle_trade`）。**真实缺口**（对 MM）：单档深度（无多档）、撤单率为静态一次性扣减（无动态撤单流）、改单=撤+重挂无往返延迟建模、tick 驱动即时成交无延迟。对报价型做市商，回测失真主要在**成交质量与逆向选择**的精度，这正是标定 alpha 最需要的量。

**落点**：期权 MM 专用 matcher（回放驱动器旁挂，非改框架）：
- 排队位置估计（tick 盘口量 + 我方挂单档位）、quote 改单往返延迟模型、部分成交模型；
- 输出 MM 专属回放指标：adverse selection（成交后 markout）、fill quality、theo 落带率分级（沿用 roadmap-quantbox 的口径教训：出界率不能单独当拟合质量指标）；
- 与 `PredictionEvaluator` 闭环对接（§2.7 标定管线）。

### 1.6 引擎宿主决策记录：HFT（v1.3 更正，迁移不在议程）

**架构事实**：WtOptionCore 宿主为 **HFT 引擎**——`class HftOptionStrategy : public HftStrategy`（`HftOptionStrategy.h:85`），WtRunnerOption 启动日志 `engine: HFT`。UFT（`WtUftRunner`）是**兄弟套利系统**（coordinator_ec/spread_arbitrage）的宿主，两套系统各用各的引擎，互不替代。

**为何 HFT 是正确宿主（决策依据，防止未来误议）**：
- **完整 ctx 回调面**：on_order/on_trade/on_entrust/on_position + channel 事件 + `stra_quote`（`HftStraBaseCtx.h:122`）——报价单、撤单、持仓桥接全套都在（UftStraContext 虽也有 `stra_quote`（`:220`），但其砍掉引擎基类/数据缓存的取舍面向"单策略直连"场景）；
- **落地数据设施**：`IBaseDataMgr`（日历/合约表）由 HftStraContext 注入，回测为 null 优雅降级——到期日历、行权价列表依赖它；
- **框架热更新通道**：ShareManager 共享内存参数是框架 **HFT 独有**设施（`WtRunner.cpp:602`（`if(_is_hft)` 分支内）），本项目自建热参数体系（sync_param+CommandBus）与之共生；
- **批处理模型已适配**：tick batch + AEP 只入队 + worker 单写者，在 HFT 引擎的单线程事件循环上运行良好（§7-0：12-04 两次重启行为一致，无引擎层瓶颈证据）。

**从 UFT 借鉴什么（不迁移，只借思想）**：精简回调链的取向（`UftStraContext.cpp:93` 一跳直达 vs HFT 的 ticker 线程中转）已体现在本项目"AEP 只入队、worker 单写者"——中转层级已经自己砍掉了；UFT 侧兄弟系统长出的 TradeIdDedup/CloseFreezeLedger"文档即代码"不变量模式是 §3.5 的推广对象（见更正后的出处表述）。
**不迁移的理由**：迁移丢 HFT 的 executer/落地/热更新设施，换不来可归因的延迟收益（当前批处理 p50=18-22μs——12-01 run_stdout 与 12-04 21:21:44 batch 日志实测，瓶颈不在引擎链路）。**P3 的"UFT 宿主延迟对比"评估项撤销。**

### 1.7 多策略组合展望（框架引擎互斥是弱项，不重蹈）

`WtRunner.cpp:404-416` 单 `_engine` 三选一，CTA+SEL 混跑靠 router 硬挂——组合能力是框架公认短板。本项目**不需要**多引擎：期权做市的对冲腿、扫描器组合单、到期 flatten 都在策略内闭环。展望（P3）：若出现"期权 MM + 独立 CTA 信号"需求，走"单引擎多策略实例 + OptionScanCoordinator 分发"路线，与 `WtFilterMgr` 式全局过滤配套（策略级/合约级两张表，但**热装载**）。

---

## 2. 功能提升维度（每项：借鉴来源 → 本项目落点 → 验收）

### 2.1 日志动态分类改造 【P0，成本最低收益最快】
- **现状**：336 处 `log_by_cat("strategy")` 单分类（实测计数），全项目只能整体调级别；排查 quote 环节只能靠 grep。
- **借鉴**：DYN_PATTERN 是框架**现成能力**（`WTSLogger.cpp:35`，log_dyn 按实例名懒注册 :219），logcfg.yaml 即可分级——零框架改动。
- **落点**：按子系统拆分类别：`optionmm/quote`、`optionmm/fit`、`optionmm/signal`、`optionmm/hedge`、`optionmm/risk`、`optionmm/cmd`、`optionmm/recovery`（AlphaDiag/DirPredictor/MarketReadiness 等诊断各归其类）。纯机械替换 + logcfg 样例更新。
- **验收**：logcfg 可单独把 `optionmm/fit` 调到 debug 其余 info，生产日志量不变。

### 2.2 启动显式对账（journal 化）【P0】
- **借鉴**：`TraderAdapter.h:303-304` 每日订单/成交文本日志用于重启对账——框架"对账靠解析日志"很糙，但"**每日留痕可对账**"的原则正确。
- **实况证据（v1.2）**：远端已有同类实践且已暴露其脆弱性——UFT 套利系统侧的 `monitor/reconcile_journals.py`（cron 15:10/01:10，trade.membin 簿记 vs Runner 日志 grep 对账）在 11-17 起持续产出 `MISMATCH :: log has no fills (log parsing broken?)` 误报，**日志 grep 对账天然易碎**，佐证结构化 journal 的必要性；WtRunnerOption 侧则完全没有任何对账工具。
- **落点**：OQM/IssuedOrderRegistry 写滚动 journal（`journals/ORDERS_YYYYMMDD.jsonl`：localid/code/side/qty/px/状态流转带时间戳）；启动时 `stra_qry_orders` 比对柜台在途单，差异 → 显式 WARN + UI unknown-live 面板（吸收 multilayer §4.1/4.2/4.3 三项，**同时关闭 live-pressure ④ 撤单计数持久化**：日撤单计数随 journal 恢复）。夜盘实证的 2 次 CTP 撤单竞态（"报单已全成交或已撤销，不能再撤"）正是撤单三分账要归位的对象。
- **验收**：模拟"重启时交易所残留挂单"场景，UI 显示 unknown-live 且计数正确；正常重启无差异告警。

### 2.3 状态持久化与崩溃恢复【P2】
- **借鉴**：`WtEngine.cpp:354` **on_session_end** 内调用 `save_datas()` 落地当日数据（on_session_begin（:358）为空壳）——session 边界处数据先落盘再进入新交易日，崩溃恢复边界清晰的原则。
- **落点**：策略级 checkpoint（session begin/定时）：PnlTracker（防 `_pnlInited` 跨重启归零）、alpha EMA warmup 状态（live-multilayer 在册"重启后 alpha EMA 无 warmup"）、PositionBook 快照交叉校验、GARCH-lite 状态。
- **验收**：重启后 30s 内 alpha 通道不经 warmup 直达可用（或明确配置为必须重新 warmup——两档都要有，默认保守档）。

### 2.4 信号输入升级：bar 重采样层【P1】
见 §1.4-落点 B。验收：GARCH A/B（C1）用分钟收益序列跑完 replay 对比并出报告；VegaFlow/DeltaFlow 增加 per-time 归一选项，回放对比 print 率耦合敏感度。

### 2.5 风控信号链工厂化【P1】
见 §1.3。验收：新增一个 panic 源类型（如 C5 波动跳变）只需注册类 + 配置段，HftOptionStrategy 零改动；`_riskSeverity` 出现在 UI 快照（C6 关闭）。

### 2.6 过滤器热装载【P2】
- **借鉴反面**：`WtFilterMgr.cpp:13` 静态加载不可盘中启停——本项目热参数体系已领先，补一个"合约级紧急停报"热命令（现有 EXPIRYENABLE 已接近，扩展到任意合约集合）。
- **验收**：盘中一键停报单合约（如 P.84000 撤单率过高场景，A4 运营工具化），无需重启。

### 2.7 回放标定闭环（alpha P4 前置 + MM 指标）【P2】
- **落点**：§1.5 的 matcher 指标 + `PredictionEvaluator` 扩展（markout/命中率/MAE，alpha-dimension §9-P4 口径）→ 一条命令产出标定报告；ema_slope（fast_sec/min_conf/kappa 全参数 grid）在报告上选点。
- **验收**：AtmSig 灰度（max_abs_bps 1-2 起步）前报告齐备；标定可复现（golden 数据集固定）。

### 2.8 插件 ABI/版本戳【P2】
- **借鉴反面**：`ParserCTP.cpp:40` 裸 C 指针无版本协商，混载直接崩。
- **落点**：`SignalFactory`/`IScanModule`/`createDirectionPredictor`/新 HedgeExecuteUnit 工厂统一加 `API_VERSION` 常量 + 启动时校验打印；`.so` 策略工厂加同款。
- **验收**：旧测试二进制对新 `.so` 报明确版本错而非玄学 abort（呼应 AGENTS.md ABI 假阴性条目）。

### 2.9 配置 fail-fast 扩面【P0】
- **借鉴反面**：WTSVariant 静默失败（错 key → 0 值参数）是框架最难排查的坑；本项目 ConfigValidator（B33）已领先但未覆盖新面。
- **落点**：schema 补 `signals.alpha[]`（含 12-04 新参数 kappa/max_*）、`predictor.underlying_direction`、`alpha.mode/caps`；拼错/越界启动即拒；顺带实现 alpha 评审建议：`parseAlphaMode` 用 `strcasecmp`（"Signals" 不应被当 junk）。
- **验收**：构造 3 类坏配置（错 key/越界/类型错）启动均被 validator 拒绝并给行号级提示。

### 2.10 事件 QoS 补全（超越框架）【P1，随事件总线】
- **借鉴反面**：EventNotifier 无 QoS，publisher 空即静默丢，监控端丢事件不自知。
- **现状核实（v1.1 修正）**：**快照 seq 水位三层已存在**——UiBridge 帧带 seq、middleware 注入 snapshotAgeMs、前端 `lastSnapshotSeq` 水位丢弃陈旧 ORDER/TRADE/REJECT（`DataContext.tsx:123,132,141`）。真实缺口是：
  1. **事件域序号不连续可见**：增量事件沿用快照 seq 做水位去重，但前端无法区分"没有事件"与"事件被桥的 FIFO 溢出丢弃"（UiBridge 背压计数 `snapshotCoalesced` 已上报但未在前端告警）；
  2. **alert 链路无 QoS**：middleware 的 alert webhook 是 fire-and-forget POST（`main.py:59-66`），失败仅打日志，外部监控端丢告警不自知——需至少重试/断流上报；
  3. `pushUiAlert` 2s 限频可能合并/丢弃同级告警，无"丢弃计数"透出。
- **落点**：TelemetryBus 统一序号域后，事件帧带 `seqGap`/丢弃计数；前端健康卡显示"桥合并 N 帧/webhook 失败 M 次"；webhook 加 1 次重试与失败计数。
- **验收**：手工制造桥 FIFO 溢出（快照间隔拉长 + 事件风暴），前端健康卡计数变化并告警；断 webhook，1 分钟内 UI 可见失败计数。

### 2.11 UI/交互层补强（v1.1 新增）

**现状评估**（`ui/optiontrader-ui/`：middleware 449 行 Python + frontend ~2900 行 TS/React19，设计文档 `ui-migration-design-2026-11-16.md` v2.1）：

架构三层：策略内 `UiBridge`（仅回环 TCP 8710；单槽快照 + FIFO 256 + 命令队列 1024 + auth + readonly 硬闸 + 背压计数）→ `middleware`（FastAPI 单上游：重连退避 1→30s、4MB 行限防 69KB 快照截断、hello 缓存重放防刷新丢 readonly、token gate、alert webhook、REST `/api/param` 带 ack Future 关联、`/api/series` 读 AnalysisRecorder sidecar）→ 浏览器 SPA（seq 水位、fills 历史合并去重键 `t|code|px|qty|side|tag`、100ms 批处理、NAT keepalive ping/pong、命令 ack 审计）。

**已经做对的**（无需返工）：框架 EventNotifier 的三个教训（无 QoS/无状态重放/静默丢弃）在 UI 设计期已全部规避；写命令三重闸（token + readonly + 确认流）；C++ 侧 test_uibridge + golden 回放场景双门禁。UI 设计文档 §11 的 P1-P3 三期**已全部交付**——UI 进入演进期，本节即其后续路线。

**缺口与提升项**：

**UI-1 可见性面板补齐**【P0-P2 分批，部分与后端项联动】：后端有数据、前端无展示——
- alpha 观测面板【P2，AtmSig 灰度硬前置】：AlphaDiag 现在只进日志；快照增 `alpha:{mode,vegaTotal,deltaTotal,capsHit,通道值}` 与 `predictor:{bps,conf,ready}`（DirPredictor 30s 限频日志已存在，快照化零成本）——灰度期间运营必须有页面可看，否则只能 ssh 看 log；
- unknown-live 订单面板 + 撤单三分账计数【P0，随 P0-3 journal】：对账差异要"看得见才能处理"；
- **PositionGuard 状态面板**【P1，v1.2 实况新增】：12-04 夜盘 22:22:23-28 实证 fill 竞态导致 internal/broker 差 6 手 → 全局 TRADING DISABLED 5 秒后自愈（`cu2701.C.94000` 成交 1 手后持仓快照在途）——此类"短暂禁停"发生后运营无任何 UI 可见痕迹，只有日志 error；快照的 `risk`/`state` 段应带 guard 状态与最近 discrepancy 摘要；
- risk severity 面板【P1，随 IRiskSource（C6 关闭）】：后端 `risk.severity` 已在快照（`UiSnapshotBuilder.cpp:366`），前端 HealthPanel 未展示，补展示即可；`risk.limitsBreached` 同样在快照（`HftOptionStrategy.cpp:6262`）但夜盘实证 vega/日亏双超限时 UI 上无任何提示；
- MarketReadiness 曲线确认细节（现只有 fitReady 灯，startup-confirm 1/2 之类的中间态盲区）【P1】。

**UI-2 协议 schema 单一来源**【P1】：C++ `UiSnapshotBuilder`（rapidjson `w.key` 手写 40+ 字段）与前端 `types.ts`（300 行手写 interface）双份维护，新增字段改两处、漏一处即运行时 undefined。落点：从快照 schema（`UiSnapshotView.h` 已有 "schema" 字段）生成 TS types，或反向以一份 schema IDL 生成两侧；过渡期先在 test_uibridge 加"字段清单与 types.ts 一致"的守护测试。验收：新增字段只改一处。

**UI-3 前端工程化门禁**【P0，成本极低】：前端零测试、无构建门禁；tsc 陷阱（根 tsconfig 是 project-references 壳，裸 `tsc --noEmit` 恒 rc=0——11-22 事故，AGENTS.md 已立案）只靠人记忆。落点：① `npm run typecheck`=`tsc -b` 并入 start_ui.sh 与发布 checklist；② vitest 覆盖 `DataContext` reducer 纯函数（seq 水位/fills 去重键/日翻转——全是已修过的真 bug，钉住防回归）；③ eslint 进门禁。验收：坏类型/坏 reducer 行为无法上线。

**UI-4 部署守护化**【P1】：`start_ui.sh` setsid nohup 裸起，middleware 崩溃无自愈、无日志轮转。落点：systemd unit（Restart=always）或与 WtRunner 同级守护脚本；uvicorn 日志轮转。验收：kill middleware 后自动恢复，浏览器断线重连全链路自愈（现前端 WS 重连与上游重连已具备，缺的只是进程层）。

**UI-5 安全加固**【P1，低成本】：token 模式下——① `?token=` 首访后残留在浏览器历史（middleware "／" 路径不清 URL，`main.py:177`），改 302 到干净 URL；② cookie 补 `SameSite=Strict`（HTTPS 部署时加 `Secure`）；③ CORS `allow_origins=["*"]`+`allow_credentials=True` 组合收紧为同源（当前同源部署可直接移除 CORS 中间件）。README 已自知"HTTP 明文 token 防君子"的定位，本项不改变定位，只消除低成本弱点。

**UI-6 小缺陷修复**【P0，顺手】：middleware 每个浏览器接入固定发 `{"cmd":"refresh","cmdSeq":1}`（`main.py:216`）——cmdSeq 硬编码，多浏览器/审计撞号；REST `/api/param` 用 `time%1e9`、前端用 `Date.now()%1e5`，两个序列域并存。统一为 middleware 内单递增计数器。另：`_read_series_csv` 的 SERIES_DIR 硬编码服务器绝对路径，挪环境变量样例进 README（已支持 env，补文档）。

**UI-7 快照体积与增量订阅**【P2，扩品种前置】：单行 69KB×1Hz（4MB 行限 60x 余量，公网 ~550kbps 可承受）。维持"全量+seq"简单模型直至实测压力；扩品种/多链后做客户端订阅裁剪（连接时声明关心的 expiry/字段集）或快照分层（state 高频/grid 低频）。框架 WtDtMgr 订阅式是现成参照。

**UI-8 多策略 fan-in 展望**【P3，只登记】：hello/snapshot 已带 sid（前向兼容已备），middleware 单上游假设与框架"单引擎三选一"同构。未来多策略实例时 middleware 改多上游聚合（每策略一连接、sid 路由），前端按 sid 切换。当前单策略生产，不实施。

---

## 3. 代码优化维度

### 3.1 HftOptionStrategy 分解路线（行为等价搬迁）
§1.1 目标形态。执行顺序（每步一 commit，golden diff 通过才进下一步）：
1. ParamRegistry 迁出（~665 行，最独立）→ 2. ChannelRecoveryController（状态机自成体系）→ 3. HedgeController（对冲/flatten）→ 4. SignalHost → 5. QuotePipelineHost（最大，最后动）。
预期最终主文件 <1500 行（装配 + 薄壳），组件各 <800 行。

### 3.2 热点路径优化
- `OptionGrid` 的 `std::shared_mutex`：读远多于写（报价遍历 vs 行情写入），确认读侧无锁不阻塞 worker 后**保持现状**；若 profile 显示写阻塞读，改 seqlock 或双 buffer 交换（框架 ShmCaster 零拷贝思路，`WtDtCore/ShmCaster.h`）。
- tick batch 内 std::string code 查 map（OptionGrid::get）：高频路径维持 `const std::string&` 传参避免临时构造；新增 string_view 入口（`find(std::string_view)`）供派发点使用——**只在 profile 证实收益后做**（框架"字符串热点 map"是反面教材，但我们的批处理密度低于框架引擎）。
- OpenMP（`use_parallel`）维持关闭（C10 决策不变），SLOW 通道与 Stress 已有 SingleFlightTaskRunner 异步化；comprehensive-review P1"SLOW/Stress 移出热路径"随 §3.1-5 一起收口。

### 3.3 测试补强
- **定价核心直接单测**（当前唯一靠 golden 间接覆盖的骨架）：OptionPricer2（B76 解析 vs 数值、IV 往返、GVV 拟合收敛/象限门）、CompositeOptionPricer（FAST/SLOW 调度、alpha cap 命中、effectiveAlphaMode 矩阵）、GvvVolCurve（β=0 退化、翼外推）——各一个 test_*.cpp，纯值断言不依赖引擎。
- **前端测试与门禁（v1.1，随 UI-3）**：vitest 钉住 `DataContext` reducer 的已修 bug 行为（seq 水位、fills 去重键、日翻转、useReducer 函数 action 陷阱）；`tsc -b` 进发布 checklist；协议字段清单守护测试（随 UI-2）。
- **ASan/UBSan 常态**：框架有 build_asan 但非默认——本项目 ctest 全量加 ASan 变体（CI/发布前跑一次），dv 上的开发机不跑（慢）。
- **回归门禁固化**：改公共头 → 全量 `cmake --build` → ctest 13/13 + replay golden，写入 §4 每期 Definition of Done。

### 3.4 时间语义统一收口（12-04 alpha 评审结论落地）
- flow 类信号（Vega/Delta/RollEma/Skew/AtmvFlow）补"距上次有效 update ≤ N 秒"时效门（复用 `alphaEmaReady`（`AlphaSignals.cpp:24-30`）加一个条件）——源码证据：该门控只查 isOK/样本数/跨度，且 `EMAFilter::update`（`OptionValues.h:80-105`）的衰减仅在**有新 update 时**计算，停更后 `getMean()` 冻结在旧值 → flow alpha 停摆时不归零，与设计原则不符；
- OptionTimeService 回绕检测缺口：夜盘 00:00–01:00 无成交时次日 09:00 判不出回绕 → 时间线倒退 19h、EMA 全日冻结。修法：last raw >20:00 且新 raw ∈(01:00,20:00) 也加 offset（宽窗检测）；
- alpha caps 生产武装（`alpha.caps.{vega,delta,total}_max_price` 非零）+ 灰度 checklist 写入 alpha-dimension §9-P4。
以上三项为 **P0**，是 alpha 重启用的硬前置。

### 3.5 "文档即代码"不变量推广
兄弟项目（UFT 宿主的套利系统）在 `WtUftCore` 内长出的 TradeIdDedup/CloseFreezeLedger（头注释写不变量与用户裁定记录）是同源代码库里最好的"文档即代码"范例——**注意出处**：那是 UFT 套利系统的成果，不是 WtOptionCore 的；此处是跨项目移植其模式。推广到 WtOptionCore：PositionBook（昨/今桶不变量）、IssuedOrderRegistry（exactly-once 语义）、TradingStateArbiter（单写者）、OptionTimeService（连续时间线公理）、AlphaMode（显式模式语义与不回落不变量）。每处 20-40 行头注释，验收 = 新人只读头文件即可安全改。

### 3.6 错误处理分级
框架 `WtRunner.cpp:611-618` catch(...) 只打栈不分级。本项目 worker 循环已有异常隔离，补齐：
- 组件级 recoverable（单合约定价失败 → 跳过该合约 + 计数，已有雏形）/ fatal（worker 线程异常 → 显式 panic 而非半死不活）分级表；
- panic 后的"只撤不报 + 状态落地"路径显式化（当前依赖 TradingStateArbiter，正确，补一条崩溃演练）。

### 3.7 明确不采纳清单（框架反面模式黑名单）
| # | 框架做法 | 不采纳理由 |
|---|---|---|
| 1 | WTSObject 手动 retain/release | shared_ptr + 值快照已是正确形态，人肉计数=泄漏/双释放温床 |
| 2 | WTSVariant 静默失败 | ConfigValidator fail-fast 是明确优势，只扩面不回退 |
| 3 | WtFilterMgr 静态过滤 | 我们有热参数体系，过滤器必须热装载 |
| 4 | 裸 C 工厂无版本协商 | §2.8 版本戳补齐 |
| 5 | 引擎单例三选一 | 我们单引擎多组件即可，多引擎组合是伪需求 |
| 6 | 上帝类靠注释分区 | §3.1 结构化分解，不复制 CtaStraBaseCtx 的 3000 行模式 |

---

## 4. 分期路线图

### P0 — 止损与前置（1-2 周，生产安全导向）
| 项 | 内容 | 出处 |
|---|---|---|
| P0-1 | flow 时效门 + TimeService 回绕宽窗 + alpha caps 生产武装 | 12-04 alpha 评审 |
| P0-2 | 日志动态分类（7 个子系统 category + logcfg 样例）✅ 已实施（abb7055b，346 处拆分） | §2.1 / §8.5 |
| P0-3 | 启动显式对账 journal（ORDERS jsonl + unknown-live + 撤单计数恢复）✅ 已实施（913a7f05；撤单计数既有 restoreCountersFrom 覆盖） | §2.2 / §8.6 |
| P0-4 | 配置校验扩面（signals/predictor/caps schema + strcasecmp）✅ 已实施（2424ca90） | §2.9 / §8.3 |
| P0-5 | UI 工程门禁 + cmdSeq 修复 ✅ 已实施（ca2aced9：typecheck 脚本+vitest 6 例+cmdSeq 统一计数器+reducer 抽纯模块） | §2.11 UI-3/UI-6 / §8.7 |
| P0-6 | **option 侧运维守护接入（v1.2 新增）**：channel_watchdog/wt_restart/对账生态目前只覆盖 UFT 套利系统，WtRunnerOption 完全裸奔（12-04 夜盘为手动重启、settlement 卡 15min 无人告警）——复用 `monitor/` 生态：watchdog 加 DIST 参数指向 WtRunnerOption、重启脚本化（07:40/20:50 起停模板照抄 wt_restart.sh）✅ watchdog 已装 cron（§8.4）；重启脚本已备妥待时机拍板 | §7-3/§7-4 / §8.4 |
| P0-7 | **golden 门禁修复（v1.6 新增，执行 P0-1 时发现）✅ 已修复（c4187a3d）**：三叠加根因——①B4 stale-skip 跨午夜失效（11-19 引入）；②arbiter 跨日卡死（d2066905 已修）；③回测可执行 main 不析构 mocker 致退出竞态。三 golden 配置与 11-13 基线一致，**无需重建基线**；回放洪峰积压为墙钟问题不影响正确性 | §8.2 |
- **DoD**：ctest 13/13 + golden diff 零变化（P0-2/4/5/6 允许日志文本 diff）+ 生产部署后 journal/分类各验证一个交易日 + UI typecheck 门禁在发布脚本中生效 + **watchdog 对 option runner 的 settlement-stuck/pipeline-dark 告警实测触发一次**。
- **回滚**：每项独立 `.so`/脚本可单独回退备份。

### P1 — 架构夯实（1-2 月）
§3.1 分解步 1-3（ParamRegistry/ChannelRecovery/Hedge 迁出）、HedgeExecuteUnit 工厂化（§1.2）、IRiskSource 注册链（§1.3，含 severity 前端展示 UI-1、**限位 breach 行动语义拍板**——告警-only 现状见 §7-1）、TelemetryBus + 事件 QoS（§1.4/§2.10）、bar 重采样层 + GARCH 分钟化（§1.4B，关 C1/C7）、SLOW/Stress 出热路径（comprehensive-review P1）、**UI：协议 schema 单源（UI-2）、部署守护化（UI-4）、安全加固（UI-5）、MarketReadiness 细节面板（UI-1）**。
- **DoD**：HftOptionStrategy.cpp <4000 行；新增组件各有直接单测；风控新增源零策略改动（含前端面板展示）；GARCH A/B 报告出炉；协议字段双源漂移被守护测试拦截。

### P2 — 能力扩展（2-3 月）
MM 保真 matcher + 回放指标（§1.5）、alpha 标定闭环 + AtmSig 灰度上线（§2.7，依赖 P0-1 与 alpha 观测面板）、**alpha/predictor 观测面板（UI-1，灰度运营硬前置）**、状态持久化 checkpoint（§2.3）、过滤器热装载（§2.6）、插件版本戳（§2.8）、分解步 4-5（SignalHost/QuotePipelineHost）、**快照增量订阅评估（UI-7，扩品种前置）**。
- **DoD**：标定报告可复现；重启恢复演练通过；主文件 <1500 行；灰度期间 alpha 面板全程可用。

### P3 — 展望（评估后立项）
多策略实例架构（§1.7 + UI-8 fan-in）、跨市场行权价 finder 泛化（现 Cffex/Dce 特化之外）、实盘柜台自动对账。（v1.3：UFT 宿主对比项撤销——宿主即 HFT，见 §1.6。）

### 排期原则
- P0 的五项**不与 alpha 灰度耦合**（灰度前置项只有 P0-1 + UI-1 alpha 面板）；
- P1/P2 每项独立可回滚，生产发布仍走"rsync → 全量 → ctest → golden → scp .new 校验 → 备份 → 分步 SSH 部署"流程；
- 任何一项遇生产事故优先级让位（事故复盘沉淀进对应 analysis 文档，如 12-04 三连）。

---

## 5. 与既有在册工作的衔接映射（避免双轨）

| 在册条目 | 出处 | 本方案承接 |
|---|---|---|
| unknown-live 可观测性 / 撤单三分账 / 显式 reconcile | multilayer-order-fix-plan §4.1-4.3 | **P0-3**（一次性收口） |
| alpha 信号重标定 | multilayer §4.4 + alpha-dimension §9-P4 | **P0-1（前置）+ P2-标定闭环** |
| 可平量即预留(50)根治 / presumed-dead sweep | live-pressure-review ②③ | **P1-HedgeExecuteUnit** |
| SLOW/Stress 出热路径、hot_params schema 去 wgt | comprehensive-review P1×2 | P1（schema 去 wgt 随 P0-4 一并做） |
| vega shift 迁 vol 空间 | comprehensive-review | **已由 12-04 alpha 重构关闭** |
| GARCH A/B（C1）/ 分钟 bar（C7） | outstanding-items | **P1-bar 层** |
| feedPanic 升级（C4）/ panic 链扩展（C5）/ severity 前端（C6） | outstanding-items | **P1-IRiskSource 注册链** |
| panic_backoff 参数化（C8） | outstanding-items | P1-ParamRegistry 迁出时顺带 |
| alpha 运行时归因（C9） | outstanding-items | P2-标定闭环 |
| OpenMP（C10） | outstanding-items | 维持关闭（决策不变） |
| 重启后 alpha EMA 无 warmup/持久化 | live-multilayer §5-6 | **P2-checkpoint** |
| AtmSig setAtmSig 无调用者 | live-multilayer | **已由 8890a70c 关闭** |
| quantbox 借鉴线（GVV 四小修、扫描器调优、sticky/depth） | roadmap-quantbox 2026-11-19 | 独立线继续，本方案不重复 |
| UI 迁移 v2.1 P1-P3 三期 | ui-migration-design §11（已全部交付） | **后续演进由本方案 §2.11 接续**（不再是独立线） |
| severity 前端展示（C6） | outstanding-items C6 | **P1-IRiskSource + UI-1** |
| tsc -b 陷阱（裸 tsc --noEmit 恒 rc=0） | AGENTS.md / 11-22 事故 | **P0-5 构建门禁** |
| unknown-live / 撤单三分账的 UI 展示面 | multilayer §4.1-4.2 | **P0-3 + UI-1** |
| `reconcile_journals.py`（UFT 侧日志 grep 对账，11-17 起 MISMATCH 误报） | 远端 `dist/monitor/` cron 生态 | **P0-3 结构化 journal 替代**（误报证据即立项理由） |
| `channel_watchdog.sh`/`wt_restart.sh`/`convert_trades.py`（仅覆盖 UFT dist） | 远端 `dist/monitor/` cron 生态 | **P0-6 复制到 WtRunnerOption**（脚本带 DIST 参数即可复用） |
| `_limitsBreached` 不进 panic 链（注释过时） | live-pressure-review ⑫ | **P1-IRiskSource 限位行动语义拍板**（§7-1 夜盘再证实） |


---

## 6. 风险与守护措施

| 风险 | 守护 |
|---|---|
| 分解搬迁引入行为回归 | golden diff 逐步骤门禁 + 每步独立 commit 可回退 |
| 生产窗口叠加改动 | 每期最多一个 `.so` 语义变更点；P0 各项互不依赖可分批上 |
| 测试二进制 ABI 假阴性 | 全期执行"公共头改动 → 全量重编 → ctest"纪律（AGENTS.md） |
| 框架升级冲突 | 借鉴的是模式不是代码；唯一直接复用（WTSDataFactory 重采样逻辑）以源码内联吸收并注明出处，不建立对框架内部的运行时依赖 |
| **UI 写命令链路是唯一人工干预入口**（PANIC/STOP/ORDER/SETPARAM） | readonly 硬闸 + token + 确认流三重闸维持不动；UI 侧任何改动（UI-2/4/5/6）不得触碰命令翻译层语义，只动传输与展示；命令审计日志为发布 checklist 常设核对项 |
| **UI 面板扩张引入 worker 开销**（alpha/predictor/unknown-live 进快照） | 快照字段从既有诊断缓存读取（AlphaDiag/DirPredictor 限频日志数据同源），worker 侧只做字段拼装，快照体积增量 <5KB；1Hz 节流不变 |
| 方案本身过时 | 每期开期时以当时生产复盘为准修订优先级（本文件是活文档） |

---

## 7. 实况校验与证据（v1.2，2026-12-04 夜盘，SimNow 远端测试环境）

> 环境：`ubuntu@129.211.5.54:/home/ubuntu/projects/wondertrader/dist/WtRunnerOption/`，
> 当前进程 PID 2525747（21:21:52 启动，夜盘；.so md5 `0a4af5f1…` 与 14:33 部署一致——
> 新版 .so 当天经历第二次重启，行为复现一致）。cu 夜盘 21:00–01:00，交易日 20261207。

**§7-0 架构行为复现（正向证据）**：21:21:52 重启后三条 alpha 架构日志与 14:33 首启逐字一致
（`Alpha mode: signals (caps 0/0/0)`、`alpha is OFF`、`No predictor … slot stays empty`）；
夜盘 AlphaDiag 持续 `mode=signals alpha=0`。**显式架构跨重启稳定，P0-1 前置条件不因此新增**。

**§7-1 限位 breach 是"仅告警"语义，行动语义待拍板**：`RiskLimitsEx GREEKS/DAILYLOSS BREACH`
全天多触发（09:00:34 首次 max_loss_per_day -116,950/-100,000；夜盘 max_vega -10,781/10,000
与 max_loss_per_day -121,230/-100,000），策略全程 `Normal/enabled=True` 持续报价。源码核实
`_limitsBreached` 闩只消费于 margin 闩（`HftOptionStrategy.cpp:5013`）/告警/UI（`:6262`），
不进 panic 链——live-pressure-review ⑫ 在案（注释 `:4546` 已过时）。**这不是缺陷是未决**：
SimNow 遗留库存（A1/A3，cu2701 ITM put 空 210+）造成的超限是慢性常态，若在实盘沿用
"仅告警"语义等于没有日亏限额。P1 IRiskSource 必须带行动语义拍板（告警/停增险/分级）。

**§7-2 PositionGuard fill 竞态短禁停（自愈正确、可观测性缺失）**：22:22:21 `cu2701.C.94000`
成交 1 手 → 持仓快照在途，22:22:23-24 guard 观测 internal -2/-3 vs broker -8/-9（diff=6）
→ **全局 TRADING DISABLED**，22:22:28 下一轮持仓查询到齐后 `discrepancy resolved` 复启。
行为评估：fail-safe 方向正确（5 秒自愈、无误停残留在册）；两个改进点——① 竞态窗内的
discrepancy 应有"宽限一轮再禁停"选项（设计决策，全局禁停 vs 单码禁停也要拍板）；
② UI 无任何痕迹（新增 PositionGuard 面板，见 UI-1）。

**§7-3 运维守护生态只覆盖 UFT 套利系统，option 侧裸奔**：远端 `dist/monitor/` 已有成熟生态——
`channel_watchdog.sh`（*/2 分钟：settlement-stuck / pipeline-dark / md-down 三签名检测，
**settlement-stuck 正是今晨两次 ~15 分钟 SimNow 结算确认卡死的已知签名**，11-02 已修正过
Parser 日志恒误报问题）、`wt_restart.sh`（cron 08:40/20:40 自动重启 UftRunner）、
`convert_trades.py`（每分钟）、`reconcile_journals.py`（15:10/01:10）。**WtRunnerOption
一个都没有**：21:21:45 旧进程被手动 kill、21:21:52 手动拉起；SimNow 结算卡 8-16 分钟期间
无任何告警。→ P0-6：watchdog/重启脚本带 DIST 参数复用（成本≈0），settlement-stuck 告警
立即可用。

**§7-4 日志 grep 对账的脆弱性实证**：`reconcile.log`（99 行，9-28 起）在 11-17 前后持续
`MISMATCH :: log has no fills but journal has 224 rows (log parsing broken?)` ——
日志文本对账对格式漂移零防御。P0-3 的结构化 journal（jsonl）+ 启动显式对账正是其替代；
option 侧 journal 设计时应吸收此教训：**对账输入必须是自产结构化数据，不是日志**。

**§7-5 撤单竞态仍在产生 CTP 错误回执**：夜盘 2 次
`CTP:报单已全成交或已撤销，不能再撤`（21:45:41、22:00:22）——撤单请求与成交回报竞态，
量小无害但持续存在；归入 P0-3 撤单三分账 + multilayer §4.2 的计数归位。

**§7-6 夜盘报价范围观察（待确认，未定性）**：夜盘仅 202701 在报（3 腿），
202702-2704 `curvesReady=True/fitReady=True` 但 quoting=0；日盘 14:45 为四链全报。
可能原因：夜盘报价范围配置/风险门/到期滚动节奏，**未定性，列入观察**——
若属预期（如夜盘只做近月）应在配置注释中写明，否则是 MarketReadiness 之外的新盲区。

**§7-7 UI middleware 实况（v1.4 更正：在运行且经历实战验证）**：middleware 自 **11-23 14:19**
连续运行至今（11 天，`0.0.0.0:8002` + token 闸生效——无 token 请求实测 403），期间经历
12-04 两次策略重启（14:33/21:21），其 UiBridge 断线重连退避机制实战验证通过。原稿"未在运行"
为未实测的错误推断，已更正。UI-4（守护化）关注点**保留**：middleware 仍是裸进程
（无 systemd/守护、无日志轮转），连续 11 天健康属侥幸而非设计。

**§7-8 CONFIG-AUDIT 死键检测已在 UFT 侧存在**：20:40 重启日志见
`[CONFIG-AUDIT] source=coordinator_ec.yaml UNKNOWN key '…' -- 配了但无读取点（拼错? 死键?）`。
死键检测模式已在另一系统落地且产出真实告警——P0-4 ConfigValidator 扩面与 WTSVariant
静默失败治理与此同源，可参照其白名单机制。

---

## 8. 执行记录

### 8.1 P0-1 三件套（2026-12-04 夜，commit `d2066905`）✅

| 子项 | 实施 | 验证 |
|---|---|---|
| P0-1a flow 时效门 | `alphaEmaReady` 增加 `nowSec - getLastTv() <= stale_sec`（默认 300s，config `stale_sec` 可调）；`EMAFilter::getLastTv()` 新增；五流信号接入，`ctx.time` 与更新时钟同源（OptionTimeService 连续秒） | test_alpha_architecture 新增 5 例（新鲜/过期/边界/默认值/DeltaFlow 通道） |
| P0-1b TimeService 宽窗 | 回绕检测 `(last>23:00 && raw<01:00)` → `(last>20:00 && raw<20:00)`；合法 session 内秒针不会从 >20:00 到 <20:00 而不跨午夜，无误判 | test_enhancements 新增 5 例（23:50→09:00 跨日、01:00→09:00 同日、15:00→21:00、21:00→23:00、23:59→21:30 回退） |
| P0-1c caps 生产武装 | 生产 config 插入 params 级 `alpha: {mode: signals, caps: {vega:5, delta:50, total:60}}`（备份 `config.yaml.bak-20261204-p01c`，YAML 校验通过）；**下次重启生效**，信号全 disabled 期间无运行时影响 | 启动日志待下次重启确认 `caps price vega=5 delta=50 total=60` |

**P0-1d（执行中发现的既有回归，一并修复）**：`session_end` 置 Disabled 后，次日 `session_begin`
的 `Disabled→Recovering` 被 arbiter 白名单（仅 `channel_ready`）拒绝——连续多日运行（回放、
或跨 01:00 收盘不重启跑到 09:00 日盘的实盘）**永久卡死 Disabled**。修复：arbiter 增加进入
原因维度，仅 `session_end` 进入的 Disabled 可在 `session_begin` 恢复（`hotcmd_stop`/
`channel_lost` 跨 session 持续）。该回归自 11-20 arbiter 引入即存在，实盘每日重启恰好掩盖。
测试：arbiter 矩阵新增 4 例。**生产含义：本修复前，若进程跨 01:00 夜盘收盘连续运行至 09:00
日盘，日盘将整日 Disabled——当前靠每日重启规避，修复后连续运行安全。**

### 8.2 golden 门禁现状（P0-7）✅ 已修复（2026-12-05，commit `c4187a3d`）

- 基线 `golden/default.golden` 写于 **11-13**，此后 `GOLDEN=1` 从未运行（12-04 执行 P0-1 时
  首次重跑即失败）。
- 失败签名：**基线 4 天的 session stop/resume 与 close flatten 行全部缺失**（纯移除、无新增）。
- **三个叠加根因（全部修复，无需重建基线）**：
  1. **B4 stale-skip 跨午夜失效**（11-19 `05464458` 引入）：`_b4LastCurSec` 用裸秒-of-day
     比较，首次跨午夜后所有 curSec<86399 的 timer 被误判陈旧跳过，B4 调度永久死亡——
     基线（11-13）早于该引入故含跨午夜 stop。修复：回绕感知（>20:00→<20:00 为前进）。
  2. **状态机跨日卡死**（11-20 arbiter 引入）：见 §8.1 P0-1d，commit `d2066905`。
  3. **回测退出竞态**：`WtBtRunner` 可执行 main 直接 `replayer.run()` 后退出，mocker
     `new` 后从不 delete → 策略不析构 → AEP 队列不排空，且 logger 停止先于静态析构，
     drain 期日志全丢，末日 session 行随积压非确定性丢失。修复：`IDataSink` 补虚析构，
     main 在 `replayer.run()` 后、logger 停止前 `delete mocker`（commit `c4187a3d`）。
- **验证**：三个 golden 配置（default/scan_norand/ui）全部与 11-13 基线一致
  （59 行：17 stops/16 resumes/8 armed）；ctest 13/13。**基线无需重建**——中间提交的
  结构行为差异全部是 bug，修复后回到基线。
- **遗留（非门禁问题）**：回放喂价洪峰（~44K ticks/s）下 worker 积压仍在（墙钟 p95~2s/批），
  只影响回放耗时，不影响仿真时间正确性（FIFO + 载荷时钟）；生产实时喂价 p99=77us 无此问题。
  如需加速回放可另行评估喂价 pacing，不列入 P0。

### 8.3 P0-4 配置校验扩面（2026-12-05，commit `2424ca90`）✅

| 子项 | 实施 | 验证 |
|---|---|---|
| parseAlphaMode 大小写 | `alphaModeIequals`（可移植，避开 strcasecmp/_stricmp 平台分裂）；混合写法（"Signals"/"oFF"）不再被静默当成 junk→off | test_alpha_architecture 补 4 例（混合大小写/前缀拒绝） |
| alpha/predictor schema | 根 schema 补 `alpha`/`predictor`；子 schema 补 `alpha{mode,caps,wgt_*}`、`alpha.caps{vega/delta/total_max_price}`、`predictor.underlying_direction{enable,type,params}` 及 ema_slope 全参数键——否则 12-04 新加的显式 alpha 配置被 validator 自己报 UNKNOWN | 生产 config（含 12-04 caps 段）不再触发 UNKNOWN |
| validateSignals 参数白名单 | signals 段此前是 dynamic 跳过段，信号参数拼写错误（kappp→kappa）被静默忽略跑默认值（WTSVariant 静默失败类）；新增 6 类 alpha 信号 + 2 类 risk 信号的参数白名单，未知参数/类型启动即 WARN；init 中于 validateStructure/validate 后调用 | ctest 13/13；golden(default) 通过；回放 init 路径 validator 正常 |

### 8.4 P0-6 运维守护接入（2026-12-05）✅ watchdog / ⏳ 自动重启待拍板

- **`channel_watchdog_option.sh`**（新建，已装 cron `*/2 * * * 1-5`）：复用 UFT
  `channel_watchdog.sh` 框架，适配期权 MM——①settlement-stuck（两签名均已确认存在于
  option Runner 日志，解析实测正确：21:21:52 查询→21:21:56 ready 不误报）；
  ②pipeline-dark（Runner 日志沉默>300s）。**md-down 无需适配**：期权 MM 的 timer 由
  on_tick 驱动，无 tick→无 timer→无 batch→Runner 日志沉默，pipeline-dark 天然覆盖
  行情中断（UFT 的 bilateral_stats 心跳是 MdSpi 专属）。告警写
  `Logs/channel_watchdog_option.log` + MonSvr 面板 + syslog，10min 去重，不自动重启。
- **`wt_restart_option.sh`**（已备妥，**未装 cron**）：照抄 wt_restart.sh，适配
  WtRunner 进程名 + `LD_LIBRARY_PATH=./hft` 启动纪律。**自动重启时机待用户拍板**：
  SimNow 结算确认固有 ~8-16min，若 20:50 重启则 ~21:05 就绪（夜盘 21:00 开盘晚 5min）；
  建议 08:40/20:40（与 UFT 重启同刻，开盘前就绪）。自动重启会中断在途报价，
  属生产破坏性操作，需用户确认时机后再装 cron。

### 8.5 P0-2 日志动态分类（2026-12-05，commit `abb7055b`）✅

- 机制澄清：`log_by_cat("strategy")` 实际落 root logger（Runner 日志）——strategy 是
  dyn_pattern 而非预创建 logger。346 处调用按子系统改类别名：om_quote(84)/om_fit(74)/
  om_signal(23)/om_risk(30)/om_hedge(4)/om_cmd(46)/om_recovery(85)；HftOptionStrategy.cpp
  167 处按函数区间分类，组件文件按文件映射。
- logcfg：生产加 7 个 om_* 顶级 logger（全 debug 保持现状，各写 om_<cat>_<date>.log），
  操作员可按类别调级别；类别未配置时回落 root——回放/金标 logcfg 未加 om_*，行为不变。
- watchdog 联动：option pipeline-dark 改为检查 Runner+om_* 最新 mtime（心跳移到
  om_recovery 后 Runner 可能沉默，兼容旧版 .so）。
- 验证：ctest 13/13；golden default+scan_norand 通过。
- ⚠ 过程教训：分类编辑 initially 在 ~/wt_src 镜像做，被构建命令的 rsync /mnt/d→~/wt_src
  冲掉，发现后改在 /mnt/d 重做——**编辑必须在 git 仓库 /mnt/d 进行**。

### 8.6 P0-3 订单对账 journal（2026-12-05，commit `913a7f05`）✅

- `OrderJournal`（新）：追加式 journals/ORDERS_<tdate>.jsonl，issued/fill/done/rejected
  四类事件；loadReconcile 重建 expected-live + allIssued（区分 purge 后 late 事件与真
  unknown）。
- 策略接线：session begin 开 journal + 加载上进程对账视图；registerIssuedOrderIds 仅新
  注册记 issued；fill/done/rejected 挂接并核销 expected-live；cbs.on_order 入口做
  unknown-live 检测（survivor 核销 INFO / unknown WARN 去重）；counter 入 snapshot
  risk.reconcile{expectedLive,knownSurvivor,unknownLive}（前端面板属 UI-1 后续）。
- 撤单计数持久化：既有 restoreCountersFrom 已覆盖（live-pressure ④），不重复造。
- 验证：新增 test_order_journal（7 例），ctest 14/14；golden 通过；回放端到端 day1
  76 事件、reconcile 计算正确。

### 8.7 P0-5 UI 工程门禁（2026-12-05，commit `ca2aced9`）✅

- middleware cmdSeq 统一计数器（原每浏览器固定 cmdSeq:1 撞号 + REST/前端两序列域并存）。
- reducer 抽纯模块 dataReducer.ts（不依赖 socket/window），DataContext 改纯 React 接线
  并 re-export 保持导入点；行为零变化。
- vitest 落地：dataReducer.test.ts 6 例钉住已修 bug（seq 水位/fills 去重键/日翻转/ack
  surfaced），npm test 6/6。
- tsc -b 门禁：package.json typecheck 脚本 + start_ui.sh 头部纪律注释（根 tsconfig 是
  project-references 壳，裸 tsc --noEmit 恒 rc=0——11-22 事故）。

### 8.8 P0 全量闭环（2026-12-05）

| 项 | 状态 | commit |
|---|---|---|
| P0-1 alpha 灰度前置 | ✅ | d2066905 |
| P0-2 日志分类 | ✅ | abb7055b |
| P0-3 对账 journal | ✅ | 913a7f05 |
| P0-4 配置校验 | ✅ | 2424ca90 |
| P0-5 UI 门禁 | ✅ | ca2aced9 |
| P0-6 运维守护 | ✅ watchdog+重启 cron 已装 | 服务器侧 |
| P0-7 golden 门禁 | ✅ | c4187a3d |

### 8.9 P1 推进（2026-12-05，目标驱动阶段）

| 项 | 状态 | commit/证据 |
|---|---|---|
| UI-5 安全加固 | ✅ | c29dbbea（token 清 URL+SameSite/Secure+CORS 收紧，TestClient 6 例） |
| UI-4 部署守护化 | ✅ | ui_middleware_guard.sh（端口判定）+cron */2；清理旧无 pidfile 进程误判 |
| UI-2 协议 schema 守护 | ✅ | 3098bce7（check_protocol_sync.py + npm run check；抓到 reconcile/curvesReady/severity 漂移并补类型） |
| golden 确定性根治 | ✅ | 1351567f（MarketReadiness 族排除 racy BLOCKED 转换行+重建基线，4 连跑确定性）——P0-7 遗留 flakiness |
| §2.4 per-time 归一选项 | ✅ | e052bdaa（per_time_norm 默认关；分笔不变性测试；C7 更正：GARCH 本就 60s 采样无需共享 bar 层） |
| UI-1 可见性面板(P1) | ✅ | 5a48895b（HealthPanel 加 severity/guard/reconcile 行 + ExpirySummary curves 灯 + 快照 guardNotOk/guardTotal；§7-2 PositionGuard 短禁停现可见） |
| golden 基线拷回 | ✅ | 基线 re-baseline 写 ~/wt_src 被 rsync 还原的教训——已拷回 /mnt/d 提交（同 P0-2 教训） |
| §2.6 过滤器热装载 | ✅ 已实现(既有) | QMODES 命令(code,mode)+setQModeOne 接线完整(OptionCommandHandlers.cpp:84)，单码紧急停报(A4 P.84000 场景)可用；任意集合逐码下发即可 |
| §2.10 alert webhook QoS | ✅ | 87dc79af（重试 1 次+失败计数+快照注入 alertWebhook+HealthPanel 行；mock 测试通过）；协议守护抓到 alertWebhook 未白名单并修复(8356e0cc)——守护价值实证 |

**目标驱动阶段小结（2026-12-05）**：本轮完成 8 项（UI-5/UI-4/UI-2/golden确定性/per-time归一/UI-1-P1/§2.6确认/§2.10），全部 ctest 14/14 + golden 三配置 + npm run check 验证。协议守护(UI-2)实证抓到 2 个真漂移(reconcile/curvesReady、alertWebhook)。**剩余均为大型/高风险项**：§3.1 五步分解(god-class)、SLOW/Stress 出热路径(worker 状态耦合)、TelemetryBus 统一序号域、IRiskSource 注册链(**限位行动语义需用户拍板**)、HedgeExecuteUnit(对冲路径走 OptionHedgeCoordinator 多腿+risk-tier+flatten, 非薄包装)、P2 的 MM matcher/alpha 标定/checkpoint/插件版本戳、P3 全部——需专项多轮推进，不宜在长回合尾声仓促动生产关键路径。

### 8.10 §2.8 ABI 版本戳 + §3.1 分解步 1（2026-12-05，目标驱动第二轮）

| 项 | 状态 | commit/证据 |
|---|---|---|
| §2.8 ABI 版本戳 | ✅ | a50c1492（CMake 配置期公共头 SHA256 哈希→PUBLIC 定义编入 .so+测试；AbiVersion.cpp 导出；WtOptionCoreAbiCheck.h 启动自检弱符号；LD_DEBUG 证实真实测试二进制解析到 .so，ctest 14/14 无误中止，独立测试正确跳过） |
| §3.1 分解步 1a 存储 | ✅ | da308777（ParamRegistry 组件抽取：ParamDesc+entries+stamps+replaying+find，30 处引用改经组件） |
| §3.1 分解步 1b 持久化 | ✅ | db00aaad（persist/writeHotParams/persistForSession/replay 迁入 ParamRegistry.cpp，sessionDate/isExpired/setParam 注入） |
| §3.1 分解步 1c 引擎 | ✅ | b526ec9d（appendParamAudit+resetHotParam 迁入，onParamChanged/uiAlert 注入） |

**分解步 1 完成（5a947931）**：setHotParam 路由已迁入（SetParamHooks bundle 注入 7 回调），ParamRegistry 组件现拥有 存储+查找+持久化+审计+PARAMRESET+SETPARAM 全引擎（~500 行迁出 HftOptionStrategy）。hot-param 全套测试 + golden 验证行为等价。applyHotParams（消费者）与 applyParamRangesFromConfig 留策略（后续增量）。

**步 2 进展（f26f49e5，增量 2a）**：ChannelRecoveryController 组件已抽取 channel 回调（channel_ready/channel_lost 恢复编排：状态转换/sweep/OTG 计数重置/guard 重置/OQM 计数恢复），Hooks 注入 13 个策略依赖，编排与日志逐字保留（含 P1-2026-11-19/P0-2026-11-24/④c/L2b 修复语义），ctest 14/14 + golden 验证行为等价。

**步 2 完成（f352bb18，增量 2b）**：session begin/end 处理器（~280 行、~27 操作）已迁入 ChannelRecoveryController——SessionHooks 27 个分组高级回调（clock/journal/state/grid/OTG/guards/analysis/OQM/PnL/orderRegistry/hotParams/duty/readiness/riskSignals/scanners/expSim/attrPub/valWriter/quoteStats/dailyOpen + end 分支全量），onSessionBegin/onSessionEnd 编排方法逐字保留全部修复语义（B07/B20/B20b/P1-5/P0-2026-11-25/P1-audit/L2b）与日志。ctest 14/14 + golden（session 生命周期行为等价）验证。**§3.1 步 2 完成**：ChannelRecoveryController 拥有 channel 回调(2a)+session 编排(2b)。

**步 3 完成（f059b612）**：HedgeController 抽取——checkDeltaHedge（v3 risk-tier bail-out 门 + close-flatten 跨价激进定价 + 多腿再平衡）/resolveDeltaPerLot/disarmCloseFlatten/computeCloseSectionEnds 迁入，Ctx 注入配置/数据/回写回调，coord 注入 _hedgeCoord。reducingChannelFailed/noteReducing* 属 IRiskSource 域留策略。ctest 14/14（含 test_hedge_coordinator）+ golden 验证。

**步 4 完成（c2270985）**：SignalHost 抽取——setupSignals（config 驱动信号加载 + strict 降级）/setupPredictor（组件拥有预测器）/onUnderlyingTick/publishForecast 迁入，_dirPredictor 成员迁入组件。ctest 14/14 + golden 验证。

**步 5 进展（增量范式）**：on_batch_complete 是策略心脏（~510 行、~40 操作核心报价管线），全量抽取是多日高风险重构，故按增量范式建立 QuotePipelineHost 逐块抽出：
- 5a（073d76bd）：combo 订单超时扫描+生命周期修剪 → manageComboTimeouts。
- 5b（e8d9f837）：analysis sidecar 记录（vol 序列+组合希腊/PnL）→ recordAnalysis。
- 5c（7e393381）：qstream 捕获（期权簿+期货簿）→ recordQstream。
每增量 ctest 14/14 + golden 验证。已抽出 6 块：5a combo 超时、5b analysis 记录、5c qstream 记录、5d PnL/marking 融合循环（markAndComputePnl）、5e PnL 链诊断+PnlLimit 喂入（pnlChainDiag/feedPnlLimitSignal）、5f 恐慌传播（propagatePanic，v4.1 MARKET 冲击电平触发自动恢复语义逐字保留）。已抽出 11 块：5a combo 超时、5b analysis 记录、5c qstream 记录、5d PnL/marking 融合循环、5e PnL 链诊断+PnlLimit 喂入、5f 恐慌传播、5g computeValues 编排（runComputeValues）、5h market freshness 门（applyMarketFreshnessGate）、5i position 同步（syncPositions）、5j 风险检查编排（runRiskChecks）、5k GARCH blend（runGarchBlend）。每增量 ctest 14/14 + golden 验证。5l（8cb1a20e）收尾：属性发布/predEvaluator/valWriter/triggerEngine/CTG drain 全部迁入。**§3.1 步 5 完成**——QuotePipelineHost 共抽出 12 块（492 行），on_batch_complete 从 ~510 行降至 ~357 行（委托块本身占行，净减 ~150；逻辑已组件化可测）。剩余仅已组件化块（UI 命令/热参数/异步拟合压力）与策略专属的批指标/UI 快照尾/reducing alert/OQM dump。

**§2.3 PnL 状态 checkpoint（afbc2849）**：PnlTracker 新增 Checkpoint{realizedPnl,position,costBasis,turnover,fillsz}+checkpointState/restoreState（position 从 checkpoint 恢复并标记 _pnlInited 防柜台快照抹掉）；PnlCheckpoint 组件（rapidjson 序列化到 generated/pnl_checkpoint_<tdate>.json）；策略周期 checkpoint（300s）+ session begin restore——解决日亏限额跨重启丢失盘前亏损（12-04 事故族）。test_pnl_checkpoint（round-trip/restore/缺文件）+ ctest 14/14 + golden 验证。后续：GARCH/alpha EMA checkpoint、PositionBook 交叉校验。

**回测端到端复查（2026-12-05 晚，用户要求"回测试一下"）抓两真 bug（ab3aa813，已重新部署 5df664a31b00）**：
1. **ListedStrikeFinder 从未接线**（生产+回放同病）：策略 `_optionCodes` 是 WT std 点分格式（`SHFE.cu2607.C.110000`），parseRawOptionCode 只认原始格式（`cu2607C100000`）——全部解析失败静默跳过（单测只覆盖 raw 格式故未抓到，教训：**组件测试要覆盖调用方真实数据形态**）。修复：解析前剥离 `.` + dot 格式测试用例。回放验证 `wired: exp=202607 strikes=28`；生产验证 `wired: exp=202701 strikes=21`（ag2701）；golden 双配置不变（回放行为等价）。
2. **PnL checkpoint 目录静默失败**：回放 dist 无 `generated/` 目录，write 打开失败无日志——write 自动 create_directories + 失败 WARN（GARCH 同款）。回放验证 4 日 checkpoint 落盘（57 合约序列化正确）。
另澄清：default 回放成交 11→0 为 error_rate=100 墙钟 RNG 噪声（norand error_rate=0 基线本零成交，golden 不钉 fills——符合设计，非回归）。

**生产部署执行（2026-12-05 16:02，用户拍板）**：按 §4 发布流程完成——本地门禁（构建 0 error + ctest 14/14 + golden 双配置）→ scp .new + md5 校验（cc201a0c1232）→ 备份（bak-20261205-predeploy/p0p1）→ 官方 wt_restart_option.sh 重启（脚本首跑验证通过，防重复实例逻辑正常）。**P0 全部改动 + P1/P2 已提交改动现已在生产运行**（进程 PID 2797310）。验证：om_* 七类分类日志文件生成（Logs/Strategy/om_*_2026-12-05.log）✅；caps 武装日志 `Alpha mode: signals (caps price vega=5 delta=50 total=60)` ✅；watchdog 告警路径隔离 fixture 实测触发（SETTLEMENT-STUCK + PIPELINE-DARK 双签名，DoD 满足）✅。**部署中发现并修复 P0-1c 配置嵌套 bug**：alpha/caps 块原插在 params 顶层而代码读 `pricer.alpha.caps`（`HftOptionStrategy.cpp:1493 pCfg = cfgPtr_->get("pricer")`）——caps 从未真正武装（.so 未部署掩盖；已迁至 pricer 下并 YAML 校验通过，备份 config.yaml.bak-20261205-capsfix）。待周一验证：journal 文件生成（session begin 触发）+ 重启 cron 首跑日志（12-07 08:40）。

**§1.3 IRiskSource 注册链（b8a25192，限位告警-only，用户拍板 2026-12-05）**：RiskSourceRegistry 组件——源=既有状态只读者（StateFedRiskSource 外部喂入 / PanicLatchRiskSource 读 TradingState），注册链绝不写 arbiter（单写者不变量保留）、绝不自行 gate 交易；新增源=实现 IRiskSource+注册（§2.5 零策略改动验收达成）。**告警-only 限位语义**：RiskLimitsEx breach → episode 起始 alert（level 2，log+pushUiAlert）+ cooldown 300s 再告警（riskLimits.realert_sec 可调）+ 清除通知——与 12-04 实证现状一致（breach 不进 panic 链），组织化+可观测化。聚合 severity=max（限位比值， panic 1.0 地板， guard 1.0）——panic 期面板 severity≥1 告警（C6 语义补全）；快照 risk.riskSources 数组 + HealthPanel 最坏源行。test_risk_source_registry（聚合/breach 告警节律/panic 地板/arbiter 未动）+ ctest 14/14 + npm check + vitest 8/8 + golden。已随部署上线。

**SLOW 选项 b 测量关闭（2026-12-05，不做全异步重构）**：临时插桩实测 4 日 cu 回放 SLOW 计算墙钟——p50=184μs、p90=308μs、max=1.02ms（含冷启动），15s 节奏下占空比 ~0.001%。方案针对的 20-70ms p90 尖峰来自同步拟合+Stress，二者已异步（AsyncVolFitter 生产默认 "async" 模式 `enable_fitter=false` + AsyncStress/SingleFlightTaskRunner 全接线）；剩余 SLOW 同步段（~200 期权 computeValue/distort/ourMarkets/IV/decayGreeks）实测亚毫秒。全异步化（快照进出+读写集拆解）为省 0.2ms/15s 引入定价路径重构风险——**测量否决，选项 b 关闭**；选项 a（underlying-driven 调度）保留默认关。

**§2.10 落点 A·TelemetryBus 统一序号域（6edd5028）**：TelemetryBus 组件（进程级原子全局序号跨出口全序 + 每通道水位{seq,wallMs,count}）；五出口接线（UiBridge eventSeq 旁打 busSeq 下发 / AnalysisRecorder.flush / OptionValueWriter.writeValues / AttributePublisher.publish 注册水位，pushUiAlert 经 UiBridge 覆盖）；快照 perf 段 telemetry 数组 + HealthPanel 每通道新鲜度行（>120s 告警）——unknown-live 可观测（某通道 age 增长而他通道推进即定位卡住的出口）。设计约束：各通道自有间隙检测不被污染（eventSeq 语义保留）、文件通道只注册水位不改 CSV（全量重写文件行级 seq 无意义）。test_telemetry_bus（全序/水位/枚举）+ ctest 14/14 + npm run check + tsc -b + vitest 8/8 + golden 验证。

**§1.5 后续·回放改单往返延迟模型（0d6d57a2，§1.5 全部关闭）**：HftMocker（期权 MM 回放路径）+MatchEngine（执行器回测路径）双路 `order_latency_ms` 门——下单盖 unix-ms 时间戳，撮合前跳过未达延迟的订单（on_order 确认仍即时）；默认 0=legacy 全既有回测零变化。验证：ctest 14/14 + golden 双配置基线一致 + 功能验证（2000ms 门使首笔成交 21:05:49→21:06:43 且成交集变化，端到端生效）。MM 回测保真度可按需开启（如 order_latency_ms=500 模拟柜台往返）。

**P3·跨市场 finder 泛化（94b49312）**：ListedStrikeFinder 数据驱动行权价网格（从发现合约解析，构造即真值，免疫规则变更/新挂牌，全交易所通用）+ parseRawOptionCode（SHFE/DCE/INE/GFEX/CFFEX 4 位月，CZCE 3 位月跳过）；wireStrikeFinders 泛化——CFFEX/DCE 保留规则 finder，其余交易所按到期月构建（≥2 档才接线），SHFE cu 冷启动 refPrice 吸附确定性。测试最近档/区间/解析/退化 + ctest 14/14 + golden。

**P3·实盘对账（4b5677a9，关闭）**：三层对账体系核查——订单级（P0-3 journal reconcile）+持仓级（PositionGuard internal-vs-broker tolerance/clamp/disable 已全接线喂入）+重启级（§2.3 checkpoint 交叉校验）均在；唯一缺口 PositionGuard::setDiscrepancyCallback 生产未接线（分叉只进 om_risk 日志）——wirePositionGuardAlert 三处创建点统一接 discrepancy→om_recovery ERROR+pushUiAlert(level 2) UI 告警。ctest 14/14 + golden。**P3 仅剩多策略实例（方案明确'只登记不实施'）。**

**§1.2 后续·min_impact/expiry_flatten ExecuteUnit（c7866e48）**：HedgeContext{hedgeSpreadBps,secondsToExpiry}（<0=未知，纯值保持 decide 无副作用）+ decide() 默认参扩展（既有单元忽略）；MinImpact（spread≥15bps 不发/≥5bps 缩量 0.5/未知退化基决策）与 ExpiryFlatten（到期窗口 300s 内绕阈值全量对冲防 delta 过到期钉住，窗外退化）两单元组合基元注册工厂；coordinator setSpreadFn/setExpiryFn + buildHedgeContext 两调用点填充；策略接线 spread=(ask-bid)/mid bps、expiry=前月 expiredate+daysFromCivilDate 到到期日 15:00 连续秒（夜盘≥20:00 归当日交易日）；delta_hedge.execute_unit 配置四选一（默认 delta_threshold 零行为变化）。测试四档 spread/窗内外/未知退化/上下文传递 + ctest 14/14 + golden。§1.2 剩余：inventory/vega 减仓（期权腿交易，不属期货对冲接口域，归 Scanner/组合层）。

**§2.7 后续·ema_slope 参数 grid 标定（2026-12-05）**：标定工具 `test_ema_slope_calibration`（数据依赖型非 pass/fail ctest，EMA_CALIB_CSV 驱动）+ 报告 `analysis/ema-slope-calibration-report-20261205.md`（含完整 CSV）——cu2607 四日 185,355 ticks（DSB action_time 缺失按 SHFE 500ms/tick 合成时间戳），27 组参数网格经 §2.7 PredictionEvaluator 评分：命中率 55.1%~58.2% 稳定高于随机基线（方向边缘真实），fast_sec=40 双优（58%/74% 覆盖），max_abs_bps 只影响 MAE 不影响方向，MAE>预测幅度证实**边缘在方向不在幅度**（AtmSig 应用方向+小固定偏斜）。灰度推荐 fast=40/conf=0.6/cap=3bps + 实盘门（命中率≥53% 放大、<51% 两日回退 cap=0）。

**UI-7 快照增量订阅评估（2026-12-05，已关闭）**：实测+文档数据评估（`analysis/ui7-snapshot-subscription-evaluation-20261205.md`）——交易时段快照 ~69KB×1Hz≈552kbps、行限 4MB 余量 58×，且"快照低频全量+事件高频增量"既有架构已实质分层。**结论：当前单品种 4-5 链规模不需要增量订阅**；触发阈值（多品种>500KB / >5Hz / 弱网 / 余量<10×）达成时按报告推荐设计（订阅裁剪/快照分层）启动。

**§1.5 MM 保真指标（2258e494）**：MmMetrics 旁挂组件（非改框架）——onFill 记录 fill+fill 时 mid 即时算 fill quality（sign×(mid-px)/mid bps），onMid 按 5s/30s horizon 解析 markout（sign×(mid_now-mid_fill)/mid_fill bps，正=有利/负=adverse selection）；快照加 mmFillCount/mmMarkout5sBps/mmMarkout30sBps/mmFillQualityBps（前端同步）——alpha 标定报告与 AtmSig 灰度门读取。test_mm_metrics（价内/ adverse/对称/剪枝）+ ctest 14/14 + npm run check + golden 验证。后续：改单往返延迟模型接入回放驱动器（更大专项）。

**§2.7 alpha 标定闭环（c95ebd7c，AtmSig 灰度前置）**：独立 _dirPredEvaluator 专评估 DirectionPredictor forecast（与 naive/scanner 喂入分离，指标干净）；SignalHost::publishForecast 喂 onPrediction(underlying×(1+bps×1e-4), horizon)，tick 喂 onRealized，60s 校准报告；快照加 dirPredResolved/dirPredHitRate/dirPredMae（前端同步）——AtmSig 灰度门读这些指标。test_dir_pred_calibration（方向命中/MAE/hitRate）+ ctest 14/14 + npm run check + golden 验证。后续：ema_slope 参数 grid 回放标定报告（灰度上线前专项）。

**§2.3 后续·GARCH-lite checkpoint（c2799b5a）**：GarchLiteEstimator 新增 Checkpoint{var,annVol,samples,lastPrice,lastSampleTs}+checkpointState/restoreState（config 不恢复仅状态）；策略 300s checkpoint + session begin restore——同日重启 GARCH vol 锚免冷启动（复用 PnlCheckpoint 模式）。test_garch_checkpoint（restore 即出 vol+递归继续）+ ctest 14/14 + golden 验证。注：GARCH 生产 garch_weight=0，本 checkpoint 为启用后重启连续性兜底。§2.3 剩余：alpha EMA checkpoint（信号未启用，moot）、PositionBook 交叉校验。

**§1.2 后续·TwapHedgeExecuteUnit（89f54bec）**：时间切片对冲算法——每次决策只对当前 excess 的 sliceFraction（默认 0.25）下单，完整对冲经 coordinator 重复调用（冷却间隔）时间切片完成，降低市场冲击；无状态设计。工厂注册 "twap"，setExecuteUnit 即切换。test_hedge_coordinator 新增 TWAP 用例（1500delta→3 lots vs 全量 5 lots 明确区分）+ 工厂解析，ctest 14/14 + golden 验证。后续：min-impact/flatten/减仓 ExecuteUnit。

**SLOW/Stress 出热路径·选项 a（ebaf8550）**：underlying-driven SLOW 调度（config `slow_compute_underlying_driven`+`slow_compute_move_threshold`，默认关=固定 timer 行为不变）——移动市中 SLOW 在底层移动超阈值时也触发（vol 重拟合更及时），interval 兜底；FAST 已处理逐笔衰减，SLOW 独特成本是 computeImpliedValues(IV 反解)+曲线重拟合。OptionConfigLoader/setupPricer/validator 全链路。ctest 14/14 + golden 验证。**选项 b（SLOW 异步化到 SingleFlightTaskRunner 后台线程，真正消除 p90 尖峰）是更大定价路径重构（快照+版本化发布+theo 值验证），为后续专项；生产启用选项 a 前需回放标定阈值。**

**§2.10 TelemetryBus 事件域 QoS（c0b04583，首个增量）**：UiEventFrame 加 eventSeq 单调每事件序号（区别于批计数 seq——同批多事件共享 seq 无法暴露丢失），UiBridge pushEvent 打戳，FIFO 溢出丢事件即形成 eventSeq 间隙；encodeEvent 下发 + 快照 perf 带水位；前端 reducer trackEventSeq 间隙检测（跳变>1 累积 eventGapCount，重复/乱序不误报）+ HealthPanel 'event gaps' 行。vitest 8/8（含 2 新用例）+ npm run check + ctest 14/14 + golden 验证。后续：5 通道统一接入同一序号域（更大重构）。

**§1.2 HedgeExecuteUnit 工厂化（a8634e5e，核心完成）**：IHedgeExecuteUnit 接口（decide 纯决策）+ DeltaHedgeExecuteUnit 首实现（包装既有 DeltaHedgeExecutor）+ 工厂；OptionHedgeCoordinator 持有接口（setExecuteUnit 可换），两处 decide 改经接口——协调器管 WHEN、算法单元管 WHAT。ctest 14/14（含 test_hedge_coordinator）+ golden 验证。后续：TWAP/min-impact/flatten/减仓 ExecuteUnit 经同一工厂注册（新特性专项）。

**§3.1 分解全部 5 步完成**：ParamRegistry(步1) + ChannelRecoveryController(步2) + HedgeController(步3) + SignalHost(步4) + QuotePipelineHost(步5) 五组件从 6454 行 god-class 迁出 ~2000 行，HftOptionStrategy 降至 5964 行。每增量 ctest 14/14 + golden 验证行为等价。

**步 2b（session 处理器）规模评估（诚实）**：session begin/end 处理器（:3326-3530+，~200 行）触及 ~25 个子系统（timeService/order journal/setState/grid/ExpiryLifecycle/OTG/guards/backoff/analysisRecorder/PnL trackers/positionBook/orderRegistry/hotParams/duty/AEP/readiness/riskSignals/scanners/expSim/attrPub/valWriter/quoteStats/dailyOpen + end 分支），是分解中最大单块，需 ~25 回调注入。session 边界行为（PnL 重置/计数恢复/readiness 门）生产关键，宜以独立专项谨慎推进（非长回合尾声）。

**步 2（ChannelRecovery）复杂度评估（诚实）**：远比 ParamRegistry 纠缠——channel 回调（:3694-3761）触及 _tstate/_positionBook/setState/stra_cancel_all sweep/_channelDown/_otg->onChannelReady/_positionGuards/_forbiddenBackoff/_oqmCountersRestored，加上 session 处理器与 recovery_first_underlying_tick 状态机（:2033-2051），全部深植生产关键恢复/报价门路径。抽取需 10+ 回调且风险高（恢复流程是 12-04 事故修复的核心路径），宜以独立专项谨慎推进（非长回合尾声）。

**P1 剩余（大型/需专注）**：§3.1 分解(ParamRegistry/ChannelRecovery/Hedge/SignalHost/QuotePipelineHost 五步)、SLOW/Stress 出热路径(20-70ms p90 尖峰, 需快照化后台化)、TelemetryBus+事件QoS、IRiskSource 注册链(含限位行动语义拍板——**需用户决策**)、HedgeExecuteUnit 工厂化。
**P2/P3**：MM 保真 matcher、alpha 标定闭环+AtmSig 灰度、UI-1 alpha 面板、checkpoint、插件版本戳、分解步 4-5、UI-7、多策略、跨市场 finder、实盘对账。

**待部署**（明天）：新 .so 含 P0-1/P0-2/P0-3/P0-4/P0-7 全部代码改动 + 已武装 caps
config + 已分类 logcfg；部署后验证：启动日志 caps 值、om_* 分类日志文件生成、
journal 文件生成、watchdog 无误报。

---

*调研底账：框架模式盘点（WtCore/WtUftCore/WtBtCore/WtDtCore/Share/Runner/插件体系，2026-12-04 会话内完成）+ WtOptionCore 现状底账（43,178 行 / 100 头文件 / 76 源文件（含 tests/，实测 find+wc）、13 个 add_test、54 文档、在册债务全量梳理）。文中行号以 2026-12-04 master（1330ca85）为准。*
