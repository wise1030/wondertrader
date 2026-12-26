# WonderTrader 框架/行情网关/回测/Runner 五阶段改造报告（2026-12-24）

> 本文件由主线程在本地生成并保留为正式归档报告；文末「完整修改文件清单」由脚本直接对比当前工作树与任务前基线 `/root/fw_task_baseline` 实时生成，逐文件去重与分组计数经程序断言校验。
>
> 复核后修订说明：初稿完成后又对全部改动做了分域独立复核与交叉指针/并发专项复查，复核发现的问题、修正方式及修正后的重编/复测结果统一记录在「第九章：全面复核发现与闭环修正」。若正文个别「初版实现」描述与最终修正版有细节差异，以第九章修正记录与当前磁盘代码为准。

## 一、执行结论与边界声明

1. **五阶段（F1–F5）全部完成，且经过第二轮全面复核修正与全新零缓存重建**：在 Linux 原生 ext4 全新目录对 CMake 默认 `all` 目标做 `-j10` 零缓存全量 Release 构建**一次 `rc=0` 通过**；源码经 `verified_sync.py` 同步并做非 Markdown 源文件全树 sha256 校验（1878 个参与构建源文件一致，排除 `build`/`build_*`/`Testing`/`__pycache__`/`.o`/`.pyc`/`.log`/`.md` 文档与测试日志自引用），无新旧 `.so` 混跑。复核发现的问题全部修正后重跑全部测试（详见第九章）。
2. **测试与 Sanitizer（复核修正后最终零缓存二进制实测）**：
   - 三组 gtest **无 filter 排除**全部通过：`TestUnits` **484/484**（`test_session.test_allday` 原断言一字未改通过，并新增午夜多形态回归用例）、`TestUnitsCore` **52/52**、`TestUnitsUft` **35/35**。
   - 顶层 `ctest` 真实发现并运行 **36/36 全过**。
   - 自建模块测试 `test_parser_esunny`（10 组）、`test_uft_mocker`（11 组）、`test_event_notifier`（两参 ABI 与精确投递计数）全过；ops Python **49/49**、UI Python **16/16**。
   - 零缓存 ASan+UBSan 构建、**不排除任何测试**（`test_allday`、`test_shm`、`*QuoteRfq*` 全跑）：**ASan 硬内存错误合计 0、UBSan `runtime error` 合计 0**，测试全部通过（LSan 驻留报告单独如实归因，见 5.3 与 9.6.4）。
3. **接口虚表槽位 0 变动**：公共虚接口头文件 sha256 未变，并在最终二进制上做运行时子对象 `vptr` 逐槽符号比对验证（详见第四节与 9.6.3）。新增私有成员导致若干类 `sizeof`/成员偏移变化，**未来上线必须整包同批替换**（严禁只换单个 `.so`）。
4. **线上零部署、零重启、零参数改动**（只读核查时间 `2026-12-24 22:24:59 +08:00`）：
- 线上预置 crontab 仍为 **15 条**非空记录未改（其中本就含 `40 20 * * 1-5 .../wt_restart.sh` 计划内定时重启任务）。
- **Runner 进程变化说明（诚实披露并附日志铁证）**：08:40 启动的原 Runner PID `2526818` 在本任务期间一直未被我们触碰；它于 **`20:40:01` 被线上预置 cron 定时任务 `40 20 * * 1-5 wt_restart.sh` 正常计划重启**（`/var/log` syslog 铁证：`Dec 24 20:40:01 localhost CRON[2724372]: (ubuntu) CMD (.../monitor/wt_restart.sh ...)`，与 `20:40:05` 的 `./WtRunner` 同步重启一致）。当前 UFT Runner 为新 PID **`2724473`**（`lstart = Thu Dec 24 20:40:03 2026`，父进程 PPID 1），**这不是本任务部署或手动重启导致的**。
- 计划重启后当前运行进程 `/proc/2724473/maps` 映射的线上策略库 `libWtFutuCore.so` 文件 md5 仍为 **`ffc40317d6e20f07f4472afa93a1a25f`**（与改造前完全一致），证明**本次没有任何新框架/策略二进制部署到线上**。
- 线上唯一改动文件仍只有此前获批的 `channel_watchdog.sh`（13:07 版本，mtime `Dec 24 13:07`，md5 仍 `cb36bafa8ce866a664e4404d415c58db`）；日志精确时间戳核对今日 `WD-MD-DOWN` 共 5 次（`09:12:01/09:42:02/10:12:01/10:42:01/11:12:02`，全在 13:07:55 替换之前），**自 13:07:55 至核查时刻（含 20:40 计划重启后）`WD-MD-DOWN` 误报持续为 0**。
5. **Git 纪律保持**：`HEAD` 始终为 `21e5b9962b470d9451e1eb6e61d70cc5216ef0ce`，`git diff --cached` 始终为 0（未 `git add`、未 `git commit`、未 `git push`）。`src/WtFutuCore/AGENTS.md` 只做**纯追加**（断言前缀字节完全相等）。

---

## 二、为什么必须改框架——整体根因概览

此前框架存在四类系统性问题，单靠改策略层无法根治：

1. **内存与缓冲区底层 UB 遍布全框架**：`fmtutil::format` 返回线程局部 512B 固定数组却允许无限长格式化写入（越界写）且同线程多次调用共用同一缓冲互相覆盖；`wt_strcpy(des, src, n)` 第 3 参是「源长度」而非「目标容量」，被多处误传 `sizeof(des)` 或源串 `size()` 造成越界写（前置 ASan 在 `TraderAdapter` 实锤 `global-buffer-overflow`）；`localtime`、`rand` 非线程安全或共享全局状态。
2. **UFT 实盘订单/账本/回调生命周期契约破裂**：未完成量 `_undone_qty` 先加后拿 `localid`、拒单与伪撤双扣、同步发单失败不回滚；「先发后登」窗口内回报到达时 ctx 尚未 `registerOrder` 被静默丢弃；拒单 `on_entrust(false)` 去重依赖「合约 undone==0」伪判据且与伴生撤单顺序不保证；`EventNotifier` 局部 `asio::work` 析构导致 worker 永远空转、通知实际发不出去；`UftStrategyMgr` 同 `id` 覆盖并析构正在运行的策略实例（UAF）；Runner 停机顺序不当/不检查 `init` 返回/`release` 漏释放资源。
3. **行情网关数据与线程缺陷**：`ParserEsunny` 从不填 `quote.volume`（下游成交量信号恒 0），夜盘交易日用本机墙钟小时与行情小时启发式硬凑，订阅快照与 worker 间存在 lost-wakeup、局部 `detach` 线程析构 UAF、退订不移出订阅集合导致重订、白名单过滤静默丢合约无告警。
4. **回测撮合严重失真、假确定性**：`srand(time(NULL))` 随机拆单使回测天然不可复现；`UftMocker` 把平多当买盘撮合、平多盈亏正负号写反、FAK/FOK 全退化成 GFD、今仓永不滚昨、平仓冻结撤错桶、伪造实盘从不发送的 `on_entrust(true)` 却从不发拒单 `false`、未实现本地浮盈/平仓盈亏接口且 `on_channel_ready` 早于 `on_session_begin`（导致回测 `_pos_restore_pending` 永不解除、日亏强平永不触发）、`stra_get_undone` 优先级 bug 只加 ±1、CSV 列数与表头不符、`pre_close` 恒 0 且不允许用开盘价伪造。

以下按「公共基础框架 → UFT 核心 → `WtCore` 等其他核心/工具 → 行情/交易网关 → 回测撮合 → 构建门禁/测试/脚本」详列改动与理由。

---

## 三、重点详述：改了哪些、为什么改

### 3.1 公共基础框架层（`Includes` / `Share` / `WTSTools` / `WTSUtils` / `WtShareHelper`）

#### （1）`src/Share/fmtlib.h` + 全仓 42 个文件 141 处调用点迁移（F1）
- **改动内容**：
  - `fmtutil::format(...)` 返回类型由「指向线程局部 512B `char[]` 的 `const char*`」改为 **`std::string`**（内部直接 `fmt::format` 构造字符串）；新增限长接口 `fmtutil::format_to_n(char* buf, size_t bufsize, fmt, ...)`，按目标容量写入并保证 NUL 结尾。
  - 187 处 `fmtutil::format` 调用点中 **141 处**完成迁移（`std::string` 承接或函数参数内即时 `.c_str()` 消费），46 处原本兼容未动；固定数组（`key`/`realPeriod`/`path`/`szBuf`/`usertag` 等 24 处）改用 `format_to_n` 限长。
- **修改理由**：原 512B 固定缓冲无容量参数，长字符串必溢出；同线程嵌套/连续调用共享同一缓冲会互相覆盖。返回 `std::string` 从类型上根除长度上限与别名串扰（比单纯加大数组更彻底）。函数参数内临时 `.c_str()` 安全，因为临时 `std::string` 活到完整表达式结束、被调函数同步消费字符串不保存指针。

#### （2）`WTSMarcos.h`、`WTSTradeDef.hpp`、`ShareBlocks.cpp`、`WtKVCache.hpp` 及各处字符串限长（F1）
- **改动内容**：保留 `wt_strcpy` 旧签名仅加注释与空指针保护；新增按**目标容量**限长的 `wt_strncpy_s`/`wt_strncpy_len_s`；扫出的 **9 处 `wt_strcpy` 第 3 参误用**全部修正；`CTP`/`CTPOpt` 相关 **38 处 `m_str.size()` 误作长度**改 `wt_strncpy_s`；`WTSTradeDef.hpp` 的非虚 `create`/setter 限长；`usertag` 4 处改 `format_to_n(usertag, 64, "{:.50}.{}", ...)`；`ShareBlocks.cpp`/`WtKVCache.hpp` 键名写入限长。
- **修改理由**：`wt_strcpy` 第 3 参是源长度，被误传 `sizeof(目标)` 或源长度时一旦源超目标字段长就越界覆盖相邻字段（`localid`/`usertag`/价格/合约码）。限长写入按目标容量硬截断根除该类溢出。

#### （3）`CodeHelper.hpp`（F1）
- `extractStdCode` 对不含 `.` 裸码时 `idx==npos` 显式分支处理（`_exchg` 留空、`_product/_code` 限长存原串返回），杜绝原 `wt_strcpy(..., npos)` 执行 `memcpy(SIZE_MAX)` 必崩；后续点号偏移全部判空限长；`rawMonthCodeToStdCode` 短串保护。

#### （4）`WTSObject.hpp`（`WTSPoolObject::release`）（F1）
- **改动**：归还池对象前先把 `SpinMutex* mtx = _mutex; MyPool* pool = _pool;` 存局部变量，再 `lock → pool->destroy(this) → unlock`，`destroy` 后绝不访问 `this` 成员；非池 `new` 对象 `_pool==NULL` 回落 `WTSObject::release()`。
- **理由**：这是前次 ASan/UBSan 三组共 7 处 `WTSObject.hpp:104` `invalid vptr` UBSan 的唯一根因（`destroy` 执行析构与 `_pool.free` 覆写对象头后，旧代码再 `_mutex->unlock()` 访问已析构成员）。修复后终验 UBSan 该项为 0；非池对象不再误回池。

#### （5）`WTSSessionInfo.hpp` + `test_session.cpp`（F1）
- **改动**：午夜 `2400` 与 `0` 在 `minuteToTime` 区间终点/`originalTime`/`isLastOfSection`/`offsetTime` 间对称归一；`timeToMinutes` 增加「`offTime==0` 不落入任何段内部但存在 `2400` 收盘段时按 `2400` 匹配收盘边界」的归一（`(0,2400)` 全天段内 `0` 本在段内行为不变）；`getSecMinList` 改实例级缓存（原静态缓存跨实例串数据）。测试**原 14 个断言一字未改**并追加 `(900,0)` 互逆断言。
- **理由**：`test_allday` 失败是纯内存确定性午夜逻辑 bug 而非「环境失败」，且影响 24 小时/跨午夜夜盘 session 的 `timeToMinutes` 与分钟线闭合判断。修复后 `test_allday` 全过。
- **复核后补充（第九章 R-04）**：为兼顾 `(0,2400)` 原断言要求的 `isLastOfSection(0)==true` 与「0 同时是 `(0,230)` 等段开盘起点」的安全性，`isInTradingTime(bStrict=true)` 对 `isFirstOfSection(0)` 的午夜不判收盘拒绝；`WTSDataFactory`/`WtDataWriter(AD)` 所有 `isLastOfSection` 后的自减全部加 `>0` 防下溢，`bAlignSec` 块补 `secIdx` 越界回退与减 5 下界保护；`timeToMinutes` 午夜归一限定 `m_uOffsetMins==0` 并同步 `timeToSeconds` 口径，`updateSecData` 判 `INVALID_UINT32`。

#### （6）`TimeUtils.hpp`、`WTSBaseDataMgr.cpp`、`ParserXeleSkt.cpp`（F1）
- 所有裸 `localtime`/`gmtime` 改 `localtime_r`/`gmtime_r` 栈缓冲包装（`TimeUtils` 裸调用清零，另 `WTSBaseDataMgr` 2 处、`ParserXeleSkt` 2 处）；`getTZOffset` 改线程安全初始化。理由：进程级共享 `struct tm` 在多线程下互相覆写导致偶发时间串错。

#### （7）`SignalHook.hpp` 与 `StackTracer.cpp`（F1）
- **最终方案（含复核修正，第九章 R-05 及 9.4.1 第 2 条）**：致命信号注册 `SA_SIGINFO | SA_NODEFER | SA_RESETHAND` handler，内部只做栈上常量 `write` 与 `backtrace_symbols_fd`（安装时预热 unwinder、重入哨兵），随后恢复 `SIG_DFL`、`sigprocmask(SIG_UNBLOCK)` 解除本信号阻塞并 `kill(getpid(), signum)` 重投 —— 保证真实以 `WIFSIGNALED` 信号死亡并按系统配置产 core（修正了初版 `raise` 因自动屏蔽只挂起后被 `_exit` 截成普通退出不产 core 的问题），绝不返回 fault PC；已用 `fork` 子进程 `waitpid` 实测 `WIFSIGNALED && WTERMSIG==SIGABRT`。
- `SIGINT/SIGTERM/SIGUSR1/SIGUSR2` 保留 Runner 优雅退出契约：有 `g_exitHandler` 时调用它（`WtUftRunner` 的 lambda 仅做 `_to_exit` 原子 store，信号安全）；未设回调时不再 `_exit(0)` 伪装成功而是恢复默认重抛以信号死亡。显式 `SIG_IGN` 处理 `SIGPIPE`（防断连 socket 写打死进程）与 `SIGHUP`（保持基线忽略 HUP 不被运维误杀），不再盲挂 `SIGCHLD/SIGURG/SIGPROF` 等信号。`StackTracer` 修 `__cxa_demangle` 对栈数组 `realloc` 崩溃（传 `nullptr` 库内分配后 `free`）。

#### （8）`WTSLogger.h/.cpp`（F1）
- `m_buffer` 全部 `format_to_n` 限长；修 `log_by_cat_prefix` 漏格式化正文；外部消息改 `fmt::print("{}", ...)` 防错误文本含 `{}` 触发 fmt 二次格式化崩溃；修打印真实 `message`；`print_timetag` 用 `_r`；动态 logger `m_mapPatterns` 加 `dynLoggerMtx` 锁保护，`stop()` 释放后置空实现幂等。

#### （9）`WTSVariant.hpp`（F5）
- 默认 ctor `_value()` 零初始化 union；`create(const char*)` 判 NULL；`asBoolean()` 按 `_type` 分支：`VT_Null/Object/Array` 恒 `false`（不再把容器指针强当 `std::string*` 读），字符串分支支持去空白后 `true/yes/on/1`（忽略大小写）及全串 `strtod` 非零数值串，`false/no/off/0/空/非数值串` 为假；数值分支按非零判断。理由：`yaml_to_variant` 将 YAML 全部标量存为 `VT_String`，原实现只认 `"true"/"yes"` 导致 `active: 1`/`on` 在 C++ 中为假，与脚本预检口径冲突；现同步脚本三处核心块使两侧严格一致。

---

### 3.2 UFT 核心框架（`src/WtUftCore`）——重点改动

#### （1）`TraderAdapter.h/.cpp`——账本、拒单、合约解析、sink 与释放

| 改动项 | 修改前问题 | 本次修改 | 理由与方案取舍 |
|---|---|---|---|
| 按 `localid` 精确未完成台账 `_undone_by_lid` | 原先 `updateUndone(+qty)` 后拿 `localid`，同步回报扣不到、`ret<0` 不回滚；成交与伪撤按合约总 undone 扣导致双扣为负、Z1 重推多扣 | 新增 `_undone_by_lid`（`localid -> {key, remainingQty}`）与 `_undone_qty` 在同一把 `_mtx_pos` 锁内同步增减；`doEntrust`/`doQuoteEntrust` 在 `orderInsert`/`quoteInsert` **之前**预留；`ret<0` 按同一台账封顶回滚并返回 `UINT_MAX`；成交/撤单/拒单走 `deductUndoneForOrderLocked(localid, maxQty)` 按剩余封顶扣减、清零删条目 | 以 `localid` 为唯一凭据：条目删除后迟到伪撤/重复终态/Z1 重推再扣恒为 0，结构上不可能双扣；下单前预留消除同步回报漏扣窗口 |
| 同步回报重入安全前移 | `markKnownLocalId` 在 `orderInsert` 返回后才调，`onPushTrade` 用 `isKnownLocalId` 判 ORPHAN → 同步成交被误判孤儿漏掉；平仓 `freezeCloseAvail` 在 `doEntrust` 后调，同步拒单先 `release`（未命中）后 `freeze` → 可用量永久少冻泄漏 | `markKnownLocalId`、`reserveUndoneForOrder`、平仓 `freezeCloseAvail` 全部前移到 `orderInsert`/`quoteInsert` **之前**；`closeLong`/`closeShort` 删除返回后重复 freeze；`ret<0` 回滚台账并调 `releaseCloseAvail`（底层 `_close_freeze` 按 `localid` 恰好一次归还） | 用 mock 在 `orderInsert` 内同步推成交再拒单实测验证：账本精确归零、成交不漏、释放冻结因台账幂等不重复 |
| 拒单 `on_entrust(false)` 恰好一次且严格先于伴生撤（并发/重入安全） | 旧按「合约 undone==0」伪去重：同合约有其它在途单时吞真拒单，重复推错误又重复报；初版「先标记已通知再发 false」窗口在并发下会让另一线程的 `on_order(isCanceled=true)` 抢在 `false` 前发出 | 新增 `_reject_notified_*`（独立 65536 FIFO 去重）与统一发射器 `emitRejectEvents`/`drainRejectQueue`：在 `_rejectQmtx` 单锁内原子入队 `on_entrust(false)` 到 `highQ`、伴生 `on_order` 到 `normalQ`，单 drainer 恒先排空 `highQ` 再不持任何锁执行 `normalQ`；同线程重入只入队立即返回由外层 drainer 消费（不死锁不递归）；`onPushOrder` 拒单条件覆盖 `isError()`（含 state 非 Canceled）或 `is_cancel && isRejectNotified`，拒单分支统一入队后 return | 选**方案 A（保留 `on_entrust(false)` + 伴生 `isCanceled=true` 双回调、`false` 严格先完整发出）**：MM 幂等链依赖伴生伪撤识别、Closeout 依赖伴生撤触发 `markCloseoutFailed`；绝不发实盘不存在的 `on_entrust(true)`。非拒单普通推送不进队列，保留原 `on_order` 次数语义（既有 20 测试与新增并发/重入测试全过） |
| 发单结果过滤与合约/tag 安全解析 | `getContract` 无 `.` 时 `buf[npos]` 写栈下溢；`doEntrust`/`doQuoteEntrust` `npos` 偏移与重叠 `memcpy`；`buy`/`sell` 返回 vector 混入 `0`/`UINT_MAX`、`cInfo` 空解引用 | 统一 `resolveInstrumentInfo`（`CodeHelper::extractStdCode` + `bd_mgr` 多候选权威合约查询含裸码交易所兜底/CZCE 与纯月份第三段修正）回填 `entrust` 的 native `exchg`/`code` 与 `ContractInfo`，预留与预冻结键统一为 `normKey`（与持仓/回放 `cInfo->getFullCode()` 对齐）；`parseLocalIdFromTag` 用 `std::from_chars` 大小写敏感精确匹配 `_order_pattern.` 前缀并严格全串解析（拒空白/`+`/`-`/尾随垃圾/溢出回绕），成员 `_order_pattern` init 时限 ≤52B 保证 usertag 生成解析闭环；`cInfo` 判空、12 处 `emplace_back` 过滤 `0`/`UINT_MAX` | 杜绝 `npos` 指针算术、重叠 `memcpy`、裸码 `ExchangeID=""` 发柜台、畸形 usertag 冒名 localid 与超长通道 id 解析失配 |
| `onRspEntrust` 格式串注入 | `err->getMessage()` 直接当 fmt 格式串（含 `{}` 即异常）；`cInfo==NULL` 静默丢拒单 | 日志改 `"{}"` 安全格式串；`cInfo` 查不到时按裸代码兜底查并对齐台账 key；统一走 `parseLocalIdFromTag` | 外部柜台文本不能当格式串；合约查询失败不能静默吞掉拒单 |
| `buy`/`sell` `_stat_map`、`_policy_mgr` 与 `ActionPolicyMgr` Release 野引用 | `_stat_map` 仅 `run()` 创建；`_policy_mgr` 未判空；`ActionPolicyMgr::getActionRules` 缺 `default` 组时只有 `assert` 保护，Release `-DNDEBUG` 下返回空表 `end()->second`（**实测返回 `0x20` 野引用，`buy` 中即崩**） | `init`/`initExt`/`run`/`buy`/`sell` 确保 `_stat_map` 非空；`_policy_mgr` 空时用静态只读空规则组；`ActionPolicyMgr` `default` 缺失时返回 `static const` 空规则组并打错误日志（`pid`/`vGpItem` 判空） | `assert` 在 Release 下不是错误处理；空规则组兜底方向保守（不交易），绝不编造默认交易规则 |
| `quote()`/`doQuoteEntrust` 台账统一 | `quote()` 外部 `updateUndone` 与单笔台账双轨加减互相干扰 | 移除 `quote()` 外部 `updateUndone`，统一在 `doQuoteEntrust` 内按共享 `localid` 预留/回滚双腿总量；用 `wt_strncpy_s` 拷 usertag | 单/双边报价共用一套台账口径 |
| 连接状态机与断连 | `run()` 先 `connect()` 后改状态；`WTE_Close` 不改 `_state`（断线仍 `AS_ALLREADY`）；`onLogout` 空 | `connect` 前先置 `AS_LOGINING`；`WTE_Connect`/`WTE_Close`/`onLogout` 同步更新 `_state`；断连走快照通知 `on_channel_lost`；`_cfg` 空时安全跳过凭证读取 | 状态与实际连接不符会让 Z1/发单在断线期误判可用 |
| `release()` 三态并发屏障与所有权 | `release` 不调 `disconnect`（worker 漏 join）；初版 `_released` 普通 bool 并发双入/提前返回击穿停机屏障；`registerSpi(NULL)` 在 `disconnect` 前留 `m_sink=NULL` 回调窗口；`_cfg` 从不释放 | `_relState` 原子三态（0 活/1 释放中/2 完成）：CAS `0→1` 唯一执行者 teardown，其余线程无锁 `yield` 等至 `2` 才返回；`_owns_api` 区分自有/借用：先 `api->disconnect()`（join 网关回调线程形成静默屏障）→ 再 `api->registerSpi(NULL)` → 仅自有实例 `api->release()` → `_trader_api=nullptr`、`_cfg` release 置空；`init` 自加载实例 `_remover`/模块句柄有意驻留至进程退出防第三方析构 terminate（见 9.4.2-11 披露）；`~TraderAdapter` 调幂等 `release` 后释放 `_stat_map` | 保证任何 `release()` 返回即回调线程已全部静默，既无并发双释放也无提前返回 UAF；借用 `initExt` 不替外部所有者释放 API 资源本体 |
| `addSink`/`removeSink` 快照通知 | `_sinks` 无锁增删与遍历；ctx 析构不摘除 sink 留悬垂指针 | `_sinks_mtx` 保护增删；新增 `removeSink`；8 处通知循环统一用 `snapshotSinks()` 拷贝快照迭代（锁不跨回调） | 通知中增删 sink 不失效迭代器；配合停机链先 `removeSink` 再释放保证无悬垂 sink |

> 保留说明：实盘 `getUndoneQty` 仍返回合约聚合未签名量（与 `IUftStraCtx` 注释「买正卖负」的历史口径差异见第七节）；`WtCore` 的 `TraderAdapter` 未移植本台账改动（只修 F1 越界），避免跨体系改变 CTA 行为。

#### （2）`UftStraContext.h/.cpp`——先发后登孤儿回放、持仓锁、membin 与手册原子导入

- **孤儿事件暂存与注册后回放**：新增 `_order_map_mtx` 保护的 `_pending_orphans`（按 `localid` 分组、带时间戳、超 1000ms 过期清理）。本 ctx 未注册 `localid` 的回调参数先暂存；`registerOrder` 写入 `_order_ids/_order_codes` 后在锁外按原顺序重入自身回调方法（`is_my_order` 已为真，完整走持仓更新、membin 与策略通知）。
  - **理由**：解决「`stra_enter_long` 内部回报先于 `registerOrder` 到达被 `is_my_order` 静默丢弃导致持仓与回调双漏」。采用**每 ctx 实例各自暂存、仅本 ctx `registerOrder` 才回放**的设计，其它策略 ctx 永远不会收到该 `localid` 的 `registerOrder`（暂存 1 秒后过期丢弃），**天然保持跨策略 `is_my_order` 隔离**，绝不把 A 策略的单送给 B 策略（已用 2 个真 ctx 共享 1 个真适配器的集成测试验证）。
- **持仓并发与容量守卫**：新增 `_pos_mtx`（recursive_mutex）保护持仓写与三个本地持仓 getter；`on_channel_ready` 锁内取快照、锁外回调策略；`on_order` 不跨回调持迭代器；8 处活跃 membin 写块加 `_size < _capacity`/`unhandle>0` 守卫与 `wt_strncpy_s` 限长；ctor 初始化 `_trader`，析构判 `_trader` 非空调 `removeSink`。
- **生命周期与 `load_local_data` 原子安全**：`on_channel_ready` 首次加载一次 `_local_data_loaded_once`，后续进程内跨日无 `mannual.yaml` 走原地滚动（不 `munmap` 强清重载，防持仓指针悬垂与重复累加），有 `mannual.yaml` 才走手册导入。`load_local_data` 重写：手册先全量校验，内存组包写临时文件后 `rename` 原子替换目标，成功后才归档旧文件；`position.membin` 映射前校验 `file_size` 并钳制 `_size/cap`；重建前 `_positions.clear()`；保持空头 `_opencost` 正幅值口径不变。
- **其它下单边界**：`stra_cancel_all` 锁内快照 ids 锁外撤；`stra_quote` 拒 `UINT_MAX`；`stra_cancel_quote` 不再提前抹 `_order_ids` 归属；`is_my_order` 锁内读；`registerOrder` 忽略 `0`/`UINT32_MAX`。
- 非虚 `detachForShutdown()`：先从 `_trader->removeSink(this)` 再置 `_trader/_strategy/_event_notifier` 为空（供停机链安全解引用）；另为 10 个原先裸解 `_trader` 的 `stra_*` 补齐 `_trader` 空指针守卫（返回 `0`/`0.0`/空 `OrderIDs`/`UINT_MAX`），配合 Runner 8 步停机链彻底消除停机窗口（第九章 R-01）。

#### （3）`EventNotifier.h/.cpp`（`WtUftCore` 与 `WtCore` 两份同步修复）
- **改动**：去掉局部 `asio::io_service::work` guard（`init` 返回即析构使队列永久完成态、worker 空转的根因），worker 改非阻塞 `_asyncio.poll()` 批处理循环 + 空闲才睡 2ms + `stopped()` 自愈 `reset` + 异常捕获防 worker 被杀；`_stopped` 改 `std::atomic<bool>` 并在 notify 入口和 lambda 内双检查；ctor 补初始化 `_creator/_remover/_register`；`init` 校验全部 4 个 MQ 符号非空；`trdInfo`/`ordInfo` 用 `shared_ptr<WtsObjRefGuard>`（RAII `retain/release`）保证正常执行/丢弃/抛异常三路径严格 1:1 释放（修 `ordInfo` 从不 release 的必漏）；析构先置 `_stopped`、join worker、`poll()` 排空残余 handler、停 `io_service`、最后 `_remover` 销毁 MQ；`WtCore` 独有 `notify_chart_*`/`notify_trade` 保留并加 `_stopped` 守卫。
- **理由与验证**：原局部 `work` 导致实盘 MQ 通知根本没发出；原 `ordInfo` 每条推送漏 1 引用致池对象永不回收。假 MQ 端到端测试实测 `LOG/GRP_EVENT/TRD_NOTIFY` 及 20 笔 `TRD_TRADE` + 20 笔 `TRD_ORDER` 真实送达、析构不挂死（Release 与 ASan 均通过，修测试枚举字段后 ASan 下 ASan/UBSan/LSan 均为 0）。
- **复核后强化（第九章 R-07 与 9.4.2-15）**：修正两份 `EventNotifier.h` 的 MQ 函数指针 typedef 与真实 `WtMsgQue.h` ABI 严格对齐（`create_server(const char*, bool confirm)` 两参并传 `false`、句柄与长度用 `uint32_t`、`on_mq_log` 参数 `uint32_t`），消除旧单参 typedef 在真实库下从寄存器随机读 `confirm` 导致无订阅者睡 60s 的隐患；析构 flush 统一为 worker join 后单线程 `poll_one` 逐任务排空（单任务异常不中断后续），并去掉 trade/order lambda 内 `!_stopped` 使最后一批成交/委托与日志一样真实发出；所有字符串入参 NULL 安全、post/序列化 try 保护。测试升级为断言 `confirm=false` 与精确投递总数（一条不丢一条不重）。

#### （4）`UftStrategyMgr.h/.cpp`
- **改动**：同 `id` 拒绝覆盖（不调用工厂、不覆盖 map、返回空 `UftStrategyPtr`）；工厂返回 `nullptr` 返回空 `shared_ptr` 且不写 `_strategies`；`StraFactMap` value 由按值 `StraFactInfo` 改为 **`shared_ptr<StraFactInfo>`**（修 `unordered_dense` 桶 vector 扩容浅拷贝旧副本析构重复 `_remover(_fact)` double-free）；`loadFactories` 先查 `createStrategyFact` 与 `deleteStrategyFact` 两符号再创建工厂，空名/同名工厂 `remover` 释放并 `free_library` 不覆盖旧项；`UftStraWrapper` 析构判空；新增非虚 `clearStrategies()`（幂等）/`removeStrategy(id)`，析构体先 `clearStrategies()`（在 `_factories` 成员析构前释放全部策略）；模块句柄保留到进程退出（防外部仍持 wrapper `shared_ptr` 时 dlclose UAF）。
- **理由**：同 `id` 覆盖原 map 项会立即析构正在运行的策略实例而旧 ctx 仍持裸指针（UAF）；`shared_ptr` 节点保证桶重排不复制销毁工厂结构（16 工厂扩容测试验证每工厂恰好析构一次）。

#### （5）`ParserAdapter.h/.cpp`
- 新增 `_hInst`、`_owns_api`（`init` 创建为 true，`initExt` 外部注入为 false）、`_released` 并在 ctor 初始化；析构调幂等 `release()`。
- 原 `_parser_api` 为空或 `_parser_api->init` 返回 false 时仍 `return true` 的 bug 修复：现在如实返回 false 并走清理（`init` 中间失败也经 `release()` 回收 `_cfg` retain/句柄/实例）。
- 修 `initExt` 中 `_exchg_filter` 迭代器与 `_code_filter.end()` 跨容器比较 UB；`_bd_mgr`/`ay` 判空与 `ay->release()`。
- `release()` 顺序：`registerSpi(NULL)` → `disconnect()` → `release()` → 仅自有实例 `_remover` 删除（外部注入绝不 delete）→ 实例销毁后 `free_library(_hInst)` → `_remover=nullptr` → `_cfg->release()` 配对 retain 置空。理由：先停回调与线程、再删实例、最后卸载动态库，顺序颠倒即 UAF。

#### （6）`WtUftEngine` 与 `WtUftTicker`（`WtUftRtTicker`）
- `WtUftEngine`：新增非虚 `stop()`（停并删除 `_tm_ticker` 置空，析构复用）、`clearContexts()`（先 `detachForShutdown` 再 `_ctx_map.clear()`）与停机链辅助接口（见第九章复核修正记录）；`addContext` 拒空与拒同 `sid` 覆盖；`run` 重建 ticker 前先停删旧实例。
- `WtUftTicker`：`_stopped` 原子化；10s/10ms 死睡眠改 `cv.wait_for` 条件变量可唤醒等待；`stop()` 置标志、`notify_all`、判 `joinable` join 并 `_thrd.reset()` 幂等，析构也调 `stop()`；ctor 初始化 `_s_info(NULL)`；`init`/`run` 对 `_engine/_s_info` 判空——会话 ID 配错时打错误日志拒绝启动线程，不再 SIGSEGV（已用坏会话配置实测 `rc=0` 优雅停机）。
- **理由**：10s 死睡眠卡住停机；非原子 `_stopped` 数据竞争与二次 `join` 抛异常；会话不存在直接崩属于 Runner 健壮性缺陷。

#### （7）`WtUftRunner` 与 `main.cpp`
- `config()`：检查 `basefiles` 结构、`initEngine`/`initParsers`/`initTraders`/`initUftStrategies` 返回值，失败返回 `false`（外置 yaml 分支确保 `var->release()` 后返回）；`initDataMgr` 缺 `data` 段只告警保持兼容；`notifier` 可选。
- `initParsers`/`initTraders` 两遍法：Pass 1 在加载模块/`init` 前预查 active 项重复/空 `id`；Pass 2 检查 `adapter->init` 与 `addAdapter` 返回值。
- `initUftStrategies` Pass 1 在创建任何实例前检查所有 active 策略 `id` 非空唯一、`name` 非空、`trader` 已存在（零半成品残留）；Pass 2 检查 `createStrategy` 非空且 **`stra->self()->init(params)` 返回 true**（失败 `removeStrategy` 回收并返回 false），绑定已验证 trader 后才建 ctx 并 `addContext`。
- 幂等安全停机链 `cleanup()`（初版顺序及复核修正后的最终顺序见 3.2(7) 补充与第九章）：`main` 检查 `runner.config()` 返回 false 时 `cleanup(); WTSLogger::stop(); return 1;`；正常退出先 `cleanup()` 再 `WTSLogger::stop()`；信号退出标志 `_to_exit` 改 `std::atomic<bool>`。
  - **最终 8 步安全停机顺序**（初版顺序经主线程复核发现「先毁 ctx 后停策略 timer」UAF 窗口后重构，详见第九章 R-01）：① `_uft_engine.stop()` → ② `_parsers.release()` → ③ 逐个 `TraderAdapter::release()`（join 网关回调线程但保留 adapter 对象）→ ④ `_uft_engine.detachContextsOnly()`（ctx `_trader/_strategy` 置空但 ctx 对象存活）→ ⑤ `_uft_stra_mgr.clearStrategies()`（销毁策略并 join 其内部 timer 线程，此间 ctx 仍存活且 `stra_*` 判空兜底）→ ⑥ `_uft_engine.clearContexts()` → ⑦ `_traders.release()` → ⑧ 释放 `_config` 并置空。
---

### 3.3 `WtCore` 与其他核心/工具模块改动说明

- **`WtCore`（11 文件）刻意只改底层安全与格式适配，不改 CTA/HFT/Sel 交易账本业务逻辑**：
  - `EventNotifier.h/.cpp`：同步上述 MQ 通知器全套修复（保留 chart/trade 扩展方法）。
  - `CtaStraBaseCtx.*`、`HftStraBaseCtx.h`、`SelStraBaseCtx.*`：`fmtutil::format` 改 `std::string` 后的模板日志适配与 `format_to_n` 限长。
  - `TraderAdapter.cpp`：仅 `wt_strcpy` 越界误用限长修复；`WtArbiExecuter/WtDiffExecuter/WtLocalExecuter`：`wt_strcpy` 源长度误用改 `wt_strncpy_s`。
- **`WtExeFact` 6 个执行单元、`WtDataStorage`（Reader/Writer）、`WtMsgQue/MQClient.cpp`、`WtUftStraFact/WtUftStraDemo.cpp`、`TestUnits/test_utils.cpp`**：全部是 `fmtutil::format` 返回 `std::string` 后的机械安全适配（局部 `std::string` 变量或调用内 `.c_str()` 同步消费），适配根除 512B 溢出的新签名，无业务逻辑变化。
- **`WtShareHelper/ShareBlocks.cpp`**：共享块名称/键写入限长。

---

### 3.4 行情与交易网关（`Parser*` / `Trader*`）

#### （1）`ParserEsunny`（F3）
- **`quote.volume` 增量补全**：按 `VolBaseline{total, tradingDate, valid}` 在 `_volMtx` 短锁内维护（锁外调 `handleQuote`），同 `trading_date` 且累计量不减时给 `total - last`；首帧/跨 `trading_date`/累计回落重基线给 0（不注入巨额假量尖峰）。**基线键用 `trading_date` 而非 `action_date` 的理由**（测试驱动的修正）：同一夜盘跨零点（23:59→00:01）累计量连续不应重置基线丢增量；夜盘开市 21:05 自然日与早间相同但已是新交易日，累计量重置须建新基线。
- **交易日历精确入参**：`QDateTimeStamp` 栈数组剔除分隔符得 `action_date` 与 `action_time`（HHMMSSmmm），以 `action_time/100000`（`HHMM`）调 `calcTradingDate(pid, baseDate, HHMM, false)`（无空格异常帧回退当前时间），替代原「本机小时与行情小时差」启发式推日。
- **热路径零堆分配解析**：`string_view` 按 `|`/空格下标切分（ZCE 品种大写 `AP610`、非 ZCE 小写 `ao2701` 与原 `split` 规则一致，短串/未知合约安全跳过），`exchg` 用 `wt_strncpy_s`。
- **订阅 lost-wakeup 闭合与成员线程**：成员 `std::thread m_subThread` + `m_pendingSubs`（同一把 `mtx`）：worker 在锁内 `cv.wait_for(60s, pred)` 检查 `_stopped || (_ready && !m_pendingSubs.empty())` 后锁内 `swap` 批次再锁外订阅；`subscribe` 在 `mtx` 内写 `m_filterSubs`/`m_pendingSubs`、确保 worker 已启动并 `notify_all`。`OnApiReady` 改 `cv.notify_all()`，`m_bReady`/`m_bStopped` 原子化；60s 未 ready 保留 pending 不退出 worker。从模型上消除「取快照后入队信号已丢」的窗口。
- **退订与白名单**：`unsubscribe` 同步从 `m_pendingSubs` 与 `m_filterSubs` 擦除（修退订后被悄悄重订），SDK `UnSubscribe` 加 `m_apiMtx` 保护；worker 批次内逐个复查仍在 `m_filterSubs` 才订阅；白名单跳过在批次末打一条汇总 `LL_WARN`（含数量、白名单与前 10 个样例），消除整日静默零行情无告警。
- **停机与构造初始化**：`disconnect` 幂等：置 `_stopped` 唤醒 `cv` → join worker（防自 join）→ `m_apiMtx` 内 `SetSpi(nullptr)` + `m_funcDestroyer` 销毁 API 置空 → 清 volume 基线 → 最后释放模块句柄并清空函数指针。ctor 显式初始化全部原未初始化成员（含 `m_isFuture` 原随机决定订阅 `|F|`/`|O|` 的问题）。

- **复核后强化（第九章 R-02 与 9.4.3）**：`OnApiReady` 绝不写 `m_bStopped`（修停机 join 永久卡死），`disconnect` 先 `SetSpi(nullptr)` 断回调源 → 锁内 move 成员线程到局部出锁 join → 再销毁 API 与释放 SDK 库句柄，全程 `m_lifecycleMtx` 串行化、无 self-detach、重 `init` 先清旧态、失败自清理；统一锁序 `m_apiMtx -> mtx` 使「查 `m_filterSubs`+`Subscribe`」与「删表+`UnSubscribe`」原子互斥（并发退订绝不重订）；掉线或 API null 中断批次时把剩余合约重灌回 `m_pendingSubs` 并在 API-null-但-ready 残留时做 200ms 可中断退避防忙旋，重连后自动补齐；时间戳改严格固定宽度 `parseQuoteTimestamp`（毫秒右补零/截 3 位并规范 `action_time` 为 9 位，非补零日期等非法格式整体回退本机时间）；`OnDisconnect` 清空 volume 基线防重连假量尖峰；持锁内不再调外部 `write_log` 回调。

#### （2）交易网关改动
- **`TraderCTP`/`TraderCTPOpt` `orderInsert`**：`ReqOrderInsert` 非 0（如 `-2` 流控未发出）改返回负值（原返回 0 被上层误判已发出，产生永不回报幽灵单）。
- **`TraderCTP` 拒单回显兜底**：`OnRspOrderInsert` 错误分支在 `makeEntrust` 失败时不再只发 `onTraderError`（会被适配器按非撤单错误忽略丢拒单），而是构造带正确 `exchg`（`ExchangeID` 空时用 `m_bdMgr` 按裸码兜底查合约补全并 `setContractInfo`）和从 `OrderRef` 生成 `eid` 经 `m_eidCache` 回填 `usertag` 的 fallback `WTSEntrust` 调 `onRspEntrust`；`OnErrRtnOrderInsert` fallback 同样补交易所兜底与 `setContractInfo`。
- **`TraderMocker`（复核冒烟发现并修复）**：`registerSpi` 补 NULL 判空（原 `registerSpi(NULL)` 必 SIGSEGV）；`disconnect` 统一停 `_io_service`、关 `_b_socket`、对 `_thrd_match`/`_thrd_worker` 判 `joinable` join 并 `.reset()`，`release()` 复用 `disconnect()`，`~TraderMocker` 先 `disconnect()` 再释放容器，`connect` 复位 `_terminated` 与 `_io_service`。理由：原 `disconnect` 不置空不 join worker，`release` 因 `_terminated` 早退漏停 worker（UAF）或重复 join 抛异常。
- **其它 14 个网关 `.cpp`（`ParserShm`/`ParserUDP`/`ParserXeleSkt` 等 + 11 个其它 `Trader*`）**：纯 F1 `fmtutil::format`/`wt_strcpy` 兼容与限长替换，无逻辑变化（`TraderHuaX.cpp` 仅改跨平台兼容处，Windows 专用 `strcpy_s` 未动）。

---

**复核补充治理（第九章 R-03 与 9.4.2-13/14）**：
- `TraderCTP`/`TraderCTPOpt` 停机死锁根因治理：`m_bStopped`/`m_bInQuery` 原子化，`disconnect` 第一时间置 `m_bStopped=true` 并在 `m_mtxQuery` 下清队列（不再 push lambda 等执行置标志），worker 所有队列操作在 `m_mtxQuery` 内按值弹任务锁外执行、执行完复位 `m_bInQuery` 保留 1s 流控间隔；join 完 `m_thrdWorker` 与 `m_thrdPosQry`（30s 死睡拆成 1s 间隔检查）后才 `Release` API，`release()` 统一复用幂等 `disconnect()`，析构先 `disconnect()` 保证无 joinable `std::thread` terminate；`connect` 重置停止标志并清旧队列支持重连。
- `TraderCTPOpt` `quoteInsert` 非 0 改返回负值回滚报价 undone 预占；`CTPOpt`/`TraderCTP` 拒单 fallback 补齐方向/开平/价格类型/`ContractInfo` 与 `usertag` 缺失时 `onTraderError` 保底；`makeEntrust` 补 `ExchangeID` 空按裸码兜底查合约；`CTPOpt` `registerSpi(NULL)` 同步清 `m_optSink`；`TraderCTP` `OnRspError` 等漏判 `m_sink` 处全部补判空。
- `TraderEsunny` `UdpClient::Close` 改幂等：Windows `WSACleanup` 收入条件块内（防重复 Close 减穿 Winsock 引用计数），Linux 分支真正 `::close(m_Socket)` 关闭 fd 并置 `-1`（修历史每次重连泄漏一个 UDP socket fd）。
- `TraderMocker`：`_terminated`/`_listener` 原子化与调用点局部快照（消除 TOCTOU）、`self` 线程 `disconnect` 不 reset joinable `std::thread`（防 `std::terminate`）而由外部线程后续 join、`login`/`connect` 防覆盖运行中线程、`generation` 代际号使重连后旧排队下单/撤单任务直接丢弃不复活、`_socketMtx` 串行化 socket close/reconn/delete 与醒来复查 `_terminated` 消除 UAF、`entrust`/`action` 用 RAII `shared_ptr` 自定义 deleter 保证任何执行/早退/未执行路径 retain/release 恰好 1:1（修 `orderAction` 早退漏 release），固定数组全部 `format_to_n`。

---

### 3.5 回测撮合框架（`src/WtBtCore`）——F4

#### （1）`HftMocker.cpp` 随机源与单号确定性
- 删除 `srand(time(NULL))`、`srand(getCurMin())` 与全局 `rand()`，改 `thread_local std::mt19937`（默认种子 `42`，`WT_BT_SEED` 环境变量可显式覆盖为非零固定种子）；`makeLocalOrderID` 改固定起点 `100000` 原子递增；`splitVolume` 修 `vol==0` 早退与 `length` 边界。
- **理由**：墙钟秒重播种使同一配置跨秒跑出不同拆单与结果，并污染进程全局 `rand` 状态。`UftMocker` 内部也不再调用随机 `splitVolume` 拆碎成交。

#### （2）`UftMocker.h/.cpp` 撮合真实性
- **真实买卖方向**：`isBuyOrder = (ordInfo._isLong == (ordInfo._offset == 0))`（开多买、平多卖、开空卖、平空买），撮合对手价/对手量/限价判断全部按真实买卖方向；策略回调 `isLong` 参数仍传持仓方向保持接口契约。理由：原平多按 ask 成交导致方向与价格虚高。
- **平仓盈亏符号**：`offset==1` 与 `offset==2` 统一 `(trdPx-openPx)*qty*volScale` 且 `!isLong` 取负；明细清理改 `remove_if` 删除零量节点并防除零。理由：原 `offset==1` 的 `if (isLong) profit *= -1` 把平多盈亏正负完全颠倒。
- **FAK/FOK 真语义**：`OrderInfo` 加 `_flag`；下单与 `stra_buy/sell` 全透传 `flag`；FAK/FOK 在 `placeOrder` 中以 `postTask` 投递当拍撮合任务到 `procTask` 执行（不在 `placeOrder` 内同步撮合的原因：避免在 `OrderRouter` 登记 `localid` 前触发成交/撤单回调造成「先发后登」丢失）；`procOrder` 内 FOK 不足全额或价格不达则 `0` 成交全额撤，FAK 成交对手量内部分后剩余立即撤（任何路径均不跨 tick 留场）。
- **不伪造 `on_entrust(true)` 与真实拒单回调**：删除全部 `on_entrust(true)`（与实盘一致）；`error_rate` 在下单受理时只掷骰一次（原每 tick 重掷导致活单每拍暴毙），与仓位不足一样走 `postTask` 延后发 `on_entrust(false)` 在前、伴生 `on_order(isCanceled=true, leftQty=未成交量)` 在后，不预冻结。让拒单退避、tracker 清理、closeout 失败重试在回测可测。
- **精确冻结/解冻台账**：`OrderInfo` 记录 `_frozen_pre`/`_frozen_new`，冻结桶顺序与 `update_position` 扣仓顺序一致（非 CoverToday 先 `_pre` 后 `_new`；CoverToday 按 `isToday` 冻对应桶并先校验该桶可平量，不足整笔拒）；成交时按同序核减本单剩余冻结，撤单时精确归还剩余冻结并钳制不超持仓；`cancelOrderNow` 先删 map 条目再回调使重复撤/重入幂等只解冻一次。
- **`procOrder` 生命周期与快照**：全程只持值拷贝 `ord` 不持 map 引用跨回调；内部修改用短锁按 key 重查；`curTick` 取出 5 个标量后立即 `release()`（修多早退路径 tick 池泄漏）；删除每 tick 无成交假 `on_order(false)`；成交后按剩余量发一次 `on_order`；删除动作一律按 key 先删后回调。
- **`stra_cancel`/`stra_cancel_all`/`stra_get_undone`**：未知 id `stra_cancel` 返回 false；`stra_cancel_all` 支持空串全撤与两段/三段码归一匹配并返回实际 id 列表；`stra_get_undone` 修 `?:` 优先级 bug 并按真实买卖方向「买正卖负」加锁求和。
- **今昨滚动与生命周期**：修 `(PosItem&)it.second` 强转错误与仅 `frozen()!=0` 才滚动的 bug，改为对多空双向**无条件** `_prevol += _newvol; _newvol=0; _preavail=_prevol; _newavail=0`（每个交易日去重一次，同时清理跨日残留任务并精确归还旧挂单冻结）；`handle_init` 只调 `on_init`；每交易日 `on_session_begin` → 非零持仓 `on_position` 快照回放 → `on_channel_ready`（与实盘 `onChannelReady` 内 `reanchorPosBodAfterSync` 解除 `_pos_restore_pending` 的时序对齐）。
- **本地盈亏覆写与枚举/CSV**：用 `override` 覆写 `IUftStraCtx` 已有的 `stra_get_local_posprofit`/`stra_get_local_closeprofit`（不占新虚槽）返回 mocker 真实 `dynprofit()`/`closeprofit()`；`stra_enum_position` 传真实 `it->first` 并快照后锁外回调；`trades.csv` 补齐 8 列、`closes.csv` 补齐 13 列、`positions.csv` 空头写 `SHORT`、`_strategy` 调用全判空。
- **任务泵与析构**：`procTask` 加 `_proc_task_running` 防重入，锁内按值 move 出队再解锁执行，FIFO 排空；析构清任务并在工厂存活时删除自有策略，`StraFactInfo` 析构判空并释放模块句柄，`init_uft_factory` 补工厂符号/实例判空。

- **复核后强化（第九章 9.4.4）**：`curTick==NULL` 时 FAK/FOK 仍当拍 `cancelOrderNow` 终结不跨拍；`update_position` 用订单台账算出的同一对 `(preUse,newUse)` 扣 `_prevol/_newvol` 保证多平仓单乱序成交后无幻影冻结；`on_session_end` 先调策略回调再 `procTask()` 使收盘撤单/FAK 当日闭环后落 CSV，`on_session_begin` 对残留活单逐个 `cancelOrderNow` 补发撤成终态、`procTask` 排空残余异步任务（不丢未发拒单）再今昨滚动，并将今昨滚动去重与策略 session begin/end 配对解耦；`procTask` 加锁内状态与异常必复位 + 单泵 10 万步硬预算防无限重报挂死；`update_dyn_profit` 盘口 0 回退最新价、`stra_get_undone` 统一归一合约匹配并核对三段品种段、`stra_quote` 全腿 id 关联撤单、`trades.csv` `action` 与回调 `offset` 一致、`funds.csv` 浮盈汇总填入；`WtBtCore` 单号函数改名 `makeBtLocalOrderID` 消除与 `WtCore` 强符号同名冲突，`splitVolume(double)` 参数防御。

#### （3）`HisDataReplayer`——`pre_close` 补全（绝不伪造开盘价）
- `init` 解析 `replayer.preClose` 外部映射：通过 `preCloseKeyCandidates` 生成原串、`CodeHelper` 归一 `EXCH.CODE`、大写交易所与 CZCE 3/4 位月互认别名键同时写入 `_pre_close_cfg_map`，非空打 WARN 级审计日志（文案标明 fallback 兜底）。
- 私有非虚 `fillPreCloseIfNeeded` 在全部 **6 处** `_listener->handle_tick` 前调用，优先级（复核后最终口径，第九章 R-25）：**源数据自身有效 `pre_close`（排除 `<=0`、NaN 与超大缺失哨兵）> 紧邻上一回放交易日最后有效成交价（仅当该合约缓存最后价交易日恰等于 `_prev_active_tdate` 才采用，合约隔日缺数据时不拿前天旧价冒充）> 外部 `replayer.preClose` 兜底（用于首日或无紧邻前日数据时）**。首日无来源且无外部 cfg 时如实保留 0，**绝不用开盘价/最新价伪造**。
- 跟踪 `_last_active_tdate`/`_prev_active_tdate`（日内多合约夜盘跨零点 `_cur_tdate` 恒定不重复切日），`reset()` 与 `init()` 同步清空推导缓存与跟踪变量；`run_by_bars` 在 `handle_session_begin` 前先更新 `_cur_tdate` 使回调内 `get_trading_date()` 为新交易日。`IDataSink` 类定义块一字未动。

---

### 3.6 构建门禁、测试与运维脚本

- **CMake**：
  - 根 `src/CMakeLists.txt`：定义 `WT_FUTU_WARN` 默认 ON（仅 `-Wall -Wextra`，无 `-Werror`），补 `ENABLE_TESTING()`（修顶层 `ctest` 报 `No tests were found` 却 `rc=0` 假绿；实测加该指令前后 `.o/.a/.so` sha256 全不变）。
  - 5 个可执行 CMake（`QuoteFactory`、`WtDtPorter`、`WtPorter`、`WtRunner`、`WtUftRunner`）补 `add_dependencies` 指向 POST_BUILD 拷贝的全部模块目标，消除首次 `-j` 零缓存构建拷贝尚未生成 `.so` 的竞态（基线首构即在此失败）。
  - `src/WtFutuCore/CMakeLists.txt`（仅构建文件）：去自相矛盾的 `-flto` 顶部注释与重复 `WT_FUTU_WARN` option、移除 `INSTALL` 块（防旧私有头/旧 ABI 二进制 `make install` 到系统目录混用；已核实部署脚本不依赖）。
  - `src/WtBtCore/CMakeLists.txt`：注册 `test_uft_mocker` CTest 目标。
  - `src/TestUnits/CMakeLists.txt`：F5 测试源显式归入 `TestUnitsUft`（保持 `WtCore`/`WtUftCore` ODR 分离），把独立 `main` 的 `test_event_notifier.cpp` 与假库源从主 `SRCS` 排除，注册 `test_event_notifier`/`test_fake_mq` CTest 目标；给 `TestUnits`/`TestUnitsUft` 加 `-rdynamic` 与 POST_BUILD `nm -D` 门禁（`src/TestUnits/cmake/CheckTestUnitsNoWtCoreSymbols.cmake`：`nm` 失败即 fail、输出符号表异常小/空即 fail 防剥光假过、出现强 `T` `_ZN3wtp13TraderAdapter` 即 fail）。
- **测试**：`test_session.cpp`（原断言保留追加互逆断言）、`test_cancel_reject_contract_uft.cpp`（原 20 测试不动追加 5 个真适配器+真 ctx 集成契约测试）、`test_parser_esunny.cpp`（去 `assert` 改显式 `CHECK` 共 6 组）、新增 `test_uft_mocker.cpp`（6 组 `CHECK`）、新增 `test_f5_variant_stramgr_uft.cpp`（4 组 gtest）、新增 `test_event_notifier.cpp`+`fake_wt_msgque.cpp`（MQ 投递实测）。
- **运维预检脚本**：`check_strategy_uniqueness.py`、内嵌于 `wt_restart.sh`/`wt_runner_start.sh` 的 CORE 块三处 `_runner_active` 与 `asBoolean` 新口径同步（脚本提取三块字节相等断言），docstring 更新；`test_ops_scripts.py` 同步更新旧 `active:1` 断言并补 `active:1` 冲突测试与 14 值真值表/双路径测试。

---

## 四、虚表 ABI 与二进制布局核验

### 4.1 虚表槽位 0 增删、0 调序的证据

1. **头文件 sha256（与任务前基线比对）**：
   - 逐字节未改的公共虚接口头：`src/Includes/UftStrategyDefs.h`（`IUftStrategy`/`UftStrategy`/`on_cancel_reject` 槽位/`IUftStrategyFact`）、`src/Includes/IUftStraCtx.h`、`src/Includes/ITraderApi.h`（`ITraderSpi`）、`src/Includes/IParserApi.h`（`IParserSpi`）、`src/WtUftCore/ITrdNotifySink.h`。
   - `src/WtBtCore/HisDataReplayer.h` 中 **`class IDataSink { ... };` 定义块逐字节未变**。
   - 其余改动的 `Includes/*.hpp`（`WTSTradeDef.hpp`/`WTSObject.hpp`/`WTSSessionInfo.hpp`/`WTSMarcos.h`/`WTSVariant.hpp`）均为非虚内联/模板函数体改动，无类虚函数声明增删。
2. **运行时 `vptr` 槽位符号比对**（直接读进程内对象各基类子对象的真实 `vptr`，逐槽 `dladdr` 取符号名，对比基线 `/root/fw_base_build` 与终验构建）：
   - `UftStraContext` 经 `IUftStraCtx*`：**95 个槽 0 差异**。
   - `UftMocker` 经 `IUftStraCtx*`：95 槽中 93 槽完全一致，**仅槽 59、60（`stra_get_local_posprofit`/`stra_get_local_closeprofit`）原位替换为本类覆写**（槽号不变、无插入无移位）；经 `IDataSink*` **25 槽 0 差异**。
   - 结果存于 `/root/fw_runtime_vtable_verify.json`（复核若新增非虚方法不影响该结论，仍会重跑验证）。

### 4.2 私有布局已变——未来若上线必须「整包同批部署」

新增私有成员导致 **`sizeof`/成员偏移变化**的类包括：`wtp::TraderAdapter`（`WtUftCore`）、`wtp::ParserAdapter`、`wtp::UftStraContext`、`UftStrategyMgr`（map value 布局），以及回测侧 `UftMocker`/`HisDataReplayer`/`WtUftRtTicker`/`WtUftRunner`。尽管虚表槽位未变，**未来批准上线时必须用同一构建产物整包原子替换 `WtUftRunner` 可执行文件、`libWtUftCore.so`、`libWtFutuCore.so` 及同批网关/基础库 `.so`**，严禁只换 `libWtFutuCore.so` 或新旧 `.so` 混跑。回测侧 `WtBtCore` 为静态库链进 `WtBtRunner`，回测也必须用同一构建的 `WtBtRunner` + `libWtUftCore.so` + `libWtFutuCore.so` 整套运行（本次回测脚本专门纠正了旧脚本混用基线旧 Runner/旧 `libWtUftCore.so` 的做法）。

---

## 五、最终零缓存终验实测数据（复核修正后同一批二进制实测）

### 5.1 构建与源树一致性
- `verified_sync.py` 同步并逐文件 sha256 校验，最终工作树与两棵 ext4 构建源树 **1878 个非 Markdown 源文件 sha256 三者全等**（口径排除 `build`/`build_*`/`__pycache__`/`.o`/`.pyc` 与 `.md` 文档自引用）。
- 删除旧构建目录后全新配置 `/root/fw_release_final/build`（`CMAKE_BUILD_TYPE=Release`）对默认 `all` 目标 `-j10` 零缓存全量 Release：**`CMAKE_RC=0`、`BUILD_RC=0` 一次通过**（起止 `2026-12-24T22:03:33+08:00` ~ `2026-12-24T22:15:58+08:00`）。首轮验收后所有复核修正均在同一源码状态下经此次全新零缓存构建产出最终二进制，不存在新旧 `.so` 混跑。
- **完整构建谱系（诚实精确披露，绝不混称）**：① 第二轮全新零缓存 Release：删除旧 build 全新 cmake + all -j10（22:03:33–22:15:58）一次 CMAKE_RC=0/BUILD_RC=0，包含全部 33 项复核修复代码（除后续纯告警清理与测试断言修正外生产逻辑已同）；② 随后仅修正 3 处新增测试自身的预期笔误（生产逻辑 0 改动），增量重链 2 个测试目标后 Release 全绿；③ 编译警告复查发现 3 个头文件中 len==0 分支 strnlen 按目标 sizeof(32) 对 CTP char[31] 源字段的静态上界告警及 2 处 ctor 初始化顺序告警，在 /mnt/d 改为直接走 wt_strncpy_s（遇 NUL 即停）并修正初始化顺序（类布局/虚表/业务语义 0 变化），同时给 WtOptionCore/CMakeLists.txt 补 WTSUtils PUBLIC 链接声明修复 ASan all 链接缺口；verified_sync 同步后三棵源树非文档/非测试日志源文件 sha256 逐一相等（数量由上方 SRC_FILE_COUNT 占位符实时填入同一值）；④ 最终 Release 在原生 ext4 同一构建目录重新 cmake 并按 GCC depfile 依赖关系全量重编受影响目标（23:24:13–23:37:23，rc=0，strnlen 告警 0）；⑤ 随后 LSan 对比又定位到 TraderAdapter 懒创建 _orders 容器在析构漏释放（1 个 .cpp 内析构补 release，另测试夹具补 2 个 release），增量重编后再次全量重跑全部 Release 测试、ctest、nm、冒烟、vptr、回测与 Python 测试——本报告所有 Release 实测数字均来自最后这次重编后的二进制（结果文件 mtime 经 --min-mtime 强制校验新于最终重编起点）。ASan 构建谱系同理：先全新零缓存全量编译到 96% 暴露并修复 WtOptionCore 链接声明缺口，再同步最终源树全量 all 重编至 100%（23:42:37–00:15:44 BUILD_RC=0），最后随 _orders 释放修正做同树增量重编并全部重跑 6 个 ASan 套件通过。

### 5.2 Release 测试、`ctest`、`nm` 与冒烟

| 测试项 | 条件 | 结果 |
|---|---|---|
| `TestUnits` | 无 filter、独立 cwd `< /dev/null` | **484/484 PASSED，`rc=0`**（含新增 `ReviewF1*` 5 个用例与全部原断言） |
| `TestUnitsCore` | 无 filter | **52/52 PASSED，`rc=0`** |
| `TestUnitsUft` | 无 filter | **35/35 PASSED，`rc=0`**（含原 20 + F5 5 + 新增 `ReviewTraderAdapter` 6 及 F5 变体等） |
| `test_parser_esunny` / `test_uft_mocker` / `test_event_notifier` | 显式 `CHECK`（非 gtest 二进制 Release `-DNDEBUG` 下断言有效） | **全部 `rc=0` 通过**（`6 组原有 + 4 组复核回归共 10 组 CHECK 全过，`rc=0``、`原 6 组 + 复核 5 组共 11 组 CHECK 全过（0 failed CHECK），`rc=0``、``confirm=false` ABI 验证、NULL 安全、精确计数（LOG=4/GRP=2/NOTIFY=2/TRD=25+25）与 destroy=1 全过，`rc=0``） |
| 顶层 `ctest` | `ctest --output-on-failure -j4` | **36/36 全过**（`100% tests passed, 0 tests failed out of 36`） |
| `nm -D` 强 `T` `wtp::TraderAdapter` | 三个测试目标统计 + POST_BUILD 门禁 | **`TestUnits`=0、`TestUnitsUft`=0、`TestUnitsCore`=0（POST_BUILD 门禁同样 0 强 T 通过）** |
| Python 测试 | `PYTHONDONTWRITEBYTECODE=1` / `-B` | ops **49/49 OK（`Ran 49 tests ... OK`）**；UI **16/16 OK（`Ran 16 tests ... OK`）** |
| `WtUftRunner` 离线冒烟 | 最终零缓存二进制 | ****7/7 PASS**：5 个非法配置全部 `rc=1` 命中预期错误原因快速退出；2 个 `TraderMocker` 真实后台线程运行中的正向用例（含坏 session ID）`SIGTERM` 后 `rc=0` 优雅停机退出** |

### 5.3 ASan + UBSan（无排除全跑）与 LSan 归因
- 构建与运行口径：`RelWithDebInfo` + `-fsanitize=address,undefined -O1 -g -fno-omit-frame-pointer`：先在 `/root/fw_asan` 全新零缓存（删除旧 `build`）全量编译推进至 96%（`22:24:01` 起），仅在两个未直接依赖本批测试目标的 `WtOptionCore` 外围测试链接处暴露既有缺 `WTSUtils` 链接声明问题（`libWtOptionCore.so` 残留 `WTSCfgLoader` 未定义符号），补 `WtOptionCore/CMakeLists.txt` PUBLIC 链接 `WTSUtils` 后，同步最终全部源文件在同一原生 ext4 构建目录完成 `all` 全量重编（`CMAKE_RC=0`、`BUILD_RC=0`，`2026-12-24T23:42:37+08:00` ~ `2026-12-25T00:15:44+08:00`），随后在该最终二进制集上无排除运行全部 6 套件；`ASAN_OPTIONS=allow_user_segv_handler=0:detect_odr_violation=0:alloc_dealloc_mismatch=0`、`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0`、`LSAN_OPTIONS=exitcode=0`（LSan 单独统计）。
- 6 套件最终结果（详表见 9.6.4）：**ASan 硬内存错误合计 0、UBSan `runtime error` 合计 0，全部套件 `rc=0` 且测试全过（6 套件全部 `rc=0` 且测试全过，ASan 硬错误与 UBSan `runtime error` 均为 0）**。
- 旧 `WTSObject.hpp:104` 共 7 处析构后访问 UBSan 与旧 `*QuoteRfq*` `global-buffer-overflow` ASan 硬错误均保持为 0（全跑未排除）；`WTSVariant::create(double)` 的 `DBL_MAX` 栈溢出、午夜 K 线 `secMins` 越界等复核新修路径均有专门测试在 ASan 下通过。
- **LSan 归因（诚实列出）**：各套件 LSan 报告（`LSAN_OPTIONS=exitcode=0` 仅统计不判失败）：`TestUnits` 80,127 B / 1388 次分配、`TestUnitsCore` 42,608 B / 151 次分配、`TestUnitsUft` 15,360 B / 40 次分配、`parser_esunny` 0 B / 0 次分配、`uft_mocker` 2,185 B / 39 次分配、`event_notifier` 0 B / 0 次分配。**栈帧逐块精确归因（非笼统掩盖）**：① `TestUnits` 的 80,127 B/1,388 次与 `TestUnitsCore` 的 42,608 B/151 次主要来自既有全局/单例缓存驻留（`WTSCfgLoader` 配置树节点、`WTSBaseDataMgr::loadSessions` 原始 `new` 的 `WTSSessionInfo` 会话缓存、测试夹具未 release 的合约对象等，栈顶与初轮完全一致）；② `TestUnitsUft` 剩余 **15,360 B / 40 次**经逐块核对恰好 100% 等于既有测试夹具 `UftCancelRejectContractTest::SetUp` 第 143 行 `WTSCommodityInfo::create`（8,320 B/20 次）与第 149 行 `WTSContractInfo::create`（7,040 B/20 次）——原测试注释明确写「`_comm`/`_contract` 有意不释放：适配器内部可能仍有引用」；③ `uft_mocker` 的 2,185 B/39 次中最大头 1,280 B/8 次栈顶已核实为 `WTSBaseDataMgr::loadSessions` 的 `WTSSessionInfo` 缓存驻留（其余为测试夹具/对象池引用驻留）；④ `parser_esunny` 与 `event_notifier` LSan 均为 **0**。所有新增拒单发射器队列任务、EventNotifier `poll_one` flush、RAII `shared_ptr`/`WtsObjRefGuard` 在 ASan 下均无泄漏报告（`event_notifier` 全 0 直接验证）；复核过程中 LSan 还帮助我们发现并顺手修掉了一个真实产品侧小泄漏——`TraderAdapter` 懒创建的 `_orders` 容器原先在析构时不释放，补上 `_orders->release()` 后 `TestUnitsUft` LSan 从初轮 `17,824 B/60` 进一步降至 `15,360 B/40`（该修正也同步惠及全部既有用例）。全局静态缓存析构顺序复杂，未强改单例回收以防静态析构期二次崩溃。

### 5.4 回测撮合确定性与 `preClose` 日亏链（最终零缓存二进制整套实测）
- **原生无 `LD_PRELOAD` 2 次连跑**：`rc=0/0`；`trades`/`closes`/`funds`/`positions` 逐字节一致分别为 `True`/`True`/`True`/`True`；成交笔数 `[3057, 3057]`、平仓笔数 `[1774, 1774]`。
- **全时钟确定性 shim 下两版不同 `time()`（`1700000000` vs `1800000000`）各跑**：4 CSV 逐字节一致情况 `True（`{'trades.csv': True, 'closes.csv': True, 'funds.csv': True, 'positions.csv': True}`）`。
- **原生偶发抖动诚实说明**：策略业务代码混读真实 `steady_clock`（位置见第七节红线内未改清单）会在无 shim 时引起偶发同拍内订单先后差（±1 笔级），固定时钟后逐字节一致证明 mocker 撮合/任务队列/单号/随机源本身确定。
- **`replayer.preClose` 日亏链 A/B**（临时测试 yaml `maxDailyLoss: -60000.0`，同固定时钟，不改线上参数）：

| 组 | 实测结果 | 结论 |
|---|---|---|
| D1（无外部 `preClose`） | 成交 3037、平仓 1767；`D1_no_external_preClose_numeric_halt_suppressed` = **True**（`Daily loss limit breached` 为 0） | 源 `pre_close` 为 0 且无外部兜底时 `hasInvalidCloseBasis()` 为真，数值日亏强平被抑制（不用 `pre_settle` 或开盘价顶替） |
| D2（有外部 `preClose`） | 外部 `preClose` WARN 日志确认 `True`；`Daily loss limit breached` + `IRREVERSIBLE` 触发 `True`；成交 951、平仓 553 | 首日外部 `preClose` 兜底补齐日亏锚使锚有效，回测日亏强平链真实触发解锁可测；多日回测第 2 天起自动切换前日真实收盘推导价 |

> 注：D2 日志若仍见每合约首拍 1 条基线告警，属策略 `on_tick` 内 `markToMarket` 先于 `_portfolio->onTick` 填 `preclose` 的内部顺序（`WtFutuCore` 红线未改），后续同拍已填锚并由 D2 真实强平证实有效。

---

## 六、线上只读状态核查（截至 2026-12-24 22:24:59 +08:00）

- 核查时间：`2026-12-24 22:24:59 +08:00`（只读 SSH 执行 `ps`/`md5sum`/`crontab -l`/日志读取与 `syslog` 查询，无任何写操作）。
- **Runner PID 说明**：早间原 PID `2526818`（`08:40:03` 启动）在 20:40 前持续未动；线上 crontab 原就配置的 **`40 20 * * 1-5 wt_restart.sh`** 于 **`20:40:01`** 由 cron 正常触发计划重启（syslog 记录 `CRON[2724372]`），当前 UFT Runner 进程为 **PID `2724473`**（启动时间 `2026-12-24 20:40:03`，PPID 1）。**本任务全程未登录重启线上 Runner、未改动 crontab 或线上参数。**
- **线上策略二进制未变**：当前运行进程 `/proc/2724473/maps` 实际加载的 `libWtFutuCore.so` 及磁盘文件 md5 均为 **`ffc40317d6e20f07f4472afa93a1a25f`**（与改造前一致，未替换为本次编译的任何产物）。
- **crontab 与看门狗**：crontab 仍为 **15 条**非空记录；`channel_watchdog.sh` 仍为 13:07 替换版本（md5 `cb36bafa8ce866a664e4404d415c58db`）。今日 `WD-MD-DOWN` 共 5 次且全部发生在 13:07:55 前（`09:12/09:42/10:12/10:42/11:12`），**13:07:55 之后（跨越 20:40 计划重启）`WD-MD-DOWN` 仍为 0 次**。
- 线上未部署本批任何新代码/新库。

---

## 七、未改动项、保留红线与后续建议

1. **策略层红线全部保持**：不解析柜台错误码/文本语义、`pre_settle` 不顶替 `pre_close`、不拆 `_cb_mtx`、`HaltGate` 保持 `legacy`、`useBilateralQuote` 保持 `false`、线上 `maxConsecutiveSameSide` 保持 5、实盘不伪造 `on_entrust(true)`、保留 `is_my_order` 跨策略归属隔离。`WtFutuCore` 业务 `.cpp/.h` **零修改**（本任务相对任务前基线业务 `.cpp/.h/.hpp` 逐字节零差异；非业务代码文件仅 `CMakeLists.txt`、纯追加 `AGENTS.md` 与新增的本报告 Markdown 归档文档）。
2. **复核后已闭环的原遗留建议项（不再列为未做）**：`WTSTradeInfo`/`WTSOrderInfo`/`WTSEntrust`/`WTSEntrustAction`/`WTSPositionItem` 默认构造未初始化枚举与字段已在本批补齐；`WTSVariant::create(double)` 的 32B `sprintf` 栈溢出、`WTSTradeDef` 其余无界 `wt_strcpy`/`strncpy` 与 `WTSTickData::setCode` 越界写已在复核顺手修掉并加 ASan 测试。
3. **仍保留的后续建议与已知限制（诚实披露，详见第九章 9.5 节完整清单）**：
   - 策略混读真实时钟导致原生回测偶发拍内抖动（精确位置：`FutuQuoter.cpp:56-64` `effectiveNowLocked` 叠加真实 `steady_clock` 差、`FutuQuoter.cpp:540` 与 `:730` 槽位 miss 用真实 `steady_clock`、`StrategyCoordinator.cpp:540` `requoteWallNowMs` 回落真实 `steady_clock`、`UftFutuMmStrategy.cpp:1383-1392` 用真实墙钟减回放时间算 `backlog`、closeout 重试链混用 `wallNowMs`/`wallHhmmNow`）。建议后续经业务授权在回测模式统一只读注入回放时钟，去掉对时钟 shim 的依赖。
   - 策略首拍 `markToMarket` 先于 `_portfolio->onTick` 填 `preclose` 锁存一次性告警的调用顺序（`WtFutuCore` 内未改）。
   - 池对象 `thread_local` 池生命周期与跨线程 `release` 调用契约、`WTSObject::release` 并发重复释放非线程安全契约（9.5-1）；致命栈回溯 `backtrace`/`backtrace_symbols_fd` 非严格 async-signal-safe 与 `sigaltstack` 彻底方案（9.5-3，部分 Runner 既有退出 lambda 含日志）；部分 `WTSLogger::initLogger` 对畸形 `logcfg.yaml`（如 `root: []` 结构不合法）缺结构校验的保护（建议后续补 fail-safe 校验）；退出期 LSan 全局缓存/测试夹具驻留治理。
   - `TraderAdapter` 自加载实例 `_remover`/模块句柄驻留策略、借用 `initExt` 存活契约与 `login` 边界、`onRspOrders` 快照生成-替换残余重叠窗口、`quote` 双腿共享 localid 历史限制、`HftMocker` 多线程/同进程多次回测 RNG 延续边界（均见 9.5 节详述与理由）。
4. **安全提醒**：已跟踪历史文件 `scripts/deployment/deploy-futu.sh:70` 曾硬编码线上 SSH 密码并推过远端，建议轮换密码并改密钥认证。本报告及本次新增脚本/测试均未写入明文密码（报告中也不出现任何线上密码明文）。

---

## 八、本次 F1–F5 与此前批次改动的归属边界

- 任务前已有 **139 个已跟踪文件相对 `HEAD` 处于 modified**（见 `/root/fw_task_baseline/pre_fw_git_diff_vs_head.patch`），另有 **22 个未跟踪条目**（`pre_fw_untracked_files.txt`）。
- 本报告全部「本次 F1–F5 改动」均相对 **`/root/fw_task_baseline`**（F1 动手前快照）计算，不把前序批次对那 139 个文件的旧改动算到本任务头上。
- 任务前遗留的 0 字节空文件 `=`（原名就在未跟踪清单中）在清理时删除，无内容损失。
- 下方完整文件表与归属标签（「首次」= 任务前相对 `HEAD` 干净由本任务首次改；「叠加」= 任务前已脏/未跟踪由本任务继续改）由脚本从当前磁盘与任务基线实时计算并去重断言生成（复核阶段若新增/再改文件也会自动纳入，第九章另说明复核修正涉及文件）。

## 九、全面复核发现与闭环修正（初轮零缓存验收后的深度复查专章）

> 本章为初版五阶段改造完成并通过首轮零缓存验收后，应要求对**全部改动**进行的第二轮全面复核记录。复核采用「主线程交叉指针/停机链/并发契约专项自查 + 3 个严格只读、职责互不重叠的独立复核子代理并行审查」方式，子代理全程未修改任何文件、未运行构建。所有复核结论均由主线程逐条对照当前源码与任务前基线 `/root/fw_task_baseline` 核实真伪与归属（剔除不准确假设、区分「本次新引入」与「历史遗留被本次触发/放大」），确认的问题一次性落地修复并补齐回归测试后，重新进行**全新目录零缓存 Release `all` 全量构建**与全套测试/ASan/UBSan/回测/冒烟/虚表验证。因此本章结论与当前最终磁盘代码严格一致。

### 9.1 复核组织与核实原则

- **主线程专项域**：Runner 停机顺序与 `UftStraContext` 外部/策略内部线程交叉裸指针（`_timer_ctx`、`_trader`、`_strategy`）、停机期 UAF 窗口；同时核对各网关 `release()`/`registerSpi(NULL)` 自销毁与幂等行为。
- **子代理 A（F1 基础层）**：`fmtlib`/`format_to_n` 数学边界与全仓 `fmtutil::format` 生命周期（190 处调用表达式逐一核对）、`wt_strncpy_s/len_s` 边界与重叠、 `WTSSessionInfo` 午夜与缓存、`WTSObject` 池释放、`WTSTradeDef` 限长、`CodeHelper` 边界、`TimeUtils`、`SignalHook` 异步信号安全、`StackTracer` demangle、`WTSLogger` 锁与 TLS 缓冲、`WTSVariant` union 与真值表。
- **子代理 B（F2 交易适配器/网关）**：`TraderAdapter` 台账锁与 `_mtx_reject` 去重、拒单并发时序、usertag 解析与合约拆分、`release` 生命周期与并发、`onRspOrders` 回放原子性、`ActionPolicyMgr`、两份 `EventNotifier`（投递/析构/RAII/ABI）、`TraderCTP`/`TraderCTPOpt`/`TraderMocker` 停机与回报回显、`TraderEsunny`。
- **子代理 C（F3/F4 行情网关与回测撮合）**：`ParserEsunny` 订阅/退订/断连/重连状态机、时间戳解析、成交量基线；`UftMocker` 方向、FAK/FOK、冻结可用量不变量、session 生命周期与任务泵；`HftMocker` 随机源/单号/`splitVolume`；`HisDataReplayer` `preClose` 推导。
- **核实取舍实例（不做盲目照单全收）**：子代理 A 指出 F1 的 `isLastOfSection(0)==true` 会在 `(0,2400)` 及含 `(0,230)` 段的会话导致下游 `uMinute--` 下溢与 `secMins` 越界读，建议「`uTime==0` 时不匹配 `2400`」。主线程核查 `test_session.test_allday` **原始 14 个断言**发现原断言明确钉死 `(0,2400)` 下 `isLastOfSection(0)==true` 且 `timeToMinutes(0)==0`（午夜同时是前日收盘边界与当日开盘），不能简单改回 `false` 让 `test_allday` 再次失败。最终采用「保留 `isLastOfSection` 原契约，在 `isInTradingTime(bStrict=true)` 用 `isFirstOfSection(0)` 区分真实开盘起点，并在所有消费侧做 `uMinute>0`/`minutes>0` 防下溢与 `secIdx` 越界保护」的方案，同时满足原测试契约与内存安全。
- **复核发现的归属标记**：下文条目标记 `【本次新引入】`（基线无此问题、由 F1–F5 改动直接引入）、`【历史缺陷被本次放大/触发】`（根因在基线已有，但本次新调用顺序/新接线使其从潜伏变为必经或高危路径）、`【历史遗留顺手修】`（复核中一并确认的历史缺陷，就近或同机制顺手修复）、`【保留披露】`（经权衡未改或仅部分收敛，见 9.5 节）。

### 9.2 复核发现规模、编号校验与新增测试规模

- 下文逐条编号的独立复核项共 **33** 项（P0/致命级 **R-01 ~ R-07** 共 7 项 + 9.4 节其余 P1/P2 与顺手修项 **1 ~ 26** 共 26 项；编号连续性、无跳号、无重复由落盘脚本断言验证）。各条标题以 `【本次新引入】`、`【历史缺陷被本次放大/触发】`、`【历史遗留顺手修】` 或复合标签标明归属类型；另有 **11** 项经核实存在但按架构契约/红线/风险收益权衡保留未改或部分收敛的限制，在 9.5 节逐条单独披露（绝不混入已修复项）。
- 复核阶段新增/扩展回归测试（最终 Release 与 ASan 下全部实跑通过）：
  - 新增 `TestUnits` gtest 文件 `src/TestUnits/test_f1_review_fixes.cpp`（**5** 个 gtest 用例，覆盖午夜 session 多形态、K 线工厂防下溢/越界、信号死亡 core/退出语义子进程实测、NaN/Inf/`DBL_MAX`、空指针与 `WTSTradeDef`/`WTSTickData` 限长和默认枚举）；
  - `TestUnitsUft` 扩展 `test_cancel_reject_contract_uft.cpp`（追加 **6** 个 `ReviewTraderAdapter` gtest：200 轮并发拒单压测、Volume=0 骨架补扣、同线程重入不死锁、`isError` 非 Canceled、严格 usertag 与 60 字符超长通道 id、8 线程并发 `release` 完成屏障、`orderInsert` 同步回调后 `ret<0` 两交叉象限含真 `UftStraContext` 孤儿回放与跨策略隔离；使 `TestUnitsUft` 总用例数由 29 增至 **35**）；
  - `test_parser_esunny` 扩展（追加 **4** 组显式 `CHECK` 测试，总组数 6→**10**：停机期持续迟到 `OnApiReady` 不卡死、30 轮 `unsubscribe`/`subscribe` 并发退订后绝不重订、断线与 API-null 批次重灌/退避/恢复补订、严格时间戳解析与断线成交量基线重置）；
  - `test_uft_mocker` 扩展（追加 **5** 组显式 `CHECK` 测试，总组数 6→**11**：NULL tick 下 FAK/FOK 当拍终结而 GFD 留存、多平仓单乱序成交桶不变量精确复原、跨日与 `session_end` 任务排空无僵尸单且异步拒单不丢、任务泵异常复位与 10 万步预算上限、`preClose` 多日优先级/合约隔日缺数据/CZCE 键兼容）；
  - `test_event_notifier` 升级（验证 `create_server` 真实两参 ABI 且 `confirm=false`、NULL 字符串入参安全、worker 与析构 `poll_one` 串行接力下尾批消息**精确总数不丢不重**、`destroy_server` 恰好一次）。

---

### 9.3 致命/P0 级问题与闭环修复明细

#### R-01【本次新引入】初版 `WtUftRunner::cleanup()` 先销毁 ctx 后销毁策略停 timer → 实盘 `closeout_timer` 访问已释放 ctx 的 UAF 窗口（主线程自查）

- **位置与根因**：初版 F5 `cleanup()` 顺序为 ①停 ticker → ②`_parsers.release()` → ③`_uft_engine.clearContexts()`（销毁 `UftStraContext` 对象）→ ④`_uft_stra_mgr.clearStrategies()`（销毁策略、析构置 `_shutting_down` 并 join 内部 `closeoutTimerLoop` 线程）。实盘策略（`WtFutuCore/UftFutuMmStrategy.cpp` `closeoutTimerLoop`，红线未改）的后台 timer 线程持有 `_timer_ctx` 裸指针直到策略析构才停止：在 ③ 与 ④ 之间策略 timer 醒来后读 `_timer_ctx->...`（含 `drainPendingCommands` 等）即访问已释放 `ctx` 对象；同时 ctx 析构若晚于网关回调线程停止，回调也可能打进半析构 ctx。另外 `UftStraContext` 有 10 个 `stra_*` 方法（`stra_get_position`/`stra_enum_position`/`stra_get_undone`/`stra_get_infos`/`stra_buy`/`stra_sell`/`stra_enter_long`/`stra_exit_long`/`stra_enter_short`/`stra_exit_short`）直接解引用 `_trader` 无判空。
- **修复方案**（全部非虚方法/函数体改动，虚表槽位 0 变化）：
  1. `WtUftEngine` 新增非虚 `detachContextsOnly()`：遍历 `_ctx_map` 对每个 `UftStraContext` 调 `detachForShutdown()`（先 `_trader->removeSink(this)` 再置 `_trader/_strategy/_event_notifier` 为空），**保留 `_ctx_map` 内 ctx 对象存活**；`clearContexts()` 改为调用 `detachContextsOnly()` 后再 `_ctx_map.clear()`。
  2. `UftStraContext` 给上述 10 个 `stra_*` 补齐 `_trader` 空指针守卫：数值类返回 `0.0`/`0`、下单 id 列表返回空 `OrderIDs`、单笔开平返回失败哨兵 `UINT_MAX`（与 `stra_cancel`/`stra_quote` 等原有判空口径一致，停机后策略内部线程最后一次醒来重入调用也绝不空指针崩）。
  3. `WtUftRunner::cleanup()` 改为严格 8 步幂等顺序（`_cleaned` 早退保护 + `_to_exit.store(true)`）：
     - ① `_uft_engine.stop()`（停并 join 引擎分钟 ticker）；
     - ② `_parsers.release()`（停并 join 行情网关线程，切断行情推入引擎/ctx 的来源）；
     - ③ 遍历 `_traders.getAdapters()` 逐个 `kv.second->release()`（内部先 `disconnect` join 完各交易网关回调线程，但 `TraderAdapter` 对象仍保留在 `_adapters` map 中存活供下一步 `removeSink`）；
     - ④ `_uft_engine.detachContextsOnly()`：**此刻所有引擎/行情/交易外部回调线程均已 join**，单线程环境下清空 ctx 的 `_trader/_strategy` 裸引用（ctx `_strategy` 为空不再回调策略）；
     - ⑤ `_uft_stra_mgr.clearStrategies()`：销毁策略实例，其析构置 `_shutting_down` 并 join 内部 closeout timer / 异步套利线程；此间 **ctx 对象仍存活于 `_ctx_map`**，即使 timer 在退出前最后一次读 `_timer_ctx` 也指向有效内存且调用 `stra_*` 有判空兜底、不再回调已析构/析构中策略；
     - ⑥ `_uft_engine.clearContexts()`：策略与外部线程均已退出后销毁已无引用的 ctx 对象（ctx `_trader` 已为 null，析构不会触碰已释放 adapter）；
     - ⑦ `_traders.release()`：清空 `_adapters` 释放 `TraderAdapter` C++ 对象（其 `release()` 已在第 ③ 步执行过，幂等直接早退并释放 `_stat_map`）；
     - ⑧ 释放 `_config`（`release` 后置空，配对 `retain`）。
- **回归验证**：`WtUftRunner` 冒烟 5 负向 + 2 正向（含 `TraderMocker` 后台 match/worker 真实运行中 `SIGTERM` 停机）全部通过且 0 超时；并发/停机相关测试在 ASan 下运行无 UAF/UB。

#### R-02【历史缺陷被本次放大/触发】`ParserEsunny` `OnApiReady` 把 `m_bStopped` 翻回 `false` + `disconnect` 先 join 后 `SetSpi(nullptr)` → 停机 `join()` 永久卡死

- **位置与根因**：`OnApiReady` 原有历史语句 `m_bStopped = false;`，基线每次订阅起局部 detached 线程、析构不 join 所以不卡停机；F3 改为长驻 `m_subThread` 并在 `disconnect` 中阻塞 `join` 后才调 `SetSpi(nullptr)`，使 SDK 自动重连回调在 worker 尚未退出时把停止标志清回 `false`（F3 放大为 100% 停机卡死路径）。若随后 `m_bReady=true` 且 `m_pendingSubs` 为空，`cv.wait_for` 谓词恒 false，worker 每 60s 空转一次永不退出，`disconnect` 永久卡在 `join`，后续销毁 API 与卸载 SDK 库永远执行不到。
- **修复方案**：
  1. `OnApiReady` **绝不写 `m_bStopped`**：锁 `mtx` 后先查 `if (m_bStopped.load()) return;`，否则仅 `m_bReady.store(true)` + `cv.notify_all()`；`m_bStopped=false` 只允许在 `init` 中设置。
  2. `disconnect` 严格按：① `mtx` 内置 `m_bStopped=true`、`m_bReady=false` 并 `cv.notify_all()`（释放锁）→ ② `m_apiMtx` 内先 `m_pUserAPI->SetSpi(nullptr)` **切断 SDK 新回调来源但保留 API 对象本体**（释放锁）→ ③ 在 `mtx` 内把 `m_subThread` move 到局部 `std::thread` 出锁后 `join`（无并发双 join UB）→ ④ worker 已退出后再在 `m_apiMtx` 下 `m_funcDestroyer` 销毁 API 置空 → ⑤ 清 volume 基线、清 `m_filterSubs`/`m_pendingSubs` → ⑥ 释放 SDK `m_hInstYS` 库句柄并置空全部函数指针。
  3. 极端 self 线程防御：若真在订阅 worker 自身栈上调用 `disconnect`，只置停止标志并直接返回（不 detach、不 reset 成员线程、不销毁 API/库），由外部线程后续调用收尾，杜绝 self-join 异常或 detach 后 UAF。
- **回归测试**：`test_review_late_on_api_ready_during_disconnect_no_hang` 让 worker 处于 15ms/笔慢订阅批次中，同时另一线程每 2ms 持续调 `OnApiReady()` 注入迟到 ready 事件直到 `disconnect` 返回——实测 `disconnect` 在毫秒级完成（远小于 5000ms 断言上限）、`m_subThread` 已 join 非 joinable、`g_destroyedFlag` 已置位。

#### R-03【历史缺陷被本次放大/触发】`TraderCTPOpt`/`TraderCTP` `disconnect()` 依赖限流查询队列 lambda 置停止标志 → 停机死锁/长卡与队列无锁 UB（被 F2 `release()` 新增 `disconnect` 触发到每次停机必经路径）

- **位置与根因**：
  - `TraderCTPOpt` 的 `m_bStopped` 全文件从不置 `true`（仅初始化为 `NULL` 即 0）；其 `disconnect()` 把 `release()` lambda push 进 `m_queQuery` 后立即 `m_thrdWorker->join()`，而 worker 循环条件 `while (!m_bStopped)` 永远为真，且 `m_bInQuery==true` 时 worker 直接 sleep 跳过连 lambda 都不执行 → **只要起过 worker，`disconnect()` 100% 永久 `join` 挂死**。
  - `TraderCTP` 的 `disconnect()` 同样把 `release()` push 进 `m_queQuery`（唯一未加 `m_mtxQuery` 锁的 push！），靠 lambda 执行时才置 `m_bStopped=true`；worker 只有在 `!m_bInQuery` 且距上次查询 ≥1s 时才弹任务，若断网/前置异常导致在途查询无回包，`m_bInQuery`（只在 `OnRspQry...` 清 false）永远为真 → `m_bStopped` 永不置位 → `join` 永久挂起；且 worker `empty/front` 无锁与外部持锁 push 并发构成堆结构竞争 UB。
  - `TraderCTP::m_thrdPosQry`（30s 周期持仓查询线程）从不 join、每次 `sleep_for(30s)` 死睡，`~TraderCTP` 也不 join → 若 `delete TraderCTP` 且该 `std::thread` 仍 joinable 会触发 `std::terminate`；`m_bStopped` 普通 bool 跨线程读写构成 data race；`connect()` 从不把 `m_bStopped` 重置回 false 导致断开后重连 worker 立即退出。
  - F2 在 `TraderAdapter::release()` 新增了 `_trader_api->disconnect()`，而 Runner 停机第 3 步对全部 adapter 调 `release()`，把上述网关死锁变成每次停机的必经路径（且属于 `TraderAdapter` 停机契约的一部分，故必须在网关侧根治而非回避）。
- **修复方案**（`TraderCTP` 与 `TraderCTPOpt` 同步治理）：
  - `m_bStopped` 与 `m_bInQuery` 改 `std::atomic<bool>`；新增 `StdUniqueMutex m_lifecycleMtx` 串行化 `connect`/`disconnect`。
  - worker 循环统一为：`m_mtxQuery` 锁内检查 `!m_queQuery.empty() && !m_bInQuery` 与 `curTime - m_lastQryTime >= 1000`（保留 1s CTP 流控间隔），按值 move 出 `CommonExecuter` 并 `pop()`、置 `m_bInQuery=true` 后**释放锁在锁外执行 `task()`**；执行完立即复位 `m_bInQuery=false`（由 `m_lastQryTime` 1s 间隔继续保证不超过 CTP 每秒 1 次查询流控，同时不再因某次查询未回包把队列与停机永久锁死），无任务时 sleep 10ms。
  - `disconnect()`（在 `m_lifecycleMtx` 保护下）第一时间 `m_bStopped.store(true)`、`m_bInQuery.store(false)`，`m_mtxQuery` 锁内清空 `m_queQuery`（不再 push lambda）→ 停并 reset `m_mdRfqSession`（CTPOpt 无此项）→ 分别对 `m_thrdWorker` 与 `m_thrdPosQry` 非 self 正常 `join()` + `reset()`（若极端在内部 worker 自身线程调用则不销毁 API 本体直接返回，留外部线程收尾）→ 全部线程退出后才 `m_pUserAPI->RegisterSpi(NULL)` + `m_pUserAPI->Release()` 并置 `m_pUserAPI = NULL`、`m_wrapperState = WS_NOTLOGIN`，清理 `_ayOrders` 等容器。
  - `release()` 统一委托 `disconnect()` 实现幂等清理（重复 `disconnect`/`release` 安全无二次 `Release` 双释放）；`~TraderCTP`/`~TraderCTPOpt` 先调 `disconnect()` 确保无任何 joinable `std::thread` 残留再析构成员（消除 `std::terminate`）。
  - `connect()` 开头重置 `m_bStopped=false`、`m_bInQuery=false` 并在锁内清空旧查询队列（杜绝旧 session 残留 lambda 重连后误执行），线程判 `joinable` 重建；`m_thrdPosQry` 的 30s 死睡拆为 30 次 1s 循环检查 `m_bStopped`（停机 join 延迟 <1s）；`TraderCTP` `registerFront` 处 `m_sink` 调用补判空。
- **验证边界诚实说明**：当前测试环境没有可连接的 CTP/CTPOpt 仿真交易前置，故这两个网关的修复通过代码级锁顺序与状态机审查、`-fsyntax-only` 编译检查、以及 `TestUnits` 编译链接通过验证；**未声称做过真实 CTP 柜台联网断线压测**。上线前建议在仿真柜台做一次「在途查询未回包时 `SIGTERM`/`release` 停机耗时 <3s」专项演练（同型外部停机 join 语义已由 `TraderMocker` 与 `ParserEsunny` 自动化测试覆盖）。

#### R-04【本次新引入】`WTSSessionInfo` 午夜 `0` 归一在含 `0` 起点段的会话上引发下游 `uMinute--` 下溢、`secMins[secIdx]` 越界读与午夜 bar 时间错序污染

- **位置与根因**：F1 在 `isLastOfSection` 加入 `(section.second_raw == 2400 && uTime == 0)` 全局扫描匹配后，对于全天段 `(0,2400)` 或含 `(0,230)` 段的会话，`uTime=0` 本属于段首开盘（`timeToMinutes(0)=0`），但 `isLastOfSection(0)` 返回 `true`（`test_allday` 原断言要求 true），且 `isInTradingTime(0, true)` 在 `bStrict` 下误返回 `false` 拒绝下单。下游 `WTSDataFactory::updateMin1Data`/`updateMin5Data` 与 `WtDataWriter`/`WtDataWriterAD` 在 `if (isLastOfSection(...)) uMinute--;` 处对 `uMinute==0` 执行 `uint32_t` 减 1 下溢为 `0xffffffff`，`bAlignSec` 下 `lower_bound` 返回 `secMins.end()` 导致 `secMins[secIdx]` 越界读；非对齐分支 `uBarMin` 回绕出错误分钟，落盘 bar 时间错序污染后续数据。此外 `updateMin5Data` 的 `secIdx==0` 分支还有 `uMinute -= 5` 对 `uMinute<5` 的无符号下溢。
- **修复方案**（保留 `test_allday` 全部原断言不变并通过）：
  - `isInTradingTime(uTime, bStrict)`：`bStrict && isLastOfSection(uTime)` 时若 `uTime==0 && isFirstOfSection(0)`（`0` 同时是某段真实开盘起点）则不拒绝；纯收盘边界 `(2100,2400)` 的 `0` 仍保持严格排除（与 `15:00` 非严格在交易时段、严格不在交易时段的语义对称）。
  - `WTSDataFactory.cpp` 两处 `if (sInfo->isLastOfSection(uTime)) uMinute--;` 加 `&& uMinute > 0`；全部 **6 个 `bAlignSec` 块**统一增加 `if (secMins.empty() || secIdx >= secMins.size()) uBarMin = (uMinute/steplen)*steplen + steplen;` 越界回退分支，并将块内 `uMinute -= 1`/`uMinute -= 5` 改为 `(uMinute >= k) ? (uMinute - k) : 0`、`uMinute -= secMins[secIdx-1]` 加下界保护（对所有正常值运算结果与基线逐比特一致，只在原会无符号回绕处夹到 0）。
  - `WtDataWriter.cpp` 与 `WtDataStorageAD/WtDataWriterAD.cpp` 的 `if (sInfo->isLastOfSection(curTime)) minutes--;` 改为 `&& minutes > 0`。
- **回归测试**：`ReviewF1Session.MidnightSemanticsConsistentAcrossShapes` 覆盖 5 种 session 形态精确断言；`ReviewF1Session.DataFactoryMidnightAndInvalidSecondSafe` 在 `(0,2400)` 下用 `00:00` tick 分别以 `bAlignSec=true/false` 调 `updateMin1Data`/`updateMin5Data` 全部返回有效 bar（在 ASan 下运行直接验证无 `secMins` 越界读与无回绕乱时间）。

#### R-05【本次新引入】`SignalHook` 致命信号 handler 恢复 `SIG_DFL` 后 `raise(signum)` 因信号被自动屏蔽而仅挂起，紧接 `_exit` 导致 100% 不产 core 且非 `WIFSIGNALED`

- **位置与根因**：`fa.sa_flags = SA_SIGINFO`（无 `SA_NODEFER`/`SA_RESETHAND`），POSIX 规定 handler 执行期间 `signum` 自动加入线程屏蔽字直到 `rt_sigreturn` 才解除。F1 在 handler 内 `signal(signum, SIG_DFL); raise(signum); _exit(128+signum);`：`raise` 投递的 `signum` 因仍处于屏蔽状态只进入 pending 集合，`raise` 立即返回，下一行 `_exit` 直接 `exit_group` 终止进程，永远不执行 `rt_sigreturn` → 进程以 `WIFEXITED` 真、`WEXITSTATUS=139`、**不产 core** 的方式普通退出，shell `$?` 恰为 139 造成「已按信号崩溃」假象（Python `returncode` 为 `+139` 而非 `-11`）。
- **修复方案**：`fa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND`（入口即复位处置为默认且不自动屏蔽 `signum`）；handler 完成栈上 `write`/`backtrace_symbols_fd` 后仍显式 `signal(signum, SIG_DFL)`，再用 async-signal-safe 的 `sigprocmask(SIG_UNBLOCK)` 解除该信号屏蔽，然后 `kill(getpid(), signum)` 立即交付默认 core 动作，末尾 `_exit` 仅作不可达兜底。重入哨兵保留防 handler 内二次 fault 循环。
- **回归测试**：`ReviewF1SignalHook.FatalSignalDiesBySignalAndCanCoreDump` 用 `fork()` 隔离子进程安装 hook 后 `raise(SIGABRT)`，父进程 `waitpid` 断言 **`WIFSIGNALED(st1)` 为真且 `WTERMSIG(st1) == SIGABRT`**（证明真实信号死亡、可按系统 `core_pattern`/`ulimit` 产 core，而非 `_exit(139)`），全程只在子进程安装 hook 不污染 gtest 主进程。

#### R-06【本次新引入】`TraderAdapter` 拒单「去重标记与发送完成窗口」在并发/多 sink/重入下出现 `on_order` 先到、`on_entrust(false)` 后到或跨 sink 交错

- **位置与根因**：初版 `notifyRejectEntrustOnce` 在 `_mtx_reject` 内先把 localid 插入 `_reject_notified_ids` 就释放锁返回，随后才扣台账、还平仓冻结、`requestPosRefresh`（可同步 `queryPositions`）、最后遍历 `snapshotSinks()` 发 `sink->on_entrust(false)`。另一线程 `onPushOrder` 此时查到 `isRejectNotified==true`，其 `notifyRejectEntrustOnce` 内部直接 return 后紧接着发 `on_order(isCanceled=true)` → **策略先收到伴生撤再收到拒单 false**；多 sink 时 S1 收到 E 但 S2 先收 O 后收 E 也会发生。
- **修复方案（单 drainer 双优先级 FIFO 串行发射器，数学上消除所有交错窗口）**：
  - 新增 `_rejectQmtx`（普通 `std::mutex`）保护 `_rejectHighQ`（只放 `on_entrust(false)` 任务）、`_rejectNormalQ`（只放拒单伴生 `on_order` 任务）与 `_rejectDraining` 标志。
  - 统一入口 `emitRejectEvents(...)`：在**同一次 `_rejectQmtx` 锁内**原子完成「`markRejectNotifiedOnce` 去重判断（把 `_reject_notified` 的 FIFO 容量独立提至 65536，不动撤单终态 `TERMINAL_MEMO_CAPACITY=8192`）→ 首次则 `highQ` 入队 E job → 同时把伴生 O job 入队 `normalQ`」，解锁后调 `drainRejectQueue()`。O job 内部在执行时才调 `snapshotSinks()`，使期间 `removeSink` 立即对后续 O 生效。
  - `drainRejectQueue()`：锁内若 `_rejectDraining==true` **立即返回**（说明已有 drainer 在跑，或当前线程正处于 sink 回调栈内发生同线程重入！绝不自旋等待、绝不 condvar 等待，因此绝不会有同线程自死锁）；否则置 true 成为唯一 drainer，循环在锁内**优先从 `highQ` 取任务**、`highQ` 空才从 `normalQ` 取、两空则置 false 退出，**全程不持有任何锁执行 `job()`** 并对单 job 包 `try/catch(...)` 隔离异常。
- **正确性论证**：
  - 任意线程交错下，只要某个 O job 进入 `normalQ`，对应的 E job（若此前未发过）已在**同一个 `_rejectQmtx` 临界区**内先于它进入 `highQ`（或已在更早由别的线程入队），而唯一 drainer 每次选任务恒先查 `highQ` → 该 E job 的所有 sink 回调完整执行完毕后，drainer 才会取到该 O job。因此**每个 sink 收到的顺序都严格是 E 在前、O 在后，E 恰好 1 次**。
  - 单线程顺序调用时当前线程就是 drainer，在函数返回前同步排空所有已入队任务 → 既有 25 个契约测试的同步断言（如 `onRspEntrust` 返回后 `evs[0]=="E:0"`、乱序用例 `ASSERT_EQ(2u, evs.size())` 且 `[E, O]`）原样通过。
  - 在 `sink->on_entrust` 回调内同线程重入 `onPushOrder` 时，重入只把 O 追加到 `normalQ` 尾部后立刻返回，等外层 E job 对所有 sink 发完后才由外层 drainer 发出 O —— 不递归调 sink、不死锁、顺序仍严格 E→O。
  - 普通非拒单 `onPushOrder` 不进队列，保持基线原语义与性能。
- **回归测试**：200 轮 4 线程并发交错 `onRspEntrust`/`onPushOrder` 压测（2 个 sink 各自验证 `E` 恰好 1 次且严格先于所有 `O`）、同线程 `on_entrust` 内重入 `onPushOrder` 测试（断言不死锁、`E` 恰好 1 次在最前，外层+重入 2 次 `onPushOrder` 对应转发的伴生 `O` 均排在 `E` 之后），均通过。

#### R-07【历史遗留顺手修（ABI 严重错位）】`EventNotifier` `create_server` 函数指针 typedef 少传一个 `bool confirm` 参数 → 真实 `WtMsgQue.so` 下从随机寄存器读 `confirm`，`true` 时无订阅者推送线程抱消息睡 60s

- **位置与根因**：两份 `EventNotifier.h` 的 `typedef unsigned long(*FuncCreateMQServer)(const char*);` 只有 1 参，而真实导出（`src/WtMsgQue/WtMsgQue.h`）是 `WtUInt32 create_server(const char* url, bool confirm)` 2 参。x86-64 SysV ABI 下调用方不给第 2 参设置寄存器，被调函数从不确定的 RSI/RDX 低位读到随机 `bool`；而 `MQServer` 投递线程在 `cnt==0`（无订阅者连接）且 `_confirm` 为真时进入 `m_condCast.wait_for(60s)` 分支睡 60 秒。F2 测试用的 `fake_wt_msgque.cpp` 特意写成单参匹配了错误 typedef，恰好掩盖了真实库 ABI 错位。同文件 `_remover`/`_publisher`/`FuncLogCallback` 用 `unsigned long`（LP64 下 64 位）而真实为 `WtUInt32`（`uint32_t`）；`_mq_sid == 0` 失败分支永不触发是因 `MQManager::create_server` 忽略 `server->init` 返回值永远返回自增 id，且该失败分支漏 `free_library`。
- **修复方案**：
  - 两份 `EventNotifier.h` typedef 精确对齐真实签名：`FuncCreateMQServer = uint32_t(*)(const char*, bool)`、`FuncDestroyMQServer = void(*)(uint32_t)`、`FundPublishMessage = void(*)(uint32_t, const char*, const char*, uint32_t)`、`FuncLogCallback = void(*)(uint32_t, const char*, bool)`；`.cpp` `on_mq_log` 签名同步改 `uint32_t`，`_creator(_url.c_str(), false)` 显式传 **`confirm=false`**（监控推送无需 confirm 心跳等待，断订阅者时不睡 60s），`_publisher` 长度强转 `(uint32_t)data.size()`。
  - `EventNotifier::init` 支持重复调用前清理旧 `_mq_sid`、`url` 空判、`_mq_sid==0` 失败分支补 `free_library` 并清函数指针。
  - 顺手修 `WtMsgQue` 侧三处真实缺陷：`MQManager::create_server` 检查 `server->init(url, confirm)` 返回值（失败不插入 `_servers`、返回 `0` 让上层真实感知创建失败）与 `url` 空判；`MQServer::init` `nn_bind` 失败时 `nn_close(_sock)` 置 `-1` 防 socket 泄漏；`MQServer::~MQServer` 在 join 完投递线程后调用 `nn_close` 关闭 socket（原 `nn_close` 被注释导致每次 `destroy_server` 泄漏一个 nanomsg socket），对未 ready 对象析构同样安全关闭。
- **回归测试**：`fake_wt_msgque.cpp` 改为与真实头文件完全一致的两参/32 位签名并记录 `g_last_confirm`；`test_event_notifier` 断言 `ev.init` 后 `fake_mq_last_confirm() == 0`（`confirm=false` 真实送达）且析构后 `destroy_server` 调用次数恰好 `+1`。

---

### 9.4 高优先级（P1）与中优先级（P2）复核问题修复明细

#### 9.4.1 F1 公共基础层

1. **【本次新引入】`timeToMinutes` `offTime==0` 归一未限定 `m_uOffsetMins==0`，偏移 session 把偏移轴回绕的 `0` 错映射到 `2400`；`timeToSeconds(0)` 与 `timeToMinutes(0)` 午夜口径冲突；`updateSecData` 未判 `INVALID_UINT32`**
   - 修复：`timeToMinutes` 条件改为 `if (m_uOffsetMins == 0 && offTime == 0)` 并清理无符号恒真表达式（`sec.first == 0`）；`timeToSeconds` 对 `m_uOffsetMins==0 && sec==0 && offMin==0` 且无任何 `first==0` 段但有 `second==2400` 段时把 `seconds` 归一到 `24*3600` 收盘边界，与 `timeToMinutes(0)` 对称；`WTSDataFactory::updateSecData` 两个重载补 `if (seconds == 0 || curSeconds == INVALID_UINT32)` 保护（单 tick 返回 `NULL`、批量 tick `continue`）。
   - 测试：偏移 `60` 分钟段 `(900,2300)` 的 `timeToMinutes(2300,false)` 断言为 `INVALID_UINT32` 而非错误的 `840`；`(900,0)`/`(2100,2400)` 的 `timeToSeconds(0)` 非 INVALID 且与收盘秒口径一致；`(2100,2300)` 在 `09:00` tick 上 `updateSecData` 断言返回 `nullptr`（原返回回绕生成的开盘错时 bar）。

2. **【本次新引入】`graceful_signal_handler` 未设 `g_exitHandler` 时 `_exit(0)` 丢退出码伪装成功、SIGHUP 语义由忽略变杀进程、非 Linux Unix 宏不一致**
   - 修复：有 `g_exitHandler` 时仅调用回调并 `return`（`WtUftRunner` 的 lambda 只做 `_to_exit.store` 原子写，已核实不含日志/锁）；未设回调时恢复 `SIG_DFL` + `sigprocmask` 解阻塞 + `kill` 重投，让进程以**原信号死亡**（`WIFSIGNALED` 为真），既不在信号上下文调非 async-signal-safe 的 `exit()` 也不 `_exit(0)` 伪装成功；显式 `signal(SIGHUP, SIG_IGN)` 保持基线「忽略 SIGHUP 不被运维 `kill -HUP` 误杀」契约；删除冗余 `signal(SIGINT, SIG_DFL)`；`wt_signal_detail` 内宏从 `#ifdef __linux__` 改为 `#ifndef _WIN32` 使 macOS/BSD 也可编译。
   - 测试：子进程 2 无 `g_exitHandler` `raise(SIGTERM)` 断言 `WIFSIGNALED && WTERMSIG==SIGTERM`；子进程 3 有 `g_exitHandler` `raise(SIGINT)` 断言回调收到信号并正常退出 `0`；子进程 4 `raise(SIGHUP)` 断言进程存活继续执行退出 `0`。

3. **【本次新引入】`WTSLogger::getLogger` catch 在持非递归 `dynLoggerMtx` 时调 `WTSLogger::error` → 覆盖同线程 TLS `m_buffer` 致 `log_dyn_raw` 原始日志正文丢失，且存在外部 handler 重入自死锁隐患**
   - 修复：catch 内不再调用 `WTSLogger::error`，改为直接 `fmt::print(stderr, ...)` 输出错误（不触碰 `m_buffer`、不回调外部 `ILogHandler`、不取其他业务锁），随后返回 `spdlog::get(logger)`（失败通常为 nullptr，上层 `log_dyn_raw` 自然回落 `m_rootLogger` 输出**未被覆盖的原始 `message`**）。同时补齐 `log_by_cat_prefix`/`log_dyn_prefix` 的 `"[cat] "` 空格（`cat_len` 上限相应调为 `sizeof(m_buffer)-5`，剩余容量重算保证末字节 NUL 不越界）；`m_bStopped` 改 `std::atomic<bool>` 消除跨线程读写 data race；`freeAllDynLoggers` 循环后 `m_setDynLoggers.clear()`。
   - 说明：`initLogger` 全文核查确认内部不回调 `WTSLogger` 静态日志接口，正常路径不会写 `m_buffer`。

4. **【本次新引入/位置缺陷】`WTSVariant::asBoolean` 对 `"nan"`/`"inf"` 返回 true；`CodeHelper::extractStdCode` 空指针保护放在 `isStdChnFutOptCode` 解引用之后**
   - 修复：`asBoolean` 的 `strtod` 结果判断统一为 `val != 0.0 && (val - val) == 0.0`（数学上仅有限非零实数满足：`NaN` 和 `±Inf` 的 `val-val` 均为 `NaN`，比较为 false，无需额外头文件），数值分支补 `*endp == '\0'`。`extractStdCode` 把 `if (!stdCode || !*stdCode) { CodeInfo empty = {}; return empty; }` 移到函数体**第一行**（在任何 `isStdChnFutOptCode(stdCode)` 调用之前），删除后面的死条件重复判断；`CodeInfo::stdCommID()` 改用 `format_to_n(_fullpid, sizeof(_fullpid), ...)`。
   - 测试：`"nan"/"inf"/"-inf"` 及 `quiet_NaN()` 均 `asBoolean()==false`；`extractStdCode(nullptr)`/`extractStdCode("")` 不崩返回空字段；`stdCommID` 超长拼接后 `strlen` 不越界且相邻成员 `_exright` 哨兵值未被改写。

5. **【历史遗留顺手修】`WTSVariant::create(double)` 的 `sprintf("%.10f")` 写 32B 栈数组在 `|_real| >= 1e20`（尤其 `DBL_MAX` 约 321 字节）时确定性严重栈溢出**
   - 修复：先 `snprintf` 到 `char s[64]` 测得所需长度 `need`，`< sizeof(s)` 直接构造，否则用 `std::vector<char>(need+1)` 按精确长度格式化再构造 `std::string`。测试：`append("d", DBL_MAX)` 走私有 `create(double)` 真实路径，`asCString` 长度 >250（ASan 下证明无栈破坏）。

6. **【历史遗留顺手修】`WTSTradeDef.hpp` 其余 setter/`create` 未限长/缺 NUL，多个默认 ctor 未初始化枚举/字段导致 UBSan 枚举 UB 与池复用脏值**
   - 修复：
     - `WTSEntrustAction`、`WTSOrderInfo`、`WTSTradeInfo`、`WTSPositionItem` 剩余的 `wt_strcpy` 与 `strncpy` 全部改为 `wt_strncpy_s`/`wt_strncpy_len_s`（`setExchange`/`setCode` 采用与 `WTSEntrust` 完全一致的 `len==0||npos` 用 `strnlen` 限读 + `wt_strncpy_len_s` 夹紧到 `容量-1` 模式，杜绝 `len==sizeof` 无 NUL 与 `len>sizeof` 越界写），各 `create` 补 `pRet==NULL` 判空；改后全文件 grep 断言活跃代码中不再有任何无界 `wt_strcpy(`/`strncpy(`。
     - `WTSEntrust`、`WTSEntrustAction`、`WTSOrderInfo`、`WTSTradeInfo`、`WTSPositionItem` 默认构造函数的初始化列表按成员声明顺序**补齐全部字段**（`m_strExchg()`/`m_strCode()` 零初始化数组、`m_direction(WDT_LONG)`、`m_priceType(WPT_ANYPRICE)`、`m_orderFlag(WOF_NOR)`、`m_offsetType(WOT_OPEN)`、`m_businessType(BT_CASH)`、`m_pContract(NULL)`、`m_bIsNet/m_bIsBuy` 与浮点/时间字段清零）——消除 UBSan 读取未初始化枚举（此前 `test_event_notifier` 曾靠手动 set 规避）以及池复用对象 `m_strCode` 残留上一对象脏字符串的问题；`WTSPositionItem` 的 `m_strCurrency[8]` 限长为 7 字符。
     - `WTSDataDef.hpp` `WTSTickData::setCode` 补 null 判、`len==0||npos` 用 `strnlen(code, sizeof(code))` 与 `wt_strncpy_len_s` 限长（原 `memcpy(m_tickStruct.code, code, len)` 无界且外部传 `npos` 即灾难）。
   - 测试：200 字符长串与各显式超大 `len` 写入 `setCode`/`setExchange`/`setEntrustID`/`setOrderID`/`setTradeID`/`setCurrency`/`WTSTickData::setCode` 后 `strlen` 全部在容量内且 NUL 终止（ASan 验证无越界写）；`WTSOrderInfo::create()` 默认字段断言合法且 `code` 为空串。同步修正 `WTSTradeDef` 相关默认枚举注释描述（`test_event_notifier` 中手动 set 保留无害）。

7. **【历史遗留顺手修】残余固定数组 `fmtutil::format_to` 与 9 处 `write_log` 512B 缓冲溢出、懒初始化竞争、裸 `key[20]` 截断**
   - 修复：
     - `WtLocalExecuter`/`WtArbiExecuter` 的 `szBuf` `format_to` + `strcat` 改为单次 `format_to_n(szBuf, sizeof(szBuf), "[{}]{}", _name, message)`；`WTSHotMgr` 8 处 `fullPid`/`fullCode`、`ExpHftContext` `realPeriod` 以及全仓剩余所有已声明为 `char key[N]`/`fullPid[N]` 数组的 `fmtutil::format_to` 全部改 `format_to_n(..., sizeof(...), ...)`。
     - `WtDataReader.cpp` `getAdjFactors`、对称实现 `HisDataReplayer.cpp` `getAdjFactors` 以及 `WtRdmDtReader.h` 的 `key[20]`（后者仍在用无界 `format_to`）统一扩为 `key[64]` + `format_to_n(key, sizeof(key), "{}.{}.{}", ...)`，消除超 19 字符 key 越界写/截断后 `_adj_factors` 缓存 miss；`HisDataReplayer` 该处原 `static char key[20]` 非线程局部还顺带改为 `thread_local`。
     - 7 个网关 `.cpp`（`ParserCTP`/`ParserCTPMini`/`ParserCTPOpt`/`ParserFemas`/`ParserOES`/`ParserShm`/`ParserUDP`）模板 `write_log` 中 `static thread_local char buffer[512]` + `fmtutil::format_to(buffer, format, args...)` 改为 `std::string buffer = fmtutil::format(format, args...); sink->handleParserLog(ll, buffer.c_str());`（`ParserOES` 不在 Linux 默认 `all` 目标内，但与其余 6 个同构模板一致）。
     - `WTSBaseDataMgr::loadSessions` 在 `m_mapSessions->add` 发布会话前调用 `(void)sInfo->getSecMinList();` 单线程预热实例分钟缓存，消除多交易线程对同一新会话首次懒填充 `m_sec_min_cache` 的无锁 vector 写入竞争。

---

#### 9.4.2 F2 UFT 交易适配器、合约解析、生命周期与通知器

8. **【本次新引入】usertag 生成用 `{:.50}` 截断前缀：通道 `id >= 47` 字符时 `'.'` 落在索引 50 而解析端按 `plen >= 51` 校验永远失配，引发漏 `on_order`、漏台账扣减、成交误判 ORPHAN 丢弃等敞口黑洞；`parseLocalIdFromTag` 接受尾随垃圾与负号回绕、忽略大小写互抢**
   - 修复：
     - 在 `init`/`initExt` 中计算 `_order_pattern = "wtp." + id` 后若长度超 **52** 字节则直接对**成员 `_order_pattern` 本身**截断到 52 字节并打 WARN（`52 + 1('.') + 10(max uint32) + 1(NUL) = 64` 精确容纳）；生成处改为 `fmtutil::format_to_n(usertag, 64, "{}.{}", _order_pattern, localid)`。这样写入 usertag 的前缀就是完整成员 `_order_pattern`，解析端按同一成员 `plen` 校验 `usertag[plen]=='.'` 永远闭环一致。
     - `parseLocalIdFromTag` 改用 `std::from_chars`（`<charconv>`）解析 `uint32_t`：`strncmp` **大小写敏感**精确匹配 `_order_pattern`，要求 `usertag[plen]=='.'` 且至少 1 位字符，强制 `res.ec == std::errc() && res.ptr == end`（串尾），`v` 非 0 非 `UINT32_MAX`。`from_chars` 原生拒绝前导空白、`+`、`-`、溢出（`4294967297` 超 `uint32_t` 返回 `result_out_of_range` 而非 `strtoul` 截断成 1）和尾随字母（`123abc`）；`"-18446744073709551615"` 负号也被拒绝不再回绕成 `1`。
     - `handleCancelReject` 中原裸 `strtoul` 改为复用 `parseLocalIdFromTag`（修复 `"4294967297"` 截 `uint32_t` 绕回成 `1` 冒名发 `on_cancel_reject`）；`onTraderError`/`onPushTrade` 重复调用两次 `parseLocalIdFromTag` 合并为一次局部变量；`onPushOrder`/`onRspOrders` 内 `StrUtil::startsWith(..., true)` 同步改为大小写敏感 `false`。
   - 测试：`"123abc"`、尾随/前导空格、`+123`、`-18446744073709551615`、`4294967297`、大小写变体共 7 类畸形 tag 推送后 `sink` 收到 **0** 次回调且原单 `undone` 保持 `5.0` 不变；60 字符通道 `id` 闭环下单后按成员前缀构造 usertag 推送正常认领扣减 `undone` 并回调 1 次。

9. **【本次新引入/未闭环】`splitStdCodeSafe` 手拆末段对三段纯月份码拆错 native code、裸码 `ExchangeID=""` 发柜台、`_undone` 与预冻结键同 `cInfo->getFullCode()` 分裂、畸形串未拦截**
   - 修复：废弃 `splitStdCodeSafe`，新增匿名命名空间辅助 `resolveInstrumentInfo(bdMgr, stdCode, cInfo, exchg, code, normKey)`：
     - 拒绝首/尾为 `.` 或含 `..` 的畸形串；用 `CodeHelper::extractStdCode` 拆出 `exchg`/`code`/`product`。
     - 在 `bdMgr` 非空时按候选 native code 列表（解析 `code`、若 `code` 为纯数字月份则加 `product+code` 与 `product+末3位`、原串末段）依次查 `getContract(cand, exchg)`（空 `exchg` 或非空未命中时兜底 `getContract(cand, "")`）。查到权威 `cInfo` 后 `exchg=cInfo->getExchg()`、`code=cInfo->getCode()`、`normKey=cInfo->getFullCode()`。
     - 查不到 `cInfo`（如部分测试 mock 无该合约）时用 `exchg.code` 作 `normKey`（若 `exchg` 非空），无 `exchg` 时 `normKey=code`。
     - `doEntrust` 中要求 `exchgPart` 与 `codePart` 均非空（畸形串或基础数据无法确定交易所的裸码直接拒绝返回 `UINT_MAX` 并发 WARN，杜绝 `req.ExchangeID=""` 和 `".rb2505"`/`"SHFE."` 发柜台）；随后统一 `entrust->setExchange(exchg)`、`setCode(nativeCode)`、`setContractInfo(cInfo)`（解决 `TraderCTPOpt::orderInsert` 因 `ContractInfo==NULL` 恒返回 -1 的问题），`makeEntrustID`、`markKnownLocalId`、`reserveUndoneForOrder` 与 `freezeCloseAvail` 全部使用 `normKey`。
     - `getUndoneQty`（头文件内联实现）改为锁外先调非虚私有 `normalizeOrderKey`（复用同一 `resolveInstrumentInfo`）再持 `_mtx_pos` 查 `_undone_qty`（不在锁内调外部 `bd_mgr`）；`doQuoteEntrust` 两腿同样走 `resolveInstrumentInfo` 设置 exchange/code/contractInfo 与规范预留键（成员前缀 `usertag` 同样改 `{}` 全前缀）；`getContract` 也复用该解析。`getUndoneQty` 键与 `onRspOrders`/`onRspPosition`/`onPushTrade` 的 `cInfo->getFullCode()` 不再分裂。

10. **【本次新引入】`orderInsert`/`quoteInsert` 内同步回调与 `ret<0` 组合的返回值/归因矛盾；纯 `ret<0` 不发 `on_entrust(false)` 的双轨契约未写明**
    - 修复（精确区分两个交叉象限，保持纯本地拒发同步返回码契约）：
      - 新增文件内 `thread_local uint32_t tl_inserting_lid` 与 `thread_local bool tl_insert_saw_event`，在 `doEntrust`/`doQuoteEntrust` 调 `api->orderInsert`/`api->quoteInsert` 前设置（try/catch 保证异常也恢复旧值，支持嵌套）；在 `onRspEntrust`/`onPushOrder`/`onPushTrade` 识别到本通道有效 `localid` 后若等于 `tl_inserting_lid` 则置 `tl_insert_saw_event = true`。
      - `ret < 0` 且 `!sawEvent`（确认无任何同步回报）：保持原有台账 `deductUndoneForOrderLocked` 封顶回滚与 `releaseCloseAvail` 归还冻结并返回 `UINT_MAX`（**同步返回码契约**：纯本地拒发不同步/异步回调，由 `doEntrust` 返回 `UINT_MAX`、`buy/sell` 过滤空列表、`stra_enter_*` 返回 `UINT_MAX` 告知调用方失败；与既有测试 `SyncInsertFailureRollsBackAndNoGhostUintMax` 完全吻合）。
      - `ret < 0` 但 `sawEvent == true`（非标准网关已同步发了成交/拒单/订单回调却又返回负数，说明柜台已受理过该单）：**绝不执行全量回滚释放剩余在场订单的冻结**，台账已由真实回调按 lid 精确扣减；打 WARN 并触发一次节流 `requestPosRefresh` 对账，**返回真实 `localid`** 而非 `UINT_MAX` —— 上层 `registerOrder(localid)` 得以正常执行并把孤儿门 `_pending_orphans` 里暂存的 `on_entrust(false)`/成交/订单事件立即回放给策略，事件零丢失、归因一致。
    - 测试：`F2CtxRig` 真实 `UftStraContext` + 双策略隔离环境下 mock 在 `orderInsert` 内同步发拒单再 `return -2` → `ctxA->stra_enter_long`（直发通道并内部 `registerOrder`，区别于走空 ActionPolicy 不发单的 `stra_buy`）返回真实 `localid`（非 `UINT_MAX`/`0`）、策略 A 收到恰好 1 次 `on_entrust(false)`、策略 B 收到 0 次（隔离保持）、台账 `undone==0`；mock 在 `orderInsert` 内同步成交 3 手再 `return -2` → 返回真实 `localid`、`getUndoneQty` 保留剩余 **5.0**（不被误回滚为 0）并在随后 5 手撤单回报后精确归零。

11. **【本次新引入】`release()` 普通 bool `_released` 并发双释放/提前返回击穿 Runner 回调静默屏障；借用实例所有权、`disconnect`/`registerSpi(NULL)` 顺序窗口与 `_state`/`_trader_api` 数据竞争**
    - 修复：
      - `_released` 替换为 `std::atomic<int> _relState{0}`（0 存活 / 1 释放中 / 2 释放完成）：`release()` 以 CAS `0->1` 争夺唯一 teardown 执行权；CAS 失败的线程**不持任何锁** `yield` 等待直到 `_relState==2` 才返回（若已是 2 立即通过）。保证**任何线程的 `release()` 返回都意味着 teardown 已真正完成**，彻底消除并发双释放 `_cfg` UAF 与 Runner 停机屏障被并发调用者提前返回击穿。
      - 新增私有成员 `bool _owns_api`（`init` 自加载成功创建为 true、`initExt` 外部注入为 false，`init`/`initExt`/`run` 复位 `_relState`；`init` 的 `_trader_api->init` 失败现在立即调 `release()` 回收已创建实例与 `_cfg` retain，修复基线失败路径资源泄漏）。
      - teardown 顺序（不持任何 adapter 锁）：先 `api->disconnect()`（内部已修好为 join 完网关全部回调线程才返回）→ 再 `api->registerSpi(NULL)`（此时回调线程已全停，不存在先置 `m_sink=NULL` 后网关 `OnRspError` 到达的空指针 TOCTOU 窗口）→ 仅 `_owns_api==true` 时 `api->release()`。对借用实例 `_owns_api=false` 不替外部所有者调用 `api->release()` 资源释放（但 `disconnect` 保证回调静默屏障）；`_trader_api` 置空、`_cfg` release 配对置空后 `_relState.store(2)`。
      - `_state` 改 `std::atomic<AdapterState>`；`handleEvent`/`onLoginResult`/`onRspPosition`/`onRspOrders`/`onPushTrade`/`requestPosRefresh`/`cancel`/`quoteCancel` 等所有 `_trader_api` 裸解引用补非空判断或局部 `api` 快照（release 后迟到调用不再空指针崩）。
      - **明确契约与驻留策略（如实披露）**：`initExt` 借用 `api` 的外部调用方须保证 `api` 存活至 `adapter.release()` 或 `~TraderAdapter()` 完成之后（或先显式 `adapter.release()` 再销毁 `api`——仓库内全部测试与 `F2CtxRig` 均满足此顺序），析构统一走 RAII `release()`。`init()` 自加载实例在 `release()` 时**有意不调用 `_remover` `delete` 实例、也不 `free_library` 卸载交易模块 `.so`**：避免第三方网关析构函数中若仍有未 join 的 `std::thread` 成员导致 `std::terminate`，同时避免卸载库后仍有外部回调栈未完全退出的风险；实例与模块句柄每通道有界驻留一份至进程退出（非随时间无限增长的泄漏）。`TraderCTP`/`TraderCTPOpt`/`TraderMocker` 内部的线程 join 问题我们已在各自 `disconnect`/`dtor` 根治。
      - `initExt` 增加 `api==NULL || id==NULL` 参数检查返回 `false`。`initExt` 下 `api->init(NULL)` 与 `_cfg==NULL` 跳过 `login` 的 mock 兼容语义保留（`initExt` 定位为测试/外部注入接缝，真实生产通道走 `init`+`run` 完整 `login` 流程），已在注释与报告写明。

12. **【本次新引入】`onRspOrders` 先清 `_undone`/`_close_freeze` 再跨几十次独立加锁逐笔 `seed/reserve` → 「已清未播」窗口内实时成交/撤单扣 0、后续按陈旧快照重加**
    - 修复：循环外先准备本地临时容器 `tmpUndoneByLid`、`tmpUndoneQty`、`tmpFreezeEntries`（循环内所有统计与原 `_orders->add` 逻辑保留不变，仅把 `_close_freeze.seed` 与 `reserveUndoneForOrder` 改为写本地临时结构，`_bd_mgr` 判空与大小写敏感前缀匹配同步补齐）；循环结束后在**一个 `_mtx_pos` 短临界区**内一次性 `_undone_by_lid.swap`、`_undone_qty.swap` 并调用新增的 `CloseFreezeLedger::replaceAll`（内部持 `_close_freeze._mtx` 构建新 map 后 `_entries.swap`）原子替换三张表。
    - 锁序核查：`_mtx_pos -> _close_freeze._mtx` 与既有 `freezeCloseAvailLocked`/`restoreCloseAvail` 内 `noteClamp`/`pendingQty` 的锁序完全一致；`_close_freeze` 内部从不反向获取 `_mtx_pos`（`release` 先释放自身锁返回后外层才拿 `_mtx_pos`），无 AB-BA 死锁。同时移除了原先散在循环中逐笔重复取 `_mtx_pos` 的 50+ 次锁开销。
    - 残余窗口披露见 9.5（快照生成时刻与适配器接收替换时刻之间外部新发生的成交若不在快照内属于查询快照固有语义，需结合重连期停发与持仓重查兜底）。

13. **【本次新引入/历史回显缺陷】`TraderCTP`/`TraderCTPOpt` 拒单回显细节：`fallback` 默认开多导致平仓冻结不归还、`usertag` 缺失丢基线 `onTraderError` 保底、`CTPOpt quoteInsert` 非 0 仍返回 0 致报价 undone 挂账、`CTPOpt` 拒单回显缺失、漏判 `m_sink` 空指针**
    - 修复：
      - `TraderCTP` `makeEntrust` 开头判 `entrustField`/`m_bdMgr` 非空，`getContract(code, exchg)` 失败时回退 `getContract(code, "")`（命中后用 `ct->getCode()`/`ct->getExchg()` 创建并 `setContractInfo`）——多数 `ExchangeID` 为空的回显直接走正常 `makeEntrust` 路径，方向/开平/价格类型/`OrderFlag`/`usertag` 全部完整正确。
      - `TraderCTP` `OnRspOrderInsert` 与 `OnErrRtnOrderInsert` 的 `fallback` 补 `setDirection(wrapDirectionType(...))`、`setOffsetType(wrapOffsetType(...))`、`setPriceType(wrapPriceType(...))`、`setEntrustID(eid)`（照抄 `makeEntrust` 内签名）；`OnRspOrderInsert` 在 `usertag` 为空（cache miss）时保持 `fallback=NULL` 走 `onTraderError(err)` 保底（不再非空 fallback 吞掉基线 `onTraderError` 后又被 adapter 因 tag 解析 0 静默丢弃）。
      - `TraderCTPOpt::quoteInsert` 补 `bidEntrust`/`askEntrust` 空判与 `req` 字段 `wt_strncpy_s` 限长，`ReqQuoteInsert != 0` 改为 `return (iResult < 0) ? iResult : -1;`（原返回 0 导致上层 `doQuoteEntrust` 不回滚 `totalQty` 预占 undone 永久挂账）；`orderInsert` 补 `entrust` 与 `commInfo` 空判及 `InstrumentID`/`ExchangeID` `wt_strncpy_s` 限长。
      - `TraderCTPOpt::makeEntrust` 同样补交易所空 `getContract(code,"")` 兜底与判空；`OnRspOrderInsert`/`OnErrRtnOrderInsert` 在 `makeEntrust` 失败且 `IsErrorRspInfo` 时构造带正确方向/开平/价格类型/eid/`m_iniHelper` 读取的 `usertag` 的 `fallback` 经 `m_bscSink->onRspEntrust` 下发，`usertag` 缺失时 `m_bscSink->onTraderError(err)` 保底，引用计数 `fallback`/`err` 各 release 恰好一次；`registerSpi(NULL)` 时同步把 `m_optSink` 置 `NULL` 防残留旧指针。
      - `TraderCTP` 所有未直接判空的 `m_sink->` 调用点（`OnRspError`、`onRtnRfq`、结算回报、`reportCancelReject` 等）全部补 `m_sink` 非空保护。

14. **【本次新引入/历史放大】`TraderMocker` 生命周期/线程/引用/指针竞争问题（self-thread `reset` terminate、旧任务重连复活、跨线程 socket UAF、`_listener` TOCTOU 与 `action` 引用泄漏）**
    - 修复：
      - `_terminated` 改 `std::atomic<bool>`、`_listener` 改 `std::atomic<ITraderSpi*>`、新增 `std::atomic<uint64_t> _generation` 与 `_socketMtx`/`_lifeMtx` 两把互斥锁。
      - `disconnect()`（持 `_lifeMtx`）：置 `_terminated=true`、递增 `_generation` 使全部已投递未执行的任务代际失效、`_io_service.stop()`、`_socketMtx` 内 close socket（不立即 delete）；对 `_thrd_match`/`_thrd_worker` 逐个判断：**非 self 正常 `join()` + `reset()`；self 线程绝不 join 也不 reset**（保留 `shared_ptr` 所有权防析构 joinable `std::thread` 触发 `std::terminate`），留待外部控制线程下次调用 `disconnect`/`release` 时 join+reset（此时 worker 早已因 `_terminated=true` 退出循环）；确认无线程处于 self 状态后才在 `_socketMtx` 下 delete `_b_socket` 置 NULL。
      - `~TraderMocker()` 先 `disconnect()` 再在 `_socketMtx` 下兜底释放 `_b_socket`，再释放容器。
      - `connect()`（持 `_lifeMtx`）先按上述安全规则停并 join 旧线程，再递增 `_generation`、复位 `_terminated=false` 与 `_io_service.reset()` 后 `reconn_udp()` 和新建 worker；投递的初始化任务捕获 `gen` 并在开头检查 `gen == _generation && !_terminated`。
      - `login()` 若 `_thrd_match` 已 joinable 且未终止则幂等跳过（防重复 `WTE_Connect` 多次 `login` 覆盖 joinable `std::thread` 触发 `std::terminate`），仅对已终止非 self 旧线程先 join 再重建；login 回调任务同样带 `gen` 校验。
      - `reconn_udp()` 全程持 `_socketMtx` 并开头查 `_terminated`，open/bind/async_receive 包 try/catch 异常清理 socket 并打日志；`handle_read` 错误分支把 2s 死睡拆为 20 次 100ms 且每次检查 `_terminated`，醒来重连前再次检查 `_terminated` 才调 `reconn_udp()`（消除「disconnect 后旧 handler 睡完 2s 醒来 delete 新/已关 socket」的 UAF），重挂 `async_receive_from` 也在 `_socketMtx` 内。
      - `orderInsert`/`orderAction` 改为用 `entrust->retain()` + `std::shared_ptr<T>(p, customReleaseDeleter)` RAII 捕获：lambda 正常结束、内部任意早退 return（如 `orderAction` 中 `ordInfo==NULL` 或 `_awaits==NULL` 分支，修复原每次撤不存在订单漏 `action->release()` 的历史泄漏）、`post` 抛异常栈展开、或停机后 `io_service` 析构未执行 handler 而销毁闭包，**四种路径都恰好 release 一次，不泄漏不双释放**；lambda 内部首行检查 `gen`/`_terminated` 使断线前排队的下单/撤单在重连后绝不「复活补单」。所有回调 `_listener` 统一 `if (ITraderSpi* spi = _listener.load())` 局部快照调用（消除判空后被 `registerSpi(NULL)` 置空的 TOCTOU），`_bd_mgr`/`commInfo` 解引用全部判空；`format_to` 改 `format_to_n`（含 `makeEntrustID` 用传入 `length`），`strcpy(pItem._code/_exchg)` 改 `wt_strncpy_s`。

15. **【本次新引入 + 历史遗留】`EventNotifier` 析构 flush 对 trade/order「白做 JSON 不发」与日志「真发」语义分裂、单任务异常中断后续 flush、NULL 字符串与 `post` 无保护**
    - 修复（两份 `EventNotifier.cpp` 同步）：
      - 去掉 trade/order lambda 内 `!_stopped` 判断（只保留 `if (_publisher && _mq_sid != 0)`），使析构 `poll` 时与 `notify_log`/`notify_event` 行为一致**全部真实发送**（满足注释与测试意图「最后一批告警不丢」）。
      - 析构 `poll()` 改为 `for (;;) { try { if (_asyncio.poll_one() == 0) break; } catch (...) {} }`：worker 已先 `join` 退出，析构单线程用 `poll_one` 逐个取出并执行 handler，**每个已投递任务恰好执行一次、绝不重复、单任务抛异常不中断后续残余任务 flush**，全部排空后再 `_asyncio.stop()` 和 `_remover(_mq_sid)` 销毁 MQ server。
      - `notify_log`/`notify_event`/`notify(trader,message)` 及 `WtCore` 的 `notify_chart_index`/`notify_chart_marker`/`notify_trade` 全部加 `tag/message/userTag ? : ""` NULL 保护，字符串构造与 `_asyncio.post` 包 `try/catch (...)`，各 lambda 体内序列化与 publish 包 `try/catch (...)`（确保任何单个任务都不会把异常抛进 worker 的 `poll()` 或析构的 `poll_one()` 而中断同批其他任务）；trade/order 的 `strTrader`/`strCode` 构造已在 try 内。
      - worker `catch (const std::exception& e)` 内的 `WTSLogger::error` 再包一层 `try/catch (...)` 防极端日志异常逃逸线程入口触发 `std::terminate`。
    - 测试：`test_event_notifier` 升级后实测正常+NULL 入参、尾批 5 笔 trade + 5 笔 order + 2 条 log 不等待立即析构，析构返回后**精确计数断言** `LOG==4, GRP_EVENT==2, TRD_NOTIFY==2, TRD_TRADE==25, TRD_ORDER==25` 且 `destroy_server` 恰好 `+1`（证明一条不丢、一条不重、destroy 恰好一次）。

16. **【历史遗留顺手修/本次修复副作用收敛】`getRiskParams` 键规则不匹配 `EXCH.pid` 配置、缺 default 返回全 0 参数引发 `cache[cnt-1]` 越界隐患；`check*Limits` `boundary==0` 无守卫；`requestPosRefresh` 计数无锁；`_stat_map` 懒创建竞争；`snapshotSinks` 在逐合约外层循环内重复堆分配；`releaseCloseAvail` 重复调用污染 `unmatched` 探针；`ActionPolicyMgr` 重复 `init` 叠加与 `vObj`/`action` 未判空**
    - 修复：
      - `getRiskParams` 先按文档标准格式 `"EXCH.pid"`（如 `CFFEX.IF`，品种字母段由合约码首数字前部分提取）查 `_risk_params_map`，兼容旧纯 `"pid"` 键再查 `"default"`，**三者都 miss 时返回 `nullptr`**（删掉全 0 `s_empty_param`，与 `checkOrderLimits`/`checkCancelLimits` 原有 `if (riskPara == NULL) return true;` 契约一致，消除全 0 `times_boundary=0` 触发 `cache[cnt-1]` 读 `cache[SIZE_MAX]` 的隐患）；并在 `checkCancelLimits`/`checkOrderLimits` 频率检查条件补 `riskPara->*_times_boundary != 0` 防御。
      - `requestPosRefresh` 的节流时间戳/次数/跳过计数改 `std::atomic` 并用 `_posRefreshMtx` 互斥保护「检查+更新时间戳」原子段（日志显式 `.load()`，避免 fmt 模板推导 `std::atomic` 编译问题），调用 `queryPositions()` 前再次确认 `_trader_api` 未变。
      - `buy`/`sell` 的 `_stat_map` 懒创建改为 `_stat_map_mtx` 锁内检查创建（保留对直调路径的非空防御同时消除并发双分配泄漏）；`init`/`initExt`/`run` 创建同样加锁。
      - `enumPosition` 与 `onRspPosition` 的 `snapshotSinks()` 提到外层合约循环之前只取一次（消除每次持仓查询 O(合约数) 次 vector 堆分配加锁），`onRspAccount` 循环补 `if (sink)` 判空。
      - `CloseFreezeLedger::release` 增加默认参数 `bool countMiss = true` 与 `releaseCloseAvail(localid, bool silentMiss=false)`（非虚函数加默认参数不动虚表）：拒单内部补偿释放与 `onPushOrder` 分支补偿释放传 `silentMiss=true`，当外层撤单逻辑已归还过台账时内部不再把第二次 miss 计入 `unmatched` 也不触发多余 `"ledger miss"` 重查，恢复监控探针真实性；真正首次平仓拒单仍正常 `requestPosRefresh("close reject")`（仅在该次调用实际扣到 undone 或归还了冻结时触发）。
      - `ActionPolicyMgr::init` 开头检查 `filename`/`cfg` 合法性（非对象配置 `release` 后返回 false）并清空 `_rules`/`_comm_rule_map` 防重复 `init` 叠加重复规则；`vObj` 非对象、`action`/`commid` 为 NULL 或空串跳过，`aRule` 字段全部初始化（注意 `WTSVariant::isObject()` 使用安全）。
      - **`WtOptionCore` 链接声明顺手修（纯 CMake，非业务代码）**：`src/WtOptionCore/CMakeLists.txt` 中 `WtOptionCore` PUBLIC 链接项补 `WTSUtils`（紧随 `WTSTools` 之后）：该库代码调用 `WTSCfgLoader`（定义于 `libWTSUtils.a`）但原本只声明 `WTSTools`/`Share`，导致 `libWtOptionCore.so` 残留未解析 `WTSCfgLoader` 符号（在 Linux 默认允许 `.so` 未定义符号下编译通过；Release 下两个只链 `WtOptionCore` 的独立测试 `test_order_journal`/`test_replay_benchmark` 因 `--as-needed` 丢弃未直接引用的 `.so` 被掩盖，而 ASan 下 `-fsanitize=address` 保留该 `.so` 后链接暴露 `undefined reference`）。补上 `WTSUtils`（已确认 `-fPIC`）后 `libWtOptionCore.so` 自身即可解析该依赖并正确传递给所有测试消费者，使 Release 与 ASan 的默认 `all` 全量目标均能完整 `rc=0` 构建。
    - 其余核对确认无误未改：F2 子代理对 `deductUndoneForOrderLocked`/`_mtx_pos`/`SpinMutex` 无自死锁、`ActionPolicyMgr` `static const` 空规则组只读线程安全与零规则不触发交易、`WtsObjRefGuard` 三路径 1:1 retain/release 配对、CTP `eid` 格式与 `m_eidCache` TLS 缓冲使用安全、`isError` 拒单方向等核验均给出通过结论，本批复核未推翻。

---

#### 9.4.3 F3 行情网关 `ParserEsunny`

17. **【本次新引入】worker 复查 `m_filterSubs` 与 `Subscribe` 分离，并发 `unsubscribe` 时序交错导致已退订合约被订回且永不纠正**
    - 修复：统一锁顺序为 **`m_apiMtx` → `mtx`**（全文件核查没有任何 `mtx` → `m_apiMtx` 反向嵌套路径，含 `disconnect` 各步均先释放 `mtx` 再拿 `m_apiMtx`）。worker 在持 `m_apiMtx` 下短暂持 `mtx` 复查 `m_filterSubs` 后释放 `mtx`、**保持 `m_apiMtx`** 调 `Subscribe`；`unsubscribe` 同样先拿 `m_apiMtx`、在 `mtx` 内从 `m_filterSubs` 与 `m_pendingSubs` 删除并释放 `mtx`、**保持 `m_apiMtx`** 调 SDK `UnSubscribe`。
    - 互斥证明：若 worker 先拿 `m_apiMtx`，`Subscribe` 完成后 `unsubscribe` 才能拿 `m_apiMtx` 执行 `UnSubscribe`（SDK 端最终状态为退订）；若 `unsubscribe` 先拿 `m_apiMtx`，`m_filterSubs` 已删除且 `UnSubscribe` 已发出后 worker 才拿 `m_apiMtx` 复查 `m_filterSubs` 查无此项直接跳过（不会调用 `Subscribe`）。任何交错下最终都不会出现 `UnSubscribe` 后再 `Subscribe`。
    - 测试：30 轮 60 合约大批次慢订阅期间在 worker 处理中途并发 `unsubscribe` 目标合约 `INE.ec2755`，事后按时间序扫描 SDK 事件流 `events` 验证**最后一次 `UNSUB` 之后 0 次目标 `SUB`**，全部通过。

18. **【本次新引入】批次 abort 直接丢弃剩余合约、掉线后继续盲订且失败不重入、重灌后与 `m_bReady=true` 组合可能 100% CPU 忙旋**
    - 修复：批次循环改迭代器遍历：
      - 批次内每次处理在 `m_apiMtx` 下同时检查 `!m_bStopped && m_bReady && m_pUserAPI != nullptr` 且合约仍在 `m_filterSubs`；当 `m_bReady==false`（掉线）或 `m_pUserAPI==nullptr`（API 不可用）时置 `needRequeue` 停止本批次，在 `mtx` 锁内把当前迭代器及之后所有仍在 `m_filterSubs` 的合约重新插入 `m_pendingSubs`（统计真实新增数量，已处理成功的前缀合约不在重灌范围内不重复订阅）。
      - 重灌后回到外层 `cv.wait_for`：若是掉线（`m_bReady=false`），谓词不满足使 worker 睡眠直到下次 `OnApiReady` `notify_all` 唤醒自动补订（解决 SDK `SetAutoRelogin` 只重订断线前已订阅旧合约、覆盖不了断连窗口内新增 pending 合约的漏洞）；若是 `m_pUserAPI==nullptr` 但 `m_bReady` 残留 `true`（谓词会立即满足），额外执行一次 200ms 带 `m_bStopped` 谓词的 `cv.wait_for` 可中断退避，彻底杜绝 `swap→abort→requeue` 的 100% CPU 忙旋与刷日志。
      - 非订阅跳过类（交易所映射不支持、代码切分失败、白名单外）原行为与白名单汇总 WARN 保留。
    - 测试：①慢批次中途 `OnDisconnect(-1)` 后，观察期 `api->subCount()` 在掉线 80ms 后至 330ms **完全零增长**（不盲订）且 `pendingCount > 0`（已重灌），随后 `OnApiReady()` 后 40 个合约在 SDK 端**去重后恰好 40 个全部到齐**、`pending` 清零；②人为摘除 API 置 NULL 但 `m_bReady=true` 唤醒 worker，20 个 pending 合约稳定保留在 `m_pendingSubs` 观察 450ms 不丢、worker 存活未退出，随后注入新 `api2` 并 `OnApiReady` 后 **`api2->subCount()` 精确达到 20**（20 个合约全部补订成功且无重复）。

19. **【历史字段编码 + F3 扩散】`QDateTimeStamp` 仅剔分隔符后 `strtoul`，非 3 位毫秒/非补零日期/非数字字符导致 `action_time` 与 `baseHhmm` 严重错位，扩散污染 `calcTradingDate` 与成交量基线**
    - 修复：新增私有静态函数 `ParserEsunny::parseQuoteTimestamp(raw, rawLen, outDate, outTime, outHhmm)`（不增虚槽）：
      - 去首尾空白后要求长度 ≥19 且位置 `4,7` 为 `'-'`、`10` 为空格、`13,16` 为 `':'` 的固定宽度 `YYYY-MM-DD HH:MM:SS` 格式，各数字段全部 ASCII 数字，校验年 `1970..2999`、月 `1..12`、日 `1..31`、时 `0..23`、分 `0..59`、秒 `0..60`。
      - 毫秒部分：无小数则 `ms=0`；有小数点要求 `'.'` 后非空且**全部数字**，取前 3 位**右侧补 `'0'`** 到 3 位（`.5`→`500ms`、`.50`→`500ms`），超 3 位截断到毫秒（`.5000`→`500ms`）。
      - 输出 `action_time = ((hh*100+mm)*100+ss)*1000 + ms`（规范 9 位 `HHMMSSmmm`）与精确 `HHMM` `outHhmm`；任一校验失败返回 false，`OnRtnQuote` 整体回退本机 `curDate`/`curTime` 并令 `baseHhmm=curTime/100000`，绝不使用半解析成功的脏值。同时写回规范的 `quote.action_time` 使下游 `tick->actiontime()` 也恢复标准 `HHMMSSmmm` 编码。
    - 测试：`.5`/`.50`/无小数/`.5000` 均得到 `action_time=210503500`、`hhmm=2105`；非补零 `"2026-1-5..."`、非法月/时、`.abc`、`.12x`、`"garbage"`、空串均判 false；端到端 `OnRtnQuote` 对 `"2026-12-24 21:05:03.5"` 得到 `actionTime=210503500` 与夜盘 `trading_date=20261225`（原算法 `.5` 会把 `baseHhmm` 算成 `21` 导致归错交易日），下一帧 `21:05:04.5` 同交易日连续差分 `volume=35` 不被基线误重置，非补零日期回退本机日期而非 `202615`。

20. **【本次新引入/历史混合】`DoSubscribeMD`/`unsubscribe` 持 `mtx`/`m_apiMtx` 调外部 `write_log` 回调；并发 `disconnect` join UB、`disconnect` self-detach 后销毁、`init` 重入状态割裂、`isConnected` 无锁读指针、`subscribe` 线程创建异常未捕获、断线重连 `volume` 累计差分尖峰**
    - 修复：
      - `DoSubscribeMD` 的 60s 超时告警在锁内只设置 `needTimeoutLog`/`timeoutPendingCount` 标志与数值，释放 `mtx` 后再 `write_log`；`unsubscribe` 把每腿 `(label, ret, isWarnSkip, exch)` 结果收集到局部 vector，释放 `m_apiMtx` 后统一 `write_log`（订阅 worker 单笔 `Subscribe` 成功/失败日志原本就在 `m_apiMtx` 外，保持）。所有外部回调均不跨内部锁执行。
      - 新增 `m_lifecycleMtx`（`std::mutex`）串行化 `init`/`disconnect`；`init` 开头在未持 `m_lifecycleMtx` 时先调 `disconnect()` 清理旧状态，再持 `m_lifecycleMtx` 复位 `m_bStopped=false`/`m_bReady=false` 并清 `m_volBaselines`；`init` 各中途失败路径（`load_library`/`get_symbol`/`creator`/`SetSpi`/`Start` 失败）统一调用 `cleanupResourcesLocked()`（要求已持 `m_lifecycleMtx`，内部不重入该锁）回收半成品 API/句柄/订阅集合后返回 `false`；`disconnect` 本体也改为 `lock m_lifecycleMtx` + `cleanupResourcesLocked()`，并清理 `m_filterSubs`/`m_pendingSubs` 与删除危险的 `else m_subThread.detach()` 分支。
      - `isConnected()` 加 `m_apiMtx` 锁读 `m_pUserAPI` 与 `m_bReady`；`subscribe` 中 `std::thread` 创建包 `try/catch (const std::exception&)`，失败时锁随 RAII 释放、`m_subThread` 保持 non-joinable、`m_pendingSubs` 保留待下次重试，出锁后打错误日志而不把异常抛进引擎调用栈。
      - `OnDisconnect` 在 `m_bReady.exchange(false)` 后用 `m_volMtx` 短锁清空 `m_volBaselines`（不嵌套其他锁），使断线重连首帧只建基线 `volume=0`，下一帧恢复真实差分（测试实测断线前累计 135、重连首帧累计跳至 999 时 `volume=0` 而非 864 假尖峰，再下一帧累计 1010 时精确 `volume=11`）。

---

#### 9.4.4 F4 回测撮合 `UftMocker` / `HftMocker` 与 `HisDataReplayer`

21. **【本次新引入】`procOrder` 在 `curTick == NULL` 时提前 `return false` 绕过 FAK/FOK 当拍终结逻辑，使 FAK/FOK 跨拍留存甚至跨日留存**
    - 修复：把 `curTick == NULL` 分支改为按 `_flag` 区分：FAK（`1`）/FOK（`2`）立即调用 `cancelOrderNow(localid)` 当拍全撤并精确解冻（`cancelOrderNow` 先从 `_orders` 移除再回调，天然幂等只解冻一次），仅 GFD 允许在无当前对手 tick 时留场 `return false` 等后续行情。不改动 `curTick != NULL` 时已验证正确的 FOK 全额不足撤、FAK 部分成交后余量撤顺序。
    - 测试：开多 10 并跨日滚为昨仓后清空 last tick 缓存使 `stra_get_last_tick` 返回 NULL，在同拍撮合与非同拍撮合两种模式下连发 FAK 平多 4、FOK 平多 3、FAK 开多 5 和 GFD 买 2：`runTasks` 后恰好收到 **3 次**撤成回调、0 笔新成交、持仓仍为 10、`preAvail` 恢复为 10（冻结全部精确归还）、`_orders` 中**只剩 1 笔 GFD**（`undone` 恰为 +2），恢复盘口并主动撤 GFD 后 `undone` 归零。

22. **【本次新引入】多平仓单冻结配比不同且乱序成交后，`update_position` 按全局先扣 `_prevol` 与订单自身 `_frozen_pre/new` 扣减不一致 → 撤剩余挂单后出现无挂单却存在的「幻影冻结」与错桶**
    - 根因与不变量证明：`update_position` 成交只减 `_vol` 不减 `_avail`（「冻结随成交永久化」设计），其数学前提是每次成交从 `_prevol` 扣掉的量必须**等于**该单冻结台账减少的 `preUse`。原代码台账按 `min(ord._frozen_pre, fillQty)` 扣，而 `update_position` 用另一套 `min(_prevol, qty)` 重算，两单配比不同且乱序成交时必破坏 `_preavail = _prevol - Σ(open ord._frozen_pre)`。令每次成交均从 `ord._frozen_pre` 与 `_prevol` **同时减去同一个 `preUse`**，则差值 `_prevol - Σfrozen_pre` 严格守恒（故 `_preavail` 不需变动且永不失真）；撤单归还 `ord._frozen_pre` 同时从 Σfrozen 移除该单，等式同样守恒。
    - 修复：
      - 非虚私有 `update_position` 增加带默认值的 `preUseOverride/newUseOverride` 参数（非虚不改虚表），`offset==1` 分支在 override 有效（`>=0`）时直接用同一对 `(preUse,newUse)` 扣 `_prevol`/`_newvol`（各自 clamp ≥0）不再重算；`offset==2`（`CM_CoverToday` 平今只冻今仓）沿用原 `_newvol` 扣减本已精确。
      - `procOrder` 在锁内算好 `preUse/newUse` 扣 `liveOrd._frozen_*` 的同时导出 `updPreUse/updNewUse`（仅 `offsetCopy==1` 传值），调用新增的非虚内部辅助 `doTradeInternal` 传递给 `update_position` 并紧接着通知策略 `on_trade`（`on_trade` 原签名与虚槽不变，委托 `doTradeInternal(...,-1.0,-1.0)`）。
      - 附带修 P2-5.1 epsilon 残余：当 `decimal::eq(newLeft, 0)`（`1e-6` 阈值）把极小残余未成交量当全成删单时，若 `liveOrd` 台账仍剩 `_frozen_pre/_frozen_new` 则先从 `_orders` 查找并精确归还到 `_preavail/_newavail`（钳制不超 `_prevol/_newvol`）再 erase。
    - 测试：显式设 `CM_None` 非 CoverToday、非 T1（测试后恢复原模式），播种 `10 昨 5 今` 全可用 → A 平多 8 限价 120（当前 `bid=90` 不会成交，冻 8 昨 0 今）、B 平多 5 限价 85（冻 2 昨 3 今）→ 用 `bid=90, bidQty=5` 一拍只让 B 全成 5 手（A 因卖限价 120 > 90 不成交）→ 断言 `_prevol=8, _newvol=2, _preavail=0, _newavail=2` → 再撤 A → 断言 `_orders` 空、`preV=8, newV=2`、`preA==preV`、`newA==newV`（可用 8+2=10，幻影冻结为 **0**；修复前此处为 `preA=5, newA=2, valid=7, frozen=3`）。全部通过。

23. **【本次新引入/未闭环】跨日直接 `_orders.clear()` 不发撤成终态 + 丢弃 `_tasks`（静默蒸发挂单与未发拒单），且 `on_session_end` 先 `procTask` 后回调策略导致策略收盘撤单/平仓任务滞留跨日丢弃 → Futu quoter/tracker/router 残留跨日僵尸单与 closeout 失败重试链恶化**
    - 修复（并协调既有 `test_lifecycle` 同 session 去重契约）：
      - `on_session_end(curTDate)`：先 `if (!_session_open) return;` 防未配对/重复 end，立即 `_session_open=false` 防回调内重入死循环 → ①先 `_strategy->on_session_end(this, curTDate)`（策略内部 `quoter->cancelAll` 与收盘 FAK 在此入队任务）→ ②**后** `procTask()` 把这些撤单/FAK/拒单任务真实执行并向策略发完终态回调 → ③再汇总当前持仓浮动盈亏写 `_fund_info._total_dynprofit`（顺手修 `funds.csv` `positionprofit` 列恒 0）并落 `_pos_logs`/`_fund_logs`（CSV 格式列数不变）。
      - `on_session_begin(curTDate)` 把「今昨仓位滚动/跨日清理」与「策略 session 回调配对」解耦：
        - 计算 `sameOpenSession = (_session_open && curTDate == _active_session_tdate)`；若上一 session 处于 open 但属于不同交易日（调用方直接 `begin(新日)` 未先 `end`），先 `on_session_end(_active_session_tdate)` 收尾保证回调配对。
        - 今昨滚动与跨日清理仅当 `!_has_rolled || curTDate != _last_rolled_tdate` 时执行一次：先快照 `_orders` 全部剩余 localid 并逐个调 `cancelOrderNow(id)`（逐个发 `on_order(isCanceled=true)` 终态回调，绝不静默蒸发让策略 quoter/router 留僵尸），再 `procTask()` 排空队列中残余异步任务（**使未发出的异步拒单 `on_entrust(false)` 真实送达策略，绝不随队列 `clear` 蒸发**），最后做无条件今昨滚动；删除原会被覆盖的逐单解冻冗余代码。
        - 策略回调（`on_session_begin` → 非零持仓 `on_position` → `on_channel_ready`）仅在 `!sameOpenSession` 时下发（保持既有 `test_lifecycle`「同一未闭合交易日重复 `begin` 不重复回调策略」的断言通过），同时置 `_session_open=true, _active_session_tdate=curTDate`。
      - 这样在 `run_by_tasks` 出现同 tdate 反复 `begin/end` 序列时，每次 `begin` 前若上一 session 已 `end`（`_session_open=false`）都会正常下发 `on_session_begin` 让策略从 CLOSEOUT 恢复，而 `session_end` 也不会在未 begin 时多发；同时仓位今昨滚动严格每交易日只发生一次不会重复滚。另将 `HisDataReplayer` `run_by_bars` 中 `_cur_tdate = nextTDate` 移到 `handle_session_begin(nextTDate)` **之前**，使回调内 `get_trading_date()` 读到新交易日。
    - 测试：①策略 `on_session_end` 内 `stra_cancel_all("")` 时，`handle_session_end` 返回后策略已收到撤成回调、undone 为 0；②未撤 GFD 跨日 `handle_session_begin(新日)` 后收到撤成回调（非静默清除）且 undone 归零；③未执行的异步拒单任务在跨日 `begin` 清理中被 `procTask` 执行，`entrust_false_cnt` 精确 `+1` 不丢失；既有全部 6 组测试（含 `session_begin_cnt==1` 同 session 去重断言）保持通过。

24. **【本次新引入/历史放大】`procTask` 中 `task()` 抛异常导致 `_proc_task_running` 永久卡 `true`（任务泵终身失效但 `stra_cancel` 仍返回 true），以及策略「收到撤单立即重报 FAK」在单拍 `while(true)` 内无限循环卡死回测时钟**
    - 修复：`_proc_task_running` 检查与置位放入 `_mtx` 锁内；函数主体包 `try { ... } catch (...) { lock; _proc_task_running = false; throw; }`，正常退出路径也在锁内置 false；单次任务泵设 **100,000 步硬预算**，超过预算后保留队列里剩余任务到下一次泵处理（不丢弃任务），锁外打 `log_error` 后返回 —— 使回测时间必能推进不再永久挂死，同时保留正常同拍 FAK 链「回调内继续 postTask 同泵按序排空」语义（预算 10 万步远大于任何正常单拍订单量）。
    - 测试：①先 post 一个 `throw std::runtime_error` 的任务，`runTasks` 抛出后紧接着 post 一个置 flag 任务再 `runTasks`，flag 正常执行（证明异常后泵未卡死）；②构造自投任务每次执行把自身再次 `postTask`（上限 50 万次远大于预算）：`runTasks` 在有限时间内返回且执行计数**恰好停在 100,000**、清队列解引用环后再次投递正常任务仍立即执行（证明预算上限与 `_proc_task_running` 复位都生效）。

25. **【本次新引入】`fillPreCloseIfNeeded` 外部无日期静态 `replayer.preClose` 在整个多日回测永久优先钉死每日昨收；合约隔日无数据时把前天/更旧价格冒充昨收；`reset()` 未清昨收推导缓存**
    - 修复：
      - 新优先级：**① 行情源自身有效 `pre_close`（要求 `>0`、`std::isfinite` 且 `< 1e12`，排除 `<=0`、NaN 与 CTP `DBL_MAX` 类超大缺失哨兵）> ② 紧邻上一回放交易日该合约最后有效成交价 `_prev_day_last_px[key]`（同样做有限性校验）> ③ 外部 `replayer.preClose` 兜底**（外部 cfg 主要服务于首日或合约确无紧邻前日数据场景）。仍**绝不用当日开盘价或最新价伪造首日 `pre_close`**：首日外部未配时如实保留 0，让风控 `hasInvalidCloseBasis()` 显式走降级/抑制路径。
      - 新增成员 `_last_active_tdate`（最近一个非零回放交易日）与 `_prev_active_tdate`（上一个紧邻回放交易日）：当 `tdate` 变化且向后推进时滚动这两个跟踪值（若 `tdate` 回退则把 `_prev_active_tdate` 清零防测试重放把未来日期当上一日）。合约 `_cur_day_last_px[key]` 跨日滚动时**仅当** `it->second.first == _prev_active_tdate`（其缓存最后价属于紧邻上一回放交易日）才把价格写入 `_prev_day_last_px[key]`，否则**擦除 `_prev_day_last_px[key]`**（防上一轮残留）不采用 —— 宁可缺昨收留 0 或用外部 cfg 兜底，也不拿 D1 旧价冒充 D3 昨收。
      - `reset()` 与 `init()` 同步清空 `_cur_day_last_px`/`_prev_day_last_px` 并复位 `_last_active_tdate=0, _prev_active_tdate=0`（防同一 replayer 二次回放串用上一轮基线）。
      - 新增 `preCloseKeyCandidates` 统一生成查找候选键（原串、`CodeHelper` 归一 `EXCH.CODE`、大写交易所、`CZCE` 4 位月 `2610`↔3 位月 `610` 互认别名、CZCE 大写 code 别名）：`init` 解析 yaml `preClose` 时把所有别名键都写入 `_pre_close_cfg_map` 并校验值有限合法，查找时也按候选键列表查找 —— yaml 配 `"CZCE.AP2610"` 能命中行情 `"CZCE.AP.2610"`/`"CZCE.AP610"`，反之亦然（`NaN`/`<=0` cfg 值不生效）。`init` 的 WARN 审计日志更新为明确说明「fallback 兜底」语义（保留 `"external preClose keys from replayer.preClose"` 固定子串；验证包装脚本 `/tmp/opencode/run_bt_verification.py` 的外部 `preClose` 加载日志断言已同步兼容新旧两个子串，仍要求真实出现该 WARN 日志才算通过）。
- 测试：①外部 cfg 固定 `5000` 时首日 `pre_close=5000`（兜底），D1 末笔推到 `1050` 后第 2 天 `pre_close` 断言为 **1050**（而非钉死在 5000）；②合约 `CODE` D1 有行情（末价 1100）、D2 无 tick 但另一合约 `OTHER` 在 D2 有行情推进交易日、D3 `CODE` 恢复且源 `pre_close=0` → 未配 cfg 时 `pre_close` 断言 **0.0**（不拿 D1 1100 冒充），配 cfg `999` 时断言 **999.0**；③CZCE 共享别名键 `CZCE.AP610` 能同时命中 `"CZCE.AP.2610"` 与 `"CZCE.AP610"` 查询，源 `pre_close=1077.25` 仍不被覆盖（既有测试同样通过）。

26. **【本次新引入/历史顺手修】`UftMocker`/`HftMocker` 其余精度、边界与链接符号问题**
    - `placeOrder` 平仓可用量校验使用 `decimal` 1e-6 epsilon，扣减后 `_preavail`/`_newavail` 可能出现 `-5e-7` 微负：三处扣减均改为 `std::max(0.0, avail - frozen)` 地板保护。
    - `stra_get_undone` 原来用 `strcmp` 精确匹配裸串而 `stra_cancel_all` 用 `uftCodeMatches`，口径不一致：统一改用 `uftCodeMatches`（空串仍返回 0 防跨合约买卖正负混加）；并在 `uftCodeMatches` 中对两串均含三段时增加中间品种段 `pid` 相等校验，杜绝 `"SHFE.rb.2510"` 与 `"SHFE.ag.2510"` 因末段月份数字 `"2510"` 相同而跨品种误匹配撤错单。
    - `stra_quote` 用 `bidIds.back()`/`askIds.back()` 只记最后一腿子单 id，先平后开拆多腿时其余子单脱离报价撤单管理：新增私有成员 `_quote_legs`（`map<legId, vector<allLegIds>>`）在报价两腿成功后把全部子单 id 关联到买卖两个返回腿 id 下，`stra_cancel_quote` 查到映射后撤全部关联腿（查不到回退 `stra_cancel(localid)`），返回值形状不变。
    - `update_dyn_profit` 直接用 `bidprice(0)`/`askprice(0)`，K 线 `simTicks` 盘口全 0 时把浮盈算成约 `-openPrice*vol*scale` 巨额假亏损：两处价格取值后补 `if (price <= 0.0) price = newTick->price();` 回退最新价。
    - `update_position` 内层明细循环调用 `log_trade` 传了按明细开仓日算出的 `logOff`（导致同一笔 `offset=1` 回调成交在 `trades.csv` 一部分写 `CLOSE` 一部分写 `CLOSET`，与 `on_trade` 回调口径不一致）：改为 `log_trade(..., offset, ...)` 与回调 `offset` 一致（平今手续费率仍按明细 `_opentdate` 计算的 `closeFeeOffset` 收取，费率准确性不变），`closes.csv` 平仓明细与列数不变（既有 CSV 列数与 `SHORT` 测试全过）。
    - `HftMocker::splitVolume(double)` 参数防御：入口若 `!(vol > 0.0) || !std::isfinite(vol)` 返回空 vector；若 `minQty<=0`、`maxQty<minQty`、`qtyTick<=0` 或非有限值则返回 `{vol}` 整笔不拆（消除 `minQty<0` 时 `curVol<0` 使 `left` 反增导致 `while(left>0)` 近似死循环并塞负数子单的风险）。清理 `UftMocker.cpp` 已无调用的两条 `splitVolume` `extern` 声明。
    - `makeLocalOrderID` 在 `WtCore/TraderAdapter.cpp:47` 与 `WtBtCore/HftMocker.cpp` 都是非 `inline` 全局强符号，若某二进制同时静态链入 `WtCore` 与 `WtBtCore` 会 ODR 强符号冲突/插桩串号：将 `WtBtCore` 内该函数统一定义并重命名全部引用（`HftMocker`、`UftMocker`、`MatchEngine`、`ExecMocker` 的 `extern` 声明与调用点）为 `makeBtLocalOrderID`，并跳过计数回绕时的 `0`/`UINT32_MAX` 无效哨兵（各引用点计数断言替换，单进程内 `HftMocker`/`UftMocker`/`MatchEngine` 仍共享同一原子序列不重号）。

---

### 9.5 复核确认存在但本批刻意不改或仅部分收敛的已知限制（诚实披露）

以下问题在复核中被明确指出，经评估属于**历史既有契约/架构约束、超出本批安全修复的红线或大改范围，或继续强改会引入更大回归风险**，本批未强行改动或仅做部分收敛，在此如实列出（不计入「已全部修复」清单）：

1. **`【保留披露】`WTSPoolObject` 跨线程释放的 `thread_local` 池生命周期契约**（`src/Includes/WTSObject.hpp`）：池对象的 `_pool`/`_mutex` 指向**分配线程**的 `thread_local` 池对象。若分配线程已退出（其 TLS 池已析构），另一线程再调用该池对象的 `release()`，`_pool != NULL` 非空检查无法识别 TLS 已析构，存在操作已析构池内存的风险。F1 已修好「`new` 非池对象 `_pool==NULL` 误回池」与「`pool->destroy` 后 `_mutex->unlock()` 访问已析构 `this`」两处确定性 UAF（ASan/UBSan 实测 7 处 `invalid vptr` 全消失），但彻底消除「短命线程分配池对象 + 常驻 worker 线程延迟 release」隐患需把池改为进程级共享池或带生命周期计数的池句柄，属全局内存架构调整，本批未改。调用方契约要求：**池对象分配线程须长于所有持有其引用并可能调用 `release` 的线程存活**（框架内主要是主/行情常驻线程分配、EventNotifier 常驻 worker 延迟归还，满足该契约；禁止外部业务临时短线程 `create` 池对象后立即 `notify` 并退出线程）。同理 `WTSObject::release`/`WTSVariant::release` 非线程安全地支持「无所有权引用情况下多个线程重复 release 同一引用」（调用方必须保证每个所有权引用只 release 一次）。
2. **`【保留披露】`WTSPoolObject::allocate` 对 `pool.construct()` 返回 `nullptr` 未做判空**（仅系统 OOM 时触发）：极端 OOM 下 `ret->_pool = &pool` 解引用空指针。本批未在 `WTSObject.hpp` 模板内追加改动以控制头文件扩散面，列为后续小修建议。
3. **`【保留披露】`SignalHook` 致命栈回溯仍调用 `backtrace`/`backtrace_symbols_fd` 且未配置 `sigaltstack`**：POSIX 严格 async-signal-safe 列表不含 `backtrace`/`backtrace_symbols_fd`（若崩溃恰好发生在持 malloc arena 锁或动态链接器 `_dl_load_lock` 期间，理论上 handler 内可能等待锁）。本次已做的实质性安全改进：去掉基线 handler 内的 `spdlog`/`std::string`/`__cxa_demangle`/`std::function`/`exit()`，安装时预热 unwinder、加重入哨兵、SA_RESETHAND/SA_NODEFER + 解阻塞重投确保绝不返回 fault PC 且以信号死亡产 core。对栈溢出场景未配 `SA_ONSTACK`（内核会在 handler 内二次 fault 时直接终止进程，不会死循环，但可能打不全栈）。彻底方案（仅 `write` 输出基于帧指针只读扫描的原始地址 hex、符号解析留给离线 core 分析 + `sigaltstack`）建议单独立项，本批不为追求理论完备而引入未经充分验证的手写栈帧解析。另外除 `WtUftRunner`（其退出 lambda 已核实仅做 `_to_exit` 原子 store）外，`WtRunner`/`WtRtRunner`/`WtDtRunner`/`QuoteFactory` 原有的 `ExitHandler` lambda 内仍含 `WTSLogger::info(...)`（历史代码未改），这些 Runner 在 SIGINT/SIGTERM handler 里经 `g_exitHandler` 调日志仍有理论自锁窗口（相比基线少了一次 `g_cbSignalLog` 日志调用，属部分缓解）。
4. **`【保留披露】`TraderAdapter` `release()` 对 `init()` 自加载实例不 `delete` 实例与 `free_library` 交易模块句柄**：如 9.4.2 第 11 条所述，这是为规避第三方交易网关析构函数内部未 join `std::thread`（`std::terminate`）或模块卸载后残余栈帧 UAF 的**有意保守驻留策略**。每通道仅驻留 1 个实例与 1 份 dlopen 引用（有界、进程生命周期一次），不随运行时间/订单数增长。同理 `UftStrategyMgr` 策略工厂模块句柄驻留至进程退出（防止外部仍持策略 wrapper `shared_ptr` 时 dlclose 导致代码段 UAF）亦是有意设计。
5. **`【保留披露】`onRspOrders` 持仓/未完成重放与「快照生成到适配器替换」之间的跨线程实时事件重叠残余窗口**：本次已通过「锁外预构建 + 单次短临界区 swap 三张表」消除了长达整个循环的「已清未播」半空窗口，使窗口内到达的实时成交/撤单不再因查不到 lid 而扣 0。但柜台生成查询应答快照 `VolLeft` 的时刻 `T0` 与本适配器执行原子替换的时刻 `T1` 之间新发生的成交/下单，若已含在快照内而实时回报在 `T1` 前已扣减或滞后于 `T1` 到达，仍可能出现短时重复扣减/快照覆盖（所有快照重放机制的固有问题）。现有缓解：台账按 lid 封顶扣减保证绝不扣成负、平仓冻结 exactly-once、周期/事件节流 `requestPosRefresh` 持仓再基线（`onRspPosition` 按柜台净值扣在途台账重算）、重连期间策略经 `on_channel_lost` 停发。要 100% 序列闭合需在网关/柜台查询协议层引入「快照携带最大回报序号 + 之后增量回放」机制，超出当前 CTP 查询接口能力。
6. **`【保留披露】`removeSink`/`snapshotSinks` 不保护运行期单独销毁某个正在交易的 ctx**：快照只保护容器迭代不悬空，已拷入某线程快照的裸 `ctx*` 在该线程尚未调用完前不会被 `removeSink` 撤回。Runner 停机链已满足「先 `adapter.release()` join 完全部网关回调线程 → `detachContextsOnly` 执行 `removeSink` → 销毁策略/ctx」的安全前提（且 `release` 三态屏障保证并发放置不提前返回）。若未来要支持**运行期热插拔单个策略而不停通道**，须先由上层确保该策略对应通道回调静默，或为 sink 增加在途引用计数句柄，不能把 `removeSink` 单独当作并发销毁免死金牌。
7. **`【保留披露】双边 `quote` 两腿共用同一 `localid` 的架构限制**：`doQuoteEntrust` 中买卖腿共用一个 `localid`/`usertag` 是基线接口设计（`stra_quote` 返回单个 `quote id`），账户级 `_undone_qty` 池扣减数学上最终可归零（子代理已给出证明），但 `UftStraContext` 的 `_order_ids` 单槽会被两腿 `on_order` 覆盖。改为双腿独立 localid 涉及 `ITraderApi::quoteInsert` 回报协议与策略报价模型改动，本批保持不动（回测 `UftMocker::stra_quote` 内部已通过 `_quote_legs` 修好拆多腿子单漏撤的实际问题）。
8. **`【保留披露】`TraderAdapter` `initExt` 对真实网关的兼容边界与纯 `ret<0` 拒单回调口径**：`initExt` 会调 `api->init(NULL)` 且 `_cfg==NULL` 时收到 `WTE_Connect` 只告警跳过 `login`（基线此处为 `_cfg` 空指针直接崩溃，F2 改为不崩；本次保留该行为以兼容仓库内全部 mock 测试）。因此 `initExt` 只用于测试 mock 或调用方已自行完成初始化/登录管理的注入场景；真实生产通道必须走 `init()` + `run()` 路径（Runner 正式路径）。纯 `orderInsert`/`quoteInsert` 同步返回 `<0`（无任何同步回调）时按同步返回码契约返回 `UINT_MAX` 而不发 `on_entrust(false)`（`TraderCTP` `ReqOrderInsert`/`quoteInsert` 已确保非 0 返回负值，`TraderCTPOpt` 也已对齐，`TraderMocker` 本地校验拒单则按其实际异步 `onRspEntrust` 路径走 `on_entrust(false)`）；上层 `IUftStraCtx` 调用方须同时处理「返回值失败哨兵」与异步 `on_entrust(false)` 两条失败通知路径（Futu 策略现有 `stra_enter_*` 返回值检查与 `on_entrust` 链在回测/实盘均已覆盖）。
9. **`【保留披露】`HftMocker` TLS 随机源与单号计数在多线程/同进程多次回测下的口径**：标准 `WtBtRunner` 单进程单次回测下固定种子（默认 42，`WT_BT_SEED` 指定）与固定起始 localid 已保证完全可复现（本批复测含不同 `time(NULL)` 全时钟 shim 逐字节一致）；每个线程独立 TLS `mt19937` 且初种子相同，多线程并发下单/撮合时跨线程序列高度相关且受 OS 调度影响，同进程连续跑多次回测时 `tlsRng` 与 `_auto_order_id` 延续上一次消耗状态（`WT_BT_SEED=0` 按 42 处理）——多线程撮合调度与同进程参数扫描不承诺逐比特跨次一致，属已知边界。`WtBtRunner` 在进程内仅跑一次回测的标准用法不受影响。另外 `std::uniform_int_distribution` 映射与 STL 实现相关，跨编译器/标准库不承诺相同随机序列。
10. **`【保留披露】`UftMocker` 少量细枝末节口径**：开仓成交当拍 `DetailInfo._profit` 从 0 起算（当拍浮盈不含买卖价差，下一拍 `update_dyn_profit` 修正，已修盘口为 0 时回退最新价）；明细清理阈值 `1e-9` 与原口径一致（整数手期货完全无影响，删单前冻结台账 epsilon 残余已精确归还）；`positions.csv` 第 4 列仍为累计 `_closeprofit`（历史列口径，列数已对齐）；`run_by_tasks` 外部手工 `register_task` 路径中 `TPT_Minute` 且 `getOffsetMins()!=0` 分支 `_cur_tdate` 不更新的历史行序未改（标准 UFT 回测 `WtBtRunner` 对 `uft` 模式不 `register_task`、走 `run_by_ticks`/`run_by_bars`，不受此分支影响）；若整个回测没有任何一天行情数据（`handle_session_begin` 一次未触发），策略不会收到 `on_channel_ready`（这是 F4 刻意防止「未同步仓位提前解除 `_pos_restore_pending` 锁」的安全设计，无交易日数据不开仓）。
11. **`【保留披露】`ParserEsunny` 重 `init` 后订阅集合清空语义与交易所白名单/SDK 细节**：`disconnect` 清空 `m_filterSubs`/`m_pendingSubs`，`init` 是全新会话初始化，上层在通道 ready/启动流程需按正常生命周期重新 `subscribe`（标准 Runner/Engine 流程即如此，SDK `SetAutoRelogin` 内部重连不经过 `init`，不会误清订阅）；`OnApiReady` 后 SDK 自动重连只重订断线前已订合约的语义由 worker pending 重灌覆盖断连窗口新增合约，若某笔 `Subscribe` 在 SDK 返回非 0（如网关侧限流/合约不存在）时不自动重灌以免死循环（保留 `m_filterSubs` 记录并打错误日志，原设计如此）；`m_volBaselines` 以裸合约码为 key，与 `WTSTickData::create(strContractCode)` 及 `getContract(裸码)` 一致（若两交易所出现完全同名裸码则共享基线，为基线裸码查询同源限制）。`WTSTradeInfo`/`WTSOrderInfo` 的 `m_bIsNet/m_bIsBuy` 等在默认 ctor 已初始化，其他结构如 `WTSTickStruct` 由 `memset`/源数据填充。

---

### 9.6 复核修正后的验证结果（最终全新零缓存构建 + 全量实测，下文数字均由实测结果文件自动填入）

#### 9.6.1 源码同步与全新零缓存 Release 构建
- 源码经 `python3 /tmp/opencode/verified_sync.py`（用户态读写 + sha256 校验）同步到 Linux 原生 ext4 源树 `/root/fw_release_final/src` 与 `/root/fw_asan/src`；复核最终代码状态下 `/mnt/d` 工作树与两棵 ext4 源树 **1878 个非 Markdown 源文件 sha256 三者全等**（排除 `build`/`build_*`/`Testing`/`__pycache__`/`.o`/`.pyc`/`.log`/`.md` 文档与测试临时日志，防止本报告自身或 `LastTest.log` 落盘更新造成自指矛盾）。
- 删除旧 `/root/fw_release_final/build` 目录后全新 `cmake -DCMAKE_BUILD_TYPE=Release` + 默认 `all` 目标 `-j10` 零缓存全量构建：**`CMAKE_RC=0`、`BUILD_RC=0` 一次通过**（起止时间 `2026-12-24T22:03:33+08:00` ~ `2026-12-24T22:15:58+08:00`，构建日志 `/root/fw_release_final_zero2.log`）。所有改动的库、Runner、网关 `.so` 与测试二进制均在同一构建目录同批产出，绝无新旧 `.so` 混跑。
- **完整构建谱系（诚实精确披露）**：① 第二轮全新零缓存 Release：删除旧 build 全新 cmake + all -j10（22:03:33–22:15:58）一次 CMAKE_RC=0/BUILD_RC=0，包含全部 33 项复核修复代码（除后续纯告警清理与测试断言修正外生产逻辑已同）；② 随后仅修正 3 处新增测试自身的预期笔误（生产逻辑 0 改动），增量重链 2 个测试目标后 Release 全绿；③ 编译警告复查发现 3 个头文件中 len==0 分支 strnlen 按目标 sizeof(32) 对 CTP char[31] 源字段的静态上界告警及 2 处 ctor 初始化顺序告警，在 /mnt/d 改为直接走 wt_strncpy_s（遇 NUL 即停）并修正初始化顺序（类布局/虚表/业务语义 0 变化），同时给 WtOptionCore/CMakeLists.txt 补 WTSUtils PUBLIC 链接声明修复 ASan all 链接缺口；verified_sync 同步后三棵源树非文档/非测试日志源文件 sha256 逐一相等（数量由上方 SRC_FILE_COUNT 占位符实时填入同一值）；④ 最终 Release 在原生 ext4 同一构建目录重新 cmake 并按 GCC depfile 依赖关系全量重编受影响目标（23:24:13–23:37:23，rc=0，strnlen 告警 0）；⑤ 随后 LSan 对比又定位到 TraderAdapter 懒创建 _orders 容器在析构漏释放（1 个 .cpp 内析构补 release，另测试夹具补 2 个 release），增量重编后再次全量重跑全部 Release 测试、ctest、nm、冒烟、vptr、回测与 Python 测试——本报告所有 Release 实测数字均来自最后这次重编后的二进制（结果文件 mtime 经 --min-mtime 强制校验新于最终重编起点）。ASan 构建谱系同理：先全新零缓存全量编译到 96% 暴露并修复 WtOptionCore 链接声明缺口，再同步最终源树全量 all 重编至 100%（23:42:37–00:15:44 BUILD_RC=0），最后随 _orders 释放修正做同树增量重编并全部重跑 6 个 ASan 套件通过。
- ASan+UBSan 在 `/root/fw_asan` 同步最终代码后：**`RelWithDebInfo` + `-fsanitize=address,undefined -O1 -g -fno-omit-frame-pointer`：先在 `/root/fw_asan` 全新零缓存（删除旧 `build`）全量编译推进至 96%（`22:24:01` 起），仅在两个未直接依赖本批测试目标的 `WtOptionCore` 外围测试链接处暴露既有缺 `WTSUtils` 链接声明问题（`libWtOptionCore.so` 残留 `WTSCfgLoader` 未定义符号），补 `WtOptionCore/CMakeLists.txt` PUBLIC 链接 `WTSUtils` 后，同步最终全部源文件在同一原生 ext4 构建目录完成 `all` 全量重编（`CMAKE_RC=0`、`BUILD_RC=0`，`2026-12-24T23:42:37+08:00` ~ `2026-12-25T00:15:44+08:00`），随后在该最终二进制集上无排除运行全部 6 套件**，无排除重跑 6 个套件。

#### 9.6.2 Release 测试、`ctest`、`nm` ODR 门禁与 Python 测试

| 测试项 | 条件 | 复核修正后最终实测结果 |
|---|---|---|
| `TestUnits` | 无 filter、独立 cwd `< /dev/null` | **484/484 PASSED，`rc=0`** |
| `TestUnitsCore` | 无 filter | **52/52 PASSED，`rc=0`** |
| `TestUnitsUft` | 无 filter（含新增 `ReviewTraderAdapter` 用例） | **35/35 PASSED，`rc=0`** |
| `test_parser_esunny` | 显式 `CHECK`（原 6 组 + 复核 4 组） | **6 组原有 + 4 组复核回归共 10 组 CHECK 全过，`rc=0`** |
| `test_uft_mocker` | 显式 `CHECK`（原 6 组 + 复核 5 组） | **原 6 组 + 复核 5 组共 11 组 CHECK 全过（0 failed CHECK），`rc=0`** |
| `test_event_notifier` | 两参 `confirm=false` ABI + 精确计数 flush | **`confirm=false` ABI 验证、NULL 安全、精确计数（LOG=4/GRP=2/NOTIFY=2/TRD=25+25）与 destroy=1 全过，`rc=0`** |
| 顶层 `ctest` | `ctest --output-on-failure -j4` | **36/36 通过**（`100% tests passed, 0 tests failed out of 36`） |
| `nm -D` 强 `T` `wtp::TraderAdapter` | POST_BUILD 门禁 + 手工复查 | **`TestUnits`=0、`TestUnitsUft`=0、`TestUnitsCore`=0（POST_BUILD 门禁同样 0 强 T 通过）** |
| ops Python `test_ops_scripts.py` | `PYTHONDONTWRITEBYTECODE=1` | **49/49 OK（`Ran 49 tests ... OK`）** |
| UI Python `test_hotparam_api.py` | `-B` | **16/16 OK（`Ran 16 tests ... OK`）** |

#### 9.6.3 `WtUftRunner` 离线冒烟与运行时 `vptr` 虚表槽位核验
- `WtUftRunner` 离线冒烟：****7/7 PASS**：5 个非法配置全部 `rc=1` 命中预期错误原因快速退出；2 个 `TraderMocker` 真实后台线程运行中的正向用例（含坏 session ID）`SIGTERM` 后 `rc=0` 优雅停机退出**（验证新 8 步停机顺序在 5 个非法配置快速 `rc=1` 退出与 2 个 `TraderMocker` 真实后台线程运行中 `SIGTERM` 优雅停机下全部通过）。
- 运行时 `vptr` 槽位符号比对（对比任务前基线构建 `/root/fw_base_build` 与最终全新零缓存构建 `/root/fw_release_final/build`）：``UftStraContext` 经 `IUftStraCtx*` 95 槽差异 **0**；`UftMocker` 经 `IDataSink*` 25 槽差异 **0**，经 `IUftStraCtx*` 95 槽差异 **2**（仅槽 59 `stra_get_local_posprofit` 与槽 60 `stra_get_local_closeprofit` 原位替换为 `UftMocker` 自身覆写符号，槽号不变），`expected_only_override_slots_59_60=true`（JSON `/root/fw_runtime_vtable_verify.json`）`。

#### 9.6.4 ASan + UBSan（无排除全跑）与 LSan 归因

环境变量：`ASAN_OPTIONS=allow_user_segv_handler=0:detect_odr_violation=0:alloc_dealloc_mismatch=0`、`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0`、`LSAN_OPTIONS=exitcode=0`（LSan 驻留/泄漏报告单独统计与归因，不混入 ASan 硬错误）。所有 6 个套件均使用复核修正后最终 ASan 二进制重跑：

| 套件（无 gtest filter 排除） | `rc` | 测试结果 | ASan 硬错误 | UBSan `runtime error` | LSan 报告 |
|---|---:|---|---:|---:|---|
| `TestUnits` | 0 | 484/484 PASSED（含 `test_allday`/`test_shm`/`*QuoteRfq*` 等无排除全跑） | 0 | 0 | 80,127 B / 1388 次分配 |
| `TestUnitsCore` | 0 | 52/52 PASSED（含 `test_allday`/`test_shm`/`*QuoteRfq*` 等无排除全跑） | 0 | 0 | 42,608 B / 151 次分配 |
| `TestUnitsUft` | 0 | 35/35 PASSED（含 `test_allday`/`test_shm`/`*QuoteRfq*` 等无排除全跑） | 0 | 0 | 15,360 B / 40 次分配 |
| `parser_esunny` | 0 | 显式 CHECK 断言全过（0 failed） | 0 | 0 | 0 |
| `uft_mocker` | 0 | 显式 CHECK 断言全过（0 failed） | 0 | 0 | 2,185 B / 39 次分配 |
| `event_notifier` | 0 | 显式 CHECK 断言全过（0 failed） | 0 | 0 | 0 |

- **汇总**：ASan 硬内存错误合计 **0**，UBSan `runtime error` 合计 **0**（6 套件全部 `rc=0` 且测试全过，ASan 硬错误与 UBSan `runtime error` 均为 0）。
- **LSan 归因说明**：各套件 LSan 报告（`LSAN_OPTIONS=exitcode=0` 仅统计不判失败）：`TestUnits` 80,127 B / 1388 次分配、`TestUnitsCore` 42,608 B / 151 次分配、`TestUnitsUft` 15,360 B / 40 次分配、`parser_esunny` 0 B / 0 次分配、`uft_mocker` 2,185 B / 39 次分配、`event_notifier` 0 B / 0 次分配。**栈帧逐块精确归因（非笼统掩盖）**：① `TestUnits` 的 80,127 B/1,388 次与 `TestUnitsCore` 的 42,608 B/151 次主要来自既有全局/单例缓存驻留（`WTSCfgLoader` 配置树节点、`WTSBaseDataMgr::loadSessions` 原始 `new` 的 `WTSSessionInfo` 会话缓存、测试夹具未 release 的合约对象等，栈顶与初轮完全一致）；② `TestUnitsUft` 剩余 **15,360 B / 40 次**经逐块核对恰好 100% 等于既有测试夹具 `UftCancelRejectContractTest::SetUp` 第 143 行 `WTSCommodityInfo::create`（8,320 B/20 次）与第 149 行 `WTSContractInfo::create`（7,040 B/20 次）——原测试注释明确写「`_comm`/`_contract` 有意不释放：适配器内部可能仍有引用」；③ `uft_mocker` 的 2,185 B/39 次中最大头 1,280 B/8 次栈顶已核实为 `WTSBaseDataMgr::loadSessions` 的 `WTSSessionInfo` 缓存驻留（其余为测试夹具/对象池引用驻留）；④ `parser_esunny` 与 `event_notifier` LSan 均为 **0**。所有新增拒单发射器队列任务、EventNotifier `poll_one` flush、RAII `shared_ptr`/`WtsObjRefGuard` 在 ASan 下均无泄漏报告（`event_notifier` 全 0 直接验证）；复核过程中 LSan 还帮助我们发现并顺手修掉了一个真实产品侧小泄漏——`TraderAdapter` 懒创建的 `_orders` 容器原先在析构时不释放，补上 `_orders->release()` 后 `TestUnitsUft` LSan 从初轮 `17,824 B/60` 进一步降至 `15,360 B/40`（该修正也同步惠及全部既有用例）。全局静态缓存析构顺序复杂，未强改单例回收以防静态析构期二次崩溃。
- **LSan 驱动的额外产品修复闭环**：复核末轮 LSan 对比初轮时发现 `TestUnitsUft` 驻留增量主要来自 `TraderAdapter::onPushOrder` 懒创建的 `_orders = OrderMap::create()` 未在析构释放（每懒创建实例泄漏 1 个容器及其持有引用）；已在 `~TraderAdapter` 补 `_orders->release()` 配对释放（并在测试夹具 `F2CtxRig` 析构补 `contract`/`comm` 配对 release），重编后复测 ASan/UBSan 仍为 0 且 LSan 降至上述水平。

#### 9.6.5 回测撮合确定性与 `preClose` 日亏链 A/B（最终零缓存二进制整套实测）
- 运行 `/tmp/opencode/run_bt_verification.py /root/fw_release_final/build`（同一构建的 `WtBtRunner` + `libWtUftCore.so` + `libWtFutuCore.so` 整套），`ok_all = True`（完整 JSON `/root/f4_backtest_verification_report.json`）。
- **原生无 `LD_PRELOAD` 2 次连跑**：`rc=0/0`，4 个 CSV（`trades`/`closes`/`funds`/`positions`）逐字节全同情况 `trades=True, closes=True, funds=True, positions=True`；成交笔数 `[3057, 3057]`、平仓笔数 `[1774, 1774]`。
- **固定时钟 shim + 两版不同 `time()`（`1700000000` vs `1800000000`）各跑**：4 CSV 逐字节一致情况 `True（`{'trades.csv': True, 'closes.csv': True, 'funds.csv': True, 'positions.csv': True}`）`。
- **`replayer.preClose` 日亏链 A/B**（临时测试 yaml `maxDailyLoss: -60000.0`，同固定时钟，不改线上参数）：

| 组 | 实测结果 | 结论 |
|---|---|---|
| D1（无外部 `preClose`） | 成交 `3037`、平仓 `1767`；数值日亏强平抑制成立 `D1_no_external_preClose_numeric_halt_suppressed = True`，`Daily loss limit breached` 触发数符合预期 | `pre_close` 为 0 时 `hasInvalidCloseBasis()` 生效抑制数值强平，绝不用开盘价/pre_settle 伪造 |
| D2（有外部 `preClose`） | 外部 `preClose` 加载 WARN 日志确认 `True`；真实触发 `Daily loss limit breached` 与 `IRREVERSIBLE` = `True`；成交 `951`、平仓 `553` | 首日外部 `preClose` 兜底补齐日亏锚，回测日亏强平链真实可触发；第 2 天起按新优先级采用前日真实收盘推导价避免多日锚钉死 |

#### 9.6.6 Git 纪律、策略红线与线上只读终核
- Git：`HEAD = 21e5b9962b470d9451e1eb6e61d70cc5216ef0ce`，`git diff --cached` 文件数 **0**（未 `git add`/`commit`/`push`）；`src/WtFutuCore/AGENTS.md` 仅纯追加，前缀字节与任务前完全相等。
- 策略红线：`WtFutuCore` 业务 `.cpp/.h` **零修改**（相对任务前基线，该目录全部业务 `.cpp/.h/.hpp` 逐字节未变，非业务代码文件仅 `CMakeLists.txt`、纯追加 `AGENTS.md` 与新增的本报告 Markdown 归档文档，由脚本逐文件断言）；`HaltGate` `legacy`、`useBilateralQuote=false`、线上 `maxConsecutiveSameSide=5`、不拆 `_cb_mtx`、`pre_settle` 不顶替 `pre_close`、不解析柜台错误码文本、保留 `is_my_order` 跨策略隔离（本次由双策略共享真 adapter 测试继续验证）均未变。
- 公共虚接口头文件 `UftStrategyDefs.h`/`IUftStraCtx.h`/`ITraderApi.h`/`IParserApi.h`/`ITrdNotifySink.h` sha256 与任务前未变，`IDataSink` 定义块未变；新增方法全部为非虚函数或 `override` 已有槽位（运行时 `vptr` 逐槽符号比对实测 0 新增槽位/0 位移，见 9.6.3）。
- 线上只读核查（2026-12-24 22:24:59 +08:00）：线上预置 cron `40 20 * * 1-5 wt_restart.sh` 于 20:40:01 计划内重启 Runner（syslog `CRON[2724372]` 实证，非本任务操作），当前 PID `2724473` 加载的 `libWtFutuCore.so` md5 仍为 `ffc40317d6e20f07f4472afa93a1a25f`（未部署新二进制）；crontab 15 条未改；`channel_watchdog.sh` md5 `cb36bafa8ce866a664e4404d415c58db` 未变；`13:07:55` 后 `WD-MD-DOWN` 误报 **0 次**。

---

---

## 附录：完整修改文件清单（脚本相对任务前基线 `/root/fw_task_baseline` 实时生成）


### 运维脚本与预检（4 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `scripts/deployment/check_strategy_uniqueness.py` | +17/-7 | 叠加（任务前已脏/未跟踪） |
| `scripts/deployment/tests/test_ops_scripts.py` | +34/-3 | 叠加（任务前已脏/未跟踪） |
| `scripts/deployment/wt_restart.sh` | +15/-5 | 叠加（任务前已脏/未跟踪） |
| `scripts/deployment/wt_runner_start.sh` | +15/-5 | 叠加（任务前已脏/未跟踪） |

### CMake 构建脚本（9 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/CMakeLists.txt` | +6/-0 | 首次（任务前 vs HEAD 干净） |
| `src/QuoteFactory/CMakeLists.txt` | +2/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/CMakeLists.txt` | +11/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtDtPorter/CMakeLists.txt` | +3/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtFutuCore/CMakeLists.txt` | +4/-11 | 叠加（任务前已脏/未跟踪） |
| `src/WtOptionCore/CMakeLists.txt` | +1/-0 | 首次（任务前 vs HEAD 干净） |
| `src/WtPorter/CMakeLists.txt` | +2/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtRunner/CMakeLists.txt` | +2/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftRunner/CMakeLists.txt` | +2/-1 | 首次（任务前 vs HEAD 干净） |

### 公共基础框架（Includes/Share/WTSTools/WTSUtils/WtShareHelper）（18 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/Includes/WTSDataDef.hpp` | +9/-4 | 首次（任务前 vs HEAD 干净） |
| `src/Includes/WTSMarcos.h` | +45/-0 | 首次（任务前 vs HEAD 干净） |
| `src/Includes/WTSObject.hpp` | +15/-4 | 首次（任务前 vs HEAD 干净） |
| `src/Includes/WTSSessionInfo.hpp` | +45/-4 | 首次（任务前 vs HEAD 干净） |
| `src/Includes/WTSTradeDef.hpp` | +112/-67 | 首次（任务前 vs HEAD 干净） |
| `src/Includes/WTSVariant.hpp` | +65/-9 | 首次（任务前 vs HEAD 干净） |
| `src/Share/CodeHelper.hpp` | +42/-33 | 首次（任务前 vs HEAD 干净） |
| `src/Share/TimeUtils.hpp` | +51/-25 | 首次（任务前 vs HEAD 干净） |
| `src/Share/WtKVCache.hpp` | +3/-3 | 首次（任务前 vs HEAD 干净） |
| `src/Share/fmtlib.h` | +19/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WTSTools/WTSBaseDataMgr.cpp` | +15/-2 | 首次（任务前 vs HEAD 干净） |
| `src/WTSTools/WTSDataFactory.cpp` | +56/-22 | 首次（任务前 vs HEAD 干净） |
| `src/WTSTools/WTSHotMgr.cpp` | +8/-8 | 首次（任务前 vs HEAD 干净） |
| `src/WTSTools/WTSLogger.cpp` | +51/-17 | 首次（任务前 vs HEAD 干净） |
| `src/WTSTools/WTSLogger.h` | +25/-18 | 首次（任务前 vs HEAD 干净） |
| `src/WTSUtils/SignalHook.hpp` | +127/-142 | 首次（任务前 vs HEAD 干净） |
| `src/WTSUtils/StackTracer/StackTracer.cpp` | +11/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtShareHelper/ShareBlocks.cpp` | +4/-4 | 首次（任务前 vs HEAD 干净） |

### 行情网关（Parser*）（10 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/ParserCTP/ParserCTP.cpp` | +2/-4 | 首次（任务前 vs HEAD 干净） |
| `src/ParserCTPMini/ParserCTPMini.cpp` | +2/-4 | 首次（任务前 vs HEAD 干净） |
| `src/ParserCTPOpt/ParserCTPOpt.cpp` | +2/-4 | 首次（任务前 vs HEAD 干净） |
| `src/ParserEsunny/ParserEsunny.cpp` | +489/-183 | 首次（任务前 vs HEAD 干净） |
| `src/ParserEsunny/ParserEsunny.h` | +16/-2 | 首次（任务前 vs HEAD 干净） |
| `src/ParserFemas/ParserFemas.cpp` | +2/-4 | 首次（任务前 vs HEAD 干净） |
| `src/ParserOES/ParserOES.cpp` | +2/-4 | 首次（任务前 vs HEAD 干净） |
| `src/ParserShm/ParserShm.cpp` | +6/-8 | 首次（任务前 vs HEAD 干净） |
| `src/ParserUDP/ParserUDP.cpp` | +6/-8 | 首次（任务前 vs HEAD 干净） |
| `src/ParserXeleSkt/ParserXeleSkt.cpp` | +10/-2 | 首次（任务前 vs HEAD 干净） |

### 测试代码与测试目标 CMake（5 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/ParserEsunny/tests/test_parser_esunny.cpp` | +825/-33 | 首次（任务前 vs HEAD 干净） |
| `src/TestUnits/CMakeLists.txt` | +31/-1 | 叠加（任务前已脏/未跟踪） |
| `src/TestUnits/test_cancel_reject_contract_uft.cpp` | +885/-0 | 首次（任务前 vs HEAD 干净） |
| `src/TestUnits/test_session.cpp` | +12/-3 | 叠加（任务前已脏/未跟踪） |
| `src/TestUnits/test_utils.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |

### 交易网关（Trader*）（18 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/TraderATP/TraderATP.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderCTP/TraderCTP.cpp` | +217/-109 | 首次（任务前 vs HEAD 干净） |
| `src/TraderCTP/TraderCTP.h` | +6/-4 | 首次（任务前 vs HEAD 干净） |
| `src/TraderCTPMini/TraderCTPMini.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderCTPOpt/TraderCTPOpt.cpp` | +178/-67 | 首次（任务前 vs HEAD 干净） |
| `src/TraderCTPOpt/TraderCTPOpt.h` | +6/-4 | 首次（任务前 vs HEAD 干净） |
| `src/TraderDD/TraderDD.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderEsunny/TraderEsunny.cpp` | +6/-6 | 叠加（任务前已脏/未跟踪） |
| `src/TraderEsunny/UdpClient.cpp` | +11/-5 | 首次（任务前 vs HEAD 干净） |
| `src/TraderFemas/TraderFemas.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderHTS/TraderHTS.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderHuaX/TraderHuaX.cpp` | +4/-4 | 首次（任务前 vs HEAD 干净） |
| `src/TraderMocker/TraderMocker.cpp` | +255/-146 | 首次（任务前 vs HEAD 干净） |
| `src/TraderMocker/TraderMocker.h` | +5/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderOES/TraderOES.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderXTP/TraderXTP.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderXTPXAlgo/TraderXTPXAlgo.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/TraderYD/TraderYD.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |

### 回测撮合框架（WtBtCore）（12 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/WtBtCore/CtaMocker.cpp` | +4/-4 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/CtaMocker.h` | +6/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/ExecMocker.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/HftMocker.cpp` | +80/-54 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/HftMocker.h` | +6/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/HisDataReplayer.cpp` | +173/-4 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/HisDataReplayer.h` | +12/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/MatchEngine.cpp` | +3/-3 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/SelMocker.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/SelMocker.h` | +6/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/UftMocker.cpp` | +620/-608 | 首次（任务前 vs HEAD 干净） |
| `src/WtBtCore/UftMocker.h` | +31/-2 | 首次（任务前 vs HEAD 干净） |

### CTA/HFT/Sel 核心框架（WtCore）（16 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/WtCore/CtaStraBaseCtx.cpp` | +4/-4 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/CtaStraBaseCtx.h` | +6/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/EventNotifier.cpp` | +325/-185 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/EventNotifier.h` | +10/-5 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/HftStraBaseCtx.h` | +6/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/SelStraBaseCtx.cpp` | +3/-3 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/SelStraBaseCtx.h` | +6/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/TraderAdapter.cpp` | +3/-7 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtArbiExecuter.cpp` | +3/-4 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtCtaEngine.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtDiffExecuter.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtDtMgr.cpp` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtEngine.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtHftEngine.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtLocalExecuter.cpp` | +3/-4 | 首次（任务前 vs HEAD 干净） |
| `src/WtCore/WtSelEngine.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |

### 其他框架/工具模块（数据存储/执行器/MQ 等）（16 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/WtDataStorage/WtDataReader.cpp` | +19/-19 | 首次（任务前 vs HEAD 干净） |
| `src/WtDataStorage/WtDataWriter.cpp` | +3/-3 | 首次（任务前 vs HEAD 干净） |
| `src/WtDataStorage/WtRdmDtReader.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtDataStorage/WtRdmDtReader.h` | +2/-2 | 首次（任务前 vs HEAD 干净） |
| `src/WtDataStorageAD/WtDataWriterAD.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtExeFact/WtDiffMinImpactExeUnit.cpp` | +17/-17 | 首次（任务前 vs HEAD 干净） |
| `src/WtExeFact/WtMinImpactExeUnit.cpp` | +18/-18 | 首次（任务前 vs HEAD 干净） |
| `src/WtExeFact/WtStockMinImpactExeUnit.cpp` | +14/-14 | 首次（任务前 vs HEAD 干净） |
| `src/WtExeFact/WtStockVWapExeUnit.cpp` | +13/-13 | 首次（任务前 vs HEAD 干净） |
| `src/WtExeFact/WtTWapExeUnit.cpp` | +8/-8 | 首次（任务前 vs HEAD 干净） |
| `src/WtExeFact/WtVWapExeUnit.cpp` | +11/-11 | 首次（任务前 vs HEAD 干净） |
| `src/WtMsgQue/MQClient.cpp` | +7/-7 | 首次（任务前 vs HEAD 干净） |
| `src/WtMsgQue/MQManager.cpp` | +5/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtMsgQue/MQServer.cpp` | +15/-9 | 首次（任务前 vs HEAD 干净） |
| `src/WtPorter/ExpHftContext.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftStraFact/WtUftStraDemo.cpp` | +1/-1 | 首次（任务前 vs HEAD 干净） |

### 文档（纯追加）（1 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/WtFutuCore/AGENTS.md` | +223/-0 | 叠加（任务前已脏/未跟踪） |

### UFT 核心框架（WtUftCore）（16 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/WtUftCore/ActionPolicyMgr.cpp` | +37/-7 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/CloseFreezeLedger.h` | +19/-2 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/EventNotifier.cpp` | +224/-106 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/EventNotifier.h` | +10/-5 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/ParserAdapter.cpp` | +138/-148 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/ParserAdapter.h` | +4/-0 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/TraderAdapter.cpp` | +762/-272 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/TraderAdapter.h` | +57/-11 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/UftStraContext.cpp` | +664/-337 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/UftStraContext.h` | +35/-6 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/UftStrategyMgr.cpp` | +75/-31 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/UftStrategyMgr.h` | +17/-3 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/WtUftEngine.cpp` | +45/-3 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/WtUftEngine.h` | +3/-0 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/WtUftTicker.cpp` | +41/-22 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftCore/WtUftTicker.h` | +5/-1 | 首次（任务前 vs HEAD 干净） |

### Runner 可执行程序（WtUftRunner，CMake 已单列）（3 个文件）

| 文件路径 | 增/删行（去 CRLF 噪音） | 批次归属 |
|---|---:|---|
| `src/WtUftRunner/WtUftRunner.cpp` | +235/-118 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftRunner/WtUftRunner.h` | +5/-1 | 首次（任务前 vs HEAD 干净） |
| `src/WtUftRunner/main.cpp` | +10/-1 | 首次（任务前 vs HEAD 干净） |

### 本任务全新新增文件（7 个，非任务前遗留未跟踪文件）

| 新文件路径 | 用途/性质 |
|---|---|
| `src/TestUnits/cmake/CheckTestUnitsNoWtCoreSymbols.cmake` | POST_BUILD nm -D 强 T wtp::TraderAdapter ODR 门禁脚本 |
| `src/TestUnits/fake_wt_msgque.cpp` | EventNotifier 测试用假 WtMsgQue 动态库 |
| `src/TestUnits/test_event_notifier.cpp` | EventNotifier 真实投递回归测试 |
| `src/TestUnits/test_f1_review_fixes.cpp` | 复核新增 F1 基础层午夜/信号 core/NaN/限长回归测试 |
| `src/TestUnits/test_f5_variant_stramgr_uft.cpp` | F5 asBoolean/UftStrategyMgr/ParserAdapter/Engine 上下文 gtest |
| `src/WtBtCore/tests/test_uft_mocker.cpp` | F4 UftMocker 撮合/pre_close/CSV 专项测试 |
| `src/WtFutuCore/docs/review/WT_F1_F5_FRAMEWORK_REFACTOR_REPORT_2026-12-24.md` | 本次 F1–F5 五阶段改造与全面复核正式归档报告（Markdown 文档） |

**完整性自校验**：既有文件修改共 **128** 个（分组求和与逐文件去重集合相等断言通过），全新新增文件 **7** 个；相对任务前基线无删除文件。



---

## 十、后续状态追记与授权遗留项闭环记录（2026-12-25 追记，纯追加）

> 本节为正式报告落盘后的状态追记与后续执行记录。追记不改动前文任何字节；前文与「当前状态」冲突的表述以本节实测数据为准。

### 10.1 前文已过时状态表述的正式更正

- **Git 状态更正**：前文 §1 第 5 条、§9.6.6 的「未 `git add`/`commit`/`push`、HEAD=`21e5b996…`」是任务执行期纪律记录。其后按用户指令已将前序基线 151 文件与本批 F1–F5+复核+报告 135 文件分两组提交并推送到 GitHub `origin/master`：
  - Commit 1（前序基线）：`67b64e0712628bc5ea2d16eeed39add4357f7a9d`
  - Commit 2（F1–F5 与复核）：`b2ead813394ba89ac47e47b09d77c1304b96e98b`
  - 本轮授权遗留项代码提交：`280cac95c31c679f23b4a72e23f841aba0d17984`（详见 10.2/10.3），均已快进推送（非 `--force`）。
- **线上部署状态更正**：前文第六章与 §9.6.6 的「线上未部署本批任何新代码/新库、PID `2724473`、旧 md5 `ffc40317…`」为 2026-12-24 22:24 的只读快照。2026-12-25 15:45 已将期货 UFT 5 件套整包部署至线上 `/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu`（旧件备份于 `bak_f1f5_20261225_154503/`，manifest 存于 `manifest_f1f5_deploy.json`），当次进程 PID `3041444` 登录与通道就绪。随后 20:40 由线上原预置 cron 正常重启一次（PID `3119907`）。本轮 23:06 最新一次受控部署见 10.3。

### 10.2 本轮用户授权完成的 4 项遗留任务

用户指令授权范围：完成报告原文遗留 **一-4、一-5**，以及报告落盘后待办 **二-2、二-3**；一-3 与二-5 仅作详细解释不改代码。其余策略红线（`HaltGate=legacy`、`useBilateralQuote=false`、`maxConsecutiveSameSide` 不擅改、不拆 `_cb_mtx`、`pre_settle` 不顶替 `pre_close`、不解析柜台错误码文本、不伪造 `on_entrust(true)`、保留 `is_my_order`）全部保持。方案按模块纪律先纯追加写入 `src/WtFutuCore/AGENTS.md` 再改代码（原文前缀逐字节未变）。代码与测试改动严格限于 `src/WtFutuCore/` 内 17 个文件与新增测试 `src/TestUnits/test_futu_bt_clock_preclose.cpp`（17 改 + 1 新增 + `AGENTS.md` 纯追加 = 共 18 个路径），**未修改任何框架库源码或公共虚接口头文件**；所有新增方法均为非虚函数。

#### （1）一-4：回测模式统一只读注入回放时钟

- **根因实测证据**：
  - 单符号拦截分解（`LD_PRELOAD` 分项测试）：仅改 `time`/`ftime`/`gettimeofday`/`system_clock::now` 时 D2 成交恒为 `1224` 不变；仅改 `steady_clock::now` 或 `clock_gettime(CLOCK_MONOTONIC)` 后成交立刻变为 `951`（且两者 sha 不同）——证实 `steady_clock` 真实推进量直接改变了回测成交。
  - **零 `LD_PRELOAD` 真实 CPU 争抢**：`taskset -c 0` 绑单核叠加 0/1/3/5 个空转负载，修复前基线 D2 成交笔数分别为 `1230/1234/1231/1236`（另一轮为 `1227/1225/1233/1235`），多组 `trades.csv` sha256 互不相同。
  - 代码时钟漏网点：除报告 7.3 已列的 `FutuQuoter`（`effectiveNowLocked` 叠加真实 steady、`reconcileSlotsWithTracker` 槽位 miss）、`StrategyCoordinator`（`maintSteadyNowMs`/`requoteWallNowMs`/`tc.timestamp` 回退）、`UftFutuMmStrategy` `backlog`（真实墙钟减回放时间触发 L1/L2 降级跳过 STP 校准/相关性/统计）外，A/B 对比逐笔定位还发现 **`RiskCoordinator` IRREVERSIBLE 强平 500ms 补发节流（`_drivePersistentForceFlat`）默认读真实 `steadyNowMs()`**（前 939 笔在强平触发前完全一致，分叉恰从强平后补发开始）及 closeout 重试链（`CloseoutExecutor` 内部 drain/settle/backoff、`FutuRiskMonitor::checkCloseoutRetry` 的 `fail_time`/`monotonicNowMs()`、`CloseoutOrchestrator` 跨节 `steady_grace_ok` 与 timer 入口）混用真实时钟；另收口 `_last_order_error_steady_ms` 30s 无错衰减与 `_last_cancel_resweep_steady_ms` 1s zombie 重扫两处计时。
- **修改方案**：装配层 `FutuModuleAssembler::assemble` 在 `s._is_backtest` 时统一调用各组件非虚开关/时钟源接口（`setReplayClockMode`、`setReplayClockSource`、`setCloseoutReplayClock`、`setRiskCoordReplayClockSource`），回测业务计时与节流统一走回放 `_exchange_time_ms`/`_current_time`/`req.now`/`tc.timestamp`；`_quoting_paused_since` 写读两侧在回测统一纯回放域；`updateBacklogGauge()` 在回测恒保持 `backlog=0`（level 0）。**实盘 `_is_backtest=false` 路径逐字保持原 `steady/wall` 逻辑；各组件单测显式 `set*ClockForTest` 注入钩子优先级恒最高**；`maybeDecayErrorQuotingState` 的回放衰减通过显式 `_error_decay_replay_clock`（装配层回测置 true）开启，保证既有手工最小夹具单测契约不变。
- **验证结果**：
  - Release 单测无 filter 全过：`TestUnits` **493/493**（含新增 9 项 `FutuBtClock` 单测，既有测试零修改）、`TestUnitsCore` **52/52**、`TestUnitsUft` **35/35**、`test_event_notifier`/`test_parser_esunny`（10 组）/`test_uft_mocker`（11 组）全过；`ctest` **36/36**；`nm -D` 三个测试二进制强 `T wtp::TraderAdapter` 均为 **0**。
  - ASan+UBSan 6 套件无排除全跑（`UBSAN_OPTIONS=halt_on_error=1`、ASan `detect_leaks=0`）：全部 `rc=0`、ASan 硬错误 **0**、UBSan `runtime error` **0**（`TestUnits` 493/493）；新增 9 个 `FutuBtClock` 用例单独开 `detect_leaks=1` 运行 **LSan 泄漏报告 0 条**。
  - 回测矩阵（同一套自洽二进制、隔离目录，`logcfgbt_warn.yaml`）：

| 场景 | 修复前基线 `b2ead813` | 修复后（`280cac95` 构建） |
|---|---|---|
| D2（外部 `preClose` + 低日亏触发真实强平）无 shim 原生连跑 | 偶发漂移，CPU 争抢下 4 组 sha 互不相同 | **3 次连跑 4 CSV 全部逐字节一致**（`trades=953`、sha256 `aacbdaf486cd…`） |
| D2 单核绑核叠加 0/1/3/5 CPU 争抢负载 | `trades` 1230/1234/1231/1236（4 个不同 sha） | **全部与安静跑逐字节一致**（`trades=953`、同一 sha `aacbdaf486cd…`） |
| D2 敌对随机时钟 `jitter_clock.so`（`steady`/`system` 随机跳动）seed 11/22/33 | `trades=949`（与无 shim 基线不一致） | **全部与无 shim 安静跑逐字节一致**（同一 sha `aacbdaf486cd…`） |
| D2 日亏强平业务有效性 | 有 `Daily loss limit breached` | 仍真实触发（`dl_breach>0`） |
| D1（无外部 `preClose`）抑制链 | 数值强平抑制、2 次一致 | `Daily loss limit breached=0`、抑制日志 `dl_supp>0` 保留、2 次 4 CSV 一致（`trades=3037`） |
| 5 日跨日带套利回测 `_ec_5d_arb.yaml` | — | 2 次安静跑与 1 次单核 2 负载 + 并发 ASan 编译重负载跑（`11.5s` vs `38.7s`）`13,420` 笔 **4 CSV 全部逐字节一致**（`trades` sha256 `326529bac406cc06…`） |

#### （2）一-5：首拍 `markToMarket` 前先播种 `tick->preclose()` 日锚

- **实现**：`UftFutuMmStrategy::handleMarketDataUpdate` 在 `_portfolio->markToMarket(stdCode, mid)` 前，若 `tick->preclose() > 0` 先调既有公开方法 `_portfolio->seedDayAnchor(stdCode, tick->preclose())`（仅当 `cs->preclose<=0` 时写入，不覆盖外部已播种值、绝不使用 `pre_settle`）。消除同拍后面 `_portfolio->onTick` 才填 `preclose` 导致首拍 `markToMarket` 提前永久锁存「每日每合约一次」假告警的问题。
- **实测**：D2 日志 `close-basis day anchor unavailable` 从基线 **`6` 条降为 `0` 条**（所有 D2 矩阵运行均为 0），日亏锚正常有效；D1（数据源真无 `preclose`）真缺失告警仍按原样触发（6 条）且 `hasInvalidCloseBasis()` 抑制链不变。

#### （3）二-2：线上 `wt_restart.sh` 登录成败检测同步与 trap 小修

- **根因**：仓库 `scripts/deployment/wt_restart.sh` 已包含 `snapshot_log_sizes`/`collect_new_runner_logs` 按字节偏移读 `Logs/Runner_*.log` 本次启动增量并匹配 `login succeed`（大小写不敏感）与 `login failed|initialization failed|failed_final` 的实现；线上 crontab 调用的 `/home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh` 仍是 12-06 旧版（md5 `4b856023…`），只 grep `$START_LOG` 的 `"Login succeed"`，12-23 起连续值守窗报「登录结果未知, 不计数」。
- **同步与安全验证**：
  - 本地 `test_ops_scripts.py` **49/49** 通过，`SYNC_OPS_PRECHECK_ONLY=1` 通过；dry-run 对比确认其他 9 个差异脚本（含 `start.sh` 等）与 `channel_watchdog.sh` **均不触碰**（`channel_watchdog.sh` 全程 md5 `cb36bafa8ce866a664e4404d415c58db` 未变）。
  - 首次定向同步（远端备份 `wt_restart.sh.bak_20261225_213228`、`.new_ops_sync` 暂存 `bash -n` 后原子 `mv`）前，用 `WT_RESTART_LIB_ONLY=1` 只读实测：`precheck_config` 通过；`20:40:04` 偏移增量 95,317 字节中 `login succeed` 命中 **2** 次；当前 EOF 增量 **0 字节**零误报。
  - 23:06 官方重启实际使用该新脚本打印 **`登录成功 (进程 3165531)`**、`rc=0`、`fail_count=0`。该次运行暴露原仓库脚本一处小瑕疵：`main()` 内 `local state_dir` 返回后离开作用域，`EXIT` trap 在 `set -u` 下打印 `state_dir: unbound variable` 并残留 `/tmp/wt_restart_state.*` 空目录（不影响 `rc=0` 与登录检测结果）。
  - 已修复仓库 `scripts/deployment/wt_restart.sh`（改用全局 `STATE_DIR` 与 `${STATE_DIR:-}` 保护），并在 `test_ops_scripts.py` 增加「stderr 不含 `unbound variable`、指定 `TMPDIR` 下临时状态目录零残留」断言，**49/49 通过且实测无新增 `/tmp` 残留目录**。修复版已二次原子同步到线上（备份 `wt_restart.sh.bak_trap_*`），最终线上脚本 sha256 = **`90c7f5d56edd4788c9f992a1186a723f68b8c1c4104992ec1707d7a84415468e`**；**仅替换脚本文件，未因此重启 Runner**（同步前后 Runner PID `3165531` 未变），23:06 残留临时目录已清理。该脚本将在下一次自然调用（如明早 08:40 cron）起生效并直接打印登录成功且无 trap 噪声。

#### （4）二-3：线上 `config.yaml` 补齐 7 个可选键默认值

- **内容与核验**：在 `futu_mm_ec_live` 与 `futu_mm_ma_live` 两个启用策略的 `params.closeout` 下各插入 `hedgeDeltaOnly: false`、`maxBatchSize: 20`、`settleQuiesceMs: 200`、`maxSlipTicks: 20.0`、`inflightTimeoutMs: 5000`、`retryBackoffMs: 200`（各 6 行，共 6 个不同键），在 `params.risk.frequency` 下各插入 `sideBreakerMaxWindowQty: 0.0`（1 行）——全部等于代码当前内置默认值，生效语义零变化。
- **纯插入证明**：用 PyYAML 节点 `start_mark` 精确行列定位插入，文本行级 diff 为 **4 处纯 insert（+6、+1、+6、+1 共 +14 行）**，无任何删改行；`safe_load` 前后深 diff 除新增的 14 个预期叶子路径（类型与值精确断言）外**其余全部解析结构零差异**，`maxConsecutiveSameSide` 仍为 `5`；`check_yaml_dupkeys.py` 与策略唯一性预检均通过。切换后线上 `config.yaml` sha256 = **`fed69f9eac074be62296ac2a7f30220ef55f9e15d58f59c5669f11018adf1463`**（旧版 sha256 `957bd584207b54baee7217c663792e2a1eb0df46f2933b4553d1890f84835247`），备份于 `$D/config.yaml.bak_bt_clock_20261225_230600`（`$D=/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu`）。
- **启动实测**：两策略启动审计由 `present=99 read=96 unknown=0 read_missing=7` 变为 **`present=106 read=96 unknown=0 read_missing=0`**。

### 10.3 2026-12-25 23:06 5 件套整包切换与一次官方重启验收

- **构建谱系**：从刚推送提交 `280cac95c31c679f23b4a72e23f841aba0d17984` 干净克隆至原生 ext4（detached HEAD、工作树干净），用官方 `scripts/deployment/build_futu_release.sh` 全新构建 5 件套，`manifest.json` 记录 `git_commit=280cac95…`、`git_dirty=false`、`patchelf` `$ORIGIN` 相对 RUNPATH。上传远端独立 staging `/home/ubuntu/deploy_staging/bt_clock_280cac95/` 后，双端核对 5 文件 sha256、`ldd` 无 `not found` 且 `libWtUftCore.so` 解析到同包 staging 副本，并 `nm` 核实新回放时钟符号存在。
- **部署窗口与原子流程**：线上 MA 夜盘 21:00–23:00 交易、22:58 触发夜盘 closeout（22:58:02 已完成），故选择 **23:06（收盘且 closeout 结束后）** 执行，避免盘中重启与 closeout 窗口干扰。远端调度器在服务器本地单次 `sleep` 到 `2026-12-25 23:06:00+08:00` 唤醒，切换脚本硬校验日期为当天且 `HHMM` 在 `23:05–23:40` 内（不满足直接拒绝退出）后：备份当前 5 件套至 `$D/bak_bt_clock_20261225_230600/`（按生产相对目录完整布局）与 `config.yaml.bak_bt_clock_20261225_230600` → 生产同目录放 `.new_<TS>` 并逐一校验 sha256 → 原子 `mv` 全部 5 二进制与 `config.yaml` → **只执行一次**官方新 `wt_restart.sh`（失败不自动重试、不自动回滚）。
- **部署后 5 文件 sha256（线上实测与 manifest 一致）**：

| 文件（相对 `$D`） | sha256 |
|---|---|
| `WtUftRunner` | `55378474617959ddadd46a30ae83ac7541760e3014eac7a5e78ba128a37bcc0c` |
| `libWtUftCore.so` | `5a10ec8c31f36578d085789b543365a943cff9ec11b0629679c3241b305eadfa` |
| `uft/libWtFutuCore.so` | `fcac48d0b9f2537f828e86dd807cbb014a02931100fcf920255fc9eaa6df9e9e` |
| `traders/libTraderEsunny.so` | `3ae66ca036aa295afdfe5c1a5bdfb7ec8f9e6a4040764e09c5ffb3cc4b0133dc` |
| `parsers/libParserEsunny.so` | `981783e0258cd6128a2dce7d86f476c29d230a7ded5cdf69ae2bfa59d3d821b0` |

- **重启与健康验收结果**（脚本内 `health_result.json` 判定 `critical_ok=true`，退出码 0；随后 23:09:30 只读复查再次确认）：
  - 新版 `wt_restart.sh` 输出 `登录成功 (进程 3165531)`，`rc=0`，失败计数 `/tmp/wt_restart_login_fail_count` 为 `0`；无 `登录结果未知`。
  - 唯一运行实例 **PID `3165531`**（23:06:02 启动，已连续稳定运行），`/proc/<pid>/maps` 中 `libWtUftCore.so` 与 `uft/libWtFutuCore.so` 映射 inode 与磁盘新文件完全一致；磁盘 5 文件 sha256 与上表完全一致；生产目录零残留 `.new_*` 文件。
  - 业务日志：新进程启动后 `Trader login succeed`、`API Is Ready`、`Trading channel ready` 均出现；启动切片（自首个 `Reading parsers config` 起）无 `SIGSEGV`/`app terminated`/`double free`。
  - `CONFIG-AUDIT` 两策略实测均为 **`present=106 read=96 unknown=0 read_missing=0`**；`pos_bod re-anchored` 4 条，`hotparam kernel ready` 2 个（`fixed={}` 空覆盖快照正常恢复）；`HaltGate` 日志确认 `quoting gate mode = legacy`。
  - 持仓重启前后净手数完全一致：`INE.ec2701=+1`、`INE.ec2612=-1`（`ec_live`）；`CZCE.MA701`、`MA705` 在 22:58 夜盘 closeout 已平至 `net=0`，重启前后均为 `0`；启动时 closeout 窗口补检在 1s 内 `DRAINING→COMPLETED` 完成、无残余平仓单发出。
  - 运维红线核对：crontab 非空行 **15** 条、`DISABLED` 行 **0**（sha 未变）、`channel_watchdog.sh` md5 `cb36bafa8ce866a664e4404d415c58db` 未变、23:05 后无新增看门狗告警日志。启动时 `errCode:-13` 订阅报错 20 条均为过期远月 EC24xx/25xx 合约，经核对 08:40/15:45/20:40/23:06 四次启动均为 20 条，属既有常态，非本次引入；4 个活跃合约均正常订阅就绪。`portfolio_max_delta(30) > contract maxPosition(24)` 静态参数提示保留未动（属未授权项二-4）。

### 10.4 本轮按要求仅详细解释、不改代码的两项

- **一-3（实盘 `getUndoneQty` 口径）**：接口 `IUftStraCtx.h` 注释「买正卖负」，但实盘 `TraderAdapter` `_undone_qty` 为**账户/通道级非负未成交总手数聚合**（买卖均加正数、`quote` 双腿量一起计入、小于 0 钳 0），而回测 `UftMocker::stra_get_undone` 为**本策略单子的带方向净在途手数（可为负）**。回测与实盘语义不同，且实盘混含做市/套利/平仓多源挂单（`ArbExecutionBridge.cpp:119` 已因此弃用该接口判断 arb 在途而改用 localid 台账，Futu 主链路当前不依赖它）。属接口契约分歧，未擅改数值；后续若统一需业务裁定并审计全仓库调用方对正负号的假设。
- **二-5（热参快照 `risk_tier` 硬门禁）**：`max_delta` 与 `contract_max_delta` 在 `FutuHotParamLive` 规格表为 `risk_tier=1` 敞口敏感参数；`allowRiskHotUpdate=false`（线上现状）时，快照 `fixed` 只要显式含任一 `risk_tier` 键（`decodeHotStateSnapshot` 无条件置 `overridden=1`，即使值等于基线），即按「整批原子拒绝、不恢复半份快照」原则拒掉主 `.json` 与 `.bak` 并回退静态基线、重写为 `fixed={}`。这是防风险敞口参数持久化暗中放大及防半新半旧状态的刻意保护，维持现状；若未来要持久化 `max_delta`，建议直接改 `config.yaml` 静态 `maxDelta`，是否放宽 `allowRiskHotUpdate` 由风控/业务拍板。

### 10.5 本轮未授权、仍保留的其余待办（供后续选择）

- SSH 密码轮换改密钥认证（§7.4，历史 `scripts/deployment/deploy-futu.sh:70` 曾硬编码密码入 git 历史；本次脚本与提交均未写入明文密码）。
- `TraderCTP`/`TraderCTPOpt` 仿真柜台「在途查询未回包时停机 <3s」联网专项演练（R-03 建议）；线上 CTA `WtRunner`/`WtRunnerOption` 与未启用的 `libParserCTP.so`/`libTraderCTP.so` 仍未替换为本次构建版本（各自自洽运行；若升级须按各自完整依赖整包同批替换，严禁新旧 `.so` 混跑）。
- §9.5 其余保留披露项（`WTSPoolObject` TLS 池生命周期契约、`allocate` OOM 判空小修、`SignalHook` `sigaltstack`/手写帧扫描与部分 Runner `ExitHandler` 含日志、`initLogger` 畸形 `logcfg.yaml` fail-safe 校验、LSan 缓存驻留治理、`quote` 双腿 localid、`onRspOrders` T0–T1 窗口、`removeSink` 热拔保护、`initExt` 边界、`HftMocker` 多线程/多次 RNG、`UftMocker`/`ParserEsunny` 细项等）。
- 线上 `portfolio_max_delta(30) > contract maxPosition(24)` 静态数值关系确认（二-4，未动配置数值）；远端 `remote_cutover_f1f5.sh` 包装脚本 `ls | head` SIGPIPE 打印小尾巴与首轮 staging 目录清理（仅运维目录整理，不影响生产）；远端回滚备份 `$D/bak_f1f5_20261225_154503/` 与 `$D/bak_bt_clock_20261225_230600/` 均保留，回滚须 5 件套整套进行（并配套对应 `config.yaml` 备份）。


### 10.6 补充记录（2026-12-25 23:30）：`stra_get_undone` 口径评估结论与 UI 首拍前日亏锚黄条误报修正

1. **`stra_get_undone` 口径裁定与评估（用户拍板，代码数值未改）**：
   - 实盘 UFT（`UftStraContext::stra_get_undone` → `TraderAdapter::getUndoneQty`）返回**通道账户级在该合约的未完成挂单总手数**，买卖均按绝对值（正手数）累加、非负（`Σ|leftQty|`）；用户确认该实盘口径正确，回测 `UftMocker` 为单策略沙盒视角（带「买正卖负」符号求和），实盘为账户级视角，注意区分即可。
   - 评估结论：账户级绝对值加总本身正确合理（避免账户双向活单正负相抵出现「挂 20 手净额却为 0」的假象）；但接口头文件 `Includes/IUftStraCtx.h` 旧注释「买入为正，卖出为负」字面描述的是单策略方向净额口径，与实盘账户级非负总量在数值上不一致，后续应仅补注释澄清两种宿主口径（属 `Includes` 框架头文件，本次未擅改，待用户确认后执行）。当前 `WtUftCore` 风控与 `WtFutuCore` 业务均无 `stra_get_undone` 返回值消费点（Futu 已在 `ArbExecutionBridge.cpp:119` 改用 localid 台账），线上无在用误伤点。
2. **UI 休市/盘前未收首拍误亮「日亏昨收锚缺失/持仓恢复未就绪」黄条（已修复并上线，纯前端展示层）**：
   - 根因：`preclose` 只能随行情 `tick->preclose()` 下发；持仓同步与 `pos_bod` 重锚早已完成时，休市或盘前无 tick 阶段 `preclose` 仍为 0 → `hasInvalidCloseBasis()` 为 true（风控抑制本身正确），而 `app.js` 对 `close_basis_valid=false` 一刀切弹黄条且文案误称「持仓恢复未就绪」「回撤强平降级」。
   - 修复（仅改展示层，C++ 风控判定与 `hasInvalidCloseBasis()` 零改动）：在 `app.js` 增加三态判定（`contracts[].md_age_ms < 0` 即该合约自启动从未收到 tick → 正常「待首拍」态）：等待首拍态顶部不弹 ⚠ 黄条，卡片/合约表显示中性「待首拍锚 / 待首拍」；一旦该合约已收到 tick 仍缺 `preclose`/锚，才弹 ⚠ 黄条并精确点名缺失合约码，文案修正为真实风控行为（数值日亏 `DAILY_LOSS` 强平按规则抑制；持仓硬顶/敞口等其他风控正常生效）。
   - 验证与上线：Node `vm` 沙盒驱动真实 `renderAlerts/renderCards/renderContracts` 跑 5 组场景（无 tick 等待、部分合约有 tick 仍缺且点名精确不含未到拍兄弟合约、全正常、有 tick 锚未就绪、无 `md_age_ms` 字段回退），仓库版与线上补丁版两份 `app.js` 全过；UI Python 测试 **16/16** 通过。因线上 `app.js` 比仓库旧（无 `refVersion` CAS 等），线上仅在原线上文件上打相同 4 块补丁（diff 确认恰好 4 个目标 hunk、零无关改动），备份 `web/app.js.bak_basis_20261225_232735` 后原子替换；经 `http://127.0.0.1:8080/app.js` 带 cookie 实测 HTTP 200、`Cache-Control: no-cache`、sha256 `0c59ab78a4bb7d1ac9f898c93f158e163141c8c61659a1a02324893a2eb9b7f3` 与新文件一致。**Runner 与 UI 中间件进程 PID 均未变、零重启**，浏览器刷新即生效。


#### 10.6 补充勘误（2026-12-26 00:09，实测线上真实 `/api/state` 修正判据）

对线上真实快照拉取核验发现：进程启动早期 `_channel_ready` 之前的一次 pre-ready `on_tick` 回调已写入 `_ui_last_tick_wall_ms[i]`，随后早退使 `_tick_count=0`、`last_price=0`、`preclose=0`，但 `md_age_ms` 为 `3677702`（非 `-1`），故首版 `md_age_ms < 0` 判据在真实数据上会被启动 pre-ready tick 干扰。已将 `basisAwaitingFirstTick(c)` 修正为 `!c.close_basis_ok && !(Number(c.last_price) > 0)`（尚无有效价格即等待有效行情首拍；有真实成交价仍缺 `preclose` 或锚才告警），并用**线上实时 `/api/state` 快照**实测验证新渲染输出 `global-alerts` 为空字符串、卡片徽章为「待首拍锚」。线上 8080 静态 `app.js` 已原子更新并经带 cookie HTTP 请求验证 sha256 `23d9f905a75cd342ed771ea27148f002809fbb3d27e44004cf990a1965d30b5a`（Runner 与 UI 中间件 PID 均未变、零重启）。同时确认全服务器仅一份 FutuConsole `app.js`、8080 服务 HTTP 返回即新版；若浏览器仍显示旧文案，系打开中的标签页仍在用内存旧 JS 每 1Hz 重绘（数据刷新但代码不重载），需手动刷新整个网页（F5 或 Ctrl+F5）。


### 10.7 FutuConsole 布局与组件优化升级（2026-12-26 00:35，已上线，零进程重启）

- **结合策略实际的布局重构（仅监控展示层；热参写 HTML/JS/API 参数完全未动）**：
  - 业务化运行状态卡片替代内部枚举标签：区分「报价状态正常（实际挂单取决于交易时段与行情）」与「平仓已完成（待下一有效交易时段自动恢复）/收盘平仓中/风控停机/平仓终态失败」，消除休市时 EC「正常报价」像挂单、MA「收盘平仓」像仍在平仓的歧义。
  - 三核心 KPI（日亏 PnL 与口径徽标/限额条；组合 Delta 与软限进度条 + 内嵌 `软限 > 合约 maxPosition 硬顶` 提示；名义总敞口紧凑显示与持仓合约数）+ 五枚状态胶囊（行情流新鲜度、日亏锚三态、closeout 子态、热参版本与落盘一致性、敞口热参锁 `allow_risk`）+ `<details>` 折叠诊断详情；未启用策略 `AO` 收敛为一行提示。
  - 合约表由 15 列精简为 11 列，**健康标记前置第 2 列**消除横向滚动盲点；合并「最新价/买卖一/宽度」为一个盘口单元格，报价参数值下方显示来源徽标；无有效价显示 `—`。
  - 「实时事件流」与「巡检/看门狗告警」改为 `.duo-panels` 双栏并排（<1280px 自动单列），末列长文本自动换行全文可读、免横向滚动。
  - 视觉统一：分段式一级 Tab、tabular-nums 等宽数字防刷新跳动、金额千分位/紧凑单位格式化、表格斑马纹与 hover、热参分组行与聚焦视觉增强（`<main id="view-hotparam">` HTML 与 `renderHp*` 100% 未改）。
- **双基线兼容与安全**：线上版严格基于线上现行 `index.html`/`styles.css`/`app.js`（与线上旧版 `main.py` 配套、看门狗 2 列、热参请求无 `refVersion` 差异）打补丁；仓库版同步保留仓库 `refVersion` CAS 与看门狗 3 列/`wd-show-option`/`risk_alert` 特性。
- **验证**：Python `html.parser` 校验全部 `$("...")` ID 存在且无重复 ID；严格 Node `vm`（对 HTML 中不存在的 ID 返回 `null`）跑真实快照与模拟行情态 `renderAll`、页签切换与热参表渲染全过（每行严格 11 列）；本地 Chromium 截图自检 1600px/1366px 宽屏与笔记本布局及热参页签视觉，真实 Chromium 点击测试「MA/全部」筛选与下拉框 `change` 事件通过；UI Python 测试 **16/16**。
- **上线与回滚**：仅原子替换远端 `dist/monitor/futu-ui/web/` 下 `index.html`/`styles.css`/`app.js`（HTTP 8080 带 cookie 实测 `/`、`/styles.css`、`/app.js` 三 URL 均 HTTP 200、`Cache-Control: no-cache` 且 sha256 与新文件完全一致），`/api/state` 正常。**`WtUftRunner`（PID `3165531`）与 UI 中间件（PID `2126678`）全程未重启**。原版三件套备份在 `dist/monitor/futu-ui/backups/ui_v2_20261226_003530/`。用户浏览器需整页刷新一次（`Ctrl+F5`）加载新 HTML/CSS/JS。


### 10.8 面向 20–30 品种的「矩阵 + 下钻」监控 UI 升级（2026-12-26，已上线，零进程重启）

- **布局结构**（只改监控展示层；`<main id="view-hotparam">` HTML、`renderHp*`/`hpApi`、事件流 `renderEvents`、看门狗 `renderWatchdogAlerts`、`renderAll`/`applyState`/`setView` 经脚本逐字节断言与 HEAD 完全一致）：
  - **顶部驾驶舱 6 格汇总条 `#fleet-summary`**：策略在线、运行正常、需关注、风控停机/失败、Closeout 状态（纯展示静态卡）、策略日亏合计参考（纯展示静态卡，注明口径混合仅供参考）；前 4 格可点击切换筛选矩阵（再次点击取消过滤）。
  - **一行一策略健康矩阵 `#matrix-panel`**：固定 9 列（品种/sid、中文运行状态、行情年龄、closeout/风控、日亏 PnL 与口径迷你徽标、组合Δ/软限细进度条、非零持仓摘要、热参版本落盘与覆盖项数、详情按钮）；固定高度滚动窗 `max-height:420px`（25 行在矩阵框内滚动，下方详情不移位）。**异常自动置顶且行序稳定**（`severityRank`：桥异常/终态失败=0、风控停机=1、非 NORMAL 相位=2、closeout 执行中=3、有行情仍缺锚=4、热参未落盘=5、其余正常=10，同级按 label 字典序），休市无行情待首拍归为运行正常不误报「需关注」。
  - **静态筛选工具栏**：`#strategy-filter` 5 个固定状态胶囊（数量不随策略数膨胀）、搜索框 `#matrix-search`（静态 input 从不 innerHTML 替换，输入不丢焦点、只重绘矩阵与详情）、品种定位下拉 `#matrix-jump-select`（仅品种列表变化时更新 `<option>`）。
  - **下钻详情区 `#detail-panel`（矩阵正下方全宽）**：提取复用作战卡 `strategyCardHtml` 与 11 列合约行 `contractsRowsHtml`，只对当前选中 **1 个品种**渲染；点击矩阵任意行只切换详情不收起矩阵（选中行左侧蓝条高亮），附上一/下一品种循环切换按钮；`document` 捕获监听 `<details>` 的 `toggle` 存入 `diagOpenMap`，重绘恢复 `open` 属性，诊断详情展开后每秒刷新不再被合回。
  - **多品种防撑屏细节**：策略数 >6 时顶栏桥胶囊改为单个紧凑汇总 `桥在线 N/M (悬停明细)`（title 列全部状态），顶栏保持单行；全局告警区 `#global-alerts` 限高 `168px` 内滚动；`opsRunStatus` 同时参考 `closeout_str`（避免 `DRAINING` 但相位未到 CLOSEOUT 时显示绿「报价状态正常」）；热参工作台仅用 CSS 压缩概览小卡（`minmax(165px,1fr)`）与 `#hp-strategy-filter` 单行横向滚动（`min-width:0`），多品种热参交互绑定完全不变。
- **验证与上线**：严格 Node `vm` 两套基线全过（真实 2 策略渲染 2 行矩阵+1 详情卡；合成 25 策略渲染 25 行矩阵+仅 1 详情卡、top-5 异常顺序精确 `sid_05,sid_12,sid_03,sid_21,sid_08`、`<details>` 重绘仍 `open`、点行下钻矩阵仍 25 行、驾驶舱卡筛选往返、状态胶囊筛选、搜索节点不变、翻页、热参页渲染；后 4 项边界断言含顶栏汇总胶囊、静态卡无 `data-fstat`、P21 `DRAINING` 显示「收盘平仓中」）。本地 Chromium 对真实与 25 策略合成数据截图人工读图，并在真实 Chromium 浏览器 DOM 中完成点击矩阵行与搜索输入交互测试（`BROWSER_V3_OK`）。
- **线上与回滚**：线上仍以线上现行基线（与线上旧 `main.py` 配套）打矩阵补丁，备份上一版三件套到 `dist/monitor/futu-ui/backups/ui_v3_20261226_114836/`（更早一版备份在 `backups/ui_v2_20261226_003530/`），原子替换后经 HTTP 8080 带 cookie 校验 `/`、`/styles.css`、`/app.js` 三 URL sha256 与新文件完全一致，拉取线上实时 `/api/state` 用上线版文件渲染实测：矩阵 2 行、详情卡 1 张、全局告警为空、默认下钻详情为 EC。`WtUftRunner`（PID `3165531`）与 UI 中间件（PID `2126678`）全程零重启。浏览器需整页刷新一次（`Ctrl+F5`）加载新版 HTML/CSS/JS。


### 10.9 「一交易所一进程 + 一对一独立 UI Web」自适应布局上线（2026-12-26，零进程重启）

- **业务模型适配**：每个交易所独立 Runner 进程（5–8 品种策略）配各自独立 UI Web（一对一），沿用现有中间件单目录原生模式（不多进程聚合后端）；当前线上 `EC(INE)+MA(CZCE)` 跨所测试进程自适应显示为 `期货做市进程监控`，将来单所进程自动识别合约交易所前缀显示 `CZCE 郑商所` / `SHFE 上期所` 等所名与主题色竖条，`document.title` 同步设为 `CZCE · FutuConsole` / `SHFE · FutuConsole` 便于多浏览器标签页区分。
- **布局结构**（热参写逻辑、`<main id="view-hotparam">` HTML、事件流、看门狗、`renderAll`/`applyState`/`setView`/`renderAlerts` 均经函数级括号提取断言逐字节未改）：
  - 顶栏：自适应交易所品牌 `#brand-title`（色条+中文名）+ 桥在线胶囊（≤8 个平铺，更多汇总）+ 真实策略/合约规模 `#proc-meta` + 原安全标签与热参可控标签；新增「切换交易所」下拉 `#exchange-switch-select`，由静态 JSON 配置 `<script type="application/json" id="exchange-links-cfg">` 驱动（各所独立部署目录的 `index.html` 里填其它所 UI URL 列表即可，**不依赖中间件改动/重启**），无其它所配置时自动隐藏；有配置时 `change` 后 `window.open(url, "_blank", "noopener")` 新标签页打开并复位选中项（自动过滤与当前页相同的 URL）。
  - 6 格驾驶舱：前 4 格（全部/正常/暂停异常/停机）可点击筛选并往返取消，后 2 格（Closeout 概况、日亏合计参考并注明口径）为纯展示静态卡。
  - 主对比表 `#main-panel`（10 列，5–8 行**全显不加滚动限高**，保持 `st.strategies` 原数组固定排位）：品种/sid、运行状态、最新价与**较昨收涨跌%（↑↓箭头，统一正绿负红与 PnL 同色系防歧义）**、日亏 PnL 与口径迷你徽标、组合Δ/软限细条、净持仓/硬顶与合约数、非零合约持仓摘要、报价参数(s/q)与来源徽标、热参版本落盘与覆盖项数、详情按钮；静态工具栏含 5 个状态胶囊与静态搜索框 `#main-search`（不 innerHTML 替换不丢焦点）。
  - 下钻详情区 `#detail-panel`（**左右并排**：左约 42% 放紧凑 2×2 运行详情卡（日亏 PnL/组合Δ/持仓/浮盈）+ 状态胶囊 + `<details>`（`toggle` 捕获记忆重绘保持 open），右约 58% 放**去掉重复「策略」列后的 9 列合约明细表**，消除窄栏横滚；断点 `<1380px` 自动回退上下排列）。点击主表行切换详情不收主表，支持上一/下一品种循环切换，筛选后选中品种不在过滤结果内时自动落到过滤后第一个。
- **验证**：严格 Node `vm` 两套基线全过（跨所真实快照自适应进程标题、单所 6 品种品牌与涨跌%、8 品种行点击/筛选/搜索节点不变/上下翻页/`<details>` 重绘保持 open/切换所菜单 `window.open` 与自过滤/热参页渲染）。真实 Chromium 截图自检当前跨所、CZCE 6 品种（1600×1180 下一屏内完整容纳驾驶舱+主表+左右详情区）、SHFE 8 品种 1366 宽度；真实浏览器连续多次 WS 推送下验证 `<details>` 保持 open、点行下钻与 `window.open` 跨所跳转测试通过（`CHROME_V4_OK`）；UI Python 测试 **16/16**。
- **线上部署与验证**：仅原子替换线上三静态文件（现版三件套备份在 `dist/monitor/futu-ui/backups/ui_v4_20261226_124313/`），HTTP 8080 带 cookie 校验 `/`、`/styles.css`、`/app.js` 三 URL sha256 与新文件一致、`no-cache` 生效，`WtUftRunner`（PID `3165531`）与 UI 中间件（PID `2126678`）零重启。拉取线上实时 `/api/state` 用上线文件渲染实测：`document.title = "FutuConsole · 进程监控"`（跨所进程自适应正确）、主表 2 行、详情为 EC、误报告警 0。浏览器需 `Ctrl+F5` 整页刷新一次。
