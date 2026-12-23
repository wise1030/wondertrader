# WtOptionCore — WonderTrader 期权做市引擎

WtOptionCore 是 WonderTrader 量化交易平台下的**期权做市引擎**，从 quantbox/optiontrader（longbeach 框架）迁移而来。以 C++17 共享库（`libWtOptionCore.so`）形式被 WtRunner/WtBtRunner 以 HFT 策略工厂插件动态加载，实现完整期权做市管线：

**行情接入 → 异步事件处理 → 3 级合约网格 → 平价合成远期 + Black76 反推 IV → GVV 波动率曲面拟合 → 组合 Greeks 风控 → 双边报价/对冲执行 → PnL 跟踪**，并附带 9 类套利/做市扫描器与一整套回测验证工具链。

支持三种期权业务场景：

| 场景 | 交易所 | 定价标的 | 对冲标的 |
|------|--------|---------|---------|
| 商品期货期权 | SHFE / DCE / INE | 对应月份期货 | 同一期货合约 |
| 郑州商品期权 | CZCE | C/P 双品种自动发现（如 SRC+SRP） | 对应期货 |
| 股指期权 | CFFEX IO/MO/HO | 现货指数（不可交易） | 股指期货（分月对冲） |

> **当前状态（2026-12-13）**：已在生产环境（`129.211.5.54` `WtRunnerOption`）全量上线运行。
> 近期主线：**配置组合治理与单一 schema 权威**（`ComponentSchemas.h` + `ConfigValidator`，启动 0 unknown）→ **报价风控与义务合规**（shift ±halfSpread 钳制、三道交叉撤单、市场就绪 `isPriced` 门、自有标的 fail-closed）→ **源码级全面审计与止血加固**（4 个 P0：压力 vega ×100、纯日盘跨日时钟、`FUTQMODE off` 撤单、期货单笔 `max_qsize`；S0-4 组合单残腿自动平仓；S0-9 静止批次 TTL 与受限发送失败重试；信号作用域批缓存 + 健康门 N1–N4）。
> **验证基线**：Linux 原生 ext4 Release 构建，CTest **27/27**，`default` / `scan_norand` golden 结构基线逐字匹配，`aepInline` 回测双跑成交集逐字节一致，前端 `tsc -b` + vitest 20/20 + 协议同步 0 漂移。
> **配套文档**：策略配置详解见 [`docs/OPTION_CONFIG_GUIDE.md`](../../docs/OPTION_CONFIG_GUIDE.md)；生产发布/回滚/巡检/排障见 [`docs/OPTION_OPS_MANUAL.md`](../../docs/OPTION_OPS_MANUAL.md)；UI 操作见 [`ui/optiontrader-ui/docs/USER-MANUAL.md`](ui/optiontrader-ui/docs/USER-MANUAL.md)。
> **已知结构性债务**：`HftOptionStrategy`（6,798 行 .cpp / 898 行 .h）仍待按 `SessionScheduler → VolFitDriver → ExecutionAdapter` 继续拆分；事件管线为批级单 `try`（异常会跳过同批剩余事件与 `on_batch_complete`）；ABI 哈希仍在 configure 期冻结；CTG 排序/TPS 本体与完整报价链路仍缺端到端直测（`test_ctg_ranking.cpp` 文件头声明与实际用例不符）。

---

## 目录

1. [系统架构](#系统架构)
2. [核心模块](#核心模块)
3. [IV 定价链路（平价远期 → Black76 → GVV）](#iv-定价链路)
4. [线程模型与状态归属](#线程模型与状态归属)
5. [配置参考](#配置参考)（完整键表见 [`docs/OPTION_CONFIG_GUIDE.md`](../../docs/OPTION_CONFIG_GUIDE.md)）
6. [回测与 Replay 验证](#回测与-replay-验证)
7. [构建与测试](#构建与测试)
8. [文件清单](#文件清单)
9. [迁移历史](#迁移历史)
10. [生产部署与运维](#生产部署与运维)（详见 [`docs/OPTION_OPS_MANUAL.md`](../../docs/OPTION_OPS_MANUAL.md)）

---

## 系统架构

```
Market Tick / Order / Trade / Position 回调 (WtRunner 主线程或回测 replayer)
    │
    ▼
OptionAsyncEventProcessor                ← 回调只入队，绝不在回调线程直写状态
    │  双队列: MD SPSC 无锁队列 + Trader mutex 队列
    │  事件优先级桶: Session > Channel > Position > Trade > Order > Timer > Tick
    │  timer 走 Trader 队列（control 类，永不丢弃；on_tick 源头 100ms 合并，载荷=入队时刻秒级模拟时间）
    │  Tick 按合约去重 (保留最新)  → batch
    ▼
Worker 线程 (唯一状态写者)
    │
    ├── on_tick → OptionGrid → 合约自动发现 / 盘口快照 / per-expiry 标的路由
    │
    ├── on_timer → PeriodicCurveFitter → AsyncVolFitter(SingleFlightTaskRunner)
    │       └── 平价合成远期 + Black76 反推 IV → GVV 拟合 → 发布曲线
    │
    ├── on_batch_complete (始终执行, 防抖)
    │       └── CompositeOptionPricer.computeValues()  (FAST/SLOW 双速)
    │             ├── initValuesCompute (forward / maturity / discount)
    │             ├── BlackCalc (Black76) × GVV 曲线 → 理论价 + Greeks
    │             ├── alpha 信号调整 (vega/delta/ATM flow/front spread/roll)
    │             └── computeOurMarkets → desired bid/ask
    │
    ├── ControllableTradingGrid.refresh()
    │       └── check_markets → 排序(isBest/crossing/δ/spread/expiry) → TPS 限流
    │             └── OptionQuoteManager.updateOrders()
    │                   ├── RiskFilterChain (5 过滤器)
    │                   ├── PositionGuard / FillPriceChecker 预检
    │                   └── 增量 diffing → OrderGateway → stra_quote/buy/sell
    │
    ├── OptionRisk → 组合 Greeks 聚合 → 风险限额 → panic / widen
    ├── OptionScanCoordinator → 9 类 scanner 派发 → ScannerHit → CTG 执行
    ├── OptionHedgeCoordinator → delta 对冲决策 / 冷却 / 在途抑制
    └── PnlTracker → mark-to-mid → PnlLimitSignal → 自动 panic
```

### Grid 三层状态归属

| 层 | 拥有的状态 | 写入者 | 读取者 |
|---|---|---|---|
| `OptionGrid` | 合约发现、expiry/strike、盘口快照、定价输出 | async worker | pricer、scanner、strategy |
| `OptionTradingGrid` (OTD/UTD) | 每 option/underlying 的 OQM（订单、持仓、QuoteMode） | worker | CTG、strategy |
| `ControllableTradingGrid` (CTG) | desired quote/执行、scanner 注册、TPS/状态机 | worker | CTG 自身、strategy |

约束：MD/交易回调只入队；`HftOptionStrategy` 作为 Shell 负责装配/生命周期/回调路由与 worker 编排。已抽出 `ChannelRecoveryController`（通道/会话编排）、`HedgeController`（delta 对冲）、`SignalHost`（信号与方向预测）、`QuotePipelineHost`（报价管线辅助）、`StrategyComposer` + `ComponentCatalog`（非全局单例装配）、`ParamRegistry` + `HotParamStore`（热参两段式）。策略类目前为 6,798 行 .cpp / 898 行 .h，后续按 `SessionScheduler → VolFitDriver → ExecutionAdapter` 继续拆分（golden + 成交级分布对比双门禁）。

### 策略 pricer 边界

- `pricerType=composite_mm` → `CompositeOptionPricer`：做市报价 + alpha + 风控调整
- `pricerType=gammascalp` → `GammaScalpOptionPricer`：gamma scalping + 动态对冲
- 两者共享 `OptionPricer2` 的 Black/GVV/vol 内核，策略状态与报价逻辑各自独立，禁止合并

---

## 核心模块

### 1. 引擎入口层

| 组件 | 文件 | 职责 |
|------|------|------|
| HftOptionStrategy | HftOptionStrategy.h/.cpp | HFT 策略入口（Shell）：装配所有组件、生命周期、回调路由、worker 侧编排（setupAsyncCallbacks 9 个 lambda）、executeQuote/Order/Cancel 桥接到 IHftStraCtx；B4 会话调度/收盘 flatten/vol-fit 驱动/对冲检查均收编于此（T2 拆分对象） |
| HftOptionStraFact | HftOptionStraFact.cpp | DLL 工厂，供 WtRunner `strategies.hft[]` 动态加载 |

### 2. 异步事件处理

| 组件 | 文件 | 职责 |
|------|------|------|
| OptionAsyncEventProcessor | OptionAsyncEventProcessor.h/.cpp | MD SPSC + Trader mutex + **独立 RFQ 有界队列（`kMaxRfqQueue=4096`）**；tick 按合约去重、overflow 有界背压、trader 每批 256 保底配额、**RFQ 独立预留每拍 `kRfqBatchQuota=64` 配额**（2026-12-23 终审修复：不受 trader 配额打满影响，洪峰下不被饿死，`events` 上限 `BATCH_CAPACITY=1024`）、RFQ 溢出显式 drop 计数与 5s 节流日志、control 类事件（`isControl` = Session/Channel/Entrust/Custom/Timer/CancelReject，**Rfq 刻意不纳入 isControl** 而走独立 4096 有界队列）豁免容量门、shutdown drain、`on_batch_complete` 始终执行（正常无异常批内）、批级异常兜底、session-end 队列指标（日志 + `outputs_bt/aep_metrics.csv` sidecar）；**回测专用 `aepInline` 内联模式**（`isBacktestContext` RTTI 硬门禁 + `thread_local` 重入保护 + `_inline_mtx` 跨线程串行化，生产误配直接拒绝） |
| SingleFlightTaskRunner | SingleFlightTaskRunner.h | 昂贵任务（曲线拟合 `AsyncVolFitter`、压力测试 `AsyncStress`）单飞执行，过期快照直接丢弃 |
| LatencyHistogram | LatencyHistogram.h | tick→quote 延迟直方图，batch 日志输出 p50/p95/p99/p99.9 |
| OptionTimeService | OptionTimeService.h | 连续单调事件时钟：晚盘（>20:00）→ 早盘（<20:00）跨午夜推进 24h；**任意显著回退（两端非同在 >20:00 夜盘窗口）亦判跨日**，修复纯日盘品种（CFFEX/ETF）15:00→次日 09:30 时钟倒退导致 EMA 全天冻结的 P0 缺陷；session 边界 `reset()` 保留时间轴 |
| TradingState / TradingStateArbiter | TradingState.h / TradingStateArbiter.h | 六态交易状态机（`Disabled / Recovering / Normal / SessionStopped / Panic / GetFlat`），单一写者仲裁（拒绝 Panic 非法降级，防多处覆写） |

### 3. 数据网格（3 级：Expiry → Strike → Call/Put）

| 组件 | 文件 | 职责 |
|------|------|------|
| OptionGrid | OptionGrid.h/.cpp | 3 级网格、tick 驱动合约自动发现、per-expiry 标的路由、平价合成 ATM forward（`__getBestSyntheticPrice`）、`refreshExpiryDays` |
| OptionData | OptionData.h/.cpp | 单合约：盘口/last、计算值双缓冲（atomic swap）、`getMid()`（双边缺失回退 last） |
| ExpiryData | ExpiryData.h/.cpp | 日历（节假日/周末感知交易日计数）、forward、maturity（= bdays/252 + 日内分数，下限 1/252；日内分数由策略注入的**模拟秒**驱动——2026-11-13 修复墙钟 HHMMSS 错配缺陷）、discount factor（日历 365 口径）、利率曲线 |
| StrikeData | StrikeData.h/.cpp | 行权价层 call/put 对（scanner 与 parity 策略依赖 sibling 腿） |
| OptionTradingData / UnderlyingTradingData | OptionTradingData.* / UnderlyingTradingData.* | 交易域状态：OQM、持仓、QuoteMode、multiMarket |

### 4. 定价与波动率

| 组件 | 文件 | 职责 |
|------|------|------|
| BlackCalc | BlackCalc.h/.cpp | 统一 BS/Black76 计算：d1=ln(F/K)/σ√T+½σ√T，value/delta/gamma/vega/vanna/theta/volga/rho |
| BlackImpliedCalculator | BlackImpliedCalculator.h/.cpp | Black76 隐含波动率 Brent 求解（PriceError 残差函数） |
| OptionPricer2 | OptionPricer2.h/.cpp | 定价内核：forward/maturity/discount 装配（BCI thread_local 单实例、全量赋值——去键化消除 purge 后悬空指针整类风险）、理论价 + Greeks、**per-strike 平价合成远期反推 IV**（`computeImpliedValues`）、支持 OpenMP |
| GvvVolCurve | GvvVolCurve.h/.cpp | GVV 波动率曲面：WLS3 栈上回归 + Brent α 搜索、α=1 闭式快路径、log-moneyness 约定 x=ln(K/F)、归一化输出 iv/atmVol、判别式负值防护 |
| LinearVolCurve / PowerVolCurve | 同名文件 | curve2 线性曲线（weight=0 定价）/ 幂律双曲线（主曲线备选）；ConstantVolCurve 已随 fallback 机制删除（2026-11-26） |
| PeriodicCurveFitter | PeriodicCurveFitter.* | 拟合调度（period/decay_window/start/end、good-points 阈值、ups+downs 象限检查） |
| AsyncVolFitter | AsyncVolFitter.h | 快照收集 → SingleFlightTaskRunner 异步拟合 → 完成后发布曲线版本 |
| IVolCurve | IVolCurve.h | 曲线接口（dataset_t / fit / eval） |

### 5. 执行与订单

| 组件 | 文件 | 职责 |
|------|------|------|
| ControllableTradingGrid | ControllableTradingGrid.* | 执行调度：refresh → check_markets → 排序 → TPS 限流（panic 增强）→ dropped-quote 保留重试；`FUTQMODE off` / UTD inactive 清 desired 触发 `UT_CANCEL`；合并后交叉对整对撤销；`BatchQuoteValidator` 整批否决；**每批维护通道**（无空队列早退：`scanCancelTimeouts` + `expireTtl` + 拒单/发送失败重试驱动） |
| OptionQuoteManager | OptionQuoteManager.* | 单合约订单生命周期：增量价位 diffing、撤单三层节流、STP 自成交保护、late-fill 检测、cancel ack 看门狗、wait-for-cancels、谨慎翻面；独立 `expireTtl()` 纯撤维护（防 send→TTL→send 抖动）；原始发送失败闩（`SendBlockedFn` 本地拦截识别、按批去重、指数退避、上限耗尽暂停至变价） |
| OrderGateway | OrderGateway.h | 下单/撤单统一出口（实盘→IHftStraCtx，回测→HftMocker）；`quoting_mode` 是唯一路由：Paired 直接走原生 quote（期权/期货同等，绝不 fallback），BuySell 走普通报单；撤单 sweep 返回实际发送腿与物理请求数 |
| OptionTradingGrid | OptionTradingGrid.* | OTD/UTD 容器、OQM 装配与依赖注入（`PreTradeCheckFn` / `SendBlockedFn` / FilterChain / PositionGuard） |
| BaseOrder / OptionOrder | BaseOrder.* / OptionOrder.* | 订单状态机、ValuesAtIssue、腿级 PnL |
| OptionOrderInfo / FutureOrderInfo | 同名文件 | 订单快照 |
| ComboOrders | ComboOrders.* | 多腿组合单：SpreadCombo（顺序两腿）/ SynCombo（三腿）/ SimulCombo（N 腿同时，首腿失败即停）；失败后按**单腿带符号净持仓 − 在途平仓量**自动反向平仓（实时对手价 ±1 tick，被拒/超时 2s 重定价，上限 5 次，跟踪至全部终态）；`scannerThrottle.comboUnwindOnFail` 可退回仅告警 |
| check_markets | check_markets.* | desired vs current 市场比较（UT_NONE/NEW/MODIFY/CANCEL） |

### 6. 风控

| 组件 | 文件 | 职责 |
|------|------|------|
| OptionRisk | OptionRisk.* | 组合 Greeks 聚合、hedge 仓位维护；⚠️ `getPortfolioDelta()`（按合约代码去重，含 shared/secondary 腿，对冲与限额使用）与 `totalDelta()`（逐 expiry `eg->totalDelta()` 求和，共用主对冲腿会重复计数且不含次腿，pricer 偏移/批次否决使用）双口径并存，待统一（P1-3） |
| OptionRiskData | OptionRiskData.* | 单合约仓位 Greeks（dirty flag 增量更新） |
| OptionExpiryGreeks | OptionExpiryGreeks.* | 到期月 Greeks 聚合 |
| RiskFilterChain | RiskFilterChain.* | 5 个可组合过滤器（MaxOrderSize/MinSellPrice/MaxPosition/MaxCancel/MaxNewOrders），配置驱动、REJECT 短路 |
| RiskLimitsEx | RiskLimitsEx.* | 预交易风控：单笔/金额限制、clearly-erroneous 价格检查、Greeks 限额（Delta/Gamma/Vega/DailyLoss）、涨跌停护栏 |
| PositionGuard | PositionGuard.* | internal fill 累计 vs broker 持仓对比，偏差超容忍→禁用+告警（tolerance 默认 5 手，覆盖回报延迟窗口） |
| PositionOffsetMgr | PositionOffsetMgr.* | 策略侧可平量跟踪（平今/平昨/开仓拆分）、冻结量管理 |
| FillPriceChecker | FillPriceChecker.* | 成交价偏离监控（warning/panic 阈值、latch 直至清除） |
| IssuedOrderRegistry | IssuedOrderRegistry.h | 单一 per-order 登记表：unknown-fill 计数告警/升级、done-before-fill 迟到分类、overfill 检测、成交质量归因数据源 |
| StressAnalyzer / AsyncStress | StressAnalyzer.* / AsyncStress.h | spot/vol/theta 情景压力（60s 单飞异步评估，值快照隔离）；vega 腿已修正 ×100 量纲（组合 vega 为每 1 波动率点，场景 `vol_shock=0.05` 为 +5 点）；`riskLimits.maxStressLoss > 0` 时 worst 越限触发 Panic（默认 0=仅记录日志） |

### 7. 扫描器（Scanners/，9 类）

统一经 `OptionScanCoordinator` 生命周期管理（仅在 `od->values(0).isPriced()` 时派发），分数 > `min_edge` 时 `publishHit` 发 `ScannerHitEvent` 到 CTG 执行；`expiryOverrides` **仅支持按 expiry 启停**（`{"expiry":YYYYMM,"enabled":bool}`）。**参数消费现状（源码实证）**：`max_spread` / `min_size` 仅 `MMScanner` 消费；`garch_*` / `warmup_returns` / `annualization_factor` 仅 `GarchScanner` 消费（配在其他 scanner 上会被校验器告警）；`priority` 解析但不消费（按配置数组顺序分发）；per-expiry 数值限额未实现（loader 显式 WARN）。

| Scanner | 说明 |
|---------|------|
| MMScanner | 做市机会（FOK 吃单，消费 `max_spread` / `min_size`） |
| StrikeSpreadScanner | 同行权价 C/P 价差（生产模板默认启用；当前与 Open/Simplex/LowBids 共享 `EdgeScannerBase` `\|theo-mid\|` 过滤） |
| VolSpreadScanner | 波动率价差（两腿同时执行） |
| ButterflyScanner | 蝶式（三腿同时执行） |
| SyntheticFutureScanner | 合成期货 vs 期货 |
| SimplexScanner / OpenScanner / LowBidsScanner | 与 StrikeSpreadScanner 同为 `EdgeScannerBase` 薄别名 |
| GarchScanner | GARCH 波动率预测信号（唯一消费 GARCH 参数的 scanner） |

### 8. 信号（Signals/）

- **Alpha 信号**（`AlphaSignals.*`，共 7 个注册）：
  - 成交流：`VegaFlow`（输出波动率点，vega 通道）、`DeltaFlow`（输出标的 ΔF，delta 通道）——按成交价相对 theo 签名，带 warmup/stale 门与上限；
  - 方向/基差/波动率：`AtmSig`（消费 `DirectionPredictor` forecast 槽）、`RollEma`、`FrontFutSkew`、`FrontAtmvFlow`、`ForwardSpread`。
- **批级作用域缓存与健康门**（`ISignal.h` / `CompositeOptionPricer`）：
  - `SignalScope`：`Global`（VegaFlow/DeltaFlow/AtmSig/RollEma，每批求值 1 次）、`PerExpiry`（ForwardSpread/FrontFutSkew/FrontAtmvFlow，每到期月 1 次）、`PerOption`（默认兜底）；`runScopeCanary()` 首批用真实合约差分自检，违约自动降级 `PerOption`；
  - `SignalHealth`：`WarmingUp / Ok / Stale / Fault`；NaN/Inf 连续 3 批进入 `Fault` 并自动摘除权重（半开探测自愈），输入超时标记 `Stale`，经 `AlphaDiag` / UI `HealthPanel` 可观测。
- **Risk 信号**（`RiskSignals.*`）：`ToxicitySignal`（成交后 `markout_sec`（默认 1.0s）中价偏离判逆向 → 按合约 widen / Panic；仅喂在跟踪合约中价，不扫全链）、`PnlLimitSignal`（日内亏损→Panic）；widen 因子经 `sanitizeRiskWiden` 有限性校验并夹取 `[1.0, pricer.risk_widen_max]`（默认 5.0）。
- **方向预测器**（`Signals/DirectionPredictor.*`、`LinearComboDirectionPredictor.*`、`LinearModelDirectionPredictor.*`）：`ema_slope` / `linear_combo` / `linear_model`（模型文件 SHA256 审计），只喂全局标的价（防反馈），预测评估采样默认 200ms 节流；旧 `Predictor.h`（朴素 EMA + 定时器）已删除。
- **信号工厂**（`SignalFactory.*`）：注册表创建，非全局状态。

> **可选模式**：`pricer.type: "gammascalp"`（或根级 `pricerType: "gammascalp"`）激活 `GammaScalpOptionPricer`；
> `pricer.blackCalc.volCurve.fitter.mode: "sync"` 走同步拟合链 `PeriodicCurveFitter`（默认 `async` 后台单飞）。

### 9. 协调器与命令

| 组件 | 文件 | 职责 |
|------|------|------|
| OptionScanCoordinator | OptionScanCoordinator.* | scanner 生命周期/派发单一归属 |
| OptionHedgeCoordinator | OptionHedgeCoordinator.* | delta 对冲决策、冷却、在途抑制（上一批未终态不重复发单） |
| OptionExpiryLifecycle | OptionExpiryLifecycle.* | session begin refresh/purge/roll、过期合约 deactivate 停止报价、session end cancelAll+持仓告警 |
| OptionCommandHandlers | OptionCommandHandlers.* | STOP/RESUME/PANIC/QMODE/ORDER/CANCEL 热指令 |
| CommandBus | CommandBus.h | 热指令总线（异常兜底） |
| ConfigValidator | ConfigValidator.h | 启动配置校验，未知键 WARN |

### 10. 辅助

| 组件 | 文件 | 职责 |
|------|------|------|
| PnlTracker | PnlTracker.* | 单合约 tick-by-tick mark-to-mid PnL（FIFO + 加权入场价） |
| QuoteStatistics | QuoteStatistics.* | 回调驱动报单统计：双边时长、加权价差、fill/cancel/reject 率、报价延迟（µs）、会话级报告 |
| ExpirationSimulator | ExpirationSimulator.* | 到期 PnL 模拟 |
| OptionValueWriter | OptionValueWriter.* | 定时 CSV 记录理论价/Greeks |
| AttributePublisher | AttributePublisher.* | 结构化属性发布 |
| SignalHost / DirectionPredictor / PredictionEvaluator | SignalHost.h / Signals/DirectionPredictor.h / PredictionEvaluator.h | 配置驱动信号装配与方向预测闭环（hitRate/MAE 评估、信号健康门） |
| StrikeFinders | StrikeFinders.cpp + CffexIOStrikeFinder.h / DceMOStrikeFinder.h / IStrikeFinder.h | 各交易所行权价/合约查找 |

---

## IV 定价链路

期权 IV 与波动率曲面的完整计算链（**平价合成远期 → Black76 反推 → GVV 拟合**）：

### ① 平价合成远期（Put-Call Parity）

两个层面，公式均为 `F_syn = K + (C_mid − P_mid) / discount`（discount = e^(−rT)）：

| 层面 | 位置 | 过滤条件 |
|------|------|---------|
| expiry 级 ATM forward | `OptionGrid::__getBestSyntheticPrice` | **双边四价齐全**（call/put bid+ask > 0）；ask/bid < 10 异常剔除；1/spread 加权；与期货 mid 加权合并 |
| per-strike forward（IV 反算用） | `OptionPricer2::computeImpliedValues` | 同 strike 的 call/put **双边齐全**（单边时 `getMid()` 会回退陈旧 last 价污染合成远期，故要求四价） |

### ② Black76 反推 IV

`BlackImpliedCalculator::volatility(price)`：PriceError 残差 `Black76(K, F_syn, σ√T) − marketPrice`，Brent 求解。per-strike 合成远期消除了行权价层面的盘口偏置。`bid/ask/mid` 三价各反推一次，价差超 `bid_offer_vol_spread_cap` 时置 -2（该合约不进拟合）。

### ③ GVV 拟合

- `submitAsyncVolFit` 收集拟合点：每 strike 取 **OTM 腿**（C/P 中 mid 较小者）的 `iv/atmVol`，x = K − F
- `GvvVolCurve::fit`：WLS3 加权最小二乘（栈上零分配）+ BrentMinimize 搜索 α；good-points 阈值按到期天数插值
- `eval`：x = ln(K/F_atm)（log-moneyness），解 GVV 隐式方程求 σ(K)，输出归一化 σ/σ_ATM；α=1 时走闭式快路径
- 失败防护：解 bracket 失败回退 ATM（告警节流）；maturity≤0 返回 1.0；拟合点 <4 或 ATM vol 越界拒绝拟合

### ④ maturity / 年化时间 T 口径（2026-11-13 审计文档化 + 缺陷修复）

`ExpiryData::getMaturity() = (bdays + intradayFraction) / 252`：

| 组成 | 口径 | 说明 |
|------|------|------|
| `bdays` | 交易日（节假日/周末感知） | 到期日 `bdays=0` 时取 1（防除零） |
| `intradayFraction` | **交易日历内剩余交易分钟/总交易分钟** | 由策略注入的**模拟秒**（timer 载荷）换算 HHMM 后经 `timeToMinutes` 计算。**2026-11-13 修复**：旧实现读墙钟且格式 HHMMSS 与接口契约 HHMM 错配——offset=0 时透传后数值恒大于全部时段上界，日内分数被钳到 ~0，**日内 T 衰减从未生效（回测与实盘皆然）**；仅每天墙钟 00:00–00:08:59 例外。修复后跨午夜 session 午夜后时刻 auto-align 到 frac=1.0（与原实现等价，属既有限制） |
| `discount factor` | 日历日 /365 | 与 maturity 的 /252 各链一致混用（行业常见做法，此处文档固化） |
| `BlackCalc theta` | 日历 365 折现 + 交易日 252 gamma 衰减 | 头注释自认；调用处 rate=0 仅 gamma 项生效 |

### Forward 防崩保护（P0）

- 有效贡献者（满足条件的 parity 行权价 + 有效期货 mid）少于 `effectiveMinStrikes()`（默认 `min_strikes_for_synthetic=1`，与源项目一致；配 `<0` 时关联 vol-fit `good_points_thresh` 表）→ `forwardReady=false`，定价跳过，**不回退标的价格**；曾有有效 forward 时在 `forwardStaleTimeoutUs` 内保持 sticky
- `ExpiryData::getMaturity()` 下限 1/252；`updateDaysToExpiration()` bdays=0 且 calendarDays>0 时取 1
- `computeImpliedValues()` forward/maturity/discount 非正或 NaN 时跳过 IV
- `refreshExpiryDays()` 每 session begin 刷新全部 expiry 的剩余天数（防近月 maturity 冻结）
- 交易日计数单一路径：holidays.json 按候选路径加载（周末感知；静态表为唯一节假日源，无 bdMgr 回退），跨日由 `OptionExpiryLifecycle::onSessionBegin → refreshExpiryDays` 刷新

---

## 线程模型与状态归属

```
TraderAdapter 回调线程 / 回测 replayer      ShareManager 监控线程        Async Worker 线程（唯一状态写者）
    │                                           │                             │
    ├─ on_tick (enqueue MD)                     ├─ on_params_updated          ├─ 事件桶排序 + tick 去重
    ├─ on_trade/on_order (enqueue Trader)       │  (atomic 参数)              ├─ Session/Channel/Position
    ├─ on_position (enqueue)                                                  ├─ Trade/Order/Timer
    └─ on_session_begin/end (enqueue)                                         ├─ grid 快照更新
                                                                              ├─ vol fit 调度/发布
                                                                              ├─ computeValues (防抖)
                                                                              ├─ risk update + panic
                                                                              ├─ scanner dispatch
                                                                              └─ CTG refresh + drain + 下单
```

**线程安全保证**：

- `_positions` / `_pnlPendingInit`：仅 worker 访问（回调已改为 enqueue）
- `_traderCtx->enabled` / `panicked` / `_channelReady` / `_initialized` / `_tickCount`：`std::atomic`
- `OptionGrid` 容器：`std::shared_mutex`
- 热参数：`on_params_updated` 只置位，命令/TPS/QMode 在 async worker 应用，避免跨线程直写 grid/CTG
- worker_loop / drainInline：批级 `try/catch` 兜底不抛出到框架；⚠️ 当前 `dispatchEvents` 为**单个 try** 包裹整批，任一回调抛异常会跳过该批剩余事件与 `on_batch_complete`（事件已出队，列为 P1 待改为 per-callback try）

### Worker batch 处理顺序

```
批次入队组装（worker_loop）：trader 队列（≤kTraderBatchQuota=256） → RFQ 独立队列（≤kRfqBatchQuota=64，独立预留）
                             → MD overflow → MD SPSC ring（补至 BATCH_CAPACITY=1024）
批内 dispatchEvents 分发顺序：
1. bk_trader 严格按入队 FIFO 依次调用：on_session / on_channel / on_position / on_trade / on_order /
   on_entrust / on_cancel_reject / **on_rfq（worker 内拷贝入账本与 OQM 队列）**
2. on_timer（fit 调度 / 盘中停复 / 超时重算）
3. on_tick_batch → per-tick 快照更新
4. on_batch_complete（无异常时执行）
     ├─ position sync / PnlTracker
     ├─ computeValues（_underlyingChanged || _needsRefresh）
     ├─ CTG refresh → OQM updateOrders（内部含 RFQ 意图仲裁 processRfqArbitration） → 下单
     └─ attribute publish / scanner
```

### 关键设计决策

1. **回调只入队** — MD/交易回调绝不在回调线程直写 grid/CTG 状态（唯一例外：`on_channel_lost` 直写 `_channelDown` 原子围栏立即停报；回测专用 `aepInline` 除外，见 #12）
2. **on_batch_complete 始终执行** — 无 tick 也能处理 trade/position/order 事件
3. **eager compute 已移除** — 定价统一由 batch 防抖控制（minComputeInterval）
4. **tradingStopMidDay 无条件 drain** — CANCEL 立即发出，不受 enabled 门控
5. **dropped-quote 保留重试 + 每批维护通道** — TPS 丢弃的报价不清除，下周期重发；`drainPendingQuotes` 无空队列早退，静止批次仍执行 TTL、撤单看门狗与受限重试
6. **channel_ready 延迟启用** — 等首个标的 tick 到达才真正激活交易（恢复门）；SWEEP 门控等待清簿后的柜台持仓快照突发静默（2s，30s 兜底）
7. **session_end 清场** — 显式 cancelAll 并告警非零 gross 持仓；OQM 计数器 session 复位
8. **多腿组合残腿闭环** — Spread 顺序腿 / Simul 同时腿失败即停并自撤，已成交净敞口按单腿净持仓自动反向平仓（实时对手价 ±1 tick，超时重定价有上限），跟踪至全部终态
9. **timer 永不丢弃** — timer 是 B4 停复/收盘 flatten/对冲守卫的会话心跳，归入 control 类走 trader 队列（行情饱和下观测过整窗丢失 → QuoteDuty 25.8% vs 100%）
10. **会话调度电平触发** — 每个 timer 事件从绝对时间重推导目标状态（`isInQuotableZone` 纯函数 + 启动对账 priming），迟到只晚动作不漏动作；armed 窗 `(C-lead, C]`、disarm 为精确互补
11. **BCI 去键化** — 定价装配信息用 thread_local 单实例全量赋值，不做裸指针键缓存（purge 后悬空/地址复用整类风险，成本=一次 hash 查找）
12. **回测内联模式硬隔离** — `aepInline: true` 仅在 `isBacktestContext`（RTTI 识别 `HftMocker`）时生效，消除异步 worker 唤醒时机导致的回放成交不确定性（双跑 `trades.csv` 逐字节一致）；生产误配直接 `LL_ERROR` 拒绝

---

## 配置参考

生产部署以受控模板 `config/option_strategy_prod_cu.yaml` 为准（2026-12-13 起与 `dist/WtRunnerOption/config.yaml` 对齐，含 Batch A / Batch B 灰度开关与代码配套说明；`run_config_validator` 校验 0 错误 0 未知键）。
全键参考见 `config/option_strategy_full.json`（启动时 `ConfigValidator` 校验，未知键 WARN）。
⚠️ `config/option_strategy_advanced.json` 是**迁移期旧 schema 样例**（2026-11-13 审计确认整体过时，会逐键 WARN），仅作历史参考，新配置不要照抄。

### 顶层键

| 配置项 | 类型 | 默认值 | 说明 |
|--------|------|--------|------|
| exchange | string | - | 交易所 (SHFE/CFFEX/CZCE/DCE/INE) |
| futuresProduct | string | - | 期货品种 (cu/IF/SR…) |
| optionProduct | string | 自动推导 | 期权品种；不配则按交易所规则推导（见下表） |
| underlyingCode | string | - | 全局定价标的 |
| underlyingType | string | "future" | "future" 或 "index" |
| riskFreeRate / riskFreeRateCurve | double / array | 0.03 / [] | flat 利率 / 期限结构 [{days, rate}] |
| maxTPS | int | 50 | 每秒最大交易数 |
| minComputeInterval | double | 0.02 | 最小计算间隔（秒） |
| marketFreshTimeoutMs | int | 3000 | 行情新鲜度门限（超时停止报价刷新）。生产显式配 8000（SimNow 夜盘 tick 间隔偶超 8s，最大心跳间隔 98s）；12-18 夜盘 `Market data stale` / `CTG purge mode ON` 各 38 次，属该门限与柜台心跳的耦合，**未做自适应**（P2-11 待办） |
| use_parallel | bool | false | OpenMP 并行定价 |
| sessionSchedule | object | - | 盘中停止调度（stopLeadSeconds/resumeLagSeconds） |
| pricer | object | - | 定价器参数（含 volCurve.fitter，见下） |
| orderManager | object | - | OQM 参数 + riskFilters |
| margin / pnl / delta_hedge | object | - | 保证金 / FIFO PnL / delta 对冲 |
| expiries | **array** | - | 到期月配置（**必须数组格式**，见下） |
| riskLimits | object | - | RiskLimitsEx 参数（含 maxShortCall/PutPerSymbol） |
| signals / scanners | object / array | - | 信号与扫描器 |
| optionValueWriter | object | - | 理论值记录器 |

### 期权品种自动推导

| 交易所 | 期货品种 | 期权品种 | 规则 |
|--------|---------|---------|------|
| SHFE/INE/DCE | ag, cu, m … | ag_o, cu_o, m_o | 期货品种 + "_o" |
| CZCE | SR … | SRC, SRP | 期货品种 + "C"/"P"（双品种发现） |
| CFFEX | IF/IC/IH | IO/MO/HO | 固定映射 |

> ⚠️ **SHFE 商品期权必须挂独立的 `{prod}_o` 品种**（commodity `category=2`）：框架 `CodeHelper::extractStdChnFutOptCode` 将标准代码 `SHFE.cu2607.C.104000` 的 product 解析为 `cu_o`，合约 metadata 与发现均按 `cu_o` 查找。

### expiries（数组格式，键为 YYYYMM）

> ⚠️ **格式强校验**：`expiry` 必须是 6 位 `YYYYMM` 且 ∈ [202001, 209912]（loader 启动报错）。
> 写成 `2607` 会被拒绝——网格所有容器都以 6 位到期键索引。

**标的（underlyingCode）优先级与 2026-12-07 强校验规则**：

| 场景 | 定价标的 | 说明 |
|------|---------|------|
| `underlyingType: "future"`（默认） | **每个 `expiries[].underlyingCode` 必须显式非空** | 缺失即启动 fail-fast 抛 `runtime_error`（防止远月被前月脏价污染）；全局 `underlyingCode` 的 tick **不会**路由进该 expiry |
| `underlyingType: "index"`（股指期权） | `expiries[].underlyingCode` 可空，回落全局指数代码 | 单一指数喂全部月份属设计内行为 |
| 对冲标的 | `expiries[].hedgeCode`，空则同定价标的 | 由 `OptionTradingGrid::setHedgeOverride` 在 ExpiryData 创建时生效 |

> **单品种边界**：一个策略实例 = 一个期权品种（`_optionProduct` 单值，所有容器以纯 expiry 键索引）。
> 唯一例外是 CZCE 的 C/P 双品种（SRC+SRP）——它们共享同一 strike 空间，设计上就应合并进同一网格。
> 两个不同品种（如 CFFEX IO+MO）**不能**共用一个策略实例，否则同到期月会串数据
> （同一 ExpiryData/strike 桶互覆 call/put 槽）。多品种请部署多个策略实例（WtRunner 支持）。

**多到期标的路由（2026-11-13 修复后行为）**：

- SHFE「一期货对一期权」多月并列：每个 expiry 配 `underlyingCode`（如 202607→`SHFE.cu.2607`、202608→`SHFE.cu.2608`），**global `underlyingCode` 务必显式赋主月代码**（或任一月份）；
- CZCE「一期货对多到期系列」：多个 expiry 可配同一 `underlyingCode`，路由表（期货代码 → expiry 列表）天然支持一对多；
- global 留空且配了任何 per-expiry `underlyingCode` 时，**不再推导/订阅主连**（旧行为自动订阅 `{exch}.{prod}.main` 且其 tick 覆盖所有 expiry 合成远期的期货腿——已修）；
- global 的 tick 只喂"回落到 global 的 expiry"（路由表拦截优先），不会碰独占 per-expiry 标的的 expiry（`test_multi_expiry_underlying_isolation` 双场景锁定）；
- `underlyingType: "future"` 下某 expiry 缺 `underlyingCode` → **启动直接抛异常拒绝运行**（2026-12-07 起由 ERROR 日志升级为 fail-fast）。

```json
"expiries": [
    {
        "expiry": 202607, "enable": true,
        "underlyingCode": "SHFE.cu.2607", "hedgeCode": "SHFE.cu.2607",
        "secondaryHedgeCodes": [],
        "delta_min": 0.05, "delta_max": 0.95,
        "sprd_fwd": 0.01, "sprd_atmvol": 0.1, "sprd_corr": 0.0,
        "max_pos_fut": 10, "max_pos_stk": 50, "max_pos_opt": 50,
        "max_qsize": 5, "enable_auto_close": false, "close_pos_thresh": 0
    }
]
```

### 持仓限制的执行顺序（4 套，P2 文档化）

从外到内依次生效，任一层拒绝即不下单：

| 顺序 | 机制 | 配置位置 | 粒度 | 行为 |
|------|------|---------|------|------|
| 1 | RiskLimitsEx 预交易 | `riskLimits.maxPositionPerOption/maxTotalPosition`、Greeks/DailyLoss | 合约/组合 | REJECT（含保证金估算） |
| 2 | RiskFilterChain | `orderManager.riskFilters.{option,future}.max_position` | 合约 | REJECT / ALLOW / MODIFY |
| 3 | ExpiryRiskConfig 报价尺寸 | `expiries[].max_pos_{fut,stk,opt}` + `max_qsize` | 报价尺寸计算 | 限制报价手数（`__computeQuoteSize`） |
| 4 | OQM 内部 | `orderManager.option.max_position`（默认 50）、check_potential_position | 合约 | 开平仓路由约束 |

### volCurve.fitter

| 字段 | 默认 | 说明 |
|------|------|------|
| mode | "async" | 拟合执行模式："async"=SingleFlightTaskRunner 后台拟合（默认，不阻塞 worker）；"sync"=PeriodicCurveFitter 同步链（回测确定性/拟合调试）。两链互斥 |
| start_time / end_time | 0 / 86400 | 拟合窗口（秒，支持夜盘） |
| period | 60 | 拟合周期（秒，async 模式同样生效，提交节流） |
| decay_window | 300 | 跨快照 wing 点 carry 老化界（秒，0=关闭） |
| threshold | 0 | 中间价下限（低于此价的合约不进拟合） |
| fit_all_expiries | false | 是否拟合全部到期月 |
| good_points_thresh | [{days:0, thresh:3}] | 有效点数阈值（按剩余天数插值，下限 4 点，且须 up/down 双象限齐备） |

### volCurve 曲线选择（2026-11-26 定稿：纯配置选择，无运行时 fallback）

| 字段 | 默认 | 说明 |
|------|------|------|
| type | "gvv" | 主曲线（curve1）类型：**仅 `"gvv"` \| `"power"`** |
| curve2_type | "linear" | 第二曲线（`volcurve_weight` 混合用）：**仅 `"linear"`** |
| volcurve_weight | 0.0 | 主/次曲线混合权重（0=纯 curve2，1=纯 curve1，0<w<1 线性混合；对 0 权重短路防 `0*inf`） |
| startup_confirm_versions | 2 | 新发布需连续被接受的版本数才解锁报价 |
| max_age | 900 | 距上次被接受发布超过该秒数停止 theo 报价（0=关闭） |

> ⚠️ `"constant"` 与运行时 fallback 链已废弃删除（`ConstantVolCurve` 文件已移除）；拟合失败或未就绪时通过 `isPriced()=false` 停止报价，绝不静默回退到 1% 假波动率。

### orderManager.riskFilters.{option,future}

| 字段 | 默认 | 说明 |
|------|------|------|
| enabled | false | 过滤器链开关 |
| max_order_size / _reject | 100 / false | 单笔上限；超限 reject 或截断 |
| min_sell_price | 0.0001 | 最低卖价保护 |
| max_position / _mode | 0 / 0(REJECT) | 持仓限制（0=关）；1=ALLOW 2=MODIFY |
| max_cancel_soft / hard | 100 / 200 | 撤单软告警 / 硬阻止 |
| max_new_orders_hard_flat / reject | 100 / 200 | 新单数硬平仓 / 拒绝阈值 |

执行顺序：MaxOrderSize → MinSellPrice → MaxPosition → MaxCancel → MaxNewOrders，REJECT 短路。

### OQM 参数（orderManager.option / orderManager.future）

| 字段 | 默认（option / future） | 说明 |
|------|------|------|
| **quoting_mode** | 未配置且无 legacy 键时 → `buy_sell`（两者） | `"quote" \| "buy_sell"`（大小写敏感），**唯一路由权威**（2026-12-17 起）。显式声明时旧键冲突会告警且以 `quoting_mode` 为准；`quote` 要求 `max_side_orders=1`（否则 `quoting_config_valid=false` 阻断新开报价与 RFQ 发出） |
| enable_quote_api | legacy 推导内缺省 true（期权）/ false（期货） | ⚠️ legacy 旧键（仅在未声明 `quoting_mode` 且存在 legacy 键时参与推导；缺省 style 下期权显式 `enable_quote_api: true` 会推为 `quote`） |
| quote_style | legacy 推导内缺省 `"paired"`（期权）/ `"buy_sell"`（期货） | ⚠️ legacy 旧键（仅小写 `paired`/`buy_sell` 合法，非法值告警；无 `quoting_mode` 且无 legacy 键时直接安全默认 `buy_sell`） |
| avoid_trade | false | tracker 与 desired 双边全等时跳过 |
| check_potential_position | false / true | 潜在持仓上限检查（配 `max_position`） |
| max_side_orders / max_position | 1 / 50（期货 10） | 每方向最大订单层数 / 单合约持仓上限 |
| wait_for_cancels / cancel_max_retries | false / 3 | 撤单未确认不发新单 / 看门狗重发次数 |
| cancel_ack_timeout_ms / presumed_dead_ttl_sec | **5000** / 10.0 | 撤单 ack 看门狗超时（2026-12-20 由 2000 上调，与生产 future OQM 对齐；12-18 夜盘 SimNow 撤单回报延迟 24-36s）/ swept 单 unknown-live 告警阈值 |
| **cancel_retry_backoff** | 2.0 | 撤单重试间隔倍数：第 k 次重试等待 `base × backoff^k`（1x/2x/4x），次数不变；预算耗尽后回落基础间隔判定 stuck（2026-12-20）。`1.0` 恢复旧的定间隔行为 |
| time_in_force_ms | 45000 | 挂单存活毫秒（静止批次由 `expireTtl` 独立维护，只撤不重发） |
| max_cancels_allowed / cancel_buffer / cancel_soft_max | 0 / 0 / 0 | 日撤单硬上限（0=不限）/ 安全余量 / 软告警阈值 |
| reject_max_new_orders / reject_release_sec | -1 / 300 | 拒单阶梯阈值 / 静默自愈窗口 |
| **enable_send_fail_retry** | true / true | 原始发送失败（id=0 且无回调）维护通道重试开关（2026-12-13） |
| **send_fail_max_retries / send_fail_retry_delay_ms** | 5 / 400 | 发送失败重试轮次上限（按批去重、指数退避，耗尽暂停至变价）/ 基准退避毫秒（2026-12-13） |
| enable_ioc / order_delay_ms | false / 0 | ⚠️ 已解析未实现（`order_delay_ms>0` 启动 WARN 并清零） |

> 完整 OQM 与 `riskFilters` 键表见 [`docs/OPTION_CONFIG_GUIDE.md`](../../docs/OPTION_CONFIG_GUIDE.md)。

#### `quoting_mode` 真值表（2026-12-20 修订）

| 配置 | option | future |
|------|--------|--------|
| `quoting_mode: quote` | 原生 quote | 原生 quote（需柜台/交易所实测后显式声明） |
| `quoting_mode: buy_sell` | 普通报单双腿 | 普通报单双腿 |
| 仅旧键 `quote_style: paired` + `enable_quote_api: true` | 原生 quote | **回落 `buy_sell` 并 WARN**（P1-2：deb6abee 之前能力门强制期货走普通报单，未声明 `quoting_mode` 不得静默改变路由） |
| 仅旧键 `quote_style: buy_sell` | 普通报单 | 普通报单 |
| 仅旧键 `enable_quote_api: true`（未写 `quote_style`） | 原生 quote（legacy 默认 style 为 `paired`） | 普通报单 `buy_sell`（legacy 默认 style 为 `buy_sell`） |
| **`quoting_mode` 与旧键都不写 / 空对象 `{}` / 缺失节点** | **普通报单 `buy_sell`**（现行 Loader 安全默认，2026-12-23 按 `OqmConfigLoader` 校正） | **普通报单 `buy_sell`** |

#### RFQ 询价回应与原生报价（P1–P4.1 + v6.3；默认关闭）

- **链路**：`TraderCTP`（SHFE/CFFEX 走 TD 免订阅 `OnRtnForQuoteRsp`；DCE/CZCE 走可选独立 `CtpMdRfqSession` MD `SubscribeForQuoteRsp`，默认 `md_rfq_enabled=false`）/ `TraderEsunny`（交易通知流 `OnRtnEnquiry`，行情接口无询价接口）→ `ITraderSpi::onRtnRfq(WTSRfqInfo*)`（尾置虚函数）→ `TraderAdapter` 按 `channelId|day|stdCode|rfqId` 有界去重 → `HftStraContext::on_rfq` → AEP **独立有界队列（4096）** → worker `handleRfqOnWorker` 写 `OptionRfqLedger` 并 `OQM::submitRfq` → OQM `processRfqArbitration`（复用 `PairState`/撤单/终态机，不建第三套状态机）→ `IHftStraCtx::stra_quote_rfq`（尾置，默认 `{0,0}`）→ `TraderAdapter::quoteRfq` → `ITraderApi::quoteInsertRfq`（尾置，**默认 `-1` 失败关闭**）。
- **模式与义务参数要点（全量量纲与作用域表见 [`docs/OPTION_CONFIG_GUIDE.md` §5.3 / §5.4](../../docs/OPTION_CONFIG_GUIDE.md)）**：
  - **P4.2 参数真源契约**：5 个策略级参数（`enable_rfq_response`、`rfq_response_window_ms`、`rfq_max_inflight_replaces`、`rfq_max_responses_per_sec`、`rfq_warn_ms`）**仅在 `orderManager.option` 注册 schema**；写到 `orderManager.future` 会被判 `unknown_key` 并给明确 WARN 且不读取（杜绝“静默不生效”）。总开关开启要求 `orderManager.option` 自身 `quoting_mode: quote`（否则 Loader 强制关并 WARN）；标的承接资格由各自 OQM 的 `rfqResponseEnabled()` 判定（自身 `quoting_mode: quote`、`max_side_orders=1` 有效、发单钩子就绪），不再用期权 `quote_style` 串扰标的、不再把模式未开启误报为 `Rejected: 队列满`；人工 `RFQIGNORE` 不被模式/总开关提前拦截；
  - **窗口同源与同步注入**：master 窗口与总开关经 `OptionTradingGrid::setRfqSharedPolicy` 同步到全部现有与新建/重接 OQM（自动复核 `minHold < window`），账本 `onTimeTotal`、UI `remainMs`、人工超时均用同一 `entry.windowMs`；本地参数 `rfq_min_hold_ms`/`rfq_max_spread`/`rfq_min_qty`/`rfq_pair_counts_as_continuous`/`rfq_cffex_continuous_covers` 仍按各自 `option`/`future` 节点读取；总开关未开时只入账本审计标 `Unsupported`；
  - 时间量纲全为 **ms**（`rfq_response_window_ms=5000`、`rfq_min_hold_ms=3000`（强制 `<window`）、`rfq_warn_ms=2000`（UI `waitMs > rfq_warn_ms` 或 `remainMs < 1000` 判紧急，已下发 `rfqObligation.warnMs` 生效））；
  - 预算量纲为**笔**（`rfq_max_inflight_replaces=4`：仅计切换中未 `Quoted`/终态的并发，进 `Quoted` 即释放，`0` 不限；`rfq_max_responses_per_sec=2`：滚动 1s 发单预算，留队重试不丢弃，`0` 不限速）；
  - 义务量纲：`rfq_max_spread` 为**价格绝对单位**（与 `tick_size` 同量纲，**非跳数、非金额**，`0` 不限）；`rfq_min_qty` 为**每腿手/张数**（≥1，不满足判 `BlockedByRisk`）；
  - **CFFEX 规则（v6.3）**：wire 不填 `ForQuoteSysID`；默认 `rfq_cffex_continuous_covers=true` 且有健康活跃连续 pair 满足义务时直接记终态 `CoveredByContinuous`（不撤换、不发新、不占每秒预算，立即进完成环），否则发专用 RFQ pair（wire 同样不填 `ForQuoteSysID`）；`DCE/CZCE` 必填 `ForQuoteSysID`（`rfq_omit_forquotesysid_exchanges` 默认 `"CFFEX"`）；
  - **预算与重置守恒**：预算占用 `budgetCharged` 由账本单源维护、幂等加释放；会话开始/断链 `resetRfqSessionState` 清 `_otg` 双真源表 + `_grid` 兜底全部 OQM 待回应队列并同步账本终态（2026-12-23 修复漏清 `_otg` 期权 OQM 问题）；
  - 网关价格维度与生产边界：回应价格由策略 worker 实时理论价与风控计算（UI 拒绝传价）；原生报价始终严格双边、无普通单腿回落。设计全文见 [`analysis/native-quote-and-rfq-fullchain-design-2026-12-21.md`](analysis/native-quote-and-rfq-fullchain-design-2026-12-21.md)（v6.3 §0.7）与终审报告 [`analysis/rfq-response-comprehensive-review-final-2026-12-22.md`](analysis/rfq-response-comprehensive-review-final-2026-12-22.md)。

`EXPIRYENABLE` 是**热开关，不持久**：重启后回到 config 的 `enable` 值。2026-12-20 起新增
全 expiry 静默看门狗（`checkAllExpiriesSilent`）——可报价区间且交易状态为 Normal 时，若没有任何
expiry 同时满足「config `enable=true` 且 `curvesReady`」持续 >30s，则 `pushUiAlert(level 2)`，
每 300s 重复。

### pricer.alpha / pricer.quoting / pricer.risk_widen_max

| 字段 | 默认 | 说明 |
|------|------|------|
| `pricer.alpha.mode` | 自动解析 | `"off" \| "signals" \| "legacy"`；存在 `signals.alpha` 段时解析为 `signals`（全禁用即 alpha=0，**绝不回落 legacy**） |
| `pricer.alpha.caps.{vega_max_price,delta_max_price,total_max_price}` | 0 / 0 / 0 | 进入报价中心的 alpha 价格兜底上限（元，0=不封顶；只夹价格不夹通道累计值） |
| `pricer.quoting.{sticky_base,improve_retreat_ratio}` | 缺键时取 **0.0** | ⚠️ `quoting` 块存在但缺键时 `getDouble` 返回 0.0（不粘价），生产必须显式写 `0.5 / 3.0` |
| `pricer.risk_widen_max` | 5.0 | 风控信号 widen 因子上限；NaN/Inf 保守夹到该上限（N4） |

### 热参数与持久化覆盖（UI SETPARAM / ShareManager / hot_params.json）

- **生效优先级**：`generated/hot_params.json` 启动回放 > `config.yaml`；UI `SETPARAM` 写入后立即生效并持久化到 `hot_params.json`（`ParamRegistry` + `HotParamStore` 两段式：回调线程置原子标志，worker `applyHotParams` 应用）。
- `alpha.mode=signals` 时根级 `wgt_*` 为 legacy 专用，热更新会跳过（权重配在 `signals.alpha[].params.weight`）。
- `trade_shock_ticks` 为**仅热参**键（不在 YAML schema 中）。

| 参数 | 类型 | 说明 |
|------|------|------|
| wgt_vegaflow / wgt_frontfut_skew / wgt_deltaflow / wgt_atmsig / wgt_rollema | double | legacy alpha 权重（signals 模式跳过） |
| sticky_base / improve_retreat_ratio / trade_shock_ticks / volcurve_weight | double | 报价粘性 / 改善撤退比 / 成交冲击 tick / GVV 混合权重 |
| `targ_delta:YYYYMM` / `targ_vega:YYYYMM` / `delta_min:YYYYMM` / `sprd_fwd:YYYYMM` 等 | double | 分月风险目标与报价参数（启动自动回放） |
| max_tps / command / qmode_override | int32 | TPS / 0=正常 1=停 2=panic 3=恢复 / 报价模式 |

### 三种业务场景配置示例

**商品期权（SHFE，1:1）**：
```json
{ "exchange": "SHFE", "futuresProduct": "cu",
  "underlyingCode": "SHFE.cu.2607", "underlyingType": "future",
  "expiries": [{"expiry": 202607, "enable": true,
                "underlyingCode": "SHFE.cu.2607", "hedgeCode": "SHFE.cu.2607"}] }
```

**CZCE 多系列**：
```json
{ "exchange": "CZCE", "futuresProduct": "SR", "underlyingCode": "CZCE.SR309",
  "expiries": [
      {"expiry": 202609, "enable": true, "underlyingCode": "CZCE.SR309", "hedgeCode": "CZCE.SR309"},
      {"expiry": 202701, "enable": true, "underlyingCode": "CZCE.SR701", "hedgeCode": "CZCE.SR701"}] }
```

**股指期权（指数定价 + 期货分月对冲）**：
```json
{ "exchange": "CFFEX", "futuresProduct": "IF",
  "underlyingCode": "CFFEX.000300", "underlyingType": "index",
  "expiries": [
      {"expiry": 202607, "enable": true, "underlyingCode": "CFFEX.000300", "hedgeCode": "CFFEX.IF2607"},
      {"expiry": 202608, "enable": true, "underlyingCode": "CFFEX.000300", "hedgeCode": "CFFEX.IF2608"}] }
```

### delta 对冲（delta_hedge）

- `enable / threshold_delta / target_delta / max_order_size / cooldown_sec`
- `delta_per_lot`：一手对冲合约的 delta（不配置则从合约乘数解析，解析失败禁用对冲并告警）
- `flatten_lead_seconds`（默认 60）：收盘前多久启动 delta flatten——收盘时刻本身由框架 session 配置派生，策略层不配收盘时间
- `flatten_aggr_ticks`（默认 2）：收盘窗内对冲定价跨点差 tick 数，保证收盘窗内成交
- 在途抑制：上一批对冲单未终态前不发新批

### fillAttribution（成交质量归因，3.6）

默认关闭。关闭时热路径仅保留异常检测必需的成交记录（一条 push + 时间戳）；
开启时额外在**发单时**拷贝 `values(0)` 上下文快照、在**成交时**取 per-expiry 标的价
（均为在手边数据直拷，无锁无查找链；成本可忽略但非字面"零"）：

```json
"fillAttribution": { "enable": true, "outputDir": "outputs_bt/opt_mm_cu",
                     "keepMaxRecords": 20000, "graceSeconds": 300 }
```

- 每个成交订单导出一行到 `<outputDir>/fill_attribution.csv`（append-only
  **增量行**：每行覆盖该订单自上次导出以来的成交；迟到成交因此带原 session 归属，
  不会丢也不会重复）：
  `date`（导出行所属 session）/ `sessionDate`（订单所属 session）/ `code`/`side`/
  发单价/量（`issueQty`，拆分单此列留空并置 `splitFlag` 语义——见 registry）/
  `filledQty`（live 成交合计）/ `fillQty`（本行成交量，含迟到/拒单部分）/
  `theo0/mid0/iv0/delta0/spot0/fwd0`（发单时刻快照，spot 为 per-expiry 标的价）/
  量加权成交价 `vwFillPx`（按本行成交量加权；spot 缺失的成交不参与 `spotDriftBps` 加权）/
  `wallLagMs`（steady_clock 处理耗时）与 `simLagMs`（**模拟时钟**报价寿命，回放/live 同语义）/
  `edgeBps`（卖：(成-理)/理，买取反——做市 edge）/ `captureBps`（相对 mid 的捕获/让渡）/
  `spotDriftBps`（现货漂移，用于分离"标动"与"真 edge 衰减"）/
  `fillClass`（normal/late/mixed/rejected）/ `rejectFlag`
- 无法归类的交易所回报（unknown localid、拒单后成交）不进主 CSV，追加到
  `<outputDir>/fill_anomaly.csv`（localid/code/count/首末时间），不再只留在日志里
- 聚合日志：按合约与全体的 edgeBps / |captureBps| / lagMs 均值（rejected 行不参与聚合）
- 数据真源为 `IssuedOrderRegistry`（3.3 合并后的单一 per-order 登记表）；
  `keepMaxRecords` 为**容量边界**淘汰，`graceSeconds` 为**年龄下界**——done 未满 grace
  的记录永不淘汰（跨 session 迟到成交归因窗口）；`keepMaxRecords=0` 表示仅按时间淘汰。
  登记表在 session begin **不再整表清空**，由容量+年龄双约束兜底内存
- 表头只在文件不存在或为空时写出（修复了 app 模式先建文件再判断导致表头恒缺失的问题）
- 回测末日：进程退出路径（worker 停止后）有一次最终 flush，覆盖最后一个 session end
  之后到达的成交；聚合日志若因 logger 关闭丢失，以 CSV 为准

回放复现：`YAML=configbt_option_replay_attr.yaml bash replay/run_option_replay.sh`。

---

## 性能模型（计算链路）

单个 tick **不触发全量重算**，链路为五层防护：

1. **攒批**：worker 每批统一处理一次（同批 N tick 合并）
2. **来源门控**：仅标的 tick 置重定价标志；期权自身 tick 只更新快照（`HftOptionStrategy` tick 路由）
3. **防抖**：`minComputeInterval`（默认 0.02s = 50Hz 上限）+ 同秒去重
4. **FAST/SLOW 分档**（`CompositeOptionPricer`）：
   - FAST（默认）：不重算 BS/IV——理论价用 **delta+gamma 泰勒修正**平移缓存值（每期权几次乘法），
     仅补算未定价者；全量 BS 仅在 forward 跳变超 `fast_full_reprice_forward_step`、临到期、SLOW 周期到时
   - SLOW（`slow_compute_interval`）：全量重定价 + 每期权 IV 反推（Brent）
5. **重活外移**：曲线 WLS 拟合在独立线程（默认 60s 周期），worker 只交快照；
   scanner/PnL 按 `_dirtyOptions` 门控

**容量规划**：SLOW 档全量 IV 反推的成本为 `期权数 × (1/slow_compute_interval)` 次 Brent/秒。
56 期权 × 10Hz（interval=0.1）≈ 560 次/秒；2026-11-13 AEP session 指标实测 batch
p50≈40-43µs / p95≈55-130µs（`-O3 -march=x86-64-v3` 库， dropsDelta=0）；
链式品种（数百期权）上线时应调大 `slow_compute_interval` 至 0.5-1s 或评估 IV 反推增量化
（BS 全量 + IV 仅对 dirty 期权）。

---

## 回测与 Replay 验证

`replay/` 提供真实 tick 数据的端到端回测工具链（2026-11 验收通过）：

| 文件 | 职责 |
|------|------|
| `run_option_replay.sh` | 一键回放：取数（缺数据时）→ DSB 校验 → 注入 basefiles → `libWtOptionCore.so` 漂移自动刷新（byte 比较，防 ABI 错位）→ WtBtRunner → **运行时 error 分类门禁** → **golden 结构基线比对（`GOLDEN=1`）** → 延迟指标提取 |
| `golden_extract.sh` + `golden/` | 结构集合抽取与基线文件（default / scan_norand 各 59 行；`GOLDEN=write` 再基线，独立提交纪律） |
| `configbt_option_replay.yaml` / `_attr` / `_scan` / `_scan_norand` / `_ui` | 存量回放配置（均已补齐 12-07 强校验所需的 `expiries[].underlyingCode/hedgeCode` 与显式 sticky） |
| `configbt_option_replay_signals.yaml` / `_signals_scan` / `_signals_fskew_on` / `_legacy_clean` | `AlphaMode::Signals` 信号链回放（生产镜像 / 开扫描器 / 故意开 FrontFutSkew 验 cap / legacy 对照），含 `AlphaStats` 每信号贡献归因 |
| `configbt_option_replay_inline.yaml` / `_async_det.yaml` | AEP 内联确定性回放（`aepInline: true` + `error_rate: 0`，单日窗口，双跑 `trades.csv` 逐字节一致）与异步对照 |
| `fetch_option_ticks.sh` | 服务器侧取数管道（KS/MinIO tar → 服务器环回拉取+转换 → 分块拉回），含外网数据面故障绕行 |
| `gen_basefiles.py` | 生成 replay basefiles：SHFE 期权挂 `{prod}_o` 独立品种（category=2）+ 标的期货 + 期权链合约条目 |
| `replay_common/` | 生成的 basefiles（commodities/contracts/fess/sessions/holidays/hots） |

**error 门禁**（2026-11-09 复核整改后加入）：`exit=0` 只证明进程没崩，不代表无运行时错误。
脚本在回放后统计 ` - error]/ - fatal]`（注意该格式无尾部空格），分两类：

- **HARD**（归因/异常完整性）：`order-not-found fill`、`OVERFILL`、`fill for REJECTED order`、
  `ORDER ANOMALY ESCALATION` —— 出现即 exit 1（可用 `STRICT=0` 覆盖）；
- **SOFT**（风险路径事件）：FillPriceChecker PANIC / Auto-panic / PositionGuard / market stale /
  Greeks 限额 / `session_end 非零持仓` —— 打印分类计数供人工 triage，不自动失败。

**golden 结构基线**（2026-11-13 批次 A 加入）：`GOLDEN=1 bash run_option_replay.sh` 在 error 门禁
之外追加结构比对——把回放日志归一化为"结构集合"并与 `replay/golden/<config>.golden` 逐行 diff，
不一致 exit 1。两级分类（详见 `replay/golden_extract.sh` 头注释，初版三级在写基线当天被门禁
自身证据降级）：

- **结构性**（必须逐字一致）：B4 stop/resume 序列、收盘 flatten **armed** 序列、session 生命周期
  tick 计数、市场就绪 session-open 封锁、队列完整性/QuoteDuty 骨架——全部由 timer 载荷时钟驱动；
- **分子级**（归一化为 N）：事件计数、批延迟、QuoteDuty 分子、**全部成交明细**——关键发现：
  异步 worker 在引擎线程"当前模拟时刻"挂单，订单时间戳泄漏引擎/worker 实时交错，因此
  **即便 `error_rate=0` 回放，成交层也不逐次一致**（初版"可全等"层级因此撤销）；同理
  flatten **disarmed** 行受收盘窗对冲在途状态影响可多出转移，亦归分子级。既有可比口径只有
  载荷时钟驱动的动作序列。

纪律：基线更新只允许 `GOLDEN=write` 独立提交并注明行为变化原因；抽取归一化规则变更视同基线变更。

**回放已知伪影与适用边界（2026-12-12 实证，详见 `analysis/signal-coupling-review-and-replay-2026-12-12.md` §7）**：

- **golden 仅覆盖结构层**：session 停复、flatten ARM、tick 计数、readiness 汇总、AEP dropsDelta、QuoteDuty 形状；**不能证明报价数值或成交经济性不变**（默认回放 YAML 无 `signals.alpha` 段时走 `Legacy` 分支）。
- **FillPriceChecker 在回放中易误触发 Panic**：`HftMocker`（`use_newpx: false`）按对手价成交，成交价偏离发单价 >0.5% 即触发 `fill_price_deviation` Panic 且状态机拒绝降级，导致后续交易日 `orders=0`；信号/A-B 回放需设 `panic.enable_fill_price_checker: false`。
- **异步模式存在结构性不确定性**：同配置重复运行 orders/fills/期末资金差异巨大；`aepInline: true`（须 `error_rate: 0`）可令 `trades.csv` 逐字节复现，但 `QuoteStatistics` 计数仍有小幅漂移（`tick.updateTime` 取墙钟等残余源）。
- **行情新鲜度门与撤单看门狗伪影**：回放中 `tick.updateTime` 为墙钟 → stale-feed 门恒真；OQM 看门狗用仿真时钟，压缩回放里 `cancel_ack_timeout_ms` 必然先于 ack 到达 → `cancel ack stuck` 属回放伪影。
- **PnL 不可用于标定 `PnlLimit`**：回测无柜台快照导致 PnL 口径与实盘相差数百万；`AlphaDiag` 已补充按事件时钟刷新的 `AlphaStats`（`setAlphaStatsIntervalSec`，默认 300s）用于每信号贡献归因。

**回放要点**：

- replayer 只回放已订阅合约：commodities 中 SHFE 期权品种须 `category=2`（`CC_FutOption`），contracts 须含期权链全部代码
- tick DSB 为 raw V2（0x03）时文件头必须是 **12 字节 BlockHeader**（`BLK_FLAG(8含NUL)+type(u16)+version(u16)`），C++ `proc_block_data` 按 12 字节去头
- 回测双边报价依赖 `HftMocker::stra_quote`（buy+sell 模拟，第二腿失败回撤第一腿）
- 建议 `use_newpx: false`（按对手价撮合；KS 期权 last 价可能陈旧，用 last 撮合会产生虚假滑点）
- **`error_rate` 语义**：每个 order 每次 `procOrder` 有 `error_rate/10000` 概率被**随机撤单**（默认 100 = 1%）。对挂单撮合无所谓（重报即可），但会**杀死 scanner combo 的腿单**（腿单 3s 内被随机撤掉 → "leg1 terminal before hedge"）。验证 scanner 执行链路时用 `configbt_option_replay_scan_norand.yaml`（error_rate=0）
- **会话调度可靠性（2026-11-12 整改）**：timer 事件（B4 停报价/恢复、收盘 flatten 武装、margin/hedge 守卫的驱动心跳）走 **trader 队列**（批内首批排水 + control 类永不丢弃），不再与 tick 共用 MD SPSC 环——行情饱和下 timer 不会再被挤丢（曾观测到整个停报价窗口丢失、QuoteDuty 同日 25.8% vs 100% 波动）。每 session 另输出 **AEP 队列指标**（events/dropsDelta/双队列深度/批延迟 p50·p95），日志行之外落 `outputs_bt/aep_metrics.csv` sidecar（ofstream 显式 close，防 spdlog flush_every(2s) 退出竞态吃掉末 session 行）。B4 停报价/恢复与收盘 flatten 武装均改为**电平触发**：每个 timer 事件从绝对时间重推导目标状态，迟到只会晚动作、不会漏动作；首次事件仅做启动对账（CTG 自 on_init 起在报价，不重复调用非幂等的 stop/resume）。timer 载荷携带**入队时刻的秒级时间**（非 HHMM + 回调实时读秒，后者跨午夜会产生非单调 curSec）。**QuoteDuty 口径**：分子 = 正常 enabled（含 panic，panic 的 enabledFlag 为 true 属设计）payload 秒累计，分母 = session 内首/末 timer 载荷时间窗（tick 活跃窗），两侧全为载荷基准；注意跨回放逐字一致仅在 `error_rate=0`（mocker RNG 按 `srand(time(NULL))` 墙钟播种，1% 随机撤单使事件流本身逐次不同，框架层属性非策略层可达）下成立，error_rate≠0 时残余 wobble 来自 panic-fill 历史分叉而非调度机制
- 取数方法已固化为 opencode skill：`ks-data-fetch`（数据布局、stat 探测、故障绕行、服务器侧转换）

**scanner 配置要点（2026-11-09 整改）**：

- `scannerThrottle`：`cooldownSec`（每代码 hit 冷却，默认 5）、`refireGrowth`（冷却期内仅当信号增长 ≥ 该比例才提前重发，默认 0.25）、`maxActiveCombos`（在途 combo 上限，默认 3）、`comboTimeoutMs`（scanner combo 腿填充超时，默认 130=quantbox 原值）。无节流时同一 edge 每个 tick 重发（实测 568 hits/s），combo 执行器与事件队列会被淹没。**回放节奏交互（2026-11-13 A/B）**：combo 腿只有在 tick 上才能成交（mocker 零排队模型），130ms 超时在 ~500ms tick 节奏下≈给一个事件窗；但 A/B（scan_norand，130/500/1000ms）显示**成交腿数不随时长增加**（6/6/6）——更长超时主要让 combo 占住在途槽位更久（尝试数 6/5/4 被 maxActiveCombos 上限抑制）、略降 leg-terminal 失败（3/2/1）。当前 regime 下瓶颈是 edge 供给与 tick 节奏而非超时值，默认保持 130（live HFT 语义）；回测量化 scanner 策略时可按需调大
- `riskLimits.maxVega`：必须按期权链实际敞口配置（56 合约链实测峰值 ~32.5k；默认 10000 会让报价 100% 时间被抑制——用 `QuoteDuty` 日志确认）
- `pricer.blackCalc.volCurve.fitter.point_count`（默认 15，与 `need` 默认一致）：**拟合候选选择**——取有效点（mid>threshold 且 IV 反演有效）中**距 forward 最近的 N 档**参与拟合。**不用 delta 带**：由拟合曲线的 Greeks 决定候选准入是自指系统（曲线翼决定准入、准入决定曲线翼），实测三种阈值（0.02/0.01/0.005）全部收敛到 ATM 平值吸引子、refit 永久停滞（市场全天提供 25-28 个有效点，修剪后永远差一点 <15）。邻近选择无自指、无需调阈值，死翼结构性进不来；Greeks 保持 theo vol 模型口径（FAST 重定价与风险一致性不受影响），且**不参与准入**。近邻窗口单边（forward 贴近档位网格边缘）时本次不 refit、用上一根曲线，不触发就绪封锁。注意 `need`（就绪门槛，`good_points_thresh`）与 `point_count`（拟合窗）是**两个独立配置**：`need ≤ point_count` 是常规搭配；若某 days 档位 `thresh > point_count`，启动会打 WARN（合法但通常是配置笔误）
- **市场就绪 = 无门控有效点（`ptsU`）**：有活跃 mid（>threshold）且 IV 反演有效（>0）+ 双边覆盖。开盘稀疏（`ptsU < need`，如您所述：无成交/挂单不活跃/无最新 mid）→ 不拟合、就绪标志掉落 → pricer 置 `priced=false` → 不报价不扫描；`ptsU` 恢复后首次拟合自然启动（不带 delta 修剪，smile 得以成形）
- **首拟合前 atmvol 市场引导（自动，无配置）**：进程启动后从未拟合过的 expiry（曲线版本为 0），其 `m_atmvol` 用平值 ±3% 内各腿 mid IV 的**中位数**引导（`OptionPricer2::initValuesCompute`）。作用：(1) 首拟合的 GVV 数值健康——拟合点是 `iv/atmVol`，默认 0.10 尺度下比值 ~1.7-2.5 已贴近 GVV 参数上限 2.0（IV>20% 会直接拟合失败走 fallback），引导后比值 ~1.0；(2) 首拟合前存储 Greeks 保持在市场量级。首次拟合发布后拟合尺度自动生效，引导停止
- **市场就绪闸门（默认开启，无配置开关）——单标志语义**：无门控有效点 `ptsU < need`（或单边覆盖）意味着有效双边报价点不足——**市场数据未准备好**（开盘无成交/挂单不活跃/无最新 mid），此时该 expiry 不应有可信 theo，不应报价/扫描。实现上就绪态是 `ExpiryData::isFitReady` 这**一个**标志：session 开盘全部置 false；`publishFittedCurves` 接受新版本时置 true；点数持续干旱 >30s 重新置 false（滞回，防秒级抖动来回撤挂单）。pricer 在 `!fitReady` 时把 `computeValue`/`__computeValue`/`updateTheoreticalValues` 的产出标记为 `priced=false`（**Greeks 照常计算**，供拟合筛选），CTG 报价（refresh 的 `isPriced()` 门）与 scanner 分发（`dispatchOption` 的 `isPriced()` 门）自动失效，策略层**无**并行封锁集合
- **三层风险控制（用户确认的分工）**：① **主控 = pricer 的持仓风险调节报单**（`risk_adjustment` 按组合希腊值调节报价偏移/宽度，逐 tick 生效）；② **兜底 = `delta_hedge`**（宽阈值 `threshold_delta`，组合 |delta| 超限才用期货对冲通道拉回，平时不触发）；③ **收盘 flatten**：收盘时刻**从框架 session 配置派生**（`WTSSessionInfo` 交易时段上跑中位间隔规则：section 结束后的间隔 ≥ 全时段间隔中位数即为日收盘——SHFE 日盘 15:00（隔 6h 到夜盘）与夜盘 01:00（隔 8h 到次日），2h 午休低于中位数永不触发；CFFEX 无夜盘只有 15:00；单时段市场唯一结束即收盘），**策略层只配提前量** `flatten_lead_seconds`（默认 60s，收盘前多久启动）。启动后 hedge 通道以半手死区把组合 delta 打到 ~0——**期权腿保留**（vega/theta 隔夜头寸不变），只把方向性敞口摘在段内；定价跨点差 +`flatten_aggr_ticks`(默认2) tick 保证收盘窗内成交（mocker 限价零排队模型下被动价可能整窗不成交）；`getPortfolioDelta` 含期货腿（`m_pfuDelta`）故自终止，解除（resume/session-begin）时撤销未成交单防跨休市遗留。`checkDeltaHedge` 由 `hedgeGateOpen`（`channelReady && !channelDown && enabled && !sessionStopped`）门控——**停报价/Disabled 状态禁止一切新单（含收盘 flatten）**，收盘 flatten 须在进入 `SessionStopped` 前完成（与期货做市 closeout"停报价后仍跑风控"语义一致）
- 每 session 结束输出 `QuoteDuty`（enabled 时长/占比）与 `OrderAnomaly` 归档，作为验收口径

**验收基线（SHFE cu2607 期权链 56 期权 + 标的 × 20260602-0605，共 318.5 万 tick，2026-11-09 整改后复测）**：

- 回放 exit=0，**error 门禁 HARD=0**（unknown fill / overfill / reject-fill 全为 0，
  20260604→05 session 边界的迟到成交全部正确归类并进入归因，修复前为 34 条 unknown fill）
- SOFT 类为风险路径预期噪声：FillPriceChecker PANIC（回放按对手价撮合，期权偏离 >0.5% 常见，
  触发 panic latch 与 auto-panic）、PositionGuard discrepancy（回放持仓快照口径）、
  末日非零持仓（换日不平仓设计）；以上见日志 triage，不视为代码缺陷
- 归因回放（attr yaml）：`fill_attribution.csv` 表头恰好一行、按 session 分组无重复行、
  31 行成交订单增量行；`fill_anomaly.csv` 无记录（0 unknown）
- IV 质量：拟合 IV 11-14%，与市场独立 BS 反推（12-15%）吻合；GVV solve failed 0 次
- 定价链路：平价合成远期 + Black76 + GVV 全链路符合设计（详见上文「IV 定价链路」）
- 延迟（Debug 构建，worker 批处理直方图）：batch p50≈56-63µs / 尾部受批内 tick 数影响
  （同量级复测见 `LatencyHistogram` 批日志；早期 11µs 口径为单 tick 计算路径，非批处理）

**2026-11-13 复核整改后复测**（timer 可靠性 + 回放时钟修复 + golden 基线，数字以 `GOLDEN=1` 输出为准）：

- **golden 结构基线**：default 与 scan_norand 双基线各 59 行（17 stop / 16 resume / 8 armed），
  写基线后连续 3 次验证逐字一致；分子级通道（QuoteDuty 分子、成交明细、flatten disarmed、
  事件计数）已归一化——异步 worker 挂单取引擎"当前模拟时刻"，**成交层即便 error_rate=0
  也不逐次一致**（归一化规则见 `golden_extract.sh` 头注释）
- **AEP 队列指标**：4 session dropsDelta 全 0（timer/control 事件零丢失），批延迟 p50≈40-43µs
- **B4/flatten 动作序列跨跑逐字一致**（payload 时钟驱动）；拟合 ~8.7k 次、HARD=0、8/8 单测 PASS
- **`-Wall -Wextra` 全库启用、自有代码告警清零**（框架头走 `-isystem`；unused-parameter 豁免
  见 CMakeLists 注释）；ExpiryData 模拟时钟修复后日内 T 衰减生效（此前恒为 ~0）
- 已知分子级 wobble：QuoteDuty 分子/曲线版本号随 panic-fill 历史分叉（mocker RNG 墙钟播种，
  框架层属性）；末 session 日志尾部行有 spdlog 退出冲刷竞态（OQM counters 行，既有限制，
  指标以 CSV sidecar 为准）

合成延迟基线：`tests/test_replay_benchmark.cpp`。
验收以**当前机器复跑 + 门禁输出**为准；上表数字随回放配置/机器波动，不作为绝对基线。

---

## 构建与测试

### 构建

> ⚠️ **drvfs/WSL 纪律**：`/mnt/d` 时间戳不可靠，增量编译可能产出混合布局 `.o`（玄学运行时故障）。发布/排障必须在 **Linux 原生 ext4** 全量构建：
> ```bash
> git archive HEAD src | tar -x -C ~/wt_rel_src --strip-components=1
> cmake ~/wt_rel_src -B ~/build/wt_rel -DCMAKE_BUILD_TYPE=Release
> cmake --build ~/build/wt_rel -j$(nproc)
> cd ~/build/wt_rel/WtOptionCore && ctest --output-on-failure -j4
> ```

发行构建使用 `-O3 -march=x86-64-v3 -flto -fno-math-errno`（避免 `-march=native` 换机 SIGILL）。
**`-Wall -Wextra -Wshadow -Wmisleading-indentation` 已在库目标启用**（框架头 `-isystem`、`-Wno-unused-parameter`），改动文件须保持零告警。
前端检查（⚠️ 根 `tsconfig` 为 project-references 壳，裸 `tsc --noEmit` 不检查任何文件）：`cd src/WtOptionCore/ui/optiontrader-ui/frontend && npm run check`（`tsc -b` + `vitest run` + `check_protocol_sync.py`）。

### 部署与插件边界

```
hft/libWtOptionCore.so        ← WtRunner / WtBtRunner 的 strategies.hft[] 加载
```

- **ABI 门禁**：configure 期对 `OPTION_CORE_HEADERS`（120 个头）计算 SHA256 注入 `.so` 与测试二进制；`scripts/check_abi_headers.py` 守护头文件传递闭包。⚠️ 改头文件后必须**重新 configure + 全量重编 `.so` 与全部 `test_*`**（configure 期冻结为已知待改项 A2）。
- **符号边界**：`.so` 不链接 `WtCore`；当前存在 2 个硬未定义符号 `WTSCfgLoader::load_from_file / load_from_content`（定义于静态库 `WTSUtils`），靠宿主进程导出兜底（待改项 A3，CI 宜加 `ldd -r` 检查）。

### 单元测试（CTest 27/27）

```bash
cd ~/build/wt_rel/WtOptionCore && ctest --output-on-failure -j4
```

| 分组 | 测试目标（27 个注册 CTest） |
|------|------|
| 配置与装配 | `test_config_schema`、`test_pricer_config_equiv`、`test_oqm_config_loader`、`test_strategy_composer`、`test_expiry_hotpush`、`test_param_registry`、`test_hotparam_store`、`test_hotparam_sanity` |
| 报价/风控/订单 | `test_enhancements`、`test_live_pressure_fixes`、`test_ctg_ranking`*、`test_ctg_purge`、`test_ctg_retry_closure`、`test_combo_residual`、`test_order_gateway`、`test_order_journal`、`test_risk_signals`、`test_stress`、`test_hedge_coordinator`、`test_hedge_ctx_alloc`、`test_pnl_checkpoint` |
| 信号与预测 | `test_alpha_architecture`、`test_signal_predictor_config` |
| 扫描器/事件/UI | `test_scanners`、`test_async_event_processor`、`test_command_handlers`、`test_uibridge` |

\* `test_ctg_ranking` 文件头自称覆盖 CTG 排序/TPS，实际 7 个用例为 `check_markets`/MultiMarket/depth/EMA/Greeks 等，排序与 TPS 本体直测仍待补（C2）。
另有 2 个仅构建不注册：`test_replay_benchmark`（延迟 harness）、`test_ema_slope_calibration`（数据标定）。

### 端到端回测

```bash
bash src/WtOptionCore/replay/run_option_replay.sh [YYYYMMDD,...]
```

---

## 文件清单

```
src/WtOptionCore/
├── HftOptionStrategy.h/.cpp            # 策略入口（Shell：装配/生命周期/回调路由）
├── HftOptionStraFact.cpp               # DLL 工厂
├── OptionAsyncEventProcessor.h/.cpp    # 异步事件处理（双队列/优先级/去重/背压）
├── SingleFlightTaskRunner.h            # 拟合单飞执行
├── LatencyHistogram.h                  # tick→quote 延迟直方图
├── OptionTimeService.h                 # 连续时钟/FAST-SLOW 调度
├── TradingState.h                      # 交易状态机
│
├── OptionGrid.h/.cpp                   # 3级网格/合约发现/平价合成ATM forward
├── OptionData.h/.cpp                   # 单合约数据（双缓冲计算值）
├── ExpiryData.h/.cpp                   # 到期月（日历/maturity/discount）
├── StrikeData.h/.cpp                   # 行权价层
├── OptionTradingGrid.h/.cpp            # OTD/UTD 容器
├── OptionTradingData.h/.cpp            # 期权交易域状态
├── UnderlyingTradingData.h/.cpp        # 标的交易域状态
│
├── BlackCalc.h/.cpp                    # BS/Black76 计算
├── BlackImpliedCalculator.h/.cpp       # IV Brent 求解
├── OptionPricer2.h/.cpp                # 定价内核（forward装配/理论价/IV反推）
├── CompositeOptionPricer.h/.cpp        # 做市定价器（alpha+风控调整）
├── GammaScalpOptionPricer.h/.cpp       # gamma scalping 策略 pricer
├── GvvVolCurve.h/.cpp                  # GVV 曲面（WLS3+Brent α）
├── LinearVolCurve / PowerVolCurve                      # curve2 linear / 主曲线备选（ConstantVolCurve 已删除）
├── PeriodicCurveFitter.h/.cpp          # 拟合调度
├── AsyncVolFitter.h                    # 异步拟合快照/发布
├── IVolCurve.h                         # 曲线接口
│
├── ControllableTradingGrid.h/.cpp      # 执行调度（排序/TPS/panic/drop重试）
├── OptionQuoteManager.h/.cpp           # 订单生命周期（diffing/节流/STP/看门狗）
├── OrderGateway.h                      # 下单统一出口
├── check_markets.h/.cpp                # desired vs current 比较
├── BaseOrder / OptionOrder             # 订单状态机/腿PnL
├── OptionOrderInfo / FutureOrderInfo   # 订单快照
├── ComboOrders.h/.cpp                  # SpreadCombo/SynCombo 多腿原子执行
│
├── OptionRisk.h/.cpp                   # 组合Greeks聚合
├── OptionRiskData.h/.cpp               # 单合约仓位Greeks
├── OptionExpiryGreeks.h/.cpp           # 到期月Greeks
├── RiskFilterChain.h/.cpp              # 5过滤器链
├── RiskLimitsEx.h/.cpp                 # 预交易风控/Greeks限额/涨跌停护栏
├── PositionGuard.h/.cpp                # 持仓不一致护栏
├── PositionOffsetMgr.h/.cpp            # 可平量跟踪
├── FillPriceChecker.h/.cpp             # 成交价偏离监控
├── IssuedOrderRegistry.h               # 单一 per-order 登记表（异常检测+归因数据源）
├── StressAnalyzer.h/.cpp               # 情景压力
│
├── OptionScanCoordinator.h/.cpp        # scanner 生命周期/派发
├── OptionHedgeCoordinator.h/.cpp       # delta 对冲决策
├── OptionExpiryLifecycle.h/.cpp        # 到期刷新/purge/session清场
├── OptionCommandHandlers.h/.cpp        # 热指令
├── CommandBus.h                        # 指令总线
├── ConfigValidator.h                   # 启动配置校验
│
├── StrategyComposer.* / ComponentCatalog.h / ComponentSchemas.h  # 装配根、非单例目录、组件 schema 单一权威
├── ChannelRecoveryController.h / HedgeController.h / SignalHost.h / QuotePipelineHost.h  # 生命周期/对冲/信号/报价管线组件
├── ParamRegistry.* / HotParamStore.h     # 热参注册表与持久化（两段式应用）
├── UiBridge.* / UiSnapshotBuilder.* / UiSnapshotView.h  # 回环 JSON Lines UI 桥（worker 构建快照、IO 线程编码）
├── OrderJournal.h / BatchQuoteValidator.h / TelemetryBus.h  # 订单日志对账 / 整批风控否决 / 遥测水位
│
├── Scanners/                           # 9 类扫描器（4 类共享 EdgeScannerBase）
├── Signals/                            # 7 Alpha + 2 Risk 信号、方向预测器、信号工厂
├── config/                             # option_strategy_prod_cu.yaml（受控生产模板）/ option_strategy_full.json（advanced.json 勿照抄）
├── replay/                             # 端到端回测工具链（取数/basefiles/配置/golden 基线）
├── tests/                              # 29 个自研断言宏测试源文件（27 注册 CTest + 2 手工 harness）
└── analysis/                           # 源码审计、专项复核、回放归因与上线验收记录
```

---

## 迁移历史

从 quantbox/optiontrader（longbeach 框架）迁移到 WonderTrader HFT 框架：

| 迁移项 | 原始 | 迁移后 |
|--------|------|--------|
| 框架 | longbeach + Lua | WonderTrader HFT + JSON |
| 命名空间 | longbeach::optiontrader | wt_option |
| 指针 | boost::shared_ptr | std::shared_ptr |
| 事件 | Subscription + DECL_EVENT | std::function + enqueue |
| 仓位 | IPositionListener push | setPosition pull / enqueue |
| 配置 | Lua autogen | WTSVariant JSON |
| 数学 | QuantLib + GSL | BlackCalc + WLS3 |
| 脚本 | luabind | 移除 |
| UFT | 双框架 | 仅保留 HFT |
| 诊断 | std::cout | WTSLogger（结构化日志） |

诊断与修复历程见 `analysis/`（diagnostic-report/fix-plan 2026-08-24，phase0-11 2026-10-30，code-review-and-optimization-plan 2026-10-30，**project-audit-2026-11-13 v2** 全面审计及复核修订）。

2026-11 治理主线（审计 v2 → T0/T1 实施，全部附回放验证）：

| 日期 | 主题 | 要点 |
|------|------|------|
| 11-12 | timer/会话调度可靠性 | timer 走 trader 队列（control 类永不丢弃）；B4/flatten 电平触发 + 启动对账；timer 载荷秒级化（修跨午夜非单调） |
| 11-13 | 全面审计 v2 + T0/T1 | scanner 限额决策门、`.so` 漂移自动刷新、AEP session 指标（+CSV sidecar）、BCI 去键化、**ExpiryData 墙钟 HHMMSS 修复**（日内 T 衰减此前从未生效）、combo 超时配置化 + A/B、`-Wall -Wextra` 零告警 |
| 11-13 | golden 结构基线（批次 A） | `GOLDEN=1` 行为差异 exit 1；写基线当天抓到两个误判为结构性的分子通道（成交层实时交错泄漏、disarmed 多转移）——后续 T2 重构的门禁 |
| 12-10 ~ 12-12 | 配置组合治理 + 源码审计止血 | `ComponentSchemas.h` 单一权威；4 个 P0 修复（压力 vega ×100、纯日盘跨日时钟、`FUTQMODE off` 撤单、期货 `max_qsize`）；Toxicity 两处恒假修复；`-Wshadow -Wmisleading-indentation` |
| 12-12 ~ 12-13 | 信号批缓存/健康门 + 回放加固 | `SignalScope` 批缓存 + `SignalHealth`（N1–N4）；删除遗留 `Predictor.h`；S0-4 单腿净持仓平仓 + S0-9 受限重试加固；`aepInline` RTTI 硬门禁；全量上线生产（见下节） |

---

## 生产部署与运维

生产环境（`ubuntu@129.211.5.54`）的标准发布、回滚、巡检与故障处置流程详见 **[`docs/OPTION_OPS_MANUAL.md`](../../docs/OPTION_OPS_MANUAL.md)**。核心纪律：

1. **构建**：仅用 Linux 原生 ext4 从干净提交全量构建（`git archive HEAD src`），跑通 CTest + ABI 头检查 + 前端 `npm run check`；
2. **配置**：先拉取线上 `config.yaml` 做语义级 diff（严禁用本地模板直接覆盖线上热调参数），经 `check_yaml_dupkeys.py` 与新版 `run_config_validator` 双检（`errors=0 warnings=0 unknown=0`）；
3. **发布**：先备份（`.bak-YYYYMMDD-...`）→ 上传 `.so.new` 预检 → 原子 `mv` 晋升 → 官方 `wt_restart_option.sh` 重启 → `start_ui.sh stop/start` 重启中间件；
4. **验收**：核对进程 PID、`.so` md5、`ConfigDiagnostics summary`（schema walk 与 OQM 均 0 unknown）、`Alpha mode` / `Effective OQM cfg`、8710/8002 端口、无 PANIC/ERROR，且 `WtRunnerFutu`（`WtUftRunner`）不受影响；
5. **灰度**：报价/执行行为变更可通过 `pricer.quoting.sticky_base`、`orderManager.*.enable_send_fail_retry`、`scannerThrottle.comboUnwindOnFail` 分批启用（见配置指南 Batch A / B 对照表）。
