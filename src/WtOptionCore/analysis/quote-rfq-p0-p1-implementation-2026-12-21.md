# 原生报价与询价回应（P0 / P1）实施与验证记录

- **日期**：2026-12-21
- **依据方案**：`native-quote-and-rfq-fullchain-design-2026-12-21.md`（v6 终稿）
- **实施范围**：**P0（Probe 只读预检工具）** 与 **P1（`TraderAdapter` 柜台解耦 + 双柜台 Mock 一致性测试）**
- **生产状态**：**未改动生产配置与远程进程**；生产继续保持 `buy_sell`，`enable_rfq_response` 默认 `false`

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

# CTP 只读预检（通过环境变量覆盖前置/账号，零报单零报价）
QP_FRONT=tcp://<front> QP_BROKER=<broker> QP_USER=<acct> \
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
