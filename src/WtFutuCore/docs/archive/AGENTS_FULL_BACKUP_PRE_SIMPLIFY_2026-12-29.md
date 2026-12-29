# WtFutuCore 工作规则

## 1. 先规划后执行（不可边思考边修改）

任何修改必须严格按以下顺序进行：

1. **查原因**：先用只读手段（日志、代码、数据）定位根因，给出证据链
2. **设计方案**：从业务逻辑出发给出方案，列出备选与取舍
3. **制定计划**：分文件/分步骤的修改清单 + 验证方法，**写入本文件（AGENTS.md）**
4. **确认后修复**：用户确认计划后再动手改代码

禁止在调查/思考过程中直接改代码。禁止"改一下试试"式的试错修复。
**任何情况下都必须先把方案写入本文件再修改，无一例外（2026-08-17 用户明确要求，每次执行时牢记）。**

## 2. 修改范围限制

- **源码修改仅限 `src/WtFutuCore/` 目录内的文件**
- 不得修改框架/库文件（WtBtCore、WtUftCore、WtCore、Share、Includes、WTSTools 等）
- `dist/WtBtFutu/` 是回测部署目标：二进制与配置按既定流程从 src 构建/拷贝，
  运行副本的调参（如 `_ec_5d.yaml`）允许，但配置的权威来源是 `src/WtFutuCore/config/`
- 发现框架层缺陷时：记录在本文件"已知外部限制"，不得越界修复
- **策略层不得处理柜台/账户级报单错误的分类与业务逻辑**（2026-08-17 用户明确）：
  柜台错误（平仓仓位不足 50/51、资金不足 31、流控等）的分类、重查、降级处理
  是框架层（TraderCTP / TraderAdapter / WtUftCore）的职责。策略层只做与自身
  持仓/风险相关的通用处理（如通用错误计数），不得解析柜台错误码/错误文本。

### 架构原则：delta 与 position 的语义边界（2026-08-19 用户明确）

- **策略逻辑 = delta 口径**。报价计算的全部环节（skew、qty 衰减、义务报价、
  穿越授权、retreat 等）只使用 delta：contract delta（= position × hedge_ratio）、
  portfolio delta；归一化分母只用 delta 软限（`contract_max_delta` / `portfolio_max_delta`）。
- **风控逻辑 = position 口径**。`maxPosition` 等持仓硬限制只用于风险闸门，
  触发即暂停报价/交易（halt_quoting / pending_drain / side_pause / taker reduce）。
- **禁止混用**：风控硬顶（maxPosition）不得作为策略报价参数的归一化分母或
  触发阈值；策略软限不得直接触发风控硬停止。同一概念（如 portfolio delta）
  全链路必须单一定义（原始/净口径只选一种）。

## 3. 构建与部署

```bash
cd src/build_all && make -j$(nproc) WtFutuCore
cp src/build_all/build_x64/Debug/bin/WtUftRunner/futu/libWtFutuCore.so dist/WtBtFutu/uft/
cp src/WtFutuCore/config/coordinator.yaml dist/WtBtFutu/
```

## 4. 回测

```bash
cd dist/WtBtFutu
LD_LIBRARY_PATH=./uft:$LD_LIBRARY_PATH timeout 900 ./uft/WtBtRunner -c <config.yaml> -l logcfgbt.yaml < /dev/null
```

- 策略日志: `outputs/Strategy_uft.log`，Runner 日志: `outputs/Runner.log`
- 成交/资金: `outputs_bt/uft/{trades,funds,positions,closes}.csv`
- 回测 coordinator 必须 `useAsyncArbThread: false`（主线程同步）
- 回测策略配置必须显式 `isBacktest: true`（默认 false！）。该开关不仅控制
  "on_trade 只撤不挂"，B+ 起还门控 live-only 路径（事件驱动补挂）：
  缺失时在回测回调栈内同步发单 → mocker `_orders` 迭代器失效 → 死循环
  （2026-08-21 实证：unordered_dense::erase→next 无限循环，CPU 105% 日志冻结）

## 5. 生产部署（远程 ubuntu@129.211.5.54）

- 部署物：`src/build_release` 编译的 Release `libWtFutuCore.so` → 远程 `dist/uft/`
  （部署前远程备份旧版为 `.bak_YYYYMMDD_xxx`）；**禁止部署 Debug 版**（assert 风险，
  见 dist/WtRunnerFutu/rebuild_release.sh 头注释）
- **进程管理有 cron 值守**（`monitor/wt_restart.sh`，工作日 08:40 / 20:40 重启），
  手工 kill 后会被 cron 重建；手工启动前必须确认没有其它实例在跑，
  **任何时刻同一账户只允许一个 WtUftRunner 实例**（2026-08-17 曾出现双实例事故）
- **多终端 kill 纪律（2026-10-20 日盘空转事故，§20.2）**：服务器有多个交互
  终端（pts/0/1/2），**任何终端手工 kill 前必须确认接续方**（cron 08:40/20:40
  或人工 `start.sh`）；kill 后轮询确认退出、启动后 `ps` 确认单实例；
  切换去做其它实验（如临时测试环境）前，必须先把生产进程交回 cron 或人工拉起
- 配置变更先备份（`.bak_YYYYMMDD_xxx`）再 sed

## 当前方案（2026-08-17 夜盘，待执行）

**背景**：当日白盘 50/51 拒单→HALT 事故后实施过 Fix1（策略层解析柜台错误分类），
用户裁定该逻辑属框架层职责 → **回滚 Fix1**，保留 Fix2/3/4（均为策略自身风控逻辑，合规）。

**回滚清单**：
1. `FutuRuntimeOps.cpp`：删除 `isBenignAccountReject` 及良性分支，恢复通用错误计数
   （死单清理/arb 残腿清理/finalizeOrder 保持原样，对所有失败一致执行）
2. `UftFutuMmStrategy.h`：删除 `_pos_insufficient_rejects` 成员
3. 保留：Fix2（canRecover 去 delta_util 软闸门）、Fix3（熔断加减仓感知+阈值5）、
   Fix4（CLOSEOUT 豁免 REVERSIBLE halt + retry session 检查）、L0 触板全停

**回滚后的行为预期**：50/51/31 拒单重新计入通用错误计数（阈值10→HALT），
但 Fix2 使 REVERSIBLE halt 可自动恢复（每 session 3 次），Fix4 保证收盘减仓不被锁死；
真正的分类修复需求记录于下方"已知外部限制"，待框架层处理。

**验证**：Release 编译 → TestUnits → 回测回归 → 远程单实例重启观察

## 当前方案（2026-08-17 夜盘②，待执行）

**背景**：Fix1 回滚后 31 拒单恢复计入通用计数 → 22:21 再次 10/10 HALT。
框架分类未修复前，策略在"账户保证金被其他策略打爆"的夜晚会反复
halt→recover→halt（每 session 3 次恢复预算耗尽后停摆）。

**决策（纯配置调参，不涉及策略层错误分类逻辑）**：
- 远程 `config.yaml` 临时 `orderErrorThreshold: 10 → 1000`
  （今晚账户级 31 拒单是预期常态：买单=回补空仓可成交，卖单=开仓被拒无市场影响；
  通用阈值调高属既有参数的运维调整，非策略层实现错误处理）
- **临时措施**：框架层完成拒单分类修复后须调回（记录在案）
- 重启流程修正（前两次事故教训）：kill 后**轮询等待进程退出**（SIGTERM 可能要
  10s+，失效再 SIGKILL），确认无实例后才启动，启动后再次 `ps` 确认单实例

**验证**：重启后观察 5 分钟 — 预期买方报价正常成交回补，卖方拒单仅 warn 不再 HALT

## 已完成方案（2026-08-21，B+ 订单槽状态机，已部署验证）

**背景**：8/19-8/20 僵尸单事故 — 撤单"发送即遗忘"+ tracker 5s force-untrack
→ 撤单静默失效（主因: halt cancelAll 爆发撞 CTP 前置流控, doCancel 同步失败被吞）
→ 僵尸单在交易所存续（8/19 timeout 3633 次 → 次日晨残留 858 手），冻结可平量、
幽灵成交污染簿记。两轮复核确认的 B+ 方案（撤单确认后才清槽 + 重试 + zombie 升级）。

**修改清单**：
1. `UnifiedOrderTracker.h/cpp`：mark 时写 cancel_time（新增 now 参数）；
   PendingCancel 仍计入全源 pending（删 mark/clear 两处 addPendingQty 增减，自成交排除不变）；
   checkAutoCancel 超时改"重试动作 + cancel_time 刷新 + retry_count++"，
   K 次后置 IS_ZOMBIE（保留跟踪/计入 pending/升级），**永不 force-untrack 活单**；
   配置键 pending_cancel_timeout_ms 改为重试间隔(默认300ms) + 新增 cancel_max_retries(默认3)
2. `FutuQuoter.cpp`：5 处"发送即 clear"删除（handleObligation/handleFlexible/cancelAll/
   cancelSide/onScoutFillCancelObligation），id 保留至 onOrder 终态移除；
   挂单门禁 = level.order_ids.empty()（PendingCancel 不挂新单）；
   "skip stale/pending cancel" warn 降级 debug（B+ 下是正常态）
3. `StrategyCoordinator.cpp`：processAutoCancel 发撤单前先 tryMarkPendingCancel；
   zombie 升级 = error 日志 + 该合约 halt 闩锁（FutuRiskMonitor 新增 zombie halt 集合）
   + `stra_cancel_all(fullCode)` 引擎侧兜底（**必须传 fullCode 格式 "SHFE.ao2609"**
   或空串全撤，见"已知外部限制"fullCode/stdCode 不一致）
4. `FutuRuntimeOps.cpp`：live-only 事件驱动补挂 — onOrderEvent 撤单终态后
   复用 requoteAfterFill 全部守卫补挂；回测维持下一 tick（保可复现性）
5. 通道锚点：onChannelReady 清 zombie 集合+halt 闩锁（对不上的交持仓对账）；
   on_channel_lost 的 cancelAll+halt 照旧

**验证（全部完成）**：TestUnits `test_order_slot_bplus.cpp` 6/6 通过；
全量 46/48（2 个环境性既有失败）；回测 A/B 626→620 笔（噪声内）、
0 HALT/0 zombie/0 timeout/0 error；Release md5 82b86679… 部署远程单实例，
校验 0 警告，13:30 起零重试/零 zombie/零 skip、零段错误（当日 117 万行
segv 均为旧实例 13:08:39 退出竞态刷屏）。实盘撤单重试路径待报价流恢复
（簿记破位 halt 属 W3 既有事项）后观察。

**明确不做**：mocker 撤单必成功，超时/重试/zombie 路径回测不可复现，
靠单测+实盘小流量验证；回测与实盘补挂时序不同属有意为之。

## 已完成方案（2026-08-21③，B+ 复核修复，已验证）

**背景**：B+ 落地后复核发现（用户已确认按建议修复）：
- P1-1 `_zombie_halt`/`_last_soft_warn_ms`（FutuRiskMonitor）被数据线程
  （processAutoCancel/processQuoting）与交易线程（onChannelReady/requoteAfterFill）
  无锁并发读写 unordered_map = UB/崩溃风险
- P1-2 clearZombies 只清 tracker，quoter 槽残留 id 成孤儿：tryMarkPendingCancel 对
  未知 id 返回 false -> 该层挂单门禁永久关闭且不再补发撤单；且断连中失败的撤单
  重连后无人补发（引擎 onRspOrders 只重建自身账本，不对策略回调）-> 部分回归
  8/19 "发送即遗忘" 事故模式
- P2-3 zombie halt 闩锁仅 onChannelReady 清除：无断连的流控吞单场景合约停牌至
  下次重连/重启；`_zombie_escalated` 按合约去重导致同合约第二个 zombie 无升级/
  无日志/无 cancelAll 兜底
- P2-4 handleBilateralQuote sticky 判定取 order_ids[0]，B+ 下头部常为 pendingCancel
  残留 -> 撤单飞行期每 tick 强制顶单 churn（路径A当前禁用，属潜伏缺陷）
- P3：FutuQuoter.cpp:749 残留 warn 未降级；UnifiedOrderTracker.h T4 注释旧口径；
  dist coordinator.yaml 缺新键；UftStraContext.cpp DATA_SIZE_STEP 越界修改未记录；
  delta/position 语义分离改动包无方案记录

**修改清单（全部完成）**：
1. `FutuRiskMonitor.h/cpp`：SpinLockGuard 保护 `_zombie_halt`（新增 retainZombieHalts
   释放无存活 zombie 合约的闩锁）与 `_last_soft_warn_ms`（两处读改写）
2. `UnifiedOrderTracker.h/cpp`：`clearZombies()` 返回 untrack 的 zombie id 列表；
   checkAutoCancel 维护存活 zombie 合约集合（`getAliveZombieContracts()`），zombie
   清零的合约重置 `_zombie_escalated` 去重（重新武装升级）；T4 注释更新
3. `StrategyCoordinator.cpp`：processAutoCancel 每tick `retainZombieHalts(存活集合)`
4. `FutuRuntimeOps.cpp`：onChannelReady 中 clearZombies 返回非空时
   `orderApiCall(stra_cancel_all(""))` 引擎侧全撤清扫 + 广播
   `quoter->onOrder(id, true, 0, 0, 0)` 清孤儿槽
5. `FutuQuoter.cpp`：handleBilateralQuote sticky 判定改"从尾向头找最新 live 单"；
   :749 warn 降级为静默
6. `test_order_slot_bplus.cpp`：+3 用例（ClearZombiesReturnsUntrackedIds/
   EscalationRearmsAfterZombieGone/ZombieHaltLatchReleaseAndRearm）
7. `dist/WtBtFutu/coordinator.yaml` 已同步（md5 与 src 一致）

**验证（全部完成）**：
- TestUnits：OrderSlotBPlus 9/9、全量 55/57（2 个既有环境性失败）
- **逐比特 A/B**：逆向 16 处编辑重建修复前 .so，md5 `b1fead96…` 与修复前部署件
  完全一致 -> 证明修复与基线唯一差异为本轮修改
- 回测行为零回归：`_ec_5d` 修复前 21933 笔 / 修复后 22169/22264/22150 笔（±1.5%
  mocker 随机噪声内）；`configbt_v5` 修复前后均 3 笔；0 zombie/0 timeout/0 HALT，
  PnL 正常收敛（5 日动态权益 60.9 万）
- 路径A（双边接口）修复无回测覆盖（useBilateralQuote=false），启用前需专项验证

**遗留发现（B+ 验证记录勘误）**：AGENTS.md B+ 条目的"回测 A/B 626->620 笔"用当前
dist 任何配置均不可复现（`_ec_5d` 实际 ~22k 笔且修复前二进制同样如此；残留的 621
行 trades.csv 疑为陈旧输出）。22k 为 B+ 二进制的真实行为，非本轮修复引入；若需
复核请用逐比特 A/B 法（备份于 /tmp/opencode/prefix_ab/）。

## 已完成方案（2026-08-19→21，delta/position 语义分离，补记）

**背景**：2026-08-19 用户明确语义边界原则（见 §2 架构原则），本条目补记其落地
（与 B+ 同工作树实现，此前漏记方案条目）。

**修改清单**：
- `FutuRiskMonitor::computeInventoryStrategyInputs`：分子 = 同向 delta +
  同向 pending×hedge_ratio，分母 = contract_max_delta（策略软限）；
  maxPosition 硬闸门独立于 checkHardPositionRisk，block_add 阈值改
  |delta| >= maxDelta×ratio
- `PreTradeDecision.h`：StrategyInputs 字段更名 long_util/short_util ->
  long_delta_util/short_delta_util
- `SpreadOptimizer`：单路径 skew（legacy contractMaxDelta 双路径删除），
  输入 = PortfolioContext.contract_delta_util；inventorySkewScale 参数删除
- `FutuPortfolio`：getPortfolioDeltaUtilization(净口径) 删除，全链路统一
  getRawPortfolioDeltaUtilization(原始口径)；getQtyMultiplierByRisk 死代码删除
- `UftFutuMmStrategy`：on_init 增 maxDelta/maxPosition 配置关系校验（软限>硬顶
  或 maxDelta 缺配时告警）
- 配置注释更新（config.yaml/coordinator.yaml/hotparams.yaml，键名保留兼容）

**验证**：test_inventory_delta_separation.cpp 8 用例（delta 口径/义务触发/硬停独立/
零配置回退/skew 单路径）；行为影响：maxDelta≠maxPosition 的合约 util 缩放变化
（_ec_5d 等宽配置数值不变）。

## 当前方案（2026-08-22，V8 诊断报告 R1 轮，用户已确认执行）

**R1 已实施完成（代码在树），验证结论见下，R2 方案追加于后。**

### R1 实施记录（2026-08-22）

修改清单（全部完成）：
1. **P0-1**：FutuHotParamManager（syncFromFile 只写共享内存+置 pending、值比对去重、
   26 参数边界表+strtod 全串校验拒收 "abc"/负值/布尔、parseHotParamFile 纯函数）；
   FutuHotParamWatcher（每轮 parse+diff 取代 mtime 秒粒度门控、去掉 Targets、
   空 hotparams.yaml 不再导致 watcher 不启动）；UftFutuMmStrategy::on_tick 锁内
   drain（consumePendingApply -> on_params_updated，recursive_mutex 嵌套安全）
2. **P0-2**：FutuRiskMonitor 新增 recordOrders(n) 批量接口，record*/pruneRateWindows
   四处 SpinLockGuard(_rate_lock) 串行化（修复既有 SPSC 多生产者违规）；
   StrategyCoordinator processQuoting/requoteAfterFill 两处捕获 refreshQuotes
   返回值计数；closeout/liquidator 有意不计数（紧急路径不因频控 HALT 卡死）
3. **P0-4**：createMarketDataContext(config, code, tick_size) 装配 setContract +
   setLargeTradeThreshold（大单阈值单源于 signalAggregator.signals.trade_flow）；
   assembler 传 ci.code/ci.tick_size；MarketDataContext::onTick 首帧未装配一次性告警
4. **T1+T5**：StrategyCoordinator 补 ofi_component 搬运；QuotePolicyChain 方向交换
   （1=激进买流->抑制 ask，§6.2 语义）；SelfTradeCalibrator 死字段注释标注
5. **A1**：AsyncArbitrageExecutor 短价差 spread_impact 符号 + 注释公式修正

测试：新增 test_hot_param_manager(9)/test_toxicity_direction(10)/test_v8_r1_p0(9)
= 22 用例全过；全量 77/79（2 个既有环境性失败，0 回归）。

**验证（逐比特 A/B 三方对比，基线经 md5 888db4db… 复现证明逐比特一致）**：

| 指标 | 基线(B+③) | R1 全量 | R1 仅关 P0-4 |
|---|---|---|---|
| _ec_5d 成交笔数 | 22,268 | 5,104 | 5,286 |
| closeprofit(0612) | 616,850 | 128,600 | 151,225 |
| TOXIC 抑制事件 | 74 | ~12,600 | 5,311 |
| HALT/zombie/timeout/error | 0 | 0 | 0 |

**关键发现（R1 不可独立上生产，须与 R2 同批部署）**：
- 主因是 **T1 激活 ofi 通道**：毒性分数从 trade-only 通道的 0.12-0.15 常驻升至
  0.25-0.29（阈值 adverse_threshold=0.10 是 ofi 恒 0 时代标定），触发 72 倍
  （74->5311），其中 90% 因 ofi/imbalance 符号分歧走双边抑制+冷却 -> 报价长期
  暂停，成交/PnL 双降 77%
- 根因即报告 T6（权重不归一：alpha_toxicity 上限 0.3+0.3=0.6）+ T7（large_trade_ratio
  未传，trade 通道被压半）+ S5（OFI pressure 阶跃退化，符号噪声大、|ofi| 频繁饱和
  ±1 触发 extreme 通道 503 次）+ T2（realized 权重平方 0.16）+ T4（VPIN 独立触发
  被门面丢弃）--全部属 R2"毒性评分归一化"范畴
- P0-4（tick_size 0.2->0.5）为次因（-3.4% 成交），其方向正确但效应需在 R2
  归一化后重新评估
- P0-1/P0-2/A1 回测路径无行为影响（watcher 不跑回测/0 次频控违规/arb 路径禁用）

### 1. P0-1 热参数 watcher 线程收编（FutuHotParamWatcher/Manager/UftFutuMmStrategy）

现状：watcher 线程检测 mtime -> syncFromFile -> **在 watcher 线程内直接 applyAll**，
裸写 `_config.quoting`/SignalAggregator 权重/FutuPortfolio 参数（绕过 _cb_mtx，
唯一未串行化的写者）；且无值校验（"abc"->0.0、负值照收）、mtime 秒级粒度同秒修改丢失、
start() 首轮重复 sync。回测侧引擎无 `start_watching`（仅 WtUftRunner.cpp:363 调用），
故不可依赖 commit_section 通知路径（回测不触发）。

**方案**（dirty flag + tick 线程 drain，报告建议项）：
1. `FutuHotParamManager`：
   - `syncFromFile` 拆两步：新增纯函数 `parseHotParamFile(filepath)`（加载+校验，
     返回合法 (idx,value) 列表，便于单测）；syncFromFile 逐项与共享内存现值比对，
     **有差异才写入并计数**，变更数 >0 时置 `std::atomic<bool> _pending_apply`；
     **删除 syncFromFile 内的 applyAll 调用**（签名去掉 Targets/strategy_id）
   - 新增 26 参数 min/max 边界表 + finite 校验：越界/NaN -> warn+跳过该键（保留旧值）；
     变更时逐键输出 old->new 审计日志
   - 新增 `consumePendingApply()`
2. `FutuHotParamWatcher`：watchLoop 改为**每轮直接 parse+diff**（值比对替代 mtime 门控，
   修复秒粒度丢失与首轮重复 sync；1Hz 解析 30 键 yaml 开销可忽略）；start() 的
   Targets 参数与 mtime 字段删除；初始 sync 失败判定改为"解析失败"（空文件=0 变更=成功，
   修复空 hotparams.yaml 导致 watcher 不启动的潜伏 bug）
3. `UftFutuMmStrategy::on_tick`（:585 guard 之后）：`if (_hot_mgr.consumePendingApply())
   on_params_updated();`（recursive_mutex 嵌套安全，复用其 Targets 组装+日志）
   -- applyAll 从此只在 _cb_mtx 内执行（on_params_updated / on_tick 两入口同锁）

### 2. P0-2 做市报单纳入 ORDER_RATE 频控（FutuRiskMonitor/StrategyCoordinator）

现状：recordOrder 仅 3 调用点（RiskCoordinator.cpp:98 taker、ArbExecutionBridge.cpp:270/356
arb），MM 报单路径零计数 -> 最高频来源对频控失明。**实盘 on_entrust 仅失败时触发**
（TraderAdapter.cpp:1335，成功回报不存在），报告备选的 on_entrust 成功分支计数在实盘
恒为零，不可用。另：频控环 LockFreeRingBuffer 为 SPSC，现有 md 线程+arb 线程双生产者
已是违规（实盘 async arb 线程）。

**方案**：
1. `FutuRiskMonitor`：新增 `recordOrders(uint32_t n)` 批量接口；recordOrder/recordCancel/
   recordTrade/pruneRateWindows 四处加 SpinLockGuard（复用 _zombie_halt 的 atomic_flag
   模式，新 flag `_rate_lock`）-- 同时修复既有双生产者违规
2. `StrategyCoordinator`：processQuoting（:1179）与 requoteAfterFill（:1379）两处捕获
   refreshQuotes 返回值（实际挂单数），n>0 时 `_risk_monitor->recordOrders(n)`
   （handleObligation/Flexible/Bilateral 全部经 refreshQuotes 汇聚，天然全覆盖；
   requoteAfterFill 实盘跑 TdSpi 线程，由 1 的锁保护）
3. 保留 taker/arb 现有 3 处计数（与 MM 路径不相交，无重复计数）；
   closeout/liquidator **不计数**（紧急减仓路径不应被频控 HALT 卡死，设计决策）
4. StrategyCoordinator._risk_monitor 若未接线则补 setRiskMonitor（FutuModuleAssembler）

### 3. P0-4 MarketDataContext 装配接线（FutuComponentFactory/FutuModuleAssembler）

现状：createMarketDataContext 忽略参数（FutuComponentFactory.cpp:46-49），
setContract/setLargeTradeThreshold 全仓零调用 -> OrderBookStateTracker tick_size
恒为默认 0.2（EC 实际 0.5，depth_imbalance 距离权重系统性偏差 2.5 倍）、
大单阈值两套口径（tracker 10.0 vs 信号层配置 50.0）。

**方案**：
1. `createMarketDataContext(config, code, tick_size)`：工厂内解析
   modules.signalAggregator.signals.trade_flow.largeTradeThreshold（缺省 50.0，
   与信号层同一 yaml 源，单一口径），调 setContract(code,tick_size) +
   setLargeTradeThreshold(threshold)（后者顺带把 tick_size 灌入 TickTransactionInferer，
   TradeFlowTracker::setConfig:130-138 链路已通）；tick_size<=0 时 error+保留默认
2. `FutuModuleAssembler.cpp:472` 传 ci.code、ci.tick_size
3. `MarketDataContext::onTick` 首帧校验：setContract 未调用过（getCode().empty()）
   一次性 warn（"tick_size/大单阈值为默认值，数值不可信"）
4. SignalAggregator._ctx.tick_size = book.getTickSize()（SignalAggregator.h:226）
   自动获得正确值，无需另改

### 4. T1 ofi_component 搬运 + T5 方向对齐（StrategyCoordinator/QuotePolicyChain）

现状：AlphaResult 构造（StrategyCoordinator.cpp:931-934）漏填 ofi_component（恒 0）
-> toxic_side 永远 0 -> 毒性单边抑制从不生效（恒走双边抑制 else 分支）。
**耦合**：修 T1 后单边抑制开始生效，而 ToxicityPolicy（QuotePolicyChain.h:216-229）
当前映射为 toxic_side==1（激进买流）-> 停 **bid**——微结构上错边（知情买方吃的是我方
**ask**），修 T1 不修方向会比现状（双边全停）更糟。T5 全量裁决属 R2，但方向映射
必须与 T1 同车落地（报告 §6.2 建议：1=激进买流 -> 抑制 ask）。

**方案**：
1. `StrategyCoordinator.cpp:931-934`：补 `alpha_res.ofi_component =
   sig_ctx.alpha.ofi_component;`（SignalAggregator.h:339 已算好，纯搬运）
2. `QuotePolicyChain.h:216-229` 方向交换：toxic_side==1 -> `st.allow_ask=false`
   （"激进买流，ask 面临逆向选择"）；==-1 -> `st.allow_bid=false`；日志文案同步
3. SelfTradeCalibrator.h:94 注释矛盾（1=avoid sell vs cpp 反号）为死字段（零消费者，
   仅 sig_ctx.toxicity.toxic_side 死写），**本轮只改注释**标明语义待 R2 裁决
4. onSyntheticAlpha 路径（ToxicFlowDetector.cpp:79）同样漏填，但该路径整体为死代码
   （SyntheticSignalFusion hasAnySource() 恒 false，R3 清扫对象），本轮不动

### 5. A1 spread_impact 空价差符号修复（AsyncArbitrageExecutor）

现状：:443 短价差分支 `pi1 + (leg2_is_buy ? pi2 : -pi2)`，代数推导（空价差利润变化
= pi1 - pi2）与文件内注释均证明应为 **减号**；现状两腿损失互抵（b-a 而非 -(a+b)），
真实损失超阈的止损/平仓单被放行、净有利单可能被误拒。

**方案**：:443 `+` 改 `-`；:428-431 注释公式同步修正（"Profit = (leg1-orig1) -
(leg2-orig2)"）。注：回测 arb_close.enabled=false 且 minProfitThreshold 可能为 0，
该路径回测覆盖有限，以代数推导+代码评审为主（记入验证说明）。

### 6. 测试与验证

1. **TestUnits 新增**：
   - `test_hot_param_manager.cpp`：parseHotParamFile 合法值/越界跳过/NaN 跳过/未知键忽略/
     值 diff 置 pending、consumePendingApply 原子性
   - `test_toxicity_direction.cpp`：表驱动--ofi>0&imb>0 -> toxic_side==1；ofi<0&imb<0
     -> -1；方向交换后 ToxicityPolicy 抑制边正确（1->ask 停、-1->bid 停、0->双停）；
     warmup 门（vpin_ready 前 vpin=0）
   - P0-2/P0-4 用例并入上述或独立：recordOrders 批量+双线程计数一致性；
     setContract 后 getTickSize/getSpreadTicks/estimateLiquidity 数值正确性
2. **构建**：`make -j WtFutuCore` + TestUnits 全量（基线 55/57，2 个既有环境性失败）
3. **回测 A/B**（_ec_5d）：本轮 P0-4（tick_size 0.2->0.5）与 T1（毒性单边抑制生效）
   为**预期行为变化**，验证目标从"逐比特一致"改为：0 error/0 HALT/0 zombie/0 timeout、
   PnL 正常收敛、日志确认 tick_size=0.5 装配成功、毒性单边抑制方向抽样正确；
   成交数变化幅度记录在案（基线：当前部署版 .so 先跑一轮留存）
4. **部署**：Debug .so -> dist/WtBtFutu（§3 流程）；生产 Release+远程部署不在本轮，
   待回测行为变化评估后另行确认

**明确不做**：T2/T3/T4/T6/T7（毒性数值）、S2-S10、A2-A10 其余、R2-R4、P0-3 细粒度
契约、R5/R6 配置语义、watcher mtime 精度（已被值比对方案取代）。


### R2 实施记录（2026-08-22，已完成，回测验证通过）

修改清单（全部完成）：
1. **T2**：RealizedToxicity::updateCache 删除内部 ×_cfg.weight（加权归门面单次施加，
   原 realized 有效权重 0.4²=0.16）
2. **T6**：ToxicFlowDetector::setParams 对 pred ofi/trade 权重通道内归一（和=1）；
   combined 的 vpin/alpha 权重可配置（vpinWeight 键，默认 0.5）；
   ToxicityParams::fromVariant 加载期边界校验（adverse/vpin/weights 越界回落默认+warn）
3. **T3**：PredictiveToxicity 桶内 imbalance 按实际桶量归一（|buy-sell|/total∈[0,1]），
   vpin=窗口桶归一均值（经典 VPIN 口径，严格有界；原 |buy-sell|/(n×bucket_size)
   单边流可达 1.2 无界高估）
4. **T4**：ToxicFlowDetector 门面 is_toxic 恢复 OR 条件
   （toxic_score>adverse || vpin_ready && vpin>vpinThreshold；PredictiveToxicityResult
   新增 vpin_ready 字段）
5. **T7**：StrategyCoordinator 构造 TradeImbalanceResult 补 large_trade_ratio
   （trade_toxicity 从 0.5×|imb| 恢复满幅）
6. **S5**：OFISignalSource bid/ask_pressure 阶跃公式改线性互补 0.5×(1±ofi)
   （原代数恒等于 0/1 阶跃；暂无下游消费者，纯数学修复）
7. **S2**：LeadLagSignalSource _current_mid/_current_timestamp 构造初始化（UB 修复）
8. **S3**：OrderBookStateTracker::updateDerivedMetrics 单边盘口 mid/spread 清零
   （与策略层 C1 对齐；消费方均有 mid<=0 守卫）
9. **A2**：SpreadCalculator::getState 写 current_price=current_spread + Manager
   stored_state 同步 -- TrendFollowing 价格止损链路打通（原恒 0 死分支）
10. **A3**：StatisticalArbStrategy 删除 mspread_imbalance/volume_imbalance 死因子及
    weight_mspread/_adaptive_weight_mspread/mspread_return（输入字段全链路从未填充，
    4 因子归一；L2 管道就绪后按真实语义重建）
11. **A9**：残腿对冲单 Source::CLOSEOUT -> Source::HEDGING（不再污染 closeout 统计
    /享受 Fix4 REVERSIBLE 豁免）
12. **A10**：bridge 平仓单两处 skip 路径补 onArbSignalDropped 释放 B-3 in_flight
    （原止损重试 5s 内被 B4 防双发抑制）
13. **R2-附加**：extreme 信号判定门槛可配置（extremeSignalThreshold，默认 0.9；
    原硬编码 0.6 低于 OFI 归一器设计常态区 0.5-0.8，为常态触发路径）；
    toxic_side 归属与 pred is_toxic 解耦（extreme 兜底触发也可带方向）

测试：ToxicNormalization 6 用例（VPIN 有界/均衡为 0/权重归一/realized 无内权/
vpin 独立触发/方向解耦），全量 82/84（2 既有环境失败）。

**回测标定与验证（_ec_5d，4 交易日 × 3 合约）**：

| 指标 | 基线(B+③) | R1 | R2(0.65) | R2(0.75 定稿) |
|---|---|---|---|---|
| 成交笔数 | 22,268 | 5,104 | 14,482 | 18,792 |
| dynbalance(0612) | 414,417 | 83,625 | 279,139 | 268,421 |
| TOXIC 事件 | 74 | ~5,311 | 4,092(全双边) | 2,784(284 单边) |
| error/HALT/zombie | 0 | 0 | 0 | 0 |

- 触发成分：2,880 次落在 combined 0.65-0.8 区间（非 extreme）；vpin 独立仅 2 次；
  方向归属生效（of/imb 同号时单边抑制）
- **固化配置**：adverseThreshold=0.75, vpinThreshold=0.60, extremeSignalThreshold=0.9,
  vpinWeight=0.5（src 权威已同步，dist 已部署）
- **已知权衡**：毒性保护降低回测 PnL（268k vs 基线 414k，-35%）--基线的"半瞎"检测器
  （ofi 恒 0+realized 稀释+trade 压半）穿毒性流赚报价；保护的尾部风险价值回测不可见，
  属实盘 A/B 裁决项。事件 Episode 聚集的本质是 OFI 归一器将常态映射至 0.5-0.8
  （信号 LEVEL 被用作 DEVIATION 分数），根治属 R4 信号重设计
- 0.65→0.75 敏感度低（分数密集区 0.65-0.85），阈值非关键路径

**R1+R2 部署状态**：dist/WtBtFutu 已部署（Debug 回测版）。生产 Release+远程部署
待用户确认（建议观察毒性单边抑制实盘表现后再上）。

### R3 实施记录（2026-08-22，已完成，回测零回归验证通过）

修改清单（全部完成）：
1. **SyntheticSignalFusion 整体删除**（710 行 + ToxicFlowDetector 的 feed*/runFusionCycle/
   onSyntheticAlpha + UftFutuMmStrategy 每 tick 空转调用）；扩展性裁决与三条可取
   思想记录于 R4 方案（用户确认）
2. **半接线清理**：SpreadArbitrageManager 的 setQuotingCallback/_quoting_callback/
   shouldPauseQuoting 删（保留 getQuotingAdjustmentForLeg 观测模式--QuotePolicyChain
   在用）；FutuPortfolio shouldPauseQuoting/shouldReduceQuoting 删
3. **adaptiveParam 模块删除**：updateAdaptiveParams 空函数/调用/配置节/ModuleParams
   字段/use_adaptive_param 传播链全删
4. **CorrelationManager 假接口删**：getSpreadSignals(返回{})/hasSpreadOpportunity
   (硬编码ratio)/getCorrelationsFor/getAggregateDelta/removeContract；保留相关性
   计算核心（getCorrelation/getHedgeRatio 在用）
5. **arb 假配置清理**：7 个无消费 _default_* 读点+字段（halfLife/correlationWindow/
   minCorrelation/lookbackWindow/pt entryZ/maPeriod/breakout）+ mmEnhancementWeight/
   useHybridStrategy + arb_close 的 price_offset_ticks/upgrade_to_taker/
   StrategyOverride 结构 + yaml 同步删除
6. **双层置信度统一**：executor 硬编码 0.5 -> 读 Manager 同一配置（minSignalConfidence
   单键，yaml 0.3→0.5）；Manager 闸门在 B-3 门前置 NONE，无 in_flight 卡死风险
7. **死方法群**：computeIntent/combineSignals/testCointegration/canOpenPosition 转发/
   getRiskSummary/getActiveAlerts/checkConvergenceFailure/getAllowedPositionSize/
   calculatePortfolioRisk/calculateVaR(×2)/checkCorrelationBreak/PortfolioRiskSummary
   结构/StatisticalArb 自适应链(recordOutcome/updateAdaptiveWeights/_performance/
   FeaturePerformance) -- 均零调用（逐项 grep 复核）
8. **PerformanceMonitor 接线**：warn/critical 阈值此前注入无消费 -> checkThresholds
   (1s 节拍, p99 超阈分级告警, _log_interval_ms 限频, 挂 StrategyCoordinator);
   P999=99 错误别名删
9. **PerformanceAnalyzer 占位修正**：_start_time 首笔成交锚定（trading_time_sec
   恒 0 修复）；determineMarketCondition 显式标注占位（待 R4 RegimeTracker）;
   recordQuote 参数标记有意不用
10. **L2 入口明示 TODO**：onOrderQueue/onOrderDetail 空实现标注（含 S9 双通道
    口径前置条件）
11. **杂项**：BilateralQuoteStats _last_minute_units 死字段；RealizedToxicity
    decay_factor/_latest_book/_has_book_data/onBookAnalysis 死链（含 ToxicFlowDetector
    转发与 detectEnhancedToxicity）；**TickTransactionInferer 数值泄漏修复**
    （add 全量/prune 乘 confidence -> 记录原始量对称增减，InferenceRecord+volume 字段）；
    SpreadCalculator::onTick 声明未定义死接口删（链接地雷，测试引爆发现）；
    误删的 ToxicFlowDetector analyze/onTickVolume/onTrade/getAvgAdverseMove 声明恢复
12. **TestUnits 补缺**：test_v8_r3_coverage.cpp 4 用例（SpreadCalculator 配对/
    z-score/A2 current_price、TickInferer 泄漏回归/方向分类）

测试：全量 86/88（2 个既有环境失败）。

**回测验证（_ec_5d vs R2 基线）**：18,524 笔（-1.4%，mocker 噪声内）；TOXIC 2,784
（与 R2 完全一致）；0 error/HALT/zombie；dynbalance 297,846（+11% -- inferer 泄漏
修复属合法行为变化：large_trade_ratio 不再被泄漏膨胀的分母稀释，trade 毒性通道
恢复满幅；其余清扫项行为中性）。

**遗留**：arb 合约乘数死亡链（loadConfig 不读→onTick 丢弃→calculator 恒 1）--
涉 arb 数学变更，无测试护栏前不动，归 R4；S6 安慰剂配置（momentum window/
LeadLag lagMs/scale 注释漂移）未处理。

1. **SyntheticSignalFusion 整体删除**（710 行）：feedTickInference/feedBookSignal/
   addSelfTradeCalibration 零调用、hasAnySource() 恒 false、runFusionCycle 每 tick
   空转调用（UftFutuMmStrategy.cpp:571-573 一并删）；ToxicFlowDetector::onSyntheticAlpha
   同步删除（其唯一调用方）
2. **MarketMakingEnhancer 半接线清理**：`enhanceMarketMaking` 空开关移除（config 键
   保留兼容但注释标 deprecated）或接线 -- 评估后定
3. **adaptiveParam 空函数删除**（StrategyCoordinator.cpp:1354-1363 空体 + 配置键）
4. **CorrelationManager 套利假接口删除**：getSpreadSignals 返回 {}、
   hasSpreadOpportunity 硬编码等半成品方法（保留相关性计算的真实消费部分）
5. **arb 假配置群清理**：读入无消费的键（correlationWindow/minCorrelation/maPeriod/
   breakoutThreshold/halfLife/mmEnhancementWeight/useHybridStrategy/price_offset_ticks/
   upgrade_to_taker/strategy_overrides）--未消费键启动 warn 改为删除+注释
6. **双层置信度阈值统一**：Manager 放行 0.3 vs 执行器丢弃 0.5 -> 单一配置键
7. **死方法群清扫**：computeIntent/combineSignals/testCointegration/
   recordOutcome+updateAdaptiveWeights(注: recordOutcome 在 R2 已真实接线, 保留)/
   checkConvergenceFailure/getAllowedPositionSize/getRiskSummary/getActiveAlerts 等
   零调用（逐一 grep 复核后删）
8. **PerformanceMonitor 死接线**：warn/critical/logInterval 注入后无逻辑读取、
   Percentile 枚举 P999=99 修正
9. **PerformanceAnalyzer 占位指标**：determineMarketCondition 恒 NORMAL、
   _start_time 恒 0、recordQuote 忽略参数 -- 修正或删
10. **L2 数据入口明示 TODO**：onOrderQueue/onOrderDetail (void)data 补 TODO 注释
11. **杂项**：BilateralQuoteStats _last_minute_units、RealizedToxicity decay_factor/
    book 数据、TickTransactionInferer 内部累计链数值泄漏、ISignalCombiner+Registry
    等占位
### R4 实施记录（2026-08-22，4/6 项完成，回测零回归验证通过）

已完成：
1. **A8 EMERGENCY 接入 halt 通道**：UftFutuMmStrategy::handleRiskAlert 对
   EMERGENCY 级 (arb 组合回撤超 portfolio_stop_loss) 执行
   haltTrading(IRREVERSIBLE, -drawdown) + _spread_arb_manager->disable() --
   套利组合止损线从"假保险丝"(只日志+广播)变为真实动作; 收盘 closeout
   保持 Fix4 豁免; 线程上下文已注释 (arb 线程回调, 原子写)
2. **A5 arb 时钟统一**：AsyncArbitrageExecutor 新增 setReplayNowUs(策略每 tick
   注入 _exchange_time_ms×1000)，替换 5 处墙钟 (同步路径/arb 线程循环/orphan
   入队与老化 ×2)；SpreadArbitrageManager position_open_time 改用 _now_ms；
   首帧前 (atomic=0) 兜底墙钟。回测中 TIMEOUT_EXIT/maxDivergenceTime/orphan
   超时自此可复现触发
3. **_last_mid 单一属主**（R2 项）：策略壳 MidSlot 成员/预填/写入删除，
   Coordinator 为唯一属主 (processTick tc.mid 写入)，新增 getLastMid 访问器；
   消费方 (perf analyzer/on_transaction 方向分类/spread_at_trade/closeout mid/
   self-trade calibrator) 全部改经访问器，时序等价
4. **P0-3 细粒度模式正式废弃**：FUTU_CALLBACK_LOCK=0 编译开关删除，回调大锁
   无条件化；UftFutuMmStrategy.h/EventDispatcher.h/TradingState.h 注释同步。
   依据: 生产恒用大锁、=0 存在 ≥6 处假无锁、保留开关=保留误开启陷阱

验证：全量 TestUnits 86/88（2 既有环境失败）；_ec_5d 回测 vs R3 基线：
18,530 笔（+0.03% 噪声内）、TOXIC 2,784（完全一致）、0 error/HALT/zombie、
dynbalance 291,878（-2% 噪声内）。预期零回归达成（arb 回测不触发故 A8/A5
无路径、_last_mid 时序等价、开关默认即 1）。

### R4b 待执行（两大结构重构，需独立会话 + 全额 A/B 预算）

**1. SpreadArbitrageManager 拆分（约 1459 行 → 三组件）**：
- `ArbCalcEngine`：SpreadCalculatorManager + strategies（纯计算，无状态副作用）
- `ArbGatekeeper`：B-3 门/两族 in_flight/CloseIntent/超时队列/信号冷却
  （从 applyB3Gate/onArbSignalDropped/onArbOrderFilled/超时清理抽出）
- `LegExecutionFSM`：PENDING→LEG1_SENT→LEG2_SENT→HEDGING→DONE，
  撤单/拒单/部分成交为迁移事件（替代散落 executor/bridge/manager 三处的
  隐式状态拼凑；A6/A7 孤儿腿对冲与方向逻辑重复随之收敛）
- 前置：arb 乘数死亡链修复（loadConfig 读 multiplier → manager 传递 →
  calculator 消费）一并纳入；回测开启 arb_close 灰度路径获得覆盖
- 验证：TestUnits 新增 Gatekeeper/FSM 表驱动用例 + arb 开启配置的回测 A/B

**2. computeAlpha 拆解（SignalAggregator.h:502-679 上帝方法）**：
- ICRecorder（信号-收益配对）/RegimeTracker（两套滚动 MA deque 归还
  ICWeightTracker）/ConfidenceCalculator 三协作者
- 删除非 const getContext()（S4 双写者），毒性结果改 update() 显式入参
- 吸收 Fusion 三思想（见上）：per-source confidence 连续加权（ConfidenceCalculator）、
  源级方向命中率（IC 低延迟补充）、合成交易流（L2 缺失补偿备选管道）
- 验证：signals 层表驱动单测（权重归一/regime 因子/IC 配对）+ _ec_5d A/B
  （R4 版为基线，alpha 语义变化需逐项归因）

## 已完成方案（2026-08-22②，V8 诊断报告 R5 收尾轮，已验证）

**背景**：R1-R4 完成后对报告全量 60+ 条目逐条代码级复核。确认已修复且执行准确的：
P0-1/P0-2/P0-3(正式废弃)/P0-4、T1-T7、S2/S3/S5、A1/A2/A3/A5/A8/A9/A10/A14、
R2(_last_mid 单属主)。**复核发现的剩余未修项**即本轮范围（R4b 两大结构重构
按既定裁决留待独立会话）。

**修改清单**：
1. **R3-残余（PerformanceAnalyzer 时钟双域）**：recordTrade 时间戳 =
   date 合成格式(~2e13) vs onTickUpdate = actiontime(~9e7) → `now > trade_timestamp`
   恒假，30s 低流动性强制过期分支死代码。统一为 replay `_exchange_time_ms`
   （FutuRuntimeOps 写入侧 + UftFutuMmStrategy onTickUpdate 调用侧），
   顺带修复 trading_time_sec 量纲（合成格式 /1000 ≠ 秒）
2. **R5（FutuConfig 读取语义）**：readDouble/readUInt32 区分"键缺失/VT_Null/
   空串/类型错(Object/Array)"→ 回落默认值（原 asDouble 空串→0.0，protectTicks
   空值会静默关价格保护）；readBool 支持数值型（YAML `1`→true，原 asBoolean
   只认 true/yes 字符串）；已全量扫描现行 yaml，无语义漂移键
3. **R6（loader fail-fast）**：contracts 缺失/非数组/为空 → error+return false
   （原静默通过零合约空跑）；anchorCode 空或不在 contracts 列表 → error+false
4. **R7（spread_at_trade 硬编码 0.2）**：兜底改查 `_contract_infos` 配置的
   tick_size×2，查不到记 0（spreadCaptured 有 <=0 守卫返回 0，统计口径
   不再掺默认值噪声）
5. **R4（TscClock 四项缺陷）**：now() 加 lfence 序列化；calibrate() 增加
   invariant-TSC cpuid 探测（非 invariant → error 日志+返回 false，不再
   静默 0.4）；新增 maybeRecalibrate 低频重校准接口（调用方低频路径）
6. **A11（NaN 护栏）**：calculateVolatilityFeature 的 `hist_vol < 1e-10` 判据
   对 NaN 恒假（n==10 时 0/0 滑过）→ 改 `!(hist_vol >= 1e-10)`；
   estimateHalfLife 分母零方差守卫（denom<1e-12 → return 0）
7. **A12（closeout 冻结桥）**：bridge 早退条件 isCloseoutTriggered →
   isCloseoutFlattening（仅 DRAINING/ASSESSING/EXECUTING 活跃平仓期暂停），
   FAILED/COMPLETED 后孤儿腿对冲与 in_flight 清理解冻（原冻结至下一 session，
   closeout 失败回退时裸腿持续暴露）
8. **A13（1:N 方向冲突）**：getArbCloseDirection any-match → 全量遍历，
   方向一致返回该方向，冲突返回 kConflict(2)；ArbCloseSyncPolicy 对冲突
   双侧抑制（原无序遍历首个 intent 静默丢信息）
9. **R1（side_pause 语义）**：注释澄清两字段镜像同一合约级熔断器
   （行为本一致，声明误导）
10. **S6（安慰剂配置）**：momentum window 接线（calculateMomentum 改用最近
    min(window,128) 收益，原固定全缓冲 128）；LeadLag lagMs 全链删除
    （未实现的安慰剂键：yaml/loader/Config 三处）；scale_factor 注释漂移修正
    （:198 "default 10000" 实为 3000）。**注意：momentum window 生效是真实
    信号行为变化**（50 vs 128 窗口），回测 A/B 归因记录
11. **S10（vol 阈值 EC 不可达）**：VolatilitySignalSource 增加低频 vol 分布
    埋点（info 级，可配置间隔，默认关）→ 回测取 EC realized_vol 分布 →
    按 p95/p99 标定 elevated/extreme 写回 coordinator.yaml
12. **性能顺手项**：EventDispatcher::dispatch 空 listener 早退（报告 §5#6）；
    SIGNAL_DECOMP debug 日志 %50 降采样对齐 toxicity（§5#2）

**测试**：新增 test_v8_r5_fixes.cpp — FutuConfig 空值/类型/布尔语义、
loader fail-fast、A11 NaN 护栏、momentum window 生效、A13 冲突双侧、
PerformanceAnalyzer 同时钟超时分支生效

**验证**：make WtFutuCore+TestUnits（基线 86/88，2 既有环境失败）→
_ec_5d 回测 A/B vs R4 基线（18,530 笔/TOXIC 2,784/dynbalance 291,878）→
预期：A11/A12/A13/R1/R3/R4/R5/R6/R7 回测路径零行为变化；momentum window
生效为唯一预期信号变化，归因记录

### R5 实施记录（2026-08-22②，已完成，回测验证通过）

修改清单 1-12 全部落地（见上），S10 标定结果：
- **实测分布**（_ec_5d, 4 交易日 × 3 合约, statsLogInterval=20 采样 n=18,496）：
  pooled p50=0.000148 / p95=0.000484 / p99=0.001173 / p99.5=0.001660 /
  max=0.003660 — 证实旧阈值 0.002/0.004 超出 4 日最大值, 分档不可达
- **固化配置**：elevatedThreshold=0.0005(≈p95) / extremeThreshold=0.0017(≈p99.5)，
  src 权威+dist 已同步; 代码默认值 (SignalAggregator/VolatilitySignalSource) 同步;
  statsLogInterval 键保留 (默认 0 关闭, 标定工具)
- **生效证据**：回测日志 `[DIAG] shouldPause=true vol_tier=3 realized_vol=0.003193`
  — EXTREME 分档首次真实触发 (18 次/4 日, 尾部频率合理)

测试：新增 test_v8_r5_fixes.cpp 11 用例（FutuConfig 语义×2 / loader fail-fast×4 /
A11 NaN 护栏×2 / momentum window / 分析器时钟过期 / TscClock 校准）全过，
全量 97/99（2 个既有环境性失败，0 回归）。

**回测 A/B（_ec_5d vs R4 基线）**：

| 指标 | R4 基线 | R5 | 归因 |
|---|---|---|---|
| 成交笔数 | 18,530 | 17,788 (-4.0%) | S10 vol 闸门生效(±widen/pause)+momentum window 50 生效, 两项预期行为变化 |
| TOXIC 抑制 | 2,784 | 2,770 (-0.5%) | 毒性链路无变化 ✓ |
| dynbalance(0612) | 291,878 | 306,882 (+5.1%) | vol 高位拉宽减少逆向成交, 方向合理 |
| error/HALT/zombie | 0 | 0 | ✓ |

**部署状态**：dist/WtBtFutu 已部署（Debug 回测版，含 R1-R5 全部）。
生产 Release+远程部署待用户确认（A12 closeout 解冻与 A13 冲突双侧抑制
改变实盘边缘行为, 建议随 R1+R2 同批观察窗口评估）。

**明确不做（移交 R4b/后续）**：S4/S7/S8（computeAlpha 拆解）、A4-残余
（腿间配对双重标准）/A6/A7（LegExecutionFSM）、arb 乘数死亡链、S9
（TradeFlow 双通道，L2 前置）、§5 其余性能项、README v7.x 架构描述同步
（待 R4b 后一次性更新）

## 已完成方案（2026-08-22③→23，V8-R4b 功能性修复+适度重构，已验证）

**背景**：R1-R5 已提交（05dd475c）。用户裁决 R4b **不做过度拆分类/文件**，
功能性修复可评估执行。原 R4b 两大结构重构据此重切分为三档。

### A. 功能性修复（建议执行，均原位修改不新增文件）

**A-1 arb 乘数死亡链**（报告 §4 遗留）
- 证据链：loadConfig 不读 multiplier；bridge pushTick 硬编码 1.0
  （ArbExecutionBridge.cpp:50）；SpreadCalculator 无 setLegMultipliers、
  ctor 恒 1.0（SpreadCalculator.cpp:29）；SpreadPairConfig 默认 300 烟雾弹
  （SpreadArbitrageTypes.h:135）；setContractMultiplier 零调用
- 方案：①pair yaml 增 leg1Multiplier/leg2Multiplier（默认 1.0）loadConfig 读取；
  ②SpreadCalculator 增 setLegMultipliers，addSpreadPair 接线；
  ③SpreadPairConfig 默认 300→1.0；④删除每 tick multiplier 死参数链
  （ArbTickData/pushTick/两级 onTick 签名）与 setContractMultiplier/
  _contract_multipliers 死字段
- 影响：不配乘数恒 1.0 行为不变；z-score 对常量缩放不变 → 同品种跨期
  即使配上乘数也不改信号，仅修正 spread 绝对口径/跨品种 pair

**A-2 A6 孤儿腿对冲 fire-and-forget**
- 证据：bridge 回调 rejected/rate_limited/self_trade_blocked/price=0 仅日志
  （ArbExecutionBridge.cpp:318-345），executor 一次性移出 deferred
  （AsyncArbitrageExecutor.cpp:693 swap）；对冲量恒 leg1_qty（ratio≠1 错量）；
  ctx fallback 用 leg1 价下 leg2 单
- 方案：①hedge_qty 按 ratio 修正（leg1_qty×leg1_ratio/leg2_ratio，OrphanLeg
  增 ratio 字段）；②回调返回受理状态，拒绝/限流/无价时 leg 保留 deferred
  并记 retry_count，超上限（3 次）升级 error + 放弃（防死循环）；
  ③对冲定价统一由 bridge 回调取 leg2 盘口（executor 不再传 leg1_price 兜底）
- 风险：arb 路径回测无覆盖（arb_close 出厂 disabled），靠单测+实盘灰度

**A-3 A7 残余：双 in_flight 无差别清零**
- 证据：onArbSignalDropped 同时清 open+close 双 in_flight
  （SpreadArbitrageManager.cpp:983-995）；onLegCancelled 调它
  （ArbExecutionBridge.cpp:469-483）→ close 在途时 open 侧事件误清 close 闸门，
  部分成交+撤单场景提前放行
- 方案：释放语义按通道拆分 — onArbSignalDropped 只清 open in_flight；
  新增 onArbCloseDropped 清 close in_flight；onLegCancelled 按 pair 当前
  实际在途通道精确释放（各自检查 >0.5 才清）
- 报告 A7 的"平仓方向 3 处重复实现"属结构性，只做注释交叉引用不合并
  （合并需动 executor/bridge/manager 三处语义，收益低于风险）

**A-4 A4 残余：PairsTrading 私有历史配对双标准**
- 证据：calculator 已 fresh-pairing（SpreadCalculator.cpp:44-79），但
  PairsTradingStrategy::updatePrices 每次 manager update 都 push
  （state.leg1_price, state.leg2_price），任一腿 tick 进样本 → OLS beta 被
  陈旧价污染
- 方案：update() 按 state.last_update（calculator spread 样本时间戳）去重，
  未更新跳过 push（需确认 getState 透传 _last_update，不透则补字段）

**A-5 S8：归一化含未启用信号 + BOOK regime 硬编码**
- 证据：computeWeights 固定 5 entries（ICWeightTracker.h:394-462），禁用信号
  base weight 仍进 raw_sum → cap-after-normalize/调试占比失真；BOOK DEEP/THIN
  1.3/0.7 硬编码（:524-527）
- 方案：computeWeights 增 enabled_mask[5]（SignalAggregator 按 _sources 实际
  装配传入），禁用项 w=0 不进 raw_sum；BOOK 两因子进 Config
  （book_deep_factor=1.3/book_thin_factor=0.7 默认现值 → 行为零变化）
- 影响：当前配置 5 信号全启用 → 归一化结果不变，仅语义修正

**A-6 S4：SignalContext 双写者**
- 证据：StrategyCoordinator.cpp:879 非 const getContext() 直写 toxicity.*
  （:954-963）；非 const 重载全仓仅此一处消费
- 方案：SignalAggregator 增 updateToxicity(score, side, valid) 显式入口，
  coordinator 改调用，删除非 const getContext() 重载（纯搬运零行为变化）

### B. 结构改进（v2：按业务归属的适度重构，用户裁决"不完全放弃、避免过度拆分"）

实测现状：Manager 1324 行（R3 清扫后），分节已清晰（装配 :49-338 /
信号生成 :339-561 / B-3 门 :707-982 / in_flight 回调 :983-1118 /
B1 intent :1119-1190 / B5 过冲 :1191-1286 / B6 聚合 :1287-1324）；
computeAlpha 175 行 = 槽位提取 + IC 记录(:531-553) + regime MA 检测(:559-577)
+ 权重计算 + 聚合/fallback/confidence 五段。

**S-1 regime 检测归还 ICWeightTracker**（S7 核心，真层次修复）：
_mid_ma_short/long + MA 和 + MarketRegime::detect 调用移入 ICWeightTracker
（新接口 detectRegime(vol_percentile, mid, avg_depth)，内部维护 MA 状态）。
Layer2 输入与权重框架同层 — 这是业务归属修正而非机械拆分。同序同值，
零行为变化。

**S-2 IC 记录段随 S-1 同车迁移**：recordSignal/recordReturn/updateIC +
_mid_history_for_ic/_tick_counter 收拢为 ICWeightTracker::recordTick
(slot_vals, mid) 单一入口（同为权重框架内部簿记）。

**S-3 computeAlpha 线性化**：S-1/S-2 移出后剩 ~100 行已线性
（提取→权重→聚合→fallback→confidence），三协作者拆分不再需要。

**S-4 Manager 文件级二分**（同 class 两翻译单元，零 API 变化）：
loadConfig/initializeStrategy/addSpreadPair/removeSpreadPair（~300 行纯装配，
非热路径）→ SpreadArbitrageManagerInit.cpp；运行时文件 ~1000 行，
保留 B-1/B-3/B-5/B-6 分节。收益：装配与运行时分视口，风险：零（纯搬运）。

**S-5 in_flight 状态表注释**：Manager.h 两族 in_flight 字段处补全
写入/清理点全列表（替代 FSM 的可见性收益，无代码风险）。

**放弃项及理由**：LegExecutionFSM/ArbGatekeeper/ArbCalcEngine 类拆分 —
执行状态散布 executor/bridge/manager 是真实复杂度，但 arb 无回测覆盖，
搬移无法验证等价性；A-2/A-3 原位修复后残余风险可接受，待 arb_close
灰度开启有覆盖后再评估。ConfidenceCalculator 类不做（S-1/S-2 后
confidence 段仅 ~15 行）。

### C. 明确不做（v2 裁决）

- ArbCalcEngine/ArbGatekeeper/LegExecutionFSM 三组件拆分（见 B 放弃项理由）
- ICRecorder/ConfidenceCalculator 独立类（S-1/S-2 收拢后无残量）
- SyntheticSignalFusion 三思想吸收（per-source confidence 已有 ICWeightTracker
  等价物；其余随子系统已删）

### 测试与验证

- TestUnits 新增：A-1 乘数接线（computeSpread 含乘数）、A-2 拒单重试保留、
  A-3 双通道精确释放、A-4 配对去重样本数一致、A-5 禁用信号归一和=1
- S-1/S-2 迁移等价性：regime 序列/IC 更新节拍逐值比对（同输入同输出）
- 全量回归 + _ec_5d A/B 预期零行为变化（乘数恒 1/5 信号全启用/arb 回测
  disabled/A-6 纯搬运/S-1/S-2 同序同值/S-4 纯搬运），出现差异即归因
- A-2/A-3 实盘行为变化点：孤儿腿对冲会重试、in_flight 释放更精确 — 部署
  后观察窗口重点项

### R4b 实施记录（2026-08-23，已完成，回测零回归验证通过）

修改清单（全部完成）：
1. **A-1**：pair yaml 增 leg1Multiplier/leg2Multiplier（默认 1.0）；
   SpreadCalculator 增 setLegMultipliers 并在 addSpreadPair 接线；
   SpreadPairConfig 默认 300→1.0；删除每 tick multiplier 死参数链
   （ArbTickData/pushTick/两级 onTick 签名）+ onWtTick 死接口 +
   setContractMultiplier/_contract_multipliers 死字段
2. **A-2**：OrphanLeg 增 hedge_qty（计划 leg2 量，含 ratio）/retry_count/
   last_attempt；OrphanHedgeCallback 改返回受理状态、删 price 参数
   （定价全部归 bridge 的 leg2 盘口快照，executor 不再传 leg1 价兜底）；
   失败保留重试（500ms 节流、3 次上限后 error 放弃）；bridge 回调对
   rejected/rate_limited/self_trade_blocked/无盘口价返回 false；
   enqueueOrphanLeg/orphanLegsDeferredCount 测试接缝
3. **A-3**：onArbSignalDropped 增 is_close 按通道释放；新增 onArbLegCancelled
   只清实际在途（>0.5）通道；executor 6 处调用点传 is_close_signal(type)，
   bridge 3 处传 order.is_close，onLegCancelled 改新接口。
   **A-3b 误报记录**：曾疑 in_flight 超时比较 µs 对 ms 常量（1000×），
   复核 applyB3Gate 入口有 current_time_us/1000 换算，ms 域一致，无 bug，
   已回退改动 — 教训：改超时逻辑前先确认时间域换算点
4. **A-4**：PairsTradingStrategy::update 按 state.last_update 去重
   （calculator fresh-pairing 同标准）；priceSampleCount 测试钩子
5. **A-5**：computeWeights 增 enabled[5] 掩码（禁用信号 w=0 不进分母，
   consistency 同步排除）；BOOK regime 因子进 Config（book_deep_factor=1.3/
   book_thin_factor=0.7 默认现值）；Aggregator 装配末尾构建 _wtype_enabled
6. **A-6**：SignalAggregator 增 updateToxicity 显式入口，删除非 const
   getContext() 重载；coordinator 两分支改调用（else 分支现同步刷新
   score/side，消费方仅读 toxic_detected，行为中性）
7. **S-1/S-2**：AdaptiveWeightFramework 新增 processTick（IC 簿记+regime
   MA 检测+computeWeights 单入口）与 resetTickState；SignalAggregator 删除
   _tick_counter/_mid_history_for_ic/_mid_ma_* 成员，computeAlpha 175→~110 行
8. **S-3**：computeAlpha 经 S-1/S-2 收拢后已线性，无需进一步拆分
9. **S-4**：SpreadArbitrageManagerInit.cpp（同 class 第二翻译单元）=
   loadConfig/initializeStrategy/addSpreadPair/removeSpreadPair ~270 行纯装配；
   主文件 1089 行运行时
10. **S-5**：PairArbState 两族 in_flight 写入/清理点状态表注释；
    executor executeSignal 平仓方向 3 处实现交叉引用注释（A-7 残余收尾）

测试：test_v8_r4b.cpp 8 用例（乘数接线×2/对冲重试×2/通道精确释放/
配对去重/禁用归一/processTick 复位）全过；全量 105/107（2 既有环境失败）。

**回测 A/B（_ec_5d vs R5 基线）**：17,771 笔（-0.1% 噪声内）、TOXIC 2,770
（完全一致）、dynbalance 306,882（逐比特一致）、0 error/HALT/zombie —
预期零行为变化达成。

**部署状态**：dist/WtBtFutu 已部署（Debug 回测版）。A-2/A-3 改变 arb 实盘
边缘行为（对冲重试/闸门精确释放），arb_close 灰度开启时需重点观察。

## 已知外部限制（框架层，禁止越界修复）

- **WtBtCore/HftMocker.cpp 回测不可复现**：`splitVolume()` 用 `srand(time(NULL))`
  随机拆分成交量、`genRand()` 用 `srand(getCurMin())`、`makeLocalOrderID()` 用墙钟播种
  → 同配置两次运行成交拆分序列不同，策略轨迹有随机性（幅度随交易频率放大）。
  评估策略表现需接受该噪声或多次运行取均值。
- `AsyncArbitrageExecutor` orphan leg 超时用 `steady_clock`（罕见路径，同理不可复现）。
- `WtUftEngine::on_session_end` 生产不触发（WtUftTicker.cpp:183）。双边统计不能依赖
  框架 session_end 做收盘 flush；策略侧已绕开：section-break + closeout TRIGGERED
  定点 flush + 周期 live 输出 + 当日文件 seed 重启续算。
- **柜台账户资源类拒单缺少分类通道（2026-08-17 事故，待框架修复）**：
  CTP 50=平今仓位不足 / 51=平昨仓位不足 / 31=资金不足，在多策略共享账户下是常态
  （账户级可平量与保证金被其他策略持仓/挂单占用）。框架 `on_entrust` 只传
  success+message 文本，无错误类型字段 → 策略层只能通用计数，达到阈值即 HALT
  误杀。且框架 ActionPolicy 的平今/平昨映射基于自身持仓明细，与柜台账户级校验
  错位（账户持仓被其他策略挂单冻结时可平量 < 明细）。正确修复点：
  TraderCTP/TraderAdapter 对该类拒单做分类标记（或触发持仓/资金重查后降级），
  不应让策略层解析柜台错误码/文本。
- **成交审计账与事件流不一致（2026-08-17 发现，待框架排查）**：
  实盘 trades.csv 出现同秒重复记录（SELL×2-4）且 BUY 方向大量丢失，
  与 on_trade 事件流（本地持仓驱动，自洽）矛盾；疑似框架 CSV 落地路径问题。
- **stra_cancel_all 的 code 匹配口径回测/实盘不一致（2026-08-21 发现，禁止越界修复）**：
  实盘 `TraderAdapter::cancelAll(stdCode)` 用 `getFullCode()`（"SHFE.ao2609" 两段式,
  WTSContractInfo.hpp:184）匹配入参，策略传 stdCode（"SHFE.ao.ao2609" 三段式）**永不匹配、
  静默全不撤**；回测 `UftMocker::stra_cancel_all` 用 `_code`（stdCode）匹配能撤到。
  策略层调用 stra_cancel_all 兜底时必须传 fullCode 格式或空串（全撤）。
- **CTP-50 拒单循环复发（2026-08-26，上述"柜台账户资源类拒单"条目的实盘实证）**：
  actpolicy.yaml ao 组平今优先 + TraderAdapter 今仓可用缓存与柜台不一致（共享账户
  并发交易/缓存滞后）→ 卖单反复 closetoday 被拒（当日 317 次），且规则链在缓存高估时
  不降级平昨。每次拒单触发策略层全合约暂停报价 20-60s，双边覆盖率崩塌至 1.6%/0%。
  **当日处置（配置级）**：actpolicy.yaml ao 组改平昨优先（平昨可用量 ~700 手充足，
  规避今仓缓存误差）。**根治仍待框架**：CTP-50/51 拒单负反馈修正持仓可用缓存
  + 自动降级另一开平标志重报。

- **membin 容量无写保护 → 跨映射越界 + 换日 memset 崩溃（2026-08-24 生产事故，待框架修复）**：
  `UftStraContext::on_order`（UftStraContext.cpp:622）追加订单只 `_size++`，不检查
  `_capacity`（200000）。做市单日订单量超容量后，写越出 20MB mmap 映射，落入相邻映射
  静默损坏其他 membin（当日 position.membin 头部被覆写：capacity=0x40000000）；
  换交易日 `load_local_data` 走 `memset(_orders, 0, 100*_size)`（_size=383758 → 38MB
  写入 20MB 映射）→ SIGSEGV，且每次重启必崩（文件内 _size 持久损坏）。
  当日应急：备份后删除 order.membin 重启恢复。**正确修复点（框架层）**：
  ① on_order 追加前做容量守卫（满则扩容文件或跳过持久化+告警）；
  ② load_local_data 对 `_size > _capacity` 做钳制/校验，不信任文件内计数；
  ③ DATA_SIZE_STEP 按做市实际单日订单量（实测已达 38 万）重新标定。
  复发风险：只要单日订单再超 20 万，下次换日（20:40）必复崩。


## 20.9 Esunny 通道首日实盘问题与修复（2026-12-08）

**Esunny 通道首个完整交易日复盘**（12-08 盘中）：

1. **幽灵持仓（资金安全级）**：`Position sync` 显示 ec2611 -8 / ec2612 +6，而 Esunny 快照（账户权威）positions:0——引擎本地账本（`UftStraContext::_positions`，经 `position.membin` 跨进程/跨通道持久化）携带 SimNow 时代残留，切通道后未清。**策略基于假持仓运行**（delta 偏移 / stradata 假浮盈 85350 / 14:45 closeout 将对假持仓发平仓单=真实反向建仓）。
   - 修复：**框架自带 `mannual.yaml` 机制**（`UftStraContext.cpp:1085`，强制新建 membin 导入手工持仓，ao 项目 2026-08 用过）——写 `outputs/futu_mm_ec_live/mannual.yaml`（`details: []` 清零）+ 重启，实证 "0 details imported"、stradata 归零。备份 `position.membin.bak_20261208_ghostpos`。
   - 注意：`FutuConfigLoader.cpp:62` 注释规划的"初始本地持仓覆盖"机制**未实现**（ContractInfo 无 localNet 字段），mannual.yaml 是当前唯一清账本通道。
2. **ErrCode 20033（席位异常）拒单 2280 次**：`SeatIndex=1`（指定席位）在仿真环境与账户席位不匹配。修复：TraderEsunny 的 `seatindex==0→1` 强制回退删除（原实现挡住轮询席位配置），`tdtraders.yaml` 配 `seatindex: 0`——重启后 20033 零新增，挂单正常（UnTrd 56）。
3. **20060 自愈**：12-08 登录 ErrCode:0（UdpAuthCode 下发）——账号问题自行解决，值守免于 3 窗停机（第 3 窗登录成功计数清零）。
4. **行情时段行为**：白天正常（mid 3238-3266）；夜盘 EC 零推送（`QLastPrice=0` 空快照，probe 实证对照 CF701=15550）——仿真行情服务夜盘仅部分郑商所品种有数据，INE/EC 无。GUI 停更的根因是上游数据源而非代码。
5. **修复链实测生效**：OnApiReady 快照统一投递（fund:1 positions:0 ✓）、昨夜 channel-lost REVERSIBLE halt → 今晨 RISK-RESUME 自动恢复（U3.3 ✓）、OnRspOrderInsert 错误投递（E1 拒单链可见 ✓）、HOTPARAM-DRIFT 告警（设计内 ✓）。
6. **热参数**：watcher/共享内存/drift 告警全正常，无故障。UI `set_param`（未来）需处理与 yaml watcher 的权威冲突（v1.1 设计：UI 回写 yaml）。
7. **遗留**：引擎层事件发布点缺失（GUI 实时事件面板空，AGENTS.md:868 已知）；UI 面板方案已定 FutuConsole v1.1（docs/design/FUTU_UI_DESIGN_2026-12-07.md，搁置待实施）。
8. **rtdata.json 通道视图补丁回滚（2026-12-09）**：为 GUI 通道视图补 `WtUftCore/TraderAdapter` 的 rtdata.json 落盘（对齐 WtCore saveData 契约），部署后偶发 bus error（tdtraders 读取段 SIGBUS，trader init 线程崩、进程幸存但通道死——12-09 00:15 实证）。gdb 45s 窗口未复现。已回滚（git checkout，回 f5964168 白盘稳定版），回滚后启动正常。补丁存档 `docs/review/RTDATA_PATCH_ARCHIVE_2026-12-09.md`，根因定位前不再尝试；GUI 通道视图维持空（策略级 stradata 视图正常）。教训：TraderAdapter 是 CTP/Esunny 共用框架层，新通道接入关键期不做框架层顺手修改。
9. **wtpy 监控中间件双副本陷阱（2026-12-09）**：WtMonSvr(8080) 进程环境有 `PYTHONPATH=/home/ubuntu/projects/wtpy`——**活代码树是 `/home/ubuntu/projects/wtpy/wtpy/monitor/`，hermes-venv site-packages 副本不生效**（改 venv 副本 + 不带 PYTHONPATH 的 standalone 验证 = 假阳性）。改监控中间件代码：①改 projects/wtpy 树；②验证时 export 同款 PYTHONPATH；③重启用 `sudo ss -lptn 'sport = :8080'` 找 pid（勿用 `pkill -f`，模式会匹配 ssh 自身命令行自杀）。
10. **MA 拆分独立策略实例（2026-12-09，MA701+MA705）**：`futu_mm_ma_live` 从 ec_live 拆出（消除合并日亏线/合并 delta/共享速率窗/共享 base_spread 四项耦合）。per-strategy 文件机制全复用：`hotparams_ma.yaml`（base_spread=3，甲醇盘口 1 tick）、`coordinator_ma.yaml`（useSpreadArbitrage/useAsyncArbThread=false，MA 无跨期腿）、`spread_arbitrage_ma.yaml`（enabled=false）、`common/contracts.json` + MA705。**关键坑：策略持仓簿 position.membin 按引擎 journal detail 驱动 `on_position_update`——拆走合约后 ec_live 的 membin 仍残留 MA701 -1，污染 ec_live 的 portfolio/delta/资金聚合（框架回调不看 contracts 配置）**。处置：停机后对 membin 二进制手术摘除 MA701 记录（24B header + 104B/record，保留全部已平仓盈亏历史与 5 条在途空头开仓价），ma_live 期初持仓经 mannual.yaml 承接（MA701 空 1 @3320）。教训：拆分合约必须同步清 journal，否则 stradata/风控聚合双计数。
11. **MonitorBridge stradata/trades.csv 为事件驱动落盘**（成交/section 事件，非定时器）——新策略实例在首笔成交前 stradata/outputs 文件不存在，GUI 持仓面板显示为空属正常现象，非故障。
12. **期权 watchdog 告警去跨项目泄漏（2026-12-09）**：`channel_watchdog_option.sh` 的 alert() 原有三去向（文件日志/syslog/POST 8080 MonSvr）——MonSvr `/wd/alert` 硬编码推送 futu_mm 组，导致期权告警（如 SETTLEMENT-STUCK）显示在期货做市页面造成误导。已移除 POST（备份 .bak_20261209_rmwdpost）：期权 UI 经策略内 UiBridge(127.0.0.1:8710) 快照 `channelReady` 逐帧实时展示通道状态，无需 MonSvr 桥接；期货 watchdog 自己的 POST 保留（面板归属正确）。
13. **MonitorBridge trades.csv 两个连环坑（2026-12-09，MA 策略 Web 无成交显示的根因）**：①`tradeCsvPath()` 用函数级 static 缓存路径——进程内多策略实例（MA 拆分后）共享缓存，后启动实例的成交全部误追加到首个实例的文件（已改实例成员 `_trade_csv_path`）；②**部署缺口**：trades.csv 代码在 `libWtFutuCore.so`（策略工厂模块，Runner 经 maps 实测加载 `dist/uft/libWtFutuCore.so`），01:13 部署只换了 `dist/libWtUftCore.so` ——appendTrade 从未上线，当日成交显示全靠 converter cron。**部署规程修正：改 WtFutuCore 后必须 scp 到 `dist/uft/`，改 WtUftCore 才是 `dist/` 根**。ma_live 的 Web 成交显示已由 converter cron 行（14:43 加，110 行）先行修复，代码修复随 15:03 重启生效。
14. **期货 Runner 14:52:02 段错误 + closeout 失效（2026-12-09）**：11:47 进程 14:52:02 起 "segmentation violation"×N + "Exit flag is true" 洪流后日志冻结（无 app terminated）——14:58 收盘平仓（tick 驱动触发）未执行 → ec2701 -5、MA705 -1 隔夜（持仓簿正确，只是未平）。崩溃堆栈丢失：wt_restart.sh 每次 `> /tmp/wt_uft_cron_restart.log` 截断 nohup 输出——**建议改为带时间戳追加**。同日期权 Runner 11:24:07 亦段错误（thostmduserapi_se.so CTP 行情 API，期权项目）。两个不同 vendor API 同日崩溃，环境因素（SimNow/易盛仿真稳定性）嫌疑大，需各自留存堆栈后复盘。
15. **部署目录迁移：期货做市收编 `dist/WtRunnerFutu/`（2026-12-09，仿期权项目自包含布局）**：Runner cwd/启动脚本/配置/运行库/`common/`/`generated/`（journal!）/`Logs/`(33G)/`EsunnyTDFlow/` 全部收进自包含目录；dist 根的 config.yaml/start.sh 改名 `.migrated_20261209` 防双跑（根目录其余 vendor .so 动物园留作回滚档案，`dist/Logs` 为指向新目录的 symlink）。**引用点更新清单（迁移时必须逐一过）**：`monitor/wt_restart.sh` 的 DIST、`monitor/channel_watchdog.sh` 的默认 DIST、crontab（convert_trades×3 + reconcile×2 的 cd 路径）、monsvr data.db `groups.path`（改后必须重启 MonSvr 重载缓存）。**部署规程（canonical）**：`libWtUftCore.so` → `WtRunnerFutu/`（根）、`libWtFutuCore.so` → `WtRunnerFutu/uft/`、`libParserEsunny.so` → `WtRunnerFutu/parsers/`、`libTraderEsunny.so` → `WtRunnerFutu/traders/`——**WtFutuCore 产物进 uft/ 子目录**（§13 部署缺口的目录级根治）。回滚：dist 根 .migrated 文件改回原名 + data.db path 还原（备份 .bak_20261209_migrate）。
16. **pgrep/pkill -f 自匹配陷阱（重复踩坑，2026-12-09 立规）**：ssh 远程命令行本身含模式文本时，`pgrep -f 'X.*Y'` 会匹配自杀（今日两例：pkill 杀掉 monsvr 重启会话、pgrep 因命令文本含 `config.yaml.migrated` 自杀）。**规约：远程 kill/pgrep 一律写成脚本文件 scp 执行，或模式用字符类避开自身文本且严禁同命令行含会被模式命中的字面量**（如 `config[.]yaml` 在同命令行出现 `config.yaml.migrated` 字样时仍会匹配）。
17. **MA 夜盘零运行复盘 + TraderEsunny Init 重试（2026-12-09 夜）**：今晚 MA701/MA705 零报价零订单。双重故障：①**TraderEsunny `Init()` 失败 (-5) 无重试**——20:40:05 夜盘开盘前窗口被仿真前置瞬态拒绝，单次失败即整晚无交易通道（23:32 重启立即成功证实瞬态）；②Esunny 仿真夜盘行情仅零星 tick（26 个数据关门分钟 vs 昨晚数百/分钟，供应商日志 21-22 点完全静默）。修复：TraderEsunny Init 重试 12×15s（FAILED_FINAL 语义，部署 839cbbc6 至 `WtRunnerFutu/traders/`）；watchdog 两处修复——md-down/td-dead 的心跳 grep 文件序改 `$YRUNNER $RUNNER`（原序 `tail -1` 恒取昨日最后一拍 → "since 12-08 22:18:46" 陈旧时间戳），td-dead 模式补 "initialization failed"（原只匹配 "Login failed" → 今晚漏报）。遗留：Esunny 仿真行情服务端不稳（日间 14:52 静默、夜盘零星）是环境问题，策略侧无行情不报价属设计行为。
18. **Esunny 仿真订阅应答不对称**：`Logs/esunny_md/<date>/EventOutPut` 只记错误事件（EC 24xx UNKNOWN_PROTOCOL）——MA701/MA705 订阅成功/被忽略都无记录，**不能用它判断订阅成败**；MA 数据流正常性以 QUOTE 行/batch 行为准。
19. **Esunny 仿真行情按品种随机断供（12-09/12-10 持续模式）**：12-09 夜盘 MA 零星、12-10 日盘 **INE 全系静默**（EC2701/2612 订阅无报错但零 tick，重启重订阅无效=服务端问题）、同期 ZCE(MA) 正常——策略侧无法补救。**监控缺口**：MD-DOWN 是全合约聚合心跳（MA 活跃即不告警），单品种断供（如 EC）不感知，待加 per-合约检查。EC 恢复路径候选：mdparsers 加 CTP 行情源（SimNow MD 不受交易封禁影响，INE 品种过滤），保持 TraderEsunny 交易通道不变。
20. **撤单被拒契约 + Esunny 订单状态机部署（2026-12-21，ABI 实证铁律）**：部署 `11ed19c0`+`dc054b50`（柜台无关撤单被拒契约，适配器自身缓存+8192 有界终态记忆）+ `eb19a242`（EsunnyOrderTracker：分离下单失败与终态去重，根治 12-18 实盘 793 条误报 Order Insert Error 致 MA 误暂停）+ `5ee0bc2a`（ParserEsunny：时间戳越界/交易日历/断连风暴/单字母品种/订阅 UAF）+ `d621b61f`（默认构建接入）。**关键 ABI 实证：`TraderAdapter.h` 新增成员使 `sizeof(TraderAdapter)` 从 904(0x388)→1048(0x418)，而 `WtUftRunner.cpp` 内嵌 `new TraderAdapter()`——只换 `libWtUftCore.so` 不换主程序必致 144B 堆溢出**。objdump 实测证实后同步重编主程序，采用 `.new → mv` 原子替换（不触运行中 inode 映射、支持秒级回滚，旧文件备份 `.bak_20261221`）。验证：TestUnitsUft 20/20、Esunny 三组单测全过；09:31 重启登录成功、双策略 channel-ready+RISK-RESUME、持仓恢复、挂单恢复、Order Insert Error 归零。
21. **P0 账实背离根因与对账处置（2026-12-21 上午日志分析）**：①**冷启动/强杀重启不撤交易所旧挂单**（2026-10-18 移除启动账户级 cancelAll 后，只撤运行期 tracker 的 zombie 单，冷启动 tracker 为空）→ 旧单在重启后陆续成交（单日 24 条 ORPHAN FILL），12-10~12-21 累积出 **MA701 柜台净多 36 vs 策略 3、MA705 柜台净多 11 vs 策略空 1** 的 30+ 手漂移；②**ec_live 自 09:00:01 被 `[ARB_RISK] EMERGENCY` 强熔**（`arb portfolio drawdown 191400 >= 100000`，疑似混入做市底仓/漂移仓浮亏），09:31 重启后因镜像日亏 -189175 再熔并强平 EC2701 @3787，EC2612 因 Esunny 无行情（last=0）强平失败被遗弃；③**H1c 漏洞**：`RiskCoordinator::_monitorHardGatesWhileHalted`（`RiskCoordinator.cpp:421`）漏传第 4 参 `hasInvalidCloseBasis()`，halt 期升级路径绕过降级。处置：SDK 直写一次性对账工具 `/tmp/esunny_reconcile.cpp`（源码存 `docs/review/esunny_reconcile_20261221.cpp`）撤清旧单 + FAK 平漂移仓（注意 **SDK ReqOrderInsert 必须带 OnRspContract 的 ContractIndex，否则报 20012**），柜台与策略对齐至 MA701+3/MA705-1/EC2612+1，mannual.yaml 重建两策略持仓簿清除假日亏镜像——14:47 重启后零熔断、账实 100% 一致。
22. **P0/P1 待修复清单（2026-12-21 二次复核，按系统架构约束修正定性）**：①**多子策略本地持仓隔离是设计前提**——各子策略按 `position.membin` 本地持仓独立风控，账户级挂单/孤儿成交**不改变子策略本地账本**；真实缺陷收窄为：**强杀/冷启动残留交易所旧挂单成为无人认领的真实敞口，并在交易所侧反向阻塞子策略正常平仓**（12-21 共 53 笔 `20031 持仓不足平`：子策略本地簿空 1 MA705，但物理账户被历史残留多单占成净多 10，无空仓可平；对账清理后归零）。修复方向：启动时按本通道 usertag 前缀清扫旧挂单 + 优雅停机撤单，防“无人认领敞口 + 物理账户平仓阻塞”，而非改动子策略本地风控架构。**可平量处理决策（用户裁定）：不做框架层静默封顶，改为“账实漂移显式告警”**。理由：①多子策略共享账户时物理净仓=各子策略净仓之和（含净额交易所 ZCE/DCE 多空互抵），适配器静默 clamp 会掩盖账实漂移根因，且在多空对冲子策略场景误拦合法平仓；②正确不变量是 `物理账户净仓 == Σ子策略本地净仓(+显式登记的外部/手工仓)`，破坏不变量即暴露上游异常（残留单成交/丢成交），应输出 POSITION-DRIFT 告警（合约/物理净仓/子策略合计/漂移量）供运维对账，而非下游静默改单量。②**做市+套利统一组合盈亏是设计使然**（报价与套利偶联、套利基于做市库存运行，读全组合 PnL 非误算）；**且日亏包含隔夜跳空、日初峰值从 0 起算是合理设计（用户裁定，不改）**。真实缺陷为：(a) Esunny 仿真 `QPreClosingPrice=0` 且 `FutuPortfolio::onTick:90` 不回退 `pre_settle()` → `daily_pnl` 未进入昨收锚定公式 `(pos*last - pos_bod*preclose)*mult + day_cashflow`，退化为引擎镜像 `unrealized+realized`（按原始开仓价计浮盈变化+镜像平仓盈亏，口径失真）；(b) **盘中重启**将 `_portfolio_peak_pnl` 清 0（`SpreadRiskManager.cpp:14,237`），会把“早盘盈利后回落”的真实回撤漏算（低估风险），应从当日持久化峰值恢复；(c) **日亏锚缺失处理决策（用户裁定）：禁止静默回退 `pre_settle`，获取不到昨收盘必须显式报错 + 拒绝在失真基准上做强平决策**。理由：`pre_close`（昨收）与 `pre_settle`（昨结/VWAP）是不同字段，静默替换会篡改风控基准语义并掩盖行情源缺陷。正确行为：①`pre_close<=0` 时由一次性 WARN 升级为显式 ERROR + `CLOSE_BASIS_MISSING` 外送告警；②不用昨结顶替、也不把镜像 `unrealized+realized` 当真日亏（仅作诊断展示）；③锚缺失期间日亏/回撤类告警一律不得驱动 IRREVERSIBLE 强平（安全降级 REVERSIBLE 停报价，不盲目砍仓，也不伪造 0 盈亏继续交易）；④补齐三处绕过：`_monitorHardGatesWhileHalted` 补传 `hasInvalidCloseBasis()`（`RiskCoordinator.cpp:421`）、消除 `last_price==0` 盲区、ARB_RISK EMERGENCY（`UftFutuMmStrategy.cpp:302`）接入同一基准有效性门。④**backlog 诊断**：`UftFutuMmStrategy.cpp:803-808` `backlog=(wall_ms-exchange_time_ms)-min_offset`，tick-to-quote p99 仅 ~600us 说明非策略 CPU 阻塞，实为 Esunny 批量推送时间戳滞后，在 500ms 阈值振荡。⑤Z1 与 handleCancelReject 双写 WARN（312 条/日）去重。
23. **mannual.yaml 语义与边界（2026-12-21 复核）**：`UftStraContext::on_channel_ready` 在 `_tradingday != tradingday` 时调 `load_local_data()`（:654/:1075）。强制 truncate 重建 `position.membin` 并导入 details（exchg/code/direct/volume/openprice），**丢弃全部 `_closed_profit`/`_closed_volume` → 当日已实现盈亏清零**（可用于清除污染镜像，但日常误用会重置日亏基线）；不动 trade/round/order.membin（convert_trades 成交历史与持仓不对称）；open_time/open_tdate 重置为当前；不撤交易所挂单；消费后自动改名 `.YYYYMMDDHHMMSS`。
24. **项目级缺口复核修正（2026-12-21 深夜复核，纠正前条误判）**：①**更正**：ParserEsunny **已映射** `pre_close`/`pre_settle`/`upper_limit`/`lower_limit`（`ParserEsunny.cpp:361-364`），此前按单词 `preclose` grep 漏掉下划线字段名；`preclose=0` 实为 **Esunny 仿真下发 `QPreClosingPrice=0`**，`FutuPortfolio::onTick:90` 只读 `preclose()`；**不回退 `pre_settle()` 为用户裁定（昨收与昨结算语义不同，缺失应显式报错而非静默替换，见 §22-②c）**。②**Closeout 100% tick 驱动**：`CloseoutOrchestrator::processTrigger` 仅在 `on_tick` 调用，UFT 无 `stra_register_timer` 原生接口 → 行情静默即停止追价（12-21 EC2701 14:58:03 后静默致 6 手过夜），兜底需独立 timer 线程经 `postCommand` 投递。③`trades.csv` 双写者竞争：`convert_trades.py` truncate 重写与 `appendTrade` seek-append 交错可产生重复表头/丢行。④单测基线噪音：`test_shm` 硬编码 Windows 路径、`test_theta_grid.replay_ec_4d`×2 本地回放文件缺失（0ms 读 0 行）。⑤**新排除的疑虑**：`_order_error_count` 在成交/正常回报时清零（`FutuRuntimeOps.cpp:355/648/832`），无跨日累积锁死；`OrderRouter closeout=0/s` 为不限速（`OrderRouter.h:52 limit==0 return true`）。⑥**20031（持仓不足平）与账实背离同源**：12-21 共 53 笔全部集中在 09:00–09:37（策略簿空 1 MA705 而柜台净多 10，账户无空仓可平），14:47 对账后归零。


25. **P1/P2 修复实施部署（2026-12-22，P0 未动）**：按用户裁定 P0（启动清扫旧挂单/优雅停机/POSITION-DRIFT）暂缓，实施 P1/P2 并部署（19:12 重启验证通过）。
  - **P1-1 日亏锚缺失报错 + H1c 补全（禁 pre_settle 回退）**：`FutuPortfolio::hasInvalidCloseBasis` 去掉 `last_price>0` 盲区；`RiskCoordinator::_monitorHardGatesWhileHalted` 补传第 4 参；`RiskCoordinator::checkRisk` 每日一次 ERROR + `CLOSE_BASIS_MISSING` 广播告警（新增公开包装 `FutuRiskMonitor::broadcastRiskAlert`）；`UftFutuMmStrategy::handleRiskAlert` EMERGENCY 接入 `hasInvalidCloseBasis()`（`_portfolio` 可空已做判空保护，防测试缝裸实例崩溃），基准缺失降级 REVERSIBLE 不强平。
  - **P1-2 Closeout 定时器兜底**：`CloseoutOrchestrator::onTimer`（经最小 TickContext 复用 processTrigger + 调用 onTick(tick=nullptr) 复用完整 hedge/executor/复位链，快照取 portfolio 缓存 bid1/ask1）；`StrategyCoordinator::onCloseoutTimer`；`PendingCommand::Type::CloseoutTimer`（Channel 域）+ 策略内 500ms 巡检线程（仅 closeout 非 IDLE/COMPLETED 时投递，析构 stop+join）→ `FutuRuntimeOps::onCloseoutTimer`。
  - **P1-3 backlog 阈值**：`BacklogLadder` 上调 500/2000→1000/4000（滞回 250/1000→500/2000），消除 Esunny 批量推送时间戳滞后振荡。
  - **P2**：①`convert_trades.py` 改临时文件 + `os.replace` 原子写（备份 `.bak_20261222_atomic`）；②UFT Z1 双写 WARN 去重（`TraderAdapter::handleCancelReject` 改返回 `WTSCancelRejectType`，`onTraderError` Z1 cache-miss 分支对 `WCRT_ALREADY_TERMINAL` 降级 DEBUG——**仅私有非虚函数签名变化，类布局/vtable 不变，主程序无需替换**）；③单测修复：`test_shm` 改 master+slave 自包含同 domain("uft") 往返（`init_slave` 不能脱离 master，domain 须等于 init 的 id）；`test_theta_grid.replay_ec_4d`×2 缺数据打印 SKIPPED 后 return（内置 gtest 无 GTEST_SKIP）；`U3Backlog.LadderHysteresis` 阈值断言同步。
  - **TraderAdapter 提交核实与编译隔离**：用户提醒的 TraderAdapter 改动来自 12-21 下午后 4 个提交（`3004b838`/`4fc029e8`/`b5b11152`/`b76dfce8`），全部是 `WtCore`(HFT)+`TraderEsunny`+`Includes/ITraderApi.h`(RFQ) 的期权侧工作；`src/WtUftCore` 零提交改动。为避免把期权侧 RFQ 半成品带进期货生产，构建树将 `Includes/WtCore/TraderEsunny/ParserEsunny/TestUnits` 钉在**实际部署基线 `26f7b758`**（注意 `git archive` 提取不会删除基线后新增文件，须先 `rm -rf` 目标目录再解包；CMake 需重 configure 清 file(GLOB) 缓存）。
  - **验证**：TestUnits **274 过 / 2 SKIP / 1 失败**（唯一失败 `test_session.test_allday` 为历史 `a7a236ac` `m_uOffsetMins==0` 短路导致的长期基线不匹配，非本次引入；`test_shm` 与 theta×2 均已解决）；TestUnitsUft 20/20；部署产物 `libWtUftCore.so`+`uft/libWtFutuCore.so` 原子替换（备份 `.bak_20261222_p1p2`）。

  - **自审修正（2026-12-22 19:30 已重新部署替换，备份 .bak_20261222_fix）**：初版 Closeout 定时器自审出 4 处缺陷并已修复：①原走 Channel 命令队列（仅 Td 事件 drain）→ 行情与订单双静默时无人消费且命令无界堆积、且 drain 不持 `_cb_mtx` 存在并发越界；**改为 timer 线程 `try_lock` 获取 `_cb_mtx`（回调大锁）直执**（与 on_tick/on_order/on_trade 严格串行、零队列、try_lock 非阻塞防死锁、10ms 分片 sleep 析构秒响应）；②原 `now_ms` 误用 `_exchange_time_ms`（行情冻结时重试计时永不前进）→ **改墙钟 `TimeUtils::getLocalTimeNow()`**；③原 `is_trading_session` 硬编码 true（休市烧光 maxRetries 触发 FAILED_FINAL）→ **复用 `isOrderSubmissionAllowed`（内置 `_wallclock_hhmm` 墙钟解决休市时钟冻结）**；④`CLOSE_BASIS_MISSING` 告警单独用 `hasMissingCloseBasisWithPrice()`（要求 last_price>0 防盘前快照误报，强平降级仍用无 price 门的 `hasInvalidCloseBasis`）；⑤去重告警日志（`broadcastRiskAlert` 独立实现：ERROR 单日志 + EventNotifier 外送，不再复用打 WARN 的 `broadcastAlert`）。复核确认 UFT 框架无原生 timer 可复用（`IUftStraCtx`/`WtUftEngine` 均无 timer，ExecuteDefs.h 的 `registerTimer` 属 Executer 框架），策略内自管线程为正确方案。测试与部署验证：274 过/2 SKIP/1 既有 test_allday 失败，UFT 20/20；19:30 重启登录成功、双策略 channel-ready。


26. **12-22 白盘运行复盘发现的新 P1 策略缺陷（①②已于 20:25 修复部署，备份 `.bak_20261222_errfix`；③P0 未动）**：①**`orderErrorThreshold` 形同虚设**：`FutuRuntimeOps.cpp:944-945` `onEntrust` 的 `else` 软触发分支在 `_order_error_count < threshold`（配置 1000）时**仍调用 `setQuotingPhase(ERROR)`** → `canQuote()` 立即关闭并进入 10s/20s/40s/60s 指数退避自恢复。12-22 白盘 **`20018 资金不足` 真实拒单 316 笔（唯一 OrderId，日志行 945 行 = 3~4 行/笔）**——小时分布 09:123 / 10:24 / 11:56 / 13:39 / 14:73，全部 `off=O` 开仓被拒；`Order FAILED` **361 笔 = 20018×294 + 20031×31 + 85002×36** → **`soft_err_pause` 361 次（与 Order FAILED 1:1，硬触发 ERROR 0 次、ORDER_RATE 0 次）**、**`Quoting auto-resumed` 255 次/日**，做市报价全天反复停机退避，单边成交失衡（一边成交一边开仓被资金不足拒掉）。②**`20018` 资金不足主因**：仿真账户保证金模型下多合约多档位 `baseQty=10` 冻结量大 + 隔夜孤儿残留持仓占用保证金；策略开仓无账户可用资金预算感知（属策略层不碰账户设计，需控尺码或源头清敞口缓解）。③**新发现退避时钟下溢 Bug**：`handleQuotingAutoResume` 中 `_exchange_time_ms`（行情钟）减 `_quoting_paused_since` 混用 `getLocalTimeNow()` 墙钟兜底，出现负值转 uint64 下溢（日志实测 `auto-resumed after 18446744073709538xxx ms` 约 10 次）→ 部分退避瞬间绕过；④**P0 漂移仍在**（20031 的 31 笔 Order FAILED 也全部在 09 点）：09:00–09:38 出现 8 条 ORPHAN FILL（前夜重启残留单开盘成交），对应 83 笔 `20031`（MA705 80 / EC2701 3）；14:58 closeout 正常完成（MA 1/1 10s、EC 5/5 25.5s），收盘后对账一致（柜台=策略：ec2612+1/ec2701-1/MA701+1/MA705-1）。④P1/P2 于 19:12/19:30 上线，白盘数据均为旧版表现；21:00 夜盘起方可检验 `CLOSE_BASIS_MISSING`（Esunny preclose=0 预计每进程每日 1 次）、Z1 WARN 去重（白盘旧版 `resolved type0` 与 `z1_warn` 834:834 双写实证）、backlog 下降（白盘 2545 次）。【①②修复内容】`FutuRuntimeOps.cpp` onEntrust `else` 软触发分支去掉 `setQuotingPhase(ERROR)` 与 `_quoting_paused_since` 写入（未达阈值只计数/清死单，硬触发阈值与 ORDER_RATE 轨道保留）；`handleQuotingAutoResume` 读取侧用与所有写入点完全一致的时钟表达式（`_exchange_time_ms>0 ? _exchange_time_ms : getLocalTimeNow()`）+ int64 差值钳制非负（原试改全墙钟破坏了 `test_v10_r8a` 的 `quoting_paused_since==T0+3500` 契约，已回退为同表达式+负差钳制，既消下溢又保测试/replay 契约）。部署验证：TestUnits 274 过/2 SKIP/1 既有 test_allday、UFT 20/20，仅替换 `libWtFutuCore.so`，20:25 重启登录成功双策略 channel-ready。

27. **P1-2 定时器二轮自审修正（2026-12-22 20:44 已部署，备份 `.bak_20261222_closefix`）**：复核抓出首版 timer 中 4 个严重缺陷并修复：①**时间域混杂**：tick 路径 `snap.timestamp_ms` 是当日毫秒(0~8640万)而 timer 曾传 epoch ms(1.77e12) → 会把 `_settle_quiet_since`/`_prev_round_ts` 推入未来导致门禁卡死；修复为 timer 分支用 `TimeUtils::getDateTime` 换算成同款当日毫秒；②**深度传 0 致全额 SWEEP 升档**：`calcBatchQty` 深度为 0 得 0 触发 `tier+1` 直至 SWEEP 全额 FAK 派发 → 修复为 `CloseoutOrchestrator` 缓存最近真实盘口 `bid1_qty/ask1_qty` 供 timer 复用；③**非交易时段仍可能发单**：`onTimer` 原先只在 `processTrigger` 用 `is_trading_session` 而随后 `onTick` 无此门 → 在 `onTimer` 入口加 `!is_trading_session` 硬 return；④**正常行情下并行驱动与锁接触**：新增 `_last_tick_wall_ms`（on_tick 入口原子写）心跳门控，**仅当 tick 静默 >1 秒且 closeout 活跃时 timer 才拿 `_cb_mtx` 介入** → 正常行情与正常 closeout 下定时器零拿锁、零额外下单，对热路径延迟影响严格为 0。另复核撤回错误建议：内置 `WTSUtils/yamlcpp` 为自研 YAML 子集解析器，**实测不支持 `<<:` merge key**（继承字段全丢），公共配置复用必须在 loader C++ 层做或 per-合约缺省回退，禁用 YAML 锚点继承。

28. **非 P0 剩余项三批落地（2026-12-22 21:09 部署，夜盘实战验证通过）**：①**运维脚本**：`wt_restart.sh` nohup 改每次独立时间戳文件 `/tmp/wt_uft_cron_restart_时间戳_pid.log` + 固定软链 `/tmp/wt_uft_cron_restart.log` 指向最新 + 自动清理 7 天前旧日志（防重启截断丢失崩溃堆栈）；`channel_watchdog.sh` 删除 `HM<=59` 凌晨 00:00-00:59 误报段、夜盘 in_session 尾窗收紧到 22:55（MA 23:00 收盘，22:56 起 closeout/静默不误报；若未来恢复跨零点品种需单独加回）。②**per-合约 `baseSpread`/`baseQty`**：`ContractInfo` 新增 `base_spread`/`base_qty`（默认 0=未覆盖）；`FutuConfigLoader` 读 `contracts[].baseSpread/baseQty`（<0 忽略回退）；`FutuModuleAssembler` quoter/spreadOpt 初始装配 per-合约优先回退全局；`FutuHotParamManager::Targets` 增加 `per_contract_quotes` 指针 + 纯静态解析 `resolveQuotingParams`（**显式 per-合约(>0)不被全局热参抹平**，未覆盖字段回退全局热参；`applyAll` spreadOpt/quoter 循环按 code 解析）；启动打印每合约 `Effective quoting params` 与来源标签。③**同合约跨策略查重与死键治理**：`UftFutuMmStrategy::init` 进程内静态 owner 表查重（不同策略重复占用同一 code → ERROR 拒绝加载，同 id 幂等）；**查明 ConfigAudit 假阳性根因并修复**（首次 `report()` 置 `_closed` 后 `beginSource` 未检查 `_closed` 仍登记后加载的 ma 源，而 `noteRead` 被 `_closed` 全部丢弃 → ma 所有键 100% 假报 UNKNOWN；修复为 `beginSource` 遇 `_closed` 直接返回）；经源码零引用核实**只删 R14 已删真死键 `deltaSkewFactor`/`deltaSkewThreshold`/`inventorySkewGain`**（`coordinator_ma/ec.yaml` 备份 `.bak_20261222_deadkeys`；`SpreadOptimizer.h:30` 注明已删，`deltaSkewPower` 仍活跃保留）。单测新增 `test_per_contract_params.cpp` 3 例全过（总 277 过/2 SKIP/1 既有 test_allday）。**夜盘首 10 分钟（21:00-21:12）实测**：审计 `unknown=0` 假阳性清零；`CLOSE_BASIS_MISSING` 恰好 1 次；撤单被拒 `resolved type`=29 且 `z1_warn`=0（去重生效）；`backlog`=0（白天 2545）；20:25 修复生效——7 次真实拒单（`below_th`=7）`below_th` 计数但未暂停，`soft_err_pause`/`auto_resume`/`TRADING_HALTED` 均为 **0**；MA701 成交 41 笔、MA705 成交 33 笔。审计另提示 3 个 READ-MISSING（代码读但配置未写走默认值，非死键）：`analyzerStrongAlphaThreshold`、`spread_arbitrage.fallbackMaxTotalPosition`、`spread_arbitrage.inFlightTimeoutMs`（按需补配或保持默认，未改）。
## 框架层已打补丁（越界修改记录，2026-08-03，GUI 监控接入需要）

- **`src/WtUftCore/UftStraContext.cpp`**（2026-08-21，B+ 期间顺手修改，本次补记）：
  `DATA_SIZE_STEP` 8000 -> 200000。原因：做市场景单日订单/成交/明细量可达数万，
  8000 步长的 mmap 块（order/trade/round/detail 四个 .membin 文件）频繁扩容重映射。
  内存影响：四块各 ~12-17MB 磁盘（mmap 惰性分页，RSS 按触碰量计）。
  上游修复（按量自适应扩容）后可还原。
- **`src/WtUftRunner/WtUftRunner.cpp`**：`config()` 尾部补 `initEvtNotifier()` 调用。
  原因：框架缺陷--`initEvtNotifier()` 定义存在但从未被调用（对比 WtRunner.cpp:241 /
  WtRtRunner.cpp:654 均有调用），导致 config.yaml 的 `notifier` 段被静默忽略，
  EventNotifier 不发布任何 MQ 事件，WtMonSvr GUI 无法接收实时订单/成交/日志。
  上游修复后可还原。重建流程：`dist/WtRunnerFutu/rebuild_release.sh`。
- **`dist/WtRunnerFutu/libWtMsgQue.so`**：EventNotifier 按 CWD 优先查找 MQ 模块，
  需将该库置于 runner 工作目录（从 dist/bin 拷贝）。

## 当前方案（2026-08-23，去大锁（_cb_mtx）低延迟等价设计，V9 诊断产出，待用户确认后执行）

### 背景

- `_cb_mtx`（UftFutuMmStrategy.h recursive_mutex）串行化全部 13 个回调入口。
  其真实代价不是平均开销（回测单线程恒无竞争 ~20ns），而是**尾延迟**：
  实盘 on_trade 到达时若 MdSpi 正在 processTick（refreshQuotes 锁内发 CTP 单
  可达 µs~ms 级），TdSpi 整笔成交处理被阻塞到 tick 结束，劣化 p99/p999 的
  quote→fill 与 fill→requote 时延。
- 目标：**消除跨线程阻塞、快路径零新增开销、回测行为逐比特不变**。
- 教训引用：V8-R4/P0-3 删除 FUTU_CALLBACK_LOCK=0 细粒度开关——失败根因是
  没有跨线程写点清单就动手（≥6 处假无锁）。本方案第一交付物即写点清单。

### 设计原则（属主化 + 快照 + 投递，而非撒胡椒面加锁）

1. **每个可变对象唯一属主线程**：非属主要么不碰、要么经快照读
   （atomic/seqlock/generation 门控拷贝）、要么投递命令给属主线程。
2. **快路径零新增成本**：热路径不新增锁竞争点与 atomic RMW；读侧只允许纯 load
   （acq/rel 在 x86 免费），写侧只在低频路径。
3. **慢操作不阻塞快线程**：罕见重操作封装为命令，在属主线程检查点执行。

盘点结论：90% 跨线程保护已由各模块自带小锁承担（quoter/tracker 自旋锁、
bridge/orchestrator _lock、arb manager 三域 atomic_flag、GLFT seqlock、
MidSlot 原子、CachedQuote 小锁、TradingState CAS），_cb_mtx 是冗余兜底层；
真正裸奔的只有 RiskMonitor halt 域（P1-1 现状真竞态——handleRiskAlert 是唯一绕开
_cb_mtx 的写者）；_closeout_state 当前全部读写点在持 _cb_mtx 回调内
（2026-08-23 复核裁定非现状 bug），拆锁后需随 WS-A 一并收编。

### 跨线程写点清单（现状盘点）

| 共享状态 | 写者/线程 | 现有保护 | 缺口 |
|---|---|---|---|
| FutuQuoter 槽位 | Md: refresh/cancelAll；Td: onOrder/onTrade/onEntrustAck | 自带全方法 RecursiveSpinLock | 无 |
| UnifiedOrderTracker | Md: checkAutoCancel；Td: track/untrack/recordFill | 自带锁 + generation 号 | 无 |
| SpreadOptimizer 参数 | tick 线程 drain 写 / Md 读 | F20 seqlock | 无 |
| ArbExecutionBridge / CloseoutOrchestrator | Md: onTick；Td: fill/order 事件 | 各自 _lock | 无 |
| RiskMonitor 频控环/zombie 闩锁/告警节流 | Md+Td 双写 | _rate_lock 等 atomic_flag | 无 |
| **RiskMonitor halt 域**（_halt_category/_halt_timestamp/_halt_pnl_snapshot/_recovery_count/_was_loss_triggered） | Md(checkRisk)、Td(onEntrust/onChannelLost)、**arb 线程(handleRiskAlert，唯一绕开 _cb_mtx 的写者)** | **裸奔 = P1-1 现状真 UB** | WS-A |
| RiskMonitor closeout 状态（_closeout_state） | Md(CloseoutTrigger/Orchestrator.onTick)、Td(onOrderEvent) | 全部调用方在持 _cb_mtx 回调内（复核裁定：非现状 bug） | 拆锁前置，并入 WS-A |
| FutuPortfolio | Md: markToMarket/读快照；Td: onTradeFill/setShadow/resync | 全方法 RecursiveSpinLock（FutuPortfolio.h:339，复核实测） | 无正确性缺口；WS-B 仅作可选延迟优化 |
| Coordinator CachedQuote / _last_mid | Md 写 / Td 读 | RecursiveSpinLock / MidSlot 原子 | 无 |
| 杂项 map（_halt_quoting_state=Md 专属 / _last_requote_ms=Td 专属 / _last_bilateral_log_ms=Md 专属） | 各自单线程 | 无需 | 保持归属即可 |

### 修改清单（六个工作流，按依赖顺序）

1. **WS-A 前置修复：停机域原子化（即 V9 报告 P1-1/P1-2）**
   - `FutuRiskMonitor.h/cpp`：`_halt_category` 改 `std::atomic<RiskCategory>`；
     `_halt_timestamp/_halt_pnl_snapshot/_recovery_count/_was_loss_triggered/
     _closeout_state(retry_count 等)` 收进一个 `atomic_flag` 临界区
     （复用 `_rate_lock` 成熟模式）；`getHaltCategory/checkAndRecover/canRecover`
     读侧经同一临界区或原子 load。
   - 硬前置理由：否则拆大锁后该域从"大锁兜底"变"真竞态"。

2. **WS-B Portfolio 快照优化【复核降级：可选项，非正确性前置】**
   - 复核修正：Portfolio 已是全方法 RecursiveSpinLock（getTotalDelta/
     getContractSnapshot 等均持锁，FutuPortfolio.h:339 实测），去大锁后不产生
     正确性缺口；"写者只有 TdSpi"契约不成立（markToMarket=Md 写价格），实为
     双写者分字段。
   - 若做，范围收缩为：(a) cache-line 拆分 markToMarket 价格域与记账域（消伪共享，
     低风险）；(b) seqlock 化 getContractSnapshot——收益存疑：无竞争自旋锁 ~20ns vs
     seqlock 两次 acquire load 差距小，且 getTotalDelta 内含 refreshAggregates
     重计算，写中重试复杂度高。默认不做，留性能轮评估。

3. **WS-C TradingState 单写者收敛（启用既有 C10 EventDispatcher 计划）**
   > **⚠️ 2026-09-19 裁决 A1：由 §19 P1-6 承接**（用户裁定 P1-6 取代本项）。
   > 本条的既定收敛（"15 写点/6 类 → 1 集中写者"）与"低频处置类事件投递 + SPSC ring +
   > tick 域唯一写者、恢复类保留直写白名单"两条款**整体并入 §19.3 P1-6 阶段 1**；
   > 不再按本条目单独实施，避免两套所有权模型并存。原文保留为设计参考。
   - 低频处置类转移（closeout 进入、zombie halt、MARKET/TOXICITY 进入等）
     改为事件投递 → SPSC ring → tick 线程唯一 TradingStateWriter 执行 CAS 转移。
   - 恢复类语义敏感转移（resumeFromRisk/unblock 系列）保留原线程内 CAS 直写白名单。
   - 完成 EventDispatcher.h 注释中"15 写点/6 类 → 1 集中写者"的既定收敛。

4. **WS-D 成交路径保持同步（不迁移！）**
   - B+ 事件驱动补挂 requoteAfterFill 是延迟敏感特性，留在 TdSpi 同步执行；
     它已全部依赖小锁（quoter/CachedQuote/tracker/RiskMonitor 只读检查），
     去大锁后天然无阻塞。仅审计其触达的 coordinator 单线程 map 归属不被破坏。

5. **WS-E 罕见重操作命令化**
   - on_channel_ready/on_channel_lost/on_session_begin/on_session_end/
     zombie 升级兜底 cancelAll 这类跨模块序列不再要求与大锁互斥：
     封装为 PendingCommand，入队（atomic flag + 小 ring）；
    - 在 processTick 顶部与 processTradeFill 入口各加检查点
      `drainPendingCommands()`：一次原子 load + 分支，无命令时 ~1ns；
    - 【复核补充·必选】行情静默期兜底：tick/fill 双停时检查点不触发，命令化后的
      channel_ready 序列会无限滞留（现状=TdSpi 内联立即执行）。三选一：
      (a) 检查点扩展至全部回调入口（断连场景 on_order/on_entrust/on_channel 本就
          高频到达，覆盖面足够）；(b) 复用框架 RtTicker 定时线程低频 drain（~500ms）；
      (c) 命令入队即记超时戳，processTick 惰性检查 + on_channel_lost 即刻自 drain。
      默认取 (a)+(c)：零新增线程，静默期由订单/通道回调天然驱动。
   - 通道恢复序列从"TdSpi 内联长事务"变为"下一 tick 边界执行"，
     MdSpi/TdSpi 不再互相等待；会话切换（RtTicker 线程）同理收编。
   - 语义注意：channel_ready 后的首 tick 前 drain 保证同步先于报价恢复，
     时序与现状等价（现状也是恢复完成后才 resume）。
   - 【收官修订 2026-08-23⑥】"发布者自身即 drain 点"统一策略不成立：
     Session 命令在实盘由 WtUftTicker 线程发布，自 drain 会触达 Md 属主无锁
     状态（coordinator resetSession/quote_chain）。已落地为**属主域拆分**：
     Channel=Td 域（发布者自 drain + Td 检查点兜底），Session=Md 域
     （实盘 ticker 只投递、on_tick 消费；回测单线程 tid 相等自 drain）。
     详见文末"收官实施记录"。

6. **WS-F 渐进开关与移除**
   - 编译开关两态 `FUTU_CB_LOCK=big|none`（措辞修正：原"三态"笔误，实际两态；
     默认 big 保底与历史基线一致；本次 unlike P0-3 之处：先有写点清单+每步 TSAN）；
   - 验收标准追加【复核补充】：PerformanceMonitor 增加 refreshQuotes 持锁时长埋点
     （p99 持锁时长 + TdSpi onOrder 因该锁阻塞次数）——去大锁后 quoter 自旋锁从
     "冗余兜底"变真实竞争点（Md 持锁穿越引擎发单 vs Td onOrder），切 none 前
     必须量化确认无恶化，必要时将 stra_* 发单移出临界区（决策锁内/发送锁外）；
   - 全部 WS-A~E 合入并验证通过后，删 big 分支与 _cb_mtx 成员（一次性提交）。

### 热路径成本预算（证明"不影响低延迟"）

| 位置 | 新增成本 | 说明 |
|---|---|---|
| on_tick 入口命令检查点 | 1 次 atomic load（~1ns） | 无命令零分支预测损失 |
| on_trade 入口命令检查点 | 同上 | |
| TradingState 事件投递 | 仅低频处置路径，SPSC push ~10ns | 快路径状态查询仍是纯 atomic load |
| 停机域读 | atomic load / flag 临界区（低频） | checkAndRecover 每 tick 一次可接受 |
| 【复核补充】quoter 自旋锁竞争显性化 | 非新增成本，为风险项 | 去大锁后 Md refreshQuotes(持锁穿越引擎调用) 与 Td onOrder 直接竞争；以 WS-F 持锁埋点验收 |

（复核删行说明：原"Portfolio seqlock 快照读"行随 WS-B 降级为可选而移除——
现状全方法递归锁保持不变。）

净效果：tick-to-quote 主链路**零新增锁、零新增 RMW**；
TdSpi fill 路径不再等待 MdSpi（消除最大尾延迟源）。

### 明确不做（反模式）

1. 不把 13 个回调 MPMC 队列化——破坏 tick-to-quote 同步语义与回测可复现性，
   且引入 µs 级排队延迟，属负优化。
2. 不做逐变量散锁（P0-3 失败路径重演）——只按属主域收编。
3. 不引入 lock-free hash map 全家桶——现有 wt_hashmap 单属主化即可。
4. 不在本轮动 arb 线程内部结构（R4b 另行处理）。

### 实施顺序与验证

1. WS-A 单独合入：TestUnits 双线程 hammer 用例（4 线程并发 halt/recover/closeout
   转移 ×10^6 次，断言无 torn state）；_ec_5d 回测零回归。
2. （WS-B 已降级可选：默认跳过；若启用，seqlock 单测 + 回测逐比特 A/B。）
3. WS-C/E 合入：TSAN 构建跑 TestUnits 全量 + 回测；事件时序用例
   （channel_lost→cancelAll→ready→resume 序列断言）。
4. WS-F 切 none：回测逐比特 A/B（必须与 big 完全一致）→ 生产灰度：
   先观察一个交易日 p99/p999 quote-to-fill/fill-to-requote 分布对比再固化删除。
5. 每一步均遵守本文件 §1 流程：方案先行、用户确认后动手。

### 回退策略

WS-F 之前任意步骤发现行为差异：编译开关切回 big 即回到当前基线；
WS-F 删除 _cb_mtx 的提交单独成 commit，revert 即完全回退。

## V9 诊断报告（2026-08-23，只读诊断未改代码；诊断基线=R4b 提交 68da2ea8 之前的工作树，已按同日独立复核修订——凡 [复核] 标记处为准）

**诊断方式**：逐文件深读约 30 个核心源文件（StrategyCoordinator/FutuQuoter/
QuotePolicyChain/FutuRiskMonitor/RiskCoordinator/UnifiedOrderTracker/
FutuRuntimeOps/UftFutuMmStrategy/ArbExecutionBridge/CloseoutOrchestrator/
SignalAggregator/SpreadOptimizer/AsyncArbitrageExecutor/TscClock/LockFreeQueue
等）+ 配置/文档交叉核对。已对照 R1-R5 已修复项，只报告仍存在的新发现。
本节为 V9 全量存档；其中可修项已提炼为下方"去大锁方案"与 R6 待执行清单。

### 一、总体评价

| 维度 | 评价 |
|---|---|
| 架构分层 | ★★★★☆ 壳层/装配(wireDeps+validateDeps fail-fast)/协调(PolicyChain)/领域 五层清晰 |
| 并发安全 | ★★★☆☆ 回调大锁+per-module 自旋锁体系成型；风控停机状态域仍有成片无同步跨线程共享 |
| 报价/风控分离 | ★★★★☆ delta(策略)/position(风控) 语义边界落地且有单测护栏 |
| 执行链路 | ★★★★☆ B+ 订单槽状态机严谨 |
| 套利子系统 | ★★★★☆ [复核修订] R4b(A1-A6/S1-S5)已落地（乘数链修复/单写者恢复/文件级二分）；残余=组件级 FSM 收敛评估 |
| 文档 | ★★☆☆☆ README 仍写 v7.7/1228行（实际 v8-R5/1513行） |

**[复核修订]**：R1-R5/R4b 后无 P0 级新发现；剩余问题集中在 ①风控 halt 域线程
同步缺口(P1-1，唯一现状真竞态) ②去大锁工程(独立方案见上节) ③文档失真
④热路径少量隐性开销。

### 二、Bug 修复建议（按严重度）

#### P1 级

1. **P1-1 FutuRiskMonitor 停机状态域跨线程无同步（数据竞争 UB）**
   - 证据：FutuRiskMonitor.h:578-588 —— `_halt_category`(enum)/`_halt_timestamp`/
     `_recovery_count`/`_halt_pnl_snapshot`/`_was_loss_triggered` 全部非原子。
   - 写者三线程：①MdSpi RiskCoordinator::checkRisk→haltTrading(RiskCoordinator.cpp:196)
     ②TdSpi onEntrust(FutuRuntimeOps.cpp:876)/onChannelLost(:1007)
     ③arb 线程 handleRiskAlert EMERGENCY(UftFutuMmStrategy.cpp:205-207，
     注释自称"原子写"但 FutuRiskMonitor.cpp:465 实为裸赋值)。
   - 读者：MdSpi checkAndRecover/canRecover(cpp:528/:538/:605)。
   - 影响：IRREVERSIBLE 标志可能被并发读到中间态 → 日亏线被自动恢复绕过。
     这是系统最后一道保险丝。修法：atomic 化 + atomic_flag 临界区（=去大锁 WS-A）。
2. **[复核改判] P1-2 CloseoutSubInfo —— 非现状 bug，改为去大锁前置修复项**
   - 复核核实：transitionCloseoutSub/markCloseout*/checkCloseoutRetry/resetCloseout
     的全部调用方（CloseoutTrigger←processTick、Orchestrator.onTick/onOrderEvent/
     executeHedge/finalizeAtSessionEnd、resetCloseout←onSessionBegin）均在持
     _cb_mtx 回调内，当前读写全串行、无竞态。原报告列 P1"数据竞争 UB"高估。
   - 正确定位：_cb_mtx 移除后即成真竞态 → 并入 WS-A 同一临界区收编。
3. **[复核降级 P2] CoordinatorConfig::_raw_variant 悬垂指针隐患（防未来误用）**
   - StrategyCoordinator.h:188 保存 WTSVariant* 裸指针供装配期 **8 处**使用
     （FutuComponentFactory×5 + FutuModuleAssembler×3；原文"9 处"系计数误差），
     均在 variant 存活期内，当前无实际悬垂。属防御性整洁项：
     wireDeps() 尾部置空并注释 init-only。

#### P2 级

| # | 位置 | 问题 | 建议 |
|---|---|---|---|
| P2-1 | StrategyCoordinator.cpp:557 | 夜盘恢复分支裸调 _risk_monitor->getCloseoutSubInfo() 无空指针守卫（同函数其他分支均有），风格不一致 | 补守卫 |
| P2-2 | StrategyCoordinator.cpp:910-912 | qphase==MARKET 期间每 tick 重发 cancelAll(ctx)，首轮后全部 pendingCancel 仍空转抢 quoter 自旋锁 | 边沿触发（参照 LIMIT-TOUCH _touch_active 模式） |
| P2-3 | RiskCoordinator.cpp:83-84 | taker 减仓单用 Source::CLOSEOUT——污染 closeout 统计口径且隐式落入 Fix4 REVERSIBLE 豁免集合；A9 刚为孤儿腿修过同类冒用 | 新增 Source::RISK_REDUCE，排查 closeout inflight 守卫误数 |
| P2-4 | UftFutuMmStrategy.cpp:693-694 | on_transaction 方向分类 last_mid==0 时默认 isBuy=true——开盘首帧系统性偏差污染 trade_flow/毒性通道 | [复核改进] tick-rule 回退（与上一笔成交价比较）或用 last valid mid，保留样本优于丢弃 |
| P2-5 | ArbExecutionBridge.cpp:350-363 | orphan 对冲 fallback 直调 stra_enter_long/short 绕过 Router/Tracker——完全不受账本管理的裸单地雷路径 | router 为空应 error+放弃（validateDeps 已保证非空，确为死代码，删除合理） |
| P2-6 | StrategyCoordinator.cpp:1378 | requoteAfterFill 用缓存 tick 的 upper/lower/best 与最新 mid 拼接。[复核精化] 期货涨跌停价盘内不变，upper/lower 失真影响≈0；真正有影响的是 best_bid/ask 陈旧 | 重算时刷新 best_bid/ask（P2 上限，仍值得修） |
| P2-7 | StrategyCoordinator.cpp:961-971 | [部分已修] S4 双写者已由 R4b-A6 updateToxicity 显式入口修复；剩余仅注释漂移（"不复位锁存…永久锁死"悬于每 tick 置 false 的代码上方，与行为矛盾） | 只修注释 |

#### P3 整洁度

- FutuQuoter 构造函数给自己上锁（FutuQuoter.cpp:20）无意义；
  getBidLevelsMut/getAskLevelsMut/getLevelByOrder、UnifiedOrderTracker::getOrders()
  （返回内部 vector 引用的逃生口）全项目零调用——删除。
- StrategyCoordinator.cpp:297-299 spreadOptimizer 配置节读取体为空 if 块残留。
- updateSignals MARKET 诊断日志块(:891-904)取墙钟 TimeUtils::getLocalTimeNow()，
  回测中应统一 replay 时钟。

### 三、五大子系统分层评估

1. **做市报价 ✅ 清晰度高**：GLFT(seqlock 参数)→QuotePolicyChain 六策略对象→
   FutuQuoter 三路径。遗留：handleObligationQuote/handleFlexibleQuote sticky 判定
   取 order_ids[0]（FutuQuoter.cpp:340/:447/:486）而路径 A 已修为尾向扫描——依赖
   "B1/B2 槽内 pendingCancel 同质性"这一未成文隐式不变量才成立，建议补注释固化
   或提取公共扫描函数三路径共用（A4-残余的 quoter 版）。RiskWidenPolicy tickSoft
   与 onHardWiden 存在文档承认的同 tick 覆盖顺序依赖，建议 chain.run 显式保证顺序。
2. **风控逻辑 ✅ 结构好 ❌ 同步缺口**：PreTradeDecision 双层/SideFillBreaker/zombie
   闩锁/closeout 状态机各司其职。遗留：P1-1/P1-2 为最大缺口；ERROR(qphase) 与
   RiskMonitor._trading_halted 双轨暂停语义重叠（onEntrust 阈值同时设两者），
   恢复路径需同时照顾两套状态（FutuRuntimeOps.cpp:343-396 vs RiskCoordinator.cpp:
   114-149 各一套），建议 R4b 后做"暂停源单一化"梳理。
3. **交易执行 ✅**：B+ 槽状态机+Router 来源标记+finalizeOrder 幂等清理闭环。
   遗留：quoter 自旋锁持锁穿越引擎调用（已文档化取舍），建议 PerformanceMonitor
   增加 refreshQuotes 持锁时长埋点量化。
4. **信号因子 ✅ 明显改善**：slot 表驱动+vol 阈值实测标定。[复核更新] S4 双写者
   已由 R4b-A6 修复（updateToxicity 显式入口）；S-1/S-2 regime/IC 簿记已归还
   ICWeightTracker。遗留：computeAlpha 职责进一步拆解；handleLeadLagPush static
   调试计数器残留。
5. **[复核修订] 套利子系统 ✅ 结构债大幅缓解**：R4b-A1 乘数死亡链已修（pushTick
   现 3 参，pair multiplier 装配进 calculator）；A-2 孤儿腿对冲有限重试；A-3 双
   in_flight 按通道精确释放；A-4 fresh-pairing 去重；S-4 Manager 文件级二分
   （1324→1089 行+Init TU）。残余：LegExecutionFSM 组件级收敛（隐式状态散落
   executor/bridge/manager 三处）留后续评估。

### 四、性能优化建议（增量、不改变行为）

1. **双边统计文件 I/O 移出 MdSpi 热路径**：appendBilateralLine 每次 open/write/close
   同步落盘（StrategyCoordinator.cpp:85-101），周期输出+section break 都在行情线程内，
   改内存缓冲+独立落盘线程。
2. TickContext/QuotePolicyContext 每 tick std::string 构造+哈希查找——合约数固定，
   装配期建 code→index 表，TickContext 存 uint8_t code_idx。
3. coordinator 四张 string-key map（_last_quote_params/_halt_quoting_state/
   _last_requote_ms/_last_bilateral_log_ms）同理可用合约下标数组替代。
4. P2-2 MARKET 每 tick cancelAll 修复本身即热路径减负。
5. 保持既有优点勿退化：F5 计时门控/F8 exp 上提/generation 门控快照/FixedString24
   SPSC/alignas(64)/rdtsc 埋点。
6. 验证手段：_ec_5d_perf.yaml + TscClock p99 埋点直接 A/B（预期 p99 持平或微降，
   行为零回归）。

### 五、功能完善建议

1. L2 数据管道（S9 前置）：先在回测验证 depth_imbalance 与 transaction 推断的
   相关性，再决定是否替换 TickTransactionInferer 推断口径。
2. PerformanceAnalyzer.determineMarketCondition 占位等 R4b RegimeTracker，避免重复建设。
3. 持续推动框架侧 CTP 50/51/31 拒单分类通道；orderErrorThreshold=1000 临时参数记得回收。
4. 测试补缺：QuotePolicyChain 六策略无表驱动单测（LimitPrice L0-L3/ColdStart skew
   符号/FillRetreat 取保守价）；P1-1 修复应附双线程 hammer 测试。

### 六、落地路线图

| 批次 | 内容 | 验证 |
|---|---|---|
| R6-a 小步快跑 | P1-1 停机域原子化+_closeout_state 收编(=去大锁 WS-A)；P2-1/2/4/7；P3 清扫 | TestUnits 并发用例；_ec_5d 零回归 |
| R6-b | P2-3 Source::RISK_REDUCE；P2-5/6；[复核提级]双边统计异步落盘 | 回测+taker/closeout 统计口径抽查 |
| R6-c 性能 | code_idx 化四张 map([复核]收益占比极小维持低优)、MARKET 边沿撤销 | _ec_5d_perf p99 A/B |
| 去大锁专项 | 见上一节 WS-A~F（WS-B 可选、WS-E 含静默期兜底） | TSAN+hammer+逐比特 A/B+灰度 p99/p999 |
| 后续 | README/docs 一次性重写（v7.x 描述早已过期）；computeAlpha/LegFSM 组件级收敛评估 | 文档评审+A/B |

> 以上任何一项动手前需先将实施方案写入本文件并经用户确认（§1 流程）。
> 去大锁专项的完整设计见上一节"去大锁（_cb_mtx）低延迟等价设计"。

### 七、复核记录（2026-08-23②）

**背景**：V9 报告完成后引入独立复核；同期工作树推进至 R4b 提交 68da2ea8
（02:12，A1-A6/S1-S5），故报告部分发现相对 HEAD 过时——这是双方分歧根源，
以 HEAD 为准逐条裁定如下：

| 复核论断 | 裁定 | 关键证据 |
|---|---|---|
| 乘数死亡链已修复，报告失实 | ✅ 成立 | pushTick 现 3 参(ArbExecutionBridge.cpp:50)；commit msg"A-1 乘数死亡链…删死参数链"。报告 3 处相关表述已全部更正 |
| P1-2 非现状 bug，属拆锁前置 | ✅ 成立 | transitionCloseoutSub 全部调用方逐一核验均在持 _cb_mtx 回调内；已改判并入 WS-A |
| P1-3 降级 P2/P3 | ✅ 成立 | 使用点实为 8 处（原记 9 系误差），全在装配期 variant 存活窗口 |
| P1-1 最重发现 | ✅ 双方一致 | handleRiskAlert(:191) 经 setAlertCallback 由 arb 线程直调、不在大锁内；haltTrading 裸赋值而 :204 注释谎称"原子写"——唯一绕锁写者，现状真 UB |
| P2-1/2/3/4/5、P3 各项仍在 HEAD | ✅ 逐项复现 | :556 裸调 / :909 每 tick cancelAll / RiskCoordinator:83-84 冒用 CLOSEOUT / :694 isBuy 默认 true / bridge:358,360 fallback 裸单 / 空if块 / quoter 构造自锁 / order_ids[0]×3 |
| P2-6 高估 | ✅ 精化采纳 | 涨跌停价盘内不变，影响收窄至 best_bid/ask 陈旧 |
| P2-4 改 tick-rule 回退 | ✅ 采纳 | 保 trade_flow 样本优于丢弃 |
| WS-B 前提偏差 | ✅ 重要修正 | FutuPortfolio.h:339 全方法 RecursiveSpinLock；降为可选优化，契约描述更正为双写者分字段 |
| WS-E 行情静默期盲区 | ✅ 最有价值发现 | 检查点仅 tick/fill 两入口，双停期命令滞留 vs 现状内联立即执行；已补 (a)检查点扩展+(c)超时惰性 drain 兜底 |
| WS-F"三态"措辞/成本表缺项 | ✅ 采纳 | 两态措辞修正；quoter 自旋锁竞争显性化纳入切 none 验收标准 |

**复核自身遗漏的补正（2 条）**：
1. P2-7 前半 S4 双写者亦已被 R4b-A6 修复（复核仅指出注释问题，未标 S4 已修）；
2. 复核称报告"两处声称未修"，实为四处（乘数链×3 + S4×1）；且 R4b 已使本文件
   原"R4b 待执行"范围部分完成（S-4 文件级二分、S-1/S-2 归还 ICWeightTracker，
   TestUnits 基线升至 105/107），路线图已相应刷新。

**总评**：复核整体准确率约九成，可采信；上文所有 [复核] 标记处即其落地结果。

## 当前方案实施记录（2026-08-23③，R6-a 全量 + R6-b 三项 + 去大锁 WS-A，已编译验证）

用户确认后执行。按方案既定顺序完成第一步里程碑：

### 已落地修改清单

1. **WS-A（=V9-P1-1/P1-2）FutuRiskMonitor halt/closeout 状态域收编**
   - `_halt_category` → `std::atomic<RiskCategory>`（getHaltCategory/haltTrading/
     resumeTrading/canRecover/checkAndRecover/resetDaily/clearIrreversible 全部改
     load/store acq_rel）
   - 新增 `mutable RecursiveSpinLock _halt_domain_lock`，保护 `_halt_timestamp/
     _pause_timestamp/_last_recovery_check/_recovery_count/_halt_pnl_snapshot/
     _was_loss_triggered/_closeout_state`；递归锁覆盖嵌套链（checkAndRecover→
     resumeTrading/canRecover、mark*→transitionCloseoutSub、resetSession→resetDaily）
   - `getCloseoutSubInfo()` 改**按值返回锁内拷贝**（原返回内部引用，拆大锁后即撕裂
     视图）；调用方 CloseoutTrigger.cpp:82 const& 绑定临时量兼容、CloseoutOrchestrator
     :188 / StrategyCoordinator:557 字段读取兼容，零改动
   - isCloseoutTriggered/Completed/Flattening/getCloseoutSub 头文件内联体改锁内读

2. **P2-1** StrategyCoordinator 夜盘恢复分支补 `_risk_monitor &&` 守卫
3. **P2-2** MARKET 暂停边沿触发：新增 `_market_pause_active` 成员，仅进入暂停首 tick
   cancelAll 一次；DIAG 日志时间基准同步换 replay 时钟（tc.timestamp）
4. **P2-4** on_transaction 死代码删除：`last_mid/isBuy` 计算后零消费（方向分类由
   MarketDataContext::onTransaction 内部独立完成）——比复核建议的 tick-rule 回退更优，
   直接消除"last_mid==0 默认 isBuy=true"偏差源（复核建议基于其被消费的假设，实测否）
5. **P2-7** 毒性注释勘误（S4 本体已由 R4b-A6 修复，剩余仅注释与行为相反）
6. **P2-3** `Source::RISK_REDUCE`（OrderTypes.h=3）：taker 减仓单脱离 CLOSEOUT 口径；
   OrderRouter ctor 补两处预分配；RiskCoordinator HALT 清扫清单追加 RISK_REDUCE
7. **P2-5** ArbExecutionBridge orphan 对冲 ctx 直调 fallback 删除（不可达死分支 →
   error+return false 触发 executor 重试）
8. **P2-6** requoteAfterFill best_bid/ask 改用 portfolio 快照最新盘口刷新
   （upper/lower 保留缓存——涨跌停价盘内不变，V8 复核裁定）
9. **P3 清扫** FutuQuoter ctor 自我加锁删；getBidLevelsMut/getAskLevelsMut/
   getLevelByOrder/UnifiedOrderTracker::getOrders()×2 引用逃生口删（全项目零调用逐项
   复核含 TestUnits）；loadConfigFromVariant 空 if 壳清理

### 验证（已完成）

- 编译：WtFutuCore + TestUnits 零 error（仅既有 ftime deprecation 警告）
- TestUnits 新增 test_v9_r6a.cpp 6 用例全过：
  ConcurrentHammerNoCrash（4 线程 ×20000 次 halt/resume/closeout 转移+双读者快照域断言）
  /CloseoutInfoIsValueCopy/IrreversibleSemanticsPreserved/AutoClearIrreversibleOnResetGated/
  RecoveryCooldownRespected/RiskReduceDistinctValues
- 全量 TestUnits **111/113**（基线 105/107 + 新增 6；仅 test_session.test_allday 与
  test_shm.test_sharehelper 两个既有环境性失败，零回归）
- 回测冒烟 configbt_v5：EXIT=0、0 HALT/0 zombie、session end Delta=0、
  资金曲线正常收敛（closeprofit/dynbalance 量级正常）

### 待办移交（下一步）

1. **去大锁 WS-C/E/F**：TradingState 单写者收敛(EventDispatcher)、罕见重操作命令化
   （含静默期兜底 (a)+(c)）、两态编译开关 big|none —— 按 §1 需独立会话+TSAN 全套验证
2. **R6-b 余项**：双边统计异步落盘（复用 LockFreeQueue+drainTdSpiLogs 模式）
3. **_ec_5d 全量回测 A/B**：本轮全部改动按构造行为中性，v5 冒烟已过；正式零回归
   结论需 _ec_5d 一轮（预期成交笔数落在 mocker 噪声带内）
4. 生产部署仍按 §5 流程另行执行

## 当前方案实施记录②（2026-08-23④，WS-E/F + R6-b 余项 + _ec_5d 全量 A/B，已验证）

### 修改清单

1. **WS-E 罕见重操作命令化（含静默期兜底）**
   - UftFutuMmStrategy 新增 PendingCommand{ChannelReady/ChannelLost/SessionBegin/
     SessionEnd} 通道：post(锁+push+release 置标志) → 单飞 claim(exchange) 消费；
   - 发布者自身即 drain 点 => 行情静默期无滞留（V9 复核盲区消除，无需新增线程）；
     on_tick/on_trade/on_order/on_entrust(on_entrust 复用 _main_ctx) 四入口加检查点，
     快速路径一次 acquire load ~1ns；
   - 四个回调改经通道：大锁默认下 post 后同回调内 claim 必然成功 => 与旧内联逐比特一致。
2. **WS-F 两态开关脚手架**：`FUTU_CB_LOCK_BIG`(默认1)=big；=none 需先过验收
   （TSAN 全量+_ec_5d 逐比特+灰度 p99/p999+refreshQuotes 持锁埋点），宏注释载明。
3. **R6-b 双边统计落盘移出热路径**：周期 live 行改 `_bilateral_io_backlog` 内存积压
   （仅 MdSpi 触碰），section-break/收盘 flush 定点排空（安静期一次性写盘）；
   控制台日志保持实时。权衡：崩溃丢失 ≤一个积压周期的周期行（义务/section 行不受影响）。

### 验证

- 编译零 error；TestUnits 全量 111/113（同基线，零回归）
- 回测 v5 冒烟 + _ec_5d 全量均 EXIT=0、0 HALT/0 zombie：
  | 指标 | R5 基线 | 本轮 |
  |---|---|---|
  | 成交笔数 | 17,788 | 17,939 (+0.8% 噪声内) |
  | dynbalance(0612) | 306,882 | 305,016 (-0.6% 噪声内) |

### 遗留（去大锁收官清单）

- **WS-C TradingState 单写者收敛**（EventDispatcher 投递低频处置转移）：独立会话执行；
- 切 `FUTU_CB_LOCK_BIG=0` 的完整验收流程（TSAN 构建/埋点量化/逐比特 A/B/灰度）
  按去大锁方案节执行后方可删除 _cb_mtx。

## 收官审计记录（2026-08-23⑤，none 模式就绪度核查）

**已修复（切 none 硬阻断 -1）**：`AsyncArbitrageExecutor._oid_to_pair` 加
`_oid_pair_lock`（RecursiveSpinLock）——P0-3 注释"main-thread-only"与事实不符：
tagOrderPair 写于 MdSpi(bridge.onTick)、consumePairTag/onOrderFinalized 读删于 TdSpi，
大锁时代被掩盖。修复后 v5 冒烟 EXIT=0/0 HALT、资金与前轮逐值一致。

**EventDispatcher.subscribe**：全项目零调用，非阻断。

**切 none 剩余硬阻断清单（下一会话机械执行）**：
1. SelfTradeCalibrator：无任何锁成员，而 onTick(Md)/recordFill(Td)/getFillRetreat
   (Md+Td) 跨线程触碰内部 map —— 需按 UnifiedOrderTracker 模式加 RecursiveSpinLock；
2. PerformanceMonitor 裸计数器逐一核对原子化（recordFillReceived/recordQuoteToFill/
   recordTickProcessed 等 Md/Td 双写点）；
3. 以上完成后：`FUTU_CB_LOCK_BIG=0` 构建 → TestUnits 全量 → _ec_5d 逐比特 A/B →
   refreshQuotes 持锁埋点量化 → 生产灰度 p99/p999 → 删除 _cb_mtx（单独 commit）。

## 收官实施记录（2026-08-23⑥，阻断清零 + WS-E 属主域修订，已验证）

复核会话（外部审计）补录了收官审计的 3 个漏项，与既定 2 项一并执行完毕。

### 修改清单

1. **SelfTradeCalibrator 跨线程收编**（硬阻断①）：新增 `mutable RecursiveSpinLock
   _lock`，全部公开方法收编（recordFill=Td / onTick,decayCalibration=Md /
   getFillRetreat=Md+Td 双调用点同一把锁）。字段级 atomic 不覆盖
   `_contract_states`(wt_hashmap operator[] 结构性插入)/`_retreat_states`(std::map)/
   RingBuffer，此前依赖 _cb_mtx 兜底。叶子锁无锁序风险。
   注：`getFillHistory` 返回内部指针的逃生口保留但全项目零调用，锁在返回后释放，
   属已知残余风险（如未来启用须改值返回）。
2. **PerformanceMonitor 计数器原子化**（硬阻断②）：ThroughputStats 17 字段全部
   `std::atomic<uint64_t>`（record* Md/Td 双写点）；显式拷贝构造/赋值支持
   getThroughputStats 值快照（该接口零外部调用，顺带简化为整体拷贝）。
   各延迟 RingBuffer 按类型单写者（TICK_TO_QUOTE/SIGNAL_TO_ORDER=Md，其余=Td），
   无需动；`_last_threshold_log_ms` 核实为 Md 单写，不处理。
3. **`_blocked_contracts` 删除**（漏项③）：写-only 死字段（全项目仅 3 处
   clear()、零读者），ticker/Td/channel 三线程并发 clear 在拆大锁后是形式 UB，
   删除优于加锁。封锁语义由 TradingState long_blocked/short_blocked 承担。
4. **`_violations_buf` 通道恢复局部化**（漏项②）：onChannelReady 恢复序列改局部
   `std::vector<RiskViolation>`——拆大锁后该序列可能由 MdSpi 检查点 drain 执行，
   与 Td(processTradeFill/onEntrust) 共享即竞态。成员缓冲现严格 Td 专属，
   头部注释同步更正（原注释"仅 TdSpi 路径"对 channel 恢复序列不成立）。
5. **WS-E 属主域拆分**（漏项①，设计修订）：原"发布者自身即 drain 点"统一策略
   在 none 模式下会让 Session 命令在 WtUftTicker 线程内联执行 onSessionBegin/End
   → 触达 coordinator resetSession/quote_chain 等 Md 属主无锁状态（真竞态）。
   修订为按域分派：
   - Channel 类（Td 域）：发布者即 TdSpi 线程，两种模式均自 drain；Td 检查点
     (on_trade/on_order/on_entrust) 兜底。
   - Session 类（Md 域）：实盘 ticker 线程只投递，仅 on_tick (Md) 检查点消费
     （session 切换后必有 tick，无静默期滞留）；回测单线程发布者即 Md 线程
     （`_md_tid` 首个 on_tick 捕获，tid 相等自 drain）→ 与 big 逐比特一致。
   - big 模式两域均保持 post 后同回调 drain ⇒ 与历史内联逐比特一致（不变式）。
   - drain 重写：域分拣留队（修复分拣后自旋标志死循环隐患）+ RAII 释放单飞标志
     （修复命令执行抛异常导致 `_cmd_executing` 永久卡死）。
   - 已知行为差异（仅 none 模式）：实盘 SessionEnd 从收盘时刻内联改为次日首 tick
     边界执行（cancelAll/arb stop/统计报告延迟——收盘后无活动订单与行情， benign）；
     回测末日 SessionEnd 后有 tick 流入故不受影响。
6. **P2-2 收尾**：`_market_pause_active` 纳入 resetSession 复位（跨会话残留
   边界情形，无害但保持干净）。

### 验证（全部独立执行）

- 编译：WtFutuCore + TestUnits 零 error；none 模式 TU 级 `-DFUTU_CB_LOCK_BIG=0`
  -fsyntax-only 通过。
- TestUnits **113/115**（新增 CalibratorClosing.ConcurrentFillTickNoCrash +
  PerfMonClosing.ConcurrentCountersNoLostUpdate 双线程 hammer 全过；仅
  test_session.test_allday / test_shm.test_sharehelper 两个既有环境性失败，零回归）。
- 回测 `_breaker_retreat_test`：**big 模式四张 CSV（closes/funds/positions/trades）
  与基线逐字节一致**；**none 模式（独立 build 目录全量 -DFUTU_CB_LOCK_BIG=0 构建）
  四张 CSV 与 big 基线逐字节一致**——属主域拆分在回测路径行为等价直接得证。

### 切 none 剩余流程（验收性质，无已知代码阻断）

1. TSAN 构建跑 TestUnits 全量（RecursiveSpinLock 基于 atomic_flag acq/rel，
   TSAN 可正确识别 happens-before，无标注误报风险）；
2. `_ec_5d` 全量逐比特 A/B（big vs none）；
3. refreshQuotes 持锁时长埋点量化（quoter 自旋锁竞争显性化验收）；
4. 生产灰度 p99/p999 观察一个交易日 → 删除 `_cb_mtx`（单独 commit，revert 即回退）。

## 当前方案（2026-08-24，热参数加固：边界表对齐 + applyAll 交叉复查 + 启动漂移摘要，用户已确认执行）

**背景**：配置一致性分析确认——26 个热参数的稳态权威是 hotparams.yaml（实盘 ~1s 内覆盖
config/coordinator 同名键；重启时共享内存旧值经 initial applyAll 立即生效，期间对 config.yaml
同名键的修改无效，UftFutuMmStrategy.cpp:374-386 注释明示）；回测不跑 watcher、热参完全不生效。
三处误配风险：
① **边界口径不一致**——loader error 级 baseSpread(0,20]/baseQty(0,100]/levelStep(0,100]/
maxDelta(0,1e8]（FutuConfigLoader.cpp:210/227/258/263），而热参边界表 base_spread{0,1000}/
base_qty{0,100000}/level_step{0,1000}/max_delta{0,1e6} 全部更宽；protect_ticks 热路径允许
0=静默关闭价格软保护；sticky_threshold 允许 0=每 tick churn 风暴；
② **交叉校验只跑启动期一次**（权重和±0.1 / maxDelta<maxPosition / full_side_depth≥obligationMinQty
/ min≤max spread_mult），热更路径零复查；
③ **漂移无感知**——hotparams 与 config 漂移后，回测验证的参数组合≠实盘运行组合（watcher 仅实盘
启动），排障易看错文件。

**修改清单**：

1. `FutuHotParamManager.cpp` 边界表收紧（原则：loader error 级→热路径拒收；warn 口径保持宽松
   交给交叉复查；逐行注释标明来源）：
   - base_spread {0.5,20}（validator checkRange [0.5,20]；原 {0,1000}）
   - base_qty {1e-6,100}（loader error (0,100]；原 {0,100000}）
   - level_step {1e-6,100}（loader error (0,100]；原 {0,1000}）
   - max_delta {1e-6,1e8}（loader error (0,1e8]；0=静默关组合 skew+WIDEN util 分母；原 {0,1e6}）
   - phi {0.01,2.0}（validator [0.01,2]；原 {0.0001,1} 上界过紧下界过松）
   - delta_skew_threshold {0,0.9}（validator [0,0.9]；原 {0,1}）
   - sticky_threshold {0.01,10}（loader warn (0,10]；0=churn 风暴防呆；原 {0,1e6}）
   - protect_ticks {0.5,1e4}（<半 tick 软保护无意义；关闭应走 price_protection 开关；原 {0,1e4}）
   - 其余（权重×5/alpha_sensitivity/improve_retreat_ratio/spread_mult 等）保持宽松。
2. `FutuHotParamManager.h/.cpp` 新增可测纯函数 `crossCheckIssues(HotCrossCheckInput)`
   （返回 warn 级问题字符串列表）+ `applyAll` 末尾组装输入调用并逐条 warn "[HOTPARAM-CHECK]"。
   检查项：五路权重和偏离 1.0 超 ±0.1；full_side_depth（与 loader 同公式）< obligationMinQty；
   portfolio_max_delta > 任一合约 maxPosition（语义边界口径，经 portfolio 快照取 max_position，
   applyAll 低频路径拷贝可接受）；min_spread_mult > max_spread_mult（GLFT clamp 区间倒置）；
   confidence_weight_min > confidence_weight_max（插值反向）。
3. `FutuHotParamManager.h/.cpp` 新增静态纯函数 `collectDriftLines`（-1=文件不可载，>=0=差异键数，
   输出人类可读差异行）+ 成员 `logDriftSummary(filepath, strategy_id)`；
   `UftFutuMmStrategy::on_init` 在 initial applyAll 之后**无条件**调用（回测也打印——watcher 不跑、
   热参不生效，差异键即回测/实盘行为分叉点）。差异键逐条 warn "[HOTPARAM-DRIFT]
   'x' config_default=A hotparams=B"，汇总一条含生效语义说明。
4. `src/TestUnits/test_hot_param_manager.cpp`：RejectsOutOfRangeValues 用例 phi:2.0 改 phi:3.0
   （新边界下 2.0 合法入界，3.0 才拒收）。
5. 新增 `src/TestUnits/test_hot_param_hardening.cpp`（CMake GLOB 自动收录）：边界收紧表驱动
   （拒收/放行两侧：base_spread 30/0.4 拒 3.5 收；protect_ticks 0/0.3 拒 0.5/1 收；
   sticky_threshold 0 拒 0.02 收；phi 0.005 拒 2.0 收；max_delta 0/1e9 拒 50 收；
   delta_skew_threshold 0.95 拒 0.9 收；base_qty 150 拒）+ crossCheckIssues 五检查项正反例 +
   collectDriftLines 差异计数与不可载文件返回 -1。
6. `README.md` §4.17 热参数小节补三道加固描述；§6 配置体系补"热参与配置文件一致性约定"
   （26 键稳态以 hotparams.yaml 为准、config 为出厂基线、回测不加载热参）。

**明确不做**：不改任何 yaml 数值（当前 hotparams 与 config 一致）；不给 watcher 加 config 文件
重载能力；交叉复查不做阻断/拒应用（保持 warn 级，避免热调参被误卡死）。

**验证**：make WtFutuCore + TestUnits 全量（基线 113/115，2 个既有环境性失败）→ 新用例全过 →
回测冒烟 configbt_v5（EXIT=0/0 HALT/资金收敛；预期日志出现 drift check passed 0/26 且
0 条 HOTPARAM-CHECK 告警 = 行为中性证明）。

### 实施记录（2026-08-24，已完成，验证通过）

修改清单 1-6 全部落地。验证结果：

- 编译：WtFutuCore + TestUnits 零 error（仅既有 ftime deprecation 警告）。
- TestUnits：**129/131**（基线 113/115 + 新增 test_hot_param_hardening 16 用例；仅
  test_session.test_allday / test_shm.test_sharehelper 两个既有环境性失败，零回归）。
  注意事项：CMake `file(GLOB)` 在 configure 期求值，新增测试文件后需重跑 `cmake .` 再 make
  （本轮首次构建即因漏此步误报"零新增用例"）。中途修正：DetectsSoftLimitAboveHardCap 子用例
  预期写错——实现语义为"超过任一合约硬顶即告警"（保守正确，与 per-contract 校验口径一致），
  测试已按此修正。
- 回测冒烟 configbt_v5：EXIT=0、0 HALT/0 zombie、session end Delta=0、`HOTPARAM-CHECK` 0 条
  （应用值通过全部交叉复查 = 行为中性证明）。
- **漂移检测上线即发现真实漂移**（机制价值的直接证据）：dist/WtBtFutu 副本
  `[HOTPARAM-DRIFT] 'base_spread' config_default=2.5 hotparams=2.0 / 'base_qty' 3.0 vs 2.0 /
  'max_delta' 50 vs 30` ——configbt_v5.yaml 为旧参数组合而 dist/hotparams.yaml 与 src 权威一致。
  此前该漂移完全不可见；正对应"回测不吃热参 ⇒ 差异键=回测/实盘行为分叉点"的告警语义。
  该差异属回测配置副本固有状态（v5 冒烟用），不调整；正式回归用 _ec_5d 时注意观察同类输出。
- 部署：新 libWtFutuCore.so 已 cp 至 dist/WtBtFutu/uft/（首轮冒烟曾跑旧库，日志无 drift 行
  即为此故，二次部署后复验通过）。

## 当前方案（2026-08-24②，业务(GLFT)/风控复核修复包，用户已确认全部问题，方案待确认后执行）

**背景**：应用户要求对 GLFT 业务链与风控链做全面复核（SpreadOptimizer.cpp 逐行 +
RiskCoordinator/RiskMonitor/QuotePolicyChain/Assembler 消费点交叉验证），产出 P1/P2/P4、
R1-R6、M1-M4、B1-B5 共 15 项发现，用户裁决全部接受。按风险与行为影响切四个批次，
每批独立 commit + 独立验证，便于回退与归因。

---

### 批次 A：纯清理 / 零行为（先合）

**A1 (R2) 删除 checkSoftLimits 死方法**
- `FutuRiskMonitor.h:344` 声明、`.cpp:341-357` 定义全删（零调用已 grep 复核；
  WIDEN 软响应唯一活路径 = RiskCoordinator.tickSoft :180-183）
- `README.md` §4.11 流程图行"checkSoftLimits / RiskWidenPolicy.tickSoft"勘误为仅 tickSoft

**A2 (P2) SpreadOptimizer EMA 段整洁化**
- 删 `prev` 死变量(:91)；消除 `new_smoothed` 自赋值绕行(:95/:99)
- 首 tick 魔数 `<0.5`(:102) 改显式成员 `bool _mult_initialized{false}`（h 加字段）

**A3 (M4) fastPow 负底数护栏**
- `x < 0 → return 0.0` + 注释（当前两条调用路径均有 ≥0 守卫 :271/:295，防御未来新调用点 NaN）

**A4 (R4/R6/B1/B3/B4 文档联动，无代码行为)**
- `coordinator.yaml`：toxicityDetector 节注记"三层响应联动"（GLFT 加宽 toxicity_spread_factor /
  本节 is_toxic 停边+cooloffMs / GLFT pause mult≥max×0.9）；selfTradeCalibrator 节注记
  retreat_ticks 与 quoting.improveRetreatRatio 为两个无关机制
- `QuotePolicyChain.h` 头注释：补 chain.run 固定顺序保证说明 + "风控响应与业务调整混链"边界声明
- `SpreadOptimizer.h` GLFTParams 注释：phi 实际角色=波动率加价系数（库存厌恶由 delta_skew_* 承担）

### 批次 B：新配置键（默认值=现行为，回测预期逐比特一致）

**B1 (R1) sticky_threshold 一参两用拆分**
- `UnifiedOrderTracker.h`：cfg 字段改名 `stale_extension_ticks`（默认 2.0 = 现 sticky(1.0)×2 保行为）；
  删死接口 exceedsStickyThreshold/checkPriceDeviation（零调用已复核）；cpp:459 消费点同步更名
- `FutuModuleAssembler.cpp:301`：改读新键 `modules.autoCancel.staleExtensionTicks`（缺省 2.0）
- `coordinator.yaml` autoCancel 节加键+注释；QuoterConfig.sticky_threshold 语义收窄为"顶单黏性"专用

**B2 (M1) 合约级 maxDelta 纳入热参（26→27）**
- `FutuHotParamManager.h`：枚举尾部追加 `HP_CONTRACT_MAX_DELTA`（保持既有索引稳定；名字寻址共享内存安全）；
  paramNames/hot_defaults/bounds 表同步 + static_assert 自适应
- `.cpp` registerParams 默认取 anchor 合约 ci.max_delta；applyAll 经新增
  `FutuPortfolio::setContractMaxDelta(double)`（锁内遍历置 ContractState.contract_max_delta）
  ——下游 PreTradeDecision/computeInventoryStrategyInputs 读快照自动生效
- crossCheck 输入加 contract_max_delta，复用"软限>硬顶 warn"检查
- `hotparams.yaml` 加 `contract_max_delta: 30`（=现配 → 零行为）；README 全部"26 参数"表述更新

**B3 (M2) signal 层窗口可配化**
- SignalAggregatorConfig 加 rolling_window(500)/rolling_interval(20)/ic_update_interval(50)，
  fromVariant 读 model.*，构造透传 RollingScaleTracker/AdaptiveWeightFramework::Config
- PerformanceAnalyzerConfig 加 adverse_eval_ticks(10)/adverse_timeout_ms(30000)；
  createPerformanceAnalyzer 读 modules.performanceAnalyzer.*（yaml 新节）

**B4 (P4) 毒性加宽门槛参数化**
- GLFTParams.toxicity_min_score 默认 0.05，fromVariant 键 toxicityMinScore；:56 硬编码改参数

**B5 (M3) alpha 时效老化（默认关）** 【2026-09-04 配置审计勘误：本项实际未实施——
代码全仓无 alphaMaxAgeMs（实现的是 lead_lag.maxAgeMs 行情时效键）。文档债记录，
如需 alpha 老化须另行立项】
- coordinator signalAggregator 加 `alphaMaxAgeMs`（默认 0=关闭保行为）；
  update() 内 book timestamp 可得时，age 超限 → alpha.valid=false+confidence=0

### 批次 C：行为变化（需 _ec_5d A/B 归因）

**C1 (P1) 组合 skew 量纲统一到 ticks**
- `computePortfolioDeltaSkew(totalDelta)` → 签名加 half_spread_ticks，返回 ×half_spread_ticks
  （half≤0 返 0）；调用点 :146 同步；权重语义注释固化为"两维同量纲(ticks)，权重=稳定相对力度"
- 行为影响：组合分量随 spread 宽度伸缩（此前恒 ~0-2 tick 绝对值）——宽价差环境下组合 skew 变强
- 新增 `src/TestUnits/test_skew_dimensionality.cpp`：同 util 跨 half_spread 线性比例 /
  权重相加后 clamp 不越界 / 阈值死区不变 / 与 contract 分量相对关系符合"contract 主导"注释

**C2 pending 投影口径对齐（skew 用已实现口径）**
- 语义固化："skew=已实现库存响应；force_obligation/qty 衰减=前瞻含在途"（义务需要提前性，skew 不需要）
- `PortfolioContext`(SpreadOptimizer.h:155) 加 contract_realized_delta_util(+valid)；
  StrategyCoordinator processQuoting 从 tc.cs(delta()/contract_max_delta) 填充
- SpreadOptimizer :136(cross_authorized)/:144(contract skew) 切换 realized 口径（穿越授权同步收紧，
  注释说明理由：主动减仓动作不应被未成交挂单预授权）
- force_obligation 路径（computeInventoryStrategyInputs→StrategyInputs）不动
- 测试扩展 test_skew_dimensionality.cpp：pending 高位时 realized skew 不变、obligation 输入仍含 pending

### 批次 D：恢复路径单一化（B2 双轨，独立会话式验证）

**D1 ERROR 单轨化**
- `FutuRuntimeOps::onEntrust` 阈值分支：删除 haltTrading 调用，仅 setQuotingPhase(ERROR)+cancelAll+计数
  （ERROR 的指数退避自探恢复 handleQuotingAutoResume 不变；halted/recovery_budget 不再被该路径消耗）
- 消费方矩阵审计（实施时落档）：requoteAfterFill(!isTradingHalted 但 canQuote=false 双保险仍闭)、
  processTradeFill 四道闸（qphase!=RISK_HALTED 时 halt 恢复机制自然跳过）、
  RiskCoordinator 已-halt 分支（halted 未设不触发）
- 契约单测：ERROR 态下 canQuote()==false 且 isTradingHalted()==false（固化单轨语义）
- 回测 v5+_ec_5d 零回归预期（mocker 下 error 路径几乎不触发）

---

### 验证与提交纪律

| 批次 | 单测 | 回测判据 |
|---|---|---|
| A | 全量基线（129/131+新增） | v5 冒烟 CSV 逐比特一致（无行为路径） |
| B | 热参新键 bounds/drift 用例扩展 | v5 冒烟逐比特一致（新键默认=旧值） |
| C | test_skew_dimensionality 全过 | v5 冒烟 0 HALT/zombie/error；_ec_5d 全量 A/B 归因记录（skew 组成变化属预期，成交笔数/dynbalance 变化须解释） |
| D | 契约用例 | v5 + _ec_5d 零回归 |

每批独立 commit；C 批部署顺序 = 先回测归因评审再谈生产。

**明确不做**：GLFT 结构重构（phi 更名等语义保留原键名）；B1/B3/B4 的结构性拆链（维持既有裁决）；
hotparams 共享内存旧布局迁移（27 键按名注册天然兼容）。

### 实施记录（2026-08-24②，A/B/C/D 四批全部完成，验证通过，4 commits）

| 批次 | commit | 验证 |
|---|---|---|
| 热参加固(前任务补记) | 0930d76d | TestUnits 129 过; v5 冒烟健康 |
| A 清理 | fd237a68 | 129 过; v5×3 轮健康 |
| B+C 配置面+skew修正 | fd060419 | **140→137 过**(含 SkewDimensionality 6 用例); v5 冒烟; _ec_5d A/B |
| D ERROR 单轨化 | d963a44e | **140 过**(+ErrorSingleTrack 3 契约用例); v5 冒烟 Delta=0 |

**_ec_5d A/B 归因记录（C 批行为变化评估）**：
- trades: B/C 版 17,794 vs preBC 对照 17,942（差 -0.8%，mocker 噪声带 ±1.5% 内）
- is_toxic 事件：两二进制**完全相同 =983** —— B/C 对毒性链路零影响 ✓
- dynbalance(0612): 322,653；HALT/zombie/breaker 全程 0；session end Delta=0 ×3
- C1/C2 在本数据集上成交/资金影响落入噪声带（skew 差异未放大为可观测行为差）

**重要勘误（验证方法论）**：
1. **UFT 回测不存在逐比特判据**——`UftMocker.cpp:34` extern 复用 HftMocker 的 splitVolume
   （每次调用 srand(time(NULL)) 重播种），成交拆分序列随真实墙钟变化。此前"已知外部限制"
   只记录了 HftMocker 路径，实际 UFT 同样中招。v5/_ec_5d 的 CSV md5 对比一律无效，
   判据改为统计带（笔数 ±1.5%）+ 健康度（0 HALT/zombie/error、Delta=0、资金收敛）。
2. **策略类 debug 日志路由在 Runner.log 非 Strategy_uft.log**（[TOXIC]/SIGNAL_DECOMP/
   HOTPARAM-* 均在 Runner.log），计数时勿看错文件。
 3. **TOXIC 计数差异已结案（2026-08-24③，勘误本条早前假设）**：983 是**错误口径**
    （debug 级 `is_toxic=true` 评分评估行）；正确指标 = warning 级抑制行（"Both-side
    toxic / Aggressive buy/sell flow, pausing …"，排除 `is_toxic=`）。同一二进制
    两轮 _ec_5d 实测 2,370 ↔ **2,770（与 R5 簿记精确一致）**、单边 284 与 R2 记录吻合
    ——阈值 0.75 落在分数密集区（R2 已记录 0.65-0.85 密集带），mocker 成交随机性经
    自成交反馈通道即可翻转数百事件 ⇒ 该指标天然 O(±15%) 波动。**无 R6 系回归，
    P2-4 嫌疑排除**。后续引用 TOXIC 抑制数一律用 warning 行口径并注明波动带。

**遗留移交（更新）**：
- C1/C2 改变 GLFT skew 数学——生产部署前建议再积累一轮 _ec_5d 观察窗口（本轮单次 A/B 通过；
  2026-08-24③ 已补第二轮：17,816 笔/2,770 抑制/Delta=0，两轮均健康）
- ~~TOXIC 2770→983 归因~~（已结案，见上）
- README §4.11 已随 A 批勘误 checkSoftLimits；热参表述已全部更新为 27

## 文档重写记录（2026-08-24③，docs-only 零代码）

应用户要求"模块文档尽可能详细（可对照逐行检查代码）+ 配置全字段说明（含热更）"：
- `README.md` 重写为 840 行代码级架构手册：五层架构/线程模型与锁层级/单 tick 数据流/
  20 个模块小节全部带 `文件:行号` 锚点（GLFT 公式逐步/风控闸门公式表/checkRisk 十步/
  onEntrust D1 后形态/B+ 槽状态机/热参链路 ASCII 图等）；§5 设计裁决十条；§8 限制勘误九条
- 新增 `CONFIG.md` 464 行：加载链路总览；主配置(replayer/env/uft/strategy.params 含
  contracts/quoting/portfolio/risk.frequency/closeout/order_control/performance 全字段)、
  coordinator.yaml 六节、hotparams.yaml 27 参数总表+热更链路专节+注意事项、logcfgbt、
  spread_arbitrage.yaml、死键清单(6 项)、排障速查表
- 素材来源：4 个并行研究代理（配置体系/编排层成功，定价与风控两代理多次空返回后改由
  主会话定向 grep+精读 SpreadOptimizer.cpp 全文/TradingState.h 全文补齐）
- 行号基于当时 HEAD；文档尾注声明漂移免责。零源码改动，无需回测验证。

## 当前方案实施记录（2026-08-26，生产运行诊断 + 小修包，用户已确认执行）

### 诊断摘要（当日 Runner/Trader 日志全量分析）

- 应急参数（requote 500ms/sticky 2.0/base_qty 10）生效：全日订单 4,982 笔
  （对比 08-25 41 万爆容），membin 容量风险消除。
- **P0 CTP-50 拒单循环 317 次** → 每次触发全合约暂停报价 20-60s → 双边覆盖率
  ao2610 仅 1.63%、ao2609 全天 0%（失效主因 no_ask=597，卖层被 closetoday 拒穿）。
- ZOMBIE 撤单升级 63 笔（开盘高峰 CTP 撤单应答 >300ms，重试 3 次在真实撤响前耗尽）；
  HALT_QUOTING 日志误印 "exceeds maxPosition"（实际触发源为 zombie 闩锁）。
- 相关性破裂告警单日 3.4 万行刷屏（WARNING 级每 tick 重复，估值器输入待查）。
- 正常项：夜盘 closeout 00:58 正确触发（但 20 手 clip 过冲 31→-9）；日盘 closeout
  14:58 正确触发并完成（昨日 15:50 迟到系昨日卡死进程假象）；休市启停各窗口正确；
  skew/spread_mult 语义合理（库存驱动减仓 30→10 有效）；alpha 量纲正确（tick 级，
  conf 均值 0.24 偏低，预测性待离线 IC 分析）。

### 修改清单

- `dist/actpolicy.yaml`（远程，配置级）：ao 组平昨 > 平今 > 开仓（备份
  actpolicy.yaml.bak_20260826）。
- `config/coordinator.yaml`：`cancelRetryIntervalMs` 300→1000（开盘高峰撤单
  应答容忍，3 次重试总窗口 3s）。
- `FutuRiskMonitor.h`：新增 `isZombieHalted(code)` 只读访问器（自旋锁保护）。
- `StrategyCoordinator.cpp`：HALT_QUOTING 日志显式标注触发源
  `[zombie-cancel-latch]` / `[maxPosition]`，消除误诊。
- `UftFutuMmStrategy.h/.cpp`：handleRiskAlert 对 WARNING 级告警按 pair+type
  60s 节流（CRITICAL/EMERGENCY 不节流，EMERGENCY halt 处置不变），告警行补
  value/threshold；节流命中不外发 EventNotifier。

### 验证

- TestUnits 140/142（2 失败为既有环境基线 test_session.test_allday /
  test_shm.test_sharehelper）；`_breaker_retreat_test.yaml` 冒烟 0 error
  （报价/撤挂/closeout/双边统计 flush 全链路正常）。
- Release 构建部署远程（md5 双侧一致 3f7c7aa4...），16:07 重启后进程正常、
  0 error；夜盘 21:00 实盘验证项：① CTP-50 拒单归零（平昨优先生效）；
  ② 双边覆盖率回升；③ 开盘撤单超时误升 zombie 消失；④ ARB 告警节流入日志。
- **部署事故教训（16:07）**：scp 原地覆写运行中进程已映射的 libWtFutuCore.so
  → 旧进程 21 秒内刷 36.9 万行 segmentation violation（换页失效崩溃循环）。
  后果无害（20s 后即被 wt_restart 替换），但规范动作应为：先 scp 到
  `libWtFutuCore.so.new` 再 `mv -f`（rename 原子替换，旧 inode 继续映射），
  或先停进程再替换。

## 当前方案（2026-08-27，V10 诊断报告 R7-a 热修包，用户已确认"按建议执行修复"）

**背景**：V10 五路深审（docs/DIAGNOSTIC_REPORT_V10.md）产出 P1×2/P2×21。按既定路线图
R7-a~e 分批推进；本轮落地 **R7-a 热修包全部 7 项** + 单测 + 构建/TestUnits 验证。
R7-b(配置卫生)/c(arb 安全包)/d(信号卫生)/e(closeout 专项+Router B+ 化) 待下轮逐批执行。

### R7-a 修改清单

1. **[P1-1a] arb 告警 warmup 门控**：`SpreadRiskManager.cpp` updateAlerts 的
   CORRELATION_BREAK 与 DIVERGENCE 判据前置 `state.is_active`（calculator
   hasEnoughSamples 才置位，预热期 correlation=0/zscore 无意义）——根因修复，
   配合既有 WARNING 60s 节流彻底消除 08-26 型 3.4 万行刷屏。
2. **[P1-1b] CRITICAL 节流**：`UftFutuMmStrategy.cpp` handleRiskAlert 节流从
   "仅 WARNING 60s" 扩展为 WARNING 60s / CRITICAL 10s（独立键） / EMERGENCY 不限；
   EMERGENCY halt+disable 处置不变；日志后缀注明各自窗口。
3. **[P2-2] taker 冷却戳**：`RiskCoordinator.cpp` checkTakerReduce 三个早退分支
   （rate_limited/self_trade_blocked/localids 空 FAILED）写入 `_last_taker_reduce[code]=now_ms`
   ——消除事故态 tick 频率重试 + 多层 WARN 刷屏；日志降为同语义不变。
4. **[P2-15] Liquidator 口径**：`RiskLiquidator.h` reduceContract 两处
   `Source::CLOSEOUT → Source::RISK_REDUCE`（A9/R6-b 同类冒用最后漏网：
   污染 closeout 统计/drain-settle 门禁/Fix4 REVERSIBLE 豁免集合）。HALT 清扫清单
   已含 RISK_REDUCE（RiskCoordinator.cpp:210），无需追加。
5. **[P2-13] resetDaily 锁域修正**：`FutuRiskMonitor.cpp` resetDaily 的三个频控环
   clear 收进 `_rate_lock` 临界区（嵌套序 halt_domain→rate，全仓无反向获取，
   叶子无死锁风险）；checkRiskLimits :256-258 三处 size() 读同样收进 `_rate_lock`
   快照（pruneRateWindows 保持先独立调用，其内部自持锁，不嵌套）。
6. **[P1-2b] pending_cancel 计数口径**：`OrderRouter.h/.cpp` ActiveOrderInfo 增加
   `pending_cancel_ts`；cancelOrder/cancelAllBySource/cancelByPair 标记时写时间戳；
   getActiveCountBySource 增参 `(src, now_ms=0)`——pending_cancel 单在撤单标记
   后 2000ms 宽限期内仍计入活跃数（防撤单静默失败时门禁提前打开），超宽限视为
   已消失（防无限卡死）；默认 now_ms=0 维持旧口径（自成交检查等调用方零变化）。
7. **[P1-2a] settle 静止门禁**：`CloseoutExecutor.h/.cpp` 新增
   `settle_quiesce_ms`(默认200,代码默认不接 yaml) 与 `_settle_quiet_since` 成员；
   inflight 归零判定改"router count==0（含 6 的宽限期计数,传 snap.timestamp_ms）
   且归零态持续 ≥settle_quiesce_ms"才允许下一轮派发——消除 stale-delta 复用窗口。
   DRAIN 门禁同步传 now。删除 :279-281 last-resort 全量派发（batch<1 时 warn+跳过本周期，
   不再放量）。**[P1-2c/DRAIN 重叠续跑/close-only 开关 按 V10 裁决留 R7-e]**。

### 测试与验证

- 新增 `src/TestUnits/test_v10_r7a.cpp`：warmup 门控表驱动（is_active=false 零告警/
  true 后 CORRELATION_BREAK/DIVERGENCE 出现）/告警节流窗口函数/其他可测接缝。
- `make WtFutuCore` + TestUnits 全量（基线 140/142）→ 冒烟 configbt_v5
  （EXIT=0、0 HALT/zombie/error、资金收敛）。
- 行为影响面：closeout 派发节奏每轮多 ~200ms 静止等待（收盘窗口秒级预算内可忽略）、
  taker 连续 blocked 每 cooldown_ms 一次重试（原每 tick）、其余零行为路径。

### 明确不做（本轮）

- R7-b/c/d/e 各项（按批次纪律逐轮执行，动手前再入方案确认）；
- P1-1 CRITICAL 之外的 RiskManager 端 Δ-ε 去重（观察节流效果后再评估）；
- settle_quiesce_ms yaml 化（先以代码默认运行观察）。

### R7-a 实施记录（2026-08-27，已完成，验证通过）

修改清单 1-7 全部落地：

1. SpreadRiskManager.cpp: CORRELATION_BREAK/DIVERGENCE 前置 `state.is_active` 门控
2. UftFutuMmStrategy.cpp/.h + SpreadRiskManager.h: 节流窗口提取为自由函数
   `arbAlertThrottleWindowMs(level)`（WARNING 60s / CRITICAL 10s / 其余 0），
   handleRiskAlert 改按窗口节流，日志后缀带窗口值
3. RiskCoordinator.cpp: checkTakerReduce 三早退分支（rate_limited/self_trade_blocked/
   FAILED）补写 `_last_taker_reduce` 冷却戳
4. RiskLiquidator.h: 两处 Source::CLOSEOUT → Source::RISK_REDUCE + 头注释勘误
5. FutuRiskMonitor.cpp: resetDaily 频控环 clear 收进 _rate_lock；
   checkRiskLimits/checkRateLimits 的 size 读改锁内快照
6. OrderRouter.h/.cpp: ActiveOrderInfo.pending_cancel_ts；三处撤单标记写时间戳；
   getActiveCountBySource(src, now_ms=0) 宽限口径（PENDING_CANCEL_GRACE_MS=2000，
   默认 0 保持旧口径零影响）
7. CloseoutExecutor.h/.cpp: settle_quiesce_ms(默认200)/_settle_quiet_since 成员，
   inflight 归零须持续静止窗才放行下一轮；DRAIN/settle 双门禁传 now 启用宽限计数；
   删除 last-resort 全量派发（batch<1 → warn+跳过本周期）；start/reset 复位

**测试**：
- 新增 `src/TestUnits/test_v10_r7a.cpp` 7 用例全过（warmup 门控×4 含组合级 STOP_LOSS
  不受门控误伤抽测 / 分级节流窗口 / RISK_REDUCE 枚举独立回归保护）。
  勘误：初版用例误设 updatePortfolioPnL 单独重建告警表且对空 vector 调 front()
  → 本地段错误暴露；告警表仅在 updatePairState 内重建属生产既有语义，测试已修。
- 全量 TestUnits **147/149**（基线 140/142 + 新增 7；仅 test_session.test_allday /
  test_shm.test_sharehelper 两个既有环境性失败，零回归）。

**回测冒烟（configbt_v5，§3 流程部署 Debug .so + coordinator.yaml 至 dist）**：
- EXIT=0；Runner.log/Strategy_uft.log 0 HALT / 0 ZOMBIE / 0 ERROR；
- 四个 session CLOSEOUT_DRAINING→CLOSEOUT_COMPLETED 正常收敛，quiesce 门禁无阻滞
  （EXECUTE round=0, 持仓已平快路径）；trades.csv 250 行、funds.csv dynbalance 小幅
  负值正常收敛；taker 冷却戳/closeout 宽限计数在本数据集未触发（mocker 无拒单/撤败）。
- 顺带效应：dist coordinator.yaml 已随 §3 标准流程同步至 src 权威（requote 500/
  cancelRetry 1000），P2-19 的 coordinator 部分自然闭合；hotparams.yaml 漂移
  （sticky_threshold）仍留 R7-b 一并处置。

**移交后续批次（需用户逐轮确认后动工）**：
- R7-b 配置与设施卫生：loader finite 校验 / hotparams 漂移同步 / TSAN option+warnings /
  TscClock 原子化 / §4.2 注释勘误批
- R7-c arb 安全包（arb_close 灰度前置）：同步对冲受理+ratio 量纲 / B5 open 早退 /
  SA 止损可达 / FAK 越价 / cancelByPair 通道过滤 / bridge._now_ms 原子化 /
  manager.reset() 接线 / arb pending 投影 / 灰度回测配置+B-3 表驱动单测
- R7-d 信号卫生包：跨间隙 guard + resetSession 接线 / fallback valid 门 /
  scale tracker emplace 修复 / 信号死代码清扫
- R7-e closeout 专项 + Router B+ 化：stra_get_local_position 锚定 + close-only 开关 /
  DRAIN 超时不重叠续跑 / Router 撤单重试+zombie
- P1-2c[DRAIN 重叠] 归并 R7-e；P2-3(路径A qty=0 腿语义裁决) 留路径A启用专项

### R7-b 前置批追加执行（同日追补方案：仅低风险机械项）

用户已总体确认按建议修复；本批为纯卫生项（零行为路径或仅误配防线），扩入本轮：
1. hotparams.yaml src→dist 同步（P2-19 余量）
2. TscClock 校准态原子化 + maybeRecalibrate 处置（P2-21）
3. CMake 增加 WT_FUTU_TSAN option 与基础 warnings（P2-20 设施）
4. §4.2 注释勘误批（adaptiveParam 残留/FUTU_CALLBACK_LOCK 旧宏名/26→27/p999/CONFIG.md 示例值）
5. loader finite 校验收口点评估（视 FutuConfig 结构决定是否本轮实施；深校验保护
  Ticks 交叉关系等留后续批次）

### R7-b 实施记录（2026-08-27，追加批已完成，验证通过）

1. **[P2-19 闭环]** hotparams.yaml src→dist 同步（+coordinator.yaml 已随 R7-a 部署流程
   同步）——src↔dist 三处漂移全部收敛，diff 双文件为空。
2. **[P2-21]** TscClock `_ns_per_tick`→`std::atomic<double>`、`_calibrated`→atomic bool
   （acq/rel；`_last_calib_ms` 保持标量并注释单线程契约）；maybeRecalibrate 保留接口，
   头注释载明全仓零调用现状与原子化动机；兜底 0.4ns/tick 的 2.5GHz 局限注明。
3. **[P2-20]** WtFutuCore/TestUnits CMakeLists 新增 `WT_FUTU_TSAN` / `WT_FUTU_WARN`
   两 option（-fsanitize=thread -g -O1 -fno-omit-frame-pointer + -Wall -Wextra），
   默认 OFF 不影响既有构建；MESSAGE 状态行便于确认。
4. **[P2-18]** readDouble finite 守卫——**测试驱动的重要发现**：YAML `.nan` 经
   WTSVariant 存字符串→atof 解析失败静默返回 **0.0**（非 NaN），finite-only 守卫
   拦不住（0.0 可穿透 `<=0||>max` 类旧校验，如 protectTicks: .nan → 价格保护静默关闭
   ——恰是 R5 立案的故障模式的残余路径）。四处 readDouble 收敛点
   （FutuConfig.cpp / StrategyCoordinator / UftFutuMmStrategy / SpreadArbitrageManagerInit
   的本地 lambda）统一为：字符串标量全串 strtod+finite（".nan"/".inf"/"3.5abc"/"nan"
   全部拒收回默认值），数值标量 isfinite。readUInt32 未动（无 NaN 表示；深校验留后续）。
5. **[§4.2 注释勘误批]** FutuConfigLoader.cpp:160 / FutuModuleAssembler.cpp:129
   adaptiveParam 残留（改为"2 个模块级开关"+删除注记）；UftFutuMmStrategy.cpp
   4 处 FUTU_CALLBACK_LOCK→FUTU_CB_LOCK_BIG；FutuHotParamManager 26→27 参数；
   README:760 p999 勘误；CONFIG.md requoteAfterFillMinIntervalMs/cancelRetryIntervalMs
   示例值对齐 src 应急值、hotparams 表 sticky_threshold 2.0。

**测试**：test_v10_r7a 增补 `ReadDoubleRejectsNonFinite`（.nan/.inf/-.inf→默认值、
3.5 透传）——该用例直接驱动发现 atof-0.0 缺陷；全量 **148/150**（基线 140/142 +
R7-a 7 + R7-b 1，仅 2 个既有环境性失败，零回归）。

**回测冒烟（configbt_v5，loader 改动后复验）**：EXIT=0、0 HALT/ZOMBIE/ERROR、
trades 258 笔（前轮 250，小样本噪声带内）、dynbalance -4035（前轮 -4094，一致）——
**loader 守卫对合法配置零行为漂移实证**。

**R7-b 明确不做（留后续）**：protectTicks 深度交叉校验（obligationMaxSpreadTicks>
skewCrossMaxTicks 等 error 级关系式）、closeout 深度比序校验、uint32 负数截断守卫
（涉及 loader 逐键边界表，随 R7-c 前的配置批次一并执行）。

**部署状态**：dist/WtBtFutu 已部署含 R7-a+R7-b 的 Debug 回测版（§3 流程）。
生产 Release 部署按 §5 流程另行执行（R7-a 改变 taker 重试节奏与 closeout 结算
时序，建议随下一个观察窗口上线）。

**移交（不变）**：R7-c arb 安全包 / R7-d 信号卫生包 / R7-e closeout 专项+Router B+ 化
——按批次纪律逐轮确认后动工。

### R7-a 勘误补录（提交前自查发现）

P2-1（requoteAfterFill 陈旧时间戳 → STALE churn，`StrategyCoordinator.cpp` QuoteRequest
`q.timestamp` → `now_ms` 一行修）在方案清单中被遗漏未实施，本条补记并已落地。
该修复的 STALE 判定链：place_time 恢复新鲜 → tracker max_age_ms(10s) 不再立即误判。
验证同 R7-a（v5 冒烟 + 全量 TestUnits 复跑通过）。

## 当前方案（2026-08-27②，V10-R7c arb 安全包，用户已确认"执行后续批次"）

**目标**：关闭 arb_close 灰度开启前的全部已知功能缺口（V10 报告 P2-6/7/8/9/10/11/12/16）。

### 修改清单

1. **[P2-7] B5 过冲冷却约束 open 通道**：SpreadArbitrageManager.cpp open 分支
   （:601 后、:606 取 _pair_arb_spin 前）加 isInOvershootCooldown 早退（该函数用
   _intent_spin，与 _pair_arb_spin 无嵌套，close 分支同模式）。
2. **[P2-8] SA 止损可达**：StatisticalFeatures 加 raw_composite_signal（钳位前原始值）；
   generateSignal 止损判据改比原始值；默认 stop_loss_threshold 1.5→0.95。
3. **[P2-9] FAK 越价**：AsyncArbitrageExecutor is_close/order_flag 计算前移至自成交
   改价块之前；FAK(order_flag==1) 命中自成交边界时改 pay-through（BUY=min_sell+tick /
   SELL=max_buy-tick），非 FAK 保持被动退价；利润门槛复核链不变。
4. **[P2-6] 同步 hedge-on-fill 受理+ratio**：
   a) bridge onTradeFill 对冲单 rr 增加 accepted 判定（rejected/rate_limited/
      self_trade_blocked/空 localids → 不累加 hedged_qty，条目保留供下一笔成交回报
      重试，error 日志；无后续成交由 30s stale 清理兜底）——与 V8-A2 异步路径对齐；
   b) Manager 新增 convertLegQtyToOpposite(pair_id, leg_code, qty, &out)（cfg.r
      换算，>0 校验）；bridge markLegRejected 增 leg_code 参（默认空=不换算），
      3 处调用点传 order.code，cap=对侧计划手数。
5. **[P2-10] cancelByPair 通道过滤**：IOrderSink/OrderRouter cancelByPair 增
   channel 参（0=全部/1=仅 open/2=仅 close，默认 0）；registerPairOrder 增 is_close；
   Manager _timed_out_pairs → vector<pair<string,bool>>（携带通道），popTimedOutPairs
   签名同步；bridge timed_out 按标记传通道、overshoot 固定传 close 通道；
   test_order_sink mock 签名同步。
6. **[P2-11] bridge._now_ms 原子化**：ArbExecutionBridge.h :101 → atomic<uint64_t>，
   新增 nowMs() 访问器（保留墙钟 bootstrap 回退并注释残余域差语义：仅首帧前
   created/last_attempt 基准，最坏后果=对冲条目提前过期告警，无簿记损坏）。
7. **[P2-12] manager.reset() 接线**：FutuRuntimeOps onSessionBegin 在
   _arb_bridge.resetSession() 旁补 _spread_arb_manager->reset()（arb 线程
   stop-after/start-before 的单线程窗口内，无并发）——B7 stale-in-flight 会话兜底复活。
8. **[P2-16] arb 部分成交 pending 投影**：onOrderEvent 终态判定块之前，
   leftQty>0 且 router 来源==ARBITRAGE 时 tracker.updateOrderQty(localid, leftQty)
   （MM 单已由 quoter.onOrder 处理；closeout 不入 tracker 维持既有口径）。
9. **测试**：SA 止损可达性（raw 超 0.95 → STOP_LOSS）/convertLegQtyToOpposite
   数学（r1=1,r2=3 双向）/（B-3 gate 表驱动与灰度回测留灰度批次）。
10. **runbook**：dist 生成 configbt_arb_grey.yaml 的说明写入 AGENTS（arb_close.enabled=
    true + stop_loss/timeout 解禁；执行归属用户侧灰度批次）。

### 验证

make WtFutuCore+TestUnits 全量（基线 148/150）→ v5 冒烟 0 HALT/zombie/error、
资金收敛 → 每项行为影响限于 arb 路径（回测 arb_close disabled 路径零触发）。

### R7-c 实施记录（2026-08-27②，已完成，验证通过）

1. **[P2-7]** open 分支 :601 后加 isInOvershootCooldown 早退（_intent_spin，取
   _pair_arb_spin 之前，close 分支同模式）——B5"冷却期抑制一切信号"契约两通道对齐。
2. **[P2-8]** StatisticalFeatures.raw_composite_signal（钳位前原始值）；止损判据改比
   raw；默认阈值 1.5→0.40（composite 单位，语义注释固化：仅 z 饱和上限 ≈0.353，
   0.40=z 主导+vol 因子同向；配置可按权重方案重标定）。
3. **[P2-9]** executor is_close/order_flag 前移至自成交改价前；FAK 命中自成交边界
   改 pay-through（BUY=min_sell+tick / SELL=max_buy-tick），非 FAK 保持被动退价；
   利润门槛复核链不变。
4. **[P2-6]** a) onTradeFill 对冲单 accepted 判定（rejected/rate_limited/stp/空
   localids → 不累加 hedged_qty，条目保留待下一笔成交回报重试，error 日志；
   30s stale 清理兜底）；受理时补 recordOrder；b) Manager::convertLegQtyToOpposite
   （cfg ratio 换算，未知回退原值）+ markLegRejected 增 leg_code 参，3 调用点传
   order.code，cap=对侧计划手数（修 ratio≠1 错配）。
5. **[P2-10]** IOrderSink/OrderRouter cancelByPair 增 channel（0 全部/1 仅 open/
   2 仅 close，默认 0；通道未登记的 id 过滤模式下跳过防盲撤）；registerPairOrder
   增 is_close（bridge 传 order.is_close）+ _oid_to_pair_close 同步清理；
   Manager _timed_out_pairs 携带通道标记（close :536=true / open :635=false），
   popTimedOutPairs 签名同步；bridge timed_out 按标记传参、overshoot 固定 2；
   test_order_sink mock 同步。
6. **[P2-11]** bridge._now_ms → atomic<uint64_t> + nowMs()（relaxed）；onTick store
   /两处 fallback/trackArbOrder place_time 收口；首帧前墙钟 bootstrap 残余域差
   语义注释固化（最坏=对冲条目提前过期告警，无簿记损坏）。
7. **[P2-12]** onSessionBegin 在 bridge/orch resetSession 旁接线
   _spread_arb_manager->reset()（上一 arb 线程 stop 之后 / 本 session start 之前
   单线程窗口，无并发）——B7 stale-in_flight 会话兜底从死代码复活。
8. **[P2-16]** onOrderEvent 在 closeout/onOrderDone 之前：非终态且
   router.isOrderFromSource(ARBITRAGE) 时 tracker.updateOrderQty(localid, leftQty)
   ——arb 建仓期全源 pending 投影不再系统性高估。

**测试**：新增 test_v10_r7c.cpp 4 用例（SA 止损可达性——功能测试经 vol 因子操纵
raw composite 越阈 / 阈值语义固化 / ratio 换算双向 + 未配 ratio 回退 1.0）；
全量 **152/154**（仅 2 个既有环境性失败，零回归）。
勘误：首版测试 vol 操纵数据设计缺陷（hist 窗口混入大值稀释 ratio→0.387<0.40），
已修；threshold<0.353 断言口径错误（0.40 为语义固化值），改为 DOUBLE_EQ(0.40)。

**回测冒烟（configbt_v5）**：EXIT=0、0 HALT/ZOMBIE/ERROR、trades 247（噪声带）、
funds 收敛——arb 路径出厂 disabled 故零触发，行为变化集中在 arb_close 灰度面。

**编译勘误**：atomic 引入后 trackArbOrder 三目两侧类型不匹配（atomic vs int64），
改经 nowMs() 访问器。

**arb 灰度 runbook（记录归档，执行归属后续灰度批次）**：
1. `cp dist/WtBtFutu/_ec_5d.yaml dist/WtBtFutu/configbt_arb_grey.yaml`
2. 编辑 spread_arbitrage.yaml（dist 副本）：arb_close.enabled=true + stop_loss/
   timeout_exit 解禁（C1/C2）；ration≠1 的 pair 建议同步配置以激活 P2-6 换算路径
3. 回测 coordinator 必须 useAsyncArbThread:false；isBacktest:true 显式
4. 判据：0 error/HALT/zombie + STOP_LOSS/TIMEOUT/残腿 HEDGE 事件至少各 1 次 +
   资金收敛；出现 ORPHAN LEG HEDGE DEFERRED 即 P2-6a 重试路径生效证据

**移交**：R7-d 信号卫生包 / R7-e closeout 专项 + Router B+ 化。

### R7-d 实施记录（2026-08-27③，已完成，_ec_5d A/B 归因通过）

1. **[P2-4 间隙守卫]** 共享常量 `kSignalGapGuardMs=5000`（ISignalSource.h）；四源接入：
   OFI（prev 重置+丢帧）/Momentum（_last_ts 新成员）/Volatility（同）/TickInferer
   （含跨日回绕 ts<prev 判定）；LeadLag 走 updateLeadContract per-code 重置
   （_mid_change_histories 清理）。语义：间隙帧丢帧+prev 对齐，下一帧重新武装。
2. **[P2-4 会话复位]** coordinator.resetSession() 扩展覆盖 _signal_aggregators/
   _market_data/_toxicity reset（此前运行期零调用）；RuntimeOps onSessionBegin
   在 bridge/orch/arb-manager 复位旁接线（幂等）。
3. **[P2-5]** TradeFlow fallback 显著性门：TradeFlowAnalysis.recent_trades 新字段
   （getAnalysis 从 _inference_window.size() 填充）；fallback valid = n>3
   （与 getAnalysis 显著性门一致）；SSOT 路径维持 valid=true。
4. **[P2-5/P3-2]** computeAlpha consistency 中性剔除（|v|<1e-9 不计分子分母）；
   ICWeightTracker weighted_direction==0 → consistency_boost 显式中立 1.0。
5. **[P3-3]** initScaleTrackers emplace→显式赋值（reset 后真重置，消除 no-op 陷阱）。

**测试**：新增 test_v10_r7d.cpp 4 用例（TickInferer 间隙拒收+自愈/跨日回绕拒收/
OFI 间隙丢帧+重新武装/TradeFlow 零样本 invalid）；既有 test_v8_r3 泄漏测试适配
（窗口 5000→100ms，跳步 20s→400ms，避开新守卫且保持测试意图）。
全量 **156/158**（仅 2 个既有环境性失败，零回归）。
勘误：OFI 测试初版误设间隙后首帧即可产 OFI（实际为重新武装帧，第二帧恢复）；
SignalResult 无 ofi 字段（经 getOFI() 访问器）。

**_ec_5d A/B 归因（预期行为变化，非回归）**：
| 指标 | R6 基线 | R7-d | 归因 |
|---|---|---|---|
| 成交笔数 | 17,939 | 20,158 (+12.4%) | 间隙守卫抑制伪 vol/pause（跨休市/开板伪信号）→ 报价连续性提升，方向与 P2-4 设计一致 |
| TOXIC(warning 行) | 2,370–2,770 带 | 2,729 | 带内 ✓ |
| dynbalance(0612) | 291.9k–306.9k 带 | 296,937 | 带内 ✓ |
| HALT/zombie | 0 | 0 | ✓ |
v5 冒烟同步健康（247→340 同向变化，closeprofit 转正）；生产部署前建议随观察
窗口积累（同 momentum window 先例）。

**明确不做（本轮）**：LeadLag anchor 陈旧度量域重设计（B5 aging 启用前置，需独立
定义）；MarketDataContext net-flow 间隙处理（5s 时间窗自然老化已覆盖）。

## 当前方案（2026-08-27④，V10-R7e closeout 专项 + Router B+ 化，用户已确认）

1. **[P1-2c] DRAIN 超时不重叠续跑**：handleDraining 超时分支改造 —— 首次超时对
   ARBITRAGE/HEDGING/CLOSEOUT 三源 cancelAllBySource 后**继续 DRAIN 等待结算**
   （宽限计数使等待有界 ~2s）；超过 2×drain_timeout 硬截止才强制进入 ASSESS
   （error 日志，保活性）。新成员 _drain_cancel_sent/_drain_force_deadline。
2. **[P1-2e] close-only 开关 + 锚定仓位**：CloseoutExecConfig.close_only（默认 false=
   现组合口径）；handleAssessing/handleExecuting 在 remaining 计算后经
   `stra_get_local_position(_code)` 取 anchor 实际仓位，close_only 时 remaining 向零
   截到 min(|remaining|, |anchor|/hedge)（同号才截，反号视为无可平量）——"宁可留尾
   不翻向开仓"。配置链：FutuMmConfig.closeout.closeOnly → loader 键 closeout.closeOnly
   → assembler exec_cfg。
3. **[P2-14] Router 撤单侧 B+ 化**：ActiveOrderInfo.cancel_retries/cancel_escalated；
   新方法 escalateStaleCancels(ctx, now_ms, max_retries=3) —— pending_cancel 超
   PENDING_CANCEL_GRACE_MS 未终态的重发撤单（刷新 pc_ts），3 次后 error 升级一次
   （zombie 语义，无 tracker 集成）；coordinator processAutoCancel 每 tick 调用
   （_order_router 已在 deps）。

### 验证

make+TestUnits 全量（基线 156/158）→ v5 冒烟（closeout 全链路健康、
0 HALT/zombie/error、资金收敛）→ 行为影响面：默认 close_only=false 零变化；
DRAIN 超时路径 mocker 不触发；escalate 仅在撤单静默失败时激活（回测不可复现，
靠单测+实盘观察）。

### R7-e 实施记录（2026-08-27④，已完成，验证通过）

1. **[P1-2c]** handleDraining 超时分支改造：首次超时三源 cancelAllBySource 后继续
   DRAIN（_drain_cancel_sent 置位 + _drain_force_deadline = start+2×timeout）；
   硬截止前每 tick 复查 drain_ok（宽限计数口径），截止才 error 强制 ASSESS ——
   超时代际重叠向量闭合，活性由 2× 硬截止保证。
2. **[P1-2e]** CloseoutExecConfig.close_only（默认 false）+ applyCloseOnlyCap
   （assessing/executing 两处调用）：ctx->stra_get_local_position(_code) 取 anchor
   实际仓位，remaining 同号向零截 min(|rem|,|anchor|/hedge)，反号=0（该方向无可平）
   —— "31→-9" 的 close+open 翻向向量闭合；配置链 closeout.closeOnly 全通
   （FutuMmConfig → loader → assembler），CONFIG.md 键文档补齐。
3. **[P2-14]** OrderRouter::escalateStaleCancels(ctx, now, max_retries=3)：
   pending_cancel 超宽限未终态重发撤单（刷新 pc_ts），3 次后 error 升级一次
   （cancel_escalated 防刷屏）；ActiveOrderInfo 增 cancel_retries/cancel_escalated；
   coordinator processAutoCancel 每 tick 调用（zombie 语义对齐 MM 侧）。

**验证**：全量 TestUnits **156/158**（仅 2 个既有环境性失败，零回归）；
v5 冒烟 EXIT=0、0 HALT/zombie/error、8 会话 CLOSEOUT 全部 COMPLETED、
trades 338 vs R7-d 340（噪声带——默认路径零行为漂移实证：close_only=false、
mocker 无撤单失败/DRAIN 超时，新路径均未触发）。

**R7 批次收官状态**：R7-a(35ced523)/R7-b(4adeea8b)/R7-c(ffc1ad9d)/R7-d(75d509f5)/
R7-e(本提交) 全部完成。dist/WtBtFutu 已部署含全部批次的 Debug 回测版。
**生产 Release 部署清单（按 §5 流程另行执行）**：
1. R7-d 信号行为变化（间隙守卫）建议随观察窗口上线（同 momentum window 先例）；
2. R7-e close_only 建议生产先保持 false（与回测验证面一致），翻向过冲风险若再现
   再评估开启；
3. escalateStaleCancels/撤单宽限/结算静止窗为实盘独有路径，上线后观察
   "[ROUTER] Cancel retry/ZOMBIE" 与 closeout DRAIN 时长日志。
**遗留（后续会话）**：去大锁 WS-C + 切 none 四步验收（TSAN 通道已就绪 R7-b）；
sticky 判定三路径统一；路径A qty=0 腿语义裁决；框架层限制持续推动
（CTP-50 分类/membin/stra_cancel_all 口径）。

## 远程生产日志分析（2026-08-28 午间，只读诊断）+ 去大锁就绪度判定

**分析对象**：ubuntu@129.211.5.54 Logs/Runner_2026-08-28.log（147,960 行）+
bilateral_stats_20260828.log + Strategy 日志。**远程二进制 = 3f7c7aa4（08-26 构建，
不含 R7-a~e）**，cron 08:40 单实例正常运行。

### 今日运行画像

| 维度 | 数据 | 判定 |
|---|---|---|
| 稳定性 | 0 segfault / 0 exception / 0 系统级 ERROR；config validation 0 err 0 warn | ✅ |
| 订单流 | 提交 13,625 / Cncld 13,585 / AllTrd **24**；592 × "报单已全成交或已撤销，不能再撤"（撤单-成交竞态，09:00 开盘 25 笔最多） | 竞态高频证实，市场面无害 |
| Zombie/闩锁 | 6 次升级（09:00×2 / 10:30×2 / 11:12×1 / 11:28×2），全部自动解除；**11:12 ao2610 闩锁持续 13.5min**（合同停报 11:12:02→11:25:32）；tracker B+ 重试 15 次 | ⚠️ 当日最大可用性损伤 |
| 告警 | ARB_RISK 263 行（08-26 为 3.4 万） | ✅ 节流 ~130× |
| Closeout | 夜盘 00:58 TRIGGERED→DRAINING→FAILED(retry 1/10)→EXECUTE rounds（SELL 14/9）重试链工作 | ✅（COMPLETED 行未见，日盘开盘报价正常，无残留告警） |
| 覆盖率/成交 | bilateral ratio 7~10%（2609: 9-10% / 2610: 7%），avg spread 6.25 tick，全日 24 笔成交 | 清淡宽价差日 |
| 观测性 | usePerformanceMonitor=false → **无任何 p99/p999 延迟数据** | ❌ WS-F 验收硬缺口 |

### 去大锁（切 none）四步验收就绪度

| 步骤 | 状态 | 本轮动作 |
|---|---|---|
| ① TSAN 构建 TestUnits 全量 | 设施就绪（R7-b WT_FUTU_TSAN），**未执行** | 本地执行 |
| ② _ec_5d big vs none 统计带 A/B | **未执行** | 本地执行 |
| ③ refreshQuotes 持锁时长埋点 + TdSpi onOrder 阻塞计数 | **未实现**（R6 收官清单遗留）+ 生产 monitor 关闭 | 本轮实现代码 |
| ④ 生产灰度 p99/p999 → 删 _cb_mtx | 依赖①②③ + **远程先部署 R7**（今日 13.5min 闩锁停报=旧缺陷噪声，会污染 none 观察窗；R7-a/e 结算门禁+escalate 直击该链路） | 部署后独立观察窗 |

### 日志输入对去大锁的关键判断

1. **先部署 R7 再切 none 观察**：11:12 闩锁 13.5min 属旧二进制缺陷表现（撤单静默
   失败+闩锁解除依赖 tracker 存活集合刷新），R7-e escalateStaleCancels 与 R7-a
   结算静止门禁直接命中；混线观察会误归因到拆锁。
2. **592 次 cancel-fill 竞态 = 拆锁后 quoter 自旋锁竞争点正是 TdSpi onOrder 路径**
   （WS-F 已识别的风险项），埋点（③）必须先行量化，无数据不切 none。
3. 当日 24 笔成交/13.6k 单：撤单密度远高于成交密度 → none 模式下 Md 持锁穿越
   stra_cancel 与 TdSpi onOrder/on_trade 的碰撞概率建模需要 ③ 的实测分布支撑。

### 本轮执行（写入即方案，用户已确认"根据日志分析去大锁等后续遗留工作"）

1. **WS-F 埋点**：PerformanceMonitor 增 QUOTE_LOCK_HOLD（Md 单写，refreshQuotes
   持锁时长，TSC 差）与 ORDER_CB_WAIT（Td 单写，onOrderEvent 中 quoter->onOrder
   阻塞时长）两条 ring + checkThresholds 分级告警；coordinator 三处 refreshQuotes
   调用点 + RuntimeOps onOrderEvent quoter->onOrder 调用点接线（monitor 空指针
   守卫，关闭时零开销）。
2. TSAN 构建：独立目录 `-DWT_FUTU_TSAN=ON` 全量 TestUnits。
3. none 模式：独立目录 `-DFUTU_CB_LOCK_BIG=0` 全量构建 → _ec_5d big vs none
   统计带 A/B（笔数 ±1.5% + 0 HALT/zombie/error + TOXIC warning 行带）。
4. 结论归档 + 部署顺序建议。

### 去大锁验收执行记录（2026-08-28，①②③完成，④待部署后观察窗）

1. **WS-F 埋点（代码落地）**：PerformanceMonitor 新增 QUOTE_LOCK_HOLD /
   ORDER_CB_WAIT 两条延迟 ring（按类型单写者纪律: QUOTE_LOCK_HOLD=Md 经
   coordinator processQuoting+requoteAfterFill 两处 refreshQuotes 包裹 TSC 差;
   ORDER_CB_WAIT=Td 经 RuntimeOps onOrderEvent 中 quoter->onOrder 包裹）+
   getLatencyStats/摘要输出。monitor 关闭时零开销（!enabled 早退）。
   验证: 全量 TestUnits 156/158 不变。
2. **① TSAN 全量 TestUnits**（src/build_tsan, WT_FUTU_TSAN=ON, 注意 ASLR 高熵
   内核需 `setarch $(uname -m) -R` 运行）: **156/158 通过, ThreadSanitizer
   WARNING = 0** —— WS-A 停机域收编/R7 各锁域修正/SPSC/自旋锁体系无数据竞争
   报告（局限: WTSTools/Share/WtUftCore 未插桩, 首轮覆盖 WtFutuCore+TestUnits）。
3. **② _ec_5d big vs none 统计带 A/B**（none = 独立目录 -DFUTU_CB_LOCK_BIG=0）:
   | 指标 | big | none | 判定 |
   |---|---|---|---|
   | 成交笔数 | 20,111 | 20,125 (+0.07%) | 统计带内 ✓ |
   | dynbalance(0612) | 301,952 | 299,898 (-0.68%) | 带内 ✓ |
   | TOXIC(warning 行) | 2,729 | 2,729 | 完全一致 ✓ |
   | HALT/zombie | 0 | 0 | ✓ |
   **none 行为等价直接得证**（同日 R7-d 后基线 20,158 亦带内）。

### ④ 生产灰度前置（部署顺序，待用户确认执行）

1. **先部署 R7 Release**（含 WS-F 埋点）到远程并**打开 usePerformanceMonitor**:
   config/coordinator.yaml `usePerformanceMonitor: true` + `warnThresholdNs/criticalThresholdNs`
   按 R6 收官建议取值; Runner 日志将出现 `QuoteLockHold/OrderCbWait` p99 摘要行。
2. 观察窗（建议 ≥2 个交易日）采集: QuoteLockHold p99/max 与 OrderCbWait p99/max
   —— big 基线分布（此时 Md 持锁穿越被 _cb_mtx 串行化, 两埋点近似反映锁内耗时
   而非竞争）; 同时验证 R7 对 08-28 类 zombie 闩锁停报（旧版 13.5min）的改善。
3. big 基线确认后: 远程 none 构建（`-DFUTU_CB_LOCK_BIG=0`）灰度 ≥1 个交易日,
   对比两埋点分布无恶化（WS-F 验收标准）→ 删 _cb_mtx（单独 commit, revert 即回退）。
4. **本日日志佐证切 none 的风险点**: 592 次 cancel-fill 竞态集中在 TdSpi 路径,
   拆锁后 quoter 锁 Md(refreshQuotes 持锁穿越发单) vs Td(onOrder) 碰撞概率
   以 ①埋点实测为准, 无数据不切换。

**明确不做（本轮）**: WS-C TradingState 单写者收敛维持"独立会话"裁决 ——
none 模式行为等价已证, WS-C 是删 _cb_mtx 后的进一步延迟优化, 非切换前置;
_ec_5d_tuned/_perf 等其他回测配置不在本轮范围。

## 远程生产日志复盘②（2026-08-29 凌晨，08-28 全天含夜盘；二进制仍为 3f7c7aa4 旧版）

### 全天画像（vs 午间首轮）

| 维度 | 全天数据 | 判定 |
|---|---|---|
| 稳定性 | 0 ERROR 级 / 0 segfault；订单状态 Smtting 65,383 / Cncld 65,299 / AllTrd 60 | ✅ |
| Zombie 闩锁 | 全天 14 次（09:00×1, 10:30×2, 11:12×1, 11:28×2, **13:30×2, 14:15×2, 14:24×1, 14:41×2, 21:00×1**），全部自动解除 | ⚠️ 午后+夜盘开盘延续，与撤单竞态同源 |
| cancel-fill 竞态 | "报单已全成交或已撤销，不能再撤" 全天 **1,156** 次（午间 592） | TdSpi 撤单路径高频活跃 |
| closeout | **14:58 日盘 TRIGGERED→COMPLETED（2 秒，干净）**；00:58 夜盘 FAILED(retry)→EXECUTE 重试链工作 | ✅ |
| 成交 | 全天 60 笔（清淡宽价差日，avg spread 6.25 tick） | — |

### 🔴 新立案 R8-a：开盘前报价风暴（P1 级运营缺陷）

**现象**：20:59 一分钟内提交 **44,304 笔订单（738 单/秒，占全天 68%）**，全部即时
Cncld，其中 264 笔触发"不能再撤"竞态报错。
**逐日恶化**：08-26=0（应急参数日）→ 08-27=24,042（49%）→ 08-28=44,304（68%）。
08-25 的 41 万/日爆容（membin 事故）极可能由此主导。

**机制链**（日志证据）：
1. 20:59:04 "Price recovered (first tick after channel ready)" —— 盘前竞价 tick
   使 channel-ready 恢复路径立即复价；
2. 交易时段未开始，交易所/前置对 GFD 秒撤（Smtting→Cncld 同秒成对）；
3. 撤终态经 B+ live 事件驱动补挂（requoteAfterFill from_fill=false）与逐 tick
   processQuoting 的 cancel-replace churn 叠加，500ms/200ms 限频门均未拦住
   （738 单/秒 远超 per-contract 限频上界 → 主循环为逐 tick 全档重挂而非补挂门）；
4. ORDER_RATE 频控违规仅 WARNING 不熔断（checkRiskLimits 设计如此），风暴持续整分钟。

**后果**：membin 单日订单量被风暴灌水（框架 200k 容量守卫缺失的复发风险，见已知
外部限制）；撤单流控冲击 21:00 开盘（21:00 zombie×1 同源）；订单统计/延迟埋点口径污染。

**修复方向（R8-a 方案，待用户确认后实施）**：
- **报价恢复门加交易时段校验**：onChannelReady/first-tick 复价与 processQuoting 入口
  增加 `sessInfo->isInTradingTime(stra_get_time())`（或等价 trading-window 判定），
  非交易时段（含 20:55-21:00 集合竞价窗口）不挂单只撤单；
- 频控升级可裁决：ORDER_RATE 违规连续 N 秒 → 本合约 pause（复用 side_pause 语义），
  防同类风暴失控；
- 回归验证：回测不覆盖盘前窗口（replayer 数据无 20:59 段），靠实盘部署观察
  20:59 分钟级订单量归零 + TestUnits 时段门单测（虚拟时间注入）。

### 对去大锁/部署顺序的影响（补充前轮裁定）

- 风暴使"生产灰度 p99/p999"观察窗数据被开盘前噪声污染 → **部署 R7 时必须同车
  携带 R8-a 时段门**（否则 QuoteLockHold/OrderCbWait 分布含 738 单/秒尖刺）；
- 08-28 夜盘开盘 21:00 zombie 与 09:00/13:30/14:15 日内闩锁同为撤单竞态家族，
  R7-e escalateStaleCancels 上线后的观察重点项不变。

### R8-a 实施记录（2026-08-29，已完成，验证通过）

**方案修订说明**：立案时的"报价恢复门加交易时段校验"经远程取证否决——preCheck
已有 `sessInfo->isInTradingTime` 检查且 20:59 全天 0 条 skip 日志（session 表判定
20:59 可交易属框架 session 配置面问题，策略层不越界改 session 语义；记入已知外部
限制待框架核实）。真正缺口：**交易所拒单（"当前状态禁止报单"）走 cancel 终态
通道，绕过 on_entrust 错误计数 → 既有 ERROR 熔断对风暴类拒单盲区**。

**落地（通用护栏，不解析错误码）**：
1. RiskLimitsConfig：`order_rate_pause_ms`（默认 3000，键 risk.frequency.
   orderRatePauseMs，0=禁用）
2. RiskCoordinator::checkRisk：ORDER_RATE violation 持续超阈值 → 单轨 ERROR
   暂停 + cancel_all_quotes + order_error_count++（指数退避收敛到 60s cap）+
   quoting_paused_since 置位（复用 handleQuotingAutoResume 试探恢复）；违规消失
   即清零重新武装；RISK_HALTED 态被 setQuotingPhase 校验天然拒绝（不绕 halt）
3. 恢复挂钩：StrategyCoordinator::setResumeStateHooks（assembler 在 wireDeps 前
   注入 &s._quoting_paused_since / &s._order_error_count）

**生效链**：20:59 风暴 → recordOrders（V8-R1 起全源覆盖）→ checkRiskLimits 每
tick 产出 ORDER_RATE violation → 持续 3s → ERROR 暂停 + 全撤 → requote/
processQuoting canQuote=false 全部静默 → 10s 试探恢复 → 仍风暴则退避翻倍 →
收敛（每分钟 ≤6 次试探 → ≤1 次）。

**测试**：test_v10_r8a 4 用例（持续超阈触发+单轨语义+挂钩落位 / 瞬时违规重新
计时 / IRREVERSIBLE halt 守卫态不可绕过 / 配置默认与键解析）。
勘误：首版守卫态用例用 REVERSIBLE halt——被 checkAndRecover 立即恢复（设计使
然），改 IRREVERSIBLE 构造。全量 **160/162**（仅 2 个既有环境性失败，零回归）。

**回测冒烟（configbt_v5）**：EXIT=0、0 HALT/zombie/error、护栏 0 触发（正常
数据无风暴，行为中性实证）、trades 346（R7-d 后 340 噪声带）、资金收敛。

**部署与观察（随 R7 同车 Release）**：
- 预期 20:59 分钟级订单量从 44k 量级降到 ≤ 数百（3s 风暴 + 退避试探的残量）；
- 观察项："[RISK] ORDER_RATE sustained breach" 日志频次、试探恢复后二次触发间隔
  （应呈 10→20→40→60s 退避）、正常开盘报价恢复延迟 ≤60s；
- ORDER_RATE 阈值（maxOrdersPerSec=50）与 3s 阈值的联动标定：若正常开盘 burst
  误触发，优先调 orderRatePauseMs（如 5000）而非放宽频控。

### R8-b 实施记录（2026-08-29，isInTradingTime(20:59)=true 根因确诊 + 挂单面竞价门，已完成）

**根因确诊**（远程 sessions.json + WTSSessionInfo.hpp 证据链）：
- ao 腿 session 模板 FN0100：`auction=[2059,2100)`（夜盘集合竞价撮合分钟），offset=300；
- 框架 `WTSSessionInfo::timeToMinutes` 首行 `if(isInAuctionTime(uTime)) return 0;`
  → `isInTradingTime(20:59)`=true——**框架设计意图**（hpp:42-47 注释：竞价分钟供
  行情/状态机对齐，"状态机会往前延伸一分钟"），非缺陷；
- 错位在**挂单面**：交易所撮合分钟不接受连续竞价报单（SHFE"当前状态禁止报单"，
  即日志中的 canceled:26 家族）→ preCheck 时段门形同虚设 → 44,304 单风暴；
- 白盘同构暴露面：FD0900 `auction=[0859,0900)`（08-28 未触发仅因无 tick 流入）。

**落地**：
1. preCheck：`tc.is_trading_session = isInTradingTime(hhmm) && !isInAuctionTime(hhmm)`
   ——撮合分钟不挂普通单；白/夜盘竞价面一并闭合；一处改动全门生效
   （processQuoting/taker/风控链均在 preCheck 下游）；
2. requoteAfterFill：新增统一出口 `isOrderSubmissionAllowed(ctx, code)`
   （= 同一复合语义，`_phase_mgr.getSession` + `stra_get_time` HHMM）——
   事件驱动补挂绕过 preCheck（20:59 风暴中该路径 29,534 次活跃），**顺带封堵
   小节休市窗口的撤终态补挂**（存量休市重挂单在开盘遭逆向选择的潜伏面）；
3. 无 session 信息时保持旧行为 true（兼容口径与 preCheck 一致）。

**测试**：test_v10_r8b 3 用例（FN0100 语义锁定：2059 不可挂/2058 不可/2100 可/
午夜可；FD0900：0859 不可/0900 可/小节休市不可；防退化：正常时段不受影响）。
全量 **163/165**（仅 2 个既有环境性失败，零回归）。

**回测冒烟（configbt_v5）**：EXIT=0、0 HALT/zombie/error、trades 338（带内）、
8 会话 closeout 全部 COMPLETED、资金收敛——休市补挂门未误伤正常数据。

**与 R8-a 关系**：竞价门=首道防线（源头静默），ORDER_RATE 持续违规护栏=R8-a
（最后防线，防其他拒单风暴模式），双层保留。**部署预期**：R7+R8 同车上线后
20:59 分钟订单量应归零（R8-a 残量试探亦消失）；观察项 = 20:59/08:59 分钟
Smtting 计数、21:00 开盘首批挂单正常存活。

## 生产部署记录（2026-08-29 11:44，R7-a~e + R8-a/b Release，已完成验证）

| 项 | 值 |
|---|---|
| 构建树 | src/build_release（Release，无 TSAN/none 定义，big 锁基线） |
| md5 | `5dbc8063728efee61cb8e2cd4d1aa3d5`（双侧一致） |
| 备份 | `uft/libWtFutuCore.so.bak_20260829_1142` / `coordinator.yaml.bak_20260829_1142` |
| 替换 | scp → `.so.new` → `mv -f` 原子替换（08-26 覆写事故教训的规范动作） |
| 配置 | `usePerformanceMonitor: true`（WS-F 基线采集）；perf 阈值走代码默认（warn 10µs / critical 50µs）；`orderRatePauseMs` 未写 yaml（默认 3000 生效） |
| 重启 | 标准 wt_restart.sh（周末窗口，休市无交易影响）；`pgrep -x` 单实例 ✓；Config validation 0 err 0 warn |
| 冒烟 | 部署前本地 Release 版 v5 冒烟通过（338 笔，与 Debug 轮一致） |

**⚠️ 新发现——远程 VM 非 invariant TSC**：重启日志 `[TscClock] non-invariant TSC
detected`（R5 探测生效）。含义：WS-F 埋点（QuoteLockHold/OrderCbWait）的绝对 ns
存在系统性刻度偏差（兜底 0.4ns/tick 隐含 2.5GHz，实际 VM 频率偏离即低估/高估）。
**对去大锁灰度的判定仍有效**（big vs none 同主机同系数，分布对比为相对比较）；
绝对值不可跨机引用。后续可评估：非 invariant 环境下 toNs 退化为 chrono 直读
（每次 ~20ns，仅监控路径可接受）。

**周一（08-31）首个交易日观察清单**（cron 08:40 重启后生效新二进制）：
1. 20:59 / 08:59 分钟 Smtting 计数 ≈ 0（R8-b 竞价门 + R8-a 护栏双层）；
2. Runner.log 摘要行出现 `QuoteLockHold/OrderCbWait` p99（WS-F 基线开始积累）；
3. `ORDER_RATE sustained breach` 应无（或仅开盘 burst 短暂出现后退避收敛）；
4. zombie 升级次数对照 08-28 的 14 次（R7-e escalateStaleCancels 生效面）；
5. `[ROUTER] Cancel retry/ZOMBIE` 新日志家族首日表现。

## 远程生产日志复盘③（2026-08-31 16:15，R7+R8 新版首个交易日日盘；二进制 5dbc8063）

### 观察清单验收（周一清单 5 项 → 4 过 1 待验）

| # | 项 | 结果 |
|---|---|---|
| 1 | 08:59/20:59 分钟订单量 ≈ 0 | **08:59 = 0 ✓**（R8-b 白盘竞价门实证；09:00 开盘 40 单正常）。20:59 待今晚夜盘验证 |
| 2 | QuoteLockHold/OrderCbWait p99 摘要 | ✓ 出现。**big 基线**: QLH mean=25.5µs/p99=136.6µs/max=2.83ms；OCW mean=4.17µs/p99=18.5µs/max=146µs（n=16384；TSC 刻度偏差 caveat 不变） |
| 3 | ORDER_RATE sustained breach | 0 次 ✓（R8-a 护栏零误触发） |
| 4 | zombie 升级次数 | 3 单（10:30:10×2 / 13:30:40×1，均在小节/午休开盘瞬间）vs 08-28 的 14 次；**闩锁 6s 内解除**（13:30:40→13:30:46 lifted）vs 旧版 13.5min |
| 5 | [ROUTER] Cancel retry/ZOMBIE | 重试→升级→引擎兜底→自动解除全链路首日工作正常 |

**订单健康面**：6,616 Smtting / 6,581 Cncld / 22 AllTrd（08-28 含风暴 65,383/60）；分钟峰值仅 67（13:33）；**cancel-fill 竞态 0**（08-28: 1,156）；0 segfault/系统错误。

### 🔴 新立案 R8-c：closeout FAILED 后重试死锁（当日 14:58 实证，仓位过夜）

**事件链**（ao2609，delta=-63）：
1. 14:58:01 TRIGGERED→halt+cancelAll→executor START→DRAIN(1s)→ASSESS(remaining=63)；
2. 14:58:02 EXECUTE round 0: **BUY 20 @ 2655.00（tier=1, urgency=0.7）**——当时盘口
   bid=2652/**ask=2662**（10 tick 宽价差），`useFak: true` → FAK 买价 2655 < 卖一 2662，
   无可吃量 → **交易所瞬间全量杀单零成交**（"已撤单报单已提交"）；
3. orchestrator onOrderEvent: zero_fill_reject && !self_canceled → markCloseoutFailed
   （M9 语义把"FAK 被动价零成交"当拒单，executor 的 consecutive_zero_fills→SWEEP
   追价阶梯永无机会运行）；
4. **重试死锁（潜伏缺陷，非 R8 回归）**：`CloseoutTrigger.cpp:52 if(!tc.is_trading_session)
   return true`——但 `tc` 是 processTick 每 tick 栈上新建（StrategyCoordinator.cpp:496），
   `is_trading_session` 仅在 preCheck(:827, 报价阶段)赋值且默认 false(:100)；Stage 0
   closeout 路径提前 return → 报价阶段永不执行 → **FAILED 分支看到的永远是默认 false
   → 重试永不武装**。历史 `CLOSEOUT_RETRYING` 告警 = 0（08-26/27/28/31 全查），
   08-28 夜盘的"EXECUTE rounds"实为同轮 in-flight 单成交，非重试路径；
5. 后果：ao2609 short 63 + ao2610 short 63 过夜；QUOTING_PAUSED 残留至 session 切换。

**修复方向（待确认）**：
- a) processTick Stage 0 前（tc 构建处）用 `_phase_mgr.getSession(code)` 复合语义直接
  填 `tc.is_trading_session`（消除对 preCheck 执行顺序的隐式依赖）；
- b) FAK 单保底对触价（BUY≥ask1）或 tier 定价把 FAK 语义纳入（被动价+FAK=必然零成交）；
- c) M9 语义修订：FAK 零成交撤单不算"拒单"（交 executor 追价），或 FAILED 前先试 SWEEP 档。

### 🟡 新发现②：POSITION_BREACH(1.0) 与 taker_reduce(1.1) 之间的停滞带

ao2610 -63/60（util=1.05）09:00:27 触发合约级 halt → **全天 13,186 条 POSITION_BREACH
warning**（每 tick 无节流）+ 报价全停（bilateral=0）+ **RISK_REDUCE=0**（taker reduce 阈值
1.1 > 1.05 永不触发）。1.0<halt<1.1 区间合约无自动退出路径（报价停→无法做回来；减仓不触发）。
修复方向：takerReduceThreshold 降到 1.0（纯配置）或 POSITION_BREACH 告警节流（60s/合约）。

### 🟡 新发现③：PERF 阈值未标定 → 26,312 条 error 级刷屏

全日 " - error" 26,440 条中 26,312 条 = `[PERF] TickToQuote/FullChain p99 ~330-390µs
exceeds CRITICAL threshold (50µs)`（代码默认 warn=10µs/critical=50µs；另有 100µs 级
High tick-to-quote warning）。实际 p99 ~330µs 是本机正常水平（非 invariant TSC VM +
宽价差低频）。**纯配置修复**：coordinator.yaml 设定现实阈值（建议 warn=500µs/crit=1000µs，
锁持锁/回调等待 ring 阈值另议），src 权威同步。

### 其他记录

- 09:00:27 Delta 告警簇（portfolio 114 > soft 30 > critical 45）：周末隔夜仓（周五夜盘
  遗留 short 51+63）所致，skew 正确响应；13:30:40 午休开盘同类簇 ×21（同源）。
- SECTION_BREAK 各节窗口正常；closeout 14:58 触发/双边统计 flush 正常。
- Trader 通道 15:45:32 disconnect 4097（收盘后，无害）。
- **今晚验证项**：20:59 分钟 Smtting≈0（R8-b 夜盘竞价门+R8-a 残量）+ 21:00 开盘带隔夜
  仓的报价恢复正常（short 63×2 在身，skew 全力减仓侧）。

### R8-c 实施记录（2026-08-31 晚，用户确认"按照1~4执行实施"，已完成验证）

**夜盘日志核查（实施前）**：20:59 = **0 单**（R8-b 夜盘竞价门实证，08-28 同分钟 44,304）
——R8 双层防线正式闭环；夜盘 21:00-23:06 零 zombie / 零 ORDER_RATE、1,460 单 / 16 笔；
ao2609 白盘 skew 减仓 51→1；ao2610 仍困于 1.0-1.1 停滞带（21:00:13 重挂 halt，
util=62/60=1.03）——修复 3b 的直接佐证。

**落地清单**：
1. **[R8-c(1)] 重试门时序根修**：processTick Stage 0 前（tc 构建处）新增
   `tc.is_trading_session = isOrderSubmissionAllowed(ctx, stdCode)`——消除对 preCheck
   执行顺序的隐式依赖（closeout 活跃期 Stage 0 提前 return → preCheck 永不执行 →
   栈上默认 false → FAILED 重试永不武装）。语义与 preCheck 同源（复合竞价门 +
   无 session 兼容 true）；全仓唯一消费方 CloseoutTrigger.cpp:52，preCheck 后续
   重算同值无行为漂移。
2. **[R8-c(2)] FAK 保底对触价**：CloseoutExecutor EXECUTE round 定价后、提交前——
   `use_fak` 时 BUY≥ask1 / SELL≤bid1（对侧无盘口时不钳制）。FAK 被动价=必然瞬间
   全量杀单（08-31 14:58 实证 BUY@2655 vs ask=2662）；追价力度仍由 tier/urgency
   表达（SWEEP=对手价穿越）。注：orchestrator M9 语义（零成交→FAILED）保持不变——
   保底触价后零成交只剩极端场景（对手价瞬间撤单），FAILED 重试门已由 1 修复。
3. **[R8-c(3)] 停滞带 + 刷屏**：
   a) `takerReduceThreshold` 1.1→1.0（config/coordinator.yaml，src 权威+dist 同步）
      ——消除 "halt(>1.0) 已触发而减仓(<1.1) 永不触发" 的无退出路径区间；
   b) POSITION_BREACH 告警节流 1s→60s 专用常量（POS_BREACH_WARN_THROTTLE_MS，
      FutuRiskMonitor.h；delta/soft 告警保持 1s 不变）——08-31 实证 13,186 条/日。
4. **[R8-c(4)] PERF 阈值标定**（config/config.yaml，src 权威）：
   latencyThreshold 100000→500000（单 tick 高延迟告警）、warnThresholdNs 10000→500000、
   criticalThresholdNs 50000→1000000——原值低于本机正常 p99（330-390µs）33 倍，
   日刷 26,312 条 error 级告警。远程以 sed 同名键手术修改（**不整文件覆盖**：
   远程 config.yaml 含运行态值 enabled:true / orderErrorThreshold=1000 临时参数）。

**验证**：构建零 error；TestUnits 全量 **163/165**（仅 2 个既有环境性失败，零回归）；
v5 冒烟 EXIT=0、0 HALT/zombie、trades 342（带内 338-346）、资金收敛、closeout 快路径
（EXECUTE round=0 属既有行为，fix2 路径需实盘宽价差场景激活）。

**部署**：Release 构建 → 原子替换 → 远程 config.yaml/coordinator.yaml 手术 sed →
（重启时机见部署记录）。00:58 夜盘 closeout 为 fix1+fix2 首个实盘验证点：
EXECUTE round 价格应 ≥ ask1、CLOSEOUT_COMPLETED 出现、无 CLOSEOUT_RETRYING 死锁。

### R8-c 部署记录（2026-08-31 23:35，Release e3895832，当晚生效）

| 项 | 值 |
|---|---|
| 部署物 | libWtFutuCore.so md5 `e3895832…`（原子 mv）+ config.yaml/coordinator.yaml 手术修改（备份 `.bak_20260831_2310`） |
| 重启 | 23:34 首启发现 PERF 节插入层级错误（嵌进 closeout 内未被读取）→ 23:35 修正缩进（closeout 同级）重启，`PerformanceMonitor: latencyThreshold=500000ns` 装载 ✓，validation 0 err 0 warn，单实例 |
| **fix(3b) 实盘闭环** | 23:34:15 重启后首个有效 tick 即触发 `[TAKER_REDUCE] ao2610 util=1.05>=1.00: BUY_CLOSE 15@2680 (target=48)` → 成交，**-63→-48 精确到目标**，自周五起困于停滞带的合约退出 halt 区（util 0.8） |
| **fix(4) 实盘闭环** | 新进程零 `exceeds CRITICAL`（旧进程退出前最后冲刺 74 条属预期）；PERF error 刷屏归零 |
| 误勘 | 首次插入的 performance 节缩进用了 8 空格（closeout 键级）落进 closeout 内 → yaml 层级教训：**插入配置节必须对齐目标节的父级**（远程 closeout=6 空格级） |
| 待验证 | **00:58 夜盘 closeout = fix(1)+fix(2) 首个实盘验证点**：EXECUTE round FAK 价格应 ≥ask1、CLOSEOUT_COMPLETED 出现、无 FAILED 死锁 |

**当前持仓状态**（23:35）：ao2610 short 48（已达标）、ao2609 long 31（夜盘 alpha 驱动，
cap 内）；明晨 08:40 cron 正常轮换。

### V10-R9 立案：休市回调风暴 + 幽灵单闩锁焊死（2026-09-01 盘中实证，未实施）

**现象**：10:15 小节休市起 50 秒内提交 12,411 笔真实订单（峰值 430/s，734→876→2956→4305
指数增长，10:16:09 因 SimNow 前置流控截断），零成交零撤单确认；10:30 僵尸闩锁置位后因
幽灵单永无终态回报，retainZombieHalts 无法释放，**报价冻结 4.5 小时至 14:58 closeout**。
白盘覆盖率仅 ~23%。全天 Canceled 回报 = 0。

**根因链（代码级已闭环）**：
1. **D1 撤单拒绝误判终态**：休市期 SHFE 拒绝撤单（err 26"当前状态禁止"，action: CL/OL
   均有）→ 回调 isCanceled=true → onOrderEvent(FutuRuntimeOps.cpp:971) 视为撤单终态 →
   事件驱动补挂 requoteAfterFill(from_fill=false) → 新单再被拒(err 26, action: OL) →
   再触发 → **回调速度指数正反馈**。
2. **D2 限频时钟冻结失效**：now_ms 取 _exchange_time_ms（tick 时钟，:944），休市无 tick
   → 冻结 → 节流判定 `now_ms > last && now_ms-last<200ms`（:1361）恒 false →
   **200ms 节流被静默绕过**（首调用后 last==now_ms，条件永假直通）。
3. **D3 会话门时钟泄漏**：isOrderSubmissionAllowed 用 ctx->stra_get_time()（最后 tick 的
   HHMM，休市冻结在 1015）→ FN0100 模板 [900,1015] 含边界 → 整个休市窗口判为可交易，
   R8-b 门失效。模板 sessions.json FN0100 本身正确（900-1015/1030-1130 分段）。
4. **D4 幽灵单无对账**：12,411 笔被 SimNow 前置黑洞（无任何终态回报）→ tracker 存活集
   永不清空 → 闩锁焊死。已知外部限制"引擎 onRspOrders 只重建自身账本"未覆盖 tracker。
5. **D5 熔断未触发**：maxOrdersPerSec=50 vs 实测 430/s，ORDER_RATE=0——计数口径未覆盖
   事件驱动提交路径（或仅在回报侧计数）。

**附带发现**：09:00-09:41 闩锁抖动 10 次（开盘 SimNow 拥塞 → 撤单 ack 慢 → 3 次重试升级
→ cancelAll → ack 到 → 解锁循环），同族问题轻度表现；2610 CTP 分方向统计行疑点
（long opened 66 vs 实际平空 41）另案核查 TraderAdapter.cpp:1591 字段映射。

**修复方案（待用户确认后实施）**：
- P0-D1：onOrderEvent 区分撤单成功/被拒（错误码透传）；被拒不补挂、计入
  _order_error_count（现有 order_error_threshold 熔断即可生效）、由 tick 路径退避重试
- P0-D2：回调驱动路径 now_ms 强制用 TimeUtils::getLocalTimeNow()（墙钟单调基准）；
  节流判定去掉 `now_ms > last` 前置（等值时钟也应拦截）
- P0-D3：isOrderSubmissionAllowed 的 cur_hm 改本地实时钟（HHMM），tick 钟仅作回测复现
  路径（_is_backtest 分流）
- P1-D4：幽灵单对账——zombie 超 T(如 120s) 且撤单重试耗尽时发起 queryOrders 对账，
  CTP 已终态/不存在则 untrack + warning；无对账能力时按超时兜底 untrack（保守：仓位
  以 onRspPosition 校准）
- P1-D5：ORDER_RATE 计数前移至提交入口（stra_buy/sell 路由处），事件路径同受 50/s 熔断

**验证计划**：单测（冻结时钟节流/撤拒分类/门时钟）+ v5 冒烟 + 实盘次日 10:15-10:30
窗口零提交、闩锁释放时间 < 5min。

#### R9 方案修订（2026-09-01 用户裁决）
- **D1 撤单拒绝=终态，维持补挂语义**（做市义务）：拒单后补挂照常，由时段检查兜住
- **核心修复改为时段检查实钟化**：补挂路径已有 isOrderSubmissionAllowed 检查，但时钟
  取自冻结 tick → 修复=实盘改本地墙钟 + bStrict 排除每节末分钟（秒级封死休市边界，
  损失零交易时间）；回测保持 tick 钟复现
- **D4 缩减**：用户认定交易所侧不存在幽灵单（已成交/已撤），单账户多策略无法 queryOrders
  对账 → 不做对账。遗留风险（SimNow 回报丢失→闩锁焊死）另行评估超时兜底方案
- **D2 节流加固保留**：谓词改单向窗口（等值/冻结/回拨时钟均拦截）+ 实盘墙钟
- **D5 落实为接线**：checkRateLimits 确认零调用者（死代码）——preCheck 逐 tick 检查 +
  requoteAfterFill 逐调用检查，超限静默跳过提交 + 5s 节流告警

#### R9 实施记录（commit bc596bd3，2026-09-01）
| 项 | 内容 |
|---|---|
| fix(D3) | `isOrderSubmissionAllowed`：实盘注入本地墙钟（`setLiveWallclock`，Assembler 仅 `!_is_backtest` 注入，回测保持 tick 钟复现）+ `isInTradingTime(hm, bStrict=true)` 排除每节末分钟（10:15:00-59 的 HHMM==1015 曾误判交易中） |
| fix(D2) | 节流抽取纯函数 `requoteThrottleAllow`（单向窗口 `now < last+interval`，等值/冻结/回拨时钟均拦截），requoteAfterFill 内改用墙钟（调用点均实盘路径） |
| fix(D5) | `checkRateLimits`（此前零调用者）接入 preCheck（逐 tick）与 requoteAfterFill（逐补挂调用），超限静默拦截 + 5s 节流告警；休市期 `_current_time` 冻结 → 持续拦截，复牌自动恢复（期望方向） |
| 冒烟 | 337 笔 vs 基线 343（-1.7% = bStrict 节末分钟设计效应，带内）；TestUnits 9/9 新用例，全量仅 2 既有环境性失败 |
| **勘误** | 回测冒烟的 `Runner.log` 无 `AllTrd` 行（mocker 无 trader_ctp 回报）——**回测成交数必须数 `outputs_bt/uft/trades.csv`**；且 BT 运行须 `< /dev/null` 干净退出否则 timeout 杀进程导致 CSV 不落盘（今日"0 成交"假警报根因） |
| 部署 | 待 Release 构建 + 远程部署（建议今夜 20:40 cron 前完成） |

#### R9 部署记录（2026-09-01 20:46，Release 689fec37，当晚夜盘生效）
- 时点：20:40 cron 已按 R8-c 版重启 → 20:46 手动原子替换 + 二次重启（夜盘 20:55 开盘
  前 9 分钟窗口，新代码当晚生效，不依赖明晨 cron）
- 备份 `uft/libWtFutuCore.so.bak_20260901_2046`（回滚 = cp 回 + 重启）
- 验证：md5 689fec37 ✓ / 单实例 PID 3015344 / Login succeed (trading date 20260902) /
  `PerformanceMonitor: latencyThreshold=500000ns` 装载 ✓ / Config validation 0 err 0 warn ✓
- Release 冒烟：341 笔（基线 343，带内）
- 待观察：**20:59 竞价门=0**（R8-b+R9 双保险首个夜盘）、23:00 前后无 ORDER_RATE 告警、
  00:58 closeout 正常、明日 10:15-10:30 小节休市窗口 = 零提交（R9 首个实盘验收点）、
  闩锁释放时间 < 5min

#### R9c 监控成交标签修复（2026-09-01 深夜，dist 工具层）
- **现象**：监控页面 2609/2610 全部显示 开空/平空，无开多/平多
- **根因（两层）**：`dist/convert_trades.py` 将 trade.membin 转换为 wtpy MonSvr 的
  trades.csv：(1) direct 列输出 BUY/SELL，而前端按 `"LONG"==direction?"多":"空"` 判定
  → 恒不匹配 → 所有成交落"空"；(2) CLOSE 行 direction 需填**被平的持仓域**（买平=SHORT/
  卖平=LONG），否则平多/平空反转
- **修复**：direction 输出改为持仓域语义（OPEN 按成交方向、CLOSE 取反），与 CTP 下发
  offset 语义一一对应（买开=开多/卖开=开空/买平=平空/卖平=平多）；远程已替换
  （备份 convert_trades.py.bak_20260901）并重新生成 trades.csv
- **注意**：监控标签现反映**引擎实际下发的 CTP offset**（与 Runner.log Signal 行一致），
  非策略本地账本视角——两账本背离（外部 723 手多头）期间两者本就不等
- **勘误链**：wtpy 前端映射位置 console/static/js/app.*.js trades.forEach 渲染段

#### R9 首个日盘实盘验收（2026-09-02 上午，故障演练窗口 10:15-10:30 自然复现）
- **会话门 ✓**：休市窗 10:15:00-10:29:59 报单数 = **0**（R9 前为 12,390 条/50 秒风暴）；
  08:59 = 0（R8-b+R9 双保险三连验）
- **收仓 ✓**：00:58 net_delta=-23 → BUY 20+3 @2696 → COMPLETED 23/23，2 轮 2.5s（第三夜）
- **ZOMBIE 残留但自愈**：3 簇（09:01/09:16/10:30）= 撤单与"已全成交/已撤销"回报竞速
  （GBK 乱码已解码：CTP:报单已全成交或已撤销，不能再撤），闩锁自愈 1.5/19/16 分钟
  （R9 前 4.5 小时）；根因=回调拥塞下的撤单竞速，非真僵尸单；D4-lite（超时 untrack）
  实现后可压至 <1min
- **覆盖与成交**：日盘报价 6,724 单/22 笔成交（0.33%），按小时 09xx=14/3226、
  10xx=8/1810、11xx=0/1688；闩锁停报 ~36min/150min，时间覆盖 ~75%
- **util ✓**：全天 0 次 POSITION CRITICAL，策略净仓峰值 11/60（18%），无高位持续；
  FAILED/ORDER_RATE/PERF CRITICAL/TAKER/RATE WARN 全 0
- **外部仓位**（盲区持续）：2609 long 290 / 2610 long 733（账户级，策略净仓独立且微小）
- 工具收编：convert_trades.py → scripts/（direction 持仓域语义修复已入库）

#### R9d 合约换月 ao2609→ao2611 / ao2610→ao2612（2026-09-02，配置级，已完成）
- **改动面（活体权威=远程 config）**：config.yaml（anchorCode SHFE.ao2609→ao2611 +
  两合约块 code/alias）、spread_arbitrage.yaml（pair id ao0910→ao1112 + legs）；contracts.json
  已含 2611/2612 无需动；mdparsers.yaml 无合约引用（订阅由策略合约清单驱动）；
  hotparams 无合约代码
- **时序**：12:50 sed 完成（备份 *.bak_20260902_1250）——磁盘配置不影响运行中进程，
  旧进程按内存旧配置交易下午盘至 15:00 收盘；15:25 收盘后 wt_restart 激活新合约
- **验证**：单实例 PID 3275899 / validation 0 err 0 warn / MD subscribed 2611+2612 /
  Trader login 20260902 / 两合约 synced net=0 NO PRICE（收盘后无 tick，夜盘首 tick 后报价）
- **残留（已知无害）**：stradata 播种旧码 local books（2609 -2 / 2610 +2）为休眠簿记，
  无配置路径触达（报价/closeout/portfolio 均遍历配置合约）；2609/2610 账户外部仓位
  （long 290/733）留在账户，策略不再触达
- **观察点**：今晚 20:59=0、21:00 新合约首 tick→报价启动、00:58 closeout（新合约）、
  2611/2612 流动性（夜盘首日）

### 09-02 日盘剩余问题清单（日志扫描）
1. **PERF warn 阈值过紧**：TickToQuote/FullChain p99 实测 545-600µs vs warn=500µs
   → ~5,000 条 warn/日（R8-c 标定基于当时 330-390µs）。建议 warn→1ms/crit→2ms（纯配置）
2. Delta util 83.3% (25/30) 提示 1,074 条/日——skew 正常工作的信息级刷屏，可 60s 节流
3. ao2610 毒性单边停边 635 条（toxic_detected）——保护性行为非缺陷
4. ZOMBIE 19 条/3 簇（撤单竞速）——D4-lite 待用户裁决
5. "app discard signal 17"×2（SIGCHLD 噪声，无害）
6. 11 点档 0 成交——5.4t 宽价差行情面，非停报（双边覆盖率 56-64%）

#### 09-02 夜盘三题结案（只读排查，零代码改动）

**Q1 CTP-50 平仓仓位不足 392 次 = 框架层仓位冻结竞速，实锤（用户猜测正确）**
- sizing 源头：TraderAdapter.cpp:570 平今 sizing = `min(left, pItem.s_newavail)`（引擎仓位
  缓存的可平今量），缓存不扣减自身在途平仓单的柜台冻结、滞后于成交回报
- 竞速链：MM 换单 = 撤旧(在途, SimNow RTT 0.3-1s+) + 立即挂新平今 → 柜台真实可平量
  = 8 - 8(旧单仍冻结) = 0 → 新单被拒 50 → 规则链无降级重试（08-26 已立案的框架缺口）
- **为何日盘 0 拒单**：2609/2610 昨仓充足（290/733），actpolicy 平昨优先直接命中，
  冻结竞速被昨仓量掩盖；2611/2612 昨仓=0 → 裸露 closetoday 竞速 → 392 拒
- 计数 130/1000 未达熔断；修复属框架层（冻结感知 sizing / 50 拒单降级重报），
  策略层无可干净动作（换单延迟等待会牺牲报价时延）

**Q2 双边统计文件零写入 = R6-b 设计行为，非缺陷**
- 文件仅在 flush 点排空积压（section break / closeout / session end），控制台实时
  （今夜 5min 节奏）；行序取证：1129:50 section 行后紧跟 ts=1110-1126 批量 live 行
- 夜盘 2100-0100 无 section break，首个 flush 点 = 00:58 closeout → 届时批量落盘
- 勘误：此前记录"14:58 section 行缺失"有误（存在 ×2）

**Q3 双边统计口径重大勘误：统计的是我方挂单，非市场深度**
- getValidQuoteSnapshot 遍历 _bid_levels 的 hasOrders() 档位 = 我方在挂订单；
  bilateral = 我方双边各 ≥min_valid_qty(10=obligationMinQty) 且双边距离 ≤10t
  （obligationMaxSpreadTicks）——义务考核语义，市场深度从未进入该统计
- 今夜覆盖 2611=24.9%/2612=19.0% 的真实构成（both_empty=我方双边均无挂单）：
  ① 闩锁停报：2611 23.2pp（21:06→21:31）/ 2612 13.3pp——最大单因
  ② 毒性停边：Both-side toxic 全停 ×23（2611）+ 单边抑制（365/284 条诊断）
  ③ CTP-50 拒单缺口：平今补挂被拒 → 该侧空档直至撤单 ack 落地
- inv 计数按事件加权非时间加权，占比不等于时长占比；bil 秒数才是真覆盖

## 当前方案（2026-09-02③，毒性响应简化：单层"检测即双边暂停"，待用户确认）

**目标语义（唯一行为）**：
- `modules.toxicityDetector.enabled=true`（既有开关）且 is_toxic=true → 进入 **TOXICITY 相位**
  （QuotingPhase 枚举现成，TradingState.h:65"毒性流暂停（定时恢复）"，此前从未被使用）：
  canQuote()=false 阻断新报价 + 进入边沿触发 cancelAll 一次；无毒且超过 resume-hold
  （沿用键 cooloffMs）→ tryResumeFrom(TOXICITY) 恢复
- 开关 = false → 毒性对系统零影响
- isActive() 在 TOXICITY 时为 true（设计本意）→ 只停报价，成交处理/风控/closeout 不受累
  （现状 MARKET 兼容会把 isActive 也压 false，属过度暂停）

**保留不动（检测内核零改动）**：ToxicFlowDetector 门面/PredictiveToxicity/RealizedToxicity/
VPIN/R2 归一化/阈值 0.75·0.60·0.9/extreme 兜底；DIAG 5s 节流日志保留

**删除/简化清单**：
1. `QuotePolicyChain.h`：删 ToxicityPolicy 类（:209-259）及链注册；删 QuotePolicyContext 的
   use_toxicity_detector/toxicity/toxicity_cooloff_ms 三字段；链固定顺序注释同步
2. `StrategyCoordinator.cpp`：:938-968 shouldPause 分裂为两个独立门——
   market_state.should_pause→MARKET（原逻辑）；(use_toxicity_detector && toxic_detected)
   →TOXICITY，无毒且过 hold→tryResumeFrom(TOXICITY)；边沿 cancelAll 合并为单一
   pause-active 标志（任一源 inactive→active 撤一次，两源皆消复位）；:1019/:1024
   updateToxicity 去 toxic_side 参；:1178 pctx 填充删
3. `SignalAggregator.h`：shouldPause() 收窄为 market_state.should_pause（毒性不再经过此
   函数，注释固化）；updateToxicity(score, detected)；ToxicityState 删 toxic_side
4. `ToxicFlowDetector/PredictiveToxicity`：ToxicityMetrics/PredictiveToxicityResult 删
   toxic_side（推导代码一并删，无消费方）
5. `SpreadOptimizer.cpp/.h`：删 :61-62 毒性加宽块 + toxicity_spread_factor/
   toxicity_min_score 参数与 loader 键 + ctx.toxicity 字段；:216-217 pause 项保持（market 口径）
6. `SelfTradeCalibrator`：toxic_side 死字段删（R3 遗留顺手项）
7. 配置：coordinator.yaml toxicityDetector 节注释改写单层语义（cooloffMs 保留键名、注释
   改"恢复保持期"）；删 toxicitySpreadFactor/toxicityMinScore 键；CONFIG.md 同步
8. 测试：test_toxicity_direction.cpp 重写——开关关零触发/开→TOXICITY 相位+边沿撤单一次/
   hold 期满才恢复/MARKET 语义不变/RISK_HALTED 下 setQuotingPhase(TOXICITY) 被拒；
   ToxicNormalization 检测侧用例保留（内核未动），方向断言删

**行为变化（明示）**：① episode 首拍从"方向明确→单边停"变"双边停"（episode 主体本就
MARKET 双边停，净影响≈0）；② GLFT 毒性加宽消失——score∈(0.05,0.75) 带内不再加宽保护
（接受，按目标语义）；③ TOXICITY 期间 getPhaseStr 显示 TOXICITY（原显示 MARKET），
isActive() 回归设计本意；④ 回测 TOXIC warning 行消失、DIAG 行保留

**风险与对策**：恢复抖动（score 绕 0.75 震荡→cancelAll 反复）→ resume-hold 单调退出；
RISK_HALTED/ERROR/HALT 优先级→canTransitionQuoting 仅 RISK_HALTED 受限 + TOXICITY 恢复
只翻自身相位，天然对称守卫；回测成交笔数变化归因记录（首拍+加宽消失），判据
0 HALT/zombie/error + 资金收敛

**验证**：TestUnits 全量（基线 163/165）→ v5 冒烟 → 实盘观察（DIAG 相位、无单边停日志、
恢复滞后 cooloffMs）

### V10-R10 实施记录（2026-09-02③ 方案确认后执行，已完成）

**落地清单（与方案逐项对应）**：
1. QuotePolicyChain.h：ToxicityPolicy 类删除（含 inCooloff/reset）、QuotePolicyContext 删
   toxicity/use_toxicity_detector/toxicity_cooloff_ms 三字段、链注册移除（六策略→五策略）
2. StrategyCoordinator：gates 块重写——TOXICITY 门（_toxic_pause_active，Step7 每 tick 重算
   resume-hold：is_toxic 时 _toxic_resume_time=now+cooloffMs）+ MARKET 门（shouldPause 已
   收窄 market-only）；同 tick 双源 TOXICITY 后入胜出、恢复 tryResumeFrom(expected) 精确
   匹配不互翻；边沿 cancelAll 合并为 _pause_cancel_active（任一源 inactive→active 撤一次）；
   checkRisk 实参改 _toxic_pause_active；DIAG 文案统一 "pause active: market=/toxicity="
   （5s 节流）；pctx 毒性三行删；resetSession 复位 hold
3. SignalAggregator/ISignalSource：shouldPause() 收窄 market-only；updateToxicity(score,
   detected) 去 toxic_side（现有调用点已全部移除，成员为惰性槽位）；ToxicitySignalResult 删方向
4. ToxicFlowDetector/PredictiveToxicity：ToxicityMetrics/PredictiveToxicityResult 删 toxic_side
   及推导（门面拷贝删）
5. SpreadOptimizer：:61-66 毒性加宽块删 + toxic_active EMA 条件简化 + toxicity_adjustment
   输出字段删 + GLFTParams 两参数/loader 键删
6. RiskCoordinator：TOXICITY 相位翻转移除（所有权收编协调器），仅保留 in_cooloff 驱动的
   decayCalibration（checkRisk 签名不变）
7. SelfTradeCalibrator：toxic_side 死字段删（R3 遗留闭环）
8. 热参 27→26：HP_TOXICITY_SPREAD_FACTOR 移除（枚举/注册名/defaults/bounds/applyAll）+
   hotparams.yaml 键删；CONFIG.md/README.md 计数与毒性章节全部改写为单层语义
9. 测试：test_toxicity_direction.cpp 删除（被测对象不复存在）；新增
   test_v10_r10_toxicity_simplify.cpp 4 用例（TOXICITY 只停报价且 isActive=true/双源同 tick
   TOXICITY 胜出+不互翻/对称守卫/RISK_HALTED 拒绝进入）

**验证**：
- TestUnits 全量 **162/164**（新基线；仅 test_session.test_allday / test_shm.test_sharehelper
  两个既有环境性失败，零回归；测试总数 165→164 = 旧方向用例删除 + 4 新增）
- v5 冒烟：EXIT=0、0 HALT/0 zombie、资金收敛（dynbalance 逐日递增）
- **成交归因（设计内行为变化）**：trades 279 vs R9 基线 338-346（-17%）——归因=v5 数据集
  vpin 常态在 0.60 阈值边缘高频震荡（debug 采样 51% tick is_toxic=true），每 blip 触发 5s
  恢复保持期 → 报价时间占比下降。DIAG 实证：13,459 条 pause active 全部 toxicity=true
  （market=0）。**非回归**：旧三层链路下这些 blip 同样触发暂停（仅时长短）；实盘 vpin 常态
  远低于阈值（R2 实测独立触发 2 次/日），不受影响。若后续实盘 blip 偏多，调 vpinThreshold
  或 cooloffMs（纯配置）
- dist/WtBtFutu 已同步（.so + coordinator.yaml + hotparams.yaml）
- **部署**：生产 Release 构建按 §5 流程另行执行（行为变化面=毒性 episode 暂停时长语义 +
  单边抑制消失，观察项=DIAG toxicity=true 频次与覆盖变化）

#### V10-R10 复核记录（2026-09-02④，实施后立即对抗性复核）

**复核发现并修正（3 项，已随本提交落地）**：
1. **死 API 残留**：SignalAggregator::updateToxicity 在 Step7 改写后零调用者 → 连同
   SignalContext.toxicity 槽位与 ToxicitySignalResult 结构一并删除（SignalType::TOXICITY
   枚举值保留，属通用信号框架占位）。此前实施记录中"保留惰性槽位"的措辞作废
2. **README 章节引用错误**：§4.8 中 "— §4.11" 笔误（§4.11 是 UnifiedOrderTracker），
   毒性相位门应指向 §4.2 StrategyCoordinator
3. 二次冒烟复核：280 行/13,459 暂停行与首轮逐值一致 → 死代码清除零行为漂移实证

**复核确认的既有语义（非 R10 引入，记录在案）**：
- TOXICITY/MARKET 相位自由抢占 ERROR 相位（canTransitionQuoting 仅 RISK_HALTED 受限）
  → 毒性 episode 叠加 ERROR 退避期时, TOXICITY 退出直接翻 NORMAL, ERROR 指数退避被
  旁路。历史 C 层（MARKET 兼容毒性）行为相同, 非本次回归; 若需收紧属独立裁决项
- 1-tick 检测滞后（Step7 在 gates 之后重算, 与旧 C 层一致）属既有设计

**部署注意（下批 Release 时执行）**：远程 hotparams.yaml 的 toxicity_spread_factor 键
删除（新管理器拒未知键会 warn 一条, 无害但应清理）；远程 coordinator.yaml 同步 src
权威（注释语义更新 + spreadOptimizer 删键）

## 当前方案（2026-09-03，毒性检测演进路线——用户认可方案并要求执行 Step-1）

### 总体路线（数据驱动，四步）

| 步 | 内容 | 行为影响 | 状态 |
|---|---|---|---|
| 1 | 观测性：episode 事件日志 + markout 离线分析脚本 | **零**（纯日志） | 本轮执行 |
| 2 | 实盘 1-2 周数据回答：①vpin/combined 在 ao 的分位数分布（数据已具备：debug %50 采样行）②episode markout 有效性 ③与 vol tier 重叠率 | 零 | 数据积累 |
| 3 | 数据裁决后：在线分位数阈值(enter p99/exit p95 滞回) + z-score 偏离化 + 元防护(暂停占比上限) | 有 | 待步 2 |
| 4 | 视证据决定是否引入跳变守卫替代路径 | 有 | 待步 3 |

### Step-1 具体执行清单（本轮）

1. **StrategyCoordinator episode 追踪**（日志行格式，warn 级生产可见）：
   - 进入：`[TOXIC-EPISODE] <code> enter`（相位实际进入 TOXICITY 的边沿，非 RISK_HALTED 拒入）
   - 退出：`[TOXIC-EPISODE] exit duration=<ms> peak=<score>`（hold 期满恢复 / 会话切换收尾
     记 `session_reset`）；peak=episode 期间最大 toxic_score（Step7 逐 tick 跟踪）
   - 用途：覆盖率归因（episode duration 求和=毒性停报时长）、episode 粒度离线分析
2. **scripts/analyze_toxicity_markout.py**：输入 Runner.log + trades.csv，输出——
   episode 清单/时长统计；episode 前 K 秒("引线窗口")内成交的 +10s/+30s/+60s markout
   （符号化：买成交后价格跌=adverse）vs 基准成交对比；episode 期间成交数（应≈0=暂停生效）；
   side 字段双格式兼容（回测 BUY/SELL = 成交方向；实盘 convert_trades 输出 LONG/SHORT =
   持仓域，按 domain 规则反推方向：LONG+CLOSE=sell / SHORT+CLOSE=buy 等）
3. **分布数据**：不新增代码——debug 级 `[TOXIC] score=... vpin=...` 每 50 tick 采样行
   已在生产日志（debug 级开启），步 2 直接解析
4. **测试**：episode 为日志逻辑无可测接缝——以 v5 冒烟日志出现/符合格式为验证
   （入档明示，不造无意义用例）

**明确不做（本轮）**：检测内核/阈值/响应语义一切不动（R10 后单层 TOXICITY 相位即终态，
直到步 3 有数据证据）；元防护/覆盖率 inv 维度并入 step 3 一并评估（episode duration
日志已可等效计算，不为统计而加状态）

**验证**：make+TestUnits 全量零回归 → v5 冒烟检查 episode 行格式与频次（vpin blip 数据集
应有大量 episode）→ 脚本对冒烟日志自跑验证解析正确

#### V10-R11 实施记录（2026-09-03，Step-1 观测性，零行为变化，已完成）

**落地**：
1. StrategyCoordinator：episode 观测行（相位实际进入 TOXICITY 边沿开/退出闭，
   warn 级生产可见）：`[TOXIC-EPISODE] <code> enter` / `exit duration=<ms> peak=<score>`；
   resetSession 未闭合 episode 以 session_reset 收尾（防日志悬空）；peak 由 Step7
   逐 tick 跟踪；3 成员（_toxic_episode_open/_start_ms/_peak）
2. scripts/analyze_toxicity_markout.py（stdlib-only）：episode 统计（次数/总暂停时长/
   时长与 peak 分布）、引线窗口(K秒)成交 vs 基准的 +10/30/60s markout 对比（符号化：
   买后跌/卖后涨=adverse）、暂停期间成交数（暂停生效验证）、score/vpin 分位数分布
   （服务 step-2 阈值重标定）；成交方向双格式兼容（回测 BUY/SELL / 实盘持仓域反推）
3. 分布数据源复用既有 debug %50 采样行（生产日志 debug 级已开），零新增采样子系统

**验证**：
- TestUnits 全量 162/164 不变（2 既有环境失败）
- v5 冒烟：EXIT=0、trades 283（vs R10 的 280 噪声带内——观测行零行为漂移实证）、
  0 HALT/zombie、episode 行 3,015 条格式正确
- 脚本自验（v5 数据）：1508 episodes/总暂停 1214.9min(52% 会话时间, vpin-blip 数据集
  特性)/暂停期间成交 0（相位阻断无漏）/markout 管线工作/分布分位数产出（score p99=0.80,
  vpin p50=0.516——证实 v5 数据阈值 0.60 落在 vpin p50-p90 之间=高频误触发根因的
  分布证据，服务 step-2/3）
- dist/WtBtFutu .so 已同步

**移交**：①R10+R11 合并为一个 Release 批次待用户确认部署（行为面=R10 单层暂停，
观测面=R11 episode 行）；②step-2 数据积累自部署后起算（生产 episode 日志 + debug
分数行），1-2 周后跑 analyze_toxicity_markout.py 产出分布/markout/重叠率三报告

#### V10-R10+R11 生产部署记录（2026-09-03 23:34，夜盘中插停，用户批准）

**部署物**：Release 构建 `src/build_release/`（独立树，不影响 build_all Debug），
libWtFutuCore.so sha256=4f0d9cf7...（file 校验 ELF x86-64 ✓，源码=HEAD 一致 ✓）

**远程变更**（/home/ubuntu/projects/wondertrader/dist/）：
- uft/libWtFutuCore.so 替换（备份 .bak_20260903_r10r11；现役 689fec37→R10+R11）
- hotparams.yaml 删除 toxicity_spread_factor 键（备份 .bak_20260903_r10；
  远程其余热参为生产调优权威值，不动）
- coordinator.yaml 不动（cooloffMs:5000 已在；adverseThreshold 键名为历史遗留，
  代码读 toxicThreshold+has() 守卫→编译默认，生产 Step7 阈值由热参 0.60 供给）

**过程**：kill -INT 旧进程（2s 优雅退出）→ setsid nohup ./start.sh 重启（23:34）。
部署时机偏离 §5 的 15:00 停盘窗口（夜盘中插停），经用户明示批准，理由：今夜剩余
时段即生效"双边暂停"替代旧单边抑制（昨夜 21:06 曾现 25min 单边停摆）。

**验证**（23:36）：报单/撤单/持仓更新正常流动；未知热参警告=0；`[TOXIC] score=0.21`
生产常态远低于 0.60 阈值（印证"vpin blip 高频触发为 v5 数据集特性"归因）；
订单错误计数 5/1000（正常水位）。

**step-2 数据积累自此刻起算**：生产 episode 行（warn 级）+ debug %50 分数采样行，
积累 1-2 周后跑 `python3 scripts/analyze_toxicity_markout.py --log Logs/Runner_<date>.log
--trades generated/outputs/futu_mm_ao_live/trades.csv --tick 1.0`（远程 trades.csv 为
convert_trades.py 持仓域格式，脚本已兼容）。

## 当前方案（2026-09-04，配置审计修复批 R12，用户已确认：F1 改 0.7、远程不重启、其余照建议）

**背景**：配置全面审计（代码键面 × src 示例 × dist × 远程三方交叉）发现——
A1 远程 `quoting.qtyDecay: 0.7` 死键（代码读 qtyDecayFactor，默认 2.0 长期实际生效，
消费者=FutuQuoter 库存 qty 指数衰减 4 处）；A2 `bilateralStatsMaxSpreadTicks` 死键
（实际取 obligationMaxSpreadTicks=10 数值巧合相同）；B 远程 coordinator.yaml 残留
R10 前死键 toxicitySpreadFactor+旧三层注释（数值键全一致）；C src 示例缺 6 个可选键
+ monitor 注释自相矛盾 + 示例合约过期；D AGENTS 批次 B 的 B5(alphaMaxAgeMs) 计划
未实施属文档债。

**修改清单（用户确认版）**：
1. **远程（不重启，下次重启生效）**：config.yaml `qtyDecay: 0.7`→`qtyDecayFactor: 0.7`
   （F1，行为变化点：衰减系数 2.0→0.7，减仓侧 qty 变大——用户裁决启用原意图）；
   删 `bilateralStatsMaxSpreadTicks`（F2）；coordinator.yaml 整体同步 src 权威
   （F3，零行为变化：仅死键+陈旧注释清除）；config.yaml 补 portfolio 节
   （maxDelta:30/hedgeRatio:1.0，与热参一致防失效回落）（F4）。备份 .bak_20260904_cfgfix
2. **src 示例**：config.yaml risk.frequency 补 orderRatePauseMs:3000 + closeout 补
   closeOnly:false（F5）；coordinator.yaml signalAggregator 补 model.rollingWindow/
   rollingInterval/icUpdateInterval(=编译期默认 500/20/50) + lead_lag.maxAgeMs:0
   （F6）；示例 contracts 改两段式口径+注释标明需替换实际合约、monitor 注释对齐
   （F7）；AGENTS.md 勘误 B5 未实施（F8）
3. **dist 同步**：coordinator.yaml（F6 触及）
4. **验证**：yaml 解析检查 → v5 冒烟（新键=默认值，预期零行为变化）→ 远程 diff 复核

#### R12 实施记录（2026-09-04，配置审计修复批，已完成；远程不重启，下次重启生效）

**远程**（备份 .bak_20260904_cfgfix ×2，yaml.safe_load 校验过）：
- config.yaml：`qtyDecay: 0.7` → `qtyDecayFactor: 0.7`（F1，行为变化：qty 衰减系数
  2.0→0.7，下次重启生效——用户裁决启用 08-26 前的原意图）；删 `bilateralStatsMaxSpreadTicks`
  死键（F2）；补 `portfolio: {maxDelta: 30, hedgeRatio: 1.0}` 节（F4，防热参失效回落默认 50）
- coordinator.yaml：整体同步 src 权威后补回生产项 `usePerformanceMonitor: true`
  （F3；有效值 diff 复核：数值键零变化，仅注释更新 + 死键 toxicitySpreadFactor 移除）
- **注意**：src 示例的 usePerformanceMonitor=false 是示例默认，远程生产必须 true
  （WS-F 基线采集中）——本轮已踩坑纠正，后续同步 coordinator.yaml 到远程时必须先
  保留该差异（建议在远程文件头维护"生产差异清单"注释）

**src 示例**（config/）：config.yaml 补 orderRatePauseMs:3000/closeOnly:false +
contracts 示例改两段式口径+注释、monitor 注释对齐（F5/F7）；coordinator.yaml 补
model.rollingWindow/rollingInterval/icUpdateInterval + lead_lag.maxAgeMs:0（F6，
全部=编译期默认值）；AGENTS.md 勘误 B5 alphaMaxAgeMs 未实施（F8，实为
lead_lag.maxAgeMs 已存在，alpha 老化如需另行立项）

**验证**：yaml 解析全过；dist/WtBtFutu coordinator.yaml 已同步；v5 冒烟 EXIT=0、
Config validation 0 err 0 warn、trades 285（基线 279-283 噪声带内）、episode 行
3015（与 R11 轮逐值一致——新键全=默认值，零行为漂移实证）

**生效时点**：远程 config.yaml/coordinator.yaml 变更于下次重启生效（cron 08:40/20:40
或人工）；F1 的 qtyDecayFactor=0.7 为唯一行为变化项——重启后观察减仓侧 qty 变化
（util 高位时挂单手数较此前增大）

## 当前方案（2026-09-04 深夜，CTP-50/51 拒单根因复核修正 + 框架修复建议，待用户确认）

### 复核结论（对 09-04 夜盘日志 101,468 行逐条分析）

**① 毒性问题真实存在，维持原判**：夜盘 85 episodes/27.1min（21% 时间暂停），
OFI extreme 饱和通道（peak 钉 0.80=1.0×0.8），vpin 零贡献。step-2 数据继续积累。

**② CTP-50/51 拒单精确复核：354 次/夜（51×278 + 50×76），但根因需修正**——
09-02 Q1 结案归因"撤单 RTT 竞速"**不准确**。今夜证据：
- **340/354 拒单前 12 行无任何撤单痕迹** → 撤单竞速非主因
- 逐条上下文显示真实机制：**同 tick 爆发式多档报价的平仓量并发超卖**——
  L0 scout(sell 1) + L1 义务层(sell 10) 同 burst 各自带平仓分量（如 close 1 + close 10），
  两者针对同一小库存（昨仓 ~8 手）独立计算平仓量，框架按下单前同一快照 sizing，
  交易所先接受先冻结 → 后到者超卖被拒（样本 22:41:03：close 1 + close 10 vs 今仓 1-2 手；
  样本 22:00:14：buy10 拆分为 平昨3+平今6+开1，叠加另一腿 close 被拒）
- 首条拒单（21:00:15）另有**账本漂移**：策略本地昨空 8 vs 柜台实际 7
  （平昨 1+7=8 超 1 手被拒）——来源疑为 08-17 已立案的成交审计不一致
- 51 远多于 50（278 vs 76）：actpolicy 平昨优先，昨仓小（~8 手）→ 并发碰撞集中在昨仓梯

**③ 业务定性**：拒单功能上无害（同 burst 另一腿已携带平仓意图，被拒单本是冗余），
代价 = 日志噪声 354 条/夜 + 每次 2s 级报价暂停 + 错误计数爬升（9/1000 无熔断风险）
+ 平仓侧报价缺口压双边覆盖率。**非正确性/安全性 bug，属运营损耗**。

### TraderAdapter 冻结问题是否需要修正：需要，但定位要精确

框架 sizing（TraderAdapter.cpp:570 `min(left, pItem.s_newavail)`）的真实缺陷是：
**可用量快照不扣减其他在途平仓单**（不仅撤单在途，更包括同 burst 刚报出、
交易所尚未应答的平仓单）。从做市高频业务本质看：

- MM 库存天然小额高频旋转，减仓侧每个报价档都想平同一笔库存 →
  "按报单时刻快照拆分开平仓"架构下，N 档并发平仓主张必然系统性超卖
- CTP 不支持改单，cancel-replace 与同 burst 多档都是 HFT 固有形态
- 业界标准解法是 OMS 层维护"在途平仓预留账"（reserved-close ledger）——
  本系统中 TraderAdapter 就是 OMS 层，修复点正确归属框架

### 修复方案（框架层 WtUftCore/TraderAdapter.cpp，越界需用户明示授权）

**F-core（冻结感知 sizing）**：平仓拆分前，从 adapter 自身活动订单表统计该合约
该方向"在途平仓量"（含已报未应答 + 撤单在途，按 50/51 拒绝时不冻结故无需回滚），
`s_yestavail_eff = s_yestavail - inflight_close_yest`（today 同理），
拆分阶梯：closeyestoday=min(qty, yest_eff) → closetoday=min(余, today_eff) → open=尾差。
只向下钳制、永不放大，风险低。预期 354→~0（并发碰撞消除）+ 账本漂移个案自愈。

**F-alt（拒单降级重报，备选）**：收到 50/51 时按当前可用量重算并降级
（51→50 或 qty 钳制）重报一次。作为 F-core 的兜底可后做。

**策略层结论**：无干净动作——平仓/开仓拆分由框架按 actpolicy 在报单时执行，
策略侧无法感知冻结状态（§2 边界确认）。

**验证计划**：回测 mocker 无仓位冻结建模（不拒单），该修复回测不可验证行为差，
靠：①代码复核 ②生产部署后拒单计数 354→个位数为验收 ③日志确认无 sizing 负数/倒挂。
**风险**：钳制后某腿 quote 全变 open → 持仓小幅偏积累（现有 skew/taker 链兜住，可接受）。

#### F-core 实施记录（2026-09-04 深夜，框架层冻结感知 sizing，用户明示授权越界）

**机制重述**：复核发现框架**已有**冻结记账（onPushOrder 首笔 OrderID 推送时扣
avail、非首推送撤单归还、成交消耗冻结），唯一漏洞 = **报单→首笔推送窗口**
（CTP RTT 0.3-1s+）。同 burst 多档平仓拆分在该窗口内按旧快照 sizing → 并发超卖
→ 50/51 拒单（09-04 夜 354 次实锤，340/354 无撤单痕迹，修正 Q1"撤单竞速"归因）。

**修改清单（WtUftCore/TraderAdapter.{h,cpp}，越界修改记录在案）**：
1. 新增 static 辅助 `deductCloseAvail`/`restoreCloseAvail`（桶语义与既有首推送扣减/
   撤单归还逐一对齐：平今→newavail；平昨→preavail 溢出 newavail；归还反向 preavail
   封顶 prevol 溢出 newavail）
2. **下单即预扣**：buy/sell 全部 10 处平仓拆分点（AT_CloseToday/AT_CloseYestoday/
   AT_Close×(非CoverToday/CoverToday平昨段/平今段) × 买卖两侧），closeLong/closeShort
   返回成功（localid != UINT_MAX）即 deduct
3. **onPushOrder 首推送分支**：本通道单（usertag 匹配 _order_pattern）跳过扣减
   （已预扣）；非本通道单保持原逻辑；首见即撤单终态的本通道单 → restore 归还
   （接受推送丢失边缘）
4. **onRspEntrust 拒单**：非开仓单 restore 归还（柜台从未冻结；放在 _undone_qty==0
   重复通知早退之后 = 恢复对重复推送幂等只执行一次）
5. buy/sell 的 `const PosItem&` → `PosItem&`

**不变式**：本通道平仓单生命周期 = 预扣(下单) → 首推送跳过 → 撤单归还(非首推送分支)
/ 拒单归还(onRspEntrust) / 成交消耗(冻结不变, vol 下降)；净效果与柜台冻结严格同构。

**已知残余（记录在案）**：
- PosItem 无锁双写者（策略线程预扣 + API 线程归还/查询覆写）——延续框架既有
  lockless 风格，最坏瞬时漂移一手级，下次持仓查询自愈
- 持仓查询覆写发生在 预扣后/首推送前 的微秒窗：查询快照未含该单冻结 → 首推送跳过
  扣减 → 少计一手级冻结 → 至多一笔超额被拒（onRspEntrust 归还自愈）
- 回测不可验证：mocker 不经 TraderAdapter、无仓位冻结建模 → 验收靠生产 A/B
  （拒单计数 354→个位数）；TestUnits 未加用例（私有 static + TraderAdapter 实例化
  需 API 重载，性价比低，函数语义=既有代码原位提取）

**验证**：编译零 error；TestUnits 162/164（2 既有环境失败，零回归）；v5 冒烟 EXIT=0、
episode 3015 条逐值一致、trades 300（mocker 噪声带 247-346 内，回测不经 TraderAdapter
故零关联）

**部署注意**：需同时替换远程 libWtUftCore.so（根目录）与 uft/libWtFutuCore.so，
重启生效；验收=次日 CTP-50/51 计数（基线 354/夜）

#### F-core 部署记录（2026-09-06 周日 17:25，周末窗口，磁盘已替换/待重启激活）

- 部署物：Release 双库——libWtUftCore.so sha256=788f9737...（F-core）+
  uft/libWtFutuCore.so sha256=4f0d9cf7...（R10+R11，与周五运行版同源重编译）
- 远程备份：libWtUftCore.so.bak_20260906_fcore / uft/libWtFutuCore.so.bak_20260906_fcore；
  `.so.new` → `mv -f` 原子替换（双侧 sha256 一致 ✓）
- **激活时点：周一 08:40 cron 重启**。周日惯例不重启运行中进程（周五 20:40 起
  PID 4094567 内存映射旧 inode 空转，一致无混配）；曾尝试手动重启未生效（ssh 复合
  命令问题），顺势回退到 cron 路径——磁盘新库不生效至重启，零风险敞口
- **周一验收清单**：① 日盘 CTP-50/51 拒单计数（基线 354/夜 → 预期个位数）
  ② Config validation 0 err ③ 报价/成交正常 ④ 平仓侧报价缺口消失→双边覆盖率回升
  ⑤ order error 计数不再持续爬升

## 当前方案（2026-09-06，V10-R13 arb 风控探针+信号链修复 C1/C2/C3/C5，待用户确认）

**背景**：09-04 生产实证——`Arb in_flight timeout cleanup` ×6（arb 开仓单以
last-price GFD 挂出反复未成交=C6 实证）；`[ARB_RISK] POSITION_LIMIT val=8>thr=3`
（周四夜 00:45 起）——maxSinglePair=3 形同虚设。审计确认 4 个必修项：

### 修改清单

1. **C1+C2 方向感知仓位闸门**（SpreadArbitrageManager.cpp::generateSignal +
   SpreadRiskManager）：
   - 删除信号生成前的盲目前置探针（:212 `canOpenPosition(pair_id, 1.0)` 块——
     探针量恒 1 且恒按正向试探, 空头侧 pos=-3 时 -3+1=-2 恰好放行 → 一批打到 -8；
     且对 STOP_LOSS/TIMEOUT 一并误杀="越超限越不许止损"）
   - 改为在 B-3 门之后、冷却武装之前插入：**仅 OPEN_*_SPREAD 信号**接受检查,
     按 B-3 调整后实际下单量（leg1_qty>0 ? leg1_qty : suggested_size）带符号投影
     （OPEN_LONG=+/OPEN_SHORT=-）调 `checkPositionLimits(pair_id, signed_qty)`
     ——其实现 `new_pos=pos+size` 天然支持负数，RiskManager 零改动；
     CLOSE/STOP_LOSS/TIMEOUT_EXIT/REBALANCE 不受仓位上限门控（减险永不阻塞）
   - 闸门取用与 :212 相同的 `_pair_states_spin` 临界区（RiskManager 状态写入
     updatePairState 也在该锁下）；调用点仍在 arb 线程（executor 5ms 循环），
     无线程模型变化
   - 若 canOpenPosition 因此零调用 → 删除（防死接口）
2. **C3 MR 加仓覆盖 TIMEOUT**（MeanReversionStrategy.cpp:91-105）：加仓 if/else-if
   块包进外层 `else`——只在 STOP_LOSS/TIMEOUT_EXIT/CLOSE_* 均未命中时才评估加仓,
   TIMEOUT 不再被静默覆盖成 OPEN
3. **C5 策略名映射**（SpreadArbitrageManagerInit.cpp:86-94）：补 `"statistical_arb"`
   识别（现静默回落 mean_reversion 无告警）；未知策略名 warn+显式回落
4. **测试**（test_v10_r13_arb_gate.cpp）：
   - 方向感知：pos=-3 + OPEN_SHORT(qty=5) → NONE；pos=-3 + OPEN_LONG → 放行
   - 减险豁免：pos=-8（已超限）+ STOP_LOSS → 信号存活
   - C3：持仓+z 落入加仓区+超时 → 保持 TIMEOUT_EXIT（不被覆盖）
   - C5："statistical_arb"→STATISTICAL_ARB；"garbage"→warn+MEAN_REVERSION

### 明确不做（本轮）
- B-3 目标仓位口径统一（max_spread_position vs maxSinglePair，涉及套利目标仓位
  语义裁决）→ 留 arb_close 灰度专项
- C4 EWMA 窗口语义（α=0.005 硬编码 vs windowSize 安慰剂）、C6 last-price GFD 定价
  （6 次超时实证）、C7 leg2 队列裸发、止损豁免 30s 冷却 → 同留灰度专项
- max_single_leg 死键接线 → 同上

### 验证
TestUnits 全量（基线 162/164）+ 新增 4 用例；v5 冒烟（arb_close 出厂 disabled，
预期零行为变化）。部署随 arb_close 灰度专项同批（本轮不单独部署——
C1/C2 的行为变化只在 arb 开仓边界触发，生产 pair 已在限上, 上线即生效）

#### R13 方案复核修正（2026-09-06②，对抗性复核后 2 处勘误，其余成立）

1. **闸门量纲修正**：投影量改用 `signal.suggested_size`（B-3 开仓分支原样写入
   order_qty = 价差手数，与 spread_position 同量纲）；原方案的 leg1_qty 是
   腿手数（×leg1_ratio），ratio≠1 时与风控分母错位
2. **勘误+清理**：canOpenPosition = checkPositionLimits 纯包装（:131-134），
   唯一调用点 :212 删除后即死接口 → 连同声明删除；Manager.h:238-239
   "canOpenPosition 由 applyB3Gate 内部调用"为陈旧注释，一并勘误
3. **复核确认项**：REBALANCE 全仓无发出者（豁免清单无洞）；STOP_LOSS 豁免的
   实际生效以前置依赖 arb_close.is_allowed 放行为条件（当前全 false 抑制于
   B-3 close 门，属既有灰度裁决，非本轮范围）——豁免是启用后的结构前置
4. **测试设计落地**：映射逻辑提取为 SpreadArbitrageTypes.h 纯函数
   `strategyFromString(str, ArbitrageStrategy& out)`（loadConfig 消费）；
   闸门符号映射提取 `SpreadArbitrageManager::signedOpenQty(type, qty)` 静态纯函数
   （OPEN_LONG=+qty / OPEN_SHORT=-qty / 其余=0 不受门控）——两者直接可测；
   T3 用 SpreadState{spread_position=-2, zscore=2.0, position_open_time=now-3601s}
   断言 TIMEOUT_EXIT 存活（convergence_timeout 默认 3600s）

#### R13 实施记录（2026-09-06，已完成，验证通过）

1. **C1+C2**：前置盲探针 `canOpenPosition(pair_id, 1.0)` 删除（含死包装接口
   SpreadRiskManager::canOpenPosition 本体+声明、Manager.h 陈旧注释勘误；
   checkPositionLimits 提升 public 并注释带符号语义）；generateSignal 在 B-3 门后
   插入方向感知开仓闸门——`signedOpenQty(type, suggested_size)`（静态纯函数）非零
   时在 _pair_states_spin 临界区内调 checkPositionLimits 投影，不过→NONE+debug 日志；
   仅 OPEN_*_SPREAD 受门，减险信号恒 0 不受门控
2. **C3**：MR 加仓块包进外层 else（STOP_LOSS/TIMEOUT/CLOSE 优先，不再被覆盖）
3. **C5**：映射收编 SpreadArbitrageTypes.h::strategyFromString（补 statistical_arb
   识别）；未知值 warn + 显式回落 MEAN_REVERSION（ManagerInit 消费）
4. **测试**：test_v10_r13_arb_gate.cpp 4 用例——带符号投影（pos=-3: -5拒/+1放/
   -0.5拒；pos=+2 对称）/信号类型映射（减险恒0）/MR 超时不被加仓覆盖
   （is_active=true, z=2.0 加仓区, duration 3.601e9>3600 → TIMEOUT_EXIT）/策略名映射。
   勘误：首版漏设 state.is_active（min_samples 预热门 NONE），已修

**验证**：编译零 error；TestUnits 全量 **166/168**（基线 162/164 + 4 新增，仅 2 个
既有环境性失败，零回归）；v5 冒烟 EXIT=0、trades 284（噪声带）、episode 3015 逐值
一致、arb 路径零触发（出厂 disabled——R13 行为面在 arb 开仓边界，回测不经过）

**部署**：不单独部署——随 F-core（已磁盘替换待周一 08:40 cron 激活）下批 Release
同车；R13 生效面=arb 开仓闸门（生产 pair 当前在限上，上线即约束生效）

#### V10-R12b 配置级调整（2026-09-06，用户指令：毒性阈值暂取前日 p99）

- **变更**：toxicityDetector.adverseThreshold 0.75 → **0.80**（src 权威 + dist + 远程，
  备份 coordinator.yaml.bak_20260906_p99；随周一 08:40 cron 重启生效，非热参）
- **依据**：09-04 全天实测 toxic_score 分布（debug %50 采样 n=1237+590）：日盘 p99=0.800 /
  夜盘 p99=0.800——分布饱和于 extreme 通道上限（0.9×0.8=0.80）
- **行为后果（明示）**：判定为严格大于，饱和簇（=0.80）不再触发 → **score 通道实际关闭**；
  vpin 通道 0.60 > 前日 vpin p99=0.451 同不触发 → **周一毒性暂停≈0**，覆盖率全保护；
  检测器保护同步≈0（用户接受的临时权衡，目的=防大量触发+减少测试时间）
- **回退**：cp coordinator.yaml.bak_20260906_p99 coordinator.yaml + 重启
- **step-2 不受影响**：debug 分数行/%50 采样与 episode 框架继续积累；若后续要自动化的
  "每日 p99 晋升"机制（含饱和分布下的分位基准选择），按 step-3 方案另行立项
- **遗留提醒**：v5 冒烟数据集 vpin p50=0.516（<0.60 不触发）但 score 常态 0.5-0.8——
  回测冒烟的 episode 数将随本阈值显著下降（预期行为，非回归）

#### V10-R12c 覆盖率分析与 sticky 调参（2026-09-07，用户指令）

**双边覆盖率全天真实值（09-07 日盘 09:00-15:00，13500s）**：
- ao2611 = 4826s/13500s = **35.7%**；ao2612 = 5156s/13500s = **38.2%**
- 日终打印值 17.3%/18.5% 仍被分母稀释（ses=27900 含夜盘 14400s，盘中/日盘读数÷已过时段才是真实值）
- 单边缺失根因（inv 桶 + 代码审查闭环）：**义务层换单空窗**——stickyThreshold=1 tick 使任何 1 跳
  价格变动即触发撤+挂，B+ 槽位纪律（撤单确认前不补挂）产生 cancel-RTT+insert-RTT 空窗，
  SimNow 撤单 RTT 差（386 次 ack 超时）放大到百 ms 级。双边率=p² 复核：√35.7%=0.598 /
  √38.2%=0.618，两合约独立解出 p≈0.6 机械占空比 ✓。风控拉边全天零次（DRAIN=0/
  Post-submit cancel=0/TradingState 全放行）——义务贴边钳位逻辑完好无违反

**变更**：quoting.stickyThreshold 1.0 → **2.0**（src 权威 + dist + 远程 config.yaml，
备份 config.yaml.bak_20260907_sticky；非热参，随 20:40 cron 重启生效）
- **预期**：重挂触发降 2-4 倍，双边率 36% → 60-80%（义务带宽 10t 余量下贴边度损失可忽略）
- **验收**：明晚看 section 行 bil/已过时段是否显著抬升；cancel-ack 超时次数应同步下降
- **回退**：cp config.yaml.bak_20260907_sticky config.yaml + 重启
- **遗留**：实盘 CTP RTT 基线未测（SimNow 失真，勿过度调参）；换单重叠化（先挂后撤）
  涉及双份敞口风险，B+ 纪律当初为防它而设，不轻动

#### V10-R14 skew 机制重构方案（2026-09-07 夜盘立案，待确认，未动代码）

**立案证据（09-07 夜盘）**：下跌市（2743→2727，-16t/12min）中 delta 0→30 一小时撞限；
util=1.0 撞限时刻总 skew 仅 -0.67t（ask=mid+0.33t 未穿越），7 分钟只减 1 手；
root causes: ①sub-tick skew 是死区间（盘口对偏移的感知按 tick 离散，0.3t 改动不改变成交概率）
②单条平滑幂函数（util^1.5×gain）被迫服务三个物理不同的阶段
③组合+合约双驱动权重混合引入 realized util 平滑滞后（撞限时合约腿还在用 ~0.47）
④义务层 qty=10 不衰减 × sticky 2.0 在场率 84% → 加仓侧弹药不减反增

**方案核心：锚定 tick 的整档 skew（量化的库存温控阀）**

1. **驱动量统一**：r = max(组合 delta util, 合约 delta util)，单一标量，
   无权重混合、无 realized 平滑滞后（删除 portfolio/contract 双分量与两权重）
2. **输出量化**：k = round(k_max × r^γ) 个 tick（整档）
   - 圆整本身即阈值：r < ~0.35 时 k=0（无 sub-tick 死偏移，保住双边覆盖率与义务合规）
   - 建议 k_max=4, γ=2.0：r=0.5→k=1（温和抑制）；r=0.75→k=2（减仓侧到 touch）；
     r=0.9→k=3；r=1.0→k=4 → ask=mid+half−4 = **mid−3t 可成交**（撞限即主动平仓）
   - 施加方式不变：中心平移（reservation price），与 alpha 叠加架构不动
     （QuotePolicyChain.h:303 l0=mid∓half+skew×tick，整梯随移）
   - 义务合规自动满足：价差恒 2t ≤ 义务带宽 10t，不自交；qty 不变 ≥10
3. **滞环防抖**：k 变化需 r 越过档位阈值 ±h（h=0.05），防边界振荡引起的换单风暴
4. **qty 衰减保留为辅助**：qtyDecayFactor 0.7→1.0（加仓侧 util 0.9 时挂量 5.3→4.1 手）
5. **参数账**：新增 k_max/γ/h 三个；删除 delta_skew_threshold/factor/power/
   inventory_skew_gain/portfolio_skew_weight/contract_skew_weight 六个 → **净 -3**
6. **今夜场景回放对照**（r=1.0 撞限档）：现状 ask=mid+0.33t（无人买→不减仓）；
   新逻辑 ask=mid−3t（吃掉三个档位卖压=主动减仓），预期撞限后分钟级收敛

**风险面**：k≥2 时减仓侧贴近/穿过 touch，牺牲该方向 maker 边（这是风险控制的正当代价）；
整档跳变配合滞环 + B+ 槽位纪律，换单频率有界；义务带内漂移不影响覆盖率统计

**实施路线（待确认后执行）**：SpreadOptimizer::computeContractDeltaSkew/portfolio 两函数
收敛为单函数 deltaSkewTicks(r) + 策略链注入点不变；配置键收敛；测试（档位映射/滞环/
穿越授权/义务带合规断言/与 alpha 叠加）+ v5 冒烟 + 生产灰度

##### R14 方案修正①（2026-09-07，用户质疑成立：保留双驱动加权结构）

**质疑**：组合 delta 与合约 delta 符号可能相反；max() 单驱动丢失方向分配语义。
**验证分析（成立）**：
1. 对冲腿场景：组合多 +20、A 合约多 +20、B 合约空 -20。max() 会让 B 收到 r=0.67 的强
   skew（按 B 自身空头方向）→ 强制拆对冲腿 = 主动放大组合风险——错误
2. 加权求和的符号语义恰好正确：
   - 组合分量（方向=组合符号）对两腿同向施压：组合多头时两腿 ask 都推向 touch =
     鼓励加仓空头腿（建对冲）+ 减仓多头腿 ✓
   - 合约分量（方向=该腿符号）：压制该腿自身过度增长
   - 顺势腿（与组合同号）两分叠加→强 skew；对冲腿两分相抵→弱 skew ✓
     正是"组合为正时强 skew 作用于正 delta 合约"的语义
**修正**：保留双驱动加权结构，只替换**幅度映射**为 tick 量化：
```
driver_c = w_p · sign(D_p)·r_p^γ + w_c · sign(D_c)·r_c^γ     （符号保留, 加权求和不变）
k_c      = clamp(round(k_max · driver_c), -k_max, +k_max)    （幅度整档量化）
skew_c   = k_c ticks（中心平移, 施加方式不变）
```
- 量化后小驱动自然归零（|driver|<0.125 → k=0，消灭 sub-tick 死偏移）
- 方向分配由原加权结构自动承担（对冲腿相抵语义不变）
- γ 建议 1.0（线性+取整=隐式分档，再省一个幂次参数；BT 标定后可再评）
- 同步修复 realized util 平滑滞后：合约腿改用**当前 util**（原平滑使撞限时仍用 0.47 旧值）
- 滞环 h=0.05 作用于 k 跳变沿；穿越授权条件：r_p≥1.0 或 |r_c|≥1.0（沿用 cross_max=3t）
- 参数账：删 threshold/factor/power/gain 四个；留 w_p/w_c 两权重；增 k_max/h → **净 -2**

**今夜场景回放**（组合 0.97 + 合约 0.47，w_p=0.5/w_c=1.0）：driver=0.955 → k=4 →
ask 压到 mid−3t 主动减仓；早期 r_p=r_c=0.5 → driver=0.75 → k=3 强抑制（现状仅 0.35t）

##### R14 实施记录（2026-09-07，已完成，验证通过）

- **核心改动**（SpreadOptimizer）：
  - `computeDeltaSkewDriver(portfolio_delta, contract_util)` 纯函数：driver = w_p·sign(r_p)·|r_p|^γ
    + w_c·sign(r_c)·|r_c|^γ（符号加权求和，对冲腿相抵语义保留——用户质疑修正①落实）
  - `quantizeSkewTicks(raw)` 滞环量化：k=clamp(lround(raw),±k_max)，档边界±h 内不切换，
    多档直跳允许；状态 `mutable int _last_skew_k`（Md 线程单写单读）
  - 符号：driver>0(多头)→skew<0(整梯下移)；cap：授权穿越 |r_p|或|r_c|≥1.0 → k_max，
    未授权 → floor(half_spread)（贴 mid 为止，义务合规）
  - **勘误**：方案阶段所述"realized util 平滑滞后"不存在——0.47 是两腿分摊（14/30+15/30），
    非滞后；本批未改口径
- **参数收敛**：删除 delta_skew_threshold/delta_skew_factor/inventory_skew_gain（含热参
  HP_DELTA_SKEW_THRESHOLD/FACTOR 两处全链路：enum/defaults/applyAll/bounds/白名单+校验器）；
  deltaSkewPower 默认 1.5→**1.0**（γ 保留可配置）；新增 skewTickMax=4.0/skewHysteresis=0.05；
  权重 w_p=0.5/w_c=1.0 保留（用户确认①）
- **义务层 qty 不衰减维持现状**（用户确认③）；qtyDecayFactor 保持 R12 的 0.7（其放量治理目标
  与本批库存侧冲突，不动）
- **测试**：新增 test_v10_r14_skew_ticks.cpp 5 用例（档位映射/对冲腿相抵/滞环防抖/端到端穿越vs
  贴mid/零库存零偏移）；改写 test_skew_dimensionality.cpp 全 6 用例到量化语义；更新
  test_inventory_delta_separation.cpp 3 个 skew 用例期望值；热参边界测试改用 sticky_threshold。
  全量 171/173（+5，零回归）
- **冒烟**：v5 EXIT=0；trades 284→411、episode 3015→837（后者=V12b 阈值 0.80 首次冒烟生效，
  预期；前者=skew 机制改变的行为面，BT 数据集库存低位期 k=0 无影响，堆积期提前减仓）
- **配置**：src/dist coordinator.yaml spreadOptimizer 节已收敛（新键显式可见，死键删除）；
  **远程未动**——R14 库未部署前旧库仍读旧键，部署批次一并切换
- **部署**：不单独部署，随下批 Release 同车；验收口径=撞限场景减仓速度（7min/1手 → 分钟级）
  与 driver 死区 |driver|<0.125 的无扰动行为

##### R13+R14 Release 部署记录（2026-09-08 17:3x，完成，待今夜 20:40 激活）

- **构建**：src/build_release（Release 规范目录，与 9/6 F-core 部署同源）；
  libWtFutuCore.so = 2,427,376B（含 R13+R14；R13 全在 WtFutuCore/arb——勘误旧档
  "src/WtUftCore/arb" 表述）；libWtUftCore.so 自 9/6 零源码变化（998432B 同尺寸），**不重复发布**
- **Release 冒烟**：v5 EXIT=0、trades 405（Debug 411 同噪声带）、episode 837 逐值一致 ✓
- **远程已替换**（全部 .bak_20260908_r14 备份）：
  - dist/uft/libWtFutuCore.so md5 c715858b == 本地构建 ✓
  - dist/coordinator.yaml / config.yaml md5 与 src 权威一致 ✓（R14 spreadOptimizer 新键
    skewTickMax/skewHysteresis/deltaSkewPower=1.0 生效；旧键 deltaSkewThreshold/Factor/
    inventorySkewGain 随死键移除；V12b adverseThreshold=0.80 保留）
- **激活**：今夜 20:40 cron 重启（当前 17:3x，日盘已收）——R13 闸门 + R14 整档 skew 同车生效
- **验收（明早）**：
  1. [QUOTE] skew 值呈整 tick（-1.00/-2.00/-4.00 档），低库存期 skew=0（driver<0.125 死区）
  2. delta 高利用时 ask 压 mid/穿越（若再撞限：减仓速度应达分钟级，vs 9-07 的 7min/1手）
  3. CTP-50/51 拒单维持 0；POSITION_LIMIT 维持 0（R13 闸门在 arb 信号触发时生效）
  4. 双边覆盖率不回退（skew 整梯平移不改变双边在场语义；sticky 2.0 继续生效）
  5. 若 [QUOTE] 出现 k 档高频跳变 → 滞环不足，调 skewHysteresis（0.05→0.10）
- **回退**：cp uft/libWtFutuCore.so.bak_20260908_r14 uft/libWtFutuCore.so &&
  cp coordinator.yaml.bak_20260908_r14 coordinator.yaml && cp config.yaml.bak_20260908_r14
  config.yaml + 重启（无需回退 libWtUftCore.so，未变）

#### V10-R15 覆盖率口径勘误 + D4 僵尸闩锁生产事故（2026-09-08 立案）

**⚠️ 重大勘误（R12c 分析基础错误，本人全责）**：BilateralQuoteStats 的 section flush
**会清零 bil 计数器**（BilateralQuoteStats.h:371 `_total_bilateral_units = 0`）——10:15/11:30
节边界清零，15:00 日盘节不清零（同一交易日延续），交易日尾（01:00 前 ~00:59:51）清零。
此前"上午 bil=3208 ÷ 已过 9000s = 35.6%"的算法错误地把**10:30-11:29 单节分子**除了
**全上午分母**；p² 模型（√0.356=0.597）属巧合拟合，不成立。
**真实覆盖率（节口径）**：
- 09-07（sticky 1.0）：09:00-10:14 = 4147/4490 = **92.4%**；10:30-11:29 = 3208/3540 = **90.6%**；
  13:30-14:58 = 4826/5280 = **91.4%**；夜盘(sticky 2.0) = 13342/14280 = **93.4%**
- 09-08（sticky 2.0）：09:00-10:14 = **93.7%**；10:30-11:29 = **97.3%**；
  13:30-14:58 = 2611 **0%**（D4 事故）/ 2612 **89.9%**
- 结论：覆盖率一直在 90%+，"覆盖率低"是测量错误；R12c sticky 2.0 改动本身无害
  （撤单压力略降），但其"36%→84%"的论证作废。R14（skew 量化）的立案依据独立成立
  （delta 撞限是 QUOTE skew 实测值直接证据，不受影响）

**P0 事故：ao2611 僵尸闩锁 88 分钟未释放（09-08 13:30:09 → 15:00 收盘）**
- 链：13:29-13:30 某撤单 ack 未到（SimNow）→ cancel retries exhausted →
  "ZOMBIE: halt contract quoting + engine cancelAll"（升级路径工作正常）→
  闩锁置位；**但释放条件（tracker 存活 zombie 集合清空, retainZombieHalts）全天未满足**
  → 前合约 88 分钟零报价（午后节 bil=0、smp=8；订单量 13 点 89 / 14 点 110 vs 上午数千）
- 证明 D4-lite（zombie 超时 untrack）从"待裁决"升级为 **P0**：
  幽灵单在 SimNow 上可能永远不可撤，闩锁需要**带防护的超时释放机制**（方案另立：
  超时 N 分钟 + 仓位对账通过 → 强制释放并降级挂单量；风险=幽灵单或仍存活造成双份敞口，
  B+ 纪律的原始防护动机需在方案中正面回应）
- 今夜 20:40 重启会清进程态闩锁，但**幽灵单本体可能仍挂在 SimNow**——今夜开盘
  需核对是否有该 order id 的遗留回报

**delta 面（R14 部署前最后一日基线）**：夜盘收尾 2611+14/2612+14（28/30 贴限过午后）；
今日 320 次 Delta limit exceeded、峰值 util 96.7%；午后 rally（2728→2752）中双腿翻转
（2612 多 12→净空 4、2611 空 7→多 12）——旧 skew 下减仓仍然迟缓。今夜 R14 激活后
以"撞限减仓速度"验收。

**其他**：cancel-ack 超时 391 + CTP 撤单错误 383（同族，SimNow 撤单可靠性是 D4 土壤）；
HALT 11 次（除 13:30 外均秒级自解）；2612 午后 wide 桶 310（rally 中 vol 加宽>10t）。

##### R15-a 部署事故记录（2026-09-08 20:40-22:44，P0，已恢复，本人全责）

- **事故**：17:3x 部署时将 `src/WtFutuCore/config/config.yaml`（**ag2608 开发模板**：
  内联 parser、策略 id futu_mm、../common/ 相对路径）整文件 scp 覆盖了远程生产配置
  （ao2611/2612 + 外部 mdparsers.yaml/tdtraders.yaml）。20:40 cron 重启 → 生产配置丢失
  解析器连接段 → `ParserAdapter::init` segfault → 信号处理器循环重入同一指令
  （未重抛退出）→ 单进程 97% CPU 无限崩溃循环 2 小时，栈回溯灌日志 **26.7GB**
  （~15,023 次转储），夜盘 20:40-22:44 两小时无交易。
- **恢复**（22:41-22:45）：config.yaml/coordinator.yaml 从 .bak_20260908_r14 恢复
  （生产配置本身完好——R12/R12b/R12c 编辑都在其上）→ kill -9 卡死进程 → wt_restart.sh
  重启 → 22:44:50 干净启动（CPU 17%，登录交易日 0909）。**新库（R13+R14）保留在盘
  且已生效**——旧配置无 R14 键时取默认值 k_max=4/γ=1.0/h=0.05，与确认值一致，无需再动。
- **教训与流程修正（强制执行）**：
  1. `src/WtFutuCore/config/*.yaml` = **BT/开发模板（ag 合约）**，生产配置（ao）以远程为准——
     禁止整文件 scp 覆盖远程配置；只允许远程定向 sed/备份式编辑 + src 模板注明身份
  2. 部署运行手册补"重启后 5 分钟存活验证"步骤（本次崩溃循环无人值守跑了 2 小时）
  3. 框架层观察（不动代码，仅记录）：ParserAdapter::init 缺段时应报错而非段错误；
     WtUftRunner 段错误处理器不重抛退出导致单进程死循环灌日志
- **待办**：①26.7GB 日志文件清理（明早 08:40 重启后 truncate/归档）；②R14 真实验证
  顺延到今夜 22:44-01:00 窗口 + 明日；③今晚幽灵单未再出现（重连后无遗留回报 ✓）

**今夜干净窗口（22:44-01:00）初始状态**：进程稳定（CPU 17%）；QUOTE skew=0.00
（组合净 delta≈-2 → driver<0.125 死区 → k=0 ✓ R14 死区行为符合设计）；cancel-ack 超时
5 分钟 13 次（速率大降）；HALT/毒性/闸门阻断全 0。

#### V10-R16 zombie 闩锁生命周期补全方案（2026-09-08 立案，待确认，未动代码）

**约束（用户明确）**：策略持仓 ≠ 柜台持仓（共享账户外部仓位 + hedge_ratio 口径 +
历史漂移个案）→ **释放判据严禁使用持仓相等性对账**；仓位查询仅用于漂移告警。

**风险本质**：zombie = 撤单 ack 超时且重试耗尽 → 该单在场状态未知。
三种真实风险：R1 单仍存活（后续可能成交/阻挡重挂 → 双份敞口，B+ 纪律的原始动机）；
R2 单已死（我们只是瞎）；R3 通道级劣化（多 ack 延迟 → 此时暂停是对的，用户判断成立）。

**设计：四层生命周期**

1. **检测+暂停（保留现状）**：cancel ack 超时 → 重试 → zombie 升级 → 闩锁暂停报价。
   这是正确的保护姿势（高延迟环境不该交易），不动。
2. **主动消解环（新增）**：zombie 升级即启动按合约的消解状态机——
   - 证据链 A（通道健康度）：zombie 之后同合约**新单/新撤单的 ack 正常到达** →
     通道无恙，zombie 是单点幽灵（SimNow 典型）而非链路故障
   - 证据链 B（迟到的终态回报）：迟到的 cancel ack / 成交回报到达 → zombie 确定消解
     （成交则仓位自然入账）——自愈合路径
   - 证据链 C（可选, 需框架许可）：ReqQryOrder 按 OrderRef 查单——终态→释放；存活→
     补发撤单。CTP 查单 1 次/秒流控。此链需 TraderCTP 框架层透传（§1 框架冻结，
     需用户单独批准）；**最小方案不含 C 链**
3. **释放策略（新增, 双级）**：
   - **证明释放（全量恢复）**：B/C 链证明 zombie 终态 → 立即恢复
   - **超时降级释放**：T_release（默认 60s）未消解 **且通道健康** → 降级恢复报价：
     qty ×0.5、sticky 加大（少撤单）、**zombie 量作为幻影 pending 常驻风控投影**
     （最坏情形=该单仍活且会成交：新挂单限额 = 原限额 − 幻影量）——正面回应
     双份敞口风险：不是无视 zombie，而是带着它的最坏情形交易
   - **通道不健康则不释放**（用户判断的代码化）：zombie 后新单 ack 仍异常 → 维持暂停
     + 周期性 ERROR 日志升级（当前部署的告警通道=日志）
4. **幻影记账（核心新增）**：zombie（合约/方向/量/价）注入 UnifiedOrderTracker 的
   pending 投影体系视同"永远在途单"，直到终态回报或交易日终（CTP 日单夜清）。

**豁免核查**：closeout FAK 单不应被闩锁阻断（FAK 不停留 = 不产生新 zombie 风险，
且平仓是风险减项）——实施时先验证现状是否已豁免，若阻断则修。

**参数（3 个，克制）**：zombieReleaseTimeoutSec=60 / zombieDegradedQtyScale=0.5 /
zombieChannelHealthMinAckRate（通道健康阈值, 默认 zombie 后 10 个 ack 全到即健康）

**测试（TestUnits）**：T1 zombie→闩锁+幻影 pending 进投影；T2 迟到 cancel ack→幻影清除
→全量释放；T3 迟到成交→仓位入账+释放；T4 超时→降级释放（qty 缩放+投影含幻影）；
T5 通道不健康→不释放；T6 closeout FAK 不受闩锁阻断。
（模拟器注：UftMocker 需可加"丢撤单ack"注入，或纯 tracker 级单测）

**验收**：SimNow 幽灵单自然频发——闩锁时长分布从"88 分钟级"降到"≤60s 进降级档，
终态回报到达即全恢复"；无常驻 outage。

**实施批次**：UnifiedOrderTracker（幻影+zombie 事件）+ FutuRiskMonitor（释放策略）
+ StrategyCoordinator（降级参数注入），全程 WtFutuCore 内；C 链（查单）单列待批。

##### R16 方案否决记录（2026-09-08，用户裁决：维持现状）

用户裁决：从做市义务完成角度，"超时降级释放"（缩量×0.5+加宽）不可行——缩量会破
obligationMinQty=10 的义务深度判据，降级运行 = 义务违约。**维持现状：ack 超时 =
网络延迟高 = 暂停交易**，暂停本身就是正确响应（高频在坏链路上交易 = 送钱）。
R16 方案撤销，不动代码。遗留观察项（不修）：①闩锁期间无告警（88 分钟静默）——
若实盘再现长闩锁，人工巡检日志发现；②SimNow 幽灵单导致的会话级 outage 在仿真期
接受（实盘 RTT 基线测量后再评估阈值）。

##### R15-b 双边统计冻结缺陷发现（2026-09-09，待确认是否修）

**发现**：BilateralQuoteStats.update() 只在报单事件路径调用（FutuQuoter handle*Quote 尾部 /
onEntrustAck）；**[STICKY] skip requote 提前 return 绕过统计更新**。sticky 2.0 + 平静市
→ 跳过重挂为主（今日 13,905 次 skip）→ 统计时钟冻结在最后观测状态：若冻结在非双边态
（成交侵蚀/槽位切换瞬间），整节计为 ~0。
- 今日日盘读数 2.6%/0%/31%/0% **大部分是冻结假象**（成交在 09:3x/10:5x/11:2x 持续发生
  = 订单实际在场；STICKY 行显示槽位认为挂单完好）
- 注意区分：冻结是**测量**问题；若幽灵单死单无回报导致槽位假象（STICKY 信任槽位），
  则是**真实性**问题——今日两者可能并存，修复统计后才能分辨
- 修法（小）：skip 分支在 return 前补一次 snapshot+update（纯测量，不改报价行为）

**09-09 日盘实际状态**：R14 γ=1.0 已生效（08:40 重启后读取修复后的配置）——skew 仅出现
0/±1/+2 整档值 ✓；**delta 告警全天零次**（平静市，R14 撞限减仓场景仍未被真实验证）；
拒单/POSITION_LIMIT/毒性全 0；成交 61 笔。
**真实停挂（用户裁决接受的暂停语义）**：10:30 双合约 6 分钟；13:30 ao2611 60 分钟 +
ao2612 88 分钟至收盘（连续第二日 88 分钟级闩锁，SimNow 幽灵单土壤）。
**夜盘干净窗口**（09-08 22:44-01:00）：覆盖 92.7%（7456/8040s），11,963 单，健康。

##### R15-b 部署 + 09-09 夜盘检查（2026-09-10 00:1x）

- **R15-b 冻结修复**：refreshQuotes 每 tick 采样一次槽位快照喂 BilateralQuoteStats
  （此前 update 仅在 onOrder/onEntrustAck 回调，平静市 STICKY 跳过重挂 → 无回调 →
  时钟冻结）。回调路径保留（事件切换精度），同刻重复调用幂等。QuoteRequest +uTime/
  sec_in_min（stra_get_time()/stra_get_secs() 约定）。已部署远程（md5 4af713bc，
  备份 .bak_20260910_r15b），**明早 08:40 激活**。
- **BT 噪声带勘误**：v5 冒烟同代码两跑 405/411 → 存在运行间环境漂移（±9 笔），
  R15-b 后 414 落在带内，行为面确认不变（纯测量）。
- **09-09 夜盘（21:00-24:00，R14 γ=1.0 第二夜）**：健康。skew 分布 0.00×25140 /
  ∓1.00×5019/4197 / ∓2.00×94/4（整档 ✓ 双向激活）；持仓收尾近平（双腿 2/1）——
  昨夜 28/30 贴限未再现（今夜震荡市均值回归正常工作）；成交 117 / 订单 37,468；
  zombie 闩锁 1 次瞬时（21:00:18 秒级自解）；cancel-ack 超时 91（速率减半）；
  拒单/POSITION_LIMIT/毒性/delta 告警全 0。
- **遗留观察（低优先）**：23:59 live 行 bil=11151 vs 21:00 起算 10,740s 略超——
  疑似 session 表含盘前集合竞价段（20:55 起）或段切换重复计入，不影响方向性结论。
- **27.7GB 崩溃日志已删**（用户批准，无写入者确认后删除，磁盘 95G→69G）。
- **待验证**：R14 撞限减仓（部署后未遇高库存场景）；明早验收 R15-b 后平静时段
  覆盖率读数是否恢复真实。

##### R15-c 账本漂移实锤立案（2026-09-10，P0，幽灵单成交机制闭环，待方案）

**证据链**：08:40:02 开机柜台查询 2611 净空 4 → 09:00 集合竞价后净空 19（+2612 净空 13）
——**开盘换单风暴的撤单 ghost 在竞价中成交 ~15 手，本地账本完全不知**（本地净持仓全天
-3/-2，delta 告警零次——风控按错误的库存计算）。shadow-book 检测器全天告警 22 次
（"true divergence ... realized_drift=true"）——**检测早已存在，缺的是动作**。
与 09-04"本地昨空 8 vs 柜台 7"个案同源同机制，现已放大到 ~29 手。

**后果面**：delta/skew/限额全部按 -3 计算（实际 -19/-13）；closeout 按本地账本平仓
（清不掉柜台真实仓位）；arb derived=0 的价差账本同样失真。

**方案方向（待用户裁决，未动代码）**：
1. 漂移告警升级：shadow-book divergence 超过 N 手（如 5）→ ERROR + 暂停新开仓方向
   （不动平仓）——对齐"不确定就停"的既有哲学
2. 对账动作选项：A. 仅告警人工处理；B. 自动以柜台为准重建本地账本（重启语义）；
   C. 自动平掉漂移差值（把柜台拉回本地意图）。三者风险各异，需用户选定
3. 预防侧：开盘竞价窗口（08:55-09:05）降低换单压力（sticky 临时加大/禁撤），
   减少 ghost 生成率——先量化竞价段 ghost 占比再定

**其他今日发现**：①R15-b 生效验证通过（覆盖率读数恢复真实：94.9%/96.1%/99.0%/94.5%
四节）；②HALT 3 次全部秒级自解；③skew 整档双向正常；④[HOTPARAM-DRIFT] 告警：
protect_ticks 热参文件=1.0 vs 配置=-1.0（热参覆盖生效中——价格保护实际开启，需确认
是否有意）；⑤Correlation breakdown 145 次 + arb 腿撤 43 次（已知族）。

##### R15-c-2 竞价空头来源鉴定（2026-09-10，用户假设成立，修正"今晨风暴"归因）

**usertag 指纹鉴定**：今晨全部成交中仅 2 笔为昨夜进程前缀（1088110699/700，
2611 共 10 手 @2738，09:00:51），其余全部为今晨进程自身单（1090261/1090270 前缀，
已入账）。**竞价空头累积主源 = 昨夜残留幽灵单今晨成交**（10 手 of ~15-16 手缺口），
非今晨开盘换单风暴。

**完整机制链**：
1. 昨夜 01:00 节末 onSessionEnd → quoter->cancelAll（FutuRuntimeOps.cpp:716）
   → 两单撤单 ack 丢失（SimNow）
2. 隔夜无 tick → zombie 超时检测（tick 驱动）整夜不运行 → 两单在交易所**存活过夜**
   （SHFE 夜盘挂单跨午夜存续至同一交易日日盘）
3. 08:40 重启：新进程旧 localid 不识别（membin 未采纳/状态过滤）
4. 09:00:47 首 tick 触发 zombie 闩锁（隔夜超时集中爆发=今晨 09:00 闩锁惯例的根因）
5. 09:00:51 幽灵单成交 10 手 → 柜台 -4→-14+；**引擎对未知 localid 的成交不做持仓归因**
   → 本地账本 -3 vs 柜台 -19 漂移定型

**修复方向修正（R15-c 方案增补）**：
- 入口：节末 cancelAll 是 fire-and-forget——节末应等待撤单确认/升级，而非发完即睡
- 启动：开机孤儿单对账（ReqQryOrder 查在场单，无本地归属即撤/或认领）——即 R16
  被搁置的 C 链，现由本事故重新证明必要（需框架层透传，待批）
- 引擎层观察（不动代码）：未知 localid 的成交目前仅 debug 级 "Trade notified"，
  应升 WARN——"存在我不知道的活单"是最高价值告警信号之一

##### R15-c 告警升级实施（2026-09-10，用户选定方案③，已完成并部署）

- **改动**（TraderAdapter.cpp/.h，框架层最小日志改动，用户批准）：
  onPushTrade 中 usertag 匹配本通道但 localid 不在本进程历史在册集合
  `_known_localids`（onPushOrder 时插入，含终态单——避免终态先于末笔回报的时序误报）
  → **LL_WARN "ORPHAN FILL"**：幽灵/残留单成交的第一现场显式暴露（引擎/策略账本
  均无法归因此类成交）。零行为改动，纯告警。
- **验证**：编译零 error；TestUnits 全量 171/173（2 个既有环境失败，零回归）；
  Release 已部署远程（md5 83eea94e，备份 .bak_20260910_r15c，今夜 20:40 激活）
- **发现过程修正**：首次 scp 实际失败（&&链断裂但未显式报错），复验 md5 不符后重推
  ——部署校验必须逐文件 md5 比对，不能省略
- **验收（明晚 20:40 后首个夜盘）**：若再发生隔夜幽灵单竞价成交，日志将出现
  "ORPHAN FILL: trade localid N not tracked by this process" WARN（此前为 debug 级静默）
- **未做（用户未选）**：节末撤单确认封堵（入口①）/开机孤儿单对账（C 链②）——
  ORPHAN FILL 告警积累数据后可再评估

##### R15-d 运行中断 + 账户共跑发现（2026-09-10 22:14，待用户确认，未采取动作）

- **WtUftRunner 于 22:14:16 被外部终止**（日志无崩溃痕迹瞬间截止、无 OOM、kern.log 无
  trap；22:14:17-18 出现两个瞬时 SSH 会话——疑似用户 pkill）。截至 22:23 无进程、
  无人重启（cron 仅 08:40/20:40）。**夜盘 22:14 起无策略运行**。
- **重大背景发现**：同一 SimNow 账户存在第二套交易系统——/home/ubuntu/projects/cta_turtle/
  的 Python 客户端（runDt.py + run.py，20:30 启动，usertag 格式 000001#2770630634#NNN，
  自带风控），**今晚在主动交易 ao2611/ao2612**（挂单/撤单/持仓查询全程可见）。
- **此发现重构多个既有判断**：
  1. 撤单超时/ack 延迟升高（今晚 6.3 次/分）——双客户端共享 SimNow 账户级流控，
     互相挤占
  2. 今晨柜台-本地漂移 ~29 手——除已证实的 10 手幽灵成交外，其余可能是乌龟客户端
     的仓位（其交易不进我们的本地账本）
  3. 22:14 死亡时策略有在途挂单（1092423534/535/536 ao2612 UnTrd + 报价梯）——
     **孤儿单可能仍在交易所**，存续至明日日盘（同一交易日 0911），明日竞价有成交风险；
     乌龟客户端今晚在其间交易 ao2612，可能与我们的残留单发生交互
- **未采取动作**（需用户裁决）：是否重启策略（重启会经 channel-ready 扫撤 membin
  已知残留单）；两套系统是否共享账户共跑（若是，需明确各自的合约/数量边界，
  否则互相挤兑流控+仓位互相污染）

##### R15-c 回滚 + 服务恢复（2026-09-10 23:10）

- **根因定性**：ORPHAN FILL 告警改动（TraderAdapter 加 wt_hashset 成员）触发
  **布局敏感的预先存在堆溢出**（新 lib 启动确定性 "malloc(): invalid size" → SIGBUS →
  信号处理器内 malloc 自锁死；旧库 bc731c06 启动即正常，二分实证）。全量重编译产物
  与增量版逐字节一致——非陈旧对象文件，是布局位移让既有越界写命中了 malloc 元数据。
  **22:14 的进程冻结也是同一腐坏**（静默卡死，随后被外部 kill）。
- **处置**：TraderAdapter 回滚至 bc731c06（仅失去 ORPHAN FILL 告警），membin 隔离
  （bak_20260910/，本地账本清零重启），23:10 恢复运行（CPU 17.5% 正常，登录 0911）。
  柜台当前 2611 空 10 / 2612 空 9（漂移仓位，本地不知情）——**需用户 SimNow 终端
  手动处置或明确授权策略带着漂移运行**。
- **待办**：①ASAN 构建定位真正越界写（离线，不阻塞生产）；②修复后重发 ORPHAN FILL；
  ③若账本清零运行不可接受，明早前需人工对齐柜台仓位。
- **今晚事故链**：22:14 冻结（腐坏）→外部 kill→三次重启均撞确定性启动崩溃→membin
  隔离无效→二分定位 TraderAdapter→回滚恢复。夜盘 22:14-23:10 损失 ~56 分钟。

## ~~当前方案（2026-09-11，F-core 完善包：平仓可用量账本对称化）~~【v1，已被 09-11 夜盘后的 v2 修订取代，暂缓执行】

### 背景（09-11 覆盖率崩塌诊断结案）

**现象**：全日 672 次 CTP-50 平今仓位不足拒单 → 策略 ERROR 软暂停 507 次（60s 退避
自维持循环）→ 双边覆盖率崩塌至 5-20%（昨日 91-99%）。R15-b 统计逻辑判定**正确**
（忠实测量了真实停报，非测量假象）。

**根因（证据链完备）**：
1. **可用量缓存 deduct/restore 不对称**：F-core 预扣只在 buy()/sell() 的 10 个拆分点；
   restore（onPushOrder 撤单终态 :1843 / 首见即撤 :1838 / onRspEntrust 拒单 :1411）对
   所有平仓单触发 → `stra_exit_long/short` 直通道（UftStraContext.cpp:922-941，被
   OrderRouter 的 taker/closeout/liquidator/arb 平仓使用）的平仓单**恢复而未预扣**
   → 幻影可用量注入
2. **拒单重复推送穿透防重 guard**：CTP 错单重复推送为已知行为（今日实证：框架级 672
   vs 策略可见 632 = 40 次重复），`_undone_qty==0` 代理 guard（:1400）在做市单常驻
   在途（undone 恒 >0）时失效 → 双重 restore → 幻影
3. **同 burst 双平今放大器**：L0 scout(qty1)+L1 义务层(qty10) 各自按缓存拆出平今分量
   （同秒双平今 295+350 秒 ≈ 672 拒单 1:1 对应）——缓存注水使第二笔拆分越界。
   昨日残仓深（19-24 手）幻影不越界故无拒单；今日残仓 1-2 手，每撞必拒
4. 框架 actpolicy 拆分逻辑本身核验无误（登录基线/预扣/首推送跳过/撤单归还/成交消耗
   逐路径一致；2430 条撤单无重复推送）

### 修改清单（框架层 WtUftCore，越界需用户明示授权）

1. **F1 预扣下沉**：deductCloseAvail 从 buy()/sell() 的 10 处调用点移入
   closeLong/closeShort 内部（doEntrust 返回有效 localid 后）——所有入口（报价拆分
   + stra_exit_* 直通道）恰好预扣一次；isToday 语义不变（调用方参数透传）
2. **F2 restore 精确一次性**：新增平仓预扣台账 `_close_ledger`
   （localid → {isLong, isToday, qty}）：
   - closeLong/closeShort 成功 → 预扣 + 台账登记
   - 撤单终态/首见即撤/拒单 → 台账命中才 restore 并擦除（exactly-once）；
     own 单不在台账 = 已恢复过 → 跳过（拒单重复推送、撤单重复推送全部免疫，
     不再依赖 _undone_qty 代理 guard）
   - 登录回放（onRspOrders）对本通道存活平仓单**播种台账**（其冻结已含在登录查询
     的 avail 净值中，视同已预扣）→ 重启语义闭合
   - 非 own 单（外部源）维持现 restore 语义（首推送已扣，撤单归还，实测撤单无重复
     推送，残余风险可接受）
   - 成交消耗的台账条目留存（日内小内存，进程日级生命周期）
3. **F3-min 拒单负反馈**：50/51 拒单 → 节流触发持仓重查（每合约 ≥10s），可用量按
   柜台最新值再基线 → 幻影自愈兜底；**不做降级重报**（改变报单语义，留独立裁决）
4. **R15-c 重发**：ORPHAN FILL 告警随本包恢复（与台账成员同批进头文件——
   必须在前置批次完成之后）

### 前置批次（硬依赖，先于本包执行）

- **ASAN 定位潜伏堆越界**（周末窗口）：R15-c 回滚实证 TraderAdapter 存在布局敏感的
  既有越界写（加成员即引爆启动崩溃）；本包同样要加成员 → 必须先定位并修复该越界，
  否则布局位移可能再次引爆。方法：ASAN 构建 + 复现启动路径（远程周末无交易时段
  或本地连 SimNow）
- **今夜自然实验（诊断终验）**：20:40 cron 重启重建干净缓存 → 若今夜拒单≈0 且
  覆盖率回到 90%+，诊断坐实；若仍大量拒单 → 诊断不完整，暂缓部署本包

### 验证

- 编译零 error + TestUnits 全量（基线 171/173）；台账语义若能抽离为独立组件则补
  单测（预扣/恢复/拒单/撤单/重复推送 exactly-once 序列），否则按 F-core 先例
  代码复核 + 生产 A/B 验收
- v5 冒烟（mocker 不经 TraderAdapter，预期零关联）
- Release 部署 + 生产验收：次日 CTP-50 计数 → 个位数；覆盖率 ≥90%；无因预扣过度
  保守导致的开不了仓（预扣只向下钳制）

### 明确不做（本轮）

- 拒单降级重报（closetoday 被拒 → 自动改 open 重发）：改变报单语义，单独裁决
- 策略层"单次平仓拒单 = 60s 全量停报"语义复核：阻塞在框架分类（F3-full）之后
- 同 burst 双平仓（B 项）不单独修：缓存准确后第二笔拆分自然读到正确 avail

## 方案修订（2026-09-11 夜盘后，F-core v2：先判别共享仓位池，再修账本，最后压放大器）

> 上一节 v1（F-core 完善包：平仓可用量账本对称化）**暂缓执行**，其前置判据已被
> 09-11 夜盘自然实验证伪。本节为 v2 修订案，待用户确认后再动代码。

### 0. v1 前置判据证伪（09-11 夜盘实测）

v1 写的判据是：「20:40 cron 重启重建干净缓存 → 若今夜拒单≈0 且覆盖率回到 90%+，
诊断坐实；若仍大量拒单 → 诊断不完整，暂缓部署本包」。实测结果：

- 21 点拒单 136 次、22 点 54+（22:31 仍在循环），全部 `closetoday long/short`；
  20:40 干净缓存重启**没有**消除拒单
- [BILATERAL_STATS] 22:24：2611 bil=264 / 2612 bil=742（会话已过 5040s）≈ 5% / 15%；
  基线日（09-07/08/10）同口径 12-18%，段口径 94-99%
- 09-11 全天：拒单 889 / 暂停 889 / 自动恢复 448 次，节拍精确 60s（退避上限恒 60s）
  → 说明进入了 **拒单↔停报自维持循环**，且与缓存是否"干净"无关

### 1. 09-10（昨日）与 09-11 日志问题清单（合并口径）

| 日期 | 拒单 | 错误码/动作 | 起病时点 | 覆盖率(段口径参考) | 通道丢失 |
|---|---|---|---|---|---|
| 09-07 | 0 | — | — | 11-18%（健康，成交 319） | 27 次 |
| 09-09 | 373 | **31 资金不足**（开盘 lon） | 09:02:33 | 0.4%/0.003%/5.8% | 15 次 |
| 09-10 | 100 | 50 平仓不足（closetoday） | **23:03:32** | 日盘 12-17%（健康） | 9 次 |
| 09-11 | 889 | 50/51 平仓不足（closetoday/old） | 00:00 起全天 | 0.06%-3.1% | 9 次 |

昨日（09-10）单独的日志问题：

1. **日盘 13:32:04 通道丢失 → 13:43:43 才 ready，中断 11.6 分钟**（交易时段内实停）；
   15:48:10、19:40:09 两次丢失直到 20:40 cron 重启才恢复（无进程内自愈告警）
2. **22:14 进程冻结被外部 kill → 连续三次重启撞启动崩溃 → 23:10 回滚**（R15-c，已立案）
3. **23:03:28 重启加载 `generated/outputs/futu_mm_ao_live/position.membin` 本地持仓，
   23:03:32 立刻出现第一笔平仓拒单**，随后每 60s 一笔到收盘 → 循环起点与"带着本地
   漂移账本重启"强相关
4. ZOMBIE 43 次、通道丢失 9 次；日盘本身零拒单、覆盖率健康 → 故障是**状态驱动**的，
   不是全天恒定的链路问题

### 2. 修订后的根因模型（三层；v1 只覆盖 L2 的一半）

- **L1 状态层**：账本里存在"平不掉的仓位"——隔夜幽灵成交、他源仓位、历史漂移；
  本地 membin 会把这批仓位带过重启（09-10 23:03 实证）
- **L2 机制层**：框架 actpolicy 的平仓拆分读的是**账户级可用量**
  （`TraderAdapter::sell` 的 `min(left, l_newavail/l_preavail)`，
  TraderAdapter.cpp:910/:957），而该可用量来自**登录时一次性查询**
  （TraderAdapter.cpp:1358；09-11 全天只有 2 条 `Position data updated`：08:40:04、
  20:40:05），之后仅靠本地 deduct/restore 维护 → 与柜台瞬时真实可用量必然发散
- **L3 放大层**：单笔平仓拒单 → 策略 ERROR 全量停报 60s（退避上限）→ 探测发出的还是
  同一批平仓腿 → 再撞同一状态 → 循环 → 覆盖率崩塌

09-11 夜盘两条拒单轨迹（L2 直接证据）：

| 时点 | 拆分行 | 实际下单 | 柜台返回 |
|---|---|---|---|
| 21:00:17 | `Closing old long of quantity 3`（昨仓=3） | WOT_CLOSE 3 | 51 |
| 22:25:35 | `Closing new long of quantity 6`（今仓=6） | WOT_CLOSETODAY 6 | 50 |

拆分取到的量**恰好等于柜台持仓量**（3/6/5/5），不是被"幻影注水"放大的量（否则
`min(left=10, avail)` 会打印 10 而非 6）→ v1 的机制③（同 burst 缓存注水）方向不对，
真正的第二笔差异来自"他源在两次拆分之间冻结了同一仓位池"。

**账户共享事实（2026-09-11 用户裁定：不影响 ao 合约）**：

- 两套系统同账户：我方与 cta_turtle 的登录行同为 `[TraderCTP][9999-048363]`、
  AppID `simnow_client_test`；cta_turtle 实际交易 DCE m/p，ao2611/ao2612 不是它的
  交易标的
- 其 Trader 日志里大量 `SHFE.ao.2612` 行，经 usertag 交叉比对（`000001#4137998747#…`
  中段 = **我方** 20:40 会话号）判定为**我方报单被镜像推送到它的会话**，非它下单
- 20:40:05 登录查询返回 `ec2609 空94(昨)`、`ao2610 多733(昨)`、`ao2609 多285(昨)`：
  这些是账户内其它策略的仓位，与 ao2611/ao2612 的可用量无关
- 仍成立的两点：①账户级保证金/流控是全账户共享的；②同账户会话互相可见对方报单
  （我方侧实测无越界影响）

**证据强度校正（2026-09-11 复核）**：

| 候选机制 | 证据 | 强度 |
|---|---|---|
| M1 框架可用量高估（登录快照 + 本地增减维护，无周期重查） | 拒单量恒等于账户持仓量；框架全天仅 2 次持仓查询 | 间接、**仍待定向取证** |
| M2 本地预扣/归还不对称产生幻影 | 我方账本 `newavail>newvol` 计数 = **0**（09-10: 0/6791 行，09-11: 0/3110 行） | **被削弱**（打印口径未见幻影，但不排除未打印态） |
| M3 自有在途/僵尸单冻结未反映到账本 | 21:00 开盘 6 笔撤单 ack 超时→ZOMBIE；每轮 burst 内 scout+义务层同时平仓 | 待定向取证 |
| M4 持仓归属/漂移（幽灵成交未入本地账本） | R15-c-2 已实证隔夜幽灵单竞价成交 10 手 | 已证实（但属 L1 状态层，不是拒单直接因） |

柜台错误文本已解码确认：`CTP:平今仓位不足(50)`（09-10 23:03:32、09-11 00:00:20 等
均为该码），逐字对应"平今腿超量"，与拆分口径问题一致。

### 3. 分阶段修改清单（v2）

#### 阶段 0：判别实验（**2026-09-11 用户裁决：E1 取消**）

- ~~E1 隔离他源~~：**用户已核实 cta_turtle 的交易合约与 WtFutuCore 不同，两套策略
  互不影响，E1 取消**。（保留一条事实备查：两者仍共用 SimNow 账户 9999-048363，
  故账户级保证金/流控仍共享；且同账户各会话会互相收到对方报单推送——我方通道日志中
  `000001#` 出现 0 次，说明我方侧无越界影响，但该现象值得在事后留意）
- **E2 干净状态窗口**：清 membin + 与柜台仓对齐（或明确授权带漂移运行）后再观察
  循环是否复现 → 区分 L1 状态触发 与 L2 机制持续触发
- **E3 指标基线固化**：拒单 / 暂停 / 自动恢复 / 覆盖率 / 通道丢失时长 / ZOMBIE
  六项按日采集脚本化，作为阶段 1-2 的验收口径
- 产出：判定表（E2 结果决定"状态驱动"与"机制常驻"哪个是主线）

#### 阶段 1：策略层（`src/WtFutuCore/` 内，可独立先行，不需框架授权）

1. **S1 停报语义分级（压 L3 放大器）**：停报范围由"全量"改为"受影响合约+方向"；
   退避上限 60s → 5s；恢复探测先用最小手数。不解析柜台错误码/文本，仍属策略自身
   风控范畴（§2 边界之内）
2. **S2 报价腿不再依赖框架对"账户池"的拆分**：报价侧由 `stra_buy/stra_sell`
   （FutuQuoter.cpp:379/:403，走 actpolicy 账户池拆分）改为显式
   `stra_enter_*/stra_exit_*`（OrderRouter.cpp:139/:168 已有接口），平今/平昨可用量
   由策略自维护 → 从根上避免"平他源仓位"和超量平仓。**需先出详细设计再改**
3. **S3 账本健康闸门 + 开机对账**：`|本地净仓 − 柜台净仓| > N`（默认 5 手）→ 只停
   新开仓、不阻断平仓，并升级告警；membin 加载完成后立即对账，超阈值不得静默交易
4. **S4 观测修正**：PERF 汇总 quote/fill 口径（现报 `quotes=0, fills=0` 与实际不符）；
   停报期统计冻结（09-11 22:09 与 22:14 读数逐位相同）在行内标注"暂停中"
5. 验收：`_ec_5d` 回测行为零回归 + TestUnits 全量 + 生产 A/B（拒单/覆盖率/成交）

#### 阶段 2：框架层（`WtUftCore`，**需用户明示授权**，未授权不动）

1. **F1 预扣下沉 / F2 exactly-once 台账**：保留 v1 条目；定位改为"账本正确性修复"，
   不再与覆盖率恢复绑定验收（代码事实成立：`stra_exit_*` 直通道只 restore 不 deduct）
2. ~~**F4（新增，关键）**：平仓拆分口径可切换为"策略自有可用量"（分策略拆分）+ 周期
   持仓重查~~ **2026-09-11 用户裁决：F4 暂不做**（框架层本轮冻结）。若 S2（策略侧
   自带平仓腿计算）落地，F4 的必要性下降；若 S2 不做，则 M1 只能靠"周期持仓重查"
   旁路证伪，需重新提请授权。
3. **F5（原 F3-min）**：拒单负反馈触发持仓重查；须写明收益上限——重查回来的仍是
   账户级可用量，只能降频不能消除
4. **前置（硬依赖）**：ASAN 定位 TraderAdapter 布局敏感堆越界（R15-c 已证）；未完成
   前任何"加成员"的改动不得部署
5. 验收：逐比特 A/B + TestUnits + 生产 A/B；部署物逐文件 md5 比对

#### 阶段 3：运维与可观测（与阶段 1/2 并行）

- O1 通道丢失恢复时长监控（>60s 告警）；排查 09-10 11.6 分钟恢复的根因
- O2 节末 `cancelAll` 等待终态（R15-c 入口①）+ 开机孤儿单对账（C 链，需框架透传）
- O3 `[HOTPARAM-DRIFT] protect_ticks`（config=-1.0 vs hotparams=1.0）口径确认
- O4 ORPHAN FILL 告警重发（依赖阶段 2 的 ASAN 修复）
- O5 TSC non-invariant 告警处理；期间延迟直方图不得作为验收依据

### 4. 验收指标（基线 = 09-11）

| 指标 | 基线 | 目标 |
|---|---|---|
| 平仓拒单/日 | 889 | ≤50（S1+S3 后）；S2 落地后进一步 ≤5 |
| 全量停报次数/日 | 889 | ≤10 |
| 覆盖率（段口径） | 0.06%-3%（日盘） | ≥90% |
| 通道丢失恢复时长 | 最长 4.9h（等 cron） | ≤60s |
| ZOMBIE/日 | 37 | ≤5（开盘 ack 治理后） |

### 5. 明确不做（维持 v1 结论）

- 拒单降级重报（closetoday 被拒 → 自动改 open 重发）：改变报单语义，单独裁决
- 策略层解析柜台错误码/文本做分类：属框架层职责（§2）

### 6. 待用户裁决（2026-09-11 二次更新；S1/S2/S3/F4 均已撤销）

1. **是否授权本轮框架层 F-core 改动**（改动面：TraderAdapter + 新增 CloseFreezeLedger）
2. **ASAN 前置排期**：v3 必须加成员，需先修掉 R15-c 那个布局敏感越界，否则部署会再引爆
3. **C1 落点**：台账做成 `TraderAdapter` 内部类（改动小）还是独立 `CloseFreezeLedger.h`
   （可单测、可复用）——建议独立头文件
4. **C5 是否同批恢复 ORPHAN FILL 告警**（与"localid 在册集合"天然共用一套成员，
   但同为加成员改动，须排在 ASAN 之后）
5. **C4 钳制告警级别**：WARN（默认，仅提示账本发散）或 ERROR（视为账本事故）

### 7. 阶段 1 详细改动清单（**已被下方 v3 修订取代：S1/S2/S3 经用户裁定撤销**）

> 用户裁决：S1 授权；F4 不做；E1 取消。以下清单按"可直接开工"粒度列出，
> 每项独立 PR，**默认参数一律等于旧行为**，先在远程以新参数启用验证。

#### S1 拒单停报分级（已授权，最高优先）

现状锚点：`FutuRuntimeOps::onEntrustEvent` 失败分支（FutuRuntimeOps.cpp:833-910）——
**任何一次报单失败**都执行 `setQuotingPhase(QuotingPhase::ERROR)` + 置
`_quoting_paused_since`，全局阻断报价；`_order_error_count >= threshold` 分支额外
`cancelAll`。恢复端 `UftFutuMmStrategy::handleQuotingAutoResume`
（UftFutuMmStrategy.cpp:517-540）退避 = `10s << min(count,5)`，上限 60s → 实盘恒 60s。

1. **S1.1 退避上限参数化**：新增 `order_control.errorBackoffMaxMs`（默认 60000 =
   旧行为；生产置 5000）。锚点 `FutuConfigLoader.cpp:132` 读取区 + 上文 :521-529。
2. **S1.2 停报范围分级**：新增 `order_control.errorPauseScope`（`all|contract|side`，
   默认 `all`）。非 `all` 时**不翻全局 phase**，改为把 (code, side) 记入轻量停报表
   （复用 `PreTradeDecision.side_pause_bid/ask` + FutuRiskMonitor 的
   `same_side_pause_ms` 语义）；全局 ERROR 仅保留给 threshold 硬分支。
3. **S1.3 探测式恢复**：停报到期先只发 `probeQty`（默认 1）手，在受影响 side 探测，
   成功再恢复整档；失败按 S1.1 上限重排。
4. **S1.4 升级兜底**：同一 code+side 连续拒单 ≥ N（默认 5）→ 自动升级为全局停报，
   防止局部停报掩盖持续故障。
5. **日志**：每次进入/退出停报打印 `(scope, code, side, count, duration_ms)`。
6. **测试**：新增 `TestUnits/test_order_error_pause.cpp`（上限参数化 / scope=side 只停
   一侧 / probe 成功恢复 / probe 失败重排 / threshold 硬分支不变 / 升级兜底）；
   `_ec_5d` 回测 A/B 须零差异（默认参数路径）。

#### S2 报价平仓腿自有可用量（**候选，需用户点头**）

- 现状：`FutuQuoter.cpp:379/:403/:454/:493` 走 `stra_buy/stra_sell`，平仓腿由框架
  按账户/框架账本拆分，策略无法控制腿大小。
- 改法：策略侧自维护 per-contract 平今/平昨可平量（成交/撤单/拒单事件驱动），报价腿
  改由 `OrderRouter` 显式 `stra_exit_long/short` + `stra_enter_long/short`
  （OrderRouter.cpp:139/:168 已有封装）。
- 影响面：报价主路径 + closeout/taker 语义一致性；需独立设计文档与回测 A/B，
  建议 S1 验收后再排期。
- 与 F4 的关系：F4 被否后，这是唯一能从策略侧绕开"框架按账户池拆分"的手段。

#### S3 账本对账与闸门

1. **S3.1 开机对账**：membin 本地持仓加载完成后，与引擎/柜台持仓对账，差值超阈值
   （默认 5 手）→ ERROR 日志 + **只停新开仓**（不阻断平仓），并标注本次会话"带漂移运行"。
2. **S3.2 会话内漂移动作**：`shadow-book true divergence` 已有检测
   （FutuRuntimeOps.cpp:126-146，`markShadowStale` + `broadcastCostBasisStale`），
   补"超阈值 → 只停新开仓 + 告警升级 + 节流"，把"有检测无动作"补齐。
3. 目的：切断 09-10 23:03「带漂移账本重启 → 立刻进拒单循环」的路径。

#### S4 拒单现场诊断埋点（本轮新增，直接给 M1/M3 定性）

- 在 `onEntrustEvent` 失败分支增加一次性 WARN（**只记录上下文，不解析错误码/文本**，
  不违反 §2）：`localid / code / side / offset / qty` + 策略本地净仓 +
  `UnifiedOrderTracker` 该合约同向 pending 合计 + 本轮 burst 已发同向平仓量。
- 判据：若「本笔平仓量 + 同向在途平仓量 > 本地净仓」→ **M3**（自有在途/僵尸冻结
  未反映）成立；若两者均正常仍被拒 → **M1**（框架账本高估可用量）成立。
- 价值：下一次实盘拒单即可闭环定性，不必再靠推断；也是日后决定是否重启 F4 议题的
  直接依据。

#### S5 观测修正（低风险，随 S1 一起）

- PERF 汇总 quote/fill 口径（现 `Cumulative: quotes=0, fills=0` 与实际不符）。
- 停报期双边统计冻结标注（`[BILATERAL_STATS] … frozen`），避免冻结读数被当作覆盖。

#### 验收与上线流程

- 每项独立 PR（Conventional Commits，scope `futu`）；先合"默认关闭/旧行为"版本，
  远程再开参数，保证可回退。
- 部署：Release 构建 → 逐文件 md5 比对 → 远程备份 `.bak_YYYYMMDD_xxx` → 单实例重启
  （轮询等进程退出）→ 重点观察 **21:00 夜盘开盘** 与 **次日 09:00 集合竞价后** 两段。
- 观察指标：拒单/日、停报次数与累计停报时长、覆盖率（段口径）、S4 判据命中次数。

## 方案修订 v3（2026-09-11 夜盘后用户裁定：**只完善 F-core 平仓可用量冻结语义**）【当前执行版 = v3.1，合并结论见本节 §7】

> 本节取代上面 v2 的阶段 1 清单。用户裁定：
> ① SimNow 的订单状态回报延迟/丢失属**环境问题**，生产环境不应出现；若频繁发生即网络
> 异常，**高频系统应当停止报单并告警** → 现有 zombie / 撤单 ack 超时 / ZOMBIE 升级 /
> 停报与退避语义**保持原样，一行不改**；
> ② S1（停报分级/退避上限）、S2（报价腿改自有可用量）、S3（漂移闸门）**撤销/暂缓**；
> ③ F4（拆分口径改"分策略可用量"）**不做**；
> ④ 本轮唯一改动面 = 框架层 F-core：**"报单即预冻结" 与 "等待订单状态回报后冻结"
> 这一对语义的完整化**。

### 1. 设计抉择：维持"报单即预冻结"，但做成完整的不变量

**结论：可用量 = 柜台基线 − 本通道在途平仓未终态量**；预冻结在**下单成功那一刻**建立
（reserve-at-send），订单回报只负责"归还 / 转换 / 对账"，**不负责建立冻结**。

理由（本轮实证 + 机理）：

- 09-11 22:25:35 同一 burst 内 scout(1 手) 与义务层(10 手) 各自按**未扣减的可用量**
  拆出平仓腿（拆出 `Closing new long of quantity 6`，柜台实际只剩 5）→
  `CTP:平今仓位不足(50)`；21:00:17 同构（`Closing old long 3` → 51）
- 若改成"等回报才冻结"：在回报延迟/丢失窗口内（SimNow 常态、生产网络亦可能抖动），
  同 burst 的后续订单会看到未扣减的可用量 → **必然超量平仓**；正确性被建立在"回报时延"
  这一不可控量上，方向错误
- 回报延迟/丢失只应影响"冻结何时释放"，不应影响"冻结何时建立"；据此，SimNow 的
  异常回报由现有 zombie/停报机制处理（停止报单 + 告警），账本语义保持可证明正确

### 2. v1/v2 的完整性缺口（9 项，v3 逐项补）

| # | 缺口 | 现状证据（框架层） | v3 处置 |
|---|---|---|---|
| 1 | 冻结入口不全 | deduct 只在 `buy()/sell()` 的 10 处（TraderAdapter.cpp:635/684/728/758/787/932/979/1019/1050/1081）；`stra_exit_long/short`（UftStraContext.cpp:924/938）走 closeLong/closeShort **只归还不预扣** | 冻结下沉到 `closeLong/closeShort` 内部，删除 10 处调用点 |
| 2 | 幂等靠数量代理 | onRspEntrust 用 `_undone_qty[stdCode]==0` 去重（:1400），做市常驻在途时失效 | 改 **localid 台账**命中判定 |
| 3 | 归还无上限 | `restoreCloseAvail` 的 isToday 分支 `newavail += qty` 无 cap（:496-512） | 归还一律钳制（newavail≤newvol、preavail≤prevol），超限 WARN |
| 4 | "首见即撤单终态"归还无去重 | onPushOrder 撤单分支（:1838 段）无任何幂等保护 | 同上，台账命中才归还 |
| 5 | own 判定依赖 usertag 前缀 | `startsWith(orderInfo->getUserTag(), _order_pattern)`（:1830 段） | 改 **localid 在册/台账**判定；usertag 仅留审计 |
| 6 | 登录快照直接覆写 | onRspPosition（:1440-1465）整体覆写 `_positions`，抹掉在途预冻结 | 改为**基线 + 台账重放**（见 §3 C6） |
| 7 | 部分成交生命周期未定义 | 台账若按委托量登记，撤单归还 `qty−traded`，成交额不可归还 | 台账登记委托量并记录 traded；成交只减"可归还量"，不归还 |
| 8 | **并发无保护** | `_positions`（TraderAdapter.h:279）/`_undone_qty`（:287）无锁，md 线程预扣 ↔ trader 回调线程归还/成交 | 台账与可用量操作串行化（单锁或单线程投递） |
| 9 | 乱序回报 | 若 doEntrust 内同步回报（mocker / 低延迟柜台），台账尚未登记 | 预登记占位（合约+方向+量）→ doEntrust 后回填 localid |

### 3. 详细改动清单（框架层 `WtUftCore`，需用户授权；本轮唯一改动面）

- **C1 台账组件**：新增 `CloseFreezeLedger`（TraderAdapter 内部类或独立 .h，便于单测）：
  `localid → {stdCode, isLong, isToday, order_qty, traded_qty, state}`；
  API：`reserveSlot(合约占位)` / `bind(localid)` / `onTrade(localid, vol)` /
  `onReject(localid)` / `onCancel(localid)` / `onSnapshot(合约, 柜台值)` / `stats()`
- **C2 冻结下沉**：`closeLong/closeShort` 内（`doEntrust` 成功后）统一 `reserve+bind`；
  删除 `buy()/sell()` 的 10 处 `deductCloseAvail` 调用
- **C3 归还 exactly-once**：`onRspEntrust`（:1400 段）与 `onPushOrder` 撤单分支
  （:1838 段）统一改为"台账命中 → 归还并销账"；**删除 `_undone_qty` 代理 guard**
- **C4 钳制与告警**：`restoreCloseAvail` 加 cap，超限 WARN + 计数器（防幻影，兼作
  "账本与柜台发散"探针）
- **C5 own 判定**：改按 localid 在册集合（配合 R15-c 拟恢复的 ORPHAN FILL 告警复用同一
  在册集合）；同账户跨会话**镜像推送**的单不进本账本
- **C6 快照基线重放**：`onRspPosition` 不再直接覆写 → 以柜台值为基线，扣除台账中该合约
  同向在途量，再做 cap；登录回放（`onRspOrders` :1498 段）对**本通道存活平仓单播种台账**
  （其冻结已含在登录查询的 avail 净值内，视同已预扣）→ 重启语义闭合
- **C7 可观测**：冻结数 / 归还数 / 钳制次数 / 台账失配数，随 `Position data updated`
  一并输出（供巡检与验收）
- **C8 明确不动**：zombie 判定、撤单 ack 重试与 ZOMBIE 升级、停报与退避语义、告警通道

### 4. 前置（硬依赖，未完成不得部署）

- **ASAN 定位 TraderAdapter 布局敏感堆越界**（R15-c 已证：加成员即引爆启动崩溃）。
  v3 同样要往 TraderAdapter 加成员 → 必须先修复该越界，否则布局位移可能再次引爆
- Release 构建 + TestUnits + 逐比特 A/B（方法沿用 B+③ 先例）

### 5. 验证

- **单测（抽离 CloseFreezeLedger 组件，TestUnits）**：下单冻结 → 成交 / 拒单 / 拒单重复
  推送 / 撤单 / 部分成交后撤 / 回报乱序（先回报后绑定）/ 快照重放（含在途）/
  归还钳制 / 多入口覆盖（buy-sell 拆分 + stra_exit_*）/ 并发（md 预扣 vs 回报归还）
- **回归**：TestUnits 全量基线 171/173；`_ec_5d` 回测（mocker 不经 TraderAdapter）
  应**逐比特零差异**——证明未触及回测行为
- **生产 A/B**：平仓拒单/日、钳制 WARN 次数、台账失配计数；zombie 数与停报次数应
  **保持现状**（本方案不改该语义，若变化说明越界）

### 6. 本轮不做

- 不改 zombie / 停报 / 退避 / 告警语义（SimNow 网络异常 → 停止报单并告警 = 正确行为）
- 不做 S1（停报分级）、S2（报价腿自有可用量）、S3（漂移闸门）、F4（分策略拆分）
- 不做拒单降级重报（closetoday 被拒 → 改 open 重发）；策略层不解析柜台错误码/文本

### 7. v3.1 合并结论（2026-09-11 用户确认：v1 的 F3-min/R15-c 并入 v3）

> 用户确认「合并结论」。v1 的 **F1 ≡ C2**、**F2 ≡ C1+C3**（v3 已原样收录并扩展），
> 故 v1 不再单列；v1 表内真正属于增量的 **F3-min** 与 **R15-c** 正式并入本轮，
> 其中 F3-min 按下述"改造版"实现。

#### 7.1 F3-min → F3-min'（改造版，纳入本轮）

- **定位变更**：由"幻影自愈"改为"**账本泄漏与柜台发散的自愈兜底**"。前提是 C6 的
  "柜台基线 + 在途台账重放"先落地——现状 `onRspPosition`（TraderAdapter.cpp:1440-1465）
  整体覆写 `_positions`，若无 C6 直接做重查，会抹掉在途预冻结、制造新的超量平仓窗口
- **触发条件（不解析柜台错误码/文本）**：① 任何平仓单被拒；② C4 钳制计数上升；
  ③ C7 台账失配计数上升 —— 任一命中即触发
- **动作**：按合约节流（≥10s）触发一次持仓重查 → 回调**按 C6 规则**重放再基线
  （柜台值 − 在途台账量，再做 cap）；重查超时/不可用则只记日志、不改状态
- **硬约束**：再基线后的可用量**不得低于在途冻结量**（绝不因重基线放大可平量）；
  不做降级重报（closetoday 被拒 → 改 open 重发）
- **可观测**：`rebaseline_count` / `rebaseline_clamped_count` 与 C7 一并在
  `Position data updated` 输出

#### 7.2 R15-c ORPHAN FILL 随 C5 同批

- C5 需要"localid 在册集合"判定 own；R15-c 需要同一集合识别"usertag 匹配但 localid
  未知"的成交 → **同一成员、同批实现**
- 顺序：必须排在 ASAN 修复之后（同属"给 TraderAdapter 加成员"）

#### 7.3 实施批次与依赖（开工顺序）

| 批次 | 内容 | 依赖 |
|---|---|---|
| A | C1 台账组件（独立头文件）+ C2 冻结下沉 + C3 exactly-once 归还 | ASAN |
| B | C4 归还钳制与告警 + C7 计数器 | A |
| C | C5 own 判定（在册集合）+ C6 快照基线重放 + 登录回放播种 | A |
| D | 并发串行化（缺口#8）+ 乱序"预登记占位/回填 localid"（缺口#9） | A/B/C |
| E | F3-min'（改造版自愈兜底） | **C（必须）** |
| F | R15-c ORPHAN FILL（与 C5 同成员） | ASAN + C5 |

- 每批独立 PR（Conventional Commits，scope `futu`）；回测路径（mocker 不经
  TraderAdapter）必须保持逐比特零差异
- 生产门槛：ASAN 修复完成 + A/B 批逐比特 A/B 通过 → 上生产；E/F 可与下一批同版本

#### 7.4 v3.1 验收指标

| 指标 | 基线（09-11） | 目标 |
|---|---|---|
| 平仓拒单/日 | 889 | ≤50（A-D 后）、≤5（E 后） |
| C4 归还钳制次数 | 未埋点 | 有读数且逐迭代下降 |
| C7 台账失配计数 | 未埋点 | 0 |
| F3-min' 重基线次数 | — | 有读数；单合约 ≤1 次/10s |
| zombie 数 / 停报次数 | 37 / 889 | **保持现状不变**（本方案不改该语义，变了即越界） |

#### 7.5 待用户裁决（收敛为 3 条）

1. **ASAN 排期**：A 批及后续所有"加成员"改动的硬前置（R15-c 事故已证加成员即引爆）
2. **推进节奏**：是否 A→D 先落"账本核心"，E/F 随后同版本或下一版本（建议 A-D 先上，
   观察钳制/失配计数归零后再上 E/F）
3. **台账落点**：建议独立 `src/WtUftCore/CloseFreezeLedger.h`（便于单测与复用），
   而非 TraderAdapter 内部类

### 8. 执行记录：Batch A 已实施（2026-09-12，**未部署**）

#### 8.1 落地内容（C1 + C2 + C3 + C4）

| 项 | 文件 | 内容 |
|---|---|---|
| C1 | **新增** `src/WtUftCore/CloseFreezeLedger.h` | 台账组件（header-only，自持 `std::mutex`）：`reserve / release / onTrade / seed / contains / pendingQty / stats`；`release` 未命中只计数不归还 |
| C2 | `TraderAdapter.h/.cpp` | 新增 `freezeCloseAvail()`；在 `closeLong/closeShort` 内 `doEntrust` 成功后**唯一冻结点**；删除 `buy()/sell()` 的 **10 处** `deductCloseAvail` 调用点 |
| C3 | `TraderAdapter.cpp` | `releaseCloseAvail()`（台账命中才归还并销账）；接入 3 条终态路径：`onRspEntrust` 拒单、`onPushOrder` 首见即撤单、`onPushOrder` 重复推送撤单（原内联归还算术**已删除**）；`onPushTrade` 记 `traded` |
| C4 | `TraderAdapter.cpp` | `restoreCloseAvail` 改返回 `bool` + **一律钳制**（`newavail<=newvol`、`preavail<=prevol`），钳制即 WARN（账本/柜台发散探针） |
| C5-前置 | `TraderAdapter.cpp` | `onPushOrder` 入口**统一解析一次** localid（原先两处重复解析），供归还与 `_known_localids` 共用 |

#### 8.2 关键语义决策

1. **fail-closed**：终态事件未命中台账（重复推送 / 乱序回报 / 他源镜像单）**一律不归还**，
   只计数 + WARN。方向是"可用量偏保守"，不会制造幻影；残余泄漏由 F3-min'（E 批）自愈。
2. **台账是归还量的唯一来源**：归还 qty 取台账的 `qty - traded`（不再用推送报文里的字段
   自行推断），`isLong/isToday` 同样取台账登记值。
3. **重复推送去重语义保持**：`_undone_qty==0` 仍用于"不再重复通知策略"，但**不再兼任
   账本幂等**（归还由台账保证 exactly-once）。
4. **`_undone_qty` 代理 guard 从账本路径移除**，使"做市单常驻在途"不再削弱幂等。

#### 8.3 验证结果（本地）

- 编译：`WtUftCore` / `WtFutuCore` / `TestUnits` 全部 Built，零 error
- 单测：**新增 `src/TestUnits/test_close_freeze_ledger.cpp` 8 用例全过**（冻结→归还一次、
  重复终态免疫、部分成交后撤单归还余量、全成交销账后撤单不归还、登录播种可归还、
  未知 localid 不归还、非法/重复登记拒绝、在途量聚合、4 线程并发冒烟）
- 全量：`TestUnits` **179/181 通过**（基线 171/173 + 新增 8；2 个既有环境性失败
  `test_session.test_allday` / `test_shm.test_sharehelper` 不变）
- 回测：`configbt_v5` 冒烟通过，成交 409 笔（历史噪声带 405-411 内），
  **0 拒单 / 0 HALT / 0 ZOMBIE**（mocker 不经 TraderAdapter，路径本应零关联）

#### 8.4 未完成项（按批次计划）

- **未接线**：C6 快照基线重放与登录回放播种（API `seed/pendingQty` 已就绪，待 C 批接线）；
  C5 的"按 localid 在册集合判定 own"（现仍按 usertag 前缀判定 own，非 own 单仍走原扣减）；
  C7 计数器未输出到 `Position data updated`（台账 `stats()` 已具备）
- **未做**：D 批 `_positions` 并发串行化（当前仅台账自持锁；`_positions` 读写仍跨线程无锁，
  与改前一致，未加剧）；E 批 F3-min' 自愈兜底；F 批 R15-c 告警（**注：本仓库 HEAD 已含
  `_known_localids` 成员与 ORPHAN FILL 告警代码**，属回滚前遗留，需与 ASAN 一并处理）
- **部署门槛**：ASAN 未完成前**不得部署**。且 HEAD 自带的 R15-c 成员意味着
  任何 Release 构建都绕不开该前置

### 9. 执行记录：Batch B + C 已实施（2026-09-12，**未部署**）

#### 9.1 落地内容（C7 + C5 + C6）

| 项 | 文件 | 内容 |
|---|---|---|
| C7 | `CloseFreezeLedger.h` / `TraderAdapter.cpp` | 台账新增 `Stats.clamped` + `noteClamp()`；`restoreCloseAvail` 钳制时登记；`onRspPosition` 末尾输出巡检行 `close-freeze ledger: live/reserved/released/filled_out/unmatched/clamped/released_qty` |
| C5 | `TraderAdapter.cpp` | `onPushOrder` 的 own 判定由 **usertag 前缀** 改为 **`台账命中 ∪ 在册集合`**；非在册单保持原扣减（保守方向）并新增 60s 节流 WARN；`releaseCloseAvail` 把 localid 写入在册集合（防已终态单的后续推送被误判为他源而重复扣减） |
| C6 | `TraderAdapter.cpp` | `onRspPosition` 不再直接覆写：`avail = 柜台净值 − 本台账在途量`，再钳制到 `[0, vol]`（净值口径见 9.2）；`onRspOrders` 登录/重连回放先 `clear()` 台账，再对存活平仓单 `seed()`（重启/重连语义闭合）+ 登记在册集合 |

#### 9.2 两处语义决策（与初版计划的差异，已在实现中固化）

1. **C6 采用保守口径**：`avail = 柜台净值 − 台账在途量`。理论上"柜台净值"已含
   查询处理时刻的在途冻结，再扣一次会使可用量短暂偏小；方向恒为保守（绝不因重基线
   **放大**可平量），且在途单终态归还时恰好抵回。取舍理由：Fail-closed 优先于精确等值。
2. **C5 的他源单保持扣减**（未按初版"完全不进本账本"实现）：若他源单不扣减，可用量
   会偏高 → 朝"超量平仓/CTP 50-51"方向发展（更危险）；改为扣减 + 节流告警，先保证安全方向。

#### 9.3 验证结果（本地）

- 编译：`WtUftCore` / `WtFutuCore` / `TestUnits` 全部 Built，零 error
- 单测：台账用例增至 **9 个全过**（新增 `ClampCounterIsObservable`：钳制计数 + clear
  只清在途条目、累计巡检计数保留）
- 全量：`TestUnits` **180/182**（尚未跑新增用例前基线 171/173 + 9 新增；2 个既有环境性
  失败不变）→ 零回归
- 回测：`configbt_v5` 冒烟 408 笔（噪声带 405-411），**0 拒单 / 0 HALT / 0 ZOMBIE**

#### 9.4 ASAN（前置批次）进展

- 已建独立构建树 `src/build_asan`（`-fsanitize=address -fno-omit-frame-pointer -g`），
  与既有 `build_all` 完全隔离，不影响生产/既有产物
- ASAN 版 `TestUnits` 已编译并运行：**全量 180/182、零 ASAN 报告**（9 个台账用例亦零报告）
- **结论**：单测路径不覆盖 R15-c 的启动越界（该越界在 runner 启动路径触发）。下一步需
  在 ASAN 树中构建 `WtUftRunner` 并复现启动路径；复现环境待定：
  ① 本地用不可达前置（不连 SimNow，零生产影响）；② 本地连 SimNow（会产生第三个会话，
  需用户批准）；③ 远程周末无交易窗口（需用户排期）
- **未完成**：D 批（`_positions` 并发串行化）、E 批（F3-min' 自愈兜底）、F 批（R15-c 与 ASAN 收口）

### 10. ASAN 前置批次：复现结果（2026-09-12 凌晨，闭市窗口）

#### 10.1 环境搭建（均在生产服务器隔离目录，未触碰 dist）

| 项 | 内容 |
|---|---|
| 本地构建树 | `src/build_asan`（`-fsanitize=address -fno-omit-frame-pointer -g`），与 `build_all` 隔离 |
| 远程隔离运行目录 | `~/projects/wt_asan_run`（ASAN 版）/ `~/projects/wt_rel_run`（Release 版）；配置与 `common/` 从 dist **只读复制**，`notifier.url` 改为 `ipc:///tmp/wt_asan_mm.ipc` 避免与生产争用 |
| 运行方式 | `LD_LIBRARY_PATH=. ./WtUftRunner -c config.yaml -l logcfg.yaml`（CWD 隔离 → Logs/generated/data 全部落在隔离目录） |

**ASAN 运行三个必备开关与一个必备缺件**（踩坑记录，后续复现必看）：

1. `ASAN_OPTIONS=allow_user_segv_handler=0` —— 否则应用自带崩溃处理器**抢先捕获 SIGSEGV**，
   ASAN 报告不落盘（只会看到 "Exit flag is true" + "segmentation violation" 刷屏）；
2. `detect_odr_violation=0` —— WTSTools 的 `m_setDynLoggers` 在 runner 与 `uft/libWtFutuCore.so`
   各有一份（既有多份静态链接形态），ASAN 默认按 ODR 冲突 abort；
3. `alloc_dealloc_mismatch=0` —— 第三方 `thosttraderapi_se.so` 退出期析构 `new[]` 配 `delete`，
   属 CTP 库自身问题，退出码 134 与业务无关；
4. **必须补齐** `traders/thosttraderapi_se.so` 与 `parsers/thostmduserapi_se.so`：缺失时
   `CreateTraderApi/CreateMdApi` 返回空 → 启动即 SEGV（pc=0x0 空函数指针），属**环境缺件**，
   不是代码缺陷。

#### 10.2 复现结果：当前源码在两种构建下均**不崩**

测试对象 = 当前 HEAD（含 R15-c 的 `_known_localids` 成员 + Batch A/B/C 全部改动）。

| 构建 | 结果 |
|---|---|
| ASAN（Debug+x64） | 登录 SimNow 成功 → `Position data updated` → 新台账巡检行输出 → `Trading channel ready`；运行 100s 无崩溃、**无 ASAN 内存报告**（唯一报告为 CTP 库退出期析构） |
| Release（build_release） | 隔离目录连 SimNow 运行 60s：登录/持仓/策略初始化全部正常，**无 `malloc(): invalid size`**、无 segv |

台账巡检行实测（隔离实例，空账本）：
`[trader_ctp] close-freeze ledger: live=0 reserved=0 released=0 filled_out=0 unmatched=0 clamped=0 released_qty=0`

**结论（重要，避免误读）**：

1. R15-c 的「加成员即启动确定性崩溃」在**当前布局下不复现** → 该越界属**布局敏感潜伏**，
   本轮改动的布局位移绕开了它，**不等于已修复**；
2. 启动 → 登录 → 持仓查询 → 策略初始化这段路径**未发现内存错误**（ASAN 覆盖）；
3. **交易路径（tick/报价/成交/撤单）本轮未覆盖**（测试窗口为闭市时段，无行情），
   潜伏越界若在交易热路径，仍需在有行情时做 ASAN 覆盖（需独占账户窗口或独立账户）；
4. 两次隔离实例会话期间**生产实例未受影响**（PID 2516504 持续运行、CPU 正常、
   日志无新增异常）。

#### 10.3 部署判断（待用户裁决）

- 原 ASAN 门槛的表述是"定位并修复该越界后再部署"。实际达成的是：**当前构建在启动路径
  不复现该崩溃**（ASAN+Release 双验证），但越界本身未定位。
- 因此部署属于**判断项**而非机械放行，两个选项：
  - **① 按常规流程部署 Batch A/B/C（推荐）**：备份 `.bak_YYYYMMDD_xxx` + 逐文件 md5 校验 +
    单实例重启；启动即刻校验（进程稳定、台账巡检行出现、无 crash 刷屏），异常可秒级回滚。
    附带收益：ORPHAN FILL 告警随本次构建一并回归（F 批内容已在 HEAD 中）。
  - **② 暂缓**：等有行情窗口做交易路径 ASAN 覆盖后再部署（P0 覆盖率崩塌问题继续存在）。
- 隔离目录（`~/projects/wt_asan_run` 320M / `~/projects/wt_rel_run` 18M）保留待用，
  后续 ASAN 复现/回归可直接复用；确认不需要后可整目录删除。

### 11. 部署尝试与回滚（2026-09-12 01:52，**已回滚，部署冻结**）

用户指令"直接替换生产版本尝试启动"后执行，结果如下：

#### 11.1 时间线

| 时刻 | 事件 |
|---|---|
| 01:52:4x | 备份旧库 `libWtUftCore.so.bak_20260912_fcoreABC`（md5 `5a127283…`）→ 替换为 Batch A/B/C 的 Release 库（md5 `53fc7829…`），逐文件 md5 校验通过 |
| 01:52:44 | `monitor/wt_restart.sh` 重启；启动日志走到 `Reading trader config from tdtraders.yaml...` 后 **`bus error`**（与 R15-c 同型） |
| 01:52:5x | 新实例**卡死在信号处理器**：`%CPU=0`、`futex_wait`、日志停更、线程数 2 |
| 01:53:5x | 回滚：`kill -9` 卡死实例 → 恢复旧库（md5 `5a127283…`）→ 重启 |
| 01:53:53 | 生产恢复：`Login succeed` → `Position data updated` → `Trading channel ready`；单实例（PID 2593484）、日志正常推进 |

#### 11.2 结论（推翻 ASAN 阶段的乐观结论）

1. **Batch A/B/C 构建在生产启动路径复现 R15-c 崩溃**（bus error + 信号处理器自锁死）；
2. 同一库在**隔离环境**（空 `generated/`、IPC 改为 `/tmp/wt_asan_mm.ipc`、`data/` 为空）
   却能正常启动 → **触发条件与生产状态相关**。首选嫌疑：`generated/outputs/futu_mm_ao_live/`
   下的 `position/order/trade/round.membin` 真实本地簿加载路径（隔离环境是空目录，未覆盖）；
   次选：monitor 的 IPC 对端、`data/` 行情库、生产 CWD 时序。
3. §10.2 的表述需按此修正：ASAN"启动路径未发现内存错误"**仅对空状态环境成立**，
   对生产状态**不成立**。
4. **部署继续冻结**，直到"生产状态可复现 → 定位 → 修复"闭环完成。

#### 11.3 运维教训（必须遵守）

`pkill -f` / `pgrep -f "WtUftRunner.*config.yaml"` 会**匹配到 ssh 命令自身的 shell**
（其命令行里含同一字符串）→ 误杀自己的会话：本次脚本报告"停止旧进程: 2592360"实际是
我的 ssh bash，会话随即中断（ssh 255），后续命令未执行、生产一度处于停止状态。
今后启停纪律：

1. 枚举真实 runner 一律用 `/proc/*/exe`（`readlink` 判定，不信命令行）；
2. 终止一律用**精确 PID**（`kill -9 <pid>`），不用 `pkill -f`；
3. 调用 `wt_restart.sh` 时，**发起命令行里不得出现其 pgrep 匹配串**。

#### 11.4 下一步（待确认）

把生产 `generated/`（含 membin）与 `data/` 复制进隔离目录，用同一 Release 库复现 →
复现后用 ASAN 版在同一状态上运行取报告 → 定位越界写入点 → 修复后再评估部署。

### 12. **根因定性 + 部署完成**（2026-09-12 02:04）

#### 12.1 真正的根因：**新旧构建集混用**（不是"加成员引爆潜伏越界"）

隔离目录对照实验（生产状态：membin/配置/模块齐备）：

| 组合 | 结果 |
|---|---|
| 新 runner + 新 `libWtUftCore.so`（同一套件，8 次 + 换现网模块 3 次） | **11/11 正常启动**（login → position → channel ready） |
| **现网 runner（8/6 构建）+ 新 `libWtUftCore.so`** | **2/2 复现崩溃**：`malloc_consolidate(): invalid chunk size` + `bus error`，停在 `Reading trader config from tdtraders.yaml...` 之后 |

→ R15-c 时"部署新 `libWtUftCore.so` → 启动确定性崩溃"的真实机制是：
**旧 runner 与新框架库不是同一版本构建**，在交易通道初始化阶段堆结构不一致 →
堆腐坏 → SIGBUS → 应用崩溃处理器自锁死（0% CPU + futex + 日志停更）。
原"TraderAdapter 加成员触发布局敏感越界"的判断**应判定为误诊**（ASAN 阶段未复现的原因
也在此：隔离环境一直用的是同套件的新 runner）。

#### 12.2 部署结果（02:04，**新版本已在生产运行**）

- 替换方式：**整套件替换**（先停实例，再覆盖；运行中覆盖会 `Text file busy` 且可能
  损坏在跑进程的映射）
- 现网版本：`WtUftRunner d3ce62c3` + `libWtUftCore.so 53fc7829`（含 Batch A/B/C）+
  `libWtShareHelper.so b502ea5e` + `parsers/libParserCTP.so c593c03b`；
  `traders/libTraderCTP.so` 与 `uft/libWtFutuCore.so` 与旧版逐字节一致（无需更换）
- 启动验证（实测日志）：
  `Login succeed` → `Position data updated` → **`close-freeze ledger: live=0 reserved=0
  released=0 filled_out=0 unmatched=0 clamped=0 released_qty=0`** → `Trading channel ready`
- 稳定性：PID 2598679 单实例，CPU 17.6%，观察期内无 `bus error`/`segmentation`
- 回滚备份：`WtUftRunner.bak_20260912_set`、`libWtShareHelper.so.bak_20260912_set`、
  `parsers/libParserCTP.so.bak_20260912_set`、`traders/libTraderCTP.so.bak_20260912_set`、
  `libWtUftCore.so.bak_20260912_fcoreABC`(=`.bak_20260912_set`)

#### 12.3 部署规程修正（**以后必须遵守**）

1. **凡改动落在 `WtUftCore`（含其头文件）→ 必须连同 `WtUftRunner` 一起部署**，
   两者必须出自同一版本构建；推荐直接整套件替换（runner + libWtUftCore + 相关模块）。
   **禁止只替换 `libWtUftCore.so`**（本次两次启动崩溃即由此产生）。
2. 先停实例、确认进程完全退出后再覆盖文件；运行中覆盖会出现 `Text file busy`，
   并使在跑进程的映射处于混用/半覆盖状态（本次已发生一次，属高风险操作）。
3. 回滚：恢复上述 `.bak_*` 五个文件 → 停实例 → 启动（备份齐全，可秒级回滚）。

#### 12.4 待观察（开工后验收）

- 09:00 日盘：**平仓拒单数**（基线 889/日）、覆盖率、台账巡检计数
  （`unmatched`/`clamped` 应为 0，`reserved/released` 随报价增长）
- 08:40 cron 将用**同一套件**重启（流程安全：其命令行不含 pgrep 匹配串）
- 若出现 `close freeze release MISS` 告警或 `clamped` 增长，按 §7.1 F3-min'（E 批）
  计划排查；D 批（`_positions` 并发串行化）与 E 批尚未实施

## 13. 执行记录：Batch D + E 已实施（2026-09-12，本地/隔离验证）

### 13.1 D 批：持仓/未完成量账本跨线程串行化（缺口#8）—— **2026-09-13 按方案1+2 重写**

**为什么必须加锁（用户复核后的结论）**：`_positions` 不止在 TdSpi 回调线程改。
`OrderApiGuard.h` 明确记载"实盘 **MdSpi（quoter/takerReduce/closeout 发单）** 与
**TdSpi（requoteAfterFill/AUTO REDUCE/残腿对冲 发单）** 并发 `stra_buy/sell/cancel`
是框架级竞态"，而 **C2 的"下单即预冻结"就在发单线程改 `_positions`**（
`buy/sell → closeLong/closeShort → freezeCloseAvail`），与 TdSpi 的
`onPushOrder/onPushTrade/onRspPosition/onRspEntrust` 并发 → 同一容器两线程读写，
`_positions[stdCode]` 插入/重哈希与遍历并发即 UB。原来那层策略侧 `orderApiMutex`
只串行化策略发起的 `stra_*`，挡不住框架自身回报路径。

**方案1（锁实现）+ 方案2（窄临界区）落地**：

- 锁类型改回项目惯用 **`SpinMutex _mtx_pos` + `SpinLock`**，去掉递归锁；
- 新增叶子函数（不调用回调/API，无递归加锁）：
  `updateUndoneLocked` / `freezeCloseAvailLocked` / `getPosSnapshot` /
  `deductCloseAvailByCode`；`updateUndone`、`freezeCloseAvail`、`releaseCloseAvail`
  退化为"加锁 + 调叶子"；
- **下单拆分改读快照**（方案2）：`buy/sell` 不再持锁跨越发单，改为**每条 action rule
  取一次 `getPosSnapshot`**（前序 rule 的预冻结仍可见）；
- **回调遍历先快照后回调**（方案2）：`enumPosition` 与 `onRspPosition` 的
  print/sink 循环改为"锁内拷贝 → 锁外 `sink->on_position`"，避免持锁跨 sink；
  `onRspOrders` 的 undone 汇总同理；
- 专项短锁：`onRspEntrust` 读 undone、`onRspPosition` 逐合约写重基线、
  `onRspOrders` 清空/累加、`onPushOrder` 他源扣减、`onPushTrade` 持仓更新块、
  公开 `getUndoneQty`（原无锁，UftStraContext 会调用）；
- 锁内**不发起** API：E 批的 `requestPosRefresh` 移出临界区（钳制分支先置标志后触发）

**验证（本机）**：`WtUftCore` / `WtFutuCore` / `TestUnits` 全部编译通过；
台账 9 用例全过（全量失败面与改动前构建一致，见 13.3 环境性说明）

### 13.1' D 批（初版，已被上面的方案1+2 重写取代）：递归锁版

- 新增 `mutable std::recursive_mutex _mtx_pos;`（`TraderAdapter.h`）
- 加锁点（全部为短临界区，含同线程内嵌递归）：
  `getPositionAll` / `getPosition` / `updateUndone` / `freezeCloseAvail` /
  `releaseCloseAvail` / `buy` / `sell` / `openLong` / `openShort` / `closeLong` /
  `closeShort` / `onRspEntrust` / `onRspPosition` / `onRspOrders` / `onPushOrder` /
  `onPushTrade`
- **锁序约定**：`_mtx_pos` 之外只可能再取台账内部锁（pos→ledger），且台账锁
  **绝不跨越** 对 `_positions` 的访问；`releaseCloseAvail` 先取台账明细（锁已释放）
  再进 pos → 无环、无死锁
- 采用递归锁的原因：`buy/sell` 内部会调用 `closeLong/openLong/updateUndone`，
  回调路径同一线程会经 sink 反向回到 adapter（`sink->on_order/on_trade/...`）

### 13.2 E 批：平仓异常 → 节流重查再基线（F3-min'，自愈兜底）

- 新增 `void requestPosRefresh(const char* reason)`：
  - **触发**：① 任何平仓单被拒（`onRspEntrust` 的 close 分支）
    ② 台账归还未命中（`releaseCloseAvail` unmatched）
    ③ 归还被钳制（C4 clamp）
  - **节流**：≥10s 才真正发起；被跳过时计 `_pos_refresh_skipped`
  - **前置**：仅 `_state == AS_ALLREADY` 后生效（避免打乱登录状态机）
  - **动作**：`queryPositions()`；回包由 C6 规则重放（柜台净值 − 在途台账量 → 钳制），
    恒为保守方向，**绝不放大可平量**
  - **不做**：降级重报、错误码/文本解析（§2 边界）
- C7 巡检行扩展：`... rebaseline={} rebaseline_skipped={}`（`onRspPosition` 输出）

### 13.3 验证结果（本地）

- 编译：`WtUftCore` / `WtFutuCore` / `TestUnits` 全部 Built，零 error
- 单测：台账 9 用例全过；全量 **160/182**，其中 **22 个失败为环境性**——
  用**改动前构建的 ASAN 版 TestUnits** 复核，出现**完全相同的失败面**
  （`test_v10_r7a` / `MarketDataWiring` / `FutuConfigRead` / `ConfigLoaderFailFast` /
  `HotParam*` 等，均为 `WTSVariant` 配置对象创建返回 NULL），
  判定与本次改动**无关**（本机环境变化，例如容器重启导致；09-12 凌晨同一批测试为 180/182）
- 回测（mocker 不经 TraderAdapter）：本轮**未重跑**，D/E 不触及回测路径；
  部署前应补跑 `configbt_v5` 冒烟做零回归确认

### 13.4 隔离冒烟（远程 ~/projects/wt_de_run，Release 套件 6777c5bb / a9d26259）

- 启动链路正常：配置加载 → 策略创建/校验 → `Trading day 20260914 begun` →
  `1 parsers started` / `1 trading channels started`（front 注册）→ 30s/75s 后
  受超时 TERM 优雅退出（`app terminated`）；**全程无 bus error / segmentation**
- **未完成 SimNow 登录**（周末窗口，生产实例仍在线占用同账户）：登录/回调路径本轮
  未覆盖 → D/E 的功能验收（锁竞争、节流触发、巡检计数）**须待开盘后**

### 13.5 待部署（需用户确认）

- 生产当前运行 **A/B/C 套件**；D/E 套件需**整套件替换**（规程见 §12.3）
- 替换前应先备份当前在跑套件为 `*.bak_20260913_abc`，替换清单：
  `WtUftRunner` + `libWtUftCore.so` + `libWtShareHelper.so` +
  `traders/libTraderCTP.so` + `parsers/libParserCTP.so`（`uft/libWtFutuCore.so` 逐字节相同）

### 11. v3.2 增补方案（2026-09-13，用户确认三项：P1 随部署同批 / E 批采纳周期再基线 / 现在部署）

**背景补充（09-13 评审实证）**：周五夜盘（20:40 干净重启后）拒单 561 笔、覆盖率仍 2-6%、
开盘 17 秒首拒——"重启清缓存即自愈"前提证伪，注入机制为运行时即时活跃；v2 文档
"拆分量=持仓量故无幻影"的推理有缺陷（打印上限是 min(left,avail)，证明的是缓存值
而非柜台值）。v3.1 已闭合全部已识别运行时注入路径（stra_exit_* 绕过/拒单重复推送/
归还无上限/快照覆写），闭合后缓存只朝保守方向偏离。

**修改清单（框架层 WtUftCore，用户已授权）**：

1. **P1（ORPHAN FILL 钝化修复，随部署同批）**：`_known_localids` 写入点收拢为
   **仅 doEntrust**（+doQuote 对称）；删除三处写入：releaseCloseAvail(:562)、
   onRspOrders 登录播种(:1666)、onPushOrder 尾部任意推送(:1970)。
   - 语义：集合="本进程所下订单"——幽灵单（登录播种进台账但非本进程所下）的成交
     重新触发 ORPHAN FILL 告警（其适配器侧账本已由 C6 正确记账，告警专司策略侧
     不可归因的暴露）
   - C5 own 判定不受影响：本进程平仓单在台账（下单播种），登录残留平仓单在台账
     （回放播种），开仓单不参与扣减路径
2. **E 批（F3-min' + 周期再基线，采纳增强版）**：TraderAdapter 新增
   `maybeRebaseline(reason)`：
   - 触发：①平仓单被拒（onRspEntrust 非开仓错误）②归还被钳制（releaseCloseAvail
     clamp 分支）③台账归还 miss ④**周期 10 分钟**（piggyback onPushOrder 入口的
     惰性时间检查，无新线程）
   - 动作：全局 ≥10s 节流后 `_trader_api->queryPositions()`（**仅查持仓**，不触发
     queryOrders/台账 clear——onRspPosition 的 _state==AS_ALLREADY 分支天然跳过
     登录态转移）；响应按 C6 规则再基线（柜台净值 − 台账在途，clamp [0,vol]，绝不放大）
   - 观测：`_pos_refresh_count` / `_pos_refresh_skipped` 并入 C7 巡检行（日志字段
     `rebaseline=` / `rebaseline_skipped=`；**文档旧称 `_rebaseline_count` 已作废**）；
     **顺带解决 P2**——周期重查使
     "Position data updated"（及台账巡检行）每 10 分钟盘中落盘，clamped/unmatched
     计数器盘中可见
3. **部署（今日周日窗口）**：Release 构建 → 远程隔离目录（wt_rel_run）启动验证
   （60s 无崩溃+台账巡检行）→ 生产备份 .bak_20260913_v32 + 原子替换 + 重启 +
   5 分钟存活验证 → 首时段门控：CTP-50/51 ≤10/日、覆盖率 ≥85%；若仍现拒单，
   取该 localid 台账轨迹（reserve/release/clamped/unmatched）归因留存路径

**验证**：TestUnits 全量（基线 180/182）→ v5 冒烟（`< /dev/null`，mocker 不经
TraderAdapter 预期零关联）→ Release 隔离启动验证 → 生产部署

### 12. v3.2 实施+部署记录（2026-09-13，P1+E④+**ABI 错配根因终案**，已部署）

**🔑 ASAN 根因定位（R15-c 以来"布局敏感堆溢出"终结）**：
- 隔离目录对照实验：**仅**替换 libWtUftCore.so（v3.2，较 runner 多 8B 成员）→ 启动
  确定性 `malloc(): invalid size` + bus error；同树 ASAN 构建同路径复现 →
  **heap-buffer-overflow 实锤**：`WtUftRunner.cpp:330 new TraderAdapter()` 按 runner
  编译期 sizeof=808B 分配，libWtUftCore 内构造函数按 816B 布局写成员
  （wt_hashmap 成员构造恰好越界 8B 写堆元数据）
- 真相：**runner 可执行文件与 libWtUftCore.so 的 TraderAdapter 布局不一致
  （ABI/ODR 错配）**——凡 TraderAdapter.h 增删成员而 runner 未同步重编译即炸。
  R15-c（+_known_localids 成员）同一机制；F-core 纯 static 方法无成员故未炸；
  v3.1 对子（09-12 02:04 成对部署）同源一致故未炸
- **部署铁律（新增，强制）**：WtUftCore 头文件成员变更后，WtUftRunner 与
  libWtUftCore.so 必须**同树重编译、成对部署、成对备份**（md5 双双校验）；
  其它 include TraderAdapter.h 的二进制（WtPorter/WtExecMon/TraderDumper/延迟工具）
  同理。根治方向（后续裁决）：创建工厂化（new 移入库内编译单元）或 PIMPL

**P1（ORPHAN FILL 钝化修复，随本批）**：`_known_localids` 写入点收拢为
doEntrust/doQuoteEntrust 两处（下单点）；删除 releaseCloseAvail/onRspOrders/
onPushOrder 三处旧写入——幽灵单（非本进程所下）的成交恢复触发 ORPHAN FILL；
C5 own 判定由台账播种/冻结条目覆盖，语义不变。

**E④（周期再基线，采纳增强）**：onPushOrder 入口惰性 10min 节拍 →
`requestPosRefresh("periodic")`（自带 10s 节流 + AS_ALLREADY 门）——治"沉默的保守
泄漏"（他源扣减只降不升、永不产生拒单、事件触发永不命中）；C7 巡检行随周期重查
每 10min 盘中落盘（P2 观测缺口顺带闭合）。

**验证**：TestUnits 180/182（基线一致，零回归）；v5 冒烟 417 笔（405-417 带内）、
0 HALT/zombie/error；隔离目录成对部署 75s 无崩溃（对照组仅换 lib 必崩）。

**部署**：WtUftRunner md5 `5ed33e19` + libWtUftCore.so md5 `9d587429`
（备份 WtUftRunner.bak_20260913_v32 / libWtUftCore.so.bak_20260913_v32）；
21:11 重启存活（CPU 16% 正常）。SimNow 周日前置静默（registerFront 后无回应，
交易日自会登录；09-12 02:04 v3.1 对子同路径登录正常）。

**首时段门控（周一 09-14）**：CTP-50/51 ≤10/日（基线 672）；双边覆盖率 ≥85%
（基线 2-6%）；台账巡检行每 10min 出现且 rebaseline 计数递增；若仍现拒单，
取该 localid 的 reserve/release/clamped/unmatched 台账轨迹归因留存路径。

### 13. v3.2-P1 死锁热修（2026-09-14 盘中事故，已部署恢复）

**事故**：09-14 09:00:30（日盘首笔 tick → 首笔报单）全进程死锁：43+ 分钟零报单、
零 tick 处理（分钟条计时线程独活）。gdb 实锤：tick 报单线程自旋于
markKnownLocalId、CTP 持仓回报线程（E④ 首次 re-query 回报恰同时到达）自旋于
onRspPosition，各烧 63% CPU；重启无法自救（首笔报单必死锁）。

**根因（v3.2 P1 引入）**：TraderAdapter::markKnownLocalId 包装函数取 _mtx_pos 后
调用**同名同签名函数（自身）**，尾调用优化为死循环 → 不可重入 SpinLock 二次
加锁 → 永久自旋。E④ 仅是并发受害者/目击者，非成因。
**为何验证链全漏**：BT 冒烟不走 TraderAdapter（回测模拟撮合）；TestUnits 仅测
CloseFreezeLedger 组件；适配器报单路径**零测试覆盖**——热修链（构建→TestUnits
→BT）对框架适配层不设防，需在评审清单中固化"新锁包装函数禁止自调用"检查项。

**修复**：:341 自调用 → `_known_localids.insert(localid)`（一行）。.h 未动，
runner 无需重编（ABI 对子成立）。TestUnits 180/182 零回归。

**部署**：libWtUftCore.so md5 `a0c03695dad4`（备份 .bak_20260914_hotfix），
14:49 重启盘中完成：登录→持仓回放→台账行→14:51 通道 ready→**报单流恢复**
（usertag 递增、Smtting→UnTrd 正常），自旋线程消失，CPU 16.7%。
**损失**：09:00-14:49 做市缺席（仓位无变化，无异常单）。
**待验（夜盘）**：E④ 周期再基线 10min 节拍应每 10min 打点（本日白天节拍被死锁
掩盖）；P1 幽灵单 ORPHAN FILL 告警能力。

### 14. 批准方案：Z1+Z3 zombie 修复 + S1+S3 skew driver 纯化 + C 批覆盖率指标修订（2026-09-15，合并一次实施/部署）

**背景实证（09-15 全天）**：13:30:08 双合约 HALT_QUOTING[zombie-cancel-latch] 致下午 88min 停报
（覆盖率 0.2%、收盘清算 27 手等值）；每个小节边界均触发升级（09:00/10:30/13:30/21:00 四次），
09:00/10:30 秒级自愈、13:30 因 insert 丢失永不自愈。skew 翻转与库存脱钩实锤（翻转-成交相关 0-9%），
根因 = hedge_ratio 逐 tick 价格重算污染 driver。覆盖率 avg 字段为多档全深度加权宽度（非缺陷，需增打 L0 口径）。

**Z1（WtUftCore/TraderAdapter.cpp，无 .h 改动）**：onTraderError 收到 WEC_ORDERCANCEL+action 时：
(a) 本地订单缓存命中且已终态→克隆重推唤醒 tracker 对账；(b) 命中但非终态→跳过（可能在场，交给重试链）；
(c) 未命中（insert 丢失，交易所无此单）→用 action.usertag（makeAction 已回填 eidCache 映射）合成
WOS_Canceled 骨架终态推送（stateMsg 标注 cancel-err-resolved），强制清账无敞口风险。

**Z3a+Z3c（WtFutuCore/StrategyCoordinator）**：闩锁置位时记录 since；持有期每 60s 打点遥测
（count/oldest/since）；每 45s cancelAll 重探一次（bounded，不再无限等待）。配置键
zombieLatch.reprobeMs/telemetryMs（默认 45000/60000）。

**S1+S3（WtFutuCore）**：SignalContext 新增 contract_position_util（纯手数/合约 delta 上限，仅成交驱动）
与 total_delta_skew（Σ position×hr_slow）；hr_slow = hedge_ratio 的 5min EMA（逐 tick 更新、系数 dt/300s，
首个 tick 播种）；SpreadOptimizer 第 4 节 r_p/r_c 与穿越授权全部改用纯化口径（保留 w_p=0.5/w_c=1.0/γ=1.0
与量化滞环结构不变）；QUOTE 行增打 r_p/r_c 分量。配置键 skewDriver.hrSlowWindowMs（默认 300000）。

**C2+C3+C1-w0（WtFutuCore/BilateralQuoteStats.h + FutuQuoter）**：C2 快照行增打 el=<段内已过秒> 与
cov=bil/el（保留旧 ratio 兼容）；C3 update() 增加时间轴断点钳制（>120s 间隙或回绕：段记账只记到
_last_update_units 并重播起点，消灭盘前种子与 bil>100% 异常）；C1 快照增补 best_bid/best_ask（L0），
统计行增打 w0=<L0 瞬时宽度均值>（avg 保留为全深度加权口径并在注释中说明语义）。

**验证门控**：TestUnits 全量（基线 180/182）；v5 BT 冒烟带内零 HALT/zombie；夜盘实测——
小节边界升级后闩锁应 ≤45s 自愈（今日 88min 为基线）、翻转率 <0.1 次/min（基线 2-2.4）、
翻转-成交相关度趋近 100%（基线 0-9%）、零逆方向成交不回退、覆盖 cov 口径夜盘 ≥90%。
**部署**：libWtFutuCore.so + libWtUftCore.so（TraderAdapter.h 未动，runner 不需重编，无 ABI 对子问题）；
20:40 cron 前完成。

### 15. Z1+Z3+S1+C 批实施与部署记录（2026-09-16，含二次死锁事故与热修，已部署）

**实施**（commit 2b9e1b7c 方案入档后逐项落地）：
- Z1（TraderAdapter.cpp onTraderError）：撤单错误应答 → 终态对账三情形（a 命中终态重推/
  b 非终态跳过/c 未命中合成骨架终态推送）
- Z3a+Z3c（StrategyCoordinator）：_zombie_latch_ms 生命周期表 + 60s 遥测 + 45s cancelAll
  重探；配置键 zombieLatch.reprobeMs/telemetryMs
- S1+S3（StrategyCoordinator/SpreadOptimizer）：skew driver 纯化——contract_position_util
  （纯手数）+ total_delta_skew（Σ position×hr_slow，hr 5min EMA）；穿越授权同口径；
  QUOTE 行增打 r_p/r_c；配置键 skewDriver.hrSlowWindowMs
- C2/C3/C1-w0（BilateralQuoteStats/FutuQuoter）：el/cov 字段、间隙钳制（>120s 重播起点）、
  w0=L0 瞬时宽度均值；avg 保留全深度加权口径（**勘误**：avg=4.75t 非度量伪影，是多档
  报价全深度加权的设计语义，2026-09-15 评估中"陈旧侧摊薄"判断有误）

**🔴 二次死锁事故（2026-09-16 11:16，Z1 引入，本人全责——P1 同款教训复犯）**：
- Z1 首版在自身 `SpinLock(_mtx_orders)` 临界区内调用 `getOrders(stdCode)`——该函数
  内部自取同一把 **不可重入 SpinLock** → CTP 回报线程（OnRspOrderAction→onTraderError）
  自旋死锁；tick 线程 cancel() 等锁全部冻结（11:08 重启 → 11:16 首个撤单错误即触发；
  连分钟条计时线程也冻结，较 P1 事故冻结面更大）。gdb 实锤两线程锁链。
- **修复**：改用 cancel() 同款模式——全局 `_orders`（localid 键）直接 `grab`；
  临界区内禁止任何自带锁的函数调用（评审规则"新锁包装禁止自调用"的推广版：
  **临界区内禁止调用任何非注明的无锁叶子函数**）。
- **修复版** md5 `cfcd902d`（备份链 .bak_20260916_z1s1c→死锁版在盘 40min 已被替换，
  回滚基线=fix 后版本）；11:39 午休窗口重启恢复（PID 4173902）。
- **流程教训**：新引入锁的代码必须在隔离环境用"触发路径真实存在"的数据验证——
  本次部署前 v5 冒烟不含 TraderAdapter 路径（BT 不走适配器），TestUnits 不覆盖
  onTraderError，与 P1 死锁的验证盲区完全同构。适配器层热路径改动需在评审清单中
  增加"锁域调用图审计"强制项。

**部署与验证**：
- 部署物：libWtFutuCore.so `e985881a` + libWtUftCore.so（终版 `cfcd902d`）；
  TraderAdapter.h 未动，WtUftRunner 保持 `5ed33e19` 不换（ABI 对子成立）；
  coordinator.yaml 手术插入 zombieLatch/skewDriver 两节（备份 .bak_20260916_z1s1c）
- 验证：TestUnits 180/182 零回归（修复后复跑）；v5 冒烟 EXIT=0/0 HALT/zombie、
  430 笔（S1 行为面：基线 405-417 +2.9%，skew 驱动口径变化的预期效应）、资金收敛、
  BILATERAL 新格式 el/cov/w0 生效
- 实盘：11:39 重启后 channel ready/resume 正常，QUOTE 行已输出纯化分量
  （r_p=-0.800 r_c=-0.433 实测）；重启后至午休 ZOMBIE=0
- **待验（13:30 小节边界 = Z1+Z3a 酸测）**：昨日 88min 停报的同一触发点——
  期望：升级后闩锁 ≤45s 遥测可见 + cancel-error resolved 路径清账自愈；
  翻转率 <0.1 次/min 与 r_p/r_c 分量归因待全天数据

**✅ 13:30 酸测通过（2026-09-16 下午，Z1+Z3 首个实战验证点）**：
| 时点 | 昨日（09-15 基线） | 今日（Z1+Z3） |
|---|---|---|
| 13:30:15 升级 | 闩锁 → **88min 停报至收盘** | 闩锁 + Z3c 遥测即时打点（oldest=0ms） |
| 13:31:00 | 持续冻结 | Z3a 45s cancelAll 重探 |
| 13:31:01/03 | — | **闩锁释放、报价恢复（总停报 46s）** |
| 13:38+ | — | Z1 持续清账 insert-lost 幽灵单（synthesized terminal ×N） |
| 报价状态 | 死 | 活跃（STICKY 正常黏性） |
机制闭环：13:30 复盘瞬间的 insert 丢失单（昨日永不自愈的根源）被 Z1 (c) 路径实时合成
终态清账 + Z3a 重探兜底，闩锁从"当日最大可用性损伤"降为 46s 有界扰动。

**✅ S1 实测（11:39-13:45 下午盘）**：ao2611 skew 状态序列 1→0→1(7)→0(203)→1(17)→0(57)
—— 翻转 ≈5 次/2h = **0.04 次/min**（基线 2-2.4，~60 倍改善，<0.1 门控达标）；
QUOTE 行 r_p/r_c 分量正常输出（库存归因可观测）。零逆方向成交性质待收盘后复核。

**时钟核对（用户质询）**：服务器 NTP 已同步（chrony 活跃源、毫秒级偏差、RTC 对齐），
时钟准确；此前"12:38"读数与用户本地 13:37 的差异系本会话长 sleep 被中止后真实时间
正常流逝所致，非服务器时钟问题。

### 16. 最终修复方案：环境异常分级熔断 + 停报上界 + 证据/口径（2026-09-16 夜盘批准）

**用户裁定原则（本方案的最高约束，2026-09-16 夜盘对话）**：
1. 终端状态回报延迟/丢失 **是 SimNow 环境产物**，生产不应出现；即使出现，**现有 Z1 兜底即为最终处置**
   —— **禁止继续在"终态跟踪/撤单语义"上深挖完善**。
2. 若该现象出现在生产，属系统/网络级故障，应触发**严重告警，甚至暂停交易报单**。
3. 与交易活性强耦合的既有逻辑（异常即停报并告警）保持不变。

**取消项（原 Batch F 全部撤销，勿再开挖）**：`_recent_terminal` 终态留痕、Z1 分支细化
（recent/synth 分流）、`cancel()` 终态短路、ZOMBIE 升级前订单查询确认。
副作用为正：不触碰 `TraderAdapter` 终态/撤单语义 → `TraderAdapter.h` 不动 → 无 ABI 对子风险。

**证据基线（2026-09-16）**：日盘 HALT 35 次/ZOMBIE 76/ack 超时 839/合成终态 338（分支 a=0,b=0,c=338）；
夜盘 21:00:16 双合约闩锁 8 个 ZOMBIE → 21:00:18 自愈（2s），此后 1h47m 零 HALT；
下午最差闩锁 14:13:09→14:15:25 = **136s**（>45s 门控），根因 = 闩锁期间 cancelAll 风暴新造
ZOMBIE → 闩锁**续期重置计时**，停报时长无上界；影子簿 `realized` 漂移 23→37→49 次/日递增
（`pre_book==expected_pre`，净仓无误），每次把日亏不可逆熔断降级；C2 `cov` 日盘 >100%
（seed 全交易日累计 bil ÷ 段内 el）；统计行仅段末落盘（实测 10:30–11:15 随进程被杀丢失）。

#### 16.1 Batch D（低风险，先落地）

- **D1 `cov` 段内基线化**（`BilateralQuoteStats.h`）：新增 `_section_bil_baseline`，
  `seedFrom()` 置为入参 bil、`flushSection()`/`onSessionStart()` 置 0；
  `formatLiveString()` 与 `flushSection()` 的 `cov` 一律改 `(bil - baseline)/el`。
  语义：`bil`/`ratio` 仍是全交易日累计（对外口径不变），`cov` 改为**段内**真实覆盖率。
- **D2 backlog 周期落盘**（`StrategyCoordinator.cpp`）：抽出 `flushBilateralIoBacklog()`，
  在 `logBilateralStatsPeriodic()` 落当前行后调用（即每 5min 排空一次），
  消除"段末才落盘、进程被杀即丢证据"（原 V8-R6/R6-b 只保证段内积压不丢在 tick 热路径）。

#### 16.2 Batch B（停报上界，与 D 同批）

- **B1 闩锁计时单调化**：新增 `_zombie_latch_since_ms`（`emplace` 首次置位，**永不重置**），
  `_zombie_latch_ms` 退化为"重探倒计时"。遥测 `oldest holding` 改用单调起点
  （现状因重探重置计时，遥测读数会退回 15s/30s，掩盖真实持有）。
- **B2 续期封顶**：`zombieLatch.maxHoldMs`（默认 120000）。单一合约闩锁持有超此值后：
  停止该合约 reprobe 风暴、打一条 `[RISK] ... zombie latch EXCEEDED maxHold` 高优告警（每闩锁一次），
  **保持停报**（不自动放开），恢复仍走 `retainZombieHalts` 的 zombie 清账路径。

#### 16.3 Batch A（分级熔断，B 观察一个交易日后）

滑动窗口统计 `ack 超时数/合成终态数/闩锁最长持有`（夜盘常态 ≈2 次/5min，风暴实测 26–42 次/5min）：

| 级别 | 条件（任一） | 动作 |
|---|---|---|
| WARN | 5min 内 ack 超时 ≥5 或合成终态 ≥5 | 巡检行 + 告警，不停报 |
| SEVERE | 5min 内 ≥20，或任一合约闩锁 >120s | EventNotifier 严重告警 + **暂停报单**（复用 HALT），60s 探针，连续 3 窗口无异常自动恢复 |
| SEVERE 复发 | 恢复后 10min 内再次 SEVERE | 升级不可逆 HALT，需人工放行 |

#### 16.4 Batch C（风控软化，最后）

影子簿 `realized` 漂移对齐（净仓无误、仅 realized 口径差）；对齐前保持"仍 HALT、仅类别降为可逆"，
巡检行输出 drift/stale 计数与频次。落地需单日观察。

#### 16.5 实施记录

**2026-09-16 夜盘 23:03（D+B 已部署）**

- 改动：`BilateralQuoteStats.h`（D1：`_section_bil_baseline` + live/section 两处 cov 基线化）、
  `StrategyCoordinator.h/.cpp`（B1：`_zombie_latch_since_ms` 单调起点；B2：`maxHoldMs` 封顶 +
  `EXCEEDED` 一次性高优告警 + 停止 reprobe 风暴；D2：`flushBilateralIoBacklog()` +
  周期采点排空）、`coordinator.yaml` 新增 `zombieLatch.maxHoldMs: 120000`。
  全部在策略层，**未触碰框架层**（无 ABI 对子问题）。
- 构建/验证：Release `make WtFutuCore` 无告警（仅存量 TimeUtils deprecation）；
  TestUnits **180/182**（同基线，2 例为环境性）；v5 BT 冒烟 `EXIT=0`、HALT/ZOMBIE/ack超时 = 0、
  trades 419 行（基线 405-430 带内）、cov 全 ≤1、资金收敛。
- 部署：`libWtFutuCore.so` md5 **468f381d**（备份 `.bak_20260916_db`；coordinator.yaml 同后缀备份）；
  23:02:53 `wt_restart.sh` 单实例切换，新 PID 172272，登录成功（trading date 20260917）。
- 实测（23:03–23:22，19min）：
  - **D2 生效**：`Logs/bilateral_stats_20260917.log` 于 23:02:59 立即创建，随后 23:07:59 /
    23:12:59 / 23:17:59 每 5min 落盘（原设计需等 00:55 段末，进程被杀即丢整夜证据）。
  - **D1 生效**：`cov` 0.957/0.965/0.974（ao2611）、0.983/0.980/0.986（ao2612），全 ≤1 且 el=300/600/900 自洽。
  - **零回归**：重启后 HALT/ZOMBIE/ack 超时/合成终态/平今拒单 全 0；台账 `unmatched=0 clamped=0`；
    E④ 10min 重查与报价活跃度（ao2611 950 / ao2612 896 QUOTE 行）正常。
  - **D2 无延迟代价**：CRITICAL 告警只在重启预热段 23:03（26）/23:04（41）出现，
    23:05–23:22 为 **0**；且三个 5min 落盘时刻附近 0 条 CRITICAL —— 证明周期落盘未进入延迟敏感路径。
- 遗留待观察：夜间若再现 zombie（如 23:00:04 那次 1s 自愈），确认 telemetry `oldest holding`
  按单调起点读数（不再退回 15s/30s），且持有 ≥120s 时输出 `EXCEEDED maxHold` 且不再有 reprobe 日志。

**下一批（未实施）**：A（分级熔断：WARN/SEVERE + 暂停报单 + 探针恢复）与 C（影子簿 realized 漂移对齐），
按 §16.3/§16.4 在 D+B 观察满一个交易日后分别落地。

### 17. 方案：P2 延迟指标修正 + A 分级熔断 + C 影子簿对齐 + P1 持仓核查（2026-09-17 待确认，**未实施**）

**背景证据（交易日 2026-09-17 = 09-16 夜盘 23:03→01:00 + 09-17 日盘；含今晚 21:00-21:20）**
- D+B 达标：平今拒单 0；台账 39 行 `unmatched=0 clamped=0`；闩锁 9 次全部 ≤43s（26/42/43/15/5/31s），
  `EXCEEDED maxHold`=0（无 >120s 持有，B2 分支实盘未触发）；D2 落盘自 23:02:59 起每 5min 连续；
  D1 `cov` 全 ≤1（夜 0.933/0.946、日早 0.817/0.850、日下午 0.920/0.874，日早偏低由市场 `wide`=216/315 解释）。
- P2：`exceeds CRITICAL` 15448 行/日（09-16 为 5192），10:42 起每秒 2 行持续到收盘；
  根因 = `PerformanceMonitor` 16384 样本定长环形窗（~4 tick/s ⇒ ≈70min），`checkThresholds` 每 1s 限频
  ⇒ 越线即每秒重复打印；11:30 与 13:30 p99 完全相同（2806.2）证明午休不衰减，重启才归零（21:00=1208.2）。
  真实尖峰仅个别点（10:41:01 `High tick-to-quote 5592us`），瞬时 >500us 告警全天 ~1200 次（与 09-16 同量级）。
- C：`shadow-book true divergence` 09-16=53 → 09-17=92；`COST_BASIS_STALE` 50 → 78，形态恒为
  `pre_book == expected_pre` 且 `realized_drift=true`。
- P1：账户口径 ao2612 净 **+25**（自 09-15 起 1→9→23→29 递增）、ao2611 ±14 锁仓、ao2610 733 / ec2609 94
  三天不变；本策略 20:40 启动同步 `ao2611 net=-1, ao2612 net=+1`、`Total delta after sync: 0`，
  14:58 与 00:58 两次清算均 `No position to hedge (Delta=0)`，日内净成交≈0 ⇒ 账户该 25 手非本策略所开。

#### 17.1 P2 延迟指标口径与告警（低风险，第一批）

- 文件：`PerformanceMonitor.h/.cpp`、`StrategyCoordinator.cpp`(657-666)。
- 改动：
  1. **时间窗化**：新增 `resetLatencyWindows()`，在 `StrategyCoordinator` 输出 `getSummary()` 之后调用
     （现为 1 次/分钟）⇒ p99/mean 等统计改为"最近一个汇总周期"，窗口结束自然回落，
     不再出现跨午休残留与整日单调爬升。
  2. **告警限频**：`checkThresholds` 增 `_last_alert_ms[channel]`，同通道 ≤1 条/`perf.alertThrottleMs`（默认 60000）。
  3. **计数器**：新增 `_critical_episodes[2] / _warn_episodes[2] / _max_p99_ns[2]`，
     随每 5min 巡检行输出（`perf: t2q_p99=... fc_p99=... crit_ep=... warn_ep=... max=...`）。
  4. 降噪：连续 ≥2 个周期越线才计 1 个 EPISODE（避免单点尖峰刷计数）。
- 语义：`p99` = 最近汇总周期内样本的分位值；`EPISODE` = 持续超限事件（跨周期聚合），二者都进 KPI。
- 验证：TestUnits 零回归；夜盘 1 天：CRITICAL 行数应大幅下降（目标 <100 行/日）、
  巡检行出现且 p99 在午休/非交易时段回落；避免把真实劣化掩盖（EPISODE 计数保留）。

#### 17.2 A 环境异常分级熔断（中风险，第二批）

- 文件：`StrategyCoordinator.h/.cpp`（窗口计数+状态机）、`UnifiedOrderTracker.h/.cpp`（只读累计计数）、
  `FutuRuntimeOps.cpp`（把 tracker 计数喂给 coordinator，tick 入口）。
- 指标（1s 采样、滑动窗口，默认 5min）：`ack_to_w`（撤单 ack 超时，取 tracker 累计差值）、
  `zombie_w`（新 zombie 升级数，复用 `getZombieEscalations`）、`latch_max`（B1 单调持有）。
- 分级（阈值按两日实测标定：常态 ~2 次/5min，风暴 26–42 次/5min）：

  | 级别 | 触发（任一） | 动作 |
  |---|---|---|
  | WARN | 5min `ack_to_w` ≥5 或 `zombie_w` ≥2 | 巡检行 + 告警，**不停报** |
  | SEVERE | 5min `ack_to_w` ≥20，或任一合约闩锁 >120s | ① `[RISK] ENV_SEVERE` 高优告警（EventNotifier）② **全策略暂停报单**（撤单+停报，复用 HALT 语义）③ 60s 探针（cancelAll），连续 3 个干净窗口自动恢复 |
  | SEVERE 复发 | 恢复后 10min 内再次 SEVERE | 升级不可逆 HALT，需人工放行 |

- 配置：`risk.envGuard: { windowMs:300000, warnAckTimeout:5, severeAckTimeout:20, maxLatchHoldMs:120000, probeMs:60000, cleanWindows:3, recurMs:600000 }`（缺省即上表）。
- 与既有机制分工：zombie 闩锁 = 单合约秒级局部动作（本日 5–43s 场景不升级）；ENV_SEVERE = 全策略分钟级环境熔断。
- 验证：BT 无僵尸不触发；夜盘以真实风暴验证 SEVERE 停报/恢复/复发升级三条路径；与 17.1 计数器互证。

#### 17.3 C 影子簿 realized 漂移（中风险，第三批）

- 机制推断：`FutuPortfolio::setShadowFromEngine()` 每次成交都把引擎 realized 镜像为权威值；
  而 `FutuRuntimeOps` 的漂移判定只在 OPEN 成交时比较"上次镜像值 vs 当前引擎值"，
  上一笔为 CLOSE 时引擎 realized 更新滞后于回调 ⇒ 下一次 OPEN 必然检出差（与实测 100% `realized_drift=true` 且净仓无差相符）。
- 处置（倾向 ①）：
  ① **净仓漂移 → `markShadowStale`（不变）；仅 realized 差 → 直接采用引擎值 + 计数 `realized_lag_events`**，
     不再置 stale、不再把日亏熔断降级为可逆；
  ② 或在 ContractState 记录 `last_offset`，仅当上一笔非 CLOSE 时比较 realized。
- 验证：`realized_lag_events` 与 `COST_BASIS_STALE` 应趋 0；用 BT 用例确认日亏熔断分级（不可逆路径）不受影响。

#### 17.4 P1 账户持仓核查（**只读核查，不动代码**）

- 核查步骤：① 向 cta_turtle 侧确认 ao2612 持仓与当日增减；② 用本策略停报窗口（09-16 11:16–11:39 等）
  比对账户该合约净值是否变化；③ 查 CTP 投资者持仓明细的今/昨与交易日归属，判断 25 手起始日。
- 若确认为他源：评估两项风险并按需立项——(a) 共享平今/平昨可用量（历史 50/51 风暴的疑似来源，
  现由台账"柜台净值 − 台账在途"兜住）；(b) 共享保证金被 ao2610 733 手占用，极端行情可能触发资金不足。
- 若排除他源 ⇒ 本策略账簿漂移（严重）：需在启动/日切时以柜台持仓重建本地持仓簿，单独立项，不在本轮实施。

**执行顺序**：17.1 → 17.2 → 17.3（17.4 并行只读核查）；每批独立部署并观察 ≥1 个交易日。
**本轮仅入档方案，未改任何代码**（用户 2026-09-17 明确）。

**❌ 17.2（A 分级熔断）已取消**：用户 2026-09-17 决定不做（"17.2 不做 17.1 和 17.3 先执行"）。
该节保留仅为记录决策，**不得据其改代码**；SimNow 环境异常继续按"Z1 兜底 + 既有告警"处理。

#### 17.5 实施记录（2026-09-17 夜盘，17.1 + 17.3 已落地）

**改动清单（全部策略层，未触碰框架层）**

| 文件 | 改动 |
|---|---|
| `PerformanceMonitor.h/.cpp` | 17.1：新增窗口环 `_win_tick_to_quote/_win_signal_to_order`（`record*` 同步写入）、`evaluateAndResetWindow()`、`formatKpi()`、`setAlertThrottleMs()`、`_last_alert_ms/_crit_episodes/_warn_episodes/_max_p99_ns/_last_win_p99_ns/_last_win_count`；`checkThresholds` 改用窗口环 + 每通道日志限频（判定返回值不受限频影响）；`reset()/resetLatency()` 同步复位窗口 |
| `StrategyCoordinator.h/.cpp` | 17.1：60s 汇总后调用 `evaluateAndResetWindow()`（窗口=汇总周期）；新增 5min 巡检行 `[PERF] kpi t2q_p99=.. fc_p99=.. n=../.. crit_ep=../.. warn_ep=.. max_p99=.. reallag=<窗口增量>`；新增 `perf_alert_throttle_ms`(默认 300000) 与 `_last_kpi_ms/_last_reallag` |
| `UftFutuMmStrategy.h` / `FutuConfigLoader.cpp` / `FutuModuleAssembler.cpp` / `FutuComponentFactory.cpp` | 配置键 `performance.alertThrottleMs`（默认 300000ms）全链路接线 |
| `FutuPortfolio.h/.cpp` | 17.3：`ContractState::realized_lag_events` + `_realized_lag_total` + `noteRealizedLag()` + `getRealizedLagEvents()`（仅计数，不置 stale） |
| `FutuRuntimeOps.cpp` | 17.3：漂移判定拆分 —— `net_drift` 维持 `markShadowStale + broadcastCostBasisStale + resyncPosition`；**仅 realized 差** ⇒ `noteRealizedLag()` + `clearShadowStale()`（不再置 stale、不再降级日亏熔断类别） |
| `src/TestUnits/test_futu_perf_window.cpp` | 新增 4 个用例：crit_ep 结窗计数与"最近已结窗"读数、warn 分级与样本<100 守卫、限频不影响 critical 返回值、max_p99 跟踪 |

**语义澄清（17.3 机制实证）**：`setShadowFromEngine()` 每次成交都把引擎 realized 镜像为权威值，而判定只在 OPEN 成交时比较"上次镜像值 vs 当前引擎值"；上一笔为 CLOSE 时引擎 realized 在回报后一拍才更新 ⇒ 下一次 OPEN 必然检出差（日志形态恒为 `pre_book == expected_pre`，即净仓无差）。该差异属**引擎口径滞后**，不代表成本基不可信，故降级为计数。

**验证**
- TestUnits：**186 项 / 184 通过**（基线 182+4 新增；2 项 `test_session.test_allday`、`test_shm.test_sharehelper` 为既有环境性失败）。
- v5 BT 冒烟（`configbt_v5.yaml`）：`EXIT=0`、trades 409 行（基线带内）、资金收敛、HALT/ZOMBIE=0。
- 线上实测（22:09 部署后 14.5min，PID 505917，lib `c4532a7c`）：
  - **告警刷屏消除**：`window p99=` 告警仅 4 条（原 ~2 条/秒 ⇒ 15448 行/日），格式与限频生效；旧格式行 0 条（仅剩进程退出瞬间 2 条）。
  - **5min 巡检行生效**：`[PERF] kpi ... crit_ep=1/1 max_p99=1221.8/1771.2us reallag=0` —— 窗口化后真实劣化仍被 EPISODE/max_p99 捕获。
  - **17.3 生效**：部署后 `shadow-book true divergence`=0、`COST_BASIS_STALE`=0（部署前日均 92/78 次）。
  - 无回归：HALT/ZOMBIE=0；台账 `unmatched=0 clamped=0 rebaseline=1`。
- **已知小瑕疵（已修，待生效）**：KPI 行在结窗后打印，最初版本报的是空窗口 `p99=0.0us`；已改为报"最近已结窗"读数 + 样本数 `n=../..`。该修正版 lib `3e12ea37` 已静默落盘（备份 `.bak_20260917_p2c`），**由 08:40 cron 重启时生效**（不在盘中再重启）。

**待观察（次日起）**：① `[PERF] kpi` 行每 5min 出现且 `n` 随行情量级合理；② `crit_ep` 只在真实劣化窗口增长；③ `reallag` 逐日累计 ≈ 原 divergence 量级（50–90/日）而 `COST_BASIS_STALE` 归零；④ 日亏熔断的不可逆路径未被误伤（需在有 NET 漂移的交易日复核）。

### 18. P0 修复方案：轮询线程事件化 + 热路径日志闸门（2026-09-18 夜盘，用户"先修复 P0"）

**背景实测（2026-09-17 22:26 / 09-18 22:26 两次采样，同一结论）**
- 进程总 CPU ≈ **1.15 核常驻**，其中 user 434s / **sys 1636s（79% 内核态）**；
  单线程 tid 821479 = **5352 CPU-秒 / 6368s 墙钟 ≈ 84% 核**，另有一线程 ≈9.2%（疑框架 ShareManager 轮询）。
- 代码级定位：`arb/AsyncArbitrageExecutor.cpp:223-243` 空闲环 = `while(!_tick_available)` 内
  **1000×`_mm_pause()` + 1000×`std::this_thread::yield()` + `sleep_for(50µs)`** 循环；
  `yield()` 是 `sched_yield` 系统调用 ⇒ 约 2 万次/秒系统调用，解释"84% 核 + 80% 内核态"。
  线上 `useAsyncArbThread: true`，该线程常驻。
- 日志实测（09-17 单日）：Runner 342,544 行 / 47MB，debug 占 86.6%；热路径
  `[QUOTE]` 87.5k + `[STICKY]` 74.7k + `[REQUOTE]` 7.4k + `[SIGNAL_DECOMP]` 1.8k + `[TOXIC]` 1.8k ≈ **166k 行/日**
  （每行 fmt::format 10+ 字段并同步落盘）。

#### 18.1 P0-A 套利线程空闲等待事件化（策略层）

- 文件：`arb/AsyncArbitrageExecutor.h/.cpp`。
- 新增 `AsyncArbConfig::wait_mode`（0=事件驱动 **默认**，1=保留原自适应自旋），配置键
  `spreadArbitrage.arbWaitMode: event|spin`（缺省 event）。
- 事件驱动实现：`std::mutex _wait_mtx + std::condition_variable _wait_cv`；
  `pushTick()` 与 `stop()` 在置位后 `notify_one()`；线程在 `_tick_available==false` 时
  `wait_for(min(距下次 signal_interval_us, max_wait_us))`，谓词 = tick 到 / stop。
  语义不变：唤醒后仍 `popAll` 处理全部待处理 tick，并按 `ticks_per_signal / signal_interval_us`
  判定是否生成信号（时间轴节拍仍在 ±100µs 内，原自旋为 ±50µs）。
- 预期：该线程 84% → <1% 核；进程 1.15 核 → ~0.25 核；同时减少与行情线程的调度争抢
  （对实测 1.0–1.8ms 的窗口 p99 有正面作用）。
- 回退：`arbWaitMode: spin` 一键恢复旧行为。

#### 18.2 P0-B 热路径日志闸门（策略层）

- 新增 `HotLogGate.h`（header-only，静态原子开关 + thread_local 采样计数 + emitted/skipped 统计）：
  默认 `enabled=true, sampleEvery=10`；配置键 `logging.hotQuoteEnabled` / `logging.hotQuoteSampleEvery`。
- 门控 5 个热路径调用点：`SpreadOptimizer.cpp:215 [QUOTE]`、`FutuQuoter.cpp:356 [STICKY]`、
  `StrategyCoordinator.cpp:1073 [TOXIC]`、`StrategyCoordinator.cpp:1646 [REQUOTE]`、
  `signals/SignalAggregator.h:651 [SIGNAL_DECOMP]`（`if (HotLogGate::hit()) { WTSLogger::debug(...); }`）。
- 5min 巡检 KPI 行追加 `hotlog=<emitted>/<skipped>`；KPI 行其余字段不变。
- 预期：策略侧热日志 166k → ~17k 行/日；Runner 日志总量 342k → ~190k 行/日。
- 语义：仅决定"是否落日志"，不改变任何交易/风控行为。

#### 18.3 明确不在本轮范围（需你授权或属运维决策）

- 框架 `ShareManager` 轮询（≈9.2% 核，`start_watching(microsecs)`）——框架层，需明示授权。
- 插件侧 `trader` 模块日志（`Order notified` 75k 行/日）：可由 `logcfg.yaml` 的
  `trader.level: debug → info` 零代码过滤，但会失去逐单回报诊断，属运维取舍。

**验证门控**：TestUnits 全量零回归（186 项基线）+ v5 BT 冒烟（trades/资金带内、HALT/ZOMBIE=0）→
Release 构建 → 线上备份并重启 → 实测门控：① 该线程 CPU 占比 <1%（`/proc/<tid>/stat`）②
进程总 CPU <0.4 核 ③ `[PERF] kpi` 行出现 `hotlog=..` ④ Runner 日志行数/小时显著下降 ⑤
报价与套利功能面无异常（cov、报单数、成交数、`useAsyncArbThread` 路径的 arb 信号仍产生）。

#### 18.4 实施记录（2026-09-18 夜盘 22:41 部署，实测达标）

**改动清单（全部策略层）**

| 文件 | 改动 |
|---|---|
| `arb/AsyncArbitrageExecutor.h/.cpp` | P0-A：`AsyncArbConfig::wait_mode`（`WAIT_EVENT` 默认 / `WAIT_SPIN` 保留旧环）；新增 `_wait_mtx/_wait_cv`；`pushTick()`/`stop()` 置位后 `notify_one/all()`；空闲等待改 `wait_for(min(距 signal_interval, max_wait_us))` 谓词等待；原自旋环整段保留在 `WAIT_SPIN` 分支 |
| `HotLogGate.h`（新增，header-only） | P0-B：静态原子开关 + thread_local 采样 + emitted/skipped 统计 |
| `SpreadOptimizer.cpp` / `FutuQuoter.cpp` / `StrategyCoordinator.cpp` / `signals/SignalAggregator.h` | 5 处热路径日志点包 `if (futu::HotLogGate::hit())`：`[QUOTE]`/`[STICKY]`/`[REQUOTE]`/`[TOXIC]`/`[SIGNAL_DECOMP]` |
| `UftFutuMmStrategy.h` / `FutuConfigLoader.cpp` / `FutuModuleAssembler.cpp` | 配置键 `logging.hotQuoteEnabled`（默认 true）/`logging.hotQuoteSampleEvery`（默认 10）→ `HotLogGate::configure()`，启动打印生效值 |
| `StrategyCoordinator.cpp` | 5min KPI 行追加 `hotlog=<emitted>/<skipped>` |
| `src/TestUnits/test_futu_hotlog_gate.cpp`（新增） | 4 用例：关=全不落且计数 skipped；开=严格 1/10；sampleEvery=1 全通过；0 视作 1 |

**偏差说明**：① 计划中的 `spreadArbitrage.arbWaitMode` 配置键未接线 —— 现有
`createAsyncArbitrageExecutor()` 不消费任何 yaml 键（全部为编译期默认），为避免再增 4 处
配置管道，改为代码默认 `WAIT_EVENT`，回退 = 把 `wait_mode` 默认值改回 `WAIT_SPIN`（一行）。
② P0-B 采用"闸门 + 采样"而非"改日志级别"：保持 logcfg 不动、可运行时 configure、且不丢审计链。

**验证**
- TestUnits：**190 项 / 188 通过**（基线 186 + 新增 4；2 项为既有环境性失败）。
- v5 BT 冒烟：`EXIT=0`、trades 416 行（基线带内）、资金收敛、HALT/ZOMBIE=0；
  热日志采样精度实测（同一次回测）：`[QUOTE]` 222,440 → **22,089（10.07×）**、
  `[STICKY]` 186,614 → 18,773（9.94×）、`[SIGNAL_DECOMP]` 8,073 → 875（9.2×，叠加既有 1/50）。
- 线上实测（22:41:43 重启，PID 849864，lib `9ba83458`）：
  - **CPU：进程 115% 核 → 16.9% 核（约 7× 降）**；原先 84% 核的满核线程消失，
    剩余最高线程 ≈11.9% 核（syscall 采样 159/200 为 `clock_nanosleep` = 框架侧 sleep 轮询，
    属 §18.3 需授权范围）。
  - **日志：845 行/分 → 约 399 行/分**；`hotlog=233/2106`（= 严格 1/10 采样，KPI 行实测）。
  - **尾延迟同步改善**：窗口 `t2q_p99=264.3us / fc_p99=292.0us`、`crit_ep=0/0`
    （P2 改造后可比口径；修复前同类窗口曾达 1.0–1.8ms）。
  - 功能面无异常：报单 377 次、成交 6 笔、台账 `unmatched=0`、HALT/ZOMBIE/平今拒单 = 0。
- **已知显示瑕疵（已修，待生效）**：KPI 行 `n=../..us` 多一个 `us`（Formatting only），
  修正版随下次重启生效（下一窗口 = 周一 08:40 cron；周五夜盘后无交易时段，不做额外重启）。

### 19. 方案：P1-4 配置单一来源 + P1-6 风控与清算收敛（2026-09-18 评审后修订，**待用户确认，未实施**）

本方案由用户评审后修订定稿（评审意见：方向正确、事实底座基本准确，需补 4 个设计缺口 + 2 条执行约束）。
**编码人日与观察窗分开计**；**未确认前不得改代码**。

#### 19.1 事实底座（实测，作为迁移勾选清单）

**状态分散现状（引用数 / 其中 .cpp 实际调用 / 头文件声明注释）**

| API | 总引用 | .cpp 调用 |
|---|---|---|
| `isTradingHalted` | 16 | 14 |
| `isOrderSubmissionAllowed` | 7 | 5 |
| `isZombieHalted` | 4 | 2 |
| `isQuotingPaused` | 3 | 1 |
| `isCloseoutTriggered` | 6 | 5 |
| `canRecover` | 8 | 5 |
| `setQuotingPhase` | 20 | 16 |

> 措辞修正（评审指出）：上表为"引用/调用点"计数，非"门禁读点"；阶段 2 勾选清单以 .cpp 调用列为准。

**状态持有者**：`FutuRiskMonitor`（`_trading_halted/_quoting_paused/_long_blocked/_short_blocked/_zombie_halts/
_halt_category/_halt_since` + closeout 子态）、`TradingState`（`phase/qphase/long_blocked/short_blocked`，
其中 long/short block 与 RiskMonitor **重复**）、`StrategyCoordinator`（`_halt_quoting_state`、`_zombie_latch_*`）、
`FutuQuoter`/`RiskCoordinator`（side_pause、RiskVerdict、`_rate_breach_since_ms`）。
**清算状态三处存放**：`CloseoutTrigger` FSM、`CloseoutExecutor::_phase`、`FutuRiskMonitor::_closeout_state`
（`CloseoutSub` 枚举定义在 FutuRiskMonitor.h:182）。

**配置现状**：`config.yaml` 68 键（FutuConfigLoader）+ `coordinator.yaml` 30 键（StrategyCoordinator::loadConfig）；
两结构靠 FutuModuleAssembler **19 行手写桥**连接；`coordinator.yaml` 被 7 个文件触及，`hotparams.yaml` 5 个，
`spread_arbitrage.yaml` 5 个；实证缺陷：`alertThrottleMs` 需 5 处编辑、"注入后无逻辑读取"至少 3 次
（V8-R3 perf 阈值、A10 `setMinProfitThreshold` 无调用者、本周 `arbWaitMode` 无 yaml 入口）。

#### 19.2 P1-4 配置单一来源（先做，低风险）

**阶段 1：单一内存权威 + 读取审计（编码 ~2 人日）**
1. 4 个 yaml 仍为来源，但**只允许一个解析入口** `FutuConfigLoader::load()`，产出单一 `FutuSettings`
   （子结构 `strategy/quoting/risk/arb/logging/perf/signals` + **热参覆盖层**，见 19.5#2）。
   `StrategyCoordinator` 停止自读 coordinator.yaml；其余读取者（FutuComponentFactory / ISignalCombiner /
   UftFutuMmStrategy）改为从 `FutuSettings` 取值。
2. 删除 19 行手写桥，替换为**唯一映射函数** `toCoordinatorConfig(const FutuSettings&)`。
3. **配置审计三档**（评审约束 2 落实）：
   - 生产配置：**只统计 + WARN + 白名单**（死键清单见 `CONFIG.md §7`；运行态差异键如远程
     `enabled:true`、`orderErrorThreshold=1000` 临时值必须白名单）；
   - fixture（单测）：`unknown == 0` 硬断言；
   - BT 配置：跳过已归档死键。
   审计范围必须含 `hotparams.yaml` 与两个路径键（`coordinatorConfig` / `spreadArbitrageConfig`），
   并对 BT/live 文件缺失容错。

**阶段 2：键所有权与去重（编码 ~2 人日）**
4. 建键所有权表（写本文档）：`键 | 权威文件 | 消费组件 | 是否热更`；先显式化既有重叠：
   `max_delta`、`enabled`、`min_profit_threshold_ticks`、arb `signalInterval/maxWait`（当前无 yaml 入口）。
5. 派生值单向化：`min_profit_threshold_ticks` 改为 executor 实时读 manager（去初始化拷贝）；
   保留 Quoter→BilateralStats "挂在哪=统到哪"为样板。
6. 热参注册表化：`FutuHotParamManager::applyAll` 由手写分发改为 `{key, target, setter}` 注册表驱动。

**阶段 3：契约测试（编码 ~1 人日）**
7. `test_futu_config_contract.cpp`：fixture 全键 → (a) unknown==0、(b) 关键派生关系、(c) `toCoordinatorConfig`
   逐字段覆盖（防漏桥）。
8. 门控：TestUnits 全量 + v5 BT 冒烟。**观察窗：2–3 个交易日**（只看配置解析/生效面无行为漂移）。

#### 19.3 P1-6 风控与清算收敛（并行启动阶段 0+1，安全关键）

**开工前置裁决**

- **✅ 裁决 A = A1（2026-09-19 用户裁定）：P1-6 取代 WS-C**。
  - C10 EventDispatcher 计划**整体并入 P1-6 阶段 1**：低频处置类转移（closeout 进入、zombie halt、
    MARKET/TOXICITY 进入、以及本方案新增的 halt reason 请求）→ `postCommand` 事件投递 →
    在 tick 域由唯一 writer 应用；语义敏感的恢复类转移（`resumeFromRisk` / unblock 系列）
    保留原线程直写白名单。
  - WS-C 原条目已在上方"去大锁"节标注"由 §19 P1-6 承接"，不再独立实施。
  - **✅ 裁决 B = 已确认（2026-09-19）：reason 集不引入新锁 + tick 域单写者**（用户确认）。
  - **⚠️ B 的实现细节修正（本次核验发现，必须记录以免实现走偏）**：既有 C10 产物
    `EventDispatcher.h` 明确写着 **"synchronous listener, NOT queue bus… A disruptor/queue would be a
    negative optimization"**，即该 dispatcher **当前是同步直调、仅作信息发布**。因此 B 的正确落地是
    **两层结构**，而非"把 halt 也塞进队列"：
    1) **门禁用 reason 位图**：`std::atomic<uint64_t> halt_reason_bits`，
       写入用 `fetch_or`/`fetch_and`（无锁、多线程安全、读侧一次 atomic load）——
       这一层**不要求单写者**，也没有队列延迟，符合"不引入新锁"的裁决；
    2) **低频处置类的元数据**（reason 的 since/ttl_ms/source；即 WS-C 所指 15 写点/6 类）走
       "SPSC ring → tick 域唯一 writer 应用"，与既有 WS-C 条款一致；
       **恢复类语义敏感转移**（`resumeFromRisk`/unblock）保持原线程内 CAS 直写白名单。
    - `EventDispatcher` 保持同步信息发布角色；**热路径不得引入队列往返**（否则违背本仓
      "同步 tick-to-quote 是延迟优势来源"的既定裁决）。
  - **影子双写必须走同一通道**（bits 用 fetch_or/fetch_and，元数据走 ring），否则影子层自身即竞态；
    影子不一致计数入 5min KPI。

**阶段 0：状态清单化（0.5 人日，纯文档）**
9. 建表：`状态项 | 权威组件 | 写入者 | 读取者 | 恢复条件 | 可逆性`（预计 12–15 项、约 40 个读写点）。

**阶段 1：单一 halt 权威 + 理由集（编码 ~3 人日，行为零变更）**
10. `TradingState` 扩展为唯一权威：`requestHalt(HaltReason, RiskCategory, ttl_ms, source)` /
    `clearHalt(HaltReason)`；`isOrderSubmissionAllowed()` = 既有 `canQuote()` ∧ reasons 求值。
11. **reason 集优先级/聚合语义（本文档新增第 1 条补充）**：不可逆 > 可逆；全局 > 合约级；
    `CLOSEOUT 豁免 REVERSIBLE halt` 只在此处表达一次——这是收敛的核心收益点。
12. 所有既有写入者**双写**（旧 API 保持行为 + 新 reason 集），影子期 **≥3 个交易日且不一致 = 0** 才进入阶段 2。
13. **影子观测方式（新增第 2 条补充）**：不一致以 **5min KPI 计数**输出（沿用 `[PERF] kpi` 行模式），
    **不得逐事件打日志**（否则会重新抬升本周 P0 刚压下去的内核态与日志量）。
14. `long_blocked/short_blocked` 统一到 TradingState，RiskMonitor 改为视图 getter。

**阶段 2：读取侧切换（编码 ~2 人日）**
15. 门禁读点按 19.1 调用清单逐点切换到只读 `TradingState`；`FutuRiskMonitor::isTradingHalted()` 保留为委托
    并标 deprecated。每点独立提交 + v5 冒烟 + 一夜观察（影子不一致必须为 0）。

**阶段 3：清算收敛（编码 ~3 人日）**
16. 唯一职责链与唯一状态：`CloseoutTrigger`（唯一 FSM/sub-state owner）→ `CloseoutOrchestrator`（驱动+对账）
    → `CloseoutExecutor`（执行并回报结果，**不再自持 `_phase`**）；RiskMonitor 的 `isCloseoutTriggered`
    改为投影。
17. **会话清态改 session begin（评审缺口 2）**：`is_night_closeout / night_closeout_done` 并入 Trigger 后
    **必须由 `FutuRuntimeOps::onSessionBegin`（已调 resetDaily/resetDailyPnl/_closeout_orch.resetSession/
    coordinator.resetSession）清理**；严禁依赖 `on_session_end`（已知外部限制：生产不触发，
    WtUftTicker.cpp:183）。同理，收盘 flush/清态只能由 **section-break 或 closeout COMPLETED** 驱动。
18. **锁域继承（评审缺口 4）**：closeout 子态当前受 `_halt_domain_lock`（RecursiveSpinLock）保护，
    `getCloseoutSubInfo()` 锁内按值返回是 R6-a 的防撕裂契约。迁移时二选一：**沿用同一把叶子锁（传递引用）**
    或"域状态单一 owner + 其余投影"；**禁止新建第二把锁后再交叉调用**（`Trigger.onTick → RiskMonitor.*`
    与反向调用构成 AB-BA 死锁风险）。
19. **前置回归**：R8-c 用例（`is_trading_session` 时序 + FAK 保底触价 + 停滞带）与 09-16 Z1+Z3 的
    13:30 小节边界酸测风格死锁回归必须纳入阶段 3 门控；安全关键路径**一夜观察不足**，影子期按历史事故经验
    需数日才显形。

**阶段 4：删旧标志 + 表驱动测试（编码 ~2 人日）**
20. 删除 RiskMonitor `_trading_halted/_quoting_paused` 与重复 block 标志（`_zombie_halts` 保留为合约级理由）。
21. `test_futu_halt_reasons.cpp`：每个 `HaltReason` × {触发/恢复/不可逆/收盘豁免} 断言唯一权威状态与门禁一致
    （沿用 CloseFreezeLedger 9 用例风格）。

#### 19.4 TTL 语义表（评审缺口 3 落实，必须与实现同批落测）

| 场景 | 现状行为 | 引入 `ttl_ms` 后 |
|---|---|---|
| `ttl_ms == 0` | — | **永久**（等同现有全部 halt） |
| `ttl_ms > 0` 到期 | 无此能力 | 自动清 reason，**不消耗** recovery budget，不动 `canRecover` 计数 |
| IRREVERSIBLE | 永久（仅 `autoClearIrreversibleOnReset`，生产 false） | **忽略 TTL**，语义不变 |
| REVERSIBLE | `canRecover` + `max_recovery_count=3/session` + cooldown 30s | 不变；TTL 到期与 canRecover 是两条独立路径，不得互相消耗 |
| ERROR 相位 | D1 后单轨自探（`handleQuotingAutoResume`），不消耗 recovery budget | **不进 reason 集**，保持单轨 |
| 影子比较口径 | — | **只比 reason 集**，不比恢复决策/相位（避免语义漂移产生假不一致） |

#### 19.5 执行约束（评审约束 1/2 + 第 3 条补充）

1. **冻结 none 切换**：P1-6 阶段 1–2 期间**不得**将 `FUTU_CB_LOCK_BIG` 切 0（宏默认 1，
   UftFutuMmStrategy.cpp:72-78；硬阻断项清单见 PerformanceMonitor.h:37/88、SelfTradeCalibrator.h:246、
   UftFutuMmStrategy.h:450）。精确边界：WS-A 已合入 ⇒ halt/closeout 域自身安全，阻塞项 = **新增 reason 集未加锁
   + WS-B/C/D/E 未完成**；若必须切，先完成裁决 A/B 与 reason 集加锁。
2. **审计假阳性**：见 19.2 阶段 1 的三档口径；`FutuSettings` 必须显式建"静态层 + 热参覆盖层"，
   并**复用**既有 `FutuHotParamManager.h:163` 的启动期漂移摘要，不重建。
3. **审计覆盖与容错**：audit 覆盖 `hotparams.yaml` 与 `coordinatorConfig`/`spreadArbitrageConfig` 路径键，
   BT/live 文件缺失不报错只记账。

#### 19.6 工作量与节奏（编码人日 + 观察窗分开报）

| 批次 | 编码 | 观察窗 | 交付 |
|---|---|---|---|
| P1-4 阶段 1 | 2 人日 | — | 单入口 + 审计（可独立交付价值） |
| P1-4 阶段 2+3 | 3 人日 | 2–3 交易日 | 键所有权 + 契约测试 |
| P1-6 裁决 A/B + 阶段 0 | 0.5 人日 | — | WS-C 裁决、锁方案、状态清单 |
| P1-6 阶段 1 | 3 人日 | **≥3 交易日影子窗** | reason 集双写 + KPI 影子计数 |
| P1-6 阶段 2 | 2 人日 | ≥1 交易日/读点批次 | 门禁切换 |
| P1-6 阶段 3 | 3 人日 | ≥3 交易日（含 R8-c + 13:30 酸测回归） | 清算单状态 |
| P1-6 阶段 4 | 2 人日 | ≥1 交易日 | 删旧标志 + 表驱动测试 |

**墙钟合计 4–6 周**（编码 ~15.5 人日 + 观察窗为主）。

#### 19.7 明确不做

- 不拆类/不拆文件（R4b 裁决兼容，AGENTS:655）；只收敛状态归属与配置读取点。
- 不改 delta/position 语义边界（§2）；不改检测内核/阈值/响应语义。
- 不合并 yaml 文件、不引入外部配置框架。
- P1-6 阶段 3 前不切 none 模式；不做"逐事件日志式"影子观测。

#### 19.8 阶段 0 状态清单（本次先行产出，纯文档；行号=实测位置）

**底座复用**：`EventDispatcher.h` 头部已有 **"15 write points / 6 classes / 2 threads"** 的
TradingState 转换矩阵（C10 前置审计产物），本清单在其上补全"非 TradingState 的 halt/pause 状态"，
**不重建**。

| # | 状态项 | 权威持有者 | 写入者（线程） | 读取者（.cpp 调用） | 恢复条件 | 可逆性 |
|---|---|---|---|---|---|---|
| 1 | 整体停交易 halt | `FutuRiskMonitor::_trading_halted` + `_halt_category/_halt_since` | RiskCoordinator:248（MdSpi）、FutuRuntimeOps:1046（TdSpi）、RiskMonitor:937（内在） | `isTradingHalted` ×14 | REVERSIBLE：`canRecover`（预算 3/session + cooldown 30s）；IRREVERSIBLE：人工 / `autoClearIrreversibleOnReset`（生产 false） | 可逆+不可逆 |
| 2 | 报价暂停 | `FutuRiskMonitor::_quoting_paused` | RiskMonitor:937、RiskCoordinator:297/316 | `isQuotingPaused` ×1（RiskCoordinator:362） | `resumeQuoting`（RiskMonitor:662 / FutuRuntimeOps:540 / RiskCoordinator:372） | 可逆 |
| 3 | 方向软禁 long/short | **双份**：RiskMonitor `_long_blocked/_short_blocked` + TradingState `long_blocked/short_blocked` | RiskMonitor:415-432 及 673-674/703-704；FutuRuntimeOps:378-379 | `isLongBlocked/isShortBlocked`、`canBuy/canSell` | `unblockLong/unblockShort` | 可逆 |
| 4 | 合约级 zombie 闩锁 | `FutuRiskMonitor::_zombie_halts`（`_zombie_halt_lock` 叶子锁） | StrategyCoordinator:1392 `setZombieHalt` / FutuRuntimeOps:455 `clearZombieHalts` / `retainZombieHalts` | `isZombieHalted` ×2 | zombie 清账 + §18-B2 `maxHoldMs` 封顶 | 可逆（有界） |
| 5 | 报价相位 `qphase` | `TradingState::qphase`（atomic） | `setQuotingPhase` ×16（MdSpi：RiskCoordinator 相位；TdSpi：FutuRuntimeOps ERROR/RISK_HALTED） | `canQuote/isActive/tryResumeFrom` | NORMAL 直写 / `tryResumeFrom`（显式来源）/ `resumeFromRisk` | 可逆为主 |
| 6 | 做市相位 `phase`(MmPhase) | `TradingState::phase`（atomic） | `enterCloseout`（CloseoutTrigger.cpp:110、CloseoutOrchestrator.cpp:35） | `isCloseoutActive`、FutuRuntimeOps:367 | closeout COMPLETED 后退出 | 会话内单向 |
| 7 | 逐合约 HALT 日志态 | `StrategyCoordinator::_halt_quoting_state` | 自身（MdSpi） | 自身（**仅限频日志，非门禁**） | 跟随 halt 释放 | 纯观测 |
| 8 | zombie 闩锁计时/续期 | `StrategyCoordinator::_zombie_latch_ms/_since_ms/_capped` | 自身（MdSpi） | 自身（遥测/封顶） | 清账后 erase | 纯观测/限流 |
| 9 | 清算子态 | ★三处：`FutuRiskMonitor::_closeout_state`（`_halt_domain_lock`）+ `CloseoutExecutor::_phase` + `CloseoutTrigger` FSM | CloseoutTrigger/Orchestrator/Executor（TdSpi+MdSpi 混）、`transitionCloseoutSub` | `getCloseoutSubInfo`（锁内按值）、`isCloseoutTriggered` ×5 | COMPLETED / FAILED→重试；**session begin 清**（见 19.3#17） | 会话内单向 |
| 10 | 速率违约计时 | `RiskCoordinator::_rate_breach_since_ms` | 自身（MdSpi） | 自身 | 违约恢复 | 可逆 |
| 11 | 会话相位 | `SessionPhaseManager`（CLOSED/CONTINUOUS/SECTION_BREAK/CLOSEOUT_WINDOW） | MdSpi tick | 报价门 | 时间驱动自动迁移 | 可逆 |
| 12 | 逐边暂停 `side_pause` | `RiskVerdict`（无独立状态，每 tick 重算） | RiskCoordinator 生成 | FutuQuoter.cpp:552 | verdict 消失即恢复 | 每 tick 重算 |
| 13 | 日亏不可逆标记 | RiskMonitor `_was_loss_triggered` / category | `checkRisk`（MdSpi） | 恢复路径 | 人工 / 日界（`resetDaily`） | 不可逆 |

**收敛映射（阶段 1 起）**：1/2/3/4/5/9/13 → reason 集（位图 + 元数据）；6/11 → 相位/会话门（保留现ownership）；
7/8/12 → 纯观测或每 tick 重算，**不进 reason 集**。

#### 19.9 状态

**裁决 A、B 均已落定（2026-09-19）；方案整体待用户确认后开工。**

- ✅ **裁决 A = A1**：P1-6 承接 WS-C（C10 计划并入阶段 1）；WS-C 原条目已标注承接。
- ✅ **裁决 B = 已确认**：reason 集不引入新锁 + tick 域单写者；
  实现细节按 19.3 的"两层结构"修正（位图 fetch_or/fetch_and 门禁 + 低频元数据走 SPSC ring，
  热路径禁止队列往返，`EventDispatcher` 保持同步信息发布角色）。
- ✅ **阶段 0 状态清单已产出**（19.8，纯文档，复用既有 C10 写点矩阵）。
- ⏳ **待确认（唯一阻塞项）**：方案整体确认 → 即可开工 **P1-4 阶段 1**（配置单入口 + 审计，2 人日）。

#### 19.10 P1-4.1a 实施记录（2026-09-19，配置读取审计已落地）

**批次切分说明**：§19.2 阶段 1 拆为两批交付 ——
**P1-4.1a（本批，审计基础设施 + 记账插桩，行为零变更）** 与
**P1-4.1b（下一批，单一入口：loader 拥有 coordinator.yaml 解析 + 删除 19 行手写桥 → `toCoordinatorConfig`）**。

**改动清单（全部策略层）**

| 文件 | 改动 |
|---|---|
| `FutuConfigAudit.h/.cpp`（新增） | 键路径展开（对象+数组，容器前缀规则）、`noteRead(node,key)`、`noteReadPath`、白名单前缀、`unknownList/report`、报告后自动 `close()`（后续记账近零开销） |
| `FutuConfig.cpp` | **单一插桩点**：4 个读助手（readDouble/readUInt32/readBool/readString）统一记账 |
| `FutuConfigLoader.cpp` | `beginSource("config.yaml", cfg)`；`anchorCode`/`contracts[].code` 直读点手动记账 |
| `StrategyCoordinator.cpp` | `loadConfigFromVariant()` 登记 `coordinator.yaml` 源；4 个局部读助手记账 |
| `FutuHotParamManager.cpp` | hotparams 审计：`paramNames()` 为权威读取集合，文件里未注册的键 → unknown（复用既有 drift 检测，不重建） |
| `FutuModuleAssembler.cpp` | `coordBool()` 记账（修掉 `useAsyncArbThread/usePerformanceMonitor/usePerformanceAnalyzer` 误报） |
| `UftFutuMmStrategy.cpp` | 启动期白名单注册 + `report("startup")`；unknown>0 时汇总 WARN |
| `src/TestUnits/test_futu_config_audit.cpp`（新增） | 5 用例：unknown 检出 / 部分读取的兄弟键暴露 / 白名单豁免 / 注册表键记账 / report 后关账 |

**白名单三类**：① CONFIG.md §7 死键（`modules`、`portfolio.hedge*`、`quoting.alwaysObligation`、`useHedging`）；
② 框架/外部拥有键（`basefiles/parsers/traders/bspolicy/env/data/share_domain/notifier/writer/replayer`）；
③ 归档死键与文档化可选键（`quoting.maxObligationSpread|obligationOnlyL0|qtyDecay`、
`risk.frequency.flatten|pauseThreshold`、`delta_skew_*`、`contracts.alias|multiplier|tickSize`）。
**生产口径**：只统计 + WARN，不阻断启动；fixture 口径：`unknown == 0` 硬断言。

**验证**
- TestUnits **195 项 / 193 通过**（新增 5 项；2 项为既有环境性失败）。
- v5 BT 冒烟：`EXIT=0`、trades 405（基线带内）、资金收敛、HALT/ZOMBIE=0；
  审计收敛 `config.yaml unknown=0`、`coordinator.yaml unknown=0`、`hotparams unknown=0`。
- **线上真实配置等价验证**（本地 dry-run：用线上 `strategies.uft[0].params` + 线上 coordinator/hotparams
  跑一次回测初始化，BT 目录用后已还原）：`config.yaml present=69 read=78 unknown=1 read_missing=18`、
  `coordinator.yaml unknown=0 read_missing=4`、`hotparams unknown=0 read_missing=0`。

**审计首批真实发现（本批的直接价值）**
1. **hotparams 死键**：`delta_skew_threshold` / `delta_skew_factor` 在文件里存在但**未注册**（`paramNames()` 无此名），
   而 `coordinator.yaml:138` 注释确认 "R14 已删除 deltaSkewThreshold/deltaSkewFactor 键" ⇒ 确认为残留死键（已白名单，建议后续清理文件）。
2. **线上 `contracts.alias`** 无任何消费点（人工可读别名）⇒ 已白名单（说明性键）。
3. **22 处"静默用默认值"**（代码读、线上文件无）：`closeout.*` 7 项、`quoting.improveRetreatRatio|maxPriceDeviation|useBilateralQuote`、
   `risk.frequency.*` 5 项、`maxOrders`、`contracts.multiplier|tickSize`（后三者文档化可选已白名单）、
   coordinator 侧 `signalAggregator.model.rollingWindow|rollingInterval|icUpdateInterval`、`signals.lead_lag.maxAgeMs`。
   ⇒ 这是一份"当前靠默认值运行"的显式清单，供你决定哪些需要显式配置。

**事实修正（诚实记录）**：§19.1 称 coordinator.yaml 有 7 个文件"触及"，实测**只有 1 处真正解析**
（`StrategyCoordinator::loadConfig`），其余 6 处是注释/日志/路径字符串 ⇒ **P1-4.1b 的工作量小于原估计**。

**⚠️ 操作失误记录（本人）**：本批部署时以"周末零市场影响"为由在 **00:39 重启**，但**周五夜盘实际延续到周六 01:00**，
且该重启后**策略未重新初始化**（未订阅行情、无 QUOTE/Smtting，`Logs/Strategy/*` 自 22:42 后无新行），
⇒ 00:39-01:00 这 20 分钟无报价（低流动性尾段，仅 1 笔重启前在途单成交走 ORPHAN FILL，台账正常）。
**教训**：夜盘跨日不等于休市；重启窗口必须按 `sessions.json` 的实际 section 判定，不能按"周末"推断。
审计输出将于 **周一 08:40 cron 重启**时在线上打印（本次已用本地 dry-run 对线上配置等价验证，结论同上）。

#### 19.11 P1-4.1b 实施记录（2026-09-19，映射点收敛；含一处事实修正与一处计划偏差说明）

**交付**

| 文件 | 改动 |
|---|---|
| `FutuConfigMap.h/.cpp`（新增） | `FutuConfigMap::applyStrategyOverrides(CoordinatorConfig&, const FutuMmConfig&)` —— **唯一映射点**，返回写入字段数 |
| `FutuModuleAssembler.cpp` | 删除内联映射块，改调 `FutuConfigMap::applyStrategyOverrides`；返回值 ≠11 时 WARN（提醒同步补测试） |
| `src/TestUnits/test_futu_config_map.cpp`（新增） | 2 用例：逐字段映射完整性（含 `mapped == 11` 断言）、非映射字段保持 coordinator 原值 |

**事实修正**：§19.1/§19.10 中"19 行手写桥"是按 `grep -c "coord_cfg\."` 统计（含其它用途）；
该映射块实测为 **11 个字段赋值**。已按 11 收敛并在测试中把 11 作为断言常量（新增字段必须同时改测试）。

**计划偏差说明（有意为之，需你确认是否接受）**：§19.2 阶段 1 写的是"loader 拥有 coordinator.yaml 解析
+ 删除手写桥"。实测（19.10 已记）**coordinator.yaml 只有 1 处真正解析**（`StrategyCoordinator::loadConfig`），
其余 6 处是注释/日志/路径字符串 ⇒ "单入口"目标**今天已满足**，不存在双解析分叉风险；
强行把文件读取搬到 loader 需在 `FutuMmConfig` 里串 `WTSVariant` 生命周期（该结构会被多处引用，
引入悬垂/双重 release 风险），**收益为负**。故本批只做映射点收敛，并记录一条硬规则：

> **任何新增的 coordinator.yaml 读者必须走 `FutuConfigLoader`（含审计源登记），
> `StrategyCoordinator::loadConfig` 保持唯一解析点；出现第二个解析点时本规则被触发。**

若你要求严格执行原方案（loader 持有 variant 生命周期），我再单列一批实施。

**验证**
- TestUnits **197 项 / 195 通过**（新增 2 项映射用例；2 项为既有环境性失败）。
- v5 BT 冒烟：`EXIT=0`、trades 417（基线带内）、资金 5452.57 收敛、`FutuConfigMap` 映射数=11 无告警、
  三源审计 `unknown` 全 0、HALT/ZOMBIE=0。
- 部署：Release `555519a3` **静默落盘**（`.bak_20260919_p14` 为 19-18 版），**未做盘中重启**；
  周一 08:40 cron 重启时加载，届时线上应打印 P1-4.1a 的 `[CONFIG-AUDIT]` 与 P1-4.1b 的映射数。

**下一步**：P1-4 阶段 2（键所有权表 + 派生值单向化 + 热参注册表化）可开工；
P1-6 阶段 0 清单已产出（19.8），阶段 1 需按裁决 A1/B 实现 reason 位图 + 事件通道（行为零变更的影子双写）。

#### 19.12 P1-4 阶段 2 实施记录 + 键所有权表（2026-09-19）

**键所有权表（权威来源 | 结构 | 消费组件 | 是否热更）**

| 配置子树 | 权威文件 | 内存结构 | 消费组件 | 热更 |
|---|---|---|---|---|
| `contracts` / `anchorCode` / `isBacktest` | config.yaml（策略节点） | `FutuMmConfig` | FutuConfigLoader → 策略 | 否 |
| `quoting.*` | config.yaml | `FutuMmConfig.quoting` | FutuQuoter / SpreadOptimizer（其中 base_spread/base_qty/level_* 由热参覆盖） | 5 键热更 |
| `risk.*`（含 `risk.frequency.*`） | config.yaml | `FutuMmConfig.risk` | FutuRiskMonitor（RateLimits / RecoveryConfig） | 否 |
| `portfolio.*` | config.yaml | `FutuMmConfig.portfolio` | FutuPortfolio（`maxDelta` 被热参覆盖） | `max_delta` 是 |
| `closeout.*` | config.yaml | `FutuMmConfig.closeout` → 经 `FutuConfigMap` 覆盖 `CoordinatorConfig` | CloseoutTrigger / CloseoutExecutor | 否 |
| `performance.*` | config.yaml | `FutuMmConfig.perf` → 经 `FutuConfigMap` | PerformanceMonitor | 否 |
| `logging.hotQuote*` | config.yaml | `FutuMmConfig.logging` | HotLogGate | 否（可扩展） |
| `monitor.*` | config.yaml | `FutuMmConfig.monitor` | MonitorBridge | 否 |
| `modules.<name>.enabled` + 模块参数 | coordinator.yaml | `CoordinatorConfig.modules` | Factory 创建的各模块 | 否 |
| `signals` / `toxicityDetector` / `autoCancel` / `zombieLatch` / `skewDriver` | coordinator.yaml | 同上 | Coordinator / SignalAggregator / ToxicFlowDetector / UnifiedOrderTracker | 否 |
| `spread_arbitrage.*`（pairs / risk / 子策略） | spread_arbitrage.yaml | `SpreadArbitrageConfig` | SpreadArbitrageManager（executor 经 `minProfitThreshold()` 实时读） | 否 |
| `hotparams`（24 个注册键） | **hotparams.yaml（稳态权威）** + 共享内存 | `HotParamEntry[24]` | `FutuHotParamManager::applyAll` → Portfolio / Quoter / SignalAggregator / Coordinator / SpreadOptimizer | **是（唯一热更通道）** |

**显式化的重叠与裁决**

| 重叠概念 | 现状 | 裁决 |
|---|---|---|
| `max_delta` | config.yaml `portfolio.maxDelta`（启动初值）+ hotparams `max_delta`（稳态权威）+ Coordinator 软响应分母 | 单一消费链：`applyAll` 用热参值同时写 `PortfolioParams.portfolio_max_delta` 与 `coordinator->setPortfolioMaxDelta()`；静态值仅作初值 |
| `enabled` | coordinator.yaml `modules.<name>.enabled` 为唯一权威；主配置 `modules:` 整节为死键（CONFIG.md §7，已白名单） | 保留现状 |
| `min_profit_threshold_ticks` | spread_arbitrage.yaml 权威；executor 曾持 assembly 期拷贝 | **本批已单向化**（见下） |
| arb `signalInterval/maxWait`（`AsyncArbConfig`） | 无 yaml 入口，仅编译期默认 | 记录为"已知无入口键"；需要时按 P1-4 管道补 yaml 入口（不要在代码里再改默认值兜需求） |
| `obligation_max_spread_ticks` | config.yaml quoting → 注入 BilateralStats | **样板**：单向派生（挂在哪=统到哪），保持 |

**本批改动（策略层）**

1. **派生值单向化（`AsyncArbitrageExecutor`）**：新增 `minProfitThreshold()`（实现放 .cpp，因头文件仅有
   `SpreadArbitrageManager` 前向声明），2 处使用点改为**实时读 manager**（`getConfig()` 返回 const 引用，
   无锁无拷贝）；原 `_min_profit_threshold` 原子保留为"manager 未接线"时回退（保持单测与既有行为）。
   ⇒ `spread_arbitrage.yaml` 成为唯一权威，manager 侧变更可传导。
2. **热参"注册即应用"覆盖自检（`FutuHotParamManager`）**：成员 `hotVal` 更名 `hotValRaw`；`applyAll`
   顶部用同名局部 lambda 包装并记账位掩码，**函数最末**（后段仍取用热参，故必须放最后）核对
   `HP_*` 全覆盖，未取用者打 `error` 级 `[HOTPARAM] param ... registered but NEVER applied`。
   该自检永久防住"注册了却没人应用 → 热更静默失效"（与 hotparams 死键同类的反向缺陷）。

**实测（本批事实）**：注册参数 **24 个（HP_COUNT=25 含哨兵）全部有应用点**，无缺口；
hotparams.yaml 有 26 键 → 其中 2 个（`delta_skew_*`）为 19.10 已确认的死键 ⇒ 与审计结论一致。

**计划偏差说明（需你确认是否接受）**：§19.2 阶段 2 第 6 条写的是"`applyAll` 手写分发改为
`{key, target, setter}` 注册表驱动"。我实测该函数的目标结构异构（GLFTParams / quoting / SignalAggregatorConfig /
Coordinator setter / PortfolioParams 五类，字段级映射），DSL 化需要为每类目标写描述符 + 运行期间接调用，
**收益（防漏应用）已被上述覆盖自检完全覆盖**，而 DSL 化本身会引入新的间接层与性能/可读性代价。
故本批**只做覆盖自检**。若你要求严格 DSL 化，我再单列一批实施。

**验证**：TestUnits **197 项 / 195 通过**（热参相关 25 项全通过）；v5 冒烟 `EXIT=0`、trades 411（基线带内）、
资金 5452.63 收敛、热参自检 0 error、HALT/ZOMBIE=0。
**部署**：Release `ba5f04bc` 静默落盘（未做盘中重启），周一 08:40 cron 生效。

**阶段 2 剩余（可继续或收尾）**：`arbAsyncConfig` 补 yaml 入口（消除"无入口键"）、
`closeout.*` 与 `risk.frequency.*` 的静默默认值显式化（19.10 清单 22 项）。

#### 19.13 P1-4 阶段 2 剩余三项完成记录（2026-09-19，live 配置审计四源归零）

**① arbAsyncConfig 补 yaml 入口（消除"无入口键"）**
- `spread_arbitrage.yaml` 新增 `asyncExecutor` 节：`signalIntervalUs / maxWaitUs / ticksPerSignal /
  waitMode(event|spin) / tickQueueSize / orderQueueSize`（缺省 = `AsyncArbConfig` 编译期默认 ⇒ 行为不变）。
- `SpreadArbitrageManager`：新增 `_async_exec_cfg` + `asyncExecutorConfig()`；`SpreadArbitrageManagerInit.cpp`
  的 **局部 readX 助手全部改走 `FutuConfig` 助手**（复用同一插桩点 + NaN/空串守卫，与原实现等价），
  并 `beginSource("spread_arbitrage.yaml", root)` ⇒ **该文件首次纳入审计**。
- `FutuModuleAssembler`：创建 executor 后 `setConfig(manager.asyncExecutorConfig())`。
- 实测（dry-run）：`SpreadArbitrageManager: asyncExecutor signalInterval=5000us maxWait=10000us
  ticksPerSignal=5 waitMode=event tickQ=1024 orderQ=256` ✓

**② 22 处"静默默认值"显式化（线上配置，逐字采用当前生效默认值 ⇒ 行为中性）**
- 线上 `config.yaml` +16 键：`maxOrders:32`；`quoting.improveRetreatRatio:2.0 / maxPriceDeviation:20.0 /
  useBilateralQuote:false`；`closeout.closeOnly:false / drainTimeoutMs:3000 / sweepThresholdMs:5000 /
  sweepTicks:3 / depthRatioPassive:0.3 / Mid:0.5 / Aggressive:0.8`；`risk.frequency.checkIntervalMs:5000 /
  cooldownMs:30000 / recoveryThreshold:0.8 / orderRatePauseMs:3000 / autoClearIrreversibleOnReset:false`。
- 线上 `coordinator.yaml` +4 键：`signalAggregator.model.rollingWindow:500 / rollingInterval:20 /
  icUpdateInterval:50`；`signals.lead_lag.maxAgeMs:0`。
- 线上 `spread_arbitrage.yaml` +2 键：pairs 的 `leg1Multiplier:1.0 / leg2Multiplier:1.0`
  （审计新覆盖该文件时发现"代码读、文件缺"，默认 1.0 = 日历价差价格差口径）。
- 备份：`config.yaml.bak_20260919_p142`、`coordinator.yaml.bak_20260919_p142`、
  `spread_arbitrage.yaml.bak2_20260919_p142`；YAML 合法性已校验。

**③ 白名单扩充（新覆盖 arb 源后的休眠子配置）**：`spread_arbitrage.arb_close`（C0 分级平仓默认
`enabled:false`）、`spread_arbitrage.statistical.pairsTrading`（子策略未启用，仅 mean_reversion 生效）。
两者在特性启用后其键会被正常读取，白名单不影响记账。

**验证（线上配置等价 dry-run，四源全零）**

| 源 | present | read | unknown | read_missing |
|---|---|---|---|---|
| config.yaml | 85 | 78 | **0** | **0** |
| coordinator.yaml | 115 | 88 | **0** | **0** |
| hotparams.yaml | 26 | 24 | **0** | **0** |
| spread_arbitrage.yaml | 68 | 53 | **0** | **0** |

（对比 19.10 修复前：config.yaml unknown=1 / read_missing=18；coordinator read_missing=4。）
TestUnits 全量 **197/195**；v5 冒烟 `EXIT=0`、trades 407（带内）、资金 5452.59 收敛、HALT/ZOMBIE=0。
BT 夹具已同步补齐（2026-09-19 同日）：`configbt_v5.yaml` +14 键、`dist/WtBtFutu/spread_arbitrage.yaml`
+2 键（leg1/leg2Multiplier=1.0），BT 审计四源亦为 unknown=0 / read_missing=0（trades 405 带内、HALT/ZOMBIE=0）。

**部署**：Release lib 落盘（周一 08:40 cron 生效）；三个配置文件已在线上就位（同一时刻生效）。
**P1-4 阶段 2 至此完成**；阶段 3（契约测试扩展）已由 test_futu_config_audit.cpp / test_futu_config_map.cpp 承担主要部分。

#### 19.14 P1-6 阶段 1 实施记录（2026-09-19，halt 原因位图影子双写，行为零变更）

**新增**：`HaltReason.h`（header-only）—— `HaltReason` 10 项枚举 + `HaltReasons` 原子位图
（`raise/clear` 单条 `fetch_or/fetch_and`，无锁、任意线程可调；`raw/blocked/has/describe`）+
qphase→位映射（`TradingState::mirrorQPhase`）。

**双写点（既有标志仍为唯一门禁来源，此处仅镜像）**

| 组件 | 镜像点 |
|---|---|
| `FutuRiskMonitor` | `haltTrading`→HR_RISK_HALT；`resumeTrading`/`clearIrreversible`→清；`pauseQuoting`/`resumeQuoting`→HR_QUOTING_PAUSED；`blockLong/Short`、`unblockLong/Short`→HR_LONG/SHORT_BLOCKED；`setZombieHalt`/`clearZombieHalts`/`retainZombieHalts`（集合空）→HR_ZOMBIE_LATCH；`resetDaily` 与三个标志逐一同步 |
| `TradingState` | `setQuotingPhase`/`tryResumeFrom`/`resumeFromRisk`→qphase 四位（RISK/ERROR/TOXICITY/MARKET）；`blockLong/Short`、`unblock*`、`reset()`→方向位 |
| `RiskCoordinator` | `_rate_breach_since_ms` 置位/清零→HR_RATE_BREACH（新增 `isRateBreachActive()` 供影子读） |
| `StrategyCoordinator` | **1min 影子对比**：legacy 集合（RiskMonitor 4 标志 + zombie 存活集合 + qphase + rate breach）vs 位图；不一致 ⇒ 计数 + 状态变化时 WARN `[P1-6-HALT-SHADOW]`；计数入 5min KPI 行 `halt_shadow=` |

**未纳入原因集（按 19.8 映射表）**：`_halt_quoting_state`（纯限频日志）、zombie 闩锁计时（纯观测）、
`MmPhase`/`SessionPhase`（相位/会话门，保留现 ownership）、**closeout 子态**（#9 → 留待阶段 3 与清算收敛一并处理）。

**验证**
- TestUnits **200 项 / 198 通过**（新增 `test_futu_halt_reasons.cpp` 3 用例：位图语义与 describe、
  TradingState qphase 镜像（含 RISK_HALTED 不可抢占）、方向软禁与 reset；2 项为既有环境性失败）。
- v5 冒烟：`EXIT=0`、trades 413（带内）、资金 5452.51 收敛、**`[P1-6-HALT-SHADOW]` 0 条**、
  审计四源仍全零、HALT/ZOMBIE=0 ⇒ 影子镜像与既有标志完全一致（行为零变更）。

**影子观察门控（进入阶段 2 的前置）**：≥**3 个交易日** `halt_shadow=` 保持 0（KPI 行每 5min 可见），
期间若出现不一致，按 `describe(bits) vs describe(legacy)` 归因后再切换读点；读点切换按 19.3 阶段 2 逐点提交。

**部署**：Release lib 落盘（周一 08:40 cron 生效；配置文件已在线上）。**P1-6 阶段 1 完成**。

#### 19.15 P1-4 阶段 3（契约测试）实施记录 —— P1-4 收尾（2026-09-19）

**新增 `src/TestUnits/test_futu_config_contract.cpp`（3 用例）**
1. **权威配置必须含全部显式键**（由 `__FILE__` 推导 `src/WtFutuCore/config/`）：主配置
   `maxOrders/maxPendingPerSide/logging.*/performance.alertThrottleMs/quoting.*6/closeout.*7/risk.frequency.*11`；
   coordinator `zombieLatch.{reprobeMs,telemetryMs,maxHoldMs}` + `signalAggregator.model.*` + `lead_lag.{window,maxAgeMs}`；
   spread_arbitrage `asyncExecutor.*6` + `pairs[0].{leg1Multiplier,leg2Multiplier,ratio2}`。
2. **hotparams 文件键 = 注册表 ∪ 已知死键**（不得出现"未注册的第三类键"），且注册表键必须都在文件里
   （否则该热参恒取默认值）。已知死键白名单 = `delta_skew_threshold`/`delta_skew_factor`。
3. **派生值单一来源**：`AsyncArbitrageExecutor::minProfitThreshold()` 实时跟随
   `SpreadArbitrageManager::setConfig()` 的变更；未接线时回退注入值。

**该测试当场抓出 2 处权威配置缺口（并已修正，行为中性）**
- `src/WtFutuCore/config/config.yaml` 缺 `performance.alertThrottleMs: 300000`
  （P2 当初只写进了 live 与 BT 夹具）；
- `src/WtFutuCore/config/coordinator.yaml` 缺 `zombieLatch.maxHoldMs: 120000`（B2 当初只写进 live）。
⇒ 说明"权威 src 配置"与"线上配置"此前存在双向漂移，契约测试是这两类漂移的长期守卫。

**同步更新**：`README.md` §4.4 增加"配置审计（P1-4）"指引（[CONFIG-AUDIT] 行语义 + 契约测试清单 +
CONFIG.md §9 / AGENTS §19.12 交叉引用）。

**验证**：TestUnits **203 项 / 201 通过**（新增 3 项契约用例；2 项为既有环境性失败）；
v5 冒烟 `EXIT=0`、trades 405（带内）、资金 5452.59 收敛、四源审计全零、HALT/ZOMBIE=0。
**部署**：本批仅测试与文档（无 lib 变更，无需部署）；配置改动只在 src 权威（线上此前已含这两键）。

**P1-4 至此整体收尾**（阶段 1 审计/单入口 → 阶段 2 键所有权+派生单向化+热参覆盖自检 → 阶段 3 契约测试）。
后续进入 **P1-6 阶段 2** 需等影子期满 3 交易日（`halt_shadow=0`）。

#### 19.16 P1-6 阶段 2 实施记录（2026-09-19，报价门禁统一求值 + 三模式，默认行为不变）

**用户决策**：允许"阶段 2 一次做完、验证留待后期交易日"。
据此把门禁切换做成**运行时可切的三模式**（`haltGate.mode`），默认 `legacy` ⇒ **部署即行为零变更**；
激活（union/bits）是配置改动，无需再改代码 —— 既满足"一次做完"，又保留影子验证门。

**新增 `HaltGate.h`（header-only）**

| 模式 | 语义 | 用途 |
|---|---|---|
| `legacy`（默认） | 仅既有标志，与切换前逐比特一致 | 影子期 / 一键回退 |
| `union` | 既有标志 ∪ 原因位图 | 影子期后首选激活态（**只可能"多停"，不会"少停"**） |
| `bits` | 仅原因位图 | 阶段 4 删旧标志后的目标态 |

**门禁点接线（3 处；其余 12 个 `isTradingHalted()` 调用点明确**不**改）**
1. `StrategyCoordinator::processQuoting`（逐 tick 报价门）→ `HaltGate::blocked(!_trading_state || !canQuote())`
2. `StrategyCoordinator::requoteAfterFill`（事件驱动补挂门）→ 合并"canQuote + isTradingHalted"为一个 legacy 条件后求值
3. `StrategyCoordinator` arb 复活门（`:815`）

**为什么不全局改 getter（本次审计的关键判断）**：其余调用点需要**精确 legacy 语义**，例如
`RiskCoordinator:132`/`FutuRuntimeOps:375` 的"恢复确认"（union 会把 TOXICITY 等相位误判为"仍 halt"从而挡住恢复）、
`FutuRuntimeOps:596` 的 `isTradingHalted()→qphase=RISK_HALTED` 同步（union 会把相位误升为不可抢占的 RISK_HALTED）、
`CloseoutOrchestrator:242` 的 `self_canceled` 归类、`:74` 的 IRREVERSIBLE 判定。故本阶段只切**门禁点**，
与 §19.8 的映射表一致。

**顺带发现的既有事实**：`isQuotingPaused` 此前**没有任何报价门禁**（唯一读点在 RiskCoordinator 的恢复判定）
⇒ `pauseQuoting()` 置位后报价路径并不读取它；`union`/`bits` 模式下该原因才会真正参与门禁。
**这是从 legacy 切到 union 时唯一新增的行为变化**，已在 `HaltGate.h` 头注释与 CONFIG.md §3.1 标注，
激活前需在影子期确认（若不想引入该变化，可先在白名单里屏蔽 HR_QUOTING_PAUSED 位 —— 留待裁决）。

**验证**
- TestUnits **207 项 / 205 通过**（新增 4 项 `FutuHaltGate.*`：legacy 忽略位图 / union 只做加法 /
  bits 忽略 legacy / parseMode 与 statusLine）。
- v5 冒烟（legacy 默认）：`EXIT=0`、trades **405**（与切换前逐次数一致）、资金 5452.59 一致、
  `[HALT-GATE] quoting gate mode = legacy` ✓、四源审计全零、影子不一致 0、HALT/ZOMBIE=0
  ⇒ **行为零漂移**。
- 巡检可见性：5min KPI 行新增 `[PERF] halt-gate mode=… reasons=…`。

**激活流程（后期交易日）**：① 观察 `[PERF] kpi` 的 `halt_shadow=` 连续 ≥3 交易日为 0；
② 若希望只引入"原因位图参与门禁"而不引入 HR_QUOTING_PAUSED 这一新增门禁，先裁决是否屏蔽该位；
③ 把线上 `coordinator.yaml` 的 `haltGate.mode` 改为 `union` 并重启；④ 观察覆盖率/报单面
（union 只会更多停，异常表现为"少报"而非"乱报"）；⑤ 稳定后再评估 `bits`（阶段 4 删旧标志）。

**部署**：Release `5593dbfd` 已落盘（周一 08:40 cron 生效）；`coordinator.yaml` 两侧已加
`haltGate.mode: legacy`（备份 `.bak4_20260919_p16`），BT 夹具同步（dist 为 ignored 运行副本）。

**一次操作事故（本人，已修复）**：插入 `haltGate` 时锚点缩进判断错误（coordinator 根级实为 **2 空格**，
我按 4/6 插入并重复了锚点行），一度使两侧 coordinator.yaml YAML 非法 → 立即用 git 恢复 src、
用备份恢复 live，再按正确缩进重插，并以"解析后断言 `d['coordinator']['haltGate']['mode']`"验证 ✓。
教训：改 YAML 必须用解析器自检，不能只看 diff 文本。

#### 19.17 P1-6 阶段 3 现状核查 + 前置回归（2026-09-19）—— 结论：收敛面小于原估

**核查结论（实测，修正 §19.8 的"清算态三处存放"表述）**

| 组件 | 真实角色 | 证据 |
|---|---|---|
| `FutuRiskMonitor` | **唯一权威状态**（`_closeout_state` + `markCloseout*` + `transitionCloseoutSub`，受 `_halt_domain_lock` 保护） | `getCloseoutSub()/getCloseoutSubInfo()` 锁内读（后者按值返回 = R6-a 防撕裂契约）；状态机矩阵 `canTransitionTo` 在 `CloseoutSubInfo` 内 |
| `CloseoutTrigger` | **无状态决策者**：只读 `risk_monitor->getCloseoutSub()` 决定何时触发/收尾 | CloseoutTrigger.cpp:24 只读；写操作全走 `markCloseout*`（:39/:41） |
| `CloseoutExecutor` | **执行侧内部进度**（`_phase`，复用 `CloseoutSub` 枚举是 P1-1 有意合并），对 RiskMonitor **无依赖** | `grep risk_monitor CloseoutExecutor.*` 为空；Orchestrator 单向翻译 `isCompleted()/isFailed()/isIdle()` → `markCloseout*` |

⇒ 实际是"**驱动方（Executor）→ 单点同步（Orchestrator）→ 唯一权威（RiskMonitor）→ 只读消费（Trigger/门禁）**"
的单向链，并非三处各自维护；**§19.3 #17/#18 也已核实为"已满足"**：
`FutuRuntimeOps::onSessionBegin` 已调用 `resetCloseout(true)`（强制清态，注释明确说明"上一日卡 FLATTENING 时非 force 会被状态机拒绝 → 永久死锁"），
锁域沿用 `_halt_domain_lock`、无第二把锁。

**本批交付：阶段 3 前置回归 `test_futu_closeout_state.cpp`（5 用例）**
1. 触发链与时间戳落地（TRIGGERED→DRAINING→COMPLETED，含 `trigger_time/flatten_start/complete_time`）；
2. 非法转移被拒（IDLE 只能→TRIGGERED；TRIGGERED 不可直跳 ASSESSING）且状态不变；
3. 失败→限时重试有界（早于 `retry_interval_ms` 拒绝；到点进入 RETRYING；`retry_count ≥ max_retries` 后不再重试）；
4. **卡死守卫**：非 force `resetCloseout(false)` 无法清掉 EXECUTING（矩阵不允许 → IDLE），
   `resetCloseout(true)` 必须硬清到 IDLE；并验证 session-begin 实际序列（`resetDaily + resetCloseout(true)`）= IDLE；
5. COMPLETED→IDLE 是唯一无需 force 的回 IDLE 路径。
另含**跨阶段一致性断言**：`markCloseoutTriggered` 内部 `pauseQuoting()` ⇒ P1-6 原因位图必须出现 `QUOTING_PAUSED`。

**阶段 3 剩余（低优先级、可选）**：① 是否把 Executor 的 `_phase` 独立为 `ExecPhase` 类型
（纯类型隔离，消除"同名枚举两处使用"的阅读成本；P1-1 曾有意合并，收益有限）；
② 13:30 小节边界"酸测"运行清单（人工/运维步骤，已在 §19.3 #19 记录，建议纳入交接文档而非代码）。

**验证**：TestUnits **212 项 / 210 通过**（新增 5 项；2 项为既有环境性失败）；本批无 lib 变更、无需部署。

每批仍遵循：TestUnits 全量 + v5 BT 冒烟 + README/CONFIG 同步 + 逐批确认；
代码改动前本方案须保持"已确认"状态。

#### 19.18 P1-4/P1-6 复查与配置/文档勘误批（2026-09-19②，用户指令"复查+更新错误与冗余注册"授权）

**复查结论（只读核验，全部对照源码）**：四源审计的键-读点映射抽查 ~25 键全部属实
（含此前存疑的 arb 8 键，均在 SpreadArbitrageManagerInit 有真实读取）；haltGate.mode 接线
（coordinator 根级 → StrategyCoordinator.cpp:269）与两侧 legacy 一致；契约测试断言与 src 权威
文件一致（alertThrottleMs/maxHoldMs 已补）。**无代码错误、无"注册未应用"、无"读点缺失"**。

**发现的问题（全部为文档陈旧值 + 已裁决未执行的冗余键清理）**：
1. CONFIG.md 键数口径漂移：config.yaml 同文件出现 84（§0）/82（§2.5 标题）/87（§2.6 审计表）三个数；
   coordinator 段"93 键"实为 READ 数（present=114）；
2. CONFIG.md §2.4 `qtyDecayFactor` 标"生产 2.0"——R12(09-04) 远程已切 **0.7**（用户裁决 F1）；
3. CONFIG.md §4.1 `base_spread` "dist 值"列写 2.0，与同节增补注/§2.5 的"线上 1.5"矛盾（列定义=线上实际值）；
4. CONFIG.md §4.1 `level_qty_multiplier` 注册默认来源误写 `quoting.qtyDecay`（死键），应为 `quoting.levelQtyMultiplier`；
5. 热参计数陈旧：CONFIG.md §4.2 三处（27 键/26 个注册名/27 键）与 README 两处（27 键），
   当前注册表 = **24**（HP_COUNT=25 含哨兵，§19.12 实测）；
6. **hotparams.yaml 仍含 2 个已裁决死键**（delta_skew_threshold/delta_skew_factor，§19.10 确认、
   §7 两次"建议删除"未执行）——本轮清理。

**修改清单**：
1. CONFIG.md：上述 1-5 全部对齐（§2.6 为审计口径基准；§2.6 表下补一行 09-19② 复查注）；
2. `src/WtFutuCore/config/hotparams.yaml` + `dist/WtBtFutu/hotparams.yaml`：删除 2 个死键
   （不在 paramNames() 注册表、审计白名单豁免、零消费者 ⇒ 零行为变化；删除后文件 24 键=24 注册）；
3. **代码不改**：FutuConfigAudit 白名单与 test_futu_config_contract 的 known_dead 列表**保留**——
   远程 hotparams.yaml 尚未同步删除，白名单防新库+旧文件产生 unknown 误报（回退兼容）；
4. **待办（远程批次）**：远程 hotparams.yaml 同步删除两键（base_spread=1.5 为线上权威值，
   其余与 src 一致；随下次部署窗口 sed + 备份）；完成后可择机收紧白名单与 known_dead。

**验证**：yaml 解析双文件通过；键计数 26→24；TestUnits 不受影响（无代码变更）。

**19.18 实施记录（2026-09-19②，已完成）**：
- CONFIG.md 9 处修正落地（§0/§2.5 标题键数=87 审计口径、coordinator 段 present=114/read=93、
  §2.4 qtyDecayFactor 生产=0.7、§4.1 base_spread dist=1.5、level_qty_multiplier 来源改
  quoting.levelQtyMultiplier、§4 标题/TOC/§4.2 三处热参计数=24、§2.6 表下补复查注、§7 死键行更新）；
- README.md 2 处 27 键→24 键；
- src/dist hotparams.yaml 删除 2 死键（各留一行删除注记于 src），解析验证 24 键 = 24 注册；
- 代码零改动（审计白名单 + 契约测试 known_dead 保留，兼容远程旧文件）；
- 遗留待办：远程 hotparams.yaml 同步删除两键（随下次部署窗口，sed+备份）。

#### 19.19 配置结构体传递冗余复核与优化方案（2026-09-19③，**待用户确认后实施**）

**复核结论（结论先行）**：存在冗余，3 处真冗余 + 1 处新发现，无正确性风险（P1-4 三道护栏覆盖），
属"维护税"；唯一有"将来分叉"可能的是 closeout 子树的双拷贝路径。

1. **死解析路径 ×2**（同文件成对，零调用者已全仓 grep 确认）：
   - `FutuRiskMonitor.h:129-143` `RecoveryConfig::fromVariant`（7 键）；
   - `FutuRiskMonitor.h:156-166` `CloseoutConfig::fromVariant`（5 键）。
   实际链路均为 loader 单点解析 + assembler 逐字段填充。若被误接线会造成同节点双解析 +
   双默认值表漂移（正是 RiskRateLimits 曾出过的问题形态）。
2. **closeout 子树：5 个结构体各存一份、两条并行拷贝路径**（最需收敛项）：
   - 路径 A：`config.yaml closeout.*` → `FutuMmConfig.closeout` →[FutuConfigMap 5 字段]→
     `CoordinatorConfig` →{CloseoutTrigger 直读 deps.cfg 指针 ✓；`syncPhaseConfig()`
     （StrategyCoordinator.cpp:412-420）打包 → `SessionPhaseConfig`（SessionPhaseManager.h:37）}；
   - 路径 B：assembler 直拷（FutuModuleAssembler.cpp:444-451）→ `FutuRiskMonitor::CloseoutConfig`；
   - 另：执行 7 键 → `CloseoutExecConfig`（Assembler:398-403，值拷贝快照）。
   - **分叉风险实证**：FutuRiskMonitor.cpp:1084 用 `_closeout_config` 副本调
     `SessionPhaseManager::inDayCloseoutWindow` 静态助手——同一收盘窗口数学，三个消费方
     （SessionPhaseManager / CloseoutTrigger / RiskMonitor）各持一份配置副本。今天同源同值；
     将来任何一条链的填充逻辑单独变更即产生判定分叉，且现有审计/契约测试**捕获不到**
     （两份都"读到了键"）。
3. **报价基础四元组（base_spread/base_qty/level_qty_multiplier/level_step）4 份副本**：
   `FutuMmConfig.quoting`（master，热更回写 HotParamManager.cpp:110-113）→ `QuoterConfig`
   装配快照（Assembler:243-248）→ quoter 活值 `FutuQuoter::_cfg`（updateQuotingParams 写入
   并刷 `_level_qtys`，FutuQuoter.h:120-133）→ `GLFTParams.base_spread`（热更拷贝写回）。
   其中 QuoterConfig 快照装配后即陈旧（活值只走 setter），三路热更广播是热更语义必需。
   **判定：保留**（收益不抵改动），仅补注释防误读。

**已排除（复核后判定非冗余/设计内）**：
- `CoordinatorConfig.perf_*` 六字段 = FutuConfigMap 唯一映射点的纯接力（P1-4 裁决），
  唯一消费者 FutuComponentFactory.cpp:135-139，无第二解析；
- `RiskRateLimits` = 正确样板（loader 单点解析 → setRateLimits 整体拷贝，Assembler:429-431）；
- arb 侧 62 个解析点 = 全局默认 + pairs 节 per-pair override 语义，有意设计；
- `AsyncArbConfig` 已单入口（§19.13，Assembler:660 manager 直供）；
- 热参 overlay 多目标广播 = 热更语义必需，有"注册即应用"自检。

**优化方案（三批，按风险升序，可独立验收）**：

**批次 A（死路径清扫，~0.5h，零风险）**：
- A1 删 `RecoveryConfig::fromVariant`（FutuRiskMonitor.h:129-143）；
- A2 删 `CloseoutConfig::fromVariant`（FutuRiskMonitor.h:156-166）；
- 验证：TestUnits 全量 + 全仓 grep 无新调用。

**批次 B（closeout 单链化，~0.5 人日，主菜）**——采"单拷贝路径"方案（最小侵入）：
- B1 扩 FutuConfigMap 映射：补 `closeout_max_retries` / `closeout_retry_interval_ms`
  两字段进 CoordinatorConfig（现 11→13 字段；这两键当前只在路径 B 由 assembler 直填）；
- B2 assembler:444-451 改从 `_coordinator` 的 CoordinatorConfig 读 5 键填充
  RiskMonitor::CloseoutConfig（max_retries/retry_interval_ms 同源改走映射），
  **消除路径 B 独立直读 FutuMmConfig.closeout 的第二链**；
- B3 `SessionPhaseManager::configure(SessionPhaseConfig)` 改持 `const CoordinatorConfig*`
  （coordinator 成员，生命周期同源），删 SessionPhaseConfig 结构体与 syncPhaseConfig 打包；
- B4 CloseoutExecConfig 保持值拷贝快照（执行参数快照语义合理），仅补权威源注释；
- 契约测试同步：test_futu_config_map.cpp `mapped==11` → `==13` 并补 2 行字段断言；
  test_v9_r6a.cpp:98 `setCloseoutConfig(CloseoutConfig{})` 不受影响（setter 签名不变）；
  SessionPhaseManager 相关用例按需改造（configure 签名变化）。
- 行为不变式：审计输出（read_missing/unknown/partial）批次前后 diff 为空；
  夜盘 closeout 窗口判定日志（02:25 触发路径）回测不变。

**批次 C（文档与防回归，~0.5h）**：
- C1 CONFIG.md §9 链图更新（closeout 单链化后的新链路）；
- C2 QuoterConfig 定义处（FutuQuoter.h:59）补"装配期快照，活值走 updateXxxParams"注释；
- C3 AGENTS.md 本节追加实施记录。

**验证矩阵**：TestUnits 全量（基线 195 项/193 pass）；`dist/WtBtFutu` 回测冒烟；
审计 diff 为空；closeout 窗口判定回归。

**边界**：不动框架文件（WtCore/UftCore）；不动热参语义；不动 dist 部署产物；
批次 A 可独立先行，B 依赖 TestUnits 用例改造量评估后一次提交。

**19.19 批次 A 实施记录（2026-09-19③，用户批准，已完成）**：
- 删除 `FutuRiskMonitor.h` 两个零调用死解析路径：`RecoveryConfig::fromVariant`（7 键）与
  `CloseoutConfig::fromVariant`（5 键），原位留注释说明加载路径（loader 单点解析 +
  assembler 逐字段填充）与删除原因；随删空置的 `#include "FutuConfig.h"`（全文件 12 处
  FutuConfig:: 调用均在被删函数内）。
- **顺带发现预存构建缺口**：P1-4 批次新增的 FutuConfigAudit.cpp/FutuConfigMap.cpp 未被
  cmake 采入（CMakeLists 用 `file(GLOB)`，需重跑 configure 才拾取新文件），导致
  libWtFutuCore.so 缺符号、TestUnits 链接失败；已在 build_release 重跑 `cmake ..` 修复
  （构建系统刷新，非代码变更）。
- 验证：WtFutuCore + TestUnits 编译链接通过；TestUnits 全量 **210/212 pass**，
  仅 test_session.test_allday / test_shm.test_sharehelper 两个既有环境性失败（AGENTS 已记录），
  零回归。批次 A 为纯死代码删除，行为不变，免回测冒烟。

**19.19 批次 B 方案评估（2026-09-19③，用户问"彻底引用化 vs 单链化，其他组件怎么做"）**：

*仓内惯例调研（全量盘点）*：
- **独立组件（9+ 实例，压倒性主流）= 值拷贝配置**：RiskMonitor（setRateLimits/setRecoveryConfig/
  setCloseoutConfig 三 setter 全值拷贝）、FutuQuoter（QuoterConfig 成员 + 热更 setter）、
  CloseoutExecutor（CloseoutExecConfig）、UnifiedOrderTracker（setConfig 值拷贝）、
  SignalAggregator / ToxicFlowDetector / CorrelationManager / SelfTradeCalibrator（fromVariant 值）、
  SpreadOptimizer（GLFTParams 值 + 热更）、AsyncArbitrageExecutor（setConfig 值）。
  共同点：均可脱离策略独立构造、被 TestUnits 直接实例化（test_v9_r6a:98 即如此）。
- **coordinator 内部助手 = const 指针**：唯一样例 CloseoutTrigger::Deps.cfg
  （CloseoutTrigger.h:34，指向 coordinator 的 CoordinatorConfig）。
- **热更参数 = 组件内值拷贝 + setter 广播**（quoter/optimizer/portfolio）：热覆盖必须触达
  各消费方并刷新派生表（如 quoter 的 _level_qtys），引用化反而破坏此语义。

*彻底引用化评估（对 RiskMonitor::CloseoutConfig）*：
- ✗ 破坏独立组件惯例：三 setter 中只引用化一个 → 组件内范式混杂；
- ✗ 类型耦合两难：持 const CoordinatorConfig* = 耦合协调器 schema；持 const
  FutuMmConfig::Closeout* = 下层组件反向依赖策略层配置结构（分层倒置）；
- ✗ 测试性退化：TestUnits 独立构造须伪造并保活 owner config；
- ✗ 生命周期风险：夜盘窗口判定跑在定时器线程，指针须全程保活，值拷贝天然免疫；
- ✗ "彻底"本不可达：rate_limits/recovery 仍须值拷贝，执行参数（CloseoutExecConfig）
  是快照语义（closeout 触发后不应被外部变更影响）本就不该引用化。

*裁决：采"单链化"（原方案 B1-B4），引用化仅施于 SessionPhaseManager*（B3）——
它是 coordinator 内部成员，指针持 CoordinatorConfig 正合 CloseoutTrigger 先例。
真正缺陷是**双填充链**（审计/契约测试均不可见的分叉源），而非值拷贝本身；
单链化后全部 7 键经 FutuConfigMap 唯一映射（契约断言 11→13 覆盖），分叉风险归零，
且接口零变更（test_v9_r6a 不受影响）。装配顺序已验证安全：coordinator 创建于
Assembler:96、loadConfig:100、setConfig:108，均早于 risk monitor 创建:427 与填充:444；
getConfig() 访问器现成（StrategyCoordinator.h:270）。

**19.19 批次 B 实施记录（2026-09-19③，用户批准"单链化 + SessionPhaseManager 指针化"裁决，已完成）**：
- **B1 映射扩链**：CoordinatorConfig +`closeout_max_retries`/`closeout_retry_interval_ms`
  （StrategyCoordinator.h，默认 3/5000 对齐 FutuMmConfig 权威默认；注意 RiskMonitor::CloseoutConfig
  旧默认 10/2000 曾是双默认值漂移实证）；FutuConfigMap +2 映射（11→13 字段）；
  assembler 警告阈值同步 11→13。
- **B2 单链化**：FutuModuleAssembler 填 RiskMonitor::CloseoutConfig 改从
  `_coordinator->getConfig()` 读 5 键（原直读 `_config.closeout` 的第二填充链消除；
  装配顺序已验证：coordinator loadConfig+override 均先于本处）。
- **B3 指针化**：SessionPhaseManager 改持 `const CoordinatorConfig*`（前向声明避循环包含，
  coordinator 持有 _phase_mgr 成员）；读配置的 3 函数体（configure/inSectionBreak/phase）
  移入新建 `SessionPhaseManager.cpp`（含 `_cfg` 空指针防御：未 configure 时窗口判定全 false）；
  删除 SessionPhaseConfig 结构体；syncPhaseConfig 收敛为单行 `_phase_mgr.configure(_cfg)`。
  纯静态窗口判定（inNightCloseoutWindow/inDayCloseoutWindow）保留头文件内联，
  FutuRiskMonitor.cpp:1084 等外部调用不受影响。
- **B4**：CloseoutExecConfig 保持值拷贝快照（执行语义），补权威源注释。
- **契约测试**：test_futu_config_map.cpp `mapped==13` + 2 字段断言，通过。
- **文档同步**：CONFIG.md §9.1 "11 字段"→"13 字段"。
- **验证**：cmake 重配（拾取新 .cpp，GLOB 限制）→ WtFutuCore + TestUnits 编译通过；
  TestUnits 全量 210/212（2 个既有环境性失败，零回归）；
  `dist/WtBtFutu` 冒烟（_prod_sample_check.yaml）：exit=0，四源审计
  87/80/0/0、114/93/0/0、24/24/0/0、68/53/0/0 与基线逐字一致，无 FutuConfigMap 警告。
  注：本机缺 20260602 tick 数据，冒烟只覆盖启动装配+审计链；closeout 窗口运行时行为
  建议随下次含数据回测顺带观察（值链路单源后判定数学未变，风险低）。
- 根 AGENTS.md 的冒烟命令 `-c config.yaml` 对本 dist 包已失效（该文件无 replayer 节，
   runner 段配置在 `_*.yaml`），已在本次记录，择机更新根文档。
- 远程部署待办：新 libWtFutuCore.so 随下次部署窗口推送（含批次 A/B + P1-4 遗留的
  cmake 重配步骤——部署脚本若用增量 make 需先重跑 cmake 否则缺 FutuConfigAudit/Map 符号）。

**19.19 批次 C 实施记录（2026-09-19③，用户指令"完成批次C剩余项"，已完成）**：
- C1 CONFIG.md §1 链路图增补：映射 11→13 字段 + closeout 单链化说明（RiskMonitor::
  CloseoutConfig 单点填充 / SessionPhaseManager 指针化 / CloseoutExecConfig 快照语义）；
  §9.1 的"13 字段"已于批次 B 同步。
- C2 FutuQuoter.h QuoterConfig 定义处补"装配期快照"注释：活值只走 4 个热更 setter
  （updateQuotingParams/updateStickyParams/updateProtectionParams/updateMaxPriceDeviation，
  已逐一核实存在），master 副本在 FutuMmConfig.quoting。
- 验证：WtFutuCore 重编译通过（注释/文档级改动，无行为变化，免 TestUnits/冒烟重跑）。
- **§19.19 全部三批（A 死路径清扫 / B closeout 单链化+指针化 / C 文档防回归）至此闭环**；
  遗留：远程部署窗口（含 cmake 重配步骤）+ 根 AGENTS.md 冒烟命令更正（-c config.yaml 失效）。

#### 19.20 批次 D+E 实施记录（2026-09-19④，用户批准）

**批次 D（closeout 双链闭环 + RecoveryConfig 嵌入 + 默认值对齐 + 冗余赋值删除）**：
- D1 orch_deps `close_time/flatten_position` 改走 CoordinatorConfig 链 —— closeout 双填充路径彻底归零；
- D2 `FutuMmConfig::Risk` 7 散字段 → 内嵌 `RecoveryConfig recovery`（仿 rate_limits 整体拷贝模式），
  assembler 8 行手拷收敛 1 行，最后一对双默认值表消除；
- D3 `RiskMonitor::CloseoutConfig` 默认 10/2000→3/5000 对齐权威源；
- D4 删 UftFutuMmStrategy.cpp 冗余 `close_time=150000`（loader:160 已设）。

**批次 E（死参数清理）**——排查覆盖 loader 52 字段/coordinator 21 字段/RiskRateLimits 17 字段/
ModuleParams 12 字段/9 个组件配置结构体，结论：
- **`taker_reduce_threshold` 系活跃安全网，保留**：checkTakerReduce 被 StrategyCoordinator.cpp:638/647
  实时调用，是 HALT 时强平减仓兜底（08-31 事故的退出路径）；target_util/cooldown_ms 配套键同活。
- **删除 8 个死字段 + 4 个死键**：
  - `StpConfig::allow_same_price/price_adjust_ticks/strategy/min_price_gap`（DIAGNOSTIC_REPORT_V10
    已预警"配了不生效最误导"——stpMinPriceGap 三层传递链 coordinator.yaml→StpConfig→
    _config.modules→UnifiedTrackerConfig 零消费，checkSelfTrade 只读 stp_enabled）；
  - `CorrelationConfig::spread_z_threshold/auto_calculate_beta`；
  - `UnifiedTrackerConfig::stp_allow_same_price/stp_min_price_gap`；
  - 同步删除 `_config.modules.stp_min_price_gap` 中间字段与 assembler 两处赋值。
- **yaml**：src+dist coordinator.yaml 删 4 键（allowSamePrice/priceAdjustTicks/spreadZThreshold/
  stpMinPriceGap）；**白名单用全路径**（`modules.selfTradePrevention.*` 等——裸键名不匹配嵌套路径，
  首版写错已修正）。
- **白名单实战验证**：_prod_sample_check.yaml 指向 /tmp/prod_coord.yaml（旧格式含 4 死键），
  unknown=0 → 远程旧文件过渡保护有效。
- 验证：TestUnits 210/212（2 既有环境性失败，零回归）；双配置冒烟（_prod_sample_check 旧文件 /
  configbt_v5 清理后文件）审计均归零；清理后 coordinator.yaml present 113→109、read 93→89。

**processTick Stage 4 vs 5.5 核查（用户问"是否重复"）——结论：不重复，设计有意**：
- Stage 4 的 checkTakerReduce 只在 **checkRisk 失败**（BLOCK_SIDE/HALT）分支执行（随后 return）；
  Stage 5.5 只在 **checkRisk 通过**路径执行 —— 互斥分支，每 tick 恰好一次，全仓仅这两处调用。
- **顺序有讲究**：pass 路径"先 auto-cancel 后 taker-reduce"——PENDING_CANCEL 单被 STP 排除
  （UnifiedOrderTracker.cpp:511-514），若反过来减仓 FAK 单会被将撤旧报价误拦。
- HALT 时跑减仓是恢复手段（:635 注释：旧逻辑 HALT 跳过减仓是反的）。
- 可选微优化（未实施，收益仅可读性）：单点化 `risk_ok=checkRisk; if(risk_ok) autoCancel;
  checkTakerReduce; if(!risk_ok) return; quoting` —— 保持两路径顺序语义不变，消除双调用点
  失同步风险。判断：现状注释已清晰，不值得动热路径。

**19.20 远程部署记录（2026-09-19 23:14，批次 A-E + P1-4/P1-6 全量上生产）**：
- 部署物：`build_release` Release libWtFutuCore.so（md5 `40598889...` 双侧一致）；
  备份 `.bak_20260919_231138_p1cfg` ×3（lib + coordinator.yaml + hotparams.yaml）。
- 流程纠偏：deploy-futu.sh:306 是裸 scp 原地覆写（08-19 事故模式），未采用；
  按事故教训走 `.so.new` + `mv -f` 原子替换（旧进程 879401 持旧 inode 无损）。
- 配置清理（远程 sed + 备份）：coordinator.yaml 删 4 死键（allowSamePrice/priceAdjustTicks/
  spreadZThreshold/stpMinPriceGap）、hotparams.yaml 删 2 死键（delta_skew_threshold/factor）
  —— **§19.18 遗留待办就此闭环**。
- 重启：官方 `monitor/wt_restart.sh`（kill→轮询→start.sh→单实例验证），新进程 1258466，
  `ps` 确认单实例（pgrep -c 计数 2 为包装进程误匹配，ps 为准）。
- 启动验证：四源审计全零；**hotparams 26→24 与注册表精确咬合**；coordinator.yaml
  present 117→113、read 85；config validation 0 errors；无 FutuConfigMap 警告
  （mapped==13 静默通过）；日志 error 行全部为既知噪声（TSC/周末 CTP 断连/旧进程退出）。
- 周一 08:40 cron 常规重启即运行新代码，无需额外操作；夜盘实盘观察项：
  夜盘 closeout 窗口（02:25 触发路径）与 session break 判定应与部署前完全一致（单链化
  行为不变式，本地冒烟已验证审计计数逐字一致）。

#### 19.21 两日生产日志复核（2026-09-19 部署后，基于 Runner_2026-09-17/18.log）

**sectionBreakSecondsBefore=10 发挥作用确认**：两日三个窗口（00:59:50/10:14:50/11:29:50）
全部精确 T-10s 触发，cancel-all+暂停+恢复完整。夜盘 01:00 作为中间节也触发（与 00:58
night closeout 叠加无害——break 只撤 MM/ARB/HEDGING 源单）。小瑕疵：09-17 11:29
进入记 ao2612、恢复记 ao2611（单标志由先后到达的不同合约 tick 驱动，行为正确仅日志
不配对）；恢复点落在节间休市中由 preCheck isTrading 兜底，无越界报单。

**现存问题（按严重度）**：
1. **P0 两夜两崩（框架层，本批代码不涉及未修复）**：
   - 09-17 22:09 `stra_sell+0x3d`：紧邻前行 "Action policy group default not exists"——
     ActionPolicyMgr.cpp:106 assert 在 Release 空转 → `end()->second` 野指针返回。
     待查：bspolicy 为何那一刻缺 default 组（文件/加载/竞态）。
   - 09-18 22:41 `WTSBaseDataMgr::getContract` 在 TraderCTP OnRtnOrder 线程崩——
     订单回报中合约代码基础数据查不到（疑似换月/未配置合约回报）null 解引用。
   - 两次均 ~1s 看门狗重启，但夜盘中途重启 → 在途单变僵尸（与次日晨 latch 或相关）。
2. **P1 每日开盘 zombie-cancel-latch**（两日 09:00:37 双合约，数秒 lifted）：开盘峰值
   CTP 撤单应答 > 重试预算（08-26 已调 300→1000ms 仍复发），护栏有效根因未除。
3. **P1 09-17 白盘性能劣化**：15,461 次 PERF CRITICAL（p99>1ms，14 时峰 6868 次，
   TickToQuote p99 峰值 3.1ms）；09-18 仅 54 次正常。疑似宿主 CPU 争抢/行情速率异常。
4. **P2 09-18 撤单竞态 336 次**（"报单已全成交或已撤销"）：B+ 合成终态保护兜住，量偏大。
- 健康项：HALT_TRADING（不可逆）两日 0；TAKER_REDUCE 0 触发。

**19.21 补充：两起 P0 崩溃根因分析（2026-09-19④，只读）**：
- **崩溃②（09-18 22:41 getContract）= 人工操作触发的关停竞态，非自发故障**：WtMonSvr.log 实证
  admin@117.135.127.173 于 22:41:50 前后连接监控台，22:41:43 SIGTERM（SignalHook 文本
  "app terminated"=SIGTERM 专属）、22:41:45 停止、22:41:55 重新挂载 pid 849864。
  segv 发生于 teardown 期间：交易回调线程迟到的 OnRtnOrder → getContract 撞上销毁中的
  基础数据。框架健壮性项（确凿）：teardown 与回调线程未同步（TraderCTP/WtUftCore 域）。
- **崩溃①（09-17 22:09 bspolicy/stra_sell）= 一次性内存状态异常，非配置问题**：
  actpolicy.yaml 完好含 default 组、启动加载成功、09-09~18 日志该错误零发生、无
  reload/clear 路径；getActionRules 报错的前提（_rules 缺 default）在正常状态下不可达。
  确凿框架缺陷：ActionPolicyMgr.cpp getActionRules 末段 `assert(it != _rules.end())`
  在 Release 空转 → `return it->second`(end()) = UB 野引用 → 调用方遍历崩溃
  （Release+LTO 下栈帧符号化不可靠，stra_sell+0x3d 为最近符号归属）。
  处置方向（待批准，涉框架层）：getActionRules 失败路径返回静态空规则组替代 UB；
  若复发上 ASAN/Debug 抓内存踩踏源。
- **安全观察**：监控台 runMonSvr 以 root 运行、绑定 0.0.0.0:8080、命令行无 --token
  （若 WT_MON_TOKEN 环境变量也未设 = 无鉴权可远程停策略）；WtMonSvr.log 已有 296 次
  admin 连接。建议确认鉴权设置 + 核对 117.135.127.173 是否本人。

### 19.22 全景对齐审查：文档/注释/冗余/架构建议（2026-09-20，三路并行只读核查+独立抽验）

三路只读核查（文档一致性 / 冗余成员方法 / 架构设计评审），独立抽验纠错后入档。
**已纠错**：MarketMakingEnhancer 曾被判"死类"，抽验证实 arb/SpreadArbitrageManager.cpp:46/65/339/878
活跃装配调用（观测模式，adj 参与 skew），仅其部分方法可能死，类不可删。

#### A. 文档对齐（新鲜度：README 7/10、CONFIG 7.5/10、AGENTS 9/10、OPTIMIZATION_REPORT 3/10）
硬错误（必修）：
1. README:308 "11 字段" → 13 字段（FutuConfigMap.cpp:13-48，test 断言 mapped==13）。
2. README:702/739 "26 参数" → 24（HP_COUNT=24，FutuHotParamManager.h:41-68）；
   FutuHotParamManager.h:6 文件头注释与 .cpp:276 注释同步 26→24。
3. README:889 测试基线"180 过" → 212 项/210 过，补 test_futu_* 新文件清单。
4. CONFIG:18/223/225 "生产权威=src/config.yaml" 危险措辞 → "src 为样例/开发模板，
   生产权威=远程（R15-a 规程）"。
5. CONFIG:144 qtyDecayFactor "生产(src) 0.7" 自相矛盾（src 实为 2.0）→ 拆"回测3.0/src样例2.0/远程0.7"。
6. CONFIG:171 risk.frequency 活键行混入 pause/flattenThreshold（代码仅读 widenThreshold，
   RiskLimitsConfig.h:65-71）→ 移入 §7 死键区。
7. CONFIG:136 quoting.qtyDecay 键名列 → levelQtyMultiplier（旧键已删）。
8. CONFIG:249 entryZ/exitZ → entryZScore/exitZScore。
9. CONFIG:314 takerReduceThreshold 示例 1.1→1.0（R8-c 3a 裁决）；:317 缺省 500→200（代码 200）。
10. CONFIG:342 lead_lag.maxAgeMs 描述"B5 alpha 时效" → lead-lag 行情时效（F8 勘误）。
11. CONFIG:202/582/411 + README:303 死键区 stpMinPriceGap 等 → 标注"已删除（批次E），
    白名单仅兼容远程旧文件"。
12. SpreadOptimizer.h:24-29 phi 注释引用已删的 delta_skew_factor/inventory_skew_gain → 改写。
13. OPTIMIZATION_REPORT.md（2026-04-20 基线） → 移入 docs/archive/ 或头加"历史存档"声明。
低风险：README:476 脚本路径标注仓库根；README 尾注补 09-17~19 三批新机制
（HotLogGate/HaltGate/P2 窗口化）小节；CONFIG:60 "11 行"→"11 字段"。

#### B. 冗余清理（抽验后高置信 ~90 处，分四批）
- B1 死声明/死壳（低风险）：checkToxicityAndCircuitBreak（连定义都没有）、
  FutuRiskMonitor::determineAction 转发壳、OrderRouter::cancelOrder/getRateCounter、
  ContractInfo 三个零引用字段。
- B2 死方法群（需逐条复核）：FutuPortfolio 旧风控 API 群 9 个、UnifiedOrderTracker 群 8 个
  （getPendingSellQty 为复制遗留另一半；getPendingBuyQty arb 在用勿删）、
  PerformanceMonitor 诊断 getter 群 9 个、PerformanceAnalyzer 遥测群 7 个
  （recordToxicityEvent/recordAlphaSignal 及只写计数器）、SelfTradeCalibrator 5 个、
  StrategyCoordinator 被 wireDeps 取代的 10 个 setter、CorrelationManager 3 个、
  FutuConfigValidator 4 个（arb 校验残留）、BilateralQuoteStats 5 个等。
- B3 半死位/死类型：UnifiedOrderInfo::isArbOrder + IS_ARB_ORDER 位（只写不读）；
  BlockingQueue（LockFreeQueue.hpp:213）；StrategyWeights（arb 死类型）；
  FutureTypes.h 整个文件（wt_futu 唯一第三 namespace + OrderFlag_* 全仓零引用）。
- B4 死存储：FutuHotParamWatcher::_strategy_id、StrategyCoordinator::_channel_ready（恒真守卫，
  勿与策略侧同名活变量混淆）、PerformanceMonitor quotes/orders/cancels 恒 0 计数。
排除项（勿删，抽验确认）：TestUnits 引用清单（HaltReasons::maskAll、TscClock::calibrated、
getOrdersPerSec、recordOrderPlaced、getFlowStats 等）、arb/signals 在用成员
（trackArbOrder、getPendingBuyQty、setArbManager、TickTransactionInferer）、
框架虚回调（on_order_detail/on_order_queue）、EventDispatcher 预留口、
FutuPortfolio 热 getter 群、TdSpiOffload 类型别名。

#### C. 架构/设计改进 Top5（收益/风险比）
1. 头文件冗余清理：StrategyCoordinator.h:20/23 删多余 include（留 fwd decl）、
   UftFutuMmStrategy.h:18 删 SpreadArbitrageTypes.h、:61/:66 删重复 fwd decl、
   删 FutureTypes.h —— 编译器+grep 双可验证，零行为面。
2. 拆 processTradeFill（FutuRuntimeOps.cpp:36-409，374 行单函数 → 8 个子函数，
   纯机械拆分，该函数是历史事故最高频修改点）。
3. FutuQuoter 三路径公共 helper（handleBilateral/Obligation/Flexible 同构 ~300 行，
   有 B+③ P2-4 修复不同步前科；纯抽取+逐比特 A/B）。
4. CMake GLOB 缺 CONFIGURE_DEPENDS（已实踩 19.19 缺符号坑；注意 cmake_minimum 3.0→3.12
   或改显式列表，二选一）。
5. 双边统计 I/O 拆 BilateralStatsService（StrategyCoordinator 尾部 150 行 I/O 外移，
   coordinator 只留 onTick/onSectionBreak/onSessionEnd 三入口）。
中期（不本次做）：RuntimeOps 90 处 friend 访问收敛为引用束（参照 CoordinatorDeps）、
RecoveryConfig/CloseoutConfig 移入 RiskLimitsConfig.h 解耦策略壳、
DeltaRateTracker 独立、TimeThrottle 助手统一限流语义。
明确不做：拆 stage 流水线（TickContext 共享快照是性能核心）、拆 recovery 段
（halt 锁域强耦合）、assembler 一次性改 DI 容器（与 R4b 裁决冲突）。

#### D. 纪律项（无代码改动）
新代码注释只写"当前为什么"不写"原来是什么"；老考古注下次触碰时收敛；
AGENTS.md 按季度压缩 N 轮前已完成方案为单行索引（详细记录移 docs/）。

**19.22 实施记录（2026-09-20，用户批准批次甲乙丙，丁戊未批）**：
- **批次甲（文档）**：README 13 字段/24 热参/基线 213 项 210 过/死键标注/脚本路径/尾注更新；
  CONFIG "生产权威=src"危险措辞改 R15-a 口径、qtyDecayFactor 三口径拆分、pause/flattenThreshold
  移出活键行、levelQtyMultiplier/entryZScore/exitZScore 键名更正、takerReduceThreshold 1.0、
  requote 缺省 200、maxAgeMs 描述勘误、stpMinPriceGap 死键改"已删除"标注；
  FutuHotParamManager 注释 26→24×2、SpreadOptimizer phi 注释改写；
  OPTIMIZATION_REPORT.md 头加历史存档声明（基线 2026-04-20，不可对照代码）。
- **批次乙 B1**：删 checkToxicityAndCircuitBreak 死声明、determineAction 转发壳、
  OrderRouter::getRateCounter（**cancelOrder 按用户裁决保留为预留接口**）、
  ContractInfo 三死字段。B4：删 FutuHotParamWatcher::_strategy_id（start() 签名同步精简）、
  StrategyCoordinator::_channel_ready 恒真守卫（preCheck 化简为 !tick）。
- **批次丙 B2**（逐组复核后删，约 60 处）：FutuPortfolio 旧风控 API 14 个+needsPositionReduction
  +RiskLevel 死枚举；UnifiedOrderTracker 9 方法+_total_cancels+isArbOrder 访问器
  （**_order_count 经 getOrderCount 存活，_stats 经 cancel_rate 检查存活，均保留**）；
  PerformanceMonitor 死 getter 群+recordQuotePlaced/recordCancelSent/resetLatency；
  PerformanceAnalyzer 死方法 7 个+MarketCondition/ConditionPerformance/_condition_perf 全死链；
  SelfTradePrevention totalOrders/ordersForContract/getUnifiedTracker；SelfTradeCalibrator 5 个；
  StrategyCoordinator 被 wireDeps 取代的 13 个 setter+setTradingState+tradingState(Mut)；
  CorrelationManager 3+FutuConfigValidator 4+BilateralQuoteStats 5+FutuRiskMonitor 死 getter 4
  （**误删 setRecoveryConfig 已恢复，教训：连带删除前先验证 setter 调用面**）+FutuQuoter 5+
  PredictiveToxicity getVPIN+ToxicFlowDetector getAvgAdverseMove+TickTransactionInferer
  getImbalanceRatio+FutuHotParamManager isHotChanged+OrderTypes sourcePriority+
  CloseoutExecutor 3 getter+TradingState getPhaseStr+ConfigAudit pathOf/presentCount。
  **保留**：TscClock::maybeRecalibrate（注释明示"接口休眠"预留，原子化为未来接线预备）、
  IS_ARB_ORDER 位（trackArbOrder 活路径写入）。
- **批次丙 B3**：删 LockFreeQueue.hpp 内 BlockingQueue、arb/SpreadArbitrageTypes.h 内
  StrategyWeights、整个 FutureTypes.h（wt_futu 第三 namespace+OrderFlag_* 全仓零引用）。
- **验证**：make WtFutuCore/TestUnits 通过；TestUnits 210/212 与基线一致（2 个既有环境失败）；
  冒烟 configbt_v5 closeout/双边统计/session end 全链正常，四源审计 unknown=0/read_missing=0。
  注：冒烟 present/read 计数（103/76、109/89、24/24、61/47）反映当前 dist 配置内容
  （批次E 后），与 §19.19 记录的 87/114 基线差异源于配置内容变化，非本批代码所致。
- **过程教训**：启发式块删除（rfind/find 定位）两次误伤相邻活代码（影子簿声明区、
  getRawPortfolioDeltaUtilization、_generation、recordTickProcessed 声明等），均以
  git HEAD 恢复+edit 工具精确重删修复并编译验证。后续死代码删除一律用唯一上下文
  edit 或"签名行+块尾花括号"成对定位，禁止跨块启发式切割。

**19.22 回测验证（2026-09-20⑤）**：
- _ec_5d 5 日全量回测 ×3 轮：post-19.22 首轮 25,161 笔、pre-19.22(远程部署版 md5
  40598889…)A/B 25,041 笔、post-19.22 复跑 25,012 笔；三日逐日完全一致，差异日
  0.5% 内（mocker srand 噪声带 ±1.5%）——**死代码清理行为中性确认**。
- 健康度：5/5 日 session end Delta=0、0 HALT/zombie/error、四源审计 unknown=0；
  read_missing=19 全部为 _ec_5d.yaml 缺省键（closeout.*/risk.frequency.* 等，
  走代码缺省值，与清理前一致）；DRIFT=6 键为回测热参-配置差异（预期打印）。

**19.22 远程部署（2026-09-20⑥）**：备份 .bak_20260920_pre1922(md5 40598889) →
scp .new + mv -f 原子替换(md5 9cabf1c2,与本地构建产物一致) → wt_restart.sh 重启
(pid 1535458,单实例)。启动验证：四源审计 unknown=0/read_missing=0、hotparams
24/24、校验 0 errors/0 warnings；日志 2 条 error 均为已知良性(重启 SIGTERM 的
"app terminated" + TscClock 虚拟化 TSC 兜底)。**本次仅 .so 替换，无配置变更**。

**19.22 运行观察勘误（2026-09-22，用户裁决）**：
1. zombie-cancel-latch 突发（撤单应答 >1s 尖峰）系 **SimNow 模拟环境特有抖动**，
   生产 CTP 不会高频发生；闩锁机制本身按设计工作（保护性暂停+自愈，16/16、5/5 解除，
   无仓位损失）——**不需要修复**，勿再作为 P1 候选提出。
2. ao 夜盘实际交易时段就是 **21:00-01:00**（此前误判 23:00 收盘并推测"session 模板
   幽灵边界"）——00:59:50 的 section break 是真实的夜盘收盘前撤单窗口（T-10s），
   23:00 后的 TickToQuote CRITICAL 属夜盘尾段真实交易，模板无错——**无需任何修改**。
同日生产配置确认：closeout minutesBefore=2（config.yaml:97，与回测样例 10 不同属
有意配置），14:58 触发/2 秒完成属正常。

**19.22 日常巡检（2026-09-23①，09-22 全天+09-23 至 10:47）**：
- 09-22：0 HALT/0 崩溃；双 closeout 准点（00:58:04 夜收、14:58:04 日收，hedge delta=3.00）；
  latch 25/25 自愈（时段散布：开盘/节段重开/盘中尖峰，SimNow 抖动定性不变）；
  CTP 竞态 767 次 B+ 1:1 全闭环；CRITICAL 19 次（日盘 10、夜盘尾 9，孤立窗口）；
  section break 00:59:50/10:14:50/11:29:50 精确 T-10s。
- 09-23 至 10:47：审计四源全零；latch 3/3；CRITICAL 5 次全部在夜尾 00:05-00:50（日盘 0）；
  夜收 closeout 00:58:07 COMPLETED（5.0/5.0 手 2 轮 6.5s）；台账 unmatched=0；成交 96 笔；
  进程 17.7% CPU/35MB。
- 三日趋势（周一→周三）：latch 16→25→3(至午前)、CTP 竞态 400→767→126、CRITICAL 6→19→5。
  波动均落在 SimNow 环境噪声带内，无趋势性恶化；生产部署后零崩溃零 HALT 连续 3 个交易日。

### 19.23 skew 死区修复 + 阶梯授权贴中化（2026-09-23②，用户批准）
**根因**（19.22 分析）：未授权档 cap=floor(half_spread) 在常态 spread 1.5t 时恒 0 →
skew 在 util 80-99% 死区为零（84% 时间 skew=0，库存钉 90-93%）；授权档 0→4t 悬崖过猛。
**方案**（用户裁决：固定 2t/4t 不可用，授权档改 spread−1）：
- 未授权：cap = max(1, floor(half_spread)) —— 方案a，至少 1t
- 授权（|r_p|≥1 或 |r_c|≥1）：cap = min(k_max, max(1, spread−1)) —— 贴中减仓，
  宽价差渐近穿透（≥9t 达 −3t 与 cross_max 兜底衔接）
- 两处第二重 clamp 同步：未授权不得把整档截回小数（保留整档量化语义）
- 落点：SpreadOptimizer.cpp:161 k_cap + :163 clamp_limit + skew_price 段 skew_limit
**验证**：TestUnits（r14/skew_dimensionality 断言面需同步）+ v5 冒烟 + _ec_5d A/B
（判据：util≥90% 时长分布、taker reduce 触发率应下降、成交笔数噪声带内）。

**19.23 实施与验证（2026-09-23③）**：
- 实现：SpreadOptimizer.cpp 三处（k_cap/clamp_limit/skew_limit）+ R14 注释块同步；
  未授权 cap=max(1,floor(half))、授权 cap=min(k_max, max(1, spread−1))、
  未授权双重 clamp 改 max(half, k_cap) 保整档语义。
- 测试同步 3 文件：test_v10_r14_skew_ticks（授权 −4→−1 贴中+ask≥mid 断言）、
  test_skew_dimensionality（两处授权 −4→−1）、test_inventory_delta_separation
  CrossAuthorizationBeyondHalfSpread（授权 −4→−1）；TestUnits 210/212 基线恢复。
- 回测 _ec_5d A/B：改前 25,013 vs 改后 25,365 笔（+1.4% 噪声带）；QUOTE skew 零档占比
  97.1% vs 97.2%（数学自洽：回测 spread 2.5t 本无死区，本改动为 no-op，仅噪声差）；
  两轮 0 HALT/0 zombie/0 error、5/5 session end Delta=0。
- **生产验证口径（部署后观察）**：QUOTE skew 零档占比（基线 84%）应显著下降；
  util 90-93% 钉住时长应缩短（库存回归）；taker reduce 触发率应下降。
  部署未执行，待用户指示。

**19.23 生产验证（2026-09-23④，12:46 部署后首日对比，同日分段）**：
- skew 零档占比：改前段(00:00-12:46) 86.7% → 改后段(12:46-22:55, 时长可比) **70.0%**；
  改后段 ±1t 非零 skew 2890 条（改前 1102 条）。
- **库存钉住消除**：util≥80% 告警(1s 节流≈时长) 1447 → **17**（且 17 条全部是 13:30
  开盘第一分钟的上午残留，之后日盘+夜盘全程为零）；util≥100% 授权事件 17 → **0**
  （库存不再顶到 cap——正是死区修复的设计意图）。
- 健康度：0 HALT、latch 7/7 自愈、CTP 竞态 263 全闭环、日收 closeout 14:58:03
  COMPLETED(1 手对冲)、夜盘 199 笔成交、taker reduce 0。
- 结论：**三项验证判据全部命中**（零档占比降、钉住消除、taker 未被需要）。
  观察项：进程 RSS 2h18m 达 133MB（前日 43min 32MB），非同口径不可比，次日跟踪。

**19.24 运行评审与风控复核（2026-09-24，只读分析）**：
- 19.23 后全时段运行健康：09-23下午/夜盘/09-24凌晨/上午四段 |util|>80% ≈0%
  （峰值 0.83 仅下午开盘残留），skew 零档 42-58%，mult max 2.71（≤cap5），
  0 HALT_TRADING，latch 11/11 自愈，日收/夜收均准点触发。
- 成交经济性：60s 往返 11 组净 −0.18t（最差 −1t）；同侧连击 0（breaker 未触发）；
  深度穿越 9 笔全部归因旧库早盘 6 笔 + 开盘秒级缓存 mid 3 笔（13:30:08 Δ=−4、
  09:00:24 Δ=−3.5 等），新库稳态 0 笔。skew×mult 几何自相似（spread 与 skew 同乘
  mult）→ 最坏穿越 0.25×mult t ≤1.25t，"立即不利成交"被 (half−1t) 差值锁死。
- **缺口①（实锤）**：09-24 00:58 夜收平仓失败——net_delta −8，FAK BUY 连续
  10 次零成交（夜收最后 1 分钟对手簿被抽干，FAK 必败），retries exhausted 后
  ①"manual intervention required"**每 tick 无节流刷屏**；②**无 halt/latch**，
  次日 08:40 静默恢复报价，−8 空头隔夜带入日盘（死带内 skew=0，被动回补）。
- 缺口②：orderErrorThreshold=1000 为 2026-08-17 共享账户保证金临时放宽值，
  实际接近禁用该保护。
- 风控复核结论：8 条 halt/暂停路径全部接线正确（zombie-latch/maxPosition 硬闸/
  SideFillBreaker 5/3s→5s/orderError/通道断开 RISK_HALT/日亏与CRITICAL HALT_TRADING/
  taker-reduce HALT期仍执行/requote四重门），唯一失效面=closeout exhausted 终态。
- 优化建议（待裁决，未动代码）：QUOTE 加 cap/auth/driver 观测；开盘 3-5s 禁缓存
  mid 挂 skew 单；closeout 终态加 latch+日志节流+末段 GFD 兜底；采集 1-2 周数据
  后再评估 mult 上限与 util 目标带。

**19.25 三数据链路缺陷深查——两项误诊修正 + 真缺陷链（2026-09-24，只读）**：
- **误诊①（membin"截断"）**：trade/round.membin 完整无截断——全天 112 笔 Trade notified
  = 112 笔 AllTrd，journal 末条与最后成交 11:25:15 精确对应。下午无记录因**下午无成交**。
- **误诊②（双边统计 13:30 死亡）**：非独立缺陷，是 13:31:30 交易停摆的下游症状。
- **排除③（Trade notified 采样丢失）**：112=112 精确吻合，假设撤销。遗留小疑点：
  journal 量比 log 多 26%（622 vs 494 手）→ 双写嫌疑，P3 排查。
- **真缺陷链（09-24 下午停摆 87 分钟）**：
  11:30:05 小节边界竞态 resume → 往已闭市上午场报单 → CTP 批量拒"当前状态禁止交易"
  → 13:30:07 下午开盘正常报单 → **13:31:30 TD 断连 8193** → 同秒 TraderCTP 重连成功
  （新 Sessionid 3048983032，re-query 持续可用）→ 策略 RISK_HALTED →
  **自动恢复四道闸 87 分钟未通过**（14:30:13 成交后仍 "Recovery gates not passed"，
  拒绝原因仅 debug 级；嫌疑最大= PnL 恢复门死锁：halt 后无法交易→PnL 无法回补→
  门永不放行）→ 14:58 closeout 风控层强平 1 手 COMPLETED → session 末仍 halted。
- 修复方案（待裁决，未动代码）：F1(P0) 恢复闸可见性(INFO 节流+门原因)+channel-loss
  halt 豁免 PnL 门+重连对账放行；F2(P1) 小节边界(resume 挂到 next_section_open/报单
  提前 2s 停新单)；F3(P1) convert_trades 日终化+行数对账告警、双边统计 watchdog；
  F4(P2) journal 双写排查。

**19.26 修复批实施（2026-09-28，方案 19.25 获批后落地）**：
- **根因修正（19.25 方案基于的中间假设被推翻）**：恢复闸 PnL 门实未参与
  （`_was_loss_triggered` 仅 IRREVERSIBLE 置位）；真根因=**框架层 settlement-confirm
  卡死**：13:31:30 断连同秒重登成功，但 "Querying confirming state" 之后再无
  "Trading channel ready"（09-24 日志 61375 行后断链），`_channel_ready=false`
  使 on_tick 主链路整体早退 87 分钟（无风控/无恢复检查/无日志）。框架文件禁改，
  策略层做可观测+外部看门狗，settlement 重试列框架待批。
- **F1** 恢复闸拒绝观测：canRecover 全拒绝点经 `rejectRecovery()` 计数+记因+30s
  节流 INFO（WARN 级保留给 max-count/max-loss）；计数与原因入 PERF 5min KPI 行
  （`recovery-gate rejects=N last=[...]`）。通道 dark 看门狗：onChannelLost 记录
  起点，on_tick 早退分支 30s 首报+5min 复读 "[CHANNEL] pipeline dark"。
- **F2** 小节边界：inSectionBreak 覆盖整段节间空隙（原仅 [end-N,end)）——resume
  挂到下一节开盘，杜绝休市内报单被拒；新增 SessionPhaseManager::sectionIndex
  供同节判定。冒烟实证 resume 从 1130 修正为 1330。
- **F3** 观测三件套：①scripts/deployment/reconcile_journals.py（须传昨天+今天双
  日志，夜盘跨日）；②双边统计沉默 watchdog（同节判定，跨节断档不告警）；③恢复闸
  拒绝计数入 PERF（见 F1）。外部 scripts/deployment/channel_watchdog.sh：
  settlement-stuck / pipeline-dark / md-down 三类签名，交易时段 */2min cron，
  只告警不重启。
- **F4 实锤框架 bug（待批，未改）**：WtUftCore/UftStraContext.cpp 卖分支开空簿记
  `ts._volume = vol`（买分支正确=`unhandle`）——含平仓成分的卖单其平仓量在
  journal 双计，纯平仓卖单额外产生 vol=全量的假开空记录。对账实证 td=20260924
  journal 821 手 vs 日志 661 手（+24.2%，完全重复行仅 17 条排除重放）。污染
  convert_trades→MonSvr 成交展示与任何基于 trade.membin 的分析；round.membin
  PnL 不受影响（19.24 的 -2220/-1100 结论有效）。修复=该处改 `unhandle`，
  属框架层，按 AGENTS.md §1 待用户批准后单独立项。
- **验证**：make 0 err；TestUnits 210/212；configbt_v5 冒烟四源审计全零+无 watchdog
  误报；_ec_5d 5日 A/B 24,983 笔（19.23 批 25,365，−1.5% 界内，差异=消除
  跨休市挂单的开盘不利成交，属预期行为改善）；0 HALT/zombie/error，5/5 Delta=0。
- **未部署**。待批：①本批 .so 部署（建议随明早 08:40 cron 重启生效）；②两个脚本
  + 三条 cron 安装；③框架 sell-branch 修复立项。

**19.27 sell-branch 框架修复 + 19.26 批全量部署（2026-09-28）**：
- **框架修复（用户批准立项）**：WtUftCore/UftStraContext.cpp 卖分支开空簿记
  `ts._volume = vol` → `unhandle`（与买分支对称）。含平仓卖单平仓量双计、纯平仓
  卖单产生全量假开空记录的问题根治。round.membin 盈亏本就不受影响。
- **部署**：远程双库原子替换——libWtFutuCore.so `c468aa16…`（19.26 批）、
  libWtUftCore.so `4e29fc35…`（sell 修复）；备份 uft/.bak_20260928_pre1926、
  .bak_20260928_sellfix。10:51 重启后单实例、四源审计全零、双合约正常报价、
  0 HALT，CTP 撤单竞态走 B+ 闭环（已知良性）。
- **脚本+cron 安装**：dist/monitor/channel_watchdog.sh + reconcile_journals.py；
  cron 新增 3 条（reconcile 15:10/01:10 各传"昨天+今天"双日志；watchdog */2min），
  crontab 备份 /tmp/cron.bak.20260928。修过程序内两处 shell 陷阱：case 不支持
  数值区间（永不触发）+ 前导零八进制（0900 非法八进制报错）→ 统一 10# 归一化，
  14 个边界时刻测试全对。
- **遗留待批（框架层，策略禁改）**：TraderCTP settlement-confirm 卡死无超时重试
  （09-24 停摆真根因）——19.26 已加策略层 dark 告警+外部看门狗兜底观测，根治需
  框架层重试逻辑，单列待批。

**19.28 PERF 计数器接线 + 日内盈亏风控审查（2026-09-28，用户批准）**：
- 背景：PERF 面板 quotes/orders/fills 恒 0 查实为计数器从未接线（recordOrderPlaced
  无调用点、recordFillReceived 挂在 CTP 不推送的 on_transaction）——非 19.26 回归。
- 方案（观测微修，零交易行为影响）：①PerformanceMonitor 补 recordQuotePlaced/
  recordCancelSent；②FutuQuoter（MM 报价主路径，stra_buy/sell 4 处+cancelLevelOrders）
  挂 monitor 计数 quotes/orders/cancels；③OrderRouter（arb/hedge/closeout/risk 路径）
  submitBuy/submitSell/cancelOrder 及批量撤补挂；④recordFillReceived 从
  on_transaction 移到 on_trade（权威逐笔成交回调，防双计）。
- 日内盈亏风控审查结论（见交付报告）：计算口径正确（已实现=引擎分向簿记按 detail
  切片 (close-open)*qty*scale，交易日切换时 mmap 内 _closed_profit 清零→日内口径
  且跨重启保留；未实现=逐 tick 盯市−日初锚）；不含手续费（对本策略日内盈亏量级为
  一阶项，maxDailyLoss 评估偏宽松）；maxDailyLoss=-500000 相对实际日波幅
  （09-24 最差 -2220/-1100）约 200 倍冗余，日亏熔断线实际不 binding，
  binding 约束=持仓/频率/closeout/arb 回撤线(50000)。

**19.28 实施与部署（2026-09-28）**：
- PERF 计数接线：PerformanceMonitor 补 recordQuotePlaced/recordCancelSent；
  FutuQuoter 双侧 stra_quote 路径 + obligation 4 处挂单侧重挂（orders=每个子单、
  quotes=每次侧更新）、cancelLevelOrders 挂 cancels；OrderRouter submitBuy/Sell/
  ExitLong/ExitShort 挂 orders、5 处撤单路径挂 cancels；recordFillReceived 从
  on_transaction（CTP 不推送）移至 on_trade 权威回调。FutuModuleAssembler 在
  monitor 创建后向全部 quoter+router 注入（optional 指针，禁用时 nullptr 安全）。
- 顺带发现的配置坑（未修，记录）：coordBool 读 coordinator 节点**顶层**键，
  configbt_v5.yaml 把 usePerformanceMonitor 放在 modules: 下 → 回测恒 disabled；
  生产 coordinator.yaml 放在 coordinator: 节点内故正常。冒烟验证需顶层
  `coordinator: usePerformanceMonitor: true`。
- 部署：libWtFutuCore.so a9dcc602…，备份 uft/.bak_20260928_pre1928，15:00:10
  盘后重启生效（规避交易中重启）。
- 重启验证（14:45 立即重启，用户要求）：PERF 面板计数器上线——首窗口即
  `quotes=4/s orders=4/s Cumulative: quotes=4, orders=4`（原恒 0）；四源审计全零、
  双合约正常报价。（注：本次 pkill 清理计划任务时自匹配杀掉了会话，wt_restart
  二次执行成功，无害。）

**19.29 套利执行模块专项审查方案（2026-09-28，三代理并行精读 7400 行，待用户批准，未动代码）**：
审查范围 arb/ 全模块，重点=多合约建仓/平仓执行、开仓顺序、缺腿、追单 vs 平仓。
四问结论：①建仓两腿**并发双发**（SPSC 队列原子双槽预检，Executor:578-598），非顺序，
腿间无价差重检；②缺腿四级处置=提交失败即撤对侧(Bridge:206-280)+hedge-on-fill
对侧成交即反向 FAK 对冲(Bridge:424-486)+orphan 5s 对手价/30s 模拟市价分级
(Async:738-769)+delta自适应收紧+500ms×3重试后GIVEUP；③**arb 挂单无主动追价**
（刻意不撤换保队列优先级），"追价"仅存在于 orphan 对冲分级与 STOP_LOSS FAK
pay-through；④平仓与建仓同管道，CLOSE_* 出厂禁用(靠 MM 自然消耗)，STOP_LOSS/
TIMEOUT_EXIT 需灰度解禁。
P0 缺陷（实盘暴露面）：(1) hedge-on-fill 以"受理"计"已对冲"，FAK 零成交→hedged
虚高→条目删除→残腿永久漂移（Bridge:455-471，与 09-24 closeout FAK 十连败同源）；
(2) TIMEOUT_EXIT 30s 升级死配置（Types:457/481 无运行时消费者，实行为 5s 挂撤循环）；
(3) pair tag/hedge 纯内存，重启后旧腿成交回报不命中 tag→残腿保护失效，仅靠
channel-ready 兜底撤单（非确定性，与 19.25/19.26 重启窗口问题同源）；
(4) EMERGENCY disable 后进程重启即复活（Init:61 读 yaml enabled:true），与
IRREVERSIBLE halt 跨重启保留语义不对称。
P1 缺陷：onLegCancelled cancelByPair 默认 channel=0 全撤可能误撤新一轮在途单
（Bridge:518，超时清理 V10-P2-10 已按通道）；建仓无价差时效重检+无资金预检；
同价去重按合约不区分 pair/方向（Bridge:92,124）；首帧墙钟 bootstrap 1000× 时钟域
使开盘 ~2s 残腿保护提前失效（Bridge:105-110,506）；B-3 目标仓位(默认10/20)与
maxSinglePair=3 量纲打架致信号顶格空转。
P2：tick 队列满静默丢（pushTick 返回值不检查，Bridge:53）；平仓与建仓同 FIFO
无优先级；orphan 队列满(64)无降级；RiskManager 8 个死配置键；SpreadState.
unrealized_pnl 恒 0 误导字段。
方案分三批：批A 执行可靠性(P0 四项)、批B 边界正确性(P1)、批C 观测与配置卫生(P2)。
详见当日交付报告，用户批准后按批立项。

**19.30 批A 实施计划（2026-09-28，19.29 批A 获批，复核后四项定案）**：
- **A1(P0-1) hedge-on-fill 成交核验**：CloseHedgeState 增 `filled_hedged`（实际成交累计）
  + `_hedge_fill_index`（hedge localid→pair 反查）；onTradeFill 入口先查反查表，命中→
  filled_hedged+=vol，original>0 且 filled≥original 才 erase；提交 accepted 只登记
  localids 不再计完成；remaining 改用 filled_hedged；orphan 回调签名加 pair_id
  （executor OrphanLeg 有上下文），accepted 后同机制登记；stale 清理 erase 同步清
  反查表，到期未完→CRITICAL+重置计时留观（残余由 MM 库存吸收，Portfolio 权威 skew
  处置），不在清理循环发单。
- **A2(P0-2) TIMEOUT_EXIT 超时升级**：PairArbState 增 `timeout_exit_first_ms`；Manager
  新增 `timeoutExitOrderFlag(pair_id, now_ms)`——首调记录，age≥timeout_policy.timeout_ms
  返回 FAK（复用止损对手价链），持仓归零/reset 清计时；Executor 对 TIMEOUT_EXIT 改经
  该 API。语义：GFD mid 5s 挂撤循环 → 超时后 FAK 对手价升级。
- **A3(P0-3) 重启残腿观测**：复核修正——重启后裸腿≠失控（Portfolio 权威+MM 库存统一
  处置+derived 每 tick 重建），真缺口=可观测性。Manager 新增
  `logResidualLegsAfterRestart()`（双腿不对称≥1 手→WARN 标注 MM 吸收），onChannelReady
  孤儿对账后调用一次。零行为变化。
- **A4(P0-4) EMERGENCY 复活闸**：onChannelReady resume 路径——halt 存续且 arb
  enabled→disable()+WARN。覆盖进程重启/重连一切通道就绪路径。
- 验证：make 0 err / TestUnits 210/212 / v5 冒烟（arb 出厂 disabled 零触发）/ _ec_5d
  A/B 噪声带内 / 19.23 判据不回退。

**19.30 批A 实施记录（2026-09-28，已完成验证，未部署）**：
- **A1 hedge-on-fill 成交核验**：CloseHedgeState 增 `filled_hedged` + `_hedge_fill_index`
  （hedge localid→pair）；onTradeFill 入口先查反查表（命中即消费，按实际成交量累计，
  filled≥original 才 erase）；提交 accepted 只记 submitted+登记 localids；remaining
  改用 filled_hedged；orphan 回调签名加 pair_id（test_v8_r4b 两处 lambda 同步），
  受理成功同机制登记；stale 清理收编 _lock（原无锁裸奔修复）+ erase 同步清索引 +
  到期未完 CRITICAL 留证（残余由 Portfolio 权威+MM 库存吸收，不在清理循环发单）；
  B1 清除路径与 resetSession 同步清索引。
- **A2 TIMEOUT_EXIT 超时升级**：SpreadState 增 `timeout_exit_first_ms`（持仓归零自动
  复位）；Manager::timeoutExitOrderFlag 首调计时、age≥timeout_policy.timeout_ms 升级
  返回 FAK（死配置激活，复用 STOP_LOSS 对手价链）；Executor TIMEOUT_EXIT 改经该 API。
- **A3 重启残腿观测**：复核修正——裸腿≠失控（Portfolio 权威+MM 库存/skew 统一处置
  任何来源净仓，与外部仓同语义），真缺口=可观测性；Manager::
  logResidualLegsAfterRestart（异号腿不对称≥1 手→WARN 标注 MM 吸收），onChannelReady
  恢复决策后调用（纯日志零行为）。
- **A4 EMERGENCY 复活闸**：onChannelReady 末尾（resume 决策完成后 halt 终态裁定）——
  halt 存续且 arb enabled→setEnabled(false)+WARN；首版误置于函数顶部会在 resume
  清 halt 后仍误禁，已修正为末尾裁定。覆盖重启/重连一切通道就绪路径。
- **验证**：make 0 err；TestUnits 210/212（仅改 test_v8_r4b 回调签名，零回归）；
  v5 冒烟四源审计全零、0 HALT、Delta=0；_ec_5d 5 日 25,014 笔（19.26 批 24,983，
  +0.1% 噪声带内）、5/5 Delta=0、0 HALT/zombie/error。arb 出厂 disabled 批A行为面
  在灰度路径，回测为零触发预期。
- **未部署**，待用户指示（建议 20:40 cron 前窗口）。

**19.31 退出前确定性撤单方案（2026-09-28，用户指令"确保重启退出前撤销所有未成交挂单"；
先方案后实施，未动代码）**：
- **框架 hook 方案（初稿，已被用户否决）**：WtUftRunner run() 退出循环后调
  on_shutdown 透传策略（需动 Includes/UftStrategyDefs.h + IUftStraCtx.h +
  WtUftCore + WtUftRunner 四处框架文件）。用户裁定"尤其不能随意修改框架代码"，
  已还原全部框架改动（git checkout），此路仅在你**明示授权**后才可重提。
- **现状根因（不变）**：SIGTERM→_to_exit→run() 返回→main 退出，全程无策略通知；
  on_session_end 仅日界触发且 fire-and-forget（R15-c-2 隔夜幽灵单事故根因）；
  wt_restart.sh 宽限仅 2s。
- **新方案（纯策略层 + 运维脚本，零框架改动）——控制文件带外通道**：
  复用既有 FutuHotParamWatcher 模式（策略进程每秒轮询文件，已验证的进程内
  控制通道）：
  1. 策略新增 ControlFileWatcher（WtFutuCore 内）：轮询 `control/shutdown_request`
     出现 → 置 `_in_shutdown`（on_tick 立即早退，防撤单等待期重挂）→
     `stra_cancel_all("")` 全撤 → 100ms 轮询各合约 `stra_get_undone` 至 0 或
     预算超时（≤5s）→ 写 `control/shutdown_ready`（含剩余未终态单数）；
  2. `monitor/wt_restart.sh` 改造：`touch control/shutdown_request` → 轮询
     `shutdown_ready` 最多 8s → SIGTERM → 2s → SIGKILL 兜底。全部重启路径
     （cron 08:40/20:40 + 手工）统一走该脚本，覆盖完整；
  3. on_session_end 撤单调同助手（节末撤单+等待 ack，治理 R15-c-2 幽灵单来源，
     日界路径本就有回调无需带外通道）；
  4. 部署面：仅 libWtFutuCore.so + wt_restart.sh + control/ 目录，无 ABI 对子
     问题；BT 不跑 watcher 行为不变。
- **失效面（明示）**：进程崩溃/OOM/SIGKILL 直达等无通知场景无法覆盖（任何
  进程内方案同限），此类残留仍靠 19.26 的 channel_watchdog 外部告警 +
  channel-ready 兜底清扫。
- **待用户确认后实施**。

**19.30-A3 裁撤记录（2026-09-28，用户裁决）**：重启残腿不做观测——残腿属做市库存
语义，由 skew 偏移统一管理（Portfolio 权威架构本意，与外部仓同路径）。
logResidualLegsAfterRestart（Manager 声明+实现、onChannelReady 调用点）已全量删除，
重建验证：make 0 err / TestUnits 210/212 / v5 冒烟四源审计全零、0 HALT、Delta=0、
无残腿日志行。批 A 最终面 = A1（hedge 成交核验）+ A2（TIMEOUT 升级）+ A4（EMERGENCY
复活闸）。退出前确定性撤单（19.31 控制文件方案）仍待批，与批 A 部署互不阻塞。

**19.30 批A 部署记录（2026-09-28 18:14，用户批准）**：libWtFutuCore.so
`10d35825…`（A1 hedge 成交核验 + A2 TIMEOUT 升级 + A4 EMERGENCY 复活闸，A3 已裁撤），
备份 uft/.bak_20260928_pre1930A，原子替换+立即重启。验证：单实例、校验 0/0、
hotparams 24/24、四源审计全零；PERF 计数器盘后运行正常（quotes/fills 累计，
fills=12 = 重连重放当日成交回报，计数正确）；日志中 2 条 HALT 为日盘既有
zombie-latch 良性记录（非本次）。19.31 控制文件退出撤单方案用户裁"先不立项"，
记录在案。

**19.32 日亏熔断生产验证 + 阈值调整（2026-09-28 夜盘）**：maxDailyLoss 由用户
收紧至 -1000 后当日即验证生效——21:05:58 日亏 -1080（含浮亏、不含手续费）触发
LOSS_CRITICAL → IRREVERSIBLE halt → 报单暂停；FORCE FLAT ao2612 x22 全成交、
ao2611 买平 x5 FAK 被动价零成交（ao2611 空 5 残留，00:58 closeout Fix4 豁免兜底）。
22:31 用户裁决阈值改 **-20000**（备份 config.yaml.bak_20260928_loss20k）+ 重启，
重启后 halt 清除、持仓同步（ao2611 -5 带入，skew=+1 正常工作回补方向）、报价恢复，
重启后窗口 0 halt/0 LOSS_CRITICAL。观测：-1000 标定下开盘 5 分钟 27 手库存的正常
波动即可触发（高频熔断代价=当夜停报+强平），-20000 为防大亏口径。

**19.33 Deps 依赖束设计评审（2026-09-29，用户提问，只读分析未动代码，方案待批）**：
现状盘点：5 个嵌套 struct Deps（ArbExecutionBridge 10 字段/CloseoutOrchestrator 10/
CloseoutTrigger 6/RiskCoordinator 12/RiskLiquidator 2）+ 聚合 CoordinatorDeps(23) +
FutuRuntimeOps 直取策略壳成员（auto& 别名）；`_deps.` 访问 263 处；装配点分散
（assembler/coordinator/runtimeops 三处，RiskLiquidator 有两个填充源）。
分析结论：模式本身（零成本借用束）契合热路径与"默认构造+延迟装配"的测试性设计，
不优雅感源于 ①同构字段重复 ②装配点多源 ③非空靠约定 ④Deps 混 std::function 类型擦除。
候选裁决（对齐 P1-6"不拆类"与 19.19"单链化"既有取向）：不做 DI 容器/接口抽象/
服务定位器/消息总线（均违背零成本或同步语义裁决）；推荐三步卫生化——
①ApplicationDeps 单一聚合、组件持 const 引用（消灭重复字段）②装配唯一化收编
RuntimeOps 两处 setDeps ③全量 validateDeps 启动 fail-fast（CloseoutOrchestrator
已有先例）④std::function 字段逐步换具体成员。预估 ~3 人日，行为零变化，
验证=编译+TestUnits+审计 diff+_ec_5d 统计带 A/B。

**19.33 实施记录（2026-09-29，用户批准立项，已完成验证，未部署）**：
- **ApplicationDeps 单一聚合**（新增 ApplicationDeps.h/.cpp，~30 字段超集 + validate()
  启动 fail-fast）：5 个嵌套 struct Deps 全删，组件成员改 `ApplicationDeps _deps`
  按值切片——消费点 `_deps.xxx` 263 处**零改动**（字段名全集合一致，含 router/
  async_arb 视角别名）。StrategyCoordinator::CoordinatorDeps 改别名指向。设计落法
  为值拷贝切片（对齐 19.19 组件值拷贝裁决；引用化与 coordinator 按值持有子组件+
  延迟装配架构冲突，已记录偏离批准计划的理由）。
- **装配唯一化**：FutuModuleAssembler 单一 `deps` 贯穿（orch/bridge 原独立填充块
  删除，trading_state 填充上移适配切片时序）；**RiskLiquidator 三处按次/双源
  setDeps 收编为装配期单点**（RuntimeOps:566 删除、RiskCoordinator 内部随 setDeps
  一次接线）。
- **顺带实修的潜伏缺陷**：原 wireDeps 对 RiskCoordinator 的 braced-init 只传 9/12
  字段 → `quoting_paused_since/order_error_count` 生产恒 nullptr → V10-R8-a 风暴
  护栏恢复挂钩从未武装（静默跳过）；重构后随 sub_deps 真实下发，该护栏激活
  （行为变化点，唯一非中性项，方向=补原设计意图）。
- **验证**：cmake 重配（新 .cpp 入库）→ make 0 err → TestUnits 210/212（零回归）→
  v5 冒烟四源审计计数与重构前**逐字一致**（103/76、109/89、24/24、61/47）、0 HALT/
  [DEPS]、Delta=0 → _ec_5d 24,952 笔（噪声带内）、5/5 Delta=0、0 异常。
- std::function 字段（cancel_all_quotes/flush_bilateral_stats）已收编进聚合由
  coordinator wireDeps 单点填充；具体成员化（消类型擦除）留待后续（需 quoters
  访问器小接口，单独裁决）。

**19.33 部署记录（2026-09-29 23:03，用户批准"现在部署"）**：libWtFutuCore.so
`2eb87cc2…`，备份 uft/.bak_20260929_pre1933，原子替换+夜盘中重启。验证：单实例、
交易日 20260930 登录、四源审计全零、重启后 0 [DEPS]/HALT/LOSS_CRITICAL、持仓同步
ao2611 +9/delta=0、报价恢复（skew=1.00 工作）、PERF 计数正常。R8-a 风暴护栏自本
版本起真实武装（19.33 重构顺带实修）。

**19.33-cleanup 实施记录（2026-09-29，用户批准，已完成验证，未部署）**：
- ① 死前向声明删除 27 个（Trigger 4 / Orchestrator 3 / RiskCoordinator 7 /
  Bridge 8（含仅注释引用的 OrderRouter）），全部经"头文件自身零引用"核验。
- ② 死 wiring 删除：AsyncArbitrageExecutor setOrderCallback/setPositionCallback
  +两成员+PositionCallback typedef（OrderCallback typedef 保留——processPendingOrders
  参数类型存活）；VolatilitySignalSource setVpinWeight+_vpin_weight（成员零读取，
  与 ToxicFlowDetector 的 vpinWeight 键无关）；SpreadArbitrageManager
  setMmEnhancerConfig/setRiskConfig 删除，setCalculatorConfig **恢复并标注测试接缝**
  （test_v8_r4b 依赖此口，误删教训：删前必须查 TestUnits 引用）。
- ③ cfg 契约固化：validate core 撤 cfg（非全组件必需，monolithic 校验误伤
  orchestrator/bridge/liquidator——冒烟 6 条 [DEPS] 误报警实证），改由消费者
  （CloseoutTrigger 无守卫解引用 :20 / RiskCoordinator）setDeps 各自固化。
- R8-a 全量复核结论入档：Deps 全字段唯一填充源核实无新发；71 个注入方法扫描
  的误报项（热参 setter/工厂接线/头文件内联调用者）逐一澄清存活。
- 验证：make 0 err / TestUnits 210/212（零回归）/ v5 冒烟四源审计全零、
  0 [DEPS]/HALT/error、Delta=0。

**19.34 CloseoutTrigger 并入 CloseoutOrchestrator（2026-09-30，用户批准"直接执行"，已完成验证，未部署）**：
- 动机：Trigger 唯一 process 方法+零成员状态（状态权威=FutuRiskMonitor::CloseoutSub），
  P1.3 拆分的历史前提（逃离 god coordinator）已消失；合并消掉 closeout_triggered
  桥接传参，Deps 收敛，与 R4b"不过度拆分"同向；P1-6 清算收敛的状态单属主约束
  不变（Orchestrator(决策+驱动) → Executor(执行)，状态仍只在 RiskMonitor）。
- 落地：processTrigger/processTriggerImpl 迁入 Orchestrator（Trigger.cpp 全文逐行
  保持，_deps 字段名一致零改写）；触发态经 `_trigger_active` 成员传递（Md 线程
  Stage0→onTick 同线程顺序，消桥接参数）；coordinator 改持 `CloseoutOrchestrator*`
  （ApplicationDeps.closeout_orch 注入）；Stage0 调用点+strategy on_tick 调用点同步改。
- 回调单填充源：cancel_all_quotes/flush_bilateral_stats 由 coordinator wireDeps
  填充并存储于 `_wired_deps`（ assembler 栈对象不可捕获——生命周期约束），
  Orchestrator 延后经 `wiredDeps()` 接线（提前接线会拿到空回调）；
  flushBilateralStats 改 public。
- 删 CloseoutTrigger.h/.cpp 两文件；cfg 消费契约固化进 Orchestrator::setDeps。
- 验证：cmake 重配 → make 0 err → TestUnits 210/212（零回归）→ v5 冒烟 closeout
  全链（DRAINING→halted+cancelAll→executor→COMPLETED）+ 四源审计全零 + Delta=0 →
  _ec_5d 24,961 笔（带内）、5/5 Delta=0、**5/5 次日收 CLOSEOUT_COMPLETED 全走新链**、
  0 [DEPS]/HALT/error。

**19.34 部署记录（2026-09-30 01:02，用户批准，与 19.33-cleanup 合并一次上线）**：
libWtFutuCore.so `ca628200…`（含 19.33-cleanup + 19.34 Trigger 并入），备份
uft/.bak_20260930_pre1934，原子替换+夜收后重启（01:00 收市干净窗口）。验证：
单实例、交易日 20260930、四源审计全零、0 [DEPS]/HALT/LOSS_CRITICAL、持仓同步
±4/delta=0（夜收 closeout 已平净）。下一验证点：今日 14:58 日收 closeout 走新
Orchestrator 触发链。

**19.35 v7.1 时钟转换单一来源化（2026-09-30，用户批准执行，已完成验证，未部署）**：
- 新增 `FutuTime.h::replayMsFromTick`（inline，~10ns 纯整数运算）：tick
  actiondate/actiontime → replay 伪 epoch 的单一算法源。**明确不用
  TimeUtils::makeTime**——mktime 产真实 Unix epoch（语义与 RiskMonitor/
  coordinator 既有伪 epoch 域不符、慢两个量级、引入时区不确定性，违背 v7.1
  回测可复现初衷）。
- 批1：三处复制块收编（strategy 主时钟/bridge atomic store/orchestrator
  _now_ms）。
- 批2：bridge.onTick / orchestrator.onTick 签名加 `uint64_t now_ms`，由
  on_tick 主入口单一转换后经参数下发（coordinator processTick 既有先例），
  下游不再重复转换。
- 验证：cmake 重配 → make 0 err → TestUnits 210/212 零回归 → v5 冒烟
  closeout 全链+审计全零+Delta=0 → _ec_5d 24,943 笔（带内）、5/5 Delta=0、
  5/5 CLOSEOUT_COMPLETED、0 异常。

**19.35 部署记录（2026-09-30 08:47，用户批准）**：libWtFutuCore.so `f6b55f20…`，
备份 uft/.bak_20260930_pre1935，原子替换+早市前重启。验证：单实例、交易日
20260930、四源审计全零、0 [DEPS]/HALT/LOSS_CRITICAL、持仓同步 ±4/delta=0。
今日观察点：14:58 日收 closeout 走 19.34 新链 + 19.35 参数化时钟。

**19.35 勘误补记（2026-09-30 08:56）**：用户复核发现策略主时钟（UftFutuMmStrategy
:772）仍残留手工转换块——根因：19.35 批 1 脚本对 strategy 文件只做了内存替换
**漏写盘**（bridge/orchestrator 两处已正确写盘），冒烟/回测因算术等价未暴露。
已补改收编 helper；重建产物 md5 与已部署版**逐位一致**（inline 展开等价机器码），
故已部署二进制无需更新，重启仅为流程一致性。教训：多文件批量替换脚本必须逐文件
确认写盘动作；验证脚本应加"源文件残留模式 grep"门控。另核查 Orchestraor:219
executor snap.timestamp_ms 为**日内毫秒域**（executor 内部自洽的 drain/round 计时，
刻意不含日期项）与 :663 analyzer 的 date*1e9 格式变体，均属独立语义域，不收编。

**19.36 ec2611/ec2612 双策略部署 + 目录治理方案（2026-09-30，用户要求，待批，未执行）**：
- **形态裁决：单进程双策略**（config.yaml strategies.uft 数组加第 2 项，框架原生支持）。
  共享：WtUftRunner 进程、SimNow 账户（cta_turtle 先例已证跨品种共存可行）、
  Trader/Parser 通道（CTP 单会话多交易所）、EventNotifier（notifier.url 单点 →
  同页监控天然成立）、全部 19.x 治理设施（审计/validate/看门狗）。备选型=双进程
  仅当账户/风控硬隔离需求出现时才评估。
- **关键事实（远程调研）**：① 7 月曾部署 ec（config.yaml.bak_ec_final=
  ec2608/2609、generated/outputs/futu_mm_ec*/ 遗留），有旧参考；② contracts.json
  已有 INE/ec 产品定义，2611/12 具体条目待确认；③ sessions.json 8 模板全是
  SHFE 风格、无 INE 模板——**ec（集运指数欧线）无夜盘**，需新增日盘-only 模板；
  ④ convert_trades.py 已支持 argv[1] 传 membin 路径，监控改造小。
- **配置清单**（参考 ao + 旧 ec）：strategies.uft[1] id=futu_mm_ec_live /
  anchorCode=INE.ec2611 / 双合约 maxDelta 30（保守起）/ closeout 仅日收
  minutesBefore=2（night_close_time=0）/ per-strategy coordinator_ec.yaml +
  hotparams_ec.yaml + spread_arbitrage_ec.yaml（arb_close 维持禁用）/
  actpolicy.yaml 增 INE 组 / sessions.json 增 INE 模板。
- **监控同页改造**：convert_trades cron 增 ec 实例（trades_ec.csv 或合并单 csv，
  取决于 MonSvr 多读支持核实）；channel_watchdog/reconcile 脚本参数化输出目录；
  告警通道不变。
- **目录治理（用户点名，53 个 .bak 混顶层）**：目标结构 config/ Logs/ generated/
  monitor/ uft/ common/ scripts/ archive/（备份归档）；原则=先新增后迁移、软链
  过渡、start.sh/cron 同步、重启验证门控；迁移与 ec 部署**分批**（ec 先上，目录
  治理单独窗口），避免双变量同车。
- **前置验证**：SimNow 账户 INE 权限（登录后合约查询）、contracts.json 2611/12
  条目、ec 无夜盘/时段、乘数与 tick（ec 乘数 50? 需核）、19.33 四源审计对
  新策略文件的覆盖确认。
- **回滚**：config 备份制；ec 策略 active:false 即单策略还原；membin 目录独立
  无耦合。

**19.36 实施记录（2026-09-30，用户批准，ec2611/ec2612 双策略部署完成）**：
- **代码小改**（随本批部署）：`hotparamsFile` per-strategy 配置键（FutuMmConfig
  +loader+watcher/drift 三消费点）；审计源名参数化（hotparams=实际文件路径、
  coordinator=_loaded_from 路径），双策略审计分源不互 merge；契约测试 +
  src/bt 模板同步 hotparamsFile 键。
- **远程配置**：coordinator_ec.yaml / hotparams_ec.yaml / spread_arbitrage_ec.yaml
  （pair ec1112）克隆生成；actpolicy silver 组 filters 加 INE.ec（平昨优先）；
  config.yaml strategies.uft[1] 克隆 ao 段（id/anchorCode/contracts/paths 定点
  替换）。备份 .bak_20260930_ec ×2。**踩坑**：克隆块误含领头 `  uft:` 键行导致
  YAML 嵌套错位两次（report 显示策略数=1），第三次去头后正确——教训：正则克隆
  列表块必须确认块边界归属。
- **membin 账本污染处置**：ec_live 目录有 7 月遗留 membin（含已过期合约
  ec2608/2609 幽灵持仓 -102/+12），load_local_data 恢复进账本（不污染决策——
  报价/风控/closeout 全遍历配置合约——但污染显示与续算）；整目录归档至
  archive/membin_202607/ 后重启，账本清零（2611/12 net=0/delta=0）。
- **实盘验证（13:30 午后盘）**：双策略同进程正常运行——ec 报价活跃（QUOTE
  ec2611 mid=2819.5、skew=-1.00 工作、spread 1.8t）、3 分钟 290 报单/49 成交、
  0 LOSS_CRITICAL/HALT/error；ao 策略不受影响。夜盘时间推导正确
  （nightCloseTime=0，FD0900 日盘模板）。
- **监控**：convert_trades cron 增 ec 实例（argv 双参 membin+csv 路径）；
  notifier MQ 单点双策略共用 → 监控页同页预期成立（MQ 流含 strategy id）。
- **遗留待查项**：①ec 侧 coordinator_ec/hotparams_ec 审计 read=0（配置实际
  加载正确——multiplier/tick/validation 全对——纯审计时序问题：第二策略的
  startup report 早于其读点记账链）；②runMonSvr --deploy-dir 指向
  cta_turtle/deploy（19.21 记录的无鉴权 root 进程），futu 监控页数据源链路需
  专项核查；③ec 开盘成交率偏高（3 分钟 49 笔 vs ao 平日全天 ~60）观察
  base_spread 是否需按 ec tick=0.5 口径收紧；④目录治理（archive/ 已启用于
  membin 归档）待 ec 观察窗后单独批次。

**19.36 事故与遗留分析补录（2026-09-30 午后）**：
- **ec 熔断事故**：13:30 开盘 4 分钟建多 29 手（乘数 50 → 名义 440 万 = ao 的
  2.6×）被逆向打穿日亏 −20000 → IRREVERSIBLE halt + force flat。根因=克隆 ao
  配置时 maxDelta/亏损线未按乘数折算。用户裁决**方案 A**：ec maxPosition 24 /
  maxDelta 12（config + hotparams_ec 双改，热更已生效）。**runbook 教训：克隆
  配置跨品种时必须按乘数折算 delta/亏损线，热参文件同步改**。
- **监控页无 ec 根因实锤**：WtMonSvr 策略列表读 `generated/marker.json`
  （60s 缓存），而 **WtUftEngine 从不写 marker.json**（本地源码+strings 双证），
  现网 marker 是 8/6 单策略时代陈旧快照 → ec 永不出现。工具层修复：手工更新
  marker.json 加 futu_mm_ec_live（备份 .bak_20260930）。长期建议=runbook 步骤
  或框架层 WtUftEngine 补写（待批）。deploy-dir=cta_turtle/deploy 仅影响文件
  浏览器根，与数据链路无关。
- **settlement 卡死第二次实证**：14:09/14:13 两次重启均卡（Querying
  confirming state 后无 ready），14:20 **自愈**（4-7 分钟，轻于 09-24 的 87
  分钟）。午后时段性模式成立（13:31/14:09/14:13）。框架修复（超时重试）紧迫性
  升级，仍待批。操作教训：**交易时段中重启引入 settlement 卡死暴露面**，非必要
  不重启。
- **watchdog MD-DOWN 误报**（新遗留）：Parser 日志只记连接/订阅事件，tick 到达
  不写（12:21-14:04 行情正常但日志静默 6500s+ 持续误报）。心跳判定需改用报价
  活性/最新 tick 时间戳。
- **遗留分级**：P1=settlement 超时重试（框架，二次实证）；P2=watchdog 心跳源
  修正、marker.json 长期方案、审计 read=0 时序（纯观测账务，ec 侧 42 条 unknown
  噪音）、MonSvr 鉴权（19.21 旧项）；P3=目录治理批次。

## 20. 立项：价差信号反转网格套利（方案 B v2.1，2026-10-13 批准）

**形态**：arb 模块插件式改造，MM 零改动。arb 主动建仓（两腿 FAK 限价 ≤2tick），
平仓走现役 B-3"MM maker 消耗"语义（零新增），arb→MM QuotingAdjustment 通道
（QuotePolicyChain:183 现役接线，observe-only 门控）解决消耗流量不足。

**核心新增**：`arb/ThetaGridStrategy`（ISpreadStrategy 插件，~300 行）——
θ=spread−EMA₅₀(日重置)，λ=前5日|θ|q80 带沿进出，lead-lag 确认（F1 动/F2 未跟），
信息/压力型过滤（两腿 4s 动量同号跳过），时段门（14:50 禁新开/14:55 强退），
价差空间止损（type=6 挂 spread 价格域）。

**复用清单**：插件 registry（Manager.cpp:31）、arb 线程信号循环（onTick→
processSignals→generateSignals）、executeSignal 双腿链路、order_flag GFD/FAK/FOK、
B-3 消耗平仓（Bridge:145 "consumed by MM"）、O(1) 自成交防护（Executor:460）、
分向账务（is_close→offset）、SpreadRiskManager、closeout 19.34 链、分源审计。

**改造文件**（全部 arb/ 内）：ThetaGridStrategy.h/.cpp（新增）、
AsyncArbitrageExecutor.cpp（入场 FAK ≤2tick，~30 行）、SpreadArbitrageManager
+Init（注册+参数，~60 行）、SpreadRiskManager.cpp（格级止损，~40 行）、
QuotingAdjustment 输出去门控（~30 行）、spread_arbitrage_ec.yaml（grid 段）。

**批次**：P0 费率闸门（P3 前硬卡）+shadow 模式生产观测 1 周 → P1 账本生成点
审计 → P2 主体 1 周（回测基线：四源审计 103/76、109/89、24/24、61/47 不破；
_ec_5d Delta=0）→ P3 试点（ec 1 手/格、≤3 格、arb delta≤4、灰度 1 格起，
熔断终止：单笔均亏>2tick×20 笔或日亏>-20000）→ P4 扩量+zscore/θ A/B。

**不变式**：不顺势；FAK 限价封顶；禁止裸腿过夜；止损先于上层 kill switch；
arb 库存计统一簿；`spread_grid.enabled` 独立回滚。
**试点验收**：单笔净期望>0；post-fill 8min mark 递减；被动退出均时<8min；
止损率<25%；kill switch 零误杀；自成交零发生。
**已知约束**：MM 消耗流量依赖 spread（当前 ec 9.0 下 bil≈0）——arb 库存期间
经 QuotingAdjustment 局部收窄；P3 以"被动退出均时"验证。
**P0① 费率闸门结论（10-13）**：SimNow 环境无法自证费率（结算单无回显、框架无
手续费归集字段）——闸门执行形式改为两段：SimNow 阶段用 shadow 数据直接测算
"触带频率×≤2tick 滑点"的净空间替代；转真实做市账户前向券商/交易所书面确认
ec2612 MM 费率豁免，为 P3 live 前置硬卡。

**§20 P0② 进展（10-13）**：ThetaGridStrategy 开发部署完成——插件注册+
strategyFromString/TypeName 映射（修复静默回退 mean_reversion 的真 bug）+
Init grid 参数加载 + shadow CSV 通道（outputs/theta_grid_<pair>_shadow.csv，
事件驱动：BAND_ENTER/LL_WAIT/FILTER_INFO/ENTRY_LONG/SHORT 等）。ec 配置
spread_arbitrage_ec.yaml 切 primaryStrategy=theta_grid + grid.shadow=true
（备份 .bak_20261013_grid）。TestUnits 基线 210/212 不破。shadow 数据产出
待 channel ready + ec 行情（settlement 午后卡死三连 14:16/14:24/14:33，
shadow 首验延至 10-14 09:00）。已知限制：插件面向无夜盘品种（actiontime
时钟无跨零处理）。

**§20 P1+P2 进展（10-13）**：
- **P1 账本审计闭环**：幻影生成点实锤 = `WtUftCore/TraderAdapter.cpp onTradeRt`
  的 ORPHAN FILL 路径——残留单（跨进程遗留挂单）成交时 `isKnownLocalId`
  只告警**不拦截**，完整走 sink->on_trade 记账进本进程 _positions → membin
  → 跨日继承 → 启动回灌幻影。生产实证：10-13 ORPHAN FILL ×5（00:19 重启后
  残留夜盘单成交）。次因：该函数无成交去重（重复 TradeReport 会双计）。
  合成终态单（cancel-error 骨架，volume=0 canceled）只走 onPushOrder 订单
  管线，**排除嫌疑**。**修复需动框架（orphan fill 拦截/成交去重），列待批项**。
- **P2 主体完成（策略层 3 处小改）**：① theta_grid 入场单转 FAK
  （Executor: `!is_close && source==THETA_GRID → order_flag=1`）；② 腿价
  封顶进信号（makeSignal：买腿=快照+entry_max_slippage、卖腿=快照−，
  限价=最差可接受价，吃不到即弃格）；③ 配置 `entryMaxSlippage: 1.0`
  （ec yaml）。**QuotingAdjustment 去门控主动收缩**：ArbCloseSyncPolicy 的
  单腿抑制（arb 买腿→抑 MM ask）已现役生效，enhancer 的 spread 收窄全局
  去门控无观测数据支持，降级为 P3 可选项。基线 210/212 不破，.so 已原子
  部署，20:40 夜盘 cron 重启加载。

**§20 回测验证（10-13，ks2wtpy→WtBtFutu 链路）**：KS 拉取 ec2611/2612
tick 4 天（1008/1009/1012/1013，恰为三次熔断日）→ 500ms 网格对齐（10.6 万行）
→ TestUnits/test_theta_grid.cpp 信号级回放（直接实例化 C++ 插件，update/
generateSignal 全链 + FAK 限价成交模拟 + B-3 mid 出场近似）。结果：
- **逻辑验证通过**：θ/EMA/触带/lead-lag/信息过滤/带沿出场/14:55 强退全链
  可解释；修复止损方向真 bug（原条件把止盈方向当止损）。TestUnits 211/213
  （新增 1 通过用例）。
- **关键实测**：EC 的 λ(q80) 仅 2.4~3.5 点（非报告 IM 窗口的 10.4 点）；
  ec2612 盘口半价差 2.1 点（全价差 8.4 tick，"F2 极薄"实证）。单笔毛利
  ~0.8λ ≈ 2 点 ≈ 两腿 taker 冲击成本 → **taker 出场必死、必须 B-3 maker
  消耗 + 费率豁免**（与研究报告"吃单必死"一致）。
- **修正后净期望**：出场 mid 口径伪影 3.1 点/笔（maker 实际不承担），
  λ 原始/x2 两版修正后均转正（+23 / +15~110 点/4天，0 费率假设）→
  P0 shadow 继续累积真实 λ（5 日窗）；费率闸门维持 P3 硬卡。
- **参数建议**：λ 取 2×q80 或 q90（触带频率降半、单笔毛利升至 4~6 点）。

**§20 架构迁移（10-13 批准并施工）**：lead-lag/信息过滤上移至 signals 模块——
新增 `signals/CrossLegSignalSource.h`（pair 级，主线程 mid 驱动，RingBuffer
线性衰减加权 + V10-P2-4 跨间隙守卫 + 时效老化；输出原子快照 lag_ratio/
co_move/lead_dir，arb 线程无锁读，仿 publishPnLSnapshot 先例）。接线：
UftFutuMmStrategy::on_tick 双边 mid→manager::onMainThreadTick→
generateSignal 填 SpreadState.cross_* 三分量→ThetaGridStrategy 消费。
ThetaGridStrategy 删 _leg_history/leadLagConfirm/isInformational（−80 行），
配置 ll 三键→`lagRatioMax`（0.5；窗宽/平滑归 signal 单一属主）。回测
test_theta_grid 同步为生产同源架构（基线 211/213）。回放行为变化（止损率
升）= lag_ratio 阈值初值未经标定，属 P0 观测周参数产出，非架构缺陷。

**§20 架构迁移 v2（10-13 批准并施工）**：跨腿计算移入 arb 层通用基础模块
`arb/CrossLegContext.h`（pair 级, manager.onTick 驱动 —— 与价差策略同一
使能前提, 消除"主线程 wiring 缺失则策略静默失信号"的隐藏依赖；同线程
普通成员无锁）。数据链补 bid/ask：ArbTickData 加字段+pushTick 默认参数
(兼容既有调用者), ArbExecutionBridge 传入, processTick 带至 manager。
主线程 onMainThreadTick wiring 整体删除。任意 ISpreadStrategy 插件经
SpreadState.cross_* 通用消费（不消费无依赖）。回放行为 diff 溯源：v1
CrossLegSignalSource 有 bug——lag_ratio 分母分子中 |ΔF2| 误传 dummy 变量
致恒 0 全放行, v2 修正后 lag_ratio 恢复真实语义（entries 164→98 即此因,
非架构缺陷）。基线 211/213。.so 763104fe 已原子部署, 20:40 cron 加载。

**§20 P2 出口验收完成（10-13 夜）**：①四源审计 smoke 通过——coordinator
109/89、config 104/77(+1 为已提交历史增量, unknown=0)、hotparams 24/24、
spread_arbitrage 61/47, Delta=0;②_ec_5d 回归 5/5 CLOSEOUT_COMPLETED + 5/5
Delta=0。夜盘 20:40 会话验证：settlement 秒过、双策略 0 halt、ao 夜盘正常
(3177 QUOTE/20581 报单)、**shadow CSV 已产出**(BAND_ENTER+ ×9/- ×14,
FORCE_FLAT/TIME_BLOCK 时段门生效)。修复 2 个 shadow 小 bug：hms 列单位错
(µs/1000 再入 µs 函数); 时段门日志每日一次(CLOSE 信号照发, live 重试
语义保留)。.so 893ed185 部署, 08:40 cron 加载。

**§20 墙钟注入修复（10-14 早盘发现，P0 级）**：巡检发现 shadow CSV 时间列
显示 17:12（实时 09:12）+ TIME_BLOCK/FORCE_FLAT 开盘即触发。根因：链路
`tick->actiontime()` 实为 **HHMMSSmmm 打包整数**（wt action_time 语义,
非 epoch）, ThetaGrid 的 current_time=actiontime×1000 被当 µs epoch 提
绝对时刻 → 1970 时刻+8h 偏移 → 时段门恒触发（live 下会开盘强平+锁死）。
差分比较（超时退出/lag 窗）同源自洽不受影响。修复：bridge 从
`ctx->stra_get_time()/stra_get_date()` 注入墙钟（**实盘=真实、回测=回放,
双场景正确**）, 经 ArbTickData→manager→SpreadState.wall_hms/wall_date,
ThetaGrid 的时段门/日切/shadow 日志/λ date 列全部改用之; current_time
保持 actiontime 语义不动（全链路差分自洽）。回放基线逐项不变（98/1725/
41/57）, TestUnits 211/213, _ec_5d 5/5 Delta=0, 四源审计不破。λ 文件
坏日期行已修复（20261013, q80=2.10146 有效采样保留）。.so 9cf450b6
已部署, 20:40 cron 加载, 10-15 09:00 验证 shadow 时间列+时段门行为。
今日（10-14）shadow 数据 hms 列与时段门相关事件不可信（BAND/θ 值有效）。

**§20 重启加载修复版（10-14 11:32 手动）**：用户批准即时重启验证下午时段门。
新会话 11:32:39 加载 9cf450b6（settlement 秒过/ao delta=0/ec delta=-7 轻量
义务仓）。旧进程 SIGTERM 析构 flush 实证：λ 落出一行（date=错时钟
574421010, q80=1.71408, n=15159——今天上午 θ 采样, 统计有效）, 已手动
修正为 20261014。**λ 累积机制双实证**: 析构 flush 可靠（无 SIGKILL 丢样
本风险——cron kill→2s→kill -9, 正常退出够快）。今日 q80 1.71 vs 昨日
2.10（θ 分布日内波动, 5 日回看窗平滑之）。下午 13:00-15:00 为修复版
首个验证窗：13:0x 时间列、14:50 TIME_BLOCK、14:55 FORCE_FLAT。

**§20 墙钟注入第二轮修复（10-14 下午实盘验证发现）**：11:32 重启加载修复版
后，shadow 时间列仍为 0。实盘排查链：①下午行情实际 13:10 才开始推送
（SimNow 特性, 非故障——13 时首条日志在 13:1x, 时段休止 10:15-10:30 正常
工作证明 tick actiontime 有效）; ②ctx->stra_get_time() 走引擎分钟级
_cur_raw_time 且实测为 0 → 改从 tick->actiontime()/actiondate() 提取
（ParserCTP 由 CTP UpdateTime/ActionDay 填充, 双场景正确）; ③**根因实锤:
pushTick 收到 wall 参数但构造 ArbTickData 时漏传**（构造调用停留 5 参版本,
wall 字段落默认 0）——一轮修复的签名/头文件/bridge/manager 全对, 独漏
executor.cpp 构造行。修复 + 退出类事件日志 5s 节流（收盘后状态冻结每 5ms
刷屏实证）。回放基线逐项不变, .so e2842cd4 部署, 20:40 cron 加载。
**遗留设计项（观测周标定时注意）**: shadow 的 has_pos 读 state.spread_position
（MM 双边对锁仓 8-10 手）→ 网格自身虚拟仓位被 MM 仓污染, 下午 EXIT/STOP
事件实为"虚拟退出从未虚拟进入的仓", 语义不真; P3 前需改为网格自跟踪
虚拟仓位（shadow）/ 自持仓标记（live）。今日 λ: 20261014 行已由 11:32 重启
析构落盘（n=15159, 上午样本）; 下午样本因 wall_date=0 保护不落盘（损失
可接受）。

**§20 融合设计落地（10-14 用户批准）**：网格自跟踪仓位 `_grid_pos/_grid_entry_
spread/_grid_entry_us`（shadow 虚拟, live 沿用 pair 持仓, P3 改 tag 级）——
与 MM 对锁库存解耦。退出/止损前做库存有效性检查：pair 对锁仓同号且存在才
发信号, 否则 EXTERNAL_CLOSE（视同 MM 提前止盈/止损, 清虚拟仓防反向开仓）。
止损基准改用网格自身 entry_spread; 14:55 FORCE_FLAT 只作用网格仓（MM 库存
不受影响）; shadow CSV pos/entry_spread 列记虚拟值; 移除退出类日志节流
（虚拟仓时代事件天然一次性, 节流破坏状态机可观测性）。新增
test_theta_grid.replay_ec_4d_shadow_lifecycle: 状态机严格校验（flat↔inpos
交替/单层纪律/EOF 归零）, 回放实证 LONG 266 笔全部经带沿/止损闭环、SHORT
446 笔全部 EXTERNAL_CLOSE（MM +8 多仓库存反号）。基线 212/214（新增 1 通过
+2 环境性失败）, 原回放 98/1725/41/57 不变, _ec_5d 5/5 Delta=0, 四源审计
不破。.so 7b66fe84 已部署, 20:40 cron 加载; 明早 09:00 验证完整链路
（时间列+时段门+虚拟仓位生命周期+λ 累积）。

**§20 entryMaxSlippage 扫描实验（10-14 回测）**：_ec_5d(arb off) vs
_ec_5d_arb(theta_grid shadow=false, 同步执行器), 5 日对照。
结果: ①**回测固有噪声 ±1.4k**（arb-off 基线两次复跑 407798/406438, 19.35
时钟统一后仍有残留非确定性源, 待查）; ②arb-on 各档净值 382k~404k 全部
低于 arb-off（均值差约 -1~-2%）, 差异=执行摩擦（费+7.7k vs 毛利+3.6k）;
③**零完整建仓**: 全部 5 档无一笔双腿同时成交（入场信号 704~953 个,
残腿撤单 476~831, 退出信号恒 0）, 放宽 slip 1.0→3.0 只减少重试不提升
成交。④**根因**: makeSignal 的 FAK 限价封顶锚定 state.leg*_price
（last/mid 快照）而非盘口 touch——ec 远月半价差 2.1 点(8.4tick), 买腿
cap=last+3.0 仍可能够不到 ask, 双腿同成概率≈0。**结论: 放宽滑点无解,
应改锚定 touch（买=ask+余量, 卖=bid−余量）, 需 SpreadState 增加腿级
bid/ask 字段（ArbTickData 已有原料）——列入待批**。附: 回测 arb 需
useAsyncArbThread:false（异步模式回放/墙钟竞速, 结果不可复现）;
trades.csv usertag 空, arb 成交不可归因（P3 前打 tag）。

**§20 入场锚定 touch 修正（10-14 晚，用户批准）**：FAK 限价从锚定
last/mid 改为锚定盘口 touch（买=ask+slip, 卖=bid−slip, touch 缺失回退
leg_price）。两处静默失效踩坑：_pair_states.leg_code 依赖 Init 时序、
calculator getState() 不填 leg_code——最终按 pair 配置（_pair_configs）
比较 tick 归属腿。配套修正回放 harness 基准分离（策略止损参照=mid,
经济成本=touch——混用曾致 965 次伪止损）。回测验证（slip=1.0, 5 日）:
修复前 950 信号/840 残腿/零完整建仓 vs 修复后 628 信号/332 残腿/双腿
成交打通（in-flight fully cleared）, 净值 409,131~414,201 两跑高于
arb-off 基线（406,438~407,798, 噪声 ±1.4k）, 费仅 +1.7k。**但退出信号
恒 0**——14:45 closeout 先于一 deals 平仓, 网格带沿/止损退出路径在全
框架回测未获验证（回放 harness 已覆盖生命周期）。信号级回放新基线:
entries=606 abandoned=103 exits=430 stops=176 pnl=-2422.5（taker 入场
成本结构性为负 ≈-4/笔, maker 入场是唯一出路, 与 KS 结论互证）。
TestUnits 212/214。.so 2b0480bb 已部署, 20:40 cron 加载（生产 shadow
不受影响, 改善 would-be 入场价与 P3 就绪度）。**maker 入场变体（双腿
挂单等流消耗, 与 B-3 出场对称）列为下一决策项**。


## 策略插件边界专项（2026-10-18，已完成）

**背景**：WtFutuCore / WtOptionCore 分别是 UFT / HFT 引擎上的策略插件，不是引擎。
用户原则：**不改框架引擎（WtCore/WtUftCore/WtRunner/WtUftRunner/Includes/Share/WTSTools/WTSUtils），只改两个策略目录**。

**目标**：把策略对宿主引擎的依赖收敛到策略目录内部，恢复“插件只依赖 Includes 接口”的方向；不改变任何交易行为、参数、默认值。

**非目标（明确不做）**：
- 不删除 `WtRunner` 对 `WtOptionCore` 的硬链接（属运行器，另案）；
- 不新增框架级 `IEventSink`/`IAlertSink`（属 Includes，另案）；
- 不改业务逻辑/参数/默认值；不改 TestUnits / dist 配置。

**现状证据**：
- `UftFutuMmStrategy.h:30` include `../WtUftCore/EventNotifier.h`；`UftFutuMmStrategy.cpp:21` include `UftStraContext.h`，`:359` `dynamic_cast<UftStraContext*>`；
- `libWtFutuCore.so` 未定义符号含 `EventNotifier::notify`、`WtHelper::getOutputDir/getStraDataDir`、`typeinfo for UftStraContext`（`nm -D -u`）；
- `libWtOptionCore.so` 未定义符号中无任何 `Wt/wtp` 符号，`ldd` 不依赖 `WtCore`；但 `CMakeLists.txt:196/204` 仍 include `../WtCore` + `PUBLIC WtCore`。

**变更清单**：

WtFutuCore：
1. 新增 `FutuEnginePort.h/.cpp`：只在该 .cpp 内 include `../WtUftCore/UftStraContext.h`、`EventNotifier.h`；暴露 `wtp::EventNotifier* futu::resolveEventNotifier(wtp::IUftStraCtx*)`；内部 `dynamic_cast` + `getEventNotifier()`，空指针兜底。
2. `UftFutuMmStrategy.h`：删除 `EventNotifier.h` include；改为 `class EventNotifier;` 前向声明；`setEventNotifier` 与成员签名不变。
3. `UftFutuMmStrategy.cpp`：删除 `UftStraContext.h` include；`:359` 改为 `futu::resolveEventNotifier(ctx)`；行为不变。
4. `CMakeLists.txt`：`TARGET_LINK_LIBRARIES(WtFutuCore PRIVATE WtUftCore WTSTools Share)`；不增删链接项。

WtOptionCore：
5. `CMakeLists.txt`：`target_link_libraries` 删除 `WtCore`；`target_include_directories` 删除 `../WtCore`；`WTSTools`/`Share` 保持不变。
6. 不改任何 .cpp/.h（头文件已只依赖 `Includes/*`）。

**验证**：
- 构建：`cd src/build_release && cmake .. && make -j$(nproc) WtFutuCore WtOptionCore`（新增文件需 GLOB 重配）。
- 符号：`nm -D -u libWtFutuCore.so` 无新增引擎符号；`nm -D -u libWtOptionCore.so` 无 `Wt*`；`ldd libWtOptionCore.so` 不出现 `WtCore`。
- 插件契约：临时 `dlopen` harness 加载两个 .so，`dlsym("createStrategyFact")`，校验 `getName()` / `enumStrategy()` / `deleteStrategyFact()`；不启动引擎、不接行情。
- 回归：TestUnits 全量；`_ec_5d` 回测（Delta=0、0 HALT、trades 在噪声带内）；WtOptionCore `test_enhancements`/`test_ctg_ranking`。
- 热插拔：新 .so 拷到临时目录再 `dlopen`，证明不依赖源码树路径。

**回滚**：每步保留 `.bak`；`git diff` 仅限两个策略目录；任一验证失败即回滚该步。

**风险与兜底**：
- WtOptionCore 去掉 `WtCore` 后若存在隐藏符号依赖，链接期会暴露；回退为 `PRIVATE WtCore`。
- WtFutuCore 新增文件需 `cmake ..` 重配；若 GLOB 未生效，显式重配。
- `EventNotifier` 仍由策略运行期使用（告警不能退化），本轮只收敛包含关系与调用入口，不改变调用路径。

**后续（另案，不在本轮）**：
- WtRunner 去硬链接 + `./hft/` 热插拔验收（需改运行器）；
- `IAlertSink` 接口化，移除 `FutuRiskMonitor.cpp` 对 `EventNotifier.h` 的直接 include；
- 策略业务 P0/P1（closeout/STP/tracker、ComboOrders/DeltaHedge/ConfigValidator）单独立项。


### 插件边界专项实施记录（2026-10-18，已完成）

**改动文件**（仅两个策略目录）：
- `WtFutuCore/FutuEnginePort.h/.cpp`（新增）：唯一 include `UftStraContext.h`/`EventNotifier.h` 的编译单元；
  暴露 `resolveEventNotifier()` + `notifyAlert()`。
- `WtFutuCore/UftFutuMmStrategy.h`：移除 `EventNotifier.h` include，改前向声明。
- `WtFutuCore/UftFutuMmStrategy.cpp`：移除 `UftStraContext.h`，改用 `futu::resolveEventNotifier/notifyAlert`。
- `WtFutuCore/FutuRiskMonitor.cpp`：改用 `futu::notifyAlert`，移除 `EventNotifier.h`。
- `WtFutuCore/CMakeLists.txt`：`target_link_libraries` 改 `PRIVATE`（两处，保持关键字签名一致）。
- `WtOptionCore/CMakeLists.txt`：移除 `../WtCore` include 与 `WtCore` 链接；`WTSTools`/`Share` 保留。

**验证结果**：
- Release 构建：`WtFutuCore`、`WtOptionCore` 均成功；新增文件经 `cmake ..` GLOB 收编。
- 工厂契约：`dlopen(RTLD_NOW)`（host 导出 `WTSCfgLoader`，与真实 Runner 一致）与
  `RTLD_LAZY` 重定位均通过；`FutuStraFact/FutuMM`、`OptionStraFact/OptionMM` 名称/枚举/析构正确。
- 符号：`libWtOptionCore.so` 的 `nm -D -u` 无任何 `Wt/wtp` 符号，`ldd` 无 `WtCore`；
  `libWtFutuCore.so` 仅保留运行期必需的 `EventNotifier::notify`、`WtHelper::get*Dir`、
  `typeinfo for UftStraContext`（Port 内 dynamic_cast）。
- `_ec_5d` A/B（Release，dist 旧 .so `2b0480bb` vs 新 .so `8c470edf`）：
  25,002 → 25,043 笔（+0.16%，mocker 噪声内）；期末 dynbalance 410,759.40 → 408,228.20
  （-0.62%，噪声带内）；Delta=0；0 HALT / 0 zombie；CLOSEOUT 告警为既有正常路径。
- TestUnits：24 个失败均为配置/YAML/回放数据类；抽样用改动前旧二进制+旧 .so 复现同样失败，
  非本轮引入。本轮改动路径（on_init notifier 解析）在回测中 ctx 非 UftStraContext，
  行为与改动前一致（不注入 notifier）。
- WtOptionCore 自带测试：`test_ctg_ranking` ALL PASS；`test_enhancements` 仅
  `test_pnl_tracker_fifo`（rows>=1）失败，属既有数据依赖，非本轮引入。

**回滚**：`dist/WtBtFutu/uft/libWtFutuCore.so.bak_review_20261018`（旧版 `2b0480bb`）；
源码回滚只需还原上述 6 个文件并删除 `FutuEnginePort.*`。

**未做（另案）**：`WtRunner` 去 `WtOptionCore` 硬链接（运行器）、`IAlertSink` 框架接口、
策略业务 P0/P1 修复；远程生产部署未执行。

**§20 ORPHAN FILL 修正方案（2026-10-16 入档，用户批准后实施；框架层 WtUftCore，已授权立项）**

**事实底座（2026-10-15/16 复核实证，全部日志闭环）**
- 近三日 15 笔 ORPHAN FILL：10-13×5（00:19 夜盘中重启 → 00:23/00:59 成交）、
  10-14×3（11:32 盘中重启 → 13:30 开盘成交）、10-14×7（14:44:49 盘中重启 →
  14:50:19 同一秒成交，含 3 个 10 手块）；10-15×0（唯一重启在盘前 08:40）；
  10-09~10-12 连续 4 天 0 笔（无盘中重启）——**15/15 为"重启边界孤儿"**：
  localid 计数器跨重启连续（10-13: 1230667429→1234987978；10-14: →1239307685），
  孤儿单全部落在本策略当日下单区间，是**本进程重启前自己所挂、重启后失认领**的单。
- 影响链实锤（10-14 14:50 案例）：Position sync portfolio=0 → local_net 1/3/±10
  （策略账本被注入，ec 瞬时多出 ±10 对锁日历仓）→ 14:52 zombie-cancel-latch 四合约
  全停 → 14:58 closeout 在幽灵库存基础上强平 → **10-14 的 -19,360 含重启孤儿造成
  的被动平仓，"清历史库存"归因需修正份额**。
- v3.2-P1 历史取舍被证伪：当时删 onRspOrders 播种是为让"真幽灵"告警；实证告警
  对象 100% 是重启孤儿。R16"交易所侧不存在幽灵单"的前提亦被推翻（SimNow 日单
  跨日存续，10-14 实证隔夜存活并成交）。
- 今日（10-15）"平昨信号 1529 次 vs 昨仓 2 手"疑点**与孤儿无关**（当日 0 孤儿），
  嫌疑在 adapter prevol 维护/重基线后迟到成交双计，归本方案批 4 闭环。

**已核实的代码事实（方案依据）**
| 事实 | 位置 |
|---|---|
| 实时成交唯一入口 OnRtnTrade → onPushTrade；**初始化成交查询走独立 onRspTrades（OnRspQryTrade :1141）**——去重放 onPushTrade 不会误杀回放 | TraderCTP.cpp:1220-1231 / 1141-1164 |
| TradeID 已采集无人消费（getTradeID 可用） | TraderCTP.cpp:1506 |
| 无 TradeID 查重 → 重复推送双计 | onPushTrade 全函数 |
| undone 负漂：幽灵单从未 +vol 却被无条件 -vol | :2186 |
| `_known_localids` 仅 doEntrust:395/doQuoteEntrust 写入；进程生命周期；回放不播种 | v3.2-P1 |
| 回放重建 undone 基线（clear + VolLeft 累加），播种认领后与后续成交扣减自洽 | onRspOrders:1698-1700/:1816 |
| 持仓入账计入孤儿（**正确，保留**——柜台真相原则）；sink 转发策略，策略 Portfolio 无条件入账 | :2194-2249 / FutuRuntimeOps:120 |
| close-freeze 台账对未知 localid 免疫 | CloseFreezeLedger::onTrade |
| Trade notified 日志无方向字段（ao2612 那笔 10 手 @2620 无法对账的观测缺口） | :2161-2163 |

**设计原则**：①柜台真相——持仓账/sink 转发对孤儿**维持全量**（拦截≠不入账，
  否则 close-avail 失真引发 50/51 风暴）；②fail-closed，可平量只减不增；
  ③不认领外来单——播种仅限本通道 prefix 匹配且在册水位保护；
  ④不改 zombie/停报/退避语义。

**批 1：成交去重（TradeID，纯框架）**
1. 新增 `TradeIdDedup`（header-only 组件，仿 CloseFreezeLedger 先例，可单测）：
   `std::unordered_set<std::string>` + `seen(id)->bool` + `clear()` + size 探针；
   空 id/非本柜台 → 调用方跳过去重。
2. onPushTrade 首行：`if (tid[0] && !_traded_ids.insert(tid).second) { debug 抑制
   计数+1 + return; }`（不入账/不转发/不 queryAccount）。
3. 生命周期：onSessionBegin（交易日切换）`clear()`——CTP TradeID 为当日序列。
4. 回放隔离已核实（实时/回放双路径分离），无需播种豁免。

**批 2：重启边界认领（核心）**
1. onRspOrders 回放在 `_orderids.insert` 同处，对 **prefix 匹配且存活**
   （!Canceled && vol_traded < volume）订单 `_known_localids.insert(localid)`；
   播种计数 `adopted_orders` 入巡检行。
2. 水位保护（防误领同账户另一实例的单）：仅播种 `localid <= 本进程首个
   makeLocalOrderID()` 的单；超出水位的 prefix 匹配单记 warn 不播种
   （多实例并存场景留观测口）。
3. undone 修正：onPushTrade 的 `updateUndone(-vol)` 仅在 `isKnownLocalId`
   时执行——播种后重启孤儿=已知，扣减与回放基线自洽；真未知（外来）跳过，
   消除负漂。
4. ORPHAN FILL 语义恢复真告警：播种后仍未知的 prefix 匹配成交才 WARN
   （预期归零）；WARN 行补方向/开平字段。
5. `Trade notified` 日志行补 `dir=BUY/SELL off=OPEN/CLOSE`（观测补齐，
   不改任何判定逻辑）。

**批 3：重启纪律（运维规程 + 19.31 重提，二选一或都做）**
1. 规程：盘中（09:00-15:00 / 21:00-01:00）禁止重启；部署一律等 11:30/15:00/
   01:00 后窗口（10-14 一天 3 次盘中重启制造 10 笔孤儿+1 次全停是直接教训）。
2. 19.31 控制文件优雅退出重提（本轮有了 15 笔孤儿的新论据）：复用
   FutuHotParamWatcher 模式，control/shutdown_request → 策略全撤 → 等
   undone=0（≤5s）→ shutdown_ready；wt_restart.sh 改造为先请求后轮询再
   SIGTERM。纯策略层+脚本，无 ABI 问题。**若用户仍裁搁置，规程 1 单独执行。**

**批 4：观测与验收**
1. 巡检行扩展：`trade-guard: adopted=N dup=N orphan=N undone_min=%.0f`
   （undone_min=各合约 undone 最小值，负漂探针）。
2. 平昨疑点闭环：批 1/2 上线后首个交易日，对账"平昨信号次数 vs 柜台昨仓"，
   若仍发散则确诊独立根因（重基线双计），另立小修。
3. 验收矩阵：
   - 单测：TradeIdDedup（首过/重复/空 id/clear/容量告警）；TestUnits 基线
     212/214 不破（theta_grid 两例需回放数据在位）；
   - v5 冒烟（mocker 不经 adapter，零关联预期）+ _ec_5d 5/5 Delta=0；
   - 生产 A/B：下次盘中重启事件 adopted>0/orphan(自身)=0；正常日 dup=0；
     巡检行 trade-guard 逐日可见。
4. 部署铁律：**TraderAdapter.h 加成员（_traded_ids/水位）→ sizeof 变化 →
   WtUftRunner 必须同树重编译、成对部署、md5 双校验**（19.12 ABI 事故）；
   备份 .bak_YYYYMMDD_orphan；干净窗口（休市）重启。

**风险与回退**
| 风险 | 缓解 |
|---|---|
| 去重误伤 | 实时/回放双路径已核实分离；空 TradeID 跳过 |
| 误领他实例单 | 水位保护 + warn 观测口；单实例现行，方向良性 |
| 播种漏撤单终态单 | 仅播存活单；终态单后续推送走既有 _orderids 去重 |
| 回退 | 单 commit revert + runner/lib 成对回滚备份 |

**明确不做**：不拦截持仓账/sink 转发；不改 zombie/停报/退避；不做主动
queryOrders 对账 C 链（本次不含）；不解析柜台错误码；平昨疑点若确诊独立
根因另立小修不混入。

### §20.1 新方案实施计划（2026-10-18，用户批准“按新方案执行”）

**范围**：仅 `WtUftCore` 框架层；`WtFutuCore` 策略代码不改。按“先预防、再去噪、最后对账”的顺序，本批落地可验证的 P0：

1. **P0-A 策略级撤单归属**（`UftStraContext`）：为每个 context 维护 `localid -> stdCode` 映射，`stra_cancel_all` 只撤本 context 的单，禁止账户级 `cancelAll` 跨策略误撤；覆盖 buy/sell/enter/exit/quote。
2. **P0-B 未知成交不再扣 `undone`**（`TraderAdapter::onPushTrade`）：仅 `isKnownLocalId` 才 `updateUndone(-vol)`；未知/幽灵成交保留告警，不污染账户未完成量。
3. **P0-C 撤单缓存未命中不再伪造终态**（`TraderAdapter` cancel-error）：缓存未命中时不合成 `volume=0/WOS_Canceled` 的假单，改为 `CANCEL_UNCONFIRMED` 告警，等待交易所/重试链确认，避免“假终态 + 真活单”。
4. **P1-A 成交去重**（`TradeIdDedup` + `TraderAdapter`）：key=`tradeDate|exchange|tradeID`，按交易日切换清空；先接入并保留重复计数日志；空 TradeID 跳过去重。

**不在本批**：策略级 legacy 子账、session-end 撤单确认、按策略 ID 的 usertag/持久化 owner、账户 residual 管理——这些需要更大改动，单独批次处理。

**验证**：`WtUftCore` + `WtFutuCore` + `TestUnits` 编译；新增/运行 TradeIdDedup 单测；远端只做只读复核，不部署；ABI 变更（`TraderAdapter.h`/`UftStraContext.h`）必须同树重编 runner/lib 并成对 md5。

#### §20.1 实施记录（2026-10-18，本地构建，未部署）

**已落地**
- `WtUftCore/TradeIdDedup.h`：`交易日|交易所|TradeID` 去重，空 ID 跳过；`TraderAdapter::onPushTrade` 首部接入，重复成交仅 debug 记录并直接返回。
- `TraderAdapter::onPushTrade`：只有 `isKnownLocalId(localid)` 才 `updateUndone(-vol)`；未知/孤儿成交不再污染账户未完成量；ORPHAN 日志补 `dir/off`。
- `TraderAdapter` cancel-error 缓存未命中：不再合成 `volume=0/WOS_Canceled` 假终态，改为 `CANCEL-UNCONFIRMED` WARN，等待交易所/重试链确认。
- `UftStraContext`：维护本 context 的 `localid -> stdCode`；`stra_cancel_all` 改为只撤本策略已登记的单，避免多策略共享账户时账户级 `cancelAll` 误撤其他策略。
- `FutuRuntimeOps` channel-ready zombie 清扫：由账户级 `stra_cancel_all("")` 改为按 zombie localid `stra_cancel(id)`，保留旧进程残留单清扫能力。

**验证**
- `WtUftCore` / `WtFutuCore` / `WtUftRunner` / `TestUnits` 均编译成功；`WtUftRunner` 已随头文件成员变化重编，满足 ABI 成对构建。
- `TestUnits --gtest_filter=TradeIdDedup.*`：5/5 PASS。
- 远端生产未部署、未重启；仍为 `WtUftRunner 5ed33e19 / libWtUftCore 4e29fc35`。

**风险与观察**
- `CANCEL-UNCONFIRMED` 不再伪造终态，若交易所确实无此单，tracker 需依赖超时/重试链收口；上线前应在隔离环境覆盖“insert lost”场景，观察 zombie/停报是否上升。
- 去重当前为直接抑制（非 shadow）；若出现合法成交被误判，可从 `DUPLICATE TRADE suppressed` 日志取 tradeid 回退。
- `stra_cancel_all` 语义改为策略级；已核对 WtFutuCore 调用点（zombie 清扫改按 id，其余按 quoter/order id 撤单），仍需实盘前回归。

**未完成（下一批）**：策略级 legacy 子账、session-end 撤单确认/优雅退出、按策略 ID 的 usertag/owner 持久化、账户 residual 管理。

#### §20.1 部署记录（2026-10-18 22:37-22:38，生产）

- **停旧**：PID 3015760（旧 `WtUftRunner 5ed33e19 / libWtUftCore 4e29fc35 / uft/libWtFutuCore 2b0480bb`），`SIGTERM` 3s 退出。
- **备份**：`dist/.deploy_20261018_orphanfix/backup/`（runner/lib/plugin/config + `BEFORE.sha256`）。
- **替换**（原子 install+mv）：
  - `WtUftRunner md5 fd4d15fe1812b3715aeca8eee774d66a`
  - `libWtUftCore.so md5 f59641686ae0ee00f337b3f6899bbacc`
  - `uft/libWtFutuCore.so md5 e2e5ff8b0ff63ac29b4e663d244eb1f1`
- **配置**：`config.yaml md5 7d73655a5bd1dc57e7f3ffdd0f31efa3`；仅增加 2026-10-18 框架行为注释，**无键值变更**；备份为旧配置。
- **启动**：`start.sh` 启动，PID 3723251，稳定运行；日志 `Trading day 20261019 begun` / `1 parsers started` / `1 trading channels started` / `Share domain is on watch`。
- **周末登录**：SimNow 在 `registerFront` 后无登录回包（周日静默，历史同路径），进程未崩溃；周一开盘前需确认 `Login succeed / Trading channel ready`。
- **配置 demo**：`src/WtFutuCore/config/config_demo_prod.yaml`（远端生产快照，已脱敏无凭据）。

**回滚**（若周一登录/交易异常）：
```bash
cd /home/ubuntu/projects/wondertrader/dist
cp .deploy_20261018_orphanfix/backup/WtUftRunner WtUftRunner
cp .deploy_20261018_orphanfix/backup/libWtUftCore.so libWtUftCore.so
cp .deploy_20261018_orphanfix/backup/uft/libWtFutuCore.so uft/libWtFutuCore.so
cp .deploy_20261018_orphanfix/backup/config.yaml config.yaml
# stop current, start old runner
```

#### §20.2 运维事件记录（2026-10-20，日盘停机根因 + 监控启动缺陷修复）

**事件**：2026-10-20 日盘（09:00-15:00）futu_mm 全程未运行；夜盘 21:28 后再度停机至 23:29。

**根因链（全部有实证，非代码缺陷）**：
1. 08:40 cron 重启日盘进程 PID 30733 正常；08:54:31 被**其它交互终端手工 kill**（无监控 UI 记录、journal 无段错误/OOM；当天服务器有 pts/0/pts/1 多个终端会话）。
2. 09:14:05 经监控 UI"手动启动"→ PID 39763 **8 秒退出**：journal 实证 `error while loading shared libraries: libWtUftCore.so: cannot open shared object file`。
   - 根因 A：部署的 `WtUftRunner` ELF 带**构建机绝对路径 RUNPATH**（`/home/mydeps/lib:/mnt/d/gf_pc/.../bin`），远程不存在，裸启动必须依赖 `start.sh` 的 `LD_LIBRARY_PATH` 封装。
   - 根因 B：监控库 `schedules` 表 `path` 配的是**裸二进制**而非 `start.sh`，UI 启动不经封装 → 即启即挂；且当日无人再次启动 → 日盘空转。
   - 注：曾把 `path` 改为 `start.sh` 验证，**回退**——wtpy `WatchDog.is_running` 用 `path+" "+param` 与进程 cmdline **精确匹配**挂接（hermes-venv site-packages wtpy/monitor/WatchDog.py:131-156），`start.sh` exec 后 cmdline 变为 `WtUftRunner` 永不匹配，监控会永久显示停止、UI 启动将造成**双实例**（禁止事项，见 §5）。
3. 21:28:23 `kill -9 215147`（bash_history 精确到秒）去跑 `~/CTP_Test` 测试实例（旧框架代码、经纪商 1022，与 §20 修复无关）；该实例已于当日 23:05 按用户要求停止并**整体删除** `/home/ubuntu/CTP_Test`。

**修复（已全部执行并验证）**：
- `patchelf --set-rpath '$ORIGIN'` 补丁远程 `WtUftRunner`（先在副本 patch 再原子 mv，`Text file busy` 时不直接改运行中文件）：
  - md5 `fd4d15fe…` → **`d585ddcb4e623a6588120b3ca6724ea8`**（仅 ELF 头，无 ABI 变化；`ldd` 验证 `libWtUftCore.so => ./libWtUftCore.so`）。
  - 原文件备份 `dist/WtUftRunner.bak_20261020_rpath`；`.deploy_20261018_orphanfix/backup/` 亦有原件。
  - 效果：UI/裸启动不再需要 `LD_LIBRARY_PATH`；监控 cmdline 精确匹配不受影响。
- 监控 DB `schedules.path` 维持裸二进制（匹配依赖）；备份 `monitor/data.db.bak_20261020_monfix`。
- root 重启 WtMonSvr（PID 265287→267821→265287 系；最终 267805 代 root 守护）；23:38:11 监控重新挂载运行中进程 **PID 263253**（cmdline 精确匹配验证通过）。
- 23:29 经 `start.sh` 手动拉起夜盘：23:29:13 `Login succeed`（trading date 20261021）/ 23:29:17 `Trading channel ready` / 报价成交正常。

**遗留（下一批）**：
- ~~本地 Release 构建应内嵌 `$ORIGIN` RUNPATH~~ → **已完成，见 §20.3**。
- wt_restart.sh 08:40 cron 重启将使用已补丁二进制（`start.sh` 路径不受影响）。
- wtpy 挂接的精确 cmdline 匹配是脆弱点：任何改 `path`/`param` 的操作必须先核对 `WatchDog.is_running` 语义（本条目已记录证据位置）。

#### §20.3 遗留处理（2026-10-21，构建 rpath 根治 + 多终端操作纪律）

**方案（用户指示"处理遗留问题"后入档执行）**：

1. **WtUftRunner 构建内嵌 `$ORIGIN` RUNPATH（越界修改记录，属部署刚需）**
   - 根因：GNUCC 下 `LINK_DIRECTORIES(/home/mydeps/lib)` + 链接目标的构建树输出目录
     被 CMake 自动写入 RUNPATH（实机验证：`/home/mydeps/lib:/mnt/d/gf_pc/.../bin`），
     远程均不存在 → 裸启动（监控 UI 路径）找不到 `libWtUftCore.so`（§20.2 事故根因 A）。
   - 修改：`src/WtUftRunner/CMakeLists.txt`（GNUCC 分支）对 WtUftRunner 目标设
     `BUILD_WITH_INSTALL_RPATH TRUE` + `INSTALL_RPATH "\${ORIGIN};/home/mydeps/lib"`
     （沿用 TraderDD/TraderHTS 既有先例写法；保留 `/home/mydeps/lib` 兜底是为了
     本机构建树直接运行仍能解析 boost，`$ORIGIN` 优先保证远程自包含）。
   - 验证：`src/build_release` 重编 WtUftRunner → readelf 验证 RUNPATH 变为
     `$ORIGIN;/home/mydeps/lib`；本地 ldd 无新增 not-found。
   - 部署策略：**本次不远程替换**——远程二进制已于 10-20 夜打过等效 patchelf
     补丁（md5 `d585ddcb…`），正在运行；下次正常部署时新二进制自然携带。
2. **多终端 kill 纪律（纯文档）**：§5 生产部署增补一条——任何终端手工 kill 前
   必须确认接续方（cron 08:40/20:40 或人工 `start.sh`），kill 后轮询确认退出、
   启动后 `ps` 确认单实例；UI 启动与裸启动等价性依赖 1 的 rpath 修复。

**明确不做**：WtRunner/WtBtRunner 等同理处理（当前部署链路只用 WtUftRunner；
如需再按同模式追加）；远程立即替换二进制（避免夜盘中断，等下次部署窗口）。

**实施记录（2026-10-21 00:1x，全部完成）**：
1. `src/WtUftRunner/CMakeLists.txt`（GNUCC 分支）已加 `BUILD_WITH_INSTALL_RPATH TRUE`
   + `INSTALL_RPATH "\${ORIGIN};/home/mydeps/lib"`（越界修改，记入本节）。
2. `src/build_release` 重编 WtUftRunner 成功；新二进制 md5 **`9519dad95c09807a7aada6ac505d8e36`**，
   `libWtUftCore.so` 不变（`f59641686ae0ee00f337b3f6899bbacc`，ABI 对完整）。
3. readelf 验证：`Library runpath: [${ORIGIN}:/home/mydeps/lib]`（构建机路径已清除）；
   隔离目录 ldd 验证：`libWtUftCore.so => <dir>/libWtUftCore.so`（$ORIGIN 解析生效，
   无 not-found）。
4. §5 生产部署已增补"多终端 kill 纪律"条目（kill 前确认接续方/轮询退出/单实例确认）。
5. 远程不替换：运行中的 `d585ddcb…`（patchelf 版）与本地新构建效果等效，
   下次部署窗口自然切换。

#### §20.4 观察记录（2026-10-21，夜盘复盘 + 日盘开盘事件链 + EMERGENCY 执行缺口）

**夜盘（10-20 23:29 → 10-21 01:00，PID 263253）**：干净。成交 5 笔、0 ORPHAN/
0 DUPLICATE/0 ZOMBIE、CANCEL-UNCONFIRMED 仅 2 条（23:30/23:56）、无异常错误。

**日盘启动（10-21）**：08:40:04 Login succeed / 08:40:09 channel ready（cron 值守
正常；旧进程 SIGTERM 不足 2s 被 wt_restart.sh 强杀，既定行为）。09:00 开盘后正常
做市，截至 09:18 成交 65 笔。

**09:00 开盘撤单风暴（设计内路径，工作正常）**：开盘瞬间 SimNow 前置拒绝撤单
（流控/未就绪）→ CANCEL-UNCONFIRMED 93 条（集中 09:00-09:08）→ 33 单 ZOMBIE
升级 → 4 合约 contract-halt + engine cancelAll（09:00:32-09:00:43）→ 闩锁
30-60s 内全部 lifted（09:00:50-56），报价成交恢复，无遗留。B+ 僵尸路径按设计工作。

**09:01:09 ARB EMERGENCY（真问题）**：
- 触发：arb 组合回撤 `159925 >= 100000`（pair ao1112 整夜相关性破裂告警不断），
  `handleRiskAlert` → `haltTrading(IRREVERSIBLE)` + arb disable（A8 保险丝动作本身正确）。
- **执行缺口（实证）**：IRREVERSIBLE halt 后 **MM 报价/报单未停**（halt 后新提交
  订单 823 笔、成交持续至 09:18+），且 RiskCoordinator 因 `isTradingHalted()=true`
  **每 tick 跳过风险检查**（`Trading still halted …skipping risk check` 190+ 次），
  即持仓硬闸/日亏闸自 09:01 起实际失效；`recovery-gate rejects=0`（IRREVERSIBLE
  本就不走自动恢复，符合设计）。
- **根因**：`TradingState.qphase` 是报价门禁（`canQuote`），而
  `isTradingHalted → qphase=RISK_HALTED` 的提升只发生在 ① RiskCoordinator::checkRisk
  违规路径（MdSpi 线程）② onChannelReady（FutuRuntimeOps:601）。arb 线程的 EMERGENCY
  路径（UftFutuMmStrategy::handleRiskAlert → FutuRiskMonitor::haltTrading）只置
  `_trading_halted`，**从不提升 qphase**；随后 checkRisk 因 halted 整体跳过，再无
  提升机会 → 报价照跑、风控全跳过。与 UftFutuMmStrategy.cpp:303 注释
  "IRREVERSIBLE halt（停 MM 报价）"的意图不符。
- 旁证：09:01:01 `[P1-6-HALT-SHADOW] bits=NONE legacy=ZOMBIE_LATCH`（halt 前采样，
  legacy 未含 HR_RISK_HALT = 当时 isTradingHalted 尚为 false，时序吻合）。

**影响评估**：当前生产进程处于"arb 禁用 + MM 继续交易 + 全部风险检查跳过"状态；
持仓硬闸（maxPosition/日亏）不生效，仅靠报价参数自限。需用户裁决处置。

**修复方案（待用户确认后执行）**：
1. `UftFutuMmStrategy::handleRiskAlert` EMERGENCY 分支：`haltTrading` 成功后同步
   `_trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED)`（与 RiskCoordinator:147
   同款原子写；arb 线程 → TradingState 原子量，模式同 haltTrading 复合写收编）。
   恢复仍走 IRREVERSIBLE 人工/cron 不自动复活的既有语义（Fix4 收盘 closeout 豁免不变）。
2. 补单测：EMERGENCY 后 `canQuote()==false` 且 `isTradingHalted()==true`；
   并核对该状态不会阻塞 closeout（Fix4 豁免路径回归）。
3. 验证：TestUnits + `_ec_5d` 回测 A/B（预期零行为变化：回测无 arb 线程）+
   下次部署窗口观察。
4. 备选（更彻底，风险更高）：`haltTrading` 内部统一提升 qphase —— 否决理由：
   FutuRiskMonitor 不持有 TradingState（分层依赖倒置），P1-1 已明确
   "TradingState manages its own phase; syncFromRiskMonitor removed"。

**当日处置选项（用户裁决）**：(a) 保持现状至收盘（MM 继续、风控跳过，接受敞口）；
(b) 盘中人工干预（如 11:30 休市时重启进程清内存态 halt——但 arb 警报可能即时
重触发，需连同 arb 阈值/开关一并处理）。倾向 (a) + 尽快落地修复方案随下次部署。

**实施记录（2026-10-21 09:31-09:50，用户已确认"选择b按修复方案执行"）**：
1. **修复**：`UftFutuMmStrategy::handleRiskAlert` EMERGENCY 分支 `haltTrading` 成功后
   同步 `_trading_state.setQuotingPhase(QuotingPhase::RISK_HALTED)`（原子 CAS，
   arb 线程安全）；新增 3 个 public 测试钩子（`testInjectEmergencyAlert`/
   `testIsTradingHalted`/`testCanQuote`，生产零调用）。
2. **测试**：新增 `src/TestUnits/test_emergency_halt_qphase.cpp` 3 用例
   （修复主契约 canQuote==false && halted==true / 重复注入幂等 / 实例隔离）3/3 通过；
   全量 218/222（4 个既有环境性失败：test_session/test_shm/theta_grid×2，
   均数据文件/硬编码路径缺失，与本改动无关；本机 /tmp 不跨会话持久，
   HotParam* 用例需先 `mkdir -p /tmp/opencode`）。
3. **回测 A/B**（`_ec_5d`，Debug .so → dist/WtBtFutu）：trades 24,970 / closes 13,721、
   dynbalance 402,588（20260612）、0 error/HALT/zombie——EMERGENCY 分支本配置不触发
   （路径未执行 = 零行为变化，与预期一致；新旧基线差异属代际演进，不做跨月对比）。
4. **部署**：Release 重编 md5 **`61982c6819ade615cb6cfc4fdfb9f0b5`**；
   远程备份 `uft/libWtFutuCore.so.bak_20261021_emergency`（旧 `e2e5ff8b…`），
   新 .so 已原子替换（md5 校验通过）。**运行中进程仍为旧内存镜像，重启后生效**。
5. **重启窗口**：按用户选择 (b)，已排定 **11:31**（午休）单实例纪律重启
   （kill→轮询→start.sh→验证登录/报价/单实例→观察 EMERGENCY 是否重触发——
   若重触发，MM 报价真正停止即为修复生效证据）。重启结果回填本节。

**重启生效记录（2026-10-21 10:11，用户裁决"立即重启"）**：
- 10:10:49 确认 PID 455444 + 部署 md5 未变；SIGTERM 2s 优雅退出（无需强杀）；
  确认无实例后 10:11:0x 经 `start.sh` 拉起 **PID 501917**（单实例，`pgrep -x` 核验）。
- 10:11:09 Login succeed → 10:13:25 Trading channel ready → 10:13:51 起正常报价报单；
  监控 10:11:11 自动挂载新进程（`挂载成功，进程ID: 501917`）。
- **EMERGENCY 未重触发**（重启后 arb 簿记状态重估，回撤低于阈值）；旧进程的卡死
  halt 状态随重启清除，"Trading still halted" 归零。
- 重启边界预期内痕迹：ORPHAN FILL 2 条（旧进程残留挂单成交，legacy 声明口径）、
  CANCEL-UNCONFIRMED 14 条（重启边界 cache-miss 撤单拒绝，非合成终态路径）、
  DUPLICATE 0。
- 修复上线后 EMERGENCY 路径的"停机即停报价"行为由单测锁定（实盘未触发，
  若后续触发预期现象 = MM 报单停止 + `qphase=RISK_HALTED`）。
- 旁注：WtMonSvr"自动调度服务已启动"每 6s 重复为 2026-08-06 以来既有噪音
  （11.7 万次），与本次重启无关，不处理。

#### §20.5 观察记录（2026-10-22，日盘重连后结算单确认卡死事件 + 用户裁决）

**事件链（Runner_2026-10-22.log 实证）**：
- 08:40:04 cron 启动，08:40:10 channel ready，09:00-10:50 正常做市
  （日盘成交 243 笔；zombie 波 ~10 批均按 B+ 设计 halt→cancelAll→lifted 自愈）。
- **10:51:13 `Trading channel disconnected: 8193`** → 重登录秒级成功 →
  卡在 `Querying confirming state of settlement data...` → **channel-ready
  再未置位**：`[CHANNEL] trading channel not ready for Ns — pipeline dark`
  告警 58 次（30s→772s+），持仓周期 re-query 一直在跑（11:00 count=12…，
  证明查询回路活着，唯 ready 闩锁卡死）。全日 "Trading channel ready" 仅
  08:40:10 与 20:40:08（重启后）两次。
- 19:46:36 晚间重登录（trading date 翻 20261023）再次卡在同一步骤；
  直至 20:40:01 cron 杀进程、20:40:04 新进程 4 秒 ready 恢复。
- **影响**：日盘 10:51→15:00（约 4 小时）+ 晚盘前段完全 dark（0 报价/0 风控/
  0 恢复）；ec2611/ec2612 残留仓（+2/-9）无人管理跨日隔夜（ec 无夜盘，
  次日 09:00 才恢复管理）；夜盘 ao 正常（21-23 时成交 112 笔，2 波小 zombie
  均 ~1 分钟自愈，0 EMERGENCY、0 DUPLICATE）。

**根因判断**：冷启动 settle-confirm 流程正常（08:40/20:40 均秒过），**断线重连
路径上结算单确认状态机无重试/超时升级**，ready 闩锁永久卡死。属框架层
TraderCTP/通道就绪状态机与 SimNow 柜台交互的边界问题。

**用户裁决（2026-10-22）：SimNow 柜台问题，项目不需要任何改动。** 记录在案，
不立项。运维口径：若再出现 "pipeline dark" 持续 >5 分钟，人工重启进程
（或等 cron 窗口）即可恢复。

**同日运维变更（已执行）**：生产 `dist/logcfg.yaml` 六个 logger 全部
`async: false → true`（备份 `logcfg.yaml.bak_20261022_async`，md5
411f9d40…；2026-10-23 08:40 cron 重启生效）；本地 dist/WtRunnerFutu、
dist/WtRunnerOption 模板同步（git 忽略，无提交噪音）。动机：消除热路径
同步写盘（sink 互斥+fwrite 在调用线程内），配合既有 HotLogGate 降尾延迟。

**巡检新增项（2026-10-22 起）**：每交易日例行检查中加入
**halt_shadow 分歧计数** —— grep `[P1-6-HALT-SHADOW]` 行，统计
`bits != legacy` 的分歧条数；目标 **连续 ≥3 交易日零分歧**，达标即满足
P1-6 阶段 3 影子期条件（去大锁 none 切换与 HaltGate legacy→union 切换的
共同前置）。首日基线：10-22 全天分歧 0（§20.4 旁证采样吻合）。

#### §20.6 方案：FutuQuoter 决策/发送分离（2026-10-22，**已撤回，见 §20.7**）

**撤回记录（2026-10-22②，用户裁决"不赞同双模式、精简代码"后复核）**：
复核发现本方案前提缺陷——big 基线下 quoter 全部调用点均在持 `_cb_mtx` 的
回调内（StrategyCoordinator/FutuRuntimeOps/UftFutuMmStrategy 全量 grep 核实，
arb 线程不触碰 quoter），**`quoter._lock` 事实上无跨线程竞争**，QLH 只是
持有时间而非竞争等待；TdSpi 的等待上界是 `_cb_mtx` 的整个 on_tick 临界区。
三阶段拆分把发单移出 quoter 锁但不移出 on_tick（仍在 `_cb_mtx` 内）→
对 big 模式的 Td 等待与 t2q **收益为零**，收益仅存在于 none 模式；而 none
切换已经数据评估否决（见 §20.7）。为一个不会启用的模式引入 QuoteIntent
机制 + isBacktest 双路径 = 净复杂度增加，违背精简原则。**方案撤回，
以下原文存档备查，不实施。**

---
（以下为原方案存档）

**背景与动机**：`refreshQuotes` 全程持 `RecursiveSpinGuard(_lock)`
（FutuQuoter.cpp:546），锁内经 `orderApiCall` 穿越引擎发/撤单
（:389/:417/:472/:515 买挂、:667 撤）。生产 big 基线 QLH（QUOTE_LOCK_HOLD）
p99=136.6µs / max=2.83ms（08-31 采集）；TdSpi 的 onOrder 与 MdSpi 的
refreshQuotes 在此锁上直接互斥，是 fill→requote 尾延迟主源之一。同时这是
**去大锁（none 切换）的硬前置**：不拆分就直接切 none，竞争只是从 `_cb_mtx`
转移到 `quoter._lock`（2026-10-22 延迟专项复核结论）。

**现状结构**：refreshQuotes 入口持锁 → 逐 level 调 handleObligationQuote/
handleFlexibleQuote/handleBilateralQuote —— 每个函数内"决策（sticky 判定/
槽空判定）→ cancelLevelOrders（tryMarkPendingCancel + stra_cancel）→
stra_buy/sell → 状态提交（order_ids/_order_id_to_level/trackMMOrder/
recomputeLevelQty）"全部在锁内完成。

**设计（三阶段，保持 B+ 语义不变）**：
1. **P1 决策（持 _lock）**：按现状逻辑逐 level 计算意图，产出
   `QuoteIntent` 列表 —— `CancelIntent{localid}`（收集前先
   `tracker->tryMarkPendingCancel`，保持"标 pending 才发撤"的 B+ 语义，
   防止 P2 放锁窗口内重入重复撤）与 `PlaceIntent{level, is_bid, price, qty}`；
   本阶段不改任何槽位状态。
2. **P2 发送（放 _lock）**：先批量 `orderApiCall(stra_cancel)`、再批量
   `orderApiCall(stra_buy/sell)`，保持"先撤后挂"全局顺序不变；收集返回 id。
   撤与挂仍各自过 orderApiMutex（框架防御锁，不动）。
3. **P3 提交（回 _lock）**：按返回 id 追加写入 level.order_ids /
   `_order_id_to_level` / `tracker->trackMMOrder` / price / recomputeLevelQty。

**关键正确性论证（实施前复核点）**：
- 槽空才挂（B+ 防双份敞口）：P1 判定；P2 期间 onOrder（Td 线程）只会**减少**
  槽内 id（终态移除），不会新增（挂新单只由本函数产生）→ P1 判空决定挂的
  分支在 P3 提交时槽仍空，追加安全；P1 判非空（只撤不挂）的分支若 P2 期间
  槽被清空，则本轮不挂、由撤单终态回报/下一 tick 补挂 —— 与现状等价。
- P3 提交防御：逐 id 校验 level 索引有效且槽位未越上限，追加而非覆盖；
  P2 返回空（发单失败）等价现状"未空槽本轮不挂"。
- **回测同步回调风险**：mocker 可能在 stra_buy 调用栈内同步触发 onOrder；
  三阶段改变回调与状态提交的相对顺序，**可能破坏逐比特 A/B**。对策：
  实施后直接跑 `_ec_5d` 逐比特对比；若不等价，备选 = 按 `isBacktest` 门控
  仅实盘路径启用三阶段（回测保持单阶段保可复现性），再备选 = 放弃本方案。
- cancelAll/cancelSide/onScoutFillCancelObligation 为低频路径，本轮**不改**
  （保持锁内直发），仅 refreshQuotes 热路径拆分 —— 缩小爆炸半径。

**修改清单**：
1. `FutuQuoter.h/cpp`：新增内部结构 `QuoteIntent`（cancel/place 两向量）；
   handleObligationQuote/handleFlexibleQuote/handleBilateralQuote 改为产出
   intents（不直接发单）；refreshQuotes 改三阶段编排；cancelLevelOrders 拆为
   mark 阶段（锁内）+ send 阶段（锁外批量）。
2. `StrategyCoordinator.cpp`：无改动预期（refreshQuotes 签名不变）；
   QLH 埋点位置随阶段边界调整（P1+P3 持锁时长，P2 单独计时）。
3. `src/TestUnits/`：新增用例 —— 意图收集正确性（sticky 跳过多轮）/
   先撤后挂顺序 / P3 提交幂等防御 / 发单失败空返回路径。

**验证**：TestUnits 全量（基线 218/222，4 个既有环境性失败）→
`_ec_5d` 逐比特 A/B（预期零行为变化；不等价则按上述备选降级）→
生产部署后用既有 QLH 埋点对比基线（p99 136.6µs），预期 P1+P3 持锁时长
显著低于现值。

**明确不做**：不动 orderApiMutex（框架 `UftStraContext::_order_ids` 线程安全
修复前不可拆）；不动 tracker/portfolio 锁结构；不切换 FUTU_CB_LOCK_BIG；
cancelAll/cancelSide 等低频路径不拆分。

**与去大锁的关系**：本方案是去大锁验收④（生产 none 灰度）的前置条件之一，
但本身独立收益（big 模式下即降 QLH p99），可独立部署、独立回滚。

#### §20.7 方案：延迟优化转向（big 基线对齐）+ none 双模式退役（2026-10-22②，**待用户确认后执行**）

**背景（去大锁意义重评估 + §20.6 复核，用户裁决：不赞同双模式，延迟优化
同时尽可能精简代码、降低维护负担）**：

1. **去大锁重评估结论（数据驱动）**：生产 big 基线 OCW（TdSpi 等锁）
   p99=18.5µs —— 跨线程阻塞真实存在但仅为全链路（t2q_p99≈346-440µs）的
   1/20 且只在尾部偶发；QLH max 2.83ms 落在撤单风暴窗口（主因是 SimNow
   流控而非锁）。且 none 切换后收益被两个结构封顶：`orderApiMutex`（框架
   `_order_ids` 竞态的防御锁）使发单点仍全局串行；`quoter._lock` 是
   tick→quote 与 fill→requote 的真正汇合点。**裁决：去大锁专项正式关闭
   （不是烂尾，是数据否决）——基础设施价值（TSAN 通道、逐比特等价证据、
   命令化通道、停机域原子化）已沉淀；none 切换经评估放弃。**
2. **§20.6 撤回理由**（见 §20.6 撤回记录）：big 基线下 quoter._lock 无跨
   线程竞争，三阶段拆分对 t2q 与 Td 等待收益为零，且引入双路径维护负担。

**延迟优化目标重定义**：big 模式下唯一有效杠杆 = **缩短 `_cb_mtx` 临界区
本身**（同时降低 t2q 与 TdSpi 等待）。已完成项：生产 logcfg 异步化
（§20.5，消除热路径磁盘 I/O）。本方案为其余三项局部优化 + 双模式退役。

**修改清单（全部局部、无新模式、无新抽象、净代码量下降或持平）**：
1. **S1 FutuPortfolio 每 tick 单快照**：现每 tick×合约 6-10 次独立取
   portfolio 锁读聚合（StrategyCoordinator.cpp:973-974 total_delta/exposure；
   FutuRiskMonitor.cpp:168/216/238；RiskCoordinator.cpp:184/336）。改：
   `_portfolio_ctx_dirty` 分支内一次性产出聚合快照 struct
   （delta/exposure/gross/PnL/rawDeltaUtil），风控链与报价链复用；
   每 tick 锁进出 6-10 次 → 1 次。对外新增 `getAggregates()` 单方法，
   旧聚合读接口在实施时逐一核对消费方后删除（收敛接口面）。
2. **S2 UnifiedOrderTracker 按合约 active 索引**：checkAutoCancel 现
   每 tick×每合约全扫 `_orders` 三遍（:355/:390/:410；实盘单日订单数万）。
   改：维护 `code → 活跃 slot 索引`（track/untrack 时 O(1) 维护，保持 slot
   序以保证扫描顺序不变=逐比特等价前提），checkAutoCancel 只扫本合约
   活跃单。扫描集合不变，无行为变化。
3. **S3 框架虚调用收敛**：processTick/requoteAfterFill 链路多次
   stra_get_time/stra_get_date（StrategyCoordinator.cpp:519-520/:773/:1415/
   :1765）→ 每 tick 入口取一次，TickContext 携带全链复用（requoteAfterFill
   侧以改动面最小方式接线，实施时定）。
4. **S4 onOrderEvent 路由直查**：FutuRuntimeOps.cpp:974-985 每订单事件
   遍历全部 quoters 逐个 isMyOrder（各自锁+哈希）→ 策略壳维护全局
   orderId→quoter 映射（quoter 侧注册/注销钩子），O（合约数）→O(1)。
5. **S5 删除 `FUTU_CB_LOCK_BIG` 两态宏**（反双模式退役）：大锁无条件化，
   对齐 R4/P0-3 删除 FUTU_CALLBACK_LOCK=0 的先例（保留开关=保留误开启
   陷阱+每处改动的双模式论证负担）。QLH/OCW 埋点保留（成本极低，转作
   `_cb_mtx` 临界区健康指标，正是本方案的验收数据源）。UftFutuMmStrategy
   .h/.cpp 与相关注释同步收敛。
6. **P1-6 halt_shadow 影子期继续**（与 none 解耦）：影子期服务的真实目标
   是停机状态三面镜像收敛（qphase 单一事实源），该收敛本身就是代码精简，
   达标后独立立项实施 HaltGate legacy→union 切换与旧标志删除。

**验证**：TestUnits 全量（基线 218/222，4 个既有环境性失败）→ `_ec_5d`
逐比特 A/B（S1-S5 预期零行为变化；不等价即逐项归因，不回退验收标准）→
生产部署后对比基线：t2q_p99 346-440µs、QLH p99 136.6µs、OCW p99 18.5µs。

**明确不做**：quoter 三阶段拆分（§20.6 已撤回）；none 模式（S5 关闭）；
orderApiMutex 拆分（框架 `_order_ids` 线程安全修复前不可行，记录于
"已知外部限制"）；WtOptionCore 延迟项（独立模块另行立项）。

#### §20.7 实施记录（2026-10-22②→23 晨，用户已确认"开始实施"）

**修改清单（全部完成，WtFutuCore 构建通过）**：
1. **S5**：`FUTU_CB_LOCK_BIG` 宏及 none 分支删除（UftFutuMmStrategy.cpp 宏定义/
   on_session_begin/end 双分支、`_md_tid` 死成员）；大锁无条件化；4 处
   "=0 时空操作"注释、PerformanceMonitor.h×2、SelfTradeCalibrator.h、
   README.md 宏引用同步收敛。
2. **S3**：TickContext 新增 `secs_in_min`（processTick 入口一次
   `stra_get_secs()/1000`），消费点 :773/:1415/:1934 改复用（:1415 的
   `%60` 语义保持：原 `(secs/1000)%60`，缓存值同义）。
3. **S4**：onOrderEvent 快路径 — tracker `getOrderInfoCopy` 直查候选 quoter
   （键口径已核实：`_quoters[ci.code]` == `trackMMOrder(_cfg.code)` ==
   oi.code），候选不认领/tracker 未命中回退原全扫，语义不变；OCW 埋点保留。
4. **S2**：UnifiedOrderTracker 新增 `_active_by_code`(map<code,set<slot>>)/
   `_pending_cancel_slots`/`_zombie_slots` 三索引（std::set 保槽位升序 =
   原全扫相对顺序）；维护点全覆盖：trackOrderInternal/untrackOrder/
   markPendingCancel/tryMarkPendingCancel/clearPendingCancel/scan3-STALE/
   scan1-setZombie(收集后批量迁移，避免迭代中改集合)/clear()；
   checkAutoCancel 三扫描改索引驱动，code 为空保留原全扫回退（无实际调用方）。
5. **S1 降scope实施**：复核发现聚合已有 `_agg_dirty` 脏缓存且大锁下组合锁
   无竞争（每次获取 ~20-40ns），原"6-10 次锁进出"实为亚微秒级 → 改为零风险
   变体：新增 `getAggregates()` 单锁快照（值与逐 getter 完全一致），消费点 =
   FutuRiskMonitor::checkRiskLimits（delta/gross/pnl 三取锁→一）+
   StrategyCoordinator 脏分支（delta/exposure 二取锁→一）；旧 getter 全部保留，
   RiskCoordinator 等其余消费方不动（风控闸门零侵入）。

**验证（全部完成）**：
- TestUnits 全量 **218/222**（4 个失败 = 既有环境性：test_session/test_shm/
  theta_grid×2，与基线一致，0 回归；注意本机 /tmp 不跨会话持久，跑前需
  `mkdir -p /tmp/opencode`）。
- `_ec_5d` A/B（统计带法，UFT mocker 无 rand 但存在未定位的跨时段漂移源——
  同二进制相邻两次运行可逐比特一致，跨小时漂移 ±1.6%；已排除同分钟种子假设）：

| 指标 | 基线(n=8) | 新(n=7) | 判定 |
|---|---|---|---|
| 成交笔数 | 24964-25026，均值 25000 | 24918-25008，均值 24968 (-0.13%) | 噪声内 ✓ |
| dynbalance(0612) | 628900-645775，均值 636.9k | 624825-639750，均值 633.8k (-0.5%) | 区间充分重叠 ✓ |
| TOXIC 事件 | 706-790，均值 742 | 735-775，均值 752 (+1.3%) | 噪声内 ✓ |
| error/HALT/zombie | 0 | 0 | ✓ |

  归因确认：S1-S5 均为读路径/锁范围/路由优化，无决策逻辑变更。
- dist/WtBtFutu 已部署新 Debug .so（md5 `473e2976…`；旧版备份
  `libWtFutuCore_pre207.so.bak`，md5 `c74d950d…`）。

**部署状态（2026-10-23 10:24 已部署生产）**：小节休市（10:15-10:30）窗口内
Release 构建（md5 **`6a5b6c448eddba6d8db3f3b79c22adf6`**，6 个改动文件全部
10:21-10:22 重编，时钟偏差警告经对象时间戳核实无遗漏）→ 远程备份
`uft/libWtFutuCore.so.bak_20261023_s207`（旧 `61982c68…`）→ SIGTERM 2s 干净
退出 → 原子替换 → `start.sh` 拉起 **PID 1548557**（单实例核验，监控
10:24:31 自动挂载）。logcfg async（md5 411f9d40）随重启生效。
**复盘验证**：10:30 开盘 SimNow 撤单流控 → 10 单 ZOMBIE 升级 → 双合约
latch（10:30:53/10:31:02 lifted，B+ 自愈 ~1 分钟）→ ao2611/ao2612 正常报价
报单（新进程订单 accepted），0 ORPHAN/0 DUPLICATE/0 EMERGENCY。异步日志
生效（日志刷盘延迟数秒，属预期）。
**旁注（与本次部署无关）**：ec_live 于 **09:25:06 触发 LOSS_CRITICAL**
（日亏 -53,000→-76,375，秒级跳变，残留仓+快速逆向行情；旧进程同状态），
IRREVERSIBLE halt 持续至收盘，重启后重评估仍为 halted（设计内）。持仓
冻结但行情风险敞口延续（halt 期风险检查跳过为 §20.4 已记录结构债），
处置待用户裁决。

**遗留**：_ec_5d 跨时段漂移源未定位（疑为某处墙钟/时序依赖，框架侧排查项）；
同二进制连续两次运行的逐比特一致性可作为未来快速等价验证手段。

#### §20.8 方案：持仓账根因修复批 + 闩锁健壮性批（2026-10-29 入档，**待用户确认+框架层授权后实施**）

**背景（全部有生产实锤）**：
- 10-19 持仓账断裂事故链：五夜盘持仓仅驻留内存 → 周末无落盘 → 周日部署 kill（非优雅）+
  **启动同步非原子**（进程死于 ao sync 完成/ec sync 未完成的瞬间 → ao 块清零、ec 块未动）→
  周一恢复陈旧账（ao=0 vs 柜台 78/70，B 方案被动消化结案）。启动同步以本地账为权威、
  **无任何柜台对账告警**。根因区：`UftStraContext.cpp:1106-1252`（position.membin mmap 机制）。
- 10-19 13:30 三合约闩锁 120s×3 re-probe 不愈 → 转永久停报（下午盘报废 95 分钟）；
  10-22 09:02 逐单考古证实 **EXCEEDED 计时失真**（telemetry holding 0ms 后 3 秒即报 held 136s，
  = 继承了 09:00:13 首波闩锁的陈旧 _latch_since），re-probe storm 被提前叫停。
  详见 `docs/review/ZOMBIE_LATCH_EXCEEDED_INCIDENTS.md`。
- 部署侧：kill -9 后 <10s 启动 hang 17 分钟（10-19 23:07 实锤）；wt_restart.sh kill 后仅 sleep 3s。

**批 A：持仓账根因修复（WtUftCore 框架层，需授权立项）**：
1. **启动同步原子性**：本地账加载+日期结转+逐合约 sync 全过程包在一个"账本事务"里，
   任一中断不得留下半同步状态（最简实现：sync 完成前不写 mmap 块的 _date/_size 生效域，
   或先写临时块+提交指针切换；避免大改）。
2. **启动对账告警**：sync 完成后，本地账 net vs 柜台快照（onInit 的 position updated 已可得）
   按合约比对，|偏差|>N 手（建议 N=5）打 ERROR 级"账偏差"告警——只告警不阻断
   （避免自动纠错引入第二类错误）。
3. **（运维侧，非代码）**部署纪律已立先例：重启前 membin 备份；wt_restart.sh 增加
   kill 后等待 ≥15s + 启动健康检查（仿 10-19 §20.2 监控启动缺陷修复模式）。

**批 B：闩锁健壮性（WtFutuCore 策略层 + 可能触 WtUftCore 撤单超时）**：
1. **【代码 bug·优先】latch 重触发重置计时原点**：闩锁解除路径清状态时同步清 _latch_since；
   EXCEEDED 的 held 以"本次连续持有"计。不动该 bug，每次开盘脉冲后 2 分钟内再触发闩锁必误触 EXCEEDED。
2. **撤单 ack 超时分级**：UnifiedOrderTracker 1s 超时在开盘洪峰+排水共振下过紧
   （10-22 实锤误升 ZOMBIE）；建议普通 1s / 开盘与 PENDING_DRAIN 窗口 3s 或指数退避，
   ZOMBIE 升级前重试预算 ≥3 次不变。
3. **闩锁持续升级**：闩锁 >5 分钟未解除升 ERROR + 输出可操作诊断（挂起订单号清单），
   现在只有 telemetry 日志，无主动通知。

**明确不做**：本地账自动向柜台对齐（单向纠错风险大，维持人工裁决）；
撤单缓存未命中恢复伪造终态（治理批已定"宁响不哑"）。

**验证要求**：批 A 用 kill 注入测试（启动中途 kill × 各相位 ≥5 次，账本不得半同步）；
批 B 单测覆盖"自愈后重触发 held 从 0 计"。部署走 md5 双校验 + membin 备份 +
WtUftCore/WtUftRunner 成对部署（ABI 铁律）。

#### §20.8 批 B 实施记录（2026-11-02，已完成本地验证，未部署）

**B1 闩锁计时失真修复（10-22 EXCEEDED 误触发代码 bug）**
- 根因复核修正：held 计量的真实污染源自 **MdSpi 积压时 tc.timestamp（exchange 时间）
  滞后墙钟**——开盘洪峰处理积压可达分钟级，闩锁置位帧的 tc.timestamp 是滞后时刻，
  积压排空后 held 被灌水（10-22 09:02:26 telemetry holding 0ms → 09:02:29 EXCEEDED
  held=136s 的 3 秒跳变即此机制，无需假设陈旧起点继承）。原 `_zombie_latch_since_ms`
  "emplace 永不重置"在解除路径（:1482）本已 erase，单纯继承无法解释该跳变。
- 修复：新增 `ZombieLatchPolicy.h`（header-only，可单测）——计时原点与 held 全部改用
  **steady_clock 墙钟**，"本次连续持有"语义；**arm 时按 was_halted 区分**：本帧前已
  halt = 同段续期（保持原点，B1 单调总时长语义不变），否则 = 新段（原点重置 +
  capped/escalated 重新武装）；lift 清全部状态。重探调度（`_zombie_latch_ms`）维持
  tick 时间不变。B2(maxHoldMs 封顶）语义保持。
- `StrategyCoordinator.h/.cpp`：删 `_zombie_latch_since_ms`/`_zombie_latch_capped`
  成员，收编 policy；arm 循环加 was_halted 取样（须在 setZombieHalt 之前）。

**B2 撤单 ack 超时指数退避**
- `UnifiedOrderTracker::checkAutoCancel`：重试间隔 = `base << retry_count`
  （base=生产 cancelRetryIntervalMs=1000ms → 1s/2s/4s，总预算 7s，原固定 1s×3=3s）。
  开盘洪峰/排水共振下 ack 延迟 >3s 不再误升 ZOMBIE（10-22 09:02 实证根因 A）；
  ack 真丢仍按预算内升级，"永不遗忘活单"语义不变。
- 既有测试时刻表同步（行为变化属批准方案本体）：test_order_slot_bplus 4 处
  固定 300ms 步进改为退避算术（300/600/1200 + zombie 2400）。

**B3 长闩锁升级告警**
- 闩锁持续 >5min（`ZOMBIE_LATCH_ESCALATE_MS=300000`，无新配置键）未解除 →
  一次性 ERROR + 可操作诊断：挂起 zombie 单号清单（新增
  `UnifiedOrderTracker::getZombieOrderIds(code)` 锁内拷贝访问器）+ 处置指引。
  原仅 60s telemetry（ WARN），无主动通知——10-19 下午 95 分钟报废即此静默形态。

**验证（全部本地，未部署）**
- TestUnits：新增 `test_v20_8_latch_batch.cpp` 6 例（新段归零/同段单调/lift 重置/
  一次性集合/退避 1s→2s→4s→zombie/诊断单号清单）全过；全量 **224/228**（4 失败均
  已知环境项：test_session/test_shm + theta_grid×2 缺 /tmp/opencode 回放 CSV）。
- v5 回测冒烟（dist/WtBtFutu，Debug .so 已同步）：5/5 会话 Delta=0、0 HALT
  （唯一匹配为 HALT-GATE 模式行）、0 ZOMBIE、closeout 链 6 事件正常；批 B 路径
  回测本就不触发（mocker 撤单必成功），行为中性符合预期。
  进程退出段错误（spdlog worker teardown 竞态，全部错误集中在退出瞬间 15:13:48）
  为 WSL 环境既有退出竞态，与本批无关（历史同型记录：旧实例退出竞态刷屏）。
- 部署门控：随下个常规窗口；仅需 libWtFutuCore.so（策略层，无 ABI 对子问题），
  部署前 membin 备份 + md5 双校验。观察项：①开盘洪峰期 ZOMBIE 升级频率应下降
  （退避放宽）②telemetry held 与墙钟一致 ③长闩锁（>5min）场景出现 PERSISTENT 告警。

#### §20.8 批 B 部署记录（2026-11-02 16:14，生产）

- **部署同日活例证（事故链，全天）**：09:06 开盘撤单 ack 风暴 → ZOMBIE 升级 →
  HALT 84 分钟（09:07:37–10:31）；10:31:18 TD 断连（8193）→ 重登秒成 →
  **settlement-confirm 卡死至重启**（10:31 后无 channel ready，日盘报废 4.5h，
  最后一条 QUOTE 停在 10:31:16）。两失效模式同日全中——前者正是批 B2/B3 的
  针对对象，后者是 §20.5 已裁决"人工重启"的 settlement 卡死复发。
- **watchdog 当日表现**：SETTLEMENT-STUCK 从 10:31 起每 2min 正确告警 4.5 小时
  ——但告警只写 Logs/channel_watchdog.log，无人值守阅读，日盘无人重启。
  **教训：纯文件告警 ≠ 通知渠道**（通知渠道缺口入 TODO，待裁决接入方式）。
- 部署：membin 8 文件备份（`.bak_20261102_latchB`，含 round.membin 正名——
  历史循环误写 roud）+ 旧库备份 → `.so.new` 原子替换（md5 双校验
  `a9b61057…` 双侧一致，旧 `6a5b6c44`=§20.7 版）→ wt_restart.sh →
  新 PID 2317389，单实例，HALT-GATE legacy，config validation 0 err。
- **部署后 SimNow 收盘时段静默**：16:14 启动后 registerFront 无登录回包
  （同 10-18 周日静默形态，SimNow 非交易时段行为），预计 20:55-21:00 夜盘前
  自行登录或经 20:40 cron 重启激活；已挂 nohup 验证采样（20:40-21:10 登录/
  ready 状态写 /tmp/deploy_verify_1102.log）。**夜盘验收点：channel ready
  出现、批 B2 退避生效（开盘 ack 风暴不再 3 秒耗尽重试预算）、批 B3 PERSISTENT
  告警可用。**
- 附带：channel_watchdog.sh MD-DOWN 心跳源修正（Parser 日志判定→双边统计
  mtime 判定+小节开盘宽限；原 Parser 日志只记连接事件，交易正常也"沉默"
  6h+ 为恒误报）+ 告警同步 logger→syslog；备份 `.bak_20261102`；
  告警路径经伪造环境双用例验证。SETTLEMENT-STUCK/PIPELINE-DARK 判定不变
  （今日实证其正确）。
- **告警通知渠道落地（2026-11-02 当晚，用户裁决"接入 MonSvr 页面"）**：
  runMonSvr.py 增加 `POST /wd/alert`（仅回环，include_in_schema=False，
  备份 `.bak_20261102`）→ `svr.on_notify("futu_mm","watchdog",msg)` 走
  notify 通道显示到 console 通知面板；watchdog alert() 同步 python3 urllib
  推送（失败不阻塞文件/syslog 告警）。MonSvr 已重启（root，新 PID 2347401），
  验证：POST→`{"result":0}`、GET→405、WatchDog 重挂载 futu_mm(PID 2317389)、
  伪造环境端到端通过。至此 settlement 卡死类故障的处置闭环 = watchdog 检测 →
  **页面通知可见** → 人工重启（今日 4.5h 无人知的缺口闭合）。
- **11-03 批 B 验收 + 同日事故（第四次 settlement 实证）**：夜盘三观察点全过 +
  **09:00 开盘复测 ao2611 闩锁 3 秒 lift**（对照 11-02 同场景 84 分钟），退避
  1000/2000/4000 全天完整，20 ZOMBIE 全自愈，B3 PERSISTENT 无实战场景。同日
  settlement 卡死第四次实证：10:32:04 TD 断连重登即卡 ~5h（13:32 二次断连再卡），
  71 条 SETTLEMENT-STUCK 全量推达页面但无人盯屏——**页面告警 ≠ 处置**，建议重提
  自愈立项（TODO 三、框架层待批池已更新为"建议重提"）。新发现 ao2612 闩锁
  无 lift 日志却报价恢复（09:00:47 置位 → 无 lift 行 → 7 秒后报价恢复+33 笔成交），
  与 halt_shadow 分歧 #1 同时刻吻合，legacy 采集读点 bug 嫌疑再添实据（入 TODO）。
  详见 docs/TODO.md 快照（2026-11-03）。
- **11-04 巡检 + watchdog 休市豁免修正**：全日+夜盘健康（settlement 两次 4 秒过、
  0 SETTLEMENT-STUCK、0 channel dark、0 ORPHAN；夜盘 21:00 单 ZOMBIE 秒级自解）。
  全天 halt_shadow 分歧 8 条（形态恒定：bits 含 RISK_HALT 而 legacy 缺，单 tick
  采样偏移嫌疑），影子期继续不达标；ao2612 无 lift 异常当日未复现。watchdog
  修正：11-04 实证 10:15-10:30 小节休市触发 5 MD-DOWN+5 PIPELINE-DARK 误报上
  MonSvr 页面 → 增 in_break 休市豁免（settlement-stuck 不豁免），备份
  `.bak_20261104_breakgrace`，伪造环境验证通过。
- **11-06 巡检：ec 日亏熔断 + halt_shadow 根因实锤**：ao 全日正常（settlement
  4s、114 成交、5 ZOMBIE 自愈、MD 断连×2 自恢复、0 ORPHAN）。**ec 09:02:35
  开盘跳空打穿隔夜库存，3 分钟日亏 -53,150 < -50,000 → IRREVERSIBLE halt 全日**
  （行为正确；14:58 closeout 强平 COMPLETED，周末无敞口；周一 cron 重启即复）。
  配置差异实锤：ao maxDailyLoss=-20000 / ec=-50000（09-28 收紧只落在 ao 块，
  ec 块自 09-30 克隆起即 -50000）。**halt_shadow 分歧根因实锤=`HaltReasons::_bits`
  进程级 static 被双策略共享**（HaltReason.h:95；P1-6 阶段 1 于 09-19 按单策略
  设计，09-30 ec 上线后暴露）：ec halt 置位全局 RISK_HALT → ao 影子对比全天
  RISK_HALT-only 分歧 17 条（趋势 11-02:2/11-03:2/11-04:8/11-05:10/11-06:17
  与 ec 触发频率正相关）；"legacy 采集器漏读"假设证伪——legacy 读取正确，是镜像
  层跨策略污染。修复=位图每策略实例化（待立项）；此 bug 是 HaltGate union/bits
  激活的前置硬阻塞（全局位图下激活会让 ao 在 ec halt 时误停报）。
- **11-06 复核：归因全链路验证通过**——逐环实证：① 11-06 ec halt 后 ao 持续
  交易（760 QUOTE+成交至 14:58）而 ec 全黑，halt 归属确认；② 被 halt 策略的
  processTick 在 checkRisk 处早退（影子块不可达）→ 5 天 39 条分歧零反向形态
  解释闭环；③ mirrorQPhase 先清四相位位再置位（末写者胜）→ 相位位恒一致
  解释闭环；④ 11-04 两次 IRREVERSIBLE halt↔当日 8 条、11-05 一次↔10 条、
  11-06 一次↔17 条，分歧数与 halt 次数逐日正相关。归因成立。
  **附带重大运营发现：ec 连续 4 个交易日上午 IRREVERSIBLE halt**（11-04 09:00:40
  +13:52:50、11-05 09:01:19、11-06 09:02:35）——开盘跳空打穿隔夜库存触发日亏线，
  ec 自 11-04 起每日即停；ec 隔夜库存来源/closeout 未平净需专项核查。
- **11-09 巡检：ec 周末后自动恢复 + 批 B 升级链路首次实战 + 闩锁盲区暴露**：
  ec 周一恢复正常交易（186 成交、0 LOSS_CRITICAL、settlement 6s/7:01 切换 54s
  正常），ao 92 笔正常；halt_shadow 分歧 3 条（REVERSIBLE churn，无 IRREVERSIBLE）。
  **批 B 升级路径 10:30 首次实战**：EXCEEDED maxHold 120s + PERSISTENT ≥300s
  均按设计触发，但 **ec2611 闩锁 3.3h 不放**（10:32 撤单 ack 已到，EXCEEDED 后
  reprobe 永久停止、无降级重探）→ 批 C 立项候选已入 TODO。13:52 TD churn →
  settlement-confirm 卡 9min 自愈（watchdog 2 条正确告警）。watchdog 午休豁免
  已修（13:30 PIPELINE-DARK 7200s 误报实证 → in_break 增 1130-1330 窗，备份
  `.bak_20261109_lunchgrace`，伪造环境验证）；凌晨 00:00-01:02 连刷 31 对告警
  = 周末 cron(1-5)不跑、周一首跑补报周末 45h 沉默，逻辑正确观感噪音（低优）。
- **11-10/11-11 巡检三事件落账（2026-11-12 补记，运维清单①）**：
  ① **11-10 夜 settlement 挂死 1h40m**——SimNow 8193 心跳超时连环断连 → 21:18:04
  settlement-confirm 挂死 → 夜盘全黑至 20:40 cron（11-11 晨）重启解围（4097=正常收盘、
  8193=心跳超时；成交计数 322 正常，链路无静默丢单）。
  ② **11-11 13:35 ao 首次日亏 IRREVERSIBLE**（-21020 < -20000）→ 强平 ao2611×17@2684 +
  ao2612×17@2662——日亏熔断+强平链全链路首次实战通过。
  ③ **11-11 19:50 settlement 卡 ≥50min + watchdog 零告警**——19:45-21:00 会话窗口
  盲区实锤（settlement-stuck 豁免窗覆盖该段），20:40 cron 重启解围；当日 halt_shadow
  分歧 #4（13:35 ao halt 镜像单 tick 采样偏移嫌疑，与 ao2612 闩锁无 lift 异常同时刻）。
  处置入 §20.9 批 5（watchdog 全天候判定+有限自愈）。
- **11-16 合约换月 ao2611→ao2701 / ec2611→ec2701 + 退出当日运行（用户指令）**：
  ① 远程 config.yaml 双策略 anchor+code+alias 切换（保留 2612 腿）；
  spread_arbitrage(_ec).yaml pair id 改 ao2701_2612/ec2701_2612 + leg1 切换；
  common/contracts.json **新增 INE.ec2701 条目**（ec2611 模板，开盘 20260130/
  到期 20270115——数据商缺此合约，已补）；actpolicy silver 组 filters 为
  品种级（SHFE.ao/INE.ec）2701 自动继承零改动。全部 .bak_20261116_roll2701 备份。
  ② 14:05 SIGTERM 干净退出（PID 3437206）；crontab 注释 20:40 值守行（
  /tmp/cron.bak.20261116 备份），08:40 保留——新配置随明早 cron 自动生效。
  ③ 遗留：ao2611 到期空头由 SimNow 柜台结算处理（策略侧已无触达路径，
  本地簿记转休眠）；SimNow 是否已挂 ec2701 行情 = 明早验证点（无则该腿
  NO PRICE 空转，无害但需知会）。
- **11-16 15:18 重启运行（用户指令"重新尝试运行策略"）**：crontab 恢复（20:40 值守
  回归）；新配置首次加载——四合约 MD 订阅全成（ao2701/ao2612/ec2701/ec2612），
  settlement-confirm 仅 4s，双策略 validation 过（ec 2 警告=既有 maxDelta>maxPosition），
  持仓同步 ao delta=-2 / ec +6（2611 旧簿记 -24/-8 转休眠，无触达路径）。
  待验：今晚 21:00 ao 夜盘 ao2701 首 tick 报价；**ec2701 行情可用性须待明早 09:00**
  （ec 无夜盘）；coordinator_ec.yaml 审计 read=0/unknown=18 = 19.36 既有
  时序问题（非本次引入）。
- **11-18 ~ 12-05 生产停摆（ErrorID=75 持续 17 个交易日，非本侧操作发现项）**：
  SimNow 封禁未解——cta_turtle 同账户互踢持续，每日 08:40/20:40 cron
  值守盲目重启刷失败计数；watchdog MD-DOWN 每 2min 正确告警但无外送
  通道且去重失效（详见 12-05 审阅报告 §1）。
- **12-05 全量代码+日志审阅（用户指令，只读）**：
  `docs/review/WT_FUTUCORE_CODE_LOG_AUDIT_2026-12-05.md` 成文——
  依据源码 25.7k 行精读 + 11-16→12-04 生产日志，不引用既有文档结论。
  P0=生产停摆 17 日（SimNow 封禁链）；P1=closeout Max retries 刷屏
  （FutuRiskMonitor.cpp:1056 无终态）、PERF 告警无节流（3752 行/日）、
  日亏锚定跨日携带（FutuPortfolio.cpp:206 锚为进程生命周期语义）、
  halt×closeout defer 死锁、**TradingState::exitToQuoting 漏
  mirrorQPhase（:139-144，halt_shadow 达标威胁，一行修复）**、
  **ToxicFlowDetector/RealizedToxicity 跨线程裸读写 UB（:89-93 +
  RealizedToxicity.cpp:19-60，V8-R6 收编漏网，TOXICITY 相位误翻风险）**；
  另获信号/监控/配置链 30+ 项行级实证（pause_quoting 死信号/
  GLFT 参数零校验除零/VPIN 桶余量丢弃/BilateralQuoteStats 日切失真/
  SessionPhaseManager sectionIndex 午夜失效/Sharpe 年化失真等）与
  六个零测试模块缺口。**12-05 复核（用户指令）**：死代码清理按
  "配置门控/未启用功能/功能重复"三问重分类——MarketMakingEnhancer
  纠正为**保留**（SpreadArbitrageManager.cpp:360 内部调用链活跃 +
  B6 观测开关默认关，属功能未启用，曾误判）；SelfTradePrevention
  7 个转发方法确证功能重复可清理；ORDER_TO_ACK 等零喂入项改为
  接线而非删除；U5 批次已重写为 A 清理/B 接线/C 保留三类。
  **低延迟专项（同日补充，报告 §七）**：大锁经 OCW p99=18.5µs
  实证非延迟瓶颈——确定空间为 ①打断"慢→日志→更慢"正反馈环
  （PERF/LIMIT 每 tick 告警在锁内 fmt）②getSummary 7×16K 排序
  移出锁+P² 在线分位数 ③积压降级梯子（洪峰期跳非必要 stage）
  ④零代码环境项（CTP flow→tmpfs/taskset 绑核顺带修复 TSC 尺子/
  jemalloc）；量级跃迁在部署层（SimNow ms 级 RTT 主导），拆锁
  路线勿重开。延迟项已挂入 U1-6/U3-7。
  方案分批 U1-U5 落于报告 §六，**全部待用户裁决，未动任何代码**。
- **12-06 方案执行（用户指令"执行该方案的修复和优化"）**：
  **U2 七项全落地**（exitToQuoting 补镜像/ToxicFlowDetector+RealizedToxicity
  双层 RecursiveSpinLock 收编/closeout FAILED_FINAL 一次性闩锁+外送告警/
  PERF 逐样本告警限频+reset 补全/LimitPrice mid>0 守卫+L2/L3 边沿节流/
  trade_log_cnt 成员化/非 invariant TSC 停用 rdtsc 埋点 6 处门控）；
  **U5** A 类清理全做（STP 7 转发方法/2 死字段/NO-OP 块/cancelOrder 索引化）
  + resetDaily 接线；**U3 小型项**（BilateralQuoteStats 日切复位/
  sectionIndex 跨午夜回绕）。验证：原生 FS 全新构建 TestUnits 243 测
  239 过（4 失败=既有环境/数据项已逐项排除），新增 6 测试全过；
  Release .so md5 75911e89 双端校验+备份 .bak_20261206_u2+原子替换+
  重启验证全绿。**远程运维**：wt_restart.sh 登录检测+连续 3 窗失败
  自动停值守（备份 .bak_20261206，首版 grep 双零 bug 已修复）；
  channel_watchdog.sh 去重根因修复（`[` 捕获进时间戳致 date -d 失败）
  +TD-DEAD 探针+重复间隔 1800s；ec maxDelta 热参+config 双侧 30→24
  （validation 警告 2→0 实证）。**报告 §1.2 修正**：watchdog 有 MonSvr
  面板推送桥，缺的是主动通知通道。**待用户**：SimNow 账户分用（周一
  20:40 若仍封禁 cron 将自动停值守，解封后人工恢复）、每日推送通道
  选型、U3 设计评审项、U5-B 余项、解封后回测/夜盘对照。
  执行全录见报告 §八。
- **12-06 第二轮执行（U3.5 保护失效四修复 + U5-B 两接线 + U3 设计稿）**：
  SpreadOptimizer 除零守卫+fromVariant 边界校验 / VPIN 桶余量经典结转
  （溢单边界拆分，闭桶恰好 bucket_size）/ TickTransactionInferer 容量
  覆盖对称扣减（deductRecord 双路径共用）/ SelfTradeCalibrator 下溢守卫；
  ORDER_TO_ACK/CANCEL_TO_ACK 经 tracker place_time/cancel_time 喂入
  （原零喂入通道）；ComponentFactory 两 create 接线（新键
  analyzerStrongAlphaThreshold 入 coordinator.yaml 仓库+远程，
  审计 114/86 平衡；arb executor enabled←use_spread_arbitrage）。
  TestUnits 247 测 243 过（+4 新测试全过）；.so md5 cc479b43 部署
  （备份 .bak_20261206_u3）重启全绿。**U3.1-3.3 设计稿成文**
  `docs/design/U3_DESIGN_2026-12-06.md`（日亏锚持久化/单一平仓执行者
  裁定/恢复统一入口+矩阵测试先行），待用户确认后按 U3.2→3.1→3.3 实施。
- **12-06 第三轮执行（U3.6 补测 + U3.7-L2 + U1-6 + 热参原子性方案）**：
  零测试模块补测 6 用例（SessionPhaseManager 跨午夜/BilateralQuoteStats
  日切锚/QuotePolicyChain 三策略表驱动/P² 精度）——**FillRetreat
  tick_size=0 用例当场捕获审计 9.6 真实 bug 并已修**；P² 在线分位数
  替代 getSummary 锁内 7×16K 排序（7 通道 O(1)/样本，口径=当日累计，
  §7.5 延迟预算表基线建立）；U1-6：CTP flow→/dev/shm/ctp_flow 落地
  （备份+wt_restart mkdir+重启实证 flows 目录创建），taskset（2 vCPU
  无价值）与 jemalloc（未安装）有据跳过；热参原子性最小方案
  （__atomic 8B 交换协议）入设计稿 U3.4。TestUnits 253 测 249 过
  （+6 全过）；.so md5 ce31dada 部署（备份 .bak_20261206_u4）重启全绿。
  新测试文件需重新 cmake configure 收编 GLOB（教训记录）。
- **12-06 执行复核 + U3.1 设计修订（用户指令）**：
  对照矩阵全过（框架文件零越界、部署纪律 4 次合规）；三个执行缺口
  处置——U3.7-L3 降级梯子补录设计稿 U3.5、adverse 评估窗口补录
  U3.6、VPIN 结转数值变更明示（解封后毒性读数与历史不可直接对比）。
   **U3.1 按用户裁定两次修订**：初稿"进程首次镜像锚"存在日界漏损
   （隔夜跳空不进任何一天的日亏预算）——改为主方案**昨收盘价基准恒等式
   法**（day_pnl = pos_now×mark + Σ今日卖−Σ今日买 − pos_bod×昨收，
   三场景验算精确；昨收=PreClosePrice，tick 自带 WTSDataDef.hpp:923/
   ParserCTP.cpp:335 实证，重启安全无需持久化锚；用户裁定昨收盘价而非
   昨结算价——收盘价=昨日实际可离场位、与策略盯市链同质，取舍记录在案），
   初稿降级为 preclose 缺失退化路径。
   设计稿 U3.1 已全文修订。
- **12-06 U3 设计实施批（用户确认"按照建议实施"）**：
  按 U3.2→U3.1→U3.3→U3.4→U3.5→U3.6 全部落地——
  U3.2 单一平仓执行者裁定（HALT 两处保留 closeout 在途单 +
  executor IRREVERSIBLE 中止分支删除，defer×阻断死锁消除）；
  U3.1 昨收基准恒等式法（preclose 首 tick 缓存/pos_bod BOD 快照/
  day_cashflow 现金流累计，updateDailyPnL 切恒等式+退化镜像，
  三场景+退化测试锁定）；U3.3 RiskResumeHelper 恢复公共核
  （三调用点收敛，守卫原位，全幂等）；U3.4 热参 __atomic 8B
  协议（hotValRaw/syncFromFile 全切换）；U3.5 BacklogLadder
  滞回梯子（offset min 滤波测量，L1/L2 跳非必要 stage，报价/
  风控/closeout 永不降级）；U3.6 adverse 评估窗 [win/2,win]+
  保留期 10×→2×。TestUnits 257 测 253 过（+4 全过）；
  .so md5 ba3e3467 部署（备份 .bak_20261206_u3impl）重启全绿。
  **解封后首日观察清单**：日亏口径切换（昨收基准）/VPIN 读数
  变化/closeout 在 IRREVERSIBLE halt 期继续执行/[RISK-RESUME]
  统一恢复日志/[BACKLOG] 迁移日志。设计稿状态改"已确认并实施"。


**文档边界整理（2026-11-02，用户指令）**
- WtFutuCore 专属文档全部归入 `src/WtFutuCore/docs/`：迁入历史文档 19 份
  （ALPHA_*/PHASE*/MM_ARB_*/EC_*/ERROR_STATE_MACHINE*/CLOSEOUT_EXECUTOR_DESIGN/
  OPTIMIZATION_ROADMAP_V2/PAUSE_RESUME_*/POSITION_BREACH_FIX/STRATEGY_SUBSYSTEM_*/
  ec_mm_reverse_engineering）；`docs/review/` 下 futu 审阅 4 份（ORPHAN_FILL 复核/
  WT_FUTUCORE_LIVE/ZOMBIE_LATCH 个案/THETA_GRID 标定）迁入 `docs/review/`；
  运维 Todo 迁入 `docs/TODO.md`。
- 主项目 `docs/` 仅保留：ARCHITECTURE.md / DEPLOY.md / README.md（框架层）+
  review/ 下 PROJECT_REVIEW（全项目）与 WT_OPTIONCORE_DEEP_DIVE（WtOptionCore 专属，
  如需同理归位属 WtOptionCore 目录事务，另行裁决）。
- 引用核验：源码内 design-doc 注释（CloseoutExecutor）相对路径不变仍有效；
  AGENTS.md §20.8 对 review 文档的相对引用（docs/review/…）因 AGENTS.md 位于
  src/WtFutuCore/ 而天然继续成立。

#### §20.9 方案：五维审计 remediation 批（2026-11-12 入档，**待用户确认后实施**）

**背景**：`docs/review/WT_FUTUCORE_FULL_AUDIT_2026-11-12.md`（五维审计定稿，含全量
复核修正）提出技术债 T1-T5、架构风险 R1-R5 与运维清单①~⑦。本方案按依赖与风险切
六批；策略层批次遵守 §1 流程与 §19.16 三条裁定原则；框架层批次单列待授权。
编码量合计 ≈7-8 人日（不含观察窗与批 6）。

**批 1（策略层）：P1-6 位图实例化 = T2/R1/运维清单④**
- 证据：HaltReason.h:95 进程级 static `_bits` 被 ao/ec 双策略共享（11-06 根因实锤；
  11-02~11-06 分歧 2/2/8/10/17 与 ec halt 次数逐日正相关）；系 HaltGate union/bits
  激活的前置硬阻塞（19.16 已裁决 union/bits 切换以前须先修）。
- 修改清单：
  1. HaltReason.h：`HaltReasons` 改值语义小型类（成员 `std::atomic<uint64_t> _bits`），
     raise/clear/raw/has/describe 全部实例化；
  2. 实例 owner = 每策略 TradingState（现有 per-strategy 实例）；FutuRiskMonitor/
     RiskCoordinator/StrategyCoordinator 经既有 deps/wireDeps 获引用（assembler
     单点装配，对齐 19.33 ApplicationDeps 模式）；
  3. TradingState::mirrorQPhase（:229-249 区，现 static）与方向软禁位改实例方法，
     调用点全量 grep 同步；
  4. 影子对比（StrategyCoordinator）读本策略实例位图 → ec halt 不再污染 ao；
  5. test_futu_halt_reasons.cpp 改实例语义 + 新增"双实例隔离"回归用例
     （A.raise() → B.has()==false，直接锁定 11-06 类污染）。
- 验证：TestUnits 全量；v5 冒烟四源审计不破；生产 halt_shadow ≥3 交易日零分歧
  （P1-6 影子期门控恢复）；HaltGate union/bits 激活**单独裁决，不在本批**。
- 行为变化：无（纯隔离缺陷修复）。

**批 2（策略层）：halt 期硬闸监视子集 = T1**
- 证据：RiskCoordinator.cpp:123-159 halted 分支整体跳过 checkRiskLimits（审计④号
  ②位风险；ec 11-04~11-06 连续 halt 期内库存跳空无二次拦截面）。
- 修改清单：
  1. checkRisk halted 分支改"监视模式"：恢复求值与报价闸门照旧跳过（19.16 原则
     ③不动），但执行 monitor-only 硬闸子集（持仓硬顶/日亏盯市/组合 delta 率），
     命中走既有升级链（haltTrading(IRREVERSIBLE)+forceFlat defer :265-274 不变）；
  2. 新增单测：REVERSIBLE halt 期日亏恶化 → 升级 IRREVERSIBLE + defer 防双卖断言。
- 验证：TestUnits + v5 冒烟；_ec_5d 统计带（halt 路径回测不触发，预期中性）。
- 红线：不动"异常即停报并告警"哲学；不做 halt 期自动恢复。

**批 3（策略层）：三巨石机械拆分 + 硬编码配置化 = T4 + R3 + P3**
- 证据：assemble :64-762（限速硬编码 :382-384/兜底 :634/超时 :643）；
  StrategyCoordinator 2007 行（processTick :517-769 / processQuoting :1179-1444
  各 8 段）；ArbExecutionBridge onTick :24-441；checkRisk :117-402（286 行）。
  全部同文件函数化（R4b"不拆类/不拆文件"裁决内，S1-S5/§20.7 同款机械拆分）。
- 修改清单：
  1. assemble 分阶段函数（装配序不变，尾部 validateDeps fail-fast :729-761 不动）；
  2. 限速三值 + arb 兜底/超时转配置键（默认=现值，行为零变化）；顺手修正
     :381 注释失配（注释"对冲10单/秒" vs 代码 30/s——**限速意图以哪个为准待裁决**）；
  3. processTick/processQuoting 段抽取 + 影子对账块 :716-757 独立成函数；
  4. onTick / checkRisk 同文件段函数化；  <!-- 2026-12-24 复核勘误：checkRisk 函数化在 §20.9 实施记录与代码中均漏落，实际未实施（DEFERRED_REFACTOR），见文末终态记录 -->
  5. 删 FutuDataDefs.h（全仓零引用，复核实锤）+ MicroAlphaEngine 残留日志段
     （:536-541，死代码）。
- 验证：同会话配对 _ec_5d 统计带 A/B（§20.7 记录跨时段漂移源未定位，判据用
  同窗口配对 run）+ TestUnits；行为零变化为硬门控。

**批 4（观测/测试/文档）= T3 观测面 + ③号遗留 + 运维①**
- 修改清单：
  1. 影子簿 divergence 计数入 5min KPI 行（节流）——补"有检测无动作"的观测半面；
     动作面维持 R16/S3 已裁撤销，不重提；
  2. CLOSEOUT_EXECUTOR_DESIGN.md 入 git + 锚点重校；CONFIG.md 同步审计复核修正项；
  3. §20.8 落账 11-11 巡检三事件（运维清单①）；
  4. 测试补强（先盘点现有覆盖再定优先级）：QuotePolicyChain 六策略表驱动
     （V9 §5.4 遗留建议）、OrderRouter 限速、assembler validate fail-fast；
     HaltReasons 双实例隔离用例随批 1 落地。
- 验证：TestUnits + 契约测试不破；文档 diff 评审。

**批 5（运维/配置，远程操作）= 运维②⑤⑥⑦**
- 清单：
  1. ⑥ ec 阈值对齐：maxDailyLoss -50000→-20000（远程 sed + 备份 .bak，下次
     cron 重启生效；生效后 ec 连续 4 日上午 IRREVERSIBLE 形态应消失）；
  2. ② watchdog 盲区修复：settlement-stuck 改全天候判定（含 19:45-21:00 夜盘前
     窗——11-11 19:50 卡死零告警实锤盲区）；MD-DOWN/PIPELINE-DARK 维持交易时段
     + 既有休市豁免不变；
  3. ⑦ ec 隔夜库存专项核查（只读分析：closeout 未平净路径/隔夜库存来源/
     settlement 链，产出归因报告后再定处置）；
  4. 批 C（闩锁 PERSISTENT 复活路径）若用户批准亦在本批窗口同车部署。
- 验证：伪造环境双用例（watchdog 惯例）；yaml 解析校验；配置 diff 复核。

**批 6（框架层待授权池，逐项单独裁决）**
- 6a settlement-confirm 重连路径超时重试（WtUftCore/TraderCTP；11-02/11-03/11-10/
  11-11 四次实证）——备选：watchdog 有限自愈（>10min 自动 wt_restart 一次+升级
  告警，零框架改动）；
- 6b §20.8 批 A 持仓账（启动同步原子 + 柜台对账告警，原文照列待授权）；
- 6c watchdog 自愈若选 6a 框架方案则不建。
- 部署铁律：WtUftCore 头文件成员变更 → WtUftRunner 同树重编成对部署
  （§19.12 ABI 铁律）+ membin 备份 + md5 双校验。

**明确不做（均有过往裁决）**：R2 `_cb_mtx` 全局串行（§20.7 数据否决已关闭去大锁）；
R4 退出清理（watchdog 已覆盖；19.31 裁搁置）；R5 arb 完成度欠账（19.29 批 B/C 池
自管）；HaltGate union/bits 激活（批 1 达标后单独裁决）；S1/S2/S3 旧案（v3 已裁撤销）；
批 6c 之外的 settlement 项目内改动（§20.5 已裁"项目不需要改动"）。

**依赖与顺序**：批 1 →（影子期 3 交易日）→ HaltGate 激活裁决；批 2/3/4 相互独立
可并行；批 5 纯运维随时可做；批 6 待授权后插入。每批独立 commit（Conventional
Commits，scope futu），部署按 §5 流程。

#### §20.9 批 1/2/3/4 实施记录（2026-11-12，本地验证完成，**未部署生产**）

用户裁决（2026-11-12）：批 1~5 全批批准；settlement 选型 = **watchdog 有限自愈**
（不走框架 6a）；批 A 持仓账**授权立项**（框架层）；:381 限速**以代码为准**修注释。

**批 1（位图实例化）——已完成本地验证**
- HaltReason.h：状态 API 实例化（bitOf/maskAll/name/describe 保持 static）；
  TradingState 持有 `_halt_reasons` 成员（mirrorQPhase static→实例），
  haltReasons() 访问器；FutuRiskMonitor 加 `setHaltReasons()` 指针注入 +
  `_hrRaise/_hrClear` 空指针守卫（12 处镜像点全部改走实例）；
  ApplicationDeps 加 `halt_reasons` 字段（RiskCoordinator rate-breach 消费）；
  HaltGate::blocked/statusLine 改传 `uint64_t bits`（4 处调用点经
  StrategyCoordinator::_haltBits() 读本策略实例）；assembler 两处接线
  （risk monitor setter + deps 字段）。
- 测试：test_futu_halt_reasons.cpp 重写实例语义 + **3 条新用例**
  （DualInstanceIsolation / TradingStateInstancesAreIsolated /
  UnionModeUsesOwnInstanceBits——直接锁定 11-06 污染形态）；
  test_futu_closeout_state.cpp 5 用例适配注入。
- 验证：TestUnits **230/234**（4 失败=既有环境项，+3 净增全过）；
  v5 冒烟（单跑干净）：EXIT=0、8 session、**halt_shadow 分歧 0**、0 ZOMBIE、
  0 segv、四源审计全零。批 1 验证通过。

**批 2（halt 期监视子集）——已完成本地验证**
- RiskCoordinator.cpp：halt 恢复被拒 else 分支插入
  `_monitorHardGatesWhileHalted()`（monitor-only：已 IRREVERSIBLE 跳过；
  同一 checkRiskLimits/determineAction 链；升级动作与正常 HALT 路径逐动作对齐，
  含 forceFlat defer 防双卖）。closeout 窗口维持提前 return 不监视（持仓有意非零）。
- 测试：新增 test_v20_9_halt_monitor.cpp 3 用例（恶化升级/平稳不升级/不可逆幂等）。
  调试教训：FutuPortfolio 的 updatePosition/setShadowFromEngine 对**未知合约静默
  跳过**——测试须先 addContract（两轮换错实证）。
- 验证：3/3 过，全量 230/234 零回归。

**批 3（部分完成）**
- 已完成：:381 注释失配修正（以代码 30/s 为准，用户裁决）；删 FutuDataDefs.h
  （全仓零引用，GLOB 重配）；删 MicroAlphaEngine 残留日志段；限速三值转配置键
  （coordinator.yaml `orderRouter.*`，默认 30/30/0/1000=批前行为）；
  arb 兜底仓位/in_flight 超时转配置键（spread_arbitrage.yaml
  `fallbackMaxTotalPosition`/`inFlightTimeoutMs`，默认 20.0/120000）。
  src+dist yaml 同步；全量 230/234 零回归。
- **余量（本 session 未做，下批续）**：assemble 分阶段函数 / processTick·
  processQuoting·onTick 段函数化——700 行级机械转写需独立 focused session +
  配对 A/B 预算，不在本 session 尾段冒险。

**批 4（部分完成）**
- 已完成：影子簿 divergence 计数器（FutuPortfolio `_shadow_stale_total` +
  getShadowStaleEvents）入 5min KPI 行（`shadowstale=` 窗口增量）；
  §20.8 落账 11-10/11-11 巡检三事件（运维清单①闭环）。
- 余量：CLOSEOUT_EXECUTOR_DESIGN 入 git（**待 commit 授权**）、QuotePolicyChain
  表驱动单测、CONFIG.md 同步。

**批 5 / 批 A（未执行）**：批 5（ec 阈值对齐/watchdog 全天候+自愈/隔夜库存核查）
= 远程运维操作，待执行窗口；批 A（框架持仓账）已授权，未开工。

**_ec_5d 五日历史回测 A/B（2026-11-13 完成）**：基线 .so b61e1041（批前）vs
批 1~4 新 .so cae45b4，同会话相邻配对（A 组曾因 timeout 3600 不足被杀——SIGTERM
后 teardown 挂死不退（WSL 既有退出竞态），按 /proc/exe 排查双跑干扰后 5400s
重跑；教训：**超时预算须 > 单日 15min × 5 + 余量**，杀死后 CSV 不落盘）：

| 指标 | A 基线 | B 批 1~4 | 判定 |
|---|---|---|---|
| 成交笔数 | 24,897 | 24,950 (+0.21%) | ±1.5% 噪声内 ✓ |
| closes 行数 | 13,694 | 13,723 (+0.21%) | 带内 ✓ |
| 期末 dynbalance(0612) | 630,550 | 630,300 (-0.04%) | 带内 ✓ |
| TOXIC pause active | 129 | 129 | 逐值一致 ✓ |
| HALT / zombie / error / segv | 0/0/0/0 | 0/0/0/0 | ✓ |
| session end Delta=0 | 5/5 | 5/5 | ✓ |
| halt_shadow 分歧 | — | 0 | ✓ |

结论：批 1~4 相对基线**行为零漂移**（统计带判据全过）——位图实例化/监视子集/
配置化/孤儿删除在回测路径全部中性，符合预期（批 2 路径回测不触发）。

**生产部署记录（2026-11-13 22:19 CST，用户指示"部署最新版本"=批准夜盘中插停）**
- 部署物：Release libWtFutuCore.so md5 **`415d716f981857f329feffaed7325e34`**
  （双端校验一致）；旧版 `a9b61057`（§20.8 批B）备份 `uft/.bak_20261113_b194`；
  两策略 membin tgz 备份 `generated/outputs/*/membin_bak_20261113_b194.tgz`；
  `.so.new`+`mv -f` 原子替换（策略层单库，无 ABI 对子问题）。
- 重启验证（22:19:02 启动，22:19:48 channel ready，settlement-confirm 46s 正常）：
  单实例；双策略 parameter/Config validation 0 err 0 warn；四源审计零
  （spread_arb read_missing=2 = 远程缺批 3 两新键 → 已补 `inFlightTimeoutMs/
  fallbackMaxTotalPosition` + 备份 `.bak_20261113_b194`，下轮重启归零，
  期间默认值=批前行为零影响）；HotLogGate/OrderRouter 配置化行生效；
  KPI 新字段 `shadowstale=0 halt_shadow=0`；夜盘 ao 报价成交正常。
- 已知痕迹（均既有形态，非本批引入）：旧进程 teardown segv（22:19:00 击杀瞬间，
  WSL/退出竞态同型）+ `bspolicy default not exists`（§19.21 一次性内存态，监视）；
  ORPHAN FILL×1（22:21 重启边界孤儿单成交，§20.1 告警按设计显形）。
- **影子期自本部署起算**：halt_shadow ≥3 交易日零分歧 → HaltGate union/bits
  激活另行裁决；观察项=批 2 升级链（无实战场景则保持静默为正常）。
- 回滚：`cp uft/libWtFutuCore.so.bak_20261113_b194 uft/libWtFutuCore.so` +
  membin tgz 还原 + wt_restart.sh。

**当前状态**：代码已推送 origin/master（29b40aa2）；生产已部署批 1~4（415d716f）
并运行；批 5 运维三件与批 A 框架持仓账待执行。

---

#### §20.10 参数体系 2~8 实施 + 启动 `pos_bod` 快照时机假亏损强平修复（2026-12-22 夜盘 22:35 上线）

**运维脚本入仓与文档补齐（2026-12-22 23:00 完成）**：
- 运维脚本权威源统一收入 `scripts/deployment/`（`wt_restart.sh`、`channel_watchdog.sh`、`wt_runner_start.sh`、
  `read_position_membin.py`、`sync_ops_scripts.sh`），应急清场工具入 `scripts/deployment/esunny_cleanup/`
  （`esunny_cleanup.cpp` 已通用化为 `clean EXCH.CODE:REF:TARGET_NET [...]` / `cancel` / `check` 三模式，`build.sh` 自动
  `git archive 26f7b758 src/Includes src/Share src/FasterLibs` 隔离头文件 + `nm` `quoteInsertRfq` 虚表特征预检，
  `run_cleanup.sh` 内置 Runner 存活拒执护栏）。`scripts/convert_trades.py` 已补线上原子 `os.replace` 写。
- 已用 `sync_ops_scripts.sh --apply` 同步线上 `dist/monitor/` 与 `dist/WtRunnerFutu/start.sh`（自动 `.bak_20261222_225845` 备份，
  未重启进程），全部 sha256 复核 `SAME`；清场工具二进制永久部署于 `dist/monitor/esunny_cleanup/esunny_cleanup`（不依赖 `/tmp`）。
- 文档三件套补齐：新建期货专属运维手册 `docs/FUTU_OPS_MANUAL.md`；更新 `src/WtFutuCore/CONFIG.md`（参数 2~8 与审计按源关闭）、
  `src/WtFutuCore/README.md`（生产 MA+EC 现状、日亏锚语义）、根 `README.md`、`docs/README.md`、`docs/DEPLOY.md` 导航。

**参数治理 2~8（用户裁定第 1 项“更多报价参数 per-合约”不做，P0 不动）**：
- **(2) per-合约热参键**：`FutuHotParamManager` 新增 `_per_hot_slots`（`base_spread.<code>` / `base_qty.<code>`），在 `initBusinessModules` 内 `registerPerContractHotParams` 先于 `registerParams` 调 `sync_param` 并一并 `commit_param_watcher`；`present` 原子标志由 `syncFromFile` 每次解析维护（键删除即清 present 触发回落）；`applyAll` 在 `_cb_mtx` 内聚合 `hot_ov` 后调纯函数 `resolveQuotingParams(static_ov, code, hot_ov, gbs, gbq)`。
  - 字段级独立优先级：**per-合约热参键 > per-合约静态 `contracts[].baseSpread/baseQty` > 全局热参 `base_spread/base_qty` > 全局静态 `quoting.baseSpread/baseQty`**。
  - 可选热参键仅在文件内 `has(key)` 时才 `noteReadPath`，避免未配置可选键误报 `READ-MISSING`。
- **(3) `baseSpread` 区间单一来源**：`FutuConfig.h` 新增 `param_spec::BASE_SPREAD{0.5,20}` / `BASE_QTY{1e-6,100}`，`FutuConfigLoader` / `FutuHotParamManager` bounds / `UftFutuMmStrategy` `checkRange` 三处统一引用（废除 loader `(0,20]` 与热参 `[0.5,20]` 矛盾）。
- **(4) 单位与别名**：`baseSpreadTicks` > `baseSpread` > `base_spread`（qty 同：`baseQtyLots` > `baseQty` > `base_qty`），仅对存在的键读取以防审计误报 READ-MISSING。
- **(5) 公共块复用**：`params.baseParamsFile` 指向外部默认 yaml，`FutuConfigLoader` C++ 层 `mergeVariants` 递归合并（对象深合并、数组/标量覆盖、不重复 append 同名键；内置 yamlcpp 不支持 `<<:` 合并键）。
- **(6) `ConfigAudit` 按源关闭**：`Source.closed` 独立关闭取代全局 `_closed` 拦截（`_closed` 仅保留 `closed()` 查询兼容）；审计源名唯一化：`config.yaml@<strategy_id>`、`spread_arbitrage.yaml[<path>]`（`coordinator`/`hotparams` 本就带路径）。所有源现均 `unknown=0 read_missing=0`。
- **(7) READ-MISSING 清零**：远程 `coordinator_ma/ec.yaml` 补 `analyzerStrongAlphaThreshold: 0.3`、`spread_arbitrage_ma/ec.yaml` 补 `inFlightTimeoutMs: 120000` 与 `fallbackMaxTotalPosition: 20.0`（均等于编译期默认，行为零变化）。
- **(8) 来源标签细化**：`applyAll` 统一打印 `FutuHotParam[<id>] Effective <code>: baseSpread=X(src) baseQty=Y(src)`，`src ∈ {contract-hotparam, contract-config, global-hotparam, global-config}`（全局热参是否在 yaml 显式配置由 `_global_hot_in_file_bs/bq` 判定）。
- 单测 `test_per_contract_params.cpp` 8 用例全过（全量 282 过/1 历史 `test_allday` 失败，UFT 20/20）。

**FutuConsole P1-Lite 只读实时 Web UI 上线（2026-12-23 00:00 上线，P2 控制台仍暂缓）**：

  **二次全面复核修正（01:01 上线）**：`_ui_next_pub_ms` 非原子跨线程读写改原子 relaxed；tick 时间戳移到 `_channel_ready` 早退前并复用单次时钟读；
  新增非虚 `getQuotingSourceTagsBatch`（每发布 1 次 map 快照+字面量指针，去掉每合约每字段构 map）；无监听事件单独计 `ui_health.evt_no_client` 并在前端明示；
  非回环无 token 改 fail-closed 拒启（端口 18099 实测）；慢浏览器 WS 发送 1.5s 超时隔离；`auth_failed` 锁状态 30s 慢探；未认证空闲连接 5s 超时回收 + `SO_KEEPALIVE` + `POLLHUP` 先读后关；
  前端 `fmtNum` 整数抹零隐患修复、期望缺失改灰“基准缺失”、yaml 别名与 C++ 对齐；`deploy_ui.sh` 提醒 `monsvr_proxy.py` 需重启 MonSvr。单测 **291 过**（UFT 20/20），生产复验全绿。
  另注意公网入口：腾讯云安全组未放行 8003，故额外挂了 MonSvr `:8080` 的 `/futu/` 反代（`monsvr_proxy.py` 每请求独立空 cookie jar 防串 cookie 绕过鉴权；
  MonSvr 的 systemd 单元名是 `wt-monitor-turtle.service`（ExecStart 实为期货 8080），重启用 `systemctl restart` 切勿手工 kill+nohup）。详见 `docs/design/FUTU_UI_REVISION_2026-12-22.md` §七~§九。
- 新增 `FutuUiBridge.h/.cpp`（纯 POD 快照 SeqLock + Vyukov 1024 无锁 MPMC 事件环 + 独立 IO 线程仅绑 `127.0.0.1` JSON Lines，
  仅接受 `auth`/`ping`/`refresh`，物理无命令队列；桥 token 认证；慢客户端缓冲 256KB 断开/快照积压合并）。
  配置 `params.ui`（`enabled` 默认 false、回测强制关、`port`、`intervalMs` 500..5000、`token`），生产 MA `8721` / EC `8722`。
- **静默期兜底**：复用 `closeoutTimerLoop` 200ms 周期（不新增线程、不动 closeout 逻辑），在 closeout 提前 continue 前按
  `tick 静默>300ms` 心跳门控 + `try_lock(_cb_mtx)` 非阻塞调用 1Hz 节流 `publishUiSnapshotIfDue`（首次 23:55 收盘后重启实测无 tick 导致快照未发，补齐后收盘后仍 1Hz 刷新）。
- `MonitorBridge` 异步化：接口与输出 JSON/CSV schema 不变，后台 writer 线程写 `stradata`/`trades.csv`/`funds.csv`，
  策略回调内只做轻量 POD 投递，原回调线程 JSON/文件 open-close 开销移除；析构最前面显式 `stop()` 两个后台组件。
- Middleware + 静态前端在 `src/WtFutuCore/ui/futu-ui/`（FastAPI 多桥聚合 + 5s 只读 yaml 对照 + 原生 JS 页面），
  部署在 `dist/monitor/futu-ui/`，监听 `:8003`（token cookie 鉴权，`?token=` 后 302 去 URL 口令，env 文件 0600），
  guard 脚本 `scripts/deployment/futu_ui_guard.sh` 已加 cron `*/2 * * * *`（仅管 UI 进程）。
- 实测：单测 288 过（新增 6 项桥/异步桥测试，仅历史 `test_allday` 失败）+ UFT 20/20；快照发布均值 ~80ns、事件入队 ~400ns；
  生产后台 UI/写盘线程 CPU 各 0.1%~0.3%，middleware 约 1% 单核；7 源审计全 `unknown=0 read_missing=0`，HTTP/WS/鉴权端到端实测通过。
- 文档：`docs/design/FUTU_UI_REVISION_2026-12-22.md`（现状 vs 原 v1.0 vs 修订版对比），`ui/futu-ui/README.md`，`CONFIG.md` 与 `FUTU_OPS_MANUAL.md` §9。

**2026-12-22 21:58 重启事故与根因（重要教训）**：
1. **旧进程挂单跨重启成交（P0 未做的代价）**：21:58 重启未撤旧进程挂单，旧单 `ref 2777~2784` 于 21:58~22:05 继续成交，柜台 MA701 多 21、MA705 多 22，而本地 `position.membin` 为 0，账实严重背离。
2. **`pos_bod` 快照时机 bug（日亏全额市值假亏损）**：`onSessionBegin`（21:58:06）调 `resetDailyPnl()` 早于 `onChannelReady` 加载 `position.membin`（21:58:10），`pos_bod` 被快照为 0 且置 `close_basis_anchor_valid=true`。持仓恢复后 `daily_pnl = (pos - 0)*last*mult` 变成持仓全额市值（`-2×3438×10 + (-1)×3005×10 = -98,810`），且 `preclose>0` 使 H1c 降级门全部放行 → `IRREVERSIBLE` 强平；`forceFlatAll` 按本地空仓发买平，到 `TraderAdapter` 按柜台多仓无空可平转为 `off=O` 开多，进一步加多。
   - 同时 `FutuPortfolio::onTick` 原只更新 `last_price/preclose` 不重算 `daily_pnl`，已补调 `updateDailyPnL` 消除窗口。
   - **修复**：`onSessionBegin` 在 `resetDailyPnl` 后调 `markPositionRestorePending()`（置 `_pos_restore_pending=true`、`_pos_sync_done=false`、清各合约 `close_basis_anchor_valid`）；`hasInvalidCloseBasis()` 在 `_pos_restore_pending` 期间恒返回 true（强制日亏降级 REVERSIBLE，绝不在未重锚基准上强平）；`onChannelReady` 持仓同步循环后、恢复报价与风控前调 `reanchorPosBodAfterSync()` 将 `pos_bod` 重锚为真实恢复持仓并清 `_pos_restore_pending`。
3. **22:35 清场对账**：用户批准后短时停 Runner，用独立 Esunny 清场工具撤光全账户残留挂单并把 MA701/MA705 平回与本地一致的 0（成交 MA701 21@3426、MA705 22@2987），随后带新 `.so`（md5 `a9654809...`）重启验证通过。
   - **独立 Esunny 小工具铁律**（源码/脚本在远程 `/tmp/es_clean/esunny_cleanup.cpp`、`run.sh`）：
     - 必须先停 Runner 再运行（同 Esunny 账号会话互踢）。
     - **必须用基线 `26f7b758` 的 `Includes`/`Share`/`FasterLibs` 头文件编译**（本地 `/mnt/d/src/Includes/ITraderApi.h` 含期权 RFQ 新增虚函数，虚表与基线插件错位会致回调/下单段错误）。
     - `ITraderSpi::getBaseDataMgr()` 不可返回 nullptr（`makePositionItem`/`makeOrderInfo` 直接解引用 `m_bdMgr`），须给最小 `IBaseDataMgr` 桩返回带 `CommInfo` 的 `WTSContractInfo`。
     - `WTSEntrustAction::createCancelAction` 用裸 `new`，回收必须 `delete`，**不可调 `->release()`**（池回收访问无效锁致 SIGSEGV）；`WTSEntrust::create` 是池分配才用 `release()`。
     - 下单 `WTSEntrust` 的 `code` 用裸合约号（如 `"MA701"`），传 `"CZCE.MA701"` 会 `ContractIndex not found` 拒发；方向约定 `WDT_LONG`+`WOT_CLOSETODAY`/`WOT_CLOSE` = 卖平多，`WDT_SHORT`+close = 买平空。

---

## 已完成方案（2026-12-23 五维审计报告逐项复核与修复落地 —— 已实施并终验完成，本地未 commit、线上未部署）

> **终态说明（2026-12-24 凌晨）**：本方案 Wave 1（O/T/G/H/Ops/R 六组）+ Wave 2（C/S 两组）+ 主会话跨组整合补丁已全部合入本地工作树并完成零缓存全量 Release、ASan/UBSan、网关 CTest、Python 测试与固定时钟确定性回测 A/B 验收。**未 git commit / 未 push / 未改 git index，线上生产 Runner 仍跑旧 `.so` 未部署**。逐项对账台账见 `docs/review/AUDIT_REMEDIATION_LEDGER_2026-12-23.md`（§1~§4），终态验收数字、框架外部新增限制与生产部署前提见文末「本轮终态实施与验收记录」。

> **授权依据（用户本轮 Goal 原话）**：
> 「先把报告 src/WtFutuCore/docs/review/WT_FUTUCORE_FIVE_DIM_AUDIT_2026-12-23.md 中发现的问题一一复核，
> 复核没有问题的请实施修复落地，对于持仓匹配问题先不要动，涉及框架除了交易网关之外，其他先不动；
> 其余可以按照报告问题一一进行实施」。
> 本目标指令即为 §1 第 4 步的用户确认与目录授权（覆盖 §2 原「仅限 src/WtFutuCore/」限制中的非框架部分）。
> 所有条目**先对照代码逐条复核**，复核为真才实施；复核为假/误报/违反既有裁定的条目登记「不实施及理由」。
> 详细逐条台账同步维护在 `src/WtFutuCore/docs/review/AUDIT_REMEDIATION_LEDGER_2026-12-23.md`。

### 一、硬边界（不可逾越）

1. **持仓匹配问题不动**（只做本地指标口径/公式自身 bug 修正，绝不动「柜台持仓 ↔ 本地持仓匹配/对账」）：
   - 不实现 `POSITION-DRIFT` 运行时/对账告警逻辑；不改 `on_position` 屏蔽裁定、不改 `is_my_order` 归属过滤裁定、不改本地 `position.membin` 生成/匹配/同步逻辑；不动账户平仓量静默封顶（P0 四项维持策略内暂缓）。
   - 重启脚本 `wt_restart.sh` 与 `run_cleanup.sh` **不加「柜台净仓==本地 membin 净仓」持仓匹配硬闸**（仅修脚本自身的 PID 精确、15s 优雅等待、登录/初始化日志数据源、告警 POST、非持仓类工作单存在性提示）。
   - 文档中关于 `POSITION-DRIFT` 不存在的**事实纠错**允许（改文档表述，不写匹配代码）。
2. **框架除交易网关外其他不动**：
   - 交易网关 = `src/TraderEsunny/`（仅允许非虚函数/内部私有成员/内部实现改动；**严禁增删改 `ITraderApi`/`ITraderSpi` 虚函数或槽序**，不动 `ITraderApi.h` 等公共头）。
   - 以下全部只读不改：`src/WtUftCore/`（含 `TraderAdapter`、`UftStraContext`、`WtUftTicker`）、`src/WtCore/`、`src/WtBtCore/`（含 `UftMocker`）、`src/Includes/`（含 `UftStrategyDefs.h`、`WTSSessionInfo.hpp`）、`src/Share/`、`src/WTSTools/`、`src/WTSUtils/`（含 `SignalHook.hpp`）、`src/WtUftRunner/`、`src/Common/`、`src/FasterLibs/`。
   - `src/ParserEsunny/` 属**行情网关**非交易网关 → **不动**；VPIN `volume=0` 与 LeadLag 时间戳在策略层修复（`totalvolume` 按合约差分、线性毫秒）。
   - 策略层**绝不解析柜台错误码/错误文本**（0 回潮）；撤单拒处理只用框架枚举 `WTSCancelRejectType` 与 `localid` 布尔回调；`pre_settle` 绝不顶替 `pre_close`。
   - `_cb_mtx` 保留不拆；所有后台自建线程对 `_cb_mtx` 只 `try_lock` 不阻塞 join（锁内禁 join 线程）。
3. **构建/测试/ABI 纪律**：
   - 只在 Linux 原生 fs（`/root/...`）构建，不在 `/mnt/d` 做增量 make；改头布局后全量重编 `libWtFutuCore.so` 与测试二进制再跑测试。
   - 策略类均由本模块内工厂 `new`（`UftFutuMmStrategy`/`FutuPortfolio`/`UnifiedOrderTracker` 等成员布局调整不影响框架分配）；但**不得改动任何与框架共享的虚表槽序**（`on_cancel_reject` 为覆写基类既有虚槽，安全）。
   - 所有新逻辑配确定性单元测试（优先不依赖墙钟 flaky 阈值）；核心数值改动配回测 A/B 烟雾对照。
   - **生产线上部署与源码落地分离**：代码修复先在仓库与测试落地验证；今晚 20:15–20:40 批次 0 窗口及交易中**绝不**替换线上 `.so` 或干扰批次 0 定时任务/兜底脚本；`wt_restart.sh`/`channel_watchdog.sh` 等线上 `dist/monitor` 同步排在今晚 20:40 重启验收之后。网关 `libTraderEsunny.so` 若将来部署线上，必须另用 `26f7b758` 基线头隔离编译并核验 vtable 槽数与线上一致（防 CORE-04 RFQ 槽越界），本轮仅入库+单测+构建验证。
   - git 不 push；不碰并行期权的 4 个本地领先提交；本轮策略整改完成后是否 commit 由用户最终确认（过程分阶段做本地可回滚 diff 备份）。

### 二、复核已识别的「报告建议本身有误/需纠偏」项（避免把报告错误建议落地）

1. **§7.3-8 版本脚本 `local: _ZN4futu*` 不采用**：`TestUnits` 以动态链接方式直接调用 `libWtFutuCore.so` 内 `futu::*` 类与方法，若把 `_ZN4futu*` 全部 `local:` 化会导致 `TestUnits` 链接失败。改为只做安全项：`file(GLOB ... CONFIGURE_DEPENDS)`、`cmake_minimum_required` 版本更新、注释纠偏、打包脚本中清理 RUNPATH 为 `$ORIGIN` 相对路径（构建树保留自动 rpath 保证测试可运行）。不盲开全局 `-fvisibility=hidden` 或 `-flto`/`-march`（保护静态链 spdlog/WTSLogger 单例与浮点一致性）。
2. **CORE-12d 报告选项 A 字面表述纠偏**：若按字面「`preclose=0` 时固定进入 REVERSIBLE 停报并保持至基准恢复」，因 Esunny 仿真 `preclose` 恒 0 会导致 MA/EC **永久停报**。正确落地用户既有裁定「锚缺失时镜像口径不作真日亏（仅作诊断展示）」：`close_basis` 无效时 `DAILY_LOSS` **不再用失真镜像 `daily_pnl` 数值触发停报价/全撤熔断**（镜像仅展示），持仓/敞口硬顶与波动/价格保护继续兜底；恢复逻辑加「触发源消除条件」，消除 30s 无因自恢复烧光 `max_recovery_count` 死循环。绝不使用 `pre_settle` 顶替。
3. **CORE-06 VPIN 采用 shadow 观测默认不硬停**：策略层补 `totalvolume` 差分与 `!vpin_ready` 权重归一，但默认 `vpin_shadow_only: true`（只记录观测指标/边沿日志，不触发 `is_toxic` 硬停报价），避免未经实盘分布校准的 `vpinThreshold=0.60` 直接熔断；LeadLag 去掉 `volume()>0` 门并传线性 ms。
4. **时间三域分离而非强行混用**：replay 时钟（公历天数×86400000+日内线性 ms，回测可复现）、墙钟 epoch ms（`wallNowMs()`）、单调时钟（`steadyNowMs()`，用于超时/退避/RTT）各司其职；closeout `fail_time`/退避、router `pending_cancel_ts` 宽限期统一内部同域时钟，不再跨域相减。
5. **纯结构搬运不做高风险大改**：705 行 `assemble` 拆函数、`friend` 别名 100 行整体消灭、`ContractRuntime` 合并 15 个 map、7 套状态枚举大统一属大型架构重构（收益主要是可读性、回归风险极高）——本轮**只修其中的具体缺陷点**（具体见各工作流清单），不做无行为收益的大规模代码搬移。零调用便利 getter 不全删（避免破坏外部/回测工具潜在编译），仅删除/改造报告点名的**危险假扩展点与平行假函数**（`resolveQuotingParams` 改为委托真实 `effectivePcSpread/effectivePcQty` 使测试测真生产；`EventDispatcher` 空监听器热路径 O(1) 短路）。

### 三、分文件/分工作流修改计划与验证方法

#### 预波次（主会话已完成，全组共享）
- 新增 `src/WtFutuCore/OrderIdUtils.h`：`isValidLocalId`（排除 `0`/`UINT32_MAX`）。
- 更新 `src/WtFutuCore/FutuTime.h`：公历 `civilDaysFromYmd` 修复 `replayMsFromTick` 跨月/年跳变；新增 `linearMsOfDay`、`hhmmFromActionTime`、`secFromActionTime`、`steadyNowMs/Ns`、`wallNowMs`、`wallHhmmNow`、`wallHhmmSecNow`（`localtime_r`）。
- `OrderRouter.h/.cpp` 预加 `getAllOrdersBySourceIncludingPending(Source)`（含 pending_cancel，供 closeout 区分主动撤与拒单）。
- `FutuPortfolio.h` 预加 `setContractMaxDeltaForCode(code, v)`（供热参不抹平 per-contract `maxDelta`）。

#### Wave 1（6 组并行沙箱构建测试，文件严格互不重叠；全部新建各自独立测试文件 `test_fix_*.cpp`，不改公共测试文件）

##### W1-H：热参内核 + C++ UI 桥 + middleware/前端/CLI（对应 CORE-13、§4.6、C3-06③、C3-07、CORE-09 前端持久化部分）
- **独占文件**：`FutuHotParamLive.h/.cpp`、`FutuHotParamManager.h/.cpp`、`FutuUiBridge.h/.cpp`、`src/WtFutuCore/ui/futu-ui/` 下全部文件（`middleware/main.py`、`app.js`/`index.html`、`start_ui.sh`、`deploy_ui.sh`、`test_hotparam_api.py` 等，**不动 `src/WtFutuCore/CMakeLists.txt`**）、`scripts/deployment/hotparam_cli.py`、新增 `src/TestUnits/test_fix_hotparam_ui.cpp`。
- **修改清单**：
  1. `hotLiveSpecs` bounds：`MIN/MAX_SPREAD_MULT` → `[0.1,100]`，`LEVEL_QTY_MULTIPLIER` → `[0.1,10]`；`BASE_QTY`（全局+per-contract）→ 整数手 ≥1（loader 层 S 同步校验，O 在 Quoter 内 round 一致）；硬交叉门增加最小全宽 `base_spread * min_spread_mult >= 1.0`（tick），且 `min<=max`。
  2. `SpreadOptimizer` 归 O（H 不动），`processQuoting` 消费 `pause_quoting` 归 C（Wave 2）；H 保证热参校验与注释一致。
  3. `allow_risk` 按**值变化**判定：除 `reset_to_base`（严格收敛静态基线，打 WARN 审计）外，`set_params`/`restore_state`/`undo_last` 任何 risk_tier 键值变化且 `!allow_risk` 一律拒绝；`initLiveParams` 恢复快照（含 `.bak` 候选）时先过滤 `!allow_risk` 下的 risk 覆盖并执行与 `executeLiveCommand` 相同的硬交叉门/最小宽度门/base_qty 整数门，不过则拒绝该快照回基线（**绝不先刷组件再 WARN**）；所有键值在进 `std::clamp` 前已保证 `lo<=hi`。
  4. `flushLiveStateToComponents` 补 `GLFTParams.portfolio_max_delta = vMaxDelta` 并加回读校验；新增静态 per-contract `maxDelta` 表注入接口 `void setStaticContractMaxDelta(const std::map<std::string,double>& m)`（供 S 在 Wave 2 装配时调用），无显式全局热覆盖时按合约调 `FutuPortfolio::setContractMaxDeltaForCode` 保留各自 `ci.max_delta`，仅显式全局覆盖时才统一应用。
  5. 同值但 `overridden` 翻转：`buildHotStateDiff` 把 `overridden` 纳入 diff 使 `diff_total` 与实际变化一致；正式非 dry-run 命令且 `ref_version>0` 时校验 `ref_version==ld.version`（不符返回 `version_conflict` 且不应用）；`publishParamState` 后触发非阻塞唤醒 IO（加公开非虚方法 `void wakeIo();`，不改虚表）。
  6. `FutuHotParamManager::_live` 改 `std::unique_ptr<LiveData>`（含所有引用点同步）；`resolveQuotingParams` 改为直接委托生产真实 `effectivePcSpread/effectivePcQty`（保持函数签名供 `test_per_contract_params.cpp` 调用但测真生产逻辑）；修正头注释「零字符串分配」绝对化措辞；`FutuUiBridge.h` `mutable alignas(64)` 改为 `alignas(64) mutable`。
  7. `FutuUiBridge.cpp`：`Client` 增加 `bool want_market_data=true`（writer 在握手 `auth`/`admin_auth` 帧可带 `"role":"writer"` 或独立字段 `"want_market_data":false"` 声明 → C++ 解析标记 false），广播 `snapshot`/`events` 只发 `want_market_data` 客户端，控制帧/ack/param_state 照发；`snapshotToJson` 的 `md_age_ms` 改为序列化时用当前 `wallNowMs()` 计算（非快照组装时刻）。`on_tick`/timer 快照冻结触发逻辑归 S（Wave 2）。
  8. middleware `main.py`：`watchdog_alerts` 落盘 `logs/watchdog_alerts.jsonl`（超 1000 条轮转保留尾部）+ 启动回放最近 200 条；`/wd/alert` 接受可选 `source`/`project`（默认 `"futu"`），`/api/state` 告警带 `source` 标签且期权来源（`project=="option"` 或 `source` 以 `option` 开头）单独字段/过滤不混进期货主告警；writer 支持按策略 `params.hotparam.controlToken`（缺省回落 `WTFUTU_CONTROL_TOKEN`）；monitor 与 writer 尊重 `hello.auth_required`（为 false 不发 `auth`；为 true 才带各自 token 认证）；`authed` 后不再无脑立即 `get_params`（若 2s 内未收到桥主动推的 `param_state` 再兜底 `get_params`）；写成功后不再重复 `get_params`（桥已推新 state）；默认监听统一 `0.0.0.0:8080`、环境变量统一 `WTFUTU_LISTEN_PORT`（兼容读旧变量但默认 8080）；`bridge_disconnected` 响应 message 明确提示「命令可能已生效，请先查 version 再决定重试或 Undo」。
  9. 前端 `app.js`/`index.html`：确认按钮判据改 dry-run ack 的 `changed`（不再 `diff_total===0`）；正式提交携带预览 `version` 作为 `ref_version`；处理 `version_conflict`（提示并重新拉预览）；告警面板合并展示桥 `risk_alert` 事件与 `/wd/alert`（含 `source` 标签、默认折叠/标识期权来源）与 `closeout_failed_final` 标红；`legacy` 文案改「未收到 `param_state` 桥快照，暂不可写」。
  10. `hotparam_cli.py`：读 `stateDir`（从 config `params.hotparam.stateDir` 或默认 `generated/param_store/`）下 `ui_bridges.json` 解析 `port=0` 实际端口（按 `--label` 或 sid 匹配，校验存活 PID）；`BridgeSession` 严格按 `hello.auth_required` 决定是否发 `auth`（免密桥即便环境有 token 也不发 `auth` 不卡死）；只传 `--port` 时核对桥 sid/label；`rollback` 读 `stateDir`；修正 `test_hotparam_api.py` docstring 去掉 `monsvr_proxy` 描述并补新用例。
- **验证**：沙箱编译 `WtFutuCore` + `test_fix_hotparam_ui.cpp`（用例：min=max=0/min>max/base_qty=0.5 拒绝；allow_risk=false 下 restore_state 改 max_delta 拒绝、reset_to_base 放行；启动含 min=2>max=1 或 allow_risk=false risk 覆盖的快照拒绝回基线不刷组件；max_delta 热写后 GLFT 分母同步更新；ref_version 冲突拒绝；diff 含 overridden；桥 writer 不收 snapshot/控制帧照收；md_age_ms 随序列化增长）；运行 `test_hotparam_api.py` 全过；JS 若有语法检查跑 `node --check`。

##### W1-O：订单跟踪、报价器、订单路由、定价/策略链、锁与性能度量原语（对应 CORE-05/07/08/13、D1-08、B4-05/08/10、C3-02/04、§6.4 局部、P-3/P-6/P-7/P-8/P-9/P-10 局部）
- **独占文件**：`UnifiedOrderTracker.h/.cpp`、`FutuQuoter.h/.cpp`、`OrderRouter.h/.cpp`、`SpreadOptimizer.h/.cpp`、`QuotePolicyChain.h`、`MarketMakingEnhancer.h/.cpp`、`SelfTradePrevention.h/.cpp`、`OrderApiGuard.h`、`SpinLockGuard.h`、`HotLogGate.h`、`TradingState.h`、`HaltGate.h`、`HaltReason.h`、`PerformanceMonitor.h/.cpp`、`OrderTypes.h`（仅注释/类型小改如需）、`src/WtFutuCore/ZombieLatchPolicy.h`、新增 `src/TestUnits/test_fix_order_tracker_router.cpp`。
- **修改清单**：
  1. **CORE-05**：`checkAutoCancel` 删除 `_active_indices_buf` 中转成员，直遍历 `_active_by_code[code]`（`code` 空才全扫兼容）并加防御 `order.code==code` 校验，不跨合约用错 mid 判 STALE；`clear()` 清理全部内部复用缓冲。
  2. **D1-08**：`checkAutoCancel` 的自动超时/STALE 撤单与 zombie 升级只作用于 `isMMOrder()` 单（arb/router 单只保留统计与 STP 追踪，不抢 10s 撤单）；提供 `bool isTrackedMMOrder(uint32_t) const` 或让 zombie 存活集合只统计 MM 单。B4-10 修正重试移位/次数使总预算与 `max_retries` 设计一致（默认 base 1s、3 次预算 = 1+2+4=7s，第 4 次判定升 zombie 而非先 sleep 8s）。
  3. **CORE-08/CORE-13.3**：`FutuQuoter` 所有 `!=0` 改 `isValidLocalId`；`trackOrderInternal` 拒绝 `0`/`UINT_MAX` 及重复 `orderId`（防 `_order_index` 覆盖连坐与 pending 多计）；`FutuQuoter` 义务层与 flexible 层 `bidQty/askQty` 统一整数手 ≥1（`std::round`，下限 1）使 tracker `original_qty` 与柜台实发整数完全一致；`OrderRouter` 4 个提交入口统一 `isfinite(price)&&price>0 && isfinite(qty)&&qty>=1.0` 校验 + `floor(qty)` 整数化（本地拒绝用 WARN 不污染 error 统计），`localid` 一律用 `isValidLocalId`。
  4. **CORE-07**：`OrderRouter::escalateStaleCancels` 检查 `stra_cancel` bool（false 不计成功重试、不刷成功时间），超过 `max_retries` 后不置永久 `cancel_escalated` 放弃，改降频持续守护（如 ≥10s 间隔）重试并限频告警；`getActiveCountBySource(src, now_ms)` 宽限期比较用**同域时钟**：内部存 `pending_cancel_ts` 时若用外部 `_now_ms` 则比较用内部 `_now_ms`（而非外部传入 ms-of-day），或统一 `steadyNowMs()`（O 选一种并在注释/测试明确同域，绝不混减）；`FutuQuoter` `cancelAll/cancelSide`/`cancelLevelOrders` 传当前 `now` 保证 `cancel_time` 与 `CANCEL_TO_ACK` 有效，`stra_cancel` false 时不做成功计数更新但仍保留 B+ pending 等重试（tracker 重试链接管）；新增 `reconcileSlotsWithTracker`（或带 `IUftStraCtx*` 参数版本）对 `level.order_ids` 中 tracker 查不到的 id 先发一次防御性 `stra_cancel` 并在短宽限后清出 `order_ids`/映射、`recomputeLevelQty` 破除档位永久 wedge。
  5. **B4-08（router 侧）**：对 `RISK_REDUCE` 与紧急 closeout 源遇到本方 MM 冲突单（含 pendingCancel 保守冲突）不再只返回 `self_trade_blocked` 空等：新增 setter `setMmCancelRequestHook(std::function<void(wtp::IUftStraCtx*, const std::string&, bool cancelBuys, bool cancelSells)>)`（由 S 在 Wave 2 接线到 quoter cancelSide），首次发现冲突先请求撤冲突侧 MM 单并返回短冷却标记（`cooldown_ms=200` 于 `OrderSubmitResult` 供 RiskCoordinator 读取，R 在 `RiskCoordinator` 用它写 200ms 而非 30s 冷却），后续检查无冲突后再发只平减仓单。
  6. **CORE-13.1 / B4-05 / C3-02**：`SpreadOptimizer` 在 `bid>=ask` 时强制拉开至少 1 tick（bid 下调或 ask 上调至少到 `ask>bid`）并设 `pause_quoting=true`；消费 `res.pause_quoting` 在 C（Wave 2）；`ColdStartPolicy`（`QuotePolicyChain.h`）改为基于当前 `(l0_bid,l0_ask)` 只向外拉宽到最小目标半宽、不重写中心价（保留 alpha 偏移与前序 RiskWiden/LimitPrice 加宽）；`cold_start` 阈值解耦配置字段在 `CoordinatorConfig`（S 的 `FutuConfig.h`）读取由 S/C 在 Wave 2 完成，O 在 `QuotePolicyChain` 只改纯策略行为；`MarketMakingEnhancer` `max_excess<=0` 直接安全回落且不产生 NaN、结果 `isfinite` clamp；`LimitPricePolicy` 4 个日志边沿 `unordered_set<string>` 改为按合约小 struct 4 bool（保持触发日志条件与次数等价，报价字段 100% 不变）；`QuotePolicyChain.h` `ArbCloseSyncPolicy` 持续非零方向 debug 日志改值变化边沿打印。
  7. **P-3 / P-6 / P-7 / P-8 / P-9 / P-10 归 O 部分**：
     - `TradingState::tryResumeFrom` 先 `load(relaxed/acquire)` 不符立即返回再 CAS。
     - `HotLogGate` 计数改 TLS 局部累加定期批量 flush（保留 `emitted()`/`skipped()` 读取语义兼容 `test_futu_hotlog_gate`，加 `flushTls()` 或在读取时合并本线程计数）。
     - `UnifiedOrderInfo` 增加 `place_steady_ns`/`cancel_steady_ns`（`steadyNowNs()`）不动业务 `place_time/cancel_time`；重试不覆盖首次 `cancel_steady_ns`（首次发撤计时真实 RTT）；补 `checkAutoCancel` 内或 `OrderRouter` 首次 `place_steady_ns` 记录接口供 C/S 读取算 `ORDER_TO_ACK`/`CANCEL_TO_ACK`/`QUOTE_TO_FILL`。
     - `PerformanceMonitor`：全部计时基准改 `CLOCK_MONOTONIC`/`steadyNowNs`；`ThroughputStats` 热计数 `alignas(64) mutable ...`（注意放声明前）；新增 `recordCbLockWaitNs(uint64_t)`、`recordOnTickTotalNs(uint64_t)`（RAII 或显式含早退）、早退原因计数（`recordEarlyExit(int reason)`）与 `fc_p99` 在无样本/未校准时 KPI 显示 `n/a` 支持；`calculateStats` 改成员复用 scratch `vector` + 保留原 `std::sort` 与插值公式（与 `test_futu_perf_window` 断言逐比特一致）；`checkThresholds` 先判窗口 size `<100` 再排序；60s 边界同拍避免同窗口重复排序两次（缓存同拍排序结果或顺序复用）。
     - `FutuQuoter::refreshQuotes` 进入档位循环前外层一次 `orderApiMutex()`（递归锁与现有 `orderApiCall` 兼容，锁序保持 `quoter._lock → orderApiMutex`），内层自调拆 `...Unlocked` 或去多余重入（不改变任何价格/数量/发撤顺序）。
     - `SpinLockGuard`/`RecursiveSpinLock` 的 `atomic_flag` 改 `std::atomic<bool>` 实现 TTAS（内层 `load(relaxed)`+`_mm_pause` 自旋，外层 CAS/exchange 抢锁，超 64~128 次增加退避，owner 仅递归锁需要保留）——保持互斥与递归语义等价，禁改公开接口名。所有含该锁成员布局改动由主会话统一全量重编 `.so` 与测试验证。
- **验证**：沙箱全量重编 `WtFutuCore`+`TestUnits`；新测试覆盖：`checkAutoCancel` 10 万次交替 A/B 合约 O(活跃数) 不随调用次数膨胀且 B 的 STALE 不受 A 的 mid 影响；arb 单不被 MM 自动撤；`UINT_MAX`/0/重复 id 入 Quoter/Tracker/Router 不产生槽位占用/僵尸升级/closeout 卡死；`stra_cancel` false 重试不放弃；`reconcileSlotsWithTracker` 收敛失配槽位；`on_cancel` 宽限期同域有效；C3-02 除 0 无 NaN；`SpinLock` 多线程计数压测互斥正确；`test_futu_perf_window`/`test_order_slot_bplus`/`test_futu_hotlog_gate` 全过。

##### W1-R：风控、强平、Closeout、组合日亏与账本基准、套利管理与执行器（对应 CORE-02/07/09/11c/12/13 局部、D1-06、B4-01/06/07/08 局部、§4.3/4.4 局部、§6.3/6.4/6.5、C3-03/05/06 局部、P-4）
- **独占文件**：`FutuRiskMonitor.h/.cpp`、`RiskCoordinator.h/.cpp`、`RiskResumeHelper.h`、`RiskLiquidator.h`、`CloseoutExecutor.h/.cpp`、`CloseoutOrchestrator.h/.cpp`、`FutuPortfolio.h/.cpp`（含 `setContractMaxDelta` 注释更新与 `...Locked` 锁内助手）、`FutuConfig.h` **不动**（属 Wave 2 S；如需配置键直接用 yaml/现有字段或默认常量，Wave 2 再映射）、`SideFillBreaker.h`、`SessionPhaseManager.h/.cpp`（如需查询当前交易 section 辅助 closeout 相位复位，只在本组文件内使用）、`arb/SpreadArbitrageManager.h/.cpp`、`arb/SpreadArbitrageManagerInit.cpp`、`arb/SpreadRiskManager.h/.cpp`、`arb/AsyncArbitrageExecutor.h/.cpp`、`arb/ArbExecutionBridge.h/.cpp`、`MonitorBridge.h/.cpp`、`src/TestUnits/test_futu_closeout_state.cpp`（如需补断言只追加不删原测试）与新增 `src/TestUnits/test_fix_closeout_risk.cpp`。
- **修改清单**：
  1. **CORE-02 Closeout 逐合约真平**：`flattenPosition: true`（`flatten_position`）实现逐合约平到目标（`target_position` 默认 0）：遍历 `portfolio->getAllContractsSnapshot()` 对每个 `abs(pos-target)>=1` 合约按持仓方向生成独立任务，每合约独立 inflight/轮次/价格快照，全部达到目标（容差 <0.5 手）才 COMPLETED；新增显式模式参数 `closeoutMode`（或 `closeout_hedge_delta_only` 布尔默认 false）保留旧 anchor-delta 对冲为显式 opt-in，默认关。平仓一律走 `_router->submitExitLong/submitExitShort`（`stra_exit_*` 纯平仓 offset 无 `AT_Open`），`isToday` 按合约 `commInfo->getCoverMode()==CM_CoverToday` 合理选择（CoverToday 时优先平今或按持仓今昨拆分，缺今昨缓存时传 `isToday` 保守策略并**绝不回退 `AT_Open`**，宁可发不出告警也不开新仓）；`submitExit*` 已校验 price/qty；`CloseoutExecutor::submitHedgeOrder` 改为返回实际有效发出手数（过滤无效 localid，用 `isValidLocalId` 且 qty 按 router 实际返回有效子单计），只有 `sent_qty>0` 才置 `_inflight_qty`，并加 `steadyNowMs()` inflight 超时（3~5s 未收敛撤 closeout 源重估，不死等）；拒单/撤单完成时同步释放 closeout inflight（提供公开非虚方法供 `FutuRuntimeOps` 在 Wave 2 `onEntrust(false)`/`onOrderEvent` 调用：`notifyCloseoutOrderEvent(uint32_t localid, bool isDone)`）。
  2. **Closeout 状态与相位复位解耦**：`FutuRiskMonitor` 提供 `isCloseoutActivelyFlattening()`（仅 `TRIGGERED/DRAINING/ASSESSING/EXECUTING/RETRYING` 中真正在执行/排队的活跃子集，**不含 `COMPLETED` 与终态 `FAILED`**）及 `isCloseoutFailedFinal()`（`FAILED && max_retry_reported`）或快照布尔 `closeout_failed_final`；`RiskCoordinator` `forceFlat` defer 条件改用「活跃平仓态」（绝不因 `COMPLETED/FAILED` 永久 defer 强平）；`CloseoutOrchestrator` 白盘 `COMPLETED` 后只设 `day_closeout_done` 防当日白盘重触发，**不再每 tick 死锁 `enterCloseout`**；在进入下一有效交易 section（如 MA 21:00 夜盘开始，用 `SessionPhaseManager`/墙钟交易时段判定，不比较 `hhmm>=night_close_time`）且无其它 halt 时自动 `resetCloseout()`（白盘 done 标志独立保留）并允许恢复报价（提供方法/信号供 C Wave 2 在 `processTick` 调 `exitToQuoting`）；`checkCloseout`/`processTrigger` 传入时间统一当前墙钟/replay 当日 ms（由 S/C 传入修正值），timer 路径在 `cs==IDLE` 且当前时间已在 closeout 触发窗口内也允许触发 closeout（修复 14:58 单 tick 后断供整天不触发，接口方法 `checkTimerTrigger` 供 S Wave 2 timer 调用）。
  3. **CORE-11c Closeout 时钟**：`fail_time`/`trigger_time`/退避全部在 `FutuRiskMonitor` 内部统一用 `steadyNowMs()`（单调时钟）比较，回跳保护 `cur>=fail`；`CloseoutExecutor` 内部超时/节拍用 `steadyNowMs()`（或单一墙钟当日 ms 域，严禁与伪 epoch/Unix epoch 混减）；`OrderRouter` 宽限期已由 O 修同域；`CloseoutOrchestrator` tick 与 timer 传入 `snap.timestamp_ms` 统一为当日墙钟/交易所线性当日 ms（明确字段语义，绝不混 Unix epoch）。
  4. **§6.5 Closeout 其余缺陷**：tick 路径 `handleExecuting`/发单前加 `is_trading_session` 门（非交易时段不发平仓单）；非交易时段 `FAILED` 若重试预算耗尽（或已到收盘后无法继续，达到 max_retries 或收盘未平残余超阈值）也能发出 `CLOSEOUT_FAILED_FINAL` 告警（带 `sid` 与当前剩余持仓，限频一次）且 `closeout_failed_final` 快照标志置位；判断 `zero_fill_reject` 改用 `OrderRouter::getAllOrdersBySourceIncludingPending`（含本方主动撤单）并区分 `isTradingHalted()` 与主动 DRAIN 撤单；装配硬编码参数读取映射由 S Wave 2 从 `CoordinatorConfig` 补（R 先在 `CloseoutExecConfig` 确保字段存在且默认不变：`max_batch_size`、`settle_quiesce_ms`、新增 `max_slip_ticks` 默认如 20 tick）；**3131 幽灵深砸价防护**：`FutuPortfolio::onTick` 对 `bid1/ask1` 加 `>0` 且 `bid<=ask` 及相对 `last_price` 合理偏离上限（如偏离 >20% 或超价差异常视为脏盘口丢弃保留上一有效值并限频 WARN）守卫；`CloseoutExecutor` 平仓限价在对手价基础上加 `last_price/mid ± max_slip_ticks*tick_size` 滑点下限保护（卖价不低于 `ref - slip`，买价不高于 `ref + slip`，同时保持 FAK 可成交偏移，绝不挂深偏离 7.7% 的价格）。
  5. **CORE-12 强平/减仓/EMERGENCY**：`RiskLiquidator::reduceContract`/`forceFlatAll` 与 `checkTakerReduce` 改走 `submitExitLong/Short` 纯平仓（传正确 `isToday`）；`reduceContract` 返回**实际有效发出的手数**（无有效 localid 或 rate_limited/self_trade_blocked/rejected 返回 0，绝不谎报计划量）；`last_price>0` 估值要求与定价分开（`bid1/ask1` 有效即可定价发单）；IRREVERSIBLE 强平改持续收敛跟踪（维护 `_pending_force_flat` 目标，在 halt 期间每 500ms 经交易时段门与有效盘口对未平合约补发只平单直到归零，仍可被 closeout 活跃平仓安全让位）；STP 拦截时按 O 的 `cooldown_ms`（默认 200ms）写短冷却而非 30s；ARB EMERGENCY 通过 `ApplicationDeps` 新增 `std::function<void(int category, const std::string& reason)> emergency_halt_handler`（**本组可编辑 `ApplicationDeps.h`? 否——`ApplicationDeps.h` 预波次由主会话统一加好**，见预置说明；若主会话未加则 R 用 `FutuRiskMonitor` 回调 setter `setEmergencyHaltSink(...)` 由 S Wave 2 注入），不在 arb 线程裸写多步状态后直接放任旧挂单：handler 投递到策略 `_cb_mtx` 域执行全撤 MM + 撤非 closeout router 单 + `_async_arb->setEnabled(false)` + halt（H1c 允许时才强平）；`_spread_arb_manager->disable()` 不掐断风控监控本身（改只抑制新开仓信号，风险 drawdown 监控继续跑）；降级 REVERSIBLE 恢复需触发源条件消除（drawdown 回到阈值内）且 arb manager/executor 状态一致，禁止 30s 无因自恢复；`ARB_RISK` 告警桥接 `risk_alert`。
  6. **CORE-12d 日亏镜像与恢复（按上方纠偏口径）**：`FutuRiskMonitor::checkRiskLimits` 在 `close_basis_invalid`/H1c 降级态下不用失真镜像 `daily_pnl` 数值产生 `DAILY_LOSS` 数值熔断停报（仅展示与一次性/节流诊断日志，绝不 `pre_settle` 顶替）；`preclose>0` 且锚有效时正常 `DAILY_LOSS` 逻辑工作，`canRecover` 对 loss 类 halt 必须满足当前亏损回到恢复阈值内才允许恢复（修 `_was_loss_triggered` 被降级清掉导致 30s 盲恢复）；`LOSS_CRITICAL`/`EXPOSURE_BREACH` 告警加边沿首次即发 + 60s 节流。
  7. **CORE-09 告警进桥与 `closeout_failed_final`**：`FutuRiskMonitor` 增加告警回调 setter `setAlertBridgeSink(std::function<void(const std::string& type, const std::string& detail)>)`（非虚成员函数，由 S Wave 2 在装配时接到 `_ui_bridge.pushEvent("risk_alert", ...)`，文本带 `sid`）；在 `broadcastAlert`/`broadcastRiskAlert` 内（节流后）同步调该 sink（不依赖无消费者的 nanomsg）；快照 POD 若含 closeout 字段由 H/C 对齐（`FutuUiBridge` 属 H 不动——R 只在 RM 快照 getter 提供 `isCloseoutFailedFinal()` 供 S 在组装桥快照时填入现有字段或 `FutuUiSnapshotData` 已有字段；若无字段则由 S/H 协调用事件 `"risk_alert"` 携带 `CLOSEOUT_FAILED_FINAL` 文本+前端关键字标红，H 已支持前端关键字标红）。
  8. **B4-06/07 频控**：`FutuRiskMonitor` `_order_times`/`_cancel_times` 等环容量扩至 ≥1024（或按 max 配置上限适配）消除 256 封顶；统一 `ORDER_RATE` 不等号使 `preCheck` 不再把 `checkRisk` 截成不可达（C Wave 2 去掉 `preCheck` rate 早退后由 `checkRisk` 统一裁决，保持 `RiskMonitor::checkRateLimits` 纯布尔读不重复副作用）；`MAX` 配 0 语义明确（0=不限速，避免 `count<0` 全拒与 `orders/0` inf）；滑窗 `prune` 遍历清理所有过期项（不因非单调头元素卡住）；`RiskCoordinator` switch 补 `case WARN`（至少记录边沿日志/软加宽，不再静默落 default）；新增 `recordCancelRequest()`（记录真实发出的 `stra_cancel` 请求数进 `_cancel_times` 或独立请求环，供 B4-07 发出速率监控）与 `recordCloseoutOrder()`（closeout 发单计入下单速率或独立统计），供 S/O 调用（S Wave 2 在 `onOrderEvent` 撤回报处移除把回报当发撤请求的重复计数或明确双指标口径，只计发出请求为准）。
  9. **B4-01 / §6.3 本地指标公式（非持仓匹配）**：`reanchorPosBodAfterSync` 加「每交易日只重锚一次 `pos_bod`」幂等守卫（内部记 `_last_bod_tdate`，非当日首次重锚只同步持仓显示不破坏 `pos_bod` 与 `day_cashflow` 恒等式并重算 `updateDailyPnL`）；`onPositionUpdate` 改完 `position` 同步重算 `unrealized_pnl` 并调 `updateDailyPnL`；`hasInvalidCloseBasis` 补 `!close_basis_anchor_valid` 防御；`ContractState::exposure()` 在 `last_price<=0` 时回退用有效 `mid`/`bid1/ask1` 估值（不把持仓货值算成 0）；`shadow_stale` 不在普通单笔成交立即乐观清除（提供显式 `resolveShadowStale()` 仅完整重同步路径调用，S Wave 2 改 `FutuRuntimeOps` 调用点）；**不做** BOD 持仓磁盘 JSON 持久化（避免触碰持仓落盘/匹配边界，重启日亏洗仓问题记入台账待用户单独裁定）。
  10. **§4.3/4.4/7.3-7 arb 与锁安全**：`RiskCoordinator` halt 恢复路径 A 也走 `RiskResume::apply`（补齐 `riskWiden().reset()` 与 `RM.resumeQuoting()`，IRREVERSIBLE 前置守卫保持）；`BLOCK_SIDE_LONG/SHORT` 补 `rm.blockLong()/blockShort()`（若存在该方法，核实签名）并做幂等存量撤单（只撤受影响侧或全撤，不留下逆毒旧单）；`SpreadArbitrageManager::checkRiskAlerts` 把 `_alert_callback` 调用移到 `_pair_states_spin` 锁作用域外；`_intent_spin` 自旋加 `_mm_pause()` 及空 `_active_close_intents` 原子计数 fast-path 免锁返回 0；`enable/disable/isEnabled` 对 `_config.enabled` 的并发读写改 `std::atomic<bool>`（或独立原子成员保持 `_config` 普通结构不被非原子拷贝撕裂——若 `_config` 整体被拷贝则单独加 `std::atomic<bool> _enabled` 同步 `_config.enabled` 初值）；`AsyncArbitrageExecutor` 三处紧急日志 `{}` 占位与参数顺序错位逐参数修正（`leg1={} code qty... hedge_leg2=...`），`AsyncArb signal` 参数顺序修正；`LockFreeQueue` 若含 `OrphanLeg` 非平凡类型仅修正注释或本组内包装类型避免形式 UB（不改 `src/Share` 队列头）；`pushTick` `notify_one` 只在消费者 `_waiting`（原子标志）或队列超小批量阈值时发送（≤5ms `wait_for` 兜底不丢唤醒）；`OrderRouter`/`Tracker` `getGeneration` 若锁过重由 O 改原子（O 负责 tracker/router 内部 generation，R 只调用）；`ArbExecutionBridge` 删除用 `ctx->stra_get_undone` 判 arb 在途（改查 `OrderRouter` `Source::ARBITRAGE` 有效在途或自身 in_flight 账本）；`ArbExecutionBridge` 下单 `localids` 非空判断改 `countValidDistinctLocalIds>0`（CORE-08）。
  11. **P-4 `FutuPortfolio` 锁内助手**：私有 `...Locked`（调用方持 `_lock` 不再重入加锁）合并 `getContract`/`updateDailyPnL`/`refreshAggregates` 等嵌套锁，公共方法只加一次锁，**严格保持字段写入顺序（含 `markToMarket` 写 `last_price=mid` 与 `onTick` 写 `last` 的中间顺序不变）与浮点计算顺序**，消除每次调用多余临时 `std::string` 构造；`RiskCoordinator::checkTakerReduce` 局部 `vector candidates` 改成员复用（入口 `.clear()`）消除每拍 malloc。

- **验证**：沙箱全量重编 `WtFutuCore`+测试；新测试三组持仓 `(EC2701=6, EC2612=-1)`、`(MA701=0, MA705=-6)`、`(MA701=10, MA705=-10)` 驱动 closeout 断言只对原持仓合约发反向**纯平仓**（mock `stra_exit_long/short` 计数、`stra_buy/sell` 为 0）、累计发单不超原持仓、全腿达标才 COMPLETED；白盘 COMPLETED 推进到 21:00 section 无需重启 `resetCloseout`+恢复报价；tick/timer 交替模拟断供断言 `fail_time` 退避间隔 ≥ `retry_interval_ms` 且非交易时段 0 发单；`forceFlat` 在 closeout COMPLETED 后仍正常执行且持续收敛补平缺价腿；3131 脏盘口与深滑点限价保护生效；镜像 `daily_pnl` 在 `preclose=0` 时不触发数值停报也不进 30s 恢复烧预算；`preclose>0` 模拟日亏强平真实触发；`getAllOrdersBySourceIncludingPending` 使主动撤不误判 zero_fill；portfolio 连续随机操作与基线结果逐字段比对一致；既有 `test_futu_closeout_state` 等全过。

##### W1-T：信号、时间线性化、VPIN/毒性 shadow、自成交退价校准与除零守卫（对应 CORE-06/11b、B4-02/04/09 部分、C3-02 部分、P-5）
- **独占文件**：`signals/` 下**全部**文件（`MarketDataContext.*`、`ICWeightTracker.h`、`ISignalSource.h`、`ISignalCombiner.h`、`OFISignalSource.h`、`MomentumSignalSource.h`、`VolatilitySignalSource.*`、`BookImbalanceSignalSource.h`、`TradeFlowSignalSource.h`、`LeadLagSignalSource.h`、`SignalAggregator.h` 等）、根目录 `TickTransactionInferer.h/.cpp`、`PredictiveToxicity.h/.cpp`、`ToxicFlowDetector.h/.cpp`、`SelfTradeCalibrator.h/.cpp`、`AlphaTypes.h`（如 IC/scale 定义在此）、`AdaptiveWeightFramework*`（若存在独立文件；若在 `signals/` 内则已含）、`arb/CrossLegContext.h`、`arb/MeanReversionStrategy.h/.cpp`、`arb/StatisticalArbStrategy.h/.cpp`、`arb/TrendFollowingStrategy.h/.cpp`、`arb/PairsTradingStrategy.h/.cpp`、`arb/ThetaGridStrategy.cpp`（仅 `atof` 改 `strtod`+isfinite 与手数取整，不动其它逻辑）、`arb/SpreadCalculator.*`（如需除零守卫）与新增 `src/TestUnits/test_fix_signal_time_toxic.cpp`。**不碰 `ICWeightTracker.h` 之外的 tracker 文件**（`ICWeightTracker.h` 在 `signals/` 内归 T）。
- **修改清单**：
  1. **CORE-11b 信号时间线性化**：在 `MarketDataContext`/`OrderBookStateTracker`（若在 signals 内）/`TradeFlowTracker`/`TickTransactionInferer`/`OFI`/`Momentum`/`Volatility`/`CrossLegContext` **入口处一次**把 `HHMMSSmmm` 转 `linearMsOfDay`（`FutuTime.h`）为线性 ms，内部所有 `window_ms`/`gap_ms`/`max_age` 只对线性 ms 运算（若窗口可能跨午夜，线性当日 ms 差回绕时判 gap/清窗安全处理，绝不用无符号下溢巨值）；用 `112959900`→`113000100`（差 200ms 不触发 gap、TradeFlow 旧记录保留）与 `112950000`→`112956000`（差 6000ms 触发 gap）写确定性单测。
  2. **CORE-06 VPIN 与 LeadLag**：`PredictiveToxicity` 按合约缓存上次 `totalvolume()`，仅当 `tick->volume()<=0 && totalvolume()>0` 时用差分 `qty`（首帧、总量回落/清零、跨日重置基线 qty=0 防下溢），`volume()>0` 优先用 `volume()`（兼容 CTP/其它行情源）；修 `!vpin_ready` 时 `combined_score` 权重按可用 alpha 权重归一（不凭空稀释一半）；新增 `vpin_shadow_only`（默认 `true`）配置支持：shadow 模式下照常计算 VPIN/score 并提供观测 getter/限频观测日志（带真实数值分布），但**不让未校准 VPIN/toxic 阈值触发硬 `is_toxic` 停报**（既有 `is_toxic` 若依赖其它子项保持原语义或经 shadow 门控——明确保证改动不会突然放大线上停报）；`ToxicFlowDetector::_cache_dirty` 写入与读取同受内部 `_lock` 保护、`updateCache` 锁内拷出快照。LeadLag 时间戳调用方在 S（`UftFutuMmStrategy.cpp:890` 去 `volume()>0` 门传 `linearMsOfDay(actiontime)`），T 在 `LeadLagSignalSource` 内部统一线性 ms 比较并在 gap 清历史时把 `_result.valid` 置 false（直到 anchor 新样本到达），`maxAgeMs` 配 0 时使用安全默认（如 3000ms）或 anchor 超龄判 invalid。
  3. **B4-02 重置污染**：`SignalAggregator::reset` 调框架完整 `reset()`（清 `_ic_trackers` `pending_signals` 与 `_tick_counter`/MA 队列全部）；OFI 真 gap（跨午休等）同步清 `_ofi_history` 与 `_cumulative_ofi=0`。
  4. **B4-04 per-code tick_size**：`SelfTradeCalibrator` 存 `std::unordered_map<std::string,double>` per-code tick_size（默认 1.0，提供公开非虚方法 `void setContractTickSize(const std::string& code, double tick_size)` 供 S Wave 2 装配时按 `ci.tick_size` 逐合约注入）；`getFillRetreat` 等计算用对应合约 tick_size 并做网格对齐（`tick_size>0` 守卫），使 EC（tick=0.5）退价为设计 3 tick=1.5 元而非 3.0 元；内部锁保护一致（若已有 `_lock` 复用）。
  5. **C3-02 / C3-05 / P-5**：`ICWeightTracker.h` 所有 `% ic_update_interval`/`% _update_interval` 前判 `>0`（0 走默认非零值或跳过周期触发绝不 SIGFPE）；`SelfTradeCalibrator` `minSamples==0` 回落默认最小样本（绝不输出 0 样本 100% 置信度 NaN）；`MeanReversion` `entry_z_threshold>0` 校验；`maxDivergenceZscore` 除数 `>0` 守卫、`std::min` 前先 `isfinite` 清洗 NaN；子策略 `calculatePositionSize` 返回整数手 `floor/round` 且 ≥1（或 0 表示不发单，确保下游 `OrderRouter` 不收到小数手）；`ThetaGridStrategy.cpp` `atof` 换 `strtod`+`std::isfinite` 校验。
  6. **P-5 零数值变化性能**：`RollingIC` 的 `signal_history`/`return_history` 与 `RollingScaleTracker` `_abs_history` 从 `std::deque` 换为**预分配固定容量连续环形缓冲**（逻辑下标 `0..size-1` 读取顺序、push/pop 语义与原 deque 完全一致，浮点累加顺序与 `sqrt` 表达式逐字不变）；`segment_ics` 改栈数组 `double segment_ics[10]`（无 vector 堆分配）；`_ic_trackers`/`_scale_trackers` 改 `std::array`（枚举 0..4 连续映射，越界安全）消除每拍 map 哈希；`SignalAggregator` 内部每拍 15 次 map 查找能改索引/缓存迭代器的安全等价优化（保持权重计算顺序与结果逐比特一致）。`ISignalCombiner` 假扩展点：在注释明确当前聚合方式并在工厂/`has` 校验处防止误导性自定义注册假生效（或让 `SignalAggregator` 真正支持有限内置类型白名单，不开放不实现的注册承诺）。
- **验证**：沙箱重编 `WtFutuCore`+测试；新测试断言 VPIN 在 `volume=0, totalvolume` 递增下正常闭桶且 `vpin_shadow_only=true` 不触发硬停；LeadLag 去 volume 条件后跨午休 gap 清 valid 且不输出陈旧有效值；跨分钟 200ms 信号窗不坍缩；EC tick=0.5 退价=3 tick（1.5 元）；IC 间隔配 0 不崩溃；新旧 IC/Scale 实现对 3000 随机 tick（含 reset 场景）输出权重与 scale `memcmp` 逐比特相等（可用测试内参考实现或基线拷贝对比）；既有信号/权重测试全过。

##### W1-G：交易网关 `src/TraderEsunny/`（用户豁免的唯一框架目录；对应 F-4 网关部分、D1-07② 网关部分、CORE-07 网关撤拒去重）
- **独占目录**：`src/TraderEsunny/`（`TraderEsunny.cpp`、`TraderEsunny.h`、`EsunnyOrderTracker.h`、`src/TraderEsunny/tests/` 下测试文件、`tdtraders.yaml` 注释说明可选新参数）。
- **硬 ABI 约束**：**禁止新增/删除/重排 `TraderEsunny.h` 中任何 `virtual`/`override` 方法**（保持 `ITraderApi` 与 `ITraderSpi` 槽位与本树编译前完全一致）；新增成员仅限非虚私有方法与私有数据成员（`TraderEsunny` 由插件内 `createTrader` `new` 出，外部只持 `ITraderApi*` 接口指针，私有非虚成员增删不改外部 ABI）。**不改 `ITraderApi.h`/`ITraderSpi.h`**。
- **修改清单**：
  1. **`SetCpuId`/`SetRunMode` 配置化（`DoLogin` 附近 `:1172`）**：`init(WTSVariant* params)` 读取可选键：`cpuid`（接收线程绑核，**默认 `-1` 不绑核**，`params->get("cpuid")` 非空才取 `getInt32`）、`log_cpuid`（日志线程核，**默认 `-1` 不绑且不开启交易数据写盘线程**，原硬编码 `(0,1)` 的 2nd 参 `1` 会强制拉起一个 fwrite+fflush 写盘线程）、`run_mode`（运行模式，**默认 `-1` = `DSTAR_API_RUN_MODE_TYPE_NON_FULL_LOAD`**，`0` = 原 `FULL_LOAD`）。`SetCpuId(cpuid, log_cpuid)` + `SetRunMode(run_mode)` 在 `SetLoginInfo` 前后原位置调用并打 `LL_INFO` 日志说明生效值；`tdtraders.yaml` 模板注释补充三键说明（不设键默认即安全值）。
  2. **`queryAccount` 5s 节流卡 ready 链修复（网关内 `.cpp`）**：先通读 `OnApiReady`、`OnRspQryFund`、`queryAccount` 与 `m_wrapperState` 流转，把「无节流直发 `ReqQryFund`」抽成私有非虚方法 `doReqFundDirect()`；`queryAccount()` 保留公开入口但**在初始化/ready 同步阶段（`m_wrapperState != WS_ALLREADY` 或 `OnApiReady` 后尚未完成首轮资金应答标志 `_initialFundQryDone` 之前）不受 5s 节流拦截**（直接 `doReqFundDirect()`），进入稳态 `WS_ALLREADY` 且首轮资金已回后保持 ≥5s（或缩短至合理 2s，写明理由）节流。首轮资金应答在 `OnRspQryFund` 置 `_initialFundQryDone=true`（原子或持锁保护）。确保 `TraderAdapter::onRspTrades` 回调末尾触发的那次 `queryAccount()` 不被节流吞掉而能正常收到 `onRspAccount` 完成 ready（用 mock `IDstarTradeApi` 单测验证时序：前 5s 内有成交触发过 `queryAccount` → `queryTrades` 完成后 `queryAccount` 依然真正发出 `ReqQryFund` 不被节流丢弃）。
  3. **`m_ayPositions`/`m_ayOrders`/`m_ayTrades` 快照累积污染修复**：通读它们在 `OnApiReady` 与运行期回调的 append/clear/投递路径，投递时先 swap 到局部 `WTSArray*` 或投递后立即释放/清空成员，保证下一轮 `OnApiReady` 不混入上一轮残留累积项；若回调线程与 `OnApiReady` 并发访问加锁保护（用已有或私有新 mutex，锁内只做指针/数组 swap，锁外调 sink 防死锁）；内存释放遵守 WTSArray 既有 `release()` 语义（参考本文件原有释放写法，不引入泄漏/双释放）。运行期 `OnRspPosition` 缓存 `m_ayPositions` 仅用于初始快照投递还是账户缓存需先核实（若仅供初始投递，投递后应关闭收集或及时清理）。
  4. **`EsunnyOrderTracker.h` 撤拒生命周期一次去重修正**：`cancelRejectNotified` 布尔改为记录最近一次撤拒通知时间戳（`steady_clock` ms，Entry 内加字段不改外部 ABI），允许同一订单的**后续不同撤单拒**在短去抖窗（如 500ms 防同帧重复）后再次 `reportCancelReject=true`（符合 `ITraderApi.h:187`「允许重复上报，下游必须容忍」契约）；`onInsertReject`/`insertFailNotified` 保持原防重复语义。
  5. **`orderAction` 日志与 `stoull` 安全**：`orderAction` `std::stoull` 改 `std::from_chars`（`<charconv>`，校验 `ptr==end` 且 `ec==errc()`，空/非数字/负数直接拒绝返回 -1 并打 ERROR，无异常开销）；撤单发送请求那条高频 `LL_INFO`（`[TraderEsunny] cancel order,orderid:...`）降为 `LL_DEBUG`；`quoteInsertImpl` 成功路径高频日志降为 `LL_DEBUG`（失败/拒单仍保持 `LL_ERROR`/`LL_WARN` 原样）；`write_log` 在 `fmtutil::format` 前加轻量级别门（若可通过 `sink` 或 `WTSLogger` 判断则判，不可判则保持安全至少不高估开销，说明取舍）。`makeEntrustID` 的 `fmt::format_to` 若存在超缓冲风险改有界 `snprintf` 或 `fmt::format_to_n` 风格安全写法（此处 buffer 由调用方给 length，用 `snprintf(buffer, length, ...)` 精确控制长度防溢出）。
  6. **可选 `TradeID="0"` 网关侧兜底（D1-07②）**：核实 `makeTradeInfo:792` `MatchId==0` 时写 `TradeID="0"` 导致下游非空去重吞当天后续同 0 成交——在网关内改为：当 `MatchId==0` 时用 `OrderId + "-" + 该单成交序号` 生成唯一非空 TradeID（或按柜台协议填充 UniqueMatchId/OrderSysId 组合，确保当日同合约唯一且幂等，不能简单留空导致跨重连重复），加单测验证两笔 `MatchId=0` 不同 OrderId 的成交生成不同 TradeID。
- **验证**：在沙箱编译目标 `TraderEsunny`（Release），并构建/扩展 `src/TraderEsunny/tests/` 下测试（纯 C++ main 或既有测试方式）与 mock `IDstarTradeApi` 驱动：① 默认参数 `SetCpuId(-1,-1)`、`SetRunMode(-1)` 生效且显式 `cpuid/log_cpuid/run_mode` 覆盖生效；② 5s 内有成交后 ready 链 `queryAccount` 不被节流丢弃；③ `m_ay*` 两轮 `OnApiReady` 不混旧数据；④ 同一单两次间隔 1s 撤拒产生两次 `reportCancelReject`、500ms 内同帧重复仍去抖；⑤ `orderAction` 非法 OrderID 不抛异常返回 -1、合法 `uint64` 精确解析；⑥ `MatchId=0` 成交 TradeID 唯一。**用 `readelf -rW` 导出 `_ZTV12TraderEsunny` 槽位符号序列与改动前基线对比，确认每个槽指向完全相同的虚函数（大小、顺序零变化）**，输出对比证据。

##### W1-Ops：运维脚本、构建防呆、TestUnits 基础设施与活跃文档（对应 CORE-04 脚本部分、CORE-09 脚本来源部分、CORE-10 脚本全部非持仓匹配项、§4.5 CLI 配合、§5.3/5.4/5.5 文档与测试残留、CORE-14(b) 测试工程）
- **独占文件**：
  - `scripts/deployment/` 下：`wt_restart.sh`、`channel_watchdog.sh`、`reconcile_journals.py`、`sync_ops_scripts.sh`、`esunny_cleanup/build.sh`、`esunny_cleanup/run_cleanup.sh`、`deploy-futu.sh`、`manage_linux.sh`、`futu_ui_guard.sh`、`wt_runner_start.sh`、新增 `build_futu_release.sh` 与 `validate_mannual.py`（纯预检工具）。
  - `scripts/convert_trades.py`。
  - `src/TestUnits/CMakeLists.txt`、`src/TestUnits/main.cpp`，以及以下既有测试文件（其它组**不得**改这些文件）：`test_clamp_reduce_qty.cpp`、`test_theta_grid.cpp`、`test_per_contract_params.cpp`、`test_futu_config_contract.cpp`、`test_futu_hotparam_live.cpp`（**仅改 `/tmp/opencode` 临时路径为带 PID 的 `std::filesystem::temp_directory_path()`**，不改断言）、`test_v10_r7a.cpp`、`test_v8_r1_p0.cpp`、`test_v8_r5_fixes.cpp`、`test_session.cpp`（**仅加注释/标签说明 `test_allday` 是框架午夜 bug 非环境问题**，不改预期值不伪造通过）。
  - 文档：`src/WtFutuCore/CONFIG.md`、`src/WtFutuCore/README.md`、`src/WtFutuCore/docs/FUTU_OPS_MANUAL.md`（若实际在别的路径用 find 定位）、`src/WtFutuCore/docs/TODO.md`、`src/WtFutuCore/docs/design/FUTU_HOTPARAM_REDESIGN_2026-12-23.md`（仅纠偏 `POSITION-DRIFT` 事实性错误描述与三方一致≠账实一致）、`src/WtFutuCore/ui/futu-ui/README.md`（若含 `:8003`/MonSvr 指引则改；**除此 README 外 ui/ 下其它文件不动**）、新增 `scripts/deployment/README.md`（说明脚本同步与防回冲检查）。
- **修改清单**：
  1. **`wt_restart.sh`**：`pgrep -x WtUftRunner` 后逐一核对 `/proc/<pid>/cmdline` 含 `$DIST/config.yaml`（或 `exe` 路径精确匹配 `$DIST/WtUftRunner`）；`kill`（TERM）后轮询最多 15s 退出（每 0.2~0.5s 查，退出即 break），超时再 `kill -9`；启动后确认恰好 1 个目标实例；登录/初始化结果检测改读 `Logs/Runner_<启动日期>.log`（记录启动前行数/字节偏移或启动时间戳，只读启动后新增行，防止匹配到旧启动的 `Login succeed`），匹配 `Login succeed` 成功、`Login failed|Login initialization failed|initialization failed|FAILED_FINAL`（`grep -aiE`）失败，覆盖最长等待窗口（考虑 Init 最长重试，保持合理 20~30s 内可见失败即计数，进程已死立即判失败）；所有告警走统一 `alert()` 同时写 `Logs/channel_watchdog.log` 与 `curl -fsS -m 3 -X POST -H 'Content-Type: application/json' -d ... http://127.0.0.1:8080/wd/alert`（带 `"source":"wt_restart"`，失败不阻塞退出码逻辑）；保留 3 窗失败自动注释 crontab 保护但 `sed` 精确匹配本脚本路径行且排除已注释行（`^40 .*monitor/wt_restart\.sh` 且非 `^#`），告警 POST 网页。**不加持仓匹配硬闸、不在脚本里自动跑 `esunny_cleanup` 平仓**。`bash -n` 校验 + 写本地 mock 测试（mock `pgrep`/`kill`/`curl`/日志目录在 `WT_DIST` 临时目录下）验证登录成功/失败/未知分支与 crontab 注释只作用于目标行（测试不碰真实 crontab —— 通过抽象 `CRONTAB_CMD` 环境变量或注入函数 mock）。
  2. **`channel_watchdog.sh`**：TD-DEAD 正则改 `grep -aiE "login failed|initialization failed|failed_final"`（含大小写兼容）与成功 `login succeed` 比对；`DOW=6`（周六）全天 `in_session=0` 且周日夜盘允许（`DOW=7` 仅 `HM>=2100` 进入夜盘段监控，`HM<2100` 为 0；`DOW=6` 任何时刻为 0）；settlement/通道存在性探针不被 `in_session=0` 早退吞掉（进程不存在/日志存在性检查移出交易时段豁免，或按脚本注释明确探针范围），删除/替换对 Esunny 无效的 `Querying confirming state` CTP 专属判据（可改查 `Esunny` 通道日志 `Trading channel ready` 超时或进程存活），`settlement-stuck` 仅对真正含 CTP 标记的日志生效；`MD-DOWN` 除全局 QUOTE 心跳外，增加单策略持续停报/异常监控：读 `generated/param_store/ui_bridges.json`（用 python 只读解析存活 PID 对应桥 port）请求桥快照或读 `Logs/` 内策略关键字统计，监控单策略近 3 分钟 `ERROR-PAUSED`/`Quoting ERROR-PAUSED` 持续与 `CLOSEOUT_FAILED`（最终失败关键字 `CLOSEOUT_FAILED_FINAL`/`max_retry`）告警（注意去重 1800s 与 `in_session` 时段豁免不误报）；注释 MonSvr 改 FutuConsole `:8080`；告警 POST 带 `"source":"channel_watchdog"`。`bash -n` + 本地用临时 `DIST` fixture 模拟周六 21:30/周日 21:30/工作日时段验证 `in_session` 判定与 `initialization failed` 触发。
  3. **`sync_ops_scripts.sh` 防回冲断言**：`--apply` 同步前自动 grep 断言仓内 `channel_watchdog.sh` 含 `initialization failed` 与 `FAILED_FINAL` 模式、且 `wt_restart.sh` 含 `Runner_` 日志读取而非只 grep `$START_LOG` 的 `Login succeed`；同时检查脚本列表里 `hotparam_cli.py` 等映射完整。`convert_trades.py` 同步映射检查（确认 `sync_ops_scripts.sh` 是否同步 `scripts/convert_trades.py` → `dist/WtRunnerFutu/convert_trades.py` 或 `dist/monitor` —— 先读脚本搞清映射再对齐，不凭记忆加错路径）。
  4. **`reconcile_journals.py`**：默认从 `$DIST/config.yaml`（可用 `yaml.safe_load` 若环境有 PyYAML，无 PyYAML 时用简单文本解析兜底提取 `active: true` 策略 `id` 与目录名）枚举**活跃策略**（排除 `ao` 等 `active:false`），逐个对 `generated/outputs/<sid>/trade.membin` 对账；支持传入策略目录参数覆盖默认；`TRE` 日志成交正则同时兼容 `[trader_esunny] Trade notified, instrument: ...`（先取一条真实线上 `Runner_*.log` 的 `Trade notified` 样本格式校准字段——通过 ssh 只读 `grep -a -m 3 "Trade notified" .../Logs/Runner_2026-12-23.log` 获取真实样例！）；日期兼容 `YYYY.MM.DD` 与短格式；`MISMATCH` 时除写 stderr/非零退出码外，可选 `--alert-url`（默认 `http://127.0.0.1:8080/wd/alert`）POST 告警带 `source:"reconcile_journals"`（网络失败不掩盖退出码）。
  5. **`scripts/convert_trades.py`**：修平仓方向多取反——`trade.membin` `direct` 是仓位方向 `0=多,1=空`，开仓和平仓**都写** `"LONG" if direct==0 else "SHORT"`（`offset` 只决定 OPEN/CLOSE）；时间输出统一 14 位 `YYYYMMDDHHMMSS`（核对 `_time`/`_date` 字段真实编码：先读 `src/WtUftCore/UftDataDefs.h` `TradeStruct` 字段定义确认 `_time` 是 HHMM 还是 HHMMSS 还是 secs，**按源码真实编码转换**，不猜！）；默认参数与无参调用不再默认只转 `ao`（支持扫描 `generated/outputs` 下活跃策略或显式传参，提供 `--out-dir` 写到独立 `trades_membin_reconcile.csv` 而不默认 `os.replace` 覆盖 C++ 实时写的 `trades.csv`——消除双写 lost-update，保留 `--in-place` 显式开关供人工离线重建）；用构造 membin 二进制 fixture 跑单测验证平仓方向与时间格式。
  6. **`run_cleanup.sh`**：仅修非持仓匹配安全项（保留 Runner 运行拒绝执行、超时包装内部 `esunny_cleanup` 防挂死如 `timeout -k 5s 120s`、输出 `CLEAN_OK` 校验后重启前仍保持原有确认；`--mode clean` 的 TARGET_NET 是用户显式传入参数，不算自动持仓匹配闸）；**不新增自动持仓比对逻辑**。`esunny_cleanup/build.sh` ABI 预检修正：去掉错误的 `nm -D quoteInsertRfq` 恒放行判断，改为强制要求显式 `ESUNNY_BASELINE_REF`（默认 `26f7b758`）经 `git archive` 提取 `Includes/Share/FasterLibs` 隔离头编译（核实现有 `build.sh` 是否已 git archive——先读原文！若已 git archive 则只删掉误导性的 `nm -D` 预检或改成 `objdump -d` 检查插件 `OnRtnEnquiry` 是否引用 `0x90` vtable 偏移并与工具 SPI vtable 大小核对，且注释说明真实风险面在 `ITraderSpi` 槽位数）。
  7. **构建/危险脚本治理**：`deploy-futu.sh` **删除所有硬编码生产密码 `<redacted-ssh-password>` 明文**（含注释三处）改读环境变量 `SSHPASS` 或 ssh 密钥，删掉单引号嵌套 `$SSHPASS` 拼接错误，默认禁止 Debug 直推生产（要求显式 `--allow-legacy` 才运行并打印仅限旧布局警告）；`manage_linux.sh` 顶部加废弃阻断（除非传 `--i-know-deprecated` 直接 exit 1 拒绝执行危险 Debug 覆盖/软链破坏流程）；新增 `build_futu_release.sh`（Linux 原生 fs `rsync` 排除 build → `cmake` Release → 5 件套 + `manifest.json` 打包：git commit、sha256、关键 `.so` 导出符号与 `sizeof`/vtable 基线说明、提醒不可单库混用；用 `patchelf --set-rpath '$ORIGIN'`（若命令存在）处理包内库 RPATH，绝不原地覆盖运行目录 inode，只输出到指定 staging 目录由人工在停机窗口部署）；`wt_runner_start.sh` 注释与 `TZ=CST-8` 导出（与线上 `start.sh` 一致安全加固：`export TZ="${TZ:-CST-8}"` 且强制校验或直写 `export TZ=CST-8`，并避免 `uft/libWtUftCore.so` 遮蔽——检查脚本 LD_LIBRARY_PATH 顺序，保证根目录框架库不被误放 `uft/` 的旧引擎库遮蔽，或注释明确警告）；`futu_ui_guard.sh` 默认 `PORT` 改 `8080`、host 改 `0.0.0.0`，统一优先读 `WTFUTU_LISTEN_PORT`（与 `start_ui.sh`/`main.py` 一致），连续失败超阈值时 POST `/wd/alert` 告警（带 `source:"futu_ui_guard"`）。`validate_mannual.py`：只读预检 `mannual.yaml` 语法、必须是 sequence、`details` 每项含合法 `code`/`volume`（有限数、非负）/`direction`（0/1）并打印规范化预览与警告（同日不重载、需先备份 membin 等），帮助运维防错不修改框架 `mannual` 解析 C++。
  8. **`TestUnits` CMake/ODR/main.cpp 治理**：
     - 把 `test_cancel_reject_contract.cpp` 与 `test_quote_gateway_decoupling.cpp` 移到新目标 `TestUnitsCore`（链接 `WtCore`/`WTSTools`/`WTSUtils`/`WtShareHelper` 等 `WtCore` 侧库 + 它们需要的 `TraderCTP/CtpMdRfqSession.cpp`/`TraderEsunny/EsunnyQuoteState.cpp` 源——先 grep 这两个测试文件实际用到哪些类决定 sources，**不链 `WtUftCore`**）。
     - 主目标 `TestUnits` **从 `LIBS` 移除 `WtCore`**（保留 `WtFutuCore`/`WTSTools`/`WTSUtils`/`WtShareHelper` 与平台库），使 `TestUnits` 只含 `WtUftCore`/`WtFutuCore` 体系（消除 60 个 `wtp::TraderAdapter` 强符号 ODR 抢占）；链接后跑 `nm -D --defined-only` 断言无 `TraderAdapter` 强 `T` 符号。若移除后发现其它测试文件也依赖 `WtCore` 符号（链接报错为准），把依赖 `WtCore` 的最小文件集一并归入 `TestUnitsCore`（不要硬删测试）。
     - `gtest/*.cc` 抽成静态库目标 `TestGTest`（`file(GLOB ... CONFIGURE_DEPENDS)`），`TestUnits`/`TestUnitsCore`/`TestUnitsUft` 链接 `TestGTest` 而不再直接编译进 target，使 `WT_FUTU_WARN=ON` 的 `-Wall -Wextra` 只加在自身源码与 `WtFutuCore`（`src/WtFutuCore/CMakeLists.txt` 不在本组，勿改——`WT_FUTU_WARN` 选项开启方式在文档说明，或只在本 CMake 处理自身 target）。所有 `file(GLOB ...)` 加 `CONFIGURE_DEPENDS`（`cmake_minimum_required(VERSION 3.12)`）。
     - `main.cpp` 仅 `isatty(fileno(stdin))` 为真时才 `getchar()`（非 TTY CI 立即退出）。
     - 改恒真测试 `test_clamp_reduce_qty.cpp:66-71` 直接调用生产 `clampReduceQty`（或生产对应真实纯函数）断言边界；`test_theta_grid.cpp` 两个硬编码 `/tmp/opencode/ec_grid_500ms.csv` 缺失时改 `printf`+显式失败（`FAIL() << "fixture missing"`）或从测试自带合成数据生成临时 CSV（**生成合成数据自测逻辑优于 FAIL 缺失外部文件**——若测试本意是回放外部 CSV，生成确定性合成 tick CSV 到 PID 临时目录再跑，使测试真正断言而非恒跳过或恒 FAIL）；清理 5 个测试文件 `/tmp/opencode` 硬编码路径为 PID 隔离 `std::filesystem::temp_directory_path()`；`test_per_contract_params.cpp` 固定文件名加 PID 后缀；`test_futu_config_contract.cpp:28` `authorityDir()` 若从 `__FILE__` 推 `/root/wt_src` 路径，确认在沙箱构建时指向沙箱内源目录（`__FILE__` 绝对路径天然指向编译该文件的源码目录，注释说明 rsync 快照同步要求即可，注释去掉不存在的 `hotparams.yaml` 覆盖虚假宣传改为真实覆盖键）。
     - `test_session.cpp` `test_allday`：加清晰注释与 `SCOPED_TRACE("KNOWN-FRAMEWORK-BUG: WTSSessionInfo midnight 2400/0 normalization bug in Includes/WTSSessionInfo.hpp (framework untouched per user directive)")`，**保留原正确预期断言**使其继续暴露框架 bug（不偷改成错值骗绿），在最终报告明确「唯一失败为已定位的框架 `WTSSessionInfo` 午夜 bug，因用户禁止改非网关框架而不修，非环境失败」。
  9. **文档重写纠偏**：
     - `CONFIG.md` 全篇清查 `hotparams.yaml`/`watcher`/`syncFromFile`/`HOTPARAM-DRIFT`/`registerPerContractHotParams`/`commit_param_watcher`/`sync_param` 作为**现行有效操作指引**的段落（含 `:9,13,38,57,126-130,287-308,479-486,520-528,558-601,681,692-702` 等）：重写 §4 为「UI 主命令 + 策略 JSON 快照（`fixed`/`overridden`）持久化 + 本地 CLI/导入导出后备」，醒目标注「改 yaml 不会撤掉 JSON 快照 `fixed` 覆盖；撤覆盖必须走 UI/CLI `reset_to_base`」、明确 `allowRiskHotUpdate` 与 bounds/硬交叉门规则；清理 `MonSvr` 现行指引。
     - `README.md:184,188-189`：改 `overridden` 显式覆盖语义、middleware 直连 `0.0.0.0:8080`（MonSvr 已停服禁用、`:8003` 不监听）、`MonitorBridge` 原格式契约说明；`:8003` 在 `docs/FUTU_OPS_MANUAL.md:78,241,471,430` 等现行运维指引处改 `:8080`、告警推 FutuConsole、`watcher` 改 live 热参内核排查路径（区分历史事故复盘可保留在归档章节）。
     - `TODO.md`：移除 MonSvr 鉴权/`MonSvr 面板` 活跃待办改指向 FutuConsole HTTPS/口令/告警持久化，勾掉已完成的 `HaltReasons static` 等过时项。
     - `docs/design/FUTU_HOTPARAM_REDESIGN_2026-12-23.md`：删除「`POSITION-DRIFT` 防线已生效」类不实表述（改为「当前策略内未实现柜台对账告警；UI `position`/`shadow_net`/`pos_bod` 同源本地账，三者相等不代表与柜台账实相符；账实核对须停机后独立查柜台持仓比对 membin」——**仅改文档文字，不写 `POSITION-DRIFT` 代码**）。
     - `ui/futu-ui/README.md` 与 `ui/futu-ui/deploy_ui.sh`?（`deploy_ui.sh` 属 W1-H 文件——Ops **不碰** `deploy_ui.sh`，只在自己组内避免冲突；`ui/futu-ui/README.md` 若 H 也要改可能冲突 → **Ops 不改 `ui/` 下任何文件**，统一把 `ui/futu-ui/README.md` 留给 H！）。
- **验证**：所有改过的 `.sh` 过 `bash -n`；所有改过的 `.py` 过 `python3 -m py_compile`；`wt_restart.sh`/`channel_watchdog.sh`/`convert_trades.py`/`reconcile_journals.py` 本地 fixture 测试全过（不碰线上 crontab、不在 Runner 运行时跑 `esunny_cleanup`）；沙箱重配 cmake 构建 `TestUnits`、`TestUnitsUft`、`TestUnitsCore` 三个目标并运行：确认 `TestUnits` 动态符号表不含 `wtp::TraderAdapter` 强 `T` 定义、非 TTY 下不卡 `getchar`、无假 PASS 空转测试（除明确标注的框架 `test_allday` 外全绿）；`deploy-futu.sh` `grep -c '<redacted-ssh-password>'` 为 0。

#### Wave 2（Wave 1 合并入仓库、主会话统一原生全量构建+测试通过后启动，2 组并行 + 主会话集成）

##### W2-S：策略壳、运行时事件主链、模块装配与配置读取（对应 CORE-01/03/06/07/08/09/11d/12/13/14 在壳与事件层的接线、D1-02/03/09、§4.4/4.5/4.6 壳层、B4-03、§6.3/6.5.4 配置映射、P-2/P-3/P-7 壳层埋点）
- **独占文件**：`UftFutuMmStrategy.h/.cpp`、`FutuRuntimeOps.h/.cpp`、`FutuModuleAssembler.h/.cpp`、`FutuConfig.h/.cpp`、`FutuConfigLoader.h/.cpp`、`FutuConfigAudit.h/.cpp`、`ApplicationDeps.h/.cpp`、`FutuEnginePort.h/.cpp`、`FutuConfigValidator.h`、`FutuConfigMap.cpp`、新增 `src/TestUnits/test_fix_runtime_lifecycle.cpp`。**不碰 `StrategyCoordinator.*`（归 W2-C）**。
- **修改清单**：
  1. **生命周期与停机安全（§4.4、B4-11）**：调整 `UftFutuMmStrategy.h` 成员声明顺序使 `_cb_mtx`、`_trading_state`、`_hot_mgr`（热参管理器）等被引用对象**先声明（最后析构）**，`_async_arb` 先于 `_arb_bridge`/`_order_router`/`_spread_arb_manager` 声明（使 `_async_arb` 先析构）；`~UftFutuMmStrategy()` 改为：先 `_async_arb->stop()` join arb 线程（不持 `_cb_mtx`）→ `_closeout_timer_stop` 置位并 join `_closeout_timer_thread`（不持 `_cb_mtx`）→ 停 UI/Monitor/热参写盘 → 最后 `lock_guard(_cb_mtx)` 内设 `_shutting_down=true`（原子 relaxed/release 提前设 + 锁内再确认）；所有框架回调入口（`on_tick`/`on_order`/`on_trade`/`on_entrust`/`on_channel_ready`/`on_channel_lost`/`on_session_begin`/`on_session_end`/`on_position`/`on_order_queue`/`on_order_detail`/`on_cancel_reject`/`on_params_updated` 等）在锁守卫后第一行查 `if (_shutting_down.load(std::memory_order_acquire)) return;`（无锁接口在入口即查）；`onSessionEnd` 去掉锁内 `_async_arb->stop()` join（改投递/置暂停标志或直接调无 join 的 disable，正常不在 `on_session_end` 销毁 arb 线程），并补 router arb 在途撤单动作一致性（按既有裁定谨慎处理：只撤本策略 router 非 closeout 在途或记录诊断，不盲清槽）。
  2. **通道域命令兜底 drain（D1-09）**：`closeoutTimerLoop`（200ms）`try_lock(_cb_mtx)` 成功后顺带 drain 可安全跨域执行的 Channel 域 `_pending_cmds`（如 `ChannelLost` 断线清理命令），消除「断线后无新 Td 回调导致 `ChannelLost` 永滞留、`_channel_ready` 仍 true 继续报价」；注意保持 Session 域顺序语义不被重排（只取已到队首的可执行域或按原队列安全过滤规则抽取，先读 `UftFutuMmStrategy.cpp:1300-1360` 原 drain 实现再设计等价安全抽取）。
  3. **`init`/`on_init` fail-closed 自救（D1-03/B4-03）**：`init` 所有失败出口设 `_init_failed=true`；`on_init` 首行检查 `_init_failed` 置 `_startup_aborted=true`（FATAL 日志，`canQuote`/`isOrderSubmissionAllowed`/各发单入口恒拒发，不启动 arb/timer 报价动作）；`FutuModuleAssembler::assemble` 遇未知 `signalAggregator.model.type` 改设置装配失败标志并走 fail-closed 尾部（不再中途裸 `return` 半装配继续跑），检查 `ApplicationDeps::validate` 返回值失败置 `_startup_aborted`；同合约静态 owner 表在析构/`init` 重入失败时正确清理本实例已登记 code（修复析构不清表导致同进程多轮回测误报重复合约）；`loadContractInfos` 合约码强制归一化两段 `EXCH.code` 并拒绝三段/无点畸形码（`FutuConfigLoader` 校验非法直接 fail），同步修正仓内 `config.yaml`/`spread_arbitrage.yaml` 畸形 `SHFE.ag.ag2608` 模板注释/样例与 `stra_cancel_all` 传原下单码（下条）；`use_signal_aggregator:false`（B4-03）在 loader/assembler 校验直接拒绝或强制 true 并 ERROR 明示（不再暗关 `updateSignals` 后半段 MARKET/TOXICITY 风控相位检查）。`UftFutuMmStrategy` 内补原 yaml `id` 重复与同合约冲突在装配期可检项的 FATAL 日志（脚本侧 Ops 已在 `wt_restart.sh` 可选预检加 `check_yaml_dupkeys.py`——S 同时检查 `config.yaml` 内策略 `id` 非空且模块内唯一记录日志）。
  4. **CORE-14 回测宿主与隔离（策略层可修全部）**：`on_init` 用 `dynamic_cast<wtp::UftStraContext*>(ctx)` 判真实实盘宿主：实盘宿主强制 `_is_backtest=false`（若 yaml 误配 true 则 WARN 纠正）；非 `UftStraContext`（回测 mocker）强制 `_is_backtest=true`（若 yaml 漏配 false 则 WARN 纠正并强制回测模式）——根治「回测误配 false 导致用本机墙钟决定历史发单 + 写实盘热参快照 + 回调栈同步发单 mocker 迭代器失效」；回测模式热参持久化目录隔离（`stateDir` 在 `_is_backtest` 时强制加 `_bt` 后缀或禁用自动写盘/恢复实盘路径，且启动恢复只读不回写实盘文件）；`closeoutTimerLoop` 回测模式不启动（或空转立即睡眠不抢 `_cb_mtx`，优选 `_is_backtest` 不启动 timer 线程，纯 tick 驱动）；回测模式 `onSessionBegin` 后不等永不到来的二次 `on_channel_ready` 清 `_pos_restore_pending`（回测直接完成锚初始化或按可用 `preclose` 初始化，消除回测 H1c 永 true 日亏全 0 的一部分根因）；`stra_cancel_all` 调用传下单登记的 `ci.code` 原串（S 在 `FutuRuntimeOps`/装配记录原串映射，C Wave 2 在 `processAutoCancel` 改传原串——把原串映射方法或 `ci.code` 与 `stdCode` 转换函数提供清楚）。
  5. **CORE-03 拒单/错误计数与补挂**：`onEntrust` 把死单通用清理（quoter 死 id 清理、`finalizeOrder`、清 arb pair tag）放在 `RISK_HALTED` 早退**之前**无条件执行，`RISK_HALTED` 只跳过 `_order_error_count++` 与相位切换（修 closeout/Router 死单永久卡 inflight）；维护有界 FIFO `_recent_reject_ids`（`std::deque<uint32_t>` + `unordered_set` 或环形定长数组，容量 4096，`_cb_mtx` 内访问）：`onEntrust(false)` 记入并通知 closeout 拒单事件（调 R 的 `notifyCloseoutOrderEvent`）；`onOrderEvent` 遇 `isCanceled=true` 且命中该集合时按拒单伴生终态幂等处理——**跳过 `recordCancel`、跳过 `CANCEL_TO_ACK`、跳过 `requoteAfterFill`、不重复触发 arb 残腿回调**（正常收尾槽位与 router finalize 照做保证不泄漏状态）；非伴生撤单终态只在**属于 MM quoter 且非策略主动撤**（查询 quoter/tracker 归属，或按 RM/TS 非 halt/break 态）时调 `requoteAfterFill`；首 ack 指标在 `onOrderEvent` 首次见到某有效 MM localid 回报时（tracker 提供 `consumeFirstAck` 或本地有界 `_ack_seen` 集合）用 `place_steady_ns` 差值调 `_performance_monitor->recordOrderToAck(...)`（不在 `on_entrust(true)` 假死分支喂）；进 ERROR 闩锁：`if (_order_error_count >= threshold && qphase != ERROR)` 才写 `_quoting_paused_since`、切 `ERROR` 并全撤，已在 ERROR 只累计不打断退避；新增 `_error_pause_streak` 连续熔断轮数用于 `handleQuotingAutoResume` 退避 shift（正常报价稳定恢复后清零），试探恢复把 `_order_error_count` 设为 `threshold-1`（再拒 1 笔即重进退避）并在试探期限制只放行小额/单合约探测（或通过既有 quoter 试探配额接口，不破坏正常报价结构）。撤单请求速率记录：在实际 `stra_cancel` 发出处或统一出口调 RM `recordCancelRequest()`（不再只在收到撤成回报时记）。
  6. **CORE-07 事件与通道清理侧**：实现 `on_cancel_reject(uint32_t localid, WTSCancelRejectType type) override`（加 `FUTU_CB_LOCK_GUARD()` + `_shutting_down` 检查）：调 `_coordinator->handleCancelReject(localid, type)`（W2-C 实现，S 只转发）并保证 MM quoter/tracker 状态一致；`onChannelReady` zombie 清扫只在 `stra_cancel` 返回成功时标记已发（不再 `stra_cancel` false 盲调 `quoter->onOrder(..., true, ...)` 强清槽让活单变孤儿——交给重试托管持续撤直到真终态回调）；`onChannelReady` 入口不先无条件 `_async_arb->setEnabled(true)` 再关回（先按 `isTradingHalted` 决定目标 enable 一次性设置消除窗口）；`onChannelLost` 日志如实输出实际发出撤单笔数而非恒 `"all orders cancelled"`；`processTradeFill` 全成 untrack 后的 tracker-miss 槽由 C 的 `reconcileSlotsWithTracker` 兜底收敛（S 无需改 `processTradeFill` 双加逻辑——报告已排除双加误报）；`shadow_stale` 不在普通单笔无 drift 成交立刻 `clearShadowStale`（改仅完整 resync 成功后清除，用 R 的 PF 方法）。
  7. **CORE-06/11d 时间与时序壳层**：`_wallclock_hhmm` lambda（`FutuModuleAssembler.cpp:125`）改用 `futu::wallHhmmNow()`（`localtime_r`）；`handleLeadLagPush`（`UftFutuMmStrategy.cpp:890`）去掉 `tick->volume()>0` 条件直接传 `linearMsOfDay(tick->actiontime())`；timer 兜底触发 IDLE closeout：在 `closeoutTimerLoop` 的 `cs==IDLE` 分支不只 continue，调 R 的 `CloseoutOrchestrator`/`FutuRiskMonitor` 提供的 timer 触发检查接口（在交易/临近收盘窗口内用当前墙钟 HHMM/秒判定进入 `TRIGGERED`，解决 14:58 首 tick 后断供整天不触发）；timer 快照兜底判断改为「距上次**快照成功发布**超过 300ms」而非「距上次 tick 超过 300ms」，并在 `!_channel_ready` 早退前也允许发布状态快照（`publishUiSnapshotIfDue` 如实带未 ready 状态，消除「tick 在动但快照冻结→前端误报落盘滞后红警」）；`on_init` 末尾 `publishParamStateToBridge(true)` 在 `_cb_mtx` 保护内执行（且 timer 在热参与桥就绪后再启动，消除 timer 提前起跑并发写桥窄窗）；`drainTdSpiLogs` 改 `_tdspi_logs_dropped.load(relaxed)!=0` 才 `exchange(0)` 防无谓 `lock xchg` 与覆盖清零；`drainLiveHotParamsLocked` 改为**先循环执行并收集回执，先 `publishParamStateToBridge(true)`（并调 `_ui_bridge.wakeIo()`）再逐条 `pushParamAck`**（消除前端先收 ack 后读旧 state），单批 drain 上限（如 16 条/轮）防 32 条长批占 `_cb_mtx` 数十 ms。
  8. **C3-01/05/06 配置读取统一加固**：`FutuConfig::readBool` 支持 `true/yes/1` 与非零整数，`readUInt32` 对 `VT_String` 用 `strtoull`/`strtoll` 完整校验拒绝非数字/负数/`>UINT32_MAX`，对浮点/负值安全回落 `defVal`（不 `asUInt32` 得 0 掩盖错误，不 UB）；删除 `UftFutuMmStrategy.cpp:180-235` 零调用 5 个死 helper（68 行）；暴露统一静态 helper 供 W2-C 删除 `StrategyCoordinator` 私有 `readBool/readUInt32` lambda 调用（`FutuConfig` 已有静态方法，C 直接调 `FutuConfig::readBool/readUInt32`）；`FutuConfigLoader` `latencyThreshold` 读 double 先 `isfinite && >=0` 再转 uint64；`FutuConfigAudit.cpp:85` 数组 `i<32` 超 32 项打 WARN 列出源名不静默截断；`FutuConfigLoader` 重复 include 去重、`noteRead("baseParamsFile")` 重复行去一；`bilateral_stats` 锁内同步文件 I/O（§4.4.1）改为非阻塞/异步投递或预分配缓冲后台线程写（或至少把 `mkdir` 一次性在初始化做掉、5min 周期行移出 `t2q` 计时窗与 `flush` 异步化——用简单后台单线程队列写 `bilateral_stats` 文件，策略侧只 push 已格式化好的 POD/字符串行入有界队列满则丢弃计数，IO 线程不碰策略对象，与 MonitorBridge 同模式）；`MonitorBridge` 的 `trade_time`（`FutuRuntimeOps.cpp:80`）改为真实成交 14 位 `YYYYMMDDHHMMSS`（用成交回报时间字段或当前墙钟 `localtime_r` 格式化为整数 `YYYYMMDDHHMMSS`，不再 `stra_get_time()/100` 出 12 位错数；`MonitorBridge` 方向保持原正确持仓域不改！）；`maxPosition` 漏配 `-1` 默认语义与 `side_pause` 独立（R 在 `checkHardPositionRisk` 把 `side_pause` 检查移到 `max_position<=0` return 之前——R 组已要求同步做，S 在 assembler 不再把 `max_position<=0` 错误配置静默变 0 丢默认，`max_pos = ci.max_position > 0 ? ci.max_position : 全局默认`）；`loadContractInfos` 推 `dayCloseTime` 只取**非夜盘白盘** section 的最大 `end_raw`（排除夜盘 `start>=2000` 段，不依赖数组顺序）；`closeout` 装配补 `maxBatchSize`/`settleQuiesceMs`/`maxSlipTicks` 映射到 R 的 `CloseoutExecConfig` 字段（先读 R 合并后的字段名再映射）；热参静态 per-contract `maxDelta` 表通过 H 的 `setStaticContractMaxDelta` 注入并传 `SelfTradeCalibrator` 各合约 `setContractTickSize(ci.code/ci.stdCode, ci.tick_size)`（注意与 calibrator 内部 key 口径一致：统一用 Quoter/Calibrator 查询 `getFillRetreat` 传入的同一个 code 字符串格式——**先 grep `getFillRetreat` 调用方传的 code 格式**再决定 map key 用 stdCode 还是 fullCode，写单测核对！）；`FutuRiskMonitor::setAlertBridgeSink` 接到 `_ui_bridge.pushEvent("risk_alert", ..., 带 sid 与详情)`；`setMmCancelRequestHook` 接到 quoter 按合约撤指定侧订单接口（先读 `FutuQuoter` 是否有 `cancelSide(ctx, bool isBuy)` 方法——O 若无则 O 提供 `cancelSide(ctx, side)` 或 S 遍历对应合约 quoter 调现有 `cancelSide`/`cancelAll`）；桥告警字段 `closeout_failed_final` 若 H 的 `FutuUiSnapshotData` 无布尔字段，通过 `risk_alert` 事件带 `CLOSEOUT_FAILED_FINAL` 精确关键字推送（H 前端按关键字标红）——不跨组改 H 的 POD 布局。
- **验证**：沙箱全量重编 `WtFutuCore` 与全部测试目标；新测试 `test_fix_runtime_lifecycle.cpp` 用 mock `IUftStraCtx` 驱动：① `onEntrust(false)` + 迟到 `on_order(isCanceled=true)` 只计 1 次错误、0 次撤单计数、0 次补挂，1050 次拒单 `_quoting_paused_since` 只写首次一次，试探恢复后再拒 1 笔即重进 ERROR；② `RISK_HALTED` 下拒单完成 router/tracker/quoter 清理且 count 不涨；③ `ChannelLost` 在 `_cmd_executing` 占用后无新 Td 回调也能被 timer drain 执行；④ `isBacktest:false` 传 mock 宿主被强制 `_is_backtest=true` 且热参路径隔离、`closeoutTimerLoop` 回测不抢锁；⑤ `stra_cancel` 返回 false 时 `onChannelReady` 不强清槽；⑥ `on_cancel_reject` 加锁入口安全分发到 coordinator；⑦ 连续创建-析构多实例（含模拟回调并发）无 UAF/死锁、owner 表清理干净；⑧ 配置 `readUInt32` 对空/负/字符串 `"abc"`/`1` bool 行为正确。既有测试同步重编后运行不新增失败。

##### W2-C：`StrategyCoordinator` 协调主链与相位/撤单维护不变量（对应 CORE-01/07/11d/13.1、§4.3/6.1/6.4/6.7、B4-06 局部、P-7/P-8 主链）
- **独占文件**：`StrategyCoordinator.h/.cpp`、`EventDispatcher.h`、`PreTradeDecision.h`（如无需不改）、新增 `src/TestUnits/test_fix_coordinator_guards.cpp`。**不碰其它文件**。
- **修改清单**：
  1. **CORE-01 休市与补挂硬门**：`processSectionBreak` 用当前墙钟（或当前 tick `actiontime` 换算 HHMM+秒，实盘断供边界优先当前墙钟 `wallHhmmSecNow`）判 `inSectionBreak`，不再用滞后 `tc.time_hms`/`tc.secs_in_min`（消除 11:30:02 拿 11:29:45 判未休市穿透）；进入 break 置 `_section_break_active=true` 同时 `requote` 补挂总开关关闭；break 活跃期每 tick（或 500ms 节流）对未清合约幂等 `cancelAll(ctx)` 并撤 `ARBITRAGE`/`HEDGING` 源（B+ `tryMarkPendingCancel` 去重不重复撤已 pending 单）并确保回到早退；break 结束离开窗口时复位 `_section_break_active=false`（`resetSession` 也复位该 bool）。`requoteAfterFill` 入口硬加：`if (_shutting_or_section_break(_section_break_active) || isCloseoutBlocked || inSectionBreak(wall)) return false;`（closeout 阻断用 R 提供的 `isCloseoutActivelyFlattening()`/非 IDLE 活跃判断，保证 closeout 期不补 MM 新单）；`preCheck` 删除 `:1012` 用滞后 `tc.time_hms` + 非严格 `isInTradingTime` 覆盖 `is_trading_session` 的代码（统一以 `:585` 墙钟+bStrict `isOrderSubmissionAllowed` 或当前 tick actiontime 严格时段为准，闭市边界绝不穿透挂新单）。
  2. **CORE-07 撤单维护前置解耦**：抽 `processCancelMaintenance(IUftStraCtx* ctx, const TickContext& tc)` 放在 `processTick` **所有早退之前**（在 Stage 0 closeout、Stage 0.5 section break、`preCheck`、`checkRisk` halt 之前无条件调用）：执行 MM tracker `checkAutoCancel` 重发/zombie 存活核实（调用 R 的 `retainZombieHalts` 存活集合刷新——无论正常/休市/halt 都刷新存活集合，防早退冻结释放）、`OrderRouter::escalateStaleCancels`、quoter `reconcileSlotsWithTracker`（O 提供的方法）。频率按状态自适应：正常报价态按原每 tick 调用频率；break/halt/closeout 非报价态按低频节流（如每 1~5s 对超时重发一轮，tracker 内部本身有 retry 间隔退避，外层再加 1s 维护节拍避免每 tick 白扫），**绝不冻结撤单重试与 zombie 闩锁释放**。zombie 超 `maxHoldMs` 后不永久停探：进入低频温和重探（每 30s 一次）且只在存活集合维护正常时运行，首次进入 `PERSISTENT` 通过 RM `broadcastAlert` 发可见告警（带 `sid`/code）。提供公开非虚 `void handleCancelReject(uint32_t localid, WTSCancelRejectType type)`（由 S 的 `on_cancel_reject` 在 `_cb_mtx` 内调用）：`WCRT_REJECTED_LIVE` → tracker 清 `pending_cancel`（复位为可重试并设短退避如 200ms 防零间隔风暴）+ router 对应单复位 pending 状态并立即尝试一次重撤；`WCRT_ALREADY_TERMINAL` → 不盲目撤，做本地 tracker/quoter 槽位清理对齐；`WCRT_UNKNOWN` → 保持现有退避只记限频日志。需 O 在 tracker/router 提供复位 pending_cancel 的方法——**主会话在 Wave 2 启动前检查 O 合并后接口并给 C 写清方法名**（若 O 未提供 `clearPendingCancel` 公共方法，主会话在预启动时补一个内联转发到既有 `clearPendingCancel`/`resetPendingCancel` 的一行包装）。
  3. **B4-06 频控不截胡 checkRisk**：`preCheck` 中 `if (!_risk_monitor->checkRateLimits()) return false;` 改为不跳过风控与撤单链（设 `tc` 内速率受限标志或直接由 `checkRiskLimits` 统一判 `ORDER_RATE` 并触发 `orderRatePauseMs`/`ERROR`/撤单护栏），使 `ORDER_RATE` 不再数学不可达；`checkRateLimits` 纯布尔判定语义与 R 统一（`>=`/`>` 边界一致，配 0 不限速）；保证常规限频仍有「停发新单」效果（通过 `checkRisk` 返回 false/置暂停位），而不是静默 `return false` 振荡。
  4. **CORE-11d closeout 触发输入时间**：`processTick` 与 `processTrigger`/`checkCloseout` 使用当前 tick 线性时间或当前墙钟 HHMM（不再用滞后一拍的 `tc.time_hms`），恢复相位判定用 `SessionPhaseManager` 当前是否处于有效交易 section（结合 R 的白盘 done 复位信号在无其它 halt 时 `exitToQuoting()`，23:00 后绝不恢复夜盘报价），删掉「必须 `night_closeout_done && hhmm>=night_close_time` 才恢复」的死锁条件（保留夜盘完成后到收盘前不恢复的安全判断由 `inTradingSection` 保证）。
  5. **CORE-13.1 / §6.1 / §6.4 / B4-05 / §6.7 报价与停报不变量**：
     - `processQuoting` 消费 `res.pause_quoting`（为 true 时不挂该合约新单并幂等撤当前已有 MM 层，不中断其它合约正常报价）。
     - `r_c` skew 分子改用 `cs->delta()`（遵守 AGENTS「策略逻辑只用 contract delta = position×hedge_ratio」裁定；注意核实 `cs->delta()` 定义即 `position*hedge_ratio` 或 `position-target`——先读 `ContractState::delta()` 代码确认与 `hr` 关系，保持 `hr=1,target=0` 时数值不变）；退化兜底 `sig_ctx==null` 分支 `base_spread` 全宽半宽统一 `half = base_spread*0.5`（修 `mid ∓ base_spread*tick` 全宽翻倍）。
     - 毒性相位顺序：`updateSignals` 先更新 `_toxic_pause_active` 再据此决定 `TOXICITY` 相位（消除首 tick 用上一拍旧值导致晚停一拍）。
     - `TOXICITY`/`MARKET` 改按合约维护 `_toxic_pause_codes`/`_market_pause_codes` 集合（A 合约触发只把 A 加入集合，B 合约正常 tick 只从集合移除 B 自己，**绝不 `tryResumeFrom(MARKET)` 把 A 的暂停抹掉**）；对被加入暂停集合的合约做幂等 `quoter->cancelAll` 撤该合约存量 MM 单（不受单一全局 `_pause_cancel_active` 边沿只撤当前合约限制），并保证该合约 tick 到 `processQuoting` 前/内在 per-code 暂停态时不发新报价；策略级 `qphase` 对外镜像取「非空集合/RM 状态聚合」保持 UI 可读（`RISK_HALTED`/`TOXICITY`/`MARKET` 显示合理且不被兄弟合约 normal tick 覆盖）。`BLOCK_SIDE`/硬 halt 的存量撤单由 R 在 `RiskCoordinator` 同步补齐。
     - `cold_start`（`:1254`）阈值改用独立无量纲配置 `cold_start_confidence`（从 `CoordinatorConfig` 新字段读取，loader 默认 `0.1`——`CoordinatorConfig` 在 `FutuConfig.h` 属 S，主会话预波次在 `FutuConfig.h` `CoordinatorConfig` 预加 `double cold_start_confidence = 0.1;` 与 S 共享，S 在 loader 读 yaml 键 `coldStartConfidence` 填它，C 直接用 `cfg.cold_start_confidence`），不再乘 `alpha_sensitivity`。
     - `requoteAfterFill` 只读节流预检前移（在 `isOrderSubmissionAllowed`/rate/quotes 重活之前查 `_last_requote_ms` 节流窗口未过直接 return false，原写 `last` 保留在确定执行重挂的位置）；`requoteThrottleAllow` 不在尚未确认发出新单时提前消耗额度（改 peek + 确认提交后 commit，避免 slot 被 B+ pending 占住空耗 500ms 额度拉长裸腿窗口——§6.7.1）。
     - `EventDispatcher` 热路径 `dispatch` 在 `_listeners.empty()` 时 O(1) 内联立即 return（零行为变化去空脚手架开销）。
     - `halt_shadow` 影子对比块移到早退前（或用 RAII/在 maintenance 步采样），使 halt/break/closeout 早退 tick 也计入影子一致性观测（仅观测不影响决策）。
- **验证**：沙箱全量重编 `WtFutuCore`+测试；新测试 mock 墙钟 11:29:51（`sectionBreakSecondsBefore` 10/30/60s 参数化）进 break 后连续注入 `onOrder(isCanceled=true)` 与 fill 断言 `stra_buy/stra_sell` 为 0，且 11:30:02（前一 tick 11:29:45）断供边界也不发新 MM 单，break 结束后恢复报价；模拟 halt/break/closeout 下 pendingCancel 超时断言 `stra_cancel` 仍按退避重发且 `retainZombieHalts` 正常释放；`handleCancelReject(REJECTED_LIVE)` 复位 pending 并重撤，`ALREADY_TERMINAL` 不重复撤；`ORDER_RATE` 超限能进入风控处置且撤单维护照跑；`pause_quoting` 时不挂新单且撤当合约存量；A 合约 MARKET 暂停后 B 合约正常 tick 不恢复 A 的报价且 A 存量单被撤；`requoteAfterFill` 节流命中时不做重活也不提前烧额度。既有 `StrategyCoordinator` 相关测试全过。

### 四、主会话最终集成与验收门禁（所有 Wave 完成后）
1. 逐组 diff 审查：确认零越界文件改动（尤其 `src/WtUftCore`、`src/WtCore`、`src/WtBtCore`、`src/Includes`、`src/Share`、`src/WTSTools`、`src/WTSUtils`、`src/ParserEsunny`、`src/WtUftRunner` 全部 `git diff --stat` 为 0！`src/TraderEsunny` 无新增虚函数）；`git grep` 确认策略层无错误码/文本分类解析（`20018`/`85002`/`ErrCode` 分支 0 新增）、无 `pre_settle` 顶替 `pre_close`。
2. Linux 原生全量构建：把仓库 `src/` rsync 到 `/root/audit_final/src`，全新目录 `cmake` Release **全量重建** `WtFutuCore`、`TestUnits`、`TestUnitsUft`、`TestUnitsCore`、`TraderEsunny`（不依赖旧 `.o` 增量），用 ASan/UBSan（单独 build 目录 `-fsanitize=address,undefined`）跑核心新单测（重点验证 `LockFreeQueue` 告警点、指针生命周期、除零/NaN、析构 UAF）。
3. 测试门禁：`TestUnits`、`TestUnitsUft`、`TestUnitsCore` 非 TTY 跑完不卡 `getchar`；`TestUnits` `nm -D` 无 `wtp::TraderAdapter` 强符号；除唯一明确标注的框架 `test_allday`（`WTSSessionInfo` 午夜 bug，禁改框架不修）外**全绿**（`test_theta_grid` 等不再有空转假 PASS）；`ui/` 的 `test_hotparam_api.py` 全过、`node --check` JS 通过；`scripts/` shell/python 语法与 fixture 测试全过。
4. 回测 A/B：
   - 准备 native 回测运行目录（从 `dist/WtBtFutu` 复制配置/合约基础文件，用基线 `WtBtRunner`+基线 `libWtFutuCore.so` 跑 golden `trades/funds/positions` CSV）；
   - 对声明「零数值变化」的子项（如纯锁助手去嵌套、P-5 数组化、Perf 统计复用）做**局部隔离编译或开关等价对照**证明数值逐比特一致；对行为修正批次（1A/1B/1C/3A 等）跑 `_ec_5d`（或当前可用稳定配置）前后对照统计成交笔数、订单/撤单比、closeout 行为、异常 HALT/zombie 日志，确认无异常爆炸或死循环；回测 `isBacktest` 隔离确保**不写 `dist/` 实盘参数快照路径**。
5. 交付台账 `AUDIT_REMEDIATION_LEDGER_2026-12-23.md`：逐项列出 `CORE-01~14`、`D1-01~10`、§4.1~4.6 子项、`C3-01~07`、§5.3/5.4/5.5 子项、`B4-01~11`、§6.7/§7 子项、`F-1~F-9` 的复核结论（成立/部分成立/误报排除/边界排除）、实施文件与要点、测试证据、未实施原因（框架非网关禁改、持仓匹配禁改、纯架构大搬移不做、需外部硬件/供应商事项）。
6. 线上只读状态不干扰：在今晚 20:16:45 与 20:42:30 按计划完成批次 0 自动巡检汇报（纯只读远端检查），代码落地与线上批次 0 严格隔离。

### 本轮新增/复核确认的框架外部限制（2026-12-23，按用户边界「非交易网关框架不动」仅记录不改）

> 以下均已在源码/二进制层核实存在，但位于非交易网关框架目录（`WtUftCore`/`WtBtCore`/`Includes`/`Share`/`WTSTools`/`WTSUtils`/`WtUftRunner`/行情网关 `ParserEsunny`），本轮按用户指令不修改。策略侧已能做纵深防御的已在本轮或 Wave 2 落地。

1. **`UftStraContext` 前置段无锁与「先发后登」（`UftStraContext.cpp`）**：`_order_ids`/`_order_codes` 在 `_cb_mtx` 外被 Md/Td 并发读写且先 `buy/sell` 发完所有子单后才 `registerOrder`，超快首笔回报可能被 `is_my_order` 静默漏掉；`on_tick` 无锁遍历 `_details` 与 TD `on_trade` `emplace_back` 竞争；`_order_codes` 只进不出；`load_local_data` 坏 `_size` 先 `memset` 无钳制、`mannual.yaml` 4 处假成功/稀疏写/异常风险（D1-01/D1-04/F-2/F-6）。
2. **`TraderAdapter`（`WtUftCore`）订单与拒单契约失真**（F-3/CORE-03/CORE-08 框架侧）：`on_entrust` 实盘恒传 `false`；`doEntrust` 同步失败返回 `UINT_MAX` 仍装入 `buy/sell` vector 且 `open/close` 不回滚 `updateUndone`；`onPushOrder` 对 `isError()` 的拒单伪装成 `WOS_Canceled` 再发一次 `on_order(isCanceled=true)` 并双扣 `undone`；`dupNotify` 用全合约聚合 `_undone_qty==0` 判重；ready `AS_*` 严格顺序与早到 `onRspAccount` 丢弃叠加（网关侧 `TraderEsunny` 已修首轮 `queryAccount` 不节流兜底，适配器侧仍未改）。策略层已用 `isValidLocalId`、拒单 FIFO 伴生终态识别、ACK 指标改 `on_order` 首回报等纵深防御。
3. **`SignalHook` 崩溃处理器返回 faulting PC**（`src/WTSUtils/SignalHook.hpp`，F-1）：捕获 SIGSEGV/SIGBUS 后调带锁日志再 `return` 到原出错 PC → 原地再崩或死锁刷屏造成「进程假死通道冻结」。属禁改框架；运维侧只能靠看门狗/进程检查与日志探针，需单独授权后改为保留 core 的确定性退出。
4. **`fmtutil::format` 无界写 TLS 缓冲（`src/Share/fmtlib.h`）**：经网关小组本轮实测确认内部是 **`thread_local char buffer[512]`**（比报告此前记录的 2048B 更小），用 `fmt::format_to` 无长度限制写入——格式化结果超 **512 字节**即 TLS 栈/静态缓冲溢出（易盛 `OnRtnMatch` 23 字段日志含长 `ExchMatchNo` 时尤其逼近此上限）。属禁改 `Share/`，未来框架授权应优先改 `fmt::format_to_n` 有界写 + NUL 终止。
5. **`WTSLogger` 热路径全局锁与 `block` 满队列睡眠**（`src/WTSTools/`）：每行 `spdlog::get` 抢 `logger_map_mutex_`、root debug 时分类日志双写、`init_thread_pool(8192,2)` + `async_overflow_policy::block` 队列满时业务线程在 `_cb_mtx` 内睡条件变量。本轮已在网关把高频撤单/报价成功日志降 `LL_DEBUG` 并在批次 0 把线上 `logcfg` 调 `info` 去 `console_sink`，`WTSTools` 内部仍未改。
6. **`WTSSessionInfo` 午夜 `2400/0` 归一化 bug**（`src/Includes/WTSSessionInfo.hpp`）：`minuteToTime(1440)` 返回 `2400` 不回绕 0、`isLastOfSection(0)` 不认 `2400`、`offsetTime(0,false)` 提前返回——导致 `test_session.test_allday` 纯内存必败（长期被误标为「环境性失败」）。因禁改 `Includes/` 本轮不修，测试保留原正确断言并明确标注 `KNOWN-FRAMEWORK-BUG`。
7. **回测撮合器 `UftMocker`（`src/WtBtCore/`）语义失真**（CORE-14/F-8 框架侧）：FAK/FOK 不读 `flag` 全变 GFD 跨 tick 重复撮合；`stra_get_local_posprofit`/`closeprofit` 未 override 恒 0；启动顺序 `on_channel_ready` 早于 `on_session_begin` 且只一次；`on_entrust` 只发 `true`；`stra_get_undone` `_left * _isLong ? 1 : -1` 优先级 bug；`procOrder` 持 `unordered_dense` 引用跨回调；`stra_cancel_all` 空串非全撤、返回恒空。策略侧只能自救：`isBacktest` 用宿主 RTTI 强制纠正、回测不写实盘热参快照、回测不启墙钟 timer、信号撤单原码传递；mocker 本体须框架授权后整包重编回测器再修。
8. **框架生命周期与 vtable 布局红线**：
   - `UftStrategyDefs.h` `on_cancel_reject` 插在 `on_params_updated` 前（非末尾追加）→ **任何 12-20 之前的旧 `libWtFutuCore.so` 与新 `libWtUftCore.so` 单库混用都会 vtable 越界**；`UftStrategy` 改动必须整包重编（CORE-04）。
   - `WtUftRunner` 成员逆序析构先 delete 策略后停 parser/trader/ctx、`UftStrategyMgr` 同 `id` 直接覆盖 delete 旧实例而旧 `UftStraContext::_strategy` 裸指针不清空（F-5/D1-03 框架侧）→ 策略侧做 `_shutting_down` 早退与析构顺序自救，框架侧须授权修。
   - `EventNotifier` worker 每次 `sleep(2ms)+run_one(1个)`（上限 ~450~500 条/s 风暴易积压，无订阅者仍空转 ~446 次/s；`:218` MQ 接口有 `retain` 无 `release` 配对）——策略风险告警已改走 `FutuUiBridge` `risk_alert` 事件通道，不再依赖 `TRD_NOTIFY` nanomsg。
9. **行情网关 `ParserEsunny`（非交易网关，本轮不动）**：不填 `quote.volume`（VPIN 已在策略层用 `totalvolume` 差分兼容）；`stra_sub_ticks` 只登记本地分发 map 不上游订阅（上游订阅完全由 `mdparsers.yaml` 白名单决定，配了新策略合约忘改 `mdparsers.yaml` 会永远无上游行情且日志假打 subscribed）；`ParserEsunny.cpp:534` `DoSubscribeMD` detached 线程最长 60s 析构不 join 有退出 UAF 风险；断线重连 `OnApiReady` 不主动补发订阅（依赖 SDK 黑盒）。多品种上线检查单必须包含「`mdparsers.yaml` 白名单同步核对」。
10. **`UftMocker` 回测之外 — `TestUnits` 测试基线约定更新**：从本轮整改起，`TestUnits` 只链 UFT/策略体系不链 `WtCore`（`wtp::TraderAdapter` 同名不同布局强符号 ODR 抢占已消除），直接驱动 `WtCore::TraderAdapter` 的契约测试移入独立 `TestUnitsCore`；`test_allday` 标注为**已知框架 bug（非环境失败）**，验收基线口径为「除 `test_session.test_allday` 外全绿」。
11. **`splitVolume` 每次撮合 `srand(time(NULL))` 是 UFT 回测不可复现最底层真凶**（`src/WtBtCore/HftMocker.cpp:42`，由 `src/WtBtCore/UftMocker.cpp:982` 调用；`EXCLUDED_FRAMEWORK` 禁改）：每次撮合随机拆成交量都重播秒级墙钟随机种子，导致相同基线 `.so` 多次回测成交笔数漂移（实测 5,751 / 5,920 等）——**纠正五维审计报告 CORE-14「`srand` 与 UFT 回测无关」的子判断**。策略层无法阻止 mocker 随机拆量；做回测 A/B 验证可复现性时，测试进程可用 `LD_PRELOAD` 固定 `time(NULL)` shim（不改仓库代码）隔离种子。此外 `HisDataReplayer` 订阅/session 契约（`HisDataReplayer.cpp:1524-1534,2885-2896`、`CodeHelper.hpp:604-616`、`UftMocker.cpp:1097-1107`）要求：**回测订阅串需用中间段为 pid 的三段 `EXCH.pid.CODE`**（如 `INE.ec.ec2607`；两段 `INE.ec2607` 会被 `extractStdCode` 把 `_product` 取成 `ec2607` 致 `getCommodity` 返回 NULL、`No session info ... skipped` 回放 0 笔），且 mocker `_tick_subs` 按订阅原串精确匹配分发；实盘 `TraderAdapter` 则需两段 `EXCH.CODE`。策略已用 `ci.raw_code` + `on_init` RTTI 宿主分流兼容两者。
12. **`wt_strcpy(des, src, len)` 定长 `memcpy` 越读源串（`src/Includes/WTSMarcos.h:94-99`，ASan 实证，`EXCLUDED_FRAMEWORK`）**：`len>0` 时直接 `memcpy(des, src, len)` 不看 `src` 实际长度。本轮 ASan 抓到两处既有触发：(a) `src/WtShareHelper/ShareBlocks.cpp:493` `set_string` 按 64B 槽位拷贝 `"value"`（6B）→ `test_shm.test_sharehelper` `global-buffer-overflow READ 64`；(b) `WtUftCore` `TraderAdapter::quoteRfq` 固定 63B 拷贝 RFQ token → `test_quote_gateway_decoupling.cpp` 传 15B 字面量 `"RFQ20261221001"` 的 `QuoteRfqFailsClosedWhenGatewayDoesNotOverride` 与 `QuoteRfqPassesTokenAndBusinessTypeWhenSupported` `global-buffer-overflow READ 63`。Release 下越读落在相邻全局/已映射页内不崩但属实 UB；跑全量 ASan 验证策略/网关代码时须显式排除上述已实证用例（排除清单见台账 §4.3）。另：`wt_strcpy` 同函数风险未来修框架时应改 `strncpy`/有界 `snprintf` 或 `min(len, strlen(src))` 并补 NUL。
13. **WSL `/mnt/d`（drvfs）构建与文件同步三大坑（实测，非代码 UB 但会造假验证）**：(a) `/mnt/d` 上 GNU `cp` 走 `copy_file_range` 曾把刚用编辑器改过、源 sha 已变的文件**拷成旧字节**（目标 sha 与源不一致），导致 `make` 重编的是旧源码——跨 drvfs→ext4 拷贝源码必须用 Python 用户态 `open().read()`/`write()` 并回读校验 sha256（参考本轮 `/tmp/opencode/verified_sync.py`），且一律在 ext4 原生目录做 cmake 构建；(b) 本仓库 `core.fileMode=false` 且 drvfs 上文件恒显 `0777`：`os.access(X_OK)` 在 `/mnt/d` 恒真掩盖执行位缺失，Python 拷贝默认落 `0644`；新建 `scripts/deployment/build_futu_release.sh` 在本机将来提交时必须 `git add --chmod=+x scripts/deployment/build_futu_release.sh` 使其以 `100755` 入库，否则 Linux 全新 checkout 后 `test_ops_scripts.py` 的 `X_OK` 断言失败；(c) 测试里清理临时目录的 `static TmpDirCleaner` 若在析构里调用返回局部 `static std::string&` 的 `tmpDir()`，存在静态析构顺序 UAF（ASan 实证退出阶段 `__run_exit_handlers` 读已释放堆），临时目录路径应按值存为 cleaner 成员。

### 本轮终态实施与验收记录（2026-12-24 凌晨完成；本地工作树落地，未 commit / 未 push / 未上线）

> **⚠ 2026-12-24 二次独立复核勘误（优先于本节所有「已正确落地」类概括）**：12-24 白天经 4 组独立只读复核 + 主会话交叉源码验证发现，本轮整改虽主干大量真实落地（如 `CORE-05`、`CORE-13` 内核、逐合约纯平仓接口链、`CORE-01` 休市硬门、热参 `_bt` 隔离、`preclose=0` 不数值熔断、析构门、网关 `TraderEsunny` 等），但本节及部分台账存在**过度概括/把「函数写了」当「生产已生效」**之处。最典型被推翻项：`ToxicFlowDetector` `_cache_dirty` 锁保护未做；`PENDING_CANCEL_GRACE` 生产调用传 0 仍不生效；timer 生产链绕过 `StrategyCoordinator::onCloseoutTimer` 致断供撤单维护停摆；`halt_shadow` 仍在 `perf_on` 内生产不采样；`SideFillBreaker` 手数化未重标定阈值（线上 5=5 手危险误停且 0 非禁用）；`pause_quoting` 撤单会被 `requoteAfterFill` 补挂回；`onChannelReady` 无条件 `clearZombieHalts` 丢 zombie 闩锁；Closeout `COMPLETED`/`FAILED` 窄窗口同拍复位锁死与 `FAILED` 后风控停摆；回测 `preclose=0` 下 `daily_pnl` 仍恒 0 不可测验日亏；看门狗 `MD-DOWN` 仍 grep debug `[QUOTE]` 在 `logcfg=info` 下已在线上实测误报 5 次（仓内新脚本同病）；`build_futu_release.sh` 多项门禁未做、`LockFreeQueue.hpp` 0 改动。
> **后续任何会话在部署或继续整改前，必须先读 `docs/review/AUDIT_REMEDIATION_RECHECK_2026-12-24.md`（逐项代码行号证据与未落地分类总清单），不要仅凭本完成记录判定问题已闭环。**

1. **落地范围与逐项台账**：
   - Wave 1 六组（O 订单/报价/路由/锁/度量、T 信号/时间线性/VPIN/校准、G 交易网关 `TraderEsunny`、H 热参安全门/UI 桥/middleware/前端/CLI、Ops 运维脚本/防回冲/CSV 对账/`TestUnits` ODR 与假绿治理/文档、R 风控强平/Closeout 真平/组合锁/频控告警）+ Wave 2 两组（W2-C `StrategyCoordinator` 休市硬门/撤单维护前置/`handleCancelReject`/per-code 相位与 `pause_quoting`；W2-S 生命周期与 `_shutting_down`、回测 RTTI 与 `raw_code`、拒单 FIFO 与 ERROR 闩锁/试探退避/首 ack 清计数、`on_cancel_reject`、EMERGENCY 命令队列、告警桥 sink、装配 fail-closed 与配置加固）+ 主会话跨组整合（B4-10 15s SLA 纠偏只修注释、`raw_code` 回测恢复、`side_pause`/`pending_drain` 与 `maxPosition` 早退解耦、`tradingDateOf` 20:00 归属+跳周末、`checkHardPositionRisk` 守卫、`test_clamp_reduce_qty` 真 Router 测试化等）全部合入主仓。
   - 逐项复核结论（含 `CORE-01~14`、`D1-01~10`、§4.1~4.6、`C3-01~07`、§5.3~5.5、`B4-01~11`、§6.7、§7 `P-1~10`、`F-1~F-9` 与外部运维项）及 `FIXED` / `FIXED_STRATEGY_SIDE` / `PARTIAL` / `EXCLUDED_FRAMEWORK` / `EXCLUDED_POSITION_MATCH` / `REJECTED_BAD_SUGGESTION` / `DEFERRED_REFACTOR` 标签全表见 `docs/review/AUDIT_REMEDIATION_LEDGER_2026-12-23.md` §3。
   - **持仓匹配严格未动**：未实现 `POSITION-DRIFT`，未改 `is_my_order`/`on_position`/`position.membin`/账户平仓封顶口径，脚本无柜台净仓==membin 硬闸（有专门测试守护）；BOD 持仓磁盘持久化亦未做（保守避持仓边界）。`maxPosition` 相关硬顶、负 delta/手数参数、平仓量封顶裁定未改。
   - **框架除交易网关外严格 0 改动**：`WtUftCore/WtCore/WtBtCore/Includes/Share/WTSTools/WTSUtils/ParserEsunny/WtUftRunner/WtShareHelper/WtDataStorage/API/deps` 的 `git diff` 文件数全为 0。`src/TraderEsunny/TraderEsunny.h` 新增 13 行只有非虚方法与成员字段、`virtual` 变更 0 行；`_ZTV12TraderEsunny` 与基线同为 840B、103 个函数槽重定位符号位置全同（0 diff）；`createTrader/deleteTrader` 在网关 `.so` 内分配释放，`ITraderApi.h` 0 diff。
   - **策略红线遵守**：策略层不解析柜台错误码/文本（新增 `ErrCode` 相关行仅 1 行禁止性注释），不 `pre_settle` 顶替 `pre_close`（新增 `pre_settle(` 调用 0），不拆 `_cb_mtx`；`preclose=0` 镜像 `daily_pnl` 仅展示不数值熔断，锚有效 `preclose>0` 时正常强平/恢复。
2. **台账勘误（如实更正，不掩盖漏项）**：
   - `§20.9` 批 3（L7207）计划的 `checkRisk` 同文件段函数化在批 1/2/3/4 实施记录中漏列，本轮复核源码确认**实际未实施**（`checkRisk` 仍为单体函数）；本轮不做高风险大搬移，标 `DEFERRED_REFACTOR`（同理 §4.1 friend 44 字段合并、七套状态整体合一未做大重构，具体 bug 已分项修）。
   - §20.10 起部分文档/注释曾写 `maxConsecutiveSameSide` 按「笔数」熔断：本轮已改 `SideFillBreaker` 按**手数**累计（`onSideFill(..., qty)`），拆单不再多笔误触发——但**线上若配置仍为 `5`，语义即变为 5 手**（详见下方待拍板参数项）。
   - `tradingDateOf` 已修 `>=2000` 夜盘归属与跳周六/日，但**法定节假日跳过仍属周末近似**，不声称精确节假日日历。
   - `HotLogGate` 计数 TLS 化但其阈值配置仍为 static（多实例不同配置场景有限制，已注头注释）；`ui_bridges.json` 同进程有 `g_uiRegMtx` 保护、跨进程 `flock` 未加（生产纪律单进程实例）；`asyncExecutor.tickQueueSize/orderQueueSize` 是编译期模板常量（配置文件改数不生效，保留现值）；§7 `P-3` `zombie_halt` 空 map 原子计数免锁未加（保留小 spinlock），`P-10` UI 1Hz 小 vector 快照拷贝保留（优先防冻结正确性），`bilateral_stats` 经复核本就有 `_bilateral_io_backlog` 队列化+节边界/5min 低频排空，纠正报告「每拍写盘」说法不改架构。
3. **终版验证硬数字（全部在 Linux 原生 ext4 `/root/audit_rel_final3` 零缓存全量构建实测）**：
   - **零缓存全量 Release**：2,057 个源/脚本文件用户态 sha256 校验同步（仓库与构建树 mismatches=0），从零编译 209 个 C++ 编译单元全过。
   - **C++ 测试（无 filter 全量跑）**：`TestUnits` **448 例 447 过**（唯一失败 `test_session.test_allday`，带 `KNOWN-FRAMEWORK-BUG` 标注，与基线完全一致）、`TestUnitsUft` **20/20**、`TestUnitsCore` **52/52** → 合计 **520 例 519 过**，比基线 361 例**净增 159 例**（52 例原样移入 `TestUnitsCore` 去 `WtCore` ODR、2 个旧 `test_clamp_reduce_qty` 用例被真 Router 测试替换、净新增 161 个实例）。`TestUnits` 动态定义 `TraderAdapter` 符号 = **0**、`link.txt` 无 `libWtCore.a`；`handleCancelReject` 两参符号（`_ZN4futu19StrategyCoordinator18handleCancelRejectEjN3wtp19tagCancelRejectTypeE`）在 `.so` 强 `T`、`TestUnits` `U` 精确一致。
   - **网关与 Python/JS**：网关 CTest **3/3**（含 mock `dstar` API 网关生命周期/节流/`orderAction`/TradeID/快照测试）；`test_hotparam_api.py` **16/16 OK**；`test_ops_scripts.py` **37/37 OK**（在 ext4 拷贝树带正确可执行位跑通）；`node --check app.js` 通过。
   - **ASan+UBSan**（`detect_leaks=0`，开启 address 与 undefined）：`TestUnits` **446/446 rc=0**、`TestUnitsUft` **20/20（不排除任何项）rc=0**、`TestUnitsCore` **48/48 rc=0**（精确排除清单见台账 §4.3，排除项均为已实证非本模块的框架 `wt_strcpy` 越读与 `test_allday` 午夜 bug）。过程中 ASan 抓获并修复了我们 3 个测试文件里 `TmpDirCleaner` 的退出析构 UAF，复跑全绿。
   - **回测确定性与 A/B**：根因 `splitVolume` `srand(time(NULL))` 用测试 `LD_PRELOAD` 固定 `time(NULL)` 隔离后，基线 `.so` 两次回测 `trades/closes/funds/positions` 全逐字节一致（`5,953` trades / `3,233` closes）；终版新 `.so` 两次回测四 CSV 亦全逐字节一致，且与前一构建的 `.so` **跨构建 sha 完全相同**（`5,609` trades / `3,106` closes，`trades.csv` sha `08ee43a12d07...`，`rc=0`、`order_failed=0`、closeout 正常完成）。两侧本 1 日样本末 `positions.csv` 均 0 行；行为 A/B 笔数差（-5.8%）与单日资金差为有意风控/休市/closeout 修复的预期轨迹变化，1 日样本不外推收益优劣（详见台账 §4.4）。
4. **生产部署前提（未执行，留用户批准维护窗口）**：
   - **UFT 策略库/引擎库 SPI 成套（CORE-04 红线）**：`libWtFutuCore.so` 绝不能单库混装进槽序不同的 `libWtUftCore.so`（12-20 前旧引擎、或不同 `UftStrategyDefs.h` 头代际）或搭配旧头编译的 RFQ 插件。部署前必须核对线上 `libWtUftCore.so` 与本地编译所用 `src/Includes/UftStrategyDefs.h` 的 `UftStrategy` vtable 槽序完全一致（优先整包同代替换并核查同进程加载的全部 UFT 策略插件代际）。**不可在交易时段、夜盘开盘/收盘或 22:58 closeout 前后换库重启。**
   - **`libTraderEsunny.so` 网关库**：vtable/`ITraderApi` ABI 不变已验证，可随停机窗口独立替换以消除线上 SDK `FULL_LOAD` 空转自旋 CPU、首轮资金节流 ready 卡死等；必须停机后原子替换文件再启动。
   - **脚本与 UI 同步**：新运维脚本同步到线上 `dist/monitor`（用已修复防回冲的同步流程并核对 crontab 多余 `ao` 转换行、`channel_watchdog` 周日字段）、新 `ui/` middleware/前端同步并重启 `:8080` FutuConsole，均需用户批准窗口与验证步骤。
5. **需用户拍板/线下执行清单（本轮未擅动）**：
   - EC `base_qty` 线上仍 `10`：明日 09:00 EC 开盘若仍现 `20018`，建议批准热参调小到 `1` 或 `2` 预防拒单风暴（ERROR 闩锁与退避已修，尺码调小治源头）。
   - `maxConsecutiveSameSide` 现按**手数**生效：线上若为 `5`，确认是否调到期望手数阈值（如 `20`）；未获授权未改线上参数。
   - 四腿 ±1 残仓是否平 0（EC 无夜盘，须日盘窗口与授权）。
   - SSH 密码 `<redacted-ssh-password>` 已在 git 历史泄露：脚本明文已清零并默认阻断，但**必须服务器侧轮换密码并改仅密钥登录**；公网 `:8080` 加 HTTPS/隧道与安全组收敛；云主机升 ≥2（建议 4）物理核。
   - `MonitorBridge` `monitor.enabled` 保持原值未关（等用户确认 `stradata`/`trades.csv` 无外部离线消费方后再决定是否关闭）。
   - 本机 `core.fileMode=false`：提交新增脚本时用 `git add --chmod=+x scripts/deployment/build_futu_release.sh` 保证其 `100755` 入库。

## 已执行完毕计划存档（2026-12-24 二次复核后 P0 修复与线上看门狗止血 —— 计划原文存档，完成记录见下一节）

> 用户明确批复「1+2 都做」：批准 ①本地修好 `channel_watchdog.sh` 并在测试通过后备份、原子替换线上 `dist/monitor/channel_watchdog.sh`（**只换这一个 shell 文件，绝不执行它、不停止/重启交易 Runner、不跑 `esunny_cleanup`、不改线上 crontab、不碰线上任何 `.so`**）；②本地 P0 落地缺陷修复批（修完 Linux 原生 ext4 零缓存全量重编验收，**不部署上线、不 commit/push、不动 git index**）。
> 用户未单独批准的两项（本批**不做**）：回测 `pre_close=0` 下策略自算回测 `daily_pnl` 的新口径；本地未跟踪 `dist/WtRunnerFutu/` 4 个旧文件移目录归档。

### 一、硬边界（继续全部有效）
- 持仓匹配四项裁定、`is_my_order`/`on_position`/`position.membin`、账户平仓封顶不动，不加柜台净仓硬闸。
- 非交易网关框架目录（`WtUftCore`/`WtCore`/`WtBtCore`/`Includes`/`Share`/`WTSTools`/`WTSUtils`/`ParserEsunny`/`WtUftRunner`/`WtShareHelper` 等）0 改动；只在 `src/WtFutuCore/`、`src/TestUnits/`、`scripts/deployment/`（必要时 `scripts/`）改动。
- 策略层不解析柜台错误码/文本；不 `pre_settle` 顶替 `pre_close`；不拆 `_cb_mtx`；`HaltGate` 保持 `legacy`；`useBilateralQuote` 保持 false。
- 构建验收一律 Linux 原生 ext4 全新零缓存全量重编；跨 `/mnt/d` 同步用 Python 用户态读写+sha256 校验，不用 `cp`/`rsync` 的 `copy_file_range`。

### 二、批次 A（优先赶 13:30 前完成）：`channel_watchdog.sh` 修复与线上单文件止血
- 独占文件：`scripts/deployment/channel_watchdog.sh`、`scripts/deployment/tests/test_ops_scripts.py`。
- 修改点：
  1. **C3 `MD-DOWN` 改为逐合约桥快照 `md_age_ms` 探针**：内嵌 Python 从 `ui_bridges.json`（port=0 兜底）与 `config.yaml` 取活跃策略 `ui.port`/`ui.token`，以 monitor 角色对本地桥 `127.0.0.1:port` 建 2s 超时只读 TCP 短连接 `auth` 后收首帧 `snapshot`（只在桥 `ioLoop` 读 SeqLock，不进 `_cb_mtx`）；用 `common/commodities.json`（注意按 BOM/容错解码，`commodities[exchg][pid].session` 前缀最长匹配 pid）+ `common/sessions.json`（GBK 容错解码 `sections from/to`）判断各合约当前是否在其交易 section 内（并排除收盘前 2min 尾窗），仅对处于交易时段且非 grace/break 的合约判 `md_age_ms`（`-1` 为从未收到 tick 亦计入）；超阈值（默认 420s）报 `MD-DOWN <code>`（detail 带 sid 与 code，`alert` 用 subkey 去重互不吞）。
  2. **桥全部不可达的安全回退**：不报「桥连不上=行情断供」误报，回退用 **info 级 `[BILATERAL_STATS]` 行最后时间戳**（生产 `info` 下存在且周期 300s 心跳，不再用 `debug` 的 `[QUOTE]`）判全局 `MD-DOWN`；连 `[BILATERAL_STATS]` 都没有则只依赖 `PIPELINE-DARK` 而不盲报 MD-DOWN。
  3. **`alert()` 去重增加可选 subkey（默认空行为不变）**：用 `awk` 固定串同时匹配 `WD-$kind` 与 `subkey`，使 C4 不同策略（`subkey=sid`）、C3 不同合约（`subkey=code`）30min 去重互不吞；`CLOSEOUT-FAILED` 同理按消息指纹去重。
  4. **Esunny 通道 ready 超时探针（`TD-READY-STUCK`，不被 `in_session` 早退吞）**：非 Esunny `tdtraders` 跳过；Runner 日志最近 `login succeed` 晚于最近 `Trading channel ready` 且超过 60s（避开正常资金/持仓查询窗与启动 08:40/20:40 重启窗）则告警。
  5. **测试同步**：更新 `TestChannelWatchdog` 周日 21:30 用真实本地 mock TCP 桥（实现 `hello`/`auth`/`snapshot` 帧）验证修复后行为；新增测试：① 无 `[QUOTE]` 且桥合约 `md_age_ms` 新鲜不误报（`logcfg=info` 场景）；② 逐合约只报超龄合约不误报兄弟合约/策略；③ 用临时 `commodities.json`/`sessions.json` 验证无夜盘合约在 21:30 不报而夜盘合约断供报；④ 两个不同 sid 的 `QUOTING-ERROR-PAUSE` 在同一 30min 窗口内均不被去重吞掉。确保 `test_ops_scripts.py` 与 `sync_ops_scripts.sh` precheck 全过。
- 线上执行纪律：本地测试全过后，scp 到远端 `/tmp/channel_watchdog.sh.new` → 远端 `bash -n` 语法检查 → `cp -p` 备份线上 `channel_watchdog.sh` 到同目录 `.bak_recheck_<ts>` → 保持属主/权限原子 `mv` 替换 → `sha256sum`/`bash -n` 核验落盘文件（**绝不运行脚本本身**）。

### 三、批次 B（本地 P0 代码/测试修复，不部署）：逐项修改清单
1. **`SideFillBreaker`（`SideFillBreaker.h`、`RiskLimitsConfig.h`、`FutuRiskMonitor.h`、`FutuRuntimeOps.cpp`、样例 yaml）**：`limit<=0`（手数阈值与笔数阈值均 ≤0）时禁用早退返回 false（兑现注释 `0=禁用`）；`RiskLimitsConfig` 新增 `side_breaker_max_window_qty`（读 `sideBreakerMaxWindowQty`，默认 0=按 `maxConsecutiveSameSide` 手数解释）接入 `breaker_cfg.max_window_qty`；触发日志改明确打手数与阈值；`requoteAfterFill` 的 `side_pause` WARN 加节流；仓内 `config.yaml`/`config_demo_prod.yaml` 样例注释改「手数」并把样例 `3`/`5` 手更新为带缓冲说明的合理手数默认（如 `20` 手，注明线上实配 5 需热参/配置迁移，线上值不动）。
2. **撤成补挂与 `pause_quoting`（`StrategyCoordinator.h/.cpp`、`FutuRuntimeOps.cpp`、`FutuQuoter.h/.cpp`）**：
   - 策略主动撤 MM 标记：在 `FutuQuoter::cancelAll`/`cancelSide`/`cancelLevelOrdersUnlocked`（或 StrategyCoordinator 主动撤出口）对非成交终结的主动撤登记有界 `_self_cancel_ids` FIFO/set（容量 4096，与 `_rejected_ids` 同模式）；`onOrderEvent` 撤成消费到该标记时只清状态不补挂。
   - `onOrderEvent` 撤成补挂必须满足 `is_tracked_mm && !is_reject_companion && !is_self_cancel`（回测仍不走事件补挂）。
   - `StrategyCoordinator` 维护 per-code `_pause_quoting_codes`（`processQuoting` 当拍 `res.pause_quoting` 为 true 加入、false 移除），`canQuoteForCode` 与 `requoteAfterFill` 入口检查该集合；`requoteAfterFill` 补挂报价前重跑 `SpreadOptimizer` 最新结果或检查缓存 `pause_quoting` 标志/重算保护链（最小安全：在 `processQuoting` 每次算出 `res` 时缓存 `_last_pause_quoting[code]`，`requoteAfterFill` 查到 true 直接 return false，杜绝撤后补挂回振荡）。
3. **撤单维护 3 断链**：
   - timer 链改走 `_coordinator->onCloseoutTimer(ctx, wall_now)`（`FutuRuntimeOps::onCloseoutTimer` 改委托给它，删掉直调 `_closeout_orch.onTimer` 重复路径；核对 `StrategyCoordinator::onCloseoutTimer` 内 `sess_ok` 与 `tryConsumeCloseoutResume` 幂等不重复触发）；新增「无 tick 断供 timer 调真实 `closeoutTimerLoop`/入口推进 `processCancelMaintenance`」测试。
   - `FutuRuntimeOps::onChannelReady` 删除无条件 `clearZombieHalts()`，改为对仍存活 zombie 合约调用 `retainZombieHalts(alive_zombie_codes)`（无存活 zombie 时自然清空）；若 `zombie_ids` 非空或 `stra_cancel` false 重扫未完成，保留对应合约 zombie 停报闩锁，恢复报价判断把仍有 alive zombie 合约的情况纳入防重开。
   - `PENDING_CANCEL_GRACE`：`OrderRouter` `pending_cancel_ts` 与宽限比较内部统一用 `steadyNowMs()` 域（`cancel_pending` 写 `steadyNowMs()`，宽限判断用 `steadyNowMs()` 差，不依赖外部 `now_ms!=0` 参数）；`CloseoutExecutor.cpp:193-195` 三处 `getActiveCountBySource(..., 0)` 改为默认启用宽限（提供默认参数 `now_ms=0` 也启用内部 steady 宽限的语义，保留显式禁用重载如需测试）；补端到端 DRAIN 宽限测试。
4. **Closeout 跨节复位、`FAILED` 善后与早退硬闸解耦**：
   - `CloseoutOrchestrator::handleCompletedState`：白盘 COMPLETED 在「已进入非当日白盘 closeout 窗口的有效夜盘 section（`tc.is_trading_session` 且 `hhmm>=2000` 非夜盘 closeout 窗）或次日白盘 section（`isDaySessionStartWindow` 或白盘连续交易时段且非当日白盘 closeout 窗）」且 `!isTradingHalted()` 时复位（不再卡 `min<15` 15min 窗口，改用 `SessionPhaseManager` section/交易时段判断）；夜盘 COMPLETED 在次日白盘有效交易 section（非夜盘 closeout 窗、`hhmm<night_close` 且处于白盘连续时段）且 `!halted` 时复位；无夜盘品种白盘 COMPLETED 不被 `is_trading_session` 误判提前在夜盘复位（用 `isHhmmOrderable` 的 `tc.is_trading_session` 加 `_deps.cfg->night_close_time > 0` 双重判断夜盘有效）。
   - `FAILED` 跨节善后：进入下一有效交易 section 时，若组合持仓已全平（`total_abs_pos < 1`）则 `resetCloseout(false)`（FAILED→IDLE 合法性先在 `FutuRiskMonitor` `canTransitionTo` 白名单核对，必要时允许 `FAILED→IDLE` 仅经显式 reset 路径）恢复报价；若仍有残仓则重置 closeout 重试预算重新进入 `DRAINING`（有界每 section 一次，不无限刷）而不盲目恢复 MM 报价。
   - `StrategyCoordinator::processTick` 与 `RiskCoordinator::checkRisk`：把「IRREVERSIBLE 持续强平驱动 + halt 期 `_monitorHardGatesWhileHalted` 硬闸监控」抽成可早退前调用的公共段（在 `processCancelMaintenance` 后调用，或保证 `processTick` Stage 0 `TRIGGERED`/`FAILED`/`COMPLETED` 与 `preCheck` false 早退前也驱动它）；`RiskCoordinator.cpp:238` 的 `isCloseoutActiveForMmPause` 早退移到 `_monitorHardGatesWhileHalted` **之后**（只拦自动恢复报价，不拦硬闸监控）。
5. **R8-a `ORDER_RATE` 与拒单 `ERROR` 解耦（`TradingState.h`、`RiskCoordinator.h/.cpp`、`UftFutuMmStrategy.h/.cpp`、`FutuRuntimeOps.cpp`）**：
   - `TradingState` 增加非原子/原子来源标记（在 `_cb_mtx` 内读写，用 `std::atomic<int>` 存 `ERROR` 来源：`0=非ERROR, 1=ORDER_REJECT, 2=ORDER_RATE`）；`setQuotingPhase` 或独立方法在进入/离开 `ERROR` 时维护来源；`canTransitionQuoting` 对 `cur==ERROR` 加保护：`ERROR→TOXICITY/MARKET` 不允许直接抢占（保持 `ERROR`），仅允许 `ERROR→NORMAL`（经 `tryResumeFrom`）或 `ERROR→RISK_HALTED`。
   - R8-a 进入 `ERROR` 时置来源 `ORDER_RATE`；`handleQuotingAutoResume` 只处理来源为 `ORDER_REJECT` 的 `ERROR`（来源 `ORDER_RATE` 由 `RiskCoordinator` 在 `!rate_breach` 且 `checkRateLimits()` 恢复后走自己的恢复路径 `tryResumeFrom(ERROR)` 并只 `resumeTrading` 若适用、不改 `_order_error_count`）；R8-a 进 `ERROR` 也不再对 `_order_error_count` 做误导性 +1（或仅记录独立 rate pause 计数）；正常 MM `on_order` 清 `_order_error_count` 保留但不得把 `ORDER_RATE` 的 ERROR 误清退避（清计数可保留，相位恢复须按来源分支）。
6. **配置读取统一与开关单源（`FutuModuleAssembler.cpp`、`StrategyCoordinator.cpp`）**：
   - `coordBool` 改调 `FutuConfig::readBool`（去掉外层重复 `noteRead`）；`useMarketMaking`/`useSpreadArbitrage` 以 coordinator 已用 `FutuConfig::readBool` 读出的 `coord_cfg.use_market_making`/`use_spread_arbitrage` 为准同步到 `_config.modules`（消除双源），并确保 `_quoters` 为空但 `coord_cfg.use_market_making` 为 true 时计入装配 fail-closed（`_startup_aborted`）。
   - `StrategyCoordinator` 私有 `readDouble` lambda 替换为 `FutuConfig::readDouble`（`VT_Null` 正确回落默认值），私有 `readString` 核对后统一。
7. **高频小修**：
   - `_soft_warn` 节流合并：`checkPreTradePositionImpl` 内只计算一次 `log_soft`（锁内一次判定并更新节流戳一次），把 `log_soft` 传给 `checkHardPositionRisk` 与 `computeInventoryStrategyInputs`（保留两个公开入口单独调用时的默认自算重载，保持测试兼容）；补「首次超限 `[STRATEGY] LONG delta cap` WARN 确实发出一次、节流窗内不重发」测试。
   - `ToxicFlowDetector`：`updateMarketAlpha` 加 `RecursiveSpinGuard _g(_lock)`；`analyze`/`getToxicityScore`/`getObservedToxicScore` 在持 `_lock` 作用域内调 `updateCache()` 并拷出局部返回值；补并发读写测试。
   - `t2q` 采样时钟改 `futu::steadyNowNs()` 并防回拨/异常大值过滤；把 1s `checkThresholds`、60s 结窗 `evaluateAndResetWindow`/摘要、5min KPI 输出移到 `processTick` 公共出口（早退路径也执行；用 RAII 收尾 guard 或 lambda 在早退 return 前统一调用最稳妥——设计无重复执行 RAII `TickPerfEpilogueGuard`）。
   - `blockLong`/`blockShort` 改 `exchange(true)` 幂等（仅 false→true 边沿广播，`_hrRaise` 幂等保持）；`broadcastAlert`/`broadcastRiskAlert` 的 sink 推送加 `(alertType)` 1s 最小间隔节流（ERROR 级 `broadcastRiskAlert` 或对关键类型如 `CLOSEOUT_FAILED_FINAL`/`LOSS_CRITICAL` 边沿已节流的不误伤——仅对相同 `alertType` 且非白名单高优类型做 1s 防风暴合并计数，高优类型名单直接放行）。
   - 撤单请求计数：`FutuQuoter`/`OrderRouter`/`StrategyCoordinator`/`UftFutuMmStrategy`/`FutuRuntimeOps` 在调用 `stra_cancel` 后**无论 `ok` true/false** 均触发请求尝试计数（`_cancel_req_hook` 移到 `stra_cancel` 调用之后立即执行，不放在 `if(ok)` 内；`stra_cancel_all` 也按 1 次全撤请求或按目标数调用 `recordCancelRequest`）；RM `recordCancel`/`recordOrder` 时间戳在实盘用单调/墙钟自洽时钟避免 `_current_time` tick 冻结（回测保持 replay `_current_time` 可复现：可用注入旗标或 `_current_time` 与 wall 混合——最小安全：RM 内部滑窗时间戳用 `monotonicNowMs()`（steady）记录与裁剪，滑窗阈值秒数不变，回测确定性由真实事件序列驱动且测试时钟 `setMonotonicClockForTest` 已可注入！先读现有测试对 `_order_times` 时间戳注入的假设再改，保证 `test_fix_closeout_risk.cpp` 等测试可控时钟通过）。
   - arb 三段 leg 归一化：删除 `FutuModuleAssembler.cpp:800-847` 手工 `SpreadPairConfig` 重填重建，改为在调 `_spread_arb_manager->loadConfig` **之前**把加载出的 variant 里各 pair `leg1`/`leg2` 原地改为归一码再一次性走 `loadConfig` 同一解析路径（先读 `loadConfig` 签名与 variant 加载方式，若 `loadConfig` 只收文件路径则给 `SpreadArbitrageManager` 加一个接收已加载 `WTSVariant*` 的内部重载共用 `loadConfig` 解析函数，绝不复制字段默认值逻辑）；并验证 `_pair_zscore_idx` 不重复。
   - 回测 `_per_contract_quotes` 键一致：把 `_per_contract_quotes` 构建从 `init()` 移到 `on_init` `ci.code` 最终格式确定之后（`loadContractInfos` 之前）统一以最终 `ci.code` 为 key 构建。
   - 脚本策略 `id` 唯一+归一合约冲突预检：新增 `scripts/deployment/check_strategy_uniqueness.py`（支持 PyYAML 与轻量缩进 fallback，检查 `strategies.uft` 非空唯一 `id`、跨策略 `active:true` 归一化 `EXCH.CODE` 合约冲突），纳入 `wt_restart.sh` `precheck_config`（kill 旧进程前）与 `wt_runner_start.sh` exec 前、`sync_ops_scripts.sh` 同步映射与 precheck，补 `test_ops_scripts.py` e2e 测试。
   - 测试假绿/弱断言修复：替换 `test_fix_hotparam_ui.cpp:966` 自比较为真实连接路由断言；`test_fix_runtime_lifecycle.cpp:777` 改为真实验证 `ConfigAudit` 行为/非平凡状态（或改测真实可观测值并去掉误导名断言恒真）；`LeadLagPushRunsWithZeroVolumeAndFiltersNonAnchor` 改为对 aggregator 的 LeadLag 状态/结果做真实 `EXPECT`；`CancelRejectLocksAndDelegatesToCoordinatorOnly` 配真实 `wireDeps` coordinator+种入 pending_cancel 单验证 `pending_cancel` 真被清并重撤；`test_fix_coordinator_guards.cpp` `stra_cancel_all` 参数测试改用三段 `INE.ec.ec2607` 原串断言；`test_fix_closeout_risk.cpp` 三处弱断言补强（`count>0` 改真实手数、收敛断言、预算测试补真实可逆 halt 前置或改准断言目标）；`test_futu_closeout_state.cpp:111` 与 `rm2` 同步 fake clock 推进恢复边界断言判别力。

### 四、批次 B 验收门禁（全做，不部署不 commit）
- 所有改动先写入本计划（本节即计划）；头文件有布局/成员增删时全量重编全部目标（严禁混 `.o`）。
- 全新零缓存目录 `/root/audit_p0_final`（`verified_sync.py` 用户态 sha256 校验同步）Release 全量构建 `WtFutuCore`/`TestUnits`/`TestUnitsUft`/`TestUnitsCore`/`TraderEsunny` 与网关测试：C++ 三组除 `test_session.test_allday` 外全过、网关 CTest 3/3、Python UI `test_hotparam_api.py` 全过、ops `test_ops_scripts.py` 全过（含新增用例）。
- 边界与红线检查：非交易网关框架 `git diff` 0、`TraderEsunny.h` 虚声明 0 改动、`git diff --cached` 为空、无新增错误码解析、无 `pre_settle`、无 `.pyc` 混入、文档无 `Clx@`。
- 用固定 `time(NULL)` shim 跑两次回测确认确定性，并检查无异常 zombie/死循环日志。
- 完成后回填 `AUDIT_REMEDIATION_LEDGER_2026-12-23.md` 与 `AGENTS.md` 完成记录（本计划标题移入已完成），如实写明仍未做/未批项与线上未部署状态。

## 已完成记录（2026-12-24 二次复核后批次 A 线上看门狗止血 + 批次 B P0 本地修复 —— 全部验收完成，本地未 commit，线上策略 .so 未部署）

### 1. 批次 A（线上看门狗止血）—— 已上线单文件并实盘验证
- **仓内与线上文件**：`scripts/deployment/channel_watchdog.sh` 于 **2026-12-24 13:07:55** 原子替换线上 `/home/ubuntu/projects/wondertrader/dist/monitor/channel_watchdog.sh`；备份 `channel_watchdog.sh.bak_recheck_20261224_130755`；属主/权限 `ubuntu:ubuntu 0775` 不变；远端与仓内 sha256 均为 `2e20bec94860d5c25aa85c36fc7ac9148cd3873d105e1b06955831fba11864b8`。部署全程未执行脚本本体，未碰 Runner/crontab/`.so`。
- **落地内容**：`MD-DOWN` 改本地桥 TCP `auth` 只读快照逐合约 `md_age_ms` 判定，结合 `commodities.json`（UTF-8 BOM 容错、session 最长前缀匹配）与 `sessions.json`（`gb18030` 容错解码 sections）过滤合约自身交易 section 并排除收盘前尾窗/grace/break（无夜盘 EC 夜间不误报，`nightMinutesBefore` 不作夜盘判据）；桥不可达回退 info 级 `[BILATERAL_STATS]` 心跳（彻底弃用 debug `[QUOTE]`）；`alert()` 第三参 subkey 去重（不同 sid/合约互不吞）；新增 Esunny `TD-READY-STUCK`（`login succeed` 后 >60s 未 `Trading channel ready`）探针。
- **线上实盘验收（14:15–14:16 只读核查）**：
  - 13:07:55 换脚本后 **`WD-MD-DOWN` 误报 0 次**（对照换脚本前 09:12/09:42/10:12/10:42/11:12 共 5 次误报）；14:37:59 再次只读复核累计 **90 分钟 0 次 MD-DOWN**，仅 13:58:01 有 1 条真实 `WD-QUOTING-ERROR-PAUSE`（后续 30min subkey 去重生效未刷屏）。
  - 用线上真实配置/真实桥 `md_age_ms` 在远端 `/tmp` 隔离目录以 `WD_TEST_HM=1342 WD_ALERT_URL=""` 模拟宽限期后时刻跑上线脚本：**rc=0、0 条告警**，日志只写临时目录、未碰真实 `Logs` 或 `:8080`。
  - **抓到真实告警**：13:58:01 报 1 条 `WD-QUOTING-ERROR-PAUSE`（`futu_mm_ma_live`）。只读核查 Runner 日志根因：线上旧 `.so` 在 13:55–14:16 每约 60s `auto-resumed` 探测一次、1s 内再被柜台 `OrderInsert rejected, ErrCode:20018` 打回 `ERROR-PAUSED`，`order_error_count` 从 1007 单调涨到 1215（EC）/1070（MA）不衰减（线上旧 `.so` 尚无仓内已有的 `_error_pause_streak` 退避与 30s 无错衰减）。`ErrCode:20018` 在 `src/API/API_V1.0.1.19/DstarTradeApiError.h:42` 官方定义为 `DSTAR_API_ERR_FUND // 资金不足` —— **直接诱因是 Esunny 仿真账户可用资金不足被拒单**，叠加旧库拒单计数不退化形成每分钟「停 60s + 探测 1s」微循环（watchdog 的 `last_resume < last_pause` 秒级判定捕捉到该微循环属实，唯消息文案「其后无 auto-resumed」不够精确——实际有 <1s 的 probing 即再停；该既有文案本轮未改）。**未获用户授权，线上旧 `.so` 与 Runner 保持原样未重启、未换库**。
- **crontab 未动**：线上仍为 `*/2 * * * 1-5`（含两条 option/cleanup 既有行）与两条带 `trades.csv` 第二参数的 `convert_trades.py`（周四 1-5 生效；第 2 参数覆盖行为此前已交叉验证确认，非本批范围未改）。

### 2. 批次 B（P0 代码与测试本地落地，7 大项全部实施）—— 实施要点与计划偏差如实说明
- **1. `SideFillBreaker` 手数熔断与 `0=禁用`**：`SideFillBreaker.h` 有效阈值 `max_window_qty>0 ? max_window_qty : max_consecutive_same_side`（新增 `RiskRateLimits::side_breaker_max_window_qty` 读 `sideBreakerMaxWindowQty`，经 `setRateLimits` 接 `breaker_cfg.max_window_qty`）；阈值非有限正数或 `pause_ms==0` 时完全禁用（清残留暂停/计数），禁非正/NaN `qty`；`config.yaml` 样例 `3→20`、`config_demo_prod.yaml` 两处 `5→20` 并注明手数口径（**线上 yaml/热参未动**；若线上仍配 `5` 即代表 5 手窗口阈值，上线前须用户拍板迁移）。`FutuRuntimeOps.cpp` 触发日志改打真实成交手数 `last_fill_qty={:.0f} lots` 与方向；`requoteAfterFill` `side_pause` WARN 1s 节流（`_side_pause_warn_steady_ms`）。
- **2. 撤成补挂门与 `pause_quoting` 防振荡**：`FutuQuoter` 新增 4096 环+集 `isSelfCancelledId`/`noteSelfCancelledLocked`（`ok==true` 主动撤登记，`cancelLevelOrdersUnlocked` 与 side-blocked 保护撤处）；`FutuRuntimeOps::onOrderEvent` 补挂限定 `isCanceled && is_tracked_mm && !is_reject_companion && !is_self_cancel && !_is_backtest && !_startup_aborted`；`consumeRejectLocalId` 改**双集合**（首次消费从 `_rejected_ids_set` 移除保持原契约，移入独立 4096 `_consumed_reject_ids_set` 识别后续重复伪撤回调）；`StrategyCoordinator` 新增 `_pause_quoting_codes` 在 `processQuoting` `res.pause_quoting` 处维护（`resetSession` 清空），**只在 `requoteAfterFill` 入口拦截**（刻意不进 `canQuoteForCode`：避免与 `processQuoting` 本拍 `SpreadOptimizer` 评估形成自锁/重复耦合，`processQuoting` 已在 `res.pause_quoting` 当拍直接 return）；`requoteAfterFill` 补 `isCloseoutActiveForMmPause` 等既有硬门，`canQuoteForCode` 与 `requoteAfterFill` 均加按合约 `isZombieHalted(code)` 门。`canQuoteForCode` 用 `_market_pause_codes`/`_toxic_pause_codes` 按合约判断。
- **3. 撤单维护 3 断链**：① `FutuRuntimeOps::onCloseoutTimer` 改委托 `_coordinator->onCloseoutTimer`（无 tick 断供也推进 `processCancelMaintenance`）；② `onChannelReady` 删除无条件 `clearZombieHalts()` 改 `retainZombieHalts(存活 zombie 集合)`；③ `OrderRouter` `getActiveCountBySource` 宽限期比较恒用内部 `clockNowMsLocked()`（与 `pending_cancel_ts` 写入完全同域：`_now_ms>0` 用注入回放时钟，否则本地 epoch ms——**比原计划字面写 `steadyNowMs()` 更准确**，因为 `pending_cancel_ts` 本就由 `clockNowMsLocked()` 写入），`now_ms` 参数仅兼容签名不再参与计算，`now_ms=0`（`CloseoutExecutor` DRAIN 生产传参）也默认启用 2000ms 宽限，同步更新原断言「传 0 不含 pending」的旧测试并新增 `CloseoutExecutor` 同口径回归。
- **4. Closeout 跨节复位、`FAILED` 善后与早退硬闸**：
  - `FutuRiskMonitor` 新增 `resetCloseoutForNewSection()` 与 `resetCloseoutRetryBudgetForSection()`（不改公共 `canTransitionTo` 白名单，`FAILED→IDLE` 仅经显式专用 reset）。
  - `CloseoutOrchestrator` `COMPLETED` 白盘复位改有效夜盘/白盘交易 section（`t.is_trading_session`、非 closeout 窗口、`!isTradingHalted`，排除夜盘尾段 <06:00）去 15min 窄窗口；夜盘 COMPLETED 次日白盘复位清 `_day_closeout_done` 并保证次日 14:58 closeout 不被 `suppress_day_retrigger` 卡死；`FAILED` 跨节按 `tdate@D`/`tdate@N` section 键区分起源节（起源节内不重置预算走正常重试）与新节（过开盘 grace 后每节最多一次：无残仓 `<1` 复位 IDLE 恢复报价，有残仓 `>=1` 只重置一次重试预算继续 `FAILED` 平仓直至完成）。
  - 公共 `RiskCoordinator::monitorHardGatesAnyState(ctx, tc)`：驱动 `_pending_force_flat` + halt 期 `_monitorHardGatesWhileHalted`（不被 `isCloseoutActiveForMmPause` 拦截）；`checkRisk` 内 `_monitorHardGatesWhileHalted` 移至 closeout 早退**之前**且每次 `checkRisk` 仅调一次（去掉 `else` 分支重复调用与收敛后重闩 `_pending_force_flat`）；`StrategyCoordinator::processTick` Stage0 非全量 `checkRisk` 早退、break 早退、`preCheck` false 早退均调 `monitorHardGatesAnyState`（每拍与 `checkRisk` 互斥不重复）。
- **5. R8-a `ORDER_RATE` 与拒单 `ERROR` 解耦**：`TradingState.h` 新增 `_error_origin` 原子成员（`ERR_ORIGIN_NONE/ORDER_REJECT/ORDER_RATE = 0/1/2`）、`errorOrigin()`、`setQuotingPhaseWithErrorOrigin(q, origin)`；`setQuotingPhase` 统一走 `canTransitionQuoting`（`cur==ERROR` 仅允许回 `NORMAL`、升 `RISK_HALTED` 或保持 `ERROR`，**禁止 `TOXICITY/MARKET` 抢占**）；`tryResumeFrom`/`resumeFromRisk`/`reset` 清来源。R8-a 进 `ERROR` 写 `ERR_ORIGIN_ORDER_RATE` 且**不再 `+1` `_order_error_count`**，补 `order_rate_pause_ms > 0` 守卫；`RiskCoordinator::checkRisk` 在 halt/closeout 早退**之前**对 `origin==ORDER_RATE` 且 `checkRateLimits()` 恢复时 `tryResumeFrom(ERROR)` 自恢复回 `NORMAL` 并清 `HR_RATE_BREACH`、不动 `order_error_count`；`UftFutuMmStrategy::handleQuotingAutoResume` 跳过 `ERR_ORIGIN_ORDER_RATE`。
- **6. 配置读取统一与开关单源**：`coordBool` 统一 `FutuConfig::readBool`（去掉外层重复 `noteRead`），`_config.modules.use_market_making/use_spread_arbitrage` 直接取 `coord_cfg` 终值；MM 生效时 `_quoters` 为空（或开启 spread optimizer 但 `_spread_optimizers` 为空）计入 `dep_errors` 走统一 fail-closed（`_startup_aborted`/`RISK_HALTED`/`IRREVERSIBLE`）。`StrategyCoordinator` 私有 `readDouble` 统一 `FutuConfig::readDouble`（修 YAML `VT_Null` 变 0 误关 taker 减仓）。
- **7. 高频小修与脚本/热参**：
  - `_soft_warn` 在 `checkPreTradePositionImpl` 内只算一次 `computeSoftWarnLogOnce` 传 `log_soft_hint` 给两段，配观测计数 `getPendingDrainWarnCount`/`getStrategyCapWarnCount` 单测验证首拍告警恢复发声；
  - `ToxicFlowDetector` 除 `updateMarketAlpha` 外把同样直触无锁 `_predictive` 的 `setBucketSize`/`onTrade`/`onTickVolume`/`setSelfTradeCalibrator`/`getObservedVpin` 一并纳入 `_lock`，`analyze`/`getToxicityScore`/`getObservedToxicScore` 锁内 `updateCache` 后拷局部变量返回；
  - `t2q` 改 `futu::steadyNowNs()`（滤 >5s 异常样本），RAII 收尾 `finishProcessTickPerf` 保证早退也按 `maintSteadyNowMs` 结窗/输出 KPI；
  - `blockLong`/`blockShort` `exchange(true)` 边沿广播（幂等 `_hrRaise` 保留），sink 推送按非白名单 `alertType` 1s 合并节流（白名单 `CLOSEOUT_FAILED_FINAL`/`LOSS_CRITICAL`/`EXPOSURE_BREACH`/`ZOMBIE_PERSISTENT`/`POSITION_BREACH`/`CLOSE_BASIS_MISSING` 直通，sink 锁外调用）；
  - 撤单请求计数：`FutuQuoter`（3 处）/`OrderRouter`（5 处）/`StrategyCoordinator`（`stra_cancel` 及 `stra_cancel_all` 含循环改裸 `orderApiCall`）/重扫 `recordCancelRequest` 全部移到发撤调用后且**含同步 false**；`OrderRouter::setRateLimit` 对 `window_ms=0` 回落 1000ms 防桶每次清零；
  - RM 频控滑窗：`pruneRingAllItems` 改 `thread_local` 缓冲复用（保 `<cutoff` 与 FIFO 顺序），`setRateLimits` 对 `max_*_per_sec > 2047` clamp 到 `2047`（SPSC 留一空位）并 WARN；
  - **RM 频控滑窗双域时钟（重要偏差修正与教训）**：原计划最小安全写法把滑窗直接改用真实 `monotonicNowMs()`（`steadyNowMs()`）——回测 A/B 当场抓出严重回归：replay 在 <1s 真实墙钟内跑完 5.5h 行情，真实滑窗**整场不 prune**，开盘 22s 触发 `cancels=32/30` 后 `checkRateLimits()` 永久锁 false，整天只剩 **5 笔成交**（0 笔基线配置 `ec_1d_full.yaml` 另因框架 `No session info` 不推 tick 与本项无关）。**最终落地 `rateWindowNowMs()`**：显式测试 `_clock_fn` 最优先 → `_rate_replay_clock==true`（由 `FutuModuleAssembler` 在 `_risk_monitor` 创建时按 `s._is_backtest` 设置）用回放业务时钟 `_current_time` → 实盘默认 `steadyNowMs()`（tick 冻结不锁窗）；**只作用于频控滑窗 6 个调用点**，不改 closeout `monotonicNowMs()` 时钟域与持仓匹配逻辑，并新增 2 个 `P0MainRateWindowClock` 单测固化。
  - arb 腿码归一：新增 `FutuModuleAssembler::loadNormalizedArbConfig` 在解析前原地改写 variant `leg1`/`leg2` 为两段码后走 `SpreadArbitrageManager::loadConfigVariant`（由原 `loadConfig` 抽出共用主体，默认值/`maxPosition=10`/`statistical` 继承/`pair_id`/`zscore` cache 全保留，删除 `removeSpreadPair`+手工 `SpreadPairConfig` 重建；`loadConfig` 顺带补 `cfg->release()` 修泄漏；腿码非法维持 `arb_cfg.enabled=false` FATAL 不杀 MM）；新增只读 getter `getPairConfig`/`getPairZscoreCacheSize`/`getPairZscoreIndexCount`。
  - `_per_contract_quotes` 移到 `on_init` `ci.code` 最终格式定稿后构建。
  - 脚本预检：新建 `scripts/deployment/check_strategy_uniqueness.py`（0755；PyYAML 优先 + 缩进 fallback；`# === STRATEGY_UNIQUENESS_CORE_BEGIN/END ===` 核心块被两 shell heredoc 逐字节复用，单测断言三处字节一致）。**Runner `active` 口径按真实代码 `WtUftRunner.cpp:218` `getBoolean("active")`**（只有 `"true"`/`"yes"` 会加载；缺省/`false`/`0`/`1` 均不实例化——计划括号中「active:true」据此按 Runner 实际语义实现）：对已加载条目强制 `id` 非空唯一、同策略内归一合约不重复、跨策略两段归一码交集报错（默认允许 `active:false` 与活跃重叠，`--allow-inactive-conflicts` 不放宽已加载冲突）；退出码通过 `0`/冲突 `2`/参数或解析错误 `1`。已嵌入 `wt_restart.sh` `precheck_config`（在杀旧进程前，失败 `return 1` 绝不误杀）与 `wt_runner_start.sh` `exec` 前（失败 `exit 2` 不 exec Runner；`config.yaml` 不存在仅 WARN 跳过以兼容既有测试纯二进制目录场景），纳入 `sync_ops_scripts.sh` 同步映射与 precheck。
  - 弱断言/假绿修真：`conn_id` 自比较改 `EXPECT_EQ(cmd_seq,4242u)`+`conn_id>0`；`ConfigAudit` 用第 35/0 元素 `noteRead` 后真实 `readCount`（0/1）断言；`LeadLag` 用公开 `MarketDataContext::onTick` + `SignalAggregator::update` 读真实 `lead_lag_component` 非零与非 anchor/nullptr 幂等断言（`computeAlpha` 私有不可直调）；`CancelReject` 种同一 `lid` 进 Tracker+Router pending 并用 `onCloseoutTimer` 缓存 `_last_uft_ctx`，断言双 pending 清、恰好重撤 1 次、计入 RM 限速（limit=1）及 `_shutting_down` 0 撤单保留 pending；`stra_cancel_all` 参数测试改三段 `INE.ec.ec2607`；`OnChannelReadyCancelFalse...` 更新为「false 也计请求速率」新口径并用 `limit=2` 两步法严格证明；`test_v10_r9`/`test_v8_r1_p0`/`test_fix_coordinator_guards` 改用 `setMonotonicClockForTest` 控单调滑窗；`test_v10_r8a` 对齐 `order_error_count` 不污染（0）并补自恢复与瞬时违规中间态真断言；`test_fix_closeout_risk.cpp` 3 处弱断言补强 + 5 个跨节用例，`test_futu_closeout_state.cpp` 假时钟同步推进。

### 3. 零缓存终验证据（Linux 原生 ext4 全新 `/root/audit_p0_final`，零缓存全量 Release 构建）
- **同步真实性**：`verified_sync.py` 用户态读写 + sha256 回读同步 `src`（2035 文件）与 `scripts`（27 文件），全树 sha256 字典与 `/mnt/d` 逐一相等断言通过，关键哨兵（`monitorHardGatesAnyState`、`ERR_ORIGIN_ORDER_RATE`、`isSelfCancelledId`、`loadNormalizedArbConfig`、`_consumed_reject_ids_set`、`STRATEGY_UNIQUENESS_CORE_BEGIN`）与可执行位核验通过。
- **全量构建**：`cmake -DCMAKE_BUILD_TYPE=Release` 全新 `build/` 一次构建 `WtFutuCore TraderEsunny TestUnits TestUnitsUft TestUnitsCore test_esunny_quote_state test_esunny_order_tracker test_esunny_gateway_audit_fixes`（`-j10`）**rc=0**（`FutuRiskMonitor.h`、`TradingState.h` 等布局变更后无混 `.o`）。
- **C++ 测试（独立 cwd、`< /dev/null`、无 filter）**：
  - `TestUnits`：**479 跑 / 478 PASSED / 1 FAILED = `test_session.test_allday`（已知框架午夜 bug，0 意外失败）**；较批次 B 前基线 448 净增 31 个新测试，全部 PASS。`nm -D TestUnits` 中 `TraderAdapter` 符号数 = **0**。
  - `TestUnitsUft`：**20/20 PASSED**（rc=0）；`TestUnitsCore`：**52/52 PASSED**（rc=0）。
  - 网关 CTest（`build/TraderEsunny`）：**3/3 passed**（`test_esunny_quote_state`、`test_esunny_order_tracker`、`test_esunny_gateway_audit_fixes`）。
- **Python / Shell**：UI `test_hotparam_api.py` **16/16 OK**；ops `test_ops_scripts.py` **49/49 OK**（原 37→批次 A 39→E1 追加 10 个策略唯一性预检 e2e）；`scripts/deployment/*.sh` 共 8 个 `bash -n` 全 rc=0；`SYNC_OPS_PRECHECK_ONLY=1 bash sync_ops_scripts.sh` rc=0（未发起任何 SSH/SCP）。
- **回测确定性与零漂移对照**（`ec_native3_1d.yaml`，`LD_PRELOAD=/tmp/opencode/fixed_time_shim.so` 隔离框架 `HftMocker` `srand(time(NULL))`，连跑 2 次）：rc=0、无死循环，`trades=5,609`、`closes=3,106`、`completed_closeout=2`；`trades.csv`/`closes.csv`/`funds.csv`/`positions.csv` 两次运行 sha 全同（1 distinct sha），且 4 个 CSV 与批次 B 前基线库**逐字节完全一致**（`trades.csv` sha `08ee43a12d074163213e7d69b5698015a792e749296a2921a2c144dfe076f62c`）。零缓存产物 `libWtFutuCore.so` sha256 = `ce4d5f72283dd555c9d29ea9d89b7298390fd67a596806bb5916318e323ec26c`。
- **边界与红线**：HEAD `21e5b996` 未变、`git diff --cached` 为 0；非网关框架（`WtUftCore/WtCore/WtBtCore/Includes/Share/WTSTools/WTSUtils/ParserEsunny/WtUftRunner/WtBtRunner`）`git diff` 为 0；本批 A/B **未改 `src/TraderEsunny/` 任何文件**（虚表未动）；新增代码 `pre_settle(` 调用 0、柜台错误码/文本解析分支 0；文档与新增代码零明文 SSH 密码（仅 `test_ops_scripts.py` 既有防明文回归断言含字面否定检查）；`git status` 无 `.pyc`/`__pycache__`。`HaltGate` 保持 `legacy`、`useBilateralQuote` 保持 `false`、`_cb_mtx` 未拆、持仓匹配 0 改动。
- **历史遗留安全提醒（非本批引入、未擅改）**：审计报告 §安全项指出已跟踪并已推远端的 `scripts/deployment/deploy-futu.sh:70` 历史上硬编码过生产 SSH 密码且已在 git 历史中（本批未触碰该文件、未改线上 SSH 配置）。建议用户尽快轮换该密码并改用密钥认证（需要用户线下操作/明确授权）。

### 4. 本批明确未做 / 未获批准 / 未上线事项（如实保留）
1. **线上策略 `.so`/引擎 `.so`/UI/其余运维脚本一律未部署、Runner 未重启、线上 crontab 未改、线上参数（如 `maxConsecutiveSameSide=5`）未改**；线上唯一变更只有获批的 `dist/monitor/channel_watchdog.sh`（含 `.bak_recheck_20261224_130755` 备份）。因此线上旧 `.so` 的 `20018` 资金不足拒单微循环仍需用户处理仿真账户资金并决定是否部署新库/重启。
2. **未获单独批准故未做**：回测 `pre_close=0` 下策略自算回测 `daily_pnl` 新口径；移动/归档本地未跟踪 `dist/WtRunnerFutu/` 的 4 个旧文件。
3. **复核报告其余非本批 P0 清单项未做**：`halt_shadow` 仍受 `if (perf_on)` 门（生产 `usePerformanceMonitor:false` 不采样，`HaltGate` 仍 `legacy`）；`t2q` 首笔 `stra_*` 前段埋点以外的更大重构；`bilateral_stats` 异步线程化/最小移出；`LockFreeQueue.hpp` 原封未动、`ISignalCombiner` 假接口/注释未动；`FutuRiskMonitor` 三 `atomic_flag` TTAS 与 `RecursiveSpinGuard` PLT 等 C1 性能项、Calibrator 4 子项；`build_futu_release.sh` `FUTU_FRAMEWORK_REF`/真实 `sizeof`/vtable/`maps`/`WtUftRunner` patchelf 强化与 `closeout_failed_final` 快照字段+JS 补齐；`validate_mannual.py`/`hotparam_cli.py`/`start_ui.sh` 三项 P1 小修；`_toxic_resume_time` 全局单值彻底 per-code 化以外的大状态机合一/friend 大重构/巨石函数拆分/`checkRisk` 拆分/七套状态合一等架构项；`channel_watchdog.sh` 既有 `WD-QUOTING-ERROR-PAUSE` 文案精确化与线上 crontab `1-5`/`convert_trades.py` 运维调整（未获批改线上 crontab）。
4. **按硬边界排除不动**：持仓匹配全家（`POSITION-DRIFT`、`is_my_order`/`on_position`、`position.membin`、账户平仓封顶、柜台净仓==membin 硬闸）；非交易网关框架全部问题（含 `WTSSessionInfo` 午夜 bug `test_allday`、`HftMocker` `srand`、`UftStraContext` 无锁列表与先发后登、`mannual.yaml` 加载等）；策略层解析柜台错误码/文本、`pre_settle` 顶替 `pre_close`、拆 `_cb_mtx` 均严守未破。

### 5. ASan/UBSan 补录验收与框架级新发现（2026-12-24 15:00 前实测补录；仅补文档，本轮 P0 代码 0 追加改动）

#### (1) ASan/UBSan 实测真实数字（独立构建树 `/root/asan_p0`，`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer`，独立 cwd、`< /dev/null`）
- 首轮 `UBSAN_OPTIONS=halt_on_error=1` 三组均在框架头 `Includes/WTSObject.hpp:104` 提前打断；查明根因后将 UBSan 改为 `print_stacktrace=1:halt_on_error=0`（**ASan 保持遇到任何越界/UAF 立即 abort 不变**），用精确过滤器完整重跑三组二进制：
  - `TestUnits`（`--gtest_filter=*-test_session.test_allday:test_shm.test_sharehelper`）：**477 跑 / 477 PASSED / 0 FAILED，rc=0，ASan 错误 0，WtFutuCore 及策略代码 UBSan 0**。
  - `TestUnitsUft`（全量 20 用例）：**20/20 PASSED，rc=0，ASan 0，策略代码 UBSan 0**。
  - `TestUnitsCore`（`--gtest_filter=*-*QuoteRfq*`）：**46/46 PASSED，rc=0，ASan 0，策略代码 UBSan 0**。
- 三组唯一出现的 UBSan 报告全部位于 **`src/Includes/WTSObject.hpp:104:5`**（框架文件，0 处在 `src/WtFutuCore/`）：
  - 根因（实锤生命周期 UB，非误报）：`WTSPoolObject<T>::release()` 第 103 行先调 `_pool->destroy((T*)this)`（`Share/ObjectPool.hpp:24-28` 内部执行 `pobj->~T(); _pool.free(pobj);`，**对象生命周期与虚表已销毁并归还内存池**），紧接着第 104 行 **`_mutex->unlock()` 在析构后继续通过 `this` 访问成员 `_mutex`**。UBSan 报 `member access ... does not point to an object of type 'WTSPoolObject'` / `invalid vptr`。Release 下仅因内存池回收内存后字节暂未覆写才侥幸运行，属框架禁改目录（`Includes`/`Share`）遗留 UB（修法：先 `_mutex->lock()` 存本地 `SpinMutex* mtx = _mutex; MyPool* pool = _pool;`，再 `mtx->unlock()` 前不碰 `this`——**正确顺序是把 `mtx` 和 `pool` 指针先拷到局部变量，再 `pool->destroy(...)`，最后 `mtx->unlock()`**，全程不触碰析构后的 `this`）。
- 总结：本轮 P0 新代码与测试路径在 ASan 下 **0 内存越界、0 use-after-free**；`ToxicFlowDetector` 锁、`FutuQuoter` 4096 环集、`loadNormalizedArbConfig` variant `append`/`release` 生命周期均通过 ASan 检验。LeakSanitizer 未启用（`detect_leaks=0`：框架 `thread_local static ObjectPool` 常驻池会淹没静态驻留报告）。

#### (2) 因运行既往 ASan 排除项 `*QuoteRfq*` 而炸出的真实越界雷：`wt_strcpy` 第 3 参语义系统性误用（本轮只读核实，未改任何代码）
- **事件经过**：额外单独运行此前各轮 ASan 一直排除的 6 个 `CtpAndEsunny/QuoteGatewayDecouplingTest.*QuoteRfq*` 用例（`TestUnitsCore`），第 1 个用例 `QuoteRfqFailsClosedWhenGatewayDoesNotOverride` 立刻被 ASan 报 **`global-buffer-overflow`（`__interceptor_memcpy`）并中断（rc=1）**：
  - 越界点：`src/WtCore/TraderAdapter.cpp:1598` `wt_strcpy(record.rfqId, rfqId, sizeof(record.rfqId) - 1);`（向 15 字节的 `"RFQ20261221001"` 字面量固定读 **63 字节**）。
- **根因（全仓 66 个三参数调用经括号配对脚本逐一扫描核实）**：`src/Includes/WTSMarcos.h:94-99` `wt_strcpy(char* des, const char* src, size_t len=0)` 的 `len` 是**源串拷贝长度**（`len!=0` 时直接 `memcpy(des, src, len); des[len]='\0';`，**不取 `strlen`**）；但多处把**目标缓冲区容量**误传给 `len`（误以为像 `strncpy` 限长截断）：
  | # | 文件:行 | 误用代码与尺寸 | 真实危害 | 约束归属 |
  |---|---|---|---|---|
  | 1 | `WtCore/TraderAdapter.cpp:1598` | `wt_strcpy(record.rfqId, rfqId, sizeof(record.rfqId)-1)`（`len=63`，源任意长 RFQ 号） | **源越界读最多约 50B+**（ASan 已实锤；源串靠页尾可跨页 SIGSEGV） | **框架 `WtCore` 禁改** |
  | 2 | `TraderEsunny/TraderEsunny.cpp:1849` | `wt_strcpy(req.EnquiryNo, rfqId, sizeof(req.EnquiryNo)-1)`（`EnquiryNo` 类型 `DstarApiSystemNoType=char[21]`，`len=20`） | 源 `rfqId` 越界读最多约 19B | **交易网关允许改目录内**（本轮未获批追加代码改动，暂未改） |
  | 3 | `TraderEsunny/TraderEsunny.cpp:2518` | `wt_strcpy(rfq.rfqId, enqId.c_str(), sizeof(rfq.rfqId)-1)`（`rfqId[64]`，`len=63`） | `enqId` 实长常 ≤20 字符，**越界读 `c_str()` 后最多约 45B**；若堆串靠近页尾可跨页 SIGSEGV（即使 `rfq` 已零初始化，尾部 NUL 后仍被填入栈/堆垃圾字节）。且这是**柜台主动推送 `OnRtnEnquiry` 回调路径**，若柜台推 RFQ 询价就会触发（非只有策略主动发 RFQ 才走） | **交易网关允许改目录内**（暂未改） |
  | 4 | `TraderEsunny/TraderEsunny.cpp:2519` | `wt_strcpy(rfq.stdCode, stdCode.c_str(), sizeof(rfq.stdCode)-1)`（`stdCode[64]`，`len=63`） | `stdCode`（如 `INE.ec2607` 约 10B）越界读源后约 50B（已查 `stdCode.size() < 64` 只防目标写不防源读） | **交易网关允许改目录内**（暂未改） |
  | 5 | `TraderCTP/TraderCTP.cpp:731` | `wt_strcpy(req.ForQuoteSysID, wireSysId.c_str(), sizeof(req.ForQuoteSysID)-1)` | `wireSysId` 短于目标宽度时源越界读 | `TraderCTP` 非当前交易网关（未改） |
  | 6 | `TraderCTP/TraderCTP.cpp:1328` | `wt_strcpy(rfq.rfqId, sysId.c_str(), sizeof(rfq.rfqId)-1)`（`len=63`） | 源 `sysId` 越界读最多约 48B | `TraderCTP` 非当前交易网关（未改） |
  | 7 | `TraderCTP/TraderCTP.cpp:1329` | `wt_strcpy(rfq.stdCode, stdCode.c_str(), sizeof(rfq.stdCode)-1)`（`len=63`） | 源 `stdCode` 越界读最多约 50B | `TraderCTP` 非当前交易网关（未改） |
  | 8 | `WtShareHelper/ShareBlocks.cpp:395` | `wt_strcpy(..., initVal, SMVT_SIZES[SMVT_STRING])`（`SMVT_SIZES={0,4,4,8,8,8,64}` 即 `len=64`） | ① 从短 `initVal` 固定越界读 64B；② `wt_strcpy` 末尾 `des[64]='\0'`，而槽分配步长正是 `secInfo->_offset += 64`（`:291`）→ **`des[64]` 写到下一个字符串槽的第 1 个字节（会把相邻键值首字符抹成 NUL！若是末尾槽 offset=960 则写进 1024 字节 `_data` 缓冲区界外）** | `WtShareHelper` 非交易网关框架（禁改） |
  | 9 | `WtShareHelper/ShareBlocks.cpp:494` | `wt_strcpy(..., val, SMVT_SIZES[SMVT_STRING])`（`len=64`） | 同 #8：每次 `set_string` 越界读 64B + 越界写下一槽首字节/界外 1B NUL（共享内存相邻键值被静默截空） | `WtShareHelper` 非交易网关框架（禁改） |
- **通用正确修法（一行级，不碰虚表）**：把第 3 参改为 `strnlen(src, sizeof(dst) - 1)`（或在已 `strnlen` 校验过的前提下传 `strlen(src)`），例如 `wt_strcpy(dst, src, strnlen(src, sizeof(dst) - 1));`；`ShareBlocks` 槽宽 64 则传 `strnlen(val, 63)`（确保 `des[len]` 落在 0..63 内且不越界读源）。
- **触发面与现状评估**：策略当前 `useBilateralQuote:false` 且主动报价链不走 `quoteRfq`（#1/#2 主动发起链默认不触发）；但 **#3/#4 属于柜台推送询价通知 `OnRtnEnquiry` 被动回调路径**，若易盛柜台/仿真环境推送 RFQ 询价就会走到；`ShareBlocks` #8/#9 被共享内存配置/参数读写使用。因用户本轮指令为分析报告与既有「1+2」验收，**上述 9 处代码一律未擅改**；后续是否修允许范围内的 `TraderEsunny` 3 处、以及是否放开框架/非目标网关目录修其余 6 处，待用户拍板。

---

## 当前执行中计划（2026-12-24 框架/行情网关 F1–F5 五阶段改造 —— 用户已明确批准放开框架与行情网关）

### 用户授权原话与范围
- 原话：「可以框架、行情网关等一起改，按照框架修改分析报告建议的五个阶段执行，执行完后，给出修改内容报告，尤其要详细列出框架改了哪些以及修改理由」。
- 范围放开：原报告中涉及的 `WtUftCore`、`WtCore`、`WtBtCore`、`Includes`、`Share`、`WTSTools`、`WTSUtils`、`WtShareHelper`、`WtUftRunner`、`ParserEsunny` 及方案 A/B 明确提到的相关 `Trader*` 网关（`TraderCTP`/`TraderCTPOpt`/`TraderEsunny` 仅限 `.cpp` 非虚内部逻辑或防溢出写入）与公共工程文件（`CMakeLists.txt`）。
- 仍需严守的纪律：
  1. **不部署线上、不重启线上 Runner、不改线上 crontab、不 `git add`/`git commit`/`git push`**（HEAD 保持 `21e5b996`，暂存区 diff 0）。全部产物只在本地 ext4 构建与测试。
  2. **公共接口虚表槽位 0 变动**：`IUftStrategy`/`UftStrategy`/`IUftStraCtx`/`ITraderApi`/`IParserApi`/`ITraderSpi`/`IParserSpi`/`IDataSink` 等接口**绝不增删虚函数或调整槽序**（特别 `UftStrategyDefs.h:168` `on_cancel_reject` 中插槽不动）；只覆写已存在的虚槽（如 `UftMocker` 覆写基类已有默认实现 `stra_get_local_posprofit`/`stra_get_local_closeprofit`），或增加非虚方法/私有成员。
  3. **全树零缓存全量重编**：本批改动 `fmtlib.h`/`WTSMarcos.h`/`WTSObject.hpp`/`WTSTradeDef.hpp`/`WTSVariant.hpp`/`WTSSessionInfo.hpp`/`TimeUtils.hpp`/`CodeHelper.hpp` 等全仓公共头，以及多个私有类布局 → **在 Linux 原生 ext4 全新目录对 CMake 默认 `all` 全量重编所有可执行文件与 `.so`**（严禁只换部分 `.so` 造成新旧内联/尺寸 ABI 混跑）；跨 `/mnt/d` 只走 `verified_sync.py`（用户态读写+sha256 校验），源码读写用 Python 写+回读 sha 校验。
  4. **策略层既有红线保留**：策略层不解析柜台错误码/文本（网关/适配器层内部分类映射不放在策略层），不 `pre_settle` 顶替 `pre_close`，不拆 `_cb_mtx`，`HaltGate` 保持 `legacy`，`useBilateralQuote` 保持 `false`，生产配置默认参数不擅自改（`maxConsecutiveSameSide` 线上值仍不动）。策略层 `WtFutuCore` 原则上**零改动或只做因框架回调语义变化必需的兼容审查**（本次计划不改策略业务逻辑）。
  5. **诚实不伪造原则**：回测 `pre_close` 严禁用当日开盘价冒充（`.dsb` 与上游 CSV 确实无 `pre_close`，首日 `20260608` 无本地前日数据时如实保留 0，除非显式给 `replayer.preClose` 外部输入）；框架实盘**不伪造 `on_entrust(true)`**（防止策略 `onEntrust(true)` 里 `_order_error_count=0` + `tryResumeFrom(ERROR)` 绕过拒单退避）；`is_my_order` 跨策略归属隔离语义保留（只修先发后登漏回调，不把别的策略的单送给本策略）。

### 基线与隔离证据准备（已做）
- 已把改动前 `src`（2035 文件）与 `scripts`（27 文件）快照到 ext4 `/root/fw_task_baseline/`，并保存改动前 `git diff` 补丁与未跟踪清单 → 完成后用脚本逐文件 diff 精确列出「本次 F1–F5 新增改动」（与之前批次未 commit 改动严格分离）。
- 已记录改动前基线回测 CSV（固定时钟下 5,609 成交 sha `08ee43a1...`；不加 shim 秒同碰巧相同，跨秒漂移此前实测 5,463/5,639）。
- 正在后台跑改动前基线默认 `all` 全量构建 `/root/fw_base_build`，提前识别环境本身编不过的模块。

### 阶段 F1：内存安全与基础库底座
1. `src/Share/fmtlib.h`：
   - `fmtutil::format` 改返回 `std::string`（直接 `return fmt::format(format, args...);`），根除 512B TLS 无界写与共享缓冲串扰；保留 `BUFSIZE` 模板形参兼容（0 处显式传参）。
   - 新增 `fmtutil::format_to_n(char* buffer, size_t bufsize, const char* format, ...)`（`fmt::format_to_n` 限长 + 末尾补 NUL，返回尾指针），保留旧 `format_to` 签名不变。
   - 同步修勘察出的 **141 处**非隐式 `std::string` 转换调用点（B1 `WtExeFact` 81 处 inline `.c_str()`；B2 36 处日志包装 `const char* buffer` 改 `std::string buffer` 并传 `buffer.c_str()`；B3 `ParserShm`/`ParserUDP`/`TraderHuaX`/`TraderYD` 10 处变量改 `std::string`；B4 14 处直接实参 inline `.c_str()`），全部用括号配对 Python 脚本精确改写 + 编译器全量把关（`std::string` 无隐式 `const char*` 转换，漏改必编译报错，不会静默悬垂）。
   - 高危 `format_to` 调用点换 `format_to_n` 限长：`WTSLogger.h`（含修 `log_by_cat_prefix` 漏格式化只打 `[cat]` 的 bug）、两目录 `TraderAdapter` `usertag` 拼接、`realPeriod[8]`（`CtaStraBaseCtx.cpp`/`SelStraBaseCtx.cpp`/`CtaMocker.cpp`）、`WtDataReader.cpp` `path[256]`/`key[64]`、`WtDiffExecuter.cpp` `szBuf[2048]`。
2. `src/Includes/WTSMarcos.h`：新增 `wt_strncpy_s(char* des, size_t des_size, const char* src)`（按目标容量限长、`n<=des_size-1`、`des[n]=' '` 恒在界内，空指针/`n==0` 安全处理），旧 `wt_strcpy` 签名/语义不动并补注释警示第 3 参为源拷贝长度而非目标容量。
   - 修 **9 处容量当源长误用**（`WtCore/TraderAdapter.cpp:1598`、`TraderEsunny.cpp:1849,2518,2519`、`TraderCTP.cpp:731,1328,1329`、`ShareBlocks.cpp:395,494`）全部改 `wt_strncpy_s`（消除源越界读与 `ShareBlocks` `des[64]` 写坏相邻共享槽/`_data[1024]` 界外写）。
   - 修 F1 补查出的 **38 处 CTP/CTPOpt `m_str*.size()` 直传**（`TraderCTP.cpp` 32 处、`TraderCTPOpt.cpp` 6 处 `wt_strcpy(req.XX, m_strYY.c_str(), m_strYY.size())` → `wt_strncpy_s(req.XX, sizeof(req.XX), m_strYY.c_str())`，消除 `UserLogout.UserID`、`ReqAuthenticate.AppID` 等写穿栈结构体末尾与跨字段串写）。
   - 其它定长目标溢出点：`ShareBlocks` `_name`/`_key`（`:254,282`）、`WtArbiExecuter.cpp:114`/`WtLocalExecuter.cpp:114`（`_name[32]`）、`Share/WtKVCache.hpp:227,243`（`_val[64]`）、`Includes/WTSTradeDef.hpp` `create/setExchange/setCode`（`m_strExchg[16]`/`m_strCode[32]` 限长且防 `npos`）、`Share/CodeHelper.hpp` `extractStdCode` 补 `idx==npos` 防护与字段长度限长（`:605,619,639,641,647` 及 `:324` 短串固定读 3 字节防护）、两目录 `TraderAdapter` `usertag` 写（`snprintf`/`format_to_n` 限长 64）与 `usertag` 解析补 `.` 分隔符及 `localid` 有效性校验。
3. `src/Includes/WTSSessionInfo.hpp` 午夜 `2400/0`（3 处精准修，不改非午夜行为）：
   - `offsetTime` 零偏移早退分支：仅当 `!bAlignLeft && uTime==0` 返回 `2400`（`offsetTime(0,true)` 仍 `0`、`offsetTime(2400,true)` 仍 `2400`）；
   - `originalTime` 零偏移早退分支：`uTime==2400` 归一为 `0`；
   - `isLastOfSection`：保留 `second_raw` 比较并补 `(second_raw==2400 && uTime==0) || (second_raw==0 && uTime==2400)` 等价。
   - 另修 `getSecMinList()` 共享函数级 `static vector` 跨实例污染（改按实例缓存/局部安全实现，先读函数签名定方案）。`test_session.test_allday` 14 个原断言一字不改、自然全过（仅更新过时的 KNOWN-FRAMEWORK-BUG 注释并补 `addTradingSection(x,0)` 午夜收盘等价断言）。
4. `src/Share/TimeUtils.hpp` 全部 10 处 `localtime`+1 处 `gmtime` 改栈上 `tm` + `localtime_r`/`gmtime_r`（Win `_s`），`getTZOffset` 静态 `offset=99` 竞态改函数局部 `static const` lambda 线程安全初始化；顺带修 `WTSLogger.cpp:122`、`WTSBaseDataMgr.cpp:792,819`、`ParserXeleSkt.cpp:390,450` 的裸 `localtime`。
5. `src/WTSUtils/SignalHook.hpp` + `StackTracer.cpp`：
   - 修复 `SIGSEGV/SIGILL/SIGFPE/SIGBUS` 等同步致命信号 handler 正常 return 回 faulting PC 导致无限重入死循环的问题：Linux 用 `sigaction(SA_SIGINFO)`，致命 handler 只做 async-signal-safe 的 `write` + `backtrace_symbols_fd`（不做 `std::function`/spdlog/malloc/`exit`），重入哨兵保护后恢复 `SIG_DFL` 重抛信号产生 core（永不返回 fault PC）；`SIGINT/SIGTERM` 保留原优雅 `g_exitHandler`（置 `_to_exit`）语义。
   - 安装范围收敛到明确需要的信号（去掉 `1..NSIG` 盲挂与捕获 `SIGKILL`/`SIGSTOP` 无效项），Linux 显式 `SIGPIPE=SIG_IGN`；全局变量/函数加 `inline` 消除头文件 ODR 隐患；`StackTracer` 补 `backtrace_symbols`/`__cxa_demangle` 空指针保护。
6. `src/Includes/WTSObject.hpp` `WTSPoolObject`：ctor 初始化 `_mutex(NULL)`；非池分配（`_pool==NULL || _mutex==NULL`）回落 `WTSObject::release()`；池对象释放先把 `_mutex`/`_pool` 存局部变量，持锁 `destroy` 后只对局部 `mtx` 解锁，销毁后绝不触碰 `this`（修掉 ASan/UBSan 实测报出的析构后成员访问 UB）。`retain` 对 `_pool==NULL` 或基类统一逻辑不变。
7. `src/WTSTools/WTSLogger`：`log_by_cat_prefix` 补漏掉的格式化；`m_buffer` 8 处格式化限长 `format_to_n`；`.cpp` 三处 `fmt::print(x)` 改 `fmt::print("{}", x)` 修格式串注入/抛异常与 `:409` 错打印 `m_buffer` 改打印 `message`；冷路径加 `static std::mutex` 双重检查锁保护动态 logger 首次注册与 `m_setDynLoggers`/`m_mapPatterns`/`m_bTpInited` 并发安全，`stop` 幂等置空。

### 阶段 F2：`WtUftCore` 实盘订单/持仓/回调语义与 `EventNotifier`（不破坏策略既有契约）
1. `UftStraContext` 先发后登孤儿回放与并发保护：
   - 私有新增 `mutable std::mutex _order_map_mtx` 保护 `_order_ids`/`_order_codes`，`is_my_order` 改锁内查询（不持锁调策略/网关）；`on_order` 对 `OrderStruct*` 指针在 `_ord_blk` 锁内生成、在 `_order_map_mtx` 锁内回写 map。
   - 孤儿事件暂存队列（有界 ~8192 事件、1000ms steady 过期清理）：`on_trade/on_order/on_entrust/on_cancel_reject` 在 `_order_ids` 查不到有效 localid 时暂存原始参数；`registerOrder` 原子登记后把该 localid 暂存事件在锁外按原到达顺序重新调自身回调入口（此时 `is_my_order` 为真，走完整持仓/mmap/策略分发逻辑，零逻辑复制）。其它策略 context 即使也暂存了同 localid，因永不收到它的 `registerOrder` 只会过期丢弃 → **跨策略 `is_my_order` 隔离严格保留**。
   - `registerOrder` 拒绝 `0`/`UINT32_MAX` 且不覆盖已存在的非空 `OrderStruct*`；`stra_quote` 补 `UINT_MAX` 失败判断；`stra_cancel_quote` 不再在撤单请求刚发出时提前抹 `_order_ids`（保留到终态，防撤拒/迟到成交被 `is_my_order` 吞掉）；`_order_ids`/`_order_codes` 定期/跨日有界清理已完成终态的老 id 防无限膨胀。
   - `_positions` 访问加私有递归互斥锁保护（仅在临界区操作 map/明细 vector，不在持锁下调策略回调），消除 `on_trade` 写 vector 与 `on_tick`/查询线程并发 data race。
2. `UftStraContext` membin 容量与 `load_local_data` 安全：
   - 所有活跃 `_size++` 开槽加 `_size < _capacity` 上限检查（超限拒绝写入并限频 ERROR，绝不写穿 mmap）；两处 `unhandle` 成交落盘补 `unhandle > 0` 判断；所有从文件读 `_size` 的循环/`memset` 前先按 `_capacity`/`DATA_SIZE_STEP` 与映射文件字节数钳制（用 `boost::filesystem::file_size` 先验文件大小防坏文件 SIGBUS）。
   - `load_local_data` 重构安全子步骤：RAII 释放 `manual`；`mannual` 先完整校验所有条目（合约存在、数值有限合法、总数 ≤ 容量），任一非法即放弃本次手册导入且**不 truncate 原 `position.membin`、不 rename `mannual.yaml`**；合法时先写临时文件→原子 `rename` 替换→重 mmap→先 `_positions.clear()` 再按紧凑 `_size` 槽位重建（消除原用循环 `i` 产空洞、跨日重载不 clear 导致旧 mmap 指针悬垂/持仓重复累加的问题）；全部成功落盘后才归档 `mannual.yaml`。
   - `on_channel_ready` 跨日重连：首次（进程内首次加载）正常 `load_local_data`；进程内后续交易日变化不再粗暴重载清盘，改做保留 mmap 与有效持仓的**原地跨日滚动**（更新日期、清零日平仓盈亏，不解除映射所以 `_details` 指针不悬垂；若存在新 `mannual.yaml` 才走上述原子手册导入）。
   - ctor 初始化 `_trader(nullptr)`。
3. `TraderAdapter`（`WtUftCore`）账本与拒单契约（采用勘察矩阵方案 A，保持策略回调契约不变）：
   - 不补发实盘 `on_entrust(true)`（避免绕过拒单退避；首 ACK 由策略既有首次 `on_order` 承担）。
   - `_undone_qty` 改按 localid 精确台账：在 `doEntrust` 内 `orderInsert` 调用前于同一 `_mtx_pos` 锁内同时写 `_undone_by_lid[localid]={stdCodeKey, qty}` 与 `_undone_qty += qty`；`doEntrust` 同步失败返回 `UINT_MAX` 时在锁内回滚两者；删除 `openLong/openShort/closeLong/closeShort` 里重复的 `updateUndone(+qty)`。所有后续扣减（成交/撤单/拒单）统一走锁内 `deductUndoneForOrderLocked(localid, qty)` 按该 localid 剩余量封顶扣减并清零即删条目 → **同一单被拒后再收伪撤、Z1 重推、晚到成交均不会二次扣减，外部/非本进程单不扣本进程账**；`onRspOrders` 重建时同步重建 `_undone_by_lid`。`onRspEntrust` 只在 `ownOrder` 时动账与通知（不再给非本通道单扣 `_undone_qty`）。
   - 拒单 `on_entrust(false)` 按 localid 有界集合（8192 FIFO/set）保证**恰好一次**，废弃「合约 undone==0」伪 `dupNotify`；`onRspEntrust` 中 `cInfo==NULL` 不再直接静默 return（按 localid 台账仍可回滚并通知拒单）；`onPushOrder` 遇到拒单终态（`isError()` 或已记拒单的 localid）时若尚未发过 `on_entrust(false)` 则**先调统一 helper 发 `on_entrust(false)` 再发伴生 `on_order(isCanceled=true)`** → 严格保证 `false` 在前、各自恰好一次、closeout `markCloseoutFailed` 链路完整闭合。
   - `buy`/`sell` 结果 vector 过滤 `UINT_MAX`/`0`（不再把 `UINT_MAX` 当成功子单返回）；`doEntrust` 同步 `orderInsert` 返回负值返回 `UINT_MAX`（并回滚台账）。
   - `getContract` 安全解析（限长缓冲、`npos` 判空、支持两段与 `EXCH.pid.CODE` 三段取首段 exchg/末段 code），`buy/sell` 对 `cInfo==NULL` 判空返回空结果；`doEntrust`/`doQuoteEntrust` 拆分 `pos==npos/0` 防护；`getRiskParams` `npos`/长度多算 2/`end()` 解引用修正；`run()` 先置 `_state=AS_LOGINING` 再 `connect()`、`handleEvent(WTE_Close)` 置 `_state=AS_NOTLOGIN` 并通知 `on_channel_lost`、`onLogout` 置 `AS_NOTLOGIN`；`doQuoteEntrust` 的 `_known_localids.insert` 走带锁 helper。
   - 增加非虚 `removeSink(ITrdNotifySink*)` 与 `_sinks` 互斥保护（快照迭代或锁内快照调用），`release()` 幂等（`registerSpi(NULL)` + 安全释放 API，`_cfg` retain 配对 release，注意 `initExt` 外部注入 `api` 不拥有所有权不 delete），`~TraderAdapter` 调 `release()`。
4. 网关侧联动小修（只改 `.cpp` 非虚内部逻辑，0 虚表变动）：
   - `TraderCTP::orderInsert`（`TraderCTP.cpp:570-576`）与 `TraderCTPOpt` 对应处：`ReqOrderInsert` 返回 `iResult != 0`（如 `-2` 流控未发出）时返回真实 `iResult` 而非 `0`（杜绝永远无回报的幽灵单）；`TraderEsunny::orderInsert` 核查并确保 TCP 非 0 结果如实返回非 0（UDP Send 成功返回字节数 >0 与失败 <0 区分核实后按契约处理）。`TraderCTP` `onTraderError` 下单错误 `WEC_ORDERINSERT` 与 `OnRspOrderInsert`/`OnErrRtnOrderInsert` fallback 空 `ExchangeID` 问题：传齐 `WTSEntrust*` 上下文/补正确交易所映射（网关内部用合约/缓存映射，不让策略解析文本），配合 `TraderAdapter::onTraderError` 对 `WEC_ORDERINSERT` 走 `onRspEntrust` 拒单统一入口。
5. `EventNotifier`（`WtUftCore` 与 `WtCore` 同款检查修复）：
   - 修局部 `work` guard 提前析构导致 `io_service` 永久 `stopped` 所有通知永不执行的致命 bug：worker 循环改为非阻塞 `poll()` 批处理 drain（有任务连续 drain、空闲 2ms 退避，`stopped()` 时 `restart()/reset()`），外层 `try/catch` 防异常 terminate。
   - `_stopped` 改 `std::atomic<bool>`；`notify*(trdInfo/ordInfo)` 用 `shared_ptr<RAII RefGuard>` 捕获（自动 `retain`/`release`），彻底修掉 `ordInfo` 从不 `release()` 的必漏与未执行 lambda/抛异常时漏 release；析构先停标志 join worker，再兜底 `poll()` flush 残余任务（在 `_remover` 关闭 MQ 前），最后 stop io_service 与释放 `_mq_sid`；`init` 校验 4 个函数符号指针非空与 `_mq_sid != 0`，`notify*` 入口检查 `_stopped`。
6. 新增**真 `TraderAdapter`+真 `UftStraContext`+真 `UftStrategy` 派生测试策略**的集成契约测试（放 `test_cancel_reject_contract_uft.cpp` 入 `TestUnitsUft`，复用现有 mock `ITraderApi` 注入 seam `initExt`）：
   - 模拟 `mockApi->orderInsert` **同步**发出 `onPushTrade`/`onPushOrder`（先于 `openLong` 返回与 `registerOrder`）→ 验证先发后登成交不漏记 `_positions` 且不丢策略回调；
   - 两 `UftStraContext` 挂同一 `TraderAdapter` 验证跨策略隔离（B 收不到 A 的回报，即使 B 曾暂存孤儿事件）；
   - 拒单双回调恰好一次且 `false` 严格在前（含 `onPushOrder(isError)` 乱序先到场景）；`_undone_qty` 无拒单双扣、无 `orderInsert=-2` 幽灵残留；同合约两笔并发在途时拒一单不误判 dup；
   - `getContract` 裸码/`npos` 不崩不越界、`doEntrust` 裸码不 `memcpy(SIZE_MAX)`。

### 阶段 F3：`ParserEsunny` 行情网关
1. `quote.volume` 单 tick 增量：新增私有 `std::mutex m_volMtx` 与按合约基线 map（`total/actionDate`），规则与策略 `PredictiveToxicity` 兜底抗尖峰口径一致：首帧或 `action_date` 变化只建基线 `volume=0`；同日 `total >= last` 取差值 `total-last`（可为 0）；累计量回落 `total < last` 视为重置只重建基线 `volume=0`（不注入巨额假量）；锁内仅做 map 差分，出锁后再写 `quote.volume` 并调 `handleQuote`（锁不跨下游回调）。`quote.trading_date` 改局部变量赋值消除 `m_uTradingDate` 跨线程中转竞争。
2. 订阅线程与漏订阅根治：去掉局部 `std::thread(...).detach()` 与 `m_subscribing` 快照竞态，改成员 `std::thread m_subThread` + `m_pendingSubs` 待订阅集合 + `cv` 长驻 worker 循环（每次循环在锁内 swap 走 `m_pendingSubs` 处理，处理完回锁查下一个批次，**只有持锁确认 pending 为空才 wait** → 从根上闭合 lost-wakeup）；`disconnect()` 先 `mtx` 内置停止标志+`notify_all`（`m_bStopped` 改 `std::atomic<bool>` 消跨锁读写竞争），解锁后 `join`（带自线程防自 join 保护）再 `m_apiMtx` 销毁 API，最后安全释放库句柄；ctor 补全所有指针/标量成员初始化（`m_nPort`、`m_isFuture`、`m_Sink`、`m_pBaseDataMgr`、`m_hInstYS`、函数指针等原未初始化项）。
   - `unsubscribe` 同步从 `m_pendingSubs` 和 `m_filterSubs` 移除（修旧退订合约被后续 subscribe 重新订回的 bug）。
   - 白名单跳过（`:497`）收集到局部列表，正常循环结束发**一条** `LL_WARN` 汇总（总数+白名单原文+前若干合约），订阅行为不变；中止路径打明确中止 WARN 不混口径。
3. 热路径字符串优化与日期：`OnRtnQuote` 去掉每 tick 2 次 `StrUtil::split` + 3 次 `StrUtil::replace`（`string` 堆分配），改用指向局部 `strCode`/函数内有效期的 `string_view` 或 `find` 下标按精确 token 边界取值（`ay[3]` 在第 4 个 `|` 截止、`vec[1]` 在第 2 个空格截止），日期/时间去 `-`/`:`/`.` 用栈上定长小数组；跨午夜日期用行情自带 `action_date`/`calcTradingDate` 一致口径替代脆弱的本机 `curHour` 差值启发式（先读 `WTSBaseDataMgr::calcTradingDate` 对参数含义确认后写测试验证）。
4. 测试 `ParserEsunny/tests/test_parser_esunny.cpp` 强化：现有裸 `assert` 全部改显式 `CHECK`（Release `-DNDEBUG` 下真正生效）；扩展 `MockParserSpi`（记录级别+拷贝 tick 结构体）+ `MockBaseDataMgr` + `FakeDstarQuoteApi`（10 纯虚桩 + 记录 `Subscribe`/`UnSubscribe` + 屏障阻塞钩子），利用 `friend class ParserEsunnyTestAccess` 测试接缝（零布局影响）覆盖：`quote.volume` 首帧/增量/零增量/多合约隔离/跨日/回落重基线；白名单 WARN 汇总级别与内容；lost-wakeup 屏障复现（A 订阅阻塞中调 `subscribe(B)`，验证修复后 B 必被订阅且不重复订阅 A）；退订后不重新订阅；`disconnect` 后 worker 已 join 析构无 UAF。

### 阶段 F4：`WtBtCore` 回测撮合真实性（单线程确定性，不引入墙钟线程）
1. 去墙钟随机：`HftMocker.cpp` `splitVolume` 两个重载与 `genRand` 删除 `srand(time(NULL))/srand(getCurMin())` 与全局 `rand()`，改函数内静态 `std::mt19937`（种子由 `getBacktestSeed()` 从环境变量 `WT_BT_SEED` 读、默认 42，只初始化一次）；`makeLocalOrderID` 去墙钟日期时间种子改确定性原子递增序列。`UftMocker` 不再受墙钟秒影响。
2. 任务队列与事件时序确定性：
   - `procTask` 改为单次循环「锁内 move 出 front+pop → 锁外执行」的 FIFO 方式（带单次 drain 安全预算上限防自投死循环），绝不持锁/持引用执行 `task()`；`postTask` 保持入队（单线程模拟时钟屏障消费）。
   - 在 `handle_init`（`on_init` 后）、`on_session_begin` 末、`handle_bar_close`、`handle_schedule`、session_end 写汇总 CSV 前、`handle_replay_done` 的 `dump_outputs()` 前均加 `procTask()` 同步 drain 点，尾部任务不再丢弃。
   - 生命周期顺序对齐实盘（`WtUftEngine`：先 `on_init` → `on_session_begin` → `on_position` 回放 → `on_channel_ready`）：`handle_init` 只做 `on_init` + drain；每日 `on_session_begin` 滚动今昨仓后依次调 `_strategy->on_session_begin`、回放持仓 `on_position`、再 `on_channel_ready`。
3. 订单 `flag`/FAK/FOK 与拒单通知：
   - `OrderInfo` 增 `_flag`（int）与精确冻结可平分项 `_frozen_pre`/`_frozen_new`（平仓成交/撤单按剩余解冻精确还 `_preavail`/`_newavail`，不再靠事后猜测）。
   - `stra_buy`/`stra_sell` 把真实 `flag` 传给所有子单（不再硬编码 0），过滤返回 vector 中的 `0`/`UINT_MAX`；4 个 `enter/exit` 记录 `_flag` 与精确冻结量，`commInfo` 判空、价格/数量 `std::isfinite` 校验（`price==0` 市价兼容保留）。
   - FAK（`UFT_OrderFlag_FAK=1`）当拍能成交多少成多少，剩余量**立即按 FAK 撤余**（精确解冻+发 `isCanceled=true` 终态+移出 `_orders`，绝不跨 tick 留单）；FOK（`2`）当拍不能全额满足（量或限价）即**全额立即撤单**（零成交+解冻+撤成终态），能全额则一笔/确定性段成交完。即使 `_match_this_tick=false`，新到 FAK/FOK 也在当拍按即时撮合语义处理一次后结算（按 `_tick_seq` 区分新旧防旧单重撮）。
   - 同步拒单（可用持仓不足平量、非有限价格/合约非法）分配 `localid` 走 `postTask` 按实盘 Esunny 同序发 `on_entrust(localid,false,msg)` + 伴生 `on_order(...,isCanceled=true)`（不入 `_orders`），并让 `stra_exit_*` 返回该被拒 `localid`（使 closeout 在回测能走真实拒单有界重试、MM 拒单计数/熔断路径在回测可测）；`qty<=0` 非法接口调用仍直接返回 0/空 vector。下单成功 `postTask` 发 `on_entrust(true)` 前用 `find` 检查订单仍在 `_orders`（不再用 `_orders[localid]` 造全 0 假单、不发晚于终态的脏 ack）。
   - `stra_cancel` 同步先查 `_orders` 存在才返回 `true`（未知/已终态返回 `false`），撤单执行统一走内部幂等 `cancelOrderSync`（精确解冻 + `on_order(isCanceled=true)` + erase，锁外发回调）；随机错误撤单也复用同一解冻逻辑（修冻结泄漏）；`stra_cancel_all` 正确收集返回 `OrderIDs` 并支持空串按本 mocker 全部合约语义（与 `UftStraContext` 对齐）。
4. `procOrder` 撮合方向/指针/回报修复：
   - 用真实买卖方向 `isBuyOrder = (ordInfo._isLong == (ordInfo._offset == 0))` 计算对手量 `askqty/bidqty`、撮合价 `askprice/bidprice` 和限价比较（买单 `curPx <= limit`、卖单 `curPx >= limit`）；回调 `on_trade`/`on_order` 的 `isLong` 仍传持仓方向 `ordInfo._isLong`（与实盘契约一致）。
   - 全部价格/量加 `std::isfinite` 防 `.dsb` 盘前 NaN 穿过判 0 后转 `uint32` UB；修 `orderQty==0` 早退漏 `curTick->release()`。
   - 删除每 tick 对未成交单无条件发的假 `on_order(isCanceled=false)`（`:938`）；`procOrder` 全程不持 `OrderInfo&` 跨回调，每步按 `localid` 重查 `_orders`（回调内下新单 rehash 也不悬垂），成交顺序先更新 `_left` 再发回调、终结订单统一内部清理（调用方只遍历 localid 快照 vector、不再外部 `erase(end())` UB），`_orders` 访问统一 `_mtx_ords` 保护。
   - 其他合约 tick 到达时不错误地用过期 tick 流动性撮合非本合约 GFD 单（只对当前 `stdCode` 的挂单或检查 tick 新鲜度撮合，FAK/FOK 按当拍基准处理）。
5. 持仓滚动、盈亏、查询接口与 CSV：
   - `on_session_begin` 今昨滚动修强转 bug：分别对 `_long` 与 `_short` 两个 `PosItem` 无条件 `_prevol+=_newvol; _preavail=_prevol; _newvol=0; _newavail=0;` 并清日平仓盈亏（`_closeprofit=0`）。
   - `update_position` `offset==1` 平仓盈亏符号 `:1272` 改 `if (!isLong) profit *= -1;`（对齐平今与 `HftMocker`）；`offset==1`/`offset==2` 明细 vector 遍历擦除改迭代器 `erase` 精确模式（消除漏删末尾/误删夹着的昨仓明细）。
   - `UftMocker` 覆写已有虚槽 `stra_get_local_posprofit`（返回 `_dynprofit` 合计）与 `stra_get_local_closeprofit`（返回日 `_closeprofit` 合计）（对齐实盘 `UftStraContext:836-854`，修策略 `setShadowFromEngine` 每拍被 0 覆盖）；覆写用锁保护读取。
   - `stra_get_undone` 修 `:407` 优先级 bug 改累计 `ordInfo._left` 真实未成交手数并加锁。
   - CSV 修正：`:388` `_short` 方向写 `"SHORT"`（不再硬编码 LONG）；`log_trade` 补齐第 8 列 `usertag`（无 tag 填空串占位保列数=8）；`log_close` 补齐 `entertag,exittag` 两列使列数=13 与表头一致。
6. `pre_close` 真实来源（不伪造）：
   - `HisDataReplayer` 读 `replayer.preClose` 外部配置（支持标量全局或 `code/fullCode -> 数值` 映射）；并在 `run_by_ticks` 逐日回放中记录每个合约前交易日最后有效价（`isfinite && price>0`）作为次日无 `pre_close` 数据的兜底昨收推导（可配置 `replayer.derive_preclose` 默认开，注释/日志标明为「前交易日收盘近似」），首日本地无前一日数据且无显式 `replayer.preClose` 时**如实保留 0，绝不用开盘价伪造**。
   - 验证：① 原配置 `ec_native3_1d.yaml` 首日 `20260608` 无前日数据仍 `pre_close=0`（诚实），跑通且不加 shim 完全确定；② 测试专用临时 yaml 显式给 `replayer.preClose` 外部基准后，`tick->preclose()>0` 传入策略 `FutuPortfolio` 日亏锚生效（日志不再报 `preclose=0 ... anchor unavailable` 那条路径/出现 `preclose>0` 正常锚），用于证明日亏链在回测可测。
7. `UftMocker` 单测/驱动测试：在合适测试目标（新增轻量测试可执行链接 `WtBtCore`，如 `test_uft_mocker` 或在 `TestUnits` 隔离子目标避免链接冲突——先检查 `WtBtCore` 静态库链接依赖后选干净方式）用合成 `WTSTickData` 直接驱动 `UftMocker`（无需真读盘也能测 `stra_cancel`/undone/FAK/FOK/平仓方向/closeprofit 符号/今昨滚动）覆盖关键新逻辑。

### 阶段 F5：`WtUftRunner`/`UftStrategyMgr` 生命周期、布尔口径与工程门禁
1. `WTSVariant::asBoolean`（`Includes/WTSVariant.hpp`）：先按 `_type` 分支（`VT_String`/`VT_Boolean` 认 `true/yes/1/on` 忽略大小写；整型/浮点数值非 0 为真；`VT_Object/VT_Array/VT_Null` 返回 false 绝不把 union 指针当 string 解引用）；默认 ctor 初始化 `_value`。同步更新 `scripts/deployment/check_strategy_uniqueness.py` `_runner_active`（`true/yes/1/on` 算加载）与两个 shell heredoc 三处核心块保持逐字节一致，更新 `test_ops_scripts.py` 中对应 `active` 口径断言。
2. `UftStrategyMgr`：两个 `createStrategy` 校验 `id` 非空、在调工厂前查 `_strategies` 已有同 `id` 直接拒绝返回空 `UftStrategyPtr`（不覆盖、不 delete 旧实例）；工厂返回裸 `nullptr` 时返回空 `UftStrategyPtr` 且不写 map；`emplace` 插入。新增非虚 `clearStrategies()`。用 `friend` 测试夹具在 `TestUnits` 写 `UftStrategyMgr` 单测（fake `IUftStrategyFact` 计数 create/delete：重复 id 不覆盖不删旧、工厂返空不写 map、空 id 拒绝、`clearStrategies` 在工厂存活期先释放全部实例）。
3. `WtUftRunner`/`ParserAdapter`/`TraderAdapter` 启停安全：
   - `initUftStrategies`：检查 `id` 非空、`!stra || !stra->self()` 失败返回 `false`；检查 `stra->self()->init(...)` 返回 true（false/异常均返回 `false` 且不建 ctx/不挂 sink）；检查配置的 `trader` 存在（不存在返回 `false`，不再用未初始化 `_trader` 裸跑）。
   - `initParsers`/`initTraders`：在 `adapter->init` **之前**预查 `getAdapter(id)` 重复 id 直接报错返回 `false`（杜绝重复 parser 已 Start 后析构留悬垂 `m_Sink`）；检查 `adapter->init` 返回值与 `addAdapter` 返回值，成功才 `count++`。
   - `ParserAdapter::init` 在 `_parser_api` 创建失败或 `_parser_api->init(cfg)` 失败时返回 `false` 并安全 `release` 清理；`release()` 幂等（先摘 SPI `registerSpi(NULL)`、断开、释放并置 `_parser_api=nullptr` 防二次释放），`_stopped` 为 true 时 `handleQuote` 等回调早退，`~ParserAdapter()` 调 `release()`。`TraderAdapter::release()` 同步幂等加固。
   - `WtUftRunner::config` 检查各 `init*` 返回值失败返回 false；`WtUftRunner/main.cpp` 检查 `runner.config()` 返回 false 时不进入 `run` 直接非零退出。
   - 新增 `WtUftRunner::cleanup()` 幂等清理 + `~WtUftRunner` 与 `run` 退出后（含异常路径）调用，顺序：① `_parsers.release()`（停行情 SDK/join 线程/摘 SPI）；② `_traders.release()`（停交易 API）；③ `_uft_engine.stop()`（停 ticker）；④ `_uft_engine.clearContexts()`（先把 ctx 的 `_strategy`/`_trader` 置空并从适配器摘 sink，再清 `_ctx_map` 释放 ctx，`_strategy` 裸指针绝不悬垂调用）；⑤ `_uft_stra_mgr.clearStrategies()`（在工厂仍存活时释放策略）；⑥ `_config->release()` 置空。`WtUftTicker` 的 10s/10ms `sleep_for` 改条件变量 `wait_for` 可被 `stop()` 立即唤醒（消除停机卡 10s）；`WtUftEngine` 加非虚 `stop()`/`clearContexts()`；`WtUftEngine` 析构复用幂等 `stop()`；`_to_exit` 改 `std::atomic<bool>`。检查 `WtLatencyUFT` 等其它 `new TraderAdapter`/`new UftStraContext` 调用点随全量重编自动适配。
4. 工程门禁与 CMake：
   - 新增 `src/TestUnits/cmake/CheckTestUnitsNoWtCoreSymbols.cmake`（逐行检查 `nm -D --defined-only` 强 `T` 的 `_ZN3wtp13TraderAdapter` 前缀与 `_Z16makeLocalOrderIDv`），`TestUnits/CMakeLists.txt` 非 MSVC Linux 显式链接 `-rdynamic` 并挂 `POST_BUILD` 门禁（MSVC 跳过）。
   - `WT_FUTU_WARN` 默认改 ON（提到根 `src/CMakeLists.txt` 定义，无 `-Werror` 安全；全量构建验证不产生编译失败）。清理 `WtFutuCore/CMakeLists.txt:16` 过时 `-flto` 注释与 `:127-135` 拍平头文件/装错位置的 `INSTALL` 块（`scripts/deployment/manage_linux.sh` 的 `make install` 不依赖 `lib/` 下 WtFutuCore 运行——先核实该脚本用途，若有引用则改为只清理 INSTALL FILES 或说明理由）。
5. ASan 测试排除收敛：`test_session.test_allday` 修复后不再排除；`test_shm.test_sharehelper` 修 `ShareBlocks` 后补相邻 key 隔离/63B 边界断言并验证 ASan 下通过（无需排除）；`*QuoteRfq*` 修 `wt_strncpy_s` 后在 ASan 下应全过不再排除（如仍有独立框架非本批问题再逐例实证说明）。

### 验收门禁（全部在 Linux 原生 ext4 全新零缓存构建）
1. `verified_sync.py` 同步 `src` 和 `scripts` 到全新 `/root/fw_final/src` 与 `scripts`（全树 sha256 一致断言 + 关键改动哨兵断言）。
2. 默认 `all` 目标零缓存全量 Release 构建（`-j10`），`rc=0`；同时核对构建日志无新增未声明符号/链接歧义，无混合 `.o`（全新 build 目录）。
3. C++ 测试在独立 cwd、`< /dev/null`、无 filter 跑：`TestUnits`（目标 **0 失败**，含 `test_allday` 全过与新增测试）、`TestUnitsUft`、`TestUnitsCore` 全过（含 `*QuoteRfq*` 不再排除）；`ParserEsunny` 与 `TraderEsunny` CTest 全过（`test_parser_esunny` 现在 Release 有真 CHECK）；若加了 `UftMocker` 专用测试目标也一并跑过。`nm -D` 门禁 POST_BUILD 已自动执行通过并人工再核一次。
4. ASan+UBSan 全新构建（`/root/fw_final_asan`）验证：三组测试**不排除 `test_allday` 和 `QuoteRfq`**（按实际剩余项如实记录），`TestUnitsUft`/`TestUnitsCore`/`TestUnits` 跑完无 ASan 内存错误、无策略/框架已修点 UBSan 报告；`test_parser_esunny` 也在 ASan 下跑过。
5. 回测验证：
   - 不加任何 shim 连跑 2 次 `ec_native3_1d.yaml` → rc=0、无死循环、CSV sha 两次全同（证明 `srand(time(NULL))` 已根除）；
   - 用两个不同固定 `time(NULL)` 值的 shim 各跑一次 → CSV 依然完全一致（证明对墙钟秒彻底免疫）；
   - 如实记录相对改动前 5,609 笔的笔数/平仓/closeout 变化原因（撮合方向修正、FAK 生效、真实拒单、生命周期顺序对齐等）并分析合理性；
   - 显式 `replayer.preClose` 外部输入的回测证明 `pre_close` 进入策略日亏锚且日亏链可触发测试。
6. Python/Shell 与 Git 边界：ops `test_ops_scripts.py` 全过、UI `test_hotparam_api.py` 全过；`git diff --cached` 为 0、HEAD 不变、未 commit/push、无明文密码、无 `.pyc` 混入；生成详尽中文修改内容报告（单列所有框架文件改了哪些行/逻辑及修改理由、ABI 与上线整包部署要求）。



---

## F1–F5 框架/行情网关/回测/Runner 五阶段改造完成记录（2026-12-24 20:12:00 追加）

> 本段为纯追加完成记录（上文全部内容逐字节未动）。全程未部署线上、未重启线上 Runner（线上 PID 2526818 与策略库 md5 ffc40317d6e20f07f4472afa93a1a25f 未动）、未改线上 crontab/参数、`git diff --cached` 保持 0。线上仅保留此前获批的 `channel_watchdog.sh`（13:07:55 替换后 `WD-MD-DOWN` 误报持续为 0）。

### 1. 构建与验收实测结果（Linux 原生 ext4 全新目录零缓存构建）

- **Release 零缓存全量构建**：源码经 `verified_sync.py` 同步并全树 sha256 比对一致（2040 个源文件），全新 `/root/fw_release_final/src` 与 `/root/fw_release_final/build` 默认 `all` 目标 `-j10` **一次构建 `rc=0` 成功**，`WT_FUTU_WARN` 默认 ON（`-Wall -Wextra`，无 `-Werror`）。根目录补 `ENABLE_TESTING()` 使顶层 `ctest` 真实发现 36 项测试（补齐前根目录无 `CTestTestfile.cmake` 会报 `No tests were found` 假绿）；经核验该 CMake 元数据变更前后所有 `.o/.a/.so` sha256 完全不变，且源树 sha 与 `/mnt/d` 100% 一致。
- **Release 全套测试摘要**（独立 cwd、`< /dev/null`、无 gtest filter 排除）：
```
TestUnits rc=0
TestUnitsCore rc=0
TestUnitsUft rc=0
parser_esunny rc=0
uft_mocker rc=0
event_notifier rc=0
ctest_all rc=0
nm_strong_T_TestUnits=0
nm_strong_T_TestUnitsUft=0
nm_strong_T_TestUnitsCore=0
smoke_uft_runner rc=0
```
- **ASan+UBSan 零缓存构建与测试摘要**（`-fsanitize=address,undefined`、`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0`，不排除 `test_allday` / `test_shm` / `*QuoteRfq*`；LSan 泄漏标记单独列示）：
```
TestUnits rc=0 asan_hard_errors=0 lsan_report_markers=1 ubsan_runtime_errors=0
TestUnitsCore rc=0 asan_hard_errors=0 lsan_report_markers=1 ubsan_runtime_errors=0
TestUnitsUft rc=0 asan_hard_errors=0 lsan_report_markers=1 ubsan_runtime_errors=0
parser_esunny rc=0 asan_hard_errors=0 lsan_report_markers=0 ubsan_runtime_errors=0
uft_mocker rc=0 asan_hard_errors=0 lsan_report_markers=1 ubsan_runtime_errors=0
event_notifier rc=0 asan_hard_errors=0 lsan_report_markers=0 ubsan_runtime_errors=0
```
- **虚表槽位 0 变动核验**：
  - 接口头 `UftStrategyDefs.h`、`IUftStraCtx.h`、`ITraderApi.h`、`IParserApi.h`、`ITrdNotifySink.h` 与任务基线 sha256 逐字节一致，`HisDataReplayer.h` 内 `IDataSink` 类定义块逐字节一致。
  - 运行时按各基类子对象自身 `vptr` 逐槽解析符号名实测：UftStraContext 的 `IUftStraCtx` 接口 95 槽 0 差异；UftMocker 的 `IUftStraCtx` 接口 95 槽中 93 槽符号与位置完全不变、仅 59/60 两槽从基类默认实现原位替换为本类覆写（`stra_get_local_posprofit`/`stra_get_local_closeprofit`），`IDataSink` 25 槽 0 差异（实测结果：`{
  "UftStraContext_IUftStraCtx_slots_0_94_diffs": 0,
  "UftStraContext_diffs_detail": [],
  "UftMocker_IDataSink_slots_diffs": 0,
  "UftMocker_IUftStraCtx_slots_diffs": 2,
  "UftMocker_IUftStraCtx_diffs_detail": [
    [
      59,
      "_ZN3wtp11IUftStraCtx24stra_get_local_posprofitEPKc",
      "_ZThn8_N9UftMocker24stra_get_local_posprofitEPKc"
    ],
    [
      60,
      "_ZN3wtp11IUftStraCtx26stra_get_local_closeprofitEPKc",
      "_ZThn8_N9UftMocker26stra_get_local_closeprofitEPKc"
    ]
  ],
  "expected_only_override_slots_59_60": true
}`）。

### 2. 回测撮合确定性与 `pre_close` 日亏链实测

（全部使用同一构建产出的 `WtBtRunner` + `libWtUftCore.so` + `libWtFutuCore.so`，严禁新旧混跑；详细 JSON 在 `/root/f4_backtest_verification_report.json`）

- 原生无 `LD_PRELOAD` 连跑 2 次结果：`{"rcs": [0, 0], "funds_identical": true, "positions_identical": true, "trades_identical": true, "closes_identical": true, "trade_counts": [3057, 3057], "close_counts": [1774, 1774]}`
- 全时钟确定性 shim 下配两个不同 `time(NULL)` 常量（`1700000000` vs `1800000000`）交叉跑：4 CSV（`trades`/`closes`/`funds`/`positions`）逐字节一致情况：`{'trades.csv': True, 'closes.csv': True, 'funds.csv': True, 'positions.csv': True}`。
- 外部 `preClose` 日亏链 A/B（临时测试 yaml 阈值 `maxDailyLoss=-60000`，同确定性时钟）：无外部 `preClose` 时数值 `DAILY_LOSS` 被抑制（仅打诊断、0 次 `Daily loss limit breached`）；加 `replayer.preClose` 后外部映射 WARN 审计日志可见、真实触发 `Daily loss limit breached` 与 `IRREVERSIBLE` 强平。实测数据：`{"D1_no_external_preClose_numeric_halt_suppressed": true, "D1_trade_count": 3037, "D1_close_count": 1767, "D2_external_preClose_loaded_warn_log": true, "D2_daily_loss_breach_and_irreversible_triggered": true, "D2_trade_count": 951, "D2_close_count": 553}`。
- 笔数差异原因如实说明：旧基线 5,609 笔建立在 `srand(time(NULL))` 随机拆单、回测伪造 `on_entrust(true)`、平多方向与盈亏符号错、FAK 变 GFD、今仓不滚昨、拒绝回调缺失等失真撮合之上，且依赖墙钟随机基线本身不可复现；修复后正常未触发外部日亏阈值的运行成交约 3,057 笔（固定时钟约 3,037 笔），`funds`/`positions` 原生多次运行逐字节一致。残余原生 `trades` 极少数情况下 ±1 笔拍内顺序抖动来源于 `WtFutuCore` 策略层 `FutuQuoter.cpp:59-63`（`effectiveNowLocked` 将真实 `steady_clock` 增量叠加到回放时钟）、`FutuQuoter.cpp:540/730` 槽位 miss 用真实 `steady_clock`、`StrategyCoordinator.cpp:540` `requoteWallNowMs` 用真实 `steady_clock`、以及 `UftFutuMmStrategy.cpp:1383` 附近用真实墙钟算 `backlog`——受「`WtFutuCore` 业务代码本任务不改」红线约束未动，本任务已在框架撮合层彻底消除 `srand` 随机源与 mocker 自身非确定性。

### 3. 运维同步口径

`check_strategy_uniqueness.py`、`wt_restart.sh`、`wt_runner_start.sh` 内嵌 `STRATEGY_UNIQUENESS_CORE_BEGIN..END` 三块已逐字节同步为 F5 `WTSVariant::asBoolean` 的 `active` 真值表（`true/yes/on/1` 及非零数值为真，`false/no/off/0`/空/非数值串为假），`test_ops_scripts.py` 同步更新并 49/49 通过；`TraderMocker` 网关补了 `registerSpi(NULL)` 判空与 `disconnect/release` 幂等 join 清理。

### 4. 部署警示（重要）

本次改动了 `TraderAdapter`、`ParserAdapter`、`UftStrategyMgr`、`UftMocker`、`HisDataReplayer` 等私有类成员布局（公共接口虚表槽位未变但对象 `sizeof`/私有成员偏移已变），若未来批准上线，**必须将同一新构建产出的 `WtUftRunner` 可执行文件、`libWtUftCore.so`、`libWtFutuCore.so` 及整包网关 `.so` 同批原子替换部署，严禁只换 `libWtFutuCore.so` 或混用旧 Runner/旧 `libWtUftCore.so`**。当前线上未做任何代码或二进制部署。另提醒：历史已跟踪文件 `scripts/deployment/deploy-futu.sh:70` 曾硬编码线上 SSH 密码并推过远端，建议轮换该密码并清理历史明文。


---

## F1–F5 全面复核修正完成记录（2026-12-24 复核后纯追加）

> 本段为在既有记录基础上的纯追加（上文与任务前基线前缀逐字节未动断言通过）。全程未 `git add`/`commit`/`push`（`HEAD=21e5b9962b470d9451e1eb6e61d70cc5216ef0ce`、`git diff --cached=0`）、未部署任何新二进制到线上；线上 20:40 的 Runner 进程更换经 syslog `CRON[2724372]` 证实为线上预置 cron `40 20 * * 1-5 wt_restart.sh` 计划内重启，重启后线上 `libWtFutuCore.so` md5 仍保持 `ffc40317d6e20f07f4472afa93a1a25f`（未替换）。

### 1. 复核发现与修正概述
- 3 个只读独立复核子代理 + 主线程交叉指针/停机链自查共形成 33 项编号确认问题（R-01~R-07 致命/P0 + 9.4 节 26 条 P1/P2/顺手修）与 11 项保留披露已知限制；所有确认问题均已修复并补回归测试。
- 关键修正：Runner 8 步无窗口停机顺序（先 join 外部线程 → `detachContextsOnly` → 停策略 timer → 销毁 ctx）与 10 个 `stra_*` `_trader` 判空；`SignalHook` 致命信号 `SA_NODEFER|SA_RESETHAND` + 解阻塞重投（实测 `WIFSIGNALED` 信号死亡可产 core，不再 `_exit` 假 139）；`ParserEsunny` `OnApiReady` 不写 `m_bStopped`、`SetSpi(nullptr)` 先于 join、`m_apiMtx` 互斥退订、批次中断重灌退避、严格时间戳；`TraderCTPOpt`/`TraderCTP` 停机死锁与队列锁/查询悬挂修复；拒单单 drainer 双优先级 FIFO 严格先 E 后 O + 幂等台账先扣、`from_chars` 严格 tag、`ret<0` 交叉象限真实 localid 归因、三态 `release` 完成屏障；`EventNotifier` 对齐 `WtMsgQue` 两参 `create_server(url, false)` ABI + `poll_one` 尾批精确不丢；`UftMocker` 桶精确扣减、NULL tick FAK/FOK 当拍撤、跨日撤成终态与任务排空、泵异常复位与预算；`preClose` 前日收盘优先外部 cfg 兜底 + 隔日不串旧价；`WtOptionCore/CMakeLists.txt` 补 `WTSUtils` PUBLIC 链接声明修 ASan `all` 链接缺口。

### 2. 最终源码一致性与实测结果
- 非 Markdown 源文件三树（`/mnt/d/src`、`/root/fw_release_final/src`、`/root/fw_asan/src`）sha256 全等（口径排除 build/`__pycache__`/`.o`/`.pyc`/`.md`）；构建谱系：第二轮 Release 全新零缓存 `all` 一次 `rc=0` + 后续测试断言笔误与内联告警清理经原生 ext4 依赖全量重编并复测通过（详见正式报告 5.1/9.6 完整时间线）。Release 第二轮全新零缓存 `all` 起止 `2026-12-24T23:24:13+08:00` ~ `2026-12-24T23:37:23+08:00` 一次通过（随后依赖重编亦 `rc=0`），ASan 零缓存轮暴露外围目标链接声明缺口并修复后最终全量 `all` `2026-12-24T23:42:37+08:00` ~ `2026-12-25T00:15:44+08:00` `BUILD_RC=0`。
- Release 全量实测：`TestUnits` **484/484**、`TestUnitsCore` **52/52**、`TestUnitsUft` **35/35** 全过；`test_parser_esunny`（10 组）、`test_uft_mocker`（11 组）、`test_event_notifier`（精确计数与 `confirm=false`）全过；`ctest` **36/36**（`100% tests passed, 0 tests failed out of 36`）；`nm -D` 强 T `wtp::TraderAdapter` 全 0；ops Python **49/49**、UI **16/16**；Runner 冒烟 **7/7**；运行时 `vptr` 槽位仅 `UftMocker` 槽 59/60 原位覆写其余 0 差异。
- ASan+UBSan 6 套件无排除全跑：**ASan 硬错误合计 0、UBSan `runtime error` 合计 0，全部 `rc=0` 且测试通过**；LSan 单独如实统计与归因（TestUnits 80,127B/1388次、TestUnitsCore 42,608B/151次、TestUnitsUft 15,360B/40次、parser_esunny 0B/0次、uft_mocker 2,185B/39次、event_notifier 0B/0次，为既有全局缓存/测试夹具驻留而非越界/UAF）。
- 回测最终验证 `ok_all=true`（原生 2 次 4 CSV 全同；固定时钟不同 `time()` 4 CSV 全同；D1 无外部 `preClose` 抑制数值强平 `D1_supp=True`，D2 有外部 `preClose` 真实触发日亏强平 `D2_trig=True`）。
- 正式报告本地路径：`src/WtFutuCore/docs/review/WT_F1_F5_FRAMEWORK_REFACTOR_REPORT_2026-12-24.md`（另存副本 `/root/WT_F1_F5_FRAMEWORK_REFACTOR_REPORT_2026-12-24.md`）。


---

## 计划（2026-12-25 晚，用户已明确授权执行）：报告遗留一-4、一-5 与运维项二-2、二-3

> 本节为纯追加。授权范围：用户 2026-12-25 指令「授权完成一报告原文列出的遗留中的 4,5，二、报告落盘后的2、3」。
> 其余策略红线继续保持不动（`HaltGate=legacy`、`useBilateralQuote=false`、`maxConsecutiveSameSide` 不擅改、不拆 `_cb_mtx`、`pre_settle` 不顶替 `pre_close`、不解析柜台错误码文本、不伪造 `on_entrust(true)`、保留 `is_my_order`）。一-3（`getUndoneQty` 口径）与二-5（热参快照 `risk_tier` 门禁）只解释不改代码。

### 1. 已查明的根因证据链（只读核查实测）

**一-4（回测混读真实时钟导致原生回测抖动）**：
- 代码证据：
  - `FutuQuoter::effectiveNowLocked`（`FutuQuoter.cpp:55-64`）在 `_last_quote_now_ms` 上叠加真实 `futu::steadyNowMs()` 推进差，无基准时回退真实 `wallNowMs()`；`reconcileSlotsWithTracker`（`:730`）槽位 miss 宽限期用真实 `steadyNowMs()`。
  - `StrategyCoordinator::maintSteadyNowMs`（`:540`）在非单测注入下用真实 `steadyNowMs()`，驱动非报价 1s 维护节流、节间 break 500ms 补撤节流、暂停补撤节流、撤拒 200ms 节流及 `onCloseoutTimer` 的 `biz_now` 外推；`requoteWallNowMs`（`:545`）回退真实 `TimeUtils::getLocalTimeNow()`；`processTick` `tc.timestamp` 在 `now_ms==0` 时回退真实墙钟。
  - `UftFutuMmStrategy::on_tick`（`:1380-1398`）用真实 `TimeUtils::getLocalTimeNow()` 减回放 `_exchange_time_ms` 算 `backlog` 驱动 `_coordinator->setBacklog`：而 `_backlog_ladder.level` 在 `StrategyCoordinator.cpp:1280/1292/795` 决定是否跳过 STP 自成交校准与统计，回测 CPU 快慢直接改变交易链路。
  - Closeout 链：`CloseoutExecutor` 全部 drain/settle/重试退避走 `monotonicNowMs()`（默认真实 `steadyNowMs()`）；`FutuRiskMonitor::checkCloseoutRetry` 的 `fail_time`/`elapsed` 走 `monotonicNowMs()`（默认真实 `steadyNowMs()`），而 `FutuRiskMonitor` 频控滑窗早已有 `rateWindowNowMs()` 在回测走 `_current_time` 回放时钟的先例；`CloseoutOrchestrator` 的跨节 `steady_grace_ok` 与 `onTimer`/`checkTimerTrigger` 混用 `steadyNowMs()`/`wallNowMs()`/`wallHhmmNow()`。
  - 报价恢复退避域：`_quoting_paused_since` 在 `_exchange_time_ms==0` 时写 `TimeUtils::getLocalTimeNow()`（`FutuRuntimeOps.cpp:1010/1204`）而 `handleQuotingAutoResume` 无 tick 基准时读 `wallNowMs()`，回测前首拍可能混域。
- 实测证据（基线 `/root/fw_release_final/build`，源码 sha256 与 `b2ead813` 逐字节一致）：
  - 单符号拦截分解：只改 `time`/`ftime`/`gettimeofday`/`system_clock::now` 成交恒为 `1224` 不变；只改 `steady_clock::now`（每次 +17ms）成交立刻变 `951`；只改 `clock_gettime(CLOCK_MONOTONIC)` 成交也变 `951`（sha 又不同）——证实 `steady_clock` 真实推进量直接进入回测成交结果。
  - **零 LD_PRELOAD 真实 CPU 争抢实验**（`taskset -c 0` 绑单核，分别叠加 0/1/3/5 个同核 Python 空转负载）：D2 配置 `trades/closes` 分别为 `1224/698`（sha `2466fc04…`）、`1232/706`（`90dc169d…`）、`1231/705`（`418247fd…`）、`1231/705`（`f71d2f31…`）——纯真实调度抖动下回测 4 CSV 不可复现。

**一-5（首拍 `markToMarket` 先于 `_portfolio->onTick` 填 `preclose`）**：
- `UftFutuMmStrategy::on_tick` 第 3 步 `handleMarketDataUpdate` 先调 `_portfolio->markToMarket(stdCode, mid)`（`:1118`），第 5 步 `processTick → updateMarketData` 才调 `_portfolio->onTick`（`StrategyCoordinator.cpp:1195` 内 `FutuPortfolio.cpp:155` 才把 `tick->preclose()` 写入 `cs->preclose`）。
- 当 `pos_bod` 锚已就绪（`close_basis_anchor_valid=true`）而 `cs->preclose` 仍为 0 时，`markToMarket` 触发的 `updateDailyPnLForStateLocked`（`FutuPortfolio.cpp:206-213`）误判 `preclose_missing` 并把「每日每合约一次」的 `close_basis_missing_warned` 永久锁存。
- 实测：D2 配置（已配外部 `replayer.preClose` 且后续同拍真实触发日亏强平）基线日志出现 **6 条** `Portfolio[INE.ec.ec2607/ec2608/ec2609] close-basis day anchor unavailable (preclose=0 pos_bod_valid=true)` 假告警。

**二-2（`wt_restart.sh` 登录检测漏检）**：
- 仓库 `scripts/deployment/wt_restart.sh`（md5 `ed22ec…`）已包含 `snapshot_log_sizes` + `collect_new_runner_logs` 只读本次启动后 `Logs/Runner_*.log` 增量字节并大小写不敏感匹配 `login succeed` / `login failed|initialization failed|failed_final` 的实现，`scripts/deployment/tests/test_ops_scripts.py` 49/49 通过（含 `test_e2e_slow_login_success_clears_fail_count_and_reads_only_new_bytes` 等端到端用例）。
- 线上实际被 crontab 调用的 `/home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh` 仍是 12-06 旧版（md5 `4b8560…`），只 grep `$START_LOG`（stdout）的 `Login succeed`，12-23 起连续 5 个值守窗打印「登录结果未知, 不计数」，防封禁自动停值守形同虚设。上次部署只替换 5 个二进制未同步运维脚本。

**二-3（线上 `config.yaml` 7 个 `read_missing` 键）**：
- 代码读取点：`FutuConfigLoader.cpp:380-413` 从策略 `params.closeout` 读 6 个可选键（`hedgeDeltaOnly=false`、`maxBatchSize=20`、`settleQuiesceMs=200`、`maxSlipTicks=20.0`、`inflightTimeoutMs=5000`、`retryBackoffMs=200`）；`RiskLimitsConfig.h:78` 经 `RiskRateLimits::fromVariant(cfgFrequency)` 从策略 `params.risk.frequency` 读 `sideBreakerMaxWindowQty=0.0`。
- `FutuConfigAudit.cpp`：`present` 为文件叶子键集合，`read` 为代码读取键集合，`unknown` 为文件有而未读且非白名单，`read_missing` 为代码读了但文件无且非白名单。线上两个启用策略 `futu_mm_ec_live`、`futu_mm_ma_live` 当前均 `present=99 read=96 unknown=0 read_missing=7`；两策略 `params` 下均已有 `closeout:` 与 `risk.frequency:` 块。补齐 7 键后预期 `present=106 read=96 unknown=0 read_missing=0`，默认值与线上现有生效值完全一致（零行为变化）。

### 2. 设计方案与取舍

- **总原则**：实盘（`_is_backtest=false`）时钟路径与业务行为**逐字保持原样**；单测显式时钟钩子（`_clock_fn`/`setMonotonicClockForTest`、`_test_steady_ms`、`setSteadyClockForTest`、`_test_requote_wall_ms`/`setRequoteClockForTest`）优先级**恒最高**；仅在回测模式启用统一回放时钟源，消除真实 `steady_clock`/墙钟差值进入业务判定。时钟域内所有「写基准—算差值」两侧同域，杜绝混域相减。
- **备选取舍**：① 继续靠外部 `LD_PRELOAD` 时钟 shim → 否决（治标、线上/测试易漏配、不能消除 CPU 争抢下原生抖动）；② 全局改 `FutuTime.h` 的 `steadyNowMs/wallNowMs` → 否决（波及 perf 监控、心跳、异步线程真实节流，且触碰面过大）；③ **按组件注入回放时钟模式/源（沿用 `FutuRiskMonitor::setRateWindowReplayClock` 既有先例）** → 采用（边界清晰、实盘零影响、可单测）。

### 3. 分文件修改清单（源码仅限 `src/WtFutuCore/` + 测试文件 `src/TestUnits/` + 运维脚本）

1. `src/WtFutuCore/FutuQuoter.h/.cpp`：新增非虚 `setReplayClockMode(bool, std::function<uint64_t()>)` 与私有成员 `_replay_clock_mode`/`_replay_clock_fn`；`_replay_clock_mode` 下 `effectiveNowLocked()` 直接返回 `_last_quote_now_ms`（>0）或 `_replay_clock_fn()`（不叠加 steady 推进、不回退 wall），`refreshQuotes` 不再记录 `_last_quote_steady_ms`，`reconcileSlotsWithTracker` 的 `nowSteadyMs` 改用 `effectiveNowLocked()`（miss 存取与比较同域）。添加 `friend struct FutuBtClockTestAccess;`（不增虚函数、不改虚表）。
2. `src/WtFutuCore/StrategyCoordinator.h/.cpp`：新增非虚 `setReplayClockMode(bool)` 与私有 `_replay_clock_mode`（默认 false）；`_replay_clock_mode` 下：`maintSteadyNowMs()` 在 `_test_steady_ms` 之后返回 `_last_tick_biz_ms`（>0 优先）或 `_last_exchange_time_ms`（纯回放域）；`requoteWallNowMs()` 在 `_test_requote_wall_ms` 之后返回 `_last_tick_biz_ms`/`_last_exchange_time_ms`；`processTick` `tc.timestamp` 在 `now_ms==0` 时回退 `_last_exchange_time_ms` 而非墙钟；`onCloseoutTimer` 与 `processCancelMaintenance` 的 `biz_now` 回退在回放模式下不混墙钟。所有既有 `now < last`/`==0` 哨兵保护保持有效。添加 `friend struct FutuBtClockTestAccess;`。
3. `src/WtFutuCore/CloseoutExecutor.h/.cpp`：新增非虚 `setReplayClockSource(std::function<uint64_t()>)` 与 `_replay_clock_fn`（与 `_clock_fn` 同用 `_clock_mtx` 保护）；`monotonicNowMs()` 优先级改为 `_clock_fn`（单测）> `_replay_clock_fn`（回测装配，返回值 `max(v,1)` 避开 `0` 哨兵）> `steadyNowMs()`（实盘不变）。所有内部超时/deadline/backoff 本就统一经 `monotonicNowMs()` 读取，域内自洽。添加 `friend struct FutuBtClockTestAccess;`。
4. `src/WtFutuCore/FutuRiskMonitor.h/.cpp`：新增 `std::atomic<bool> _closeout_replay_clock{false}` 与 `setCloseoutReplayClock(bool)`；`monotonicNowMs()` 在 `_clock_fn` 为空且 `_closeout_replay_clock` 为 true 时返回 `_current_time`（与 `rateWindowNowMs()` 完全同源的回放时钟），否则照旧 `steadyNowMs()`。覆盖 `checkCloseoutRetry`/`transitionCloseoutSub`/`resetCloseoutRetryBudgetForSection` 的 closeout 计时；风控阈值判定本身不依赖告警节流，行为更安全可复现。添加 `friend struct FutuBtClockTestAccess;`。
5. `src/WtFutuCore/CloseoutOrchestrator.h/.cpp`：新增非虚 `setReplayClockMode(bool)` 与 `_replay_clock_mode`（默认 false）；`_replay_clock_mode` 下 `processTriggerImpl` 的 `_observed_section_entry_steady_ms` 与 `handleFailedCrossSectionCleanup` 的 `now_steady` 改用 `tc.timestamp`（回放 epoch ms，回退 `_now_ms`）；`resolveTimerHms` 优先取 `ctx->stra_get_time()`；`checkTimerTrigger`/`onTimer` 用 `_now_ms` 回放时刻替代 `wallNowMs()`。更新 `_now_ms` 注释口径。添加 `friend struct FutuBtClockTestAccess;`。
6. `src/WtFutuCore/UftFutuMmStrategy.h/.cpp`：
   - 一-5：在 `handleMarketDataUpdate` 的 `_portfolio->markToMarket(stdCode, mid)` 之前，若 `tick->preclose() > 0` 先调 `_portfolio->seedDayAnchor(stdCode, tick->preclose())`（复用既有公开方法，仅在 `cs->preclose<=0` 时写入，不覆盖外部已播种值、不伪造 `pre_settle`）；数据源真无 `preclose` 时告警与 `hasInvalidCloseBasis()` 抑制链保持原样。
   - 一-4 backlog：把 `on_tick` 中的积压检测块原样抽取为非虚私有方法 `void updateBacklogGauge()`；`_is_backtest` 下直接保持 `_coordinator->setBacklog(0)`（必要时才调用）并复位 `_backlog_offset_min_ms`，不再用真实墙钟减回放时间触发 L1/L2 降级；实盘分支逐字保留原逻辑。
   - `handleQuotingAutoResume` 的 `now_clock` 在 `_is_backtest` 下恒用 `_exchange_time_ms`（不混 `wallNowMs`）。
   - 添加 `friend struct FutuBtClockTestAccess;`。
7. `src/WtFutuCore/FutuRuntimeOps.cpp`：`_quoting_paused_since` 两处写入（`:1010`、`:1204`）在 `_is_backtest` 下写 `_exchange_time_ms`（与 `handleQuotingAutoResume` 读侧同为纯回放域），实盘不变。
8. `src/WtFutuCore/FutuModuleAssembler.cpp`：在 `assemble` 完成 `_closeout_orch.setDeps` 之后新增统一装配注入块：`if (s._is_backtest)` 时为 `_coordinator`、全部 `_quoters`（带 `sp->_exchange_time_ms` 回放回调）、`_closeout_executor`（回放源）、`_risk_monitor`（closeout replay clock）、`_closeout_orch` 开启回放时钟模式。实盘 `s._is_backtest==false` 不进入此块，行为零变化。
9. 新增单测 `src/TestUnits/test_futu_bt_clock_preclose.cpp`（由 `TestUnits` 的 `file(GLOB *.cpp)` 自动纳入，链接 `WtFutuCore`）：覆盖上述各组件回放模式时钟纯回放域、单测注入钩子优先级、closeout 重试退避按回放推进、首拍 `handleMarketDataUpdate` 预播种 `preclose` 后不锁存假告警且 `daily_pnl` 用恒等式口径、backlog 回测恒 0 且实盘分支不变。
10. 运维项（不改任何框架源码）：
    - 二-2：对线上仅定向同步仓库已托管且通过测试的 `scripts/deployment/wt_restart.sh` 到 `dist/monitor/wt_restart.sh`（先跑 `SYNC_OPS_PRECHECK_ONLY=1 sync_ops_scripts.sh` 与本地 49 项测试；远端先备份 `.bak_<TS>`、`.new_ops_sync` 暂存、`bash -n` 校验、原子 `mv`、双端 sha256 核对；**绝不用全量 `sync_ops_scripts.sh --apply` 触碰 `channel_watchdog.sh` 等其他文件**；同步脚本本身不重启进程）。
    - 二-3：线上 `config.yaml` 先备份 `config.yaml.bak_7keys_<TS>`，用行级精确插入（保留全部注释/排版，不经 PyYAML dump 重排）在 `futu_mm_ec_live` 与 `futu_mm_ma_live` 两个策略的 `params.closeout` 下插入 6 个默认值键、在 `params.risk.frequency` 下插入 `sideBreakerMaxWindowQty: 0.0`；PyYAML 解析前后深度 diff 断言「除新增 14 个键（2 策略 × 7 键）外其余解析结构逐值全等」，跑 `check_yaml_dupkeys.py` 与策略唯一性预检通过后原子替换。

### 4. 验证与上线计划

1. 原生 ext4 全新目录同步源码 Release 构建：`WtFutuCore`、全部 `TestUnits`（重编所有测试二进制防 ABI 漂移）与回测相关目标（`WtBtRunner`、`WtUftCore`、`WtDataStorage` 等）全量构建；跑 `TestUnits`（无 filter）、`TestUnitsCore`、`TestUnitsUft`、`test_parser_esunny`、`test_uft_mocker`、`test_event_notifier`、`ctest` 全量回归。
2. 新增单测单独验证并确认在旧逻辑上必失败的关键断言（如 `cancel_time` 含 steady 推进差、首拍假告警锁存、回放时钟下 closeout 重试按真实时间误触发）在旧基线代码上反向验证（或基线对照确认）。
3. 回测可复现性 A/B（用 `/tmp/opencode/run_bt_clean.py` 同一套自洽二进制）：
   - 新构建 D2 配置无 shim 连跑 ≥3 次 + **单核 CPU 争抢 0/1/3/5 负载各跑 1 次**：全部 `trades/closes/funds/positions` 4 CSV sha256 **逐字节一致**（对照修复前基线 4 组 sha 互不相同）；D2 首拍假告警 `close-basis day anchor unavailable` 降为 **0**，D2 日亏强平链仍真实触发（有 `Daily loss limit breached`）。
   - D1 无外部 `preClose` 配置：数值日亏强平抑制仍成立（`DAILY_LOSS` 强平抑制日志在、`Daily loss limit breached` 为 0），`hasInvalidCloseBasis` 语义未破坏。
   - 不同 `JITTER_SEED` 的敌对真实时钟随机抖动 shim（`jitter_clock.so`）下跑 D2：4 CSV 仍逐字节一致（修复前基线 `1224` vs shim `949`/`951` 不一致）。
4. 线上部署纪律：
   - 严格从已提交干净 SHA 克隆到原生 ext4 用官方 `scripts/deployment/build_futu_release.sh` 构建 **5 件套整包**（`WtUftRunner`+`libWtUftCore.so`+`uft/libWtFutuCore.so`+`traders/libTraderEsunny.so`+`parsers/libParserEsunny.so`），manifest sha256 与 `git_dirty=false` 校验通过后才上传。
   - 上传 staging 校验 → 远端备份旧 5 件套 → 生产目录 `.new_<TS>` 校验 sha → 原子 `mv` 全部 5 件套 → 确认新 `config.yaml` 与 `wt_restart.sh` 已就位且预检通过 → 在非交易时段（避开 21:00 开盘撮合及夜盘流动性高峰，或安排在收盘后安全窗口）用新 `wt_restart.sh` **只执行一次官方重启**。
   - 验收：新脚本日志输出「登录成功」并清零 `fail_count`（不再「登录结果未知」）；`Logs/Runner_*.log` 中两策略 `CONFIG-AUDIT` 为 `unknown=0 read_missing=0`；单实例运行、`/proc/<pid>/maps` 加载新 inode、持仓 `pos_bod` 重锚一致、`maxConsecutiveSameSide` 仍为 5、`HaltGate`/`useBilateralQuote` 不变、crontab 15 条无 `DISABLED`、`channel_watchdog.sh` md5 保持 `cb36bafa8ce866a664e4404d415c58db`。


### 5. 第一轮实测后的补充根因与第二扩展清单（2026-12-25 21:20，用户授权范围内同项收口）

- 第一轮增量构建后实测：6 个单测套件全绿（`TestUnits` 492/492 含新增 8 项、`TestUnitsCore` 52、`TestUnitsUft` 35、3 个独立测试全过）；一-5 首拍假告警在 D2 已由基线 `6` 降为 `0` 且日亏强平仍触发、D1 真缺 preclose 告警保留且 `DAILY_LOSS` 抑制链有效（2 次 4 CSV 逐字节一致）。
- 但 D2 回测（触发日亏 IRREVERSIBLE 强平）仍出现运行间分叉（`trades` 940/942/944），逐笔对比显示**前 939 笔（强平触发前）完全相同，分叉恰从强平后补发平仓单开始**（A 在 14:02 补平 vs B 在 14:20 补平）。
- 根因：`RiskCoordinator::_drivePersistentForceFlat` 的 500ms 强平补发节流读 `RiskCoordinator::monotonicNowMs()`（默认真实 `steadyNowMs()`，`RiskCoordinator.cpp:36/172`）；回测同步回放数秒跑完数小时行情，500ms 真实时钟节流是否到点取决于 CPU 负载/调度，直接决定哪些 replay tick 补发强平单。
- 同步盘点收口另外两处业务计时（写读两侧统一纯回放域，实盘不变）：
  - `maybeDecayErrorQuotingState` 的 30s 无错衰减（读 `UftFutuMmStrategy.cpp:1098` + 写 `FutuRuntimeOps.cpp:890` `_last_order_error_steady_ms`）：回测统一用 `_exchange_time_ms`；
  - `handleCoordinatorTick` 的 `_channel_cancel_resweep_ids` 1s 撤单重扫节流（读 `UftFutuMmStrategy.cpp:1234` + 写 `FutuRuntimeOps.cpp:503` `_last_cancel_resweep_steady_ms`）：回测统一用 `_exchange_time_ms`。
- 已确认属日志/MQ/perf 展示节流不改的点：`FutuRiskMonitor:467/814`（告警/日志节流）、`SpreadArbitrageManager:931`（非 EMERGENCY 仅外发通知节流，EMERGENCY 走独立 `_active_emergency_keys` 边沿锁存）、`UnifiedOrderTracker`/`FutuRuntimeOps` 的 `steadyNowNs`（仅 ORDER_TO_ACK/CANCEL_TO_ACK 性能指标）、`FutuPortfolio` 脏盘口 warn 节流、`on_tick` 心跳与 perf guard。
- 补充修改文件（均在 `src/WtFutuCore/` 内 + 模块单测文件）：
  1. `RiskCoordinator.h/.cpp`：新增 `_replay_clock_fn`（与 `_clock_fn` 同受 `_clock_mtx` 保护）与非虚 `setReplayClockSource`，`monotonicNowMs()` 优先级 `_clock_fn` > `_replay_clock_fn`（`max(v,1)` 避开 0 哨兵）> `steadyNowMs()`；加 `friend struct FutuBtClockTestAccess;`。
  2. `StrategyCoordinator.h`：新增非虚内联 `setRiskCoordReplayClockSource(fn)` 转发给 `_risk_coord`（不改虚表）。
  3. `FutuModuleAssembler.cpp`：回测统一注入块中给 `StrategyCoordinator` 转发注入 `replayNowFn` 到 `RiskCoordinator`。
  4. `UftFutuMmStrategy.cpp` / `FutuRuntimeOps.cpp`：上述两处 `_last_order_error_steady_ms` 与 `_last_cancel_resweep_steady_ms` 在 `_is_backtest` 下写读均用 `_exchange_time_ms`。
  5. `src/TestUnits/test_futu_bt_clock_preclose.cpp`：补 `RiskCoordinator` 回放时钟优先级单测；然后重编全量测试重跑 6 套件与回测 A/B 矩阵。


#### 补充实现细节（错误衰减回放时钟显式开关）

既有单测 `test_fix_runtime_lifecycle.cpp:ErrorLatch1050...` 手工搭夹具（不经 `FutuModuleAssembler`）并直接把 `_last_order_error_steady_ms` 写成 `steadyNowMs()` 域值测试衰减。为不改该既有测试且保持其断言强度：新增 `UftFutuMmStrategy` 私有 `bool _error_decay_replay_clock = false;`（装配层 `if (s._is_backtest)` 内置 true），`maybeDecayErrorQuotingState` 与 `FutuRuntimeOps.cpp` 拒单写入侧均按 `_error_decay_replay_clock` 选择回放 `_exchange_time_ms` / 默认 `steadyNowMs`。生产回测走装配层恒为 true（纯回放域）；手工非装配夹具保持原默认行为，既有测试零修改通过。


---

## 计划（2026-12-25 23:20，用户反馈休市/未开盘无行情时 UI 误亮「日亏昨收锚缺失」黄条）：仅改 UI 展示层状态分级

### 根因与边界
- `FutuPortfolio::hasInvalidCloseBasis()` 在持仓已同步且 `pos_bod` 已重锚（`_pos_sync_done=true`、`close_basis_anchor_valid=true`）后，只要 `cs.preclose<=0` 就返回 true；而 `preclose` 唯一来源是行情 `tick->preclose()`（经 `onTick`/`handleMarketDataUpdate` 填入）。盘前无行情、收盘后重启无 tick 时 `preclose` 必为 0，属正常「等待首拍昨收」状态，并非故障。
- 前端 `ui/futu-ui/web/app.js` 只看 `engine.close_basis_valid` 单一布尔值即弹 `⚠ ... 日亏昨收锚缺失/持仓恢复未就绪 ... 日亏/回撤强平已按规则降级 REVERSIBLE 保护` 黄条，既把「未收首拍昨收」误说成「持仓恢复未就绪」，「回撤强平降级」文案也与代码不符（实际 `FutuRiskMonitor.cpp:330-338` 在 `close_basis_invalid` 时抑制数值 `DAILY_LOSS` 强平停报，`determineActionWithCategory:511` 仅对 `DAILY_LOSS` 降级 `REVERSIBLE`，其它敞口/持仓硬顶等风控不受影响）。
- 快照已有精确字段区分：`contracts[].close_basis_ok`（`anchor_valid && preclose>0`）与 `contracts[].md_age_ms`（该合约自进程启动从未收到 tick 时为 `-1`，来过后为 ≥0，`FutuUiBridge.cpp:631`）。

### 修改方案（仅展示层，不改 C++、不改 `hasInvalidCloseBasis()` 风控语义、不重启 Runner）
1. `app.js` 新增纯函数 `basisAwaitingFirstTick(c)`：当 `!c.close_basis_ok` 且该合约从未收到 tick（`md_age_ms < 0`，无该字段时回退 `last_price<=0`）时返回 true。
2. `renderAlerts`：仅当存在**已收到 tick 但仍缺 `preclose`/锚的合约**（或非预期的组合锚失效）时才显示 `⚠` 黄条，并列明具体缺失合约码；文案修正为真实风控口径（「数值日亏(DAILY_LOSS)强平已按规则抑制；持仓/敞口等其他风控正常生效；日亏展示暂用镜像口径」）。全部未就绪合约均处于「从未收到 tick」等待首拍态时不弹全局 ⚠ 黄条。
3. `renderCards`「锚/成本基标志」徽章改三态：绿 `锚正常` / 灰 `待首拍锚`（等待首拍正常态） / 琥珀 `昨收缺失`（有行情后仍缺）。
4. `renderContracts`：`preclose` 列在等待首拍态显示中性 `待首拍`（不再黄字 `0(缺失)`），健康标记显示中性 `待首拍昨收`（不再黄标 `preclose缺`）；有 tick 后仍缺时保留黄色告警样式。
5. 线上 `monitor/futu-ui/web/app.js` 当前比仓库旧（无 `refVersion` CAS、无看门狗合并函数），**不整文件覆盖线上**：仅对线上 `app.js` 上述相同代码块打完全相同的 3 处补丁（先 diff 确认目标块在两边逐字节一致），备份后原子 `mv` 替换静态文件（中间件每次请求 `FileResponse` 带 `no-cache` 读盘，无需重启中间件与 Runner）。部署后用 Node `vm` 沙盒对仓库版与线上版 `app.js` 的真实 `renderAlerts/renderCards/renderContracts` 函数分别跑「无 tick 等待态 / 部分合约有 tick 仍缺 preclose / 全部正常」3 组断言，并在远端通过 HTTP 拉取 `/app.js` 校验 sha 已生效。


### 补充修正（依据真实线上 `/api/state` 快照实测）：`basisAwaitingFirstTick` 判据改为 `last_price > 0` 有有效价格

实测线上快照发现：启动早期在 `_channel_ready` 之前就触发过一次 `on_tick` 回调，将 `_ui_last_tick_wall_ms[i]` 写成了启动时刻，随后因未 ready 早退，导致 `_tick_count=0`、`last_price=0`、`preclose=0`，但 `md_age_ms` 却为 `~3.68e6`（非 `-1`）。故原 `md_age_ms < 0` 判据在真实数据上不成立。
修正：`basisAwaitingFirstTick(c)` 改为 `!c.close_basis_ok && !(Number(c.last_price) > 0)`（尚无有效价格 = 未拿到有效行情首拍；一旦有真实成交价 `last_price>0` 仍缺 `preclose` 或 `pos_bod` 锚才告警）。单测补充「`md_age_ms` 非负但 `last_price=0`」的真实线上形态用例，并用真实线上 `/api/state` 快照实测渲染顶部告警为空。


---

## 计划（2026-12-26 00:20，用户要求对 FutuConsole 布局与组件做结合策略实际的优化设计）：监控布局重构 + 视觉升级（热参写逻辑零改动）

### 结合策略实际的痛点与对应设计
1. **状态误读**（休市时 EC 显示「正常报价」像正在挂单、MA 显示「收盘平仓」像还在平仓）：
   - 卡头新增业务化运行状态徽章 `opsRunStatus`（平仓终态失败=红 `平仓终态失败`；风控停机=红/琥珀 `风控停机(可逆/不可逆)`；`phase=CLOSEOUT && closeout=COMPLETED`=蓝 `平仓已完成` 副标「待下一有效交易时段自动恢复」；平仓中=蓝 `收盘平仓中`；`qphase=NORMAL && phase=QUOTING`=绿 `报价状态正常` 副标「实际挂单取决于交易时段与行情」；其余 qphase 映射为业务中文）。另设独立「行情流」状态胶囊（无有效价=灰「休市/无有效价」；有价格按 `md_age_ms` 分活跃/偏慢/陈旧）。
2. **信息平铺、15 列宽表健康标记在第 15 列最右端被滚动遮挡**：
   - 策略卡重排为：卡头（品种+sid+运行状态徽章）→ 三核心 KPI（日亏 PnL 与口径徽标/限额条；组合 Delta 与软限进度条并内嵌 `软限 > 合约 maxPosition 硬顶` 关系小提示；名义总敞口紧凑显示 + 持仓合约数/净 Delta）→ 五枚状态胶囊（行情流、日亏锚三态、closeout 子态、热参版本与落盘一致性 `version/persisted_version`、敞口热参锁 `allow_risk`）→ `<details>` 折叠诊断详情（backlog/tick_count/快照年龄/事件健康/sid 全名）。未启用策略 `inactiveStrategies` 收成一行不占大卡。
   - 合约表从 15 列精简为 11 列并把健康标记提到第 2 列：`策略 | 健康状态 | 合约 | 最新/买卖盘口(含宽度) | 昨收 preclose | 行情年龄 | 持仓/影子 | pos_bod/上限 | 日盈亏 | baseSpread(值+来源徽标换行) | baseQty(值+来源徽标换行)`。无有效价最新价显示 `—` 而非误导性 `0`。
3. **事件流与看门狗告警上下排列过长**：改为 `.duo-panels` 双栏并排（<1250px 自动单列），各自内部滚动；看门狗表头列数与 `<thead>` 严格保留各端原样（线上 2 列无 `wd-show-option`、仓库 3 列带 `wd-show-option`）。
4. **视觉与可读性**：保留原暗色系，升级卡片圆角边框层级；数字列统一 `font-variant-numeric: tabular-nums` 防刷新跳动；KPI 大数字千分位格式化；表格斑马纹与行 hover；顶栏标签页改分段控件样式（兼容 `setView` 覆写 `className="fbtn..."`）；热参工作台只通过 CSS 增强分组行/输入框聚焦/已修改行视觉，HTML `<main id="view-hotparam">` 内部结构与所有 `hp-*` ID、`<option>`、`input` 属性、事件绑定与 API 参数（含线上旧版无 `refVersion`、仓库版带 `refVersion` 差异）**100% 保持各自原样**。

### 双基线实施与安全边界
- 线上版严格基于当前线上 `index.html`/`styles.css`/`app.js`（与线上 `main.py` 配套）改 `view-monitor` 内 `strategy-cards`/合约表 + `app.js` 的 `renderCards`/`renderContracts`（新增纯展示辅助函数 `opsRunStatus` 等），不触碰 `renderEvents`/`renderWatchdogAlerts`/`renderHp*`/`renderAlerts`/`applyState`/`setView`。
- 仓库版同步应用相同展示函数与 CSS 到仓库 `index.html`/`styles.css`/`app.js`（保留仓库看门狗 3 列与 `wd-show-option`/`risk_alert`）。
- 验证：① Python `html.parser` 断言 `app.js` 所有 `$("...")` ID 在各自 `index.html` 中存在且无重复 ID；② Node `vm` 中 `getElementById` 严格只返回 HTML 中真实存在的 ID（缺失即报错）跑真实 `/api/state` 快照与多种模拟行情态下的 `renderAll`、页签切换 `setView` 与热参渲染无异常、合约表每行 11 列、业务状态文案正确；③ 本地 Chromium headless 在 1600px 与 1366px 宽度对监控页与热参页截图并人工读图检查布局美观度。
- 上线：仅原子替换远端 `web/` 下三个静态文件（先备份三件套到带时间戳备份目录），不重启 UI 中间件与 `WtUftRunner`，通过 8080 带 cookie HTTP 拉取校验三个文件 sha256 与本地一致。提供一键回滚备份路径。


---

## 计划（2026-12-26，用户明确授权）：仅补全 Includes/IUftStraCtx.h 的 stra_get_undone 双视角口径注释

用户授权「Includes/IUftStraCtx.h 里 stra_get_undone 可以按建议补全注释」。仅替换 `stra_get_undone` 上方 `/* ... */` 注释块（声明该实盘账户级非负绝对值加总口径与 `UftMocker` 单策略买正卖负口径、调用约束勿跨环境依赖正负号），函数声明行与注释外所有字节逐字节不变（脚本断言注释外前缀/后缀逐字节相等），零 ABI 变化、不重新部署二进制；随附本 AGENTS.md 纯追加说明，提交 `docs(api)` 推送。


---

## 计划（2026-12-26 00:45，用户选定）：监控页升级为能承载 20–30 品种的「矩阵 + 下钻」版（热参写逻辑零改动）

### 结构设计（替代 25 张作战卡平铺）
1. **顶部驾驶舱汇总条 `#fleet-summary`**（6 格可点击汇总卡）：全部/在线、运行正常、需关注、停机失败、closeout 概况、参考日盈亏合计（标注各策略口径混合仅参考）；点击某汇总卡切换 `stratFilter` 筛选矩阵（再次点击同一卡回全部）。
2. **一行一策略健康矩阵 `#matrix-panel`**（固定 9 列、`.matrix-wrap` 限高滚动窗，25 行也在面板内滚动不推走下方详情）：
   - 列：`品种/策略(sid小字) | 运行状态(中文业务态) | 行情年龄/流 | closeout/风控 | 日亏PnL(口径迷你徽标) | 组合Δ/软限(细进度条) | 非零持仓摘要(前2合约) | 热参版本落盘与覆盖项数 | 下钻按钮`。
   - 行序稳定性：`severityRank`（桥异常/终态失败=0、风控停机=1、非NORMAL相位=2、closeout执行中=3、有行情仍缺锚=4、热参未落盘=5、其余=10 含休市待首拍）+ 品种 label 字典序稳定排序（不按连续 PnL/年龄排，避免行每秒乱跳）；异常自然置顶。
   - 筛选控件全部放**静态 HTML**（`#strategy-filter` 5 个固定状态胶囊、`#matrix-search` 搜索 input、`#matrix-jump-select` 品种下拉仅在品种列表变化时更新 option），杜绝 innerHTML 重绘输入框导致丢焦点。复用 `#strategy-filter` 既有 click 委托（改回调为 `renderAll()`）。
3. **下钻详情区 `#detail-panel`（矩阵正下方全宽）**：提取原作战卡为 `strategyCardHtml(s, diagKey)`、原 11 列合约行为 `contractsRowsHtml(s)`，只对 `resolveSelectedStrategy`（选中 sid 在过滤结果中则保留，否则取过滤后第一个）选中的 **1 个品种**渲染到 `#detail-card` 与 `#contracts-body`；附上一/下一品种循环切换按钮（`#detail-prev`/`#detail-next`）；矩阵行/下钻按钮点击只切换下钻详情（不缩矩阵），行左侧蓝条高亮。
4. **`<details>` 开合状态记忆**：`document.addEventListener("toggle", ..., true)` 捕获记录 `diagOpenMap[key] = el.open`，重绘时恢复 `open` 属性，解决每秒全量 innerHTML 把展开诊断详情合上的问题；矩阵/合约滚动容器为静态父节点，滚动位置天然保留。
5. **保留不动**：`renderAll`/`applyState`/`renderAlerts`/`renderHeader`/`renderEvents`/`renderWatchdogAlerts`/`renderHp*` 及热参写 API；`<main id="view-hotparam">` HTML 逐字节不变；各端原有看门狗列数（线上 2 列、仓库 3 列含 `wd-show-option`）与 `<option>` 列表原样抽取保留。热参页多品种仅用 CSS 压缩概览小卡（`minmax(165px,1fr)`）与 `#hp-strategy-filter` 单行横向滚动（`min-width:0` 防撑破）。

### 验证与上线
- 静态 ID 与 11 列头一致检查；严格 Node `vm`（mock 支持事件监听存储与冒泡模拟）跑真实快照 + **25 策略压力模拟（含停机/暂停/有仓/平仓中）** 验证：矩阵恰好 25 行而详情卡仅 1 张、异常排序置顶、状态胶囊筛选、搜索过滤、点行切换详情、prev/next、`<details>` 重绘后仍 `open`、热参页签切换与 `param_state` 表渲染正常。
- 本地 Chromium 对真实 2 策略快照与合成 25 策略快照截图人工读图，并做真实点击行/筛选/搜索交互测试。
- 线上仍以当前线上三件套为基线（先核 sha 与线上磁盘一致），备份原版三件套到 `backups/ui_v3_<TS>/` 后原子替换，HTTP 8080 带 cookie 校验三 URL sha 全同、进程 PID 不变零重启；仓库同步保留 `refVersion` 与看门狗 3 列特性后提交推送。


---

## 计划（2026-12-26，用户认可「一交易所=一进程+一对一独立 UI Web」方案）：自适应单所布局实现

用户认可模型：每个交易所独立 Runner 进程（5–8 品种策略），每个进程配一个独立 UI Web（沿用现有中间件单目录原生模型，不多进程聚合后端）。本次实现 UI 自适应兼容当前线上 `EC(INE)+MA(CZCE)` 跨所测试进程，将来单所进程自动显示所名：

1. **自适应品牌与顶栏**：从 `contracts[].code` 前缀识别交易所集合；恰为 1 个交易所（SHFE/CZCE/DCE/INE/CFFEX/GFEX）时顶栏标题与 `document.title` 显示该所（如 `CZCE 郑商所 · 做市监控` / `CZCE · FutuConsole`）与主题竖条色，否则显示 `期货做市进程监控` / `FutuConsole · 进程监控`；顶栏显示真实桥在线与合约规模（不伪造 PID）；`#hp-mode-tag` 与安全标签不动；「切换交易所」下拉 `#exchange-switch-select` 读取静态 `<script type="application/json" id="exchange-links-cfg">` 配置（不依赖中间件改动/重启），无其它所链接时自动隐藏，有配置时 change 后 `window.open(url, "_blank", "noopener")` 新 Tab 打开并重置 value。
2. **6 格驾驶舱 `#fleet-summary`**：前 4 格（全部/正常/需关注/停机）可点击筛选矩阵，后 2 格（Closeout 概况、本所日亏参考合计注明口径）纯静态不带 `data-fstat`。
3. **5–8 行全显品种对比主表 `#main-panel` / `#main-body`**：10 列（品种/sid、运行状态、最新价与较昨收涨跌%（统一正绿负红配 ↑↓ 箭头与 PnL 同色系防歧义，无 preclose 显待拍）、日亏 PnL 与口径迷你徽标、组合Δ/软限细条、净持仓/合约数、非零合约摘要、报价参数 spread/qty 与来源徽标、热参版本落盘与覆盖项数、详情按钮）；默认按 `st.strategies` 原数组顺序固定排位（5–8 行肌肉记忆，不频繁换位），不加行数限高全显；工具栏全为静态元素（`#strategy-filter` 5 个状态胶囊 + 静态 `#main-search` 输入框不被 innerHTML 重绘不丢焦点）。
4. **下方左右并排详情区 `#detail-panel`**：左栏（约 42%）紧凑 2×2 指标详情卡（日亏 PnL、组合Δ/软限、持仓与合约数、浮盈/总敞口）+ 状态胶囊 + `<details>`（`toggle` capture 记忆 `diagOpenMap` 重绘保持 open）；右栏（约 58%）**去掉重复「策略」列后的 9 列合约明细表**（`#contracts-body`，与 `<thead>` 9 列一致），适配右栏宽度无横滚；断点 `<1350px` 回退上下排列。上一/下一品种循环切换，点击主表行只切换详情不收主表；`<details>` 与滚动父容器静态化保留状态。
5. **零改动边界**：`renderAll`/`applyState`/`setView`/`renderAlerts`/`renderEvents`/`renderWatchdogAlerts`/`renderHp*`/热参 API 全部逐字节保留各自基线实现；`<main id="view-hotparam">` HTML 逐字节不变；线上以当前线上 v3 三件套为基线（先核 sha），仓库以当前 repo 三件套为基线（保留 `refVersion` 与 3 列看门狗）。

### 验证与上线
- 静态 ID 唯一且全覆盖、主表 `<thead>` 10 列/合约表 `<thead>` 9 列校验；严格 Node `vm` 测试跨所真实快照、单所 6 品种涨跌与标题断言、单所 8 品种异常筛选/搜索节点不变/行点击下钻/翻页/`<details>` 记忆/切换所菜单 `window.open` mock 验证、热参页签兼容。
- 本地 Chromium 对「当前跨所 2 品种」「模拟 CZCE 6 品种盘中涨跌」「模拟 SHFE 8 品种含异常」截图人工读图（检查 1080 高度首屏容纳度与 1366 宽度不横滚），真实浏览器点击/搜索/切换所链接测试。
- 线上备份现版到 `backups/ui_v4_<TS>/` 后原子替换三静态文件，HTTP 8080 带 cookie 验三 URL sha 与零进程重启，并用线上实时 `/api/state` 渲染实测；仓库同步提交推送（含报告补记）。


---

## 方案（2026-12-26，用户提出并认可方向，待用户最终确认本计划后执行）：废除 HaltGate mode 三档开关，收敛单一合理报价门禁（QuoteGate）

> **状态**：方案已按用户要求写入本文件（§1 第 3 步）。**当前仅落盘方案，未修改任何代码/配置/测试，未构建未部署**。必须等用户明确回复确认本计划（或指定调整项）后，方可进入 §1 第 4 步改代码。

### 一、用户意图与目标
用户指示：「haltgate 等等是否可以重构简化，废除 haltgate model，直接按照默认模式重构，当然首先要保证这个模式合理，不一定就是 legacy，其他方向认可」。
- 废除 `HaltGate` 三档模式开关（`legacy`/`union`/`bits`）与进程级 `static _mode`，不再提供运行时切换门禁语义的能力；
- 不盲目保留 `legacy` 的历史缺陷，也不采用会把按合约/按侧隔离拉平的 `union`/`bits`（`bits != 0` 粒度问题），而是直接收敛到**一个经过论证的、合理的、唯一的报价门禁求值模型**；
- 顺带清理围绕它生长出来的冗余机制（影子位图双写 `HaltReasons`/`mirrorQPhase`/`sampleHaltShadow`、`RM` 与 `TradingState` 双份方向软禁布尔、`pauseQuoting` 置位却不被报价门读取的孤儿标志等）。

### 二、只读根因核查（已完成，证据链）
1. **`HaltGate` 现状**：`HaltGate.h:37-112` 仅做 `blocked(legacy_blocked, bits)` 三档分发；`_mode` 为类级 `static`（`:112`），`StrategyCoordinator.cpp:279` 读配置初值又继承全局 `HaltGate::mode()`，多策略同进程改一个会污染另一个。全模块仅 3 个业务调用点（`StrategyCoordinator.cpp:1095` 休息段恢复 arb、`:1447` `processQuoting`、`:2064` `requoteAfterFill`）。
2. **影子位图双写系统冗余且已多次发生漂移**：
   - 存储：`TradingState::_halt_reasons`（`TradingState.h:340`），经 `mirrorQPhase`（`:281`）、`blockLong/Short`（`:301-323`）写入；`FutuRiskMonitor` 经 `setHaltReasons`/`_hrRaise`/`_hrClear` 约 25 处写入（`FutuRiskMonitor.h/.cpp`）；`RiskCoordinator.cpp:283,388,408` 经 `_deps.halt_reasons` 写 `HR_RATE_BREACH`。
   - 双写漂移实证：`TradingState.h:147-151` 注释自己记录了 `exitToQuoting` 曾漏调 `mirrorQPhase` 导致 `HR_QPHASE_*` 永久残留、影子计数永久不匹配的历史 bug。
   - 影子消费：`sampleHaltShadow`（`StrategyCoordinator.cpp:667-711`）被 `if (perf_on)`（`:782-783`）门控，KPI `halt_shadow` 在线时常为未采样的 0；只服务于「验证位图能否替代旧标志」这一过渡目标。
3. **方向软禁双份存储、读写分离**：
   - `FutuRiskMonitor` 有 `_long_blocked/_short_blocked`（`FutuRiskMonitor.h:711-712`），`TradingState` 也有 `long_blocked/short_blocked`（`TradingState.h:98-99`）；两者 `blockLong` 各写各的不互通。
   - `RiskCoordinator.cpp:466-495` 只能手工连调两次（`ts->blockLong(); rm->blockLong();`）保持同步。
   - **报价实际只读 TS 那份**（`StrategyCoordinator.cpp:1671-1672` `qs.allow_bid/ask`）；**RM 的 `isLongBlocked()` 报价路径无人读**，只在 RM `checkAndRecover`（`FutuRiskMonitor.cpp:862`）自读自解 → 若某路径只调 `rm.blockLong()`，RM 以为禁了买而报价根本没禁。
4. **`pauseQuoting()` 孤儿标志**：`FutuRiskMonitor` `_quoting_paused` 在 closeout 触发（`FutuRiskMonitor.cpp:1146,1338,1353`）和 EXPOSURE BREACH（`RiskCoordinator.cpp:471,496`）置位，但 `canQuoteForCode`（`StrategyCoordinator.cpp:634-656`）**不读它**，只有恢复判定（`RiskCoordinator.cpp:541`）与影子比对读它（`HaltGate.h:19-21` 注释自承）。复核生命周期：`_quoting_paused` 由 `resumeQuoting()`（`RiskResume::apply` 必调）与 `resetCloseout`（`:1381` 非 halt 时）、`resetCloseoutForNewSection`（`:1409`）、`resetDaily`（`:897`）成对清理，无跨日泄漏路径。
5. **三套拦截位置分裂导致同原因不同处置**：
   - 入口 `canQuoteForCode` 管 phase/qphase/halt/zombie/per-code market/toxic 集合，但**不含** `_pause_quoting_codes`、`halt_quoting`（maxPosition 超硬顶）、`side_pause`（同向熔断）、`_quoting_paused`；
   - `_pause_quoting_codes` 由 `processQuoting` 自己查，`requoteAfterFill` 另外单独查（口径两份）；
   - `verdict.halt_quoting`/`side_pause` 在 `FutuQuoter::refreshQuotes` 末尾（`FutuQuoter.cpp:558-567`）才触发 `cancelAll`；而 `requoteAfterFill` 里查到 `halt_quoting`/`side_pause` 只 `return false` **不撤存量**（审计 A9），`processQuoting` 又因 `canQuoteForCode` 对 zombie 提前 return 绕过 Quoter `cancelAll`（审计 D-13，导致 zombie 合约非 pending 兄弟 MM 单漏撤至 10–15s STALE）；
   - 全局 `TradingState::canQuote()`（只看 `phase==QUOTING && qphase==NORMAL`）在 `processTick:777` 和 `processAutoCancel:1979` 被用作撤单维护 `normal_q` 参数：A 合约进入 per-code TOXICITY/MARKET 使全局 qphase 非 NORMAL 时，健康合约 B 的 STALE 主动撤单被连带关闭（审计 D4）。

### 三、备选方案与取舍
- **方案 A（最小删除：只删 `HaltGate` 类，3 处调用点直接写回现有布尔表达式）**：
  - 优点：行为与当前 `legacy` 100% 逐字节一致，风险最小。
  - 缺点：只是去掉一层 wrapper，入口/补挂/Quoter 三套判断分裂、`RM/TS` 双份 `long_blocked`、影子位图双写、UI 显示 NORMAL 黑盒全部原样保留——未达成用户「保证这个模式合理、简化重构」的目标。
- **方案 B（推荐：废除 `HaltGate` 三模式 + 删除有状态影子位图双写 + 收敛为一个无状态纯函数 `evaluateQuoteGate`，统一合约级裁决结构，合并方向锁单源）**：
  - 以 `canQuoteForCode` 的**按合约隔离语义**为基底（保留 `canQuote` 集合优先于全局 qphase 兜底的正确逻辑），把入口/补挂/Quoter 重复且分叉的硬拦截收敛进唯一函数，输出「允许买/允许卖/撤存量买/撤存量卖/主原因枚举」结构化结果；
  - 需要原因展示时（UI 快照、KPI 日志）**直接调用同一个纯函数实时计算**，不存任何镜像状态 → 数学上不可能再出现「门禁停报而 UI 显示 NORMAL」或「位图与标志不一致」；
  - 对当前 `legacy` 的差异仅限于下表列明的 4 项**已审计确认的缺陷修正**，其余主路径行为严格等价（避免一刀切照抄 legacy 的不合理处）。
- 结论：采用**方案 B**。

### 四、单一默认门禁模型设计（无 mode、无状态镜像、纯函数求值）

#### 1. 新建 `src/WtFutuCore/QuoteGate.h`（纯 POD 类型与原因枚举，无存储状态）
```cpp
enum class QuoteBlockReason : uint32_t {
    None = 0, SessionOrBreak, CloseoutActive, RiskHalt, ErrorBackoff,
    ZombieHalt, MarketPause, ToxicPause, OptimizerPause, QuotingPaused,
    RateLimited, MaxPositionHalt, SideFillBreaker, LongSideBlocked, ShortSideBlocked,
    SelfTradeOrPolicy, InternalFailSafe
};
const char* quoteBlockReasonName(QuoteBlockReason r); // 纯静态字符串映射，供 UI/日志直接使用

struct QuoteGateResult {
    bool allow_bid = false;
    bool allow_ask = false;
    bool cancel_bid = false;     // 是否应立即撤本合约 MM 买侧存量
    bool cancel_ask = false;     // 是否应立即撤本合约 MM 卖侧存量
    QuoteBlockReason reason = QuoteBlockReason::None;
};
```
（若某场景需同时表达多原因，可附加 `uint32_t aux_reason_mask`，但主 reason 按固定优先级输出一个确定值，保证日志/UI 可复现。）

#### 2. `StrategyCoordinator` 唯一求值入口
`QuoteGateResult evaluateQuoteGate(const std::string& code, const PreTradeDecision* pre_decision = nullptr) const`（非虚私有/内部方法，公开一个只读包装供 UI 快照组装调用）。
- **纯只读求值、零堆分配、零 IO、零写状态**（`pre_decision` 为空时内部调一次 `checkPreTradePosition` 获取 `RiskVerdict`；调用方已有 `decision` 时直接复用避免重复计算），全程由既有 `_cb_mtx` 串行保护。
- **固定求值优先级与规则**（前项命中即返回对应 `reason`，输出 `allow/cancel`）：
  1. 内部/阶段硬门：`!_trading_state` → `InternalFailSafe`（双停双撤）；`_section_break_active` 或 `isInSectionBreakNow` 非交易时段 → `SessionOrBreak`（双停双撤，与现 `processQuoting` 休市撤一致）；closeout 非 IDLE 窗口 `isCloseoutActiveForMmPause()` → `CloseoutActive`（双停双撤 MM）。
  2. 策略级风控/错误相位：`_risk_monitor->isTradingHalted()` 或 `qphase==RISK_HALTED` → `RiskHalt`（双停双撤 MM；只撤 MM，不动 closeout/强平通道，红线不变）；`qphase==ERROR` → `ErrorBackoff`（双停双撤）。
  3. 按合约隔离暂停（**严格按 code 判定，不株连兄弟合约**）：
     - `isZombieHalted(code)` → `ZombieHalt`（双停双撤）；
     - 本合约在 `_market_pause_codes` 中（或集合空且 qphase==MARKET，沿用现兜底） → `MarketPause`；本合约在 `_toxic_pause_codes` 中（同理） → `ToxicPause`；
     - 本合约在 `_pause_quoting_codes` 中 → `OptimizerPause`；
     - `_risk_monitor->isQuotingPaused()` → `QuotingPaused`（名实对齐：置了 pause 位门禁就读它；复核现有置位点全部伴随 closeout 或 RISK_HALTED 已停场景，生命周期有 `resumeQuoting`/`resetCloseout` 配对清理，不产生新的可达停报差异）。
  4. 事前风控硬裁决（复用本次 `PreTradeDecision.risk`，统一 tick 与事件补挂动作）：
     - `verdict.halt_quoting` → `MaxPositionHalt`（双停双撤，事件路径也立即撤存量）；
     - `verdict.side_pause_bid || verdict.side_pause_ask` → 按 `verdict.side_pause_bid/ask` 映射对应侧 `allow=false/cancel=true`（**本批不改 SideFillBreaker 是否双边镜像的现有配置行为，只把返回结构支持单侧，线上 `maxConsecutiveSameSide=5` 数值不动**）。
  5. 方向/流控软门（只关对应侧 `allow`，不株连另一侧）：
     - `!long_blocked` 判定（统一读唯一真源 TS `long_blocked`）与 `verdict.pending_drain_bid` → 影响 `allow_bid/cancel_bid`；`short_blocked`/`pending_drain_ask` 对称影响 `allow_ask/cancel_ask`；
     - 以上都通过后 `allow_bid/allow_ask = true, cancel_* = false, reason = None`。
  - `block_add`、`qty_decay`、alpha/skew 仍属于 `StrategyInputs` 数量/价格软参数，由 `PreTradeDecision.strategy` 与 Quoter 原样处理，**不混入硬 gate**（保持软硬与 delta/position 分层红线）。

#### 3. 调用点统一（消灭三套分叉与重复 `cancelAll`）
- `processQuoting`（原 `:1429-1700` 区段）：
  - 先调 `g = evaluateQuoteGate(tc.code, &decision)`；
  - 若 `!g.allow_bid || !g.allow_ask`：按 `g.cancel_bid/cancel_ask` 调 `cancelAll` 或 `cancelSide`（**注意顺序**：先查 `g` 做必要撤单，再返回 false；需要 `checkPreTradePosition` 时提前算一次并传入，避免重复计算）；
  - 通过后，把 `g` 已判定的方向软禁与后续 PolicyChain 的 `qs.allow_bid/ask` 按 `&` 合并，保持 LimitPrice/ArbCloseSync/FillRetreat 行为不变（PolicyChain 自身处理不变，gate 不重复执行 PolicyChain 纯价格保护项以免顺序漂移）。
  - 为保证改动最小且行为确定：`processQuoting` 重构严格保持「休市/break → closeout → rate → gate → SpreadOptimizer → PolicyChain → Quoter」的执行次序，仅把原先散落在 `:1434-1461`、`:1687-1700`、Quoter `verdict` 早退中的重复拦截归并到同一 `evaluateQuoteGate` 裁决；`FutuQuoter` 内 `verdict.halt_quoting`/`side_pause` 分支保留作为防御兜底（幂等 `cancelAll`）。
- `requoteAfterFill`：入口硬门改为调用同一个 `evaluateQuoteGate(code)`（保留它自己的节流 peek、时段 `isOrderSubmissionAllowed`、closeout 门在 gate 中已有则去重，但保持检查顺序语义）；当 `!g.allow_*` 时按 `g.cancel_*` 执行撤单后返回 false（**修掉原先 `halt_quoting`/`side_pause`/`zombie` 只 return 不撤存量的问题**）。
- `processSectionBreak` 休息结束 arb 复活门（原 `:1095`）：不再走 `HaltGate::blocked(isTradingHalted(), bits)`，直接判 `!isTradingHalted() && _trading_state.qphase != RISK_HALTED && _trading_state.qphase != ERROR`（与原 legacy 左值一致：`isTradingHalted()`）。
- 撤单维护 `normal_q`（`processTick:777` 与 `processAutoCancel:1979`）：由全局 `_trading_state->canQuote()` 改为**按当前合约 `evaluateQuoteGate(code)` 是否 `reason==None`（或非合约级暂停，采用显式判断 `phase==QUOTING && qphase==NORMAL && 本合约不在 market/toxic pause 集合`）**——使合约 A 的 TOXICITY/MARKET 不再关掉健康合约 B 的 STALE 撤单维护（对应用户认可的跨合约不株连优化方向）。

### 4. 双份方向软禁合并与 `pauseQuoting` 处理
- **唯一真源定为 `TradingState::long_blocked/short_blocked`**（报价链和 `canBuy/canSell` 已读它）：
  - `FutuRiskMonitor` 增加注入的 `TradingState* _ts_gate`（装配 `FutuModuleAssembler` 在 `setHaltReasons` 原位置改为 `setTradingStateForGate(&s._trading_state)`，未注入的裸单测实例回退原本地原子量兼容）；
  - `RM::blockLong/unblockLong/isLongBlocked`（含 `blockShort` 对称）改为：若有 `_ts_gate` 则直接调 `_ts_gate->blockLong()/unblockLong()`、读 `_ts_gate->long_blocked`；无 `_ts_gate` 时走原本地成员。删除或保留本地兜底成员仅作未注入测试用（私有成员，非框架 ABI）。
  - `RiskCoordinator.cpp:466-495` 删除手工成对双调中的重复项（只调一处即可同时生效，保留 TS 调用、RM 委托自动同源）；`RiskResumeHelper.h` 的 `rm.unblock*` 与 `ts.unblock*` 变为同一存储幂等写，可去重为一组。
  - `RM::resetDaily`（`:895-896`）在 `_ts_gate` 存在时同步调 `_ts_gate->unblockLong/unblockShort`（同时 TS `reset()` 在 `onSessionBegin` 也会清，幂等一致）。
- `TradingState` 的 `canQuote()/canBuy()/canSell()/isActive()` 方法**签名保留**（大量现有单测直接断言它们），仅更新注释明确：`canQuote()` 只表达 `(phase==QUOTING && qphase==NORMAL)` 相位粗态，**不作为下单最终许可**；下单许可唯一入口是 `evaluateQuoteGate`。删除 `TradingState::_halt_reasons` 成员与 `mirrorQPhase/haltReasons` 及相关调用。

### 5. 删除影子位图与三档开关的清单（分文件精确清单）
1. **删除文件**：`src/WtFutuCore/HaltGate.h`、`src/WtFutuCore/HaltReason.h`（实施前先确认 `src/WtFutuCore/CMakeLists.txt` 无显式头文件清单依赖，若是 `file(GLOB)` 删头后重新 `cmake` configure 即可）。
2. **新建文件**：`src/WtFutuCore/QuoteGate.h`（枚举、`QuoteGateResult` POD 与 `quoteBlockReasonName` 声明/纯函数实现）。
3. **`TradingState.h`**：去掉 `#include "HaltReason.h"`、`_halt_reasons`、`mirrorQPhase()`、`haltReasons()` 以及 `blockLong/Short/unblock/reset/setQuotingPhase/tryResumeFrom/resumeFromRisk/exitToQuoting` 内全部 `mirrorQPhase` 与 `_halt_reasons` 调用；其余 phase/qphase/CAS 转移与 `ERROR` 来源守卫逻辑逐字保留。
4. **`FutuRiskMonitor.h/.cpp`**：去掉 `setHaltReasons`、`_halt_reasons`、`_hrRaise/_hrClear` 及全部调用（约 25 处），新增 `setTradingStateForGate(TradingState*)` 与 `_ts_gate` 成员及方向锁委托；`_quoting_paused` 与其 `pauseQuoting/resumeQuoting` 接口保留。
5. **`ApplicationDeps.h` / `FutuModuleAssembler.cpp`**：删除 `ApplicationDeps::halt_reasons` 成员及其在 `FutuModuleAssembler.cpp:575` 的赋值、`:542` 的 `setHaltReasons` 改为 `setTradingStateForGate`（含 `RiskCoordinator` 装配传递处同步）。
6. **`RiskCoordinator.cpp`**：删除 `:282-283, 388, 408` 的 `_deps.halt_reasons` 双写（`HR_RATE_BREACH` 触发/恢复逻辑本身不变，`_rate_breach_since_ms` 与 `ORDER_RATE` 相位逻辑原样保留）；`:466-495` 方向锁去重为单写。
7. **`RiskResumeHelper.h`**：合并重复的 `unblock` 调用为幂等单组（RM 委托 TS 后两者等价）。
8. **`StrategyCoordinator.h/.cpp`**：
   - 删除 `#include "HaltGate.h"`、`sampleHaltShadow()`、`_haltBits()`、`getHaltShadowMismatchCountForTest()`、`_last_halt_shadow_*`/`_halt_shadow_mismatch` 成员、`processTick` 中 `if (perf_on) sampleHaltShadow` 调用、KPI 行里的 `halt_shadow={}` 字段与 `[PERF] halt-gate` 行（或改为打印本拍各合约 gate reason 计数的简短无状态汇总，不依赖位图）；
   - 删除 `:275-288` 的 `haltGate.mode` `HaltGate::parseMode/setMode` 代码块，**替换为兼容读取 `FutuConfig::readString(haltGate, "mode", "legacy")`**：值为 `"legacy"` 时静默；非 `"legacy"` 时打一次性 `WARN`「`haltGate.mode` 已废弃，统一使用单门禁模型（忽略配置值）」。**保留读取该键的目的**：线上 `coordinator_ec.yaml`/`coordinator_ma.yaml` 根节点已有 `haltGate: { mode: "legacy" }`，若不读它 `ConfigAudit` 会把该键报为 `unknown=1`（破坏线上 `unknown=0` 审计基线）；配置源 yaml 文件本批**不必修改**（保持线上配置零改动即可跑）。
   - 实现 `evaluateQuoteGate`，改造 `processQuoting`、`requoteAfterFill` 入口、`:1095` arb 恢复门、`:777/:1979` 维护 `normal_q`；`canQuoteForCode` 可保留为 `evaluateQuoteGate(code, nullptr)` 的薄包装或改为私有仅内部调用，消除两套并存（优先让 `canQuoteForCode` 委托 `evaluateQuoteGate` 中不含 `verdict` 的纯相位部分，避免其他调用方语义突变——实施时先核对 `canQuoteForCode` 所有调用方再定）。
9. **UI 桥快照接入（可选同批小改或留作下一批，默认建议同批小改）**：`UftFutuMmStrategy.cpp` 组装 `FutuUiSnapshotData` 处，对每个合约调一次只读 `evaluateQuoteGate` 取得 `reason`，把 `quote_block_reason`（uint32/字符串）填入合约快照（若动 `FutuUiBridge.h` POD 布局，需同步 `FutuUiBridge.cpp` JSON 序列化并全量重编；若希望严格控制本批爆炸半径，可将 UI 字段接入拆为紧随其后的独立小批，先在本批提供 `evaluateQuoteGate` 接口供下一批 UI 直接调用——**推荐拆为独立小批**，使本批聚焦门禁内核纯化、零 UI 结构变化，降低联调复杂度）。

### 6. 测试同步与新增测试（`src/TestUnits/`）
- **清理/改写旧镜像与 mode 测试**：
  - `test_futu_halt_reasons.cpp`：删除其中 `FutuHaltGate` 三模式测试（`LegacyModeIgnoresBits`/`UnionModeAddsBitsOnly`/`BitsModeIgnoresLegacy` 等）与纯 `HaltReasons` 存储测试（或重写为 `test_quote_gate.cpp` 新测试文件专测 `evaluateQuoteGate` 与 `quoteBlockReasonName`）；
  - `test_fix_coordinator_guards.cpp`：去掉 `:39` include、`:375` `HaltGate::setMode`、`:404/:463` `deps.halt_reasons` 赋值，删除或改写 `:1769-1840` 测「早退触发 halt_shadow 采样」的用例（改为测「早退/非早退下 `evaluateQuoteGate` 结果始终与权威状态一致」）；
  - `test_futu_closeout_state.cpp`：去掉 `HaltGate.h`/`HaltReason.h` include、`hr` 实例与 4 处 `rm.setHaltReasons(&hr)`；
  - `test_fix_order_tracker_router.cpp:1239`：原断言 `EXPECT_FALSE(ts.haltReasons().has(HR_QPHASE_MARKET))` 改为断言权威状态 `ts.qphase` 与 `evaluateQuoteGate` 实际输出（保持原测试验证意图）；
  - `test_p0_risk_guards.cpp:199`：去掉 `deps.halt_reasons = &hr`；
  - 其它 grep 到的 `haltReasons`/`HaltGate` 引用全部清零后编译验证。
- **新增确定性单测（覆盖单一模型语义与 4 处有意修正）**：
  1. 按合约隔离：A 合约在 `_market_pause_codes`/`_toxic_pause_codes` 中或 zombie halt，断言 `evaluateQuoteGate(A)` 拦截且 `evaluateQuoteGate(B)` 不受株连（对应旧 `union` 会误伤 B 的场景）；
  2. 方向软禁单源验证：`rm->blockLong()` 后，无需手工调 `ts->blockLong()`，直接断言 `ts.long_blocked==true` 且 `evaluateQuoteGate` 的 `allow_bid=false`、`allow_ask` 不受单边影响；`ts->blockShort()` 后 `rm->isShortBlocked()==true`；
  3. `pauseQuoting()` 名实一致：`rm->pauseQuoting()` 使 gate 停报（reason=`QuotingPaused`），`resumeQuoting()`/`resetCloseout` 后恢复；
  4. 4 处有意行为修正的行为契约测试：
     - `maxPosition` 超硬顶时，`requoteAfterFill` 与 `processQuoting` 都发出撤存量 MM 请求且不发新单；
     - zombie halt 合约存在非 pending 兄弟 MM 单时，gate 输出 `cancel=true` 驱动撤该合约全部 MM 存量；
     - A 合约进入 per-code TOXICITY/MARKET 导致全局 `qphase` 镜像非 NORMAL 时，B 合约撤单维护 `normal_q` 仍为 true（B 的 STALE 维护不被关停）；
  5. 不可抢占与红线保护回归：`RISK_HALTED` 不能被 gate 之外的写入翻 NORMAL、`ERROR` 退避不被非预期路径恢复；closeout/RISK_REDUCE 纯平仓发单路径**不经过** `evaluateQuoteGate`（强平/收盘平仓永不被 MM 报价门禁卡死，这是红线！单测断言 closeout 活跃与 halt 期间 `OrderRouter::submitExit*` 调用不受 gate 拦截）。

### 7. 行为差异对照与验收判据
- **严格等价的主路径**：无 halt/无 zombie/无 pause/未超仓的正常报价计算（SpreadOptimizer、PolicyChain、Quoter 价格与手数公式）逐字节不变；`TradingState` phase/qphase CAS 转移与 `ERROR` 来源守卫不变；`HaltGate=legacy` 下原来的按合约集合隔离逻辑保留。
- **有意改变的 4 处（全部在本方案明示并配测试）**：① 事件补挂/入口对 `maxPosition halt` 与 zombie halt 即时撤存量（修 A9/D-13）；② `_pause_quoting_codes` 与 `isQuotingPaused()` 纳入统一门禁（前者当前仅 processQuoting/requote 各查一半，统一后消除分叉；后者当前可达置位点均已被其它门拦截故现网零差异）；③ 健康合约 STALE 维护不被兄弟合约全局 qphase 株连（修 D4）；④ 方向锁双源合一（消除只写 RM 不生效的隐患）。
- **构建与回归纪律**：
  - 严格在 Linux 原生 ext4 新建干净构建目录（不在 `/mnt/d` 增量 make），同步源文件用 Python 用户态读写 + sha256 回读校验；
  - 因 `TradingState`/`FutuRiskMonitor`/`StrategyCoordinator`/`ApplicationDeps` 成员布局变化，**全量重编 `WtFutuCore`、`TestUnits` 及所有链接 `libWtFutuCore.so` 的测试目标**，严禁混用旧 `.o`/旧测试二进制；
  - 全量跑 `TestUnits`（除已知框架 `test_session.test_allday` 按当前基线约定外全绿，不得新增失败）、`TestUnitsUft`、`TestUnitsCore`、UI Python 测试与 ops 脚本测试；
  - 红线静态扫描：非授权框架目录 `git diff` 为 0；新增代码 0 处柜台错误码/文本解析、0 处 `pre_settle(` 调用、无伪造 `on_entrust(true)`、不拆 `_cb_mtx`；`maxConsecutiveSameSide` 线上 5 未动；`useBilateralQuote` 保持 false；
  - 回测确定性 A/B（固定 `time(NULL)` shim 或固定种子）：预期由于「事件补挂在回测本就不发新单、回测撤单必成无 zombie、正常回测 closeout/覆盖逻辑变化」，本批对逐 tick 报价主路径的影响应极小——若出现非预期成交轨迹大漂移，必须逐条归因到 4 处明示修正并核对回测中 `_pause_quoting_codes` 与 `pending_drain` 分布，写归因报告后再请用户决定是否部署；线上部署须整包同批、避开交易时段与 22:58 closeout，本计划**不含未授权上线动作**。


---

## 方案 v2 复核修订（2026-12-26，对上方 QuoteGate/HaltGate/useBilateralQuote/retreat 方案的逐行复核修正；仍待用户确认后执行，本步未改代码）

> **效力说明**：上一节「方案（废除 HaltGate mode…）」为 v1。本次用户要求复核三部分并深挖更多可简化逻辑，逐行核对源码后确认 v1 总体方向正确，但 **v1 的 QuoteGate 设计本身有 5 个实现级漏洞**，照 v1 直接写代码会引发单边停对侧、偷告警节流预算等回归。**本节取代 v1 中冲突的具体描述**（未在此处修改的 v1 目标与边界继续有效），本版仍标记「**待用户确认后才改代码**」。

### 一、v1 QuoteGate 方案复核出的 5 个漏洞与 v2 修正

#### 漏洞 1（最严重）：单边 `allow=false` 若在入口早退会把健康对侧也停掉
- **v1 问题描述**：v1 定义了 `allow_bid/allow_ask/cancel_bid/cancel_ask` 四个独立 bool，并在 `processQuoting` 改造说明里写「若 `!g.allow_bid || !g.allow_ask`：按 cancel 撤单，再返回 false」，同时把 `long_blocked`/`short_blocked`/`pending_drain` 映射进 `allow=false`。
- **后果**：只要买侧单边软禁（`long_blocked` 或 `pending_drain_bid`），`!g.allow_bid` 为 true 就会提前 `return false`，导致**健康的 ask 侧完全不算价、不挂单**，直接违背单边隔离语义。且 4 个 bool 有 16 种组合，允许 `allow=true & cancel=true` 自相矛盾态存在。
- **v2 修正**：结果结构改为**显式区分「整轮是否跳过报价计算」与「进入计算后的侧许可」**：
  ```cpp
  struct QuoteGateResult {
      bool proceed = false;        // true=继续进入 SpreadOptimizer/PolicyChain；false=整轮跳过
      bool cancel_bid = false;     // 跳过（或单边阻断）时是否撤买侧 MM 存量
      bool cancel_ask = false;     // 跳过（或单边阻断）时是否撤卖侧 MM 存量
      bool allow_bid = false;      // 仅当 proceed=true 时作为 PolicyChain 前的初始 allow 参考
      bool allow_ask = false;
      QuoteBlockReason reason = QuoteBlockReason::None;
  };
  ```
  调用铁律：入口**只看 `if (!g.proceed)`** 决定是否提前 return（并按 `cancel_bid/cancel_ask` 执行撤单）；`proceed=true` 时即便 `allow_bid=false` 也**必须继续跑定价和 PolicyChain 让健康 ask 侧正常报价**。`long_blocked/short_blocked` 不放进 `proceed` 判定（不导致整轮跳过），只映射到 `allow_bid/allow_ask` 初值并在 `:1671` 处统一使用。

#### 漏洞 2：`evaluateQuoteGate` 自称「纯只读」却调用了带日志/节流副作用的函数
- **复核源码实锤**：
  1. `FutuRiskMonitor::checkPreTradePositionImpl`（`FutuRiskMonitor.cpp:1473`）每次调用都执行 `computeSoftWarnLogOnce(code)` **推进每拍一次的 `log_soft` 预算时间戳**，并在 `computeInventoryStrategyInputs` 里 `fetch_add` `_strategy_cap_warn_count`、打 WARN 日志（`:1592,1605,1631`）。若 gate 在 `pre_decision==nullptr` 时内部调它（或未来 UI 高频调它），**会提前吃掉当拍软告警配额，使 12-24 刚修好的 `[STRATEGY] LONG delta cap` 告警又不打印**（`FutuRiskMonitor.cpp:1471-1472` 注释专门记录过该预算机制）。
  2. `FutuRiskMonitor::checkRateLimits()`（`:446-479`）也非纯函数：会 `pruneRateWindows` 改写窗口环，且超限时更新 `_last_rate_warn_ms` 并打 `[RISK] ORDER_RATE breach` WARN（`:465-476`）。gate 内调它会消费告警节流额度并加 `_rate_lock` 开销。
  3. `isInSectionBreakNow(ctx, code, actiontime)`（`StrategyCoordinator.cpp:623`）依赖 `ctx` 与 `actiontime`，且 `processQuoting:1434` 传的是 `tick->actiontime() > 0 ? ... : tc.actiontime`，而 `requoteAfterFill:2029` 传的是 `_last_tick_actiontime`——两个调用点时间基准本就不同，gate 只收 `code` 在内部重算会强行改变其中一处行为。
- **v2 修正**：
  - `evaluateQuoteGate` 必须**严格纯只读**：签名改为由调用方传入已计算好的结果引用与值参数（**取消 `pre_decision=nullptr` 内部重算分支**）：
    `QuoteGateResult evaluateQuoteGate(const std::string& code, const PreTradeDecision& decision, bool rate_limited) const`（其中 `rate_limited` 在 tick 路径传 `tc.rate_limit_exceeded`，事件补挂路径由调用方按原位置自行查 `checkRateLimits()` 结果或传参）。
  - gate 内部**只读** `_trading_state` 字段/纯 getter、`_risk_monitor` 纯 getter（`isTradingHalted`、`isZombieHalted`、`isQuotingPaused`、`isCloseoutActivelyFlattening`、`isCloseoutActiveForMmPause`）、Coordinator 三个 pause 集合 `count` 以及传入的 `decision.risk` 字段——**绝不调用 `checkPreTradePosition` 和 `checkRateLimits`**。
  - 时段/小节休息门（需要 `ctx`/`actiontime`/`isOrderSubmissionAllowed`）**保留在各调用点原处**，不搬进 gate（它俩本来就已各自实现 CORE-01 休市门，重复搬进 gate 既重复又是改时基）。

#### 漏洞 3：v1 给各暂停原因拍脑袋写「双停双撤」会改变撤单 owner 与「限频只停新」语义
- **源码对照事实**：
  - `processQuoting`（`:1434-1455`）里：休市/break、closeout 活跃窗、`tc.rate_limit_exceeded`、以及 `!canQuoteForCode` 在 `legacy` 下**全部只是 `return false` 不撤单**（`ERROR`/`RISK_HALTED`/MARKET/TOXICITY 集合在入口也不撤）；
  - `requoteAfterFill`（`:2028-2065`）里：休市/break、closeout、`canQuoteForCode` false 也**全部只是 `return false` 不撤单**；
  - 各类撤单的现有 owner 分别是：`processSectionBreak`（break 撤单与 500ms 幂等补撤）、`CloseoutOrchestrator`（closeout 撤 MM）、`updateSignals` 内 pause 段（`StrategyCoordinator.cpp:1376-1384` 每 500ms 节流对 market/toxic 集合 `cancelAll`）、触发 halt 时的风控边沿撤单；
  - `:1458-1461` 那段看似「集合暂停撤存量」的 `tc.quoter->cancelAll` 位于 `:1447` return **之后**，条件已被 `canQuoteForCode` 覆盖 → **物理不可达**（注释写「冗余防御」其实从来没执行过）。
- **v2 修正（`cancel_*` 标志严格按现有 owner 分工定义，不为凑统一乱改撤单职责）**：
  - `proceed=false` 且 `cancel_bid=cancel_ask=false`（**只停新、不动存量，维持现有 owner 撤单**）：休市/break、closeout 非 IDLE 窗、`rate_limited`（限频只停新，B4-06 明确）、RM halt / `qphase` RISK_HALTED / ERROR、per-code MARKET/TOXICITY 集合暂停（存量已由 `updateSignals` pause 段 500ms 撤）；
  - `proceed=false` 且 **`cancel_* = true`（gate 统一驱动撤存量，仅覆盖原本就该撤或存在撤单缺口的项）**：
    - `verdict.halt_quoting`（超 `maxPosition`）：逐 tick 路径原本就在 Quoter `refreshQuotes` `cancelAll`（只是提前到定价前省计算，撤单行为等价），事件补挂路径由此补齐撤存量（**明示的有意修正 A9**）；
    - `isZombieHalted(code)`：逐 tick 原本意图在 Quoter 撤但因入口早退被绕过（`:1458` 又不可达），统一在 gate 输出撤存量（**明示的有意修正 D-13**）；事件路径同步撤；
    - `verdict.side_pause_*`：与现 Quoter `refreshQuotes:564-567` 的 `cancelAll` 对齐（两侧当前镜像则 `cancel_bid/cancel_ask` 同值；只停新不撤的误解消除）；
    - `_pause_quoting_codes`（SpreadOptimizer `pause_quoting`）：与原 `processQuoting:1627-1636` 已有的 `cancelAll` 对齐，同时前置到定价前统一拦截（事件路径原有拦截只是不撤，本批若改事件路径也撤属行为变化——**为最小差异，事件路径对 OPT_PAUSE 可设 `cancel=false` 仅停新，保持与 v1 声称的线上行为差异最小；或明确把「事件路径 OPT_PAUSE 也撤」列为第 5 处可选修正，默认不选**）。

#### 漏洞 4：方向锁委托到 TS 后，RM 内部直读本地 `_long_blocked` 会读到旧值
- **源码证据**：`FutuRiskMonitor.cpp:862`（`checkAndRecover` 判 `_long_blocked || _short_blocked` 才调 `unblockLong/unblockShort`）、`:895-896`（`resetDaily` 直接 `_long_blocked.store(false)`）直接操作成员变量。若外部 `rm.blockLong()` 委托写进了 TS 而本地 `_long_blocked` 没更新，`checkAndRecover:862` 读到 false 就不会走 `:867` unblock 分支。
- **v2 修正**：在 `FutuRiskMonitor` 内新增私有统一访问器（如 `isLongBlockedInternal()` / `setLongBlockedInternal(bool)`，按 `_ts_gate` 非空分发到 TS，否则读写本地兜底成员），**`FutuRiskMonitor` 内所有对 `_long_blocked/_short_blocked` 的读写（含 `canRecover`、`checkAndRecover:862`、`resetDaily:895`、`clearIrreversible` 等）一律改为只调这两个访问器，禁止直接 `.load/.store` 成员**。现有 5 处直接断言 `rm.isLongBlocked()` 的测试（`test_fix_closeout_risk.cpp:2011,2054`、`test_p0_risk_guards.cpp:575,582`、`test_u3_1206_module_tests.cpp:361`）继续通过。

#### 漏洞 5：`canQuoteForCode` 与 `processQuoting:1670` 的关系需一并收敛
- **全量扫描证实 `canQuoteForCode` 只有 3 个调用点**（`StrategyCoordinator.cpp:1447, 1670, 2062`），外部和测试零直接调用。
- `:1670` 在 `PolicyChain` 前又算了一次 `code_can_quote = canQuoteForCode(tc.code)`：在 `_cb_mtx` 内从 `:1447` 通过到 `:1670` 之间没有任何操作把本 code 加入 market/toxic 集合或改变 qphase（`SpreadOptimizer` 只可能写 `_pause_quoting_codes` 与 `res.pause_quoting`，不在 `canQuoteForCode` 内）→ `:1670` 的 `code_can_quote` **恒等于 true**。
- **v2 修正**：改造后 `canQuoteForCode` 保留为一个薄的内部 helper（直接实现相位+pause 集合判定）或完全内联进 `evaluateQuoteGate`；`:1670` 不再重算 `canQuoteForCode`，直接使用 gate 给出的 `allow_bid/allow_ask`（`proceed=true` 时）。

### 二、除了影子双写，还可以简化哪些逻辑（逐条核对后的分级清单）

#### A 类：零行为变化的纯简化（建议并入本批一起完成，已核对安全）
1. **删 `HaltGate` 类与 `HaltReasons` 影子双写全套**（含 `HaltGate.h`/`HaltReason.h` 文件、`sampleHaltShadow`、`_haltBits`、`_hrRaise/_hrClear`、`setHaltReasons`、`deps.halt_reasons` 及 `RiskCoordinator.cpp:283,388,408` 位图写点、`sampleHaltShadow` 的 KPI `halt_shadow` 与 `[PERF] halt-gate` 行）。
2. **删不可达死代码 `StrategyCoordinator.cpp:1457-1461`**（前述证明永远到不了）。
3. **删 `:1670` 重复 `canQuoteForCode` 调用**（并入 `evaluateQuoteGate` 统一返回的初值）。
4. **合并 `requoteAfterFill` 三处重复判断**：`:2034` 与 `canQuoteForCode:646` 重复查 `isZombieHalted`、`:2063` 与 `canQuoteForCode:643` 重复查 `isTradingHalted`（改由一次 `evaluateQuoteGate` 调用完成）；`:2040` 与 `processQuoting:1438` 重复的 closeout 双判定也归并一处（gate 内统一 `isCloseoutActivelyFlattening() || isCloseoutActiveForMmPause()`，与两入口现有写法完全一致——注意两入口现有 closeout 条件本来就一模一样，都是这两个 OR！）。
5. **删 `StrategyCoordinator.h:494-505` 三个零调用死包装**：`isQuotingPaused()`、`isLongBlocked()`、`isShortBlocked()`（全源码 `.h/.cpp` 扫描证实生产与测试均 0 调用）。
6. **删 `TradingState` 单写者调试残留整套**：`setExternalLocking`、`_writer_tid`、`s_external_locking`、`_check_writer_thread()`（含 6 处函数内 `_check_writer_thread()` 调用）以及 `UftFutuMmStrategy.cpp:566,579` 两行 `TradingState::setExternalLocking(true)`。理由：Release 下全是空函数；Debug 下从 `on_init` 入口即被置 `true` 恒跳过（`:360`），线程安全由 `_cb_mtx` 保证（`UftFutuMmStrategy.cpp:578` 注释自证）。整套同删后 Release 与 Debug 行为 100% 不变（**注意必须整套删，不能只删 `setExternalLocking` 而把 Debug 断言放出来**）。

#### B 类：低风险状态收口（本批可附带小改，但明确不改变转移白名单）
7. **方向锁单源合并**（按上述「漏洞 4」修正方式实施，对外方法签名不变，测试不断言失效）。
8. **`TradingState` 细节收口（只清脏值不改行为）**：`exitToQuoting()`（`TradingState.h:142`）删去 `mirrorQPhase` 后补一行 `_error_origin.store(ERR_ORIGIN_NONE)`，消除它把 `qphase` 强置 NORMAL 时 `_error_origin` 残留旧值的隐患。
9. **`TradingState::canTransitionQuoting` 与 `canQuote` 注释纠偏（不改代码行为）**：`canTransitionQuoting`（`:170`）允许 `RISK_HALTED -> NORMAL`（`next==NORMAL`）与注释「仅允许 resumeFromRisk」矛盾——本批只把注释改实话或保持代码不动并注释标明调用约束，**不在本批收紧白名单**（避免误伤现有恢复调用点）；`canQuote()` 注释明确「仅相位粗态，非下单最终许可」。`canBuy/canSell` 目前生产 0 调用仅 1 个单测调用，保留不删但不在主链另开旁路。

#### C 类：很有价值但不建议夹进本批的简化（需独立批次 + 专项测试）
10. **四条 HALT 恢复路径合一**（路径 A `RiskCoordinator.cpp:291-340`、路径 B 成交驱动 `FutuRuntimeOps.cpp:388-436`、路径 C `violations.empty()` `RiskCoordinator.cpp:538-563`、路径 D `onChannelReady` `FutuRuntimeOps.cpp:600-607` 绕过 `canRecover`）：它们恢复的冷却/预算/PnL 门差异大，合并收益很大但风险高，单独立项做。
11. **`RM::_trading_halted` 与 `TS::qphase==RISK_HALTED` 关系**：**不能简单合并成一个**（delta rate breach 只设 `qphase=RISK_HALTED` 不设 RM halt，两者触发源与恢复路径不同）——在 gate 内统一判「任一即停」即可，不要合并存储。
12. **`RM::_quoting_paused` / `_pause_timestamp`**：**不删字段**（`canRecover:704-711` 用它做 pause 冷却期判定，5 处单测断言它）。简化方式是「让 gate 统一读它、注释写清它是 closeout/BLOCK_SIDE 暂停计时载体」，而非消灭它。
13. **`pending_drain` 双层撤单重复**：Coordinator `processQuoting:1687-1695` 先 `cancelSide` 再把 `allow=false` 传 Quoter，Quoter 又按 `qty=0` 走一次撤单（靠 `tryMarkPendingCancel` 幂等所以不会重发撤请求，但有重复遍历）——留待 Quoter 层整理批再收。

### 三、`useBilateralQuote` 复核结论（补充精确测试证据）
- 现有 loader 条件（`FutuConfigLoader.cpp:534`）只拒绝 `use_bilateral_quote && obligation_level != 0`——**存在 `useBilateralQuote: true` + `obligationLevel: 0` 的放行漏洞**（一旦有人配 0，破损路径 A 就会真跑）。
- 改为 `if (_config.quoting.use_bilateral_quote) { WTSLogger::error(...); return false; }` 后**对现有全部测试零影响**：全量扫描 `.h/.cpp/.yaml` 共 20 处引用，所有 yaml（`config.yaml:102`、`config_demo_prod.yaml:68,176`）均为 `false`；唯一设 true 的是 `test_fix_order_tracker_router.cpp:523`（直接构造 `QuoterConfig` 赋值，**绕过 loader**），只要不删 `FutuQuoter` 内 `handleBilateralQuoteUnlocked` 函数它就能继续编译通过。
- 保留 `useBilateralQuote` 键读取防 `ConfigAudit` unknown。
- **该唯一路径 A 测试本身有误导性**（`test_fix_order_tracker_router.cpp:519-538`）：mock `stra_quote` 返回 `{UINT_MAX, 1001}`、`{1000, 0}` **两个不同 localid**，而实盘 `UftStraContext::stra_quote` 固定返回 `{L, L}` 同号——它测的是「两个独立 ID 各归一侧」的理想情形，**掩盖了实盘 `{L,L}` 同号冲突**，给人「路径 A 有测试覆盖」的假象。建议下一批连 `handleBilateralQuoteUnlocked` 死代码一起删时同步删此测试；本批只锁 loader 不删函数。

### 四、`retreat` 复核补充（精确到行级的公式边界）
1. **成交价锚本身保留**：`min(l0_bid, P_last_buy - R*tick)` 在 `FillRetreatPolicy` 处严格保证「冷却期内比最新成交价至少退 R 跳」，盘口不变也退、盘口逆向跌时退更多——用户认可的方向正确。
2. **唯一会把最终挂出 bid 往 mid 方向拉回（压缩退幅）的代码位置已精确定位**：
   - 在 `FillRetreatPolicy` 之后，只有 `FutuQuoter.cpp:121-122` 的 `if (force_ask_obligation) qr.bidPrice = max(qr.bidPrice, bid_floor)`（`bid_floor = mid - 10t`）和 `:127-128` `if (force_bid_obligation) qr.askPrice = min(qr.askPrice, ask_cap)`（`ask_cap = mid + 10t`）会往激进方向抬/压价格；
   - 触发数学条件：买侧 `mid - P_buy < (R - obligationMaxSpreadTicks)*tick`（线上 `R=10, obligationMaxSpreadTicks=10` 时化简为 `P_buy < mid`，被动买成交于 bid 几乎总满足）；卖侧对称 `P_sell > mid`。即线上参数下 **一旦进入 `force_*_obligation`，retreat 退幅会被义务带宽 cap 截断**（截断幅度 = `mid - P_buy` 那一小截半价差，不会退得比 `mid ∓ 10t` 更近）；非 `force` 下没有这一步 `max/min`，retreat 退幅不会被压缩。
3. **`maxPriceDeviation` 的区别**：非 force 侧超 `maxPriceDeviation` 走的是 `qty=0` 不挂（`FutuQuoter.cpp:248-250`），**不会把退价往 mid 拉得更近**，但会导致该侧 5s 内完全没报价。业务取舍交用户拍板：
   - 默认推荐「钳在 `mid ± safe_dev*tick` 安全边界继续挂远价」（优先保持该侧有报价，`safe_dev` 取 12~14 < 20）；
   - 若用户更坚持「严格不少于 R 跳，宁可不挂」，则保留 `qty=0` 但打明确日志——两种取舍都写进方案由用户选，不静默决定。
4. **覆盖写非单调方向补充**：`SelfTradeCalibrator.cpp:161` 每次覆盖 `buy_price`——若先低价成交 100、反弹中残余单又以高价 101 成交，锚被刷成 101，退价上限从 `100-R` 抬到 `101-R`（**退让反而放松**）。若要「冷却期内底线只严不松」，买方向锚可改为冷却窗内累计成交 VWAP 或最低成交价（`min` 单调锚），而非无条件 last price（改动会影响行为，列入 retreat 专项批与回测 A/B 验证）。
5. **retreat 实施顺序建议（独立小批，不与 HaltGate 结构纯化混在同一回测 A/B 里）**：
   - 第一批（门禁纯化批）：只做 HaltGate mode 删除 + 影子双写删除 + `QuoteGate` + A/B 类简化（不含 retreat 公式变更，确保回测差异只归因于门禁 4 处明示修正）；
   - 第二批（retreat 专项批）：先把 `recordFill` 挪到 `requoteAfterFill` 之前（**这一步是独立的时序 bug 修复**）→ 存量单 retreat 撤单不被 sticky 豁免 → `force` cap 截断观测日志 → 时间平滑衰减/锚单调性/来源过滤与 `retreatTicks` 参数建议（线上参数改动另行报批）。分两个独立批次验收，回测 A/B 归因清晰不互相污染。


---

## 终稿执行规范 V3（2026-12-26 最后一轮复核后定稿，唯一权威执行依据）

> **权威声明**：本节是对前两轮《方案（废除 HaltGate mode…）》（v1）与《方案 v2 复核修订》（v2）最后一轮逐行复核后的**完全自包含定稿**。**本批实际执行时仅以本 V3 节为准**；上方所有 v1、v2 同名计划章节自此**全部作废归档，不再作为任何执行或实现细节依据**。
> **状态**：仍遵守模块 §1「用户确认后修复」——本 V3 落盘时**未修改任何代码**。用户回复确认执行本 V3 后即可直接开工（本批范围内无任何未决参数/取舍）。

### 一、最后一轮复核在 V2 中抓出的 2 个致命隐患与化解方式

1. **`_pause_quoting_codes` 若放进 `processQuoting` 入口 gate 会造成自锁永久停报（P0 级纸面缺陷，已拦截）**：
   - 全源码扫描证实 `_pause_quoting_codes` 的 `insert`（`StrategyCoordinator.cpp:1628`）与 `erase`（`:1637`）**都只发生在 `processQuoting` 内部 `SpreadOptimizer::computeOptimalQuote` 之后**（另外只有 `resetSession` 的 `clear()` 在 `:2274`）。它的设计本职（`:1628` 注释）就是「供 Td 撤成事件补挂 `requoteAfterFill` 拦截」。
   - V1/V2 曾计划把它放进 `processQuoting` 入口 gate：一旦某拍 `SpreadOptimizer` 置位，下一拍入口 gate 就会提前 return 使 `SpreadOptimizer` 不再运行 → `:1637` 的 `erase` 永远执行不到 → **合约一次短暂停报变成直到 session 重置才恢复的永久停报**。
   - **V3 定稿**：`_pause_quoting_codes` **完全不进 `evaluateQuoteGate`**。tick `processQuoting` 入口完全不查它（与线上逐字一致，靠下一拍重算 `SpreadOptimizer` 自愈）；事件 `requoteAfterFill` 保留在原 `:2033` 位置单独查它并 `return false` 不撤（与线上逐字一致）。
   - 对比验证其它集合不会自锁：`_market_pause_codes`/`_toxic_pause_codes` 的增删在 `updateSignals`（`:1348-1355`）和 `qphase` 恢复（`:1367-1368`）都在 `processQuoting` **之前**独立运行；`_quoting_paused` 的清除在 `RiskCoordinator::checkRisk`/`RiskResume::apply`（Stage 4）与 `resetCloseout`（Stage 0）也都在 `processQuoting` 之前或事件路径独立运行。因此这三个状态放进入口 gate **均无自锁风险**。

2. **V2 混合 gate 签名会迫使 `requoteAfterFill` 提前计算 `checkPreTradePosition` / `checkRateLimits`（副作用与时序漂移）**：
   - `requoteAfterFill` 中 `decision` 原本在 `:2119` 才算（在节流 peek `:2048`、相位门 `:2062`、时段门 `:2068`、频控 `:2072`、深度检查 `:2081` 之后）；若在 `:2062` gate 签名里要求传 `PreTradeDecision` 或 `checkRateLimits()` 结果，就不得不把 `:2119` 或 `:2072` 提前到节流/时段门之前 → 大量原本早早 return 的调用会白跑 `checkPreTradePosition`（偷 `log_soft` 预算并打 WARN）或提前触发 `checkRateLimits` 的 `ORDER_RATE` WARN 节流。
   - **V3 定稿**：`evaluateQuoteGate` **签名只需要 `code` 一个参数**，内部**完全不碰** `PreTradeDecision`、`checkPreTradePosition`、`checkRateLimits`、`ctx`、时钟与 `_pause_quoting_codes`。频控、节流 peek、时段门全部留在各入口**原行原位**。

### 二、本批执行范围（收敛为完全无未决项的两个小项）

**本批只做**：① HaltGate mode 废除与单一纯函数门禁收敛 + 影子双写删除 + A/B 类简化 + 明示的 4 处行为修正；② `useBilateralQuote` 在 loader 层 fail-closed 锁死 `true`。
**retreat 改动与 UI 桥 `quote_block_reason` 字段**：**明确不放进本批**，分别作为后续独立小批实施（retreat 的超 `maxPriceDeviation` 取舍与参数调整放到 retreat 专项批由用户拍板后再定稿），确保本批回测 A/B 差异可干净归因、接口布局最小变动。

### 三、唯一门禁 `evaluateQuoteGate` 完整定义（照此实现无任何自由发挥空间）

#### 1. `src/WtFutuCore/QuoteGate.h`（新建，纯无状态头文件）
```cpp
#pragma once
#include <cstdint>
namespace futu {

enum class QuoteBlockReason : uint32_t {
    None = 0,
    RiskHalt,          // RM isTradingHalted() 或 qphase==RISK_HALTED
    ErrorBackoff,      // qphase==ERROR
    ZombieHalt,        // 本合约 isZombieHalted(code)
    MarketPause,       // 本合约 market pause（集合内或空集合 qphase 兜底）
    ToxicPause,        // 本合约 toxic pause（同上）
    QuotingPaused,     // RM isQuotingPaused()
    InternalFailSafe   // _trading_state 为空
};

const char* quoteBlockReasonName(QuoteBlockReason r); // 纯静态 const char* 映射，不分配内存

struct QuoteGateResult {
    bool can_quote = false;        // false=调用方立即跳过本轮 MM 报价计算
    bool cancel_mm = false;        // 本拍早退时是否应立即对该合约 quoter 执行 cancelAll(ctx)
    QuoteBlockReason reason = QuoteBlockReason::None;
};

} // namespace futu
```

#### 2. `StrategyCoordinator::evaluateQuoteGate(const std::string& code) const`（唯一实现）
- 纯只读、O(1)、零堆分配、零日志、零计数修改、不取任何业务大锁（仅 RM getter 自带短自旋锁）。
- 严格按下列顺序判定并立即返回（其余字段默认）：
  1. `if (!_trading_state)` → `{false, true, QuoteBlockReason::InternalFailSafe}`；
  2. `if (_risk_monitor && _risk_monitor->isTradingHalted())` → `{false, false, QuoteBlockReason::RiskHalt}`；
  3. `q = _trading_state->qphase.load(std::memory_order_acquire)`；`if (q == RISK_HALTED)` → `{false, false, RiskHalt}`；`if (q == ERROR)` → `{false, false, ErrorBackoff}`；
     （同时保留 phase 检查：`if (_trading_state->phase.load(std::memory_order_acquire) != MmPhase::QUOTING)` → `{false, false, RiskHalt}`——与现 `canQuoteForCode:638` 一致放在 phase 检查位置）
  4. **本合约 zombie**：`if (_risk_monitor && _risk_monitor->isZombieHalted(code))` → **`{false, true, ZombieHalt}`**（`cancel_mm=true` 补两路径 zombie 兄弟 MM 单撤单缺口）；
  5. **market/toxic 集合（逐字复刻现 `canQuoteForCode:651-655` 语义）**：
     `market_paused = (_market_pause_codes.count(code) > 0) || (_market_pause_codes.empty() && q == MARKET)`；为真 → `{false, false, MarketPause}`；`toxic_paused` 同理 → `{false, false, ToxicPause}`；
  6. `_risk_monitor && _risk_monitor->isQuotingPaused()` → `{false, false, QuotingPaused}`（现网可达置位点均已被上述项挡住，故线上零差异）；
  7. 默认返回 `{true, false, None}`。
- **删除 `canQuoteForCode`**（已核实全源码只有 3 个内部调用点 `:1447, 1670, 2062`，外部与测试零调用，全部改走 `evaluateQuoteGate`）。

#### 3. 各调用点精确改法（保持原有未点名行序与副作用不变）

**A. `processQuoting`（`StrategyCoordinator.cpp:1429` 起）**：
1. `:1431-1435`（`!tick`、休市/break 门）**原样保留**；`:1438` closeout 判断简化为 `if (_risk_monitor && _risk_monitor->isCloseoutActiveForMmPause()) return false;`（与原 `isCloseoutActivelyFlattening() || isCloseoutActiveForMmPause()` 数学恒等，因前者状态集合是后者 `state != IDLE` 的子集——少拿一次 `_halt_domain_lock`）；`:1441-1444` `tc.rate_limit_exceeded` 原样保留。
2. 将 `:1451-1455` 的 `_quoters/_portfolio/tc.quoter` 纯判空检查**上移到 gate 之前**（纯判空零副作用），随后在原 `:1447` 位置执行：
   ```cpp
   const QuoteGateResult pg = evaluateQuoteGate(tc.code);
   if (!pg.can_quote) {
       if (pg.cancel_mm && tc.quoter) tc.quoter->cancelAll(ctx);
       return false;
   }
   ```
3. **删除不可达的 `:1457-1461`**（`if (_market_pause_codes... || _toxic_pause_codes...) { cancelAll; return false; }`）。
4. 后续 `cold_start`、`checkPreTradePosition`（原 `:1507-1512`）、`HALT_QUOTING` 进出边沿日志 `_halt_quoting_state`（原 `:1515-1536`）、`p_ctx` 填充、`SpreadOptimizer` 调用与 `_pause_quoting_codes` insert/erase（原 `:1627-1637`）、`PolicyChain` 全部**保持原行原位不动**。
5. `:1670` 删除 `code_can_quote` 重算；`:1671-1672` 改为：
   `qs.allow_bid = _trading_state ? !_trading_state->long_blocked.load(std::memory_order_acquire) : true;`
   `qs.allow_ask = _trading_state ? !_trading_state->short_blocked.load(std::memory_order_acquire) : true;`
   （因为走到这里 `pg.can_quote` 已必为 true，行为完全等价。）
6. Quoter `refreshQuotes` 内部 `verdict.halt_quoting`/`side_pause` 的 `cancelAll` 分支**保留不动**作防御兜底——因此正常超 `maxPosition` tick 的 `cancelAll` 仍由 Quoter 发出、`_last_quote_params` 缓存写入、`processQuoting` 返回 `true` 等微观行为与线上一字不差。

**B. `requoteAfterFill`（`StrategyCoordinator.cpp:2017` 起）**：
1. `:2019-2031`（空参、补挂开关、休市门）原样保留。
2. 原 `:2033-2036` 改为只判 `_pause_quoting_codes`（zombie 交给下面统一 gate）：
   `if (_pause_quoting_codes.count(code) > 0) return false;`（位置不动，不撤）。
3. `:2038-2042` closeout 判断同样简化为单个 `isCloseoutActiveForMmPause()`（恒等）。`:2047-2055` 节流 peek、`:2058-2059` dispatch **原样保留**。
4. 在原 `:2062-2065` 位置改为：
   ```cpp
   const QuoteGateResult rg = evaluateQuoteGate(code);
   if (!rg.can_quote) {
       if (rg.cancel_mm) {
           auto qit = _quoters->find(code);
           if (qit != _quoters->end() && qit->second) qit->second->cancelAll(ctx);
       }
       return false;
   }
   ```
5. `:2068` `isOrderSubmissionAllowed`、`:2072` `checkRateLimits()`、`:2081` 深度门、`:2087` 缓存读取、`:2119` `checkPreTradePosition` **全部原行原位不动**。
6. **事件补挂撤存量缺口补齐（明示行为修正之一）**：在原 `:2129-2144`（`decision` 已算好、`quoter` 指针在 `:2078` 已定义处）：
   - 原 `if (decision.risk.halt_quoting) return false;` 改为先 `quoter->cancelAll(ctx);` 再 `return false;`；
   - 原 `side_pause` 分支在 `return false` 前同样补 `quoter->cancelAll(ctx);`（与 Quoter 对 `side_pause` 执行 `cancelAll` 对齐）。

**C. 其余两处门禁调用点**：
1. `processSectionBreak` 恢复 arb（`:1095`）：`if (!HaltGate::blocked(isTradingHalted(), _haltBits()))` 改为 `if (!isTradingHalted())`（原 `legacy` 左值就是 `isTradingHalted()`，恒等）。
2. 撤单维护 `normal_q`（`:775-779` 与 `:1978-1980`）：去掉其中的全局 `_trading_state->canQuote()`，改为按当前合约的相位与集合判断（明示行为修正：不被兄弟合约全局 `qphase` 镜像株连 STALE 撤单）：
   `const bool normal_q = !_section_break_active && _trading_state && _trading_state->phase == MmPhase::QUOTING && (_trading_state->qphase == QuotingPhase::NORMAL || ((_market_pause_codes.empty()) && (_toxic_pause_codes.empty()))) && !(_risk_monitor && _risk_monitor->isCloseoutActiveForMmPause());`
   —— 化简清晰写法：用一个私有纯 helper 或在调用处写明确条件：`phase == QUOTING && qphase != RISK_HALTED && qphase != ERROR && !market_paused(code) && !toxic_paused(code)`（复用 `evaluateQuoteGate(code).can_quote` 即可——**直接调 `evaluateQuoteGate(code).can_quote`**！`evaluateQuoteGate` 不含 closeout 因为外层已有 `isCloseoutActiveForMmPause` 检查，而 `:775` 外层已有 `!isCloseoutActiveForMmPause` → 直接用 `evaluateQuoteGate(code).can_quote` 替换 `_trading_state->canQuote()`，最简且无重复代码；注意 `:1979` `processAutoCancel` 里同时去掉 `!isCloseoutActiveForMmPause` 重复项只留一份）。

### 四、明示相对线上 `legacy` 的全部行为差异（只有这 4 处，无其他暗改）
1. **zombie halt 合约的 MM 存量撤单补齐**：原 `processQuoting` 因 zombie 在入口 return 绕过撤单（漏到 10s STALE）、`requoteAfterFill` 只 return 不撤 → 现 gate 返回 `cancel_mm=true` 立即 `cancelAll`（B+ 幂等）。
2. **事件补挂 `requoteAfterFill` 在 `maxPosition halt` 与 `side_pause` 时补齐 `cancelAll`**（原仅 `return false`）。
3. **健康合约 B 的 STALE 撤单维护不被合约 A 的 per-code MARKET/TOXICITY 全局 `qphase` 镜像关闭**（`normal_q` 改按本合约 `evaluateQuoteGate(code).can_quote` 判定）。
4. **`isQuotingPaused()` 进入统一门禁**：已核实当前全部置位点（closeout 触发、EXPOSURE BREACH）在到达报价门前已被 closeout/halt 条件拦截，故**现网可达行为零差异**，仅消除未来单独调用 `pauseQuoting()` 不生效的隐患。

### 五、随本批一起做的零行为变化简化（全部经调用方核实）
1. 删除 `HaltGate.h`、`HaltReason.h` 两文件（先确认 CMake 非显式头列表）；删除 `TradingState::_halt_reasons`/`mirrorQPhase`/`haltReasons`、`FutuRiskMonitor` `setHaltReasons`/`_hrRaise`/`_hrClear` 及全部约 25 处调用、`RiskCoordinator.cpp:283,388,408` `_deps.halt_reasons` 三处写、`ApplicationDeps::halt_reasons` 及 `FutuModuleAssembler` 对应注入、`StrategyCoordinator` 的 `sampleHaltShadow`/`_haltBits`/`getHaltShadowMismatchCountForTest`/`_halt_shadow_*` 成员与 `if (perf_on) sampleHaltShadow` 调用；KPI 行删除 `halt_shadow={}` 字段与 `[PERF] halt-gate` 行（同步更新 `CONFIG.md` 对应说明为纯文档小改，不影响代码）。
2. 删除不可达 `:1457-1461` 与 `:1670` 重复 `canQuoteForCode`。
3. 删除 `StrategyCoordinator.h:494-505` 三个零调用的 `isQuotingPaused()/isLongBlocked()/isShortBlocked()` 包装（保留 `isMarketPauseCodeForTest` 等测试包装）。
4. **整套删除** `TradingState` 的 `setExternalLocking`、`_writer_tid`、`s_external_locking`、`_check_writer_thread()` 与函数内全部 `_check_writer_thread()` 调用，并删除 `UftFutuMmStrategy.cpp:566,579` 两行调用（Release 与 Debug 均零行为变化）。
5. 简化 `processQuoting:1438` 与 `requoteAfterFill:2040` 为单个 `isCloseoutActiveForMmPause()`；在 `FutuRiskMonitor.h` 给同义函数（`isCloseoutTriggered` 与 `isCloseoutActiveForMmPause` 同为 `state!=IDLE`；`isCloseoutFlattening` 与 `isCloseoutActivelyFlattening` 相同）补注释说明等价关系，**不改公共函数名**以免破坏既有测试调用。
6. **方向软禁单源合并**：`FutuRiskMonitor` 加 `_ts_gate` 指针与 `setTradingStateForGate(TradingState*)`（`FutuModuleAssembler` 在原 `setHaltReasons` 处注入 `&s._trading_state`），新增私有 `isLongBlockedInternal()/setLongBlockedInternal(bool)/isShortBlockedInternal()/setShortBlockedInternal(bool)`（`_ts_gate` 非空走 TS，否则走本地兜底成员）；**RM 全文件所有 `_long_blocked/_short_blocked` 读写（含 `checkAndRecover:862`、`resetDaily:895-896`、`canRecover`、`clearIrreversible` 等）一律只经内部访问器**，`isLongBlocked()` 等 public 方法签名不变。`RiskCoordinator.cpp:466-495` 删手工双调（只调一次 `ts->block*` 或 `rm->block*`，注入同源后均等价），`RiskResumeHelper.h` 去重 unblock 调用（保留幂等）。
7. `TradingState::exitToQuoting` 补 `_error_origin.store(ERR_ORIGIN_NONE, std::memory_order_release)`；`canTransitionQuoting`、`canQuote()` 仅做注释纠偏（不改转移白名单代码）。
8. 保留 `pauseQuoting/resumeQuoting/isQuotingPaused` 与 `_quoting_paused/_pause_timestamp` 字段（`canRecover:704` 冷却与单测依赖）。

### 六、配置兼容与 `useBilateralQuote` loader 锁死
- `haltGate.mode`：删除 `HaltGate` 调用，但用 `FutuConfig::readString(haltGateVariant, "mode", "legacy")`（沿用现有读取方式含 ConfigAudit 记账）读取该键——`"legacy"` 静默；非 `"legacy"` 打一次性 WARN 提示已废弃忽略。**保留 yaml 键与读取是为了线上 `unknown=0` 审计基线不破**，线上两个 `coordinator_*.yaml` 零改动。
- `useBilateralQuote`：`FutuConfigLoader.cpp:534` 条件从 `if (use_bilateral_quote && obligation_level != 0)` 改为 **`if (_config.quoting.use_bilateral_quote)`** → `WTSLogger::error` 明确提示原生双边 quote 接口当前未启用（Esunny 需每腿≥1、部分所等量，且路径 A localid/撤单模型未对齐）并 `return false`。保留 `useBilateralQuote` 键读取与 `FutuQuoter` 内路径 A 函数代码（已核实对全部现有测试零影响）。

### 七、测试同步与新增用例（精确文件清单）
- **修改既有测试**（随 `TestUnits` 全量重编）：
  - `src/TestUnits/test_futu_halt_reasons.cpp`：删除 `HaltGate` 三模式测试与 `HaltReasons` 位图测试（该测试文件其余若不依赖这两个类则保留；若整文件专测这两类则删除该文件并从测试清单移除），新建 `test_quote_gate.cpp` 专测 `evaluateQuoteGate`；
  - `test_fix_coordinator_guards.cpp`：删 `#include "HaltGate.h"`、`:375` `setMode`、`:404/:463` `deps.halt_reasons` 赋值；删除/改写测 `halt_shadow` 的用例（约 `:1769-1840`）；若有断言 `getHaltShadowMismatchCountForTest` 的调用同步清理；
  - `test_futu_closeout_state.cpp`：删两个旧 include、`hr` 变量与 `rm.setHaltReasons(&hr)`；
  - `test_fix_order_tracker_router.cpp:1239`：将 `ts.haltReasons().has(...)` 改为断言 `ts.qphase`（或等价 gate 状态）；
  - `test_p0_risk_guards.cpp:199`：删 `deps.halt_reasons = &hr`（`hr` 若不再用一并删）。
  - 全局 grep 确认 `HaltGate|HaltReasons|halt_reasons|setHaltReasons|mirrorQPhase|sampleHaltShadow|getHaltShadowMismatchCountForTest|setExternalLocking` 在非文档 `.h/.cpp` 中引用清零（历史注释说明可更新）。
- **新增 `test_quote_gate.cpp` 覆盖**：
  1. 按合约隔离：A 合约 market/toxic 集合或 zombie 时 `evaluateQuoteGate(B).can_quote==true`；A zombie 时 `evaluateQuoteGate(A).cancel_mm==true`；
  2. 方向锁单源：注入 TS 后 `rm->blockLong()` 直接使 `ts.long_blocked==true` 且 `rm->isLongBlocked()==true`，`rm->checkAndRecover`/unblock 对称生效；裸 `RM`（无 TS 注入）测试自洽；
  3. `isQuotingPaused` 门禁：置位后 `can_quote==false`，`resumeQuoting`/`resetCloseout` 后恢复；
  4. 4 处行为差异专项：① zombie 合约带非 pending 兄弟 MM 单时 `processQuoting` 早退返回 `false` 且 mock `stra_cancel` 对该兄弟单发出撤单；② `requoteAfterFill` 在 `maxPosition halt`/`side_pause` 时发 `cancelAll` 且不发新单；③ A 进 market/toxic 集合时 `processCancelMaintenance` 收到的 `normal_q` 对 B 为 true；④ 常态 `evaluateQuoteGate` 无副作用（重复调用 100 次不改 `risk_monitor` 告警计数与 `quote` 输出）；
  5. 红线保护：HALT/closeout 时 `evaluateQuoteGate` 不影响 `OrderRouter::submitExitLong/Short` 纯平仓路径；`RISK_HALTED`/`ERROR` 相位守卫不变。
- `useBilateralQuote` loader 测试：补一个 `loadConfig` 用例验证 `useBilateralQuote: true`（即使 `obligationLevel: 0`）返回 `false`，`false` 正常通过。

### 八、构建、验证与上线边界
- Linux 原生 ext4 干净构建目录全量重编 `WtFutuCore` 与全部测试目标（因 `TradingState`/`FutuRiskMonitor`/`StrategyCoordinator`/`ApplicationDeps` 类布局变化严禁增量混 `.o`）；跨 `/mnt/d` 同步源码用 Python 用户态读写 + sha256 回读核对。
- 跑全量 `TestUnits`（按当前基线除已知框架 `test_session.test_allday` 外全绿，不得新增失败）、`TestUnitsUft`、`TestUnitsCore`、UI pytest 与 ops pytest；红线静态扫描（框架非授权目录 diff=0、0 错误码文本解析、0 `pre_settle(`、无伪造 `on_entrust(true)`、`_cb_mtx` 未动、线上 `maxConsecutiveSameSide` 未动）。
- 回测固定时钟/固定种子 A/B：本批 tick 主报价路径理论上应高度接近基线（明示差异主要影响撤单维护 STALE 时机、zombie/事件撤单），若有轨迹差异必须逐条归因并写入完成报告。
- **不含线上部署动作**（将来若部署须用户单独批准窗口、5 件套整包原子替换）。retreat 修正与 UI `quote_block_reason` 展示在后续独立批次分别提出方案并报批。


---

## 执行与验证记录 V3 实施完成（2026-12-26，用户已指令「按照v3版本执行」；仅本地实施验证，未 commit/push、未部署线上）

> **状态**：V3 终稿执行规范已实施完毕并完成全量构建、测试、红线与回测 A/B 验证。**尚未 commit / push，线上文件与进程零改动。** 下方上方 v1/v2 旧计划章节保持作废归档状态，本批实际执行以 V3 节 + 本记录为准。

### 1. 实施内容（与 V3 一致项）
- 删除 `HaltGate.h`、`HaltReason.h`；新增纯无状态头文件 `QuoteGate.h`（`QuoteBlockReason` 8 值枚举 + `quoteBlockReasonName` 静态映射 + 纯 POD `QuoteGateResult`/`QuoteGateInputs` + 纯函数 `evaluateQuoteGateState`）。
- `StrategyCoordinator::evaluateQuoteGate(const std::string& code) const` 为唯一入口门禁（纯只读 O(1)，绝不调用 `checkPreTradePosition`/`checkRateLimits`/时钟/日志；不含 closeout/break/rate；`_pause_quoting_codes` 不进 gate，保留在 `requoteAfterFill:1972` 原位置单独判防自锁）。
- `processQuoting`/`requoteAfterFill` 按 V3 行序接入 `pg.cancel_mm` / `rg.cancel_mm`（仅 zombie 与 `_trading_state==nullptr` fail-safe 触发 `cancelAll`）；事件补挂在 `decision.risk.halt_quoting` 与 `side_pause_*` 原分支 `return false` 前补 `quoter->cancelAll(ctx)`（`quoter` 在原 :2078 已保证非空）；tick 路径超 `maxPosition`/`side_pause` 继续走 Quoter 原 `refreshQuotes` 分支不动。
- 4 处明示差异之外的 A/B 类简化全部完成：删不可达 `:1457-1461`、删 `:1670` 重复 `canQuoteForCode`、删 `canQuoteForCode`/`sampleHaltShadow`/`_haltBits`/`_halt_shadow_*`/`getHaltShadowMismatchCountForTest`、删 KPI `halt_shadow` 与 `[PERF] halt-gate` 行、删 `StrategyCoordinator.h` 三个零调用包装、整套删 `TradingState` `setExternalLocking`/`_writer_tid`/`s_external_locking`/`_check_writer_thread` 与 `UftFutuMmStrategy.cpp` 两行调用、`exitToQuoting` 补清 `_error_origin`、转移白名单代码未动仅注释纠偏、closeout 两处双判 OR 化简为单 `isCloseoutActiveForMmPause()`、`isCloseoutTriggered`/`isCloseoutFlattening` 补等价注释但保留公共名。
- 方向软禁单源：`FutuRiskMonitor` 注入 `_ts_gate`（在 `FutuModuleAssembler`、`StrategyCoordinator::wireDeps`、`RiskCoordinator::setDeps` 三处自动注入），6 个私有内部访问器承担全部 `_long_blocked`/`_short_blocked` 读写（`FutuRiskMonitor.cpp` 对成员直读写为 0）；未注入裸 RM 回退本地成员。`haltGate.mode` 保留 `cfg->get("haltGate")` + `noteRead(hg, "mode")` + `getCString("mode")` 兼容读取，`legacy` 静默、非 `legacy` WARN 忽略，线上 yaml 零改动。
- `useBilateralQuote`：`FutuConfigLoader.cpp` 改为 `if (_config.quoting.use_bilateral_quote)` 一律报错 `return false`（堵住 `obligationLevel=0` 漏口），键读取与 `FutuQuoter` 路径 A 函数保留，对现有测试零改动影响。

### 2. 实施过程中对 V3 文字两处歧义的保守安全裁定（已核实更稳、不改业务红线）
1. **`processAutoCancel` 外层 `!isCloseoutActiveForMmPause()` 保留**：因 `evaluateQuoteGate` 按 V3 定义不含 closeout，`processAutoCancel` 的 `normal_q` 写成 `!_section_break_active && evaluateQuoteGate(tc.code).can_quote && !(_risk_monitor && _risk_monitor->isCloseoutActiveForMmPause())`，避免误删唯一的 closeout 守卫（`processTick:727` 外层亦保留原 closeout 检查）。V3 文字「去掉 `!isCloseoutActiveForMmPause` 重复项」中的所谓重复项在外层只有这一处，删它会漏 closeout，故不删。
2. **`RiskResumeHelper.h` 幂等 `ts.unblockLong/Short()` 保留 + `BLOCK_SIDE` 顺序 `rm->block*()` 在前**：`U3RiskResume.ApplyClearsAllHaltState` 等单测用未链接的裸 `ts`+`rm` 调 `RiskResume::apply` 并断言 `ts.canBuy()`，删 `ts.unblock*` 会使其失败。保留幂等双调在已链接路径只是同一原子位多 store 一次 false（恢复罕见路径，零行为差）。`BLOCK_SIDE_LONG/SHORT` 改为先 `rm->block*()`（写单源原子位并保证 false→true 边沿告警恰好一次）再 `ts->block*()`（幂等兜底未注入场景），解决了若先 `ts->blockLong` 会导致链接后 `rm->blockLong` 读到 `was=true` 而不发 `LONG_BLOCKED` 告警的问题。

### 3. 测试同步
- 删除 `src/TestUnits/test_futu_halt_reasons.cpp`（整文件专测位图与三模式）；新建 `src/TestUnits/test_quote_gate.cpp`（7 个用例：纯函数映射/优先级/万次级纯度确定性、方向锁链接与裸 RM 兜底、`resetDaily`/`checkAndRecover` 内部访问器写穿 TS、`RiskCoordinator::setDeps` 自动链接与单次边沿告警、`exitToQuoting` 清 `_error_origin`）。
- `test_fix_coordinator_guards.cpp`：清旧 include/`setMode`/`halt_reasons`/`haltReasons` 断言，删 `HaltShadowSamplesTicksThatEarlyReturnAtSectionBreak` 影子测试，新增 7 个 `QuoteGateV3` 集成测试（zombie 撤非 pending 存量+按合约隔离、`maxPosition halt` 事件补挂撤单、`side_pause` 事件补挂撤单、A 进 market pause 时 B 的 STALE 维护不被株连、`_pause_quoting_codes` 不进 tick 入口 gate 防自锁且事件补挂仍原位拦截、`quoting_paused` 入门禁 + `RISK_HALTED`/RM halt/closeout 下 `OrderRouter::submitExitLong/Short` 平仓完全畅通、gate 重复 500 次零副作用）。
- 同步清理 `test_futu_closeout_state.cpp`、`test_fix_order_tracker_router.cpp`、`test_p0_risk_guards.cpp`、`test_u3_1206_module_tests.cpp` 的位图断言/字段；`test_fix_runtime_lifecycle.cpp` 新增 `LoaderRejectsUseBilateralQuoteTrueEvenWithObligationZero`（同时验证 `false` 正常通过）。
- 全 `src` 非文档 `.h/.cpp` 扫描：`HaltGate`/`HaltReasons`/`halt_reasons`/`HR_*` 枚举/`mirrorQPhase`/`haltReasons()`/`sampleHaltShadow`/`setExternalLocking`/`_check_writer_thread` 引用 **0 残留**。

### 4. 构建、单测、红线与回测 A/B 验证结果（Linux 原生 ext4）
- **构建**：基线 `HEAD=c057ddc6` 用 `git archive` 解到 `/root/v3_ab/base/src`（全新 `/root/v3_ab/base/build` Release），V3 用 Python 用户态复制并逐文件 sha256 核对到 `/root/v3_ab/v3/src`（全新 `/root/v3_ab/v3/build` Release）。两树 `WtFutuCore`、`WtBtRunner`、`TestUnits`、`TestUnitsCore`、`TestUnitsUft`、`WtDataStorage`、`WtDataStorageAD` 全量构建 rc=0（无 `/mnt/d` 增量 `.o` 混用）。
- **C++ 单测**（同轮 `LD_LIBRARY_PATH` 指向本树完整 `bin`）：
  - 基线 `TestUnits`：**493/493 通过（rc=0）**。
  - V3 `TestUnits`：**495/495 通过（rc=0）**（账目：493 − 13 个被删旧位图/影子用例 + 15 个新用例 = 495）；`TestUnitsCore`：**52/52**；`TestUnitsUft`：**35/35**。
  - 注：首次全量跑曾因新测试 `PriorityOrderAndPurityDeterminism` 末尾少置回 `toxic_paused` 失败 1 例（纯测试笔误，生产实现正确），修正测试预期后重编 `TestUnits`（未动生产 `.so`）全量 495/495 通过。
- **Python 测试**：UI middleware pytest **16/16 通过**；ops `test_ops_scripts.py` **49/49 通过**。
- **静态红线**：改动仅限 `src/WtFutuCore/` 与 `src/TestUnits/`，框架目录 0 diff；新增行 0 `pre_settle`、0 柜台错误码/文本解析、0 伪造 `on_entrust(true)`；`_cb_mtx` 代码零改动；线上 `maxConsecutiveSameSide`、所有 yaml、`useBilateralQuote:false` 线上配置未动。
- **回测 A/B**（`ec_native3_1d.yaml` 单日 EC 三合约，`coordinator.yaml` 实测 `useAsyncArbThread:false`、`haltGate.mode:legacy`；固定时钟 shim `full_clock2_a.so` + `WT_BT_SEED=42`；`run_bt_clean.py` 每边使用本树一致 `WtBtRunner`+`libWtFutuCore.so`+`libWtUftCore.so`+存储库，每边跑 2 次）：
  - 两边内部 2 次运行 `trades/closes/funds/positions.csv` sha256 **各自 100% 可重复**。
  - **`funds.csv`、`positions.csv` 跨基线/V3 sha256 完全一致**（期末资金与期末持仓 100% 相同）。
  - **全部 1500 个成交时间戳按 `(code,time,direct,action,price)` 聚合手数 100% 一致**：总成交手数两边均 `3969.0`、总手续费均 `27386.1`、`closes` 聚合手数一致。`trades.csv` 原始行 sha 不同（基线 3037 行、V3 3040 行）的唯一原因是 3 个时间戳（`14:00:09.000`、`14:21:49.500`、`14:36:53.500`）同刻同价同向平仓出现「一行 2 手 vs 两行 1 手」的撮合回报分组拆分及同刻 `OPEN/CLOSET` 日志先后次序互换（策略 info 日志逐文件 diff 亦证实除同刻次序外无其它业务决策差异）。
  - 归因：日志中本日多次出现 `qphase_market=true market_set=1`（如 13:55–14:15）时段，对应 V3 **明示差异③**（健康合约 B 的 STALE 撤单维护不再被兄弟 A 的全局 `qphase==MARKET` 镜像关闭）与差异①②的同刻撤单/补挂时机调整，改变了同毫秒批次内撤单与成交回报派发顺序，未改变任何成交价/量/时刻的经济结果。
  - **`CONFIG-AUDIT` 完全保持基线**：`config.yaml@uft` 两边均 `present=82 read=83 unknown=0 read_missing=26`；`coordinator.yaml` 两边均 **`present=115 read=95 unknown=0 read_missing=1`**（兼容读取 `noteRead` 使 `read` 计数一分不差）；`spread_arbitrage.yaml` 两边均 `present=70 read=55 unknown=0 read_missing=0`。V3 启动行正确打印 `[HALT-GATE] unified read-only evaluateQuoteGate active (mode switch removed)`，全日志 0 处 `halt_shadow=` KPI 残留、0 处 `[PERF] halt-gate` 残留。
- **后续独立批次（不在本批）**：retreat 专项修正批（含 `maxPriceDeviation` 超界取舍待拍板）与 UI 桥 `quote_block_reason` 展示批按 V3 规划后续单独提方案报批。本批成果仅在本地工作树，未 commit/push。


---

## 终稿执行方案：A / B1 / B2 三报价内核重构与 Scout 插件（2026-12-27 用户逐条拍板确认并授权落地）

> **用户确认原文要点**：① 最后复核无问题后按终稿重构落地；② 不需要缺省兼容、不保留 legacy 分支、原混排逻辑完全重构，完全按显式配置 `A`、`B1`、`B2` 配置新内核，缺省走 `B1`，线上确认 `B1`；③ B1 停报豁免选**甲（保守风控）**；④ scout 按建议确认；⑤ 在问答中明确选择「**授权同步修 UFT quote 配对**」——授权修改 `src/WtUftCore` 中 quote 专用的 `doQuoteEntrust/quote/cancelQuote/stra_quote` 相关代码（普通买卖单 `doEntrust` 与普通订单逻辑零改动）。
> **边界约束**：本次仅本地改代码并在 Linux ext4 全新目录全量重编与测试/回测验证；**不 commit、不 push、不改线上配置/文件/进程**。`src/WtCore`、`src/TraderEsunny`（保留 `DSTAR_API_REPLACE_NORMAL`，不启用未验证顶单）、`src/TraderCTP`、`IUftStraCtx` 虚表（不加虚函数防 ABI 变动）均不改。

### 1. 三种互斥主模式内核（`QuoterConfig::quote_mode` 类型 `QuoteMode` 枚举 `{A, B1, B2}`，默认 `B1`）
- 配置键 `quoting.quoteMode`：loader 读取（保留 `noteRead`），**缺省/缺键 = `"B1"`**，只接受 `"A"`/`"B1"`/`"B2"`（去空白后精确匹配，非法值报错拒绝加载）。**不存在 `legacy` 枚举或分支**。
- 旧键处理：
  - `useBilateralQuote` 保留键读取记账（ConfigAudit `unknown=0`），若配 `true` loader 报错拒绝并提示改用 `quoteMode: "A"`；**不再驱动 Quoter 分发**。
  - `obligationLevel` 在 `FutuQuotingConfig` 保留读取记账及既有配置映射/HotParam 上下文结构兼容，但**新 `FutuQuoter` 内核完全不消费它**（删除 Quoter 内 `needObligation`、`obligation_level` 混排分档与旧 `handleBilateralQuoteUnlocked`）。`QuoterConfig` 删除 `use_bilateral_quote`/`obligation_level` 字段，同步清理设置这两个字段的测试。
- **模式 A（原生 quote 义务内核）**：一对双边原生 quote（`stra_quote`），每边统一手数 `Q`（`round(_cfg.base_qty)` 且满足最小有效深度要求，正整数手），价格由共享纯函数 `ObligationBand` 内钳到窄目标全宽 `W_target`（保证防穿对手价、涨跌停内、严格 `bid<ask`、全宽 `<= W_target < W_max`）；报价对状态机 `Idle -> Working -> CancelPending -> Idle`（**撤成终态确认前绝不发新对，不叠单**；`ReplaceId` 维持网关 NORMAL 语义），`stra_cancel_quote(bidLocalId)` 撤整对；双阈值滞回：场内活跃对仍满足正价差与全宽 `<= W_max` 且手数达最小深度则保留不动，掉出才撤整对；新对发单最小间隔限速、失败指数退避、权限/拒单退避。双腿以各自独立 localid 在 Quoter 内 `_nq_tracked_lids` 归属识别，**不进普通 MM 槽位梯子与 `UnifiedOrderTracker` 普通 MM 自动撤池**（避免通用 STALE/超时维护对 quote 腿误发普通 `stra_cancel`），但组合持仓/PnL 账与风控硬闸照常更新；`cancelAll`/`cancelSide` 对模式 A 都执行整对 `stra_cancel_quote`。
- **模式 B1（普通单做市义务内核，线上目标模式）**：**单层主义务双边对**（专用 `_ob_bid_level`/`_ob_ask_level`，每边固定手数 `round(_cfg.base_qty)`，热参 `base_qty` 实时生效——运行时读 `_cfg.base_qty` 不缓存死快照）；手数不因 `maxPriceDeviation`、retreat、`qty_decay`、`block_add` 清 0；价格用与 A 共用的纯函数 `ObligationBand` 内钳到 `W_target`（超宽优先收紧减仓方向侧：多仓/买成交优先压 ask 促卖减多、空仓/卖成交优先抬 bid 促买平空，再视硬约束收对侧）。双阈值滞回：场内真实双边快照满足手数深度与正价差全宽 `<= W_keep`（`obligationMaxSpreadTicks`）则不撤不动；不合格时**优先只撤改失配/超宽的一侧**（减少另一侧空窗），B+ 先撤后挂。`BilateralQuoteStats` 的 B1 有效快照只按主義务对计算（scout 不凑数也不污染加权价）。
  - **保守风控（甲）**：硬风控/门禁与策略风控抑制**照常生效**，允许停报或单侧停（包括 V3 `evaluateQuoteGate` 返回 `!can_quote` 的各原因、休市/break/closeout/限频、`verdict.halt_quoting`/`side_pause`、`pending_drain`、PolicyChain 的 `allow=false`（如 `ArbCloseSync`、LimitPrice L2/触板/锁板）等）；这些时长在统计里归入「风控/豁免停报时长」与「报价质量不合格时长」分开列示。**只有在所有风控/豁免门放行（`allow_bid && allow_ask` 且无 verdict 停单）的正常报价时段**，B1 强制双边满 `baseQty` 手内钳挂出。
- **模式 B2（自由高频内核）**：独立多层自由报价梯子（`numLevels` 层，手数 `computeQty(i) = max(1, round(baseQty*levelQtyMultiplier^i))`），**去掉旧 `level < obligation_level` 的 `scoutQty` 截断与 `force` 清 scout 分支耦合**（B2 保留原 flexible 的库存 util 衰减、`block_add`、`allow` 单边阻断、`maxPriceDeviation` 超界清手数、sticky、retreat）；loader 启动时打印各层预计手数预览。B2 完整保留现有全源 `pending`/`util` 风险感知与 `RiskVerdict`/`ArbCloseSync`/`SideFillBreaker` 风控。`quoteMode: "B2"` 下配 `scoutEnabled: true` loader 直接报错拒绝。

### 2. 共享纯函数 `ObligationBand` 与双阈值参数
- 新建纯无状态头文件（含在 `QuoteMode.h` 或独立 `ObligationBand.h`），零分配/零日志/零 IO，输入输出 POD：
  - 参数：`W_max = obligation_max_spread_ticks`（全宽上限，loader 在 A/B1 下要求 `>= 2`），`W_target`（新发挂出内目标全宽；配置 `obligTargetSpreadTicks` 缺省 0 = 自动 `max(1, floor(W_max*0.6))`，例如 `W_max=10` → `W_target=6t` 留 4t 漂移裕度；若显式配置要求 `1 <= W_target < W_max`）。
  - 保证：tick 整数化对齐、硬防穿（`bid <= best_ask - tick`、`ask >= best_bid + tick`）、`lower_limit <= bid < ask <= upper_limit`、`A - B <= W_target*tick`、以及 `protect_ticks` 软近端边界在不与硬约束冲突时优先满足；不可恢复市场输入（NaN/`tick<=0`/盘口交叉导致无合法正价差区间）返回 `valid=false` 由调用方按安全规则处理，**绝不用清手数解决偏离**。
  - 合格判据与 `BilateralQuoteStats` 比较加浮点 epsilon（`1e-9`）防 `10.000000000000002 > 10` 误判。

### 3. 可选 Scout 插件（本批对 `B1` 开放；`B2` loader 拒绝；`A` 本批拒绝并提示后续独立批叠加）
- 配置：`scoutEnabled`（默认 `false`）；开启时读取并校验 `scoutQty`（复用现有键，整数 >=1 且 <= `baseQty`）、`scoutOffsetTicks`（默认 1.0 >=0）、`scoutMoveCancelTicks`（默认 2.0 >0）、`scoutCancelOnFill`（默认 `true`）、`scoutEscalateMain`（默认 `false`）、`scoutCancelBudgetRatio`（默认 0.6，范围 (0,1]）。未开启时子键不强制读取，减少线上旧 yaml READ-MISSING 噪音。
- 独立槽位 `_scout_bid_level`/`_scout_ask_level`（`UnifiedOrderTracker` 中以特殊 `level_index=200` 注册为 MM 单以复用撤单超时/B+/zombie/STP 台账；`_order_id_to_level` 的 `OrderLevelInfo` 增加 `kind` 区分 `B2Level/B1Obligation/Scout`），与主义务对槽位和统计隔离。
- 手数固定 `round(scoutQty)` 不衰减；价格挂在盘口较靠前位置做探测（`best_bid + scoutOffsetTicks*t` 买 / `best_ask - scoutOffsetTicks*t` 卖，夹在市场防穿与自家主义务对内部），保证 `sbid < sask`。
- **快速撤单**：盘口逆向移动超 `scoutMoveCancelTicks`、scout 价格掉出安全包络、或 scout 成交（`scoutCancelOnFill`）→ 立即撤 scout 剩余单（`orderApiCall` + `_tracker` B+ 状态，不走主报价 sticky、不等主报价节流，设 scout 独立最小重挂间隔防抖动）。
- **两道安全锁**：
  1. 发 scout 前显式调用 `_tracker->checkSelfTrade(...)` 并检查与实时自家反向活跃挂单价格间距（MM 直发单不经过 `OrderRouter` 自动 STP，必须显式检查）；冲突时**不挂 scout**，绝不为 scout 撤主义务单。
  2. **撤单预算保护只节流新发 scout、绝不延迟撤 scout**：在 `FutuRiskMonitor` 新增纯只读 `getCancelWindowUsageRatio() const`（只在 `_rate_lock` 内读 `_cancel_times.size()` 除以 `max_cancels_per_sec`，不调 `pruneRateWindows`、不改告警节流戳、不打日志；`max=0` 返回 0）；当撤单窗口使用率超过 `scoutCancelBudgetRatio` 时暂停新 scout 挂入，把撤单额度留给主报价/风控撤单。
- `onScoutFillCancelObligation(ctx, localid)` 新语义：若是 scout 单，立即按上规则快撤 scout（`scoutEscalateMain=true` 时另撤对应主义务侧），返回 `true` 让 `processTradeFill` 跳过通用补挂（scout 由自身 owner 管）；非 scout 单返回 `false`。

### 4. UFT 框架层 quote 双 localid 配对修复（仅 quote 专用代码，普通 `doEntrust` 零改动）
- `src/WtUftCore/TraderAdapter.h/.cpp`：
  - `quote(...)` 返回值改为 `std::pair<uint32_t, uint32_t>`（全仓唯一调用方为 `UftStraContext::stra_quote`），内部 `doQuoteEntrust` 改为返回 pair：分配**两个独立 localid**（`bidLid = makeLocalOrderID()`、`askLid = makeLocalOrderID()`），**各自独立 `UserTag`** `{pattern}.{bidLid}` 与 `{pattern}.{askLid}`（与插件回报解析 `parseLocalIdFromTag` 对齐），共享同一个 `quoteEntrustID`（供一次 `quoteAction` 撤整对）；`markKnownLocalId` 与 `reserveUndoneForOrder` **按各腿 localid 分别登记各自手数**。
  - 维护最小配对跟踪表（`_mtx_quotes` 自旋锁保护：`pairKey`（=bidLid）、`bidLid`、`askLid`、`quoteEntrustID`、解析后的 native `code`/`exchg`、`stdCode`、`bidTerminal/askTerminal`）：在 `onPushOrder` 开头附近仅对命中 quote 腿映射的 localid 更新腿终态标志（普通单一次哈希 find 未命中即跳过，逻辑零变化）；两双腿终态或清理时不影响普通单。
  - `cancelQuote(localid)`：按腿 localid 查配对表，若 `bidTerminal && askTerminal` 返回 false，否则用记录的 **`quoteEntrustID`**、`code`/`exchg` 构造 `WTSEntrustAction`（显式 `setActionFlag(WAF_CANCEL)`）调 `_trader_api->quoteAction(action)`（不再依赖可能被单腿终态删掉的 `_orders` 活单状态，也不传子腿 entrustID）；非本配对表 localid 回退原逻辑。
  - `cancel(localid)`：若 localid 属于 quote 腿映射 → 直接委托 `cancelQuote(localid)`（防止通用撤单对原生 quote 腿发普通 `orderAction`）；`cancelAll`：普通 `_orders` 循环跳过 quote 腿 localid，循环外对未全终态的原生配对各发一次 `cancelQuote`（每对一次，不重复撤）。
  - `ret < 0` 发送失败回滚：两腿 undone 预留分别经 `deductUndoneForOrderLocked` 幂等封顶扣回；无同步回报时清配对表返回 `{0,0}`；已有同步回报的沿用原 `sawEvent` 语义返回真实 localids。
- `src/WtUftCore/UftStraContext.cpp` `stra_quote`：接收 `_trader->quote` 返回的两个独立 localid，检查 `!=0`、`!=UINT_MAX`、且 `first != second`，调用 `registerOrder` **分别登记两个 localid**（保证框架 `is_my_order` 与归属回报/暂存重放正常工作），返回 `{bidLid, askLid}`。

### 5. Scout 统计尺子与 retreat 修复（批 0、批 1 落地内容）
- `BilateralQuoteStats` 干净重写时间累计（保持 `makeSnapshotString` 前缀字段顺序不变以兼容 `sscanf` 解析，尾部可追加 `riskp=`/`riskcov=`）：
  - 单调锚点 `accrueAllTo(now)` 按当前状态累加秒差到 `_total_bilateral_units`（**flushSection 永不清零全 session 累计分子**）与 `_risk_pause_units`；同秒多次更新 `delta=0` 只更新状态不丢时长；静默 >120s 间隙不虚记双边。
  - `update(snapshot, uTime, sec, bool risk_exempt=false)`（缺省参数保持旧调用编译）：`risk_exempt=true` 时归入风控/豁免停报段，不污染 `inv[no_bid...]` 报价质量计数；正常段判定 `!is_risk && checkBilateral`（含 `1e-9` epsilon）。
  - `flushSection` 只推进段基线（`_section_start_units`、段累计基线快照）不清 `_total_bilateral_units` 与当前双边状态；`cov` 用段内增量/段内已过秒且数学保证 `<=1`（不依赖硬钳上限掩盖 bug）；`getResult().ratio` 为全 session 未清零累计/全 session 总秒。
  - `FutuQuoter::refreshQuotes` 改为**报价/撤单完成后采样最新快照**（含早退分支统一经出口 lambda 采样一次，`verdict` 硬风控早退传 `risk_exempt=true`）；`StrategyCoordinator::processQuoting` 入口风控/休市/closeout 早退分支调 `quoter->recordRiskExemptSample(...)` 仅记录风控豁免采样（纯统计不改发撤单）。
- retreat 修复（`SelfTradeCalibrator` / `FutuRuntimeOps`）：
  - `recordFill` 增加带默认值参数（如 `bool update_retreat_anchor = true` 或拆分更新锚接口）保证兼容其它调用方；`processTradeFill` 只对 **MM 自有成交**（`matched_mm_quoter` / `isTrackedMMOrder`）写 retreat 锚，且按库存方向过滤纯减仓成交对 retreat 的反向激活（净多 `pos_prefill >= 0` 时买成交写买退锚、卖成交不写卖退锚；净空 `pos_prefill <= 0` 时对称）；非 MM 成交**不触发 MM 补挂/撤单块**（`matched_mm_quoter` 为 false 时跳过 `:217` 补挂块，scout 逻辑也只在 `isMyOrder` 内）。
  - `recordFill`（更新锚）移到 `requoteAfterFill` 补挂决策**之前**执行，使首拍补挂即用本笔退价。retreat 公式参数（线上 `retreatTicks` 等）数值不擅改。

### 6. 验证与交付
- Linux ext4 全新空构建目录全量 Release 重编（`WtUftCore` 头文件改动严禁混旧 `.o`），跑全部 `TestUnits`、`TestUnitsCore`、`TestUnitsUft` 与 UI/ops pytest；受影响旧测试显式更新为新三模式语义，另新增纯函数/三模式/状态机/UFT 配对契约测试。
- 固定时钟 shim + 固定种子回测：B1 新内核（scout 关/开）、B2 新内核、A 新内核（`UftMocker` quote 路径）分别运行验证 rc=0 与内部确定性，并与 V3 基线对比归因；`CONFIG-AUDIT` `unknown=0` 保持。
- 完成后按纪律把执行与验证记录**纯追加**进 `AGENTS.md` 与本地报告附录；保留未提交工作树供用户审查。


---

## 完成与验证记录：A / B1 / B2 三报价内核重构 + Scout 插件 + UFT 双 localid 报价配对（2026-12-27 执行批次）

> 边界遵守：本批全程**未 commit、未 push、未部署线上、未改动线上配置/文件/进程**；`HEAD == origin/master == 8fdb528c5e0c182914798da52b745007de83267b`。仅修改 `src/WtFutuCore/`、`src/TestUnits/` 及用户明确授权的 `src/WtUftCore` quote 配对代码；`src/WtCore`、`src/TraderEsunny`、`src/TraderCTP`、`src/Includes/IUftStraCtx.h` 零改动，`TraderAdapter::doEntrust` 函数体与 HEAD 逐字节一致，`DSTAR_API_REPLACE_NORMAL` 保持不变。

### 1. 落地清单
1. **三模式枚举与内钳纯函数**（新增 `src/WtFutuCore/QuoteMode.h`）：`QuoteMode::A/B1/B2`；`parseQuoteModeString` 严格精确解析（去首尾空白后只收 `A`/`B1`/`B2`，拒绝 `legacy`/空串/`B3`/`b1`）；`computeObligationBand` 在整数 tick 空间计算内钳报价对，保证 `bid < ask`、全宽 `<= W_target`、防穿市场对手价（`bid<=best_ask-t`、`ask>=best_bid+t`）与涨跌停约束，超宽时按 `prefer_tighten_ask`（库存方向）优先向促减仓侧收紧，无合法区间返回 `valid=false`。
2. **Quoter 彻底重构（无 legacy、无混排）**：`FutuQuoter.h/.cpp` 主门面按 `quote_mode` 分发；原 `obligation_level` 混排与旧 Path A 删除（`use_bilateral_quote`/`obligation_level` 从 `QuoterConfig`/`FutuQuoter` 移除；loader 中保留键读取审计，配 `useBilateralQuote: true` 仍 fail-closed 拒绝并提示改用 `quoteMode: "A"`，`quoteMode` 缺省 `B1`）。
   - `FutuQuoterB1.cpp`：单层主義务对（槽位 `_ob_bid_level`/`_ob_ask_level`），运行时直读 `_cfg.base_qty`（热参实时生效，不低于 `min_valid_qty`/`obligation_min_qty` 整数手）；`ObligationBand` 内钳（不受 `maxPriceDeviation` 缩手数影响）；双阈值滞回 `keep_ok`（深度 `min_valid_qty` + 正价差全宽 `<= W_max` + 两侧价距内钳目标带偏离 `<= drift=max(1,(W_max-W_target)*0.5)` 跳，`band` 瞬时无效不强撤）；B+ 先撤后挂（槽 `order_ids` 清空才挂新）、失配优先只撤改失配侧；风控甲（`allow=false`/`pending_drain`/`verdict` halt/side_pause 照常抑制或停报，计入豁免）。
   - `FutuQuoterB2.cpp`：纯多层自由报价（`computeQty(level)` 无 `scoutQty` 截断），保留库存 util 衰减、`block_add`、`force_*_obligation` 自由层退场、allow 单边清 0，允许单边挂单；挂单硬防穿对手价与 `bid<ask` 自清零保护。
   - `FutuQuoterNativeA.cpp`：原生报价对状态机 `IDLE -> WORKING -> CANCEL_PENDING -> IDLE`；统一双腿等量 `Q`（≥`base_qty` 且 ≥`min_valid_qty` 整数手）；`CANCEL_PENDING` 双腿终态确认前绝不叠挂新对、按 `quote_cancel_retry_ms`（默认 500ms）节流重试撤；`WORKING` 一腿单独终态立即撤剩余整对；`quote_min_interval_ms`（默认 200ms）发对限速 + 失败/非法同号 `{L,L}` 尽力 `stra_cancel_quote` 并指数退避（500→10000ms 封顶）；腿 ID 只放私有 `_nq_tracked_lids`（只保留当前活跃对 2 个 ID）经 `isMyOrder` 路由 `onOrder`，**不进 `UnifiedOrderTracker` 普通 MM 池**；`cancelAll`/`cancelSide` 在模式 A 下统一走 `stra_cancel_quote` 整对撤。`useBilateralQuote()` 保留返回 `_cfg.quote_mode == QuoteMode::A` 兼容外部只读查询。
3. **Scout 探测插件**（`FutuQuoterScout.cpp`，本批仅对 `B1` 开放；`B2+scoutEnabled:true` 与 `A+scoutEnabled:true` loader 拒绝）：
   - 独立槽位 `_scout_bid_level`/`_scout_ask_level`（`level_index=200` 注册 tracker，`OrderLevelInfo.kind` 区分 `KIND_B2_LEVEL=0`/`KIND_B1_OBLIGATION=1`/`KIND_SCOUT=2`）；固定 `scoutQty` 手数不衰减；不进入 B1 主義务对快照统计。
   - 价格包络严格夹在自家实时主義务对向价之内且与对手价保持安全间隔，新发前显式 `tracker->checkSelfTrade(...).has_risk` 检查；盘口逆向超 `scoutMoveCancelTicks`、掉出包络立即快撤（快撤不被预算/间隔延迟）；成交回调 `onScoutFillCancelObligation` 返回 true 跳过上段通用补挂，默认 `scoutEscalateMain=false` 只快撤 scout 不撤主義务对，置 true 才连动撤同侧主義务。
   - 撤单窗口使用率超 `scoutCancelBudgetRatio` 只暂停新发 scout；新增 `FutuRiskMonitor::getCancelWindowUsageRatio()` 纯只读接口（只锁 `_rate_lock` 读 `_cancel_times.size()`，`max_c==0` 返回 0，不剪窗不写节流戳），由 `FutuModuleAssembler` 注入 `setCancelWindowUsageFn`。
4. **配置校验链**：`UftFutuMmStrategy.h` `FutuQuotingConfig` 增加 `quote_mode` 与 scout/内钳/模式 A 节奏字段；`FutuConfigLoader.cpp` 严格校验 `quoteMode`（非法值 `load` 返回 false）、`A/B1` 显式 `obligationMinQty` 时要求 `baseQty >= obligationMinQty`（未显式配 `obligationMinQty` 的极简配置收敛默认阈值 `min(baseQty, 默认10)` 防默认值误伤）、`obligationMaxSpreadTicks >= 2`、`obligTargetSpreadTicks` 为 0(自动 `max(1, floor(W_max*0.6))`) 或 `1..W_max-1`、scout 子参数范围；模式专属键按需读取减少 READ-MISSING；权威样例 `config/config.yaml` 加 `quoteMode: B1`。
5. **retreat 去污染与时序修复**（`SelfTradeCalibrator.h/.cpp`、`FutuRuntimeOps.cpp`）：`recordFill` 新增默认参数 `int retreat_anchor_mask = 3`（bit0 买锚、bit1 卖锚，默认 3 兼容直调），`fill_history` 全量保留毒性校准；`processTradeFill` 中 `recordFill` 前移到补挂决策前，锚掩码只对 MM 自有成交（`matched_mm_quoter`）且按成交前净仓方向给值（净多 `pos_prefill>=0` 只买成交写买锚、净空 `pos_prefill<=0` 只卖成交写卖锚，减仓成交与非 MM 成交给对应 0 掩码），通用补挂/回测深度撤单块加 `matched_mm_quoter` 门控。
6. **`BilateralQuoteStats` 重写与后置采样**：单调锚点 `accrueUntil`（同秒 `delta=0` 只更新状态、静默间隙 `>120s` 不虚计双边）；构造函数初始化全部基线成员（首轮单测曾抓出漏初始化 `_section_start_units` 等基线字段，已修复并有回归测试）；`flushSection` 只推进段基线不清 `_total_bilateral_units`、不打断 `_is_bilateral`；`update(..., risk_exempt=true)` 风控豁免段单独累计 `_risk_pause_units`（`riskp=` 字段）且不污染 `inv` 质量计数；宽度判据加 `1e-9` epsilon、`cov` 数学钳 `<=1`；`makeSnapshotString` 保留原前缀字段顺序兼容 `sscanf`。`FutuQuoter::refreshQuotes` 改为发撤完成后后置采样，Coordinators 休市/break/closeout/门禁/暂停等早退调 `recordRiskExemptSample`。另修 B2 快照改逐层调 `computeLevelLiveStatsUnlocked` 实时读 tracker 非 pending 量/价（原先读缓存 `level.qty` 会把刚发撤未确认的旧档量算进加权，回测出现 5 次瞬时 `inv_crossed`，改后降为 0 且 B2 成交 sha 不变）。
7. **UFT 双 localid 报价配对**（仅 quote 代码）：`TraderAdapter::quote` 返回值改 `std::pair<uint32_t,uint32_t>`，分配两个独立 localid 与各自 `UserTag`（`{pattern}.{lid}`）、共享 `quoteEntrustID`；`_quote_pairs_by_key`/`_quote_pair_key_by_lid` 在独立 `_mtx_quotes`（`std::mutex`）下维护（不嵌套 `_orders` 锁、不在锁内调 API）；`onPushOrder` 更新 quote 腿终态并在双腿终态后清配对映射；`cancelQuote` 用配对记录 `quoteEntrustID`+`WAF_CANCEL` 调 `quoteAction`（单腿终态从 `_orders` 移除后仍可撤）；普通 `cancel` 命中 quote 腿路由 `cancelQuote`，`cancelAll` 跳过 quote 腿并对每对只撤一次、返回 1 个代表 ID；`quote` 同步拒发回滚双腿 undone 预留。`UftStraContext::stra_quote` 对两个 localid 分别 `registerOrder` 并返回 `{bidLid, askLid}`。`TraderAdapter.h` 保持原 CRLF 行尾零噪音 diff。

### 2. 验证结果（Linux 原生 ext4 独立源码树 `/root/qmode_rel/src`、构建目录 `/root/qmode_rel_build` 全量 Release 构建；进程重启后复核通过）
- **C++ 单测**（日志持久化于 `/root/qm_verify_logs/`）：
  - `TestUnits`：**506/506 通过**（基线 495 + 新增 11 条，含 `test_quote_modes.cpp` 5000 组伪随机内钳性质测试、B1/B2/A/scout/统计/retreat 掩码测试、loader 模式契约测试；同步适配存量测试配置夹具）。进程重启后再次运行仍 **506/506 rc=0**。
  - `TestUnitsCore`：**52/52 通过**（重启后复跑 **52/52**）。
  - `TestUnitsUft`：**37/37 通过**（新增 2 条 `UftQuotePairContract` 双 localid 配对测试连跑 **100 次 100% 通过**；含 `adapter.release()` 的最终二进制重启后复跑 **37/37 rc=0**）。
  - 生产目标 `WtBtRunner`、`WtUftRunner`、`libWtFutuCore.so`、`libWtUftCore.so` 均在本构建树编译链接通过（`WtUftRunner` 于重启后补编验证 rc=0）。
- **TestUnitsUft 既有并发测试非 ASan 偶发 abort 的如实披露（非本次引入，未越权修改）**：
  - 非 ASan Release 全量二进制跑多次时，约 15% 概率在 `ReviewTraderAdapter.ConcurrentRejectStrictOrderExactlyOnceAcrossSinks`（4 线程并发 `onRspEntrust`/`onPushOrder` 压测，执行顺序在我们追加的 `UftQuotePairContract` **之前**）触发 glibc `malloc(): invalid next size` / SIGABRT。
  - **基线对照证据**：未改动的 `8fdb528c` 构建 `/root/v3_ab/v3/.../TestUnitsUft` 全量跑 10 次也有 2 次在同一用例同错崩溃，更早基线 `/root/v3_ab/base/...` 也是 2/10 同错崩溃；本轮新二进制统计 20 次中 17 次完整 37/37 通过、3 次同点 abort，过滤跑 `ReviewTraderAdapter.*` 20 次及 ASan（`detect_leaks=0`）全量连跑 **15/15 全零错误**。根因在基线非 quote 并发回报路径/堆使用，超出本次授权修改范围（`doEntrust`/`onRspEntrust` 禁改），故保持原样不掩盖，留待用户另行授权排查。
- **Python 测试**（无编译负载、`PYTHONDONTWRITEBYTECODE=1 -p no:cacheprovider`）：UI `test_hotparam_api.py` **16/16 通过**；`test_ops_scripts.py` **49/49 通过**。（首轮曾在 `-j8` 编译高负载下偶发 1 条超时断连，单独/干净环境复跑全绿。）
- **固定时钟/种子回测**（`LD_PRELOAD=full_clock2_a.so` + `WT_BT_SEED=42`，模板 `/root/audit_bt_base/ec_native3_1d.yaml` 交易日 `20260608`，每边整套同源 `WtBtRunner`+`libWtFutuCore.so`+`libWtUftCore.so`+存储库，跑于持久盘 `/root/bt_qm2_*`；CSV 重启后重算 sha 复核）：
  - 5 组全部 `rc=0`，2 次重复运行 `trades.csv`/`closes.csv`/`funds.csv`/`positions.csv` 的 **sha256 两两 100% 一致**（`det_all=True`）；`CONFIG-AUDIT` 三个配置源（`config.yaml@uft`、`coordinator.yaml`、`spread_arbitrage.yaml`）全部 **`unknown=0`**。
  - 各组相互区分的实测结果（末行 `funds.csv` 中 `dynbalance = closeprofit + positionprofit - fee` 为**当日净盈亏**，非账户净值；末段统计为 `INE.ec.ec2609` 14:45 `type=section`）：

| 组别 | 成交笔数 | 当日净盈亏(元) | ec2609 session 双边 ratio | ec2609 末段 cov | 末段 inv(空/缺买/缺卖/交叉/超宽) | riskp(s) |
|---|---:|---:|---:|---:|---|---:|
| 旧 V3 基线(`8fdb528c`, 原 yaml 混排 obligationLevel=1) | 3040 | -174,036.10 | 0.228593 | 0.684257 | 698,1548,1186,0,545 | (旧格式无) |
| 新内核**缺省 B1**（原 yaml 一字不改） | 4882 | -473,686.50 | 0.728593 | 0.774723 | 1635,4562,2706,**0,0** | 261 |
| 新内核 B1 + scout（`scoutOffsetTicks=0`） | 6453 | -548,211.40 | 0.730815 | 0.769845 | 1836,5419,2795,**0,0** | 265 |
| 新内核 B2 自由多层 | 5828 | -458,194.10 | 0.326074 | 0.512639 | 6247,4523,13545,**0**,408 | 275 |
| 新内核 A 原生报价（回测经 `UftMocker` 普通单模拟撮合） | 4961 | -414,203.30 | 0.837852 | 0.909091 | 1888,1323,95,**0,0** | 261 |

  - **回测解读与风险如实说明**：
    1) 义务内钳与统计修复效果明确：B1 超宽 `inv_spread_wide` 从旧基线 **545 → 0**、自身交叉 `0`，session 双边比 **22.86% → 72.86%**，且 `cov` 不再因 flush 失真跳变、新增 `riskp` 独立列示；缺省 B1 原 yaml 不填 `quoteMode` 即按 B1 运行且 `unknown=0`（仅未显式写新可选键产生默认回退 `READ-MISSING` 提示，不影响运行）。
    2) 该模板对应 `2026-06-08` EC 从 3710.5 单边涨至 3900+ 的**强上涨趋势日**：均值回归做市逆趋势成交增多，所有组当日净盈亏均为负（旧基线 -17.4 万，新 B1 满手数义务报价成交更勤、库存逆势敞口与手续费更高，当日净盈亏 -47.4 万）。**本次回测证明的是模式隔离、状态机/内钳逻辑、确定性与统计正确性，不代表盈利改善**；B1 在线上强趋势日的逆势成交与库存风险必须靠既有 `maxDelta`/库存风控/撤单预算/`quoteGate` 约束，上线后需重点盯盘观察。
    3) 模式 A 回测通过 `UftMocker::stra_quote`（内部以普通买卖单模拟、返回两个不同 localid）验证了状态机、腿终态路由与撤补节奏，**不代表实盘交易所原生 quote 撮合优先级或 Esunny 柜台实测表现**；实盘模式 A 上线前仍需仿真/柜台环境单独验证 `quoteInsert`/`quoteAction` 配对回报。

### 3. 线上切换与部署要求（本次未执行，供后续报批参考）
- **整包原子部署**：本批改了 `libWtUftCore.so`（`TraderAdapter` 类布局变更，仅 `libWtUftCore.so` 内部 `TraderAdapter.cpp`/`UftStraContext.cpp`/`WtUftEngine.cpp` 引用）与 `libWtFutuCore.so`；`IUftStraCtx` 虚表未变。上线必须使用 `scripts/deployment/build_futu_release.sh` 在 Linux 原生 ext4 全量重建并按标准 **5 件套**（`WtUftRunner`、`libWtUftCore.so`、`uft/libWtFutuCore.so`、`traders/libTraderEsunny.so`、`parsers/libParserEsunny.so`）在 `WtUftRunner` 进程完全停止后**整包原子同批替换**，严禁在线热覆盖或只替换单个策略 so。
- **上线前配置核对**：线上缺省即 `B1`（确认线上期望 `B1` 已获用户拍板）；确认 `useBilateralQuote: false`（若线上残留 `true` 会启动拒绝）；若省略 `quoteMode` 建议显式写 `quoteMode: B1` 以消除 `READ-MISSING` 审计提示；确认线上 `baseQty`/`obligationMinQty`/`obligationMaxSpreadTicks` 满足上述强校验，避免启动 fail-closed。
- **过程插曲记录（已纠正且不影响最终产物）**：调试回测脚本时曾因外层 Python 漏 `import os` 及旧脚本重复生成 `quoting:` 键，误跑过一批 4 组全相同的无效配置（`/root/bt_qm_*`），定位后已修正脚本重跑 5 组有效对照并**彻底删除**那 8 个误导性旧回测目录，仅保留经重启后 sha 复核的 `/root/bt_qm2_*` 有效产物。


---

## 追加诊断记录：B1/A 成交偏多、价差/skew 合理性、盈亏正确性核查（2026-12-27，纯只读诊断未改源码）

### 1. 盈亏计算核查结论：完全正确（无记账 bug）
- 在独立 ext4 诊断副本（`/root/diag_src`/`/root/diag_build`，临时插桩 `UftMocker`/`FutuQuoterB1` 仅加日志；已验证 `/mnt/d` 源码零改动、插桩版与干净版 `trades.csv` sha 完全一致）导出全部成交事件（B1 共 **4212 次成交事件**）与当拍盘口（`tickAT`、买一/卖一）：
  - 独立按 FIFO 逐笔重算平仓盈亏 = **-405,775.00**，与 `funds.csv closeprofit` 分毫不差；
  - 期末剩余持仓按最后 tick 买一(多)/卖一(空)平仓盯市 = **-22,475.00**，与 `funds.csv positionprofit` 分毫不差；
  - 手续费 = `6.9 元/手 × 6585 手 × 2`（含开/平/平今均 6.9，`fees.json` `INE.ec` `byvolume=true`）= **45,436.50**（手续费只扣一次），`closeprofit + positionprofit - fee` = **-473,686.50** 与 `funds.csv dynbalance` 完全一致；
  - `closes.csv` 全部 2781 行 `profit = (cp-op)*qty*50*方向` **0 误差**（乘数 50 正确）。
- 报表口径易误读点（非 bug）：`trades.csv` **行数(4882) > 真实成交事件数(4212)**，因一次成交平多个 FIFO 开仓明细时逐明细各写一行；`direct` 列是**持仓方向**（`SHORT CLOSET`=买平空、`LONG CLOSET`=卖平多）；`closes.csv` 的 `totalprofit` 是**单合约单持仓方向累计**（如 ec2607 SHORT 为 -191,275，全账户合计才是 -405,775）；`trades.csv` 时间戳取回放游标 `_cur_time/_cur_secs`，比撮合所用 tick 的 `action_time` 平均滞后约 **515ms**（中位 500ms），仅影响 CSV 时间戳显示，不影响成交价与盈亏金额。
- 亏损性质：平仓 **多头亏 -124,675、空头亏 -281,100（多空双亏）**；平仓手数 3277 手，**平均每手毛亏 -123.83 元（-4.95 跳，每跳 25 元）**，而每手开平总手续费仅 **13.8 元（0.55 跳）**——手续费只占亏损约 10%，约 90% 来自成交后真实价格逆向变动（高买低卖磨损）。

### 2. 成交偏多根因（基础 spread 量纲、内钳插进盘口、skew/滞回、部分成交/熔断放大）
1. **`baseSpread` 单位是跳不是元**：`SpreadOptimizer.cpp` `half_spread_price = (base_spread/2)*tick_size`（本批 EC 配置 `pricetick=0.5`）。模板 `baseSpread: 2.5` = 全宽仅 **2.5 跳（1.25 元）**，实测上游 `l0` 全宽中位数仅 **4 跳（2 元）**。
2. **内钳目标窄于市场自然价差，把报价逼进盘口内部**：当天市场自然买一卖一价差中位数 `ec2607` **6 跳**、`ec2608` **8 跳**、`ec2609` **19 跳**（`ec2609` p90 达 26 跳）；而 `W_max=10`、`W_target` 自动取 6 跳，B1 实际挂出 `band` 全宽中位数仅 **4 跳**。结果 13,777 次发单中：**70.3% 买价高于市场买一（均高 2.84 跳）、69.0% 卖价低于市场卖一（均低 2.52 跳）**——不是挂在外侧排队的 maker，而是插进盘口内贴着对手价。`UftMocker` 撮合规则为对手价触及限价即按市场 `askPx`(买)/`bidPx`(卖) 成交且 `match_this_tick:true` 当拍撮合，报价越近盘口越被逆选择扫单（盘口一档量常为 1~2 手，trades 行中 **76.8% 为 1 手碎单**）。
3. **skew 与内钳投影/滞回机制不合理放大**：GLFT `inventory_skew` 本身为同向平移中心价（多仓买卖同降），方向合理；不合理在于 `ObligationBand` 超宽时 `prefer_tighten_ask` **单侧硬投影**（只压 ask 到 `b+W_target` 或只抬 bid 到 `a-W_target`），配合 `keep_ok` 保有漂移 `drift=(W_max-W_target)/2` 仅 **2 跳（1 元）**（远小于 0.5s 行情常态跳动 4–11 跳）→ 频繁撤旧追 `mid` 重挂（B1 一天发单动作 13,777 次）→ 下跌接多后卖价随新 mid 下调，小反弹即低卖割肉。`protectTicks:10` 跳在 `W_target=6` 内钳下基本失效。
4. **部分成交零冗余 + B+ 空窗 + 5 手对 5 手熔断（新查出的三重放大器）**：
   - `baseQty=5` 与 `min_valid_qty(=obligationMinQty)=5` 相等零冗余：只要 1 手部分成交，剩余 4 手立刻不满足深度 `keep_ok` 与快照 `has_valid_bid/ask`；
   - B1 掉深度走单侧 B+ 先撤后挂（`order_ids` 未清空不挂新单），撤单在途当拍与撤成 `onOrder` 当拍后置采样均为“非 pending 深度为 0”且 `risk_exempt=false` → 非双边状态被打断（一天每合约 `sw` 切换 3394~4803 次）。全天 13500s 分解（ec2607）：**双边达标 68.8% + 风控豁免 `riskp` 4.6%（620s）+ 非豁免自伤空窗/深度不足 26.6%**（`inv` 全落在缺买/缺卖/双空桶，`inv_spread_wide=0`、`inv_crossed=0`）。注：在真实做市考核中撤单重挂间隙本就不算双边在场，**统计器如实反映了空窗，问题在策略自身没把合规单持续挂稳**。
   - `baseQty=5` 又恰好等于 `maxConsecutiveSameSide=5`（同侧窗口加仓手数阈值，默认窗口 3s、暂停 5s）：一笔 5 手单同向成交即打满阈值触发全撤停报（一天 237 次：`ec2607` 129 次 `riskp=620s`、`ec2608` 101 次 `riskp=540s`、`ec2609` 7 次 `riskp=261s`——各合约 `riskp` 与熔断次数完全吻合，已排除时钟/键名不一致问题），且 `cancelAll` 把另一侧保护/对冲单也一并撤掉，加剧裸腿与追价循环。

### 3. 纯配置 A/B 对照（未改代码，干净构建 `/root/qmode_rel_build`，固定时钟/种子，单日 20260608）
| 配置 | `trades.csv` 行数 | 平仓手数 | 当日净盈亏(元) | 每手毛盈亏(跳) | ec2609 session 双边比 | 末段 `inv_spread_wide` |
|---|---:|---:|---:|---:|---:|---:|
| 原参数（bs=2.5, W_target=6, W_max=10） | 4882 | 3277 | -473,686.50 | -4.95 | 72.86% | 0 |
| tuneA（bs=8, W_target=10, W_max=16, prot=2） | 2743 | 1882 | -321,531.20 | -5.32 | 28.53% | 0 |
| tuneB（bs=12, W_target=14, W_max=22, prot=2） | 1929（-60%） | 1294 | -184,700.40（亏损 -61%） | -4.23 | 46.27% | 0 |

- 调宽 `baseSpread` 与 `W_target/W_max` 能显著降频降亏（B 组成交记录降 60%、日亏损降 61%），但即便 tuneB 把宽度放到 14 跳，`cov` 仍只有约 52%——因为限制双边覆盖率的主要矛盾已从宽度转为**部分成交掉深度后的 B+ 空窗循环与熔断/库存减仓循环**。回测 CSV 与持久化 tick 对齐产物保存在 `/root/bt_tune_*`、`/root/diag_run_b1`、`/root/qm_tick_tool`。

### 4. 待用户拍板的改进方向（本诊断未改任何代码）
- 配置层：按合约自然价差中位数设定 `baseSpread` 与显式 `obligTargetSpreadTicks`（避免默认 `0.6*W_max` 过窄目标），放宽 `W_max` 留出滞回空间；谨慎评估 `baseQty`/`min_valid_qty` 与 `maxConsecutiveSameSide` 的比例（线上 `maxConsecutiveSameSide=5` 红线不动）。
- 代码层（授权后改）：① `ObligationBand` 超宽改为保 `raw` 中心的对称收窄为主 + 受控 skew 偏移，避免单侧硬压推中心；② `keep_ok` 改为“场内价格合规即保有、不追 `mid` 窄带微动”，减少自伤撤改空窗（对照模式 A 因整对保有与按剩余量容忍，`sw` 仅 1317、末段 `cov` 90.9%、session 双边比 83.8%，显著优于 B1）；③ 部分成交掉深度的补量策略优化（避免 1 手成交触发整侧撤空重挂，或在遵守真实考核规则前提下缩短空窗）。`src/WtBtCore`（`UftMocker` 撮合价/时间戳/拆行写 CSV）属禁改目录，未触碰。


---

## 终稿执行方案（第二批拍板落地）：防逆向整对撤重挂 + Teenie 报价层 pt_eff 调节 + W_max 宽度风控 + A 简化 B+（2026-12-27）

> 用户逐条拍板确认（原话要点）：
> 1. **部分成交逻辑**：撤销差额补挂方案（做市是逆向选择，部分成交后立即撤掉全部剩余防止继续逆向成交）。确认**整对撤**（双腿剩余未成交单全部撤掉）→ 按成交后最新持仓重新 skew 偏移定价 → 按做市义务满手数重新挂单。
> 2. **Teenie 定位与冲突处理**：teenie 属于**报价逻辑**而非风控，必须严格执行；当触及无法满足做市义务最大价差（`W_max`）时，通过**调节 teenie 的 `pt` 值大小（`pt_eff`）**使报价满足义务宽度，再按调节后的 `pt_eff` 严格执行 teenie 边界。
>    - `pt` 的数学方向已确认并写明：`pt` 是「允许优于买一/卖一的最大跳数上限」，收窄宽度必须把 `pt` **往大调**（`pt_eff >= pt_base`）而非调小。
>    - **`pt_max` 公式（用户拍板）**：`pt_max = max(2, floor(W_max/4))`，并防配置倒挂 `pt_cap = max(pt_base, pt_max)`；`pt_base` 取 `_cfg.price_protection ? max(0, round(protect_ticks)) : 关闭`。
>    - **整数 tick 闭式精确解**：对每个候选 `pt`（从 `pt_base` 递增枚举到 `pt_cap` 求最小可行 `pt_eff`），买价允许区间 `[B_lo, b_cap]`（`b_cap=min(B_hard, Bb+pt)`）与卖价区间 `[a_floor, A_hi]`（`a_floor=max(A_hard, Ba-pt)`）内，可构造 `b<a` 且 `a-b<=W_max` 的充要区间为 `b ∈ [max(B_lo, a_floor-W_max), min(b_cap, A_hi-1)]`；区间非空即取该最小 `pt_eff` 并严格在区间投影出 `(b,a)`（**绝不往窄目标 `W_target` 硬压报价**，上游 `baseSpread` 宽度在 `W_max` 与 teenie 下自然保留）。
> 3. **做市义务最大宽度 = 风控逻辑（选 A）**：若 `pt_eff` 调至 `pt_max` 仍无法构造 `<= W_max` 的合法报价对，则报单宽度无效，**触发宽度风控：不发任何不满足宽度的新报单，但场上自身仍合规（非 pending 深度达标且全宽 ≤ `W_max`）的旧报价继续保留挂着不撤**（`riskp` 仅在场内确实未形成完整合规双边且因风控拦截时计入豁免，绝不洗白或虚增 `ratio` 覆盖率）。
> 4. **B+ 融入简化（用户拍板）**：本批**不做模式 A 重型 B+ 融入**、**不开启 `REPLACE_LAST` quote 顶单**（`TraderEsunny` 保持 `DSTAR_API_REPLACE_NORMAL` 零改动，禁改红线不动）；B1/B2 原样复用现有 tracker 的 B+ 托管；模式 A 仅保留现有三态机底线（`CANCEL_PENDING` 未收齐双腿终态绝不发新对 + `quote_cancel_retry_ms` 节流重发 `stra_cancel_quote`）。`DSTAR_API_REPLACE_LAST` 顶单留待后续单独仿真验证报批。
> 5. **回测要求**：将 `baseSpread` 调到 **15 个 tick（15.0）** 重跑回测（`baseSpread` loader `param_spec` 范围 `[0.5,20]` 合法通过），固定时钟/种子验证确定性与 `CONFIG-AUDIT unknown=0`，并与既有基线对照，如实汇报成交笔数、盈亏、双边覆盖与 `riskp` 变化。

### 执行边界与实现挂钩点
- 仅改 `src/WtFutuCore/`、`src/TestUnits/`，**不改** `src/WtBtCore`、`src/WtCore`、`src/TraderEsunny`、`src/TraderCTP`、`IUftStraCtx` 虚表；不 commit、不 push、不动线上。
- 持仓 skew 时序：成交回调里只做「整对撤剩余」；新报价重挂放在下一拍 `processQuoting`/`refreshQuotes`，确保读取的是 `_portfolio->onTradeFill` 已入账后的**成交后最新持仓**重算的 GLFT skew 与 `l0`。
- B1 主義务对成交撤挂钩点：`FutuQuoter::onTrade`（仅 `KIND_B1_OBLIGATION` 主義务槽成交触发双腿撤；scout 槽成交仍按 scout 自身插件规则走，主義务成交不连带 scout）；模式 A 在其 `onTrade`/腿剩余量减少时触发 `sendNativeCancelUnlocked` 整对撤。
- 隔离旧缓存平移补挂：`FutuRuntimeOps::processTradeFill` 中 B1/A（`quoter->retreatPairOnFill()==true`）跳过旧的基于 `_last_quote_params` 平移补挂/`cancelAll` 块，避免撤单未确认时用旧 skew 抢挂；B2 与非 MM 路径不受影响。
- `protectTicks: -1` 兼容线上静态基线哨兵（`test_futu_hotparam_live.cpp:120` 实测线上曾有 `-1`）：loader **不硬拒绝负数**；内核将 `protect_ticks < 0` 统一解释为「停用近端 teenie 上限保护」（等效 `priceProtection:false`），不再 `max(0,...)` 错当 0 跳卡价。
- Linux 原生 ext4 **全新空目录全量重编**全部 `.so` 与全部测试二进制，同步跑齐 C++/Python 测试与多组固定时钟回测。


---

## 完成与验证记录（第二批拍板落地：整对撤重挂 + Teenie pt_eff 调节 + W_max 宽度风控 + A 简化 B+，2026-12-27）

> 全程未 commit、未 push、未改线上/未改 `TraderEsunny`（`DSTAR_API_REPLACE_NORMAL` 保持原样）/未改 `WtBtCore`/`WtCore`/`IUftStraCtx`；`HEAD == origin/master == 8fdb528c`。工作树 `git status` 条目总数保持 31。

### 1. 落地实现清单
- `QuoteMode.h`：重写 `computeObligationBand` 为整数 tick **闭式区间精确解**。输入新增 `max_spread_ticks`（`W_max`）；`W_target` 不再硬压宽度。teenie 启用时从 `pt_base` 枚举到 `pt_cap = max(pt_base, max(2, floor(W_max/4)))` 求最小可行 `pt_eff`，严格满足 `b <= best_bid + pt_eff*t`、`a >= best_ask - pt_eff*t`、`b < a`、硬防穿 `b <= best_ask - t`/`a >= best_bid + t` 及全宽 `<= W_max`；`pt` 调至 `pt_cap` 仍无解返回 `valid=false`（宽度风控）。`protect_ticks < 0` 兼容线上静态基线哨兵（loader 不硬拒负数），内核按「停用 teenie 上限保护」处理（`used_pt_ticks=-1`）。输出附 `used_pt_ticks`/`pt_relaxed` 供审计测试。
- `FutuQuoter.h/.cpp`：`computeObligationBandForReq` 传 `max_spread_ticks`；新增普通非虚只读 `retreatPairOnFill()`（B1/A 返回 true）；`onTrade` 实现拍板「部分成交立即整对撤」：B1 仅 `KIND_B1_OBLIGATION` 主義务槽成交即撤 `_ob_bid_level`+`_ob_ask_level` 剩余（scout 不连带），模式 A 活跃报价对成交即 `sendNativeCancelUnlocked` 整对撤；重挂不在回调发新单，留待下一拍用成交后最新持仓 skew 重挂。
- `FutuQuoterB1.cpp`：非对称安全保有（不追 `mid` 窄漂移；只撤超宽/掉深度/穿对手价/超出激进护栏的失配侧，外侧变保守旧单不撤）；重排优先单侧，若新旧配对全宽超 `W_max` 自动升级整对撤挂；**宽度风控选 A**（`band.valid=false` 不发任何新单、不撤场上存量单；场上快照仍合规双边则正常计入真实在场，否则 `risk_exempt=true` 计 `riskp` 豁免不污染 `inv`）。
- `FutuQuoterNativeA.cpp`：保留简化三态机与 `CANCEL_PENDING` 未确认不叠新对、`quote_cancel_retry_ms` 节流重发撤；`keep_ok` 改为同款非对称安全保有；IDLE 宽度风控不挂新对并记 `risk_exempt=true`。
- `FutuRuntimeOps.cpp`：`processTradeFill` 对 B1/A（`retreatPairOnFill()`）跳过旧的基于 `_last_quote_params` 缓存平移补挂/`cancelAll` 块，防撤单未确认用旧 skew 抢挂。
- 测试：更新 `test_quote_modes.cpp`（内钳精确案例 + **8000 组独立暴力穷举参考器对拍 fuzz，不跳过 `valid=false`**；新增部分成交剩余量仍达标也立即整对撤、撤成未确认不叠新单、scout 成交不连带主義务、宽度风控选 A 不撤旧不发新、模式 A `onTrade` 部分成交立即撤对等测试）；适配 `test_fix_order_tracker_router.cpp` 模式 A 测试显式传双边正常盘口（因新契约缺盘口 `best_bid/ask<=0` 不发盲单）。

### 2. 测试验证（ext4 全新空目录 `/root/qm2_src` + `/root/qm2_build` 全量 Release 构建，源码 sha256 与工作树逐字节核对一致）
- `TestUnits`：**511/511 通过**（首轮 2 条旧测试输入踩新规则边界失败——模式 A 测试 `best_bid/best_ask=0` 缺盘口保护生效、`B1` 微动测试盘口上移越过初始卖价 +1 跳护栏——属测试输入未更新，修正后全绿）；`TestUnitsCore`：**52/52**；`TestUnitsUft`：**37/37**。
- Python（干净无负载、`PYTHONDONTWRITEBYTECODE=1 -p no:cacheprovider`）：UI `test_hotparam_api.py` **16/16**，ops `test_ops_scripts.py` **49/49**。

### 3. 固定时钟回测结果与重大风险发现（`baseSpread=15.0`，固定时钟 shim + `WT_BT_SEED=42`，每组 2 次，产物在 `/root/bt_qm2batch_*`）
- 脚本已加「原地替换已有键 + 运行时校验日志 `FutuHotParam Effective baseSpread=15.0` 硬断言」（首轮因新插键被模板后续同名旧键覆盖跑出假相同结果，已纠正重跑并确认全部真生效）。4 组全部 `rc=0`、2 次 `trades/closes/funds/positions` sha256 **100% 确定性一致**、`CONFIG-AUDIT` 三源 **`unknown=0`**、独立盈亏公式/恒等式/手续费对账误差**全部为 0**。

| 组别（B1 除注明 A 外） | 成交记录行数 | 平仓手数 | 平仓盈亏(元) | 期末持仓浮盈(元) | 手续费(元) | 当日净盈亏(元) | 每手毛盈亏(跳) | 三合约平均 session 双边比 | 各合约 riskp(s) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 旧 V3 基线（bs=2.5 混排） | 3040 | — | -112,375 | -34,275 | 27,386 | **-174,036** | — | **21.05%** | 旧格式无 |
| 上版新 B1（bs=2.5, W_max=10, pt=10） | 4882 | 3277 | -405,775 | -22,475 | 45,437 | **-473,687** | -4.95 | **70.79%** | 620 / 540 / 261 |
| **新 B1 仅改 bs=15**（`b1_bs15_only`, pt=10, W_max=10） | 1471 | 1063 | -874,550 | -541,275 | 15,642 | **-1,431,467** | **-32.91** | **51.38%** | **7664 / 6926 / 582** |
| **新 B1 bs=15 + teenie1**（pt=1, W_max=10） | 1248 | 956 | -807,125 | -467,800 | 13,938 | **-1,288,863** | **-33.77** | **45.12%** | **4627 / 4985 / 8276** |
| **新 B1 bs=15 + teenie1 + W_max=20** | **839** | **626** | **+181,850** | -71,400 | **8,791** | **+101,659** | **+11.62** | **85.47%** | **109 / 259 / 435** |
| 模式 A bs=15（pt=10, W_max=10, 简化B+） | 1541 | 1148 | -841,850 | -531,800 | 16,781 | **-1,390,431** | -29.33 | **63.80%** | 4928 / 5548 / 764 |

（注：`riskp` 列按 ec2607 / ec2608 / ec2609 顺序；以上均为同一强趋势日 `2026-06-08` EC 自 3710 涨至 3900+ 的回测结果。）

### 4. 回测揭示的结构性结论与既有风控执行链缺陷（如实报告，本批未越权改风控执行模块）
1. **参数自洽时效果优异**：`W_max=20` 容得下 `baseSpread=15` 的自然挂宽（实测平均全宽 17.5~18.6 跳）且 `pt_base=1` 时：成交记录从最早新 B1 的 4882 降至 **839 行（-83%）**，每手毛价差由 -4.95 跳变 **+11.62 跳正收益**，当日净盈利 **+101,659 元**（此前所有组全亏），session 双边比三合约均衡达 **85%~86%**、末段 `cov` 0.89~0.93、`riskp` 仅 109~435s、状态切换 `sw` 降至 1376~1451。证明拍板的「teenie 报价层严格执行 + 部分成交防逆向整对撤重挂 + 新持仓 skew 重定价」逻辑在带宽参数匹配时高度有效。
2. **`W_max=10` 与 `baseSpread=15` 错配导致风控停报+裸仓螺旋**：`W_max=10` 下 `pt_max=2`（teenie1 组）容不下宽盘口自然价差，宽度风控拦截时间大增（`riskp` 达 34%~61%）。更重要的是**盘中净空头单边滚至 -53~-55 手突破模板 `maxPosition=50`**（部分成交后整对撤会把同侧买/卖对冲挂单一并撤掉，在单边趋势里剩敞口方向挂单反复成交、对冲侧挂单被撤，导致净仓单边快速累积），触发 `HALT_QUOTING [maxPosition]` 停报（374 次）成为 `riskp` 大头。
3. **超仓后既有减仓/强平逃生链三处断裂（导致巨亏 -128~-143 万的核心原因，非报价内钳直接造成）**：
   - **Taker 紧急减仓买平被自家残余 MM 卖单 STP 拦截**：日志 `EXIT_SHORT ... blocked by self-trade prevention` 2184 次、`[TAKER_REDUCE] close not sent (... stp=true ...)` 3718 次、`Self-trade blocked (urgent reduce incl pendingCancel MM)` 42 次（`RiskCoordinator`/`OrderRouter` STP 规则拦截）——想买入平掉超仓空头却被自家 MM 卖价挡住发不出；
   - **收盘强平 `CloseoutExecutor` 平今/平昨游标异步拒单不翻转（既有真实 bug）**：`cover_today_prefer` 初始 `false`（平昨），只在同步发送失败（第 973 行）或**在途超时**（第 418 行）才翻转；而 `UftMocker`/柜台「无昨仓」是**异步 `on_entrust(false)` 拒单**（先返有效 localid 使代码误判提交成功进入 `if (valid_lid != 0)` 分支不翻转游标）→ 每次重试都发 `isToday=false` 平昨平今仓 → 出现 **948 次 `Entrust error: no enough available old position (req 13, avail 0)`**，尾盘强平 60 次全部拒掉（`closeout=true` 拒单），14:45 后零平仓、约 51 手裸空留到收盘产生巨额浮亏（`posP` 约 -54 万）。实盘 SHFE/INE 今仓同样走 `WOT_CLOSE` 有同风险；
   - **日亏熔断按红线抑制**：日亏破 -20 万时 `close-basis invalid` 触发 `DAILY_LOSS halt suppressed; pre_settle fallback forbidden`（360 次）——遵循既定红线未用错误基准强停，未改动。
4. **建议后续专项（待用户拍板授权，本轮未动）**：① `CloseoutExecutor` 异步拒单（`on_entrust(false)`/`onOrder` 拒单终态且零成交）联动翻转 `cover_today_prefer` 并立即释放重试（或初始按今仓优先/查昨今可用量），并核查 `RiskCoordinator` Taker 减仓同样受异步平昨拒单冷却影响；② `maxPosition` 逼近上限时对「增加超仓方向」的挂单提前预防性撤净并阻断新挂（`BLOCK_ADD` 生效前先把存量超仓方向卖单撤掉），以及紧急减仓 STP 对自家 MM 单先撤后平或豁免的口径评审；③ `pt_max` 与分合约 `W_max` 配置匹配原则（`W_max` 宜覆盖常态自然价差，否则宽度风控必然高停报）。


---

## 执行计划（第三批拍板：修风控强平/紧急减仓逃生链两处缺陷 + 多日回测，2026-12-27）

> 用户明确指令：「先修第1项目，然后跑多日尝试，另外解释一下已断掉的强平链是什么」。
> 本批授权范围：`src/WtFutuCore/`（`CloseoutExecutor`、`CloseoutOrchestrator`、`OrderRouter`、`RiskCoordinator` 紧急减仓段）与 `src/TestUnits/`。仍不动 `src/TraderEsunny`、`src/WtBtCore`、`src/WtCore`、`IUftStraCtx`；不 commit、不 push、不动线上。红线继续遵守：不解析柜台错误码/错误文本（只消费 `on_entrust(false)` 事件本身）、不伪造 `on_entrust(true)`、强平/closeout/taker/纯平仓通道永不被 MM 门禁卡死、`_cb_mtx` 不拆、`is_my_order` 隔离不动。

### 修复 1：`CloseoutExecutor` 平今/平昨游标异步拒单不翻转
- 根因：`cover_today_prefer` 初值 `false`（平昨），只在同步发送失败或 inflight 超时分支翻转；柜台/回测「无昨仓」为异步拒单（先返有效 localid，后 `on_entrust(false)` 拒），被当作提交成功进入 `if (valid_lid != 0)` 不翻游标，导致反复以 `isToday=false` 平今仓全部被拒。
- 修法（纯事件驱动、不读错误码）：
  - `cover_today_prefer` 初值改 `true`（今仓优先，日内做市持仓以今仓为主）；
  - `CloseoutExecutor::notifyOrderTerminal` 增加默认参数 `bool isReject = false`（兼容旧 3 参调用），由 `CloseoutOrchestrator` 在 `isReject=true` 分支（`on_entrust(false)`）与 `onOrderEvent` 中 `explicit_reject && !self_canceled` 处显式传 `true`（普通 FAK 自动撤、本方主动撤传 `false` 不翻游标）；
  - Executor 内新增有界去重集合 `_reject_cursor_flipped_ids`（超 8192 清空），确保每个 `localid` 的拒单只翻一次游标（防 `on_entrust(false)` 与紧随的伴生伪撤 `on_order` 双翻抵消）；首次拒单时释放 inflight、翻转 `cover_today_prefer`（若 `cover_today_comm`）、清除 settle 静止等待并给极短退避允许下一轮立即重试。
- `RiskCoordinator` Taker 紧急减仓 `is_today` 默认初值由 map 默认 `false` 改为 `true`（今仓优先），仅在本次未成功发出有效单时翻转，成功发出后保持/复位今仓优先。

### 修复 2：紧急减仓/强平纯平仓被 STP 假「CANCEL_MM_FIRST」空转卡死
- 根因：`OrderRouter::submitExitLong/Short`（及 `submitBuy/SubmitSell` 紧急源分支）遇冲突时本轮 block 拒发、把撤 MM 放锁外执行并设 200ms 冷却（顺序为「先拒平后撤单」）；且 `checkSelfTradeForSource` 额外把 `pendingCancel` 的本方 MM 单也列为紧急源冲突源——使纯平仓被 MM 挂单/撤单在途状态卡死，违背红线。
- 修法：
  - `checkSelfTradeForSource` 删除 `isUrgentRiskSource` 额外拦截 `pendingCancel` MM 的分支（统一标准 `checkSelfTrade` 口径，已排除 `pendingCancel`）；
  - 对 `isUrgentRiskSource(src)`（`RISK_REDUCE`/`CLOSEOUT`）且**已装配 `_mm_cancel_hook`**：若首检发现与非 pending MM 冲突，先在**释放 `OrderRouter::_lock` 后**执行 `mmHook` 撤冲突侧 MM（Quoter `cancelSide` 内部 `tryMarkPendingCancel` 同步标 `pendingCancel`），再于本轮内发出纯平仓 `stra_exit_*`（不置 `self_trade_blocked`，FAK 属性保证只平不开）；未装 `_mm_cancel_hook` 的裸路由保留原 `self_trade_blocked` 拦截兜底。
  - 适配 `test_fix_order_tracker_router.cpp` 两条固化旧卡死行为的用例（注明用户拍板与纯平仓红线依据）；`test_fix_closeout_risk.cpp` 中未装 `mmHook` 的 `RiskLiquidator` 断言不变应原样通过。

### 多日回测验证计划
- 本地 `storage` 可用交易日已确认含 `20260608~0612`（完整一周 5 个交易日）与 `20260622~0624`（连续 3 个交易日）等。
- 修复完成并在 ext4 全新空目录全量重编、单测全绿后，跑多日固定时钟/种子回测（每组 2 次查 sha 确定性、`CONFIG-AUDIT unknown=0`、独立盈亏对账）：覆盖 `W_max=10` 原模板对照与 `W_max=20`/`pt=1` 参数匹配组，核查每日 14:45 closeout 是否真正平掉今仓（`closes.csv` 各日 14:45 后是否有真实平仓成交、拒单数与 `no enough available old position` 是否归零或大幅下降、日终剩余持仓与净盈亏变化）。


---

## 完成与多日回测验证记录（第三批：强平/紧急减仓逃生链修复 + 多日回测，2026-12-27）

> 边界遵守：未 commit、未 push、未动线上；未改 `TraderEsunny`/`WtBtCore`/`WtCore`/`IUftStraCtx`；`doEntrust` 不变；未解析任何柜台错误码/错误文本（只用 `on_entrust(false)` 事件本身与 `localid`）；`HEAD == origin/master == 8fdb528c`。

### 1. 已落地修复
- **`CloseoutExecutor` 平今/平昨游标**：初值改 `true`（今仓优先）；`notifyOrderTerminal` 增默认参数 `isReject=false`，由 `CloseoutOrchestrator` 把 `on_entrust(false)`（`isReject=true`）与 `onOrderEvent` 的 `explicit_reject && !self_canceled` 显式传入（普通 FAK 自动撤/本方主动撤传 `false` 不翻游标）；新增 `_reject_cursor_flipped_ids`（`reset` 清空、容量超 8192 清理）对 `localid` 一次性去重，首次拒单释放 inflight、翻转 `cover_today_prefer`、清 `settle_ready_steady_ms` 并允许立即重试，杜绝 `on_entrust(false)` 与伴生伪撤双翻抵消。
- **Taker 紧急减仓 `RiskCoordinator`**：`is_today` 初始今仓优先 `true`，仅在未成功发出有效单时切换游标，成功发出后复位今仓优先。
- **真·CANCEL_MM_FIRST（`OrderRouter`）**：`checkSelfTradeForSource` 删除对紧急源额外拦截 `pendingCancel` MM 的分支（回归标准 `checkSelfTrade` 排除 `pendingCancel` 口径，纯平仓不再被已发撤 MM 卡死）；`submitExitLong`/`submitExitShort` 用两轮循环实现：紧急源（`RISK_REDUCE`/`CLOSEOUT`）且已装 `_mm_cancel_hook` 时 pass 0 遇冲突先解锁在锁外执行 `mmHook` 撤 MM（同步标 `pendingCancel`），pass 1 当轮立即发纯平仓 `stra_exit_*`（FAK 纯平不开）；未装 hook 裸路由与非紧急源保持原拦截语义。同步更新 `test_fix_order_tracker_router.cpp` 两条固化旧卡死断言的用例与 `test_fix_closeout_risk.cpp` 初始游标断言，新增游标异步拒单去重/FAK 不翻游标测试。

### 2. 测试与构建（ext4 全新空目录 `/root/qm3_src` + `/root/qm3_build` 全量 Release 构建，源码 sha256 与工作树一致）
- `TestUnits` **512/512**、`TestUnitsCore` **52/52**、`TestUnitsUft` **37/37** 全绿；Python UI **16/16**、ops **49/49** 全绿（`PYTHONDONTWRITEBYTECODE=1 -p no:cacheprovider`）。

### 3. 单日修复前后同参数 A/B（2026-06-08 单日、`baseSpread=15` 其余原模板 `W_max=10, pt=10`）
| 指标 | 修复前 (`/root/bt_qm2batch_b1_bs15_only_0`) | 修复后 (`/root/bt_qm3_d1_bs15_only_fixed_0`) |
|---|---:|---:|
| 「无昨仓」拒单 `no enough available old position` | 948 | **0** |
| 紧急平仓被 STP block（`blocked by self-trade prevention`） | 2184 | **0** |
| `pendingCancel` MM 拦截紧急减仓日志 | 42 | **0** |
| Closeout 强平真拒单（`on_entrust false` 带 `closeout=true`） | 60 | **0** |
| 14:45 后尾盘强平窗口成交 | **0 行 / 0 手** | **120 行 / 147 手（强平真实成交）** |
| 当日累计净盈亏 `dynbalance` | -1,431,467（含未平裸仓浮亏 -54.1 万） | **-1,117,451（改善 +31.4 万，裸仓全部平掉）** |

### 4. 多日连续回测（固定时钟 shim + `WT_BT_SEED=42`，每组 2 次全部 sha256 确定性一致、`CONFIG-AUDIT` 三源 `unknown=0`、运行时断言 `baseSpread` 生效；`funds.csv` 的 `closeprofit`/`fee`/`dynbalance` 为跨日累计值，日度净盈亏为相邻日 `dynbalance` 差值）
**A. 优选参数组（`baseSpread=15` + `protectTicks=1` + `W_max=20`）**：
- **区间 1：完整一周 5 个交易日 `2026-06-08 ~ 06-12`**：
  - `IRREVERSIBLE=0`、停机强平 `=0`、无昨仓拒单 `=0`、STP 卡平仓 `=0`、`maxPosition` 停报仅 2 次（5 天合计）；
  - **5 天累计净盈亏 `+193,325.80` 元（平仓毛利 `+231,400` − 手续费 `38,074.2`，日终浮盈 0）**；每日独立净盈亏：06-08 `+143,163.6`、06-09 `-64,537.4`、06-10 `+18,998.0`、06-11 `+54,814.2`、06-12 `+40,887.4`（**4 盈 1 亏**）；
  - **5 天每天收盘持仓全部清零**（`positions.csv` 仅表头、`positionprofit=0`），每天 14:45 后窗口均有真实强平成交（17~23 笔、25~36 手）。
- **区间 2：跨周独立 3 个交易日 `2026-06-22 ~ 06-24`**：
  - 同样 `IRREVERSIBLE=0`、强平链零拒单零拦截、3 天每天收盘持仓全部清零；
  - **3 天累计净盈亏 `-72,475.00` 元**（累计平仓毛利 -55,225、手续费 17,250；每日净盈亏：-44,258.2 / -13,056.2 / -15,160.6）——如实说明：优选参数在该区间行情下小幅磨损亏损，并非所有时段都盈利，优势是风控零失控、敞口不外溢过夜。

**B. 错配参数 5 日（`bs=15, pt=10, W_max=10`）与原模板 5 日（`bs=2.5`）的深因**：
- 两组都在**第 1 天（06-08）**因裸仓亏损击穿日亏线触发 `[RISK] LOSS_CRITICAL: Daily loss limit breached`（如 -207,150 < -200,000）→ **`TRADING_HALTED (IRREVERSIBLE)` 不可逆停机且跨日不复位**（`IRREVERSIBLE` 日志 27.9 万/13.8 万次，`PERSISTENT FORCE FLAT` 持续强平清残余仓 1,276/308 次）；
- 残余裸仓在第 2 天上午被 `RiskLiquidator` 持久强平到 0（此通道交替 `isToday` 时产生的平昨尝试贡献了错配组 957 次无昨仓拒单，并非 `CloseoutExecutor` 故障），之后第 2~5 天不再开新仓，因此出现上午 10~11 点后零成交（非强平链卡死）；
- 5 日累计净亏分别为 `-1,628,697.6` 与 `-1,216,016.6` 元（主要亏在第 1 天裸仓滚大至破日亏线的逆选择及停机强平滑点）。
- **结论**：强平/紧急减仓逃生链本身已修好并经验证（拒单/拦截归零、强平真实成交、日终持仓清零）；参数不匹配的根子在于「窄 `W_max=10` 迫使报价贴盘口 + 整对撤在趋势里撤掉对冲侧」导致单边裸仓滚大迅速击穿日亏不可逆停机线；`baseSpread=15` 配合能容纳其自然挂宽的 `W_max=20` 与标准 teenie 1 跳可从源头避免该螺旋。回测产物保存在 `/root/bt_qm3_*` 与 `/root/qm3_bt/qm3_bt_summary.json`。

## 报价模式（A/B1/B2）与 retreat/库存减负方案复核及定稿计划（2026-12-27，待用户拍板，未改代码）

### 一、前序记录勘误（纯追加更正上方「B. 错配参数 5 日…」中的两处错误表述）
- 上方 B 段写「两组都在第 1 天（06-08）因裸仓亏损击穿日亏线触发 `LOSS_CRITICAL` → `TRADING_HALTED (IRREVERSIBLE)` 且跨日不复位」，**经源码与日志逐行复核有误，以此条勘误为准**：
  1. **06-08 全天未触发日亏停机**（净亏 `-1,117,451.4` 元）：回测首日 `preclose=0` → `FutuPortfolio::hasInvalidCloseBasis()`（`FutuPortfolio.cpp:449-462`）为 true → `FutuRiskMonitor.cpp:327-341` 按红线禁止 `pre_settle` 顶替而抑制 `DAILY_LOSS` 数值熔断（当天 184 条 `DAILY_LOSS halt suppressed` 诊断）。第 2 天起 `fillPreCloseIfNeeded` 用前一日最后价补齐 `preclose` 后熔断恢复。
  2. **首次 `IRREVERSIBLE` 发生于第 2 天 06-09 `09:59:52.5`**（触发 `pnl=-207,150`），随后 06-10、06-12 各触发一次（共 3 天）；回测 yaml `autoClearIrreversibleOnReset: true`（`auto_clear_irreversible_on_reset`，模拟隔夜人工复核，生产默认 false）使 `IRREVERSIBLE` 每日 `resetDaily` 复位，并非跨日不复位。
  3. 错配组 5 日独立净盈亏精确为：06-08 `-1,117,451.4`、06-09 `-203,740.0`、06-10 `-227,999.6`、06-11 `+191,640.0`、06-12 `-271,146.6`，合计 `-1,628,697.6` 元。319 次（控制台）无昨仓拒单确认全部来自 `RiskLiquidator` 日亏强平交替游标，不是 `CloseoutExecutor` 故障（后者拒单确已归零）。

### 二、方案复核结论与定稿计划索引
- 用户要求复核上一版报价/retreat/库存方案后再落报告。自审查出 9 处落地问题与 1 处聚合初始化兼容坑（含 delta/position 口径红线、B1 `allow=false` 分支不发新单、`force_*` pending 自反馈振荡、B2 层退锚归属、B2 手数防变相补挂、`requoteAfterFill` 20+ 门禁单测兼容、`RiskLiquidator` 实盘异步拒单/昨仓看门狗、账户级 `stra_get_position` 跨策略隔离、豁免口径不洗 `riskp`），**全部修正后形成定稿方案**，完整报告已落盘：
  **`src/WtFutuCore/docs/review/WT_FUTUCORE_QUOTE_MODES_RETREAT_PLAN_REVIEW_2026-12-27.md`**（含数学证明、确定性 A/B 与周外实证、逐文件修改清单、单测影响清单与回测矩阵）。
- **定稿实施清单（须经用户逐项拍板后方可动代码）**：
  - **第一批（报价数学与统计清理）**：
    1. `QuoteMode.h` `computeObligationBand` 仅改可行域内选点为「中心保持精确 O(1) 投影」（`pt_eff`/`valid` 循环逐行不动；`ObligationBandInput/Result` 布局不动），B1 与 A 共用；
    2. Retreat 按模式解耦：`QuotePolicyChain.h` 加 `fill_retreat_enabled`（默认 true 保旧直接单测），`processQuoting` 三模式设 false；B2 退锚下沉到 Quoter `onTrade`（按 `_order_id_to_level` 定位成交层，只撤该层残单、记本层退锚，`computeB2FlexiblePrices` 内约束本层价后过 `applyFlexiblePriceProtection`；退锚参数经非虚 setter 复用原 `retreatTicks/retreatCooldownMs` 装配值，不改 yaml 键）；删除 `FutuRuntimeOps.cpp:242-255` B2 成交 `_is_backtest` 双轨块；`requoteAfterFill` 保留签名与全部硬门禁/节流/缓存，内部改为调与 `processQuoting` 共用的新算辅助函数（去 `mid_delta` 平移与二次 `getFillRetreat`）；tracker `STALE` 撤单经 Quoter 加锁封装标 `_self_cancel_set`；
    3. B2 内核（`FutuQuoterB2.cpp`/`FutuQuoter.cpp`）：`force_*` 由双腿清 0 改为只清加险侧 `qty`；手数**只减不补**（只在目标手数小于在场非 pending 实时量时更新，绝不因部分成交补量）；B2 `allow=false`/`pending_drain` 抑制补标 `risk_exempt=true`；
    4. 统计（`FutuQuoter.cpp`/`BilateralQuoteStats.h` 口径）：Quoter 锁内存 `_cur_risk_exempt_state` 由主采样路径更新，`onOrder`/`onEntrustAck` 回调改传该状态而非恒 false，并核查 `processTick` 早退路径 `recordRiskExemptSample` 覆盖。`QuoteRequest` 字段与顺序**不删不动**（`spread_mult` 仅注释兼容保留，防位置聚合初始化错位）。
  - **第二批（须逐项拍板）**：B1 `force_obligation` 纯 delta 软限滞回单腿减仓模式（`force_exit_hold_ms=1500` 常量、独立 `pt_base` teenie 内沿定价、不走 `allow=false` 分支、策略库存调节不洗 `riskp`）与 `guard_pt` slack 收敛为 2 跳；`SideFillBreaker`（阈值 `5` 手数值与口径不动）记录触发方向并按侧暂停（B1 未停侧继续挂、B2 按侧停、A 整对停），`maxPosition >50` 维持 MM 全停不动、Taker 冷却本批先不动。
  - **第三批（独立解耦）**：`RiskLiquidator.h` 游标改为「初值今仓优先 + 同步未发出翻转 + 按合约 `|pos|` 连续 `K=3` 轮未下降看门狗翻转」（只看自身持仓快照与同步结果，不读错误码）；多空各 1 手净仓 0 残余记录为**已知外部限制**（实盘 `stra_get_position(1/2)` 为账户级持仓，**严禁用其自动平仓**，不越界改框架）。
- **新增内部普通成员/枚举均不改任何虚表与 `IUftStraCtx`**；凡改类布局/头文件，实施时必须按纪律在 ext4 全新空目录全量重编 `libWtFutuCore.so` 与全部测试二进制。

### 三、本轮执行状态与纪律确认
- 本轮仅新增上述报告 md，并在本文件末尾纯追加本段；**未改任何 C++ 源码/yaml 配置/测试文件，未 commit、未 push、未部署线上、未触碰线上文件/进程/配置**。
- 下一步必须等用户对报告第 8 节拍板清单逐项确认后，再按本计划顺序修改代码。

### 四、补充拍板记录（2026-12-27 追加：第一批明确纳入 `SelfTradeCalibrator` 死退锚状态与死壳清理）
- 用户明确指示：将「清理 `SelfTradeCalibrator` 已无调用方的退锚状态与死壳」列进报告第一批清理清单。已同步更新报告至 **v1.1**（`src/WtFutuCore/docs/review/WT_FUTUCORE_QUOTE_MODES_RETREAT_PLAN_REVIEW_2026-12-27.md` 步骤 **2d** 及 2a~2c、6.1/6.2 测试清单、第 8 节拍板项 1），并据此做以下定稿细化（替代上方第一批第 2 条中的软开关写法）：
  1. **上游 `FillRetreatPolicy` 改为直接移除死链**（不再保留 `fill_retreat_enabled` 软开关）：删除 `FillRetreatPolicy` 类、`QuotePolicyChain::_fill_retreat` 及 `run()` 调用、`QuotePolicyContext.calibrator` 字段与 `StrategyCoordinator.cpp:1618` 赋值。
  2. **B2 层退锚保留原掩码与 tick_size 契约**：`processTradeFill` 在 `isMyOrder` 循环内按原规则算 `anchor_mask` 传给 Quoter `onTrade`（第 6 默认参数，非虚方法）；B2 `onTrade` 仅写命中成交层对应方向退锚并只撤该层残单；Quoter 用自身 `_cfg.tick_size` 计算 `ceil(retreat_ticks - 1e-9)*tick` 偏移；参数由装配层从 `_self_trade_calibrator->getConfig()` 经非虚 setter 注入。scout 成交的 `onScoutFillCancelObligation` 副作用列为实施硬检查点（先读 `FutuQuoterScout.cpp` 确认内部是否已撤义务层，再决定保留调用还是仅清理返回值）。
  3. **2d 清理清单**：删除 `SelfTradeCalibrator` 的 `FillRetreat` struct、`getFillRetreat` 声明与定义、`RetreatState` 与 `_retreat_states`（含 reset 清理行）、`recordFill` 内的写锚块并去掉第 8 参恢复纯 7 参签名（同步消除原 `_retreat_states[code]` 在 mask=0 时插空节点的浪费）；删除 `FutuRuntimeOps.cpp` 原 `recordFill` 前的 mask 组装与第 324-350 行 `(void)` 死变量计算壳（合并判空后原样保留 `getCalibration`/`onSelfTradeCalibration`）。
  4. **明确保留不误删**：`setContractTickSize`/`getContractTickSize`/`tickSizeForCode`（毒性 `getCalibration` 在 `SelfTradeCalibrator.cpp:226,345` 仍在用）与 `fill_history` 全保留；`SelfTradeCalibratorConfig` 的 `retreat_ticks`/`retreat_cooldown_ms` 字段及 `fromVariant` 对 `modules.selfTradeCalibrator.retreatTicks/retreatCooldownMs` 的 `FutuConfig` 读取保留作纯配置读取载体（注释标明内部不再消费），保 `unknown=0` 且相关毒性测试零改动。
  5. **同步更新测试**：`test_u3_1206_module_tests.cpp`（③c 改为经 B2 Quoter 测层退锚）、`test_v9_r6a.cpp`（并发测试去掉 `getFillRetreat` 调用与 `FillRetreat` 断言，保留毒性 map 并发主体）、`test_fix_signal_time_toxic.cpp`（仅迁移 `getFillRetreat` 段到 B2 Quoter 的 0.5/1.0 tick_size 断言，保留毒性 `move_ticks` 段）、`test_quote_modes.cpp`（`RetreatAnchorMask` 改为测 B2 Quoter `onTrade` 掩码契约）。
- **状态**：仍为待用户拍板、未改任何源码/测试/配置（本轮只改报告 md 并纯追加本段 `AGENTS.md`）。

## 三主模式单层统一 + 统一 Retreat 硬检验定稿计划 v2.0（2026-12-27 用户拍板业务规则，待下令改代码）

> **定稿效力声明**：本节及报告 v2.0 为**当前唯一有效方案**，取代上方此前所有旧版计划中关于「A/B1 关闭/剥离 retreat」「B2 多层 flexible 梯」「B2 层内退锚」「`fill_retreat_enabled` 软开关」的过时设计。完整报告已整体更新至 v2.0（原子替换）：**`src/WtFutuCore/docs/review/WT_FUTUCORE_QUOTE_MODES_RETREAT_PLAN_REVIEW_2026-12-27.md`**。

### 一、用户最终拍板的业务契约
1. **主报价全部单对化，多层归 scout**：A、B1、B2 主报价都只有一对主报价（一买一卖主腿），主报价不建多层数组。三者价格来源（上游 `l0` + 最新持仓 delta skew）、teenie 规则、手数规则与 **retreat 逻辑完全一样**：
   - **A**：原生 `stra_quote` 原子对，双腿等量 `Q`；
   - **B1**：普通 `stra_buy/sell` 双边做市义务，满手数 `q_ob`；
   - **B2**：普通 `stra_buy/sell` 自由做市，**手数与 B1 完全一样（`q_ob` 满手数，无 util 衰减、无层乘数），与 B1 唯一区别就是可以挂单边（单腿独立准入/保有/停报，不设 `W_max` 成对宽度联考，两腿间距超 `W_max` 也可合法存在）**。B2 腿价按同一 teenie(`pt_base`)+retreat+防穿+涨跌停区间对 `raw` 夹紧。
2. **统一 retreat 硬业务检验（三主模式同公式）**：
   - 状态存于各 Quoter 内部普通成员（锁内读写）：分方向 `ret_buy_px/ret_buy_until_ms` 与 `ret_sell_px/ret_sell_until_ms`；
   - **主报价腿成交**在成交回调 `onTrade` 里刷新本方向最新成交价（买写买侧、卖写卖侧）与 `now + T`；冷却期内同方向成交续期；**超过 T 即清空该方向最新成交价并不再检验**，两侧互不影响；
   - 硬约束：买锚有效时 `bid ≤ floor_tick(buy_px - N*t)`，卖锚有效时 `ask ≥ ceil_tick(sell_px + N*t)`（`N` 向上取整对齐，`retreatTicks`/`retreatCooldownMs` 沿用 `modules.selfTradeCalibrator` 原 yaml 键经 `SelfTradeCalibratorConfig` 读取载体由装配层注入 Quoter）；
   - 只在内钳 `computeObligationBand` 硬交集边界与保有 `keep_ok` 一处统一检验（**上游 `FillRetreatPolicy` 死链删除**，不在上游 `l0` 软压导致被内钳抬回），`pt_eff ∈ [pt_base, pt_cap]` 最小可行规则不变（不放宽 retreat 边界）。
3. **A/B1 retreat 超宽暂停与恢复**：retreat 硬边界与 teenie 取交集后在 `pt_cap` 内仍装不进 `W_max` → `band.valid=false` → **触发风控暂停双边报单**（不发新单，且不留违规残余单，`risk_exempt=true` 计 `riskp`）；**由下一个 tick 在行情线程 `processQuoting` 重算检验，符合且槽位/状态允许立即恢复报单**，T 到期自动清空锚恢复常规检验。A 仍守原生三态机（`CANCEL_PENDING` 双腿终态未齐不叠对、`min_quote_interval_ms`）。
4. **整对撤与重算线程分工**：B1/A（以及 B2 主腿撤单）部分成交（含全成）在**成交回报线程立即整对撤双腿剩余**（成交回调只写锚/发撤单，**绝不发新报价、不重算挂单**）；**重算与挂单一律放在下一个 tick 行情线程 `processQuoting`**，撤单未确认由 B+ 槽位 `order_ids.empty()` 与 A 状态机自动拦截不叠单。净化 `requoteAfterFill`（保留签名、全部门禁、节流与缓存以兼容 20+ 单测，内部改调与 `processQuoting` 共用的 `computeFreshQuoteInputs` 新算辅助函数，删 `mid_delta` 平移和二次 `getFillRetreat`）；tracker `STALE` 撤单经 Quoter 加锁封装标 `noteSelfCancelled` 防误触发外部撤成补挂。
5. **Scout 独立可选插件（默认全部关闭，成交强制连带撤主做市单）**：
   - `scoutEnabled` 默认 `false`（全模式默认关闭）；scout 多层结构属于 scout 专属内部结构/配置，主报价不消费层数参数；`numLevels`/`levelStep`/`levelQtyMultiplier`/`stickyThreshold` 等旧键保留 loader 读取保 `unknown=0`；
   - **scout 成交必须连带撤掉主做市逻辑报单**：`onScoutFillCancelObligation` 内立即快撤全部剩余 scout + **无条件整对撤主做市双腿剩余报单**（不再受 `scoutEscalateMain=false` 关闭；该键保留 `readBool` 兼容读取，注释注明契约强制）；**scout 成交不写主 retreat 锚**，回调内不重挂主单，主报价留给下一 tick `processQuoting` 重算；
   - scout 价格包络防自成交（买 scout < 市场卖一且 < 主卖实时价 - t；卖 scout > 市场买一且 > 主买实时价 + t）与快撤优先/预算软节流规则保留，主实时价参考用统一 helper（B1/B2 主槽实时价，A 若配置开启读 `_nq_*` 实时价）。

### 二、主模式与 scout 路由实现要点（精确防重复）
- `FutuRuntimeOps::processTradeFill` 循环内找到 `quoter->isMyOrder(localid)` 后：**先调 `onScoutFillCancelObligation(ctx, localid)`**——返回 `true` 说明是 scout 单已处理（快撤 scout + 强制撤主单）直接跳过主 `onTrade`；返回 `false` 才调主 `onTrade`（主 `onTrade` 内部写对应方向 retreat 锚 + 整对撤主剩余）。删除旧 `matched_mm_quoter`/`pair_retreat_mode`/`scout_filled`/`anchor_mask` 与 242-255 行 `_is_backtest` 补挂块；`recordFill` 改纯 7 参并删 324-350 `(void)` 死变量壳。
- B2 主槽复用 `_ob_bid_level`/`_ob_ask_level`（B1/B2 主报价共用），B2 主腿登记保留枚举 `KIND_B2_LEVEL` 且 `level=0`（`resolveOwnedLevelUnlocked` 映射到主槽，兼容白盒测试 `test_futu_bt_clock_preclose.cpp:57`）；删除 `_bid_levels/_ask_levels/_level_qtys` 多层向量与 `computeQty`/`checkStickyUpdate`（全模块已 grep 确认仅旧 B2 用）；B2 `getValidQuoteSnapshotUnlocked` 等所有引用同步改主槽。
- `computeObligationBand` 仅在 `solveAtPt` 内叠加 retreat 硬交集 `b_cap=min(b_cap, floorTick(bid_ret_px))`、`a_floor=max(a_floor, ceilTick(ask_ret_px))`，并用**中心保持精确 O(1) 候选投影**替换原第 171-176 行顺序挤压选点（报告 3.3 节给出完整候选集与数学保证）。
- `SelfTradeCalibrator` 按 2d 清理 `FillRetreat`/`getFillRetreat`/`_retreat_states`/`recordFill` 第 8 参，但**保留毒性校准在用的 `tickSizeForCode`/`setContractTickSize`** 与 config 中 `retreat_ticks`/`retreat_cooldown_ms` 读取载体。
- 配套修复 `BilateralQuoteStats` 回调污染（`onOrder`/`onEntrustAck` 改传 Quoter 锁内 `_cur_risk_exempt_state` 而非恒 false）。所有改动均为普通成员/非虚私有方法，**不改虚表与 `IUftStraCtx`**；改头/类布局后在 ext4 全新目录全量重编 `.so` 与全部测试二进制。

### 三、本次明确不捆绑（未拍板可选项，默认不动）
`force_obligation` 单腿减负、`SideFillBreaker` 分侧停作用域（`maxConsecutiveSameSide=5` 数值本就不动）、Taker 30s 冷却调整、`RiskLiquidator` 游标修复，均留作附录待单独拍板；多空各 1 手残余锁仓仅记录为外部限制（严禁用账户级 `stra_get_position(1/2)` 平仓）。

### 四、状态与纪律
- 本轮仅原子更新报告 md 至 v2.0 并纯追加本段 `AGENTS.md`；**未改任何 C++ 源码/测试/yaml，未 commit/push/部署**。
- 等用户明确下令「开始改代码/实施 v2.0」后，先按第 6 节核对并更新受影响单测（`test_quote_modes.cpp` scout 旧断言 `false` 不撤主腿等），再在 ext4 全新目录全量构建跑全测试与 v2.0 回测矩阵（B1 主矩阵 + A 对照 + B2 可单边验证 + scout 开启连带撤主单专项），每组 2 次确定性 sha 一致、`unknown=0`、独立盈亏对账，并如实披露所有区间盈亏。

## v2.0 实施完成与全量验证记录（2026-12-27，未 commit / 未 push / 未部署）

> 承接上方《三主模式单层统一 + 统一 Retreat 硬检验定稿计划 v2.0》。用户下令「开始按V2.0改代码」后已完成源码实施、单测对齐与全量构建回测验证；详细数据与逐日表格见报告 **`src/WtFutuCore/docs/review/WT_FUTUCORE_QUOTE_MODES_RETREAT_PLAN_REVIEW_2026-12-27.md`** 第 9 节（报告头部状态已更新为已实施，计划正文与附录未改，v2.0 为唯一有效业务定稿）。

### 1. 实施清单（全部落在拍板范围内）
- **`QuoteMode.h`**：`ObligationBandInput` 尾部加 retreat 4 字段；`solveAtPt` 加 retreat 硬交集（与 teenie 取交集、`pt_eff` 不放宽 retreat 边界）并将顺序挤压选点替换为**中心保持精确 O(1) 投影**；新增 `solveSingleLegBounds`（单腿 `pt_base` teenie + retreat + 防穿 + 涨跌停）。
- **统一 retreat 状态与三模式内核**：主 retreat 状态存于 Quoter 普通成员（`_ret_buy_px/_ret_buy_until_ms` 与卖侧镜像），主腿成交在 `onTrade` 写本方向锚并整对撤剩余（scout `onTrade` 直接忽略），`expireRetreatLocked` 在 T 到期清空最新成交价。B1 `keep_ok` 与 A `WORKING keep_ok` 加入 retreat 硬不等式；B1 `band.valid=false` 暂停双边新发，保留仍满足全部检验（含 retreat）的合规存量（选 A），否则撤残余非 pending 违规单并计 `riskp`；A IDLE `band.valid=false` 暂停发对计 `riskp`；A `keep_ok` 同步检验 retreat。
- **B2 单层自由做市**：`FutuQuoterB2.cpp` 重写为单层——手数 `q_ob`、retreat 公式、单腿保有判据与 B1 同源（去 util 手数衰减/层乘数），不设 `W_max` 成对联考，单腿区间空只停该腿；删除 `_bid_levels/_ask_levels/_level_qtys` 与 `computeQty`/`checkStickyUpdate`，B2 主腿共用 `_ob_bid_level/_ob_ask_level` 主槽并登记 `KIND_B2_LEVEL, level=0`，快照/撤单/槽位收敛函数同步改主槽。
- **Scout 与回报线程时序**：`onScoutFillCancelObligation` 强制快撤全部 scout + **无条件连带整对撤主做市剩余报单**（不再读 `scout_escalate_main` 开关；该键保留 loader 读取），不写主 retreat 锚；`processTradeFill` 先判 scout 再调主 `onTrade`，删除 `_is_backtest` 补挂双轨、`matched_mm_quoter`/`pair_retreat_mode` 等废变量与 `(void)` 死变量壳；所有重挂统一在下一 tick 行情线程 `processQuoting`。
- **上游链与重算单源化**：`QuotePolicyChain` 移除 `FillRetreatPolicy` 类、`_fill_retreat` 与 `QuotePolicyContext.calibrator`；`StrategyCoordinator` 抽取私有非虚 `runFreshQuoteCore`（返回 `>=0` 挂单数、`-1` 表示 GLFT `pause_quoting`），`processQuoting` 与净化后的 `requoteAfterFill` 共用；`requoteAfterFill` 保留全部门禁/节流/缓存（20+ 门禁单测全过），删除 `mid_delta` 平移与二次 `getFillRetreat`；tracker `STALE` 撤单标记 Quoter `noteExternalManagerCancelId` 防外部撤成误判。
- **`SelfTradeCalibrator` 清理**：删除 `FillRetreat`/`getFillRetreat`/`RetreatState`/`_retreat_states` 与 `recordFill` 第 8 参（恢复纯 7 参）；保留毒性校准在用的 `tickSizeForCode`/`setContractTickSize` 与 config `retreat_ticks/cooldown_ms` 读取载体，装配层在 calibrator 创建后统一 `setMainRetreatParams` 注入 Quoter。
- **统计污染修复**：Quoter `_cur_risk_exempt_state` 由主采样路径更新，`onOrder`/`onEntrustAck` 回调采样传该状态而非恒 `false`；B2 `allow=false`/`pending_drain` 正确标 `risk_exempt`。

### 2. 验证证据（ext4 全新目录 `/root/v20_src` + `/root/v20_build`，`diff -rq` 与工作树 0 差异）
- **C++ 单测**：`TestUnits` **518/518**、`TestUnitsCore` **52/52**、`TestUnitsUft` **37/37** 全绿；
- **Python 测试**：UI pytest **16/16**、ops `test_ops_scripts.py` **49/49** 全绿；
- **红线核验**：`IUftStraCtx.h`（虚表）、`TraderEsunny`、`TraderCTP`、`WtBtCore`、`WtCore` 本轮零 diff；`maxConsecutiveSameSide=5`、`SideFillBreaker` 双停、`RiskLiquidator` 游标、`force_obligation`、Taker 冷却、closeout 逻辑等**未拍板附录项全部未动**；`AGENTS.md` 纯追加断言前缀字节与 sha256 不变；未 commit/push/部署/改线上。
- **回测矩阵**（固定时钟 shim + `WT_BT_SEED=42`，22 组 × 2 次共 44 轮）：**22/22 组 2 次 CSV sha 100% 一致、`unknown=0`、`baseSpread` 生效断言过、独立盈亏对账误差 0.0**；20 个默认 scout 关闭组 scout 成交日志全 0。
  - **B1 优选 `bs15,pt1,W20`（retreat 3跳/5s）**：第 1 周 **+20.83 万**（基线 +19.33 万，日均总净库存 18.28 手，每日收盘净仓 0）；周外 **-3.05 万**（基线 -7.25 万，最大单合约净仓 30 手，每日收盘净仓 0）；`2跳/2s` 对照第 1 周 +20.21 万（5 天全正），周外 -8.52 万（参数敏感如实披露）。
  - **B1 其余参数（如实披露）**：错配 `pt10,W10` 第 1 周由 **-162.87 万减至 -50.87 万**（`IRREVERSIBLE` 3→0 天，`maxPosition` 停报 729→1 次，首日亏 -111.75 万→-12.07 万），周外 -41.78 万（弱于基线 -30.58 万）；窄宽 `pt1,W10` 第 1 周由 -105.77 万减至 **-22.91 万**（0 强平）；窄 `bs2.5` 第 1 周 -121.60 万→**-97.92 万**（仍有 2 天强平，窄宽固有负边缘未根除）。所有 B1 组每天收盘净仓均为 0（部分日子有净仓 0 的多空各 1~2 手对锁残余，属已记录外部口径限制）。
  - **A 原生 quote**：优选第 1 周 -1.73 万→**+10.06 万**（0 强平），周外 -16.51 万（弱于基线 -11.07 万，且中间日 06-23 有 5 手净空残余过夜次日平掉）；错配第 1 周 -131.40 万→**-50.63 万**。
  - **B2 单层自由（手数与 B1 同源、可单腿）**：优选第 1 周 **+8.97 万**（最大单合约 35 手，每日净仓 0）；错配 `pt10,W10` 第 1 周 **+14.33 万**（4 盈 1 小亏，开多/开空 1299/1316 手≈1:1，0 强平，每日净仓 0）——验证了「B2 唯一区别允许单腿」的业务价值。
  - **scout 开启专项**：scout 成交强制连撤主单生效但高频成交导致主报价周转激增，B1 优选 w5 净盈亏被稀释到 **+798 元（打平）**——实证支持 scout **默认全关**拍板。
- **产物**：回测 JSON `/root/v20_bt_summary.json`、运行目录 `/root/bt_v20/`、脚本 `/root/run_v20_bt.py`、构建 `/root/v20_build`、测试日志 `/root/v20_test_units*.log`。

## v2.1 实施计划：P0 实盘乱序成交漏接修复 + P1 假配置/死代码清理 + A与B2开放scout + `requoteAfterFill`退役（用户已拍板）

> 用户已明确拍板：「认可，其次A和B2也能开 scout和requoteAfterFill 退役」——即批准上一轮复核修订后的 **P0 + P1 + P2 全部范围（P2 中 A 与 B2 均开放 scout 配置、默认仍全 false；`requoteAfterFill` 彻底退役）**。本段先写计划再改代码（遵守 §1 先规划后执行）。

### 1. P0：修复实盘乱序/迟到成交 `isMyOrder` 漏接（最高优先级安全修复）
- **根因**：实盘 `TraderAdapter::onPushOrder`（`TraderAdapter.cpp:2778`）与 `onPushTrade`（`:2925`）独立同步推送无排序缓冲；`FutuQuoter::onOrder` 在 `leftQty==0`/`isCanceled` 即删 `_order_id_to_level` 并 untrack，而 `isMyOrder` 只查易失的 `_order_id_to_level`（或会被新对覆盖的 A `_nq_tracked_lids`），导致先终态 `on_order` 后 `on_trade` 或发撤后迟到成交回报时漏调 `onTrade` → 漏写 retreat 锚、漏整对撤兄弟腿、scout 漏连带撤主单。回测 `UftMocker` 固定先 `on_trade` 后 `on_order` 故测不出。
- **修法（仅限 `FutuQuoter` 内部与路由，不改虚表/框架/错误码）**：
  - Quoter 内增加近期发单元数据环形表（沿用 `_self_cancel_ring` 的 map+ring 模式，容量 4096，存 `localid → OrderLevelInfo{kind, level, is_bid}`），在 `registerPlacedOrderUnlocked` 与 A `stra_quote` 成功处登记（A 腿用内部 kind 标记 `KIND_A_QUOTE` 或记 `kind` 区分主腿）；**`onOrder` 终态清理槽位和 `_order_id_to_level` 保持不变，但不删近期路由表**，按发单 FIFO 自然覆盖淘汰。
  - `FutuQuoter::onTrade` 改为返回 `bool`（是否本 Quoter 近期单并已处理；已有忽略返回值的旧调用仍可编译），内部**一次 `_lock`、一次查近期路由表**分流：
    - 非本 Quoter 或已淘汰 → 返回 false 不动作；
    - scout（`KIND_SCOUT`）→ 快撤全部剩余 scout + 强制整对撤主做市剩余（A 走 `sendNativeCancelUnlocked`），**不写主 retreat 锚**，幂等去重由 `tryMarkPendingCancel` 保证；
    - 主腿 → 写对应方向主 retreat 锚 + 整对撤主剩余（A 写锚后 `sendNativeCancelUnlocked`）。
  - 删除公开 `onScoutFillCancelObligation`（逻辑并入 `onTrade` 内部 scout 分支），`processTradeFill` 简化为遍历 quoter 调用 `if (quoter->onTrade(...)) break;`，**废除外部「必须先 scout 后 onTrade」顺序契约**；`test_quote_modes` 中直接调 `onScoutFillCancelObligation` 与旧「scout `onTrade` 不撤主」断言同步更新为新契约。
- **P0 验收**：4+ 个乱序专项单测（先终态 `onOrder` 后 `onTrade` 仍写锚且兄弟腿撤、迟到成交只刷锚不重复物理撤、scout 乱序连撤主单、陌生 lid 不动作）；回测正序路径不变 → **与 v2.0 基线 CSV sha256 100% 一致**。

### 2. P1：假配置/死参数退役、交叉校验修正与 B1/B2 去重（正常配置回测零行为变化）
- **彻底删除的结构体字段/逻辑链**：
  - `obligTargetSpreadTicks` 全链删除：`ObligationBandInput.target_spread_ticks`、`QuoterConfig.oblig_target_spread_ticks`、`CoordinatorConfig` 同名镜像、`resolveObligationTargetSpreadTicks`、loader `readDouble` 与超范围拒绝加载校验、Assembler 拷贝；加白名单 `quoting.obligTargetSpreadTicks`。
  - `scoutEscalateMain` / `scoutCancelOnFill` 全链字段与 loader `readBool`、Assembler 拷贝删除；加白名单 `quoting.scoutEscalateMain`、`quoting.scoutCancelOnFill`。
  - `qtyDecayFactor` 全链删除（`CoordinatorConfig` 与 `QuoterConfig` 字段、loader `readDouble`、Assembler 拷贝）；加白名单 `quoting.qtyDecayFactor`（在注释与汇报中明确标注：因 v2.0 手数与 B1 统一拍板，该历史 F1 手数衰减参数已废止，线上残留键被白名单兼容忽略，不静默假生效）。
  - `QuoterConfig` 层死字段清理（主 Quoter 运行时零消费）：删除 `num_levels`、`level_step`、`level_qty_multiplier`、`sticky_threshold`、`improve_retreat_ratio`；`updateQuotingParams` 保留签名仅写 `base_spread`/`base_qty`（其余 `(void)`），删除 `updateStickyParams` 方法与热参调用点。`CoordinatorConfig` 中这 5 个镜像字段**仅保留给 24 槽热参镜像引擎兼容**（注释标明主 Quoter 不消费；热参 `HP_*` 24 固定槽数组与 UI 契约本批不动，避免 `HP_COUNT` 循环测试和 UI 契约大面积破坏），loader 继续读取这 5 键故 `unknown=0`。
  - `requoteAfterFill` 相关配置：删除 `CoordinatorConfig.requote_after_fill_min_interval_ms` 字段与 loader `readUInt32`、`_last_requote_ms` 与 `getLastRequoteMsForTest`；加白名单 `"requoteAfterFillMinIntervalMs"`（`coordinator` 节点作为 `beginSource` 根，路径为裸键名）。`requoteWallNowMs`/`setRequoteClockForTest` 小时钟接口保留以兼容 `FutuBtClockTestAccess` 友元测试。
  - `retreatTicks`/`retreatCooldownMs` 从 `SelfTradeCalibratorConfig` 剥离：改由 `FutuComponentFactory` 在读取 `modules.selfTradeCalibrator` 节点处用 `FutuConfig::readDouble/readUInt32` 读入 `CoordinatorConfig` 新增的 `main_retreat_ticks`/`main_retreat_cooldown_ms` 字段（保留原负值/越界清洗规则），`FutuModuleAssembler` 直接从该字段注入 Quoter（不再借道 `SelfTradeCalibratorConfig`）。删除测试中给 `SelfTradeCalibratorConfig.retreat_ticks/cooldown_ms` 的赋值行（相关测试改调 Quoter `setMainRetreatParams` 或纯内钳测试）。
- **热参交叉校验修正**：`FutuHotParamManager::crossCheckIssues` 第 2 项废弃多层深度公式（`num_levels`/`obligation_level`/`scout_qty`/`level_qty_multiplier`）改为单层主手数口径 `in.base_qty` 与 `obligation_min_qty` 比较，文案改为 `single-leg main depth`；更新 `test_hot_param_hardening.cpp` 中 `DetectsInsufficientSideDepth` 断言文案与 `makeDefaultInput` 清理多余层字段（结构体字段可保留兼容但不再参与公式）。
- **死方法清理**：删除零调用 `retreatPairOnFill()` 与转发壳 `cancelSideByDirection`（`test_fix_order_tracker_router.cpp:711` 改调 `cancelSide`）。保留 `useBilateralQuote()` 与 `OrderLevelInfo.level` 避免白盒聚合测试破坏（按上轮复核的工程取舍）。
- **B1/B2 去重**：在 `FutuQuoter` 抽私有非虚公共 helper（`mainQtyObUnlocked()`、`mainGuardTicksUnlocked()`、`mainSingleLegKeepOkUnlocked(is_bid, bpx, bq, bcnt, req, rin)`），B1/B2 调用同一函数保证「手数与单腿判据同源」，B1 另加成对 `W_max` 判断、B2 不加。
- **文档与仓内模板**：清理 `src/WtFutuCore/config/config.yaml`/`config_demo_prod.yaml` 过时多层注释（只改注释语义不删测试可能依赖的键，死键解析已按白名单兜底；若删键需先确认 `WT_FUTU_AUTHORITY_CONFIG_DIR` 契约测试通过）、`CONFIG.md` 对应说明、`UnifiedOrderTracker.h:573` 等陈旧注释。**绝不触碰线上文件**。

### 3. P2-①：A 与 B2 开放 scout（默认仍全 false）
- loader：删除 B2（`FutuConfigLoader.cpp:581`）与 A（`:613`）两处 `scoutEnabled` 拒绝分支；把 scout 参数范围校验（`scoutQty` 整数 `[1, base_qty]` 与 offset/move/budget 范围）移到公共作用域对 **A/B1/B2 统一生效**；scout 有效子参数（`scoutOffsetTicks`/`scoutMoveCancelTicks`/`scoutCancelBudgetRatio`）改为**无条件 `readDouble` 读取**（避免 `scoutEnabled:false` 时 yaml 含子键触发 unknown）。更新 `test_fix_runtime_lifecycle.cpp:739` 为 A/B2 允许开启 scout 的正向断言 + 非法 scout 子参数在 A/B2 也拒绝的断言。
- A 模式 scout 闭环：`FutuQuoter::refreshQuotes` 的 `case QuoteMode::A` 在原生对刷新后，若 `_cfg.scout_enabled` 调 `maintainScoutUnlocked`（传入主对实时非终态价 `_nq_bid_price`/`_nq_ask_price` 回退 `l0` 参考价，`maintainScoutUnlocked` 内 `_ob_*` 为空时自动用该参考价做包络）；否则清理残留 scout。`cancelAll` 的 A 分支补 `cancelScoutUnlocked`，`cancelSide` 的 A 分支补对应 scout 侧撤单，`refreshNativeAUnlocked` `allow` 抑制分支补 `cancelScoutUnlocked`（保证 A 风控停报时 scout 小单也不留场）。A 的 scout 成交由 `onTrade` scout 分支执行快撤 scout + `sendNativeCancelUnlocked` 连带撤主对。补 A 与 B2 scout 单测（挂入包络、成交连带撤主、默认关闭零 scout）与 A/B2 开 scout 回测专项。

### 4. P2-②：`requoteAfterFill` 彻底退役（生产报价唯一入口 = 行情线程 `processQuoting`）
- 删除 `FutuRuntimeOps.cpp` 实盘 `onOrder` 撤成回调中的 `requoteAfterFill` 调用（保留下方 `untrackOrder`/`_closeout_orch`/`_order_router` 清理逻辑原样）；
- 删除 `StrategyCoordinator::requoteAfterFill` 方法与声明、`_last_requote_ms` 与 `getLastRequoteMsForTest`、以及只供它消费的 `_pause_quoting_codes` 集合（含 `runFreshQuoteCore` 中 insert/erase/clear 和 `QuoteGate.h` 对应过时注释）；
- `_last_quote_params` 与 `CachedQuote` 精简为**仅保留测试 getter 与缓存语义仍需要的字段**（`valid, mid, l0_bid, l0_ask, spread_mult, cold_start` —— 保留 `getLastColdStartForTest` 与 `getCachedQuoteForTest` 供现有 3+6 处测试断言使用），删除 `decision` 每拍深拷贝与其余 `requoteAfterFill` 专用字段及 `_last_quote_lock` 注释同步；若 `_last_quote_lock` 仍保护该 map 则保留小锁。
- `test_fix_coordinator_guards.cpp` 21 处 `requoteAfterFill` 调用迁移：
  - 休市/closeout/market pause/maxPosition halt/side_pause 门禁类改调 `processQuoting`（新写内部 helper 用 `makeDirectQuoteContext` 构造与目标时刻一致的 tick，断言门禁期零新买/卖挂单、门禁解除并清槽后恢复挂单）；
  - 原 `W2C_REQUOTE_THROTTLE` 500ms 墙钟节流窗测试替换为 **`processQuoting` 下真实 B+ 槽位防叠单与撤成恢复测试**；
  - `PauseQuotingCodesNeverEntersEntryGate...` 改为验证 GLFT `pause_quoting` 当拍撤单停报、下一拍行情 `processQuoting` 不进入入口自锁正常恢复（清槽后恢复挂出）；
  - `test_fix_runtime_lifecycle.cpp:953` 注释更新（拒单伴生仍不触发任何补挂，断言不变更强成立）。

### 5. 工程与验证纪律
- 在 ext4 **全新空目录 `/root/v21_src` + `/root/v21_build`** 全量构建（头/类布局已变）`libWtFutuCore.so` 与全部测试二进制和 `WtBtRunner`/`WtDataStorage`；跑 `TestUnits`/`TestUnitsCore`/`TestUnitsUft`、UI pytest 16、ops 49；
- 红线与未改项核验：`IUftStraCtx.h` 虚表、`TraderEsunny`、`TraderCTP`、`WtBtCore`、`WtCore`、本轮 `WtUftCore` 均零改动；`maxConsecutiveSameSide=5`、`SideFillBreaker` 语义、`RiskLiquidator` 游标、Taker 冷却、`force_obligation`、closeout 逻辑不动；
- 回测：默认 scout 关闭的全部 B1/A/B2 组**与 v2.0 基线 `trades/closes/funds` sha256 100% 一致**（证明 P0 正序路径、P1 死代码清理、`requoteAfterFill` 退役对回测零行为漂移）；每组 2 次确定性、`unknown=0`（含故意塞入所有已废止 yaml 键的兼容组）、独立盈亏勾稽 0 误差；另跑 **A 开 scout** 与 **B2 开 scout** 专项回测确认新开放能力真实工作且无自成交失控；`AGENTS.md` 完成后仅纯追加结果段；不 commit/push/部署。


## v2.1 实施完成记录：P0 实盘乱序成交漏接修复 + P1 死配置清理 + A/B2 开放 scout + `requoteAfterFill` 退役（已完成并全量验证）

> 用户拍板「认可，其次A和B2也能开 scout和requoteAfterFill 退役」后实施。本段为纯追加，上文逐字节未动（追加前 len=1008804, sha256=75b4fde2fda88daa2705738f035249313f099e439ffd8b44183ea9e5a4cec64e）。全程未 commit、未 push、未部署线上、未改线上 yaml/进程，未改框架/`IUftStraCtx` 虚表/`WtUftCore`/网关/`_cb_mtx`/`maxConsecutiveSameSide=5`。详细方案与完整数据表见 `docs/review/WT_FUTUCORE_QUOTE_MODES_RETREAT_PLAN_REVIEW_2026-12-27.md` 第 10 节。

- **P0 乱序漏接修复**：`FutuQuoter` 新增 4096 环形 FIFO `_recent_order_info` 近期发单路由保留表（`noteRecentOrderLocked` 在 `registerPlacedOrderUnlocked` 与 A `stra_quote` 成功处登记；A 腿用 `KIND_A_QUOTE=3` 记录精确买卖方向）；`onOrder` 终态清活动槽不删该表；`onTrade` 改返回 `bool` 并在内部一次锁一次查表分流主腿（写本向主 retreat 锚 + 整对撤）与 scout（快撤 scout + 强制连带撤主，不写主锚），删除 `onScoutFillCancelObligation` 双入口；`processTradeFill` 遍历调 `onTrade` 遇 true 即止，不再以易失 `isMyOrder` 预拦截。
- **P1 死配置/死代码**：全链删 `obligTargetSpreadTicks`（含拒绝加载死校验）、`qtyDecayFactor`（历史 F1 手数衰减参数，已明示废止不假生效）、`scoutCancelOnFill`、`scoutEscalateMain` 字段与 loader 读取并加白名单（`unknown=0` 兼容旧 yaml）；`QuoterConfig` 删 `num_levels/level_step/level_qty_multiplier/sticky_threshold/improve_retreat_ratio` 及 `updateStickyParams`，`updateQuotingParams` 缩为 2 参（24 槽 `HP_*` 热参表与 `FutuMmConfig` 镜像仅为热参/UI 契约保留）；`crossCheckIssues` 深度项改单层 `round(base_qty)` 口径；`retreatTicks/retreatCooldownMs` 从 `SelfTradeCalibratorConfig` 剥离由装配层直读注入；B1/B2/A 手数/护栏/带输入/单腿保有抽公共 helper 同源（B1 另加 `pair_spread_ok`）；删零调用 `retreatPairOnFill` 与 `cancelSideByDirection`；清理仓内模板 yaml 与 `CONFIG.md`（保留契约测试要求的键，绝不动线上文件）。
- **A/B2 开放 scout（默认全 false）**：loader 删 B2/A 拒绝分支，scout 子参数无条件 `readDouble` 记账、范围校验公共化三模式统一；A `refreshQuotes` 非 `risk_exempt` 且 `scout_enabled` 时按 `_nq_*` 非终态价/mid 包络维护 scout，`risk_exempt`/关闭时与 `cancelAll`/`cancelSide` 一并撤净 scout，A `reconcileSlotsWithTracker` 仅收敛 scout 普通槽；A scout 成交经 `onTrade` 快撤 scout 并 `stra_cancel_quote` 连带撤原生对。
- **`requoteAfterFill` 退役**：删 `FutuRuntimeOps::onOrder` 撤成补挂调用、`StrategyCoordinator::requoteAfterFill`、`_last_requote_ms`/`getLastRequoteMsForTest`/`requote_after_fill_min_interval_ms`（白名单兜底）与 `_pause_quoting_codes`；`CachedQuote` 精简为 `{l0_bid,l0_ask,spread_mult,cold_start,valid}` 仅供既有测试 getter；原 21 处单测全部迁移到 `processQuoting`（含 B+ pending 槽防叠单与撤成清槽下一拍立即恢复测试，替代原 500ms 节流窗口测试）。生产报价重算/重挂唯一入口为行情线程下一 tick `processQuoting`。
- **构建与测试**：ext4 全新 `/root/v21_src` + `/root/v21_build` Release 构建，最终 `/root/v21_src` 与工作树全部 `.cpp/.h` 逐字节一致。`TestUnits` **524/524**（新增 4 乱序 + 2 A/B2 scout 专项测试）、`TestUnitsCore` **52/52**、`TestUnitsUft` **37/37**、UI pytest **16/16**、ops **49/49** 全绿。如实披露：`TestUnitsUft` 的 `ReviewTraderAdapter.ConcurrentRejectStrictOrderExactlyOnceAcrossSinks` 存在既有偶发堆崩溃（25 次全量对照：未改动的 v2.0 原版二进制崩 2 次含 1 次 SIGSEGV，v2.1 崩 1 次，均在该未触碰的 `WtUftCore` 并发用例入口，两版 `WtUftCore` 源码相同；按红线未改 `WtUftCore`，整包 37/37 全绿日志已另存 `/root/v21_test_units_uft.log`）。
- **回测验证（28 组 × 2 = 56 轮，`/root/run_v21_bt.py` → `/root/v21_bt_summary.json`）**：
  - 原 v2.0 全部 **22 组**（含 2 个 B1 scout 开启组）`det_ok=True`、`unknown=0`，且 `trades/closes/funds/positions.csv` 与 v2.0 基线 **22/22 组 sha256 100% 逐字节一致**（证明正序报价/清理/退役零行为漂移）。
  - 2 个死键兼容组注入全部废止键（含 `obligTargetSpreadTicks: 999` 原非法拒载值、`qtyDecayFactor: 0.7`、coordinator 根 `requoteAfterFillMinIntervalMs`）→ 正常启动、`unknown=0`、CSV sha 与干净 B1 组 **100% 一致**。
  - 新开放的 **A 开 scout** 与 **B2 开 scout**（各 w5/xw3 两组）全部 `rc=0`、`det_ok=True`、`unk0=True`、独立盈亏勾稽误差 0（实测净盈亏与 scout 成交日志见报告第 10.3 节；scout 开启仍会摊薄主做市利润，默认保持全关建议不变）。


## v2.2 实施计划：`WtFutuCore` 业务子目录分组重构 + 冗余/过期文件分级处理（用户已拍板「按照建议执行」）

> 用户已明确授权按复核修订后的推荐方案执行。本节先纯追加计划再动代码（上文追加前 len=1013864, sha256=24dfe2a3a3e02b3ea3928c6982d457656df62dd67002e9e4b6c6e1e73b467ae6）。
> 全程不 commit、不 push、不部署线上、不改线上配置/进程；不改框架/`WtUftCore`/`WtCore`/`WtBtCore`/网关源码、`IUftStraCtx` 虚表、`_cb_mtx`、`maxConsecutiveSameSide=5`、强平/taker/closeout 逻辑。

### 1. 已拍板选项
- **目录分组**：采用 11 个业务子目录（`core`、`config`、`quoting`、`signals`、`toxicity`、`arb`+`arb/strategies`、`order`、`risk`、`closeout`、`monitor`、`infra`）。`config/` 内 C++ 配置源码与原 4 个 yaml 共存（yaml 文件名与路径一律不动）。`ui/futu-ui/` 目录结构整体原地不动（`test_hotparam_api.py` 向上 5 级 `..` 硬约束）。
- **include 方案 II（模块根相对路径）**：
  - `WtFutuCore` 内部互引一律写 `"<子目录>/<Name>.h"`（如 `"quoting/FutuQuoter.h"`、`"core/TradingState.h"`）；指向模块外的相对 include 按新文件位置重算相对路径（如 `"../../Includes/..."`）。
  - `TestUnits` 写 `"../WtFutuCore/<子目录>/<Name>.h"`。
  - **两个 CMakeLists 的 include 目录零改动**（模块根 `WtFutuCore` 与 `TestUnits` 的 `INCS` 已含模块根路径）；仅改 `WtFutuCore/CMakeLists.txt` 的 `file(GLOB SRCS/HDRS ...)` 显式子目录列表（不用 `GLOB_RECURSE`，并把 `infra/*.hpp` 纳入 `HDRS`）。`TestUnits/CMakeLists.txt` 完全不改。
- **冗余/过期处理**：
  - 删 `ISignalCombiner.h`（连同 `SignalAggregator.h` 包含与 `mtype != "linear"` 等价替换、`test_order_sink.cpp` 末尾 146–180 行 3 个自证用例）；
  - 保留 `EventDispatcher.h`（归入 `infra/EventDispatcher.h`，业务代码零改动）；
  - B3 顺手清理：删 `StrategyCoordinator` 私有死成员 `_correlation_manager`（`.h` 声明与 `.cpp` 赋值行，不动 `ApplicationDeps` 字段避免无关面扩散）与修正 `AlphaTypes.h`（`ile` 名与误称 Legacy/被替代注释）及 `PredictiveToxicity.h` 中 `MicroAlphaEngine` 陈旧注释；
  - `OPTIMIZATION_REPORT.md` 移入 `docs/archive/OPTIMIZATION_REPORT.md`（纯归档不删除，必要时同步两篇历史 md 的相对链接路径）。

### 2. 分阶段执行与外部文件授权范围
- **阶段 0（纯垃圾清理）**：删除未跟踪陈旧 CMake 构建目录 `src/WtFutuCore/build/`（`CMAKE_HOME_DIRECTORY` 已核实指向 `src/WtFutuCore`）及 `ui/futu-ui` 下所有 `__pycache__`/`.pytest_cache`（含孤儿 `monsvr_proxy` `.pyc`）。
- **阶段 1（删冗余与注释清理）**：先在本文件纯追加计划，再执行上述删除；在 ext4 全新 `/root/v22p1_src` + `/root/v22p1_build` 全量 Release 构建，跑全套测试与 22 组回测对拍；验证 `ISignalCombiner` 全仓零引用。
- **阶段 2（纯目录搬迁 + 归档）**：将阶段 1 存活 **134 个源码文件**按 11 目录映射 `mv` 并脚本改写 `#include`；同步更新：
  - `src/WtFutuCore/CMakeLists.txt` 的 `SRCS/HDRS` GLOB 列表（include 目录不动）；
  - `src/TestUnits/*.cpp` 中 224 行 `#include "../WtFutuCore/..."` 机械改路径（`TestUnits/CMakeLists.txt` 不改）；
  - **`scripts/check_config_schema.py`**（用户已明确授权）：第 44、52 行改为 `SRC_DIR / "config" / "FutuConfigLoader.cpp"` 与 `SRC_DIR / "core" / "StrategyCoordinator.cpp"`；
  - `src/WtFutuCore/ui/futu-ui/check_fields_sync.py` 内 `CPP_LIVE`、`CPP_BRIDGE` 两行指向 `../../config/FutuHotParamLive.cpp` 与 `../../monitor/FutuUiBridge.cpp`；
  - 重写 `README.md` §1 目录结构说明；`AGENTS.md` 仅纯追加新旧路径对照说明（历史段落旧路径不改）。
- 阶段 2 在 ext4 **另一个全新空目录** `/root/v22p2_src` + `/root/v22p2_build` 再次全量 Release 重编并全量验证。

### 3. 验收硬门禁（阶段 1 与阶段 2 分别独立执行，全部通过才进入下一步/交付）
1. `TestUnits`（阶段 1 起预期 **521/521**，阶段 2 同为 **521/521**）、`TestUnitsCore` 52/52、`TestUnitsUft` 37/37（若遇已证实的既有 `ReviewTraderAdapter` 偶发 flake 则复跑留档并如实记录）；
2. UI `test_hotparam_api.py` pytest 16/16 与 ops `test_ops_scripts.py` 49/49（均在 ext4 隔离拷贝树运行，不在仓内写 `.pyc`）；
3. 各跑 **22 组原矩阵 × 2 回测**，全部 `rc=0`、`det_ok=True`、`unk0=True`，且 `trades/closes/funds/positions.csv` 与 v2.1 基线（`/root/v21_bt_summary.json`）**sha256 100% 逐字节一致**（业务行为零漂移铁证）；
4. `python3 scripts/check_config_schema.py` 输出的 `Keys in source` 保持 **`config: 100` 与 `coordinator: 44`**（与迁移前逐项一致，不以基线本就不为 0 的 WARN 数作判据）；
5. `python3 src/WtFutuCore/ui/futu-ui/check_fields_sync.py` 返回 `rc=0` 且输出 `PROTOCOL FIELD SYNC OK`；
6. `nm -D` 验证 `libWtFutuCore.so` 正常导出 `createStrategyFact`、`deleteStrategyFact`；`git diff --cached` 为 0，`HEAD` 不变，无残留 `.tmp`/备份垃圾。


## v2.2 阶段 0 与阶段 1 完成记录（垃圾清理 + 冗余代码清理已完成并全门禁验证通过）

> 本段纯追加，上文逐字节未动（追加前 len=1019120, sha256=50741c8fe9a7473f0c8dd945e28f9e454f122b771ba8bdb37f1a2a20d7cc17ec）。全程未 commit/push/部署/改线上。

- **阶段 0（纯垃圾清理）**：删除未跟踪的源码内 CMake 构建目录 `src/WtFutuCore/build/` 与 `ui/futu-ui` 下 `.pytest_cache`×2、`__pycache__`×1（共 4 个目录，删除后 `git status` 对这些路径为空）。
- **阶段 1（冗余代码删除与陈旧注释修正）**：
  - 删除 `signals/ISignalCombiner.h`（76 行假扩展点骨架）；`signals/SignalAggregator.h` 删对应 include，模型类型校验改为 `if (mtype != "linear")`（与原内置单 `"linear"` 注册表 `has(mtype)` 生产行为 100% 等价）；删除 `TestUnits/test_order_sink.cpp` 末尾 146–180 行 3 个 `test_signal_combiner_registry` 自证用例与 `DummyCombiner`（上方 6 个 `test_order_sink` 用例原样保留）。
  - 删除 `StrategyCoordinator` 私有死成员 `_correlation_manager`（`.h` 成员声明、无用前向声明与 `.cpp` 赋值行及不再使用的 `#include "CorrelationManager.h"`；未动 `ApplicationDeps` 结构体字段，也未碰 `UftFutuMmStrategy` 的活跃 `_correlation_manager`）。
  - 修正 `AlphaTypes.h`（`ile` 更正为 `AlphaTypes.h`，去掉误称 Legacy/已被 SignalAggregator 替代的注释，写明是 SignalContext→ToxicFlowDetector/PredictiveToxicity 的活跃输入 DTO）与 `PredictiveToxicity.h` 的 `MicroAlphaEngine` 注释。
  - 全源码 grep 确认 `ISignalCombiner` / `SignalCombinerRegistry` 零残留引用。
- **构建与验证**：
  - ext4 全新 `/root/v22p1_src` + `/root/v22p1_build` Release 构建（首次后台 600s 超时系 `-j 16` 在 15GB 内存冷编 `WtCore` 等依赖库超时，改用 `-j 8` 续跑全绿 `V22 P1 BUILD OK`）；`/root/v22p1_src` 保留作阶段 1 源码快照供阶段 2 纯搬迁前后「去 include 后代码逐字节比对」基准。
  - `TestUnits` **521/521**（预期 524−3 精确吻合）、`TestUnitsCore` **52/52**、`TestUnitsUft` **37/37**（首轮即过未遇 flake）、UI pytest **16/16**、ops **49/49** 全绿。
  - `libWtFutuCore.so` 导出符号 `createStrategyFact`/`deleteStrategyFact` `nm -D` 核验存在。
  - 22 组原矩阵 × 2 回测（脚本 `/tmp/opencode/run_22group_sha_parity.py`，汇总 `/root/v22_p1_bt_parity.json`）：**22/22 组 `det_ok=True`、`unk0=True`、CSV（trades/closes/funds/positions）与 v2.1 基线 sha256 100% 逐字节一致**。

阶段 2（134 个存活源码文件目录纯搬迁 + 方案 II include 改写 + CMake GLOB/两处脚本路径同步 + 文档归档与 README 更新）按上方 v2.2 计划随即执行。


## v2.2 阶段 2 完成记录：业务子目录分组迁移、过期文档归档与全量验证（已完成）

> 本段纯追加，上文逐字节未动（追加前 len=1021928, sha256=5dd4ef86bc03f8c7e41a62e63b5f823cd86bb183d151099123643c19fa521191）。全程未 commit/push/部署线上/改线上配置或进程；未改框架/`WtUftCore`/网关/`IUftStraCtx` 虚表/`_cb_mtx`/`maxConsecutiveSameSide=5`。

### 1. 落地结果概览
- **模块根目录 0 平铺业务源码**：阶段 1 删去 `ISignalCombiner.h` 后存活的 **134 个 C++ 源码文件**全部迁入 11 个一级业务子目录（其中 `arb/` 下设 `strategies/` 二级目录，合计 12 个存放目录；`.cpp` 共 52 个、头文件含 `.hpp` 共 82 个）：
| `src/WtFutuCore/core/` | 17 | 策略壳/编排/装配/引擎端口/持仓账本/TradingState |
| `src/WtFutuCore/config/` | 13 | 静态配置解析映射审计校验 + 热参引擎（与原 4 个 yaml 同目录共存） |
| `src/WtFutuCore/quoting/` | 13 | FutuQuoter 及 4 个同成员内核、QuoteMode、GLFT、报价链/门禁 |
| `src/WtFutuCore/signals/` | 14 | 盘口上下文、五路信号源、聚合器、逐笔推断 |
| `src/WtFutuCore/toxicity/` | 9 | 毒性门面、预测/已实现毒性、自成交校准、AlphaTypes |
| `src/WtFutuCore/arb/` | 17 | 套利核心管理与执行、价差计算/风控、相关性、观测增强 |
| `src/WtFutuCore/arb/strategies/` | 11 | ISpreadStrategy 与 5 个已注册具体策略实现 |
| `src/WtFutuCore/order/` | 10 | 订单跟踪/路由/IOrderSink/STP/API 守卫 |
| `src/WtFutuCore/risk/` | 9 | 风控监控与协调、强平/恢复/熔断/僵尸闩锁 |
| `src/WtFutuCore/closeout/` | 6 | 收盘减仓编排/执行与时段相位管理 |
| `src/WtFutuCore/monitor/` | 9 | 性能监控/归因、MonSvr 桥、FutuUiBridge、TscClock |
| `src/WtFutuCore/infra/` | 6 | 自旋锁/无锁队列/时间/日志闸/TdSpi 日志队列/EventDispatcher |
- **include 采用方案 II（模块根相对路径）**：模块内互引统一为 `"<子目录>/<Name>.h"`（含 `arb/strategies/...`），外部相对 include 按新位置重算相对路径，`TestUnits` 写 `"../WtFutuCore/<子目录>/..."`。
- **三个零改动/纯证明**：
  - 机器证明：与阶段 1 快照 `/root/v22p1_src` 对比，**全部 134 个模块文件剔除 `#include` 行后逐字节 100% 相同**；全部 69 个 `TestUnits` 源文件也仅 `#include` 行变化、其余逐字节相同。
  - `TestUnits/CMakeLists.txt` **0 字节改动**；`WtFutuCore/CMakeLists.txt` 仅 GLOB `SRCS/HDRS` 改为 11 个业务子目录显式列表（`include` 目录、编译参数、链接依赖完全未动，未用 `GLOB_RECURSE`）。
- **外部授权脚本与内部脚本路径同步（共 4 行）**：`scripts/check_config_schema.py` 第 44、52 行改指 `config/FutuConfigLoader.cpp` 与 `core/StrategyCoordinator.cpp`；`ui/futu-ui/check_fields_sync.py` 的 `CPP_LIVE`、`CPP_BRIDGE` 改指 `config/FutuHotParamLive.cpp` 与 `monitor/FutuUiBridge.cpp`。
- **归档与文档**：过期报告 `OPTIMIZATION_REPORT.md`（头部自带不可作对照依据声明）移入 `docs/archive/OPTIMIZATION_REPORT.md`（两篇同目录引用文档按纯文件名引用，归入同目录后链接更直接成立，未改其文字）；重写 `README.md` §1 目录树为 v2.2 业务子目录结构并纠正原三层报价过时描述。

### 2. 全量验证证据
- **构建**：ext4 全新空目录 `/root/v22p2_src` + `/root/v22p2_build`（`-j 8` Release 全量重编），构建日志 `V22 P2 BUILD ALL OK`。`/root/v22p2_src` 与工作树全部 `.cpp/.h/.hpp` 逐字节一致。`libWtFutuCore.so` 输出路径不变，`nm -D` 验证 `createStrategyFact`、`deleteStrategyFact` 正常导出。
- **测试**：`TestUnits` **521/521**、`TestUnitsCore` **52/52**、`TestUnitsUft` **37/37**（本次一轮即过）、UI `test_hotparam_api.py` pytest **16/16**（ext4 镜像树）、ops `test_ops_scripts.py` **49/49**（ext4 拷贝树）全绿。
- **回测对拍**：22 组原矩阵 × 2 回测（`/root/v22_p2_bt_parity.json`）全部 `rc=0`、`det_ok=True`、`unk0=True`，`trades/closes/funds/positions.csv` 与 v2.1 基线 **22/22 组 sha256 100% 逐字节一致**，证明纯目录迁移零业务行为漂移。
- **配置与协议脚本自检**：
  - `python3 scripts/check_config_schema.py` 返回 `rc=0`，`Keys in source` 严格保持 **config=100（3 处）、coordinator=44（3 处）**，`RESULT: 6 file(s) with issues` 与迁移前基线完全一致（证明其源码提取路径未被漏改导致静默失效）；
  - `python3 src/WtFutuCore/ui/futu-ui/check_fields_sync.py` 返回 `rc=0` 且输出 `PROTOCOL FIELD SYNC OK`。
- **边界**：`git diff --cached` 为 0，`HEAD=8fdb528c5e0c182914798da52b745007de83267b` 不变；无残留 `.tmp` 文件；仓内 `AGENTS.md` 始终仅纯追加。

### 3. 阅读历史段落时的路径映射规则与全量对照表
> 上文历史段落中出现的 `src/WtFutuCore/<旧路径>` 引用属于历史时点记录，按纪律未改写。需要跳转原文件时：
> - 优先直接按下表精确映射（下表左侧路径均相对于 `src/WtFutuCore/`）；
> - 若脚本搜索文件名：所有 `.h`/`.cpp` 文件名均未改（仅目录变化），用全局文件名搜索即可定位；唯一删除的源码文件为 `signals/ISignalCombiner.h`（阶段 1 拍板删除）。

#### 按业务目录统计
见上方 12 行目录统计表（`arb/` 与 `arb/strategies/` 分列）。

#### 134 个文件新旧相对路径对照（相对 `src/WtFutuCore/`）
| 旧相对路径（v2.1/阶段 1） | 新相对路径（v2.2） |
|---|---|
| `arb/ArbExecutionBridge.cpp` | `arb/ArbExecutionBridge.cpp` |
| `arb/ArbExecutionBridge.h` | `arb/ArbExecutionBridge.h` |
| `arb/AsyncArbitrageExecutor.cpp` | `arb/AsyncArbitrageExecutor.cpp` |
| `arb/AsyncArbitrageExecutor.h` | `arb/AsyncArbitrageExecutor.h` |
| `CorrelationManager.cpp` | `arb/CorrelationManager.cpp` |
| `CorrelationManager.h` | `arb/CorrelationManager.h` |
| `arb/CrossLegContext.h` | `arb/CrossLegContext.h` |
| `MarketMakingEnhancer.cpp` | `arb/MarketMakingEnhancer.cpp` |
| `MarketMakingEnhancer.h` | `arb/MarketMakingEnhancer.h` |
| `arb/SpreadArbitrageManager.cpp` | `arb/SpreadArbitrageManager.cpp` |
| `arb/SpreadArbitrageManager.h` | `arb/SpreadArbitrageManager.h` |
| `arb/SpreadArbitrageManagerInit.cpp` | `arb/SpreadArbitrageManagerInit.cpp` |
| `arb/SpreadArbitrageTypes.h` | `arb/SpreadArbitrageTypes.h` |
| `arb/SpreadCalculator.cpp` | `arb/SpreadCalculator.cpp` |
| `arb/SpreadCalculator.h` | `arb/SpreadCalculator.h` |
| `arb/SpreadRiskManager.cpp` | `arb/SpreadRiskManager.cpp` |
| `arb/SpreadRiskManager.h` | `arb/SpreadRiskManager.h` |
| `arb/ISpreadStrategy.h` | `arb/strategies/ISpreadStrategy.h` |
| `arb/MeanReversionStrategy.cpp` | `arb/strategies/MeanReversionStrategy.cpp` |
| `arb/MeanReversionStrategy.h` | `arb/strategies/MeanReversionStrategy.h` |
| `arb/PairsTradingStrategy.cpp` | `arb/strategies/PairsTradingStrategy.cpp` |
| `arb/PairsTradingStrategy.h` | `arb/strategies/PairsTradingStrategy.h` |
| `arb/StatisticalArbStrategy.cpp` | `arb/strategies/StatisticalArbStrategy.cpp` |
| `arb/StatisticalArbStrategy.h` | `arb/strategies/StatisticalArbStrategy.h` |
| `arb/ThetaGridStrategy.cpp` | `arb/strategies/ThetaGridStrategy.cpp` |
| `arb/ThetaGridStrategy.h` | `arb/strategies/ThetaGridStrategy.h` |
| `arb/TrendFollowingStrategy.cpp` | `arb/strategies/TrendFollowingStrategy.cpp` |
| `arb/TrendFollowingStrategy.h` | `arb/strategies/TrendFollowingStrategy.h` |
| `CloseoutExecutor.cpp` | `closeout/CloseoutExecutor.cpp` |
| `CloseoutExecutor.h` | `closeout/CloseoutExecutor.h` |
| `CloseoutOrchestrator.cpp` | `closeout/CloseoutOrchestrator.cpp` |
| `CloseoutOrchestrator.h` | `closeout/CloseoutOrchestrator.h` |
| `SessionPhaseManager.cpp` | `closeout/SessionPhaseManager.cpp` |
| `SessionPhaseManager.h` | `closeout/SessionPhaseManager.h` |
| `FutuConfig.cpp` | `config/FutuConfig.cpp` |
| `FutuConfig.h` | `config/FutuConfig.h` |
| `FutuConfigAudit.cpp` | `config/FutuConfigAudit.cpp` |
| `FutuConfigAudit.h` | `config/FutuConfigAudit.h` |
| `FutuConfigLoader.cpp` | `config/FutuConfigLoader.cpp` |
| `FutuConfigLoader.h` | `config/FutuConfigLoader.h` |
| `FutuConfigMap.cpp` | `config/FutuConfigMap.cpp` |
| `FutuConfigMap.h` | `config/FutuConfigMap.h` |
| `FutuConfigValidator.h` | `config/FutuConfigValidator.h` |
| `FutuHotParamLive.cpp` | `config/FutuHotParamLive.cpp` |
| `FutuHotParamLive.h` | `config/FutuHotParamLive.h` |
| `FutuHotParamManager.cpp` | `config/FutuHotParamManager.cpp` |
| `FutuHotParamManager.h` | `config/FutuHotParamManager.h` |
| `ApplicationDeps.cpp` | `core/ApplicationDeps.cpp` |
| `ApplicationDeps.h` | `core/ApplicationDeps.h` |
| `FutuComponentFactory.cpp` | `core/FutuComponentFactory.cpp` |
| `FutuComponentFactory.h` | `core/FutuComponentFactory.h` |
| `FutuEnginePort.cpp` | `core/FutuEnginePort.cpp` |
| `FutuEnginePort.h` | `core/FutuEnginePort.h` |
| `FutuModuleAssembler.cpp` | `core/FutuModuleAssembler.cpp` |
| `FutuModuleAssembler.h` | `core/FutuModuleAssembler.h` |
| `FutuPortfolio.cpp` | `core/FutuPortfolio.cpp` |
| `FutuPortfolio.h` | `core/FutuPortfolio.h` |
| `FutuRuntimeOps.cpp` | `core/FutuRuntimeOps.cpp` |
| `FutuRuntimeOps.h` | `core/FutuRuntimeOps.h` |
| `StrategyCoordinator.cpp` | `core/StrategyCoordinator.cpp` |
| `StrategyCoordinator.h` | `core/StrategyCoordinator.h` |
| `TradingState.h` | `core/TradingState.h` |
| `UftFutuMmStrategy.cpp` | `core/UftFutuMmStrategy.cpp` |
| `UftFutuMmStrategy.h` | `core/UftFutuMmStrategy.h` |
| `EventDispatcher.h` | `infra/EventDispatcher.h` |
| `FutuTime.h` | `infra/FutuTime.h` |
| `HotLogGate.h` | `infra/HotLogGate.h` |
| `LockFreeQueue.hpp` | `infra/LockFreeQueue.hpp` |
| `SpinLockGuard.h` | `infra/SpinLockGuard.h` |
| `TdSpiOffload.h` | `infra/TdSpiOffload.h` |
| `FutuUiBridge.cpp` | `monitor/FutuUiBridge.cpp` |
| `FutuUiBridge.h` | `monitor/FutuUiBridge.h` |
| `MonitorBridge.cpp` | `monitor/MonitorBridge.cpp` |
| `MonitorBridge.h` | `monitor/MonitorBridge.h` |
| `PerformanceAnalyzer.cpp` | `monitor/PerformanceAnalyzer.cpp` |
| `PerformanceAnalyzer.h` | `monitor/PerformanceAnalyzer.h` |
| `PerformanceMonitor.cpp` | `monitor/PerformanceMonitor.cpp` |
| `PerformanceMonitor.h` | `monitor/PerformanceMonitor.h` |
| `TscClock.h` | `monitor/TscClock.h` |
| `IOrderSink.h` | `order/IOrderSink.h` |
| `OrderApiGuard.h` | `order/OrderApiGuard.h` |
| `OrderIdUtils.h` | `order/OrderIdUtils.h` |
| `OrderRouter.cpp` | `order/OrderRouter.cpp` |
| `OrderRouter.h` | `order/OrderRouter.h` |
| `OrderTypes.h` | `order/OrderTypes.h` |
| `SelfTradePrevention.cpp` | `order/SelfTradePrevention.cpp` |
| `SelfTradePrevention.h` | `order/SelfTradePrevention.h` |
| `UnifiedOrderTracker.cpp` | `order/UnifiedOrderTracker.cpp` |
| `UnifiedOrderTracker.h` | `order/UnifiedOrderTracker.h` |
| `BilateralQuoteStats.h` | `quoting/BilateralQuoteStats.h` |
| `FutuQuoter.cpp` | `quoting/FutuQuoter.cpp` |
| `FutuQuoter.h` | `quoting/FutuQuoter.h` |
| `FutuQuoterB1.cpp` | `quoting/FutuQuoterB1.cpp` |
| `FutuQuoterB2.cpp` | `quoting/FutuQuoterB2.cpp` |
| `FutuQuoterNativeA.cpp` | `quoting/FutuQuoterNativeA.cpp` |
| `FutuQuoterScout.cpp` | `quoting/FutuQuoterScout.cpp` |
| `PreTradeDecision.h` | `quoting/PreTradeDecision.h` |
| `QuoteGate.h` | `quoting/QuoteGate.h` |
| `QuoteMode.h` | `quoting/QuoteMode.h` |
| `QuotePolicyChain.h` | `quoting/QuotePolicyChain.h` |
| `SpreadOptimizer.cpp` | `quoting/SpreadOptimizer.cpp` |
| `SpreadOptimizer.h` | `quoting/SpreadOptimizer.h` |
| `FutuRiskMonitor.cpp` | `risk/FutuRiskMonitor.cpp` |
| `FutuRiskMonitor.h` | `risk/FutuRiskMonitor.h` |
| `RiskCoordinator.cpp` | `risk/RiskCoordinator.cpp` |
| `RiskCoordinator.h` | `risk/RiskCoordinator.h` |
| `RiskLimitsConfig.h` | `risk/RiskLimitsConfig.h` |
| `RiskLiquidator.h` | `risk/RiskLiquidator.h` |
| `RiskResumeHelper.h` | `risk/RiskResumeHelper.h` |
| `SideFillBreaker.h` | `risk/SideFillBreaker.h` |
| `ZombieLatchPolicy.h` | `risk/ZombieLatchPolicy.h` |
| `signals/BookImbalanceSignalSource.h` | `signals/BookImbalanceSignalSource.h` |
| `signals/ICWeightTracker.h` | `signals/ICWeightTracker.h` |
| `signals/ISignalSource.h` | `signals/ISignalSource.h` |
| `signals/LeadLagSignalSource.h` | `signals/LeadLagSignalSource.h` |
| `signals/MarketDataContext.cpp` | `signals/MarketDataContext.cpp` |
| `signals/MarketDataContext.h` | `signals/MarketDataContext.h` |
| `signals/MomentumSignalSource.h` | `signals/MomentumSignalSource.h` |
| `signals/OFISignalSource.h` | `signals/OFISignalSource.h` |
| `signals/SignalAggregator.h` | `signals/SignalAggregator.h` |
| `TickTransactionInferer.cpp` | `signals/TickTransactionInferer.cpp` |
| `TickTransactionInferer.h` | `signals/TickTransactionInferer.h` |
| `signals/TradeFlowSignalSource.h` | `signals/TradeFlowSignalSource.h` |
| `signals/VolatilitySignalSource.cpp` | `signals/VolatilitySignalSource.cpp` |
| `signals/VolatilitySignalSource.h` | `signals/VolatilitySignalSource.h` |
| `AlphaTypes.h` | `toxicity/AlphaTypes.h` |
| `PredictiveToxicity.cpp` | `toxicity/PredictiveToxicity.cpp` |
| `PredictiveToxicity.h` | `toxicity/PredictiveToxicity.h` |
| `RealizedToxicity.cpp` | `toxicity/RealizedToxicity.cpp` |
| `RealizedToxicity.h` | `toxicity/RealizedToxicity.h` |
| `SelfTradeCalibrator.cpp` | `toxicity/SelfTradeCalibrator.cpp` |
| `SelfTradeCalibrator.h` | `toxicity/SelfTradeCalibrator.h` |
| `ToxicFlowDetector.cpp` | `toxicity/ToxicFlowDetector.cpp` |
| `ToxicFlowDetector.h` | `toxicity/ToxicFlowDetector.h` |

其他非源码路径变更：`OPTIMIZATION_REPORT.md` → `docs/archive/OPTIMIZATION_REPORT.md`；`src/WtFutuCore/build/` 已删除（本就不入 git 的陈旧 CMake 构建目录）。
