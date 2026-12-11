# 配置体系与策略装配架构改造：最终定案

- **文档日期**：2026-12-10
- **状态**：Phase A / B / C + 第七节收敛与增强批次（Step 1–4）全部落地（2026-12-11，22/22 后端测试 + 8/8 前端测试通过）
- **范围**：`pricer` / `signals` / `scanners` / `orderManager` 配置自描述与组合根装配解耦
- **关联前置**：YAML 重复键校验（`scripts/check_yaml_dupkeys.py`，已上线）、QuoteMode 恢复/会话边界 P0 修复（`7f651216`）

---

## 一、定案总纲（四句话）

1. **保强类型**：保留 C++ 强类型配置结构体与热参体系，**拒绝** Lua `def{}` 字符串反射、全局 `::instance()` 单例注册表、29 方法上帝接口。
2. **解耦合**：用 **3 个窄能力接口 + 1 个参数值对象（`ExpiryParams`）** 切断 `HftOptionStrategy` 对 `CompositeOptionPricer` 的 40 处直调。
3. **抽装配**：新建实例级 **`ComponentCatalog`（组件目录）+ `StrategyComposer`（组合根）**，把 600 行 `setupPricer` 及 scanners/signals 装配从 7017 行的策略主文件迁出。
4. **配置自描述**：**按策略变体一文件（`-c`）+ 组件 `{ type, ... }` 自包含子树 + `ParseDiagnostics` + Golden-file 等价测试**。

---

## 二、现状事实与架构判定（代码实证）

### 2.1 实测数据（2026-12-10 基线）

| 事实 | 代码位置 | 架构含义 |
|---|---|---|
| `_compositePricer->` 直调 **40 处**；`_pricer->`（基类接口）仅 **2 处** | `HftOptionStrategy.cpp` | 策略与做市实现强耦合 |
| `HftOptionStrategy.cpp` **7017 行 / 70+ 方法** | 装配、配置解析、热参重放、会话状态机、对冲、组合单、UI 混居 | 典型 God Class；每加一个组件回归爆炸半径线性增长 |
| `setupPricer()` 约 **600 行** | `HftOptionStrategy.cpp:1484` 起 | 同时解析 composite_mm、gammascalp、OptionPricer2、Fitter，私有参数散落（如顶层 `gammascalp:`） |
| `setupScanners()` 扁平读取所有类型参数 | `HftOptionStrategy.cpp:4497-4520` | `ScannerConfig` 漏抽象：`garch_*` 等非通用参数混进基类；无类型工厂 |
| `SignalHost` + `SignalFactory` 已存在 | `HftOptionStrategy.cpp:4404` | 方向正确，但参数解析未下沉各实现 |
| `enableAll` 副作用已在 P0 修复 | `OptionTradingGrid::resumeActive / suspendActive` | 验证：结构/激活语义与参数配置解耦必须显式建模 |

### 2.2 `_compositePricer` 40 处调用的内聚分布

| 调用域 | 数量 | 典型调用 | 归宿 |
|---|---|---|---|
| 装配（`setupPricer` 内） | 3 | `setBlackPricer` / `setFitInterval` / `setGvvWeightPerExpiry` | 下沉至 `StrategyComposer` 的 pricer 构建函数 |
| 热参/运维参数推送 | ~18 | `setExpirySpread` / `setSprdFut` / `setRiskShift*` / `setAlphaWeights` / `setStickyBase` | 收拢为 `ExpiryParams` 值对象 → `IExpiryParamsSink` |
| 时钟与信号宿主 | ~8 | `setTime` / `setMarketTime` / `getAlphaSignals` / `getRiskSignals` / `triggerOnFill` | `IStrategyPricer` |
| Expiry 生命周期/闩锁 | ~10 | `enableExpiry` / `setExpiryEnabled` / `clearPanicLatch` / `effectiveAlphaMode` | `IExpiryParamsSink` + `IPanicLatchControl` |
| 风控上下文读取 | 1 | `riskTolDelta()` | `IStrategyPricer` |

**关键结论**：
- 切 3 个窄接口即可覆盖全部耦合面，**无需**源项目 `IOptionPricer.h`（29 个虚方法）的上帝接口。
- `gammascalp` 分支 `_compositePricer = nullptr`、热参重放靠判空跳过——当前“强类型直调”已是半残抽象，上多 pricer 前必须解耦。

### 2.3 对源项目 quantbox 的取舍

| 借鉴（神） | 拒绝（形/坏味道） |
|---|---|
| 组合根（Composition Root）：策略主文件不认识组件私有参数 | Lua `def{ 类名, ... }` 字符串反射——运行期才炸、弱类型 |
| `{ type, ... }` 自包含子树——切实现整段替换 | 全局静态 `::instance()` 注册表——多实例/回测并行串台 |
| 配置解析归各组件自己所有（信息隐藏） | `IOptionPricer` 29 方法上帝接口、`black_params` 嵌套反射 |
| 固定装配顺序（Grid → Pricer → Risk → OM → Signals → Scanners） | 引入 Lua 脚本运行时或 `include` 多文件链 |

**我们的自有增量（超越源项目）**：`ParseDiagnostics` 未知键/弃用键告警、YAML 重复键启动拒绝、热参 `hot_params.json` + UI 回显 + ack、Golden-file 逐字段等价测试。

---

## 三、目标架构

### 3.1 窄能力接口（新增 `IPricerCapabilities.h`）

```cpp
#pragma once
#include <memory>
#include <vector>
#include <cstdint>
#include "IOptionPricer.h"

namespace wt_option {

class ISignal;

// ① 策略驱动与信号宿主（收拢时钟/信号/单值查询）
struct IStrategyPricer : public IOptionPricer {
    virtual void setTime(double t) = 0;
    virtual void setMarketTime(uint64_t ms, uint64_t staleMs) = 0;
    virtual std::vector<std::shared_ptr<ISignal>>& alphaSignals() = 0;
    virtual std::vector<std::shared_ptr<ISignal>>& riskSignals() = 0;
    virtual void onFillForShock(const std::string& code, double px, uint32_t qty) = 0;
    virtual double riskTolDelta() const = 0;
};

// ② 参数下发值对象（收拢 ~18 个碎 setter）
struct ExpiryParams {
    double deltaMin = 0.0, deltaMax = 0.0;
    double sprdFwd = 0.0, sprdAtm = 0.0, sprdCorr = 0.0, sprdFut = 0.0;
    uint32_t maxQsize = 0;
    int32_t maxPosStk = 0, maxPosOpt = 0, maxPosFut = 0;
    uint32_t minQuoteQty = 0;
    bool autoClose = false;
    int32_t closePosThresh = 0;
    double targDelta = 0.0, targVega = 0.0;
    // alpha/risk-shift 等全局/热更字段按需同构补充
};

struct IExpiryParamsSink {
    virtual void enableExpiry(uint32_t exp, const ExpiryParams& p) = 0;
    virtual void updateExpiryParams(uint32_t exp, const ExpiryParams& p) = 0;
    virtual void setExpiryEnabled(uint32_t exp, bool on) = 0;
};

// ③ 风控闩锁控制
struct IPanicLatchControl {
    virtual void clearPanicLatch() = 0;
};

// 装配产物句柄：组合根一次交付，策略只持有接口
struct PricerBundle {
    std::shared_ptr<IOptionPricer>       pricer;       // 计算接口
    std::shared_ptr<IStrategyPricer>     driver;       // 时钟/信号宿主（dynamic_pointer_cast 同源）
    std::shared_ptr<IExpiryParamsSink>   paramsSink;   // 参数推送
    std::shared_ptr<IPanicLatchControl>  panicLatch;   // 可空（无闩锁实现为空）
};

} // namespace wt_option
```

- `CompositeOptionPricer` 实现三者（内部转发原 setter，行为零变化）
- `GammaScalpPricer` 按需实现（无对应能力的接口留空实现或空指针，禁止再出现“40 处判空跳过”的隐性空转）
- 策略不再持有 `CompositeOptionPricerPtr _compositePricer` 具体类型成员

### 3.2 实例级组件目录与组合根

```cpp
class ComponentCatalog {   // 每策略实例一份，非全局单例
    // pricer:  type → (node, ctx) → PricerBundle
    // scanner: type → (sCfg, diag) → shared_ptr<IScanModule>
    // signal:  复用现有 SignalFactory，补各 Signal 自有 loadConfig
};

class StrategyComposer {   // 唯一认识各组件具体装配的模块
public:
    static StrategyBundle build(const StrategyConfig& cfg, FactoryContext& ctx);
    // 固定顺序：Grid → Pricer(含Fitter订阅) → Risk → OTG/OQM → Signals → Scanners
};
```

- `HftOptionStrategy` 只保留：行情/事件回调路由 + 交易状态机 + Composer 交付的组件句柄
- 新增 pricer/scanner/signal = **实现类 + 自有 `loadConfig` + Catalog 注册一行**，策略主文件零改动

### 3.3 配置组织（按策略变体一文件，无 include 链）

- **按部署变体选文件**：`-c config_mm_ag.yaml` / `-c config_gammascalp.yaml`（公共片段用 YAML 锚点 `&anchor` / `<<:` 或生成脚本，**不引入 include 链**）
- **单文件内自包含子树**：

```yaml
pricer:
    type: composite_mm
    compute: { slow_interval_sec: 60, min_interval_sec: 0.02 }
    vol_model:
        curve_type: gvv
        curve2_type: power
        volcurve_weight: 0.5
        fitter: { enable: true, start: "08:50:00", end: "15:59:00" }
    costing: { spread_fut: 10.0, spread_atmvol: 0.1, spread_corr: 0.0 }

# 切换实现时整段替换（原顶层 gammascalp: 私有键收归此处）
# pricer:
#     type: gammascalp
#     target_gamma: 1000.0
#     transaction_cost: 0.0005

signals:
    - { type: toxicity, enable: true }
    - { type: pnl_limit, enable: true, max_loss_per_day: 100000 }

scanners:
    - { type: mm, enable: true, min_profit: 0.01 }
    - { type: strike_spread, enable: true, min_edge: 0.5 }
```

- **热参边界**：
  - **结构字段**（`type`、组件列表、曲线类型）：改配置 + 重启生效，**不热更**
  - **数值字段**（sprd、阈值、max_pos、targ_delta）：沿用 `SETPARAM` + `hot_params.json`（Composer 装配完成后 replay）

---

## 四、三道配置防线（超越源项目的自有增量）

1. **重复键启动拒绝**：`wt_restart_option.sh` 在杀旧进程前跑 `scripts/check_yaml_dupkeys.py`（已上线，坏配置拒绝重启、旧进程续跑）
2. **`ParseDiagnostics`**：各组件 `loadConfig(node, diag)` 统一上报未知键 / 弃用键 / 默认值兜底——启动 WARN 可见，strict 模式拒绝启动（杜绝 Lua `def{}` 静默吞键）
3. **Golden-file 等价测试**：旧解析路径 vs 新子树路径，逐字段断言强类型配置结构体相等——零行为漂移才放行

---

## 五、实施路线与验收门

| 阶段 | 内容 | 验收门 |
|---|---|---|
| **Phase A：纯收拢（无行为变化）** | ① 落地 `ParseDiagnostics` + 存量配置未知键 WARN ② 定义 `ExpiryParams`，热参重放 18 个 setter 收拢为 1 个方法 ③ `setupPricer` 内 3 处装配调用收进 `buildCompositePricer()` 独立函数 | Golden-file 逐字段相等；后端 18/18 测试过；生产行为零变化 |
| **Phase B：Pricer 解耦 + 抽装配层** | ① 落地 3 个窄接口，策略 40 处直调全部切换 ② `pricer: {type, ...}` 子树 + 兼容垫片（旧扁平/顶层 `gammascalp` 打弃用 WARN）③ `ComponentCatalog` + `StrategyComposer` 接管 pricer 装配 | 策略内 `_compositePricer` 清零；composite_mm 与 gammascalp 双路启动/热参/回放等价 |
| **Phase C：Scanner/Signal 自描述** | ① `ScannerFactory` + 各类 `loadConfig`；GARCH 参数从通用 `ScannerConfig` 下沉到实际使用者 ② Signals 解析下沉各实现 ③ Composer 统一全部装配顺序 | 新增 scanner 零改策略文件；扫描触发序列回放一致；策略主文件净减 ~1000 行 |

每阶段独立提交、独立部署验证（收盘/午休窗口），遵循 AGENTS.md 原生构建与测试门禁。

---

## 六、明确不做（范围护栏）

- 不引入 Lua 配置或表达式脚本运行时
- 不做运行期组件热替换/热加载插件（结构参数一律重启）
- 不改任何定价/报价/风控数值逻辑（GARCH 仅挪配置归属，不改计算）
- 不重构单体 `OptionQuoteManager` / `OrderGateway`（发送解耦已稳定）
- 不做多文件 `include` 配置链

---

## 七、收敛与增强批次：最终实施方案（2026-12-11 锁定）

Phase A/B/C 实施后经代码复核与源项目 `signals/SignalsConfigFile.h`、`MatlabSignalsConfigFile.h`、`SignalsPredictor.cc` 查证，锁定以下最终方案。普通交易/风控信号内联在主配置；**预测模型的「特征规格 + 权重」一体化独立文件**。

### 7.1 配置分层定案

| 配置对象 | 位置 | 对齐源项目方式 |
|---|---|---|
| 交易/风控信号（Toxicity / PnlLimit / VegaFlow / DeltaFlow / RollEma / AtmSig 壳） | 主配置 `signals:` 内联 `{ type, enable, params }` | 同 `panic_signal = def { SigSignVol2Spec, ... }` |
| 扫描器 | 主配置 `scanners:` 内联 `{ type, enable, params }` | 同 `scanners = ScannerVec { ... }` |
| OrderManager | 主配置 `orderManager: { option, future }` | 同 `option_om / future_om`（保持类型级，不上工厂） |
| **预测模型**（DirectionPredictor） | **独立模型文件** `model_file`（特征规格 + 权重同文件）+ 主配置仅写运行门控 | 对齐 `MatlabSignalsConfigFile`（`desc + constantWeight + weights + signal.input` 同文件） |

**独立模型文件格式**（示例 `generated/models/cu_dir_v1.yaml`）：
```yaml
version: 1
desc: ["ema_slope_20s", "vol_chg_20s"]   # 特征名（与 signal/weights 等长）
bias_bps: 0.0                             # 对应 constantWeight
weights: [1.0, 0.5]                       # 对应 weights
signal:                                   # 对应 signal.input 特征规格
    - { type: ema_slope_bps,  fast_sec: 20, scale_bps: 5.0,  clip_abs: 3.0 }
    - { type: vol_change_bps, fast_sec: 20, scale_bps: 10.0, clip_abs: 5.0 }
output_ema_sec: 20.0
```
> 特征量纲（2026-12-11 定稿 #6）：`vol_change_bps` = `std(r_1s, fast) - std(r_1s, slow)`，单位为 1 秒对数收益率标准差之差（bps，慢窗 = 4×fast_sec，跨秒缺口按 r/√dt 归一化，缺口超过慢窗则清空历史）。稳态趋势下 std≈0，与 `ema_slope_bps` 不共线。
**主配置引用**：
```yaml
predictor:
    underlying_direction:
        enable: true
        type: linear_model
        params:
            model_file: "generated/models/cu_dir_v1.yaml"
            max_abs_bps: 5.0
            min_confidence: 0.6
            warmup_sec: 300
            horizon_sec: 30
```
**防护**：启动强校验 `desc.size() == weights.size() == signal.size()` 且每个 `signal[i].type` 受支持，不一致拒绝加载并打 ERROR（杜绝跨文件特征/权重错位）；模型文件纳入 `check_yaml_dupkeys.py`。保留内联 `factors + weights` 便捷模式供测试/小策略。

### 7.2 四项收敛工作

1. **配置校验单权威化**
   - 现状问题：`ConfigValidator`（`HftOptionStrategy.cpp:754-756` 静态 schema 表）与 Phase A/C 新增 `checkUnknownKeys`（`PricerConfigLoader` / `ScannerConfigLoader` / `SignalHost`）双权威并存。
   - 定案：`ConfigValidator` 只管策略根骨架（通道/expiries/全局段）；组件私有键归各组件 `allowedKeys()` 自描述；删除 Loader 内重复列表，补防漂移单测。
2. **策略句柄收敛 + Fitter 配置内聚**
   - 策略 7 个 pricer 相关成员（`_pricer/_blackPricer/_mmPricer/_expiryParamsSink/_panicLatchControl/_gammaPricer/_pricerMode`）收敛为单一 `PricerBundle _pricerBundle` + `pricerType` 字符串。
   - `_gammaPricer` 专属接线迁入 `StrategyComposer::buildPricer`（回调注入 hedge 执行器）；`_blackPricer` 所需配置经 `PricerBuildResult.optionPricer2Config` 值传递。
   - 新增 `AsyncVolFitter::configure(const OptionPricer2Config&)`，删除策略层 6 行逐字段拷贝。
3. **一体化独立预测模型 + Scanner `params` 子树**
   - 新增 `LinearModelDirectionPredictor`（`type: linear_model`），读 `model_file` 并强校验长度；重构 `LinearComboDirectionPredictor` 共用预测计算核。
   - `ScannerConfig` 增加 `params` 通用子树（YAML 标量/嵌套键值），各 Scanner 构造时读取私有参数，不改框架结构体。
4. **适配收尾**
   - `OrderManager` option/future 解析抽出 `parseOqmConfig(node, isFuture)` 纯函数（留在策略外，行为等价）。
   - UI（`HealthPanel` / `StatusBanner`）回显 `pricerType`、生效 alpha/risk 信号列表与权重、predictor 类型与 `confidence / noise_bps / MAE`（仅观测，**不做运行期自动断流门禁**）。
   - 启动日志输出 `ParseDiagnostics` 汇总行（unknown/deprecated 计数）；补内置 Signal/Predictor 注册完整性单测；文档与示例配置同步。

### 7.3 执行顺序与验收门

| 步骤 | 内容 | 验收门 |
|---|---|---|
| **Step 1** | 配置校验单权威化（7.2-1） | 生产 config 校验结果与收敛前一致；防漂移单测通过 |
| **Step 2** | 策略句柄收敛 + Fitter 配置内聚（7.2-2） | 策略无具体 pricer 类引用；20+/21+ 全量回归过 |
| **Step 3** | 独立预测模型文件 + Scanner `params`（7.2-3） | 等长校验/错位拒绝/重复键拒绝测试过；`linear_model` 与 `linear_combo` 同输入预测一致 |
| **Step 4** | OQM 解析抽取 + UI 回显 + 文档收尾（7.2-4） | `npx tsc -b` + vitest 通过；部署 `.new` md5 校验 |

### 7.4 明确不做（补充护栏）

- 不做源项目 `SignalsPredictor` 的日内分时段多模型切换（`activation_time`）
- 不做运行期 MAE/标定自动断流门禁（标定门禁放在离线回放/CI）
- 不引入 LGBM 外部模型（待有真实离线训练需求再扩展）
- 不让普通交易/风控信号或 Scanner 拆独立文件
