# WtOptionCore 原生报价（CTP / Esunny）与询价回应（RFQ）全链路设计方案

- **日期**：2026-12-21
- **版本**：**v6.3（2026-12-22 官方 SDK 头文件与《CTP客户端开发指南》勘误版；§0.7 为最新权威口径）**
- **状态**：**P0 工具与 P1 已合并 `master`（`8d36f540`）并部署（`20261221_152816_ef7e16cb`）；复审确认 P1.1 阻断项（须先于 P2 完成）与 P0 实测前待修项，P2–P5 待实施**（详见 **§0.6、§9** 与优化方案）
- **评审准绳**：**以实际生产业务目标与实盘柜台语义为准，严禁为适配 SimNow 仿真环境而放松业务逻辑**；丢终态/回报延迟时必须保守冻结，不自动查询、不自动解冻、不合成终态、不超时丢弃
- **生产原则**：在目标柜台开通 quote 权限并完成授权 Probe 验证前，生产配置**始终保持 `buy_sell`**、`enable_rfq_response: false`；`maxLossPerDay=500000` 等风控参数不随本方案调整；`m_cancelStuck` 保持保守冻结
- **关联文档**：
  - `quote-rfq-optimization-plan-2026-12-21.md`（**后续详细优化改进方案：P1.1 → P0 → P2 → P3 → P4 → P5 → 工程治理**）
  - `quote-rfq-p0-p1-implementation-2026-12-21.md`（**P0/P1 实施、验证、复核勘误与部署记录**）
  - `quote-vs-buysell-mode-design-2026-12-13.md`（`quote` / `buy_sell` 双模式基础架构 v2）
  - `ui-migration-design-2026-11-16.md`（UI Bridge / 快照协议 v2.1）
  - `docs/CANCEL_REJECT_CONTRACT_PLAN_2026-12-20.md`（撤单被拒归一契约）

---

## 0. 深入复核与终审修正记录

### 0.1 v1 → v2 修正（8 项）

1. **RFQ 载体独立化**：不再用 `onPushQuote(WTSEntrust*)` 类型滥用承载询价，新增独立 POD `WTSRfqInfo` 与 `ITraderSpi::onRtnRfq`。
2. **ABI 爆炸半径显式化**：`ITraderApi`/`ITraderSpi` 被 HFT 与 UFT 共用，新增虚函数必须 HFT+UFT 全链同批重编；`check_abi_headers.py` 不覆盖 `WtCore` 头文件，需补充 `nm`/vtable 核对。
3. **CTP 插件边界**：`SubscribeForQuoteRsp` 仅在 MD API，需先实测 TD 是否直推询价，不预设 `TraderCTP` 可直接接收。
4. **Probe 能力边界**：CTP 与 Esunny 权限结构均无 `CanQuote` 字段，只读预检无法证明报价权限已开通。
5. **存量连续报价不能事后绑定 RFQ**：回应必须发送带 `ForQuoteSysID`/`EnquiryNo` 的新 pair，并由单合约仲裁器串行切换。
6. **防止双管理器发单振荡**：OQM 保持唯一发单出口，引入单合约意图仲裁。
7. **线程与字段细节**：策略侧仅入队 AEP 控制事件；Esunny `EnquiryNo` 为字符串；补充做市席位实测项。
8. **连续报价覆盖率风险**：撤旧重发时延（仿真实测最长约 6s）列为可行性硬指标；UI 增加节流与审计门禁。

### 0.2 v2 → v3 终审新增修正（6 项，含安全关键项）

| # | v2 残留问题 | 源码 / 交易所语义证据 | v3 终审修正 |
|---|---|---|---|
| 1 | **`ITraderApi::quoteInsertRfq` 默认回退 `quoteInsert` 会产生「假回应」** | 未覆写该接口的柜台会发出 `ForQuoteSysID=""` / `EnquiryNo=0` 的普通连续报价，策略却以为已完成 RFQ 回应，造成合规误判 | **默认实现改为 `return -1;`（失败关闭）**：`TraderAdapter` 回滚 pair 与预占量，`OptionRfqManager` 标记 `Unsupported/Rejected` 并告警；只有显式覆写且通过 Probe 的柜台才允许回应 |
| 2 | **同合约多笔 RFQ「去抖合并回应」在交易所语义下不成立** | CTP `ForQuoteSysID` 与 Esunny `EnquiryNo` 均只能填**一个**询价号；回应 RFQ#1 不代表已回应 RFQ#2 | 改为**按合约 FIFO / 截止时间优先的逐笔串行回应**，每个 `rfqId` 独立闭环；去抖仅用于合并计算与 UI 通知，**绝不合并交易所回应义务** |
| 3 | **RFQ pair 终态后才切回连续报价，造成不必要撤单 churn** | 已受理且挂在场上的 RFQ pair 本身也是有效双边报价（多数交易所可同时计入连续报价义务） | **活 RFQ pair 直接接管当前合约活跃 pair 角色**；仅在价格/数量偏离连续目标、RFQ 被拒/过期、成交/撤单终态或风控要求时才替换，减少空窗与撤单量 |
| 4 | **独立 `QuoteIntentArbiter` 易与 OQM 形成第三套状态机** | OQM 已有 `PairState`、`ReplacePending`、`hasUnresolvedQuoteState()`、`m_cancelStuck` 等完整不变量 | 仲裁逻辑**内嵌 OQM（或由其直接持有的轻量意图结构）**，复用现有 pair 生命周期；`QM_CLOSE`/`CloseOnly` 减仓与普通 delta 对冲单优先级最高，不受 RFQ 或 `_quoteSendBackoff` 阻塞 |
| 5 | **报价状态归一化缺少可执行字段规范，且在途闩锁可能双源漂移** | Esunny `DstarApiOfferField` 数量为 union（郑商所/上期所 `OrderQty` vs 其他所 `BuyOrderQty/SellOrderQty`）；适配器与插件 `cancelInFlight` 超时时可能不一致 | 明确合成腿字段映射、`FAIL` 映射与 `OnRtnOrder` 去重规则；明确**插件 `EsunnyQuoteState` 为物理在途真源**，适配器闩锁仅为去重缓存，遇 `AlreadyPending` 不误记新发送 |
| 6 | **基类名称、插件重编范围与 Probe 操作安全需精确化** | HFT 策略基类是 **`HftStrategy`**（`HftStrategyDefs.h:29`），非 `IHftStrategy`；同账号并行跑 Probe 会顶掉生产会话或误撤单 | 精确列出 `HftStrategy` 派生插件与同账号会话冲突风险；Probe 强制使用独立账号/会话或授权维护窗口，`--check-only` 严禁调用任何报单/报价/询价请求接口 |

### 0.3 v3 → v4 终审补充修正（8 项）

| # | v3 残留细节问题 | 源码 / 协议证据 | v4 修正 |
|---|---|---|---|
| 1 | **`WtCore::TraderAdapter` 报价腿剩余量存在「先状态后成交」重复扣减隐患** | `onPushOrder`（`TraderAdapter.cpp:2571-2574`）将 `bid/askRemaining` **绝对赋值**为 `orderInfo->getVolLeft()`；而 `onPushTrade`（`:2736`）又执行 `remaining = max(0, remaining - vol)`。当携带最新累计成交量的状态回报先于成交回报到达时，同一笔成交被扣两次（CTP 现存隐患，Esunny Offer+Match 同样触发） | **剩余量只认柜台累计口径**：报价腿 `remaining` 由 `onPushOrder` 的累计 `VolLeft` 唯一权威更新；`onPushTrade` 若需先行扣减，只能按该腿**累计成交量的增量**（`newCumMatch - prevCumMatch`）扣减，严禁直接 `remaining -= vol`；`rollbackQuoteLeg` 继续由 `rolledBack` 保证恰好一次 |
| 2 | **v3 §4.5 伪代码在 `B/C/D/7 + ErrCode != 0` 时会漏推终态** | 当本地尚未收到 `B`（已撤）时，交易所回报 `OrderState=B, ErrCode=81004`：状态 `B` 本身已是**订单已撤销的权威证明**，但 v3 伪代码第 3 步直接返回 `CancelRejected(REJECTED_LIVE)`，跳过了第 4 步终态推送，导致 pair 永久卡在 Live | 拆分两类：`status` 为终态（`7/B/C/D`）且 `ErrCode != 0` 时，**既要在未推过终态时推送该终态，又要上抛 `CancelRejected(ALREADY_TERMINAL)`**；仅 `status` 为 Live（`1/2/6`）且 `ErrCode != 0` 时才保持 pair 存活并判 `REJECTED_LIVE` |
| 3 | **Esunny 单边询价（`Direct=B/S`）与纯双边 `ReqOfferInsertNew` 的矛盾未说明** | `DstarApiEnquiryField` 带 `Direct`，但 `ReqOfferInsertNew` 必须同时填写买卖价量，**不存在单腿原生报价接口** | 明确 `WTSRfqInfo.direct` 首版仅作展示与审计元数据；CTP/Esunny 回应一律发送**合法双边报价**，严禁把单边询价转成普通单腿报单；若某交易所确有单边回应规则，须 Probe 单独证实后专项设计 |
| 4 | **`buy_sell` 模式下自动回应 RFQ 会导致「普通双腿 + 报价双腿」四腿叠加** | 生产当前为 `buy_sell`；若此时自动发 RFQ pair，同合约将同时存在 2 条普通单 + 2 条报价腿，造成敞口翻倍与自成交风险 | 新增配置 **`rfq_mode: observe \| auto`（默认 `observe`）**：`observe` 仅接收、记账与 UI 告警；`auto` **强制要求 `quoting_mode == quote`**，启动校验冲突即报错禁用，绝不混跑 |
| 5 | **「活 RFQ pair 直接复用为连续 pair」默认开启过于激进** | 部分交易所可能要求连续报价与询价回应分开认定，或 RFQ 回应价量不满足连续报价价差/数量义务 | 改为按交易所配置 **`rfq_pair_counts_as_continuous`（默认 `false`，Probe 证实后按品种开启）**；即使开启，也必须同时满足连续报价最大价差与最小数量义务才复用，否则在回应确认后按连续目标替换 |
| 6 | **缺少全策略 RFQ 突发限流与 WT 自身 `riskmon` 撤单上限核查** | 开盘可能出现跨数十个合约的询价风暴；远程 `tdtraders.yaml` 现有 `cancel_times_boundary: 20 / 10s`、`cancel_total_limits: 470`，`doQuoteCancel` 触发 `checkCancelLimits` 失败会直接造成 `CancelStuck` | 增加策略级 **RFQ 并发切换上限与每秒回应预算**（接入现有 `checkCancelLimits` / `RiskFilterChain`），超限排队或标记 `BlockedByRateLimit`；P0/P5 必须按期权做市实际报撤单量重新标定 `riskmon` 阈值 |
| 7 | **新增 `OrderTag::Rfq` 会撑爆 UI 固定长度数组** | `UiSnapshotView.h:275-276` 中 `liveByTag[4]` / `fillsByTag[4]` 固定大小为 4（`0=Unknown,1=MM,2=Hedge,3=Scanner`） | **不新增 `OrderTag` 枚举值**，RFQ 回应沿用 `OrderTag::MM`；RFQ 归属通过 `OptionRfqLedger` 的 `pairKey → rfqId` 独立关联 |
| 8 | **配置 Schema、`NS_WTP` 命名空间、账本内存上限与 UI 事件帧校验盲区** | `ComponentSchemas.h::oqmCommon()` 为严格 `KeySet`，新增键不注册会告警；`check_protocol_sync.py` **只扫描 `UiSnapshotBuilder.cpp`，不扫描 `UiBridge.cpp` 事件帧** | 新配置键全部注册进 `ComponentSchemas.h` 并补 schema 测试；`WTSRfqInfo` 置于 `NS_WTP` 内；`OptionRfqLedger` 限制单合约队列 64 条、全局环形 4096 条；`UiEventFrame` 增加显式 `rfqId/rfqStatus` 字段，并将 `UiBridge.cpp` 事件编码纳入协议检查或 `test_uibridge` + `dataReducer.test.ts` 双重钉住 |

### 0.4 v4 → v5 深入复核修正（6 项）

| # | v4 残留问题 / 用户澄清 | 源码 / 协议证据 | v5 修正 |
|---|---|---|---|
| 1 | **按用户澄清统一 `buy_sell` 与 RFQ 的职责边界，并保持 `quoting_mode` 单一模式真源** | 用户明确：`buy_sell` 原则上只做连续报价交易、不做回应询价（属模式职责划分，而非把四腿叠加本身当禁令）；v4 新增 `rfq_mode: observe\|auto` 会形成继 `quoting_mode` 之后的第二个模式开关，违背「`quoting_mode` 唯一路由真源」原则 | 删除 `rfq_mode`，改为单一布尔 **`enable_rfq_response`（默认 `false`）**：仅在 `quoting_mode == quote` 时有效；`buy_sell` 只做连续报价交易、不自动回应询价。两种模式下 RFQ 接收、记账与 UI 只读提示均可开启 |
| 2 | **v4 剩余量修订在现有 SPI 上不可实现，且 `_undone_qty` 双路径发散** | `WTSTradeInfo`（`WTSTradeDef.hpp:410-505`）**没有订单累计成交量字段**，`onPushTrade` 无法计算 `newCumMatch - prevCumMatch`；且 `WtCore::TraderAdapter::onPushTrade` **当前无成交 ID 去重**（`WtUftCore` 才有 `TradeIdDedup`）。若 `onPushOrder` 与 `onPushTrade` 同时写 `remaining` 和 `_undone_qty`，乱序/漏推时两条路径必然漂移 | **报价腿剩余量单源写入**：`bid/askRemaining` 仅由 `onPushOrder` 的柜台累计 `VolLeft` 更新；每次剩余量或终态变化时，在 `_mtx_quotes` 内按**带符号剩余量差值** `s*(newRem - oldRem)` 同步 `updateUndone`（幂等，重复推送差值为 0）；`onPushTrade` 对报价腿**不再触碰** `remaining`/`_undone_qty`，仅做持仓/统计/回报。另评估为 `WtCore::onPushTrade` 增加有界 `(TradingDay, Exchange, TradeID)` 去重（空 `TradeID` 跳过，须验证四日回放 golden 零 diff） |
| 3 | **未区分「未受理插入被拒」与「受理后异常失败」** | 若报价已被受理（`insertAccepted=true`）并在撤单/在途期间收到 `FAIL('8')`，v4 第 2 步会再次触发 `onRspEntrust(WEC_ORDERINSERT)`，误增 OQM 插入拒单计数并触发错误的 insert-retry | `FAIL('8')` 时：**仅 `!insertAccepted` 才报 `InsertRejected`**；已受理后失败走**异常终态**（推送 `WOS_Canceled + setError(true)` 触发 `rollbackQuoteLeg` + 告警），不重复计插入拒单 |
| 4 | **`check_protocol_sync.py` 扩展是必选项而非可选项，否则前端检查必挂** | 该脚本 `ts_fields()` 用正则扫描**整个 `types.ts`** 的所有字段名（含事件接口）；若 `types.ts` 新增 `rfqId/rfqStatus` 而脚本仍只扫 `UiSnapshotBuilder.cpp`，`ts-only` 检查**必然非空退出 1** | 将「**同步扩展 `check_protocol_sync.py` 同时扫描 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp` 的 `w.key/nullable/numOrNull`**」列为 P4 必做项，并以 `test_uibridge` + `dataReducer.test.ts` 双重验证 |
| 5 | **手动 `RFQRESPOND,<rfqKey>` 命令定价来源与幂等性未明确** | 若采用浏览器 Ticket 价格，可能使用过期行情或绕过策略定价；重复点击或回应已过期询价会重复发单 | 明确 `RFQRESPOND,<rfqKey>` **只传 `rfqId`，价格由策略 worker 按当前 theo/pricer 与风控实时计算**，复用 OQM 仲裁与 `stra_quote_rfq` 路径；已过期/已回应/在途 `rfqId` 幂等拒绝并回 `Ack.err`；`readonly:false` + 二次确认 + 审计 |
| 6 | **回放验证边界需诚实标注** | 现有四日回放数据集不含 RFQ 事件，`HftMocker` 也无 RFQ 行情注入源 | 现有回放仅用于证明**零回归**；RFQ 接收、仲裁、超时、回应与成交归属由模块单测 / `TestUnits`（Mock `ITraderApi` + AEP 事件注入 + `HftMocker::stra_quote_rfq`）专项覆盖 |

### 0.5 v5 → v6 终审收尾修正（3 项）

| # | v5 需精确化的实现细节 | 源码证据 | v6 终稿修正 |
|---|---|---|---|
| 1 | **`updateUndone` 调用必须在 `_mtx_quotes` 锁外** | `TraderAdapter::updateUndone`（`TraderAdapter.cpp:529-537`）内部无锁且调用 `WTSLogger::log_dyn` 输出日志；既有 `quote()`（`:1502-1509`）与 `rollbackQuoteLeg()`（`:1321-1347`）均在**释放 `_mtx_quotes` 后**才调用 `updateUndone` | 明确为：**在 `_mtx_quotes` 内原子更新 `remaining/terminal` 并算出带符号 `delta`，释放 `_mtx_quotes` 后再调用 `updateUndone`**，杜绝持锁日志 IO 与潜在锁序反转 |
| 2 | **HFT 报价对与 UFT 普通单的 `FAIL('8')` 语义不可互相套用** | UFT 普通单（`EsunnyOrderTracker`，`eb19a242`）在 `1/2` 时不调用空的 `onRspEntrust(WEC_NONE)`、不扣 `undoneQty`，因此后续 `8(FAIL)` **必须**报 `onRspEntrust(WEC_ORDERINSERT)` 以扣减 `undoneQty`；而 HFT 原生 pair（`EsunnyQuoteState`）在 `quote()` 时已预占双腿剩余量，受理后 `FAIL` 应走 `onPushOrder` 异常终态回滚 | 在 §4.5 显式注明两者差异，禁止后续重构时为「统一」而把 HFT 已受理 `FAIL` 改回报插入拒单，或把 UFT 普通单改为不报 |
| 3 | **成交去重与回放/快照的边界** | `WtCore::TraderAdapter::onRspTrades`（`:2146`）负责登录快照补账，独立于 `onPushTrade`（`:2626`）；`WtBtCore` 回测走 `HftMocker`，不经过 `WtCore::TraderAdapter` | 明确 `onPushTrade` 去重仅作用于实时成交推送，不影响 `onRspTrades` 快照；四日回放 golden 用于验证共享头文件/策略代码零回归 |

### 0.6 v6.1 → v6.2 生产语义深入复核修正（2026-12-21 复审）

> 本节记录 P0/P1 入库并对两路独立代码审查逐条源码复核后的修正。**凡 v6.1 与 v6.2 冲突之处，以 v6.2 为准。**

| # | v6.1 / P0 / P1 残留问题 | 源码 / 环境证据 | v6.2 修正 |
|---|---|---|---|
| 1 | **移除 `"FORCE"` 时未定义 `AlreadyPending` 契约，丢终态时清闩锁空转** | `TraderEsunny::quoteAction` 硬编码 `beginCancel(..., false)`，在途时返回 `-1`（`TraderEsunny.cpp:1441-1447`）；`doQuoteCancel` 误清 `cancelInFlight=false`（`TraderAdapter.cpp:1407`）；OQM `sent=false` 不增 `cancelAttempts`（`OptionQuoteManager.cpp:1412-1421`），永远进不了 `m_cancelStuck`；`cancelAll` 漏报活 pair（`TraderAdapter.cpp:1654`） | **不恢复 `"FORCE"`、不强制重发、不超时丢弃**：明确 `0=已发送 / 1=AlreadyPending / <0=同步失败`；`AlreadyPending` 保持适配器与 OQM 双层在途闩锁、不重复计物理撤单；等待预算耗尽仍无终态则进入 `m_cancelStuck` 保守冻结并告警；`cancelAll` 不遗漏在途 pair |
| 2 | **真实 Esunny `OnRspOrderDelete` 报价分支丢 `action`** | `TraderEsunny.cpp:1816` 调 `onTraderError(err)` 未传 `action`，被 `TraderAdapter.cpp:2795` 丢弃 | 明确 P1 仅完成**适配器入口归一**；真实 Esunny 网关补传带腿 `UserTag` 的 `action` 列为 **P2 必做项**，不再宣称真实网关已完全一致 |
| 3 | **`quoteRfq` / `channelId` 无界 `wt_strcpy` 栈溢出** | `TraderAdapter.cpp:1545` 写栈上 `rfqId[64]`、`:2848` 写 `channelId[32]`；`wt_strcpy` 默认 `strlen+memcpy`（`WTSMarcos.h:94-99`） | 列为 **P1.1 阻断项**：入口限长校验（`strnlen < sizeof(buf)`）+ 有界拷贝 |
| 4 | **RFQ 去重键跨日/跨合约误杀，`_rfq_inbox` 只写不读** | `TraderAdapter.cpp:2852` 仅用 `channelId\|rfqId`，无 `stdCode`/交易日且跨日不清除，命中无日志丢弃；`_rfq_inbox` 无消费者；TD 线程做堆分配与 `LL_INFO` 日志 | 定义全局唯一 `rfqKey = (tradingDay, stdCode, rfqId)`；跨交易日清理去重记忆；移除死缓冲或提供正式消费者；回报线程仅短锁拷贝；明确未知合约透传审计策略 |
| 5 | **同步回调重入双回滚、`doQuoteCancel` ABA、`onPushOrder` 终态双标** | `submitQuotePair`（`:1549-1579`）遇同步拒单 `<0` 可双回滚；`doQuoteCancel`（`:1404-1410`）锁外回写无 `cancelAttempt` 校验；`'4'/'a'` 非终态若 `VolLeft=0` 被永久误杀（`isAlive()` 为 true），`AllTraded(VolLeft>0)` 漏判 | 列为 **P1.1 阻断项**：attempt 校验防 ABA；同步重入恰好一次回滚；显式终态集合判定，非终态 `VolLeft=0` 保持预占并告警 |
| 6 | **Esunny 共享 `Offer.OrderId` 与 `_orderids` 冲突** | `TraderAdapter.cpp:2407-2434` 假定 1 个 `OrderID`=1 笔订单，合成双腿共享 `Offer.OrderId` 会把卖腿当重复推送 | 列入 **P2**：合成腿使用带方向后缀的唯一 ID，或 `TraderAdapter` 对 `WOF_QUOTE` 按 `localid` 去重 |
| 7 | **P0 探针实测前安全与正确性缺陷** | CTP 缺 `QP_PASS/QP_AUTHCODE/QP_APPID`、默认 `ActiveProbe`、未知参数不失败关闭、git 跟踪旧 `QuoteProbe*` 二进制、90s 截断；两探针数据竞争；`EsunnyQuoteProbe` detached 线程 UAF（`:201-205, 363-366`）；`TradeRight` 打印 `48/49/50`；`ReqSettlementInfoConfirm` 为会话写操作 | 列为**步骤 A 前阻断项**：环境变量凭据、默认只读 + 未知参数失败关闭、线程 `join`/同步、字符权限映射、日志脱敏、清理旧二进制；报告显式区分会话握手写操作 |
| 8 | **`nm` 对 `dlopen` 架构的核验无效，单测未覆盖 SPI** | `EsunnyQuoteProbe` 经 `dlopen/dlsym` 调用 SDK，二进制本就不会出现 Dstar 动态符号；`test_probe_check_only` 仅测孤立 Guard/格式化 | 废弃 `nm` 作为 P0 安全证据，改为 **Mock `CThostFtdcTraderApi` / `IDstarTradeApi` vtable 拦截测试**，并接入可选 CTest 门禁 |
| 9 | **P0 / P3 / P5 时序矛盾，CTP RFQ 通道预检不可达** | P3 依赖 P0 通道结论，P5 却排步骤 A；`ReqQryForQuote` 为投资者维度查询（含 `InvestorID/InvestUnitID`），Probe 无 MD 会话，10s TD 监听不能裁决路由 | 步骤 A 仅做连通性/合约/权限基线；CTP RFQ 路由以**券商确认 + 交易时段 TD/MD 长窗口对比抓包**为准，不阻塞 P1.1/P2，作为 P3 CTP 接收实现的前置输入 |
| 10 | **`QuoteEvent` 单 `kind` 无法表达双动作，`sink->on_order` 丢错误标记** | `EsunnyQuoteState.h:71-76` 单枚举无法同时“推终态 + 报 `CancelRejected`”；`TraderAdapter.cpp:2646` 丢弃 `hasError/stateMsg` | P2 扩展 `QuoteEvent` 携带 `pushTerminal + cancelRejectType`；明确异常终态向 OQM 传递错误/告警的唯一入口，避免双终态路径 |
| 11 | **AEP `isControl` 无界绕过与 RFQ 防风暴冲突** | `OptionAsyncEventProcessor.cpp:312-342` 控制事件绕过 `kMaxTraderQueue` 进入无界 `std::vector` | `AsyncEvent::Rfq` **不直接复用无界 `isControl`**，定义独立有界队列 + 溢出审计/告警策略 |
| 12 | **发布 SOP 与 ABI 同批红线冲突，远程旧插件未隔离** | `docs/OPTION_OPS_MANUAL.md:158-180` 仅晋升 `libWtOptionCore.so`，而 `WtCore` 静态内嵌于 `WtRunner`；远程仍有 5 月/7 月/9 月旧 `Trader*.so`；`check_abi_headers.py` 不覆盖 `.hpp`/`WtCore` | 列入**工程治理**：更新 SOP 与 `deploy-futu.sh`，同批部署 `WtRunner/WtUftRunner` 与活动插件；备份后隔离非活动旧 `Trader*.so`；补 `nm -DC` vtable 抽查与 harness 重编门禁 |

### 0.7 v6.2 → v6.3 官方 SDK 头文件与开发指南勘误（2026-12-22）

> 本节依据仓库内**官方 SDK 头文件原文注释（GBK 解码）**与**上期所官方《CTP客户端开发指南 V3.5-中文.pdf》**（`src/WtQuoteProbe/`）直接核验得出。**凡早期版本中“CTP 询价 TD/MD 路由待实测二选一”“`ForQuoteSysID` 一律必填”“存量连续报价一律不能算 RFQ 回应”等表述与 §0.7 冲突的，一律以 §0.7 为准。**

#### （1）CTP 询价下发通道：按交易所分流，不是二选一

官方《CTP客户端开发指南 V3.5》p.27 §4.1.6「订阅和接收询价」原文：

- **上期所（SHFE）& 中金所（CFFEX）**：**询价流通过交易接口（TD）传输**。“做市商接收询价**不需要订阅**，因为服务端在做市商登录交易接口时对其账号进行身份验证，并根据其在交易所的权限，发送对应合约的询价。”p.44 §4.2.10 补充：“交易接口中有做市商权限的账号在登录系统之后会自动接收到投资者的询价……接收询价的函数是 `OnRtnForQuoteRsp`。”
- **大商所（DCE）& 郑商所（CZCE）**：**询价流通过行情接口（MD）传输**。“投资者仍是通过交易接口进行询价。而做市商则**必须先订阅投资者询价**，服务端才会转发询价流。”订阅接口为 MD `SubscribeForQuoteRsp` / `UnSubscribeForQuoteRsp`，回调为 MD `OnRtnForQuoteRsp`。

头文件交叉佐证（`src/API/CTP6.3.15/`）：

- `ThostFtdcTraderApi.h:305`：`OnRtnForQuoteRsp`（注释 `///询价通知`）；TD 侧**没有** `SubscribeForQuoteRsp`。
- `ThostFtdcMdApi.h:74,144,150`：MD 侧 `OnRtnForQuoteRsp`、`SubscribeForQuoteRsp`（`///订阅询价`）、`UnSubscribeForQuoteRsp`。
- `ThostFtdcUserApiStruct.h:4026`：`CThostFtdcForQuoteRspField`（注释 `///发给做市商的询价请求`），字段为 `TradingDay / InstrumentID / ForQuoteSysID / ForQuoteTime / ActionDay / ExchangeID`（无方向字段，双边回应 `direct=0`）。
- **切勿混用** `ReqQryForQuote`/`OnRspQryForQuote`（`ThostFtdcUserApiStruct.h:3475,3527`）：其返回 `CThostFtdcForQuoteField`（含 `InvestorID`、`ForQuoteRef`、`ForQuoteStatus`=`FQST_*`），查的是**本投资者自己发出的询价记录**，不是发给做市商的询价。

#### （2）`ForQuoteSysID` 与 CFFEX 义务认定分交易所规则（PDF p.45 原文）

> “自 v6.3.6 版本开始，报价的接口新增 `ForQuoteSysID`；**接入大商所和郑商所**的做市商进行报价时应将收到的询价请求（`OnRtnForQuoteRsp`）中的询价编号（`ForQuoteSysID`）填入报价域中；交易所将依据该字段对做市商的报价义务完成率进行统计。**注意：接入中金所的做市商不需要填入此字段**。中金所判定做市商报价/应价义务完成率的规则是，在交易所发送投资者询价请求给做市商之后一段时间内（交易所指定，比如 1 分钟内）做市商是否对该合约进行报价，如果有则记为完成义务，如果没有则记为没有完成义务。”

由此修正 v6.2 两条统一假设：

1. **`ForQuoteSysID` 不再一刀切填写**：`DCE`、`CZCE` **必须填**；`CFFEX` **不填**（wire 上 `req.ForQuoteSysID` 留空）；其余交易所（`SHFE`/`INE`/`GFEX`）默认填（CTP v6.3.6 仅点名 CFFEX 豁免），可用网关参数 `rfq_omit_forquotesysid_exchanges` 覆盖调整（`TraderCTP` 参数，非 OQM 参数）。
2. **CFFEX 窗口内连续报价可满足义务**：CFFEX 认定义务的粒度是「合约 + 询价后规定时间窗内是否发生报价」，不要求绑定 `ForQuoteSysID`。因此：
   - 若 CFFEX 合约当前已有**健康在场连续 pair**（双腿活跃、未在撤单/拒单处理、未 `presumedDead`、价量满足 `rfq_max_spread`/`rfq_min_qty`、通道就绪、无风控拦截、无 CloseOnly 活动），OQM 直接以尾置终态 **`CoveredByContinuous`** 结清该笔 RFQ（保留连续 pair 的 `bidId/askId` 供审计，**不撤换连续 pair、不发新单、不占每秒发送预算**；账本写入 `sentMs`、计入 `sentTotal`/`onTimeTotal`、自动释放切换预算，并立即进入有界 `_completed` 完成环，不滞留 `_active`）；
   - 若无合规连续 pair 在场（或配置 `rfq_cffex_continuous_covers: false` 关闭覆盖），OQM 回落发送**专用原生报价 pair**（`quoteInsertRfq`，wire 上 `ForQuoteSysID` 为空）——该报价动作同样发生在询价后窗口内，满足 CFFEX 认定；
   - `TraderAdapter` 的 pair 归因按 `QuoteRef`/`userTag`/本地 ID，不依赖 `OnRtnQuote.ForQuoteSysID`，故 CFFEX wire 留空不影响订单跟踪；CTP 网关 `state.rfqId` 仅在 wire 实际填了 `ForQuoteSysID` 时记录，避免无意义的回声告警。
3. **报价回报与子单本地号差异（PDF p.45，运维/实现注意）**：
   - **DCE 期货报价、CFFEX 期权报价**只保证收到**第一笔 `OnRtnQuote`（状态“未成交”）**，后续状态不再更新 → 必须继续以子单 `OnRtnOrder` 为主要状态/成交依据（本框架现状即如此，不得改为依赖 `OnRtnQuote` 推断后续成交/撤单）；
   - 双边报价的子单 `OrderLocalID` 在 **CZCE 和 CFFEX 相同**、在 **DCE 不同** → 归属必须依赖 `userTag`/`Reference` 与本地 ID 映射，不得跨腿假定 `OrderLocalID` 唯一（现状符合）。
   - 另注（PDF p.44）：中金所股指期权业务规则上投资者询价间隔不低于 60s（60s 内交易所只接收不处理），做市商侧仍按本框架 `rfq_response_window_ms` 尽快回应。

#### （3）Esunny 询价实现机制核验

- **下发通道：交易接口（TD）通知流，非行情接口**：`OnRtnEnquiry` 仅声明于 `IDstarTradeSpi`（`src/API/API_V1.0.1.19/DstarTradeApi.h:122`，注释 `///询价通知`）；行情接口 `DstarQuoteApi.h` 全部回调只有 `OnApiReady/OnDisconnect/OnError/OnRspCommodity/OnRspContract/OnRtnQuote`，**没有任何询价接口**。
- **服务端主动推送、无需按合约订阅**：
  - 与 `OnRtnOrder`、`OnRtnMatch` 一样走 TCP 通知流（Notice Stream）；
  - `SetSubscribeStartId`（`DstarTradeApi.h:174`）：`-1`=从最新开始订阅、`0`=从头、`>0`=指定流号；生产 `TraderEsunny.cpp:1172` 在 `Init` 前调用 `SetSubscribeStartId(-1)`，**从最新开始、不重放历史询价**（避免启动时拉入开盘前已过期询价）；
  - `SetRealTimeDataFilter` 仅 `0=不过滤任何数据` / `-1=过滤所有实时数据`（`DstarTradeApiDataType.h:92-96`）；生产 `TraderEsunny` 未调用，默认 `0` 不过滤，**询价通知不会被行情/数据过滤器屏蔽**。
- **载荷字段与回应**（`DstarTradeApiStruct.h` `DstarApiEnquiryField`）：
  - `ContractNo`（合约编号，**载荷不带 `ExchangeId`**）、`Direct`（`DstarApiDirectType`）、`EnquiryNo`（`DstarApiSystemNoType = char[21]`，不透明系统字符串，可能含前导零，严禁 `strtoul`）；
  - `Direct` 取值（`DstarTradeApiDataType.h:163-165`）：`'B'` 买方向、`'S'` 卖方向、**`'N'`（`DSTAR_API_DIRECT_ALL`）全部/双边**；
  - 回应报价在 `ReqOfferInsertNew`（`DstarApiReqOfferInsertNewField`）填写 `EnquiryNo` 字符串；连续报价该字段保持空串 `""`（不是 `"0"`）。`ReqOfferInsertNew` 才有 `BuyOrderQty/SellOrderQty/ReplaceId`，继续使用它正确。
  - `DstarTradeApiError.h` 中 `10000049~10000052`（如 `10000050 不满足询价间隔`、`10000052 场上有合理报价，不能询价`）混含**投资者发起询价侧**语义，做市商回应侧不硬编码拦截错误码。

#### （4）v6.3 代码落实与配置键汇总

| 修正点 | 落实位置 | 行为 |
|---|---|---|
| CTP TD 接收（SHFE/CFFEX） | `TraderCTP::OnRtnForQuoteRsp` → `emitRfqInfo(..., "TD")` | 免订阅直推，统一解析 `stdCode`、上抛 `m_sink->onRtnRfq` |
| CTP MD 接收（DCE/CZCE，需 `SubscribeForQuoteRsp`） | 新增 `CtpMdRfqSession`（`src/TraderCTP/CtpMdRfqSession.h/.cpp`）+ `TraderCTP::startMdRfqSession` | **不走 `ParserCTP`/`IParserSpi` 跨模块路由**（避免改动 `IParserSpi`/`IParserStub` vtable 及多 parser→trader 映射歧义）；在 `TraderCTP` 内建立**独立 `CThostFtdcMdApi` 会话**（独立 SPI 类避免与 `CThostFtdcTraderSpi` 同名回调冲突；独立 `md_rfq/` 流目录避免 `.con` 冲突），订阅后经**同一 `emitRfqInfo` 与同一 `m_sink->onRtnRfq`** 进入 `TraderAdapter`（与 TD 天然按 `channelId|day|stdCode|rfqId` 去重，且直接复用 HFT `TraderAdapter → on_rfq` 链路）。默认关闭，不影响 `buy_sell` 生产。 |
| MD 订阅范围/流控/重连 | `CtpMdRfqSession` + `CtpRfqRules.h` | 默认交易所 `DCE,CZCE`；支持 `md_rfq_products` 品种过滤、`md_rfq_options_only`、`md_rfq_instruments` 显式合约列表（非空时优先于交易所枚举）；默认 1000 合约/批、1 批/秒、流控返回非 0 重试 3 次；重连登录后按新 epoch 自动重订阅；基础数据未就绪空列表延迟重试；默认每 300s 周期重订阅覆盖盘中新上市合约；`stop()` 幂等、CV 即时唤醒、先 `RegisterSpi(nullptr)` 后 `Release()` 且在锁外执行。 |
| `ForQuoteSysID` 按交易所规则 | `TraderCTP::quoteInsertRfq` / `quoteInsertImpl` / `ctp_rfq::wireForQuoteSysId` | DCE/CZCE 填、CFFEX 默认豁免不填；`rfq_omit_forquotesysid_exchanges` 参数可整体覆盖默认豁免集（默认 `"CFFEX"`） |
| Esunny `'N'` 与未知交易所保护 | `EsunnyRfqRules.h` + `TraderEsunny::OnRtnEnquiry` | `Direct`：`'B'→66('B')`、`'S'→83('S')`（与 `WTSRfqInfo` 及前端 `rfqDirectLabel` 一致）、**`'N'`/未知→`0`**；交易所未知（合约快照未命中）时 `LL_WARN` 并**跳过，不拼裸码**；命中后 `stdCode` 优先取 `m_bdMgr->getContract(...)->getFullCode()`，否则 `exchg + "." + fwCode`（与 `makeOrderInfo` 映射路径一致） |
| CFFEX 连续覆盖状态 | `OptionRfqLedger.h`（`RfqState::CoveredByContinuous` 尾置）、`OptionQuoteManager`、`rfqShared.ts` | 新枚举尾置不改既有值；前端终态集合与绿色徽标已同步，`tsc -b`/vitest 覆盖 |

**新增网关 `TraderCTP` 参数（写在 `traders` 对应 CTP 交易通道配置中；全部默认不影响生产）：**

| 参数 | 默认值 | 说明 |
|---|---|---|
| `md_rfq_enabled` | `false` | MD 询价会话总开关；为 `false` 时完全不创建 MD API/线程/连接 |
| `md_rfq_front` | 空（字符串或数组） | MD 前置地址（如 `tcp://...:...`）；启用开关但地址为空时会话不启动并打 `LL_WARN`，绝不从 TD 地址猜测端口 |
| `md_rfq_module` | `"thostmduserapi_se"` | MD API 动态库名（同 `ParserCTP` `ctpmodule` 约定） |
| `md_rfq_exchanges` | `"DCE,CZCE"` | 枚举订阅的交易所列表（仅在该开关启用且未指定 `md_rfq_instruments` 时使用） |
| `md_rfq_products` | `""`（不过滤） | 品种白名单（如 `"m,CZCE.AP"`，支持裸品种 `"m"` 或 `"EXCH.prod"`），用于把订阅范围收敛到策略报价品种 |
| `md_rfq_instruments` | 空（字符串或数组） | 显式合约代码列表（支持 `"DCE.m2605-C-3000"` 或裸码，自动去交易所前缀并去重）；**非空时替代交易所枚举，且不依赖基础数据快照是否就绪** |
| `md_rfq_options_only` | `false` | `true` 时仅订阅期权类合约 |
| `md_rfq_batch_size` / `md_rfq_batch_interval_ms` | `1000` / `1000` | 订阅分批大小与批间间隔 ms（构造函数内收敛到 `[1,2000]`、`>=0`） |
| `md_rfq_periodic_sec` | `300` | 周期重订阅秒数（覆盖盘中新上市合约）；`0`=仅在登录/重连时订阅 |
| `rfq_omit_forquotesysid_exchanges` | `"CFFEX"` | 在 wire 上豁免填写 `ForQuoteSysID` 的交易所集合；显式配置时整体替换（设 `""` 表示全部不豁免） |

> **生产配置强约束**：
> 1. `md_rfq_enabled` 只有在明确交易 DCE/CZCE 品种、且策略侧 `quoting_mode: quote` + `enable_rfq_response: true` 灰度开启时才需要打开；`buy_sell` 下即使误开 `md_rfq_enabled`，策略 `handleRfqOnWorker` 也会将询价标 `Unsupported` 仅作审计、绝不自动回应。
> 2. **必须用 `md_rfq_instruments` 或 `md_rfq_products` 将 MD 订阅范围限制在本策略 OQM 管理的合约/品种内**：否则同所非本策略管理合约的投资者询价也会经 `onRtnRfq` 进入账本并记为 `Unsupported`（设计保留的审计口径），拉低 `responseRate`/`onTimeRate` 分母。建议生产优先用 `md_rfq_instruments` 精确列出管理合约（订阅即时完成、不依赖枚举快照）。
> 3. 独立 MD 会话会多占用一个柜台 MD 登录会话，需确认券商允许多 MD 会话与做市权限账号的询价订阅（属 P5 授权窗口确认项；这也是 `ParserCTP` 复用方案之外的权衡——本方案换取零 vtable 改动、HFT 单链路直达与独立隔离）。

#### （5）仍需 P5 实盘/券商确认的外部项（未在本轮代码中假定完成）

1. **INE（上能源）与 GFEX（广期所）的询价下发通道**：PDF V3.5 成文早于广期所，未列 INE/GFEX；默认 `md_rfq_exchanges` 不含二者。若策略需交易 INE/GFEX 询价回应，先在授权窗口通过 Probe/抓包确认其走 TD 还是 MD 及是否需填 `ForQuoteSysID`，再调整 `md_rfq_exchanges`/`md_rfq_omit_forquotesysid_exchanges`。
2. **SHFE/INE/GFEX 的 `ForQuoteSysID` 填写口径**：默认按“非 CFFEX 豁免集即填”处理，P5 结合柜台回报与交易所义务统计确认。
3. **CFFEX 窗口认定的精确细则**：交易所给定的具体窗口秒数、在场连续单是否无需窗口内新报价动作即足额认定、以及 CFFEX 连续报价价差/数量义务细则，以券商/交易所文件与 P5 实测为准；若认定要求窗口内必须新发出报价动作，置 `rfq_cffex_continuous_covers: false` 即可逐笔发送窗口内新报价 pair。

---

## 1. 目标与范围

### 1.1 目标

1. **`TraderAdapter` 与柜台彻底解耦**：同一套 `WtCore::TraderAdapter` + `WtOptionCore` 代码同时支持 CTP 与 Esunny 原生双边报价，不感知柜台回调名、子单/合并回报差异或私有 ID 格式。
2. **同时覆盖两类做市商报价义务**：
   - **连续双边报价（Continuous Quote）**：交易时段内持续提供符合价差/数量要求的买卖双边报价；
   - **询价回应报价（RFQ Response）**：接收市场询价（RFQ）并在规定时间窗内完成带询价标识的回应报价。
3. **可观测与可兜底**：UI 端提供连续报价义务与 RFQ 接收/回应/超时/被拒的实时提示、审计与人工接管入口。
4. **安全降级**：柜台未开放 quote 功能时，依据官方 API 文档完成实现与 Mock/回放验证，不阻塞交付，也不冒险开启生产 quote。

### 1.2 非目标与接口边界（首版不做）

- 不引入公共 `WTSQuoteInfo`，**不修改任何既有虚函数签名，不改变既有 `WTS*` 对象内存布局**；
- 新增接口仅限尾置带默认实现的虚函数与独立新 POD：
  - `Includes`：新增 `WTSRfqInfo`（独立头文件 `WTSRfqDef.hpp`，不改既有类大小）；
  - `ITraderSpi::onRtnRfq(const WTSRfqInfo*)`（默认 `{}`，指针仅在同步调用期有效，接收方必须拷贝）；
  - `ITraderApi::quoteInsertRfq(...)`（**默认 `return -1;`，失败关闭**）；
  - `IHftStraCtx::stra_quote_rfq(...)`（默认返回 `{0,0}`）；
  - `ITrdNotifySink` / `HftStrategy::on_rfq(const WTSRfqInfo*)`（默认 `{}`）；
- **二进制纪律**：凡改动 `ITraderApi.h` / `ITraderSpi` / `WTSTypes.h` / `HftStrategyDefs.h`，**所有可能被加载的 `Trader*.so`（HFT 与 UFT 共用）、`WtCore`、`WtUftCore`、`WtBtCore`、`WtRunner`、`WtUftRunner` 及所有 `HftStrategy` 派生策略插件（`WtOptionCore`、`WtHftStraFact`、各 `Test*` harness）必须同批重编**；部署目录中未重编的旧插件必须隔离或移除，严禁新旧混跑；
- 不在首版启用中金所 `ReplaceId` 原子顶单或 Esunny UDP 报价（首版统一走 TCP + 撤旧确认后重发）；
- 不改变 `WtFutuCore` / `WtUftCore` 现有 `stra_quote` 业务行为（仅随公共头重编验证）；
- 不支持单腿原生报价或 quote 失败自动 fallback 到普通买卖单；
- **模式职责与配置默认**：延续 **`quoting_mode` 单一模式真源**，不新增并列模式开关。`buy_sell` 原则上只做连续报价交易、不做回应询价；`quote` 模式支持连续报价与询价回应。新增 **`enable_rfq_response: bool`（默认 `false`）**，仅在 `quoting_mode == quote` 时有效（`buy_sell` 下配置 `true` 时校验告警并强制关闭）；两种模式下 RFQ 接收、记账与 UI 只读提示均可开启。

### 1.3 仿真环境与生产业务目标边界（强制评审原则）

1. **SimNow 只是验证工具，不是业务目标**：当前测试环境为 SimNow 仿真，经常出现终态回报丢失、回报延迟、账户资金不足（`20018`）与批量行情时间戳滞后；这些在实盘生产中属于不可接受或需单独诊断的柜台/账户问题。**所有状态机、风控与测试验收以实际生产业务目标和实盘柜台语义为准，严禁为适配 SimNow 而修改业务逻辑。**
2. **仿真中证明设计合理、必须保留的行为**：
   - 撤单终态丢失/延迟时保守冻结（`m_cancelStuck` / zombie halt）、抑制新报价、持续告警；**不自动查询、不自动解冻、不合成已撤终态、不超时丢弃**；
   - `20029/81004` 重复撤单或已终态后撤单被拒时归类 `WCRT_ALREADY_TERMINAL`，不误判插入失败、不重复回滚；
   - 开盘行情/波动率数据异常时 CTG purge 与 L1 数据集门禁拒拟合；同向连续成交触发 `SIDE_FILL_BREAKER`。
3. **不得通过改业务逻辑去适配的仿真现象**：SimNow 账户资金不足、批量行情时间戳滞后导致的 backlog 告警、仿真撮合流动性不足等；如需改进，仅在账户运维或框架诊断层处理，不放宽策略风控与状态守恒约束。
4. **测试验收基准**：断言订单/预占/持仓守恒、幂等、去重与保守冻结正确，**不以“SimNow 运行零 `CancelStuck` / 零 `CANCEL-UNCONFIRMED` / 高成交率”作为通过标准**。

---

## 2. 柜台 API 能力对照与证据

### 2.1 CTP（`src/API/CTP6.3.15`）与 Esunny V10（`src/API/API_V1.0.1.19`）

| 能力 | CTP 6.3.15 | Esunny V10（1.0.1.19） | 当前插件实现状态 |
|---|---|---|---|
| **连续报价请求** | `ReqQuoteInsert(CThostFtdcInputQuoteField*)`：`QuoteRef` + `BidOrderRef`/`AskOrderRef` + `BidPrice/AskPrice` + `BidVolume/AskVolume` | `ReqOfferInsertNew(DstarApiReqOfferInsertNewField*)`：`Reference` + `BuyOrderQty/SellOrderQty`(uint16) + `BuyPrice/SellPrice` + `EnquiryNo=0` + `ReplaceId=0` | CTP 已实现；Esunny 已实现骨架 |
| **报价撤销** | `ReqQuoteAction`：`QuoteRef`（可选 `QuoteSysID`），严禁误填子单 `OrderSysID` | **无独立报价撤单接口**，复用 `ReqOrderDelete`：以 **`OrderId`（必填）** 定位，`Reference`/`SystemNo` 待实测 | CTP 已实现；Esunny 已实现（`AwaitingOrderId` 延迟重试） |
| **报价状态回报** | `OnRtnQuote` + 子单 `OnRtnOrder`（按 `BidOrderRef`/`AskOrderRef` 映射双腿） | `OnRspOffer` / `OnRtnOffer`（合并回报：双腿价格、`BuyMatchQty/SellMatchQty`、`OrderState`、`ErrCode`）+ 可能的子单 `OnRtnOrder` | CTP 已接 `onPushOrder`；Esunny 误用 `WTSEntrust` 调空的 `onPushQuote`，状态断裂 |
| **报价插入被拒** | `OnRspQuoteInsert` / `OnErrRtnQuoteInsert` / `OnRtnQuote(InsertRejected)` | `OnRspOfferInsert.ErrCode != 0` / `OnRtnOffer(FAIL)` | CTP 已实现双腿幂等通知；Esunny 部分实现 |
| **报价撤单被拒** | `OnRspQuoteAction` / `OnErrRtnQuoteAction` / `OnRtnQuote(CancelRejected)` | `OnRspOrderDelete.ErrCode != 0` / `OnRtnOffer`（状态不变 + `ErrCode`） | CTP 仅清适配器闩锁未通知 OQM；Esunny 被 `terminal` 短路吞掉或误判为插入失败 |
| **询价接收（RFQ In）** | **`CThostFtdcMdApi::SubscribeForQuoteRsp`**（仅 MD API）+ `OnRtnForQuoteRsp(CThostFtdcForQuoteRspField*)`（MD/TD SPI 均声明，含 `ForQuoteSysID/InstrumentID/ForQuoteTime`，**无方向**）；TD `ReqQryForQuote` 查询 | `OnRtnEnquiry(DstarApiEnquiryField{ContractNo, Direct, EnquiryNo})`（有方向 `B/S`，`EnquiryNo` 为 `char[21]`） | **均未实现**；CTP 需先确认 TD 是否直推询价 |
| **询价回应（RFQ Out）** | `ReqQuoteInsert` 时回填 **`InputQuoteField.ForQuoteSysID`**（单值） | `ReqOfferInsertNew` 时回填 **`EnquiryNo`（`char[21]` 字符串，单值）** | **均未实现** |
| **顶单/替换** | 撤旧 `ReqQuoteAction` + 新发 `ReqQuoteInsert` | 首版撤旧重发；中金所可选 `ReplaceId`（`0`普通 / `1`顶最近 / `>1`顶指定） | 首版统一撤旧重发 |

### 2.2 交易所规则与错误码约束

- **通用约束**：限价单、一买一卖、卖价 > 买价、投机属性、做市商权限、品种支持双边报价、自成交保护（STP）。
- **等量约束（需重点注意）**：`EsunnyQuoteState::requiresEqualQuoteQuantity` 当前仅覆盖 `CZCE || SHFE`，但易盛 `DstarTradeApiError.h` 在**广期所（`:775`）与大商所（`:1066`）**均列出 `10040060 双边报价指令两腿委托数量相等`。设计默认 **CZCE / SHFE / DCE / GFEX 按等量处理**，CFFEX 支持不等量；最终以目标品种 Probe 实测为准。
- **数量上限**：Esunny `BuyOrderQty/SellOrderQty` 为 `DstarApiU16QuantityType`（`uint16_t`），本地必须校验 `1 <= qty <= 65535`，防止静默截断。
- **席位与做市义务**：Esunny 远程 12-07 实测指定 `seatindex=1` 触发 `20033 席位异常`（1164 次），改 `seatindex=0` 轮询；期权做市报价是否要求绑定特定做市席位（`SeatIndex`/`UpSeatNo`）必须实测。广期所另有 `10000049~10000052`（询价合约/间隔/已处理/已有合理报价）与 `10040086~10040092`（做市商保护冻结/频率限制）。

---

## 3. `WtCore::TraderAdapter` 柜台解耦设计

### 3.1 统一报价事件契约（Gateway → Adapter）

无论底层是 CTP 还是 Esunny，柜台插件只通过以下 **5 个 SPI 入口**（4 个既有 + 1 个新增 RFQ）与 `TraderAdapter` 交互：

| 业务事件 | 统一 SPI 入口 | 载荷约定 |
|---|---|---|
| **报价腿状态更新 / 终态** | `onPushOrder(WTSOrderInfo*)` | `OrderFlag = WOF_QUOTE`；`UserTag` = 该腿独立框架 tag；携带 `Direction/Offset/Price/Volume/VolTraded/VolLeft/OrderState`。CTP 直接由子单 `OnRtnOrder` 构造；Esunny 由 `OnRspOffer`/`OnRtnOffer` **合成买、卖两条 `WTSOrderInfo`** |
| **报价插入被拒** | `onRspEntrust(WTSEntrust*, WTSError*)` | `err = WEC_ORDERINSERT`；`entrust` 带该腿 `UserTag`、`WOF_QUOTE`、有效 `ContractInfo`、方向/开平/价量 |
| **报价撤单被拒** | `onTraderError(WTSError*, void*)` | `err = WEC_ORDERCANCEL`；`pData = WTSEntrustAction*`，带任一报价腿 `UserTag` 与合约（旧 `onRspEntrust(..., WEC_ORDERCANCEL)` 必须转入同一 `handleQuoteCancelReject`） |
| **实际成交** | `onPushTrade(WTSTradeInfo*)` | 唯一成交入账来源；`UserTag` 必须归属到具体买腿或卖腿；柜台私有 `Reference/OrderId` 不上传 |
| **询价通知（新增）** | `onRtnRfq(const WTSRfqInfo*)` | 独立 POD：`rfqId`（柜台原始询价号字符串）、`stdCode`、`direct`（`0`=双边询价，`'B'`/`'S'`=单边询价）、`exchTimeMs`、`recvMs`、`channelId` |

`WTSRfqInfo` 定义（独立新头文件 `src/Includes/WTSRfqDef.hpp`，不改变任何既有类布局）：

```cpp
NS_WTP_BEGIN
struct WTSRfqInfo
{
    char        rfqId[64];      // CTP ForQuoteSysID / Esunny EnquiryNo（不透明字符串，<= 20 字符）
    char        stdCode[64];    // 框架标准合约代码（如 SHFE.cu2701C70000）
    int32_t     direct = 0;     // 0=双边询价（CTP），'B'/'S'=单边询价（Esunny）；首版仅作展示/审计元数据
    uint64_t    exchTimeMs = 0; // 交易所询价时间（可解析时填写，否则 0）
    uint64_t    recvMs = 0;     // 网关收到回调的本地时间戳
    char        channelId[32];  // 来源交易通道 ID
};
NS_WTP_END
```
> 注：CTP `ForQuoteSysID` / Esunny `EnquiryNo` 原始上限为 20 字符 + NUL，`rfqId[64]` 保留充足余量；CTP 与 Esunny 原生报价接口均只支持**双边报价**，`direct` 首版不用于生成单腿回应。

### 3.2 `TraderAdapter` 内部修订点

1. **报价撤单被拒统一处置**
   - 新增私有 `handleQuoteCancelReject(uint32_t localid, uint64_t pairKey)`，`onTraderError(WEC_ORDERCANCEL, action)` 与旧 `onRspEntrust(..., WEC_ORDERCANCEL)` 统一汇入：
     - 查 `_quotePairs[pairKey]`：若 `bidTerminal && askTerminal` → `WCRT_ALREADY_TERMINAL`（停止重试，等终态对账）；否则 → `WCRT_REJECTED_LIVE`（释放闩锁，允许新一次尝试）；
     - 清除 `pair.cancelInFlight = false`；
     - 调用 `sink->on_cancel_reject(localid, stdCode, resolvedType)`，使 OQM `onCancelRejected` 对 CTP 与 Esunny 行为完全一致。
   - `handleCancelReject` 对报价腿直接路由到上述逻辑，不再落入普通单 `_orders` 未命中的 `UNKNOWN` 分支。
2. **RFQ 接收、唯一身份与转发（v6.2 修正）**
   - 全局唯一身份 **`rfqKey = (tradingDay, stdCode, rfqId)`**（必要时含 `channelId/direct`），贯穿适配器去重、`OptionRfqLedger`、OQM 关联与 UI 命令，禁止裸 `rfqId` 作为唯一键；
   - `TraderAdapter::onRtnRfq`：校验非空、定长数组 NUL 结尾与有界拷贝；去重记忆**按交易日清理**，避免跨日同号询价被静默丢弃；未知合约默认透传审计并标注 `contractKnown=false`，不得无声丢弃；
   - **移除只写不读的 `_rfq_inbox` 死缓冲**（或提供正式消费者）；回报线程仅做短锁拷贝与转发，避免在 TD 回调线程做无界堆分配与同步日志 IO；
   - 经 `ITrdNotifySink` / `HftStraContext` 新增的 `on_rfq(const WTSRfqInfo* rfq)`（默认空实现）转发给策略；`WtCore` 内其他 `ITrdNotifySink` 实现方（`WtArbiExecuter`、`WtDiffExecuter`、`WtLocalExecuter`）随 `WtCore` 重编。
3. **保留原 `quote(...)` 符号，新增 `quoteRfq(...)` 重载**
   - 不修改既有 `TraderAdapter::quote(const char*, double, double, double, double, int, WTSContractInfo*)` 签名；
   - 新增 `quoteRfq(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, const char* rfqId, WTSContractInfo* cInfo = NULL)`，内部与 `quote` 共享实现，建立 `QuotePairRecord`（私有扩展 `isRfqResponse` / `rfqId`）；`TraderAdapter.h` 变更需重编 `WtCore` 与 `TestUnits`。
4. **移除 `"FORCE"` 魔法字符串并定义 `AlreadyPending` 保守冻结契约（v6.2 修正）**
   - 不使用 `UserTag` 传递控制标志，**不恢复 `"FORCE"`，也不为看门狗新增强制物理重发**；`forceNewAttempt=false` 下插件拒绝重复发送 `ReqOrderDelete` 是正确行为；
   - 明确 `quoteAction` 返回契约：**`0=本次已发送`、`1=AlreadyPending（此前已在途，本次未发）`、`<0=同步失败`**；
   - `AlreadyPending` 时适配器**保持** `record.cancelInFlight=true`、不增 `cancelAttempt`、不写 `_cancel_time_cache`、不重复计物理撤单；OQM 保持 `pair.cancelInFlight=true / cancelPending=true`，**不进入 `cancelRetryPending` 空转**；
   - 等待超过超时/重试预算仍无终态 → 置 **`m_cancelStuck=true` 保守冻结并告警**，**不合成终态、不释放预占、不自动查询/解冻**；`cancelAll` 将 `AlreadyPending` pair 计入在途未确认集合，不得漏报或清闩锁；
   - 仅在真实终态回报或明确 `CancelRejected` 时清除在途/冻结。
5. **不假设子单回报存在，固化 `quoteEntrustID` 不透明边界**
   - `TraderAdapter` 只消费逐腿 `WTSOrderInfo`，不假设柜台一定推送独立子单 `OnRtnOrder`；
   - `quoteEntrustID` 由插件 `makeEntrustID` 生成并私有解析（CTP：`Front#Session#QuoteRef`；Esunny：`AccountIndex#UdpAuthCode#orderRef`），`TraderAdapter` 仅透传。
6. **报价腿剩余量单源写入 + `_undone_qty` 差值同步（修复现存重复扣减与双路径漂移）**
   - 现状缺陷一：`onPushOrder` 将 `bid/askRemaining` 绝对赋值为 `getVolLeft()`，而 `onPushTrade` 又相对执行 `remaining -= vol`；当含最新累计成交量的状态回报先于成交回报到达时，同一笔成交被扣两次；
   - 现状缺陷二：`WTSTradeInfo` 不携带订单累计成交量，且 `WtCore::TraderAdapter::onPushTrade` 无成交 ID 去重，无法依赖成交回报做幂等扣减；若 `onPushOrder` 只改 `remaining` 不同步 `_undone_qty`，漏推成交时聚合未完成量会漂移；
   - **修订（单源 + 差值 + 锁外更新）**：报价腿 `bid/askRemaining` **仅由 `onPushOrder` 的柜台累计 `VolLeft` 更新**；每次剩余量或终态变化时，**在 `_mtx_quotes` 内原子更新 `remaining/terminal` 并计算带符号差值 `delta = sign * (newRemaining - oldRemaining)`**（`bid sign=+1, ask sign=-1`，终态/回滚后 `newRemaining=0`），**释放 `_mtx_quotes` 后再调用 `updateUndone(stdCode, delta, true)`**（与既有 `quote()`/`rollbackQuoteLeg()` 锁纪律一致，严禁持锁日志 IO）——重复状态推送差值为 0，天然幂等；`onPushTrade` 对报价腿**不再修改** `remaining` 或 `_undone_qty`，仅更新持仓、成交统计、`sink->on_trade`、自成交检查与日志；`rollbackQuoteLeg` 复用同一差值逻辑并由 `bid/askRolledBack` 保证恰好一次；
   - **成交去重加固（列入 P2）**：参照 `WtUftCore::TradeIdDedup`，为 `WtCore::onPushTrade` 增加有界 `(TradingDay, Exchange, TradeID)` FIFO 去重（空 `TradeID` 跳过去重），防止柜台重复成交回报导致持仓/PnL 双记；**仅作用于实时成交回调，不影响 `onRspTrades` 登录快照补账**；合入前须跑四日回放确认 `default.golden` 零 diff。
7. **P1.1 内存安全、并发与终态健壮性约束（v6.2 新增，阻断 P2）**
   - **限长拷贝**：`quoteRfq` 拒绝 `strnlen(rfqId, 64) >= 64`；`onRtnRfq` 的 `channelId` 回退拷贝显式限长（`sizeof(channelId)-1`）或超长拒绝，严禁无界 `wt_strcpy` 写栈上定长数组；
   - **ABA 防护**：`doQuoteCancel` 锁内分配/记录 `cancelAttempt`，锁外 `quoteAction` 返回后及异步回调均校验 attempt 匹配，迟到旧 attempt 回报不得覆写新闩锁；
   - **同步重入防护**：`submitQuotePair` 在 `ret<0` 回滚前检查该腿 `rolledBack`/pair 终态，确保 `_undone_qty` 恰好回滚一次；同步已终态的 pair 不得作为活 pair 返回；未支持 RFQ 的柜台在建 pair 前失败关闭；
   - **显式终态集合**：报价腿仅对 `WOS_AllTraded`、`WOS_Canceled` 与确认错单终态置 `terminal/rolledBack`；`WOS_Submitting('a')` / `WOS_NotTraded_NotQueuing('4')` 即使 `VolLeft=0` 也保持预占并告警；`WOS_AllTraded` 强制 `newRemaining=0, terminal=true`；`isError()==true` 的报价腿必须回滚预占。

---

## 4. 连续报价与询价回应（RFQ）全链路设计

### 4.1 总体链路与线程模型

```text
┌─ 策略层 WtOptionCore（AEP worker 线程独占 OQM / RFQ 意图 / 网格）─────┐
│ HftOptionStrategy::on_rfq（回报线程）                                  │
│   └─ 仅拷贝 WTSRfqInfo → AEP.enqueue_rfq（控制类事件，永不丢弃）       │
│ AEP worker 线程：                                                      │
│   ├─ OptionQuoteManager（唯一发单出口 + 内嵌单合约意图仲裁）：         │
│   │    连续意图 vs RFQ FIFO 意图 → updatePair / quoteRfq / cancelPair  │
│   └─ OptionRfqLedger（纯账本，不发单）：逐笔 rfqId 状态、时延、义务统计 │
└──────────────────────────────┬────────────────────────────────────────┘
                               │ IHftStraCtx（stra_quote / stra_quote_rfq / stra_cancel_quote）
┌─ 上下文与适配器 WtCore ──────▼────────────────────────────────────────┐
│ HftStraContext / HftStraBaseCtx → TraderAdapter                       │
│   ├─ onRtnRfq → RfqInbox 去重 → sink->on_rfq                          │
│   ├─ quoteRfq → QuotePairRecord(isRfqResponse, rfqId)                 │
│   │     → _trader_api->quoteInsertRfq(bid, ask, rfqId)（默认 -1）      │
│   └─ onPushOrder(WOF_QUOTE) / onRspEntrust / onTraderError / onPushTrade│
└──────────────────────────────┬────────────────────────────────────────┘
                               │ ITraderApi / ITraderSpi
┌─ 柜台插件 TraderCTP / TraderEsunny ─▼─────────────────────────────────┐
│ CTP:    TD 免订阅直推（SHFE/CFFEX）+ MD SubscribeForQuoteRsp（DCE/CZCE）│
│         → onRtnRfq（v6.3 §0.7）；ForQuoteSysID 按交易所填写/豁免      │
│ Esunny: OnRtnEnquiry → onRtnRfq                                       │
│         quoteInsertRfq → 字符串拷贝 req.EnquiryNo = rfqId             │
│         OnRspOffer/OnRtnOffer → 合成双腿 WTSOrderInfo → onPushOrder   │
└──────────────────────────────┬────────────────────────────────────────┘
                        柜台 / 交易所（CZCE / SHFE / INE / DCE / GFEX / CFFEX）
```

**线程安全硬约束**：
- 柜台 SDK 回调线程（TD/MD）→ `TraderAdapter` → `HftStraContext` → `HftOptionStrategy::on_rfq` 全程**只做短锁拷贝与 AEP 入队**，不在回报线程做无界堆分配或同步日志 IO；
- **RFQ 有界队列（v6.2 修正）**：`AsyncEvent` 新增 `Rfq` 类型时**不直接纳入无界绕过的 `isControl`**（现有 `isControl` 可突破 `kMaxTraderQueue=65536` 进入无界 `std::vector`）；为 RFQ 定义独立有界容量、溢出审计与告警策略，防止询价风暴导致内存无界增长；
- OQM（含内嵌 RFQ 意图仲裁）与 `OptionRfqLedger` **只在 AEP worker 线程读写**，杜绝跨线程状态竞争。

### 4.2 RFQ 接收（柜台 → 策略）

1. **CTP 通道（v6.3 官方指南已定性，详见 §0.7）**：
   - `ReqQryForQuote` 为**投资者自身询价记录查询**（`CThostFtdcForQuoteField`），不能用来接收做市商询价（P0 旧 Probe 误读结论已在 v6.3 勘正）；
   - **SHFE/CFFEX**：走 **TD 免订阅直推**，由 `TraderCTP::OnRtnForQuoteRsp` 上抛；
   - **DCE/CZCE**：走 **MD `SubscribeForQuoteRsp` 订阅**，v6.3 落地 **方案 CTP-MD-2（`TraderCTP` 内独立 `CtpMdRfqSession`）**，复用 `m_sink->onRtnRfq` 直达 `TraderAdapter`，不改 `IParserSpi`/`IParserStub` 路由；
   - **INE/GFEX**：官方 V3.5 指南未列，仍需授权窗口实测确认后配置。
2. **Esunny 通道**：
   - 交易接口通知流 `IDstarTradeSpi::OnRtnEnquiry`（行情接口无此接口），`SetSubscribeStartId(-1)` 从最新订阅、默认 `SetRealTimeDataFilter(0)` 不过滤；
   - 覆写 `TraderEsunny::OnRtnEnquiry`，将 `EnquiryNo`（原样字符串）、`ContractNo` 经快照交易所映射的 `stdCode`（交易所未知则拒绝裸码跳过）、`Direct`（`'B'→66`、`'S'→83`、`'N'→0`）填入 `WTSRfqInfo`，调用 `m_Sink->onRtnRfq(&rfq)`（v6.3 §0.7）。

### 4.3 RFQ 回应（策略 → 柜台，时序安全且失败关闭）

1. **新增 `IHftStraCtx::stra_quote_rfq`**（带默认实现）：
   ```cpp
   virtual std::pair<uint32_t, uint32_t> stra_quote_rfq(
       const char* stdCode, double bidPrice, double bidQty,
       double askPrice, double askQty, const char* rfqId,
       const char* userTag = "")
   { return {0, 0}; }   // 未实现的上下文明确返回不支持
   ```
   - `HftStraBaseCtx` 实现该方法并调用 `TraderAdapter::quoteRfq`；`HftMocker` 提供带原生 pair 语义的 Mock 实现用于回放与单测（不得退化为无关联的 `stra_buy + stra_sell`）。
2. **新增 `ITraderApi::quoteInsertRfq`（默认失败关闭）**：
   ```cpp
   // ITraderApi.h（尾置默认实现：未覆写柜台明确拒绝，绝不发无询价号的假回应）
   virtual int quoteInsertRfq(WTSEntrust* /*bid*/, WTSEntrust* /*ask*/, const char* /*rfqId*/)
   { return -1; }
   ```
   - `TraderAdapter::quoteRfq` 在调用前生成独立的 `quoteEntrustID` 与双 `localid`，建立 `QuotePairRecord`（记录 `isRfqResponse=true, rfqId`），然后调用 `quoteInsertRfq`；若返回 `< 0`，回滚 pair 与预占量并返回 `{0,0}`；
   - **CTP** 覆写 `quoteInsertRfq`：复用 `quoteInsert` 全部逻辑，额外填入 `req.ForQuoteSysID = rfqId`；
   - **Esunny** 覆写 `quoteInsertRfq`：复用 `quoteInsert` 全部逻辑，**将 `rfqId` 作为字符串拷贝至 `req.EnquiryNo`**（`wt_strcpy(req.EnquiryNo, rfqId)`，严禁按整数 `strtoul` 解析），`Reference` 仍使用 `quoteEntrustID` 中的引用。

### 4.4 OQM 内嵌单合约意图仲裁与 RFQ 账本（核心修正）

#### （1）单合约唯一意图仲裁（内嵌 OQM，不另起第三套状态机）

- **存量连续报价不能直接算回应**：交易所认定 RFQ 回应通常要求报价在发送时即携带 `ForQuoteSysID` / `EnquiryNo`，已有 `EnquiryNo=0` 的连续 pair 无法事后补绑；
- **同合约通常只允许一个活 pair**：直接叠加第二个 RFQ pair 可能被拒或自成交；
- **多笔 RFQ 不可合并回应**：CTP/Esunny 单次报价只能携带一个询价号。同合约多笔 RFQ 进入**按合约 FIFO（或截止时间优先）队列**，逐笔回应、逐笔闭环；去抖仅合并定价计算与 UI 通知；
- **活 RFQ pair 有条件复用为连续 pair**：仅当按交易所配置 **`rfq_pair_counts_as_continuous: true`（默认 `false`，须 Probe 证实）**，且该 RFQ pair 的价差/数量同时满足连续报价义务时，才直接留场兼任连续 pair；否则在回应确认或 RFQ 窗口结束后按连续目标替换，避免义务漏计；
- **模式职责门禁**：`buy_sell` 原则上只做连续报价交易、不做回应询价（模式职责划分）；`enable_rfq_response`（默认 `false`）仅在 `quoting_mode == quote` 时有效，负责 RFQ 自动回应；两种模式下 RFQ 接收、记账与 UI 只读提示均可用；
- **全局限流防询价风暴**：除单合约 FIFO 外，设置策略级 `rfq_max_inflight_replaces`（并发切换合约数上限）与 `rfq_max_responses_per_sec`（每秒回应预算），统一接入 `checkCancelLimits` / `RiskFilterChain`；超预算的 RFQ 排队或标记 `BlockedByRateLimit`，防止跨合约询价风暴触发柜台流控或 WT `riskmon` 撤单上限（现有 `20 次/10s`、`470 次/日` 需在 P0/P5 按期权做市量重新标定）。

仲裁状态流转（复用 OQM `PairState` / `ReplacePending` / `m_cancelStuck`）：
1. **无待回应 RFQ**：执行现有连续报价 `updatePair` 逻辑；
2. **RFQ 出队**：
   - 先做 `enable_rfq_response == true` 与 `quoting_mode == quote` 门禁、有效期检查、全局限流预算与风控硬门禁（持仓、Delta/Vega、日亏、价格带、STP、通道状态）。被风控/限流拦截 → 标记 `BlockedByRisk` / `BlockedByRateLimit` 并 UI 告警，**绝不为凑回应率突破风控或流控**；
   - 若当前活跃 pair 已是该 `rfqId` 的回应 pair → 直接标记 `Quoted/Acked`；
   - 若当前活跃 pair 为连续 pair 或其他 RFQ pair → 下发撤单（`ReplacePending`），**待旧 pair 双腿安全终态后**调用 `stra_quote_rfq` 发出当前 `rfqId` 的回应 pair；统计切换空窗时长，若 `CancelStuck` 则冻结并告警，不强行叠加；
   - 等待期间若该 `rfqId` 已超过交易所回应窗口 → 标记 `Expired`，**不再发送过期询价号**，直接处理下一笔或恢复连续报价；
   - 若 `stra_quote_rfq` 返回 `{0,0}`（含柜台不支持 `quoteInsertRfq`）→ 标记 `Unsupported/Rejected`，进入 `_quoteSendBackoff` 并告警。
3. **RFQ pair 受理后**：
   - 若 `rfq_pair_counts_as_continuous == true` 且其价量满足连续义务，活跃 RFQ pair 直接留场兼任连续 pair；否则在回应确认/窗口结束后切回连续目标；当连续目标价/量偏离超过重报阈值、RFQ pair 成交/撤单终态、RFQ 被拒或风控要求时，由 OQM 正常 `updatePair` 替换；
   - 若 RFQ pair 被拒，区分「过期/已处理/重复询价」（禁止重发该 `rfqId`，处理下一笔）与「真实价格/风控拒单」（进入 pair 级退避）。

#### （2）`OptionRfqLedger` 逐笔状态机（纯账本）

`Received → Queued → Sending → Quoted(pairKey) → Acked / Filled / Canceled / Rejected / Expired / Unsupported / BlockedByRisk / BlockedByRateLimit / Manual`

- 每条 RFQ 以 **`rfqKey = (tradingDay, stdCode, rfqId)`** 唯一标识（v6.2 修正，禁止裸 `rfqId` 跨合约/跨日关联），独立记录 `recvMs`、首次回应 `sentMs`、柜台确认 `ackedMs`、终态 `doneMs` 与响应时延；
- 超过回应窗口（按交易所/品种配置，须以实盘规则为准）未发出或未确认，标记 `Expired` 并告警；
- **生产义务参数模型（v6.2 新增）**：按交易所/品种配置回应截止窗口、最小报价持续时间、最大价差、最小数量、交易时段与 `rfq_pair_counts_as_continuous` 规则，作为仲裁与 UI 义务计算的唯一依据；
- **内存与统计边界**：单合约待回应队列上限 64 条（溢出标记 `Expired/Overflow` 并审计），全局完成记录环形上限 4096 条；RFQ 回应订单沿用 `OrderTag::MM`（**不新增 `OrderTag` 枚举**，避免撑爆 UI 固定长度 `liveByTag[4]`/`fillsByTag[4]`），RFQ 归属由 `pairKey → rfqKey` 独立关联。

### 4.5 Esunny 报价状态归一化与在途判定规范（可执行细则）

1. **`OnRspOffer` / `OnRtnOffer` → 双腿 `WTSOrderInfo` 字段映射**：
   - **买腿**：`UserTag = pair.buy.userTag`，`Direction = WDT_LONG`，`Offset = pair.buy.offset`，`Price = BuyPrice`，`Volume = (exchg=="CZCE"||exchg=="SHFE") ? OrderQty : BuyOrderQty`，`VolTraded = BuyMatchQty`，`VolLeft = max(0, Volume - VolTraded)`；
   - **卖腿**：`UserTag = pair.sell.userTag`，`Direction = WDT_SHORT`，`Offset = pair.sell.offset`，`Price = SellPrice`，`Volume = (exchg=="CZCE"||exchg=="SHFE") ? OrderQty : SellOrderQty`，`VolTraded = SellMatchQty`，`VolLeft = max(0, Volume - VolTraded)`；
   - **共有字段**：`OrderFlag = WOF_QUOTE`，`OrderID = Offer.OrderId`（若已知子单独立 `OrderId` 则填子单 ID），`stateMsg` 附带 `ErrCode`；
   - **状态映射**：`'7' → WOS_AllTraded`；`'B'/'C'/'D' → WOS_Canceled`；`'8' → WOS_Canceled + setError(true)`（且 `VolLeft=0`）；`'1'/'2' → WOS_NotTraded_Queuing`；`'6' → WOS_PartTraded_Queuing`。
2. **`EsunnyQuoteState::onOffer` 判定顺序（修正原缺陷）**：
   ```text
   1) 按 Reference / OrderId 定位 pair（未知名单只记日志，不猜测）
   2) 若 status == FAIL('8')：
        若 !insertAccepted 且未通知过 insertFail → InsertRejected（双腿各一次 onRspEntrust(WEC_ORDERINSERT)）
        若 insertAccepted == true（受理后/撤单期间异常失败）→ 不再报 InsertRejected、不触发 insert-retry
        统一推送一次 FAIL 异常终态（WOS_Canceled + setError=true，触发 rollbackQuoteLeg）并告警
        【边界说明】此处为 HFT 原生 pair（EsunnyQuoteState）语义；UFT 普通单（EsunnyOrderTracker）
        因 1/2 不扣 undoneQty，8(FAIL) 即使先收 1/2 也必须报 onRspEntrust 扣减，两者禁止互相套用
   3) 否则若 errorCode != 0：
        绝不标记 InsertRejected、绝不把 FAIL 之外的状态误杀为插入失败
        若 status 为终态('7'/'B'/'C'/'D')：
             状态本身即终态权威证明 → 未推过终态时仍须 pushOrder 并清除 cancelInFlight
             同时上抛 CancelRejected(ALREADY_TERMINAL)，停止撤单重试
        若 status 为 Live('1'/'2'/'6')：
             保持 pair 存活，清 cancelInFlight，上抛 CancelRejected(REJECTED_LIVE)
        （统一经 onTraderError(WEC_ORDERCANCEL, action) 上抛，quote 分支同样带 action）
   4) 否则（errorCode == 0）：
        若 status 为终态('7'/'B'/'C'/'D')：未推过终态才 pushOrder，清除 cancelInFlight
        否则为 Live：insertAccepted=true，更新剩余量并 pushOrder
   ```
3. **与 `OnRtnOrder` 去重**：若柜台同时推送子单 `OnRtnOrder` 与 `OnRtnOffer`，按 `(Reference, Direct, OrderId, OrderState, MatchQty)` 去重，避免重复 `on_order` 与重复平仓冻结释放。
4. **`makeTradeInfo` 成交归属修正**：
   - **先** `m_quoteState.resolveLeg(Reference, Direct, OrderId)` 取该腿独立 `userTag`，**未命中才**回退 `m_oidCache.get(OrderId)`（普通单）；
   - 修正 `setTradeType((WTSTradeType)OrderType)` 错误强转，正确设置成交类型与期权 `Premium` 权利金；
   - 按 `(TradingDay, Exchange, MatchId)` 去重，`BuyMatchQty/SellMatchQty` 仅用于剩余量核对与丢单告警，绝不二次合成 fill。
5. **事件源分离、`QuoteEvent` 双动作与撤单被拒补全（v6.2 新增，P2 必做）**
   - **快照 vs 实时分离**：`OnRspOffer`（查询/快照，`DstarTradeApi.h:78-79`）与 `OnRtnOffer`（实时通知，`:118-119`）传入不同事件源；快照携带的历史 `ErrCode` 不得误判为新的插入/撤单被拒；
   - **`QuoteEvent` 扩展**：`EsunnyQuoteState.h:71-76` 当前仅单一 `kind`，无法同时表达“推双腿终态 + 上抛 `CancelRejected(ALREADY_TERMINAL)`”；P2 必须扩展为 `pushTerminal + cancelRejectType` 等复合标志；
   - **`OnRspOrderDelete` 补传 `action`**：`TraderEsunny.cpp:1816` 报价分支必须构造带腿 `UserTag/EntrustID/OrderID` 的 `WTSEntrustAction` 传入 `onTraderError(err, action)`；
   - **异常终态错误传递**：`TraderAdapter::onPushOrder` 当前仅向 `sink->on_order` 传 `isCanceled`（丢弃 `hasError/stateMsg`），需明确 `FAIL('8')` 异常终态向 OQM 传递错误/告警的唯一入口，避免与 `on_entrust(false)` 双终态路径。
6. **腿级 OrderID 与回报去重键（v6.2 新增，P2 必做）**
   - `TraderAdapter::_orderids`（`:2407-2434`）假定 1 个 `OrderID` 对应 1 笔订单；合成双腿若共享 `Offer.OrderId`，卖腿会被判为重复推送而漏计统计及未来平仓冻结。必须生成带方向后缀的框架内部腿 ID，或对 `WOF_QUOTE` 按 `localid` 去重；
   - `OnRtnOffer` 与 `OnRtnOrder` 去重键必须纳入 `ErrCode`（及必要的事件源），避免吞掉状态/成交量相同但错误码不同的撤单被拒。

---

## 5. Probe 可达性预检与降级实施流程

### 5.1 两阶段 Probe 设计（含操作安全红线）

```text
步骤 A：只读可达性基线预检（--check-only，零报单 / 零报价 / 零撤单 / 零主动询价请求）
  前置：必须先完成 P0 探针修正（凭据环境变量、CLI 失败关闭、线程 join/同步、
        TradeRight 字符映射、旧二进制清理、Mock SPI 测试）
  能验证：网络连通、登录认证、合约快照、开平仓交易权限（TradeRight）、
          Esunny 会话就绪与 OnRtnEnquiry 被动观测、CTP TD 被动观测基线
  会话写操作：CTP ReqSettlementInfoConfirm 属结算确认状态写入，报告须单独列示
  不能验证：① 柜台是否开通「期权做市报价权限」（SDK 无 CanQuote 字段）；
            ② CTP 询价 TD 直推 vs MD 下发（ReqQryForQuote 为投资者维度查询，
               10s TD 监听不能裁决路由，须券商确认 + 交易时段 TD/MD 对比抓包）
  → 输出《只读预检与权限缺口清单》，向券商线下确认做市报价权限与询价通道

步骤 B：柜台开门后实测（需券商确认权限 + 明确授权时间窗）
  1. 使用修正后的 CTP / Esunny Probe 与双柜台网关执行最小报价实测
  2. 交易时段内对目标品种发 1 手深度虚值双边报价 → 抓包验证回报序列与 ID 回声 → 立即整对撤单
  3. 实测关键指标：
     - 撤单请求 → 终态回报的 P50 / P95 / P99 时延（评估连续报价覆盖率可行性）
     - 首回报前撤单、撤单被拒、RFQ 接收通道（CTP TD vs MD）与回应认定
     - Esunny 做市席位要求（SeatIndex=0 轮询 vs 指定席位）、EnquiryNo 格式
     - （中金所）ReplaceId 顶单语义
     - 单边询价（Esunny Direct=B/S）的实际回应要求、RFQ 回应 pair 是否可兼任连续报价
     - 期权做市报撤单频率下 WT riskmon 阈值（cancel_times_boundary / cancel_total_limits）标定
  4. 输出实测报告，作为开启生产 quoting_mode: quote 的唯一准入依据
```

**操作安全红线**：
- **严禁在与生产策略相同的账号/会话上并行运行 Probe**：CTP/Esunny 重复登录会顶掉线上交易会话（如 CTP 用户重复登录、Esunny `20004 登录数超限`），且 Probe 撤单逻辑可能误撤线上订单；
- Probe 必须使用独立测试账号/独立会话，或在券商批准的休市/维护窗口执行；`--check-only` 模式在代码层面禁止调用 `ReqQuoteInsert` / `ReqOfferInsertNew` / `ReqForQuoteInsert` / `ReqOrderInsert` / `ReqOrderDelete`。

### 5.2 降级实施原则

- 在步骤 B 完成前，所有实现以 `CTP6.3.15` 与 `API_V1.0.1.19` 官方头文件及文档为准；
- 通过「可编程 Mock 柜台」模拟 CTP（子单 `OnRtnOrder` 流）与 Esunny（合并 `OnRtnOffer` 流）的回调差异，完成框架与策略全链路验收；
- 所有未经实测的柜台行为在代码注释与发布说明中显式标注「待 Probe 验证」，生产保持 `buy_sell`。

---

## 6. UI 端回应报价提示与做市义务可观测设计

### 6.1 必要性结论

**有必要，且属于做市合规与风控的必备可观测能力**：
1. RFQ 有严格回应时间窗，漏回应/超时直接影响做市商考核，当前 UI 对询价完全无感知；
2. 需要区分「柜台未推送询价」「网络/worker 延迟」「策略风控拦截」「柜台拒单/不支持」四类原因；
3. 自动回应受限时，操作员需要明确的人工接管与审计入口。

### 6.2 UI / 协议设计（仅改 `WtOptionCore` 内部与 `src/WtOptionCore/ui/optiontrader-ui`）

1. **顶部状态栏告警灯（带节流）**
   - `RFQ 待回应: N`：无待办绿色；有待办黄色；超过预警阈值（如 >2s 或距截止 <1s）红色闪烁 + 提示音；
   - **提示音节流**：同一合约/品种 5 秒内最多响一次，避免开盘询价风暴刷屏；`Expired` / `BlockedByRisk` / `Unsupported` 单独红色常驻徽标直至人工确认；
   - 连续报价义务灯：`quote` 模式下展示有效报价覆盖率、当前价差达标状态、`ReplacePending` / `CancelStuck` 冻结提示。
2. **新增「询价回应（RFQ）」面板（独立 Tab 或 Trades 侧栏）**
   - 快照最多保留最近 **200 条**（活跃待回应优先，按时间倒序），防止 1Hz 快照膨胀；
   - 字段：`rfqId`（短码）、`合约`、`方向`（双边/买/卖）、`接收时间`、`已等待 ms / 剩余窗口`、`状态`（`Received / Queued / Sending / Quoted / Acked / Filled / Canceled / Expired / Rejected / Unsupported / BlockedByRisk / BlockedByRateLimit / Manual`）、`回应价量`、`pairLocalIds`、`原因`；
   - 授权操作（`readonly:false` + 二次确认 + `CommandBus` 白名单 + 命令审计日志）：
     - `RFQRESPOND,<rfqKey>`：`OptionCommandHandlers::registerAll` 新增命令，经 AEP 控制事件在 worker 线程**按当前 theo/pricer 与风控实时定价**并复用 OQM 仲裁路径发出回应（**不采用浏览器传入价格**）；已过期/已回应/在途 `rfqId` 幂等拒绝并回 `Ack.err`；
     - `RFQIGNORE,<rfqKey>`：标记人工处理，停止该 `rfqId` 自动回应并写审计日志。
3. **到期月做市义务聚合（ExpiryBoard 扩展）**
   - 连续报价：模式、`fitReady`、当前价差 vs 义务上限、有效报价时长占比、撤单/拒单数、平均切换空窗 ms；
   - 询价回应：当日收到 / 按时回应 / 超时 / 被拒计数、回应率 %、响应时延 `p50/p95`。
4. **协议与回放安全**
   - `UiSnapshotView.h` 新增 `std::vector<UiRfqView> rfqs` 与 `UiObligationView obligation`（遵循 `has*` / JSON null 未知语义），`UiSnapshotBuilder` 使用标准 `w.key(...)` 编码以纳入 `check_protocol_sync.py` 校验；
   - `UiEventType`（现有 `Order/Trade/Reject/Ack/Alert`）新增 `Rfq = 5`，`UiEventFrame`（纯 `WtOptionCore` 内部 POD，零插件 ABI 影响）增加显式 `rfqId` / `rfqStatus` 字段，同步更新 `UiBridge.cpp` 编码与前端 `socket.ts` / `dataReducer.ts`（带单调 `busSeq` 与 `eventSeq` 缺口检测）；
   - **协议检查盲区修补（P4 必做）**：现有 `check_protocol_sync.py` 仅扫描 `UiSnapshotBuilder.cpp` 的快照键，而其 `ts_fields()` 会扫描整个 `types.ts`（含事件接口）——若不扩展脚本，前端新增 `rfqId/rfqStatus` 事件字段必触发 `ts-only` 失败。因此**必须同步扩展脚本同时扫描 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp` 的 `w.key/nullable/numOrNull`**，并以 `test_uibridge` + `dataReducer.test.ts` 钉住 RFQ 事件编解码；
   - 前端同步更新 `types.ts`、新增 `RfqPanel.tsx` 与 `vitest` 用例，强制通过 `npm run check`（`tsc -b` + `vitest` + `check_protocol_sync.py`）；
   - 回测/golden 场景无 RFQ 事件且 `heartbeat:false`，确保回放 `default.golden` 结构 diff 为空。

---

## 7. 分阶段实施计划与验收门禁

> **进度提示（2026-12-21 v6.2）**：**P0 工具**与 **P1 适配器层解耦**已合并 `master`（`8d36f540`）并同批部署（`20261221_152816_ef7e16cb`）；深入复核确认 **P1.1 为 P2 的前置阻断项**，**P0 探针修正为真实步骤 A 的前置阻断项**。详细可执行清单见 `quote-rfq-optimization-plan-2026-12-21.md` 与 **§9**。

| 阶段 | 工作内容 | 验收标准 | 生产配置 |
|---|---|---|---|
| **P0：Probe 只读基线工具** | 实现 `--check-only` 只读基线；**实测前须先完成凭据环境变量、CLI 失败关闭、线程 join/同步、`TradeRight` 映射、旧二进制清理与 Mock SPI 测试**；真实步骤 A 在独立账号/授权窗口执行 | 输出《只读基线预检报告》（含 `quote_permission_verified=NO` 与会话写操作列示）；**不以 10s TD 监听裁决 CTP TD/MD 路由**（路由由券商确认 + 交易时段对比抓包输入 P3）；零报单/零报价/零撤单/零主动询价请求 | `buy_sell` 不变 |
| **P1：`TraderAdapter` 柜台解耦（适配器层已入库）** | 新增 `WTSRfqInfo` / `onRtnRfq` / `quoteInsertRfq`（默认 -1）；统一报价腿 `WTSOrderInfo(WOF_QUOTE)` 输入；适配器层 `CancelRejected` 归一化入口；保留 `quote` 原签名并新增 `quoteRfq`；移除 `"FORCE"` 魔法串 | 适配器层 Mock 20/20 通过、未覆写柜台失败关闭、回放 golden 无 diff；**真实网关/OQM 端到端与下述边界由 P1.1/P2 闭环** | `buy_sell` 不变 |
| **P1.1：状态机与内存安全加固（v6.2 新增，阻断 P2）** | 定义 `AlreadyPending` 返回契约并保持双层闩锁、丢终态收敛 `m_cancelStuck` 保守冻结；`rfqId/channelId` 限长；`doQuoteCancel` attempt 校验；`submitQuotePair` 同步重入恰好一次回滚；`onPushOrder` 显式终态集合 | 驱动真实 `EsunnyQuoteState`/`TraderCTP` 的集成测试通过（在途不重发、超时冻结不丢弃、迟到拒单不覆写、`cancelAll` 不漏单）；`63/64/65` 长度边界与非等量 `10/6` 重入守恒通过；回放 golden 零 diff | `buy_sell` 不变 |
| **P2：双柜台生产语义闭环** | 按 §4.5 修复 `TraderEsunny` 快照/实时分离、`QuoteEvent` 双动作、`OnRspOrderDelete` 补传 `action`、逐腿 `WTSOrderInfo` 与 `_orderids` 冲突、成交归属/去重、等量与 U16 校验、`WtCore::onPushTrade` 去重；审计 `TraderCTP` 报价边界 | SDK 无关单测 + 双柜台网关集成测试全绿（乱序、重复拒单、共享 OrderId 成交归属与统计、首回报前撤单、已受理 FAIL 不误判插入拒单）；ext4 全量重建通过 | `buy_sell` 不变 |
| **P3：连续报价 + RFQ 回应** | RFQ 接收 → **有界** AEP `AsyncEvent::Rfq` → OQM 内嵌意图仲裁（逐笔 FIFO + 全局限流 + `enable_rfq_response` 门禁 + 生产义务参数模型）+ 有界 `OptionRfqLedger`（`rfqKey`）→ `stra_quote_rfq` → `quoteInsertRfq`；新配置键注册进 `ComponentSchemas.h` | RFQ 全生命周期单测（逐笔不合并、跨日同号不丢、队列溢出审计、`buy_sell` 下强制关闭、限流排队、pair 复用、空窗切回、过期禁发、风控拦截、worker 线程亲和）；回放 golden 零 diff | `buy_sell` + `enable_rfq_response: false` 不变 |
| **P4：UI 义务与 RFQ 提示** | 顶部节流告警灯、RFQ 面板（200 条上限）、到期月义务聚合、`UiEventType::Rfq` 与 `RFQRESPOND,<rfqKey>`/`RFQIGNORE,<rfqKey>` 命令审计 | `tsc -b` + `vitest` + 扩展后的 `check_protocol_sync.py` 通过；只读禁写；提示音节流与审计准确 | `buy_sell` 不变 |
| **P5：生产实测与灰度启用** | 执行修正后的步骤 A 与步骤 B，单品种先开连续 `quote` 再按需开 RFQ 回应 | 字段回声、撤单时延、连续报价覆盖率、成交归属、RFQ 响应时延、**丢终态保守冻结行为**全部达标后逐品种推广；不以 SimNow 成交率/零告警为准入 | 灰度后按需开启 `quote` |

### 必补测试与发布门禁

1. **双柜台一致性测试**：同一组报价插入/撤单/拒单/成交场景，分别经 CTP Mock 与 Esunny Mock 驱动 `TraderAdapter`，断言 `QuotePairRecord`、未完成量回滚、`on_cancel_reject` 与 OQM 状态完全一致；
2. **乱序、幂等与记账**：撤单成功后收到重复 `81004`/`20029`；本地未终态时收到 `B + 81004` 既推终态又报 `ALREADY_TERMINAL`；先 `OrderState:1/2` 后 `8(FAIL)` 报 `InsertRejected`，已受理后 `8(FAIL)` 仅作异常终态不重复计拒单；**先收含累计成交量的 `OnRtnOffer`/`OnRtnOrder` 再收 `OnRtnMatch`/`OnRtnTrade`（及反向、重复状态推送），断言报价腿剩余量与 `_undone_qty` 差值同步且不重复扣减**；`OnRtnOffer` 与 `OnRtnOrder` 乱序；共享 `Offer.OrderId` 下卖腿成交归属 `askLocalId`；
3. **RFQ 专项**：同一 `rfqId` 多通道重复推送去重；同合约多 RFQ 逐笔回应不合并；活 RFQ pair 复用为连续 pair 不重复撤单；连续 pair → RFQ pair 无自成交、无振荡；过期 `rfqId` 禁发；未覆写 `quoteInsertRfq` 的柜台返回 `{0,0}` 且不发单；`on_rfq` 仅在 AEP worker 线程消费；
4. **ABI 与工程门禁（不止 `check_abi_headers.py`）**：
   - `scripts/check_abi_headers.py` 通过；
   - **全链同批重编清单**：`WtCore`、`WtUftCore`、`WtBtCore`、`WtOptionCore`、`WtHftStraFact`、`WtRunner`、`WtUftRunner`、`WtBtRunner`、全部 `test_*`、`TestUnits`、`TestUnitsUft` 及**部署目录中全部 `Trader*.so`**（未重编的旧插件必须隔离/移除）；
   - 对 `ITraderApi` / `ITraderSpi` / `TraderAdapter` 做 `nm -DC` 符号与 vtable 槽位抽查，确认无旧符号残留调用；检查 `_mtx_quotes` 临界区内无 `updateUndone` / 日志 IO 调用；
   - 四日回放 `default.golden` 结构 diff 为空，HARD runtime error = 0；前端 `npm run check` 通过。
5. **生产语义与仿真非适配门禁（v6.2 新增）**：
   - P1.1 必须包含驱动真实 `EsunnyQuoteState` / `TraderCTP` 的集成测试，禁止仅以纯 Mock `quoteAction` 宣称双柜台一致；
   - 丢终态用例必须断言**保持在途/进入 `m_cancelStuck`、不重复物理重发、不合成终态、不释放预占**；
   - 测试报告须区分“真实代码缺陷”与“SimNow 环境噪声”，严禁以放宽业务逻辑消除仿真告警。

---

## 8. 风险清单与待 Probe 确认项

| 风险 / 待确认项 | 控制措施 |
|---|---|
| 柜台未开放 quote，文档与真实柜台行为存在差异 | 代码标注「待实测」，生产保持 `buy_sell`；步骤 B 通过前不宣称生产可用 |
| 公共插件接口（`ITraderApi`/`ITraderSpi`）vtable 变化影响 HFT 与 UFT 全链 | 同批重编所有 `Trader*.so` 与两个引擎；部署目录隔离旧插件，校验 `.so` 构建哈希，禁止新旧混部 |
| 未覆写 `quoteInsertRfq` 的柜台被误用于 RFQ 回应 | 默认实现 `return -1` 失败关闭，`OptionRfqLedger` 标记 `Unsupported` 并 UI 告警 |
| 同合约多笔 RFQ 漏回应 | 按合约 FIFO 逐笔回应、逐笔跟踪有效期，不合并交易所回应义务 |
| CTP 询价仅经 MD 通道下发，TD 不直推 | 步骤 A 只读工具无法裁决路由；以**券商确认 + 交易时段 TD/MD 长窗口对比抓包**为准，若仅 MD 下发再评审 `ParserCTP` 跨通道转发 vs `TraderCTP` 内置 MD 会话 |
| 撤旧重发模式在 Esunny 上时延过长，导致连续报价覆盖率不达标 | Probe 步骤 B 实测撤单到终态 P95/P99；活 RFQ pair 复用为连续 pair 减少切换；必要时评估中金所 `ReplaceId` 顶单或特定品种维持 `buy_sell` |
| RFQ 回应与连续报价切换产生空窗或自成交 | OQM 内嵌单合约串行仲裁，旧 pair 终态确认后才发新 pair，STP 硬检查；减仓与对冲普通单优先 |
| Probe 与生产同账号并行导致顶号/误撤单，或旧二进制/线程 UAF 引发误操作 | 强制独立账号/会话或授权维护窗口；步骤 A 前完成 P0 修正（默认 `--check-only`、未知参数失败关闭、清理 git 跟踪旧二进制、线程 `join`/同步、Mock SPI 拦截测试、凭据环境变量与日志脱敏） |
| Esunny 做市席位要求（`SeatIndex=0` 轮询 vs 指定席位）及 `EnquiryNo` 格式 | `EnquiryNo` 按字符串原样透传；Probe 实测指定席位与轮询席位差异 |
| 高频 RFQ 导致 UI 告警疲劳、快照膨胀或事件帧协议漂移 | 快照 200 条上限、账本 64/合约 + 4096 全局环形上限、提示音 5s/品种节流；P4 必做扩展 `check_protocol_sync.py` 同扫 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp`，并以 `test_uibridge` + `dataReducer.test.ts` 钉住 |
| 状态/成交回报乱序或重复导致报价腿剩余量重复扣减、`_undone_qty` 漂移 | `onPushOrder` 累计 `VolLeft` 单源写入 + `_mtx_quotes` 内带符号差值同步 `updateUndone`；评估 `WtCore::onPushTrade` 成交 ID 去重（须回放验证），专项乱序单测覆盖 |
| `buy_sell` 与 `quote` 模式职责混淆或引入第二模式开关 | 保持 `quoting_mode` 单一真源；`buy_sell` 只做连续报价交易、不回应询价；`enable_rfq_response` 默认 `false` 且仅 `quote` 模式有效 |
| 跨合约询价风暴触发柜台流控或 WT `riskmon` 撤单上限 | 策略级并发切换与每秒回应预算，接入 `checkCancelLimits`；AEP RFQ 使用独立有界队列与溢出审计，不复用无界 `isControl`；P5 按实盘标定 `riskmon` 阈值 |
| `AlreadyPending` 被误判为失败导致闩锁误清、无限空转（v6.2） | 区分 `0/1/<0` 返回码，保持双层在途闩锁；超时无终态进入 `m_cancelStuck` 保守冻结；不恢复 `"FORCE"`、不超时丢弃 |
| 为适配 SimNow 丢终态/延迟而放松业务逻辑（v6.2） | 评审准绳以生产业务目标为准；保守冻结、不自动查询/解冻、不合成终态列为不可削弱门禁 |
| 只晋升 `libWtOptionCore.so` 或残留旧 `Trader*.so` 导致 vtable 新旧混跑（v6.2） | 更新 `OPTION_OPS_MANUAL.md` 与 `deploy-futu.sh`，同批部署 `WtRunner/WtUftRunner` 与活动插件；备份后隔离非活动旧插件，补 `nm -DC` vtable 抽查 |

---

## 9. 实施进度与后续阶段跟踪

> 本节为方案的**活页跟踪区**：每完成一个阶段或实测节点，更新 §9.1 状态与 §9.4 日志，避免设计、代码与生产状态脱节。

### 9.1 总体进度看板（截至 2026-12-22）

| 阶段 | 状态 | 完成日期 | 关联提交 / 版本 | 验收证据 / 待办说明 |
|---|---|---|---|---|
| **设计定稿（v6 / v6.1）** | ✅ 已完成 | 2026-12-21 | `cdd1b413` | 五轮复核共 31 项修正沉淀于 §0.1–§0.5 |
| **设计复核修订（v6.2）** | ✅ 已完成 | 2026-12-21 | 本次文档提交 | 两路独立审查 + 逐条源码复核，新增 §0.6 共 12 项修正；明确“生产业务目标优先于 SimNow 适配” |
| **P0：Probe 只读基线工具** | ✅ 初版已入库，✅ **修正版已完成**（实测前无阻断项） | 2026-12-21/22 | `e4802338`（初版）、`abab3088`（修正） | 修正：默认只读 + 未知参数失败关闭、`QP_*` 环境变量凭据、主线程统一计时、互斥快照、`TradeRight` 字符语义、`F=GFEX/G=SGE`、列示 `ReqSettlementInfoConfirm`、日志脱敏；新增 Mock SPI vtable 拦截测试（`nm` 对 `dlopen` 无效）；git 跟踪旧 `QuoteProbe*` 二进制已备份移除 |
| **P1：`TraderAdapter` 适配器层解耦** | ✅ 已完成 | 2026-12-21 | `b1b2e7ee`、`3004b838` | 适配器层 Mock 20/20、契约 18/18 + 20/20、`ctest` 30/30、4 日回放 golden 零 diff |
| **生产部署（P0/P1 基线）** | ✅ 已部署并核验 | 2026-12-21 15:29 | `20261221_152816_ef7e16cb` | 同批替换期权/期货 12 个文件；PID `1281285` / `1281362` 单实例、期货登录成功、UI Bridge 正常、配置 SHA 不变（`buy_sell`、`maxLossPerDay=500000`）；备份于 `dist/backup/20261221_152816_ef7e16cb/` |
| **P1.1：状态机与内存安全加固** | ✅ 已完成 | 2026-12-21 | `4fc029e8` | `AlreadyPending` 保持双层闩锁并收敛 `m_cancelStuck` 保守冻结（不恢复 `"FORCE"`、不重发、不虚增 `m_numCancel`、不丢弃跟踪）；`cancelGen` 防 ABA；限长；同步重入恰好一次回滚；显式终态；RFQ 跨日/跨合约去重；真实 `EsunnyQuoteState` 集成 + OQM 冻结测试通过 |
| **工程与发布治理** | ✅ SOP/脚本/ABI 门禁已更新；⏳ 远程旧插件隔离待发布窗口 | 2026-12-21 | `e25e4344` | `OPTION_OPS_MANUAL.md` 同批 ABI 原子部署（`WtRunner/WtUftRunner` + 活动 `Trader*.so` + 同批 `cfg_validator`）；`deploy-futu.sh` 补 Esunny 插件；对象级 vtable 符号抽查通过 |
| **P2：双柜台生产语义闭环** | ✅ 已完成 | 2026-12-21 | `b5b11152` | Esunny 快照/实时分离、`QuoteEvent` 双动作、逐腿 `WTSOrderInfo` 合成（`#B/#S`、逐腿状态独立）、`OnRspOrderDelete` 补 `action`、成交先 `resolveLeg` + `MatchId` 去重、DCE/GFEX 等量 + U16 + `bid<ask`；CTP 价量校验与三通道拒单幂等；`WtCore` 实时成交去重与报价腿首开隔离 |
| **P3：连续报价 + RFQ 回应** | ✅ 代码与单测已完成；CTP TD/MD 路由待交易时段确认 | 2026-12-21 | `b76dfce8`、`9b967708` | 有界 `OptionRfqLedger`（`rfqKey=tradingDay\|stdCode\|rfqId`）；AEP 独立有界 RFQ 队列；OQM 内嵌逐笔仲裁（复用 `PairState`，默认关闭零回放漂移）；全局速率/并发预算；`stra_quote_rfq`、`HftMocker` pair Mock、CTP `ForQuoteSysID`、Esunny `EnquiryNo` 字符串透传；6 个配置键入 Schema |
| **P4：UI 义务与 RFQ 提示** | ✅ 已完成 | 2026-12-22 | `b63a8cd7`、`a059974b` | `rfqs`（200 上限）+ `rfqObligation` 快照、`UiEventType::Rfq=5`、`check_protocol_sync.py` 同扫 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp`（ts-only=0）；`RFQRESPOND,<rfqKey>`/`RFQIGNORE,<rfqKey>` 裸 CSV 命令（worker 实时定价、幂等拒绝、审计、`readonly` 硬门禁）；`RfqPanel` + 节流告警灯；`npm run check` 全绿（vitest 48/48） |
| **P5：生产实测与灰度启用** | ⏳ 待实施（**外部依赖**：独立测试账号或券商授权维护窗口 + 券商做市报价权限确认） | — | 见优化方案 §7 | 步骤 A 基线（修正后 P0 工具）→ 券商确认 + 交易时段 TD/MD 对比抓包 → 实盘 `riskmon`/RFQ 限流标定 → 步骤 B 最小报价实测 → 先连续 `quote` 后 RFQ 逐品种灰度；不以 SimNow 零告警/成交率为准入 |

### 9.2 P0 / P1 已交付事实与复核边界

#### （1）已验证成立的交付与修复
- **P0 初版工具（`e4802338`）**：`ProbeCheckOnly.h`（7 类交易变更动词门禁与报告格式）、CTP `QuoteProbe --check-only`、`EsunnyQuoteProbe`（环境变量凭据、被动观测 `OnRtnEnquiry`）、独立可选 CMake 与 3 条 Guard/格式化单测；报告显式标注 `quote_permission_verified = NO`（实测前须按 §9.3 第 3 项修正）；
- **接口契约**：新增 `wtp::WTSRfqInfo`（`Includes/WTSRfqDef.hpp`）；`ITraderSpi::onRtnRfq`、`ITraderApi::quoteInsertRfq`（**默认 `-1` 失败关闭**）、`HftStrategy::on_rfq`、`ITrdNotifySink::on_rfq` 均尾置新增，`HftStraContext` 同步转发；
- **报价提交**：保留 `TraderAdapter::quote` 原符号，新增 `quoteRfq` / `submitQuotePair`，设置 `BT_FORQUOTE`；常规异步路径下同步 `<0` 回滚 pair 与预占量；
- **适配器层撤单被拒归一**：新增 `handleQuoteCancelReject`，`onTraderError(WEC_ORDERCANCEL, action)` 与旧 `onRspEntrust(..., WEC_ORDERCANCEL)` 统一查 `QuotePairRecord` 分类并通知 `on_cancel_reject`；
- **剩余量单源记账**：`applyQuoteLegRemaining` 在 `_mtx_quotes` 内算带符号差值、锁外调 `updateUndone`；`onPushTrade` 不再触碰报价腿 `remaining/_undone_qty`，修复「先状态后成交双扣」与「`AllTraded→Canceled` 二次回滚」；
- **框架野指针修复（`b1b2e7ee`）**：`WTSCommodityInfo()` 零初始化 `m_pSession(NULL)`；
- **验证事实**：ext4 干净重建通过；适配器层 Mock **20/20**、HFT/UFT 契约 **18/18 + 20/20**、`ctest` **30/30**、前端 `npm run check` 通过；4 日回放 `default.golden` diff 为空（56 行）。

#### （2）复核确认的能力边界（不得外推）
- **Mock 范围边界**：20 条双柜台用例仅驱动 `MockQuoteTraderApi` + `RecordingQuoteSink`，未链接真实 `TraderCTP`/`TraderEsunny`/`EsunnyQuoteState`，未驱动 OQM，且未调用 `cancelQuote()`；
- **真实网关边界**：真实 `TraderEsunny::OnRspOrderDelete` 报价分支仍未传 `action`，`OnRspOffer`/`OnRtnOffer` 仍调空实现 `onPushQuote`，留待 P2；
- **P0 证据边界**：`nm` 对 `dlopen` 加载的 Esunny SDK 无证明力；`ProbeCheckOnlyGuard` 非 API 边界硬门禁，且未拦截 `ReqSettlementInfoConfirm`；
- **ABI 检查边界**：`check_abi_headers.py` 123/123 仅覆盖 `WtOptionCore` `.h` 闭包，不覆盖 `.hpp`、`Includes/*` 与 `WtCore`；
- **测试退出码陷阱**：`TestUnits` 断言失败仍可能返回 `0`，自动化必须检查无 `[  FAILED  ]`；
- **当前行为边界**：真实柜台尚未覆写 `quoteInsertRfq`，`quoteRfq` 对真实柜台失败关闭；生产未开启原生 `quote` / RFQ 回应。

### 9.3 后续详细优化改进方案（执行入口）

> 完整的分文件修改点、业务语义、测试矩阵与准出门禁已独立维护在 **`quote-rfq-optimization-plan-2026-12-21.md`**，执行顺序如下：

1. **P1.1 状态机与内存安全加固（阻断 P2）**：`AlreadyPending` 返回契约与双层闩锁保持、丢终态收敛 `m_cancelStuck` 保守冻结（不恢复 `"FORCE"`、不重发、不丢弃）；`rfqId/channelId` 限长；`doQuoteCancel` attempt 校验；`submitQuotePair` 同步重入恰好一次回滚；`onPushOrder` 显式终态集合；真实插件集成测试。
2. **工程与发布治理（阻断后续发布）**：更新 `OPTION_OPS_MANUAL.md` 与 `deploy-futu.sh`；备份后隔离远程非活动旧 `Trader*.so`；补 `nm -DC` vtable 抽查与 harness 重编门禁。
3. **P0 探针工具修正（阻断真实步骤 A，可与 P1.1/P2 并行）**：凭据环境变量、默认只读 + 未知参数失败关闭、清理 git 跟踪旧二进制、线程 `join`/同步、`TradeRight` 字符映射、会话写操作列示与日志脱敏、Mock SPI 拦截测试。
4. **P2 双柜台生产语义闭环**：快照/实时分离、`QuoteEvent` 双动作、`OnRspOrderDelete` 补传 `action`、逐腿 `WTSOrderInfo` 与 `_orderids` 冲突解决、成交归属与 `WtCore::onPushTrade` 去重、等量/U16/价差校验、CTP 边界审计。
5. **P3 连续报价 + RFQ 回应**：有界 AEP RFQ 队列、`rfqKey` 全局唯一身份与跨日清理、OQM 内嵌逐笔仲裁、全局限流、生产义务参数模型、有界 `OptionRfqLedger`、`stra_quote_rfq` 与 CTP/Esunny `quoteInsertRfq` 接线。
6. **P4 UI 可观测与人工接管**：`rfqs`/`obligation` 快照、`UiEventType::Rfq`、扩展 `check_protocol_sync.py`、`RfqPanel` 与节流告警、`RFQRESPOND,<rfqKey>`/`RFQIGNORE,<rfqKey>` 审计。
7. **P5 生产实测与灰度**：修正后步骤 A → 实盘 `riskmon`/RFQ 限流标定 → 步骤 B 字段/时延/丢终态冻结实测 → 先连续 `quote` 后 RFQ 逐品种灰度。

### 9.4 跟踪日志

| 日期 | 节点 | 记录 |
|---|---|---|
| 2026-12-21 | 设计定稿 | v6 终稿入库（`cdd1b413`），沉淀 v1→v6 共 31 项复核修正 |
| 2026-12-21 | P0 工具 + P1 合并 | 合并 `master`（`8d36f540`）：P0 只读预检工具（`e4802338`）、`m_pSession` 修复（`b1b2e7ee`）、P1 柜台解耦与 20 条适配器单测（`3004b838`）、实施记录（`8d36f540`） |
| 2026-12-21 15:29 | **生产同批部署** | 发布 `20261221_152816_ef7e16cb`（`ef7e16cb` + 远程已有 `WtFutuCore` 工作区补丁快照）；12 个文件原子替换并重启核验通过，配置未改；未推送 origin |
| 2026-12-21 | **深入复核与 v6.2 修订** | 两路独立审查 + 源码复核确认 P1.1 阻断项与 P0 实测前待修项；明确“生产业务目标优先于 SimNow 适配，丢终态应保守卡住而非强制重发或超时丢弃”；设计方案升 v6.2，实施记录补勘误，新增 `quote-rfq-optimization-plan-2026-12-21.md` |
| 2026-12-21 | **P1.1 + P0 + 治理完成** | `4fc029e8`（`AlreadyPending` 保守冻结契约）、`abab3088`（P0 探针修正 + Mock SPI 拦截测试）、`e25e4344`（SOP 同批 ABI 部署、`deploy-futu.sh` 补 Esunny 插件）；ext4 全链重建、回放 golden 零 diff |
| 2026-12-21 | **P2 + P3 完成** | `b5b11152`（双柜台生产语义闭环：快照/实时分离、双动作、逐腿合成、成交归属/去重、参数校验）、`b76dfce8`（有界 AEP RFQ、`OptionRfqLedger`、OQM 内嵌逐笔仲裁、全局预算、`stra_quote_rfq`、CTP `ForQuoteSysID`）；双柜台/契约 52/52、UFT 20/20、ctest 30/30、ABI 124/124、回放 golden 零 diff |
| 2026-12-22 | **P4 完成（C++ + 前端）** | `b63a8cd7`（`rfqs`/`rfqObligation` 快照、`UiEventType::Rfq=5`、协议检查同扫两文件、`RFQRESPOND/RFQIGNORE` 命令与审计）、`9b967708`（Esunny `EnquiryNo` 字符串透传）、`a059974b`（`RfqPanel`、节流告警灯、`npm run check` vitest 48/48 全绿） |
| — | P5 启动 | 待填写（依赖独立测试账号/券商授权窗口 + 做市报价权限确认） |
