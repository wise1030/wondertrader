# Alpha 多维信号设计修订方案：AtmSig / VegaFlow / DeltaFlow 分维（2026-12-04）

> 状态：设计修订稿，未实施生产变更。  
> 前置文档：
> - `alpha-fallback-vegaflow-design-review-20261204.md`
> - `multilayer-order-fix-plan-20261204.md`
>
> 本方案的目标是修正 alpha 架构：AtmSig 作为标的方向预测信号；VegaFlow 与 DeltaFlow 作为期权自身流量带来的另外维度价格调整；三者分维建模、分维标定、分维限额，不再混用。

## 1. 结论

你的理解是合理的：

```text
AtmSig = 标的/ATM forward 方向预测
       = predictor 输出的标的方向信号
       = 通过 option delta 映射为期权价格偏移
```

但项目里的 `VegaFlow` 和 `DeltaFlow` 不应被并入 `AtmSig`。

它们是不同维度的期权价格调整：

| 信号 | 信息来源 | Greek 通道 | 经济含义 | 是否 predictor |
|---|---|---|---|---|
| `AtmSig` | 标的/ATM forward 方向预测模型 | delta | 标的预期方向变动对期权 fair value 的一阶影响 | 是 |
| `VegaFlow` | 期权成交/需求带来的 vega 流 | vega / implied vol | 期权市场对某一方向的波动率需求变化 | 否 |
| `DeltaFlow` | 期权成交带来的 delta 方向流压力 | delta | 期权自身成交压力形成的短期价格/报价偏移 | 否 |

三者可以同时存在，但不能互相替代，也不能共享同一个权重/量纲/限额。

核心原则：

```text
AtmSig       = model direction forecast
VegaFlow     = option vega-demand flow
DeltaFlow    = option delta-flow pressure
```

报价中心应为：

```text
quote_center =
    base_theo
  + alpha_atmsig
  + alpha_deltaflow
  + alpha_vegaflow
  + inventory_adj
  + risk_adj
```

其中 `base_theo` 仍然来自市场波动率面；alpha 不应回写基础 theo，否则会造成 predictor / VegaFlow / 报价之间的反馈环。

---

## 2. 当前架构问题

### 2.1 所有 alpha 都被压入两个隐藏桶

当前接口本质是：

```cpp
alpha.total += vega * vega_total;
alpha.total += delta * delta_total;
```

这个结构隐藏了每个 signal 的真实单位：

- `VegaFlowSignal::getVegaAdjust()` 返回的不是 vol 点；
- `DeltaFlowSignal::getDeltaAdjust()` 返回的不是清晰的标的价格变动；
- `AtmSigSignal::getDeltaAdjust()` 虽然语义接近标的方向，但没有生产 predictor 输入；
- fallback 又会使用另一套 `m_ema_*` 状态和 `wgt_*` 权重。

结果就是：不同维度的信号在 pricer 内部被直接相加，量纲和风险预算无法独立审计。

### 2.2 fallback alpha 会干扰 signal 设计意图

当前逻辑：

```cpp
if (!m_alphaSignals.empty()) {
    // plugin path
    return;
}

// fallback hardcoded alpha
```

只要 `signals.alpha[]` 全部 disabled，`m_alphaSignals` 为空，策略会静默进入 fallback。

这违背显式配置原则：

- 运营关闭 alpha signals，语义应是 alpha off；
- 不应自动切换到 legacy alpha；
- signal factory 加载失败也不应静默 fallback。

### 2.3 VegaFlow 的量纲问题

当前：

```cpp
ve = sign * sqrt(size) * vega * maturity;
signal = EMA_sum(ve) / sqrt(mat_adjusted);
alpha += vega_target * signal;
```

这会造成 source vega × target vega 的交叉量纲，不是干净的 vol 点移位。ParserCTP volume 修复后，真实成交输入暴露出该问题：alpha 达到数万元，`ShiftClamp` 全饱和。

### 2.4 DeltaFlow 也需要独立重设计

当前：

```cpp
de = sign * sqrt(size) * delta / maturity;
signal = EMA_sum(de) * 1e-4;
alpha += delta_target * signal;
```

这与 AtmSig 同属 delta 通道，但信息来源不同。它是期权自身成交压力，不是标的方向预测。当前公式同样存在 source delta / target delta、maturity、EMA sum 的量纲混乱，需要分维重设计。

---

## 3. 新的 alpha 分维架构

### 3.1 AtmSig：标的方向预测通道

`AtmSig` 不应理解为“ATM 期权价格信号”，而应理解为：

```text
ATM / underlying / forward direction signal
```

predictor 输出：

```text
DirectionForecast {
    expected_move_bps: double;
    confidence: double;
    horizon_sec: double;
    ready: bool;
}
```

信号转换：

```text
ΔF_pred = F × expected_move_bps × 1e-4
alpha_atmsig = option_delta × ΔF_pred
```

对 call：

```text
delta > 0
标的方向向上 => call fair 上移
```

对 put：

```text
delta < 0
标的方向向上 => put fair 下移
```

该通道只表达标的方向预测，不表达期权流量压力，也不表达波动率需求。

### 3.2 VegaFlow：vega / implied vol 需求通道

`VegaFlow` 不是标的方向预测。它表达的是期权市场中某一方向的 vega 需求或隐含波动率压力。

应重构为：

```text
VegaFlowSignal 输出 Δσ_vegaflow，单位：vol 点
alpha_vegaflow = vega_target × Δσ_vegaflow
```

也就是说，signal 本身要归一化为 vol 点，而不是保留 source vega 量纲。

推荐形式：

```text
raw_flow_i = sign_i × size_i × vega_i / vega_ref(exp_i, delta_bucket_i)

EMA_flow = EMA(raw_flow_i)

vol_shift =
    clamp(
        kappa_vegaflow × EMA_flow,
        -max_vol_shift,
        +max_vol_shift
    )

alpha_vegaflow = vega_target × vol_shift
```

其中：

- `vega_ref` 是同到期/同 delta bucket 的参考 vega；
- `vega_i / vega_ref` 是无量纲相对流动性权重；
- `kappa_vegaflow` 是订单流到 vol 点的响应系数；
- `max_vol_shift` 是独立硬 cap。

这样 alpha 与 target vega 保持线性关系，而不再出现 source vega × target vega 的平方放大。

### 3.3 DeltaFlow：期权 delta 流压力通道

`DeltaFlow` 也不是 AtmSig。它是期权自身成交造成的 delta 方向流压力。

它与 AtmSig 的区别：

- AtmSig 来源于 predictor 模型；
- DeltaFlow 来源于期权市场成交流；
- 两者虽然都可能通过 option delta 映射为期权价格偏移，但信息来源、预测 horizon、统计性质完全不同。

建议重构为：

```text
raw_flow_i = sign_i × size_i × |delta_i| / delta_ref(exp_i, moneyness_i)

EMA_flow = EMA(raw_flow_i)

pressure_bps =
    clamp(
        kappa_deltaflow × EMA_flow,
        -max_pressure_bps,
        +max_pressure_bps
    )

ΔF_deltaflow = F × pressure_bps × 1e-4

alpha_deltaflow = option_delta × ΔF_deltaflow
```

这里 DeltaFlow 和 AtmSig 最终都进入 delta 通道，但它们是两个独立子通道：

```text
delta_channel_alpha =
    alpha_atmsig + alpha_deltaflow
```

两者必须分别记录、分别 cap，并且 delta 通道还要有总 cap，避免两个子通道同向叠加后把报价中心推出市场。

---

## 4. 通道边界

### 4.1 AtmSig 不是所有 alpha

AtmSig 只承载 predictor 的标的方向预测。

它不应该：

- 承载 VegaFlow；
- 承载 DeltaFlow；
- 承载库存调整；
- 承载风险调整；
- 直接改写基础 theo。

### 4.2 VegaFlow 不是标的方向信号

VegaFlow 表达的是期权市场对 vega 的需求变化。

例如：

- 大量买入 call/put 可能代表隐含波动率需求上升；
- 该信号应通过 vega 通道调整报价；
- 不应因为 vega flow 为正就直接判断标的方向向上。

### 4.3 DeltaFlow 不等于 AtmSig

DeltaFlow 和 AtmSig 都可能映射到 delta 通道，但来源不同：

- AtmSig：外部/模型方向预测；
- DeltaFlow：期权成交流压力。

即使两者短期方向一致，也应分别保留 attribution，不能合并成一个“方向 alpha”。

---

## 5. alpha 聚合公式

推荐把当前隐藏量纲的：

```cpp
alpha.total += vega * vega_total + delta * delta_total;
```

重构为显式分维：

```cpp
double alpha_underlying_direction =
    option_delta * delta_F_atmsig;

double alpha_deltaflow =
    option_delta * delta_F_deltaflow;

double alpha_vegaflow =
    option_vega * vol_shift_vegaflow;

double alpha_total =
    alpha_underlying_direction
  + alpha_deltaflow
  + alpha_vegaflow;
```

每个通道都有独立：

- raw signal；
- normalized signal；
- cap；
- contribution；
- warmup 状态；
- stale 状态；
- cap_hit 标记。

AlphaDiag 应输出：

```text
AlphaDiag <code>
  base_theo=...
  atm_pred_bps=... ΔF=... alpha=...
  deltaflow_pressure_bps=... ΔF=... alpha=...
  vegaflow_vol_shift=... alpha=...
  alpha_total=...
  cap_hit=atm|deltaflow|vegaflow|total
```

---

## 6. 独立预算与总预算

### 6.1 AtmSig cap

```text
max_atm_pred_bps = 5~10 bps
max_atm_alpha = k_atm × our_cost
```

防止 predictor 异常输出把报价中心推离市场。

### 6.2 DeltaFlow cap

```text
max_deltaflow_pressure_bps = 2~5 bps
max_deltaflow_alpha = k_df × our_cost
```

DeltaFlow 是经验流压力，不应大于成本量级。

### 6.3 VegaFlow cap

```text
max_vegaflow_vol_shift = 0.01~0.05 vol 点
max_vegaflow_alpha = k_vf × our_cost
```

VegaFlow 在重新标定前不应启用。

### 6.4 delta 通道总 cap

AtmSig 与 DeltaFlow 都进入 delta 通道，因此需要总 cap：

```text
delta_F_total =
    ΔF_atmsig + ΔF_deltaflow

delta_F_total = clamp(
    delta_F_total,
    -max_delta_channel_move,
    +max_delta_channel_move
)
```

避免两个子通道同向叠加导致报价中心过度偏移。

### 6.5 总 alpha cap

最终：

```text
alpha_total = clamp(
    alpha_atmsig
  + alpha_deltaflow
  + alpha_vegaflow,
  -max_total_alpha,
  +max_total_alpha
)
```

`max_total_alpha` 建议与 cost、市场价差、风险限额挂钩，而不是无限值。

---

## 7. fallback alpha 处理

生产路径必须移除静默 fallback。

推荐显式配置：

```yaml
alpha:
  mode: signals        # off | signals | legacy
  allow_legacy_fallback: false
  channels:
    atm_sig:
      enable: false
      predictor: underlying_direction
      max_pred_bps: 5
      max_cost_multiple: 2
    delta_flow:
      enable: false
      max_pressure_bps: 3
      max_cost_multiple: 1
    vega_flow:
      enable: false
      max_vol_shift: 0.02
      max_cost_multiple: 1
```

规则：

- `mode=off`：alpha 恒 0；
- `mode=signals`：只允许显式配置的 alpha channels；
- `mode=legacy`：才允许旧 hardcoded alpha；
- `signals.alpha[]` 全部 disabled 时，alpha 必须为 off，不得退回 fallback；
- signal 创建失败应启动失败或显式降级为 off，不得静默 fallback。

当前生产已将 alpha signals 关闭、fallback 权重置 0，并 STOP，这是临时止血；后续应直接迁移到显式 mode 架构。

---

## 8. AtmSig / predictor 集成设计

### 8.1 predictor 独立于 alpha signal

predictor 是模型层，不应写在 `alpha_adjustment()` 内部。

推荐接口：

```cpp
struct DirectionForecast {
    double expected_move_bps = 0.0;
    double confidence = 0.0;
    double horizon_sec = 0.0;
    bool ready = false;
    bool stale = true;
};

class DirectionPredictor {
public:
    virtual ~DirectionPredictor() = default;
    virtual DirectionForecast forecast() const = 0;
};
```

配置：

```yaml
predictor:
  underlying_direction:
    type: ema_slope       # 后续可替换 ml / garch / flow model
    horizon_sec: 30
    warmup_sec: 300
    min_samples: 50
```

### 8.2 AtmSigSignal 只消费 forecast

```cpp
class AtmSigSignal : public IAlphaSignal {
public:
    double getUnderlyingMove(const OptionData* od,
                             const SignalContext& ctx) const override;
};
```

内部逻辑：

```cpp
if (!ready || stale || confidence < min_confidence)
    return 0;

double bps = clamp(
    forecast.expected_move_bps,
    -max_pred_bps,
    +max_pred_bps
);

return F * bps * 1e-4;
```

pricer 再乘 option delta。

### 8.3 防止反馈环

predictor 不得使用 alpha-adjusted quote center 作为特征。

应使用：

- 标的行情；
- forward/basis；
- 外部订单流；
- 公开成交；
- 基础 theo 或市场 mid。

不使用：

- alpha-adjusted quote center；
- 自家挂单；
- 自家成交，除非显式过滤并证明无反馈。

---

## 9. 实施阶段

### P0：已完成

- `sendCancelAll(sent=0)` 修复；
- presumed-dead TTL 不再放行；
- buy/sell 同价 supersede 修复；
- stop 路径撤单 bypass；
- ParserCTP volume 增量修复；
- alpha 紧急 STOP 与配置关闭。

### P1：alpha 架构重构

1. 删除生产 fallback alpha；
2. 引入显式 `alpha.mode`；
3. signal 按通道拆分；
4. AtmSig 接入 DirectionPredictor；
5. AlphaDiag 按通道输出；
6. 每通道独立 cap。

### P2：VegaFlow / DeltaFlow 重设计

1. VegaFlow 输出 vol 点；
2. DeltaFlow 输出 underlying-equivalent pressure；
3. 各自独立 warmup、cap、stale 判断；
4. delta 通道增加总 cap；
5. 回放对比 alpha on/off。

### P3：AtmSig predictor 启用

1. predictor 离线验证；
2. 小 cap 灰度；
3. 只启用 AtmSig；
4. 观察成交/markout/库存；
5. 再评估 DeltaFlow / VegaFlow。

---

## 10. 验证要求

### 10.1 单元测试

AtmSig：

- call/put 方向符号正确；
- alpha 与 delta 线性；
- bps cap 生效；
- predictor stale/warmup 时 alpha=0；
- 不修改基础 theo。

DeltaFlow：

- 与 AtmSig 状态隔离；
- cap 生效；
- 不应退化为 AtmSig；
- source delta / target delta 不再产生平方放大。

VegaFlow：

- alpha 与 target vega 线性；
- 不再出现 source vega × target vega；
- vol shift cap 生效；
- warmup/stale 时 alpha=0。

fallback：

- `signals.alpha[]` 全 disabled 时，alpha=0；
- 不进入 legacy fallback；
- legacy 必须显式开启。

### 10.2 回放验证

分别测试：

```text
alpha off
AtmSig only
DeltaFlow only
VegaFlow only
AtmSig + DeltaFlow
AtmSig + DeltaFlow + VegaFlow
```

观察：

- alpha contribution 分布；
- alpha / cost 分布；
- quote center 偏离 theo/market mid；
- 成交率；
- 成交后短周期 markout；
- 逆向选择；
- 库存变化；
- delta / vega 回归速度；
- 撤改单频率。

---

## 11. 上线策略

当前生产 alpha 已关闭，不应直接恢复全量 alpha。

推荐灰度顺序：

1. `alpha.mode=off`；
2. 只启用 AtmSig，且 cap 很小；
3. AtmSig 指标稳定后，评估 DeltaFlow；
4. DeltaFlow 单独灰度；
5. VegaFlow 完成量纲重设计和回放后，单独灰度；
6. 任何通道异常，可单独关闭该通道。

每个通道都应有独立 kill switch：

```yaml
alpha:
  channels:
    atm_sig:
      enable: false
    delta_flow:
      enable: false
    vega_flow:
      enable: false
```

---

## 12. 最终设计判断

AtmSig + predictor + option delta 的方向 fair value 逻辑是合理的：

```text
directional_fair = theo + option_delta × predicted_underlying_move
```

但它只是 alpha 的一个维度。

VegaFlow 和 DeltaFlow 是期权自身流量带来的另外维度价格调整：

```text
VegaFlow  -> implied vol / vega channel
DeltaFlow -> delta flow pressure channel
AtmSig    -> underlying direction channel
```

三者应分维建模、分维标定、分维限额、分维观测。

不应：

- 把 VegaFlow 当作标的方向预测；
- 把 DeltaFlow 当作 AtmSig 的替代；
- 把三个信号混入同一个无单位 `alpha.total`；
- 让 fallback 静默接管 alpha；
- 让某个信号异常把报价中心推出市场。

---

## 13. 实施记录（2026-12-04，P1+P2 代码落地）

> 本节为实施快照。P3（AtmSig predictor 生产接入）与回放标定仍未完成，
> 信号在此之前应保持 `enable: false`。

### 13.1 已实施内容

**P1 — 显式 alpha mode（fallback 隔离）**

| 项 | 实现 |
|---|---|
| `alpha.mode` | 新增 `Signals/AlphaMode.h`：`Off/Signals/Legacy` + `parseAlphaMode/resolveAlphaMode` |
| 配置解析 | `setupPricer()` 读取 `alpha.mode`；auto 规则：存在 `signals.alpha` 段（即使全部 disabled）→ `signals`；完全没有该段 → `legacy` + WARN 提示显式配置 |
| 拒绝静默 fallback | `alpha_adjustment()` 在 `signals` 模式下空信号集恒输出 alpha=0；只有 `legacy` 才走 hardcoded 路径 |
| 配置冲突告警 | `legacy` + `signals.alpha` 段同时存在 → 启动 WARN |
| signal 加载失败 | `setupSignals()` ERROR + `signals.strict`（默认 true）→ 清空信号集并 `forceAlphaOff()`，显式降级为 off |
| fallback 权重热更收口 | `applyHotParams()` 仅在 `effectiveAlphaMode()==Legacy` 时调用 `setAlphaWeights()`；否则单次 INFO 日志说明跳过 |
| 注释对齐 | `buildParamRegistry()` 注释更新：alpha 权重不进面板、signals 模式下 fallback 权重为死配置 |

**P2 — 分维重设计（量纲 + warmup + cap）**

| 信号 | 输出单位 | 新公式 | 默认保护 |
|---|---|---|---|
| VegaFlow | vol 点（Δσ） | `raw = sign×size×(vega_i/vega_ref)`（无量纲，vega_ref=当月 ATM vega，缺失时回退自身 vega）；`EMA mean → kappa×flow → clamp`；`alpha = vega_target × Δσ` | `kappa=0.001`，`max_vol_shift=0.02`，`min_samples=20`，`warmup_sec=300` |
| DeltaFlow | 标的 ΔF（价格单位） | `raw = sign×size×(|delta_i|/0.5)`；`EMA mean → kappa×flow → clamp(bps)`；`ΔF = F×bps×1e-4`；`alpha = delta_target × ΔF` | `kappa=0.5`，`max_pressure_bps=5`，`delta_ref=0.5`，同 warmup |
| AtmSig | 标的 ΔF | `clamp(grid.atmSig_bps, ±max_pred_bps) → ΔF = F×bps×1e-4` | `max_pred_bps=10` |
| RollEma | 标的价格单位 | 原公式 + `max_underlying_move`（默认 10）+ warmup | 同上 |
| FrontFutSkew | legacy 量纲（有界） | 原公式 + `max_skew_bps`（默认 2）+ warmup | 同上 |
| FrontAtmvFlow | vol 点（有界） | 原公式 + `max_vol_pts`（默认 1）+ warmup | 同上 |

`EMAFilter` 新增 `getCount()/getSpanSec()`（`m_firstTv`），支撑 warmup 判定；
共享门控 `alphaEmaReady()` 要求 isOK + 最小样本数 + 最小覆盖时间跨度。

**通道兜底 cap（pricer 层）**

`alpha_adjustment()` signals 模式下对通道价格贡献做对称 clamp：

```text
alpha_vega_px  = clamp(vega × Σw·Δσ_i, ±alpha_cap_vega_price)
alpha_delta_px = clamp(delta × Σw·ΔF_i, ±alpha_cap_delta_price)
alpha_total    = clamp(α_vega + α_delta, ±alpha_cap_total_price)
```

配置：`alpha.caps.vega_max_price / delta_max_price / total_max_price`（0=关闭，
默认关闭；信号内部 cap 是第一道防线，通道 cap 是兜底）。
AlphaDiag 升级为 `mode=signals alpha=… (vega_px=… delta_px=…) | capsHit(...)`。

**接口/派发**

`ISignal::onTradeTick` 新增 5 参重载（带 `SignalContext`，默认委托 4 参）；
策略派发点传入 `{time, underlyingPrice, grid}`，VegaFlow/DeltaFlow 用 ATM vega
做流量归一化，消除 source-vega 量纲泄漏。

### 13.2 测试

新增 `tests/test_alpha_architecture.cpp`（ctest `test_alpha_architecture`）：

1. AlphaMode 解析与 auto 规则；
2. EMAFilter count/span；
3. VegaFlow：warmup 前输出 0；有界（clamp）；方向符号；**量纲无关性**（vega×1000 的合约同 prints 输出相同 vol shift，证明无 source-vega 泄漏）；中价成交跳过；
4. DeltaFlow：warmup、有界 ΔF、方向符号、无 forward 时输出 0；
5. AtmSig：bps clamp、无 forward 输出 0；
6. Pricer 模式隔离（核心回归）：
   - signals 模式 + 空信号集 + 非零 legacy wgt_* → alpha==0（12-04 陷阱回归）；
   - signals 模式只吃 plugin 信号；
   - legacy 模式忽略 plugin 信号；
   - `forceAlphaOff` 硬清零；
   - 通道 cap 正负对称 clamp。

结果：`ctest 13/13 passed`（原 12 + 新 1），`test_replay_benchmark` 正常。

### 13.3 部署语义说明

- 当前生产 `config.yaml`（五信号 `enable:false` + 顶层 `wgt_*`=0）在新架构下
  自动解析为 `signals` 模式（存在 signals.alpha 段）→ alpha 恒 0，与紧急止血
  后的数值行为一致，且不再依赖"两处都清零"的脆弱条件。
- 老式回测配置（无 signals 段、仅顶层 `wgt_*`）→ auto 解析为 `legacy`，行为
  不变，但启动时有显式 WARN。
- 信号重新启用前必须完成：kappa/权重按新量纲回放标定 + §10 回放指标验证；
  默认 warmup（300s/20 samples）在短周期回放中需要显式调小或置 0。

### 13.4 P3 实施记录（2026-12-04，DirectionPredictor 模型层）

**接口**（`Signals/DirectionPredictor.h`）

```cpp
struct DirectionForecast {
    double expected_move_bps;   // 有界 bps 预测
    double confidence;          // 0..1 趋势效率
    double horizon_sec;         // 有效期
    bool   ready;               // warmup 完成 + 数据新鲜
};
class DirectionPredictor { onUnderlyingTick(nowSec, price); forecast(nowSec); };
DirectionPredictorPtr createDirectionPredictor(type);   // "ema_slope"
```

**首个模型 `ema_slope`**（`Signals/DirectionPredictor.cpp`）

- `drift = (EMA_fast − EMA_slow)/EMA_slow × 1e4`（bps），经 `EMA(HL=fast_sec)` 平滑；
- confidence 采用**趋势效率比** `|EMA(drift)| / EMA(|drift|)`：持续趋势 →≈1，
  零均值噪声 →≈0。
  - 设计教训：最初用 `|drift − EMA(drift)|`（MAD）做噪声尺度，该量在持续
    趋势中是恒正的滞后偏差，会把干净趋势的 confidence 系统性压在 ~0.5，
    回归测试（趋势反转场景）暴露后改为效率比；
- `min_signal_bps` 幅度门控：安静市场中微小 drift 无论比率多高都输出 0；
- warmup（`min_samples=50`、`warmup_sec=300`）+ staleness（`stale_sec=10`
  无底层 tick → ready=false → 输出 0）+ `max_abs_bps` 硬界（默认 5）；
- 反反馈（§8.3）：只吃**全局底层**价格（代码 == `_underlyingCode` 的 tick），
  不碰期权 theo / quote center / 自家挂成交。

**forecast 槽位与消费链**

```text
strategy(仅全局底层 tick) → predictor.onUnderlyingTick → forecast()
  → OptionGrid::setAtmSigForecast(bps, issuedAt, horizon)   [带时效槽位]
  → AtmSigSignal::getDeltaAdjust 读 getAtmSigForecast(ctx.time)
  → clamp ±max_pred_bps → ΔF = F×bps×1e-4 → pricer × option delta
```

- 槽位独立时效：`now − issuedAt > horizon`（含跨日回绕处理）→ 读出恒 0，
  喂价停摆时方向 alpha 自动消失；每次 tick 都重发布（含 0），双保险；
- 无 predictor / `enable:false` → 槽位恒空 → AtmSig 输出 0，与 P3 前
  生产行为一致；
- 发布侧每 30s 限频 INFO（`DirPredictor: bps= conf= ready= horizon=`），
  接口提供 `diagSignalBps()/diagNoiseBps()` 供 AlphaDiag/运维扩展。

**配置**

```yaml
predictor:
  underlying_direction:
    enable: false        # 默认关闭；回放验证达标后才开启
    type: ema_slope
    params:
      fast_sec: 20          # slow = 4x fast
      warmup_sec: 300
      min_samples: 50
      max_abs_bps: 5
      min_confidence: 0.6
      min_signal_bps: 1.0
      noise_floor_bps: 1.0
      stale_sec: 10
      horizon_sec: 30
```

**测试**（并入 `test_alpha_architecture`）

- forecast 槽位：有效期边界（horizon 含端点）、过期归零、跨日回绕；
- AtmSig 消费链：空槽位 0、clamp、无 forward 0；
- ema_slope：warmup 前不 ready、上行/下行趋势符号正确且有界、趋势反转后
  confidence 恢复、停摆 staleness 归零、锯齿噪声被效率比+幅度门控归零；
- 全量 ctest 13/13 通过，replay benchmark 正常。

### 13.5 遗留（未实施，后续阶段）

- P3 上线前置：ema_slope 参数回放标定（§10 指标）→ 小 cap 灰度（只启
  AtmSig，`max_abs_bps` 从 1-2bps 起步）→ 观察 markout/库存后再放大；
- 更多 predictor 类型（ml / garch / flow model）按需注册到
  `createDirectionPredictor`；
- `AlphaUnit` 显式单位枚举（替代 getVegaAdjust/getDeltaAdjust 双通道约定）；
- alpha 与 risk shift 的预算分离审计；
- 信号级回放标定与灰度上线（§10/§11）。
