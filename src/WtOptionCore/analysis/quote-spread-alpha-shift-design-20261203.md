# 报价中心、价差与 alpha 移位设计方案 v2（复核修订版）

> 日期：2026-12-03 ｜ 状态：v2 复核定稿；E1 为本轮实施范围，E2/E3 未授权直接启用
> 源项目参照：`/mnt/d/gf_pc/WonderTrader/quantbox/quantbox/strategy/optioncore/CompositeOptionPricer.{cc,h}`
> 现版：`wondertrader/src/WtOptionCore/CompositeOptionPricer.cpp`
> 前置：②b total-shift 钳制已上线（`d3ff5779`）。v1 的 P1/P2/P3 推荐顺序作废。

## 1. v2 复核结论

v1 的 `quoteCenter = theo + shift` 代数方向正确，但以下原结论不成立：

1. **最终价差恒为 `2×cost`**：只能保证进入 sticky/teenie/trade-shock/rounding 前的理论价差。
2. **大 shift 只会让报价更被动**：正 shift 使 bid 更激进、ask 更被动；负 shift 相反。
3. **②c 与现有后处理天然兼容**：逐边 teenie 可在一边保持远离市场、另一边被拉回市场时重新制造宽价差。
4. **②c 是独立行为修复**：保留②b 的 ±halfSpread 钳制时，它主要是代数重构；行为变化来自随后放宽 shift。
5. **②a-1 删除 vega 或除固定 ref_vega 即可完成 vol 量纲纯化**：均不成立。
6. **120s→300s 可降低 VegaFlow 幅度**：`getSum()` 是衰减累计和，延长半衰期还会提高稳态幅度。
7. **源项目与现版逐字一致、唯一差异是 alpha 权重**：源项目 teenie 示例配置同样启用；成本公式的 put 交叉项也存在 signed/abs delta 差异。
8. **XML 默认权重为零等于源项目生产从未启用**：默认值不能证明所有部署的运行配置。

因此，**不得按 v1 直接移除②b，也不得把上限直接放宽为 `3~5×cost`。**

## 2. 今晚生产实证（2026-12-03 夜盘）

生产进程加载的是插件路径，启动日志明确包含：

```text
Alpha signal loaded: VegaFlow weight=0.35
Alpha signal loaded: FrontFutSkew weight=0.25
Alpha signal loaded: DeltaFlow weight=0.2
Alpha signal loaded: AtmSig weight=0.15
Alpha signal loaded: RollEma weight=0.05
```

21:27:59 重启后的 ShiftClamp 限频日志样本（1866 条、42 个合约）：

| 指标 | 数值 |
|---|---:|
| `abs(shiftRaw)/cost` 中位数 | 16.88 |
| P90 | 51.83 |
| 超过 `3×cost` | 85.6% |
| 超过 `5×cost` | 78.6% |
| alpha 与 adj 异号 | 61.7% |

结论：

- ②b 已阻止前置 spread 爆炸，但大量计算样本持续饱和，alpha 近似退化为方向开关。
- 不能由 `alpha.total` 断定 VegaFlow 是唯一贡献源，必须记录每路信号的加权价格贡献。
- 异常不再只来自 alpha。例如深虚值 C.120000 出现 `cost=0.3、alpha=-0.5、adj=1.1、ddAdj=-25.6`，主要由 ddAdj 主导。
- `P.94000` 的目标报价为 `2488/2524`，同时日志 cost≈15，证明最终价差会偏离理论 `2×cost`；同一快照实际卖单仍为 2552，目标报价与实际 resting orders 必须分别验收。

## 3. 源项目对照：保留可验证事实，撤回过度推断

| 维度 | 源项目 quantbox | 现版 WtOptionCore | v2 结论 |
|---|---|---|---|
| vegaflow 累积 | `sign×√size×vega_source×maturity_source` | 插件 VegaFlow 相同 | 公式相似，但 tick 批处理/量纲口径仍需独立核验 |
| alpha 公式 | `vega×vega_total + delta×delta_total` | 相同 | 一致 |
| vega 单位 | `/100`，元/vol 点 | `/100` | 一致 |
| cost | 交叉项使用 `abs(delta)` | 交叉项使用 signed delta | **put 且 corr≠0 时不同，本轮不改公式** |
| 地板 | `max(0, cost∓shift)` | ②b 前相同 | 相同公式不代表适合当前全部后处理 |
| alpha 默认权重 | XML 默认全 0 | struct 默认 0；生产插件显式启用 | 只能证明默认差异，不能推断源项目生产值 |
| teenie | property 注册注释，但功能与示例配置可启用 | 生产启用 | **不是“源项目停用、现版新增”** |
| tick 输入 | 源项目逐笔回调 | 现版 async 批内按合约保留最后 tick | flow 事件语义不同，E3 必须先核验 |

另有两个现版特有限制：

- fallback 硬编码 VegaFlow/DeltaFlow 在当前模块中没有完整更新链，不能与生产插件路径混为一谈。
- `EMAFilter::getSum()` 只在 `update()` 时衰减；无新事件时不会随墙钟自动老化，且 async 批去重会影响流量样本。

## 4. 正确的报价分层与不变量

### 4.1 定义

```text
baseCost   = __getOptionCosts(...)
halfSpread = max(baseCost × widen × intensity,
                 (0.5 + sticky_base) × tick)
shiftRaw   = alpha + adj + ddAdj                 // E1 保留
shift      = clamp(shiftRaw, -halfSpread, +halfSpread)
quoteCenter = theo + shift
rawBid      = quoteCenter - halfSpread
rawAsk      = quoteCenter + halfSpread
```

在 `halfSpread>0` 且不考虑后处理时：

```text
rawAsk - rawBid = 2×halfSpread
rawBid < rawAsk
```

这与当前②b展开式等价，**不是取消安全上限**。

`quoteCenter` 是执行报价中心，不回写基础 `theo`，不参与 Greeks、波动率曲线或信号输入。alpha 可解释为预测性移位；adj/ddAdj 是库存/风险报价移位，三者不能都称为新的公允价。

### 4.2 最终报价不承诺恒定宽度

以下步骤均逐边改变价格：

1. sticky 保留旧 bid/ask；
2. tick rounding；
3. trade-shock back-away；
4. teenie `bid≤mktBid+tick`、`ask≥mktAsk-tick`；
5. CTG 第二定价源逐边取更优价。

因此验收对象分为：

- `rawBid/rawAsk`：理论报价；
- `desiredBid/desiredAsk`：策略最终目标报价；
- `orders`：实际 resting orders。

固定理论宽度、自由中心移位、teenie 被动约束三者不能无条件同时成立。

### 4.3 teenie 反例（今晚 P.94000 静态演算）

取 `theo=2518.5、halfSpread=15、市场=2498/2524、tick=2`：

| 策略 | shift | teenie 前 bid/ask | teenie 后估算价差 |
|---|---:|---:|---:|
| 当前②b | -15 | 2488.5 / 2518.5 | 33.5 |
| 无界②c | -159.7 | 2343.8 / 2373.8 | 178.2 |
| cap=3×halfSpread | -45 | 2458.5 / 2488.5 | 63.5 |
| cap=5×halfSpread | -75 | 2428.5 / 2458.5 | 93.5 |

teenie 将 ask 至少抬到 `mktAsk-tick=2522`，bid 不变。故 v1 的 P1/P2 不能直接上线。

### 4.4 最终安全不变量

所有价格变换后、写入目标市场前必须检查：

```text
所有参与计算的价格和 halfSpread 均 finite
quoteCenter、rawBid/rawAsk 合法
最终同时存在双边时 bid < ask
价格满足 tick/最低价及下游涨跌停约束
```

若最终 `bid>=ask`，本轮采用**整对撤下并记录 QuoteCrossGuard**，不依赖 OQM STP 静默跳过整次更新。单边 QM_CLOSE 不受影响。

## 5. E1：本轮实施（安全结构、观测与回归）

### 5.1 ②c 等价结构重构，保留②b

- 用纯函数生成 `quoteCenter/rawBid/rawAsk`。
- `halfSpread` 明确包含 widen、intensity 和 tick floor。
- 保留 `shift=clamp(shiftRaw, ±halfSpread)`，不引入无界窗口。
- E1 的 `__computeBidAndAsk` 及后两次 rounding **保留基础 theo 参考**，确保②b范围内的取整行为不变；改用 `quoteCenter` 取整列入 E2，与放宽 cap 原子实施。
- 不修改期货腿的报价结构，本方案当前仅覆盖期权主定价源。

### 5.2 被动性与最终交叉保护

- 额外 passivity cap 的触发依据从“仅 L3 delta/vega shift”改为“本次总 shift 非零”，避免漏掉 alpha、ddAdj、risk2/cov。
- teenie 后继续执行 `bid≤mktAsk-tick`、`ask≥mktBid+tick`；一跳市场中优先避免 marketable touch。
- 双边写盘后再次检查 `bid<ask`，若交叉则整对撤下并限频告警。
- CTG `values(0)/values(2)` 合并后、`check_markets` 前再次执行同一整对擦除；空 desired 走正常 CANCEL，避免多源合成交叉后由 OQM STP 跳过更新而遗留旧单。

### 5.3 可观测性

新增限频日志：

- `AlphaDiag`：每路信号的原始 vega/delta 调整、权重及**加权后的价格贡献**，同时记录 alpha vega/delta/total 汇总；诊断载荷有界、汇总采用紧凑数值格式，不得超过 logger 固定缓冲。
- `ShiftClamp`：保留现有限频语义。
- `SpreadDiag`：补充 quoteCenter、raw 与主定价源最终 `pricer` 价格，诊断口径覆盖 teenie 后结果；CTG 合并后的实际 desired 由 CTG guard 与 UI 快照验收。
- `QuoteCrossGuard`：最终双边交叉时记录 bid/ask、market、center 并整对撤下。

日志是采样诊断，不用日志条数替代真实触发次数。

### 5.4 本轮明确不做

- 不移除②b，不把 cap 放宽为 `3~5×cost`。
- 不分离/启用新的 alphaCap、riskCap、最终市场包络参数。
- 不修改信号公式、权重、窗口、EMA、async 批处理或 volume 口径。
- 不修改成本公式的 put/corr 语义。
- 不修改期货腿地板逻辑、CTG 第二定价源合并规则和 OQM 撮合行为。

## 6. E2：后续行为变更（必须回放后单独授权）

### 6.1 分离 alpha 与风险预算

```text
alphaShift = clamp(alpha, ±alphaCap)
riskShift  = adj + ddAdj       // 各分量需独立校准和上限
centerRaw  = theo + alphaShift + riskShift
```

- alphaCap 不随 toxicity widen 自动放大。
- ddAdj、risk2 和乘 greek 后的实际价格调整都需独立归因。
- 最终 safety cap 可限制总 center，但若截断风险需求必须告警并进入既定风险处置，不能静默视为已降险。
- 约束冲突时优先衰减 alpha，不静默削弱降险方向。

### 6.2 市场包络与最终宽度

- cap 同时考虑 baseCost、tick、theo 与 market mid/best bid/best ask，而非只看 theo。
- 若要求 teenie 后仍保持目标宽度，必须联合调整中心和两侧，不能继续逐边独立钳制。
- 放宽 cap 时，所有 rounding 同步改用 `quoteCenter`；不得先改取整参考再补市场约束。
- 无可行中心时，需明确放宽 halfSpread、整对撤下或显式授权 touch；不得隐式吃单。
- 结构切换需处理 sticky 旧报价 generation，不能假设新公式立即反映到全部目标价。

## 7. E3：信号量纲与窗口研究（不在本轮实施）

当前 VegaFlow 的跨合约形式为：

```text
V_target × EMA(sign_i × √size_i × V_source_i × T_source_i)
              × targetMaturityScaling
```

- 删除 source vega 只能减少一个缩放因子，不会自动变成无量纲流或 vol 点。
- 除固定 ref_vega 仍是 vega² 的缩放版本；除 target vega 又会消去目标 vega，均不等于 v1 宣称的线性纯化。
- 真正的 vol shift 需要 `Δσ_points = κ × orderFlowImbalance`，再用 `vega×Δσ_points` 得到价格；κ 必须由历史冲击/IV 变化标定。
- 若保留启发式价格 alpha，应承认其经验量纲，用参考 vega、期限、流量完整归一并回放定标。
- `getSum()` 的稳态幅度与半衰期相关，120s→300s 在恒定事件流下约放大 2.5 倍；空闲衰减、批去重、跨 session warmup 也必须先定义。
- 生产调参入口为 `signals.alpha[].params.window_sec`，不是 fallback `pricer.vegaflow_window`。

## 8. 验证与发布门禁

### 8.1 单元测试

至少覆盖：

- shift 为 `0、±0.5C、±C、±10C`；
- ②b范围内旧展开式与 quoteCenter 公式等价；
- 正/负大 shift 下 teenie 单边截断与最终宽度；
- 一跳市场的 marketable touch 防护；
- sticky/rounding/trade-shock 后最终 `bid>=ask` 整对撤下；
- alpha 与 adj/ddAdj 异号、深虚值低成本、非法/非有限输入。

### 8.2 回归与回放

- 现有 `ctest 12/12 + test_replay_benchmark` 仅为基础回归；性能 benchmark 不是报价正确性证据。
- 跑既有 golden replay，确认非目标结构无漂移。
- 使用插件 alpha + teenie 的临时生产形态配置，对②b基线和新实现比较 signals/目标报价/日志。
- E2/E3 另需真实经济数据 A/B：最终中心/宽度、与 best bid/ask 距离、touch/吃单、STP/涨跌停拒绝、成交率、成交后 markout、降险成交占比、库存回归和撤改单频率。

### 8.3 生产验收

- 仅 E1 通过上述测试后部署；E2/E3 不随本次发布开启。
- 检查 `Alpha signal loaded` 清单、库 hash、channel readiness。
- 用 `AlphaDiag/SpreadDiag/QuoteCrossGuard` 与 UI 快照联合验收；QM_CLOSE 与 QM_AUTO 分开统计。
- 同时检查 desired `obid/oask` 和实际 orders，保留②b二进制作为回滚版本。

## 9. E1 实施与验证记录（2026-12-03）

本轮实际落地：

- `QuoteRiskHelpers` 新增 centered-quote、finite、anti-touch 和 crossed-quote 纯函数。
- `CompositeOptionPricer` 保留②b cap 与基础 theo rounding，改为 `quoteCenter±halfSpread`；增加总 shift anti-touch、最终交叉整对撤下、非法输入保护。
- `AlphaDiag` 输出每路信号加权后价格贡献；`ShiftClamp/SpreadDiag` 增加 raw/desired/market/teenie/passivity 字段。
- E2 的独立 alpha/risk cap、市场包络和 E3 的信号公式/窗口均未实现、未开启。

验证结果：

1. 公共头文件变更后同步重编库及全部测试二进制；`ctest 12/12` + `test_replay_benchmark` 通过。
2. 新增纯函数用例覆盖②b范围代数等价、大 shift 穿越 theo、teenie 将 raw 30 放大到 final 178.2、一跳市场 anti-touch、NaN/零 halfSpread 和 crossed predicate。
3. 插件 alpha + teenie 的生产形态配置回放 804,998 tick：五路 `AlphaDiag` 正常；`QuoteCrossGuard=0`、`QuoteInputGuard=0`、`OQM STP=0`、hard anomaly=0。
4. 同一②b库重复回放的成交集合也会变化，证明该配置存在异步时序不确定性，不能把逐笔成交 diff 当作本次行为回归结论。
5. 完整 3,184,988 tick structural replay 中，②b与E1的 extract 直接比较完全一致。仓库 11-13 旧 golden 在②b与E1上出现同一既有漂移，故未以该陈旧基线 re-baseline，也未把其误判为E1回归。

6. 23:03 在生产部署 `ad0fc57d`（库 hash `950c750dd81ae6fd6c770a81d95b9fd5`，PID 2151404），`channel_ready` 与 `Recovery complete` 成功；23:05 生产 `AlphaDiag` 已输出，启动后未见 `QuoteCrossGuard/QuoteInputGuard/OQM STP`。部署在夜盘收盘后，market-stale 停报价符合预期；日亏超限在当天 09:32 已存在，并非本次发布引入。下一交易时段仍需继续观察 desired/orders 和最终价差。
7. 补充静态审查后：CTG 多源合并后增加同一整对擦除，单测验证空 desired 经 `check_markets` 进入 CANCEL；②b clamp 提取为被生产实际调用的纯函数并覆盖 `±10C`；AlphaDiag 限制载荷并压缩数值格式；QuoteInputGuard 使用独立限频表；Composite 日志的 `pricer=` 与 CTG/UI 的实际 desired 明确区分。修正版再次通过 13/13、804,998 tick 生产形态回放及完整 structural extract 对比。
8. 23:24 将补充审查修正版 `1d2958a5` 部署生产（库 hash `9b1f652e3ad18be057e34933a9b387a4`，PID 2157171），`channel_ready` 与 `Recovery complete` 成功。上一版 E1 备份为 `libWtOptionCore.so.bak-20261203-e1multi`，最初②b回滚包仍保留为 `libWtOptionCore.so.bak-20261203-e1quote`。

E2 的经济性 A/B 尚未完成，不得据此宣称成交率或 PnL 改善；E1 的目标仅是等价结构、诊断与安全不变量。
