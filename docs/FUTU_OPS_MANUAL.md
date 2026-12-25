# WtFutuCore 期货做市部署与运维手册

> 适用对象：基于 WonderTrader UFT 引擎（`WtUftRunner`）+ `WtFutuCore` 插件（`libWtFutuCore.so`）的期货做市生产系统。
> 期权做市系统（`WtRunnerOption`）另有专属手册：[`OPTION_OPS_MANUAL.md`](OPTION_OPS_MANUAL.md)，**两者部署目录、进程与配置严禁混淆**。
>
> 配套文档：
> - 项目详细介绍（架构/模块/数据流/业务语义）：[`../src/WtFutuCore/README.md`](../src/WtFutuCore/README.md)
> - 参数逐键说明（config / coordinator / hotparams / spread_arbitrage / 审计）：[`../src/WtFutuCore/CONFIG.md`](../src/WtFutuCore/CONFIG.md)
> - 撤单被拒契约与 Esunny 修复背景：[`CANCEL_REJECT_CONTRACT_PLAN_2026-12-20.md`](CANCEL_REJECT_CONTRACT_PLAN_2026-12-20.md)、[`ESUNNY_INTEGRATION_STATUS_2026-12-20.md`](ESUNNY_INTEGRATION_STATUS_2026-12-20.md)
> - 变更流水与历史事故复盘档案：`../src/WtFutuCore/AGENTS.md`（检索用，日常运维以本手册为准）

**最后核对日期：2026-12-22（与线上实测核对一致）**

---

## 1. 生产拓扑与关键文件

### 1.1 部署形态：自包含单目录

生产主机：`ubuntu@129.211.5.54`。
生产目录（全部运行文件自包含于此目录，不再依赖外层 `dist/` 散落文件）：

```
/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu/
├── WtUftRunner                  # 宿主可执行程序
├── start.sh                     # 启动包装（exec WtUftRunner -c config.yaml -l logcfg.yaml；与仓库 scripts/deployment/wt_runner_start.sh 同步）
├── config.yaml                  # 主配置（basefiles / parsers / traders / strategies 列表）
├── tdtraders.yaml               # 交易通道（TraderEsunny，易盛仿真/实盘账户）
├── mdparsers.yaml               # 行情源（ParserEsunny）
├── logcfg.yaml                  # WTSLogger 异步日志配置
├── coordinator_ma.yaml          # MA 策略模块配置（coordinatorConfig）
├── coordinator_ec.yaml          # EC 策略模块配置
├── coordinator.yaml             # 历史/ao 默认 coordinator（ao 当前未启用）
├── generated/param_store/       # 热参新内核自管存储：hotparam_state_<sid>.json（重启权威快照）、
│   │                          #   hotparam_audit_<sid>.jsonl（审计流水）、<sid>/history/v_<version>.json（最近50版本）
│   └── presets/                 # 场景套参 yaml（被动一次性读取，绝不监听）
├── spread_arbitrage_ec.yaml     # EC 跨期套利配置（启用套利时加载）
├── spread_arbitrage_ma.yaml     # MA 套利配置文件（当前 MA 为纯做市 useSpreadArbitrage 关闭，不加载、不进审计）
├── libWtUftCore.so              # UFT 引擎库
├── libWtShareHelper.so          # 共享基础库（提供 WTSVariant/WTSLogger 等符号）
├── libWtMsgQue.so               # 消息队列库（须在 Runner 工作目录或 LD_LIBRARY_PATH 内）
├── uft/
│   └── libWtFutuCore.so         # 期货做市策略插件（最常发布对象）
├── parsers/libParserEsunny.so
├── traders/libTraderEsunny.so
├── common/                      # sessions/commodities/contracts/holiday/hots/seconds 等基础数据 json
├── generated/outputs/<策略id>/  # position.membin / order.membin / trade.membin / round.membin 及风控持久化
└── Logs/                        # 文件日志（Runner_*.log、Strategy/、Parser/、Trader/、bilateral_stats_*.log、channel_watchdog.log）
```

**防双跑铁律**：外层 `dist/config.yaml` 与 `dist/start.sh` 已改名禁用；启动统一走 `dist/monitor/wt_restart.sh`，不要手工在外层目录拉第二个 `WtUftRunner`。

### 1.2 策略清单与交易时段

| 策略 id | 状态（`config.yaml`） | 合约 / `anchorCode` | 主要配置文件 | 时段要点 |
|---|---|---|---|---|
| `futu_mm_ma_live` | `active: true` | `CZCE.MA701`（anchor）/ `CZCE.MA705` | `coordinator_ma.yaml` | 夜盘 21:00–23:00；closeout `nightMinutesBefore: 2` → **22:58** 触发平仓，完成后暂停报价至 23:00 |
| `futu_mm_ec_live` | `active: true` | `INE.ec2701`（anchor）/ `INE.ec2612` | `coordinator_ec.yaml`、`spread_arbitrage_ec.yaml` | 仅日盘/相应 INE 时段（按交易所 session 表） |
| `futu_mm_ao_live` | `active: false` | `SHFE.ao2701`（anchor）/ `SHFE.ao2612` | `coordinator.yaml` | 2026-12-07 起停用（SimNow ErrorID=75 封禁史 / 易盛测试行情源无 AO 供给）。其旧 `position.membin` 留有停用前残留簿记，**不影响线上**，恢复须另行评审 |

**账户共享与账簿边界（用户裁定，勿当 bug 改）**：
- 两个活跃子策略共享同一个 Esunny 资金账户/交易通道，但各自持仓风险按**各自本地持仓**（`position.membin` / `stra_get_local_position`）独立计算。
- 做市与套利统一组合盈亏属设计意图；日亏含隔夜跳空、日初峰值从 0 起算合理。
- **禁止**用 `pre_settle` 静默替代缺失的 `pre_close` 作为日亏基准；缺失昨收时显式告警（`CLOSE_BASIS_MISSING`）并将日亏/回撤降级 `REVERSIBLE`，不在失真基准上强平。

### 1.3 外部监控脚本与定时任务（`crontab -l`）

监控脚本目录：`/home/ubuntu/projects/wondertrader/dist/monitor`（其 `data.db` 已指向 `dist/WtRunnerFutu`）。

当前期货相关 crontab（与期权行区分）：

```cron
# 期货（交易日 08:40 / 20:40 定时重启；连续 3 个值守窗登录失败会自动注释自身行防封禁续期）
40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh >> /home/ubuntu/projects/wondertrader/dist/monitor/logs/wt_restart.log 2>&1
40 20 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh >> /home/ubuntu/projects/wondertrader/dist/monitor/logs/wt_restart.log 2>&1
# 期货通道/静默监控（每 2 分钟；只告警不自动重启）
*/2 * * * 1-5 bash /home/ubuntu/projects/wondertrader/dist/monitor/channel_watchdog.sh >> /dev/null 2>&1
# FutuConsole Web UI 中间件进程守护（2026-12-23 上线，只重启 UI :8080 进程，绝不影响 Runner）
*/2 * * * * bash /home/ubuntu/projects/wondertrader/dist/monitor/futu_ui_guard.sh >> /dev/null 2>&1

# 以下为期权脚本（不要误当作期货任务修改/删除）:
#   channel_watchdog_option.sh (*/2)、wt_restart_option.sh (08:40/20:40)、wt_update_contracts.sh (08:25/20:25，期权合约库更新)
```

日志入口：
- **nohup/控制台主日志软链**：`/tmp/wt_uft_cron_restart.log`（指向当次独立的 `/tmp/wt_uft_cron_restart_YYYYmmdd_HHMMSS_<pid>.log`，重启不再互相截断）。
- **告警落盘**：`dist/WtRunnerFutu/Logs/channel_watchdog.log`、`dist/monitor/logs/`。
- `channel_watchdog.sh` 时段内行情/管线探针时段为 `09:00–11:30 / 13:30–15:00 / 21:00–22:55`（周六全天休、周日晚 `21:00–22:55` 按周一交易日夜盘窗口进入时段监控；注：现有 crontab `1-5` 周六/周日不触发 cron，若需周日晚自动触发须人工把该行 cron 星期域改为 `1-5,7`）。登录态 `TD-DEAD` 与 `CLOSEOUT_FAILED_FINAL` 不受 `in_session` 早退吞掉；`NO-PROCESS` 进程死亡检测在值守窗（工作日 08:50–15:05 / 20:50–22:55，周日晚 20:50–22:55）运行，避开 08:40/20:40 重启与 20:00–20:42 计划维护窗。告警统一推 FutuConsole `:8080` `/wd/alert` + `Logs/channel_watchdog.log` + syslog。

---

## 2. 日常巡检（1 分钟健康检查）

在**运维终端**执行（只读，不触碰交易会话）：

```bash
D=/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu
LOG=/tmp/wt_uft_cron_restart.log

# 1) 进程单实例检查（推荐 pgrep -x 精确进程名；不要在 ssh 内联双引号里写 pgrep -f 匹配长字符串，会匹配到自身 shell 自杀断连）
pgrep -x -c WtUftRunner    # 期望 = 1；为 0 或 >1 均需处置

# 2) 本地账本持仓（只读 membin，不与柜台会话互踢）
python3 /home/ubuntu/projects/wondertrader/dist/monitor/read_position_membin.py

# 3) 最新启动登录、通道就绪与风控状态
grep -E "登录成功|Login succeed|channel ready|TRADING_HALTED|LOSS_CRITICAL|CLOSEOUT_COMPLETED" $LOG | tail -15

# 4) 启动配置审计（健康口径：全部 unknown=0 read_missing=0）
grep "\[CONFIG-AUDIT\] tag=" $LOG | tail -10

# 5) 报价参数生效值与来源
grep "FutuHotParam\[" $LOG | grep "Effective" | tail -8

# 6) 账实抽查：柜台周期重查（position updated，默认约每 10min 一次）对照本地 net
grep "position updated" $LOG | tail -8

# 7) 配置/审计异常关键词扫描（近期）
grep -E "CONFIG-AUDIT.*(unknown=[1-9]|read_missing=[1-9])|HOTPARAM-CHECK|registered but NEVER applied" $LOG | tail -10
```

**正常基线特征**：
- `pgrep -x -c WtUftRunner` = `1`；
- `[CONFIG-AUDIT] tag=startup` 覆盖当前活跃源：`./coordinator_ec.yaml`、`./coordinator_ma.yaml`、`config.yaml@futu_mm_ec_live`、`config.yaml@futu_mm_ma_live`、`spread_arbitrage.yaml[./spread_arbitrage_ec.yaml]`（共 5 个源；MA 未加载 `spread_arbitrage_ma.yaml` 故无其条目属正常），全部 `unknown=0 read_missing=0`；
- 启动日志有 `pos_bod re-anchored after position sync`（持仓恢复后重锚成功标志）；
- 22:58 后 MA 出现 `CLOSEOUT_COMPLETED` 与 `Night session closeout completed, holding quoting paused until night close 2300` 属正常行为，不是故障。

---

## 3. 编译与发布 SOP

### 3.1 铁律（每次发布前自查）

1. **只在 Linux 原生文件系统做发布构建**：严禁在 `/mnt/d`（WSL drvfs）直接增量 make——drvfs mtime 不可靠会导致混合布局 `.o` 引发玄学运行时故障。同步到 Linux 原生目录（如 `~/wt_src`，构建目录 `~/build/u2rel`）再编译。
2. **构建树与线上基线对齐，严禁混入未批准的期权 RFQ 提交**：
   - 期货生产框架基线钉在 **`26f7b758`**（`Includes/`、`WtCore/`、`TraderEsunny/`、`ParserEsunny/` 等框架目录，以及 `ITraderApi.h`）。
   - 期权团队后续在 `ITraderApi.h` 新增了 RFQ 虚函数——**绝不可**把这些头文件/`TraderEsunny` 改动混入期货生产构建，否则虚表/类布局与线上 `libTraderEsunny.so`、`WtUftRunner` 错位。
   - `git archive <ref> <dir>` **不会删除**目标目录中该 ref 之后才新增的文件！重置框架目录到基线时须先 `rm -rf ~/wt_src/<dir>` 再解包，并确保该 ref 后新增的文件已清除。
3. **GLOB 刷新**：CMake 使用 `file(GLOB ...)` 收集源文件，新增/删除 `.cpp` 后必须重跑一次 `cmake ~/wt_src -B ~/build/u2rel -DCMAKE_BUILD_TYPE=Release`。
4. **公共头文件改动必须同步重编测试二进制再跑回归**：`ContractState` / `TickData` 等布局变动后，`.so` 与旧测试二进制 ABI 不同步会出现假阳性/假阴性。
5. ** ABI 成对部署规则**：
   - 仅改策略实现（`src/WtFutuCore/*.cpp` 内部逻辑）：只需替换 `uft/libWtFutuCore.so`。
   - 改动 `WtUftCore` 源码（类布局未变）：替换 `libWtUftCore.so` 并按需同批构建测试。
   - 改动 `Includes/` 接口、虚函数、`TraderAdapter` 成员布局：必须同树重编并**成对部署** `WtUftRunner` 主程序 + `libWtUftCore.so`（+ 对应插件），严禁只换其一。
6. **配置严禁整文件用本地模板盲盖线上**：线上 `config.yaml`、`coordinator_*.yaml` 为生产静态配置权威；本地 `src/WtFutuCore/config/` 只是样例。改配置只按单键增量合并并 diff 确认。
7. **绝不并行开同账号交易会话查持仓**：在 Runner 运行时另开 Esunny 交易查询程序会互踢交易通道。只读核对本地账用 `read_position_membin.py`；需要柜台查询必须停 Runner 后用 `esunny_cleanup`（见 §6.4）。

### 3.2 标准构建与单测步骤（WSL 原生构建环境）

```bash
# 1) 源码同步到 Linux 原生树（框架目录已按 §3.1 钉在基线 26f7b758；策略目录直接同步）
rsync -a src/WtFutuCore/ ~/wt_src/WtFutuCore/
# 新增/修改的测试文件单独拷贝（不要无差别把含期权改动的框架头同步进去）
cp src/TestUnits/test_per_contract_params.cpp ~/wt_src/TestUnits/

# 2) 重配 cmake（GLOB 已带 CONFIGURE_DEPENDS）并编译三测试目标（共享机器建议 -j2）
cmake ~/wt_src -B ~/build/u2rel -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build/u2rel --target WtFutuCore TestUnits TestUnitsCore TestUnitsUft -j2

# 3) 跑测试（main.cpp 已改为仅 TTY 才等待回车，非 TTY / < /dev/null 立即退出不挂住；仍建议 < /dev/null 显式）
# 注意：改了类布局头文件后必须全量重编受影响库（暖缓存 .o 与头文件混布局会出现假错位/段错误）
cd ~/build/u2rel/build_x64/Release/bin
timeout 600 ./TestUnits/TestUnits < /dev/null
timeout 120 ./TestUnits/TestUnitsCore < /dev/null
timeout 60  ./TestUnits/TestUnitsUft < /dev/null
```

测试拆分与基线（2026-12-23 Wave 1-Ops 治理后）：
- **ODR 隔离**：`WtCore`（STATIC 库，含 `wtp::TraderAdapter` 强符号）已从 `TestUnits` 移除——`TestUnits` 链 `WtFutuCore + WtUftCore`（用 `nm -D --defined-only .../TestUnits | grep TraderAdapter` 检查无 `T` 强符号定义）；`test_cancel_reject_contract.cpp` 与 `test_quote_gateway_decoupling.cpp` 连同 `EsunnyQuoteState.cpp` 移入独立目标 **`TestUnitsCore`**（链 `WtCore WTSTools WTSUtils WtShareHelper`，不链 `WtUftCore`/`WtFutuCore`）；`TestUnitsUft` 仍专测 UFT `TraderAdapter`。
- **已实测基线**：本沙箱源快照实测 `TestUnits` 290 跑 / **289 通过**（唯一失败为已知框架 bug **`test_session.test_allday`**，含 `KNOWN-FRAMEWORK-BUG` trace，保留原断言）；`TestUnitsCore` **52/52 通过**；`TestUnitsUft` **20/20 通过**；三个二进制均 **0 个 SKIPPED**。合入主树新增测试文件后总数相应增加，验收判据是**除 `test_session.test_allday` 外全部通过、0 SKIPPED**（`test_theta_grid` 已改为合成确定性数据真实驱动，禁止再用 `printf("[ SKIPPED ]"); return;` 缺文件假 PASS）。
- 若失败集合超出上述基线，**先查明原因，不得带伤发布**。

### 3.3 上传、原子替换与重启

```bash
B=~/build/u2rel/build_x64/Release/bin
D=/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu

# 1) 远端先备份（带用途后缀），再上传到同目录 .new 暂存文件（不中断旧进程）
sshpass -p '密码' ssh -o StrictHostKeyChecking=no ubuntu@129.211.5.54 \
  "cp -a $D/uft/libWtFutuCore.so $D/uft/libWtFutuCore.so.bak_$(date +%Y%m%d)_<用途>"
sshpass -p '密码' scp -q $B/WtUftRunner/futu/libWtFutuCore.so ubuntu@129.211.5.54:$D/uft/libWtFutuCore.so.new

# 2) md5 双端比对一致后 mv 原子替换
# 本地 md5sum $B/... 与远端 md5sum $D/uft/libWtFutuCore.so.new 必须一致
mv $D/uft/libWtFutuCore.so.new $D/uft/libWtFutuCore.so   # 在远端执行

# 3) 用值守脚本重启（自带旧进程清理、独立 nohup 日志、登录检测）
bash /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh
```

> 若本次同时需要更新仓库托管的运维脚本（`wt_restart.sh`/`channel_watchdog.sh`/`start.sh` 等），先跑 `scripts/deployment/sync_ops_scripts.sh`（见 §7），它只更新脚本文件本身、不重启进程；随后再执行 `wt_restart.sh`。

### 3.4 上线后验收清单（5 项全绿才算完成）

1. `pgrep -x -c WtUftRunner` = `1`，`wt_restart.sh` 输出 `登录成功`。
2. 日志出现各活跃合约 `pos_bod re-anchored after position sync`，且 `pos_bod` 与预期本地仓一致。
3. `[CONFIG-AUDIT] tag=startup` 全部 `unknown=0 read_missing=0`（新增配置键但忘了读取点时会出现 `unknown>0` 或白名单缺失告警，须当场处理）。
4. `grep -E "TRADING_HALTED|LOSS_CRITICAL" /tmp/wt_uft_cron_restart.log` 无新增异常停机（若出现，按 §6.2 处理，严禁盲目反复重启）。
5. 抽查 `Effective` 行的报价参数值与来源标签符合预期（见 §4）。

---

## 4. 参数修改 SOP（UI 主导热参 · JSON 快照持久化 · CLI 后备）

> **当前唯一热参模型**：**FutuConsole 热参工作台 UI 主导 + 策略自管 JSON 快照持久化 + 本地应急 CLI 后备（共用同一执行器）**。
> 旧方案（`hotparams_*.yaml` watcher、`sync_param` 共享内存输入、`FutuHotParamWatcher`、`hotparamsFile` 配置键、yaml 种子导入、回退开关 `legacyFileWatcher`）**已在代码与配置中彻底删除下线，无任何回退开关或双轨逻辑**。
> - **静态 `config.yaml`（quoting 等）仍是基线**，改静态参数需重启；重启时默认从 JSON 快照恢复覆盖项（`restorePersisted`）。
> - **回测只走静态配置**：不读快照、不启动写盘线程。

参数逐键范围见 [`../src/WtFutuCore/CONFIG.md`](../src/WtFutuCore/CONFIG.md)。设计定稿与延迟测算见
[`../src/WtFutuCore/docs/design/FUTU_HOTPARAM_REDESIGN_2026-12-23.md`](../src/WtFutuCore/docs/design/FUTU_HOTPARAM_REDESIGN_2026-12-23.md)。

### 4.1 报价参数四层优先级（运行态）

对某合约的 `base_spread` 和 `base_qty` **分别独立**取：

```
1. per-合约显式覆盖（UI/CLI 设置的 base_spread.<code> / base_qty.<code>，存于当前内存与 JSON 快照 per_contract 段）
2. per-合约静态配置（config.yaml contracts[].baseSpread / baseQty）
3. 全局热参当前值（含 UI/CLI 覆盖的全局 base_spread / base_qty）
4. 全局静态配置（config.yaml quoting.baseSpread / baseQty）
```

- **边界单一来源**：24 个热参键范围统一在 `FutuHotParamLive.cpp::hotLiveSpecs()`（旧解析器也引用同表）。`base_spread` 为 `param_spec` `[0.5, 20]` ticks，`base_qty` 为 `(0, 100]` 手。
- **来源标签真实化**：`contract-hotparam`（当前有合约覆盖）/ `contract-config`（无覆盖但有合约静态）/ `global-hotparam`（全局键有显式覆盖）/ `global-config`（全局未覆盖）。直接反映内存权威状态，不再受文件残留影响。
- **快照防“遮蔽 config”设计**：快照 `fixed` 段**只写被显式覆盖的键**（`overridden=1`）。未被覆盖的键在重启时仍跟随最新 `config.yaml` 静态基线——不像期权全局键 `PARAMRESET` 不支持导致永久压死 config。
- **静态基线哨兵说明**：线上 `config.yaml` 静态 `protect_ticks` 若为 `-1`，回落静态基线时允许恢复 `-1`（静态原语义）；但显式 UI/CLI 热写 `protect_ticks` 必须 `>=0.5`（防静默关保护）。

### 4.2 配置项 `params.hotparam`（策略 params 下，共 5 个键）

| 键 | 默认 | 作用 |
|---|---|---|
| `controlEnabled` | `false` | 策略侧热参写总开关；线上已开 `true`（仍需独立 `controlToken` 双口令） |
| `controlToken` | `""` | 桥 `admin_auth` 独立写口令；`controlEnabled=true` 而它为空时**fail-closed 拒绝开写** |
| `restorePersisted` | `true` | 重启是否从 `generated/param_store/hotparam_state_<sid>.json`（或 `.bak`）恢复；`false` 则忽略快照回静态基线并把旧快照改名 `.bak` |
| `allowRiskHotUpdate` | `false` | 是否允许 `set_params` 直接写 `risk_tier=1` 参数（`max_delta`、`contract_max_delta`）。`false` 时直接 set 会被拒 `risk_forbidden`；但 **恢复基线/Undo/回滚** 这类显式恢复操作放行（以便清理历史遗留 `max_delta` 差异），且全部有 diff 预览/审计 |
| `stateDir` | `generated/param_store` | 快照、审计、history 存储目录（相对 Runner 工作目录） |

> UI 与中间件的写口令：`futu_ui.env`（0600）里的 `WTFUTU_CONTROL_TOKEN` 与策略 `params.hotparam.controlToken` 设为同一强随机串。
> 中间件 HTTP 写接口要求浏览器同时满足：有效查看 cookie + 请求头 `X-WT-Control-Token`（前端解锁后存在 tab 级 sessionStorage）；
> 中间件到策略桥另有独立 `writer_client` 长连接先 `auth` 再 `admin_auth`，与行情监控长连接物理隔离（写口令配错绝不影响行情监控）。

### 4.3 常用操作：UI 热参工作台（首选）

公网入口：`http://129.211.5.54:8080/?token=<查看口令>` → 点击顶部「**热参工作台**」页签（内网/本机亦为 `:8080`，如 `http://127.0.0.1:8080/`）。

1. **解锁写权限**：输入写口令（`controlToken`）点「解锁写权限」（验证通过后仅存当前浏览器 tab 的 `sessionStorage`，关 tab 即失效）；填「操作人」。
2. **修改参数**：在「全局热参」表或「per-合约报价覆盖」表修改数值——输入框**默认留空（`留空=不修改`），占位提示显示当前生效值**；只有填了新值的行会亮琥珀色并计入「待提交 N 项」。可多行一起改（未提交前 1Hz 推送不会覆盖已填或正在聚焦的输入框），然后点「**提交执行变更**」；改错想重填点「清空待提交输入」。
3. **预览与确认**：系统自动先做 **dry-run**（绝不改状态）弹出 `old → new` 差异与交叉复查 WARN 提示，确认原因非空后点「确认执行」。
4. **确认语义**：策略在 `_cb_mtx` 内完成 刷组件 + **组件回读校验** 后才返回 `ok:true`（若回读不一致自动回滚并报错）；页签顶部显示 `v<内存版本> · 已落盘 v<落盘版本>` 与 `锁内耗时 last/max µs`。版本与落盘版本号不一致超过 2 秒会亮红告警。
5. **常备按钮**：「恢复基线」（单键，支持全局与合约键）、「Undo 撤销上一批」（上一批为 Undo 时按钮自动变为「Redo 重做」）、「全部恢复基线」（二次确认弹窗列出全部差异）、「Undo/回滚」表内「恢复到此版本」（读 `history/v_<version>.json` 全量原子恢复，版本号继续递增不倒退）、「导出参数 YAML」「导入参数包」。

### 4.4 常用操作：应急本地 CLI（不经 Web，直连策略桥）

部署在 `/home/ubuntu/projects/wondertrader/dist/monitor/hotparam_cli.py`（源码 `scripts/deployment/hotparam_cli.py`，已加入 `sync_ops_scripts.sh`）。
**在服务器本地执行**；自动从 `config.yaml` 和 `futu_ui.env` 读取查看 token 与写口令，**无需在命令行手敲口令**（支持 `--label MA` / `--label EC` 或完整策略 id）。

```bash
C="python3 /home/ubuntu/projects/wondertrader/dist/monitor/hotparam_cli.py"

# 1) 查看当前生效热参、静态基线、覆盖状态、版本/落盘版本与锁内微秒耗时（只读）
$C show --label MA
$C show --label EC --json | head -40

# 2) 先 dry-run 预览（不生效、不需要 reason）
$C set --label MA base_spread=4.0 --dry-run

# 3) 正式批量改（必须带 --reason；同批原子生效，任一越界整批拒）
$C set --label MA base_spread=4.0 base_spread.CZCE.MA701=2.8 --reason "波动放大临时加宽" --actor ops

# 4) 误改撤回上一批 / 单键恢复基线 / 全部恢复基线
$C undo --label MA --reason "撤回上一步"
$C reset --label MA --keys base_spread,phi --reason "恢复两项基线"
$C reset --label MA --all --reason "全部恢复静态基线"

# 5) 回滚到指定历史版本 v12（读 generated/param_store/<sid>/history/v_12.json，产生新版本）
$C rollback --label MA --version 12 --reason "回滚到 v12"

# 6) 导出当前生效参数（格式与旧 hotparams yaml 完全兼容，可直接用于回测粘贴或回退旧版 .so）与导入参数包
$C export --label MA -o /tmp/ma_params.yaml
$C import --label MA /tmp/ma_params.yaml --dry-run
$C import --label MA /tmp/ma_params.yaml --reason "导入参数包"
```

CLI 退出码：`0` 成功；`1` 本地参数/用法/文件错误；`2` 策略业务拒绝（看输出 `code`/`message`）；`3` 连接或认证失败；`4` ack 超时（若超时，先 `show` 核对 `version` 再决定是否重试，防重发）。


### 4.6 重启/清场安全铁律（2026-12-23 13:30 事故复盘后强制纪律）

1. **严禁在交易时段边界（午休复开 13:30、早盘 09:00、10:30 段恢复）携带场内残留挂单重启 Runner**：Esunny 仿真柜台在午休等非连续时段会以 `85002` 拒绝撤单，旧单一旦在停机到重启的几秒空窗成交，新进程本地 `position.membin` 不包含这批成交，会造成**本地账本与柜台净仓背离**，并在错误库存下继续报单放大风险。
2. 标准安全重启窗口优先级：**15:00 收盘清场后 > 既定 08:40/20:40 非交易时段 cron > 其它时段（严禁未对账裸重启）**。
3. 任何非标准重启必须走完「四步对账闸」，任何一步不过绝不启动 Runner：
   - ① 停 `WtUftRunner` 并确认 `pgrep -x WtUftRunner` 为空（防与清理工具会话互踢）；
   - ② 确认柜台处于接受撤单状态后执行 `run_cleanup.sh --mode cancel --yes`（或需要清敞口时经人工授权用 `--mode clean`）；
   - ③ 再跑一次只读 `run_cleanup.sh --mode check`，确认 **`initial working orders = 0`** 且用 `read_position_membin.py` 核对**本地账本净仓 == 柜台净仓**（`CANCEL_OK` 只代表当前无挂单，不代表原挂单未成交，必须以③的持仓对比为准）；
   - ④ 本地账本落后/超前时先在停机下归档旧 `position.membin`（移入 `dist/backup/` 不删除）对齐后再启动。
4. 故障形态识别：策略日志出现成片的 `Order FAILED ... ErrCode:20018`（保证金/资金不足）并伴随策略显示持仓远小于 `[TraderEsunny] ... position updated` 时，说明本地库存账本小于柜台实仓，应立即停 Runner 保护（不动持仓）并排查重启前后是否发生了未入账成交。

### 4.5 静态固化与配置审计注意事项

- **把调好的热参固化为静态默认（让基线也跟过来）**：先从工作台/CLI 导出 YAML，把对应值写入 `config.yaml` 静态 `quoting` / `contracts[].baseSpread`（需维护窗口重启）。重启前若想清掉热参覆盖让静态值直接接管，执行「全部恢复基线」或临时把 `params.hotparam.restorePersisted: false` 重启一次（推荐用前者干净）。
- **改 yaml 为什么不生效排查**：在默认 live 模式下，改 `hotparams_*.yaml` 本来就不生效！运行态生效参数看 `hotparam_state_<sid>.json` 与 `hotparam_cli.py show --label`。若历史包袱太重想清掉快照回基线，用 UI「全部恢复基线」（保留 `restorePersisted=true` 更省心）或配置 `restorePersisted: false` 重启一次。
- **FutuConsole 多品种自动发现与上下线（2026-12-23 UI 复核改进）**：
  - 页面与中间件已**彻底移除「yaml 静态种子 / 配置对照」面板**及 `hotparams_*.yaml` 后台轮询/WS `yaml` 字段（yaml 已退出热更，不再在 UI 出现对照噪音）；「实时事件流」改为整行展示。
  - 中间件默认开启 `WTFUTU_AUTO_DISCOVER=1`（线上 `futu_ui.env` 的 `WTFUTU_BRIDGES` 已置空，避免 env 写死品种），每 `WTFUTU_DISCOVER_INTERVAL_SEC` 秒（默认 **8 秒**）自动读取主 `config.yaml` 中 `active: true` 且 `params.ui.enabled: true` 的 UFT 策略并并入/下线桥连接，**无需改 env、无需重启中间件**。
  - 新品种接入条件（配置侧一次配好，需重启 Runner 使策略桥监听生效）：① 策略 `active: true` ② `params.ui.enabled: true` ③ `params.ui.port` 分配唯一回环端口（如 8723，避开 8721/8722/8710）④ 配 `params.ui.token`（桥认证自动读取该策略自己的 token，不再要求所有策略共用同一 token）⑤ `params.hotparam` 同 MA/EC 模式（要开 UI 写则配 `controlEnabled: true` 与相同 `controlToken`）。
  - **品种标签规则**（中间件与 `hotparam_cli.py --label` 完全同源）：`params.ui.label` 显式配置 > `anchorCode` 品种字母大写（如 `CZCE.MA701→MA`、`INE.ec2701→EC`、`SHFE.ag2606→AG`）> 策略 `id` 非通用段。把 `active` 改为 `false` 或 `ui.enabled` 改为 `false` 并重启 Runner 后，中间件会在 8 秒内自动断开并移除该品种卡片。
  - **多品种安全护栏（第二轮 UI 对抗性复核补强，已上线）**：
  1. **config 半写/损坏不拆连接**：自动发现读取 `config.yaml` 失败、非字典结构或 `strategies.uft` 非列表时，本轮**跳过对齐、完整保留现有全部桥连接与状态**（绝不把解析失败当成“全部品种下线”）。只有解析出合法的 `uft` 列表（含合法空列表）才按列表增删连接。另外显式写在 env `WTFUTU_BRIDGES` 里的条目是“钉住项”，不受 config `active:false` 下线（线上已置空，纯 config 驱动）。
  2. **桥 sid 身份核验与隔离（防端口填错改错品种）**：中间件连接某端口后核对桥上来的 `hello.sid` 是否等于该策略在 `config.yaml` 里的 `id`。若不一致（比如把 MA 的 `ui.port` 误填成 EC 的 8722）：条目立即置红 `sid_mismatch`，**不缓存对方快照/参数状态、页面顶部红条告警、所有 HTTP 写请求返回 409 `sid_mismatch` 拒绝发送**。写连接 `on_frame` 为空操作（参数回执由客户端内部按 `cmd_seq` 解 Future），杜绝写连接旁路绕过 SID 隔离。
  3. **前端按 `sid` 选择目标和发请求**：选中品种与 POST/GET 参数请求目标以唯一 `sid` 定位（`label` 仅用于显示）；确认弹窗 meta 明示 `目标 sid` 与预览时间。两个策略重名标签发生重排或原品种下线时，不会把旧 label 自动认领成另一个策略。
  4. **CLI 端口与 sid 双保护**：`hotparam_cli.py` 对未配置 `params.ui.port` 的目标策略**不再默认回落 8721**（报错退出码 1，需显式 `--port`）；连接后先核对桥 `hello.sid` 与目标策略 `id` 是否一致，不一致直接退出码 3 中止（不发送 `admin_auth`、不发送任何写命令）。
  5. **数字输入 `badInput` 防呆**：`type=number` 输入 `-`/`1e` 等半截格式时浏览器 `value` 为空但 `validity.badInput=true`——前端识别为非法格式标红并拦截提交提示，绝不误判为“留空不修改”。
  6. **焦点与流程互斥**：输入框间点击切换有 1.2s 焦点宽限期（不会被 1Hz 重渲染吞掉点击）；`runWithPreview` 有全局互斥锁与单弹窗保护（连点不会并发跑两条预览/确认流）。
  7. **写口令错误精确提示与慢重试**：桥返回 `control_disabled`（策略写开关未开）与 `bad_token`（服务器与策略写口令不一致）在 HTTP 错误信息中明确区分；`bad_token` 时写连接按固定 30s 慢重试，不频繁刷连接。
- **多品种 UI 交互**：监控页策略卡片与筛选按钮按当前品种列表动态生成（品种下线自动清理失效筛选态，策略卡片自适应网格排列）；热参工作台顶部有**全品种概览横条**（每张卡显示品种状态点、版本/已落盘版本、显式覆盖项数，点击卡片即切换编辑目标），品种切换按钮也带覆盖计数徽标。**编辑仍按单个策略独立原子批执行**（各策略有各自的 `_cb_mtx` 与快照，不拼跨策略假原子事务；在确认弹窗里每次明确显示目标策略）。
- **`[CONFIG-AUDIT]` 源数量变化属正常**：旧模式把 `hotparams_ma.yaml` / `hotparams_ec.yaml` 注册为审计源（共 7 源）；新 live 模式不再读取它们作为运行态配置源（不调用 `logDriftSummary`），所以启动审计源为 **5 源**（`config.yaml@futu_mm_ma_live` 与 `config.yaml@futu_mm_ec_live` 两个 config 源 + 两个 coordinator 源 + EC 的 `spread_arbitrage` 源），全部应为 `unknown=0 read_missing=0`。
- **每日 cron `wt_restart.sh`（08:40 / 20:40）重启会自动保留 UI 热参**：默认 `restorePersisted: true` 使新进程从 `hotparam_state_<sid>.json` 恢复（日志 `restored_from_snapshot=true`），不再依赖 共享内存残留（`hotparams_*.yaml` 文件与共享内存通道已删除）。若某次维护确需全部回到静态基线重启，先在工作台点「全部恢复基线」，或临时把 `restorePersisted` 改为 `false` 重启一次（用完改回 `true`）。
- **回测不加载任何运行态热参**：回测 `is_backtest=true` 时新内核强制纯静态基线，不读 `hotparam_state`、不读 legacy yaml 种子、不启动写盘线程。仿真调到的好参数用于回测：先 `export` 导出扁平 YAML，把对应值放进回测 yaml 的静态 `quoting` / `contracts[]`（或手动一次性在回测 yaml 中合并，**不要**在回测路径依赖热参文件）。

---

## 5. 回滚 SOP

### 5.1 策略 `.so` 回滚

```bash
D=/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu
# 列出可用备份，选择发布前备份
ls -lt $D/uft/libWtFutuCore.so.bak_*
cp -a $D/uft/libWtFutuCore.so $D/uft/libWtFutuCore.so.bak_before_rollback
cp -a $D/uft/libWtFutuCore.so.bak_YYYYMMDD_<tag> $D/uft/libWtFutuCore.so.rollback
mv -f $D/uft/libWtFutuCore.so.rollback $D/uft/libWtFutuCore.so
bash /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh
```

若回滚涉及 `libWtUftCore.so` 或 `WtUftRunner`（类布局变更同批发布），必须将同批二进制一起还原，严禁跨批混用。
若回滚跨了配置结构变更，同时还原对应 `config.yaml` / `coordinator_*.yaml` 的 `.bak` 备份（单文件还原后 diff 确认）。

**回滚到旧版热参模型（2026-12-23 之前的 `libWtFutuCore.so`）时**：旧 `.so` 只认 `hotparams_*.yaml`（无 `legacyFileWatcher` 开关概念）。需先从归档目录恢复旧热参文件、再把当前生效参数导出到对应 `hotparams_*.yaml`，同时还原归档目录（如 `dist/backup/retired_hotparams_20261223_125640/`）里的旧 `config.yaml` 备份（去掉旧 `.so` 不认识的 `params.hotparam` 键以避免审计 unknown 告警），然后替换旧 `.so` 并重启。仅作极端回退预案，不属于当前运行路径：
```bash
D=/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu
# 当前 Runner 运行时只读导出当前生效参数备用（平格式与旧 hotparams yaml 兼容）：
python3 /home/ubuntu/projects/wondertrader/dist/monitor/hotparam_cli.py export --label MA -o /tmp/old_ma_hotparams.yaml
python3 /home/ubuntu/projects/wondertrader/dist/monitor/hotparam_cli.py export --label EC -o /tmp/old_ec_hotparams.yaml
# 停 Runner 后把 /tmp/old_*.yaml 放到 $D/hotparams_ma.yaml 与 $D/hotparams_ec.yaml，并按上面说明还原 config/.so 再启动
# 然后再按上面步骤还原旧 .so 并 wt_restart.sh（旧 .so 会忽略 config.yaml 里多出的 hotparam 块，仅审计打 unknown 提示，不影响交易）。
```

### 5.2 热参误改回滚

**无需重启，三选一（优先级从高到低）**：
1. **Undo 上一批**：UI 热参工作台点「Undo 撤销上一批」，或 CLI `hotparam_cli.py undo --label MA --reason "撤回误改"`（直接用内存快照回退，最快、零文件读取）；
2. **单键/合约恢复基线**：UI 行内点「恢复基线」，或 CLI `reset --label MA --keys base_spread,phi --reason "..."`；
3. **回滚到指定历史版本**：UI 审计表对应版本点「恢复到此版本」，或 CLI `rollback --label MA --version <N> --reason "..."`。
以上操作都是命令执行器原子批，组件刷完并回读校验后才返回 ok，同时原子写新快照与审计，无需重启 Runner。

---

## 6. 常见故障与应急处置 Runbook

### 6.1 进程不在 / 登录失败 / 封禁保护

- **现象**：`pgrep -x -c WtUftRunner` = 0，或 `wt_restart.sh` 报 `登录失败`。
- **查**：`/tmp/wt_uft_cron_restart.log` 最新一份日志尾部，搜 `Login failed` 及错误码（SimNow 封禁为 `ErrorID=75`）。
- **注意自动保护**：`wt_restart.sh` 连续 **3 个值守窗**登录失败会自动用 `# DISABLED-LOGINFAIL-...` 注释 crontab 中 `wt_restart.sh` 行，防止持续给封禁续期。
- **处置**：先确认柜台/网络状态；**人工确认解封或恢复后**，检查并恢复 crontab 被注释行（`crontab -e` 去掉 `# DISABLED-LOGINFAIL-...` 注释），清零 `/tmp/wt_restart_login_fail_count` 或手动执行一次 `wt_restart.sh` 验证登录成功。切勿写外部循环每分钟强拉进程刷登录失败。

### 6.2 停机（`TRADING_HALTED`）与日亏告警

区分三类，先看日志上下文，**严禁见停机就重启了事**：

1. `TRADING_HALTED: Trading halted (REVERSIBLE) ...`：可逆停机（如 delta-rate、流动性/持仓闸），满足恢复条件可自动 `checkAndRecover` 恢复。关注关联 `WARN/ERROR` 根因（如 `DAILY_LOSS critical ... -> downgraded to REVERSIBLE HALT` 表示昨收锚缺失，日亏被降级保护）。
2. `CLOSE_BASIS_MISSING`：昨收 `pre_close` 缺失（`preclose<=0`）而价格已有效——按用户裁定不在失真镜像基准上强平，日亏保持 REVERSIBLE 降级，每进程每日外送一次。若柜台/行情 `QPreClosingPrice` 恒为 0（易盛仿真部分时段字段缺省），该保护确保不会拿隔夜跳空错位值强平，但**也不要把它当正常状态长期忽视**，需记录并跟踪通道字段。
3. `TRADING_HALTED: Trading halted (IRREVERSIBLE)`：不可逆停机（真实日亏击穿或 arb EMERGENCY 等），不会自动恢复，随后会触发 `forceFlatAll`（对手价 FAK 强平）并撤做市单。
   - 停机期 Closeout 有让位保护（`closeout` 窗口内 `forceFlatAll` 让位 closeout 执行器，避免跨源双卖）。
   - 出现 `IRREVERSIBLE` 后先复盘触发前 1 分钟的 `LOSS_CRITICAL` 数值是否合理（例如是否持仓账实背离导致浮亏读数失真），再决定人工平仓或重启。**在重启前确保仓位问题已核实**，否则本地 `membin` 若与柜台背离，重启只是换账重新报价。

### 6.3 撤单被拒 / 下单错误计数 / 报价风暴

- `85002`（Order Insert Error 类柜台拒单）：已接入 `EsunnyOrderTracker` 与撤单被拒契约（撤单被拒统一走 `onTraderError` 且 `err.code == WEC_ORDERCANCEL`、`pData` 为带 WT usertag 的 `WTSEntrustAction*`）。真实拒单按计数/软触发清死单处理，不再动辄全局 ERROR 停机。
- `ORDER_RATE` 持续超阈：进入 `ERROR` 相位暂停，指数退避自探恢复（10s×2^n 上限 60s），不消耗风控恢复预算。若 `auto_resume` 风暴频繁，查网络/柜台拒单原因，不要继续放大报价量。

### 6.4 账实背离 / 旧进程孤儿挂单成交（P0 未上线前重点应急预案）

**背景（当前生产现状，P0 按用户要求暂缓）**：
以下四项**尚未在代码中实现**：① 启动/重启时清扫旧挂单；② 优雅停机自动撤单；③ `POSITION-DRIFT` 账实漂移实时告警；④ 账户层平仓量封顶。
因此**盘中重启后，旧进程残留在交易所的挂单可能继续成交**，造成柜台持仓与本地 `position.membin` 背离（2026-12-22 21:58 实证：旧单后续成交使柜台多出 MA701 多 21、MA705 多 22，而本地为 0）。

**识别特征**：
- 柜台周期日志 `position updated, long:...` 与 `read_position_membin.py` 输出的本地 net 差异持续扩大；
- 成交回报的 `usertag` 前缀（如 `wtp.trader_esunny.<旧时间随机段>`）不属于当前进程订单号段，`TraderAdapter` 不把它计入本地策略成交。

**标准处置流程（必须人工确认，禁止在 Runner 运行时执行）**：

1. **先只读摸本地底数**（Runner 运行时也可安全执行）：
   ```bash
   python3 /home/ubuntu/projects/wondertrader/dist/monitor/read_position_membin.py
   ```
   记录每个活跃策略各合约的 `net`（例如 MA701 本地 net=0、MA705 本地 net=0）。

2. **确定每个合约的目标净仓（TARGET_NET）**：
   为了清场后“柜台 == 本地 `membin`”且**不篡改 `position.membin` 文件**，目标净仓设为第 1 步读到的本地 `net`（若本地多仓合约 net=+3，就让柜台也变成 +3；若本地 net=0，就平到 0）。EC 等其他未背离合约不要写进 `--spec`，就不会被动仓。

3. **用 `run_cleanup.sh` 一键安全编排**（部署于 `/home/ubuntu/projects/wondertrader/dist/monitor/esunny_cleanup/`）：
   - 参考价获取：先从 Runner 最近日志取该合约最新价（如 `grep -oE "CZCE.MA701.*mid=[0-9.]+" /tmp/wt_uft_cron_restart.log | tail -1`），取整作为参考价填入 `--spec`（限价保护会自动 `±40 ticks` 兜底，按盘口最优价 FAK 成交）。
   - 执行（例：MA701 本地 0、MA705 本地 0，参考价分别约 3426 / 2988）：
     ```bash
     cd /home/ubuntu/projects/wondertrader/dist/monitor/esunny_cleanup
     ./run_cleanup.sh --mode clean --stop-runner --restart --yes \
         --spec CZCE.MA701:3426:0 --spec CZCE.MA705:2988:0
     ```
   - 脚本行为保证：
     - 显式按 PID 停 `WtUftRunner`（用 `pgrep -x WtUftRunner`，不用会误伤自身 shell 的 `pkill -f` 模式），确认进程退出后才连 Esunny；
     - 先**全账户撤光在场挂单**（含旧进程孤儿挂单），**未确认挂单为 0 绝不进入平仓步骤**；
     - 平仓只用纯平仓单（平昨 `WOT_CLOSE`、平今 `WOT_CLOSETODAY`），不会开出反向新仓；每轮先撤目标合约自身在途单并刷新持仓快照再算差额，避免超平；
     - 只有输出 `CLEAN_OK` 且退出码为 0 时才执行 `wt_restart.sh` 重启；否则把 Runner 留在停机状态并在 `/tmp/es_cleanup_runs/` 留完整日志供人工接手。
   - 只想撤单不想平仓（例如决定保留现有柜台仓位过夜观察）用 `--mode cancel --stop-runner --restart --yes`（注意：只撤不平仓后，若柜台与本地仍不等，策略重启后仍按本地簿记运行，背离不会自动消失！）。

4. **重启后复核**：重跑 `read_position_membin.py` 并查日志新一轮 `position updated` 与 `pos_bod re-anchored` 确认账实一致、无 `TRADING_HALTED`。

### 6.5 仓库脚本与应急工具的同步纪律

- 运维脚本权威源已收入仓库 `scripts/deployment/`，线上 `dist/monitor/` 和 `dist/WtRunnerFutu/` 下的对应文件为部署副本。**以后改脚本先改仓库，再用 `sync_ops_scripts.sh` 发布**，避免线上热改几个月后仓库版本落后失真。
- 清场工具目录在远端 `dist/monitor/esunny_cleanup/` 永久保存（不要只放在 `/tmp`，机器重启 `/tmp` 可能被清理）。

---

## 7. 运维脚本仓库 ↔ 线上对照表

| 仓库源文件 | 线上部署路径 | 用途 | 同步方式 |
|---|---|---|---|
| `scripts/deployment/wt_restart.sh` | `dist/monitor/wt_restart.sh` | 定时/手动重启，登录检测，连续 3 窗失败自动停 crontab 值守行 | `sync_ops_scripts.sh` |
| `scripts/deployment/channel_watchdog.sh` | `dist/monitor/channel_watchdog.sh` | settlement 卡死(仅 CTP)/管线静默/行情心跳/登录态(TD-DEAD)/进程死亡/closeout 终态/ERROR-PAUSED 停报告警（FutuConsole `:8080` `/wd/alert` + `Logs/channel_watchdog.log` + syslog） | `sync_ops_scripts.sh` |
| `scripts/deployment/wt_runner_start.sh` | `dist/WtRunnerFutu/start.sh` | 自包含目录启动包装（设置 `LD_LIBRARY_PATH` 并 `exec WtUftRunner`） | `sync_ops_scripts.sh` |
| `scripts/convert_trades.py` | `dist/WtRunnerFutu/convert_trades.py` | `trade.membin` 全量重建对照 CSV `trades_membin_reconcile.csv`（原子替换，默认**不覆盖**实时 `trades.csv`；仅停机离线才用 `--in-place`） | `sync_ops_scripts.sh` |
| `scripts/deployment/read_position_membin.py` | `dist/monitor/read_position_membin.py` | 只读解析 `position.membin` 本地持仓（不触碰交易会话） | `sync_ops_scripts.sh` |
| `scripts/deployment/futu_ui_guard.sh` | `dist/monitor/futu_ui_guard.sh` | FutuConsole UI middleware 守护（默认端口 `:8080`，优先读 `WTFUTU_LISTEN_PORT`；在听不动，挂掉拉起，连错 5 次暂停并 POST `/wd/alert`） | `sync_ops_scripts.sh` |
| `scripts/deployment/esunny_cleanup/` | `dist/monitor/esunny_cleanup/` | 应急撤全账户挂单、平差额对账工具（源码+构建+安全包装；超时 120s fail-safe，不加持仓匹配硬闸） | `sync_ops_scripts.sh`（可加 `--with-binary`） |
| `scripts/deployment/reconcile_journals.py` | `dist/monitor/reconcile_journals.py` | 按 `config.yaml` 全部 `active:true` 策略对账 `trade.membin`；logcfg 非 debug 时输出 `INFO_DEBUG_TRADE_LOG_DISABLED`（exit 0 不误报），真实差异推 `/wd/alert` | `sync_ops_scripts.sh` |
| `scripts/deployment/validate_mannual.py` | `dist/monitor/validate_mannual.py` | 只读校验 `mannual.yaml`（真实键 `exchg`/`code`/`direct`/`volume`/`openprice`），不修改文件 | `sync_ops_scripts.sh` |
| `scripts/check_yaml_dupkeys.py` | `dist/monitor/check_yaml_dupkeys.py` | YAML 重复键预检（`wt_restart.sh` kill 旧进程前自动调用） | `sync_ops_scripts.sh` |

其他已有脚本说明：
- `scripts/check_abi_headers.py`：ABI 头文件引用检查（**仓库版更新**，线上 `dist/monitor/` 下的同名副本为旧版，需要时从仓库覆盖）；`reconcile_journals.py`、`validate_mannual.py`、`check_yaml_dupkeys.py` 均已纳入 `sync_ops_scripts.sh` 映射表。
- 新增 `scripts/deployment/build_futu_release.sh`（构建机本地执行，不经 `sync_ops_scripts.sh`）：原生 Linux fs 构建（`--workdir` 非 `/mnt` 且非 drvfs/9p，`--out` 不存在或为空目录）产出 5 件套（`WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`traders/libTraderEsunny.so`、`parsers/libParserEsunny.so`）+ `manifest.json`（git commit、编译器、CXXFLAGS、各文件 sha256、ABI 槽位备注与不可单库混用红字警告）+ `MANIFEST.md`。可选 `--deploy-dist ... --confirm-stopped-deploy` 仅在 `pgrep -x WtUftRunner` 为空时备份到 `bak_<时间戳>/` 并以 `.new_release` 临时名 + `mv` 原子替换落盘（绝不原地覆盖 inode，不自动启动 Runner）。
- `scripts/deployment/deploy-futu.sh` 与 `manage_linux.sh`：**已废弃并加默认硬阻断（默认直接 `exit 1`）**——二者面向早期共享 `bin/`+`conf/` 布局，会非原子覆盖、优先选 Debug 产物、`rm -rf parsers/traders` 改软链摧毁自包含布局（`deploy-futu.sh` 内明文密码已清零，改走环境变量 `SSHPASS`）。生产发布请用 `build_futu_release.sh` 或本手册 §3；确需历史参考才传 `--i-know-legacy`（另需显式 `SSHPASS`）/ `--i-know-deprecated`。

### `sync_ops_scripts.sh` 用法

```bash
# dry-run（默认）：只打印每个文件与线上 sha256 比对结果（SAME / DIFF），不修改任何东西
SSHPASS='密码' bash scripts/deployment/sync_ops_scripts.sh

# 实际上传（远端已有文件自动备份为 .bak_YYYYmmdd_HHMMSS，原子 mv 替换，绝不重启 Runner）
SSHPASS='密码' bash scripts/deployment/sync_ops_scripts.sh --apply

# 连同本地编译好的 esunny_cleanup 二进制一起上传
SSHPASS='密码' bash scripts/deployment/sync_ops_scripts.sh --apply \
  --with-binary /tmp/prod_build_tool/esunny_cleanup
```

未设置 `SSHPASS` 时脚本直接使用系统 `ssh`/`scp`（走 SSH 密钥或交互输入密码）。所有远端连接均带 `-o StrictHostKeyChecking=no`。

---

## 8. 常用运维指令速查

```bash
# 手动重启期货 Runner
bash /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh

# 实时跟随主日志（Ctrl-C 退出不影响进程）
tail -F /tmp/wt_uft_cron_restart.log

# 查风控/强平/收盘平仓事件
grep -E "RISK|LIQUIDATE|CLOSEOUT" /tmp/wt_uft_cron_restart.log | tail -50

# 查 live 热参回执/生效值与拒收原因（旧 yaml watcher 已删除下线）
grep -E "hotparam kernel ready|HOTPARAM|FutuHotParam\[|Effective |risk_forbidden|out of range" /tmp/wt_uft_cron_restart.log | tail -30
# 查看覆盖状态/来源标签与审计流水（持久化文件）:
#   python3 /home/ubuntu/projects/wondertrader/dist/monitor/hotparam_cli.py show --label MA
#   tail -20 /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu/generated/param_store/hotparam_audit_<sid>.jsonl

# 查看最近 crontab（确认 DISABLED-LOGINFAIL 是否触发）
crontab -l | grep -E "wt_restart|watchdog|update_contracts"
```

---

## 9. Web 监控 UI（FutuConsole 独立 `:8080` 单入口 · 原 MonSvr 已下线）

### 9.1 当前拓扑与公网入口

- **唯一 Web UI：FutuConsole**（仓库 `src/WtFutuCore/ui/futu-ui/`），中间件直接监听 **`0.0.0.0:8080`**（腾讯云安全组早已放行 8080，不再需要任何反向代理）。
- **公网访问入口**：
  - 首选：`http://129.211.5.54:8080/?token=<查看口令>`（首次种 HttpOnly Cookie 后 302 跳回干净的 `/`）；
  - 历史书签 `http://129.211.5.54:8080/futu/?token=...`：内置 302 重定向自动跳回 `/` 根路径（先种 Cookie 再跳根）。
  - 本机直连 `http://127.0.0.1:8080/`。`8003` 已不再监听。
- **原期货 MonSvr（`runMonSvr.py` / `:8080/console`）已彻底退役**：
  - systemd 单元 `wt-monitor-turtle.service`（名字带 turtle 但实为期货 MonSvr）已执行 **`systemctl stop` + `systemctl disable`**（`inactive` / `disabled`，开机不再自启）。
  - 曾注入 `runMonSvr.py` 的 `/futu` 反代代码块已清除；`monsvr_proxy.py` 与 `patch_monsvr_futu_proxy.py`（仓库与服务器部署副本）已删除/归档至 `dist/backup/retired_monsvr_<TS>/`。
  - 页面上已无任何 `MonSvr 日级回顾` 链接、`MONSVR_URL` 配置或 `monsvrUrl` 字段。
- **不动其它监控**：`:8081` 的 CTA turtle 监控（`wt-turtle-monitor.service`）、`:8002` 的期权监控、`:8710` 的期权策略桥均保持原样运行，互不影响。
- **巡检告警无缝接管（不停告警通道）**：
  - 原期货巡检脚本 `channel_watchdog.sh`（cron 每 2 分钟）和 `wt_update_contracts.sh`（08:25/20:25）都向 `http://127.0.0.1:8080/wd/alert` POST `{"message": "..."}`。
  - FutuConsole 中间件**原生提供 `/wd/alert`**：强制校验对端 IP 必须回环（非回环返回 403 `localhost only`，与原 MonSvr 完全一致），无需 Cookie，返回 `{"result":0}`。因此巡检脚本**零修改继续工作**（脚本 POST 体里也带 `source`/`project` 字段），告警内容在 FutuConsole「实时监控」页底部的「**巡检 / 看门狗告警**」面板实时显示（最近 10 分钟内有告警时顶部亮琥珀色提醒）。页面告警同时落盘到 middleware 的 `logs/watchdog_alerts.jsonl`（超限轮转、启动自动回放最近 200 条），并透传 `source`/`project` 来源标签（前端默认折叠/过滤期权来源、合并显示桥 `risk_alert` 策略风险告警）；`Logs/channel_watchdog.log` 文件继续作为本地底账。
- **鉴权（三层）**：
  1. 查看口令 `WTFUTU_UI_TOKEN`（`futu_ui.env`，0600）：种 HttpOnly Cookie，保护除 `/wd/alert`（仅回环）外的全部 HTTP 与 WS 路径；非回环监听无此口令拒绝启动。
  2. 热参写口令 `WTFUTU_CONTROL_TOKEN`（`futu_ui.env`）：HTTP 写接口要求请求头 `X-WT-Control-Token`（前端「解锁写权限」后存 tab 级 sessionStorage）。
  3. 策略桥侧：`auth`（各策略 `ui.token`）+ `admin_auth`（各策略 `params.hotparam.controlToken`）。

### 9.2 多品种动态显示（不固定两个策略）

- **三层如实呈现 `config.yaml` 策略状态**：
  1. **运行中的活跃策略桥**：在「实时监控」显示实时卡片，在「热参工作台」可切换调参；
  2. **`config.yaml` 中存在但未接入活桥的策略**（如 `active: false` 的 `futu_mm_ao_live`，或桥未运行）：在「实时监控」卡片网格中以**灰色虚线「未启用 / 桥未运行」卡片**明确列出（显示原因，不触发琥珀告警，不可写热参）——一眼看到全部配置品种而不只是活跃个数；
  3. **自动发现（每 8 秒）**：
     - **首选读取桥自注册文件** `generated/param_store/ui_bridges.json`（策略启动桥成功后自写 `{sid, port, pid, anchor_code}`，middleware 按 `pid` 存活过滤、按 `port` 去重）——连接的是桥**真实绑定端口**；
     - **config 显式 `ui.port` 补充**：`config.yaml` 中 `active:true` 且未显式设 `ui.enabled:false` 并写了 `ui.port` 的策略也会并入发现（未显式 `ui.enabled` 时也视为启用）。
- **C++ 侧零配置自动开桥与防端口撞车**（新 `.so` 起生效）：
  - `params.ui.enabled` **默认 `true`**（仅显式 `ui.enabled:false` 或回测时不启桥）；
  - `params.ui.port` **默认 `0`（操作系统自动分配空闲回环端口）**——以后在 `config.yaml` 新增一个活跃品种时**完全不用配置 `ui` 块或手工挑端口**，只要 `active:true` 且没写 `ui.enabled:false` 就会自动起桥、自动写入 `ui_bridges.json`、自动被中间件接入显示！
  - 写热参权限仍须该策略 `params.hotparam.controlEnabled: true` 且配置与服务器一致的 `controlToken`（默认 fail-closed）。

### 9.3 启停、升级与自检

```bash
MU=/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui

bash $MU/start_ui.sh status|restart|logs
# 升级中间件或前端（在开发机仓库执行；绝不触碰 WtUftRunner 或任何其它监控）
SSHPASS='密码' src/WtFutuCore/ui/futu-ui/deploy_ui.sh

# 进程守护：cron */2 运行 futu_ui_guard.sh（脚本会先 source futu_ui.env，按其中 LISTEN_PORT=8080 判活拉起）
bash /home/ubuntu/projects/wondertrader/dist/monitor/futu_ui_guard.sh
ss -tln | grep ":8080 "        # 期望只有 FutuConsole 中间件在听
systemctl is-active wt-monitor-turtle.service   # 期望 inactive
systemctl is-enabled wt-monitor-turtle.service  # 期望 disabled
```

- 策略 Runner 重启时，中间件的监控连接与写连接各自按 1s→30s 退避自动重连（写口令 `bad_token` 固定 30s 慢重试），**不需要重启中间件**。
- 注意：若手动停掉 UI 中间件做维护，先临时注释 crontab 的 `futu_ui_guard.sh` 行，防每 2 分钟被拉起。

### 9.4 页面常见现象

- `preclose 0(缺失)` / `日亏徽标镜像口径`：Esunny 仿真 `QPreClosingPrice` 为 0 的既有外部现象，日亏展示用镜像口径，风控日亏强平按裁定降级 `REVERSIBLE`。
- 非交易时段（午休 11:30–13:30、收盘后）`md_age` 增大、`最新=0`：正常无行情 tick；FutuUiBridge 1Hz 快照兜底仍会刷新风控/桥状态与热参版本状态。
- `ui_health.evt_dropped > 0`：无锁事件环溢出计数（保护主链路不反压），不影响交易与热参命令。
