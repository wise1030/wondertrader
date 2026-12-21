# 原生报价与询价回应（P0 / P1）实施与验证记录

- **日期**：2026-12-21
- **依据方案**：`native-quote-and-rfq-fullchain-design-2026-12-21.md`（v6 终稿）
- **实施范围**：**P0（Probe 只读预检工具）** 与 **P1（`TraderAdapter` 柜台解耦 + 双柜台 Mock 一致性测试）**
- **生产状态（提交时点）**：P0/P1 提交时未改动生产配置与远程进程；**2026-12-21 15:29 已同批部署 `20261221_152816_ef7e16cb`**（见 §5.4），配置仍保持 `buy_sell`，`enable_rfq_response` 未启用
- **深入复核状态（2026-12-21 复审）**：P1 适配器层目标达成，但复审发现 **P1.1 状态机/内存安全待修项（阻断 P2）** 与 **P0 探针实测前待修项**；原记录部分验证证据与范围表述已在 **§5** 勘误
- **后续详细方案**：`quote-rfq-optimization-plan-2026-12-21.md`（依据设计方案 **v6.2**）

---

## 1. P0：Probe 只读预检工具（`--check-only`）

### 1.1 交付文件

| 文件 | 说明 |
|---|---|
| `src/WtQuoteProbe/ProbeCheckOnly.h` | SDK 无关的只读模式定义、`ProbeCheckOnlyGuard` 变更动词硬门禁（覆盖报单/撤单/报价/报价撤单/Offer/新 Offer/询价请求共 7 类动词）、`CheckOnlyReport` 结构化报告格式化 |
| `src/WtQuoteProbe/QuoteProbe.cpp` | CTP Probe 新增 `--check-only` / `--listen-sec N` / `--help`：`sendOrder`/`sendQuote`/`sendQuoteAction` 入口硬门禁拦截；只读执行登录、`ReqQryInstrument`、`ReqQryDepthMarketData`、`ReqQryForQuote` 并监听 TD `OnRtnForQuoteRsp`；输出《CHECK-ONLY REPORT》 |
| `src/WtQuoteProbe/EsunnyQuoteProbe.cpp` | 新增 Esunny V10 纯只读预检工具（唯一模式即 `--check-only`，源码不含任何报单/撤单/报价/询价请求）：复用 `TraderEsunny` 登录与系统信息上报顺序，观测合约快照、`OnRspTradeRight`、报价快照计数并监听 `OnRtnEnquiry`；凭据仅从 `ESUNNY_USER` / `ESUNNY_PASS` 等环境变量读取 |
| `src/WtQuoteProbe/CMakeLists.txt` | 独立可选构建（**未加入顶层默认构建**，避免无 SDK 环境配置失败） |
| `src/WtQuoteProbe/tests/test_probe_check_only.cpp` | 只读门禁与报告格式单测 |

### 1.2 安全边界

- `--check-only` 下 `mutating_requests_sent` 恒为 `0`；即使控制流误入发单/报价/撤单函数，`ProbeCheckOnlyGuard` 也会直接拦截并返回；
- 报告显式输出 `quote_permission_verified : NO`——CTP 与 Esunny SDK 均无 `CanQuote` 字段，只读预检**不能**证明报价权限已开通，须券商线下确认或步骤 B 最小报价实测；
- **未对生产账号发起网络登录**：为避免顶掉线上 `WtRunnerOption` / `WtRunnerFutu` 会话，真实柜台的步骤 A 预检须在独立测试账号或券商批准的维护窗口执行。

### 1.3 授权窗口执行命令（步骤 A）

```bash
# 构建（Linux 原生 ext4）
cmake -S src/WtQuoteProbe -B ~/build/quote_probe -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build/quote_probe -j4

# CTP 只读预检（凭据全部经环境变量传入；默认即 --check-only，未知参数失败关闭）
QP_FRONT=tcp://<front> QP_BROKER=<broker> QP_USER=<acct> QP_PASS=<pwd> \
  QP_APPID=<appid> QP_AUTHCODE=<authcode> \
  ~/build/quote_probe/QuoteProbe --check-only --listen-sec 10 cu2701C70000 SHFE

# Esunny 只读预检
ESUNNY_USER=<acct> ESUNNY_PASS=<pwd> \
  ~/build/quote_probe/EsunnyQuoteProbe --check-only --contract MA701 \
  --front-ip 61.163.243.173 --front-port 6668 --listen-sec 10
```

---

## 2. P1：`TraderAdapter` 柜台解耦

### 2.1 接口契约（全部尾置 additive，不改既有虚函数签名与 `WTS*` 布局）

- 新增 `src/Includes/WTSRfqDef.hpp`：`wtp::WTSRfqInfo`（`rfqId[64] / stdCode[64] / direct / exchTimeMs / recvMs / channelId[32]`）；
- `ITraderSpi::onRtnRfq(const WTSRfqInfo*)`：默认空实现；
- `ITraderApi::quoteInsertRfq(bid, ask, rfqId)`：**默认 `return -1;` 失败关闭**，未覆写的柜台绝不发出无询价号的假回应；
- `HftStrategy::on_rfq(const WTSRfqInfo*)`、`ITrdNotifySink::on_rfq(const WTSRfqInfo*)`：默认空实现；
- `HftStraContext::on_rfq`：非空校验后同步转发给策略（指针仅回调期有效，接收方须拷贝）。

### 2.2 `WtCore::TraderAdapter` 修订

1. **保留原 `quote(...)` 符号，新增 `quoteRfq(...)`**
   - 二者共享私有 `submitQuotePair(..., rfqId)`；
   - 连续报价走 `_trader_api->quoteInsert`；RFQ 回应设置 `BT_FORQUOTE`、记录 `QuotePairRecord.isRfqResponse/rfqId` 并走 `_trader_api->quoteInsertRfq`，同步 `< 0` 时完整回滚 pair 与预占量并返回 `{0,0}`。
2. **报价撤单被拒归一化（CTP / Esunny 一致）**
   - 新增 `handleQuoteCancelReject(localid, pairKey)`：直接查 `QuotePairRecord`，双腿均终态 → `WCRT_ALREADY_TERMINAL`，否则 → `WCRT_REJECTED_LIVE`；清除 `cancelInFlight` 并调用 `sink->on_cancel_reject`；
   - `onTraderError(WEC_ORDERCANCEL, action)`（经 `handleCancelReject` 优先识别报价腿）与旧 `onRspEntrust(..., WEC_ORDERCANCEL)` 统一汇入该入口，不再落入普通单 `_orders` 未命中的 `UNKNOWN` 分支。
3. **移除 `"FORCE"` 魔法字符串**
   - `doQuoteCancel` 不再向 `UserTag` 写 `"FORCE"`；`TraderEsunny::quoteAction` 同步删除 `strcmp(..., "FORCE")`，以 `EsunnyQuoteState` 自身 `cancelInFlight` 为物理在途唯一真源。
4. **报价腿剩余量单源写入 + `_undone_qty` 锁外差值同步**
   - 新增 `applyQuoteLegRemaining(localid, newRemaining, terminal)`：`onPushOrder` 的累计 `VolLeft` / 终态为唯一写入源；`_mtx_quotes` 内原子更新 `remaining/terminal` 并计算带符号差值 `sign * (newOpen - oldOpen)`，**释放锁后**再调用 `updateUndone`；
   - 修复两处现存隐患：① 状态回报先于成交回报时 `onPushTrade` 的 `remaining -= vol` 双扣；② `AllTraded(VolLeft=0)` 先于 `Canceled` 到达时的二次回滚；
   - `onPushTrade` 对报价腿不再触碰 `remaining` / `_undone_qty`，仅更新持仓、成交统计、`sink->on_trade`、自成交检查与日志。

### 2.3 测试中发现并修复的框架层缺陷

- **`WTSCommodityInfo::m_pSession` 未初始化野指针（`src/Includes/WTSContractInfo.hpp`）**
  - **现象**：同一进程连续实例化 `TraderAdapter` 并调用 `quote()` 时，第二个用例在 `WTSSessionInfo::isInTradingTime` 内段错误（首个用例因新堆页恰好为 0 而侥幸通过）；
  - **根因**：`WTSCommodityInfo()` 仅初始化 `m_nFeeAlg(-1)`，`m_pSession` 未初始化，复用脏堆内存时 `getSessionInfo()` 返回野指针；
  - **修复**：构造函数改为 `WTSCommodityInfo(): m_pSession(NULL), m_nFeeAlg(-1){}`（仅零初始化指针，不改布局与标量默认值，零有效行为变更）。

---

## 3. 验证结果（Linux 原生 ext4 全量干净重建 `/root/build/quote_p0_p1`）

| 验证项 | 结果 |
|---|---|
| **全量干净编译** | `WtCore`、`WtUftCore`、`WtOptionCore`、30 个测试目标、`TestUnits`、`TestUnitsUft`、`TraderCTP`、`TraderCTPMini`、`TraderCTPOpt`、`TraderEsunny`、`WtBtRunner`、`WtDataStorage` 全部通过 |
| **新增双柜台一致性单测** | `CtpAndEsunny/QuoteGatewayDecouplingTest`（10 场景 × CTP 子单流 / Esunny Offer 流 = **20/20 通过**）：覆盖双通道撤单被拒归一、剩余量单源与 `_undone_qty` 差值同步、`AllTraded→Canceled` 不双回滚、插入拒单恰好一次、同步失败回滚、`quoteRfq` 失败关闭与令牌透传、RFQ 拷贝与去重 |
| **既有撤单被拒契约单测** | `TestUnits`（WtCore）**18/18 通过**；`TestUnitsUft`（UFT）**20/20 通过** |
| **`WtOptionCore` 回归** | `ctest` **30/30 通过** |
| **Esunny 模块单测** | `test_esunny_order_tracker`、`test_esunny_quote_state`、`test_parser_esunny` 全部通过 |
| **P0 只读门禁单测** | `test_probe_check_only` **3/3 通过**；`nm` 核验 `EsunnyQuoteProbe` 二进制**零变更类 API 引用** |
| **ABI 头文件闭包** | `scripts/check_abi_headers.py` 通过（123 个头文件，闭包无缺口） |
| **4 日端到端回放** | 独立目录（`/tmp/opencode/replay_p0_p1`，未触碰 `dist/`）回放 `20260602–20260605`：`WtBtRunner exit=0`、HARD runtime error = 0、**`default.golden` 结构 diff 为空（56 行完全一致）** |
| **前端检查** | `npm run check`（`tsc -b` + `vitest` + `check_protocol_sync.py`）通过 |

---

## 4. 后续阶段边界（本次未实施）

- **P2**：`TraderEsunny` Offer 状态归一化（合成双腿 `WTSOrderInfo`、`EsunnyQuoteState::onOffer` 判定顺序、成交归属修正、等量与 U16 校验）与 `TraderCTP` 边界审计；
- **P3**：AEP `AsyncEvent::Rfq`、OQM 内嵌单合约意图仲裁（逐笔 FIFO + 全局限流）、`OptionRfqLedger`，以及 CTP/Esunny 覆写 `quoteInsertRfq`（`ForQuoteSysID` / `EnquiryNo`）——在 P3 完成前，P1 的 `quoteRfq` 对真实柜台按设计**失败关闭**；
- **P4**：UI 做市义务与 RFQ 提示、`check_protocol_sync.py` 扩展同扫 `UiBridge.cpp`；
- **P5**：柜台开门后的步骤 B 实测与灰度启用。

---

## 5. 深入复核勘误、新发现缺陷与部署记录（2026-12-21 复审）

> 本节保留 §1–§4 的提交时点事实，同时记录后续两路独立代码审查与逐条源码复核的结论。**§1–§4 中与本节冲突的表述，以本节及设计方案 v6.2 为准。**

### 5.1 评审准绳：生产业务目标优先于 SimNow 适配

- 当前测试环境为 **SimNow 仿真**，经常出现终态回报丢失、回报延迟、账户资金不足（`20018`）与批量行情时间戳滞后；这些在实盘生产中属于不可接受或需单独诊断的柜台/账户问题。
- **SimNow 丢终态/延迟时系统保守冻结、不自动查询、不自动解冻、不合成终态，恰恰证明风控设计合理，必须保留**；`20029/81004` 重复撤单被拒幂等归类、开盘 L1 数据门禁与 CTG purge、同向成交熔断同理。
- **严禁为了让 SimNow “少报警、不冻结、多成交”而修改业务逻辑**；测试验收以状态机守恒、幂等与保守冻结正确为准，而非以“仿真零告警”为准。

### 5.2 原记录表述勘误

| 原记录位置 | 原表述 | 复核勘误 |
|---|---|---|
| §1.2（`:24`） | “即使控制流误入发单/报价/撤单函数，`ProbeCheckOnlyGuard` 也会直接拦截” | Guard 仅在 CTP `sendOrder/sendQuote/sendQuoteAction` 三处手动埋点；直接调用 `m_api->Req*` 可绕过；`EsunnyQuoteProbe` 定义了 `guard` 但从未调用 `Check()`；且 CTP 仍无条件发送会话写请求 `ReqSettlementInfoConfirm` |
| §2.2（`:62-66`） | “报价撤单被拒归一化（CTP / Esunny 一致）” | 仅完成**适配器入口归一**。真实 `TraderEsunny::OnRspOrderDelete` 报价分支仍调用 `onTraderError(err)` 未传 `action`（`TraderEsunny.cpp:1816`），会被 `TraderAdapter.cpp:2795` 丢弃，留待 P2 补全 |
| §3（`:85`） | 全量干净编译清单 | 漏列设计门禁要求的 `WtRunner` / `WtUftRunner` / `WtBtCore`（后续发布构建 `20261221_152816_ef7e16cb` 已补编 `WtRunner/WtUftRunner`） |
| §3（`:86`） | “双柜台一致性单测 20/20” | 20 条用例仅驱动 `MockQuoteTraderApi` + `RecordingQuoteSink`，**未链接真实 `TraderCTP`/`TraderEsunny`/`EsunnyQuoteState`，也未驱动 OQM**；`emitLiveLeg` 两种参数化走相同代码，且全文件未调用 `cancelQuote()`，掩盖了 §5.3 第 1 项回归 |
| §3（`:90`） | “`nm` 核验 `EsunnyQuoteProbe` 零变更类 API 引用” | **证据无效**：Esunny SDK 经 `dlopen/dlsym` 加载，全部调用为虚函数间接调用，即使源码调用 `ReqOrderInsert`，`nm` 也不会出现 Dstar 符号；应改为 Mock SPI vtable 拦截测试 |
| §3（`:91`） | “ABI 头文件闭包 123/123” | `check_abi_headers.py` 仅扫描 `WtOptionCore` `OPTION_CORE_HEADERS` 且只匹配 `.h`，不覆盖 `Includes/*`、`.hpp`（`WTSRfqDef.hpp`/`WTSContractInfo.hpp`）与 `WtCore`；不能替代 `ITraderApi`/`ITraderSpi`/`TraderAdapter` 的 `nm -DC` vtable 抽查 |
| 头部生产状态 | “未改动生产配置与远程进程” | 为 P0/P1 提交时点事实；后续部署见 §5.4 |

### 5.3 复核新发现的代码与设计缺陷（待优化方案逐项闭环）

1. **【高｜P1 回归】`AlreadyPending` 被当作同步失败，误清闩锁且 `CancelStuck` 永不触发**
   - 链路：`TraderEsunny::quoteAction` 硬编码 `beginCancel(..., false)`（`TraderEsunny.cpp:1441`）→ 插件在途时返回 `AlreadyPending` 并返回 `-1`（`:1442-1447`）→ `TraderAdapter::doQuoteCancel` 执行 `record.cancelInFlight = false`（`TraderAdapter.cpp:1407`）→ OQM `sent=false` 不递增 `cancelAttempts`（`OptionQuoteManager.cpp:1412-1421, 1534-1546`）。
   - 后果：适配器闩锁被清、插件仍在途（双源分叉）；OQM 无限重试空转、刷日志，**永远进不了 `m_cancelStuck` 保守冻结**；`cancelAll` 漏报该活 pair（`TraderAdapter.cpp:1654-1655`）。
   - 定性：**不恢复 `"FORCE"`、不强制重发、不超时丢弃**；应区分 `AlreadyPending` 返回码、保持双层闩锁，并在等待预算耗尽后进入 `m_cancelStuck` 保守冻结。
2. **【中高｜内存安全】`quoteRfq` / `channelId` 无界 `wt_strcpy` 栈溢出隐患**
   - `TraderAdapter.cpp:1545` 向栈上 `record.rfqId[64]` 无界拷贝；`:2848` 向 `copy.channelId[32]` 无界拷贝 `_id`。`wt_strcpy` 默认 `strlen+memcpy`（`WTSMarcos.h:94-99`），超长即溢出。
3. **【中高｜RFQ 接收】去重键跨日/跨合约误杀 + `_rfq_inbox` 只写不读**
   - `TraderAdapter.cpp:2852` 键仅为 `channelId|rfqId`，无 `stdCode`/交易日，`_rfq_seen` 跨日不清除，命中无日志丢弃；`_rfq_inbox`（约 750KB/通道）无消费者；合约归属未校验（需明确未知合约透传审计还是拒绝）。
4. **【中｜并发与状态边界】同步重入双回滚、`doQuoteCancel` ABA、`onPushOrder` 终态双标**
   - `submitQuotePair`（`:1549-1579`）遇同步回调 `<0` 可双回滚；`doQuoteCancel`（`:1404-1410`）锁外回写无 `cancelAttempt` 校验；
   - `onPushOrder`（`:2585-2613`）仅 `WOS_Canceled` 传 `terminal=true`；`'4'/'a'` 非终态若 `VolLeft=0` 会被 `applyQuoteLegRemaining` 永久误杀且无法恢复；`AllTraded(VolLeft>0)` 漏判；`isError` 非 Canceled 不回滚。
5. **【中｜P2 前置冲突】Esunny 共享 `Offer.OrderId` 与 `_orderids` 去重冲突**
   - `TraderAdapter.cpp:2407-2434` 假定 1 个 `OrderID` 对应 1 笔订单；合成双腿共享 `Offer.OrderId` 会把卖腿当重复推送，漏计统计及未来平仓冻结。
6. **【P0 探针实测前阻断项】**
   - CTP 沿用硬编码凭据且未补 `QP_PASS/QP_AUTHCODE/QP_APPID`，位置参数传密泄露到 `ps`/history；默认 `ActiveProbe` 且未知参数不失败关闭；git 跟踪的旧 `QuoteProbe*` 二进制不含 `--check-only`；
   - 两个探针存在回调线程与报告线程数据竞争；`EsunnyQuoteProbe` detached 线程捕获栈上 `this`，主线程超时退出并 `free_library` 后存在 UAF；CTP 90s 硬上限截断 `--listen-sec` 且报告虚标；
   - Esunny `TradeRight` 把 `'0'/'1'/'2'` 打印为 `48/49/50`，未知交易所误标 `GFEX`，`volumeMultiple` 恒 0；日志输出 `UdpAuthCode`/`authcode_tail`；
   - 设计 P0/P3/P5 时序矛盾：CTP TD vs MD 通道无法靠 10s TD 只读监听 + 投资者维度 `ReqQryForQuote` 裁决，应改为券商确认 + 交易时段对比抓包。
7. **【设计 v6.1 缺陷】**
   - `EsunnyQuoteState::QuoteEvent` 单 `kind` 无法同时表达“推终态 + 报 `CancelRejected(ALREADY_TERMINAL)`”；
   - `sink->on_order` 丢弃 `hasError/stateMsg`，OQM 无法区分异常 `FAIL('8')` 与正常撤单；
   - AEP `isControl` 绕过 `kMaxTraderQueue` 进入无界 `std::vector`，RFQ 直接纳入会与有界防风暴冲突；
   - `OnRspOffer` 快照与 `OnRtnOffer` 实时混同分类、去重键漏 `ErrCode`、`WtCore::onPushTrade` 成交去重未排期。

### 5.4 生产部署记录（`20261221_152816_ef7e16cb`）

- **部署时间**：2026-12-21 15:28–15:30（日盘收盘后、夜盘前）；
- **发布内容**：`master ef7e16cb` + 当前已在远程运行的 `WtFutuCore` 工作区补丁（SHA-256 `1978a5de0d39456a54535882af8cfe3b192df9e54e6dd87730bb8c7526b0dd25`，避免覆盖回退），共原子替换 **12 个文件**：
  - 期权：`WtRunner`、`hft/libWtOptionCore.so`、`libWtDataStorage.so`、`parsers/libParserCTP.so`、`traders/libTraderCTP.so`；
  - 期货：`WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`parsers/libParserEsunny.so`、`traders/libTraderEsunny.so`；
  - 校验工具：`monitor/cfg_validator/run_config_validator` 与同批 `libWtOptionCore.so`。
- **核验结果**：新 `run_config_validator` 校验活动策略 `option_mm_cu` 为 `errors=0, warnings=0`；期权 PID `1281285`、期货 PID `1281362` 均单实例运行、期货登录成功、UI Bridge `127.0.0.1:8710` 正常监听；启动窗口无 FATAL/SIGSEGV/新拒单；全部配置 SHA-256 前后不变，仍为 `buy_sell`、`maxLossPerDay=500000`。
- **备份与回滚**：`/home/ubuntu/projects/wondertrader/dist/backup/20261221_152816_ef7e16cb/`（含旧二进制、清单与 `rollback.sh`）。
- **现役影响边界**：期权 `buy_sell` 且 `enable_quote_api: false`、期货三个策略均 `useBilateralQuote: false`，不经过原生报价路径，故 §5.3 第 1 项 quote 回归不影响当前线上普通单；远程非活动旧 `Trader*.so` 尚未隔离，列入工程治理待办。

### 5.5 后续执行入口

后续按 **`quote-rfq-optimization-plan-2026-12-21.md`** 执行：**先完成 P1.1（阻断 P2）与发布治理，再推进 P2 → P3 → P4 → P5**；P0 探针修正须在真实步骤 A 前完成。
