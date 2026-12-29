# WtFutuCore 运维例行与专项推进索引

> **2026-12-29 收敛说明**：原 2026-11-09 快照版 `TODO.md`（含大量后续已完成或已作废的未勾选项）已逐字节归档至 `docs/archive/TODO_2026-11-09_snapshot_2026-12-29.md`（sha256 `0e8617a1c1e9b56c7e8e21250465dd5a047e61276e865b4fe4fef80ac4661901`）。
> **技术/代码/部署类活跃遗留任务的唯一权威清单已收敛至 `src/WtFutuCore/AGENTS.md` §3（经 2026-12-29 当前代码逐项核实）**。本文件不再维护第二份容易与 `AGENTS.md` 打架的技术待办列表，只保留**线上运维例行巡检 SOP** 与专项执行索引。

---

## 一、运维例行巡检 SOP（当前有效口径）

### 1. 每日 / 开盘后 30 分钟（看结构健康，不只看 PnL）
- **Zombie 闩锁**：关注置位/解除次数、持续时长；超 `maxHoldMs`（默认 120s 级）后日志应表现为 **30s 一次 `gentle reprobe` 温和重探 + 60s `ZOMBIE_PERSISTENT` 告警**，不应再出现闩锁静默停报数小时。
- **停报与拒单**：`qphase` 停报（`RISK_HALTED`/`ERROR`/`MARKET`/`TOXICITY`）时长占比；`on_entrust(false)` 拒单频率与 `order_error_count` 是否逼近阈值导致 `ERROR` 停报；资金不足类拒单（如仿真 `ErrCode 20018`）是否形成「60s 探测 → 再拒」循环（见 `AGENTS.md` A-4）。
- **风控停报构成**：`side_pause`（同侧手数熔断）、`maxPosition` 硬顶、`zombie` 各自触发次数与累计时长；注意 `SideFillBreaker` 触发后是双边撤停且线上 `maxConsecutiveSameSide=5` 不动。
- **报价有效性**：`BilateralQuoteStats` 的 `ratio` 只看趋势、`inv[]` 桶与 `riskp`（风控豁免时长）用于归因；日亏锚无效（`preclose=0`）时不要拿镜像日亏当真亏（前端三态已区分「待首拍锚」与真缺锚）。
- **Closeout 平仓质量**：日盘 14:45 与夜盘 closeout 触发到 `COMPLETED` 耗时、收盘残余手数、尾盘纯平仓成交是否存在、有无平今/平昨无可用仓拒单；凡收盘未平完须核对是否产生 `CLOSEOUT_FAILED_FINAL` 告警（快照字段补齐见 `AGENTS.md` C-3）。
- **进程与通道**：单实例运行、无 crash 重启；交易通道登录/初始化成功、持仓 `pos_bod` 重锚正常；`/wd/alert` 与 `logs/watchdog_alerts.jsonl` 是否正常落盘。

### 2. 每周例行
- **影子数据与磁盘**：`Logs/`（历史达数十 GB）、远端 `bak_*` 回滚备份目录与 `.membin` 文件磁盘占用检查；回滚备份保留但过期大日志按既有轮转策略清理（清理前确认无进程占用/未违反保留期）。
- **membin 水位**：框架已加 `_size < _capacity` 写保护，仍关注 order/trade membin 计数增长水位与换日是否正常滚动，接近容量前预警。
- **热参与配置审计**：启动 `[CONFIG-AUDIT]` 是否维持 `unknown=0`（白名单兜底键不生效但会计入白名单，注意 `qtyDecayFactor` 等已废止键勿以为生效）；热参面板当前仍含 4 个已不生效的历史槽（见 `AGENTS.md` C-2），值班调参不要依赖它们。

### 3. 换月 / 合约滚动 runbook 要点
- 远程配置是活体权威：改前备份 yaml，先过 `check_strategy_uniqueness.py` 唯一性预检与 `bash -n`/yaml 语法检查，非交易时段操作。
- 核对合约乘数与 tick_size（如 EC 乘数 50、tick 0.5 与 MA 乘数不同，delta/日亏线/`baseSpread` ticks 按新合约口径折算），清理过期远月合约减少启动订阅报错噪音。
- 若清本地账本使用 `mannual.yaml`（当前唯一清 `position.membin` 的手工通道），确认导入结果（日志 `details imported` / 持仓归零或符合预期）并在完成后移除手册文件防下次误导入；手册导入属高危账户操作，须用户明确批准。

---

## 二、专项推进索引（详见 `AGENTS.md` §3 对应编号）
- **上线整包切换与参数拍板**：`AGENTS.md` §3 A-1 ~ A-5（未 commit 改动含 UFT 双 localid 配对、5 件套整包部署禁只换策略 `.so`、报价 `baseSpread=15/W_max=20` 优选与套利开关拍板、UI 分叉对齐）。
- **策略安全修复包**：`AGENTS.md` §3 B-1（P0 套利队列门禁）与 B-2 ~ B-7。
- **灰度开启前必修**：毒性硬停前内核（C-1）、模式 A 仿真柜台双 localid 实测（E-1）。
- **ThetaGrid / toxicity 离线数据推进（属业务方向决策，见 E-2）**：
  1. 确认 ThetaGrid 是否仍为当前主线（未 live 灰度、`arb_close` 出厂关）；
  2. 运行已修好的 `scripts/analyze_toxicity_markout.py` 离线产出分布/markout/重叠率报告并评审（为 step-3 阈值数据化供证）；
  3. 评估 maker 入场变体（信号级回放 taker 入场期望 ≈ -4/笔为负）与 shadow CSV 日期列/按日轮转、止损参数回测；
  4. 转真实做市账户前向券商/交易所书面确认 `ec2612` MM 费率豁免（硬卡）。
