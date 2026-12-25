# 五维审计报告整改落地二次独立复核报告（2026-12-24）

> **📌 后续落地索引（2026-12-24 下午）**：本报告所列问题中，用户批准的 P0 批次与看门狗批次已于同日修复并终验（线上仅看门狗单文件上线，策略 `.so` 未部署）。**本报告下文保留复核当时（修复前）的现场证据原文不改**，哪些已闭环、哪些仍未做请以 `AUDIT_REMEDIATION_LEDGER_2026-12-23.md` 顶部回填块与 `src/WtFutuCore/AGENTS.md` 文末《已完成记录（2026-12-24 二次复核后…）》为准。

> **复核对象**：原审计报告 `WT_FUTUCORE_FIVE_DIM_AUDIT_2026-12-23.md`（1,390 行）列出的全部问题，以及本轮整改声称已修的内容（含 `AUDIT_REMEDIATION_LEDGER_2026-12-23.md` 的 `FIXED` 标签）。
> **用户三问**：① 声称已修复的是否真的已落地？② 落地实现是否正确？③ 原报告中还有哪些问题没有落地？
> **复核方法**：
> 1. 4 个独立只读复核组分别对照**原报告原文行号区间**（维度一/二、维度三/四、性能+§9+§11、测试真实性）逐条读当前生产函数并实跑测试，不采信台账或注释；
> 2. 主会话独立逐行核查 `CORE-01`~`CORE-14` 生产实现与附录 B「不要误改清单」；
> 3. **交叉去伪**：凡各组之间、或子代理报告与主会话观察相互矛盾的点，以及所有高危指控，主会话均回到 C++ 源码行号二次验证。剔除了 **3 条子代理误报**（见 §0.3），确认其余交叉验证项属实；
> 4. 测试二进制基线核验：`/root/audit_rel_final3` 的 C++ 源码与当前工作树全部代码文件字节一致（仅 `AGENTS.md` 与本类 md 台账后续有文档编辑），并由 4 组独立重跑复核；
> 5. 线上只读取证（`2026-12-24 11:41` 盘中）：只跑 `ps`/`md5sum`/`grep`/`tail`/`crontab -l` 读日志与配置，**未执行 `esunny_cleanup`、未碰任何进程/crontab、未改任何线上文件**。
>
> **本轮动作边界**：只新增本复核文档、对原台账/`AGENTS.md` 加勘误指引，并脱敏整改时误写进我们自己文档的明文 SSH 密码。**未改任何生产 C++/脚本逻辑，未 commit/push，未动 git index，未部署线上。**

---

## 0. 一页结论

### 0.1 总体判断

整改**不是「都没做」**——主干大部分工作真实落地，而且有一批核心问题在代码里确实修对了（`CORE-05` O(t²) 根除、`CORE-13` 热参安全门、逐合约纯平仓 `WOT_CLOSE` 接口链、`CORE-01` 休市硬门主体、`preclose=0` 镜像不数值熔断裁定、`ArbBridge` 去 `undone` 污染、`D1-08` arb 单不被 MM 抢撤、`D1-09` Channel 命令 timer drain、策略析构顺序与 `_shutting_down` 门、网关 `SetRunMode`/`SetCpuId` 默认安全与首轮资金不节流/快照生命周期/`MatchId==0`、§6.5 Closeout 多项残余、测试 ODR 拆分等，均有行号与测试实证）。

**但也不能按台账原口径宣称「14 个 CORE 与百余子项已修复落地完成」**。经独立逐行核代码，发现三类实打实的问题：

1. **一批「函数写了/改了，但生产调用链没接上」的假修复或半拉子修复（最危险，因为测试全绿）**：
   - `PENDING_CANCEL_GRACE` 宽限期比较逻辑改了，但唯一生产调用方 `CloseoutExecutor` 三处全传 `0` 关闭它，**生产宽限期至今 100% 未生效**；
   - `StrategyCoordinator::onCloseoutTimer` 写了断供撤单维护，但生产 timer 实际走 `FutuRuntimeOps::onCloseoutTimer` 绕过它，**行情静默 >1s 时撤单重发/zombie 释放与 30s 重探全停**；
   - `halt_shadow` 采样移到了早退前，但仍包在 `if (perf_on)` 里，而生产 `coordinator.yaml` `usePerformanceMonitor: false` → **影子对账完全不运行**；
   - `ToxicFlowDetector` 台账写「锁保护 `_cache_dirty` 与快照拷贝 FIXED」，实际 **`updateMarketAlpha` 无锁写、读侧锁外拷 `_cached_metrics` 原样未动**；
   - `LockFreeQueue.hpp`（本模块允许改的目录内）`git diff` 为空，**连计划写的注释调整都没做**。
2. **一批「只改了一半或跨组接线互相踩」的逻辑缺陷**，其中若干项若原样部署到线上会立即造成比旧版更差的行为（详见 §0.2 上线阻断级警示与 §2/§3）。
3. **一批原报告明确要求的脚本/文档/运维小防线根本没做**（如脚本策略 `id` 唯一预检、membin 80% 容量巡检、`MD-DOWN` 逐合约/桥 `md_age_ms` 检查、`start_ui.sh` 端口反查 PID 防假成功、`build_futu_release.sh` 的真实 vtable/`sizeof`/maps 校验等），以及**报告点名的架构重构项全部未推进**（friend、巨石函数含 `checkRisk`、七套状态合一等）。

### 0.2 若现在直接部署到线上，最需警惕的 10 个「上线阻断/高危」问题

> 当前线上仍跑旧 `.so` 和旧脚本（未部署新代码），所以下列问题**尚未在线上新版生效**，但任何准备部署的行为都必须先处理：

| # | 风险点 | 当前代码证据 | 上线后果 |
|---|---|---|---|
| 1 | **`SideFillBreaker` 改成手数但阈值未重标定且 `0` 非禁用** | `SideFillBreaker.h:111-118` 按手数 `count += qty` 后 `if (count >= limit)` 无 `limit<=0` 早退；`max_window_qty` 无 loader 入口恒 0（`FutuRiskMonitor.h:228-233`）；线上 MA/EC/AO `maxConsecutiveSameSide` 实配全为 **`5`**，`sameSideWindowMs=3000`、`sameSidePauseMs=5000` | 上线即变成「3s 内同向加仓满 **5 手**即停报 **5 秒**」；EC `baseQty=10` 正常一笔成交部分成交 ≥5 手就熔断 5s！若谁按旧注释设 `0`「禁用」，反而**每笔成交都停**。配套 `requoteAfterFill` 暂停 WARN 无节流（`StrategyCoordinator.cpp:2077`）会刷屏。 |
| 2 | **`pause_quoting` 撤单会被 `requoteAfterFill` 补挂回；非 MM 撤单也触发 MM 补挂** | `StrategyCoordinator.cpp:1594-1602` `pause_quoting` 只 `cancelAll`+`return false` 不设持久状态；`FutuRuntimeOps.cpp:1140-1143` 补挂条件不查 `:1063` 已算出的 `is_tracked_mm`、不区分策略主动撤；`requoteAfterFill`（`:2030,2050-2066,2153`）不重算 `SpreadOptimizer`、用缓存 `q.allow_bid/ask` 调 `refreshQuotes` | 交叉/风控保护触发 `pause_quoting` 撤掉 MM 单后，撤成回报在 500ms 节流外又把报价挂回去，下拍 tick 再撤，形成撤挂振荡、绕过自成交/价格保护；arb/router/减仓撤成回调也会白跑重算或触发 MM 重挂（违反原报告 1A② 明文要求）。 |
| 3 | **zombie 停报闩锁在通道重连后被错误永久解除** | `FutuRuntimeOps.cpp:524-525` `onChannelReady` 对 zombie 逐笔 `stra_cancel` 后**无条件 `_risk_monitor->clearZombieHalts()`**；`UnifiedOrderTracker.cpp:448` `_zombie_escalated` 去重使存活 zombie 不会再次 push `_zombie_codes_buf` 触发 `setZombieHalt`；`retainZombieHalts` 只删不增 | 重连时撤不掉的 zombie 活单仍在场内，策略却解除 zombie 停报并恢复 MM 报价 → 新旧挂单叠加超敞口/自成交。 |
| 4 | **撤单宽限期与断供撤单维护双断链** | ① `OrderRouter.cpp:348,361` 要求 `now_ms != 0` 才用宽限，而全生产唯一调用 `CloseoutExecutor.cpp:193-195` 全传 `0`；② timer 调 `FutuRuntimeOps::onCloseoutTimer`（`FutuRuntimeOps.cpp:460`）直调 `_closeout_orch.onTimer`，绕过 `_coordinator->processCancelMaintenance`（写了 `processCancelMaintenance` 的 `StrategyCoordinator::onCloseoutTimer` `:951-975` 生产零调用） | ① 原报告 `CORE-11c` 的 `PENDING_CANCEL_GRACE` **仍从未生效**，DRAIN 一撤即从活跃计数剔除，可造成代际重叠过冲；② 行情断供 >1s（Esunny 历史常见）时 MM 超时重撤、Router 守护撤、zombie 释放/30s 重探**全停**。 |
| 5 | **Closeout `COMPLETED`/`FAILED` 跨节锁死与风控停摆** | ① `handleCompletedState` 要求 `21:00–21:14`/`09:00–09:14` 窄窗口（`SessionPhaseManager.h:115,124`）与 `!isTradingHalted()` **同拍**满足（`CloseoutOrchestrator.cpp:145-146,180-184`）；② `FAILED` 分支无跨 section `resetCloseout`，且 `case FAILED` 恒 `return true`（`:99-117`）→ `processTick` Stage 0 早退（`StrategyCoordinator.cpp:780-791` 不含 `FAILED`/`TRIGGERED`/`COMPLETED` 的 `checkRisk`）；③ `preCheck` false 也早退不调 `checkRisk`（`:808`） | 窗口 15 分钟内若有 halt，恢复后白盘 COMPLETED 锁整夜、夜盘 COMPLETED 锁到进程重启；一旦 closeout `FAILED`（含预算耗尽前窗口），进程内 `checkRisk` 硬闸监控持续停摆且无跨节解锁；`preCheck` 失败时段同理。 |
| 6 | **`ORDER_RATE` 的 R8-a `ERROR` 与拒单退避 `ERROR` 互相踩** | `RiskCoordinator.cpp:329-340` 进 `ERROR` 只写 `paused_since`+`count+1` 不加 `_error_pause_streak`；`handleQuotingAutoResume`（`UftFutuMmStrategy.cpp:1044-1057`）对所有 `ERROR` 按 `streak`（此处 0 → 固定 10s）退避，恢复时 `_order_error_count = threshold-1`；`TradingState.h:158-162` 只保护 `RISK_HALTED`，`TOXICITY/MARKET` 可覆盖 `ERROR` | 频控暂停恢复后线上错误计数被写成 `999`（阈值 1000），下一笔任意拒单立刻再触发拒单 ERROR；`MARKET`/`TOXICITY` 可提前抹掉 `ERROR` 状态造成相位抖动。 |
| 7 | **`coordBool` 与私有 `readDouble` 未统一加固版读取** | `FutuModuleAssembler.cpp:183` `coordBool` 仍 `node->asBoolean()` 覆盖 `_config.modules.use_market_making` 等 5 开关；`StrategyCoordinator.cpp:253-271` 私有 `readDouble` 对 `VT_Null` 返回 `0.0` 而非默认值 | `coordinator.yaml` 写 `useMarketMaking: 1` 时 coordinator 判 true、assembler 不建 quoter，进程报初始化成功却**静默不做市**；`takerReduceThreshold:` 留空被读成 `0` 把 taker 减仓静默关掉。 |
| 8 | **看门狗 `MD-DOWN` 在 `logcfg=info` 下持续误报，跨策略告警去重互吞** | 仓内外 `channel_watchdog.sh` C3（`:202-213`）仍 grep 昨天+今天日志的最后 `[QUOTE]`（`SpreadOptimizer.cpp:263` 是 `LL_DEBUG`）判 `>420s`，`$BILAT` 只看文件存在不看 mtime；`alert()` 按 `kind` 去重不看 sid（`:78-90`） | **线上今天已实际误报 5 次** `WD-MD-DOWN ... all contracts silent`（09:12 起每 30min），下午 13:30 还会再报！即便部署仓内新脚本，C3 误报照旧；且单合约行情断供仍未监控，MA/EC 同时 `ERROR-PAUSED` 时第二个策略 30min 内被去重吞掉（连本地日志都不写）。 |
| 9 | **对账与 `info` 日志互相抵消 + crontab 双写不会被脚本更新消除** | ① `reconcile_journals.py` 只认 `LL_DEBUG` 的 `Trade notified`，非 debug 走 `INFO_DEBUG_TRADE_LOG_DISABLED` `return 0`（`:674-678`），rc=1 路径不 POST 告警；② `convert_trades.py:267-268` 对 `len(args.paths)==2` 直接用 `args.paths[1]` 作输出，而线上 crontab 两条任务显式传了第二参数 `.../trades.csv` | 新对账上线后**每天静默 rc=0 但不对任何一笔账**（从「天天误报」变成「天天假正常豁免」）；只要不改线上 crontab 的第 2 个位置参数，即使换了新 `convert_trades.py` **仍每分钟覆盖 `trades.csv` 双写互抹**。 |
| 10 | **热参/回测与套利配置副作用** | ① 回测三段 `raw_code` 恢复（`UftFutuMmStrategy.cpp:615`）晚于 `init()` 建 `_per_contract_quotes`（`:286` 两段键），`static_ov.find` 失配；② arb 三段 leg 用 `removeSpreadPair`+手工 `SpreadPairConfig` 重建（`FutuModuleAssembler.cpp:800-847`），`maxPosition` 用结构体默认 20 而非 loader 默认 10，`stopLossZ` 丢 `statistical` 默认 3.0 变 4.0 | ① 回测配了 per-合约 `baseSpread/baseQty` 且 yaml 写三段时，初始冲刷把单合约专属覆盖静默抹成全局默认（回测口径失真）；② 用三段腿码 yaml 且未显式写 `maxPosition`/`stopLossZ` 时，仅格式归一就把仓位硬顶翻倍（10→20）、止损阈值改变（3→4）。 |

### 0.3 交叉复核剔除的 3 条子代理误报（不列入问题清单）

为保证结论去伪存真，以下 3 条复核组上报的指控经主会话回源码/线上核查**不成立或对本生产配置不适用**：

1. **误报「closeout 发单仍不计 `RM` 下单速率」**：上报方 grep `recordOrder` 未匹配到 `recordCloseoutOrder`。实测 `FutuRiskMonitor.h:318` 定义 `void recordCloseoutOrder() { recordOrder(); }`，`CloseoutExecutor.cpp:945` 与 `:1114` 有效发单后均调用 `_risk_monitor->recordCloseoutOrder()` → **closeout 有效发单已计入 RM `_order_times`**（注：`RiskLiquidator` 强平/自动减仓漏记问题单独成立，见 §3）。
2. **误报「实盘成功 `on_entrust` 会立即秒解 R8-a 的 `ERROR`」**：该 `tryResumeFrom(ERROR)` 在 `FutuRuntimeOps.cpp:986`，位于 `onEntrust` 的 `if (bSuccess)` 分支内（`:990` 即 `return`），实盘框架 `TraderAdapter` 只调 `on_entrust(false)`，此分支实盘不执行（仅回测 mocker 发 `true` 时会走）。因此实盘下的 R8-a 问题只有上述 `handleQuotingAutoResume` 串用退避和 `MARKET/TOXICITY` 覆盖两条，无 `bSuccess` 秒解。
3. **误判「即便线上旧 crontab 带显式 membin 路径调 `convert_trades.py` 也不会覆盖 `trades.csv`」**：上报方只考虑了线上 crontab「无参」与「仅传 membin 单参数」的情形，漏看了线上 crontab 实际两条显式命令为 **`convert_trades.py <membin路径> <trades.csv路径>`（两个位置参数）**。`convert_trades.py:267-268` 对 `len(args.paths)==2` 优先取 `args.paths[1]`（即 `trades.csv`），所以线上 crontab 不改，双写覆盖问题就不会因脚本更新而消除（我们 §0.2-9 的原始判断成立）。

---

## 1. `CORE-01` ~ `CORE-14` 逐条复核结论表（主会话逐行亲核 + 交叉验证）

> 标签：`正确落地` = 逻辑与接线均核实正确；`部分/有误` = 主体做了但留具体缺陷或半截；`未落地(策略可做)` = 允许范围内本可做没做；`未落地(边界/外部)` = 禁改框架、持仓匹配裁定或外部供应商/硬件原因。

| 编号 | 终判结论 | 已落地且正确的部分（代码证据） | 未落地/落地有误/残余缺陷部分（代码证据与后果） |
|---|---|---|---|
| **CORE-01** | **正确落地（休市自产补挂主链已根治）**；附非 MM/主动撤补挂过滤瑕疵（见 CORE-07/12 关联） | `requoteAfterFill` 入口双门 `_section_break_active` + 实时 `isInSectionBreakNow`（`StrategyCoordinator.cpp:1982-1985`）；实盘 `currentSessionTime` 用 `wallHhmmSecNow`（`localtime_r`，`:574-581`）断供不穿透；`processSectionBreak` 活跃期 500ms 幂等补撤（`:1029-1051`）；删 `preCheck` 滞后 `tc.time_hms` 非严格覆盖；`preCheck` 时段判走 `isHhmmOrderable`（`bStrict`）。 | ① 11:29:51 休市穿透自产 MM 补挂在策略代码层已封死；② 但 break 内撤单托管 timer 断供断线（见 CORE-07）在完全无 tick 时不跑。线上旧 `.so` 未部署此修复。 |
| **CORE-02** | **部分/有误**（逐合约真平与强平让位已修好；跨节复位有同拍锁死洞，closeout 早退风控盲区未修） | 默认 `hedge_delta_only=false`（`CloseoutExecutor.h:88`、`FutuConfigLoader.cpp:398`）；逐合约按实时 `position-target` 发 `submitExitLong/Short`（`CloseoutExecutor.cpp:840,875,904-905`），`batch` 按 `need_lots - same_dir_inflight` 不超额；框架链 `stra_exit_*`→`closeLong/closeShort`→`WOT_CLOSE/WOT_CLOSETODAY` 已核实不走 `AT_Open`；无效 localid 不置 inflight 且有 5s steady 超时释放；`forceFlat` defer 用 `isCloseoutActivelyFlattening()` 不含 `COMPLETED/FAILED`（`FutuRiskMonitor.h:515-523`）；无 halt 的正常路径 21:00/次日 09:00 恢复已有测试覆盖。 | ① **同拍窄窗口锁死**（§0.2-5）：halt 覆盖 21:00–21:14（或 09:00–09:14）则窗口外恢复也不复位；未按报告「是否处于有效交易 section」判；② `processTriggerImpl` 的 `FAILED` 永不跨节复位且早退跳过 `checkRisk`；③ Stage 0 closeout `TRIGGERED`/`FAILED`/`COMPLETED` 与 `preCheck` false 早退不调 `checkRisk`（风控盲区）。 |
| **CORE-03** | **策略侧主体正确落地**；有 3 个小边界残留 + 参数/回测未落地项 | 死单清理前移到 `RISK_HALTED` 早退前（`FutuRuntimeOps.cpp:886-937`）；4096 FIFO 拒伴生识别跳过撤计数（撤计数已全局从 ack 删除）/`CANCEL_TO_ACK`/补挂/arb `onLegCancelled`（`:1075,1082,1140,1158-1165`）；ERROR 闩锁 `qphase != ERROR` 不重刷 `paused_since`（`:1006-1009`）；`_error_pause_streak` 退避 10/20/40/60s 封顶与恢复置 `threshold-1` 再拒 1 笔即重进、30s 无错衰减（`UftFutuMmStrategy.cpp:1044-1088`）；首 MM `on_order` 喂 `ORDER_TO_ACK` 并清错误计数（`FutuRuntimeOps.cpp:1091-1107`）。 | ① `consumeRejectLocalId` **一次性消费**：若同一拒单来第 2 条伪撤 `isCanceled` 回调，第二次不命中 FIFO 会按普通撤成触发一次 `requoteAfterFill`（受节流与深度门约束，非风暴但非严格幂等）；② 退避读 `_exchange_time_ms`，行情完全无 tick 时退避计时暂停（需新 tick 才推进恢复判定）；③ **EC `base_qty` 仍 10**（用户未批热调参数，线上今天旧库已发生 **148 次 `ERROR-PAUSED`**）；④ 框架 `on_entrust` 恒 false/伪撤/`dupNotify`/`undone` 未改（禁改 `WtUftCore`，C2），**且 mocker 回测不发 `on_entrust(false)` 使拒单熔断阈值在回测仍测不出**（C2 框架 + 策略侧未在回测模拟拒单错误计数路径）。 |
| **CORE-04** | **部分落地**（脚本安全与预检方向修好；框架 vtable 槽序未移 C2；若干打包/本地脚本项未做） | `esunny_cleanup/build.sh` 删错误 `nm -D quoteInsertRfq`，改 SPI 头 `onRtnRfq` 与插件 `OnRtnEnquiry` 特征对齐检查；`deploy-futu.sh`/`manage_linux.sh` 默认硬阻断；`build_futu_release.sh` 建 5 件套目录、sha256/git commit manifest 与停机原子 mv；`wt_runner_start.sh` 根目录 `LD_LIBRARY_PATH` 优先于 `uft/`；`TraderEsunny` 网关虚表验证与基线一致（840B、槽序列 0 diff，`ITraderApi` 外分配释放）。 | ① 框架 `UftStrategyDefs.h` `on_cancel_reject` 移到末尾未做（禁改框架 C2）；② **`build_futu_release.sh` 路线图门禁多项未做**：无 `FUTU_FRAMEWORK_REF` 钉框架 ref 校验，manifest 只有 `abi_vtable_notes` 文字备注无真实 `sizeof`/vtable 数值或导出符号校验，无 `build_manifest` 与 `/proc/<pid>/maps` 核对，`patchelf` 列表**漏了 `WtUftRunner`** 且缺 `patchelf` 仅 WARN 放行（`:169-175`）；③ 直接 cmake 出的 `libWtFutuCore.so` RUNPATH 仍含构建绝对路径（实测 `/root/audit_rel_final3/...`）；④ **本地未跟踪危险脚本 `dist/WtRunnerFutu/rebuild_release.sh` 原样保留**未禁用/未归档（报告 235 行点名）。 |
| **CORE-05** | **正确落地** | `_active_indices_buf` 成员物理删除（全代码 0 引用），`checkAutoCancel` 直遍历 `_active_by_code[code]` 并校验 `order.code == code` 与 `isMMOrder()`（`UnifiedOrderTracker.cpp:482-531`）；`clear()` 清理复用缓冲；10 万次交替测试通过。 | 测试层面仅加了宽松 `<20s` 墙钟上限（正常毫秒级），未做确定性「单次扫描槽位数==活跃数」断言（小项 C1）。 |
| **CORE-06** | **策略侧正确落地（按 shadow 裁定）**；有开关语义小注意点；行情网关未改（C2） | `PredictiveToxicity` `totalvolume` 按合约差分、`actiondate` 变化/回落防下溢（`PredictiveToxicity.cpp:137-177`）；`!vpin_ready` 不再按 0 稀释 alpha 权重（`:265-275`）；`vpin_shadow_only` 默认 true 观测不硬停并留观测计数/getter；LeadLag 去 `volume()>0` 门、走 `updateLeadContractActionTime` 转 `linearMsOfDay`（`UftFutuMmStrategy.cpp:1141-1149`、`SignalAggregator.h:314`），`maxAgeMs` 默认/0→3000ms 且 gap 清 `valid`（`LeadLagSignalSource.h:91-97,240`）。 | ① `ParserEsunny` 不填 `quote.volume` 属行情网关禁改未动（C2）；② `vpin_shadow_only` 实际把 `ToxicFlowDetector::is_toxic` **整体**置 false（`ToxicFlowDetector.cpp:169`），即连非 VPIN 的 alpha/extreme 综合分硬停也一起关（在 Esunny 因原 `toxic_score≤0.8` 本来就恒 false，故线上当前行为等价，`MARKET` 波动暂停走独立 `sig_ctx.shouldPause()` 未受影响）；未来置 false 校准时会同时放开综合分硬停，无法只开 VPIN 单因子；③ shadow 观测 `toxicityDetector.enabled` 仍 true 照付全量计算 CPU。 |
| **CORE-07** | **部分落地**（主干重试/覆写/`on_cancel_reject` 做了，但有 3 处断链级缺口与维护漏点） | `processCancelMaintenance` 前置 `processTick` 所有早退前（`StrategyCoordinator.cpp:752-766`）非报价态 1s steady 节拍；Router `escalateStaleCancels` 检查 `stra_cancel` bool（false 只 500ms 退避不增重试）且超 `max_retries` 后 ≥10s 守护永不放弃（`OrderRouter.cpp:506-561`）；`on_cancel_reject` 覆写自加 `_cb_mtx` 转发 `handleCancelReject`（`UftFutuMmStrategy.cpp:1728-1739`），`REJECTED_LIVE` 清 pending 重撤、`ALREADY_TERMINAL` 不盲撤；`onChannelReady` 不盲清槽、false 入 `_channel_cancel_resweep_ids` 1s 重扫；`onChannelLost` 日志如实；`reconcileSlotsWithTracker` 防御补撤+宽限清失配槽；`TraderEsunny` 撤拒改 500ms 去抖。 | ① **timer 断供维护断线**（§0.2-4）：行情静默无 tick 时撤单托管全停；② **`onChannelReady` 无条件 `clearZombieHalts` 丢 zombie 闩锁**（§0.2-3）；③ `onChannelReady` 的 `clearZombieHalts` 与 `onChannelReady` 重扫只对原 zombie 单重撤，但新重连场景下 track 丢失需靠 `reconcileSlotsWithTracker`（tick 路径有）；④ 撤单失败计数策略侧 `recordCancelRequest` 在 `ok==true` 内（见 B4-07）。 |
| **CORE-08** | **策略侧纵深防御正确落地**；框架源头未改（C2） | `isValidLocalId`（`OrderIdUtils.h`）覆盖 Quoter 发单 6 处与 `cancelLevelOrders`、Router 全 4 入口含 `submitExit*`、`trackOrderInternal` 拒 `0`/`UINT_MAX`/重复 id 幂等（`UnifiedOrderTracker.cpp:32-38`）、`ArbBridge`、`RiskLiquidator`（`countValidDistinctLocalIds`）；Closeout 仅有效发出置 inflight + steady 超时撤/释放。 | 框架 `TraderAdapter` 装 `UINT_MAX` 入 vector、`undone` 不回滚、`UftStraContext::registerOrder` 只滤 0 属 `WtUftCore` 禁改（C2），策略已兜底不接这些脏 id。 |
| **CORE-09** | **部分落地**（桥内告警链与 jsonl 落盘通了；快照持久区分、节流完整性与来源过滤有缺口） | RM `setAlertBridgeSink` 在装配接上 `_ui_bridge.pushEvent("risk_alert", type, ..., "sid=<sid> ...")`（`FutuModuleAssembler.cpp:553`、`UftFutuMmStrategy.cpp:430-439`）；前端 `collectBridgeRiskAlerts` 能解析 `text` 里的 `sid` 并识别 `CLOSEOUT_FAILED_FINAL` 合并显示/顶部红横幅（`app.js:104-141,199-201`）；`LOSS_CRITICAL`/`EXPOSURE_BREACH` 已加边沿首次+60s 节流（`FutuRiskMonitor.cpp:279,318`）；`watchdog_alerts` 落盘 jsonl 回放、前端默认读 `futu_watchdog_alerts` 可勾选期权来源（`app.js:148`）；`wt_restart.sh` 告警统一 POST。 | ① **快照层无 `closeout_failed_final` 字段**：`app.js:57,199,262` 的 `snap.closeout_failed_final` 永远 undefined，仅靠内存 `events_deque`（不持久化）里的边沿事件；C++ 边沿只发一次 → **middleware 重启后旧的最终失败横幅消失，又与可重试 `FAILED` 同形**（报告建议 1 的快照布尔/枚举未做）；② **`broadcastAlert` 通道层无节流 + `blockLong`/`blockShort` 无幂等**（`FutuRiskMonitor.h:431-445` 无 `exchange` 幂等早退，`RiskCoordinator.cpp:408,433` 越限期间每拍调用）→ 持续敞口越限时每拍推 `risk_alert` 和 WARN，可挤爆桥有界事件环冲掉关键告警；③ **期权串线只修一半**：`/wd/alert` 对不带 `project` 的 POST 默认赋 `project="futu"`（`main.py:1390`），远端期权 `wt_update_contracts.sh`（非本仓文件，未改）原样 POST 仍会显示在期货面板；④ **看门狗 `MD-DOWN`/`PIPELINE-DARK` 单合约/单策略盲区未根除**（见 CORE-10）；⑤ 公网 `:8080` 明文 HTTP 未加 HTTPS（外部运维 C2/D）。 |
| **CORE-10** | **部分落地，且 `MD-DOWN` 落地有线上实证误报缺陷**（详见 §0.2-8/9） | `wt_restart.sh` 主干：精确 PID、TERM 15s 轮询、`Logs/Runner_*.log` 增量匹配 `login succeed`/`initialization failed`/`failed_final`（实测线上真实日志串可命中）、告警 POST `/wd/alert`；`channel_watchdog` 补 `initialization failed`/`FAILED_FINAL` 且 `sync_ops_scripts.sh` 有防回冲断言；周末 `DOW=6` 休/`DOW=7 HM>=2100` 开；进程/登录/`CLOSEOUT_FAILED` 不被 `in_session` 早退吞；`reconcile_journals` active sids/`[trader_*]` 正则/MISMATCH POST；`convert_trades` 平仓方向去取反、默认独立 CSV、C++ 14 位 `trade_time`；`run_cleanup.sh` 超时/互踢拒绝/退出码 fail-safe。 | ① **`MD-DOWN` C3 仍用 debug `[QUOTE]` 旧时间戳**（线上今天误报 5 次，仓内新脚本也会误报）且**逐合约 `md_age_ms` 探针完全没写**；② **跨策略去重互吞**（`alert()` 只按 `kind` 去重且命中时连本地文件日志都不写，`channel_watchdog.sh:78-91`）；③ C4 `ERROR-PAUSED` 按 3min ≥3 次计数，与新闩锁「每次进 ERROR 才打一次、退避 10/20/40s」节奏不匹配，慢退避持续停报可能 3min 内 <3 次而漏报；④ `wt_restart.sh` 边角：`login_ok` 只比次数不比最后行先后（先成功后掉线失败会误判成功清零计数），24s 未决静默 `rc=0` 且不 `alert()`（`:307,329-330`）；⑤ Esunny「`Login succeed` 后卡在 `AS_*` 不到 `Trading channel ready`」无探针（`td-dead`/`PIPELINE-DARK`/`NO-PROCESS` 均抓不到）；⑥ `reconcile_journals` 与 `logcfg=info` 组合成 100% 豁免空转、rc=1 不告警；⑦ 线上 crontab 未同步：两条 `convert_trades.py <membin> <trades.csv>` 传了第 2 参数仍会覆盖 `trades.csv`，`channel_watchdog` cron 仍是 `1-5`（不含周日，脚本内周日夜盘逻辑不会被 cron 调到）；⑧ `run_cleanup.sh` 的 `--mode cancel --restart`（甚至 `--mode check --restart`）仍可仅凭撤单/查询完成标记重启（柜台净仓硬闸按持仓边界不加是对的，但纯工作单=0 前置检查未做）。 |
| **CORE-11** | **主体正确落地，个别边界/调用链未接全** | ① (a) `FutuTime.h` `civilDaysFromYmd` 公历 epoch days 跨月跨年连续（`FutuTime.h:26-45`）；② (b) `MarketDataContext`/`TickTransactionInferer`/`LeadLag`/`CrossLegContext::onLegActionTime` 入口统一 `linearMsOfDay` 且无双重转换；③ (c) `checkCloseoutRetry`/`markCloseoutFailed` 忽略外部 ts 用内部 `monotonicNowMs` 带回跳保护（`FutuRiskMonitor.cpp:1086,1201,1220-1222`），`CloseoutExecutor` 内部全 steady；④ (d) `tc.time_hms` 用当前墙钟/tick 时间，`preCheck` 滞后覆盖已删，timer IDLE closeout 首触发已真实接通（`closeoutTimerLoop:1018-1023` → `onTimer` → `processTriggerImpl` IDLE 分支），`tradingDateOf` 改 `>=2000`+跳周末（节假日日历近似已注明）。 | ① **`PENDING_CANCEL_GRACE` 宽限期生产传 0 仍未生效**（§0.2-4，属 `CORE-11c` 第 1 点未闭环）；② `markCloseoutTriggered` 的 `trigger_time` 单位展示口径（报告自承只展示不参与超时，影响小）；③ `tradingDateOf` 法定节假日不跳（已如实标近似）；④ 日切 `resetDaily/resetDailyPnl` 仍挂在生产不日触发的 `onSessionBegin`（附录 B-22 要求 `on_tick` 按交易日显式检测未做）。 |
| **CORE-12** | **部分落地**（纯平仓/强平收敛/EMERGENCY 主体做对；`preclose=0` 按裁定修好；但早退窗口硬闸/持续强平停摆） | (a) `RiskLiquidator`/`Closeout`/`checkTakerReduce` 全改 `submitExit*` 并返回真实有效手数，放宽 `last_price=0` 盘口有效即可，CoverToday 平今/平昨交替；(b) `_pending_force_flat` 500ms steady 持续收敛驱动（`RiskCoordinator.cpp:139-189,226-232`），让位仅 `isCloseoutActivelyFlattening`；(c) ARB EMERGENCY 投 `_cb_mtx` 命令队列执行全撤 MM+router 非 closeout+停 executor+停 manager 新信号（`UftFutuMmStrategy.cpp:469-485`），**监控未掐断**：`AsyncArbitrageExecutor::processSignals` 在 `!enabled` 时仍调 `updateRiskMonitoringOnly` 且 `arbThreadFunc` 无 `!enabled` continue（`AsyncArbitrageExecutor.cpp:330,379-384`）；组合止损改对 0 净亏（`SpreadRiskManager.cpp:72-76,157`）与 `hasActivePortfolioStopLossAlert` 恢复门（`FutuModuleAssembler.cpp:560-565`）已接；`canRecover` 保留 `_was_loss_triggered` 并查亏损回落（`FutuRiskMonitor.cpp:569-572,708-732`）；(d) **`preclose=0` 镜像不再驱动数值停报**：`checkRiskLimits` 在 `close_basis_invalid` 时只打 60s 节流诊断 WARN，完全不产生 `DAILY_LOSS` violation（`FutuRiskMonitor.cpp:291-304`），符合用户裁定且 0 `pre_settle` 调用。 | ① **早退窗口硬闸/强平驱动停摆**（`processTick` `preCheck`/break/closeout `TRIGGERED`/`FAILED` 早退不调 `checkRisk`；`RiskCoordinator.cpp:238-240` `isCloseoutActiveForMmPause` 提前 return 位于 `_monitorHardGatesWhileHalted` `:270` 之前，使 closeout 任何非 IDLE 窗口内 halt 期硬闸升级监控不可达）；② **EMERGENCY 命令队列的 `drainPendingCommands` timer 路径只在拿到 `_cb_mtx` 时执行**（正常 try_lock 200ms 可执行，D1-09 已修）；③ 框架 `UftStraContext::on_tick` 算引擎浮盈不判 `price>0`（`WtUftCore` 禁改 C2，策略侧自身 `FutuPortfolio` 有 `>0` 守卫且锚无效不数值熔断已把危害截断）；④ 强平/自动减仓走 `RiskLiquidator::reduceContract` 的 `RISK_REDUCE` 单漏记 `RM` 下单速率（见 B4-07）；⑤ `_recovery_extra_gate` 对所有 halt 类型都查 `hasActivePortfolioStopLossAlert`（非 arb 原因 halt 若恰逢 arb 止损区间也不恢复，偏保守设计权衡）。 |
| **CORE-13** | **正确落地**（热参 6 子项与前端确认链逐行核实到位） | bounds `[0.1,100]`、`base_qty`（含 per-contract `pc.bq`）整数 ≥1；`base_spread*min_mult >= 1.0` 硬门 + `min<=max` 门，且 `SpreadOptimizer` 内部 `lo>hi` swap 防 `std::clamp` UB（`SpreadOptimizer.cpp:308-315`）与 `bid<ask` 至少 1 tick 硬拉开+`pause_quoting`（`:214`）；`allow_risk` 按值变化在 `executeLiveCommand` 统一拦 `set_params`/`restore_state`/`undo_last`（`FutuHotParamManager.cpp:923-939`，仅 `reset_to_base` 豁免审计）；启动快照主/`.bak` 先过硬门和 `allow_risk` 覆盖拒绝、值级解码 WARN 也拒，绝不先刷组件（`:455-515`）；`portfolio_max_delta` 同步 `GLFTParams`+回读；`contract_max_delta` 未显式全局覆盖时 `setContractMaxDeltaForCode` 恢复 per-contract 静态值+回读；`overridden` 入 diff 与 `changed`；`ref_version` CAS `version_conflict`；drain 先推 state 再 ack + `wakeIo` 且单批 16 条；前端 `dry.changed` 控制确认按钮（`app.js:830`）。 | ① 唯一关联问题不在热参内核本身，而是下游 `pause_quoting` 消费后被 `requoteAfterFill` 补挂回（见 §0.2-2）；② `HP_MAX_PRICE_DEVIATION` 下界仍 `0`（报告 508 行附带提到「0 关闭偏离保护」，报告修复建议 1 未强制改它，保留可关功能可接受，注明即可）；③ loader 静态 `base_qty` 与 `max_delta==max_position` 交叉边界见 §3 残余小项。 |
| **CORE-14** | **部分落地**（测试工程 ODR/假绿主体修好、策略回测隔离到位；**回测日亏可测目标未达成**） | 策略侧：`isLiveEngineContext` RTTI 强制 `_is_backtest`（`UftFutuMmStrategy.cpp:575-593`）；回测 `stateDir` 加 `_bt` 且 `initLiveParams` 在 `:445` `if(is_backtest)` 直接返回纯静态基线（读写均不碰实盘快照，`startLivePersistence` 对回测也拒启）——**文件系统实证回测 0 实盘快照写入**；回测不启墙钟 timer（`:897`）；回测 `onSessionBegin` 不置 `_pos_restore_pending` 而直接 `reanchorPosBodAfterSync`（`FutuRuntimeOps.cpp:695-698`）；回测 `ci.code` 恢复 `raw_code` 使 `HisDataReplayer` 正常回放与成交；`stra_cancel_all` 传下单原码 `resolveOrderCodeForCancelAll`；`ArbBridge` 彻底去 `stra_get_undone` 改查 `Source::ARBITRAGE` 在途。测试侧：`TestUnits` 拆出 `TestUnitsCore` 后实测 `TraderAdapter`/`EventNotifier` 动态强定义符号为 **0**；`test_theta_grid` 合成数据自测不再 `[SKIPPED]` 假 PASS；`getchar` 仅 `isatty`；临时目录 PID 隔离，`/tmp/opencode` 硬编码在 `src/TestUnits` 为 0；`test_allday` 原断言保留+`KNOWN-FRAMEWORK-BUG` 标注。 | ① **回测 `daily_pnl` 仍恒 0、`DAILY_LOSS` 在 `.dsb pre_close=0` 下仍被完全抑制**（原报告 576 建议②核心目标未做）：策略解压 `.dsb` 三天 79,662 帧实测 `pre_close>0` 帧数为 **0**；`FutuPortfolio` 无 `seedDayAnchor` 生产调用 → `preclose` 恒 0 → `daily_pnl` 走回退 `unrealized+realized` 并被 `StrategyCoordinator.cpp:1191` 每拍 `setShadowFromEngine` 用 mocker 的 0 profit 覆盖为 0（`day_cashflow` 虽在 `onTradeFill:349` 累计但回退分支不用它！）→ `hasInvalidCloseBasis()` 因 `preclose<=0` 恒 true → `checkRiskLimits` 抑制 `DAILY_LOSS`。真实回测 `run.out` 实证打印 `preclose=0 pos_bod_valid=true ... falls back to engine-mirror basis` 与 `numeric DAILY_LOSS halt suppressed`；② 回测拒单 `orderErrorThreshold` 熔断仍测不出（mocker 只发 `on_entrust(true)` C2，策略侧未对回测错单 `isCanceled` 路径补熔断等价测试入口）；③ `UftMocker` 全部框架失真（FAK 变 GFD、profit 0、`on_entrust` 只 true、`undone` 优先级、今昨滚动、`postTask` 积压、`procOrder` 引用跨回调、每 tick 假 `on_order(false)`、`stra_cancel` 未知 id true、`stra_cancel_all` 空串非全撤与返回恒空、CSV 列数不齐）均在 `WtBtCore` 禁改未动（C2，台账如实标排除）；④ **测试新增局部假绿/弱断言未清**（见 §5）。

---

## 2. 「原台账标 `FIXED` 但复核确认未落地或只落一半」勘误专表

> 下表条目在原台账 `AUDIT_REMEDIATION_LEDGER_2026-12-23.md` §2/§3 或 `AGENTS.md` 完成记录中被标为 `FIXED` / 描述为已做，经本次回源码逐行核实**实际未做、未接线或只在测试分支生效**。原台账文首已加勘误指针，以本表为准。

| # | 台账/完成记录原表述（摘要） | 复核真实现状与精确代码证据 |
|---|---|---|
| 1 | `ToxicFlowDetector`「锁保护 `_cache_dirty` 与快照拷贝」（§3.3 `§4.4-2` 标 `FIXED`；§11 U2-2 也未闭合） | **未做**。`ToxicFlowDetector.cpp:88-92` `updateMarketAlpha` 无 `RecursiveSpinGuard _g(_lock)` 直接写普通 `mutable bool _cache_dirty`（`:97` `onSelfTradeCalibration` 与 `:31` `setParams` 却持锁写同一变量 → 有锁/无锁混合写 data race）；`analyze`/`getToxicityScore`/`getObservedToxicScore`（`:178-194`）均为 `updateCache(); return _cached_metrics;` 在 `updateCache()` 内部锁释放后**锁外拷贝**。 |
| 2 | `PENDING_CANCEL_GRACE` 宽限期时钟域已统一（§3.1 `CORE-11`、§3.3 `CORE-11c` 标 `FIXED`） | **生产调用链仍关死**。`OrderRouter.cpp:348,361` 加了 `now_ms != 0` 门，传非 0 时逻辑同域正确（单测传非 0 所以绿）；但生产唯一调用方 `CloseoutExecutor.cpp:193-195` 三处**全传 `0`**，宽限永不启用。 |
| 3 | 「timer 兜底推进撤单维护，行情断供不冻结」（`StrategyCoordinator.cpp:957` 注释承诺；CORE-07 标 `FIXED_STRATEGY_SIDE`） | **断线**。`StrategyCoordinator::onCloseoutTimer`（`:951-975`）写了 `processCancelMaintenance`，但生产 timer 唯一调用链是 `closeoutTimerLoop:1023` → `FutuRuntimeOps::onCloseoutTimer`（`FutuRuntimeOps.cpp:439-461`）→ 直接 `_closeout_orch.onTimer`，**从不调用 `_coordinator->onCloseoutTimer`**（后者生产零调用）。无 tick 断供时超时撤重发/守护撤/槽收敛/zombie 重探与释放全部停摆。 |
| 4 | `halt_shadow` 采样移到早退前，`FIXED`（§3.3 `§4.3`） | **生产配置下完全不运行**。调用移到了早退前（`StrategyCoordinator.cpp:769`），但仍包在 `if (perf_on)` 内，而 `perf_on = _perf_monitor && _cfg.perf_enabled`，生产 `coordinator.yaml:23` `usePerformanceMonitor: false` → `_perf_monitor` 为空 → **0 次采样**（连原来的部分采样都没了）；KPI 的 `halt_shadow=` 输出同样在 `if (perf_on)` 内。 |
| 5 | `TOXICITY`/`MARKET` per-code 集合修复跨合约互踩（§3.1 `CORE-06`/`§3.5` §6.4 标 `FIXED`） | **`MARKET` 确实修好了；`TOXICITY` 只是形式 per-code**：`_toxic_pause_codes` 插入条件 `_toxic_pause_active` 来自全实例共享的单个 `ToxicFlowDetector`（`analyze()` 无 code 参数）和单个 `_toxic_resume_time` 标量（`StrategyCoordinator.cpp:1297-1300,1319-1322`）。若 `vpinShadowOnly=false` 开启硬停，A 触发后 `cooloffMs` 内 B 的普通 tick 会因 `_toxic_pause_active` 仍 true 被一并插入 B 的暂停集并撤 B 的存量（默认 `shadowOnly=true` 时休眠）。 |
| 6 | 撤单补挂仅限 MM 非主动撤/「撤单终态补挂仅限非拒伴生 MM 单」（§3.1 `CORE-01` 行） | **未限 MM、未限非主动撤**。`FutuRuntimeOps.cpp:1140-1143` 只判 `isCanceled && !is_reject_companion && !backtest && !aborted`，同函数 `:1063` 已算出的 `is_tracked_mm` 完全没用；非 MM 的 arb/router/强平撤成及策略主动撤（含 `pause_quoting` 撤）都会进 `requoteAfterFill`（见 §0.2-2）。 |
| 7 | 「Quoter/Router/S/C 所有 `stra_cancel` 成功发撤统一接 `recordCancelRequest`」（§3.5 `B4-07` 标 `FIXED`） | **只记了 `ok==true` 的一半，且 4 处 `stra_cancel_all` 没记**。所有 `_cancel_req_hook`/`recordCancelRequest` 都在 `if (ok)` 分支内（如 `FutuQuoter.cpp:661-665`）→ **同步 `stra_cancel` false（框架流控/断线拒发）无 ack 也不计数**，撤单重试失败风暴在 `_cancel_times` 滑窗中失明；`StrategyCoordinator` 的 4 处 `stra_cancel_all`（`:1805,1844,1874` 等 zombie 兜底/重探）直接 `orderApiCall` 未调 `recordCancelRequest`；且窗口时间戳用 tick 冻结的 `_current_time`（见 §3 B4-06/07）。 |
| 8 | `closeout_failed_final` 前端区分终态失败（台账描述前端已按关键字标红——当次会话有效但持久字段未做） | 台账提及 H 前端标红属实（`risk_alert` 事件关键字可标红横幅），但 `FutuUiSnapshotData`/桥 JSON/Python 快照**均无 `closeout_failed_final` 键**（全仓 grep C++/Py 0 处输出），`app.js` 中三处 `snap.closeout_failed_final` 是恒 undefined 引用；middleware 重启后无新边沿事件则旧最终失败红标丢失（报告要求的快照显式字段未做）。 |
| 9 | `P-7`「度量原语全 `steady_clock` 防回拨溢出」 | **部分属实、关键 `t2q` 没换**。`PerformanceMonitor` 内部与新增的 RAII guard 用了 `steady_clock`，但 `t2q_p99` 样本起止时间仍是 `StrategyCoordinator.cpp:721-723,886-888` 的 `std::chrono::high_resolution_clock`（Linux libstdc++ 下为 `CLOCK_REALTIME` 非单调）且 `end-start` 负值转 `uint64` 无钳制——NTP 回拨 584 年溢出击穿 p99 的隐患仍在。 |
| 10 | `P-7`「全 `on_tick` 时长 RAII 与早退桶已接线」（§3.5） | **采样做了，但早退期不结窗不输出**。60s `getSummary`、5min KPI 与 `evaluateAndResetWindow()`（唯一清窗口环处）都在 `processTick` 所有早退 `return` 之后的 `if (perf_on)` 尾段（`:885-939`），且生产 `usePerformanceMonitor:false` 下也不运行；持续早退时旧窗口样本跨时段残留不清理。另「tick→首笔 `stra_*` 完成」指标**完全未埋点**；`OnTickFullGuard` 起点含 `_cb_mtx` 锁等待（`lock_enter_ns`）与注释口径重叠。 |
| 11 | `P-9`「TTAS+退避+`alignas` 已落地」（§3.5 `FIXED`） | **只做了一部分**。`atomic<bool>` 版 `SpinLockGuard` 与 `RecursiveSpinLock` 做了 TTAS（但 `atomic_flag` 兼容重载仍 `test_and_set` xchg 循环），`ThroughputStats` 5 个计数分行了；但 `FutuRiskMonitor` 的 `_zombie_halt_lock/_soft_warn_lock/_rate_lock` **仍是同一缓存行上相邻的 3 个 `atomic_flag`**（`FutuRiskMonitor.h:738-744`）无 `alignas(64)`；`SideFillBreaker::_flag`、`SpreadArbitrageManager` 手写 `test_and_set` 自旋同样未转 TTAS；`RecursiveSpinGuard` ctor/dtor 未加 `always_inline`，实测 `.so` 仍有 **217 处** ctor PLT 调用（台账写的「内联 PLT 归零」不精确）。P-9 要求的 TSAN 全量验证也未做（只做了 ASan/UBSan）。 |
| 12 | `P-4` 标 `FIXED`（AGENTS 完成记录「Portfolio 锁去嵌套 + calibrator 优化」） | **Portfolio 部分 A（逐行核实写 mid→读 mid 平滑 hr→写 last 顺序未变，附录 B-19 遵守）；Calibrator 4 子项全未做**：`SelfTradeCalibrator.cpp:204,408` `sample_size==0` 空窗仍重扫、`:111` `decayCalibration` 仍构造 12–14KB 栈 `RingBuffer`、`:443` `getFillRetreat` 仍每次加锁+`unordered_map` string find（无原子无锁稳定指针读）。 |
| 13 | `P-3` 标 `FIXED`（4 合一） | ①②③做了，**④ `zombie_halt` 空 map 原子计数免锁未加**（`FutuRiskMonitor.h:257-261` 与 `FutuRiskMonitor.cpp:1409` 无 zombie 常态下仍每拍进出 `_zombie_halt_lock` 查 map，AGENTS 外部说明有承认，但 §3.5 `P-3` 行写 `FIXED` 与 PARTIAL 混用）。 |
| 14 | `C3-01`「三套 `readBool/readUInt32` 统一，68 行死 helper 删除 `FIXED`」 | `FutuConfig` 与 Coordinator `readBool/readUInt32`、S 的 68 行死 helper 已修；但 **`FutuModuleAssembler` `coordBool`（`:177-186`）完全没改**（仍 `asBoolean`），`StrategyCoordinator.cpp:253-271` 私有 `readDouble` 也没删没换（`VT_Null`→0），第 3 套局部漂移读取仍在。 |
| 15 | `§5.3`「假扩展点注释说明」/`ISignalCombiner` 已注说明 | **实际文件 0 改动**：`signals/ISignalCombiner.h` 与 HEAD 一字不差，注释仍教「注册自定义 combiner + 设 `model.type`」；`SignalAggregator.h:133` 仍只查 registry `has(mtype)`，自定义注册名可通过校验却永远跑硬编码线性加权，无任何警示（同样「假扩展点注释已改」的表述不成立）。 |
| 16 | 报告 §4.4 `ToxicFlowDetector`、§7.3(5) `FutuRiskMonitor` 热锁、P-10⑤ `bilateral_stats` 异步化 | 前两项见上；`bilateral_stats` 台账虽在 AGENTS 自承保留 backlog 同步刷，但连报告给的最小缓解（`mkdir` 只建一次缓存标志、5min 行移出 `t2q` 计时窗）都没做：每次 `appendBilateralLine` 仍 `mkdir`+`open`+`write`+`close`（`StrategyCoordinator.cpp:94-138`），5min 周期 `logBilateralStatsPeriodic` 在 `:796-797` 调用**正落在 `:722`–`:886` 的 `t2q` 计时窗内**。 |

---

## 3. 其他已证实的「落地有误/不完整（B 类）」汇总（除 §0.2、§1、§2 已列项外）

以下均为允许修改范围内实现的缺陷或半拉子状态，已经源码核实（给出位置与后果）：

1. **arb 三段 leg 归一化手工重建丢默认配置（`D1-02b`）**：`FutuModuleAssembler.cpp:800-847` 对已加载 pair 调 `removeSpreadPair` 后手工 new `SpreadPairConfig` 从 `pnode` 重读字段，`maxPosition` 缺省用结构体默认 `20.0`（而 loader `SpreadArbitrageManagerInit.cpp:202` 默认 `10.0`），`entryZScore/stopLossZ/stopLossPct` 缺省用结构体默认而**丢失 loader 对 `statistical.meanReversion` 等全局默认段的继承**（如仓内 `spread_arbitrage.yaml` `stopLossZ: 3.0` 被重建覆盖成 4.0）；且 `removeSpreadPair` 不清 `_pair_zscore_idx`，重建泄漏废弃 zscore cache 槽。
2. **回测三段 `raw_code` 与 `_per_contract_quotes` 键失配**：`_per_contract_quotes` 在 `init()`（`UftFutuMmStrategy.cpp:283-286`）以 loader 两段 `ci.code` 建键；`on_init` 回测恢复三段 `ci.code`（`:615`）后，assembler 用三段建 quoter，热参 `ld.static_ov` 键仍是两段，`effectivePcSpread/Qty` 查不到三段 key → 回测单合约静态 `baseSpread/baseQty` 被初始冲刷回全局默认（§0.2-10）。**实盘两段不受影响。**
3. **`ApplicationDeps::validate` 5 个调用点只改了 1 处且那处恒 true**：`FutuModuleAssembler.cpp:927` 查了 `deps.validate`（但其检查的 4 个指针刚无条件 `make_unique` 恒非空）；`RiskLiquidator.h:53`、`RiskCoordinator.h:37`、`CloseoutOrchestrator.h:46`、`ArbExecutionBridge.h:45` 四处仍 `_deps.validate(...);` 丢弃返回值；`_coordinator->validateDeps()`（`FutuModuleAssembler.cpp:937`）返回值也丢弃，且 `validateDeps` 只查 `_quoters` map 指针非空不查空 map（`StrategyCoordinator.cpp:499-515`）。
4. **停机撤单/跨节状态相关边界**：
   - `onSessionEnd` 在 `FutuRuntimeOps.cpp:789` 仍无条件 `enterCloseout()` 置 `phase=CLOSEOUT`：若框架在 RM closeout 为 `IDLE` 时偶发触发它，所有退出 `CLOSEOUT` 的出口都依赖 closeout `COMPLETED` 的 `_session_resume_ready` 或下一次 `onSessionBegin`，导致 `phase` 卡 `CLOSEOUT` 停报到次日（§4.3-T1b）。且 `handleCompletedState`/`tryConsumeCloseoutResume` 恢复 `exitToQuoting` 时**不联动恢复被 `onSessionEnd` 禁掉的 `_async_arb`**（只有 `onSessionBegin`/`onChannelReady`/risk `RiskResume` 部分路径恢复 arb）。
   - `_section_break_active` 仍是**全局单 bool**（`resetSession` 已补清它，但跨合约互踩未改）：A 合约在 break 置 true，B 合约（不同节休时间、当前非 break）的 tick 在 `processSectionBreak:1056-1064` 直接把 `_section_break_active=false` 清掉并 `_arb_executor` `enabled=true` **提前复活套利执行器**（A 还在休市窗口内）；且任一合约进 break 会循环撤所有合约 quoter（跨合约株连撤单）。
5. **`maxPosition` 硬闸撤单与 `preCheck` 早退仍不撤存量**：
   - `maxPosition` 超限 `halt_quoting`/`pending_drain` 的撤单仍只在 `processQuoting`（`:1652`）和 `FutuQuoter::refreshQuotes` 内部（`FutuQuoter.cpp:543`）执行，而 `processTick` 在 `preCheck` false（`:808`）与 `processQuoting` 开头 `tc.rate_limit_exceeded`（`:1409`）/`canQuoteForCode`（`:1414`）早退时根本到不了撤单点——**越仓/频控超限越需要撤旧单时越撤不掉**（zombie 撤单已前移到 `processCancelMaintenance` 修了，maxPosition 没前移）。
   - `preCheck` 单边盘口（`bid1<=0||ask1<=0`）仍只打告警不撤单（`StrategyCoordinator.cpp:1132-1147` 原自承残留注释都在），非可挂时段（`bStrict`/集合竞价分钟，`sectionBreakSecondsBefore=10s` 窗口之外）也 `return false` 不撤存量；且 `tc.quoter` 在 `preCheck` 之后（`:825`）才解析，早退分支想用都没指针。
   - 统一「`!canQuote`/`isQuotingPaused` → 幂等撤存量」不变量未建：`canQuoteForCode` 不查 `RM.isQuotingPaused()`；`BLOCK_SIDE` 名字单边却仍设 `qphase=RISK_HALTED` 双边停报（`RiskCoordinator.cpp:405,430`）——`RISK_HALTED` 挡住新报价，但上面断链点仍可能漏撤旧单。
6. **频控窗口与 `OrderRouter` 限速桶边界**：
   - RM 频控滑窗 `_current_time` **唯一写入点仍是 `on_tick`**（`UftFutuMmStrategy.cpp:1376`）：MD tick 静默/断供而 TD 侧发撤风暴时 `_current_time` 冻结，旧样本不老化、新样本全同戳 → 计数只涨不跌塞满 2048 环 → **假超速率**堵死报价/触发 `ORDER_RATE`。
   - `OrderRouter` `RateCounter::check`（`OrderRouter.h:52-61`）：`window_ms == 0` 时每次 `now - window_start >= 0` 恒真清零 `count`，`limit>0` 永远 `count<limit` → **`windowMs: 0` 使 Router 限速 100% 失效**；`setRateLimit` 与 loader 不拒绝 `window_ms=0`。
   - 频控三键 `0` 语义不一致：`maxCancelsPerSec/maxTradesPerSec` 运行层 `0=不限速`，而 loader `FutuConfigLoader.cpp:628-633` 仍拒绝 `maxOrdersPerSec=0`（加载失败），`maxCancels/maxTrades` 既无 loader 下限也无 `>2048` 环上限校验（配 >2048 永远达不到阈值），`CONFIG.md` 未写清。
   - `_order_times` 漏记 `RiskLiquidator::reduceContract`（强平/`onChannelReady` 自动减仓，见 §1 `CORE-12`）；Router 本身发单不统一记 RM 全靠各调用方手工补记。
7. **日内报撤比/自成交辅助**：
   - `UnifiedOrderTracker::shouldCancelDueToRate`（`:634`）仍零调用（日内 OTR 观测未做）；`s_observe_enhancer` 按 12-05 裁定保留（D）。
   - STP 等待 MM 撤单期间 `checkTakerReduce` 的 WARN 每次尝试都打未节流（`RiskCoordinator.cpp:120`）。
8. **绩效/估值/PnL 小逻辑缺陷**：
   - **`_soft_warn` 两段顺序写导致 `[STRATEGY] LONG/SHORT delta cap reached` 告警永不打印**（已验证：`FutuRiskMonitor.cpp:1434-1438` 第一段 `log_soft=true` 立即写 `last_soft=soft_now`，随后 `:1497-1501` 第二段同 `soft_now` 算出 `soft_now-last_soft=0 < WARN_THROTTLE_MS` 使 `log_soft=false`）——比原报告发现的「两次重复加锁」更深一层：第二次不仅浪费锁，`[STRATEGY]` 层两条软告警在 `checkPreTradePositionImpl` 路径下**功能性失声**。
   - `SpreadOptimizer` `total_delta_skew != 0.0` 仍把数值当「是否注入」哨兵（`SpreadOptimizer.cpp:148-150`）：`Σ position*hr_slow` 对冲刚好等于 `0.0` 那一拍被误判未注入，回退到 `getTotalDelta()`（用 `hr` 而非 `hr_slow`），造成 0 点附近 skew 跳变；`SpreadOptimizer.h:188` 注释仍写「纯手数 position」未更新为 `delta()`。
   - `FutuPortfolio` `last_price` 被 `markToMarket(mid)`（`FutuPortfolio.cpp:171` 写 mid 算一次 PnL）与 `onTick(tick->price())`（`:94` 再写 last 算一次 PnL）**同字段交替覆盖**（在 `preclose>0` 的 `DAILY_LOSS` 恒等式分支下估值价口径跳动）。
   - `§6.2` `total_delta_skew` 无 `valid` 标志（同上）；`B4-01(c)` `SpreadRiskManager::_portfolio_peak_pnl` 仍无持久化（现已不驱动止损只作遥测 drawdown，但报告曾要求持久化——纯 PnL 标量落盘不涉 BOD 持仓，本可做未做，小项）。
9. **CLI/工具脚本逻辑漏洞（子代理已写 mock 实测复现）**：
   - `hotparam_cli.py` 只传 `--port`（不传 `--label`）时虽补了 sid 核对，但核对完拿到 `actual_sid` 后**没用它反查 config 刷新 `matched_strategy_cfg`**（`:473-513`）→ `rollback --port ...` 仍去默认 `generated/param_store` 读 history（不读该策略 `hotparam.stateDir`），也仍不取该策略自己的 `controlToken`（报错无 token 或拿全局错 token）。另外 history 目录名用原始 sid 拼而 C++ 用 `sanitizeSidForFile`，sid 含 `.` 时也会找错目录。
   - `validate_mannual.py`：① 对 `code` 含 `.`（必导致框架 `getContract(code, exchg)` 查不到→跳项造成 `_details[i]` 空洞+丢有效仓的框架 bug③）**只 WARN 不进 errors，最终仍打印 `VALIDATE OK` 且退出码 0**（`validate_mannual.py:85-89,122-133`），实测 `code: "NOTEXIST999"` 不存在的合约更是无任何告警 rc=0；② `exchg`/`code` 超字节长度也只 WARN；③ 警告文案写「只在策略启动 load_local_data 读取一次，盘中放入不会生效」（`:146-148`）**与框架真实条件不符**——框架只在 `on_channel_ready` 且 `_tradingday != tradingday` 时调 `load_local_data`（`UftStraContext.cpp:651-654`），同进程跨交易日后若盘中发生通道重连即使不重启也会触发消费并强清 `position.membin`！手册也没有 mannual 停机备份 SOP 与 `localNet` 未实现说明。
   - `wt_restart.sh` 登录结果判定顺序与 24s 静默未知（见 §1 CORE-10-④）。
10. **UI/服务部署脚本假成功（`start_ui.sh`/`deploy_ui.sh`/`futu_ui_guard.sh`）**：
    - `start_ui.sh:45-48` `start()` 只要 `port_listening`（哪怕被非本 UI 进程占用）就直接 `return 0` 成功；`stop()` 只认 pidfile 且要求 `ps args` 含字面 `uvicorn main:app`（无按监听端口反查 PID），pidfile 丢了或 wrapper 启动时杀不掉旧进程；`restart` = `stop;sleep 1;start` → 旧进程没杀掉 → 新 start 见端口通就 skip 并 `return 0`；启动后只查 `is_running && port_listening`，无 `/api` HTTP 健康检查。结果 `deploy_ui.sh:47-53` 覆盖文件后远端 restart 假成功照常打印部署成功，**实际旧进程还在内存跑旧代码**（报告批次 4.6 明确要求修，完全未做）。`futu_ui_guard.sh:36` 同样只看端口在听就认健康。

---

## 4. 完全未落地清单 A：本可做但未做（在允许修改范围内，非用户裁定/禁改框架）

> 说明：部分项在会话 `AGENTS.md` 计划中被自决「暂缓/保留」，那属于**本轮整改自己的范围裁剪**，不是用户的业务裁定或框架边界，故如实归入「未落地-本可做」（标明自决原因供用户决定是否补做）。

### 4.1 脚本/巡检/工程防线类（原报告明确要求，多数几行到几十行脚本即可落地）

| # | 未落地项（原报告位置） | 当前真实状态与缺口 |
|---|---|---|
| C1-S1 | **启动脚本策略 `id` 唯一与归一化合约冲突预检**（`D1-03` 行 653；CORE-10 关联） | **完全未做**。`wt_restart.sh:110-133` 预检只调 `check_yaml_dupkeys.py` 查 YAML 重复键；`wt_runner_start.sh`（同步为线上 `start.sh`）无任何预检。而框架 `WtUftRunner` 忽略 `init` 返回、`UftStrategyMgr` 同 `id` 覆盖 delete 属禁改 C2；C++ owner 查重又明确 `it->second != self_id` **同 id 豁免**（`UftFutuMmStrategy.cpp:297`）→ 两个相同 `id` 策略条目穿过所有现有检查，启动即触发覆盖 delete 旧实例/ctx 裸指针悬垂与同名 membin 互踩。报告特意开的「脚本防线」缺位。 |
| C1-S2 | **4 个 membin 头 `_size` 超 80% 容量巡检预警**（`D1-04` 行 654） | **完全未做**。框架 membin 无容量守卫/VMA 四块无 guard page 属禁改 C2，报告指定用脚本读 24B 头（`_capacity` 偏移 16、`_size` 偏移 20）在 ≥80% 时告警作为唯一外部防线；现有 `channel_watchdog.sh`/`read_position_membin.py`/cron 均无此检查。 |
| C1-S3 | **单合约 `MD-DOWN <code>` 与桥 `md_age_ms` 探针**（CORE-09 353、CORE-10 404④、批次 4.1） | 未做（见 CORE-10，脚本无 `md_age_ms` 字样，`channel_watchdog` 也不查桥 HTTP `/api/state` 或桥快照）；单合约断供仍被另一品种行情掩盖。 |
| C1-S4 | **场内挂单=0 的纯工作单重启前置检查**（批次 4.1b，非持仓匹配硬闸） | 「柜台净仓==membin」按用户裁定不加（D），但「场内工作单=0」不涉及持仓匹配：脚本未做，`run_cleanup.sh --mode check --restart` 只看 `CHECK_DONE` 即重启。 |
| C1-S5 | **`channel_watchdog.sh` 头注释/线上 cron 星期字段对齐**（4.1d） | 脚本内修好了周日 `DOW=7 HM>=2100` 分支，但头注释 `:21` 仍写 `cron: */2 * * * 1-5`；线上 crontab 实测仍是 `*/2 * * * 1-5` → **不改线上 crontab，周日夜盘分支永远不会被 cron 执行**。 |
| C1-S6 | **membin 相关手册 SOP 与 `mdparsers.yaml` 白名单说明**（`D1-04c`、`D1-05e`） | ① 手册无 `mannual` 停机备份 SOP、无跨日 `_tradingday != tradingday` 重连消费说明、无 `localNet` 未实现说明；② `stra_sub_ticks` 的 C++ 日志仍打 `subscribed: <code>`（`UftFutuMmStrategy.cpp:852`）无「仅本地分发、上游看 `mdparsers.yaml`」提示，运维手册与 `CONFIG.md` 正文均未写 `mdparsers.yaml` commodity 白名单要求（只写在 `AGENTS.md` 新外部限制里），而 `AGENTS.md` 早期历史段还留有「订阅由策略合约清单驱动」的旧表述易误导检索。 |
| C1-S7 | **本地未跟踪 `dist/WtRunnerFutu/` 危险/误导残留与本地样例**（§5.3 804、CORE-04 235、批次 4.5d） | 4 个文件在本地磁盘原样未动（均未入 git，`git ls-files` 为空）：`hotparams.yaml`（教 `sync_param` 共享内存）、`monitor/runMonSvr.py` 与 `monitor/DEPLOY.md`（教在 `:8080` 起 MonSvr 撞车）、`rebuild_release.sh`（drvfs 增量编+原地 cp 覆盖 inode）。本地未跟踪 `dist/WtRunnerFutu/config.yaml` 仍是三段 `SHFE.ag.ag2608` 与谎称回退生效的 `modules` 死块（`:153-167`）；本地 `dist/WtRunnerFutu/logcfg.yaml` 仍 `debug`+`console_sink`，本地 `dist/WtRunnerFutu/start.sh` 无 `TZ`。**另 git 跟踪的 `src/WtFutuCore/config/config_demo_prod.yaml:24-26` 仍保留 `share_domain` 段未清**。 |
| C1-S8 | **测试工程门禁补强**（报告 577、批次 4.7、§7.5） | ① `nm -D` 无 `TraderAdapter` 强符号只有人工核对，未写进 CMake `POST_BUILD` 或 CI 脚本自动防回归；② `WT_FUTU_WARN`（`-Wall -Wextra`）在 `TestGTest` 已拆出后默认仍为 `OFF`（`CMakeLists.txt:40`）；③ 无「真 UFT `TraderAdapter`（接 mock `ITraderApi`）+ 真 `UftStraContext` + 真 `UftFutuMmStrategy`」契约集成测试（全部新测试在 `MockUftCtx : IUftStraCtx` 截断；`TestUnitsCore` 测的是 `WtCore` 的 `TraderAdapter` 非 UFT 版）；④ `SelfTradePrevention`/`FutuConfigValidator`/`CorrelationManager` 三个报告点名的类在测试代码中类名仍直接出现 **0 次**（只被间接走到）；⑤ 无 `operator new` 稳态分配计数门禁、无 500 万 tick 多线程延迟压测台工具、无零数值变化性能项隔离构建 vs 基线 golden CSV `cmp`（B-18），`checkAutoCancel` 测试只有宽松 `<20s` 墙钟断言。 |
| C1-S9 | **Futu `logcfg.yaml` 无仓库权威源纳入同步** | `scripts/deployment/` 与 `sync_ops_scripts.sh` 映射未托管 Futu `logcfg.yaml`（线上靠手工改批次 0 落盘），本地 `dist` 模板还是 debug；这也是 `logcfg` 改 `info` 后与依赖 debug 日志脚本（`[QUOTE]`、`Trade notified`）失配的根源之一。 |

### 4.2 C++ 策略/网关局部质量、并发与性能类（本可做未做）

| # | 未落地项（原报告位置） | 当前状态与位置 |
|---|---|---|
| C1-C1 | **`ToxicFlowDetector` 无锁 `_cache_dirty` 与锁外拷 `_cached_metrics`**（§4.4-2、U2-2） | 未做（详见 §2-1，`ToxicFlowDetector.cpp:88-92,178-194`）。台账虚标已纠正。 |
| C1-C2 | **`bilateral_stats` 锁内同步 I/O 与最小缓解**（§4.4-1、P-10⑤） | 未异步化，`mkdir` 未缓存已建标志，5min 排空仍在 `t2q` 计时窗内（§2-16）。原台账曾辩称「有 backlog 即非同步」，实际 backlog 只是内存 vector 仍同步写盘。 |
| C1-C3 | **`LockFreeQueue.hpp` 形式 UB / `-Wstringop-overflow` 治理**（§5.4-2 行 809） | **文件 `git diff` 为空、mtime 仍是 9-20，原封未动**：仍是 `alignas(64) char _buffer[...]` 上 placement new + `reinterpret_cast<T*>` 无 `std::launder`（`LockFreeQueue.hpp:83,103,129,132,201`），无 `alignas(T) std::byte` 存储与契约 `static_assert`。该文件在 `src/WtFutuCore/` 本模块目录内（不是 `src/Share` 那个），**属允许修改范围未修**（会话给 R 组的指令自降为「只改注释/包装」，结果连注释也没改）。 |
| C1-C4 | **Calibrator 4 项性能子项**（P-4） | `sample_size==0` 空窗跳过重扫、`decayCalibration` 免 14KB RingBuffer、`getFillRetreat` 无锁读稳定指针、查表复用均未做（§2-12）。 |
| C1-C5 | **zombie halt 空 map 免锁、热锁 TTAS/分行与 guard 内联**（P-3④、P-9、§7.3(5)） | 未做（详见 §2-11/13：RM 三锁同一行 `atomic_flag`、`RecursiveSpinGuard` 217 处 PLT、`SideFillBreaker` `atomic_flag` 等）。 |
| C1-C6 | **`checkPreTradePositionImpl` 同拍两次 `_soft_warn_lock` 合并**（§7.3(6)b） | 未做且引出 `log_soft` 第二次恒 false 的告警失声（§3-8）。 |
| C1-C7 | **`refreshPositionsFromPortfolio` `position_version` 脏门控**（§7.3(7)d 行 1042） | **漏项（各组计划均未列，台账未披露）**：`SpreadArbitrageManager.cpp:401-411` 仍每拍每腿 `getPosition` 加锁 + `_pair_states_spin` + 全量 `updatePosition`/`updatePairState`，持仓没变也全量回填；`FutuPortfolio` 无 `position_version` 原子版本。 |
| C1-C8 | **Tracker/维护容器去分配与锁外裸指针读**（§7.3(6)d2/f） | `_active_by_code`/`_pending_cancel_slots` 仍 `std::set` 节点 new/delete，vector 空时仍 erase map 释放 capacity（`UnifiedOrderTracker.cpp:170-211`）；`reconcileSlotsWithTracker` 每 1s 零 miss 也分配 3 个临时容器/hashmap（`FutuQuoter.cpp:681-756`）；`processCancelMaintenance:1785-1789` 对已复用的 `_actions_buf`/`_zombie_codes_buf` 又各拷一份局部 vector；`StrategyCoordinator.cpp:1550` 仍锁外持 `getContract` 裸指针读非原子 `position`/`hedge_ratio`。 |
| C1-C9 | **1Hz UI 快照临时 vector 去分配**（P-10②） | 未做（会话自决保留）：`UftFutuMmStrategy.cpp:1450-1455` 仍 `getAllContractsSnapshot`+`codes`+`tags` 3 个临时 vector（1Hz 低频影响小，如实列未做）。 |
| C1-C10 | **`TraderEsunny` 合约映射定长缓存与 `write_log` 格式化前预判**（§7.3(2)d、§7.3(3).c2） | 网关目录允许改未做：① `orderInsert`/`quoteInsertImpl` 仍每笔多次 `toEsunnyCode` 大写 string 构造与 `getContractIdx`/`getExchangeOf` map 查找（`TraderEsunny.cpp:1543,1581,1773,1840`），无预填 `fullCode→{idx, ContractNo, exch}` 缓存；② `write_log`（`:25-33`）仍先 `fmtutil::format`（512B TLS 无界缓冲函数）再交 `handleTraderLog`，无基于 `WTSLogger::m_logLevel`（已导出可读）的级别预筛，root=info 下每条 debug 日志仍白付格式化 CPU（之前台账写「`write_log` 预筛经复核拒做」，如实列为网关侧有意未做项）。 |
| C1-C11 | **`PERF_TIMER` 宏 `__LINE__` 不展开**（`C3-07b`） | 未改（`PerformanceMonitor.h:561` 仍 `_timer_##__LINE__`，0 调用未爆雷的潜伏编译雷，原报告说清理死宏或两级宏均未做）。 |
| C1-C12 | **假 `ISignalCombiner` 扩展点**（§5.3） | 未改（`ISignalCombiner.h` 注释照教注册假扩展，`SignalAggregator.h:133` 仍只查 `has`，见 §2-15）。 |
| C1-C13 | **头依赖多余 include 清理**（§5.3 行 801） | 未清：`StrategyCoordinator.h:26` `RiskLiquidator.h`（0 引用）、`QuotePolicyChain.h:37` `ToxicFlowDetector.h`、`UftFutuMmStrategy.h:18` `SpreadArbitrageTypes.h`（0 类型使用）、`SpreadArbitrageManager.h:19-22` 4 个具体子策略头（可换轻量 `ISpreadStrategy.h`）均原样在。（`SpreadCalculator.h` 因内联析构需要完整类型不能盲删。） |
| C1-C14 | **`tickQueueSize/orderQueueSize` 假可配**（`§4.5-3` 746、§11 批 3） | 队列仍编译期模板常量 1024/256（`AsyncArbitrageExecutor.h:405,409`），`SpreadArbitrageManagerInit.cpp:107-123` 仍读配置并 INFO 打印用户配的数字，yaml 注释仍写「队列容量」无「不生效」标注，配非 1024/256 也不 WARN（会话自决保留模板常量可以，但「日志谎报生效」没消除）。 |
| C1-C15 | **`modules` 白名单静默吞死键与 `config_demo_prod` 残留**（`§4.5-3` 745） | `UftFutuMmStrategy.cpp:40` 仍 `audit.addWhitelistPrefix("modules")` 豁免，往 `config.yaml` 写 `params.modules.*` 仍不生效也不报 unknown（`CONFIG.md` 已补死键说明属部分缓解，但运行时静默无 WARN 未加）；本地 `dist/config.yaml:153-167` 谎称回退生效的注释与死块未删（C1-S7）。 |
| C1-C16 | **`HaltGate::_mode` 与 `HotLogGate` 开关/采样率 static 跨策略串扰**（`§4.5-2` 738-739） | 未做实例隔离（会话自决保留/部分保留）：`HaltGate.h:112` `_mode` 仍全局 static，`StrategyCoordinator.cpp:293` 未配 mode 时先继承上一策略写入的全局 mode（A 灰度配 mode 会改掉 B 或让 B 继承 A）；`HotLogGate` `_enabled`/`_sample_every` 仍 static，MA/EC 各自 `configure` 互相覆盖采样率（只把计数 TLS 化了）。`ui_bridges.json` 跨进程 `flock`、坏 JSON 不抹光其它 sid 条目、桥停止注销与周期自愈也均未做（`:1312-1319` 坏 JSON 仍重置只写自己；析构不注销；条目只在 `on_init` 写一次）。 |
| C1-C17 | **`maxDelta`/`maxPosition` 缓冲与边界交叉硬门**（§11 U1-5、CORE-13 关联） | 未做（需定阈值比例）：`max_delta == max_position` 连 WARN 都没有（`UftFutuMmStrategy.cpp:696-706` 只查 `>`）；热参 `crossCheckIssues` 中 `max_delta > maxPosition` 在 `executeLiveCommand` 只进 `ack.warnings` 不阻断（`FutuHotParamManager.cpp:951-956`），`applyLiveStateNow` 只 WARN（`:761`）。线上当前/曾用 `24/24` 软限==硬顶无缓冲。 |
| C1-C18 | **CMake 陈旧注释与 `INSTALL` 元数据**（§5.4-3b） | 未清：`WtFutuCore/CMakeLists.txt:16` 顶部注释仍写「使用 `-flto`」与 `:44`「移除 `-flto`」矛盾；`:130-135` `INSTALL` 仍 `DESTINATION lib`+头平铺与实际部署 `uft/` 脱节。 |
| C1-C19 | **KPI `PerformanceMonitor::reset()` 生产零调用 + 跨日日切仍在 `onSessionBegin`**（§11 U3.7/KPI、`§3.1` 635、附录 B-22） | ① `PerformanceMonitor::reset()` 实现齐全但生产 0 调用（`resetSession` 也没调）→ `max_p99`/episodes/在线 P² 均值是「开机累计」而非「当日累计」，靠每天两次 cron 重启掩盖；② 日切 `resetDaily/resetDailyPnl` 与 `_recovery_count`/`_order_error_count` 日切清零仍挂 `onSessionBegin`（生产每进程只在启动调一次），未按附录 B-22 在 `on_tick` 按交易日变化显式检测；③ `FutuRiskMonitor::resetSideBreaker()` 仍零调用（`SideFillBreaker` 窗口时间戳过期虽防永久误停，但跨日状态未显式日切清理）。若用户意图摆脱 08:40/20:40 cron 重启拐杖连续运行，这一根拐杖的账本/统计部分仍未拔掉（closeout 相位部分已可跨节恢复）。 |
| C1-C20 | **B+ 托管中 `staleness` 少量残余与双边报价关闭态隐患** | ① `StrategyCoordinator.cpp:1028` 报告点名的 1s `reconcile` 临时容器分配等见 C1-C8；② `useBilateralQuote=false` 关闭态下旧代码缺陷仍在（`FutuQuoter.cpp:330-337` 旧腿只标 pending 不真发 `stra_cancel`、同 localid 第二腿 `:269-274` 拒登）——当前开关关闭属 D 遵守裁定，但未来若要开启必须先修这两处。 |

### 4.3 架构重构债：全部未推进（允许改目录内，会话自决 `DEFERRED_REFACTOR` 非用户业务裁定）

按原报告原文明确列出、本轮选择不做的项（如实汇报「未落地」，并说明未做理由为避免行为修复与大搬移混杂）：

| 编号 | 原报告位置 | 当前实测状态 |
|---|---|---|
| `friend` 换壳与 `auto&` 别名直改 44 私有字段 | §4.1（679）、§11 U4（1309） | **未做**。生产 `friend class FutuModuleAssembler/FutuRuntimeOps` 仍在（`UftFutuMmStrategy.h:407-408`），两文件仍大量 `auto& _x = s._x` 直读写私有成员（`Assembler` 约 26 行别名声明，`RuntimeOps` 各函数成批 20+ 别名）。 |
| `ApplicationDeps` 超集 Service Locator、双字段别名、双 `RiskLiquidator` | §4.1（680） | **未做**。`ApplicationDeps.h:60-109` 仍超集按值整体拷贝，`ApplicationDeps.h:5-6` 注释仍写「按值切片拷贝」不实；`router/order_router`、`async_arb/arb_executor` 双别名靠手工同步（`async_arb` 在非 arb 分支 `:890,892` 条件赋值仍可能不同步）；`RiskLiquidator` 仍两份实例（`UftFutuMmStrategy.h:550` 与 `RiskCoordinator.h:94`）。 |
| 两套下单栈统一（MM 进 `OrderRouter`）与频控/撤单统计合一 | §4.2（684-686） | **结构未统一**。MM 仍由 `FutuQuoter` 直发 `stra_buy/sell` 不经 `OrderRouter` `RateCounter` 桶（但 MM 已有 RM `checkRateLimits` 前置门与 `recordOrders` 补记，closeout 也有 `recordCloseoutOrder`）；`OrderRouter` 分源 `_rate_counters` 与 `RM` `_order_times` 两套窗口/上限仍并存。 |
| 4 个巨石函数拆分 + `checkRisk` 段函数化 + `ContractRuntime`/`StrategyContext` | §4.2（687）、§11 批 3（1292-1293） | **全部未拆**。实测函数体行数：`assemble` **948 行**（比原报告 705 行更长）、`processQuoting` **315 行**、`processTick` **231 行**、`ArbExecutionBridge::onTick` **428 行**、`RiskCoordinator::checkRisk` **289 行**；`ContractRuntime`/`StrategyContext` 类不存在（只在 `processTick:815-834` 给 `tc` 缓存了 4 个组件指针减少重复哈希）。`checkRisk` 掉单已在台账勘误但仍未做。 |
| 七套交易/停报状态合并为单一状态机 | §4.3（689-708） | **未合并**（保留了 `RM` halt、`TS.phase/qphase`、closeout 子态、热参态、zombie 闩锁等多套并存，只修复了具体不同步/死分支点：`RiskResume` 路径 A、`RiskResume::apply` 先 `rm` 后 `ts`、`BLOCK_SIDE` 同步 `rm.blockLong/Short`、closeout `ASSESSING/EXECUTING` 状态转移已真实推 RM 消除死分支）。 |

---

## 5. 测试真实性与「假绿/弱断言」复核结果（测试组独立审查 + 主会话抽核）

### 5.1 总体真实性结论

- **不存在「自写玩具状态机替代生产类来测」的大面积造假**：6 个新测试文件 `test_fix_*.cpp` 共 157 个 `TEST` 全部直接实例化并调用 `WtFutuCore` 生产类（`StrategyCoordinator`/`CloseoutExecutor`/`CloseoutOrchestrator`/`FutuQuoter`/`OrderRouter`/`UnifiedOrderTracker`/`FutuHotParamManager`/`UftFutuMmStrategy`/`FutuRuntimeOps` 等），Mock 只在外部边界 `IUftStraCtx`/`ITraderSpi`/`IDstarTradeApi`；无 `#define private public`、无读 `.cpp` 源码字符串断言的假测试。
- 测试组独立实跑：6 个新文件 **157/157 PASS**；12 个被改测试 `.cpp` 合计 **86/87**（唯一失败即保留原断言的 `test_session.test_allday`）；全量 `TestUnits` **447/448**、`TestUnitsUft` **20/20**、`TestUnitsCore` **52/52**、网关 CTest **3/3**、Python **16/16** 与 **37/37**（4 个组各自独立跑过一致）。
- 既有测试断言删改：没有发现「把正确断言改成错误预期迎合 bug」的情况（`test_clamp_reduce_qty` 恒真 `min(x,|x|)` 删得对，重写后 4 例真 `RiskLiquidator`+真 `OrderRouter` 纯平仓断言有效；`test_theta_grid` 合成数据断言反而收紧；`test_session` 原 EXPECT 一字未改；`test_futu_config_contract` 用 CMake 宏注入编译源 config 目录合理）。
- **但「测试全绿」不能证明本轮修复全对**——下面列出的弱断言和门控外盲区正好解释了为什么 §0–§4 那么多逻辑缺陷在 157 个新测试全 PASS 的情况下照样存在。

### 5.2 本轮新增测试中的恒真/纯 `SUCCEED()`/弱断言清单（未清理）

| 位置 | 用例 | 问题 |
|---|---|---|
| `test_fix_hotparam_ui.cpp:966` | `HotFixUiBridge.WriterSkipsSnapshotAndEventsButReceivesControlAndParamFrames` | **恒真断言**：`EXPECT_EQ(popped[0].conn_id, popped[0].conn_id);` 自比较（同测其余断言有效，局部败笔）。 |
| `test_fix_runtime_lifecycle.cpp:777` | `W2SRuntimeLifecycle.ConfigAuditLargeArrayTruncationWarnOnly` | **恒真断言**：`EXPECT_GE(audit.unknownCount(), 0u)`（`size_t` 恒 ≥0）；且 `unknownCount` 统计的是 unknown 键，跟数组 >32 截断的 `WARN` 日志毫无关系，该例实际只验证了配置加载非空。 |
| `test_fix_runtime_lifecycle.cpp:2084–2104` | `W2SRuntimeLifecycle.LeadLagPushRunsWithZeroVolumeAndFiltersNonAnchor` | **整测只有 `SUCCEED()`**：没有任何行为断言，把 `handleLeadLagPush` 的 `volume=0` 兼容或非 anchor 过滤改坏它照样 PASS。 |
| `test_fix_runtime_lifecycle.cpp:1136–1175` | `W2SRuntimeLifecycle.CancelRejectLocksAndDelegatesToCoordinatorOnly` | **测名不副实**：coordinator 未 `wireDeps`、未种入 `pending_cancel` 单，只断言错误数不变/不死锁——**把 `on_cancel_reject` 函数体置空也照样 PASS**。 |
| `test_fix_coordinator_guards.cpp:997` | `W2C_CANCEL_MAINT.ZombieHaltReleasedDuringHaltAndRouterEscalationRuns` | 唯一断言 `stra_cancel_all` 实参的用例传了两段码 `SHFE.ao2609`，旧 `stdCodeToFullCode` 对两段码原样返回，**改回旧转换代码本测试仍 PASS**（应用三段下单原码 `INE.ec.ec2607` 才能防回归）。 |
| `test_fix_closeout_risk.cpp:1165,747-762,1295-1297` | `IrreversibleForceFlatConverges...`、`OrchestratorTickAndTimer...`、`MirrorBasisPrecloseZero...` | 局部弱断言：`:1165` 用 `count>0 ? 5.0 : 0.0` 假扮手数；`:747` 只断言发了单不断言后续收敛；`:1297` 注释称「之后真实可逆 halt 证不烧预算」实际从未发生 halt，只断言未 halt 时 `checkAndRecover()==false`（恒 false，与预算无关）。 |
| `test_futu_closeout_state.cpp:111,120-131` | `FailedRetriesAreBoundedAndTimed` | 改注入 fake steady clock 时**漏同步改前一条负边界断言**（`:111` 传入 `fail_time+interval-1` 但内部忽略该参数而 fake clock 还停在 `fail_time`）与 `rm2` 未注入 fake clock → 边界/退避断言判别力被削弱（不是故意改错，是改漏）。 |
| `test_clamp_reduce_qty.cpp` | 2 个 `taker_reduce_*` 用例 | 仍在测试内本地用 `floor(|pos|-max_pos*util)` 算 qty 再喂给 `clampReduceQty` 断言（半恒真模式残留；真正 `checkTakerReduce` 由另一新测试覆盖）。 |

### 5.3 既有/测试工程遗留未落地项

- **全量 448 个「通过」中有 4 个不验证功能的通过席**：3 个**零断言纯计时 benchmark 既有测试**（`test_fastestmap.test_perform`、`test_kvcache.test_perform` 写 `scperform.dat`、`test_utils.copy_str`）原样保留计 PASS；再加新增的那 1 个纯 `SUCCEED()` 用例，共 4 席。
- `test_theta_grid` 的 `PathCleanup` 在函数**末尾**才构造（`:316`），中途 `ASSERT_*` 失败早退不会清理临时 CSV 目录，且写 cwd `./generated/outputs`（跑测试 cwd 需隔离）。
- 多个既有测试向 cwd 写固定文件名（`scperform.dat`、`kvcache_*.dat`、`simplecache.dat`、`testdb/` 等）——直接在仓库根跑 `TestUnits` 会污染仓库目录（本次均在 `/tmp` 隔离 cwd 运行）。
- `TestUnits` 因 `test_allday` 保留正确断言，全量 rc 恒为 1：门禁若只看退出码会误失败；若只凭「老失败」口头豁免而不核对精确失败用例列表，则新引入真失败会被混进老失败里忽略（破窗风险仍在）。
- `src/TestUnits` 的 Windows `TestUnits.vcxproj`/`.filters` 未同步新文件/拆分目标（Linux CMake GLOB 自动收编所以 Linux 无影响）。

---

## 6. 附录 B「不要误改清单（25 条）」合规性核对

用户关心「落地是否正确」，同样包括「有没有误改不该改的正常机制」。逐条核对结果：

| 附录 B 条目 | 核对结果 |
|---|---|
| #1 发单买卖方向 `is_buy=(isLong==isOpen)` 与 `convert_trades.py` CLOSE 取反 | **遵守且修对**：策略 `is_buy` 极性未动；`convert_trades.py:206` 开平统一 `direct==0?"LONG":"SHORT"`，删掉了 CLOSE 分支多余取反。 |
| #2 `MonitorBridge` CSV 方向 `isLong?"LONG":"SHORT"` | **遵守**：持仓域方向未动，只修了 `trade_time` 14 位（`FutuRuntimeOps.cpp:42-53`）。 |
| #3 多策略本地账 `is_my_order`/`on_position` 隔离裁定 | **遵守**：持仓匹配与 `is_my_order` 过滤零改动，未打开全账户成交入账。 |
| #4 无 `on_trade`+`on_position` 双加 | **未破坏**：`FutuPortfolio::onTradeFill` 只累加 `day_cashflow` 不加 `position`，`setShadowFromEngine` 仍绝对覆盖。 |
| #5 同进程 `g_uiRegMtx` 保护 `ui_bridges.json` | **未破坏**（跨进程 `flock` 未加已另列 C1-C16）。 |
| #6 arb 线程 `waitMode:event` 不是自旋元凶 | **遵守**：未拆事件驱动等待；只改了 `pushTick` `_waiting` 才 `notify_one`（有 ≤5ms `wait_for` 兜底不丢唤醒）与 `disable` 后监控保留。 |
| #7 `SeqLock`/Vyukov 环 POD `static_assert` | **未破坏**（POD `static_assert` 保留）。 |
| #8 `_cb_mtx` 与 `orderApiMutex` 锁序单向 | **未破坏**：`FutuQuoter` 批级 `orderApiMutex`（递归锁可重入）在 `_cb_mtx` 内使用，未见反向锁序环。 |
| #9/#10/#11 vtable/`sizeof(TraderAdapter)`/线上 5 件套自洽背景 | **遵守**：框架 `UftStrategyDefs.h`/`ITraderApi.h`/`TraderAdapter` 0 改动，未误判线上当前在 ABI 错位运行。 |
| #12 策略层不解析柜台错误码/文本 | **严格遵守**：新增代码中 `ErrCode`/`20018`/`85002` 等仅 1 行「绝不解析」注释，分支全用回调布尔、`localid` 与框架枚举 `WTSCancelRejectType`。 |
| #13 不用 `pre_settle` 顶替 `pre_close` | **严格遵守**：新增 `pre_settle(` 调用 0，且 `preclose=0` 镜像只诊断不数值熔断。 |
| #14 VPIN 修好前不直接按 `0.60` 硬停 | **遵守**：默认 `vpinShadowOnly=true` 观测不硬停（副作用是连带关综合分硬停已在 §1 CORE-06 如实注明）。 |
| #15 不在框架伪造 `on_entrust(true)`、策略按真实 `on_order` 首回报设计 | **遵守**：框架未动；首 ack 与清计数移到 `onOrderEvent` 首 MM 回报并去重。 |
| #16 `ORDER_TO_ACK` 用 `CLOCK_MONOTONIC` 不减 `_exchange_time_ms` | **遵守**：用 `place_steady_ns`/`steadyNowNs` 单调差（`t2q` 自身时钟漏改已另列 §2-9）。 |
| #17 不用 `nth_element` 破坏插值，用复用 scratch+同拍共享 | **遵守**：`calculateStats` 保留 `std::sort` 精确插值，做了 `_stats_scratch` 预 reserve 复用、`<100` 预检和 `_win_seq` 同拍缓存（`FutuPerfWindow` 测试全过）。 |
| #18 不盲目全局 `-fvisibility=hidden` / `-fno-semantic-interposition` | **遵守且未用危险版本脚本**：`CMakeLists` 无这些 flag；实测 `.so` 动态符号 `WTSLogger::m_logLevel`、`m_rootLogger`、`spdlog s_instance`（`STB_GNU_UNIQUE`）均正常导出，单例未分裂。**注**：附录 B-18 括号里建议「用精确 `futu` 前缀链接版本脚本」，我们有意否决（见 #18 说明）——实测 `TestUnits` 直接动态链接 `.so` 的 `futu::*` 类/函数，通配 `local: _ZN4futu*` 会把它们全部本地化打断测试链接，故未加版本脚本。这个否决理由成立（比报告括号内建议更安全）。 |
| #19 不删 `markToMarket` 写 mid、不与 `onTick` 写 `last` 合并 | **严格遵守**：`FutuPortfolio` 去嵌套锁 `...Locked` 逐行 diff 核对写顺序 `写 mid→算 PnL→smoothUpdateHedgeRatio 读 mid→写 last→算 PnL` 完全不变（但 `last_price` 单字段双源混写的历史设计债仍在，另列 §3-8）。 |
| #20 不只修 `_active_indices_buf` 忘重编测试/忽略跨合约 STALE | **遵守**：删成员直扫 `_active_by_code` 校验 `order.code==code` 与 `isMMOrder()`；`.so` 与测试二进制均在 Linux 原生 fs 零缓存全量重编后跑测试。 |
| #21 不夸大锁板单边盘口撤单断言 | 现状单边盘口确实仍不撤存量单（代码注释自承），我们台账在 §6.4 也标了未完全统一撤存量（B 类诚实披露，未谎称锁板撤单已修）。 |
| #22 不写新依赖每日 `on_session_begin`/`on_session_end` 重置的逻辑 | **部分遵守、部分未达**：closeout 跨节恢复/flush 已改由 `on_tick` section 窗口与 timer 驱动（不依赖 `on_session_begin`），arb 启停恢复也改到 `onSessionBegin`/下一 section 路径；但**日切 `resetDaily`/`resetDailyPnl` 与 `PerformanceMonitor::reset()` 仍未按交易日变化在 `on_tick` 显式检测**，日切预算重置仍依赖 `onSessionBegin`（cron 重启兜底）——原报告拐杖 1 未彻底拔除（已列 C1-C19）。 |
| #23 `actpolicy` 平昨/平今顺序有意配置、强平改显式只平接口 | **遵守且修对**：未动 `actpolicy` 配置，强平/减仓/closeout 改走 `submitExitLong/Short`（`WOT_CLOSE`/`WOT_CLOSETODAY`），非 `bForceClose` 净额接口。 |
| #24 原报告称 `srand` 在 `HftMocker` 不是 UFT 主撮合、不要当 UFT 不可复现解释 | **复核后判定：报告第 24 条与正文 547 行在链接事实上有误，我们的纠正成立（已铁证）**：`src/WtBtCore/UftMocker.cpp:34` 只有 `extern std::vector<uint32_t> splitVolume(uint32_t vol);` 声明（全 `WtBtCore` 无 `UftMocker.cpp` 内定义），`:982` `procOrder` 撮合拆量调用 `splitVolume((uint32_t)maxQty)`，链接到的唯一实体就是 `src/WtBtCore/HftMocker.cpp:42` 的 `splitVolume(uint32_t)`——其内部第 59 行**确实每次执行 `srand((uint32_t)time(NULL))`**。同时我们也没有把它当成唯一解释：mocker FAK/回调引用等框架失真（C2）与策略墙钟/timer（已修）都如实并列说明。 |
| #25 `ConfigAudit` unknown=0 不等于键生效 | **遵守并印证**：报告指出的 `tickQueueSize` 安慰剂、`modules` 白名单、`contract_max_delta` 启动覆盖（已修）、腿码只判非空（部分修）中，`tickQueueSize` 与 `modules` 仍未解决（C1-C14/C15）。 |

---

## 7. 未落地清单 B：因用户边界（非交易网关框架禁改、持仓匹配裁定）或外部原因未做（C2）

这些项目**符合本轮用户指令边界未动**（不算违规漏修，但客观上报告指出的源头问题在系统中仍存在，策略侧已做的纵深防御在括号内注明）：

| 类别 | 未落地源头问题（位置） | 边界原因与策略侧已做补偿 |
|---|---|---|
| `UftStraContext` 并发容器/注册/membin/mannual（D1-01、D1-04 C++ 侧、F-2/F-6） | `_order_ids`/`_order_codes`/`_details` 锁外读写、先发 buy 后 `registerOrder`、`_order_codes` 只进不出、membin 无容量检查无 guard page、`_size` 不钳制先 `memset`、4 个 `mannual` C++ bug（`UftStraContext.cpp`） | `src/WtUftCore` 禁改 + 持仓/membin 匹配裁定不动。策略侧收敛了 arb 发单与 EMERGENCY 进 `_cb_mtx`；mannual 脚本防线只做了半截（存在性校验/消费条件文案/membin 水位巡检未做已列 §4.1 C1-S2/§3-9）。 |
| `TraderAdapter`（UFT）契约失真（CORE-03/07/08/11 框架侧、D1-05c、D1-06b、D1-07b、D1-10、F-3） | `on_entrust` 恒 `false`；`isError` 拒单伪装 `WOS_Canceled` 再发 `on_order(isCanceled=true)` 双回调；`undone` 的 S0 不同步回滚/S2 双扣/`dupNotify` 全合约聚合 `_undone_qty==0` 误判；`doEntrust` 返回 `UINT_MAX` 装入 vector；`getContract` 裸码 `npos`；`on_tick` 引擎浮盈不判 `tick->price()>0`；`AS_*` 严格顺序状态机与 `onRspPosition` 缺席旧 key；`riskmon` 限速全注释；`doQuoteEntrust` 锁不齐/Z1 死分支 | 全在 `src/WtUftCore` 禁改（0 diff）。策略侧已做：`isValidLocalId`、拒伴生 FIFO 容错、首 `on_order` ack 指标与清计数、`on_cancel_reject` 覆写防御、拒裸码、`ArbBridge` 去 `undone`、`preclose=0` 不数值熔断等。 |
| `UftMocker` 回测器失真（CORE-14(a)、F-8） | FAK/FOK 全变 GFD（不读 `flag`）；`posprofit/closeprofit` 未 override 恒 0；`handle_init` `on_channel_ready` 先于 `on_session_begin` 且只 1 次；`on_entrust` 只发 `true`（错单走 `on_order`）；`stra_get_undone` 优先级 bug；`on_session_begin` 仅 `frozen!=0` 滚今昨、`postTask` 只在 `on_tick` 执行；`procOrder` 持 `OrderInfo&` 跨回调 UAF 风险；每 tick 假 `on_order(false)`；`stra_cancel` 未知 id 也 true；`stra_cancel_all` 空串不全撤返回恒空；CSV 列数不齐；`splitVolume` `srand(time(NULL))` | 全在 `src/WtBtCore` 禁改（0 diff）。策略侧已做 RTTI `isBacktest`、热参 `_bt` 隔离、禁 timer、`_pos_restore_pending` 回测自清、`raw_code` 订阅/下单原串、`stra_cancel_all` 原码、去 `undone`；**但回测日亏（`pre_close=0`）与拒单阈值熔断仍测不出**（见 §1 CORE-14）。 |
| 行情与框架时间/日志/崩溃基础设施（CORE-06、F-1、F-4 部分、F-7、F-8、§7.2/7.3 C2） | `ParserEsunny` 不填 `quote.volume`、两次 `StrUtil::split`、detached `DoSubscribeMD` 60s 析构 UAF、不主动补订阅、白名单无 WARN、`WPE_Close` 未处理；`TimeUtils` `localtime` 非 `_r` 与 TLS timespec；`WTSLogger` 全局 `spdlog::get` 锁/root 双写/`block` 队列/`shared_ptr` RMW；`fmtlib.h` 512B TLS 无界 `fmt::format_to`；`SignalHook` 返回 faulting PC 假死；`WTSSessionInfo` 午夜 `2400/0` bug（`test_allday`）；`ShareManager` 空转 watcher | 在 `ParserEsunny`、`Share`、`WTSTools`、`WTSUtils`、`Includes`、`WtUftCore` 禁改目录（0 diff）。线上侧批次 0 已通过配置实际消除 `ShareManager` watcher（去 `share_domain`）、`logcfg` 改 `info` 去 `console_sink`、`TZ=CST-8`（代码框架本身未改）；`test_allday` 框架 bug 保留红标 `KNOWN-FRAMEWORK-BUG`。 |
| 框架 vtable 插槽、`Runner`/`StrategyMgr` 生命周期与 `EventNotifier`（CORE-04、D1-03d、§4.4-3 框架侧、F-5） | `UftStrategyDefs.h` `on_cancel_reject` 中插（非末尾）；`WtUftRunner` 忽略 `init` 返回、成员逆序析构先 delete 策略后停源、`UftStrategyMgr` 同 id 覆盖 delete 而 ctx `_strategy` 裸指针不清；`EventNotifier` worker 每次只 `run_one` 约 450–500/s 且 2ms 空转、MQ `retain/release` 不配平 | 在 `Includes`、`WtUftRunner`、`WtUftCore` 禁改。策略侧做了 `_shutting_down` 早退、成员逆序声明正确、析构锁外停线程、`on_init` fail-closed；**但挡同 id 的脚本预检未做（C1-S1）**；策略风险告警已改走 `FutuUiBridge` 桥事件不再依赖 `EventNotifier` MQ 给消费者（但 `broadcastAlert` 仍同时发一份 nanomsg，MQ 保留）。 |
| 闭源易盛 SDK 与云硬件/网络/服务器凭证（F-9、§7.3(2).c、§10-D） | `libdstartradeapi.so` 每次发撤 32KB 栈 `memset`、`send` EAGAIN 零退避死循环、无 `MSG_NOSIGNAL`、`SO_SNDBUF` 32KB；云主机仅 **1 物理核（2 超线程）** 且 TSC 非 invariant；SSH 密码已进 git/GitHub 历史未在服务器轮换、`sshd` 未改仅密钥；公网 `:8080` 裸 HTTP 无 HTTPS/隧道 | 闭源二进制（需向易盛提工单）、云规格、网络与安全组、服务器凭证均非本仓代码可改/需用户拍板执行。网关侧 `TraderEsunny` 已修 `SetRunMode` 默认 `NON_FULL_LOAD` + `SetCpuId(-1)`（**源码已修但线上网关库未部署，线上 CPU0 仍 ~99% 自旋**）。 |

---

## 8. 有意不改 / 用户裁定保留 / 报告建议被否决或纠偏 / 待用户拍板项（D）

1. **用户硬边界严格保留（D）**：持仓匹配四项（启动清旧挂单、停机撤单、`POSITION-DRIFT`、账户平仓封顶）与 `is_my_order`/`on_position`/`position.membin` 匹配口径不动（文档中虚构 `POSITION-DRIFT` 的误述已修正）；脚本不加「柜台净仓==membin」硬闸（有测试守护）；不拆 `_cb_mtx`；BOD 持仓与 `day_cashflow` 磁盘 JSON 持久化未做（保守避持仓落盘边界——**客观残余风险：同日盘中重启仍重锚 `pos_bod=当前仓` 且清 `day_cashflow`，洗掉早盘已平仓盈亏**，需用户单独裁定是否开持久化豁免）。`HaltGate` 维持 `legacy` 未切 `union/bits`（用户裁定；且影子采样在 `perf_on` 内没真跑，维持 `legacy` 完全正确）。
2. **报告建议被安全/技术理由否决或纠偏（D，理由经复核成立）**：
   - `local: _ZN4futu*` 版本脚本 → 否决（断 `TestUnits` 链接 `futu::*`，保持默认 visibility 单例未分裂）；
   - `preclose=0` 字面「固定保守 REVERSIBLE 停报直到基准恢复」→ 按用户裁定改为**镜像 `daily_pnl` 仅诊断不数值停报**（已实现并测试验证）；
   - B4-10 压缩末次 ack 宽限/压成 ~7s → 否决，保留原 15s SLA 只修注释；
   - VPIN 修复后直接按 `0.60` 硬停 → 否决，默认 shadow 观测；
   - 打开原生 `stra_quote` 双边报价（§7.4） → 遵守报告自身安全警告保持 `useBilateralQuote:false`（关闭态旧代码缺陷留档勿盲开）；
   - `IC` 的 `wcfg.ic_window` 用 yaml `rollingWindow=500` 覆盖编译默认 2000 → 保留默认 2000 以保 P-5 `memcmp` 逐比特等价（改窗口会变 IC 数值，合理 D）；
   - `t2q_p99` 保留精确插值 `std::sort` 而非换 P² 分位 → 遵守附录 B-17 与 P-10 安全等价方案（外围 malloc/重复排序已优化，D）。
3. **参数/模型/架构风格权衡保留（D）**：
   - `k_cap` 与 `sm²` 耦合（19.23 用户批准公式）、`skew_price` 再乘 `sm`（注释明写用户确认不解耦）、L0/L1 义务层量不做库存衰减、`force_*` 清 flexible/scout、L1 价格硬保护不吃对手价、报价挂外侧 maker 风格、B+ 两段 RTT 不启用最小驻留门、同 epoll 对腿滞后一拍不加额外年龄门 —— 报告自身标注「参数与模型风格权衡不擅定参数」或设计选择，未改合理。注：`§6.2` 义务层在 `block_add_long`/`long_delta_util>=1` 时 `bid` 义务量仍为 `base_qty` 是代码注释明示的既有设计选择，建议用户知悉交易所义务口径与多仓敞口关系。
   - `s_observe_enhancer` static false 开关（12-05 已有「保留增强器、独立裁决」裁定）与约 30 个零调用 getter / test-only 方法（避免盲删破坏测试/外部编译）保留。
   - `EventDispatcher` 空监听脚手架（`dispatch` 本身空 vector 判断很快）保留。
   - `maxDelta==maxPosition` 缓冲比（C1-C17）若要加硬门需先定比例（影响 `24/24` 存量配置兼容性），列待拍板而非擅定。
4. **待用户拍板或窗口执行的线上配置/参数/运维项（D/C2）**（本轮未擅动线上）：
   - **新代码、新脚本、新 UI 均未部署到线上**，本地 HEAD 仍为 `21e5b996` 未 commit（git index 0 暂存）；
   - EC `base_qty` 线上仍 `10`（是否热调 `1`/`2`）；
   - 线上 `maxConsecutiveSameSide` 全为 `5`（若部署手数化代码须先改配置阈值到合理手数量级，否则触发 §0.2-1 灾难性误停）；
   - 线上 EC `maxDailyLoss` 仍 `-50000`（报告曾建议 `-20000`）；
   - `monitor.enabled` 仍开（待确认 `stradata`/`trades.csv` 无外部离线消费方后再关；另未提供「只写 `stradata` 不写 `trades.csv`」单独开关）；
   - 四腿 ±1 残仓（MA701 -1/MA705 +1/EC2701 +1/EC2612 -1，批次 0 后状态未再核柜台变动，以用户决策为准）是否平 0；
   - 线上 crontab 未改：多余每分钟无参 `convert_trades.py`（新版无参已转 active 写独立 CSV 危害小，但仍是多余调用）、两条带第 2 参数 `trades.csv` 的每分钟覆盖任务、`channel_watchdog` 星期 `1-5`（漏周日夜盘）、`reconcile_journals` 定时参数；
   - 35GB `Logs/`（含 29GB `Runner_2026-08-25.log`）无 logrotate/清理 cron（报告 §0.3 背景风险，未授权删线上日志）；
   - SSH 密码轮换+仅密钥登录、公网 HTTPS/隧道、云主机升 ≥2（建议 4）物理核、向易盛提闭源 SDK 工单。

---

## 9. 线上实盘只读实测现状（`2026-12-24 11:41–11:50` 取证，只读未干预）

1. **进程与二进制**：08:40:03 cron 正常重启了新实例 `WtUftRunner`（PID **`2526818`**，非批次 0 的 `2285156`），跑的仍是**原旧 `.so`**（`libWtUftCore.so` md5 `d19fb19c...` 之前核对一致，`uft/libWtFutuCore.so` 与 `traders/libTraderEsunny.so` 未更换）。
2. **旧代码问题在线上今天继续发生（非新代码 bug）**：
   - 今天 `Runner_2026-12-24.log` 中 **`ERROR-PAUSED` 已出现 148 次、`Quoting auto-resumed` 127 次** → `CORE-03` 错误退避循环在旧库上仍在发作；
   - 日志 `level: info`（批次 0 已生效）下 `11:29:50`/`11:29:55` `[SECTION_BREAK]` 正常触发，11:29:55 后至午休无新日志行。
3. **批次 0 `logcfg=info` 与旧看门狗交互已造成真实误报**：
   - 今天 `Runner_2026-12-24.log` 中 **`[QUOTE]` 计数 = 0**（`SpreadOptimizer` `[QUOTE]` 为 `debug` 级）；
   - 线上旧 `dist/monitor/channel_watchdog.sh` 已产生 **5 条**本地告警日志：
     `09:12:01 / 09:42:02 / 10:12:01 / 10:42:01 / 11:12:02 WD-MD-DOWN no quote heartbeat since 2026.12.23 14:57:59, all contracts silent`（30min 去重周期）。**13:30 下午盘开始若无人处理，会继续每 30min 误报**（是否推上 FutuConsole 取决于线上旧脚本 `alert()` 是否 POST——本地 `channel_watchdog.log` 已确定记录）。
   - 线上旧 `reconcile_journals.py` 今天 01:10 cron 仍在 `Logs/reconcile.log` 写 `RECONCILE td=20261117 status=MISMATCH ...`（硬编码 `ao` + `[trader_ctp]` 老错报）。
   - 线上 crontab 实测仍是：`*/2 * * * 1-5` 跑 `channel_watchdog.sh`、每分钟 3 次 `convert_trades.py`（其中两条显式传 `.../trades.csv` 第二参数直接覆盖 `trades.csv`）、每天 15:10/01:10 `reconcile_journals.py`。
   - **可安全做的线上止血选项（需用户明确同意才动）**：仅更新线上 `dist/monitor/channel_watchdog.sh` 的 `MD-DOWN` 心跳判定（改用 info 下持续输出的 `[BILATERAL_STATS]` 日志新鲜度或桥 `md_age_ms`）**不需要重启交易 Runner、不触碰交易会话**（它只是 cron 每 2min 调起的独立 shell 脚本，与 Runner 进程无交易连接）；同步新版 `wt_restart.sh`/`reconcile_journals.py`/`convert_trades.py` 文件本身也不重启交易进程，只有 crontab 编辑才改调度。是否允许在窗口外做这类「只换运维脚本文件、不重启交易 Runner」的止血，等你拍板。

---

## 10. 建议的修复优先级（供你拍板下一批做什么，本轮未执行代码修复）

- **P0（上线前必修的正确性 Bug，且都是小范围代码/脚本改动，非大重构）**：
  1. `SideFillBreaker`：补 `limit<=0` 禁用守卫、接独立手数阈值配置键并同步样例/文档单位、暂停 WARN 加节流；线上阈值迁移需你确认数值。
  2. 撤单/补挂不变量收口：`onOrderEvent` 撤成补挂改查 `is_tracked_mm` 且排除策略主动撤（给策略主动撤/pause_quoting 撤加有界 id 标记集），`requoteAfterFill` 补查合约 `pause_quoting`/保护链门，消除 `pause_quoting` 撤挂振荡。
  3. 撤单维护 3 断链修复：timer 改走 `StrategyCoordinator::onCloseoutTimer`（接通断供 `processCancelMaintenance`）；`onChannelReady` 去掉无条件 `clearZombieHalts` 改按存活 zombie `retainZombieHalts`；`CloseoutExecutor` DRAIN 启用 `PENDING_CANCEL_GRACE` 且 `OrderRouter` 宽限内部统一 steady 时钟不依赖外部传参非 0。
  4. Closeout 与早退硬闸：`handleCompletedState` 改「处于有效交易 section 且 `!isTradingHalted`」判复位（去掉 15min 窄窗口同拍死锁），给 `FAILED` 跨 section 善后重试/残仓已平复位路径；把 halt 硬闸监控与 IRREVERSIBLE 收敛驱动放到早退前公共段，并把 `RiskCoordinator.cpp:238` 的 `isCloseoutActiveForMmPause` 早退移到 `_monitorHardGatesWhileHalted` 之后。
  5. 风控状态与配置读取一致：`coordBool` 换 `FutuConfig::readBool`（并消除 `useMarketMaking` 双份字段覆盖）、`readDouble` 换 `FutuConfig::readDouble`；R8-a `ERROR` 记录来源原因、与拒单 `ERROR` 退避解耦不污染 `_order_error_count`，`TradingState` 增加 `ERROR` 不被 `MARKET/TOXICITY` 直接覆盖的保护。
  6. 看门狗/对账止血：`channel_watchdog.sh` `MD-DOWN` 弃用 debug `[QUOTE]` 改桥 `md_age_ms` 逐合约或 `[BILATERAL_STATS]` 新鲜度；`alert()` 去重 key 带 sid/code；Esunny `Login succeed` 后超时未到 `Trading channel ready` 探针；`wt_restart.sh` 比最后成功/失败行位置、24s 未决发告警；补脚本策略 `id` 唯一+归一合约冲突预检。
- **P1（高性价比几行级修复与「假防线」补齐）**：`ToxicFlowDetector` 加锁与锁内快照；`_soft_warn` 合并一次计算修告警失声；`bilateral_stats` 最小移出 `t2q`+`mkdir` 缓存（或异步线程）；`t2q` 时钟换 `steadyNowNs`；`halt_shadow` 去掉 `perf_on` 门（保持 `legacy`）；`OrderRouter` `windowMs=0` 拒绝与 RM 滑窗实盘用单调时钟；撤单尝试（含 `ok=false`）计请求与统一记 `_order_times` 防 `RiskLiquidator` 漏记；`blockLong/blockShort` 幂等与告警通道轻节流；热参 `arb leg` 归一改为改写 `pnode` 字符串后走单一 loader；`_per_contract_quotes` 移到 `ci.code` 定稿后建键；`validate_mannual.py` 拒含点码/未知合约非零退出+文案改准 `_tradingday != tradingday`；`hotparam_cli.py` `--port` 模式用 `actual_sid` 反查 `stateDir`/`controlToken`；`start_ui.sh` 端口反查 PID + `/api` 健康检查；`recheck` 点出的新增测试 8 处弱断言/恒真断言补成真断言与 CI `nm` 自动检查。
- **P2（需你拍板口径/单独窗口或专项立项）**：回测 `pre_close=0` 下用策略自身 `day_cashflow`+成本簿估值算 `daily_pnl`（使回测日亏风控真正可测，须单独设计回测口径不碰实盘 `preclose=0` 裁定）；日切改 `on_tick` 按 `tdate` 显式重置 `daily_pnl`/`PerformanceMonitor`；脚本 `id` 预检之外补 membin 80% 容量巡检；`build_futu_release.sh` 补 `FUTU_FRAMEWORK_REF`、真实 vtable/`sizeof` 探针与 `maps` 核对；BOD/`day_cashflow` 或纯 `peak_pnl` 落盘边界裁定；TSAN 全量验证与隔离基线零数值 `cmp`；巨石函数/`friend`/状态机合一等大重构单独立项（不建议与上述 bug 修复混批）。
