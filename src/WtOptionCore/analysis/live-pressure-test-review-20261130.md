# 11-30 首个交易日压力测试：事件复盘与问题清单（复核修正版）

> 背景：热参数批次 1-3（`33cd62ea`/`ce84a8c3`/`4eebe6dc`）部署后的首个交易日。
> cu 开盘 +4% 趋势（89000→92590），SimNow 仿真环境。
> 本文经**源码 + 上周日志双重复核**修正——初判 16 项中 13 项属实、3 项原判有误
> （① 的机制、④ 的根因、⑯ 的细节，见 §3 修正记录），修正后新增 2 个环境无关
> P0。复核过程同时推翻了两个 grep 假阴性（GBK 编码）。
> 仅分析与清单，未动代码。

## 1. 事件时间线（2026-11-30，生产 129.211.5.54）

```
09:00  开盘 +4% 趋势，改价爆炸（全天 ordersSent 20136 / cancels 17717 / fills 2436）
09:05  首条 CTP:平今仓位不足(50)——报价/减仓通道开始失效（全天 353 次）
09:16  OQM stuck 峰值 82/min → 回落；ghost 多层累积（live 峰值 674，max 40 层）
09:25  vega -40051（限 1 万，4 倍）、pfDelta +299.5（限 40，7.5 倍）、pnl -36.8 万
09:31  交易通道断开（CTP 8193 对端断开）→ 自动 Disabled
10:08  手动重启（686530）：登录成功、v2 replay 4 键 ✓、但查询链慢响应
10:16  channel_ready 自愈 + Recovery sweep 清 ghost + OQM 计数重置
10:30-11:30  第二节：stuck 646 次、(50) 295 次、成交 642 笔——问题模式重演
11:29  正常 session_stop 进入午休
12:55  午休快照：pnl +27.2 万、pfDelta -254.3、vega +11108、live 252（max 16）
```

pnl 从 -36.8 万到 +27.2 万的 ±60 万级摆动 = 巨大方向性敞口（±300 手级 delta）
在行情中的被动暴露——**不是策略盈利能力**。

## 2. 问题清单（复核修正版）

### P0——环境无关，真实 CTP 同样触发

#### ① bail-out 对冲层口径错位，全天 disarm（复核后升为首位）
- **现象**：期货对冲全天 0 成交（`trade: SHFE.cu.2701` 0 条）、short 31 手不变、
  pfDelta +299.5→-254.3 的反转全部来自期权 ghost 成交；
- **根因**（源码+config 实证）：v3 bail-out 的 arm 条件 `|pgnD| ≥ bail_pgn(0.8)`，
  `pgnD = pfDelta / riskTolDelta()`，`riskTolDelta() = risk_prem_opt`（生产 config
  `risk_prem_opt: 1000`，CompositeOptionPricer.cpp:1340）→ **arm 需 pfDelta ≥ 800
  （= maxDelta 40 的 20 倍 breach）**。今日峰值 ~300-550，pgnD 仅 0.3-0.55 →
  全天 disarm（threshold=1e12，OptionHedgeCoordinator.cpp:59）；
- 代码注释声称 "|pgn_d| ≥ 1.0 coincides with RiskLimitsEx breach"——在
  risk_prem_opt=1000 / maxDelta=40 配置下**不成立**（两个 delta 口径脱节）；
- **修复方向**：统一口径——bail 归一化改用 maxDelta（或与 RiskLimitsEx 同源），
  或按 maxDelta 重标定 risk_prem_opt。

#### ② ActionPolicy 平仓规则劫持做市报价 → (50) 卡死报价通道
- **现象**：`CTP:平今仓位不足(50)` 今日 353 次、11-27 已有 72 次（iconv -c 重查，
  此前 UTF-8 grep 因 GBK 编码假阴性为 0）；样本 `action: closetoday long, qty: 1`；
- **机制**（源码实证）：`actpolicy.yaml default 组 = [close, open]`——卖出报价
  （开空意图）在合约有 long 持仓时，被规则引擎先解释为**平今/平昨多**
  （TraderAdapter sell 流程 AT_Close 分支，拆分逻辑本身完整：先平昨再平今）；
  买入报价对称。ghost 成交制造的意外 long 今仓使劫持持续化；
- **后果升级（复核新认识）**：被拒的是**报价单本身**（非仅减仓单）→ 该合约
  **卖出侧报价中断** → 义务双边在场受损 + 风险倾斜失效；
- **修复方向**：做市报价走纯 open 语义（报价单与减仓单的 offset 路径隔离），
  或评估 default 组规则顺序对做市品种的影响。

#### ③ OQM stuck-sweep 清簿遗忘 → ghost → 成交绕过风控
- **机制**（源码实证）：`sendCancelAll()` 立即 `m_bidOrders/askOrders.clear()`
  （OptionQuoteManager.cpp:898-905）→ 本地遗忘柜台仍活旧单 → 重报 → max 40 层；
  ghost 在旧价位被动成交（late fill 21s 实证）→ **绕过风险倾斜**（倾斜只作用于
  新报价）→ vega/delta 失控主通道；
- **修复方向**：registry presumed-dead（原工程遗留，今日实证为 P0）——清簿前
  标记而非遗忘，ghost 成交纳入风控视野。

### P1——机制缺陷

| # | 问题 | 证据与要点 |
|---|---|---|
| ④ | **可平今（s_newavail）回报丢失下虚高 → (50) 循环拒绝不自愈** | 平仓成交回报丢失 → 本地今仓不减 → 后续报价卖出持续平今超发 → 整单拒 → 卖出侧中断，等下次持仓查询同步才恢复。SimNow 放大，真实环境低频可能 |
| ⑤ | **OQM 日计数器被 channel_ready 无门控清零** | :3441-3452（为修 11-24 重启锁死故意放在 channel_ready，但日内重连也触发）→ 交易所"单合约单日撤单 500"镜像失效；**叠加：启动时 csv 恢复的计数被 reset 抵消——11-27 持久化加固在重启路径上被中和** |
| ⑥ | **on_entrust 失败无 tag 过滤 → 对冲退避污染** | :2829 无条件 `_hedgeCoord.onTerminal(Reject)`——OQM 期权报价单拒绝全部计入对冲 reject streak（今日 94 次全来自期权单）→ 冷却 2^5=32×。终态路径有 tag 区分（Ignore），entrust 失败路径漏了 |
| ⑦ | **panic 死判定被 ghost 成交欺骗** | `reducingChannelFailed`（:5436）以最近 reducing fill 为锚；`noteReducingFill` 无差别重置——ghost 被动成交让系统误判"减仓通道活着"→ streak 94 + 对冲全灭，panic 全天 0 触发 |
| ⑧ | **pnl 浮动失真（cur==realized 精确相等）** | **期货腿 :2242 `isActive()` 门控漏修**（11-27 修复只覆盖期权腿 :2263 `dirty\|\|pos≠0`）——非活跃报价的持仓期货腿永不 mark；SimNow 稀疏盘口（bid/ask≤0）加剧；initPosition/resetSession 置 curpnl=lastpnl，重启后 realized 从 0 重计。若 severity 用此 pnl 则风险判定同步失真 |
| ⑨ | **对冲 in-flight 无超时**（设计缺陷，今日未触发） | `check()`/`checkMulti` 的 `!m_inflight.empty()` 静默 return（OptionHedgeCoordinator.cpp:158）——终态回报丢失即永久卡死。今日因① disarm 未走到此路径，arm 修复后即成现实风险 |
| ⑩ | **retries=1 副作用（批次 1 配置复盘）** | 机制链属实（判死快→清簿频→ghost 多）；**幅度归因弱化**——今日 vs 11-27（max 40 vs max 12）受趋势强度（+4% vs +3.4%）、sprd_fwd=10、重启周期混杂，不能干净归因。正解是③ presumed-dead + retries 2-3 配套 |

### P2——设计/配置

| # | 问题 | 要点 |
|---|---|---|
| ⑪ | 无硬性风险断路器 | delta 超 7.5 倍期间唯一手段是报价倾斜（可被 ghost 绕过）+ bail-out（① 已 disarm）；无"超 N 倍→停开仓/强减"硬闸 |
| ⑫ | max_pos_fut=2 vs 实际 short 31 | 配置与现实脱节（不阻断对冲——对冲走 executeOrderIds 不过 OQM max_pos，但配置本身失去意义） |
| ⑬ | targ_vega:202701=+5000 陈旧热调 | 11-27 运营意图，今日 vega 已自然转正（+11108）仍挂买 vega 目标 → 加剧 delta 失衡。v3 持久语义副作用实例——需 PARAMRESET（工具已具备） |
| ⑭ | OQM 对永久拒绝（50）重试 3 次 | reject 不分类（永久/瞬时），放大拒绝风暴（全天 rejects 22655） |

### P3——可观测性

- ⑮ CTP 错误 GBK 编码 → 日志乱码（盘中需 iconv -c 解码；且导致统计假阴性）；
- ⑯ `entrust rejected` 缺合约/方向上下文（需 id 反查 registry）；
- ⑰ "instrument frozen" 语义误导（实际清簿即解冻，瞬时）；
- ~~⑱ configure 未传 LogFn~~ **复核推翻**：:711-713 已传 LogFn，"DeltaHedger
  fired" 零条是因从未 fire（① disarm），非日志缺失。

## 3. 复核修正记录（初判 → 定论）

| # | 初判 | 复核定论 | 关键证据 |
|---|---|---|---|
| ① | "平今/平昨拆分缺失"（P0，今日最大发现） | **错误**。拆分完整（AT_Close 分支先平昨再平今）；真问题 = ActionPolicy 劫持报价（②）+ s_newavail 漂移（④）；且 11-27 已有 72 次，非新发现 | TraderAdapter.cpp:794-875；11-27 日志 `action: closetoday long` |
| ④ | "期货对冲零执行，疑似 in-flight 卡死" | **根因错误**。in-flight 重启即清空、m_code 每次重设、m_price 有 fallback、withinPriceLimits 无 REJECT——真根因 = bail-out 口径错位 disarm（①） | risk_prem_opt=1000（config:152）→ arm 需 pfDelta≥800 |
| ⑯ | "configure 未传 LogFn，fired 不打印" | **错误**。LogFn 已传（:711-713）；fired 零条 = 从未 fire | HftOptionStrategy.cpp:711 |
| — | "(50) 上周 0 次"（grep 结论） | **假阴性**。GBK 编码日志需 iconv -c；11-27 实际 72 次 | iconv -cf GB18030 重查 |
| ⑧ | "retries=1 使 ghost 比 11-27 更糟" | **机制属实，幅度归因弱化**（趋势/sprd_fwd/重启混杂） | 两日语境对比 |

## 4. 压力下的正常项（批次 1-3 交付物全部工作）

- v2 hot_params replay（10:08 重启 4 键恢复 ✓，v2 路径生产首验）；
- PARAMRESET / C1 量纲护栏 / P0-1 pushExpiryHotAware（批次 1-3 核心交付）；
- Recovery sweep（10:16 清 ghost + 计数重置 + 155 持仓守卫重置）；
- session 时段调度（11:29 正常午休 stop）；
- **vega 风险倾斜**：-40051 → -24539 → +11108，方向性工作正常（失效的是执行通道）；
- 义务在场率：报价恢复后 quoting 正常（② 的 (50) 卡单是局部合约级）。

## 5. 修复优先级（复核修正版）

| 序 | 项 | 性质 | 量级 |
|---|---|---|---|
| 1 | ① bail-out 口径对齐（maxDelta 同源或重标定） | 环境无关 P0，一行级 | 小 |
| 2 | ② 做市报价 offset 语义与 ActionPolicy 隔离 | 环境无关 P0，义务直接相关 | 中 |
| 3 | ③ presumed-dead + 清簿防护 | ghost 根因 | 中 |
| 4 | ④ (50) 循环自愈（拒绝后强制持仓同步/可平今重核） | 真实环境低频但存在 | 小 |
| 5 | ⑤ reset 限定 session-begin + 恢复不被抵消 | 交易所合规 | 小 |
| 6 | ⑥ tag 过滤 + ⑦ panic 锚点改"主动减仓单成交" + ⑧ 期货腿 mark | 风控兜底 | 中 |
| 7 | ⑨ in-flight 超时（① 修复后即成现实风险，需配套） | 对冲健壮性 | 小 |
| 8 | ⑩ retries 2-3 复盘（与③配套）+ ⑬ PARAMRESET targ_vega | 参数复盘 | 小 |
| 9 | ⑪ 硬断路器 + ⑫ max_pos_fut 对齐 + ⑭ reject 分类 + P3 可观测性 | 加固 | 中 |

## 6. 证据索引

- 源码：`OptionQuoteManager.cpp:855-905`（stuck-sweep-clear）、
  `HftOptionStrategy.cpp:2829`（on_entrust 无 tag 过滤）、`:5436-5470`
  （reducingChannelFailed）、`:2242/:2263`（pnl mark 门控）、`:3441-3452`
  （channel_ready reset）、`:5471-5510`（checkDeltaHedge + bail 逻辑）、
  `:711-713`（LogFn 已传）、`OptionHedgeCoordinator.cpp:59/:158`
  （effThreshold/in-flight）、`CompositeOptionPricer.cpp:1340`（riskTolDelta）、
  `TraderAdapter.cpp:694-985`（buy 规则引擎）、`:987+`（sell 对称）、
  `ActionPolicyMgr.cpp:50-70`（action→atype 映射）；
- 配置：生产 `config.yaml:152`（risk_prem_opt: 1000）、`actpolicy.yaml`
  （default 组 [close, open]）、`delta_hedge` 段（bail_pgn 0.8 /
  bail_threshold_delta 250 / threshold_delta 30）；
- 日志：`Logs/Runner_2026-11-30.log`（时间线全部条目）、
  `Logs/Runner_2026-11-27.log`（(50) ×72，iconv -c 重查）；
- 快照：09:25 / 09:51 / 12:55 三次 UiBridge snapshot（pnl/greeks/risk/orders）。
