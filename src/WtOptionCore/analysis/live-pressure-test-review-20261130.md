# 11-30 首个交易日压力测试：事件复盘与问题清单（三轮复核定稿）

> 背景：热参数批次 1-3（`33cd62ea`/`ce84a8c3`/`4eebe6dc`）部署后的首个交易日。
> cu 开盘 +4% 趋势（89000→92590），SimNow 仿真环境。
> 本文经**三轮复核**（初判 → 源码+上周日志复核 → 二次复核补丁，2026-12-01 定稿）：
> 初判 16 项中 13 项属实、3 项修正；二次复核再修正 1 项误报（①）、1 项定性（⑦）、
> 1 项语义误解（⑫）、1 项方向（⑬），并补齐 ⑤ 的第三机制（sweep 绕闸）。
> 仅分析与清单。计数口径一律以**唯一订单 id** 计（原始日志行数在括号内）。
> **2026-12-01 追加**：修复批次（`7b224863`/`faf98d57`）部署后生产复核，新增 §7
> 遗留项 L1-L4（午后新代码实证，全部既有缺陷，非修复引入）。

## 1. 事件时间线（2026-11-30，生产 129.211.5.54）

```
09:00  开盘 +4% 趋势，改价爆炸（全天 ordersSent 20136 / cancels 17717 / fills 2436）
09:05  首条 CTP:平今仓位不足(50)——全天 117 笔唯一拒绝（原始日志 353 条），18 个合约
09:16  OQM cancel-ack 大面积丢失；sendCancelAll sweep 全天累计 1867 次
09:25  vega -40051（限 1 万，4.0 倍）、pfDelta +299.5（组合 delta 限 1000 的 0.3 倍；
       severity 4.44 由 vega 驱动）、UI pnl -36.8 万（⚠ 与 PnlLimit 0 BREACH 矛盾，见 ⑧）
09:31  交易通道断开（CTP 8193 对端断开）→ 自动 Disabled
10:08  手动重启（686530）：登录成功、v2 replay 4 键 ✓；无 OQM counters restore 日志
10:16  channel_ready 自愈 + Recovery sweep + OQM 日计数清零（155 持仓守卫重置）
10:30-11:30  第二节：问题模式重演（(50) 继续、sweep 继续）
11:29  正常 session_stop 进入午休（13:30 session_resume 不清计数，已验证 :1697-1704）
12:55  午休快照：pnl +27.2 万、pfDelta -254.3、vega +11108、live 252
```

pnl ±60 万级摆动 = 巨大方向性敞口在行情中的被动暴露——**不是策略盈利能力**。
期货腿全天 0 成交（short 31 手为 11-27 结转，07:01 快照即 31）。

## 2. 问题清单（三轮复核定稿）

### P0——环境无关，真实 CTP 同样触发

#### ① ActionPolicy 平仓规则劫持做市报价 → (50) 卡死报价通道
- **现象**：`CTP:平今仓位不足(50)` 全天 117 笔唯一拒绝（353 条日志；11-27 已有 20 笔/72 条，
  iconv -cf GB18030 重查，UTF-8 grep 因 GBK 假阴性为 0）。**87 笔 `closetoday short`
  （= 买侧报价被转平空）、31 笔 `closetoday long`（= 卖侧转平多）**——两侧都受影响，
  买侧占 3/4。每条拒绝后紧跟 `OQM reject retry (entrust)`，全天 269 次重试。
- **机制**（源码+日志双重实证）：`actpolicy.yaml default 组 = [close, open]`——报价单经
  `stra_buy/stra_sell`（HftOptionStrategy.cpp:3995，flag=0）进入 TraderAdapter 规则引擎，
  有对手持仓时被先解释为平仓（`action` 串语义已从 TraderAdapter.cpp:1608-1616 钉死：
  direction 存的是**被平持仓方向**，`closeShort` 置 WDT_SHORT=买平空）。日志直接序列：
  `Selling X → Signal of selling X triggered: Closing new long`。全天 `Closing new long`
  4208 条 / `Closing short` 1132 条。
- **触发器**：本地可平量虚高（见 ③）时平今超发 → (50) → 该合约对应一侧报价中断 →
  义务双边在场受损 + 风险倾斜失效。18 个合约受影响（义务影响未按合约量化）。
- **修复方向**：先修 ③（可平量预留/下单即扣），保留 close-first 的去库存语义；
  报价纯 open 化是备选（会改变库存语义，需专项评估）。

#### ② 本地可平量（s_newavail/s_preavail）不预留 → 在途平仓单重复占用 → (50) 风暴
- **机制**（源码实证）：TraderAdapter 在**首笔订单通知**时才扣减可平量
  （TraderAdapter.cpp:2104，下单时不动；`updateUndone` 只维护独立 undone 量 `:525`）。
  OQM 在 wait_for_cancels=false 下"撤旧发新"不等确认，同一持仓的多笔平仓单在
  通知到达前连续发出 → 柜台冻结后 (50)。日志实证：09:05:16 P100000 拒绝时柜台已是
  `short:0[0]|1[0]`（今仓可用 0），本地仍发出平今单。
- **修复方向**：下单即预留（reserve-on-place）+ 拒绝恢复（onRspEntrust）+ 撤单恢复
  （既有 :2124 路径）+ 通知扣减对已预留单跳过；成交不动可用量（已验证 fills 不改 avail），
  持仓快照覆盖后清预留表。

#### ③ OQM stuck-sweep 清簿遗忘 → ghost → 旧价位成交绕过报价倾斜
- **机制**（源码实证）：`sendCancelAll()` 立即清 `m_bid/m_ask/m_orderMarketTracker`
  （OptionQuoteManager.cpp:899-905）→ 本地遗忘柜台仍活旧单 → 重报新单 → 多层累积；
  ghost 在旧价位被动成交（late fill 21s 实证）→ **绕过报价倾斜**（倾斜只作用于新报价；
  风险记账本身仍更新——registry 保留记录，Unknown fill 也走 addFill/onFill）。
- **规模**：`cancel ack lost` sweep **1867 次**，单合约最高 117 次（P.88000）。
- **修复方向**：presumed-dead——清簿改标记（保留 localid 供成交归因，不计入活量，
  TTL 后清理），配合 retries 回 2-3。

### P0/P1——合规与风控数据

#### ④ OQM 撤单日计数三重失效（交易所 500/日镜像失效）
- **(a) sweep 绕闸**：`sendCancelAll → m_cancelAll → executeCancel → stra_cancel_all`
  （HftOptionStrategy.cpp:4176-4181、HftStraBaseCtx.cpp:1021）——engine 级撤单**发送时
  不过 `canCancel()` 总闸**，确认后照样 `m_numCancel++`（:545）。
- **(b) 确认时计数**：`m_numCancel++` 只在撤单确认时执行（:545，全天唯一自增点），
  在途确认可一次越过 470 实际闸（500-30，config :225 注释）。
- **(c) channel_ready 清零**：`_otg->onSessionBegin()` 在 channel_ready 里全量 reset
  （HftOptionStrategy.cpp:3447；10:16:33 日志 `155 position guards reset`）→ 日计数重启。
  注：13:30 `session_resume` 不清计数（:1697-1704 只 enableAll），已排除。
- **实证**：OQM CSV `outputs_option/oqm_counters_20261130.csv`：P.86000=**684**、
  P.84000=**661**，远超 470 闸。SimNow 无处罚，真实 CTP 是交易所合规风险。
- **次级更正**：原"csv 恢复被 reset 抵消"不成立——10:08 无 `OQM counters restored`
  日志（09:31 断线未落盘），重启从 0 开始；恢复路径本身当日未发生。
- **修复方向**：发送即计数（含 sweep 按发送笔数计）+ sweep 纳闸 + channel_ready 只清
  guard（reject-only/retry）不清日计数。

#### ⑤ PnL 链路失真 → PnlLimit 硬熔断实际失效
- **现象**：UI 快照 09:25 显示 -36.8 万，但 `PnlLimit BREACH` 全天 **0 条**，
  `RiskLimitsEx` 仅 7 次 `max_vega` BREACH、从未 `max_loss_per_day`（pnlToday 从未
  < -10 万）。信号本身已启用（ISignal.h:49 默认 enabled + config enable:true）——
  **喂给 `PnlLimitSignal` 的 portfolioPnl（:2288）与 UI pnlCur 至少一个不是真实组合亏损**。
- **已知代码不对称**：期货腿 mark 仍受 `isActive()` 门控（:2241），期权腿 11-27 已修
  （:2263 `dirty||pos≠0`）；initPosition 置 curpnl=lastpnl；首 tick 早于持仓快照时
  静默按 pos=0 初始化（init 日志只在 pos≠0 打印，10:08 各合约 init 正常）。
- **修复方向**：期货腿改为持仓驱动门控 + 加 PnL 链路对账日志（portfolioPnl vs
  tracker 求和 vs UI pnlCur，60s 限频），定位分歧源后再依赖 PnlLimit。

### P1——机制缺陷

| # | 问题 | 证据与要点 |
|---|---|---|
| ⑥ | **on_entrust 失败无 tag 过滤 → 对冲退避污染** | :2829 无条件 `_hedgeCoord.onTerminal(Reject)`；终态路径有 tag 区分（:2710-2716 Reset/Ignore）。reject streak **峰值 461**（非 94），全来自期权单（期货 0 记录）→ 冷却 2^5=32×。当日主阻断是 bail-out 阈值，此为 arm 后的现实风险 |
| ⑦ | **减仓失败告警被 ghost 重置**（非 panic——v4.1 已把 failStreak 移出 panic 源，:2163-2171） | `reducingChannelFailed` 是 60s 限频运维告警（:2213），`REDUCING CHANNEL FAILED` 全天 0 条。`noteReducingFill/Order/Reject` 均无 tag 过滤——统计的是全部报价流而非主动减仓单。panic 0 触发是设计预期，非故障 |
| ⑧ | **对冲 in-flight 无超时** | `check/checkMulti` 在 `!m_inflight.empty()` 时静默 return（OptionHedgeCoordinator.cpp:158）——终态回报丢失即永久卡死。当日 bail-out 未 arm 未触发；修复后即成现实风险，需配套超时 |
| ⑨ | **retries=1 副作用（批次 1 配置复盘）** | 机制链属实（判死快→sweep 频→ghost 多，1867 次）；幅度归因弱化（趋势/sprd_fwd/重启混杂）。正解 = ③ presumed-dead + retries 2-3 配套，单改 retries 无效 |
| ⑩ | **OQM 对永久拒绝（50）重试 3 次** | reject 不分类（m_rejectMaxRetries=3 硬编码默认，无 config 键），269 次 retry 含永久拒绝，延长 REJECT-ONLY。message 已在 on_entrust(:3809) 可得，可分类直通 no-retry |

### P2——设计/配置

| # | 问题 | 要点 |
|---|---|---|
| ⑪ | 中间层硬对冲缺失（① 原判的降级形态） | v3 bail-out 是灾难兜底档（arm = 0.8×maxDelta 1000 = 800，targ_delta 缺省 0），当日 pfDelta 300-550 未到属**预期**；quote-shift 被 ghost 击穿后 250-800 区间无硬对冲是**设计缺口**。⚠ 勿改 riskTolDelta 对齐 40——会在 delta 32 就 arm，违背 v3 |
| ⑫ | `_limitsBreached` 不进 panic 链（注释过时） | :4186 注释称 "feeds the CTG panic OR-chain"，实际只消费于 margin latch(:4566)/告警(:5440)/UI(:5799)。Panic 源只有 Toxicity/PnlLimit/fill-price（:2177）。5 修复后 PnlLimit 复活，另无 delta/vega 严重度→停开仓硬闸 |
| ⑬ | 期货腿 max_pos_fut 语义澄清（原 ⑫ 误解，撤销） | `max_pos_fut` 只是期货报价 size clamp（CompositeOptionPricer.cpp:1270），不进对冲链、非持仓上限；short 31 为 11-27 结转非违规。若要期货总持仓硬上限是新需求 |
| ⑭ | targ_vega=+5000 方向澄清（原 ⑬ 方向说反，修正） | targ_vega 是目标值：链路 `pushExpiryHotAware:4940 setExpiryTargets` → `m_prop_exp_vega_tw_targets` → pgn=(vega−targ)/tol；actual +11108 > targ +5000 → 倾斜方向是**降 vega**。属运营复核项（PARAMRESET 可用），非 bug。新运营事实：12-01 09:21 运营已 UI 收窄 202701 delta band 至 0.45/0.55（hot_params `by:"ui"`） |

### P3——可观测性

- ⑮ CTP 错误 GBK 编码 → 日志乱码（统计需 `iconv -cf GB18030`；且曾致 grep 假阴性）；
- ⑯ `entrust rejected` 缺合约/方向上下文（msg 在 :3809 可得，可顺带补 code）；
- ⑰ "instrument frozen" 语义误导（实际 sweep 清簿即解冻，瞬时）；
- ~~⑱ configure 未传 LogFn~~ **推翻**：:711-713 已传，fired 零条 = 从未 fire。

## 3. 复核修正记录

| 轮 | 初判/前轮结论 | 定论 | 关键证据 |
|---|---|---|---|
| 1 | "平今/平昨拆分缺失" | **错误**。拆分完整（AT_Close 先平昨再平今）；真问题 = ActionPolicy 劫持（①）+ 可平量不预留（②）；11-27 已有 20 笔 | TraderAdapter.cpp:794-875；11-27 `action: closetoday long` |
| 1 | "期货对冲零执行 = in-flight 卡死" | **根因错误**。bail-out 未 arm（pfDelta<800），属 v3 设计内 | risk_prem_opt=1000 与 maxDelta=1000 对齐 |
| 1 | "(50) 上周 0 次" | **GBK grep 假阴性**，11-27 实有 20 笔 | iconv -cf GB18030 |
| 2 | "bail-out 口径错位（限 40）" | **误报**。"40" 是设计文档的期货手数当量；maxDelta=1000 无 riskLimits 覆盖；severity 4.44 由 vega 4.0 驱动自洽 | RiskLimitsEx.h:11；quote-shift-design-proposal-v3.md:58 |
| 2 | "panic 死判定被 ghost 欺骗" | **定性错误**。它是 v4.1 运维告警非 panic 源；告警 0 条才是问题（⑦） | :2163-2171/:2213 |
| 2 | "max_pos_fut 与现实脱节" | **语义误解**，报价 size clamp 非持仓上限 | CompositeOptionPricer.cpp:1270 |
| 2 | "targ_vega 挂买 vega 加剧失衡" | **方向说反**，targ 是目标，倾斜在降 vega | :4940/:1489/:1556 |
| 2 | ⑤ "csv 恢复被 reset 抵消" | **当日不成立**（无 restore 日志）；但补出第三机制 sweep 绕闸 | :4176-4181 |
| 2 | "(50) 353 次 / streak 94 / 卖出侧中断" | 117 笔唯一（353 条）/ 峰值 461 / 买侧 87+卖侧 31 | 唯一 id 口径 |

## 4. 压力下的正常项（批次 1-3 交付物全部工作）

- v2 hot_params replay（10:08 重启 4 键恢复 ✓；12-01 晨 UI 写入 delta band 的 `by:"ui"` 溯源 ✓）；
- PARAMRESET / C1 量纲护栏 / P0-1 pushExpiryHotAware；
- Recovery sweep 发出 + 守卫重置（**但不清 OQM 簿**——第二节问题重演，见 ③）；
- session 时段调度（11:29 午休 stop / 13:30 resume，resume 不清计数 ✓）；
- **vega 风险倾斜**：-40051 → +11108，方向性工作；
- 义务在场率：整体 quoting 恢复，但 18 个合约因 (50) 出现一侧中断，**未按合约量化**。

## 5. 修复优先级（三轮复核定稿）

| 序 | 项 | 性质 | 量级 |
|---|---|---|---|
| 1 | ② 可平量下单即预留（含拒绝/撤单恢复） | P0，(50) 根治 | 中 |
| 2 | ③ OQM presumed-dead + retries 2-3 配套 | P0，ghost 根因 | 中 |
| 3 | ④ 撤单计数三件套（发送即计/sweep 纳闸/reset 分离） | P0/P1，交易所合规 | 中 |
| 4 | ⑤ 期货腿 mark + PnL 对账日志 | P0/P1，PnlLimit 复活 | 小 |
| 5 | ⑥ tag 过滤 + ⑦ 告警 tag 过滤 | P1 | 小 |
| 6 | ⑧ in-flight 超时（配 ⑪） | P1 | 小 |
| 7 | ⑩ 永久拒绝分类 no-retry | P1/P2 | 小 |
| 8 | ⑪ 中间层硬对冲（设计专项）+ ⑫ 注释修正 + P3 | P2/P3 | 中 |
| 9 | **L1 对冲 fire 价 tick 对齐**（12-01 追加） | P0，环境无关 | 小 |
| 10 | **L2 TTL 撤单纳入 canCancel 闸 + OQM 计数跨重启继承核查**（12-01 追加） | P1，合规 | 小 |
| 11 | **L3 PnL 双口径对齐（同快照）+ diag 移 ungated + PnlLimit 每批评估**（12-01 追加） | P1，PnlLimit 依赖 | 中 |
| 12 | **L4 ConfigValidator 白名单补两键**（12-01 追加） | P3 | 小 |

## 6. 证据索引

- 源码：`OptionQuoteManager.cpp:505-518`（活量口径）、`:545`（确认计数）、`:855-905`
  （watchdog/sweep）、`:618-670`（onOrderRejected）、`:762-782`（resetCounters）；
  `HftOptionStrategy.cpp:2237-2330`（pnl mark/组合 PnL/PnlLimit 喂值）、`:2290`
  （PnL chain diag）、`:2147`（ungated 风控调用）、`:4270`（checkRiskLimitsEx）、
  `:2745-2761/:2875-2881`（onTerminal 双路径）、`:3509-3518`（channel_ready
  guard-only reset；日志文案仍写 counters reset）、`OptionTradingGrid.cpp:470-484`
  （resetGuards）、
  `:3809-3825`（on_entrust message）、`:3995-3996`（报价下单路径）、`:4176-4181`
  （executeCancel）、`:5552-5590`（bail arm）；`OptionHedgeCoordinator.cpp:158/:205-232`；
  `CompositeOptionPricer.cpp:1489/:1556/:1340`；`TraderAdapter.cpp:525/:794-875/:1608-1616
  （action 语义）/:2104（通知扣减）/:2124（撤单恢复）`；`ActionPolicyMgr.cpp:50-70`；
  `RiskLimitsEx.h:11`；`Signals/RiskSignals.cpp:150-158`（PnlLimit）；
  `ISignal.h:49`（默认 enabled）；
- 配置：生产 `config.yaml:126-137`（delta_hedge/bail）、`:152`（risk_prem_opt: 1000）、
  `:217-225`（止血三项 + 撤单闸注释）；`actpolicy.yaml`（default [close, open]）；
  `generated/hot_params.json`（v2，6 键，targ_vega:202701=5000 by session +
  delta_min/max:202701=0.45/0.55 by ui @12-01 09:21）；
- 数据：`outputs_option/oqm_counters_20261130.csv`（P.86000=684 / P.84000=661 cancels）；
- 日志：`Logs/Runner_2026-11-30.log`（GBK，iconv -cf GB18030 解码）：(50)×117 唯一 id/
  353 条、sweep×1867、streak 峰值 461、OQM retry×269、Closing new long×4208、
  RiskLimitsEx×7 全 max_vega、PnlLimit/REDUCING×0；`Logs/Runner_2026-11-27.log`
  （(50)×20 唯一/72 条）；
- 快照：09:25 / 09:51 / 12:55 UiBridge snapshot（pnl/greeks/risk/orders——其中 09:25
  pnl -36.8 万与 PnlLimit 0 BREACH 矛盾，是 ⑤ 的核心线索）。

## 7. 12-01 修复部署后复核：新发现遗留项（重点 13:28-15:00 新代码，含晨间对照）

> 来源：修复批次（`7b224863`/`faf98d57`）部署后的生产复核（仅分析）。
> 13:28 重启后至 15:00 收盘：`(50)`/cancel-ack stuck/OQM watchdog sweep/
> hedge reject streak 全 0，entrust 拒单 0，期权成交 132 笔（另期货对冲 18 笔），
> batch p95 中位 63us，平仓转换 589 次全成功——修复方向正确、核心指标无回归。
> 仍有 54 条 `order-not-found fill`（旧单或已被清理订单的迟到成交，未逐单
> 归因）与 10 条“已全成交或已撤销”撤单竞争错误，属待归因边界。
> **收盘对账**：OQM 归属的午后成交为 C.92000 29 + P.92000 49 = 78 笔（期权），
> 期货对冲 18 笔；trade 日志期权 132 笔、期货 18 笔，差额 54 笔恰为
> order-not-found 条数——即未归属的迟到成交（旧单/清理后成交），不是重复计数。
> 同日对照（13:28 前后，日志条数）：`(50)` 167→0、cancel-ack stuck 1363→0、
> sweep issued 1364→1
> （午后仅 13:28:07 恢复期引擎级 1 次，OQM watchdog 为 0）、hedge
> reject-streak 326→0。同时暴露以下**既有缺陷**（非本次修复引入），经逐项源码+
> 日志复核（含对初判的修正）后记录。
>
> **修复状态（12-01 夜间批次 `0bf787d5`）**：L1-L4 已全部实施并通过
> ctest 12/12 + test_replay_benchmark（合计 13/13）。**已部署生产**
> （12-02 00:04，`hft/libWtOptionCore.so` md5 `a6312466`，备份
> `bak-20261202-pre-fix2`=旧版 `7675af46`，PID 1380355；config 未动
> md5 `96f3b4ba`）。部署后验证：UNKNOWN key 警告消失（L4）、
> `PnL split` 日志出现（L3）；L1/L2a 的观察点待日盘有成交/撤单后核。
> ⑪ 中间层硬对冲与 ⑬ targ_vega PARAMRESET 仍待运营决策。

### L1. 对冲 fire 价未 tick 对齐 → 交易所连续拒单（P0，环境无关）
- **实证**：13:34:12/16 `DeltaHedger fired: SHFE.cu.2701 BUY 10@92435`（mid 价），
  连续 2 次被 SHFE 拒 `价格非最小单位的倍数`（cu tick=10，92435 非整数倍）；
  13:34:18 mid 变为 92440（对齐）才成交（`trade: BUY 1@92440 + BUY 9@92440`）。
- **机制**：fire 价 = `m_price(code)` = `utd->getMid()`（HftOptionStrategy.cpp:711-718），
  DeltaHedgeExecutor/OptionHedgeCoordinator 全程**无 tick round**（grep 无
  tickSize/roundToTick）。**补充**：交易所侧拒单经 `on_order(canceled)` 走
  `TermAction::Reset`（HftOptionStrategy.cpp:2745-2761），不计入 `rejectStreak`；
  只有 `on_entrust(success=false)` 才走 `Reject`（:2879）。因此 mid 持续半 tick
  偏移时不会触发 reject-streak 指数退避，只会按 `cooldown_sec`（生产=1s）
  反复重试。
- **后果**：bail-out 触发时若 mid 未对齐，对冲单被拒、延误风险处置（本次靠 mid
  6s 后自己跳到对齐价才成交；若 mid 持续半 tick 偏移将一直拒）。成交后
  13:34:21 还触发 `PositionGuard DISCREPANCY: internal=-21 broker=-31`，交易
  禁用 12s（13:34:33 恢复）；经纪商快照滞后于内部成交，属次生观测。
- **修复方向**：fire 价按合约 tickSize 取整（买向上/卖向下）。
  **已实施（`0bf787d5`）**：`OptionHedgeCoordinator::alignPx` 按方向取整，
  check()（close-flatten/priceOverride）与 fireLeg()（bail-out/多腿）统一
  覆盖；tick 从 `utd->getTickSize()` 注入（`setTickSizeFn`）。
- **复核修正记录**：初判"shared/exclusive 双腿对同一净敞口重复 fire"经订单生命周期
  复核为**误判**——`shared_hedge_codes` 未配置（config 无该键，全部
  `registerHedgeInstrument ... shared=false`），不存在 shared 腿；:12/:16/:18 是
  同一腿（202701，fire code `SHFE.cu.2701`）被拒后重试，inflight 闩锁正常
  （拒绝终态清除 → cooldown 后重 fire）。arm/fire 决策本身正确：`delta_excess`
  =-728.761681 是 202701 腿的 `totalDelta()`，**已含该腿专属对冲 cu2701 的
  -31 手 × 5 = -155**；因此"组合 pfDelta≈-884 = -728 + -155"是**重复计算**，
  -155 不能再加一次。arm 门限由 `risk_prem_opt 1000 × bail_pgn 0.8 = 800`
  给出；fire 本身反证 |组合 pfDelta| ≥ 800（未 arm 时 effTh=1e12）。成交 10 手
  （+50）后组合回到 800 以内并自限——若真为 -884，成交后仍 -834，13:34:33
  交易恢复后会继续 fire，但直到 14:59 收盘平 delta 前再无 bail-out fire。
  按当时可见持仓（cu2612 净 -19 手 = -95，未计 202702 等非活跃月份期权腿）
  粗算组合约 -824，可作量级参考，非日志实证。fired 日志的 `delta_excess`
  （腿 netDelta）与 arm 用的组合 pfDelta 口径不同，这一点成立。

### L2. TTL 撤单无 canCancel 闸（P1，既有盲区，④ 未覆盖）
- **实证（三次复核修正）**：13:28 进程重启后新 OQM 计数从 0 起算
  （13:28:07 日志明示 C.92000 `cancels=0`；`channel_ready` 只 `resetGuards()`，
  见下），C.92000 的 cancels 于 13:52:07 达 soft warn 400，15:00 CSV 终值
  **609**；P.92000 同步爬升至 **590**——**两个**近月平值合约均穿过 470
  硬闸，soft warn 持续到 14:59:18。这是午后单时段计数，不是含早盘的累计值。
  11-30 的 P.86000（684）是确认时计数让 in-flight ack 穿闸（④ 已修）；
  本次是发送即计数下的 TTL 路径绕过 canCancel，两者机制不同。CSV 同时显示
  C.92000 newOrders=636 > cancels=609：订单仍在周转，不是单纯清理存量。
  **注意**：HftOptionStrategy.cpp:3518 的日志文案仍写 “OQM counters reset”，
  但 ④c 之后实际只调 `OptionTradingGrid::onChannelReady()` → `resetGuards()`
  （OptionTradingGrid.cpp:470-484），跨重连保留日计数；本次为进程重启，
  新对象天然从 0 起算。且全天日志**没有任何** “OQM counters restored”
  （`restoreCountersFrom` 未触发/未生效），即 13:28 没有继承早盘计数——
  609 是在**新预算**上再次穿闸，而非同一预算累计；restore 失效原因待查，
  修复 TTL 闸时应一并核查。
- **机制**：`OptionQuoteManager.cpp:95-107` 的 TTL 撤单（`time_in_force_ms`
  **默认 45000 启用**，config 未显式设置该键）**不查 `canCancel()`**——改价
  主路径（:397/:465）有闸，TTL 路径无闸；④ 的发送即计数让它计入 numCancel
  但不拦截。
  闸值 = `max_cancels_allowed 500 - cancel_buffer 30 = 470`（`getTrueMaxCancels`
  :726）。`sendCancelAll` 也按设计绕闸（:992 注释），但午后 OQM watchdog
  sweep=0（13:28:07 那次是恢复期的引擎级 `stra_cancel_all`，不在报价循环内），
  故穿闸仅 TTL 一条路径。
- **修复方向**：TTL 撤单前加 `canCancel()` 检查（与改价路径一致）。
  **已实施（`0bf787d5`）**：TTL 循环查 `canCancel()`，拦截时一次性 warn
  （`m_ttlGateLogged`，随 session reset 重挂）；restore 失效根因=挂点错误，
  已迁到 channel_ready 首次触发（每进程一次，避免重连覆盖活跃计数）。

### L3. PnL 双口径不一致 → PnlLimit 硬熔断未触发（P1，⑤ 未竟）
- **实证**：12-01 共 3 次 `RiskLimitsEx ... max_loss_per_day BREACH`：
  10:32:45 `-105320`、10:33:21 `-108180`（09:14 启动的构建）、13:32:47
  `-124800`（13:28 新构建）。三次都**未阻止报价**（14:31 仍 enabled=true）；
  新构建下 `PnlLimit BREACH`=0、`PnL chain diag`=0。对照 11-30 的 -36.8 万
  0 触发，日亏检查本身已恢复，但 PnlLimit 仍未成为可靠硬熔断。
- **机制（三次复核修正）**：不能再说"同源"。两条链路虽然都调
  `PnlTracker::getCurPnl()`（含已实现+未实现），但：
  1. **采样时刻不同**：`checkRiskLimitsEx` 在 ungated 区每 tick 执行
     （HftOptionStrategy.cpp:2147 调用，:4270 实现），读的是**本 tick 打点前**
     的 tracker；`portfolioPnl` 在 `enabled&&marketFresh` 块内先 `onPriceUpdate`
     再求和（:2237-2330），是本 tick 打点后的值。13:28 启动、13:30:11 恢复
     完成，13:32:47 距恢复仅 2.5 分钟，tracker 仍可能保留 preClose/上一 tick
     的 mark；**本 tick 打点前**的值与打点后值可能显著不同。
  2. **集合不同**：`pnlToday` 只遍历 `_positionBook.view()`（:4278），
     `portfolioPnl` 遍历 `_otg` 全部 UTD + `_grid` 全部期权（:2245/:2260）；
     前者以持仓簿代码集为准（清簿后可能漏掉已平仓合约的已实现 PnL），后者
     全量。
  3. **评估频率不同**：PnlLimit 的 `onBatchEnd` 只在 `_grid->computeValues`
     → `checkRiskSignals`（CompositeOptionPricer.cpp:602/:1892）里调用，受
     `shouldCompute` 去抖；RiskLimitsEx 每 tick 都查。短于 compute 间隔的
     亏损尖峰会被 PnlLimit 漏掉。
  日亏值本身未被取整（RiskLimitsEx.cpp:152 原样返回 pnl），-124800 是真实
  采样值。**diag 的盲区**：它只在 `|portfolioPnl| > 0.8×maxLoss` 时记录
  （:2290），且只打印 portfolioPnl，不打印 pnlToday——所以"RiskLimitsEx 破、
  PnlLimit 未破"的分叉永远不会出现在 diag 里。由 diag=0 可反推
  |portfolioPnl| ≤ 80k，而同时刻 pnlToday 为 -124.8k，分叉至少 44.8k；
  精确到合约的构成待收盘对账。
- **修复方向**：先在 ungated 区用同一份打点后快照同时算 pnlToday 与
  portfolioPnl，并排打印；PnlLimit 改为每批评估（或直接吃 pnlToday），
  再谈硬熔断。diag 移出 gated 块，阈值改为"两口径之差"。
  **已实施（`0bf787d5`，取保守子集）**：ungated 区同一 pre-mark 快照计算
  full(OTG+grid) 对照值，60s 限频并排打印 book/full/diff；PnlLimit 每个
  gated batch 评估（`onBatchEnd` 幂等闩锁，下一个 compute 消化）。
  **取数集合维持 book 口径不变**——13:32 的 44.8k 分叉到底哪边是真实日亏
  尚无定论，直接换源或取 min 都可能引入误熔断，待 PnL split 日志积累
  数据后再定。diag 迁移未做（等 split 日志稳定后一并处理）。

### L4. ConfigValidator 白名单未同步新键（P3，警告噪音）
- **实证**：12-01 日志中两条 UNKNOWN key 警告成对出现 5 次（每键 5 条、合计
  10 条）：`presumed_dead_ttl_sec`（orderManager.option）、
  `inflight_timeout_sec`（delta_hedge）。
- **机制**：两键的加载代码均生效（HftOptionStrategy.cpp:266/:312/:558，功能正常），
  但 `ConfigValidator.h` 白名单的 `orderManager.option` 列表（:69-78）缺
  `presumed_dead_ttl_sec`、`delta_hedge` 列表（:97-103）缺
  `inflight_timeout_sec` → 启动警告。**复核更正**：初报按"4 次启动"计，实际日志
  为 5 对；且初报漏掉了 inflight_timeout_sec 一侧的 5 条 delta_hedge 段警告。
- **修复方向**：白名单补两键。**已实施（`0bf787d5`）**。

### 附：14:59 收盘平 delta 序列与 PositionGuard 快照滞后（次生观测，未立 L 编号）
- 14:59:01-14:59:17 `DeltaHedger fired` 16 次，全部 `SHFE.cu.2701 BUY`，
  `delta_excess` -766.77 → -19.79，15 次 10 手 + 末次 4 手，合计 154 手；
  与 13:34 的 bail-out 不同，这批日志带 `backoff=2^0`，走的是 close-phase
  flatten（target=0，半手死区），目的是把期权腿的净 delta 对冲掉，是连续
  下单而非同一 stale delta 上的无意义重复。
- 但 14:59:07 相邻两笔的 `delta_excess` 只差 0.73（-668.49 / -667.76）：
  前一笔成交回报已到，`_risk` 的期货腿 delta 还没刷新就再次 fire。多腿
  `checkMulti` 会用 in-flight `targetDelta` 扣减残差，单腿 `check()` 没有；
  这批最终收敛到 -19.8 并停止，未反向超调，但快速行情下有超调风险，建议
  单腿路径同样扣减 in-flight，或在 fill 后先 `_risk->update()` 再判。
- 期间 `PositionGuard` 内部仓位从 -11 递增到 +133，券商快照在 14:59:07-14:59:17
  仍停在 -1（diff 最大 134）；14:59:31 收盘 stop 触发
  （`CTG::tradingStopMidDay`），14:59:35 快照追平。若该滞后发生在 14:55 前
  可能阻断平 delta，建议给 PositionGuard 加 fill 在途窗口（或按在途量折算
  broker 预期）。
