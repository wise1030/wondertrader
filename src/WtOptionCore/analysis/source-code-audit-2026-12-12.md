# WtOptionCore 源码级全面分析报告

- 日期：2026-12-12
- 分析对象：`src/WtOptionCore`（WonderTrader 期权做市引擎，HFT 策略插件 `libWtOptionCore.so`）
- 对照源项目：`/mnt/d/gf_pc/WonderTrader/quantbox`（`quantbox/strategy/optioncore` 49,502 行 / 221 文件；`optiontrader/` 15,286 行 / 76 文件；`quantbox/{signals,math,core,strategy/stratlib}` 支撑库）
- **证据纪律**：全部结论来自源代码（.h/.cpp/.cc/CMakeLists.txt/配置）。未采信 `analysis/*.md`、`.opencode/plans/*.md`、`README.md`、`handoff.md`、`docs/` 的任何说法（文档结论若与代码冲突，以代码为准）。
- **标注约定**：✅ = 本次由我直接读码或实测命令验证；⚠️ = 子代理报告、我未逐行复核（低风险项）；❌ = 未能验证。
- **二次复核（18:49）**：本报告已按"以本项目自身优化提升需要为准绳、源项目只作参照"重判，见 §9（含对 §5.5"已超越源项目"清单的抽验与更正、对 §5.3 能力排序与 §6 阶段顺序的修正）。
- **配套专项复核**：`composite-pricer-quote-logic-review-2026-12-12.md`（CompositeOptionPricer 定价报价链，含以项目自身需要为准绳的二次复核 §7）。该复核新发现的 P0/P1 已并入本报告 §0、§6.1、§6.2 与 §8.4。
- **第三轮复核（19:20，他人意见处置）**：4 处瑕疵 + 2 项遗漏缺陷已逐条回源核验，处置结论见 §10。本轮另新增 3 项发现：Toxicity 恒不触发还有**第二处独立缺陷**、`test_ctg_ranking.cpp` 文件头自称覆盖排序/TPS 但**实际一条未实现**（注释漂移）、cmdSeq 撞号点实为 **14 处**（非 9 处）。§6.5 优先级总表已按 P0/P1 重排并与 §9.3 对齐，§0 立刻修清单已扩为 7 项并按级别排序。

---

## 0. 结论摘要

**一句话**：WtOptionCore 在工程化（异步单写者线程模型、golden 回放、UI 桥、风控过滤链、热参体系）上已经**超越**源项目 quantbox；但在**业务正确性**上存在 4 个可确证的 P0 级缺陷（压力测试 vega 单位差 100 倍、纯日盘品种跨日时钟回拨导致 EMA 永久冻结、`FUTQMODE off` 不撤期货挂单、期货腿无单笔量上限——后两项来自配套专项复核）与 3 个 P1 级业务缺陷（组合单残腿无人管、配置"解析但不消费"静默失效、ToxicitySignal 按合约毒性检测恒不触发——生产配置 `enable: true` 却静默零效果，见 §10.2.1）；另有 7 项 P1（delta 双口径、事件管线、ABI/插件符号、重试缺口与静止批次 TTL、风险响应饱和、单边盘口停报、价差相关项符号与期货腿防抖/手续费）属架构与实现层面，完整风险排序以 §8.4 为准，在**算法/因子能力**上相对源项目有系统性缺口（无 LP 组合优化、无盘口排队量报价门、无盘口挂撤队列驱动的 OFI/多档深度 alpha、信号框架被降维），在**架构**上仍停留在"6732 行上帝类 + 156 个捕获 this 的 lambda"的迁移期形态。

### 必须立刻修的 7 件事（P0 在前、P1 在后；**19:20 重排**——原表把两项 P1 排在了 P0 之前，且漏掉了期货单笔量上限）

| # | 级别 | 问题 | 证据 | 后果 |
|---|---|---|---|---|
| 1 | P0 | 压力测试 vega 项低估 100 倍 | ✅ `StressAnalyzer.cpp:45` + `OptionPricer2.cpp:905` | `riskLimits.maxStressLoss` 触发的 panic 实际放宽 100 倍，波动率冲击场景形同虚设 |
| 2 | P0 | 纯日盘品种跨日时钟回拨 → EMA 永久冻结 | ✅ `OptionTimeService.h:53` + `OptionValues.h:105` | CFFEX 股指期权（无夜盘）跨日后所有 flow/alpha EMA 因 `secs<0` 被丢弃且不推进时间戳，全天冻结 |
| 3 | P0 | `FUTQMODE off` 不撤期货挂单 | ✅ `HftOptionStrategy.cpp:6020-6023` 只 `setActive(false)`；`ControllableTradingGrid.cpp:406` 在 UTD inactive 时 `continue`，跳过 `check_markets` | 运维关掉期货报价后挂单仍留在交易所，裸露 delta（期权腿 QM_OFF 会正常撤单，两者不一致） |
| 4 | P0 | 期货腿无单笔量上限（拿 `max_pos_fut` 当报价量上限） | ✅ `CompositeOptionPricer.cpp:1488-1489` | 样例配置 `max_pos_fut=10 / max_qsize=5` 下期货单笔报价量可达 10 手，超出 `max_qsize` 意图 2 倍 |
| 5 | P1 | 组合单残腿无人管 | ✅ `ComboOrders.cpp:173-184`（Spread 无 unwind）、`ComboOrders.cpp:561-581`（Simul 部分发送失败不撤单）、`PartialSend` 全仓无处理方 | scanner 组合失败后留下裸方向敞口，只告警不自动平 |
| 6 | P1 | 配置"解析但不消费"静默失效 | ✅ `enable_ioc`、scanner `priority`、`order_delay_ms`、scanner per-expiry 数值限额、delayed ordering | 运维以为生效，实际零效果（其中 `enable_ioc` 还有单测固化"解析成功"） |
| 7 | P1 | ToxicitySignal 按合约毒性检测恒不触发 | ✅ `Signals/RiskSignals.cpp:36-49`、`:53-56`（两处独立缺陷，见 §10.2.1） | 生产 `dist/WtRunnerOption/config.yaml:262-263` 为 `enable: true`，但按合约加宽与 panic 升级永不触发——运维以为有这层保护，实际没有 |

### 最值得从源项目补的 3 项能力

1. **LpSolver 组合级希腊约束优化**（源 `LpSolver.h:48-59`；源 optiontrader 的 `SimplexScanner.cc:274-285`、`GarchScanner.cc:424-452` 真在用）——当前风险处置只有"报价偏移 + 期货 delta 对冲"，缺"在总/分月/主力希腊约束下求最优减险组合"。
2. **盘口排队量报价门 + 订单流/盘口类 alpha**（源 `CompositeOptionPricer.cc:1754,1790,1792`；源生产配置 `optiontrader/examples/000300/model.lua` 用 OFI/TradeBias/AlpEMA）——当前 `__compute_interesting` 是**死代码**；**（20:05 更正）**原有 7 个 alpha 并非「全是持仓/价差/远期类」：`VegaFlow` 与 `DeltaFlow` 就是**逐笔成交流 alpha**（✅ `AlphaSignals.cpp:117-130`、`:169-178`，`flowGuard:50-65` 用 `tradeSign(price, theo)` 按成交价相对 theo 签名、限定 0.2<|delta|<0.8 流动区，再做 vega/delta 归一化与 EMA，带 warmup/stale 门）。真正缺的是**盘口挂单/撤单队列驱动的 OFI 与多档深度信号**。
3. **信号与预测框架的"可观测 + 可评估"能力**（源 `signals/ISignal.h:42-92`、`signals/SignalManager.h:96`、`stratlib/PredictionEvaluator.h:22-97`）——当前信号无状态向量/无 `isOK` 健康门/无权重表，预测评估只有单 horizon hitRate/MAE，无法做灰度标定。

---

## 1. 分析范围、方法与可信度

### 1.1 规模实测

| 项 | 数值 | 来源 |
|---|---|---|
| WtOptionCore .cpp/.h 总行数（含 tests） | **53,678** | ✅ `find … | xargs wc -l` |
| 其中 tests/ | **10,509**（25 个文件） | ✅ 逐文件 `wc -l` 求和 |
| `HftOptionStrategy.cpp` / `.h` | **6,732 / 905** | ✅ |
| 最大单函数 `setupAsyncCallbacks` | **1,561 行** | ✅ awk 统计函数体 |
| 头文件 include 数 | 65（54 个本模块头） | ✅ |
| 成员声明 / 方法声明 | ≈207 / 91 | ✅ 正则计数 |
| 捕获 `this` 的 lambda | **156** | ✅ `grep -c '\[this\]'` |
| 已注册 CTest | **24**（另有 2 个只构建不注册） | ✅ 逐文件比对 CMakeLists |
| 源项目 optioncore | 49,502 行 / 221 文件 | ✅ |
| 源项目 optiontrader | 15,286 行 / 76 文件 | ✅ |

### 1.2 我亲自执行的实测（见附录 A 原始输出）

- ✅ 重算 ABI 哈希并与 `.so` 内嵌值比对（漂移已确证）
- ✅ `readelf -d` / `nm -D --undefined-only` 检查插件符号边界
- ✅ 逐文件比对测试注册情况与核心热路径覆盖
- ✅ 源项目参数"是否真被代码消费"的逐键 grep（区分"源项目也未实现"与"当前项目缺失"）

### 1.3 明确不采信的材料

`src/WtOptionCore/analysis/*.md`（含 project-audit 系列）、`.opencode/plans/*.md`、`src/WtOptionCore/README.md`、仓库根 `handoff.md`、`docs/`。其中 README 的若干"已完成/零告警/零债务"类表述经代码核对**不成立**（见 §2.2 B2/B3、§4.4）。

---

## 2. 架构维度

### 2.1 现状

**数据流与线程模型**（✅ 逐点读码确认）

```
框架 MD 线程  → on_tick(HftOptionStrategy.cpp:4342) → AEP.enqueue_tick → SPSC 无锁环
框架 trader 线程 → on_trade/on_order/on_position/on_entrust/on_channel_* → 互斥队列
                                        │
                          AEP worker（唯一业务状态写者）
                          ├─ 事件桶：trader/control 保序 → timer → tick 按合约去重
                          ├─ on_tick_batch / on_tick → OptionGrid 快照
                          ├─ on_batch_complete：定价(防抖) → CTG.refresh → OQM → 下单
                          └─ 反向调用 _ctx->stra_post_order / stra_cancel（worker 线程上）
后台 SingleFlightTaskRunner 线程：波动率拟合、压力测试（只拿值快照，不回指策略）
UiBridge IO 线程：只编码已发布快照，绝不读策略状态（快照在 worker 构建，HftOptionStrategy.cpp:6401）
```

- **单写者纪律基本成立**：MD/交易回调只入队；`on_params_updated` 只置原子标志（`HftOptionStrategy.cpp:6215-6222`），实际应用在 worker 的 `applyHotParams`（`:6227`）。
- **例外（有意设计）**：`on_channel_lost` 在回调线程直写 `_channelDown` 原子围栏（`:4428`）以实现"通道断开立即停报"；`on_tick` 在 MD 线程写 `_lastTimerDate/_lastTimerSecOfDay`（`:4367-4368`，仅该线程读写，无竞态）。
- **三层网格边界干净**：`OptionGrid`（合约/盘口/定价输出，`shared_mutex` 保护创建路径 `OptionGrid.cpp:348`）→ `OptionTradingGrid`（OQM/持仓）→ `ControllableTradingGrid`（desired/执行调度）；跨层只有 `computeValues` 转发。
- **UI 隔离是全仓最干净的边界**：快照构建在 worker，IO 线程只做 JSON 编码（`UiBridge.cpp:797-811`），命令在 worker 侧 `drainCommands`（`HftOptionStrategy.cpp:2328`）。

**组件化已在推进**：`ChannelRecoveryController`、`HedgeController`、`SignalHost`、`QuotePipelineHost`、`ParamRegistry`、`StrategyComposer`、`ComponentCatalog` 已是独立类——拆分方向正确，只是尚未覆盖最大的那块（worker 回调）。

### 2.2 架构问题清单

**B1〔P2 死代码 + 编译告警〕`computeOurMarketsFuture` 中的多余声明（初版误判为 P0，二次复核已推翻）** ✅

```cpp
// CompositeOptionPricer.cpp:1487-1511（节选，✅ 原文）
int32_t ask_size = std::min(erc.max_pos_fut, std::max(0, erc.max_pos_fut + fut_pos));
...
if (ask_size > 0 && -pgnFut > shrinkStart)          // v3 软限收缩
    ask_size = static_cast<int32_t>(ask_size * quote_risk::clampd(...));

if (bid_size > 0)
int32_t ask_size = std::min(erc.max_pos_fut, std::max(0, erc.max_pos_fut + fut_pos));  // ← if 子语句内的声明：作用域仅限该语句（死代码）
if (bid_size > 0)
    mkt.setBest(BID, PriceSize(bid, bid_size));
else
    mkt.eraseBids();
if (ask_size > 0)                                    // ← 复核确证：此处用的是外层（已收缩）值
    mkt.setBest(ASK, PriceSize(ask, ask_size));
```

- **初版结论（已推翻）**：曾判断"遮蔽导致 ask 侧收缩被丢弃"。**二次复核证据**：① 编译器对 1504 行同时报 `declaration of 'ask_size' shadows a previous local [-Wshadow]` 与 `unused variable 'ask_size' [-Wunused-variable]`——"未被使用"说明后续 `setBest(ASK,…)` 绑定的是外层变量；② 最小复现程序（`if (true) int ask_size = 999;` 之后打印外层值）输出为收缩后的值。两项证据一致证明：1504 的声明作用域仅限 `if` 子语句，**v3 软限收缩实际生效**，不存在功能缺陷。
- **真实问题**：1503-1504 是**无副作用的死代码**（编辑事故痕迹，缩进亦错位），会持续产生 `-Wshadow`/`-Wunused-variable` 告警并掩盖真正的遮蔽缺陷。
- **修法**：删除 `:1503-1504` 两行，保留 `:1489` 的声明。

**B2〔P1〕插件链接边界与 CMake 注释不符，`libWtOptionCore.so` 无法自洽** ✅

- 实测 `readelf -d`：NEEDED 只有 `libboost_filesystem / libgomp / libstdc++ / libm / libgcc_s / libc`；
- 实测 `nm -D --undefined-only`：存在硬未定义符号 `WTSCfgLoader::load_from_file`、`WTSCfgLoader::load_from_content`（定义在 `src/WTSUtils`，而 WTSUtils 是静态库），以及 weak 的 `WTSLogger::m_buffer`；
- 而 `CMakeLists.txt:324` 的注释声称"nm -D -u 中无任何 Wt/wtp 符号，故不链接 WtCore"——**与事实不符**。当前靠宿主进程静态导出兜底，属于隐式契约。
- **改法**：`target_link_libraries` 显式加 `WTSUtils`（或把该依赖改为 header-only 封装），并在 CI 加 `ldd -r` 门禁。

**B3〔P1〕ABI 哈希机制实质失效** ✅

- 哈希在 **configure 期**冻结（`CMakeLists.txt:271-275` 用 `file(SHA256)`）；改头文件后若不重新 configure，`.so` 与测试二进制内嵌的都是旧值，校验恒等通过。
- 实测：`build_all` 产出的 `.so` 内嵌 `b76a5ef27236…`，按当前 121 个头文件重算为 `42e704717e06…` ——**已漂移**。
- 另有 3 个头文件不在 `OPTION_CORE_HEADERS`（121 个）中，未纳入 ABI 面：`ListedStrikeFinder.h`、`QuoteRiskHelpers.h`（纯函数报价风控助手，被 pricer 与测试共同使用）、`TradingStateArbiter.h`。
- **改法**：哈希改为由构建期生成的 stamp 头注入（避免 configure 依赖），或给头文件列表加 `CMAKE_CONFIGURE_DEPENDS`；同时把 3 个头补进列表并用脚本守护（仓库已有 `scripts/check_abi_headers.py` 的说法，但清单本身需补）。

**B4〔P1〕配置读取双轨，loader/validator 未形成单一入口** ✅

- `init()`（`HftOptionStrategy.cpp:161-711`，550 行）仍大量裸读 `cfg->getDouble(...)`，绕过 `OptionConfigLoader`；
- `OptionConfigLoader::Values::riskFreeRateConfigured`（`OptionConfigLoader.h:26`）被写入（`OptionConfigLoader.cpp:43`）但**全仓无读取方**——死字段；
- `ConfigValidator` 只做键名白名单，`OptionConfigLoader` 只校验少量字段，二者既不重叠也不完备；
- `ComponentSchemas.h` 已是组件键集的单一权威（好的方向），但 schema 与"实际消费"之间没有自动校验。

**B5〔P2〕上帝类仍未拆完** ✅

- `HftOptionStrategy`: 6,732 行 .cpp + 905 行 .h、65 个 include、≈207 个成员声明、91 个方法、156 个捕获 `this` 的 lambda；
- 单函数 `setupAsyncCallbacks` **1,561 行**——整个 worker 业务管线（session/channel/position/trade/order/timer/tick/batch_complete）都是内联 lambda，**无法单测**；
- 对照源项目：`OptionTraderStrategy` 仅 760 行 .cc / 205 行 .h，靠 longbeach 的 `Subscription` + `PropertyManager` + `CommandServices` + `TriggerListDriver` 装配（✅ 读源码头文件确认）。迁移时这些"框架能力"被内联进了策略类，这是当前结构的根因。
- **拆分边界建议**（沿用已存在的组件化方向）：
  1. `SessionScheduler` ← `buildSessionHooks`（3849-4159）+ B4 秒级状态 + close-flatten（6082-6103）
  2. `VolFitDriver` ← `submitAsyncVolFit/publishAsyncVolFit`（5057-5202）+ `AsyncVolFitter`
  3. `ExecutionAdapter` ← `executeQuoteIds/executeOrderIds/executeCancel`（4569-4848）+ `_forbiddenBackoff`
  4. `UiSnapshotBuilder` 接管 `buildUiSnapshot`（6401-6695，295 行）
  5. `registerCommands`（5819-6038，220 行）迁入已存在的 `OptionCommandHandlers`
  - 每拆一块用现有 golden 回放 + ctest 作门禁。

**B6〔P2〕事件管线的三处结构性缺陷** ✅

1. `OptionAsyncEventProcessor::has_events()`（`.cpp:371`）**恒返回 true 且无任何调用方**——死代码；
2. worker 用 `wait_for(100µs)` 轮询兜底（`.cpp:398-405`），而**全部三个** notify 点都不持 `_worker_sleep_mtx`（`.cpp:215` tick、`:326` trader、`:168` stop），存在标准 lost-wakeup 窗口 → **最坏 100µs 的额外唤醒延迟**（**19:20 复核：由 P1 降为 P3**，理由见 §10.1-2）；
3. `dispatchEvents` 把 trader/timer/tick/`on_batch_complete` 全部包在**同一个 try** 里（`.cpp:500-570`）：任一回调抛异常，**该批剩余事件与 `on_batch_complete` 全部跳过**，且事件已从队列摘走 → 事实丢失 + 本批不报价/不同步持仓。

**B7〔P3〕`if` 守卫单语句的缩进陷阱** ✅ `HftOptionStrategy.cpp:1541-1543`

```cpp
if (_sessionInfo)
    _quoteStats.setSessionInfo(_sessionInfo);
    _quoteStats.setPersistDir("generated");   // 视觉上像在 if 内，实际无条件执行
```
同类模式正是 B1 缺陷的温床，建议 CI 加 `-Wmisleading-indentation` 与 `-Wshadow`。

### 2.3 应保留的优秀设计（勿在重构中误伤）

- **UI 线程零共享**：快照在 worker 构建、IO 线程只编码（`UiBridge.cpp:797-811` + `HftOptionStrategy.cpp:6401`）。
- **控制类事件永不丢弃 + trader 配额优先**（`OptionAsyncEventProcessor.cpp:287-289`、`:420`），配合 `on_channel_lost` 立即熔断。
- **热参两段式**（回调线程只置原子标志，worker 应用）。
- **配置 schema 单一权威**（`ComponentSchemas.h`）与 `ComponentCatalog` 坚持非全局单例（支持并行回测）。
- **回放 golden 结构基线 + 运行时 error 分类门禁**——这是本项目最有价值的验证资产，重构必须以它为门。

---

## 3. 业务逻辑维度

### 3.1 链路现状（✅ 抽样读码）

| 链路 | 关键实现 | 备注 |
|---|---|---|
| 平价合成远期 | `OptionGrid.cpp:803-935`（ATM 级，1/spread 加权）+ `OptionPricer2::computeImpliedValues`（per-strike，要求四价齐全） | 自有标的 fail-closed（`OptionGrid.cpp:815-828`）是好设计 |
| IV 反推 | `BlackImpliedCalculator`（自研 Brent，Black76 残差） | 失败哨兵 -1/-2/-3 |
| 波动率曲面 | `GvvVolCurve.cpp:355-455`（WLS3 + Brent α），另有 Linear/Power | 拟合失败回退 ATM（`return 1.0`） |
| 到期口径 | T=(bdays+intraday)/252（`ExpiryData.cpp:176`）；贴现 D 用日历/365（`:107`） | 双日历混用（源项目同款） |
| 报价生成 | `CompositeOptionPricer::computeOurMarkets`（`.cpp:1013-1425`） | 多层防御：新鲜度/深度/中心钳制/teenie/交叉撤销/panic 清空 |
| 执行调度 | `ControllableTradingGrid::refresh`（`.cpp:251-460`）+ `check_markets` + `OptionQuoteManager::updateOrders`（`.cpp:31-360`） | 撤单节流、STP、cancel-ack 看门狗、presumed-dead |
| 对冲 | `HedgeController` → `OptionHedgeCoordinator`（多腿：每 expiry 独占腿 + 共享残差腿）→ `DeltaHedgeExecutor` | 冷却 + 在途抑制 |
| 风控 | `OptionRisk`（Greeks 聚合）+ `RiskFilterChain`（5 过滤器）+ `RiskLimitsEx` + `PositionGuard` + `FillPriceChecker` + `IssuedOrderRegistry` | 四层持仓限制 |
| 扫描/组合单 | 9 类 scanner（4 个共享 `EdgeScannerBase`）+ `ComboOrders`（Spread/Syn/Simul） | 见 §3.2 P1-4 |
| PnL | `PnlTracker`（均价 mark-to-mid + 可选 FIFO） | 见 §3.2 P2 |

### 3.2 业务逻辑问题清单

**P0-1 压力测试 vega 项低估 100 倍** ✅（三处证据闭环）

- `OptionPricer2.cpp:905`：`values.greeks().vega() = bc.vega(maturity) / 100;` → **vega 是"每 1 个波动率点"**；
- `OptionRiskData.cpp:66-67`：`mult = position * contractSize; m_positionGreeks.apply(mult * risk_mult, ...)` → 组合 vega 仍是"每点 × 手数 × 乘数"；
- `StressAnalyzer.cpp:45`：`pnl = delta*dS + 0.5*gamma*dS² + vega * s.vol_shock + theta * days`，而默认场景 `vol_shock = 0.05`（`StressAnalyzer.cpp:19-20`，语义是"5 个波动率点"的小数写法）；
- 消费方 `HftOptionStrategy.cpp:5271-5277`：`w.pnl < -_stressLimit` 即 Panic。
- **后果**：5 个波动率点的冲击 PnL 被算成 1/100，`riskLimits.maxStressLoss` 实际放宽 100 倍，**纯波动率崩塌场景几乎不可能触发 panic**。
- **修法**：在 `StressAnalyzer::evaluate` 用 `vega * s.vol_shock * 100.0`（或把 `vol_shock` 语义改为"波动率点"并在 `addScenario` 归一），同步修 `tests/test_stress.cpp` 中把错误语义固化的断言。

**P0-2 纯日盘品种跨日时钟回拨 → EMA 永久冻结** ✅

- `OptionTimeService.h:53` 的跨日判定是 `m_lastRawSecOfDay > 20:00 && raw < 20:00`；`reset()`（`:26-30`）**刻意不做任何状态变更**，且全仓无 `_timeService.reset()` 之外的重基准（`buildSessionHooks` 的 `resetClock` 调用的就是它，`HftOptionStrategy.cpp:3854-3858`）；
- 对**无夜盘品种**（CFFEX 股指期权——README 明确列为支持场景），raw 时钟从 15:00 直接跳到次日 09:30，两侧都 < 20:00 → **不触发 rollover**，`nowSeconds()` 倒退约 5.5 小时；
- `OptionValues.h:105` 的 EMA：`double secs = tv - m_curTv; if (secs < 0.0) return;` —— 注意 return 发生在 `m_curTv = tv` **之前**，所以时间戳永不推进 → **该 EMA 全天永久冻结**；
- 所有 `now - last` 型消费者（TPS 窗口、TTL、对冲冷却、panic blackout）拿到负值或巨值。
- **修法**：把判定改为"任意显著回退"（如 `raw < m_lastRawSecOfDay - 阈值`）或按**交易日**（`_curSessionDate` 变化）推进 `m_dayOffsetSec`；并在 `resetClock` 里做真正的 rebase。

**P1-3 两套 delta 口径并存，喂给不同风控组件** ✅

- `OptionRisk::getPortfolioDelta()`（`.cpp:248-251`）= 期权 delta + `m_pfuDelta`（期货腿**按合约代码去重计一次**，`.cpp:211-219`）；
- `OptionRisk::totalDelta()`（`.cpp:276-284`）= Σ 各 expiry 的 `eg->totalDelta()`，而 `OptionExpiryGreeks::update()`（`.cpp:85-90`）会把自己注册的**主/次对冲腿**计入 `m_udelta` → **两个 expiry 共用同一对冲合约时，该期货持仓被计两次**；
- 消费方分裂：批次否决 `BatchQuoteValidator` 用 `totalDelta()`（`HftOptionStrategy.cpp:1809`），pricer 的组合风险偏移用 `totalDelta()`（`CompositeOptionPricer.cpp:703`），而对冲执行与风控限额用 `getPortfolioDelta()`（`:6116`、`:2745`、`:3157`、`:4125`、`:4657`）。
- **同族缺口（19:41 补充）：`secondaryHedgeCodes` 只注册、不入任何 delta 聚合。** `HftOptionStrategy.cpp:1707-1714` 对每个次腿调 `_risk->registerHedgeInstrument(shc, exp, mult)`，而 `OptionRisk::registerHedgeInstrument`（✅ `OptionRisk.cpp:133-155`）只把 `HedgeData` 塞进 `m_hedgeDataList`、**不挂到任何 `OptionExpiryGreeks`**；挂载只有 `setPrimaryHedge`（`:119`，private + `friend OptionRisk`）一条路。承接次腿的 `OptionExpiryGreeks::addSecondaryHedge`（✅ `OptionExpiryGreeks.h:123`，同为 private）**全模块零调用点**，因此 `m_vSecondaryHedge` 恒空 → `getUnderlierDelta()`（`.cpp:97-105`）只返回主腿 → `totalDelta()`、经 `m_pfuDelta`（`:219`/`:326`）的 `getPortfolioDelta()`（`:248-250`）**全部不含次腿**；次腿以 `shared=false` 注册，也进不了 `getSharedHedgeDelta()`（`:157-167` 只认 `shared==true`）。次腿持仓仍会被 `setHedgePosition`（`:169-174`）更新——即**仓位在跟踪、delta 从不入账**。样例配置 `config/option_strategy_full.json:151` 配了 `"secondaryHedgeCodes": ["SHFE.cu2508"]`，属又一处「配置解析但不消费」。
- **后果**：在"一期货对多到期"（CZCE 多系列）配置下，报价侧看到的 delta 风险被放大，对冲侧按真实值执行，两者不一致。
- **改法**：统一到"物理合约只计一次"的组合口径；`totalDelta()` 改为复用 `m_pfuDelta`（per-expiry 视图另设只读接口）。

**P1-4 组合单残腿无人管** ✅（三条独立证据）

1. `SpreadComboOrder::markFailed`（`ComboOrders.cpp:173-184`）只 `cancelAll()`；而同文件 `SynComboOrder::unwindResidual()`（`:283-306`）会对已成交腿反向发单并跟踪到终态（`:514` 调用）→ **Spread 组合失败后 leg1 的已成交量裸露**；
2. `SimulComboOrder::sendOrders`（`:561-581`）单腿发送失败只置 `m_failed` 并**继续发后续腿**，最后 `m_done = !m_active` 直接收尾；`checkDone(false)` 在 `m_failed` 时 `return true` 且**不调 `cancelAll()`** → **已发出的腿留在交易所无人管理**；
3. `SendResult::PartialSend`（`OptionOrder.h:99`、`ComboOrders.cpp:580`）**全仓没有任何处理方**（grep 仅这两处）。
- 现有兜底只有告警（`HftOptionStrategy.cpp:3140-3147` "HEDGE order rejected … naked delta"）。
- **改法**：把 `unwindResidual()` 提到基类，Spread/Simul 失败路径统一调用；`sendOrders` 任一腿失败立即 `cancelAll()` 并返回 `PartialSend`；调用方对 `PartialSend` 必须走撤单+告警+（可选）反向平仓。

**P1-5 "解析但不消费"的配置键（静默失效）** ✅

| 键 | 解析处 | 消费情况 |
|---|---|---|
| `orderManager.option.enable_ioc` | `OqmConfigLoader.cpp:70`、`OptionQuoteManager.h:82`、schema `ComponentSchemas.h:162`、单测 `test_oqm_config_loader.cpp:130` | **零读取**（`OptionQuoteManager.cpp`/`OrderGateway.h`/`HftOptionStrategy.cpp` 均无 `m_cfg.enable_ioc`） |
| scanner `priority` | `ScannerConfigLoader.cpp:15` → `IScanModule.h:154` | **零读取**；`StrategyComposer` 按数组顺序 push，分发按插入顺序 |
| scanner `max_spread` / `min_size` | `ScannerConfigLoader.cpp:19-20` | 仅 `MMScanner` 消费（`MMScanner.cpp:12`、`.h:38-39`）；`EdgeScannerBase` 系的 Open/Simplex/StrikeSpread/LowBids **忽略** |
| `order_delay_ms` | `OqmConfigLoader.cpp:74` | loader 显式 WARN "not implemented yet — value ignored" |
| scanner per-expiry 数值限额（maxPosFut/maxOrderSize/minProfit） | `ScannerConfigLoader.cpp:59` | loader 显式 WARN "NOT implemented" |
| delayed ordering | `ComponentSchemas.h:157` | 注释自认"loader reads it but zeroes it" |

- **改法**：要么接线、要么删键并在启动期 WARN；**最不可接受的是"解析成功 + 单测固化 + 运行期静默无效"**（`enable_ioc` 就是这种）。

**P2-1 PnL 口径三处不一致** ✅

- `OptionData::getMid()`（`OptionData.h:106`）单边缺失时**回退 `last`**；而 `PnlTracker::onPriceUpdate`（`PnlTracker.cpp:24-26`）要求 `bid>0 && ask>0` 否则直接 return → 单边行情时段 unrealized PnL **静默停更**；
- `PnlTracker` 同时算 FIFO 实现盈亏（`.cpp:96`），但 `getFifoRealizedPnl()`（`.h:71`）**只有测试在调**（`test_enhancements.cpp:1333`、`test_pnl_checkpoint.cpp`），生产路径一律用均价口径 `getCurPnl()` → 一套算了不用的口径；
- **改法**：明确对外口径（建议：对外用均价 mark-to-mid + 明确 stale 标记；FIFO 仅用于对账报表并标注差异），或删掉未消费的一套。

**P2-2 IV 失败哨兵在价差字段上不可区分** ⚠️（`OptionPricer2.cpp:1107/1120/1155` 失败置 -1/-2/-3，`:1161` 价差 = iv_ask - iv_bid 恒为 0）——建议失败时置 NaN 并让下游显式判定。

**P2-3 `check_markets` 两侧合并为单一 UPDATE_TYPE** ⚠️（`check_markets.cpp:44-57`）——当前仅用于排序（`ControllableTradingGrid.cpp:353,447`），实际下单按 desired 逐边构造，**尚未丢单**；但若未来改为按 utype 决策会丢边，建议改成按边掩码结构。

**P3 252/365 双日历 + theta 传 rate=0** ✅/⚠️

- `ExpiryData.cpp:176`（T 用 252）与 `:107`（贴现用 365）并存；`BlackCalc` 的 `thetaPerDay` 同一式内混用；唯一调用点 `OptionPricer2.cpp:906` 传 `rate=0` → 贴现衰减项恒为 0，而贴现因子本身用 r=0.03。
- 源项目同款（`BlackCalc.cc:147-151`、`ExpiryData.cc:98,293`）。**（18:49 复核："源项目同款"不是淡化理由）** 真正的理由是：theo 与 IV 反解共用同一 T，口径自洽；实质问题只有 theta 传 `rate=0` 与贴现用 `r=0.03` 不一致。严重度仍 P3，但应统一并让 theta 传真实利率。

**P3 单腿对冲目标 delta 被截断为整数** ⚠️（`OptionHedgeCoordinator.cpp:188` `static_cast<int32_t>(m_targetDelta)`，而 `setPortfolioTargetDelta(double)` 接受小数）——建议改 `Config::targetDelta` 为 double。

### 3.3 业务上做得好的地方（勿误改）

- **失效降级链闭合**：无 forward/无 fit → `setPriced(false)`（`OptionPricer2.cpp:930-934`），下游三处统一消费（CTG 不报价 `ControllableTradingGrid.cpp:305`、scanner 不派发 `OptionScanCoordinator.cpp:38-40`、复合定价跳过 `CompositeOptionPricer.cpp:473`）。
- **报价生成纵深防御**：新鲜度+输入合法性门、深度门、中心钳制、teenie/passive 触价限制、交叉对整对撤销、panic 最后清空；OQM 侧还有 STP。
- **拒单阶梯语义**按 entrust 失败计数（而非新单计数）并带静默窗口自愈（`OptionQuoteManager.cpp:203-250`）。
- **在途/丢单防护**：撤单超时重发与 presumed-dead（`.cpp:991-1043`）、对冲在途超时释放（`OptionHedgeCoordinator.cpp:255-275`）、`onOrderRejected` 补齐无终态回报的缺口。
- **自有标的 fail-closed**（`OptionGrid.cpp:815-828`）防止远月被前月脏价污染。

---

## 4. 代码实现维度

### 4.1 并发正确性

| 项 | 结论 | 证据 |
|---|---|---|
| 双队列模型 | MD 走 SPSC 无锁环、trader 走互斥队列，控制类（Session/Channel/Entrust/Custom/Timer）绕过容量门永不丢弃；交易类背压最多等 20ms 后丢弃并计数 | ✅ `OptionAsyncEventProcessor.cpp:205-215`、`:287-320` |
| 批内去重 | tick 按合约收敛为最新；trader 事件保序（position/trade 顺序敏感，已修） | ✅ `.cpp:500-560` |
| 公平性 | trader 配额 256/1024 先出，超额回插队首保 FIFO | ✅ `.cpp:415-437` |
| **问题 C1** | `has_events()` 恒 true 且无调用方（死代码） | ✅ `.cpp:371-378` |
| **问题 C2**〔P3，19:20 由 P1 下调〕 | worker `wait_for(100µs)` 轮询 + 三个 notify 点均不持锁 → 漏通知窗口，最坏 100µs 额外延迟（相对 100ms 源头合并可忽略） | ✅ `.cpp:215`、`:326`、`:168`、`:398-405` |
| **问题 C3** | `dispatchEvents` 用**单个 try** 包住 trader/timer/tick/`on_batch_complete` → 任一回调抛异常，该批剩余事件与 `on_batch_complete` 全部跳过，且事件已出队（事实丢失、本批不报价/不同步持仓） | ✅ `.cpp:500-570` |
| **问题 C4** | `AsyncEvent` 是**全字段结构体而非 union**（tick/timer/trade/order/session/position/channel/entrust 同时存在），单事件体积远大于必要，逐事件 move/copy 成本偏高 | ✅ `OptionAsyncEventProcessor.h:150-180`（体积未实测 ⚠️） |
| 网格锁 | `OptionGrid` 仅在创建/部分读路径加 `shared_mutex`（`OptionGrid.cpp:348` unique、`:313` shared），`onTick` 里遍历 `m_expiries` 未加锁——依赖"worker 单写者"约定，无编译期强制 | ✅ 读码确认；⚠️ 未来新增读者即破 |
| 框架 API 线程 | worker 线程上调用 `_ctx->stra_post_order/stra_cancel` | ✅ 调用点 `HftOptionStrategy.cpp:4624/4821/4828`；框架侧线程安全性 ❌ 未审阅 |

### 4.2 性能热路径（✅ 我逐点读码）

1. **`OptionGrid::onTick` 每个标的 tick 产生 1 + N_expiry 次堆分配**
   ```cpp
   // OptionGrid.cpp:265,270
   const std::string gm = contractMonthOf(stdCode);              // 每次标的 tick 一次分配+解析
   const std::string em = std::to_string(exp).substr(2);         // 每个回退 expiry 再一次
   ```
   标的 tick 频率高、expiry 数量多时，这是稳定的小对象分配源；可用 `std::string_view` + 预计算表消除。
2. **tick 回调每 tick 构造 `std::string`**：`dispatchEvents` 里 `_cbs.on_tick(std::string(code), *tick)`（`OptionAsyncEventProcessor.cpp:561`），标准合约代码通常超过 SSO 阈值 → 每 tick 一次堆分配；回调签名可改为 `std::string_view`。
3. **每批重建 `unordered_map<string_view, const TickData*>`** 并 `reserve(64)`（`.cpp:551-557`）——可复用成员变量。
4. **OpenMP 并行定价确实存在且被正确门控**：`OptionPricer2.cpp:543-558` 在 `config().use_parallel_for` 为真时 `#pragma omp parallel for schedule(dynamic,4)`；`libgomp` 的 NEEDED 是合理的（**纠正"OpenMP 死依赖/零 pragma"的说法**）。
5. `on_tick` 在 MD 回调线程上每 tick 调 `stra_get_date()` + `ctxTimeSeconds()` 做 100ms 源头合并（`HftOptionStrategy.cpp:4350-4369`）——开销可接受，但 timer 合并状态是非原子成员（仅该线程访问，无竞态）。

### 4.3 异常与错误处理

- **批级原子性缺失**（见 C3）：建议改为"每个回调独立 try + 批尾无条件执行 `on_batch_complete`"，并对丢弃的事件计数告警。
- **求解失败语义模糊** ⚠️：Brent 无括号抛 `runtime_error`、调用处 `catch(...)` 整组置 -3（`OptionPricer2.cpp:1154`）；迭代耗尽时 `return b`（best-effort，无收敛标志）；`GvvVolCurve` 求解失败 `return 1.0` 静默回退 ATM。建议区分"无解 / 未收敛"，未收敛的点应拒绝进入拟合而非静默取值。
- **IV 哨兵与价差字段混淆** ⚠️（见 §3.2 P2-2）。

### 4.4 测试与构建（✅ 实测）

| 事实 | 数值/结论 |
|---|---|
| tests/ 文件数 / 行数 | 25 / **10,509** |
| 已注册 CTest | **24**；只构建不注册：`test_replay_benchmark`（无断言的延迟 harness）、`test_ema_slope_calibration`（数据依赖） |
| 测试框架 | 自定义断言宏（无 GoogleTest），`test_enhancements.cpp` 单文件 4,622 行 / ≈84 个用例 |
| **核心热路径无端到端直接断言** | `computeOurMarkets`、`computeImpliedValues`、`__getBestSyntheticPrice`、`worker_loop` 在 tests/ 中**零命中**（✅ grep 全目录）。**限定（19:20 复核，见 §10.1-4）**：它们依赖的纯函数已有单测——`quote_risk::*`（✅ `test_enhancements.cpp:3916-3919` `test_quote_risk_helpers()`；`test_ctg_ranking.cpp:93,100` `withdrawCrossedPair`）、`check_markets` / MultiMarket / OptionGreeks（✅ `test_ctg_ranking.cpp` 7 个用例）。准确说法是**缺端到端直接断言**，不是零覆盖 |
| CTG 排序/TPS | `test_ctg_ranking.cpp` 7 个用例为 check_markets/multimarket/depth/EMA/pricesize/greeks/update_types——**排序与 TPS 限流本体无直测**。**新增发现（19:20）**：该文件头 `:3-11` 自称 Unit tests for ControllableTradingGrid ranking algorithm and TPS limiting 并列出 6 条（rankOption 类型权重、isBest 因子、crossing 用 mid、rankFuture 7 因子、TPS 限流、panic 清期权留期货），**实际一条都没有实现**（✅ 7 个用例实为 `:37,110,135,181,207,233,267`）——注释漂移，会让读者误以为排序已被覆盖 |
| 波动率曲面 | `GvvVolCurve` 有拟合参数回收断言（`test_enhancements.cpp:1645-1663`）——覆盖尚可 |
| 性能回归 | 无（benchmark 未注册、无断言）；源项目有 3 个 perftest 基准 ⚠️ |
| 编译选项 | `-Wall -Wextra -Wno-unused-parameter`（`CMakeLists.txt:289`），框架头 `-isystem`；**未开 `-Wshadow` / `-Wmisleading-indentation`** |
| ABI 覆盖 | 121 个头纳入哈希；磁盘上另有 `ListedStrikeFinder.h`、`QuoteRiskHelpers.h`、`TradingStateArbiter.h` 未纳入（✅ 实测） |

### 4.5 代码实现问题清单（按严重度）

| 级别 | 问题 | 证据 | 修法 |
|---|---|---|---|
| P2 | 死代码：`computeOurMarketsFuture` 多余声明（曾误判为 P0，见 §2.2 B1 与 §8） | ✅ `CompositeOptionPricer.cpp:1503-1504` + 编译器双告警 | 删两行；CI 加 `-Wshadow` |
| P1 | 批级异常吞掉 `on_batch_complete` 与同批剩余事件 | ✅ `OptionAsyncEventProcessor.cpp:500-570` | per-callback try + 批尾强制执行 |
| P3 | worker 100µs 轮询 + 漏通知窗口（**19:20 由 P1 下调**，见 §10.1-2） | ✅ `.cpp:215`、`:326`、`:398-405` | 持锁 notify 或改 eventfd；**不可直接删超时**——它是当前唯一兜底（`has_events()` 恒 true 且无调用方） |
| P2 | tick 热路径堆分配（`std::string(code)`、`contractMonthOf`、`to_string().substr(2)`） | ✅ `.cpp:561`、`OptionGrid.cpp:265,270` | 改 `string_view` + 预计算 |
| P2 | 死代码：`has_events()`、`__compute_interesting`、`riskFreeRateConfigured` | ✅ `OptionAsyncEventProcessor.cpp:371`、`CompositeOptionPricer.cpp:979`（无调用方）、`OptionConfigLoader.h:26` | 删除或接线 |
| P2 | 核心报价/IV/合成远期/CTG 排序无直测 | ✅ tests/ grep | 补 4 组直测（见 §6.3） |
| P2 | ABI 校验在 configure 期冻结 + 3 头未纳入 | ✅ 实测 | 构建期 stamp + 补清单 |
| P3 | `AsyncEvent` 非 union，单事件体积偏大 | ✅ `OptionAsyncEventProcessor.h:150-180` | 改 `std::variant`/union |
| P3 | `if` 守卫单语句的缩进陷阱 | ✅ `HftOptionStrategy.cpp:1541-1543` | `-Wmisleading-indentation` |
| P1 | ToxicitySignal 按合约毒性检测恒不触发（两处独立缺陷） | ✅ `Signals/RiskSignals.cpp:36-49`（自比较）、`:53-56`（反向计数首元素即 break） | 见 §10.2.1；生产已 `enable: true`（✅ `dist/WtRunnerOption/config.yaml:262-263`） |
| P3 | 前端 cmdSeq 跨通道撞号（14 处 `Date.now()%100000`） | ✅ `ui/optiontrader-ui/frontend/src/**` 14 处 vs `middleware/main.py:55-58,113` | 见 §10.2.2；由 middleware 统一分配 |
| P3 | `test_ctg_ranking.cpp` 文件头宣称覆盖排序/TPS 但未实现（注释漂移） | ✅ `:3-11` vs `:37,110,135,181,207,233,267` | 更正文件头，或补上排序/TPS 用例 |

---

## 5. 与源项目对比：尚未移植 / 明显弱化的能力

### 5.1 optioncore 层对照（源 49,502 行 vs 当前 ~4.3 万行核心）

| 源模块 | 源职责（据代码） | 当前项目 | 状态 |
|---|---|---|---|
| CompositeOptionPricer (2,709) | 做市主定价器 | `CompositeOptionPricer.cpp`(2,241) | 已移植+扩展 |
| **CompositeMMPricer (2,411)** | MM 专用：timer_mode on/off/flat/close、`enable_fill_cancelall`、`limit_price_ticks`、`max_delta_contracts`、`primary_delta_thresh`、`primary_marktomarket_thresh`、`quotes_predictors_tables`、`vol_calc_window`/`vol_sample_window`/`vol_roll_ema_period` | 无 | **缺失**（✅ 上述参数在源 `CompositeMMPricer.cc` 均被消费） |
| **LpSolver (784)** | lp_solve 组合优化：总/分月/主力希腊约束 + 单笔/分月 size 约束 | 无 | **缺失**（✅ 源 `LpSolver.h:48-59`；源 optiontrader `SimplexScanner.cc:274-285`、`GarchScanner.cc:424-452` 真在用） |
| OptionPricer3 (994) + GarchSimulator (350) | GARCH 随机波动率 + MC 路径（S/S_up/S_dn） | `GarchLiteEstimator.h`（EWMA/GARCH 递推）、`GarchScanner` | **弱化**（无 MC/情景矩阵） |
| BSplineVolCurve (235) | GSL B 样条曲面 | 无 | 缺失（需自写，deps 无 GSL） |
| CubicSpline / Exponential / Stepped / Polynomial 曲线 | 曲面族 | 仅 GVV/Linear/Power | 部分缺失（无外部依赖，易补） |
| OptionValueWriter (429) | 逐合约快照 **33+ 列**（our_bid/our_ask/our size、mkt 档位、forward、vol_curve_in_use、fut_sprd、vol_sprd、mkt/our bid/ask vol、theo_vol2、maturity、fees、vega_tw） | `OptionValueWriter.cpp:53-69` **17 列**（无 our 侧报价与尺寸、无 forward/maturity/曲面标识） | **弱化**（✅ 两边表头逐列比对） |
| OptionScenarioEvaluator/Writer | fwd/vol bump 逐合约**重定价** | `StressAnalyzer`（希腊线性近似） | **弱化** |
| HistVolCalculator / HistSpreadCalculator | 历史波动率 / 价差波动率 | 无 | 缺失（需 K 线数据源） |
| OptionTradingStatsManager | 平均买卖波动率 | `QuoteStatistics.cpp` | 部分替代（且更强） |
| CompositeSpreadPricer1-4 / SprdPricer / CommPricer / Otc / Crypto | 价差、跨期、商品、OTC、加密 | 无 | 缺失；**仅跨期（4）值得借鉴**，OTC/Crypto 不适用 |

**源项目参数"是否真被消费"的甄别**（✅ 我逐键 grep 源 .cc/.h，排除 autogen/XML）：

- **源项目真在消费、当前项目缺失** → 值得讨论移植：
  `desired_pos_fraction` / `desired_pos_window`（目标持仓）、`max_size_ahead` / `max_size_ahead_inside`（盘口排队量门）、`interesting_ticks_opt` / `interesting_ticks_fut`、`wgt_sizebias`（size bias alpha）、`risk_tolerances`、`rp_quote`、`risk_prem_fut`、`log_our_prices`。
- **源项目同样未实现（只在 XML 声明）** → 不应算"未移植"：`max_risk_d` / `max_risk_v`（仅 XML）、`active_delta_interval` / `active_vega_tw_interval` / `passive_*`（仅 XML + testbench lua）、`fwd_premium_indifference_thresh`（0 次）、`spot_instrument`（0 次）。
- **源项目已停用**：`sticky_force` / `sticky_max_ticks`（`CompositeOptionPricer.cc:1642-1644` 被注释）。
- `trading_intervals` 在 Comm/Crypto pricer 消费，期权主 pricer 未用。

### 5.2 optiontrader 应用层 + 支撑库对照

| 源能力 | 源证据 | 当前项目 | 状态 |
|---|---|---|---|
| 策略装配形态 | `OptionTraderStrategy` 760 行 .cc / 205 行 .h（Subscription + PropertyManager + CommandServices + TriggerListDriver） | `HftOptionStrategy` 6,732/905 | **结构退化**（✅ 两边读码） |
| PropertyManager（类型化属性 + 变更事件 + 只读属性 + 新日复位） | `stratlib/PropertyManager.h:25-56,118-152` | `ParamRegistry.h`（仅 double + perExpiry） | 弱化 |
| notifiable<T>（赋值即通知 + 去重） | `stratlib/notifiable.h:76-118` | 无（手动回调） | 缺失 |
| CommandRegistry（子命令路由 + trace） | `stratlib/CommandRegistry.h:21-56` | `CommandBus.h`（扁平 map） | 弱化 |
| **ISignal 框架**（状态向量 / 状态名 / `isOK` / 最近变更时间 / 监听订阅 / desc 元数据） | `signals/ISignal.h:42-92` | `Signals/ISignal.h:26-59`（仅 onTradeTick/onFill，返回标量调整量） | **缺失**（✅ 两边读码） |
| SignalManager（多信号加权 + 优先级 + `checkSignalsOK` 健康门） | `signals/SignalManager.h:60-100` | `AlphaSignals.cpp:331-337`（7 个 alpha 各自读 cfg `weight`，如 `:100`；**无 manager 级加权/优先级/健康门**） | **缺失** |
| **订单流/盘口类信号**（OFI、TradeBias、AlpEMA、SigSnap 等约 200 个 `Sig*`） | `signals/SigOFI.h`、`SigTradeBias.h`、`alphas/AlpEMA.h`；**源生产配置启用证据** `optiontrader/examples/000300/model.lua` | **部分已有**（`VegaFlow`/`DeltaFlow` 为逐笔成交流 alpha，✅ `AlphaSignals.cpp:117-130,169-178`）；**缺盘口挂撤队列驱动的 OFI 与多档深度信号** | **部分缺失**（20:05 更正：原写「无 / 7 个全为持仓价差远期类」失真） |
| 预测框架（≈25 个 predictor、TriggerEngine 消息触发+超时、PredictorFactory、SignalsPredictor 坏信号暂停） | `stratlib/prediction/*` | `Predictor.h`（TriggerEngine 为纯定时器；`SignalsPredictor` 是硬编码 EMA α=0.3） | **缺失/降维**（✅ 读 `Predictor.h:34-95`） |
| PredictionEvaluator 多 horizon(1s/15s/180s) + R² | `stratlib/PredictionEvaluator.h:22-97` | `PredictionEvaluator.h`（单 horizon hitRate/MAE + scanner IC） | 弱化（✅ 两边读码；当前多了 scanner IC 是加分项） |
| StatsTracker（决策时快照 → 事后归因） | `stratlib/StatsTracker.h:82-135` | `MmMetrics.h`（只记成交时 mid） | 缺失（markout 归因链断裂） |
| OrderCounter / CancelCountReporter | `stratlib/OrderCounter.h`、`CancelCountReporter.h` | 分散在 `OptionQuoteManager`、`QuoteStatistics`、`RiskFilterChain` | 弱化（口径不统一） |
| math：KalmanFilter / VolatilityFilter / EMAFilter(含成交量加权) / RollingWindow | `quantbox/math/*` | `GarchLiteEstimator`（纯 EWMA）、各处手写 deque | 缺失 |
| ManualOrderManager / ExecMode / ActivityServer / OptionTraderProperties | `optiontrader/*` | `OptionCommandHandlers` / `TradingState` / `UiBridge` / `ParamRegistry`+ `HotParamStore` | 已移植或已超越 |
| longbeach 事件系统 / Lua 装配 / SQLite 属性表 / DB 型 predictor | — | — | **不建议移植**（等于重写引擎或引入重依赖） |

> ⚠️ 重要限定（来自子代理并经我复核逻辑合理）：源 optiontrader 自身**并未启用** OrderCounter（`optiontrader.cc:303` 处于注释状态），StatsTracker/OrderMarketTracker/BookReporter 在源 optiontrader 也未接线。这些属于 stratlib 层可用能力，"值得做"的理由是当前项目自身需要，而非"源项目期权已验证有效"。

### 5.3 值得移植清单（按价值排序）

| # | 能力 | 源证据 | 当前缺口 | 难度 | 最小可行做法 |
|---|---|---|---|---|---|
| 1 | **LpSolver 组合级希腊约束优化** | `LpSolver.h:48-59`；`SimplexScanner.cc:274-285`、`GarchScanner.cc:424-452` | 风险处置只有报价偏移 + 期货 delta 对冲 | 中（lp_solve 可内置，无 Lua/QuantLib 依赖） | 先做"减险扫描器"：希腊越界时求最优减险组合，接 `RiskFilterChain` 前检；带 `test_Simplex` 式单测 |
| 2 | **盘口排队量报价门** | `CompositeOptionPricer.cc:1754,1790,1792`（`get_size_at_price` / `get_size_ahead` vs `max_size_ahead(_inside)`） | `__compute_interesting` 是**死代码**（✅ 无调用方），场外报价一律放行 | 低（当前已有五档盘口入 `OptionData`） | 接线 `__compute_interesting`，用现有五档深度算 size_at_price / size_ahead |
| 3 | **订单流 / 盘口类 alpha（OFI、TradeBias、AlpEMA）** | `SigOFI.h`、`SigTradeBias.h`、`alphas/AlpEMA.h`；源生产配置 `model.lua` | **已有逐笔成交流 alpha**（`VegaFlow`/`DeltaFlow`，✅ `AlphaSignals.cpp:117-130,169-178`）；**缺盘口类**（20:05 更正：原写「全是持仓/价差/远期类、无独立信息源」失真） | 中（需 `ISignal` 增 `onBookChanged`） | 先实现 OFI（ΔbidSz−ΔaskSz 多档 EMA）；TradeBias 与现有 `VegaFlow`/`DeltaFlow` 的 `tradeSign(price, theo)` 高度重叠，**先评估是否需要**，不默认移植 |
| 4 | **ISignal 框架升级**（状态向量/状态名/`isOK`/最近变更/权重表） | `signals/ISignal.h:42-92`、`SignalManager.h:96` | 无健康门、无权重表、不可观测 | 低-中 | `ISignal` 增 `isOK()`（默认 true）+ 连续无效 N 次关 alpha 并告警；权重改为 JSON 表 |
| 5 | **预测评估多 horizon + R²** | `stratlib/PredictionEvaluator.h:22-97` | 单 horizon 无法判断信号时间尺度 | 低 | `PredictionEvaluator` 改 horizon 数组，逐 horizon 输出 hitRate/MAE/R² |
| 6 | **决策归因快照**（StatsTracker 思路） | `stratlib/StatsTracker.h:82-135` | `MmMetrics` 只记成交时 mid | 低 | 下单路径记 `DecisionSnapshot{code,ts,mid,theo,delta,vega,pos}` 并与 fill 关联 |
| 7 | **OptionValueWriter 列补全** | 源 `OptionValueWriter.cc:59-90`（33+ 列） | 17 列，无 our 侧报价/尺寸/forward/maturity/曲面标识 | 低 | 扩表头与取值；为回放复盘提供可核对的做市证据 |
| 8 | **teenie 的盘口尺寸条件** | 源 `CompositeOptionPricer.cc:1799-1812`（`if (mkt.sz() < our_sz) teenie_amt = 0;`） | `teenieCapPrice`（`QuoteRiskHelpers.h:106-113`）只看价格不看尺寸 | 低 | 加 `mktSize/ourSize` 参数 |
| 9 | **曲面族扩容 + 情景重定价** | `BSplineVolCurve.h`、`OptionScenarioEvaluator.h:42-88` | 仅 3 条曲线；压力测试是希腊线性近似 | 低（CubicSpline/Exponential/Stepped/Polynomial 无依赖）/中（BSpline 需自写） | 先补无依赖曲线做拟合兜底与交叉校验；情景分析改逐合约重定价 |
| 10 | **成交量加权波动率 + RollingWindow 工具** | `math/EMAFilter.h:62-95`、`RollingWindow.h:12-60` | `GarchLiteEstimator` 无量权重；各处手写 deque | 极低 | 给 `GarchLiteEstimator::update` 加 size 权重；抽 `RollingWindow` |
| 11 | CompositeMMPricer 的会话模式（timer_mode on/off/flat/close、fill_cancelall、limit_price_ticks、primary 阈值） | `CompositeMMPricer.cc`（✅ 参数均被消费） | 只有 B4 停复 + 收盘 flatten | 中 | 按需逐项引入，先做 `limit_price_ticks` 与 `enable_fill_cancelall` |
| 12 | `desired_pos_fraction` 目标持仓机制 | `CompositeOptionPricer.cc`（✅ 被消费） | 无目标持仓概念 | 中 | 与现有 `targ_delta/targ_vega` 打通 |

### 5.4 不建议移植

- **Lua/luabind 装配体系**（`SignalsLib.lua`、`SignalSpec`、`model.lua`/`weights.lua`）：当前 JSON/YAML + `WTSVariant` 已足够。
- **longbeach 事件系统**（`Subscription`/`ListenerList`/`ClockMonitor`/`TriggerListDriver`）：等于重写 WonderTrader 引擎回调层。
- **SQLite 属性表**：`hot_params.json` + 审计日志已够；只借"类型化 + 变更事件"。
- **DB/服务型 predictor**（Borealis/GregBB/TT/CY/Lava）：依赖外部服务。
- **OTC / Crypto / Comm 全套 pricer**：业务不适用。
- **Matlab/Excel 权重文件、CachedSignal 传输栈、完整 Calendar（DB 驱动）**。

### 5.5 当前项目已超越源项目之处（重构时勿删）

1. **线程模型**：异步单写者 + 双队列 + 控制类豁免 + 公平配额（源为单线程同步回调）。
2. **回放验证体系**：golden 结构基线 + 运行时 error 分类门禁（源只有单测）。
3. **UI/遥测**：`UiBridge`（JSON Lines 回环 + 独立 IO 线程 + latest-wins）+ React SPA（源只有裸 TCP 活跃度）。
4. **风控过滤链**：`RiskFilterChain` + `RiskLimitsEx` + `PositionGuard` + `IssuedOrderRegistry` + `OrderJournal`（源 OptionRisk 只汇总希腊）。
5. **交易状态机**：`TradingState`（含 Recovering/GetFlat/SessionStopped）+ `ChannelRecoveryController`（源 `ExecMode` 仅 4 枚举）。
6. **组合单**：三类 + 增量腿对冲 + 腿超时（源 `ComboOrder` 基类 `checkDone` 恒 false）。~~失败回滚~~ **已更正（18:49 复核）**：失败回滚只有 `SynComboOrder::markFailed` 调 `unwindResidual()`（`ComboOrders.cpp:513-514`）；`SpreadComboOrder::markFailed`（`:173-181`）仅 `cancelAll()`，Simul 无 unwind——与本报告 §3.2 P1-4 同一事实，"勿在重构中误删"的前提不成立。
7. **热参/配置体系**：`ParamRegistry` + `HotParamStore` + `ComponentSchemas` + `ConfigValidator`。~~（源为 Lua 静态配置 + autogen）~~ **已更正（18:49 复核）**：源项目有完整的运行时类型化属性系统 `PropertyManager`（`stratlib/PropertyManager.h:24-56`：变更事件 `changeEventSource`、refresh 回调、SQLite 持久化、有效性位、订阅），不只是"Lua 静态配置"；本报告 §5.2 也已把 PropertyManager 列为"当前弱化"（`ParamRegistry` 仅 double + perExpiry）。准确说法是：**本项目在 schema 单一权威与热参两段式应用上更好，源项目在类型化属性 + 变更事件订阅上更强**。
8. **报价统计**：`QuoteStatistics`（双边时长、加权价差、fill/cancel/reject 率、报价延迟）远细于源。
9. **对冲编排**：多腿（每 expiry 独占腿 + 共享残差腿）+ 冷却 + 在途抑制。
10. **合成远期/标的口径**：`ExpiryData` 的 synthetic forward / good points / 标的类型。~~（源无）~~ **已更正（18:49 复核）**：源项目同样有 `getAtmForward` / `__getBestSyntheticPrice`（`OptionGrid.h:217,306`、`OptionGrid.cc:335,350`），good points 也在源 `OptionPricer2Params`（`vol_fitting_good_points_thresh`）——当前项目是移植而非首创，只有"标的类型/自有标的 fail-closed"这一层是新增。

---

## 6. 优化提升方案

### 6.1 阶段 0 — 止血与清理（建议 1–2 天，每项独立可验证）

| 项 | 动作 | 验收 |
|---|---|---|
| S0-1 | 删除 `CompositeOptionPricer.cpp:1503-1504` 死代码声明（**非功能缺陷**，原判断已复核推翻） | 编译零告警（含 `-Wshadow`）；补一条期货腿 ask 收缩的单测作为回归保护 |
| S0-2 | 修 `StressAnalyzer` vega 单位（×100 或改 `vol_shock` 语义）并同步 `tests/test_stress.cpp` | 用真实 Greeks 输入的对照断言（5 点波动率冲击的 PnL 量级正确） |
| S0-3 | `OptionTimeService` 跨日判定改为"任意显著回退"或按交易日推进；`resetClock` 真正 rebase | 新增单测：纯日盘品种 15:00 → 次日 09:30，`nowSeconds()` 单调递增；EMA 不冻结 |
| S0-4 | 组合单残腿：`SpreadComboOrder` 复用 `unwindResidual()`；`SimulComboOrder` 发送失败立即 `cancelAll()`；调用方处理 `PartialSend` | 单测覆盖"leg1 部分成交 + leg2 失败"与"Simul 部分发送"两条路径 |
| S0-5 | 清理静默失效配置：`enable_ioc`、scanner `priority`、`max_spread/min_size`（EdgeScannerBase 系）——接线或删键 + 启动 WARN | 启动日志对未消费键打 WARN；`test_config_schema` 增加"schema 键必须被消费"的静态检查 |
| S0-6 | CI 增加 `-Wshadow -Wmisleading-indentation` | 编译零告警 |
| S0-7 | 期货腿单笔量上限改 `min(max_qsize, 持仓余量)`（当前用 `max_pos_fut` 相当于无单笔上限；样例配置 `max_pos_fut=10 / max_qsize=5`） | 单测：给定 `max_qsize=5, max_pos_fut=10`，期货报价量 ≤5 |
| S0-8 | `FUTQMODE off` / UTD inactive 时不再 `continue`，改为清 desired 让 `check_markets` 产生 UT_CANCEL（与期权腿、disabled 分支一致） | 单测：UTD inactive 且有 current market → 产生 UT_CANCEL 并撤单 |
| S0-9 | 补齐重试缺口：重试预算耗尽 / 非拒单型失败 / 静止批次（`drainPendingQuotes:689` 早退）仍能补单；建议 CTG 改读 OQM `m_orderMarketTracker` | 单测：撤单成功 + 新单失败后，下一批仍能补单；静止批次仍执行 TTL |
| S0-10 | 修 `ToxicitySignal` 两处缺陷：① `onFill` 的 resolve 循环必须跳过刚 push 的新记录（否则自比较恒 `adverse=false`）；② 反向计数循环对 `resolved==false` 的记录应 `continue` 而非 `break`（否则最新记录永远截断计数）。另建议判定基准由下一笔成交价改为 mid/theo | 单测（**19:41 修正笔数**）：在「下一笔成交价判定上一笔」的模型下，N 笔成交最多只能 resolve 出 N−1 笔不利记录（最后一笔尚无下一笔可判定），而 `max_adverse_fills` 默认 3、`panic_adverse_fills` 默认 6。因此 widen 用例需 **4 笔**（买 100 → 98 → 96 → 94，得 adverseCount=3 ≥ 3，`getWidenFactorByCode(code)` 返回 2.0），panic 用例需 **7 笔**（得 adverseCount=6 ≥ 6，`getAction()==Panic`）；3 笔与 6 笔分别只能得到 2 与 5，达不到阈值。若同时采纳 markout 改造（判定基准改 mid/theo），则用例改为「成交后注入后续 mid/theo 采样再判定」，不受 N−1 约束 |
| S0-11 | 前端 cmdSeq 统一由 middleware 分配（转发浏览器帧时重写 cmdSeq 并回映射），或给 ack 加来源标识，使 `_pending_acks` 只被 middleware 自己发出的命令唤醒 | 单测：REST `/api/param` 在途时注入一条 cmdSeq 相同的浏览器 ack，REST 等待者不被唤醒 |
| S0-12 | **（20:05 新增）`FrontFutSkewSignal` 遗留量纲**：`getVegaAdjust`（✅ `AlphaSignals.cpp:270-276`）把**标的 bps** 直接送进 vega 通道，代码注释自认「Legacy dimension: bps-of-underlying consumed by the vega channel. Bounded pending a clean re-derivation」；且 `:275` 与 `FrontAtmvFlow:302` 仍保留 `/sqrt(mat_adjusted)`，与 `VegaFlowSignal:141-142` 明写「NOT divided by sqrt(maturity): maturity belongs to the target contract and is applied via its vega」直接矛盾。**生产已启用**（✅ `dist/WtRunnerOption/config.yaml:245-247` `FrontFutSkew enable: true, weight: 0.25`），不是潜伏项 | 先把该 alpha 的 vega 通道量纲重新推导（回放标定）；在推导完成前，二选一：`enable: false` 或把权重降到不影响报价的量级。**不要在未标定前直接放大 `max_skew_bps`** |

### 6.2 阶段 1 — 基础加固（1–2 周）

**架构**
- A1 事件管线加固：per-callback try + 批尾强制 `on_batch_complete`；唤醒改为持锁 notify 或 eventfd；删除 `has_events()`；tick 回调改 `std::string_view`。
- A2 ABI 机制修复：哈希改构建期 stamp 注入（或 `CMAKE_CONFIGURE_DEPENDS`），把 `ListedStrikeFinder.h`、`QuoteRiskHelpers.h`、`TradingStateArbiter.h` 纳入清单。
- A3 插件边界：显式链接 `WTSUtils`（或封装为 header-only），CI 加 `ldd -r` 门禁；修正 `CMakeLists.txt:324` 的失实注释。
- A4 配置单一入口：`init()` 的裸读全部迁入 `OptionConfigLoader`；删除 `riskFreeRateConfigured` 死字段；schema ↔ 消费点自动校验。

**业务逻辑**
- B1 统一 delta 口径：`totalDelta()` 改为复用 `m_pfuDelta`，per-expiry 视图另设只读接口；`BatchQuoteValidator` 与 pricer 风险偏移统一口径。**（19:41 补充）同一改动须一并处理 `secondaryHedgeCodes` 只注册不入聚合的口径分裂**：要么接线 `OptionExpiryGreeks::addSecondaryHedge`（当前零调用），要么删掉该配置键并启动 WARN——见 §3.2 同族缺口。
- B2 PnL 口径统一：mark-to-mid 明确 stale 语义（与 `OptionData::getMid()` 的 last 回退对齐）；FIFO 结果要么接入报表要么删除。
- B3 IV 失败语义：区分"无解/未收敛"，价差字段失败时置 NaN。
- B4 报价链正确性（来自专项复核）：`__getOptionCosts` 交叉项改 `abs(delta)` 并删 `:848` 死赋值；期货腿补成交防抖与手续费项（`UnderlyingTradingData::getFees(price)` 已存在）；`min_quote_qty` 不得越过剩余额度、缩量改 round（`ceil` 使 1 手时失效）；theo<1tick 时 `eraseBids()` 而非写 0 价买单。
- B5 报价义务与风险响应：单边盘口不停报（改用对手价 + parity 推参考价并加宽价差）；风险响应饱和——shift 被 clamp 到 ±halfSpread、软缩量默认关闭（`risk_shrink_start=1.0`）、`min_quote_qty=1`，`|pgn|>1` 后报价层**价格维度**无边际响应，应让 cap 随 `|pgn|` 递增并默认开启软缩量。**限定（19:20 复核，见 §10.1-3）**：`|pgn|≥1` 时并非只剩对冲器——`__computeQuoteSize`（✅ `CompositeOptionPricer.cpp:940-978`）仍受 `max_pos_stk - stk_pos` / `max_pos_opt - opt_pos` 硬持仓余量约束，`BatchQuoteValidator`（✅ `HftOptionStrategy.cpp:1809`）仍可否决整批，期货对冲器也在工作。准确表述是：**价格维度封顶；数量维度只有硬持仓余量上限（是总量约束，不随 `|pgn|` 渐进收缩）；批次否决与对冲器仍在工作**。原结论的核心（价格维度无边际响应）不变；成交 back-away 需加 `k×halfSpread` 护栏（当前不受约束，60s 窗口内的陈旧成交价可把报价钉在远离 theo 处）。
- B6 报价质量（超越源项目）：用现成 10 档深度（`OptionData.h:34-66`）实现期望收益排队门，替代源项目的二值门；teenie 改深度感知；vega 归一化改"按 delta 排序 + 前缀和"（精确且 O(n log n)）。详见专项复核 §7.2。

**代码实现**
- C1 热路径去分配：`OptionGrid::onTick` 的 `contractMonthOf`/`to_string().substr(2)`、`dispatchEvents` 的 `std::string(code)`、复用 `active_ticks` 容器。
- C2 补直测：`computeOurMarkets`（给定 grid+曲线 → 期望 bid/ask）、`computeImpliedValues`（四价齐全/单边/异常）、`__getBestSyntheticPrice`、CTG 排序与 TPS 限流、worker 批处理顺序与 `on_batch_complete` 兜底。
- C3 补性能回归门禁：把 `test_replay_benchmark` 升级为带阈值断言的 ctest（p50/p99 相对基线退化即失败）。

### 6.3 阶段 2 — 上帝类拆分（2–4 周，每块一提交 + golden 门禁）

| 目标组件 | 迁出内容（当前行号） | 预计减量 |
|---|---|---|
| `SessionScheduler` | `buildSessionHooks` 3849-4159 + B4 秒级状态 + close-flatten 6082-6103 | ~500 行 |
| `VolFitDriver` | `submitAsyncVolFit`/`publishAsyncVolFit` 5057-5202 | ~150 行 |
| `ExecutionAdapter` | `executeQuoteIds`/`executeOrderIds`/`executeCancel` 4569-4848 + `_forbiddenBackoff` | ~300 行 |
| `UiSnapshotBuilder` | `buildUiSnapshot` 6401-6695 | ~295 行 |
| `OptionCommandHandlers` | `registerCommands` 5819-6038 | ~220 行 |
| worker 回调拆分 | `setupAsyncCallbacks` 1561 行按事件类型拆成具名方法/类 | ~1000+ 行 |

**纪律**：每拆一块跑 `GOLDEN=1` 回放（结构基线逐字一致）+ ctest；拆分只搬运不改语义，行为变更单独提交。

### 6.4 阶段 3 — 按自身瓶颈排序的能力建设（**19:20 更正**：原写「源项目能力移植（按 §5.3 顺序）」，与 §9.3 的新顺序冲突；现按 §9.3 第 2 步「按需评估」执行，不按 §5.3 的价值排序）

- **LpSolver 减险**：先做"希腊越界 → 求最优减险组合"的扫描器，接 `RiskFilterChain` 前检；带 LP 单测。
- **排队量报价门**：接线 `__compute_interesting`（当前死代码），用已有五档深度；回放 A/B 观察成交率与逆向选择。
- **OFI / TradeBias alpha + ISignal 框架升级**：先加 `onBookChanged` 与 `isOK()` 健康门，再加权重表，最后上因子。
- **预测评估多 horizon + 决策归因快照**：为 alpha 灰度提供可标定的评估口径。
- **OptionValueWriter 列补全 / 曲面族扩容 / 成交量加权波动率**：低风险、见效快，可与上面并行。

### 6.5 优先级总表

**19:20 重写**。原表把 S0-1…S0-6 整体标 P0，但 S0-1 是已降级 P2 的死代码清理，而真正的 P0（S0-7 期货单笔量上限、S0-8 `FUTQMODE` 撤单）与 P1（S0-9 重试/TTL）都不在 P0 行；且与 §9.3 的「第 0 步：可测可评估」顺序冲突（核心直测必须先于任何改造）。

| 优先级 | 类别 | 项 | 工期 | 风险 | 验收 |
|---|---|---|---|---|---|
| P0 | 业务 | S0-2 vega 单位 ×100、S0-3 跨日时钟、S0-7 期货单笔量上限、S0-8 `FUTQMODE` 撤单 | 2–3 天 | 低–中（S0-3 触及时间基线） | ctest + 新增单测 |
| P0 | 实现（**前置**） | C2 核心直测：`computeOurMarkets` / `computeImpliedValues` / `__getBestSyntheticPrice` / CTG 排序与 TPS / worker 批序与 `on_batch_complete` 兜底 | 1 周 | 低 | 4 组直测全绿（§9.3 第 0 步：没有它，后续改动不可证伪；本轮多个 P0 正落在这些零直测路径上） |
| P1 | 业务 | S0-4 组合单残腿、S0-5 配置静默失效、S0-10 Toxicity 恒不触发、**S0-12 FrontFutSkew 遗留量纲（20:05 新增，生产已启用）** | 2–3 天 | 中（S0-10 改风控判定语义须先有直测；S0-12 需回放标定） | 单测 + 回放风险路径 triage |
| P1 | 业务 | S0-9 重试缺口与静止批次 TTL | 2 天 | 中 | 单测：撤单成功 + 新单失败后下一批仍补单 |
| P1 | 架构 | A1 事件管线（单 try 吞批 / 唤醒机制 / 删 `has_events()`） | 1 周 | 中 | `GOLDEN=1` 逐字一致 |
| P1 | 业务 | B1–B3 delta / PnL / IV 口径 | 1 周 | 中（口径变更影响风控阈值） | 回放 SOFT 事件分类计数不恶化 |
| P2 | 实现 | S0-1 死代码清理、S0-6 CI 告警开关、C1 热路径去分配、C3 性能门禁 | 1 周 | 低 | 编译零告警 + 批延迟 p50/p99 不退化 |
| P2 | 架构 | A2–A4 ABI / 插件边界 / 配置单一入口 | 1 周 | 低–中 | `ldd -r` 门禁 + ABI 构建期 stamp |
| P2 | 业务 | B4–B6 报价链正确性 / 风险响应饱和 / 报价质量 | 2 周 | 中–高（改报价行为） | 回放 A/B + 成交质量指标 |
| P2 | 架构 | 上帝类拆分 | 2–4 周 | 中 | 每块 golden + **成交级回归**（§9.4 盲区：golden 看不见成交与下单时序） |
| P3 | 实现 | S0-11 前端 cmdSeq 撞号 | 0.5 天 | 低 | middleware 统一分配 + 回归用例 |
| P3 | 能力 | 源项目能力（按 §9.3 第 2 步**按需**评估，不默认排期） | 按项 1–3 周 | 中–高（策略行为变更） | 回放 A/B + 成交质量指标 |

**执行顺序（19:41 补充，避免误读）**：上表把 C2（核心直测，1 周）与 4 个 P0 修复（2–3 天）并列在 P0 行，**不表示 P0 修复要等 C2 写完**。§9.4「直测先于任何改造」指的是**改造类改动**（阶段 1/2 的 A1–A4、上帝类拆分、B4–B6 等会改变行为的重构）必须先有直测作门禁；**4 个 P0 修复本身是缺陷修复，不受此约束**。落地方式：每个 P0 修复**随附各自的针对性回归单测先行合入**（vega 单位对照断言、跨日时钟单调性、期货报价量上限、UTD inactive 撤单），不等 C2 的完整端到端测试集；C2 的端到端集并行补齐。**明确不接受的读法**是「100 倍 vega 风控漏洞要等 1 周测试写完才修」——该修复当天即可合入。

---

## 7. 未能验证 / 不确定事项

1. ❌ **未执行构建与测试**：`/mnt/d` 为 drvfs，按仓库 AGENTS.md 的告警，增量编译可能产出混合布局 .o；本次未触发任何编译，测试相关结论来自源码与 CMake 静态核对。
2. ❌ **框架侧线程安全**：worker 线程调用 `_ctx->stra_post_order/stra_cancel` 是否线程安全未审阅（属 WtCore/WtUftCore）。
3. ⚠️ **`AsyncEvent` 实际 sizeof** 未实测（结构体含全字段，体积偏大是结构事实）。
4. ⚠️ 子代理报告但我未逐行复核的条目已就地标注：IV 哨兵价差（`OptionPricer2.cpp:1107-1161`）、`check_markets` 合并语义、Brent 失败语义、单腿对冲 delta 截断、源项目单测计数（14 文件/46 TEST）。
5. ⚠️ **源项目"线上收益"无实证**：LpSolver、CompositeSpreadPricer4、GarchSimulator 在源仓库未见配套回测产物，移植价值需自建回测验证。
6. ⚠️ `OptionGrid` 未加锁的 setter 依赖"单写者"约定，未来新增读者（如监控线程）即破坏前提——建议在类注释加显式告警或改为编译期约束。
7. ❌ 源项目 `optiontrader/examples/000300/model.lua` 的具体权重数值与信号组合未逐一核对（仅确认 OFI/TradeBias/AlpEMA 被启用）。

---

## 附录 A：本次实测命令与关键输出

```
# 1) ABI 哈希漂移（✅）
strings src/build_all/WtOptionCore/libWtOptionCore.so | grep -E '^[0-9a-f]{64}$'
  → b76a5ef27236edc21e152c042d34d418209e9f9e59ad966552d96a2f91f74295
按 CMakeLists 的 OPTION_CORE_HEADERS(121 个) 重算：
  → 42e704717e06830f7834ea739f997b9ff02f6fc1dafb76ec5f4f8eec97f34d0a
未纳入列表的磁盘头文件：ListedStrikeFinder.h, QuoteRiskHelpers.h, TradingStateArbiter.h, WtOptionCoreAbiCheck.h(校验器自身)

# 2) 插件符号边界（✅）
readelf -d libWtOptionCore.so | grep NEEDED
  → libboost_filesystem.so.1.74.0, libgomp.so.1, libstdc++.so.6, libm.so.6, libgcc_s.so.1, libc.so.6
nm -D --undefined-only libWtOptionCore.so | grep -E 'WTSCfgLoader|WTSLogger'
  → U WTSCfgLoader::load_from_file / U WTSCfgLoader::load_from_content / w WTSLogger::m_buffer

# 3) 测试注册（✅）
24 个 add_test；仅构建不注册：test_replay_benchmark, test_ema_slope_calibration
tests/ 中零命中（端到端入口）：computeOurMarkets, computeImpliedValues, getBestSyntheticPrice, worker_loop
  已有纯函数单测：quote_risk::*（test_enhancements.cpp:3916-3919, test_ctg_ranking.cpp:93,100）
  test_ctg_ranking.cpp 文件头自称覆盖排序/TPS，实际 7 个用例为 check_markets/multimarket/depth/EMA/pricesize/greeks/update_types

# 4) 源项目参数消费甄别（✅）
grep -rn '<param>' quantbox/strategy/optioncore optiontrader --include='*.cc' --include='*.h'（排除 autogen/XML）
  desired_pos_fraction(1) desired_pos_window(2) max_size_ahead(4) max_size_ahead_inside(2)
  interesting_ticks_opt(13) interesting_ticks_fut(29) wgt_sizebias(4) risk_tolerances(22) rp_quote(4)
  risk_prem_fut(2) log_our_prices(8) | max_risk_d/max_risk_v 仅 XML | fwd_premium_indifference_thresh(0) spot_instrument(0)

# 5) 规模（✅）
WtOptionCore .cpp/.h：53,678 行（tests 10,509）
HftOptionStrategy.cpp 6,732 / .h 905；setupAsyncCallbacks 1,561 行；[this] lambda 156 个
quantbox optioncore：49,502 行 / 221 文件；optiontrader：15,286 行 / 76 文件
```

## 附录 B：关键证据索引（file:line）

**P0 缺陷**
- 期货腿死代码声明（非缺陷）：`CompositeOptionPricer.cpp:1503-1504`（复核推翻，见 §2.2 B1、§8）
- 压力测试 vega 单位：`StressAnalyzer.cpp:19-20,45` ↔ `OptionPricer2.cpp:905` ↔ `OptionRiskData.cpp:66-67` ↔ `HftOptionStrategy.cpp:5271-5277`
- 跨日时钟回拨：`OptionTimeService.h:26-30,53` ↔ `OptionValues.h:105` ↔ `HftOptionStrategy.cpp:3854-3858`

**P1 缺陷**
- delta 双口径：`OptionRisk.cpp:248-251,276-284` ↔ `OptionExpiryGreeks.cpp:86` ↔ 消费点 `HftOptionStrategy.cpp:1809`、`CompositeOptionPricer.cpp:703`
- 组合单残腿：`ComboOrders.cpp:173-184`（Spread）、`:283-306,514`（Syn 有 unwind）、`:561-581`（Simul 部分发送）、`OptionOrder.h:99`（PartialSend 无处理方）
- 配置静默失效：`OqmConfigLoader.cpp:70,74`、`ComponentSchemas.h:157,162`、`ScannerConfigLoader.cpp:15,19-20,59`、`MMScanner.cpp:12`

**架构**
- 上帝类：`HftOptionStrategy.h`（905 行）、`HftOptionStrategy.cpp:161-711`（init）、`:868-1271`（on_init）、`:2029-3589`（setupAsyncCallbacks）
- 事件管线：`OptionAsyncEventProcessor.cpp:205-215,287-320,371-378,395-402,415-437,500-570`
- 插件/ABI：`CMakeLists.txt:271-275,289,324` + 附录 A 实测

**源项目对照**
- `quantbox/strategy/optioncore/LpSolver.h:48-59`、`optiontrader/SimplexScanner.cc:274-285`、`optiontrader/GarchScanner.cc:424-452`
- `quantbox/strategy/optioncore/CompositeOptionPricer.cc:1754,1790,1792,1799-1812`（排队量门 / teenie 尺寸条件）
- `quantbox/strategy/optioncore/CompositeMMPricer.cc`（timer_mode / fill_cancelall / limit_price_ticks / primary 阈值 / predictors 表）
- `quantbox/strategy/optioncore/OptionValueWriter.cc:59-90`（33+ 列）↔ `OptionValueWriter.cpp:53-69`（17 列）
- `quantbox/signals/ISignal.h:42-92` ↔ `Signals/ISignal.h:26-59`
- `quantbox/strategy/stratlib/PredictionEvaluator.h:22-97` ↔ `PredictionEvaluator.h`
- `optiontrader/OptionTraderStrategy.h`（205 行）↔ `HftOptionStrategy.h`（905 行）

---

## 8. 二次复核记录（2026-12-12）

对本报告初版做了一次独立复核：把仍标 ⚠️ 的条目、以及全部 P0/P1 结论重新回到源码验证，并用编译器与最小复现程序做实证。**结论：推翻 1 条 P0 结论，其余核心结论全部成立。**

### 8.1 被推翻的结论（重要）

**原 B1「期货腿 ask 侧风险收缩被变量遮蔽丢弃」（原判 P0）→ 实为死代码（P2）**

- 复核手段一（编译器实证）：`g++ -std=c++17 -fsyntax-only -Wall -Wextra -Wshadow` 编译 `CompositeOptionPricer.cpp`，输出：
  ```
  CompositeOptionPricer.cpp:1504:17: warning: declaration of 'ask_size' shadows a previous local [-Wshadow]
  CompositeOptionPricer.cpp:1489:17: note: shadowed declaration is here
  CompositeOptionPricer.cpp:1504:17: warning: unused variable 'ask_size' [-Wunused-variable]
  ```
  **"unused variable"是关键**：1504 的变量未被任何后续语句使用，说明 `setBest(ASK, …)` 绑定的是 1489 的外层变量。
- 复核手段二（最小复现）：`if (true) int ask_size = 999;` 之后打印外层 `ask_size`，输出为**收缩后的值**（40），并复现同样两条告警。
- **原因**：`if (bid_size > 0)` 的子语句是一条声明语句，其作用域仅限该子语句，不延伸到后续语句——因此既不遮蔽后续使用，也不影响 v3 软限收缩。
- **修正后的定性**：1503-1504 是无副作用的死代码（编辑事故痕迹 + 缩进错位），应在清理时删除，并开 `-Wshadow` 以拦住**真正的**遮蔽缺陷。

### 8.2 复核后仍成立（并补强证据）的结论

| 结论 | 复核证据 |
|---|---|
| 压力测试 vega 低估 100 倍 | `BlackCalc::vega`（`BlackCalc.cpp:197`）返回 `discount_ * temp2`（每 1.0 波动率），`OptionPricer2.cpp:905` 除以 100 变成"每 1 个点"；`StressAnalyzer.cpp:45` 乘小数 `vol_shock=0.05`；**且 `tests/test_stress.cpp` 把错误量纲固化为断言**（vega=1000 × 0.05 期望 +50，注释写"vega +5 vol"） |
| 跨日时钟回拨 | `optioncoretypes.h:48-57` `ctxTimeSeconds` 确认返回当日秒数（HHMM + SSmmm 换算）；信号时间源确为时间服务（`HftOptionStrategy.cpp:2300→2306/2308`、`:2894→2896` 调 `setSignalTime`；`AlphaSignals.cpp:129,177,235,264,295` 用它喂 EMA） |
| 组合单残腿 | 复核 `SpreadComboOrder::markFailed`（`ComboOrders.cpp:173-184`，仅 `cancelAll()`）、`SimulComboOrder::sendOrders/checkDone`（`:561-581`，部分发送失败不撤单）、`PartialSend` 无处理方——成立 |
| scanner 数值参数未消费 | `EdgeScannerBase::Config`（`EdgeScannerBase.h:20-27`）只有 ident/enable/min_edge/delta_min/delta_max；其 `ScannerConfig` 构造（`:34-45`）也不接 `max_spread/min_size`——成立 |
| Brent 失败语义 | `BlackImpliedCalculator.h:59` 抛 `runtime_error("root not bracketed")`；`OptionPricer2.cpp:1154-1155` `catch(...)` 把 bid/mid/ask 三价整组置 -3——成立 |
| GVV 失败静默回退 | `GvvVolCurve.cpp:151,186,228,237` 多处 `return 1.0`（=ATM），`catch` 在 `:214`、`:230`——成立 |
| 源项目生产配置用 OFI/TradeBias/AlpEMA | `optiontrader/examples/000300/model.lua:115,124`（SigTradeBias）、`:143`（SigOFI）、`:188,206,224`（AlpEMA）——成立 |
| 源 optiontrader 未启用 OrderCounter | `optiontrader/optiontrader.cc:303` `// m_spOrderCounter->reset();` 处于注释——成立 |
| 热参两段式 | `on_params_updated`（`HftOptionStrategy.cpp:6215-6225`）只 `store` 原子标志 + `enqueue_control()`——成立 |
| 合成远期入口 | `OptionGrid::__getBestSyntheticPrice` 定义于 `OptionGrid.cpp:803`——成立（报告内 803 起的作用域描述准确） |

### 8.3 复核中纠正的其他说法

- **"OpenMP 死依赖/零 pragma"（来自子代理的初步说法）不成立**：`OptionPricer2.cpp:543-558` 存在 `#pragma omp parallel for schedule(dynamic,4)` 且由 `config().use_parallel_for` 门控；`libgomp` 的 NEEDED 合理。报告正文已按此表述。
- 报告正文所有关键 file:line 引用已做一次行号自检与修订（初次落盘后统一校正 12 处）。

### 8.4 复核后的风险排序（最终）

| 级别 | 问题 | 状态 |
|---|---|---|
| P0 | 压力测试 vega 单位差 100 倍（并被单测固化） | 成立 |
| P0 | 纯日盘品种跨日时钟回拨 → EMA 永久冻结 | 成立 |
| P1 | 组合单残腿无人管（Spread 无 unwind / Simul 部分发送不撤单 / PartialSend 无处理方） | 成立 |
| P1 | 配置"解析但不消费"静默失效（enable_ioc / priority / order_delay_ms / scanner 限额 / delayed ordering） | 成立 |
| P1 | delta 双口径（`totalDelta()` 重复计共用对冲腿） | 成立 |
| P1 | 事件管线：单 try 吞掉 `on_batch_complete` 与同批事件 | 成立 |
| P3 | 事件管线：100µs 轮询 + 漏通知窗口（**19:20 由 P1 下调**） | 成立，但严重度下调（见 §10.1-2） |
| P1 | ABI 哈希漂移 + 3 头未纳管；`.so` 未定义 `WTSCfgLoader` 符号 | 成立（实测） |
| P2 | 死代码（`__compute_interesting`、`has_events`、`riskFreeRateConfigured`、`CompositeOptionPricer.cpp:1503-1504`） | 成立（原 B1 降级至此） |
| P2 | tick 热路径堆分配、核心报价/IV/合成远期/CTG 排序无直测、无性能回归门禁 | 成立 |
| P3 | 252/365 双日历、theta 传 rate=0、`AsyncEvent` 非 union、缩进陷阱 | 成立 |
| P0 | `FUTQMODE off` 不撤期货挂单（专项复核新增） | 成立（✅ 读码） |
| P0 | 期货腿无单笔量上限（用 `max_pos_fut` 而非 `max_qsize`） | 成立（✅ 读码） |
| P1 | 报价重试缺口：预算耗尽 / 非拒单型失败 / 静止批次不补单；静止批次 TTL 不执行 | 成立（✅ 读码） |
| P1 | 风险响应饱和：`|pgn|>1` 后报价层**价格维度**无边际响应（clamp + 软缩量关闭 + 义务地板） | 成立（✅ 读码），**需加限定**：数量维度仍有硬持仓余量上限，`BatchQuoteValidator` 与期货对冲器仍在工作（见 §10.1-3） |
| P1 | 单边盘口直接停报（有报价义务的合约静默停报） | 成立（✅ 读码） |
| P1 | 价差相关项用带符号 delta（`sprd_corr=0` 时潜伏）；期货腿缺成交防抖与手续费 | 成立（✅ 读码） |

---

## 9. 二次复核：以自身优化提升需要为准绳（18:49）

源项目是**参照物，不是标准**。本节重判的是报告自身：哪些结论是"因为源项目如此"而不是"因为本项目需要"，以及顺序是否服务于本项目的瓶颈。

### 9.1 报告自身的三个方法问题

1. **隐含等式"源项目有 = 我们缺 = 该补"**：§5.1/§5.2 用"缺失/弱化"标注，§5.3 按"源项目是否真在用 + 移植难度"排序，而不是按本项目当前瓶颈排序。结果是 LpSolver 排第一、订单流 alpha 排第三，而本项目真正的瓶颈——**报价层风险响应饱和、义务合约静默停报、核心路径零直测与无评估能力、故障定位缺字段**——不在清单里或排在后面。
2. **"已超越源项目"清单有拔高**：本次抽验两条不成立（§9.2），说明该清单不能直接作为"重构时勿删"的依据，需逐条回源核对。
3. **阶段方案顺序有隐患**：阶段 1/2 的改造（事件管线、上帝类拆分、ABI、配置入口）都落在这轮发现的多个 P0 所在路径上，而核心报价/IV/合成远期**零直测**（§4.4）。先改后补测等于无安全网。

### 9.2 抽验"已超越源项目"的十条

| 宣称 | 结论 | 证据 |
|---|---|---|
| 6 组合单"三类 + 增量腿对冲 + **失败回滚** + 腿超时" | **部分成立（已更正原文）** | 失败回滚只有 `SynComboOrder::markFailed` 调 `unwindResidual()`（✅ `ComboOrders.cpp:513-514`）；`SpreadComboOrder::markFailed`（`:173-181`）仅 `cancelAll()`，Simul 无 unwind。与本报告 §3.2 P1-4 是同一事实，报告自相矛盾 |
| 10 合成远期 / good points"（源无）" | **不成立（已更正原文）** | 源项目有 `getAtmForward` / `__getBestSyntheticPrice`（✅ 源 `OptionGrid.h:217,306`、`OptionGrid.cc:335,350`），good points 在源 `OptionPricer2Params`（`vol_fitting_good_points_thresh`）。当前项目是移植，只有"标的类型 / 自有标的 fail-closed"是新增 |
| 5 交易状态机（TradingState 含 Recovering/GetFlat/SessionStopped；源 ExecMode 仅 4 枚举） | **成立** | ✅ 源 `optiontrader/ExecMode.h:11-16` 只有 NORMAL/PAUSE/ERROR/UNKNOWN；当前 `TradingState.h:18-26` 有 Disabled/Recovering/Normal/SessionStopped/Panic/GetFlat 六个状态，且 `TradingState.h:6-9` 记录了单一写者改造（修复 panic 被多处覆写的 B13 缺陷族） |
| 7 热参/配置体系（源为 Lua 静态配置 + autogen） | **部分成立（已更正原文）** | ✅ 源 `stratlib/PropertyManager.h:24-56` 是运行时类型化属性系统（变更事件 + refresh + SQLite 持久化 + 有效性位 + 订阅），本报告 §5.2 自己也把它列为"当前弱化"；本项目优势在 schema 单一权威与热参两段式，劣势在类型化与变更事件 |
| 1 线程模型（异步单写者 + 双队列 + 控制类豁免 + 公平配额；源为单线程同步回调） | **成立（需限定）** | ✅ 源项目唯一的异步路径被注释掉：`CompositeMMPricer.cc:671-672` 的 `computeValues_SLOW_async` 整段注释；`OptionPricer3.h:108` 只有声明。限定：源有异步**声明**但未启用，说"源无异步能力"不准确 |
| 2 回放验证体系（golden 结构基线 + 运行时 error 分类门禁；源只有单测） | **成立，但有两处必须写进方案** | ✅ 基线真实存在（`replay/golden/default.golden`、`scan_norand.golden` + `golden_extract.sh`）；错误门禁真实存在（`run_option_replay.sh:74-103`：HARD=归因/异常完整性类失败即 exit 1，SOFT=风险路径只做 triage）。**限定一**：golden 是**opt-in**（`GOLDEN=1`），不是默认门禁。**限定二**：golden 只覆盖结构骨架（session stop/resume、flatten ARM、tick 计数、readiness BLOCK、队列完整性、QuoteDuty），**成交与组合单结果被明确剔除**——`golden_extract.sh:8-14` 写明"fills are molecular even under error_rate=0"，因为异步 worker 下单时刻取决于引擎线程处理时机，原第三档 full-equality 因此被废弃；而 `run_option_replay.sh:111` 的注释仍写"三档含 combo outcomes"，与提取脚本的结论不一致（注释漂移） |
| 3 UI/遥测（UiBridge + React SPA；源只有裸 TCP 活跃度） | **成立** | ✅ 源 `optiontrader/ActivityServer.h:34-52` 是 `InThreadTCPServer` + `setActivity/sendActivity` 的活跃度广播，无快照/命令通道 |
| 4 风控过滤链（源 OptionRisk 只汇总希腊） | **成立** | ✅ 源 `OptionRisk.h:76-117` 只有 delta/greeks 聚合、auto-update 与事件发布（PositionChangedEvent / fill / riskData 监听），无前置过滤链、无限额检查 |
| 8 报价统计（QuoteStatistics 远细于源） | **成立** | ✅ 源 `OptionTradingStatsManager.h:26-41` 只有 4 个 double（平均买卖波动率的分子分母）+ fill 回调；当前 `QuoteStatistics` 有双边有效报价时长/占比、切换次数、加权价差、orders/fills/cancels/rejects、报价延迟 min/max/sum |
| 9 对冲编排（多腿 + 冷却 + 在途抑制） | **成立** | ✅ 源 optioncore/optiontrader 全树无 `HedgeCoordinator`/`cooldown`/`in-flight` 实现，只有 `hedge_ratio_*` 参数（autogen params）；当前 `OptionHedgeCoordinator` 的多腿 + 冷却 + 在途抑制是新增 |

### 9.3 按自身瓶颈重排的能力建设顺序（取代 §5.3 的价值排序）

本项目当前瓶颈：**(a)** 报价层风险响应饱和；**(b)** 义务合约在残缺行情下静默停报；**(c)** 核心路径无直测、无决策归因、无多 horizon 评估——任何因子/扫描器/曲面改动都无法判断是否有效；**(d)** 故障定位缺字段。

| 步骤 | 内容 | 为什么是这个顺序 |
|---|---|---|
| **第 0 步：可测可评估（前置条件）** | 核心直测（`computeOurMarkets` / `computeImpliedValues` / `__getBestSyntheticPrice` / CTG 排序与 TPS）；决策归因快照（下单时记 theo/mid/delta/vega/pos/shift/clamp 命中/义务状态）；多 horizon 评估 | 没有这些，后面所有改动都不可证伪；本轮多个 P0 正落在这些零直测路径上 |
| **第 1 步：自身瓶颈** | 风险响应饱和（cap 随 `|pgn|` 递增 + 软缩量默认开启）；单边盘口不停报；**义务未达成的原因归因**（达成率本身已有度量，见 §9.6）；用现成 10 档深度做期望收益排队门 | 直接决定成交质量与合规，且都不依赖源项目 |
| **第 2 步：按需评估的源项目能力** | 订单流 alpha（OFI/TradeBias）——必须在第 0 步评估能力就绪后；LpSolver 减险扫描器——先验证"报价层饱和 + 现有多腿对冲 + targ_delta/targ_vega"是否已覆盖主要场景；OptionValueWriter 字段按排障需要定义（不是补到 33 列） | 把"源项目有"降级为候选，先用本项目数据判断是否需要 |
| **第 3 步：明确不做或降级** | BSpline / HistVol / OptionPricer3 MC（依赖与复杂度高于收益）；PropertyManager / notifiable / CommandRegistry（现有 ParamRegistry + HotParamStore + ComponentSchemas + CommandBus 已等价替代）；CompositeMMPricer 的 `enable_fill_cancelall`（与本项目"成交后 back-away 而非撤单"的取向冲突，专项复核 §7.4-4 已论证不应回退） | 与源项目不同不等于缺 |

### 9.4 对阶段方案的修正

- **阶段 0 增补**：核心路径直测必须先于任何改造；P0-1 的 vega 单位修复要连带把压力测试变成可证伪的——当前 100 倍错使纯波动率崩塌场景几乎不可能触发 panic，意味着 `maxStressLoss` 这条风控线至今没有被真正验证过。
- **阶段 2 上帝类拆分**：按"变更频率 + 故障热点 + 可测性"切，不按行数平均切；`setupAsyncCallbacks`（1,561 行，唯一无法单测的部分）优先，UI 快照与命令注册可延后。拆分前必须先有阶段 0 的直测与 golden 门禁。
- **但 golden 门禁对这次拆分有盲区（本次核实新增）**：`golden_extract.sh:8-14` 明确记录成交结果在 error_rate=0 下仍不可复现（异步 worker 下单时刻依赖引擎线程调度），因此 full-equality 档被废弃、golden 只剩结构骨架。而拆分 `setupAsyncCallbacks` 改的正是 worker 回调与下单时序——**恰好落在 golden 看不见的地方**。拆分必须另配成交级回归手段（成交集合分布、markout、撤改次数、义务达成率四项的 run-over-run 对比），否则"每拆一块用 golden 作门禁"会给出虚假的安全感。同时 `run_option_replay.sh:111` 的"三档含 combo outcomes"注释与提取脚本结论不一致，应先更正注释以免误导。
- **阶段 3 更名**为"按自身瓶颈排序的能力建设"，顺序按 §9.3。

### 9.5 需要改写的表述

- §3.2 P3 的"源项目同款，属继承口径而非移植缺陷"——**理由不成立**（已改写）：源项目也错不等于本项目不需要修；正确理由是 theo 与 IV 共用同一 T 自洽，实质问题只有 theta 传 `rate=0` 与贴现 `r=0.03` 不一致。
- §5.1/§5.2 的"缺失/弱化"两列，应改为"源项目有 / 本项目现状 / **本项目是否需要（附理由）**"三列，避免把"与源项目不同"直接读成"缺"。
- §5.3 的"最小可行做法"中，#2 排队量门应按专项复核 §7.2 升级为期望收益门、#8 teenie 升级为深度感知，不应停留在"接线源项目的二值门"。

### 9.6 本次复核的未完成项

- ~~§5.5 其余 8 条宣称待核查~~ **已全部核实（18:55）**：1 成立（源异步路径被注释）、2 成立但有两处重要限定（golden 为 opt-in 且对成交不可证伪）、3/4/8/9 成立、5 成立、6 部分成立、7 部分成立、10 不成立。
- ~~"报价义务达成率"是否有度量未核实~~ **已核实（18:49）**：`QuoteStatistics` 已按**实际挂单**度量双边有效报价时长/占比（`bilateralTimeSec` / `bilateralRatio` / `bilateralSwitchCount`）、加权价差与报价延迟（✅ `QuoteStatistics.h:9-20,41-56,137-142`），`checkBilateral` 用 `min_valid_qty` 深度阈值 + `max_obligation_spread` 宽度阈值判定。**缺的是"未达成的原因归因"**——它只看已挂单是否达标，无法区分未达标是行情残缺、深度门、panic、持仓限额还是曲面未拟合；这正是第 1 步要补的。

---

## 10. 第三轮复核（19:20）：他人意见处置与两项新缺陷

本轮输入：他人指出的 4 处瑕疵 + 2 项遗漏缺陷。全部逐条回源核验，结论如下。**4 处瑕疵全部成立**（其中第 2 条为部分接受），**2 项遗漏缺陷全部成立**，另有 3 处对复核意见本身的更正与 1 项复核未提及的新发现。

### 10.1 四处瑕疵的处置

**1. §6.5 优先级总表与正文自相矛盾 —— 接受（已重写）**

三条指控逐条核实成立：

- ✅ §6.5 原表 P0 行为 `| P0 | 业务/实现 | S0-1…S0-6 |`，确实未含 S0-7 / S0-8 / S0-9；
- ✅ S0-1 是 §8 中已由 P0 降级为 P2 的死代码清理（`CompositeOptionPricer.cpp:1503-1504`，`if` 子语句内的死代码），却仍被整体标为 P0；
- ✅ §0 原「必须立刻修的 5 件事」把两项 P1（组合单残腿、配置静默失效）排在第 3、4 位，而 P0 的 `FUTQMODE off` 排在第 5 位；且完全漏掉了 P0 的期货单笔量上限。

**处置**：§6.5 整表重写（P0 = S0-2/S0-3/S0-7/S0-8 + 前置的 C2 核心直测；S0-1 归 P2；S0-9 归 P1；新增 S0-10/S0-11），并与 §9.3「第 0 步：可测可评估」对齐——核心直测被提为 P0 前置项，因为 §9.3 已论证「没有这些，后面所有改动都不可证伪」。§0 清单扩为 7 项并按 P0→P1 排序。§6.4 标题由「源项目能力移植（按 §5.3 顺序）」改为「按自身瓶颈排序的能力建设（按 §9.3 第 2 步按需评估）」。

**2. 100µs 漏通知 P1 → P3 —— 部分接受：降级成立，但两条理由需修正/补充**

技术判断成立（✅ 逐行核对）：

- 三个 notify 点都不持 `_worker_sleep_mtx`：`enqueue_tick` 的 `_worker_cv.notify_one()`（`OptionAsyncEventProcessor.cpp:215`）、`enqueue_trader_event` 的 `:326`、`stop()` 的 `notify_all()`（`:168`）；
- 谓词读的是 `_md_queue.empty()` 与 `_trader_count`（`:400-404`），两者都**不受** `_worker_sleep_mtx` 保护，生产者也不持该锁修改它们 → 标准 lost-wakeup；
- 兜底为 `wait_for(..., 100µs, pred)`，最坏延迟有界 100µs，相对策略侧 100ms 源头合并（`HftOptionStrategy.cpp:4350-4369`）可忽略。

同意降为 P3。但有四点补充，其中第一点会改变修法：

**(a) 不能直接删超时。** 这个 100µs 超时是当前**唯一**的兜底——谓词不依赖 `has_events()`（`OptionAsyncEventProcessor.cpp:371-380` 恒返回 `true` 且无任何调用方，已在 §2.2 B6-1 记为死代码）。若在修好唤醒之前删掉超时，漏通知会从「最坏 100µs」变成**永久挂起**。修法必须先让通知与谓词共享同一把锁或同一序号（生产者持 `_worker_sleep_mtx` 递增 pending 序号，谓词读该序号），或改 eventfd，**之后**才能把超时放宽到秒级。

**(b)「极窄窗口」偏乐观。** 窗口是「谓词判定为假 → 线程真正入睡」之间；由于 3 个 notify 点全不持锁，生产者可在该窗口任意时刻完成 push+notify。worker 正在 dispatch 时不进入该窗口，只有每批结束转空闲的那一次才暴露——所以确实窄，但窄不等于罕见：tick 到达是持续性的，worker 每批结束都会重新进入等待。

**(c) CPU 侧代价不足以单独定 P2。** 空闲时 worker 每 100µs 唤醒一次（10,000 次/秒），每次要拿 `_trader_mtx`（`:413`）与 `_md_overflow_mtx`（`:438`）两把锁再判 `events.empty()`（`:461`）。按每次 300–500ns 估算约 0.3–0.5% 单核。我接受 P3，并把这条与「删除 `has_events()` + 改 eventfd」合并为 §6.2 A1 的子项，不单列 P2。

**(d) 与「单 try 吞批」不同级的真正理由是可恢复性，不是延迟量级。** 漏通知 100µs 后自愈；吞批则永久丢失该批事件与 `on_batch_complete`（事件已出队，`:500-570`）。这才是我分别定 P3 与 P1 的依据。

**3. 风险响应饱和需补限定 —— 接受（已就地补入 §3.2 / §6.2 B5 / §8.4）**

✅ 核实成立：`__computeQuoteSize`（`CompositeOptionPricer.cpp:940-978`）仍受 `max_pos_stk - stk_pos` / `max_pos_opt - opt_pos` 硬持仓余量约束；`BatchQuoteValidator`（`HftOptionStrategy.cpp:1809`）仍可否决整批；期货对冲器仍在工作。「只剩对冲器」的表述过绝对。

**准确表述**：价格维度封顶（shift 被 clamp 到 ±halfSpread）；数量维度只有硬持仓余量上限——那是**总量**约束，不随 `|pgn|` 渐进收缩；批次否决与对冲器仍在工作。**原结论的核心（价格维度无边际响应）不变**，限定只收窄「数量维度」与「其他防线是否存在」这两点。

**4. 测试零命中表述略绝对 —— 接受（措辞已改），并附一项新发现**

grep 事实无误：`computeOurMarkets` / `computeImpliedValues` / `__getBestSyntheticPrice` / `worker_loop` 在 tests/ 中确实零命中。但 tests/ 确有成套纯函数单测：

- ✅ `test_enhancements.cpp:3916-3919` `test_quote_risk_helpers()`——`QuoteRiskHelpers.h` 的纯函数覆盖；
- ✅ `test_ctg_ranking.cpp:93,100` `quote_risk::withdrawCrossedPair`；`test_hotparam_sanity.cpp:5` 也 include 了该头；
- ✅ `test_ctg_ranking.cpp` 7 个用例覆盖 `check_markets` / MultiMarket / OptionGreeks / depth / EMA / pricesize / update_types。

§4.4 标题已由「核心热路径无直接单测」改为「核心热路径无端到端直接断言」，并写入上述限定。

**新发现（复核意见未提及）**：见 §10.4——`test_ctg_ranking.cpp` 的文件头自称覆盖排序与 TPS 限流，实际一条未实现。

### 10.2 两项遗漏缺陷

#### 10.2.1 ToxicitySignal 按合约毒性检测恒不触发〔P1〕

`ToxicitySignal::onFill`（`Signals/RiskSignals.cpp:26-64`）在 push 新记录（`:33`）后立刻遍历 `hist` 做 resolve（`:36-49`），而 `hist` 已含刚 push 的新记录：

- 新记录的 `resolved` / `adverse` 默认为 false（`Signals/RiskSignals.h:28-34`），因此 `if (prev.resolved) continue;`（`:37`）不会跳过它；
- 与自身同价比较：`price < prev.price - 1e-9`（`:39`）与 `price > prev.price + 1e-9`（`:44`）恒为假 → `adverse` 保持 false；
- 循环末尾无条件 `prev.resolved = true`（`:42` / `:47`）→ 新记录被标记为已决。

随后 `:53-56` 的反向计数循环从 `hist.rbegin()`（即这条最新的、`adverse=false` 的记录）开始，`else break`（`:55`）在首元素就退出 → `adverseCount` 恒为 0 → `m_consecutiveAdverse[code]`（`:57`）恒为 0。

**第二处独立缺陷（即使修好自比较仍恒不触发）**：即便 resolve 循环跳过新记录，最新记录仍保持 `resolved=false`，反向计数循环首元素仍是它、仍 `break` → 计数仍恒为 0。正确写法是对未决记录 `continue` 而非 `break`。两处缺陷各自独立成立，任一处单独存在都足以让该功能恒不触发。

**连带失效**：

- `getActionByCode`（`:127-132`）与 `getWidenFactorByCode`（`:134-139`）永远返回 `None` / `1.0`；
- `getAction()` 的 Panic 升级（`:113-121`，读 `m_consecutiveAdverse` ≥ `m_panicAdverseFills`）永不触发；
- `m_lastAdverseTime`（`:59-60`）永不写入 → `checkExpiry`（`:74-81`）的 adverse 状态过期分支成为死路径。

**唯一仍在工作的**：`onBatchEnd`（`:84-103`）的全局成交频率加宽——`totalRecentFills > m_maxFillRatePerMin`（`:96`）时置 `m_globalWidenFactor = m_widenFactor`。注意该判据用 `hist.size()`，即窗口内**所有**成交数，不区分方向也不区分合约，是纯频率门。

**影响面**：`getWidenFactorByCode` 有且仅有一个消费点——`CompositeOptionPricer::getRiskWidenFactorByCode`（`CompositeOptionPricer.cpp:2232-2239`，`:2236` 取 `std::max`），该值进入报价加宽链路。`getActionByCode` **无任何消费方**（仅 `ISignal.h:77` 虚声明与本类 override），即使修好也是死 API。

**配置侧（更正复核意见）**：复核称「当前 dist/ 配置未启用 Toxicity，故未暴露」——**不成立**。三处配置均为启用：

- ✅ `dist/WtRunnerOption/config.yaml:262-263` `type: Toxicity` / `enable: true`（`max_adverse_fills: 3`、`panic_adverse_fills: 6`、`widen_factor: 2.0`）；
- ✅ `src/WtOptionCore/config/option_strategy_full.json:220-231` `"enable": true`；
- ✅ `analysis/evidence/prod_config_cleaned_20261212.yaml:284-285` `enable: true`。

未暴露的原因不是没启用，而是**它静默地什么都不做**：不抛异常、不打日志、不报错。运维看到 `enable: true` 与 `max_adverse_fills: 3` 会认为「连续 3 笔逆向成交后自动加宽报价」这层保护存在，实际不存在。这与 §3.2 P1「配置解析但不消费静默失效」同族，但更隐蔽——配置**确实被消费了**（信号被创建、`onFill` 被调用），是判定逻辑本身恒假。

**定级 P1**（复核建议「潜伏 P1/P2」，取 P1）：理由是它属于「生产已启用但静默零效果的风控层」，与 §0 第 6 项同级。「潜伏」一词不准确——不是没接线，是接了线但判定恒假。

**设计层面的第二重问题**：用「下一笔成交价」判定上一笔是否不利（`:39`、`:44`）本身不严谨——相邻两笔成交的时间间隔可长可短，价格变化可能来自市场整体移动而非本次成交的逆向选择。正确基准应是成交时刻的 mid / theo（即 markout）。这一点即使修好上述两处缺陷也应一并重新设计。

#### 10.2.2 前端 cmdSeq 跨通道撞号〔P3〕

证据链（✅ 全部读码/grep 确认）：

- 前端 **14 处**（复核称 9 处）用 `Date.now() % 100000` 生成 cmdSeq，取值域 0–99999：`DataContext.tsx:61`、`CommandPanel.tsx:16`、`ExpiryBoard.tsx:289,295,304,311,325`、`OptionGridView.tsx:238`、`OrdersTable.tsx:16,23`、`SetParamPanel.tsx:95,116`、`Ticket.tsx:39`、`UnderlierCard.tsx:79`；
- middleware 侧 `_next_cmd_seq()`（`main.py:55-58`）是**从 1 开始的单调计数器**，REST `/api/param`（`:296-300`）用它并在 `_pending_acks` 注册 Future；
- `_broadcast`（`main.py:108-118`）对**所有** `type == "ack"` 帧按 `cmdSeq` 弹出 `_pending_acks`（`:113`），不区分该 ack 来自 middleware 自己发的命令还是浏览器发的命令；
- 桥端确实原样回显 cmdSeq：`UiBridge.cpp:483` `ack.cmdSeq = cmd.cmdSeq;`、`:496` `queueAck(clientId, cmdSeq, ...)`（`tests/test_uibridge.cpp:260,402,417` 亦断言 ack 带回原 cmdSeq）。

**撞号路径**：浏览器发出命令（cmdSeq = `Date.now()%100000`）→ 桥回 ack（同 cmdSeq）→ middleware 用它 pop `_pending_acks`。若此刻恰有在途 REST 请求的 cmdSeq 等于该值，**REST 等待者会被一个属于浏览器命令的 ack 错误唤醒**，拿到另一个命令的 `ok`/`err`。REST 序号从 1 单调递增，任一时刻命中概率约为（在途 REST 数）/ 100000。

**影响面比复核意见更窄**：前端**自身**不受撞号影响——`dataReducer.ts:169-176` 的 ACK 分支只用 cmdSeq 打日志与填 `lastAckError`，不做「我的命令是否被应答」的关联。因此同毫秒多标签页 / 快速连点撞号**不会**造成前端功能错误，真实受损方只有 middleware 的 REST 等待者。

**修法**：middleware 在转发浏览器帧时统一重写 cmdSeq（`main.py:272` 的 `await upstream.send(data)` 改为解析后重写）并维护「浏览器原序号 → middleware 序号」映射用于回填；最低成本方案是给 ack 加来源标识（middleware 自己发的命令带 `src: "mw"`），`_broadcast` 只 pop 匹配的。复核建议的「由 middleware 统一分配单调 cmdSeq」方向正确。

**定级 P3**：需精确撞号才触发，后果是单次 REST 参数设置返回了错误的 `ok`/`err`（不涉及下单），概率极低。复核建议的 P2/P3 中取 P3。

### 10.3 对复核意见本身的 3 处更正

| # | 复核意见原文 | 更正 | 依据 |
|---|---|---|---|
| 1 | 「当前 dist/ 配置未启用 Toxicity，故未暴露」 | **不成立**——三处配置均 `enable: true` | ✅ `dist/WtRunnerOption/config.yaml:262-263`；`config/option_strategy_full.json:220-231`；`analysis/evidence/prod_config_cleaned_20261212.yaml:284-285` |
| 2 | 「`SetParamPanel.tsx:95,116` 等 9 处」 | 实为 **14 处** | ✅ grep 全目录，逐文件见 §10.2.2 |
| 3 | Toxicity 定级「潜伏 P1/P2」 | 建议 **P1**，且「潜伏」不准确 | 不是没接线，是接了线但判定恒假；生产已启用 + 静默零效果，与 §0 第 6 项同级 |

### 10.4 本轮新增的第 3 项发现（复核意见未提及）

`tests/test_ctg_ranking.cpp` 的文件头 `:3-11` 自称 "Unit tests for ControllableTradingGrid ranking algorithm and TPS limiting"，并列出 6 条用例：rankOption 类型权重（CANCEL > UPDATE > NEW）、rankOption isBest 因子、rankOption crossing 用 market mid、rankFuture 全部 7 因子、TPS 限流跳过 NEW、panic 清期权保留期货。

**实际一条都没有实现**（✅ 7 个用例实为 `:37` check_markets_basic、`:110` multimarket_mid、`:135` optionmarket_depth、`:181` ema_filter、`:207` pricesize、`:233` optiongreeks、`:267` update_types）。

这与 §2.2 B7（缩进陷阱）、`run_option_replay.sh:111` 的「三档含 combo outcomes」注释漂移、`CMakeLists.txt:324` 的失实注释同族：**本项目多处注释/文件头在描述并未实现的行为**，会让后续维护者与审计者误判覆盖度。本报告 §4.4 原结论「排序与 TPS 限流本体无直测」因此仍然成立——但必须知道文件头在说反话。

**建议**：更正文件头，或补上排序/TPS 用例；CI 可加一条「测试文件头声明的用例名必须在文件中出现」的静态检查。

---

## 11. 第四轮复核（20:05）：4 处读码新发现的处置

本轮输入为对两份报告的 4 处读码反驳。逐条回源核验：**2 条成立（1 条部分成立）、1 条被驳回、1 条成立但其中一项事实错误且反而抬高严重度**。

### 11.1 sticky 与取整先后 —— 反驳成立，原建议已撤回

原 §7.2-5 称「取整以 theo 为参考，会把粘住的报价再拉回一格，等于粘性被部分抵消」。**不成立**：

- ✅ `round_to_tick` 是 `std::round(px/tick)*tick`（`optioncoretypes.h:78-81`），**对已在网格上的输入恒等**；
- ✅ 粘性引用的 `our_q.px()` 来自上一轮**已取整**后写入的 `multmkt`：期权 `:1291`→`:1295`、`:1323`→`:1327`；期货 `:1476-1477`→`:1506/1510`。**必然在 tick 网格上**；
- ✅ 因此 `round_to_tick_by_side(our_q.px(), …)` 只有两条会改变结果的分支：`mid < tick_size` 返回 0（theo<1tick，见专项复核 §4-3）与 `px1 > mid`（BID）/ `px1 < mid`（ASK）向网格内收一格——**后者是防止报价越过理论价的安全网**。

原文自己已把该分支称为「安全网」，错在第二句「对改善方向的粘性是削弱」：该分支触发的前提是我方报价已在 theo 错误一侧，此时收一格是保护。

**反向风险（采纳）**：若把 sticky 移到取整之后，当 theo 下跌穿过我方粘性买价时，买价会被粘在 theo 之上（卖价粘在 theo 之下），**反而制造定价错误**。

**处置**：专项复核 §7.2-5 的「移到取整之后」已删除；保留「把固定 tick 粘性带改为与排队位置/成交概率挂钩」（`:861` `sticky_base * tick_size * m_stickyScale`）作为有效增强。

### 11.2 theo<1tick 的「每轮空转」—— 部分成立，范围已收窄

专项复核 §4-3 原文称「每轮仍走 UT_NEW/UT_UPDATE 空转」。复核指出镜像后 `check_markets.cpp:26-29` 比价量相等会返回 UT_NONE——**在其所述场景下正确**，但漏了镜像的门槛：

- ✅ `InstrumentTradingDataBase.h:92-94`：`else if (txns > 0) { m_currentMarket = m_multiMarket; }`——**镜像要求 `txns > 0`**；
- ✅ `OptionQuoteManager.cpp:503-507`：只有 `id != 0` 才 `++txns`；0 价买边被 `:924`（`price <= 0`）拒后 `id == 0`，**不计 txns**。

**结论**：当 0 价买边是**该批唯一差异**（卖价未变、无撤单）时 `txns == 0` → 不镜像 → 下一批 `check_side(desired(0,sz), current 空)` 走 `!d_empty && c_empty` → **UT_NEW，每轮复现**；若同批另有腿成交使 `txns > 0`，则 (0,sz) 随整市镜像、下一批返回 UT_NONE，不再空转。

**处置**：§4-3 的后果已按此收窄。`eraseBids()` 仍更干净（让 desired 侧直接为空，不再依赖镜像副作用），但不是「无条件每轮」。

### 11.3 单边 combined quote —— 复核判断错误，原结论成立并升级

复核称「在 Gateway 层已明确闭环……不存在被整对替换抹掉另一腿的路径」。**不成立**。所引证据是**期货/非 quote-capable 路径**，不覆盖期权默认路径：

- ✅ `OrderGateway::submitQuote`（`:84-86`）：**仅当非** (Paired && quoteCapable && handler 存在) 才走 `:88-101` 的拆单分支；网关注释自述「Paired + venue quote-capable (options) → quote handler (quoteInsert); everything else (futures, buy_sell, …) → order handler」（`:55-65`）；
- ✅ `OptionQuoteManager::sendSingle`（`:925-928`）：QS_PAIRED 下构造**一腿量为 0 的 pair 意图**调 `sendQuote`；`updateOrders` 每侧正是调 `sendSingle`（`:503`）；
- ✅ 期权侧 `sendQuote` 绑定到 `OrderGateway::submitQuote`（`OptionTradingGrid.cpp:129-135`）——与期货侧（`:460-466`，由 `quoteCapable` 在发送时判为非 quote-capable 而拆单）是两条不同路径；
- ✅ `QS_PAIRED = 0` 是**默认值**（`OptionQuoteManager.h:85-86`），且 `OqmConfigLoader.cpp:44-45` 明确 `isFuture ? QS_BUYSELL : QS_PAIRED`——**期权默认就是 paired**。

**结论**：期权单边更新**确实会以「一腿量为 0 的组合报价」进入交易所 quote API**，被整对替换抹掉另一腿的路径存在。12-09 的修复对象是期货 field-error-15（`OrderGateway.h:88-90` 注释「the old paired fallback produced exactly that on futures」），不能外推到期权。

**处置**：专项复核 §4-7 的代码路径由 ⚠️ **升级为 ✅**，仅保留「交易所语义本身模块内无法判定」这一限定。

### 11.4 alpha 定性失真 —— 成立；但「全部 enable: false」是错的，隐患反而升级

**(a) 原定性失真 —— 接受。** 原报告 4 处写「7 个 alpha 全是持仓/价差/远期类、无独立信息源」，与代码不符：

- ✅ `VegaFlowSignal::onTradeTick`（`AlphaSignals.cpp:117-130`）与 `DeltaFlowSignal::onTradeTick`（`:169-178`）是**逐笔成交流 alpha**；
- ✅ `flowGuard`（`:50-65`）用 `tradeSign(price, theo)`（`:42-46`）按成交价相对 theo（先 clamp 到 best bid/ask）签名，并限定 `0.2 < |delta| < 0.8` 流动区；
- ✅ 带 warmup/stale 门（`alphaEmaReady:24-34`）与 `clampSym` 上限（`:140`、`:187`）。

**真正缺的是盘口挂单/撤单队列驱动的 OFI 与多档深度信号。** 顺带更正：§5.2 原写「7 个 alpha 硬编码权重」也不准——权重来自 cfg（`:100` `m_weight = cfg->getDouble("weight")`），缺的是 manager 级加权/优先级/健康门。四处表述均已改写。

**(b) 遗留量纲隐患 —— 接受，且比描述严重。**

- ✅ `FrontFutSkewSignal::getVegaAdjust`（`:270-276`）：`:273-274` 注释自认「Legacy dimension: bps-of-underlying consumed by the vega channel. Bounded pending a clean re-derivation; do not raise without replay」；`:275` 返回 `clampSym(m_skew, m_maxSkewBps) / std::sqrt(mat_adjusted(od))`；
- ✅ `FrontAtmvFlowSignal::getVegaAdjust`（`:302`）同样除 `sqrt(mat_adjusted)`；
- ✅ 与 `VegaFlowSignal::getVegaAdjust`（`:141-142`）明写「NOT divided by sqrt(maturity): maturity belongs to the target contract and is applied via its vega」**直接矛盾**——同一 vega 通道里三种量纲约定并存。

**(c) 复核称「当前因全部 enable: false 未暴露」—— 不成立。**

- ✅ `dist/WtRunnerOption/config.yaml:241-260`：`VegaFlow enable: true (0.35)`、**`FrontFutSkew enable: true (0.25)`**、`DeltaFlow enable: true (0.20)`、`AtmSig enable: true (0.15)`、`RollEma enable: true (0.05)`。
- 只有 `FrontAtmvFlow` 与 `ForwardSpread` 未出现在 dist 配置中（`src/WtOptionCore/config/option_strategy_full.json:207,213` 为 `enable: false`）。

**因此 `FrontFutSkew` 的遗留量纲在生产中是活的，不是潜伏项**——权重 0.25，是五个启用 alpha 中第二高。已新增为 §6.1 的 **S0-12（P1）**，并列入 §6.5 的 P1 行。

### 11.5 本轮结论汇总

| # | 复核意见 | 判定 | 处置 |
|---|---|---|---|
| 1 | sticky 取整顺序不成立，建议撤回 | **成立** | 撤回「移到取整之后」，保留「与排队概率挂钩」；补反向风险 |
| 2 | theo<1tick 空转被夸大 | **部分成立** | 补 `txns > 0` 镜像门槛：0 价买边为该批唯一差异时仍每轮 UT_NEW；否则不空转 |
| 3 | 单边 combined quote 已在 Gateway 闭环 | **不成立（驳回）** | 复核所引为期货/非 quote-capable 路径；期权默认 Paired+quoteCapable 仍进交易所 quote API。§4-7 证据由 ⚠️ 升为 ✅ |
| 4 | alpha 定性失真 + 遗留量纲 | **成立，但「全部 enable: false」错误** | 四处表述改写；FrontFutSkew 生产 `enable: true (0.25)` → 新增 S0-12（P1） |

---

## 12. 修复执行记录（2026-12-12 20:10–20:35）

按 §6.1 的 S0 缺陷清单执行。**构建与回归全部通过：25/25 ctest 通过，0 编译错误，`WtOptionCore` 自身 0 条 `-Wshadow` / `-Wmisleading-indentation` 告警。**

### 12.1 已落地项

| 项 | 级别 | 改动 | 验证 |
|---|---|---|---|
| S0-2 | P0 | `StressAnalyzer::evaluate` 的 vega 腿补 ×100（`vol_shock` 是绝对波动率 0.05=+5 点，`vega` 是每 1 波动率点）；同步更正 `StressAnalyzer.h:21,40` 的错误文档与 `tests/test_stress.cpp` 的固化期望（40 → 4990），并补 ±5 点对称断言 | ✅ `test_stress` 通过 |
| S0-3 | P0 | `OptionTimeService::nowSeconds` 跨日判定改为「回退即跨日，但两端都在夜盘窗口（>20:00）时视为盘内回退」；补日盘品种 15:00 → 次日 09:30 的回归断言 | ✅ `test_enhancements` 通过（含新增 svc6 用例） |
| S0-7 | P0 | 期货腿报价量补 `max_qsize` 封顶（原先只有 `max_pos_fut` 持仓上限） | ✅ 编译 + 全量回归 |
| S0-8 | P0 | `ControllableTradingGrid.cpp` 去掉 inactive UTD 的 `continue`，改为清 desired 让 `check_markets` 产生 UT_CANCEL；**不**受 `panicClear` 门控 | ✅ 编译 + 全量回归 |
| S0-10 | P1 | `ToxicitySignal::onFill` 两处独立缺陷：resolve 循环排除刚 push 的记录；计数循环对未决记录 `continue` 而非 `break` | ✅ 新增 `tests/test_risk_signals.cpp`（7 组用例）通过 |
| S0-1 | P2 | 删除 `CompositeOptionPricer.cpp` 的 `if` 子语句死代码 | ✅ 编译零告警 |
| S0-6 | P2 | `CMakeLists.txt` 增加 `-Wshadow -Wmisleading-indentation`（**不加** `-Werror`） | ✅ 两类告警清零 |
| S0-11 | P3 | middleware 新增 `_rewrite_cmd_seq()`，转发浏览器帧时改用 middleware 单调计数器分配 cmdSeq，使浏览器 ack 与 REST `_pending_acks` 键空间不相交 | ✅ `py_compile` 通过 |

### 12.2 执行中发现并修正的问题

**(a) S0-3 首版规则过宽，打断了既有测试。** 首版实现为「任意回退即跨日」，导致 `test_enhancements` 的 `test_time_service_midnight_rollover` 失败（`c5after < c5before`）。该用例固化的是「23:59 → 21:30 属夜盘内回退、不应加一天」。

两个需求确实冲突：日盘品种 15:00 → 次日 09:30 **必须**判跨日（两端都 < 20:00），而夜盘内 23:59 → 21:30 **不能**判跨日（两端都 > 20:00）。最终规则按「回退且非双端夜盘窗口」区分，两者同时满足，并新增 svc6 用例把 P0 场景钉住（现有测试原本完全没覆盖日盘品种跨日——这正是该缺陷能长期存在的原因）。

**(b) S0-8 起初被误判为需要改 OQM。** `OptionQuoteManager.cpp:89` 有 `if (!m_active) return 0;`，看上去会挡住撤单。复核早退顺序后确认：`cancel_only` 分支在 `:34-55` **早于** `:89`，inactive 的 OQM 仍会执行 `cancelSide`。与 `InstrumentTradingDataBase.h:56-57` 的注释一致，故只需改 CTG。

**(c) `-Wmisleading-indentation` 精准命中了 §2.2 B7 的真实缺陷。** `HftOptionStrategy.cpp:1541` 的 `_quoteStats.setPersistDir("generated")` 视觉上在 `if (_sessionInfo)` 内、实际无条件执行。已按「本就应该无条件执行」修正缩进并加注释——**不是**把它移进 `if`。

**(d) `-Wshadow` 暴露 5 个独立点**：3 处 `ComponentSchemas.h` 的 lambda 局部 `k` 遮蔽同函数 static `k`；`HftOptionStrategy.cpp` 的 `fq`、`:6371` 的 `cmd`（与外层 `int32_t cmd` 类型都不同）；`OptionQuoteManager.cpp:68` 重复声明 `now`（外层 `:31` 已从同一 `m_getTime()` 读过）。全部按重命名/去重修复，无语义变更。

### 12.3 未执行项与原因

> **状态更新（2026-12-13）**：本节为 20:10–20:35 时点的记录。此后 `FrontFutSkew` 与 `AtmSig` 已在生产配置关闭并加 `pricer.alpha.caps`（见 `signal-coupling-review-and-replay-2026-12-12.md` §8.1.1）；**S0-4 与 S0-9 已在 `ad433b36` 落地，并于 2026-12-13 完成二次加固**（§13）；**S0-11 前端/中间件改动随本轮一并入库**（§13）。

- **S0-12（FrontFutSkew 遗留量纲）未改**。报告的处置是「先重新推导并回放标定；在此之前二选一：`enable: false` 或降权重」。两者都是**生产配置变更**，属运维决策，且 `FrontFutSkew` 当前 `enable: true / weight 0.25`（`dist/WtRunnerOption/config.yaml:245-247`）。代码层直接改量纲而无标定会引入新的定价错误。**待用户决策。**
- **S0-4（组合单残腿）、S0-5（配置静默失效）、S0-9（重试缺口与静止批次 TTL）未做**。三者都会改变下单/风控行为，报告的验收要求回放级证据（`GOLDEN=1` 结构基线 + 成交级回归），而 §9.4 已论证 golden 对成交不可证伪；缺门禁的情况下改这些属于无保护变更。
- **C2（核心端到端直测）、A1（事件管线）、B1–B6、上帝类拆分、源项目能力移植**未做：均属 §9.3 的阶段化工作，需要先有评估能力与门禁。
- **残余告警（不属 S0-6 范围）**：`WtOptionCore` 构建仍有 `-Wcomment`（注释内 `/*`，如 `Signals/SignalFactory.h:7` 的 `Signals/* family`）；框架侧 `WtCore`/`WTSUtils` 有 `-Wdeprecated-declarations` / `-Wunused-result` / `-Wwrite-strings`。前两类开关是 S0-6 引入的，已清零；其余为 `-Wall -Wextra` 既有的预存告警，未纳入本次范围。

### 12.4 验证方式

按仓库 AGENTS.md 的 drvfs 告警，在 Linux 原生文件系统上构建：

```
rsync -a --exclude='build_*' src/ ~/wt_src/
cmake --build ~/build/rel -j18 --target WtOptionCore <全部 test_* 目标>
cd ~/build/rel/WtOptionCore && ctest --output-on-failure -j4
  → 100% tests passed, 0 tests failed out of 25
```

改动涉及公共头 `OptionTimeService.h` / `StressAnalyzer.h`，按 AGENTS.md 要求做了全量重编，并同步重建全部 `test_*` 二进制后再跑回归（避免 `.so` 与旧测试二进制 ABI 不同步导致的假阴性）。

---

## 13. 第五轮：按优先序实施交付收口与新提交风险加固（2026-12-13）

针对四份报告交叉复核发现的“前端/中间件漏提交、S0-4 平仓净额漏洞、S0-9 无限重试闩、`aepInline` 缺硬门禁、报告口径不一”五项问题，按建议顺序完成实施：

1. **交付完整性**：`ui/optiontrader-ui`（`types.ts`、`HealthPanel.tsx`、`HealthPanel.test.tsx`、`AnalysisPanels.tsx`、`middleware/main.py`）入库；新增受版本控制的生产配置模板 `config/option_strategy_prod_cu.yaml`（`run_config_validator` 校验 `errors=0 warnings=0 unknown=0`），显式声明代码配套要求与 Batch A / Batch B 灰度开关。
2. **S0-4 加固（`ComboOrders.{h,cpp}`、`QuotePipelineHost.h`、`HftOptionStrategy.cpp`）**：
   - 废除 `filled - otherFilled - unwound` 跨腿累计成交轧差，改为**单腿带符号净持仓（含平仓成交）+ 在途平仓量**记账，修复“本腿平仓后对腿迟到成交导致裸腿”的漏洞；
   - 平仓单被拒/取消时按未成交量释放在途额并立即补发；新增 `checkUnwindTimeout()`（默认 2s，最多 5 次重定价，超限告警停止）；
   - 新增 `ComboExecContext::getUnwindPrice`（实盘取对手价 ±1 tick），Simul 补齐 1-tick 激进滑点；`on_entrust` 拒单接入组合单终态机；
   - 新增 `scannerThrottle.comboUnwindOnFail` 灰度开关（默认 true）。
3. **S0-9 加固（`OptionQuoteManager.{h,cpp}`、`OptionTradingGrid.{h,cpp}`、`OqmConfigLoader.cpp`、`ComponentSchemas.h`）**：
   - 新增 `SendBlockedFn`（通道断开 / `_forbiddenBackoff` 等本地确定性拦截不触发重试闩）；
   - 重试按批去重计数（双边同败计 1 轮）、指数退避（400ms 起、上限 16×）、`send_fail_max_retries`（默认 5）耗尽后同时阻断维护通道与主循环 `UT_NEW` 重发，直至目标价量变化或 session 重置；
   - 退避期不再阻塞正常改价/撤单；新增 `enable_send_fail_retry` 灰度开关。
4. **`aepInline` 硬门禁与线程安全（`OptionAsyncEventProcessor.{h,cpp}`、`HftOptionStrategy.cpp`）**：
   - 新增 `isBacktestContext()`（多态 RTTI 识别 `HftMocker`，不依赖在未开 `share_domain` 时同样返回空的 `sync_param`，不改框架 ABI）；非回测上下文配置 `aepInline: true` 直接 `LL_ERROR` 拒绝；
   - `drainInline()` 改为 `thread_local` 同线程重入保护 + `_inline_mtx` 跨线程串行化，既防多生产者竞争 SPSC 环，又避免同步回调下非递归锁自死锁。
5. **报告口径收敛**：修正专项复核 §7.3-14 残留的“sticky 移到取整之后”；更正信号专项报告 §7（golden 仅覆盖 legacy + structural）与 §8.2（生产 alpha 实为全启用）两处失实表述。

**验证基线（Linux 原生 ext4，`~/wt_sig_src` + `~/build/wt_sig_rel`）**：全量 Release 构建 0 错误、改动文件 0 告警；CTest **27/27 通过**（新增跨腿迟到成交、平仓拒单/超时重定价上限、Simul tick 滑点、本地拦截/重试上限、RTTI 门禁与多生产者内联排空用例）；`configbt_option_replay.yaml` 与 `_scan_norand.yaml` golden 结构集逐字匹配、HARD=0；前端 `tsc -b` + vitest 20/20 + 协议同步 0 漂移；ABI 头文件 120/120。分批上线操作方案见 `signal-coupling-review-and-replay-2026-12-12.md` §11.5（生产部署由用户拍板，未擅自重启）。


