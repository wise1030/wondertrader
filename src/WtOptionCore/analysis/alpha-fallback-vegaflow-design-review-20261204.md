# Fallback alpha 与 VegaFlow 量纲设计复核（2026-12-04）

> **部署记录（2026-12-04 14:33）**：P1+P2+P3（alpha 显式架构 + 信号分维 + DirectionPredictor 层）
> 已部署生产 WtRunnerOption：
> - `libWtOptionCore.so` md5 = `0a4af5f14a54ecc7c4ca90be968fb82c`
>   （commit `8890a70c`；旧版 `7033bd03…` 备份为 `libWtOptionCore.so.bak-20261204-alpha-arch`）
> - 启动日志确认：`Alpha mode: signals (caps price vega=0 delta=0 total=0)`、
>   `signals.alpha present but no signal enabled/loaded — alpha is OFF`、
>   `No predictor.underlying_direction config — AtmSig forecast slot stays empty`
> - 部署后验证（14:45）：新 AlphaDiag 格式生效且 alpha 恒 0
>   （`AlphaDiag SHFE.cu2703.P.102000 mode=signals alpha=0 (vega_px=0 delta_px=-0)`，
>   对比事故期 11:15 的 `alpha=13005` 无界格式）；14:41:20 通道 ready → Normal，
>   14:45 四个月份 curvesReady 全部确认，报价恢复（4 个合约挂单，Registry 5 笔，
>   全部为本轮新报价）。重启前遗留 5 笔订单已由旧进程 CANCELALL 清理，无孤儿单。
> - 生产 config 未再改动（维持 12-04 紧急止血版：五信号 enable:false + wgt_*=0），
>   新架构下解析为 signals 模式 → alpha 恒 0；重启后恢复报价（用户确认盘中部署）。
> - 注：SimNow 交易通道 ready 固有延迟 ~15 分钟（09:26→09:42、10:52→11:07 同模式），
>   属环境行为，与本次部署无关。

> 结论：当前 alpha 存在**三条语义混用的路径**：signal plugin、fallback hardcoded alpha、sync_param/hot-update fallback weights。  
> 生产策略不应保留“静默 fallback alpha”。VegaFlow 的初始量纲也不是干净的 vol-shift 设计；ParserCTP volume 修复后暴露的数万元 alpha 是量纲/标定问题，不是单纯热更问题。

## 1. 当前代码事实

### 1.1 signal plugin 路径

`CompositeOptionPricer::alpha_adjustment()`：

```cpp
if (!m_alphaSignals.empty()) {
    vega_total  += sig->getVegaAdjust(...) * w;
    delta_total += sig->getDeltaAdjust(...) * w;

    alpha.total += vega * vega_total + delta * delta_total;
    return;
}
```

只要 `m_alphaSignals` 非空，fallback 不参与。

### 1.2 fallback hardcoded 路径

若 `m_alphaSignals.empty()`，进入 fallback：

```cpp
vfl = m_ema_vegaflow.getSum() / sqrt(mat_adjusted);
...
alpha.vega_total =
    vfl * wgt_vegaflow
  + frontfut_skew * wgt_frontfut_skew
  + frontatmv_flow * wgt_frontatmv_flow;

alpha.total += vega * alpha.vega_total;
```

delta 侧类似：

```cpp
delta_total =
    rollema * wgt_rollema
  + deltaflow * wgt_deltaflow * 1e-4
  + atmsig * wgt_atmsig;

alpha.total += delta * delta_total;
```

### 1.3 当前项目 fallback EMA 的真实状态

当前代码中：

- `m_ema_vegaflow.setWindow(...)` 存在；
- `m_ema_vegaflow.getSum()` 被 fallback 读取；
- 但没有找到当前项目对 `m_ema_vegaflow.update(...)` 的生产调用。

也就是说，当前 fallback 的 VegaFlow 实际上是死数据路径；如果 signals 全关并落入 fallback，VegaFlow 仍不会产生有效信号。fallback 里真正可能有值的是 frontfut skew、front ATM vol flow、roll EMA 等由 batch 更新的成员。

### 1.4 权重配置有三套语义

1. `signals.alpha[].params.weight`
   - 只作用于已加载的 signal plugin；
   - 启动时由 `setupSignals()` 读取；
   - 当前设计下不应热更。

2. top-level `wgt_vegaflow` 等
   - 进入 `CompositeOptionPricerConfig`；
   - 只影响 fallback alpha；
   - `applyHotParams()` 仍会通过 `setAlphaWeights()` 热应用到 fallback。

3. `_hot.wgt_* / sync_param`
   - 可从外部同步参数播种；
   - `applyHotParams()` 会读取并写回 fallback 权重。

但 UI `SETPARAM,wgt_vegaflow,...` 会被拒绝，因为 `buildParamRegistry()` 明确没有注册 alpha 权重。这里存在三处矛盾：

- `hooks.setHotParam` 注释说 whitelist 包含 5 个 alpha weights；
- `buildParamRegistry()` 注释说 alpha weights intentionally NOT hot；
- `applyHotParams()` 仍热更新 fallback alpha weights。

## 2. fallback alpha 是否应该存在？

### 结论

**生产路径不应保留静默 fallback alpha。**

理由：

1. **语义歧义**
   - `signals.alpha[]` 全部 `enable:false` 后，`setupSignals()` 会得到空 vector；
   - `m_alphaSignals.empty()` 为 true；
   -策略会静默落入 fallback；
   - 运营以为“alpha 关闭”，实际上只是“plugin alpha 关闭”，legacy alpha 可能仍在。

2. **配置双轨**
   - signal weights 与 fallback weights 是不同变量；
   - 修改 `signals.alpha[].params.weight` 不影响 fallback；
   - 修改 top-level `wgt_*` 不影响 signal plugin；
   - 两者都叫 alpha weight，极易误操作。

3. **部分加载风险**
   - 若 signal factory 创建失败或配置写错，`m_alphaSignals` 可能为空或缺失某路信号；
   - 当前逻辑可能退回 fallback，掩盖配置错误。

4. **状态双轨**
   - signal plugin 有自己的 EMA；
   - fallback 有自己的 `m_ema_vegaflow/m_ema_deltaflow`；
   - 两者状态、窗口、更新来源不一致。

5. **源项目兼容性不应等于生产默认**
   - quantbox 原实现只有 hardcoded alpha；
   - 当前项目已引入 signal plugin；
   - legacy fallback 只能作为显式兼容/回测对照模式，不应作为生产默认。

## 3. VegaFlow 当前量纲是否正确？

### 结论

**不正确，至少不是干净的 vol-shift 量纲。**

当前单笔成交累积：

```cpp
ve = sign * sqrt(size) * vega * maturity;
```

目标合约 alpha：

```cpp
alpha += vega_target * weighted_vegaflow_signal;
```

其中：

```cpp
signal = EMA_sum(ve_i) / sqrt(mat_adjusted_target);
```

### 量纲问题

设：

- `vega` 单位是 `元 / vol点`；
- `size` 单位是手；
- `maturity` 单位是年。

单笔 `ve_i` 的量纲近似为：

```text
元/vol点 × sqrt(手) × 年
```

EMA 是衰减累加和，不是均值，因此还隐含“有效事件数”量级。之后又乘目标合约 vega：

```text
alpha ≈ vega_target × Σ(source_vega_i × sqrt(size_i) × maturity_i)
```

这会产生 **source vega × target vega** 的交叉乘积，而不是价格量纲。它不是：

```text
目标 vega × 隐含 vol 点移位
```

这种干净形式。

### 观察到的生产现象

ParserCTP volume 修复后，VegaFlow 真实输入进入：

```text
AlphaDiag ... VegaFlow px=72699 ... alpha=72647
```

多个合约 alpha 达到数万元级，而同期 cost 通常只有十几元。虽然 ②b clamp 阻止了价差爆炸，但报价中心被持续推到 ±cost 边界，等于 alpha 完全饱和，失去连续定价意义。

### 其他设计问题

1. **EMA 用 `getSum()` 而非 `getMean()`**
   - 窗口从 120s 改到 300s 不只是“更平滑”；
   - 在相同事件强度下，稳态累计和大约会放大 `300/120=2.5` 倍；
   - 窗口和权重必须联合标定。

2. **source vega 与 target vega 混用**
   - 一笔成交发生在某个 source option 上；
   - 但信号最终乘上目标 option 的 vega；
   - 深虚/浅虚成交会对全链不同 vega 合约产生不成比例影响。

3. **maturity 出现两次**
   - source 成交时有 `maturity_source`；
   - target 读取时又有 `mat_adjusted_target`；
   - 跨到期月语义不清晰。

4. **`sqrt(size)` 缺乏经济解释**
   - 如果想表达订单流冲击，通常应研究 `size`、`size²`、notional 或相对 ADV；
   - `sqrt(size)` 是经验压缩，不应被伪装成量纲正确的 vol shift。

5. **成交价 vs 自家 theo 判方向**
   - `theo` 被 clamp 到当前盘口内；
   - 自己报价/成交可能反馈进信号；
   - 未排除自家成交。

6. **无 warmup**
   - EMA 第一笔 update 后 `isOK=true`；
   - 重启后少量成交即可产生大信号；
   - 没有 minimum samples / covered duration。

## 4. VegaFlow 权重是否应该热更新？

### 结论

**常规调参不应热更。**

理由：

- alpha 权重是策略参数，不是运营风控开关；
- 热更会破坏回放/实盘一致性；
- 权重变化会立刻改变报价中心，缺少回放验证时风险高；
- 当前热更通道还有语义混乱：UI SETPARAM 拒绝，但 sync_param/applyHotParams 仍能改 fallback 权重。

### 但需要一个独立的 kill switch

建议新增显式开关：

```yaml
alpha:
  mode: off        # off | signals | legacy
```

或：

```yaml
alpha:
  enabled: false
  allow_legacy_fallback: false
```

这个开关用于紧急停止 alpha，而不是日常调参。它应有：

- UI/命令入口；
- 审计；
- 状态回显；
- 明确的 `OFF/ON` 状态。

## 5. 初始量纲的正确设计方向

### 方案 A：显式 vol-shift 模型

把信号目标定义为“订单流隐含的 vol 点移位”：

```text
Δσ = κ × normalized_order_flow
```

然后：

```text
alpha_price = vega_target × Δσ
```

要求：

- `Δσ` 单位是 vol 点；
- `κ` 通过历史成交冲击/IV 变化回归得到；
- 不直接使用 source vega 作为流量权重，除非有明确模型依据；
- 对 `Δσ` 设独立 cap，例如 ±0.05 vol 点。

### 方案 B：有界 z-score 模型

先构造标准化订单流：

```text
z = signed_flow_ema / robust_sigma
```

再映射到有界 vol shift：

```text
Δσ = max_vol_shift * tanh(z)
alpha = vega_target * Δσ
```

优点：

- 无量纲 z；
- 天然有界；
- 重启/窗口变化影响可控；
- 不需要把 EMA sum 的绝对量级直接暴露给报价。

### 方案 C：显式价格 alpha 模型

如果暂时无法标定 vol 冲击系数，就不要宣称 vol 语义，直接做价格 alpha：

```text
normalized_flow = flow / reference_flow
alpha = alpha_max * clamp(normalized_flow, -1, 1)
```

优点：

- 单位就是元；
- 权重和 cap 语义清楚；
- 适合作为短期保守替代。

缺点：

- 需要标的/合约参考流量定义；
- 仍然是启发式，不等于波动率预测。

## 6. 推荐架构修复

### 6.1 显式 alpha mode

```yaml
alpha:
  mode: off          # off | signals | legacy
  allow_legacy_fallback: false
  signals:
    - type: VegaFlow
      enable: false
      params:
        window_sec: 300
        warmup_sec: 300
        min_samples: 20
        vol_shift_cap: 0.05
        weight: 1.0
```

规则：

- `mode=off`：alpha 恒 0；
- `mode=signals`：只允许 plugin；
- `mode=legacy`：才允许 hardcoded fallback；
- `signals` section 存在但全部 disabled 时，必须是 off，不得 fallback；
- signal factory 失败应启动失败或显式降级为 off，不得静默 fallback。

### 6.2 移除生产 fallback 权重热应用

删除或禁用：

```cpp
_compositePricer->setAlphaWeights(...)
```

对生产 signals 模式的作用。

如果保留 legacy 模式，则只在 `alpha.mode=legacy` 下应用。

### 6.3 signal 输出单位显式化

接口建议拆分：

```cpp
enum class AlphaUnit {
    Price,
    VolPoints,
    Underlying,
};

struct AlphaContribution {
    double value;
    AlphaUnit unit;
};
```

Composite 只接受能显式转换成价格贡献的信号：

```text
VolPoints -> target vega * value
Underlying -> target delta * value
Price -> value
```

拒绝无单位 double。

### 6.4 warmup 与状态

每个信号增加：

```yaml
warmup_sec: 300
min_samples: 20
```

未完成 warmup 时输出 0，并在 AlphaDiag 标记：

```text
state=warmup samples=7/20 covered=41/300
```

### 6.5 alpha 总量 cap

无论 signal 如何设计，最终 shift 应有独立 cap：

```text
alpha_cap = min(
    k_cost × our_cost,
    k_vega × target_vega,
    k_theo × theo
)
```

且 alpha 与 adj/ddAdj 的风险预算应分开，不能让 alpha 静默抵消风控移位。

## 7. 测试要求

### 7.1 单元测试

1. signal 输出单位测试：
   - VegaFlow 在定义输入下输出 vol 点或显式价格；
   - target vega 线性性测试；
   - maturity 缩放测试。

2. EMA 语义测试：
   - `getSum()` 在恒定事件流下随 half-life 放大；
   - `getMean()` 不应随事件数线性放大；
   - warmup 未完成时输出 0。

3. fallback 隔离测试：
   - `signals` section 存在但全 disabled，fallback 不生效；
   - `alpha.mode=off` 时 alpha 恒 0；
   - `legacy` 必须显式开启。

4. cap 测试：
   - alpha 超过 cap 后不得影响价差宽度，只移动中心；
   - alpha 与 risk shift 异号时不得互相抵消预算。

### 7.2 回放验证

至少对比：

- alpha off；
- 当前 VegaFlow；
- vol-shift normalized VegaFlow；
- z-score bounded VegaFlow。

指标：

- alpha 分布；
- alpha / cost 分布；
- 报价中心偏离市场；
- 成交率；
- 成交后短周期 markout；
- 库存与 vega 回归速度；
- 撤改单频率。

## 8. 当前生产状态

2026-12-04 紧急处置后：

- 五个 signal plugin 已 `enable:false`；
- fallback `wgt_*` 已全部置 0；
- 策略已 `STOP`，处于 `Disabled/hotcmd_stop`；
- 仍有部分订单需要人工对账。

因此当前 alpha 数值应为 0；但这依赖“signals 关闭 + fallback 权重=0”两个条件同时成立，属于临时止血，不是稳健设计。
