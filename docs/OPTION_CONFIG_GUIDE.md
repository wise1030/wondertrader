# WtOptionCore 策略配置说明文档

- **适用代码基线**：`43ae9587` 及以后（2026-12-13 生产上线版本）
- **适用进程**：`WtRunner`（`strategies.hft[]` → `OptionStraFact.OptionMM`）/ `WtBtRunner`（`hft.strategy.params`）
- **配套文档**：引擎原理见 [`src/WtOptionCore/README.md`](../src/WtOptionCore/README.md)；发布与排障见 [`docs/OPTION_OPS_MANUAL.md`](OPTION_OPS_MANUAL.md)
- **受控生产模板**：[`src/WtOptionCore/config/option_strategy_prod_cu.yaml`](../src/WtOptionCore/config/option_strategy_prod_cu.yaml)

---

## 1. 配置加载链路与校验门禁

### 1.1 加载链路

```
dist/WtRunnerOption/config.yaml
  └─ strategies.hft[0].params                 ← 策略根配置（ConfigValidator 骨架 + 必需段检查）
       ├─ OptionConfigLoader                  ← 顶层标量 / expiries / riskFreeRateCurve
       ├─ PricerConfigLoader                  ← params.pricer 子树（含 alpha / quoting / blackCalc.volCurve）
       ├─ OqmConfigLoader                     ← params.orderManager.{option,future} + riskFilters
       ├─ StrategyComposer                    ← scannerThrottle + scanners[] + ComponentCatalog
       ├─ SignalHost                          ← params.signals.{alpha,risk} + predictor.underlying_direction
       └─ generated/hot_params.json           ← 启动热参回放（优先级高于 config.yaml）
```

### 1.2 上线前必过的三道校验

```bash
# 1) YAML 重复键检查（yaml-cpp/PyYAML 静默后者覆盖前者，12-10 事故防线）
python3 dist/monitor/check_yaml_dupkeys.py dist/WtRunnerOption/config.yaml

# 2) 提取 params: 子树，用与待发布 .so 同批构建的 run_config_validator 校验
python3 -c "import yaml; d=yaml.safe_load(open('dist/WtRunnerOption/config.yaml')); \
  yaml.safe_dump(d['strategies']['hft'][0]['params'], open('/tmp/params.yaml','w'), allow_unicode=True, sort_keys=False)"
LD_LIBRARY_PATH=dist/monitor/cfg_validator \
  dist/monitor/cfg_validator/run_config_validator /tmp/params.yaml
# 要求输出：[CONFIG-VALIDATION] errors=0 warnings=0 unknown=0 deprecated=0
```

- **必需段**：`pricer`、`expiries`、`orderManager` 三段头必须存在（`ConfigValidator::validateStructure`）。漏写段头会把后续键静默降级到上一段，直接报 `CONFIG-STRUCTURE ... MISSING`。
- **`orderManager` 空段语义**：写 `orderManager: {}` 会调用 `parseOqmConfig` 的审计安全默认（期权 `paired/quote_api=true/max_pos=50`，期货 `buy_sell/quote_api=false/max_pos=10`）；**整段删除**则退回结构体裸默认（期货变 `paired/quote_api=true/max_pos=50`），两者不等价。
- **报价器子树覆盖**：`pricer:` 子树存在时优先于根级同名旧键（如 `pricerType` 弃用回退）。
- **`signals.strict`**（默认 `true`）：任一 `enable: true` 的 alpha 信号创建失败即整体关闭 alpha（fail-explicit），绝不静默回落 legacy。

---

## 1.3 命名约定与双风控线（2026-12-14 事故防线）

**命名约定**：
- `riskLimits.*`（**驼峰**）= **框架限额族**（`RiskLimitsEx`：Greeks/日亏/订单/持仓限额 → **告警 + 降险失效兜底使能，永不直接 Panic**）；
- `signals.risk[].params.*`（**下划线**）= **风控信号参数**（`Toxicity` / `PnlLimit` → 含 **Panic 执行**）。

**双日亏风控线对照（调整日亏限额必须同时核对两处！）**：

| 维度 | **告警线（RiskLimitsEx）** | **止损线（PnlLimitSignal）** |
|---|---|---|
| 配置键 | 顶层 `riskLimits.maxLossPerDay`（**驼峰**） | `signals.risk[].type=PnlLimit.params.max_daily_loss`（**下划线**） |
| 解析位置 | `HftOptionStrategy.cpp:454,465` | `Signals/RiskSignals.cpp:159` |
| **缺省值陷阱** | **未配置 = 100000 生效**（非关闭！） | 未配置 = 100000 生效 |
| 触发行为 | `BREACH` **alarm-only 告警**（不停报）；置 `_limitsBreached` 使能降险失效兜底 | 组合日内亏损越限 → **PANIC 闩**（全撤+停报，B20：不跨会话） |
| 其他消费 | 连续 severity 面板 + `QuotePipelineHost` **0.8×** PnL 链路诊断门 | 无 |
| 梯度要求 | **告警 ≤ 止损**（推荐告警 = 止损 × 0.8，如 400000 / 500000；同值则告警无先行意义） | 与告警线保持梯度 |

---

## 2. 顶层参数（`strategies.hft[].params`）

| 键 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `exchange` | string | 必填 | `SHFE` / `DCE` / `CZCE` / `INE` / `CFFEX` |
| `futuresProduct` | string | 必填 | 期货品种（如 `cu`、`IF`、`SR`） |
| `optionProduct` | string | 自动推导 | SHFE/DCE/INE 为 `{prod}_o`；CZCE 为 `{prod}C`+`{prod}P`；CFFEX IF→IO 等 |
| `underlyingCode` | string | 必填 | 全局标的（三段式 `交易所.品种.月份`，指数如 `CFFEX.000300`） |
| `underlyingType` | string | `"future"` | `"future"` 或 `"index"`；**`future` 下每个 expiry 必须显式配 `underlyingCode`** |
| `riskFreeRate` | double | 0.03 | 平坦年化无风险利率（贴现用日历日/365） |
| `riskFreeRateCurve` | array | `[]` | 期限结构 `[{days, rate}]` |
| `maxTPS` | int | 50 | 每秒最大报撤事务数（panic 时叠加 panic TPS） |
| `minComputeInterval` | double | 0.02 | 定价防抖最小间隔（秒） |
| `marketFreshTimeoutMs` | int | 3000 | 行情新鲜度阈值（毫秒）；线上按夜盘节奏调为 `8000` |
| `use_parallel` | bool | false | OpenMP 并行定价（`schedule(dynamic,4)`） |
| `pricerType` | string | `composite_mm` | ⚠️ 弃用旧键，请用 `pricer.type`（`composite_mm` \| `gammascalp`） |
| `aepInline` | bool | false | **仅回测**：同步排空 AEP 事件；非 `HftMocker` 上下文硬拒绝 |
| `config_strict` | bool | false | 配置严格模式开关 |

---

## 3. `expiries[]`（到期月，必须为数组）

| 键 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `expiry` | int | 必填 | 6 位 `YYYYMM`（∈ `[202001, 209912]`，写 `2607` 会被拒绝） |
| `enable` | bool | false | 是否启用该到期月报价/扫描 |
| `underlyingCode` | string | 见规则 | **定价标的**。`underlyingType="future"` 时**每个 expiry 必填**（12-07 起缺失即抛异常拒启动）；`"index"` 时可空并回落全局指数 |
| `hedgeCode` | string | 同定价标的 | 对冲期货合约代码（`OptionTradingGrid::setHedgeOverride`） |
| `secondaryHedgeCodes` | array | `[]` | ⚠️ 仅注册到 `OptionRisk` 列表，**未挂入 expiry/组合 delta 聚合**（已知缺口，勿依赖其对冲） |
| `delta_min` / `delta_max` | double | 0.10 / 0.90 | 报价 delta 带（`QM_ON` 与 `QM_AUTO` 均受约束） |
| `sprd_fwd` | double | 0.01 | 远期买卖价差假设（元，进入 `δ²·s_f²` 成本项；低于 1 期货 tick 会触发 `sprdHotParamSanity` 告警） |
| `sprd_atmvol` | double | 0.10 | ATM 波动率价差假设（波动率点；较默认收窄 >50% 触发告警） |
| `sprd_corr` | double | 0.0 | delta-vega 成本相关项（⚠️ 当前代码交叉项用带符号 delta，非零时 put 半价差有偏差，建议保持 0） |
| `sprd_fut` | double | 0.0 | 期货腿核心价差 |
| `max_pos_fut` | int | 0 | 期货对冲腿持仓上限（手） |
| `max_pos_stk` / `max_pos_opt` | int | 0 | 同行权价 / 单合约持仓上限 |
| `max_qsize` | int | 0 | **单笔报价量上限**（期权与期货腿均生效，S0-7 已修复期货腿误用 `max_pos_fut`） |
| `min_quote_qty` | int | 1 | 报价量义务地板（⚠️ 配置大于剩余额度时可能越过额度，待修；保持 1） |
| `enable_auto_close` / `close_pos_thresh` | bool / int | false / 0 | 超仓自动转单边减仓（不锁存，回落自动恢复双边） |
| `include_future` | bool | true | 合成远期池是否纳入期货 mid |
| `min_strikes_for_synthetic` | int | 1 | 合成远期最少有效贡献者数；`<0` 关联 vol-fit `good_points_thresh` |
| `targ_delta` / `targ_vega` / `volcurve_weight` | double | 0 | 分月 delta/vega 目标与曲线混合权重（可被 `hot_params.json` 覆盖） |

---

## 4. `pricer:` 定价与报价参数

### 4.1 主定价器参数（`composite_mm`）

| 键 | 默认值 | 说明 |
|---|---|---|
| `type` | `composite_mm` | `composite_mm` \| `gammascalp`（后者私有键见 `ComponentSchemas.h::gammaScalp`） |
| `slow_compute_interval` | 10.0（线上 60） | SLOW 全量重定价周期（秒） |
| `slow_compute_underlying_driven` / `slow_compute_move_threshold` | false / 0.0 | 标的显著波动触发提前 SLOW |
| `fast_use_gamma_correction` / `fast_full_reprice_forward_step` | true / 0.0 | FAST 二阶泰勒修正 / forward 跳变全量重算阈值 |
| `trade_shock_interval` | 60 | 成交冲击 back-away 记忆窗口（秒） |
| `panic_blackout_interval` | 300 | panic 基础静默窗口（重复触发指数升级，上限 1800s） |
| `risk_prem_opt` / `risk_prem_vega` | 0.0 / 0.0 | delta / vega 风险归一化容差（>0 生效，使 `pgn=±1` 对齐风险限额）。⚠️ **勿随意收紧**：线上 `1000 / 10000` 是防逆向选择标定，放大偏移曾致“25 分钟 172 笔被动成交 + 撤单风暴”（见生产 config 注释） |
| `wgt_exp_ddelta` | 0.0 | 分月净 delta 报价倾斜权重（`ddAdj`） |
| `enable_teenie_pricing` | false | 最优价 ±1 tick 封顶 |
| `min_market_depth_qty` | 0 | 最优档深度门（低于该量不报价，0=关闭） |
| `risk_shift_distort_delta` / `risk_shift_max_delta` | 0 / 0 | L3 delta 二次价格偏移（`−sign(pgn)·d·pgn²`，线上 `3 / 10`） |
| `risk_shift_distort_vega_vol` / `risk_shift_max_vega_vol` | 0 / 0 | L3 vega 偏移（vol 点口径，线上 `0 / 0` 关闭） |
| `risk_shift_distort_vega` / `risk_shift_max_vega` | 0 / 0 | 旧价格口径 vega 偏移（弃用回退，勿用） |
| `risk_shrink_start` | 1.0 | 软缩量起点（`1.0`=关闭；`<1.0` 时增险边线性缩量至 `min_quote_qty`） |
| `risk_widen_max` | 5.0 | 风控 widen 因子上限（N4：NaN/Inf 保守夹到该值，`<1` 夹到 1） |
| `hedge_ratio_delta` / `hedge_ratio_vega` / `lambda_vega_decay` / `lambda_vega_wing` | 0 / 0 / 0 / 0 | 跨月风险对冲比率与 vega 衰减参数 |
| `garch_weight` / `use_cross_expiry_corr` / `intensity_enable` | 0 / true / false | GARCH ATM vol 混合 / 跨月协方差 / 成交强度自适应加宽 |

### 4.2 `pricer.alpha`（alpha 模式与价格兜底 cap）

> 必须写在 **`pricer:` 子树下**（`PricerConfigLoader` 只读 `params.pricer`）。

```yaml
pricer:
    alpha:
        mode: signals            # off | signals | legacy
        caps:
            vega_max_price: 5    # vega 通道进入报价中心的价格上限（元，0=不限）
            delta_max_price: 50  # delta 通道价格上限（元，0=不限）
            total_max_price: 60  # 两通道合计价格上限（元，0=不限）
```

- `signals` 模式：仅使用 `signals.alpha[]` 插件信号；全部禁用时 `alpha=0`，**不会**回落到根级 `wgt_*` 硬编码公式。
- cap 只夹进入报价中心的价格，不改变 `AlphaStats` 中的通道累计归因值。

### 4.3 `pricer.quoting`（报价粘性）

```yaml
pricer:
    quoting:
        sticky_base: 0.5
        improve_retreat_ratio: 3.0
```

> ⚠️ **缺键陷阱**：`quoting:` 块存在但缺这两个键时，`WTSVariant::getDouble` 返回 `0.0`（不粘价，且半价差下限从 `1.0 tick` 降为 `0.5 tick`），而非根级默认 `0.5/3.0`。生产必须显式写出。

### 4.4 `pricer.blackCalc.volCurve` 与 `fitter`

| 键 | 默认值 | 说明 |
|---|---|---|
| `volCurve.type` | `"gvv"` | 主曲线：**仅 `"gvv"` \| `"power"`** |
| `volCurve.curve2_type` | `"linear"` | 第二曲线：**仅 `"linear"`** |
| `volCurve.beta` / `alpha_dn` / `alpha_up` | 0.0 / -1.0 / -1.0 | 曲线形状参数 |
| `volCurve.startup_confirm_versions` | 2 | 新曲线连续被接受 N 版才解锁报价 |
| `volCurve.max_age` | 900 | 距上次接受发布超过 N 秒停止 theo 报价（0=关） |
| `fitter.mode` | `"async"` | `"async"`（`SingleFlightTaskRunner` 后台单飞）\| `"sync"`（同步 `PeriodicCurveFitter`，调试用） |
| `fitter.start_time` / `end_time` | 0 / 86400 | 拟合时段（秒） |
| `fitter.period` | 60 | 拟合周期（秒） |
| `fitter.decay_window` | 300 | 翼部点跨快照老化窗口（秒） |
| `fitter.threshold` | 0 | 有效 mid 下限 |
| `fitter.point_count` | 15 | 距 forward 最近 N 档参与拟合（与就绪门槛 `good_points_thresh` 独立） |
| `fitter.fit_all_expiries` | false | 是否拟合全部到期月 |
| `fitter.atm_reanchor_period` / `atm_reanchor_max_step` | 0 / 0 | ATM 重锚周期与最大步长 |
| `fitter.good_points_thresh` | `[{days:0, thresh:3}]` | 就绪所需有效双边点数（按剩余天数插值） |

> `constant` 曲线与运行时 fallback 链已删除；无拟合/未就绪时 `isPriced()=false` 停止报价，绝不回退 1% 假 IV。

### 4.5 `pricer.batch_validate`（整批预检否决）

| 键 | 默认 | 说明 |
|---|---|---|
| `enable` | false | 发送前对整批纯新开仓腿做组合风险否决 |
| `max_exp_delta_add` / `max_exp_short_add` / `max_portfolio_delta` | 0 / 0 / 0 | 单月增 delta / 单月净空 / 组合总 delta 上限（⚠️ 组合 delta 当前读 `OptionRisk::totalDelta()`） |

---

## 5. `orderManager:` 订单与风控

### 5.1 `option` / `future` OQM 参数

| 键 | 期权默认 / 期货默认 | 说明 |
|---|---|---|
| `enable_quote_api` | true / false | 组合报价 API；期货合约即使设 true 也会被 `OrderGateway` 拆为普通报单 |
| `quote_style` | `"paired"` / `"buy_sell"` | 非法值告警并回退 `buy_sell` |
| `max_side_orders` | 1 / 1 | 每方向最大在途订单层数（含 cancelPending） |
| `max_position` | 50 / 10 | 单合约持仓上限（配 `check_potential_position`） |
| `time_in_force_ms` | 45000 / 45000 | 挂单 TTL（毫秒）；静止批次由 `OQM::expireTtl` 只撤不发 |
| `avoid_trade` | false / false | tracker 与 desired 全等时跳过 |
| `check_potential_position` | false / true | 潜在持仓检查 |
| `wait_for_cancels` | false / false | 有未确认撤单时暂停发新单 |
| `cancel_ack_timeout_ms` / `cancel_max_retries` | 2000 / 3 | 撤单确认看门狗与重发次数（耗尽 `cancelAll` 并冻结合约） |
| `presumed_dead_ttl_sec` | 10.0 | swept 单超过该秒数未终态告警 `unknown-live` |
| `max_cancels_allowed` / `cancel_buffer` / `cancel_soft_max` | 0 / 0 / 0 | 日撤单硬顶（0=不限）/ 安全余量 / 软告警 |
| `reject_max_new_orders` / `hard_flat_after_n_new_orders` | -1 / 0 | 拒单阶梯（Tier1 拒发新单 / Tier2 撤双边硬平） |
| `reject_release_sec` | 300.0 | 无新拒单自动解除 REJECT-ONLY 的静默秒数（0=永久锁存） |
| `hard_flat_after_n_fills` | 0 | 成交 N 笔后硬平（0=关） |
| `cautious_flipping` / `scale_factor` / `min_intra_update_period_ms` | false / 1.0 / 0 | 防翻仓 / 运行时缩量 / 最小改单间隔 |
| `enable_offset_guard` | false | 平仓方向按可平量截断 |
| **`enable_send_fail_retry`** | **true / true** | 原始发送失败（网关返回 0 且无回调）自动重试开关 |
| **`send_fail_max_retries`** | **5 / 5** | 失败轮次上限（同一批双边失败计 1 轮；耗尽暂停至报价变化或 session 重置） |
| **`send_fail_retry_delay_ms`** | **400 / 400** | 基准退避毫秒（指数 `×2^min(streak-1,4)`，上限 16×） |

### 5.2 `orderManager.riskFilters.{option,future}`

`enabled`（默认 false）、`max_order_size`（100）、`max_order_size_reject`（false=截断/true=拒绝）、`min_sell_price`（0.0001）、`max_position`（0=关）、`max_position_mode`（0=REJECT/1=ALLOW/2=MODIFY）、`max_cancel_soft`（100）、`max_cancel_hard`（200）、`max_new_orders_hard_flat`（100）、`max_new_orders_reject`（200）；期权侧另有 `max_open_per_expiry_day`。
执行顺序：`MaxOrderSize → MinSellPrice → MaxPosition → MaxCancel → MaxNewOrders`，REJECT 短路。

---

## 6. `signals:` 与 `predictor:`

### 6.1 `signals.alpha[]`（7 类）

通用结构：`- {type: <Name>, enable: <bool>, params: {weight: <double>, ...}}`。

| type | 通道 / 作用域 | 关键 `params`（默认值） |
|---|---|---|
| `VegaFlow` | vega / `Global` | `weight`、`window_sec`(120)、`kappa`(0.001)、`max_vol_shift`(0.02)、`min_samples`(20)、`warmup_sec`(300)、`stale_sec`(300)、`per_time_norm`(false) |
| `DeltaFlow` | delta / `Global` | `weight`、`window_sec`(120)、`kappa`(0.5)、`max_pressure_bps`(5)、`delta_ref`(0.5)、`min_samples`、`warmup_sec`、`stale_sec`、`per_time_norm` |
| `AtmSig` | delta / `Global` | `weight`、`max_pred_bps`(10)（需配置 `predictor` 才非零） |
| `RollEma` | delta / `Global` | `weight`、`window_sec`(120)、`max_underlying_move`(10)、`min_samples`、`warmup_sec`、`stale_sec` |
| `FrontFutSkew` | vega / `PerExpiry` | `weight`、`window_sec`(120)、`max_skew_bps`(2.0)、`min_samples`、`warmup_sec`、`stale_sec`（⚠️ 遗留量纲未修，生产保持 `enable: false`） |
| `FrontAtmvFlow` | vega / `PerExpiry` | `weight`、`window_sec`(120)、`max_vol_pts`(1.0)、`min_samples`、`warmup_sec`、`stale_sec`（⚠️ 同样保留 `/sqrt(mat_adjusted)`，启用前需标定） |
| `ForwardSpread` | delta / `PerExpiry` | 仅 `weight`（读分月合成远期-标的基差 EMA） |

### 6.2 `signals.risk[]`（2 类）

| type | `params`（默认值） | 说明 |
|---|---|---|
| `Toxicity` | `max_adverse_fills`(3)、`panic_adverse_fills`(6)、`window_sec`(60)、`recovery_sec`(300)、`widen_factor`(2.0)、`max_fill_rate_per_min`(10)、`markout_sec`(1.0，2026-12-15 新增) | 连续逆向成交按合约加宽/升级 Panic；全局频率门加宽。不利判定改为**成交后 `markout_sec` 中价偏离**（买入后 mid < 成交价 / 卖出后 mid > 成交价），不再用“下一笔成交价”（单边行情中会误判正常成交） |
| `PnlLimit` | `max_daily_loss`(100000) | 组合日内亏损越限触发 Panic（**与顶层 `riskLimits.maxLossPerDay` 双键并存，见 §1.3**） |

### 6.3 `predictor.underlying_direction`

```yaml
predictor:
    underlying_direction:
        enable: true
        type: ema_slope          # ema_slope | linear_combo | linear_model
        params:
            fast_sec: 20.0
            warmup_sec: 300.0
            min_samples: 50
            max_abs_bps: 5.0
            min_confidence: 0.6
            min_signal_bps: 1.0
            stale_sec: 10.0
            horizon_sec: 30.0
            # linear_model 专用：model_file: /path/to/model.yaml（含 version/weights/signal/desc，记录 SHA256）
```

---

## 7. 其余功能段

| 段 | 关键键与说明 |
|---|---|
| `delta_hedge` | `enable`、`threshold_delta`、`target_delta`、`max_order_size`、`cooldown_sec`、`delta_per_lot`、`minHedgeQty`、`flatten_lead_seconds`(60)、`flatten_aggr_ticks`(2)、`bail_pgn`(0.8)、`bail_threshold_delta`、`inflight_timeout_sec`、`panic_fail_streak_sec`(999999)、`panic_fail_rate`(0.8)。⚠️ **`bail_pgn > 0` 时分级生效**：低于 `bail_pgn` 常态期货对冲整体 disarm（由报价偏移管残差），`threshold_delta` 仅 legacy（`bail_pgn=0`）生效；收盘 flatten 用独立阈值 `0.5×delta_per_lot` |
| `riskLimits` | `maxOrderSize`、`maxOrderValue`、`clearlyErroneousPercent`(0.05)、`minSellPrice`、`maxPositionPerOption`(100)、`maxTotalPosition`(1000)、`maxDelta`(1000)、`maxGamma`(100)、`maxVega`(10000，须按链调整)、`maxLossPerDay`(100000)、`maxStressLoss`(**0=关；vega 已 ×100 修正，启用前需重标定**)、`maxShortCallPerSymbol`、`maxShortPutPerSymbol`、`pnlMarkGuardEnable`、`pnlMarkGuardMaxDev`(0.02) |
| `positionGuard` | `tolerance`(5)、`alertCooldownSec`(10)、`disableOnBreach`(true)、`staleFreezeSec`(0)、`clampLimit`(0)、`undoWindowSec`(0) |
| `panic` | `enable_fill_price_checker`(true；**回放建议 false**，按对手价撮合必误触发) |
| `scanners[]` | `type`、`name`、`enable`、`min_edge`、`delta_min`、`delta_max`；`max_spread`/`min_size` 仅 `MMScanner` 消费；`garch_omega/alpha/beta`、`warmup_returns`、`annualization_factor` **仅 `GarchScanner` 消费** |
| `scannerThrottle` | `cooldownSec`(5)、`refireGrowth`(0.25)、`maxActiveCombos`(3)、`comboTimeoutMs`(130)、**`comboUnwindOnFail`**(true，组合失败残腿自动平仓；false=仅告警) |
| `sessionSchedule` | `enabled`(true)、`stopLeadSeconds`(30)、`resumeLagSeconds`(0) |
| `analysis` | `enable`(true)、`interval_sec`(60)、`outputDir`(`"generated"`)、`qstream_sec`(0，录回放流设 1) |
| `optionValueWriter` | `enable`、`outputDir`、`startTime`、`endTime`、`outputPeriod` |
| `fillAttribution` | `enable`(false)、`outputDir`、`keepMaxRecords`(20000)、`graceSeconds`(300) |
| `ui` | `enabled`(false)、`bind`(`127.0.0.1`)、`port`(8710)、`snapshot_interval`(1.0)、`heartbeat`(1.0)、`readonly`(false)、`token`、`allow_remote` |

---

## 8. 死键 / 未实现键黑名单（勿配）

| 键 | 现状 |
|---|---|
| `pricer.quoting.{numLevels,baseSpread,baseQty}` | 0 消费者，已删除 |
| `orderManager.{option,future}.{maxQuoteSize,maxPendingQuotes,maxPosPerStrike}` | 0 消费者，已删除 |
| `orderManager.{option,future}.{leave_outer_orders,stp_enabled,cancel_timeout_ms,ttl_ms,max_orders_per_code}` | 旧迁移样例残留，不在 schema |
| `pricer.blackCalc.{risk_free,dividend}` | 幻影键，利率在根级 `riskFreeRate` |
| `volCurve.type: constant` / `pricer.fallback` | 已废弃删除 |
| `orderManager.*.order_delay_ms` | 解析但未实现（>0 启动 WARN 并清零） |
| `orderManager.*.enable_ioc` | 解析但零消费 |
| `scanners[].priority` | 解析但不参与排序（按数组顺序） |
| 非 `GarchScanner` 上的 `garch_*` / `warmup_returns` / `annualization_factor` | 仅 `GarchScanner` 消费，其他 scanner 上校验器告警 |
| `expiries[].secondaryHedgeCodes` | 注册但不入 delta 聚合 |
| `trade_shock_ticks`（YAML 中） | **仅热参**（`SETPARAM` / `hot_params.json`），写 YAML 无效 |
| `delta_hedge.threshold_delta`（`bail_pgn > 0` 时） | 分级模式下常态对冲被 `bail_pgn` 门控 disarm，该阈值仅 legacy（`bail_pgn=0`）生效；收盘 flatten 阈值被覆盖为 `0.5×delta_per_lot` |

**易误配但非死键**：
- `expiries[].sprd_atmvol`：是 **vega 报价价差成本参数**（`cost_vega = fees + |vega×0.5×sprd_atmvol|`），**不是** ATM vol 锚定初值！锚初值硬编码 `OptionPricer2.cpp m_defaultVolatility=0.1`，经 bootstrap/周期 re-anchor 从市场中位数动态收敛；配大 `sprd_atmvol` 只会放大报价价差成本。

---

## 9. 热参数覆盖规则

1. **启动回放**：`generated/hot_params.json` 中的 `params`（含 `targ_delta:YYYYMM`、`delta_min:YYYYMM`、`sprd_fwd:YYYYMM`、`sticky_base`、`volcurve_weight`、`trade_shock_ticks` 等）在 `on_init` 尾部回放，**覆盖 `config.yaml`**。
2. **运行修改**：UI `SETPARAM` / CommandBus 热指令在 worker 应用并写回 `hot_params.json`；`signals.strict` 与 `alpha.mode=signals` 下根级 `wgt_*` 不生效。
3. **改配置不生效排查**：先查 `generated/hot_params.json` 是否有同名持久化覆盖（详见运维手册 §5）。

---

## 10. 三种业务场景最小可用示例（满足 12-07 强校验）

### 10.1 商品期货期权（SHFE cu，一期货对一期权）

```yaml
exchange: SHFE
futuresProduct: cu
underlyingCode: SHFE.cu.2701
underlyingType: future
pricer:
    type: composite_mm
    quoting: {sticky_base: 0.5, improve_retreat_ratio: 3.0}
expiries:
    - {expiry: 202701, enable: true, underlyingCode: SHFE.cu.2701, hedgeCode: SHFE.cu.2701,
       delta_min: 0.10, delta_max: 0.90, max_pos_fut: 2, max_pos_opt: 10, max_qsize: 1, min_quote_qty: 1}
orderManager:
    option: {enable_quote_api: false, quote_style: buy_sell}
    future: {enable_quote_api: false, quote_style: buy_sell}
```

### 10.2 CZCE 多系列（一期货对多到期）

```yaml
exchange: CZCE
futuresProduct: SR
underlyingCode: CZCE.SR309
underlyingType: future
expiries:
    - {expiry: 202609, enable: true, underlyingCode: CZCE.SR309, hedgeCode: CZCE.SR309}
    - {expiry: 202701, enable: true, underlyingCode: CZCE.SR701, hedgeCode: CZCE.SR701}
orderManager: {}
```

### 10.3 股指期权（CFFEX IO，指数定价 + 股指期货分月对冲）

```yaml
exchange: CFFEX
futuresProduct: IF
underlyingCode: CFFEX.000300
underlyingType: index
expiries:
    - {expiry: 202701, enable: true, underlyingCode: CFFEX.000300, hedgeCode: CFFEX.IF2701}
    - {expiry: 202703, enable: true, underlyingCode: CFFEX.000300, hedgeCode: CFFEX.IF2703}
orderManager: {}
```

---

## 11. 分批灰度开关对照（Batch A / Batch B）

| 配置项 | Batch A（纯止血，保持旧行为） | Batch B（执行与报价优化，当前线上值） |
|---|---|---|
| `pricer.quoting.sticky_base` | `0.0` | `0.5` |
| `pricer.quoting.improve_retreat_ratio` | `0.0` | `3.0` |
| `orderManager.option.enable_send_fail_retry` | `false` | `true` |
| `scannerThrottle.comboUnwindOnFail` | `false` | `true` |
| `signals.alpha[FrontFutSkew].enable` | `false` | `false`（量纲修复前保持关闭） |
| `signals.alpha[AtmSig].enable` | `false`（无 predictor 时） | `false`（或补 predictor 后开启） |
