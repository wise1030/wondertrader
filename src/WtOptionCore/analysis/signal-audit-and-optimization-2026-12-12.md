# WtOptionCore 信号（Signal）专项审计、优化设计与落地验证报告

- **日期**：2026-12-12
- **审计与实施对象**：`src/WtOptionCore`（信号装配、Alpha/Risk 信号、方向预测器、报价消费链、UI 健康观测）及 `ui/optiontrader-ui`
- **对照源项目**：`/mnt/d/gf_pc/WonderTrader/quantbox`（`quantbox/signals`、`quantbox/strategy/stratlib/prediction`、`optiontrader`、`quantbox/strategy/optioncore`）
- **基线状态**：仓库 HEAD `7adc0076` + 工作区已有未提交的 P0/P1 修复（`StressAnalyzer`、`OptionTimeService`、`RiskSignals` 等，保持原样未覆盖）；本次仅叠加信号专项改动，未提交 commit，未触碰 `src/WtFutuCore` 未提交修改。
- **证据纪律**：全部结论来自源代码与实测命令输出，未采信历史分析文档。
- **后续复核更正（2026-12-12 夜 / 2026-12-13）**：本文 §7「golden 逐字匹配证实报价数值零变化」与 §8.2「生产 5 个 alpha 均 `enable: false`」两处表述**已被后续源码/配置复核证伪**（详见 `signal-coupling-review-and-replay-2026-12-12.md` §3 D1/D2 与本文对应段落的就地更正）；`WarmingUp` 死状态、作用域金丝雀、风控 widen 校验等耦合加固（N1–N4）及 S0-4/S0-9 加固见该报告 §9–§11。

---

## 0. 结论摘要

1. **源项目（quantbox）的 signal 计算不是独立线程**：虽然通过 Lua 配置装配、由 `SignalManager` 统一调度，但全库没有信号计算线程，依赖**主事件循环上的 3ms 定时器（或消息触发器）同步计算**，并以单线程串行保证无锁读取。
2. **当前项目（WtOptionCore）同样不是独立线程**：所有信号与方向预测都在 **AEP worker 单写者线程**上随事件批同步执行，已从源项目的“3ms 空轮询”升级为“事件批驱动”，但存在 **逐合约×逐信号重复虚调用、遗留预测器死路径、滚动方差重复遍历、逐 tick 评估入队、缺乏信号健康门** 五处可优化点。
3. **优化已按“轻量信号保持同步、重模型才异步”的原则落地**：未盲目引入多线程，而是完成了**批级作用域缓存、信号健康门（半开自愈）、死代码清理、O(1) 滚动标准差、200ms 评估采样节流及 UI 健康展示**。
4. **验证全部通过**：Linux 原生 ext4 Release 构建零告警、CTest **25/25**、两组 golden 回放（`default` / `scan_norand`）**逐字精确匹配**（累计 3,184,988 ticks，HARD 错误 0）、前端 `tsc -b` + vitest **20/20** + 协议同步 **0 漂移**、ABI 头文件守护 **120/120**。

---

## 1. 审计问题与范围

本次专项审计回答三个问题：

1. 源项目中 signal 根据配置调用，其**计算线程是否独立**？如何被触发与消费？
2. 当前项目（WtOptionCore）的 signal 是如何装配、在**哪个线程**、以什么频率计算的？
3. 是否存在优化可能？哪些优化值得做，哪些属于过度设计？

---

## 2. 源项目（quantbox）源码实证

### 2.1 配置驱动的装配链

- `optiontrader/optiontrader.cc:342-350`：将 `SignalManager` 与 `SignalManagerFactory` 注册进 `TradingContext`。
- `optiontrader/OptionTraderStrategy.cc:528-557`（`initPredictor`）：按 Lua 配置创建 `IPredictor`（通常为 `SignalsPredictor` / `TriggerSignalsPredictor`），挂载到 `OptionGrid`；若实现了 `Triggerable` 则创建 `TriggerEngine`。
- `quantbox/strategy/stratlib/prediction/SignalsPredictor.cc:205-260`（`addModel`）：从 Lua `model.lua` 读取信号规格与权重，经 `SignalBuilder` 构建 `SignalManager` 与 `TargetInfo`。
- 注意：`CompositeOptionPricer.cc` 自身**并未**使用 `SignalManager`，其 `alpha_adjustment`（`CompositeOptionPricer.cc:2309-2381`）是硬编码的 EMA/basis/flow；`OptionTraderStrategy::onSignalChanged`（`:422-449`）仅订阅控制/恐慌信号。

### 2.2 线程模型：单事件循环同步执行（无独立计算线程）

- **实证**：对 `quantbox/signals/` 全目录检索 `boost::thread | std::thread | create_thread | detach(`，**零命中**。
- **定时器路径（默认 3ms）**：
  - `SignalManager` 继承 `IClockListener`（`quantbox/signals/SignalManager.h:43,149`）。
  - 默认计算间隔 `CALC_SIGNAL_INTERVAL_USECS = 3000`（**3ms**，`SignalManager.h:50`）。
  - 开盘时调用 `m_clockMonitor->scheduleWakeupCall(this, ctv + m_tvCalcSignalInterval, R_CALC_SIGNAL, PRIORITY_SIGNALS_SignalManager)`（`SignalManager.cc:255`）。
  - 每次 `onWakeupCall` 在事件循环线程上同步执行所有 target 的 `calcSignal()`（加权求和并回调 `SignalsPredictor::onCalcSignal`），随后将自身重新调度到 3ms 后（`SignalManager.cc:314-318`）。
- **消息触发路径**：
  - `TriggerEngine` 包装 `TriggerListDriver`（`TriggerEngine.cc:35-48`），在标的行情消息到达并经过短超时合并后触发 `onFire`（`:76-79`）。
  - `OptionTraderStrategy::onTriggerUpdate`（`OptionTraderStrategy.cc:702-705`）在同一事件循环调用 `refreshPrediction()` → `calcSignal()`。
- **无锁消费的前提**：
  - `OptionGrid::__updateAtmSig()`（`quantbox/strategy/optioncore/OptionGrid.cc:1102-1112`）直接读取 `m_spPredictor->getPrediction()`（普通 `double`），**不加锁**——安全性完全依赖生产者与消费者处于同一事件循环线程。
- **跨进程形态**：
  - `RemoteSignal` / `CachedSignal`（`quantbox/signals/RemoteSignal.h`、`CachedSignal.h`）通过 TCP 从外部 `sigserver` 订阅信号，属于外部信号源，并非本地计算线程。

### 2.3 源项目模式的得失

| 维度 | 评价 |
|---|---|
| 优点 | 零锁、零跨线程拷贝、执行顺序确定、可复现 |
| 缺点 | 3ms 固定唤醒在无行情时持续空转；信号更新最多滞后 3ms；`SignalManager` 与 `CompositeOptionPricer` 双轨并存 |

---

## 3. 当前项目（WtOptionCore）改造前实现与问题

### 3.1 配置装配

- `SignalHost::setupSignals`（`SignalHost.h:42-117`）：读取 `signals.alpha[]` / `signals.risk[]`，经 `SignalFactory` 注册表创建实例，支持 `signals.strict` 失败显式关闭 alpha 与 `AlphaMode`（`off / signals / legacy`）。
- `SignalHost::setupPredictor`（`SignalHost.h:121-165`）：按 `predictor.underlying_direction` 创建方向模型（`ema_slope` / `linear_combo` / `linear_model`）。

### 3.2 线程模型：全部在 AEP worker 单写者线程同步执行

| 驱动时机 | 改造前代码位置 | 执行的计算 |
|---|---|---|
| 每批开始 | `HftOptionStrategy.cpp:2300-2308` | 下发连续时钟 `setSignalTime` |
| 期权逐笔成交（`tradeVolume>0`） | `HftOptionStrategy.cpp:2089-2101` | 遍历调用 `sig->onTradeTick`（更新 flow EMA） |
| 全局标的 tick | `HftOptionStrategy.cpp:2123-2129` | `onUnderlyingTick`（EMA / 线性组合 + `windowStd`）+ `publishForecast`（含评估入队） |
| 自身成交回报 | `HftOptionStrategy.cpp:2894-2906` | `sig->onFill`（Toxicity） |
| SLOW 定价初始化 | `CompositeOptionPricer.cpp:686-692` | 遍历调用 `sig->onBatchStart` |
| SLOW 逐合约失真调整 | `CompositeOptionPricer.cpp:447-494,769,1819-1897` | **每个行权价 C/P 两腿 × 每个启用信号**，调用 `getVegaAdjust` + `getDeltaAdjust` 两次虚函数 |
| 风控检查 | `CompositeOptionPricer.cpp:2220-2229` | `sig->onBatchEnd()` + `getAction()` / `getWidenFactor()` |

类内 `EMAFilter`、deque 与权重均无锁，依赖 AEP 单写者封闭性；UI 仅读取 worker 构建的快照。

### 3.3 审计发现的五个问题

1. **`O(合约数 × 信号数)` 重复求值**：SLOW 路径对每个行权价的 OTM/ITM 两腿都执行 `alpha_adjustment`，其中 4 个信号输出与合约完全无关（如 `VegaFlowSignal::getVegaAdjust` 首行即 `(void)od;`，却逐合约重写 `mutable m_lastVolShift`），3 个信号仅依赖 expiry 的期限缩放，却在每个合约上重复 `getExpiryData()` + `std::sqrt`。
2. **遗留预测器死路径**：`HftOptionStrategy.cpp:1140-1163` 创建的 `wt_option::SignalsPredictor`（`Predictor.h:62-91`，硬编码 `alpha=0.3`）由 `_triggerEngine` 每秒驱动并写入 `_predEvaluator`，但报价链并不消费它（`AtmSigSignal` 读的是 `SignalHost::_dirPredictor` 写入的 `grid->setAtmSigForecast`）；其产出的 `fwd30s hit` 芯片还会误导运维。
3. **`windowStd` 重复遍历**：`LinearComboDirectionPredictor.cpp:202-216` 每个标的 tick 都对 deque 做 fast/slow 两遍遍历求标准差。
4. **评估样本逐 tick 入队**：30s horizon 的预测在每个标的 tick 都向 `_dirPredEvaluator` 压入样本，造成不必要的 deque 增长与到期结算开销。
5. **缺乏信号健康门**：`alphaEmaReady` 在样本不足或输入中断时仅静默返回 0，运维无法区分“市场平静无信号”与“信号卡死/数据异常”；自定义信号若输出 NaN 会直达 `shiftRaw` 触发整合约 `QuoteInputGuard` 停报。

---

## 4. 设计建议方案（含线程选型决策）

### 4.1 为什么不为轻量信号引入独立计算线程

- 当前 `ema_slope` / `linear_combo` / `VegaFlow` / `Toxicity` 均为 **O(1) 轻量算术**，单次耗时在纳秒至亚微秒级。
- 改为独立线程需引入无锁队列、序号同步与过期丢弃，反而增加延迟与复杂度，并破坏 AEP 单写者纪律及回放时序确定性。
- 源项目经验同样表明：单线程串行 + 事件驱动合并（当前 AEP 批边界天然优于源项目 3ms 空轮询）是低延迟做市信号的正确形态。

### 4.2 未来接入重型模型时的异步规范（本次不提前实现）

仅当未来引入 ONNX / LSTM / 大规模横截面模型时，复用仓库已有的 `SingleFlightTaskRunner`（已服务于 `AsyncVolFitter` / `AsyncStress`）或专用 SPSC 推理线程：

1. worker 投递不可变特征快照 `{seq, ts, price, ...}`；
2. 后台线程推理后写入双缓冲/原子 `DirectionForecast{seq, expected_move_bps, confidence, horizon_sec}`；
3. worker 仅无锁读取最新结果，沿用 `stale_sec` / `horizon_sec` 过期自动清零机制——慢推理不阻塞报价，过期预测自动失效。

### 4.3 本次落地的五项同步优化

1. **批级作用域缓存**：按 `Global / PerExpiry / PerOption` 分级缓存信号输出。
2. **信号健康门**：借鉴源项目 `isOK()` / `checkSignalsOK()`，增加 `Stale` / `Fault` 状态、连续异常自动摘除与半开自愈。
3. **清理死路径**：移除无人消费的 `_predictor` / `_triggerEngine` / `Predictor.h`。
4. **O(1) 滚动标准差**：定长环形缓冲 + `long double` 前缀和。
5. **评估采样节流**：`publishForecast` 评估入队按 200ms 节流，报价槽位仍逐 tick 刷新。

---

## 5. 实际执行落地明细

### 5.1 信号接口与作用域标注

- **`src/WtOptionCore/Signals/ISignal.h`**
  - 新增 `SignalScope { PerOption, PerExpiry, Global }`，`IAlphaSignal::outputScope()` 默认 `PerOption`（外部自定义信号安全兜底）。
  - 新增 `SignalHealth { WarmingUp, Ok, Stale, Fault }` 与 `signalHealthName()`。
  - `ISignal` 内置健康计数：`kMaxConsecutiveFaults = 3`、`noteSignalValid()`、`noteSignalFault()`、`resetHealth()`、`isOK()`。
  - `IAlphaSignal` 新增 `staleSec()`（默认 0）与 `lastInputTime()`（默认 -1）。
- **`src/WtOptionCore/Signals/AlphaSignals.h`**

| 信号 | `outputScope()` | `staleSec()` / `lastInputTime()` |
|---|---|---|
| `VegaFlowSignal` | `Global` | `m_staleSec` / `m_ema.getLastTv()` |
| `DeltaFlowSignal` | `Global` | `m_staleSec` / `m_ema.getLastTv()` |
| `AtmSigSignal` | `Global` | 默认（无 stale 检查） |
| `RollEmaSignal` | `Global` | `m_staleSec` / `m_ema.getLastTv()` |
| `ForwardSpreadSignal` | `PerExpiry`（读分月 `emaForwardSpread`） | 默认 |
| `FrontFutSkewSignal` | `PerExpiry`（`mat_adjusted`） | `m_staleSec` / `m_ema.getLastTv()` |
| `FrontAtmvFlowSignal` | `PerExpiry`（`mat_adjusted`） | `m_staleSec` / `m_ema.getLastTv()` |

### 5.2 批级缓存与健康检查（`CompositeOptionPricer.{h,cpp}`）

- 新增 `AlphaEvalSlot`、`rebuildAlphaSlots()`、`updateSignalContext()`、`refreshAlphaSignalCache()`、`evalSignalChecked()`。
- `refreshAlphaSignalCache()`：
  - `Global` 信号每批求值 1 次；
  - `PerExpiry` 信号按到期月选取一个代表合约（仅读 `getExpiry()/getExpiryData()`），每到期月求值 1 次；
  - `PerOption` 信号在 `alpha_adjustment` 中按需直评（同样经过健康检查）。
- `evalSignalChecked()`：
  - **NaN/Inf 拦截**：输出强制归零，连续 3 次进入 `Fault` 并打 `LL_ERROR`（`AlphaDiag` 追加 `excluded(Name:fault)`）；
  - **半开自愈**：`Fault` 信号仍参与探测求值（输出仍强制归零），一旦恢复有限值立即清除 `Fault` 并打 `LL_WARN` 恢复；
  - **Stale 标记**：`now - lastInputTime() > staleSec()`（含跨午夜回绕处理）时标记 `Stale`，输出仍由 `alphaEmaReady` 门控为 0，但状态可观测。
- `computeAlphaOnly()` 同步调用 `updateSignalContext()` + `refreshAlphaSignalCache()`，保证审计/测试直调与正式管线行为一致。

### 5.3 清理遗留预测器与评估口径修正

- 删除 `src/WtOptionCore/Predictor.h`，并从 `CMakeLists.txt` 的 `OPTION_CORE_HEADERS` 移除。
- 移除 `HftOptionStrategy` 的 `#include "Predictor.h"`、`_predictor`、`_triggerEngine`、1s 初始化块、`_triggerEngine->onTick` 及无调用方的 `publishDirectionForecast()`。
- `UiSnapshotView` 的通用 `pred.resolved / hitRate / mae` 改由真实的 `_dirPredEvaluator` 提供（原唯一 feeder 为已删除的朴素 EMA）；`AnalysisPanels.tsx` 中 `PredChips` 标签由 `fwd30s hit` 更正为 `dirPred hit`；`README.md` 与 `PredictionEvaluator.h` 注释同步更新。

### 5.4 方向预测热路径优化

- **`LinearComboDirectionPredictor.{h,cpp}`**
  - `Factor` 内的 `std::deque<double> retWin` 替换为定长环形缓冲 `retBuf` +  chronological 前缀和 `retPrefix / retPrefixSq`（`long double`）。
  - 前缀和仅在 **1s 桶推进（每秒每因子至多一次）** 时重建；每 tick 的 fast/slow `windowStd` 仅做两次前缀差分，复杂度 **O(1)**。
  - 保留原有语义：同桶最后价覆盖、跨桶 `r / sqrt(dt)`、超过 `slowRetCap` 的长间隔清空历史、样本标准差 `n-1` 分母、负方差舍入保护。
- **`SignalHost.h`**
  - 新增 `setEvalSampleIntervalSec(double)`（默认 **0.2s**，`<=0` 逐 tick 采样，时钟回拨自动重置）。
  - `publishForecast` 中 `grid->setAtmSigForecast` **仍逐 tick 更新**（报价行为零变化），仅 `m_predEval->onPrediction` 按间隔节流。

### 5.5 UI 健康观测贯通

- `UiSnapshotView::SignalInfo` 新增 `ok`（bool）与 `state`（`warmup | ok | stale | fault`）。
- `UiSnapshotBuilder.cpp` 输出 `signals[].ok` 与 `signals[].state`。
- `HftOptionStrategy.cpp` 构建快照时从 `ISignal::isOK()` / `health()` 填充。
- 前端 `types.ts` 同步可选字段（旧版 `.so` 缺字段时按健康处理，向后兼容）；`HealthPanel.tsx` 新增导出纯函数 `signalSummaryText`，对 `stale` / `fault` 信号追加状态后缀并标红告警。

---

## 6. 验证结果与实测证据

### 6.1 构建与静态门禁（Linux 原生 ext4，规避 drvfs 混合布局 .o）

```text
# 源码同步至独立原生目录 ~/wt_sig_src（不占用他人 ~/wt_src）
cmake ~/wt_sig_src -B ~/build/wt_sig_rel -DCMAKE_BUILD_TYPE=Release
  → WtOptionCore ABI hash: 2bb5e0a3e986eff6edd5f82cf9bdccbc0594bc543d68b42cd4129c9511c5cf56
make -j$(nproc)   # 于 ~/build/wt_sig_rel/WtOptionCore
  → [100%] Built target test_enhancements（全部库与测试目标 100% 通过）
  → 本次改动库文件在 -Wall -Wextra -Wshadow -Wmisleading-indentation 下零告警
nm -D --undefined-only libWtOptionCore.so
  → 未新增任何 wtp / WtCore 未定义符号
python3 scripts/check_abi_headers.py
  → ABI header coverage OK: 120 listed headers, transitive closure 120 — no gaps.
```

### 6.2 C++ 全量单元/回归测试

```text
cd ~/build/wt_sig_rel/WtOptionCore && ctest --output-on-failure
  → 100% tests passed, 0 tests failed out of 25
  → Total Test time (real) = 2.07 sec
```

新增 C++ 用例覆盖：

- `tests/test_alpha_architecture.cpp`
  - `test_builtin_signal_scopes`：7 个内置信号作用域与外部信号默认 `PerOption`；
  - `test_batch_signal_cache`：2 到期月 × 2 行权价（8 合约）真实 SLOW 批次下，`Global` 每批仅调用 1 次、`PerExpiry` 每批每到期月仅 1 次，且数值与手算完全一致；
  - `test_signal_health_gate`：连续 3 次 NaN 触发 `Fault` 并归零、半开探测不泄漏 NaN、恢复有限值后自愈、`VegaFlow` 超 `stale_sec` 标记 `Stale`。
- `tests/test_signal_predictor_config.cpp`
  - `test_vol_change_bps_window_reference`：40s 非均匀 tick（含桶内噪声价与环形缓冲回绕）下，O(1) 前缀和标准差与两遍参考实现误差 `< 1e-9`；
  - `test_publish_forecast_eval_throttle`：6 个 50ms 间隔 tick 在默认节流下仅记录 2 个评估样本（关闭节流则记录 6 个），且网格预测槽位保持新鲜。

### 6.3 Golden 端到端回放（隔离环境，不污染 `dist/`）

在 Linux 原生目录 `~/wt_replay_iso` 部署新编 `libWtOptionCore.so`，只读软链 `dist/WtBtFutu/storage` 的 4 天 cu2607 DSB 数据（每日 56 个合约）：

```text
================ configbt_option_replay.yaml ================
runtime HARD errors: 0
GOLDEN default: EXACT MATCH
================ configbt_option_replay_scan_norand.yaml ================
runtime HARD errors: 0
GOLDEN scan_norand: EXACT MATCH
（4 天累计 session_end total_ticks = 3,184,988，结构基线逐字一致）
```

### 6.4 性能基准与前端门禁

```text
~/build/wt_sig_rel/WtOptionCore/test_replay_benchmark
  → REPLAY_BENCH options=1000 ticks=100 samples=100 p50_us=1 p95_us=1 p99_us=1 p999_us=2 max_us=2

cd ui/optiontrader-ui/frontend && npm run check
  → tsc -b 通过（项目引用全量类型检查）
  → vitest run：Test Files 2 passed (2)，Tests 20 passed (20)（含 3 个新增 signalSummaryText 用例）
  → check_protocol_sync.py：[ok] ts-only: 0，protocol sync OK (no broken frontend fields)
```

---

## 7. 行为兼容性与影响评估

| 项目 | 影响 |
|---|---|
| 报价数值 | 缓存仅消除重复计算，不改变权重加权与 cap 公式。**证据限定（2026-12-12 夜更正）**：当时两组 golden 回放 YAML 无 `signals.alpha` 段，走的是 `Legacy` 分支且 golden 仅含 structural 层（不含成交集），因此**不能**作为新信号路径数值零变化的实证；信号路径归因后由 `configbt_option_replay_signals*.yaml` 覆盖（见 `signal-coupling-review-and-replay-2026-12-12.md` §7–§8） |
| 自定义/外部 Alpha 信号 | 默认 `PerOption`，保持逐合约求值语义，无需修改即可安全运行 |
| 风控与故障语义 | 新增 NaN/Inf 拦截（原先会污染 `shiftRaw` 触发 `QuoteInputGuard` 清报价），连续 3 次异常才摘除且可自愈，不误杀单次抖动 |
| UI 协议 | 仅新增可选字段 `signals[].ok/state`；旧前端/旧 `.so` 混合使用均不崩溃，`check_protocol_sync.py` 通过 |
| 工作区隔离 | 未修改/提交 `src/WtFutuCore` 及已有 P0/P1 未提交修复；未覆写 `dist/` 与 `src/build_all/` |

---

## 8. 遗留事项与后续建议

1. **回放 YAML 失修（存量问题，建议单独修复）**：
   - `src/WtOptionCore/replay/configbt_option_replay*.yaml` 均停留在 2026-11-10，未跟上 **2026-12-07** 新增的“每个 expiry 必须显式配置 `underlyingCode`”强校验。
   - 直接运行仓库内 `run_option_replay.sh` 会因 `expiries missing underlyingCode: 202607` 拒绝启动。本次仅在隔离目录临时补齐 `underlyingCode/hedgeCode` 完成验证；建议后续统一补齐回放 YAML 并刷新相关说明。
2. **生产 Alpha 现状（2026-12-12 夜更正）**：
   - 原文误引 `analysis/evidence/` 历史快照称“5 个 alpha 均 `enable: false`”；实际当时线上 `dist/WtRunnerOption/config.yaml` 中 5 个 alpha **全部 `enable: true`**，其中 `FrontFutSkew`（weight 0.25）量纲错误且长期饱和、独占 98.3% alpha 价格位移，`AtmSig` 因无 `predictor` 段恒为 0。
   - 处置：生产配置已关闭 `FrontFutSkew` 与 `AtmSig`，并在 `pricer.alpha.caps` 增加 `3.0 / 3.0 / 5.0` 价格兜底 cap；`FrontFutSkew` / `FrontAtmvFlow` 须先重新推导量纲与期限缩放约定（对齐 `VegaFlow` 禁止 `/sqrt(mat_adjusted)` 的约定）并标定后方可重新启用。
3. **重型模型接入**：
   - 若后续引入 ONNX/LSTM 等推理耗时 >10µs 的模型，按 §4.2 复用 `SingleFlightTaskRunner` 做快照式异步推理，禁止在 AEP worker 上直接执行阻塞推理。
