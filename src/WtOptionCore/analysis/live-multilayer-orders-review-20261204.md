# WtOptionCore 多层挂单与订单状态一致性复核（2026-12-04）

> 范围：生产 SimNow `option_mm_ag`，E1 修正版部署后复查。
> 本文仅沉淀问题与建议，未随本文修改代码或生产配置。
> 2026-12-04 复核修订：3.3 的 `trackOrder` 同价 supersede 降级为“代码路径确认、当前多层未证明由此直接触发”；新增 10:14 `SessionStopped` 后仍有 live 订单的 P0 问题；补充 `m_cancelStuck` 状态链。

## 1. 结论

当前 `ordBid/ordAsk` 多层挂单不是单纯 UI 显示问题，也不是 `max_side_orders` 未配置。生产有效配置仍为 `max_side_orders=1`，但 OQM 状态机存在一条绕过路径：

```text
撤单确认丢失
  -> cancel ack retry 耗尽
  -> cancelAll sweep（实测大量 cancels sent 0）
  -> 本地订单标记 presumed-dead
  -> presumed_dead_ttl_sec=10 后从 OQM 删除
  -> activeSideCount 降为 0
  -> max_side_orders=1 放行新单
  -> 旧单在交易所/Registry 侧仍可能存活
  -> 同合约同侧多层
```

同时，10:14 已进入 `SessionStopped/enabled=false`，但 Registry 仍保留多层 live 订单；当天也已出现 `max_vega` 与日亏超限。该状态不能视为已安全收市。

## 2. 生产现场快照

- 进程：PID `2307269`
- 库 hash：`9b1f652e3ad18be057e34933a9b387a4`
- 通道：`2026-12-04 09:42:41 Trading channel ready`，`09:42:43 Recovery complete`
- 当前状态：`Normal / enabled=true`

### 2.1 10:06 多层订单快照

| 合约 | 方向 | 层数 | 价格 |
|---|---|---:|---|
| SHFE.cu2701.P.96000 | BID | 6 | 3006 / 3008 / 3014 / 3022 / 3222 / 3288 |
| SHFE.cu2701.C.94000 | ASK | 4 | 2302 / 2302 / 2304 / 2306 |
| SHFE.cu2701.P.94000 | BID | 2 | 1980 / 1980 |

统计：

- 当前订单总数：15
- 多层分组：3
- 最大层数：6
- 存在同价双层：C.94000 `2302x2`、P.94000 `1980x2`

### 2.2 09:42 通道恢复后的撤单异常规模

| 指标 | 数量 |
|---|---:|
| cancel ack timeout | 353 |
| cancel ack lost / sweep 事件 | 25 |
| `cancels sent 0` 的 sweep | 25 |
| 主要涉及合约 | P.96000、P.94000、C.94000 |

Trader `orders.csv` 为终态回报驱动；多层旧 ID 大多没有终态记录。结合旧 ID 在 presumed-dead purge 后仍出现 `UnTrd`，说明至少一部分不是单纯 UI ghost，而是交易所侧可能仍存活的真实层。

### 2.4 10:14 收盘/暂停后的状态

10:14:30 日志：

```text
TradingState: SessionStopped -> session_stop (OFF)
CTG::tradingStopMidDay - trading disabled
Session stop: curSec=36870 lead=30s
```

但 10:20 前后 UI/Registry 快照仍显示：

- 订单总数：17
- P.96000 BID：6 层
- C.94000 ASK：5 层
- P.94000 BID：3 层
- 最大层数：仍为 6

同时相关 OQM 计数仍为：

```text
C.94000 cancels=470
P.94000 cancels=470
P.96000 cancels=472
```

因此 `SessionStopped` 只关闭了报价使能，但没有完成交易所侧撤单对账；多层订单在收市/暂停状态下继续保留在 Registry 中，其中部分可能是柜台真实 live。

### 2.3 当前风险状态

10:03-10:06 日志连续出现：

```text
max_vega value=-14511.62 limit=10000
max_loss_per_day value=-111275 limit=-100000
```

快照显示：

- `limitsBreached=true`
- `severity≈1.39`
- vega 约 `-13.9k`
- 日亏约 `-107k ~ -111k`

10:11 后风险进一步恶化；10:11 快照显示 `severity≈2.39`、vega 约 `-14.7k`、当日估值亏损约 `-239k`。10:14 进入 SessionStopped 后不再新增报价，但 Registry 中的多层订单仍未完成撤单对账。

## 3. 多层形成机制与源码定位

### 3.1 cancelAll `sent=0` 仍标 presumed-dead 并计撤单

日志：

```text
OQM: SHFE.cu2701.C.94000 cancel ack lost after 3 retries, cancelAll sweep issued; instrument frozen
OQM: SHFE.cu2701.C.94000 cancelAll sweep issued, 2 orders presumed-dead, cancels sent 0 (day total 147)
```

源码：`OptionQuoteManager.cpp:994-1023`

当前逻辑：

```cpp
const uint32_t sent = m_cancelAll();
m_numCancel += (sent > 0) ? sent : marked;
```

问题：

- `sent=0` 表示没有实际有效撤单发出；
- 但仍按 `marked` 增加撤单计数；
- 同时把订单标记 presumed-dead；
- 既虚增撤单预算消耗，又为后续层数绕过创造条件。

### 3.2 presumed-dead TTL 删除后绕过 max_side_orders

源码：`OptionQuoteManager.cpp:935-948`

`presumed_dead_ttl_sec=10` 到期后，订单从 `m_bidOrders/m_askOrders` 删除。随后：

```cpp
activeSideCount(isBuy) == 0
```

`max_side_orders=1` 闸在 `OptionQuoteManager.cpp:465-467` 放行新单。

但旧单没有终态回报，Registry 仍显示 live；部分旧单随后仍在 SimNow 日志中出现 `UnTrd`，说明交易所侧可能仍存活。

还需要补充 `m_cancelStuck` 的状态链，否则会低估该缺陷：

1. `scanCancelTimeouts()` 在 retry 耗尽时调用 `sendCancelAll()`，然后设置：

```cpp
sendCancelAll();
m_cancelStuck = true;
```

2. 但 `sendCancelAll()` 自身末尾已经执行：

```cpp
m_cancelStuck = false;
```

3. 调用方随后又置回 `true`，所以 sweep 后短期内 `updateOrders()` 会因 stuck 抑制新单。

4. 只要任意订单终态回调到达，`onOrderStatusChange()` 会把 `m_cancelStuck` 清为 false；即使其他 swept-unknown 订单仍未收到终态，也可能解除全局冻结。

5. 10 秒 TTL 又把 presumed-dead 订单从 OQM 本地删除，`activeSideCount()` 变为 0，`max_side_orders` 放行。

因此真实绕过不是单一 TTL 条件，而是 **`m_cancelStuck` 可被任意终态提前清除 + presumed-dead TTL 删除 + Registry 无 unknown-live 状态**三者叠加。

### 3.3 buy/sell 模式下 trackOrder 同价 supersede（代码缺陷，当前多层未证明由此直接触发）

生产配置：

```yaml
enable_quote_api: false
quote_style: buy_sell
```

源码：`OptionQuoteManager.cpp:360-368`

```cpp
if (o.active && o.localid != localid &&
    std::abs(o.price - px) < 1e-6) {
    o.active = false;  // superseded
}
```

该逻辑假设同价新单会原生替换旧单，只适用于支持 quote replace 的模式。当前 buy/sell 单腿模式下，新下同价单不会自动替换旧单，因此这是一个明确的代码缺陷。

但需要修正 3.3 的归因：

- `trackOrder()` 只有在同价新单已经发出后才会把本地旧单标死；
- 在 `max_side_orders=1` 下，如果 OQM 本地仍记得同侧旧单，该闸会先阻止新单；
- 当前同价多层也可以完全由 3.1/3.2 的 `sent=0` sweep + presumed-dead TTL 删除后重新发单解释；
- 所以 `1980x2 / 2302x2` 是“同价缺陷会产生该形态”的兼容证据，不是“当前多层由该路径触发”的直接证据。

结论：该问题应作为 **P1 代码缺陷修复**；当前多层主因仍以 3.1/3.2 的 sweep/TTL/Registry 状态链为准。要精确归因，必须先把 OQM `activeSideCount/cancelPending/presumedDead` 暴露到快照或日志。

### 3.4 Registry/UI 只认终态，无法区分 live 与 ghost

源码：`HftOptionStrategy.cpp:6152-6165`

UI 订单来自 `IssuedOrderRegistry`：

```cpp
if (rec.done || rec.rejected) continue;
```

无终态即永远显示 live。当前缺少：

- presumed-dead / unknown-live 状态；
- sweep 后 ghost 标记；
- 超龄无终态灰显；
- OQM activeSideCount / cancelPending / presumedDead 对照展示。

## 4. 汇总问题清单

| 级别 | 问题 | 状态 | 证据 / 源码 |
|---|---|---|---|
| P0 | cancelAll `sent=0` 仍标 presumed-dead 并计撤单 | 已确认 | `cancels sent 0`；`OptionQuoteManager.cpp:994-1023` |
| P0 | presumed-dead TTL 后绕过 max_side_orders | 已确认 | TTL purge 后新单发出，旧单仍 UnTrd |
| P0 | `sendCancelAll()` 自身清 `m_cancelStuck`，任意终态也可能提前解冻 | 已确认 | `OptionQuoteManager.cpp:1017-1020`；调用方 `981-986` |
| P0 | SessionStopped 后仍遗留多层 live 订单 | 已确认 | 10:14 session_stop；10:20 Registry 17 笔订单 |
| P0 | Registry/UI 只认终态，ghost 与 live 不分 | 已确认 | `HftOptionStrategy.cpp:6152-6165` |
| P0 | 当前/当日 max_vega 与日亏超限 | 已确认 | RiskLimitsEx 连续日志 |
| P1 | buy/sell 模式 trackOrder 同价 supersede 为潜在层叠加路径 | 代码缺陷确认；当前多层未证明由此直接触发 | `OptionQuoteManager.cpp:360-368`；`enable_quote_api=false` |
| P1 | 撤单确认丢失导致重试/sweep 风暴 | 已确认 | 353 次 timeout、25 次 sweep |
| P1 | CancelSoft 未限频，日志风暴 | 已确认 | 23:24-09:27 共 70,178 条 |
| P1 | VegaFlow/DeltaFlow 无成交输入 | 已确认 | `ParserCTP.cpp` 只写 `total_volume`，未写 `volume` |
| P1 | intensity estimator 同样无真实成交流输入 | 已确认 | 与 alpha 共用 `tick.tradeVolume > 0` 门 |
| P1 | AtmSig 空转 | 已确认 | `OptionGrid::setAtmSig()` 无调用者 |
| P1 | FrontFutSkew 未标定且主导 alpha | 已确认 | AlphaDiag 中 `FrontFutSkew px≈alpha` |
| P1 | 重启后 alpha EMA 无 warmup/持久化 | 已确认 | 重启后 alpha 大幅跳变 |
| P2 | UI rejects 口径把零成交撤单计入 reject | 已确认 | `cancels == rejects` |
| P2 | 23:24 部署发生在铜夜盘交易时段 | 已确认 | cu 使用 `FN0100`，夜盘至 01:00 |
| P2 | 多层/OQM 状态缺少可观测字段 | 已确认 | 快照无 activeSideCount/presumedDead |

## 5. 对此前结论的复核修正

1. **通道状态**：09:26 重启后曾长时间无 `channel_ready`，09:42:41 已恢复，09:42:43 Recovery complete。
2. **QM_CLOSE 来源**：23:26 的 close 是 UI 命令 `QMODEE,202701,close`，不是源码自动触发；09:26 重启后已回到 `qmode=0`。
3. **部署时间纠错**：此前“23:24 已收盘”判断错误；cu 为 `FN0100`，23:24 仍在夜盘交易时段。
4. **E1 报价保护**：`QuoteCrossGuard=0`、`QuoteInputGuard=0`、`OQM STP=0`，当前主因不是 centered-quote 结构。
5. **风险状态**：日亏问题仍存在，并新增 max_vega 连续超限。

## 6. 建议处置

### 6.1 立即运营处置（需授权）

1. 当前已进入 SessionStopped，但 Registry 仍有 17 笔订单。需要先做柜台真实挂单对账；不要误把 Registry live 全部当成交易所 live，也不能反过来误判为已清仓。
2. 对 C.94000 / P.94000 / P.96000 做交易所侧对账和必要的人工撤单；优先处理多层组。
3. 若需恢复交易，必须先确认多层已收敛、撤单预算口径已修复，否则会继续叠加。
4. 当前 max_vega 与日亏曾超限，应评估是否进入只平仓/减仓流程。
5. 不要直接删除 OQM 撤单计数；当前计数已被 `sent=0` sweep 污染，需先定义仿真/实盘口径。

### 6.2 代码修复优先级

1. `sendCancelAll()`：
   - `sent==0` 时不得标 presumed-dead；
   - 不得按 `marked` 增加撤单计数；
   - 不得在函数内部清 `m_cancelStuck`；冻结解除只能由对账后的终态/显式 reconcile 触发。

2. presumed_dead_ttl：
   - TTL 到期不能直接让 `activeSideCount` 归零；
   - 应转入 `unknownLive`，继续阻止新层，直到对账确认。

3. trackOrder()：
   - 仅在 `enable_quote_api=true && QS_PAIRED` 且交易所确认原生替换时允许同价 supersede；
   - buy/sell 模式禁止无终态 supersede。

4. Session stop / GetFlat：
   - 状态停机路径需要独立的撤单完成度检查；
   - `canCancel()` 耗尽时不能静默把订单留在场内，应升级为 alert、冻结恢复并要求人工/交易所侧 reconcile。

5. Registry/UI：
   - 增加 `unknownLive/presumedDead/ghost` 状态；
   - 显示 OQM `activeSideCount/cancelPending/presumedDead/max_side_orders`；
   - 超龄无终态订单灰显。

6. 日志：
   - `CancelSoft` 按状态变化或时间限频。

7. 信号链：
   - ParserCTP 按合约计算增量 `volume`；
   - 实现或移除 AtmSig；
   - FrontFutSkew 降权/关闭并加 warmup；
   - 修复前建议 alpha 权重先保守化。

### 6.3 必须新增的回归测试

1. cancel ack lost → sweep sent=0 → TTL 后仍不得发新层。
2. buy/sell 模式同价 replacement 不得 supersede 旧单。
3. Registry 对 swept-unknown 订单不得显示为普通 live。
4. `sendCancelAll(sent=0)` 不得增加 `m_numCancel`，也不得解除 stuck 冻结。
5. SessionStopped / GetFlat 时若撤单预算耗尽，必须产生未完成撤单告警，不得静默返回。
6. UI 快照应能区分 confirmed-live 与 unknown-live。

## 7. 后续验证口径

- 不以 UI/registry 快照单独判断交易所真实层数；需结合 Trader 终态 CSV、CTP 挂单查询和 OQM 状态。
- 仿真环境引用报撤数据时，应区分：
  - attempted cancel（本地发送）
  - accepted cancel（柜台接受）
  - terminal cancel（终态确认）
  - zero-fill cancel（未成交撤单）
- 多层修复验收必须覆盖 SimNow 回报丢失场景，而不仅是正常回报场景。
