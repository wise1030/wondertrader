# 询价回应（RFQ）与原生报价全链路最终复核报告

- **复核日期**：2026-12-21 ～ 2026-12-22（共三轮：全面复核 → 反向复核 → 最终定版核验）
- **代码基线**：`master` **`f2500381`**（含 P0/P1 → P1.1 / P0 修正 / P2 / P3 / P4 全部合并提交）
- **生产状态**：期权 `buy_sell`（`enable_quote_api: false`）、期货 `useBilateralQuote: false`；`enable_rfq_response` 默认 `false` 未启用，**生产无 RFQ/原生报价敞口，无需回滚**
- **关联文档**：
  - `native-quote-and-rfq-fullchain-design-2026-12-21.md`（v6.2 设计方案）
  - `quote-rfq-optimization-plan-2026-12-21.md`（优化改进计划）
  - `quote-rfq-p0-p1-implementation-2026-12-21.md`（实施与勘误记录）
- **评审原则**：
  1. **生产业务目标优先于 SimNow 仿真适配**：SimNow 丢终态/延迟时保守冻结、不自动查询/解冻、不合成终态是必须保留的生产保护；
  2. **丢终态 = 状态不可知 = 保守卡住**，绝不超时丢弃或强制重发冲开闩锁；
  3. 报告全部结论均经源码逐行核对，行号以 `master f2500381` 为准。

---

## 1. 总体结论

1. **底层框架与柜台网关层（P1.1 / P0 修正 / P2）设计与实施正确、测试充分，可作为后续地基保留。**
2. **RFQ 回应的上层架构方向合理**（OQM 单一发单出口、复用 `PairState` 生命周期、逐笔不合并、失败关闭、策略 worker 实时定价、有界队列与账本、人工命令只传键不传价）。
3. **但 P3/P4 新合并的上层仲裁、预算计数与人工命令逻辑存在 4 项高危缺陷**（1 个 use-after-free 内存安全问题、1 组全局预算计数守恒/语义错位、1 个违背交易所最小留存时长的撤单逻辑、1 个未发单即记已发送的指标失真），以及若干中低风险边界缺陷；**真实网关 RFQ 接收侧尚未接线**。
4. **最终裁定**：在 **P4.1 修复包完成前禁止开启 `enable_rfq_response: true`**（配置层 `buy_sell` 下已强制关闭，保持不变）；完成 P4.1 与接收侧接线后，仍须通过 **P5 实盘/独立账号实测** 才能灰度启用。

---

## 2. 确认设计合理、实施正确的部分（予以保留）

### （1）P1.1 状态机与内存安全加固（`4fc029e8`）
- `TraderEsunny::quoteAction` 对 `AlreadyPending` 返回 `1`（`TraderEsunny.cpp`），`TraderAdapter::doQuoteCancel` 保持适配器闩锁且不重复计物理撤单/不写 `_cancel_time_cache`；
- 尾置新增 `IHftStraCtx::stra_is_quote_cancel_in_flight`，OQM 在 `!sent` 时查询：仍在途则保持 `pair.cancelInFlight` 并累计等待预算（不增 `m_numCancel`），耗尽后进入 `m_cancelStuck` 保守冻结并抑制新报价（`OptionQuoteManager.cpp:75-82`）；
- `cancelGen` 代次防锁外 ABA；`quoteRfq`/`channelId` 限长；`submitQuotePair` 同步重入恰好一次回滚；`onPushOrder` 显式终态集合（`'4'/'a'` 非终态 `VolLeft=0` 不再永久误杀）；
- 测试驱动真实 `EsunnyQuoteState` 验证通过（`TestUnits` 32/32 等）。

### （2）P0 探针实测前修正（`abab3088`）
- 默认 `--check-only`、未知参数失败关闭（返回 2）、凭据仅从 `QP_*` / `ESUNNY_*` 环境变量读取、全字段限长拷贝；
- 移除 detached 计时线程改主线程统一计时 + 互斥报告快照，登录失败即置 `done` 退出，消除 UAF 与 90s 截断虚标；
- `TradeRight` 按 `'0'/'1'/'2'` 字符语义输出、交易所映射对齐生产（`'F'=GFEX`、`'G'=SGE`）、日志脱敏 `UdpAuthCode`/`authcode`；报告显式列示 `ReqSettlementInfoConfirm` 会话写操作；
- 用 `MockCThostFtdcTraderApi` / `MockIDstarTradeApi` vtable 拦截测试替代对 `dlopen` 无效的 `nm` 检查；git 跟踪旧 `QuoteProbe*` 二进制已备份移除。

### （3）P2 双柜台生产语义闭环（`b5b11152`）
- Esunny `OnRspOffer`（快照）与 `OnRtnOffer`（实时）分离，快照历史 `ErrCode` 不误报拒单；`QuoteEvent` 扩展双动作字段；
- 未受理 `FAIL('8')` 与已受理异常终态区分；逐腿合成 `WTSOrderInfo(WOF_QUOTE)` 使用 `#B/#S` 腿级唯一 `OrderID` 且状态独立不串腿；
- `OnRspOrderDelete` 报价分支补传 `action`；`makeTradeInfo` 先 `resolveLeg` 后 `m_oidCache` 并修正 `TradeType` 映射、`MatchId` 去重；
- DCE/GFEX 等量、U16 `1..65535`、`bid<ask` 本地校验；`TraderCTP` 价量前置校验与三通道拒单幂等；
- `WtCore` 实时成交 `(TradingDay, Exchange, TradeID)` 有界去重（不影响 `onRspTrades` 快照）与 `WOF_QUOTE` 首开统计按 `localid` 隔离。

### （4）P3/P4 架构骨架（方向合理）
- OQM 唯一发单出口，RFQ pair 复用 `trackQuotePair` / `sendCancelAll` / `onOrderStatusChange` / `finalizePairReject`；
- 逐笔回应不合并（交易所单次报价只能携带一个询价号）；旧 pair 双腿真实终态后才发新 pair；
- `quoteInsertRfq` 基类默认 `-1` 失败关闭，杜绝无询价号的“假回应”；CTP 填 `ForQuoteSysID`、Esunny 字符串拷贝 `EnquiryNo`（`9b967708`）；
- 人工命令 `RFQRESPOND/RFQIGNORE` 只传 `rfqKey`，worker 侧定价、审计日志、`readonly` 由 `UiBridge` 硬门禁（`UiBridge.cpp:592`）保证；
- AEP RFQ 独立有界队列（4096、批配额 64、溢出审计），账本单合约 64 / 全局完成 4096，`check_protocol_sync.py` 同扫快照与事件两文件（`ts-only=0`）。

---

## 3. 当前 RFQ 回应链路全景（便于对照下文缺陷位置）

```text
[接收：真实网关未接线]  Esunny OnRtnEnquiry(空) / CTP OnRtnForQuoteRsp(未实现)
   ↓ (预留接口 ITraderSpi::onRtnRfq)
TraderAdapter::onRtnRfq  去重键 channelId|tradingDay|stdCode|rfqId，跨日清理
   ↓ HftStraContext::on_rfq → HftOptionStrategy::on_rfq（仅拷贝）
AEP::enqueue_rfq         有界队列 4096（独立通道，溢出审计）
   ↓ worker 线程 handleRfqOnWorker（HftOptionStrategy.cpp:4983）
OptionRfqLedger::onReceived（rfqKey=tradingDay|stdCode|rfqId，64/合约）
   → 模式门禁（enable_rfq_response && quote）→ 查 OQM
   → consumeRfqGlobalBudget（:4856）→ OQM::submitRfq（:728，单合约 FIFO，不合并）
   ↓ updateOrders（经全部风控门禁后，OptionQuoteManager.cpp:378）
processRfqArbitration（:782）→ m_sendRfqQuote（= IHftStraCtx::stra_quote_rfq）
   → HftStraBaseCtx::stra_quote_rfq → TraderAdapter::quoteRfq（BT_FORQUOTE）
   → ITraderApi::quoteInsertRfq → CTP ForQuoteSysID / Esunny EnquiryNo
   ↓ 回报（与连续 pair 共用适配器层）
onPushOrder 剩余量单源记账 / onPushTrade 成交 / 撤单 AlreadyPending 冻结 / CancelReject 归一
   → OQM 双腿真实终态 → checkActiveRfqCompletion（:868）→ 账本终态 + UI 事件
```

---

## 4. 最终确认的现存缺陷清单（定版）

> 以下 8 项均已按源码逐行核实。严重度排序即修复优先级顺序。

### F1.【高｜内存安全】`handleRfqCommand` 跨账本迁移使用悬空 `RfqEntry*`（Use-After-Free）

- **机制证据**：`OptionRfqLedger::transition`（`src/WtOptionCore/quote/OptionRfqLedger.h:171-195`）执行流程为：
  ```cpp
  RfqEntry entry = std::move(it->second);
  _active.erase(it);                          // :176 原 unordered_map 节点析构
  ...
  if (isRfqTerminalState(st)) pushCompleted(std::move(entry)); // :191
  else _active.emplace(key, std::move(entry));                  // :193 新建节点
  ```
  因此**任何在 `transition` 前获取的 `RfqEntry*` 在迁移后都指向已析构节点**（终态与非终态均如此）。
- **触发位置**（`src/WtOptionCore/HftOptionStrategy.cpp`）：
  1. `:4935` `auto* entry = _rfqLedger.find(rfqKey)` → `:4949` `qm->ignoreRfq(rfqKey)` 内部同步调用 `notifyRfq(Manual)` → `onOqmRfqState` → `transition(Manual)` 使 `entry` 悬空 → **`:4953`** 日志仍读 `entry->info.stdCode` 与 `entry->state`；若 `:4950` 直接 `transition`（非终态分支为 `Manual` 终态）同样悬空。
  2. `:4976` `_rfqLedger.transition(rfqKey, RfqState::Sending, ...)`（即使非终态也先 erase 再 emplace）→ **`:4978`** 日志仍读 `entry->info.stdCode`。
- **后果**：未定义行为；短字符串走 SSO 时表现为脏日志/静默数据竞争，堆块复用时可导致乱码或崩溃。
- **修复**：在调用 `ignoreRfq` / `transition` 前将所需字段拷贝为局部 `const std::string code = entry->info.stdCode; const RfqState prevState = entry->state;`，之后仅使用局部副本。

### F2.【高｜计数守恒与语义错位】全局并发预算 `_rfqInflightSwitches` 四重错误

位置：`src/WtOptionCore/HftOptionStrategy.cpp`（`:4856-5026`）：

1. **槽位语义错位（`Quoted` 留场占用切换预算）**：仅在 `isRfqTerminalState(st)` 时扣减（`:4890-4891`），而 `Quoted`（已成功发出回应报价并挂在场上）不是终态（`OptionRfqLedger.h:60-76`）。已回应成功的 RFQ pair 在整个留场期间一直占用 `rfq_max_inflight_replaces`（默认 4）槽位；若 `rfq_pair_counts_as_continuous=true` 则长期不释放。设计本意是限制“同时处于切换中的合约数”，实际变成“在场 RFQ 合约数”。
2. **`RFQRESPOND` 重复扣预算**：自动入队时 `handleRfqOnWorker` 已调 `consumeRfqGlobalBudget`（`:5018` → `:4867` 自增）；人工点「回应」时在 `:4966` 又调一次（再自增），而终态只减一次 → **每次人工回应净漏 1 个槽位**，累积后所有新 RFQ 永久被判 `BlockedByRateLimit`。
3. **`RFQIGNORE` 双重扣减**：`:4949` `qm->ignoreRfq` 内部同步经 `onOqmRfqState` 减一次，`:4951` 再减一次 → 释放其他在途 RFQ 的真实预算。
4. **无生命周期重置**：全文件 `_rfqInflightSwitches` 没有任何清零逻辑，会话切换/断线重连/异常中断后的占用永久残留。

- **修复**：每个 `RfqEntry` 增加 `bool budgetCharged`（或集中映射）保证恰好一加一减；`Quoted`（发单成功）即释放“切换中”计数（留场不占用切换预算）；`RFQRESPOND` 只重排队列不重复扣预算，`RFQIGNORE` 移除手工自减；新增 `resetRfqGlobalBudget()` 在 session begin / 通道断开时调用。

### F3.【高｜做市业务合规】活跃 RFQ pair 缺最小留存时长，连续目标变价立即撤单

- **位置**：`src/WtOptionCore/quote/OptionQuoteManager.cpp:805-815`（`processRfqArbitration` 第 2 步）。
- **代码行为**：仅当 `same`（当前场口与连续目标 `bidPx/bidQty/askPx/askQty` 完全相等）才保留 RFQ pair，且仅保留到 `rfq_response_window_ms`（回应**截止**窗口）为止；一旦连续目标价格动 1 个 tick（`!same`），立即 `sendCancelAll()`。
- **业务后果**：回应刚发出就可能毫秒级被撤。交易所对询价回应报价有**最低报价持续时间**要求，过早撤单不被认定为有效回应（做市考核漏回应/违规风险），并显著放大撤单 churn 与撤单流控压力。
- **修复**：新增 `rfq_min_hold_ms`（按交易所规则配置、Probe 标定）；`minHoldMs` 内除风控硬触发/成交/被拒外不因 `!same` 撤单；`rfq_response_window_ms` 仅用于“最晚发送截止时间”。

### F4.【中高｜指标真实性】人工点击「回应」后未发单即写 `sentMs` 并计入“已回应”

- **证据链**：
  - `HftOptionStrategy.cpp:4976`：人工 `RFQRESPOND` 成功后仅把 RFQ 移至 OQM 队首，却将账本置为 `RfqState::Sending`；
  - `OptionRfqLedger.h:185-186`：`transition` 对 `Sending` 执行 `if (entry.sentMs == 0) entry.sentMs = nowMs;`；
  - `HftOptionStrategy.cpp:7278`：`buildUiSnapshot` 以 `if (e.sentMs > 0)` 判定“已回应”，计入 `answered`、响应时延 `p50/p95` 与 `responseRate`（`:7306`）。
- **后果**：一笔仅排队尚未发单的 RFQ 被 UI 统计为“已回应”，时延失真；若随后风控拦截或过期未发出，回应率口径错误。
- **修复**：`sentMs` 仅在 `Quoted`（`m_sendRfqQuote` 实际返回非零 localid）时写入；`Sending` 仅表示排队待发送；同时区分“回应率”与“按时回应率”两个字段。

### F5.【低-中】RFQ 失败与连续报价共享 `noteSendFailure` 退避 & 失败原因误标 `Unsupported`

- **交叉退避（注意精确阈值，非单次即阻断）**：`OptionQuoteManager.cpp:846` RFQ 失败调用 `noteSendFailure(SendKind::Quote)`（实现 `:1261-1291`）。该函数会递增 `m_sendFailStreak`，超过 `send_fail_max_retries`（默认 5）才置 `m_sendFailExhausted`；且目标价量变化会清零 `m_sendFailStreak`（`:151`）、`m_sendBlockedFn` 为真时直接返回（`:1269`）。因此**交叉污染存在但触发条件苛刻**，严重度定为低-中。仍应隔离：RFQ 失败使用独立的轻量退避，不触碰连续报价状态。
- **误标 `Unsupported`**：`OptionQuoteManager.cpp:844` 将 `m_sendRfqQuote` 返回 `{0,0}` 的所有情况一律记为终态 `Unsupported` 并计入 UI `rejected`。但 `wireOqmRfq` 在 `!_tstate.channelReady || _channelDown` 时也返回 `{0,0}`（通道暂断是瞬态，非柜台不支持）。上游 `updateOrders` 虽多数情况已提前拦截断连，但瞬时竞态/网关同步失败仍会被误归类且不重试。应区分 `ChannelNotReady`（保留队列至过期）与 `Unsupported`。

### F6.【低-中｜条件边界】RFQ 回调仅在 `setupCTG()` 绑定一次

- **事实核验**：`wireOqmRfq` 仅在 `setupCTG()` 内执行（`HftOptionStrategy.cpp:2019-2032`）；`setExpiryEnabled`（`:6556-6586`）调用 `pushExpiryHotAware` **不会重建 OQM**（因此“热开关切换导致漏接”不成立，已在上轮复核中收窄）。
- **残留边界**：只有 **`setupCTG()` 之后动态新建的 OQM**（如运行时热推送新到期月）不会自动获得 `m_sendRfqQuote` / `m_rfqStateNotify`，这些 OQM 收到 RFQ 会因 `submitRfq` 检查 `!m_sendRfqQuote` 返回 false → `Rejected`。
- **修复**：将 RFQ 回调绑定下沉到 `OptionTradingGrid` 的统一 OQM 创建与 `rewireOqmSenders` 钩子中（由 `OrderGateway` 或回调注入），保证任何时刻新建/重接 OQM 均自动接线。

### F7.【低】Esunny 合并回报累计成交量可能回退（可自愈）

- **位置**：`src/TraderEsunny/EsunnyQuoteState.cpp:376` `pair->buyMatchQty = buyMatchQty`（直接覆盖），而子单 `onOrderNotification`（`:462`）使用 `std::max`。
- **影响**：若子单先到、滞后的合并回报 `BuyMatchQty` 较小，累计成交量短暂回退使 `VolLeft` 增大；因 P1.1 `applyQuoteLegRemaining` 按双向差值同步且终态清零，下次正确回报即自愈，仅造成盘中瞬时读数抖动。
- **修复**：`onOffer` 中改为 `std::max(pair->buyMatchQty, buyMatchQty)`（卖腿同理）。

### F8.【低】义务指标与参数模型不完整

- `responseRate` 实际计算 `onTime / received`（`HftOptionStrategy.cpp:7306`），命名与“回应率”混淆；`received` 统计自 `_rfqLedger.snapshot(4096)` 滑动窗口，日内超过 4096 条后“当日累计收到”数值会缩水（应维护当日单调计数器）。
- 设计 §4.4 的“生产义务参数模型”目前仅落地 `rfq_response_window_ms` / `rfq_warn_ms`（外加待新增的 `rfq_min_hold_ms`），尚缺 **RFQ 最大价差上限、最小数量下限** 的独立校验，回应价量直接沿用连续报价 `desired`。

---

## 5. 未完成事项清单（分层与准入门槛）

### A. P4.1 内部代码修复包（启用 RFQ 前的硬门槛，无外部依赖）

- [ ] **F1 UAF 修复**：`handleRfqCommand` 迁移前拷贝局部字符串/状态；检查全仓其他 `RfqEntry*` 持有点（`onOqmRfqState` 当前已在迁移后重新 `find`，安全）。
- [ ] **F2 预算守恒**：`budgetCharged` 一次性加/减、`Quoted` 释放切换槽位、人工命令不重复加减、session begin/断线重置。
- [ ] **F4 `sentMs` 口径**：仅 `Quoted` 写 `sentMs`；拆分 `responseRate`（实际回应率）与 `onTimeRate`（按时率），`received` 用当日累计计数器。
- [ ] **F3 最小留存时长**：新增 `rfq_min_hold_ms` 配置键并注册 `ComponentSchemas.h`（`OqmConfigLoader` 同步解析），`minHoldMs` 内防 `!same` 撤单。
- [ ] **F5/F6/F7 收尾**：RFQ 失败退避与 `noteSendFailure` 解耦、区分 `ChannelNotReady`/`Unsupported`、RFQ 回调绑定下沉 OQM 创建钩子、`onOffer` 成交量 `std::max`。
- [ ] **F8 义务参数**：补 `rfq_max_spread` / `rfq_min_qty` 校验（按品种配置）。
- [ ] **回归单测门禁**（全部在 ext4 全链重编后跑，检查无 `[ FAILED ]` 输出而非仅退出码）：
  1. 连续执行多次人工 `RFQRESPOND`/`RFQIGNORE`（含 ASan/UBSan 构建验证无 UAF）后 `_rfqInflightSwitches` 精确守恒、无额度泄漏/抢占；
  2. `minHoldMs` 内连续目标变价**不撤** RFQ pair，`minHoldMs` 后按规则切换；
  3. 人工点击后 `sentMs==0`、`answered` 不变，发单成功 `Quoted` 后才计数；
  4. 通道未就绪不误标 `Unsupported`；`setupCTG` 后新建 OQM 自动带 RFQ 回调；合并 Offer 迟到成交量不倒退；
  5. 既有门禁不回归：双柜台/契约 52+、UFT 20/20、`ctest` 30/30、ABI 闭包、4 日回放 `default.golden` 零 diff、前端 `npm run check`。

### B. 真实网关 RFQ 接收与认定闭环（当前只到 `onRtnRfq`，上游断开）

- [ ] **Esunny 接收**：`TraderEsunny::OnRtnEnquiry`（`src/TraderEsunny/TraderEsunny.cpp:2255` 当前为空函数）实现：`EnquiryNo` 原样字符串、`ContractNo → stdCode`（经生产 `toFrameworkCode`/`getExchangeOf` 映射）、`Direct`（`'B'/'S'`）、`channelId`、接收时间戳 → `m_Sink->onRtnRfq(&rfq)`，并补 Mock 测试。
- [ ] **CTP 接收**：按“券商确认 + 交易时段 TD/MD 长窗口对比抓包”结论，实现 TD `OnRtnForQuoteRsp` 直推（`TraderCTP` 覆写并转发 `onRtnRfq`）或 MD 订阅跨通道路由（当前 `TraderCTP` 中无 `onRtnRfq` 引用）。
- [ ] **询价号回声核验**：从报价/子单回报提取 `ForQuoteSysID` / `EnquiryNo` 与 `QuotePairRecord.rfqId` 比对，不一致时告警并拒绝计为有效回应（当前账本 `Quoted` 只看发单返回 localid，未核对柜台回声询价号）。

### C. 工程与发布治理

- [ ] **同批部署**：下次远程发布严格按更新后的 `docs/OPTION_OPS_MANUAL.md` 同批替换 `WtRunner`（静态含 `TraderAdapter`）、`libWtOptionCore.so`、活动 `libTraderCTP.so`/`libTraderEsunny.so` 与配套 `WtUftRunner`/`libWtUftCore.so`（若期货头重编）。本次合并改动较大（含 `IHftStraCtx.h`、`OptionQuoteManager` 布局），**若未来部署到远程必须先 ext4 全量重编并保留 `buy_sell` 配置不变**。
- [ ] **旧插件隔离**：在完整备份确认后，将远程目录非活动旧 `Trader*.so`（期权 `libTraderCTPOpt.so`、期货 5 月各 `Trader*.so` 与 9 月 `libTraderCTP.so`）移出插件扫描目录隔离。
- [ ] **可选增强**：`UiBridge::translateCommand` 增加 RFQ JSON 白名单分支，使 `ack.cmdSeq` 能精确关联（当前裸 CSV 命令 `cmdSeq=0`，前端按时间窗消费 `ack.err`）。

### D. P5 生产准入与灰度（外部依赖，代码无法替代）

- [ ] **权限与窗口**：独立测试账号或券商授权维护窗口 + 券商书面确认期权做市报价权限与席位要求（`quote_permission_verified` 只读无法证明）。
- [ ] **阈值标定**：按实盘期权做市报撤单量标定 `riskmon`（`cancel_times_boundary` / `cancel_total_limits`）、`rfq_max_responses_per_sec`、`rfq_max_inflight_replaces`、`rfq_min_hold_ms` 与回应窗口。
- [ ] **步骤 B 实测**：最小 1 手深虚值报价→整对撤单，验证字段回声、最小留存时长规则、撤单时延 P50/P95/P99、RFQ 认定、丢终态保守冻结行为。
- [ ] **分步灰度**：单品种先开 `quoting_mode: quote`（`enable_rfq_response: false`）验证连续报价义务与账实零错配 → 再按需开启 `enable_rfq_response: true` → 达标后逐品种推广；**不以 SimNow 零告警或高成交率作为准入依据**。

---

## 6. 三轮复核结论演进对照（追踪用）

| 项目 | 第 1 轮（全面复核） | 第 2 轮（反向复核） | 最终定版（本轮核验） |
|---|---|---|---|
| 并发预算问题 | 指出人工重复加/减、不重置 | 补充 `Quoted` 非终态长期占槽位 | **维持高严重度（F2）**，合并为一组 4 项根因 |
| UAF 内存安全 | 未发现 | 新发现 `handleRfqCommand` 跨 `transition` 使用 `entry`（2 处） | **核实为真实 UAF，列最高优先级（F1）** |
| 人工点击未发单计 `sentMs` | 未发现 | 新发现 `Sending` 写 `sentMs` 被计入 `answered` | **核实成立（F4）** |
| RFQ 最小留存时长 | 指出 `!same` 立即撤 | 维持 | **核实成立（F3，高）** |
| `noteSendFailure` 污染 | 初判中高严重度 | 核实阈值 `>5` 且目标变价重置，下调为低-中 | **定版为低-中（F5）** |
| `wireOqmRfq` 漏接 | 初判中（含 `setExpiryEnabled` 重建） | 核实 `setExpiryEnabled` 不重建 OQM 且位于 `setupCTG`，收窄为仅动态新增 OQM | **定版为低-中条件边界（F6）** |
| Esunny 成交量覆盖 | 初判中 | 核实 P1.1 差值机制可自愈，下调为低 | **定版为低（F7）** |

---

## 7. 最终结论

- **底层报价状态机与柜台归一化（P1.1 / P0 修正 / P2）已经具备生产级地基**；
- **RFQ 回应在代码侧尚不具备开启条件**：须先完成 **A 组 P4.1 修复包（F1–F8 + 回归单测）**，再完成 **B 组真实网关接收与回声核验**，经 **C 组同批部署治理** 后，方可在 **D 组 P5 授权窗口与券商权限确认** 下按“先连续 `quote`、后 RFQ 自动回应”顺序灰度。

---

## 8. 修复落实记录（2026-12-22）

> 本节记录按本报告 A/B/C 组执行修复的结果；D 组与外部实测/远程发布项仍保持未完成状态。生产配置仍为 `buy_sell` 且 `enable_rfq_response` 默认 `false`。

### （1）A 组 P4.1 修复包（F1–F8）——已完成代码与单测
- **F1 UAF**：`handleRfqCommand` 在任何 `transition`/`ignoreRfq` 前将 `entryCode/prevState/entryRecvMs` 拷入局部作用域，迁移后不再解引用 `RfqEntry*`；
- **F2 预算守恒与语义**：切换中预算计数改由 `OptionRfqLedger` 内部 `budgetCharged` 标记与 `_chargedCount` 单源维护（`chargeBudget`/`releaseBudget`/`transition` 幂等），`Quoted` 与终态自动释放切换槽位（留场不占切换预算）；人工 `RFQRESPOND` 已扣不重复加、`RFQIGNORE` 不再手动自减；`resetRfqSessionState()` 在 worker `on_session(begin)` 与 `on_channel(false)` 中重置预算与速率窗口，并同步清空 OQM 待回应队列（`resetRfqPending` 通知账本终态）；
- **F3 最小留存时长**：新增 `rfq_min_hold_ms`（默认 3000ms，Schema 注册，`>= window` 自动收敛并告警）；`minHoldMs` 内除风控硬触发外不因连续目标 `!same` 撤单，`window_ms` 仅作最晚发送窗口；
- **F4 `sentMs` 口径**：`sentMs` 仅在 `Quoted` 写入；指标拆分 `responseRate`（回应率）与 `onTimeRate`（按时率，前端面板与 `types.ts` 同步），全部计数改用账本当日单调累计（`rollDay` 按交易日重置），不再受 4096 完成环覆盖影响；
- **F5 失败解耦与分类**：移除 RFQ 路径对 `noteSendFailure` 的调用，改 `m_rfqNextSendTime` 独立退避；新增 `m_rfqChannelReady` 门禁，通道未就绪保持队列等待或过期，不误标 `Unsupported`；全局每秒发送预算改由 `m_rfqSendBudget` 在真正发单前检查（预算不足留队下拍重试，不丢弃）；
- **F6 OQM 统一接线**：新增 `OptionTradingGrid::setRfqHooks` + `applyRfqHooks`，接入期权/期货 OQM 创建点与 `rewireOqmSenders()`，覆盖现有、后续新建及热重接的所有 OQM；
- **F7 成交量单调**：`EsunnyQuoteState::onOffer` 买卖累计成交量改 `std::max`；
- **F8 义务参数**：新增 `rfq_max_spread`、`rfq_min_qty` 配置键（Schema + Loader + 加载校验），不满足义务的回应判 `BlockedByRisk` 绝不发出。

### （2）B 组真实网关接收与回声——代码侧已完成，TD/MD 实测路由仍待 P5
- **Esunny 接收**：`OnRtnEnquiry` 实现并上抛 `WTSRfqInfo`（`EnquiryNo` 字符串原样、`ContractNo→stdCode`、`Direct`、`recvMs`）；
- **CTP TD 直推接收**：实现 `TraderCTP::OnRtnForQuoteRsp` 覆写并上抛 `WTSRfqInfo`（柜台 TD 下发时直接生效）；若仅 MD 下发，跨通道 MD 路由仍需按交易时段对比结论实施（**未擅自启用 MD 订阅**）；
- **回声一致性核验**：`QuoteState`（CTP）与 `QuotePair`（Esunny）记录发送的 `rfqId`，在 `OnRtnQuote` 比对 `ForQuoteSysID`、在 `handleQuoteOffer` 比对 `EnquiryNo`——不一致输出 `LL_ERROR` 硬错误日志，保持真实订单跟踪、不伪造终态。

### （3）C 组工程治理——代码侧完成，远程操作待发布窗口
- `UiBridge::translateCommand` 新增 `rfq_respond` / `rfq_ignore` JSON 分支（使 `ack.cmdSeq` 可精确关联），带逗号/换行/长度注入防护；裸 CSV 保持兼容；
- **未执行**：远程同批部署与远程非活动旧 `Trader*.so` 隔离（留待下次发布窗口执行）。

### （4）D 组 P5——仍待外部条件（未实施）
独立测试账号/券商授权维护窗口、券商做市报价权限与席位书面确认、实盘 `riskmon`/RFQ 限流/最小留存时长标定、步骤 B 最小报价实测与分步灰度。

---

## 9. v6.3 官方 SDK 头文件与开发指南勘误落实（2026-12-22）

> 本节记录对 CTP/Esunny SDK 头文件原文及仓库内官方《CTP客户端开发指南 V3.5-中文.pdf》（`src/WtQuoteProbe/`）交叉核验后的修正。详细原文引用、参数表与配置约束见设计文档 `native-quote-and-rfq-fullchain-design-2026-12-21.md` **§0.7（v6.3）**。**凡此前“CTP TD/MD 待二选一”“`ForQuoteSysID` 一律必填”“CFFEX 存量连续报价不算回应”的说法均以本节为准。**生产仍为 `buy_sell` 且 `enable_rfq_response=false`，未做任何远程部署。

### （1）官方核验结论
- **CTP 通道按交易所分流（PDF p.27/p.44）**：SHFE/CFFEX 走 **TD 免订阅直推**（做市权限账号登录自动收到 `OnRtnForQuoteRsp`）；**DCE/CZCE 走 MD，必须先调用 `SubscribeForQuoteRsp`**。`ReqQryForQuote`/`CThostFtdcForQuoteField` 查的是本投资者自己发出的询价，不是做市商收到的询价。INE/GFEX 未列于 V3.5 指南，留待 P5 实测。
- **CTP `ForQuoteSysID` 规则（PDF p.45）**：DCE/CZCE 应填 `ForQuoteSysID`；**CFFEX 不填**，按“交易所发出询价后规定时间窗内是否对该合约报价”认定完成义务。PDF 同页还明确：DCE 期货报价与 CFFEX 期权报价只保证首笔 `OnRtnQuote`（后续看 `OnRtnOrder` 子单状态）；双边子单 `OrderLocalID` 在 CZCE/CFFEX 相同、在 DCE 不同（归属须靠 `userTag`/本地 ID，现状符合）。
- **Esunny 询价机制**：仅在交易接口 `IDstarTradeSpi::OnRtnEnquiry`（`DstarTradeApi.h:122`）通知流下发，行情接口 `DstarQuoteApi.h` 无询价接口；生产 `SetSubscribeStartId(-1)` 从最新订阅不重放历史，未设 `SetRealTimeDataFilter`（默认 `0` 不过滤）。载荷 `DstarApiEnquiryField` 仅 `ContractNo/Direct/EnquiryNo`（无 `ExchangeId`），`EnquiryNo` 为 `char[21]` 字符串；`Direct` 含 `'N'`（`DSTAR_API_DIRECT_ALL`）。

### （2）代码修正清单
1. **CTP MD 询价接收（新增 `CtpMdRfqSession`）**：在 `TraderCTP` 内建独立 `CThostFtdcMdApi` 会话（避免与 `CThostFtdcTraderSpi` 多继承同名回调冲突；独立 `md_rfq/` 流目录；默认 `md_rfq_enabled=false` 不创建），登录后按 `md_rfq_exchanges`（默认 `DCE,CZCE`）/ `md_rfq_products` / `md_rfq_instruments` 订阅 `SubscribeForQuoteRsp`（默认 1000/批、1 批/s、流控重试、重连自动重订阅、空列表延迟重试、周期重订阅覆盖新上市合约）。收到 MD `OnRtnForQuoteRsp` 与 TD `OnRtnForQuoteRsp` 统一走 `TraderCTP::emitRfqInfo` 上抛 `m_sink->onRtnRfq`，复用既有 `TraderAdapter` 去重与路由，**不改动 `IParserSpi`/`IParserStub` 虚表与引擎路由**。
2. **`ForQuoteSysID` 按交易所填写**：`ctp_rfq::wireForQuoteSysId` 纯函数决定 wire 值；默认 `rfq_omit_forquotesysid_exchanges="CFFEX"`（显式配置整体替换）；CFFEX 时 `req.ForQuoteSysID` 留空且不记录 `state.rfqId`（避免无效回声比对），`rfqId` 仅作内部关联令牌。
3. **CFFEX 窗口内连续报价覆盖**：OQM 新增 `rfq_cffex_continuous_covers`（Schema + Loader，默认 `true`）；当 CFFEX 合约已有健康在场连续 pair 且价量满足义务、通道就绪、无风控拦截时，直接记尾置终态 **`RfqState::CoveredByContinuous`**（写入 `sentMs`、计入 `sentTotal`/`onTimeTotal` 与内部 `coveredTotal`、释放切换预算、立即进 `_completed` 完成环不滞留 `_active`，**不撤换连续 pair、不发新单、不占每秒发送预算**）；否则回落发送专用 `quoteInsertRfq`（CFFEX wire 上 `ForQuoteSysID` 为空），同样满足窗口内报价认定。前端 `rfqShared.ts` 终态集合与绿色徽标同步。
4. **Esunny `OnRtnEnquiry` 两处修正**：`EsunnyRfqRules.h::normalizeRfqDirect` 将 `'N'`/未知归一化为 `0`（`'B'→66`、`'S'→83` 保持与 `WTSRfqInfo`/前端一致）；`getExchangeOf` 未命中时 `LL_WARN` 并跳过，**不再回退拼接无交易所前缀的裸码**；`stdCode` 优先取 `getFullCode()`，否则 `exchg + "." + fwCode`。

### （3）验证（Linux ext4）
- 新增 `TestUnits` 用例 `test_rfq_v63_gateway.cpp`（CtpRfqRules / EsunnyRfqRules / 注入 `FakeMdApi` 的 `CtpMdRfqSession` 离线测试：过滤与分批、流控重试、重连重订阅、回调透传、基础数据迟到重试、长批间休眠即时 `stop` 与 `stop` 幂等）；
- 更新 `test_quote_pair_lifecycle`（CFFEX 覆盖/关闭开关回落/通道未就绪不误覆盖/非 CFFEX 不覆盖）、`test_async_event_processor`（`CoveredByContinuous` 预算与指标守恒、进完成环）、`test_oqm_config_loader`（新键 Schema 与解析）及前端 `RfqPanel.test.tsx`；
- Linux ext4 全新构建目录实测结果：`CtpAndEsunny` + 契约 + v6.3 新增网关用例 **59/59**（其中 v6.3 新增 7/7）；全量 `TestUnits` **312 通过**，仅 4 条与本次无关的既有基线失败（`test_session.test_allday`、`test_shm.test_sharehelper`、`test_theta_grid.replay_ec_4d`、`test_theta_grid.replay_ec_4d_shadow_lifecycle`）；`TestUnitsUft` **20/20**；`ctest` **30/30**（0 失败）；Esunny 三组模块测试通过；ABI `124/124`；4 日回放 `exit=0`、`hard=0`、`default.golden` **56 行零 diff**；
- ASan/UBSan（含 LeakSanitizer）独立驱动（30 轮 MD 会话启动/重连/并发 `stop` 压测 + 2000 轮账本 `CoveredByContinuous` 预算守恒）与 ASan 版 `test_quote_pair_lifecycle`（含 CFFEX 覆盖用例）全部通过、零 Sanitizer 报告；
- 前端 `npm run check`（`tsc -b` + vitest **48/48** + `check_protocol_sync.py` `ts-only=0`）通过。

### （4）仍需外部窗口确认的事项（未实施）
- INE/GFEX 询价下发通道与 `ForQuoteSysID` 口径、SHFE/INE/GFEX `ForQuoteSysID` 细则、CFFEX 具体窗口秒数与在场连续单认定细则；
- 券商对同一做市权限账号开启独立第二个 MD 会话的限制（生产启用 `md_rfq_enabled` 建议同时配置 `md_rfq_instruments`/`md_rfq_products` 限定范围，避免非 OQM 管理合约询价计入 `Unsupported` 分母）；
- 远程同批发布与旧插件隔离、P5 实盘 Probe 与灰度（均未执行）。

---

## 10. 最终二次全量复核补充（2026-12-23，追加修复）

> 本节覆盖自 P0/P1（`e4802338`/`3004b838`/`8d36f540`）至 v6.3（`c4124b18`）全部询价相关提交链的最终交叉复核。复核确认以下关键项**已正确闭环**，并新发现并修复了 **2 个 P3/P4.1 遗留的非 v6.3 缺陷**。

### （1）复核确认无误的关键边界
- **ABI/vtable 纯尾置**：`ITraderSpi::onRtnRfq`、`ITraderApi::quoteInsertRfq`、`IHftStraCtx::stra_is_quote_cancel_in_flight`/`stra_quote_rfq`、`HftStrategy::on_rfq`、`ITrdNotifySink::on_rfq` 均为纯尾置默认实现；`ITraderApi`/`IHftStraCtx`/`HftStrategy` 的虚析构均位于类声明顶部，新虚函数在尾部 `};`/`protected:` 之前，未挪动任何既有槽位。`WTSRfqInfo` 为独立 POD，未改 `WTS*` 既有布局。
- **RFQ pair 撤单与 `BT_FORQUOTE`**：RFQ pair 与连续 pair 共用 `TraderAdapter::doQuoteCancel` → `_trader_api->quoteAction`（非普通 `orderAction`），`action` 用 `quoteEntrustID` 由插件私有 quote 状态解析 `QuoteSysID`/`OrderId`；`TraderCTP::quoteAction` 与 `TraderEsunny::quoteAction` 均不读取 `BusinessType`，`BT_FORQUOTE` 不会把撤单误路由到普通报单接口。
- **Esunny `quoteInsertRfq` 与回声核验**：`EnquiryNo` 限长 `< sizeof(char[21])` 拒绝超长后 `-1` 失败关闭并由 `TraderAdapter` 回滚；`ReplaceId = DSTAR_API_REPLACE_NORMAL(0)`（普通报价、非 CFFEX 顶单替换，与填 `EnquiryNo` 不冲突）；回声核验带 `!snapshot.definition.rfqId.empty()` 且 `!echoNo.empty()` 双重守卫并仅作用于去重后的真实更新（`pushUpdate || pushTerminal`），交易所回报不带 `EnquiryNo` 时不会误报。
- **CTP `ForQuoteSysID` 回声与长度**：`ForQuoteSysID` 类型为 `TThostFtdcOrderSysIDType`（`char[21]`），发送侧 `sizeof` 限长一致；仅非空且不一致时打 `LL_ERROR`，不伪造终态。
- **账本/预算与 `CoveredByContinuous`**：切换预算由账本 `budgetCharged`/`_chargedCount` 单源维护，`Quoted` 与全部终态（含 `CoveredByContinuous`）自动释放；`CoveredByContinuous` 立即进 4096 完成环不滞留 `_active`，`keyByPair` 只扫 `_active` 且生产无调用方，连续 pair 后续成交/撤单不会被误归因到已覆盖 RFQ。
- **AEP 队列有界与日志限频**：`_rfq_queue` 容量 4096、溢出返回 `false` 并计数；AEP 队列满日志有 5s CAS 节流。

### （2）本次新发现并修复的 2 个遗留缺陷
1. **AEP trader 洪峰下 RFQ 队列饿死（P3 引入，严重度：高，生产开启 RFQ 后高回报负载下会丢询价）**
   - 根因：`OptionAsyncEventProcessor::worker_loop` 第 1 步 trader 批次按 `kTraderBatchQuota=256` 打满 `events`；第 1b 步 RFQ 排空外层条件却写成 `events.size() < kTraderBatchQuota`，导致 trader 队列积压 ≥256 时该条件恒为 `false`（每拍 0 条 RFQ 被消费），而 MD overflow/ring（步 2/3 按 `BATCH_CAPACITY=1024` 判断）照常流动。持续委托/成交回报负载下 `_rfq_queue` 只进不出，最终 4096 溢出丢弃真实询价。
   - 修复：第 1b 步改为**独立预留 `kRfqBatchQuota=64` 配额**（条件改为 `consumed < _rfq_queue.size() && consumed < kRfqBatchQuota && events.size() < BATCH_CAPACITY`），trader 满配额 256 后仍保证 RFQ 每拍 64 条吞吐（256+64=320 << 1024，不挤占 MD 预留空间），FIFO 顺序不变。
   - 红→绿证据：新增 `test_rfq_not_starved_by_trader_flood`（先用标记回调阻塞 worker，预置 4096 trader 积压 + 128 RFQ 后放行），旧代码实测在第 **4096** 个 trader 处理完才交付第 128 个 RFQ（测试断言 `512` 失败、进程退出码 1）；修复后精确在第 **512** 个 trader 时交付完全部 128 个 RFQ，且 128 个 `rfqId` 顺序严格 FIFO。
2. **会话/断链重置漏清部分期权 OQM 待回应队列（P4.1 F2 引入，严重度：中）**
   - 根因：`HftOptionStrategy::resetRfqSessionState` 原先遍历 `_grid->getAllOptions()`（`OptionData` 内是 `weak_ptr` `m_tradingData`）加 `_otg->getAllUnderlyingTradingData()`，而 `findOqmForCode` 与 `setRfqHooks` 的真源是 `_otg` 的 `m_tblOptionTradingData` 和 `m_tblUnderlyingTradingData`。若某 OQM 仅存在于 `_otg` 表中（或 `OptionData` 已提前绑定 `TradingData` 导致 `onAddOption` 提前 return 未入库等不一致场景），其 `m_rfqQueue` 不会被清空，但 `_rfqLedger` 预算却被 `resetBudgetTracking()` 清掉，造成账本与 OQM 队列状态分叉（残留 RFQ 后续仍可能被发出）。
   - 修复：新增 `OptionTradingGrid::resetRfqPendingAll()`（非虚函数，不改布局/vtable），按指针去重遍历 `_otg` 两个真源表调用各 OQM `resetRfqPending()`（同步通知 `Canceled` 终态给账本）；策略层再并上 `_grid` 弱引用兜底遍历（`resetRfqPending` 幂等）。补充 `testOtgResetRfqPendingAllCoversBothTables` 单测覆盖 2 个期权 OQM + 1 个 UTD OQM（全部清空、`Canceled` 通知到位、零误发单）。

### （3）附带卫生改进与参数死键治理（2026-12-23 文档复核追加）
- `HftOptionStrategy::on_rfq` 在 AEP 入队失败（队列满/停止）时与 AEP 内部日志一致增加 **5s CAS 节流**，避免极端询价风暴在回报回调线程刷大量重复 `LL_ERROR`。
- **参数审计发现 `rfq_warn_ms` 原为零运行时消费者的死参数**：Loader 解析并收敛 `[0, window)` 后无其他代码读取，UI 紧急预警硬编码 `waitMs > 2000`。本次将其接入快照 `rfqObligation.warnMs` 并下发前端，统一用于 `RfqPanel`“已等待ms”标红与紧急计数、`StatusBanner` 紧急灯（紧急判定 = `isRfqPending && (remainMs < 1000 || waitMs > rfq_warn_ms)`），并在 Loader 越界收敛时补 WARN；仅 `orderManager.option.rfq_warn_ms` 生效（已补 `test_uibridge`/`test_oqm_config_loader`/vitest 用例）。
- **运维/配置/部署文档同步更新**：修正 `docs/OPTION_CONFIG_GUIDE.md`、`docs/OPTION_OPS_MANUAL.md`、`docs/DEPLOY.md`、`docs/README.md`、`README.md`、`src/WtOptionCore/README.md`、UI `USER-MANUAL.md` 中缺失的原生报价/RFQ 说明与过时默认值（如缺键安全默认 `buy_sell`、`cancel_ack_timeout_ms=5000ms`），补全量纲（ms vs s、价格绝对单位 vs 跳数、每腿手数 vs 双边合计）、`orderManager.option` 策略级 RFQ 真源、`md_rfq_*` 网关校验盲区、SDK `.so` 无前缀命名与同目录要求、灰度与回退 SOP；并修正运维手册 `QMODE` 单合约命令笔误为 `QMODES,<code>,<mode>`。

### （4）本轮复核最终验证（Linux ext4 全新构建目录 `/root/build/rfq_final`，基线含 `4971b064`）
- 全链 Release 构建（Runners、`WtCore`/`WtUftCore`/`WtBtCore`/`WtOptionCore`/`WtFutuCore`、全部活动插件、全部 `test_*`、`TestUnits`/`TestUnitsUft`）通过；
- RFQ/双柜台契约/v6.3 网关定向用例 **59/59**；全量 `TestUnits` **332 通过、仅 1 条既有失败**（`test_session.test_allday`，`src/TestUnits/test_session.cpp:13` 的 `minuteToTime(1440)==0` 既有纯时间换算断言，与 RFQ 无关）；`TestUnitsUft` **20/20**；`ctest` **30/30**；Esunny 三组模块测试通过；ABI **124/124**；
- 4 日回放 `exit=0`、`hard=0`、`default.golden` **56 行零 diff**；
- ASan/UBSan（`-fno-omit-frame-pointer`）：含 OTG 重置用例的 `test_quote_pair_lifecycle` 全通过；链接 ASan 版 `libWtOptionCore.so` 的独立驱动覆盖 RFQ 洪峰配额（精确 512）与 4096 满队列溢出计数（4096 接收 + 4 drop + stop 全量排空 4097 条交付）通过、零 Sanitizer 报告；
- 前端 `npm run check`（`tsc -b` + vitest **48/48** + `ts-only=0`）通过。

---

## 11. P4.2 RFQ 参数作用域与读取真源收敛（2026-12-23）

> 针对参数审计发现的“`orderManager.future` 下同名键 schema 放行却被静默忽略、`rfq_response_window_ms` 双处读取不一致、标的承接被期权 `quote_style` 绑架、`submitRfq` 开关拒绝误标 `Rejected: queue full`、UI `remainMs` 与账本 `onTimeTotal` 窗口字段不统一”五项耦合陷阱，从代码契约上根治（而非仅靠文档提醒）。生产默认 `buy_sell` + `enable_rfq_response=false` 完全不变。

### （1）收敛后的契约与实现
1. **Schema 硬分层**（`ComponentSchemas.h`）：拆出 `oqmStrategyRfqOnly()`（`enable_rfq_response`、`rfq_response_window_ms`、`rfq_max_inflight_replaces`、`rfq_max_responses_per_sec`、`rfq_warn_ms`）仅并入 `oqmOption()`（`orderManager.option`）；`orderManager.future` 用 `oqmCommon()`，只含 5 个 OQM 本地键（`rfq_min_hold_ms`、`rfq_max_spread`、`rfq_min_qty`、`rfq_pair_counts_as_continuous`、`rfq_cffex_continuous_covers`）。这 5 个策略键写在 `orderManager.future` 下会判 `unknown_key`（`unknownKeys` 计入）并被 `OqmConfigLoader` 再发明确 WARN（提示移到 `orderManager.option`），且 **Loader 不读取其值**。已全量扫描仓库 51 个受跟踪 `.yaml`，无一在 `future` 下使用这些键，零迁移成本。
2. **窗口与总开关单源同步注入**：
   - `OptionQuoteManager::Config::applyRfqSharedPolicy(windowMs, enable)` 统一写入窗口与总开关并复核 `minHold < window`（越界收敛 `0.5*window`）；策略在解析 `_optionOqmCfg`/`_futureOqmCfg` 后立即对 `_futureOqmCfg` 同步，并在 `setupCTG` 通过新增非虚函数 `OptionTradingGrid::setRfqSharedPolicy` 注入所有现有 OQM，同时由 `applyRfqHooks`（新建 OQM、`setRfqHooks`、`rewireOqmSenders` 共用路径）持续应用到后续新建 OQM。本地 `minHold` 与 `maxSpread` 等在满足 `< window` 时保持不变。
   - UI `buildUiSnapshot` 逐行 `remainMs` 改为用 `e.windowMs` 计算（与账本 `onTimeTotal` 判定字段完全一致）；人工 `RFQRESPOND` 超时判断也改用迁移前拷出的 `entryWindowMs`。
3. **门禁分层与原因分类准确化**：
   - `OptionQuoteManager::rfqResponseEnabled()` 单一口径判定标的 OQM 是否承接（`enable && quote_style==QS_PAIRED && quoting_config_valid && m_sendRfqQuote`）；
   - `handleRfqOnWorker` 先查策略总开关（关 → `Unsupported` `enable_rfq_response=false (orderManager.option)`），再查 OQM 是否存在，再查 `rfqResponseEnabled()`（不满足 → `Unsupported` `target OQM RFQ not enabled...`），再查切换预算（`BlockedByRateLimit`），最后 `submitRfq`（失败仅对应真实队列满 ≥64/重复/同活跃 key，`Rejected` reason 改为 `OQM RFQ queue full (>=64) or duplicate/active key`）。**标的不再被期权 `quote_style` 额外门禁串扰**（总开关本身仍受 `orderManager.option` 须 `quoting_mode: quote` 的 Loader 安全规则约束）；
   - `handleRfqCommand`：人工 `RFQIGNORE` 移至模式/总开关门禁之前执行（非终态条目始终可人工停止/结清）；人工 `RFQRESPOND` 依次检查策略总开关 + 目标 OQM `rfqResponseEnabled()`。

### （2）测试与回归门禁
- `test_oqm_config_loader` 新增 `test_rfq_policy_scope_single_source`（option 侧 5 键 `unknown=0` 生效、future 侧 5 键 `unknown=5` 且 WARN 且不读取、future 本地 5 键合法、`applyRfqSharedPolicy` 收敛 `minHold` 保留本地价差/数量）；原有 `test_config_schema`、`test_oqm_config_loader` 通过；
- `test_quote_pair_lifecycle` 新增 `testRfqSharedPolicyPropagationToAllOqms`（先建 UTD OQM 后设 master 政策、后建 option OQM 经 `applyRfqHooks` 自动同步、`rewireOqmSenders` 后仍保持、本地 `minHold=6000` 在 master `4000` 下收敛且 `maxSpread=2.5` 保留、`buy_sell` OQM 不承接）；
- Linux ext4 全链 Release 重编（含 `run_config_validator`、全部 `test_*`）通过：定向 59/59、`TestUnits` **340 通过仅 1 条既有 `test_session.test_allday`**、`TestUnitsUft` **20/20**、`ctest` **30/30**、ABI **124/124**、4 日回放 `default.golden` 零 diff；ASan/UBSan 下 `test_quote_pair_lifecycle` 与 `test_oqm_config_loader` 全部通过；
- 端到端 `run_config_validator` 实测：按手册 §5.3.5 示例组装的 `params` 输出 **`errors=0 warnings=0 unknown=0 deprecated=0`**（退出码 0）；把 5 个策略键改放到 `orderManager.future` 后输出 **`errors=0 warnings=5 unknown=5 deprecated=0`**（5 键全部报出，但注意该工具在 WARN 级 `unknown` 下**退出码仍为 0**，已同步在配置指南 §1.2/§5.3.1 提醒脚本必须检查摘要文本而非只看退出码）。
