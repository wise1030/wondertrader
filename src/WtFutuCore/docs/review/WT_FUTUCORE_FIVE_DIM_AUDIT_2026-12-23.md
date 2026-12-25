# WtFutuCore 期货做市系统五维深度审计诊断报告（2026-12-23）

> **审计主题**：从①与 WonderTrader 框架适配对齐、②项目架构设计、③代码风格与工程质量、④业务逻辑与风控正确性、⑤性能优化与低延迟五个维度，对期货做市项目做全面、深入的独立复核，以**期货低延迟高频做市系统**为目标评估成熟度并提出优化建议。
> **审计性质**：只读审计 + 线上无侵入运行取证 + 方案建议。**未修改任何业务代码、配置或运维脚本，未重启/停止任何进程，未执行 `esunny_cleanup` 或清场，未用 gdb attach 暂停交易进程，未执行 git push。**
> **模块合规**：遵守 `src/WtFutuCore/AGENTS.md`：策略层不解析柜台错误码/错误文本分类；`delta`（策略）与 `position`（风控）语义分离；`_cb_mtx` 保留（不拆大锁）；P0 四项等用户既有裁定单独标注，不伪装成新发现；框架层缺陷只记录并提请授权；本报告所有代码修复建议均需用户拍板后先写入 `AGENTS.md` 计划再实施。
> **基线提交**：审计启动时 `HEAD = 4568a904`；审计收尾时 `HEAD = 21e5b996`（期间新增 `3a86bd2a`、`907b82a2`、`f499b722`、`21e5b996` 均为并行期权提交，经 `git diff --stat 4568a904..HEAD -- src/WtFutuCore src/WtUftCore src/Includes src/TraderEsunny src/ParserEsunny` 验证**对期货策略与所涉框架文件零改动**）。除特别注明「基线 `26f7b758`」外，本文所有行号对当前工作树与线上运行的 `libWtFutuCore.so` C++ 代码均有效。

---

## 0. 审计方法与版本/二进制事实底座

### 0.1 审计方法（代码 + 二进制 + 线上三证合一）

1. **五路并行深度源码审查**：五个独立审计组分别深读 `src/WtFutuCore/`（48 `.cpp` + 82 `.h` 共约 4.25 万行 C++，另有 `ui/futu-ui` 约 3.8k 行 Python/JS）、框架 `src/WtUftCore`、`src/WtBtCore`、`src/ParserEsunny`、`src/TraderEsunny`、`src/Includes`、脚本 `scripts/deployment/` 与测试 `src/TestUnits/`；每组均要求逐条自我反驳排除假阳性。
2. **主审计线独立交叉核验与线上只读取证**：主会话对子代理上报的 P0/P1 结论逐条亲自复核源码行号，并对争议/高危项做线上只读验证（`/proc/<pid>/maps`、`task/*/stat|status|syscall|environ`、只读 `/proc/<pid>/mem` 栈副本离线 `addr2line` 符号化、只读 UiBridge 快照、柜台与策略日志时间窗提取、`nm`/`readelf -rW`/`objdump` 离线反汇编）。
3. **本机微基准与二进制实测**（性能维度）：在与线上 Release 相同编译 flags（`-O3 -DNDEBUG -fno-math-errno -fno-trapping-math -ffp-contract=fast -funroll-loops -fno-omit-frame-pointer`）下，连接真实 `libWtFutuCore.so` 做单核绑核微基准与反汇编核验。**凡非线上直接测量的数据在报告中均明确标注来源（本机微基准/估算），不冒充线上实测。**

### 0.2 线上当前运行的二进制与源码对应关系（`/proc/<pid>/maps` 实测 inode 一致）

线上 Runner（2026-12-23 14:05:15 启动，PID `2146900`，`argv` 为 `.../dist/WtRunnerFutu/WtUftRunner -c .../config.yaml -l .../logcfg.yaml`）实际加载的文件，经核对磁盘 inode 与进程映射 inode **完全一致**（不存在「磁盘已换但进程仍跑旧 inode」的情况）：

| 组件 | 线上路径（相对 `dist/WtRunnerFutu/`） | 实测 md5（当前进程实际加载） | 构建时间与来源基线 |
|---|---|---|---|
| 主程序 | `WtUftRunner` | `1aa9429b35a60c02fe751dfb9a3c9841` | 12-21 15:29，`rfq_final` 树，`sizeof(TraderAdapter)=1048(0x418)` |
| UFT 引擎库 | `libWtUftCore.so` | `d19fb19ccd83cf1cd10139ccfbad815b` | 12-22 19:12，`26f7b758` Includes + Z1 撤拒去重；含 `UftStrategy` 22 槽 vtable（`on_cancel_reject` 在 `vptr+0xa0`、`on_params_updated` 在 `vptr+0xa8`），**`ITraderSpi` 仍为 18 槽（无 `onRtnRfq`）** |
| 策略库 | `uft/libWtFutuCore.so` | `ffc40317d6e20f07f4472afa93a1a25f` | 12-23 13:23（Linux 原生 `/root/build/u2rel`），与本机同名构建产物 md5 **逐字节一致**；`vptr+0xa0` = 基类 `on_cancel_reject` 空实现、`vptr+0xa8` = 策略 `on_params_updated`（与上者自洽） |
| 交易插件 | `traders/libTraderEsunny.so` | `5b03d01f2d073a67ac6f5e981843a2a0` | 12-21 15:29，钉在 `26f7b758` 编译；二进制内 `OnRtnEnquiry` 字符串为 **0**（不含期权 RFQ 回调） |
| 行情插件 | `parsers/libParserEsunny.so` | `7b20fb8b1634a3a618fe37e00ab51284` | 12-21 15:29，`26f7b758` 基线 |

**关键结论**：**线上当前这 5 件套组合彼此 ABI 自洽，并非正在错位运行。** 但它是人工从不同基线拼装出来的组合，不是任何单一 git commit 同树全量编译的结果，仓库中也没有版本清单（manifest）或受控打包脚本固定它；只要按常规「单 `.so` 回滚」或「只换某个新插件」操作就会踩中 vtable 越界/类大小错位地雷（详见 `CORE-04`）。当前 C++ 策略源码（工作树 `src/WtFutuCore`）与线上 `uft/libWtFutuCore.so` 一致（`/root/wt_src` 差异仅在后续修改的前端 JS/Python/文档）。

### 0.3 线上硬件、日志与配置实况（区别于本地样例）

- **CPU 拓扑（易被忽视的重大事实）**：`lscpu` 显示 `CPU(s): 2`、`Thread(s) per core: 2`、**`Core(s) per socket: 1`**、L1d/L1i/L2 均 `1 instance` → 该腾讯云 KVM 实例名义 2 vCPU，**物理上只有 1 个物理核（2 个超线程兄弟）**，L1D 32KB/L1I 32KB/L2 512KB 全部共享。CPU flags 有 `tsc`/`tsc_known_freq` 但**无 `constant_tsc` 和 `nonstop_tsc`**（日志每次启动均打 `[TscClock] non-invariant TSC detected — TSC latency instrumentation DISABLED (tick-to-quote 主通道仍用 chrono, 不受影响)`）。
- **内存与磁盘**：内存 15GB、Swap=0；磁盘 158G 已用 77%（剩 36G）。`Logs/` 占 **35GB**，其中 `Logs/Runner_2026-08-25.log` 单个历史异常文件 **29GB** 从未清理；无任何日志清理 cron 或 logrotate。
- **生产 `logcfg.yaml`**：`root`、`strategy`、`trader`、`parser` 全部 `level: debug`；`root` 同时挂 `daily_file_sink`（`Logs/Runner.log`）与 `console_sink`（stdout → nohup 普通磁盘文件 `/tmp/wt_uft_cron_restart_*.log`），均 `async: true`（底层 spdlog 池为 **8192 队列、2 worker、`async_overflow_policy::block`**，`src/WTSTools/WTSLogger.cpp:188,192`）。
- **生产策略拓扑**（与本地 `src/config/config.yaml` CTP 示例和本地 `dist/WtRunnerFutu/config.yaml` 旧样例完全不同，本报告一律以线上实测配置为准）：
  - 活跃策略两个：`futu_mm_ma_live`（`CZCE.MA701`、`CZCE.MA705`，`coordinator_ma.yaml`：`useSpreadArbitrage=false`、`useAsyncArbThread=false`）与 `futu_mm_ec_live`（`INE.ec2701`、`INE.ec2612`，`coordinator_ec.yaml`：`useSpreadArbitrage=true`、`useAsyncArbThread=true`，`spread_arbitrage_ec.yaml` `enabled: true`、主策略 `theta_grid`（`grid.shadow: true` 只观测）、`portfolioStopLoss: 100000`、`enhanceMarketMaking: true`）；`futu_mm_ao_live` `active: false`（UI 灰卡显示，进程内不创建实例）。
  - 通道：易盛 `ParserEsunny`（行情）+ `TraderEsunny`（交易，`orderchannel: TCP`，`seatindex: 0`，`quick: true`，`maxordervolume: 10`；`tdtraders.yaml` `riskmon` 配了 20 次/10s 与 470 次/日撤单上限，但 `TraderAdapter` 内所有 `riskmon` 限流检查均被注释，见 §3）。
  - 报价配置：两策略均 `numLevels: 2`、`obligationLevel: 1`（L0 `scoutQty=1`、L1 义务层 `baseQty=10`）、`levelQtyMultiplier=0.7`、`stickyThreshold=2.0`、`improveRetreatRatio=2.0`、`priceProtection=false`（静态）+ 快照热参 `protect_ticks=1`、`baseSpread` MA=3/EC=9（tick 数）、`maxDelta=24`（两合约均 24）、`maxPosition=24`、`portfolio.maxDelta=30`、热参覆盖后 `max_delta=24`；`risk.maxDailyLoss` MA/EC 均 `-50000`（AO 段为 `-20000`），`maxExposure=1e8`，`orderErrorThreshold=1000`（8-17 标注「临时」沿用至今），`closeout` `minutesBefore=2`（日盘 14:58、MA 夜盘 22:58 触发）、`flattenPosition=true`、`closeOnly=false`、`maxRetries=10`、`retryIntervalMs=2000`、`useFak=true`。
  - `params.hotparam` 5 键齐全（`controlEnabled=true`、`restorePersisted=true`、`allowRiskHotUpdate=false`、`stateDir=generated/param_store`、`controlToken` 已配）；快照文件 `hotparam_state_futu_mm_ma_live.json`（v13，`fixed={max_delta:24, protect_ticks:1}`）与 `ec_live`（v7，同 `fixed`）完好落盘于 `generated/param_store/`。
  - `config.yaml` 顶层仍有 **`share_domain`（`module: ./libWtShareHelper.so, name: uft`）与 `notifier`（`active: true, url: ipc:///tmp/wt_futu_mm.ipc`）**。

---

## 1. 执行摘要

### 1.1 五维评分总览

| 维度 | 评分（10 分制） | 一句话定性 |
|---|---:|---|
| ① 与 WonderTrader 框架适配对齐 | **5.2** | 骨架能跑、已覆写函数签名全对、下单方向与 FAK/TCP 主链映射正确；但接口语义深层错位多（`UINT_MAX` 哨兵、`on_entrust(true)` 不存在、易盛拒单双回调穿透为假撤单、`volume` 字段恒 0、时间编码错配），加上 vtable 中间插槽与手工拼装 `.so` 使单库回滚/换库暗藏 P0 越界雷；回测 `UftMocker` FAK 变 GFD 且日亏恒 0 严重失真。 |
| ② 项目架构设计 | **5.2** | 「现代化的新内核 + 未完成的旧单体换壳」叠加体：热参 live 内核、`FutuUiBridge` 异步 POD 桥、SeqLock 参数快照、`MonitorBridge` 异步写盘质量高；但 `friend`+别名搬函数未建立数据属主，`ApplicationDeps` 全量 Service Locator、7 套交易/停报状态并行且恢复路径未完全收敛、停报门禁与撤单动作脱钩、析构链系统性 UAF。 |
| ③ 代码风格与工程质量 | **6.6** | 基础规范底线很好（100% 空格缩进、82/82 `#pragma once`、0 `using namespace`、0 `assert` 副作用、0 `std::stod`、RapidJSON 类型守卫、日志 100% 字面量格式串、零柜台错误码解析回潮）；扣分在时间编码系统性混用、三套 `readBool/readUInt32` 语义漂移、除零/手数校验缺口、`TestUnits` ODR 混链、测试假绿与核心执行链零直接单测、脚本回潮与 `CONFIG.md` 等文档大面积旧机制误导残留。 |
| ④ 业务逻辑与风控正确性 | **4.4** | 被动报价骨架（B+ 不确认不挂新单、H1c 强平锚门、方向转换自洽、不解析错误码合规）底子尚可；但**休市前撤单被自身补挂链当场重挂**、**收盘 `flattenPosition` 名平实对冲反手开新仓**两条 P0 资金主链失守；另有信号时间码每分钟跳变、EC retreat 退价翻倍、热参零宽自成交与 `allow_risk` 绕过、强平走净仓 API 转 `AT_Open` 开仓等高危问题。 |
| ⑤ 性能优化与低延迟 | **4.5** | 行情为 epoll 同线程内联直推无中间队列、后台 `try_lock` 纪律好、UI/热参/监控异步化到位、差量 sticky 非全撤全挂；但 `checkAutoCancel` 漏 `.clear()` 造成随运行时间平方级恶化的 O(t²) 扫描、锁内同步发撤链到 SDK 32KB memset+`send`（EAGAIN 无上界自旋）、每 50 拍 IC 全窗重算尖峰、生产 `debug` 日志 + `block` 队列、`localtime` stat syscall、无 TTAS 自旋锁互害，叠加**1 物理核 2 超线程 VM + 硬编码绑核满载自旋 + 2µs 空转 watcher**，使尾延迟尺子和真实 p99/p999 严重失真。 |
| **综合（等权均值）** | **5.0 / 10** | **能依赖特定外部条件连续运行的做市骨架，但距离「可自主安全兜底、可复现回测验证、低延迟稳定输出的成熟高频做市系统」仍有系统性差距。** |

### 1.2 为什么系统目前还能「看起来正常跑」——四根外部拐杖

当前生产连续运行高度依赖四个代码之外的偶然/运维条件，而非内部机制自洽。理解这四根拐杖，是避免「好心优化反而引发事故」的前提：

1. **每天 08:40 / 20:40 两次 cron 强制重启进程**：`on_session_begin` 在 UFT 生产**每进程只在启动时调用一次**（`src/WtUftCore/WtUftTicker.cpp:139`）；白盘 14:58 closeout 后 `CloseoutSub` 停在 `COMPLETED`（`is_night_closeout=false` 永不 `resetCloseout`）并把 `phase` 锁在 `CLOSEOUT`（详见 `CORE-02`）。同时重启还重置了 `IRREVERSIBLE` halt（不持久化）、`_recovery_count`、`_order_error_count`、P² 统计以及**漏 clear 导致不断膨胀的 `_active_indices_buf`**。没有这两次定时重启，MA 夜盘与白盘跨节做市、错误计数、日亏锚和内存膨胀都会出问题。
2. **Esunny 仿真柜台 `QPreClosingPrice=0` 触发的 H1c 降级**：仿真 `preclose=0` 使 `hasInvalidCloseBasis()` 恒 true，日亏类 IRREVERSIBLE 强平被强制降级为 `REVERSIBLE` 不强平——这**意外挡住了**盘中重锚/重连 `day_cashflow` 双算、镜像假亏等本应触发强平的场景。**一旦换到 `preclose>0` 的真实行情源（CTP/正式柜台），H1c 不再拦截，P1 中的假日亏强平立即激活。**（注意：`preclose=0` 不等于 `daily_pnl` 不影响交易——失真镜像值目前仍会驱动 `REVERSIBLE` 停报价并全撤。）
3. **人工「四步对账 SOP」与独立清场工具兜底**：策略本地 `position.membin` 因「孤儿成交被 `is_my_order` 过滤、停机成交不回放、旧进程挂单不可见」必然在异常后偏离物理账户；每次事故最终靠人工停进程 + 独立 `esunny_cleanup` 清场/平仓 + 归档重锚恢复。但 SOP 尚未固化进 `wt_restart.sh`/`run_cleanup.sh` 硬闸（cron 仍裸 `kill -9`），且 **closeout 与 section-break 在运行中每天自己制造新的残仓/残留挂单**，SOP 处于「边救火边自动点火」状态。
4. **特定配置恰好避开框架边界雷**：线上合约码全用两段式 `ci.code`（`CZCE.MA701`）+ TCP 下单（`orderchannel: TCP`）+ `useBilateralQuote: false` + `monitor` 桥异步写盘——恰好避开了框架对三段/裸码 `npos` 越界写崩溃、UDP 分支 `localid=0` 盲发、双边 `stra_quote` 同 id 跟踪错乱等休眠地雷。配置格式注释/本地样例却写「三段也可，自动归一化」。

### 1.3 最高优先级核心问题速览（`CORE-01`~`CORE-14`，全部经源码与/或线上铁证核验）

详细证据链见 §2，后续各维度章节对专属子项展开（编号互引，不重复堆砌）。

| 编号 | 级别 | 问题 | 状态/证据强度 | 一句话后果 |
|---|---|---|---|---|
| **CORE-01** | **P0** | `SECTION_BREAK` 撤单被事件驱动 `requoteAfterFill` 当场重挂，后续不再撤单 | **线上已实证（12-23 11:29:51）**：`OrderRef 20955–20958` 四笔 22 手买单在 break `cancelAll` 后同秒发出，与 13:30 事故「4 笔 22 手」完全吻合 | 每个交易日 11:29:51、10:14:51 自动制造跨休市残留 GFD 单，SOP 无法根治 |
| **CORE-02** | **P0** | Closeout `flattenPosition:true` 实为「只在 anchor 合约上中和组合 delta」，净仓 API 超平反向开新仓；白盘 `COMPLETED` 永久锁相位 | **线上已实证（14:58）**：MA701 多1被卖成空1（新 `off=O` 开空 1）、MA705 多1留下；EC2701 空4平光后第5笔 BUY 开成多1、EC2612 空1留下；收盘后四腿 ±1 仍报 `COMPLETED` | 每天收盘制造反向新仓与基差隔夜仓；`forceFlatAll` 永久 defer；不重启进程 MA 夜盘锁死不做市 |
| **CORE-03** | **P1（资金影响近 P0）** | EC 长期陷入 60s `ERROR-PAUSED` 死循环：`on_entrust(true)` 实盘从不发 + count 试探不衰减 + 阈值无闩锁 + 拒单被假撤单补挂自激 | **线上已实证（14:05–15:33）**：EC `Order FAILED` 2040 笔、`ERROR-PAUSED` 42 次、`count=1000→1001→1002`；MA 为 0 | EC 有效报价时间趋近于零，每分钟闪现一次即被撤停；`orderErrorThreshold=1000` 只推迟不解除 |
| **CORE-04** | **P0（换库/回滚时引爆）** | `UftStrategy` vtable 中间插槽（`on_cancel_reject` 插在 `on_params_updated` 前）、`ITraderSpi` slot 18 `onRtnRfq`、`sizeof(TraderAdapter)=1048` 手工拼装 + 部署/预检脚本缺陷 | **二进制 `readelf -r`/`objdump` 实证**线上 5 件套目前自洽，但回滚到 12-20 前旧 `.so` 或单换新 `libTraderEsunny.so` 即错位；`esunny_cleanup/build.sh` `nm -D` 预检查错方向且恒为 0 | 单库回滚/换库后 `jmp *%rax` 越出 vtable 跳野指针崩溃或回调错槽 |
| **CORE-05** | **P1（修 1 行注释收益巨大）** | `UnifiedOrderTracker.cpp:452` `_active_indices_buf.clear()` 被粘在行尾 `//` 注释内未执行 | **源码 + `git blame` + 线上午后延迟数据实证**（`29b40aa2` 11-13 引入）：复用 vector 只增不减，每 tick 持锁遍历全部历史索引 | `checkAutoCancel` 随会话时间 O(t²) 变慢至数十~数百 µs/次并拉长 tracker 自旋锁，跨合约 `mid` 混算还误撤 STALE 延寿单 |
| **CORE-06** | **P1（上线后以天计放大）** | `ParserEsunny` 从不填 `quote.volume`（只填 `total_volume`）→ 实盘 `tick->volume()` 恒 0：VPIN 全死且稀释综合毒性分，`vpinThreshold` 旋钮失效；LeadLag `ts` 被置 0 | **代码 + 线上配置（`vpinWeight=0.5, adverseThreshold=0.80`）数学上界验算实证**：`is_toxic` 在 0.80 阈值下严格不可达 | 已启用的半数毒性保护名存实亡、回测调参无法外推实盘；白付校准器 CPU |
| **CORE-07** | **P1（运行期自身托管失效）** | 撤单托管在 closeout/休市/halt 早退窗口整体停摆；3 次重试后永久放弃；忽略 `stra_cancel` 同步 false 甚至强清槽；策略未覆写 `on_cancel_reject`（其重发链 `clearPendingCancel` 零调用）；`on_cancel_reject` 中间插槽导致的配套断链 | **代码逐行实证 + 11:29 `85002` 拒撤日志佐证**：cancelAllBySource 对 `pending_cancel` 不重发 | 策略以为「已撤/已托管」的 GFD 单活在场内穿越休市/风控窗口成交 |
| **CORE-08** | **P1（同步拒发时连锁卡死）** | `UINT_MAX`（同步拒发返回哨兵，非 0 非报错回调）穿透只判 `!=0` 的 quoter/router/tracker/closeout | **代码实证，线上今日 `4294967295` 为 0 次（未爆发，排除误归因于 20018）** | 一次 TD 未就绪/同步流控拒发即可造成档位死锁、假 zombie 停合约报价、closeout EXECUTE 无超时死等、`undone` 正向泄漏 |
| **CORE-09** | **P1（监听器全丢）** | MonSvr 退役后，策略 30+ 种 `broadcastAlert`/`broadcastRiskAlert` 经 `EventNotifier` 发 nanomsg `"TRD_NOTIFY"` 到 `ipc:///tmp/wt_futu_mm.ipc`，**无任何消费者**；FutuConsole 只收 shell 看门狗 HTTP `/wd/alert` 和桥快照，告警只在内存 `deque` | **代码 + `/proc/net/unix` 与 fd 实测**：只有 Runner 自己 LISTEN，0 个外部连接 | `CLOSEOUT_FAILED_FINAL`、`LOSS_CRITICAL` 等关键告警在 UI 不可见；FAILED 与 FAILED_FINAL 在 UI 同形 |
| **CORE-10** | **P1（运维自动化失真）** | `wt_restart.sh`（今晚 20:40 cron 执行）裸 `kill -9`（只等 2s）不对账；登录成败 grep `$START_LOG` 恒为 0 次而 100% 失效；失败告警不推 `/wd/alert`。`reconcile_journals.py` 硬编码 `ao` 目录和 `trader_ctp` 每天报错；`channel_watchdog.sh` 缺 `initialization failed`（回潮）+ 周六误报/周日夜盘漏报 + 单品种停报失明 | **线上文件与仓库一致、`$START_LOG` 实测 0、`Logs/reconcile.log` 每天 `td=20261117 MISMATCH` 实证** | 自动值守既不防带病重启也检测不到登录失败/单策略停报，真对账完全未运行 |
| **CORE-11** | **P1（时间编码系统性病灶）** | 五套时间表示跨模块混用：`HHMMSSmmm` 直接减 ms 窗（信号每分钟全跳变）、`YYYYMMDD*86400000`（`FutuTime.h:26` 伪 epoch 跨月跳 71 天）、伪 epoch `1.75e15` vs Unix epoch `1.79e12` vs 当日 ms `5.3e7`（closeout 退避与 `PENDING_CANCEL_GRACE_MS` 恒失效）、`ctx->stra_get_time()` 滞后上一拍、非严格 `isInTradingTime` | **代码 + 日志怪数 `1750569721080750 = 20261223*86400000 + ...` 精确验算实证** | 每分钟信号权重跳变；每月 1 日主时钟暴涨击穿过冷/滑窗；closeout 防过冲与重试退避形同虚设；休市边界可穿透挂新单 |
| **CORE-12** | **P1（风控强平执行层反向开仓与遗弃）** | `RiskLiquidator`/强平用 `stra_buy/stra_sell`（`bForceClose=false`）走 `actpolicy` `close→open` 尾规则；IRREVERSIBLE `forceFlatAll` 一次性派发失败腿永不补平；ARB EMERGENCY 不撤单不强平且降级 REVERSIBLE 30s 无因自恢复；`forceFlatAll` defer 条件含 `COMPLETED/FAILED` | **14:58 `TraderAdapter` 日志 `Closing...`+`Opening...` 实证转换机制**（虽发生在 closeout，强平同源） | 账实偏离时强平可反手开新仓扩大敞口；强平「名义完成」实则弃腿；触发过 closeout 后强平真空 |
| **CORE-13** | **P1（热参安全门漏口）** | ①热参 `min_spread_mult/max_spread_mult` 下界 0 且允许 `min==max=0` → L0 `bid==ask` 同价自成交，`SpreadOptimizer.pause_quoting` 是死标志无人读；②`allowRiskHotUpdate=false` 被 `restore_state`/`reset`/`undo` 及启动 JSON 快照绕过，快照不做硬交叉校验可致 `std::clamp(lo>hi)` UB；③`base_qty` 允许小数/`<1` 手被下游截成 0 手单；④热参 `max_delta` 不刷 `SpreadOptimizer.portfolio_max_delta`；⑤启动刷写抹平 per-contract `maxDelta` 成 anchor 值 | **代码逐行实证**（线上当前快照 `fixed` 仅 `max_delta:24, protect_ticks:1`，暂处良性值） | 一次有权限的误调参/坏快照/回滚即可触发自成交红线、错误仓位软限或停机 |
| **CORE-14** | **P1（回测验证体系失真，带上线前虚假安全感）** | `UftMocker` 不读 `flag`（FAK 变 GFD）、`stra_get_local_*profit` 未实现返回 0 且回测 `on_channel_ready` 早于 `on_session_begin` 致 `_pos_restore_pending` 全程 true（回测日亏恒 0、日亏强平全降级 REVERSIBLE）；`isBacktest` 纯靠 yaml 默认 false（回测漏配即注入真实墙钟、读写实盘热参 JSON）；`stra_cancel_all` 回测三段失配；`TestUnits` 主目标 ODR 混链 `WtCore.a`+`WtUftCore.so` | **代码与二进制 `nm -D` 实证**（TestUnits `.dynsym` 含 60 个 `TraderAdapter` 强符号） | 回测无法验证 closeout FAK、日亏风控、拒单阈值；漏配 `isBacktest` 既污染实盘热参快照又解释「跨小时回测漂移」；测试基线 `test_allday` 长期挂红是框架午夜逻辑 bug 被误标「环境失败」 |

### 1.4 今晚 20:40 临期决策框（时间敏感，写给拍板人）

> 报告完成时仍在 12-23 晚间 20:40 cron 窗口之前（审计取证横跨 15:28–17:00）。若你在之后日期阅读本节，请把这里的具体时点当作「下一次 cron `wt_restart.sh` 触发前」的通用检查清单。

**关键约束（务必先知道）**：
1. **绝不能为了躲 `kill -9` 而直接取消今晚 20:40 cron 重启**：当前运行进程在 14:58 白盘 closeout 后 `CloseoutSub` 已停在 `COMPLETED`，`phase` 被锁在 `CLOSEOUT`（`CORE-02` 附带机制）。若不重启进程，**MA 今晚 21:00–23:00 夜盘全程不报价、22:58 夜盘 closeout 也不触发**，直到下次进程重启。20:40 cron 实际上承担着「洗白 closeout 终态解锁夜盘」的隐性职责。
2. **当前 14:05 恢复后留下的持仓**（已收盘，22:40/20:40 重启前核对用）：本地 `position.membin` 与 UiBridge 快照一致显示 `MA701 -1（空1@3392）`、`MA705 +1（多1@2974）`、`EC2701 +1（多1@3866）`、`EC2612 -1（空1）`；MA 四腿在 14:05 后由本地重新积累，14:58 closeout 又反手开出新仓（CORE-02）。本地账本一致**不代表柜台持仓一致**（UI「三方一致」是同源自比，§8.3），今晚 20:40 后如启动新进程，新进程会从 `position.membin` 恢复这些 ±1 持仓而忽略旧进程场内残留挂单。
3. **EC 当前处于 `QPHASE_ERROR` 退避停报循环中**（CORE-03），20:40 重启能暂时清零 `_order_error_count` 恢复报价，但只要 EC `baseQty=10` 的保证金冻结压力不变，夜盘 21:00 后大概率再次累积到 1000 进入死循环。

**给你的三个可选行动方案（均需你明确回复授权后执行，我绝不擅自动线上）**：

- **方案 A（最推荐，风险最小、不改代码）：20:40 前人工安全清场对齐 + 让干净的 cron 窗口或受控重启接管**
  - 在 **20:00–20:30**（夜盘开盘前非连续交易时段，且预留时间避免与 20:40 cron 撞车）由你授权后执行一次受控流程：确认停 Runner 并轮询退出（不抢 20:40）→ 用独立 `esunny_cleanup --mode check` 查柜台真实持仓与挂单 → 撤光场内所有挂单并再次只读 `check` → 若你希望 MA/EC 不带隔夜基差残腿，授权清场工具把需清零的合约平至目标净仓（EC 跨期腿是否平由你指定，不擅自全平）→ **对比柜台净仓与本地 `position.membin` 一致（不一致按既定方案归档对齐 membin，不混用旧 order.membin）** → 拉起新进程 → 立即用新热参 dry-run 把 EC `base_qty` 调小试至 `1` 或 `2`（见方案 B）验证 20018 是否止住 → 核对正常报价。
  - 若你选择让人工这次受控启动替代 20:40 cron：为避免 20:40 cron 紧接着再杀一次，需临时调整 cron 或确保在 cron 已完成后再执行（最稳妥是**直接让 20:40 cron 执行重启，但提前在 20:20 前完成清场与 membin 对齐，使 20:40 启动前场内挂单为 0、账实一致**，这样 20:40 脚本即使 `kill` 空进程/新进程时场内无单可成交，也能干净重启！**这是不动 crontab、利用现有 cron 最安全的路径**）。
- **方案 B（纯热参，在线即时生效、无需重启，可随时先做）**：通过 UI 或 CLI 对 EC 执行 `base_qty` dry-run → 正式热写 `1`（或 `2`），手数立减 5–10 倍，测试 `20018` 拒单与 `ERROR-PAUSED` 是否消失。这是纯策略报价参数调整（走既有受控热参链），不改任何代码，但需要你明确批准调整报价手数。
- **方案 C（只落盘下次重启生效的无风险配置优化，不提前重启）**：备份后修改 `logcfg.yaml`（`root` 与分节 `level` 由 `debug` 改为 `info`、移除 root 的 `console_sink`）并在 `start.sh` 加 `export TZ=CST-8`（已核实 POSIX `CST-8`=UTC+8 正确，`TZ=UTC+8` 是西八区**绝对不能写**），供下一次重启生效。可选追加从 `config.yaml` 移除 `share_domain` 段以停掉每秒 1.24 万次空转的 `ShareManager` watcher（已核实策略零调用 `sync_param`，无功能影响）。这些可以在 20:20 前落盘，随 20:40 cron 重启一次自然生效——**一次重启同时解决裸重启隐患、日志 debug 阻塞、localtime stat、空转 watcher 四件事**，且不需要额外多重启一次。

> **我的建议组合**：在 20:20 前执行「方案 C 落盘 + 20:20–20:30 窗口内按四步对账闸把场内挂单清到 0 并核对/对齐本地与柜台净仓（残仓是否平清由你定）」→ 让 20:40 cron 正常执行重启（此时它重启的是一个场内无挂单、账实一致的干净状态，把 `kill -9` 的风险降到极低）→ 21:00 夜盘开盘后视 20018 情况用「方案 B」热调 EC `base_qty`。是否执行、残仓怎么处理，等你一句话授权。

---

## 2. 核心问题铁证详录（`CORE-01` ~ `CORE-14`）

> 阅读约定：每条按【级别与归类｜代码证据｜线上实证｜机制与影响｜修复建议与边界】展开。「归类」区分【新发现】【既往未闭环】【规则/修复回潮】【既有裁定暂缓】【框架外部限制】。凡建议触碰 `scripts/`、`src/TestUnits/` 或框架目录的，均明确标注需额外路径授权（策略源码改动限 `src/WtFutuCore/`）。

### CORE-01（P0）｜休市前撤单被自身补挂链当场重挂：`SECTION_BREAK` 每交易日自动制造跨休市 GFD 残留单

- **归类**：【新发现——本次 13:30 事故的真正上游自产源头】（用户暂缓的「启动清扫旧挂单」P0 项管不到它，因为这是**当前活着的进程自己挂出去的新单**）。
- **代码证据**：
  1. `StrategyCoordinator.cpp:845-874` `processSectionBreak`：进入窗口（如 MA 11:29:50 起，`sectionBreakSecondsBefore` 线上=10s）仅在 `!_section_break_active` 首次边沿置 `_section_break_active=true`、循环 `quoter->cancelAll(ctx)` 并撤 `ARBITRAGE`/`HEDGING` 源；**不修改 `_trading_state.phase/qphase`**。此后所有 break 内 tick 因 `if (!_section_break_active)` 为 false 直接走到 `:873 return true` 早退，**不再发任何撤单**。
  2. `FutuRuntimeOps.cpp:1059-1061`：`onOrderEvent` 对**任何来源**的 `isCanceled=true`（不区分是否 MM 单、不区分为何撤单）在实盘 `!_is_backtest` 下都调用 `requoteAfterFill(ctx, stdCode, now_ms, false)`；成交 `processTradeFill`（`:205`）也调用它。
  3. `StrategyCoordinator.cpp:1688-1750` `requoteAfterFill` 守卫清单：`HaltGate`/`canQuote`/`!isTradingHalted`（`:1700-1703`）、`isOrderSubmissionAllowed`（`:1710`）、`checkRateLimits`（`:1717`）、双边有效深度（`:1726-1728`）、500ms 节流（`:1746`）——**完全不检查 `_section_break_active` 或 `SessionPhaseManager::inSectionBreak`**。
  4. `isOrderSubmissionAllowed`（`StrategyCoordinator.cpp:912-924`）用**墙钟 HHMM** 调 `sessInfo->isInTradingTime(cur_hm, true)`；`bStrict=true` 只排除 `second_raw == cur_hm` 的整节尾分钟（如 `1130`），而 **11:29:50–11:29:59.999 墙钟为 `1129`，100% 判定允许发单**（`WTSSessionInfo.hpp:453-465`）。
  5. 撤单发出时 `cancelAll` 不会立即清空 `level.order_ids`（B+ 规则），但第一笔撤单 ack 回来时 `FutuQuoter::onOrder` 已从 `order_ids` 移除并 `recomputeLevelQty`（`level.qty` 下降），紧接着 `onOrderEvent` 调 `requoteAfterFill`：若此时 `getValidQuoteSnapshot` 深度 `< min_valid_qty`（`FutuModuleAssembler.cpp:261` 设为 `obligation_min_qty=10`）不满足 `has_valid_bid && has_valid_ask`，或者跨过节流窗口，则进入 `quoter->refreshQuotes` 把双边重新挂出。
- **线上实证（12-23 `Logs/Runner_2026-12-23.log` 逐字提取）**：
  ```text
  [2026.12.23 11:29:51 - info ] [SECTION_BREAK] CZCE.MA701 entering break window at 1129 (10s before section end), cancel all + pause quoting/arb
  [2026.12.23 11:29:51 - debug] [TraderEsunny] Order inserting ... OrderRef:20955 → buying  CZCE.MA701 quantity 1:  Opening long 1
  [2026.12.23 11:29:51 - debug] OrderRef:20956 → buying  CZCE.MA701 quantity 10: Opening long 10
  [2026.12.23 11:29:51 - debug] OrderRef:20957 → buying  CZCE.MA705 quantity 1:  Opening long 1
  [2026.12.23 11:29:51 - debug] OrderRef:20958 → buying  CZCE.MA705 quantity 10: Opening long 10
  [2026.12.23 11:29:52 - info ] [SECTION_BREAK] INE.ec2701 entering break window at 1129 (10s before section end), cancel all ...
  ```
  **`OrderRef 20955–20958` 四笔、手数 `1+10+1+10 = 22 手`（MA701 11 手、MA705 11 手）——与 13:30 事故复盘的「4 笔残留买单共 22 手」精确相等！** 11:29:51 发出后至午休结束再无任何对这 4 笔新单的撤单记录（因为 `_section_break_active` 已 true）。同期午休撤单被柜台以 `85002` 拒撤，部分单无法撤掉，随后 13:29:45 停进程、停机窗口内 22 手成交（见 §8.3 框架漏账链）。
- **为什么 `CANCEL_OK` 与 SOP 都防不住**：① 该 4 笔单是 break 撤单**之后**发出的，不在这轮撤单目标内；② 若运维脚本在休市窗口撤单，撤到 0 时 `CANCEL_OK` 只代表「查询那一刻无工作单」（`esunny_cleanup.cpp:429-442`），只要停机/工具重登窗口内旧单成交，`CANCEL_OK` 照常返回；③ 不修改代码，**每个交易日 10:14:50、11:29:50 都会自动再产生一批跨休市残留单**。
- **修复建议（纯策略层 `src/WtFutuCore/`）**：
  1. `StrategyCoordinator::requoteAfterFill` 入口硬加：`if (_section_break_active || (_risk_monitor && _risk_monitor->isCloseoutTriggered())) return false;`，并加调 `_phase_mgr.inSectionBreak`（用当前墙钟 HHMM+秒，不用滞后的 `tc.time_hms`）。
  2. `FutuRuntimeOps::onOrderEvent` 的撤单终态补挂只对「属于 MM quoter 且非策略主动撤销」的单触发（可用 quoter 维护一个「允许事件补挂」的原子布尔：进入 section-break/halt/closeout 时置 false，正常报价态恢复时置 true；所有事件补挂先查它）。
  3. `processSectionBreak` 在 break 活跃期每个 tick（或每 500ms 节流）对仍非空的 `order_ids` 做幂等撤单兜底（`cancelAll` 内有 B+ `tryMarkPendingCancel` 去重，不会重复发已 pending 的单），并处理撤单被拒（配合 CORE-07 的 `on_cancel_reject`）。
- **验证测试**：Mock `IUftStraCtx` 墙钟设 11:29:51，预置活跃买卖单 → 触发 break 进入 → 连续注入 `onOrder(isCanceled=true)` 与成交回报，断言 `11:29:50–11:29:59.999` 内 `stra_buy/stra_sell` 调用数为 **0**；`sectionBreakSecondsBefore` 配 10/30/60s 均通过；break 结束后正常恢复。

---

### CORE-02（P0）｜收盘平仓名实背离：anchor-delta 对冲冒充 `flattenPosition`，实盘反手开新仓；白盘 `COMPLETED` 锁相位使 20:40 cron 成为刚需

- **归类**：【新发现（语义冲突与状态机锁死）+ 既有「anchor-delta 对冲」设计的业务边界暴露】。
- **代码证据（下单标的与数量、完成判据、接口选择）**：
  1. `CloseoutOrchestrator.cpp:314-366` `executeHedge`：只读 `_portfolio->getNetDelta()`（`Σ(position-target)*hedge_ratio`），`abs(totalDelta)<0.01` 直接 `markCloseoutCompleted`；否则 `_deps.executor->start(ctx, _deps.anchor_code->c_str(), ...)` **只传 anchor 一个合约**。
  2. `CloseoutExecutor.cpp:184-194, 263-265, 330-335`：`_remaining = -net_delta / _hedge_ratio`，`batch_qty` 上限取 `|_remaining|`（**注释明写「不截断到 |anchor 持仓|，允许 close+open」**）；`:548-588` `submitHedgeOrder` 用 `_router->submitBuy/submitSell(ctx, _code, ...)` → `OrderRouter.cpp:70,110` 调 `ctx->stra_buy/stra_sell` → `UftStraContext.cpp:929,938` 传 **`bForceClose=false`** 给 `TraderAdapter::buy/sell`。
  3. `actpolicy.yaml` `default` 规则链为 `[close(limit:0), open(limit:0)]`：`TraderAdapter` 按**适配器账户持仓缓存可平量**吃 `close` 规则，剩下的 `left` 遇到 `AT_Open` 规则且 `!bForceClose` 时走 `openLong/openShort`（`WOT_OPEN` 开仓）。`CloseoutExecutor.cpp:553-560` 注释声称「在 CLOSEOUT 相位 MM 已停、无并发成交，**不会开新仓**」——**该安全假设不成立**：即使 `MM` 停报，非 anchor 合约持仓、anchor 持仓与组合 `net_delta` 不一致、以及超出 anchor 持仓部分都会触发开仓。
  4. 完成判据只看组合 delta（`CloseoutExecutor.cpp:269` `abs(_remaining)<0.5` → `complete()`）；非 anchor 合约从头到尾没有专属下单路径。
  5. **`closeOnly` 也救不了**：线上 `closeOnly=false`（`FutuConfigLoader.cpp:292`）；即便配 `true`，`applyCloseOnlyCap`（`CloseoutExecutor.cpp:408-427`）只把 `remaining` 截到 `|anchor position|`，若 `remaining` 与 `anchor_pos` 方向关系使 `remaining*anchor_remaining <= 0` 直接把 `remaining=0` → 立即 COMPLETED，非 anchor 腿仍留场。
  6. **白盘 `COMPLETED` 终态锁相位（对 MA 夜盘的致命副作用）**：
     - `FutuRiskMonitor.cpp:1131,1161` 夜盘与白盘 closeout 触发都要求 `state == IDLE`；
     - `CloseoutOrchestrator.cpp:105-137` `COMPLETED` 分支：只有 `is_night_closeout==true` 才 `resetCloseout()`；白盘完成（`is_night_closeout=false`）走 `:133-138`：**每 tick `enterCloseout()`（置 `TradingState.phase=CLOSEOUT`）+ `cancel_all_quotes` + `return true`，永不 reset**；
     - `StrategyCoordinator.cpp:652-656` 唯一 `exitToQuoting()` 条件要求 `night_closeout_done==true`（`FutuRiskMonitor.cpp:1036` 只在夜盘完成时置 true，白盘 `:1179` 置 false）且 `hhmm >= night_close_time`；
     - 结论：**不重启进程时，MA 自白盘 14:58 COMPLETED 起 `phase` 永远锁在 `CLOSEOUT`，今晚 21:00 夜盘不做市、22:58 夜盘 closeout 也因 `state != IDLE` 不触发**，直到下次进程重启。`night_closeout_done` 在白盘重置后，夜盘恢复还必须等到 `hhmm >= 2300` 的 tick（且 `tc.time_hms` 滞后一拍，见 `CORE-11`）。
- **线上实证（12-23 14:58 完整逐笔核对）**：
  - 14:58:01 MA：日志 `ASSESS: remaining=-2.00 lots (net_delta=2.0000)` → `EXECUTE round 0: SELL 2 @ 3131.00`（3131 幽灵限价成因见 §6.5）；`TraderAdapter` 日志原文：
    ```text
    Signal of selling CZCE.MA701 of quantity 2 triggered: Closing new long of quantity 1
    Signal of selling CZCE.MA701 of quantity 2 triggered: Opening short of quantity 1
    OnRtnOrder ... code=MA701 dir=S off=C ... state=7 match=1 (成交 1 手平多)
    OnRtnOrder ... code=MA701 dir=S off=O ... state=7 match=1 (成交 1 手开空)
    ```
    结果：MA701 由多 1 变成**空 1**；非 anchor `MA705` 的多 1 一手未动；随后 `COMPLETED: filled 2.0/2.0`。
  - 14:58:01–14:58:06 EC：日志 `ASSESS: remaining=5.00 lots (net_delta=-5.0000)`（14:05 恢复时 EC2701 为多 6/EC2612 空 1，到 14:58 策略本地组合 `net_delta` 已变成 `-5`：EC2701 空 4 + EC2612 空 1）→ 连续 5 轮 `BUY 1 @ 3866.50`：前 4 笔柜台日志 `Closing new short of quantity 1`（`off=T` 平空成交），第 5 笔被框架记成 `off=O` **新开 1 手多** → 结果 EC2701 由空 4 变成**多 1**，非 anchor EC2612 的空 1 一手未动；日志 `COMPLETED: filled 5.0/5.0`。
  - **收盘后实际持仓**（只读 `position.membin` 与 UiBridge 快照双重确认一致）：`MA701=-1 / MA705=+1 / EC2701=+1 / EC2612=-1`——**四腿两对跨期基差仓过夜，而 `Closeout` 状态为 `COMPLETED`、运维得到的是「收盘平仓完成」**。
  - 若持仓为 `MA701=0 / MA705=-6`：`netDelta=-6` → 会在原本 0 仓的 anchor MA701 上**新开 6 手多**，MA705 空 6 不动，毛仓从 6 翻倍到 12 手。
- **附加强平让位黑洞（同源 `isCloseoutTriggered` 语义滥用）**：
  - `RiskCoordinator.cpp:297` 与 `:462`：IRREVERSIBLE `forceFlatAll` 让位条件为 `isCloseoutFlattening() || isCloseoutTriggered()`；而 `isCloseoutTriggered()`（`FutuRiskMonitor.h:479-483`）= **`_closeout_state.state != CloseoutSub::IDLE`（包含 `COMPLETED` 白盘终态、`FAILED`、`FAILED_FINAL`）**。
  - 结果：一旦当天触发过 closeout，直到下次进程重启前，**所有非 closeout 路径的 IRREVERSIBLE `forceFlatAll` 都永久 defer 给一个已经完成或失败锁死、根本不会替它平仓的 closeout 状态机**。`forceFlat` 强平形同虚设（Esunny 当前 `preclose=0` 把强平降为 REVERSIBLE 暂时没有引爆它，换到 `preclose>0` 环境立即暴露）。
- **修复建议（策略层，涉及行为语义改变需用户拍板）**：
  1. **明确语义开关分离**：保留现有 anchor-delta 对冲作为独立命名模式（如 `closeoutMode: hedgeDeltaOnly`，默认关闭，文档明示只中和 delta、保留双腿），将 `flattenPosition: true` 实现为**逐合约真实平仓**：遍历 `getAllContractsSnapshot()`，对每个 `abs(position - target_position) > 0` 的合约独立按持仓方向发平仓单（每合约独立 inflight/轮次与盘口快照），全部目标合约净仓归零才算 COMPLETED。
  2. **只平不开原语**：平仓一律走显式平仓 offset（`OrderRouter::submitExitLong/submitExitShort` → `stra_exit_*` 固定 `WOT_CLOSE`/`WOT_CLOSETODAY`），并传正确今/昨标志（线上 MA、EC 在 `commodities.json` 中 `covermode=0` `CM_Cover` 不区分平今昨；对 `CM_CoverToday` 品种按今/昨可平拆分，缺今/昨缓存时宁可拒单告警也不转 `WOT_OPEN`），彻底切断 `AT_Open` 转换。
  3. **状态与相位复位解耦**：`forceFlat` defer 与撤单豁免只用「真正在活跃平仓」的状态（`isCloseoutFlattening()` 或 `state==TRIGGERED/RETRYING` 活跃执行子集），禁止用 `state != IDLE`；白盘 closeout COMPLETED 后只设 `day_closeout_done=true` 防当日白盘重触发，**在进入下一交易时段（如 MA 21:00 夜盘）时自动 `resetCloseout()` 并在无其他风控 halt 时 `exitToQuoting()`**——让 MA 夜盘不再依赖 20:40 cron 重启解锁。`phase` 恢复判定用 `SessionPhaseManager` 是否处于有效交易 section，而非 `hhmm >= night_close_time` 数值比较。
- **风险与验证**：改为逐合约真平后，回测/实盘 closeout 订单流会明显变化（正是修复目的），需 `_ec_5d` A/B 与用户确认；新增单测三组持仓 `(EC2701=6, EC2612=-1)`、`(MA701=0, MA705=-6)`、`(MA701=10, MA705=-10)` 驱动完整 closeout，断言**只对原持仓合约发反向平仓单、累计发单不超原持仓、最终各合约持仓均为 0 才 COMPLETED**；另测白盘 COMPLETED 后推进到 21:00 无需重启即可恢复报价（仅无其他 halt 时）。

---

### CORE-03（P1，资金与可用性影响近 P0）｜EC 60 秒 `ERROR-PAUSED` 死循环：`on_entrust(true)` 实盘不存在 + 计数试探不衰减 + 阈值无闩锁 + 拒单假撤补挂自激

- **归类**：【新发现机制闭环（框架契约 + 策略状态机）+ 既往未闭环（`ORDER_TO_ACK`/`bSuccess` 假接线）+ 配置量纲失配】。此处纠正审计前给用户的判断（此前称 EC 只是「少量 20018 拒单噪声」不准确）。
- **框架契约真值（实证）**：`src/WtUftCore` 内唯一调用策略 `on_entrust` 的位置是 `src/WtUftCore/TraderAdapter.cpp:1596`：
  `sink->on_entrust(localid, stdCode.c_str(), false, err->getMessage());` —— **恒传 `false`，全框架实盘没有任何地方调用 `on_entrust(true)`**（只有回测 `src/WtBtCore/UftMocker.cpp:665,705,766,827` 发 `true`）。
  因此 `FutuRuntimeOps.cpp:853-886` 的 `if (bSuccess)` 分支（含 `_order_error_count=0`、`recordOrderToAck`、`quoter->onEntrustAck`、`tryResumeFrom(ERROR)`）**在实盘 100% 是死代码**：
  - `_order_error_count` 在实盘只剩**成交**（`FutuRuntimeOps.cpp:357`）与启动 session 清零，**正常挂单成功回报不清零**（AGENTS §24 第⑤条「正常回报清零」认知与代码不符）。
  - `ORDER_TO_ACK` 延迟实盘**零样本**（不是优化不到位，是根本没数据喂入）。
- **拒单双回调穿透为「假撤单」**（使计数与补挂雪上加霜）：
  - 易盛 `OrderState='8'`（FAIL）：`src/TraderEsunny/EsunnyOrderTracker.h:72-100` 首次 FAIL 返回 `notifyInsertFail=true` **且** `pushOrder=true`（`onInsertReject` 去重保证 `on_entrust(false)` 总共只发 **1 次**，不是 2 次——这一点已核实排除误报）；但 `pushOrder=true` 会把该 FAIL 单经 `wrapOrderState`（映射成 `WOS_Canceled`）发 `m_Sink->onPushOrder`（`TraderEsunny.cpp:2207-2236`，虽 `setError(true)`，下游 `TraderAdapter::onPushOrder` 不滤 `isError`）→ `TraderAdapter.cpp:2151-2154` 向策略再发一次 **`on_order(isCanceled=true, leftQty=未成交量)`**。
  - 策略收到这笔迟到的 `on_order(isCanceled=true)`：① `FutuRuntimeOps.cpp:990-991` `recordCancel()` **把拒单计入撤单滑窗**；② `:1059` 触发 **`requoteAfterFill` 对被拒一侧补挂新单**；③ arb tag 未被 `finalizeOrder` 清掉还可能再触发 `onLegCancelled`。
  - 另外 `TraderAdapter` 的 `_undone_qty` 计数存在多处失真：`onRspEntrust`（`:1559-1562`）用**全合约聚合未完成量 `_undone_qty==0`** 判 `dupNotify`（同合约有其他挂单在途则重复拒单全穿透、桶归零则吞掉真实首拒）；`onPushOrder`（`:2021-2034`）在订单去重前且不查 `isKnownLocalId` 就 `updateUndone(-qty)` → 与 `onRspEntrust` **双扣 `undone` 可扣成负数**。
- **策略状态机三处放大**：
  1. `FutuRuntimeOps.cpp:931` `if (_order_error_count >= threshold)` **没有 `qphase != ERROR` 闩锁**：已在 ERROR 态的每笔新拒单都重刷 `_quoting_paused_since = now`（退避起点不断顺延）、再 `setQuotingPhase(ERROR)` 和全撤 `quoter->cancelAll`。
  2. `UftFutuMmStrategy.cpp:822-838` `handleQuotingAutoResume`：退避 `shift` 直接用累计 `_order_error_count`（≥5 恒封顶 60s，回不到注释说的初始 10s）；试探恢复 `tryResumeFrom(ERROR)` **不清也不衰减 `_order_error_count`**（注释原话「试探性恢复: count 不衰减保留真实历史」）→ 恢复后第一笔新单被拒，`count` 再 +1 立刻 ≥ threshold 又打进 ERROR（每 60s 一次循环）。
  3. **保证金量纲与配置失配（上游根因，策略不解析错误码）**：`INE.ec` 乘数 **50**（`pricetick=0.5`），价 ~3866 → **单手名义 ~19.3 万元，是 MA（~3.4 万/手）的 5.7 倍**；但两策略配了相同 `baseQty=10`，L0 scout 1 手 + L1 义务 10 手使单边每合约挂单约 11 手（EC 单边每合约名义 ~210 万挂单量，双合约双向叠加）。仿真账户保证金预算扛不住，触发大量资金不足拒单（柜台异步 `20018` 回报走正常 `localid` 的 `on_entrust(false)`——**与 CORE-08 的 `UINT_MAX` 同步拒发无关**）。`IUftStraCtx` 也没有账户可用资金查询接口（`TraderAdapter::onRspAccount` 不缓存资金内容给策略），按规则策略层不能也不应靠解析错误码应对。
- **线上实证**：
  - 14:05–15:33 约 88 分钟：`futu_mm_ec_live` `Order FAILED` **2,040 笔**、`ERROR-PAUSED` **42 次**、`Quoting auto-resumed` **40 次**；`futu_mm_ma_live` 同期三项**全为 0**。
  - 时间序列：`14:11:09 (count=1000/1000)` → `14:12:14 (count=1001/1000)` → `14:13:15 (count=1002/1000)` 每约 60 秒一次；14:15/14:25 `[PERF] halt-gate mode=legacy reasons=QPHASE_ERROR`；14:08 段还可见大量 `order error below threshold, counting only (no ERROR pause) (611/1000)`。全天日志 `Order placing failed` 系列 11,470 行（其中约 390 行为 `85002` 拒单集中 09 时 210 行、10 时 180 行，其余主要是 20018 多行重复打印）。
- **影响**：EC 自 14:11 起陷入「每 60s 试探发一轮 → 被拒 → 再撤停 60s」状态，有效报价覆盖率趋近于零；同时拒单被误当撤单每 500ms（`requoteAfterFillMinIntervalMs`）持续补挂被拒方向，进一步推高柜台报撤压力与账户聚合未完成量失真。
- **修复建议**：
  - 【纯策略层，合规（只用回调类型与 `localid`，绝不读错误码/文本）】
    1. `FutuRuntimeOps::onEntrust`：先无条件做通用资源清理（quoter 死 id 清理、`finalizeOrder`、清 arb pair tag），再处理 `RISK_HALTED`（仅跳过 `_order_error_count++` 与相位切换）——顺带修复 `FutuRuntimeOps.cpp:845-851` `qphase==RISK_HALTED` 早退漏 `finalizeOrder` 导致 closeout 死单在 Router 活跃表永久卡 inflight 的问题（维度 2 与维度 4 独立发现的同一缺陷）。
    2. 策略内维护有界 FIFO 拒单 `localid` 集合（如 4096 容量）：`onEntrust(false)` 记入；`onOrderEvent` 遇到 `isCanceled=true` 且命中该集合时按「拒单伴生终态」幂等处理：**跳过 `recordCancel`、跳过 `CANCEL_TO_ACK`、跳过 `requoteAfterFill`、不重复触发 arb 残腿回调**（框架长期正解见 §9 批次 5：`TraderAdapter::onPushOrder` 对 `isError()` 不伪装撤单且不双扣 `undone`，`dupNotify` 改按 `localid`）。
    3. 阈值进入加闩锁：`if (_order_error_count >= threshold && _trading_state.qphase != QuotingPhase::ERROR)` 才设置 `_quoting_paused_since`、切相位与全撤；已在 ERROR 期只累计不打断退避起点。
    4. 退避用独立连续熔断次数 `_error_pause_streak`（连续熔断轮数，正常报价/成交稳定后清零）计算 `shift`；试探恢复时给半开额度而非裸恢复全量双边（例如试探期只允许单合约/限小手数试单，或把 `_order_error_count` 设回 `threshold-1` 使再拒 1 笔即重进完整退避，且退避时长按 streak 递增而非瞬间 count=1001 连撞）。
    5. 清除死分支误导：将 `onEntrust` 成功分支改为在 `onOrderEvent` 首次见到 MM 单的合法回报时更新「首 ack」指标与（经用户裁定后）计数恢复语义；明确注释 `on_entrust(true)` 仅回测 mocker 会发。
  - 【纯配置/热参缓解（无需改代码，可立即见效）】EC `base_qty` 热参降到 1~2（须用户授权），降低单笔冻结手数与名义敞口；`orderErrorThreshold` 不宜盲目再调高掩盖问题（它是通用故障保险丝），根本在尺码与保证金预算匹配。
- **验证**：① 模拟 `on_entrust(false)` + 迟到 `on_order(isCanceled=true)` 序列，断言只计 1 次错误、0 次 `recordCancel`、0 次补挂；② 连续 1050 次拒单断言 `_quoting_paused_since` 只在首次进 ERROR 时写一次；③ `RISK_HALTED` 下拒单断言 Router/tracker/quoter 槽全清且 count 不涨。

---

### CORE-04（P0，换库/回滚时引爆）｜跨版本单 `.so` 回滚/拼装触发 vtable 越界与类大小错位，ABI 预检脚本查错接口方向恒放行

- **归类**：【新发现（vtable 插槽位移实证）+ 既往未闭环（1048B 成对部署铁律与危险构建脚本）】。
- **三层 ABI 地雷（二进制 `readelf -rW`/`objdump` 实证）**：
  1. **`UftStrategy` vtable 中间插槽（不是末尾追加）**：`src/Includes/UftStrategyDefs.h:161-174` 中 `on_cancel_reject`（`:168`）由 `11ed19c0`（12-20 22:56）插入在原本最后一个虚函数 `on_params_updated` **之前**，使 `on_params_updated` 从 `vptr+0xa0` 后移到 **`vptr+0xa8`**。
     - 线上 `libWtUftCore.so` 的 `UftStraContext::on_params_updated` 反汇编：`mov 0xa8(%rax),%rax ... jmp *%rax`（读 `+0xa8`）。
     - 线上 `libWtFutuCore.so` 的 `readelf -rW` vtable：`vptr+0x98`=`on_entrust`、`+0xa0`=`UftStrategy::on_cancel_reject`（基类空实现，策略未覆写）、`+0xa8`=`UftFutuMmStrategy::on_params_updated` —— **二者当前匹配**。
     - **引爆方式 A（单库回滚）**：按运维手册常规做法只回滚 `libWtFutuCore.so` 到 `11ed19c0` 之前的备份（例如 `AGENTS.md` 提过的 `.bak_20261113_b194` 或任何 12-20 晚之前的 `.so`），同时保留新的 `libWtUftCore.so`：旧策略 vtable 在 `+0xa0` 是 `on_params_updated`，而 `+0xa8` **已超出旧 vtable 有效项末尾**（落到 `.rodata` 相邻数据/下一个表头指针）→ 一旦触发 `on_params_updated`，`jmp *%rax` 跳到数据值当代码执行 → SIGSEGV 或任意代码执行；撤单拒回调则落到旧 `on_params_updated` 上。
  2. **`ITraderSpi` 新增 slot 18 `onRtnRfq`（期权 RFQ 提交引入）**：当前 HEAD `src/Includes/ITraderApi.h` 的 `ITraderSpi` 末尾追加了 `onRtnRfq`（slot 18，偏移 `0x90`），`ITraderApi` 末尾追加 `quoteInsertRfq`（slot 22）——都是**末尾追加，旧槽位零平移**（同树全量编完全自洽）。
     - 线上 `libTraderEsunny.so`（`5b03d01f`）是 `26f7b758` 基线，二进制内 `OnRtnEnquiry` 字符串为 **0**，不调 slot 18；线上 `libWtUftCore.so` 的 `TraderAdapter` vtable 也是 18 槽。当前自洽。
     - **引爆方式 B（只换新插件不换引擎）**：用当前 master HEAD 编出含 `OnRtnEnquiry` 实现的新 `libTraderEsunny.so` 单独替换线上旧库（保留旧 `libWtUftCore.so`）：当收到询价推送时，新插件执行 `call *0x90(%rax)` 调 `ITraderSpi` slot 18，而旧 `TraderAdapter` 对象 vtable 末尾没有这一槽 → 越过 vtable 末尾读相邻数据为函数指针调用 → **崩溃**（易盛柜台若向该账号推送期权询价/协议广播即触发，无需人工调用）。
  3. **`sizeof(TraderAdapter)=1048(0x418)`**：`WtUftRunner.cpp:330` 在**可执行文件内** `new TraderAdapter()`；类大小从 904 变 1048 发生在 `11ed19c0`（已在 `26f7b758` 内），线上 `WtUftRunner` 与 `libWtUftCore.so` 当前都是 `0x418` 一致。若单独换其中一个含不同布局的版本，`WtUftRunner` 内嵌对象会被 `libWtUftCore.so` 方法越界读写 144B。
  - 已排除误报：`handleCancelReject` 返回类型改动是私有非虚函数，不改 vtable 与成员布局（符号不含返回类型）。
- **脚本与构建链把地雷放大成高概率事故**：
  - `scripts/deployment/esunny_cleanup/build.sh:47-54` ABI 预检：`HDR_HAS_RFQ` 看 `ITraderApi.h` 有没有 `quoteInsertRfq`，`SO_HAS_RFQ=$(nm -D -C "$TRADER_SO" | grep -c quoteInsertRfq)` 查插件动态符号表。
    - **方向完全反了**：清场工具 `esunny_cleanup.cpp` 继承的是 `ITraderSpi`（**工具实现 SPI 回调给插件调**，风险面在**清场工具自己 vtable 的 slot 18 是否够长**），而预检查的是 `ITraderApi`（**插件实现 API 给工具调**）的 `quoteInsertRfq`；末尾追加 `ITraderApi` 虚函数根本不影响旧槽位。
    - **`nm -D` 恒查不到**：清场工具调 `ITraderApi` 虚函数走 vtable 偏移不产生 `quoteInsertRfq` 导入符号；即便插件实现了 `TraderEsunny::quoteInsertRfq`，visibility hidden 或 strip 后 `nm -D` 也是 0（实测线上 `libTraderEsunny.so` `nm -D | grep -i rfq` = 0）。结果预检在「错配组合」上**恒报 `symbols=0` 放行（假阴性）**。
  - `dist/WtRunnerFutu/rebuild_release.sh`（本地工作副本中的旧脚本）：在 **drvfs `/mnt/d`** 增量 `make WtFutuCore WtUftRunner WtUftCore`（混合 ABI `.o` 风险 + 把 master 期权改动编进框架库）、只编 3 个目标不编 Esunny 插件、往 `$DIST/bin/` 旧路径**原地 `cp` 覆盖**运行中 inode（`SIGBUS` 风险）。
  - `scripts/deployment/deploy-futu.sh`：已入 git 但面向旧 `bin/lib/conf` 布局（虽顶部加了警告注释），默认 Debug、非原子 scp、不钉框架基线，且**硬编码生产 IP 与明文 SSH 密码（见 §5.3）**；`manage_linux.sh` 强拷 Debug、`make || true` 吞错、删 `parsers/traders` 改软链毁自包含布局。
  - `start.sh` 中 `LD_LIBRARY_PATH` 把 `uft/` 放在根目录前：`uft/libWtFutuCore.so` 本身依赖 `libWtUftCore.so`，若有人误在 `uft/` 下放了旧 `libWtUftCore.so` 会遮蔽根目录新库。`libWtFutuCore.so` 的 RUNPATH 还含 `/root/build/u2rel/...` 构建路径。
- **修复建议**：
  - 【脚本/部署层，无需改框架 C++ 即可根治风险】建立 `scripts/deployment/build_futu_release.sh`（Linux 原生 fs 构建，需授权该目录）+ **5 件套不可分版本包**：把 `WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`libTraderEsunny.so`、`libParserEsunny.so` 及 manifest（git commit、编译 flags、每个文件 sha256、`sizeof(TraderAdapter)`、关键 vtable 槽偏移清单）打成一个只读目录，部署采用**新目录解包 + 原子软链切换**（停进程确认退出后再切软链，绝不在运行中覆盖 inode）；回滚只能**整包回滚**。运维手册回滚章节加红字：禁止 12-20 前后的策略 `.so` 与引擎库单库混用，禁止含 RFQ 新插件配旧引擎库。
  - 修 `esunny_cleanup/build.sh` 预检：不要查 `nm -D`；正确做法是清场工具直接从**目标运行插件同一 git ref** `git archive` 取 `ITraderApi.h` 基线头编译，或用 `objdump -d` 检查插件 `OnRtnEnquiry` 是否含 `0x90` vtable 读取特征与工具 SPI 槽位数对齐。
  - 长期框架正解（需用户授权且**必须整包 5 件套全量重编**，不能只换引擎库）：将 `UftStrategyDefs.h:168` `on_cancel_reject` **移到 `on_params_updated` 之后末尾追加**，恢复向后兼容旧策略插件；`UftStrategy` 改动后所有策略 `.so` 同树重编。
  - 清理/封印误导脚本：`deploy-futu.sh` 删除默认 `REMOTE_PASS` 与默认 Debug 直推，标注仅限旧布局或移入 archive；本地 `dist/WtRunnerFutu/rebuild_release.sh` 加禁用提示或重写；`CMakeLists.txt` 清理 RUNPATH 并 `file(GLOB ... CONFIGURE_DEPENDS)`。

---

### CORE-05（P1，1 行注释引发的 O(t²) 性能与锁退化）｜`UnifiedOrderTracker.cpp:452` `_active_indices_buf.clear()` 被注释吞掉

- **归类**：【规则/重构回潮（11-13 引入）——本次性能审计与主审计线、业务审计三路独立发现】。
- **代码证据（逐字节核验）**：`src/WtFutuCore/UnifiedOrderTracker.cpp:450-470`：
  ```cpp
  // Create snapshot of active order indices
  // §20.7-S2: 按合约索引直取 (槽位升序 = 原全扫的相对顺序); code 为空
  //   (无实际调用方) 回退原全扫路径, 语义不变。    _active_indices_buf.clear();
  const auto codeIt = _active_by_code.find(code);
  if (!code.empty() && codeIt != _active_by_code.end()) {
      for (uint32_t i : codeIt->second) {
          const UnifiedOrderInfo& order = _orders[i];
          if (order.isActive() && !order.isPendingCancel())
              _active_indices_buf.push_back(i);
      }
  } ...
  for (size_t idx : _active_indices_buf) { UnifiedOrderInfo& order = _orders[idx]; ... }
  ```
  `_active_indices_buf.clear();` 位于 `//` 注释之后，**永远不执行**。`UnifiedOrderTracker.h:677` 声明该成员 vector；`UnifiedOrderTracker.cpp` 全文仅 `:452`（注释内）、`:458`、`:464`（push_back）出现，`:467` 注释甚至写「`code` 非空但无活跃单：`_active_indices_buf` 为空」——注释假设了 clear 存在；`clear()`（`.h:619-638`）也未清它。`git blame` 确认由 **`29b40aa29`（2026-11-13 22:12:58，§20.9 批 1–4 合批提交）** 引入。
- **机制与后果（三重危害）**：
  1. **时间与内存随会话时长平方级增长**：该函数在 `processAutoCancel`（`StrategyCoordinator.cpp:1514`）中对每个通过早退的合约 tick 调用一次。每次把本合约所有活跃非 pendingCancel 下标 push 进 vector，**从不清理**。假设实例每秒合计 20~40 次调用、每次 2~4 个活跃单，vector 每小时净增 **15 万~58 万个 `size_t`**；第 k 次调用扫描长度 ∝ k。一整天 8 小时可达数百万至千万级下标（数十 MB 堆块 + 扩容 realloc），每 tick 全程**持有 tracker `_lock` 递归自旋锁**遍历它。
  2. **循环访问过期/复用槽位，跨合约污染**：`_orders` 槽位下标会被回收复用，vector 里累积的旧下标今天指向的是**别的合约刚挂上来的新活单**——所以每次 `checkAutoCancel` 不是只跳过死槽，而是把同一批活单重复处理几十上百次；一旦首次把某单标记 STALE/pendingCancel（`:506`），后续重复下标才被 `:473` 跳过（所以**不会一次发 N 笔重复撤单**，这点已核实排除误报，但扫描和 cache miss 成本照付）。
  3. **跨合约用错 `mid`/`tickSize` 判 STALE 延寿**：`:492` `price_deviation = std::abs(order.price - currentMid) / tickSize` 中，`order` 是历史下标指向的**其它合约**的单，`currentMid`/`tickSize` 却是本次调用合约 `code` 的——导致本应享受近 mid 延寿（10s→15s）的报价单在跨合约调用中被错误撤掉，推高报撤比并破坏报价稳定。
  - 单测没抓到的原因：既有 B+ 单测多为单合约、短轮次或单很快进入 pendingCancel/untrack 的用例，掩盖了多合约交替长跑累积。
  - **与线上延迟的吻合**：线上每次重启后该 vector 清零（cron 8:40/20:40 每天重置），14:05 重启后到 14:30–14:55 已运行半小时以上，正好处于累积显著上升段——对应我们实测的 5 分钟 KPI 其中一路 `t2q_p99` 达 **1.0–1.8ms**（`max_p99` 涨到 1.93ms）。维度 5 本机微基准连接真实 `.so` 实测：4 个活跃单下，预调用 0 次单次中位 **0.199µs**，预调用 500/2500/5000/10000 次后升至 **2.63 / 11.27 / 21.72 / 85.37µs**（连续多合约模拟后段批次均值达数百 µs）。
- **修复建议（策略层）**：删除 `_active_indices_buf` 中转缓冲（或最小改法把 `.clear()` 拆到独立一行）。推荐直接遍历：`code` 非空且 `codeIt` 有效时直接 `for (uint32_t i : codeIt->second)` 遍历本合约索引做原循环体检查（与原逻辑「正确 clear 后」逐比特等价，还省一次 vector 拷贝）；`code` 为空才走全表兼容扫描；并在 `clear()` 中补齐清理所有复用 buffer 成员；内层循环加 `if (!code.empty() && order.code != code) continue;` 防御性核对。
- **验证**：A/B 两合约不同 `mid` 交替调用 `checkAutoCancel` 100,000 次，断言耗时斜率为 0、B 合约 STALE 不被 A 拍影响；`test_order_slot_bplus.cpp` 全过；重编 `.so` 后同步重编 `TestUnits` 全量跑。

---

### CORE-06（P1）｜`ParserEsunny` 不填 `quote.volume` 致实盘 VPIN 全死、稀释综合毒性分；LeadLag 时间戳恒 0 跨休市守卫失效

- **归类**：【框架通道移植缺口 + 策略输入契约未做启动自检】。
- **证据链**：
  1. `src/ParserEsunny/ParserEsunny.cpp:355` 只有 `quote.total_volume = (uint32_t)(info->QTotalQty + 0.5);`，**全文件没有给 `quote.volume` 赋值**；`WTSTickStruct` placement new 每次 memset 清零 → `tick->volume()` **确定为 0.0**（不是脏内存，已排除脏值怀疑）。对照 `src/ParserCTP/ParserCTP.cpp:300-315` 在 12-04 专门补了 `quote.volume = tickVolume` 差分，且其注释明写「leaving WTSTickStruct::volume zero silently disabled…」——**该补丁漏移植到 Esunny**；`ParserAdapter`/`WtUftEngine`/`WtUftTicker` 均不补 `volume`。
  2. 策略 VPIN 消费点：`PredictiveToxicity.cpp:130-132` `double qty = tick->volume(); if (qty <= 0) return;` → 每 tick 直接 return，VPIN 桶永不闭桶，`vpin_ready` 恒 false、`vpin` 恒 0；独立 VPIN 触发条件 `vpin_ready && vpin > vpin_threshold` 永不成立 → **`vpinThreshold: 0.60` 旋钮 100% 失效**。
  3. 权重稀释与数学上界证明（代入线上实配 `coordinator_ma/ec.yaml`：`vpinWeight: 0.5`、`adverseThreshold: 0.80`、`selfTradeWeight: 0.4`）：
     - `PredictiveToxicity.cpp:210-213` 在 `!vpin_ready` 时不重归一权重：`combined_score = 0.5 * 0 + 0.5 * alpha_toxicity`；
     - `alpha_toxicity` 严格 ∈ `[0,1]`（各分量均经 `clamp`/`tanh`/比例归一在 0~1 内）→ `combined_score ≤ 0.5`；
     - `ToxicFlowDetector.cpp:147-155`：`toxic_score = 0.6*combined + 0.4*decayed_score`（`decayed_score = adverse_ratio*confidence ≤ 1`）→ `≤ 0.6*0.5 + 0.4*1.0 = 0.7`（样本不足 3 时更只有 ≤0.5）；extreme 兜底 `max(toxic_score, extreme_signal*0.8)` 中 `extreme_signal ≤ 1` → **`toxic_score ≤ max(0.7, 0.8) = 0.8`**；
     - 判定为 `toxic_score > adverse_threshold`（`:158`）且线上 `adverseThreshold=0.80` → **`is_toxic` 在线上 Esunny 配置下严格数学恒 false（连一次都不可能触发）**。
     - 但 MARKET 波动暂停（`RealizedVol` EXTREME）与 L0/L1 触板政策**不依赖毒性分**，仍在工作；当前用户历史本意也是把误触毒性压钝——所以**这并未突然让原本有效的 VPIN 保护消失**，真正的危害是：**配置里写的 `vpinThreshold: 0.60` 是个死旋钮**（以后想靠调低它开保护完全无效）、回测（VPIN 有值）调参结论外推不到实盘、且每 tick 仍在付毒性门面 `analyze`、锁与 `SelfTradeCalibrator` 计算成本。
  4. 同一 `volume=0` 根因伤及 LeadLag 策略接线：`UftFutuMmStrategy.cpp:890-892` `handleLeadLagPush`：
     `uint64_t ts = tick->volume() > 0 ? actiondate*1e9 + actiontime : 0;` → 实盘 `ts` 恒传 **0** 给 `updateLeadContract`，使 `LeadLagSignalSource.h:148` 的跨休市 5s 间隙守卫永不触发（午休前旧 `last_mid` 与午后开盘价的大跳变直接进 LeadLag 样本窗，线上 LL 权重约 0.05，影响中等偏小）。
- **修复建议（先观测后激活，绝不直接把死模块突然全开硬停）**：
  - 【策略层，不改框架也可先修】① LeadLag 时间戳去掉 `tick->volume()>0` 条件，直接传与主时钟一致的线性毫秒（如 `futu::replayMsFromTick(tick)`，修完 `FutuTime.h` 后）或当日 ms。② VPIN 量源兼容：在 `PredictiveToxicity`/`ToxicFlowDetector` 按合约缓存上次 `totalvolume()`，仅当 `volume()<=0 && totalvolume()>0` 时用按合约差分（首帧/回落重置基线 qty=0 防 uint 下溢），并修正 `!vpin_ready` 时 `combined_score` 权重按 alpha 归一（不凭空稀释一半）。③ 修正后用**只记录观测指标/日志的 shadow 模式跑 1 个交易日**，看真实 VPIN 与 `combined_score` 分布（尤其 p99），再与用户校准 `vpinThreshold`/`adverseThreshold` 决定是否开启硬停报——避免一修好就按未经实盘检验的 0.60 频繁熔断。
  - 【框架层待授权】`ParserEsunny.cpp:355` 仿照 `ParserCTP` 按合约差分填 `quote.volume`（注意：这会直接激活 VPIN，必须与上述阈值校准同步灰度，不能当纯性能/字段补丁静默上线）。
- **验证**：`volume=0, totalvolume` 递增序列单测断言桶正常闭合并算出合理 VPIN；若决定保持毒性关闭，则显式把 `toxicityDetector.enabled: false` 并关掉无用的校准重分析以省 CPU，同时在文档写明 VPIN 在 Esunny 依赖 `volume` 的现状。

---

### CORE-07（P1）｜撤单托管链在关键窗口停摆与永久放弃、`on_cancel_reject` 空转、撤单被拒合约级断链

- **归类**：【既往未闭环（撤单拒契约接入半截、批 C 闩锁）+ 新发现（重试停摆窗口与强清槽链）】。
- **代码证据（多环节叠加）**：
  1. **撤单重发在关键时段被 `processTick` 早退跳过**：
     - MM tracker 的 `checkAutoCancel`（B+ 超时重发/zombie 重探）与 `OrderRouter::escalateStaleCancels` 都在 `processAutoCancel`（`StrategyCoordinator.cpp:1507-1655`）内；
     - `processTick` 在以下情况提前 `return`，**完全到不了 `processAutoCancel`**：
       - Stage 0 closeout `processTrigger` 返回 true（`:592-606`：除 `DRAINING/ASSESSING/EXECUTING/RETRYING` 外还额外跑了 `checkRisk`，但对 `TRIGGERED`、`FAILED`（含 `FAILED_FINAL`）、白盘 `COMPLETED` **连 `checkRisk` 都不跑**）；
       - Stage 0.5 `processSectionBreak` 为 true（`:614-617`，覆盖整个 11:30–13:30 午休、10:15–10:30 小节休市以及 break 前窗口）；
       - `preCheck` 返回 false（`:621`）：包括 `isCloseoutTriggered()` 为 true（`state != IDLE` 的所有非 IDLE 态）、频控 `!checkRateLimits()`、单边盘口 `bid1<=0 || ask1<=0`（`:961-975`，注释自认锁板残留单）与非交易时段；
       - `checkRisk` 返回 false（`:669-677`）：所有 `isTradingHalted()` 未恢复态（REVERSIBLE/IRREVERSIBLE halt 期间）。
  2. **router 撤单 3 次后永久放弃且忽略 `stra_cancel` 返回值**（`OrderRouter.cpp:323-355`）：
     - `cancelAllBySource`（`:233-252`）只在 `!info.pending_cancel` 时发撤单，之后完全依赖 `escalateStaleCancels` 重发；
     - `escalateStaleCancels` 每次调 `ctx->stra_cancel` **不检查返回 bool**，即使同步失败也 `++info.cancel_retries`；达到 `max_retries` 后设 `cancel_escalated=true` 打一条日志并 **永久 `continue` 不再发撤单**（注释写「reconcile on channel-ready」，但 `onChannelReady` 实际根本不撤 router 这些单）。
     - `FutuQuoter::cancelAll/cancelSide` 调 `cancelLevelOrders` 不传 `now`（默认 `0`）导致 tracker `cancel_time=0` 漏掉 `CANCEL_TO_ACK`；`cancelLevelOrders` 中 `stra_cancel` 返回 false 也照样 `recordCancelSent` 并保留 pending 状态等待超时。
  3. **框架撤单拒契约接到策略门口断掉**：
     - 框架链完整：`TraderAdapter::handleCancelReject`（`:2419-2502`）分类 `WCRT_ALREADY_TERMINAL` / `WCRT_REJECTED_LIVE` / `WCRT_UNKNOWN` 后 `sink->on_cancel_reject`（`:2499`）→ `UftStraContext.cpp:692-698` 经 `is_my_order` 调 `_strategy->on_cancel_reject(localid, type)`。
     - **策略未覆写 `on_cancel_reject`**（`UftFutuMmStrategy.h:324-327` 只有 `on_entrust` 等；线上 `.so` vtable `+0xa0` 经 `readelf -rW` 实证指向 `UftStrategy::on_cancel_reject` 基类空函数）；`UnifiedOrderTracker::clearPendingCancel`（`UnifiedOrderTracker.h:439`）全仓零调用者。
     - 结果：柜台明确告诉你「撤单被拒、单子还在场上活着」（`REJECTED_LIVE`）时，策略 **既不解除 `pending_cancel` 也不立刻重撤**，只能干等超时重试（而超时重试在 halt/break/closeout 窗口又被第 1 点跳过）→ 单永远卡在「以为正在撤」的状态。
     - 网关侧另有一处过度去重：`TraderEsunny/EsunnyOrderTracker.h:81-89` 对 `OnRtnOrder` 的撤单被拒用 `cancelRejectNotified` 做**整单生命周期只通知一次**，违反 `ITraderApi.h:187`「允许重复上报，下游必须容忍」契约（`OnRspOrderDelete` 通道不去重）。
  4. **同步撤失败却强清槽/假日志**：
     - `FutuRuntimeOps.cpp:465-470` `onChannelReady` zombie 清扫：`ctx->stra_cancel(oid);`（同步失败框架 0 回调）后不查返回值直接 `quoter->onOrder(ctx, oid, true, 0, 0, 0)` **强清 quoter 与 tracker 槽**——单若还在场上，策略已彻底遗忘它，成为场内无人管理的活敞口；
     - `FutuRuntimeOps.cpp:1117` 一带 `onChannelLost`：TD 已断线时撤单全部同步失败返回 -1，却打 `"all orders cancelled"` 日志误导复盘。
  5. **槽位与 tracker 失配永久 wedge（B+ 残余缺口）**：`processTradeFill` 全成时先调 `_order_tracker->untrackOrder(localid)` 从 tracker 移除 id，若随后的终态 `on_order` 丢失（易盛断连/重连不回放 `on_order`，`TraderAdapter::onRspOrders` 只重建适配器 `_orders` 不调 sink），`level.order_ids` 里留着该 id 但 tracker 已查无此 id：① `sideNeed` 每次查它 miss 判定 need 撤/重挂；② `cancelLevelOrders` 里 `tryMarkPendingCancel` 对不在 `_order_index` 的 id **返回 false** → 不发撤单也不从 `order_ids` 移除 → 该档位**永久不再挂新单**（`level.qty` 又归零导致深度无效反复空跑 `requoteAfterFill`）；③ `onChannelReady` 只清 tracker 内 zombie 列表也清不到它。若该 id 实际仍在交易所存活（撤终态丢单），则成为策略既不能挂也不能撤的活孤儿单。
  6. **zombie 闩锁 PERSISTENT 后无复活**：`StrategyCoordinator.cpp:1576-1619` 超过 `maxHoldMs`（默认 120s）后停 reprobe，300s 只打一次 `PERSISTENT` 日志（不外送），若 ack 永久丢失停报可持续数小时（11-09 ec2611 停 3.3h 同型）；且进入 halt/break/closeout 后连 `retainZombieHalts` 释放逻辑也一起停摆（第 1 点）。
- **线上实证旁证**：12-23 11:29 break 日志后午休时段持续出现 `85002` 撤拒/下单拒错误；11:29 残留单跨午休存活到 13:30（CORE-01）；`17` 日 22:24 `Runner_2026-12-17.log` 中也存在 `cancel retry x3 all failed -> ZOMBIE` → `CZCE.MA705 HALT_QUOTING [zombie-cancel-latch]` 的真实升级记录（历史日志扫描确认）。
- **修复建议（策略层为主）**：
  1. 把「**撤单确认与重试维护**」从报价流水线中解耦：在 `processTick` 最前段（任何 break/closeout/preCheck/halt 早退之前）无条件执行轻量 `processCancelMaintenance`（只做超时撤单重发、`escalateStaleCancels`、zombie 存活核实与闩锁释放），撤单重发按各自退避时间戳控制频率（休市期低频如每 5~15s 守护，不狂轰柜台），**撤单/重撤永远不因「报价暂停」被冻结**。休市结束恢复交易临界点先做一轮未确认撤单复核。
  2. 覆写 `on_cancel_reject(uint32_t localid, WTSCancelRejectType type) override`：**入口先加 `FUTU_CB_LOCK_GUARD()`（因 `UftStraContext` 直接调策略此方法，不在策略原锁内）**，按框架已分类好的枚举幂等分发（不解析错误码）：`REJECTED_LIVE` → 调用 tracker 复位 `pending_cancel`（设置合理的下次重试退避点，避免零间隔风暴）并同步复位 `OrderRouter` 对应单；`ALREADY_TERMINAL` → 不撤，做本地槽位对账清理；`UNKNOWN` → 保持现有退避。
  3. `OrderRouter::escalateStaleCancels` 检查 `stra_cancel` bool（false 不计成功重试），`max_retries` 后改**降频持续守护（如每 10~30s）+ 告警**永不 `cancel_escalated` 放弃；`onChannelReady` 清扫只在 `stra_cancel` 返回 true 时标记撤单已发（终态回调再清槽），不再盲清槽；`onChannelLost` 日志如实报告成功发送/同步失败笔数。
  4. `FutuQuoter` 增加 `reconcileSlotsWithTracker()`（在 `processAutoCancel` 维护步与 `onChannelReady` 调用）：对 `level.order_ids` 中 tracker 已找不到的 id，先发一次防御性 `stra_cancel`（防它仍是活单）并在短宽限后从 `order_ids`/`_order_id_to_level` 清除、`recomputeLevelQty`，破除档位永久 wedge；`tryMarkPendingCancel` miss 的残留 id 同样走此收敛而不是静默卡槽。
  5. zombie 闩锁 `maxHold` 后改每 30~60s 温和核实重探（**前提是存活集合维护已在早退之前恢复，绝不在存活集合不刷新时盲目 lift**），`PERSISTENT` 接 FutuConsole 可见告警（见 CORE-09）。
- **验证**：① 在 halt/section-break/closeout 状态下模拟 pendingCancel 超时，断言撤单仍按退避重发；② 模拟 `on_cancel_reject(REJECTED_LIVE)` 断言 `pending_cancel` 正确复位并重撤；③ `stra_cancel` 返回 false 时 `onChannelReady` 不清槽；④ 只调 `processTradeFill` untrack 不调 `quoter.onOrder` 后多轮 `refreshQuotes`，断言槽位最终收敛、能重挂新单。

### CORE-08（P1，潜伏高危，今日未爆发）｜`UINT_MAX` 同步拒发哨兵穿透只判 `!=0` 的下单链，引发档位死锁、假 zombie 连坐停合约与 closeout 无超时死等

- **归类**：【框架哨兵不一致 + 策略防御缺口】。**重要边界校准**：`UINT_MAX` 只来自 **Esunny SDK 本地同步拒发**（`orderInsert` 返回 `<0`），**不是 `20018` 等异步业务拒单**（20018 同步返回正常 `localid`，走异步 `OnRspOrderInsert`/`OnRtnOrder`）。**线上今日 `4294967295` 在 Runner 日志中出现 0 次**，确认今日未触发本链——不把线上 20018 归因到它。
- **代码证据**：
  1. 源头：`TraderEsunny::orderInsert`（`TraderEsunny.cpp:1366-1376,1489-1495`）在通道未 ALLREADY、UDP 未认证、`contractIdx<0` 或 SDK `ReqOrderInsert` 同步非 0 时返回 `-1` → `TraderAdapter::doEntrust`（`:389-394`）`ret<0` 打日志 `return UINT_MAX;`（4294967295），**不发任何 `on_entrust`/`on_order` 回调**。`TraderAdapter::buy/sell`（`:769-770,856-857`）把 `UINT_MAX` 直接 `emplace_back` 进返回的 `OrderIDs` vector；`quote`（`:441`）也返回 `UINT_MAX`。且 `openLong/openShort/closeLong/closeShort`（`:1286,1410,1439,1471`）在 `doEntrust` **之前** `updateUndone(+qty)`，`UINT_MAX` 返回时**不回滚 `undone`**（对照 `quote` `:1327-1331` 有回滚）。
  2. 中间层只滤 0：`UftStraContext::registerOrder`（`UftStraContext.cpp:894`）与 `stra_quote`（`:1418`）只判 `localid == 0` → `UINT_MAX` 被写进 `_order_ids`/`_order_codes` 并返回给策略。
  3. 策略侧只判 `!=0`：
     - `FutuQuoter.cpp:278,293,391,419,474,517`：`if (bidId != 0)` 把 `UINT_MAX` 推进 `level.order_ids`、`_order_id_to_level` 并 `trackMMOrder(UINT_MAX,...)` → 槽位 `order_ids` 永非空 → **该档位永久不再挂新单**；
     - `UnifiedOrderTracker.cpp:32-64` `trackOrderInternal` **不查重 `orderId`**：若同一次 `buy/sell` 多个子单都返回 `UINT_MAX`，会分配多个 active 槽但 `_order_index[UINT_MAX]` 互相覆盖，前面的槽位再也无法按 id untrack → `_order_count` 与 `_pending_buy_all/_pending_sell_all` **永久多计**（虚增在途量触发错误 qty 衰减/风控），随后超时重撤 `stra_cancel(UINT_MAX)` 在适配器 `_orders` 查无此 id 永远无 ack → 3 次重试后升 **ZOMBIE** → `StrategyCoordinator.cpp:1535` `setZombieHalt(code)` **停掉整个合约的正常 MM 报价并全撤该合约**；
     - `OrderRouter.cpp:73-79,112-118,144,175`：`localid != 0` 把 `UINT_MAX` 登记进 `_active_orders`（只能被 `onOrderDone` 移除，永远收不到）；
     - **closeout EXECUTE 无超时死锁**：`CloseoutExecutor.cpp:386-389` `submitHedgeOrder` 无返回值、无条件 `_inflight_qty = batch_qty`；`handleExecuting`（`:238-247`）只要 `_inflight_qty > 0` 且 `router->getActiveCountBySource(CLOSEOUT)` > 0 就 `return` 等待（`[UINT_MAX]` 非 pending_cancel → active 恒 > 0）——**而 EXECUTE 阶段没有任何 inflight 超时清理**（DRAIN 有超时，EXECUTE 没有），叠加 HALT 不撤 `CLOSEOUT` 单 → closeout 永久卡死在 EXECUTE 直到重启；
     - `ArbExecutionBridge.cpp:224` 只判 `!router_result.localids.empty()`（`[UINT_MAX]` 非空）误判腿下单成功并 `tagOrderPair`/`trackArbOrder`；`RiskLiquidator.h:104-116` `reduceContract` 不看返回 id 直接返回 `exec_qty` 当作已减仓量。
- **触发条件**：TD 断线重连未 ready 窗口内策略/closeout 发单、`getContractIdx` 找不到合约、SDK TCP socket 断开同步发送失败。在仿真环境高频断线/重连背景下属于现实可达路径。
- **修复建议**：
  - 【策略层纵深防御（100% 可在 `src/WtFutuCore` 内防住）】新增公共内联 `inline bool isValidLocalId(uint32_t id) { return id != 0u && id != UINT32_MAX; }`，替换 `FutuQuoter` 全部 6 处、`OrderRouter` 4 处、`ArbExecutionBridge` 与 `RiskLiquidator` 的有效发单判断——无效 id 一律不进 `order_ids`/tracker/router 活跃表，按一次**通用发单失败计数**处理（不读原因）；`CloseoutExecutor::submitHedgeOrder` 返回实际有效发出手数 `sent_qty`，仅当 `sent_qty > 0` 才置 `_inflight_qty = sent_qty`（为 0 时走正常退避轮次而非死等），并给 `_inflight_qty` 增加单调时钟超时保险（如 3~5s 未收敛则撤 closeout 源并重新评估持仓）；`UnifiedOrderTracker::trackOrderInternal` 增加 `orderId == 0 || orderId == UINT_MAX || _order_index.count(orderId)` 防御不重复开槽。
  - 【框架层建议，需授权，只改 `.cpp` 函数体不改布局】`UftStraContext::registerOrder`/`stra_quote` 排除 `UINT_MAX`；`TraderAdapter::buy/sell` 不将 `UINT_MAX` 装入返回 vector；`open/close` 同步失败回滚 `updateUndone(-qty)`。
- **验证**：Mock `IUftStraCtx::stra_buy` 返回 `{0}`、`{UINT_MAX}`、`{UINT_MAX, 1001}`：断言 `order_ids` 与 tracker/router 中只存在有效 id，连续 50 次返回 `UINT_MAX` 不升级 zombie、不触发合约 halt、closeout `_inflight_qty` 不死锁。

---

### CORE-09（P1）｜告警外送链断裂：MonSvr 退役后策略 30+ 种风险告警进「黑洞」，FutuConsole 分不清临时失败与最终失败

- **归类**：【12-23 MonSvr 退役的连带观测缺口（部分新发现）】。
- **证据（代码 + 线上 socket 双实证）**：
  1. 策略所有风险外送告警汇聚于 `FutuRiskMonitor::broadcastAlert`（`FutuRiskMonitor.cpp:134-143`）与 `broadcastRiskAlert`（`:145-151`），以及 `UftFutuMmStrategy.cpp:409-418` 的 `ARB_RISK` 告警 → `FutuEnginePort.cpp:30-36 notifyAlert` → `EventNotifier::notify(trader=topic, message)`（`src/WtUftCore/EventNotifier.cpp:166-191`）：在 `_asyncio` 后台线程用 RapidJSON 拼 JSON `{"trader": <alertType>, "time": ..., "message": ...}` 经 `_publisher` 发到主题 **`"TRD_NOTIFY"`**（连接 `notifier.url = ipc:///tmp/wt_futu_mm.ipc`）。
  2. **线上实测该通道无任何消费者**：`/proc/net/unix` 中 `/tmp/wt_futu_mm.ipc`（inode `877131420`）的持有者**只有 Runner 进程自己的 LISTEN fd 14**；`ss -xp` 与该 socket 无 `ESTAB` 连接，无其它进程打开。原消费方期货 MonSvr 已停服禁用（13:20），新 FutuConsole middleware（`main.py:87,530,1204-1218`）只通过 `watchdog_alerts` 接收 HTTP POST `/wd/alert` 与 `FutuUiBridge` 快照/事件，**不订阅 nanomsg、也不读取 `Logs/Runner_*.log`**。
  3. 即使未来接上 MQ，有两个次级缺陷：① `payload["trader"]` 填的是 `alertType`（如 `"LOSS_CRITICAL"`），消息正文也不带 `futu_mm_ma_live`/`futu_mm_ec_live` 标识，两个策略共享同一个 Runner `EventNotifier`（`WtUftRunner.cpp` 给所有 ctx 注入同一个 notifier），**无法区分是哪个策略告警**；② `EventNotifier` 的 worker 是 `sleep_for(2ms)` + `_asyncio.run_one()`（每次循环只消费 **1 个** post 任务，上限约 450~500 条/秒），若告警风暴 post 超过消费速度则队列无界增长；且为 0 个订阅者空转每秒约 446 次唤醒（线上 TID `2146915` 累计已 254 万次上下文切换）。
  4. **FutuUiBridge 事件流也不包含风险原因文本**：`FutuUiBridge` 只推 `pushTrade` 和 5 类快照差分事件（`phase_change`、`halt_change`、`closeout`、`backlog`、`basis_change`），不含 `CLOSEOUT_FAILED_FINAL`、`ARB_RISK_DEGRADED`、zombie `PERSISTENT` 等具体原因；且 **`CloseoutSub` 枚举没有 `FAILED_FINAL`**（`FutuRiskMonitor.h:153-163`，只有 8 态），重试耗尽只是 `state=FAILED` + 内部布尔 `max_retry_reported=true` → **UI 快照里的 `closeout_sub` 在「马上会自动重试的 FAILED」与「永久放弃不再重试的 FAILED_FINAL」下完全一样**，`closeout` 差分事件也不会因 `max_retry_reported` 翻转触发！在 Esunny `preclose=0` 下 `close_basis_valid` 从启动起就长期是 false，`CLOSE_BASIS_MISSING` 连 `basis_change` 边沿都再不会产生。
  5. **确实活着的告警路径**（客观区分，不夸大成「页面全盲」）：`channel_watchdog.sh` 的 HTTP POST `/wd/alert` 已由 FutuConsole `:8080` 原生接管（回环 IP 校验、返 `{"result":0}` 实测可用），能显示 `SETTLEMENT-STUCK`、`PIPELINE-DARK`、`MD-DOWN`、`TD-DEAD` 四类看门狗告警；桥的 `phase_change`/`halt_change` 等状态翻转事件可见。但是：
     - `channel_watchdog.sh` 的 `MD-DOWN`（`:119-128`）只 grep **全局最新一条 `[QUOTE]`** 判断「all contracts silent」→ **MA 在报价时 EC 单品种断供、或 EC 单策略 `QPHASE_ERROR` 停报一个多小时（今日 14:11 起实况）都不会触发任何告警**；`PIPELINE-DARK` 只看 Runner 日志文件 mtime（MA 在打日志就不会 dark）；
     - `watchdog_alerts` 是 Python **内存 `deque(maxlen=200)`**（`main.py:87`），FutuConsole 重启即清空（当前进程 13:20 起未重启），不落盘无历史；
     - `wt_restart.sh` 的重启/登录失败告警只 `>> Logs/channel_watchdog.log` **不 POST `/wd/alert`**，最高危的重启失败在页面上根本看不到；
     - 跨项目串线：`wt_update_contracts.sh`（期权合约更新脚本，cron 08:25/20:25）失败告警也 POST `http://127.0.0.1:8080/wd/alert`，现在 8080 是期货 FutuConsole，且 `/wd/alert` 无来源分组字段 → **期权合约更新失败会显示在期货做市告警面板**（12-09 曾专门清理过期权 watchdog 串线，12-23 接管 8080 后此通道漏网）。
- **修复建议（推荐双保险，均不依赖 MonSvr）**：
  1. 【策略层，最干净可靠】给 `FutuRiskMonitor` 注入告警回调或 `FutuUiBridge*`（非拥有指针，assembler 单点接线）：在 `broadcastAlert` 与 `broadcastRiskAlert` 内（在既有节流之后）调用 `_ui_bridge.pushEvent("risk_alert", code_or_topic, severity, value, text_with_sid)`，把**策略 `sid`、告警类型、关键数值与原因文本**直接推进 FutuConsole 已在消费的 `FutuUiBridge` 无锁事件环（上限有界、满则丢弃计数不反压热路径，不依赖任何 nanomsg）。给 closeout 快照增加 `closeout_failed_final` 显式布尔（或独立 `CloseoutSub::FAILED_FINAL` 枚举值，同步更新转移白名单与 `closeoutStr`），让前端能把「最终失败锁死」标红展示。`LOSS_CRITICAL`（`FutuRiskMonitor.cpp:263`）与 `EXPOSURE_BREACH`（`:244`）目前**每次 `checkRiskLimits` 都无节流调用 `broadcastAlert`**（对比 `POSITION_BREACH` 有节流），补入沿首次立即发 + 60s 节流的告警节流，避免未节流刷屏。
  2. 【Python middleware/脚本，需授权路径】① `watchdog_alerts` 落盘为 `logs/watchdog_alerts.jsonl`（超限时轮转），启动时回放最近 200 条；② `wt_restart.sh` 所有告警统一走一个 `alert()` 函数同时写文件和 POST `/wd/alert`；③ `/wd/alert` 接收 JSON 增加可选 `source`/`project` 字段，面板按来源打标签并允许折叠期权来源，期权脚本改 POST 到期权端口（8002/8081 各自的中间件）或带 `project:"option"`；④ 加强 `channel_watchdog.sh`（详见 CORE-10 与 §9 批次 4）增加单合约/单策略停报与 `CLOSEOUT_FAILED_FINAL`/`ERROR-PAUSED` 持续超阈值日志关键字巡检。⑤ 中期治理公网 `http://129.211.5.54:8080` 明文 HTTP（查看 cookie 与初始 `?token=` 明文传输，写操作虽有独立 `X-WT-Control-Token` 保护，但持仓/成交信息全明文暴露），建议加 HTTPS 反代或 SSH/Tailscale 加密隧道。
  - 【可选配置降噪】若确认不再使用 nanomsg GUI 事件，`notifier.active` 关闭评估（注意框架 `initEvtNotifier` 是 `WtUftRunner` 行为，需先确认无其他消费者依赖它）——但在做第 1 步桥内告警之前**不要只关 MQ 而不接桥告警**。

---

### CORE-10（P1）｜自动值守与对账体系多处实证失效（cron 20:40 裸重启、登录检测恒失效、对账脚本天天错报、周末监控写反、初始化失败匹配回潮）

- **归类**：【脚本回潮 + 既往修复数据源选错未生效 + 新发现周末逻辑写反】。

#### (a) `wt_restart.sh`（crontab 08:40/20:40 自动执行；仓库与线上文件 diff 为空一致）
- **裸强杀不对账**：`scripts/deployment/wt_restart.sh:20-33` `PIDS=$(pgrep -f "WtUftRunner.*config.yaml")` → `kill` → **`sleep 2`** → `kill -9`。违背 AGENTS「SIGTERM 可能需 10s+、必须轮询确认退出再 KILL」的纪律，也违背「kill 前轮询确认退出、启动后确认单实例」。**启动前不撤旧挂单、不核对本地 `position.membin` 与柜台净仓、不查场内工作单是否为 0**——`docs/FUTU_OPS_MANUAL.md:284-293` §4.6 写的四步对账铁律只存在于纸面，cron 自动路径完全绕过；`scripts/deployment/esunny_cleanup/run_cleanup.sh:130-144` 还提供 `--mode cancel --restart` 一键选项：只 grep `CANCEL_OK` 就直接调 `$RESTART_SCRIPT`，同样跳过持仓对账。
- **登录成败检测 100% 失效（数据源选错文件）**：`:58-81` `grep -ac "Login succeed" $START_LOG` 与 `grep -ac "Login failed" $START_LOG`，其中 `$START_LOG` 是 nohup stdout 文件（`/tmp/wt_uft_cron_restart_*.log`）。**线上实测当前最新 `$START_LOG` 中 `Login succeed` 计数 = 0、`Login failed` 计数 = 0**（`Login succeed` 由 `WTSLogger` info 写入 `Logs/Runner_*.log`，nohup stdout 那一路只出 `TraderEsunny`/`QUOTE` 的 debug 格式日志）→ 脚本每次都进 `else: 登录结果未知（无 Login 行），不计数` → **连续 3 窗失败自动注释 crontab 停值守的保护自切 Esunny 后从未真正生效**。同理 `grep "initialization failed"` 也不在其中。
- **告警不上网页 + 进程匹配过宽**：`WD-RESTART-FAIL`、`WD-TD-LOGIN-FAIL`、`WD-TD-CRON-DISABLED` 全部只 `>> "$ALERT_LOG"` 写本地文件不 POST；`pgrep -f "WtUftRunner.*config.yaml"` 会匹配全机所有命令行含该子串的进程（不仅限于目标目录 Runner，可能误杀并行测试/回测实例）。

#### (b) `channel_watchdog.sh`（仓库与线上 diff 为空一致）
- **`"initialization failed"` 修复回潮（实证）**：12-09 AGENTS §17 记录已在 TD-DEAD 补 `"initialization failed"` 覆盖易盛 Init 失败——但 **`git log -S 'initialization failed' -- scripts/` 零命中**，该修复只在远端手改**从未入仓**；12-22 `scripts/deployment/sync_ops_scripts.sh --apply` 用仓库版**反向覆盖了线上 `$MON_DIR`**（实测线上当前 `channel_watchdog.sh:136` 与 `wt_restart.sh:59` 只 grep `"Login failed"`）。
  - 为什么抓不到易盛失败：`TraderEsunny.cpp:1206` Init 重试失败日志文本是 `"Login initialization failed"` / `"Login initialization FAILED_FINAL"`（`:1197-1217`），**不包含连续子串 `"Login failed"`**！因此 Esunny Init 12×15s 全部失败（20:40 夜盘前被前置瞬态拒绝的真实历史场景）时，`TD-DEAD` 与 `wt_restart.sh` 双双失明，cron 还会反复重启。
  - 附带通道行为缺陷（框架外部限制）：Esunny Init 12×15s 同步重试发生在 **main 线程**（`_traders.run()` 同步 `connect/DoLogin`），最长阻塞约 3 分钟不响应 SIGTERM（导致 `wt_restart.sh` 2s 后直接 `kill -9`）并阻塞后续 trader 启动；12 次全败后 `connect` 仍正常返回、`TraderAdapter::run` 置 `AS_LOGINING` 返回 true，打「N trading channels started」假正常。
- **周末时段逻辑写反（新发现，确定性 bug）**：`channel_watchdog.sh:50-51`：
  ```bash
  [ "$DOW" -ge 6 ] && [ "$HM" -lt 2100 ] && in_session=0   # 周末日盘休
  [ "$DOW" -eq 7 ] && in_session=0
  ```
  - 国内期货**周六晚（DOW=6）没有夜盘**，但 `HM=2130` 时 `[HM -lt 2100]` 为 false → `in_session` 保持 1 → **每周六 21:00–22:55 必报 `MD-DOWN` 与 `PIPELINE-DARK` 误报**（按 1800s 去重反复推页面，造成告警疲劳）；
  - **周日晚（DOW=7）21:00–22:55 有真实夜盘**（属于周一交易日）却 `in_session=0` 直接 `exit 0` → **每周日夜盘整段没有任何监控**。
- **其他探针盲区**：
  - `:96` `[ "$in_session" -eq 0 ] && exit 0` 写在 `settlement-stuck` 探针（`:100`）**之前**，使 `:61,66` 注释承诺的「settlement-stuck 不豁免」失效；且 `:100` grep `"Querying confirming state"` **只有 `TraderCTP.cpp` 打印**（`TraderEsunny::querySettlement` 直接 `return 0` 不打此串）→ **切 Esunny 后 settlement 探针对本通道无效**。
  - `MD-DOWN` 全合约聚合（上文 CORE-09 已述），`gt 420s` 超时也只在交易分钟窗（09:00–11:30、13:30–15:00、21:00–22:55）内报；单合约停供或策略级 `ERROR-PAUSED` 不报。

#### (c) 对账与成交转换脚本链失真（crontab 每分钟与每日 15:10/01:10 跑）
- **`reconcile_journals.py` 100% 失效且每天在产生误导报错**：
  - 第 78 行默认 `membin_path = "generated/outputs/futu_mm_ao_live/trade.membin"` —— **硬编码已停用 `ao` 策略**（cron 两条调用只传两个日志路径、不传 membin 参数）→ 永远读 `ao` 的旧 `trade.membin`（最新日期恒为 **20261117**，224 行）；
  - 第 24 行正则 `TRE` 硬编码 `\[trader_ctp\] Trade notified` —— 当前日志全是 **`[trader_esunny]`** → 日志侧成交笔数恒 **0**；
  - 结果实测线上 `Logs/reconcile.log` 每次（含今天 15:10）都是：
    `RECONCILE td=20261117 status=MISMATCH logs=2 journal(rows=224,vol=407) log(fills=0,vol=0) :: log has no fills but journal has 224 rows (log parsing broken?)`，退出码 2 但 cron 只重定向到该文件，**无人知、不推告警**。真正的 MA/EC 本地成交簿从未被对账。
- **`trades.csv` 双写者竞争 + `convert_trades.py` 方向全反 + 时间错格式**（维度 1 精确根因，修正 AGENTS:840「框架 CSV 落地问题」的旧归因）：
  - 写者 A（C++ `MonitorBridge` 实时 append，`FutuRuntimeOps.cpp:80-83`）：`trade_time = stra_get_date()*10000 + stra_get_time()/100` —— **`stra_get_time()` 是 HHMM（如 `1458`），多除了 `100` 变成 `14`**，输出 **12 位错数** `2026122314` 量级（丢失分钟且用上一拍滞后时间），与 `MonitorBridge.cpp:338-352` 的持仓域 `LONG/SHORT` 一起写入 `trades.csv`。下游 `analyze_toxicity_markout.py:92` 按 14 位 `YYYYMMDDHHMMSS` 解析会解析出错误日期。
  - 写者 B（cron 每分钟 `convert_trades.py` 全量重写后 `os.replace` 覆盖同一个 `trades.csv`）：每次运行把写者 A 刚 append 的成交全部抹掉（lost-update），tag 列写空丢对账键。
  - **方向全反的精确根因（`bool` 与枚举极性不同）**：`trade.membin` 的 `TradeStruct._direct` 是**仓位方向枚举：`0`=多、`1`=空**（`UftStraContext.cpp` 平空分支写 `ts._direct=1, _offset=1`，开多剩余段写 `ts._direct=0, _offset=0`）。`convert_trades.py:54-57` 开仓分支 `offset==0` 写 `"LONG" if direct==0 else "SHORT"` 是对的；但**平仓分支画蛇添足做了一次取反** `"SHORT" if direct==0 else "LONG"` → 把所有「平多」写成 `SHORT,CLOSE`、所有「平空」写成 `LONG,CLOSE`，下游 markout 脚本把方向算反（卖算成买）。真实成交方向没变（持仓加减不受影响），但**所有平仓成交在 CSV 与历史对账/复盘中的买卖方向全部颠倒**。
  - **cron 每分钟跑 3 次 `convert_trades.py`**：crontab 里有一条无参默认调用（又默认转废弃的 `futu_mm_ao_live/trade.membin`）+ 两条显式 `ec_live`/`ma_live` 调用——每分钟白跑 3 次 Python 全量读取 `trade.membin`（各 capacity 200,000 槽、16.8MB 映射）并重写 CSV。
  - 另：`trade.membin` 在纯平仓后仍写一条 `_volume=unhandle`（纯平时 volume=0，跨正负净仓时拆成 close+open 两笔）；`UftStraContext::load_local_data` 只清 `_size` 不缩小物理文件（`trade.membin` 恒 16.8MB 正常）；`MonitorBridge` 的 `funds.csv` 只有 `onSessionEnd` 置 `_funds_pending=true`（实盘 `on_session_end` 几乎不触发）→ `funds.csv` 基本从不写。
  - 新 FutuConsole 前端走 `FutuUiBridge` 实时成交事件，不读 `trades.csv`，所以**网页成交明细显示正常**，受害的是离线复盘、markout 毒性与对账脚本。

- **修复建议**（脚本与配置改动需用户授权对应路径后实施）：
  1. `wt_restart.sh`：① 进程查找改 `pgrep -x WtUftRunner` 再逐一核对 `/proc/<pid>/cmdline` 配置路径等于 `$DIST/config.yaml`；② `kill` 后轮询等待最多 15s（进程退出即提前 break），超时才 `kill -9`；③ 登录成败改为检查 `Logs/Runner_<date>.log`（从本次启动时间之后的新增行中匹配 `Login succeed`/`Login initialization`/`initialization failed`/`FAILED_FINAL`）或直接查 FutuConsole 桥 `channelReady`，并将所有 `initialization failed|FAILED_FINAL` 加入失败模式；④ 所有告警走统一 `alert()` 同时落文件 + POST `127.0.0.1:8080/wd/alert`；⑤ 加可执行的重启前置只读对账硬闸（需 Runner 停机后用独立只读通道核对「工作挂单=0 且各合约柜台净仓==本地 membin 净仓」，不一致则拒绝启动并高优告警，保留 `--force` 人工逃生开关）。
  2. `channel_watchdog.sh`：① 补 `"initialization failed"` / `"FAILED_FINAL"`（`grep -aiE "login failed|initialization failed|failed_final"`）防止再次回冲，给 `sync_ops_scripts.sh --apply` 加预检断言仓内脚本必含该模式；② 周末逻辑改为 `DOW=6`（周六）全天 `in_session=0`、`DOW=7`（周日）仅 `HM>=2000` 起开夜盘监控；③ `in_session` 早退只跳过行情静默类探针，不吞掉通道/进程存在性探针；settlement 探针适配 Esunny 通道 ready 状态（如用策略桥快照 `engine`/`channel` 状态或通道登录后 `Trading channel ready` 超时未完成）；④ `MD-DOWN` 改为按配置活跃合约逐个检查最后报价/tick 时间（用桥快照 `md_age_ms` 或各合约 QUOTE 行），单合约在应交易时段静默超阈值即报 `MD-DOWN <code>`；⑤ 增加策略持续 `QPHASE_ERROR`/`ERROR-PAUSED` 超时（如 3 分钟未恢复）与 `CLOSEOUT_FAILED_FINAL` 关键字巡检。
  3. 对账脚本统一治理：
     - `reconcile_journals.py`：默认按 `config.yaml` 中 `active: true` 的策略 id 列表逐个解析 `generated/outputs/<sid>/trade.membin`（绝不读 `ao`）；日志正则同时兼容 `[trader_esunny]`（`Trade notified, instrument: ...`）与日期格式 `YYYY.MM.DD`（注意当前正则 `(\d+)\.(\d+)\.(\d+)` 对 `[2026.12.23 ...]` 能匹配，`[12.23 ...]` 短格式另需区分）；任一对账 MISMATCH 时 POST `/wd/alert` 上页面并正确非零退出。
     - `trades.csv` 定**唯一写者**：建议保留 C++ `MonitorBridge` 实时 append 为主文件，把 `convert_trades.py` 改为全量重建到**独立对照文件**（如 `trades_membin_reconcile.csv`）供对账，禁止 `os.replace` 覆盖实时文件；若决定反过来只用脚本全量重写，则关闭 `MonitorBridge` 的 `appendTrade` 落盘，二选一不可双写。
     - 修 `convert_trades.py` 方向与 `MonitorBridge` 时间：既然 `ts._direct` 与前端持仓域契约都是 `0=多,1=空`，**开仓与平仓分支都写 `"LONG" if direct == 0 else "SHORT"`**（删去 else 取反）；`FutuRuntimeOps.cpp:80` 去掉 `/100` 并统一为 14 位 `YYYYMMDDHHMMSS`（用当前成交墙钟/当前 tick 时间格式化，不用滞后 `stra_get_time()`）；核对所有读取 `trades.csv` 的工具统一 14 位。删除 crontab 中无参转 `ao` 的多余每分钟任务，保留每条策略按需频率（如每 5 分钟或收盘后）。

---

### CORE-11（P1）｜时间编码系统性混用：`HHMMSSmmm` 当毫秒、`YYYYMMDD` 当天数、三套 epoch 混减与滞后一拍时钟

- **归类**：【跨模块时间编码契约未统一导致的系统性病灶（多组审计独立发现，合并专题）】。这是全项目最深层、最反复出事的根因之一：**同一代码库混用了 5 种不同的时间表示，且函数命名/参数名常常写着 `now_ms` 或 `timestamp` 掩盖了真实编码。**

#### (a) `replayMsFromTick` 把 `YYYYMMDD` 当「1970 起天数」乘 `86400000`（全策略主时钟量纲错误）
- **代码与验算**：`src/WtFutuCore/FutuTime.h:22-28`：
  ```cpp
  const uint32_t ad = tick->actiondate();   // 实际是 YYYYMMDD = 20261223（ParserEsunny.cpp:323,328 与 ParserCTP 均为 YYYYMMDD）
  return static_cast<uint64_t>(ad) * 86400000ULL + ...;  // 作者注释自称"伪 epoch (date*86400000), 严格线性单调 (回测跨日安全)"
  ```
  代入今天：`20261223 × 86,400,000 + (14:58:00.250 当日毫秒 53,880,250)` = **`1,750,569,721,080,250`** —— 与线上日志里出现的怪数 `DRAINING at 1750569721079750` **分毫不差**！而真实 Unix epoch 毫秒此刻约为 `1,798,007,880,000`（`1.798e12`）。
- **为什么平时没炸，什么时候会炸**：
  - 调用点 `UftFutuMmStrategy.cpp:1019,1029`：`now_ms = _exchange_time_ms = replayMsFromTick(tick)`，下发给 `_coordinator->setExchangeTime`、`_order_router->setNowMs`、`_spread_arb_manager->setNowMs`、`_async_arb->setReplayNowUs(_exchange_time_ms * 1000)`（又乘 1000 到 `1.75e18`）和 `tc.timestamp`（注释写着「毫秒时间戳(epoch)」，实际是 `1.75e15`）。
  - **日内增量自洽**：同一天 `ad` 不变，`now_ms` 增量等于真实毫秒增量，min 滤波 `backlog = max(0, wall_ms - exchange_ms - min_offset)` 又把常数偏差吸掉了，所以日内限速/退避大多「看起来正常」。
  - **跨月/跨年 `YYYYMMDD` 不连续 → 主时钟暴涨跳变**：例如 11 月 30 日 → 12 月 1 日，`ad` 从 `20261130` 跳到 `20261201`，差值是 **71**（天）→ 主时钟 `now_ms` **瞬间虚假暴涨 71 天（61.3 亿毫秒）**；12 月 31 日 → 1 月 1 日 `ad` 从 `20261231` → `20270101` 差 **8870**，因为公式把 `ad` 直接当天数乘一天的毫秒，伪 epoch 就会瞬间跳变 **8870 天（约 24.3 年，即 `7.6608×10¹¹` 毫秒）**。结果是**跨月第一天 00:00 一过，所有用 `now - last` 比较的冷却期、退避、限流滑窗、KPI 窗口瞬间全部跳穿到期**；而任何用 `getLocalTimeNow()`（`1.798e12`）与 `_exchange_time_ms`（`1.75e15`）混减的点都会 `uint64` 下溢成天文数字（12-22 退避时钟 `18446744073709538xxx ms` 下溢正是这个土壤上长出来的，当时只补丁了单点比较，没修根源编码）。
- **修复方向**：`FutuTime.h` 改为先把 `YYYYMMDD` 解析成公历 epoch days（或 `TimeUtils` 日期转 epoch 天数纯整数算法，保持无 `mktime`/无时区漂移）再 `×86400000 + 当日毫秒`，使伪 epoch 在跨月/跨年时严格连续线性（保持回测可复现性）；同时给时钟类型命名区分（如 `DayMs`/`ReplayMs`/`WallMs`），禁止裸 `uint64_t` 参数在函数间互传三种单位。

#### (b) 信号、成交流推断与跨腿滤波把 `HHMMSSmmm` 编码直接当线性毫秒做差（每分钟固定一次信号坍缩）
- **事实源头**：`tick->actiontime()` 与 `tickStruct.action_time` 返回的是压缩十进制 **`HHMMSSmmm`**（如 `11:29:59.900` = `112959900`），`ParserEsunny` `strToTime` 去掉 `:` 与 `.` 得到（`ParserEsunny.cpp:54-61`），不做线性毫秒转换。
- **受影响代码点（全部逐行核实）**：
  - `signals/MarketDataContext.cpp:36,157,169,233`：`_snapshot.timestamp = tick->actiontime()`，并把 `action_time` 直接写进 `TradeFlowTracker` 记录与 `TickTransactionInferer`；
  - `signals/MarketDataContext.cpp:185,245`：`TradeFlowTracker` 窗口裁剪 `rec.timestamp > front.timestamp + _window_ms`（`_window_ms` 默认 **5000ms**）；
  - `OFISignalSource.h:69-77`、`MomentumSignalSource.h:73-79`、`VolatilitySignalSource.cpp:36-41`：跨间隙守卫 `ts - prev_ts > kSignalGapGuardMs`（`ISignalSource.h:36` 默认 **5000ms**）；
  - `TickTransactionInferer.cpp:95-97,434`：`timestamp - prev.timestamp > 5000` 判丢帧，`pruneHistory` 用 `current_time - window_ms` 比较 `action_time`；
  - `arb/CrossLegContext.h:73,110,128`：`ts_action - last_ts > gap_guard_ms` 清平滑历史，窗宽 `window_ms`（1000/4000ms）与 `now - last_ts > max_age_ms(3000)`。
- **数值推演（每分钟一次的确定性跳变）**：相邻两帧跨整分钟 `11:29:59.900`（`112959900`）→ `11:30:00.100`（`113000100`），**真实只过了 200ms**，但压缩整数差 = `40,200`（理论最小跨分差为 `xx:59.999 → (xx+1):00.000` = **`40,001`**，恒大于 5000）。结果**每天 1,440 次、每分钟第 1 拍固定发生**：
  - OFI `valid=false` 丢一拍并清 prev 盘口基准；Momentum 丢一拍；Volatility 丢首收益；
  - **TradeFlow 5 秒窗口坍缩**：前一分钟 `:55~:59.99` 的记录全部被 `> front + 5000` 驱逐出窗，`recent_trades < 4` 时 `TradeFlowSignalSource` 也判 invalid；
  - `TickTransactionInferer` 把每分钟第一笔真实成交判为「跨间隙未知方向」丢弃并扭曲 prune 窗口；
  - `LeadLag` 清空历史（另注：LeadLag `maxAgeMs` 配 `0` 关闭超龄门，anchor 断供后非 anchor 的旧 LL 值一直 `valid=true` 参与 alpha）；
  - `CrossLegContext` 清窗，且在新分钟内旧样本差分始终处于 400 万量级 > `window_ms`，对腿未更新前 `now - other.last_ts > max_age_ms(3000)` 恒成立 → 每分钟初固定输出 `co_move=-1, lag_ratio=1.0`，使 `ThetaGridStrategy.cpp:458-475` 每分钟初固定报 `SIGNAL_STALE`/`LL_WAIT` 丢信号。
  - **合成 alpha 后果**：`SignalAggregator::computeAlpha` 只对 `slot_ok` 的信号归一加权（`SignalAggregator.h:564-595`）——每分钟第 1 拍 OFI、TradeFlow、Momentum（有时含 LL）同时退出权重池，权重被迫临时转移给恒有效的 `BookImbalance` 等剩余源 → **alpha 与 confidence 在每分钟第一拍发生结构性跳变，直接改变报价中心价**，随后 1~2 拍其他信号恢复又跳回。分钟开盘恰是盘口重排与调仓高频时点，系统每分钟固定注入一次合成噪声。单测用 `1000, 1050, 1100` 线性 mock 时间戳喂信号，所以永远测不出这个跨分钟问题。
- **修复方向（策略层，行为修正需 A/B）**：新增唯一纯函数 `linearMsOfDay(uint32_t actiontime)`（`hh*3600000 + mm*60000 + ss*1000 + mmm`）或带日期的线性 ms，在 `OrderBookStateTracker`、`TradeFlowTracker`、`TickTransactionInferer` 与 `CrossLegContext` **入口处统一转换一次**，下游所有 `window_ms`/`gap_ms` 只对线性 ms 运算；LeadLag `updateLeadContract` 与内部比较统一用同一尺度线性 ms，gap 清空时同步决定 `_result.valid`（不沿用陈旧有效值）。测试必须用真实压缩格式 `112959900`/`113000100`（差 200ms 不触发 gap）与 `112950000`/`112956000`（差 6000ms 触发 gap）验证。

#### (c) Closeout 时钟三域混算：防过冲宽限期 100% 失效 + 重试退避瞬间烧光（`fail_time`）
- **三处不同单位相减（全部逐行实证）**：
  1. `OrderRouter` 防过冲宽限期失效：`OrderRouter.cpp:248` `pending_cancel_ts = now_ms` 取自 `OrderRouter::_now_ms`（由 `_order_router->setNowMs(_exchange_time_ms)` 注入伪 epoch **`1.75e15`**）；而 `getActiveCountBySource(src, now_ms)` 在 `CloseoutExecutor.cpp:122-124,242` 收到的 `now_ms` 是 `snap.timestamp_ms`（`CloseoutOrchestrator.cpp:242` 特意换算成**当日毫秒 0~8.64e7**，如 `53,280,000`）。宽限判断 `now_ms > info.pending_cancel_ts` 变成 **`5.3e7 > 1.75e15` 恒为 false** → `PENDING_CANCEL_GRACE_MS`（2000ms）从上线起**从来没生效过**（一撤单就立刻从活跃计数中剔除，撤单 ack 丢失/延迟时 closeout 提前放行下一批，引发 V10-P1-2b 要防的代际重叠过冲）。
  2. Closeout 重试退避 `fail_time` 混减：`markCloseoutFailed` 把传入 `timestamp` 存 `fail_time`（`FutuRiskMonitor.cpp:991-1004`）；tick 路径传 `_now_ms`（伪 epoch `1.75e15`），timer 路径 `FutuRuntimeOps.cpp:419` 传 `TimeUtils::getLocalTimeNow()`（真实 Unix epoch **`1.79e12`**）→ `CloseoutOrchestrator` 的 `_now_ms` 被 timer 覆写成 `1.79e12`；`checkCloseoutRetry`（`FutuRiskMonitor.cpp:1089`）算无符号 `current_time_ms - fail_time < retry_interval_ms`：任一次 tick/timer 交替导致两侧不同域相减，要么 uint64 下溢成 **`1.84e19`**、要么巨大正差，**恒大于 `retry_interval_ms`** → 退避间隔形同虚设！
  - 后果推演：行情静默 >1s 且 closeout `FAILED` 时（正是 12-22 加 timer 的目标场景），`closeoutTimerLoop` 每 200ms `try_lock` 进来一次 → 退避被绕过 → 约几百毫秒内烧光 `maxRetries`（10 次也在 ~2s 内烧完）→ 进入 `max_retry_reported` 永久闩锁不再重试；同时 `FAILED` 状态不在 Stage 0 `checkRisk` 白名单且 `processTrigger` 恒返回 true → **MM 报价停摆、残仓既不风控也不强平直到进程重启**（注意：有 `max_retries` 硬上限所以不会无限发单，风险是「预算秒级烧光后弃疗」，如实说明）。
  3. 第三时间域：`checkCloseout` 里 `markCloseoutTriggered(currentTime * 100)`（`FutuRiskMonitor.cpp:1139,1182`）传的是 `currentTime`（HHMM 如 `1458`）× 100 = **`145800`** 存进 `trigger_time`（目前 `trigger_time` 只用于日志/快照未参与超时算术，故不夸大为触发 bug，但同样暴露了单位混乱）；`TRIGGERED` 日志打 `at 145800`、`DRAINING` 日志打 `at 1750569721079750`，同字段混用。此外 `CloseoutExecutor` 内部 tick 分支 `snap.timestamp_ms` 取 `tick->actiontime()` 换算、timer 分支取墙钟当日毫秒（`CloseoutOrchestrator.cpp:231-243`），当 Esunny `actiontime` 滞后墙钟数秒时，timer 接管瞬间 `elapsed` 虚增越过 `drain_timeout_ms` 提前强制清扫，urgency/`time_left` 也忽快忽慢。
- **修复方向（策略层）**：closeout 元数据（`trigger_time`/`fail_time`/`flatten_start` 等超时计时）**全链统一使用一个时钟源**——推荐 `steady_clock` ms 或统一 `TimeUtils::getLocalTimeNow()`（内部不依赖调用方传不同来源的 `now_ms`，集中在 `FutuRiskMonitor` 内部读同一个时钟函数），`checkCloseoutRetry` 比较前加 `current >= fail_time` 回跳保护；`OrderRouter::getActiveCountBySource` 宽限期计算**内部直接用 `this->_now_ms`** 与 `pending_cancel_ts` 相减（或内部统一 `steady_clock`），绝不拿外部传入的 ms-of-day 去减内部时间戳；`CloseoutExecutor` 内部所有时间差也统一同域 clock。

#### (d) 引擎时钟「先回调、后设时间」导致 `tc.time_hms`/`tc.secs_in_min` 滞后一拍 + `preCheck` 非严格覆盖正确值 + 跨日 `tradingDateOf`
- **框架行为（已核源码）**：`src/WtUftCore/WtUftTicker.cpp:106-119` 先执行 `_engine->on_tick(...)`（同步跑完策略全部回调）**之后**才 `set_date_time(..., rawMin)` → 策略在 `on_tick` 里调 `ctx->stra_get_time()`/`stra_get_secs()` 拿到的是**上一笔全局 tick 的 HHMM/秒**（休市后首 tick 甚至是 2 小时前的 `1129`）。只有分钟推进时引擎才 `set_trading_date`。
- **策略层因此踩出三个具体错误**：
  1. `preCheck`（`StrategyCoordinator.cpp:1006-1024`）：在 `:585` 刚用正确墙钟调了 `tc.is_trading_session = isOrderSubmissionAllowed(...)`（墙钟+bStrict），到 `:1012` 又用**滞后的 `tc.time_hms`** 调 `sessInfo->isInTradingTime(currentTime)`（**没传 `bStrict=true`**，默认 false 把每节最后一分钟 `1130/1500/2300` 算交易中）**覆盖掉正确值**。
  2. `processSectionBreak`（`:841-845`）用滞后 `tc.time_hms` 与 `tc.secs_in_min` 判 `inSectionBreak`：若上一笔 tick 在 11:29:45（尚未进 break 窗口），当前 tick 已到 **11:30:02**（中间 17 秒无 tick，清淡/断供时常见），`inSectionBreak` 用 `11:29:45` 算得 `in_break=false`，紧接着 `preCheck` 用滞后 `1129` 且非严格 → **在 11:30 午休已闭市时穿透执行 `processQuoting` 挂出新 MM 单**（GFD 单直接躺到 13:30）！10:15 小节休市边界同理。
  3. Closeout 触发与恢复也吃滞后时间：① `checkCloseout` 用 `tc.time_hms`（上一拍分钟）判窗口，若 14:58:00 只来 1 笔 tick 且它前一笔是 14:57:59，则本次 `checkCloseout(1457)` 不触发，随后 EC 行情断供到 15:00，而 timer 在 `cs==IDLE` 时直接 continue（`UftFutuMmStrategy.cpp:785-787` 与 `CloseoutOrchestrator.cpp:259`）→ **14:58 closeout 整天不触发，持仓拖过收盘过夜**；② timer 触发 closeout 时用 `ctx->stra_get_time()` 也是上一拍时间；③ `on_session_begin` 在 `20:40` 被调时 `stra_get_time()` 为 `2040`，`StrategyCoordinator.cpp:1936-1941 tradingDateOf` 写死 `hhmm>=2100` 才 `+1` → 20:40 seed 用**当天自然日**，21:00 flush 又变成**日历日+1**（周五夜盘甚至得到周六，不跳周末节假日），seed 与写盘文件名不一致断档。

---

### CORE-12（P1）｜风控强平与减仓执行层：`AT_Open` 反向开仓、一次性强平弃腿、EMERGENCY 只设标志不平仓不撤单、H1c 后 30s 无因自恢复

- **归类**：【新发现 + 12-21/12-22 事故残余机制未闭环】（与用户「账户层平仓量静默封顶不做」裁定严格区分：本项要求的是**策略层自己别主动用带开仓尾规则的净仓接口去发「只平」指令**）。

#### (a) 强平/减仓接口自带 `open` 尾规则：本地账偏离时把平仓变成反向开仓
- `RiskLiquidator.h:84-116` `reduceContract`（被 `onChannelReady` AUTO REDUCE `FutuRuntimeOps.cpp:582` 与 IRREVERSIBLE `forceFlatAll` 调用）与 `checkTakerReduce`（`RiskCoordinator.cpp:88-101`）均通过 `_deps.router->submitSell/submitBuy`（`Source::RISK_REDUCE`）→ `stra_sell/stra_buy` → `bForceClose=false`。
- `clampReduceQty` 只按**策略本地 `cs->position`** 截手数，但 `TraderAdapter` 的 `close` 规则按**适配器账户缓存 `avail_pos`**（每 10 分钟才周期重查一次，加上冻结预扣与残留漂移可偏离）分配，扣不完的 `left` 落入 `AT_Open` → **`WOT_OPEN` 反向开仓**。core 实证就是 14:58 closeout 的 `Opening short of quantity 1`（CORE-02）。`RiskLiquidator` 注释「不超卖、不开反向仓」不成立；`reduceContract` 甚至在 `submitSell/submitBuy` 返回 `rate_limited/self_trade_blocked/rejected` 时**无条件返回 `exec_qty`** 当作已发减仓量。
- 现成的纯平仓接口 `OrderRouter::submitExitLong/submitExitShort`（`OrderRouter.cpp:123-183` → `stra_exit_*` 固定平仓 offset，无 `AT_Open`）**生产强平/减仓路径刻意没用**。`CloseoutExecutor` 注释说担心 INE 平今平昨（CoverToday）只能平昨导致平不掉——但线上 `commodities.json` 中 MA 和 EC 都是 **`covermode=0`（`CM_Cover`，不区分今昨）**；即便对 CoverToday 品种，也应显式传 `isToday` 或按今/昨可平拆单，而不是退回 `AT_Open` 开新仓。
- 注意 `OrderRouter::submitExitLong/Short` 还缺 `price<=0`/NaN 校验（`submitBuy` 只判 `price<=0` 不挡 NaN，`qty` 完全不判），启用它们前顺手补齐通用参数校验。

#### (b) IRREVERSIBLE 强平一次性派发、失败腿永久遗弃 + `forceFlat` 让位黑洞
- 非 closeout 常规 `HALT_TRADING`（`RiskCoordinator.cpp:265-303`）只在**当次**调用一次 `_liquidator.forceFlatAll`；此后 `_trading_halted=true` 且 IRREVERSIBLE 使后续所有 tick 只进 `checkRisk:125` 的 halt 分支（`_monitorHardGatesWhileHalted` 对 IRREVERSIBLE `:425-427` 第一行就 return），**永远不再进入 `HALT_TRADING` switch**。
- `forceFlatAll` 遍历合约时若某合约 `last_price/bid1/ask1<=0`（`RiskLiquidator.h:86` 连 `last_price<=0` 也要求，盘口有价但无最新成交价都会 skip！）或价格无效，直接跳过只打一行日志 → **该合约残腿被永久遗弃**到进程重启（12-21 `EC2612` 强平失败被遗弃同机制，未修）。若该腿又是非 anchor 合约，之后 closeout 又是 anchor-delta（CORE-02）不平它 → 可无限期持有裸腿。
- `forceFlat` defer 条件用 `isCloseoutTriggered()`（含 COMPLETED/FAILED）导致的永久 defer 黑洞已在 CORE-02 列出。

#### (c) `ARB_RISK EMERGENCY`：名义强平/紧急熔断，实则不撤单、不强平、不停 executor，降级后 30s 自恢复并永久关掉套利风控
- `UftFutuMmStrategy.cpp:372-405` `handleRiskAlert`（由 arb 线程回调，**不持 `_cb_mtx`**）在 EMERGENCY 时只做：`isTradingHalted()` 检查 → `haltTrading(REVERSIBLE 或 IRREVERSIBLE)` → `setQuotingPhase(RISK_HALTED)` → 告警 → `_spread_arb_manager->disable()`。
  - **没有 `cancel_all_quotes`、没有 `cancelAllBySource`、没有 `_async_arb->setEnabled(false)`（只禁了信号 manager，executor 自身 `enabled` 仍为 true）、没有 `forceFlatAll`**；
  - 后续 tick 到 `RiskCoordinator::checkRisk:125` 因 `isTradingHalted()=true` 直接走 halt 分支（不撤单），永远不再进 `:265` 撤单/强平分支；`processQuoting` 因 `canQuote=false` 早退也不撤单 → **EMERGENCY 发生后 MM 旧挂单继续留在盘口成交、arb 在途单继续跑**；
  - 同时 `_spread_arb_manager->disable()` 使 `generateSignals` 提前 return → **后续的 drawdown 风险告警也停止更新**（监控自己被掐断）；
  - 若 `hasInvalidCloseBasis`（线上 Esunny 恒 true）降级为 `REVERSIBLE`：`haltTrading` 中 `_was_loss_triggered` 只看 `IRREVERSIBLE` 故置 false → `canRecover`（`FutuRiskMonitor.cpp:571-670`）不查 drawdown 是否回落、不查 basis 是否恢复，**30s 冷却一到自动 resume MM 报价**；而 `_spread_arb_manager` 是 `enable()` 零生产调用的 disabled 状态（`RiskResume::apply` 只复活 `_async_arb` executor）→ **30s 后变成「MM 单边跑 + 套利风控永久关闭 + EMERGENCY 的旧挂单从未撤」**。
- `SpreadRiskManager` 的 `portfolioStopLoss`（线上 `spread_arbitrage_ec.yaml` = `100,000`）还承担双重止损冲突：EC `useSpreadArbitrage=true` + `spread_arbitrage.enabled=true` 时，它读的是**全组合（MM+arb）PnL**（`SpreadArbitrageManager.cpp:172-179`）的**峰值回撤（peak-to-current，不是对 0 亏损）**——早盘若盈利 +10 万后回落到 0，drawdown 已达 10 万触发 EMERGENCY；且 `_portfolio_peak_pnl` 盘中重启清 0 未持久化（AGENTS §22-②b 漏做未修），重启后既可能漏算早盘回撤，也可能以 peak=0 把负镜像 PnL 全额当回撤反复触发 EMERGENCY。这正好解释 12-21 和后续 `ARB_RISK EMERGENCY` 为何能绕过 MM 自身日亏线直接打断主做市链。

#### (d) H1c 边界：失真镜像 `daily_pnl` 仍驱动 REVERSIBLE 全撤停报，30s 自恢复 90s 烧光恢复预算
- 用户裁定原文：「锚缺失时镜像口径不作真日亏（仅作诊断展示）」「日亏强平降级 REVERSIBLE」。代码实际：`FutuPortfolio::updateDailyPnL` 在 `preclose<=0` 时把镜像 `unrealized+realized` 写进 `daily_pnl`，`FutuRiskMonitor::checkRiskLimits:252-263` 只要 `pnl < -max_loss` 就 push `DAILY_LOSS(CRITICAL)` 并无节流 `broadcastAlert("LOSS_CRITICAL")`；`determineActionWithCategory:407-412` 降级后**返回的仍是 `HALT_TRADING`（只是 category 变 REVERSIBLE）** → `RiskCoordinator` 照常置 `RISK_HALTED` + 全撤 MM/arb/hedging 在途单。
- 镜像值本身还会被脏行情放大：`UftStraContext.cpp:81-87` 计算引擎浮盈直接用 `newTick->price()`（无 `>0` 守卫），Esunny 若推 `QLastPrice=0` 的快照（盘口 bid/ask 正常），引擎 `_dynprofit` 瞬间多出 `(0-成本价)*pos*mult` 的百万级假亏（如 EC2701 多 6 手均价 3700 假亏 -111 万）→ 触发上述 REVERSIBLE 全撤停报价。`FutuPortfolio::onTick:82` 有 `price>0` 守卫但引擎侧没有。
- 降级 REVERSIBLE 后的恢复恶性循环：因 `_was_loss_triggered=false`，`canRecover` 不查日亏 PnL 是否回落，**30s 一到自动 resume** → 同一 tick fall-through 到 `:197` 又查出 DAILY_LOSS violation → **同 tick 再次 HALT 并 `_recovery_count++`** → 在 30s/60s/90s 连续烧完 `maxRecoveryCount=3`（本应用于真实风控恢复的每 session 预算被全部耗光），随后 `canRecover` 拒绝一切自动恢复，停到下次进程重启。`LOSS_CRITICAL` 在 halt 期 `_monitorHardGatesWhileHalted` 每 tick 调 `checkRiskLimits` 时无节流 `broadcastAlert`（`:244 EXPOSURE_BREACH` 同样无节流）会造成 WARN/MQ 刷屏（线上今日 `LOSS_CRITICAL` 日志计数为 0 说明尚未触发该分支，代码隐患明确存在）。

- **修复建议（策略层为主）**：
  1. `RiskLiquidator`、closeout、taker 减仓的平仓单统一改走显式平仓接口（`submitExitLong/Short`），`reduceContract` 返回真实发出的有效委托量（过滤 `0`/`UINT_MAX`），并发参数校验补 `std::isfinite(price) && price>0 && qty>=1`。把 `last_price>0` 估值要求与「能否按有效盘口 bid1/ask1 定价发单」分开：盘口 bid1/ask1 有效时即可发单，不因 `last_price=0` 拒绝平仓。
  2. 把 IRREVERSIBLE 强平改成**持续收敛跟踪而非一次性调用**：维护 `_pending_force_flat` 目标状态，在 halt 期每 500ms（过 `is_trading_session` 与盘口有效门）对仍未平掉的合约按最新持仓差额补发平仓，直到各合约持仓归零或被人确认；`forceFlat` 让位条件收窄为仅「closeout 正在活跃执行」状态。
  3. ARB EMERGENCY 收敛到统一 `enterHardHalt(category, reason)` 公共动作核（与 `RiskCoordinator` HALT 同源）：通过策略内 `_cmd_mtx` 命令队列投递到 `_cb_mtx` 域执行全撤 MM + 撤非 closeout router 在途单 + `_async_arb->setEnabled(false)`；仅当 H1c 允许强平时启动持续 `forceFlat` 跟踪。降级 REVERSIBLE 时锁存来源标志，恢复必须满足「触发源条件消除（drawdown 回阈值内 / close basis 恢复有效）」且恢复路径同步恢复或显式保持 arb 状态一致，禁止 30s 裸恢复。
  4. `checkRisk`/`_monitorHardGatesWhileHalted` 等所有触发路径（含 `EXPOSURE_BREACH`、`LOSS_CRITICAL`）补齐告警节流；`canRecover` 对日亏类 REVERSIBLE halt 增加「日亏读数回到恢复阈值内且 `close_basis_valid`」前置条件，避免 30s 无因自恢复烧光 `max_recovery_count`。
  5. 关于「镜像 `daily_pnl` 是否应继续驱动 REVERSIBLE 停报价」属于**用户裁定张力项**（见 §10 决策清单）：建议提请在 `close_basis_invalid` 时二选一——A. 日亏数值判线完全停用（只展示镜像值），固定进入「基准缺失保守 REVERSIBLE 停报」并保持到基准恢复/人工确认（不反复熔断），由敞口/持仓硬顶兜底；B. 保留数值驱动但加极端值合理性门（如滤掉 `tick->price()<=0` 的引擎浮盈更新并限制单日镜像跳变）。同时框架层 `UftStraContext::on_tick` 算 `_dynprofit` 前补 `newTick->price() > 0` 守卫。

### CORE-13（P1）｜热参新内核整体优秀，但边界交叉门、`allow_risk` 门与组件刷写存在多处实证缺口

- **归类**：【新发现（12-23 新热参内核上线后的边界复核发现）】。
- **先肯定新内核做得到位的地方**（避免只报问题）：UI/CLI/导入/回滚共用单一 `_cb_mtx` 内 `executeLiveCommand`；双口令（查看 token 与 `controlToken`）fail-closed；回读校验失败自动回滚旧值、通过才 `version+1`；JSON 快照用 RapidJSON 编码与解析、类型守卫严格，原子写 `tmp+fsync+rename+父目录 fsync` 教科书级；`fixed` 确实只写 `overridden=1` 的显式覆盖键、未覆盖键重启跟随最新静态基线；`per_contract` 报价覆盖用统一 `effectivePcSpread/effectivePcQty` 实现四层优先级 `per合约热参 > per合约静态 > 全局热参 > 全局静态`（不会被旧快照全局 `base_spread` 抹平静态 per-contract 配置——这一点专门核实过，没有误报冲突）。
- **具体缺口（全部逐行核实）**：

1. **`min_spread_mult`/`max_spread_mult` 允许 `0` 且允许相等 → L0 买卖同价直接对敲自成交，`pause_quoting` 死标志无人消费**：
   - 热参 bounds（`FutuHotParamLive.cpp:48-49`）两者均为 `[0.0, 100.0]`；唯一硬交叉门（`FutuHotParamManager.cpp:790-799`）只拒 `min > max`，**允许 `min == max == 0`**。
   - 代入 `SpreadOptimizer.cpp:270, 115, 144, 188-215`：`std::clamp(spread, bs*0, bs*0) = 0` → `result.base_spread=0` → `half_spread_price=0`、`alpha_adjustment` 被 `±0` 截断为 0、`fair_value=midPrice`；当 `total_skew=0` 且 `mid` 为整数 tick（如 MA 盘口 3433/3435 → mid=3434）时，`floor(3434) = ceil(3434) = 3434` → `bid == ask == 3434`。
   - `SpreadOptimizer.cpp:210` 检测到 `bid>=ask` 后只重算同一个零宽公式并把 `result.pause_quoting=true`，bid/ask 不变；而 `StrategyCoordinator.cpp:1395-1401` **只读 `inventory_skew/spread_mult/bid_price/ask_price`，全代码没有任何地方读 `res.pause_quoting`**（死标志）→ 同价 L0 原样下发到 `FutuQuoter::applyPriceProtection`（硬保护只保证 `bid ≤ best_ask-1`、`ask ≥ best_bid+1`，`3434` 在 3433/3435 盘口内刚好等于两边，不触发推拉）→ `handleFlexibleQuote`/`handleObligationQuote` 先 `stra_buy(3434)` 再 `stra_sell(3434)` → **本方买卖同价当场撮合自成交**（触碰交易所自成交红线）。普通用户可在 UI 输入（`risk_tier=0` 不锁），rollback 到病态历史快照也会触发。
   - 附带零宽/负值：`HP_MAX_PRICE_DEVIATION` 下界允许 `0`（0 关闭偏离保护）；`HP_LEVEL_QTY_MULTIPLIER` 下界 `0.0`。

2. **`allowRiskHotUpdate: false` 被 `restore_state`（含 UI 回滚）/`undo_last`/`reset_to_base` 与启动 JSON 快照绕过，快照不做硬交叉校验可触发 `std::clamp(lo>hi)` UB**：
   - `FutuHotParamLive.cpp:395-410` 门控写死 `if (!allow_risk && cmd.type == HLC_SET_PARAMS)` → 其他三种命令类型完全不查 `allow_risk`：
     - `HLC_RESTORE_STATE`（`main.py:932-975` 的 `/api/params/rollback` 和 CLI 可直接调用）接受 `fixed` 中任意合法 bounds 值 → **`allowRiskHotUpdate=false` 下可直接把 `max_delta` 改成 `1e8`（热参 bounds 上限）使组合库存 skew 与穿越授权实质失效，或把 `contract_max_delta` 改成 `1e-6` 使库存利用率无穷大触发单边全堵**。
     - `reset_to_base`/`undo_last` 在「恢复动作放行」的既有裁定内（用户明确说过恢复动作放行——这条单独注明属既定裁定），但它们可以成为把此前绕过进入的高风险值再改回去/往返改值的通道。
   - 启动 `initLiveParams` 调 `decodeHotStateSnapshot`（`FutuHotParamLive.cpp:583-592`）只逐键查 bounds，**不查 `allow_risk` 也不调用 `executeLiveCommand` 的硬交叉校验**；`UftFutuMmStrategy.cpp:630-635` 随后立即 `applyLiveStateNow`（`FutuHotParamManager.cpp:622-629` 先 `flushLiveStateToComponents` 刷组件，再 `crossCheckIssues` 仅打 WARN 不拒绝！）→ 若快照 JSON 或 `.bak` 里写了 `min_spread_mult: 2, max_spread_mult: 1`（各自 bounds 内合法）→ 刷入 `GLFTParams` → `SpreadOptimizer::computeBaseSpread:270` **`std::clamp(spread, base*2, base*1)` 在 C++ 标准下 `lo>hi` 是未定义行为（UB）**。

3. **手数 `base_qty` 允许 `<1` 小数手，下游强转整数发 0 手单或与 tracker 对不上账**：
   - `param_spec::BASE_QTY` 为 `[1e-6, 100]`；义务层 `FutuQuoter.cpp:69-70` 直接 `qr.bidQty = _cfg.base_qty`（不像 flexible `computeQty` 有 `round`）→ 传 `double qty` 到 `TraderEsunny`，Dstar `OrderQty` 为整数类型直接截断：设 `base_qty=0.5` → **报 `OrderQty=0` 发向柜台必被拒**（增拒单噪声）；设 `base_qty=10.6` → 柜台实收 10 手而本地 tracker `original_qty`/quoter 记 10.6 手，后续部分成交/平仓对账错位。热参 `crossCheckIssues` 对宽度只有 WARN 不拦此项。
   - 同理 `arb/` 各子策略 `calculatePositionSize`（`MeanReversionStrategy.cpp:130-133`、`StatisticalArbStrategy.cpp:236-237`、`TrendFollowingStrategy.cpp:227`）返回未 `round` 的 `double` 手数，经 `OrderRouter`（入口连 `qty` 正负/NaN 都不校验）到柜台整数截断 → 在途簿记按小数记、实际成交整数手，残腿簿记持续漂移（§5/§6 详述）。

4. **`max_delta` 热写双口径分裂：`SpreadOptimizer` 组合 skew 分母不更新**：
   - `flushLiveStateToComponents`（`FutuHotParamManager.cpp:527-536`）刷 `GLFTParams p` 时漏了 **`p.portfolio_max_delta = vMaxDelta`**（只更新了 `Portfolio` 的 `portfolio_max_delta`（`:589`）与 `Coordinator` 的（`:594`））；
   - 而 `SpreadOptimizer.cpp:155,279` 组合 skew `r_p` 与穿越授权用的分母正是 `GLFTParams.portfolio_max_delta` → 开 `allow_risk` 热改 `max_delta` 后，风控软加宽分母变了、报价 skew 分母还是旧值，违反 AGENTS「同一概念（portfolio delta）全链路单一定义」；且 `verifyLiveOnComponents` 对 `spread_opts` 的回读列表也漏查 `portfolio_max_delta` 所以没发现。

5. **启动刷写无条件把所有合约 `contract_max_delta` 覆盖成 anchor 合约的 `maxDelta`**（维度 2 与维度 4 独立发现）：
   - `UftFutuMmStrategy.cpp:593-599` 只取 anchor 合约的 `ci.max_delta` 作 `HP_CONTRACT_MAX_DELTA` 的静态基线；`on_init` 在热参 init 后**无条件** `applyLiveStateNow`（回测也执行，不走 `allow_risk` 门）→ `FutuPortfolio::setContractMaxDelta`（`FutuPortfolio.h:235-240`）`for (auto& c : _contracts) c.contract_max_delta = v;` 一刀切覆盖全部合约。
   - 结果：非 anchor 合约在 `contracts[].maxDelta` 里配的差异化 `maxDelta` **100% 被抹成 anchor 的值**，`FutuPortfolio.h:233` 注释「差异化需重启」也不成立（重启又被抹）。**当前线上同一策略两合约 `maxDelta` 都配 24（相等），所以今日数值差异为 0**——一旦多品种扩配差异化 `maxDelta` 立即静默失效。

6. **UI/CLI 确认链一致性小缺口（影响操作正确性）**：
   - `min_spread_mult` 同值但 `overridden` 翻转时 `changed=true` 而 `buildHotStateDiff` 只比数值不比 `overridden` → `diff_total=0`，前端确认按钮被 `diff_total===0` 禁掉（CLI 却能提交），出现 UI/CLI 行为不一致；
   - `preview → confirm` 无乐观版本 CAS（`ref_version` 解析了但只记审计不校验），弹窗停留期间别人用 CLI 改过参数时，确认仍会应用到新版本状态；
   - `drainLiveHotParamsLocked` 先发 `pushParamAck` 后 `publishParamStateToBridge(true)`，且后者不唤醒 IO pipe → 中间件收到 ack 时桥可能先广播了**旧 `param_state`**，前端 toast 成功但表格仍显示旧值（易诱导重复提交）。

- **修复建议（纯策略层）**：
  1. `hotLiveSpecs()` bounds 收紧：`HP_MIN_SPREAD_MULT`/`HP_MAX_SPREAD_MULT` 改 `[0.1, 100.0]`、`HP_LEVEL_QTY_MULTIPLIER` 改 `[0.1, 10.0]`；`executeLiveCommand` 硬交叉门增加 `base_spread * min_spread_mult >= 1.0`（最小全宽至少 1 tick）或更保守 `>= 2.0`；`SpreadOptimizer` 在 `bid >= ask` 强制拉开至少 1 tick 并设 `pause_quoting=true`，`StrategyCoordinator::processQuoting` **消费 `res.pause_quoting`**（为 true 时不挂新单并撤当层）。
  2. `allow_risk` 门改为**按值变化判定**而非命令类型：`buildNextHotLiveState` 中对所有命令类型检查「若某 `risk_tier` 键 `next.vals[i] != cur.vals[i]` 且 `!allow_risk`」则拒绝（`reset_to_base` 朝静态基线收敛若用户坚持豁免可单独列白名单并打 WARN 审计，不能连 `restore_state` 一起豁免）。`initLiveParams` 在 `ld.cur = cand` 之前：剔除或拒绝含 `risk_tier` 覆盖的快照（当 `!allow_risk` 时），并跑与 `executeLiveCommand` 完全相同的硬交叉门与最小宽度门，失败拒绝该快照回退基线或尝试 `.bak`（绝不先刷组件再 WARN）。
  3. `base_qty`（全局与 per-contract）在 loader 与热参统一限制为**整数手且 ≥1**；同时 `FutuQuoter` 对 `qr.bidQty/askQty` 做 `std::round` 并保证与 tracker `original_qty` 完全一致。
  4. `flushLiveStateToComponents` 补 `p.portfolio_max_delta = vMaxDelta` 并在回读校验中加验；取消 `contract_max_delta` 一刀切覆盖——无显式热覆盖时保留各合约装配时的 `ci.max_delta`（推荐在 `LiveData` 存静态 per-contract 默认值表，flush 时按合约恢复，只有显式全局热覆盖才统一应用）。
  5. 中间件与前端（授权 `ui/` 路径）：前端 dry-run 确认按钮判据改用 ack 的 `changed` 字段而非 `diff_total===0`；正式命令把预览 `version` 填入 `ref_version`，C++ `executeLiveCommand` 在正式执行非 dry-run 且 `ref_version>0` 时校验 `cmd.ref_version == ld.version` 不符返回 `version_conflict`；`drainLiveHotParamsLocked` 改为先 `publishParamStateToBridge(true)` 再循环 `pushParamAck`（并让 `publishParamState` 触发一次非阻塞 `wakeIoThread`），消除先发 ack 后推旧 state。

---

### CORE-14（P1）｜回测验证体系严重失真（FAK 变 GFD、回测日亏恒 0、`isBacktest` 未交叉校验），测试基线与门禁带「假绿」

- **归类**：【框架回测器未适配 + 策略宿主判断缺失 + 测试工程假绿】。这一组问题的最大危害不是线上直接出错，而是**让上线前的回测和单测给出虚假的安全确认**——日亏风控、FAK 追平、拒单阈值在回测里根本测不出来，团队只能靠实盘事故去验证。

#### (a) `UftMocker`（UFT 回测撮合器）与实盘语义大面积分裂
> 注意纠偏：AGENTS:824 记的回测随机 `srand` 外部限制指的是 **`HftMocker`**（HFT 策略用）；本项目 `WtUftRunner`/`WtBtRunner` 加载 `uft/libWtFutuCore.so` 走的是 **`src/WtBtCore/UftMocker.cpp`**，不经 `HftMocker::splitVolume`。`UftMocker` 自身的以下失真此前未完整入册：

| 失真项 | 代码证据（`src/WtBtCore/`） | 对策略回测结论的影响 |
|---|---|---|
| **FAK/FOK 全部变 GFD** | `UftMocker.cpp` 6 个下单函数体（`:467-831`）**零读 `flag`**，`OrderInfo` 无 `flag` 字段；`stra_buy/sell` 拆子单硬编码传 `flag=0`（`:495,505,513` 等），不读 `slippage` 配置 | 实盘 closeout/强平用 FAK 立即成交剩余即撤；回测里这些单变成 GFD **留在场内跨后续 tick 反复撮合**——严重**高估** closeout 平仓干净度与追价成交率、**低估**残腿过夜与滑点风险 |
| **回测日亏/持仓盈亏恒 0 + H1c 永降级（三重叠加）** | ①`UftMocker.h:173` 只有 `stra_get_local_position`，**未 override** `stra_get_local_posprofit`/`stra_get_local_closeprofit` → 落回 `IUftStraCtx.h:266,268` 默认 `return 0`；②回测启动 `UftMocker.cpp:192-196 handle_init` 顺序是 `on_init` → `on_channel_ready`（**只调这一次**），随后每日 `on_session_begin`（`HisDataReplayer.cpp:751,843`）**晚于它且之后再无 `on_channel_ready`**；③策略 `onSessionBegin`（`FutuRuntimeOps.cpp:656`）每次调 `markPositionRestorePending()` 置 `_pos_restore_pending=true`，回测里**永无人清除** → `hasInvalidCloseBasis()` 全程 true | 回测中 `daily_pnl`/`total_pnl` 恒为 **0**（或镜像锚全废），**`DAILY_LOSS` 在回测里永远不会触发 IRREVERSIBLE 强平**（全部降级 REVERSIBLE 或根本不触发）；叠加回测 `.dsb` 里 `pre_close` 实测也为 0。所以所有基于「回测没触发日亏强平/回测日亏正常」得出的结论都不成立 |
| **`on_entrust` 只有 true 从不 false，错单走 `on_order`** | `UftMocker.cpp:665,705,766,827` 发 `on_entrust(true)` 从不发 `false`；`error_rate` 模拟错单（`:930-935`）走 `on_order(isCanceled=true)` | 回测里 `onEntrust` 成功分支（清错误计数、`ORDER_TO_ACK`）会执行（与实盘恒不发 `true` **正好相反**）；`orderErrorThreshold` 熔断在回测里测不出来；且回测成交/撤单时序触发 `requoteAfterFill` 方式也不同 |
| **`stra_get_undone` 运算符优先级 bug + 实盘 `undone` 本身失真** | 回测 `UftMocker.cpp:404`：`_left * ordInfo._isLong ? 1 : -1` 按 C++ 优先级解析为 `(_left * ordInfo._isLong) ? 1 : -1` → 每张活单只贡献 ±1 手，丢失手数；实盘 `TraderAdapter` 的 `_undone_qty` 是无买卖正负之分的聚合残余量（与 `IUftStraCtx.h:276`「买正卖负」契约不符），再叠加同步失败不回滚与拒单双扣/重复扣 | **`ArbExecutionBridge.cpp:118-136` 第 118 行 `double undone = ctx->stra_get_undone(order.code.c_str()); if (undone > 0)`** 用账户/合约聚合未完成量判断「本 arb 挂单是否还在场内」→ **线上常驻的 MM 挂单使同合约聚合 `undone` 几乎恒 >0**，污染线上 EC arb 的在途判断与信号处理（即使 MM 正常挂单也会干扰 arb） |
| **今昨滚动、任务积压与内层引用悬垂** | `on_session_begin`（`:354`）只在 `pInfo.frozen() != 0`（`volume - valid != 0`）时才把今仓滚昨仓 → 无冻结时今仓永不滚昨；所有 `postTask` 只在 `on_tick` 的 `procTask()` 执行 → session 边界撤单/回调积压到次日首 tick 执行导致二次解冻幽灵可平；`procOrder`（`:921-998`）持 `OrderInfo&`（`unordered_dense` 元素引用）跨 `on_trade`/`on_order` 回调使用，回调内若同步发单扩容 `_orders` → 内层引用 UAF（外层 `on_tick` 已改拷 id vector，问题在内层 `procOrder` 引用）；`:938` 每 tick 对每张活单无状态变化也发假 `on_order(false)`；`stra_cancel` 未知 id 也返回 true | 回测今/昨可平与平昨逻辑失真；回测 `log_trade`/`log_close` 输出列数与 CSV 表头不齐（少 tag/usertag 列）；误配 `isBacktest:false` 时同步发单触发引用 UAF（AGENTS:57 记过的 mocker 迭代器死循环同源） |
| **生命周期与撤单语义分裂** | 回测每日调 `on_session_begin/end`、`on_channel_ready` 只启动 1 次（实盘相反）；`on_channel_lost` 从不调用；无 `position.membin` 恢复永远 0 仓起步；`stra_cancel_all`（`:451-465`）按下单原串 `strcmp` 匹配，空串 `""` 不是全撤（实盘空串撤本 ctx 全部）、返回 vector 恒空 | 策略把 `stra_cancel_all(fc)` 传 `stdCodeToFullCode` 两段码（`StrategyCoordinator.cpp:1526,1540,1600`），回测配置若三段则与下单原串不等 → **回测 zombie 兜底全撤一单不撤**；回测 `onSessionBegin` 每次 reset session 状态而实盘不触发，掩盖了实盘跨日状态机缺陷 |
| **`on_tick` 时段与实时钟不同步** | 实盘 `isBacktest` 若漏配为 `false`：`_wallclock_hhmm` 注入真实墙钟 `getCurMin()/100`（`FutuModuleAssembler.cpp:125`）、启动真实墙钟 `closeoutTimerLoop` 200ms 线程（`UftFutuMmStrategy.cpp:495` 回测也启动 timer 线程！）、热参读写 `generated/param_store/hotparam_state_<sid>.json` 实盘快照文件 | **回测漏配 `isBacktest: false`（默认值就是 false！）会产生三个严重后果**：① 回测能不能在历史时刻发单取决于**运行回测这台机器当下是几点几分** → **极可能正是 AGENTS:6820/6850 反复提到「UFT 回测跨小时运行结果 ±1.6% 漂移、源未定位」的候选机制之一**（上午跑和下午跑同一配置结果不同；另 200ms 墙钟 timer 线程抢 `_cb_mtx` 注入非确定性）；② **回测热参快照直接写进 `generated/param_store/hotparam_state_<sid>.json` 污染实盘参数文件**，实盘下次重启误加载回测改过的参数！③ 同步发单放大 mocker 引用风险 |

- **回测其它时间域不一致**：closeout `snap.timestamp_ms` tick 分支从 `tick->actiontime()` 拆位、timer 分支从 `TimeUtils::getDateTime` 拆位（本机墙钟当日毫秒），回测 timer 线程若在解压/IO 卡顿墙钟 >1s 未 tick 时介入，会把真实今天墙钟时刻混进历史 replay 的 closeout 时钟比较（已在 CORE-11 一并分析）。

#### (b) 测试工程质量与门禁缺陷（`src/TestUnits/`，维度 3 详报 + 主审计线实测）
- **`TestUnits` 主目标 ODR 混链强符号抢占（二进制 `nm -D` 实证）**：`src/TestUnits/CMakeLists.txt` 注释明确写了「`wtp::TraderAdapter` 在 `WtCore` 与 `WtUftCore` 中同名但成员布局不同（usertag `otp.` vs `wtp.`），同时链接会产生 ODR 冲突与符号抢占」，并因此把 `test_cancel_reject_contract_uft.cpp` 拆去 `TestUnitsUft`——**但主目标 `TestUnits` 依然同时链接 `WtFutuCore`（带入 `libWtUftCore.so`）与静态 `WtCore.a`**！实测 `/root/build/.../TestUnits` 可执行文件 `.dynsym` 里含 **60 个 `wtp::TraderAdapter` 强 `T` 符号与 11 个 `EventNotifier` 强 `T` 符号**（本地另组构建 `rfq_final` 实测 60 个，维度 3 测 `u2rel` 得 64 个强符号总抢占），`ldd` 同时加载 `libWtUftCore.so` → **可执行文件里的 `WtCore` 实现会符号介入抢占 `libWtUftCore.so` 内部对这些同名函数的调用**（目前测试小心只驱动 `WtCore` 版本所以没炸，一旦在 `TestUnits` 内集成真实 `UftStraContext`/`TraderAdapter` 联调就会跨类布局执行代码）。**仅影响测试二进制，不影响线上 `WtUftRunner`（它不链 `WtCore`）。**
- **测试空转假 PASS 与恒真断言**：
  - `test_theta_grid.cpp:76,224` 硬编码读 `/tmp/opencode/ec_grid_500ms.csv`（**本机不存在该文件**），缺失时只 `printf("[ SKIPPED ]"); return;` —— 项目内置旧版 gtest 无 `GTEST_SKIP`，**GTest 把它们记为 PASSED**（最近留存全量测试输出中 333 例 332 过 1 失败，其中这 2 例是 0 断言空转 PASS）；
  - `test_clamp_reduce_qty.cpp:66-71` `closeout_uses_remaining_not_position` 测试体内写 `double batch = std::min(remaining, std::abs(remaining)); EXPECT_DOUBLE_EQ(batch, 49.0);` —— **在测试里自算 `min(x,|x|)` 断言等于 x，无论生产代码怎么错都恒 PASS**（同文件头注释一会儿写截断到持仓一会儿写不截断）；
  - 至少 5 个测试文件硬编码 `/tmp/opencode/...` 写临时文件前缀（普通 CI 用户无写权限或目录属主不同即失败），`test_per_contract_params.cpp` 固定文件名无 PID 并行互踩；`test_futu_config_contract.cpp:28` `authorityDir()` 从 `__FILE__` 推路径，构建机 rsync 快照下实际测的是 `/root/wt_src/src/WtFutuCore/config/` 而非当前开发目录，改仓库 yaml 不 rsync 重编测不到；
  - `src/TestUnits/main.cpp:9-10` 跑完无条件 `getchar()` 阻塞等回车（CI 若给非关闭 stdin 管道会挂死到超时）。
- **15 个核心执行类零直接单测**：`OrderRouter`、`CloseoutExecutor`、`CloseoutOrchestrator`、`FutuRuntimeOps`（所有事件主链）、`ArbExecutionBridge`、`ToxicFlowDetector`、`SelfTradePrevention`、`FutuConfigValidator`、`CorrelationManager`、`MarketMakingEnhancer` 等在全部 TestUnits 去注释代码中**类名出现 0 次**（`test_order_sink.cpp` 只测 `IOrderSink` 接口 mock 和 `ISignalCombiner` 字符串，根本没测 `OrderRouter`）；`FutuQuoter` 只在热参测试里作为参数装配类型出现。框架契约测试全用理想化 `MockTraderApi`/`RecordingSink`，从没跑过「真实 `TraderAdapter` + 真实 `UftStraContext` + 真实策略」来验证拒单双回调与 `on_entrust` 真值表——所以 `ORDER_TO_ACK` 假接线、策略未覆写 `on_cancel_reject` 长期全绿漏网。
- **`test_session.test_allday` 长期失败不是「环境性既有失败」，而是框架午夜时间逻辑 bug（纯内存 100% 必败）**：`src/TestUnits/test_session.cpp` `addTradingSection(0, 2400)` 后 3 个 `EXPECT` 确定性失败（非环境问题）：
  1. `minuteToTime(1440)` 返回 `2400` 而非 `0`（`WTSSessionInfo.hpp:204-210` 该分支缺 `desMin>=1440` 减 1440 回绕）；
  2. `isLastOfSection(0)` 返回 false（`:460` 只比 `second_raw == uTime`，`2400 != 0`，未把午夜 0 与 2400 归一）；
  3. `offsetTime(0, false)` 在 `m_uOffsetMins==0` 时提前返回 `0`（`:507`），跳过自身注释「向右对齐 0 点做 24 点算」的规则。
  - 连带被掩盖的真实框架后果：午夜收盘传 `0` 的 24h session `second` 可能变成 `0`，导致 `timeToMinutes` 找不到 section 返回 `INVALID_UINT32`、`isInTradingTime` 对全天段白天时刻也可能误判 false（`getTradingMins`/`getCloseTime` 只是各自打了补丁掩盖）。长期把纯逻辑必败标成「环境性失败」产生破窗效应——任何新引入的真实失败都会被当成「又是那 1 个老失败」略过。框架文件越界修需授权，应按「已知框架 bug（待授权）」正确定性并推动上游修复，而非继续挂红。

- **修复建议**：
  - 【策略层，立即可做】① `on_init` 用 `dynamic_cast<wtp::UftStraContext*>(ctx)` 识别真实宿主（`FutuEnginePort.cpp` 已有此 RTTI 用法先例）：实盘宿主强制 `isBacktest=false`，非 `UftStraContext`（mocker 回测）宿主强制 `_is_backtest=true` 并告警纠正误配；热参持久化文件路径在回测模式强制使用独立目录/后缀（如 `generated/param_store_bt/` 或直接禁写，当前代码已强制回测不启写盘线程，但 `on_params_updated`/手动测试路径仍需隔离）。② `closeoutTimerLoop` 启动加 `if (!_is_backtest)` 门，回测纯 tick 驱动；回测模式 `preclose` 缺失时不走永久 `_pos_restore_pending`（`onSessionBegin` 在 `_is_backtest` 下直接完成锚初始化），并用策略自身 `processTradeFill` 累计的当日成交现金流与持仓估值计算回测 `daily_pnl`（不等 mocker 的 0 profit 接口），使回测日亏风控真正可测。③ `ArbExecutionBridge.cpp:118` 删除用 `ctx->stra_get_undone` 判 arb 在途，改查 `_order_router` 中 `Source::ARBITRAGE` 的有效活跃 id / 策略自身 arb `in_flight` 账本。④ `stra_cancel_all` 调用直接传下单时登记的 `ci.code` 原串（不做 `stdCodeToFullCode` 二次转换），实盘 `_order_codes` 与回测 `_orders._code` 都与下单原串一致，一行根治回测三段失配。
  - 【测试层（需授权 `src/TestUnits` 目录）】把直接驱动 `WtCore::TraderAdapter` 的 `test_cancel_reject_contract.cpp`、`test_quote_gateway_decoupling.cpp` 拆成独立可执行目标 `TestUnitsCore`，使 `TestUnits` **只链 `WtFutuCore`/`WtUftCore` 体系不链 `WtCore`**（加 `nm -D` CI 断言不含 `wtp::TraderAdapter` 强 `T` 符号）；删改恒真断言为直接调生产纯函数；临时目录统一用 `std::filesystem::temp_directory_path()/("wt_ut_"+pid)`；`main.cpp` 仅 TTY 下 `getchar()`；为 `OrderRouter`、`CloseoutExecutor` 纯函数、`FutuRuntimeOps` 事件序列补真实 mock `IUftStraCtx` 单测；`test_allday` 标注 `KNOWN-FRAMEWORK-BUG` 待上游修复。
  - 【框架回测器待授权】`UftMocker` 实现 `flag`（FAK/FOK 当 tick 撮合不完立即按撤单终态回报不留跨 tick）、实现真实 `posprofit/closeprofit`、对齐 `handle_init` 为实盘「先 `on_session_begin` 后 `on_channel_ready`」、修 `stra_get_undone` 括号、模拟拒单发 `on_entrust(false)` 不发误导性 `true`、`on_session_begin` 无条件滚今仓与清理跨日 `postTask`、`procOrder` 不持引用跨回调、`stra_cancel_all` 对齐空串语义并返回 id 列表、修 CSV 列数。

---

## 3. 维度一：与 WonderTrader 框架适配对齐（评分 5.2 / 10）

### 3.1 框架线程与回调模型真貌（代码 + `/proc` 栈符号化实证）

很多历史误诊源于对「UFT 引擎怎么驱动策略」的错误想象（如以为行情进 `RtTicker` 队列轮询、以为 `on_session_begin` 每日调、以为 `stra_cancel_all` 走账户级匹配）。经源码与线上栈 `addr2line` 实证，真实模型如下：

```text
[main 线程 TID 2146900]  (常态 while(!_to_exit) sleep_for(10ms), _to_exit 为普通 bool 由信号回调写)
  WtUftRunner::run (src/WtUftRunner/WtUftRunner.cpp:354-369):
   _uft_engine.run() → 同步执行策略 on_init → on_session_begin(★全进程仅这一次!)
   → _parsers.run() → _traders.run() (同步 DoLogin, Esunny Init 最多 12×15s 阻塞主线程)
   → ShareManager::start_watching(2) → while(!_to_exit) sleep(10ms)

[行情: Dstar Quote SDK 线程]
  dstarquote::TEventLoop::Run (libdstarquoteapi.so, epoll_wait timeout=-1, 单次 read 最多 128KB)
   → 内联循环消化本次读到的全部帧, 不排干不返回 epoll_wait（无中间行情队列、不跨线程唤醒）
   → ParserEsunny::OnRtnQuote (★只填 total_volume 不填 volume; 调 getDateTime 含 localtime)
   → ParserAdapter::handleQuote → WtUftEngine::handle_push_quote
   → WtUftRtTicker::on_tick (WtUftTicker.cpp:46-127):
       先 _engine->on_tick (:106)  ★后 set_date_time (:107) ⇒ 回调内 stra_get_time() 读到上一拍时间!
       → WtUftEngine::on_tick (遍历订阅 ctx 直调; 无订阅过滤重写 stdCode 以外的动作)
       → UftStraContext::on_tick (:68-94) [无锁改 _positions 浮盈] → 策略 UftFutuMmStrategy::on_tick [此处才拿 _cb_mtx]

[交易: Dstar Trade SDK 线程 (TCP 模式, 内嵌 TTcpClient)]
  TTcpClient::Run (★被 SetCpuId(0,1) 绑死 CPU 0, 默认 FULL_LOAD: select(timeout={0,0}) 空转满载, 占 ~99% CPU)
   → 交易回报直推 TraderAdapter (向所有 sink 广播, 不滤 isError()):
     onPushOrder → TraderAdapter → UftStraContext::on_order/on_trade/on_entrust
       (★进入策略 _cb_mtx 之前, 先无锁读写 UftStraContext 的 _order_ids/_positions/_details 并写 membin!)
     → _strategy->on_order / on_trade / on_entrust [此处才拿 _cb_mtx]
     (另: on_cancel_reject 经 UftStraContext 直调 _strategy->on_cancel_reject, 策略未覆写且无 _cb_mtx 包装)

[策略/框架自建后台线程 (线上 /proc 栈逐一符号化确认身份)]
  - closeoutTimerLoop ×2 (每策略1个, 200ms 周期=20×10ms sleep; 所有 _cb_mtx 均 try_lock 非阻塞) — 线程健康
  - MonitorBridge writerLoop ×2 (cv wait_for 1s flush, 锁外写 JSON/CSV) — 线程健康
  - FutuHotParamManager livePersistenceLoop ×2 (cv 事件驱动, 失败 2s 重试, fsync+rename 原子写) — 线程健康
  - FutuUiBridge ioLoop ×2 (poll 100ms 非阻塞 socket, 两端口 8721/8722 各1个线程, 由桥内独立管理) — 线程健康
  - AsyncArbitrageExecutor arbThreadFunc ×1 (仅 EC: 栈符号确认为 arbThreadFunc, 阻塞在 pthread_cond_clockwait
      事件等待, 配置 waitMode: event 已正确生效, 并不是自旋) — 空闲健康, 唤醒过频问题见维度五
  - wtp::EventNotifier::init lambda ×1 (栈符号确认: 每 2ms nanosleep 醒一次调 _asyncio.run_one(), 为 0 订阅者空转)
  - ShareManager::start_watching lambda ×1 (栈符号确认: 每 2µs sleep_for 空转, 每秒 12,435 次唤醒纯空跑)
  - DstarTradeImpl::Run (SetCpuId 第2参=1 强制开启的交易 SDK 日志写盘线程, 绑 CPU 1, TakeTimeWait+fwrite+fflush)

[下单/撤单链路 — 全同步无发送队列]
  策略回调(timer 在 _cb_mtx 内) → ctx->stra_buy/sell/cancel
   → 每笔单独持进程全局 orderApiMutex (MA/EC/MD/TD 共享同一把 recursive_mutex)
   → TraderAdapter (多把 SpinLock _mtx_pos/_mtx_orders、ActionPolicy 规则遍历、WTSPoolObject 池锁)
   → TraderEsunny (临时大写 string、WtKVCache mmap+自旋锁、m_pendingMtx 与回报线程共享 mutex、日志链)
   → libdstartradeapi.so ReqOrderInsert/ReqOrderDelete (栈分配 32KB 并 memset + send syscall)
   ★只有回报异步; 发送本身在调用线程持锁同步跑完才返回。
```

**线程模型三个关键推论**：
1. **Esunny 首笔 tick 早于/并发于 `on_session_begin`**：`_uft_engine.run()` 里先调 `ctx->on_init()`（策略 `on_init` 末尾已订阅本地分发表），随后才 `on_session_begin`，而 Esunny 行情 SDK 在更早的 `init` 阶段已 `Start()`；`WtUftRtTicker::_thrd` 在 `on_session_begin` 跑完后才创建（`WtUftTicker.cpp:144`），此前 `on_tick` 在行情 SDK 线程直接内联执行 → **首笔 `on_tick` 可以在 main 线程执行 `on_session_begin` 时并发进入策略**，仅靠策略 `_cb_mtx` 互斥（`on_init` 本身无 `_cb_mtx`）。
2. **`on_session_begin` 每进程仅一次、`on_session_end` 生产几乎不可达**：`on_session_end`（`WtUftTicker.cpp:147-196`）要求分钟推进且处于交易时段内等窄条件，正常收盘/停机不触发。策略中所有挂在 `onSessionBegin`/`onSessionEnd` 的「日切重置/收盘 flush/`_async_arb->stop()`」都因此形同虚设或只能靠 cron 重启兑现。
3. **`SignalHook` 把任何线程的崩溃放大成「进程假死、日志冻结」**：`src/WTSUtils/SignalHook.hpp:110-130,152-155` 对 `1..NSIG` 几乎所有信号注册 handler；SIGSEGV/SIGBUS 触发后调带锁 `WTSLogger` 与 `print_stack_trace` 再调 `g_exitHandler`（`WtUftRunner.cpp:40-45` 只把 `_to_exit=true`），**随后从信号 handler `return` 回未推进的 faulting PC**（跳过 `exit`）→ 重新执行出错指令再崩 → 死循环刷屏或 logger 锁重入死锁（logger 锁被崩掉的那次持有时直接死锁，后续日志全冻）。**这精确解释了历史悬案：12-09 14:52:02 盘中 segv 后 `"segmentation violation"` 刷屏 + `"Exit flag is true"` 洪流后日志冻结、14:58 closeout 未执行；12-09 00:15 SIGBUS 后「进程幸存通道死」；以及 8/19 退出竞态 117 万行刷屏。** mmap 脏页在进程正常 `exit`/`_exit` 甚至异常退出内核回收 VMA 时都会写回 page cache，返回 faulting PC 并没有保住优雅停机，反而剥夺了看门狗靠「进程死亡」发现故障的机会。

### 3.2 本维度适配良好的方面（核实无误）

- 已覆写的 `UftStrategy` 回调全部带 `override` 且签名一致（`UftFutuMmStrategy.h:271-327`），无函数隐藏导致基类空实现被调的情况。
- 方向与开平语义三层自洽：`on_trade`/`on_order` 的 `isLong` 是持仓方向，`FutuRuntimeOps.cpp:75` `is_buy=(isLong==isOpen)` 与 `UftStraContext.cpp:146` `isBuy=(isLong&&offset==0)||(!isLong&&offset!=0)` 完全等价（平多 `isLong=true,off!=0 → 卖`；平空 `isLong=false,off!=0 → 买`）。经 Esunny `wrapDirectionType`/`wrapOffsetType` 正反代入全部正确，**策略实盘发单方向没有反**（切勿拿 HFT 语义去乱改它）。
- TCP 通道下 FAK 为真 IOC（`WOF_FAK → IOC`），`seatindex: 0` 原 `0→1` 强制回退已删除（20033 已根治），Init 12×15s 重试代码已在。
- `preclose`/`pre_settle`/涨跌停板价均已映射（`ParserEsunny.cpp:361-364`），`preclose=0` 属仿真柜台下发值；用户裁定「禁 `pre_settle` 静默顶替」在策略中严格执行（0 处回退 `pre_settle`）；H1c 三处强平门（正常 `checkRisk`、halt 期 `_monitorHardGatesWhileHalted` 补传第 4 参、ARB EMERGENCY）与 `CLOSE_BASIS_MISSING` 每交易日一次告警均已接通。
- 12-22 启动 `pos_bod=0` 假亏修复在首启链闭环（`onSessionBegin` 先 `markPositionRestorePending` → `onChannelReady` 同步 membin 后 `reanchorPosBodAfterSync` 清 pending）；`on_session_end` 不触发已由 section break + closeout + 周期 live 输出绕开；`ParserEsunny` 订阅 `commodity` 白名单过滤跳过无日志（外部限制）但线上 `mdparsers.yaml` `commodity: ec|ma` 覆盖当前 MA/EC（注意郑商所代码大小写链路一致，策略 C++ 内无 `toupper/tolower` 画蛇添足）。
- 10-18 后实盘 `UftStraContext::stra_cancel_all`（`:905-925`）已改为遍历本 ctx `_order_codes` 按原串匹配逐 id 撤，**不会跨策略误撤同进程兄弟实例挂单**（原 AGENTS:843「按 `getFullCode` 账户级匹配误撤/不撤」对实盘 ctx 层已过时；回测 mocker 仍不同，见 CORE-14）。

### 3.3 其余重要框架适配问题（`CORE-04/06/07/08/09/11/14` 之外的补充）

| 编号/级别 | 问题与位置 | 根因与触发 | 影响与建议（层级/风险/验证） |
|---|---|---|---|
| **D1-01 P1** | **`UftStraContext` 内部共享状态在策略 `_cb_mtx` 之外无锁跨线程读写，且先 `buy` 发送后 `registerOrder` 登记**（`UftStraContext.cpp:892-898,927-941`：先 `auto ids = _trader->buy(...)` 循环发完所有子单，返回后才 `registerOrder` 写 `_order_ids`/`_order_codes`；而 `:122` `on_trade` 无锁 `is_my_order` 查 `_order_ids`、`:610/685` 查、`:68-90` `on_tick` 不拿 `_pos_blk._mutex` 遍历 `pInfo._details` 写 `_position_profit`，TD 侧 `on_trade` `:251` 持锁 `emplace_back` 使 `_details` vector 扩容） | `orderApiMutex` 只锁策略主动发单侧，框架回报侧 `on_trade/on_order/on_entrust` 读 `_order_ids` 时既不拿 `orderApiMutex` 也不拿 `_cb_mtx`（`_cb_mtx` 要到 `:604` `_strategy->on_trade` 才加）；MdSpi/timer 发单写 map 与 TdSpi 读 map 跨线程并发 | ① `_order_ids` unordered_map 一边 insert/rehash 一边无锁 `find`/遍历 = 确定性 C++ 数据竞争 UB（随机崩溃/死循环）；② `_details` vector 读端遍历旧数组遇写端扩容 = UAF 与往垃圾指针写 double 堆破坏；③ `TraderAdapter` 拆多子单发送时第 1 笔已发出但 `ids` 还没返回注册 → 极快回报到达被 `is_my_order` **静默丢弃且不打 ORPHAN 日志**（永不入账）。**属框架外部限制**：根治需授权框架（给 `_order_ids`/`_order_codes` 加专用小锁且锁内绝不调回调、`localid` 生成后调 SDK 前预登记、`_details` 遍历与写同锁）；策略层可做的是减少发单线程域数量并靠重启前柜台对账兜账。验证须用 TSAN 并发压测复现 |
| **D1-02 P1** | **合约代码格式无归一化，三段/裸码触发越界写或 SIGSEGV，配置注释谎称自动归一化**（`FutuConfigLoader.cpp:172` 原样读 `ci.code` 零校验；`src/WtFutuCore/config/config.yaml:73` 注释写「两段或三段均可，框架自动归一化」不实；本地 `dist/WtRunnerFutu/config.yaml:79-86` 样例正是三段 `SHFE.ag.ag2608`） | `TraderAdapter::getContract`（`:448-455`）按第一个 `.` 切：三段 `SHFE.ao.ao2609` 查合约号 `"ao.ao2609"` 返回 nullptr，而 `buy/sell`（`:706,993`）不判空 `cInfo->getCommInfo()` → SIGSEGV；无点裸码使 `StrUtil::findFirst` 返回 `npos`（`SIZE_MAX`），`buf[npos]`/`wt_strcpy` 越界写崩；三段若绕过到 `on_tick` 订阅匹配也收不到行情（`_tick_sub_map` 存两段） | 当前线上用两段码未踩雷，但任何人照注释或本地样例改一次配置即崩或整日零行情。修复【策略层】：`FutuConfigLoader` 强制校验并归一化 `ci.code` 为两段 `fullCode`（非法格式直接拒绝加载），查重与 arb `leg` 同步用归一化码；修正 yaml 注释与本地样例；`stra_cancel_all` 直接传下单时登记的 `ci.code` 原串（见 CORE-14 根治回测三段失配）。框架层 `getContract` `npos` 保护加判空 |
| **D1-03 P1** | **启动 fail-fast 全链失效：`init` 返回 false 被 Runner 忽略（12-22 同合约查重形同虚设），同 `id` 覆盖致 `UftStrategyMgr` delete 旧策略而 ctx 持悬垂裸指针 UAF** | `WtUftRunner.cpp:233` `stra->self()->init(params)` 不接返回值，随后照常建 `UftStraContext` 并在引擎 run 时调 `on_init`；策略 `init` 中配置失败/静态 owner 查重 `return false`（`UftFutuMmStrategy.cpp:288,312`）被完全架空，`on_init` 也不查标志；`ApplicationDeps::validate` 打「startup aborted」也只 return false 被 5 个调用点全忽略；`FutuModuleAssembler.cpp:514-517` 遇到不支持的 `signalAggregator.model.type` 直接中途 `return` 跳过 `wireDeps` 却仍继续跑完 `on_init`（`_coordinator` 半装配：因 `!_trading_state` 报价不挂，但风控/closeout 也失效而进程显示正常初始化）。`UftStrategyMgr.cpp:117` 同 `id` 直接 `_strategies[id] = ret` 覆盖 delete 旧策略，而第一个 `ctx1` 的 `_strategy` 裸指针未置空且两 ctx 同 `_name` 会 mmap 同一套 membin 互写 | 两个策略重复占用同合约时本应「拒绝加载」，实际两实例都起来跑、各自用独立本地账互不感知 → 双倍下单与双重敞口；重复 `id` 启动即 UAF 与 membin 互踩。修复【策略层自救】：`init` 所有失败出口设 `_init_failed=true`，`on_init` 第一行检查并置 `_startup_aborted`（FATAL 日志，拒启动发单线程/订阅/报价，`canQuote` 与各发单入口恒拒发），`assemble` 所有失败统一汇入 fail-closed 尾部而非中途裸 `return`；`validate` 返回值必须检查。【脚本/框架】`start.sh`/`wt_restart.sh` 加 yaml `id` 唯一与归一化合约冲突预检；框架层（授权）`UftStrategyMgr` 拒覆盖、`WtUftRunner` 检查 `init` 返回值 |
| **D1-04 P1** | **`membin` 无容量守卫且线上 VMA 四块首尾 0 间隙相接（跨策略相邻），换日先 `memset` 后清零无 `_size` 钳制；`mannual.yaml` 急救工具有 4 个实锤安全 bug**<br>`UftStraContext.cpp` `DATA_SIZE_STEP=200000`（12-22 已从 8000 改来），`_capacity` 只写不读，追加全部裸 `_size++` 无上限检查。线上 `/proc/PID/maps` 实测 8 块映射**全部足容 20MB 级**，但 MA `round→trade→order→position` 四块以及 MA `position` 紧挨 **EC `round`** 之间**没有任何 guard page 间隙**：越界写先静默改写隔壁 `membin`（mmap 脏页回写**污染隔壁策略磁盘文件**），越过整片末端才 SEGV。`load_local_data`（`:1220`）先按文件头 `_size` `memset` 再 `:1224` 清零且不校验 `_size`（坏 `_size` 直接覆写相邻 VMA/崩溃，文件头 `_size` 未修复则每次重启必崩）；四块非原子换日，`kill -9` 可留半同步状态；`order.membin` 只在首帧写 `_direct=0` 硬编码、后续 `_left/_state` 永不更新 | `mannual.yaml` 四个代码级 bug（`:1084-1170`）：①先 truncate 重建 `position.membin`，后 `ayDetails->get(i)` 若 YAML 是 map 返回 NULL 未判空解引用 → **清光了旧账才崩，且原 mannual 文件没改名下次重启继续崩**；②解析失败/缺 `details` `break` 后，`:1168-1170` 在循环外**照样改名 `mannual.yaml` 吞掉文件** → 操作员见文件消失以为成功，实际旧假 `position.membin` 原样加载（「假成功」比报错危险）；③无效合约 `continue`（`:1140`）仍按原数组下标 `i` 写 `_details[i]` 而只 `_size++` → 第 0 项无效第 1 项有效时有效数据落到 `_details[1]` 而 `_size=1`，**导入有效持仓即丢**；④重映射 `_pos_blk._file.reset` munmap 旧块但 `_positions` 旧 `DetailStruct*` 未清（UAF），`YAML::Load` 无 `try-catch` 异常沿 TD C 回调上抛 → `std::terminate`。另 `load_local_data`（`:1231-1250`）从不 `_positions.clear()`，跨日同进程二次加载会 `_volume +=` 累加翻倍并留悬垂指针 | 当前线上 `position.membin` size 为 20/139/87 条（远未到 20 万），但 `trade.membin` 跨日累计 `_size` 已达 813/569 且 10 万笔成交即达 20 万行；真正高频风险是运维用 `mannual.yaml` 清假仓时踩到上述假成功/丢仓/崩溃。框架根治需授权（且只改 `.cpp` 函数体/文件级静态辅助不改 `sizeof(UftStraContext)`）：按映射字节长度算最大容量做写入前守卫与超限告警、`load_local_data` 先钳 `safe_size` 再先置 `_size=0` 后 `memset` 最后换 `_date`、重载前先清 `_positions`；`mannual.yaml` 先全量校验通过（异常捕获、Sequence 类型、裸码存在、`isfinite(volume)`、`direct∈{0,1}`）再临时文件替换并紧凑写 `write_idx`，只在成功分支改名归档。【脚本/手册，无需改 C++】立即写 `validate_mannual.py` 预检工具并规定放入前备份 membin；写明同日盘中放入 `mannual.yaml` 不会在同日重连消费（只在 `_tradingday != tradingday` 的 `on_channel_ready` 消费）、`localNet` 配置覆盖未实现；在巡检中对 4 个 membin 头 `_size` 超 80% 容量预警 |
| **D1-05 P1** | **`TraderEsunny` 快照/Init ready 链与 `TraderAdapter` 严格顺序状态机存在卡死竞态；`ParserEsunny` 订阅与断线重连不可见且 detached 线程停机 UAF**<br>交易 ready：`TraderEsunny::queryOrders/queryTrades` 为空实现（`:1781-1788`），`OnApiReady` 同步连投 account→position→orders→trades 后，靠 `TraderAdapter::onRspTrades:1917` 末尾再调一次 `queryAccount()` 的异步响应第二次触发 `onRspAccount` 才置 `AS_ALLREADY`；但 `TraderEsunny.cpp:1582` `queryAccount` 有 **5s 节流**，而每次成交 `onPushTrade` 末尾（`TraderAdapter.cpp:2299`）也会调 `queryAccount` 刷新节流戳——若开盘/重连窗口前 5s 有成交，`:1917` 关键查询被节流吞掉，而前一次请求的响应若早于状态切到 `AS_TRADES_QRYED` 到达又被 `onRspAccount:1603` 状态门丢弃 → **永卡 `AS_TRADES_QRYED` 不发 channel ready**。另 `m_ayPositions/m_ayOrders/m_ayTrades` 在运行期回调中也 append、只在 `OnApiReady` 投递后 clear → 下次 `OnApiReady` 可能混入历史累积项重基线 `_undone_qty/_close_freeze`；`onRspPosition` 只更新本次出现的合约不清缺席旧 key，柜台全量查询省略 0 仓合约时留下幽灵可平量 | 行情订阅：① `stra_sub_ticks`（`UftStraContext.cpp:1036`）只登记引擎本地 `_tick_sub_map`，**不调网关 `IParserApi::subscribe` 也不触发上游订阅**——策略新增合约但忘了同步改 `mdparsers.yaml` 的 `commodity` 白名单，则永远无行情且日志假打「Market Data subscribed」；`DoSubscribeMD` 白名单不匹配静默跳过不打日志；② `ParserEsunny` `OnDisconnect` 置 `m_bReady=false` 后，`OnApiReady` 只置 true 不主动补发订阅，恢复完全依赖闭源 SDK 黑盒；`ParserAdapter` 不实现 `IParserSpi::handleEvent` 无人响应 `WPE_Close`；③ `ParserEsunny.cpp:534` `std::thread(&ParserEsunny::DoSubscribeMD, this).detach()` 裸捕 `this` 最长运行 60s，析构不 join，退出时 `SubFlagGuard` 访问已析构 `mtx` UAF | 框架层修复（需授权）：交易 ready 改为幂等汇合 latch（或用允许乱序迁移的 `_state` 编码不改类布局），`OnApiReady` 末尾的 `ReqQryFund` 走不节流的内部直发函数，`m_ay*` 投递前 swap 到局部数组并立即清成员；行情 `OnApiReady` 若已有订阅记录主动补发，`DoSubscribeMD` 改可 join 成员线程、白名单跳过打 WARN；`stra_sub_ticks` 语义在文档/日志写明只影响本地分发、上游订阅由 `mdparsers.yaml` 决定 |
| **D1-06 P1** | **`Stra` 系列参数/返回值与 `IUftStraCtx` 契约注释矛盾，拒单被 `TraderAdapter` 聚合判重与双扣 `undone` 破坏** | 见 CORE-03 与 CORE-14：`undone` 无买卖正负却在 `ArbExecutionBridge.cpp:118` 被 `undone>0` 用作线上 arb 在途判据（线上 MM 常驻挂单使 `undone` 恒正 → **这是线上当前就存在的逻辑污染，不只是回测问题**）；`TraderAdapter::getContract` 裸码 `npos` 越界写（D1-02）；`UftStraContext::on_tick` 算引擎浮盈不判 `tick->price()>0`（CORE-12d） | `ArbExecutionBridge` 在途判断改为只查本策略 `OrderRouter` 的 `Source::ARBITRAGE` 活跃有效单或 `AsyncArbitrageExecutor` 自身 pair `in_flight`（纯策略层可改，去掉 MM 挂单对 arb 决策的污染）；其余归框架修复 |
| **D1-07 P2** | **`_order_codes` 只进不出、`TradeId==0` 去重隐患与 Esunny `matchId` 边界、`UftStrategy` 未覆写 `on_cancel_reject` 顺带暴露的网关层重复上报偏差** | ① `_order_codes` 只在 `stra_cancel_quote` 删，`stra_buy`/`order`/`cancel` 正常终态从不删 → `stra_cancel_all` 每次扫全历史死 id 调 cancel；② `TraderEsunny::makeTradeInfo:792` 当 `MatchId==0` 时仍写 `TradeID="0"`，进入 `TraderAdapter` 非空去重（`:2177` 只判 `tradeId[0] != '\0'`）→ 第一笔 `MatchId=0` 成交入账后当天同交易所后续所有 `MatchId=0` 成交全部以 `tradeid=0` 去重丢弃（线上今日 `DUPLICATE TRADE` 为 0，属条件触发隐患）；③ `handleCancelReject` 的 Z1(a) 重推终态分支（`TraderAdapter.cpp:2351-2361`）因 `_orders` 在终态时已 erase（`:2129`）而不可达；④ `doQuoteEntrust` 里 `_known_localids.insert` 未像 `doEntrust` 那样拿锁（`TraderAdapter.cpp:444` 对比 `:398`）——未来开 `useBilateralQuote` 时是跨线程 hashset 写竞争 | 框架层（授权）：`TradeID` 在 `MatchId==0` 时用 `OrderId+SerialId` 组合或留空跳过去重；`TraderAdapter` 对 `"0"` 视为无效 ID；`_order_codes` 终态清理（配合 D1-01 同一把小锁）。策略层：保持 `useBilateralQuote=false`（当前已 false 并拒绝开启冲突校验，良好） |
| **D1-08 P2** | **GFD 型 arb 腿录入 `UnifiedOrderTracker` 后被 MM 的 10s 超时/STALE 自动撤单抢占（120s arb 超时失去作用）并可能 zombie 连坐停 MM** | `ArbExecutionBridge.cpp:255-269` `trackArbOrder` 把 arb 单录进共享 `UnifiedOrderTracker`（本意自成交/在途统计），但 `UnifiedOrderTracker::checkAutoCancel` 循环只判 `isActive && !isPendingCancel`，**不判 `order.isMMOrder()`** → 对 arb 单也执行 MM 的 `maxAgeMs:10000`（线上配 10s）与 STALE 撤单；而 arb 自身超时是 `inFlightTimeoutMs:120000`（120s，差 12 倍），且 arb 非 θ 网格开仓默认 `order_flag=0`（GFD）、线上配置亦有 GFD 平仓项 | 当前线上主策略 `theta_grid` 开仓强制 FAK（`grid.shadow: true` 只观测）使实际 GFD 开仓成交前存活较短，但 GFD 配置项与非 θ 默认真实存在。修复【策略层】：`checkAutoCancel` 的自动撤单与 MM zombie 自动升级只作用于 `isMMOrder()` 的单，非 MM 单保留统计与 STP 功能但撤单交给 `OrderRouter`/arb 自身超时链。验证：同合约各放 1 笔 MM 与 1 笔 arb 单推进 30s，断言自动撤单只含 MM 单 |
| **D1-09 P2** | **`Channel` 域命令滞留饿死：单飞队列被占时 `ChannelLost` 入队后若无新 Td 回调将永不被消费，`_channel_ready` 仍 true 继续报价** | 策略 `_pending_cmds` 分 Session 域与 Channel 域；`UftFutuMmStrategy.cpp:1309-1313,1345-1346` 在 `_cmd_executing` 被占时入队后返回，而 `on_tick:976` 只 drain Session 域（过滤掉 Channel 域），Channel 域只能由下一次 Td 回调触发 drain——**恰在 `on_channel_lost` 这种「TD 断线后再无新 Td 回调」场景**，断线命令滞留在队列里无人执行 | 使断线后 `on_channel_lost` 的 cancelAll/halt 被推迟，行情 tick 还在到时 `_channel_ready` 仍 true 继续报价（若有本地缓存价）。修复【策略层】：用已有 200ms `closeoutTimerLoop` 在 `try_lock(_cb_mtx)` 成功后顺带尝试 drain 可安全跨域执行的命令（或设置 Td 无关的定时 drain 兜底），不依赖新 Td 回报到达。验证：单测模拟 `_cmd_executing` 占用时入队 `ChannelLost`，释放后无新 Td 回调也能在定时兜底中被消费 |
| **D1-10 P3** | `TraderAdapter` `riskmon` 频率限制 7 处调用全被注释（yaml 配置形同虚设）；`TraderAdapter::getPosSnapshot`/`actpolicy` 平今可用缓存偏差；`EventNotifier` MQ 订单/成交重载若未来接线有 `retain` 漏 `release` | `TraderAdapter.cpp:467,700,987,1266` 等 `checkCancelLimits/checkOrderLimits` 全部被注释（`cancel_total_limits:470` 等只读不执行）；`EventNotifier.cpp:218` `ordInfo->retain()` 后异步 lambda 内未配平 `release()`（当前该接口零调用，仅隐患） | 框架层待授权：作为柜台无关防失控保险丝评估恢复通用限速（设高上限，closeout 豁免或高优先级），不解析错误码；未来若接线 MQ 订单/成交接口先补 `release()`。 |

---

## 4. 维度二：项目架构设计（评分 5.2 / 10）

### 4.1 总体架构判断与亮点

本项目呈现出鲜明的「**新旧两套架构基因叠加**」形态：

- **新做的底层组件工程质量明显高出一截**（这些设计方向应当保留并发扬）：
  - **热参 live 内核**：纯 POD 状态与命令（`FutuHotParamLive` 全有 `is_trivially_copyable` 编译期断言），IO 线程只做 JSON→POD 解析和口令/限流，唯一执行器在 `_cb_mtx` 内运行，后台 `livePersistenceLoop` 线程拿纯 POD 任务副本在锁外做 JSON 编码、`fsync`、原子 `rename` 与 `history` 归档——**真正做到了单写者属主、执行与持久化彻底解耦**（不读 `cur` 后台线程从不碰 `Targets` 组件指针）。
  - **`FutuUiBridge`**：独立 IO 线程从不抢 `_cb_mtx`，快照与参数状态走定长 POD + SeqLock（写段只做序号奇偶与 `memcpy`），命令/回执队列互斥锁只做内存 push/pop，IO 在**锁外**做 JSON 序列化与非阻塞 socket `send`；双口令、`admin_auth` 常量时间比较、慢客户端缓冲隔离、断连 `cmd_seq`/`conn_id` 回执路由到具体连接——边界干净。
  - **`MonitorBridge` 异步化**与 **`SpreadOptimizer` 参数 SeqLock 快照**：写盘全在后台 writer 线程且从不解引用 `_portfolio`；`SpreadOptimizer` 所有计算入口统一走 `snapshotParams()` 值快照（无旁路裸读 `_params` 的假 seqlock）。
  - **B+ 订单槽不确认不挂新单**与 **`HaltReasons` 实例位图隔离**（消除 11-06 进程级 static 污染）方向正确；`friend` 总数从 12-05 至今其实一直是 **2 个**（没有变多，之前「20 个」指 `processTradeFill` 里 `auto&` 别名行数，当前为 21 行）。
  - 头文件 `#include` 有向图经脚本 Tarjan SCC 检查 **0 环**；所有后台自建循环线程对 `_cb_mtx` 全部 `try_lock`（从不阻塞 `lock`），且桥 IO 与热参写盘锁序严格单向（不反向抢 `_cb_mtx`），**未发现确定性 AB-BA 死锁环**。
  - 策略层**柜台错误码解析为 0 处**（规则零回潮）；`maxPosition` 没有被用作报价 skew 分母（delta/position 分层主链遵守裁定）。

- **未完成的架构重构主体问题**：
  - **「函数外移换壳」而非「数据属主组件化」**：5A 拆分把 `UftFutuMmStrategy` 原来的回调函数体用 `friend class FutuModuleAssembler / FutuRuntimeOps` + `auto& x = s._x` 别名搬到另外几个 `.cpp` 文件里。经脚本统计，两个 friend 共建立 **100 行私有成员别名声明**，正文读写私有字段 **506 次**，**直接触及 44 个不同的私有字段**（策略壳私有数据成员总共约 57–60 个，即 **75% 的私有字段被外部两个 friend 类直接读写**）：`FutuRuntimeOps` 在 8 个静态函数里直接改 `_trading_state`（`:612,619,667,751`）、直接 `_risk_monitor->resetDaily/resetCloseout/haltTrading`、直接循环 `quoter->cancelAll`；`FutuModuleAssembler` 一边装配一边**反向改写已加载的策略 `_config`**（把 coordinator 开关写回 `_config.modules`、用 session 推导值覆盖 `_config.closeout.close_time`）。这不是编译器可约束的组件边界，而是跨文件共享同一堆可变字段的过程式代码，改字段归属全靠 grep。
  - **`ApplicationDeps` 是伪装的「全量 Service Locator」**：`ApplicationDeps.h:5-11` 注释声称「各组件按值切片拷贝自身所需子集」，但代码里只有**一个 30+ 字段的超集 struct**，`RiskCoordinator`、`CloseoutOrchestrator`、`ArbExecutionBridge`、`RiskLiquidator` 的成员 `_deps` 全部是完整 `ApplicationDeps` 按值拷贝。于是一个只该做价格截断的 `RiskLiquidator` 类型上就握着 `quoters`、`order_router`、`risk_monitor`、`halt` 回调等全部指针；且同一个对象在 struct 里存两份字段别名（`router` 与 `order_router`、`async_arb` 与 `arb_executor`）靠人肉保持同步。同理 `RiskLiquidator` 被实例化了**两份**（策略成员 `s._liquidator` 和 `RiskCoordinator` 值成员 `_liquidator`）。

### 4.2 两套下单栈与上帝流水线（God-Pipeline）

- **`OrderRouter` 并不路由主做市单**：类名虽叫「下单路由器」，实际只服务非 MM 源（`ARB/HEDGING/CLOSEOUT/RISK_REDUCE`）；主做市 `FutuQuoter` 直接 `_ctx->stra_buy/sell`（`FutuQuoter.cpp:389,417,472,515`）。由此形成：
  - **两套下单栈与两套频控窗口**（`FutuRiskMonitor` 全局滑窗 `_order_times` vs `OrderRouter` 分源 `_rate_counters`），互不相通——closeout 发单不计入 `RiskMonitor` 的下单速率，router 的分源限速也管不到 MM；
  - **两套撤单与 pending 统计** → 逼出大量「跨源互盲补丁」（如 HALT 时手工豁免 `CLOSEOUT` 源单、`forceFlat` defer 给 closeout 防双卖），而这些补丁又因为状态判断口径混用（CORE-02 的 `isCloseoutTriggered`）产生新的死锁/让位黑洞。这是「打补丁—引入跨源冲突—再补丁隔离冲突」循环的架构根源。
- **未拆开的巨型函数（§20.9 批 3 余量至今 100% 未做）**：`FutuModuleAssembler::assemble` **705 行**（`:63-767`）、`StrategyCoordinator::processQuoting` **269 行**（`:1234-1502`）、`processTick` **250 行**（`:558-807`）、`ArbExecutionBridge::onTick` **420 行**（`ArbExecutionBridge.cpp:22-441`）、`RiskCoordinator::checkRisk` **301 行十步链**（`RiskCoordinator.cpp:119-419`）。特别注意：**`checkRisk` 段函数化在批 3 原方案（`AGENTS.md:7207`）里明确列过，却在实施记录（`AGENTS.md:7287-7295`）的「已完成」和「余量」两边都没列——管理台账直接掉单**，后续配对的 A/B 验证只跑了已完成项，从未验证过这些函数化拆分（因为根本还没做）。11-12 审计列为「扩品种前必须」的 `ContractRuntime`（聚合 per-code 状态）与 `StrategyContext`（取代 friend）也均未做：per-code 状态仍散在 `_quoters`、`_spread_optimizers`、`_signal_aggregators`、`_market_data`、`_last_mid`、`_hr_slow`、`_halt_quoting_state`、`_last_quote_params`、`_last_requote_ms` 等十余个独立字符串 map 中，同一 tick 对同一 `code` 重复哈希查找十几次。

### 4.3 七套交易/停报状态并存与恢复路径漂移

「现在到底能不能报价、为什么停」在系统里没有单一事实源，而是 **7 套关联状态各自维护**（`CORE` 外的重要结构性根因）：

| # | 状态载体 | 实际写入点与保护 | 一致性缺陷 |
|---|---|---|---|
| 1 | `TradingState.phase`（`MmPhase`：`QUOTING`/`CLOSEOUT`） | `enterCloseout`（3 处）/`exitToQuoting`/`reset`；atomic 字段 | 白盘 closeout COMPLETED 后永久 `enterCloseout` 锁死（CORE-02）；`on_session_end` 偶发触发也进 closeout 难恢复 |
| 2 | `TradingState.qphase`（`QuotingPhase`：`NORMAL/TOXICITY/MARKET/ERROR/RISK_HALTED`）+ `long/short_blocked` | 至少 **5 个类、20+ 处**写入（`RiskCoordinator`、`StrategyCoordinator`、`FutuRuntimeOps`、`UftFutuMmStrategy` 直接写 `arb handleRiskAlert` 等） | 单值相位被多合约共享导致跨合约 `MARKET` 互踩（§6 详述）；`reset()`/`resumeFromRisk()` 多字段逐字段 store 非原子复合；`canQuote()` 只看 `phase==QUOTING && qphase==NORMAL`（不查 RM 布尔） |
| 3 | `FutuRiskMonitor` halt/pause/block 布尔组 | `_trading_halted`、`_quoting_paused`、`_long_blocked`、`_short_blocked`、`_halt_category` | `isTradingHalted()` 与 `qphase==RISK_HALTED` 常不同步（注释 `:1700` 自承 `haltTrading()` 不联动 `qphase`）；`RiskCoordinator` 的 `BLOCK_SIDE_LONG/SHORT` 分支只调 `ts.blockLong()` + `rm.pauseQuoting()`，**从不调 `rm.blockLong()`** → `RM._long_blocked` 恒 false（直接造成影子对账假分歧） |
| 4 | `HaltReasons` 实例位图 + 全局 `HaltGate::_mode` | 位图三方写（TS/RM/RC）；`_mode` 为类级 `static inline atomic`（`HaltGate.h:112`），线上 `legacy` | 门禁当前只读 legacy；若切 `union/bits`，`bits != 0` 把单合约 zombie、单边 block、rate 位都当成**整策略全局停报**（粒度与 legacy 不同），且 `HaltGate` 只接了 3 个门禁点，其它地方仍各读各的布尔 |
| 5 | 合约级 zombie 闩锁与计时 | `RM._zombie_halt` map（zombie 闩锁锁）+ tracker `_zombie` 集合 + `StrategyCoordinator` 侧 `_zombie_latch_ms` map | 三份集合不同源；位图只一个 `HR_ZOMBIE_LATCH` 位表达不了「具体哪个合约」；`processAutoCancel` 被早退跳过时释放逻辑也停摆（CORE-07） |
| 6 | Closeout 双状态机 | ①`FutuRiskMonitor::_closeout_state`（`CloseoutSub` 8 态）②`CloseoutExecutor::_phase`（复用同一 `CloseoutSub` 枚举但独立流转 `ASSESSING/EXECUTING`）+ `CloseoutOrchestrator` 多个布尔标志 | **RM 状态机实际只会进 `IDLE/TRIGGERED/DRAINING/COMPLETED/FAILED/RETRYING` 6 态**，`ASSESSING/EXECUTING` 只在 executor `_phase` 内流转 → `RM::isCloseoutFlattening()` 里对 `ASSESSING/EXECUTING` 的判断及 Orch/Coordinator 里针对 RM 状态的这两个 `case` 全是**死分支**；`FAILED_FINAL` 又不是独立状态只是布尔闩锁（CORE-09） |
| 7 | 其它局部暂停/节流门 | `_rate_breach_since_ms`、`_section_break_active`（全实例 1 个 bool 跨合约共享）、`_toxic_pause_active`、SideFillBreaker per-code map、LimitPricePolicy 4 个 set | `_section_break_active` 单 bool 跨合约互相影响且 `resetSession` 不复位；多套门叠加导致行为难以静态推导 |

**恢复路径未完全收敛到 `RiskResume::apply`**：
- 公共核 `RiskResumeHelper.h:32-60`（`RiskResume::apply`）已被 3 处调用，但：
  - **同一函数内两条恢复分支不一致**：`RiskCoordinator::checkRisk` 路径 A（halted 分支 `checkAndRecover` 成功 `:134-145`）手写 `resumeFromRisk + unblock`，**漏调 `RiskResume::apply`（漏 `riskWiden().reset()` 与 `RM.resumeQuoting()`）**；路径 B（`violations.empty()` 分支 `:399`）才调 `RiskResume::apply`。
  - `RiskResume::apply` 内部顺序是「先 `ts.resumeFromRisk()` 翻 NORMAL、再 `rm.resumeTrading()`（遇 IRREVERSIBLE 返回 false 但返回值被忽略）」——当前 3 个调用点恰好都有 IRREVERSIBLE 前置守卫所以没误翻（已排除现行误翻指控），但这是脆弱 API 设计。
  - `onChannelReady` 在入口（`FutuRuntimeOps.cpp:440-442`）先**无条件** `_async_arb->setEnabled(true)`，直到 `:627-630` 才按 `isTradingHalted` 关回——arb 线程不持 `_cb_mtx`，在这中间窗口内看到 `enabled=true`（注释自承属无条件复活漏洞，但后置补丁没消除窗口本身）。
- **`halt_shadow` 影子对账指标失真，不能作为 HaltGate 激活裁决依据**：该代码块（`StrategyCoordinator.cpp:756-803`）位于 `processTick` 尾部且在 `if (perf_on)` 内，前面 closeout/section-break/`preCheck`/`checkRisk` halt 早退全部跳过它（**重演了 11-06「被 halt 策略早退采不到影子」的旧病**，实例化位图并没修这个采样盲区），叠加 `RM.isLongBlocked` 恒 false 的假分歧源 → 当前 KPI 里 `halt_shadow=0` 只代表「正常报价的 tick 每分钟抽样碰巧一致」，不是「3 日零分歧达标」。继续维持用户「暂不激活 `union/bits`」的裁定是正确且必要的。

### 4.4 并发、锁与生命周期架构问题（除 CORE 外补充）

1. **跨实例隐藏的串行锁与自旋锁内慢操作**：
   - `OrderApiGuard.h:29` 的 `orderApiMutex` 是进程级单例 `recursive_mutex`，MA 与 EC 虽有各自 `_cb_mtx` 互不干栆，但所有发单/撤单都要抢这同一把锁，锁内再进 `TraderAdapter` 的多把 SpinLock 与 SDK `send`——**MA 的撤单风暴会拉长 EC 发单尾部延迟**。这是保留全局互斥的已知代价（§20.7 已论证），但随着品种增多会线性放大，建议按维度五改为「一轮报价批级一次加锁」而非每笔进出。
   - 项目自定义 `SpinLockGuard`/`RecursiveSpinLock`（`SpinLockGuard.h:16-25,54`）自旋环**没有 TTAS（每次循环都 `test_and_set` 带锁 xchg），也没有 `yield`**，owner 用 `atomic<thread::id>` 每次加锁调 `pthread_self`；而在多个 `std::map`/flag 锁外，还存在**在自旋锁临界区内做慢操作**的点：
     - `SpreadArbitrageManager::checkRiskAlerts`（`SpreadArbitrageManager.cpp:887-893`）在持有 **`_pair_states_spin`（`atomic_flag` 忙等自旋锁）** 期间调用 `_alert_callback` → `handleRiskAlert`，里面做 `fmt::format` 堆分配、`WTSLogger` 日志、嵌套取 `_halt_domain_lock`、再调 `EventNotifier` post！而代码本来已经把 alerts 拷到了局部 vector，只需把回调循环移到 `}` 锁作用域之外即可零风险消除。
     - `_intent_spin`（`SpreadArbitrageManager.cpp:985,1009`）自旋循环里**连 `_mm_pause()` 都没有**（纯空转 CAS），MdSpi `LimitPricePolicy` 每拍调 `getArbCloseDirection` 都会碰它。
   - `_cb_mtx` 内仍存在的同步文件 I/O：`bilateral_stats` 落盘（`StrategyCoordinator.cpp:1965,1988-1989` 与 `appendBilateralLine`）每次先 `::mkdir`（即使目录已存在）再 `open/write/close` 4 个 syscall，发生在 `processTick` 内（5min 一次周期行还落在 `t2q` 计时窗内）或节末/closeout 触发时——热参与 Monitor 写盘都已移出锁，唯独它还在锁内同步写磁盘。
2. **锁外直写状态（`_cb_mtx` 覆盖漏洞）**：
   - **arb 线程 `handleRiskAlert`**（`UftFutuMmStrategy.cpp:346-418`）在 arb 线程上下文直接改 `RM` halt 和 `TS.qphase`（不持 `_cb_mtx`、不投递命令），与 MdSpi/TdSpi 持锁路径并发写多步状态镜像（虽然单字段是 atomic，但跨字段组合可被 tick 读到撕裂组合）。正确架构是**投递紧急命令到策略命令队列，由 `_cb_mtx` 域内统一执行完整风控动作链**（顺带解决它不撤单不强平的问题）。
   - `ToxicFlowDetector::_cache_dirty` 一处无锁写（`ToxicFlowDetector.cpp:84-88` `updateMarketAlpha` 不拿 `_lock` 写 `mutable bool`，与持锁写的 `onSelfTradeCalibration` 并发——当前调用点虽都在 `_cb_mtx` 内，但类自身声明了内部锁保护契约就属于假封装）；`updateCache` 放锁后锁外拷 `_cached_metrics` 返回。
   - `on_init` 末尾（`UftFutuMmStrategy.cpp:706`）调 `publishParamStateToBridge(true)` **没持 `_cb_mtx`**，违反头文件 `UftFutuMmStrategy.h:290` 自己写的「调用方在 `_cb_mtx` 内」契约，而此时 `closeoutTimerLoop` 已在 `:495` 提前启动（timer 在热参初始化与 UI 启动**之前**就已 `std::thread` 起跑）→ 与 timer 并发写桥 `_paramSlot`/`_lastParamPub` 的窄窗口。
3. **析构生命周期链全面倒挂（`CORE` 级 UB 补充详述，对应 `CORE` 候选）**：
   - **框架层（`WtUftRunner.h:62-74` 成员声明逆序析构）**：`_act_policy` 最先析构（活着的 `TraderAdapter` 仍持其指针）→ `_uft_stra_mgr`（倒数第 2）随后析构 **delete 全部策略对象** → 之后才是 `_notifier/_bd_mgr/_data_mgr` 析构 → 然后 `~WtUftEngine` 才第一次 `_tm_ticker->stop()` 并释放 `UftStraContext`（此时 `UftStraContext::_strategy` 裸指针**从不置空**，所有回调 `if (_strategy)` 判空全部通过 → 对已释放策略对象虚调用 UAF）→ 最后 `_parsers/_traders` 析构（只 delete adapter 壳，`~ParserAdapter` 空函数、`~TraderAdapter` 不释放 SDK API 也不 stop 回调，SDK 线程继续调已释放 adapter 的 `m_Sink` UAF 直到进程 `exit`）。
   - **策略自身（`UftFutuMmStrategy.cpp:265-276` 析构函数体）**：
     - 不拿 `_cb_mtx`、不设 `_shutting_down` 标志，在途 MdSpi/TdSpi 回调可与析构并发；
     - **成员声明顺序导致析构顺序错**：`_async_arb` 声明在 `.h:470`，而 `_arb_bridge`(:473)、`_cb_mtx`(:538)、`_trading_state`(:567) 都在它**后面声明** → 逆序析构时 `_trading_state`、`_cb_mtx`、`_arb_bridge` **先析构**，`_async_arb` **后析构**（而 `~AsyncArbitrageExecutor` 里才 `stop→join` arb 线程）→ arb 线程在还活着的最后时刻可能去写**已经结束生命周期的 `_trading_state`**（`handleRiskAlert` `:386` CAS）！且 `_async_arb->stop()` 在正常实盘唯一的提前调用点 `onSessionEnd` 几乎不触发；
     - 析构先停 `_ui_bridge` 后 join `_closeout_timer_thread`（timer 仍在访问 `_ui_bridge`）。
   - **与历史事故的对应关系**：该链与 09-18 teardown `getContract` segv、11-13 部署旧进程 teardown segv、8/19 退出 segv 刷屏高度吻合（只发生在停机窗口，平时不崩是 UAF 踩到了尚未被堆分配覆写的内存）。但注意：**12-09 14:52 盘中 segv 主因不是析构，而是运行时内存/UB + `SignalHook` 返回 faulting PC 放大成假死**（两类机制要分开归因，不能全推给「WSL 环境」）。
   - **修复（策略层内部完全可做，不动框架 ABI——`UftFutuMmStrategy` 由模块工厂内 `new`，改派生类成员布局不影响框架分配）**：① 调整 `.h` 成员声明顺序，让 `_cb_mtx`、`_trading_state`、`_hot_mgr` 最先声明（最后析构），`_async_arb` 先于 `_arb_bridge`/`_order_router`/`_spread_arb_manager` 声明（先于它们析构）；② `~UftFutuMmStrategy` 函数体顺序改为：先 `_async_arb->stop()` join arb 线程 → `_closeout_timer_stop=true` 并 join timer → 再 `stop()` UI/Monitor/热参写盘 → 最后在**拿到 `_cb_mtx`** 保护下设 `_shutting_down=true`（不要在持 `_cb_mtx` 时 join 需要该锁的线程，避免自死锁）；③ 所有框架回调入口在 `FUTU_CB_LOCK_GUARD()` 后第一行检查 `if (_shutting_down.load(acquire)) return;`；④ `onSessionEnd` 若触发**绝不在 `_cb_mtx` 内调用 `stop()`（内含 `join`）arb 线程**（当前 `FutuRuntimeOps.cpp:758` 若在 `_cb_mtx` 内执行 `join` 一个正等 `_cb_mtx` 的 arb 线程就是直接死锁，应改为设原子禁用标志、由析构/回收路径 join）。框架停机顺序根治记入外部限制待授权。

### 4.5 配置架构、静态共享与扩展性问题（多品种接入的真实成本）

1. **「新增品种不用手写 ui 块」只解决了桥发现，没解决整链接入**：
   - C++ 现在 `ui.enabled` 默认 `true`、`ui.port` 默认 `0`（OS 分配），桥启动写 `ui_bridges.json`（同进程多策略并发写有 `g_uiRegMtx` 互斥锁保护，**同进程不会互覆盖丢条目**——这点子代理初疑已排除）。middleware 8s 周期读 `ui_bridges.json`（过滤存活 PID）+ `config.yaml` 发现，`inactiveStrategies` 灰卡显示，整条自动接入体验是好的（线上 AO 灰卡与 MA/EC 在线卡已实测）。
   - **但应急 CLI 在默认 `ui.port=0` 零配置模式下是断链的（运维后备失效，新发现）**：`scripts/deployment/hotparam_cli.py` **完全不读 `ui_bridges.json`**，只读 config 的 `ui.port`，`port=0` 时直接报错退出；即便手工查出临时端口传 `--port` 不传 `--label`，token 解析链会回落到 `futu_ui.env` 非空的 `WTFUTU_UI_TOKEN`，`BridgeSession` 判断 `if hello.auth_required or self.token:` 因 `self.token` 非空向**免密桥**发 `auth` 并死等 `authed`——C++ 桥对免密连接不发 `authed`（收到未知 `auth` 只回 error 帧）→ **CLI 超时失败**（临时绕法必须显式传 `--token ""`）。同时只传 `--port` 时 CLI 不做 sid 核对，`rollback` 目录也不读 `stateDir`。（注意 `hotparam_cli.py` 在 `scripts/deployment/` 不在 `src/WtFutuCore/`，修改前需你确认该目录权限。）
   - 新增一个品种实际需要动的位置仍有 8–10 处：`config.yaml`（策略项 `contracts`/`id`）、`mdparsers.yaml` 品种白名单（否则 `stra_sub_ticks` 不下发上游订阅，无行情！）、`tdtraders.yaml`、`common/contracts.json`/`commodities.json`（合约乘数 tick 来源）、`coordinator_<x>.yaml` 与 `spread_arbitrage_<x>.yaml` 新文件、`common/sessions.json`、有时还要动 `actpolicy.yaml` 与 `MonitorBridge` 预期路径、`crontab` 里 `convert_trades.py` 硬编码策略目录（新策略不加 cron 就没有脚本转换 CSV！`reconcile_journals.py` 更只认 `ao`）。「配置存在但未启用自动灰卡可见」做得很好，但「配置加了就能正常做市与对账」离自动化还差上述环节。
2. **进程级 static 跨策略串扰（多品种灰度的隐患）**：
   - `HotLogGate::_enabled/_sample_every/_emitted/_skipped` 全是 `static inline`（`HotLogGate.h`）→ 每个策略 `assemble` 都调 `HotLogGate::configure` 覆盖全局，MA 与 EC 配不同 `hotQuoteSampleEvery` 不能各自生效。
   - `HaltGate::_mode` 全局 static（前述）→ 灰度切一个策略的 `haltGate.mode` 会把另一个也改掉（或者一个配了另一个没配时继承上一个的值）。
   - `QuotePolicyChain::s_observe_enhancer` 也是 static 开关（恒 false 死开关）。
   - 同合约静态 owner 表（`UftFutuMmStrategy.cpp:301-314`）先查后写有锁（原子无半插入，好），但**析构不清除表项、同 `id` 重 init 也不清掉旧合约列表里被删的 code** → 同进程回测多轮创建不同 id 实例或动态换合约列表时，旧 owner 残留会误报 `DUPLICATE CONTRACT CONFIG` 拒绝新实例加载。
   - `ui_bridges.json` 跨进程读-改-写无 `flock`（若未来多进程共享目录，两个进程同时 upsert 会后写覆盖前写丢条目；且损坏 JSON 会被 `upsertUiBridgeRegistryJson` 重置成空只写自己，把别人抹光），条目只在 `on_init` 写一次、无运行期自愈与注销（同进程某策略桥停止但主进程 PID 还活着时死端口条目会一直被认为存活）。C++ 解析坏 JSON 回退时不应丢弃其它健康 sid 条目。
3. **配置读取语义多套并行与「安慰剂配置」**：
   - 至少 **3 套 `readUInt32/readBool` 实现**：`FutuConfig::readBool` 已修支持 YAML `1` 为 true，但 `StrategyCoordinator.cpp:257-269` 本地 `readBool/readUInt32` 与 `FutuModuleAssembler` 的 `coordBool` 直接 `asBoolean()/asInt64()`（YAML 写 `useMarketMaking: 1` 被读成 **false 关掉做市**；`OrderRouter` 的 `windowMs:` 留空（`VT_Null`）被读成 **0** 而 `limit==0`/`window==0` 在 `RateCounter` 里含义是**不限速** → 空值配置静默关掉 arb 限速）。
   - **开关多源覆盖矛盾**：`useMarketMaking` 等在 `coordinator.yaml` 根读一遍，assembler 又用私有 `coordBool` 重读覆盖；`config.yaml` 整个 `modules` 子树被 `audit.addWhitelistPrefix("modules")` 加入 ConfigAudit 白名单豁免——往 `config.yaml` 里写 `modules.useSpreadArbitrage: false` **既不生效也永远不会被报 unknown**（本地 `dist/WtRunnerFutu/config.yaml:162-167` 就有这个死块）。
   - **安慰剂配置**：`asyncExecutor.tickQueueSize`/`orderQueueSize` 从 yaml 读取、写进 `_config`、打进启动 INFO 日志，但队列类型是编译期模板常量 `LockFreeQueue<ArbTickData, 1024>`（`.h:394`）——**全代码没有任何地方用这两个值改容量**，改 4096 只改日志数字。`spread_arbitrage.statistical.pairsTrading` 在 loader 里 `if (pt_node) {}` 空块，`spread_arbitrage.yaml` 里配了 `entryZThreshold: 2.0` 且注释宣称「键名已与加载对齐」，实际没读。
   - **配置值合法性校验缺失陷阱**：`FutuConfigLoader.cpp:177-179` 注释写 `maxPosition` `-1` 表示未配置用全局默认，但 assembler 写 `max_pos = ci.max_position > 0 ? ci.max_position : 0`（直接变 0，无全局兜底）；而 `checkHardPositionRisk` 在 `cs->max_position <= 0` 时**提前 return，把排在后面的 `side_pause`（同侧连续成交熔断暂停标志）也一起跳过了**——漏配 `maxPosition` 不仅失去硬顶，还连带关闭侧向成交熔断的报价门！
   - `loadContractInfos`（`FutuModuleAssembler.cpp:798-816`）推白盘 `dayCloseTime` 用「最后一个 `end_raw ∈ (600,2359]` 的 section」**不判断该 section 是否夜盘段**——当前 `sessions.json` 里夜盘恰好排在数组第 0 个所以侥幸算出 `150000`；若未来有人按自然时间顺序把夜盘放数组最后，白盘 `closeTime` 会被算成 `230000` 与 `currentHour<=15` 冲突导致白盘 closeout 永不触发。
   - **策略 `init` 同合约查重比较原始字符串**：两段 `"CZCE.MA701"` 与三段写法不统一时可绕过查重（配合 D1-03 校验）。

### 4.6 UI 中间件与运维交互架构的其余问题（C++ 桥与 Python 侧）

以下均经逐行代码核实（维度 2 专项，C++ 部分在 `src/WtFutuCore` 内可直接改，Python/脚本部分标授权）：
- **writer 双连接接收全量冗余流量**：middleware 为每个桥开两条 TCP 连接（monitor + writer）。C++ 桥广播 `snapshot`/`events` 只判 `c.authed` 不区分角色 → writer 每秒/每次事件也收到全量快照与事件流再交给空回调丢弃；每策略固定占桥 `MAX_CLIENTS=8` 连接槽里的 2 个。握手与写后还有重复拉取：C++ 在 `auth`/`admin_auth` 成功时已主动推 `param_state`，Python 收到 `authed` 又发 `get_params` 再拉一次；写成功后策略已强制广播 `param_state`，middleware 又发一次 `get_params`。给桥 `Client` 加 `bool want_market_data`（writer 握手时声明 false）即可让 writer 只收 `param_ack`/`param_state`/`admin_authed`。
- **多策略独立 `controlToken` 不被 middleware 支持**：C++ loader 支持每策略不同 `params.hotparam.controlToken`，但 middleware `writer_client` 只用全局 `WTFUTU_CONTROL_TOKEN`（`main.py:394`）——新品种若配了独立 token，UI 写入永远 403。
- **免密桥 token 回落致中间件容错而 CLI 卡死**：`ui.token` 空时 middleware 把 `entry["token"]` 回落成非空全局 `BRIDGE_TOKEN`（`main.py:208`）→ monitor 向免密桥发多余 `auth` 收到 `error` 帧被忽略（所以 monitor「容错正常」），但同逻辑的 CLI 因死等 `authed` 卡死——协议客户端应尊重 `hello.auth_required`，`auth_required=false` 就不发 `auth`。
- **快照发布停滞与误报红警（C++ 桥两个具体小 bug）**：
  - **通道未 ready 但行情 tick 持续到达时快照冻结**：`on_tick` 在 `!_channel_ready` 早退之前更新了 `_ui_last_tick_steady_ms`（`UftFutuMmStrategy.cpp:961-973`），随后 `:985` `if (!_channel_ready || !tick)` 早退走不到末尾 `publishUiSnapshotIfDue`；而 timer 兜底判断「`nowS < lastTickS + 300`（tick 活跃）」也跳过兜底 → **快照一直不更新但桥 IO 还不断把旧 POD 重发（外层 seq 涨、内部 `ts` 不变）**，且热参 drain 虽在早退前执行了，桥内 `param_state` 的 `persisted_version` 不刷新 → 前端 2s 后误报红色「落盘滞后」告警（狼来了）。修法：timer 兜底判断改为「距上次**快照发布成功**超过 300ms」而非「距上次 tick 超过 300ms」，并在 `_channel_ready=false` 早退前也允许发布状态快照（快照里如实带未 ready 状态）。
  - `snapshotToJson` 的 `md_age_ms = s.wall_ms - c.last_tick_wall_ms`（`FutuUiBridge.cpp:598-599`）用的是**快照组装时刻** `s.wall_ms` 而非当前发送时刻 → IO 周期重发同一快照时 `md_age_ms` 冻结不增长（前端用它做行情断供变色依赖周期重算才准，需改为序列化时实时 `wallMsNow()` 计算）。
- **断连/超时结果语义不对称**：命令入 `_cmd_q` 后客户端 TCP 断开，桥不从队列撤销该 `conn_id` 的命令，策略照常执行，回执找不到连接被丢弃；middleware 返回 `bridge_disconnected`（HTTP 503）的提示没有强调「命令可能已生效，重试/Undo 前先查 version」，易诱导操作员立即重发或误点 Undo 造成二次修改。`drain` 一次最多循环清光所有积压命令（队列上限 32），批量灌满时单次 `_cb_mtx` 内连续执行 32 条 `executeLiveCommand`（含字符串/回读/日志/ack pipe write）可达数十 ms 级锁占用（仅人工批量改参发生，低频，可加分批上限缓解）。
- **`MonitorBridge` 遗留定位**：MonSvr 已退役，FutuConsole 与 middleware 对 `stradata/<sid>.json` 零引用；`monitor.enabled` 生产仍为 `true`（两策略各起一个 writer 线程写 `stradata` 与 `trades.csv`/`funds.csv`，其中 `trades.csv` 还与 cron 脚本双写互踩、格式错误）。`stradata` 格式与 `trades.csv` 是否还有外部复盘/旧消费方使用需你确认——若无消费者，可将 `monitor.enabled` 置 `false` 省掉两个后台 writer 线程及双写源（若有离线复盘依赖 `stradata` 则保留 JSON 落盘、关闭其 `trades.csv` 写者功能）。

---

## 5. 维度三：代码风格与工程质量（评分 6.6 / 10）

### 5.1 基础规范与静态纪律亮点（量化实测，底子很好）

| 指标 | 实测结果 | 说明 |
|---|---|---|
| 缩进一致性 | **115/115 文件纯空格，Tab 混入 0，函数块级 Tab/空格混用 0** | 非延续语句行 4 空格倍数占 **98.98%**，与项目 `.clang-format`（`UseTab: Never, IndentWidth: 4`）一致 |
| 头文件保护/ODR 基础 | **`#pragma once` 82/82（100%）**；宏 guard 0；头文件 `using namespace` 0；非 inline 自由函数定义漏 inline **0** | 无可变命名空间级全局定义 |
| 成员命名 | 类私有/保护字段不以 `_` 开头：**0**；`m_` 前缀：**0** | `_snake_case` 占 98.2%（1252:23），`struct` POD 公开字段无前缀规范 |
| 危险 C/C++ 习惯 | `assert` 共 1 处且副作用调用 **0**；生产 `std::stod/stoi/stoul` **0**；`atoi/atof` 仅 1 处低频解析；`catch(...)` 空吞异常 **0**；裸 `strcpy` 仅 `MonitorBridge` 同尺寸数组安全用法 | 浮点配置解析统一 `strtod + endptr 全串检查 + isfinite`；RapidJSON 解析先查 `IsObject/IsString/IsNumber` 再取值，Release `NDEBUG` 下无绕过 `RAPIDJSON_ASSERT` UB |
| 宏与容器 | `#define` 仅 5 个；`static_assert` 16 处；`vector<bool>` **0**；非平凡对象按值 range-for **0**；`erase(it)` 迭代器误用 **0** | 日志格式串 453 处 **100% 字面量**，无格式串注入；敏感口令值不落日志（只打 `token_set` 布尔） |
| 规则红线 | 策略层解析柜台错误码/文本 **0 处** | 仅 3 行合规性注释提及 50/51/31/20018 边界，`FutuRuntimeOps.cpp:890` 明确声明属框架职责 |

**命名局部不一致（不影响正确性，但反映来源基因不同）**：
- `FutuUiBridge.h` 同一 class 内 `_cmd_mtx`/`_cmd_q`（snake）与 `_lastPub`/`_hasLastPub`/`_listenFd`/`_wakeR` 等 14 个 camelCase 成员并存（从期权模块平移带来的命名习惯），是全模块 23 个 `_camelCase` 成员最集中的文件；
- `FutuQuoter.h:377-382` `struct QuoteResult` 同一 struct 里 `bidPrice/askPrice/bidQty/askQty`（camel）与 `is_obligation_bid/ask`（snake）紧邻混用；
- 匈牙利参数前缀 `uTime`/`uTDate` 约 30 余处（多为沿袭框架签名）；同名 `readUInt32`/`readBool` 在不同文件语义不同（比命名风格不一致更有害，见下）。

### 5.2 编码级真实缺陷（除 `CORE-*` 与各维已述外）

| 编号/级别 | 问题与位置 | 证据与触发后果 | 修复建议 |
|---|---|---|---|
| **C3-01 P1** | **三套 `readBool`/`readUInt32` 语义漂移与局部 5 个死 helper 重复**（`FutuConfig.cpp:64-96` vs `StrategyCoordinator.cpp:257-269` 私有 lambda vs `FutuModuleAssembler.cpp:149-159` `coordBool`；`UftFutuMmStrategy.cpp:180-235` 匿名命名空间 5 个 `readDouble/readUInt32/readBool/readString/fullCodeToStdCode` 定义后**零调用死代码共 68 行**） | `StrategyCoordinator` 私有 `readUInt32` 不判 `isInvalidScalar`：YAML 空值（`VT_Null`）→ 返回 **0 而非默认值**；`windowMs` 为 0 → `OrderRouter` `RateCounter` 判定不限速 → arb 限速静默失效；负数 `-1` → `4294967295`；`asBoolean()` 只认 `"true"/"yes"` → 写 `1` 得 false 关掉做市；`FutuConfig::readUInt32` 自身对字符串 `"abc"` `asUInt32` 得 0、负浮点转 uint32 UB。另 68 行死 helper 留在匿名 namespace 开启 `-Wall` 会报 `-Wunused-function`，且保留了未加固的旧实现误导复制 | 删除三处私有实现与 68 行死 helper，全部统一走加固后的 `FutuConfig` 静态方法；在 `FutuConfig::readUInt32` 内对 `VT_String` 用完整 `strtoll` 检查拒绝非数字/负数/`>UINT32_MAX`；`OrderRouter` 装配后对 `rate_window_ms==0` 明确校验拒绝（或显式定义语义），限速 `limit==0` 语义在文档写清。 |
| **C3-02 P1** | **多处除零与 `NaN` 传导缺口（特定配置 0 触发）** | ① `MarketMakingEnhancer.cpp:86-89,108-110` `max_excess = pause_z - skew_z` 无 `max_excess<=0` 守卫且返回值不 clamp 不查 `isfinite`：配置 `pause_z == skew_z` 时 `0.0/0.0 = NaN` 直接进 skew/spread 调整；② `MeanReversionStrategy.cpp:127,139` `/ _config.entry_z_threshold` 无 `>0` 校验，配 0 得 `inf`；③ `spread_arbitrage` `risk_limits.maxDivergenceZscore` 无 `>0` 校验，配 0 时 `std::abs(zscore)/0`，且 `0/0=NaN` 经 `std::min(NaN,1.0)` 保留 NaN 污染 `convergence_risk`；④ `maxOrdersPerSec/maxCancelsPerSec/maxTradesPerSec` 配 0 时 `checkRateLimits` `count < 0` 恒 false **每拍拒绝所有报价**（与 Router `limit==0` 不限速语义相反），且 `checkRiskLimits:282` `orders/0` 得 `+inf`；⑤ `SelfTradeCalibrator` `minSamples` 允许配 0 → `0.0/(0*2)=NaN` 经 `std::min(1.0, NaN)` 返回 `1.0`（**0 样本给出 100% 置信度**）；⑥ `ICWeightTracker.h:530` `_tick_counter % ic_update_interval` 与 `% _update_interval`（yaml `icUpdateInterval`/`rollingInterval` 无 `>0` 校验）**配 0 直接 SIGFPE 崩溃** | 对所有除数/模数/窗口间隔配置统一在 loader 做下界 `>0` 或显式范围检查（非法值拒绝加载或回落默认并打 ERROR）；`MarketMakingEnhancer` 返回套 `std::isfinite` 保护；`std::min/max` 前先判 `std::isfinite(x)`（C++ `std::min(a,NaN)` 返回参数顺序敏感，不能拿 `min` 当 NaN 清洗器）；明确并统一「频率限制配 0 是禁用还是拒绝」的语义文档。 |
| **C3-03 P2** | **紧急残腿对冲日志 3 处格式串与参数数量/顺序错位 + 1 处参数错排（比初报更严重，逐参数核对）** | `AsyncArbitrageExecutor.cpp:770-780`（`OrphanLeg URGENT`）：格式串 **8 个 `{}`**，实参传了 **9 个**（`pair_id, side, leg1_code, leg1_qty, leg1_price, age_ms, effective_force, delta_ratio, leg2_code`）→ 输出变成 `pair=..., leg1=BUYINE.ec2701@1.0`（side 与 code 无空格粘连、`@` 后打成 **`leg1_qty`**）、`age=...ms` 打成 **`leg1_price`（价格当年龄）**、`force=...ms` 打成真实年龄、ratio 位置打成 force 超时阈值、`on {}` 打成 ratio，**真正的对冲合约 `leg2_code` 被 fmt 丢弃**！`:786`（`HEDGE`）与 `:802`（`DEFERRED`，6 占位 7 实参）同型错位；`:666` `AsyncArb signal` 9 占位对 9 实参但顺序传成 `(side, code, qty, price)`（打出 `leg1=BUY ec2611@2 (3550.0)`） | `fmt` 只拒参数不足不拒参数多余（所以不会抛异常崩溃，只会**在裸腿最紧急时刻打印完全错位、丢失对冲合约名的误导日志**，严重干扰值班判断方向与紧急度）。统一改带明确标签的格式串（如 `leg1={} {} qty={} price={} age_ms={} force_ms={} ... hedge_leg2={}`）按名对齐参数；在 CI 加 30 行 Python 静态检查解析字面量 `{}` 数与顶层实参数不一致即报错。 |
| **C3-04 P2** | **`OrderRouter` 边界参数校验不全与手数全程 `double` 不取整** | `submitBuy/submitSell`（`OrderRouter.cpp:48,92`）只判 `price<=0`（NaN 恒 false 可穿闸），**完全不判 `qty` 的正负/NaN/小数**；`submitExitLong/Short`（`:123-175`）连 `price<=0` 都没判。下游 `TraderAdapter::buy` 只判 `qty==0` 且 `cInfo` 不判空；手数小数值来自子策略未取整公式与热参 `base_qty`，到柜台整型字段截为 0 手或整数手，而本地簿记按小数记（CORE-13 同族） | 在 `OrderRouter` 四个入口统一校验 `std::isfinite(price) && price > 0 && std::isfinite(qty) && qty >= 1.0`，并对小数手 `floor`（或拒绝非整数手并 WARN）使本地 `original_qty` 与柜台手数严格一致；参数本地拒绝用 WARN 不用 ERROR（避免污染真实错误统计）。 |
| **C3-05 P2** | **手数/类型转换与负值配置强转** | `FutuConfigLoader.cpp:331` `(uint64_t)readDouble(cfgPerformance, "latencyThreshold", 100000)` 负 double 转 uint64 成天量；`FutuConfigAudit.cpp:85-86` 数组 `i<32` 超 32 项**静默截断无告警**（12-05 遗留项漏列未修）；`atof` 在 `ThetaGridStrategy.cpp:152` 未查 `isfinite`（若 yaml 写 `nan` 字符串转 NaN 后比较行为异常）；`WTSVariant` `atof` 负值转无符号 UB（见 C3-01） | 统一数值读取层对范围（非负、上界、整数）做断言式收敛，审计截断时打 WARN 列出键名。 |
| **C3-06 P2** | **`SpreadArbitrageManager` 配置兜底方向危险与开关原子性** | ① `FutuModuleAssembler.cpp:634-638` 当 `spread_arbitrage.yaml` 加载失败时构造 `arb_cfg.enabled=true` 的兜底配置启用套利（文件损坏/缺失默认方向应该是**关闭 fail-closed**，不是开启）——虽 pairs 为空不产生信号，但执行器与风控状态在空配置下被当成已启用；② `SpreadArbitrageManager.h:280-282` `enable()/disable()/isEnabled()` 读写普通 `bool _config.enabled`（非 `std::atomic`），由 MdSpi 线程 `handleRiskAlert`/`RiskResume` 写、arb 线程读，跨线程数据竞争；③ `FutuHotParamManager` `_live` 手工裸 `new/delete`（可用 `unique_ptr` 简化异常安全） | ①配置加载失败一律 fail-closed `enabled=false` 并打 FATAL；② `_config.enabled` 改为 `std::atomic<bool>`（与 `AsyncArbConfig.enabled` 已有的 `atomic<bool>` 一致）；③ `_live` 改 `std::unique_ptr<LiveData>`。 |
| **C3-07 P3** | **杂项代码卫生与编译告警** | `FutuConfigLoader.cpp:9-13` 同一头文件重复 `#include` 三次、`:148-151` 同一 `noteRead("baseParamsFile")` 连写两遍；`PERF_TIMER` 宏（`PerformanceMonitor.h:506`）`"__LINE__"` 在 `##` 旁不展开，同作用域写两个宏变量同名重定义（当前零调用所以未暴露）；`Perf` 多处未使用私有/公开字段；`FutuHotParamLive.h:9` 注释声称锁内「零 unordered_map/零字符串解析/零堆分配」，而 `crossCheckIssues`/`buildNextHotLiveState` 锁内仍构造 `vector<string>` 与错误串 `std::string`（只改参低频跑，性能无碍但措辞绝对化误导）；`FutuUiBridge.h:209` `mutable alignas(64)` 书写顺序导致 GCC 告警 attribute ignored，实测偏移 `136`（`mod64=8`）未按 64B 对齐 | 清理重复 include/死宏/死 helper；注释改为准确描述（锁内无 JSON 解析与文件 IO，但有少量字符串分配）；`alignas(64)` 放到声明最前。 |

### 5.3 死代码、重复实现与「仅测试存活的平行死函数」

除 `CORE` 与各节已列的 `EventDispatcher`、`ISignalCombiner`、`resolveQuotingParams` 外，系统化全仓符号调用扫描发现：

- **生产零调用（连测试也不调）的公开非虚方法约 30 个**（剔除虚函数覆写/工厂接口/构造误配后人工核实）：典型如 `ZombieLatchPolicy::armedCount`、`SpreadRiskManager::clearAlerts`、`StrategyCoordinator::eventDispatcher`、`AsyncArbitrageExecutor` 的 5 个统计 getter（`isRunning/ticksQueued/ordersPending/signalsGenerated/ordersExecuted`）、`FutuRiskMonitor::resetSideBreaker`（注释写「交易日切换时调用」但**无人调用**——与日切不清侧向熔断直接相关）、`CloseoutExecutor::getPhase`（头注释还教用户用它判断结束）、`FutuUiBridge` 3 个计数 getter、`CrossLegContext::hasLeg` 及各信号源十余个便利 getter（`OFISignalSource` 4 个、`BookImbalanceSignalSource` 5 个等）。另约 **12 个 test-only 方法**（如 `SpreadArbitrageManager::enable` 生产只内部加载、`ConfigAudit::closed` 等）。
- **最危险的「测试测一套、生产跑另一套」平行死函数**：`FutuHotParamManager::resolveQuotingParams`（`FutuHotParamManager.h:85-103`）在生产代码中**零调用**（只在 `test_per_contract_params.cpp` 里调用），而头注释还把它列为核心保留组件——维护者改它或看测试通过以为改了生产优先级，实际生产走的是 `FutuHotParamLive.cpp` 的 `effectivePcSpread/effectivePcQty`。同类还有 `ISignalCombiner` 工厂 `create()`（生产从不实例化，只拿 registry `has()` 当字符串白名单；注释教人注册自定义 combiner，注册后校验通过却永远执行硬编码线性加权——**假扩展点陷阱**）和 `EventDispatcher`（`StrategyCoordinator` 每 tick 和每 fill 调 `dispatch`，但 `subscribe` 生产零调用，`_listeners` 恒空——纯热路径空脚手架）。
- **头文件无使用本地重依赖 include 13 处**（编译传染放大改动重编面）：如 `SpreadArbitrageManager.h` include 4 个具体子策略头（`MeanReversion/TrendFollowing/PairsTrading/StatisticalArbStrategy.h`），但头里只存 `unique_ptr<ISpreadStrategy>` 基类指针，子类在 `.cpp` 才构造；5 个头 include `SpreadCalculator.h` 正文零引用；`QuotePolicyChain.h` include `ToxicFlowDetector.h`、`StrategyCoordinator.h` include `RiskLiquidator.h`、`UftFutuMmStrategy.h` include `SpreadArbitrageTypes.h` 均为正文 0 符号使用。
- **仓库内模板配置错误与过期本地快照误导**：
  - `src/WtFutuCore/config/spread_arbitrage.yaml:75-76` 腿码写成 `"SHFE.ag.ag2608"` / `"SHFE.ag.ag2612"`（重复品种畸形三段码，与 `ci.code` 永不匹配，月份 2608/2612 早已过期），loader 只判非空不校验是否属于 `_contract_infos`——谁若拿这份仓内权威 yaml 开 `useSpreadArbitrage: true`，整组 pair 静默失明但启动日志报 `enabled=true`。线上 `spread_arbitrage_ec.yaml` 腿码是正确的 `INE.ec2701`/`INE.ec2612`（未受此具体值影响）。
  - 本地未跟踪目录 `dist/WtRunnerFutu/` 里仍留有 `hotparams.yaml`（含 `sync_param` 注释）、旧 `monitor/runMonSvr.py` 与 `monitor/DEPLOY.md`（教人 `python3 runMonSvr.py --port 8080`，若照做会与 FutuConsole 抢 8080 端口）、以及危险脚本 `rebuild_release.sh`（见 CORE-04）。这些文件虽未入 git，但任何人从工作区拷贝部署都会带上定时炸弹，建议清理或移入明确标「废弃归档勿部署」的目录。

### 5.4 构建质量门禁（CMake）问题（补 CORE-14 的 ODR 项之外）

1. **告警开关形同虚设且设计有缺陷**：`WT_FUTU_WARN` 默认 `OFF`（`src/WtFutuCore/CMakeLists.txt:40`，实测 `CMakeCache` 为 OFF）；即使开启 `-Wall -Wextra`，也因 `src/TestUnits/CMakeLists.txt:12` `file(GLOB ... ./gtest/*.cc)` 把第三方 gtest 源码编进同一 target 并在整个 target 上加 `-Wall` → **给第三方 gtest 刷大量告警淹没自身告警**（这是它长期不敢默认开的直接诱因）。`file(GLOB ...)` 全无 `CONFIGURE_DEPENDS`（新增 `.cpp` 不重跑 cmake 就漏编，12-23 删 `FutuHotParamWatcher.cpp` 后老构建目录不重配即编译报错）。
2. **已存在编译警告无人分诊**：既有构建日志显示 `AsyncArbitrageExecutor` 触发 GCC 优化器 **`cc1plus: warning: writing 16 bytes into a region of size 0 [-Wstringop-overflow=]`**（与 `LockFreeQueue` char 缓冲 placement new 在 GCC 11 下的 provenance 分析相关，也可能是真实越界，需用 ASan/UBSan 专项核实并把队列存储规范写成 `alignas(T) std::byte[]` + `std::launder` 消除告警与形式 UB）。`LockFreeQueue.hpp` 类注释写 `T must be trivially copyable` 但内部把含 3 个 `std::string` 的 `OrphanLeg` 推进队列（placement new 生命周期虽配对，但与契约注释矛盾，且无 `static_assert`）。
3. **CMake 元数据陈旧**：`cmake_minimum_required(VERSION 3.0.0)`（CMake 4 已拒绝兼容）；`INSTALL(TARGETS ... DESTINATION lib)` 与实际部署 `uft/libWtFutuCore.so` 完全脱节且把内部头平铺安装；头注释写「1. 使用 `-flto`」而 44 行注释已移除 `-flto`，自相矛盾。无 `-fvisibility` 规划（性能维度的 PLT 与单例陷阱见 §7）。

### 5.5 热参与 MonSvr 退役后的文档/注释/脚本残留专项（用户曾明确要求「彻底下线无残留」）

> 区分原则：`AGENTS.md` 过程记录、`docs/archive/`、`docs/review/` 历史审计、`docs/design/` 早稿演进记录里对旧方案的复盘属**合理历史档案保留**，不计问题；但**活跃操作手册、配置说明书、README、运维脚本默认值、测试 docstring、TODO 清单**里的旧操作指引属于**会误导真实生产操作的残留**。

| 位置 | 残留内容与危害 |
|---|---|
| **`src/WtFutuCore/CONFIG.md`（权威配置手册，P1 级文档事故）** | 虽然 `:459` 加了「终版已删除旧 yaml watcher」横幅，但**下面几十处正文原封不动继续教旧方案**：`:9`「热更——实盘由 watcher 1Hz 轮询 hotparams.yaml」；`:13` 审计四源含 hotparams（现无 hotparams 文件源）；`:38/:457` 章节标题 `热更新配置 hotparams.yaml`；`:57` 流程图「watcher 轮询→共享内存→on_tick drain」；`:126,130`「MonSvr 文件监控桥」；`:287,295` 教人把已删除的 `src/WtFutuCore/config/hotparams.yaml` 放进运行目录（文件根本不存在）；`:305,308,312` 教人靠 `[HOTPARAM-DRIFT]` 日志核对（该日志已删）；`:479,486` 说 `src/.../hotparams.yaml` 与线上仅某值不同（文件已删）；`:520-528` 画稳态权威链「hotparams.yaml 文件值 > 共享内存残留 > config」；`:558` 教保持 `dist/hotparams.yaml` 同步；`:564,568` 提已删函数 `registerPerContractHotParams`/`commit_param_watcher`/`syncFromFile`；**最危险的是 `:575-582`** 教人「从 yaml 中删除该键行 → 下一次 1Hz `syncFromFile` 把 present 翻 false 自动回落」——**运维照做改 yaml，线上什么也不会发生（覆盖仍在 JSON 快照 `fixed` 里），造成「以为撤了覆盖、实际旧参数继续生效」的真实资金参数误操作！** `:681,692-702,716` 排障表也继续指 `hotparams.yaml`/`watcher`/`logDriftSummary`（均已删）。**必须整章重写 §4 并清理 §1/§3/§7/排障表，不能只靠加 banner。** |
| **`src/WtFutuCore/README.md:184,188-189`**（12:58 刚改过的文件仍漏改） | `:188` 写「middleware 按 `config.yaml` 聚合多品种桥于 **`:8003`**（**经 MonSvr `/futu` 反代对外**）」——实际 FutuConsole 直连 `:8080`，MonSvr 已停服禁用、`:8003` 不监听；`:189` 写「`MonitorBridge` 供 **MonSvr（`:8080`）日级回顾**」；`:184` 写来源标签「判定文件内是否存在（删除键自动回落）」——这是已删除的旧 yaml `present` 语义，新模型是「快照 `overridden` 是否显式覆盖」。`:183` 写新模型 `:184` 立刻接回旧语义自相矛盾。 |
| **`docs/FUTU_OPS_MANUAL.md`（运维手册内部自相矛盾）** | `:78` 注释「只重启 UI **`:8003`** 进程」；`:241` 写「公网 `:8080`…（**或直连 `:8003`** 需安全组放行/SSH 隧道）」——而同手册 `:488` 自己写明「8003 已不再监听」，运维照 `:241` 连 8003 会连不通；`:471`「查热参 **watcher** 应用与拒收原因」；`:430` 写 `channel_watchdog.sh` 告警去向为「（**MonSvr** + syslog）」（实际 MonSvr 已停，POST 的是 FutuConsole 接管端口）；`:340` 导出示例文件名虽叫 `.yaml` 可接受（导出格式允许 YAML），但要明确是「文件格式导出」而非被程序加载的热参配置。 |
| **脚本默认值与注释残留 `:8003`/MonSvr（可造成功能性假自愈）** | **`scripts/deployment/futu_ui_guard.sh:16`**：`PORT="${WTFUTU_UI_PORT:-${WTFUTU_LISTEN_PORT:-8003}}"`，且 `src/WtFutuCore/ui/futu-ui/start_ui.sh:18-19` 与 `middleware/main.py:44-45` 默认 host/port 也仍是 `127.0.0.1:8003`！当前线上因为 `futu_ui.env` 存在且设了 `WTFUTU_LISTEN_PORT=8080` 所以正常；但一旦 `futu_ui.env` 缺失、路径配错或漏设 `WTFUTU_LISTEN_PORT`：guard 按 `8003` 判死 → 拉起监听在 `127.0.0.1:8003` 的进程 → guard 检测到 `:8003` 监听报 **`restart OK` 清零失败退出**——**公网 `:8080` 一直全黑，guard 每 2 分钟报一次假健康**！另 guard 优先读 `WTFUTU_UI_PORT`，而 `start_ui.sh` 和 `main.py` 根本不读这个变量（人为设置时 guard 查的端口与 uvicorn 监听端口不一致）。三处默认应统一改为生产 `0.0.0.0:8080` 并统一变量名为 `WTFUTU_LISTEN_PORT`，且 guard 连续失败时应 POST `/wd/alert` 而不只是本地日志。 |
| **脚本注释与测试 docstring** | `channel_watchdog.sh:17,83` 注释写「推送 MonSvr 面板」（功能已通 FutuConsole，注释过时）；`ui/futu-ui/deploy_ui.sh:4` 注释写 `uvicorn :8003`；`MonitorBridge.h:6,13`、`UftFutuMmStrategy.h:240,454`、`FutuConfigLoader.cpp:502` 均写 `MonitorBridge` 供 `WtMonSvr` 读（应写明原 WtMonSvr 格式契约，并核实当前真实下游）；**`test_hotparam_api.py:14` 模块 docstring 仍写测试 `monsvr_proxy.py` 挂载反代与 `/futu/api` 透传**（该文件已删除，测试正文实际断言 `monsvrUrl` 不存在）——docstring 描述的测试对象不存在。 |
| **前端 C++ 文案与 UI 文案** | `app.js:871`「策略可能尚未重启到新热参内核（legacy 模式）」中的 `legacy` 易误解为旧 yaml 热参模式（应改「未收到 `param_state` 桥快照，暂不可写」）。`index.html`/`app.js` 正文中未发现 `MonSvr 日级回顾` 链接或 `monsvrUrl`（已清干净，`main.py` 的 `/futu` 302 跳 `/` 属合理兼容）。C++ 代码中 `hotparamsFile`/`legacyFileWatcher`/`syncFromFile` 活跃调用均为 0（残留只在注释说明「已删除」，合理）。 |
| **`src/WtFutuCore/docs/TODO.md`（活跃待办清单非归档）** | 仍挂着未勾选项：`:106`「页面告警接入 MonSvr 面板」、`:129`「【中·安全】MonSvr 鉴权核查：root 运行 / 0.0.0.0:8080 / 疑似无 token」——MonSvr 已退役，安全巡检员照此会去排查一台不存在的服务。应改为指向 FutuConsole 自身的 HTTPS/口令/告警持久化项，并同步清理 `TODO.md` 里已被批 1 修复的 `HaltReasons static` 等过时描述。 |
| **`test_futu_config_contract.cpp:6` 头注释与 `StrategyCoordinator.cpp:1384` 注释** | 前者仍写测试覆盖「`hotparams.yaml` 出现未注册死键 ⇒ 热更静默失效」（该文件和逻辑早已不存在，属测试覆盖虚假宣传）；后者注释写 `_cfg.base_spread` 接收 `hotparams` 更新（应改 live 热参内核名）。 |
| **明文凭证入仓（安全红线）** | `scripts/deployment/deploy-futu.sh:70` `REMOTE_PASS="Clx@1028"`（及 `:28,35,39` 注释三处）硬编码生产主机 SSH 密码，已 `git ls-files` 确认被跟踪并**推送到 GitHub**（全仓 `git grep 'Clx@'` 唯一命中该文件）。另外该脚本 `:357` 把密码包在单引号里赋给字符串 `$SSHPASS` 再不加引号展开（`SSHPASS="sshpass -p '$REMOTE_PASS'"` → 实际传给 sshpass 的密码带了字面单引号 `'Clx@1028'`，功能上也会认证失败，反而掩盖了它会真的连上生产机的风险）。**必须立即：①从脚本删除明文密码改用 SSH 密钥/`SSHPASS` 环境变量；②轮换服务器密码或改禁用密码登录仅密钥；③因密码已进 git 历史和 GitHub 远端，仅删除当前文件不够，应视为已泄露凭证处理。** |

---

## 6. 维度四：业务逻辑与风控正确性（评分 4.4 / 10）

### 6.1 定价与库存模型主公式（代码实际实现，非注释理想值）

| 环节 | 代码实际公式与单位 | 位置 |
|---|---|---|
| 基础价差 `S0`（tick 数） | `depth_adj = avg_depth<=0 ? 1.5 : 1/(1+(avg_depth/depthNorm)*depthSens*scale)`；`S0 = clamp(base_spread*depth_adj + phi*(vol_percentile/vol_percentile_scale)*vol_scale, base_spread*min_mult, base_spread*max_mult)`。**注意这里 `phi` 是波动率加价系数，不是 GLFT 传统库存厌恶系数** | `SpreadOptimizer.cpp:255-271` |
| 低置信价差乘子 `sm` | `conf < 0.3` 时 `raw_m = 1 + (0.3-conf)/0.3 * lowConfFactor(2.0)`（否则 1.0），经 EMA 平滑与每拍速率限制得 `sm`；**`result.base_spread = S0 * sm`**。返回结构里的 `pause_quoting` 标志（含 `sm>=max_mult*0.9` 或 `ctx.shouldPause()`）**全仓无人读取** | `SpreadOptimizer.cpp:63-105` |
| 公允价 `fair_value` | `cw = confWMin + (confWMax-confWMin)*conf`；`alpha_adj = clamp(alphaSensitivity * alpha * cw * tick_size, ±half_spread_price)`（价格元单位）；`fair_value = mid + alpha_adj`。α 是无量纲信号，`×tick_size` 换价格量纲**这一步是对的** | `SpreadOptimizer.cpp:110-120` |
| 库存 skew 驱动 | `r_c = contract_position_util = position / contract_max_delta`（`StrategyCoordinator.cpp:1335` 直接写 `cs->position`，**不是 `cs->delta()`**）；`total_delta_skew = Σ position_c*hr_slow_c`（`hr_slow` 为 EMA 慢化对冲比），`r_p = total_delta_skew / GLFT.portfolio_max_delta`（**热参改 `max_delta` 时此分母不更新，CORE-13**）；`driver = 0.5*r_p + 1.0*r_c`（当前 `γ=1`）。`total_delta_skew==0.0` 时回退 `getTotalDelta()`（0 点左右换源不连续） | `StrategyCoordinator.cpp:1330-1371`、`SpreadOptimizer.cpp:147-160` |
| skew 量化与钳制 | `raw_k = quantize_skew(round/θ * driver)` 加滞环，`k = -raw_k`（负号：正库存 `driver>0` → `k<0` → 报价整体下移，**多仓压买促卖方向正确**）；未达穿越授权时 `k_cap = max(1, floor(S_base/2))`（**`S_base` 是已乘 `sm` 的 `result.base_spread`**），授权时 `k_cap = max(1, min(k_max, S_base-1))` | `SpreadOptimizer.cpp:160-179` |
| L0 报价价格 | **`skew_price = total_skew * tick_size * sm`**（`total_skew` 已是 tick 偏移档位，`skew_price` 又乘了一次 `sm`！）；`bid0 = floor_tick(fair - half_spread + skew_price)`，`ask0 = ceil_tick(fair + half_spread + skew_price)`（`half_spread = result.base_spread/2` —— **说明 `base_spread` 实际是全宽 tick 目标值**） | `SpreadOptimizer.cpp:188-205` |
| 多档与数量 | `level_offset = level*level_step*tick_size`；L0 scout 量 `min(computeQty, scout_qty)` 乘 delta 衰减；L1 义务层量 = **`base_qty` 原值（不取整、不做库存衰减！）**；触发 `force_*_obligation` 时把其它 flexible/scout 层手数清零 | `FutuQuoter.cpp:65-70,131-144` |
| 价格保护 | **硬约束（所有层含义务层）**：`bid = min(bid, best_ask - tick)`、`ask = max(ask, best_bid + tick)`（保证不吃对手价）；**软约束（`price_protection=true` 且非 `is_obligation_*`）**：`bid = min(bid, best_bid + protect_ticks*tick)`、`ask = max(ask, best_ask - protect_ticks*tick)`。**注意 `is_obligation_bid/ask` 只在 `force_*_obligation` 分支内置 true**——普通 L1 义务层 `is_obligation_*` 为 false，仍受软保护约束（若价格被保护拉宽时则义务带宽会受影响） | `FutuQuoter.cpp:80-91,176-223` |

### 6.2 数值代入验算（以 MA 真实参数为例）

设 MA `tick=1`、`base_spread=3`、`protect_ticks=1`、盘口 `best_bid=3433 / best_ask=3435`（市场价差 2t，`mid=3434.0`），`avg_depth=50` 得 `S0≈3.357` ticks：

| 场景 | 中间量计算 | L0 输出 | 业务解读与暴露的问题 |
|---|---|---|---|
| 中性 `pos=0, conf=0.8, α=0` | `cw=0.86, sm=1, half_p=1.68t` | **3432 / 3436** | `base_spread=3` 实际挂出 **4 tick 全宽**（mid±2t），方向正常；因为保护只对 bid 取 `min`、对 ask 取 `max`，较宽的报价不会被保护收紧（保护只防「报价太贴近盘口」，不保证收窄到目标价差） |
| 低置信 `pos=0, conf=0.15` | `raw_m=2.0 → sm≈2.0, half_p=3.36t` | **3430 / 3438** | 信号一致性低时 `sm` 把全宽从 ~3.36t 拉到 ~6.7t 挂到盘口外，正常设计；但 **`pause_quoting` 死标志**若在 extreme `sm` 下设 true 也没人理 |
| 持多 12 手 `pos=+12, conf=0.8, sm=1` | `r_p=0.5, r_c=0.5 → driver=0.75 → k=-3`，**未达穿越授权 `k_cap=floor(1.68)=1` → 截断 `total_skew=-1`** | **3431 / 3435** | 方向对（下移），但 `k_cap` 在 `base=3` 时把 12 手库存（软限一半）的 skew **死死截成仅 1 tick**，库存调节力度很弱；而一旦 `sm` 变大，`k_cap` 又放松——形成下一条的异常耦合 |
| 持多 12 手 **仅低置信 `sm` 从 1→2**（库存不变！） | `base_after=6.71t → k_cap=3 → total_skew=-3`，又 `skew_price = -3 × 1 × 2 = -6.0 元` | **3424 / 3434**（ask 被硬底 `best_bid+1=3434` 从 3432 抬到 3434） | **同一个 12 手库存持仓，只因信号置信度下降，买价从 3431 暴跌 7 tick 到 3424（离 mid 10 tick）**。根因是 `k_cap` 先随 `sm` 放大、`skew_price` 又乘一次 `sm` 的二阶耦合（`sm²` 放大库存偏移）。`skew*sm` 本身虽为确认设计，但与动态 `k_cap` 叠加产生了非直觉的仓位无关跳档 |
| 穿越授权 `pos=+24`（`util≥1`） | 义务层 force 分支 `is_obligation=true` 豁免软保护，`level_offset=1` | 保护后 L1 约 **3427 / 3434** | 注释宣称「穿越 mid 主动减仓」，但**硬底 `ask ≥ best_bid+1` 永远不允许报价打到 `best_bid=3433`** —— 所谓「主动穿越减仓」实际仍是被动 maker 挂单，在急涨回落/单边下跌时永远无法主动成交减库存，只能等对手来打；且多头打满时 `block_add_long` 只清 flexible 层，**义务层 bid 仍挂 `base_qty=10` 手在盘口内继续买入加多**（除非 util 高到触发 force 清 flexible，义务层 bid 本身也未被 `max_delta` 停买！） |
| 跨品种 α 推力对比（`alphaSensitivity=2`） | MA `tick=1`：α=0.5 时 `α_adj=0.86 元`；EC `tick=0.5`：同 α 下 `α_adj=0.43 元` | — | 两者都等于 **0.86 个本地 tick**（tick 归一正确）；但 EC `base=9` 时 half_spread=4.5t，而 α 最大推力 `2*1*1=2t`（仅半宽的 44%，永远到不了截断线），MA `base=3` 时 α 能推满半宽——同一套 α 参数在两个品种上的相对定价影响力差异很大，调参需注意 |

**其它公式口径问题**：
- **`base_spread` 全宽/半宽定义三处矛盾**：`FutuConfig.h:41` 与 `QuoterConfig.h:68` 注释写「半宽 / per side from mid」，而 `SpreadOptimizer` 按 `half = base_spread/2`（全宽）实现，退化兜底分支 `StrategyCoordinator.cpp:1389-1390` 却又按 `mid ∓ base_spread*tick`（**全宽翻倍**）报价。一旦 `sig_ctx==null` 走退化路径，MA 报价宽度从 3~4 tick 瞬间翻倍到 6 tick。
- **组合 `portfolio delta` 的跨期净额语义与毛风险**：`getTotalDelta()` = `Σ position*hr`（跨期 `hr=1`，`CorrelationManager.cpp:163-165` 对跨期恒返回 1.0），`getNetDelta()` = `Σ(position-target)*hr`（`targetPosition=0` 时与 `getTotalDelta()` 相同）。对跨期腿 `EC2701 +6 / EC2612 -1`，组合 delta 算成 **+5**（手数净方向），**完全不体现 `|+6|+|-1| = 7 手` 的跨期基差/价差毛敞口**——当 1 对跨期腿同时有敞口时，组合 `delta` 可以显示 0 而两腿基差敞口和保证金占用很大（CORE-02 closeout 正是用这个净 delta 平仓导致留了四腿 ±1）。此外策略层还有多个不一致的 delta 分子：skew 用 `position`（未乘 hr）而 `computeInventoryStrategyInputs` 用 `cs->delta()`；closeout `executeHedge` 用 `getNetDelta()` 而 `onOrderEvent` 判全平用 `getTotalDelta()`（若未来配非零 `targetPosition`，两者目标不同会互相拉扯）。当前 `hr=1` 且 `target=0` 数值重合，属口径统一债（P2）。
- **`exposure`（毛敞口风控）估值缺口**：`ContractState::exposure()`（`FutuPortfolio.h:128`）= `|pos-target|*mult*last_price`，`last_price<=0` 直接返回 **0**——从未有过成交价或 `last_price` 被无效覆盖时，持仓货值从 `maxExposure` 中消失；且 `last_price` 被 `markToMarket(mid)` 写成 mid、又被 `FutuPortfolio::onTick` 覆盖为 `tick->price()`（最新成交价），两个价格源交替覆盖（上面 MA701 最新 `last_price=3393.5` 是成交价而盘口在 3393/3394）。

### 6.3 持仓账与 `delta`/`position` 铁律核对结论（重要防误报确认）

- **铁律基本遵守（未违规把 `maxPosition` 当 skew 分母）**：报价 `skew`、qty 衰减、`projected_delta` 归一化均使用 `contract_max_delta`/`portfolio_max_delta` 软限；`maxPosition` 只出现在 `checkHardPositionRisk`（`halt_quoting` 硬闸门）、`checkTakerReduce`（taker 减仓）等风控动作中。违反「单一定义」的局部点仅为上面提到的 `r_c` 用 `position` 未乘 hr、`hr_slow` 与 `getTotalDelta` 双源，当前 `hr=1` 下无数值差。
- **本地持仓入账没有「`on_trade` + `on_position` 双加」bug（排除常见怀疑）**：框架 `UftStraContext::on_position` 对策略的回调被注释屏蔽（`:703-705`），策略 `on_position` 只在 `on_channel_ready` 本地持仓同步回放时收到；成交时 `FutuPortfolio::onTradeFill` **不累加 `position`**，而是经 `setShadowFromEngine(engine_net)` 用引擎净仓**绝对覆盖**，`onPositionUpdate` 也是写绝对值 → 同一笔成交重复触发同步也不会双加持仓。**本地账真正的问题不是双加，而是框架层 `is_my_order`/停机快照漏单导致「该加的没加」（§8.3），以及本地 `position.membin` 被手工重置后与物理账户脱钩。**
- **但策略账本内部存在两处一致性瑕疵**：
  1. **`shadow_stale` 成本簿漂移降级只活一笔成交**：`resyncPosition` 检测到持仓漂移把 `shadow_stale=true` 后，`FutuRuntimeOps.cpp:166` 下一笔「无 net_drift 的普通成交」立刻把它 `clearShadowStale` 清掉 → 成本基失真的保护降级窗口只维持一笔成交间隔，下一笔起 H1c 类 staleness 门就可能放行 IRREVERSIBLE 强平（P2）。
  2. **`FutuPortfolio::onPositionUpdate`（`FutuPortfolio.cpp:211-225`）直接改 `position` 却既不重算 `unrealized_pnl` 也不调 `updateDailyPnL`**，此后若尚未有 `onTick`/`setShadowFromEngine`，`daily_pnl` 残留旧仓算出的值（P2）。
  3. `hasInvalidCloseBasis()`（`FutuPortfolio.cpp:359-372`）只判 `_pos_restore_pending || (close_basis_anchor_valid && preclose<=0)`——若某条异常路径让 `close_basis_anchor_valid=false` 而 `_pos_restore_pending=false`，H1c 反而返回 false 放行（正常代码路径都会置 true，属防御缺口，建议 `!close_basis_anchor_valid` 一并纳入）。

### 6.4 停报相位与「撤销存量挂单」完全脱钩（除 CORE 已述外的矩阵）

做市风控中「停止发新报价」和「把场上已有挂单撤掉」是两件不同的事，当前代码把它们拆开手工配对，导致多个风控分支只改状态不撤单：

| 触发场景 | 状态变化 | 是否撤销场上存量 MM 挂单？ | 后果 |
|---|---|---|---|
| 常规 `HALT_TRADING`（`RiskCoordinator.cpp:273`） | `qphase=RISK_HALTED` + `RM.haltTrading` | **有** `cancel_all_quotes`（但此后重试托管被 CORE-07 跳过） | 首次撤单发出，后续丢 ack 无重试 |
| 合约级 `maxPosition` 超限 / zombie 闩锁（`checkHardPositionRisk` 设 `risk.halt_quoting`） | `FutuQuoter::refreshQuotes:567` 内 `cancelAll` | **有**（前提是该 tick 通过 `preCheck` 走到了 `processQuoting`） | 单边盘口 `bid1/ask1=0` 或 `preCheck` 频控早退时**走不到这里** |
| **`TOXICITY` / `MARKET` 暂停** | `qphase=TOXICITY/MARKET` → `canQuote=false` | **只撤 `tc.quoter`（当前 tick 所属的那一个合约）**，且靠全实例单个布尔 `_pause_cancel_active` 边沿（`StrategyCoordinator.cpp:1148-1151`） | 策略是多合约实例（MA701+MA705）：A 合约触发毒性/波动暂停，**B 合约存量挂单留在盘口继续挨逆向成交**；且 `_pause_cancel_active` 在 B 的非暂停 tick 被复位，A 后续 tick 又反复撤 A |
| **多合约 `MARKET` 相位互踩**（新发现，已逐行核实 `StrategyCoordinator.cpp:1124-1132`） | A 合约 `sig_ctx.shouldPause()`（波动率 `EXTREME`）→ `setQuotingPhase(MARKET)`；下一条 B 合约正常 tick `else` 分支执行 **`tryResumeFrom(MARKET)` 把全策略共享 `qphase` 翻回 `NORMAL`** | B 翻回 NORMAL 后同一 tick 直接走 `processQuoting` 对 B 正常发报价（A 的 MARKET 状态不再表达） | 跨期合约「近月逼仓剧烈波动、远月平静」时，远月 tick 把近月触发的停报相位清掉；A 与 B 交替触发时共享相位和 `_pause_cancel_active` 高频翻转抖动 |
| **毒性首 tick 滞后一拍**（`StrategyCoordinator.cpp:1111` vs `:1218`） | `toxic_pause_now` 在 Step 前段读的是**上一 tick 旧值 `_toxic_pause_active`**，本 tick 新算出的 `_toxic_pause_active`（`:1218`）在注释里明写「供下一 tick gates 消费」 | 本 tick 不会进入 `TOXICITY` | 即便毒性 `is_toxic` 能触发（当前 VPIN 死只影响毒性总开关，若按阈值调开），**首 tick 仍按正常价发一轮报价，下一 tick 才停报** |
| **`BLOCK_SIDE_LONG/SHORT`**（`RiskCoordinator.cpp:320-357`） | `TS.blockLong/Short` + `qphase=RISK_HALTED` + `RM.pauseQuoting()`，**没有 `cancel_all_quotes`**，名字写「单边 BLOCK」实际把 qphase 设为双边全停的 `RISK_HALTED` | **完全不撤单**（对比同函数 `HALT_TRADING` 与 delta-rate `:179` 都有 `cancel_all_quotes`） | 名义「方向限制」触发后旧买旧卖全留盘口，`canQuote` 停新单但不撤旧单；且 `RM._long_blocked` 未置导致 `isTradingHalted` 语义与其它路径不同 |
| **`preCheck` 失败（频控超限 / 单边盘口 `bid1<=0` / 非严格时段）** | `processTick:621` 直接 return，不进 `processQuoting` | **不撤单**（单边盘口注释 `:962` 自承仅告警） | 若市场急速变化导致本方旧单变成逆向毒单而当前盘口保护拦截报价，旧单不会被自动撤掉；风控 SL/撤单保护链被时段/盘口早退截断 |

- **修复方向（需用户确认行为变化并回测 A/B）**：建立「报价门禁不变量」——凡进入 `!canQuote()` 或 `RM.isTradingHalted()/isQuotingPaused()` 状态，由统一的幂等函数负责目标范围的存量单撤销（`FutuQuoter::cancelAll` 内 B+ `tryMarkPendingCancel` 已去重，重复调用不会重发已 pending 的单，幂等安全），不再靠各分支手工 `_pause_cancel_active` 配对；`MARKET` 与 `TOXICITY` 改按合约维护源活跃集合再聚合成相位（明确「按合约停报」还是「全策略停报」——若要按合约停报则 per-code halt 门进 `processQuoting`，若策略级停报则全合约撤单统一）；毒性相位计算顺序调整为先算 `_toxic_pause_active` 再据此切相位（首 tick 即拦住）。

### 6.5 Closeout 残余缺陷（`CORE-02` 与 `CORE-11c` 之外，均属收盘资金线）

1. **tick 路径 Closeout 执行器没有「交易时段」硬门**（`CORE` 外新点）：
   - `StrategyCoordinator.cpp` 注释声称「closeout executor 发单仍逐单过 preCheck」——**不成立**：`CloseoutExecutor` 直接调 `_router->submitBuy/submitSell` 根本不经 `preCheck`。
   - `processTrigger` 在 `TRIGGERED/DRAINING/...` 返回 true 后，`UftFutuMmStrategy::handleCoordinatorTick:945` **无条件**调 `_closeout_orch.onTick(ctx, tick, now_ms)`，`CloseoutOrchestrator::onTick:188-196` 只要 executor `isActive()` 就跑 `runExecutorBlock`；`CloseoutExecutor::handleExecuting` 全文无 `is_trading_session` 检查（timer 路径 `onTimer` 加了时段门，tick 路径漏了）→ 若在收盘/午休边界还有零星 tick 推进，executor 在**非交易时段继续发 FAK** 被拒/撤，反烧 retry 或触发错误状态。
2. **非交易时段 `FAILED` 永远不会发 `CLOSEOUT_FAILED_FINAL` 终极告警**：
   - `processTriggerImpl` `FAILED` 分支（`CloseoutOrchestrator.cpp:77`）在非交易时段 `if (!tc.is_trading_session) return true;` 跳过 `checkCloseoutRetry`，而 `CLOSEOUT_FAILED_FINAL` 的 `broadcastAlert` **只写在 `checkCloseoutRetry` 里**（`FutuRiskMonitor.cpp:1074-1085`）。
   - 若收盘前最后一次失败时 `retry_count < max_retries`（如 10 次只用了 2 次就到 15:00/23:00），进入非交易时段后不再调 `checkCloseoutRetry` → **永远不发 `CLOSEOUT_FAILED_FINAL`**，只留下一条普通 `CLOSEOUT_FAILED (retry 2/10)`，持仓无声过夜。
3. **策略主动撤单 / DRAIN 超时清扫被误判成「零成交拒单」烧 retry**（`CloseoutOrchestrator.cpp:390-408`）：
   - 为区分 FAK 部分成交，代码查 `_deps.order_router->getActiveOrders(Source::CLOSEOUT)` 找 `total_qty`；但 `OrderRouter::getActiveOrders` **排除了 `pending_cancel=true` 的单**！
   - 一旦本进程主动撤 closeout 单（如 DRAIN 超时清扫、追价撤旧、风控撤单），该单已被标 `pending_cancel=true` → `getActiveOrders` 查不到 → `total_qty=0` → 判为 `zero_fill_reject=true`；而 `self_canceled` 只看 `isTradingHalted()`，DRAIN 超时清扫时并未 halt → **把自己的主动撤单当成柜台拒单**，转 `FAILED` 且 `retry_count++`。
4. **`CloseoutExecutor` 参数硬编码未接配置**：`CloseoutExecConfig.max_batch_size = 20`、`settle_quiesce_ms = 200`（`CloseoutExecutor.h:86,93`）在 `FutuModuleAssembler.cpp:406-415` 装配时未从 yaml 映射——yaml 若写 `maxBatchSize` 不生效且被审计报 unknown。
5. **MA closeout 限价 3131 幽灵价（已在执行摘要/线上取证中核实的完整逻辑）**：14:58 MA 平仓 SELL 限价 3131 而市价 3392（低 7.7%），因 `CloseoutOrchestrator.cpp:216` 取 `portfolio` 的 `anchorState->bid1` 并经 `CloseoutExecutor.cpp:358` FAK 保底 `price = min(price, snap.bid1)` 把卖价压到了当时的 `bid1=3131`；`FutuPortfolio::onTick:84-85` 对 `cs->bid1/ask1` 无条件直接写 `tick->bidprice(0)/askprice(0)`，不像上一行 `last_price` 有 `>0` 守卫，更没有与 mid/last 的偏离上限保护——**收盘集合竞价阶段异常盘口（疑似跌停参考买一 3131）进入缓存被当成对手价保底**。建议：① `onTick` 对 `bid1/ask1` 加 `>0` 与 `bid<=ask` 及偏离 `last_price` 合理范围守卫，异常盘口丢弃保留上一有效值并限频告警；② closeout 发单价在对手价基础上加一层「离 `last_price`/mid 最大允许滑点保护」（如 `max(min_price, last_price - max_slip_ticks)`），避免 FAK 在脏盘口或极端薄盘口下挂出深达 7.7% 的砸盘价（FAK 遇到深度不足会一路向下成交到该限价）。
6. **状态日志不带策略标识且时间戳混乱**：`[RISK] CLOSEOUT_...` 与 `[QUOTE]`/`[PERF] kpi` 周期日志都不带 `sid`（两策略写同一个 `Runner.log`）——实测 14:58 两个策略的 `TRIGGERED/COMPLETED` 交错打印，看起来像单个状态机乱跳（如刚 `COMPLETED` 又 `TRIGGERED`），KPI `t2q_p99` 两策略两行相邻也无法分辨哪行是 MA 哪行是 EC。建议统一在日志格式加 `[sid]` 前缀（策略层日志字符串改动，零逻辑影响）。

### 6.6 其余风控、信号与自成交业务缺陷（P1/P2 汇总表）

| 编号/级别 | 问题与位置 | 机制与后果 | 修复建议 |
|---|---|---|---|
| **B4-01 P1** | **`reanchorPosBodAfterSync` 在每次盘中 `onChannelReady` 都重锚 `pos_bod` 却不清 `day_cashflow`**（`FutuRuntimeOps.cpp:535-536` 无首次守卫，`FutuPortfolio.cpp:196-209`） | 恒等式 `daily_pnl = (pos*last - pos_bod*preclose)*mult + day_cashflow` 被破坏：设 `pos_bod=0, preclose=90`，早盘买 5 手 @100（`CF=-500`）现价 110，真实日盈 `(550-0)-500 = +50`；盘中 TD 重连后 `pos_bod` 被改成 5、`CF` 仍 -500 → 新日盈 `(550-450)-500 = -400`，**凭空多出 -450 假亏**（通式虚增亏损 `=-(当前仓-原BOD仓)*preclose*M`）。当前 Esunny `preclose=0` 走镜像公式不吃 `CF`（且 H1c 降级）所以暂未强平，但 UI 日亏显示跳变误导，**一旦换 `preclose>0` 行情源，一次重连就触发错误 IRREVERSIBLE 强平**；同时盘中进程重启 `pos_bod` 重锚当前仓 + `CF` 清零会把**早盘已发生亏损从日亏风控中洗掉**（SOP 反复重启相当于放宽日亏线）。`SpreadRiskManager::_portfolio_peak_pnl` 同样盘中重启清 0 未持久化（AGENTS §22-②b 漏做） | 【策略层】加「每交易日只重锚一次 BOD」守卫（记录 `_last_reanchored_tdate`，非首启窗口重连只同步持仓不改 `pos_bod`/`CF` 并重算 `updateDailyPnL`）；把 `{trading_day, 当日BOD持仓, 累计day_cashflow, portfolio_peak_pnl}` 原子持久化到 `<sid>` 小 JSON，同日盘中重启恢复原始 BOD 与累计现金流而非清零重锚（需按交易日严格校验）。`onPositionUpdate` 补 `updateDailyPnL` |
| **B4-02 P1** | **信号在线权重与内部状态的跨日/跨节污染**：①`SignalAggregator::reset`（`SignalAggregator.h:310-311`）只调 `_weight_framework->resetTickState()`（只清 `_tick_counter` 和 MA 队列），**不清 `_ic_trackers` 里的 `pending_signals`**（全清只在 `AdaptiveWeightFramework::reset` 里，无人调用）→ session 重置后第 1~5 笔收益与重置前旧信号错配计算 IC，污染整个 `ic_window=2000` 窗口；②`OFISignalSource` 跨真间隙只清 prev 盘口不清 `_ofi_history` 与 `_cumulative_ofi` → 午休 2 小时前的 OFI 累计余额混入午后开盘信号；③`LeadLag` `maxAgeMs` 配 0 关闭超龄门，anchor 断供时非 anchor 的 LL 信号一直 `valid=true` 拿陈旧值参与加权 | 在线 IC 权重框架虽能防负权重/发散（`ic_factor` 被 clamp 在 `[0.3,2]`、下限 floor 0.05 保证权重非负非全零——已排除权重发散假阳性），但错误配对的收益会拉错各信号相对权重；跨午休陈旧 OFI 方向偏见在午后开盘直接偏移 fair value | 【策略层】`SignalAggregator::reset` 改调框架完整 `reset()` 并清理 pending 队列；OFI 真 gap 时同步清 `_ofi_history`、`_cumulative_ofi=0`；给 LeadLag `maxAgeMs` 设合理默认（如 3000ms）或 anchor 超龄时 LL 判 invalid（数值行为会变，需 A/B 确认）。 |
| **B4-03 P1** | **`use_signal_aggregator: false` 假「legacy」开关：关掉的不只是 α 模型，而是整套 `updateSignals` 风控相位检查** | `FutuModuleAssembler.cpp:542` 打印「using legacy architecture」，但 `_signal_aggregators` map 指针本身非空（只是 map 内为空）；`updateSignals` 更新 `book` 后 map find 不到在 `:1089-1092` 提前 return → **跳过了 `updateSignals` 后半段全部内容：MARKET 波动暂停、TOXICITY 相位、毒性更新与自成交校准** → `processQuoting` 走 `fallback_spread` 裸对称固定价差报价 | 这是「配置开关语义暗门」：运维以为关信号聚合只是退回简单价差，实际把极端波动保护也一起关了。修复：既然 legacy 架构早已不存在，**在加载校验处拒绝 `use_signal_aggregator: false`（fail-closed 报错）或删除该开关固定走 SignalAggregator**（线上当前为 true，拒绝非法值零线上影响）。 |
| **B4-04 P1** | **`SelfTradeCalibrator` `tick_size` 恒为 `1.0`，EC 成交后退价偏移翻倍为 6 tick（已亲验）** | `SelfTradeCalibrator.h:123` 默认 `tick_size(1.0)`，`fromVariant` 不读 `tickSize`，工厂与装配从不调 `setTickSize`（全生产零调用）；而 `SelfTradeCalibrator` 是**全策略一个共享实例跨合约用同一个 `tick_size`**。`getFillRetreat`（`SelfTradeCalibrator.cpp:378`）`offset = retreat_ticks(3) * tick_size(1.0) = 3.0 元` → MA（tick=1）是 3 tick 正常，**EC（tick=0.5）变成 6 个 tick** 的退价（设计 3 tick = 1.5 元），且 `:201,269` `move_ticks = move/tick_size` 使 EC 的逆向波动阈值放大一倍 | EC 每成交一次后 5s（`retreatCooldownMs`）内买价被压到 `last_buy - 3.0`、卖价抬到 `last_sell + 3.0`（EC `base_spread` 全宽才 4.5 元，一次退价偏移就吃去大半甚至更多），扭曲 EC 成交后报价与库存周转。修复：calibrator 按合约存 `tick_size`（装配时为每个合约设置 `ci.tick_size`），`getFillRetreat` 用该合约 tick_size 并做 floor/ceil 网格对齐（回测对比验证，属修正错误参数效果的行为修复）。 |
| **B4-05 P2** | **`cold_start` 阈值单位错配且 `ColdStartPolicy` 覆盖上游加宽、丢掉 alpha 中心偏移** | ①`StrategyCoordinator.cpp:1254` `cold_start` 条件写 `confidence < alpha_sensitivity * cold_start_confidence_factor(0.005)` —— 把「价格灵敏度（热参 `alpha_sensitivity` 范围 `[0,1000]`）」乘进无量纲置信度阈值：若热调 `alpha_sensitivity=200` 则阈值 = `1.0` → **永久 cold_start**；②`QuotePolicyChain.h:311-327` `ColdStartPolicy` 直接用 `ctx.mid` 重算 `l0_bid/ask`，丢掉 `fair_value` 的 `alpha_adjustment`，并**覆盖链中更早执行的 `RiskWidenPolicy` 和 `LimitPricePolicy` 刚拉宽的价差**（越近涨跌停或风险加宽时被冷启动策略改窄） | ①cold_start 改用独立无量纲配置阈值（如 `coldStartConfidence: 0.1`）与 `alpha_sensitivity` 解耦；②`ColdStartPolicy` 改为在当前 `(l0_bid,l0_ask)` 基础上只「向外拉宽到最大半宽」而不重写中心价（保留 `alpha` 偏移与前序加宽）。需回测 A/B 验证。 |
| **B4-06 P1** | **`ORDER_RATE` 等速率违规在 `checkRisk` 中数学不可达（被 `preCheck` `<` 早退截胡）+ 频控窗口与状态机缺陷** | `preCheck:939` `if (!_risk_monitor->checkRateLimits()) return false;` 先执行（`checkRateLimits` 判 `orders < max`），返回 false 时 `processTick:621` 直接早退；而 `checkRiskLimits:282` 产生 `ORDER_RATE` 违规的条件是 `orders > max`（严格大于）——能走到 `checkRisk` 必有 `orders <= max-1`，**所以 `checkRisk` 里的 `ORDER_RATE` 违规分支及 R8-a「持续超限超 `orderRatePauseMs` 进 ERROR + 全撤 + 抬 `HR_RATE_BREACH` 位」护栏在正常 tick 路径 100% 不可达**！叠加 `preCheck` rate 失败早退还跳过 `processAutoCancel`（CORE-07）（线上今天日志中 `ORDER_RATE` 触发为 **0 次**与此完全吻合（真实效果是「超限时只停发新单、不撤旧单、不进 ERROR 退避，窗口一过边界 2× 速率振荡」）。其它频控边界问题：①`RiskMonitor` `_order_times` 环形容量硬编码 `MAX_TIMESTAMPS=256`，而 loader 允许 `maxOrdersPerSec` 配到 500 → 配 257~500 时环满 push 失败，计数封顶 256 **永不触发**；②`maxCancelsPerSec/maxTradesPerSec` 配 0 导致 `count < 0` 恒 false 全拦截（与 C3-02 同）；③`CANCEL_RATE`/`TRADE_RATE` 只产 `WARNING`，`determineActionWithCategory` 只数 `BREACH` → 返回 `RiskAction::WARN`，而 `RiskCoordinator` switch **没有 `case WARN`** 落 default 无动作；④滑窗写入时间用 `_current_time`（仅 `on_tick` 更新，TD 静默期时钟冻结堆积同戳），且 `pruneRateWindows` 只从头 `try_peek` 遇首个未过期就 `break`（若时间戳非单调，后面过期的清不掉造成假超速率）） | 统一频控决策点：`preCheck` 只做最终放行参考位标志，不因 rate limit 跳过 `checkRisk` 与撤单维护；统一不等号（`>=` 与 `>` 一致）；`MAX_TIMESTAMPS` 扩到 1024 或按配置上限适配；滑窗内部时钟统一（实盘墙钟/回测 replay 分开自洽），裁剪改为遍历清理过期项（256~1024 槽成本极小）而非遇头停；补齐 `case WARN` 处理或合并动作。需 A/B 验证开盘 burst 不误触长停。 |
| **B4-07 P1** | **撤单速率统计记的是「收到撤成 ack」而非「发出撤单请求」，对真实撤单风暴失明；MM 单不经统一发单限速** | `FutuRiskMonitor` `_cancel_times` 只在 `FutuRuntimeOps.cpp:990-991` `if (isCanceled) recordCancel()`（收到 `WOS_Canceled` 回报才记）时记录——其中还包含 FAK 剩余自动撤，却**不统计策略发出的 `stra_cancel` 请求数**（被同步拒发的撤单 `orderAction` -1 无回报、柜台拒撤均不计入）；closeout 发出的单不计入 `_order_times`；MM 单直接 `ctx->stra_buy` 绕过 `OrderRouter` 限速桶 | 策略在异常循环里高频发撤单但撤单回报没回来（柜台流控/半死连接）时，`maxCancelsPerSec=30` **完全测不到发出的撤单洪峰**；叠加 `TraderAdapter` 框架 `riskmon` 也全部注释禁用（D1-10）→ **整条链对真实发撤速率没有有效保险丝**。修复：在每次实际调用 `ctx->stra_cancel` 处（或统一发撤出口）记发出请求时间戳，closeout 发单计入 `_order_times`；评估恢复框架层通用限速（授权）。 |
| **B4-08 P1** | **自成交防范（STP）只拦减仓单不撤本方 MM 单，TakerReduce 被自己挂单挡死并写 30s 冷却；STP 排除 `pendingCancel` 单留自成交窗口** | `OrderRouter.cpp:63,104,137,168` 所有 router 单（含 `CLOSEOUT`、`RISK_REDUCE`）遇 `checkSelfTrade` 冲突直接 `return self_trade_blocked=true`，**不执行 tracker 已经算好的 `CANCEL_MM_FIRST` 建议**。`RiskCoordinator::checkTakerReduce:94-102` 一旦 `self_trade_blocked` 或 `rate_limited` **照样写 30s 冷却时间戳 `_last_taker_reduce`**（多头触发 taker 减仓（减仓价取 `bid1` 发 SELL），而本方 MM bid 正挂在 `bid1` → 每次 taker 减仓都撞本方 MM 被 STP 拦截 → **写 30s 冷却不再减仓** → 30s 后本方 MM 还挂着又撞一次再续 30s → **紧急主动减仓机制长期被本方做市买单锁死**。同时 tracker `checkSelfTrade`（`:547`）排除 `pendingCancel` 的 MM 单 → 本方 MM 卖单刚发撤单还没死时，router 风控买单穿价发出 → **与尚未死掉的 MM 卖单自成交**；STP 也只查 MM 单不查 router 其它源互撞，MM 报价路径本身不靠 STP（只靠价格保护）。另全系统无每日报撤比（OTR）累计监控（`shouldCancelDueToRate` 零调用）。） | 【策略层】对 `RISK_REDUCE` 与紧急 closeout 单实现 `CANCEL_MM_FIRST`：发现本方冲突 MM 挂单时先撤冲突一侧 MM 单（减仓前撤掉本方同侧买单本就合理），短暂延迟（如下一维护检查或 50~100ms）再发减仓单，被拦截时只写**短冷却（如 200ms）而非 30s**；对 `RISK_REDUCE` 将 `pendingCancel` 单也纳入保守冲突考虑或延迟重发防自成交；增加日内累计报单/撤单/成交计数与报撤比观测。 |
| **B4-09 P2** | **`SideFillBreaker` 按「成交回报笔数」而非手数熔断，拆单成交误伤被动做市** | `SideFillBreaker.h:92-107` 每次 `on_trade` 回调 `++count`，阈值 `maxConsecutiveSameSide=5`、窗口 3s、暂停 5s（线上配置 5 次） | 一笔 10 手被动挂单被市场单吃掉，若柜台/推送拆成 5 笔 2 手回报（Esunny 拆单/多对手撮合很常见），瞬间计 5 笔触发熔断撤全合约停 5s；反之单笔 50 手扫货只算 1 笔不触发。防逆向扫货被撮合拆单粒度支配。`setConfig` 无锁写 `_cfg` 与读侧轻微竞争。修复：改按窗口内同向加仓手数（或手数+笔数双条件）累计，`setConfig` 加锁（行为改变需 A/B）。 |
| **B4-10 P2** | **zombie 撤单重试预算注释与代码差一倍** | `UnifiedOrderTracker.cpp:396-410`：注释写「1s→2s→4s 总预算 7s」，`max_retries=3`；代码在 `cancel_retry_count==3` 时用 `shift=3` 算 `interval = base<<3 = 8000ms` **之后**才判断重试失败转 zombie → **实际预算是 1+2+4+8 = 15s**（比设计预期多等一倍才升级 zombie） | 修正移位或条件使预算与设计一致（或修正注释为 15s 并经确认），明确 zombie 判定 SLA。 |
| **B4-11 P2** | **`on_session_end` 偶发触发会不可逆停掉套利线程 + 进入 CLOSEOUT，恢复只 `setEnabled(true)` 不重启线程** | `FutuRuntimeOps.cpp:758-761` `onSessionEnd` 只撤 quoter（不撤 router arb 在途单）并 `_async_arb->stop()`（join 并销毁工作线程）；恢复路径（`onChannelReady`/`RiskResume`）只 `setEnabled(true)`（只写原子 bool）**从不重新 `start()` 线程**；若再遇锁内 join 还死锁（§4.4） | 一旦 `WtUftTicker` 窄条件偶发触发 `on_session_end`，async arb 线程死亡后永久不复活（线上 EC 开 `useAsyncArbThread=true`），直到重启进程。修复：`onSessionEnd` 改为仅设置可恢复的暂停标志不销毁线程，或为 `AsyncArbitrageExecutor` 实现加锁幂等 `start()`（确保 `stop` 后可重启且绝不双线程）；并从 `onSessionEnd` 去掉持锁 join（见 §4.4）。 |

### 6.7 做市报撤行为与定价竞争质量评估（业务效率视角）

- **已有的好机制（不是全撤全挂）**：核实 `FutuQuoter` 是按侧按档差量 reconcile，价格未变不重挂，`sticky` 阈值设计为非对称区间：当前挂单价基础上，bid 价**上移超 `2×improveRetreatRatio`（示例 2×2=4 tick）或下移超 `2×stickyThreshold`?** 精确按代码 `FutuQuoter.h:321-331`：阈值基准为 `sticky_threshold*tick_size`（2t），改善侧（往盘口好方向追价）容忍 `improveRetreatRatio(2.0)` 倍（4 tick），退让侧为 1 倍（2 tick）——即 fair_value 在 ±1 tick 噪声内波动**不会触发撤挂**，只有突破滞后带宽才撤。`maxAgeMs` 10s 超期撤与 STALE 近 mid 延寿控制挂单存活。方向设计上合理。
- **但有三点拉低做市质量与资金效率**：
  1. **B+「先撤确认再挂新」与 500ms 补挂节流造成的报价空窗**：价格跨阈值撤旧单后，新单要等撤单 ack 回来或下一 tick 才挂，而 `onOrderEvent` 的 `requoteAfterFill` 又受 `requote_after_fill_min_interval_ms=500ms` 限制且 `:1726` 用 `min_valid_qty = obligation_min_qty = 10` 作为触发门槛——L0 scout 只挂 1 手导致 `has_valid_bid` 不满足，很多正常成交/撤单回调都会进入 `requoteAfterFill` 空转检查（维度 5 P2-3 性能分析同源）；同时 `requoteThrottleAllow` **在还没确认真正下出新单之前就先写 `last=now`**（`:1684`），若后面因 `side_pause` 或 slot 没挂成也白白耗掉 500ms 补挂额度，拉长该侧的「缺腿裸奔时间」。
  2. **价差与保护参数使报价频繁挂在盘口外侧**：MA `base_spread=3` 理论全宽 3t，但 `floor/ceil` 到整数价位 + `sm` 低置信加宽后，常态容易挂出 4~8 tick 宽的双边价，在盘口价差仅 1~2 tick 时并不在买一/卖一上（上面验算中性 3432/3436 宽 4t 而市场 3433/3435 宽 2t），成交率偏低、主要以 scout 1 手在盘口边缘探测；而义务层 L1 在 `baseQty=10` 大尺码下一旦价格到位就容易单笔吃到较大库存。`max_delta=24` 软限很大、`k_cap` 在未达软限时又把 skew 限制在 1~2 tick，使**库存轻中度累积时价格偏移很钝、主要靠挂单被动等成交**，与「小尺码快周转做市」有差距。这属于策略参数与模型风格权衡，建议结合盘口 tick 宽度、库存半衰期与真实成交 markout 数据回测调优，不在代码审计里擅定参数。
  3. **跨腿「对腿陈旧（stale leg）」问题**：同一 Esunny TCP 读缓冲里的 MA701 与 MA705（或 EC 两腿）在同一个 epoll 线程上**串行依次调策略 `on_tick`**——给合约 A 算报价时用的对腿 B 盘口，是 B **上一轮 `on_tick` 完成时**留下的旧值（滞后量 ≈ A 一整轮完整 `on_tick` 耗时，重挂慢拍时达数百 µs）；两腿轮流一先一后，对腿新鲜度不对称。减少单拍锁内耗时（维度五）直接缩短对腿陈旧窗口；策略侧如需更严，可在报价时对「对腿快照年龄/交易所时间差」超阈值时保守加宽（需回测 A/B，且 MA701/MA705 跨期套利基差敏感）。

---

## 7. 维度五：性能优化与低延迟（评分 4.5 / 10）

> 目标标尺：期货低延迟高频做市的核心追求是**低且稳定的 tick-to-quote、quote-to-ack、cancel-to-ack 以及低报价空窗率**。评价分为「策略内常数项」「尾延迟非线性来源（锁/IO/自旋/抢占）」「测量尺子是否真实」「部署与通道物理底座」四部分。严格遵守 `_cb_mtx` 保留裁定，所有优化围绕**缩短临界区、减少无效计算与分配、消除锁内阻塞与慢操作、单属主投递**展开，不拆大锁。

### 7.1 先修尺子：当前 KPI 的 `t2q_p99` 到底在测什么（这是理解线上延迟的前提）

维度五通过源码与反汇编核实，并经主会话线上 KPI 日志验证：

1. **`t2q_p99` 的真实血缘**：`PerformanceMonitor.cpp:406` 输出 `_last_win_p99_ns[0]`，由 `evaluateAndResetWindow`（`:374-399`）**每 60 秒**对窗口环 `_win_tick_to_quote` 做一次 `vector` 拷贝 + `std::sort` 精确排序算出（**不是** P² 在线分位算的——P² 只用于 60s `getSummary` 文本）；喂入样本是 `StrategyCoordinator.cpp:567`（`processTick` 入口）到 `:704`（`processQuoting` 之后）之间的 `std::chrono::high_resolution_clock::now()` 差值（Linux libstdc++ 下即 **`CLOCK_REALTIME` 系统时钟**）。
2. **它不包含什么（严重低估真实 tick-to-wire 延迟）**：
   - **不含 Esunny 交易所时间戳滞后**（它是本地时钟差，与 `tick->actiontime` 无关；Esunny 批量推送滞后体现在 `backlog` 梯子指标上，不是 `t2q` 里）；
   - **不含 `_cb_mtx` 阻塞等待**（`:956` 先抢到 `_cb_mtx` 才进 `processTick` 计时——TdSpi 在锁内做成交簿记/事件补挂同步发单时，MdSpi 在锁外等的几十~几百 µs **完全不测**）；
   - **不含 `on_tick` 前段 preamble**（`UftFutuMmStrategy.cpp:960-1071`：UI 双时钟、`drain`、replay 时钟、backlog `getLocalTimeNow`、`markToMarket`、相关性计算与 `smoothUpdateHedgeRatio`、LeadLag 推送）；
   - **不含 `on_tick` 尾段**（`_closeout_orch.onTick`、EC 的 `_arb_bridge.onTick`——里面含 cv `notify_one` 唤醒套利线程与持仓全回填、MonitorBridge、1Hz UI 快照组装）；
   - **不含 `:703` 之后的锁内监控汇总**（每秒 `checkThresholds` 窗口排序、60s `evaluateAndResetWindow` + `getSummary`——它们不污染当拍样本，但持 `_cb_mtx` 阻塞下一拍与 TdSpi）。
3. **存活偏差（早退全部不采样）**：`processTick` 在 `:606`（closeout 活跃）、`:616`（section break，里面刚做完 `cancelAll`）、`:621`（`preCheck` 失败：非交易时段/频控超限/单边盘口/滞后时段判非交易）、`:676`（`checkRisk` 失败即 halt/taker 减仓）全部 `return` 跳过 `:703` 采样——**最紧张、最异常、最容易堵的行情恰恰不进 `t2q` 直方图**！这正是历史注释敢写「tick-to-quote p99 实测 ~600µs 说明非策略 CPU 阻塞」的原因——拿了一把只量顺风段的尺子去论证逆风段没问题。
4. **非单调时钟溢出隐患**：用 `CLOCK_REALTIME`（`high_resolution_clock`），若 NTP 校时步进回拨，`end - start` 为负 `.count()`（int64 负值）传入 `recordTickToQuote(uint64_t)` 转无符号成 **~1.84×10¹⁹ ns（约 584 年）**，立刻击穿 max 与 p99。
5. **其它 KPI 通道状态**：
   - `fc_p99`（`SIGNAL_TO_ORDER`）线上恒为 `0.0us`：因为非 invariant TSC 已正确停用所有 rdtsc 埋点（`TscClock::calibrated()==false`），`fc` 窗口永远为空显示 0（显示 0 容易让人误读成「延迟为 0 非常快」，应显示 `n/a`）；
   - `ORDER_TO_ACK` 实盘**零样本**（挂在永不被调用的 `on_entrust(true)` 分支，CORE-03）；
   - `CANCEL_TO_ACK` 与 `QUOTE_TO_FILL` 用 `_exchange_time_ms`（只在 `on_tick` 更新的 1ms 精度伪时间）减 `place_time/cancel_time` 再乘 `1e6` 标称 ns：同 tick 内算出来是 **0ns**、跨 tick 跳变反映的是「tick 时间走了多少」而非真实墙钟 RTT；且 `cancelAll/cancelSide` 不传 `now` 使 `cancel_time=0` 大量漏采，重试又刷新 `cancel_time` 低估首次撤单延迟。
6. **线上真实 KPI 读数比 600µs 更严峻**：线上 14:20–14:55 的 `[PERF] kpi` 每 5 分钟打出**两行**（MA 与 EC 各一行，但**KPI 行本身不带策略 `sid` 标签**，分不清哪行属于谁——观测缺陷），其中**一行 `t2q_p99` 持续在 1,007–1,818µs（1.0–1.8ms），`max_p99` 从 1321µs 涨到 1929.9µs；另一行在 181–419µs**；单样本 `[PERF] High tick-to-quote latency`（阈值 500µs、5min 节流后每几分钟一条）实测最高 **2795µs（2.8ms）**、多次 1000–1400µs。
   - **那 1.0–1.8ms 的那一路大概率就是每 tick 在 `processAutoCancel` 里反复扫描累积了 50 分钟 `_active_indices_buf` 的实例（CORE-05）叠加 1s/IC 尖峰的结果**（哪一路是 MA 还是 EC 需结合日志上下文或补 sid 标签确认；MA 14:05 后 tick 频率高于 EC 可能性大，但不能无标签武断指定）。

### 7.2 端到端延迟预算分解（Esunny 行情 → 策略报价 → 交易发送）

| 链路阶段 | 机制（已核实源码/反汇编） | 量级与性质 | 在 `t2q` 内? | 持 `_cb_mtx`? |
|---|---|---|---|---|
| **A. 行情排队与同包串行** | Dstar `TEventLoop` 单次 `read` 最多 128KB 并循环解析全部帧；多合约/积压帧在**同一 epoll 线程内联串行**调完上一帧策略 `on_tick` 才调下一帧 | 正常空闲为 µs 级；**批量推送/积压时，第 k 帧排在它前面的帧耗时之和就是它的排队延迟**（每帧若完整 `on_tick` 花 1ms，包里积 20 帧，最后一帧等 ~20ms，而它自己 `t2q` 仍只记自己那段） | **否** | 否（在 SDK 线程队列/缓冲里） |
| **B. Parser 解析与字段转换** | SDK 内部 string/map；`ParserEsunny.cpp:280-324` 两次 `StrUtil::split`（返回 `vector<string>` **堆分配**）+ `strToTime` 多次 string replace 拷贝 + `getDateTime`（`localtime`） | 估算每帧每合约 **~2–10µs**（字符串 vector 分配 + 若 `TZ` 未设含一次 `/etc/localtime` stat ~1.4µs+） | 否 | 否 |
| **C. 引擎分发 + `UftStraContext` 前置段** | `_data_mgr` tick map 两次哈希 find + retain/release；`RtTicker` 扫 session；`TraderAdapter::onTickPiggyback` 时钟；`UftStraContext::on_tick` 无锁更新持仓浮盈 | 估算 **~1–4µs/拍**（含数次时钟与 map 哈希），位于策略大锁外 | 否 | 否 |
| **D. 抢 `_cb_mtx` 等待** | `lock_guard<recursive_mutex>` 阻塞等待 | **无上界**（等于其它回调临界区剩余时间），当前 KPI **完全不测** | 否 | 抢锁阶段否 |
| **E. `on_tick` preamble（锁内）** | 时钟、drain 检查、markToMarket（4 次 portfolio 递归锁）、相关性 EWMA 与每 10 次配对重算 corr/beta（约 100 窗口 200 次 `std::log`） | 常态估算 **~3–15µs**（相关性重算拍更高） | 否 | 是 |
| **F. `processTick` 前置与 `preCheck`** | `TickContext` 构造、`isOrderSubmissionAllowed`（`getCurMin` 内 `localtime` 含 `TZ` stat）、session `getSession` 哈希、`getContractSnapshot`（2 层 portfolio 锁）、closeout Stage0（orch 锁 + RM halt 锁） | 估算 **~2–5µs/拍**（含 `localtime` 若 `TZ` 未设固定 ~1.5µs） | **是** | 是 |
| **G. Stage2 行情/账本更新** | `_portfolio->onTick`（4 层递归锁）+ 3 次跨 DSO `stra_get_local_*` 哈希 + `setShadowFromEngine`（5 层递归锁含一次对空 `_arb_manager` 白加锁）+ `publishPnLSnapshot`（3 次锁） | 估算 **~2–6µs/拍**（该阶段 portfolio 递归锁合计密集） | **是** | 是 |
| **H. Stage3 信号与毒性** | `MarketDataContext` 推断与簿记（vector 复用无大分配）→ `SignalAggregator`（6 虚调用 + 5 `std::function` 间接调 + 15 次 unordered_map + ~25 deque push/pop）→ 毒性 `analyze` + `SelfTradeCalibrator` | 常态估算 **~2–8µs/拍**；**但每 50 拍 IC 全窗重算尖峰：本机微基准实测中位 ~90µs、p90 ~157µs（普通拍 ~0.15µs）**，每 20 拍 4 路 `nth_element` 尖峰实测 **~4.2µs** | **是** | 是 |
| **I. Stage4 `checkRisk`** | 风控滑窗、delta-rate 小环排序、`checkRiskLimits`（无违规本机实测 `.so` 调用中位 ~0.24µs）等 | 常态估算 **~1–3µs/拍** | **是** | 是 |
| **J. Stage5 `processAutoCancel`** | **`checkAutoCancel` 漏 clear 遍历全部历史累积下标**（CORE-05）+ `escalateStaleCancels` 遍历活跃 router 单 + 每拍 `latchSteadyNowMs`（非 zombie 拍也算） | **随会话时长线性增长**：微基准从 ~0.2µs（冷启动）涨到 20–85µs（5000–10000 次调用后）乃至数百 µs/ms | **是** | 是（另持 tracker 自旋锁） |
| **K. Stage5.5 `checkTakerReduce`** | 局部 `vector candidates.reserve(8)` **每拍真 `malloc`+`free`**（哪怕 0 候选）+ portfolio 遍历 | 每拍固定一次堆分配，估算 **~0.2–0.5µs/拍** | **是** | 是 |
| **L. Stage6 `processQuoting` 计算** | PreTrade 检查含 **7 次小自旋锁进出与 ~7 次 string map 哈希**（`_soft_warn_lock` 同一拍加两次重复查同一 key）；skew 多 map find；`LimitPricePolicy` 4 次 `unordered_set<string>` 哈希（纯日志边沿集合） | 纯 `computeOptimalQuote` 公式本身本机实测中位仅 **~35ns**；但外围锁/map 包装估算 **~3–10µs/拍** | **是** | 是 |
| **M. 重挂拍的同步发撤（锁内最重块）** | `FutuQuoter` 每档先撤后挂（B+ 下跨拍确认）逐笔过 `orderApiMutex` 全局锁 → `TraderAdapter` 多锁多 string map → `TraderEsunny` 多次大写临时 string、`WtKVCache` mmap+锁、共享 `m_pendingMtx` → 闭源 SDK **32KB memset + `send` syscall**；外加撤/挂 `LL_INFO` 日志链 | 纯无竞争发送本身单笔估算 **5–25µs**；一轮多笔发撤估算 **几十 µs ~ 300µs+**；若撞上日志队列满阻塞或 SDK `send` EAGAIN 自旋或 futex 睡眠则 **ms 级无上界** | **是**（Md 重挂拍） | 是（且叠加 `quoter._lock` + `orderApiMutex`） |
| **N. `processTick` 尾部监控汇总（锁内）** | `recordTickToQuote` 本身微基准仅 **~85ns**（不贵！）；贵的是每秒 `checkThresholds` 对窗口环拷贝+全 `std::sort`（本机实测 N=1200 中位 **11.5µs**、N=16,000 中位 **522µs**）与 60s `evaluateAndResetWindow`（再排一次）+ `getSummary`（`ostringstream`） | **每 1s 一次数十 µs ~ 0.5ms 尖峰；每 60s 边界两函数叠加约 1ms+ 排序尖峰**（且同拍窗口内容在两次调用之间根本没变，排了两次完全一样的数据） | 否（在 `:704` 之后） | 是 |
| **O. `on_tick` 尾段（锁内）** | `_closeout_orch.onTick`（IDLE 时每次还调 `executor->reset()` 清 14 字段）；EC `_arb_bridge.onTick`（**每拍 cv `notify_one` + pair 持仓全回填多锁 + tracker `getGeneration` 拿锁 + 构造 `std::function`**）；Monitor 1s 快照；UI 1s 快照（≥3 次 vector 堆分配） | 常态无 arb 估算 **~1–3µs**；EC 开 arb 时每拍估算 **~5–30µs**（外加唤醒 arb 线程与它抢 `_pair_states_spin` 跨核互害）；1s 快照组装估算 **~5–25µs** | **否** | 是 |

### 7.3 低延迟与尾延迟核心问题详析（`CORE-05` 外的高杠杆项）

#### (1) 每 50 拍 IC 重算与每 20 拍分位缩放尖峰（把 2% 的样本变成大尾巴，直接砸在 p99 上）
- `AdaptiveWeightFramework` 的 `ic_window` **没有从 yaml 注入**（`SignalAggregator.h:206-212` 构造 `wcfg` 漏设 `ic_window`，`rollingWindow:500` 配的是另一套缩放窗口）→ 用编译默认 **2000**；`ic_update_interval=50`。
- 每 50 拍触发 `updateIC()`：5 个 `RollingIC` 各自扫 `std::deque` 做均值/方差（2 趟随机下标访问 `deque[i]`），再切 10 段建**无 `reserve` 的局部 `std::vector<double> segment_ics`**（多次堆 realloc），每段又是 2 趟 deque 访问 + sqrt —— 5 个通道合计约 **4 万次 deque 非连续随机访问 + 110 次 sqrt + 5 次 vector 堆分配**，全部在 `t2q` 计时窗内。此外每拍还要做 **15 次 `unordered_map` 查找（`_ic_trackers`）+ ~25 次 `deque` push/pop**（即便非 IC 更新拍）。
- 本机绑核微基准实测（链接真实实现同 flags）：普通相位中位 **~147ns**，**第 50 相位中位 `90.06µs`、p90 `156.66µs`**。2% 的样本带 +90~157µs 增量，**p98 落在尖峰群里，p99 必然被这群样本与正常尾部的叠加主宰**。同时每 20 拍 4 个 `RollingScaleTracker` 同一拍触发 `_abs_history` 从 deque 拷 500 double + `nth_element`（实测 +4.2µs）把 p95 也顶起来。
- **优化（严格逐比特零数值变化方案）**：不改公式与求和顺序——① `signal_history`/`return_history`/`_abs_history` 从 `std::deque` 换成**预分配固定容量的连续环形数组**（逻辑下标 `0..size-1` 按相同逻辑顺序读，浮点累加顺序一个不差，结果 `memcmp` 可验证完全相同）；② `segment_ics` 改为栈上定长数组 `double segment_ics[10]`（段数本就硬编码 10），零堆分配；③ `_ic_trackers` 与 `_scale_trackers` 从 `unordered_map<WeightedSignalType,...>` 改为 `std::array<..., 5>`（枚举 0..4 连续）消除每拍 19 次哈希查找。预期 IC 尖峰从 ~90–157µs 降到约 **15–35µs**（具体以改后同基准复测），普通拍开销也大幅下降，回测订单序列可做到逐字节不变。

#### (2) 锁内同步发撤链：SDK 32KB `memset` 冲掉 L1D + `send` EAGAIN 无上界自旋
- **闭源 SDK 反汇编铁证**（`libdstartradeapi.so`，本机副本与线上 `libdstartradeapi.so` 同源）：
  - `DstarTradeImpl::ReqOrderInsert`（`0x1a360`）、`ReqOfferInsertNew`（`0x1a560`）、`ReqOrderDelete`（`0x1a670`）每个入口 `sub $0x8000,%rsp`（栈分配 **32,768B**）并 `call memset(buf, 0, 0x8000)`，而实际有效报文只有几十~一百字节头+载荷，却每次都把 **32KB 栈全写 0**——这台机器 L1D 一共才 32KB（且是 1 物理核共享）！**每一次发单/撤单都在锁内把自己刚热好的 `TickContext`、tracker `_orders`、quoter 档位和 map 元数据从 L1D 全部洗掉**，随后几百 ns 的代码全部变成 L1 miss；且 `FillHead` 这种 3 条 mov 的小函数也走 PLT。
  - `TTcpClient::Open`（`0x246d0`）建 socket 为 `SOCK_NONBLOCK`、开了 `TCP_NODELAY=1`（无 Nagle 延迟，好事），但 **`SO_SNDBUF` 设为仅 `0x8000`=32KB**（内核实际翻倍到 64KB 量级）。
  - `TTcpClient::Send`（`0x24c00`）：循环 `call send(fd, buf, len, flags=0)`（**没加 `MSG_NOSIGNAL`**，对端断开可能再收 SIGPIPE），失败后检查 `errno==EAGAIN` 则**立即无条件跳回重试 `send`，零 `poll`、零 `sleep`、零 `yield`** —— 一旦突发批量报撤打满 32KB 发送缓冲或对端 TCP 零窗口，**MdSpi 在同时持有 `_cb_mtx` + `quoter._lock` + 全局 `orderApiMutex` 的状态下无限自旋发 syscall**，把整个进程的 TdSpi 和另一个策略全部锁死（进程看起来 CPU 100% 但彻底停止回报）。
- **策略与包装层可做的缓解（区分策略内与框架授权）**：
  - 【策略内】`orderApiMutex` 从「每笔 `stra_*` 单独拿放一次」改为**「一轮报价撤挂批一次拿放」**（在 `FutuQuoter::refreshQuotes` 进入档位循环前加外层 `lock_guard<recursive_mutex>(orderApiMutex())`，内部现有 `orderApiCall` 同线程递归安全，锁序保持 `quoter._lock → orderApiMutex` 不变）：减少一轮 4–8 次全局 mutex lock/unlock 与 futex 换手，并防止同一轮多笔发撤被另一策略/Td 线程穿插（行为原子性更好）。同时 `FutuQuoter` 内层公共函数互相调用反复加 3~5 层递归 `_lock`（每重入一次都有 `pthread_self`/owner 检查），拆出 `...Unlocked` 私有助手只在外层公共入口加一次锁。
  - 【框架/供应商待授权】向易盛提精确工单修 SDK：①去掉 32KB `memset`（只清零实际使用的头部与 payload 长度）；②`Send` 加发送侧 mutex 防多线程帧交织、`send` 加 `MSG_NOSIGNAL`、EAGAIN 改为 **`poll(fd, POLLOUT, 1~2ms)` 有界等待**后返回失败走策略重试链（绝不允许在策略回调里死循环）；③`SO_SNDBUF` 调大到 512KB–1MB（并核对 `net.core.wmem_max`）。换库前用 `objdump` 复核偏移验证供应商是否真改了。`TraderEsunny` 层缓存 `fullCode→(contractIdx, 大写ContractNo, exchg)` 定长结构消除每单多次 `toEsunnyCode`/`getContractIdx` 临时大写 string 与哈希。

#### (3) 日志链放大：生产全 `debug` + 全局锁查 logger + root 双写 + 先格式化后判级别 + `block` 满队列睡眠
- **代码与配置实证（维度 3/5/主审计线共同核实）**：
  - `WTSLogger::m_logLevel` **只看 root logger 的 level**（`WTSLogger.cpp:199`），不看分类节；线上 `root.level: debug` → `m_logLevel=LL_DEBUG`，导致 `WTSLogger::debug` 模板**放行并格式化到 `m_rootLogger`**（`WTSLogger.h:77,85`），且 `log_dyn_raw` 先判全局 `m_logLevel`（debug 放行），`debug_imp` 里**若分类 logger 不是 root，还会同时写分类 logger 和 `m_rootLogger`**（`WTSLogger.cpp:263-285`）→ **root 是 debug 时，`TraderEsunny` 明明 `trader` 节配 info 想过滤的 `LL_DEBUG` 日志也会被 root logger 照单全收双写**。
  - 每条 `log_dyn_raw` 都会调 `spdlog::get(catName)`（`WTSLogger.cpp:439`）→ spdlog 源码 `registry-inl.h:88` 里是 **`std::lock_guard<std::mutex> lock(logger_map_mutex_)`** —— **每打一行分类日志都抢一次进程全局 `logger_map_mutex_`**；且 `getLogger`/`log` 多次按值传 `shared_ptr` 带来一串原子引用计数 RMW。
  - `TraderEsunny::write_log`（`TraderEsunny.cpp:24-32`）与 `UftStraContext::log_info` 模板是**先 `fmtutil::format` 格式化字符串、再交给 sink 判级别**——级别不通过时格式化开销已经白花。`orderAction`（每次撤单 `:1555`）和 `quoteInsertImpl`（`:1705`）的**成功路径日志写死 `LL_INFO`**：即使把 `root` 改成 `info` 它们也照样每撤一笔打一条并走全局锁+队列双写（而改 `warn` 又会连有用的风控 warn 也过滤，所以需在框架代码把这两条高频通道成功日志降为 `LL_DEBUG` 或采样）。
  - spdlog 异步队列（`WTSLogger.cpp:188,192`）：`init_thread_pool(8192, 2)` + **`async_overflow_policy::block`**。spdlog 的 `mpmc_blocking_q` 每次 enqueue 拿 `queue_mutex_` 并 `notify_one`（唤醒 worker 触发 futex syscall），2 个 worker 每条消息又各自拿 `queue_mutex_` `notify_one` 争抢；一旦文件 IO（写 `Runner.log` + nohup 普通磁盘 stdout）变慢、8192 槽打满，**入队的 MdSpi/TdSpi 业务线程会睡在条件变量上等待空槽，而它此时正持有 `_cb_mtx`** → 全策略停摆。`Logs/` 当天 Runner 日志 56.9MB、stdout nohup 也几十 MB 正说明当前队列吞吐压力不小。

- **优化分层（高收益、立竿见影）**：
  - 【纯配置 `logcfg.yaml`，下次重启生效，零代码】① `root.level` 与分类 `level` 从 `debug` 改为 **`info`**（注意 `info` 配合策略侧把不必要 info 边沿化；若想进一步砍通道成功 info 可临时 `warn` 测试排障收益，但日常建议 `info`）；②**移除 `root` 下的 `console_sink`**（只留 `daily_file_sink`）——stdout 重定向普通磁盘文件时 console sink 写行无独立 level 过滤，且文件系统抖动直接拖慢 worker 消费速度；③保持所有 logger `async: true`。
  - 【策略内可改】把 `QuotePolicyChain.h:162-174` `ArbCloseSyncPolicy` 在持续非零方向期**每拍打一条 `WTSLogger::debug`** 改为按 `arb_close_dir` **值变化边沿**打印（赋值字段照常每次更新，报价数值零变化）；把 `HotLogGate` 的全局 `_emitted/_skipped` 每拍 `lock add` 改 TLS 批量汇总（见下）。
  - 【框架层待授权】① `write_log`/`log_info` 模板在 `fmt` **之前**加 `if (!WTSLogger::enabled(ll)) return;` 预判；`TraderEsunny` `orderAction:1555` 与 `quoteInsertImpl:1705` 成功日志降为 `LL_DEBUG` 并去掉 `UftStraContext::stra_quote:1425` 每次成功 `log_info`；② `WTSLogger` 对 logger 指针做 `thread_local` 缓存（消除每行 `spdlog::get` 的全局 mutex），`*_imp` 去掉重复写 `m_rootLogger` 或加开关；`async_overflow_policy` 改 **`overrun_oldest`**（宁可丢监控日志也不阻塞交易线程）并输出丢弃计数指标；热链 `_imp` 参数改 `const SpdLoggerPtr&` 或裸指针减少原子引用计数。

#### (4) `TZ` 未设置时每 tick 2 次 `/etc/localtime` 磁盘 stat syscall（已获线上环境变量与本地 strace 双实证）
- **代码链**：`TimeUtils.hpp` 的 `getDateTime`（`:132`）与 `getCurMin`（`:177`）调的是 **`localtime`（非 `localtime_r`）**；glibc 非 `_r` 版 `localtime` 每次内部调用公开 `tzset()` 检查时区文件 mtime——**只要 `TZ` 环境变量未设，每次都会执行一次 `newfstatat(AT_FDCWD, "/etc/localtime", ...)` 系统调用**。
- **实证**：线上 Runner `/proc/<pid>/environ` 实测 **`TZ` 未设置**（`TZ_NOT_SET_IN_ENV`）；本机独立 C 程序 `strace` 实测：`TZ` 未设时 10,000 次 `localtime` 产生 **9,999 次 `/etc/localtime` stat**、单次 `getCurMin` 约 **1,419–1,561ns**；设置 `TZ=CST-8` 后 **0 次 stat**、耗时降到 **73–115ns**。对照 `localtime_r` 在 `TZ` 未设时也**全程 0 次 stat**（37–61ns，且线程安全）。
- **调用频率**：线上 `ParserEsunny.cpp:315` 每 tick 调 `getDateTime`（行情分发前）1 次；策略 `processTick:585` `isOrderSubmissionAllowed` 调 `_wallclock_hhmm`→`getCurMin` 1 次（在 `_cb_mtx` 和 `t2q` 计时内）——**每 tick 至少 2 次 `/etc/localtime` stat syscall**（云盘/overlayfs stat 延迟波动时 p99/p999 可达数 µs~数十 µs 尖峰）。另有 `TimeUtils::getLocalTimeNow()` 用 `clock_gettime(CLOCK_REALTIME)`（vDSO 无 syscall，好），但内部 `thread_local static timespec` 产生 `__tls_get_addr@plt` 调用（每拍锁内 `getLocalTimeNow` 约 6–8 次）。
- **修复**：
  - 【部署零代码】启动脚本 `start.sh` 加 **`export TZ=CST-8`**（POSIX 格式，`CST-8` 表示 UTC+8 无夏令时，与 `/etc/localtime` 的 `Asia/Shanghai` 当前时刻完全等价——部署前用 `TZ=CST-8 date` 与 `date` 对比核对；**严禁写成 `TZ=UTC+8`**，POSIX 规定符号相反，`UTC+8` 会变成西八区使墙钟偏差 16 小时）。
  - 【策略层】把 `FutuModuleAssembler.cpp:125` 的 `_wallclock_hhmm` lambda 改为用 `getLocalTimeNow()` 得 epoch 秒后调 **`localtime_r`** 栈上 `struct tm` 计算 `tm_hour*100 + tm_min`（与 `getCurMin()/100` 完全同值 HHMM），即使忘了设 `TZ` 也绝不触发 stat syscall。
  - 【框架层待授权】`TimeUtils.hpp` 全部 `localtime` 换 `localtime_r`；`getLocalTimeNow` 的 `thread_local static timespec` 改为普通栈变量（避免 `__tls_get_addr@plt`）；`ParserEsunny` 去 `StrUtil::split` 两次 vector 堆分配改指针原地扫描解析。

#### (5) 无 TTAS 自旋锁「xchg 风暴」、false sharing 与热路径多余原子 RMW
- **自旋锁实现缺陷**（`SpinLockGuard.h:18,54`）：`while (flag.test_and_set(acquire)) { _mm_pause(); }`——反汇编实测循环体就是 `pause; xchg mem,reg; test; jne pause`：**x86 `xchg` 内存操作数隐式加 `lock` 前缀**，意味着自旋等待的每一圈都在向**持锁者正在读写的同一个缓存行**发一次带锁的缓存行独占请求（RFO），而不只是先只读 `load` 等它变闲（TTAS）。在本机 1 物理核 2 超线程 VM 上，一旦 Md/Td/arb 多线程竞争 `portfolio._lock`/`tracker._lock` 且持锁者被 CFS 切走，等待者以每秒数亿次 `xchg` 猛砸同一缓存行并烧满另一个超线程，使临界区延长数倍甚至跨 ms 级调度周期。此外 `RecursiveSpinLock` 在 `.so` 内有 **116 处 `lock()`、184 处 `unlock()` 是 `call @plt`**（非内联）。
- **多处原子与锁标志挤在同一缓存行 / 热路径无谓锁指令（全部本机实测核实）**：
  - `FutuRiskMonitor.h:694-700`：`_zombie_halt_lock`、`_soft_warn_lock`、`_rate_lock` 三个 `atomic_flag` 连续声明落在同一 64B 行，且每拍频繁进出（`_soft_warn_lock` 一拍加两次）互相弹缓存行；
  - `PerformanceMonitor.h:233-253` `ThroughputStats`：`ticks_processed`@0、`quotes_placed`@8、`orders_placed`@16、`cancels_sent`@24、`fills_received`@32 **5 个高频 `lock add` 计数全挤同一 64B 行**，Md/Td 交替写跨核失效；`_current_latency_ns[5]` 同理挤一起；
  - `TradingState::tryResumeFrom` 不做 load 预退直接 `CAS`：`StrategyCoordinator.cpp:1120,1131` 稳态 `NORMAL` 下每拍调 2 次 `tryResumeFrom(TOXICITY/MARKET)` → **每拍 2 次注定失败的 `lock cmpxchg`**（本机实测这 2 次中位 27.6ns，改先 `load` 判断再 CAS 后降到 ~2–4ns，逻辑严格等价——CAS 仍保护并发竞态）；
  - `HotLogGate::hit()` 每拍在全局共享计数 `_emitted`/`_skipped` 上 `fetch_add`（`lock add`），两策略与 Md/Td 共写同一行；
  - `UftFutuMmStrategy.cpp:903` `drainTdSpiLogs` 每拍无条件 `_tdspi_logs_dropped.exchange(0, relaxed)`（`lock xchg`）——即使值一直是 0 也做原子交换，且原逻辑还可能把并发刚写的 1 覆盖清掉；应先 `load(relaxed) != 0` 才 `exchange`。
- **修复（全部策略层内部，零交易数值变化）**：
  - `SpinLockGuard.h` 的 `SpinLockGuard`/`RecursiveSpinLock` 内部 `std::atomic_flag` 改为 `std::atomic<bool>` 实现 **TTAS + 退避**（先 `load(relaxed)` 内层循环 `while(load) _mm_pause()`，再外层 `exchange/CAS`；连续失败超 64~128 次增加 `pause` 退避防 VM 抢占）；给关键锁成员与热计数加 **`alignas(64)`** 独立缓存行（注意必须写 `alignas(64) mutable ...`，不能写 `mutable alignas(64)`，后者 GCC 忽略）。改类成员布局后**必须全量重编 `.so` 与全部测试二进制**并跑 TSAN 并发测试。

#### (6) 嵌套递归锁、string map 重复查找与每拍固定堆分配（常数项大头）

- **`FutuPortfolio` 每拍加锁/解锁递归进出约 26–28 次**：因为每个公共方法都加 `_lock` 然后又调内部 `getContract()`（再加一次 `_lock`）和 `updateDailyPnL()`（再加一次自身锁 + 再调 `getContract` 第三次锁）：
  - preamble `markToMarket` 4 次 + 非 anchor `smoothUpdateHedgeRatio` 2 次；
  - `getContractSnapshot` 2 次；
  - `onTick` 4 次（内两次构造临时 `std::string` 已反汇编见两次 `strlen`）+ `setShadowFromEngine` **5 次**（`checkOvershootSignFlip` 先加锁再在 `:402` 判断 `_arb_manager==nullptr` 白加一次锁）；
  - `getAggregates` 1 + `publishPnLSnapshot` **3 次**（自身锁 + 内调两个加锁 getter）+ `checkRisk` 链 5 次 + `processQuoting` 循环 `_portfolio->getContract` 2 次（返回**锁外裸指针**再解引用读字段）。
  - 合计每拍约 **26–28 次递归锁进出 + 十几次 `_code_to_state` string 哈希**，再加 `UftStraContext` 侧 4 次 `_positions` string find。
- **`checkPreTradePositionImpl` 一拍 7 次小锁与重复哈希**：`_soft_warn_lock` 在同一拍被 `checkHardPositionRisk` 和 `computeInventoryStrategyInputs` **加两次并各做一次 `_last_soft_warn_ms[code]` string map 查找**，算的 `log_soft` 完全相同；`_zombie_halt` 为空 map 也每拍加 `_zombie_halt_lock` 做 `.count`（可维护一个原子计数器，为 0 时免锁）。
- **`LimitPricePolicy` 4 个 `unordered_set<string>` 每拍做 4 次 `.erase(code)`**（`QuotePolicyChain.h:242,274,280,290`）：代码核实这些 set **只用于日志边沿去重，从不影响 `allow_*`/`spread_mult` 赋值**——改成按合约下标的 4 个 `bool`（如 `LimitEdgeState` 小数组）即可做到**触发日志的条件与次数完全一一对应、报价字段 100% 不变**，省掉 4 次 `_Hash_bytes` 与桶指针查找。
- **每拍真堆分配（`malloc`+`free`）清单**：
  - `RiskCoordinator::checkTakerReduce` 的局部 `vector candidates.reserve(8)` **每拍 1 次 malloc**（注释却写「避免每拍堆分配」）——改成员 vector 函数头 `.clear()` 即可（需防上一拍残留候选导致重复减仓，加单测连续两拍验证）；
  - `trackOrderInternal`/`untrackOrder` 在**每笔下单登记/终结**时（重挂频率）大量用 `std::set<uint32_t>`（`_active_by_code`、`_pending_cancel_slots`）每次 insert `new` 红黑树节点、erase `delete` 节点，且 `_orders_by_code`/`_mm_*_by_code` 在最后一个 id 移除时**erase 整个 vector 释放 capacity**，下次重挂又从 0 开始 malloc 倍增 realloc（本机实测一对 `trackMMOrder+untrackOrder` 约 **0.89µs**）——改成按槽位下标的小有序 `vector<uint32_t>`（元素只有几个，保留 vector capacity 不清除内存只 `clear()`/有序插入）可大幅削减 per-order 分配；
  - 1Hz UI 快照组装每次 ≥3 次临时 vector 堆分配（`getAllContractsSnapshot` 返回拷贝 + `codes` + `tags`）——`codes` 合约列表在运行期不变可初始化一次常驻复用，快照用 `forEachContractState` 锁内直接填栈上 POD（注意 portfolio 锁内不调 quoter，quoter 字段在锁外回填防锁嵌套）。
- **portfolio 合并锁时的「逐比特等价」关键纪律（维度 5 强调，必须遵守）**：`markToMarket` 写 `last_price=mid` 并算 PnL 与随后 `onTick` 写 `last_price=last` 再算 PnL 之间，夹着 `smoothUpdateHedgeRatio` 会读 `cs->last_price`（`FutuPortfolio.cpp:422`）——所以**不能为了省一次写而删掉中间 `markToMarket` 写 mid 的步骤或颠倒顺序**。正确做法是保留全部字段写入和 `updateDailyPnL` 调用顺序完全不变，只把嵌套锁通过私有 `...Locked` 助手合并为每个公共方法只加 **1 次锁**，并用回测 golden CSV 逐字节 `cmp` 验证零差异。

#### (7) 监控窗口 `std::sort` 与 arb 桥每拍唤醒（锁内周期性尖峰与跨线程自旋互害）
- `checkThresholds`（`PerformanceMonitor.cpp:341`）先对两个窗口做 `vector` 拷贝+`std::sort` **然后**才判 `if (stats.count < 100) continue`（窗口样本不够 100 也白排白分配）；60s 边界拍 `:718` `checkThresholds` 与 `:729` `evaluateAndResetWindow` 之间没有任何新样本写入，却**把同一个窗口完整排序两遍**（本机实测 N=16,000 时两次合计 **~0.98ms**，再加 `getSummary` 字符串格式化合计可超 1.2ms，持 `_cb_mtx` 卡住 TdSpi 回报与下一拍 tick）。
  - **严守「只改 `src/WtFutuCore/` 不改测试断言」约束的等价优化**：① `checkThresholds` 前置取窗口 size 判 `<100` 直接跳过（与排序后判 count 输出严格等价）；② `calculateStats` 改用**实例复用的预分配 scratch `vector` 缓冲**（只分配一次容量不再反复 malloc/free），保留原 `std::sort` 与插值公式使 KPI 数值与 `test_futu_perf_window.cpp` 断言**逐比特不变**；③ 调整 60s 结窗与每秒检查同拍的顺序，共享同一份窗口计算结果（或在 clear 前算一次复用给随后的 `checkThresholds`）——任意一拍的 `t2q_p99` 精确值与旧代码完全相同，同时消掉一半排序与全部堆分配。（不建议直接换 `nth_element`——它不能保证分位数插值读取的相邻元素位置有序，会改变插值结果。）
- **EC arb 桥每拍尾段成本**：`ArbExecutionBridge::onTick` 在 `_cb_mtx` 内每拍 `pushTick` → **无条件 `_wait_cv.notify_one()`**（`AsyncArbitrageExecutor.cpp:121`）唤醒在 `wait_for` 中睡眠的 arb 线程（futex 唤醒 syscall）→ arb 线程醒来抢 `_pair_states_spin`/`_intent_spin` 做 `onTick`/`generateSignals`，而 MdSpi 同时还在 `_cb_mtx` 内继续做 `refreshPositionsFromPortfolio`（每拍每腿 2 层 portfolio 锁回填持仓，**即使本拍根本没成交持仓没变也全量回填**）与 `getGeneration`（为读一个计数锁一次 tracker 锁）→ **MdSpi 与刚唤醒的 arb 线程在 1 个物理核 2 超线程上直接抢非 TTAS 自旋锁与 CPU**。而配置本身信号节奏就是 `signalIntervalUs: 5000`（5ms）/ `ticksPerSignal: 5`，没必要每个行情 tick 立即唤醒一次 arb 线程。
  - **零变化部分**：`OrderRouter`/`Tracker` 的 `_generation` 改 `std::atomic<uint64_t>`（relaxed load/store）免每拍 `getGeneration` 锁；`getArbCloseDirection` 在 `_active_close_intents` 为空时走原子计数 fast-path 直接返回 0（不拿 `_intent_spin`）；`refreshPositionsFromPortfolio` 增加 `position_version` 脏门控（持仓未变化的 tick 跳过幂等回填——先验证 `updatePosition` 在值相同时无其它副作用并加幂等单测）。
  - **轻微时序变化需 A/B 部分**：`pushTick` 的 `notify_one` 只在 `_waiting`（消费者已进入等待的标志）为 true 或队列超过小批量阈值时发送（消费者 `wait_for` 本就有 ≤5ms 超时兜底绝不丢唤醒）→ 把「每拍立即拽醒」合并回配置本来的 5ms 节奏，减少 futex 唤醒与跨核锁争抢（需用 EC 跨期组合回测确认 PnL/信号变化可接受）。

#### (8) 编译/链接层面：6,442 处「模块内部调用走 PLT」与盲目开 `hidden` 的单例崩溃陷阱

- **实测数据（本地与线上同 md5 的 `libWtFutuCore.so`）**：`.dynsym` 2,827 项（已定义导出 2,576 个，其中 `futu` 命名空间仅 995 个，其余 1,581 个为静态链进来的 `spdlog`/`fmt`/`std`/`WTSTools` 符号）；`call ...@plt` **21,373 处**，其中约 **6,442 处（30%）调用的是本 `.so` 内自己定义的函数**（如 `RecursiveSpinLock::lock/unlock` 分别有 116/184 个 PLT 调用点）——每次经 PLT 间接跳 GOT 且阻碍跨函数内联。编译 flags 无 `-flto`（头注释却写用了 LTO）、无 `-march`（baseline SSE2，无 AVX2，优先级低）。
- **重要安全陷阱（若按常见模板建议盲目加 `-fvisibility=hidden` 或全局 `-fno-semantic-interposition` 会直接把线上日志搞坏）**：
  - 本模块 `.so` 把 header-only `spdlog` 和 `WTSTools` 静态链进了库内，同时可执行文件 `WtUftRunner` 也链了一份并导出 `WTSLogger::m_logLevel`（`D`）、`m_rootLogger`（`B`）等全局符号，`spdlog::details::registry::instance()::s_instance` 则是 **`STB_GNU_UNIQUE`** 类型符号；
  - 当前 `.so` 能正常写日志，**恰恰依赖全局符号抢占和 `STB_GNU_UNIQUE` 全进程唯一绑定**，让 `.so` 内静态链的 `WTSLogger` 和可执行文件共用同一个单例（`m_logLevel` 与已初始化好的 `m_rootLogger`）；
  - 若直接加全局 `-fvisibility=hidden` / `-fno-semantic-interposition`：`s_instance` 变 hidden/local 后 `.so` 内的 `spdlog::registry::instance()` 分裂成一个**全新的私有空 registry**；`WTSLogger::m_logLevel` 若绑定到 `.so` 本地副本则保持初始值 `LL_NONE`，**策略所有日志全部静默或写到另一套未初始化日志器里**！
- **安全正确的做法（策略 `CMakeLists.txt` 内，分两阶段）**：
  - **第一阶段（零浮点差异，强推）**：只加**链接期版本脚本**（`.map`），`global: createStrategyFact; deleteStrategyFact;`，`local:` 仅精确匹配 `futu` 命名空间 mangled 前缀（`_ZN4futu*`、`_ZNK4futu*`、`_ZTVN4futu*`、`_ZTIN4futu*`、`_ZTSN4futu*`），**绝不匹配 `_Z*` 全通配**（保护 `WTSLogger`/`spdlog`/`std` 绑定完全不动）→ 链接器会把指向 `STV_LOCAL` futu 函数的 PLT 调用直接 relax 成同模块 PC 相对直跳 `call`，同时消除 PLT 跳转并允许链接期优化。**编译 flags 不变，浮点指令一条不变 → 回测 CSV 可做到逐字节一致**。
  - **第二阶段（独立灰度验证）**：在确认第一阶段符号检查通过后，再评估目标级 `-flto`（跨 TU 内联可能改变 FMA 浮点合并边界带来 ULP 级差异，需回测分布容差确认而非逐字节卡死）；`-march=x86-64-v3` 必须先用 `lscpu` 确认线上宿主支持且云平台不会迁移到无 AVX2 旧宿主后才可上（收益对本策略分支/标量逻辑有限，优先级最低）。
  - 验收硬门禁：构建后 `nm -D -C` 必须满足 `createStrategyFact`/`deleteStrategyFact` 为 `T` 导出、`WTSLogger::m_logLevel` 仍为 `D` 导出、`spdlog...s_instance` 仍为 `u`（`GNU_UNIQUE`），并用真实 Runner 启动验证日志文件正常写入。

### 7.4 重挂策略与报撤比的算法层评估（少撤单比快撤单更有效）

- **已实现差量，非全撤全挂（正面）**：核实 `FutuQuoter` 按侧按档 `need` 判断，价格没变时不重挂，宽度/偏移未跨 `sticky` 带（默认 `stickyThreshold=2t`、`improveRetreatRatio=2.0`）时不撤；B+ 撤单确认前槽位不空（保守不双挂，代价是撤单 RTT + 补挂期间存在报价空窗）。
- **当前报撤链放大的三个结构性原因**：
  1. **B+ 先撤后挂把一次改价拆成两段串行 RTT**：价格跨过 sticky 当拍只发撤不发挂，新单要等撤单 ack 回来（网络 RTT + 排队 + TdSpi 抢 `_cb_mtx`）或下一拍 tick 才挂出 → 报价空窗（off-market time）拉长，急行情中空仓一侧暴露时间越长越容易逆向成交后再补撤另一侧，间接放大报撤笔数。若柜台/报价接口支持原生 replace（改单），可一笔完成改价免显式先撤。
  2. **原生双边报价接口 `stra_quote` 的「replace」未启用且有映射隐患**：`useBilateralQuote=false` 当前走两条腿普通 `ReqOrderInsert`（每次改价就是 2 腿 × 2 动作 = 4 笔报撤流控额度）。`TraderEsunny` 的报价接口 `ReqOfferInsertNew` 本带 `ReplaceId` 字段，但代码 `:1693` 写死 `DSTAR_API_REPLACE_NORMAL`（不用原生替换）；同时维度 5 核查发现 `FutuQuoter::handleBilateralQuote:259-266` 在 tracker 里 `markPendingCancel` 旧双边单时**并没有发 `ctx->stra_cancel` 撤旧**（若柜台不自动顶撤就会留旧双边单）且 `UftStraContext::stra_quote` 两腿返回同一个 localid 导致 tracker 重复开槽。**所以「打开双边报价一键减少报撤」目前不能盲目开**——必须先对照易盛协议与源码把 `stra_quote` 的 localid 映射、replace 语义和旧单撤除闭环做对，并过完整回归后才可能把 4 笔报撤压缩成 1 笔双边报价替换（潜在收益很大，但前置条件未满足）。
  3. **短命 churn 单缺少最小驻留门（可选行为调优）**：`requoteThrottleAllow` 提前占窗 + 撤成/成交事件在节流期做全套重活（见下）加剧了抖动。可在 `sideNeed` 增加非紧急偏移下的最小驻留时间（如 `age<30~50ms` 且价格偏移未超 `2.5×sticky` 紧急阈值时不追撤）——专门砍掉「刚挂几十 ms 就被噪声推 2t 撤掉」的低成交率高报撤单，但必须同步监控**交易所做市义务双边在值率/覆盖深度**与成交 PnL，确认考核达标才采用。
- **`requoteAfterFill` 入口「先重活、后节流」的锁内浪费**（策略内可做严格等价短路）：每次撤成回调（**包含所有非 MM 的 arb/closeout/hedge 撤单**，`FutuRuntimeOps.cpp:1059` 不区分单源！）都在 TdSpi 持 `_cb_mtx` 下依次执行 `isOrderSubmissionAllowed`（含 `localtime`）→ `checkRateLimits`（两次 `_rate_lock`）→ `_quoters` find → `getValidQuoteSnapshot`（加 quoter 锁扫档位）→ `_last_quote_lock` + 拷贝 `CachedQuote`，**直到 `:1746` 才做 500ms 节流判断**——大量调用在最后被节流 `return false`，前面全部白算并占用 `_cb_mtx` 阻塞 MdSpi。改法：在入口做**只读节流预检**（复用同一个 `now_wall` 与 `_last_requote_ms` 只读查询，命中节流直接 `return false`，不修改 `last`，原 `:1746` 写 `last` 的逻辑保留原位）并把 `quoter` map find 结果复用给后面少查一次；等价性已在维度 5 验证（节流窗口内原路径走到 `:1746` 必然返回 false 且不写 `last`；提前跳过的中间调用对最终报价/节流状态零影响，`checkRateLimits` 内部窗口清理由下次检查自带 prune 保证），每次可节省 TdSpi 锁内估算 **~2–10µs**（撤单风暴尾部收益最大）。

### 7.5 回测与实盘性能脱节、缺少真正的延迟回归门禁

- 回测（`useAsyncArbThread:false`、主线程同步回调、无真实 `TraderAdapter`/Esunny SDK/TCP `send`、回测 `on_trade` 只撤不挂不走实盘 `requoteAfterFill`、无 TdSpi 并发持 `_cb_mtx` 补挂）**完全测不到锁争用、futex、SDK 32KB memset 冲 L1D、`send` syscall 和自旋互害**；加上非 invariant TSC 下线上 `fc_p99=0` 而开发机 invariant TSC 下有 `fc_p99` —— **线上 KPI 和回测 KPI 连统计通道都对不上**。所以任何「回测很快」都不能作为线上延迟证据。
- 现有测试里与时间有关的门禁只有两条极宽松均值测试：`test_futu_ui_bridge` 测 `publishSnapshot` 平均 `<5µs`（不含组快照不进锁）与热参 `hasPendingParamCmds` 平均 `<50ns`（只测一个原子 bool 读）；框架自带的 `src/WtLatencyUFT` 用 dummy 策略 + 空 `orderInsert` 返回 0 的 TestTrader 测固定开销，与本策略完全无关。没有测 `checkAutoCancel` 复杂度斜率、稳态堆分配次数、锁持有 p99 的护栏。
- **建议建立的延迟回归门禁（确定性优先，避免在共享 CI 上用不稳定的墙钟阈值）**：
  1. **零墙钟确定性门禁（不 flaky）**：测试二进制用 `operator new` 计数器断言稳态无重挂路径每拍堆分配次数为 0（在完成本批优化后）；断言 `checkAutoCancel` 循环 100 万次后扫描元素数仍等于当前活跃单数（复杂度 O(活跃数) 不随时间增长）；断言 IC 连续数组化前后 3000 随机 tick 输出权重 `memcmp` 逐比特相等。
  2. **多线程延迟压测台（独立工具，输出分布报告）**：真实策略 + 可控延迟 mock `IUftStraCtx`（模拟 TCP send 耗时与异步回报）在 2~4 线程下同时灌行情洪峰与 Td 回报风暴，连续跑 500 万 tick，用 `CLOCK_MONOTONIC` 记录「投递→拿到 `_cb_mtx`」「投递→首次发撤返回」「全 `on_tick`」三段 p50/p95/p99/p99.9，与基线 JSON 对比（同机同绑核环境比较）。

### 7.6 低延迟专项 Top 10 优化清单（ROI 排序；不拆 `_cb_mtx`、不动框架 ABI、限 `src/WtFutuCore/`）

> 前 9 项均设计为**零交易行为与零数值变化**（或明确注明仅有 KPI/日志计数微口径改善）；第 10 项为低风险等价短路。所有改头文件布局项必须 Linux 原生 fs 全量重编 `.so` 并同步重编测试二进制。

| 排名 | 优化项（引用前文机制） | 行为/数值等价性 | 预期收益（估算/实测依据） | 核心验证判据 |
|---|---|---|---|---|
| **P-1** | **删除 `_active_indices_buf` 直接遍历本合约 `_active_by_code` 索引**（CORE-05） | 恢复原设计本意（修正跨合约错 mid 判 STALE bug） | 根除唯一随运行时间 O(t²) 恶化的项目，单次 `checkAutoCancel` 稳定在 **~0.2–1µs**（消除盘中数十~数百 µs 每拍拖累与长自旋锁） | 10 万次 A/B 交替调用耗时斜率=0；`test_order_slot_bplus` 全过 |
| **P-2** | **`_wallclock_hhmm` 改 `localtime_r`（+ 部署 `export TZ=CST-8`）**（§7.3-4） | 完全同值 HHMM，零行为变化 | `TZ` 未设时策略每拍立省 **~1.5µs**（`localtime_r` 本身只需 ~40ns）并消掉每拍 1 次 `/etc/localtime` stat syscall（部署 `TZ` 再省 parser 那 1 次） | `env -u TZ` 下 `strace -c -e trace=newfstatat` 稳态 0 次 `/etc/localtime` stat；100 万次与原值差为 0 |
| **P-3** | **热路径原子快路径四合一**：①`tryResumeFrom` 先 load 预退再 CAS；②`HotLogGate` 计数改 TLS 批量 flush（保留本线程 `emitted()` 读精确以兼容单测）；③`_tdspi_logs_dropped` 非 0 才 `exchange`；④zombie halt 维护原子计数为 0 免锁早退 | 零交易数值变化（HotLog 跨线程瞬时读最多差未汇总零头，KPI 打印精确汇总） | 每拍省 2 次失败 `lock cmpxchg` + 1 次 `lock xchg` + 1~2 次全局 `lock add` 及多把小锁，消除跨实例共享缓存行 RFO 互踢 | 原 `test_futu_halt_reasons`/hotlog 单测全过 |
| **P-4** | **`FutuPortfolio` 私有 `...Locked` 助手去嵌套锁（严格保持写顺序）+ `SelfTradeCalibrator` 查表复用/`getFillRetreat` 原子无锁读稳定指针 + 空窗到期跳过重扫（严格证明 `sample_size==0` 时输出恒定）+ `decayCalibration` 两遍扫描免构造 14KB RingBuffer** | **逐比特等价**（特别保留 `markToMarket` 写 mid 与 `onTick` 写 last 的中间时序不动） | portfolio 锁进出从 **26–28 次/拍降到约 10–12 次/拍**，消除重复 string hash；calibrator 每拍省 2 次哈希、红黑树 find 与空窗扫描 | 回测 `trades/funds/positions` CSV 与基线**逐字节 `cmp` 一致**；TSAN 并发测试；calibrator 新旧随机流逐字段相等 |
| **P-5** | **`ICWeightTracker`/`RollingScaleTracker` 连续环形数组化 + `segment_ics` 栈数组 + `_ic_trackers`/`_scale_trackers` 改 `std::array`** | **逐比特零数值变化**（保持 `sqrt` 表达式、逻辑下标顺序与浮点累加顺序） | 消掉每拍 19 次 map 哈希与 ~31 次 deque push/pop；把每 50 拍 **~90–157µs** 尖峰压到估算 **~15–35µs**，直接降 p98–p99 尾巴 | 新旧实现 3000 随机 tick 权重/scale `memcmp` 全等；回测订单 CSV 逐字节一致 |
| **P-6** | **`refreshQuotes` 批级一次 `orderApiMutex` + `FutuQuoter` 内层递归锁改单次加锁助手** | 同合约内部发撤顺序不变，报价数值逐比特同；同轮多笔之间不被他线程穿插（原子性更好） | 一轮重挂少 4–10 次全局 mutex 进出/futex 换手与锁内插队和每档 3–5 层递归锁重入 | 核对 `stra_*` 内无同步回调抢 `quoter._lock`（锁序无环）；多线程 mock 压测发单 p99 对比 |
| **P-7** | **先修「尺子」不改交易**：①计时全换 `CLOCK_MONOTONIC`；②增测 `_cb_mtx` 锁等待、`on_tick` 全时长（RAII 含早退）、真实「tick 进入到首笔 `stra_*` 完成」、早退原因计数，非 invariant TSC 下 `fc_p99` 输出 `n/a`，KPI 行加 `sid`；③`UnifiedOrderInfo` 增独立 `place_steady_ns/cancel_steady_ns`（不动业务 `place_time/cancel_time`），`ORDER_TO_ACK` 移到 `onOrderEvent` 首个 MM 回报记录，`CANCEL_TO_ACK`/`QUOTE_TO_FILL` 用 steady 差值 | 交易行为零变化；监控指标口径修正（原 `processTick` 段保留为 `pipeline` 口径对照，`checkThresholds` 阈值暂仍用原口径） | 第一次把真实锁等、preamble、发撤、IC 尖峰、tail 各自占比看清；消除时钟回拨 584 年溢出；ack/cancel 指标从盲飞变真实 ns 分布 | 单测验证早退计入、负差不 wrap、首 ack 只记一次；灰度跑 1 日建新基线后再定告警阈值 |
| **P-8** | **`requoteAfterFill` 只读节流预检前移 + `LimitPricePolicy` 4 个 set 改 per-code bool 位（等价日志边沿）+ `checkTakerReduce` 成员复用 vector（入口 clear）** | 零交易数值变化；`LimitEdgeState` 布尔转移与原 set insert/erase 结果一一对应，日志次数相同 | 节流期撤成回调省 TdSpi 锁内 **~2–10µs** 重活；每拍省 4 次 string hash 和 1 次 malloc/free | `test_v10_r8a` 契约全过；`LimitPrice` 随机序列新旧 QuoteState 与日志触发完全一致；连续两拍 taker 候选不残留 |
| **P-9** | **自旋锁升级 TTAS + 有界退避 + 关键自旋锁/吞吐计数独立 `alignas(64)` 缓存行** | 互斥语义等价，零交易数值变化 | 消除锁竞争时每秒数亿次 `xchg` 砸持锁缓存行的互害（超线程 VM 上尾延迟放大主因之一） | **全量重编 `.so` 与所有测试二进制**；TSAN 全量过；4 线程抢锁压测对比 p99/p999 |
| **P-10** | **窗口统计去重复 malloc 与同拍复用（保原 `std::sort` 插值公式）+ 1Hz UI 快照去临时分配 + arb close debug 边沿化 + `EXPOSURE_BREACH`/`LOSS_CRITICAL` 告警节流（首次即发）+ 双边统计文件落盘改异步投递** | ①KPI 精确值与 `test_futu_perf_window` 字串断言**不变**；②UI 快照字段完全一致；③④仅减少重复 debug/告警日志与外送频率，风控判定与动作完全不变 | 消掉每秒一次窗口 vector malloc/sort 与 60s 重复排序尖峰（同拍排序减半、分配归零）；消除 1Hz 锁内 3 次堆分配与告警风暴阻塞；去掉每 5min/节末锁内 4 个文件 IO syscall | `test_futu_perf_window`/`test_futu_ui_bridge` 全过；注入慢消费 mock 验证 EXPOUSRE/日亏风控触发次数与改前完全一致 |

**同步可做的零代码/部署项（不在上表 10 项限制内，但 ROI 最高）**：
1. `logcfg.yaml` 改 `info` 并去 `console_sink`（砍 debug 格式化、全局锁入队与双写）；`start.sh` `export TZ=CST-8`（下次重启生效）。
2. 从 `config.yaml` 移除 `share_domain` 段（下次重启不再启动 2µs 空转 `ShareManager` watcher，每秒省 12,435 次唤醒和锁内共享内存遍历空转——已验证 `_secnames` 为空、策略不调 `sync_param`，无副作用）。
3. **框架/网关/部署授权项（收益常常超过策略内微优化）**：
   - `TraderEsunny.cpp:1172` 硬编码 `SetCpuId(0, 1)` 改造：`SetCpuId` 第 2 参是**日志线程绑核号**且传非负值会**强制开启并绑核一个交易数据 `fwrite`+`fflush` 落盘线程**——应改为读配置 `cpuid`/`log_cpuid`，默认 `-1`（不绑核、不强制开交易数据日志线程，避免在超线程小机上白开一个写盘线程）；
   - **CPU0 满载线程（TID 2146932）完整反汇编定性修正**：它是 Dstar 交易 SDK 的 `TTcpClient::Run` 交易接收线程，绑在 CPU 0（`Cpus_allowed:0`），`DstarTradeImpl` 默认 `FULL_LOAD`（`run_mode=0`）使其循环跑 **`select(nfds, &rfds, NULL, NULL, {0,0})`（零超时）+ vDSO `clock_gettime`**——这完美解释了它 98.8% CPU 中 **80% 是内核态 stime（select syscall 本体）**、60 次 syscall 采样多读到 `running`（select 极快穿插用户态 FD_SET 位操作与 vDSO）、以及 **2 秒 voluntary_ctxt_switches 增量为 0**（`select({0,0})` 永不阻塞不主动让出，全部被 CFS tick 强制切换，`nonvoluntary` 330 万次）。`SetRunMode` 反汇编确认传 `NON_FULL_LOAD(-1)` 时 `select` 超时改为 **10ms**——**`select` 有数据到达会立即唤醒返回，10ms 只影响无数据时的心跳节拍，正常收单延迟不增加**，但 CPU 从 ~99% 降到接近 0（该选项属网关层 `TraderEsunny` 配置，需授权修改并压测仿真收包表现）；
   - **升配 VM 是量级跃迁的根本**：当前物理上只有 **1 个物理核（2 超线程）**，任何「忙轮询收包低延迟」设计在这种硬件上都是负优化（超线程兄弟共享 L1D/L1I/L2 和执行端口，自旋线程抢的就是行情与策略代码的 cache 和执行吞吐）。若追求低延迟：升级到 **≥2 个物理核（建议 ≥4 个物理核/8 vCPU 并核实 `Core(s) per socket>=2`）** 实例，让行情接收/策略处理、交易回报处理、后台写盘/UI 线程分到**不同物理核**（用 `lscpu -e`/`/sys/devices/system/cpu/cpu*/topology/thread_siblings_list` 核实物理核拓扑，别把两个线程绑到同一物理核的两个超线程上自以为隔离了）。

---

## 8. 跨维度根因模式：为什么修了很多轮还在反复出同类事故

把五个维度上百个具体发现抽离到代码行之上，可以看到 **5 个反复出现的结构性根因模式**。如果只修具体单点而不改这 5 个模式，同类问题还会换个文件再冒出来。

### 8.1 模式一：时间表示缺少类型/单位约束，五套时间编码在模块间裸传 `uint64_t`

| 时间编码形态 | 真实例子 | 被当成什么用了 | 引发的具体后果（对应条目） |
|---|---|---|---|
| 压缩十进制 `HHMMSSmmm`（`actiontime`） | `112959900` → `113000100`（真实差 200ms，整数差 **40,200**） | 当成线性毫秒减 `window_ms`/`gap_ms(5000)` | OFI/动量/LL/成交流推断每分钟首拍全丢帧、5s 窗口坍缩、alpha 每分钟重组跳变（CORE-11b）；CrossLeg 每分钟 stale |
| 压缩十进制 `YYYYMMDD`（`actiondate`） | `20261223` | `FutuTime.h` 当成「1970 起天数」乘 `86400000` | 主时钟变成 `1.75e15` 怪数；跨月 `20261130→20261201` 主时钟**暴涨 71 天**击穿孔冷/滑窗（CORE-11a） |
| 伪 epoch `date*86400000+ms` vs 真实 Unix epoch ms vs 当日毫秒（ms-of-day） | `1.75e15` vs `1.79e12` vs `5.3e7` | 三个都出现在 `Closeout` 和 `OrderRouter` 的同一个 `now_ms` 参数里互相相减 | `pending_cancel` 宽限期 `5.3e7 > 1.75e15` 恒 false（宽限失效）；`fail_time` tick/timer 混算下溢成 `1.84e19` 退避失效秒烧重试（CORE-11c） |
| 压缩 `HHMM` / `HHMM*100` / 滞后引擎钟 | `tc.time_hms`（`stra_get_time` 滞后上一拍）、`145800` | 判时段、判 closeout 窗口、`trigger_time` 存储；`preCheck` 用它覆盖正确墙钟 | 跨分钟无 tick 时 `preCheck` 在 11:30 闭市穿透挂单；14:58 首 tick 后断供时 closeout 不触发；`trigger_time` 混单位（CORE-11d） |
| `TimeUtils` 墙钟 `localtime`（受 `TZ` 影响） | `getCurMin` / `getDateTime` | 非 `_r` 版 `localtime` 每次触发 tzset | 线上 `TZ` 未设时每 tick ≥2 次 `/etc/localtime` stat syscall（§7.3-4） |

**治理原则**：引入极小的强类型或显式后缀命名约定——`struct WallMs { uint64_t v; }`（真实 Unix ms）、`struct SteadyMs`（单调 ms，超时退避专用）、`struct ReplayMs`（回测 replay 线性 ms）、`uint32_t msOfDay`（当日毫秒）——**超时、退避、锁重试、冷却计时只用单调时钟 `SteadyMs`**，与行情时间编码彻底隔离；所有 `HHMMSSmmm`/`YYYYMMDD` 只在入口转换一次，禁止函数签名再叫含糊的 `uint64_t now_ms`。

### 8.2 模式二：状态「标志」与物理/业务「动作」脱钩——改了内存位，就以为场内已经撤了单、平了仓

典型代码表现：
- `setQuotingPhase` 改了相位就以为停报生效，**不撤存量单**（TOXICITY 只撤当前合约、BLOCK_SIDE 不撤、EMERGENCY 不撤）；
- `cancelAll` / `stra_cancel` **发送后不管返回值**，标了 `pendingCancel` 就以为单子没了（`stra_cancel` false 也标，`onChannelReady` 盲清槽，3 次重试后永久放弃，`on_cancel_reject` 不接，重试在 break/halt/closeout 早退时被跳过）；
- `CloseoutExecutor` 把「组合 `net_delta==0`」当作「仓已平完」（CORE-02），用只按账户可平缓存拆分的净额接口去发「平仓」导致反向开新仓；
- `haltTrading`/`forceFlatAll` 调一次 `forceFlatAll` 就以为「不可逆强平完成」，一次没平成的腿再也不补（CORE-12）。

**治理原则**：用**「目标状态 vs 物理确认状态」的不变量收敛（reconciliation loop）**代替「命令式一次性赋值」：每个风控目标（停报 / 合约清零 / 组合无挂单）由一个持续评估的幂等 reconciler 维护，每轮核对**交易所/回调确认的活跃单与成交后持仓**去补齐差额，命令失败或拒单只是触发下一轮延迟收敛的输入，而不是改变「已完成」布尔位的依据。

### 8.3 模式三：本地账本自证闭环 + 尺子失明 + 回测假安全，导致事故不能被自动发现

1. **UI「三方一致」是同一个数字的三份拷贝**：策略 `position`、引擎 `shadow_net` 都由 `stra_get_local_position` 写入，`pos_bod` 又由 `cs.position` 重锚赋值（`FutuPortfolio.cpp:202`）——本地账与本地账比**永远相等**，跟柜台物理持仓毫无关系。
2. **`POSITION-DRIFT` 在源码中根本不存在**：全 `src/` C++ grep `POSITION-DRIFT` **0 命中**。但复盘设计文档（`FUTU_HOTPARAM_REDESIGN_2026-12-23.md:366,372`）却写「`POSITION-DRIFT` 对比引擎影子仓因同源未触发」「恢复后 0 条 `POSITION-DRIFT`」——**这个表述是错误的（把不存在的告警当成了事故防线来解释）**，必须更正。将来如果实现 `POSITION-DRIFT`，数据源也**不能**用 `stra_get_local_position`/`shadow_net`，必须用停机/独立通道查询到的**柜台真实物理持仓快照**。
3. **关键外送告警无人接收**（CORE-09）+ **watchdog 只看全局心跳**（MA 报价掩盖 EC 停报，CORE-09/10）→ 系统出现大面积停报/残仓时，页面上没有红色告警。
4. **尺子只量顺风段**（`t2q` 漏锁等、漏首尾、早退不采样，§7.1）→ 明明 EC 在死循环、`_active_indices_buf` 在膨胀，旧的单点读数还能被解释成「正常基线 600µs」。
5. **回测的 FAK 变 GFD、日亏恒 0、拒单阈值不触发**（CORE-14）→ 上线前跑「全部通过」的回测，根本测不出真实世界的平仓与风控问题。所以这类事故必然只能拿到实盘去交学费。

**治理原则**：① 文档与 UI 必须明确区分「本地账自洽」与「柜台账实相符」，删掉「三方一致=对账成功」的心理暗示；② 所有跨重启/清场对账只信**停机状态下独立柜台会话查询的持仓与挂单**；③ 告警与对账必须在页面上可见且持久化；④ 尺子先改准，再谈延迟达标；⑤ 回测 `UftMocker` 先把 FAK 与 profit 补真再拿它做风控验收。

### 8.4 模式四：补丁叠补丁的「平行实现与双轨残留」——修了一个副本，另一个副本还在跑

反复出现的具体形态：
- 三套 `readBool/readUInt32`（修了 `FutuConfig` 支持 `1` 为 true，另两处没修）；
- 两套 `resolveQuotingParams` 优先级纯函数（生产走 `effectivePcSpread`，测试测的是死函数 `resolveQuotingParams`）；
- 两套下单栈与频控（MM 走 `FutuQuoter→ctx` 绕开 `OrderRouter`，非 MM 走 Router）与两套撤单重试（tracker 管 MM、Router 管非 MM，两套都被 `preCheck` 早退卡死）；
- 两个 `RiskLiquidator` 实例；两套 closeout 状态机（RM 6 态 + Executor 内部 8 态死分支）+ 7 套交易/停报状态；
- `friend` + `auto&` 别名把私有字段散在 4 个文件改（`FutuRuntimeOps` 直写 `TS/RM/quoter`，绕过 `RiskCoordinator` 单一状态机入口）；多个恢复路径有的调 `RiskResume::apply`、有的手写半套恢复；
- 文档「加横幅不改旧正文」（`CONFIG.md` 顶部写已删 yaml，下面继续教人删 yaml 键等自动回落）；
- **远端热修不入仓 → 下次仓库脚本同步反向覆盖回潮**（`channel_watchdog.sh` 的 `initialization failed` 修复 12-09 在线上改了但没 `git commit`，12-22 `sync_ops_scripts.sh --apply` 直接把它冲掉，到本次审计时线上依然是缺失版——**实测坐实**）。

**治理原则**：① 每一次远端线上修改**必须同步落仓并走 `sync_ops_scripts.sh`**，同步脚本加「仓库版必须包含关键模式」自检防回冲；② 同一个逻辑只允许一个函数实现，测试只能调生产入口（删测试专用平行实现）；③ 状态修改收口到单一状态机 API（哪怕在 `_cb_mtx` 下串行，也必须走同一入口保证副作用完整配对）。

### 8.5 模式五：对框架/柜台契约的「想当然假设」未用集成测试固化

| 代码/文档里的假设 | 实测代码真值 | 后果 |
|---|---|---|
| `on_entrust` 柜台确认后异步回调 `bSuccess=true`（`FutuQuoter.h:218` 注释） | UFT `TraderAdapter` 只在拒单 `:1596` 调 `on_entrust(..., false)`，成功走 `on_order`；回测 mocker 恰好发 `true` | `_order_error_count` 只能靠成交清零，`ORDER_TO_ACK` 实盘 0 样本；CORE-03 |
| 拒单只回调 `on_entrust(false)`，无 `on_order` 终态（`finalizeOrder` 注释） | 易盛 `FAIL` 除 `on_entrust(false)` 外还 `pushOrder=true` 发 `on_order(isCanceled=true, leftQty=未成交量)` | 拒单被 `recordCancel` 计撤单、触发 `requoteAfterFill` 补挂自激（CORE-03） |
| `stra_buy/sell` 失败返回 `0`（或返回非空即成功） | 同步 `orderInsert<0` 返回 `UINT_MAX` 且 0 回调；异步拒单返回正常 localid | `UINT_MAX` 入槽卡死档位与 tracker 索引连坐（CORE-08） |
| 「在 CLOSEOUT 相位用净额 `stra_buy/sell` 不会开新仓」（`CloseoutExecutor.cpp:556` 注释） | `bForceClose=false`，`actpolicy` `[close,open]` 超可平部分转 `AT_Open` 开仓 | 14:58 实盘当场开出 1 手新空/新多（CORE-02） |
| 「`tick->volume()` 是每拍成交量，各 Parser 都会填」 | `ParserCTP` 12-04 补了差分，`ParserEsunny` 只填 `total_volume` → `volume()` 恒 0 | VPIN 全死且稀释综合分，`vpinThreshold` 死旋钮（CORE-06） |
| `tick->actiontime()` / `actiondate()` 可直接当 ms / epoch days | `actiontime` 是 `HHMMSSmmm`，`actiondate` 是 `YYYYMMDD` | 信号每分钟跳变、主时钟跨月暴涨（CORE-11） |
| `config.yaml` 合约码「两段或三段均可，框架自动归一化」（`config.yaml:73`） | 框架无统一归一化，三段 `getContract` 返回 null 后解引用崩、裸码 `npos` 越界写 | 照注释/本地样例写配置即崩（D1-02） |
| 回测 `UftMocker` 按 `flag` 执行 FAK 且日亏盈亏正常统计 | `flag` 完全不读，profit 接口未实现，回测 `_pos_restore_pending` 永不 reset | 回测 FAK 变 GFD、日亏恒 0（CORE-14） |
| 「已实现的 `position-DRIFT` 告警在对比影子仓」（复盘文档） | 源码 0 实现 | 误判防线存在而放松运维对账警惕（§8.3） |

**治理原则**：每个关键跨框架契约必须有一个**「真实 `TraderAdapter`（底层 mock `ITraderApi`）→ 真实 `UftStraContext` → 真实策略回调」的集成测试**回放真实事件序列（本表每一行都写成 1 个测试用例），替代当前各自用理想化 Mock 自说自话的测试。这比再堆 20 个容器原语单测有用得多。

---

## 9. 优化路线图与分批实施计划

> **实施纪律**：所有代码修改须严格按 `src/WtFutuCore/AGENTS.md` §1 流程——先确认方案并把计划写入 `AGENTS.md` 经您批准后再动手。下表按「风险最小/收益最大/解除当前事故源优先」排序，每批独立提交、独立验证，不把「零数值变化性能优化」和「改变风控/策略行为的修复」混在一个包里上线，避免 A/B 归因不清。

### 批次 0：今晚 20:40 前（或下一次 cron 重启前）的纯运维止血 —— 0 C++ 代码改动

目标：在不改代码、不擅自平掉你不希望平的持仓、**不取消 20:40 cron（否则 MA 夜盘锁死不报价）** 的前提下，把今晚重启风险压到最低。

| 步骤 | 动作 | 前置授权与注意 |
|---|---|---|
| 0.1 | **不改 crontab，不动 20:40 定时重启本身** | 原因：CORE-02 白盘 `COMPLETED` 终态依赖进程重启解锁 MA 夜盘；停掉 20:40 cron 会让 MA 今晚 21:00–23:00 全程不做市 |
| 0.2 | 在 **20:15–20:25 窗口**（远离 20:40 cron 撞车）只读/停机核对场内与持仓 | 先只读查 FutuConsole 桥状态与日志；如需清场，必须停 Runner 后用 `esunny_cleanup --mode check` 查柜台工作单与真实净仓（Runner 运行时严禁跑任何 `esunny_cleanup` 模式，会互踢交易会话） |
| 0.3 | 在停机状态下将场内所有 GFD 挂单撤到 0，并二次只读 `check` 确认挂单=0；**将柜台真实净仓与本地 `position.membin` 净仓逐合约比对** | 若不一致：需要你拍板是「平柜台仓到与本地一致（或 0）」还是「归档本地旧 membin 重锚对齐柜台」——当前本地为 MA701 -1/MA705 +1/EC2701 +1/EC2612 -1（均 ±1 手跨期小残腿）。若你希望夜盘干净做市，建议经授权把 MA701/MA705 平至 0（需用独立清场工具 FAK，不能靠 Runner 自己的 closeout）；EC 两对跨期残腿是否保留请你明确指定 |
| 0.4 | **把方案 C 的配置优化在停机窗口落盘，让 20:40 cron 一次重启自然加载**：① `logcfg.yaml` 备份后 `root` 与分节 `level` 改 `info`、去掉 root 的 `console_sink`；② `start.sh` 加 `export TZ=CST-8`（先用 `TZ=CST-8 date` 核对）；③ `config.yaml` 移除顶层 `share_domain` 段（备份原文件） | 这三项纯配置在停机时写入，不额外增加重启次数；20:40 cron 启动后即是干净盘口+干净 membin+干净配置。然后让 20:40 cron 正常执行重启，21:00 开盘后核对报价与 `position/shadow` |
| 0.5（可选，在线即时、无需重启，可先单独做） | EC `base_qty` 通过热参 dry-run 后调小到 `1` 或 `2`（当前 10） | 走 UI/CLI 受控热参链（你批后我执行并盯 `20018` 与 `ERROR-PAUSED` 变化），不需要等重启就能验证 EC 拒单死循环是否缓解；即使现在做，重启后静态快照只保存 `fixed` 覆盖键，注意热写 `base_qty` 会把它加入 `fixed` 持久化（符合预期，如需恢复静态 `10` 再 `reset_to_base`） |

### 批次 1：策略层 P0 急救包（纯 `src/WtFutuCore/` + 策略自身单测逻辑；不改框架 ABI、不动其它目录）

目标：根治运行中每天自产残留单、收盘反手开新仓/锁死相位、EC 错误循环自激、`_active_indices_buf` O(t²)、撤单托管停摆与 `UINT_MAX` 卡死。**建议 2~3 个独立小批上线，每批过 TestUnits + `_ec_5d` 配对 A/B（注意 CORE-14 回测 FAK/日亏失真：A/B 只用笔数/健康度统计带做烟雾检查，不把回测当 closeout 真实精度证明，closeout 主要靠新增确定性状态机单测验证）。**

| 子批 | 内容（精确到文件与函数） | 对应核心项 | 行为变化说明与验证 |
|---|---|---|---|
| **1A（休市与撤单安全）** | ①`requoteAfterFill` 加 `_section_break_active`/`inSectionBreak`（墙钟秒）/closeout 门 + quoter 补挂总开关；②`onOrderEvent` 只对 MM 单且非策略主动撤触发补挂；③`processSectionBreak` 活跃期幂等补撤 + `preCheck` 删除 `:1012` 滞后非严格覆盖（统一用 `isOrderSubmissionAllowed` 或当前 tick `actiontime` 墙钟核对）；④撤单维护步 `processCancelMaintenance` 提到 `processTick` 所有早退之前（超时重撤、router 重发、zombie 存活释放不被 break/halt/closeout 冻结，休市期按低频退避）；⑤覆写 `on_cancel_reject`（入口 `_cb_mtx` 加锁，按 `WTSCancelRejectType` 幂等处理 `REJECTED_LIVE` 清 pending 并退避重撤）；⑥`escalateStaleCancels` 检查 `stra_cancel` bool、`max_retries` 后降频守护不放弃；`onChannelReady` 不因 `stra_cancel` false 清槽；`FutuQuoter::reconcileSlotsWithTracker` 收敛 tracker-miss 槽位 | CORE-01、CORE-07 | 改变风控/休市单行为（朝安全方向），不再自产跨休市单。验证：时间窗 Mock 单测（11:29:51 break 后注入撤终态/成交断言 0 新单、halt 中撤单超期仍重发、`REJECTED_LIVE` 恢复重撤、tracker-miss 槽位收敛可重挂）+ 全量 TestUnits |
| **1B（Closeout 逐合约真平与状态复位）** | ①新增逐合约平仓执行模式（`flattenPosition=true` 对应逐腿平到目标仓 0，按合约独立 inflight/轮次/价格快照，显式 `submitExitLong/Short` 只平不开），原 anchor-delta 保留为显式命名开关默认关；②统一 closeout 内部时钟为单调 `steady_clock` ms（`fail_time`/退避/内部超时），`OrderRouter::getActiveCountBySource` 宽限比较用内部 `_now_ms`；③给 closeout 执行加 `is_trading_session` 门（非交易时段不发单），给 inflight 加超时保险，拒单 `onEntrust(false)` 通知 closeout 走失败重试预算；④`forceFlat` defer 与撤单豁免条件改用「活跃平仓态」不含 `COMPLETED/FAILED`；⑤白盘 `day_closeout_done` 与 `phase` 解耦，在下一交易 section 入口自动 `resetCloseout` + 无 halt 时 `exitToQuoting`（MA 21:00 自动恢复，夜盘 closeout 后按下一交易日白盘 section 恢复，23:00 后绝不恢复挂新单）；⑥修复 `onOrderEvent` 主动撤误判零成交拒单（含 pending 查询）与非交易时段残仓终态告警（加 `closeout_failed_final` 显式字段/状态）；⑦盘口 `bid1/ask1` 异常偏离守卫 + closeout 对 `last_price`/mid 的最大滑点保护（杜绝 3131 深砸价） | CORE-02、CORE-11c/d、§6.5 | **closeout 行为显著修正**（从此是真的收盘平仓、不再每天开反向仓过夜、不再依赖 20:40 cron 解锁夜盘）。验证：三组多腿持仓单测断言只对原持仓合约反向平仓、不超平、全腿为 0 才 COMPLETED；tick 与 timer 交替模拟断供断言重试间隔 `>=retryIntervalMs` 且在非交易时段 0 发单；模拟无重启推进到 21:00 断言 phase 自动恢复 `QUOTING` |
| **1C（拒单/错误计数/哨兵清理链）** | ①`onEntrust` 清理（quoter 死 id、`finalizeOrder`、arb tag）放在 `RISK_HALTED` 早退之前无条件执行；②有界 FIFO `_recent_reject_ids` 识别 `on_entrust(false)` 后的伴生 `on_order(isCanceled=true)`，跳过 `recordCancel`/`CANCEL_TO_ACK`/`requoteAfterFill`/重复 arb 腿回调；③进 ERROR 加闩锁（已在 ERROR 不重刷 `_quoting_paused_since`）+ 独立 `_error_pause_streak` 退避 + 试探期限幅/探测配额（恢复失败仍走完整退避，不 count=1001 连撞）；④统一 `isValidLocalId` 排除 `0` 与 `UINT_MAX`（Quoter/Router/ArbBridge/Liquidator/Tracker 查重）；⑤`onEntrust` 死分支 `ORDER_TO_ACK` 移到 `onOrderEvent` 首个 MM 回报（与批次 2 尺子优化合并或先注释对齐） | CORE-03、CORE-08 | 修复错误计数与补挂自激（仍不解析任何错误码）。验证：模拟 `FAIL` 双回调序列断言 1 次错误 0 次撤单计数 0 次补挂；连续 1050 次拒单断言 `_quoting_paused_since` 只写 1 次；`UINT_MAX` 注入不卡槽不升 zombie；`RISK_HALTED` 拒单不卡 closeout inflight |
| **1D（`_active_indices_buf` 与生命周期安全）** | ①`checkAutoCancel` 删除 `_active_indices_buf` 直扫 `_active_by_code`（CORE-05 立即修，不等大批次）；②`~UftFutuMmStrategy` 与成员声明顺序修复（§4.4 方案：先停 arb、再 join timer、再停桥、最后 `_cb_mtx` 内设 `_shutting_down` 并让所有回调入口早退；`onSessionEnd` 不在锁内 join 线程） | CORE-05、§4.4 P0 生命周期 | `checkAutoCancel` 恢复原语义（修正跨合约 STALE 误撤 bug）；析构纯安全加固正常热路径仅多一次原子 bool 读。验证：并发 `delete` 策略与回调压测（TSAN/ASAN）+ 连续启停压测无崩溃 |
| **1E（热参安全门）** | ①`min/max_spread_mult` bounds ≥0.1 + 最小全宽交叉门 + `SpreadOptimizer` 交叉兜底拉开与 `processQuoting` 消费 `pause_quoting`；②`allow_risk` 按 risk 键值变化拦截 `restore_state`（及非基线 reset/undo 需确认）；③`initLiveParams` 恢复快照前查 `allow_risk` 与硬交叉门（不过则拒快照回基线/`.bak`）；④`base_qty` 限整手 ≥1 与义务量取整一致；⑤`flush` 补 `portfolio_max_delta` 进 `GLFTParams` 并回读验证；⑥取消 `contract_max_delta` 抹平 per-contract 默认；⑦同值 `changed` 与 UI 确认一致（C++ diff 纳入 `overridden`） | CORE-13 | 修正参数校验与分母口径。验证：病态 `min=max=0`/`min>max`/`base_qty=0.5`/`allow_risk=false` 快照全拒绝；热改 `max_delta` 后 `spread_opt` 分母同步；两合约不同 `maxDelta` 启动不被抹平 |

### 批次 2：策略层低延迟与测量尺子专项（§7.6 Top 10，零数值变化包，与批次 1 分开部署）

- 拆成 **2A（常数与复杂度无风险先行）**：P-1（已并入 1D）之外的 P-2（`localtime_r`）、P-3（原子快路径）、P-4（portfolio/calibrator 锁内助手）、P-5（IC/Scale 连续数组化，`memcmp` 逐比特验证）。
- 拆成 **2B（锁原语与发送批锁，需并发压测验证）**：P-6（批级 `orderApiMutex` + quoter 内层锁去嵌套）、P-8（requote 短路 + LimitPrice bool + taker vector 复用）、P-9（TTAS 自旋锁 + cacheline 对齐）。
- 拆成 **2C（尺子与可观测性）**：P-7（单调时钟、锁等/全 on_tick/首单真实延迟、ACK steady 指标、KPI 加 `sid`）+ P-10（窗口统计复用去重、UI 快照去分配、告警节流、双边统计落盘异步化）。
- **验证硬门禁**：每小批回测 `trades/funds/positions` CSV 与基线逐字节一致（P-6 仅发撤批内穿插差异在无多线程并发回测中恒等）；测试重载 `new` 断言稳态分配减少/为 0；压测 500 万 tick 比较 `checkAutoCancel` 耗时斜率、锁等待 p99 与 `on_tick` 全段 p99。配套部署 `logcfg` info 与 `TZ` 后，上线观察 1~2 个交易日建立**修正后尺子**的真实基线（预期原口径 `pipeline_p99` 与端到端 tick-to-wire 差异会显著拉开再收窄，届时再定新延迟阈值，不要拿旧阈值硬套新尺子）。

### 批次 3：信号、时间域与策略模型行为修复（行为会变，必须逐项单独裁定 + 配对回测 A/B + 灰度）

| 项 | 内容 | 风险与验证策略 |
|---|---|---|
| **3A 时间线性化** | ①`FutuTime.h` 将 `YYYYMMDD` 正确转公历连续天数（纯整数算法无 `mktime` 时区漂移），修复伪 epoch 跨月跳变；②`HHMMSSmmm` 在信号链（OrderBookStateTracker/TradeFlow/TickInferer/OFI/LeadLag）与 `CrossLegContext` 入口统一转线性毫秒 | 修复后不再每分钟丢 OFI/清窗，**alpha 均值与波动特性会变**（去掉每分钟人造跳变），需用连续含多分钟的样本做 `_ec_5d` 配对 A/B，对比成交笔数、覆盖率和 PnL 统计带；用真实 `HHMMSSmmm` 构造单测 |
| **3B VPIN/毒性决策** | 先在策略层用 `totalvolume` 差分兼容 `volume=0`（或授权框架补 `ParserEsunny` `volume`）并修 `!vpin_ready` 权重稀释；**先开观测模式跑 1~2 日看真实 VPIN/score 分布** | 若观测后你决定重新启用毒性保护：按实盘分布校准 `vpinThreshold`/`adverseThreshold` 后灰度开启；若决定维持关闭：显式 `toxicityDetector.enabled=false` 并裁掉无用的 `SelfTradeCalibrator` 毒性重扫，省 CPU 且消除死配置误导 |
| **3C 自成交校准/retreat 与相位门** | ①`SelfTradeCalibrator` per-code `tick_size`（修 EC retreat 6 tick 为 3 tick）；②毒性相位先更新后读（修首 tick 滞后）与 `MARKET` per-code 聚合/按合约停报语义（你选定范围）+ 停报状态统一撤存量单不变量；③信号 `reset` 清 IC pending 与 OFI 跨午休旧值、LeadLag 超龄门；④`cold_start` 独立阈值、`ColdStartPolicy` 只拉宽不改中心；⑤`SideFillBreaker` 手数口径与频控统一修复（`ORDER_RATE` 不可达、环容量、记录发出请求速率、WARN case） | 每一项都改变报价或风控触发序列，建议拆 2~3 个独立 A/B 批次，禁止一把梭全部合并导致无法归因。每批用订单/成交/最大回撤/`bilateral` 在值率多维对照（不只看期末 PnL） |
| **3D 强平/减仓收敛与账实基准** | ①`RiskLiquidator` 只平接口 + IRREVERSIBLE 持续强平收敛跟踪（未平腿反复补平直到清零）；②ARB EMERGENCY 走 `_cb_mtx` 命令队列完整撤单/停 executor/（H1c 允许时）强平，REVERSIBLE 恢复绑定触发源消除条件与 arb 状态一致；③`pos_bod` 每交易日只重锚一次 + `{tdate, BOD, day_cashflow, peak_pnl}` 持久化防同日盘中重启洗亏；④`shadow_stale` 不可单笔成交即清除、`exposure` 无 last 价回退 mid 并告警 | `preclose=0` 下部分路径被 H1c 挡着平时看不到差异，单测必须覆盖「模拟 `preclose>0` 通道」验证强平分支真的按预期工作（不能依赖线上仿真恰好 `preclose=0` 兜底） |

### 批次 4：运维脚本、配置、告警闭环、构建部署与文档治理（非框架 C++，需对应目录修改授权）

1. **值守与看门狗脚本**（修 CORE-10 全部子项：`wt_restart.sh` 精确 PID、15s 轮询等待、改读 `Runner_*.log` 登录/初始化日志并含 `initialization failed/FAILED_FINAL`、失败告警 POST `/wd/alert`；`channel_watchdog.sh` 补 `initialization failed` 并加 `sync_ops_scripts` 防回冲断言、修周末周六休周日开时段、settlement 探针适配 Esunny 且不被全局 `in_session` 豁免、单合约/单策略停报监控；**重启前置只读对账硬闸**：在脚本层落实「场内挂单=0 且柜台净仓==membin 净仓才启动」，不触碰策略运行时本地账裁定，`run_cleanup.sh --restart` 直通组合加同样门禁）。
2. **对账与 CSV 数据链**：`reconcile_journals.py` 改按 `active:true` 策略逐个对账、兼容 `trader_esunny` 日志格式、异常推 `/wd/alert`；`trades.csv` 定单一写者消除 `convert_trades.py` 与 `MonitorBridge` lost-update 双写；修 `convert_trades.py` 平仓方向多取反（`0=多,1=空` 统一写 LONG/SHORT）与 `MonitorBridge` 12 位错时间改 14 位统一格式；清理 crontab 多余无参转 `ao` 任务。修 `reconcile` 退出码 2 接入告警。
3. **告警上屏与持久化**：
   - C++ 侧（在 `src/WtFutuCore/` 内，推荐首选）把 `FutuRiskMonitor::broadcastAlert/broadcastRiskAlert` 桥接进 `_ui_bridge.pushEvent("risk_alert", ...)` 携带 `sid` 与原因文本（补节流），并让快照携带 `closeout_failed_final` 字段，前端告警面板与实时监控卡展示这些策略主动告警；前端告警面板合并显示桥 `risk_alert` 事件与 `/wd/alert` 巡检告警。
   - Python 侧（需授权 `ui/`）：`watchdog_alerts` 写 jsonl 持久化 + 启动回放；`/wd/alert` 增加 `source/project` 字段，阻止期权 `wt_update_contracts.sh` 失败告警串进期货面板；评估公网 HTTPS 或加密隧道替代裸 HTTP。
4. **CLI/UI 运维后备健壮性**（`scripts/deployment/hotparam_cli.py` 需授权；C++ 在 `src/WtFutuCore`）：
   - CLI 支持读取 `params.hotparam.stateDir` 下的 `ui_bridges.json` 解析 `port=0` 实际端口；按 `hello.auth_required` 决定是否发 `auth`（免密桥不再被环境 token 卡死）；单传 `--port` 时反查 sid 核对；`rollback` 读 `stateDir`；统一标签消歧逻辑。
   - C++/middleware：给 `FutuUiBridge::Client` 加 `want_market_data` 标志让 writer 只收 `param_state`/`param_ack`；尊重 `hello.auth_required` 不冗余 `auth`/`get_params`；writer 支持按策略 config 的 `controlToken`；修 `_channel_ready=false` 快照冻结与 `md_age_ms` 冻结两个 bug；`drain` 先推新 state 再发 ack；正式命令加 `ref_version` CAS 防跨页面/CLI 并发误改；writer 订阅声明与握手幂等。
5. **构建/ABI 与脚本防呆**：
   - 新建权威 `scripts/deployment/build_futu_release.sh`：Linux 原生 fs 构建、显式钉 `FUTU_FRAMEWORK_REF`、只产 5 件套不可分版本包 + `manifest.json`（commit、flags、sha256、`sizeof` 与 vtable 槽校验），输出 `build_manifest` 并校验与 `/proc/<pid>/maps` 实际加载文件一致；
   - 修 `esunny_cleanup/build.sh` 预检（去掉错误的 `nm -D quoteInsertRfq` 判断，改核对插件 `OnRtnEnquiry` 反汇编是否调用 `0x90` vtable 槽与工具 `ITraderSpi` 槽位匹配，或直接从运行插件同 git ref 取头编译）；
   - `deploy-futu.sh` **立即删除明文密码**并改 ssh 密钥/`SSHPASS` 环境变量、标注仅限旧布局或归档禁用；`manage_linux.sh` 标废弃防误用；清理本地 `dist/WtRunnerFutu/` 下残留的 `hotparams.yaml`、旧 `runMonSvr.py`/`DEPLOY.md`（防止有人照它在 8080 启 MonSvr 撞车）与危险的 `rebuild_release.sh`；`start.sh` 防 `uft/` 下旧 `libWtUftCore.so` 遮蔽；`CMakeLists` 补 `CONFIGURE_DEPENDS`、清理构建机 RUNPATH、修正注释。
   - **安全必做**：`deploy-futu.sh` 中的服务器密码已进入 git 历史与 GitHub，**必须轮换生产服务器密码或关闭 SSH 密码登录只留密钥认证**（这步由你在服务器侧决定执行方式，我可以协助改配置但不擅自动 `sshd` 或改密码）。
6. **UI 守护与部署脚本修默认值**：`futu_ui_guard.sh`、`start_ui.sh`、`main.py` 默认端口统一 `0.0.0.0:8080`（去 `8003` fallback 陷阱与 `WTFUTU_UI_PORT` 不一致变量）；`start_ui.sh restart` 按监听端口反查真实 PID 停旧进程并验证新 PID 与 `/api` 健康，端口被非本 UI 进程占用时报错退出非零，杜绝 `deploy_ui.sh` 假成功；`monitor.enabled` 在无 `stradata` 消费者确认后可关（省 writer 线程与旧 CSV 写）。
7. **测试工程治理**（需授权 `src/TestUnits`）：拆 `TestUnits` 的 `WtCore` 与 `WtUftCore` 混链（`TestUnits` 只链 UFT 体系，CI `nm` 断言无 `TraderAdapter` 强符号抢占）；把直接驱动 `WtCore` 的测试独立成 `TestUnitsCore`；删恒真假测试（改调生产纯函数）与 `/tmp/opencode` 硬编码路径；补 `OrderRouter`、`CloseoutExecutor`、`FutuRuntimeOps` 以及「真实 `TraderAdapter+UftStraContext+策略`」契约集成测试（覆盖本报告 §8.5 契约真值表）；`main.cpp` 去非 TTY `getchar`；gtest 拆独立 target 后让 `WT_FUTU_WARN` 默认 ON；`test_allday` 标注为已知框架 bug 待授权修，不再标「环境性」。
8. **文档彻底重写与纠偏**：
   - 重写 `CONFIG.md` §4 全文及 `:9,13,38,57,126-130,287-308,479-486,520-528,558-601,681,692-702` 所有 `hotparams.yaml` watcher/`syncFromFile`/`HOTPARAM-DRIFT` 指引为真实 live 热参语义（强调「改 yaml 不会撤掉 JSON 快照 `fixed` 覆盖，撤覆盖必须走 UI/CLI `reset_to_base`」）；
   - 修 `README.md:184,188-189`、`FUTU_OPS_MANUAL.md:78,241,430,471` 的 MonSvr/`:8003`/watcher 残留；`TODO.md` 清理 MonSvr 与已完成僵尸待办；`test_hotparam_api.py` docstring、C++ 旧注释同步；
   - **立即修正事实性错误文档**：`FUTU_HOTPARAM_REDESIGN_2026-12-23.md:366,372` 删除不存在的 `POSITION-DRIFT` 防线表述，明确「当前无柜台对账告警；UI 的 `position/shadow_net/pos_bod` 均派生自同一本地账，三者相等不代表账实相符；唯有停机后独立查柜台持仓对比 membin 才是账实核对」；同步 `README.md` 与运维手册相关段落；把 `AGENTS.md`「已知外部限制」更新补入本报告新发现的框架外部项（`UftStraContext` 无锁前置段、`UftStrategy` 中间插槽、`SignalHook`、`fmtlib` 无界写、`UftMocker` 失真、`TestUnits` ODR 说明等——仅在您确认文档修改后统一写入）。

### 批次 5：框架与网关层待授权优化池（明确 ABI 分级：A 级「只改 `.cpp` 函数体不改类布局」仍需整包重编验证；B 级「改公共头/vtable/成员」必须与 `WtUftRunner` 整包 5 件套同树全量重编发布）

> 依据 AGENTS「源码修改仅限 `src/WtFutuCore/`，框架修改须授权」原则，以下全部**不擅自执行**。按对线上安全与低延迟的收益排序供你勾选授权：

| 优先级 | 框架项与位置 | ABI 分级与核心改法 | 预期收益 |
|---|---|---|---|
| **F-1（最高，防假死）** | `src/WTSUtils/SignalHook.hpp` 与 `WtUftRunner` 信号处理 | **B（公共头，须整包重编）**：改 `sigaction` 仅注册 `SIGSEGV/SIGBUS/SIGABRT/SIGFPE/SIGILL`，删掉 `1..NSIG` 全信号注册；handler 内只做 async-signal-safe 的 `write`/`backtrace_symbols_fd`（绝不调带锁 `WTSLogger`），随后恢复 `SIG_DFL` 并 `raise(sig)`（或 `_exit(128+sig)`），绝不返回 faulting PC | 进程一旦内存崩溃**秒级确定性退出并保留 core 转储**，看门狗靠「进程不存在」立刻发现（而不是假死刷屏、冻结日志、场内挂单裸奔数小时）；注意看门狗在进程死亡时**只告警不盲目无对账重启**（配合批次 4 重启对账硬闸） |
| **F-2（资金安全底层 UB）** | `src/WtUftCore/UftStraContext.cpp` 内部状态并发保护 | **A（只改 `.cpp`，可用文件级静态锁或同步重编保持 `sizeof` 不变）**：给 `_order_ids`/`_order_codes` 加一把专用小锁保护所有 find/insert/erase（锁内只操作容器，绝不调 `_strategy`/`_trader` 防死锁）；消除先 `_trader->buy` 后 `registerOrder` 窗口（在 `localid` 生成后调 SDK 前预登记，同步失败注销，需配合 `TraderAdapter` 内部钩子或回调）；`on_tick` 遍历 `_details` 与 TD `on_trade` `emplace_back` 同用 `_pos_blk._mutex`（或锁内快拷指针再锁外算）；`stra_get_local_position` 与 `load_local_data` 对 `_positions` 加同一把锁 | 消除 `_order_ids` rehash 并发读 UB、`_details` 扩容悬垂堆破坏、子单先发未登被 `is_my_order` 静默漏单——这是策略 `_cb_mtx` 外最大的数据竞争源头。验证：TSAN 并发百万次下单+即时回报 0 race、0 漏单 |
| **F-3（拒单与撤单状态契约）** | `src/WtUftCore/TraderAdapter.cpp` 与 `src/TraderEsunny/` | **A（只改 `.cpp`/模板函数体）**：①`doEntrust`/`buy`/`sell` 过滤 `UINT_MAX` 不装入返回 vector 或统一返回 0，同步 `ret<0` 回滚 `updateUndone(-qty)`；`registerOrder` 同时排除 0/`UINT_MAX`；②`onPushOrder` 对 `isError()` 的错误单不二次扣 `undone`、不发伪装 `WOS_Canceled` 的 `on_order` 给 sink（`isError()` 是框架布尔非错误码解析）；撤单扣 `undone` 移到去重后且按缓存 `left` 实际减少量；③`onRspEntrust` `dupNotify` 改为按 `localid` 有界集合去重而非全合约 `_undone_qty==0`；④`getContract` `npos` 直接返回 nullptr 并在 `buy/sell` 判 `cInfo==nullptr` 返回失败；⑤`TraderEsunny` `OnRtnOrder` 撤拒去掉整单一次 `cancelRejectNotified` 改短窗去抖以符合 `ITraderApi` 契约；⑥恢复或重建 `TraderAdapter` UFT 通用 `riskmon` 速率保险丝（高上限、closeout 豁免/高优先级、柜台无关） | 从根上消灭拒单双回调假撤单、`undone` 双扣/扣负/漏滚、`UINT_MAX` 穿透与裸码越界——策略层的相应防御（批次 1）保留作纵深双保险。验证：框架测试回放三类拒单序列，断言 `on_entrust` 恰好 1 次 false、`on_order` 不误发假撤单、`undone` 精确一致 |
| **F-4（初始化/重连卡死与快照）** | `TraderAdapter.cpp` ready 状态机与 `TraderEsunny.cpp` 快照/日志/流控 | **A（优先只改 `.cpp` 函数体）**：①`TraderAdapter` 的 `AS_*` 状态迁移改幂等汇合或乱序容忍（不改成员布局），`onRspAccount` 不丢早到资金应答；②`TraderEsunny` `OnApiReady` 末尾强制 `ReqQryFund` 走内部不节流直发函数，快照投递前 swap 局部数组清空成员，`OnRspPosition` 全量快照时清缺席旧仓 avail；③`TraderEsunny.cpp:1172` 硬编码 `SetCpuId(0,1)` 改读配置 `cpuid`/`log_cpuid` 默认 `-1`（不绑核、不强制开交易数据日志写盘线程），并可配置 `SetRunMode`；④`write_log`/`log_info` 级别预判 + `orderAction`/`quoteInsertImpl` 成功日志降 `LL_DEBUG`，`orderAction` 的 `std::stoull` 改 `<charconv>` `std::from_chars`（零异常）；⑤缓存 `fullCode→(contractIdx, 大写码)` 消除每单多次临时 string | 消除开盘/重连偶发永卡 `AS_TRADES_QRYED`；消除网关强开交易数据写盘线程与 CPU0/1 硬编码绑核；大幅降低发撤包装层开销与撤单路径 syscall/string 成本 |
| **F-5（引擎生命周期与停机）** | `src/WtUftRunner/WtUftRunner.cpp/.h` 与 `UftStrategyMgr.cpp` | **B（整包重编）**：停机时先停 parser/trader 回调源并断开 SDK（`release`/`stop`）→ 停 `_tm_ticker` → 遍历 ctx 清 `_strategy` 并 `TraderAdapter::removeSink(ctx)` → 再析构策略与释放 ctx；修复 `init` 返回值检查（false 不挂载策略）；`UftStrategyMgr` 拒绝同 `id` 覆盖（`WtUftRunner` 判空退出） | 根治停机/重启时框架先 delete 策略后停源的 UAF（配合策略层批次 1D 双保险），消除历史 teardown segv；启动错误 fail-closed 不再带病运行 |
| **F-6（内存映射与急救安全）** | `src/WtUftCore/UftStraContext.cpp` membin 与 `mannual.yaml` | **A（只改 `.cpp` 与文件静态辅助）**：所有 `_size++` 前按映射字节容量守卫与限频告警；`load_local_data` 先钳 `safe_size`、先写 `_size=0` 后 `memset`、先清 `_positions` 再加载（保证幂等），尽量采用临时块+原子提交防半同步；`mannual.yaml` 全量预校验通过后再替换、紧凑 `write_idx` 消除稀疏洞、只成功才改名、try-catch 包裹防穿 C 回调 | 杜绝越界静默污染相邻 membin（尤其跨策略文件污染）与坏 `_size` 永久重启死循环；急救工具 `mannual.yaml` 不再出现「清光旧账才崩」「失败吞文件假成功」「丢有效仓」 |
| **F-7（公共基础库安全与日志基础设施）** | `src/Share/fmtlib.h`、`src/WTSTools/WTSLogger.*`、`src/WtUftCore/ShareManager.*`、`EventNotifier.cpp` | **B（公共头 `fmtlib.h`/`WTSLogger.h` 须整包重编）**：①`fmtlib.h` `format_to`/`format` 全部改 **`fmt::format_to_n(buffer, size, ...)` 有界写 + 末尾 NUL**（`WTSLogger` 传入 `MAX_LOG_BUF_SIZE`），根除超 2048B 日志写穿 TLS buffer UB；②`WTSLogger` `thread_local` 缓存 logger 指针消除每行 `spdlog::get` 全局 mutex；去 root 双写；`async_overflow_policy` 改 `overrun_oldest` 并加丢弃计数；暴露 `enabled(ll)` 供包装层先判后 format；③`WtUftRunner.cpp:363` `ShareManager::start_watching` 仅在 `_secnames` 非空时启动（空表不启动线程），`ShareManager` watcher 读 `_secnames` 与写端加锁防 hashmap 并发 UB；④`EventNotifier` worker 改 `run`/`run_for` 批量消费而非每次 `sleep(2ms)+run_one(1个)`，或无人订阅/未启用时不启动 worker，`notify` 加有界队列合并；修 `:218` `retain/release` 不配平 | 根除日志 TLS 越界内存损坏（对历史随机 segv 是重要隐患排除）；消除每秒 1.24 万次空转 watcher（不依赖删配置才停）；消除 `EventNotifier` 风暴积压与 2ms 空轮询。上线前务必验证静态 `WTSTools` 单例仍共享（不在这些文件上乱加全局 hidden） |
| **F-8（回测真实性与基础时间）** | `src/WtBtCore/UftMocker.*`、`src/Includes/WTSSessionInfo.hpp`、`src/Share/TimeUtils.hpp` | **B（整包重编回测/引擎）**：①`UftMocker` 实现 `flag`（FAK/FOK 当 tick 撮合不完立即撤单终态回报不留场）与真实 `posprofit/closeprofit`；生命周期改与实盘一致（先 `on_session_begin` 后 `on_channel_ready`）；修 `stra_get_undone` 括号；模拟拒单发 `on_entrust(false)` 不发 `true`；`on_session_begin` 无条件滚今仓并清理跨日 `postTask`；`procOrder` 不持 `OrderInfo&` 跨回调；`stra_cancel_all` 空串与返回 id 语义对齐实盘；修 CSV 表头列数；②`WTSSessionInfo` 修午夜 `0`/`2400` 归一（`offsetTime` 去 `offset==0` 特例跳过、`minuteToTime(1440)` 回绕、`isLastOfSection` 归一——修 `test_allday` 与全天段判断）；③`TimeUtils.hpp` `localtime` 全改 `localtime_r` | 使 UFT 回测的 closeout FAK、日亏强平、拒单阈值首次具备真实验证能力；消除 `test_allday` 长期破窗红与全天段误判断；`localtime_r` 消除全局 tz 锁与 stat。注意：修回测真实性后历史回测收益/成交指标预计变化（挤掉 GFD 水分），需重立回测基线 |
| **F-9（闭源易盛 SDK 工单，非本仓源码）** | `libdstartradeapi.so` | 向易盛供应商提精确缺陷单并附符号/偏移证据：`ReqOrderInsert`(`0x1a360`)/`ReqOfferInsertNew`(`0x1a560`)/`ReqOrderDelete`(`0x1a670`) 每次 32KB 栈 memset；`TTcpClient::Send`(`0x24c00`) EAGAIN 零退避死循环、无 `MSG_NOSIGNAL`、无发送锁；`Open` 设 `SO_SNDBUF=32KB` 过小 | 每次发撤省 32KB L1D 清场与潜在 ms 级锁内 EAGAIN 自旋卡死全进程风险；换新库前用 `objdump` 按偏移复核验证 |

---

## 10. 需要你拍板的决策与授权清单（汇总）

### A. 今晚/临期运维决策（最紧急）
1. **今晚 20:40 前按批次 0 执行安全准备吗？**（保留 20:40 cron 解锁 MA 夜盘，但在 20:15–20:25 完成场内挂单清 0 与柜台/membin 净仓核对 + 落盘 `logcfg`/`TZ`/去 `share_domain` 配置让 20:40 一次干净重启）。**当前四腿 ±1 残仓（MA701 -1、MA705 +1、EC2701 +1、EC2612 -1）如何处理**：A. 全部平至 0；B. 只平 MA 留 EC 跨期腿；C. 全部保留不平（只清挂单并对齐本地/柜台账，如不一致告诉你后再定）？清场与平残仓需你明确授权，我不会擅自执行。
2. **EC `base_qty` 是否授权现在（或重启后）通过 UI/CLI 热参试调到 `1` 或 `2`** 以缓解 `20018` 和 `ERROR-PAUSED`？

### B. 策略与风控语义裁定（影响业务行为，需你确认后才进入编码）
3. **Closeout 目标语义**：确认将 `flattenPosition: true` 改为**逐合约真实平到目标持仓（默认 0）**，原 anchor-delta 对冲仅保留为显式可选的独立模式且默认关闭？（强烈建议确认，否则 `flattenPosition` 继续名不副实。）
4. **停报是否统一撤存量挂单**（TOXICITY/MARKET/BLOCK_SIDE/preCheck 风控拦截时的撤单范围），以及 `MARKET` 相位聚合语义选「任一合约极端波动停整策略」还是「只停该合约（per-code 门）」？
5. **`preclose=0` 时失真镜像 `daily_pnl` 的定位**：目前它仍会驱动 REVERSIBLE 停报价+全撤并在 90s 内自恢复烧光恢复预算。请裁定是「基准缺失时固定进入保守 REVERSIBLE 停报并保持至基准恢复/人工确认，不再用镜像数值反复熔断」（推荐）还是保留数值判线但加异常过滤与恢复条件？另外「同日盘中重启重锚洗亏」建议改为持久化当日 BOD 与 `day_cashflow` 恢复（实现你的「日亏含隔夜跳空、不被重启洗掉」本意），是否同意？
6. **VPIN/毒性模块**：鉴于 Esunny 下 VPIN 因 `volume=0` 一直全死、当前阈值下 `is_toxic` 数学恒 false，你选择：**A.** 先修复量源并用 shadow 观测 1~2 天分布再决定阈值开启；还是 **B.** 明确暂时不需要毒性停报，关闭 `toxicityDetector.enabled` 省 CPU 并清理误导旋钮？
7. **P0 四项（启动清旧挂单/优雅停机撤单/`POSITION-DRIFT`/账户平仓封顶）裁定是否调整**：本报告证明 11:29 自产补挂与 closeout 反向开仓不属于这四项（批次 1 可直接修、不违反裁定）；同时建议**重启脚本层的前置只读对账硬闸**（只拦截危险启动，不改策略运行时入账逻辑）可以独立于四项先行。是否同意加这个脚本硬闸？是否仍维持四项在策略内继续暂缓？

### C. 目录修改权限授权（AGENTS §2 限定源码只在 `src/WtFutuCore/`）
8. 请明确是否授权后续按批次修改以下模块外路径：
   - `scripts/deployment/`（`wt_restart.sh`、`channel_watchdog.sh`、`reconcile_journals.py`、`convert_trades.py`（在 Runner 目录源）、`sync_ops_scripts.sh`、`hotparam_cli.py`、`build_futu_release.sh`、`esunny_cleanup/build.sh` 等）以及同步到线上 `dist/monitor/` 的操作；
   - `src/WtFutuCore/ui/futu-ui/`（middleware Python、前端 JS/HTML、脚本——属 `src/WtFutuCore/` 内但涉及运行中的 `:8080` 服务，重启中间件会影响网页访问几秒，需批准窗口）；
   - `src/TestUnits/`（测试文件与 `TestUnits/CMakeLists.txt` 拆分 ODR 与补核心链测试；注意根 AGENTS 说测试也在 `src/TestUnits`，需你确认允许修改测试代码与 CMake）；
   - `src/WtFutuCore/CMakeLists.txt` 与 `src/WtFutuCore/docs/`、`README.md`、`CONFIG.md`、`AGENTS.md`（写入经你批准的计划与更新已知外部限制）。

### D. 框架层修改授权与运维安全资源决策
9. **框架层批次 5（F-1~F-8）你希望授权哪几项？** 特别提醒：凡涉及公共头（如 `SignalHook.hpp`、`fmtlib.h`、`WTSLogger.h`、`UftStrategyDefs.h`、`WTSSessionInfo.hpp`）或类布局的改动，**必须把 `WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`libTraderEsunny.so`、`libParserEsunny.so` 五件套作为不可分包在同树 Linux 原生环境全量重编整包上线**，绝不能再单换 `.so`（F-7 日志改动影响头文件含内联函数时同理）。即便只改 `.cpp` 的 F-2/F-3/F-6，建议也纳入同一整包基线发布流程，彻底告别手工拼装。
10. **服务器凭证与公网安全**：`deploy-futu.sh` 已泄露的 SSH 密码是否立即轮换（或关闭 SSH 密码登录改密钥）？FutuConsole 公网裸 HTTP `:8080` 是否加 HTTPS 反代或限制为加密隧道访问？
11. **云主机物理规格**：当前物理上只有 **1 个物理核（2 超线程）**。是否考虑升级到 **≥2 个物理核（建议 4 物理核/8 vCPU）** 并在升级后做按物理核拓扑的线程分组绑核？（在未升配前，不建议对 SDK 开启激进自旋独占核策略。）
12. **`MonitorBridge` 落盘消费者确认**：`stradata/<sid>.json` 和 `MonitorBridge` 写的 `trades.csv`/`funds.csv` 当前是否还有外部复盘工具在用？若没有，建议关闭 `monitor.enabled` 或关闭其 CSV 写功能，消除双写竞争与后台写盘线程。

---

## 11. 既往审计遗留项与三次事故闭环核对总表

> 合并五路复核结果。状态口径：**已闭环**（代码与回归均在无回潮）、**部分闭环**（只做了主干或函数级，场景/调用链有残余）、**未闭环**（代码原样未动）、**回潮**（修过但当前代码/入仓脚本退回）、**裁定暂缓/不做**（用户明确裁定，尊重但不把文档误述当防线）。这张表解释了过去几个月「修了很多」但事故仍重复的原因：**主干修复大多真实落地，但边界场景、调用链上游/下游和脚本同步留了大量「部分闭环」与漏项。**

| 来源 / 编号 | 事项 | 当前状态 | 关键证据与说明（关联本报告条目） |
|---|---|---|---|
| 11-12 R1 / §20.9 批 1 | `HaltReasons` 进程级 static 改实例隔离 | **已闭环** | `HaltReason.h` 非 static 原子成员、`TradingState` 实例持有、assembler 注入，双实例隔离单测在（11-13 已部署） |
| 11-12 R2 / §20.7 | 去 `_cb_mtx` 大锁 | **裁定不做（一致遵守）** | 大锁保留；但 `_cb_mtx` 包不住框架 `UftStraContext` 前置无锁段与 arb 线程直写状态（D1-01、§4.4） |
| 11-12 R3 | 孤儿 `FutuDataDefs.h` 删除、引擎依赖经 `FutuEnginePort` | **部分闭环** | 文件已删；仅 `MonitorBridge.cpp:11` 还直引 `WtHelper.h`（P3 小尾巴） |
| 11-12 R4 / 19.31 | 退出清理（停机撤单） | **裁定不做（一致遵守）** | 框架停机析构 UAF 链仍在（§4.4），`SignalHook` 放大停机异常（F-1） |
| 11-12 批 2 / T1 | halt 期硬闸监视子集 | **部分闭环** | `RiskCoordinator` 对 REVERSIBLE halt 调 `_monitorHardGatesWhileHalted`（含 H1c 第 4 参已补）；但 `processTick` 在 `preCheck`、closeout `FAILED`/`TRIGGERED` 早退时根本走不到 `checkRisk`（CORE-07/§6.4），且 IRREVERSIBLE 分支 return 不撤单不平仓（CORE-12） |
| 11-12 批 3 | 硬编码限速/超时配置化 + 注释修正 | **部分闭环（配置化在，部分配置是安慰剂）** | `orderRouter.*` 等键已读；但 `tickQueueSize/orderQueueSize` 是假可配（编译期模板常量）；`maxPosition` 漏配连带跳过 `side_pause`（§4.5） |
| 11-12 批 3 余量 | `assemble`、`processTick`、`processQuoting`、`ArbExecutionBridge::onTick` 函数化 | **未闭环** | 四个函数仍分别为 705/250/269/420 行原样巨石（§4.2） |
| 11-12 批 3 掉单 | `checkRisk` 段函数化 | **未闭环且管理台账漏列** | `RiskCoordinator::checkRisk` 仍 301 行十步链；方案 L7207 有、实施记录 L7287-7295 已完成与余量两边都没写（§4.2） |
| 11-12 批 4 | `shadowstale` KPI 与 shadow divergence 观测 | **部分闭环** | `shadowstale` 入 KPI 已做；但 `shadow_stale` 一笔正常成交即被乐观清除（§6.3） |
| 11-12 批 5 / A08 | ec `maxDailyLoss` 对齐、watchdog 全天候 settlement、隔夜库存核查 | **未闭环 / 部分失效** | 线上 EC `maxDailyLoss` 仍为 `-50000`（未改 -20000）；watchdog `in_session=0` 全局早退且 grep CTP 专属关键字对 Esunny 无效（CORE-10） |
| 11-12 R5 / arb 完成度 | arb 批 B/C、ThetaGrid 灰度依赖项 | **裁定池内未推进（一致标注）** | `arb/` 内仍有 GFD 腿被 MM tracker 抢撤、内部门控与 executor enabled 脱配、死配置 `pairsTrading` 等（D1-08、§4.5） |
| 12-05 U1-2 | `wt_restart.sh` 登录检测与 3 窗失败停 crontab 保护 | **假闭环（真实数据源下失效）** | 脚本有逻辑，但 grep `$START_LOG` 里不存在的 `"Login succeed"`（实测 0 次）→ 永远落入「登录结果未知不计数」分支（CORE-10a） |
| 12-05 U1-3 / §17 | watchdog 去重修复与 TD-DEAD `"initialization failed"` 覆盖 | **去重已闭环；TD-DEAD 匹配串回潮** | 1800s 去重逻辑已工作；但 `"initialization failed"` 12-09 只改线上未入仓，12-22 被 `sync_ops_scripts.sh` 回冲（实测线上与仓库均无此串）（CORE-10b） |
| 12-05 U1-5 | ec `maxDelta` 软限与硬顶对齐告警 | **部分闭环** | 热参/config 当前 `maxDelta=24, maxPosition=24`（相等，消除了 30>24 WARN），但硬顶==软限无缓冲且其它合约边界交叉检查仍仅 WARN（CORE-13） |
| 12-05 U2-1 | `exitToQuoting` 补 `mirrorQPhase` | **已闭环（函数级）** | `TradingState.h:148` 已补；但上层调用恢复条件（`hhmm>=night_close_time` + 滞后时间）有缺陷（CORE-02、CORE-11d） |
| 12-05 U2-2 | Toxicity 跨线程锁收编 | **部分闭环** | 主方法已加锁；残余 `updateMarketAlpha` 写 `_cache_dirty` 不拿锁（§4.4） |
| 12-05 U2-3 | closeout 重试耗尽防刷屏闩锁 | **已闭环（防刷屏）；未闭环（失败善后）** | `max_retry_reported` 单次告警有效；但 `fail_time` 双时钟绕过退避秒烧重试、非交易时段不发 FAILED_FINAL、FAILED 后报价/风控停摆、UI 无法区分（CORE-11c、CORE-09、§6.5） |
| 12-05 U2-4 / U2-7 | PERF 告警限频、非 invariant TSC 停用 rdtsc 埋点 | **已闭环** | 逐样本告警有 5min 节流，6 处 rdtsc 埋点全部 `calibrated()` 门控（日志实测每次启动一次提示，`fc_p99` 因此为 0） |
| 12-05 U3.5 | VPIN 桶结转、SpreadOptimizer 除零、Inferer 容量扣减、Calibrator 下溢 | **已闭环（但 VPIN 在 Esunny 因上游字段恒 0 从未运行）** | 桶结转/保护代码均在；VPIN 输入 `volume` 恒 0 被整体架空（CORE-06） |
| 12-05 U3.1 | 日亏昨收恒等式（隔夜跳空计入） | **部分闭环** | 公式本身验算正确（+140 元验算吻合）；但重连重锚保留 `CF` 造假日亏、盘中重启洗早盘亏损、回测 profit 为 0 且 pending 永不清致日亏恒 0（B4-01、CORE-14） |
| 12-05 U3.2 | halt×closeout 单一平仓执行者（halt 不撤 closeout 单） | **已闭环（主互锁），伴生让位漏洞** | HALT 保留 closeout 在途单已实现；但 `forceFlat` defer 用 `state!=IDLE` 导致 closeout 后永久强平真空（CORE-02） |
| 12-05 U3.3 | 恢复路径收敛 `RiskResume` 公共核 | **部分闭环** | 3 处调用已收敛；`RiskCoordinator` 路径 A 手写恢复漏 `riskWiden` 复位、`onChannelReady` 先无条件开 arb 再关回有窗口（§4.3） |
| 12-05 U3.7 / KPI | P² 在线分位替代环排序、`PerformanceMonitor::reset` 补全 | **部分闭环** | P² 热路径仅 ~85ns 很轻；但 KPI `t2q_p99` 用的仍是窗口环 `std::sort`（每 1s/60s 锁内大尖峰），且 `PerformanceMonitor::reset()` 生产零调用（「当日累计」实为开机累计）（§7.1、§7.3-7） |
| 12-05 §3.2/U4 | `ContractRuntime`/`StrategyContext` 去 God-object 与 friend | **未做（列为扩品种前必须）** | 2 个 friend 仍直读写 44 个私有字段；`ApplicationDeps` 全量 Service Locator（§4.1） |
| 12-05 §1.1 相关 | SimNow 账户封禁 17 天停摆与告警链 | **当前不适用于 Esunny 生产，但告警外送出现新断裂** | SimNow CTP 是 AO/旧通道问题；现主力 MA/EC 在 Esunny 运行。但 MonSvr 退役后策略 nanomsg 告警失去消费者（CORE-09） |
| §20.1 P0-B/C | 未知成交不扣 `undone`、撤单缓存 miss 不伪造终态、`TradeIdDedup` | **已闭环（三主防线在），但 `undone` 被旁路污染** | 代码均在（`:2373-2389` 不合成假终态）；`undone` 仍被 S0 不回滚、S2 双扣、`dupNotify` 误判破坏（CORE-03、CORE-08） |
| §20.8 批 B / 批 C | zombie 退避与闩锁自愈 / PERSISTENT 后温和重探 | **批 B 已做；批 C 未闭环** | 退避与存活集合释放函数已写；但 `processAutoCancel` 在 closeout/break/halt 早退停跑，PERSISTENT 后仍无复活（CORE-07） |
| §20.10 参数 2~8 | per-合约 `baseSpread/baseQty`、别名/bounds 统一、按源审计关闭、READ-MISSING 清零 | **已闭环（静态侧）** | `unknown=0, read_missing=0` 在 5 个源实测有效；注意 per-合约静态 `baseSpread` 配了就优先于全局热参 `base_spread`（四层设计内，UI 调全局对该合约不变属预期）；但 `contract_max_delta` 被启动热参刷平（CORE-13） |
| 12-21/12-22 通道治理 | Esunny Init 12×15s 重试、`seatindex:0`、撤拒契约、Esunny 订单状态机、Z1 去重 | **大部分已闭环，残留 `on_cancel_reject` 策略未接与 FAIL 双回调穿透** | Init 重试在（但日志匹配回潮）、`seatindex` 修复在、不伪造终态在、Z1 去重在；FAIL `pushOrder` 穿透与策略未覆写 `on_cancel_reject` 是新暴露的核心断点（CORE-03、CORE-07） |
| 12-22 P1-1 H1c | 禁 `pre_settle` 顶替、锚缺失降级不强平与 `CLOSE_BASIS_MISSING` | **已闭环（IRREVERSIBLE 强平门）** | 三处强平门均接入，`pre_settle` 0 回退；但镜像值仍驱动 REVERSIBLE 停报且 30s 自恢复（CORE-12d） |
| 12-22 P1-2 与自审 | Closeout timer 兜底（深度缓存、时段门、tick 心跳门控、当日 ms） | **主体已做，但核心时钟域漏修** | `onTimer` 时段门和缓存盘口量在；但 timer 不触发 IDLE、tick 路径无时段门、`fail_time` 与 `PENDING_CANCEL_GRACE` 跨时钟域比较失效（CORE-11c/d、§6.5） |
| 12-22 P1-3 / 28③ | BacklogLadder 提 1000/4000、`orderErrorThreshold` 软触发修复与退避下溢、ConfigAudit 假阳性 | **已闭环（各自修复点）** | 阈值已改、软触发不再 `setQuotingPhase(ERROR)`、退避 int64 非负钳制、审计按源 `closed` 隔离；残留的是「达阈值后无闩锁重刷 + count 不清零」新层问题（CORE-03） |
| 12-22 21:58 事故 | 启动 `pos_bod=0` 假亏强平与 `forceFlat` 买平转开多 | **首启 `pos_bod` 窗口已闭环；转开多机制未改** | 首启 pending + `reanchor` 代码在；但强平仍走 `stra_sell/buy` `AT_Open` 接口，任何账本偏离仍可反向开仓（CORE-12a） |
| 12-22 21:58 / 12-23 13:30 残留挂单与孤儿成交 | 跨进程旧挂单无人认领、停机/孤儿成交漏本地账、SOP 四步闸 | **P0 四项裁定暂缓（未改），且文档误称有 `POSITION-DRIFT`** | 本地 `is_my_order` 丢旧单成交、账户持仓回调屏蔽（裁定边界内）；但**新增铁证表明 13:30 的 22 手残留单是 11:29:51 break 后策略自己 `requoteAfterFill` 补挂的**（CORE-01，非单纯「旧挂单没清」），脚本硬闸未落地且文档虚构 `POSITION-DRIFT`（CORE-10、§8.3） |

---

## 附录 A：线上只读取证关键原始数据摘录（可复核）

### A.1 系统与进程采样（2026-12-23 15:28–15:33 CST）

- `uname -r`：`5.15.0-179-generic` x86_64，`Hypervisor vendor: KVM`；`uptime`：178 天 18h；loadavg `1.48, 1.51, 1.64`。
- CPU：`Model name: AMD EPYC 7K83 64-Core Processor`，`CPU(s): 2`，`Thread(s) per core: 2`，`Core(s) per socket: 1`，`L1d cache: 32 KiB (1 instance)`，`L1i: 32 KiB (1 instance)`，`L2: 512 KiB (1 instance)`，`L3: 32 MiB (1 instance)`；`governor` 节点不存在（云虚拟 CPU 不暴露调频器）；THP `always [madvise] never`；`numa_balancing=0`。
- Runner `2146900`：`VmRSS=53,780 kB`（很健康，无内存泄漏失控迹象），`Threads: 21`，`taskset` 进程亲和性 `0,1`。
- 线程 3 秒间隔采样（`HZ=100`）：
  - `tid 2146932`：`state=R`，`cpu_now=0`，`CPU%=98.8%`（`ut_d=58, st_d=239`），`Cpus_allowed_list=0`，3s 采样内及 2s 内 `voluntary_ctxt_switches` 增量 **0**，60 次 `syscall` 采样 60 次均为 `running`（结合反汇编确认是 `select(timeout={0,0})` 极快 syscall 穿插用户态位操作与 vDSO，非阻塞），累计 `nonvoluntary_ctxt_switches=3,250,210+`（CFS tick 高频抢占记账）。
  - `tid 2146934`：`CPU%=7.0%`（85% stime），栈符号化为 `ShareManager::start_watching lambda`；2 秒 `voluntary_ctxt_switches` 增量 **24,898 次（12,435 次/秒）**，累计 `63,587,956` 次；采到 syscall `230`（`clock_nanosleep`）参数 `clockid=0, flags=0`（相对 sleep）。
  - `tid 2146924`：栈符号化 `futu::AsyncArbitrageExecutor::arbThreadFunc()`，阻塞于 `pthread_cond_clockwait`（futex `202`）——**套利线程是正常事件驱动，不是 CPU 自旋元凶**。
  - `tid 2146915`：栈符号化 `wtp::EventNotifier::init` lambda（2ms `__nanosleep` 循环），累计 `voluntary_ctxt_switches=2,542,351`（约 446 次/秒唤醒）。

### A.2 今日线上指标与计数统计（窗口说明）

- EC 与 MA 自 14:05 恢复起（至约 15:33 统计时）：
  - `futu_mm_ec_live`：`Order FAILED` **2040**、`ERROR-PAUSED` **42**、`Quoting auto-resumed` **40**；
  - `futu_mm_ma_live`：`Order FAILED` **0**、`ERROR-PAUSED` **0**、`auto-resumed` **0**；
  - 典型循环样本：`14:11:09 Order FAILED (count=1000/1000) ... ErrCode:20018` 紧接 `Quoting ERROR-PAUSED (count=1000/threshold=1000)`，随后 `14:12:14 count=1001`、`14:13:15 count=1002`；14:08 时段有 `order error below threshold, counting only (no ERROR pause) (611/1000)`。
- 全天（12-23）补充计数：`4294967295`（`UINT_MAX`）出现 **0**；`DUPLICATE TRADE` **0**；`ORPHAN FILL` **0**；`LOSS_CRITICAL` **0**；`CLOSE_BASIS_MISSING` **1**（符合设计每进程每日 1 次）；`Order placing failed` 系列共 11,470 行（含大量 `ErrCode:20018` 异步拒单重复打印；含 `85002` 的共 **390** 行，按小时分布 09 时 210 行、10 时 180 行）。
- 柜台 `OnRtnMatch` 观察：柜台回报的 `CloseProfit`/`Fee` 字段在相邻成交中呈账户级缓慢累加形态（如 1 手 MA @3392 平仓 `CloseProfit:-22180, Fee:72005.8` 且多笔连续只变动几十~两百）——这是**易盛仿真柜台下发字段本身**（疑似柜台累计口径/字段语义非单笔），`TraderEsunny` 只是打印日志而 `makeTradeInfo` 不取这两个字段做 `on_trade` 盈亏，因此**它没有直接污染策略单笔 `on_trade` 计算**（已核实排除）；若其它下游直接消费柜台 `fundInfo` 字段需按柜台真实口径理解。同时注意从 `OnRtnMatch` 看到 `Margin`（如 1 手 MA 回报 `Margin≈148,634`、EC `Margin≈79,454~125,870`）在仿真模型下数值很高，印证了仿真保证金占用确实偏重（客观环境事实，策略层仍不解析错误码）。
- Closeout 状态时间戳：日志 `DRAINING at 1750569721079750` / `COMPLETED at 1750569721087500`，经算术 `20261223*86400000 + 53880250 = 1750569721080250` 精确证实来自 `FutuTime.h:26` 的 `ad*86400000` 伪 epoch。

### A.3 本地微基准摘录（性能维度和主审计线复核，非线上直接测量）

> 环境：本机 Intel Core Ultra 5 125H（非线上腾讯 VM），与线上相同 Release flags，连接真实 `libWtFutuCore.so`（md5 `ffc40317...` 与线上一致）：

- `checkAutoCancel` 单合约 4 个活跃单：预调用 0/500/2500/5000/10000 次后的单次中位分别约 **0.199 / 2.63 / 11.27 / 21.72 / 85.37µs**（单调随累计调用次数增长；多合约连续模拟后段批次均值出现数百 µs）。
- `AdaptiveWeightFramework::processTick` 填满窗口后 120 相位循环：普通相位中位 **~147ns**，第 50 相位中位 **90,058ns（90.06µs）**、p90 **156,662ns（156.66µs）**。
- `RollingScaleTracker` 4 通道：普通拍中位 **~71ns**，20 倍数拍中位 **~4,234ns（4.23µs）**。
- `PerformanceMonitor::recordTickToQuote` 整次真实 `.so` 调用（含 4 个 P² + 双环 push + 原子写）：中位 **~85ns**；`checkThresholds`：N=1200 中位 **11.5µs**、N=16,000 中位 **522µs**；`evaluateAndResetWindow`：N=16,000 中位 **~454µs**。
- 时钟单点：`getLocalTimeNow()` 中位 **~28ns**、`high_resolution_clock::now` **~46ns**；`getCurMin`（含 `localtime`）在 `TZ` 未设时 **~1,420–1,560ns**（strace 实测每次 1 次 `/etc/localtime` stat），设 `TZ=CST-8` 后 **~73–115ns**。

---

## 附录 B：已排除的重要疑似项与「不要误改清单」（防止后续审计/修改制造新事故）

以下事项都曾被怀疑或容易被误读，经跨源码/二进制交叉核验**确认不成立或不应改**，后续修复时请务必尊重，避免误伤正常机制：

1. **不要改实盘发单买卖方向映射**：`on_trade`/`on_order` 的 `isLong` 是**持仓方向**，`is_buy=(isLong==isOpen)` 在 Esunny 开/平今/平昨正反代入全部正确。不要拿 HFT `WtCore` 的 `isBuy` 语义或枚举 `_direct` 极性去「修正」它（那样才会把买卖改反）。真正方向写反的是离线工具 `convert_trades.py` 的 `CLOSE` 分支对枚举 `0=多` 多做了一次取反。
2. **不要把 `MonitorBridge` 实时写 CSV 的方向也改成取反**：`MonitorBridge` 拿的是 `bool isLong`（true=多），写 `t.isLong ? "LONG" : "SHORT"` 配 `OPEN/CLOSE` 就是持仓域（如 `LONG,CLOSE`=平多），与下游 `analyze_toxicity_markout.py` 的持仓域公式一致，**`MonitorBridge` 的方向是对的，错的只是它的 `time` 多除了 `/100` 和双写被覆盖问题**。
3. **不要推翻各子策略本地账独立风控、让旧进程/孤儿成交直接全部入账**：`UftStraContext` 用 `is_my_order` 过滤非本 ctx localid、`on_position` 屏蔽，正是「多策略独立 `position.membin`」裁定的实现方式（也是 10-18 防止跨策略串账的正确隔离）。修账实问题要用**停机对账硬闸与运行期自产单治理**，而不是粗暴打开全账户成交入账导致兄弟策略互相污染。
4. **`position` 不会因为 `on_trade` 与 `on_position` 双加**：策略成交入账经 `setShadowFromEngine` 绝对覆盖引擎净仓，非累加；正常配对回报下无双加。
5. **同进程 MA/EC 两个策略同时写 `ui_bridges.json` 不会互覆盖**：同一 `.so` 共享 `g_uiRegMtx` 互斥锁包住读-改-原子 rename 全程，tmp 名带 PID+原子序号，只剔同 sid/同端口/死 PID（跨进程无 `flock` 才是风险）。
6. **`AsyncArbitrageExecutor` 的 arb 线程当前不是自旋烧 CPU 元凶**：`waitMode: event` 已被正确解析并生效，线上 TID `2146924` 栈符号化确认阻塞在 `pthread_cond_clockwait`（futex 等待），CPU 接近 0。真正满核的是 CPU0 的易盛交易 `TTcpClient::Run`（FULL_LOAD `select({0,0})`），真正 1.24 万次/秒唤醒的是 `ShareManager` watcher。不要把矛头指错线程去拆 arb 的事件驱动机制。
7. **`SeqLock` 快照和 Vyukov 无锁环里不存在 `std::string` 指针撕裂/`double free`**：`FutuUiSnapshotData`/`FutuUiEvent`/`HotLive*` 全部有 `static_assert(is_trivially_copyable)` 且成员为定长数组与标量。严格 ISO C++ 下「并发 memcpy 非原子对象」有形式 UB（x86 TSO+屏障实测可靠），如未来想彻底标准合规可改双缓冲原子索引，但当前不是线上问题源头。
8. **`_cb_mtx` 与 `orderApiMutex` 没有 AB-BA 死锁环，后台自建线程也都不阻塞抢 `_cb_mtx`**：所有 `orderApiCall` 都在持 `_cb_mtx` 或同回调上下文内，锁序恒单向；timer 全部 `try_lock` 且有心跳/待命令前置检查，空跑零拿锁。真正的问题是**临界区里的慢操作/同步发撤/排序/IO**与**未被大锁保护的前置段**，不是锁顺序成环。
9. **`handleCancelReject` 返回类型改动不构成 ABI 错位**：私有非虚函数不占 vtable、不改成员布局（Itanium ABI 符号名不含返回类型）；`ITraderSpi::onRtnRfq` 与 `ITraderApi::quoteInsertRfq` 都是各自类**末尾追加**虚函数（同树全量重编完全自洽，不炸已有槽位）。危险的只有**跨版本单库混用**（`UftStrategy` 的 `on_cancel_reject` 是中间插入才导致旧 `.so` 槽位后移）。
10. **`sizeof(TraderAdapter)` 变 1048 已在 `26f7b758` 里**：不是 12-22/HEAD 才变的；线上 `WtUftRunner` 与 `libWtUftCore.so` 当前都是 1048 自洽。回滚时不允许拿更老的 904 库混进来。
11. **当前线上 5 件套正在正常运行不是 ABI 错位故障**：`UftStrategy` vptr 偏移经线上 `.so` 反汇编与 `readelf -r` 对照一致，`libTraderEsunny.so` 不含 `OnRtnEnquiry`。CORE-04 是「单库回滚/只换新插件」路径上的地雷，不要误判成线上现在就需要紧急换库。
12. **没有策略层解析 `20018/20031/50/51/85002` 错误码回潮**：C++ 策略全仓 0 处按错误码或错误文本分类分支，所有修复也必须保持这一点（靠回调布尔类型、`localid` 与框架枚举 `WTSCancelRejectType` 实现）。
13. **不要用 `pre_settle()` 去填补 `pre_close=0`**：用户明确裁定昨结不等于昨收禁止静默替换。本报告指出的日亏问题都是**重锚逻辑、持久化缺失、回测接口未实现与降级后状态机反复熔断**，绝不用偷换 `pre_settle` 来「修好显示值」。
14. **VPIN 修好后不要直接按现在的 `vpinThreshold=0.60` 立刻启用硬停报**：VPIN 在 Esunny 从未在实盘真正跑过，0.60 阈值从未被真实分布检验过；一补 `volume` 字段或差分就硬开很可能引发大量误停报价。必须先 shadow 观测分布再校准阈值（CORE-06）。
15. **不要为了让 `on_entrust(true)` 分支生效去在框架里伪造/滥发回调**：回测 mocker 发 `true` 只是 mocker 实现。策略应按真实事件流（`on_order` 首次回报/`on_trade`）设计 ack 与计数恢复，或明确 `bSuccess` 分支仅为回测兼容；改 `on_entrust` 契约涉及 `WtUftCore` 与 mocker 同步，不能只改一头。
16. **不要把 `ORDER_TO_ACK` 简单改成 `_exchange_time_ms - place_time`**：`_exchange_time_ms` 只在 tick 更新且是伪 epoch ms，用它减结果恒 0 或跳变失真。必须用单调 `CLOCK_MONOTONIC`（`steady_clock`）独立字段测真实墙钟 RTT。
17. **不要用 `nth_element` 替换 `calculateStats` 的 `std::sort` 后还想保持插值分位数不变**：`calculateStats` 的插值公式依赖 `lower/upper` 相邻位置有序，`nth_element` 不保证邻位有序会改变结果；若要不破坏 `test_futu_perf_window` 断言，用复用 scratch buffer + 共享同拍排序结果（§7.3-7）。
18. **不要盲目加全局 `-fvisibility=hidden` 或 `-fno-semantic-interposition`**：会把静态链进来的 `spdlog` registry（`STB_GNU_UNIQUE`）与 `WTSLogger` 全局变量拆成两份导致策略日志丢失。只用精确 `futu` 前缀的链接版本脚本并跑符号门禁（§7.3-8）。
19. **不要为了省 `portfolio` 锁而把 `markToMarket` 写 mid 删掉或与 `onTick` 写 `last` 合并**：中间夹着 `smoothUpdateHedgeRatio` 读 `last_price`，删写会改变数值结果；只合并嵌套锁不改写入顺序才能逐比特等价（§7.3-6）。
20. **不要只修 `_active_indices_buf.clear()` 却忘记同步重编测试二进制或忽略跨合约 STALE 语义**：删除该缓冲直接遍历本合约索引最干净；凡改 `.h` 成员布局（自旋锁类型、tracker 字段等）都必须在 Linux 原生 fs 全量重编 `.so` 与 `TestUnits` 再跑测试（AGENTS ABI 铁律）。
21. **不要断言「锁板单边盘口触发 L0 全停一定会撤单」**：L0 价格保护策略设标志/告警与 `preCheck` 在单边盘口早退跳过 `cancelAll`/`processQuoting` 是两回事，当前单边盘口下存量单确实可能不撤（已在 §6.4 矩阵准确描述，未夸大到所有风控都不撤——常规 HALT 和合约 `halt_quoting` 在到达 quoter 时是有撤单的）。
22. **`on_session_begin` 在生产不是每天触发、`on_session_end` 几乎不触发**：不要写新的依赖「每日 `on_session_begin` 重置预算/状态」「`on_session_end` 做收盘 flush」的逻辑；日切判定应基于交易日/交易 section 变化在 `on_tick` 显式检测，落盘 flush 用 section break/closeout/周期事件（已做的部分继续保留）。
23. **`bspolicy`/`actpolicy` 的平昨优先在 SHFE/INE 组是有意配置**：线上 `actpolicy.yaml` `silver` 组（含 `INE.ec`）是 `closeyestoday → closetoday → open`，default 组是 `close → open`——强平反向开仓问题出在策略主动调 `bForceClose=false` 的净额接口且超出账户可用平量后走 `AT_Open`，**不是要关掉策略所有开仓动作**，而是把「只平」调用换成显式平仓接口。
24. **回测的随机 `srand` 旧记录在 `HftMocker` 不是 UFT 回测主撮合器**：评估本策略回测要盯 `UftMocker` 的 FAK 缺失、profit 为 0、`isBacktest` 墙钟等真实失真（CORE-14），不要把 AGENTS 里 HFT mocker 的 `srand` 当成 UFT 回测不可复现的全部解释。
25. **`ConfigAudit` 的 `unknown=0/read_missing=0` 不等于配置全部生效**：`modules` 整个前缀在白名单豁免、`tickQueueSize` 被读取但从不使用、`maxDelta` 读了又被启动热参覆盖、`spread_arbitrage` 畸形腿码只判非空——审计只追踪「读没读过这个键」，不验证「值是否合法、是否真被下游消费」。多品种上线前需补「键值级与生效值回读校验」，不能只看审计全 0。

---

> **报告完。** 本报告共梳理核心铁证问题 `CORE-01`~`CORE-14`、框架/架构/代码质量/业务/性能五个维度细分问题与改进点百余项，全部附代码位置与核验依据。建议先就 **§1.4 / §10-A 的今晚临期方案**与 **§10-B/C/D 的授权范围**做决策；收到您的明确批复后，严格按 `AGENTS.md` §1 流程把批准批次逐条写入 `AGENTS.md` 计划再动代码。
