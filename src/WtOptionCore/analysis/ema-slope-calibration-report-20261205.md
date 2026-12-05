# ema_slope 参数 grid 回放标定报告（2026-12-05）

> 方案 `framework-alignment-upgrade-plan-20261204.md` §2.7 后续——AtmSig 灰度上线前专项。
> 工具：`src/WtOptionCore/tests/test_ema_slope_calibration.cpp`（`test_ema_slope_calibration`，
> 数据依赖型工具非 pass/fail ctest，`EMA_CALIB_CSV=<csv>` 运行，输出 CSV 报告）。

## 1. 数据与方法

- **数据**：cu2607 底层期货 tick，2026-06-02~05 共 4 个交易日 185,355 ticks
  （`dist/WtBtFutu/storage/his/ticks/SHFE/<date>/cu2607.dsb`）。
- **时间戳**：录制 DSB 的 action_time 全为 0（录制器未填充）——按 SHFE 500ms/tick
  合成时间戳 + 86400s 日偏移保证跨日连续（每日约 6.4 小时，与 cu 夜盘 21:00-01:00 +
  日盘时段吻合）。
- **方法**：每个参数组合独立跑 `DirectionPredictor("ema_slope")`，每 30s（horizon 节奏）
  取 forecast，`expected_move_bps≠0` 时记预测（predictedForward = price×(1+bps×1e-4)），
  用 `PredictionEvaluator`（§2.7 已落地）对 30s 后实现价评分：命中率（方向）/ MAE / 覆盖率。
- **参数网格**：fast_sec ∈ {10,20,40} × min_confidence ∈ {0.5,0.6,0.7} ×
  max_abs_bps ∈ {3,5,8}，共 27 组；其余参数同生产默认（warmup 300s/min_samples 50/
  min_signal_bps 1/noise_floor 1/stale 10s/horizon 30s）。

## 2. 结果（完整 CSV 见 `ema_calib_report_20261205.csv`）

| fast_sec | min_conf | max_bps | forecasts | 覆盖率% | 命中率% | MAE(元) |
|---|---|---|---|---|---|---|
| 10 | 0.5 | 3 | 1501 | 48.5 | 55.1 | 31.98 |
| 10 | 0.6 | 5 | 1500 | 48.5 | 55.1 | 33.46 |
| 20 | 0.5 | 3 | 1942 | 62.8 | 56.3 | 32.47 |
| 20 | 0.6 | 5 | 1937 | 62.6 | 56.2 | 35.40 |
| **40** | **0.6** | **3** | **2278** | **73.7** | **58.1** | **33.70** |
| 40 | 0.5 | 8 | 2293 | 74.2 | 58.0 | 41.92 |
| 40 | 0.7 | 3 | 2261 | 73.1 | 58.2 | 33.74 |

诊断（fast=20/conf=0.6/bps=5 组）：ready=3082/3092（99.7%），max|signal|=25.4bps，
maxConf=1.0，非零 drift（≥1bps）1945 次——预测器在该数据上充分活跃。

## 3. 发现

1. **方向边缘真实但温和**：全网格命中率 55.1%~58.2%，稳定高于 50% 随机基线
   ~5-8 个百分点——ema_slope 在 30s horizon 上有可统计的方向预测力（~1500-2300
   样本/组，55%+ 在 n>1500 时显著，二项检验 p<0.001）。
2. **慢 EMA 更优**：fast_sec=40 命中率（58%）与覆盖率（74%）同时高于 fast=10
   （55%/48.5%）——更快的 EMA 对噪声过敏感，信号翻转频繁被 30s horizon 惩罚；
   慢 EMA 信号更持续，与 30s 预测 horizon 更匹配。
3. **min_confidence 几乎无区分度**（0.5/0.6/0.7 结果几乎相同）：confidence 在
   warmup 后迅速到 1.0 并维持（样本充足），该参数在此数据上不起过滤作用。
4. **max_abs_bps 只影响 MAE 不影响命中率**（封顶不改符号）：cap 越大预测幅度越大、
   错时误差越大（MAE 32→42 随 cap 3→8 单调上升）。命中率完全一致证实方向与幅度解耦。
5. **边缘在方向不在幅度**：MAE（32-42 元 ≈ 3-4bps @10.6万）大于预测幅度上限
   （3-8bps）——预测幅度不可信，**AtmSig 应只用方向+小固定偏斜，不应按预测幅度缩放**。

## 4. 灰度上线推荐参数

```yaml
direction_predictor:
  type: ema_slope
  fast_sec: 40          # 命中率/覆盖率双优
  min_confidence: 0.6   # 中间值(无区分度,取保守中档)
  max_abs_bps: 3        # 最严封顶——方向边缘下限制偏斜幅度,MAE 最低
  min_signal_bps: 1.0
  noise_floor_bps: 1.0
  horizon_sec: 30.0
```

**灰度门（建议）**：上线后 `_dirPredEvaluator`（§2.7 已接）实盘命中率 ≥53%（保守于
回放 58%，留实盘衰减余量）且覆盖率达到预期，方可放大 max_abs_bps；若实盘命中率
<51% 持续 2 日，回退 max_abs_bps=0（只监测不偏斜）。

## 5. 局限

- 合成时间戳（500ms/tick）：EMA 的时间常数依赖 tick 间隔均匀性；SHFE 实际
  tick 间隔在活跃/清淡时段有波动，fast_sec 的绝对值含义有近似（但相对比较有效）。
- 单一合约单一月份（cu2607 四日）：参数结论需在新数据上复跑确认（工具已就绪，
  换 EMA_CALIB_CSV 即可）。
- 未建模交易成本/延迟：本报告仅评预测质量，AtmSig 经济价值需结合 §1.5 MM 指标
  （markout/fill quality）在回放中联合评估。
