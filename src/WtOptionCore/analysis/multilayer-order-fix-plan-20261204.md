# 多层挂单/遗留订单修复方案与实施记录（2026-12-04）

> 关联分析：`live-multilayer-orders-review-20261204.md`
> 状态：P0 订单安全修复已实施并通过本地回归；Registry/UI 可观测性与 alpha 信号校准列为第二阶段。

## 1. 本批已实施修复

### 1.1 `sendCancelAll(sent=0)` 不再制造 ghost/虚假撤单

修复前：

- 先把本地 active 订单标为 presumed-dead；
- 再调用 contract-wide cancel；
- 若 `sent=0`，按 `marked` 增加撤单计数；
- 同时清空 order tracker、清 `m_cancelStuck`，TTL 后放行新层。

修复后：

1. 先调用 contract-wide cancel；
2. `sent==0`：
   - 不标 presumed-dead；
   - 不增加 `m_numCancel`；
   - 不清 `m_orderMarketTracker`；
   - 输出 ERROR；
3. `sent>0`：
   - 才标记本地 active 订单 presumed-dead；
   - 只按 `sent` 增加撤单计数，不再按 `marked` 兜底。

源码：`OptionQuoteManager.cpp / sendCancelAll()`。

### 1.2 presumed-dead TTL 不再放行未知挂单

修复前：TTL 后从 OQM 本地删除 presumed-dead，`activeSideCount()` 归零，`max_side_orders=1` 放行新单。

修复后：

- TTL 到期不删除 presumed-dead；
- 订单继续保留在 `activeSideCount()` 中，继续被 `max_side_orders` 阻挡；
- 继续从 missing-size 计算中排除，避免误认为已有足够挂单；
- TTL 后输出一次 `unknown-live` ERROR；
- 只有终态回调或显式 reconcile 才能清除。

源码：`OptionQuoteManager.cpp / scanCancelTimeouts()`。

### 1.3 `m_cancelStuck` 不再被单笔回报/任意状态提前解冻

修复前：

- `onOrderStatusChange()` 对任意订单回报都会清 `m_cancelStuck`；
- 一笔 `UnTrd` 回报就可能暴露其他 swept-unknown 层；
- `sendCancelAll()` 自身也先清 `m_cancelStuck`。

修复后：

- `sendCancelAll()` 不再清 `m_cancelStuck`，冻结由调用方拥有；
- 只有 `presumedDeadCount()==0` 时才允许解除 stuck；
- 未知终态只有在没有其他 presumed-dead 时才解冻；
- 单笔 `UnTrd` 不能让其他 swept id 暴露。

### 1.4 buy/sell 模式禁止同价 supersede

修复前 `trackOrder()` 在所有模式下都会把同价旧单标死。生产是：

```yaml
enable_quote_api: false
quote_style: buy_sell
```

同价新单不会原生替换旧单，导致本地层数与交易所层数分叉。

修复后：

- 只有 `enable_quote_api=true && quote_style==QS_PAIRED` 才允许同价 supersede；
- buy/sell 模式下同价旧单必须等待终态；
- `max_side_orders` 继续阻止新层。

### 1.5 SessionStopped / GetFlat 的撤单不再被日闸静默拦下

修复前 `cancel_only` 路径位于 stuck guard 之后，且 `cancelSide()` 受 `canCancel()` 限制。撤单计数到 470 后，停机路径无法撤单，订单留在场内。

修复后：

- `cancel_only` 提前于 stuck guard；
- 停机/GetFlat 使用 `ignore_daily_gate=true`，强制尝试撤掉未进入 sweep 的 active 订单；
- 首次 bypass 时输出 ERROR；
- 若仍存在 presumed-dead/unknown-live，则按 `cancel_ack_timeout_ms` 周期重发 contract-wide sweep；
- 由于 `sent=0` 修复，重发不会制造虚假撤单或 ghost。

### 1.6 CancelSoft 日志限频

修复前每轮报价都输出 soft warn，23:24 后一度累计 70k+ 条。

修复后：

- 进入 soft-cap 区间只告警一次；
- 回落到阈值以下后重新武装；
- session begin / channel ready 重置状态。

### 1.7 ParserCTP 成交量增量修复

修复前 CTP 只写：

```cpp
quote.total_volume = Volume;
```

而 `WTSTickStruct::volume` 保持 0，导致 `VegaFlow`、`DeltaFlow` 和 intensity estimator 无输入。

修复后：

- 按 instrument 记录上一笔 cumulative volume；
- 每笔 tick 计算 `volume = total_volume - last_total_volume`；
- 首笔只建立 baseline，不把全天累计量误作为单笔增量；
- login/reconnect 清空 baseline，避免跨交易日错误差值；
- 总量回落时按新交易日处理。

## 2. 回归与验证

新增/调整测试：

1. `test_sweep_sent_zero_is_safe`
   - `sendCancelAll(sent=0)` 不计撤单、不标 presumed-dead、不放行替换。
2. `test_presumed_dead_ttl_blocks_unknown_live`
   - TTL 后 presumed-dead 仍进入 `activeSideCount`，`max_side_orders=1` 阻挡；
   - 终态后才能解除 stuck。
3. `test_buy_sell_same_price_never_supersedes`
   - buy/sell 模式同价加量不得直接发第二层。
4. `test_stop_cancel_bypasses_exhausted_gate`
   - 日闸耗尽时 stop/reconcile 仍尝试撤单。
5. 更新旧 presumed-dead TTL 测试，验证不再 purge。

本地验证：

- `ctest 12/12`
- `test_replay_benchmark`
- `WtOptionCore` 与 `ParserCTP` 构建通过。

## 3. 部署方案

2026-12-04 已按本方案部署修复版：

- `libWtOptionCore.so`：`7033bd03ed823e8c3a02212efd4f33e6`
- `libParserCTP.so`：`24e8b9b692a1691bc1dd97deafe3d237`
- 备份：
  - `hft/libWtOptionCore.so.bak-20261204-multilayer`
  - `parsers/libParserCTP.so.bak-20261204-multilayer`
- 部署方式：`.new` 上传后 `mv -f` 原子替换；`pkill` 与启动分两条 SSH。

部署后观察项：

## 4. 第二阶段方案（尚未实施）

### 4.1 Registry/UI unknown-live 可观测性

- `IssuedOrderRegistry::Rec` 增加 `unknownLive`；
- OQM sweep/未知终态通过回调同步到 Registry；
- UI 订单对象增加 `unknownLive/ghost/age` 字段；
- UI 区分：
  - confirmed-live
  - presumed-dead
  - unknown-live
  - rejected
  - done
- 快照增加 OQM 维度：
  - `activeSideCount`
  - `cancelPending`
  - `presumedDead`
  - `unknownLive`
  - effective `max_side_orders`

### 4.2 撤单计数三分账

当前 OQM 只有 attempted cancel mirror。应拆分为：

- attempted cancel
- accepted/reported cancel
- terminal cancel
- rejected cancel

并对 CSV 恢复逻辑明确口径，避免 `sent=0` 或 UI zero-fill cancel 污染日闸。

### 4.3 显式 reconcile

新增 OQM/OTG reconcile 接口：

- 输入交易所侧真实挂单快照；
- 对 unknown-live 分类：
  - confirmed live
  - confirmed dead
  - still unknown
- 只有 reconcile 后才允许移除 unknown-live；
- Session begin / channel ready 自动触发一次。

### 4.4 alpha 信号第二阶段

1. **AtmSig**
   - 当前 `OptionGrid::setAtmSig()` 无生产调用者；
   - 若要启用，需要接入 Predictor 并定义单位（bps / forward shift）；
   - 修复后必须回放验证，不应直接在实盘启用。
2. **FrontFutSkew**
   - 增加 warmup：EMA 样本数/覆盖时长不足时返回 0；
   - 增加独立 clip：例如 `|contribution| <= k × cost`；
   - 评估窗口 120s → 300s 时必须同步重定标，不能只改窗口；
   - 生产建议先降权或置 0，待回放验证后再恢复。
3. **VegaFlow / DeltaFlow**
   - ParserCTP 增量 volume 修复后重新采样；
   - 检查跨合约聚合是否合理；
   - 补充每信号价格贡献回放对比。
4. **权重治理**
   - 在信号口径修复前，建议 `FrontFutSkew` 权重降为 0；
   - `AtmSig` 在实现/验证前建议置 0；
   - 权重变更属策略变更，需运营确认。

## 5. 验收标准

2026-12-04 11:14 紧急补充：ParserCTP volume 修复使 VegaFlow 真实输入进入后，AlphaDiag 暴露 `wgt_vegaflow=0.35` 会把少量/累计流放大为数万元 alpha；`ShiftClamp` 全饱和。

处置结果：

1. UI 热参 `SETPARAM,wgt_vegaflow,0` 被拒绝：`wgt_vegaflow` 不在热参白名单。
2. 已执行 UI `STOP`，11:16:10 进入 `Disabled/hotcmd_stop`。
3. 已修改生产 `config.yaml`：五个 alpha signal 全部 `enable:false`，五个 fallback alpha 权重全部 `0.0`；原配置备份为 `config.yaml.bak-20261204-alpha-emergency`。
4. 已触发 `CANCELALL`；STOP 后 Registry 仍保留 11 笔单层订单，说明部分订单可能仍为柜台 live，必须做交易所侧人工对账/撤单。
5. 后续必须在信号重标定、白名单补齐与回放验证后，才允许逐项恢复 alpha。

验收要点更新：

- `max_side_orders=1` 在回报丢失、sweep `sent=0`、TTL 到期场景下均不得产生新层。
- STOP / CANCELALL 后，Registry live 数量必须收敛；未收敛项必须触发未完成撤单告警并进入人工 reconcile。
- alpha 权重未重标定前，生产配置保持关闭；重启后不得自动恢复危险信号。
- SessionStopped / GetFlat 后不能静默遗留未撤单。
- presumed-dead TTL 后不能直接变成可报价状态。
- `CancelSoft` 日志量从 70k/日量级降到状态变化级别。
- ParserCTP tick 的 `volume` 为非负增量，且 reconnect/跨日后不产生巨大跳变。
- UI 能区分 live 与 unknown-live；运营可以据此决定人工撤单。
