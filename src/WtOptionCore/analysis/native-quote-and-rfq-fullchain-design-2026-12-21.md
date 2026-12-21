# WtOptionCore 原生报价（CTP / Esunny）与询价回应（RFQ）全链路设计方案

- **日期**：2026-12-21
- **版本**：**v6.1（终稿 + P0/P1 实施跟踪）**
- **状态**：**P0 工具与 P1 已实施并合并 `master`（`8d36f540`）；P2–P5 待实施**（实时进度与后续清单见 **§9**）
- **生产原则**：在目标柜台开通 quote 权限并完成实盘/仿真 Probe 验证前，生产配置**始终保持 `buy_sell`**、`enable_rfq_response: false`；`maxLossPerDay=500000` 等风控参数不随本方案调整；`m_cancelStuck` 保持保守冻结，不做自动查询或自动解冻
- **关联文档**：
  - `quote-rfq-p0-p1-implementation-2026-12-21.md`（**P0/P1 实施与验证记录**）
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
| 5 | **手动 `RFQRESPOND,<rfqId>` 命令定价来源与幂等性未明确** | 若采用浏览器 Ticket 价格，可能使用过期行情或绕过策略定价；重复点击或回应已过期询价会重复发单 | 明确 `RFQRESPOND,<rfqId>` **只传 `rfqId`，价格由策略 worker 按当前 theo/pricer 与风控实时计算**，复用 OQM 仲裁与 `stra_quote_rfq` 路径；已过期/已回应/在途 `rfqId` 幂等拒绝并回 `Ack.err`；`readonly:false` + 二次确认 + 审计 |
| 6 | **回放验证边界需诚实标注** | 现有四日回放数据集不含 RFQ 事件，`HftMocker` 也无 RFQ 行情注入源 | 现有回放仅用于证明**零回归**；RFQ 接收、仲裁、超时、回应与成交归属由模块单测 / `TestUnits`（Mock `ITraderApi` + AEP 事件注入 + `HftMocker::stra_quote_rfq`）专项覆盖 |

### 0.5 v5 → v6 终审收尾修正（3 项）

| # | v5 需精确化的实现细节 | 源码证据 | v6 终稿修正 |
|---|---|---|---|
| 1 | **`updateUndone` 调用必须在 `_mtx_quotes` 锁外** | `TraderAdapter::updateUndone`（`TraderAdapter.cpp:529-537`）内部无锁且调用 `WTSLogger::log_dyn` 输出日志；既有 `quote()`（`:1502-1509`）与 `rollbackQuoteLeg()`（`:1321-1347`）均在**释放 `_mtx_quotes` 后**才调用 `updateUndone` | 明确为：**在 `_mtx_quotes` 内原子更新 `remaining/terminal` 并算出带符号 `delta`，释放 `_mtx_quotes` 后再调用 `updateUndone`**，杜绝持锁日志 IO 与潜在锁序反转 |
| 2 | **HFT 报价对与 UFT 普通单的 `FAIL('8')` 语义不可互相套用** | UFT 普通单（`EsunnyOrderTracker`，`eb19a242`）在 `1/2` 时不调用空的 `onRspEntrust(WEC_NONE)`、不扣 `undoneQty`，因此后续 `8(FAIL)` **必须**报 `onRspEntrust(WEC_ORDERINSERT)` 以扣减 `undoneQty`；而 HFT 原生 pair（`EsunnyQuoteState`）在 `quote()` 时已预占双腿剩余量，受理后 `FAIL` 应走 `onPushOrder` 异常终态回滚 | 在 §4.5 显式注明两者差异，禁止后续重构时为「统一」而把 HFT 已受理 `FAIL` 改回报插入拒单，或把 UFT 普通单改为不报 |
| 3 | **成交去重与回放/快照的边界** | `WtCore::TraderAdapter::onRspTrades`（`:2146`）负责登录快照补账，独立于 `onPushTrade`（`:2626`）；`WtBtCore` 回测走 `HftMocker`，不经过 `WtCore::TraderAdapter` | 明确 `onPushTrade` 去重仅作用于实时成交推送，不影响 `onRspTrades` 快照；四日回放 golden 用于验证共享头文件/策略代码零回归 |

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
2. **RFQ 接收与转发**
   - `TraderAdapter::onRtnRfq(const WTSRfqInfo* rfq)`：校验非空、合约归属与 `rfqId`，写入线程安全有界 `RfqInbox`（容量 4096，按 `(channelId, rfqId)` 去重）；
   - 经 `ITrdNotifySink` / `HftStraContext` 新增的 `on_rfq(const WTSRfqInfo* rfq)`（默认空实现）转发给策略；`WtCore` 内其他 `ITrdNotifySink` 实现方（`WtArbiExecuter`、`WtDiffExecuter`、`WtLocalExecuter`）随 `WtCore` 重编。
3. **保留原 `quote(...)` 符号，新增 `quoteRfq(...)` 重载**
   - 不修改既有 `TraderAdapter::quote(const char*, double, double, double, double, int, WTSContractInfo*)` 签名；
   - 新增 `quoteRfq(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, const char* rfqId, WTSContractInfo* cInfo = NULL)`，内部与 `quote` 共享实现，建立 `QuotePairRecord`（私有扩展 `isRfqResponse` / `rfqId`）；`TraderAdapter.h` 变更需重编 `WtCore` 与 `TestUnits`。
4. **移除 `"FORCE"` 魔法字符串并明确在途真源**
   - 删除 `TraderAdapter.cpp` 与 `TraderEsunny.cpp` 中的 `strcmp(action->getUserTag(), "FORCE")` 约定；
   - **物理在途状态以柜台插件（`EsunnyQuoteState`）为唯一真源**，`TraderAdapter::QuotePairRecord.cancelInFlight` 仅为入口去重缓存；同步失败、`CancelRejected`、终态时双侧同步清理；若插件返回 `AlreadyPending`，适配器不得计为新物理发送，看门狗退避等待插件状态收敛。
5. **不假设子单回报存在，固化 `quoteEntrustID` 不透明边界**
   - `TraderAdapter` 只消费逐腿 `WTSOrderInfo`，不假设柜台一定推送独立子单 `OnRtnOrder`；
   - `quoteEntrustID` 由插件 `makeEntrustID` 生成并私有解析（CTP：`Front#Session#QuoteRef`；Esunny：`AccountIndex#UdpAuthCode#orderRef`），`TraderAdapter` 仅透传。
6. **报价腿剩余量单源写入 + `_undone_qty` 差值同步（修复现存重复扣减与双路径漂移）**
   - 现状缺陷一：`onPushOrder` 将 `bid/askRemaining` 绝对赋值为 `getVolLeft()`，而 `onPushTrade` 又相对执行 `remaining -= vol`；当含最新累计成交量的状态回报先于成交回报到达时，同一笔成交被扣两次；
   - 现状缺陷二：`WTSTradeInfo` 不携带订单累计成交量，且 `WtCore::TraderAdapter::onPushTrade` 无成交 ID 去重，无法依赖成交回报做幂等扣减；若 `onPushOrder` 只改 `remaining` 不同步 `_undone_qty`，漏推成交时聚合未完成量会漂移；
   - **修订（单源 + 差值 + 锁外更新）**：报价腿 `bid/askRemaining` **仅由 `onPushOrder` 的柜台累计 `VolLeft` 更新**；每次剩余量或终态变化时，**在 `_mtx_quotes` 内原子更新 `remaining/terminal` 并计算带符号差值 `delta = sign * (newRemaining - oldRemaining)`**（`bid sign=+1, ask sign=-1`，终态/回滚后 `newRemaining=0`），**释放 `_mtx_quotes` 后再调用 `updateUndone(stdCode, delta, true)`**（与既有 `quote()`/`rollbackQuoteLeg()` 锁纪律一致，严禁持锁日志 IO）——重复状态推送差值为 0，天然幂等；`onPushTrade` 对报价腿**不再修改** `remaining` 或 `_undone_qty`，仅更新持仓、成交统计、`sink->on_trade`、自成交检查与日志；`rollbackQuoteLeg` 复用同一差值逻辑并由 `bid/askRolledBack` 保证恰好一次；
   - **成交去重加固（独立评估项）**：参照 `WtUftCore::TradeIdDedup`，为 `WtCore::onPushTrade` 增加有界 `(TradingDay, Exchange, TradeID)` FIFO 去重（空 `TradeID` 跳过去重），防止柜台重复成交回报导致持仓/PnL 双记；**仅作用于实时成交回调，不影响 `onRspTrades`（`:2146`）登录快照补账**；合入前须跑四日回放确认 `default.golden` 零 diff。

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
│ CTP:    RFQ 通道（TD 直推或 MD 订阅，待 P0 确认）→ onRtnRfq           │
│         quoteInsertRfq → req.ForQuoteSysID = rfqId                    │
│ Esunny: OnRtnEnquiry → onRtnRfq                                       │
│         quoteInsertRfq → 字符串拷贝 req.EnquiryNo = rfqId             │
│         OnRspOffer/OnRtnOffer → 合成双腿 WTSOrderInfo → onPushOrder   │
└──────────────────────────────┬────────────────────────────────────────┘
                        柜台 / 交易所（CZCE / SHFE / INE / DCE / GFEX / CFFEX）
```

**线程安全硬约束**：
- 柜台 SDK 回调线程（TD/MD）→ `TraderAdapter` → `HftStraContext` → `HftOptionStrategy::on_rfq` 全程**只做无锁/短锁拷贝与 AEP 入队**；
- `AsyncEvent` 新增 `Rfq` 类型并纳入 `isControl`（与 `CancelReject` 同级，队列满也不丢弃）；
- OQM（含内嵌 RFQ 意图仲裁）与 `OptionRfqLedger` **只在 AEP worker 线程读写**，杜绝跨线程状态竞争。

### 4.2 RFQ 接收（柜台 → 策略）

1. **CTP 通道前置确认（P0 关键项）**：
   - 先验证 TD 会话是否直接收到 `OnRtnForQuoteRsp`（部分 CTP 柜台对做市商账号自动推送）；
   - 若仅 MD 通道下发，需单独评审两种方案并实测：
     - **方案 CTP-MD-1**：`ParserCTP` 订阅 `SubscribeForQuoteRsp` 接收询价，经引擎跨通道路由至对应 `TraderAdapter`（需处理多 parser/多 trader 映射与无行情订阅合约的过滤）；
     - **方案 CTP-MD-2**：`TraderCTP` 内部建立独立 `CThostFtdcMdApi` 会话专门订阅询价（需评估柜台重复登录限制与运维复杂度）。
2. **Esunny 通道**：
   - 覆写 `TraderEsunny::OnRtnEnquiry`，将 `EnquiryNo`（原样字符串）、`ContractNo` 映射的 `stdCode`、`Direct`（`'B'`/`'S'`）填入 `WTSRfqInfo`，调用 `m_Sink->onRtnRfq(&rfq)`。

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

- 每条 RFQ 独立记录 `recvMs`、首次回应 `sentMs`、柜台确认 `ackedMs`、终态 `doneMs` 与响应时延；
- 超过回应窗口（默认预警 2s、截止 5s，按品种可配）未发出或未确认，标记 `Expired` 并告警；
- **内存与统计边界**：单合约待回应队列上限 64 条（溢出标记 `Expired/Overflow` 并审计），全局完成记录环形上限 4096 条；RFQ 回应订单沿用 `OrderTag::MM`（**不新增 `OrderTag` 枚举**，避免撑爆 UI 固定长度 `liveByTag[4]`/`fillsByTag[4]`），RFQ 归属由 `pairKey → rfqId` 独立关联。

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

---

## 5. Probe 可达性预检与降级实施流程

### 5.1 两阶段 Probe 设计（含操作安全红线）

```text
步骤 A：只读可达性预检（--check-only，零报单 / 零报价 / 零主动询价请求）
  能验证：网络连通、登录认证、合约快照、开平仓交易权限、
          CTP SubscribeForQuoteRsp / ReqQryForQuote 或 Esunny 会话就绪应答
  不能验证：柜台是否已为本账号开通「期权做市报价权限」
          （CTP 与 Esunny TradeRight 均无 CanQuote 字段！）
  → 输出《只读预检与权限缺口清单》，向券商线下确认做市报价权限

步骤 B：柜台开门后实测（需券商确认权限 + 明确授权时间窗）
  1. 扩展 WtQuoteProbe 支持 Esunny V10，并为 CTP/Esunny 增加 --check-only 只读模式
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
     - `RFQRESPOND,<rfqId>`：`OptionCommandHandlers::registerAll` 新增命令，经 AEP 控制事件在 worker 线程**按当前 theo/pricer 与风控实时定价**并复用 OQM 仲裁路径发出回应（**不采用浏览器传入价格**）；已过期/已回应/在途 `rfqId` 幂等拒绝并回 `Ack.err`；
     - `RFQIGNORE,<rfqId>`：标记人工处理，停止该 `rfqId` 自动回应并写审计日志。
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

> **进度提示（2026-12-21）**：**P0 只读预检工具**与 **P1 `TraderAdapter` 柜台解耦**已完成开发、全量验证并合并 `master`（`8d36f540`）；P0 的真实柜台只读预检须在独立账号/授权维护窗口执行。各阶段实时状态、提交哈希与后续执行清单统一在 **§9** 跟踪。

| 阶段 | 工作内容 | 验收标准 | 生产配置 |
|---|---|---|---|
| **P0：Probe 只读预检与通道确认** | 实现 `--check-only` 只读预检；在独立账号/授权窗口确认 CTP 询价到达通道（TD 直推 vs MD 订阅）、券商做市报价权限与席位要求 | 输出《只读预检报告》与 CTP RFQ 通道路由决策；未开门则归档原因；零报单零报价 | `buy_sell` 不变 |
| **P1：`TraderAdapter` 柜台解耦** | 新增 `WTSRfqInfo` / `onRtnRfq` / `quoteInsertRfq`（默认 -1）；统一报价腿 `WTSOrderInfo(WOF_QUOTE)` 输入；统一报价 `CancelRejected` 归一化入口；保留 `quote` 原签名并新增 `quoteRfq`；移除 `"FORCE"` 魔法串 | 同一套 Mock 用例分别模拟 CTP 子单流与 Esunny Offer 流，`TraderAdapter`/OQM 行为一致；未覆写 `quoteInsertRfq` 的柜台明确失败关闭；HFT+UFT 全链同批重编通过；既有 30/30 测试与四日回放 golden 无 diff | `buy_sell` 不变 |
| **P2：双柜台按文档闭环** | 按 §4.5 细则修复 `TraderEsunny` Offer 状态/双腿合成/在途真源/成交归属/等量与 U16 校验；审计 `TraderCTP` 报价边界 | SDK 无关单测全绿（乱序、重复拒单、共享 OrderId 成交归属、首回报前撤单、`AlreadyPending` 不重复计数）；ext4 全量重建通过 | `buy_sell` 不变 |
| **P3：连续报价 + RFQ 回应** | 实现 RFQ 接收 → AEP `AsyncEvent::Rfq` → OQM 内嵌意图仲裁（逐笔 FIFO + 全局限流 + `enable_rfq_response` 门禁）+ 有界 `OptionRfqLedger` → `stra_quote_rfq` → `quoteInsertRfq`（`ForQuoteSysID` / `EnquiryNo`）；新配置键注册进 `ComponentSchemas.h` | RFQ 全生命周期单测（逐笔不合并、`buy_sell` 下 `enable_rfq_response=true` 强制关闭、限流排队、Probe 开关控制 pair 复用、空窗与切回、过期禁发、风控拦截、账本上限、worker 线程亲和性）；现有无 RFQ 回放 golden 零 diff | `buy_sell` + `enable_rfq_response: false` 不变 |
| **P4：UI 义务与 RFQ 提示** | 顶部节流告警灯、RFQ 面板（200 条上限）、到期月义务聚合、`UiEventType::Rfq` 与 `RFQRESPOND`/`RFQIGNORE` 命令审计 | `tsc -b` + `vitest` + `check_protocol_sync.py` 通过；只读禁写；提示音节流与审计准确 | `buy_sell` 不变 |
| **P5：柜台开门后实测启用** | 执行 Probe 步骤 B，单品种仿真/做市账号灰度 | 字段回声、撤单时延、连续报价覆盖率、成交归属、RFQ 响应时延全部达标后，逐品种开启 `quote` | 灰度后按需开启 `quote` |

### 必补测试与发布门禁

1. **双柜台一致性测试**：同一组报价插入/撤单/拒单/成交场景，分别经 CTP Mock 与 Esunny Mock 驱动 `TraderAdapter`，断言 `QuotePairRecord`、未完成量回滚、`on_cancel_reject` 与 OQM 状态完全一致；
2. **乱序、幂等与记账**：撤单成功后收到重复 `81004`/`20029`；本地未终态时收到 `B + 81004` 既推终态又报 `ALREADY_TERMINAL`；先 `OrderState:1/2` 后 `8(FAIL)` 报 `InsertRejected`，已受理后 `8(FAIL)` 仅作异常终态不重复计拒单；**先收含累计成交量的 `OnRtnOffer`/`OnRtnOrder` 再收 `OnRtnMatch`/`OnRtnTrade`（及反向、重复状态推送），断言报价腿剩余量与 `_undone_qty` 差值同步且不重复扣减**；`OnRtnOffer` 与 `OnRtnOrder` 乱序；共享 `Offer.OrderId` 下卖腿成交归属 `askLocalId`；
3. **RFQ 专项**：同一 `rfqId` 多通道重复推送去重；同合约多 RFQ 逐笔回应不合并；活 RFQ pair 复用为连续 pair 不重复撤单；连续 pair → RFQ pair 无自成交、无振荡；过期 `rfqId` 禁发；未覆写 `quoteInsertRfq` 的柜台返回 `{0,0}` 且不发单；`on_rfq` 仅在 AEP worker 线程消费；
4. **ABI 与工程门禁（不止 `check_abi_headers.py`）**：
   - `scripts/check_abi_headers.py` 通过；
   - **全链同批重编清单**：`WtCore`、`WtUftCore`、`WtBtCore`、`WtOptionCore`、`WtHftStraFact`、`WtRunner`、`WtUftRunner`、`WtBtRunner`、全部 `test_*`、`TestUnits`、`TestUnitsUft` 及**部署目录中全部 `Trader*.so`**（未重编的旧插件必须隔离/移除）；
   - 对 `ITraderApi` / `ITraderSpi` / `TraderAdapter` 做 `nm -DC` 符号与 vtable 槽位抽查，确认无旧符号残留调用；检查 `_mtx_quotes` 临界区内无 `updateUndone` / 日志 IO 调用；
   - 四日回放 `default.golden` 结构 diff 为空，HARD runtime error = 0；前端 `npm run check` 通过。

---

## 8. 风险清单与待 Probe 确认项

| 风险 / 待确认项 | 控制措施 |
|---|---|
| 柜台未开放 quote，文档与真实柜台行为存在差异 | 代码标注「待实测」，生产保持 `buy_sell`；步骤 B 通过前不宣称生产可用 |
| 公共插件接口（`ITraderApi`/`ITraderSpi`）vtable 变化影响 HFT 与 UFT 全链 | 同批重编所有 `Trader*.so` 与两个引擎；部署目录隔离旧插件，校验 `.so` 构建哈希，禁止新旧混部 |
| 未覆写 `quoteInsertRfq` 的柜台被误用于 RFQ 回应 | 默认实现 `return -1` 失败关闭，`OptionRfqLedger` 标记 `Unsupported` 并 UI 告警 |
| 同合约多笔 RFQ 漏回应 | 按合约 FIFO 逐笔回应、逐笔跟踪有效期，不合并交易所回应义务 |
| CTP 询价仅经 MD 通道下发，TD 不直推 | P0 优先实测；若仅 MD 下发，单独评审 `ParserCTP` 跨通道转发 vs `TraderCTP` 内置 MD 会话，不盲目增加重复登录 |
| 撤旧重发模式在 Esunny 上时延过长，导致连续报价覆盖率不达标 | Probe 步骤 B 实测撤单到终态 P95/P99；活 RFQ pair 复用为连续 pair 减少切换；必要时评估中金所 `ReplaceId` 顶单或特定品种维持 `buy_sell` |
| RFQ 回应与连续报价切换产生空窗或自成交 | OQM 内嵌单合约串行仲裁，旧 pair 终态确认后才发新 pair，STP 硬检查；减仓与对冲普通单优先 |
| Probe 与生产同账号并行导致顶号/误撤单 | 强制独立账号/会话或授权维护窗口；`--check-only` 编译期/运行期双重禁发单 |
| Esunny 做市席位要求（`SeatIndex=0` 轮询 vs 指定席位）及 `EnquiryNo` 格式 | `EnquiryNo` 按字符串原样透传；Probe 实测指定席位与轮询席位差异 |
| 高频 RFQ 导致 UI 告警疲劳、快照膨胀或事件帧协议漂移 | 快照 200 条上限、账本 64/合约 + 4096 全局环形上限、提示音 5s/品种节流；P4 必做扩展 `check_protocol_sync.py` 同扫 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp`，并以 `test_uibridge` + `dataReducer.test.ts` 钉住 |
| 状态/成交回报乱序或重复导致报价腿剩余量重复扣减、`_undone_qty` 漂移 | `onPushOrder` 累计 `VolLeft` 单源写入 + `_mtx_quotes` 内带符号差值同步 `updateUndone`；评估 `WtCore::onPushTrade` 成交 ID 去重（须回放验证），专项乱序单测覆盖 |
| `buy_sell` 与 `quote` 模式职责混淆或引入第二模式开关 | 保持 `quoting_mode` 单一真源；`buy_sell` 只做连续报价交易、不回应询价；`enable_rfq_response` 默认 `false` 且仅 `quote` 模式有效 |
| 跨合约询价风暴触发柜台流控或 WT `riskmon` 撤单上限 | 策略级并发切换与每秒回应预算，接入 `checkCancelLimits`；P0/P5 重新标定期权 `riskmon` 阈值 |

---

## 9. 实施进度与后续阶段跟踪

> 本节为方案的**活页跟踪区**：每完成一个阶段或实测节点，更新 §9.1 状态与 §9.4 日志，避免设计、代码与生产状态脱节。

### 9.1 总体进度看板（截至 2026-12-21）

| 阶段 | 状态 | 完成日期 | 关联提交 | 验收证据 / 待办说明 |
|---|---|---|---|---|
| **设计定稿（v6 / v6.1）** | ✅ 已完成 | 2026-12-21 | `cdd1b413` | 五轮深入复核共 31 项修正沉淀于 §0.1–§0.5 |
| **P0：Probe 只读预检工具** | ✅ 工具已完成；⏳ 真实柜台预检待授权窗口 | 2026-12-21（工具） | `e4802338` | `test_probe_check_only` 3/3、`nm` 零变更 API 引用；未对生产账号登录，待独立账号/维护窗口输出《只读预检报告》 |
| **P1：`TraderAdapter` 柜台解耦** | ✅ 已完成 | 2026-12-21 | `b1b2e7ee`、`3004b838` | 双柜台 Mock 20/20、契约 18/18 + 20/20、`ctest` 30/30、ABI 123/123、4 日回放 `default.golden` diff 为空 |
| **P0/P1 实施记录** | ✅ 已归档 | 2026-12-21 | `8d36f540` | `quote-rfq-p0-p1-implementation-2026-12-21.md` |
| **P2：双柜台按文档闭环** | ⏳ 待实施（下一优先项） | — | — | 见 §9.3 P2 清单 |
| **P3：连续报价 + RFQ 回应** | ⏳ 待实施（依赖 P2 与 P0 通道结论） | — | — | 见 §9.3 P3 清单 |
| **P4：UI 义务与 RFQ 提示** | ⏳ 待实施（可与 P3 后半并行） | — | — | 见 §9.3 P4 清单 |
| **P5：柜台开门后实测启用** | ⏳ 待实施（依赖 P2–P4 + 券商开门） | — | — | 见 §9.3 P5 清单；未通过前生产保持 `buy_sell` |

### 9.2 P0 / P1 实施结果摘要（已入库）

#### （1）P0 交付物（`e4802338`）
- `src/WtQuoteProbe/ProbeCheckOnly.h`：7 类报单/撤单/报价/询价变更动词的硬门禁与 `CHECK-ONLY REPORT` 格式化；
- `src/WtQuoteProbe/QuoteProbe.cpp`：新增 `--check-only` / `--listen-sec N` / `--help`，只读查询合约/行情/`ReqQryForQuote` 并观测 TD `OnRtnForQuoteRsp`；
- `src/WtQuoteProbe/EsunnyQuoteProbe.cpp`：Esunny 纯只读预检（环境变量读取凭据、复用生产登录顺序、观测合约/权限/报价快照并监听 `OnRtnEnquiry`）；
- `src/WtQuoteProbe/CMakeLists.txt` 与 `tests/test_probe_check_only.cpp`：独立可选构建（不进默认构建）与 3 条单测；
- 报告显式标注 `quote_permission_verified = NO`（SDK 无 `CanQuote` 字段）。

#### （2）P1 交付物（`3004b838`，含缺陷修复 `b1b2e7ee`）
- **接口契约**：新增 `wtp::WTSRfqInfo`（`Includes/WTSRfqDef.hpp`）；尾置新增 `ITraderSpi::onRtnRfq`、`ITraderApi::quoteInsertRfq`（**默认 `-1` 失败关闭**）、`HftStrategy::on_rfq`、`ITrdNotifySink::on_rfq` 及 `HftStraContext` 转发；
- **报价与 RFQ 提交**：保留 `TraderAdapter::quote` 原符号，新增 `quoteRfq` / `submitQuotePair`，同步失败完整回滚 pair 与预占量；
- **撤单被拒归一**：新增 `handleQuoteCancelReject`，`onTraderError(WEC_ORDERCANCEL, action)` 与旧 `onRspEntrust(..., WEC_ORDERCANCEL)` 统一查 `QuotePairRecord` 分类并通知 `on_cancel_reject`；
- **移除魔法串**：`TraderAdapter` 与 `TraderEsunny` 删除 `"FORCE"`，以插件在途状态为物理真源；
- **剩余量单源记账**：新增 `applyQuoteLegRemaining`（`onPushOrder` 累计 `VolLeft` 唯一写入，`_mtx_quotes` 内算带符号差值、锁外调 `updateUndone`），修复「先状态后成交双扣」与「`AllTraded→Canceled` 二次回滚」；
- **顺带修复框架缺陷（`b1b2e7ee`）**：`WTSCommodityInfo()` 零初始化 `m_pSession(NULL)`，消除堆复用时 `quote()` 解引用野指针崩溃；
- **双柜台一致性单测**：`src/TestUnits/test_quote_gateway_decoupling.cpp`（10 场景 × CTP 子单流 / Esunny Offer 流 = 20 条参数化用例）。

#### （3）验证结论与注意事项
- Linux 原生 ext4 全量干净重建通过；双柜台 Mock **20/20**、HFT/UFT 撤单契约 **18/18 + 20/20**、`WtOptionCore ctest` **30/30**、Esunny 三组模块单测、P0 单测 **3/3**、ABI 闭包 **123/123**、前端 `npm run check` 全部通过；
- 4 日独立回放（`/tmp/opencode/replay_p0_p1`，未写 `dist/`）：`WtBtRunner exit=0`、HARD error=0、**`default.golden` 结构 diff 为空（56 行）**；
- ⚠ **测试退出码陷阱**：`TestUnits` 的 `main` 在断言失败时仍可能返回 `0`（且结尾等待回车），自动化核验必须检查输出中无 `[  FAILED  ]`，不能只看退出码；
- ⚠ **当前行为边界**：真实 CTP/Esunny 尚未覆写 `quoteInsertRfq`，`TraderAdapter::quoteRfq` 对真实柜台按设计**失败关闭**；生产配置未做任何改动。

### 9.3 后续阶段（P2–P5）执行清单与准出门禁

#### P2：双柜台按文档闭环（下一优先项，无外部依赖）
- [ ] `TraderEsunny`：按 §4.5 将 `OnRspOffer` / `OnRtnOffer` 归一化为**逐腿 `WTSOrderInfo(WOF_QUOTE)`**（区分郑商所/上期所 `OrderQty` 与其他所 `BuyOrderQty/SellOrderQty` union），替代当前残缺的 `onPushQuote` 调用；
- [ ] `TraderEsunny`：修正 `EsunnyQuoteState::onOffer` / `onDeleteAck` 判定顺序——区分未受理 `InsertRejected` 与受理后异常终态；`B/C/D/7 + ErrCode != 0` 既推终态又报 `CancelRejected(ALREADY_TERMINAL)`；Live + `ErrCode != 0` 保持 pair 存活并报 `REJECTED_LIVE`；quote 撤单被拒带 `action` 上抛；
- [ ] `TraderEsunny`：`makeTradeInfo` 改为**先 `resolveLeg` 后 `m_oidCache`**，修复 `setTradeType((WTSTradeType)OrderType)` 强转并记录期权 `Premium`；按 `(TradingDay, Exchange, MatchId)` 去重；
- [ ] `TraderEsunny`：校验 `qty ∈ [1, 65535]`、`bid < ask`；等量约束默认覆盖 `CZCE/SHFE/DCE/GFEX`（待 Probe 确认）；
- [ ] `TraderCTP`：审计 `quoteInsert` / `quoteAction` / `notifyQuoteReject` / `notifyQuoteCancelError` 边界，确认与 P1 `handleQuoteCancelReject` 配合无重复/遗漏；
- [ ] **准出门禁**：扩展 `test_esunny_quote_state` 与双柜台一致性测试覆盖上述乱序/归属/校验场景；ext4 全量重建 + `ctest` + 回放 golden 零 diff；生产保持 `buy_sell`。

#### P3：连续报价 + RFQ 回应（依赖 P2；CTP RFQ 通道依赖 P0 实测结论）
- [ ] `WtOptionCore`：`AsyncEvent` 新增 `Rfq`（纳入 `isControl` 永不丢弃），`HftOptionStrategy::on_rfq` 仅拷贝入队，worker 线程独占消费；
- [ ] `WtOptionCore`：OQM 内嵌单合约意图仲裁（**不建第三套状态机**）：同合约多 RFQ 按 FIFO/截止时间**逐笔串行回应不合并**；活 RFQ pair 仅在 `rfq_pair_counts_as_continuous=true`（默认 `false`）且满足连续义务时复用；旧 pair 安全终态后才发新 pair；
- [ ] `WtOptionCore`：新增 `enable_rfq_response`（默认 `false`，仅 `quoting_mode == quote` 有效，`buy_sell` 下强制关闭并告警）、`rfq_max_inflight_replaces` / `rfq_max_responses_per_sec` 全局限流，全部注册进 `ComponentSchemas.h`；
- [ ] `WtOptionCore`：新增有界 `OptionRfqLedger`（单合约 64 条、全局 4096 条，沿用 `OrderTag::MM`，`pairKey → rfqId` 关联）；
- [ ] 策略上下文：新增 `IHftStraCtx::stra_quote_rfq`（默认 `{0,0}`），`HftStraBaseCtx` 接 `TraderAdapter::quoteRfq`，`HftMocker` 提供原生 pair Mock；
- [ ] 柜台覆写 `quoteInsertRfq`：CTP 填 `ForQuoteSysID`；Esunny 字符串拷贝 `EnquiryNo`（严禁 `strtoul`）；
- [ ] CTP RFQ 接收：依据 P0 结论实现 TD `OnRtnForQuoteRsp` 直推，或评审 `ParserCTP` 跨通道转发 / `TraderCTP` 内置 MD 会话；
- [ ] **准出门禁**：RFQ 全生命周期单测（逐笔不合并、限流、模式门禁、过期禁发、风控拦截、线程亲和）+ 全链重编 + 回放 golden 零 diff；生产保持 `buy_sell` + `enable_rfq_response: false`。

#### P4：UI 做市义务与 RFQ 提示（可与 P3 后半并行）
- [ ] `UiSnapshotView.h` / `UiSnapshotBuilder.cpp`：新增 `rfqs`（上限 200 条）与 `obligation`（连续报价覆盖率/价差达标 + RFQ 回应率/时延 p50/p95）；
- [ ] `UiBridge`：`UiEventType::Rfq = 5`，`UiEventFrame` 增加显式 `rfqId` / `rfqStatus`；
- [ ] **必做**：扩展 `src/WtOptionCore/ui/optiontrader-ui/check_protocol_sync.py` 同时扫描 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp`（否则 `types.ts` 事件字段必触发 `ts-only` 失败）；
- [ ] 前端（`src/WtOptionCore/ui/optiontrader-ui/frontend`）：顶部节流告警灯（5s/品种）、`RfqPanel.tsx`、到期月义务聚合、`types.ts` / `socket.ts` / `dataReducer.ts` 同步；
- [ ] 命令：`OptionCommandHandlers` 注册 `RFQRESPOND,<rfqId>`（策略侧实时定价，不采用浏览器价格；过期/重复幂等拒绝）与 `RFQIGNORE,<rfqId>`（`readonly:false` + 二次确认 + 审计日志）；
- [ ] **准出门禁**：`npm run check`（`tsc -b` + `vitest` + 扩展后的 `check_protocol_sync.py`）+ `test_uibridge` 通过；只读模式禁写。

#### P5：柜台开门后实测与灰度启用（依赖 P2–P4 + 券商开通权限）
- [ ] **步骤 A（只读）**：在独立测试账号或授权维护窗口运行 CTP `QuoteProbe --check-only` 与 `EsunnyQuoteProbe --check-only`，归档《只读预检报告》；向券商线下确认期权做市报价权限与席位要求；
- [ ] **阈值标定**：按目标期权品种报撤单量重新标定 WT `riskmon`（`cancel_times_boundary` / `cancel_total_limits`）与策略级 RFQ 限流预算；
- [ ] **步骤 B（实测）**：独立账号/授权窗口发 1 手深虚值双边报价 → 立即整对撤单，验证字段回声、首回报前撤单、撤单被拒、**撤单到终态 P50/P95/P99 时延**、RFQ 通道与回应认定、（中金所）`ReplaceId`；
- [ ] **灰度启用**：单品种仿真/做市账号开启 `quoting_mode: quote` + `enable_rfq_response: true`，核对连续报价覆盖率、RFQ 响应时延、成交零错配/零双记、撤单零卡死后，再逐品种推广。

### 9.4 跟踪日志

| 日期 | 节点 | 记录 |
|---|---|---|
| 2026-12-21 | 设计定稿 | v6 终稿入库（`cdd1b413`），沉淀 v1→v6 共 31 项复核修正 |
| 2026-12-21 | **P0 工具 + P1 完成** | 合并 `master`（`8d36f540`）：P0 只读预检工具（`e4802338`）、`m_pSession` 野指针修复（`b1b2e7ee`）、P1 柜台解耦与 20 条双柜台单测（`3004b838`）、实施记录（`8d36f540`）；全量重建、58 条适配器/契约测试、30/30 `ctest` 与 4 日回放 golden 全部通过；生产未改动 |
| — | P2 启动 | 待填写 |
