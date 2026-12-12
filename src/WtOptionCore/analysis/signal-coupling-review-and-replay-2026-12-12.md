# Signal 方案合理性复核 / signal↔pricer 耦合分析 / 回放重配与执行

- **日期**：2026-12-12
- **对象**：`src/WtOptionCore/analysis/signal-audit-and-optimization-2026-12-12.md`（下称「方案」）及其在当前工作区的实际落地代码
- **证据纪律**：结论只采信 `.h/.cpp/.cc/.yaml/.py` 源码与本轮实测命令输出；方案文档本身按既定纪律**不作为证据**，只作为被审对象
- **标注**：✅ = 本人读码/实测验证；⚠️ = 读码推断未做运行时验证；❌ = 未验证
- **本轮不改动生产配置**（`dist/WtRunnerOption/config.yaml` 未触碰）；只改了 `src/WtOptionCore/replay/*.yaml`

---

## 0. 结论摘要

1. **方案的落地是真的**：作用域枚举、健康门、批级缓存、O(1) 滚动标准差、评估节流、UI 健康字段都能在当前工作区代码里逐条对上（§1）。
2. **「signal 与 pricer 耦合」确实存在，但分层看，只有方案新引入的那一层有问题**（§2）：
   - 继承自源项目的数据/生命周期耦合（信号吃 `OptionData`/`OptionGrid`、由 pricer 驱动 `onBatchStart`）在单写者进程内引擎里是**可接受**的，源项目 quantbox 同样如此；
   - 方案新加的 `outputScope()` 声明契约与健康门把**求值策略与健康状态的所有权搬进了 pricer**，形成两条新的、无编译期/运行期保护的耦合轴 —— 这是真正需要处理的部分。
3. **方案自身有 4 处与代码/生产配置不符**（§3），其中两处会误导决策：
   - 「两组 golden 逐字匹配证实报价数值零变化」**不成立**：回放配置没有 `signals.alpha` 段，alpha 自动解析为 `legacy`，golden 根本没走新信号路径；
   - 「生产 5 个 alpha 均 `enable: false`」**与生产配置相反**：`dist/WtRunnerOption/config.yaml:239-272` 全部 `enable: true`。
4. **回放已重新配置并执行完毕**（§4）：5 个存量 YAML 补齐 `expiries[].underlyingCode/hedgeCode`（原本 fail-fast 拒启动）；新增 `configbt_option_replay_signals.yaml` 覆盖信号路径；原生 FS 全量重编 + ctest **25/25**；`default` / `scan_norand` 两组 golden **逐字匹配**、HARD 错误 0。
5. **回放本身有两个既有缺陷，本轮已定位并给出一个已验证的修复**（§4.4）：
   - 回测撮合按对手价成交，实盘成交价偏离安全网在开盘几分钟内误触发 auto-panic，且状态机拒绝降级 → **整个 session 不再报价**（0602 有 484 单，0603–0605 `orders=0`）；在回放配置里关掉 `panic.enable_fill_price_checker` 后，4 天全部恢复报价（10239/1016/873/864 单）。
   - `AlphaDiag` 用**墙钟**节流，回放 4 个仿真日压缩进 ~80 秒墙钟 → 每合约只打 1 条诊断且全为 0，**当前回放无法用于信号标定**。
6. **遗留项方案**见 §5（含 S0-12 的三个可选项与推荐，以及本轮新增的 4 个待决策项）。

---

## 1. 方案落地逐条核实

| 方案声称 | 代码实证 | 判定 |
|---|---|---|
| `SignalScope {PerOption, PerExpiry, Global}`，默认 `PerOption` | `Signals/ISignal.h:26-33`、`:137` | ✅ |
| `SignalHealth {WarmingUp, Ok, Stale, Fault}` + `signalHealthName` | `Signals/ISignal.h:41-47`、`:50-58` | ✅ |
| `ISignal` 内置健康计数（`kMaxConsecutiveFaults=3` 等） | `Signals/ISignal.h:59-93` | ✅ |
| `IAlphaSignal::staleSec()/lastInputTime()` | `Signals/ISignal.h:138-141` | ✅ |
| 7 个内置信号的作用域标注（4 Global / 3 PerExpiry） | `Signals/AlphaSignals.h:51,94,131,150`（Global）、`:177,205,231`（PerExpiry） | ✅ |
| `AlphaEvalSlot` / `rebuildAlphaSlots` / `updateSignalContext` / `refreshAlphaSignalCache` / `evalSignalChecked` | `CompositeOptionPricer.h:462-473`、`CompositeOptionPricer.cpp:1805-1921` | ✅ |
| Global 每批 1 次、PerExpiry 每到期月 1 次 | `CompositeOptionPricer.cpp:1890-1918`（Global 直评；PerExpiry 取 `repByExp` 代表合约） | ✅ |
| NaN/Inf 拦截 + 连续 3 次 Fault + 半开自愈 | `CompositeOptionPricer.cpp:1841-1873` | ✅ |
| `computeAlphaOnly()` 同步刷新缓存 | `CompositeOptionPricer.h:379-384` | ✅ |
| 删除 `Predictor.h` / `_predictor` / `_triggerEngine` | `git status`：`D src/WtOptionCore/Predictor.h`；`HftOptionStrategy.cpp` 无 `Predictor.h` 引用 | ✅ |
| O(1) 滚动标准差（前缀和 + 环形缓冲） | `Signals/LinearComboDirectionPredictor.{h,cpp}` 已改（工作区 M） | ✅（未逐行复核算法，方案 §6.2 有对拍用例） |
| 评估采样 200ms 节流、报价槽位仍逐 tick | `SignalHost.h:196-232`（`setEvalSampleIntervalSec`，默认 0.2；`setAtmSigForecast` 在节流判断之前） | ✅ |
| UI `signals[].ok/state` | `HftOptionStrategy.cpp:6390-6399`、`UiSnapshotView.h`、`UiSnapshotBuilder.cpp`、前端 `types.ts`/`HealthPanel.tsx` | ✅ |

**结论**：方案不是纸面设计，代码确实在（且与本轮之前的 S0 修复共存于同一工作区）。

---

## 2. signal ↔ pricer 耦合分析

### 2.1 耦合分层（现状）

| 层 | 形态 | 证据 | 评价 |
|---|---|---|---|
| L1 数据耦合 | 信号接口直接吃 pricer 域对象：`OptionData*`、`SignalContext{grid, frontForward, frontAtmVol, time}`；信号读 `od->values(0)` 的 theo/greeks | `Signals/ISignal.h:19-25`、`:101-112`；`Signals/AlphaSignals.cpp:48-65`（`flowGuard` 读 theo/盘口/delta）、`:66-90`（`vegaRef` 读全网格 ATM vega） | **可接受但有隐性依赖**：信号的输入质量取决于 pricer 上一轮算出的 theo/greeks；pricer 若未拟合完成，flow 信号会静默失真。源项目 quantbox 同构 |
| L2 生命周期耦合 | pricer 拥有信号并在批次边界驱动：`setAlphaSignals` → `onBatchStart` → 求值 → `onBatchEnd`；策略负责 `onTradeTick`/`onFill`/`setSignalTime` | `CompositeOptionPricer.cpp:686-689,1805-1821`；`HftOptionStrategy.cpp:2281-2287,2871` | **可接受**：单写者、无锁、时序确定，是低延迟做市的正确形态（方案 §4.1 的判断成立） |
| L3 **策略耦合（方案新增）** | 信号必须**声明**自己依赖哪些数据（`outputScope()`），pricer 据此决定缓存与求值方式 | `Signals/ISignal.h:137`；`CompositeOptionPricer.cpp:1890-1918` | **有问题**：见 §2.2 F2 |
| L4 **健康所有权倒置（方案新增）** | 健康状态字段在信号里，但**状态迁移逻辑在 pricer**（`evalSignalChecked` 调 `noteSignalValid/noteSignalFault/setHealth`）；风控信号完全不参与 | `CompositeOptionPricer.cpp:1831-1873`；`ISignal.h:75-93` | **有问题**：见 §2.2 F1、F4 |

### 2.2 实证问题

**F1（P2，可观测性；✅）`SignalHealth::WarmingUp` 是死状态，健康信号永远显示 `warmup`**

状态迁移只有三条路径（`CompositeOptionPricer.cpp:1855-1872`）：

- 非有限输出 → `noteSignalFault()`，连续 3 次才 `Fault`；
- 有限输出 → `noteSignalValid()`，而它**只在 `Fault` 时**把状态改成 `Ok`（`ISignal.h:81-85`）；
- stale 分支里，只有 `health == Stale` 或 `wasFault` 才置 `Ok`（`:1866-1871`）。

因此一个**从未 stale、从未 fault 的健康信号，状态永远停在 `WarmingUp`**。全仓 `setHealth(...)` 仅 pricer 这 3 处调用（grep 实证）。后果：

- `HealthPanel` 对 7 个内置 alpha 长期显示 `warmup`（`HftOptionStrategy.cpp:6390-6399` 直接读 `health()`）；
- **风控信号（Toxicity/PnlLimit）从不经过 `evalSignalChecked`，永远是 `warmup` + `ok=true`**，UI 上与「正常」无法区分；
- 方案 §5.1/§5.5 声称健康门能区分 `warmup / ok / stale / fault`，实际 `Ok` 几乎不可达，`WarmingUp` 语义被污染（既是「预热中」也是「一直健康」）。

建议：把「有限输出且已过 warmup 门」作为 `Ok` 的迁移条件（信号侧提供 `isWarmedUp()` 或由 pricer 用 `alphaEmaReady` 语义判断），并给 `IRiskSignal` 同样的健康更新入口。

**F2（P1，契约安全；✅）`Global` 作用域用 `od = nullptr` 求值，且该契约无任何强制手段**

`CompositeOptionPricer.cpp:1893` 对 Global 槽位直接 `evalSignalChecked(*slot.sig, nullptr, ...)`。内置 4 个 Global 信号确实都不碰 `od`（`AlphaSignals.cpp:132-143`、`:169-178`、`:196-208`、`:252-260` 首行均 `(void)od;`），所以当前是安全的。但：

- `outputScope()` 默认值是 `PerOption`（安全兜底），**一旦第三方信号主动声明 `Global` 却读了 `od`，就是空指针解引用或静默错值**，没有任何编译期或运行期拦截；
- `PerExpiry` 的「只读 `getExpiry()/getExpiryData()`」同样只是注释约定（`ISignal.h:28-31`），代表合约由 `getAllOptions()` 顺序 + `m_active_expiries` 过滤后的**第一个**决定（`CompositeOptionPricer.cpp:1899-1904`）。`mat_adjusted()` 在 `getExpiryData()` 为空时回落 `0.25`（`AlphaSignals.cpp:14-19`），理论上与逐合约求值不等价（⚠️ 未构造出实际触发场景）。

建议：加一次性**自检（canary）**——每个声明 `Global`/`PerExpiry` 的信号在装配后的首个批次里，用代表合约与 `nullptr` 各求值一次并比对；不一致则降级为 `PerOption` + `LL_ERROR`。这比文档约定可靠。

**F3（P3；✅）Fault 判定语义随缓存改变**

Global 信号从「每合约求值」变成「每批 1 次」，`kMaxConsecutiveFaults=3` 的计数粒度随之从「3 次合约求值」变成「3 个批次」。输出本来就强制归零（`:1844-1845`），所以无价格风险，但「摘除延迟」变大，且 `Fault` 后仍每批探测求值（半开自愈）会持续消耗一次虚调用。

**F4（P2；✅）健康门对风控信号完全缺席**

`checkRiskSignals()` 只做 `onBatchEnd()` + `getAction()/getWidenFactor()`（`CompositeOptionPricer.cpp` 风控段），从不调 `noteSignalValid/noteSignalFault`。因此 Toxicity/PnlLimit 的 NaN/异常输出没有拦截（`getWidenFactor()` 若返回 NaN 会直接进 widen 链路），UI 状态恒为 `warmup`。

**F5（P1，回放可用性；✅）`AlphaDiag` 用墙钟节流，回放无法标定信号**

- `CompositeOptionPricer.cpp:1943-1946` 用 `m_marketNowMs` 做 60s 节流；
- `m_marketNowMs` 来自 `setMarketTime()`，两处调用点都传 `system_clock::now()`（`HftOptionStrategy.cpp:2368-2373`、`:3368-3371`）；
- 4 个仿真日（3,184,988 tick）在回放里只占 ~80 秒墙钟。

实测：信号模式回放全程只打出 **56 条** `AlphaDiag`（每合约 1 条），且**全部为 `v=0.0000,d=0.0000`** —— 这既不能证明信号没生效，也不能证明它生效了。方案里「用回放标定」的路径目前是断的。

顺带一个同源问题（✅）：`OptionAsyncEventProcessor.cpp:37-38` 把 `tick.updateTime` 也设成墙钟，于是回放里「行情新鲜度门」恒为真 —— **回放无法覆盖 stale-feed 保护**。

### 2.3 对「耦合是否有问题」的直接回答

- **L1/L2（继承层）**：不是这次方案引入的，也不建议改。单写者 + 事件批驱动 + 无锁读取，是这套引擎的正确形态；把它拆成独立线程/独立进程要付无锁队列、序号同步、过期丢弃的代价，而当前信号都是 O(1) 算术（方案 §4.1 判断成立）。
- **L3/L4（方案新增层）**：**有真实问题**，但不是「耦合致命」，而是三件事：
  1. 把「信号依赖哪些数据」变成**纯声明、纯约定**（F2）；
  2. 把**健康状态的迁移逻辑放在 pricer**，导致信号无法独立测试、且风控信号被漏掉（F1/F4）；
  3. 缓存把「每合约求值」改成「每批/每到期月求值」后，**没有任何等价性守卫**（F2 的 canary 就是为此）。
- 一句话：方案的**方向**（同步 + 批级缓存 + 健康可观测）是对的；**边界划错了**——健康与作用域应当由信号自证，pricer 只做「按声明缓存 + 按自证摘除」。

---

## 3. 方案文档与代码/生产配置的出入

| # | 方案表述 | 实际 | 影响 |
|---|---|---|---|
| D1 | §7：「报价数值**零变化**……两组 golden 逐字匹配证实」 | 回放 YAML 无 `signals.alpha` 段 → `resolveAlphaMode(0,false)=Legacy`（`Signals/AlphaMode.h:77-83`）。golden 只覆盖 legacy 硬编码 alpha | **新信号路径从未被 golden 覆盖**；零变化结论只对 legacy 成立（且 legacy 路径本轮未被修改，结论平凡） |
| D2 | §8.2：「5 个 alpha 当前均为 `enable: false`」 | `dist/WtRunnerOption/config.yaml:239-260` 五个 alpha 全 `enable: true`（VegaFlow 0.35 / FrontFutSkew 0.25 / DeltaFlow 0.20 / AtmSig 0.15 / RollEma 0.05），`:262-272` Toxicity + PnlLimit 亦 `enable: true` | **低估风险**：S0-12（FrontFutSkew 量纲）在生产是**活的** |
| D3 | 未提及 | 生产配置**没有 `predictor.underlying_direction` 段** → `AtmSigSignal::getDeltaAdjust` 因 forecast 槽为空恒返回 0（`AlphaSignals.cpp:196-208`） | 权重 0.15 是死权重；信号模式实际只有 4 个信号在贡献 |
| D4 | §8.1：回放 YAML 失修 | 属实：`expiries[]` 缺 `underlyingCode` → `HftOptionStrategy.cpp:1052-1067` fail-fast 抛异常 | 本轮已修（§4.1） |
| D5 | §6.3：golden 覆盖「4 天 cu2607，累计 3,184,988 ticks」 | 数字一致（✅ 本轮复现） | 但同 §3-D1：不含信号路径 |

---

## 4. 回放：重新配置与执行

### 4.1 配置改动（`src/WtOptionCore/replay/`）

1. **5 个存量 YAML** 各补 4 行（`expiries[0]` 增加 `underlyingCode: SHFE.cu.2607` + `hedgeCode: SHFE.cu.2607` + 注释）：`configbt_option_replay.yaml`、`_attr`、`_scan`、`_scan_norand`、`_ui`。
   - 依据：`HftOptionStrategy.cpp:1046-1067`（12-07 规则：每个 expiry 必须显式给定价标的，缺失即抛 `runtime_error` 拒启动）。
2. **新增 `configbt_option_replay_signals.yaml`**（基于 default），目的是让回放真正进入 `AlphaMode::Signals`：
   - `signals.alpha[]`：镜像生产 5 个 alpha 与权重；`signals.risk[]`：Toxicity + PnlLimit（镜像生产）；
   - **不写 `alpha.mode`**（与生产一致，靠 `signals.alpha` 段自动解析）；
   - `panic.enable_fill_price_checker: false`（回放专用，见 §4.4）；
   - `hft.error_rate: 0`（回放专用，去掉随机撤单注入噪声）。

### 4.2 构建与回归

```text
rsync -a --exclude='build_*' src/ ~/wt_sig_src/          # Linux 原生 FS（规避 drvfs 混合 .o）
cmake --build ~/build/wt_sig_rel -j18                    # BUILD_EXIT=0，WtOptionCore 自身 0 告警
cd ~/build/wt_sig_rel/WtOptionCore && ctest -j4
  → 100% tests passed, 0 tests failed out of 25
```

### 4.3 三次回放结果（隔离目录 `~/wt_replay_iso`，不污染 `dist/`）

部署：`cp ~/build/wt_sig_rel/WtOptionCore/libWtOptionCore.so ~/wt_replay_iso/WtBtRunner/hft/`，`LD_LIBRARY_PATH=$ISO`（`libWtDataStorage.so` 在运行目录，**必须设**，否则 `HisDataReplayer::init` 直接段错误）。

| 配置 | alpha 模式 | GOLDEN | HARD 错误 | total 错误 | 备注 |
|---|---|---|---|---|---|
| `configbt_option_replay.yaml` | legacy | **EXACT MATCH** | 0 | 13 | 4 天累计 `total_ticks=3,184,988` |
| `configbt_option_replay_scan_norand.yaml` | legacy | **EXACT MATCH** | 0 | 13 | 同上 |
| `configbt_option_replay_signals.yaml`（新增） | **signals**（日志实证 `Alpha mode: signals`，7 个信号全部 loaded） | 无基线；结构集与 `default.golden` **一致** | 0 | 2073 | 见 §4.4 |

### 4.4 回放自身缺陷（已定位；一个已验证修复）

**(a) 实盘成交价偏离安全网在回放中误触发，导致整段不报价（✅ 已验证修复）**

- 机制：回测撮合 `use_newpx=false` 时**按对手价成交**（`src/WtBtCore/HftMocker.cpp:760-763`），成交价必然不等于我方 `issuePx`；`FillPriceChecker::onFill`（`FillPriceChecker.cpp:7-20`，panic 阈值 0.5%）据此判定偏离并 `setState(Panic, "fill_price_deviation")`，而 `TradingStateArbiter` 拒绝 Panic 降级（`ignore downgrade Panic -> Normal`）。
- 实证（未修）：`FillPriceChecker PANIC: SHFE.cu2607.C.104000 fill=2710 issue=2690 pct=0.0074 >= 0.0050`；随后 `QuoteStatistics` 显示 20260602 `orders=484`，**20260603/04/05 `orders=0`** —— 回放实际只覆盖了第 1 天开盘后的几分钟。
- 修复验证：仅在**新增的 signals 回放配置**里设 `panic.enable_fill_price_checker: false`（日志 `Panic switches: fill_price_checker=off`），4 天全部恢复报价：

  | 交易日 | orders | fills | cancels | fillRatio |
  |---|---|---|---|---|
  | 20260602 | 10239 | 1062 | 9248 | 12.0% |
  | 20260603 | 1016 | 328 | 827 | 38.4% |
  | 20260604 | 873 | 483 | 782 | 20.9% |
  | 20260605 | 864 | 571 | 768 | 25.7% |

  `trades.csv` 463 行（未修时 6 行）。
- **未改存量 golden 配置**：关掉该开关会让 `default` / `scan_norand` 的 golden 结构集漂移（QuoteDuty、session 行为会变），是否重设基线属用户决策（§5-D1）。
- 备选方案（未验证）：`hft.use_newpx: true` 让撮合按我方限价成交，语义更接近实盘，但会改变成交集合，需重新评估。

**(b) `error_rate: 100` 制造大量假噪声（✅）**

默认回放配置 `error_rate: 100`（每 tick 1% 概率随机撤单，`HftMocker.cpp:726-730`）。关掉前 3740 条错误里 3233 条是 `OQM cancel ack stuck` / `PnL checkpoint SWEEP`；`error_rate: 0` 后降到 2073 条。剩余噪声是回测无柜台快照的固有产物（`cancel ack lost` / `restored=... never confirmed by broker snapshot`），不属策略缺陷。

**(c) 信号在回放中的实际贡献仍不可观测（✅）**

信号模式回放全程仅 56 条 `AlphaDiag` 且全 0（原因见 §2.2 F5）。同时可确认的**正面证据**：Toxicity 在回放中真实触发（`Toxicity SHFE.cu2607.C.102000 adverse_fills=3/4` 等），并出现 `TradingState: Panic -> risk_signal` + `Auto-panic triggered by market risk signal`（7 次），说明风控信号链路在回放中是活的。

---

## 5. 遗留项方案（待用户决策）

### 5.1 S0-12 `FrontFutSkewSignal` 量纲（生产在用，**最高优先**）

现状（✅）：`getVegaAdjust` 把「标的 bps」送进 vega 通道并除 `sqrt(mat_adjusted)`（`AlphaSignals.cpp:270-276`），与 `VegaFlow` 明确禁止期限缩放（`:141-142`）的约定冲突；生产 `enable: true / weight 0.25`。

| 选项 | 动作 | 代价 / 风险 | 适用 |
|---|---|---|---|
| **A（推荐）先关后标** | 生产 `enable: false`（或权重降到 0.05），保留代码；先修 §2.2 F5 让回放能出 `AlphaDiag`，再标定 | 立刻失去 25% 的 alpha 贡献；需要一次生产配置变更 | 想快速止血 |
| B 降权重观察 | `weight: 0.25 → 0.05` | 量纲错误仍在，只是幅度小；仍需标定 | 想保留方向性观察 |
| C 重新推导量纲 | 把输出改成「隐含波动率点数」并统一期限缩放约定 | 改代码即改定价；无标定就上线会引入新错误 | 有明确推导依据时 |

**前置条件（对 A/B/C 都成立）**：先修 F5（`AlphaDiag` 改用策略事件时间节流 + session_end 汇总每信号贡献），否则任何「回放标定」都拿不到数据。

### 5.2 本轮新增待决策项

| # | 项 | 方案 | 风险 |
|---|---|---|---|
| N1 | F1 健康状态机（`WarmingUp` 死状态 + 风控信号无健康） | 在 `evalSignalChecked` 增加 `WarmingUp → Ok` 迁移；给 `IRiskSignal` 增加健康更新入口 | 低（纯可观测性；`isOK()` 语义不变） |
| N2 | F2 作用域契约守卫 | 装配后首批判定：Global/PerExpiry 信号用代表合约与 `nullptr` 各求值一次比对，不一致降级 `PerOption` + `LL_ERROR` | 低（只在首批判定，命中即降级） |
| N3 | F5 `AlphaDiag` 节流改事件时间 + session_end 汇总 | 用 `m_time`（`OptionTimeService` 连续时间）替代 `m_marketNowMs`；每 session 末打一次每信号贡献统计 | 中（回放日志量会显著上升，需限流） |
| N4 | 回放配置基线 | 是否把 `panic.enable_fill_price_checker: false` + `error_rate: 0` 推广到 `default` / `scan_norand` 并 `GOLDEN=write` 重设基线 | 中（基线变更须记录理由；现有 golden 将不再可比） |

### 5.3 既有未执行项（承前）

| 项 | 内容 | 阻塞点 | 建议路径 |
|---|---|---|---|
| S0-4 | 组合单残腿处理 | 改下单/风控行为，需回放级证据 | 先有 N3 的回放可观测性，再做最小修复 + 新增 golden |
| S0-5 | 配置静默失效 | 需先定义「失效」判定与告警 | 与 `ConfigDiagnostics`/`ConfigValidator` 一起做，先只加告警 |
| S0-9 | 重试缺口与静止批次 TTL | 改风控时序 | 同 S0-4 |
| C2 | 核心端到端直测 | 需评估能力与门禁 | 先补 `CompositeOptionPricer` 的 FAST/SLOW 调度与 alpha cap 命中单测 |
| A1 | 事件管线 | 同上 | 先做可观测性，再谈重构 |
| B1–B6 / 上帝类拆分 | `HftOptionStrategy.cpp` 34 万字节 | 高风险大改 | 分阶段，每阶段独立验收；**不建议与信号改动同批** |
| 源项目能力移植 | quantbox 未移植能力 | 需先有评估能力 | 按「能力建设顺序」推进，不按价值排序 |

---

## 6. 本轮命令与证据路径

```bash
# 配置
git diff --stat -- src/WtOptionCore/replay        # 5 files, +20；新增 configbt_option_replay_signals.yaml

# 构建与回归（Linux 原生 FS）
rsync -a --exclude='build_*' src/ ~/wt_sig_src/
cmake --build ~/build/wt_sig_rel -j18              # BUILD_EXIT=0
cd ~/build/wt_sig_rel/WtOptionCore && ctest -j4    # 25/25 passed

# 回放（隔离目录，避免污染 dist/ 与 drvfs）
ISO=~/wt_replay_iso/WtBtRunner
cp ~/build/wt_sig_rel/WtOptionCore/libWtOptionCore.so $ISO/hft/
cp src/WtOptionCore/replay/*.yaml $ISO/
cd $ISO && LD_LIBRARY_PATH=$ISO ./WtBtRunner.fresh -c <yaml> -l logcfgbt_option.yaml

# golden 比对
bash src/WtOptionCore/replay/golden_extract.sh $LOG default \
     outputs_bt/opt_mm_cu/trades.csv outputs_bt/aep_metrics.csv | diff -u \
     src/WtOptionCore/replay/golden/default.golden -
```

**注意**：`run_option_replay.sh` 硬编码从 `src/build_all/`（drvfs 构建树）刷新 `libWtOptionCore.so`，且不设 `LD_LIBRARY_PATH`；本轮未使用它，改用等价手工流程。

---

## 7. 第二轮：回放验证（方案 C = 先零代码 A/B，再实现 N3 定量归因）

### 7.1 回放的硬上限（先说清楚能验什么）

| 限制 | 证据 | 影响 |
|---|---|---|
| 报价滞后 11–87 **仿真秒** | `QuoteStatistics avgLatency`（tick→订单确认，`OptionQuoteManager.cpp:643-648`，时钟为策略事件时间） | 报价质量、成交经济性**不可验证** |
| **不确定性是结构性的** | AEP 为硬编码 worker 线程 + 1024 事件批（`OptionAsyncEventProcessor.h:178-211`），`WtBtCore` 无任何回放节流/内联开关 | 同配置重复运行结果差异巨大，A/B 对照被噪声吞没 |
| 行情新鲜度门在回放中恒真 | `OptionAsyncEventProcessor.cpp:37-38` 把 `tick.updateTime` 设为墙钟 | stale-feed 保护不可验证 |
| 撤单确认看门狗在回放中必然超时 | OQM 时钟 = 策略事件时间（`OptionTradingGrid.cpp:167-171`），`cancel_ack_timeout_ms=2000`（仿真 2 秒）在压缩回放里必然先于 ack 到达 | 数千条 `cancel ack stuck` / `instrument frozen` 是**回放伪影**，不是生产缺陷 |
| 成交按对手价 | `HftMocker.cpp:760-763` | 成交价偏离安全网必然误触发（§4.4a） |

**同配置 3 次运行的噪声**（`configbt_option_replay_signals.yaml`）：

| 运行 | 日1 orders | 日1 fills | 期末 funds |
|---|---|---|---|
| 1 | 11904 | 1460 | −32,010 |
| 2 | 17925 | 2782 | −103,072 |
| 3 | 19524 | 3082 | +17,970 |

→ **任何小于这个量级的 A/B 差异都不构成证据。**

### 7.2 零代码 A/B（4 组配置，全部 `panic.enable_fill_price_checker:false` + `error_rate:0`）

新增配置：`configbt_option_replay_signals_nofskew.yaml`（关 FrontFutSkew）、`configbt_option_replay_legacy_clean.yaml`（legacy 对照）、`configbt_option_replay_signals_scan.yaml`（开 MMScanner 覆盖组合单）。

| 组 | 日1 orders | 日2 orders | Toxicity 行 | auto-panic | 期末 funds |
|---|---|---|---|---|---|
| signals | 11904 / 17925 / 19524 | 1159 / 2037 / 2212 | 26 / 5 / 6 | 7 / 6 / 4 | −32k / −103k / +18k |
| signals_nofskew | 13582 / 21055 / 22647 | 1320 / 3436 / 3592 | 13 / 34 / 17 | 7 / 7 / 4 | +36k / −332k / −3k |
| legacy（无风控信号） | 14993 | 1558 | 0 | **0** | +26,990 |
| signals_scan | 16588 | 1710 | 11 | 7 | −19,360 |

结论：

1. **FrontFutSkew 开/关的差异完全落在噪声内** → A/B 无法裁决 S0-12（需要 §7.3 的归因）。
2. **风控信号是唯一稳定的组间差异**：legacy（不配 `signals.risk`）**0 次 auto-panic**，signals 组稳定 4–7 次 `Panic -> risk_signal`。其中 `PnlLimit BREACH pnl=- limit= → PANIC` 与日志 `PnL split (pre-mark): book(pnlToday)=-6430 full(OTG+grid)=-3610530 diff=3604100` 说明**回测 PnL 口径与实盘不可比** → **回放不能用于标定 PnlLimit**；Toxicity 的 `adverse_fills` 计数是真实信号活动，其逻辑可在回放中验证。
3. **S0-4（组合单残腿）**：scan 组覆盖了组合单路径（1781 次 `CTG::onScannerHit`、3 个组合、3 次 `SpreadComboOrder timeout`、6 条腿 FILLED、`leg1 fill → sending hedge` 正常），但**全程没有出现残腿事件**（`residual|orphan|unhedged` 零命中）→ 样本太小，**回放无法验证 S0-4**，需要定向单测或更密的扫描器配置。
4. **S0-9（重试缺口/静止批次 TTL）**：回放里的 cancel-ack 风暴已被证明是仿真时钟伪影（§7.1），**不可用于验证**；但代码层面的事实仍然成立——`contract-wide cancel returned — orders remain blocking; no presumed-dead marking and no cancel-count fallback`。
5. **S0-5（配置静默失效）已坐实**：回放配置 8 个键被判 unknown 并忽略（`pricer.quoting.{numLevels,baseSpread,baseQty}`、`orderManager.{option,future}.{maxQuoteSize,maxPendingQuotes,maxPosPerStrike}`），实际生效的是加载器默认值（日志 `Effective OQM cfg — option: style=paired quote_api=true max_side=1 max_pos=50 | future: ... max_side=1 max_pos=10`）。`parseOqmConfig`（`OqmConfigLoader.cpp:26-70`）只认 `max_side_orders/max_position/...`；`pricer.quoting.*` 全仓 0 消费者。**生产配置同样携带 `pricer.quoting` 三个死键**。

### 7.3 N3 实现（每信号贡献统计，按事件时间刷新）

问题：`AlphaDiag` 按墙钟 60s 节流，压缩回放里每合约只出 1 条全 0 样本。

改动（最小、可回退）：

- `CompositeOptionPricer.h`：`struct AlphaSigStat {evals, nonzero, sumAbsV/maxAbsV, sumAbsD/maxAbsD, sumAbsPx/maxAbsPx}` + `alphaSignalStats()` + `setAlphaStatsIntervalSec()`（默认 300s）。
- `CompositeOptionPricer.cpp`：在 signals 分支的槽位循环里**每次求值都**累加（原来只有 `diagDue` 时才算价格贡献）；按 `getTime()`（事件时钟）间隔 flush 成一行 `AlphaStats t=... | 信号(n,nz,|v|avg,|v|max,|d|avg,|d|max,|px|avg,|px|max)`。
- `tests/test_alpha_architecture.cpp`：新增 `test_alpha_signal_stats`（累加、事件时钟 flush、回拨 flush、禁用 flush）。

验证：原生 FS 全量重编 `BUILD_EXIT=0`；ctest **25/25**（含新用例）。

### 7.4 归因结果（signals 回放，224 个 300s 窗口，41,105 次评估/信号）

| 信号 | 非零率 | \|v\|avg（vol 点） | \|v\|max | \|d\|avg（标的点） | \|d\|max | \|px\|avg（价格点） | \|px\|max | 活跃窗口 |
|---|---|---|---|---|---|---|---|---|
| **FrontFutSkew** | 82.7% | **1.734** | **3.000** | 0 | 0 | **18.35** | **106.2** | 99.6% |
| DeltaFlow | 60.8% | 0 | 0 | 2.31 | 52.0 | 0.23 | 10.3 | 71.4% |
| RollEma | 82.7% | 0 | 0 | 2.21 | 10.0 | 0.055 | 0.50 | 99.6% |
| VegaFlow | 60.8% | 0.00051 | 0.0134 | 0 | 0 | 0.0078 | 0.68 | 71.4% |
| AtmSig | **0%** | 0 | 0 | 0 | 0 | 0 | 0 | **0%** |

**读数**：

- **FrontFutSkew 独占 98.3% 的 alpha 价格位移**（18.35 / 18.65），均值 18 点、峰值 106 点；vega 通道输出 1.73 vol 点，是 VegaFlow（0.0005）的 **约 3400 倍**。
- 它在 99.6% 的窗口活跃、82.7% 的评估非零，且 `|v|avg` 与 `|v|max` 在多数窗口相等 → **长期顶在 `max_skew_bps=2.0 / sqrt(mat_adjusted)` 的钳位上**，实际等价于一个恒定方向性偏置，而不是信号。
- **AtmSig 全程 0**（生产无 `predictor` 段）→ 0.15 权重是死权重。
- DeltaFlow `|d|max=52.0`（= `F × max_pressure_bps(5) × 1e-4` 的钳位）、RollEma `|d|max=10.0`（`max_underlying_move` 钳位）→ 两者也会饱和，但价格量级（0.23 / 0.055 点）可接受。
- **生产没有 alpha 兜底 cap**：`dist/WtRunnerOption/config.yaml` 无 `alpha.mode/cap_*` 段，回放日志 `Alpha mode: signals (caps price vega=0 delta=0 total=0)` → cap=0 即禁用。**上述 18–106 点位移在生产是直接进报价中心的、无上界。**

### 7.5 遗留项最终建议（基于回放证据）

| 项 | 建议 | 证据强度 |
|---|---|---|
| **S0-12 FrontFutSkew 量纲** | **立即在生产 `enable: false`（原选项 A）**，不要再走「先标定再决定」——标定已经做完，结论是它 98.3% 支配 alpha 且长期饱和 | ✅ 归因实测（§7.4） |
| **新增 P0：alpha 无兜底 cap** | 给生产加 `alpha.cap_*`（vega/delta/total 价格上限），否则任何单信号都能无界移动报价中心 | ✅ 配置+日志实证 |
| AtmSig 死权重 | 要么补 `predictor.underlying_direction`，要么 `enable: false`（0.15 权重目前不产生任何 alpha） | ✅ 归因 0% |
| RollEma / DeltaFlow 饱和 | 列为 P3 观察：钳位值本身偏大（10 标的点 / 5bps），但当前价格贡献可接受 | ✅ 归因 |
| **S0-5 配置静默失效** | 清理回放与生产配置中的死键（`pricer.quoting.{numLevels,baseSpread,baseQty}`、`orderManager.*.{maxQuoteSize,maxPendingQuotes,maxPosPerStrike}`），或补消费者；**先做清理**（0 消费者已实证） | ✅ 代码+日志 |
| **S0-9 重试缺口/静止批次 TTL** | 回放不可验证（仿真时钟伪影）。建议用定向单测覆盖 `cancel ack lost → instrument frozen` 与 `presumed_dead_ttl_sec` 路径 | ✅ 伪影已定位 |
| **S0-4 组合单残腿** | 回放可覆盖路径但无残腿样本。建议补定向单测（leg1 成交 + leg2 拒单/超时），或提高扫描器活跃度后再回放 | ✅ 样本不足 |
| 风控信号 | **Toxicity** 逻辑可在回放中验证（真实触发）；**PnlLimit 不可用回放标定**（回测 PnL 口径差 360 万） | ✅ |
| **新增结构性项：AEP 回测内联模式** | 给 AEP 加一个 backtest-only 的 inline/同步排空模式（配置开关），使订单在 tick 处理线程上即时落地 → 回放确定性、A/B 可用、golden 甚至可钉住成交集。**这是让回放真正能验证报价类遗留项的关键前置** | ✅ 根因已定位（§7.1） |

### 7.6 本轮代码/配置变更清单

- 代码：`CompositeOptionPricer.h/.cpp`（N3 统计）、`tests/test_alpha_architecture.cpp`（新用例）——已构建验证，ctest 25/25。
- 配置（仅 `src/WtOptionCore/replay/`）：新增 `configbt_option_replay_signals.yaml`、`_signals_nofskew.yaml`、`_legacy_clean.yaml`、`_signals_scan.yaml`；5 个存量 YAML 补 `underlyingCode/hedgeCode`。
- **未触碰**生产配置、`src/WtFutuCore`、`src/CMakeLists.txt`。

---

## 8. 本轮执行记录 + signal↔pricer 耦合优化方案（2026-12-12 第三轮）

> §7.6 记录的是第二轮结束时的状态（当时确实未触碰生产配置）。本节是用户「按照建议执行」后的**实际落地记录**，并给出 §2.2 耦合问题 F1–F4 的优化方案（**只出方案，未实现**）。
> 证据标记沿用前文：✅ 本人读码/实测；⚠️ 读码推断、未运行时验证；❌ 未验证。

### 8.1 已执行的变更

#### 8.1.1 生产配置 `dist/WtRunnerOption/config.yaml`

| 项 | 变更 | 依据 |
|---|---|---|
| `signals.alpha[FrontFutSkew].enable` | `true → false` | §7.4 归因：独占 98.3% alpha 价格位移、长期顶钳位 |
| `signals.alpha[AtmSig].enable` | `true → false` | 无 `predictor` 段 → 非零率 0%（死权重） |
| 新增 `pricer.alpha` | `mode: signals` + `caps{vega_max_price:3.0, delta_max_price:3.0, total_max_price:5.0}` | §7.5「新增 P0：alpha 无兜底 cap」 |
| `pricer.quoting` | 删 3 个死键；显式写 `sticky_base: 0.5` / `improve_retreat_ratio: 3.0` | 见 §8.1.4 |

**落点陷阱（本轮踩到并修正）**：`alpha` 必须写在 `pricer:` 子树下——`parseCompositePricerConfig` 的入参 `pCfg` 就是 `pricer` 节点（✅ `PricerConfigLoader.cpp:166` `alphaCfg = pCfg->has("alpha")`），写在 `params` 根级是死配置，loader 根本不读。

实测校验（PyYAML 读生产配置）：

```
pricer.alpha   = {'mode': 'signals', 'caps': {'vega_max_price': 3.0, 'delta_max_price': 3.0, 'total_max_price': 5.0}}
pricer.quoting = {'sticky_base': 0.5, 'improve_retreat_ratio': 3.0}
root sticky    = 0.5 3.0
alpha signals  = [('VegaFlow', True), ('FrontFutSkew', False), ('DeltaFlow', True), ('AtmSig', False), ('RollEma', True)]
risk signals   = [('Toxicity', True), ('PnlLimit', True)]
predictor      = None
orderManager   = present
```

#### 8.1.2 回放配置（`src/WtOptionCore/replay/`，共 9 个）

- 5 个存量（`configbt_option_replay{,_attr,_scan,_scan_norand,_ui}.yaml`）：删 `pricer.quoting` 3 个死键 + 显式 sticky；`orderManager` 死键删除（**保留段头**，见 §8.1.5）。
- 4 个新增：`configbt_option_replay_signals.yaml`（生产镜像）、`_signals_scan.yaml`、`_signals_fskew_on.yaml`（FS 故意打开，用于验证 cap 兜底）、`_legacy_clean.yaml`。

#### 8.1.3 验证结果（实测）

- 回放日志：`Alpha mode: signals (caps price vega=3 delta=3 total=5)` ✅
- 结构诊断（修复后）：`ConfigDiagnostics summary (schema walk): errors=0 warnings=0 unknown=0 deprecated=0` ✅
- 归因复验（生产镜像版）：FrontFutSkew / AtmSig 从 AlphaStats 中消失；仅剩 DeltaFlow `|px|avg 0.354 / max 10.59`、RollEma `0.075`、VegaFlow `0.0126` ✅
- golden：`default` **EXACT MATCH** ✅ —— ⚠️ **但必须限定证据强度**：`golden_extract.sh` 头部写明 golden 只覆盖 **structural 层**（Session stop/resume、Close flatten armed、session tick 计数、MarketReadiness session-open 汇总、AEP `dropsDelta`、QuoteDuty 形状），fills/orders 属 molecular 层、已被显式排除（"the original full-equality tier was dropped on exactly this evidence"）。**因此 golden 匹配不能证明报价行为未变**：本轮两次 `default` 运行的日 1 `orders` 为 31045 vs 31207、`switches` 217 vs 102。

#### 8.1.4 本轮新发现 P1：`pricer.quoting` 存在但缺键 → sticky 静默 0.0

根因链（全部 ✅ 读码）：

1. `PricerConfigLoader.cpp:221-224`：`pCfg->has("quoting")` 为真时，`sticky_base` / `improve_retreat_ratio` 直接取自 `quoting` 子节点，**没有 `has()` 保护**；
2. `WTSVariant.hpp:321-328`：`getDouble(缺失键)` 返回 `0.0`；
3. 于是 `copCfg.sticky_base = 0.0`、`improve_retreat_ratio = 0.0`（而不是无 `quoting` 块时的 0.5 / 3.0 兜底）；
4. `HftOptionStrategy.cpp:1618-1619` 的 T2.5 `overrideBaseline` 让 pricer 子树覆盖根级基线 → 策略层 `_sticky_base` 同步变成 0.0。

影响：✅ `CompositeOptionPricer.cpp:858` 粘性带 = `sticky_base × tick × m_stickyScale` = 0 → `__apply_sticky_params`（`:854-871`）的粘价条件 `new_px < our_q.px() + upper×0 && new_px > our_q.px() - lower×0` 恒假 → **完全不粘价**；`:1082-1083` 半价差下限从 `(0.5+0.5)=1.0 tick` 降到 `0.5 tick`。生产与 5 个存量回放配置此前都跑在这个状态。

处置：已在生产与 9 个回放配置中显式写 `sticky_base: 0.5` / `improve_retreat_ratio: 3.0`（与根级 `0.5/3.0`、`config/option_strategy_full.json:30-31` 的意图一致）。

⚠️ **这是改变报价行为的修复，且回放无法验证其经济性**（§8.1.3 的 golden 限定 + §7.1 的滞后与不确定性）。若要保持线上现状：删掉 `pricer.quoting` 下这两个键即回到 0/0；或整块删除 `quoting:` 回到 0.5/3.0 兜底。**这一项需要业务侧拍板，不应由审计单方面决定上线。**

#### 8.1.5 本轮引入并已修复的回归：删除整段 `orderManager`

清理死键时我把 5 个回放配置的 `orderManager:` **整段**删除，实测发现两处后果（✅ 日志实证）：

```
[error] CONFIG-STRUCTURE: required section 'orderManager' MISSING ...
[info ] Effective OQM cfg — option: style=paired quote_api=true max_side=1 max_pos=50 | future: style=paired quote_api=true max_side=1 max_pos=50
```

- `ConfigValidator.h:144` 把 `orderManager` 列为必需段 → 段缺失即 **ERROR**；
- 更实质的是 `HftOptionStrategy.cpp:280-290`：`omCfg` 为空时**根本不调用 `parseOqmConfig`**，期货侧退回 `OptionQuoteManager::Config` 结构体默认（✅ `OptionQuoteManager.h:35-95`：paired / `enable_quote_api=true` / `max_position=50` / `check_potential_position=false`），而删除前是 `parseOqmConfig` 的审计安全默认（✅ `OqmConfigLoader.cpp:11-20` T3.3：期货 buy_sell / `quote_api=false` / `max_position=10`）。**即「删除后生效值不变」的说法是错的**——这是我本轮的一个判断错误，已更正。

修复：9 个配置全部恢复 `orderManager: {}` 空段（保留段头、只删死键）。复验（`default` 重跑）：

```
Effective OQM cfg — option: style=paired quote_api=true max_side=1 max_pos=50 | future: style=buy_sell quote_api=false max_side=1 max_pos=10
ConfigDiagnostics summary (schema walk): errors=0 warnings=0 unknown=0 deprecated=0
golden: EXACT MATCH
```

> 生产配置未受影响（其 `orderManager` 用的是正确键名，段完整）。

### 8.2 signal↔pricer 耦合优化方案（**只出方案，未实现**）

#### 8.2.1 现状复核（本轮回读，✅）

| 层 | 现状 | 判定 |
|---|---|---|
| L1 数据耦合 | 信号通过 `SignalContext`（`ISignal.h:18`）+ `const OptionData*` 读数据 | 继承源项目，不改 |
| L2 生命周期耦合 | `onBatchStart / onTradeTick / onFill / onBatchEnd` 由策略与 pricer 驱动 | 继承源项目，不改 |
| L3 作用域声明契约 | `outputScope()`（`ISignal.h:137`）+ pricer 缓存（`CompositeOptionPricer.cpp:1880-1921`） | **方案新增，有问题（F2）** |
| L4 健康所有权倒置 | 健康字段在信号（`ISignal.h:123`），迁移逻辑在 pricer（`:1831-1875`）；风控信号不参与 | **方案新增，有问题（F1/F4）** |

本轮新确认的两条事实（改变了对 F1 影响面的判断）：

- `isOK()` / `health()` 的消费方只有两处：UI 快照（`HftOptionStrategy.cpp:6390-6399`）与 AlphaDiag（`CompositeOptionPricer.cpp:2067`）。**健康门目前是纯可观测，不参与报价决策**；真正的「摘除」靠 `evalSignalChecked` 的返回值（`:1843-1850`）。→ F1 的影响面是 UI/诊断，不是定价。
- `evalSignalChecked` 是半开探测：只要下一次求值有限就立刻自愈（`ISignal.h:81-85` + `:1854-1872`），所以 `Fault` 只在「连续非有限」期间存在，AlphaDiag 的 `excluded(...:fault)` 也只是上一次求值的快照。

#### 8.2.2 N1 — 健康状态机（F1）：`WarmingUp` 死状态 + 风控信号无健康

**问题**（✅）：`noteSignalValid()` 只在 `Fault` 时改 `Ok`（`ISignal.h:84`），`evalSignalChecked` 的 `Ok` 迁移也只覆盖 `Stale` / `wasFault`（`:1866-1871`）→ **一个从未 stale、从未 fault 的健康信号永远停在 `WarmingUp`**；风控信号从不经过 `evalSignalChecked`（`checkRiskSignals` `:2411-2425` 只调 `onBatchEnd / getAction / getWidenFactor`）→ UI 恒 `warmup` 且 `isOK()=true`，与「正常」不可区分。

**方案（两档，建议先 A）**：

- **A（最小、纯可观测）**：在 `evalSignalChecked` 的有限分支显式补 `WarmingUp → Ok`；给 `IRiskSignal` 增加 `noteRiskEvaluated(nowSec, bool finite)`，在 `checkRiskSignals` / `getRiskWidenFactorByCode` 中调用。**不改 `isOK()` 语义**（仍只有 `Fault` 为 false）→ 不改变任何现有行为。
- **B（结构，消除 L4 倒置）**：把健康记账搬进 `ISignal`，用 NVI 模板方法 `evaluate(od, ctx, v, d)` 封装「探测 → 有限性 → fault/stale → 返回」，pricer 不再直接写健康状态。

**风险**：A 极低（只改显示）；B 中（要改 7 个内置信号 + 现有测试）。

#### 8.2.3 N2 — 作用域契约守卫（F2）：把「声明」变成「可强制」

**问题**（✅）：`CompositeOptionPricer.cpp:1893` 对 `Global` 槽位直接 `evalSignalChecked(*slot.sig, nullptr, ...)`。内置 4 个 Global 信号确实不碰 `od`（`AlphaSignals.cpp:133 / 181 / 204 / 241` 各 getter 首行 `(void)od;`），当前安全，但**没有任何编译期或运行期拦截**。`PerExpiry` 同样脆弱：代表合约取「遍历遇到的第一个」（`:1902-1907` `repByExp.emplace`），违约信号的结果会随遍历顺序漂移。

**方案（推荐 A + B 组合）**：

- **A 运行期差分金丝雀（建议先做）**：在 `setAlphaSignals()` / 首次 `refreshAlphaSignalCache()` 时，对每个声明 `Global` 的信号用**两个不同的真实合约**各求值一次（**绝不传 nullptr**，避免探测本身崩溃），要求输出逐位相等；`PerExpiry` 则取**同一 expiry 的两个不同合约**要求相等。违约 → 降级为 `PerOption`（正确性保住、只损失性能）+ 一次性 `LL_ERROR`。可选：按事件时钟每 N 秒复检。
  - 可行性依据（本轮核对）：7 个内置信号的 getter 均为 `const` 且对同一 `ctx` **幂等**（`VegaFlow` / `DeltaFlow` 只写 `mutable` 诊断缓存，`AlphaSignals.h:79`、`:120`），因此「两次求值必须相等」这条契约对现有实现成立。
- **B 编译期接口拆分（彻底方案）**：新增 `IGlobalAlphaSignal { getVegaAdjust(const SignalContext&) }` / `IPerExpiryAlphaSignal { ...(const ExpiryData*) }`，删除 `outputScope()` 虚函数，作用域由 `dynamic_cast` 决定 → 违约在编译期就不可能。代价：改 7 个内置信号 + `SignalFactory` + `tests/test_alpha_architecture.cpp:610-637`（现有 scope 断言）。

**风险**：A 低（只在装载/复检时多几次求值）；B 中高（接口破坏性变更）。

#### 8.2.4 N3' — Fault 计数粒度（F3）

**问题**（✅）：`Global` 每批只求值一次（`initValuesCompute:689` → `refreshAlphaSignalCache`），`PerOption` 每合约求值一次（`updateDistortValues:766` → `alpha_adjustment`）。同一个 `kMaxConsecutiveFaults = 3`（`ISignal.h:62`）在两种粒度下含义差几个数量级：`PerOption` 可能在**同一批内**连中 3 个合约就 `Fault`，`Global` 需要 3 个批次；且 `noteSignalValid` 会被任意一次有限求值清零（`ISignal.h:81-85`），使计数结果依赖求值顺序。

**方案**：故障计数改为**按批去重**——同一批内同一信号最多记 1 次 fault（`m_faultNotedThisBatch` 标志，在 `refreshAlphaSignalCache` / `onBatchStart` 开头清零）；或改为时间窗（连续 fault 持续 ≥ X 秒才摘除）。建议前者，改动集中在 `evalSignalChecked` + `rebuildAlphaSlots`。

**风险**：低-中（会改变「何时摘除」的时机，需要单测钉住）。

#### 8.2.5 N4 — 风控信号输出校验（F4）：当前是「失败开放」

**问题**（✅ 本轮把失败模式查实）：`checkRiskSignals`（`:2411-2425`）与 `getRiskWidenFactorByCode`（`:2427-2434`）直接 `std::max(f, sig->getWidenFactor*())`，**无有限性检查、无上限**；下游 `computeOurMarkets:1071-1072` `our_cost *= widen` → `:1082-1083` `halfSpread = max(our_cost, ...)`。

- `NaN`：`std::max(a, NaN)` 走 `(a<b)?b:a` → 返回 `a` → **NaN 被静默吞掉，加宽保护直接消失（fail-open）**；
- `+inf`：`std::max` 正常返回 `inf` → `our_cost = inf` → 被 `QuoteInputGuard`（✅ `:1114-1118`）拦下 → **清报价 + `setActive(false)`，该合约直接停止报价**（fail-closed，但对风控语义是「信号把合约打停」，告警被 30s 节流、不记 fault、UI 仍显示 ok）；
- 两者都**不计入 fault**，健康恒 `warmup`。

**方案**：新增 `evalRiskChecked(IRiskSignal&, code)`：

1. `std::isfinite(f) && f >= 1.0` 校验，非有限 → 记 fault + 按**保守方向**处置（建议视为 `Widen` 并使用配置上限，而不是 `None`）；
2. 统一夹到 `[1.0, risk_widen_max]`（新增配置键，默认 5.0），防止任何单信号把价差推到无界；
3. 与 N1-A 的健康入口共用，风控信号的健康状态才真正有意义。

**风险**：中——这是**风控语义变更**，需与 `Toxicity` / `PnlLimit` 的现有单测（`tests/test_risk_signals.cpp`）一起评审；`PnlLimit` 在回放中不可标定（§7.2：回测 PnL 口径差 360 万）。

#### 8.2.6 为什么不改 L1 / L2

- L1（数据耦合）与 L2（生命周期耦合）都继承自源项目 quantbox 的 `ISignal` / `SignalManager` 语义；改动等于与源项目行为分叉，而当前**没有任何证据**表明它们造成缺陷（§7.4 归因显示问题出在信号量纲与缺 cap，不在数据通道）。
- L2 唯一值得记的观察（不构成耦合缺陷）：`onBatchEnd` 只在 `initValuesCompute`（`:692`）被调到，若将来出现不经过该入口的求值路径，风控窗口不会推进——属于**调用点覆盖**问题，应在新增入口时补调用，而不是改耦合形态。

#### 8.2.7 F5（已解决）与可选结构性项

- F5（AlphaDiag 墙钟节流导致回放不可标定）：已由 N3 统计解决（§7.3），本轮归因即其产物。
- **AEP 回测内联模式**（§7.5）：与耦合无关，但它是「能否用回放验证 N1–N4」的前置——没有确定性回放，任何改动的效果都落在噪声里（本轮 `default` 同配置两次运行日 1 `orders` 31045 vs 31207 即为证）。

### 8.3 本轮未做 / 未验证（明确声明）

| 项 | 状态 |
|---|---|
| N1–N4 方案 | **仅方案，未实现**（用户要求「给出优化方案」） |
| S0-4 组合单残腿 / S0-9 重试缺口 | 未实现定向单测；回放样本不足 / 仿真时钟伪影（§7.2） |
| AEP inline 模式 | 未实现（结构性改动，未获授权） |
| sticky 0→0.5 的经济性 | **未验证**（回放不确定性 + golden 只覆盖结构层） |
| 生产配置 | 已改但**未提交 git**；上线前需按 §8.1.4 决定是否保留 sticky 显式化 |
| 全部改动 | 工作区未提交（`git status` 可见），未触碰 `src/WtFutuCore/*` 与 `src/CMakeLists.txt` 的他人改动 |

---

## 9. 第四轮：按用户决定实施 N1–N4 + S0-4/S0-9 单测 + AEP 内联模式（2026-12-12）

> 用户决定：①生产 sticky 保留显式 0.5/3.0；②N1–N4 **四项全实现**；③S0-4 / S0-9 定向单测与 AEP 回测内联模式**都做**。
> 本节是实施记录。§8.2 的方案在此落地，§8.3 的「未做」项相应更新。

### 9.1 变更清单

| 类别 | 文件 | 内容 |
|---|---|---|
| N1 | `Signals/ISignal.h` | 新增 `virtual bool isWarmedUp() const { return true; }` |
| N1 | `Signals/AlphaSignals.h` | 5 个 EMA 信号实现 `isWarmedUp()`（样本数 + 覆盖时长，**不含** staleness） |
| N1/N3' | `CompositeOptionPricer.{h,cpp}` | `evalSignalChecked` 补 `WarmingUp → Ok`（仅当 `isWarmedUp()`）；`noteSignalFaultOnce()` 按批去重 |
| N2-A | `CompositeOptionPricer.{h,cpp}` | `runScopeCanary()` 差分金丝雀 + `setScopeCanaryEnabled()` |
| N4 | `CompositeOptionPricer.{h,cpp}` | `sanitizeRiskWiden()`；`checkRiskSignals` / `getRiskWidenFactorByCode` 接入；`risk_widen_max`（默认 5.0） |
| N4 | `PricerConfigLoader.cpp`、`ComponentSchemas.h` | 读取并登记 `pricer.risk_widen_max` |
| AEP | `OptionAsyncEventProcessor.{h,cpp}` | `setInlineMode()` / `drainInline()`；内联时 `start()` 不起线程 |
| AEP | `HftOptionStrategy.cpp`、`ConfigValidator.h` | 根级 `aepInline` 开关（仅回放） |
| 测试 | `tests/test_alpha_architecture.cpp` | 新增 4 个用例（N1 / N3' / N2-A / N4） |
| 测试 | `tests/test_ctg_retry_closure.cpp`（新） | S0-9 两个 characterization 用例 |
| 测试 | `tests/test_combo_residual.cpp`（新） | S0-4 两个 characterization 用例 |
| 测试 | `WtOptionCore/CMakeLists.txt` | 注册两个新 target |
| 配置 | `replay/configbt_option_replay_inline.yaml`（新） | 单日窗口 + `error_rate: 0` + `aepInline: true` |
| 配置 | `replay/configbt_option_replay_async_det.yaml`（新） | 同上但**不开**内联，用于对照 |

验证：原生 FS 全量重编 `BUILD_EXIT=0`；ctest **27/27**（原 25 + 新增 2）。

### 9.2 N1–N4 实施要点与实测

**N1（健康状态机）**：`noteSignalValid()` 只在 `Fault` 时改 `Ok`，导致健康信号永远停在 `WarmingUp`。现在 `evalSignalChecked` 在有限分支里、当信号自报 `isWarmedUp()` 时补 `WarmingUp → Ok`；风控信号经 `sanitizeRiskWiden()` 获得同样的健康迁移（风控信号无 warmup，`isWarmedUp()` 默认 true）。`isOK()` 语义未变（仍只有 `Fault` 为 false）→ 不改变任何报价行为。

- 新用例 `test_signal_warmup_promotion`：无 warmup 的信号首次求值即 `Ok`；`min_samples=5` 的 VegaFlow 在只有 0 / 5 个样本时分别停在 `WarmingUp` / 升到 `Ok` —— **warmup 信息没有被抹掉**。

**N2-A（作用域差分金丝雀）**：`runScopeCanary()` 在 `setAlphaSignals()` 之后的首次 `refreshAlphaSignalCache()` 运行（早于任何 `nullptr` 探测），对每个非 `PerOption` 信号用**真实合约**探测：`Global` 取全局池、`PerExpiry` 取同一 expiry 池，首合约与池内其余合约（上限 8 个）逐一比对，输出不同即降级为 `PerOption` 并打一次 `LL_ERROR`。探测用裸 getter，不碰健康与统计。

- ⚠ **实施中发现并修复的自身缺陷**：金丝雀最初读 `slot.active`，而该字段只在 `refreshAlphaSignalCache` 的后续循环里赋值，导致**所有槽位被跳过、金丝雀形同虚设**（当时既有批量缓存用例仍然通过，掩盖了这一点）。改为直接读 `isEnabled()`。
- ⚠ **只比两个合约不够**：首版只比 `all[0]` vs `all[1]`，当相邻两个合约输出相同时会漏检（定向用例正是这样暴露的）。已改为对池内多个合约逐一比对。
- 新用例 `test_scope_canary_demotes_violator`：声明 `Global` 却读 `od` 的信号被降级（判据是**它从未被传入 nullptr**），合规 `Global` 信号仍是每批一次 nullptr 求值。

**N3'（Fault 计数按批去重）**：`noteSignalFaultOnce()` + `m_alphaFaultNoted` / `m_riskFaultNoted`，在 `refreshAlphaSignalCache` / `checkRiskSignals` 开头清空。

- 新用例 `test_fault_dedup_per_batch`：一个每批求值 2 次（两个 expiry）的 `PerExpiry` NaN 信号，**一批只记 1 次 fault**，第 3 批才 `Fault`（去重前第 2 批就会熔断）。

**N4（风控信号输出校验）**：`sanitizeRiskWiden()` —— 非有限 → 记 fault + **按保守方向加宽到上限**（不再 fail-open）；`< 1.0` → 夹到 1.0；`> risk_widen_max` → 夹到上限。此前 `NaN` 被 `std::max` 静默吞掉（保护消失）、`+inf` 会一路传到 `QuoteInputGuard`（清报价 + 停合约）。

- 新用例 `test_risk_widen_sanitization`：NaN / +inf / 100.0 → 5.0；0.5 → 1.0；2.0 原样通过且健康转 `Ok`；`risk_widen_max=3.0` 时 9.0 → 3.0。

### 9.3 N2-B（编译期接口拆分）**未实施**——理由

用户要求的是「四项全实现」，N2-B 属于 N2 的彻底方案而非另一项问题。未实施的理由：

1. 它是**接口破坏性变更**：删除 `outputScope()` 会同时影响 7 个内置信号、`SignalFactory`、pricer 分发与 `tests/test_alpha_architecture.cpp:610-637` 的既有断言，第三方信号也会失去编译期兼容；
2. 运行时金丝雀（N2-A）已经覆盖了 F2 的**实际风险**（声明与实现不符 → 空指针 / 静默错值），且已用定向用例钉住；
3. 收益是「把运行期检查前移到编译期」，属于可选加固，不改变当前行为。

如需推进，建议单独立项并配合 `ISignal` 版本号/迁移说明。

### 9.4 S0-4 / S0-9 定向单测（characterization）

两个新测试文件断言的是**当前（有缺陷的）行为**，因此是绿的；作用是把缺陷钉住 + 把根因写进断言，修复时翻转断言即为验收标准。

**S0-9（`test_ctg_retry_closure.cpp`）**

- 根因链（读码确认）：`drainPendingQuotes` 在 `m_pendingQuotes` 为空时早退（`ControllableTradingGrid.cpp:705`），早退之后的「A3 拒单重试闭包」与 `OQM::updateOrders` 内的 TTL / `scanCancelTimeouts` 全部不执行；而「静止」来自 OTD 镜像（`InstrumentTradingDataBase.h:89-94`：txns>0 就把 desired 镜像成 current）——镜像语义是「我请求过的」，不是「交易所侧真有挂单」。
- 用例①：撤单成功 + 新单发送失败（id==0）后，下一批**不补单**；同时断言 `utd->getCurrentMarket()`（镜像）非空而 `qm->getCurrentMarket()`（tracker）为空 —— 根因被写进断言。
- 用例②：静止批次**不执行 TTL**；附**对照组**（同一时刻直接驱动 `utd->updateOrders(false)`，TTL 撤单照常发出），证明缺的是「驱动」而不是 TTL 坏了。

**S0-4（`test_combo_residual.cpp`）**

- 用例①（Spread）：leg1 部分成交 2/5 + leg2 对冲发送失败 → `markFailed` 只调 `cancelAll()`，而 `cancelAll` 只撤未成交挂单 → **已成交的 2 手没有任何反向平仓单**（`SynComboOrder` 有私有 `unwindResidual()`，`Spread`/`Simul` 没有）。
- 用例②（Simul）：某腿发送失败 → 返回 `PartialSend`，但**仍继续发后续腿**、**不自撤**；而调用方（`HftOptionStrategy.cpp:4270/4304`）只判 `== Success`，于是已发出的腿留在交易所且无对象跟踪。
- 探查结论：组合单只依赖 `ComboExecContext`（3 个 lambda），不需要 OptionGrid / OrderGateway，因此测试自包含。

### 9.5 AEP 回测内联模式与确定性验证

实现：`aepInline: true`（params 根级，仅回放）→ `start()` 不起 worker 线程；每次 `enqueue_*` 后在**生产者线程**同步排空（`drainInline()`，批组成与派发顺序与 `worker_loop` 一致；回调内再入队的事件由外层循环接住，不递归）。

实测（单日窗口 20260602，`error_rate: 0`）：

| 模式 | 两次运行 trades.csv | avgLatency |
|---|---|---|
| 异步（`configbt_option_replay_async_det.yaml`） | **不同** | 696–1147 ms |
| 内联（`configbt_option_replay_inline.yaml`） | **逐字节一致**（连续 3 次 md5 均为 `5005ddb3…`） | 0 us |

结论：内联模式把「成交集」变成可复现的，A/B 与回归终于有了可比的基线。

⚠ **残留不确定性（未解决，如实记录）**：内联模式下 `QuoteStatistics` 的会话计数仍有小幅漂移（orders 32126 / 32150 / 32221，fills 5653 / 5661 / 5685），而 trades.csv 三次完全一致。说明还有**其它**非确定性来源未定位（候选：tick 的 `updateTime` 取 `system_clock::now()` 用于新鲜度判定、墙钟节流的诊断/告警、以及 mocker 侧残余随机）。**因此内联模式目前只能保证成交日志可复现，不能保证所有计数可复现。**

⚠ 另外：`error_rate` 必须为 0。默认回放配置 `error_rate: 100` 会随机注入拒单（一次运行出现 804 条 rejects），即使开了内联模式两次 trades.csv 仍不同。

### 9.6 本轮未做 / 未验证

| 项 | 状态 |
|---|---|
| N2-B 编译期接口拆分 | 未实施（理由见 §9.3） |
| S0-4 / S0-9 的**修复** | 已在第四轮完成，见 §10（§9.4 的 characterization 断言已翻转） |
| 内联模式的残留非确定性 | 未定位（§9.5） |
| 生产配置 | 本轮未改（sticky 按用户决定保留显式 0.5/3.0） |
| 全部改动 | 第四轮已按 hunk 分离提交，见 §10.6 |

---

## §10 第四轮：S0-4 / S0-9 修复与提交（2026-12-12 夜）

§9.4 的两个 characterization 单测在本轮**翻转断言**并随修复一起转正为回归测试。

### 10.1 变更清单

| 类别 | 文件 | 内容 |
|---|---|---|
| S0-9 | `OptionQuoteManager.{h,cpp}` | 新增 `expireTtl(now)`（TTL 独立维护通道）、`sendTracked()` / `noteSendFailure()` / `isSendFailPending()` / `getSendFailDelayRemaining()`（发送失败闩）；`updateOrders` 的 TTL 块改为调用 `expireTtl`，并补 400ms 发送失败退避；`resetCounters` / `resetGuards` 清闩 |
| S0-9 | `ControllableTradingGrid.cpp` | `drainPendingQuotes` **去掉空队列早退**；每批跑维护通道：`scanCancelTimeouts` + `expireTtl`（纯撤单维护）+ 重试驱动（拒单重试 **或** 发送失败闩到期） |
| S0-4 | `ComboOrders.{h,cpp}` | Spread/Simul 新增 `unwindResidual()`（残腿反向平仓，1 tick 激进价，按未平仓量增量）；`cancelAll()` 末尾统一调用；`onLegFill` / `onLegTerminal` 识别平仓单 id；`hasOpenOrders()` 纳入平仓单；Simul `sendOrders()` **首腿失败即停**、自撤已发腿、返回 `PartialSend` |
| S0-4 | `HftOptionStrategy.cpp` | scanner 两处调用方：`PartialSend` **保留对象**（直到所有 id 终态）并打 `LL_ERROR`；`Failed` 打 `LL_WARN` |
| 测试 | `tests/test_ctg_retry_closure.cpp`、`tests/test_combo_residual.cpp` | 断言翻转：静止批次补单 / 静止批次执行 TTL 且不重发；Spread 残腿必须反向平仓（含迟到成交再平仓）；Simul 失败即停 + 自撤 + 迟到成交平仓 |

### 10.2 S0-9 修复要点

根因（§9.4 已钉住）：`drainPendingQuotes` 在 `m_pendingQuotes` 为空时早退，早退之后的 A3 重试闭包与 OQM 内的 TTL / `scanCancelTimeouts` 全部不执行；而「静止」来自 OTD 镜像语义（`InstrumentTradingDataBase.h`：`txns>0` 就把 desired 镜像成 current —— 镜像 = 「我请求过的」，不是交易所真相）。

1. **早退删除**：维护通道每批都跑（静止批次正是最需要它的批次）。
2. **发送失败闩**：网关返回 `id == 0` 既没有 `on_order` 也没有 `on_entrust` 回调，拒单重试闩与 `check_markets` 都看不见它；新增独立闩 + 400ms 退避，到期由维护通道重驱。`sendSingle` 因 `qty==0 / price<=0` 的本地短路**不**记闩。
3. **TTL 不走 diff 路径**：TTL 撤单后 tracker 变空而 desired 未变，若用 `updateOrders(false)` 驱动会立刻重发（send → TTL → send 抖动）。因此 TTL 通过 `OQM::expireTtl()` 单独驱动，只撤不发；单测 ② 显式断言「TTL 生效且不重发」。

### 10.3 S0-4 修复要点

- **Spread**：`markFailed` 原来只 `cancelAll()`，而 `cancelAll` 只撤**未成交**挂单 → 已成交腿裸奔。现在 `cancelAll()` 末尾统一 `unwindResidual()`（`markFailed` / 超时 / `checkDone(timeout)` 三条放弃路径都覆盖），按 `leg1Filled - leg2Filled - 已平仓量` 的净额反向平仓，1 tick 激进价；平仓单 id 进 `m_unwindOpen`，`hasOpenOrders()` 纳入 → 策略保留对象直到终态；失败后的迟到成交会再跑一次增量平仓。
- **Simul**：原来某腿失败仍继续发后续腿、不自撤、返回 `PartialSend` 而调用方只判 `== Success` → 已发腿留在交易所且无人跟踪。现在首腿失败即停、自撤已发腿、平掉已成交部分、返回 `PartialSend`；调用方保留对象跟踪到终态。
- **平仓单不撤**：`cancelAll()` 故意不撤未终态的平仓单 —— 撤掉平仓单等于把残腿重新暴露。

### 10.4 验证

- 原生 FS 全量重编：`BUILD_EXIT=0`（`~/wt_sig_src` + `~/build/wt_sig_rel`）。
- `ctest -j4`：**27/27 全绿**；两个定向用例按修复后行为通过（修复前它们断言的是相反的缺陷行为）。
- 默认回放（`configbt_option_replay.yaml`，4 天窗口）重跑后 `golden_extract.sh` 与 `default.golden` **逐字节一致**（`diff` 退出 0）→ 维护通道没有扰动回放基线。
  ⚠ 证据强度限定：golden 只覆盖 structural 层，不覆盖成交集；「行为没变」只在这个粒度上成立。

### 10.5 行为变更与风险（生产侧）

| 变更 | 影响 |
|---|---|
| 静止批次 TTL 生效 | 之前 `time_in_force_ms` 在盘口不变时**静默失效**，现在会真正撤单 → 挂单留存时间变短，撤单量上升（受 `canCancel()` 日门控约束） |
| 发送失败重试 | 之前失败档位永久静止，现在 400ms 退避后重试；若通道持续不可用，会以 400ms 节奏重试（不产生成交，仅产生请求） |
| 每批维护遍历 | 每批对全部合约调用 `scanCancelTimeouts` + `expireTtl`（两次小循环），CPU 开销上升；未新增事务 |
| 组合单残腿平仓 | 失败后新增反向平仓单（1 tick 激进价）；平仓单不撤，跟踪到终态 |
| Simul 失败即停 | 后续腿不再发出；已发腿自撤 |

### 10.6 本轮未做 / 未验证

| 项 | 状态 |
|---|---|
| S0-4「调用方处理 PartialSend」的单测 | 未写（需完整 `HftOptionStrategy` 实例，全仓无现成 fixture）；本次只做了实现 + 读码复核 |
| 平仓价策略 | 固定 1 tick 激进价，未做「平仓单未成交怎么办」的二次兜底（仅在后续成交/终态事件里增量重试） |
| 生产配置 | 未改（TTL / 组合单超时等仍按现值） |
| 回放 golden | 仅 structural 层一致（§10.4） |
| 提交范围 | 按用户决定先**只提交我的 hunk**（提交 `ad433b36`），并把当时工作区里另外两条未提交改动流留在工作区（P0/P1 修复流：CTG FUTQMODE、OQM `-Wshadow`、StressAnalyzer、OptionTimeService、RiskSignals、`test_risk_signals`；信号专项流：ISignal/AlphaSignals 作用域与健康层、CompositeOptionPricer 作用域缓存、SignalHost、方向预测器、UI 快照字段）。`CompositeOptionPricer.{h,cpp}`（N1–N4 主体）与依赖它的 `PricerConfigLoader.cpp`、`tests/test_alpha_architecture.cpp` 在该提交中**排除** —— 我的 N1/N3' 改在对方未提交函数（`evalSignalChecked`、`refreshAlphaSignalCache`）内部，无法按 hunk 干净剥离。 |
| 「该提交不能独立编译」 | ⚠ **原判断经实测证伪，已更正**：`ad433b36` 在独立 worktree（`~/wt_commit_src` + `~/build/wt_commit_chk`）全量构建 **0 error**，`test_ctg_retry_closure` / `test_combo_residual` 均通过。排除 pricer 三文件后剩下的改动本身自洽。 |
| 两条并行改动流 | 经逐文件复核判定合理，已在**随后的第二个提交**中一并入库（仅 `src/WtOptionCore`；`src/WtFutuCore`、`src/CMakeLists.txt`、`ui/optiontrader-ui` 与其它未跟踪目录仍留在工作区）。⚠ 其中两项是生产行为变更：跨日判定语义、压力损失 vol 腿 ×100（`maxStressLoss` 阈值需重新标定）。 |

---

## 11. 第五轮：按优先序实施交付收口与 S0-4 / S0-9 / aepInline 加固（2026-12-13）

> 输入：四份报告与 `ad433b36` / `a048b230` 交叉复核结论，用户指示「按照建议顺序实施」。生产服务器未重启、未部署。

### 11.1 交付完整性（建议 1）

- **UI 与中间件入库**：`ui/optiontrader-ui/frontend/src/{types.ts,components/HealthPanel.tsx,components/HealthPanel.test.tsx,components/AnalysisPanels.tsx}` 与 `ui/optiontrader-ui/middleware/main.py`（S0-11 `_rewrite_cmd_seq`）随本轮提交入库，消除「C++ 快照已发 `ok/state`、前端类型与渲染却在工作区」的断层。
- **生产配置受控模板**：新增 `src/WtOptionCore/config/option_strategy_prod_cu.yaml`，镜像 `dist/WtRunnerOption/config.yaml` 并剔除 `StrikeSpreadScanner` 上 5 个无消费者的 GARCH 死键；提取 `params:` 子树经 `run_config_validator` 实测：**`errors=0 warnings=0 unknown=0 deprecated=0`**。

### 11.2 S0-4 残腿平仓加固（建议 2a）

| 缺陷（12-12 提交引入/残留） | 修复 |
|---|---|
| `SpreadComboOrder::unwindResidual` 用 `filled - otherFilled - unwound` 跨腿轧差：本腿已发平仓后对腿迟到成交会漏平（裸腿） | 改为**单腿带符号净持仓**（普通成交与平仓成交同口径入账）− **该腿在途平仓量**，逐腿独立平仓 |
| 平仓单按发单量记账，被拒/取消后不释放、不重试 | `m_unwindRecs` 跟踪每单 `qty/filled/sentSec`；终态（含 `on_entrust` 拒单接入）按未成交量释放在途额并立即补发 |
| Spread 用历史信号价 ±1 tick、Simul 用原价 0 滑点，行情跳动后不成交并长期占满 `_activeCombos` | 新增 `ComboExecContext::getUnwindPrice`（策略侧读期权/期货最新对手价 ±1 tick，无盘口回退参考价 ±1 tick）；`LegInput` 增加可选 `tickSize`；`checkUnwindTimeout()`（默认 2s，接入 `manageComboTimeouts`）撤单重定价，上限 `kMaxUnwindReprices=5`，超限 `LL_ERROR` 停止 |
| 无灰度回退开关 | 新增 `scannerThrottle.comboUnwindOnFail`（默认 true；false 退回仅 `LL_ERROR` 告警） |

### 11.3 S0-9 发送失败闩加固（建议 2b）

| 缺陷（12-12 提交引入） | 修复 |
|---|---|
| 任何 `id==0` 均置闩，通道断开/`_forbiddenBackoff` 下每 400ms 无限重试刷 WARN | 新增 `OptionQuoteManager::SendBlockedFn`（经 `OptionTradingGrid` 注入策略本地门禁：通道未就绪/断开、`_forbiddenBackoff` 冷却中），本地确定性拦截不置闩 |
| 无重试上限与退避升级；退避期阻塞正常改价；到期无条件清闩 | 按批去重计失败轮次（双边同败计 1 轮），指数退避 `base × 2^min(streak-1,4)`；超过 `send_fail_max_retries`（默认 5）置 `m_sendFailExhausted`，**同时阻断维护通道与主循环 `UT_NEW`**（仅放行撤单），直到目标价量相对 `m_lastFailedDesired` 变化或 `resetCounters/resetGuards`；`updateOrders` 不再因退避 `return 0` |
| 无灰度回退开关 | 新增 `orderManager.{option,future}.enable_send_fail_retry` / `send_fail_max_retries` / `send_fail_retry_delay_ms`（已登记 `ComponentSchemas.h`） |

### 11.4 `aepInline` 硬门禁与内联线程安全（建议 3）

- **环境硬校验**：`OptionAsyncEventProcessor::isBacktestContext(ctx)` 通过多态 RTTI 名称识别 `HftMocker`（Itanium `"9HftMocker"` / MSVC `".?AVHftMocker@@"`；不采用 `sync_param`，因实盘未开 `share_domain` 时同样返回 `nullptr`；不改 `Includes/IHftStraCtx.h` ABI、不链接 `WtBtCore`）。非回测上下文设 `aepInline: true` 打 `LL_ERROR` 并保持异步 worker。
- **线程安全**：`drainInline()` 采用 `thread_local t_inInlineDrain`（同线程同步回调重入立即返回，避免非递归锁自死锁）+ `_inline_mtx`（跨线程串行化，保护 SPSC `_md_queue` 与策略单写者状态）。

### 11.5 分批上线方案（建议 5，待用户决策执行）

| 批次 | 内容 | 配置开关（`option_strategy_prod_cu.yaml`） | 验收重点 |
|---|---|---|---|
| **Batch A：止血与门禁** | 4 个 P0（vega ×100、跨日时钟、FUTQMODE 撤单、期货 `max_qsize`）、Toxicity 修复、`-Wshadow` 清理、S0-11 cmdSeq、`aepInline` 门禁 | `pricer.quoting.sticky_base: 0.0`、`improve_retreat_ratio: 0.0`；`orderManager.*.enable_send_fail_retry: false`；`scannerThrottle.comboUnwindOnFail: false`；`FrontFutSkew/AtmSig: false` + `alpha.caps` | 启动无 unknown key；`FUTQMODE off` 撤单；日盘时钟单调；压力日志 vol 腿量纲正确；若启用 `maxStressLoss` 需按 ×100 后口径重新标定阈值 |
| **Batch B：执行与报价优化**（A 稳定后） | S0-9 静止批次 TTL + 受限重试、S0-4 残腿自动平仓、sticky 0.5/3.0 | `pricer.quoting.sticky_base: 0.5`、`improve_retreat_ratio: 3.0`；`orderManager.*.enable_send_fail_retry: true`（`send_fail_max_retries: 5`）；`scannerThrottle.comboUnwindOnFail: true` | 静止批次 TTL 撤单量与 400ms 退避日志；组合单失败平仓成交与 2s 重定价；报价粘性恢复后的价差/成交率/义务达成率 |

### 11.6 验证记录（Linux 原生 ext4）

- `cmake --build ~/build/wt_sig_rel -j18`：`BUILD_EXIT=0`，改动文件 0 告警；`ctest -j4`：**27/27 通过**。
- 新增定向用例：`test_combo_residual`（跨腿迟到成交双腿归零、拒单/超时重定价与 5 次上限、Simul 1-tick 滑点）；`test_ctg_retry_closure`（本地拦截不置闩、重试上限暂停与变价重置）；`test_async_event_processor`（RTTI 门禁、双线程 400 笔内联事件无丢失）。
- 回放：`configbt_option_replay.yaml` 与 `configbt_option_replay_scan_norand.yaml` 对 `default.golden` / `scan_norand.golden` **EXACT MATCH**，HARD=0；`configbt_option_replay_signals.yaml` HARD=0；`configbt_option_replay_inline.yaml` 双跑 `trades.csv` **逐字节一致**（md5 均为 `5005ddb35b278d8736069f9f0ad1ea6d`，与 §9.5 加固前基线完全相同，证明 RTTI 门禁在 stripped `WtBtRunner.fresh` 上正常放行且本轮加固未改变回放成交集）。
- 前端与协议：`npm run check`（`tsc -b` + vitest 20/20 + `check_protocol_sync.py` 0 漂移）；`scripts/check_abi_headers.py` 120/120。
- **未做**：未部署生产、未重启服务器；`src/WtFutuCore/*` 与 `src/CMakeLists.txt` 他人未提交改动保持原样。

### 11.7 生产一次性全量上线与验收记录（2026-12-13 01:43 CST，用户指令「一次性部署上线」）

- **发布版本**：HEAD `43ae9587`（含 `fe2cae88` + `8ad96d81` + inline 证据补录），由 `git archive HEAD src` 在 Linux 原生 ext4（`~/wt_rel_src` + `~/build/wt_rel_43ae9587`）全量重编；CTest **27/27**，ABI **120/120**；前端 `npm run build`（`tsc -b && vite build`）通过。
- **配置处理（零覆盖运维调优）**：拉取服务器现行 `dist/WtRunnerOption/config.yaml`（md5 `b91c441c…`），仅追加 8 个与代码默认值一致的新键（`pricer.risk_widen_max: 5.0`、`orderManager.{option,future}.{enable_send_fail_retry,send_fail_max_retries,send_fail_retry_delay_ms}`、`scannerThrottle.comboUnwindOnFail: true`）；语义级 diff 断言**仅新增 8 键、既有键值 0 变化**（完整保留远端 `alpha.caps = 5/50/60`、全部 5 个 alpha `enable: false`、`marketFreshTimeoutMs: 8000` 及 `hot_params.json` 分月热参）。新配置 md5 `a0385bd5a83c5d04a481ca985cbb9820`。
- **备份与预检**：服务器已备份 `.so` / `config.yaml` / `middleware/main.py` / `frontend/dist`（后缀 `.bak-20261213-pre-8ad96d81` / `-fe2cae88`）；`.so.new` 上传后 md5 核对为 **`062fdbfebeeb45ba91aa09fa7a40d077`**，`check_yaml_dupkeys.py` OK，服务端新版 `run_config_validator` **`errors=0 warnings=0 unknown=0 deprecated=0`**，`ldd -r` 无缺失库。
- **晋升与重启**：原子替换 `hft/libWtOptionCore.so` 与 `config.yaml`；执行官方 `dist/monitor/wt_restart_option.sh`（01:43:22 停旧进程 1780143，01:43:31 起新进程 **PID 1853918**）；`start_ui.sh stop/start` 重启 UI 中间件（**PID 1854093**）。`WtRunnerFutu`（`WtUftRunner` **PID 1365511**）全程未触碰。
- **启动验收实测**（`Logs/Strategy/om_*_2026-12-13.log`）：
  - `ConfigDiagnostics summary (schema walk): errors=0 warnings=0 unknown=0 deprecated=0` ✅
  - `ConfigDiagnostics summary (OQM): unknown=0 deprecated=0` ✅
  - `Alpha mode: signals (caps price vega=5 delta=50 total=60)`（远端原值保留）✅
  - `Risk signal loaded: Toxicity / PnlLimit` ✅（5 个 alpha 按远端现值保持关闭）
  - `sticky_base=0.5 improve_retreat=3 shock_ticks=1` + 分月热参（`delta_min/max:202701`、`sprd_fut:202701` 等）正常回放 ✅
  - `session begin: 20261214`，`PnL checkpoint loaded: 490 states` ✅
  - `UiBridge: listening on 127.0.0.1:8710` + 中间件 `:8002` LISTEN（HTTP 403 为 token 鉴权预期响应）✅
  - 启动至今 **0 PANIC / 0 ERROR** ✅
- **回滚预案**：如需回滚，恢复 `hft/libWtOptionCore.so.bak-20261213-pre-8ad96d81` → `hft/libWtOptionCore.so` 与 `config.yaml.bak-20261213-pre-8ad96d81` → `config.yaml`，再执行 `wt_restart_option.sh` 即可（中间件与前端对应 `.bak-20261213-pre-fe2cae88`）。
- **周一开盘观察项**：SimNow 通道就绪与持仓快照突发交叉校验、静止批次 TTL/重试日志（`send-fail` 退避与上限）、组合单残腿平仓与 2s 重定价、报价粘性恢复后的价差与义务达成率；若后续启用 `maxStressLoss` 需按 vega ×100 后口径标定。
