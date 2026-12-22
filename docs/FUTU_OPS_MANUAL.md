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
├── hotparams_ma.yaml            # MA 策略热参数文件（1Hz watcher）
├── hotparams_ec.yaml            # EC 策略热参数文件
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
| `futu_mm_ma_live` | `active: true` | `CZCE.MA701`（anchor）/ `CZCE.MA705` | `coordinator_ma.yaml`、`hotparams_ma.yaml` | 夜盘 21:00–23:00；closeout `nightMinutesBefore: 2` → **22:58** 触发平仓，完成后暂停报价至 23:00 |
| `futu_mm_ec_live` | `active: true` | `INE.ec2701`（anchor）/ `INE.ec2612` | `coordinator_ec.yaml`、`hotparams_ec.yaml`、`spread_arbitrage_ec.yaml` | 仅日盘/相应 INE 时段（按交易所 session 表） |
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
# FutuConsole Web UI 中间件进程守护（2026-12-23 上线，只重启 UI :8003 进程，绝不影响 Runner）
*/2 * * * * bash /home/ubuntu/projects/wondertrader/dist/monitor/futu_ui_guard.sh >> /dev/null 2>&1

# 以下为期权脚本（不要误当作期货任务修改/删除）:
#   channel_watchdog_option.sh (*/2)、wt_restart_option.sh (08:40/20:40)、wt_update_contracts.sh (08:25/20:25，期权合约库更新)
```

日志入口：
- **nohup/控制台主日志软链**：`/tmp/wt_uft_cron_restart.log`（指向当次独立的 `/tmp/wt_uft_cron_restart_YYYYmmdd_HHMMSS_<pid>.log`，重启不再互相截断）。
- **告警落盘**：`dist/WtRunnerFutu/Logs/channel_watchdog.log`、`dist/monitor/logs/`。
- `channel_watchdog.sh` 监控时段当前设为 `09:00–11:30 / 13:30–15:00 / 21:00–22:55`（已去除凌晨 00:00–00:59 误报与 22:56 后 closeout 静默误报；若恢复跨零点夜盘品种需单独调时段）。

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
- `[CONFIG-AUDIT] tag=startup` 覆盖当前活跃源：`./coordinator_ec.yaml`、`./coordinator_ma.yaml`、`config.yaml@futu_mm_ec_live`、`config.yaml@futu_mm_ma_live`、`hotparams_ec.yaml`、`hotparams_ma.yaml`、`spread_arbitrage.yaml[./spread_arbitrage_ec.yaml]`（共 7 条；MA 未加载 `spread_arbitrage_ma.yaml` 故无其条目属正常），全部 `unknown=0 read_missing=0`；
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
6. **配置严禁整文件用本地模板盲盖线上**：线上 `config.yaml`、`coordinator_*.yaml`、`hotparams_*.yaml` 为生产权威；本地 `src/WtFutuCore/config/` 只是样例。改配置只按单键增量合并并 diff 确认。
7. **绝不并行开同账号交易会话查持仓**：在 Runner 运行时另开 Esunny 交易查询程序会互踢交易通道。只读核对本地账用 `read_position_membin.py`；需要柜台查询必须停 Runner 后用 `esunny_cleanup`（见 §6.4）。

### 3.2 标准构建与单测步骤（WSL 原生构建环境）

```bash
# 1) 源码同步到 Linux 原生树（框架目录已按 §3.1 钉在基线 26f7b758；策略目录直接同步）
rsync -a src/WtFutuCore/ ~/wt_src/WtFutuCore/
# 新增/修改的测试文件单独拷贝（不要无差别把含期权改动的框架头同步进去）
cp src/TestUnits/test_per_contract_params.cpp ~/wt_src/TestUnits/

# 2) 重配 cmake（刷新 GLOB）并编译目标
cmake ~/wt_src -B ~/build/u2rel -DCMAKE_BUILD_TYPE=Release
cmake --build ~/build/u2rel --target WtFutuCore TestUnits TestUnitsUft -j$(nproc)

# 3) 跑测试（结尾有 press enter key to exit，务必 < /dev/null 防挂住）
cd ~/build/u2rel/build_x64/Release/bin
timeout 600 ./TestUnits/TestUnits < /dev/null
timeout 60  ./TestUnits/TestUnitsUft < /dev/null
```

当前测试基线（2026-12-22）：`TestUnits` **291 通过 + 1 个历史遗留失败 `test_session.test_allday`**（含 UI 桥/异步桥与复核专项测试）；`TestUnitsUft` **20/20 通过**。内置 gtest 无 `GTEST_SKIP` 宏，需要跳过的用 `printf("[  SKIPPED ] ...\n"); return;`。若失败集合超出上述基线，**先查明原因，不得带伤发布**。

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

## 4. 参数修改 SOP（热参 vs 重启）

参数逐键完整说明见 [`../src/WtFutuCore/CONFIG.md`](../src/WtFutuCore/CONFIG.md)。本节给运维常用操作速查。

### 4.1 报价参数（`baseSpread` / `baseQty`）四层优先级（2026-12-22 起）

对某个合约的 `baseSpread` 和 `baseQty` **分别独立**按以下顺序取第一个有效值：

```
1. per-合约热参键（hotparams_<策略>.yaml 内 base_spread.<code> / base_qty.<code>，文件中显式存在且合法时生效）
2. per-合约静态配置（config.yaml 中 contracts[].baseSpread / baseQty，>0 且在参数规格区间内生效）
3. 全局热参键（hotparams_<策略>.yaml 内 base_spread / base_qty，文件中存在且合法时生效）
4. 全局静态配置（config.yaml 中 quoting.baseSpread / baseQty）
```

- **参数规格区间（`param_spec` 单一来源）**：`baseSpread` 统一 `[0.5, 20]` ticks；`baseQty` 统一 `(0, 100]` 手。静态 loader、热参解析、启动交叉校验同一口径，不再出现“静态允许 0.3 热参拒绝”的矛盾。
- **键名单位与别名**：`baseSpreadTicks` > `baseSpread` > `base_spread`；`baseQtyLots` > `baseQty` > `base_qty`（推荐 camelCase / 显式单位后缀，snake_case 兼容但启动打 deprecated warn）。
- **热参来源标签**：每次热参应用后日志打印 `FutuHotParam[<策略id>] Effective <合约>: baseSpread=..(来源) baseQty=..(来源)`，来源四值：
  `contract-hotparam`（per-合约热参键）/ `contract-config`（per-合约静态）/ `global-hotparam`（全局热参键在文件中）/ `global-config`（全局热参键不在文件中，回落全局静态）。

### 4.2 常用修改场景

| 需求 | 操作 | 生效方式 | 验证 |
|---|---|---|---|
| 临时调整某策略全局报价基数（不改合约特例） | 改 `hotparams_ma.yaml` 或 `hotparams_ec.yaml` 中 `base_spread` / `base_qty` | **热更**，1s 内 watcher 读取、下一 tick 在 `_cb_mtx` 内应用（仅实盘） | `grep "Effective" /tmp/wt_uft_cron_restart.log \| tail` |
| 临时只调某个合约（如 `CZCE.MA705`）价差，不动其他合约 | 在对应 `hotparams_*.yaml` 顶层加一行 `base_spread.CZCE.MA705: 2.5` | **热更**（约 1s） | 日志出现 `hot param 'base_spread.CZCE.MA705' ... -> 2.5` 与 `baseSpread=2.5(contract-hotparam)` |
| 撤掉某合约热参特例，恢复全局/静态控制 | 从 `hotparams_*.yaml` **删除** `base_spread.<code>` 这一行（不是设 0；0 或越界值会被判非法拒收并保持旧值，但文件 key 仍在时标签语义会受 present 影响，故**删行最干净**） | **热更**（下一次 1Hz 同步 `present=false` 后自动回落） | 看到 `Effective ... baseSpread=3(global-hotparam)` 或 `(...contract-config)` |
| 长期固化某合约报价参数默认值 | 改 `config.yaml` 对应策略 `params.contracts[]` 加 `baseSpread`/`baseQty`（需重启）；或写入静态全局 `quoting`（需重启） | 重启进程生效（注意：若热参文件里仍有同名热参键，**热参会继续覆盖静态值**，先看来源标签！） | 重启后核对 `Effective` 与来源 |
| 多策略复用一段公共默认参数 | 在公共 yaml 文件写默认块，策略 `params` 顶层加 `baseParamsFile: /绝对路径/defaults.yaml` | 启动时 C++ 层递归合并（对象合并、数组/标量整体覆盖；不依赖 YAML `<<` 锚点）。相对路径按进程工作目录解析，建议用绝对路径 | 启动审计 `baseParamsFile` 已读、合并后参数符合预期 |

### 4.3 改配置后的审计确认（防“配了没生效/拼错键名”）

- 启动读取的静态参数改动必须重启并查 `[CONFIG-AUDIT]`：
  - `unknown > 0`：文件里写了但代码没读（键名拼错、层级放错、或新增了文件键却忘了在代码读）→ 立即逐条看 `[CONFIG-AUDIT] ... UNKNOWN key` WARN 修正。
  - `read_missing > 0`：代码读了但文件里没有（会静默回落默认值）→ 把期望显式值写进对应 yaml，消除歧义。
- 审计按源独立关闭（`Source.closed`）：每个源首次 `report()` 后只关闭自身，后续加载的其他策略/文件源仍会完整审计；同名已关闭源不会重复重开。
- 可选的 `base_spread.<code>` 热参键**只在文件里存在时**才计为已读，因此未配置它们不会报 `read_missing`。
- **回测不跑热参 watcher**：回测验证报价参数请直接改回测 yaml 的 `quoting` / `contracts[]`，不要依赖 `hotparams.yaml`。
- 热参持久化目前维持 **yaml 单一权威**（监控 UI 回写 yaml 的 v1.1 方案搁置，不要指望 UI 面板改静态配置落盘）。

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

### 5.2 热参误改回滚

`hotparams_*.yaml` 是 1Hz 热读文件：直接恢复误改行（或删除误加的 `base_spread.<code>` 行）即可秒级回落，无需重启；通过 `Effective` 日志确认值与来源已恢复。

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
| `scripts/deployment/channel_watchdog.sh` | `dist/monitor/channel_watchdog.sh` | settlement 卡死/管线静默/行情心跳/登录态告警（MonSvr + syslog） | `sync_ops_scripts.sh` |
| `scripts/deployment/wt_runner_start.sh` | `dist/WtRunnerFutu/start.sh` | 自包含目录启动包装（设置 `LD_LIBRARY_PATH` 并 `exec WtUftRunner`） | `sync_ops_scripts.sh` |
| `scripts/convert_trades.py` | `dist/WtRunnerFutu/convert_trades.py` | 成交记录转监控 CSV（原子写，防 truncate 竞争） | `sync_ops_scripts.sh` |
| `scripts/deployment/read_position_membin.py` | `dist/monitor/read_position_membin.py` | 只读解析 `position.membin` 本地持仓（不触碰交易会话） | `sync_ops_scripts.sh` |
| `scripts/deployment/futu_ui_guard.sh` | `dist/monitor/futu_ui_guard.sh` | FutuConsole UI middleware 守护（端口在听不动，挂掉拉起，连错 5 次暂停） | `sync_ops_scripts.sh` |
| `scripts/deployment/esunny_cleanup/` | `dist/monitor/esunny_cleanup/` | 应急撤全账户挂单、平差额对账工具（源码+构建+安全包装） | `sync_ops_scripts.sh`（可加 `--with-binary`） |

其他已有脚本说明：
- `scripts/check_yaml_dupkeys.py`：yaml 重复键检查（与线上一致）；`scripts/check_abi_headers.py`：ABI 头文件引用检查（**仓库版更新**，线上 `dist/monitor/` 下的同名副本为旧版，需要时从仓库覆盖）；`scripts/deployment/reconcile_journals.py`：成交日志对账（与线上一致）。
- `scripts/deployment/deploy-futu.sh` 与 `manage_linux.sh`：面向**早期共享 `bin/`+`conf/` 目录布局**的构建部署管理脚本（默认部署到 `~/projects/wondertrader/futu`），**不是当前生产自包含目录 `dist/WtRunnerFutu` 的发布脚本**。生产发布请按本手册 §3 执行。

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

# 查热参 watcher 应用与拒收原因
grep -E "FutuHotParamManager|Effective " /tmp/wt_uft_cron_restart.log | tail -30

# 查看最近 crontab（确认 DISABLED-LOGINFAIL 是否触发）
crontab -l | grep -E "wt_restart|watchdog|update_contracts"
```

---

## 9. Web 监控 UI（FutuConsole `:8003` 盘中实时 + MonSvr `:8080` 日级回顾）

2026-12-23 00:00 起上线**双 UI 分工**（对比设计与取舍见 `src/WtFutuCore/docs/design/FUTU_UI_REVISION_2026-12-22.md`）：

| 系统 | 地址入口 | 角色与适用场景 | 鉴权 |
|---|---|---|---|
| **FutuConsole P1-Lite**（本次新增，仓库 `src/WtFutuCore/ui/futu-ui/`） | **首选公网入口（免改安全组）**：`http://129.211.5.54:8080/futu/?token=<口令>`（挂在已放行的 MonSvr 8080 的 `/futu` 子路径下；首次种 cookie 后跳干净 URL，后续直接开 `http://129.211.5.54:8080/futu/`）。**直连入口（需安全组放行）**：`http://129.211.5.54:8003/?token=<口令>`（须腾讯云安全组放行 TCP 8003，或 SSH 隧道 `-L 8003:127.0.0.1:8003`） | **盘中实时只读**：1Hz 快照（非交易时段也照常刷新）、合约盘口/持仓/昨收、生效报价参数与四种来源标签、日亏口径徽标（`昨收锚`/`镜像口径`）、preclose 与行情年龄、热参文件 vs 实际生效偏差对照、实时成交与状态变更事件流 | 桥 `127.0.0.1:8721/8722` token 认证；中间件 `HttpOnly` cookie token |
| **MonSvr**（原有） | `http://<host>:8080/console`（也可从 FutuConsole 右上角一键跳转） | **日级回顾**：历史资金曲线、持仓/成交/回合/绩效查询、日志与文件浏览、MonSvr 通知面板 | MonSvr 内置 `/mgr/login` 账号会话 |

### 9.1 关键目录、配置与密钥

- **Middleware 永久部署目录**：`/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/`
  （`start_ui.sh`、`middleware/`、`web/`、`futu_ui.env`、`logs/middleware.log`、`logs/guard.log`）。
- **密钥文件（不进 `ps` 命令行）**：`dist/monitor/futu-ui/futu_ui.env`（权限 `0600`）。查看口令：
  `cat /home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/futu_ui.env`（Ubuntu 同机运维用户可读）。
  它必须与策略 `config.yaml` 中各活跃策略 `params.ui.token` 保持一致；若改 token，两处同步修改并重启 Runner 与 middleware。
- **策略配置**：`config.yaml` 中 `futu_mm_ma_live` 与 `futu_mm_ec_live` 的 `params.ui`（MA `port: 8721`、EC `port: 8722`，`enabled: true`，`intervalMs: 1000`，`token`）。回测强制不开桥。
- **端口清单**：`8003`（middleware，对外）、`8721`/`8722`（策略桥，**只应监听 `127.0.0.1`**——若发现绑到 `0.0.0.0` 属异常立即检查版本）。

### 9.2 启停、升级与自检

```bash
MU=/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui

# 1) 中间件启停（只操作 uvicorn main:app，绝不碰 WtUftRunner）
bash $MU/start_ui.sh status
bash $MU/start_ui.sh restart
bash $MU/start_ui.sh logs

# 2) 升级中间件或前端静态文件（在开发机仓库执行；只同步文件并重启 UI，不动 Runner）
SSHPASS='密码' src/WtFutuCore/ui/futu-ui/deploy_ui.sh
# 只更新前端 HTML/JS/CSS 时也可 deploy 后无需重启（静态文件每次请求实时读取）

# 3) 健康自检（不带 cookie 直接打 /api/health 会 403，先 ?token= 拿 cookie）
#    简单方法：直接看本机连接数与日志确认两个桥在线：
tail -20 $MU/logs/middleware.log
ss -ltn | grep -E ":(8721|8722) "   # 期望看到 127.0.0.1:8721 和 127.0.0.1:8722
```

策略桥重启（Runner 重启）时，middleware 会自动指数退避重连（1s→30s），**不需要跟着重启 middleware**。`futu_ui_guard.sh` 每 2 分钟由 cron 检查 `:8003`，只负责拉起 UI 中间件。

> **维护注意**：① 若需长时间手动停掉 UI 中间件做维护，先临时注释 crontab 中 `futu_ui_guard.sh` 行，否则 guard 每 2 分钟会把它拉回来；② 改 `futu-ui` 自身 Python 代码跑 `src/WtFutuCore/ui/futu-ui/deploy_ui.sh`（自动重启 UI 中间件），改 `monsvr_proxy.py` 还需 `sudo systemctl restart wt-monitor-turtle.service` 才会在 MonSvr 内生效（脚本会打印提醒）；③ 当前事件流只推实时事件、断线/无人看期间事件不缓存回放，页面顶部 `环满丢弃 / 无监听未投递` 两个计数分别对应队列溢出丢弃量与无人接收时消费未投递量。

### 9.3 页面现象判读（常见疑问）

- **`preclose 显示 0(缺失)` / 日亏徽标为琥珀色“镜像口径”且顶部提示 `close_basis_valid=false`**：
  说明昨收 `pre_close` 未由行情源提供（易盛仿真 `QPreClosingPrice` 部分合约/时段为 0）或启动持仓恢复尚未完成。
  按既定规则此时日亏展示走引擎镜像口径，**风控侧日亏/回撤强平自动降级 `REVERSIBLE`** 保护，不在失真基准上强平；页面把它明确标出来正是本次修订的目的。
- **`md_age` 显示“无tick”（协议值 `-1`）**：进程启动后该合约尚未收到过任何 tick（例如收盘后重启）。开盘或收到 tick 后自动变为毫秒数，并按 `<1.5s` 绿、`1.5~5s` 黄、`>5s` 红着色。
- **顶部提示“上游桥链路未就绪”但快照仍显示旧值**：页面在桥断开时保留最后一次缓存快照并显式提示；若 `snapshotAgeMs` 很大（如 >3000ms 且交易时段内持续增长）说明上游停止更新，结合 `logs/middleware.log` 查 `auth_failed`（多为 token 不一致）或策略进程状态。
- **`ui_health.evt_dropped` 大于 0**：1024 容量事件环曾溢出丢弃（极端成交洪峰/事件风暴下保护主链路不反压的策略设计）。页面提示丢弃计数供观测，不丢交易与风控动作。
- **MonSvr `trades.csv` 双写源说明（既有形态）**：cron 每分钟 `convert_trades.py` 从 `trade.membin` 原子重写 `trades.csv`，`MonitorBridge` 同时异步追加成交流水；分钟交替附近可能出现短暂重复行，下次 cron 覆盖后恢复。本次异步化未改变该文件契约，如需彻底单写源可在后续确认 `DataMgr` 依赖后关闭 `MonitorBridge` 的 CSV 追加。

### 9.4 公网访问排障、MonSvr `/futu` 反代与 MonSvr systemd 单元纪律（2026-12-23 实测）

**为什么直接开 `:8003` 可能打不开**：
腾讯云安全组当前放行了 `22`、`8002`、`8080`、`8081` 等端口，**未放行 TCP 8003**。症状是浏览器一直转圈/超时，而服务器本机 `curl http://127.0.0.1:8003/` 正常（几毫秒返回 403/200），服务器本机 `iptables` 也无 8003 拦截——流量在进 VM 网卡前就被腾讯云网络层丢弃。
- **免改安全组的现成入口**：使用 `http://129.211.5.54:8080/futu/?token=<口令>`（复用已放行的 8080）。同样要求 token（无 token 返回 403），鉴权强度与直连一致。
- **若希望使用原 `:8003` 链接**：在腾讯云控制台 → 对应云服务器实例 → 安全组（或轻量防火墙）添加入站规则 **TCP:8003**（来源建议限制为你的办公/家庭公网 IP，不建议全网 `0.0.0.0/0` 裸露带口令面板）。放行后 `http://129.211.5.54:8003/?token=<口令>` 立即可用。

**MonSvr 上的 `/futu` 反代挂载（已进源码管理）**：
- 代理实现：`src/WtFutuCore/ui/futu-ui/middleware/monsvr_proxy.py`（随 `src/WtFutuCore/ui/futu-ui/deploy_ui.sh` 一起部署到 `dist/monitor/futu-ui/middleware/`）。
- MonSvr 挂载补丁：`scripts/deployment/patch_monsvr_futu_proxy.py`（幂等，在 `dist/monitor/runMonSvr.py` 的 `print` 启动行前注入 `attach_futu_console_proxy(svr.app, ...)`，自带 `.bak_futu_proxy` 备份、`py_compile` 校验与 try/except 异常隔离——即使代理加载失败也不影响 MonSvr 原功能）。
  通过 `scripts/deployment/sync_ops_scripts.sh --apply` 可把该补丁脚本同步到线上 `dist/monitor/`（只同步文件不执行）。
- **【安全红线】反向代理严禁共享长驻 `httpx.AsyncClient` 的 cookie jar**：
  长驻 client 会把某用户 302 响应的 `Set-Cookie` 存进内部 cookie jar 并在后续请求自动附上，导致未认证访客绕过 token 鉴权（12-23 实测发现并修复）。`monsvr_proxy.py` 采用**每请求新建独立 `AsyncClient`（空 cookie jar）**；HTTP 只透传浏览器本次携带的 `Cookie` 头，WebSocket 同理。

**期货 MonSvr 的 systemd 单元名陷阱（务必记牢）**：
- 期货 `:8080` 的 `runMonSvr.py` 由 systemd 托管，单元名是 **`wt-monitor-turtle.service`**（名字像 turtle，但 `Description=WonderTrader Monitor (futu_mm)`，`ExecStart=/home/ubuntu/hermes-venv/bin/python3.11 runMonSvr.py --port 8080 --host 0.0.0.0 --deploy-dir /home/ubuntu/projects/wondertrader/dist`，`WorkingDirectory=.../dist/monitor`，`Environment=PYTHONPATH=/home/ubuntu/projects/wtpy`，`Restart=always`）。而 turtle 自己的 `:8081` 监控是另一个单元 `wt-turtle-monitor.service`——**两者绝不能混淆**。
- **重启 MonSvr 唯一正确姿势**：
  `sudo systemctl restart wt-monitor-turtle.service`
  **严禁** `kill` 后手工 `nohup` 再启：systemd 的 `Restart=always` 会在 1 秒内自动拉起原服务占用 8080，手工进程随后因 `Errno 98 address already in use` 退出（12-23 实测踩坑）。若之前用非正规方式停过导致状态异常，执行 `sudo systemctl reset-failed wt-monitor-turtle.service && sudo systemctl restart wt-monitor-turtle.service` 即可恢复单实例托管。
