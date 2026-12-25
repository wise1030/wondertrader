# scripts/deployment — 期货做市运维与构建发布脚本说明（2026-12-23 Wave 1-Ops 治理后）

本目录中的运维脚本**源权威在仓库**，线上 `dist/monitor` 与自包含 `dist/WtRunnerFutu` 下的文件是部署副本。
修改流程：**先改仓库 → 本地跑 `tests/test_ops_scripts.py` 与 `bash -n` → 用 `sync_ops_scripts.sh` 同步**（绝不直接在服务器热改后不回写仓库）。

## 1. `sync_ops_scripts.sh` 同步映射与防回冲预检

- 默认 **dry-run**（只比对 sha256，不修改远端、不重启 Runner）；`--apply` 才真正上传（远端已有文件备份为 `.bak_<时间戳>`，再 `scp` 到 `.new_ops_sync` 同目录后 `mv` 原子替换）。
- 认证：默认走 ssh 密钥；可选 `SSHPASS='密码' ./sync_ops_scripts.sh --apply`（脚本内用数组 `sshpass -p "$SSHPASS"` 正确引用）。

当前映射表（`MAPPINGS` 源码为准）：

| 仓库源路径 | 线上目标路径（`$MON_DIR` = `dist/monitor`，`$RUNNER_DIR` = `dist/WtRunnerFutu`） |
|---|---|
| `scripts/deployment/wt_restart.sh` | `$MON_DIR/wt_restart.sh` |
| `scripts/deployment/channel_watchdog.sh` | `$MON_DIR/channel_watchdog.sh` |
| `scripts/deployment/wt_runner_start.sh` | **`$RUNNER_DIR/start.sh`** |
| `scripts/convert_trades.py` | **`$RUNNER_DIR/convert_trades.py`**（在自包含 Runner 根目录，不在 `monitor/`） |
| `scripts/deployment/read_position_membin.py` | `$MON_DIR/read_position_membin.py` |
| `scripts/deployment/reconcile_journals.py` | `$MON_DIR/reconcile_journals.py` |
| `scripts/deployment/validate_mannual.py` | `$MON_DIR/validate_mannual.py` |
| `scripts/deployment/futu_ui_guard.sh` | `$MON_DIR/futu_ui_guard.sh` |
| `scripts/deployment/hotparam_cli.py` | `$MON_DIR/hotparam_cli.py` |
| `scripts/check_yaml_dupkeys.py` | `$MON_DIR/check_yaml_dupkeys.py`（`wt_restart.sh` 预检会自动找 `$SCRIPT_DIR/check_yaml_dupkeys.py`） |
| `scripts/deployment/esunny_cleanup/{esunny_cleanup.cpp,build.sh,run_cleanup.sh,README.md}` | `$MON_DIR/esunny_cleanup/` 同名文件 |

防回冲预检（防 12-22 线上修复被仓库旧版反向覆盖回潮）：
- 在 `--apply` **任何 ssh/scp 动作之前**执行（dry-run 可用 `SYNC_OPS_PRECHECK_ONLY=1` 只跑预检）：
  - `channel_watchdog.sh` 必须含 `initialization failed` 与 `FAILED_FINAL`；
  - `wt_restart.sh` 必须含 `Runner_` 日志登录检测，且不得出现只在 `$START_LOG` 查 `Login succeed` 的旧模式；
  - 所有映射的本地源文件必须存在。
- 任一不满足立即退出码 `3` 拒绝同步，**零网络连接发出**。
- `build_futu_release.sh`、`validate_mannual.py`（已映射）等构建机工具说明：`build_futu_release.sh` 是构建机本地执行工具，**不在** `sync_ops_scripts.sh` 的 `MAPPINGS` 中（避免误把构建脚本当线上运行脚本同步，需要时在构建机仓库直接运行）。

## 2. `wt_restart.sh`（定时/手动重启与登录态保护）

- 保持 `set -u`（不强加 `-e` 防 `grep` 无匹配误中断），补 `set -o pipefail`（条件判断均用 here-string/无管道 `grep -q`，规避 `pipefail` 下 `grep -q` 提前退出导致上游 SIGPIPE 误判）。
- **精确进程匹配**：只用 `pgrep -x WtUftRunner` 取候选，再要求 `/proc/<pid>/exe` 为 `$DIST/WtUftRunner`（`WT_DIST` 可覆盖）或 `/proc/<pid>/cmdline` 含 `$DIST/config.yaml`；绝不用 `pgrep -f` 宽匹配（防止误杀测试进程、其他目录实例或脚本自身 shell）。`kill` 只对精确 PID 数组操作。
- **启动前预检（在 kill 旧进程之前）**：`config.yaml` 存在可读；若找到 `check_yaml_dupkeys.py` 且 python 有 `yaml`，跑重复键预检，失败 → `WD-RESTART-FAIL` 告警并退出 1（**旧进程不动**）。
- **停旧进程**：TERM 后轮询最多 **15s**（每 0.5s 检查，全退立即 break），仍有残留才 `kill -9` 并再确认；启动新进程前确认匹配 PID 列表为空。
- **登录成败检测（读 `Logs/Runner_*.log` 而不是只看 `$START_LOG`）**：
  - 启动前记录所有现存 `Runner_*.log` 的字节偏移；轮询时只读增量字节，**启动后新建的文件（跨午夜新日期文件或轮转文件）读全文**。
  - 每 **2s** 轮询一次最多 **24s**（`WT_LOGIN_WAIT_SEC` / `WT_LOGIN_POLL_SEC` 可调）：成功匹配 `login succeed`（不区分大小写，兼容 `Login succeed...` 与 `Trader login succeed`），一旦成功**清零失败计数并退出 0**；失败匹配 `login failed|initialization failed|failed_final`（不区分大小写，覆盖 Esunny `Login initialization failed` 与 `FAILED_FINAL`），出现立即计数并**退出 1**。
  - 进程死亡（0 个匹配实例）或多实例（>1 个匹配实例）立即报 `WD-RESTART-FAIL` 退出非零。
- **连续 3 窗登录失败自动注释 crontab 保护**：
  - 严格只匹配未注释的 `^40 .*monitor/wt_restart\.sh`（不匹配 `#` 已注释行，不匹配 `wt_restart_option.sh`）；
  - 可用环境变量 `WT_CRONTAB_CMD`（默认 `crontab`）注入 mock 命令（测试绝不碰真实 crontab）。
- **告警统一 `alert()`**：追加 `Logs/channel_watchdog.log`（兼容原文件）+ POST `http://127.0.0.1:8080/wd/alert`（JSON 含 `"message"`（带 `WD-...` 前缀）、`"source":"wt_restart"`、`"project":"futu"`，urllib 3s 超时，失败不阻塞）+ syslog。`WD-RESTART-FAIL`、`WD-TD-LOGIN-FAIL`、`WD-TD-CRON-DISABLED` 全部走 `alert()`。
- **边界**：脚本内**绝不自动调用 `esunny_cleanup`**，**不加「柜台净仓==本地 membin 净仓」持仓匹配硬闸**（用户本轮裁定持仓匹配先不动）。
- 单测钩子：`WT_RESTART_LIB_ONLY=1` 时 source 只加载函数不执行主流程。

## 3. `channel_watchdog.sh`（通道/行情/停报告警，只告警不重启）

- **告警出口**：`Logs/channel_watchdog.log` + POST FutuConsole (`:8080`) `/wd/alert`（`"source":"channel_watchdog"`, `"project":"futu"`）+ syslog，同类告警默认 1800s 去重。
- **周末/夜盘规则（国内期货夜盘归属下一交易日）**：
  - 周五晚 `DOW=5, HM>=2100` 夜盘属下周一交易日，`in_session=1`；
  - 周六 `DOW=6` **全天 `in_session=0`**（周六晚无夜盘）；
  - 周日 `DOW=7` 白天 `in_session=0`，周日晚 `HM>=2100`（窗口 `21:00–22:55`）`in_session=1`。
  - **运维注意**：线上 cron 行若为 `*/2 * * * 1-5`，周日晚 cron 本身不触发；若希望周日晚自动监控，人工将 cron 星期域调为 `1-5,7`（脚本层逻辑已就绪，本波未改线上 crontab）。
- **不被 `in_session` 全局早退吞掉的关键检查**：
  - `TD-DEAD`：失败 `grep -ahiE "login failed|initialization failed|failed_final"`，成功 `grep -ahi "login succeed"`，跨昨日+今日 `Runner_*.log` 比较时间戳。
  - `CLOSEOUT-FAILED`：当日最新 `Runner_*.log` 出现 `CLOSEOUT_FAILED_FINAL` 即报（closeout 22:58 等窗口在 `in_session` 外也能报）。
  - `NO-PROCESS`（`WD-NO-PROCESS`，1800s 去重）：`pgrep -x WtUftRunner` 为空且在应有进程值守窗口（工作日 `08:50–15:05` 或 `20:50–22:55`；周日晚 `20:50–22:55`）才报——**避开 08:40/20:40 计划重启，并显式豁免 20:00–20:42 计划维护停机窗（含 20:15–20:40 批次停机）**。
- **时段内探针**（`PIPELINE-DARK` 300s、`MD-DOWN` `[QUOTE]` 心跳 420s，小节休市/午休豁免）：
  - `SETTLEMENT-STUCK` **仅对 CTP 生效**（配置 `tdtraders.yaml`/`config.yaml` 有 `module: TraderCTP` 或日志含 `TraderCTP` 特征时才启用；Esunny `querySettlement` 直接 return 0 不打 `Querying confirming state`，不在 Esunny 上靠 CTP 串假装探针有效）。
  - `WD-QUOTING-ERROR-PAUSE`（1800s 限频）：按日志真实行内 sid（`UftFutuMmStrategy[<sid>]`，`FutuRuntimeOps.cpp:944` / `UftFutuMmStrategy.cpp:834`）统计最近 3 分钟 `ERROR-PAUSED` ≥3 次且**最后一次 `ERROR-PAUSED` 之后无 `auto-resumed`**，告警文案带具体策略 id 如实说明停报循环。
- 测试注入：`WD_TEST_HM`/`WD_NOW_HM`、`WD_TEST_DOW`/`WD_NOW_DOW`、`WD_NOW_EPOCH`、`WD_DIST`、`WD_ALERT_URL`（空串关闭 POST）、`WD_SKIP_PROC_CHECK=1`。

## 4. `reconcile_journals.py`（按活跃策略对账 + logcfg=info 防误报）

- **默认目标**：从 `--config`（默认 `$DIST/config.yaml`，`$DIST` 由 `--dist`/config 目录/脚本目录推断）取 `strategies.uft` 下**全部 `active: true`** 策略 id（排除 `active: false` 的 `ao`），逐个对账 `<outputs_dir>/<sid>/trade.membin`。stride 按 `(file_size - 24) // capacity` 推算并校验。
- **兼容参数**：
  - 无位置参数：自动对账全部活跃策略并自动发现日志文件；
  - 显式 `<log1> [log2 ...] <trade.membin>`：向后兼容，对该 membin 与传入日志的全量成交对账；
  - 显式策略 id 位置参数或 `--strategy <id>`：只对该策略对账。
- **多策略归属**：日志 `usertag` 只有 `wtp.<通道id>` 不含策略 id，默认模式按策略 `contracts[].code` ∪ 该 td journal 合约集合过滤 `instrument`，避免把 EC 成交算进 MA。
- **logcfg 级别联动（关键防误报）**：
  - `Trade notified` 是 `LL_DEBUG`（`TraderAdapter.cpp:2194`），跨网关无统一的 `LL_INFO` 单笔成交日志可替代（CTP `OnRtnTrade` 不打 LL_INFO 成交行；Esunny `OnRtnMatch` 是去重前插件原始日志且无交易所前缀）。
  - `WTSLogger` 会把 `Trade notified` 同时尝试写 `Logs/Trader/<通道id>_*.log`（受 `dyn_pattern.trader.level` 控制）与 `Logs/Runner_*.log`（受 `root.level` 控制）——脚本**只选一套日志源读取，绝不混读双计**。`Logs/Trader` 可见 debug 需 `root` 与 `trader` 级别均为 debug；`Runner` 日志可见 debug 需 `root` 为 debug。
  - 当 level 非 debug（或 level 未知且日志无 debug 行）时，输出 **`INFO_DEBUG_TRADE_LOG_DISABLED`**，展示 journal 行数/手数统计，**退出码 0**，不写 `MISMATCH`、不 POST 告警。
  - 仅当 debug 探针可见且真实差异（手数差 > 1e-6 或 `journal rows < log fills`，可用 `--exact-rows` 强制笔数相等）才判 **`MISMATCH`**，**退出码 2**，并 POST `/wd/alert`（`"source":"reconcile_journals"`, `"project":"futu"`）。`--alert-url URL` 覆盖地址，`--alert-url ""` 关闭 POST；网络失败不影响非零退出码。
  - 日期对齐：夜盘 `h>=20` 归次日并跳过周末到周一（修复旧脚本 `d+1` 在月末/年末产生 `20261232` 的 bug），按 membin `_trading_date` 对齐（`--td` 可显式指定）。
  - 输出打印 stdout 并追加到 `<dist>/Logs/reconcile.log`（`--reconcile-log` 覆盖、`--no-reconcile-log` 关闭），写文件失败只告警不改退出码。

## 5. `scripts/convert_trades.py`（方向/时间/双写修复）

- **方向**：`TradeStruct._direct` 是仓位方向 `0=多,1=空`（`UftStraContext.cpp:215-216,264-265,335-336,384-385`），开/平两分支统一 `"LONG" if direct == 0 else "SHORT"`，`offset` 只决定 `action` 列 `OPEN`/`CLOSE`（开多 `LONG,OPEN`、平多 `LONG,CLOSE`、开空 `SHORT,OPEN`、平空 `SHORT,CLOSE`），与 `MonitorBridge` 及 `analyze_toxicity_markout.py:98` 契约一致。
- **时间**：`_trading_time` 实为 `TimeUtils::getLocalTimeNow()` 的 **Unix epoch 毫秒**（`UftStraContext.cpp:143` + `TimeUtils.hpp:87-89`），转 UTC+8 后取时分秒、日期取 `_trading_date` 输出 **14 位 `YYYYMMDDHHMMSS`**（并兼容 HHMMSSmmm/HHMMSS/HHMM 编码分支，绝不再多 `/100` 丢分钟）。
- **消除双写 lost-update**：默认输出同目录 **`trades_membin_reconcile.csv`**（临时文件 + `os.replace` 原子写），**绝不覆盖** C++ `MonitorBridge` 实时 append 的 `trades.csv`；只有显式 `--in-place`（仅限停机离线用）或显式第 2 个位置参数 `<out.csv>` 才写指定文件。无参调用按 `config.yaml` 活跃策略逐个生成各自对照文件（config 不可用时扫描 `generated/outputs/*/trade.membin` 并打印告警）；兼容 `<membin> [out.csv]` 位置参数。

## 6. 清场脚本 `esunny_cleanup/run_cleanup.sh` 与 `build.sh`

- `run_cleanup.sh`：
  - 内部调用包 `timeout -k 5s 120s`（`CLEANUP_TIMEOUT_SEC`/`CLEANUP_KILL_AFTER_SEC` 可调；`timeout` 不存在时打印警告并执行）。超时退出码 124 / SIGKILL 退出码 137 均非 0 → `SUCCESS!=1` → **fail-safe 退出 20，绝不自动重启 Runner**。
  - `--restart` 仍需人工显式传且在 `SUCCESS==1` 后才执行；`--mode clean` 只按显式 `--spec` 执行。**按用户裁定不加柜台净仓==membin 持仓匹配硬闸**。人工流程：先 `--mode check`（可加 `--stop-runner` 授权短暂停机）只读核对柜台净仓，再人工决定 `--mode clean --spec ...`。
- `build.sh`（保留 `git archive 26f7b758` 隔离头文件编译）：
  - **删除错误的 `nm -D quoteInsertRfq` 预检**（`quoteInsertRfq` 是 `ITraderApi` 末尾追加虚函数，工具只调旧槽不受影响，且导出符号存在与否不证明 vtable 对齐）。
  - **真实风险方向是工具 `ITraderSpi` vtable 槽数 vs 插件回调槽**：`ITraderSpi` slot 18（偏移 `0x90`）是 `onRtnRfq`（19 槽 vs 基线 `26f7b758` 18 槽）。若工具 SPI 只有 18 槽而运行插件 `OnRtnEnquiry` 调 slot 18 → 越界取函数指针段错误。
  - `precheck_spi_abi` 提取 `class ITraderSpi` 块统计 virtual 槽数与 `onRtnRfq`，并用 `strings` 检查 `libTraderEsunny.so` 是否含 RFQ 版 `OnRtnEnquiry id=` 特征串（`TraderEsunny.cpp:2312-2314` 紧邻 `m_Sink->onRtnRfq`；基线 `26f7b758` 的 `OnRtnEnquiry` 为空函数无此串，stripped 二进制同样适用），另附 `objdump` 旁证计数。两者不一致拒绝 build（exit 2，除非人工核实后 `FORCE=1`）。
  - 单测钩子：`ES_CLEAN_LIB_ONLY=1` source 只加载函数。

## 7. 构建与发布 `build_futu_release.sh`

```bash
# 仅打包到空 staging 目录（构建机本地执行；--workdir 必须在非 /mnt 原生 fs）
./scripts/deployment/build_futu_release.sh --workdir /root/wt_rel_build --out /root/pkg_futu_$(date +%Y%m%d) --jobs 2

# 可选：停机状态下原子部署到目标自包含目录（仍需人工随后启动与验收）
./scripts/deployment/build_futu_release.sh --workdir /root/wt_rel_build --out /root/pkg_futu_2 \
  --deploy-dist /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu --confirm-stopped-deploy
```

- `--workdir` 在 `/mnt/` 下（mkdir 前先字符串拦截）或文件系统为 `drvfs/9p/fuse` 直接退出 2；`--out` 必须不存在或为空目录，绝不原地覆盖 `$DIST`。
- `rsync -a --delete --exclude='build_*' --exclude='build' src/` 后 `cmake ... -DCMAKE_BUILD_TYPE=Release`，按目标顺序构建 `WtUftCore TraderEsunny ParserEsunny TraderCTP ParserCTP WtFutuCore WtUftRunner`（后两者 CTP 库是为了满足 `WtUftRunner` POST_BUILD 拷贝 `libTraderCTP.so`/`libParserCTP.so` 的需要，`src/WtUftRunner/CMakeLists.txt:58-65`）。
- 包内布局与生产 `$DIST` 相对路径一致：`WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`traders/libTraderEsunny.so`、`parsers/libParserEsunny.so`。有 `patchelf` 时把包内 `.so` RPATH 设为 `$ORIGIN:$ORIGIN/..`，没有则警告跳过并记入 manifest。
- `manifest.json` + `MANIFEST.md`：git commit/dirty、构建时间、编译器版本、CXXFLAGS、5 件套 sha256 与映射/源路径、`_ZTV`/`sizeof` ABI 说明，以及红字警告：**不可分单库回滚/混用：策略 `UftStrategy` vtable 含 `on_cancel_reject` 中间槽、含 RFQ `libTraderEsunny.so` 不可配旧 `libWtUftCore.so`**。
- `--deploy-dist` 必须同时传 `--confirm-stopped-deploy`（否则在编译前就拒绝）；部署时复查两次 `pgrep -x WtUftRunner` 为空，旧文件备份到 `bak_<时间戳>/`，新文件复制到目标同目录 `.new_release.$$` 再 `mv -f` 原子替换（绝不原地覆盖 inode），**不自动启动 Runner**。

## 8. 废弃脚本默认硬阻断、守护与启动包装

- `deploy-futu.sh`：
  - 默认直接 `exit 1`（提示旧 `bin/lib/conf` 布局废弃、非原子覆盖，禁止用于自包含 `dist/WtRunnerFutu`）；`--i-know-legacy` 也**必须显式环境变量 `SSHPASS` 提供密码**并强制 Release，且打印非原子覆盖警告。
  - 明文生产密码已全部删除（`grep -c 'Clx@' deploy-futu.sh` 为 0）；用数组 `SSH_AUTH=(sshpass -e)` 与 `run_ssh` 函数修复原 `SSHPASS="sshpass -p '$REMOTE_PASS'"` 单引号嵌套错误，密码不进 `ps` 命令行。
  - **凭据轮换提醒**：明文密码曾进入仓库与历史提交，仅从脚本删除不等于历史泄露消除——相关 SSH 密码应立即在服务器侧轮换，日常优先使用 SSH 密钥。
- `manage_linux.sh`：默认直接 `exit 1`（说明会优先拷 Debug、`make || true` 吞错、`rm -rf parsers/traders` 改软链毁自包含布局）；传 `--i-know-deprecated` 才进历史分支，且 4 处 `make ... || true` 已全部改为失败即退出（保留原 `set -e`，不加 `pipefail` 避免原有 `find | head` 管道在 `set -e` 下 SIGPIPE 误中断）。
- `wt_runner_start.sh`：`cd "$SCRIPT_DIR"` 后 `export TZ=CST-8`；`LD_LIBRARY_PATH` 将根目录 `$SCRIPT_DIR` 放在最前（`uft` 之前）并注释警示**不要把旧版 `libWtUftCore.so` 放进 `uft/` 遮蔽根目录引擎库**（`uft/` 只放策略插件 `libWtFutuCore.so`）。
- `futu_ui_guard.sh`：
  - `PORT` 优先读 `WTFUTU_LISTEN_PORT`（与 `main.py`/`start_ui.sh` 统一），兼容 `WTFUTU_UI_PORT`，默认 **`8080`**（无 `:8003` fallback）；
  - 连续重启失败达阈值（默认 5，`WTFUTU_GUARD_MAX_FAILS` 可调）时暂停自愈并 POST `/wd/alert`（`"source":"futu_ui_guard"`, `"project":"futu"`），后续按 `REPEAT_SEC`（默认 1800s）节流复读，不再静默停摆。

## 9. 本地测试

```bash
bash -n scripts/deployment/*.sh scripts/deployment/esunny_cleanup/*.sh
python3 -m py_compile scripts/convert_trades.py scripts/deployment/*.py
python3 scripts/deployment/tests/test_ops_scripts.py -v
```

测试全部使用 `tempfile.TemporaryDirectory()`、`BASH_ENV`/`PATH` mock 命令、内存假 `ITraderSpi` 头/特征串文件和 `127.0.0.1` 随机端口 `http.server` 线程接收 POST；**不碰真实 crontab、真实 Runner/Esunny 进程、真实远端 SSH 或公网网络，绝不运行 `esunny_cleanup`**。
