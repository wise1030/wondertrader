# 原生报价与询价回应（RFQ）后续详细优化改进方案

- **日期**：2026-12-21
- **版本**：**v1.0（深入复核修订版）**
- **依据文档**：
  - `native-quote-and-rfq-fullchain-design-2026-12-21.md`（**v6.2** 设计方案）
  - `quote-rfq-p0-p1-implementation-2026-12-21.md`（P0/P1 实施、验证与复核勘误记录）
- **代码基线**：`master ef7e16cb`；远程已部署 `20261221_152816_ef7e16cb`
- **当前阶段**：**P1.1 待实施（阻断 P2）**；P0 工具待修正（阻断真实步骤 A）；P2–P5 待实施

---

## 1. 评审准绳与明确不做（Non-Goals）

### 1.1 生产业务目标优先于仿真适配

1. **SimNow 只是验证工具，不是业务目标**：所有状态机、风控、拒单分类与测试验收，以**实际生产业务目标与实盘柜台语义**为准；严禁为了让 SimNow “少报警、多成交、不冻结”而放松业务逻辑。
2. **丢终态 = 状态不可知 = 必须保守卡住**：无论仿真还是生产，只要撤单终态未确认，系统就必须保持在途/冻结，等待真实回报或人工对账；**绝不超时丢弃、不合成已撤终态、不释放预占、不自动查询、不自动解冻、不强制重发冲开闩锁**。
3. **测试验收看状态守恒，不看仿真零告警**：测试必须断言订单/预占/持仓守恒、幂等与保守冻结正确，而不是以“SimNow 运行无 `CancelStuck` / 无 `CANCEL-UNCONFIRMED`”作为通过标准。

### 1.2 不得为适配 SimNow 而修改的既有合理设计

| SimNow 常见现象 | 系统应有表现（生产保护，禁止削弱） |
|---|---|
| 撤单 ACK / 终态回报频繁延迟或丢失 | 超时退避、保守冻结（`m_cancelStuck` / zombie halt）、抑制新报价、持续告警；**不自动查询、不自动解冻、不合成终态** |
| `20029` / `81004` 重复撤单或已终态后撤单被拒 | 归类 `WCRT_ALREADY_TERMINAL`，停止无意义重试，等待/核对终态，**不误判为插入失败、不重复回滚** |
| 账户可用资金不足（`20018`） | 如实上抛柜台拒单并计入风控/暂停恢复流程；**不改策略风控或报价逻辑去追逐仿真成交** |
| 批量行情推送时间戳落后墙钟（~500ms backlog 告警） | 保留延迟观测与保护；如需优化，仅在框架诊断层区分“行情时间戳滞后”与“策略 CPU 阻塞”，**不盲目放宽风控阈值** |
| 开盘行情未就绪 / 波动率数据集离群 | CTG purge 撤单维护、L1 数据集门禁拒拟合；**不降低数据质量门禁** |
| 同向连续成交（`SIDE_FILL_BREAKER`） | 撤单并暂停该侧报价；**不放宽默认熔断阈值来适配仿真** |

---

## 2. P1.1：生产级状态机与内存安全加固（阻断 P2）

> **目标**：修复深入复核确认的 P1 状态机回归、内存安全与并发边界，确保丢终态时按第 1.1 条**收敛到明确的保守冻结态**，而非清闩锁空转。

### 2.1 `AlreadyPending` 返回契约与保守冻结闭环（最高优先级）

- **问题证据**：
  - `src/TraderEsunny/TraderEsunny.cpp:1440-1447`：`beginCancel(..., false)` 返回 `AlreadyPending` 时统一返回 `-1`；
  - `src/WtCore/TraderAdapter.cpp:1402-1411`：`doQuoteCancel` 将 `-1` 视为同步失败，执行 `record.cancelInFlight = false`，误清适配器闩锁；
  - `src/WtOptionCore/quote/OptionQuoteManager.cpp:1412-1421, 1534-1546`：`sent=false` 不递增 `cancelAttempts`，导致永远进不了 `m_cancelStuck`，每轮超时穿透适配器空转；
  - `src/WtCore/TraderAdapter.cpp:1654-1655`、`OptionQuoteManager.cpp:1598-1607`：`cancelAll` / `sendCancelAll` 将 `AlreadyPending` 当作未处理，漏报活 pair 或再次清闩锁。
- **修改方案**：
  1. **保持 `forceNewAttempt=false`**，不恢复 `"FORCE"` 魔法串，不新增看门狗强制物理重发。
  2. 为 `ITraderApi::quoteAction` 明确返回码契约（或在尾置新增带默认实现的查询/扩展接口，保持旧签名兼容）：
     - `0`：本次物理撤单已发送；
     - `1`（或约定正数）：`AlreadyPending`，物理撤单此前已在途，本次未重复发送；
     - `<0`：同步发送失败（未进入在途）。
  3. `TraderAdapter::doQuoteCancel` 收到 `AlreadyPending` 时：
     - **保持** `record.cancelInFlight = true`（若此前为 `true`）；
     - 不增加 `cancelAttempt`、不写 `_cancel_time_cache`、不重复计物理撤单；
     - 向 OQM 返回“在途未确认”而非“同步失败”。
  4. `OptionQuoteManager` 在撤单等待超过既有超时/重试预算仍无终态时，**置 `m_cancelStuck = true`**（`OptionQuoteManager.cpp:75-82` 抑制新报价 + 30s/60s 节流 ERROR 告警），保持 `pair.cancelInFlight = true` / `cancelPending = true`，**不进入 `cancelRetryPending` 空转**。
  5. `cancelAll` / `sendCancelAll` 将 `AlreadyPending` 的 pair 明确计入“在途未确认/阻塞中”集合，不得从跟踪中漏掉或清除在途标记。
  6. 仅在收到**真实终态回报**（`onPushOrder` 终态）或**明确撤单被拒**（`handleQuoteCancelReject`）时解除在途/冻结。

### 2.2 字符串边界与栈溢出防护

- **问题证据**：
  - `src/WtCore/TraderAdapter.cpp:1545`：`wt_strcpy(record.rfqId, rfqId)` 写入栈上 `QuotePairRecord::rfqId[64]`；`wt_strcpy` 未传长度时直接 `strlen + memcpy`（`src/Includes/WTSMarcos.h:94-99`），长度 ≥64 即栈溢出；
  - `TraderAdapter.cpp:2848`：`wt_strcpy(copy.channelId, _id.c_str())` 写入 `channelId[32]`，通道 ID ≥32 时同样溢出。
- **修改方案**：`quoteRfq` 入口校验 `rfqId` 非空且 `strnlen(rfqId, 64) < 64`；`channelId` 回退拷贝显式限长（`sizeof(copy.channelId) - 1`）或超长拒绝并告警；同步审计 P0 探针所有 SDK 定长字段拷贝。

### 2.3 并发 ABA 与同步回调重入防护

- **问题证据**：
  - `TraderAdapter.cpp:1371-1411`：`doQuoteCancel` 锁外调用 `quoteAction` 后无条件回写 `cancelInFlight = sent`，`cancelAttempt` 只增不校验；同步快速拒单或旧 attempt 迟到拒单会覆写新状态；
  - `TraderAdapter.cpp:1549-1579` + `:1947-1974`：`submitQuotePair` 在 API 返回 `<0` 前若同步触发拒单回调，`rollbackQuoteLeg` 已回滚一次，`ret<0` 分支又无条件回滚一次（非等量 `10/6` 或同合约有其他活单时错账）；返回 `>=0` 前若已同步终态，会把死 pair 返回给 OQM；
  - `quoteRfq` 对未覆写柜台每次调用都空转一轮“建 pair → 预占 → 擦除 → 回滚”并输出 5 条日志。
- **修改方案**：
  1. `doQuoteCancel` 在锁内记录本次 `attemptId`（或在调用前预登记 `cancelInFlight=true` 并分配 `attemptId`），回调与返回后回写均校验 `attemptId` 匹配；迟到旧 attempt 回报只记录日志，不改新状态。
  2. `submitQuotePair` 在 `ret<0` 回滚前检查该腿 `rolledBack` / pair 是否已被同步回调终态化，确保 `_undone_qty` 恰好回滚一次；若同步回调已推终态，按实际终态语义返回或拒绝登记。
  3. 对明确不支持 `quoteInsertRfq` 的柜台路径提供前置能力查询或在 `submitQuotePair` 内保证幂等回滚。

### 2.4 `onPushOrder` 终态显式化

- **问题证据**：
  - `TraderAdapter.cpp:2585-2613` 仅对 `WOS_Canceled` 传 `terminal=true`，其余状态走 `applyQuoteLegRemaining(..., VolLeft, false)`；
  - `applyQuoteLegRemaining`（`:1347-1353`）将 `VolLeft<=0` 直接判为 `terminal + rolledBack`；而 `WTSOrderInfo::isAlive()`（`WTSTradeDef.hpp:353-365`）对 `WOS_Submitting('a')` / `WOS_NotTraded_NotQueuing('4')` 返回 `true`，一旦 `VolLeft=0` 被误杀，后续在途回报无法恢复预占；
  - `WOS_AllTraded` 若 `VolLeft>0` 则不判终态，与 `:2622` 的 `markTerminal` 集合分裂；`isError()==true` 但状态非 `WOS_Canceled` 时不回滚 `_undone_qty`。
- **修改方案**：定义报价腿显式终态集合（`WOS_AllTraded`、`WOS_Canceled`、确认错单终态），仅对显式终态置 `terminal/rolledBack`；非终态 `'4'/'a'` 即使 `VolLeft=0` 也保持原预占并告警；`WOS_AllTraded` 强制 `newRemaining=0` 且 `terminal=true`。

### 2.5 P1.1 测试矩阵与准出门禁

- [ ] **真实插件状态机集成测试**（不再只用纯 Mock `quoteAction`）：链接 `EsunnyQuoteState` / `TraderEsunny` 报价路径，覆盖：
  1. 首发撤单 → 无 ACK/终态 → 普通 `cancel()` 去重（0 次新物理请求）→ `cancelQuote()` 返回 `AlreadyPending` 且双层闩锁保持 `true` → 超时进入 `m_cancelStuck`、抑制新报价、无重复 `ReqOrderDelete`；
  2. 迟到旧 attempt 拒单不清除新 attempt 闩锁；
  3. `cancelAll` 对在途未确认 pair 不遗漏、不清闩锁；
  4. 真实终态到达后解除在途与 `CancelStuck`。
- [ ] **内存与重入测试**：`rfqId` 长度 `63/64/65/1024` 边界；非等量 `bid=10, ask=6` 下同步回调重入 `<0` / `>=0` 的 `_undone_qty` 恰好一次守恒；`'4'/'a' + VolLeft=0 → Live` 不误杀；`AllTraded + VolLeft>0` 正确终态。
- [ ] **工程门禁**：ext4 全量重建；`TestUnits` / `TestUnitsUft` / `ctest` 全绿（检查 `[ FAILED ]` 而非仅看退出码）；四日回放 `default.golden` diff 为空；生产保持 `buy_sell`。

---

## 3. P0：只读探针工具修正（阻断真实步骤 A）

> **目标**：在独立账号/授权窗口执行步骤 A 前，消除凭据、线程生命周期与输出失真问题，确保工具行为与报告诚实一致。

- [ ] **凭据与 CLI 失败关闭**（`src/WtQuoteProbe/QuoteProbe.cpp`）：
  - 新增 `QP_PASS` / `QP_AUTHCODE` / `QP_APPID` 环境变量读取，移除默认硬编码真实凭据；禁止命令行位置参数传明文密码；
  - 默认模式改为 `CheckOnly`，主动报价/报单必须显式指定 `--active`；未知参数（如误写 `--check_only`）打印用法并返回非零；
  - 所有 `BrokerID/UserID/AppID/AuthCode` 定长字段使用限长拷贝。
- [ ] **只读边界诚实化**：
  - `ReqSettlementInfoConfirm`（`QuoteProbe.cpp:193-197`）属于柜台会话状态写入：独立测试账号可保留但必须在报告中单独列示 `settlement_confirm_sent`；若要求严格零写入则跳过并标注；
  - 报告区分 `trading_mutations_sent` 与会话握手，不再笼统宣称“整个会话零副作用”。
- [ ] **线程同步与生命周期**（`QuoteProbe.cpp` / `EsunnyQuoteProbe.cpp`）：
  - 消除 SDK 回调线程与报告线程对 `CheckOnlyReport`（含 `std::string`）、`m_done/reportPrinted` 的无同步读写（加锁快照或单线程事件循环）；
  - `EsunnyQuoteProbe.cpp:201-205` 的 detached 线程改为可 `join` 的 worker 或由主线程统一计时，杜绝主线程 `destroyer(api)` + `free_library`（`:363-366`）后的 UAF；防止重复 `OnApiReady` 派生多线程；
  - CTP 主循环 90s 硬上限改为 `max(loginTimeout, listenSec + margin)`，报告记录实际监听时长；认证/登录失败立即置 `done` 退出，不再干等 90s。
- [ ] **预检输出修正**（`EsunnyQuoteProbe.cpp`）：
  - `BuyTradeRight/SellTradeRight` 按 SDK `char` 语义（`'0'=正常 / '1'=禁止 / '2'=只可平仓`，`DstarTradeApiDataType.h:191-194`）输出字符与含义，不再打印 `48/49/50`；
  - 交易所映射与生产 `TraderEsunny::mapExchangeId` 对齐（`'F'=GFEX`、`'G'=SGE`，未知返回 `UNKNOWN` 而非默认 `GFEX`）；
  - 未指定 `--contract` 时明确提示跳过合约级检查；修正 `CommodityNo` 空串前缀全匹配；写入 `ContractSize` 到 `volumeMultiple`；删除自赋值语句；
  - 日志脱敏：不输出 `UdpAuthCode` 与 `authcode` 尾缀；SDK 定长字符数组先拷贝补 NUL 再构造 `std::string`。
- [ ] **仓库与测试治理**：
  - 清理或移出 git 跟踪的旧二进制 `src/WtQuoteProbe/QuoteProbe`、`QuoteProbe_se`、`QuoteProbe_sm` 及历史探针日志/流文件（先确认无保留价值并备份）；
  - 用 **Mock `CThostFtdcTraderApi` / `IDstarTradeApi` vtable 拦截测试**替换对 `dlopen` 架构无效的 `nm` 符号检查，注入回调验证零报单/零报价/零撤单/零询价请求；
  - 将 `test_probe_check_only` 接入可选 CTest 门禁。

---

## 4. P2：双柜台生产语义闭环（依赖 P1.1）

- [ ] **Esunny 快照与实时回报分离**：
  - `OnRspOffer`（查询/快照，`DstarTradeApi.h:78-79`）与 `OnRtnOffer`（实时通知，`:118-119`）传入不同事件源；快照中的历史 `ErrCode` 不得误判为新的插入/撤单被拒。
- [ ] **`QuoteEvent` 双动作表达**：
  - 扩展 `src/TraderEsunny/EsunnyQuoteState.h:71-76` 的 `QuoteEvent`（当前仅单一 `kind`），支持同时表达“需推送双腿终态”与“上抛 `CancelRejected(ALREADY_TERMINAL / REJECTED_LIVE)`”；
  - 落实设计 §4.5：未受理 `FAIL('8')` 仅报一次 `InsertRejected`；已受理后 `FAIL('8')` 走异常终态回滚；终态 `+ ErrCode!=0` 既推终态又报 `ALREADY_TERMINAL`；Live `+ ErrCode!=0` 保持 pair 存活并报 `REJECTED_LIVE`。
- [ ] **Esunny 撤单被拒补传 `action`**：
  - `TraderEsunny.cpp:1807-1819` `OnRspOrderDelete` 报价分支根据 `m_quoteState` 快照构造带腿 `UserTag`、`EntrustID`、`OrderID` 的 `WTSEntrustAction`，传入 `onTraderError(err, action)`，确保到达 `handleQuoteCancelReject`。
- [ ] **合成逐腿 `WTSOrderInfo` 与 `_orderids` 冲突**：
  - 按 §4.5 字段规范合成买/卖双腿；若柜台仅提供共享 `Offer.OrderId`，生成带方向后缀的框架内部腿 ID（或让 `TraderAdapter` 对 `WOF_QUOTE` 按 `localid` 去重），避免 `_orderids`（`TraderAdapter.cpp:2407-2434`）把卖腿当重复单漏计统计/平仓冻结；
  - `OnRtnOffer` 与 `OnRtnOrder` 去重键纳入 `ErrCode`，避免吞掉不同错误码的撤单被拒。
- [ ] **成交归属、字段与去重**：
  - `makeTradeInfo` 先 `m_quoteState.resolveLeg` 后 `m_oidCache`；修正 `setTradeType((WTSTradeType)OrderType)` 强转并记录期权 `Premium`；
  - 按 `(TradingDay, Exchange, MatchId)` 去重；评估并为 `WtCore::onPushTrade` 增加有界实时成交 ID 去重（不影响 `onRspTrades` 快照，须回放验证）。
- [ ] **报价参数校验**：`qty ∈ [1, 65535]` 防 U16 截断、`bid < ask`；等量约束默认覆盖 `CZCE/SHFE/DCE/GFEX`（待 Probe 确认）。
- [ ] **CTP 边界审计**：核查 `quoteInsert` / `quoteAction` / `notifyQuoteReject` / `notifyQuoteCancelError` 的三通道幂等、未知/歧义 `QuoteRef` 处理与 P1.1 终态集合配合。
- [ ] **准出门禁**：SDK 无关单测 + 双柜台适配器/网关集成测试全绿；ext4 全量重建 + 回放 golden 零 diff；生产保持 `buy_sell`。

---

## 5. P3：连续报价 + RFQ 回应（依赖 P2 与 CTP 通道结论）

- [ ] **AEP RFQ 有界队列**：
  - 新增 `AsyncEvent::Rfq` 时**不直接纳入无界绕过的 `isControl`**（`OptionAsyncEventProcessor.cpp:312-342` 控制事件可突破 `kMaxTraderQueue=65536`）；
  - 为 RFQ 定义独立有界容量、溢出审计与告警策略；`HftOptionStrategy::on_rfq` 仅做拷贝与入队，worker 线程独占 OQM 与账本。
- [ ] **RFQ 全局唯一身份**：
  - 定义 `rfqKey = (tradingDay, stdCode, rfqId)`（必要时含 `channelId/direct`），贯穿 `TraderAdapter` 去重、`OptionRfqLedger`、OQM 关联与 UI 命令；
  - `TraderAdapter` 去重记忆按交易日清理；移除只写不读的 `_rfq_inbox` 死缓冲，或改为有正式消费者的队列；回报线程仅做短锁拷贝，避免在 TD 线程做堆分配与同步日志 IO。
- [ ] **OQM 内嵌单合约意图仲裁**：
  - 同合约多 RFQ 按 FIFO/截止时间**逐笔串行回应，不合并交易所回应义务**；旧 pair 双腿安全终态后才发新 pair；
  - `enable_rfq_response` 默认 `false` 且仅 `quoting_mode == quote` 有效；`rfq_pair_counts_as_continuous` 默认 `false`；
  - `rfq_max_inflight_replaces` / `rfq_max_responses_per_sec` 接入 `checkCancelLimits` 与 `RiskFilterChain`；减仓/对冲普通单优先级最高；全部新键注册进 `ComponentSchemas.h` 并补 schema 测试。
- [ ] **有界账本与上下文/柜台接线**：
  - `OptionRfqLedger`（单合约 64 条、全局 4096 条，沿用 `OrderTag::MM`）；
  - `IHftStraCtx::stra_quote_rfq`、`HftStraBaseCtx`、`HftMocker` 原生 pair Mock；
  - CTP `quoteInsertRfq` 填 `ForQuoteSysID`；Esunny `quoteInsertRfq` 原样字符串拷贝 `EnquiryNo`（严禁 `strtoul`）；
  - CTP RFQ 接收依据“券商确认 + 交易时段 TD/MD 对比抓包”结论实现 TD `OnRtnForQuoteRsp` 直推或评审 `ParserCTP` 跨通道转发 / `TraderCTP` 内置 MD 会话。
- [ ] **生产做市义务参数模型**：
  - 按交易所/品种配置回应截止窗口、最小报价持续时间、最大价差、最小数量、交易时段与 `rfq_pair_counts_as_continuous` 规则，作为仲裁与 UI 义务计算的唯一依据。
- [ ] **准出门禁**：RFQ 全生命周期单测（逐笔不合并、跨日同号不丢、限流、模式门禁、过期禁发、风控拦截、队列溢出、worker 线程亲和）+ 全链重编 + 回放 golden 零 diff；生产保持 `buy_sell` + `enable_rfq_response: false`。

---

## 6. P4：UI 可观测与人工接管

- [ ] **快照与事件协议**：`UiSnapshotView.h` / `UiSnapshotBuilder.cpp` 新增 `rfqs`（上限 200 条，活跃优先）与 `obligation`（连续报价覆盖率/价差达标 + RFQ 回应率/时延 p50/p95）；`UiEventType::Rfq = 5`，`UiEventFrame` 增加 `rfqKey/rfqStatus`。
- [ ] **协议检查盲区修补（必做）**：扩展 `src/WtOptionCore/ui/optiontrader-ui/check_protocol_sync.py` 同时扫描 `UiSnapshotBuilder.cpp` 与 `UiBridge.cpp`，并以 `test_uibridge` + `dataReducer.test.ts` 钉住编解码。
- [ ] **前端**：顶部节流告警灯（5s/品种）、`RfqPanel.tsx`、到期月义务聚合、`types.ts` / `socket.ts` / `dataReducer.ts` 同步；通过 `npm run check`（`tsc -b` + `vitest` + 扩展后的协议检查）。
- [ ] **人工命令**：`RFQRESPOND,<rfqKey>`（策略 worker 按当前 theo/风控实时定价，过期/重复/在途幂等拒绝）与 `RFQIGNORE,<rfqKey>`（二次确认 + 审计日志，`readonly:false` 才可写）。

---

## 7. P5：生产准入、实测与灰度（依赖 P2–P4 + 券商开门）

- [ ] **步骤 A（只读基线）**：在独立测试账号或授权维护窗口运行修正后的 CTP `QuoteProbe --check-only` 与 `EsunnyQuoteProbe --check-only`，归档《只读预检报告》；向券商线下确认期权做市报价权限与席位要求。
- [ ] **阈值标定**：按目标期权品种真实报撤单量标定 WT `riskmon`（`cancel_times_boundary` / `cancel_total_limits`）与策略级 RFQ 限流预算，而非沿用 SimNow 经验值。
- [ ] **步骤 B（生产语义实测）**：独立账号/授权窗口发 1 手深虚值双边报价 → 立即整对撤单，验证字段回声、首回报前撤单、撤单被拒、撤单到终态 P50/P95/P99、RFQ 通道与回应认定、（中金所）`ReplaceId`、**丢终态/重复回报下的保守冻结行为**。
- [ ] **灰度启用**：单品种仿真/做市账号先开启 `quoting_mode: quote` + `enable_rfq_response: false` 验证连续报价覆盖率与账实一致，再按需开启 `enable_rfq_response: true`；以**账实零错配、风控零失效、义务达标**为准入，逐品种推广。

---

## 8. 工程与发布治理（贯穿各阶段）

- [ ] **发布 SOP 与脚本**：修订 `docs/OPTION_OPS_MANUAL.md`（当前 §3.3–3.4 仅晋升 `libWtOptionCore.so`，与 `WtCore` 静态内嵌于 `WtRunner` 冲突）与 `scripts/deployment/deploy-futu.sh`（补 `libTraderEsunny.so` 等），明确同批构建、备份、原子替换、校验 `WtRunner` / `WtUftRunner` 与全部活动 `Trader*.so`。
- [ ] **ABI 闭包与旧插件隔离**：
  - 补 `nm -DC` 符号与 vtable 槽位抽查门禁，覆盖 `WtHftStraFact` 与各 `Test*` harness；
  - 明确 `scripts/check_abi_headers.py` 仅覆盖 `WtOptionCore` `.h` 闭包，不替代框架/vtable 检查；
  - 在备份确认后，将远程部署目录非活动的旧 `Trader*.so`（如期权 7 月 `libTraderCTPOpt.so`、期货 5 月各 `Trader*.so` 与 9 月 `libTraderCTP.so`）移出插件扫描目录隔离，禁止新旧混跑。
- [ ] **文档同步**：每次阶段完成后同步更新设计方案 §9 看板、实施记录与本文档跟踪表。

---

## 9. 执行顺序与跟踪表

| 顺序 | 工作包 | 前置依赖 | 阻断目标 | 状态 |
|---|---|---|---|---|
| 1 | **P1.1 状态机与内存安全加固** | 无 | **阻断 P2** | ✅ 已完成（`4fc029e8`；真实 `EsunnyQuoteState` 集成 + OQM 冻结测试通过） |
| 2 | **工程治理：SOP 更新 + 远程旧插件隔离 + v6.2 文档** | 无 | 阻断后续发布 | ✅ SOP/`deploy-futu.sh`/ABI 门禁已更新（`e25e4344`）；⏳ 远程旧插件隔离待下次发布窗口执行 |
| 3 | **P0 探针工具修正** | 无（可与 P1.1/P2 并行） | **阻断真实步骤 A** | ✅ 已完成（`abab3088`；Mock SPI vtable 拦截测试 2/2、CLI 失败关闭、旧二进制已备份移除） |
| 4 | **P2 双柜台生产语义闭环** | P1.1 | 阻断 P3 | ✅ 已完成（`b5b11152`；Esunny 快照/实时分离、双动作、逐腿合成、成交归属/去重、CTP 幂等） |
| 5 | **P3 连续报价 + RFQ 回应** | P2 + CTP RFQ 通道结论 | 阻断 P4/P5 | ✅ 代码与单测已完成（`b76dfce8`；默认关闭，回放 golden 零 diff）；CTP TD/MD 路由待交易时段确认 |
| 6 | **P4 UI 义务与 RFQ 提示** | P3 协议稳定（可后半并行） | 阻断 P5 灰度 | 🔄 C++ 快照/事件/命令与协议检查已完成；前端面板与 `npm run check` 进行中 |
| 7 | **P5 生产实测与灰度启用** | P2–P4 + 券商开通权限 | 生产 `quote` 准入 | ⏳ 待实施（**外部依赖**：独立测试账号/授权维护窗口 + 券商做市报价权限确认） |

| 日期 | 节点 | 记录 |
|---|---|---|
| 2026-12-21 | 深入复核与原则确认 | 明确“生产业务目标优先于 SimNow 适配”；确认 `AlreadyPending` 丢终态应保守冻结而非强制重发或超时丢弃；形成 P1.1–P5 修订清单 |
| 2026-12-21 | **P1.1 完成** | `4fc029e8`：`AlreadyPending` 保持双层闩锁并收敛 `m_cancelStuck` 保守冻结（不重发、不计物理撤单、不丢弃）；限长、ABA/同步重入、显式终态、RFQ 跨日去重；ext4 全链重建、回放 golden 零 diff |
| 2026-12-21 | **P0 修正 + 发布治理完成** | `abab3088`（探针默认只读/失败关闭、主线程计时、权限/交易所映射、Mock SPI 拦截测试、旧二进制备份移除）；`e25e4344`（SOP 同批 ABI 部署、`deploy-futu.sh` 补 Esunny 插件） |
| 2026-12-21 | **P2 + P3 完成** | `b5b11152`（双柜台生产语义闭环）、`b76dfce8`（有界 AEP RFQ、`OptionRfqLedger`、OQM 内嵌逐笔仲裁、全局预算、`stra_quote_rfq`、CTP `ForQuoteSysID`）；双柜台/契约 52/52、UFT 20/20、`ctest` 30/30、ABI 124/124、回放 golden 零 diff |
