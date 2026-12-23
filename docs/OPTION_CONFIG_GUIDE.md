# WtOptionCore 策略配置说明文档

- **适用代码基线**：`43ae9587` 及以后（2026-12-13 生产上线版本）；原生报价 / RFQ 参数章节（§5.1、§5.3、§5.4）已按 **2026-12-23 `master` 代码（P4.1 + v6.3 + P4.2 参数真源收敛）**逐项核对更新（**代码入库不等于远程已部署**，线上是否开启以实际发布产物与线上 `config.yaml` 为准，生产默认 `buy_sell` 且 RFQ 自动回应关闭）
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

> **退出码陷阱（实测确认）**：`run_config_validator` 返回码 `res.ok()` 只看 `errorCount == 0`；`unknown_key` 在 `ConfigValidator` 中属于 **WARN**（计 `warnings` 与 `unknown`），因此出现 `unknown=5` 时**进程退出码仍为 0**！发布脚本与人工检查必须核对摘要行文本（或 `grep` 确认 `warnings=0 unknown=0`），**不能只判断 `$? == 0`**。P4.2 把错位写在 `orderManager.future` 下的 5 个策略级 RFQ 键判为 `unknown_key`（`unknown=5`），正是靠 `unknown` 计数和启动横幅被 SOP 拦下。

- **必需段**：`pricer`、`expiries`、`orderManager` 三段头必须存在（`ConfigValidator::validateStructure`）。漏写段头会把后续键静默降级到上一段，直接报 `CONFIG-STRUCTURE ... MISSING`。
- **`orderManager` 缺键 / 空段语义（以现行 `OqmConfigLoader` 为准）**：无论 `option`/`future` 子节点缺失还是写成 `{}`，只要**未显式写 `quoting_mode` 且未显式写任何 legacy 键（`quote_style` / `enable_quote_api`）**，`parseOqmConfig` 一律给安全默认 **`buy_sell`（`quote_style` 派生为 buy_sell、`enable_quote_api=false`）**，`max_position` 期权 `50`、期货 `10`，**不再是**早期文档所写的“期权默认 paired”。但在启动强校验下 `ConfigValidator::validateStructure` 要求 `orderManager` 段头存在，整段漏写会直接报 `CONFIG-STRUCTURE ... MISSING`（不要依赖容错删除段头）。
- **`run_config_validator` 的覆盖范围**：它只接收策略 `params:` 子树 YAML，校验 OQM / pricer / signals / scanners；**不校验网关 `tdtraders.yaml`（`traders` 列表）里的参数**。网关参数（如 §5.4 的 `md_rfq_*`）由 `libTraderCTP.so` 用 `params->has()` 自读，**拼错键名会静默忽略且不报 `unknown`**，须用 §5.4 的自检脚本单独核对。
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

| 键 | 期权默认 / 期货默认 | 量纲/单位 | 说明 |
|---|---|---|---|
| `quoting_mode` | 未配置且无旧键时 → `"buy_sell"` | 字符串（大小写敏感） | **唯一报价路由权威**：`"quote"` 原生双边报价 / `"buy_sell"` 普通双腿报单；`"quote"` 要求 `max_side_orders == 1`（否则 `quoting_config_valid=false` 并 WARN，`OQM::updateOrders` 阻断新开报价及 RFQ pair 发出，撤单/平仓不受影响） |
| `enable_quote_api` | 仅在另一 legacy 键存在时参与推导（默认镜像 true / false） | bool | ⚠️ legacy 旧键；`quoting_mode` 存在时仅做冲突比对（以 `quoting_mode` 为准并 WARN），运行期路由不读它 |
| `quote_style` | legacy 推导内缺省 `"paired"`（期权）/ `"buy_sell"`（期货） | 字符串（仅小写 `paired`/`buy_sell`） | ⚠️ legacy 旧键；仅在无 `quoting_mode` 且有 legacy 键时参与推导；**两个旧键都不写 → `buy_sell`**；期货仅写 `quote_style: paired` + `enable_quote_api: true` 而无 `quoting_mode` 仍强制回落 `buy_sell` 并 WARN |
| `max_side_orders` | 1 / 1 | 层数（整数） | 每方向最大在途订单层数（含 cancelPending） |
| `max_position` | 50 / 10 | 手/张（整数） | 单合约持仓上限（配 `check_potential_position`） |
| `time_in_force_ms` | 45000 / 45000 | **毫秒（ms）** | 挂单 TTL；静止批次由 `OQM::expireTtl` 只撤不发 |
| `avoid_trade` | false / false | bool | tracker 与 desired 全等时跳过 |
| `check_potential_position` | false / true | bool | 潜在持仓检查 |
| `wait_for_cancels` | false / false | bool | 有未确认撤单时暂停发新单 |
| `cancel_ack_timeout_ms` / `cancel_max_retries` | 5000 / 3（`cancel_max_retries` 单位次） | **毫秒（ms）** / 次 | 撤单确认看门狗超时（2026-12-20 起由 2000 上调为 5000）与重发次数上限（耗尽后保守冻结；丢终态不自动解冻） |
| `cancel_retry_backoff` | 2.0 / 2.0 | 无量纲倍数 | 撤单重试退避倍数：第 k 次等待 `base × backoff^(k-1)`（`1.0`=固定间隔） |
| `presumed_dead_ttl_sec` | 10.0 / 10.0 | **秒（s）** | swept 单超过该秒数未终态告警 `unknown-live` |
| `max_cancels_allowed` / `cancel_buffer` / `cancel_soft_max` | 0 / 0 / 0 | 笔（整数） | 日撤单硬顶（0=不限）/ 安全余量 / 软告警 |
| `reject_max_new_orders` / `hard_flat_after_n_new_orders` | -1 / 0 | 笔（整数，-1 特殊阈值） | 拒单阶梯（Tier1 拒发新单 / Tier2 撤双边硬平） |
| `reject_release_sec` | 300.0 / 300.0 | **秒（s）** | 无新拒单自动解除 REJECT-ONLY 的静默秒数（0=永久锁存） |
| `hard_flat_after_n_fills` | 0 | 笔（整数） | 成交 N 笔后硬平（0=关） |
| `cautious_flipping` / `scale_factor` / `min_intra_update_period_ms` | false / 1.0 / 0（三者相同） | bool / 无量纲比例 / **毫秒（ms）** | 防翻仓 / 运行时缩量系数 / 最小改单间隔 |
| `enable_offset_guard` | false / false | bool | 平仓方向按可平量截断 |
| **`enable_send_fail_retry`** | **true / true** | bool | 原始发送失败（网关返回 0 且无回调）自动重试开关 |
| **`send_fail_max_retries`** | **5 / 5** | 轮次（整数） | 失败轮次上限（同一批双边失败计 1 轮；耗尽暂停至报价变化或 session 重置） |
| **`send_fail_retry_delay_ms`** | **400 / 400** | **毫秒（ms）** | 基准退避毫秒（指数 `×2^min(streak-1,4)`，上限 16×） |

### 5.2 `orderManager.riskFilters.{option,future}`

`enabled`（默认 false）、`max_order_size`（100）、`max_order_size_reject`（false=截断/true=拒绝）、`min_sell_price`（0.0001）、`max_position`（0=关）、`max_position_mode`（0=REJECT/1=ALLOW/2=MODIFY）、`max_cancel_soft`（100）、`max_cancel_hard`（200）、`max_new_orders_hard_flat`（100）、`max_new_orders_reject`（200）；期权侧另有 `max_open_per_expiry_day`。
执行顺序：`MaxOrderSize → MinSellPrice → MaxPosition → MaxCancel → MaxNewOrders`，REJECT 短路。

### 5.3 RFQ 询价回应参数（`orderManager.{option,future}.rfq_*`，P3–P4.1 + v6.3）

> **当前状态**：本节描述 `master` 代码（2026-12-23 **P4.2 参数真源收敛后**）行为。**生产默认不开启 RFQ 自动回应**：`enable_rfq_response` 默认 `false`（策略级总开关仅在 `orderManager.option.quoting_mode == "quote"` 下生效）。以下全部 `rfq_*` 键均**仅启动读取（非 `SETPARAM` 热参，不写入 `hot_params.json`）**，修改后必须重启策略进程生效；盘中紧急停止请用 `STOP`/`PANIC` 或 UI 的“忽略”按钮，不要改 YAML 后不重启以为已停。

#### 5.3.1 参数作用域与单一真源契约（P4.2 收敛后：写错位置直接报错，不再静默忽略）

P4.2 起 10 个 `rfq_*` 键按职责硬分为两组，由 Schema 严格区分（`ComponentSchemas::oqmOption()` 与 `oqmCommon()`）：

1. **策略级 RFQ 政策（5 键，仅注册在 `orderManager.option` schema）**：
   - 键清单：`enable_rfq_response`（策略总开关）、`rfq_response_window_ms`（全局回应窗口）、`rfq_max_inflight_replaces`（全局切换并发预算）、`rfq_max_responses_per_sec`（全局每秒发单预算）、`rfq_warn_ms`（全局 UI 预警阈值）。
   - **单源保证**：策略只从 `orderManager.option` 读取并执行这 5 个值；随后通过 `OptionTradingGrid::setRfqSharedPolicy` 把**窗口与总开关同步注入到所有现有及后续新建 OQM**（`applyRfqHooks`/`rewireOqmSenders` 路径全覆盖），并强制复核每个 OQM 的 `rfq_min_hold_ms < 同步后窗口`（不满足自动收敛为 `0.5*window`）。
   - **窗口指标同源**：账本 `onTimeTotal`、UI 每行 `remainMs` 与人工 `RFQRESPOND` 超时判断统一使用账本条目自己的 `windowMs`（与同步给 OQM 的窗口同一个 master 值），不存在“UI 窗口与 OQM 窗口不同”的偏差。
   - **错位即显式失败**：若把这 5 个键写到 **`orderManager.future`** 下，Schema 会将其判为 **`unknown_key`**（如 5 个全写则 `unknownKeys=5`、`[CONFIG-VALIDATION] ... unknown=5 warnings=...`），同时 `OqmConfigLoader` 额外打印明确 WARN（指出该键只能写在 `orderManager.option` 请删除），且 **Loader 不读取其值**。上线 SOP `unknown=0 warnings=0` **摘要文本**门禁与启动校验横幅会立即拦截（注意 `run_config_validator` 此时退出码仍为 0，见 §1.2 退出码说明），**不再出现“写进 future 静默不生效”**。
2. **OQM 本地执行参数（5 键，在 `orderManager.option` 与 `orderManager.future` 各自节点均可配置）**：
   - 键清单：`rfq_min_hold_ms`（最小留存 ms，因价格尺度/品种流动性不同可分别调）、`rfq_max_spread`（最大价差，价格绝对单位，因不同品种 `tick_size` 不同而分侧配置）、`rfq_min_qty`（每腿最小手数）、`rfq_pair_counts_as_continuous`（活跃 RFQ pair 留场复用开关）、`rfq_cffex_continuous_covers`（CFFEX 连续覆盖开关）。
   - 期权 OQM 从 `orderManager.option` 读，期货/标的 OQM 从 `orderManager.future` 读，互不干扰（`setRfqSharedPolicy` 只同步窗口与总开关，不覆盖这 5 个本地参数）。
3. **自动回应生效的完整条件（分层清晰、不串扰）**：
   - 策略总闸门：`orderManager.option.enable_rfq_response = true` **且 `orderManager.option.quoting_mode = "quote"`**（Loader 保留安全规则：若 `orderManager.option` 不是 `quote`，会强制把 `enable_rfq_response` 改回 `false` 并 WARN；`buy_sell` 下只做账本审计）。
   - 标的自身承接资格（`OptionQuoteManager::rfqResponseEnabled()`）：该标的所属 OQM 已同步 `enable=true`、**自身 `quoting_mode = "quote"`**（`quote_style == QS_PAIRED`）、`max_side_orders == 1`（`quoting_config_valid=true`）且发单回调已绑定。
     - 标的 OQM 不满足自身承接条件时，策略记 **`Unsupported`** 并写明原因（`target OQM RFQ not enabled...`），**不再**进入 `submitRfq` 失败后误报为 `Rejected: OQM queue full`；
     - `submitRfq` 返回 false 现在只对应真实队列原因（队列满 64 / 重复或同活跃 `rfqKey`），reason 同步修正为 `OQM RFQ queue full (>=64) or duplicate/active key`。
4. **人工命令分层**：`RFQRESPOND` 要求上述“策略总闸门 + 标的自身承接资格”均满足；`RFQIGNORE` 只要账本条目非终态即可执行（不再被 `quote` 模式门禁提前拦截，找不到 OQM 时也照常把账本结清为 `Manual` 终态）。

#### 5.3.2 量纲与单位速查（严禁混用）

| 参数/字段 | 正确单位 / 量纲 | 常见误配警示 |
|---|---|---|
| `rfq_response_window_ms` / `rfq_min_hold_ms` / `rfq_warn_ms` | **毫秒（ms）** | 不要写成秒（如想配 5 秒写 `5000` 不是 `5`）；注意 `rfq_min_hold_ms` 必须 **严格 `<`** `rfq_response_window_ms` |
| `md_rfq_batch_interval_ms`（网关） | **毫秒（ms）** | 与下面带 `_sec` 的网关键区分 |
| `md_rfq_periodic_sec`（网关） | **秒（s）** | 键名后缀是 `_sec`，填 `300` 即 5 分钟，不是 300ms |
| `rfq_max_responses_per_sec` | **笔 / 滚动 1 秒窗口**（次/s） | 按 `nowSec - front >= 1.0s` 滑动窗口清理计数，不是按自然秒整点清零；`0` 表示不限速（不是禁发） |
| `rfq_max_inflight_replaces` | **笔（整数计数）** | 统计的是**切换中（`budgetCharged=true`，即尚未进入 `Quoted` 或终态）**的全局并发条目数，**不是**场内留场的 RFQ pair 总数（进入 `Quoted` 或终态即释放槽位）；`0` 表示不限制 |
| `rfq_max_spread` | **价格绝对单位**（权利金点数 / 元每吨，与合约报价 `tick_size` 同量纲） | **不是 tick 跳数**，也**不是**每手权利金金额（不乘合约乘数）。例：`tick_size=0.2` 点、允许最多 10 跳价差 → 应填 `2.0` 而不是 `10`；`0` = 不额外限制价差上限 |
| `rfq_min_qty` | **每腿手数 / 张数**（合约单位，非双边合计、非金额） | `bidQty` 与 `askQty` **各自**都须 `>= rfq_min_qty`（比较的是经风控/持仓/scale 调整后的实际发送手数）；Loader 强制下限 `>=1.0`，填非整数（如 `1.5`）等价于要求整数手数 `>=2`（向上取整效果） |
| UI `responseRate` / `onTimeRate` | 无量纲小数 `[0, 1]`（UI 显示为百分比） | `responseRate = sentTotal / receivedTotal`；`onTimeRate = onTimeTotal / receivedTotal`；分母 `receivedTotal` 是当日入账的全部新询价（含被记 `Unsupported` 的非管理合约/未开开关记录） |
| UI `waitMs` / `remainMs` / `p50Ms` / `p95Ms` | **毫秒（ms）** | `waitMs` 对已发出未终态记录为自接收至当前的毫秒数；`remainMs = rfq_response_window_ms - waitMs`（可为负） |

#### 5.3.3 全键参考表（Schema 与 Loader 均已注册）

| 键 | 类型 | 默认值 | 单位 | Loader 收敛 / 边界规则 | 精确运行时行为（含双柜台差异） |
|---|---|---|---|---|---|
| `enable_rfq_response` | bool | `false` | — | **仅 `orderManager.option` schema 注册**（放 `future` 判 `unknown_key` + WARN）；`orderManager.option` 自身非 `quote` 时**强制改回 `false` 并 WARN** | 策略总开关：关闭时所有入站询价只入账本审计并标 `Unsupported` 终态（reason `enable_rfq_response=false (orderManager.option)`），绝不自动发单，人工 `RFQRESPOND` 亦拒绝（`RFQIGNORE` 对非终态仍可执行）；开启后各标的由自身 OQM `rfqResponseEnabled()` 决定是否承接 |
| `rfq_response_window_ms` | double | `5000` | **ms** | **仅 `orderManager.option` schema 注册**；`<=0` → 重置为 `5000`；经 `setRfqSharedPolicy` 同步注入全部现有与新建 OQM | **唯一窗口真源**：① OQM 待回应队列超窗 → `Expired`（各 OQM 本地窗口已被同步为此值）；② 人工 `RFQRESPOND` 超窗拒绝（按账本 `entry.windowMs`）；③ `rfq_pair_counts_as_continuous=false` 时活跃 RFQ pair 留存参考窗口（同值）；④ 按时率 `onTimeTotal` 与 UI `remainMs` 共用账本 `entry.windowMs` 严格同源 |
| `rfq_min_hold_ms` | double | `3000` | **ms** | `<0`→`0`；`>= window`→`0.5*window` 并 WARN；**master window 同步注入时若仍 `>= window` 再次自动收敛为 `0.5*window`** | 读取各自 OQM 节点（option/future 可分别设）。RFQ pair 发出后 `heldMs < rfq_min_hold_ms` 期间，**除风控/报价腿硬拦截（`blockBid`/`blockAsk`）外，不因连续报价目标价量变化（`!same`）撤单**，防止刚回应即撤导致不被交易所认定 |
| `rfq_pair_counts_as_continuous` | bool | `false` | — | — | 读取各自 OQM 节点。作用于**活跃 RFQ pair** 且当前目标价量与场内完全相同（`same`）、未触发风控拦截时：为 `false` 时若 `heldMs > rfq_response_window_ms`（此处 `heldMs` 从** RFQ pair 发出时刻**起算，非从询价接收时刻起算）则撤旧回落连续报价；为 `true` 时继续留场视同连续报价义务。若目标已偏离（`!same`），本开关不保护，过 `minHold` 后撤旧 |
| `rfq_max_inflight_replaces` | uint32 整数 | `4` | 笔（切换中） | **仅 `orderManager.option` schema 注册**（放 `future` 判 `unknown_key`）；`0` = **不限制** | **单源在 `orderManager.option`**。全策略共享“切换中”预算（账本 `budgetCharged` 单源计数）：自动新询价若超出预算直接记 **`BlockedByRateLimit` 终态**（不排队）；人工 `RFQRESPOND` 未占用预算且超预算时返回错误拒绝。进入 `Quoted` 或任意终态自动释放 |
| `rfq_max_responses_per_sec` | uint32 整数 | `2` | 笔 / 滚动 1s | **仅 `orderManager.option` schema 注册**；`0` = **不限速** | **单源在 `orderManager.option`**。OQM 真正调用发单出口前由 `m_rfqSendBudget`（`consumeRfqRateBudget`）检查；预算不足时**保留在队列下一拍重试**（不丢弃、不误标 `BlockedByRateLimit` 终态），直到预算释放或窗口到期 `Expired`。CFFEX 连续覆盖不发新单，不消耗本预算 |
| `rfq_warn_ms` | double | `2000` | **ms** | **仅 `orderManager.option` schema 注册**；须在 `[0, window)`，越界重置为 `0.4*window` 并 WARN | **单源在 `orderManager.option`**。下发快照 `rfqObligation.warnMs`；前端紧急判定 = `isRfqPending(state) && (remainMs < 1000 \|\| waitMs > rfq_warn_ms)`（`remainMs<1000` 末段 1s 为固定规则），同时驱动 RFQ 表“已等待ms”列红色加粗阈值、RFQ Tab 红色紧急计数与 `StatusBanner` 红/黄灯切换（2026-12-23 起正式接线，此前仅解析未消费） |
| `rfq_max_spread` | double | `0.0` | 价格绝对单位（非跳数） | `<0`→`0`（不额外限制） | 读取各自 OQM 节点。发送专用 RFQ pair 前检查 `askPx - bidPx <= rfq_max_spread (+1e-9)`（当 `>0` 时），不满足直接记 **`BlockedByRisk`**（不发出、不重试）；CFFEX 连续覆盖判定时对**在场连续 pair 的实际最优买卖价差**也做同样检查（覆盖场景下若 live 价差不满足则回落走专用 RFQ pair 流程） |
| `rfq_min_qty` | double | `1.0` | 每腿手/张 | `<1.0`→`1.0`（最低 1 手/腿） | 读取各自 OQM 节点。校验实际发送（或覆盖判定的在场连续 pair 剩余）每腿数量 `>= rfq_min_qty`；不满足记 `BlockedByRisk` 或令 CFFEX 覆盖不成立（转专用 RFQ pair 流程） |
| `rfq_cffex_continuous_covers` | bool | `true` | — | — | 读取各自 OQM 节点，**仅对合约代码前缀为 `CFFEX.` 的 OQM 生效**（其他交易所不触发连续覆盖，仍走专用 `quoteInsertRfq`）。为 `true` 且已有健康活跃连续 pair（双腿活跃、无撤单/拒单/关仓进行中、非 `presumedDead`、通道就绪、无风控拦截且价量满足上面两项义务）时，直接记终态 **`CoveredByContinuous`**：不撤换连续 pair、不发新单、不占每秒预算，账本写 `sentMs` 并立即进完成环；为 `false` 或无合规连续 pair 时回落专用 `quoteInsertRfq`（CFFEX 在 wire 上 `ForQuoteSysID` 留空，同样满足窗口内报价认定） |

> **关联必填约束**：`quoting_mode: "quote"` 时 `max_side_orders` 必须为 `1`（其他值置 `quoting_config_valid=false` 并 WARN，阻断新开报价与 RFQ 发出）；原生报价为严格双边，单腿/零手会被策略或网关本地拒绝且不回落普通腿。

#### 5.3.4 RFQ 状态、账本容量与指标口径速查

- **15 个账本状态（`RfqState`）**：
  - 非终态 5 个：`Received`（接收占位）、`Queued`（在 OQM 待回应队列）、`Sending`（人工优先处理排队中；注意 `Sending` 也仅表示排队待发送）、`Quoted`（已发出回应 pair 在场）、`Acked`（预留枚举，当前生产路径不主动发射，发出后保持 `Quoted` 直至终态）；
  - 终态 10 个（`isRfqTerminalState=true`）：`Filled`（回应 pair 含成交且双腿已终态）、`Canceled`（撤单/重置清空/人工忽略撤单完成）、`Rejected`（回应 pair 被拒终态或 OQM 队列满/重复拒绝入队）、`Expired`（窗口到期未发出）、`Unsupported`（策略总开关未开 / 目标 OQM 非 quote 或基数不合法 / 无对应 OQM / 网关 `quoteInsertRfq` 同步返回失败）、`BlockedByRisk`（风控或价差/数量义务拦截）、`BlockedByRateLimit`（**仅**切换中全局并发预算耗尽）、`Overflow`（单合约队列超 64 条溢出审计）、`Manual`（人工忽略结清）、`CoveredByContinuous`（CFFEX 由健康在场连续报价窗口覆盖结清）。
- **容量上限**：单合约待处理队列上限 `kMaxPerContract = 64`（超限记 `Overflow`）；完成环上限 `kMaxCompleted = 4096`；账本 `activeCount`（非终态条目）不会无限膨胀；UI 快照逐笔数组最多输出 **200 条**（活跃非终态优先，再按接收时间倒序补完成记录）。当日指标计数（`received/sent/onTime/expired/rejected/blocked`）是**按交易日重置的单调累计值**，不受 4096 完成环淘汰影响，跨交易日 `rollDay` 清零。
- **前端终态按钮规则**：只有非终态且属于 `Received / Queued / Sending`（`isRfqPending`）的行才显示“回应 / 忽略”按钮；`Quoted`/`Acked` 已有回应在途或留场，不再显示按钮。

#### 5.3.5 配置示例（仅作字段结构示范；开启前须完成 P5 权限与报价权限验证）

```yaml
# strategies.hft[0].params.orderManager
orderManager:
  option:
    quoting_mode: quote            # 注意：这会把期权连续报价从 buy_sell 切为原生 quote，灰度必须单标的验证
    max_side_orders: 1
    enable_rfq_response: true      # 策略 RFQ 总开关（只在此处生效）
    rfq_max_inflight_replaces: 2   # 笔；切换中全局并发（Quoted 后释放）
    rfq_max_responses_per_sec: 2   # 笔 / 滚动 1s；0=不限速
    rfq_response_window_ms: 5000   # ms；<=0 会重置 5000
    rfq_min_hold_ms: 3000          # ms；必须 < rfq_response_window_ms
    rfq_warn_ms: 2000              # ms；[0, window)，UI 预警阈值
    rfq_pair_counts_as_continuous: false
    rfq_max_spread: 0.0            # 价格绝对单位（非跳数）；0=不额外限制
    rfq_min_qty: 1                 # 每腿手/张；>=1
    rfq_cffex_continuous_covers: true  # 仅 CFFEX 生效
  # 期货标的若也要承接 RFQ：自身须为 quoting_mode: quote（勿在 future 下写上面 5 个策略级键，否则判 unknown）；
  # 下面只写标的 OQM 本地执行参数（可选），buy_sell 下未来 OQM 不承接（target OQM 记 Unsupported）
  future:
    quoting_mode: buy_sell         # 生产当前建议保持 buy_sell
    rfq_min_hold_ms: 3000          # OQM 本地参数：允许写在 future，单位 ms
    rfq_max_spread: 0.0            # OQM 本地参数：价格绝对单位（按期货品种 tick_size 单独设）
    rfq_min_qty: 1                 # OQM 本地参数：每腿手数
```

### 5.4 网关 RFQ 参数（`tdtraders.yaml` / 主配置 `traders:` 条目中 `module: TraderCTP` 或 `TraderEsunny` 项内）

> **校验盲区提醒**：以下参数由 `libTraderCTP.so` / `libTraderEsunny.so` 的 `init(params)` 自行用 `params->has()` / `getBoolean()` 读取，**不经过 `run_config_validator` 与 `ComponentSchemas`**。拼错键名会被**静默忽略并使用默认值**，修改后必须重启进程生效（非热参）。
>
> **动态库命名与目录硬规则**：`ctpmodule`（默认 `"thosttraderapi_se"`）、`md_rfq_module`（默认 `"thostmduserapi_se"`）、`esunnymodule`（默认 `"libdstartradeapi"`）均**只填库基名**（不带目录、不带 `.so` 后缀），插件内部执行 `getBinDir() + wrap_module(name, "") + ".so"`：
> - `getBinDir()` 是**该 `libTrader*.so` 自身所在目录**（通过 `dladdr` 解析，不是进程工作目录，也不是 `LD_LIBRARY_PATH`）；
> - Linux 下 `wrap_module(..., "")` **不自动加 `lib` 前缀**：
>   - CTP TD：`thosttraderapi_se.so`；CTP MD 询价会话：**`thostmduserapi_se.so`**（无前缀 `lib`）；
>   - Esunny TD：默认 `esunnymodule="libdstartradeapi"` 拼出 **`libdstartradeapi.so`**；
> - 因此 **`thostmduserapi_se.so` 必须与 `libTraderCTP.so` 放在同一目录**（例如 `dist/WtRunnerOption/traders/` 下两者都要有），`libdstartradeapi.so` 必须与 `libTraderEsunny.so` 同目录。放在运行根目录而 `libTrader*.so` 在 `traders/` 子目录会导致 `dlopen` 失败！

#### 5.4.1 CTP `TraderCTP` 网关参数

**原生报价/报价撤单现有参数**：`quoting_mode` 之外的网关接口行为由 `quoteInsert`（连续报价 `ForQuoteSysID` 留空）与 `quoteInsertRfq`（RFQ 回应）在插件内区分；`quoteInsertRfq` 校验 `rfqId` 非空且长度 `<21`（`TThostFtdcOrderSysIDType = char[21]`）。

**分交易所 `ForQuoteSysID` 与询价下发通道（官方指南 V3.5 p.27/p.44/p.45）**：
- SHFE / CFFEX：询价走 **TD 免订阅直推**（`TraderCTP::OnRtnForQuoteRsp` 上抛，需做市权限账号登录 TD）；
- DCE / CZCE：询价走 **MD**，必须先调用 `SubscribeForQuoteRsp` 订阅才会下发（由下面 `md_rfq_*` 控制的独立 `CtpMdRfqSession` 承担）；
- `ForQuoteSysID` 填写规则：`DCE`/`CZCE` 填写收到的 `ForQuoteSysID`；`CFFEX` 默认不填（wire 留空，按时间窗内是否报价认定）；其余交易所默认填，可用 `rfq_omit_forquotesysid_exchanges` 覆盖。

| 参数键 | 类型 | 默认值 | 单位 / 量纲 | 收敛与精确说明 |
|---|---|---|---|---|
| `md_rfq_enabled` | bool | `false` | — | **MD 询价会话总开关，默认关闭**。`false` 时完全不创建 MD API/连接/线程，生产 `buy_sell` 零影响。为 `true` 但 `md_rfq_front` 为空时会话不启动并打 `LL_WARN`，绝不从 TD 端口猜 MD 端口 |
| `md_rfq_front` | string 或 string 数组 | 空 | MD 前置 URL（字符串） | 例：`"tcp://...:端口"` 或 `["tcp://..."]`（字符串也可逗号分隔）。这是 **MD 前置地址**（可参考 `tdparsers.yaml` 中 CTP 行情 `front`，如 SimNow `:30011`），不是 TD 的 `:30001` |
| `md_rfq_module` | string | `"thostmduserapi_se"` | 库基名 | 仅填基名 → 加载 `<libTraderCTP.so 目录>/thostmduserapi_se.so`（无前缀 `lib`） |
| `md_rfq_exchanges` | string（CSV） | `"DCE,CZCE"` | 交易所代码列表 | 大小写不敏感并去重（统一转大写）。**仅当 `md_rfq_instruments` 为空时**按这些交易所从基础数据枚举合约；置空字符串会回退默认 `DCE,CZCE`。默认不含 INE/GFEX（V3.5 指南未列，需实测后再加） |
| `md_rfq_instruments` | string（CSV）或 string 数组 | 空 | 合约代码列表 | 支持 `"DCE.m2605-C-3000"` 或裸码（自动剥离首个 `.` 前缀并去空白去重）。**非空时优先于交易所枚举且完全不依赖基础数据快照**，生产建议用它精确列出 OQM 管理的合约以收敛订阅范围 |
| `md_rfq_products` | string（CSV）或 string 数组 | 空（不过滤） | 品种代码列表 | 大小写不敏感，支持裸品种 `"m"` 或带交易所 `"DCE.m"`（也可 `"CZCE.AP"`）。仅在交易所枚举分支生效（`md_rfq_instruments` 非空时不再按品种过滤显式列表） |
| `md_rfq_options_only` | bool | `false` | — | 为 `true` 时交易所枚举分支仅保留期权合约（`commInfo->isOption()`）；`md_rfq_instruments` 显式列表不受此过滤 |
| `md_rfq_batch_size` | int | `1000` | **合约条数 / 批**（非手数） | `SubscribeForQuoteRsp` 单次调用合约数，内部钳制到整数区间 **`[1, 2000]`** |
| `md_rfq_batch_interval_ms` | int | `1000` | **毫秒（ms）** | 相邻订阅批次之间的限速间隔，内部钳制 `>=0`。默认 1s/批以规避 CTP 前置流控；返回非 0（如 `-2` 流控）会按内置重试参数重试 |
| `md_rfq_periodic_sec` | int | `300` | **秒（s）** | 周期重订阅间隔（覆盖盘中新上市合约）；**`<=0` 关闭周期重订阅**（仅登录/重连时订阅）。注意单位是**秒**，不是毫秒 |
| `rfq_omit_forquotesysid_exchanges` | string（CSV）或 string 数组 | `"CFFEX"` | 交易所代码列表 | 在 wire 上豁免填写 `ForQuoteSysID` 的交易所集合（大小写不敏感）。**显式配置时整体替换默认集合**：设为 `"CFFEX,SHFE"` 会两者都不填；设为 `""`（空串）则**不豁免任何交易所**（CFFEX 也会填，须谨慎用于验证对照） |

**内置常量（未开放为 YAML 键，写在 YAML 里无效）**：空合约列表重试间隔 `emptyListRetryMs=2000ms`（内部下限 10ms）、单批订阅失败额外重试上限 `subRetryMax=3` 次、流控重试间隔 `subRetryIntervalMs=1000ms`。

**防呆自检脚本（上线前在本地改完 `tdtraders.yaml` 后运行）**：

```bash
python3 - <<'PY'
import yaml
known = {
    # 原有字段（按现场实际字段增减本集合）
    'active','id','module','savedata','riskmon','front','broker','appid','authcode',
    'user','pass','quick','ctpmodule','flowdir',
    # RFQ / MD 会话合法键
    'md_rfq_enabled','md_rfq_front','md_rfq_module','md_rfq_exchanges','md_rfq_instruments',
    'md_rfq_products','md_rfq_options_only','md_rfq_batch_size','md_rfq_batch_interval_ms',
    'md_rfq_periodic_sec','rfq_omit_forquotesysid_exchanges',
}
doc = yaml.safe_load(open('dist/WtRunnerOption/tdtraders.yaml'))
for t in doc.get('traders', []):
    if 'CTP' in str(t.get('module', '')):
        unknown = sorted(set(t) - known)
        rfq = {k: v for k, v in t.items() if k.startswith('md_rfq') or k == 'rfq_omit_forquotesysid_exchanges'}
        print(t.get('id'), 'unknown_keys=', unknown, 'rfq_cfg=', rfq)
        assert not unknown, f"unrecognized keys in {t.get('id')}: {unknown}"
PY
```

> **YAML 类型严格注意（对照 `TraderCTP.cpp` 读取代码）**：
> - **仅支持字符串**（`params->getCString`）：`md_rfq_exchanges`——写成 YAML 数组会取到空串并回退默认 `"DCE,CZCE"`，请写 `"DCE,CZCE"` 形式字符串；
> - **字符串或数组均可**（`readListParam`）：`md_rfq_front`、`md_rfq_products`、`md_rfq_instruments`、`rfq_omit_forquotesysid_exchanges`；
> - **布尔强烈建议写 YAML 原生 `true`/`false`（不加引号）**：`WTSVariant::asBoolean` 对字符串只把 `"true"`/`"yes"`（不区分大小写）判为真，其余字符串（如 `"1"`、`"on"`）都会判为 **false**（`"false"` 字符串虽碰巧也是 false，但 `"1"`/`"on"` 这类常见写法会被静默当成关闭）；
> - **整数数值**：`md_rfq_batch_size`、`md_rfq_batch_interval_ms`、`md_rfq_periodic_sec` 写整数（不带单位后缀，如 `1000`）。

#### 5.4.2 Esunny `TraderEsunny` 询价说明（无 `md_rfq_*` 参数）

- 易盛询价**只在交易接口通知流下发**：`IDstarTradeSpi::OnRtnEnquiry`（行情接口 `DstarQuoteApi` 没有询价接口，也不存在 `md_rfq_*` 参数——在 `TraderEsunny` 上配 `md_rfq_*` 完全无效）。
- 生产 `TraderEsunny` 在 `Init` 前固定调用 `SetSubscribeStartId(-1)`（从最新流号开始订阅，**不重放历史询价**），未调用 `SetRealTimeDataFilter`（默认 `0` 不过滤），无需按合约订阅即由服务端推送。
- 载荷归一化规则（`TraderEsunny::OnRtnEnquiry`）：
  - `EnquiryNo`（`char[21]` 系统号字符串）原样拷贝为 `rfqId`（严禁转整数丢前导零）；长度 `<64`；
  - `ContractNo` 通过合约快照映射 `getExchangeOf` 查交易所：`exchg` 为空（合约快照尚未建立）时打 `LL_WARN` 并**跳过**，绝不拼接无交易所裸码上抛；命中后 `stdCode` 优先取基础数据 `getFullCode()`，否则 `exchg + "." + toFrameworkCode(...)`；
  - `Direct` 映射到 `WTSRfqInfo.direct`（与 UI 徽标一致）：`'B'`→`66`（买方向）、`'S'`→`83`（卖方向）、**`'N'`（`DSTAR_API_DIRECT_ALL`）或未知→`0`（双边）**；当前首版 `direct` 仅作展示/审计元数据，OQM 双边回应不据 `direct` 改为单腿发单（原生报价始终双边）。
- 回应报价：`quoteInsertRfq` 使用 `ReqOfferInsertNew` 并填字符串 `EnquiryNo`，`ReplaceId = DSTAR_API_REPLACE_NORMAL(0)`；`EnquiryNo` 长度必须 `<21` 且非空，否则同步返回 `-1`（OQM 标 `Unsupported`，若通道仍 ready 则记 RFQ 独立退避 0.5s 下拍重试——注：OQM 收到 `ids={0,0}` 且通道仍 ready 时会标 `Unsupported` 终态出队，不会再重试同一笔，只有通道不 ready 时才保留队列退避）。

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
