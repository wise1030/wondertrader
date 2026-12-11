# 最近一周代码、配置装配方案及实施审查报告

- **审查日期**：2026-12-11
- **报告修订**：v1.2（统一 schema 漂移六分类，消除 2.3 重复块，补证据附录与可执行修复落点）
- **代码基线**：`0cffcdaf261b7ae8ffc966073e2e54df8473eff6`
- **审查区间**：2026-12-04 至 2026-12-11，共 150 个 Git 提交
- **方案文件**：`src/WtOptionCore/analysis/config-composition-refactor-plan-2026-12-10.md`
- **quantbox 源项目**：`/mnt/d/gf_pc/WonderTrader/quantbox`
- **报告性质**：静态代码审查 + 当前测试验证 + 生产配置只读核验；未修改策略代码、未重启生产进程

---

## 一、执行摘要

### 1.1 三项任务的总体结论

| 审查目标 | 结论 |
|---|---|
| 最近一周业务代码设计 | 主要修复方向合理，尤其是订单路由、撤单通道、会话恢复、人工控制意图保持和 PnL 口径显式化 |
| 配置装配方案 | 借鉴 quantbox 的总体取舍正确，没有照抄 Lua/include/上帝接口；但“强类型、实例隔离、严格校验、模型防错位”等表述比实际设计和实现更乐观 |
| 方案实施 | 只能评价为“代码已合入、验收未闭环”，不宜标记为全部落地，更不能以 22/22 单测通过替代生产等价证明 |
| 过度设计 | 局部存在：通用 Scanner `params`、QuotePipelineHost 透传包装、过早扩展注册机制；Composer、配置 Loader、独立模型文件本身不是过度拆分 |

### 1.2 部署结论

**不建议按“零行为变化重构”直接重启加载当前 `.new`。**

v1.2 复核后，部署风险应分层：

**A. 当前 `.new` 直接重启的硬阻塞项**

1. ConfigValidator 真实生产配置 UNKNOWN 从 4 增至 35；其中包含 generic-walker 盲区、真实 schema 漏键、schema 认可未读取、热参-only、dead key 和内置类型缺 schema 六类问题（见 2.3 / 9.1）。
2. 生产 futures 配置中的 `max_cancels_allowed: 500` 会在当前 Step 4 后首次真正生效，不能再称为纯函数抽取；必须作为独立风控变更验收。
3. futures 非法 `quote_style` 的安全缺省反转，以及缺失 future 节点时安全缺省不生效。

**B. 上线前应完成的 fail-fast 强建议**

- 未知 `pricer.type` 仍会回退 composite 继续运行；当前生产不触发，但配置容错方向不安全。

**C. 功能启用阻塞项**

- Step 2 删除了全部 gamma expiry 配置下发；gammascalp 启用后不会生成报价。
- 新嵌套 pricer 配置与热参基线分裂；迁移到新写法后热更新会覆盖配置值。
- predictor / 目标 delta 的相关缺陷是灰度前置门禁。

因此，A.2 未必需要回退——它本来就是配置意图——但必须作为独立风控行为变化验证；gamma/嵌套配置问题是功能启用门禁，不应以“当前没启用”回避。

### 1.3 当前最重要的工程原则

> 暂停继续增加抽象层，先完成一轮“行为正确性与验收真实性”整改。保留 Composer/Loader/值对象等有效拆分，收缩通用 params 和透传 Host 包装，再恢复后续增强。

### 1.4 v1.2 修订要点

相对 v1.1：

1. 统一 schema 漂移为六类：`D1 generic-walker 盲区`、`D2 白名单漏键`、`D3 schema 认可未读取`、`D4 热参-only 消费`、`D5 dead key / 缺失消费者`、`D6 内置类型缺 schema`。
2. 修复 2.3 节重复的 Step 1 前四条代码块。
3. 将生产配置校验结论从“三类漂移”统一为六类，并区分“假 UNKNOWN”与真实 schema 缺陷。
4. 为生产配置校验补充可复现证据附录。
5. 将 ConfigValidator、predictor 状态机、ABI 头文件清单等整改建议落到具体接口/文件方向。

### 1.5 v1.1 修订要点

相对初版报告，v1.1 已完成：

1. 将 OQM futures 行为区分成“独立风控行为变更”和“行为等价缺陷”，不再笼统称 bug。
2. 修正 UI MAE 表述：通用 pred MAE 已展示，DirectionPredictor 专属 MAE 字段已存在但未展示。
3. 明确 PnL checkpoint 的边界：OrderJournal 提供部分对账缓解，但不是 realized PnL 恢复机制。
4. 补充 quantbox 中尚未充分吸收的优秀设计：特征标准化、desc/state-name 校验、显式信号健康门、PredictionHistory/BAD_SIGNAL 观测闭环、typed `ConfigBase`。
5. 将整改建议从线性优先级改为“生产重启阻塞 / 功能启用阻塞 / 长期维护项”分层。

---

## 二、审查范围与验证证据

### 2.1 提交规模

本周共 150 个提交：

- 39 个 `feat`
- 30 个 `fix`
- 28 个 `refactor`
- 51 个 `docs`
- 1 个 `fix+probe`
- 1 个 `diag`

按日期分布：

| 日期 | 提交数 |
|---|---:|
| 2026-12-04 | 15 |
| 2026-12-05 | 87 |
| 2026-12-06 | 2 |
| 2026-12-07 | 13 |
| 2026-12-08 | 4 |
| 2026-12-09 | 14 |
| 2026-12-10 | 10 |
| 2026-12-11 | 5 |

整体 diff 约 196 个文件。WtOptionCore 主文件由重构前 7017 行变为 6559 行，净减 458 行，未达到 Phase C 所述“净减约 1000 行”。行数本身不是架构质量的唯一标准，但文档中的量化目标需要如实对账。

### 2.2 本轮实际测试

```text
WtOptionCore 手工执行全部 test_*：TOTAL=22 PASS=22 FAIL=0
WtOptionCore 模块 ctest：20/20 通过
前端 TypeScript：npx tsc -b 通过
前端 vitest：8/8 通过
协议检查：ts-only=0，无前端所需但后端未发送的字段
```

补充事实：

- 模块目录 `ctest` 能发现 20 个注册测试并全部通过。
- 根构建目录 `ctest -N` 为 0。
- `test_ema_slope_calibration` 和 `test_replay_benchmark` 是辅助工具，未注册不一定是缺陷。
- 发布脚本应固定使用模块测试目录，避免把“0 tests”误认为成功。
- 本轮未重跑依赖行情数据的端到端 replay；最近 Phase B/Step 1–4 的提交说明未提供完整的双策略、热参和扫描序列端到端等价证据。

### 2.3 真实生产配置校验

将服务器生产 `config.yaml` 中实际传给策略的 `strategies.hft[0].params` 提取后，分别运行 Step 1 前后的 `ConfigValidator`：

```text
Step 1 前：UNKNOWN lines=4
当前 HEAD：UNKNOWN lines=35
```

Step 1 前的 4 条：

```text
orderManager.future.presumed_dead_ttl_sec
orderManager.future.max_cancels_allowed
riskLimits.pnlMarkGuardEnable
riskLimits.pnlMarkGuardMaxDev
```

当前 HEAD 仍在真实生产配置上报出的键包括：

```text
ui.enabled/bind/port/snapshot_interval/heartbeat/readonly
pricer.quoting.numLevels/baseSpread/baseQty
riskLimits.pnlMarkGuardEnable/pnlMarkGuardMaxDev
signals.alpha[].params.weight
signals.risk[].params.max_adverse_fills/panic_adverse_fills/window_sec/recovery_sec/widen_factor/max_daily_loss
scanners[].type/enable/name/min_edge/delta_min/delta_max/max_spread/min_size/garch_*/warmup_returns/annualization_factor
```

其中 `riskLimits.pnlMarkGuardEnable/pnlMarkGuardMaxDev` 属于真实 schema 漏键；`pricer.quoting.numLevels/baseSpread/baseQty` 属于疑似 dead key 或缺失消费者；其余多为 D1：dynamic/plugin 子树下 generic walker 不识别的键。

需要强调的是，35 条并不能全部简单归为“误报”。统一分为六类：

1. **D1 generic-walker 盲区**：例如 `ui.*`、signals `params`、scanners 公共键。多数键实际被专用路径消费，但 generic walker 不识别。
2. **D2 白名单漏键**：例如 `riskLimits.pnlMarkGuardEnable/pnlMarkGuardMaxDev`、`OqmConfigLoader` 实际读取的 `hard_flat_after_n_new_orders`、`riskFilters.max_open_per_expiry_day`。
3. **D3 schema 认可但 config 未读取**：例如 `use_cross_expiry_corr`、`trade_shock_interval`、`panic_blackout_interval`。
4. **D4 热参-only 消费**：例如 `trade_shock_ticks`。
5. **D5 dead key / 缺失消费者**：例如 `pricer.quoting.numLevels/baseSpread/baseQty`；生产 `StrikeSpreadScanner` 上的 `garch_*/warmup_returns/annualization_factor` 也属于“schema 未按类型收窄”的噪音。
6. **D6 内置类型缺 schema**：例如 `ForwardSpread` 已注册，但 `signalParams()` 无条目。

另有一个测试基础设施问题：`WTSLogger` 默认 `m_logLevel = LL_NONE`；如果测试或校验程序没有显式初始化 logger/handler，`ConfigValidator` 直接写出的日志也可能被吞掉。因此不能只看 `ParseDiagnostics` 计数，也不能假设普通 stdout 一定可见。

生产 futures 段还明确包含：

```yaml
max_cancels_allowed: 500
cancel_buffer: 30
cancel_soft_max: 400
```

---

## 三、最高优先级实现问题

### 3.1 P0（条件触发）：Step 2 删除了全部 gamma expiry 配置

**影响：启用 gammascalp 后，所有 expiry 都会跳过报价计算。当前 composite 生产路径不受影响。**

`b4608e3a` 删除 `_gammaPricer` 时，同时删除了：

```cpp
for (const auto& [exp, ec] : _expiryConfigs) {
    if (ec.enable)
        _gammaPricer->setExpiryConfig(exp, built.gsCfg);
}
```

但该逻辑没有迁入 `StrategyComposer`。

当前状态：

- `StrategyComposer.cpp:56-82` 只解析 `gsCfg`、创建对象并接线 order/time 回调。
- `HftOptionStrategy.cpp:1546-1549` 的 gamma 分支只剩一条创建日志。
- 全库没有业务侧 `setExpiryConfig()` 调用。
- `GammaScalpOptionPricer.cpp:122-126` 在 expiry 未注册时直接 `continue`。

因此，新旧两种 gamma 配置方式都不会产生正常报价。

#### 新自包含 gamma 配置也没有真正实现

`buildPricer()` 始终从独立的 `gsCfgNode` 解析 gamma 参数；调用方传入的是旧顶层 `gammascalp:`，而不是 `pricer:`：

- `StrategyComposer.cpp:56-58`
- `HftOptionStrategy.cpp:1529-1536`

所以：

```yaml
pricer:
  type: gammascalp
  targetGamma: 1500
```

不会从该子树读取 `targetGamma`。方案示例的 `target_gamma/transaction_cost` 与实际 parser 的 `targetGamma/transactionCost` 也不一致。

#### 测试缺口

`test_strategy_composer.cpp:85-113` 只检查返回类型、空能力接口和 `res.gsCfg`，没有检查 expiry 是否注册，也没有执行一次 gamma `computeOurMarkets()`。

#### 必须补的验收

- legacy 顶层 `gammascalp:` 与新 `pricer:{type:gammascalp,...}` 都能加载。
- enabled expiry 确实收到配置。
- 至少一个 expiry 实际生成非空 ourMarket。
- 不允许只检查 `res.gsCfg` 就宣称行为等价。

---

### 3.2 Step 1：ConfigValidator 引入六类 schema 漂移

根因位于 `ConfigValidator.h:160-188`：

```cpp
const bool known = compKeys
    ? compKeys->count(name) > 0
    : (sit != sch.end() && sit->second.count(name) > 0);
```

当组件 schema 和根 schema 都没有该子路径时，`known` 恒为 false。

同时，`dynamic_section` 只豁免精确的：

```cpp
"signals"
"scanners"
"param_ranges"
```

并不豁免：

```text
signals.alpha[].params
scanners[]
predictor.underlying_direction.params.factors[]
```

结果是通用 walker 与专用 validator 相互矛盾：同一个 `weight` 被 `validateSignals()` 接受，却被通用 walker 报 UNKNOWN。

该问题覆盖 2.3 节定义的 D1–D6 六类漂移，尤其集中在：

- D1：signals/scanners/predictor 等动态子树；
- D2：真实消费键未入 `ComponentSchemas`；
- D3：schema 认可但 loader 未读取；
- D5：dead key 未按类型收窄；
- D6：内置 signal 类型缺 params schema。

#### 测试为何是假阴性

`test_config_schema.cpp:113-124` 虽然调用了三个 ConfigValidator 入口，但只断言 `ParseDiagnostics::unknownKeys==0`。ConfigValidator 直接写日志，不增加该计数，因此所有此类误报都对测试不可见。

另有一个基础设施坑：`WTSLogger` 默认 `m_logLevel = LL_NONE`。若测试没有显式初始化 logger/handler，连“直接写日志”的告警也可能不可见。

#### 整改要求

- 未注册子树恢复为“不递归逐键判断”，或为所有递归子路径补齐 schema。
- signals/scanners/predictor 的插件子树只由各自专用 validator 校验，避免双重判断。
- 使用真实生产 params 捕获日志并要求无新增 UNKNOWN，而不是只检查 ParseDiagnostics。

---

### 3.3 嵌套 pricer 配置会被后续热更新覆盖

`PricerConfigLoader.cpp:141-152,208-213` 正确从嵌套 `pricer:` 读取：

- `wgt_*`
- `sticky_base`
- `improve_retreat_ratio`

但策略热参基线仍只从根节点读取，见 `HftOptionStrategy.cpp:248-255`：

```cpp
_wgt_vegaflow = cfg->has("wgt_vegaflow") ? ... : 0.0;
_sticky_base  = cfg->has("sticky_base")  ? ... : 0.5;
_improve_retreat = cfg->has("improve_retreat_ratio") ? ... : 3.0;
```

`sync_param` 同样使用这些旧基线注册，见 `HftOptionStrategy.cpp:1143-1152`。

触发示例：

```yaml
pricer:
  alpha:
    mode: legacy
  wgt_vegaflow: 1.5
  sticky_base: 0.7
```

启动后 pricer 得到 `1.5/0.7`，策略热参成员却保持 `0/0.5`。之后即使只修改一个无关参数，`applyHotParams()` 也会将所有热参整体推回 pricer，见 `HftOptionStrategy.cpp:6076-6112`，导致嵌套值被覆盖。

当前生产仍使用旧顶层权重和 sticky 配置，因此暂未命中；但迁移到方案宣传的新写法后必然出现。

---

### 3.4 Step 4 的 OQM 抽取引入独立风控行为变更

这一节不应简单描述为“重构 bug”。它包含两类问题：

- 真正的行为等价缺陷：非法 `quote_style` 缺省反转、缺 future 节点时安全缺省仍不生效。
- 独立风控行为变更：futures 三个旧“死配置”首次生效。这可能符合原始配置意图，但必须作为独立变更验收，不能混入“纯函数抽取”提交语义。

#### A. futures 的三个旧“死配置”首次生效

旧 futures 解析分支没有读取：

- `leave_outer_orders`
- `max_cancels_allowed`
- `hard_flat_after_n_fills`

新的统一 `OqmConfigLoader.cpp:24,29-30` 对 option/future 都读取。

| futures 配置 | Step 4 前 | 当前 HEAD |
|---|---|---|
| `leave_outer_orders:false` | 忽略，保持默认 true | 生效为 false |
| `max_cancels_allowed:N` | 忽略，0=不限制 | 启用撤单硬上限 |
| `hard_flat_after_n_fills:N` | 忽略 | 达到成交数后 hard-flat |

生产配置实际包含 `max_cancels_allowed:500`、`cancel_buffer:30`，所以重启后实际硬闸约为 470。

该变化可能符合原始配置意图，但必须独立验证：

- 400/470/500 时的撤单和告警行为。
- 同日重启恢复计数后是否会立即接近上限。
- session-stop/purge 撤单是否仍被允许，不能重新制造“新单闸连坐撤单”的事故。

#### B. 非法 futures `quote_style` 的安全缺省反转

旧逻辑：只有 `"paired"` 才进入 paired，其他值均安全落入 buy_sell。

新逻辑 `OqmConfigLoader.cpp:33-37`：只有 `"buy_sell"` 才进入 buy_sell，其他值均进入 paired。

因此 futures 配置写成 `quote_style: typo` 时：

- 旧代码：buy_sell
- 新代码：paired

`OrderGateway.h:73-90` 的 venue 能力门仍会保证期货物理上走普通报单，因此不宜夸大为字段 15 事故必然复发；但 paired intent 对订单跟踪和双边状态仍有影响。

#### C. 缺 future 节点时，安全缺省仍不生效

`OqmConfigLoader.cpp:10-11` 在 null node 时直接返回结构体默认值；而默认仍是：

```cpp
enable_quote_api = true;
quote_style = QS_PAIRED;
```

`HftOptionStrategy.cpp:274-279` 也只在 `orderManager` 存在时调用 parser。

因此：

- `future: {}` 可以得到 futures 安全缺省。
- 完全缺少 `future` 或 `orderManager`，仍是 paired + quote_api=true。

#### 必须补的测试

- option/future 全字段新旧 Golden 等价。
- 缺节点。
- 非法 quote_style。
- futures 中三个此前不读取的字段。
- option-only/future-only 键是否应被允许，需明确规则。

---

### 3.5 SignalHost 忽略预测器 `init()` 失败

`LinearModelDirectionPredictor::init()` 在文件缺失、schema 不匹配、未知特征类型时会返回 false。

但 `SignalHost.h:139-151`：

```cpp
pred->init(udCfg->get("params"));
m_dirPredictor = std::move(pred);
// 仍打印 Direction predictor loaded
```

后果：

- 配置要求“拒绝加载”，实际却持有该 predictor。
- `hasPredictor()` 返回 true。
- UI 显示 `linear_model warmup`，而不是加载失败。
- 继续执行 forecast 发布和校准评估。

现有测试只直接断言 `badPred->init(badCfg)==false`，没有经过 `SignalHost::setupPredictor`。

整改：

- enabled 模型 init 失败时按策略 fail-fast，或明确禁用并进入 error 状态。
- 不保存失败实例，不打印 loaded。
- UI 增加 `load_error`，不能复用 warmup 表示所有非 ready 状态。

从可维护性看，predictor 不应只有一个 boolean `ready`，而应有显式状态机：

```text
not_configured
load_error
schema_error
warming_up
stale
low_confidence
ready_nonzero
```

否则 UI 和运维无法区分“模型没加载”“模型没热身”“模型没信号”。这与 quantbox `SignalManager::checkSignalsOK()` 的显式健康检查思路一致，但当前实现把所有非 ready 状态折叠成了一个 UI 状态。

---

## 四、预测模型的业务逻辑问题

### 4.1 默认及文档示例的 linear_combo 数学上无法发出预测

单因子默认参数：

```text
weight=1
scale_bps=5
clip_abs=3
min_signal_bps=1
```

核心公式：

```cpp
x = clamp(feat, -3, 3) / 5;
raw = weight * x;
```

所以：

```text
|raw|max = 3/5 = 0.6 < min_signal_bps=1.0
```

方案中的双因子示例：

```text
|raw|max = 1.0 × 3/5 + 0.5 × 5/10 = 0.85 < 1.0
```

两者都永远无法越过默认 `min_signal_bps`，最终预测恒为 0。

现有测试通过把 `weight` 调为 2、把 `min_signal_bps` 降为 0.5 避开了该问题，见 `test_signal_predictor_config.cpp:38-55`。

应使用文档默认参数和双因子示例做必然非零的数值测试，并统一 scale/clip/min_signal 的量纲定义。

### 4.2 `vol_change_bps` 不是波动率特征

`LinearComboDirectionPredictor.cpp:83-88`：

```cpp
const double r = (fastMean - slowMean) / slowMean * 1e4;
feat = std::fabs(r) * 0.5;
```

它没有计算 tick/log return、收益率方差、快慢窗口 realized vol 或波动率变化，只是将同一个 EMA 趋势取绝对值后乘 0.5。

问题：

- 与 slope 高度相关。
- 永远非负。
- 下跌 tape 上仍提供正向贡献。
- 名为 vol change，会误导模型训练、权重解释和灰度报告。

应真正实现快慢窗口收益率波动率变化，或在实现前重命名为 `abs_ema_slope_bps`。

### 4.3 非法数值会重新制造特征/权重错位

外层只检查版本、数组长度和特征类型；内层 `LinearComboDirectionPredictor.cpp:24-60` 对非法数值采取静默修复或跳过：

```cpp
fast_sec <= 0.01  → 跳过该 factor
scale_bps <= 0    → 静默改默认值
clip_abs <= 0     → 静默改默认值
全部跳过          → 插入默认 EMA factor
init() 仍返回 true
```

例如两个 weights、两个 signals，其中一个 `fast_sec:0`：

1. 外层等长校验通过。
2. 内层跳过非法 factor。
3. 实际只剩一个 factor。
4. 日志仍按原始 `signal->size()` 报告“2 factors, weights matched”。

如果全部非法，则悄悄运行一个不在模型文件中的默认因子。

`linear_model` 必须采用严格模式：不允许跳过、默认替换或自动补 factor；加载日志按实际物化 factor 数输出，并与 weights 再校验一次。

### 4.4 在线/离线评分口径不一致，零预测还永远计 hit

离线 grid 标定 `test_ema_slope_calibration.cpp:98-109`：

- 每 30 秒采样。
- 只有 `fc.ready && expected_move_bps != 0` 才评分。

生产 `SignalHost.h:173-186`：

- 每次 underlying tick 都评分。
- warmup、stale、低置信度、零预测也全部调用 `onPrediction()`。

更严重的是，`PredictionEvaluator.h:57-60`：

```cpp
if ((predictedMove >= 0 && actualMove >= 0) ||
    (predictedMove <= 0 && actualMove <= 0))
    ++m_hits;
```

当 `predictedMove==0` 时，实际上涨、下跌或不变都会计为 hit。

因此：

- warmup 制造大量“必中”样本。
- stale、低置信度和模型加载失败也会污染命中率。
- 在线 MAE/命中率不能与离线灰度报告直接比较。

应将“预测发布”和“预测评分”分开：发布仍按 tick 清零 stale 预测；评分只统计有效非零预测，zero forecast 单列 coverage。

### 4.5 模型校验只防数量错位，不防顺序和语义错位

quantbox 在 `SignalsPredictor.cc:226-232` 中先构建实际 signal specs，再调用 `checkSignalList()`；`Weights.cc:120-122` 还检查实际特征描述与权重描述一致。

当前 `LinearModelDirectionPredictor.cpp:31-34` 只检查：

- `weights.size()==signal.size()`
- `desc` 如果存在则等长

并且：

- `desc` 可缺省。
- `desc` 后续不参与任何校验。
- 同长度交换特征顺序仍能通过。
- 权重与特征语义错位仍可能发生。

建议优先考虑：

```yaml
signal:
  - { name: slope20, type: ema_slope_bps, weight: 1.0, ... }
  - { name: vol20, type: realized_vol_change_bps, weight: 0.5, ... }
```

让名称、特征规格和权重天然不可分。若保留 Matlab 数组格式，则必须对物化后的 canonical feature ID 与 desc 逐项校验。

### 4.6 模型重复键和数值校验未形成完整防线

目前仓内只有通用 `scripts/check_yaml_dupkeys.py`，没有代码从 `model_file` 自动收集模型路径并调用脚本。Step 3 测试也没有重复键用例。

此外还缺：

- weights、bias、runtime gates 的 finite/range 校验。
- model 根节点和 signal 私有键 unknown-key 校验。
- 模型绝对路径、内容 hash、版本的启动与 UI 回显。

---

## 五、其他明确业务缺陷

### 5.1 配置目标 delta 与实际对冲目标分裂

`pushExpiryHotAware()` 正确使用“hot override 优先，否则 `ec.targ_delta`”，见 `HftOptionStrategy.cpp:5543`。

但 `buildHedgeCtx()` 只读取 `_hotTargDelta`：

- per-expiry：没有 hot 时按目标 0。
- portfolio：只累加热覆盖中存在的 expiry。

见 `HftOptionStrategy.cpp:5951-5965`。

因此只配置：

```yaml
expiries:
  - expiry: 202701
    targ_delta: 100
```

而没有 SETPARAM 时：

- pricer 收到目标 100。
- hedge controller 按目标 0。
- portfolio target 也漏掉 100。

当前生产未配置 targ_delta，因此属于条件性风险，但它是明确业务逻辑缺陷。

### 5.2 能力接口允许为空，但策略使用了错误的空指针守卫

`PricerBundle` 明确允许 `paramsSink==nullptr`，但：

- `pushExpiryHotAware()` 只检查 `mmDriver`，随后解引用 `paramsSink`，见 `HftOptionStrategy.cpp:5532-5570`。
- `setExpiryEnabled()` 同样只检查 `mmDriver`，见 `HftOptionStrategy.cpp:5622-5646`。

自定义 MM pricer 如果只实现 `IStrategyPricer`、不实现 `IExpiryParamsSink`，会在 expiry 初始化或开关时崩溃。

`ComponentCatalog::createPricer()` 在自定义 Catalog 同时缺少目标类型和 composite_mm 时，还会对 `end()` 解引用。

当前内置 composite/gamma 不触发，但“可扩展能力接口”的契约尚未真正成立。

### 5.3 PnL checkpoint 的停机成交假设不成立

`PnlCheckpoint.h:9-13` 和 `PnlTracker.h:91-95` 假设“停机期间无成交，因此 checkpoint position 与柜台一致”。

实盘中，进程退出前的遗留挂单完全可能在停机期间成交。

当前交叉校验 `HftOptionStrategy.cpp:3428-3446` 主要：

- 比较 checkpoint position 与 broker position。
- 不一致时通过 `initPosition()` 修正持仓。

而 `initPosition()` 保留 `m_lastpnl`，所以：

- 持仓可以修正。
- 停机期间新成交造成的 realized PnL 无法由该路径补回。
- 日亏限额仍可能失真。

这是需要通过柜台历史成交查询/回放或明确人工对账流程闭合的高风险边界，不能仅凭当前单测宣称跨重启 PnL 完整恢复。

需要注意，`OrderJournal` 已经提供部分缓解：

- 启动时重建 expected-live / allIssued。
- broker survivor 可归为 known survivor，非本进程订单归为 unknown-live。
- `on_trade` / `on_order` 会记录 fill/done/rejected 事件。

但 `OrderJournal` 是订单生命周期对账工具，不是 PnL 恢复机制。它不会重建停机期间成交的 realized PnL，也不会重建 FIFO ledger。因此上述结论仍成立，只是应表述为“部分缓解 + 未闭环”，而不是“完全无法恢复”。

### 5.4 FIFO restore 不完整

`PnlTracker::restoreState()` 没有恢复或重建 FIFO ledger；而 `initPosition()` 会根据持仓创建对应 FIFO lot。

FIFO 模式下，restore 后仍持有非零 position，但 fresh tracker 的 FIFO 队列可能为空，后续平仓无法匹配旧仓，可能产生虚拟反向 lot。

现有 checkpoint 测试只检查 realized/position/costBasis，没有覆盖“restore 后继续平仓”。

### 5.5 checkpoint 写入不是原子替换

当前直接 `trunc` 写目标文件。进程在写入中被 kill -9 时可能留下半文件，下一次只能 WARN 后丢弃全部状态。

建议：

```text
tmp 写入 → flush → 原子 rename → 保留上一份 known-good
```

### 5.6 CTPLoader 的 fail-fast 仍返回成功码

`52da33fb` 避免了空指针段错误，但符号解析失败时仍 `return 0`。`LoaderRunner.cpp:58` 直接返回该值，因此 shell 看到成功。

合约产物内容门禁可以降低错误部署风险，但不能依赖退出码判断本次 loader 成功。若旧 `.new` 产物未清理，还存在把陈旧产物再次当作本次结果的风险。

建议失败返回非零、loader 前删除旧临时产物、校验产物 mtime/本次运行 ID。

### 5.7 ParamRegistry 接受非法 expiry 后缀

`ParamRegistry.h:56-70` 的 `std::stoul` 未检查完整字符串消耗，因此：

```text
targ_delta:202607junk
targ_delta:202607:extra
```

都会解析为 expiry 202607。若该月份已配置，后续检查也会通过，最终形成实际热值与非法持久化别名。

应检查 `stoul` 的 `pos == suffix.size()` 并限定 expiry 格式。

---

## 六、最近一周业务设计中值得保留的方向

### 6.1 订单发送与撤单通道

`e732f67d` 将 style/venue 路由下沉到发送时，是本周最合理的设计之一：

- OQM 表达“我想发一对/一条”。
- OrderGateway 在发送时决定 quoteInsert 或普通 orderInsert。
- 期货由 venue capability 强制走普通报单。
- resolver 缺失时安全回落普通报单。
- 消除了 OQM 创建顺序与配置时序耦合。

`test_order_gateway.cpp` 覆盖 paired option、paired futures、buy_sell、无 resolver、单边、空腿等 7 类场景，测试与业务故障对应关系较好。

`10c0b94b` 的 purge 模式也符合交易业务：

- 行情 stale 时停止产生新报价。
- 但不能停止撤单维护。
- desired 清空后只产生 cancel。
- 避免 marketFresh 把 refresh/drain 整体连坐关闭。

这是“报价生成”和“订单维护”职责的正确拆分。

### 6.2 人工控制意图与自动恢复分离

`7f651216` 将：

- `enableAll()/disableAll()`：操作员动作，修改 QuoteMode。
- `resumeActive()/suspendActive()`：自动会话/通道动作，只修改 active。

分开是合理的，满足重要业务不变量：

> 重连、午休、session resume 不得洗掉操作员的手工 OFF。

`4b7e1995` 增加 channel gate，也避免了通道断开时 resume 把状态错误洗白成 Normal。

### 6.3 Alpha 显式模式与边界

`ac09ab9f` 的方向正确：

- `off/signals/legacy` 显式模式。
- 工厂失败不静默回退 legacy。
- 信号 warmup、stale、cap。
- VegaFlow、DeltaFlow 分维度表达，减少量纲交叉放大。

这些改动直接针对生产事故根因，而不是为抽象而抽象。

### 6.4 PnL 口径显式化

`cb9f01af` 按用户裁定统一为 preClose：

- 有 preClose 才初始化 tracker。
- 无 preClose 不偷偷换 preSettle 或其他基准。
- 缺失时 WARN 并禁用该合约 PnlTracker。

“缺失合约贡献 0”仍需运营关注，但行为显式、可解释，优于静默换口径。

### 6.5 UI 与运维可观测性

以下改动符合业务需要：

- fills 统一 wall epoch，避免 1970 时间和重复成交。
- BOARD 汇总列化、sticky TOTAL。
- 生效 OQM 配置启动 dump。
- YAML 重复键在杀旧进程前检查。
- UI 安全、事件序号、协议漂移检查。
- 临时 PROBE 在根因确认后移除。
- sprd 实盘计算移植后增加 Composite 转发，并修正实际 SLOW 挂点。

一个需要精确化的观测事实是：MAE 并非完全没有 UI 通道。

- 通用预测打分已在 `AnalysisPanels.tsx:248-267` 的 `PredChips` 中展示 `snapshot.pred.mae`。
- DirectionPredictor 专属字段 `dirPredResolved / dirPredHitRate / dirPredMae` 已存在于后端快照与前端 `types.ts`。
- 但 `HealthPanel` 和 `StatusBanner` 均未展示这些 DirectionPredictor 专属指标。

因此 Step 4 的准确缺口是：

> DirectionPredictor 专属 MAE/命中率字段已存在但未展示；通用 pred MAE 已展示；HealthPanel 尚未整合 pricer/signals/predictor/dirPred 的完整诊断视图。

### 6.6 WtFutuCore U3 提交

`1ba80d21` 的核心业务原则合理：

- 日亏使用 `position×mark + day_cashflow − pos_bod×preclose` 恒等式。
- closeout 活跃时保持单一平仓执行者，避免 halt×closeout 死锁。
- 三条恢复路径收敛公共核。
- 热参原子读写、积压期只降非关键工作、风控和 closeout 不降级。

缺点是单提交涉及 43 个文件，爆炸半径偏大。本报告只审查历史提交，未触碰当前未提交的 WtFutuCore 工作区。

---

## 七、配置装配方案与 quantbox 对照

### 7.1 借鉴正确的部分

#### Composition Root 和组件私有配置

quantbox 的 `ConfigBase::instance()` 和组件 config 对象体现了：

- 组件自己知道如何创建。
- 策略不直接理解全部私有参数。
- 对象创建与运行逻辑分离。

方案将其转成 C++ YAML loader + Composer，方向正确，没有引入 Lua 运行时。

但使用强类型 struct 并不等于类型选择已经强校验。当前 `pricer.type` 仍是运行期字符串 map，未知类型还会回退 composite，必须补上 fail-fast 才能真正超越源项目。

#### 窄能力接口而非策略直接操作具体 pricer

方案按真实调用域划分计算、MM 驱动、expiry 参数和 panic latch，比直接持有 CompositeOptionPricer 更合理。

但 `IStrategyPricer` 当前自身已有 12 个方法，并继承 `IOptionPricer` 和 listener。因此准确结论是：

- 策略调用面更窄：成立。
- 类型契约很小：不完全成立。

不建议为了方法数量再机械拆出更多接口。可以保持现状，等出现第二个真实 MM pricer 后再调整边界。

#### 独立模型文件的生命周期划分合理

将特征规格、权重、bias、输出平滑放在模型 artifact 中，将 warmup、stale、confidence、最大输出、horizon 放在运行配置中，是合理的。

这与 quantbox `MatlabSignalsConfigFile` 的核心思想一致，又避免了 Lua。

#### 明确不做的范围护栏合理

以下决定都能有效控制复杂度：

- 不引入 Lua。
- 不做 include 链。
- 不做日内多模型切换。
- 不引入 LGBM，直到存在真实训练需求。
- 不做运行期 MAE 自动断流。
- 不拆普通 signal/scanner 到多个文件。
- 不做运行期组件热替换。

这些不是功能缺失，而是合理的 YAGNI。

#### 尚未充分吸收的源项目优秀设计

复核后应补充：方案已经吸收了 quantbox 的“组合根 + 模型 artifact + 显式范围护栏”，但有几项优秀机制尚未吸收。这些不应照抄，但值得作为后续演进参考。

1. **模型特征标准化体系**
   `TargetWeights.cc:237-280` 对每个特征使用 `means / stds / mins / maxs`，并做 finite 检查与极值裁剪。当前 `linear_combo` 只有 `scale_bps / clip_abs / bias_bps`，没有 per-feature mean/std 归一化。因此：
   - quantbox 训练出的权重不能直接迁移；
   - `weight × (feature / scale)` 是否等于 bps，取决于训练口径，代码无法强约束；
   - 报告中“统一 scale/clip/min_signal 量纲”只是最小修补，长期应引入与训练一致的 feature normalization schema。

2. **权重与信号描述/状态名的强校验**
   `Weights.cc:42-127` 不仅校验数量，还校验 signal desc、state size 与 state names。当前 `linear_model` 只校验数组等长，`desc` 可缺省且不参与后续校验，同长度交换顺序仍可通过。这里应该吸收“canonical feature ID + desc + state name”的一致性校验思想，而不是只保留 Matlab 式平行数组。

3. **显式信号健康门**
   `SignalManager.cc:106-118` 的 `checkSignalsOK()` 按 `ISignal::isOK()` 统计坏信号数量，并允许阈值判断。当前 predictor 只有一个 boolean `ready`，把 load error、warmup、stale、low confidence 全部折叠。后续应引入显式状态机，而不是立刻复制自动停机。

4. **PredictionHistory / BAD_SIGNAL 的观测闭环**
   `SignalsPredictor.cc:173-197` 有 bad signal 判定；`PredictionHistory` / `PredictionReport` 提供历史与报告。当前项目明确决定“不做运行期 MAE 自动断流”，这是合理 YAGNI，但可吸收其“只观测、不自动停机”的闭环：zero forecast 单列 coverage，MAE/hitRate 按模型版本归档。

5. **typed `ConfigBase` 的类型化创建路径**
   `IOptionPricer.h:37-150` 的 `OPConfigurable::Config::instance()` 提供了强类型 config 到具体 pricer 的创建链。当前 `ComponentCatalog` 是字符串 type map，未知类型还会回退 composite。若未来真的出现第二个、第三个 pricer，更稳的方向不是继续扩字符串注册表，而是吸收 typed Config + instance() 的创建模式。

### 7.2 “拒绝全局注册表”只部分实现

当前仍存在：

- `ScannerFactory::instance()`：`ComponentCatalog.h:62-64`
- `SignalFactory::instance()`：`SignalHost.h:66,103`
- 进程级静态 `predictorRegistry()`：`DirectionPredictor.cpp:128-140`

因此：

- pricer catalog 是实例级。
- scanner catalog 外壳是实例级，但内置创建仍委托全局工厂。
- signal/predictor 仍是进程级注册。

predictor 全局可变注册表还带来：

- 同名覆盖内置类型。
- 并行初始化/回测的数据竞争风险。
- 测试无法反注册、存在顺序污染。
- 与“WITHOUT static globals”的注释不一致。

不建议立刻再引入更复杂的注册框架。可以明确“内置注册表启动后只读，自定义扩展必须经实例 Catalog”；确有并行自定义需求时再实例化。

### 7.3 Scanner `params` 是过早通用化

`ScannerConfigLoader.cpp:42-53` 接受 `params` 下任意数值/bool 键，但全库只有 `MMScanner.h:40-41` 读取一个 `params["min_edge"]`，而 `min_edge` 本来就是公共字段。

结果：

- 顶层和 params 双入口并存。
- 其他 Scanner 不读取通用 params。
- `min_egde` 等拼写错误被接受并静默忽略。
- 没有 per-scanner params 白名单。
- 不支持字符串或嵌套对象，与方案描述不一致。

同时，GARCH 私有字段仍完整保留在通用 `ScannerConfig`，中央 loader 仍显式判断 `type=="GarchScanner"`，并未真正完成“私有参数下沉”。

建议在真实私有参数需求出现前撤回通用 params，或一次性完成 per-type schema、消费者和优先级规则。

### 7.4 文档配置格式与实现漂移

方案 3.3 示例使用：

```yaml
compute:
vol_model:
costing:
target_gamma:
transaction_cost:
```

实际实现使用：

```yaml
blackCalc:
volCurve:
targetGamma:
transactionCost:
```

`ComponentSchemas.h:25-44` 的 pricer 白名单也不包含 gamma 私有键。

因此该示例不能作为可执行目标配置使用。建议文档只保留一套 canonical schema，并用真实配置文件做启动测试。

---

## 八、过度拆分与抽象评价

### 8.1 合理、应保留的拆分

- `StrategyComposer`：组合根职责明确。
- `PricerConfigLoader`：复杂 pricer 参数解析适合独立测试。
- `OqmConfigLoader`：option/future 缺省差异值得独立测试。
- `ExpiryParams/CompositeHotParams`：减少 setter 顺序和热参遗漏。
- 独立模型文件：模型 artifact 与运行配置生命周期不同。
- `ChannelRecoveryController`：session 钩序是关键业务不变量，抽取后可以写顺序测试，D1 已证明其价值。
- `AsyncVolFitter::configure()`：覆盖此前六项手工复制，属于有效内聚。
- `PricerBundle` 的多个 shared_ptr capability view 来自同一 dynamic_pointer_cast，共享控制块，未见双重释放问题。

### 8.2 可以收缩的拆分

`QuotePipelineHost.h:371-376`：

```cpp
static void publishAttributes(const std::function<void()>& f) { if (f) f(); }
static void runPredEvaluatorReport(const std::function<void()>& f) { if (f) f(); }
static void runValueWriter(const std::function<void()>& f) { if (f) f(); }
...
```

这些函数没有业务判断、状态转换、数据转换、可复用算法或独立测试价值，只是将一次函数调用包装成另一次函数调用。

建议保留 `markAndComputePnl`、freshness、risk orchestration 等有业务语义的函数，将透传调用收回策略批处理主循环，不再新增 Host/Manager 层。

### 8.3 Composer 尚不是完整组合根

当前 Composer 更接近若干静态 factory helper：

- 仍直接识别并 downcast GammaScalpOptionPricer。
- 返回具体 OptionPricer2Ptr、GammaScalpConfig。
- Grid、Risk、OTG、OQM、CTG 的创建和顺序仍由策略掌握。
- 自定义 pricer 仍会被强制经过 `parseCompositePricerConfig()`，真正不同的新类型仍需修改 Composer 和 PricerCreateInput。

这不意味着需要立刻继续抽象；相反，应先修复现有行为，再决定是否值得实现完整 StrategyBundle。

### 8.4 HedgeController 热路径开销需要测量

`buildHedgeCtx()` 每次构造大量 `std::function`，并复制 `hedgeCfg`、strings 和整个 `_hedgeLegs` vector。

对于 HFT 热路径，不能仅因“行为等价”就认定为零成本抽象。建议补分配次数和批延迟基准；若无可测收益，优先恢复轻量直接调用。

---

## 九、schema、注册与 ABI 一致性

### 9.1 schema 与实际消费链路的漂移分类

当前的漂移不应笼统归为“白名单认可但没有对应消费”。统一分为六类：

| 编号 | 类别 | 示例 | 当前状态 |
|---|---|---|---|
| D1 | generic-walker 盲区 | `ui.*`、signals `params`、scanners 公共键 | 多数实际被专用路径消费，但 generic walker 不识别 |
| D2 | 白名单漏键 | `riskLimits.pnlMarkGuardEnable/pnlMarkGuardMaxDev`、`OqmConfigLoader.hard_flat_after_n_new_orders`、`riskFilters.max_open_per_expiry_day`、`pricer.batch_validate` | 合法消费键会被 validator 报 UNKNOWN |
| D3 | schema 认可但 config 未读取 | `use_cross_expiry_corr`、`trade_shock_interval`、`panic_blackout_interval` | 白名单允许，但 loader 不读取；运行期消费结构体默认值 |
| D4 | 热参-only 消费 | `trade_shock_ticks` | `sync_param`/热参路径消费，不是 config 直读 |
| D5 | dead key / 缺失消费者 | `pricer.quoting.numLevels/baseSpread/baseQty`；非 `GarchScanner` 上的 `garch_*/warmup_returns/annualization_factor` | 生产配置仍含这些键，但当前类型/路径不消费 |
| D6 | 内置类型缺 schema | `ForwardSpread` | 工厂已注册，`signalParams()` 无条目 |

生产配置包含 `trade_shock_interval:60` 和 `panic_blackout_interval:300`，当前值恰好等于默认值，所以生产暂无数值差异，但配置并未真正按值加载。

### 9.2 自动一致性契约缺失

至少需要自动一致性测试，逐类型验证：

```text
工厂能创建 → schema 认识 → parser 真消费 → 配置后行为发生变化
```

否则 `ComponentSchemas`、`PricerConfigLoader`、`SignalFactory`、`DirectionPredictor` 会继续四向漂移。

### 9.3 ABI hash 未覆盖新增公共头

`OPTION_CORE_HEADERS` 未包含多个本轮新增公共头，例如：

- `IPricerCapabilities.h`
- `StrategyComposer.h`
- `ComponentCatalog.h`
- `ComponentSchemas.h`
- `ConfigDiagnostics.h`
- `PricerConfigLoader.h`
- `OqmConfigLoader.h`
- `LinearComboDirectionPredictor.h`
- `LinearModelDirectionPredictor.h`
- `ChannelRecoveryController.h`
- `QuotePipelineHost.h`

ABI hash 只对该清单逐文件计算，见 `CMakeLists.txt:216-229`，不会递归追踪 include。

因此修改 PricerBundle、predictor 类布局等公共 ABI 后，hash 可能不变，陈旧测试二进制无法按设计报警。

本轮测试是重新构建后通过的，所以不否定当前 22/22 的结果；但未来不能依赖现有 ABI 防陈旧机制。

---

## 十、测试与验收体系的问题

### 10.1 部分测试名称强于实际断言

`test_ctg_purge.cpp:137-139`：

```cpp
MultiMarket asDisabled = desired;
MultiMarket asPurge = desired;
ASSERT_TRUE(check_markets(asDisabled, current)
         == check_markets(asPurge, current));
```

两个输入完全相同，调用同一个纯函数，因此比较天然成立，并未执行 purge/disabled 两条真实分支。

应使用非空 grid 执行真实 `refresh()`，验证 purge 时 myMarket 清空、live current 转化为 UT_CANCEL、drain 只发撤单、stale 期间不重新产生新单。

### 10.2 Gamma 测试验证返回值，没有验证对象行为

`res.gsCfg` 正确不代表 pricer 收到配置。必须增加“构建后执行”的行为断言。

### 10.3 Step 3 验收项缺测试

当前只覆盖正确模型文件能加载并预测，以及 weights/signal 数量不一致返回 false。

未覆盖：

- linear_model vs linear_combo 同输入完全一致。
- desc 顺序错位。
- 模型 YAML 重复键。
- Host init 失败。
- 非法数值参数。
- warmup/stale 不进入在线评分。
- 文档默认参数是否可产生非零预测。

### 10.4 ConfigValidator 测试没有捕获真实日志

必须捕获日志，而不是只看 ParseDiagnostics。真实生产 params 应成为固定测试样本或脱敏 golden。

另一个测试坑是：`WTSLogger` 默认 `m_logLevel = LL_NONE`。若测试没有显式初始化 logger/handler，`ConfigValidator` 直接写出的 WARN 可能不可见。因此推荐两种方式：

1. 注入 `ILogHandler`，把 `om_cmd` 日志聚合成结构化结果；
2. 或让 ConfigValidator 返回 `ValidationResult`，由调用方决定日志与测试断言。

### 10.5 最新重构缺少端到端等价证据

不能仅用快速单测替代：

- composite/gamma 双路启动。
- 热参回放。
- 扫描触发序列。
- 新旧配置端到端等价。
- 撤单限额和日终 purge 行为。

---

## 十一、方案实施完成度逐项判定

| 阶段 | 判定 | 核心原因 |
|---|---|---|
| Phase A | 部分完成 | Loader、值对象已完成；但嵌套配置与热参基线分裂，strict mode 未形成统一实现，所谓 golden-file 主要是手工构造输入和预期值 |
| Phase B | 未完成 | 具体类型直调已移除，但 gamma expiry 配置回归，新 gamma 子树未正确解析 |
| Phase C | 部分完成 | Scanner/Signal 装配已迁移，但仍依赖全局工厂；GARCH 字段仍在通用 ScannerConfig；Scanner params 不具备完整类型语义 |
| Step 1 | 未通过验收门 | 真实生产配置 UNKNOWN 4→35，需按六类漂移 D1–D6 分类治理：generic-walker 盲区、白名单漏键、schema 认可未读取、热参-only 消费、dead key、内置类型缺 schema |
| Step 2 | 存在 P0 回归 | 句柄收敛达成，但丢失 gamma 行为 |
| Step 3 | 部分完成 | 有独立模型文件和共享计算核，但 Host 忽略失败、非法数值可错位、默认模型无输出、在线评分失真、Scanner params 仅演示 |
| Step 4 | 部分完成 | OQM futures 行为变更；诊断仅 OQM 汇总；DirectionPredictor 专属 MAE 字段未展示；HealthPanel 未整合组件诊断视图；无 OQM 等价测试 |

建议将方案文档第 4 行“全部落地”暂时改为：

> 代码已合入；composite 主路径单测通过，gamma、predictor、OQM 边界、真实生产配置校验及端到端等价验收尚未闭环。

---

## 十二、生产暴露矩阵

| 问题 | 当前生产是否直接命中 |
|---|---|
| ConfigValidator UNKNOWN 4→35，需按 D1–D6 分类：generic-walker 盲区、白名单漏键、schema 认可未读取、热参-only 消费、dead key、内置类型缺 schema | 重启后直接命中，造成启动日志污染和真实告警淹没 |
| futures `max_cancels_allowed=500` 首次生效 | 重启后生效；futures 报价启用后直接影响撤单风控，应作为独立风控变更验收 |
| futures 非法 quote_style 落 paired | 当前配置显式 buy_sell，不触发；属行为等价缺陷 |
| gamma expiry 配置丢失 | 当前 composite，不触发；gamma 启用即失效，属功能启用阻塞项 |
| 嵌套 pricer 热参覆盖 | 当前仍使用旧顶层配置，不触发；迁移新写法后触发，属功能启用阻塞项 |
| HedgeController 忽略 config targ_delta | 当前未配置 targ_delta，不触发 |
| SignalHost 忽略模型加载失败 | 当前 predictor off，不触发 |
| 默认 linear_combo 无输出 | 当前 predictor off，不触发；文档示例本身不可用 |
| 零预测永远计 hit | predictor 启用后即污染灰度指标 |
| paramsSink 空指针 | 仅自定义能力组合触发 |
| ABI hash 漏公共头 | 影响后续构建/测试门禁，不是当前交易逻辑故障 |
| PnL 停机期间成交 | 属于重启恢复边界风险；OrderJournal 提供部分对账缓解，但 realized PnL 与 FIFO ledger 未闭环，需柜台成交回放或人工对账闭合 |
| CTPLoader 失败返回 0 | 影响合约更新任务的成功/失败判断，内容门禁可部分缓解 |

---

## 十三、整改顺序建议

整改应按“是否阻塞生产重启 / 是否阻塞某项功能启用 / 是否影响长期维护”分层，不能把所有问题压进一个线性优先级。

### A. 生产重启阻塞项

这些项直接影响当前 `.new` 是否能按“普通重构”上线：

1. 修复 ConfigValidator 递归误报，按 D1–D6 分类治理：
   - D1：generic walker 不进入 signals/scanners/predictor 等专用子树，由专用 validator 返回结构化结果；
   - D2：补齐真实消费键白名单，如 `riskLimits.pnlMarkGuard*`、`riskFilters.max_open_per_expiry_day`、`pricer.batch_validate`；
   - D3：删除或实现 schema 已认可但 loader 未读取的键；
   - D4：把 hot-only 键标注为热参链路键，避免误入 config whitelist；
   - D5：清理 dead key 或补齐消费者；
   - D6：为内置 signal 类型补齐 params schema。
   验收目标不是“无告警”，而是“无新增误报；真实漏键全部补齐”。
2. 对 futures 三个新增生效字段做独立风控验收：
   - 若保留 `max_cancels_allowed=500 / cancel_buffer=30`，明确 400/470/500 行为、同日重启计数恢复、session-stop/purge 撤单豁免；
   - 若要回退，先恢复旧 futures 分支不读取这三个字段。
3. futures 非法 `quote_style` 必须回到安全缺省 `buy_sell`；缺失 future 节点也必须得到 futures 安全缺省。

### B. 上线前 fail-fast 强建议

1. 未知 `pricer.type` 不得回退 composite 后继续运行；应 fail-fast 或显式降级并进入 error 状态。当前生产不触发，但这是配置容错方向硬化项。

### C. gamma / 嵌套配置启用阻塞项

当前生产 composite 不触发，但这两项决定 gamma 和新配置写法能否启用：

1. 恢复 gamma expiry 配置接线。
2. 新旧 gamma 配置都要真实构建并报价，不允许只检查 `res.gsCfg`。
3. 修复嵌套 pricer 配置与热参基线分裂；无关热更新不得重置嵌套值。
4. 统一文档中的 canonical gamma schema 和实际 parser 字段命名。

### D. predictor / 目标 delta 启用阻塞项

当前 predictor off、生产未配置 targ_delta，但这些项决定灰度能否开始：

1. SignalHost 不得保存 init 失败的 predictor；UI 需要 load_error 状态。
2. predictor 引入显式状态机：not_configured / load_error / schema_error / warming_up / stale / low_confidence / ready_nonzero。
3. 修正或重命名 `vol_change_bps`，引入与训练一致的 normalization schema。
4. `linear_model` 不得静默跳过、默认替换或自动补 factor。
5. 评分只统计有效非零预测；zero forecast 单列 coverage。
6. 用 canonical feature ID / desc / state name 校验权重语义，而不只是数组长度。
7. HedgeController 使用与 pricer 相同的 config+hot 合并目标。
8. 模型文件纳入重复键门禁，并记录绝对路径、内容 hash、版本。

### E. 基础设施与扩展契约

1. 补 FIFO restore 后继续平仓测试；checkpoint 改原子写并保留 known-good。
2. 明确停机期间成交的恢复方案：柜台历史成交查询/回放，或显式人工对账告警。
3. 修复 paramsSink 空指针、空 Catalog 和非法 expiry 后缀。
4. 将新增公共头纳入 ABI hash。
5. CTPLoader 失败返回非零，并防止陈旧 `.new` 产物被复用。
6. 建立 schema / parser / factory 三向一致性自动测试。

### F. 可维护性收缩项

1. 删除 QuotePipelineHost 的透传 lambda 包装。
2. Scanner `params` 要么补完整 per-type 语义，要么先撤回。
3. 不再增加接口和 Host 层；等出现第二个真实实现再调整抽象。
4. 将文档状态改为真实验收状态，避免“代码合入=全部落地”。

---

## 十四、最应补的测试清单

1. **Gamma 双格式端到端测试**：legacy 与新子树都断言 enabled expiry 注册并实际产生非空 ourMarket。
2. **真实 ConfigValidator 日志断言**：完整生产配置捕获日志并要求无新增 UNKNOWN；覆盖 scanners、signal params、predictor factors、UI、rate curve、batch_validate、OQM 全字段、ForwardSpread。
3. **策略级配置→热更新测试**：嵌套 pricer 启动后修改无关热参，其余 nested alpha/sticky 配置不得被重置。
4. **OQM 新旧 Golden 等价测试**：option/future 全字段、缺节点、非法 quote_style、futures 三个新增生效字段。
5. **SignalHost 集成失败测试**：文件不存在、长度不符、未知 type、fast_sec=0、NaN/负 scale、重复键；断言 Host 不持有 predictor、UI 显示 load error。
6. **Predictor 数值语义测试**：文档默认参数和双因子示例；上涨/下跌/震荡 tape；linear_model 与 linear_combo 逐 tick 数值一致。
7. **校准门控测试**：warmup、stale、低置信度、init failure 不得进入有效预测命中率；zero forecast 单列 coverage。
8. **Predictor 状态机测试**：not_configured / load_error / schema_error / warming_up / stale / low_confidence / ready_nonzero 必须可区分。
9. **能力组合测试**：只实现 IStrategyPricer、不实现 IExpiryParamsSink；空 Catalog/未知类型返回错误而不是崩溃。
10. **Hedge 配置目标测试**：只有 config targ_delta、没有 hot override 时，per-expiry 和 portfolio hedge gap 必须使用配置值。
11. **PnL 恢复测试**：停机期间成交、restore 后继续平仓、FIFO 模式、checkpoint 写中断恢复。
12. **真实 CTG purge 测试**：非空 grid 执行 refresh/drain，不只比较两个相同纯函数输入。
13. **ABI 防陈旧测试**：修改新增公共头后 hash 必须变化，旧测试二进制必须被明确拒绝。
14. **schema / parser / factory 三向一致性测试**：工厂能创建、schema 认识、parser 真消费、配置后行为变化。

---

## 十五、最终结论

本周代码的主要问题不是设计方向错误，而是：

> 生产事故驱动下，业务修复速度和大规模架构推进速度同时过快，部分提交用单元测试数量替代了跨策略、跨配置、跨重启行为验收。

值得肯定的是：

- 订单和会话修复大多从真实业务不变量出发。
- quantbox 的借鉴总体是“取组合根、组件配置和模型治理之神”，没有照搬 Lua 和 include 体系。
- 多数高风险功能默认关闭，并有较好的可观测性意识。
- 后端与前端现有测试均真实通过。
- Composition Root、Loader、值对象和独立模型文件是合理设计，不应因局部实施问题而全盘否定。

但当前仍存在：

- gamma 路径真实回归。
- 生产配置校验存在 D1–D6 六类漂移：generic-walker 盲区、白名单漏键、schema 认可未读取、热参-only 消费、dead key、内置类型缺 schema。
- futures 风控行为变化，需独立验收。
- 嵌套配置热更新覆盖。
- 模型加载失败被 Host 吞掉。
- 预测特征、默认参数和标定口径问题。
- PnL 停机成交恢复边界；OrderJournal 只是部分缓解，不是完整恢复。
- 全局注册表、通用 params 和 ABI 清单与方案目标不一致。

因此最合理的工程决策是：

> 暂停继续扩展架构，先完成行为正确性与验收真实性整改。当前 `.new` 不宜按普通零变化重构版本直接重启上线；应先修复生产配置校验与 OQM/quote_style 行为，并对 futures 撤单限额的新生效进行独立风控验收。gamma 与嵌套配置问题应作为对应功能启用前的硬门禁，不能只靠“当前没启用”回避。

## 十六、证据与复现附录

### 16.1 代码基线

- 报告代码基线：`0cffcdaf261b7ae8ffc966073e2e54df8473eff6`
- Step 1 前基线：`937d6a64^`
- quantbox 对照目录：`/mnt/d/gf_pc/WonderTrader/quantbox`
- 报告状态：`ready-for-remediation`；不应作为 gate baseline

### 16.2 生产策略 params 抽取

本次只读抽取服务器生产 `config.yaml`，并取实际传给策略的 `strategies.hft[0].params` 做校验。参考流程：

```bash
ssh ubuntu@129.211.5.54 \
  'cat /home/ubuntu/projects/wondertrader/dist/WtRunnerOption/config.yaml' \
  > /tmp/opencode/prod_config_review.yaml

python3 - <<'PY'
import yaml
from pathlib import Path
p=Path('/tmp/opencode/prod_config_review.yaml')
d=yaml.safe_load(p.read_text())
params=d['strategies']['hft'][0]['params']
Path('/tmp/opencode/prod_strategy_params.yaml').write_text(
    yaml.safe_dump(params, sort_keys=False, allow_unicode=True)
)
print('strategy params keys=', len(params))
PY
```

说明：

- 该文件保留在审查机 `/tmp/opencode`，未提交仓库；入库前应先脱敏并确认无账户/连接信息。
- `scripts/check_yaml_dupkeys.py /tmp/opencode/prod_config_review.yaml` 通过，排除重复键干扰。

### 16.3 新旧 ConfigValidator 对比

参考校验器：

```cpp
#include "ConfigValidator.h"
#include "WTSCfgLoader.h"
#include "WTSLogger.h"
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    // 不初始化 logger 时 WTSLogger 默认 LL_NONE，ConfigValidator 日志不可见。
    WTSLogger::init(R"({"root":{"async":false,"level":"debug","sinks":[{"type":"console_sink","pattern":"%v"}]}})", false);
    auto* cfg = WTSCfgLoader::load_from_file(argv[1]);
    if (!cfg) return 1;
    wt_option::ConfigValidator::validateStructure(cfg);
    wt_option::ConfigValidator::validate(cfg);
    wt_option::ConfigValidator::validateSignals(cfg);
    cfg->release();
}
```

编译方式（当前构建树）：

```bash
/usr/bin/c++ -O2 -std=gnu++17 \
  -I/root/wt_src/WtOptionCore -I/root/wt_src/Share \
  -I/root/wt_src/Includes -I/root/wt_src/WTSTools \
  -I/root/wt_src/WTSUtils -I/home/mydeps/include \
  /tmp/opencode/validate_prod_config.cpp \
  -o /tmp/opencode/validate_prod_config \
  -Wl,-rpath,/root/build/rel/WtOptionCore \
  /root/build/rel/WtOptionCore/libWtOptionCore.so \
  /root/build/rel/build_x64/Release/libs/libWtCore.a \
  /root/build/rel/build_x64/Release/libs/libWTSTools.a \
  /root/build/rel/build_x64/Release/libs/libWTSUtils.a \
  -lboost_filesystem -lboost_system -fopenmp -lpthread \
  -lboost_thread -lboost_atomic
```

运行结果：

```text
Step 1 前：UNKNOWN lines=4
当前 HEAD：UNKNOWN lines=35
```

该对比使用的旧版 `ConfigValidator.h` 来自 `937d6a64^`，当前版本来自报告代码基线 `0cffcdaf`。

## 十七、修订结论

本报告 v1.2 已纳入复核审计结论：区分生产重启硬阻塞项、fail-fast 强建议、功能启用阻塞项与长期可维护项；统一 schema 漂移 D1–D6 分类，修正 UI MAE、PnL 恢复边界和 quantbox 对照，并补充证据复现附录。它当前可以作为整改输入，但不应视为终版 gate 文档；若代码继续演进，应以新的代码基线重新审计后再升级为 gate baseline。
