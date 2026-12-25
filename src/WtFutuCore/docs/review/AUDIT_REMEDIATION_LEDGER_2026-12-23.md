# 五维审计报告逐项复核与修复落地台账（2026-12-23）

> **✅ 2026-12-24 二次复核后 P0 批次落地回填（最新状态优先读此块）**：
> 用户批准「1+2 都做」（①看门狗止血并上线单脚本、不重启 Runner；②本地修复二次复核 P0 清单、零缓存全量验收，不部署新 `.so` 不 commit）。本批**已完成全部 7 项 P0 计划内代码/测试落地**，而下方原台账与上午勘误中被推翻 `FIXED` 的其余非本批 P0 项仍维持原「未做/部分」结论（完整清单见复核报告与 `src/WtFutuCore/AGENTS.md` 文末《已完成记录（2026-12-24 二次复核后…）》第 4 节）。本块若与原台账旧描述冲突，以本块和复核报告 + 本批完成记录为准。
>
> **本批真正闭环的二次复核推翻项（均经零缓存全量构建与测试实证）**：
> - **勘误 1 `ToxicFlowDetector` 锁保护 → FIXED**：`_lock` 覆盖 `updateMarketAlpha`/`analyze`/分数读取及 `_predictive` 其它直访方法，锁内 `updateCache` 拷局部返回。
> - **勘误 2 `PENDING_CANCEL_GRACE` 未生效 → FIXED**：`OrderRouter::getActiveCountBySource` 恒用内部 `clockNowMsLocked()` 与 `pending_cancel_ts` 同域比较，`now_ms=0`（`CloseoutExecutor` DRAIN 实参）默认启用 2000ms 宽限；配套旧测试断言更新并加默认 0 参生效测试。
> - **勘误 3 timer 断供撤单维护断链 → FIXED**：`FutuRuntimeOps::onCloseoutTimer` 委托 `_coordinator->onCloseoutTimer`，断供 timer 真实推进 `processCancelMaintenance`；`onChannelReady` 改 `retainZombieHalts` 保留存活 zombie 闩锁。
> - **勘误 5（撤成补挂部分）→ FIXED**：补挂限定 `is_tracked_mm && !is_reject_companion && !is_self_cancel`（`FutuQuoter` 4096 自撤集+拒单双集合），`_pause_quoting_codes` 拦 `requoteAfterFill` 防振荡，`canQuoteForCode`/`requoteAfterFill` 补 `isZombieHalted`（`_toxic_resume_time` 全局单值非本批 P0，仍未做）。
> - **勘误 6 `recordCancelRequest` 半记与冻结时钟 → FIXED**：所有 `stra_cancel`（含同步 false）与 `stra_cancel_all` 请求后计数；RM 频控滑窗改 `rateWindowNowMs()`（实盘 `steadyNowMs`、回测 `_current_time`、测试 `_clock_fn` 优先）+ 环容量 2047 上限防御。**教训**：一度直接改真实 steady 导致回测 replay 滑窗整场不 prune 只剩 5 笔成交，被回测 A/B 当场抓获并修正（见下）。
> - **勘误 7 中 `t2q` 子项 → FIXED**：`t2q` 改 `steadyNowNs` 并加 RAII 早退结窗/KPI（`atomic_flag` TTAS/PLT 等 C1 项未做）；`halt_shadow` 仍在 `perf_on` 内**未做**（保持原勘误结论）。
> - **勘误 8 `C3-01` 配置读取 → FIXED（部分范围内）**：`coordBool` 统一 `FutuConfig::readBool` + MM/arb 开关取 `coord_cfg` 单源 + 空 quoter fail-closed；`readDouble` 统一 `FutuConfig::readDouble`（`ISignalCombiner` 未做，维持原勘误）。
> - **勘误 9 `SideFillBreaker` 部分 → FIXED（策略与样例代码侧）**：`limit<=0`/`pause_ms==0` 禁用兑现、独立手数键 `sideBreakerMaxWindowQty` 接线 loader/RM、日志改手数、仓内样例 `20` 手；**线上配置与参数未动**（线上仍为 `5`，上线前需拍板手数阈值）。`CORE-14` 回测 `preclose=0` `daily_pnl` 自算**未做（未获单独批准）**。
> - **其它本批新增落地 P0**：`TradingState` `errorOrigin`（`ORDER_REJECT`/`ORDER_RATE`）与 `ERROR` 防 `TOXICITY/MARKET` 抢占、R8-a `ORDER_RATE` 不污染 `order_error_count` 且滑窗恢复自回 `NORMAL`；Closeout `COMPLETED` 去 15min 窗口跨有效 section 复位（不误杀次日触发）、`FAILED` 跨节有界善后、`monitorHardGatesAnyState` 接通全部早退硬闸；`_soft_warn` 单拍一次计算恢复首拍告警；`blockLong/Short` 幂等+sink 非白名单 1s 节流白名单；`window_ms=0` 限速桶防清零；arb leg 解析前归一走单一 `loadConfigVariant`（不丢 `maxPosition=10`/`statistical` 默认与 zscore cache，`loadConfig` 补 `release`）；`_per_contract_quotes` 定稿后建键；`check_strategy_uniqueness.py` 策略 `id` 唯一/归一合约冲突预检接入 `wt_restart.sh`/`wt_runner_start.sh`/`sync_ops_scripts.sh`；承诺的全部弱断言/假绿测试修真并新增 `test_p0_assembler_guards.cpp`/`test_p0_risk_guards.cpp`/`test_p0_coordinator_runtime.cpp`。
>
> **本批实测验收数字**（Linux 原生 ext4 全新零缓存 `/root/audit_p0_final` Release 全量构建，`verified_sync.py` 全树 sha256 校验）：
> - 构建 8 个目标 `rc=0`；`TestUnits` **479 跑 / 478 过 / 唯一失败 `test_session.test_allday`（0 意外失败）**；`TestUnitsUft` **20/20**；`TestUnitsCore` **52/52**；`nm -D TestUnits` `TraderAdapter` 符号 **0**；网关 CTest **3/3**；UI Python **16/16 OK**；ops Python **49/49 OK**；`bash -n` 8/8；`SYNC_OPS_PRECHECK_ONLY=1` precheck `rc=0`。
> - 固定 `time(NULL)` shim 回测 `ec_native3_1d.yaml` 2 连跑：均 **5,609 成交 / 3,106 平仓 / 2 次 closeout 完成**，4 个 CSV 两次运行全同且与批次 B 前基线逐字节一致（`trades.csv` sha `08ee43a1...`）。
> - 边界：HEAD `21e5b996` 未变、`git diff --cached` 0、非网关框架 `git diff` 0、本批未改 `src/TraderEsunny/` 任何文件、`pre_settle(` 新增调用 0、明文密码 0、`.pyc` 混入 0、未 `git add`/`commit`/`push`。
>
> **ASan/UBSan 终验补录与新增框架雷（2026-12-24 下午）**：ASan+UBSan 构建（`/root/asan_p0`）三组全量跑完（UBSan `halt_on_error=0` 收集全部报告，ASan 保持硬中断）：`TestUnits`（排除 `test_allday`/`test_shm.test_sharehelper`）**477/477 PASS、rc=0、ASan 0 错误**；`TestUnitsUft` **20/20 PASS、ASan 0**；`TestUnitsCore`（排除 `*QuoteRfq*`）**46/46 PASS、ASan 0**。三组在 `src/WtFutuCore` 内 UBSan **0 报告**，唯一 UBSan 报告全在框架 `Includes/WTSObject.hpp:104`（`release()` 在 `:103` `destroy(this)` 析构对象后于 `:104` 继续 `_mutex->unlock()` 访问 `this` 成员，属真实生命周期 UB，框架禁改）。
> **既往 ASan 排除的 `*QuoteRfq*` 实测炸出真雷**：`TestUnitsCore` 单独跑 6 个 `*QuoteRfq*` 时第 1 个即触发 ASan **`global-buffer-overflow`**（`WtCore/TraderAdapter.cpp:1598` `wt_strcpy(record.rfqId, rfqId, 63)` 从 15B 字面量读 63B）。根因是 `Includes/WTSMarcos.h:94` `wt_strcpy` 第 3 参为「源拷贝长度」却被当成「目标容量」误传：全仓共扫出 **9 处**同类误用（`WtCore/TraderAdapter.cpp:1598` 1 处、`TraderEsunny/TraderEsunny.cpp:1849,2518,2519` 3 处、`TraderCTP/TraderCTP.cpp:731,1328,1329` 3 处、`WtShareHelper/ShareBlocks.cpp:395,494` 2 处；其中 `ShareBlocks` 除越界读源 64B 外，`des[64]='\0'` 还越过 64B 槽步长越界写 1B 到相邻键槽首字节/缓冲区尾外）。**本批按边界一律未改代码**，详表与一行级修法见 `AGENTS.md` 文末第 5 节。
>
> **批次 A 线上看门狗结果（2026-12-24 13:07:55 生效）**：仅原子替换线上 `dist/monitor/channel_watchdog.sh`（sha `2e20bec9...`，备份 `.bak_recheck_20261224_130755`），Runner PID `2526818` 未重启、线上策略 `.so` md5 `ffc40317...` 未变、crontab 未改。13:07:55 后 **`WD-MD-DOWN` 误报 0 次**（此前 09:12–11:12 误报 5 次），13:58:01 如实报出 1 条 `WD-QUOTING-ERROR-PAUSE` 真问题：旧 `.so` 每分钟探测被 `ErrCode:20018`（`DSTAR_API_ERR_FUND` **资金不足**）打回 `ERROR-PAUSED` 微循环。**线上策略新代码尚未部署**；另提醒历史已跟踪脚本 `scripts/deployment/deploy-futu.sh` 曾含生产 SSH 明文密码并推过远端，建议轮换凭证。


> **⚠ 2026-12-24 二次独立复核勘误（必读，优先于本台账下文所有 `FIXED` 标签）**：
> 本台账是整改过程自评记录。12-24 应用户要求由 4 组独立只读复核 + 主会话交叉验证对照原报告原文逐行回源码核查后发现：**本台账有十余处标 `FIXED` 的条目实际未做、只做一半或函数写了但生产调用链没接上**（测试全绿未覆盖到）。
> **请以同目录《AUDIT_REMEDIATION_RECHECK_2026-12-24.md》为最终准确口径**。被复核推翻/降级的主要条目包括（完整清单与行号证据见复核报告 §0~§4）：
> 1. `ToxicFlowDetector` 锁保护 `_cache_dirty`/锁内拷快照 —— **实际未做**（`ToxicFlowDetector.cpp:88-92,178-194` 仍无锁写与锁外拷）；
> 2. `PENDING_CANCEL_GRACE` 宽限期 —— **生产仍 0 生效**（`OrderRouter` 宽限要求 `now_ms != 0`，而唯一生产调用 `CloseoutExecutor.cpp:193-195` 三处全传 `0`）；
> 3. timer 断供撤单维护 —— **断线**（生产 timer 走 `FutuRuntimeOps::onCloseoutTimer` 直调 `_closeout_orch.onTimer`，绕过了带 `processCancelMaintenance` 的 `StrategyCoordinator::onCloseoutTimer`，后者生产零调用）；
> 4. `halt_shadow` 移到早退前 —— **生产不运行**（仍在 `if (perf_on)` 内，生产 `usePerformanceMonitor: false`）；
> 5. `TOXICITY` per-code 与撤成补挂仅 MM/非主动撤 —— **半落地**（`_toxic_resume_time` 仍全局单值；`FutuRuntimeOps.cpp:1140` 补挂不查 `is_tracked_mm` 且导致 `pause_quoting` 撤后被补挂回振荡）；
> 6. `recordCancelRequest` 记真实发撤请求 —— **只记 `ok==true` 一半**（同步拒撤 false 不计、`stra_cancel_all` 4 处未计、时间戳用 tick 冻结 `_current_time`）；
> 7. `P-7`/`P-9`/`P-4` 标 `FIXED` —— **部分**（`t2q` 采样时钟仍 `high_resolution_clock`、早退期不结窗输出、首笔 `stra_*` 未埋；`FutuRiskMonitor` 三 `atomic_flag` 仍同行非 TTAS、`RecursiveSpinGuard` 217 处 PLT；Calibrator 4 子项未做）；
> 8. `C3-01` 统一读取器 / `ISignalCombiner` 注释说明 —— **部分/未做**（`coordBool` 仍 `asBoolean`、`readDouble` 仍 `VT_Null`→0；`ISignalCombiner.h` 0 改动）；
> 9. `CORE-14` 回测日亏可测与 `B4-09` `SideFillBreaker` —— **部分且上线危险**（`preclose=0` 回测 `daily_pnl` 仍恒 0、`DAILY_LOSS` 被抑制；`SideFillBreaker` 按手数化后线上阈值 `5` 未重标定会「3s 满 5 手停 5s」且 `0` 不是禁用）；
> 10. `build_futu_release.sh` 门禁 / `closeout_failed_final` 快照字段 / `LockFreeQueue.hpp` —— **未做全/未做**（`FUTU_FRAMEWORK_REF`、真实 `sizeof`/vtable 数值校验、`maps` 核对缺失且 `WtUftRunner` 漏 patchelf；快照无 `closeout_failed_final` 键、JS 该字段恒 undefined；`LockFreeQueue.hpp` diff 为空原封未动）。
> 此外 `channel_watchdog.sh` 的 `MD-DOWN`（C3）未按报告改桥 `md_age_ms`/逐合约，在批次 0 `logcfg=info` 下抓 debug `[QUOTE]` 旧时间戳，**线上 12-24 上午已实测误报 5 次 `all contracts silent`，仓内新脚本 C3 同样会误报**。

> 被复核报告：`src/WtFutuCore/docs/review/WT_FUTUCORE_FIVE_DIM_AUDIT_2026-12-23.md`
> 用户本轮目标原话：
> 「先把报告 src/WtFutuCore/docs/review/WT_FUTUCORE_FIVE_DIM_AUDIT_2026-12-23.md 中发现的问题一一复核，复核没有问题的请实施修复落地，对于持仓匹配问题先不要动，涉及框架除了交易网关之外，其他先不动；其余可以按照报告问题一一进行实施」。
> 实施计划已按 `src/WtFutuCore/AGENTS.md` §1 在改代码前写入同文件末尾「当前方案（2026-12-23 五维审计报告逐项复核与修复落地 —— 用户目标指令已授权执行）」。

## 0. 边界口径与状态定义

- **持仓匹配不动**：不实现 `POSITION-DRIFT` 逻辑；不改 `is_my_order` 归属过滤与 `on_position` 屏蔽裁定；不改 `position.membin` 生成/同步/匹配；不做账户平仓量静默封顶；重启脚本不加「柜台净仓==本地 membin 净仓」匹配硬闸；不做 BOD 持仓磁盘 JSON 持久化（仅修 `pos_bod` 重锚幂等与 PnL 恒等式自身 bug）。文档中关于「`POSITION-DRIFT` 已存在」的**虚假表述**允许纠正文字（不写匹配代码）。
- **框架除交易网关外不动**：交易网关 = `src/TraderEsunny/`（仅非虚私有成员/内部函数/内部逻辑修改，严禁虚表槽序变化，必须附 `_ZTV12TraderEsunny` 逐槽 diff=0 证据）。`ParserEsunny` 是**行情网关**，不动。其余 `WtUftCore`/`WtCore`/`WtBtCore`/`Includes`/`Share`/`WTSTools`/`WTSUtils`/`WtUftRunner` 一律 0 改动（主会话合并前按沙箱 sha256 清单逐文件硬门禁）。
- **规则不变**：策略层不解析柜台错误码/错误文本；`pre_settle` 绝不顶替 `pre_close`；`_cb_mtx` 保留不拆；后台线程只 `try_lock`、不在 `_cb_mtx` 内 join 线程；不擅自改线上生产参数、不平仓、不 push。

### 状态标签
- `FIXED`：复核成立，已修复并通过编译与对应测试/验证。
- `FIXED_STRATEGY_SIDE`：原问题部分源于框架/行情网关，按边界不改框架，在策略层做了完整纵深防御或等价量源修复。
- `PARTIAL`：问题成立，本轮完成可安全落地部分，剩余部分受框架禁改/持仓匹配禁改/需用户后续裁定所限（写明剩余项）。
- `EXCLUDED_POSITION_MATCH`：属于持仓匹配边界，按用户指令不动。
- `EXCLUDED_FRAMEWORK`：位于非交易网关框架目录（含行情网关 `ParserEsunny`），按用户指令不动（若可策略层防御另列 `FIXED_STRATEGY_SIDE`）。
- `REJECTED_BAD_SUGGESTION`：复核确认报告中的建议本身有误或会引入更严重故障，未按原建议执行（写明替代方案）。
- `DEFERRED_REFACTOR`：纯结构性大搬移（无独立缺陷语义，大改只会增加回归面），本轮只修其中具体 bug 点而不做整片搬运。
- `EXTERNAL_OPS`：属于外部硬件规格、闭源 SDK 供应商行为、云安全组/HTTPS 证书或服务器 SSH 密码轮换等需要线下/云侧执行的事项（代码侧能先做的已做）。

## 1. 基线实测（改动前，Linux 原生 `/root/audit_base`）

- 构建：`cmake -S /root/audit_base/src -B /root/audit_base/build -DCMAKE_BUILD_TYPE=Release` 全量构建 `WtFutuCore`、`TestUnits`、`TestUnitsUft`、`TraderEsunny`、`WtBtRunner`、`WtDataStorage`、`WtDataStorageAD` 成功。
- 测试基线：
  - `TestUnitsUft`：**20/20 PASSED**。
  - `TestUnits`：**341 例，340 PASSED，1 FAILED = `test_session.test_allday`**（`Includes/WTSSessionInfo.hpp` 午夜 `2400/0` 归一化 bug，纯内存确定性必败，非环境因素；框架禁改不修）。
  - 其中 `test_theta_grid.cpp` 2 例在基线因硬编码 `/tmp/opencode/ec_grid_500ms.csv` 缺失打印 `[ SKIPPED ]` 后 `return` 被旧 gtest 记为 PASS（空转假 PASS，计划修复为合成数据自测）。
- 回测基线（数据来自 `/root/audit_bt_base/storage/his/ticks/INE/.../*.dsb` 真实 `.dsb`）：
  - **勘误（终稿追踪实证后更正本节早期括注）**：早期此处曾写「两段码 `INE.ec2707` 冒烟 5,691 笔、三段 `INE.ec.ec2607` 是配置陷阱」，后续 A/B 逐行追踪源码与运行日志证明该括注**不准确**，正确契约如下（详见 §4.4）：
    - `HisDataReplayer::get_session_info(code, true)` 用 `CodeHelper::extractStdCode` 查 `_bd_mgr.getCommodity(exchg, _product)`（`HisDataReplayer.cpp:2890-2893`、`WTSBaseDataMgr.cpp:69-78`）。`CodeHelper.hpp:604-616` 对**无第二个点**的两段码 `INE.ec2607` 直接令 `_product = "ec2607"`（品种名变成完整合约码）→ `getCommodity("INE","ec2607")` 查不到（商品表键为 `INE.ec`）→ `get_session_info` 返回 NULL → `getNextTickTime` 打 `No session info for INE.ec2607, its replay ticks are skipped`（`HisDataReplayer.cpp:1524-1534`）→ **0 行情回放**。运行实证：`bt_ab_final_true2seg_0/run.out` 三条 `No session info for INE.ec2607/ec2608/ec2609`、`trades.csv` 0 成交（summary `trades.csv` 数据行=0）。
    - 三段码 `INE.ec.ec2607` 则 `_exchg="INE", _product="ec"`，`getCommodity("INE","ec")` 命中 session；同时 `HisDataReplayer::sub_tick` 与 `UftMocker::stra_sub_ticks`（`UftMocker.cpp:1097-1107`）均以**订阅原串**为 `_tick_sub_map`/`_tick_subs` 键、`on_tick_updated` 精确字符串匹配分发（`UftMocker.cpp:295`）→ 订阅与撮合均须同一原串。运行实证：HEAD 基线 `bt_ab_pre_w1_bt_0/run.out` `Contract INE.ec.ec2607 synced`、0 条 `No session info`、5,751 笔成交（未固定时钟）。
    - 而 UFT **实盘** `TraderAdapter` 的合约映射按 `EXCH.CODE` 两段码（首点切分）组织 → 宿主格式要求不同。故最终落地为 loader 默认规范化两段（过 loader 单测）并备份 `ci.raw_code`，`on_init` RTTI 定 `_is_backtest` 后恢复：实盘用两段 `EXCH.CODE`、回测恢复 yaml `raw_code` 原串（见 §2.H 与 §4.4）。

---

## 2. 逐条复核与实施明细（最终合并验收后回填为终态；过程记录随批次更新）

> 各批次完成后由主会话独立审查 diff、运行集成测试与 A/B 验证，再逐行定稿本表。每条保留「复核结论 + 落地文件/函数 + 验证证据 / 不实施原因」五要素，不写空头口号。

### 2.A 已合并组明细：W1-O（订单跟踪/报价/路由/锁/度量）—— 已合并入主仓

合并文件（14 改 + 1 新测试 = 15，沙箱 sha256 门禁 `OUT_OF_SCOPE_COUNT=0`，与其他组文件交集 0）：
`UnifiedOrderTracker.h/.cpp`、`FutuQuoter.h/.cpp`、`OrderRouter.h/.cpp`、`SpreadOptimizer.cpp`、`QuotePolicyChain.h`、`MarketMakingEnhancer.cpp`、`SpinLockGuard.h`、`HotLogGate.h`、`TradingState.h`、`PerformanceMonitor.h/.cpp`；新增 `src/TestUnits/test_fix_order_tracker_router.cpp`。

主会话合并前独立复核与二次修正记录：
- 复核 O 的 B4-10 实现时发现其把 zombie 升级改为「第 3 次重发发出后下一拍（1ms 后）立即升 zombie」，导致第 3 次重发**没有任何 ack 确认窗口**，会增加误升 zombie 停合约风险；已在合并前**改回原 15s 安全时序不变**（1s/2s/4s 三次重发 + 末次 8s ack 宽限，总计 `1+2+4+8=15s` 自首次 mark 起），仅修正原代码注释「总预算 7s」漏算末次 8s 宽限的错误；同步修正 O 测试中的时序断言，最终 O 的 `Fix*`、`V20_8_LatchPolicy`、`OrderSlot` 共 **38/38 全部通过**，既有 `test_v20_8_latch_batch.cpp` 无需修改。

逐条状态：
- **CORE-05 `_active_indices_buf` 漏 clear / O(t²) / 跨合约错 mid**：`FIXED`。删除 `_active_indices_buf` 全成员引用，直遍历 `_active_by_code[code]`（槽位升序不变）并防御 `order.code==code`；`clear()` 补齐复用缓冲清理。测试：`CheckAutoCancel100KAlternatingCallsNoAccumulation`、`CheckAutoCancelNeverCrossContaminatesContractMid` 通过。
- **CORE-07（Router/Quoter 侧）撤单重试停摆/放弃/时钟混减/盲清槽位**：`FIXED`（主链前置维护调度在 Wave 2 C 的 `StrategyCoordinator` 接线）。`escalateStaleCancels` 检查 `stra_cancel` bool（false 不增重试、500ms 退避），超 `max_retries` 后进入 10s 降频持续守护（60s 告警节流）永不放弃；`getActiveCountBySource` grace 比较统一用内部 `_now_ms` 同域时钟；`cancelAll`/`cancelSide`/`cancelLevelOrders` 传有效 `now` 并保留 B+ pending；新增 `FutuQuoter::reconcileSlotsWithTracker`（首次 miss 防御补撤 + 2s 宽限确认后清槽重算 qty，迟到回报不误删）。
- **CORE-08 `UINT_MAX` 哨兵穿透（Tracker/Quoter/Router 侧）**：`FIXED`。新增共享 `OrderIdUtils.h` `isValidLocalId`（排除 `0`/`UINT32_MAX`）；`trackOrderInternal` 拒绝 0/`UINT_MAX`/重复 id（幂等忽略不重复累加 pending/计数）；`FutuQuoter` 全部改走 `isValidLocalId` 登记，`OrderRouter` 4 入口与 `submitExit*` 统一过滤并去重。ArbBridge/Liquidator 侧由 W1-R 覆盖，closeout 发单不死等在 W1-R。
- **CORE-13.3 手数小数不一致**：`FIXED`（Quoter/Router 层）。Quoter 正手数统一 `max(1.0, round(qty))` 后同时喂 `stra_*` 与 tracker `original_qty`；`OrderRouter` 四入口校验 `isfinite(price)&&price>0 && isfinite(qty)&&qty>=1` 并 `floor(qty)`，拒绝用 WARN 不污染 ERROR 统计。
- **D1-08 arb 单被 MM 10s 自动撤抢撤**：`FIXED`。`checkAutoCancel` 重试/STALE/zombie 只作用于 `isMMOrder()`；zombie 存活集合只统计 MM zombie；新增 `isTrackedMMOrder(uint32_t)`。
- **B4-10 zombie 预算注释/代码不一致**：`FIXED`（采用「保留安全时序+修正注释口径」方案，理由见上）。原测试 `test_v20_8_latch_batch` 原断言全过。
- **B4-08 STP `CANCEL_MM_FIRST`（Router 侧）**：`FIXED`（hook 接线在 Wave 2 S，taker 冷却读取在 W1-R/Wave 2）。`OrderRouter::setMmCancelRequestHook`（3 参：`ctx, code, isBidSide`）对 `RISK_REDUCE`/`CLOSEOUT`/`submitExit*` 冲突先锁外回调撤本方冲突侧 MM 并返回 `cooldown_ms=200`（`OrderSubmitResult` 新字段），紧急源将 `pendingCancel` MM 单也纳入保守冲突；非紧急源维持原语义。
- **CORE-13.1 `SpreadOptimizer` 零宽/交叉价保护**：`FIXED`（`processQuoting` 消费 `pause_quoting` 在 Wave 2 C）。`bid>=ask` 强制拉开 ≥1 tick 且置 `pause_quoting=true`；`computeBaseSpread` 加 `lo<=hi` clamp 保护与 NaN 守卫（正常参数输出不变）。
- **B4-05 `ColdStartPolicy` 覆盖加宽/丢 alpha 中心**：`FIXED`（阈值解耦在 Wave 2 C）。改为绕当前 `(l0_bid,l0_ask)` 中心只向外拉宽、保留前序加宽与 alpha 偏移（保留默认未初始化槽位回退兼容既有 `U3QuotePolicy.ColdStartConservativeRebuild`）。
- **C3-02 除零/NaN（Enhancer 侧）**：`FIXED`。`MarketMakingEnhancer` `max_excess<=1e-9` 不除零、全结果 `isfinite` 保护、衰减间隔 0 与时间回拨守卫。
- **P-3 热路径原子快路径（O 部分）**：`PARTIAL`。`TradingState::tryResumeFrom` load 预退完成；`HotLogGate` TLS 批汇总 + 读前 flush（单线程精确，`HotLogGate::hit/configure` 调用点静态签名跨非独占文件，`HotLogGate` 多实例配置 static 串扰列为 `PARTIAL` 待 Wave 2 评估）；`_tdspi_logs_dropped` load 预检在 Wave 2 S；`UnifiedOrderTracker::_generation` 改 atomic relaxed load 去锁完成。
- **P-6 `refreshQuotes` 批级一次 `orderApiMutex` + Quoter 去嵌套锁**：`FIXED`。外层一次 `recursive_mutex`（锁序 `quoter._lock → orderApiMutex` 不变，发撤顺序与价格不变），内部 `...Unlocked` 助手去多重 `_lock`。
- **P-7 测量尺子（O 提供的底座）**：`PARTIAL`（底座已落，策略调用点接线在 Wave 2 S/C）。`PerformanceMonitor` 内部计时换 `steady_clock` + 防下溢；`ThroughputStats`/`_current_latency_ns` `alignas(64)`；新增 `recordCbLockWait`、`recordOnTickFull`（不污染告警窗）、`recordEarlyExit`（16 桶计数）；`fc_p99` 无样本显示 `n/a`（默认空 tag 时 KPI 原格式不变，非空追加 ` sid=<tag>`）；`UnifiedOrderInfo` 新增 `place_steady_ns`/`cancel_steady_ns`（首次撤单不刷重试）与 O(1) 查询接口。
- **P-8 / P-10（O 部分）**：`LimitPricePolicy` 4 set 改 4 bool 边沿（一次 map 查，日志条件/次数等价）`FIXED`；`ArbCloseSyncPolicy` 改实例级 per-code 方向值变化边沿日志 `FIXED`；`PerformanceMonitor` `_stats_scratch` 复用去 malloc + `<100` 先判 + `_win_seq` 缓存同拍结果（保留原 `std::sort` 插值公式，`test_futu_perf_window` 4/4 原样通过）`FIXED`。1Hz UI 快照去分配/双边统计异步写在 Wave 2 S。
- **P-9 SpinLock TTAS 与缓存行**：`FIXED`。`RecursiveSpinLock` 改 `std::atomic<bool>` TTAS+退避、类内 `always_inline`（实测 PLT 调用 116/184 → **0**），`owner` 独立缓存行；`SpinLockGuard` 同时提供 `atomic<bool>` 主重载与 `atomic_flag` 兼容重载（兼容其它组尚未改的 `atomic_flag` 成员，互斥正确）。
- **沙箱测试记录**：O 新测试 23 个用例全过；主会话修 B4-10 时序后在 O 沙箱重跑 `Fix*:*V20_8_LatchPolicy*:*OrderSlot*` 为 **38/38 通过**。O+T+G 合并后的全量测试以主会话零缓存全新全量构建 `/root/audit_int_clean` 结果为准（见第 3 节）。

---

### 2.B 已合并组明细：W1-T（信号时间/VPIN/校准/IC 优化）—— 已合并入主仓

合并文件（24 改 + 1 新测试 = 25，`OUT_OF_SCOPE_COUNT=0`）：
`signals/` 内 `MarketDataContext.h/.cpp`、`OFISignalSource.h`、`VolatilitySignalSource.cpp`、`LeadLagSignalSource.h`、`ICWeightTracker.h`、`SignalAggregator.h`；`TickTransactionInferer.h/.cpp`、`PredictiveToxicity.h/.cpp`、`ToxicFlowDetector.h/.cpp`、`SelfTradeCalibrator.h/.cpp`；`arb/` 内 `CrossLegContext.h`、`MeanReversionStrategy.h/.cpp`、`StatisticalArbStrategy.cpp`、`TrendFollowingStrategy.cpp`、`PairsTradingStrategy.h/.cpp`、`ThetaGridStrategy.cpp`、`SpreadCalculator.cpp`；新增 `src/TestUnits/test_fix_signal_time_toxic.cpp`。

逐条状态与复核纠偏：
- **CORE-11b 信号链 `HHMMSSmmm` 当 ms 减**：`FIXED`（CrossLeg 实盘喂数点待 R 合并后一行同步，见下）。
  - 复核纠偏（已核源码）：OFI/Momentum/Volatility 签名是 `update(const MarketDataContext&)` 从 `book.getTimestamp()` 取时间，因此只在 `MarketDataContext`/`OrderBookStateTracker` 从 `tick->actiontime()` 读取的边界转一次 `futu::linearMsOfDay` 后，OFI/Momentum/Volatility/TradeFlow/`SignalAggregator` **全部自动拿到线性 ms**；标量 `TickTransactionInferer::inferFromTick(..., ts_ms)` 契约为线性 ms 不二次转换（保住既有传 `100000` 等 mock 线性值测试原样通过）；**Wave 2 C 禁止在 `book->onTick`/`aggregator->update` 再转第二次**。
  - `pruneHistory` 饱和减法防 uint 下溢、跨日清旧窗；`RealizedVolSignalSource` 真 gap 同步置 `_result.valid=false` 并补 `windowSize`/`vol_extreme` 守卫。
  - `CrossLegContext::onTick(code, mid, ts_ms)` 契约改线性 ms，新增 `onLegActionTime` 显式包装；实盘喂数点 `arb/SpreadArbitrageManager.cpp:89` 在 R 组文件中，待 R 合并后由主会话改为 `onLegActionTime`（不改原 `timestamp` 变量本身，避免影响同函数其它依赖 HHMMSSmmm 的 `ThetaGrid`/calculator 消费者）。测试 `test_theta_grid.cpp` 回放行亦列入合并后同步。
- **CORE-06 VPIN 死旋钮与权重稀释、LeadLag `ts=0`（策略层修复）**：`FIXED_STRATEGY_SIDE`（行情网关 `ParserEsunny.cpp` 不动 → `EXCLUDED_FRAMEWORK`）。
  - 复核纠偏：`PredictiveToxicity` 是跨合约共享单实例，故 `totalvolume` 基线按 code 存 map（不是单标量，防合约 A/B 交替污染）；`volume()>0` 优先用，否则 `totalvolume()` 差分，首拍/回落/跨日建基线防 uint 下溢；`!vpin_ready` 时 `combined_score` 不再乘 `vpinWeight` 稀释一半（VPIN ready 时公式逐字不变）。
  - shadow 默认安全：配置 `modules.toxicityDetector.vpinShadowOnly` 默认 **`true`**（复核纠偏真实 yaml 路径在 `modules.toxicityDetector` 而非 `modules.toxicity`）——VPIN/score/超阈计数与最大值照常算并可通过 `getObservedVpin()`/`getObservedToxicScore()`/`getObservedAboveThresholdCount()` 观测，但 `is_toxic` 在 shadow 下恒 false 不硬停报价；显式设 `false` 才启用阈值触发。
  - LeadLag：`updateLeadContract` 契约改线性 ms，新增 `updateLeadContractActionTime` 包装；gap 清 `_result.valid` 与变化历史；`maxAgeMs` 默认 3000 且配 `0` 回落 3000（不再永不超时）。Wave 2 S 改 `UftFutuMmStrategy::handleLeadLagPush` 去掉 `volume()>0` 门并调 `updateLeadContractActionTime`。
- **B4-02 IC reset 污染与 OFI 跨午休残留**：`FIXED`。复核确认原 `SignalAggregator::reset` 已清 `_ctx`/`_sources`，真正漏的是只调 `resetTickState`——现改调 `_weight_framework->reset()` 彻底清 `_ic_trackers` `pending_signals` 与历史并重置 `_scale_trackers`；OFI 真 gap 同步清 `_ofi_history` 与 `_cumulative_ofi` 并归零输出。
- **B4-04 `SelfTradeCalibrator` tick_size 恒 1 致 EC 退价翻倍**：`FIXED`（装配注入在 Wave 2 S）。复核确认 `getFillRetreat(code, current_time)` 本就带 `code` 参数且两个生产调用点已传 `code`，问题在内部用全局 `_config.tick_size` 与装配只对 anchor 调 `setTickSize`；新增 `setContractTickSize(code, tickSize)`/`getContractTickSize`（per-code map 共用 `_lock`），退价 `ceil(retreat_ticks-1e-9)*ts` 网格对齐（EC=1.5 元=3 tick，MA=3 元），`move_ticks` 同改 per-code；`minSamples=0` 三层回落默认 5 且所有 min/max 前清 NaN（杜绝 0 样本 100% 置信度）。Wave 2 S 装配遍历全部 `_contract_infos` 调 `setContractTickSize(ci.code, ci.tick_size)`。
- **C3-02 / C3-05 除零模零、NaN、手数与 `atof`**：`PARTIAL`（主体已落，`maxDivergenceZscore` 在 R 组文件待补）。`ICWeightTracker.h` 全部 `%` 间隔在 config 收敛非零默认并在取模处防御（防 SIGFPE）；MR 各 `entry_z_threshold` 除法前校验非有限/<=0 拒开仓信号；MR/Stat/Trend/Pairs `calculatePositionSize` `floor` 整数手（<1 不发 OPEN 信号）；`ThetaGridStrategy` `atof` 改 `strtod`+endptr 全串+`isfinite` 剔除坏行；`SpreadCalculator` 多处除零/NaN 守卫。`SpreadRiskManager.cpp:110` `maxDivergenceZscore` 除零守卫待 R 合并后补。
- **P-5 IC/Scale 连续数组化零数值优化**：`FIXED`（附逐比特实测）。`detail::FixedRing` 替代 3 处 `deque` 且逻辑下标升序浮点累加顺序逐字保留；`segment_ics[10]` 栈数组去堆分配；`_ic_trackers`/`_scale_trackers` 改 `std::array<...,5>`（无跨 tracker 浮点求和顺序变化，权重本就按固定数组求和）；`SignalAggregator` 预构建定序裸指针数组去每拍 map 哈希。沙箱实测：`RollingIC` 3000 拍 `current_ic/ir` 与 deque 参照 `memcmp==0`，`RollingScaleTracker` 两组参数 3000 拍 `memcmp==0`，`AdaptiveWeightFramework` 3000 拍 15,000 个权重 **max abs diff = 0.0 / 全部 `memcmp==0`**；非重算拍耗时缩短约 1.42x–2.33x。
- **测试纪律**：T 未改任何既有测试文件，沙箱完整 `TestUnits` 实测 **361 例 360 过、唯一失败 `test_session.test_allday`**（新 20 例重复跑 5~10 次均 0 失败）。

---

### 2.C 已合并组明细：W1-G（交易网关 `src/TraderEsunny/`）—— 已合并入主仓

合并文件（5 改 + 3 新 = 8，全部严格在 `src/TraderEsunny/` 内，`OUT_OF_SCOPE_COUNT=0`；`CMakeLists.txt` 经主会话 diff 审查仅在末尾追加测试/mock 插件 target，原 `TraderEsunny` target 编译参数零改动）：
`TraderEsunny.h/.cpp`、`EsunnyOrderTracker.h`、`tdtraders.yaml`（注释）、`CMakeLists.txt`；新增 `tests/test_gateway_audit_fixes.cpp`、`tests/test_mock_dstar_api.cpp`、`tests/mock_dstar_stats.h`。

逐条状态与 ABI 铁证：
- **F-4 网关线程绑核/日志线程/运行模式（原硬编码 `SetCpuId(0,1)`）**：`FIXED`（源码与测试落地；生产换库部署受 CORE-04 边界延后）。默认 `cpuid=-1`、`log_cpuid=-1`（不再强制拉起 SDK 交易数据 `fwrite/fflush` 日志线程）、`run_mode=-1`（`DSTAR_API_RUN_MODE_TYPE_NON_FULL_LOAD`，SDK 头定义与反汇编核实 `select` 超时 10ms、有包立即唤醒）；均在 `Init()` 前调用（mock 调用序号断言）；可选 `tdtraders.yaml` 键 `cpuid`/`log_cpuid`/`run_mode` 覆盖，非法值归一并 WARN。
- **D1-05/F-4 网关 `queryAccount` 5s 节流卡 `AS_TRADES_QRYED` ready 链**：`FIXED`。复核画出双状态机精确时序：网关 `m_wrapperState` 在 `OnApiReady` 开头已置 `WS_ALLREADY`，卡点在适配器 `_state` 尚未到 `AS_TRADES_QRYED` 窗口内早到的 `queryAccount`（成交回调也会调）刷了 `m_lastQryFundMs` 而响应被适配器状态门丢弃，随后 ready 链末次 `queryAccount` 被 5s 节流吞掉。修复：`doReqFundDirect()` 无节流直发且仅 `ret==0` 推进节流戳；`m_initialFundReady` 原子标志在 `OnRspQryFund` 投递完成后才置 true；`!m_initialFundReady` 或 非 `WS_ALLREADY` 时 `queryAccount` 直发绕过节流；`DoLogin`/`disconnect`/`OnFrontDisconnected` 及 `OnApiReady` 投递 `onRspTrades` 紧前方均复位节流戳与标志（含窗口内早到 `OnRspQryFund` 竞态测试通过）。`TraderAdapter` 侧不在本组边界内未改。
- **D1-05/F-4 网关 `m_ay*` 快照跨轮污染与并发/UAF/引用计数泄漏（含额外揪出的三处原代码内存 bug）**：`FIXED`。
  - 复核纠偏：运行期 `OnRtnOrder`/`OnRtnMatch` 本就直推 sink 不写 `m_ayOrders/Trades`；真正问题是快照回调写 `m_ay*` 无锁、`OnApiReady` 投递遍历与并发 append 竞争、投递后才 clear 导致迟到项残留到下次 `OnApiReady`，以及 `append(obj, true)` 使 `create()` 的 refcount 变 2 而 `clear()` 只减 1 → **每快照项泄漏 1 个池对象**、原析构只 `clear()` 不 `release()` 数组本体。
  - 修复：`m_snapMtx` + `m_collectingInitSnapshot` 收集门；非收集期快照回调直接 `release` 对象丢弃；收集期 `append(obj, false)` 接管初始引用；`OnApiReady` 锁内关收集门 + detach 成员指针到局部（成员置 NULL），锁外调 `m_Sink` 回调（重入不死锁）后各 `release()` 一次；`disconnect()`/`~TraderEsunny()` 先释放成员数组再 `m_funcDestroyer(m_pUserAPI)`（防 `thread_local` 对象池随回调线程退出先析构导致归还悬空）。`position` 内容构造口径按持仓匹配边界**完全未改**。
  - 顺带修复构造函数未初始化指针 UB：`m_pUserAPI`/`m_Sink`/`m_funcCreator`/`m_funcDestroyer` 等统一初始化（原 `m_pUserAPI` 野指针在未 `connect` 析构时会崩）。
- **CORE-07 网关撤拒生命周期一次去重违反契约**：`FIXED`。`cancelRejectNotified` 改 `lastCancelRejectMs`（`steady_clock`），500ms 短窗去抖同帧重复，超过 500ms 的新撤拒再次 `reportCancelReject=true`；`insertFailNotified`/`terminalPushed` 去重不动；既有 `test_order_tracker.cpp` 不改且通过。
- **F-4 网关解析与日志链**：`orderAction` `stoull` 改 `std::from_chars` 严格全串解析（杜绝 `"123abc"` 静默截成 `123` 误撤他人单！拒绝负号/空白/溢出，无异常返回 -1）；`cancel order` 与 `Quote inserted` 高频成功日志降 `LL_DEBUG`（失败/Init/登录日志级别原样不动）；`makeEntrustID` 改有界 `snprintf` + `%06u/%010u` 无符号格式防高 bit 变负 + 超长清零返回 false。`write_log` 模板预格式化级别预判经复核**有意不改**（`TraderEsunny` 不链 `WTSTools`，且全局 `m_logLevel` 不能代表 `trader` 具名 logger 级别，强筛会误杀日志——`REJECTED_BAD_SUGGESTION` 理由充分）。
- **D1-07② `MatchId==0` → `TradeID="0"` 全天去重吞成交**：`FIXED`。`MatchId!=0` 原逻辑不变；`MatchId==0 && SerialId!=0` 用 `"Z<OrderId>#S<SerialId>"`（流号使同一笔重推幂等 ID 相同、不同部分成交 SerialId 不同 ID 不同），`SerialId==0` 退化用字段 FNV-1a 哈希确定性后缀；长度 <43B 远低于 `m_strTradeID[64]`。
- **ABI 铁证**：用未 strip twin 与生产 strip `.so` 双重核对 `_ZTV12TraderEsunny`：`size = 840 == 840` 字节，含 RTTI/主表/次表共 **104 项槽位逐一比对 `diff 0`**；`TraderEsunny.h` `virtual`/`override` 声明序列 59 条逐字相同。
- **测试与 Sanitizer**：沙箱 CTest 3/3 通过；额外去 `-DNDEBUG` 裸 `g++` 编译既有 `test_order_tracker.cpp`/`test_quote_state.cpp` 与新测试断言全开全过；ASan+LSan 8 组测试（含 4 线程并发快照压力）**0 错误 0 泄漏**。
- **附带发现的框架层隐患（`EXCLUDED_FRAMEWORK`）**：`src/Share/fmtlib.h` `fmtutil::format` 内部为 `thread_local char buffer[512]` 且无界 `fmt::format_to`（比之前报告记的 2048B 还小），超 512B 会 TLS 溢出；因 `src/Share/` 属禁改框架本轮不动，已记录入「已知外部限制」建议后续单独授权修。另 `OnRtnMatch` 23 字段 `LL_INFO` 日志易顶满 512B，可后续单独降 `LL_DEBUG`（本次最小改动未动它）。
- **线上部署隔离提醒**：本轮 master 头含 RFQ `ITraderSpi` slot 18，编出的 `libTraderEsunny.so` **绝不能单换线上旧 `libWtUftCore.so`**（CORE-04）。线上 `libTraderEsunny.so` 今晚与当前继续保持 `5b03d01f...` 未动；将来上线网关改动必须用 `26f7b758` 基线头隔离编译插件（保证 SPI 18 槽/API 22 槽与线上引擎一致）或经您批准整包发布。

---

## 2.9 阶段集成验收 #1（O + T + G 合并后，Linux 原生零缓存全新全量构建）

- 目录：`/root/audit_int_clean`（`rm -rf` 后从主仓 rsync 全新 `src/`，全新 `cmake -B build -DCMAKE_BUILD_TYPE=Release`，**不使用任何复制 `.o` 暖缓存**，`-j8` 从零编译所有目标文件）。
- 编译目标：`WtFutuCore`、`TestUnits`、`TestUnitsUft`、`TraderEsunny`、`test_esunny_order_tracker`、`test_esunny_quote_state`、`test_esunny_gateway_audit_fixes` → **BUILD RC = 0**。
- 网关 CTest（在 `build/TraderEsunny` 运行）：**3/3 通过，0 失败**（`test_esunny_quote_state`、`test_esunny_order_tracker`、`test_esunny_gateway_audit_fixes`）。
- `TestUnitsUft`：**20/20 PASSED**（rc=0，非 TTY `< /dev/null`）。
- `TestUnits`：**Running 384 tests from 106 test cases → 383 PASSED / 1 FAILED**：
  - 唯一失败：`test_session.test_allday`（基线同一失败，`Includes/WTSSessionInfo.hpp` 午夜 `2400/0` 框架 bug，按用户框架禁改边界保留）；
  - O 新增 23 例 + T 新增 20 例 **全部在合并编译中通过**；`V20_8_LatchPolicy.CancelRetryExponentialBackoff` 与 `test_order_slot_bplus` 全部通过（证明 B4-10 保留原 15s 时序正确，且 O 与 T 合并零交叉回归）。
- 边界核对：本阶段 `git status` 确认 `src/WtUftCore`、`src/WtCore`、`src/WtBtCore`、`src/Includes`、`src/Share`、`src/WTSTools`、`src/WTSUtils`、`src/WtUftRunner`、`src/ParserEsunny` **改动文件数 = 0**；持仓匹配相关代码未新增。

---

## 2.8 阶段集成验收 #2（5 组 O+T+G+H+Ops 合并后，Linux 原生零缓存全新全量构建与全套测试）

> 注：编号按合并完成时间排在阶段验收 #1 后补录（R 组尚在做最后收尾，R 合并与 Wave 2 完成后在第 3 节给出最终全量验收数字）。

- 构建目录：`/root/audit_int_w1nr`（`rm -rf` 后从主仓 rsync `src/` 与 `scripts/`，全新 `cmake` 配置，零暖 `.o` 拷贝，`-j8` 从零编译）。
- 编译目标：`WtFutuCore`、`TestUnits`、`TestUnitsUft`、`TestUnitsCore`、`TraderEsunny` 及网关测试目标 → **BUILD_RC = 0**（`src/TestUnits/CMakeLists.txt` 已拆 `TestGTest`/`TestUnitsCore`、移除 `TestUnits` 的 `WtCore` 静态链）。
- C++ 测试结果（各自独立临时 CWD，`< /dev/null` 非 TTY 运行均正常退出不卡 `getchar`）：
  - `TestUnits`：**348 tests from 111 test cases，347 PASSED，1 FAILED = `test_session.test_allday`**（rc=1 仅因该框架午夜 bug）；
  - `TestUnitsUft`：**20/20 PASSED**（rc=0）；
  - `TestUnitsCore`（承接 `test_cancel_reject_contract` 与 `test_quote_gateway_decoupling` 驱动 `WtCore::TraderAdapter` 的用例）：**52/52 PASSED**（rc=0）；
  - **三目标合计 420 个测试：419 PASSED，唯一失败为明确标注 `KNOWN-FRAMEWORK-BUG` 的 `test_session.test_allday`**（基线总测试数 361，净增 59 个真实测试用例）。
- ODR 门禁：`nm -D --defined-only .../TestUnits/TestUnits` 中 `TraderAdapter` 强 `T` 定义符号数 = **0**；`ldd` 确认 `TestUnits` 只加载 `libWtFutuCore.so`/`libWtUftCore.so` 不链静态 `WtCore`。
- 网关 CTest：在 `build/TraderEsunny` 运行 **3/3 全部通过，rc=0**。
- Python/JS/协议同步测试（均在原生沙箱路径运行，`-B` 防 `.pyc` 污染仓库）：
  - `test_hotparam_api.py`：**Ran 16 tests — OK，rc=0**；
  - `scripts/deployment/tests/test_ops_scripts.py`：**Ran 37 tests — OK，rc=0**；
  - `node --check web/app.js`：**rc=0**；
  - `check_fields_sync.py`：`PROTOCOL FIELD SYNC OK`（**rc=0**）。
- CMake 主模块小治理（主会话直接落）：`src/WtFutuCore/CMakeLists.txt` `cmake_minimum_required` 升到 3.12，`file(GLOB SRCS/HDRS CONFIGURE_DEPENDS ...)`；经复核**未采用**版本脚本 `local: _ZN4futu*`（`TestUnits` 直接动态链接 `.so` 内 `futu::*` 符号，隐藏会断测试链接——详见 §10 复核纠偏汇总）。

---

## 2.D 已合并组明细：W1-H（热参内核 / C++ UI 桥 / middleware / 前端 / CLI）—— 已合并入主仓

合并文件（16 改 + 1 新 = 17，全部 ⊆ 独占清单，`OUT_OF_SCOPE_COUNT=0`）：
`FutuHotParamLive.h/.cpp`、`FutuHotParamManager.h/.cpp`、`FutuUiBridge.h/.cpp`、`scripts/deployment/hotparam_cli.py`、`src/WtFutuCore/ui/` 下 `main.py`、`futu_ui_client.py`、`test_hotparam_api.py`、`app.js`、`index.html`、`styles.css`、`start_ui.sh`、`deploy_ui.sh`、`README.md`；新增 `src/TestUnits/test_fix_hotparam_ui.cpp`。

- **CORE-13-1 零宽自成交与 bounds 过宽**：`FIXED`（`processQuoting` 消费 `pause_quoting` 与 `SpreadOptimizer` 硬交叉在 O 和 Wave 2 C 双侧兜底）。`min/max_spread_mult` bounds 收紧至 `[0.1,100]`、`level_qty_multiplier` `[0.1,10]`；`checkHotLiveHardGates` 共用纯函数强制 `min<=max`、`base_spread*min_spread_mult >= 1.0` tick（容差 1e-9）与 `conf_w_min<=conf_w_max`（`executeLiveCommand` 与启动快照恢复共用）。
  - 兼容处理（`REVIEW_DIFF` 合理）：既有 `test_futu_hotparam_live.cpp:428` 构造合成静态基线 `base=1, min_mult=0.6` 测 `reset_to_base` 纯函数 `buildNextHotLiveState`，因此硬交叉门放在执行器与快照恢复入口而非纯状态变换函数，保住既有测试同时生产执行/恢复 100% 过门。
- **CORE-13-2 `allow_risk` 被 `restore_state` 绕过与启动快照 `std::clamp(lo>hi)` UB**：`FIXED`。
  - `hotLiveRiskChangeForbidden` 统一判定，`executeLiveCommand`（dry-run 与正式执行共同入口）拦截 `set_params`/`restore_state`/`undo_last` 一切 risk_tier 键值变化（仅 `reset_to_base` 收敛静态基线豁免并打 WARN 审计 `[HOTPARAM-RISK-RESET]`）。复核说明：`buildNextHotLiveState` 纯预览层对 `undo_last` 保留既有单测语义以兼容旧测试断言，但生产执行器全类型硬拦截无绕过。
  - `initLiveParams` 主快照 → `.bak` → 静态基线链在写 `ld.cur` 之前执行：逐键值级合法性（非整数/越界 `base_qty`、非数值等一旦存在警告即整份候选拒绝，绝不半份剔键恢复）、`!allow_risk` 下任何 risk 覆盖整份拒绝、`checkHotLiveHardGates` 全门通过才接受。绝不先刷组件再 WARN。
- **CORE-13-3 `base_qty` 小数手**：`FIXED`。全局与 per-contract 显式热覆盖统一强制整数手 `>=1`（`floor(v)==v`，非整数拒绝并返回明确错误消息）。静态 `config.yaml` loader 侧整数校验在 Wave 2 S。
- **CORE-13-4 `max_delta` 热写漏刷 `GLFTParams.portfolio_max_delta`**：`FIXED`。`flushLiveStateToComponents` 补 `p.portfolio_max_delta = vMaxDelta`，`verifyLiveOnComponents` 对 `spread_opts` 加验该字段回读。
- **CORE-13-5 启动刷写抹平 per-contract `maxDelta`**：`FIXED`。新增 `setStaticContractMaxDelta`（`initLiveParams` 亦自动按 `contract_infos` `ci.max_delta` 建默认表，key=`ci.code` 与 `FutuPortfolio` `_code_to_state` 一致）；未显式全局覆盖时逐合约 `setContractMaxDeltaForCode` 保留各自静态 `maxDelta`，仅显式覆盖时全局统一，回读校验同规则。
- **CORE-13-6 UI/CLI 一致性**：`FIXED`。`buildHotStateDiff` 纳入 `overridden` 翻转使 `diff_total` 与 `changed` 一致；正式非 dry-run 且 `ref_version>0` 校验版本一致（不符返回 `version_conflict`，放 `!changed` 早退前），middleware 新增只读 `POST /api/params/refresh` 供前端冲突后自动刷新；`drainLiveHotParamsLocked` 先推 state 再发 ack + `wakeIo` 在 Wave 2 S 落地（H 的 `publishParamState`/`pushParamAck` 内部已非阻塞唤醒 pipe）；`wakeIo()` 公开非虚方法已加；修正 middleware/CLI 原先误把 rollback 目标历史版本塞进 `ref_version` 的冲突——目标版本改放 `history_version`，`ref_version` 只放当前版本做 CAS。
- **§5.3 平行假函数与 C3-06/07**：`FIXED`。`resolveQuotingParams` 委托真实 `effectivePcSpread/effectivePcQty`（`test_per_contract_params.cpp` 不改一行原断言通过）；`_live` 改 `unique_ptr`（析构 `.cpp` 定义防不完整类型）；`alignas(64) mutable` 顺序修正并断言 `alignof/sizeof` 64 倍数；头注释绝对化措辞改准确。
- **§4.6 UI 桥冗余流量与冻结**：`FIXED`。`Client.want_market_data`（`role:"writer"`/`want_market_data:false` 声明），`snapshot`/`events` 广播与首推跳过 writer，控制/参数帧照发；`md_age_ms` 用序列化时 `wallNowMs()` 计算防下溢。`on_tick`/timer 快照冻结触发逻辑在 Wave 2 S。
- **CORE-09 / §4.5-1 / §5.5 Python 中间件、前端与 CLI**：`FIXED`。
  - `watchdog_alerts` 落盘 `logs/watchdog_alerts.jsonl`（轮转截尾）+ 启动回放 200 条；`source`/`project` 透传，`/api/state` 给 `futu_watchdog_alerts`/`riskAlerts`；writer 支持按策略 `params.hotparam.controlToken`；`auth_required=false` 免密桥不发 `auth` 不卡死；握手后不盲发 `get_params`（2s 兜底未收 `param_state` 才拉）；默认 `0.0.0.0:8080`、`WTFUTU_LISTEN_PORT` 优先；`bridge_disconnected`/`ack_timeout` 明确提示「命令可能已生效，重试或 Undo 前请先查询最新 version」。
  - 前端确认按钮用 `changed`、正式提交带 `ref_version`、冲突 toast+自动 `refresh` 不盲重发、合并 `risk_alert` 与来源标签/期权勾选过滤（默认过滤 option）、`CLOSEOUT_FAILED_FINAL` 红色横幅、`legacy` 误导文案改「未收到 `param_state` 桥快照，暂不可写」、前端 `base_qty` 整数预检。
  - CLI 端口优先级 `显式 --port > ui_bridges.json 存活 PID 条目 > config 非 0 ui.port`、`stateDir` 解析、`hello.auth_required` 驱动认证、`--label`/sid 双向核对防改错品种、rollback 读 `stateDir`。
- **验证**：H 新 C++ 测试 15/15 通过，相关既有 70/70 通过；跨语言（真 C++ 桥 ↔ Python client ↔ CLI）端到端联调通过（writer 零快照/ack/state 正常、`ref_version` CAS、`base_qty` 小数拒绝、免密不卡、CLI 从 `ui_bridges.json` 找端口改参成功）；5 组合并零缓存全量验证中 C++ 全过、`test_hotparam_api.py` 16/16 OK、`node --check` rc=0、`check_fields_sync.py` rc=0。

---

## 2.E 已合并组明细：W1-Ops（运维脚本 / 防回冲 / 测试工程 / 文档）—— 已合并入主仓

合并文件（26 改 + 5 新增 = 31，忽略 `__pycache__/*.pyc` 后 `OUT_OF_SCOPE_COUNT=0`、`deleted=0`）：脚本 11 项、`src/TestUnits` 11 项、文档 4 项、沙箱 `docs/FUTU_OPS_MANUAL.md` 复制改后合并回根 `docs/FUTU_OPS_MANUAL.md`；新增 `build_futu_release.sh`、`validate_mannual.py`、`scripts/deployment/README.md`、`scripts/deployment/tests/test_ops_scripts.py`。

- **CORE-10(a) `wt_restart.sh`（不加持仓匹配硬闸，遵守持仓匹配不动边界）**：`FIXED`。精确 `pgrep -x WtUftRunner`+`exe`/`cmdline` 路径过滤；`SIGTERM` 轮询 15s 再 `SIGKILL` 并确认退出；kill 前 dupkeys 预检（拒绝坏配置先杀好进程）；启动后恰 1 实例；登录检测改读 `Logs/Runner_*.log` 增量字节（跨午夜/新轮转读全文），2s 轮询最多 24s，失败模式含 `Login failed`/`initialization failed`/`FAILED_FINAL`（`-i`）；3 窗失败严格只注释 `^40 .*monitor/wt_restart.sh` 未注释行（支持 `WT_CRONTAB_CMD` mock 测试）；统一 `alert()` 写文件+POST `/wd/alert`（`source:"wt_restart"`,`project:"futu"`）。脚本内 37 个 Python fixture 测试中的重启 E2E 全过。
- **CORE-10(b) `channel_watchdog.sh`**：`FIXED`。TD-DEAD 覆盖 `initialization failed`/`failed_final` 且不被 `in_session` 早退吞；周六（DOW=6）全天休、周日（DOW=7）21:00 起夜盘监控恢复、周五晚保持；`NO-PROCESS` 进程存在性告警避开 20:00–20:42 计划维护窗；`settlement-stuck` 只对 CTP 特征生效不再拿 CTP 关键字假装 Esunny 探针；新增持续 `ERROR-PAUSED`（3min ≥3 次未恢复）与 `CLOSEOUT_FAILED_FINAL` 页面告警；注释 MonSvr → FutuConsole `:8080`。**线上 crontab 若周日要触发夜盘监控需把 `channel_watchdog` 行星期域从 `1-5` 改 `1-5,7`（留给线上同步窗口人工确认后执行，未擅自改线上 crontab）。**
- **`sync_ops_scripts.sh` 防回冲与映射**：`FIXED`。`--apply` 在任何 ssh/scp 前预检仓内必含 `initialization failed`/`FAILED_FINAL`/`Runner_` 模式且禁旧 `$START_LOG` 登录匹配、映射源存在，不符退出 3 零网络调用；补齐 `reconcile_journals.py`/`validate_mannual.py`/`check_yaml_dupkeys.py` 映射，`convert_trades.py` 映射核对至 `$RUNNER_DIR/convert_trades.py`。
- **`reconcile_journals.py`**：`FIXED`。默认按 `config.yaml` `active:true` 策略逐个对各自 `trade.membin`（排除停用 `ao`），兼容 `trader_esunny` 日志正则与位置参数；精确区分 `WTSLogger` 在 root/分类 logger 的级别传播（`root=debug, trader=info` 时 Runner 日志仍有 debug 成交行而 `Logs/Trader` 没有，脚本选对文件不双计）；`root` 非 debug 时输出 `INFO_DEBUG_TRADE_LOG_DISABLED` 退出 0 不告警（防止批次 0 调 info 后天天误报 MISMATCH）；debug 真实不符退出 2 + POST 告警；修月末/跨日日期 bug。4 场景 fixture 全过。
- **`convert_trades.py`**：`FIXED`（脚本侧）+ 策略 C++ `trade_time` 接线留给 Wave 2 S（`FutuRuntimeOps.cpp:80` 12 位错时间由 S 修 14 位）。平仓方向不再取反（`direct 0=多1=空` 统一 LONG/SHORT，下游 `analyze_toxicity_markout.parse_trades` 联测通过）；14 位 `YYYYMMDDHHMMSS` 按 `_trading_time` 真实编码（Unix epoch ms）转换；默认输出独立 `trades_membin_reconcile.csv` 原子替换、不覆盖实时 `trades.csv`（消除双写 lost-update），无参只处理活跃策略不转 `ao`。线上 crontab 中遗留的显式 `convert_trades.py .../ao... trades.csv` 每分钟任务需在脚本同步窗口人工清理（未擅自改线上 crontab）。
- **CORE-04 脚本与构建防呆**：`FIXED`。`esunny_cleanup/build.sh` 删错误 `nm -D quoteInsertRfq` 检查，改做 `ITraderSpi` 槽数/头 RFQ 块与目标 `.so` RFQ 特征一致性预检（不符 exit 2）；`run_cleanup.sh` 加 `timeout -k 5s 120s` 包装且超时 fail-safe 退出 20 绝不重启（不加持仓匹配闸）；`deploy-futu.sh` 明文密码与注释清零（`grep <redacted-ssh-password>` 为 0）、`sshpass -e` 数组修复、默认 `exit 1` 阻断；`manage_linux.sh` 默认阻断且去掉 `make || true`；新增 `build_futu_release.sh`（`/mnt` 原生 fs 强校验、空输出目录、5 件套 + sha256/manifest/不可单库混用红字警告、`patchelf` `$ORIGIN` RPATH、停机双确认 + 备份 + 同目录 `.new` 原子 `mv`，绝不原地覆盖 inode）；`wt_runner_start.sh` 加 `TZ=CST-8` 与根目录引擎库优先；`futu_ui_guard.sh` 默认 `8080`、`WTFUTU_LISTEN_PORT` 优先、失败节流告警上页；`validate_mannual.py` 只读预检按源码真实键 `direct`/`openprice` 校验（显式拒绝易错的 `direction` 键，防框架 `getUInt32` 缺省当 0 多仓！）。
- **CORE-14(b) / §5.4 测试工程与 CMake**：`FIXED`。`TestGTest` 独立静态库去第三方 `-Wall` 污染；`TestUnits` 移除 `WtCore` 改链 `WtUftCore`（实测强 `TraderAdapter` 符号 **0**，移除静态 `WtCore` 后暴露并正确补上了 `WtHelper` 等原本靠静态链掩盖的 `libWtUftCore.so` 符号引用）；新建 `TestUnitsCore` 承接 2 个 `WtCore` 测试与 `EsunnyQuoteState.cpp`（`CtpMdRfqSession.cpp` 复核确属留在 `TestUnits` 的 `test_rfq_v63_gateway.cpp` 使用，归属纠正准确）；全 `GLOB` 加 `CONFIGURE_DEPENDS`；`main.cpp` `isatty` 判断非 TTY 不 `getchar`；`test_clamp_reduce_qty` 改调真实生产函数去恒真断言；`test_theta_grid` 改生成确定性合成数据真跑断言（不再 `/tmp/opencode` 缺失空转假 PASS）；5 个测试临时路径全部改 PID 隔离系统 temp 目录；`FutuConfigContract` 注入源码绝对路径宏确保测当前源树配置；`test_session.test_allday` 保留原正确断言并加 `KNOWN-FRAMEWORK-BUG` trace（`SKIPPED_BY_RULE` 不修框架）。MSVC `.vcxproj` 未改（Linux 验证目标，Windows 工程同步列后续可选项）。
- **§5.5 文档残留与 `POSITION-DRIFT` 虚假表述纠偏**：`FIXED`。`CONFIG.md` 全篇重写现行热参指引（强调改/删 yaml 不会撤 JSON `fixed` 覆盖，撤覆盖走 `reset_to_base`——CLI 真实命令 `hotparam_cli.py reset --label ...`）；`README.md`、运维手册、`TODO.md` 清 `:8003`/MonSvr/watcher 误导与已完成项更新（主会话合并 H 后进一步把告警 jsonl 持久化更新为已完成）；设计文档删除虚构 `POSITION-DRIFT` 防线描述、说明 `position/shadow_net/pos_bod` 同源本地账（仅文档文字，无匹配代码）。
- **验证**：合并后在零缓存全新构建中 `test_ops_scripts.py` **37/37 OK**、3 个 C++ 目标全过（除已知 `test_allday`）、`nm -D` 为 0、`bash -n` 与 `py_compile` 通过、`deploy-futu.sh` 明文密码计数 0。

---

## 2.F 已合并组明细：W1-R（风控 / Closeout 真平 / 强平收敛 / 组合与套利）—— 已合并入主仓

合并文件（26 改 + 1 新 = 27，`OUT_OF_SCOPE_COUNT=0`、`deleted=0`）：风控/closeout/组合/配置聚合 15 文件、`arb/` 管理/执行/桥 8 文件、`MonitorBridge` 2 文件、`test_futu_closeout_state.cpp`（允许范围内因时钟口径更新断言）与新增 `test_fix_closeout_risk.cpp`（37 个 TEST）。

- **CORE-02 Closeout 逐合约真平（`flattenPosition: true`）与 `hedge_delta_only` 显式分离**：`FIXED`（真平逐腿逻辑已落；`StrategyCoordinator` 旧 `:652` 夜盘恢复死锁块替换与 `pause_quoting`/phase 联动在 Wave 2 C）。
  - `CloseoutExecConfig.hedge_delta_only` 默认 `false`（默认逐合约真平，旧 anchor-delta 仅显式 opt-in）；逐合约 `ContractFlattenTask` 按自身 `position - target` 独立算方向与剩余量，下单只走 `submitExitLong`（平多 `stra_exit_long`）/`submitExitShort`（平空 `stra_exit_short`）纯平仓接口，绝不 `WOT_OPEN`；`isToday` 对 `CM_CoverToday` 失败交替尝试今/昨，mock/null 安全降级。
  - 防超平：实时 `|position-target|` 差额扣除去重后的有效在途（本地跟踪 ∪ Router 含 pending 未终态单）再发单；完成判据为**全部合约** `|position-target|<0.5` 且无有效在途（修复旧逻辑只看组合 delta 导致 `(10,-10)` 或 `MA701=0/MA705=-6` 直接假 COMPLETED）。
  - 在途超时（默认 5s steady）撤 closeout 源并在 2s 撤单宽限后强制释放占额进入重估，绝不死等；无效 `localid` 不置 inflight 走 200ms 退避；提供 `notifyOrderTerminal`/`notifyCloseoutOrderEvent`/`notifyEntrustFailed`（Wave 2 S 在 `onEntrust`/`RISK_HALTED` 早退前接线）。
- **CORE-02 相位与状态复位解耦、`forceFlat` 让位黑洞**：`FIXED`。
  - `FutuRiskMonitor`：`isCloseoutActivelyFlattening`（仅 5 活跃态，含 `TRIGGERED/RETRYING`）、`isCloseoutActiveForMmPause`（MM 停报直到跨 section 复位）、`isCloseoutFailedFinal`、`closeout_unresolved_final` 快照字段与 `markCloseoutUnresolvedFinal`。
  - `CloseoutOrchestrator`：白盘 `COMPLETED` 不再每 tick `enterCloseout` 锁 `phase`；独立 `_day_closeout_done` 防当日白盘重触发；进入夜盘 21:00 开盘窗（或次日 09:00 兜底窗）且无 halt 时自动 `resetCloseout` + 幂等 `exitToQuoting` + `consumeSessionResumeReady` 单次信号；夜盘 `COMPLETED` 后到次日 09:00 前不提前恢复（22:00/22:58/23:05 均保持）；`resetCloseout` 同步清陈旧 `night_closeout_done`/`_quoting_paused` 防次夜被屏蔽。
  - `RiskCoordinator` HALT cancel 豁免、forceFlat defer、halt escalation 三处全改 `isCloseoutActivelyFlattening()`，closeout 一完成强平不再永久让位。
- **CORE-11c Closeout 时钟三域混算**：`FIXED`。RM `mark*` 与 `checkCloseoutRetry` 内部统一 `monotonicNowMs()`（`steadyNowMs()`，忽略外部混杂参数并保留注入测试接缝 `setMonotonicClockForTest`），同态重复 `markFailed` 不重复累加 `retry_count`；`CloseoutExecutor` 全部超时/deadline/退避用 steady 域（`close_time_ms` 一次性换算 steady deadline 正确处理跨午夜）；Orchestrator `snap.timestamp_ms` 统一线性 ms-of-day 仅展示。测试验证交替传 `1.75e15`/`1.79e12` 也不提前重试烧预算。
- **§6.5 Closeout 残余与 3131 深砸价**：`FIXED`。
  - tick/timer 发单前统一交易时段门（非交易时段只跟踪在途/超时/完成，不发单）；非交易时段 `FAILED` 有残仓或预算耗尽时经 `markCloseoutUnresolvedFinal` 发一次带 `sid` 的 `CLOSEOUT_FAILED_FINAL` 并置终态标志（UI 经 `risk_alert` 文本标红）。
  - `zero_fill_reject` 改含 `pending_cancel` 查询 + `wasSelfCancelledOrder` + `isTradingHalted` 区分，真拒单只认 `onEntrust(false)` 经 `notifyEntrustFailed` 明确标记的集合（防误标 MM 单），主动撤/FAK 余量不烧 retry；拒单立即释放 inflight。
  - `CloseoutExecConfig` 补 `max_batch_size=20`、`settle_quiesce_ms=200`（loader 映射在 Wave 2 S）并新增 `hedge_delta_only=false`、`max_slip_ticks=20.0`、`inflight_timeout_ms=5000`、`retry_backoff_ms=200`。
  - 脏盘口：`FutuPortfolio::onTick` 对 `bid1/ask1` 加 `>0`、`bid<=ask`、相对参考价偏离 ≤5% 过滤（5s 限频 WARN 保留旧有效盘口，抓住 3131 对 3392 的 7.7% 偏离）；发单价 `computeProtectedExitPrice` 卖平取 `max(price, ref - max_slip*tick)` 下限地板、买平取 `min(price, ref + max_slip*tick)` 上限天花板（实测脏盘口下发出 3372 而非 3131），且盘口脏价不污染 mid 参考。
- **CORE-12 强平/减仓纯平仓、持续收敛与诚实返回量**：`FIXED`。`RiskLiquidator::reduceContract`/`forceFlatAll` 与 `checkTakerReduce` 全部改走 `submitExitLong/Short`（按 `position` 正负选平多/平空，价格取有效盘口回退 `last` 绝不 `AT_Open`）；拦截/无有效 id 返回 `0.0` 不谎报计划量；`bid1/ask1` 有效即可定价不因 `last=0` 遗弃腿。`RiskCoordinator` `_pending_force_flat` 在 halt 各早退前每 ≥500ms 持续扣除 `RISK_REDUCE` 在途补平直到归零（closeout 活跃时安全让位、一停即接管；非交易时段限频告警不强发）；`checkTakerReduce` 短冷却 `cooldown_ms`（默认 200ms）与 `candidates` 成员复用去每拍 malloc。
- **CORE-12c ARB EMERGENCY 与组合止损口径**：`PARTIAL`（R 侧组件已落，投递 `_cb_mtx` 队列与 handler 接线在 Wave 2 S）。
  - `ApplicationDeps.arb_emergency_handler` 回调字段已加；`SpreadArbitrageManager` 告警回调移到 `_pair_states_spin` 锁外执行，EMERGENCY 边沿闩锁去重与消除自动 rearm；`disable()` 只停新信号 `_halt_new_signals` 不停风险监控（`updateRiskMonitoringOnly` 持续算净亏/drawdown）。
  - 复核纠偏（重要）：原 `portfolio_stop_loss` 用的是**峰值回撤 peak-to-current**（早盘 +10 万盈利回吐到 0 也会当 10 万回撤触发 EMERGENCY，且重启 peak 清 0 失真）。现改为**对 0 净亏口径** `max(0, -(unrealized+realized))` 止损（`>0.8*stop` CRITICAL、`>stop` EMERGENCY），drawdown 仅作遥测；单测验证 +10 万→0 或 +10 万→-5 万（drawdown 15 万）不误触发，真实净亏 -11 万触发。`_portfolio_peak_pnl` 未持久化风险因不再参与硬止损判定而消除。
- **CORE-12d `preclose=0` 失真镜像日亏（采用已批准的纠偏口径）**：`FIXED`。`hasInvalidCloseBasis()` 时 `DAILY_LOSS` 数值熔断停报不触发（仅 60s 限频诊断日志，绝不 `pre_settle` 顶替、也不会让 Esunny 永久停报）；锚有效时正常触发 `DAILY_LOSS(CRITICAL)`；`_was_loss_triggered`/`_pending_loss_action` 在降级 REVERSIBLE 后仍保留亏损属性，`canRecover` 同时要求冷却期+恢复到 `pnl_recovery_ratio` 且低于恢复阈值线，修掉 30s 无因盲恢复连烧 `max_recovery_count`。恢复额外门 `setRecoveryExtraGate`（供 S 接 `!arb_manager->hasActivePortfolioStopLossAlert()`）。
- **CORE-09 告警桥与节流、B4-06/07 频控、B4-08 冷却与 `WARN` case**：`FIXED`。
  - `setAlertBridgeSink`（小锁拷 `std::function` 锁外回调，所有内部分发点已收窄 `_halt_domain_lock` 作用域）供 S 接到 UI 桥 `risk_alert`（含 `sid`）；`LOSS_CRITICAL`/`EXPOSURE_BREACH` 边沿首发 + 持续 60s 节流 + 恢复重置。
  - 频控环 `MAX_TIMESTAMPS` 256→2048，`pruneRingAllItems` 清全部过期项不受非单调头影响；`max*=0` 统一不限速且不算除零利用率；`ORDER_RATE` 改 `max>0 && orders >= max`（Wave 2 C 删 `preCheck` rate 早退使 R8-a 可达）；新增 `recordCancelRequest()`（S 接到真实发撤请求处，Wave 2 同时移除撤成 ack 误记）与 `recordCloseoutOrder()`（CloseoutExecutor 发出有效单自动调）；`RiskCoordinator` 补 `case WARN`（边沿+5s 限频日志与计数）；`BLOCK_SIDE_*` 补 `rm.blockLong/Short()` 并在进入边沿幂等全撤存量说明理由。
- **B4-01 / §6.3 本地公式（非持仓匹配）与 P-4 锁去嵌套**：`FIXED`。
  - `reanchorPosBodAfterSync(tdate)` 每交易日只首次重锚 `pos_bod`（同日二次重连同保留 `pos_bod`/`day_cashflow` 重算 `daily_pnl`），单测验证早盘买 5@100 现价 110 日盈 +50 在盘中重同步后仍为 +50（原 bug 变 -400）；**未做** BOD 持仓磁盘持久化（持仓匹配/落盘边界不动）。
  - `onPositionUpdate` 同步重算 `unrealized_pnl` 与 `updateDailyPnL`；`hasInvalidCloseBasis` 补 `!_pos_sync_done` 与 `!close_basis_anchor_valid` 保守降级；`exposure()` 在 `last<=0` 回退中价/盘口估值；`resolveShadowStale` 显式解漂移（S 删除普通成交无条件 `clearShadowStale`）。
  - P-4 私有 `...Locked` 助手去嵌套锁与 `const char*` 线性比对零临时 string（锁进出 26–28 → ~10–12/拍），严格保持字段赋值顺序与浮点公式（复核纠偏：源码 `markToMarket` 本就写参数 `lastPrice` 并无 `mid` 字段，未按报告文字臆造 mid 写入）；2500 步固定种子随机序列与独立参照模型逐字段/聚合一致。
- **B4-09、§4.4 arb 自旋/原子、D1-06、C3-03 日志对齐等**：`FIXED`。
  - `SideFillBreaker` 手数累计（`onFill`/`onSideFill` 尾参 `qty=1.0` 默认兼容旧调用，S 传真实成交手数 `vol`），`max_window_qty` 独立字段与全方法锁保护；单测区分 5×2 手拆单不触发与单笔 50 手即触发。
  - `_intent_spin` 加 `_mm_pause` 与空意图原子计数 fast-path；`_enabled_atomic` 同步 `_config.enabled` 消除跨线程普通 bool 竞争；`AsyncArbitrageExecutor` 三处错参日志统一为可单测纯函数格式化（`formatAsyncArbSignalLog`/`formatOrphanLegLog`，明确 `hedge_leg2` 与真实参数值）；`LockFreeQueue.hpp` 经定位在策略根目录但非独占未改，人工核查 placement new/析构配对完整，GCC `-Wstringop-overflow` 属已知告警（注释说明，ASan 后续复核）；`pushTick` `_waiting` 门控唤醒（队列 >32 或等待态才 notify，`wait_for` ≤5ms 兜底，64 连发 ≤20ms 全部处理完）。
  - `ArbExecutionBridge` 去 `stra_get_undone` 改查 `Source::ARBITRAGE` 有效活跃单、过滤 `isValidLocalId` 与 `rate_limited`/`self_trade_blocked` 后才 tag/track（`[UINT_MAX]` 不入 tracker）；`MonitorBridge` 注释更新、方向未动（`trade_time` 14 位修在 Wave 2 S）。
  - `RiskResume::apply` 先 `rm.resumeTrading()` 成功再 `ts.resumeFromRisk()` 并带 `arb_manager` 一致性参数；`RiskCoordinator` 路径 A 改走 `RiskResume::apply`（`riskWiden` 复位/RM quoting/block 清理齐全，IRREVERSIBLE 前置拒绝 TS 不动）。
- **测试与主会话后续对齐**：R 新增 37 例全过，相关 76 例全过；R 指出的 2 个旧测试断言冲突已由主会话按正确新语义更新（`HaltDomainWSA.CloseoutInfoIsValueCopy` 用可控单调时钟测按值拷贝；`WorsenedDailyLossEscalatesToIrreversible` 用 `preclose=100` 有效锚真日亏 -50 触发 IRREVERSIBLE）。Ops 并行写的 `test_clamp_reduce_qty` 三个 `RiskLiquidator` 用例已由主会话升级为**真 `OrderRouter` + 记录型 `IUftStraCtx`**，直接断言走 `stra_exit_long/short` 纯平仓且 `stra_buy/stra_sell` 计数为 0、无效 `localid` 返回 0 不谎报、价格回退与全无效 skip。

---

## 2.9 阶段集成验收 #3（Wave 1 全量 6 组合并 + 主会话跨组对齐后）

- **Wave 1 全量合并零缓存全新构建**（`/root/audit_w1_all_clean`，`-j12` 从零编译）：`BUILD_RC = 0`；网关 CTest **3/3**；`test_hotparam_api.py` **16/16 OK**；`test_ops_scripts.py` **37/37 OK**；`node --check` rc=0；`TestUnits` 的 `TraderAdapter` 强 `T` 符号 = **0**；`TestUnitsUft` **20/20**、`TestUnitsCore` **52/52**。
- 主会话对 `test_clamp_reduce_qty.cpp` 做上述真实链更新后重跑全量 `TestUnits`（`< /dev/null` 独立 cwd）：**`Running 386 tests from 131 test cases. [ PASSED ] 385 tests. [ FAILED ] 1 test = test_session.test_allday`**。
- **Wave 1 总计 C++ 测试：458 个用例，457 PASSED，唯一失败为按用户边界禁改框架的 `test_session.test_allday`（`KNOWN-FRAMEWORK-BUG`）**。其余 Python 37+16、网关 CTest 3/3 全绿。

---

### 2.G 已合并组明细：W2-C（`StrategyCoordinator` 协调主链与相位/撤单维护不变量）—— 已合并入主仓

- **独占文件与边界核查**：`StrategyCoordinator.h/.cpp`、`EventDispatcher.h`、`PreTradeDecision.h`（核对无需改未改）、新增 `src/TestUnits/test_fix_coordinator_guards.cpp`；合并前 sha256 清单核验 `out_of_scope=0`、`deleted=0`。
- **逐条实施明细**：

| 条目 | 落地实现（位置/要点） | 对应测试（`test_fix_coordinator_guards.cpp`，30 个用例全过） |
|---|---|---|
| `CORE-01` 休市穿透与补挂硬门 | `processSectionBreak` 用当前墙钟/tick 正确时间源（实盘断供优先 `wallHhmmSecNow`）判 break，进入即置 `_section_break_active=true` 关闭补挂总开关；break 活跃 500ms 幂等补撤存量；`requoteAfterFill` 入口硬查 break / `isCloseoutActivelyFlattening`；删 `preCheck` 滞后 `tc.time_hms` 非严格覆盖分支；`resetSession` 清 `_section_break_active` 与 per-code 暂停集合 | `W2C_SECTION_BREAK` 6 例（`SecBefore` 10/30/60 参数化、11:29:45→11:30:02 断供穿透为 0、跨 13:30 边界恢复） |
| `CORE-07` 撤单维护前置与 zombie 不永弃 | 抽 `processCancelMaintenance` 放在 `processTick` **所有早退前**（非报价态 1s 外层节拍）；刷新 `retainZombieHalts` 存活集合、`escalateStaleCancels`、`reconcileSlotsWithTracker`；zombie `PERSISTENT` 每 30s 温和重探 + 60s `risk_alert` 告警（带 code/sid） | `W2C_CANCEL_MAINT` 6 例 + `W2C_ZOMBIE_PERSISTENT` 1 例（Stage0 closeout/break/halt/preCheck 早退下超时重撤照跑） |
| `CORE-07` `handleCancelReject` 两参实现 | 公开非虚 `void handleCancelReject(uint32_t localid, WTSCancelRejectType type)`（与 `S` 的 `on_cancel_reject` 转发 ABI 符号完全一致）：`WCRT_REJECTED_LIVE` 清 `pending_cancel` + 200ms 退避并立即尝试重撤一次（优先用缓存 ctx，无 ctx 安全清 pending）；`WCRT_ALREADY_TERMINAL` 不盲撤只本地对齐；`WCRT_UNKNOWN` 保持退避限频日志 | `W2C_CANCEL_REJECT` 3 例（含无缓存 ctx 安全路径） |
| `B4-06` 频控不截胡 `checkRisk` | `preCheck` 删除 `checkRateLimits` false 直接 `return false` 截胡路径，使 `checkRisk` 内 `ORDER_RATE` 分支与 R8-a 护栏可达；配 0 不限速 | `W2C_ORDER_RATE.PreCheckDoesNotEarlyReturnAndCheckRiskOrderRateReachesR8a` |
| `CORE-11d` closeout 时间输入与跨节恢复 | closeout 触发/相位用当前正确 HHMM/秒与交易 section 判定；删「必须夜盘 closeout done 且 >= 夜盘收盘才恢复」死锁；白盘 COMPLETED 夜盘 21:00 窗消费恢复信号恢复报价、夜盘 COMPLETED 保持到次日 09:00 | `W2C_CLOSEOUT_RESUME` 2 例 |
| §6.1 定价/skew/冷启口径 | `r_c` 分子改 `cs->delta()`（`position*hedge_ratio`）分母保持 `contract_max_delta`；无信号上下文 fallback 改 `half = 0.5*base_spread` 半宽；`cold_start` 阈值改独立 `cfg.cold_start_confidence`（不乘 `alpha_sensitivity`） | `W2C_QUOTING_INVARIANTS` 中 ColdStart 2 例、`SkewRCUsesContractDeltaOverSoftDeltaLimit`、`NullSignalContextFallbackUsesHalfBaseSpreadNotFullWidth` |
| §6.4 per-code MARKET/TOXICITY 与 `pause_quoting` | 新增 `_toxic_pause_codes`/`_market_pause_codes` 按合约集合：兄弟合约 normal tick 只动自己不清别人；进入集合撤该合约存量 MM 并拦新单；先更新 `_toxic_pause_active` 再切相位消除首拍滞后；消费 `res.pause_quoting` 撤该合约存量并停挂新单；`BLOCK_SIDE` 存量撤由 R 协同 | `W2C_PAUSE_PHASES` 2 例 + `PauseQuotingResultCancelsExistingAndSkipsNewOrders` |
| §6.7/节流/事件/影子观测 | `requoteAfterFill` 只读节流预检前移 + 仅在真挂出新单后 commit 节流窗（不空耗 500ms 额度）；`EventDispatcher` 空监听 O(1) 内联返回；`sampleHaltShadow` 移到 Stage 0/break 早退前；C 四个早退桶（closeout=4/break=5/preCheck=6/checkRisk=7）接 `recordEarlyExit` | `W2C_REQUOTE_THROTTLE`、`W2C_EVENTS_AND_SHADOW` 2 例 |

### 2.H 已合并组明细：W2-S（策略壳、运行时事件主链、模块装配与配置加固）—— 已合并入主仓

- **独占文件与边界核查**：`UftFutuMmStrategy.h/.cpp`、`FutuRuntimeOps.h/.cpp`、`FutuModuleAssembler.h/.cpp`、`FutuConfig.h/.cpp`、`FutuConfigLoader.h/.cpp`、`FutuConfigAudit.h/.cpp`、`ApplicationDeps.h/.cpp`、`FutuEnginePort.h/.cpp`、`FutuConfigValidator.h`、`FutuConfigMap.cpp`、`MonitorBridge` 相关壳内代码、新增 `src/TestUnits/test_fix_runtime_lifecycle.cpp`；合并前 sha256 清单核验 `out_of_scope=0`、`deleted=0`（后续主会话跨组 `raw_code` 回测恢复、cancel hook 接线与配置小修见主会话整合段）。
- **逐条实施明细**：

| 条目 | 落地实现（位置/要点） | 对应测试（`test_fix_runtime_lifecycle.cpp`，32 个用例全过） |
|---|---|---|
| §4.4 / `B4-11` 析构顺序、`_shutting_down` 与 arb 复活 | 调整成员声明顺序使 `_cb_mtx`/`_trading_state`/`_risk_monitor`/`_hot_mgr` 后析构、`_async_arb` 先析构；析构先 `stop`+join arb 与 timer（**不持 `_cb_mtx`**）再锁内收尾；全回调锁后首行查 `_shutting_down`；`onSessionEnd` 去锁内 `stop()/join` 改可恢复 `setEnabled(false)` 并撤本策略非 closeout arb 在途，下一 session 恢复 | `OnSessionEndNoJoinUnderCbLockAndArbRecoversOnNextSession`、`ShuttingDownEarlyExitsCallbacksAndRecordsBucket0`、`ChannelLostQueuedDuringBusyDrainByTimerFallbackLockDomain`（timer 兜底 drain Channel 域命令，`D1-09`） |
| `D1-03` / `B4-03` fail-closed 自救与 owner 表 | `init` 失败置 `_init_failed`、`on_init` 首行拦截 `_startup_aborted`（`canQuote`/发单恒拒）；未知 signal model 统一走 fail-closed 尾部 + 检查 `ApplicationDeps::validate`；`use_signal_aggregator:false` loader/assembler 双层拒绝；owner 表按实例精确清理防跨轮误报 | `StaticOwnerTableExactPerInstanceCleanupAcrossRounds`、`OnInitInitFailedSelfRescueAndHalfAssemblyFailClosed`、`UseSignalAggregatorFalseBothSpellingsRejectedFailClosed`、`UnsupportedSignalModelTypeUnifiedFailClosedTail` |
| `CORE-14` / `D1-02` 回测 RTTI 宿主与隔离、合约码分流 | `on_init` 用宿主 RTTI 强制 `_is_backtest`（早于装配），回测不启墙钟 timer、热参目录 `_bt` 隔离且不恢复实盘快照、`onSessionBegin` 不卡 `_pos_restore_pending`；loader 存 `raw_code` 并规范化两段+拒裸码，主会话在 RTTI 后装配前恢复回测 `ci.code=raw_code`、实盘两段码（修两段码回测 `No session info` 0 成交问题，见 §4.4）；`stra_cancel_all` 传下单原码 | `OnInitBacktestHostRttiForcesBacktestNoTimerIsolatedHotDir`、`SessionBeginBacktestAndLiveRestorePendingAndChannelSyncClearsStale`、`NormalizeTwoSegCodeRules`、`LoaderCodeNormalizeRejectBareAndMaxPosFallback` |
| `CORE-03` 拒单伴生/ERROR 闩锁/试探退避/首 ack | `onEntrust` 死单清理前移到 `RISK_HALTED` 早退前；4096 有界 FIFO `_recent_reject_ids` 识别拒伴生 `isCanceled` 回报（跳过撤速率、`CANCEL_TO_ACK`、MM 补挂与 `onLegCancelled` 残腿回调）；仅在非 ERROR 时写 `_quoting_paused_since` 进闩锁；`_error_pause_streak` 独立退避，试探恢复置 `_order_error_count=threshold-1`；首个正常 MM `on_order` 喂 `ORDER_TO_ACK`（去重，配 `place_steady_ns`）并清错误计数；`QuoteToFill` 与 `CancelToAck` 用单调 steady 钟 | `RejectThenLateCancelSingleCountNoCancelRateNoRequote`、`ErrorLatch1050RejectsPausedSinceUnchangedProbeAndStreakBackoff`、`EntrustCleanupInRiskHaltedAndCloseoutRejectRelease`、`RejectCompanionSkipsArbOnLegCancelledDifferential`、`FirstMmOrderAckRecordsOrderToAckOnceAndClearsErrorCount`、`AckDedupAcrossBacktestEntrustTrueAndOnOrderAndCancelToAckSteady`、`QuoteToFillUsesMonotonicPlaceSteadyNs` |
| `CORE-07` / `CORE-01` 壳层事件与撤单清理 | `on_cancel_reject` override（`_cb_mtx` 内转发 `coordinator->handleCancelReject`）；`onChannelReady` 只在 `stra_cancel` 返回 true 时记撤单请求、false 不强清槽；`onChannelReady` arb enable 按 `isTradingHalted` 一次性设置；撤单速率只在真实发撤请求处记 `recordCancelRequest()`（含 Quoter/Router hook 由主会话装配接线） | `CancelRejectLocksAndDelegatesToCoordinatorOnly`、`OnChannelReadyCancelFalseKeepsSlotsAndTrueRecordsRequest` |
| `CORE-09` 告警桥与频控/性能埋点 | `setAlertBridgeSink` 把 RM 节流后告警推到 `_ui_bridge.pushEvent("risk_alert", ...)` 带 `sid` 与 `CLOSEOUT_FAILED_FINAL` 关键字；`setStrategyTag(id())` 给 `[PERF] kpi` 带 sid；`_tdspi_logs_dropped` 先 load 后 exchange；壳早退桶 0 接 `recordEarlyExit`，锁等/全 `on_tick` 计时接线（已 grep 核实） | `RiskAlertBridgeSinkPushesRiskAlertWithExpectedKeysAndFailedFinal` |
| `CORE-12` ARB EMERGENCY 与账本/基线防御 | EMERGENCY 投递 `_cb_mtx` 命令队列统一执行（全撤 MM、撤非 closeout router 在途、停 executor、`manager->disable` 保留监控）；恢复需 `hasActivePortfolioStopLossAlert` 消除且 manager/executor 同步 | `ArbEmergencyConvergesToCommandQueueAndBasisAndIrrevRules`、`ProcessTradeFillDoesNotClearShadowStaleOptimistically`（`§6.3` 普通成交不乐观清 shadow_stale） |
| `§4.4-2` / `§4.6` 热参 drain 与快照冻结 | `drainLiveHotParamsLocked` 先循环执行收集回执、先 `publishParamStateToBridge(true)`+`wakeIo()` 再逐条 `pushParamAck`（单批上限防长批占锁）；timer 快照判断改距上次成功快照 >300ms 且 `!_channel_ready` 时也发快照；`on_init` 参数发布在 `_cb_mtx` 内且 timer 最后启动 | `DrainLiveHotParamsPublishesNewStateBeforeAck` |
| `C3-01/05/06` 配置读取与装配映射 | `FutuConfig::readBool/readUInt32` 全串校验防负/溢出/NaN；删 5 个零调用死 helper（68 行）；`latencyThreshold` `isfinite` 守卫；审计数组 >32 打 WARN；`MonitorBridge` `trade_time` 14 位 `YYYYMMDDHHMMSS`；`dayCloseTime` 只统计非夜盘段；`closeout` `maxBatchSize`/`settleQuiesceMs`/`maxSlipTicks` 映射；`coldStartConfidence` 与 per-code tick_size 注入校准器（含别名）；`setStaticContractMaxDelta`；`maxPosition<=0` 回落非零默认；套利 loader 失败强制 `enabled=false` + FATAL | `ConfigReadBoolHardened`、`ConfigReadUInt32Hardened`、`ConfigPerfLatencyNegativeNoWrapAndReadDoubleNaN`、`ConfigAuditLargeArrayTruncationWarnOnly`、`MonitorBridgeTradeTime14DigitsExact`、`SpreadArbLoadFailDisablesArbAndLegCodesNormalized`、`AssemblerColdStartCloseoutTickSizesDayCloseAndPerfTag` |
| `CORE-06` / `CORE-11b` LeadLag 零量与线性时间 | `handleLeadLagPush` 去 `tick->volume()>0` 门直接传 `linearMsOfDay(tick->actiontime())`；`_wallclock_hhmm` 改 `localtime_r` 墙钟 helper | `LeadLagPushRunsWithZeroVolumeAndFiltersNonAnchor` |

### 2.I 主会话跨组整合与收尾补丁（全部在各组合并后落主仓）

1. **`raw_code` 回测原串恢复**（`FutuConfigLoader.cpp`、`ContractInfo.raw_code`、`on_init` RTTI 后装配前恢复）：修 S 把 `ci.code` 一律转两段导致回测 `No session info` 0 成交；loader 单测保持原断言全过。
2. **B4-10 zombie SLA 纠偏**：S/O 曾把末次 ack 宽限压掉使预算变 ~7s（或 0ms ack 窗口），主会话恢复**原 15s SLA**（1s/2s/4s 退避 + 末次 8s ack 宽限）只改误导注释，原 `test_v20_8_latch_batch` 全过。
3. **`is_my_order`/持仓匹配零触碰**：未实现 `POSITION-DRIFT`，未改 `on_position`/`position.membin`/账户平仓封顶口径，清理/重启脚本不加柜台净仓硬闸（`test_ops_scripts.py` 含专门防回归用例 `test_no_position_match_gate_in_cleanup_scripts`）。
4. **规范归一化兼容**：`normalizeTwoSegCode` 兼容 `INE.ec.2607`（末段纯 4 位数字时拼回 `seg2` 得 `INE.ec2607`）；`SpreadArbitrageManager.cpp` 改 `onLegActionTime`；`SpreadArbitrageManagerInit` 补 `maxDivergenceZscore` 非零/`isfinite` 守卫；清理 `pairsTrading` 空 `if` 假接线并在 yaml 标注「预留未接线」。
5. **`checkHardPositionRisk` 耦合解耦**：把 `side_pause` 与 `pending_drain` 检查移到 `cs->max_position <= 0` 早退之前（原逻辑 `maxPosition` 未配非正值时会连带跳过同侧熔断与 pending drain），`max_position > 0` 只闸净持仓硬顶 `halt_quoting` 自身。
6. **`tradingDateOf` 夜盘归属与周末边界**：夜盘归属阈值由 `hhmm>=2100` 提前到 `>=2000`（使 20:40 启动 seed 与 21:00 后 flush 落同一归属交易日文件，消除断档），并用 `futu::civilDaysFromYmd` 跳过周六/周日（周五夜盘落周一；法定节假日跳过仍依赖框架日历，标注为近似）。
7. **测试真测化与生命周期修复**：`test_clamp_reduce_qty` 重写为真 `OrderRouter`+mock `IUftStraCtx` 纯平仓断言；`test_v9_r6a`/`test_v20_9_halt_monitor`/`test_v8_r5_fixes`/`test_theta_grid` 假绿/陈旧断言对齐（`test_theta_grid` 合成数据自测不再空转假 PASS）；Quoter/Router `setCancelRequestHook` 独立于 `use_performance_monitor` 装配接 `recordCancelRequest`；文档 `TODO.md`/`docs/FUTU_OPS_MANUAL.md` 告警 jsonl 持久化状态同步。
8. **ASan 抓获的测试辅助析构 UAF 修复**：`test_v8_r5_fixes.cpp`、`test_v8_r1_p0.cpp`、`test_v10_r7a.cpp` 的 `TmpDirCleaner` 原在析构函数体调用返回局部 `static std::string` 引用的 `tmpDir()`（跨 TU 静态析构顺序导致退出清理读已释放字符串），改为成员按值持有 `std::string dir_path = tmpDir();`，ASan 复验退出码 0（见 §4.3）。

---

## 3. 报告全部问题逐项复核与落地总表（逐项对账索引）

> 本表逐条覆盖原报告 `CORE-01~14`、`D1-01~10`、§4.1~4.6、§5.2 `C3-01~07`、§5.3~5.5、§6.5 `B4-01~11`（注 `B4` 表在 §6.6）、§6.7、§7.3~7.6 `P-1~10`、批次 5 `F-1~F-9` 及 §10 外部资源项。
> 详细实现文件/函数与单测证据见 §2.A~2.F 各组明细及本文件 §4 集成验证记录。标签定义见文首 §0。

### 3.1 核心问题 `CORE-01` ~ `CORE-14` 总表

| 编号 | 复核结论 | 落地状态 | 落地位置与证据 / 边界说明 |
|---|---|---|---|
| `CORE-01` 休市撤单被补挂自产跨休市残留单 | 成立（线上 `11:29:51` OrderRef 20955–20958 铁证；GFD 日盘 15:00 作废由用户指出并经批次 0 实测 `working orders=0` 确认，但盘中跨午休属实） | `FIXED` | `StrategyCoordinator`（C）：墙钟/tick 正确时间源判 break、break 活跃 500ms 幂等补撤、`requoteAfterFill` 入口 break/closeout 硬门、删 `preCheck` 滞后非严格覆盖；`FutuRuntimeOps`（S）：撤单终态补挂仅限非拒伴生 MM 单。单测 10/30/60s `SecBefore` 参数化 + `11:29:45→11:30:02` 断供穿透为 0 全过（`test_fix_coordinator_guards.cpp`）。 |
| `CORE-02` 收盘 anchor-delta 假平仓开新仓、四腿留仓、白盘 COMPLETED 锁相位、强平永久让位 | 成立（14:58 线上四腿 `-1/+1/+1/-1` 铁证） | `FIXED` | `CloseoutExecutor`/`CloseoutOrchestrator`/`FutuRiskMonitor`/`RiskCoordinator`（R）：默认逐合约按 `position-target` 真平走纯平仓 `submitExitLong/Short`（`stra_exit_*` 固定 `WOT_CLOSE/CLOSETODAY` 无 `AT_Open`），`hedge_delta_only` 独立默认关；完成需全腿达标且无在途；白盘 COMPLETED 不锁相位、21:00 夜盘窗自动 reset+恢复报价、夜盘完成到次日 09:00 才恢复；`forceFlat` defer 只用 `isCloseoutActivelyFlattening`。单测 `(6,-1)`/`(0,-6)`/`(10,-10)` 与跨节恢复全过。线上部署待窗口（见 §5）。 |
| `CORE-03` EC 60s `ERROR-PAUSED` 死循环、拒单双回调假撤自激 | 成立（线上 EC 14:05–15:33 2040 拒单/42 次 ERROR 铁证） | `FIXED_STRATEGY_SIDE` | `FutuRuntimeOps`/`UftFutuMmStrategy`（S）：清理前移不受 `RISK_HALTED` 早退截断、4096 有界 FIFO 拒伴生 `localid` 跳过撤计数/补挂/`CANCEL_TO_ACK`/`onLegCancelled`、进 ERROR 闩锁（已 ERROR 不重刷 `_quoting_paused_since`）、`_error_pause_streak` 独立退避、试探恢复 `_order_error_count=threshold-1`、首 `on_order` 正常 MM 回报喂 `ORDER_TO_ACK` 并清错误计数。框架 `TraderAdapter` 双回调源头 `EXCLUDED_FRAMEWORK`（已策略纵深防御）。EC `base_qty` 尺码参数未擅自改（待用户批调 1~2）。 |
| `CORE-04` 跨版本单 `.so` 混用 vtable 越界与 ABI 预检错方向、危险部署脚本 | 成立（线上自洽拼装但单库回滚/单换 RFQ 插件必炸） | `PARTIAL`（脚本/打包/网关自证已全修；`Includes/UftStrategyDefs.h` 槽位顺序属禁改框架未移） | 脚本/打包：`esunny_cleanup/build.sh` 改 SPI 槽数与 RFQ 特征一致性预检；新增 `build_futu_release.sh` 5 件套不可分包含 manifest/sha256/停机原子替换；`deploy-futu.sh` 明文密码清零且默认阻断、`manage_linux.sh` 默认阻断；`wt_runner_start.sh` `LD_LIBRARY_PATH` 根目录引擎库优先。网关侧 vtable 自验 104 槽 diff=0。框架 `UftStrategyDefs.h` 的 `on_cancel_reject` 中插槽为 `EXCLUDED_FRAMEWORK`，已写入 `AGENTS.md` 红字警示「禁止 12-20 前后单库混用 / 禁 RFQ 新插件配旧引擎」。 |
| `CORE-05` `_active_indices_buf.clear()` 被注释吞掉 O(t²) 与跨合约错 mid | 成立（`git blame` 29b40aa29 引入，微基准随调用次数线性退化） | `FIXED` | O 删除缓冲成员直扫 `_active_by_code[code]` 并防御 code 一致，10 万次交替调用无累积且跨合约中价互不污染（单测通过，O 相关 38 项全过）。 |
| `CORE-06` `ParserEsunny` `volume=0` 致 VPIN 全死稀释毒性分、LeadLag 时间恒 0 | 成立（上游 `volume` 恒 0 已排除脏值） | `FIXED_STRATEGY_SIDE`（行情网关 `ParserEsunny` `EXCLUDED_FRAMEWORK` 未动） | T+S 策略层按合约 `totalvolume` 差分（回落/跨日重置防下溢）、`!vpin_ready` 权重不归零稀释、默认 `modules.toxicityDetector.vpinShadowOnly=true` 只观测真实 VPIN/score（提供观测 getter）不触发硬停（防未校准 0.60 直接熔断），LeadLag 调用改 `updateLeadContractActionTime` 去 volume 门并修 gap valid/maxAge=3000。 |
| `CORE-07` 撤单托管关键窗口停摆/3 次永久放弃、`on_cancel_reject` 空转、盲清槽/档位 wedge | 成立（11:29 `85002` 撤拒与残留跨午休吻合） | `FIXED_STRATEGY_SIDE` | C `processCancelMaintenance` 提至 `processTick` 所有早退前（非报价态 1s 外层节拍+内部退避）；O Router 检查 `stra_cancel` bool 且超 max_retries 后 10s 降频守护永不放弃；S 覆写 `on_cancel_reject`（`_cb_mtx` 内分发 C `handleCancelReject` 按枚举处理 `REJECTED_LIVE` 清 pending+重撤、`ALREADY_TERMINAL` 不盲撤等终态）；`onChannelReady` 不再 untrack 活单盲清槽、改按撤失败 1s 重扫；Quoter `reconcileSlotsWithTracker` 收敛失配槽；zombie PERSISTENT 30s 温和重探+60s `risk_alert` 告警。网关 `EsunnyOrderTracker` 撤拒改 500ms 去抖可再报（G）。`TraderAdapter` 内 Z1 分支死代码等 `EXCLUDED_FRAMEWORK`。 |
| `CORE-08` `UINT_MAX` 哨兵穿透致档位死锁/假 zombie/closeout 死等 | 成立（今日线上 0 次未爆发，机制代码核实可达） | `FIXED_STRATEGY_SIDE` | 新增 `OrderIdUtils.h` `isValidLocalId`，O/S/R 在 Quoter、Router 四入口、Tracker `trackOrderInternal`（拒 0/`UINT_MAX` 与重复 id）、ArbBridge、RiskLiquidator、Closeout 全链过滤；closeout 仅在 `sent_qty>0` 置 inflight 且 5s 超时撤+2s 宽限释放，拒单立即释放。框架 `TraderAdapter`/`UftStraContext` 源头 `UINT_MAX`/`undone` 不回滚 `EXCLUDED_FRAMEWORK`。 |
| `CORE-09` 策略告警进无消费者 nanomsg 黑洞、最终失败与将重试 UI 不分、告警无节流、来源串线 | 成立（实测 `/tmp/wt_futu_mm.ipc` 仅 LISTEN 零连接） | `FIXED`（公网 HTTPS 归 `EXTERNAL_OPS`） | RM `setAlertBridgeSink` 在节流后桥接 `broadcastAlert`/`broadcastRiskAlert` → S 装配接到 `_ui_bridge.pushEvent("risk_alert", code=type, text="sid=<sid> ...")`，前端已按 `etype=risk_alert` 合并显示与解析 sid；`CLOSEOUT_FAILED_FINAL` 事件标红+横幅，`isCloseoutFailedFinal()` 边沿补推；`LOSS_CRITICAL`/`EXPOSURE_BREACH` 边沿首发+60s 节流。Python `watchdog_alerts` 落盘 `logs/watchdog_alerts.jsonl` 回放、透传 `source`/`project` 并提供 `futu_watchdog_alerts`，前端默认过滤期权来源可勾选显示；脚本告警均带 `source`/`project` 并 POST `:8080/wd/alert`。 |
| `CORE-10` 重启脚本裸杀不对账/登录检测恒失效、看门狗回潮与周末写反、对账与 CSV 脚本天天错报 | 成立（线上实测 `$START_LOG` 0 行登录、`reconcile.log` 拿 `ao` 报 MISMATCH） | `PARTIAL`（脚本与 C++ 全部已修；线上 crontab 行与持仓硬闸按边界未改） | 见 §2.E：`wt_restart.sh`、`channel_watchdog.sh`（含 `sync_ops_scripts` 防回冲）、`reconcile_journals.py`（含 `info` 日志级别豁免防新误报）、`convert_trades.py`、S 修 C++ `trade_time` 14 位（`buildMonitorTradeTime`）。**按边界未做**：持仓匹配硬闸 `SKIPPED_BY_RULE`；未擅自改线上 crontab（多余每分钟转 `ao` 行、`channel_watchdog` 周日 `1-5,7` 调整留窗口人工执行，已写入运维手册与 README）。 |
| `CORE-11` 时间编码系统性混用（11a/11b/11c/11d） | 成立（`1.750569e15` 怪数与线上逐分吻合） | `FIXED`（个别日历边界注明近似） | 11a：`FutuTime.h` 公历 `civilDaysFromYmd` 替代 `YYYYMMDD` 直乘，跨月跨年连续；11b：`MarketDataContext` 入口一次 `linearMsOfDay` 使 OFI/Momentum/Vol/TradeFlow/Inferer 自动线性，CrossLeg `onLegActionTime` 与 LeadLag 线性域；11c：RM closeout 内部 `steadyNowMs()`（可注入测试钟）忽略外部混杂时间、Executor 全 steady、Router grace 同域 `_now_ms`；11d：C `tc.time_hms/secs_in_min` 改当前正确 HHMM/秒、`preCheck` 滞后非严格覆盖删除、timer IDLE 经 `onTimer` 同源触发判定与时段门、S `isOrderSubmissionAllowed` 实盘用 `wallHhmmNow()`（`localtime_r`）。`tradingDateOf` 夜盘阈值改 `>=2000` 并跳过周六/周日（周五落周一），**法定节假日日历跳过仍依赖框架 holiday 表（注明为近似，不夸大全节假日历精确）**。 |
| `CORE-12` 强平/减仓 `AT_Open` 反向开仓、一次性弃腿、ARB EMERGENCY 空转、H1c 后 30s 自恢复烧预算 | 成立（14:58 closeout `Opening short 1` 实证同源机制） | `FIXED_STRATEGY_SIDE`（引擎侧 `tick->price()<=0` 计算属框架 `EXCLUDED_FRAMEWORK`） | `RiskLiquidator`/`Closeout`/`checkTakerReduce` 全改纯平仓 `submitExit*` 且返回真实有效手数；`_pending_force_flat` 持续收敛补平未平腿；ARB EMERGENCY 投递 `_cb_mtx` 命令队列执行全撤 MM+撤非 closeout router 在途+停 executor+`manager->disable`（只停新信号保留监控），止损口径改对 0 净亏消除「盈利回吐误触发与 peak 重启清 0」；恢复需 `hasActivePortfolioStopLossAlert()` 消除且 manager/executor 同步；锚无效镜像日亏不数值熔断、loss halt 恢复需回落阈值防 30s 烧预算。引擎 `UftStraContext::on_tick` 未判 `tick->price()>0` 更新 `_dynprofit` 属 `WtUftCore` 禁改框架（策略 `FutuPortfolio` 已有 `>0` 守卫）。 |
| `CORE-13` 热参 6 项安全门缺口 | 成立（逐行核实） | `FIXED` | 见 §2.D/§2.A/§2.F/§2.W2：bounds 与最小全宽硬门、`allow_risk` 值变化拦截 `restore_state`/`undo_last`/`set_params`（仅 `reset_to_base` 收敛基线豁免审计）与启动快照主/.bak 硬门拒绝不先刷组件、`base_qty` 整数 ≥1（loader 静态与热参显式覆盖同约束、Quoter 整数化一致）、`GLFTParams.portfolio_max_delta` 同步回读、`contract_max_delta` 未覆盖时按合约静态值保留、`overridden` diff、`ref_version` CAS、drain 先推 state 后 ack 并 `wakeIo()`、前端 `changed` 确认按钮。 |
| `CORE-14` 回测失真与测试假绿/ODR 混链 | 成立（并**追加实证新根因**：`UftMocker:982` 调 `HftMocker.cpp` `splitVolume` 每次撮合 `srand(time(NULL))` 随机拆成交量——纠正原报告「srand 与 UFT 无关」的判断） | `FIXED_STRATEGY_SIDE` + 测试工程 `FIXED`（`WtBtCore/UftMocker` 本体 `EXCLUDED_FRAMEWORK`） | 策略层：RTTI `isLiveEngineContext` 强制 `_is_backtest`（回测漏配 `isBacktest` 自动纠正，实盘误配 true 也纠正）、热参快照 `_bt` 目录隔离且不恢复实盘覆盖、回测不启墙钟 timer、回测 `onSessionBegin` 不卡死 `_pos_restore_pending`（不伪造 `pre_close`）、`stra_cancel_all` 传 `quoter->config().code` 下单原码、`ArbBridge` 去 `stra_get_undone`、回测 `ci.code` 恢复 yaml 原串兼容 `HisDataReplayer` 三段 pid 约定（实盘两段码保证 `TraderAdapter::getContract` 正确）。测试层：`TestUnits` 拆出 `WtCore` 到 `TestUnitsCore`、`TestGTest` 独立、`nm` 强符号 0、去恒真/空转假 PASS、`getchar` 仅 TTY、临时目录 PID 隔离、`test_allday` 标 `KNOWN-FRAMEWORK-BUG`。框架 `UftMocker` FAK 当 GFD、profit=0、`splitVolume` `srand` 等须框架授权修；已用 `LD_PRELOAD` 固定 `time(NULL)` 证明新策略逻辑回测逐字节可复现（见 §4.2）。 |

### 3.2 维度一补充问题 `D1-01` ~ `D1-10` 总表

| 编号 | 复核结论 | 状态 | 说明与位置 |
|---|---|---|---|
| `D1-01` `UftStraContext` `_order_ids`/`_order_codes`/`_details` 锁外并发与先发后登漏单 | 成立（源码核实） | `EXCLUDED_FRAMEWORK` | 位于 `src/WtUftCore/UftStraContext.cpp` 禁改框架，未动；记入 `AGENTS.md` 已知外部限制，需后续框架授权加专用小锁与预登记。 |
| `D1-02` 合约码无归一化、`getContract` 裸码 `npos` 越界、注释谎称自动归一化 | 成立且**回测实证补充**：`HisDataReplayer` 用 `CodeHelper` 把两段码第二段当 pid → 回测若强转两段会 `No session info` 跳过全部 tick | `FIXED_STRATEGY_SIDE`（框架 `getContract` `npos` 守卫 `EXCLUDED_FRAMEWORK`） | loader 校验非空与段数并拒无点裸码（防 `npos`）；`on_init` 按 RTTI 最终宿主分流：实盘统一两段 `EXCH.CODE`、回测从 `raw_code` 恢复 yaml 原串以匹配 `HisDataReplayer` 中间 pid 查 session 与 mocker 订阅串；`stra_cancel_all` 传 `quoter->config().code` 原串；`config.yaml`/`spread_arbitrage.yaml` 注释与畸形示例已修正。框架 `TraderAdapter::getContract` 本身判空保护 `EXCLUDED_FRAMEWORK`（已被策略禁裸码防御）。 |
| `D1-03` `init` false 被 Runner 忽略、`id` 覆盖 delete 悬垂 UAF、半装配继续跑 | 成立 | `PARTIAL`（策略自救已全修；`UftStrategyMgr`/`WtUftRunner` 框架侧 `EXCLUDED_FRAMEWORK`） | S `_init_failed`/`_startup_aborted` 置位、装配失败统一 fail-closed 尾部检查 `ApplicationDeps::validate` 返回值、owner 表精确清理防 A 失败误删 B；`use_signal_aggregator:false` 双层拒绝。Runner 检查 `init` 返回与 `id` 拒覆盖属 `WtUftRunner` 未改（已入 AGENTS 外部限制）。 |
| `D1-04` `membin` 容量无守卫/`mannual.yaml` 4 bug | 成立（`mannual` 真键为 `direct`/`openprice`） | `EXCLUDED_FRAMEWORK`（C++）+ 脚本工具 `FIXED` | `UftStraContext` membin 未改；Ops 新增只读 `validate_mannual.py` 严格按真实键预检（显式拒绝只写 `direction` 的假多仓输入）并写警告说明空洞槽位与改名吞文件风险，37 项脚本测试覆盖。 |
| `D1-05` `TraderEsunny` ready/快照链与 `ParserEsunny` 订阅/detached 线程 | 成立（网关部分已细化真因） | `PARTIAL` | 交易网关 `TraderEsunny` 部分 `FIXED`（G：`queryAccount` 首轮同步不节流与重连节流戳清零、`m_ay*` 收集门+互斥+detach+引用计数泄漏与析构释放修复）；`TraderAdapter` `AS_*` 严格顺序状态机与 `ParserEsunny`（行情网关）订阅/重连/detached `EXCLUDED_FRAMEWORK`；多品种 `mdparsers.yaml` 白名单要求已写入 `AGENTS.md` 外部限制。 |
| `D1-06` `stra_get_undone` 被 Arb 当在途判据 | 成立（线上 MM 挂单使 undone 恒正污染 arb） | `FIXED_STRATEGY_SIDE` | R 删除 `ArbExecutionBridge` 的 `ctx->stra_get_undone` 判据，改查 `OrderRouter` `Source::ARBITRAGE` 有效同价在途单（无 router 安全回退），单测验证账户 undone 污染不误吞 arb 信号。`TraderAdapter` `undone` 聚合口径本身 `EXCLUDED_FRAMEWORK`。 |
| `D1-07` `_order_codes` 只进不出、`MatchId==0` `TradeID="0"` 去重吞单、`doQuoteEntrust` 锁不齐 | 成立 | `PARTIAL` | `MatchId==0` TradeID 在交易网关 `TraderEsunny` `FIXED`（`OrderId#SerialId` 幂等唯一、降级确定性哈希、<64B）；`useBilateralQuote=false` 保持关闭并禁冲突校验（策略侧回避 `_known_localids` 与双边 tracker 问题）；`_order_codes` 清理与 `TraderAdapter` 内锁/Z1 不可达分支 `EXCLUDED_FRAMEWORK`。 |
| `D1-08` GFD arb 腿录入 tracker 被 MM 10s/STALE 抢撤 | 成立 | `FIXED` | O `checkAutoCancel` 重试/STALE/zombie 只作用 `isMMOrder()`；arb 单保留统计与 STP 可见性但交 router/arb 自身 120s 超时链。单测通过。 |
| `D1-09` `ChannelLost` 在 `_cmd_executing` 占用时入队后无新 Td 回调永滞留 | 成立（代码链核实） | `FIXED` | S `closeoutTimerLoop` `try_lock(_cb_mtx)` 成功第一件事调 `drainPendingCommands(ctx, false)`（Channel 域，单飞 RAII 保护），断线命令 ≤200ms 兜底执行不再依赖新 Td 回报。单测 `ChannelLostQueuedDuringBusyDrainByTimerFallbackLockDomain` 通过。 |
| `D1-10` `TraderAdapter` riskmon 限速被注释、`EventNotifier` retain/release 不配平 | 成立（当前 MQ 重载零调用） | `EXCLUDED_FRAMEWORK` | 均在 `src/WtUftCore/` 禁改框架；策略自身频控链已在 B4-06/07 修复作兜底。 |

### 3.3 维度二架构子项（§4.1~4.6）逐条状态

| 条目 | 复核结论 | 状态 | 说明 |
|---|---|---|---|
| §4.1 两个 `friend` 读写 44 私有字段、`ApplicationDeps` 超集 Service Locator、双下单栈与两套频控 | 结构事实成立 | `DEFERRED_REFACTOR`（具体缺陷另列已修） | 纯属主/切片大重构回归面极大且无数值收益，本轮不整体搬移；其引出的具体 bug（`isCloseoutTriggered` 误用于 defer、rate 窗口不一致、双写冲突）均已在对应批次修复。 |
| §4.2 巨石函数未拆（`assemble`/`processQuoting`/`processTick`/`ArbBridge::onTick`/`checkRisk`）与 `checkRisk` 函数化台账掉单 | 成立（`checkRisk` 函数化在 L7207 计划有、实施记录两边漏列） | `DEFERRED_REFACTOR` | 不做高风险代码搬运；在 `AGENTS.md` 本轮完成记录中如实更正 `checkRisk` 函数化台账状态为「仍未拆分（非已完成）」消除管理漏项。 |
| §4.3 七套状态并存、恢复路径未完全收敛（路径 A 漏 `RiskResume::apply`、`onChannelReady` 先开后关 arb 窗口） | 成立 | `PARTIAL`（具体恢复路径 bug `FIXED`） | R `RiskResume::apply` 先 `rm.resumeTrading()` 成功再 `ts.resumeFromRisk()` 且支持 `arb_manager` 一致参数，路径 A 改走公共核；S 删除 `onChannelReady` 无条件 arb `setEnabled(true)` 并按最终状态一次设置；S `executeArbEmergency` 入 `_cb_mtx` 队列收敛跨字段写入；S `BLOCK_SIDE` 同步 `rm.blockLong/Short`（R 做）。七套状态整体合并与 `HaltGate` 粒度切换属 `DEFERRED_REFACTOR` 且 `HaltGate` 保持用户裁定 `legacy` 模式未动。 |
| §4.3 `halt_shadow` 采样在早退后盲区、`_section_break_active` 跨 session 不复位 | 成立 | `FIXED` | C `sampleHaltShadow` 移到 Stage 0 早退前；`_section_break_active` 与两暂停集合在 `resetSession` 清空。 |
| §4.4-1 自旋锁无 TTAS xchg 风暴、`_pair_states_spin` 锁内慢回调、`_intent_spin` 无 pause 与空集锁、锁内 `bilateral_stats` 同步写盘 | 前三项成立；`bilateral_stats` **复核部分纠偏**（已有 `_bilateral_io_backlog` 队列+节边界/5min 排空，非每拍写盘，但 flush 点在锁内做 5min 一次的 open/write/close） | `PARTIAL` | `SpinLockGuard`/`RecursiveSpinLock` TTAS+退避+内联去 PLT（O）；`_pair_states_spin` 锁外回调与 `_intent_spin` `_mm_pause`+空计数免锁（R）；`bilateral_stats` 原有 backlog 机制保留（仅 5min/节边界低频刷写，未额外引入线程避免停机 join 复杂度）。 |
| §4.4-2 `handleRiskAlert` 锁外改状态、`ToxicFlowDetector::_cache_dirty` 无锁、`on_init` 末尾发布参数状态无 `_cb_mtx`、timer 提前起跑 | 全部成立 | `FIXED` | S EMERGENCY 投递命令队列进 `_cb_mtx`；T `ToxicFlowDetector` 锁保护 `_cache_dirty` 与快照拷贝；S `on_init` 末尾在 `_cb_mtx` 内发布参数状态且 timer 挪到 `on_init` 最末尾（热参与 UI 就绪后）启动。 |
| §4.4-3 析构倒挂 UAF 链、`onSessionEnd` 锁内 join、B4-11 arb 线程死后不复活 | 全部成立 | `FIXED_STRATEGY_SIDE`（框架 `WtUftRunner` 停机顺序 `EXCLUDED_FRAMEWORK`） | S 四组逆序声明保证 `_cb_mtx`/`_trading_state`/`_risk_monitor` 后析构且 `_async_arb` 先于 `_arb_bridge`/router/TS 析构；析构先停 arb/join timer 再停桥最后锁内收尾；全回调 `_shutting_down` 早退；`onSessionEnd` 去 join 改可恢复 `setEnabled(false)` 下一 session 复活。框架层停机先 delete 策略后停源未改（已入 AGENTS 外部限制）。 |
| §4.5-1 新增品种链路、`port=0` CLI 断链与 `ui.token` 免密桥卡死 | 成立 | `FIXED`（CLI 与文档/脚本侧）+ `EXCLUDED_FRAMEWORK`（`ParserEsunny` 订阅黑盒） | CLI 读 `ui_bridges.json` 存活 pid 端口、`hello.auth_required` 免密不 `auth`、sid 核对、`stateDir` rollback；`convert_trades.py` 无参改扫活跃策略；`AGENTS.md` 明确写入「上游订阅由 `mdparsers.yaml` 白名单决定，`stra_sub_ticks` 只登记本地分发」的检查单要求。 |
| §4.5-2 进程级 static 串扰（`HotLogGate` 配置、`HaltGate::_mode`、owner 表残留、`ui_bridges.json` 跨进程写） | 成立 | `PARTIAL` | owner 表析构/init 失败精确清理 `FIXED`（S）；`HotLogGate` 计数 TLS 化但配置仍 static `PARTIAL`（O：`hit`/`configure` 静态调用点跨非独占文件，保留接口兼容，头注释已注明多实例配置限制）；`HaltGate` 按用户裁定保持 `legacy` 未切模式；`ui_bridges.json` 同进程已有 `g_uiRegMtx` 保护且生产纪律只允许单实例进程（跨进程 `flock` 属低频防御未加，如实记录）。 |
| §4.5-3 三套 `readBool/readUInt32` 漂移、开关多源覆盖、`modules` 白名单、`maxPosition` 0 跳过 `side_pause`、`dayCloseTime` 数组顺序依赖、`pairsTrading` 空块、安慰剂 `tickQueueSize` | 成立 | `PARTIAL`（大部分已修，少数安慰剂项如实列明） | `FIXED`：`FutuConfig::readBool/readUInt32` 加固且 Coordinator/Loader 统一调用、68 行死 helper 删除；`max_position<=0` loader 回落非零默认且 `checkHardPositionRisk` 的 `side_pause`/`pending_drain` 移到 `max_position` 闸前与硬顶条件解耦（主会话补修）；`dayCloseTime` 只统计非夜盘 section；删除 `pairsTrading` 空 `if` 并在 yaml 注明「预留未接线」；`coldStartConfidence` 装配单源读取。`未改项`：`asyncExecutor.tickQueueSize/orderQueueSize` 编译期模板常量属设计约束（保留现值，不再虚假承诺改数即生效）、`modules` 配置块白名单保留以兼容既有配置（不误报 unknown）。 |
| §4.6 writer 双连接收全量冗余流量/重复拉参/多策略 `controlToken`/免密 token 回落/快照冻结与 `md_age_ms` 冻结/503 语义/MonSvr `stradata` | 成立（`stradata` 消费者待用户确认） | `FIXED`（`MonitorBridge` 开关留用户裁定） | H：writer `want_market_data=false` 只收控制/参数帧；尊重 `hello.auth_required`；`param_state` 2s 兜底免重复 `get_params`；按策略 `controlToken`；`md_age_ms` 序列化时重算；503 提示可能已生效；`ref_version` CAS。S：timer 兜底按上次快照发布 >300ms 判断、`!_channel_ready` 早退前也发布状态快照防冻结。`MonitorBridge` `monitor.enabled` 生产保持原值未擅关（等用户确认离线复盘是否依赖 `stradata`）。 |

### 3.4 维度三代码质量与残留（§5.2~5.5）总表

| 条目 | 状态 | 说明 |
|---|---|---|
| `C3-01` 三套 `readBool/readUInt32` 漂移与 68 行死 helper | `FIXED` | `FutuConfig` 加固（`VT_Null` 回落默认、字符串 `strtoull` 全串拒负/超界、`readBool` 认 `1/true/yes`）、死 helper 删除、Coordinator lambda 统一走 `FutuConfig`。 |
| `C3-02` 多处除零/模零 SIGFPE 与 NaN 传导 | `FIXED` | `MarketMakingEnhancer` 非正 `max_excess`/NaN 守卫；MR `entry_z_threshold` 与 `maxDivergenceZscore` 除数 `>0`+`isfinite` 先清洗；频控 `max=0` 不限速不除零；`SelfTradeCalibrator` `minSamples=0` 回落默认；`ICWeightTracker` `%` 间隔非零收敛+取模处防御。 |
| `C3-03` Arb 紧急日志格式串/参数数量与顺序错位 4 处 | `FIXED` | R 抽成可测纯函数 `formatAsyncArbSignalLog`/`formatOrphanLegLog` 显式标签与参数一一对应，单测验证包含正确 `hedge_leg2` 与数值。 |
| `C3-04` `OrderRouter` 边界校验不全与小数手 | `FIXED` | 4 入口 `isfinite(price)&&price>0 && isfinite(qty)&&qty>=1` 校验 + `floor(qty)`，WARN 不污染 ERROR 计数。 |
| `C3-05` 负 double 转 uint64、审计 `i<32` 静默截断、`atof` 不查 `isfinite` | `FIXED` | `latencyThreshold` 先 `isfinite && >=0 && <=1e12` 再转；`ConfigAudit` size>32 打 WARN；`ThetaGrid` `atof` 改 `strtod`+endptr+`isfinite` 剔除坏行。 |
| `C3-06` 套利兜底默认开套利、`_config.enabled` 普通 bool 竞争、`_live` 裸 new/delete | `FIXED` | S loader/assembler 兜底 `enabled=false` + FATAL；R `_enabled_atomic` 同步与 `_halt_new_signals` 分离；H `_live` 改 `unique_ptr`。 |
| `C3-07` 重复 include/`noteRead`、`PERF_TIMER` `"__LINE__"`、注释绝对化、`mutable alignas(64)` 顺序 | `PARTIAL` | `FIXED`：重复 include/`noteRead` 清理、H 热参注释准确化、`FutuUiBridge` `alignas(64) mutable` 修正并对齐断言。`PERF_TIMER` 宏当前全仓零调用未改行为（记录 P3 未动，避免无关改动）；Perf 未使用字段属无害死字段未清理。 |
| §5.3 零调用方法、平行假函数 `resolveQuotingParams` / `ISignalCombiner` / `EventDispatcher`、重依赖 include、`spread_arbitrage.yaml` 畸形腿码、本地 `dist` 未跟踪危险脚本 | `PARTIAL` | `resolveQuotingParams` 已委托真实 `effectivePcSpread/Qty`（测试测真生产）；`EventDispatcher` 空监听 O(1) 短路；仓内 `spread_arbitrage.yaml` 腿码改合法两段示例并注明需按当前合约配置；30 个零调用 getter 不盲删（避免破坏测试/外部工具编译）；`ISignalCombiner` 工厂现状未大改（T 修正热路径缓存指针，假扩展点注释说明）；**未跟踪的 `dist/WtRunnerFutu/` 本地残留文件未删除**（非 git 跟踪且不属于授权源码范围，列入交付提醒由用户决定是否本地清理）。 |
| §5.4 CMake 告警开关/glob 无 `CONFIGURE_DEPENDS`/CMake 版本与注释陈旧/LTO 注释矛盾 | `FIXED` | `WtFutuCore` 与 `TestUnits` `cmake_minimum_required` 升 3.12、GLOB 加 `CONFIGURE_DEPENDS`；gtest 拆 `TestGTest` 后 `-Wall` 不再刷第三方；头注释 LTO 与部署路径说明留文档口径（构建 flags 未动保浮点一致）。未全局默认开 `-Werror`。 |
| §5.5 `CONFIG.md`/`README.md`/运维手册/`TODO.md`/注释/docstring 旧热参与 MonSvr/`:8003` 残留、`8003` guard 假自愈、明文 SSH 密码 | `FIXED`（C++ 少量其余注释已同步清理） | 见 §2.E 与 H 项；主会话补修了 H/Ops 并行留下的 `TODO.md`/手册中告警持久化已完成状态同步；`MonitorBridge` 与 S 文件内 MonSvr 注释已更新。`deploy-futu.sh` 明文密码已从当前文件清零（**git 历史与 GitHub 泄露密码仍需用户在服务器侧轮换——`EXTERNAL_OPS`**）。 |

### 3.5 维度四业务子项（§6.4~6.7 `B4-01~11` 等）与维度五性能项总表

| 条目 | 复核结论 | 状态 | 说明 |
|---|---|---|---|
| §6.1 `base_spread` 全宽/半宽注释矛盾与 fallback 翻倍、`r_c` 纯手数未乘 `hr` | 成立（代码实际按 `half=base/2` 全宽） | `FIXED` | C fallback 改 `0.5*base_spread` 半宽；`r_c` 分子改 `cs->delta()`（`position*hedge_ratio`）分母保持 `contract_max_delta` 软限；主会话修正 `FutuConfig.h`/`FutuQuoter.h`/`SpreadOptimizer` 注释。`k_cap` 与 `sm²` 耦合、报价挂外侧宽度、`hr=1` 跨期毛敞口与 `delta` 净额语义属模型参数/风格权衡，按报告自身建议「不擅定模型参数」未改公式（`DEFERRED_MODEL_TUNING`）。`exposure()` 无 `last` 估值已修 `FIXED`（R 用盘口回退）。 |
| §6.2 组合 `delta` 与持仓分层 | 主铁律遵守（未误用 `maxPosition` 作分母） | 核实无需改 | 保持 delta/position 分层裁定；仅统一了局部 `r_c` 乘 `hedge_ratio` 口径（`hr=1` 当前无数值差）。 |
| §6.3 `shadow_stale` 一笔成交即清、`onPositionUpdate` 不重算 PnL、`hasInvalidCloseBasis` 防御缺口 | 成立 | `FIXED` | S 普通成交不再 `clearShadowStale` 改 `onChannelReady` 完整核对后 `resolveShadowStale`；R `onPositionUpdate` 重算并 `updateDailyPnL`、`hasInvalidCloseBasis` 补 `!anchor_valid` 与非 pending 同步完成守卫。 |
| §6.4 停报只改状态不撤存量、TOXICITY/MARKET 跨合约互踩、毒性首拍滞后 | 成立 | `FIXED` | C per-code `_toxic_pause_codes`/`_market_pause_codes` 集合不被兄弟 normal tick 清除、`canQuoteForCode` 门禁该合约新单并 500ms 幂等撤该合约存量 MM 单、毒性先更新再切相位；R `BLOCK_SIDE_*` 补 `rm.blockLong/Short` 与边沿 `cancel_all_quotes`；`pause_quoting` 触发合约撤存量。`preCheck` 非交易时段由 break 维护管撤；频控超限只拦新单不主动全撤（避免自造撤单风暴，撤单维护持续运行）——语义已在代码注释写明。 |
| §6.5 Closeout 6 项残余 | 全部成立 | `FIXED` | tick 交易时段门、非交易时段 `CLOSEOUT_FAILED_FINAL`（`closeout_unresolved_final`）告警、主动撤误判 `zero_fill_reject` 修复、`CloseoutExecConfig` loader 映射、3131 盘口 5% 偏离过滤 + `max_slip_ticks` 滑点地板/天花板、日志/告警带 `sid`（`risk_alert` 与 KPI `sid` 标签）。`[QUOTE]` 周期日志行未逐个加 sid（`[PERF] kpi` 已带 `sid`），属 P3 日志格式项。 |
| `B4-01` `pos_bod` 重锚清 `day_cashflow` 不对称与盘中重启洗亏 | 前半成立；持久化 BOD 持仓部分按边界缓做 | `PARTIAL` | 内存恒等式重锚幂等 `FIXED`（R `reanchorPosBodAfterSync(tdate)` 同日只首次改 `pos_bod`，重算 PnL）；**BOD 持仓/`day_cashflow` 磁盘 JSON 持久化未做**（涉及持仓快照落盘/恢复边界，用户明确「持仓匹配问题先不要动」故保守不做并在 `AGENTS.md` 记录为后续单独裁定项，绝不谎称已解决盘中重启洗亏）。`_portfolio_peak_pnl` 不再驱动止损故其重启清零副作用已消除。 |
| `B4-02` 信号 reset IC pending 污染、OFI 跨午休残留、LeadLag `maxAgeMs=0` 陈旧有效 | 成立 | `FIXED` | T `_weight_framework->reset()` 清 pending、OFI gap 清零累计与历史、LeadLag `maxAgeMs` 默认与 0 回落 3000ms 且 gap 清 valid。 |
| `B4-03` `use_signal_aggregator:false` 暗关波动/毒性相位保护 | 成立 | `FIXED` | S loader 与 assembler 双层拒绝 fail-closed（报 FATAL 且 `_startup_aborted`），线上当前为 true 零影响。 |
| `B4-04` `SelfTradeCalibrator` `tick_size` 恒 1 致 EC retreat 翻倍为 6 tick | 成立（EC tick=0.5 实测公式） | `FIXED` | T per-code `setContractTickSize`/`tickSizeForCode` 网格对齐 + S 装配遍历所有合约注入（含 `fullCodeToStdCode` 别名）；EC 退价恢复设计 3 tick=1.5 元。 |
| `B4-05` `cold_start` 阈值乘 `alpha_sensitivity` 单位错配、`ColdStartPolicy` 覆盖加宽与丢 alpha 中心 | 成立 | `FIXED` | C 用独立 `_cfg.cold_start_confidence`（S 从 yaml `coldStartConfidence` 读入 `(0,1)` 默认 0.1）；O `ColdStartPolicy` 绕当前 `(l0_bid,l0_ask)` 中心只向外拉宽保留 alpha 与前序加宽。 |
| `B4-06` `ORDER_RATE` 被 `preCheck` 截胡不可达、环 256 上限、0 配置全拒与窗口裁剪遇头停、`WARN` 无 case | 成立 | `FIXED` | C 删 `preCheck` rate `return false`（置 `rate_limit_exceeded` 拦新 MM 单但让 `checkRisk`/维护到达）；R 环扩 2048、`pruneRingAllItems` 全清过期、`max=0` 不限速、`ORDER_RATE` `orders>=max` 且 R8-a 护栏可达、`case WARN` 补日志与计数。滑窗 `_current_time` 在 TD 静默冻结问题通过 `checkRisk` 每 tick 更新时间与 prune 缓解（纯 TD 无 tick 期无新报价自然无下单速率增长）。 |
| `B4-07` 撤单速率记回报不记发撤请求、MM/Router 不经统一发单限速 | 前半成立 | `FIXED`（撤单请求统计口径）/ `EXCLUDED_FRAMEWORK`（TraderAdapter 限速注释） | S 删撤成回报 `recordCancel()`，S/C 直接发撤与 Quoter/Router 内部所有 `stra_cancel` 成功发撤 hook（主会话补接线）统一调 `recordCancelRequest()`；closeout 有效发单经 R `recordCloseoutOrder` 计入下单速率。`TraderAdapter` riskmon 注释框架侧未动。 |
| `B4-08` STP 只拦减仓单不撤本方 MM、TakerReduce 撞本方单写 30s 冷却、pendingCancel 窗口 | 成立 | `FIXED` | O 对紧急源执行 `CANCEL_MM_FIRST` hook（S 接线到 Quoter `cancelSide`）并返回 `cooldown_ms=200`、对 `RISK_REDUCE`/`CLOSEOUT` 保守纳入 `pendingCancel` 冲突；R `checkTakerReduce` 被拦截写 200ms 短冷却仅真发出写完整冷却。 |
| `B4-09` `SideFillBreaker` 按回报笔数不按手数致拆单误伤 | 成立 | `FIXED`（手数窗口）+ 配置口径说明 | R 手数累计 `onSideFill(..., qty)` 支持 `max_window_qty`、锁保护；S 传真实成交 `vol`。线上若 `maxConsecutiveSameSide` 原配 5（原意为 5 笔）现语义为 5 手（若嫌灵敏可把该配置调到期望手数阈值如 20）——已在交付说明中提醒（线上当前参数未改，部署前可评估调配置）。 |
| `B4-10` zombie 重试预算注释 7s 与实际 15s 差一倍 | 成立（注释漏算末次 8s ack 宽限） | `FIXED`（只改注释不改时序——`REJECTED_BAD_SUGGESTION` 拒绝压缩时序） | O 原实现曾把第 3 次重发压成 0ms ack 窗口即升 zombie，主会话合并前纠正为**保留原 15s 安全 SLA 只修正注释**，既有 `test_v20_8_latch_batch` 原断言全过。 |
| `B4-11` `on_session_end` 销毁 arb 线程永不复活且锁内 join 死锁风险 | 成立 | `FIXED` | S `onSessionEnd` 不 `stop()/join` 线程只 `setEnabled(false)` 做可恢复暂停并撤本策略 arb 在途，下一 session/channel ready 恢复 `setEnabled(true)`（线程存活可复活）；析构统一 `stop` join（不持 `_cb_mtx`）。 |
| §6.7 报撤比质量（B+ 空窗、500ms 节流早占额度、参数与风格、对腿新鲜度） | 分析性观察成立 | `PARTIAL` / 模型权衡不改 | 节流不空耗 `FIXED`（C 只有真挂出新单才 commit 节流窗）；B+「确认才挂」核心安全裁定不拆（避免同槽双敞口，不用原生 `stra_quote` 双边接口因映射/撤旧未闭环——报告自身警告不可盲开）；最小驻留门属报撤考核调优不擅自加。 |
| §7 `P-1`（CORE-05）/`P-2`（`localtime_r`）/`P-5`（IC/Scale 数组化）/`P-6`（批级 `orderApiMutex`+去嵌套锁）/`P-9`（TTAS+`alignas`） | 成立 | `FIXED` | P-2 策略层 `wallHhmmNow()` 用 `localtime_r`（S 注入 `_wallclock_hhmm` 且 C 实盘直接用 `wallHhmmSecNow`，不再走 `getCurMin`）；P-5 `memcmp` 15,000 权重全等且普通拍提速 1.42x–2.33x；P-6 外层批锁+Quoter 内层去重入与 `FutuPortfolio` 锁去嵌套（R）均保持数值/顺序；P-9 TTAS 内联 PLT 归零。 |
| §7 `P-3` 原子快路径四合一 | 成立 | `PARTIAL` | `tryResumeFrom` load 预退 `FIXED`、`HotLogGate` TLS 批汇总 `FIXED`、`_tdspi_logs_dropped` 先 load 后 exchange `FIXED`（S）、tracker `_generation` 原子无锁 `FIXED`；`zombie_halt` 空 map 原子计数免锁未加（每拍一次小 spinlock 保留，报告建议项之一未做，如实列 `PARTIAL`）。 |
| §7 `P-4` 锁去嵌套与 calibrator 优化 | 成立 | `FIXED`（核心 portfolio 锁去嵌套与 calibrator per-code 查表） | R `FutuPortfolio` `...Locked` 2500 步随机序列逐字段比对一致；T calibrator per-code tick_size 与锁保护。calibrator 空窗跳过重扫等细节未单列亦不影响正确性。 |
| §7 `P-7` 先修尺子 | 成立 | `FIXED` | O 度量原语全 `steady_clock` 防回拨溢出、新增锁等/`onTick` 全时长/早退原因桶/`fc_p99` `n/a`/`sid` tag/`place_steady_ns`/`cancel_steady_ns`；S/C 已接线（`setStrategyTag(sid)`、C 4 早退桶 4–7 与 S 壳早退桶 0 调 `recordEarlyExit`、ACK/CancelAck/QuoteToFill 改单调 steady 差且首 ack 去重喂 `ORDER_TO_ACK`）。注：`_cb_mtx` 锁等测量与 `on_tick` 全时长 RAII 若未在 S 接线到每个返回点则属小尾巴——S 报告记录了早退桶 0，集成代码已调 `recordCbLockWait`/`recordOnTickFull`，已 grep 核实接线：`UftFutuMmStrategy.cpp` 锁前 `recordCbLockWait(steadyNowNs()-lock_enter_ns)`、锁内 RAII 守卫析构 `recordOnTickFull(steadyNowNs()-t0_ns)` 覆盖所有 return 路径、`on_tick` 壳早退调 `recordEarlyExit(0)`。 |
| §7 `P-8` 节流短路/LimitPrice bool/taker vector 复用 | 成立 | `FIXED` | C `requoteAfterFill` 只读预检前移+commit；O `LimitEdgeFlags` 4 bool 一次 map 查与 `ArbCloseSync` 边沿日志；R `checkTakerReduce` 成员 vector 复用。 |
| §7 `P-10` 窗口排序复用去 malloc/UI 1Hz 去分配/告警节流/`arb close` 边沿/双边落盘异步 | 成立 | `PARTIAL` | 窗口 scratch 复用+`<100` 先判+同拍 `_win_seq` 缓存（O，保 `std::sort` 插值与测试断言全同）、告警 60s 节流（R）、`arb close` 日志边沿（O）`FIXED`；UI 1Hz 快照 `getAllContractsSnapshot` 小 vector 拷贝保留（1Hz 非热路径，优先保证防冻结正确性）与双边文件 IO 保留原 backlog 低频刷写 → 这两项记 `PARTIAL`（低频非主因，未为省小分配引入额外复杂结构）。 |
| §7.3-8 PLT 版本脚本 `local: _ZN4futu*` 建议 | **复核后判定该建议本身有副作用** | `REJECTED_BAD_SUGGESTION` | 会把 `libWtFutuCore.so` 内 `futu::*` 符号本地化，直接打断 `TestUnits` 对 `futu::*` 的动态链接（主会话实测新增测试强依赖该导出）。未改编译 flags/可见性保 `WTSLogger`/`spdlog` 单例共享；`CONFIGURE_DEPENDS`、打包 RPATH `$ORIGIN` 与 `LD_LIBRARY_PATH` 顺序治理已落。 |
| §7.4 原生双边报价 `stra_quote` 一键减少报撤建议 | 报告自身警告前置条件未满足 | `REJECTED_BY_SAFETY` | 保持 `useBilateralQuote:false`，不打开未闭环的双边 replace（避免同 id tracker 错乱与旧腿未撤）。 |
| §7.5 延迟回归门禁 | 成立 | `PARTIAL` | 已建确定性门禁（`checkAutoCancel` O(活跃) 无累积测试、IC/Scale `memcmp` 逐比特测试、新增单测 159 个），未另建 500 万 tick 多线程独立压测台工具（列入后续工程化建议，不虚报完成）。 |

### 3.6 框架与网关池 `F-1` ~ `F-9` 与外部运维项处置总表

| 编号 | 位置/事项 | 用户边界裁定结果 | 状态与说明 |
|---|---|---|---|
| `F-1` `SignalHook` 返回 faulting PC 假死 | `src/WTSUtils/` | 非交易网关框架禁改 | `EXCLUDED_FRAMEWORK`。已入 `AGENTS.md` 已知外部限制红字项，需后续单独授权改确定性退出+core。 |
| `F-2` `UftStraContext` 并发容器与 `_details`/membin | `src/WtUftCore/`（及 `mannual`） | 非交易网关框架禁改（`mannual` 且涉持仓注入） | `EXCLUDED_FRAMEWORK`（持仓/membin 匹配部分亦受持仓匹配边界）。已入外部限制。 |
| `F-3` `TraderAdapter` 拒单双回调/`undone`/`UINT_MAX`/`getContract`/`riskmon` + `TraderEsunny` 撤拒去抖 | `TraderAdapter` 在 `WtUftCore`；撤拒去抖在 `src/TraderEsunny/` | `WtUftCore` 禁改；交易网关允许 | `TraderAdapter` 部分 `EXCLUDED_FRAMEWORK`（策略纵深防御已落）；`TraderEsunny` `cancelRejectNotified` 改 500ms 去抖 `FIXED`（G）。 |
| `F-4` ready 卡死、`SetCpuId(0,1)`、日志级别、`from_chars`/缓存合约映射 | 交易网关 `src/TraderEsunny/` + `TraderAdapter` | 交易网关允许；`TraderAdapter` 禁改 | 网关侧全部 `FIXED`（除 `write_log` 预筛经复核拒做理由充分、`TraderAdapter` ready 状态机禁改——网关已修首轮资金不节流绕过该卡死路径，并经 mock 竞争测试验证）。网关合约映射 string 缓存（F-4⑤ 常数微优化）未额外引入，收益小风险低优先未加，记 `PARTIAL` 微子项。 |
| `F-5` `WtUftRunner` 停机顺序与 `UftStrategyMgr` 同 id 覆盖 | `src/WtUftRunner/` | 非交易网关框架禁改 | `EXCLUDED_FRAMEWORK`（策略侧 `_shutting_down`/析构顺序/owner 表自救已 `FIXED`）。 |
| `F-6` `UftStraContext` membin 容量与 `mannual.yaml` | `src/WtUftCore/` | 非交易网关框架禁改（且涉持仓匹配/注入） | `EXCLUDED_FRAMEWORK`（只读预检脚本 `validate_mannual.py` 已 `FIXED`）。 |
| `F-7` `fmtlib.h`（512B 实测）/`WTSLogger`/`ShareManager`/`EventNotifier` | `src/Share/`、`src/WTSTools/`、`src/WtUftCore/` | 非交易网关框架禁改 | `EXCLUDED_FRAMEWORK`（均入 `AGENTS.md` 外部限制，特别是 `fmtutil` 实测 **512B** TLS 缓冲无界写须优先后续修）；`ShareManager` 空转 watcher 在批次 0 已通过线上 `config.yaml` 移除 `share_domain` 实际消除（线上已验证线程 21→20、空转消失），框架代码本身未改。 |
| `F-8` `UftMocker` 回测真实性、`WTSSessionInfo` 午夜、`TimeUtils` `localtime_r` | `src/WtBtCore/`、`src/Includes/`、`src/Share/` | 非交易网关框架禁改 | `EXCLUDED_FRAMEWORK`；策略侧回测自救全部落地（见 `CORE-14`），策略时间读取改 `localtime_r`。回测 `srand(time(NULL))` 随机拆单额外实证已补入外部限制。 |
| `F-9` 闭源 `libdstartradeapi.so` 32KB memset / `send` EAGAIN 零退避自旋 / `SO_SNDBUF` 32KB | 易盛供应商二进制 | 非本仓源码 | `EXTERNAL_OPS`（需向易盛提工单；本轮用网关 `SetRunMode` 默认 `NON_FULL_LOAD` 修复了 CPU0 `TTcpClient::Run` `select({0,0})` 空转自旋源——但网关 `.so` 线上换库须用 `26f7b758` 基线头隔离编译防 RFQ 槽越界）。 |
| 线上明文 SSH 密码轮换/仅密钥登录 | 服务器运维与 GitHub 历史 | 不擅自改 `sshd` 或密码 | `EXTERNAL_OPS`（仓库脚本明文已清零并阻断；历史泄露密码须用户轮换才彻底失效）。 |
| 公网 `:8080` HTTPS/加密隧道与安全组收敛 | 云/网络配置 | 不擅自改公网监听与证书 | `EXTERNAL_OPS`（已在 `TODO.md` 记录为活跃待办）。 |
| 云主机升配 ≥2（建议 4）物理核与按物理核绑核 | 腾讯云规格与宿主机拓扑 | 云侧资源决策 | `EXTERNAL_OPS`（当前 1 物理核 2 超线程，CPU0 易盛 `FULL_LOAD` 自旋在网关库部署后可显著缓解）。 |
| `MonitorBridge` `stradata`/`trades.csv` 外部消费者确认与 `monitor.enabled` 关闭 | 业务消费确认 | 需用户确认是否有离线复盘依赖 | `EXTERNAL_OPS`（未擅关 `monitor.enabled`；`convert_trades.py` 已默认隔离到独立对照文件不再与实时 `trades.csv` 双写互抹）。 |

---

## 4. 终版集成验证、Sanitizer 与确定性回测证据（2026-12-24 终态回填）

> 验证对象：**当前工作树最终字节**（包含 §2.I 全部收尾补丁与 ASan 修复后的 3 个测试文件）。
> 构建与测试纪律：全程在 **Linux 原生 ext4**（`/root/audit_rel_final3`、`/root/audit_asan`）进行；源码从 `/mnt/d` 同步使用自写 `/tmp/opencode/verified_sync.py`（**Python 用户态 `open().read()/write()` + 目标文件回读 sha256 强校验 + 保留可执行位**），不用 `cp`/`rsync`（实测 `/mnt/d` drvfs 上 coreutils `cp` 走 `copy_file_range` 曾把刚编辑前的旧字节拷到 ext4，导致 sha256 与源文件不一致、重编的是旧代码——此教训已记入 `AGENTS.md`）。未 commit、未 push、未改 git index、未替换任何线上 `.so`/配置/crontab/持仓。

### 4.1 终版零缓存全量 Release 构建与全量测试

- **构树零缓存与字节一致性证明**：全新删除创建 `/root/audit_rel_final3`；对 `src/`（2,031 文件）与 `scripts/`（26 文件）逐文件 sha256 比对仓库与目标树：**2,057 文件，mismatches=0**，关键哨兵断言（`dir_path`、`hhmm >= 2000` 的 `civilDaysFromYmd` 版本 `tradingDateOf`、`cs->max_position > 0` 的 `side_pause` 解耦）全部通过。
- **CMake 与从零编译**：`cmake -S /root/audit_rel_final3/src -B /root/audit_rel_final3/build -DCMAKE_BUILD_TYPE=Release` 全新配置，全量重编 `TestUnits TestUnitsUft TestUnitsCore WtFutuCore TraderEsunny` 及网关 3 个测试目标：从零编译 **209 个 C++ 编译单元**全部成功（`/root/audit_rel_final3_build.log`）。`TestUnits` 通过 `ldd` 实际链接的库为 `/root/audit_rel_final3/build/build_x64/Release/bin/WtUftRunner/futu/libWtFutuCore.so`。

| 测试套件 | 运行结果（未加任何 filter，独立临时 cwd，stdin `< /dev/null`） | 日志 |
|---|---|---|
| `TestUnits` | **448 例运行，447 PASSED，1 FAILED = `test_session.test_allday`**（框架 `WTSSessionInfo` 午夜 `2400/0` bug，与基线完全相同，非环境失败） | `/root/audit_rel_final3/TestUnits.log` |
| `TestUnitsUft` | **20/20 PASSED**，rc=0 | `/root/audit_rel_final3/TestUnitsUft.log` |
| `TestUnitsCore` | **52/52 PASSED**，rc=0 | `/root/audit_rel_final3/TestUnitsCore.log` |
| C++ 合计 | **520 例，519 通过**（比基线 `TestUnits 341 + TestUnitsUft 20 = 361` **净增 159 例**） | — |
| 交易网关 CTest | **3/3 Passed**（`test_esunny_quote_state`、`test_esunny_order_tracker`、`test_esunny_gateway_audit_fixes`），0 failed | `/root/audit_rel_final3_gw_ctest.log` |
| UI 热参 middleware Python | **16/16 OK**（21.6s） | `/root/audit_rel_final3_py_ui.log` |
| 运维脚本 Python | **37/37 OK**（28.7s；含「脚本禁止持仓匹配硬闸」防回归测试与真仓库 precheck） | `/root/audit_rel_final3_py_ops.log` |
| 前端 JS 语法 | `node --check src/WtFutuCore/ui/futu-ui/web/app.js` 通过 | — |

**净增 159 例的精确来源**（用 `--gtest_list_tests` 集合运算核实，非估算）：基线 `TestUnits` 341 例中 **52 例原样移入新建的 `TestUnitsCore`**（隔离 `WtCore` `TraderAdapter` ODR），**2 例旧 `test_clamp_reduce_qty` 用例被替换为真 Router 测试**（减少旧名 2 例），当前 `TestUnits` 相对基线新增 161 个实例（其中 6 个新文件 `test_fix_{closeout_risk,coordinator_guards,hotparam_ui,order_tracker_router,runtime_lifecycle,signal_time_toxic}.cpp` 共 157 个 `TEST` 宏 + 既有测试文件净增 4 个实例），总计 `341 - 2 + 161 = 500`（`TestUnits` 448 + `TestUnitsCore` 52）+ `TestUnitsUft` 20 = **520**，`520 - 361 = +159`。

### 4.2 ODR / 符号 / ABI / 修改边界检查

- **`TestUnits` 去 `WtCore` ODR 污染**：`nm -D --defined-only TestUnits` 中 `TraderAdapter` 动态定义（`D/T/B/R`）符号数 = **0**；`TestUnits` `link.txt` 引用 `libWtCore.a` 次数 = **0**（`libWtCore` 测试已隔离到 `TestUnitsCore`）。
- **`handleCancelReject` 跨 TU 链接一致**：`.so` 中强 `T` 定义 `00000000001beb20 T _ZN4futu19StrategyCoordinator18handleCancelRejectEjN3wtp19tagCancelRejectTypeE`；`TestUnits` 动态未定义引用 `U _ZN4futu19StrategyCoordinator18handleCancelRejectEjN3wtp19tagCancelRejectTypeE` —— 精确一致（证明 `on_cancel_reject` 与 `C` 实现签名/枚举类型匹配，非旧三参或不同枚举重载）。
- **交易网关 ABI/vtable 不变证明**：
  - `src/TraderEsunny/TraderEsunny.h` `git diff --numstat` = `13  0`，13 行新增仅含 `#include <atomic>`、非虚私有方法 `doReqFundDirect()` 声明与非虚成员字段（`m_initialFundReady`、`m_cpuId/m_logCpuId/m_runMode`、`m_collectingInitSnapshot`、`m_snapMtx`）；**虚函数声明变更行数 = 0**。
  - 对象生命周期不跨 DLL 边界：`TraderEsunny.cpp:92-105` 的 `EXPORT_FLAG createTrader()`/`deleteTrader()` 在网关 `.so` 内部 `new`/`delete`，外部仅持 `ITraderApi*` 纯虚接口指针，`src/Includes/ITraderApi.h` **git diff = 0**，因此非虚成员偏移变化对框架调用方不可见。
  - 对 `TraderEsunny.dir/TraderEsunny.cpp.o` 用 `readelf`+`objdump -r` 提取 `_ZTV12TraderEsunny`（节 `.data.rel.ro.local._ZTV12TraderEsunny`）对比基线：两侧 **vtable 大小均为 840 字节（0x348）**，103 个 `R_X86_64_64` 槽重定位符号序列**位置逐一相等（positional diffs=0、length diff=0）**。（`libTraderEsunny.so` 是独立 `ITraderApi` 插件，不链接 `libWtFutuCore.so`；CORE-04 的 UFT 策略 SPI 风险特指 `libWtFutuCore.so` ↔ `libWtUftCore.so` 的 `UftStrategyDefs.h` 槽位。）
- **框架与修改范围边界**：
  - `src/WtUftCore src/WtCore src/WtBtCore src/Includes src/Share src/WTSTools src/WTSUtils src/ParserEsunny src/WtUftRunner src/WtShareHelper src/WtDataStorage src/API deps` 的 `git diff` 文件数 = **0**。
  - 全部已跟踪修改文件均位于允许范围：`src/WtFutuCore/`、`src/TestUnits/`、`src/TraderEsunny/`、`scripts/deployment/`，外加 Ops 范畴的 `docs/FUTU_OPS_MANUAL.md` 与 `scripts/convert_trades.py`（`BOUNDARY_ALL_MODIFIED_FILES_OK`）。
  - 无 `.pyc`/`__pycache__` 进入 `git status`；策略新增代码中涉及 `ErrCode`/`20018`/`85002` 的新增行仅 1 行「绝不解析错误码」注释（0 解析分支）；新增 `pre_settle(` 调用 = **0**。
  - 仓库 `core.fileMode=false` 提示：新增未跟踪脚本 `scripts/deployment/build_futu_release.sh` 当前未 `git add`；将来在**本机**提交时请用 `git add --chmod=+x scripts/deployment/build_futu_release.sh` 使其以 `100755` 入库（否则 `core.fileMode=false` 会把新文件默认按 `100644` 记录，Linux 全新 checkout 后 `test_ops_scripts.py` 的 `X_OK` 断言会失败；其余既有 `.sh` 在 git index 中已是 `100755`）。

### 4.3 ASan + UBSan 验证结果与抓出的真实问题

- **构建与运行参数**：独立目录 `/root/audit_asan`，flags `-fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize=alignment -fno-omit-frame-pointer -g -O1`（项目 Release 自带 `-O3`，禁用 `vptr`/`alignment` 是因项目旧框架代码既有非虚指针/对齐习惯属已知噪音源，内存越界与 UAF、其余 UB 仍全量开启）；运行 `ASAN_OPTIONS=detect_leaks=0:abort_on_error=1`、`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`（`detect_leaks=0` 避免第三方 SDK/全局静态分配器未释放误报）。源码与终版仓库经 `verified_sync.py` 全树 sha256 对齐。
- **构建期环境事件（非代码问题）**：首次 `-j14` ASan 编译在 15GB 内存机器上触发内核 OOM 杀掉某个 `cc1plus`（`Killed signal terminated program cc1plus`）；改为 `-j3` 低并发增量续编后全部编译链接成功。

| ASan 套件 | 结果 | filter 排除项（全部为已精确定位的非 `WtFutuCore` 既有框架/测试项） |
|---|---|---|
| `TestUnits` | **446/446 PASSED，rc=0，0 条 ASan/UBSan 报告** | 仅排除 2 个：`test_session.test_allday`（框架午夜 bug）、`test_shm.test_sharehelper`（下述 `wt_strcpy` 64B 越读） |
| `TestUnitsUft` | **20/20 PASSED，rc=0** | **无任何排除（`*`）** |
| `TestUnitsCore` | **48/48 PASSED，rc=0** | 仅排除 2 个用例名（各 `/0`、`/1` 共 4 个参数实例）：`QuoteRfqFailsClosedWhenGatewayDoesNotOverride`、`QuoteRfqPassesTokenAndBusinessTypeWhenSupported`（下述 `quoteRfq` 63B 越读） |
| 合计 | **514 个测试全过，0 越界/0 UAF/0 UB 报告** | 日志：`/root/audit_asan/{TestUnits,TestUnitsUft,TestUnitsCore}_verified.log` |

**ASan 抓出的 4 个真实根因与处置**：

1. **【本轮新增测试代码 bug，已修复并复验通过】`TmpDirCleaner` 退出析构 UAF**：Ops 在 `test_v8_r5_fixes.cpp`、`test_v8_r1_p0.cpp`、`test_v10_r7a.cpp` 写的临时目录清理器，析构时调用 `tmpDir()`（返回函数内局部 `static const std::string&`）。当 `writeTmpYaml` 内 `static TmpDirCleaner cleaner` 先于 `tmpDir()` 的 `dir` 构造时，`exit` 阶段 `dir` 先析构释放、`cleaner` 后析构再拷贝 `dir` → `heap-use-after-free`（446 个断言虽已全 PASS，进程退出码仍为 134）。ASan 符号化栈精确指到 `tmpDir` / `~TmpDirCleaner` / `writeTmpYaml` 行号。已改为成员按值存 `dir_path` 并重跑 ASan `rc=0` 全绿。
2. **【禁改框架既有 bug，未改，精确排除并记入外部限制】`ShareBlocks::set_string` 64B 越读**：`src/WtShareHelper/ShareBlocks.cpp:493` 调 `wt_strcpy(..., SMVT_SIZES[SMVT_STRING]=64)`；而 `src/Includes/WTSMarcos.h:94-99` 的 `wt_strcpy(des, src, len)` 在 `len>0` 时执行 **`memcpy(des, src, len)` 完全不检查 `src` 实际长度**。`test_shm.test_sharehelper` 传 `"value"`（6 字节字面量）→ ASan `global-buffer-overflow READ of size 64`。位于 `WtShareHelper`/`Includes`，按边界禁改。
3. **【禁改框架既有 bug，未改，精确排除并记入外部限制】`TraderAdapter::quoteRfq` 63B 越读**：未修改过的既有测试 `src/TestUnits/test_quote_gateway_decoupling.cpp`（`git diff` 为空）两个 `QuoteRfq*` 用例把 15 字节字面量 `"RFQ20261221001"` 传给 `TraderAdapter::quoteRfq` → 框架内部固定长度 63B `wt_strcpy` 拷贝触发 ASan `global-buffer-overflow READ of size 63`（全局变量 `*.LC255` size 15 末尾紧挨下一字符串 `'0'`）。位于 `WtUftCore`/`Includes`，按边界禁改。
4. **【已知框架 bug】`test_session.test_allday`**：`WTSSessionInfo` 午夜 `2400/0` 归一化问题，保留失败断言不删不粉饰。

### 4.4 回测不可复现真凶实证与固定时钟 A/B 对照

- **不可复现最底层真凶（实证纠正报告 CORE-14「`srand` 与 UFT 无关」判断）**：
  - `src/WtBtCore/UftMocker.cpp:982` 撮合成交拆量调用 `splitVolume(maxQty)`；该函数定义于 `src/WtBtCore/HftMocker.cpp:42`，**函数内部每次都执行 `srand((uint32_t)time(NULL))`** 再随机拆分成交量。
  - 实证（同一基线 `.so`、同一 yaml、不加任何干预）：三次独立运行 `trades.csv` 笔数分别为 **5,751**（`pre_w1_bt`）与 **5,920**（`wave1_base`）等漂移结果（首笔同价 5 手会被随机拆成单笔 5 手或 2+3 手），回测天然不可复现。
  - `src/WtBtCore` 属禁改框架未改；用测试专用 `/tmp/opencode/fixed_time_shim.so`（`LD_PRELOAD` 令 C `time(NULL)` 返回固定常量，仅作用于测试进程环境，不改仓库代码）隔离 `srand(time(NULL))` 种子。
- **固定时钟确定性验证（`LD_PRELOAD=/tmp/opencode/fixed_time_shim.so`，配置 `/root/audit_bt_base/ec_native3_1d.yaml` 三段码 `INE.ec.ec2607`）**：

| 对象 | 运行次数 | `trades.csv` 笔数 / 各次 sha 是否唯一 | `closes.csv` 笔数 | 末行 `funds.csv`（`date,balance...,dynprofit...` 末行原串） | rc / 异常 |
|---|---|---|---|---|---|
| 基线 `.so`（`/root/bt_baseline_bin/libWtFutuCore.so`），label=`pre_w1_preload` | 2 | **5,953**，各次 sha **全相同**（`78cf16142686...`），`funds.csv` sha 亦全同 | **3,233** | `20260608,185725.00,0.00,133988.80,51736.20` | rc=0，正常结束 |
| 新策略 `.so` 早期构建（label=`final_preload`） | 2 | **5,609**，各次 sha **全相同**（`08ee43a12d07...`） | **3,106** | `20260608,152250.00,0.00,104695.20,47554.80` | rc=0，0 `order_failed` |
| **新策略终版零缓存 `.so`（`/root/audit_rel_final3` 刚全量编出的 `.so`），label=`final3_new`** | **2** | **5,609**，两次 sha 全同且**与 `final_preload` 跨构建逐字节完全相同**（`trades.csv` sha `08ee43a12d074163213e7d69b5698015a792e749296a2921a2c144dfe076f62c`、`closes.csv` sha `c819dd340e2948ac8c25981c59781af6e175138fe28b9743915ba51977c1f9dd`） | **3,106** | `20260608,152250.00,0.00,104695.20,47554.80` | **rc=0，`order_failed=0`**，无 segfault / 无 zombie halt |

- **回测合约码分流实证闭环**：
  - 不恢复 `raw_code`（强制 `ci.code` 两段 `INE.ec2607`）的中间版：`bt_ab_final_true2seg_0` 打出 `No session info for INE.ec2607/ec2608/ec2609, its replay ticks are skipped`，成交 **0 笔**（`trades.csv` sha `e062a08b...` 仅表头）；基线加同样两段强转（`bt_ab_pre_w1_true2seg_0`）也是 **0 笔** —— 证明 0 成交纯粹由宿主格式契约引起而非策略逻辑死锁。
  - 加入 `raw_code` 回测原串恢复后：`final_preload` / `final3_new` 运行 `Contract INE.ec.ec2607 synced`，0 条 `No session info`，正常成交 5,609 笔；且终版 `.so` 与 `final_preload` 字节级复现一致，证明 §2.I 后续三项收尾补丁在该场景数值零意外扰动。
- **A/B 行为差异说明（客观解读，不把 1 日样本盈亏差外推为策略收益优劣）**：
  - 同一固定时钟下，新代码 `5,609` 笔成交 / `3,106` 次平仓 vs 基线 `5,953` 笔 / `3,233` 次平仓（成交 -5.8%、平仓 -3.9%），末行资金 `104,695.20` vs `133,988.80`（单日差额 -29,293.60）。轨迹偏移来自本轮**有意的行为修复**：午休休市硬门不再穿透挂新单/补挂、closeout 改逐合约真平且跨节相位恢复口径修正、`base_spread` fallback 半宽修正、`cold_start` 不再乘 `alpha_sensitivity`、`r_c` 乘 `hedge_ratio`、频控不再在 `preCheck` 截胡后静默振荡、`requoteAfterFill` 节流只在真实挂单 commit 等。
  - 两侧在本 1 日 EC 样本结束时 `positions.csv` 均为 **0 行**（日终净持仓都归 0；`positions.csv` 仅落非零持仓）；`CORE-02` 「anchor-delta 假平开新仓致四腿留仓」的直接铁证来自线上 14:58 四腿持仓与 `(6,-1)/(0,-6)/(10,-10)` 针对性纯平仓单测，本回测 CSV 仅作为无崩溃、无死循环、行为可复现的冒烟对照，不虚报它单独证明四腿改善。

### 4.5 终态未实施 / 边界排除 / 需用户拍板事项汇总（与 §3 一致，不重复展开）

1. **按用户边界未改**（全部 `EXCLUDED_FRAMEWORK` / `EXCLUDED_POSITION_MATCH`）：
   - 持仓匹配四项 P0 裁定、`POSITION-DRIFT`、`position.membin` 与 `on_position` 同步口径、柜台净仓硬闸、账户平仓量封顶：一律未动；BOD 持仓/`day_cashflow` 磁盘 JSON 持久化亦因涉持仓恢复边界保守未做（`B4-01` 记 `PARTIAL`，内存恒等式重锚已修）。
   - 非交易网关框架全部 0 改动：`UftStraContext` 并发容器与 `mannual`、`TraderAdapter` 拒单双回调/`undone`/`UINT_MAX`/63B `wt_strcpy`/`getContract`/`riskmon` 注释、`UftMocker` FAK/`splitVolume` `srand`/profit=0、`SignalHook` 返回 faulting PC、`fmtlib.h` 512B TLS 无界写、`WTSSessionInfo` 午夜 bug、`UftStrategyDefs.h` `on_cancel_reject` 槽位中插、`WtUftRunner` 停机顺序与同 id 覆盖、`ShareBlocks` 64B `wt_strcpy` 越读、行情网关 `ParserEsunny`。
2. **报告中被复核否决/降级不改的「建议项」**：版本脚本 `local: _ZN4futu*`（`REJECTED_BAD_SUGGESTION`，断 `TestUnits` 链接 `futu::*`）；`preclose=0` 字面「永久停报」改为用户裁定「镜像 `daily_pnl` 不数值熔断，`pre_settle` 永不顶替」；B4-10 压缩末次 ack 窗口建议（保留 15s SLA 只修注释）；原生 `stra_quote` 双边报价一键替换（前置闭环未满足，保持 `useBilateralQuote:false`）；VPIN 0.60 未校准阈值直接硬停（改默认 `vpinShadowOnly=true` 先观测真实 VPIN）；纯重构类（§4.1 friend 44 字段合并、§4.2 巨石函数拆分含 `checkRisk` 函数化未做——台账已更正漏列）列 `DEFERRED_REFACTOR`。
3. **需用户线下拍板或窗口执行的运维/部署事项**（我们未擅动）：
   - **代码与脚本/UI 均未上线**：本地 HEAD 仍为 `21e5b996`（未 commit、未 push）；线上期货 Runner（PID `2285156`）仍跑旧 `.so`（`libWtFutuCore.so` md5 `ffc40317...`、`libTraderEsunny.so` md5 `5b03d01f...`）。
   - **生产换库安全前提**（须在停机维护窗口，按 `build_futu_release.sh` 整包纪律）：
     - `libWtFutuCore.so`（新 UFT 策略）必须与其编译同代 `UftStrategyDefs.h` 的 `libWtUftCore.so` 成套使用——**严禁单独把新 `libWtFutuCore.so` 塞进线上当前旧 `libWtUftCore.so` 前/后混用，更严禁与 12-20 前旧 `libWtUftCore.so` 或按旧 `UftStrategyDefs.h` 编译的 RFQ 插件混用**（CORE-04 `on_cancel_reject` 中插槽 vtable 越界风险）。若线上 `libWtUftCore.so` 属 12-20 后同槽版本，部署前也必须用 `md5`/`nm` 核对其 `UftStrategy` vtable 槽序与本地编译所用 `/mnt/d` 头完全一致（或以整套同代引擎+策略库替换，同时检查其它加载进同一 Runner 的策略插件如 RFQ 插件是否为同代头编译——不同代插件不兼容时不可混装）。
     - `libTraderEsunny.so`（网关 `.so`）vtable 与 `ITraderApi` 接口已验证不变，可独立随网关替换消除线上 CPU0 `TTcpClient::Run` `FULL_LOAD` 自旋（`NON_FULL_LOAD` 源码修复）、首轮资金 5s 节流卡 ready、撤拒去抖、TradeID `MatchId==0` 等问题——但必须停机后替换文件再启动，**绝不交易时段或 22:58 closeout 前后热覆盖/重启**。
     - 新运维脚本同步到 `dist/monitor`（并检查 `sync_ops_scripts.sh` 防回冲）、新 `ui/` middleware/前端同步并重启 `:8080` FutuConsole 均需用户批准窗口。
     - 线上 crontab 中多余的每分钟转 `ao` 行、`channel_watchdog` 周日字段等调整留用户批准窗口（脚本本身已修）。
   - **参数/资金/持仓/基础设施待拍板项**：
     - EC `base_qty` 当前线上仍 10：明日 09:00 EC 开盘若仍频繁 `20018` 拒单，建议批准热参先调小到 `1` 或 `2`（配合已修复的 `CORE-03` ERROR 闩锁退避，不再 60s 死循环，但尺码源头调小更稳）。
     - MA `maxConsecutiveSameSide`（`SideFillBreaker`）若线上仍配 `5`：本轮已把手数语义修正为按手数累计（原按回报笔数），`5` 现在代表 **5 手**（拆单不再误伤，但阈值若本意是「5 笔×若干手」需评估是否热参调到期望手数如 `20`；线上参数未改）。
     - 四腿 ±1 残仓是否平 0（EC 无夜盘只能明日日盘处理，须授权与窗口，未擅动）。
     - SSH 密码 `<redacted-ssh-password>` 已进入 git 历史与外部平台：脚本明文已清零并默认阻断，但**必须用户在服务器轮换密码并改仅密钥登录**才彻底失效；公网 `:8080` HTTPS/加密隧道与安全组收敛；云主机升 ≥2（建议 4）物理核；`MonitorBridge` 的 `stradata`/`trades.csv` 是否有外部离线消费方（确认前未擅关 `monitor.enabled`）。
     - `build_futu_release.sh` 将来在本机 `git add` 时请带 `--chmod=+x`（见 §4.2）。
