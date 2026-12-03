# 报价价差与 alpha 移位设计优化方案（②a / ②c）

> 日期：2026-12-03 ｜ 状态：设计方案（待评审）
> 源项目参照：`/mnt/d/gf_pc/WonderTrader/quantbox/quantbox/strategy/optioncore/CompositeOptionPricer.{cc,h}`
> 现版：`wondertrader/src/WtOptionCore/CompositeOptionPricer.cpp`
> 前置：②b 止血（shift 钳制）已上线（`d3ff5779`），本文是 ②a/②c 的根治设计。

## 1. 背景与问题

生产 SpreadDiag（2026-12-03 14:47，94000C）实证：

```
theo=2463.4  vega=93.97  cost=15.17  alpha=-353.70  adj=-15.97  ddAdj=-3.13
widen=2.00   bidSprd=387.97  askSprd=0.00  mktSprd=32.0
```

- 价差 388（市场 32，12 倍），且随 alpha 大幅摆动、单边歪斜（bid 远低于 theo、ask 贴 theo）。
- 分量中 **cost/adj/ddAdj 正常**（15/16/3），**alpha=-353.70 是唯一异常**（成本的 23 倍）。
- 用户疑似 "cost/adj/shift 量纲有问题"——经源码+源项目对照，**cost 量纲正确**（`vega×atmvolsprd`=94×0.15≈14），**问题集中在 alpha 信号路径与价差构造（地板效应）**。

## 2. 源项目对照（仅参考）

逐项比对源项目 `CompositeOptionPricer.cc` 与现版，**核心逻辑逐字一致**：

| 维度 | 源项目 quantbox | 现版 WtOptionCore | 结论 |
|---|---|---|---|
| vegaflow 累积 | `ve = sign×√size×vega×maturity`（:615，注释 "magic"） | VegaFlowSignal 完全相同 | 一致 |
| alpha 公式 | `total += vega×vega_total + delta×delta_total`（:2346/:2364） | 完全相同 | 一致 |
| vega 单位 | `bc.vega()/100`（per vol point，CommPricer.cc:734） | `bc.vega()/100`（OptionPricer2.cpp:897） | 一致 |
| cost 公式 | `√(δ²fwd²+vega²atmvol²+2δ·fwd·vega·atmvol·corr)/2 + fees`（:1220） | 完全相同 | 一致 |
| 价差地板 | `max(0, bid_spread−alpha−adj)` / `max(0, ask_spread+alpha+adj)`（:1290） | 完全相同 | 一致 |
| **alpha 权重默认值** | **全 0.0**（CompositeOptionPricerParams.xml:74-80） | struct 默认 0.0，**但 config.yaml signals.alpha 显式启用 0.35/0.25/0.2/0.15/0.05** | **关键差异** |
| vegaflow_window | 300s | 120s | 现版更敏感 |
| teenie | 注释停用 | 生产 `enable_teenie_pricing: true` | 现版启用 |

**核心结论**：现版是源项目的忠实移植，alpha 结构、cost、地板、vega 单位全部一致。
**唯一本质差异**：源项目生产环境 alpha 权重全 0（信号关闭，价差=2×cost 成本驱动），
现版通过 signals.alpha 启用了信号（0.35/0.25/…），才产生大 alpha。

**地板效应是源项目固有设计**：`max(0, ask_spread+alpha+adj)` 在 `|alpha|>cost` 时
把一侧地板到 0、另一侧放大。源项目因 alpha 默认关闭而从不触发；现版启用信号后触发。

**teenie cap 救不了宽价差**：`teenieCapPrice` 只限制"过于激进"
（bid ≤ mktBid+1tick、ask ≥ mktAsk−1tick），**不限制"过于被动"**（远离市场的
宽价差不被截断）。所以 alpha 把报价中心推远后，teenie 不会把它拉回来。

## 3. 根因分析

宽价差 = **alpha 量纲放大** + **地板效应** 叠加：

1. **alpha 量纲放大（②a）**：`alpha = vega_quoted × vegaflow`，其中 vegaflow 是
   "vega 流"（`sign×√size×vega×maturity`，vega 量纲）。vega_quoted（~94/vol点）
   再乘一次 → **vega² 放大**。一个 -3.76 的加权信号被放大成 -353 元。且高 vega
   期权被二次放大（vega² 而非 vega 线性），量纲不纯（源项目注释自承 "magic"）。
2. **地板效应（②c）**：`ask_spread = max(0, cost+alpha)` 在 alpha 很负时地板到 0，
   `bid_spread = cost−alpha` 放大到 388。报价中心没有跟随移位后的公允价
   （theo+alpha），而是被地板锚在 theo，导致价差爆炸且单边歪斜。

## 4. ②c 设计方案：移位公允价中心（shifted-mid centering）

### 4.1 现状（源项目继承，有地板病理）

```
bid_spread = max(0, our_cost − shift)     // shift = alpha + adj + ddAdj
ask_spread = max(0, our_cost + shift)
bid = theo − bid_spread ;  ask = theo + ask_spread
```

|shift|>our_cost 时一侧地板、一侧爆炸，价差 ≠ 2×our_cost。

### 4.2 目标结构（去地板，报价中心跟随移位公允价）

```
mid_shifted = theo + shift               // shift = alpha + adj + ddAdj
bid = mid_shifted − our_cost
ask = mid_shifted + our_cost
```

性质：
- **价差恒为 2×our_cost**（成本驱动，与市场可比），与 shift 大小无关。
- shift 只移动报价中心（mid = theo+shift），alpha 大只会把报价推远（被动），
  不会把价差撑爆。
- bid < ask 恒成立（our_cost>0），不会交叉；ask 可低于 theo（移位后公允价低于
  theo 时正确反映）。
- 与 sticky / round_to_tick / teenie cap 兼容（在 bid/ask 上照常作用；round_to_tick
  的参考 mid 改用 mid_shifted）。

### 4.3 与 ②b（已上线钳制）的关系

②b 把 shift 钳到 ±our_cost：价差=2×our_cost 且中心移位 ≤±our_cost（保守，限制
了 alpha 的定价能力）。②c 是 ②b 的推广：**中心移位不再受限**（或受 ②a 的独立
上限约束），价差仍恒为 2×our_cost。②c 上线后 ②b 的钳制可移除（被 ②c 的结构取代）。

## 5. ②a 设计方案：alpha 量纲纯化与幅度控制

②c 解决"价差爆炸"，但不解决"alpha 把报价中心推得过远"（被动报价不成交）。
②a 控制 alpha 的量纲与幅度。三个可独立选用的子项：

### ②a-1 vegaflow 量纲纯化（去 vega² 放大）

把 vegaflow 从"vega 流"（vega 量纲）归一化为"vol 移位"（vol 点量纲）：

```
// 现状：ve = sign×√size×vega×maturity        → vega 量纲（vega² 放大源头）
// 纯化：ve = sign×√size×maturity              → 无量纲流
//   或  vega_total_pure = vegaflow / ref_vega  → 归一化为 vol 移位
alpha = vega_quoted × vegaflow_pure            → vega 线性（非 vega²），量纲纯净
```

效果：alpha 与 vega 线性（而非平方），高 vega 期权不再被二次放大；信号可解释
（"订单流隐含 N 个 vol 点移位"）。**注意**：这会改变 alpha 的数值口径，需配合
权重重定标（见 ②a-3）。

### ②a-2 alpha 幅度上限（风险控制）

对移位量加独立上限，防止报价中心被推离市场过远：

```
shift = clamp( alpha + adj + ddAdj,  -shift_cap, +shift_cap )
shift_cap = min( k1 × our_cost,  k2 × theo )   // 建议 k1≈3~5, k2≈2%~5%
```

效果：报价中心最多偏离 theo ±shift_cap，保持可成交性；与 ②c 结构正交
（②c 保证价差=2×cost，②a-2 保证中心不跑偏）。

### ②a-3 权重回归保守（源项目默认）

源项目生产权重全 0（信号关闭）。现版启用后建议：
- 重新评估 signals.alpha 权重（0.35/0.25/0.2/0.15/0.05 偏激进），
  在 ②a-1 量纲纯化后按"目标 alpha 幅度 ≈ 1~3×our_cost"重新定标；
- vegaflow_window 120s 偏敏感（源默认 300s），可评估是否延长以降低 alpha 摆动。

## 6. 实施建议（分阶段）

| 阶段 | 内容 | 风险 | 依赖 |
|---|---|---|---|
| P0（已完成） | ②b shift 钳制止血（`d3ff5779`） | 低 | — |
| P1 | **②c 移位公允价中心**：去地板，mid_shifted=theo+shift，价差=2×cost | 中（改变报价结构） | 替换 ②b |
| P2 | **②a-2 alpha 幅度上限**：shift_cap=min(k1×cost, k2×theo) | 低 | 与 ②c 正交 |
| P3 | **②a-1 vegaflow 量纲纯化** + **②a-3 权重/窗口重定标** | 中高（改变 alpha 口径） | 需回放/仿真验证 |

**推荐**：P1（②c）+ P2（②a-2）先做——结构正确 + 幅度受控，价差与可成交性都有保障；
P3（量纲纯化）作为后续的精细化优化，需回放验证信号口径变化。

## 7. 验证要点

- SpreadDiag / ShiftClamp 日志：②c 后 askSprd/bidSprd 应恒 ≈ our_cost（价差=2×cost），
  不再出现 388/0 的极端值；②a-2 后 shift 不超过 shift_cap。
- 快照 obid/oask 与市场的偏离度：②a-2 后报价中心偏离 theo ≤ shift_cap。
- 成交率：②c+②a-2 后报价应保持成本驱动的窄价差且中心不离谱，成交率不低于 ②b。
- 回归：13/13 测试 + 回放基准。
