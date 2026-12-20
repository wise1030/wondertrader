# 柜台无关的「撤单被拒」契约 + 各网关归一清单（实施方案）

- 日期：2026-12-20
- 状态：**方案，未实施**（本文件不含任何代码改动）；§10 为 2026-12-20 生产只读巡检后的复核修订；§11 为「最小穿透原则」补充（原始细节止于网关日志）
- 起因：P0-2 的框架侧缺口——撤单被拒（cancel reject）今天到不了策略层，WtOptionCore 只能靠自身超时看门狗盲等
- 关联：`src/WtOptionCore/analysis/commit-business-logic-review-2026-12-19.md`（P0-2，:47-65、:173、:239）

---

## 0. 范围与三条硬约束

**约束 1｜柜台无关。** `WtCore/TraderAdapter` 与 `WtUftCore/TraderAdapter` 是通用交易适配器，**不得出现任何柜台名、柜台错误码、柜台回调名**。柜台差异全部收敛在各自网关（`TraderCTP` / `TraderEsunny` / `TraderFemas` / …）内，适配器只消费 WT 自己的通用词汇：`usertag`、自身订单缓存、WT 自有枚举。

**约束 2｜quote 路径未测试，不作推断依据。** 原生报价（quote）相关实现——`TraderCTP::notifyQuoteCancelError`、`notifyQuoteReject`、适配器 `_quotePairs/_quoteLegs/cancelInFlight`、`onRspEntrust` 的 `WEC_ORDERCANCEL` 分支——**均未经测试验证**，本方案：

- 不引用其行为作为任何设计依据；
- 不修改 quote 路径；
- 在证据表中一律标注「未验证」；
- quote 接入列为范围外，需先做独立验证（单测 + 柜台证据）再单独立项。

**约束 3｜两条框架链必须同时覆盖。**

| 策略模块 | 框架 | 适配器 | sink 接口 | 上下文 | 策略接口 |
|---|---|---|---|---|---|
| WtOptionCore | HFT | `WtCore/TraderAdapter` | `WtCore/ITrdNotifySink.h` | `WtCore/HftStraContext` | `Includes/HftStrategyDefs.h` |
| WtFutuCore | UFT | `WtUftCore/TraderAdapter` | `WtUftCore/ITrdNotifySink.h` | `WtUftCore/UftStraContext` | `Includes/UftStrategyDefs.h` |

WtFutuCore 当前有他人未提交改动在途，**本方案不触碰 WtFutuCore 代码**；但 UFT 适配器的行为变化会传导到它，需知会。

---

## 1. 术语与设计原则

**cancel reject（撤单被拒）**：柜台对一次撤单请求返回的失败。契约要表达的不是柜台码，而是**处置类别**：

| 类别 | 含义 | 下游该做什么 |
|---|---|---|
| `ALREADY_TERMINAL` | 柜台表示该单已终态/已不存在 | 停止重试（重发必得同样错误），等终态回报对账 |
| `REJECTED_LIVE` | 撤单被拒，但该单可能仍在场（流控、状态不允许等） | 释放 in-flight 闩锁，允许开新一次尝试 |
| `UNKNOWN` | 无法判定（拿不到单号 / 适配器缓存未命中） | 只告警，**不改任何状态**，交既有超时/重试链 |

设计原则：

1. **并集 + 幂等**：柜台可能从多个回调重复送达同一事件，契约必须容忍重复；缺任何一个通道都不能让状态机卡死。
2. **主判据是适配器自己的订单缓存**（柜台无关），柜台 hint 只作辅助。
3. **绝不合成终态**（UFT 2026-09-15 教训，见 §3.5）。
4. **additive**：新增的枚举与 sink/策略回调全部带默认空实现，未接入的网关与策略行为不变；**网关 → 适配器不新增 SPI 回调**（D10，统一走 `onTraderError`）。

---

## 2. 现状事实（仅列源码可核实项）

### 2.1 框架层

| 事实 | 位置 |
|---|---|
| `ITraderSpi::onTraderError(WTSError* err, void* pData = NULL)`，`pData` 无类型 | `src/Includes/ITraderApi.h:180` |
| `WTSError` 只有 `WTSErroCode` + `std::string` 消息，**无数值柜台码字段** | `src/Includes/WTSError.hpp:16-38` |
| `WTSErroCode`：`WEC_NONE/WEC_ORDERINSERT/WEC_ORDERCANCEL/WEC_EXECINSERT/WEC_EXECCANCEL/WEC_UNKNOWN=9999` | `src/Includes/WTSTypes.h:279-287` |
| `WTSEntrustAction` 字段：exchg / code / entrustID / orderID / userTag / actionFlag / businessType / contractInfo | `src/Includes/WTSTradeDef.hpp:142-231` |
| `WTSOrderInfo::isAlive()`：`m_bIsError` 为真 **或** 状态为 `WOS_AllTraded`/`WOS_Canceled` 时返回 false | `src/Includes/WTSTradeDef.hpp:353-366` |
| HFT 适配器 `onTraderError` **完全丢弃 `pData`**，只打日志 + 通知 UI（**阶段 1 已改**：已并入统一处置 `handleCancelReject`，见 §8.2） | `src/WtCore/TraderAdapter.cpp:2748-2755` |
| UFT 适配器已有同类实现（F-core Z1，2026-09-15），三情形 + 拒绝合成终态 | `src/WtUftCore/TraderAdapter.cpp:2290-2363` |
| usertag 由适配器生成：`_order_pattern = "otp.{id}"`，usertag = `pattern + "." + localid` | `src/WtCore/TraderAdapter.cpp:106,219,508-510,1480-1482` |
| 适配器订单缓存 `_mtx_orders` / `_orders` | `src/WtCore/TraderAdapter.h:296-297`；`src/WtUftCore/TraderAdapter.h:324-325` |
| 普通撤单 `doCancel` 构造的 action **只带 code/exchg/entrustID/orderID，不带 usertag** | `src/WtCore/TraderAdapter.cpp:1276-1301` |
| HFT sink 接口现有回调：on_trade / on_order / on_position / on_channel_ready / on_channel_lost / on_entrust / on_account | `src/WtCore/ITrdNotifySink.h:16-53` |
| UFT sink 接口同构但用 `isLong/offset` 惯例 | `src/WtUftCore/ITrdNotifySink.h:22-47` |
| HFT 上下文转发写法（on_order / on_entrust） | `src/WtCore/HftStraContext.cpp:104-111,143-149` |
| UFT 上下文声明 | `src/WtUftCore/UftStraContext.h:58-73` |
| HFT 策略回调 `on_entrust(localid, bSuccess, message, userTag)` | `src/Includes/HftStrategyDefs.h:123` |
| UFT 策略回调 `on_entrust(localid, bSuccess, message)`（无 userTag） | `src/Includes/UftStrategyDefs.h:160` |
| 框架内**不存在**任何 `on_cancel_reject` 类回调 | 全仓 grep 无命中（仅注释提及 CancelRejected） |

### 2.2 网关层（普通报单撤单，**非 quote**）

| 网关 | 现状 | 位置 |
|---|---|---|
| TraderCTP | `OnRspOrderAction` 已覆写，**唯一带 action 的一处**；但错误对象用 `WTSError::create(WEC_ORDERCANCEL, pRspInfo->ErrorMsg)`，**未带数字 ErrorID**（对比 `makeError` 会拼 `"{msg}({id})"`） | `src/TraderCTP/TraderCTP.cpp:957-975`、`1798-1802` |
| TraderCTP | `OnErrRtnOrderAction` **未覆写**（SPI 覆写清单到 `OnRtnInstrumentStatus` 为止），基类空实现 | `src/TraderCTP/TraderCTP.h:103-152`；`src/API/CTP6.3.15/ThostFtdcTraderApi.h:269` |
| TraderCTP | `makeOrderInfo` 把 `OrderSubmitStatus >= THOST_FTDC_OSS_InsertRejected` 一律 `setError(true)`，**下单被拒与撤单被拒共用一个标志**；`OnRtnOrder` 不做分类 | `src/TraderCTP/TraderCTP.cpp:1708-1715`、`1329-1341` |
| TraderCTP | 单号映射：`makeAction` 用 `generateEntrustID(FrontID,SessionID,OrderRef)` + `m_eidCache` 回填 usertag；`m_oidCache` 记录 orderID→usertag | `src/TraderCTP/TraderCTP.cpp:1784-1796`、`1735` |
| TraderCTP（SDK） | `THOST_FTDC_OSS_CancelRejected = '5'`；`OrderSubmitStatus` 存在于多个回报结构 | `src/API/CTP6.3.15/ThostFtdcUserApiDataType.h:574`；`ThostFtdcUserApiStruct.h:1440,1561,…` |
| TraderEsunny | 撤单失败走 `OnRspOrderDelete`，ErrCode/OrderId **只以文本塞进 message**，`onTraderError(err)` **不带 action** | `src/TraderEsunny/TraderEsunny.cpp:1599-1625` |
| TraderEsunny | 注释声明：撤单失败也会走 `OnRtnOrder`（委托通知，状态不变，带错误码） | `src/TraderEsunny/TraderEsunny.cpp:1638` |
| TraderEsunny | 撤单请求用 `Reference`/`OrderId`，`extractEntrustID` 解析 entrustID；错误构造 `makeError`/`makeErrorInfo` | `src/TraderEsunny/TraderEsunny.cpp:1076-1130`、`546-556` |
| TraderFemas | `OnRspOrderAction` 造 `WEC_ORDERCANCEL` 但 **不带 action**；`OnErrRtnOrderAction` **声明了覆写但函数体为空**；`OnErrRtnOrderInsert` 同样为空 | `src/TraderFemas/TraderFemas.cpp:618-630`、`1125-1128`、`1120-1123` |
| TraderCTPOpt | `OnRspOrderAction` **显式传 `NULL`** | `src/TraderCTPOpt/TraderCTPOpt.cpp:1172-1183` |
| TraderCTPMini | **判定反了**：`IsErrorRspInfo` 为真时什么都不做，为假时反而造 `WEC_ORDERCANCEL` 上报 | `src/TraderCTPMini/TraderCTPMini.cpp:669-681` |
| TraderHuaX | 声明并实现了 `OnErrRtnOrderAction`；**本轮未读实现** | `src/TraderHuaX/TraderHuaX.h:91`、`TraderHuaX.cpp:384` |
| 其它（TraderYD / XTP / OES / HTS / DD / Dumper / Mocker） | 本轮**未逐个核查** | — |

> ⚠️ 本表是方案制定时的现状快照；**阶段 1–4 实施后 `TraderCTP` / `TraderEsunny` 两行已变更**（见 §8.2），`TraderFemas` / `TraderCTPOpt` / `TraderCTPMini` / `TraderHuaX` 四行已于 2026-12-20 只读核查、结论见 §4。

### 2.3 WtOptionCore 侧（已就绪的接收端）

| 事实 | 位置 |
|---|---|
| cancel-reject seam `onCancelRejected(localid, alreadyTerminal)`，注释已写明「今天没有任何 cancel reject 能到达本模块」 | `src/WtOptionCore/OptionQuoteManager.h:236-250`、`.cpp:1292-1357` |
| `ALREADY_TERMINAL` → 停重试 + presumed-dead + 等终态；`REJECTED_LIVE` → 释放闩锁 | `.cpp:1302-1321`（腿）、`1331-1345`（pair） |
| 对已终态的腿直接跳过（**天然容忍重复信号**） | `.cpp:1301` |
| 发撤单链路：`sendCancelById` → `m_cancelOrder` → `OptionTradingGrid` → `OrderGateway::cancelOrder` | `OptionQuoteManager.cpp:1366-1377`；`OptionTradingGrid.cpp:183,530,647,706` |
| 现有拒单入口 `on_entrust(false)`（**下单被拒**语义，不可复用） | `HftOptionStrategy.cpp:4740-4768`；`OptionQuoteManager.cpp:871-919` |
| AEP 入队接口 `enqueue_entrust(localid, success, permanent)` | `OptionAsyncEventProcessor.h:141`、`.cpp:371` |
| 看门狗超时 `cancel_ack_timeout_ms`（本轮已默认 5000ms + 退避） | `OptionQuoteManager.cpp:1501-1502`；`ComponentSchemas.h:155-157` |

### 2.4 quote 相关（**未验证，仅登记，不作依据**）

| 项 | 位置 | 状态 |
|---|---|---|
| `notifyQuoteCancelError` / `notifyQuoteReject` / `OnRspQuoteAction` / `OnErrRtnQuoteAction` / `OnRtnQuote` 状态分类 | `src/TraderCTP/TraderCTP.cpp:1020-1062,1610-1632` | 未测试，不引用 |
| 适配器 `_quotePairs/_quoteLegs/cancelInFlight`、`onRspEntrust` 的 `WEC_ORDERCANCEL` 分支 | `src/WtCore/TraderAdapter.h:299-304`；`.cpp:1885-1894` | 未测试，不引用 |

---

## 3. 契约定义（柜台无关）

### 3.1 处置类别枚举（框架自有词汇）

**最小穿透原则（详见 §11）**：柜台原始细节（错误码、错误文本、柜台单号）**止于网关日志**；穿透到适配器与策略的只有「撤单被拒这一事实 + 处置类别枚举」。处置由适配器用自身订单缓存决定，网关类别只作诊断。

新增于 `src/Includes/WTSTypes.h`（与 `WTSErroCode` 同文件，additive）：

```cpp
/*
 *  撤单被拒的处置类别（框架自有，与柜台无关）
 *  由适配器根据自身订单缓存判定，网关不得直接使用柜台码替代
 */
typedef enum tagCancelRejectType
{
    WCRT_ALREADY_TERMINAL = 0,   // 柜台表示该单已终态/不存在 -> 停止重试，等终态回报
    WCRT_REJECTED_LIVE    = 1,   // 撤单被拒但该单可能仍在场 -> 释放闩锁，允许新一次尝试
    WCRT_UNKNOWN          = 2    // 无法判定（无单号 / 缓存未命中）-> 只告警，不改状态
} WTSCancelRejectType;
```

### 3.2 网关 → 适配器：统一走 `onTraderError(WEC_ORDERCANCEL, action)`

> **2026-12-20 决策（D10）**：撤单被拒**不新增** `ITraderSpi` 回调，统一沿用既有的
> `onTraderError(WTSError* err, void* pData)`。理由：
> ① 既有统一错误接口已能完整表达契约所需的两件事——「撤单被拒这一事实」（`WEC_ORDERCANCEL`）
>    与「定位到单」（`pData` 里的 `WTSEntrustAction`）；
> ② 处置只依据适配器自身订单缓存，网关类别**不参与处置**（§3.5），因此不需要网关再传一个类别；
> ③ 换通道会让 UFT Z1 失去输入（`WtUftCore/TraderAdapter.cpp:2318` 要求 `WEC_ORDERCANCEL` + `pData`，
>    而 `dist/WtRunnerUft/tdtraders.yaml:4` 用的正是 `TraderCTP`），阶段 5 之前等于撤掉
>    2026-09-15 闩锁事故的防护；
> ④ 符合「柜台解析所有独立的错误、适配器统一、不解析具体错误」的原则：柜台知识止于网关日志，
>    适配器只按框架词汇（`WEC_ORDERCANCEL` + action 非空 + usertag 前缀）统一处置。

`src/Includes/ITraderApi.h` 中 `onTraderError` 的契约注释（**签名不变**）：

- 撤单被拒时 `err->getErrorCode()` 必须是 `WEC_ORDERCANCEL`；
- `pData` 必须非空且是 `WTSEntrustAction*`，其 `getUserTag()` 必须是 WT 自己的 usertag
  （`"otp.{channelId}.{localid}"`）；网关负责从自己的 ref / orderID 映射回 usertag，
  **映射不出来只写网关日志、不要上报**；
- 柜台原始错误码 / 文本 / 柜台单号由网关自己写日志（§11.3 硬约束 1）；适配器**不解析**错误文本；
- 幂等：同一次撤单请求可能从多个柜台回调重复到达，允许重复上报，下游必须容忍。

要点：

- 适配器发出的撤单 action **不带 usertag**（`doCancel`，`WtCore/TraderAdapter.cpp:1294-1296`），所以「单号 → usertag」的映射**必须由网关自己维护**（CTP 已有 `m_eidCache`/`m_oidCache`；Esunny 有自己的 `Reference` 体系）。这是每个网关的必做项。
- 网关负责「定位到单 + 自打日志」；`WTSError` 消息沿用现状（柜台文本只进适配器日志与 UI 通知，**不进策略**）。
- 网关侧**不做去重**（D4：暂不去重、仅容忍重复）：同一事件从多个柜台回调重复到达时允许重复上报，适配器分类是纯读、可重复计算。

### 3.3 网关侧：码表与自打日志（原始细节止于网关）

- **码表属于网关**，柜台知识不下沉到适配器；按 D10，**码表只作网关日志的诊断提示，不上送**：
  - Esunny：`{20024, 20029}` → 日志提示 `terminal?`；`20035`（系统号异常）→ `unknown`；其余未识别 → `live`（保守，见 §11.3 硬约束 2）。
  - CTP：无真实柜台码表（SimNow 错误文本不带数字码），网关只记原始 `ErrorID` / 文本。
- **网关必须自己写日志**：原始码 + 原始文本 + 柜台单号 + usertag。现状 CTP 的 `OnRspOrderAction`（`TraderCTP.cpp:957-975`）**一行日志都不写**，那句 `CTP:报单已全成交或已撤销，不能再撤` 目前是靠适配器 `onTraderError` 打印（`WtCore/TraderAdapter.cpp:2751`）才可见——收窄 payload 后会彻底消失。Esunny 侧已自带完整应答日志（`TraderEsunny.cpp:1601`）。
- **不再新增 `WEC_ORDERCANCEL_TERMINAL`**（原 D1 取消）：不需要往 `WTSErroCode` 里塞柜台语义，也不需要把结构化错误码传给适配器。

### 3.4 适配器 → 策略层：两条链各一份

**HFT 链**（`src/WtCore/ITrdNotifySink.h`，additive，默认空实现）：

```cpp
virtual void on_cancel_reject(uint32_t localid, const char* stdCode,
                              WTSCancelRejectType type) {}
```

转发：`src/WtCore/HftStraContext.{h,cpp}`（照 `on_entrust`，`.cpp:143-149`）。

策略接口 `src/Includes/HftStrategyDefs.h`（照现有 `on_entrust` 带 userTag 的惯例）：

```cpp
virtual void on_cancel_reject(uint32_t localid, WTSCancelRejectType type,
                              const char* userTag) {}
```

**UFT 链**（`src/WtUftCore/ITrdNotifySink.h` + `src/WtUftCore/UftStraContext.{h,cpp}` + `src/Includes/UftStrategyDefs.h`）：

```cpp
// ITrdNotifySink（UFT 版，签名与 HFT 版保持一致，便于同一套判定逻辑复用）
virtual void on_cancel_reject(uint32_t localid, const char* stdCode,
                              WTSCancelRejectType type) {}

// UftStrategyDefs（该链的 on_entrust 无 userTag，此处同样不带）
virtual void on_cancel_reject(uint32_t localid, WTSCancelRejectType type) {}
```

回测侧（`WtBtCore/HftMocker`、`WtBtCore/UftMocker`）保持默认空实现即可。

### 3.5 适配器判定规则（柜台无关）

两个适配器用**同一套规则**（各自 `.cpp` 内的 `handleCancelReject`，由 `onTraderError` 统一入口调用；UFT 侧与 Z1 并存，D6 改为不收敛）：

```
输入：onTraderError 的 err（WEC_ORDERCANCEL）+ pData（action）、自身 _orders 缓存、已见终态 localid 记忆
1. err == NULL / 错误码不是 WEC_ORDERCANCEL / pData == NULL
      -> 只记日志（不是撤单被拒，或网关没带单号）
2. usertag 不以本通道 _order_pattern 开头，或 localid 解析不出
      -> 只记日志，不回调 sink（不是本通道的单）
3. 缓存命中（短锁 grab 引用计数，锁外处理）
      a. 状态 ∈ { WOS_AllTraded, WOS_Canceled } -> WCRT_ALREADY_TERMINAL
      b. 其它状态 -> WCRT_REJECTED_LIVE（保守：本地未见终态，一律按「可能仍在场」）
4. 缓存未命中但命中「已见终态 localid」有界记忆 -> WCRT_ALREADY_TERMINAL
5. 缓存未命中且终态记忆也未命中
      -> WCRT_UNKNOWN，只告警，**不合成终态**、不改任何状态
```

五个必须避开的陷阱：

1. **不能用 `WTSOrderInfo::isAlive()` 判终态。** `isAlive()` 在 `m_bIsError` 为真时即返回 false（`WTSTradeDef.hpp:353-366`），而 CTP 把 `OrderSubmitStatus >= InsertRejected`（含 `CancelRejected`）一律标 `setError(true)`（`TraderCTP.cpp:1709-1710`）——「撤单被拒但订单仍在场」会被误判成已终态。**必须用显式状态集合**（UFT Z1 正是如此，`WtUftCore/TraderAdapter.cpp:2336`）。
2. **绝不合成终态。** 缓存未命中时合成 `WOS_Canceled` 会让之后的真实成交被当成「已知」而静默漂移（UFT 2026-09-15 修订，`WtUftCore/TraderAdapter.cpp:2355-2362`）。
3. **锁纪律。** 短锁取引用计数、锁外回调；严禁在 `_mtx_orders` 临界区内调用会再次自取该锁的函数（不可重入 SpinLock，`src/WtFutuCore/AGENTS.md` 记录过 2026-09-16 死锁）。回调发生在网关回报线程，不得阻塞。
4. **网关必须自己写日志。** 收窄 payload 后，原始码/文本不再经过适配器打印；若网关不自打日志，现场将无任何记录（§11.3 硬约束 1）。
5. **未知/未识别一律保守。** 绝不能默认「已终态」——`ALREADY_TERMINAL` 会让 OQM 停重试 + presumed-dead + 阻塞该侧直到终态回报（`OptionQuoteManager.cpp:1302-1315`），误判方向是危险的；反方向只是多发一次撤单（§11.3 硬约束 2）。

### 3.6 幂等 / 去重 / 线程

- 网关侧：同一撤单请求可能经多个柜台回调重复到达，网关**允许**重复上报；按 D4 **本轮不做去重**（曾实现按 entrustID 的「一次请求一次上报」，独立复核发现存在「迟到重复回报占键吞掉新被拒」与键集合无界增长的风险，已移除，见 §8.4）。
- 适配器侧：**不做 `onPushOrder` 重推**，因此不存在重复计数风险；分类对同一 localid 可重复计算（纯读缓存）。
- 策略侧：WtOptionCore 的 seam 已容忍重复（`OptionQuoteManager.cpp:1301`）；但 `REJECTED_LIVE` 重复到达会反复 `cancelSentTime = now`（`.cpp:1320`），可能无限延长等待窗口——**去重/限频放在哪一层是决策点 D4**。

---

## 4. 各网关归一清单（映射点）

| 网关 | 需要接入的柜台回调 | 单号 → usertag 映射点 | 现状问题 | 任务 |
|---|---|---|---|---|
| **TraderCTP** | `OnRspOrderAction`（已有，`TraderCTP.cpp:957-975`）；**阶段 4 已新增覆写** `OnErrRtnOrderAction`（基类签名 `API/CTP6.3.15/ThostFtdcTraderApi.h:269`，参数类型是 `CThostFtdcOrderActionField`，与 `InputOrderActionField` 不同）；`OnRtnOrder` 中的撤单被拒状态（`makeOrderInfo:1708-1715`，SDK `THOST_FTDC_OSS_CancelRejected '5'`） | `generateEntrustID(FrontID,SessionID,OrderRef)` + `m_eidCache`（`makeAction:1784-1796`）；`m_oidCache`（`:1735`） | （**阶段 4 已实施**，见 §8.2）原问题：异步回调未覆写；错误对象未带数字 ErrorID（`:964`）；下单被拒/撤单被拒共用 `isError` 标志 | ① 覆写异步回调，三通道统一走 `onTraderError(WEC_ORDERCANCEL, action)`；② quote 腿隔离（quote 子单不走本契约，保持 quote 专用路径）；③ 拆开 `makeOrderInfo` 的合并标志（**仅普通报单**；quote 子单保持既有语义）；④ 错误码/文本只进网关日志 |
| **TraderEsunny** | `OnRspOrderDelete`（`TraderEsunny.cpp:1599-1625`）；`OnRtnOrder` 中「撤单失败、状态不变」的委托通知（`:1638` 注释） | **已确认可用**：`m_eidCache`（`:404`）取 usertag，`m_oidCache`（`:422`）存 `orderID → usertag`；`OnRspOrderDelete` 用 `OrderId` 反查即可（§10.2 结论 5） | （**阶段 2 已实施**，见 §8.2）原问题：错误码与委托号只在文本里；`onTraderError` 不带 action（导致 UFT Z1 全天 0 触发） | ① 用 `m_oidCache`（兜底 `m_eidCache`）带 usertag，经 `onTraderError(WEC_ORDERCANCEL, action)` 上报；② 码表 {20024,20029}/20035 只作网关日志提示、不上送；③ `OnRtnOrder` 第二通道本数据集未出现，接入前需再验证 |
| **TraderFemas** | `OnRspOrderAction`（`:618-640`）；`OnErrRtnOrderAction`（`:1139-1150`，阶段 0 起**只补日志、不上送**） | **无单号缓存**：下单 `req.UserOrderLocalID = entrust->getUserTag()`（`:346-354`）；撤单请求写 `action->getEntrustID()`（`:406`）→ 撤单被拒应答回显的是 **entrustID 而非 usertag**（`:631` / `:1148`）；`makeOrderInfo` / `makeEntrust` 直接 `setUserTag(UserOrderLocalID)`（`:1017`、`:1052`） | `OnRspOrderAction` 不带 action（`:635`）；异步回调不上送；**缺 entrustID → usertag 缓存** | ① 下单时新增 entrustID → usertag 缓存；② 两个回调构造 action 带 usertag，走 `onTraderError(WEC_ORDERCANCEL, action)` |
| **TraderCTPOpt**（**阶段 5 已实施**，见 §8.3） | `OnRspOrderAction`（`:1172-1195`）+ **新增覆写** `OnErrRtnOrderAction` | ini 持久化映射：`makeOrderInfo` 用 `generateEntrustID(FrontID,SessionID,OrderRef)` + `m_iniHelper.readString(ENTRUST_SECTION, entrustID)`，并按 OrderSysID 写 `ORDER_SECTION`（`:1560-1580`） | （**阶段 5 已改**）原问题：`OnRspOrderAction` 显式传 `NULL`（`:1189`）；无 `makeAction` | **已实施**：`makeAction` ×2 + `OnErrRtnOrderAction` 覆写；usertag 只认 ini 里的 WT usertag，带 usertag 走 `onTraderError(WEC_ORDERCANCEL, action)`。**未拆 `isError`**（本网关无 quote 腿映射，`makeOrderInfo` 为普通报单与 quote 子单共享，为保证 quote 路径不动而保持既有语义）；不做网关去重 |
| **TraderCTPMini**（**阶段 5 已实施**，见 §8.3） | `OnRspOrderAction`（`:669-695`）+ **新增覆写** `OnErrRtnOrderAction` | `m_eidCache` / `m_oidCache`（`WtKVCache`，`:355`、`:613-626`）；`makeEntrust` 用 `generateEntrustID` + `m_eidCache`（`:1215-1217`） | （**阶段 5 已改**）原问题：反转已在阶段 0 修复；仍不带 action（`:688`）；异步回调缺失 | **已实施**：`makeAction` ×2 + `OnErrRtnOrderAction` 覆写 + 拆 `isError`（本网关无 quote 路径，无 quote 腿风险）；带 usertag 走 `onTraderError(WEC_ORDERCANCEL, action)`；不做网关去重 |
| **TraderHuaX** | `OnErrRtnOrderAction`（`TraderHuaX.h:91`、`.cpp:384-392`，**已覆写**）；无 `OnRspOrderAction` 覆写（头文件仅 `OnRtnOrder` / `OnErrRtnOrderAction`） | `_eidCache` / `_oidCache`（`:119-121`、`:175-186`、`:235-237`、`:898`）；应答结构含 `ExchangeID/FrontID/SessionID/OrderRef/OrderSysID`（`src/API/HuaX4.03/traderapi/TORATstpUserApiStruct.h:492-522`）→ 可用 `generateEntrustID` + `_eidCache` | 已覆写但**无网关自打日志、不带 action**（`:389`） | ① 补网关自打日志；② 构造 action 带 usertag，走 `onTraderError(WEC_ORDERCANCEL, action)` |
| **TraderXTP / TraderYD / TraderOES**（已只读核查） | XTP `OnCancelOrderError`（`TraderXTP.cpp:402-419`）；YD `notifyFailedCancelOrder`（`TraderYD.cpp:250-266`）；OES `ordRejectRsp` 且 `origClOrdId != 0` 分支（`TraderOES.cpp:774-780`） | **均已有 `m_eidCache` / `m_oidCache`**（XTP `:222,289,874`；YD `:725,934`；OES `:650,661,720`）；应答带柜台单号（XTP `order_xtp_id` / `order_cancel_xtp_id`；YD `OrderSysID` / `ExchangeRef`；OES `origClOrdId`） | 三者均**不带 action**；XTP / YD 已自打日志，**OES 该分支无网关日志**；**OES 该分支 `WTSError` 未 `release()`（泄漏）** | 与 TraderCTP 同构接入（`makeAction` + 带 usertag 上报）；OES 需先补日志与 `release()` |
| **TraderHTS / TraderDD**（已只读核查） | HTS `SECITPDK_OrderWithdraw` 返回 `nRet <= 0`（`TraderHTS.cpp:940-950`）；DD `Fix_GetCode < 0`（`TraderDD.cpp:920-932`） | — | 这两处是**撤单指令发送失败**（同步返回码），**不是柜台撤单被拒**，语义不同；两者 `WTSError` 均未 `release()`（泄漏） | **不按本契约接入**；仅需补 `release()` |
| `TraderDumper` / `TraderMocker` | — | — | `TraderDumper` 无撤单错误路径；`TraderMocker`（仿真）待评估是否造 cancel-reject 以覆盖回测 | 暂不接入 |

> ✅ **生产实际加载的模块已确认（2026-12-20 巡检，§10）**：期货链 = `TraderEsunny`（真实柜台，`tdtraders.yaml:4-5`）；期权链 = `TraderCTP`（SimNow，`tdtraders.yaml:3-4`）。

---

## 5. WtOptionCore 接线（唯一需要改的策略侧）

1. `HftOptionStrategy` 新增 `on_cancel_reject` 覆写 → `OptionAsyncEventProcessor` 新增 `enqueue_cancel_reject(localid, type)`（照 `enqueue_entrust`，`OptionAsyncEventProcessor.h:141` / `.cpp:371`；**不带 message**，策略不解析任何柜台文本）。
2. worker 线程分发：
   - `WCRT_ALREADY_TERMINAL` → `OptionQuoteManager::onCancelRejected(localid, true)`
   - `WCRT_REJECTED_LIVE` → `onCancelRejected(localid, false)`
   - `WCRT_UNKNOWN` → **只告警**（`pushUiAlert` + 日志），**不调用** `onCancelRejected`，保持既有看门狗语义
3. **不需要改 OQM 状态机**：seam 已覆盖前两种情形（`OptionQuoteManager.cpp:1292-1357`）。
4. 必须走 worker 线程（OQM 状态为 worker 独占），不得在网关回报线程直接改状态。
5. 现有 `test_oqm_cancel_reject_seam` / `test_oqm_cancel_retry_backoff`（`tests/test_enhancements.cpp:1065-1130`）可直接复用做端到端断言。

---

## 6. 明确不做 / 范围外

- **quote（原生报价）路径一律不动**：未测试，不作推断依据；接入需先独立验证再单独立项。
- 不触碰 `src/WtFutuCore/*`（他人未提交改动在途）。
- 不做 `cancelAll` 返回物理请求数、不做 `marketFreshTimeoutMs` 自适应（其它未闭合项）。
- 不引入任何柜台专用枚举/字段到适配器层。

---

## 7. 证据等级与待验证清单

✅ **源码可核实**：§2 全部表格项（均带 `file:line`）。

❓ **待验证**（不影响契约落地，但影响参数与白名单）：

1. CTP 三个通道（`OnRspOrderAction` / `OnErrRtnOrderAction` / `OnRtnOrder` 状态）在**真实柜台**的实际触发分布与错误码——现有统计来自 SimNow，报告本身也把它列为待补（`commit-business-logic-review-2026-12-19.md:239`）。
2. ~~生产实际加载的交易通道模块~~ → **已确认**（期货 `TraderEsunny`、期权 `TraderCTP`，见 §10.1）。
3. ~~`TraderHuaX` / `TraderFemas` / `TraderCTPOpt` / `TraderCTPMini` 的单号映射实现~~ → **已只读核查（2026-12-20）**，结论见 §4 表格（均不带 action；CTPMini / CTPOpt 未覆写异步撤单回调；Femas 缺 entrustID→usertag 缓存）；其余网关（YD / XTP / OES / HTS / DD / Dumper / Mocker）**已只读核查（2026-12-20）**，结论见 §4：XTP / YD / OES 已有 eid/oid 缓存、可与 TraderCTP 同构接入；HTS / DD 属「撤单指令发送失败」、不适用本契约。
4. ~~`TraderCTP::wrapOrderState` 对 `WOS_NotTraded_NotQueuing` 的映射~~ → **已核实**：`src/TraderCTP/TraderCTP.cpp:1530-1538` 只把 `THOST_FTDC_OST_PartTradedNotQueueing` 映射为 `WOS_Canceled`，其余按原值返回；`NoTradeNotQueueing` 保持 `WOS_NotTraded_NotQueuing`、**不算终态** → D2 终态集合 `{WOS_AllTraded, WOS_Canceled}` 成立。
5. quote 路径全部行为（**明确排除在依据之外**）。

> 契约按「并集 + 幂等 + 本地缓存主判据」设计：**上述任一项未验证都不影响落地安全性**——缺通道只会少一个信号，不会误判；缓存未命中只会 `UNKNOWN`，不会合成终态。

---

## 8. 落地阶段与验证

| 阶段 | 内容 | 风险 | 验证 |
|---|---|---|---|
| 0 ✅ **已实施并已提交**（2026-12-20；`master` 上 7 个提交 `2fc970b0..c38d8929`，未推送） | 纯 bug 修复：`TraderCTPMini` 判定反转、`TraderFemas` 空覆写处理、统一错误日志（**不引入新回调**） | 低 | ✅ 已完成：构建通过 + `ctest` 30/30；详见 §8.1 |
| 1 ✅ **已实施（未提交）** | 框架契约：`WTSCancelRejectType`、两条链 `ITrdNotifySink` / Context / StrategyDefs 的 `on_cancel_reject`、两个适配器在 `onTraderError` 内的统一处置（`handleCancelReject`）+ 已见终态 localid 有界记忆（8192）——**不新增 `ITraderSpi` 回调**（D10） | 中（改公共头） | ✅ 原生 FS 干净树全量重建 BUILD_EXIT=0 + `ctest` 30/30 + 产物串核验；**适配器契约单测 WtCore 18/18 + UFT 20/20（§8.5）**；详见 §8.2 |
| 2 ✅ **已实施（未提交）** | **`TraderEsunny` 接入（期货链 / 真实柜台，仅普通报单）**：`OnRspOrderDelete` 用 `m_oidCache`（兜底 `m_eidCache`）带 usertag，改走 `onTraderError(WEC_ORDERCANCEL, action)`；usertag 解析不出只写日志不上报；quote 腿行为不变 | 中（真实柜台） | ✅ 验证树加 `ADD_SUBDIRECTORY(TraderEsunny)` 编译链接通过 + `strings` 核验；**无行为级自动化测试**，需实盘日志确认 |
| 3 ✅ **已实施（未提交）** | WtOptionCore 接线：AEP 新增 `CancelReject` 控制事件 + `enqueue_cancel_reject`；`HftOptionStrategy::on_cancel_reject` → worker 回调 → OQM seam | 中 | ✅ `ctest` 30/30；`test_async_event_processor` 新用例 `test_cancel_reject_delivered_as_control_event` PASS |
| 4 ✅ **已实施（未提交）** | `TraderCTP` 接入（期权链 / SimNow，**仅普通报单**）：补 `OnErrRtnOrderAction` 覆写 + 三通道统一走 `onTraderError(WEC_ORDERCANCEL, action)` + quote 腿隔离 + 拆 `isError`（仅普通报单） | 中 | ✅ 全量重建 BUILD_EXIT=0 + `ctest` 30/30 + `strings` 核验；**无行为级自动化测试**，需 SimNow 冒烟 |
| 5 ✅ **部分实施（未提交）** | 按需接入：**已做 `TraderCTPMini` + `TraderCTPOpt`**（见 §8.3）；`TraderFemas` / `TraderHuaX` **未实施**（核查结论见 §4）；UFT Z1 **保持不动**（D6 不收敛） | 中 | ✅ 全量重建 BUILD_EXIT=0 + `ctest` 30/30 + `strings` 核验；**无行为级自动化测试** |

> 顺序依据（R1，§10.4）：期货链 Z1 已随 `libWtUftCore.so` 部署却**全天 0 触发**（网关不带 payload），收益最直接且有真实柜台证据，故列为阶段 2；期权链网关（CTP/SimNow）顺延到阶段 4。WtOptionCore 策略侧接线保持在前（阶段 3），因为它可以用 mock 独立验证，不依赖任何网关。

回滚：每阶段独立提交；契约 additive（枚举 + sink/策略回调默认空实现），回滚 = 网关不再为撤单被拒上报 action，其余代码无需改动。

### 8.1 阶段 0 实施记录（2026-12-20）

**状态**：已实施并**已提交**（2026-12-20；`master` 上 7 个提交 `2fc970b0..c38d8929`，**未推送**；基线 HEAD `1cf6dad1`，6 个网关文件，+82/−12）。范围＝默认构建内的网关；未引入新回调、未改上送行为（唯一例外是 `TraderCTPMini` 判定反转修正）。`TraderEsunny` 属阶段 2，本阶段未动。

| 文件 | 改动 | 位置 |
|---|---|---|
| `src/TraderCTPMini/TraderCTPMini.cpp` | **判定反转修正**（原：真错误丢弃、成功应答反而上报 `WEC_ORDERCANCEL`）+ 消除成功分支对 `pRspInfo` 的空指针解引用 + 补 `error->release()`（原泄漏）+ 自打日志 | `:671-686` |
| `src/TraderCTP/TraderCTP.cpp` | 撤单被拒自打日志（原回调零日志，只靠适配器 `WtCore/TraderAdapter.cpp:2751` 打印）+ `makeAction` 空指针保护 | `:965-978` |
| `src/TraderCTPOpt/TraderCTPOpt.cpp` | 撤单被拒自打日志（原实现已有 `release()`，无泄漏） | `:1176-1186` |
| `src/TraderFemas/TraderFemas.cpp` | 同步 `OnRspOrderAction` 补日志 + `error->release()`（原泄漏）；`OnErrRtnOrderInsert` / `OnErrRtnOrderAction` 空覆写**只补日志**、不改上送 | `:626-640`、`:1132-1148` |
| `src/TraderXTP/TraderXTP.cpp` | `OnCancelOrderError` 自打日志（`error_id`/`order_xtp_id`/`order_cancel_xtp_id`/`session_id`） | `:405-411` |
| `src/TraderYD/TraderYD.cpp` | `notifyFailedCancelOrder` 自打日志 + 补 `error->release()`（原泄漏） | `:252-262` |

无需改动：`TraderMocker`（已自带日志）、`TraderDumper`（无撤单错误路径）。字段名均按头文件核实（CTP/Mini/Opt `CThostFtdcInputOrderActionField`、Femas `src/API/Femas3.02/USTPFtdcUserApiStruct.h`、XTP `XTPOrderCancelInfo`/`XTPRI`、YD `YDFailedCancelOrder`）；各网关 `IsErrorRspInfo` / `IsErrorInfo` 均已确认 NULL 安全。

**验证结果（2026-12-20）**

| 项 | 结果 |
|---|---|
| 验证树 | `/root/wt_final/src` 与 HEAD `1cf6dad1` 逐文件一致（`diff -rq` 空），仅 overlay 上述 6 个文件；未带入他人未提交的 `src/CMakeLists.txt` 等改动 |
| 构建 | `cmake --build /root/build/final -j18` → `BUILD_EXIT=0`；6 个 `libTrader*.so` 全部重新链接 |
| 产物核对 | `strings` 确认每个 `.so` 含新日志串（`Cancel rejected` 各 1 条，Femas 同步 + 异步各 1 条） |
| 回归 | `cd /root/build/final/WtOptionCore && ctest --output-on-failure` → **100% passed, 0 failed out of 30** |
| 提交状态 | **已提交**：`master` 上 7 个提交 `2fc970b0..c38d8929`（**未推送**）；`git diff --stat 1cf6dad1 HEAD` = 恰好 6 个网关文件 +82/−12，无夹带；已提交内容与本验证树逐文件 `diff` 全部一致 |

**提交清单**（Conventional Commits、中文正文，按 hunk 分离；`TraderFemas` 同步/异步拆为两个提交，每个提交只含一个文件）

| 提交 | 标题 | 文件 |
|---|---|---|
| `2fc970b0` | fix(TraderCTPMini): 修正撤单应答判定反转并补网关自打日志 | `src/TraderCTPMini/TraderCTPMini.cpp` |
| `e2b5e416` | fix(TraderCTP): 撤单被拒补网关自打日志并加空指针保护 | `src/TraderCTP/TraderCTP.cpp` |
| `ee3c51b2` | fix(TraderCTPOpt): 撤单被拒补网关自打日志 | `src/TraderCTPOpt/TraderCTPOpt.cpp` |
| `86a47c20` | fix(TraderFemas): 同步撤单被拒补网关自打日志并修复 WTSError 泄漏 | `src/TraderFemas/TraderFemas.cpp` |
| `064c08fa` | fix(TraderFemas): 异步下单/撤单错误空覆写补网关日志 | `src/TraderFemas/TraderFemas.cpp` |
| `7c288d02` | fix(TraderXTP): 撤单错误补网关自打日志 | `src/TraderXTP/TraderXTP.cpp` |
| `c38d8929` | fix(TraderYD): 撤单失败补网关自打日志并修复 WTSError 泄漏 | `src/TraderYD/TraderYD.cpp` |

⚠️ **验证边界**：现有回归**不覆盖交易网关**——全仓测试中唯一提到网关的是 `src/WtOptionCore/tests/test_enhancements.cpp:1063-1066` 的一段注释，无任何测试链接或驱动 `Trader*`。因此除 `TraderCTPMini` 反转外的网关改动属「编译 + 产物核对」级别，无行为级自动化验证；`TraderCTPMini` 的行为变更只能靠实盘/仿真日志确认。

附带修正：上一轮编辑曾把 `TraderCTPMini` / `TraderFemas` / `TraderXTP` / `TraderYD` 中 10–18 行原有 CRLF 行尾一并改为 LF（内容未变），已按 HEAD 逐行校验后精确还原，当前 diff 只含真实改动。

### 8.2 阶段 1–4 实施记录（2026-12-20，**未提交**）

**状态**：阶段 1–4 全部**已实施**，改动留在工作区（**未提交**，用户未要求提交）。基线 HEAD `c38d8929`（阶段 0 已提交）。

**通道决策回改（D10）**：首轮按原方案实现了新 SPI `ITraderSpi::onCancelRejected` 并让网关迁移；复核时发现换通道会切断 UFT Z1 的输入（`WtUftCore/TraderAdapter.cpp:2318` 需 `WEC_ORDERCANCEL` + `pData`，而 `dist/WtRunnerUft/tdtraders.yaml:4` 用 `TraderCTP`），且契约本身不需要网关类别（处置只看适配器缓存）。经确认后**改回统一 `onTraderError(WEC_ORDERCANCEL, action)` 单一通道**：撤除 `ITraderSpi::onCancelRejected` 与两个适配器的覆写，处置逻辑并入各自的 `onTraderError` → `handleCancelReject`；网关侧改为带 usertag 的 `onTraderError` 上报。

| 阶段 | 文件 | 改动 |
|---|---|---|
| 1 | `src/Includes/WTSTypes.h` | 新增 `WTSCancelRejectType`（`WCRT_ALREADY_TERMINAL=0` / `WCRT_REJECTED_LIVE=1` / `WCRT_UNKNOWN=2`） |
| 1 | `src/Includes/ITraderApi.h` | **不新增回调**；在 `onTraderError` 上写明撤单被拒契约（`WEC_ORDERCANCEL` + 带 usertag 的 action；签名不变） |
| 1 | `src/WtCore/ITrdNotifySink.h`、`src/WtCore/HftStraContext.{h,cpp}`、`src/Includes/HftStrategyDefs.h` | 新增 `on_cancel_reject`（sink / context 转发 / 策略回调），全部默认空实现 |
| 1 | `src/WtUftCore/ITrdNotifySink.h`、`src/WtUftCore/UftStraContext.{h,cpp}`、`src/Includes/UftStrategyDefs.h` | 同上（UFT 版，策略回调不带 userTag；context 带 `is_my_order` 守卫） |
| 1 | `src/WtCore/TraderAdapter.{h,cpp}` | `onTraderError` 内新增统一处置 `handleCancelReject`；新增已见终态 localid 有界记忆（`markTerminal`/`isTerminalSeen`，容量 8192），在 `onPushOrder` 中对本通道终态单记录 |
| 1 | `src/WtUftCore/TraderAdapter.{h,cpp}` | 同上；**Z1 逻辑与日志原样保留**，新处置在 Z1 之前执行（Z1 输入不再丢失） |
| 2 | `src/TraderEsunny/TraderEsunny.cpp` | `OnRspOrderDelete`：`ErrCode==0` 直接返回；quote 腿保持原 `onTraderError` 行为；普通报单用 `m_oidCache`（兜底 `m_eidCache`）取 usertag，**改带 action 走 `onTraderError(WEC_ORDERCANCEL, action)`**；usertag 解析不出只写 ERROR 日志不上报；码表只作日志 `hint` |
| 3 | `src/WtOptionCore/OptionAsyncEventProcessor.{h,cpp}` | 新增 `AsyncEvent::CancelReject` + `make_cancel_reject` / `enqueue_cancel_reject`；`push_trader` 的 `isControl` 纳入 `CancelReject`（控制类、永不丢弃）；`dispatchEvents` 分发 |
| 3 | `src/WtOptionCore/HftOptionStrategy.{h,cpp}` | 新增 `on_cancel_reject` 覆写（trader 线程只入队）；worker 回调：`UNKNOWN` 只 WARN + `pushUiAlert`、**不改状态**；`ALREADY_TERMINAL`/`REJECTED_LIVE` → `OptionQuoteManager::onCancelRejected(localid, true/false)` |
| 3 | `src/WtOptionCore/tests/test_async_event_processor.cpp` | 新增 `test_cancel_reject_delivered_as_control_event`（三类原样送达）并注册 |
| 4 | `src/TraderCTP/TraderCTP.{h,cpp}` | 新增 `OnErrRtnOrderAction` 覆写、`makeAction(CThostFtdcOrderActionField*)`、`reportCancelReject(...)`（**quote 腿直接跳过**、usertag 缺失只写日志不上报；最终调 `onTraderError(WEC_ORDERCANCEL, action)`）；`OnRtnOrder` 新增 `OrderSubmitStatus == THOST_FTDC_OSS_CancelRejected` 第三通道（quote 腿由 `reportCancelReject` 统一跳过）；`makeOrderInfo` 拆 `isError`（**仅普通报单**；quote 子单保持既有 `>= InsertRejected` 语义）；不做网关去重（D4） |

**验证结果（2026-12-20）**

| 项 | 结果 |
|---|---|
| 验证树 | `/root/wt_s1` = `git archive HEAD src`（HEAD `c38d8929`）+ 本轮 22 个文件显式白名单 overlay；`diff -rq /root/wt_s1/src /root/wt_head_ref/src` 仅这 22 个文件 + 验证用 `src/CMakeLists.txt`（追加 `ADD_SUBDIRECTORY(TraderEsunny)`，**仓库文件未动**） |
| 构建 | `cmake --build /root/build/s1 -j18` → `BUILD_EXIT=0`；无 error，本轮文件无新告警（仅既存 `ftime` / `StdUtils` 等） |
| 回归 | `cd /root/build/s1/WtOptionCore && ctest --output-on-failure` → **100% passed, 0 failed out of 30** |
| 产物核验 | `libWtCore.a` / `libWtUftCore.so` 含统一处置日志串；`libWtUftCore.so` 同时含 Z1 三条串（`cancel-error resolved` / `left to retry chain` / `CANCEL-UNCONFIRMED`）→ **Z1 保全**；`libTraderCTP.so` / `libTraderEsunny.so` 含新网关日志串；`onCancelRejected` 符号与字符串数 = 0（新 SPI 已彻底移除） |
| 提交状态 | **未提交**（阶段 0 的 7 个提交亦未推送） |

⚠️ **验证边界**：现有回归**不覆盖交易网关**，阶段 2/4 属「编译 + 产物核对」级别，需实盘 / SimNow 日志确认行为；阶段 3 有单测覆盖（`test_async_event_processor`）。

**未决项**：D9 已定为「暂不知会、仅记录」（2026-12-20）；`TraderEsunny` 的 `OnRtnOrder` 第二通道、CTP 真实柜台（非 SimNow）三通道分布仍待验证。

### 8.3 阶段 5 实施记录（2026-12-20，**未提交**）：TraderCTPMini + TraderCTPOpt

**范围**（用户 2026-12-20 决定）：阶段 5 只做 `TraderCTPMini` + `TraderCTPOpt`；`TraderFemas` / `TraderHuaX` 仅保留 §4 的只读核查结论、**未实施**。

| 文件 | 改动 |
|---|---|
| `src/TraderCTPMini/TraderCTPMini.{h,cpp}` | 新增 `OnErrRtnOrderAction` 覆写、`makeAction` ×2（`m_eidCache` 优先、`m_oidCache` 兜底）、`reportCancelReject`（usertag 缺失只写日志不上报；最终调 `onTraderError(WEC_ORDERCANCEL, action)`）；`OnRspOrderAction` 由「只报错误」改为带 action 上报；`makeOrderInfo` 拆 `isError`（仅下单/改单被拒标错单）；不做网关去重（D4） |
| `src/TraderCTPOpt/TraderCTPOpt.{h,cpp}` | 同上结构；usertag 取自 ini（`ENTRUST_SECTION` 优先、`ORDER_SECTION` 兜底），**不沿用** `makeOrderInfo` 里「ini 未命中则用 entrustID 顶替」的兜底（那不是 WT usertag，适配器无法定位到单）；**不拆 `isError`**（无 quote 腿映射、共享路径无法区分，保持既有语义）；执行宣告变体不动；不做网关去重（D4） |

**未做**：`OnRtnOrder` 的 `OrderSubmitStatus == CancelRejected` 第三通道（TraderCTP 有生产实证，这两个网关无证据，本轮不加）；quote / 执行宣告路径一律未动。

**验证结果（2026-12-20）**

| 项 | 结果 |
|---|---|
| 构建 | `cmake --build /root/build/s1 -j18` → `BUILD_EXIT=0`；无 error，仅既存 `ftime` 弃用告警 |
| 回归 | `cd /root/build/s1/WtOptionCore && ctest` → **100% passed, 0 failed out of 30** |
| 产物核验 | `libTraderCTPMini.so` / `libTraderCTPOpt.so` 各含 5 条新日志串（同步 / 异步 / 无 action / usertag 未解析 / 已上报；去重串已随网关去重移除） |
| 验证树 | `/root/wt_s1` 相对 HEAD `c38d8929` 的差异 = 26 个本轮文件 + 验证用 `src/CMakeLists.txt` |
| 提交状态 | **未提交** |

⚠️ **验证边界**：这两个网关不在生产链（期货 = `TraderEsunny`、期权 = `TraderCTP`），且现有回归不覆盖交易网关，改动属「编译 + 产物核对」级别。

**未实施网关的核查发现（2026-12-20，只读）**
- `TraderXTP` / `TraderYD` / `TraderOES` 均已有 `m_eidCache` / `m_oidCache`，接入方式与 TraderCTP 同构；当前均**不带 action**。
- `TraderHTS` / `TraderDD` 的 `onTraderError(WEC_ORDERCANCEL)` 属**撤单指令发送失败**（同步返回码），不是柜台撤单被拒，**不应按本契约接入**。
- **新发现的既有缺陷（本轮未修，超出「阶段 5 只做 CTPMini + CTPOpt」的约定范围）**：`TraderOES` 撤单被拒分支（`src/TraderOES/TraderOES.cpp:774-780`）、`TraderHTS`（`src/TraderHTS/TraderHTS.cpp:945-947`）、`TraderDD`（`src/TraderDD/TraderDD.cpp:924-926`）的 `WTSError` 均未 `release()`（内存泄漏）；OES 该分支还缺网关自打日志。

### 8.4 独立复核与处置记录（2026-12-20）

**复核方式**：只读 verifier 子代理逐文件审查本轮 diff（未修改任何文件、未执行编译）；结论为「发现缺陷」，共 8 条。逐条处置如下。

| # | 严重度 | 发现 | 处置 |
|---|---|---|---|
| 1 | 高 | UFT Z1 仍保留 `onPushOrder` 终态重推（`src/WtUftCore/TraderAdapter.cpp:2353-2358`），与「不做重推」冲突 | **不改**：Z1 是既有代码，D6 已定为不收敛；新通路 `handleCancelReject` 本身不做重推，风险与既有实现一致 |
| 2 | 高 | 工作区 diff 含 `src/WtFutuCore/*`（18 个文件）与 `src/CMakeLists.txt` | **非本次改动**：属他人未提交改动，本轮全程未触碰；验证树 overlay 白名单不含它们 |
| 3 | 中 | `WtCore::onTraderError` 在 `err == NULL` 时仍解引用 `err->getMessage()`（notifier 分支），新增判空形同无效 | **已修**：notifier 分支补 `&& err` 判空 |
| 4 | 中 | 三个 CTP 网关在去重互斥锁内调用 `write_log`（sink 回调），违反「短锁、锁外回调」 | **已消除**：按 D4 移除网关侧去重（锁与集合一并删除） |
| 5 | 中 | CTP quote 腿被共享代码波及：`makeOrderInfo` 的 `isError` 拆分未区分 quote 腿；`OnRtnOrder` 第三通道无 quote 过滤 | **已修**：`reportCancelReject` 统一按 `resolveQuoteLeg` 跳过 quote 腿；`makeOrderInfo` 仅对非 quote 腿收窄，quote 腿保持既有语义 |
| 6 | 中 | `TraderCTPMini` / `TraderCTPOpt` 未补 `OnRtnOrder` 第三通道 | **保持未做**（无柜台证据，§8.3 已记录）；Opt 另**撤回** `isError` 拆分（无 quote 腿映射，共享路径无法区分） |
| 7 | 低 | usertag 解析缺长度/分隔符校验，`usertag == pattern` 时越界读 | **已修**：两条链的 `handleCancelReject` 增加长度与 `.` 分隔符校验；Z1 按 D6 不动 |
| 8 | 低 | 去重键无界增长 + 迟到重复回报可能占键吞掉新被拒 | **已消除**：同 #4 |

**复核外的额外发现（只读核查所得）**

- `src/TraderDD/TraderDD.cpp:902` 用全角 `）` 结束 `write_log(...)` 调用，**HEAD 上即存在**，该文件无法编译；与本轮契约改动无关（本轮只在其 `:924-926` 补 `release()`）。→ **已修（用户批准，2026-12-20），见 §8.6**
- `src/TraderHTS/CMakeLists.txt` 是 `TraderDD` 的复制品（`PROJECT(TraderDD)` + `SRC` 指向本目录并不存在的 `TraderDD.cpp/.h`），且 `ADD_LIBRARY(TraderDD ...)` 与真正的 `TraderDD` 目标重名，**两者无法同时加入构建**。→ **已修（用户批准，2026-12-20），见 §8.6**
- `src/TraderDD/CMakeLists.txt:39` 链接 `${PROJECT_SOURCE_DIR}/FixApi/libfixapi.so`（即 `src/TraderDD/FixApi/`，**并不存在**），导致 TraderDD 可编译但无法链接。→ **已修（用户批准，2026-12-20），见 §8.6**

**修复后的验证**：全量重建 `BUILD_EXIT=0`；`ctest` 30/30；全仓 grep 确认 `m_cancelRejectReported` / `m_mtxCancelReject` / `Duplicate cancel reject` 零残留；`TraderOES` 语法级编译通过；`TraderHTS` / `TraderDD` 现已可完整构建并链接（§8.6）。

---

### 8.5 阶段 1 补齐：适配器撤单被拒契约单测（2026-12-20，**未提交**）

**背景**：阶段 1 原计划包含「mock `ITraderApi` 单测」，此前一直未做；本轮补齐。

| 文件 | 改动 |
|---|---|
| `src/TestUnits/test_cancel_reject_contract.cpp` | 新增（18 个用例，fixture `CancelRejectContractTest`）：mock `ITraderApi` + mock `IBaseDataMgr` + 记录型 `ITrdNotifySink`，直接驱动 `WtCore` 的 `TraderAdapter` |
| `src/TestUnits/test_cancel_reject_contract_uft.cpp` | 新增（20 个用例，fixture `UftCancelRejectContractTest`）：同构 mock，驱动 `WtUftCore` 的 `TraderAdapter`；额外钉住 `AS_ALLREADY` 门禁与 D6 的 Z1 可观测行为 |
| `src/TestUnits/CMakeLists.txt` | ① 主目标 `TestUnits` 的 `LIBS` 增加 `WtCore`（排在 `WTSTools` 之前）；② 新增**独立目标** `TestUnitsUft`（`main.cpp` + UFT 用例 + gtest，链接 `WtUftCore` / `WTSTools` / `WTSUtils` / `WtShareHelper`，**不链接 `WtCore`**），并把 UFT 用例从主目标 `SRCS` 中剔除 |

**可行性核查（源码可核实）**

| 事实 | 位置 |
|---|---|
| `ITraderApi` **没有任何纯虚函数**，全部方法带默认实现 → mock 只需覆写 `init` / `registerSpi` / `connect` / `release` / `queryAccount` | `src/Includes/ITraderApi.h:202-304` |
| `TraderAdapter::addSink(ITrdNotifySink*)` 是公开 API | `src/WtCore/TraderAdapter.h:126-129` |
| `initExt` 强制 `_save_data = true` → `initSaveData()` 会在 CWD 下写 `generated/traders/{id}/trades.csv` 与 `orders.csv`（框架既有行为，用例用独立 channelId `crtest` 隔离） | `src/WtCore/TraderAdapter.cpp:227-282` |
| `_stat_map` 只在 `run()` 中创建，`onPushOrder` 依赖它 → 用例必须先 `run()` | `src/WtCore/TraderAdapter.cpp:408-421` |
| `WTSLogger::m_logLevel` 默认 `LL_NONE` → 测试中 `log_dyn` 全部静默，无日志初始化依赖 | `src/WTSTools/WTSLogger.cpp:38` |
| `TraderAdapter.h` 末尾 `TraderAdapterMgr : private boost::noncopyable` 依赖传递包含，测试 TU 需显式 `#include <boost/noncopyable.hpp>` | `src/WtCore/TraderAdapter.h:363` |
| UFT 新通路要求 `_state == AS_ALLREADY`，否则整条直接 return | `src/WtUftCore/TraderAdapter.cpp:2318` |
| UFT 查询回调均 NULL 安全（`if (ayOrders)` / `if (ayTrades)` / `if (ayPositions && size>0)`），可用 NULL 数组把状态机推到位 | `src/WtUftCore/TraderAdapter.cpp:1613-1918` |
| UFT `onPushOrder` / `handleCancelReject` 用 `_bd_mgr->getContract(code, exchg)` + `getFullCode()` 取 stdCode（WtCore 用 `orderInfo->getContractInfo()`） | `src/WtUftCore/TraderAdapter.cpp:1944-1948`、`:2442-2448` |
| UFT `initExt` 不开 savedata、不校验 api 返回值，mock 更简单 | `src/WtUftCore/TraderAdapter.cpp:93-104` |

**用例覆盖——WtCore（18 条）**

| 类别 | 用例 |
|---|---|
| 分类 | `UnknownWhenOrderNeverSeen`、`RejectedLiveWhenCachedOrderNotTerminal`、`AlreadyTerminalWhenCachedOrderAllTraded`、`AlreadyTerminalWhenCachedOrderCanceled`、`AlreadyTerminalViaTerminalMemoAfterRemoval` |
| D2 | `NotQueuingStateIsNotTerminal`（`WOS_NotTraded_NotQueuing` 必须判 `REJECTED_LIVE`） |
| 不合成终态 | `NoSyntheticTerminalAndNoOrderRepush`（断言无 `on_order` 重推，且第二次被拒仍是 `REJECTED_LIVE`） |
| D4 | `DuplicateDeliveryIsForwardedTwice` |
| 有界记忆 | `TerminalMemoIsBoundedAndEvictsOldest`（8192 容量 FIFO 淘汰：最早的 localid 退化为 `UNKNOWN`，次早仍 `ALREADY_TERMINAL`） |
| usertag 守卫 | `IgnoresForeignChannelUsertag`、`IgnoresUsertagEqualToPattern`、`IgnoresUsertagWithWrongSeparator`、`IgnoresZeroLocalId` |
| 入口守卫 | `IgnoresNonCancelErrorCode`、`IgnoresNullPayload`、`NullErrorDoesNotCrash`（`err == NULL` 判空修复的回归） |
| 合约缺失 | `ReportsWithEmptyStdCodeWhenContractUnknown`、`ReportsWhenActionHasNoContractFields`（Esunny 撤单应答无合约字段的形态） |

**用例覆盖——WtUftCore（20 条）**

与 WtCore 版同构的部分（分类 / D2 / D4 / 有界记忆 / usertag 守卫 / 入口守卫 / 合约缺失）用例名一一对应，前缀 `wtp.{id}`、stdCode 取 `getFullCode()`。UFT 独有的两条：

| 类别 | 用例 | 钉住的行为 |
|---|---|---|
| 状态机门禁 | `NotReadyChannelIgnoresCancelReject` | `_state != AS_ALLREADY` 时整条新通路不生效 |
| 状态机 | `ChannelBecomesReady` | `onLoginResult` → `onRspPosition` → `onRspOrders` → `onRspTrades` → `onRspAccount`（全部传 NULL）可推到 `AS_ALLREADY` 并触发 `on_channel_ready` |

D6（Z1 不收敛）在 UFT 用例中被显式钉住，避免后续收敛时无声改变可观测行为：

- `AlreadyTerminalWhenCachedOrderAllTraded`：缓存命中已终态 → Z1 (a) **会原样重推一次** `onPushOrder`（断言 `on_order` 计数 +1）；
- `AlreadyTerminalViaTerminalMemoAfterRemoval` / `UnknownWhenOrderNeverSeen`：缓存未命中 → Z1 (c) **只告警、不合成终态、不重推**（断言 `on_order` 计数不变）。

**验证结果（2026-12-20）**

| 项 | 结果 |
|---|---|
| 构建 | `cmake --build /root/build/s1 --target TestUnits -j18` → `BUILD_EXIT=0`；`--target TestUnitsUft -j18` → `BUILD_EXIT=0`；全量 `cmake --build /root/build/s1 -j18` → `BUILD_EXIT=0` |
| WtCore 用例 | `TestUnits --gtest_filter='CancelRejectContractTest.*'` → **18 tests, 18 PASSED** |
| WtUftCore 用例 | `TestUnitsUft`（无 filter，20 条全在此目标内） → **20 tests, 20 PASSED** |
| 变异验证 C（UFT） | 只改验证树：去掉 `_state != AS_ALLREADY` 门禁 + `markTerminal` 直接返回 + Z1 (a) 不再重推 → `NotReadyChannelIgnoresCancelReject`、`AlreadyTerminalWhenCachedOrderAllTraded`、`AlreadyTerminalViaTerminalMemoAfterRemoval`、`TerminalMemoIsBoundedAndEvictsOldest` **FAIL**（16 passed / 4 failed） |
| 变异验证 A | 只改验证树 `/root/wt_s1`（仓库未动）：终态集合收窄为仅 `WOS_AllTraded` + 去掉 usertag 长度/分隔符守卫 → `AlreadyTerminalWhenCachedOrderCanceled`、`IgnoresUsertagWithWrongSeparator` **FAIL**（16 passed / 2 failed） |
| 变异验证 B | 只改验证树：`markTerminal` 直接返回 + 在 `handleCancelReject` 末尾加同 usertag 抑制 → `AlreadyTerminalViaTerminalMemoAfterRemoval`、`NoSyntheticTerminalAndNoOrderRepush`、`DuplicateDeliveryIsForwardedTwice`、`TerminalMemoIsBoundedAndEvictsOldest` **FAIL**（14 passed / 4 failed） |
| 全量 TestUnits | 新增 18 条全绿；另有 4 条**既有失败**（`test_session.test_allday`、`test_shm.test_sharehelper`、`test_theta_grid.replay_ec_4d`、`test_theta_grid.replay_ec_4d_shadow_lifecycle`），已在 HEAD 基线树 `/root/wt_head_ref` 独立构建后复现（4/4 FAIL），**与本次改动无关** |
| WtOptionCore 回归 | `cd /root/build/s1/WtOptionCore && ctest` → **100% passed, 0 failed out of 30** |
| 提交状态 | **未提交** |

⚠️ **变异验证的已知盲点**：`IgnoresUsertagEqualToPattern` 在变异 A 下**未**失败。去掉长度守卫后，`usertag + pattern.size() + 1` 会越过 NUL 读一个字节，但该字节恰好被下游 `localid == 0` 守卫拦下，因此该用例保护的是**越界读**而非可观测行为，不具备变异敏感性；真正的可观测守卫由 `IgnoresUsertagWithWrongSeparator` 承担。

⚠️ **覆盖边界**

1. **两条适配器链都已覆盖，但必须分成两个可执行文件**：`wtp::TraderAdapter` 在两个库中同名但成员布局不同（WtCore 前缀 `otp.{id}`，见 `src/WtCore/TraderAdapter.cpp:222`；WtUftCore 前缀 `wtp.{id}`，见 `src/WtUftCore/TraderAdapter.cpp:99`），且 `makeLocalOrderID` 在 `src/WtCore/TraderAdapter.cpp:45` 是强符号、在 `src/WtUftCore/TraderAdapter.cpp:41` 是 `inline`——**两者同时链接进同一可执行文件会产生 ODR 冲突与符号抢占**。因此 `TestUnits` 只链接 `WtCore`、`TestUnitsUft` 只链接 `WtUftCore`，两个目标互不引用对方的用例文件。
2. **UFT 侧 Z1 未收敛（D6）**，本轮用例只**钉住** Z1 现有可观测行为（缓存命中已终态会重推一次；缓存未命中只告警不合成终态），不改 Z1 代码。若日后决定收敛 Z1，`AlreadyTerminalWhenCachedOrderAllTraded` / `AlreadyTerminalViaTerminalMemoAfterRemoval` / `UnknownWhenOrderNeverSeen` 三条会按预期失败，可作为收敛的验收信号。
3. 网关侧（CTP / Mini / Opt / Esunny）仍无行为级自动化测试，§8.2 / §8.3 的「编译 + 产物核对」结论不变。

---

### 8.6 附带修复：TraderDD / TraderHTS 的三处既有构建缺陷（2026-12-20，**未提交**）

**背景**：§8.4 记录的三处既有缺陷使 `TraderDD` / `TraderHTS` 无法构建，恰好挡住了本轮在这两个文件里做的 `WTSError` 泄漏修复（`TraderHTS.cpp:945-947`、`TraderDD.cpp:924-926`）的编译验证。经用户逐项批准后修复。**三处均为 HEAD 既有缺陷，与撤单被拒契约无关。**

| # | 文件 | 缺陷 | 修复 |
|---|---|---|---|
| 1 | `src/TraderDD/TraderDD.cpp:902` | `write_log(..., "...调用撤单接口 ..."）;` 用 U+FF09 全角右括号结束调用 → 整个文件语法错误、无法编译 | 改为半角 `)` |
| 2 | `src/TraderHTS/CMakeLists.txt` | `TraderDD/CMakeLists.txt` 的复制品：`PROJECT(TraderDD)` + `SRC` 指向本目录并不存在的 `TraderDD.cpp/.h` + `ADD_LIBRARY(TraderDD ...)` 与真正的 `TraderDD` 目标重名 | 改为 `PROJECT(TraderHTS)`、`SRC = TraderHTS.cpp/.h`、`ADD_LIBRARY(TraderHTS SHARED ...)`；UNIX 显式链接 `../API/HTS5.2.43.0/linux/libsecitpdk.so`；并对 GNU/Clang 加 `TARGET_COMPILE_OPTIONS(TraderHTS PRIVATE -include cstring)` |
| 3 | `src/TraderDD/CMakeLists.txt:39` | 链接 `${PROJECT_SOURCE_DIR}/FixApi/libfixapi.so`（`src/TraderDD/FixApi/` 不存在）→ 可编译、不可链接 | 改为 `${PROJECT_SOURCE_DIR}/../API/FixApi/linux/libfixapi.so` |

**为什么 HTS 需要 `-include cstring`**：SDK 头 `src/API/HTS5.2.43.0/include/secitpdk/secitpdk_struct.h:51` 使用 `memset` 但未包含 `<cstring>`，GCC/Clang 下报 `‘memset’ was not declared in this scope`。**不改动第三方 SDK 头**，改用编译选项前置包含。

**验证结果（2026-12-20）**

| 项 | 结果 |
|---|---|
| TraderDD 直接编译 | `g++ -std=c++17 -c -I/home/mydeps/include src/TraderDD/TraderDD.cpp` → 退出码 0、无 error（全角括号修复与 `:926` 泄漏修复同时得到验证） |
| TraderDD CMake 构建 | `cmake --build /root/build/s1 --target TraderDD -j18` → `BUILD_EXIT=0`；产出 `libTraderDD.so`，导出 `createTrader` / `deleteTrader`，`DT_NEEDED` 含 `libfixapi.so` |
| TraderHTS CMake 构建 | `--target TraderHTS` → `BUILD_EXIT=0`；产出 `libTraderHTS.so`，导出 `createTrader` / `deleteTrader`，`DT_NEEDED` 含 `libsecitpdk.so` |
| 符号覆盖 | HTS 产物未定义的 33 个 `SECITPDK_*` 全部由 `libsecitpdk.so` 导出（缺失 0）；DD 未定义的 31 个 `Fix_*` 全部由 `libfixapi.so` 导出（缺失 0） |
| 目标共存 | 两者同时 `ADD_SUBDIRECTORY` 后配置与构建均通过（目标名不再冲突） |
| 回归 | 全量 `BUILD_EXIT=0`；`ctest` 30/30；`TestUnits` 契约用例 18/18；`TestUnitsUft` 20/20 |
| 提交状态 | **未提交** |

⚠️ **边界**

1. 这两个网关**均不在** `src/CMakeLists.txt` 的默认子目录中（工作区与 HEAD 双向 `grep` 确认未引用）；本次**也不把它们加入默认构建**，仅修复其自身构建定义，使其在被显式启用时可构建。
2. 改动仍属「编译 + 链接 + 产物核对」级别，**无实盘验证**；且本契约不适用于这两个网关（§4：它们的 `onTraderError(WEC_ORDERCANCEL)` 是撤单指令发送失败，不是柜台撤单被拒）。

---

## 9. 决策点（需确认后才动手）

| # | 决策 | 备选 |
|---|---|---|
| D1 | ~~是否新增 `WEC_ORDERCANCEL_TERMINAL`~~ → **已取消** | 不往 `WTSErroCode` 塞柜台语义；`WTSCancelRejectType` 仍保留，但**只用于适配器 → sink/策略**（网关不产生类别） |
| D2 | 终态集合定义 | 建议显式 `{WOS_AllTraded, WOS_Canceled}`；**不可用 `isAlive()`**（见 §3.5 陷阱 1）；`WOS_NotTraded_NotQueuing` 是否纳入需先看 `wrapOrderState` |
| D3 | 网关类别是否参与处置 → **已定：不参与，且按 D10 不上送** | 适配器处置只看本地缓存，且不允许把「可能仍在场」升级为「已终态」（§3.5、§11.3）；网关码表只作自身日志提示 |
| D4 | 重复信号去重/限频放在哪一层 → **已定：暂不去重，仅容忍重复**（2026-12-20） | 曾实现网关侧按 entrustID 去重，独立复核后移除（§8.4 #4/#8）；下游容忍重复 |
| D5 | ~~是否先做阶段 0 的两个纯 bug 修复~~ → **已实施并已提交，见 §8.1**（2026-12-20；`master` 上 7 个提交 `2fc970b0..c38d8929`，未推送） | 与契约解耦，可独立先落地；已提交（6 文件 +82/−12），构建通过 + `ctest` 30/30 |
| D6 | UFT Z1 是否收敛到新契约 → **已定：不收敛**（2026-12-20） | Z1 逻辑与日志原样保留，新处置与之并存；收敛会改变 WtFutuCore 可观测行为，需知会。**注**：Z1 当前在生产中 0 触发（§10.2 结论 3），阶段 2 接入后才会开始有输入 |
| D10 | 撤单被拒走哪条通道 → **已定：统一 `onTraderError(WEC_ORDERCANCEL, action)`，不新增 SPI**（2026-12-20） | 既有统一错误接口已表达「事实 + 定位到单」；网关类别不参与处置；换通道会切断 UFT Z1 输入（`WtUftCore/TraderAdapter.cpp:2318` + `dist/WtRunnerUft/tdtraders.yaml:4`）。详见 §3.2 |

---

## 10. 生产实证复核（2026-12-20 只读巡检）

### 10.1 巡检范围

- 只读巡检，主机 `VM-0-9-ubuntu`，2026-12-20 15:16 CST，**未做任何写操作**。
- 进程：`PID 29593 WtUftRunner -c dist/WtRunnerFutu/config.yaml`（已运行 42.6h，**UFT 框架**）；`PID 591485 WtRunner -c config.yaml`（`dist/WtRunnerOption`，运行 6.5h，**HFT 框架**）。
- 通道模块：期货 `tdtraders.yaml:4-5` → `id: trader_esunny` / `module: TraderEsunny`（`traders/libTraderEsunny.so`，Dec 9 23:36 部署）；期权 `tdtraders.yaml:3-4` → `id: simnow` / `module: TraderCTP`。
- 报价模式：期权 `config.yaml:221-222,228-229` → `enable_quote_api: false` + `quote_style: buy_sell`（option 与 future 段均是）。**生产未使用原生 quote 路径**，与「quote 未测试」一致，本方案继续排除 quote。

### 10.2 期货链（Esunny，真实柜台）证据

日志：`dist/WtRunnerFutu/Logs/Trader/trader_esunny_2026-12-18.log`

| 指标 | 实测值 |
|---|---|
| 撤单应答 `OnRspOrderDelte` | 14394 |
| 其中 `ErrCode:0` | 14109 |
| 其中被拒 | 285（284× `20029` + 1× `20035`） |
| 上报适配器的通道错误 | 289（285 撤单 + 4 下单 `20018`） |
| 被拒订单数（去重） | 285，**无同一单重复被拒** |
| 其中「此前已有 `ErrCode:0` 成功撤单应答」 | 254（89%） |
| `OnRtnOrder` 携带 `ErrCode:20029` | **0** |
| UFT Z1 日志（`cancel-error resolved` / `cancel-error on live order` / `CANCEL-UNCONFIRMED`） | **0** |

错误码含义（仓库内 `src/API/API_V1.0.1.19/DstarTradeApiError.h`）：`20029 DSTAR_API_ERR_STATE` 指定委托状态无法撤单（`:53`）、`20035 DSTAR_API_ERR_SYSTEMNO` 系统号异常（`:59`）、`20018 DSTAR_API_ERR_FUND` 资金不足（`:42`）、`20024 DSTAR_API_ERR_NOORDER` 撤单未找到原始委托（`:48`，本数据集未出现）、`20020 DSTAR_API_ERR_ORDERFREQUENCY` 客户下单频率超限（`:44`）与 `30001 DSTAR_API_ERR_SEATFREQUENCY` 席位下单频率超限（`:79`，**均未出现**）。

实测时序样本：

- 样本 A（09:06:02→09:06:13）：下单 → `OrderState:1` → `OrderState:2` → 09:06:12 撤单 → 09:06:13 `OnRspOrderDelte ErrCode:0` + `OnRtnOrder OrderState:B`（已撤）→ **同一秒内再次发撤单** → `ErrCode:20029` 被拒。
- 样本 B（11:10:52→11:11:03）：同一 `reference:5813` 在 11:11:03 出现**连续两条** `cancel order` 日志，第一次 `ErrCode:0`，第二次被拒。
- 无前置成功应答的 31 单抽样：均为**已成交/部分成交**（`MatchQty>0`、`OrderState:6`）之后再撤单被拒。

结论（期货链）：

1. 被拒 **100% 属于「订单已不可撤」类**（已撤或已成交），**未观察到任何频率/流控类被拒**。
2. 直接诱因是**重复撤单**：同一 `orderid + reference` 在同一秒内被发两次；89% 的被拒订单此前已有成功撤单应答。
3. **UFT Z1 在生产中是死代码**：`strings libWtUftCore.so` 证明 Z1 字符串已随库部署，但全天 0 条 Z1 日志——因为 `TraderEsunny` 调 `onTraderError(err)` **不传 action**（`TraderEsunny.cpp:1616-1623`），而 Z1 首行即 `pData == NULL` 直接返回（`WtUftCore/TraderAdapter.cpp:2306`）。
4. Esunny 撤单失败在本数据集**只走 `OnRspOrderDelete` 一条通道**；源注释声称的 `OnRtnOrder` 第二通道未出现。
5. 映射基础设施**已存在**：`makeOrderInfo` 用 `m_eidCache` 取 usertag（`TraderEsunny.cpp:404`），并把 `orderID → usertag` 写入 `m_oidCache`（`:422`）。`OnRspOrderDelete` 只需用 `pOrderDelete->OrderId` 查 `m_oidCache` 即可拿到 WT usertag，网关侧改动很小。

### 10.3 期权链（CTP / SimNow）证据

| 日期 | 通道错误条数 | 去重后消息 |
|---|---|---|
| 2026-12-18 | 1239 | **全部**为 `CTP:报单已全成交或已撤销，不能再撤` |
| 2026-12-19 | 3 | 同上 |
| 2026-12-20 | 0 | 当日日志仅 302 字节，未交易 |

结论（期权链）：

1. 同样 **100% 是「已终态不能再撤」一类**，与期货链同类。
2. 由于 `OnErrRtnOrderAction` 未覆写，这些错误必然来自 `OnRspOrderAction` → **同步通道在 SimNow 上确实会触发**；异步通道是否也会触发仍不可观测。
3. 错误文本**不含数字码**（与 `TraderCTP.cpp:964` 直接用 `ErrorMsg` 构造一致）→ 分类只能靠文本或适配器缓存，印证「结构化错误码」的必要性。

### 10.4 对本方案的修订

| # | 修订 |
|---|---|
| R1 | **优先级**：期货链（Esunny，真实柜台）优先——Z1 已部署却完全失效；期权链（SimNow）作为第二个落地对象。**已同步至 §8 阶段表：阶段 2 = `TraderEsunny`，期权链网关顺延至阶段 4** |
| R2 | **类别收敛**：实测中 `ALREADY_TERMINAL` 是唯一被观察到的类别，`REJECTED_LIVE`（频率/流控）**零次出现**。契约仍保留三分类，但首期可只实现 `ALREADY_TERMINAL` + `UNKNOWN`，`REJECTED_LIVE` 仅保留通路（网关不识别即按缓存判） |
| R3 | **Esunny 码表**：候选 `ALREADY_TERMINAL` = {20024, 20029}；`20035`（系统号异常）归 `UNKNOWN` |
| R4 | **映射点确认**：`OnRspOrderDelete` 用 `m_oidCache`（`TraderEsunny.cpp:422`）由 `OrderId` 反查 usertag；缓存未命中（该单从未推送过 `OnRtnOrder`）→ 按契约报 `UNKNOWN` 或不调用 |
| R5 | **契约硬性要求**：网关必须带 usertag，否则适配器逻辑完全无效（Z1 的现状即证明）——宁可不接，不可接半截 |
| R6 | **新增观察项（不在本契约内）**：期货链存在同一秒重复撤单，属 WtFutuCore / 策略侧重试逻辑；本方案不触碰他人模块，但治本要靠「撤单在途去重」，契约只负责让被拒不再静默 |
| R7 | **待验证更新**：生产通道模块已确认；`OnErrRtnOrderAction` 是否触发仍未知；CTP 真实柜台（非 SimNow）分布仍未知 |

### 10.5 新增决策点

| # | 决策 | 备注 |
|---|---|---|
| D7 | 首期是否只实现 `ALREADY_TERMINAL` + `UNKNOWN` → **已定并实施** | 适配器按缓存产出三类；`UNKNOWN` 在策略侧只告警不改状态；`REJECTED_LIVE` 通路已接通（网关不再提供类别） |
| D8 | Esunny 码表是否按 {20024, 20029} 落地、`20035` 归 `UNKNOWN` → **已定：只作网关日志提示，不上送**（D10） | 依据 `DstarTradeApiError.h:48,53,59`；处置由适配器缓存判定 |
| D9 | 期货链重复撤单是否单独提给 WtFutuCore 负责人 → **已定：暂不知会，仅在本方案记录为未决项**（2026-12-20） | 本方案不改其代码 |

---

## 11. 最小穿透原则（2026-12-20 补充）

### 11.1 原则

- 柜台原始细节（错误码、错误文本、柜台单号）**止于网关日志**，不进入适配器、不进入策略。
- 穿透到策略的只有「事实 + 处置类别」：撤单被拒这一事实 + `WTSCancelRejectType`（适配器 → sink/策略）。网关 → 适配器仍沿用既有 `onTraderError`（含柜台文本），但适配器不解析该文本，只写日志 / UI 通知。
- 处置由适配器用**自身订单缓存**决定（柜台无关）；网关给出的类别只作诊断与日志，**不得**把「可能仍在场」升级为「已终态」。
- 排障一律查 `Logs/Trader/trader_*.log`（网关自打日志）。

### 11.2 依据

- 生产实证：期权链 1239 条错误**全是同一句**、期货链 285 条**只有两种码**（§10.2 / §10.3）——策略拿到的 100% 是同质信息，文本无价值。
- 反例一（需要消除的穿透）：WtOptionCore 现在靠解析柜台文本判断永久拒单，匹配 `"(50)"`/`"(51)"`/`"(31)"`（`HftOptionStrategy.cpp:4754-4757`）——换柜台或换编码即静默失效。
- 反例二（说明「必须上报事实」）：UFT Z1 因网关不带 payload 而**全天 0 触发**（§10.2 结论 3）——网关不上报，适配器逻辑等于不存在。

### 11.3 两条硬约束

1. **网关必须自己写日志**（原始码 + 原始文本 + 柜台单号 + usertag）。CTP 的 `OnRspOrderAction`（`TraderCTP.cpp:957-975`）目前一行日志都不写，那句 `CTP:报单已全成交或已撤销，不能再撤` 现在是靠适配器 `onTraderError` 打印（`WtCore/TraderAdapter.cpp:2751`）才可见；收窄 payload 后会彻底消失。Esunny 侧已自带完整应答日志（`TraderEsunny.cpp:1601`）。
2. **未识别/未知一律保守**：默认「可能仍在场」，绝不默认「已终态」。因为 `ALREADY_TERMINAL` 会让 OQM 停重试 + presumed-dead + 阻塞该侧直到终态回报（`OptionQuoteManager.cpp:1302-1315`）——误判方向是危险的（活单不再撤、该侧停报价）；反方向只是多发一次撤单（即现状）。

### 11.4 由此产生的方案简化

| 项 | 变化 |
|---|---|
| `WEC_ORDERCANCEL_TERMINAL`（原 D1） | **取消**，不往 `WTSErroCode` 塞柜台语义 |
| `ITraderSpi` 新回调 | **取消**（D10）：撤单被拒统一走既有 `onTraderError(WEC_ORDERCANCEL, action)`，不新增 SPI |
| sink / 策略层回调 | 不再带 `message` |
| 结构化错误码传给适配器 | **不需要**，网关解析后即丢弃，只写自己的日志 |

### 11.5 后续项（不在本契约内）

- 下单被拒的 `permanent` 判定应从策略下沉到网关（策略只收 `{失败, 永久失败}`），消除 `HftOptionStrategy.cpp:4754-4757` 的文本匹配。
