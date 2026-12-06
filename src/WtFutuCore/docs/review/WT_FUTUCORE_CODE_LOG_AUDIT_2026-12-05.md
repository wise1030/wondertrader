# WtFutuCore 期货做市系统 深度审阅报告（代码 + 运行日志双实证）

- **日期**: 2026-12-05（周六）
- **方法**: 仅以本地源码（`src/WtFutuCore/` 57 文件 ≈25.7k 行）与远程生产日志（2026-11-16 → 2026-12-05，13 个交易日全量扫描 + 11-17 正常做市日专项）为依据，**不引用任何既有结论文档**。核心链（策略入口/协调器/风控/强平/下单/持仓账）人工逐行精读，信号辅助链与监控配置链由两路独立审查覆盖。
- **范围**: ① 项目架构 ② 功能模块 ③ 代码优化 ④ 运行日志暴露的生产缺陷 ⑤ 分批优化路线图。
- **性质**: 只读审阅 + 方案文档。**未改动任何代码/配置**；代码改动须按 WtFutuCore AGENTS.md §1 流程另行确认。

---

## 一、系统可用性（P0）——比一切代码问题更优先

### 1.1 生产停摆 17 个交易日：ErrorID=75（SimNow 登录封禁）从未解除

**日志证据（13 个交易日逐日扫描）**：

| 日期 | e75 次数 | 登录成功 | ao2701/ec2701/2612 报价 | 成交 |
|---|---|---|---|---|
| 11-18 ~ 12-04（13 个交易日） | 1~3/天（对应 08:40/20:40 两次 cron 值守） | **0** | **全零** | **全零** |
| （对照）11-16 夜 ~ 11-17 | 0 | 正常 | ao2701 全夜做市 1910 采样 | 正常 |

- `Logs/Strategy/futu_mm_*_live_*.log` 自 11-18 起每天只有 **260 字节**（初始化即沉默）；Trader 日志 12 月零 `position updated`。
- **根因（11-18 已逐字段实证）**: `cta_turtle`（runDt.py/run.py，至今仍在跑）与 WtFutuCore 共用同一 SimNow 账户 `9999-048363`（front/broker/appid/authcode/user/pass **六字段完全相同**），SimNow 单账户单会话 → 互踢 + 自动重连持续刷新失败计数 → 封禁无限续期。
- **放大器**: crontab 每天 08:40/20:40 两次 `wt_restart.sh` **盲目重启注定登录失败的进程**，每天新增 2 次失败尝试（日志中 e75 时间点精确对应两个 cron 时刻），且 `wt_restart.sh` 的"验证"环节只确认进程存在，登录失败被原样写进无人查看的 cron 日志——**值守脚本自身在给封禁续期**。
- **另一起独立事故**: 12-01 20:40 值守重启疑似启动早期崩溃（日志在 20:40:04 初始化中途戛然而止、`AsyncArbitrageExecutor thread started` 出现两组重复），当日无夜盘进程；次日 08:40 cron 自愈。原因未查（可从 start_stdout 日志/核心转储追）。

**结论与动作（不改代码即可做）**:
1. **账户分用**：为 cta_turtle 或 WtFutuCore 之一注册第二个 SimNow 账户（根治，推荐）；或错峰停用其一。
2. `wt_restart.sh` 增加**登录结果检测**：启动后 60s 内 grep `Login failed`，连续 N 个值守窗失败则注释值守行 + 写一条高等级告警（停止无效重试=停止给封禁续期）。
3. crontab 的值守在停摆期是纯负贡献（见 1.2 告警节），恢复交易前应先人工验证登录再恢复值守。

### 1.2 告警链断裂：watchdog 没有瞎，是"告警写进了没有人的房间"

channel_watchdog.sh 三个探针（settlement-stuck / pipeline-dark / md-down）**实际上全部正确工作了**：

```
[2026-12-04 23:58:01] WD-MD-DOWN bilateral stats silent 1551600s (…bilateral_stats_20261117.log)
```

——自 11-18 起**每 2 分钟一条、连续 17 个交易日、累计约 1.2 万条** MD-DOWN 告警，指向 11-17 的最后一份双边统计文件（停摆时长 1551600s ≈ 18 天，完全正确）。但：

1. **无外送出口**：告警只写 `Logs/channel_watchdog.log` + syslog(user.err)；全服务器 grep 不到任何 mail/webhook/dingtalk 实现。`EventNotifier`（ipc:///tmp/wt_futu_mm.ipc）有发布端，消费端只有本机 runMonSvr HTTP 面板（8080），**没有人被动的、跨天的看到它**。
2. **10min 去重失效**：脚本头注释声称"同类告警 10min 去重"，实测输出 23:44/23:46/23:48…每 2 分钟一条 MD-DOWN——去重逻辑（按当日日期+kind grep 再比对时间戳）存在缺陷，18 天里从未收敛。
3. **无升级语义**：连续 17 天同一告警没有任何"级别提升/值班轰炸"机制。

**动作**:
1. 修复 watchdog 去重（简单：每 kind 每天最多 3 条——首报+每 12h 复报+终报；或 stateful 时间戳文件）。
2. **加第四探针 TD-DEAD**：检测 Runner 日志当日无 `Login succeed`（或 08:45 后仍无 `Trading channel ready`）——md-down 依赖统计文件落盘，通道死+行情活时只有这个探针能秒级定性；本次 17 天停摆中 Trader 登录失败的 error 行每天就躺在日志里。
3. **建立外送通道（最低成本方案）**: watchdog/巡检结果每日 08:50 汇总一条状态（OK 或异常清单）推送到任一即时通道（企业微信 webhook/钉钉/邮件），"每天一条"确保人能感知"从 OK 变异常"的翻转——这是整个告警体系唯一缺的一环。

### 1.3 PERF 埋点在云 VM 上系统性失效，但每天照常采集+刷 error

- 每次启动固定打印 2×2 行：`[TscClock] non-invariant TSC detected, tick-to-trade latency histogram UNRELIABLE`（生产 VM 变频/多核频率漂移，`TscClock.h:41-46` 检测正确、诚实报错——但之后**每 tick 仍照采 SIGNAL_TO_ORDER**（`StrategyCoordinator.cpp:682-684`，rdtsc→toNs 兜底系数 0.4）。
- 该环境下 PERF 的 SIGNAL_TO_ORDER 直方图、以及 `[PERF] High tick-to-quote latency` 的绝对值（阈值 500us）都不可信：11-17 夜盘 90~117 条/分钟的 warning 风暴本质是"阈值用本地物理机经验值套在云 VM 上"。
- **动作**: 非 invariant TSC 环境直接停用 TSC 埋点（启动时 `calibrate()==false` → 后续埋点分支跳过，error 降为一次性 info）；tick-to-quote 告警改用 `evaluateAndResetWindow` 的窗口 p99 触发（已有基础设施，见 2.2）。

---

## 二、高优先级代码缺陷（P1）—— 代码与日志双实证

### 2.1 closeout 重试耗尽后无限刷屏、无终态（`FutuRiskMonitor.cpp:1050-1075`）

**日志实证**: 11-17 凌晨 00:58 夜盘 closeout 首单 FAK 零成交被拒 → `CLOSEOUT_FAILED (retry 1/10)` → **00:58:35 ~ 00:59:59 持续 85 秒共 157 行** `[CLOSEOUT] Max retries (10) exhausted, manual intervention required`，**每 tick 一条**。

**代码机制**: `checkCloseoutRetry()` 在 `state==FAILED && retry_count>=max_retries` 分支中：

```cpp
// FutuRiskMonitor.cpp:1056-1059
if (_closeout_state.retry_count >= _closeout_state.max_retries) {
    WTSLogger::error("[CLOSEOUT] Max retries ({}) exhausted, manual intervention required", ...);
    return false;   // ← 只 return，状态仍停在 FAILED，下一 tick 再来
}
```

调用点 `CloseoutOrchestrator.cpp:79`（processTriggerImpl Stage 0，每 tick）→ 语义上"manual intervention required"却每 tick 重复喊，既无 FAILED_FINAL 终态停止重试，也无告警升级（无 EventNotifier 外发）。同类事故在 10 月已反复发生（每收盘日 97~313 行），说明该缺陷在夜盘/白盘所有 closeout 失败场景都会复现。

**修复方案（小改动）**:
1. 状态机加 `FAILED_FINAL`（或 `exhausted` 闩锁标志）：首次进入时打一次 ERROR + `broadcastAlert("CLOSEOUT_FAILED_FINAL", …)`（EventNotifier 外送），之后 `checkCloseoutRetry` 对该态静默返回。
2. `retry_interval_ms` 重试期间也不该每 tick 评估——当前 FAIL→RETRYING 的窗口期评估由时间戳守卫保护，但耗尽态没有等价守卫（加一个 `_max_retry_reported` 布尔即可）。
3. 终态的解除仅两处：`resetCloseout(force=true)`（session begin，已存在）与人工干预路径。

### 2.2 PERF 延迟告警无节流（`PerformanceMonitor.cpp:30-34`）

**日志实证**: 11-17 单日 3752 条 `[PERF] High tick-to-quote latency` warning（全天日志 21642 行的 17%），夜盘每分钟 90~117 条。

**代码机制**: `recordTickToQuote()` 每 tick 超 `_latency_threshold_ns` 即 warn。配置结构里**明明已有** `FutuMmConfig::Perf.alert_throttle_ms`（默认 300000，注释"同通道告警日志限频"）——但该字段只接到了 `checkThresholds` 的通道告警，**没有接到这个逐样本告警**。

**修复方案**: 三选一（推荐 c）：
a) 给 `recordTickToQuote` 加按通道时间戳节流（复用 alert_throttle_ms）；
b) 删除逐样本告警，改为在 `evaluateAndResetWindow`（每 60s 结窗）时若窗口 p99 超阈值才告警一次——基础设施已存在（F-core P2 已做窗口化改造）；
c) b) + 窗口 EPISODE 计数（连续 N 窗超限再升级 error）。
同时阈值 500us 对云 VM 不切实际（见 1.3），应配置化上调或直接用 p99。

### 2.3 日亏锚定跨交易日携带：同笔亏损两个交易日各熔断一次

**日志实证（11-16）**: 周五夜 closeout 强平致 -40,680 熔断 IRREVERSIBLE → 周一 07:02 重启即 `LOSS_CRITICAL -34,960` → 09:00 达 -41,740 → ao 策略**开盘即全天 IRREVERSIBLE 停机**，全天零报价。

**代码机制（本次逐行复核确认）**:
- `FutuPortfolio::setShadowFromEngine()`（FutuPortfolio.cpp:206-217）: `unrealized` 以 `day_open_unrealized` 锚定差值计算；锚在 `resetDailyPnl()`（onSessionBegin 调用）后首次镜像时重建。
- 引擎本地 profit 的口径在重启后从持仓文件恢复——**持仓过夜的浮亏（含周五已实现亏损沉淀在成本基的部分）在新进程首次锚定时全额成为"当日日亏"**；`resetDailyPnl` 只清累计字段，清不掉成本基携带的历史亏损。
- 结果：周五的亏损周五熔断一次（正确），周一开盘又全额计入周一（同一个持仓风险被第二次熔断），且 IRREVERSIBLE 无自愈路径 → 全天死机放大损失。

**修复方向**（需设计评审，涉及持仓账权威口径，即已立项未执行的"批 A 持仓账"范畴）:
1. 明确"日亏"定义：**当日已实现 + 当日开盘锚定浮亏变化**（持仓过夜的既有浮亏不计入新一日日亏，只计入总权益风控）——开盘锚必须持久化（跨重启），不能以"进程生命周期首次镜像"为锚（当前 `day_unrealized_anchor_valid` 恰是进程生命周期语义）。
2. `hasStaleCostBasis` 降级路径保留，但"重启后成本基含历史亏损"不应与"当日亏损"混淆。
3. 回归判据：用 11-13→11-16 的日志重放——周五熔断后周一开盘日亏应从 0 起算。

### 2.4 halt×closeout defer 死锁（周五夜事故链的核心）

**代码机制（双端实证）**:
- `RiskCoordinator.cpp:268-277`: IRREVERSIBLE HALT 时若 closeout 活跃则 `forceFlatAll deferred to closeout`（防跨源双卖，逻辑本身合理）；
- `CloseoutOrchestrator.cpp:198-200`: executor 在 `isTradingHalted() && IRREVERSIBLE` 时**停止发单转 FAILED**；
- 组合结果：HALT 让位 closeout、closeout 被 HALT 阻断——**周五夜 00:58 起实际持仓未强平、状态挂死至重启**。周一 09:00 强平能执行仅因 cron 重启清了 halt。
- retry 循环（checkCloseoutRetry）不评估"halt 仍在"——FAILED→RETRYING 后再撞同一堵墙，retry 预算被无意义消耗（11-17 的 157 行风暴即此形态叠加）。

**修复方向**: closeout 是风险收敛动作，与 HALT 目的一致（代码注释自己也承认）。方案：IRREVERSIBLE halt 与 closeout 活跃期的优先级裁定单点化——closeout 活跃期 HALT 的 forceFlat 让位 closeout 执行（closeout 不被阻断，但下单前逐单过 risk 前置校验）；或 closeout 被阻断时直接 `FAILED_FINAL` + 显式告警"HALT×closeout 互斥，需人工"（把死锁变成醒目的终态）。**禁止现状**：defer + 阻断 + 无限重试三态并存。

### 2.5 ec 策略软限高于硬顶（配置缺陷，每天实证）

每个启动日稳定输出：

```
[Config validation WARNING] INE.ec2701/ec2612: maxDelta(30) > maxPosition(24) — 软限无意义
[HOTPARAM-CHECK] portfolio_max_delta(30) > contract maxPosition(24)
```

- 代码校验（UftFutuMmStrategy.cpp:440-447）正确地拒绝了它，但仅是 warning；热参文件 `hotparams_ec.yaml`（mtime 10-13）的 `portfolio_max_delta/contract_max_delta` 仍为 30。
- **动作**: 热参对齐 24（或 12），一行改动 + 重启或热更即可消除；这是校验器发现的真实配置错误，警告存在 25+ 个交易日无人处理——同样应进"每日巡检必须清零的启动警告"清单（见 5.4）。

---

### 2.6 `exitToQuoting` 不镜像位图——halt-shadow 影子期达标的定时炸弹（子代理审查发现，行级实证）

**位置**: `TradingState.h:139-144`；生产调用点 `StrategyCoordinator.cpp:627`（夜盘 closeout 完成后恢复报价）。

```cpp
void exitToQuoting()
{
    _check_writer_thread();
    phase.store(MmPhase::QUOTING, std::memory_order_release);
    qphase.store(QuotingPhase::NORMAL, std::memory_order_release);  // ← 漏 mirrorQPhase(NORMAL)
}
```

对照其余全部 qphase 写路径（setQuotingPhase:176 / tryResumeFrom:199 / resumeFromRisk:208 / reset:223）均正确镜像，**唯独此函数漏了**。若夜盘 closeout 前 qphase 停在 TOXICITY/ERROR/RISK_HALTED，恢复后 `_halt_reasons` 的 `HR_QPHASE_*` 残留置位：

1. `halt_shadow` KPI（影子期验收标准"≥3 交易日零不一致才切门禁读点"）**从该时刻起永久不匹配**——一个残留位即可让影子期永不达标；
2. `HaltGate::statusLine`（5min KPI 行）此后永远显示错误的停报原因，误导排障；
3. 一旦切到 UNION/BITS 门禁模式，stale 位导致已恢复的策略被持续多停报。

**修复**: 一行 `mirrorQPhase(QuotingPhase::NORMAL);` + exitToQuoting 镜像一致性回归测试（当前 `TestUnits` 对该函数零覆盖）。**建议列为全部代码修复中的第一优先**。

### 2.7 监控/配置链的其他中危发现（子代理逐行审查，均为行级实证）

| # | 位置 | 问题 | 影响 |
|---|---|---|---|
| 1 | FutuHotParamManager.cpp:248/254/170 | watcher 线程**裸写非原子 `double*`**（共享内存），与 tick 线程读并发——C++ 层面数据竞争（x86-64 对齐 8B 实践无症状，换平台/TSAN 实锤） | 热参链 V8-P0-1 改造后仍残留的最后一级真实跨线程点 |
| 2 | FutuHotParamManager.cpp:241-257 | 24 参数逐键写无整体性，drain 可读到**半新半旧参数组**（如 min/max_spread_mult 瞬时倒置） | 概率低但 crossCheck 防的病态恰可在撕裂窗形成 |
| 3 | PerformanceMonitor.cpp:230-319 | `getSummary` 在 `_cb_mtx` 内 **7×16384 元素 vector+sort（≈1MB 分配）**，持大锁毫秒级——阻塞 Td 回调 + 污染自身 p99（测量者效应） | 60s 一次的尖峰会进入自己测的直方图 |
| 4 | PerformanceMonitor.cpp:321-342 | `reset()` 漏清 `_quote_lock_hold_history`/`_order_cb_wait_history`/`_last_win_p99_ns`/`_last_win_count` | 日切后摘要/KPI 残留昨窗读数 |
| 5 | PerformanceMonitor.h:314-360 | **ORDER_TO_ACK / CANCEL_TO_ACK 通道零喂入**（ScopedTimer/PERF_TIMER 全仓无使用）——下单/撤单回报延迟无监控，架子俱全给人"已覆盖"错觉 | 做市最关键的回报延迟维度是盲区 |
| 6 | PerformanceMonitor.h:5 vs RingBuffer.hpp:9 | "lock-free"宣称 vs RingBuffer 明确 thread-unsafe；跨线程读写现实安全**纯靠 _cb_mtx**——若将来真去大锁立即成真竞争 | 契约脆弱，文件头注释误导维护者 |
| 7 | BilateralQuoteStats.h:161-178 | `onSessionStart` 漏复位 `_section_start_units`/`_last_update_units`（重启续算路径 seedFrom 反而是对的）→ **每天首段 live 行 el/cov 恒 0** 直至首次 flushSection | 做市义务覆盖率在每日第一节失真——恰是合规考核数据 |
| 8 | SessionPhaseManager.cpp:67-88 | `sectionIndex` 对跨午夜节（21:00→02:30）**午夜后恒 -1**（回绕逻辑只写进了 inNightCloseoutWindow） | 统计沉默 watchdog 的"同节断档 vs 跨节跳段"判定在夜盘后半夜失效 |
| 9 | PerformanceAnalyzer.cpp:205-209, 316-324 | `resetDaily()` 全仓零生产调用者 → `_trading_days` 恒 0 → **Sharpe 年化因子按全历史成交数放大**，多日运行系统性高估 √天数 倍 | 绩效输出失真 |
| 10 | PerformanceAnalyzer.cpp:243 | PnL 归因**量纲混用**：spread_pnl 是无量纲 tick 比率，与货币量纲的 inventory/alpha/timing 直接相加（timing 残差恒等恰好掩盖失真） | "spread 贡献占比"完全不可信 |
| 11 | PerformanceAnalyzer.h:99-131 | `PerformanceMetrics` 约半数字段从不填充恒 0（unrealized_pnl/sortino/cross_rate/avg_inventory 等） | 消费方读到静默 0 |
| 12 | FutuComponentFactory.cpp:143-151 | `createPerformanceAnalyzer` **忽略 config 参数**（与头文件契约相悖），strong_alpha_threshold=0.3 硬编码 | "改 yaml 就行"是错觉 |
| 13 | FutuConfigLoader.cpp:198 | `latencyThreshold` double→uint64 无范围校验（负值 UB 回绕），perf 参数零校验（业务参数却有全套） | 监控阈值可静默失效 |
| 14 | FutuConfigAudit.cpp:84 | 数组**只审计前 32 个元素**，contracts>32 后续元素键静默脱离审计，无告警 | 与模块使命（消除静默无效配置）直接相悖 |
| 15 | TradingState.h:230-244 | `mirrorQPhase` 先 clear×4 后 raise——BITS 门禁阶段存在瞬时零位图漏停窗口（影子模式无害） | 切 BITS 模式前必须改原子合并 |
| 16 | 热参/启动双口径 | `max_price_deviation` 热参界 [0,1e6] vs loader warn (0,100]；`protectTicks` 启动零校验 vs 热参 [0.5,10000] | 同参数两套边界，运维困惑"热更为何拒收" |

**测试覆盖缺口（子代理 grep 实证）**: `BilateralQuoteStats`（0 个测试，却承载做市义务合规统计、历史 5 轮修补）、`SessionPhaseManager`（0，历史 bug 高发区）、`MonitorBridge`（0）——**建议列为补测最高优先**；另缺 exitToQuoting 镜像回归、PerformanceMonitor reset 完整性断言。

### 2.8 ToxicFlowDetector/RealizedToxicity 跨线程裸读写——直接驱动 TOXICITY 相位的 UB（子代理审查发现，全清单两个高危之一）

**位置**: `ToxicFlowDetector.cpp:89-93` + `RealizedToxicity.cpp:19-24, 30-60`。

```cpp
void ToxicFlowDetector::onSelfTradeCalibration(const CalibrationResult& calibration) {
    _realized.onCalibration(calibration);   // TdSpi 线程 (FutuRuntimeOps.cpp:287, on_trade 回调)
    _cache_dirty = true;                    // 裸 bool
}
```

- **写侧（TdSpi）**: `onCalibration` 无锁写 `_latest_calibration`（7 个 double 的结构体，**可撕裂**）、`_has_calibration_data`、`_cache_dirty`；
- **读侧（MdSpi）**: `analyze()`（StrategyCoordinator.cpp:1163）→ `updateCache()` 写 `_cached_metrics` 并读 `_latest_calibration`。

这是**裸 bool + 非原子 struct 的跨线程并发读写，C++ 标准 UB**；撕裂的 CalibrationResult 直接产生错误的 toxic_score → **TOXICITY 相位误翻转（双边报价误暂停/漏暂停）**。关键对照：`SelfTradeCalibrator` 在 V8-R6 已把同类 Td/Md 双线程触碰全方法收编 RecursiveSpinLock 并配 2 万次并发回归测试（test_v9_r6a）——**门面 ToxicFlowDetector 与 RealizedToxicity 漏收编，属同一批次修复的遗漏点**。修复即按 SelfTradeCalibrator 的模板收编（头文件注释明言双线程是常态）。

### 2.9 信号/毒性/自成交链的其他中危发现（子代理逐行审查，行级实证）

**"保护看似存在、实则失效"类**（最危险的语义陷阱）：

| # | 位置 | 问题 | 影响 |
|---|---|---|---|
| 1 | SpreadOptimizer.cpp:210-216/222-223 | `GLFTResult::pause_quoting` **全仓零消费者**（coordinator 只取 skew/spread_mult/bid/ask）：交叉报价保护只剩对称重算半截效果，`spread_mult≥2.7` runaway 熔断**整体失效** | 两道保护在代码里"看起来存在" |
| 2 | SpreadOptimizer.cpp:221 + .h:87-115 | `base_spread=0` 除零 → spread_mult=NaN → 暂停比较恒 false **静默旁路**；GLFTParams::fromVariant 零校验（对比 ToxicityParams 有完整边界校验） | 配置错误以 NaN 形态扩散下游 |
| 3 | PredictiveToxicity.cpp:63 注释 vs :90 代码 | 桶满**整体重置丢弃超桶余量**，与注释"余量带入下桶不丢弃"直接矛盾，偏离经典 VPIN 结转口径 | 大单聚集信号弱化 |
| 4 | TickTransactionInferer.cpp:386 | RingBuffer 256 容量满时**静默覆盖**旧记录，绕过对称扣减 → 突发行情下 imbalance/large_trade_ratio **单调漂移**并喂给毒性通道（V8-R3 只修了时间路径，漏了容量路径） | 成交爆发场景统计失真 |
| 5 | QuotePolicyChain.h:245-274 | 无 `ctx.mid>0` 守卫：mid=0（空盘口/脏 tick）时 dist_lower 为负恒 ≤0.5 → **L3 锁板误判 → 双边暂停 + error 级刷屏** | 与同文件 L0 的 `_touch_active` 边沿节流形成双标 |
| 6 | QuotePolicyChain.h:263-278 | L2 warn / L3 error **每 tick 重复输出无边沿节流**（贴板期可持续数分钟，500ms tick 下每合约每秒 2 行高级别日志） | 比已治理的 debug 刷屏更高级别的洪水 |

**其他中危**：SelfTradeCalibrator.cpp:177 无符号下溢（Td/Md 事件次序交错时未成熟 fill 立即入分析）；:185-198 adverse 判定用"当前 mid−成交时 mid"且保留 10× 窗口无评估上限（realized 毒性语义随 hold 时长漂移）；RealizedToxicity.cpp:40-42 `avg_adverse_move = toxicity_level×2.0` 伪造指标（adverse_fills 由比率取整倒算）；PredictiveToxicity.cpp:191 warmup 期 vpin=0 仍占权重 → alpha 通道被稀释一半；is_toxic OR 判定在 Predictive/门面双层各实现一份（前者输出被丢弃）。

**死代码复核与分类（按"配置门控/未启用功能/功能重复"三问重新裁定，2026-12-05 复核）**——初版报告中 `MarketMakingEnhancer 应整体删除` 的判断**有误，予以纠正**：

- **`MarketMakingEnhancer` —— 保留，禁止清理（功能未启用，非死代码）**：复核证实其内部调用链活跃——`SpreadArbitrageManager.cpp:360` `_mm_enhancer->calculateAdjustment(...)`（getQuotingAdjustmentForLeg 路径内）、`:906` reset；输出经 `QuotePolicyChain.h:176-194` 的 B6 观测模式消费，**运行期开关 `s_observe_enhancer` 默认关**（v7.7 性能#3 注释）。这是有意的分阶段接线（B6 计划"激活死代码优先：接线收尾"），删除=丢弃分阶段工作。初版子代理称"observe 实体与该类无关"系误判（该类恰在调用链内部）。是否提前接线或永久下线，**独立裁决，不属清理批次**。
- **`SelfTradePrevention` 七个转发方法 —— 可清理（功能重复，他处已实现）**：`checkOrder/checkArbitrageOrder/trackMMOrder/updateOrderQty/hasMMOrders/getBestMMBuy/getBestMMSell` 全部是 UnifiedOrderTracker 同名方法的转发壳，而生产路径（FutuQuoter.cpp:285/300/395 等、FutuRuntimeOps.cpp:1030）**直接调 tracker**；配置键 `modules.selfTradePrevention.enabled` 驱动的也是 tracker 的 checkSelfTrade（FutuModuleAssembler.cpp:323）而非本类。删除仅限这 7 个重复转发方法 + Action 枚举自映射（:77-90），**类本身保留**（clear/untrackOrder/getMMBuy/getMMSellOrders 仍被 FutuRuntimeOps/ArbExecutionBridge 使用）。附带修复：`clear()` 现为 no-op 而调用点当真——应让语义真实或删除调用点。
- **应接线而非删除的"零喂入"项**：ORDER_TO_ACK / CANCEL_TO_ACK 延迟通道（架子在、喂入缺失——做市最关键的回报延迟维度，应在 TdSpi 回调接线而非删架子）；`PerformanceAnalyzer::resetDaily`（接线 onSessionBegin 即同时修复 Sharpe 年化与 `_trading_days` 死字段）；ComponentFactory 两个 create 忽略 config（接线）；`pause_quoting` 消费者与 TickTransactionInferer `last_vol` 死参数（均为"意图未实现"——实现或删除，待裁决）；ToxicityMetrics 未填充字段（session-end 打印消费着恒 0 值——填真实统计或与打印方同步删除，待裁决）。
- **确认可安全清理的零散项**（无功能语义的纯残留）：`CorrelationStats::last_update` 恒 0 死字段、`PredictiveToxicity::LastTickInfo::total_volume` 死字段、SpreadOptimizer.cpp:249-258 注释掉的日志块、updateSignals/on_transaction 中 `use_spread_optimizer` 的字面空 NO-OP 分支（无论开关取值均无行为——非门控功能）。
- **休眠接口明确保留**：`TscClock::maybeRecalibrate`（V10-P2-21 注释明示"接口休眠、原子化备未来接线"）、HaltGate union/bits 模式（影子期分阶段切换的设计态）、`TradingState::_check_writer_thread`（生产有意 setExternalLocking 短路——保留或改编译期门控，不删）。
- **配置侧死键删除的边界**：白名单 21 条前缀须逐键区分——"代码已删"的键（如 stpMinPriceGap/allowSamePrice/priceAdjustTicks，CONFIG.md 已记录删除）可从生产 yaml 移除；"功能未启用"的键（如 quoting.alwaysObligation/useHedging 等）**保留并文档化，不删**。

**线程契约脆弱**：CorrelationManager 全类零锁，依赖"on_tick/on_transaction 同一 Md 线程 + 单 parser"的引擎假设（多 parser 即 unordered_dense 并发 UB，头文件未声明约束）；SpreadOptimizer seqlock 单写者假设未强制（双写者 fetch_add 相加回偶数使撕裂不可检测）。

**测试覆盖（grep 实证）**: CorrelationManager / PredictiveToxicity / ToxicFlowDetector / RealizedToxicity / SelfTradePrevention **零测试**——其中毒性链四轮历史修复（VPIN 数学/warmup/极端保护/加权归一）全部没有回归锁定；QuotePolicyChain 六策略（LimitPrice L0-L3/ColdStart/FillRetreat/ArbCloseSync）无任何直接单测（立案未落地），2.9-5/2.9-6 两类问题恰在此盲区。




---

## 三、架构评审

### 3.1 总体形态

系统实际是一个"**单进程 × 双策略实例（ao/ec）× 五线程回调域**"的复杂度体：MdSpi（行情）、TdSpi（交易）、RtTicker（定时）、arb 线程（套利）、watcher 线程（热参）五域并发，经一个 `std::recursive_mutex _cb_mtx` 大锁 + 单飞命令队列（Channel/Session 双域分拣）串行化。历史痕迹（V7/V8/V10/R 系列 + § 编号注释）显示该架构经过 ≥4 轮大改造，**当前形态是"数据否决细粒度化"后的稳定态**（注释载明 OCW p99=18.5µs、收益被框架 orderApiMutex 封顶）。**维持大锁基线是正确决策**，不建议再次尝试拆锁；但付出了以下结构代价，值得在后续演进中规划。

### 3.2 God-object 与 friend 全授权（可维护性最大风险点）

`UftFutuMmStrategy` 直接持有 **25+ 个模块实例**（portfolio/quoters×N/spread_opts×N/tracker/coordinator/market_data×N/signal_agg×N/risk_monitor/closeout_orch/closeout_executor/toxicity/calibrator/perf_monitor/perf_analyzer/mon_bridge/arb_manager/stp/order_router/async_arb/arb_bridge/liquidator/hot_mgr/hot_watcher…）。

- `FutuModuleAssembler` 与 `FutuRuntimeOps` 以 `friend` 身份**直接改写策略私有成员**；`FutuRuntimeOps::processTradeFill` 开头用 **20 个 `auto&` 别名**把私有成员逐一绑定成局部名（FutuRuntimeOps.cpp:46-66）——编译器挡不住任何拼写错，重构改名会造成静默漂移。
- **建议（演进方向，非紧急）**: 组合根收敛为显式的 `StrategyContext` 结构体（所有模块指针 + 状态），friend 改为传递该结构的公开接口；RuntimeOps 的别名绑定块随之消失。此重构可在"批 A 持仓账"动 FutuPortfolio 时顺带设计，避免单独承担回归成本。

### 3.3 恢复路径三线并行（风控状态机最大的语义漂移源）

同一套 "resumeFromRisk + unblockLong/Short + resumeQuoting + arb 复活 + riskWiden 重置" 序列存在**三份平行实现**:
1. tick 驱动: `RiskCoordinator::checkRisk` 恢复分支（RiskCoordinator.cpp:363-393）；
2. 成交驱动: `FutuRuntimeOps::processTradeFill` 恢复块（FutuRuntimeOps.cpp:350-402）；
3. 通道恢复: `FutuRuntimeOps::onChannelReady` 恢复块（FutuRuntimeOps.cpp:537-551）。

三处的守卫集合、副作用顺序各不相同（成交路径多 A1 软倍数重置与 arb 复活；通道路径多 AUTO REDUCE），互相靠注释对齐（"与 checkRisk 恢复路径统一"、"对称复活"）。每次改动必须三处同步——历史上 ARB 复活、spread_mult 残留等 bug 均源于此（注释自证）。

**建议**: 提炼 `resumeFromRiskUnified(ResumeContext)` 单一入口（守卫条件作为参数枚举），三调用点收敛；配一个状态机单测表（halt 类型 × 触发路径 × 预期副作用矩阵）锁行为。

### 3.4 双策略实例间的共享状态残留

| 项 | 位置 | 影响 |
|---|---|---|
| `static uint64_t trade_log_cnt` | FutuRuntimeOps.cpp:329 | 函数级 static，ao/ec **共享**成交采样计数器——"每 50 笔采样一条"实际是两策略合计 50 笔才采一条，单策略可观测性减半 |
| `HaltGate::mode()` | 全局静态（coordinator.yaml 根级） | 双策略共用同一门禁模式；当前恒 legacy 无害，若切 union/bits 需两策略同步 |
| `TscClock` 全部静态成员 | TscClock.h | 进程级共享，无害（校准参数全局一致） |

trade_log_cnt 应改成员变量（一行）；HaltGate mode 建议 per-strategy 化或至少文档化为"进程级共享"。

### 3.5 热路径数据结构：per-code map 查找密度

processTick/processQuoting/requoteAfterFill 链上，同一 `std::string code` 每 tick 至少经过：`_signal_aggregators→find`、`_market_data→find`、`_quoters→find`、`_spread_opts→find`（processTick:596-615 已合并为 4 次查表）+ `_last_mid→find`、`_halt_quoting_state[code]`、`_hr_slow→find`、`_hr_slow_last_ms[code]`、`_last_quote_params[code]`、`_last_requote_ms[code]`、`_last_bilateral_log_ms[code]`、`_last_bilateral_section[code]`、`_zombie_latch_ms→emplace/find`…**十余次字符串哈希/tick**。当前 2 合约规模无感，但：
- 每个"per-code 状态"散在独立 map 里，属主不一——建议合并为 `ContractRuntime` 聚合结构（一个 map 查找拿全全部 per-code 状态），一次重构消掉 10+ 个 map；
- 这是"如果扩品种（>4 合约）前必须做"的第一优先重构，配合 3.2 的 StrategyContext 一起。

### 3.6 命令队列/事件模型的正确性（正面结论）

`drainPendingCommands` 的单飞 claim + RAII 释放 + 属主域分拣 + 重算唤醒标志（UftFutuMmStrategy.cpp:990-1049）与 `handleQuotingAutoResume` 指数退避、`requoteThrottleAllow` 单向窗口等，逐行核验**未发现缺陷**；ExecGuard 防异常释放、`_cmd_has_pending` release/acquire 配对正确。该部分是全模块并发质量最高的一块。

---

## 四、代码级问题清单（按文件，P2/P3）

### FutuRiskMonitor
- `checkCloseoutRetry` 刷屏（2.1，P1）。
- `broadcastAlert` 每次 `fmt::format` 构造 message（含未告警路径）——`broadcastCostBasisStale` 已示范了先节流后 format 的正确模式，其余 broadcast 调用点可统一该模式（P3）。
- `_current_time` 由 `setCurrentTime` 注入（replay 时钟），但 `recordOrder/recordCancel/recordTrade` 直接读它做滑窗——MdSpi 每 tick 更新，TdSpi 成交时读：**回测重放/时钟冻结场景下速率窗不推进**（preCheck 注释已提及休市恒拦截"恰为期望方向"）——行为可接受但依赖隐性时序，建议在 FutuRiskMonitor.h 注释明示"rate 窗口时钟=策略 replay 时钟"。

### StrategyCoordinator
- `processQuoting` fallback_spread 兜底 `2.0`（:1344）：注释声称"不再硬编码 2.0"，实际 spread_opt 为 null 时仍回落 2.0——spread_opt 装配恒存在，属死分支+误导注释（P3）。
- `updateSignals` 中 `use_spread_optimizer` NO-OP 块（:1147-1149）与 `on_transaction` 同名 NO-OP（UftFutuMmStrategy.cpp:871-873）——字面空 if 块（无论开关取值均无行为，非门控功能），删除安全（P3，已按"配置门控/未启用/功能重复"三问复核）。
- zombie 闩锁/重探/telemetry/封顶/升级五段逻辑全部内嵌 `processAutoCancel`（:1462-1610，150 行）——正确但已到拆分阈值，建议提 ZombieLatchCoordinator（P3，与 §20.9 已批的 watchdog 项同族）。
- `_last_summary_ms/_last_kpi_ms/_last_halt_shadow_ms` 等节流戳依赖 `tc.timestamp`（exchange 时钟），11-17 的 PERF 全部挤在 00 时段即因白天通道死时钟冻结——**dark 期"周期行"整体静默是已知语义**，但 KPI/halt_shadow 的"每 5min"在停摆日一条都不打（11-18 后 `grep KPI` 全空），巡检可见性受损；建议这些低频观测行改墙钟或对齐 channel watchdog（P3）。

### OrderRouter
- `cancelOrder`（:185-199）放着现成的 `_order_source_map[localid]` 不用，**全 source×全订单 O(N) 线性扫描**定位——用 map 取 src 后只扫单桶（P2，改动小）。
- `checkSelfTrade` 每次 `std::string(code)` 临时构造（:364）传入 tracker——高频路径（arb/hedge/closeout 每单），tracker 侧已有 stringly 接口，改 string_view 或 code id（P3）。
- `cancelByPair` 对 `_oid_to_pair` 全表扫描（:265-277）——pair 单量小可接受，加注释说明复杂度假设即可（P3）。

### UnifiedOrderTracker
- `untrackOrder` 中 per-code vector `std::remove`（O(n)）+ best price 全量重算（O(n)）——MM 高频终态回调路径，n=单合约活跃单数（<32），实测可接受；`_orders_by_code` 若改 intrusive list/intrusive set 可 O(1)，**仅当扩展品种时需要**（P3）。
- `trackOrderInternal` 槽位复用 + 多索引设计良好（正面结论）。

### FutuQuoter / Portfolio / RuntimeOps
- `processTradeFill` 的 `static trade_log_cnt`（3.4，P2）。
- `on_position`（UftFutuMmStrategy.cpp:932-942）: `local_pos` 变量取 `prevol` 后除 debug 日志外无消费，紧接又取 `stra_get_local_position`——冗余（P3）。
- `FutuPortfolio::addContract` 构造期 `_code_to_state` 存 index 而非指针——正确防御 vector 扩容；`onTick` 每次 `markAggregatesDirty()` + bid/ask 写入在无成交 tick 也持续置脏——聚合重算频率=tick 频率，可确认 `getAggregates` 的脏标收敛成本（P3，量级可测后再定）。
- 日志口径：`cs->prev_position` 依赖 onTradeFill 先写 prev 再镜像引擎 net（:165-171 注释自证链路），链路成立但任何新增写 position 的路径都会污染 effectStr——加断言或集中写点（P3）。

### 配置审计/白名单（维护性专项）
- `registerConfigAuditWhitelist` 21 条前缀豁免中，注释自证其中一批是"已删除功能的死键"（`quoting.maxObligationSpread` 等）——**死键应从生产配置文件删除而非永久白名单豁免**；当前 ec 的 `coordinator_ec.yaml` 仍配 `bilateralStatsLogDir/bilateralStatsLogIntervalSec` 却无读取点（12-04 启动实证 UNKNOWN 告警；实为该策略 `bilateral_stats` 未启用/读取点在 coordinator.yaml 单源）——白名单每条都应是临时过渡，建立"每月清零 UNKNOWN 告警"机制（P2）。
- `HOTPARAM-DRIFT` 每天警告 ao 的 `base_spread 2.0→1.5`、`protect_ticks -1→1`（12-04 实证）：**回测/实盘行为分叉点**被正确的暴露了，但 25+ 天无人处置——要么热参回写 config 对齐，要么承认热参为权威并删 config 侧同键，消除每天的分叉噪声（P2）。

---

## 五、日志体系治理（横切）

当前日志质量两极：热路径闸门（HotLogGate 1/10 采样、LIMIT/nan/limit 板 1/256、1/4096 节流）做得相当好；但**持续性状态告警**缺节流统一机制，逐个手写节流戳（`_last_halt_log_ms`、`_last_delta_warn_ms`、`_arb_alert_last_ms`、`_last_channel_dark_warn_ms`…）导致：

| 告警源 | 实测日量 | 根因 |
|---|---|---|
| `[PERF] High tick-to-quote` | 3752 | 无节流（2.2） |
| `[CLOSEOUT] Max retries` | 157（事故日）| 无终态（2.1） |
| `Trading still halted` | 1095（halt 日）| 有 5s 节流但仍 30/分钟 |
| `WD-MD-DOWN` | ~720（watchdog）| 去重失效（1.2） |

**建议**: 提供 `AlertThrottle(kind, window)` 单一工具（时间戳 map + spinlock，`_arb_alert_last_ms` 模式的泛化），全模块 ~10 处手写节流统一收编；状态类告警一律"进入报一次、持续期低频心跳（每 5min）、退出报一次"三段式。

---

## 六、分批优化路线图（建议排序，全部待确认后实施）

### 批次 U1 — 生产恢复与运维止血（当天，零代码/仅脚本）
1. SimNow 账户分用或停用一方（用户操作）；解封后人工 `wt_restart.sh` 重启并验证 `Login succeed` + `Trading channel ready`。
2. `wt_restart.sh` 登录失败检测 + 连续失败自动停值守并写高等级告警。
3. `channel_watchdog.sh` 去重修复 + 新增 TD-DEAD 探针（当日无 Login succeed 即告警）。
4. 每日 08:50 巡检状态一行推送（webhook/邮件，任选最简）。
5. 热参对齐：ec max_delta 30→24；ao base_spread/protect_ticks 分叉裁决。
6. **（低延迟 L4，可选零代码项，见 §7.2）**：CTP flow 目录迁 tmpfs；taskset 绑核（顺带修复 TSC 测量）；jemalloc LD_PRELOAD 试点。

### 批次 U2 — 告警与状态机修复（代码，1~2 天，纯策略层）
1. **`exitToQuoting` 补 mirrorQPhase + 回归测试（2.6，一行修复）**。
2. **ToxicFlowDetector/RealizedToxicity 跨线程收编（2.8，按 SelfTradeCalibrator V8-R6 模板 + 并发回归）**。
3. closeout FAILED_FINAL 终态 + 一次性告警（2.1）。
4. PERF 告警改窗口 p99 + 接 alert_throttle_ms（2.2）；非 invariant TSC 环境停用 TSC 埋点（1.3）；`getSummary` 移出 `_cb_mtx` 或改近似分位（2.7-3）；`reset()` 复位补全（2.7-4）。
5. QuotePolicyChain：LimitPrice 加 `mid>0` 守卫 + L2/L3 边沿节流（对齐同文件 L0 `_touch_active` 模式，2.9-5/6）。
6. trade_log_cnt static 治理（3.4）。
7. 回归：TestUnits + 停摆前正常夜盘对照（QUOTE 采样量级、告警行数计数断言）。

### 批次 U3 — 口径与死锁（代码，需设计评审）
1. 日亏锚定重构（2.3，与已立项"批 A 持仓账"合并执行）。
2. halt×closeout 互斥裁定单点化（2.4）。
3. 恢复路径三线合一（3.3）。
4. 统计口径修复群：BilateralQuoteStats onSessionStart 复位补全（2.7-7）、SessionPhaseManager sectionIndex 跨午夜回绕（2.7-8）、PerformanceAnalyzer Sharpe 年化/PnL 归因量纲（2.7-9/10）、热参共享内存原子性方案（2.7-1/2）。
5. "保护失效"修复群（需逐项语义评审）：SpreadOptimizer base_spread 除零校验 + pause_quoting 消费者裁决（2.9-1/2）、VPIN 桶余量结转口径（2.9-3）、TickTransactionInferer 容量路径对称扣减（2.9-4）、SelfTradeCalibrator elapsed 下溢守卫 + adverse 评估窗口上限（2.9 其他中危）。
6. 补测：BilateralQuoteStats / SessionPhaseManager / MonitorBridge / **CorrelationManager / 毒性链 / QuotePolicyChain 六策略**（2.7、2.9 测试缺口）。
7. **低延迟项（§7.2）**：① 分位数在线算法（P²）+ 摘要格式化移出 `_cb_mtx`（L2，兼具修复测量者效应）；② **积压降级梯子**（L3 新提案：墙钟−exchange 时差超阈值时跳过非必要 stage，报价/硬风控永不降级）；③ 延迟预算表建立（§7.5 验收基线）。

### 批次 U4 — 结构重构（择机，扩展品种前必须）
1. `ContractRuntime` 聚合 per-code 状态（3.5）。
2. StrategyContext 收敛组合根 + friend 退役（3.2）。
3. OrderRouter::cancelOrder 索引化（P2 小改动可先行）。

### 批次 U5 — 清理与接线（2026-12-05 复核：按"配置门控/未启用/功能重复"三问分类，杜绝误删）

**A. 可清理（功能重复/他处已实现/纯字面残留——已逐项代码复核）**
1. SelfTradePrevention 7 个转发方法 + Action 枚举自映射（生产直用 UnifiedOrderTracker；类保留，clear/untrackOrder/getMM*Orders 在用）+ `clear()` no-op 语义修复。
2. 纯死字段：CorrelationStats::last_update、PredictiveToxicity::LastTickInfo::total_volume。
3. 字面 NO-OP if 分支（updateSignals/on_transaction 的 use_spread_optimizer 空块）+ SpreadOptimizer 注释掉的日志块。
4. OrderRouter::cancelOrder 索引化（P2，同 U4-3 可先行）。

**B. 应接线而非删除（未启用/未实现的功能——禁止当死代码清理）**
1. ORDER_TO_ACK / CANCEL_TO_ACK 延迟通道喂入（TdSpi 回调接线，补齐做市回报延迟监控）。
2. PerformanceAnalyzer::resetDaily 接线 onSessionBegin（一并修复 Sharpe 年化失真）。
3. ComponentFactory 两个 create 的 config 接线（createPerformanceAnalyzer / createAsyncArbitrageExecutor）。
4. 待裁决的"意图未实现"：pause_quoting 消费者、TickTransactionInferer last_vol 参数、ToxicityMetrics 未填充字段（填真实统计或与 session-end 打印同步删除）、PerformanceAnalyzer avg_cost。
5. latencyThreshold/perf 参数校验、ConfigAudit 32 元素上限告警、"lock-free"注释纠偏。

**C. 明确保留（休眠/观测/分阶段——不清理）**
1. **MarketMakingEnhancer 整模块**：内部调用链活跃（SpreadArbitrageManager.cpp:360/906）+ B6 观测开关 `s_observe_enhancer` 默认关——属"功能未启用"，曾误判已纠正；接线或下线独立裁决。
2. HaltGate union/bits 模式（影子期切换设计态）、TscClock::maybeRecalibrate（文档化休眠接口）、TradingState::_check_writer_thread（生产有意短路）。
3. 配置白名单：仅删"代码已删"的键（stpMinPriceGap 等）；"功能未启用"键（alwaysObligation/useHedging 等）保留并文档化。

---

## 七、低延迟专项评估（架构方向，2026-12-05 补充）

### 7.1 延迟画像与"先修尺子"

两段预算必须分开评估：**A 段** = tick 到达 → 报价决策 → 发单离手（策略侧可控，µs 级）；**B 段** = 柜台往返（SimNow + 云 VM，ms 级，部署侧主导）。当前实测：

| 观测 | 数值 | 含义 |
|---|---|---|
| tick-to-quote p99（本机） | ~330µs | 策略侧基线 |
| tick-to-quote（云 VM 夜盘） | 常 >500µs，告警 3752 条/日 | 环境 + 积压放大 |
| **大锁下 Td 回调等待（OCW p99）** | **18.5µs** | **大锁不是延迟瓶颈**——拆锁收益上限 18.5µs 且被框架 orderApiMutex 封顶（§3.1 已裁决，勿重开） |
| TSC 直方图 | **不可靠**（云 VM non-invariant） | 当前所有 tick-to-trade 细分数据不可信 |

结论：A 段的 300~600µs 里，大锁 ≤18.5µs、核心决策计算（skew/GLFT/quote chain）估 1~5µs——**大头在框架 tick 分发（CTP 解码→回调派发）、锁内日志/IO 常数、VM 调度抖动**。而开盘洪峰期存在一个**正反馈环**：tick 慢 → 超阈值告警 → 告警 fmt+IO 在锁内执行 → 每 tick 更慢 → 积压更深（告警每分钟 90~117 条即此形态）。

### 7.2 确定存在的优化空间（按杠杆排序，全部代码级实证）

**L1 — 打断"慢→日志→更慢"环（收益最大、风险最低，多数已在 U2）**：per-sample PERF warn（PerformanceMonitor.cpp:30，超阈值 tick 每条告警，风暴期每分钟百余条，全部在 `_cb_mtx` 内 fmt+落日志）；LIMIT L2/L3 每 tick 重复告警（QuotePolicyChain.h:263-278，贴板期持续数分钟）；DIAG 5s 节流告警。这些既是日志问题更是延迟问题——L1 修复后风暴期每 tick 可省数十 µs，直接提高积压排干率。

**L2 — 消除锁内毫秒级尖峰（已在 U2，归入延迟视角）**：`getSummary` 每 60s 在 `_cb_mtx` 内做 7×16K 元素排序（≈1MB 分配 + 7 次 O(n log n)，StrategyCoordinator.cpp:696 调用点）。改法：分位数改**在线算法（P² 或增量直方图）**——每样本 O(1) 更新、永不排序；摘要格式化移锁外。顺带修复"测量者效应"（尖峰污染自己测的 p99）。

**L3 — 开盘洪峰积压的排干率（行为级新提案，需设计评审）**：
- 常数削减：per-code 状态聚合 ContractRuntime（3.5，每 tick 10+ 次字符串哈希 → 1）；SpreadOptimizer seqlock 快照 4→1 次；ColdStart 快照 2→1 次（QuotePolicyChain.h:293-306）。
- **积压降级梯子（新）**：以 `_channel_lost_since_ms` 同款手段监测"墙钟−exchange 时刻"差值，超过阈值（如 >500ms）时按梯子跳过**非必要 stage**——SelfTradeCalibrator/CorrelationManager 更新、BilateralStats 周期行、TOXIC debug 采样；**报价与硬风控 stage 永不降级**；追平后自动恢复。目标：洪峰期把每 tick 成本压到决策+发单最小集，让 MdSpi 队列以最大速率排空。

**L4 — 环境/部署层（零代码，当天可做，SimNow 也受益）**：
- **CTP flow 目录迁 tmpfs**（`/dev/shm`）：CTP SDK 在**报单路径内同步写 flow 文件**，tdtraders.yaml 中 flowdir 当前为注释默认值落磁盘——迁 tmpfs 是标准低延迟部署惯例，直接缩短 B 段客户端侧。
- **taskset 绑核**：把 MdSpi/TdSpi 线程钉在固定核（进程级 taskset 即可起步）——减少迁移与抢占，**顺带修复 TSC 测量**（迁移恰是 non-invariant TSC 读数漂移的主因之一，7.1 的"尺子"问题可能一并缓解）。
- **jemalloc/tcmalloc LD_PRELOAD**：多线程日志+成交路径的分配尾延迟；云 VM glibc 锁竞争可测得再定。
- 日志 sink 收敛：Parser/Trader/Strategy 三个 debug 级 daily_file sink 在风暴期的写放大可测（当前量级小，列为观测项）。

**L5 — 行为层：撤单 churn 即回调流量**：每次撤单 = 一次 TdSpi 回调 = 一次大锁竞争（OCW p99 18.5µs 的来源）+ 一次 CTP 流控预算消耗（撤单上限 470/日）。sticky/improve-retreat 阈值调优减少无谓 cancel-replace，既是成本也是延迟。回测量化：`_stats.orders_canceled / orders_placed` 比率趋势。

**L6 — 套利线程唤醒（仅当套利延迟被证敏感）**：AsyncArbitrageExecutor 当前为条件变量模式（日志实证），唤醒成本 µs~数十 µs 量级；若价差套利对腿延迟敏感，可改自旋+CV 混合。先测量（arb push→execute 埋点已有）再动。

### 7.3 不建议重开的路线（均有数据否决记录）

拆大锁/细粒度锁（收益 ≤18.5µs 且 6 处假无锁前科）；无锁 quoter（框架 orderApiMutex 封顶）；内核旁路（云 VM 无权限）。**低延迟的正确姿势是缩小临界区常数，而非增加并发度。**

### 7.4 量级跃迁在部署层，不在代码层

SimNow 前置（tcp://182.254.243.31）+ 云 VM 的网络往返为 ms 级，**比 A 段全部策略开销大一个数量级以上**——策略侧把 300µs 压到 100µs 在 SimNow 上无感。代码侧工作的价值在于：生产化迁移到券商实盘柜台/托管机房/专线时，A 段常数直接决定真实竞争力。因此建议顺序：**先修尺子（TSC/绑核）→ L1/L2/L4 立即做 → L3 梯子与 ContractRuntime 在扩品种前做 → L5/L6 数据驱动再定**。

### 7.5 验收判据

测量修复后建立**延迟预算表**（框架分发/策略计算/锁等待/日志/发单离手 各段 p50/p99），纳入每批改动后的回归对比；U1-U5 各批的延迟相关项以此为判据，禁止无测量的"感觉更快"。

**基线表（2026-12-06 建立；数据源 = 11-17 正常做市日日志 + 既有埋点记录）**:

| 段 | 指标 | 基线值 | 来源 | 修复后复测口径 |
|---|---|---|---|---|
| 策略决策+发单 | tick-to-quote p99 | ~330µs（本机）/ >500µs 告警 3752 条/日（云 VM 夜盘） | AGENTS 记录 + 11-17 [PERF] 告警 | PERF 摘要行（P² 在线分位，12-06 起口径=当日累计） |
| 大锁等待 | OrderCbWait p99 | 18.5µs | OCW 埋点（去大锁评估记录） | PERF 摘要 OrderCbWait 行 |
| 锁内发单段 | QuoteLockHold p99 | 未单独记录（埋点已在，TSC 环境不可靠） | — | 同上（TSC 停用后该通道暂停采集，chrono 化后恢复） |
| 报单→确认 | Order-to-Ack p99 | **无数据**（通道零喂入） | 审计 2.7-5 | **12-06 已接线**，解封后首个交易日可采 |
| 撤单→终态 | Cancel-to-Ack p99 | **无数据**（通道零喂入） | 审计 2.7-5 | **12-06 已接线**，同上 |
| 柜台往返（B 段） | 交易所 RTT | ms 级（SimNow+云 VM，未直接测量） | 部署形态推断 | Order-to-Ack 减去客户端段近似 |
| 测量可信度 | TSC 直方图 | **不可靠**（non-invariant） | 每日启动 error | 12-06 起 TSC 埋点停用（warn 一次性），待 chrono 化恢复 |

**复测触发点**: SimNow 解封后首个正常夜盘 —— 对比 [PERF] 摘要行（新 P² 口径）与本表基线，验证 L1（告警正反馈环消除）与 U2/U3 修复的延迟收益。

---

## 附录 A — 关键日志证据索引（远程 Logs/）

| 证据 | 位置 |
|---|---|
| e75 逐日计数表 | 11-18 ~ 12-04 各 Runner_*.log（08:40/20:40 时刻） |
| closeout 157 行风暴 | Runner_2026-11-17.log 00:58:35-00:59:59 |
| PERF 3752 行 | Runner_2026-11-17.log 00 时段 |
| 周一开盘即熔断 | Runner_2026-11-16.log 07:02 LOSS_CRITICAL -34,960 |
| watchdog MD-DOWN 18 天 | Logs/channel_watchdog.log（silent 1551600s） |
| Strategy 日志 260B/天 | Logs/Strategy/futu_mm_*_live_2026-12-0*.log |
| 12-01 启动崩溃 | Runner_2026-12-01.log 20:40:04 戛然而止 |
| 热参漂移/死键/maxDelta 警告 | Runner_2026-12-04.log 08:40:04 段 |

## 附录 B — 代码证据索引（文件:行号）

| 项 | 位置 |
|---|---|
| checkCloseoutRetry 刷屏 | FutuRiskMonitor.cpp:1056-1059（调用点 CloseoutOrchestrator.cpp:79）|
| recordTickToQuote 无节流 | PerformanceMonitor.cpp:30-34（alert_throttle_ms 未接线: FutuMmConfig::Perf）|
| 日亏锚定 | FutuPortfolio.cpp:114-125, 206-217（resetDailyPnl/setShadowFromEngine）|
| halt×closeout defer | RiskCoordinator.cpp:268-277 + CloseoutOrchestrator.cpp:198-200 |
| trade_log_cnt static | FutuRuntimeOps.cpp:329 |
| cancelOrder O(N) | OrderRouter.cpp:185-199 |
| 恢复路径三份 | RiskCoordinator.cpp:363-393 / FutuRuntimeOps.cpp:350-402, 537-551 |
| TSC non-invariant | TscClock.h:39-52 |
| maxDelta 校验 | UftFutuMmStrategy.cpp:440-447 |
| 命令队列（正面） | UftFutuMmStrategy.cpp:981-1049 |
| per-code map 族 | StrategyCoordinator.cpp:1299-1333, 1417-1433 等 |
| 白名单死键 | UftFutuMmStrategy.cpp:28-80 |
| exitToQuoting 漏镜像 | TradingState.h:139-144（调用点 StrategyCoordinator.cpp:627）|
| 热参裸写共享内存 | FutuHotParamManager.cpp:248/254（读侧 :170）|
| getSummary 大锁内排序 | PerformanceMonitor.cpp:230-319（调用点 StrategyCoordinator.cpp:696）|
| reset 复位不全 | PerformanceMonitor.cpp:321-342 |
| 双边统计日切失真 | BilateralQuoteStats.h:161-178（对照 seedFrom :457-468）|
| sectionIndex 午夜后恒 -1 | SessionPhaseManager.cpp:67-88 |
| Sharpe 年化失真 | PerformanceAnalyzer.cpp:205-209, 316-324 |
| PnL 归因量纲混用 | PerformanceAnalyzer.cpp:243（spreadCaptured 口径 .h:61-70）|
| 审计 32 元素上限 | FutuConfigAudit.cpp:84 |
| 工厂忽略 config | FutuComponentFactory.cpp:143-151 |
| ToxicFlowDetector 跨线程裸读写 | ToxicFlowDetector.cpp:89-93 + RealizedToxicity.cpp:19-24/30-60 |
| pause_quoting 死信号 | SpreadOptimizer.cpp:210-223（消费者缺失，coordinator 只取 4 字段）|
| GLFT 参数零校验/除零 | SpreadOptimizer.cpp:221 + .h:87-115 |
| VPIN 桶余量丢弃 | PredictiveToxicity.cpp:63 注释 vs :90 实现 |
| 推断环容量覆盖 | TickTransactionInferer.cpp:386 + Share/RingBuffer.hpp:81-89 |
| LimitPrice mid=0 误判 + 刷屏 | QuotePolicyChain.h:245-274 |
| MarketMakingEnhancer（复核纠正） | 内部调用链活跃: SpreadArbitrageManager.cpp:360/906 + 观测开关 QuotePolicyChain.h:176-194（`s_observe_enhancer` 默认关）——功能未启用，**保留** |
| SelfTradePrevention 重复转发方法 | SelfTradePrevention.cpp:53-95（生产直用 UnifiedOrderTracker: FutuQuoter.cpp:285 等；配置键消费方 FutuModuleAssembler.cpp:323）|

---

## 八、执行记录（2026-12-06，用户指令"执行该方案的修复和优化"）

### 已完成（代码，本地构建+测试+部署全链验证）

**U2 修复批（全部落地）**:
1. **U2-1** `TradingState::exitToQuoting` 补 `mirrorQPhase(NORMAL)`（TradingState.h）+ 回归测试 `FutuHaltReasons.ExitToQuotingMirrorsQPhase`（3 场景）。
2. **U2-2** RealizedToxicity/ToxicFlowDetector 跨线程收编：双层各加 `RecursiveSpinLock`（锁序门面→realized 单向无环），onCalibration/updateCache/reset 全方法守卫 + 并发冒烟测试 `U2RealizedToxicity.ConcurrentCalibrationAndAnalyze`（2 线程×2 万次）。
3. **U2-3** closeout 重试耗尽 → FAILED_FINAL 一次性升级闩锁（`CloseoutSubInfo::max_retry_reported`）：首次耗尽 ERROR + `broadcastAlert(CLOSEOUT_FAILED_FINAL)` 外送，之后静默；resetCloseout 复位 + 回归测试 `FutuCloseoutState.MaxRetryExhaustionLatchesFailedFinalOnce`。
4. **U2-4** PERF 逐样本告警限频（复用 `_alert_throttle_ms` 窗口）+ `reset()` 复位补全（两个去大锁埋点环 + KPI 留存戳 + 阈值/采样限频戳）。
5. **U2-5** LimitPricePolicy：`mid>0` 守卫（mid=0 不再误判 L3 锁板）+ L2/L3 边沿节流（进入/退出各报一次，对齐 L0 `_touch_active` 模式）+ 测试 `U2LimitPrice`×3。
6. **U2-6** `trade_log_cnt` 函数级 static → 策略成员 `_trade_log_count`（双实例采样口径修复）。
7. **U2-7** 非 invariant TSC 环境停用 TSC 埋点：calibrate() 降级为一次性 warn，recordSignalToOrder/QuoteLockHold/OrderCbWait 全部按 `calibrated()` 门控（6 处调用点）。

**U5 清理/接线（A 类全做 + B 类一项）**: SelfTradePrevention 删 7 个重复转发方法（类保留，clear() 注释明示有意 no-op）；CorrelationStats::last_update / LastTickInfo::total_volume 死字段删除；两处字面 NO-OP 块 + SpreadOptimizer 注释日志块删除；OrderRouter::cancelOrder 改 `_order_source_map` 索引定位；PerformanceAnalyzer::resetDaily 接线 onSessionBegin（Sharpe 年化修复）。

**U3 小型口径修复（无争议 bug）**: BilateralQuoteStats::onSessionStart 补 `_section_start_units/_last_update_units` 复位（每日首段 el/cov 恒 0 修复）；SessionPhaseManager::sectionIndex 跨午夜节回绕（夜盘后半夜 watchdog 判定修复）。

**验证链**: Linux 原生 FS 全新构建（~/build/u2rel）→ TestUnits **243 测试 239 过**（4 失败=既有环境/数据项：test_session 框架语义/test_shm 环境/theta_grid×2 缺数据文件，与本次改动无关，已逐项核实）→ 新增 6 测试全过 → Release .so md5 `75911e89` 双端校验 → 远程备份 `.bak_20261206_u2` + 原子替换 → 重启验证：启动全绿（TSC warn 一次性、validation 通过、审计零异常、唯一 error=旧进程终止）。

### 已完成（远程运维，全部带备份）

- **U1-2** `wt_restart.sh` 登录检测：启动后 12s 判 Login succeed/failed；失败计数（/tmp/wt_restart_login_fail_count），连续 3 窗失败自动注释 crontab 值守行（DISABLED-LOGINFAIL 标记）+ WD-TD-CRON-DISABLED 告警；成功自动清零。备份 `.bak_20261206`。（首版 grep -c 双零 bug 已修复复测）
- **U1-3** `channel_watchdog.sh`：①去重失效根因修复（时间戳提取正则把 `[` 捕获进 `$last` 致 date -d 失败，去重永不生效——17 天 1.2 万条告警的机理）；②重复间隔 600→1800s；③新增 **TD-DEAD 探针**（最近 Login failed 晚于最近 Login succeed，跨今日/昨日日志防午夜误报）。备份 `.bak_20261206`，周日干跑 rc=0。
- **U1-5** ec maxDelta 对齐：hotparams_ec.yaml 30→24（HOTPARAM-CHECK 警告消除）+ config.yaml ec 合约级 30→24（**validation 警告 2→0 实证**）。备份 `.bak_20261206*`。
- **报告修正**: §1.2"无外送出口"不准确——watchdog 有 MonSvr 面板推送桥（127.0.0.1:8080/wd/alert），缺的是**主动通知通道**（邮件/webhook），面板无人盯。

### 已完成（第二轮，2026-12-06 续：U3.5 保护失效修复 + U5-B 接线 + U3 设计稿）

**U3.5 "保护失效"四修复（全部落地+测试）**:
1. **SpreadOptimizer 除零**: `computeOptimalQuote` spread_mult 加 `base_spread>0` 守卫（原 0/0=NaN → runaway 熔断比较恒 false 静默旁路）+ `GLFTParams::fromVariant` 补边界校验（base_spread/tick_size/depth_normalization/vol_percentile_scale/min/max_spread_mult，对齐 ToxicityParams 模式）。测试 `U3SpreadOptimizer`×2。
2. **VPIN 桶余量结转**: 溢单在桶边界按比例拆分——闭桶恰好 bucket_size，余量按买卖方向结转新桶（原整体重置丢弃余量，与自身注释矛盾，偏离经典 VPIN）。测试 `U3Vpin.BucketRemainderCarriedToNextBucket`（vpin 0.8667 vs 修复前 1.0 可区分）。
3. **TickTransactionInferer 容量路径**: 提取 `deductRecord` 辅助（pruneHistory 时间路径与容量覆盖路径共用），RingBuffer 满时先对称扣减再覆盖（原绕过扣减 → 突发行情 imbalance/large_trade_ratio 单调漂移喂毒性通道）。测试 `U3Inferer.CapacityOverwriteDeductsSymmetrically`（256 容量环灌 300 条稳态不变式）。
4. **SelfTradeCalibrator 下溢守卫**: `fill_time > current_time` 跳过（Td/Md 事件次序交错时无符号下溢 → 未成熟 fill 立即入分析）。

**U5-B 接线（两项落地）**:
5. **ORDER_TO_ACK / CANCEL_TO_ACK 喂入**: onEntrust(bSuccess) 经 tracker place_time 记录报单→确认延迟；onOrderEvent(isCanceled) 经 tracker cancel_time（B+ 起 setPendingCancel 写入，字段已存在）记录撤单→终态延迟；均在 quoter 路由/移除前读取，replay ms 同域。MM 单覆盖（router 单不在 MM tracker，注释明示）。原两通道零喂入（ScopedTimer/PERF_TIMER 全仓无使用）。
6. **ComponentFactory config 接线**: `createPerformanceAnalyzer` 消费 `CoordinatorConfig::analyzer_strong_alpha_threshold`（新键 `analyzerStrongAlphaThreshold` 入 coordinator.yaml 仓库+远程，审计 present=114/read=86 平衡实证）；`createAsyncArbitrageExecutor` enabled 接线 `use_spread_arbitrage`（消除第三处开关源）。

**验证链（第二轮）**: 重建 → TestUnits **247 测 243 过**（+4 新测试全过，失败仍为同 4 个既有环境/数据项）→ Release .so md5 `cc479b43` 双端校验 → 备份 `.bak_20261206_u3` + 原子替换 → 重启全绿（双策略 validation 0/0、审计四源零异常、无新错误）。

**U3.1-3.3 设计稿**: `docs/design/U3_DESIGN_2026-12-06.md` 成文——日亏锚定持久化方案（day_anchor 状态文件+口径重定义+回归判据）、halt×closeout 单一平仓执行者裁定（3 处改动+语义论证）、恢复路径统一入口（ResumeTrigger 枚举+行为矩阵测试先行）。**待用户确认后实施**。

### 已完成（第三轮，2026-12-06 续：U3.6 补测 + U3.7-L2 + U1-6 + 热参原子性方案）

**U3.6 零测试模块补测（6 个新测试全过）**:
- `U3SessionPhase.SectionIndexOvernightWrap`：跨午夜节 21:00→02:30 午夜后归属（U3-4 修复回归，修复前恒 -1）；
- `U3BilateralStats.SessionStartResetsSectionAnchor`：日切后首段 el=90s/cov>0（U3-4 修复回归；测试设计中发现 >120s 间隙钳制为正确休市语义，用例按 60s 间隔设计）；
- `U3QuotePolicy`×3：RiskWiden 软/硬/复位语义表驱动、ColdStart 保守重算、FillRetreat 守卫+钳制——**其中 FillRetreat tick_size=0 用例当场捕获审计 9.6 真实 bug（六策略唯一无守卫除法），已修**（QuotePolicyChain.h 补 `tick_size>0` 守卫）；
- `U3PerfOnlineQuantiles`：P² 精度（均匀分布 p50/p99 误差 <5%）+ getSummary 冒烟。

**U3.7-L2 P² 在线分位数（落地）**: `P2Quantile`（Jain-Chlamtac 5 标记）+ `OnlineQuantiles`（4 分位+count/mean/min/max，O(1)/样本）入 PerformanceMonitor；7 通道 record* 全接线；**getSummary 弃用 7×16K 环拷贝+排序**（_cb_mtx 内毫秒尖峰+测量者效应消除），口径改"自 reset() 起当日累计"；环保留供调试/getLatencyStats；reset() 日切清零。§7.5 延迟预算表基线已建立（含 ORDER_TO_ACK/CANCEL_TO_ACK 解封后复测触发点）。

**U1-6 环境项（部分落地+部分有据跳过）**:
- **CTP flow→tmpfs 已落地**: tdtraders.yaml `flowdir: /dev/shm/ctp_flow`（备份 `.bak_20261206`，含回退说明注释）+ wt_restart.sh 启动前 `mkdir -p`（tmpfs 重启即空）——重启验证 `/dev/shm/ctp_flow/flows` 已由 CTP SDK 创建，报单路径同步写盘转入内存文件系统；
- **taskset 绑核跳过（有据）**: 远程仅 **2 vCPU**，双核绑核无隔离价值（迁移空间本就受限），记录为"升配 ≥4 核后再做"；
- **jemalloc 跳过（有据）**: 远程未安装（ldconfig 0 命中），装包属更大变更，列为可选。

**热参原子性最小方案（入设计稿）**: `docs/design/U3_DESIGN_2026-12-06.md` 追加 U3.4——GCC `__atomic` 内建 8B release/acquire 交换协议（C++17 兼容、零指令开销、不动框架 ShareManager），参数组撕裂接受现状+可选 seqlock 代际增强，与 U3.1-3.3 同批待确认。

**验证链（第三轮）**: 重建（新测试文件需重新 cmake configure 收编 GLOB）→ TestUnits **253 测 249 过**（+6 全过，4 失败仍为既有环境/数据项）→ Release .so md5 `ce31dada` 双端校验 → 备份 `.bak_20261206_u4` + 原子替换 → 重启全绿（validation 0/0、无新错误、flow 目录 tmpfs 实证）。

### 已完成（第四轮，2026-12-06：U3 设计实施批——用户确认"按照建议实施"）

按设计稿顺序 U3.2→U3.1→U3.3→U3.4→U3.5→U3.6 全部落地：

1. **U3.2 halt×closeout 单一平仓执行者裁定**: RiskCoordinator 两处 HALT 路径（正常+
   halt 期升级）closeout 活跃时保留 `Source::CLOSEOUT` 在途单（其余源照撤）；
   CloseoutOrchestrator 删除 IRREVERSIBLE 中止分支（executor 继续执行，发单仍过
   preCheck）——defer×阻断死锁与 T2 撤单重发互斥链一并消除。
2. **U3.1 昨收盘价基准恒等式法（用户裁定口径）**: FutuPortfolio 新增 preclose
   （tick 首有效价缓存，PreClosePrice 全交易日不变→重启安全无持久化锚）/
   pos_bod（resetDailyPnl BOD 快照）/ day_cashflow（onTradeFill 累计，方向归一化
   与 processTradeFill 同口径）; `updateDailyPnL` 切恒等式
   `(pos×mark − pos_bod×preclose)×mult + cashflow`，anchor 缺失退化镜像口径+一次性
   warn; `seedDayAnchor` 公开播种入口。三场景+退化测试锁定（隔夜跳空 200/开平 50/
   混合 140/退化镜像）。
3. **U3.3 恢复公共核**: 新 `RiskResumeHelper.h`（`RiskResume::apply`——TS 复位+
   RM 四件套+riskWiden 归一+arb 复活，全幂等），三调用点（tick/trade/channel-ready）
   收敛，守卫保留原位；`StrategyCoordinator::riskWiden()` 访问器。测试锁定全清+幂等。
4. **U3.4 热参 8B 原子协议**: `hotparam_load/store`（__atomic acquire/release，
   非 GCC volatile 兜底），hotValRaw 读 + syncFromFile 写全切换——watcher×tick
   plain double UB 消除。
5. **U3.5 积压降级梯子**: `BacklogLadder`（500/2000ms 进入、250/1000ms 滞回退出，
   迁移日志）；offset 最小滤波测量（墙钟−replay 伪纪元，session begin 重置基准）；
   L1 跳相关性/校准器/统计行/毒性 debug，L2 再跳绩效追踪；报价/硬风控/closeout/
   auto-cancel 永不降级。滞回测试锁定。
6. **U3.6 adverse 评估窗 [win/2, win]**: analyzeFills 出窗剔除 + 保留期 10×→2×。
   测试发现既有缓存门控语义（无新 fill 不重析），用例按置脏路径设计。

**验证链（第四轮）**: 构建（case 作用域编译错一处即修）→ TestUnits **257 测 253 过**
（+4 全过，失败仍为既有 4 环境项）→ Release .so md5 `ba3e3467` 双端校验 → 备份
`.bak_20261206_u3impl` + 原子替换 → 重启全绿（双策略 validation 0/0、四源审计
114/86 平衡、零非预期错误）。

**U3 批行为变更汇总（解封后首日观察清单）**: ①日亏口径切换昨收基准（隔夜跳空
计入当日、日内重启不清零——LOSS_CRITICAL 数值与历史不可直接对比）; ②VPIN 桶
结转（毒性读数变化）; ③closeout 在 IRREVERSIBLE halt 期继续执行（首个 closeout
日重点观察）; ④恢复路径 RM 四件套同步化（恢复日志统一为 [RISK-RESUME]）;
⑤积压期非必要 stage 跳过（洪峰时段可见 [BACKLOG] 迁移日志）。

### 执行复核（12-06，用户指令）

**对照矩阵结论**：U1-2/3/5/6、U2 全部、U3 小型/U3.5/U3.6/U3.7-L2、U5-A/B 主项全部落地且与方案一致；**框架文件边界零越界**（git diff 非 WtFutuCore/TestUnits 已修改文件数 = 0；untracked 的 ParserEsunny/TraderEsunny 为历史遗留目录，提交时须排除）。部署纪律 4 次全合规（原生 FS/md5/备份/原子替换/重启验证，均在停摆期）。

**复核发现的三个执行缺口（已处置）**：
1. U3.7-L3 积压降级梯子：未实施且原设计稿遗漏 → **已补录设计稿 U3.5**（L0/L1 梯子+永不降级清单+滞回恢复）；
2. SelfTradeCalibrator adverse 评估窗口上限：U3-5 原文含此项但未实施、§八 记录遗漏 → **已补录设计稿 U3.6**（评估窗 [win/2, win] + 保留期 10×→2×）；
3. **VPIN 桶余量结转为唯一数值行为变更**（恢复代码注释意图+经典 VPIN 口径，测试锁定）——需明示：**解封后首个交易日的 VPIN/毒性读数与历史不可直接对比**。

**U3.1 设计修订（两轮，用户裁定）**：初稿"进程首次镜像锚+持久化"存在**日界漏损**根本缺陷（隔夜跳空亏损不进任何一天的日亏预算）——已改写为**昨收盘价基准恒等式法**（`day_pnl = pos_now×mark + Σ今日卖−Σ今日买 − pos_bod×昨收`，三场景验算精确，无需昨/今仓拆分；昨收来自 tick 自带 PreClosePrice——WTSDataDef.hpp:923/ParserCTP.cpp:335 实证，天然重启安全、无需持久化锚；**基准选择经用户裁定采用昨收盘价而非昨结算价**：收盘价=昨日实际可离场位、与策略盯市链（成交价口径）同质，取舍已记录在案；初稿方案降级为 preclose 缺失时的退化路径）。设计稿 U3.1 已全文修订。

### 待用户裁决/阻塞（最终清单）

- **U1-1 SimNow 账户分用**：唯一根治项，需用户注册第二账户或停用 cta_turtle 交易通道。**注意：新 wt_restart.sh 会在连续 3 窗登录失败后自动停值守**——若周一 08:40/20:40 仍封禁，周一 20:40 后 cron 自动注释（设计意图：停止给封禁续期），解封后需人工恢复 crontab。
- **U1-4 每日状态推送**：需用户选定通道（企业微信 webhook/钉钉/邮件）。
- **U3 设计稿确认**：`docs/design/U3_DESIGN_2026-12-06.md`（**U3.1 日亏锚定已按用户
  裁定修订为昨收盘价基准恒等式法**——初稿进程锚存在日界漏损缺陷；昨收（PreClosePrice，
  tick 自带、WTSDataDef.hpp:923/ParserCTP.cpp:335 实证）天然重启安全；**用户裁定采用
  昨收盘价而非昨结算价**，取舍记录在案；U3.2 halt×closeout/
  U3.3 恢复合一/U3.4 热参原子性/U3.5 积压降级梯子/U3.6 adverse 评估窗口），
  确认后按 U3.2→U3.1→U3.3→U3.4→U3.5→U3.6 顺序实施。
- **U4 结构重构**（ContractRuntime/StrategyContext）：方案定为"扩品种前必须"，未动。
- **U5-B 余项**（pause_quoting 消费者裁决/last_vol 参数/ToxicityMetrics 字段/avg_cost）：待裁决，未动。
- **回测 A/B 与延迟复测**：`_ec_5d` 统计带 + §7.5 基线复测，解封后首个正常夜盘执行。
- **git 提交**：本地全部改动（代码+测试+报告+设计稿+AGENTS.md，40+ 文件）待用户指示。

