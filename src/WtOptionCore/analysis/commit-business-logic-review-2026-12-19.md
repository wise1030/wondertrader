# WtOptionCore 最近一个月 Git 提交业务逻辑评估报告

- **审查区间**：2026-11-19 ~ 2026-12-19
- **审查对象**：触及 `src/WtOptionCore` 的全部 git 提交共 **290 个**（按标题统计：非文档代码/功能/测试提交 **176 个**，文档记录提交 **114 个**；其中 3 个 `docs(...)` 标题提交实际含非 md 改动：`37d28b2b` 往 `HftOptionStrategy.cpp` 加了 11 行 HEDGE 拒单 UI 告警，`b4c7414f` 新增 `scripts/reconcile_oqm_counters.py`，`c4452105` 新增 evidence YAML；`deb6abee` 同时涉及 `WtCore`/`TraderCTP`/`TraderEsunny`）
- **审查基准**：HEAD `deb6abee`（2026-12-18 12:38）+ 2026-12-19 工作区未提交的 7 个文件修复（仅作备注区分）
- **方法**：不依赖提交说明单方面结论；逐主题对照当前源码、提交 diff、关键设计文档（`quote-vs-buysell-mode-design-2026-12-13.md`、`final-remediation-roadmap-2026-12-15.md`、`framework-alignment-upgrade-plan-20261204.md` 等）、生产日志（2026-12-17 ~ 12-19）与配置
- **生产配置真源（2026-12-20 补充）**：以服务器 `ubuntu@129.211.5.54:/home/ubuntu/projects/wondertrader/dist/WtRunnerOption/config.yaml`（mtime 2026-12-14 14:47，md5 `feb0ae3767412156fc160b612ff23699`）为准。仓库内 tracked 模板 `src/WtOptionCore/config/option_strategy_prod_cu.yaml` 与本地 `dist/WtRunnerOption/config.yaml`（mtime 2026-12-12 22:06，md5 `0a791b350f6906d5120c28300277b58f`）**均已偏离生产，不可作为生产基线**
- **2026-12-20 修订**：本报告经源码复核 + 远程生产配置/日志只读核验后修订。事实与证据部分全部保留并经远程逐条证实；机制表述、提交归属与行号按核验结果修正，改动清单见文末「附录 B：修订记录」

---

## 一、总体评价

| 维度 | 结论 |
|---|---|
| 整体质量 | **中上**。绝大多数提交由真实生产事故/审计发现驱动，附带回放、单测或日志证据；12 月的架构重构（组件拆分、配置治理、ABI 校验、订单对账）显著提升了可维护性 |
| 合理/正向提交 | 占绝大多数：风控/持仓同步修复、fallback 清理、显式配置 fail-fast、会话状态机、QuoteMode 边界修正、日志分类、ABI 哈希、订单 journal、SFT/配置 schema 治理等 |
| 不合理/有缺陷设计 | **3 项高优先**：① `202701` 波动率 L1 数据集门禁与 ATM 锚口径错配（选样窗口/腿选择 + 锚滞后）导致整夜被拒、零发布；② CTP 撤单错误未进入恢复闭环 + option 撤单超时 2s 过紧（12-18 夜盘 20:40–12-19 01:05 全夜日志：672 次 CTP 撤单错误、31 次 `cancel ack stuck`、19 次 `cancel ack lost/frozen`）；③ 12-17 `wasCancelPending` 只修了重试门、漏修同一函数的 `onReject` 统计，导致 UI `rejects==cancels` |
| 前后矛盾/未闭环 | ① 12-09「期货恒不可报价/能力门」与 12-13 设计/12-18 `deb6abee`「期货与期权同等原生 quote」相反，文档/生产注释未同步；② PnL 双口径（book vs full）与双日亏配置（`riskLimits.maxLossPerDay` vs `PnlLimit.max_daily_loss`）仍并存；③ `threshold_delta: 30` 在 `bail_pgn>0` 下是死配置，`secondaryHedgeCodes` 半接线（仅注册、未接入自动对冲/expiry 归属）；④ 12-11 同日新增又撤回 Scanner `params` 子树 |
| 执行有悖设计初衷 | ① 12-17 修复只在重试门加 `!wasCancelPending`，统计口径漏改；② 12-18 `deb6abee` 设计写「CancelRejected 走撤单恢复」，但 `WtCore/TraderAdapter::onTraderError(err, action)` 忽略 `action`，普通 `buy_sell` 路径撤单错误仅打日志；③ L1 门禁本意封死默认 0.1 锚爆炸，实际把短到期高偏斜的 `202701`（唯一 `enable=true` 月份）整夜拦死（12-18 夜盘 20:40 起 `expiry 202701 curves ready` 计数为 0）；④ `EXPIRYENABLE` 热开关不持久，20:40 重启后 `202702` 自动回 `off`，若无人工重开则全月零报价且无告警 |
| 优化提升空间 | 较大：撤单超时/错误分类、波动率门禁口径、文档与配置同步、风险日亏单一权威、PnL 双口径对账、`oqm_counters` 原子写、注释死代码清理、`HftOptionStrategy.cpp`（HEAD 7,175 行）继续拆分、30 个自研断言测试迁 GoogleTest、2 个未注册 CTest |

---

## 二、不合理或存在缺陷的设计修改（重点问题）

### P0-1：`202701` 被波动率 L1 数据集门禁持续拒绝，主启用月整夜零报价
- **相关提交**：`1574d77e`（11-27，曲线配置收敛 / L1 数据门控 / 移除 fallback）、前序选点逻辑 `80450d6b`（邻近选点 + atmvol 引导）
- **源码路径**：
  - 门控：`src/WtOptionCore/AsyncVolFitter.h:185-222`（中位数判据在 `:217-221`），要求归一化后候选点的中位数落在 `[0.7, 1.3]`，否则该到期本轮不拟合不发布（失败时 `fit()` 在 `:241-249` 直接 `continue`，不更新 `m_prev`，旧曲线保留至 `volcurve_max_age` 过期）；门禁前先 `mergeCarried`（`:231-236`）并入 `vol_fitting_decay_window`（默认 3600s，`OptionPricer2.h:108`）内的携带点，故实际输入不止 15 个新点；
  - 选点：`src/WtOptionCore/HftOptionStrategy.cpp:5395+`（`submitAsyncVolFit`，工作区 `:5396`），按 `|log(K/fwd)|`（`:5469`）取**距 forward 最近**的 `vol_fitting_point_count`（默认 15，`OptionPricer2.h:117`）个有效点，每档只取 `call/put` 中 **mid 较便宜的一腿**（`:5461-5468`；正常盘口下即近 ATM 的 OTM 腿，**不是远翼 delta 带**——代码注释明确 "the candidates are the N = ... VALID points NEAREST to the forward — NOT a delta band"），再按 `iv / atmVol` 归一化（HEAD `:5502`，工作区 `:5503`）；进入选点前还需通过 good-points 门槛（`volFitGoodPointsNeeded`，默认 15，`:5373-5381`）与双侧覆盖检查（`:5505-5512`）；
  - ATM 锚：`src/WtOptionCore/OptionPricer2.cpp:750-772`（`__bootstrapMedianIV`）取 ±3% 行权价内 call+put 的中位 IV；`initValuesCompute` 在每次 compute 的 FAST/SLOW 分支**之前**都会调用，重播 `setATMVolReseed` 的条件是 `getAnyCurveVersion(exp)==0` **或锚仍为默认 0.1**（`stillDefaultScale`，`:818-827`；`m_defaultVolatility=0.1` 见 `OptionPricer2.h:389`）；一旦发布过曲线且锚已离开 0.1，转入周期重锚分支（`:830-875`）：每 `atm_reanchor_period`（默认 300s）向 ±3% 中位数移动、单步封顶 `atm_reanchor_max_step`（默认 5%，`OptionPricer2.h:158-159`），调用 `setATMVol` 而非 reseed。**注意：60s 是 `vol_fitting_period`（`OptionPricer2.h:109`，策略提交拟合的节流周期），slow compute 间隔默认是 15s（`CompositeOptionPricer.h:198`）。**
- **实际证据**：
  - 12-18 白盘与夜盘持续日志：14:41:04 `fit rejected ... (atmVol=0.2267 n=15 count=100)`，14:42:04 `expiry 202701 curves not ready (publishes=43, confirm=2, maxAge=900s, now=52923.0, pubTime=52022.5, reason=stale)`；20:40 重启后夜盘继续被拒（21:02:06 count=7 → 22:32:36 count=200 → 23:22:37 count=300 → 00:13:01 count=400；因日志限频，全夜仅打印 11 条），`curvesReady=false`，该月整夜无报价；
  - **2026-12-20 远程复核补充**：① 夜盘窗口（20:40–01:05）内 `expiry 202701 curves ready` 计数为 **0**（12-18 日盘有 114 条），即整夜零发布；② 夜盘被拒时的 `atmVol` 实测序列为 0.2208（21:02:06）→ 0.2119（22:32:36）→ 0.1973（23:22:37）→ **0.1932**（00:13:01），与「锚被 bootstrap 逐步拉低」的描述一致；③ **被拒对象不止 202701**：21:00:33–21:06:07 期间 `202702`/`202703`/`202705`/`202706`/`202708`/`202710` 同样被拒（多为 `atmVol=0.1000`），说明重启后未发布过的到期普遍处于「锚仍是默认 0.1」状态；
  - 12-17 夜盘同一 `202701` 直到 23:47 均 `curves ready`，12-18 起持续失败，说明不是恒定配置错误，而是**市场 IV 偏斜/期限结构跨过门限后形成自锁**；
  - 用 12-18 14:42 实际 `OPT SHFE.cu2701` 日志（与 14:41 日志 `atmVol=0.2267` 一致）按 `submitAsyncVolFit` 选点规则复算：最近 15 档（每档取 mid 较便宜的一腿，通常为近 ATM 的 OTM 腿）中位 IV≈0.296，而近 ATM（±3%）中位 IV≈0.225–0.227，比值 ≈**1.31–1.32 > 1.3**；夜盘 bootstrap 把 `atmVol` 进一步降到 ~0.194（`ATM bootstrap reseed` 日志，实测末值 0.1932）而偏斜仍在 0.26–0.46，比值更大 → 每 `vol_fitting_period`（60s）提交一次即被拒；
  - 同时 `OptionPricer2.cpp:818-827` 因 `getAnyCurveVersion(202701)==0`（或锚仍为默认 0.1）每分钟重播 `ATM bootstrap reseed`（**2026-12-20 远程复核**：窗口内共 **253** 条，实测样例 23:54:40 `0.1947 -> 0.1940`、23:55:41 `0.1940 -> 0.1938`、23:56:41 `0.1938 -> 0.1940`，即 1e-4 量级小步长也写日志/重定基），造成日志刷屏和无意义重定基；
  - 关键交叉验证：生产日志 12-18 21:00:00–21:48:37 期间 `cu2701` 与 `cu2702` 的 `Buying/Selling` 信号数均为 **0**，21:48:38 `EXPIRYENABLE 202702 on` 后才出现 `cu2702` 信号（21:48:38–21:55 457 条）；证明 21:00–21:48 全月确实零报价，而非仅 UI 标记未就绪。**（2026-12-20 远程复核：0 / 0 / 457 逐字命中；另发现 23:57:00 操作员还手动 `EXPIRYENABLE 202703 on`，本报告原文未记录。）**
- **业务影响**：唯一 `enable: true` 的 `202701` 不报价；12-18 夜盘只能靠操作员 21:48 手动 `EXPIRYENABLE 202702 on` 才恢复做市；若无人值守，主月与备用月均无报价（`202702` 配置默认 `enable:false`）。可观测性（**2026-12-20 修正**）：`AsyncVolFitter` **有**节流 WARN（前 20 次逐条、之后每 100 次一次）与累计计数 `s_l1Reject`（`AsyncVolFitter.h:242-249`），但**无自动放行/降级、无按到期连续被拒的独立告警**，UI 只暴露 `fitReady` 布尔（`UiSnapshotBuilder.cpp:138,507`），不含被拒原因与计数。
- **评估**：**不合理（门禁口径设计缺陷）**。L1 门禁防“默认 0.1 锚 + 2.8x 乘数爆炸”的初衷合理（`1574d77e` 提交说明与 `AsyncVolFitter.h:176-184` 注释可证）。**机制更正（2026-12-20 源码复核）**：门禁点与 ATM 锚**同源**——两者都取自同一 `OptionGrid` 盘口 IV（门禁点 `HftOptionStrategy.cpp:5468` 的 `pricing->values(0).impliedVol()`，锚 `OptionPricer2.cpp:765`），差别只在①选样范围（门禁：距 forward 最近 N 档 + 每档便宜腿；锚：±3% 内 call+put 双腿）②锚的更新节奏（发布前每次 compute 直接 reseed；发布后 300s / 5% 封顶重锚，可能滞后市场）。因此原文「两者不同源、必然失真」的表述不成立，准确表述为：**在高偏斜/短到期链路上，选样窗口与腿选择叠加锚滞后，可使归一化中位数持续落在 `[0.7, 1.3]` 之外**；是否「永不通过」取决于实际盘口与锚滞后量，需以 `om_fit` 日志（被拒时的 `atmVol` 与 `n`）持续观测，不能仅凭静态代码断定。现象本身（整夜被拒、零发布、零信号）已由 12-18 生产日志完整证实。
- **建议**：
  1. 门禁归一化统计口径与 ATM 锚对齐（例如用同一 ±3% 窗口内点，或对门禁窗口做 DTE/偏斜感知的裁剪），或改用「拟合残差/理论价合理性」作为主门禁而非归一化中位倍数硬门；裁剪时需一并考虑门禁输入中 1 小时 decay 携带点（`mergeCarried`）的影响；
  2. 保留对默认 0.1 爆炸的防线，但增加“连续 N 次被拒 → 告警 + 短期放行/重锚试探/人工确认”的可观测路径（现有累计计数 `s_l1Reject` 可直接复用为连续被拒指标，UI 需暴露被拒原因/计数）；
  3. `__bootstrapMedianIV` 重播增加相对死区（如 >0.1–0.5%）与限频，消除每分钟日志噪声。

### P0-2：CTP 撤单错误未进入撤单恢复闭环 + option `cancel_ack_timeout_ms=2000` 过紧
- **相关提交**：`deb6abee`（12-18，quote/buy_sell 双模式与原生报价安全闭环）、前史 `d612c4ce`/`0bf787d5` 等
- **设计承诺**（`quote-vs-buysell-mode-design-2026-12-13.md` §4.6）：`OnRspQuoteAction / OnErrRtnQuoteAction` 属 cancel reject，「走撤单恢复，不走 insert reject」；主动撤单超时/CancelRejected 后的重试应建新 cancelAttempt。
- **源码现状**：
  - 普通报单撤单错误：`src/TraderCTP/TraderCTP.cpp:957-975` `OnRspOrderAction` → `makeAction` 后调 `m_sink->onTraderError(error, action)`；而 `src/WtCore/TraderAdapter.cpp:2748-2755` `onTraderError(WTSError* err, void* pData)` **完全忽略 `pData`（action）**，只打 `log_dyn` 错误并通知 UI，不清 `OQM::cancelPending`、不触发重试/终态；
  - **更深的断口**：CTP SPI 还有异步回报 `OnErrRtnOrderAction(CThostFtdcOrderActionField*, CThostFtdcRspInfoField*)`（`src/API/CTP6.3.15/ThostFtdcTraderApi.h:269` 默认空实现），但 `TraderCTP.h/.cpp` **没有覆写它**；若柜台通过该异步回调返回普通报单撤单拒单，将被完全静默丢弃（连 error 日志都没有），比 `OnRspOrderAction` 只打日志更严重；
  - quote 撤单错误：`TraderCTP.cpp:1050-1062` 的 `OnErrRtnQuoteAction/OnRspQuoteAction` 调 `notifyQuoteCancelError`（`TraderCTP.cpp:1610+`），该函数只对 `state->bid` 生成一条 `WEC_ORDERCANCEL` 的 `onRspEntrust`（用于让 Adapter 按 usertag 找到 pair）；`TraderAdapter::onRspEntrust` 的 `WEC_ORDERCANCEL` 分支（`TraderAdapter.cpp:1885+`）仅清 Adapter 自己的 `pair.cancelInFlight=false` 后返回，**未把 cancel reject 通知 OQM**，OQM 侧 `PairState` 仍须等自身 `cancel_ack_timeout_ms` 看门狗超时后才重试；
  - `TraderCTP.cpp:1709` `makeOrderInfo` 对 `OrderSubmitStatus >= THOST_FTDC_OSS_InsertRejected` 统一 `setError(true)`；CTP 枚举中 `InsertRejected='4'`、`CancelRejected='5'`（`src/API/CTP6.3.15/ThostFtdcUserApiDataType.h:572-574`），与 `OnRtnQuote`（`:1023-1036`）明确区分 InsertRejected/CancelRejected 不一致；当 `OnRtnOrder` 同时呈 `WOS_Canceled` 与 `CancelRejected` 时，`TraderAdapter::onPushOrder`（`:2308/2330`）把它计入 `wrongs`（错单）而非撤单统计，存在事件分类与统计口径偏差；
  - 超时配置：`OqmConfigLoader.cpp:33` 默认 `cancel_ack_timeout_ms=2000`；生产 `config.yaml` 仅 `orderManager.future` 显式设 `5000`（line 242），option 仍走默认 2000ms。
- **实际证据**：
  - 12-18 夜盘 21:51–22:39 SimNow 对 `cu2702` 6 个合约撤单回报延迟达 24–36 秒（如 `1520248042` 22:21:35 发撤、22:21:59 才回 `Cncld`）；2s 超时触发每 2s 重试（全夜 `cancel ack timeout` WARN 666 条），重试打到已撤/全成单产生 **672 次** `CTP:报单已全成交或已撤销，不能再撤` 错误；3 次超时后触发 `cancelAll sweep`（`contract-wide cancel sent nothing` 19 次）与 `cancel ack lost after ... instrument frozen` 19 次、`cancel ack stuck` 31 次（全夜 12-18 20:40–12-19 01:05 统计；最终靠迟到终态自愈，但期间错误日志刷屏且合约被冻结）；
  - 对比：12-18 夜盘 `option` 撤单重试/冻结全部发生在 option 侧；`future` 的 5000ms 配置本可覆盖同类慢确认。
- **评估**：**不合理/执行未达设计**。撤单错误只“记录”不“闭环”是 12-18 `deb6abee` 宣称的安全闭环漏口；option 超时与 future 不一致加剧问题。
- **建议**：
  1. 为 `TraderAdapter::onTraderError(err, action)` 的 `WEC_ORDERCANCEL` 路径建立到发行 registry/OQM 的映射：识别 CTP “已全成交或已撤销”类错误（或 ErrorID）作为终态/可重试信号，释放 `cancelPending`/更新 PairRecord，避免只依赖迟到 `OnRtnOrder`；
  2. quote 侧 `notifyQuoteCancelError` 通知 pair 级 OQM 恢复（至少清 pair 等待态并允许安全重试），不要只清 `cancelInFlight`；
  3. option `cancel_ack_timeout_ms` 提到 5000ms（或按柜台/回测可调），并把此类已撤/全成重复撤单错误降级为 WARN + 去重，避免 ERROR 刷屏；
  4. 修正 `makeOrderInfo` 对 `CancelRejected` 的 `error` 标记与统计归类，与 `OnRtnQuote` 的事件分类一致；
  5. 以 mock `ITraderApi` 补 cancel reject → OQM 恢复闭环回归测试（当前 `test_order_gateway`/`test_quote_pair_lifecycle` 未覆盖 `onTraderError(err, action)` 行为）。

### P0-3：12-17 `wasCancelPending` 修复只改重试门，漏改 `onReject` 统计（UI `rejects` 虚高）
- **相关提交**：`7cdbf2e4`（12-17 10:37，“修复 PnL 种子门阀失明与持仓守卫误禁并加固风控降级”）
- **源码证据（HEAD `deb6abee`）**：
  - `OptionQuoteManager.cpp:774` 新增 `wasCancelPending`；`:844-849` 的重试门已加 `!wasCancelPending`（注释：skip INTENTIONAL cancels — repricing/TTL/stale-purge）；
  - 但同一函数上方 `:837-840` 仍为：
    ```cpp
    // Reject: canceled with no fill at all
    if (isCanceled && leftQty == totalQty && pairKey == 0) {
        m_quoteStats->onReject(m_code);
    }
    ```
    未加 `!wasCancelPending` / `!wasPresumedDead`；`sendCancelAll()` 清扫时又会把 `cancelPending=false`、`presumedDead=true`，导致 `cancelAll` 清扫终态也计为 reject。
- **实际证据**：12-18 夜盘 UI 快照 `rejects=3176 == cancels=3176`、`cancelRatio≈98.5%`，但 `oqm_counters_20261218/21.csv` 的实际 `rejects` 列为 **0**；说明是 `buy_sell` 模式下每次主动改价零成交撤单都被同时记 `cancel` 与 `reject`。
- **评估**：**明确的**前后矛盾/漏改**（同一函数相邻逻辑，提交说明强调 intentional cancel，但统计漏掉）。
- **状态**：已在 2026-12-19 工作区修复（`!wasCancelPending && !wasPresumedDead`），但**尚未提交**，需纳入下一提交并补回归测试（该测试已在工作区 `test_enhancements.cpp` 添加）。

### P1-1：`oqm_counters_*.csv` 长期追加写导致文件膨胀与重复行（已工作区修复待提交）
- **相关历史**：`OptionTradingGrid.cpp:698-714`（HEAD）每 300s `std::ios::app` 打开文件写表头，再逐 OQM 追加一行；同日多次重启/300s 定时 dump 叠加。
- **证据**：12-18 生产 `outputs_option/oqm_counters_20261218.csv` 达 1.7MB、54,194 行（实际仅 ~553 合约）；`restoreCountersFrom` 靠“last row wins”能工作，但运维/对账脚本必须按合约去重，且磁盘/审计可读性差。
- **影响**：功能上未造成撤单计数错误（`restoreCountersFrom` 取最后一行），但属于明显的执行瑕疵与运维隐患。
- **状态**：已在 2026-12-19 工作区改为 `.tmp` 快照 + 原子 `rename` 覆盖（`OptionTradingGrid.cpp` + `OptionQuoteManager::dumpCountersCsv(std::ostream&)`），并补充 `test_oqm_counter_dump_atomic_overwrite`；**尚未提交**。

### P1-2：旧配置迁移存在 `future` 显式旧键进入原生 quote 的行为变化
- **相关提交**：`deb6abee`（`OqmConfigLoader.cpp:40-88`）
- **现状**：`legacyQuote = legacyPaired && legacyApi`；若旧配置写 `future: { quote_style: paired, enable_quote_api: true }`，解析为 `effectiveQuote=true`（原生 quote）。而旧实现（`deb6abee^` `OrderGateway.h:81-96,145-152` + `HftOptionStrategy.cpp:1486-1501`）中 `quoteCapable` 仅认期权码，期货会被拆为普通双腿（`buy_sell` 实际行为）。
- **与设计原则冲突**：`quote-vs-buysell-mode-design-2026-12-13.md` 要求「配置 `quote` 是操作员完成柜台/交易所/品种实测后的声明」「旧键兼容映射行为不变」；该旧键组合会在没有写新键 `quoting_mode: quote` 的情况下，把期货带入原生 quote 路径（虽然生产当前 future 配置是 `enable_quote_api:false, quote_style:buy_sell`，未触发）。
- **建议**：旧键映射对 `isFuture` 明确保守：`future` 若仅旧键 `paired+true` 映射 `buy_sell` 并输出迁移 WARN（要求显式写 `quoting_mode: quote`）；同时补 truth-table 测试用例并同步文档。

### P1-3：`TraderEsunny` 提交/构建集成不完整（干净 HEAD 构建不含 Esunny 组件）
- **相关提交**：`deb6abee`（新增 `src/TraderEsunny/*` 源码、`CMakeLists.txt` 及 API 头）
- **证据**：
  - HEAD `src/CMakeLists.txt` **没有** `ADD_SUBDIRECTORY(TraderEsunny)` / `ParserEsunny`；工作区 `src/CMakeLists.txt` 才包含（未提交）；`src/ParserEsunny/` 与 `src/TraderEsunny/tdtraders.yaml` 为未跟踪文件；
  - `src/TraderEsunny/traders/` 预编译 `.so` 被 `.gitignore:10` 的 `*.so` 忽略（本地存在、未跟踪）；
  - `deb6abee` 提交了 1872 行新 `TraderEsunny.cpp` + 新增 `EsunnyQuoteState`（494 行）及单元测试，但干净 clone 不会编译/测试该插件；`src/TraderEsunny/traders` 目录未跟踪（`git status --ignored` 显示 `!! src/TraderEsunny/traders/`）。
- **评估**：设计上 Esunny 处于「未实测前保持禁用 quote」门禁内（`ESUNNY` 生产未部署），但**提交完整性**有缺陷：要么把 CMake 集成/配置模板作为独立提交入库并使 CI 可构建，要么在文档/构建说明中明确其为未启用插件；当前混合状态易造成“代码已提交但实际不可构建”的误解。**（2026-12-20 措辞收窄：干净 HEAD 本身可正常构建——顶层 CMake 根本不引用这两个目录，只是缺少 Esunny 目标；只有把工作区未提交的顶层 CMake 改动带入缺少未跟踪 `src/ParserEsunny/` 的检出时，配置阶段才会失败。）**
- **另注**：`TraderEsunny` 生产 `quote` 门禁正确保留（设计 §4.8 要求 Reference/OrderId/Match 实测前 `buy_sell`），`EsunnyQuoteState` 单测有覆盖 AwaitingOrderId 等；但 `test_esunny_quote_state` 未纳入现有 `/root/build_quote_impl` 的构建目标列表（其 CMake 子目录独立 `ENABLE_TESTING()`，被顶层 uncommitted 修改加入后才参与构建），需统一。

### P1-4：`EXPIRYENABLE` 运行态开关不持久，配合 `202701` 门禁可导致“重启后零报价且无告警”
- **相关提交**：`065df77c`/`f5f18907`（热参持久化白名单引入与对齐，白名单不含 command/qmode/EXPIRYENABLE）、`6feded25`（11-20，hot 参数重启持久化 + 分级 alert 远程推送；**2026-12-20 归属更正：该提交仅改 `OptionCommandHandlers.h` 与 3 个 UI 文件，未改 `HftOptionStrategy.cpp`，“白名单显式排除”属提交说明表述而非该提交的代码**）、`ce84a8c3`（11-29，EXPIRYENABLE 重推）、`1574d77e`（门禁）。**HEAD 现状**：手写白名单 `isPersistableHotParam` 已被 `ParamRegistry` 取代，持久化由逐项 `persist` 标志控制（`ParamRegistry.cpp:154-158`），`command`/`qmode`/`manual_order` 未注册进 registry，`find()` 返回 null 因而不会落盘
- **源码**：`HftOptionStrategy.cpp:6164-6194`（`bool setExpiryEnabled`，工作区；HEAD 同函数整体 -1）仅改内存 `ec.enable` 并推 pricer（开时 `pushExpiryHotAware`、关时 `paramsSink->setExpiryEnabled`），函数体内无任何 `_paramReg`/`persistHotParam`/文件写入；`EXPIRYENABLE` 命令处理器（`:6349-6351`）直接调 `setExpiryEnabled`，不触及持久化路径。`hot_params.json`（生产实例）实际仅包含 `delta_*`、`sprd_fut`、`targ_vega`、`sticky_base`、`trade_shock_ticks`、`volcurve_weight`，无 expiry enable。**（2026-12-20 远程复核：服务器 `generated/hot_params.json` 内容为 `delta_max/delta_min:{202701,202702,202703}`、`sprd_fut:{202701,202702}`、`sticky_base`、`targ_vega:202702`、`trade_shock_ticks`、`volcurve_weight`，确无 expiry enable。）**
- **生产证据**：12-18 09:16:15 手动 `EXPIRYENABLE 202702 on`；20:40 定时重启后恢复配置默认 `202702 enable:false`；21:48:38 再次手动打开。中间 21:00–21:48 `202702` 未报价，而 `202701` 又被 L1 门禁拒绝 → 当日晚盘约 48 分钟无任何月份报价（仅留仓/风控逻辑运行）。
- **评估**：不持久化本身可能是为避免“把临时打开月份跨重启自动开启”的安全选择（`6feded25` 提交说明提到排除 command/qmode 以防重启回放 STOP/PANIC；代码层面的排除机制见上——HEAD 已无手写白名单，未注册进 `ParamRegistry` 的项不会落盘），但实际形成了**运维依赖人工记忆 + 静默零报价**的隐患。建议：
  1. 若 `202702` 需要常规参与做市，应在 `config.yaml` 中显式 `enable: true`（或 UI 提示“当前仅运行期生效”）；
  2. 加启动/周期性告警：所有 expiry 均 `quoting=false/curvesReady=false` 持续 >30s 时 `pushUiAlert`（至少 level-2）；
  3. 明确 `EXPIRYENABLE` 是否允许通过 `hot_params.json` 持久化（或提供 operator 确认策略）。

### P1-5：定时 08:40 重启产生 `PnL UNRECONCILED (downtime fills)` 误报噪声
- **相关提交**：`6e5ba7da`（12-11，停机成交显式告警+日亏限额可信度标注）、`6a0b641d`（T5.5）
- **源码**：`PnlCheckpoint.h:109-111` `isDowntimeSuspect(cp, hasLiveOrders)` 仅判断 `cp.position != 0 || hasLiveOrders`；`HftOptionStrategy.cpp:3788-3821` 对任何有持仓/在途单的 checkpoint 打 `PNL UNRECONCILED (downtime fills): N contract(s) restored after restart (checkpoint age ... )`，**不判断停机区间是否覆盖交易时段**。
- **生产证据**：12-18 08:40:06 定时重启（前夜 01:00 已收盘，01:00–08:40 为非交易时段）仍输出 `PnL UNRECONCILED (downtime fills): 35 contract(s) ... (checkpoint age 4331s)`；进一步核查 12-17/12-18/12-19 日志分别出现 8/3/2 次该类告警（包含 09:17、11:33、12:38、16:44、20:40 等盘中真实重启与 08:40 定时非交易时段重启）。08:40 等非交易时段重启属可消噪的误报；盘中重启的告警是合理的。
- **建议**：`isDowntimeSuspect` 增加 session/calendar 判定（停机区间无交易时段且无在途 live orders 时不标记为 downtime-suspect；仅对盘中重启或停机跨交易时段告警），并保留 checkpoint 恢复/交叉校验本身。


### P1-6：`QuoteStatistics` 与 `executeCancelSweep` 的请求数口径在 `quote` 模式下不一致（指标/对账风险）

- **相关提交**：`deb6abee`（原生 `quote` 路径）、`a048b230`/`8ad96d81`（T3.5 完整 ID 上报）
- **源码与机制**：
  - `OptionQuoteManager::sendCancelAll()` 用 `result.requestCount` 计入 `m_numCancel`（`OptionQuoteManager.cpp:1528-1537`），注释明确“一对 quote pair 的 Bid/Ask 两个 localid 只算一次 quoteAction”；
  - 但 `QuoteStatistics::onOrderSent/onCancel` 仍按 `OrderState` 双腿分别计数（`QuoteStatistics.cpp:166-169`），`getSessionSummary()` 汇总为 `ordersSent/cancels/fillRatio/cancelRatio`（`:389-427`）。在原生 `quote` 模式下，**UI 指标是“腿数”而不是“物理请求数”**：一次原生组合报价会有 2 个 `ordersSent`、一次组合撤单会有 2 个 `cancels`，与 OQM 日撤单/交易所按请求计数口径不一致；
  - `HftOptionStrategy::executeCancelSweep()`（`HftOptionStrategy.cpp:5137-5157`）又通过 `_orderRegistry.get(id)->pairKey` 反推物理请求数：如果 `OrderIssuedRegistry` 缺少 pairKey（重启/迟到注册/归属不全），会把一对组合报价计为 **2 次物理请求**，进而高估 `m_numCancel` 与日撤单上限。
- **评估**：`buy_sell` 模式下双腿各一次报单/撤单，计数天然一致；但 `quote` 模式刚实现，指标层仍沿用单腿模型，属于设计覆盖不全/易误读。当前生产未启用 `quote`，尚无实盘指标污染，但必须在启用前修正或明确标注。
- **建议**：
  1. `QuoteStats` 增加 `pairSent/pairCancel` 维度，或将 UI `ordersSent/cancels` 明示为 `legOrdersSent/legCancels`，同时提供 `physicalRequests`；
  2. 让 `TraderAdapter::cancelAll` 直接返回 `{sentLocalIds, requestCount}`（或由 `TraderAdapter` 提供 `isQuoteLocalId`），`executeCancelSweep` 不再依赖 Registry 反推 requestCount；Registry 只负责归属；
  3. 为 `test_quote_pair_lifecycle` 增加“quote 下 ordersSent/cancels 与 requestCount 一致”的断言，防止 UI/风控双口径。

### P1-7：多 ID 拆单时 OQM 只跟踪首 ID 的潜在风险（待确认/需测试）

- **相关提交**：`f69e0bb1`（T3.5 完整向量上报）、`deb6abee`
- **源码证据**：
  - `OptionTradingGrid::SendSingleFn`（`OptionTradingGrid.cpp:142-151`）对 `OrderGateway::submitOrder` 返回的**全部 localid** 调 `m_orderIssuedFn` 注册到 `OrderIssuedRegistry`，但 OQM 的 `sendTracked` 只把 `ids[0]` 传给 `trackOrder`；
  - `OrderGateway::submitQuote` 在 `BuySell` 拆单路径也只返回每个方向的首 ID（`OrderGateway.h:90-113`），`OptionQuoteManager::updateSide/cancelSide` 只按 OQM 内 `OrderState` 的 localid 撤单/改量。
  - 如果 `stra_buy/stra_sell` 在某种拆单/限单场景下返回多个 ID（例如单位数量/风控裁剪），Registry 虽记录了全部 ID，但 OQM 的 `m_bidOrders/m_askOrders` 只跟踪首 ID；后续改价/撤单/收盘可能漏管后续 ID，形成“登记在案但 OQM 不可见”的残余单。
- **评估**：当前未在源码中确认 `stra_buy/stra_sell` 在期权做市路径一定返回多 ID，因此列为**潜在风险而非已证实事故**。但 `f69e0bb1` 的 T3.5 本身已证明多 ID 是可能存在的（unit/action-rule clip），所以必须补确认与回归。
- **建议**：明确 `stra_buy/stra_sell` 在期权做市中的返回 ID 集合约束；若存在多 ID，则 OQM 需按全量 ID 建 OrderState 并支持多 ID 撤单/归因，否则在 `OrderGateway` 层拒绝/展开多 ID 并 WARN；补多 ID 拆单回归测试，验证撤单/改量/收盘时无残余单。

### 2.5 复核确认无问题的关键实现（避免误报）

- **CTP 报价引用序列无冲突**：`TraderCTP.cpp:277` 普通单 `orderref = m_orderRef.fetch_add(1) + 1`；登陆后 `m_orderRef = atoi(MaxOrderRef)`（`:816`）；`quoteInsert`（`:533-538`）`base = m_orderRef.fetch_add(2)`，`bidRef=base+1`、`askRef=base+2`，`QuoteRef` 已由 `makeEntrustID` 的 `fetch_add(1)+1` 单独占用；静态推演（初值 1000：普通 1001；quote 的 QuoteRef=1002，child=1003/1004；下一普通 1005）**无 0、无重叠**，且不假设与 QuoteRef 相邻（与设计一致）。
- **OQM pair 拒单/清理的幂等**：`OptionQuoteManager::onOrderRejected` 对 `pairKey != 0` 走 `pair.rejectPending` + `markQuoteLegTerminal()`，`pair.rejectCounted` 防重复，`finalizePairReject` 只在双腿终态后计一次 `m_numReject`/retry；`clearCancelStuck()`（`OptionQuoteManager.h:316`）同时清 `m_cancelStuck` 与 `m_cancelStuckSince`，不会留下陈旧 stuck 时长。
- **配置真值表安全默认**：`OqmConfigLoader.cpp:63-79` `quoting_mode` 为唯一权威、非法值安全落 `buy_sell`、与旧键冲突时 `quoting_mode` 生效并 WARN；完全无键时 option/future 均为 `buy_sell`（`test_oqm_config_loader` 覆盖，且 `quote` 要求 `max_side_orders==1` 否则 `quoting_config_valid=false` 停新单不 fallback）。
- **CTP quote 撤单不冒充子单 SysID**：`TraderCTP.cpp:605+` `quoteAction` 使用 `QuoteRef+FrontID+SessionID`，仅当私有 `QuoteState` 里有真实 `quoteSysID` 才填；同步 `ReqQuoteAction` 非零返回 `-1` 不吞失败，符合设计 §4.5。`OnErrRtnOrderInsert` 的 OrderRef 回退终结（`:1897+`）亦有测试/生产证据。
- **B18 多到期共享对冲位置更新**：`OptionRisk::setHedgePosition`（`OptionRisk.cpp:169-193`）不再命中首个 code 即 return，而更新全部同名 `HedgeData`；`OptionRisk::update()`（`:208-219`）按 code 去重避免多月份重复计同一期货持仓。
- **doc/脚本配套**：`check_yaml_dupkeys.py` 已在 `wt_restart_option.sh` 杀进程前执行，12-18 部署实测通过；`scripts/check_abi_headers.py` 120 头文件闭包通过。


---

## 三、前后矛盾与规则演进（含是否闭环的判断）

| 主题/提交链 | 变化与矛盾 | 评估 |
|---|---|---|
| **期货 quote 能力反转**：`d612c4ce`(12-09 15:04) → `e732f67d`(12-09 16:29) → `1e2dc955`(12-10 14:04) → `deb6abee`(12-18) | 12-09 定位「期货误入组合报价 API 导致每单必拒字段 15」，随后把「期货恒不可报价」写进 `quoteCapable` 与文档；12-13 设计明确「期货与期权同等支持原生做市报价，不得以非期权拒发期货」，12-18 删除 `quoteCapable`，只用配置 `quoting_mode` 声明 | **有意演进**（最终实现合理）；但**文档/生产注释未同步**：`docs/OPTION_CONFIG_GUIDE.md:199-200` 仍写「期货合约即使设 true 也会被 OrderGateway 拆为普通报单」，`src/WtOptionCore/README.md:449-450` 仍写「期货恒走普通报单」，生产 `config.yaml` future 注释仍写「期货不支持 CTP 组合报价 API」；`quoting_mode` 仅出现在 `src/WtOptionCore/README.md:143`，配置指南/运维手册无说明 — 易误导操作员或重演字段 15 事故 |
| **PnL 基准**：`f78d08a1`(11-20 昨结算) → `cb9f01af`(12-07 用户规则一律 `preClose`) → `1ffdbbfe` A2(12-07 `preClose||preSettle`) → 当前代码 | 最终 `7cdbf2e4` 当前代码回退到 `preClose` 单一基准（无 `preClose` 禁用 tracker） | **规则反复但最终与用户规则一致**；注意无 `preClose` 合约的 PnL 风险盲区：`HftOptionStrategy.cpp:2315-2335` 将此类合约放入 `_pnlDisabledCodes`（持仓对 PnL/风险门贡献恒为 0），但 `:6936` `v.pnlDegraded = !_pnlSeedTimedOut.empty()` **未把 `_pnlDisabledCodes` 计入 UI 降级/告警字段**，仅启动时一条 WARN；建议 UI 增加 `pnlDisabled` 计数并在该状态持续时告警 |
| **Scanner 通用 params 子树**：`3bbe6301`(12-11 00:36 新增) → `a09214aa`(12-11 23:05 定稿撤回选项 A) | 同日先加后删：`ScannerConfig::params`、`ScannerConfigLoader` 任意数值键接受逻辑、`MMScanner` `params["min_edge"]` 全部回退；仅历史分析文档保留旧方案描述 | **同日反复的浪费**，但**最终状态一致**（代码无残留、测试改为未知键拒绝），属于设计未先定稿即落库的过程成本 |
| **QuoteMode 状态位**：`c7f3f2c0`(12-09 18:07 显式化) → `9216519e`(12-10 01:05 恢复 auto) → `7f651216`(12-10 22:07 修复 `enableAll/disableAll` 副作用) | 先加 QuoteMode 后引入“重连/resume 调用 `enableAll()` 覆盖操作员手动 off”的 P0；随后拆成 `resumeActive/suspendActive` 并恢复 `auto` | **自我纠错闭环**（最终代码合理）；但说明 12-09 批次 3 改动时缺少回归测试，约 28 小时内连续两次修补 |
| **PnL 双口径 & 日亏双配置**：`0bf787d5` L3(12-01) / `a048b230`(12-12) / 当前代码 | `QuotePipelineHost::markAndComputePnl`（`QuotePipelineHost.h:204-258`）把全部 UTD + 全部 options 的 `PnlTracker::getCurPnl()` 相加为 `portfolioPnl`（full set）；`checkRiskLimitsEx`（`HftOptionStrategy.cpp:5253-5267`）只遍历 `_positionBook.view()` 的 code 集合得到 `pnlToday`（book set，另加 seed fallback）；`PnlLimit`（`Signals/RiskSignals.cpp:188-196`）用 `portfolioPnl` 可直接 `RiskAction::Panic`，`RiskLimitsEx`（`HftOptionStrategy.cpp:5324-5331`）用 `pnlToday` 仅置 `_limitsBreached`、需 `reducingChannelFailed` 才 panic；自述「book vs full 在 12-01 分叉 ≥44.8k，哪边是真实日亏待对账定论」（`:5272-5275`）；生产配置 `riskLimits.maxLossPerDay=500000` 与 `signals.risk[PnlLimit].max_daily_loss=500000` 两处独立配置，无交叉校验 | **未闭环的历史矛盾**；虽然 12-18 `PnL split` 当前 `book==full`、`diff=0`，但机制仍在；建议统一 PnL 口径或由 ConfigValidator 强制两处一致 + 单一日亏权威 |
| **对冲配置**：`bail_pgn` v3 分级 vs `threshold_delta: 30`；`secondaryHedgeCodes` | 生产配置仍有 `threshold_delta: 30`（`HedgeController.h:116-123` 在 `bail_pgn>0` 时永远用 `bail_threshold_delta=250` 或 1e12，30 是死配置）；`secondaryHedgeCodes` 在 `HftOptionStrategy.cpp:398-406/1714` 解析并 `registerHedgeInstrument`，但：① `OptionExpiryGreeks::addSecondaryHedge`（`OptionExpiryGreeks.h:123`）全模块零调用 → per-expiry Greeks/`totalDelta()` 归属缺失；② 未加入 `_hedgeLegs`，自动对冲决策不覆盖次腿；③ `OptionRisk::update()`（`OptionRisk.cpp:208-219`）按 code 去重统计 `m_hedgeDataList` 到 `m_pfuDelta`，若 `setHedgePosition` 被 `on_position`/`on_trade`（`HftOptionStrategy.cpp:2935/3526`）同步则次腿会计入 `getPortfolioDelta`，但与 per-expiry 口径不一致（roadmap 3.4 已列为待拍板项） | **配置噪声/半接线**；`threshold_delta` 文档已注明 legacy 生效条件（`OPTION_CONFIG_GUIDE.md:274,303`），但生产配置未清理；`secondaryHedgeCodes` 仍属未完成需求/口径分裂风险 |
| **`RiskLimitsEx` 限位告警-only vs `PnlLimit` 直接 panic**：`b8a25192`(12-05) | `RiskLimitsEx` breach 仅置 `_limitsBreached`/风险源告警，需 `reducingChannelFailed` 才 panic；`PnlLimit` 超限立即 `RiskAction::Panic`；两套机制并存且都配 500000 | **设计上分层合理**（v4 panic 设计文档明确），但存在**双真源配置漂移**风险与语义混淆，建议文档/校验器明确两者分工 |
| **提交类型标注与内容不符**：`37d28b2b`(11-20) / `b4c7414f`(11-28) / `c4452105`(12-12) | 标题为 `docs(option)` 的记录提交夹带非文档改动：`37d28b2b` 往 `HftOptionStrategy.cpp` 增加 11 行 HEDGE 拒单 `pushUiAlert`（业务逻辑合理），`b4c7414f` 新增对账脚本，`c4452105` 新增 evidence YAML | 业务改动本身合理，但提交类型/说明与内容不一致，不利于审计与 revert；建议 docs 记录中的代码改动拆成独立 `fix/feat` 提交 |

---

## 四、执行有悖设计初衷的提交/实现

1. **`7cdbf2e4`（12-17）**：提交说明与注释明确区分“主动撤单（reprice/TTL/purge）”与“拒单”，却只在 10 行下的 retry 门加 `!wasCancelPending`，把上方的 `m_quoteStats->onReject` 留在无条件零成交分支 → UI 指标继续把主动撤单算成拒单（见 P0-3）。**典型“局部补丁未同步同函数兄弟路径”**。
2. **`deb6abee`（12-18）**：设计文档 §4.6 要求 `OnRspQuoteAction/OnErrRtnQuoteAction` cancel reject 走撤单恢复、不得只落日志；实际 `TraderAdapter::onTraderError(err, action)` 丢弃 `action`，普通 `buy_sell`（当前生产模式）撤单错误无恢复闭环，且 `TraderCTP` 缺失 `OnErrRtnOrderAction` 覆写；quote 侧 `notifyQuoteCancelError` 仅清 Adapter 的 `cancelInFlight`（且只传 bid 腿），OQM 无即时恢复信号；option `cancel_ack_timeout_ms` 仍默认 2s（future 已配 5s）→ 12-18 夜盘（20:40–12-19 01:05）672 次错误日志/31 次 stuck/19 次冻结（见 P0-2）。
3. **`1574d77e`（11-27）**：L1 门禁本意是封死默认 0.1 锚异常，但采用「最近 15 档较便宜腿 IV 中位数 / ±3% 近 ATM 锚」的**口径错配**（选样窗口与腿选择不同、锚存在滞后；**2026-12-20 更正：两者同源于同一 `OptionGrid` 盘口 IV，原文「不同源」不成立**），造成高偏斜短到期链 `202701` 自锁拒绝；且 `no fallback` 设计下没有 fallback/降级兜底（仅有节流 WARN 与累计计数 `s_l1Reject`，无自动放行、无 UI 暴露）→ 唯一 `enable=true` 月份整夜不报价（见 P0-1）。
4. **`6feded25` + `ce84a8c3`（11-20/11-29）**：热参持久化白名单排除 `command/qmode` 有安全考虑，但 `EXPIRYENABLE` 实际是月份报价开关而非 panic/stop 命令，未纳入可审计的持久化/启动告警，配合 12-18 的 `202701` 门禁导致重启后 48 分钟零报价（见 P1-4）。
5. **`1e2dc955`/`e732f67d`（12-09/10）**：当时将「期货恒不可报价」固化为 `quoteCapable` 能力判断并写入配置注释；12-13 设计证明该“伪能力”与唯一配置真源目标冲突并由 `deb6abee` 删除，但 12-09 写入的文档/配置说明一直未回收，造成当前代码与文档相反（见 P1-2/第三节）。

---

## 五、优化提升空间（按优先级）

### P0（建议尽快处理）
1. **波动率门禁修复（P0-1）**：对齐 ATM 锚与门禁归一化口径（如统一用 ±3% 窗口，或对门禁窗口做 DTE/偏斜感知裁剪，并计入 1 小时 decay 携带点）、增加被拒连续计数告警与恢复试探、`bootstrap reseed` 死区/限频；为 `202701` 高偏斜场景补回放/单测（当前 `test_enhancements.cpp:2646-2658` `test_volfit_l1_dataset_gate` 只把合成点乘 2.2 测已拒绝，未覆盖真实高偏斜期限结构的“合理数据被误拒”）。
2. **CTP 撤单错误闭环 + option 超时（P0-2）**：`onTraderError(err, action)` 按 action 路由到 OQM/Pair 恢复；识别“已全成交/已撤销不能再撤”类错误为终态/可重试；option `cancel_ack_timeout_ms` 对齐 5000ms（或按品种配置）；`makeOrderInfo` CancelRejected 分类对齐 `OnRtnQuote`；补 mock 测试。
3. **提交已完成的 12-19 工作区修复（P0-3/P1-1）**：`onReject` 统计口径修复 + `oqm_counters` 原子覆盖 + 回归测试；避免长期停留在本地未提交状态。

### P1（近期迭代）
4. **文档/配置真源同步（P1-2/第三节）**：在 `docs/OPTION_CONFIG_GUIDE.md`、`docs/OPTION_OPS_MANUAL.md` 增补 `quoting_mode` 真值表与旧键迁移规则；修正“期货恒走普通报单/不支持组合报价 API”的过时表述与生产 config 注释；清理 `threshold_delta: 30` 死配置或明确标注 legacy；说明 `EXPIRYENABLE` 非持久行为。
5. **风险配置与口径收敛**：`riskLimits.maxLossPerDay` 与 `PnlLimit.max_daily_loss` 做 ConfigValidator 一致性校验或单一来源；继续对账 `pnlToday`（book） vs `portfolioPnl`（full）差异，形成统一日亏口径；明确 `getPortfolioDelta`/`totalDelta` 与 `secondaryHedgeCodes` 归属（roadmap 3.4）；把 `_pnlDisabledCodes` 纳入 UI 降级计数/告警（当前 `HftOptionStrategy.cpp:6936` 仅看 `_pnlSeedTimedOut`）。
6. **TraderEsunny 集成治理（P1-3）**：决定并提交顶层 CMake/ParserEsunny/tdtraders.yaml 的处置（或文档声明为未启用插件），确保干净 HEAD 构建行为可预期；Esunny `quote` 生产门禁继续保持禁用直到 Reference/OrderId/Match 实测。
7. **`EXPIRYENABLE` 运维安全（P1-4）**：启动/周期检测“所有 expiry 均未报价或 curvesReady=false 持续 >30s”并 pushUiAlert；建议在 config 中固化需要做市的月份 `enable: true` 或 UI 明示热开关重启失效。
8. **`PnL UNRECONCILED` 误报治理（P1-5）**：按交易时段/交易日历判定 downtime suspect，仅对盘中重启或跨交易时段停机告警；保留 checkpoint/对账逻辑。

### P2（工程效率/可靠性提升）
9. **`HftOptionStrategy.cpp`（HEAD 7,175 行，工作区 7,176 行）继续拆分**：§3.1 已抽出 5 个组件但仍过大（`buildUiSnapshot`、`submitAsyncVolFit`、`checkRiskLimitsEx`、on_tick 管线等）；建议继续拆出 `VolFitCoordinator`、`RiskPipeline`、`SnapshotPublisher` 等，降低修改冲突与回放 ABI 风险；同步清理 `buildChannelRecoveryHooks`（`:3729`，带 `_oqmCountersRestored` 一次性门）与 `buildSessionHooks`（`:4132`，session_begin 重置后恢复、无门）两套同名 `restoreOqmCounters` 的语义差异（功能上可解释，但易误改）。
10. **测试体系升级**：`WtOptionCore/tests` 30 个测试均是自研 `ASSERT_TRUE/ASSERT_EQ`（失败不打印实际值、首错 `exit(1)`），且 `test_ema_slope_calibration`、`test_replay_benchmark` 已建目标但未 `add_test`；建议迁移 GoogleTest（或至少增强断言输出与汇总失败数），并把所有测试纳入 CTest；补充 `TraderEsunny` 测试到统一 ctest 入口。
11. **`MarketFreshTimeoutMs=8000`**：12-18 夜盘（20:40–12-19 01:05）日志中 `Market data stale` 38 次、`CTG purge mode ON (market-stale)` 38 次（SimNow 夜盘 `cu.2701` tick 间隔偶超 8s，最大 100 批次心跳间隔 98s），频繁 cancel-only 增加撤单流量和 stuck 概率；建议按品种/时段自适应（如 12–15s 或基于活跃度/行情心跳），并对 purge 次数与恢复时间做可观测统计。**（2026-12-20 远程复核：38 / 38 逐字命中，事件落在 `om_recovery` 日志而非 `om_quote`；代码默认值为 3000（`OptionConfigLoader.h:29`），生产显式配 8000（服务器 `config.yaml:325`）。）**
12. **回放/格式化/死代码治理**：结合 `docs/review/CODING_STYLE_REVIEW_2026-12-19.md`，优先清理 `WtOptionCore`/`TraderCTP`/`TraderEsunny` 中已被当前代码直接替代的注释代码（如 `TraderCTP` 旧 `triggerQuery`、`TraderEsunny` CTP 遗留声明、`WtCore` `isStdFutHotCode` 旧块），保留公式文档类注释；同时修正 `OptionValues.h` 的 `m_stkfwd` 注释块、`docs` 中旧配置描述。
13. **quote 模式统计/对账口径补齐**：`QuoteStats` 区分 leg 与 physical request，修正 `executeCancelSweep` 对 Registry 的依赖；同步修正 `OrderGateway.h:160` 注释中“missing resolver must never route a futures contract into quote API”（与新语义冲突），并清理 `OrderGateway` 内残留的“futures split legs”旧表述。
14. **多 ID 拆单验证**：确认 `stra_buy/stra_sell` 是否可能返回多个 ID；如可能，OQM 需跟踪全量 ID 而非仅首 ID，并补拆单回归测试（对应 P1-7）。

---

## 六、合理且值得肯定的提交/工作流（正面清单）

以下提交经源码/逻辑复核，业务逻辑合理、修复有据、测试/回放验证充分：
- **11-19 ~ 11-23 基础重构**：`05464458`（对冲架构/PositionGuard/状态机）、`a071c487`（GVV 拟合质量与 UI）、`446cb095`（TradingState 仲裁层与 GetFlat）、`8fc00a3d`（撤单/报单计数按交易日持久化）、`d4b6ffcb`（BatchQuoteValidator）、`97784f76`（订单来源 tag 归因）、`4e8b2b9f`（当日开仓限额/撤单分级）、`6feded25`（热参持久化/告警推送）、`95b190f2`（分析复盘四件套）、`1a6f6edb`（per-expiry GVV/teenie 审计/五档深度/引擎回放）、`e6236a43`/`835fb4d4`/`3a2daa66`/`068ea572` 等。
- **11-27 ~ 12-05 曲线/配置/信号/架构**：
  - `b4ecd6c7`（做市义务合规与运行加固）、`33cd62ea`/`ce84a8c3`/`4eebe6dc`（热参数批次 1–3，含 EXPIRYENABLE 重推修复与 PARAMRESET/审计）、`7b224863`/`0bf787d5`（11-30/12-01 压测与复核修复：发送即计数、presumed-dead 生命周期、拒绝风暴抑制、对冲 in-flight 超时、tick 对齐、TTL 闸、Counters 恢复挂点等）；
  - `94e950bc`/`1d2958a5`/`ad0fc57d`（sweep/TTL 多层挂单、多源合并保护、E1 居中报价与安全诊断）、`ac09ab9f`/`d2066905`/`8890a70c`（alpha 显式模式、信号量纲/warmup、状态机跨日修复、DirectionPredictor）、`abb7055b`（336 处日志拆 7 子系统）、`913a7f05`（OrderJournal + unknown-live 对账）、`a50c1492`（ABI 公共头哈希 + 测试启动自检）、`e052bdaa`/`2424ca90`/`5a48895b`（per-time 归一、配置校验扩面、UI 可见性面板）、`da308777`…`8cb1a20e`（§3.1 组件分解：ParamRegistry/ChannelRecoveryController/HedgeController/SignalHost/QuotePipelineHost）、`a8634e5e`/`89f54bec`/`c7866e48`（HedgeExecuteUnit 工厂/Twap/MinImpact）、`afbc2849`/`e317dfed`/`c2799b5a`（PnL/GARCH checkpoint 与柜台交叉校验）、`2258e494`/`c95ebd7c`/`0e5be660`（markout/校准评估/标定）、`b8a25192`（IRiskSource 告警语义）、`94b49312`（ListedStrikeFinder 泛化）。
- **12-07 ~ 12-13 事故修复与治理**：
  - `d2efaf87`/`ef871618`/`57bbfba1`（12-07 panic 三缺陷 + D1 二层 + D2 标记守卫）、`d7e1923d`/`977ce90f`/`b975eaaa`（expiry 显式底层/hedgeCode/懒创建 reject）、`1ffdbbfe`/`cb9f01af`（fallback 审计 A1–A6 + PnL preClose 规则）、`cde56c0b`（交易日历统一）、`d8d12ae0`（闭市重连落 SessionStopped）、`e90aba74`（CANCELALL 覆盖期货腿）、`0d12e372`/`97d46e08`/`e293f8af`（resume 闩锁、max_pos_fut 接线、停机撤单缺口）、`d4559894`（会话进入管线/hedge 生命周期）、`d612c4ce`/`e732f67d`/`c7f3f2c0`/`7f651216`（OQM 重接线/gateway 路由下沉/QuoteMode 显式化/边界不覆盖 QuoteMode）、`9216519e`/`1e2dc955`（qmode auto/futures 安全缺省）、`7f651216`（YAML 重复键校验）、`a048b230`/`ad433b36`/`8ad96d81`（P0/P1 修复、信号健康层、S0-4/S0-9、AEP inline 门禁）。
  - 12-10–12-16 配置体系 Phase A/B/C 与 T1.x–T8.x 系列（`dda468ec`、`a2818fc9`、`b282d96b`、`795f5f05`、`937d6a64`、`b4608e3a`、`3bbe6301`、`0cffcdaf`、`405aef50`、`76ee6a9b`、`2422ffd9`、`e2ea036e`、`94d7090b`、`3654236c`、`8c9e72cd`、`a3c791ce`、`f69e0bb1`、`a9f00ef0`、`11502efe`、`55bb1389`、`c24bcab6`、`008492fb`、`6a0b641d`、`0d1c5d96`、`ff5b067c`、`512751c9`、`61b43e68`、定稿 6 项 `a0c67d9c`/`9321e245`/`16e6e120`/`a09214aa`/`6e5ba7da`/`6a84042f`/`5a848895`、`b653755a`/`7157fec6`/`fb4c4cf6` 等）：大部分是渐进收敛与缺陷修复，方向与测试/回放证据充分。
- **12-17 ~ 12-18**：`7cdbf2e4`（P0 PnL seed 假成功修复、PositionGuard provisional/cancel-only，除 P0-3 统计漏项外核心修复合理且测试充分）、`098f0c1c`（syncPositions 同步 OptionRiskData/对冲腿 + 组合 delta 展示口径，合理）、`16396739`（OQM 冻结可观测性 + risk 字段层级修正，合理且保留 fail-safe 不自动解冻）、`deb6abee`（quote/buy_sell 双模式实现整体与设计一致、覆盖配置真值表/pair 生命周期/CTP 引用/Esunny 状态机，且生产保持 buy_sell 灰度门禁，合理；但存在 P0-2/P1-2/P1-3 及文档同步缺口）。

---

## 七、结论与整改优先级

1. **先修 P0**：
   - 波动率门禁（`202701` 整夜被拒）；
   - CTP 撤单错误闭环 + option `cancel_ack_timeout_ms` 5s 对齐；
   - 将 12-19 工作区已完成的 `onReject` 统计口径 + `oqm_counters` 原子写修复提交并跑全量回归。
2. **再闭环 P1**：
   - 文档/配置同步（`quoting_mode`、期货 quote 能力、生产配置注释、`EXPIRYENABLE`/`threshold_delta`）；
   - 日亏双配置/双 PnL 口径与 `secondaryHedgeCodes` 设计拍板；
   - `TraderEsunny` 顶层构建集成与干净检出验证；
   - 定时重启 `PnL UNRECONCILED` 误报治理与“全月无报价”告警。
3. **持续优化 P2**：拆分 `HftOptionStrategy.cpp`、测试迁 GoogleTest/补齐 CTest、`marketFreshTimeoutMs` 自适应、注释死代码清理与回放/黄金基线防回归。
4. **灰度纪律**：生产继续维持 `buy_sell`；`quote` 模式在目标柜台/交易所/品种完成 `WtQuoteProbe` 实测（CTP 显式 Bid/AskOrderRef 回带、首回报前撤单、QuoteRef 撤单、CancelRejected 分类、SHFE 做市义务/撤单口径）前不得开启；Esunny 继续禁用 `quote` 直到 Reference/OrderId/Match 映射实测通过。

---

## 八、仍待补充的验证与数据

1. **quote 模式生产实测证据尚缺**：当前生产仍是 `buy_sell`，报告中的 quote 结论来自源码、单测（`test_order_gateway`/`test_quote_pair_lifecycle`/`test_esunny_quote_state`）和设计文档；`WtQuoteProbe` 的目标柜台/交易所/品种实测（CTP 显式 `BidOrderRef/AskOrderRef` 回带、首回报前撤单、`QuoteRef` 撤单、`CancelRejected` 分类、SHFE cu 期权/期货义务与撤单口径）仍待补齐后才能启用 `quote`。
2. **`202701` 门禁修复需要真实/回放数据验证**：建议用 12-18 的 `OPT`/IV 数据构造高偏斜短到期单测/回放（当前 `test_enhancements.cpp:2646-2658` 仅测试合成 ×2.2 拒绝路径），验证新统计口径下 `202701` 能恢复 `curvesReady` 且仍拒绝对默认 0.1 锚爆炸。
3. **TraderEsunny 实测门禁**：`Reference`/`OrderId`/`Match` 归属只有单元测试，生产未部署；仍需柜台实测后方可从 `buy_sell` 切 `quote`，且干净构建的顶层 CMake/配置模板需要收口。
4. **CTP 撤单数据扩展**：12-18 统计来自 SimNow 日志；需要真实柜台/生产时段的 `OnRspOrderAction` vs `OnErrRtnOrderAction` 错误码分布、撤单延迟分位数，确认错误分类/超时参数是否需按柜台区分。
5. **PnL 双口径长期对账**：12-18 `PnL split` 仅观察到 `book==full diff=0`；需跨多个交易日、多到期/多对冲腿场景持续核对 `pnlToday` vs `portfolioPnl` 与 `book` 集合一致性，作为统一口径的依据。
6. **未决业务设计**：`secondaryHedgeCodes` 是接线到 `OptionExpiryGreeks::addSecondaryHedge` 还是删除配置键并 WARN；`threshold_delta: 30` 是清理还是保留 legacy 模板；`202702` 是否在配置中固化 `enable:true` 或纳入 `EXPIRYENABLE` 持久化策略——均需业务/运维拍板。
7. **本次审查边界**：未对 12-19 生产新增重启（日志 16:44/20:40）做二进制版本与变更核对（不在 2026-11-19~12-18 提交窗口内）；UI/TypeScript/Python/Shell 风格与运行细节仍见 `docs/review/CODING_STYLE_REVIEW_2026-12-19.md`。
8. **2026-12-20 远程只读核验后仍未闭合的 4 项**：① UI 快照 `rejects=3176==cancels` / `cancelRatio≈98.5%` 未落盘（日志仅有日盘汇总 `cancels=24506 rejects=24506`，相等关系成立但具体数值不可核）；② `check_abi_headers.py`「120 头文件闭包通过」在 `dist/monitor/logs` 无痕迹（脚本本体存在于 `dist/monitor/`）；③「cu2702 **6 个**合约延迟 24–36 秒」仅逐条核到样例 `otp.simnow.1520248042`（22:21:32 → 22:21:59 ≈27s），合约数未逐一枚举；④ 原文 reseed 数值对 `0.1949 -> 0.1943` 未逐字命中，实测为同量级小步长（23:54:40 `0.1947 -> 0.1940`、23:55:41 `0.1940 -> 0.1938`）。

---

## 附录：最近一个月触及 `src/WtOptionCore` 的非文档提交全量清单（176 条）

> 说明：以下按时间倒序列出全部非 docs 标题提交（176 条；文档标题类 114 个提交未列，其中 3 个含非 md 改动见文首）；每条均在正文按主题归类审查。

- 2026-12-18 | `deb6abee` | feat(option): 实现quote/buy_sell双模式与原生报价安全闭环
- 2026-12-17 | `16396739` | feat(option): 增强OQM撤单冻结可观测性并修正风控字段层级
- 2026-12-17 | `098f0c1c` | fix(option): 同步期权风险持仓并修正组合delta展示口径
- 2026-12-17 | `7cdbf2e4` | fix(option): 修复PnL种子门阀失明与持仓守卫误禁并加固风控降级
- 2026-12-13 | `8ad96d81` | fix(option): 加固 S0-4 残腿平仓与 S0-9 重试闩，补 aepInline 硬门禁与受控生产模板
- 2026-12-12 | `a048b230` | feat(option): 落地工作区两条并行改动流（P0/P1 修复 + 信号作用域/健康层）与 N1–N4 主体
- 2026-12-12 | `ad433b36` | fix(option): S0-9 静止批次维护通道 + S0-4 组合单残腿平仓; AEP 回测内联模式
- 2026-12-12 | `fb4c4cf6` | fix(Recovery): clearPositionBook 时重置快照标志, 防止清簿前旧快照误放行SWEEP
- 2026-12-12 | `7157fec6` | fix(Recovery): 独立小修 SWEEP门控等待柜台持仓快照突发静默
- 2026-12-12 | `b653755a` | fix(ConfigValidator): 补登root白名单缺失的analysis段(T9.4补全发现)
- 2026-12-11 | `5a848895` | fix(OptionGrid): 定稿附带小修 riskFreeRateCurve刷新缺口
- 2026-12-11 | `6a84042f` | feat(LinearCombo): 定稿落地6 vol_change_bps真实现收益率波动率差
- 2026-12-11 | `6e5ba7da` | feat(PnlCheckpoint): 定稿落地5 停机成交显式告警+日亏限额可信度标注
- 2026-12-11 | `a09214aa` | refactor(Scanners): 定稿落地4 撤回Scanner通用params子树(选项A)
- 2026-12-11 | `16e6e120` | chore(ComponentSchemas): 定稿落地3 OQM option/future键集定稿(right_flag出schema)
- 2026-12-11 | `9321e245` | feat(ComponentSchemas): 定稿落地2 riskFilter option/future 键集拆分
- 2026-12-11 | `a0c67d9c` | chore(ComponentSchemas): 定稿落地1 D5清理+teenie过时注释更正
- 2026-12-11 | `f69e0bb1` | fix(OrderGateway): 第2轮复核修正——T3.5整向量批量上报+T5.5跨日清零
- 2026-12-11 | `512751c9` | test(Predictor): T4.7 linear_model≡linear_combo 逐tick等价测试
- 2026-12-11 | `ff5b067c` | test(HedgeController): T8.4 buildHedgeCtx分配/延迟测量
- 2026-12-11 | `0d1c5d96` | refactor(QuotePipelineHost): T8.1 删除6个无语义透传lambda包装
- 2026-12-11 | `6a0b641d` | feat(PnlTracker): T5.5 checkpoint/柜台交叉校验补全 + T8.5 ParamRegistry加固
- 2026-12-11 | `d33cac61` | feat(ABI): T7.1/T7.2 公共头全量纳入ABI hash+传递闭包防陈旧检查
- 2026-12-11 | `75143f6c` | feat(UI): T6.1/T6.3 predictor状态展示+dirPred校准指标
- 2026-12-11 | `c24bcab6` | fix(PnlTracker): T5.2 FIFO restore 重建ledger, 消除虚拟反向lot
- 2026-12-11 | `008492fb` | fix(OrderJournal): T5.4 每事件flush+对账可信度标记
- 2026-12-11 | `55bb1389` | fix(PnlCheckpoint): T5.1 原子写+known-good回退
- 2026-12-11 | `11502efe` | feat(LinearModel): T4.4 linear_model严格校验
- 2026-12-11 | `a9f00ef0` | feat(SignalHost): T4.1 predictor init失败不再吞掉+T4.5模型artifact指纹
- 2026-12-11 | `8c9e72cd` | fix(OqmConfigLoader): T3.3 quote_style安全缺省+空节点futures安全默认
- 2026-12-11 | `a3c791ce` | fix(OrderGateway): T3.5 gateway内部拆腿多ID不再丢失
- 2026-12-11 | `3654236c` | feat(HftOptionStrategy): T2.5 嵌套pricer子树成为热参基线唯一权威
- 2026-12-11 | `94d7090b` | fix(StrategyComposer): T2.1/T2.2/T2.4 恢复gamma expiry配置下发+自包含子树+对冲fail-safe
- 2026-12-11 | `e2ea036e` | feat(Signals): T1.8/T1.9 D6 补 ForwardSpread params schema+注册表盘点测试
- 2026-12-11 | `2422ffd9` | refactor(ComponentSchemas): T1.7 D5 GARCH键作用域到GarchScanner专属schema
- 2026-12-11 | `76ee6a9b` | feat(PricerConfigLoader): T1.5 D3 补齐 schema认可但未读取的键
- 2026-12-11 | `405aef50` | feat(ConfigValidator): T1.3/T1.4/T1.6 D1/D2/D4 schema治理
- 2026-12-11 | `20e127c5` | feat(ConfigValidator): T1.1 结构化校验结果+strict启动门禁+告警独立输出
- 2026-12-11 | `538c717b` | chore(option): 修复清单 Phase 0 基线固化
- 2026-12-11 | `0cffcdaf` | feat(option): Step4 OQM解析抽纯函数+UI生效组件回显+启动诊断汇总
- 2026-12-11 | `3bbe6301` | feat(option): Step3 一体化独立预测模型linear_model+Scanner params子树
- 2026-12-11 | `b4608e3a` | refactor(option): Step2 策略句柄收敛为PricerBundle+gamma接线入Composer+Fitter配置内聚
- 2026-12-11 | `937d6a64` | refactor(option): Step1 配置校验单权威化——ComponentSchemas统一键表
- 2026-12-10 | `795f5f05` | feat(option): 可扩展DirectionPredictor注册表+linear_combo多因子预测模型+自查收尾
- 2026-12-10 | `b282d96b` | refactor(option): Phase C Scanner/Signal自描述装配+Composer统一
- 2026-12-10 | `a2818fc9` | refactor(option): Phase B 窄能力接口+实例级ComponentCatalog+StrategyComposer
- 2026-12-10 | `dda468ec` | refactor(option): Phase A 配置解析归组件+ExpiryParams/CompositeHotParams批量推送
- 2026-12-10 | `7f651216` | fix(option): 深度复核整改——恢复/会话边界不覆盖QuoteMode(P0)+YAML重复键校验+TOTAL sticky
- 2026-12-10 | `10c0b94b` | fix(option): purge模式——撤单通道与行情解耦(C修复)
- 2026-12-10 | `1e2dc955` | fix(option): futures OQM安全缺省(buy_sell/quote_api=false)+生效配置dump
- 2026-12-10 | `4b7e1995` | fix(option): session resume加channel gate——通道断时不得洗白为Normal
- 2026-12-10 | `9216519e` | feat(option): qmode auto 控制恢复(五层放行+UI按钮)
- 2026-12-09 | `a60e92e2` | fix(option): sprd实盘挂点迁移+fills时间域统一(wall epoch)
- 2026-12-09 | `91c3171b` | fix(option): CompositeOptionPricer补getATMVolSprd转发——BOARD sprd空值根因
- 2026-12-09 | `011170d8` | feat(option): sprd实盘计算路径移植(源OptionPricer.cc:95-110)
- 2026-12-09 | `48537dd2` | feat(option): futures QuoteMode UI控制(FUTQMODE) + Trades左右布局/时间序
- 2026-12-09 | `c7f3f2c0` | feat(option): QuoteMode状态位显式化(批次3)+探针移除
- 2026-12-09 | `e732f67d` | refactor(option): OQM发送与创建解耦——style/venue路由下沉OrderGateway(发送时解析)
- 2026-12-09 | `d612c4ce` | fix(option): OQM send回调重接线——期货报价走组合报价API的真根因
- 2026-12-09 | `d4559894` | feat(option): 会话进入管线——激活静默门控+hedge模块显式生命周期
- 2026-12-09 | `d6551a9f` | fix(WtOptionCore): PnlTracker幽灵持仓三连修——re-arm误触发+stash不擦除+cross-check只告警
- 2026-12-08 | `e293f8af` | fix(option): session stop撤单两处缺口——期权staging缺disabled分支+guard禁用吞cancel_only
- 2026-12-08 | `97d46e08` | fix(option): erc.max_pos_fut接线——期货腿报价功能首次真正可用+空单注册守卫+移除FUTQUOTE探针
- 2026-12-08 | `0d12e372` | fix+probe(option): UI RESUME命令补闩锁清除+期货报价决策探针(临时)+CTP拒单字段dump(临时)
- 2026-12-08 | `e90aba74` | fix(option): 操作员CANCELALL覆盖期货腿+兜底exchange-wide sweep
- 2026-12-07 | `d8d12ae0` | fix(option): 观察2修复——闭市区间通道重连落SessionStopped而非Recovering
- 2026-12-07 | `cde56c0b` | feat(option): 交易日历统一——holidays过期/缺失可观测+bdays对照日志
- 2026-12-07 | `cb9f01af` | fix(option): A2按用户规则修订——PnL基准一律preClose,无preClose则PnlTracker不工作
- 2026-12-07 | `1ffdbbfe` | fix(option): fallback审计A1/A2/A3/A4/A5/A6修复——消除静默回退与静默no-op
- 2026-12-07 | `b975eaaa` | refactor(option): expiry underlying 显式化设计——配置必填fail-fast+hedgeCode默认+发现月份派生+懒创建reject
- 2026-12-07 | `977ce90f` | fix(option): hedgeCode即月份自身期货——空underlyingCode月不再混入全局cu2612价格
- 2026-12-07 | `57bbfba1` | fix(option): D2标记守卫fail-closed——fwd=0热启动窗口回退basis参照,无参照冻结标记
- 2026-12-07 | `d7e1923d` | fix(option): 未配置期权月份派生自身月份期货hedge——替代全局underlying回退
- 2026-12-07 | `b8e374d7` | fix(option): hotcmd_resume清除PnlLimit会话闩锁+pricer blackout定时器
- 2026-12-07 | `ef871618` | fix(option): D1第二层——OTD懒创建致checkpoint恢复无对象可恢复+落种窗口精确化
- 2026-12-07 | `d2efaf87` | fix(option): 12-07 panic误触发三缺陷修复——D1 checkpoint恢复钩序/D2 stray报价标记守卫/D3落种窗口风控评估抑制
- 2026-12-05 | `ab3aa813` | fix(option): 回测复查抓两真bug——finder点分格式解析+checkpoint目录静默失败
- 2026-12-05 | `b8a25192` | feat(option): §1.3 IRiskSource注册链——限位告警-only语义(用户拍板2026-12-05)
- 2026-12-05 | `6edd5028` | feat(option): §2.10落点A——TelemetryBus统一序号域(五出口水位)
- 2026-12-05 | `4b5677a9` | feat(option): P3实盘对账——PositionGuard持仓分叉告警接UI通道
- 2026-12-05 | `94b49312` | feat(option): P3跨市场行权价finder泛化——ListedStrikeFinder数据驱动网格
- 2026-12-05 | `c7866e48` | feat(option): §1.2后续——min_impact/expiry_flatten ExecuteUnit+HedgeContext上下文
- 2026-12-05 | `e317dfed` | feat(option): §2.3后续——PnL checkpoint与柜台快照交叉校验
- 2026-12-05 | `0e5be660` | feat(option): §2.7后续——ema_slope参数grid回放标定(AtmSig灰度前置专项)
- 2026-12-05 | `2258e494` | feat(option): §1.5 MM保真指标——markout(adverse selection)+fill quality旁挂组件
- 2026-12-05 | `c95ebd7c` | feat(option): §2.7 alpha标定闭环——DirectionPredictor校准评估器(AtmSig灰度前置)
- 2026-12-05 | `c2799b5a` | feat(option): §2.3后续——GARCH-lite状态checkpoint(vol锚免冷启动)
- 2026-12-05 | `afbc2849` | feat(option): §2.3 PnL状态checkpoint——日内已实现PnL跨重启保留
- 2026-12-05 | `89f54bec` | feat(option): §1.2后续——TwapHedgeExecuteUnit(时间切片对冲算法)
- 2026-12-05 | `ebaf8550` | feat(option): SLOW/Stress出热路径——underlying-driven SLOW调度(选项a,默认关)
- 2026-12-05 | `c0b04583` | feat(ui): §2.10 TelemetryBus事件域QoS——eventSeq单调序号+间隙检测
- 2026-12-05 | `a8634e5e` | feat(option): §1.2 HedgeExecuteUnit工厂化——可插拔对冲执行算法接口
- 2026-12-05 | `8cb1a20e` | refactor(option): §3.1分解步5l——杂项管线任务迁入(步5小块收尾)
- 2026-12-05 | `be83ef19` | refactor(option): §3.1分解步5k——GARCH blend迁入QuotePipelineHost
- 2026-12-05 | `9bccaa8e` | refactor(option): §3.1分解步5j——风险检查编排迁入QuotePipelineHost
- 2026-12-05 | `02f3a35d` | refactor(option): §3.1分解步5i——position同步块迁入QuotePipelineHost
- 2026-12-05 | `0af879db` | refactor(option): §3.1分解步5h——market freshness门迁入QuotePipelineHost
- 2026-12-05 | `1a568a2e` | refactor(option): §3.1分解步5g——computeValues编排迁入QuotePipelineHost
- 2026-12-05 | `d3b71e9b` | refactor(option): §3.1分解步5f——恐慌传播块迁入QuotePipelineHost
- 2026-12-05 | `1b69222d` | refactor(option): §3.1分解步5e——PnL链诊断+PnlLimit喂入迁入QuotePipelineHost
- 2026-12-05 | `f34e0975` | refactor(option): §3.1分解步5d——PnL/marking融合循环迁入QuotePipelineHost
- 2026-12-05 | `7e393381` | refactor(option): §3.1分解步5c——qstream记录块迁入QuotePipelineHost
- 2026-12-05 | `e8d9f837` | refactor(option): §3.1分解步5b——analysis记录块迁入QuotePipelineHost
- 2026-12-05 | `073d76bd` | refactor(option): §3.1分解步5a——QuotePipelineHost建立+combo超时管理迁入
- 2026-12-05 | `c2270985` | refactor(option): §3.1分解步4——SignalHost抽取(信号/预测器宿主)
- 2026-12-05 | `f059b612` | refactor(option): §3.1分解步3——HedgeController抽取(对冲编排)
- 2026-12-05 | `f352bb18` | refactor(option): §3.1分解步2b——session begin/end处理器迁入ChannelRecoveryController
- 2026-12-05 | `f26f49e5` | refactor(option): §3.1分解步2a——ChannelRecoveryController抽取(channel回调)
- 2026-12-05 | `5a947931` | refactor(option): §3.1分解步1d——setHotParam路由迁入组件(步1收尾)
- 2026-12-05 | `b526ec9d` | refactor(option): §3.1分解步1c——ParamRegistry引擎(审计+PARAMRESET)迁入
- 2026-12-05 | `db00aaad` | refactor(option): §3.1分解步1b——ParamRegistry持久化迁入组件
- 2026-12-05 | `da308777` | refactor(option): §3.1分解步1a——ParamRegistry组件抽取(存储+查找)
- 2026-12-05 | `a50c1492` | feat(option): P2/§2.8 插件ABI版本戳——公共头哈希+测试启动自检
- 2026-12-05 | `5a48895b` | feat(ui): P1/UI-1 可见性面板——severity/PositionGuard/reconcile/curvesReady
- 2026-12-05 | `c9c4a12d` | fix(replay): 重建golden基线(去racy BLOCKED行)——基线文件拷回git仓库
- 2026-12-05 | `e052bdaa` | feat(option): P1/§2.4 信号per-time归一选项——解kappa print率耦合
- 2026-12-05 | `1351567f` | fix(replay): golden MarketReadiness族确定性修复+重建基线
- 2026-12-05 | `913a7f05` | feat(option): P0-3 订单对账 journal——jsonl 生命周期留痕+启动 unknown-live 对账
- 2026-12-05 | `abb7055b` | refactor(option): P0-2 日志动态分类——336处单category拆7个子系统
- 2026-12-05 | `2424ca90` | feat(option): P0-4 配置校验扩面——alpha/predictor schema+signals逐类型参数白名单
- 2026-12-05 | `c4187a3d` | fix(option): golden门禁修复——B4跨午夜stale-skip+回测退出前排空策略队列
- 2026-12-04 | `d2066905` | fix(option): P0-1 alpha灰度前置三件套+状态机跨日恢复修复
- 2026-12-04 | `8890a70c` | feat(option): P3 DirectionPredictor 模型层接入 AtmSig 预测链
- 2026-12-04 | `ac09ab9f` | feat(option): alpha 架构显式模式与信号分维重构 (P1+P2)
- 2026-12-04 | `94e950bc` | fix(option): 修复 sweep/TTL 导致的多层挂单与停机遗留订单
- 2026-12-03 | `1d2958a5` | fix(option): 补齐多源合并交叉保护与诊断边界
- 2026-12-03 | `ad0fc57d` | feat(option): E1 居中报价结构与全链路安全诊断
- 2026-12-03 | `d3ff5779` | fix(option): qmode=on delta 带生效 + alpha shift 钳制防价差爆炸
- 2026-12-03 | `1a6df290` | fix(option): 持仓合约 PnL 标记移出 marketFresh 闸门（③ 收尾）
- 2026-12-02 | `63b086a4` | fix(option): PnL split 诊断增强——seededNonzero/期货腿闸门分量观测
- 2026-12-02 | `ae17f7d2` | fix(option): UI 复核修复——expiry echo 补 7 字段 + PnlTracker 播种改快照源
- 2026-12-01 | `0bf787d5` | fix(option): 12-01 复核修复批次——L1 tick 对齐/L2 TTL 闸+恢复挂点/L3 PnL 双口径/L4 白名单
- 2026-12-01 | `7b224863` | fix(option): 11-30 压测修复批次——撤单治理/清簿归因/流量隔离/对冲健壮性/PnL 链路
- 2026-11-29 | `4eebe6dc` | feat(option): 热参数批次3——PARAMRESET + hot_params.json v2 审计 + param_ranges + UI 护栏（hot-params-alignment-plan §C2/C3/C4/§D-3/§E）
- 2026-11-29 | `ce84a8c3` | feat(option): 热参数批次2——EXPIRYENABLE 重推修复(P0-1) + per-expiry 参数补齐 + sprd_fut 配置化（hot-params-alignment-plan §A/§B2）
- 2026-11-29 | `33cd62ea` | feat(option): 热参数批次1——sprd_fwd 量纲修复 + C1 量纲护栏（hot-params-alignment-plan §B/§C）
- 2026-11-28 | `b4ecd6c7` | feat(option): 做市义务合规与运行加固（11-27 批次）
- 2026-11-27 | `1574d77e` | feat(option): 曲线选择按配置收敛——L1 数据门控/权重语义/动态就绪，移除 fallback 与 constant
- 2026-11-23 | `e0ca4968` | fix(option): config sprd_* 接入 pricer + EXPIRYENABLE 重放热值优先；参数面板合一格
- 2026-11-23 | `272fa7a0` | feat(option): ParamRegistry 统一热参注册表 + schema 下发 + 审计 + UI 回显
- 2026-11-23 | `92eb094e` | feat(option): 逐月 targ_*/sprd_* 热调 + UI 面板按 quantbox 语义重构
- 2026-11-23 | `efcdc86d` | feat(option): sticky_base/improve_retreat_ratio/trade_shock_ticks 接通热调
- 2026-11-23 | `f5f18907` | fix(option): 热参数持久化白名单对齐 + EXPIRYENABLE 不再覆盖 volcurve_weight
- 2026-11-22 | `4f871503` | feat(option): volcurve_weight 热调 + GVV alpha 区间透传
- 2026-11-22 | `97a997a9` | feat(option): 快照新增 pfDelta/undDelta，bd/ad 改发 beyond-best
- 2026-11-21 | `df4b2022` | fix(ui): expiry_enable 翻译分支历史丢失恢复 + ConfirmButton 对比度修复
- 2026-11-21 | `70216a12` | feat(ui): 语义分层定稿 + 期货腿独立组件 + 布局再优化
- 2026-11-21 | `4d328fe9` | feat(ui): quoting/qmode 语义收敛 + 期货腿市场与做市挂单入 BOARD
- 2026-11-21 | `3fd9b057` | fix(option): CommandBus args 语义修正——dispatch 传全 tokens（args[0]=verb），新命令参数下标 +1
- 2026-11-21 | `8491f7e2` | feat(option): per-expiry qmode 热控 + cancel_all 通道 fence 可见化
- 2026-11-21 | `f79f490e` | fix(option): RESUME 恢复修复（仲裁 hotcmd 放行不可达）+ per-expiry 报价热开关 + REJECT-ONLY 进入撤双边
- 2026-11-21 | `474ad92d` | fix(option): MM 报价 tag 断链修复 + readonly 切可操作 + pnl 口径标注
- 2026-11-20 | `168c34f3` | fix(option): 补提交 _hedgeRejectedIds 成员声明（446c6094 遗漏的头文件改动）
- 2026-11-20 | `446c6094` | fix(option): 退避三态终端——期权 OQM terminal 不再清零 hedge 退避 streak
- 2026-11-20 | `cd1fcedb` | fix(option): hedge 退避门补到 fireLeg 多腿路径——此前被单腿 check() 完全绕过
- 2026-11-20 | `c1742ae1` | fix(option): hedge 拒单指数退避——限仓拒单不再 1.4s/次轰炸 CTP 与告警流
- 2026-11-20 | `f78d08a1` | fix(option): 报价冻结根因修复——reject 阶梯语义纠正 + pnl 基准对齐昨结算 + ordBid 列位
- 2026-11-20 | `e6236a43` | fix(option): 深度审计落地——白名单补真读 key（消除 240 条/日启动噪音）+ Signals 层设计标注
- 2026-11-20 | `3a2daa66` | fix(option): UI pos 不显示根因——持仓真相同步被 enabled&&marketFresh 门控（同类排查 3 处一并解除）
- 2026-11-20 | `068ea572` | fix(option): 二次逐功能复核修复——归因乘数/theta 符号/recorder 重启重复/告警限速可见性
- 2026-11-20 | `6d9f3540` | refactor(option): 实施复核待办三项——仲裁死代码清理/OQM 计数恢复/recorder 目录对齐
- 2026-11-20 | `835fb4d4` | fix(option): 复核修复两处——hedgeDeltaThreshold 编码错位 + targ 白名单遗漏
- 2026-11-20 | `1a6f6edb` | feat(option): 后续项四项——per-expiry GVV 权重/teenie 守卫/五档深度/引擎级回放（端到端实测）
- 2026-11-20 | `95b190f2` | feat(option): 分析复盘四件套——vol 锥数据源/smile 带/归因/信号打分 + 可回放流（批次 6）
- 2026-11-20 | `6feded25` | feat(option): hot 参数重启持久化 + 分级 alert 远程推送（批次 5.4-5.5）
- 2026-11-20 | `065df77c` | feat(option): hedge 面板 + 到期希腊目标 + 到期排序过滤（批次 5.1-5.3）
- 2026-11-20 | `4e8b2b9f` | feat(option): 当日开仓限额 + 撤单拒绝分级响应（批次 4.4）
- 2026-11-20 | `97784f76` | feat(option): 订单来源 tag 归因 MM/Hedge/Scanner（批次 4.3）
- 2026-11-20 | `d4b6ffcb` | feat(option): 整组报价事前验证 BatchQuoteValidator（批次 4.2）
- 2026-11-20 | `f43f6ad2` | feat(option): AS 成交强度自适应报价宽度（批次 3.2）
- 2026-11-20 | `8fc00a3d` | feat(option): 撤单/报单计数按交易日持久化（批次 3.3）
- 2026-11-20 | `446cb095` | feat(option): TradingState 仲裁层与 GetFlat 模式（批次 3.1）
- 2026-11-20 | `75c9d911` | fix(option): volcurve_weight 恢复 quantbox 生产语义（线性基线）
- 2026-11-19 | `d7c45a89` | fix(option-ui): bqpos 无市场盘边界修复
- 2026-11-19 | `a071c487` | fix(option): GVV 拟合质量与 UI 盯盘功能
- 2026-11-19 | `05464458` | fix(option): 对冲架构、PositionGuard 与交易状态机修复

---

## 附录 B：修订记录（2026-12-20）

> 本附录记录本次修订的依据与范围。**事实与证据部分全部保留**（并经远程逐条证实），仅修正机制表述、提交归属、措辞与行号漂移。原文备份：`commit-business-logic-review-2026-12-19.md.orig-20261220`。

### B.1 核验方式

- 源码复核：HEAD `deb6abee` 与当前工作区逐条对照（`file:line` 见正文）。
- 远程只读核验：`ssh ubuntu@129.211.5.54`（连接方式见 `docs/OPTION_OPS_MANUAL.md:73`），只读抽取生产 `dist/WtRunnerOption/config.yaml`、`generated/hot_params.json`、`outputs_option/oqm_counters_*.csv`、`Logs/{Trader,Strategy,Runner}` 与 `dist/monitor/wt_restart_option.sh`；未做任何写操作。
- **生产配置真源**：服务器 `config.yaml`（mtime 2026-12-14 14:47，md5 `feb0ae3767412156fc160b612ff23699`）。仓库 tracked 模板 `src/WtOptionCore/config/option_strategy_prod_cu.yaml` 与本地 `dist/WtRunnerOption/config.yaml`（md5 `0a791b350f6906d5120c28300277b58f`）均已偏离生产，**不可作为生产基线**。

### B.2 远程实测确认的原文断言（全部命中）

| 原文断言 | 远程实测 |
|---|---|
| 生产 `config.yaml` 仅 `orderManager.future` 设 `cancel_ack_timeout_ms: 5000`（line 242），option 走默认 2000 | `config.yaml:242` 确在 future 段；option 段无该键；运行期 `cancel ack timeout (2000ms)` 1757 条、`(5000ms)` 0 条 |
| `riskLimits.maxLossPerDay=500000` 与 `PnlLimit.max_daily_loss=500000` 两处独立配置 | `:261` / `:305` 均 500000 |
| 生产 future 注释仍写「期货不支持 CTP 组合报价 API」 | `:228-229` 原文命中 |
| `check_yaml_dupkeys.py` 已在 `wt_restart_option.sh` 杀进程前执行 | 脚本内注释「reject duplicate YAML keys BEFORE killing the running process」，调用位于 `pgrep/kill` 之前，失败即 `exit 1` 保留旧进程 |
| `marketFreshTimeoutMs=8000` | `:325` |
| `202701 enable:true` / `202702 enable:false` | 命中 |
| 生产配置无 `quoting_mode` | 命中（仅 `src/WtOptionCore/README.md:143` 有） |
| `hot_params.json` 无 expiry enable | 命中（内容见 P1-4） |
| 672 次 CTP「报单已全成交或已撤销，不能再撤」 | **672**（`Trader/simnow_*.log` 为 **GBK 编码**，需 `iconv -f GBK` 才能匹配；12-18 全天 1239） |
| 666 `cancel ack timeout` / 31 `stuck` / 19 `lost+frozen` / 19 `contract-wide cancel sent nothing` | **666 / 31 / 19 / 19** |
| 38 `Market data stale` / 38 `purge mode ON` | **38 / 38**（落在 `om_recovery`，非 `om_quote`） |
| 撤单重试/冻结全在 option 侧 | 期权码 2814 条、期货码 0 条 |
| 14:41:04 `(atmVol=0.2267 n=15 count=100)`、14:42:04 `publishes=43/confirm=2/maxAge=900s/now=52923.0/pubTime=52022.5/stale` | 逐字命中 |
| 夜盘 `count=7→200→300→400`、限频 11 条 | 逐字命中；atmVol 0.2208→0.2119→0.1973→0.1932 |
| 12-17 夜盘 202701 `curves ready` 直到 23:47 | 末条 23:47:40 |
| `EXPIRYENABLE 202702 on` 09:16:15 / 21:48:38 | 逐字命中（另有 23:57:00 打开 202703，原文未记录） |
| 21:00–21:48:37 信号 0；21:48:38–21:55 cu2702 457 条 | **0 / 0 / 457** |
| `PnL UNRECONCILED` 12-17/18/19 = 8/3/2；12-18 08:40:06「35 contract(s) … 4331s」 | **8 / 3 / 2**；逐字命中；12-19 为 16:44:17 / 20:40:02 |
| `oqm_counters_20261218.csv` 1.7MB / 54,194 行 / ~553 合约 / rejects 列 0 | 1,764,103 B；总 54,296 行 = 102 表头 + **54,194 数据行**；**554** 合约；rejects 非零行 **0** |
| `rejects==cancels` | 日盘汇总 `15:00:01 … cancels=24506 rejects=24506` |
| 撤单延迟样例 `1520248042` | `otp.simnow.1520248042` 22:21:32 Smtting → 22:21:59 Cncld（≈27s） |

### B.3 机制表述与提交归属修正（5 条）

1. **P0-1 机制**：删除「两者不同源、必然失真」。门禁点与 ATM 锚**同源**于同一 `OptionGrid` 盘口 IV；差别在选样范围（最近 N 档 + 便宜腿 vs ±3% 双腿）与锚更新节奏（发布前 reseed / 发布后 300s·5% 封顶重锚）。改述为「选样窗口与腿选择叠加锚滞后，可使归一化中位数持续越界」，并明确「永不通过」需日志持续观测而非静态代码断定。
2. **P0-1 选点口径**：「最近 15 档 OTM 翼部」→「距 forward 最近 N 档 + 每档 mid 较便宜一腿（通常为近 ATM 的 OTM 腿，非远翼 delta 带）」，并补门禁输入含 1 小时 decay 携带点。
3. **P0-1 锚重播条件与周期**：条件为 `version==0` **或**锚仍为默认 0.1；60s 是 `vol_fitting_period`（拟合节流），slow compute 默认 15s。
4. **P0-1 可观测性**：由「只打 WARN、没有告警」改为「有节流 WARN（前 20 次逐条 + 每 100 次）与累计计数 `s_l1Reject`，但无自动放行/降级、无按到期连续被拒告警、UI 不暴露被拒原因与计数」。
5. **P1-4 提交归属**：`6feded25` 未改 `HftOptionStrategy.cpp`（仅 `OptionCommandHandlers.h` + 3 个 UI 文件）；白名单由 `065df77c`/`f5f18907` 引入，HEAD 已被 `ParamRegistry` 逐项 `persist` 标志取代。**P1-3 标题**同步收窄为「干净 HEAD 构建不含 Esunny 组件」（干净 HEAD 本身可构建）。

### B.4 行号漂移修正

| 原文引用 | 实际 |
|---|---|
| `AsyncVolFitter.h:175-183`（注释） | `:176-184` |
| `HftOptionStrategy.cpp:5272-5275`（book vs full 注释） | `:5271-5277` |
| `HftOptionStrategy.cpp:5324-5331`（RiskLimitsEx 用 pnlToday） | `:5345-5347` |
| `HftOptionStrategy.cpp:6936`（pnlDegraded） | `:6937` |
| `HftOptionStrategy.cpp:3729` / `:4132`（两处 restoreOqmCounters） | `:3730` / `:4133` |
| `HftOptionStrategy.cpp:5395` / `:5502`（HEAD） | 工作区 `:5396` / `:5503`（工作区整体 +1） |
| `HftOptionStrategy.cpp:6163+`（setExpiryEnabled） | `:6164-6194`（工作区） |
| `OptionQuoteManager.h:316`（clearCancelStuck） | `:318` |
| `test_enhancements.cpp:2646-2658` | `:2646-2659`（HEAD `:2644-2657`） |

### B.5 仍未闭合

见 §八 第 8 条（UI `rejects=3176` 快照、ABI 120 头闭包、cu2702「6 个合约」计数、reseed 数值对 `0.1949 -> 0.1943`）。
