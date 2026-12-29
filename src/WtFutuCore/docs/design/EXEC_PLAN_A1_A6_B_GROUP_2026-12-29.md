# 执行方案：A-1~A-6（本地先行）+ B 组安全修复 + B 组后非交易窗口一次性上线

> 制定时间：2026-12-29 22:27 CST（当前距 22:58 夜盘 closeout 窗口仅约 31 分钟，**今晚该时点严禁线上重启**）。
> 本方案依据用户明确指令「先做最优先的 A1-6，A3 按照 baseSpread=15, pt=1, W_max=20 改参数并写入模板，执行上线前先完成 B 组修复」及随后 5 个 `question` 确认结果制定。
> 纪律：所有硬红线继续遵守（不拆 `_cb_mtx`、策略不解析柜台错误码/文本、`pre_settle` 不顶替 `pre_close`、不伪造 `on_entrust(true)`、`maxConsecutiveSameSide` 线上 5 不动且 `SideFillBreaker` 双停不动、强平/closeout/taker/纯平仓逃生永不被 MM 门禁卡死、不碰 `IUftStraCtx` 虚表、不加 `esunny_cleanup` 自动清场、不动持仓归属红线）。

---

## 一、用户拍板结论汇总（唯一执行依据）

1. **线上动作时机**：本地先行；**线上所有写动作**（A-2 5 件套上线与 Runner 重启、A-4 线上 config 参数修改、A-5 线上 UI `main.py`+前端三件套同步并重启中间件、A-6 远端旧 staging 目录清理）**全部放到 B 组修复验证完成之后，在同一个安全非交易窗口一次性做**。本方案执行期间对远端只执行**只读**核查与 scp 拉取配置副本。
2. **B 组修复范围**：上线前必修 **B-1、B-3、B-4、B-7**；**B-8 只读逐条核查，只挑零风险/纯死代码类小项顺手修（若无零风险项则不改并如实记录）**；**B-5（今昨估算桶）与 B-6（策略回调延迟队列）另立专项设计不阻塞本次上线**（B-5 优选组实测拒单已为 0）；**B-2 不改公式**（保持 P3 死输出残留现状，不做字段删除以免无关测试扩散）。
3. **报价参数（A-3）**：
   - **仓内模板 `src/WtFutuCore/config/config.yaml`**：写入 `baseSpread: 15.0`、`protectTicks: 1.0`（原值已是 1.0）、`obligationMaxSpreadTicks: 20`（`quoteMode: B1` 保持显式）；仓内 `coordinator.yaml` 已是 `retreatTicks: 3, retreatCooldownMs: 5000` 保持不动；仓内模板 `baseQty`/`maxDelta` 保持原值不动。同步更新 `CONFIG.md` 对应说明行。注意：该优选数值的回测证据来自 **EC 回测**（第 1 周 +20.83 万、周外 3 天 -3.05 万），如实标注不声称沪银 `ag` 模板回测收益。
   - **线上（放到 B 组后窗口执行）**：
     - `ec_live`（`id=futu_mm_ec_live`）：`quoting.baseSpread=15.0`、`protectTicks=1.0`、`obligationMaxSpreadTicks=20`、显式 `quoteMode: "B1"`、`useBilateralQuote: false`；实际加载的 `coordinator_ec.yaml` 的 `modules.selfTradeCalibrator.retreatTicks` 由 `10` 改为 `3`、`retreatCooldownMs` 保持 `5000`（对齐回测优选 3 跳/5s）。
     - `ma_live`（`id=futu_mm_ma_live`）：**报价参数与 retreat 保持线上原值不动**（`baseSpread=3.0, protectTicks=-1.0, obligationMaxSpreadTicks=10`、`retreat=10/5000`）；显式写 `quoteMode: "B1"`（缺省原本就是 B1，显式写消除审计 READ-MISSING 且不改变模式）。
     - **套利开关**：因选择「先修 B-1 P0」路线，B-1 修复并验证后，线上 EC 套利保持线上原开启状态（`coordinator_ec.yaml` `useSpreadArbitrage: true` 与 `spread_arbitrage_ec.yaml` 原有启用配置不缩小/不扩大），MA 保持原关闭（`false`）不变。
4. **A-4 参数与资金**：
   - **线上 EC 与 MA 的 `portfolio.maxDelta` 从 `30` 改为 `20`**（小于 `maxPosition=24`，消除静态交叉告警）；`baseQty` 保持线上 `10` 不动；`maxConsecutiveSameSide` 保持线上 `5` 不动。
   - 仓内 `ag` 模板 `maxDelta=30` 不动（模板 `maxPosition=50` 本就无交叉告警）。
   - 仿真 `20018` 资金不足由用户本人线下补足仿真保证金（本方案不代账户注资；未补足期间由策略拒单计数/熔断兜底）。线上 config 修改放到 B 组后窗口执行，但补丁脚本在本阶段先在本地对拉取的线上副本做 dry-run/apply 演练与结构 diff 断言。
5. **A-6 安全与端口**：
   - **SSH 密码**：由**用户本人线下在服务器上 `passwd` 修改**（本方案不接触/生成明文密码）；本机 `~/.ssh/id_rsa` 密钥免密登录线上 `ubuntu` 已实测可用，用户改密码不影响密钥登录。
   - **`:8080`**：保持现有 `0.0.0.0:8080` 监听与 token 认证方式不动（避免改绑定 IP 导致用户浏览器无法直接访问）；HTTPS/隧道与 webhook 主动推送另议（webhook 需用户提供 URL）。
   - **远端 staging 清理**：只清理 `/home/ubuntu/deploy_staging/` 下确认非线上引用、非回滚备份的旧 staging 目录（如 `f1f5_b2ead813` 等，执行前现场核对清单），**绝不碰 `WtRunnerFutu/bak_*` 回滚备份目录与 `position.membin` 等数据文件**；放到 B 组后的线上窗口内执行。

---

## 二、阶段 1：A-1 本地分批 commit（当前已验证 v2.0–v2.2 成果先建回滚点，不 push）

- 前置确认：当前工作树源码与刚通过全套测试/回测的 ext4 `/root/v22p2_src` 代码逐字节一致；`.git/hooks/post-commit` 仅调用本地 Qoder 记录器（`|| true`）不 push。
- 分 3 个本地 Conventional Commits（`git commit` 本地提交，`git push` 不执行；每次 commit 前核对 `git diff --cached --name-only`）：
  1. `feat(uft): 原生 quote 双腿独立 localid 配对与双腿归属登记`
     - 仅含 `src/WtUftCore/TraderAdapter.h`、`src/WtUftCore/TraderAdapter.cpp`、`src/WtUftCore/UftStraContext.cpp`。
  2. `refactor(quoting): A/B1/B2 单对报价、统一 retreat、scout 与业务子目录重构`
     - 含 `src/WtFutuCore/` 与 `src/TestUnits/` 下全部 `.cpp`/`.h`/`.hpp` 代码变更（含旧路径删除 `D`、新路径新增 `??`、内容修改 `M`）；不含 `.md`/`AGENTS.md`/yaml。
  3. `chore(config,docs): 适配目录重构的配置脚本与 AGENTS/README/CONFIG 文档归档`
     - 含剩余所有未提交项：`scripts/check_config_schema.py`、`src/WtFutuCore/config/*.yaml`（阶段 1 时的 v2.1 模板状态，A-3 改参在其后单独做）、`AGENTS.md`、`README.md`、`CONFIG.md`、`docs/` 下 md 文档（含归档备份与本方案文档、计划区更新）。
- 完成断言：`git status --porcelain` 输出为空；`git rev-parse origin/master` 不变（本地领先若干提交但未 push）；`git fsck` 无异常。
- A-1 与模板 commit 完成后：执行 A-3 仓内模板改参与 `CONFIG.md` 同步，更新 `AGENTS.md` 计划进度并做一个独立 `tune(config)` 本地 commit（仍不 push）。后续 B 组代码修复验证通过后同样做独立本地 commit 便于回滚（B 组 commit 属 A-1「先给成果建干净回滚点」纪律的自然延续，汇报中明确列出每个 commit hash）。

---

## 三、阶段 2：A-3 仓内模板改参与验证、A-4/A-5/A-6 本地准备（不碰线上）

1. **A-3 模板写入**：
   - 改 `src/WtFutuCore/config/config.yaml` 的 `quoting.baseSpread: 15.0`、`protectTicks: 1.0`、`obligationMaxSpreadTicks: 20`（注释说明为拍板写入的优选参数、回测证据口径来自 EC）；
   - 更新 `src/WtFutuCore/CONFIG.md` 对应两行模板值说明；
   - 验证：同步模板到 ext4 `/root/v22p2_src/WtFutuCore/config/`（仅 yaml 变更无需重编 `.so`）后跑 `TestUnits` 中 `FutuConfigContract.*`、`W2SRuntimeLifecycle.*` 与 `ConfigAudit` 相关用例全绿；并用新模板原样跑一轮优选参数回测确认 `unknown=0`、生效参数 `baseSpread=15` 断言通过。
2. **A-4 上线配置补丁脚本（本地编写 + 本地副本演练）**：
   - 脚本放在 `/root/go_live_prep/`（或 `scripts/deployment/` 需授权的仓内路径——为最小化仓内脚本扩散，临时上线执行脚本放 `/root/go_live_prep/` 不入仓，核心逻辑单测自包含 Python 断言）；
   - 通过只读 scp 从线上拉取 `/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu/` 下的 `config.yaml`、`coordinator_ec.yaml`、`coordinator_ma.yaml`、`spread_arbitrage_ec.yaml` 到本地 `/root/go_live_prep/online_baseline/`；
   - 补丁逻辑使用 PyYAML 保留键序（`sort_keys=False`）结构化修改上述 §一.3 与 §一.4 指定路径，写临时文件 `os.replace` 原子替换，执行前自动备份原文件 `.bak_<TS>`；执行前后断言：
     - 深 diff 变化路径**严格等于白名单路径集合**（不允许多改一个非预期字段）；
     - 所有 token/`controlToken`/`password`/`secret` 字段原值逐一相等（脚本内部比较，不打印明文值）；
     - `maxConsecutiveSameSide == 5`、`useBilateralQuote == False`、`quoteMode` 合法为 `"B1"`、`maxDelta(20) < maxPosition(24)`；
     - `check_yaml_dupkeys.py` 或 PyYAML 无重复键加载校验通过。
3. **A-5 线上 UI 对齐本地准备**：
   - 检查仓库 `src/WtFutuCore/ui/futu-ui/middleware/main.py` 与 `web/` 三件套（`index.html`、`styles.css`、`app.js`）同源自洽（线上计划替换同一批仓库文件，保证前后端同源）；
   - 读线上 `futu_ui.env` 的**非密钥配置键名**（只读确认监听 host/port 设置，不修改 `futu_ui.env`，保留全部 token）；确认官方 `start_ui.sh` 支持的子命令（`stop`/`start`/`restart`）与 PID 文件机制；
   - 编写本地窗口内执行的一键 UI 切换脚本（备份线上 `main.py` 与 `web/` 三件套到带时间戳目录 → 上传仓库 4 个文件到 `.new_<TS>` → sha256 核对 → 原子 `mv` → 官方 `start_ui.sh` 重启中间件 → 检查 `:8080` HTTP 200、三静态文件 sha 与磁盘一致、`/api/state` 带 token cookie 正常、进程 PID 变更而 Runner PID 不变 → 任一步失败自动用备份回滚 UI 并重启回旧 UI）。
4. **A-6 准备**：编写远端 staging 只读核对与清理脚本（先只打印候选目录与大小及「不在线上路径引用白名单外、非 `bak_` 前缀」断言，`--apply` 才删除指定过期目录）；密码轮换留用户线下并给出操作命令提示。

---

## 四、阶段 3：B 组修复实施定稿方案（B-1、B-3、B-4、B-7 + B-8 只读核查）

> 阶段 A 已完成：A-1 三个本地 commit（`cb60e3bf`、`f92f0ad4`、`1001548c`，未 push）→ A-3 模板 `baseSpread=15.0/protectTicks=1.0/obligationMaxSpreadTicks=20` 写入并验证（契约测试 37/37 过，整段模板 `quoting` 两次回测 sha 一致、净盈亏 +259,432.40 勾稽误差 0，与矩阵仅覆盖 3 键的 +20.83 万差异源于模板 `baseQty=10/obligationMinQty=10/stickyThreshold=2` 等其它键不同于回测底稿），本地 commit `0b3b3357`（未 push）→ A-4 补丁脚本本地 dry-run/apply/二次幂等演练通过（精确 8 个叶子键，`coordinator_ma.yaml` 字节不变）→ A-5 确认须配套同步 6 文件（`main.py`、`futu_ui_client.py`、`web/` 三件套、修线上错配的 `start_ui.sh` 为仓库版），隔离 pytest 16/16、`check_fields_sync.py` OK → A-6 清理脚本白名单 dry-run 就绪。

以下为按源码逐行核对后的 **B 组定稿实施规格**（已获用户在 B 组范围拍板授权实施）：

### B-1（P0）：异步套利队列风控相位 / `enabled` / 交易时段 / 年龄硬门禁 + 外层跳过清队
- **改动文件**：`arb/AsyncArbitrageExecutor.h/.cpp`、`arb/ArbExecutionBridge.h/.cpp`、`core/ApplicationDeps.h`、`core/FutuModuleAssembler.cpp`、`core/UftFutuMmStrategy.cpp`。
- **同域单调年龄时钟**：
  - `ArbOrderRequest` 末尾新增 `uint64_t enqueue_ms`（保持 `trivially_copyable`），不动 `order.timestamp` 原字段。
  - `AsyncArbitrageExecutor::orderAgeNowMs()` 默认返回 `futu::steadyNowMs()`（CLOCK_MONOTONIC，不受 NTP 回拨与回测 replay 午休跳变影响——队列驻留是真实耗时属性）；`setOrderAgeClockForTest` 注入可控时钟供单测。生产者（`enqueueOrderRequest` 按值盖章、`executeSignal` 两腿同一 `enq_ms` 盖章）与消费者（bridge）都调 `orderAgeNowMs()`，**严格同域**。
- **生产装配**：`FutuModuleAssembler` 在 `_arb_bridge.setDeps(deps)` 前注入 `deps.arb_order_session_allowed`：`sp->_coordinator && !isSectionBreakActive() && isOrderSubmissionAllowed(c, code)`。裸单测未注入该 hook 时回退不检查本 hook（仍受相位/enabled/年龄门约束）。
- **统一消费/清排收口**：`ArbExecutionBridge::drainOrdersUnlocked(ctx, now_ms, allow_open, allow_close, session_gate_enabled)` 调用 `_deps.async_arb->processPendingOrders`，**每次把队列全部弹空**，回调开头做门禁判定：
  - **开仓 (`!is_close`)** 必须同时满足：`allow_open`（`use_spread_arbitrage && !closing_flatten && async_arb->isEnabled() && trading_state != null && phase==QUOTING && qphase==NORMAL`）、`session_gate_enabled` 下 `arb_order_session_allowed` 为 true、年龄未超上限（`now_age >= enqueue_ms` 且 `now_age - enqueue_ms <= max_order_age_ms`，默认 3000ms，setter 供测试配置；时钟回拨 fail-closed 拦截）。
  - **纯平仓 (`is_close`) 逃生红线**：只要 `allow_close == true`（非 closeout 活跃 flattening 的主流程路径恒 true）就**不受 `qphase` 风控相位、不受年龄门禁、不受时段 hook 拦截**，继续走原 `live_pos` 方向校验/过冲 clamp/FAK 对手价/`OrderRouter` 平仓提交；仅 `closing_flatten` 或外层 closeout/休市/启动中止 `drainQueueOnly` 窗口 `allow_close=false` 时丢弃并释放 `close_in_flight`。
  - **拦截丢弃时**：累加 `_gate_dropped_orders`；若 `_deps.arb_manager` 非空且 `pair_id` 非空调 `onArbSignalDropped(pair_id, order.is_close)` 幂等释放对应通道 `in_flight`；对开仓请求若 `_deps.order_router` 中同 pair 有已在途 `open` 族套利单（`cancelByPair(ctx, pair_str, 1)` 返回值 `>0`）则撤该 pair open 在途并 `markLegRejected` 防裸腿；丢弃日志 1s 限频。绝不输出 `stra_cancel_all`。
  - 放行的请求进入 `executeOrderRequestUnlocked`——原 `processPendingOrders` lambda 函数体**逐字搬迁**（同价去重、FAK 对手价、OrderRouter 下单、失败反撤、pair tag/tracker 登记、限流/STP 处理全不变）。
- **主流程顺序与外层跳过**：
  - `onTick` 保持原执行顺序：`pushTick`（在 `!use_spread_arbitrage || closing_flatten` 早退检查之后）→ 持仓回填 → 残腿过期清理 → MM 快照同步 → 新门禁 `drainOrdersUnlocked` → `processOrphanLegs`（孤儿腿对冲属减仓逃生，**绝不因风控 qphase 拦截**）→ `in_flight` 超时与过冲撤单清理。
  - 当 `!use_spread_arbitrage || closing_flatten` 早退前先调 `drainOrdersUnlocked(allow_open=false, allow_close=!closing_flatten, session_gate_enabled=false)` 清队再 return。
  - `UftFutuMmStrategy::on_tick` 第 6 步外层 `if` 保持原条件调 `_arb_bridge.onTick`，新增 `else` 分支调 `_arb_bridge.drainQueueOnly(ctx, now_ms)`（`allow_open=false, allow_close=false` 清队并释放 `in_flight`），保证 closeout/小节休市/启动中止期间队列不冻结、恢复后零重放。

### B-3（P1）：GLFT `maxSpreadMult` 与 runaway 停报解耦
- `SpreadOptimizer::computeBaseSpread(const SignalContext& ctx, double* raw_unclamped_out = nullptr) const`：新增默认 `nullptr` 可选出参，写出 `lo/hi` clamp 前（非有限已回退 `lo` 后）的原始基础宽度 `spread`；返回值仍走原 `std::clamp(spread, lo, hi)`，单参调用数值逐比特不变。
- `computeOptimalQuote`：`demand_mult = (params.base_spread > 0 && isfinite(raw_base_spread)) ? (raw_base_spread / params.base_spread) * spread_mult : result.spread_mult`（含低置信度 `_smoothed_spread_mult` 后的真实未封顶总需求倍数）；`runaway_ratio = (isfinite(pause_spread_mult_ratio) && pause_spread_mult_ratio > 1.0) ? pause_spread_mult_ratio : 1.0`（存储参数不改，readback/契约不动）；`runaway_pause = !isfinite(demand_mult) || (demand_mult > params.max_spread_mult * runaway_ratio)`。
- 效果：默认参数下需求乘子在 `[0, maxSpreadMult]`（含 `[2.7, 3.0]` 正常高宽保护区间与恰好 `3.0`）内**不再自停**；仅真实未封顶需求突破 `maxSpreadMult` 才 runaway 停报；显式配 `ratio>1.0` 按更大缓冲生效。`coordinator.yaml` 仅改注释、保留 `pauseSpreadMultRatio: 0.9` 键，`CONFIG.md` 同步说明。

### B-4（P1）：锁板/单边盘口早退与 `_price_stale` 撤 MM 存量（不碰平仓逃生单）
- `StrategyCoordinator::preCheck`：非有限 tick（`!isfinite(bid)||!isfinite(ask)`）与单边/锁板分支（`bid<=0 || ask<=0`）在 `return false` 前，对 `_quoters` 中 `tc.code` 对应 `FutuQuoter` 调 `cancelAll(ctx)`。`cancelAll` 只撤本 Quoter 的 A 原生对或 B1/B2 主槽 + scout 槽（内部 `tryMarkPendingCancel` 去重幂等、经 `_cancel_req_hook` 计撤单请求），**不触碰 `OrderRouter`/`CloseoutExecutor` 的任何平仓或对冲单**。
- `UftFutuMmStrategy::handleCoordinatorTick` 的 `if (!_coordinator || _price_stale)`：统一在 return 前对所有 `_quoters` 调 `cancelAll(ctx)`（`_coordinator` 为空时仍保留原 `RISK_HALTED` 设置与 FAIL-SAFE 日志）。
- timer 断流兜底 `FutuRuntimeOps::onCloseoutTimer`：在入口处若 `s._price_stale.load()` 为 true，先对所有 `s._quoters` 幂等 `cancelAll(ctx)`（调用方 `closeoutTimerLoop` 已 `try_lock` 持有 `_cb_mtx`，锁序单向不变）。`s._price_stale` 仅在 `onChannelReady` 置位、首个有效 mid tick 在 `handleMarketDataUpdate` 清除，**正常清淡合约盘中无 tick 不会误置 stale 撤单**。

### B-7（P2）：zombie 撤单与重探收窄为 zombie MM localid 定向撤
- `UnifiedOrderTracker` 新增**非虚**方法 `std::vector<uint32_t> getZombieLocalIds(const std::string& code) const`：锁内遍历 `_zombie_slots`，筛 `order.isActive() && order.isZombie() && order.isMMOrder() && order.code == code`，返回 `order.order_id`（不改虚表）。
- `StrategyCoordinator` 将私有 `resolveOrderCodeForCancelAll` 替换为私有非虚 `uint32_t cancelZombieMMOrdersTargeted(wtp::IUftStraCtx* ctx, const std::string& code)`：取 `getZombieLocalIds(code)`，对每个有效 `lid` 调 `orderApiCall([&]{ return ctx->stra_cancel(lid); })`，每次尝试**无论 true/false** 均调 `_risk_monitor->recordCancelRequest()`（与既有撤单请求计数口径一致），返回尝试次数。
- 替换 `processCancelMaintenance` 中**全部 3 处** `stra_cancel_all(orig_code)`：首次升级兜底（原 `:1792`）、超 `maxHold` 30s 温和重探（原 `:1834`）与封顶前 `zombie_latch_reprobe_ms` 正常重探（原 `:1866`，同属 zombie 重探缺口一并收口）。状态机、闩锁计时 `it->second` 更新、`alive_zombies` 释放与告警节流节奏全部保持不变。

### B-8（只读核查，不改代码）
逐条对照当前代码核实：① taker 冷却（已有 `FixTakerReduce.PureExitAndShortCooldownOnBlockedNot30s` 等锁定现行语义，改动属风险冷却参数语义变更）；② `RiskCoordinator::_forceFlatPass`（`RiskCoordinator.cpp:212`）在途扣减/grace（属强平扣减数学，非零风险文案修正）；③ IRREVERSIBLE 受控人工恢复入口（属风控恢复语义）；④ 信号 `valid` 传播与 Vol gap `vol_tier`（属信号/门禁行为）；⑤ 非 anchor 随 anchor 跳价保护撤单（报价行为）；⑥ `CorrelationManager` 同品种跨期精简与 `smoothUpdateHedgeRatio` EMA（对冲比数值行为）；⑦ `BilateralQuoteStats` 全天/段内累加器分离（统计口径）；⑧ C1 性能（`appendBilateralLine` 位于 `StrategyCoordinator.cpp:100` 仍由 `:2081/2105` 同步调用、`FutuRiskMonitor.h:825/826/831` 3 个 `atomic_flag` 自旋锁——异步落盘需新建线程属架构改动）。
**结论：8 个子项均涉及交易/风控/信号/统计数值语义或引入新线程，无符合「零风险小项」标准者，本批一律不改代码**，如实登记核查结论留待后续专项评审。

## 五、构建、测试与回测验收门禁（上线前全部必须通过）

1. **构建**：ext4 **全新空目录** `/root/v23b_src` + `/root/v23b_build` 全量 Release 构建（`WtFutuCore`、`WtUftCore`（含 A 阶段未变的配对代码整包一致）、`WtBtRunner`、`WtUftRunner`、`WtDataStorage`、`WtDataStorageAD`、`TestUnits`、`TestUnitsCore`、`TestUnitsUft`），`-j 8`（15GB 内存安全并行度），确保构建源码树与当前工作树全部代码文件 sha256 一致。
2. **测试**：
   - `TestUnits`（新增 B-1/B-3/B-4/B-7 专项用例后全量运行，预期总数 = 521 + 新增数，**0 失败**）、`TestUnitsCore` 52/52、`TestUnitsUft` 37/37（若撞已知既有 `ReviewTraderAdapter` 偶发并发 flake 则按规则复跑留档并如实记录）；
   - UI `test_hotparam_api.py` pytest 16/16、ops `test_ops_scripts.py` 49/49（均在 ext4 隔离拷贝树）；
   - `python3 scripts/check_config_schema.py`：`Keys in source` 保持 **100 / 44**；`python3 src/WtFutuCore/ui/futu-ui/check_fields_sync.py`：`rc=0` 且输出 `PROTOCOL FIELD SYNC OK`；
   - `nm -D` 核验 `libWtFutuCore.so` 导出 `createStrategyFact`/`deleteStrategyFact`，`IUftStraCtx` 等虚表头与 HEAD 无改动；新增测试在旧代码上反向验证关键断言必失败（至少对新逻辑关键分支做一次反向 mock 验证或等价证明）。
3. **回测（B 组属有意行为修复，不硬求与 v2.1 旧基线 sha 相等，但必须确定性、健康、勾稽无误）**：
   - 用优选参数（现模板已写 `baseSpread=15, pt=1, W_max=20`，`retreat` 3 跳/5s）跑多区间 ×2（第 1 周 w5、第 1 天 d1、跨周 xw3）以及 A/B2 代表组，固定 `WT_BT_SEED=42`，断言每组两次 `trades/closes/funds/positions.csv` sha256 100% 一致、`unknown=0`、`baseSpread` 生效断言通过、独立盈亏勾稽 `identity_err` 与 `cp_match_err` 为 0；
   - 如实汇报修复后与 v2.1 优选净盈亏的差异（B-3 runaway 不再 2.7 倍自停可能改变成交与盈亏轨迹，属预期行为修复，须如实披露而非粉饰）。

---

## 六、B 组验证通过后：非交易窗口一次性线上切换方案（A-2 + A-4 线上 + A-5 + A-6 远端清理）

1. **窗口硬检查（不满足则拒绝执行，绝不盘中强启）**：
   - 远端当前时间不处于夜盘交易时段（21:00–23:00）与 22:58 closeout 前后窗口、不处于 `08:35–08:45` / `20:35–20:45` 值守重启窗口前后 10 分钟，且当日 closeout 已完成（查 Runner 日志最近 closeout `COMPLETED` 或无活跃 DRAINING/ASSESSING/EXECUTING）；
   - 若 B 组完成时仍在交易/closeout 窗口（例如今晚 23:00 前），**备好一键脚本与回滚脚本并通过 dry-run 校验后暂停在线上执行前**，在汇报中给出精确的安全窗口执行方式，待窗口到达或用户下令再执行线上切换。
2. **切换顺序（同一窗口内严格按序）**：
   - **步骤 1：构建官方 5 件套包**：从本地干净 commit 后的源码（含 UFT 配对与 B 组修复）导出到 ext4 全新目录（不用脏 `/mnt/d` 直接编译；保证 `git archive` 或干净副本构建，`manifest.json` 记录 commit 与 sha256），用官方 `scripts/deployment/build_futu_release.sh` 生成 5 件套 Release 包与 `patchelf` `$ORIGIN` 校验；上传到远端独立新 staging 目录 `/home/ubuntu/deploy_staging/vXX_<TS>/`，远端核对 5 文件 sha256、`ldd` 无 `not found` 且 `libWtUftCore.so` 解析到本 staging 包。
   - **步骤 2：线上配置与文件切换**：对线上 `config.yaml`、`coordinator_ec.yaml`（用已演练脚本，备份到 `$R/bak_vXX_<TS>/` 整目录备份含 5 件套原文件与这 3 个 yaml 原文件），用远端校验脚本预检配置（无重复键、策略唯一性预检、`useBilateralQuote=false`、`quoteMode=B1`、`maxDelta=20<24`、`maxConsecutiveSameSide=5`）。
   - **步骤 3：5 件套原子替换 + 一次官方重启**：在 `WtRunnerFutu` 同目录 `.new_<TS>` 写入 5 文件并核对 sha → 原子 `mv` 5 文件 → 用官方 `scripts/deployment/wt_restart.sh`（已在 12-25 线上版 `90c7f5d5`）执行**一次**官方重启（失败不自动重试、不自动回滚，立即转人工与只读诊断）。
   - **步骤 4：Runner 上线健康验收（通过后才做 UI）**：单实例运行（确认 CTA `./WtRunner` 未受影响仍运行）、`/proc/<pid>/maps` 加载新 inode、`Trader login succeed` / `Trading channel ready`、`CONFIG-AUDIT` 各启用策略 `unknown=0`（`read_missing` 检查并报告）、`maxConsecutiveSameSide=5` 生效、无新增 `SIGSEGV`/`double free`、两启用策略 `Effective ... baseSpread` EC 为 `15.0` 且 MA 仍为 `3.0`（未被模板覆盖错）、EC retreat 日志/参数为 `3/5000`、`fixed` 快照覆盖仍为空。
   - **步骤 5：UI 同步与重启（A-5）**：备份线上 UI `main.py` 与 `web/` 三件套 → 上传仓库同源 4 文件核 sha → 用官方 `start_ui.sh` 重启**期货 UI 中间件**（精确 PID 锁定 `uvicorn main:app` 且 cwd 为 `dist/monitor/futu-ui/middleware`，绝不动期权 UI PID `937579` 与 CTA）→ 验证 `:8080` HTTP 200、三静态 URL sha 与新文件一致、`/api/state` 返回两策略在线且数据字段正常；失败立即用备份回滚 UI 并恢复旧 UI。
   - **步骤 6：A-6 远端收尾（窗口内）**：只清理经核对无用的过期 staging 子目录（如 `f1f5_b2ead813`，保留回滚备份目录不动）；SSH 密码由用户本人线下 `passwd` 修改；`:8080` 保持现状。
   - **回滚方案**：若步骤 4 Runner 健康验收不通过且无法当场定位安全恢复，按预先列出的完整回滚程序把 5 件套恢复为 `$R/bak_vXX_<TS>/` 内旧 5 件套、恢复 `config.yaml`/`coordinator_ec.yaml` 备份并执行一次官方 `wt_restart.sh`（回滚执行前需明确安全条件与通知用户，不盲目自动循环重启）。

---

## 七、执行结果与验收实录（2026-12-29 23:40 CST 全部完成；本地 commit 均未 push）

### 1. 本地 Git commit 序列（`origin/master` 始终保持 `8fdb528c`，全程零 push）
| Commit（前 10 位） | 内容 |
|---|---|
| `cb60e3bf55` | `feat(uft)`：原生 quote 双腿独立 localid 配对与归属登记（3 文件） |
| `f92f0ad4a3` | `refactor(quoting)`：A/B1/B2 单对报价、统一 retreat、scout 与业务子目录重构（285 代码文件路径） |
| `1001548ce3` | `chore(config,docs)`：配置脚本与 AGENTS/README/CONFIG/归档文档适配 |
| `0b3b335727` | `tune(config)`：A-3 模板写入 `baseSpread=15.0, protectTicks=1.0, obligationMaxSpreadTicks=20` + `CONFIG.md` 同步 |
| `05c0e95a56` | `fix(risk)`：B-1/B-3/B-4/B-7 修复与单测、B-8 核查结论、文档更新（官方 release 构建对应 commit，`git_dirty=false`） |

### 2. B 组测试与反向红测验收（ext4 全新目录 `/root/v23b_src` + `/root/v23b_build`，`-j 8`）
- **全量 Release 构建**：`WtFutuCore`、`TestUnits`、`TestUnitsCore`、`TestUnitsUft`、`WtBtRunner`、`WtUftRunner`、`WtDataStorage`、`WtDataStorageAD` 全部来自同一构建树；测试源码树与提交文件逐字节比对一致。
- **测试套件结果**：
  - `TestUnits` **535/535 全过**（基线 521 + 新增 14：`B1ArbQueueGate.*` 7 项、`B3SpreadRunaway.*` 2 项、`B4LockedBookAndStalePrice.*` 3 项、`B7ZombieTargetedCancel.*` 2 项；并更新了 4 个旧守卫测试断言对齐新语义）。
  - `TestUnitsCore` **52/52**，`TestUnitsUft` **37/37**（未撞已知偶发 flake，无需豁免重跑）。
  - UI `test_hotparam_api.py` **16/16**，ops `test_ops_scripts.py` **49/49**。
  - `scripts/check_config_schema.py` `rc=0` 且 `Keys in source` 保持 `config: 100 / coordinator: 44`；`check_fields_sync.py` `rc=0` 输出 `PROTOCOL FIELD SYNC OK`；`nm -D` 导出 `createStrategyFact`/`deleteStrategyFact`；`src/Includes` 与框架公共虚表头零改动。
- **旧逻辑反向验证（红测）**：在同一构建树上仅把 4 处核心门禁切回旧行为（B-1 取消门禁直接透传/外层跳过不清队、B-3 恢复 `>= max*0.9` 判旧 `spread_mult`、B-4 关闭单边与 timer stale 撤 MM、B-7 改回 `stra_cancel_all`），增量重编后跑 16 个目标用例：
  - **15 个失败**（B-1 6/6 非保护类、B-3 2/2、B-4 3/3、B-7 新增 2/2 + 更新 2/2 守卫测试全红），新代码下全过。
  - 唯一在旧逻辑下也通过的是 `B1ArbQueueGate.PureCloseEscapeNeverBlockedByRiskPhaseOrAge`——它本就是守护「纯平仓逃生不被风控相位/年龄门卡死」红线的保护测试，两边通过符合设计。
  - 恢复修复源码后增量重编，`libWtFutuCore.so` sha256 与红测前**逐字节一致**（`539b4015801523e6...`），再次跑全套 `TestUnits` 535/535 通过。

### 3. 多区间确定性回测结果与 v2.1 对比（有意行为修复，不硬求 sha 相同，要求确定/健康/勾稽无误）
全部 5 组 ×2 运行（`WT_BT_SEED=42`、同一构建产物、base 口径与 `/root/run_v21_bt.py` 完全一致）：**两次运行 4 CSV sha256 100% 一致**、`unknown=0`、`baseSpread` 生效校验通过、`run_single` 原生 `identity_err=0.0` 与 `cp_match_err=0.0`、`no_old_pos_err=0`、退出码 0。
| 组别 | v2.1 净收益 | v23b（B 组后）净收益 | 差值 | v23b 日度净收益 | v23b 期末残余总持仓 |
|---|---|---|---|---|---|
| `B1_bs15_pt1_w20_d1` | +124,164.60 | **+126,477.60** | +2,313.00 | `[126477.6]` | 0 |
| `B1_bs15_pt1_w20_w5`（第 1 周 5 日） | +208,279.40 | **+201,414.00** | -6,865.40 | `[126477.6, 10435.4, -15588.0, 32960.2, 47128.8]` | 4 |
| `B1_bs15_pt1_w20_xw3`（周外 3 天） | -30,529.60 | **-81,937.40** | -51,407.80 | `[-39059.0, -37969.6, -4908.8]` | 0 |
| `A_bs15_pt1_w20_w5` | +100,615.00 | **+93,055.40** | -7,559.60 | `[54104.0, -106423.8, 17599.4, 42217.8, 85558.0]` | 0 |
| `B2_bs15_pt1_w20_w5` | +89,745.20 | **+77,016.00** | -12,729.20 | `[74681.6, -21662.6, -23939.8, 17954.0, 29982.8]` | 2 |

- **差异归因（日志实证）**：这些回测里 `useSpreadArbitrage=false`（arb 发单数 0、B-1 门禁丢弃 0）、zombie 升级/重探 0 次、单边/非有限盘口早退撤单 0 次——B-1/B-4/B-7 在这些回测路径上**零触发**；轨迹变化 **100% 来自 B-3**（旧逻辑把 `[2.7,3.0]` 保护性加宽误判 runaway 频繁撤光停报，`w5` 区间 `pause/SpreadOptimizer` 相关日志从 v2.1 的 95 条降到 1 条、`xw3` 从 31 条降到 1 条）。
- **风险如实披露**：B-3 不再自停后，宽加宽区间的保护性挂单价差暴露时间变长，周外 3 天亏损从 -3.05 万扩大到 -8.19 万（与 E-3 一贯提示的周外风险同源）。线上 EC 采用用户拍板的 `15/1/20 + retreat 3/5s` 参数，必须按报价占空比、库存驻留与残余锁仓做上线后灰度盯盘。

### 4. 线上一次性切换实录（2026-12-29 23:18–23:25 CST，安全非交易窗口）
- **窗口判定**：切换前夜盘 22:58 closeout 已进入 `CLOSEOUT_COMPLETED`，23:00 收盘后 `Throughput: ticks=0/s, quotes=0/s, orders=0/s`，现场平静，距次日 `08:25`/`08:40` cron 超 9 小时。
- **A-2 5 件套整包上线**：官方 `scripts/deployment/build_futu_release.sh --workdir /root/v23_rel_work --out /root/v23_rel_out --jobs 8` 从 `05c0e95a` 干净树构建（`git_dirty=false`、`patchelf=true`）。远端备份到 **`WtRunnerFutu/bak_v23_20261229_231904`**（旧 5 件套 + 旧 `config.yaml`/`coordinator_ec.yaml` + `backup_sha256.json`），同目录原子 `os.replace` 替换并核 sha、`ldd` 无 `not found`。官方 `dist/monitor/wt_restart.sh` **只执行一次（rc=0）**：停止旧 PID `878874`，启动新 PID `955814`（5 秒后 `login succeed`）。
- **上线 5 件套 sha256 前 16 位**（磁盘与 `/proc/<pid>/maps` inode、`exe` inode 均核对一致，无 `(deleted)` 旧映射）：
  - `WtUftRunner`：`1059caa086d9b85d`
  - `libWtUftCore.so`：`6aab233da7219bc5`
  - `uft/libWtFutuCore.so`：`de86779fbb62e0bb`
  - `traders/libTraderEsunny.so`：`3ae66ca036aa295a`（网关源码未变，与旧包逐字节相同）
  - `parsers/libParserEsunny.so`：`981783e0258cd612`（同上）
- **A-3 / A-4 配置生效实证**（`Logs/Runner_2026-12-29.log` 23:19:06 段）：
  - EC：`FutuHotParam[futu_mm_ec_live] Effective INE.ec2701: baseSpread=15 baseQty=10` 与 `INE.ec2612` 同 `15`；`SpreadOptimizer: 2 optimizers, baseSpread=15, maxDelta=20 (soft)`；`coordinator_ec.yaml` `retreatTicks=3/5000` 已补丁生效。
  - MA：`baseSpread=3`、`maxDelta=20 (soft)`（原 `3.0` 报价与 retreat 保持不动）。
  - 两策略 `Config validation passed (0 errors, 0 warnings)`、**不再出现** `portfolio_max_delta(30)`/`[HOTPARAM-CHECK]` 告警；热参快照 `version`（EC 8、MA 14）不变、`fixed={}`、`per_contract={}`、`overlaid_fixed=0`。
  - `[CONFIG-AUDIT]` 5 个来源全部 `unknown=0`（硬门全过）；`coordinator` 两份与 `spread_arbitrage_ec` 均 `read_missing=0`。`config.yaml` 两份为 `read_missing=6`，经日志逐条核实就是那 6 个 v2.1 新增默认安全键（`quoteCancelRetryMs`、`quoteMinIntervalMs`、`scoutCancelBudgetRatio`、`scoutEnabled=false`、`scoutMoveCancelTicks`、`scoutOffsetTicks`），纯信息性缺省值提示（§5.4 已记录）。
  - 启动瞬间因进程内存夜盘 COMPLETED 状态未跨进程持久化而补触发一次 `Night closeout`，因持仓全为 0 立即 `CLOSEOUT_COMPLETED`，**全程 0 笔平仓发单**；当前两策略持仓 `pos_bod=0` / `Total delta=0`、`QUOTING_RESUMED`、`Trading channel ready`，CTA `WtRunner` 与期权进程未受影响（crontab 15 行与两条 `40` 分值守行原样）。
- **A-5 FutuConsole UI 同步**：
  - 首轮 23:21:37 脚本按仓库 `start_ui.sh` 内部 `sleep 2` 返回码 `1` 触发了自动回滚——事后查明根因是 `start()` 固定 2 秒判定早于实际冷启动完成时间、且超时未杀子进程，导致立即回滚覆盖文件与尚在启动的 uvicorn 子进程交错产生误导性 ImportError。旧 UI 回滚后 HTTP 200 正常，Runner 未动。
  - 随后改用无重叠安全脚本 `remote_switch_ui_v2.py`（先精确 PID 停干净并确认 `:8080` 释放 → 原子装 6 文件 → 忽略 `start_ui.sh` 内部 2s rc 自行轮询 40s）：**一次通过，未回滚**。新 UI PID `959855` 单实例、pidfile 一致；HTTP `/`、`/app.js`、`/styles.css` 返回体 sha 与仓库文件一致，`/app.js` 含 `bodyObj.ref_version` CAS；`/api/health` `EC`/`MA` 均 `connected` + `has_snapshot=true`；`:8080` 仍为 `0.0.0.0:8080`，`futu_ui.env` 未改；期权 UI 与 CTA PID 不变。当前有效回滚备份目录：`dist/monitor/futu-ui/backups/pre_a5_v2_20261229_232504`。
- **A-6 远端 staging 清理**：删除 `/home/ubuntu/deploy_staging/f1f5_b2ead813`（6.1M）与 `bt_clock_280cac95`（6.2M）；`WtRunnerFutu/bak_*` 回滚备份目录清理前后均为 4 个（一个未删，含本次 `bak_v23_20261229_231904`）。`deploy_staging/` 下现仅保留本次新包 `v23_05c0e95a_20261229_231848`（含 `health_report_verified.json`、`rollback_runner_manual.sh` 备查）。

### 5. 回滚路径（人工专用，绝不自动执行）
- **Runner + 配置整包回滚**（仅在 `23:12–08:20` 非交易窗口由人工明确执行）：
  `ssh ubuntu@129.211.5.54` 后运行：
  `bash /home/ubuntu/deploy_staging/v23_05c0e95a_20261229_231848/rollback_runner_manual.sh /home/ubuntu/projects/wondertrader/dist/WtRunnerFutu/bak_v23_20261229_231904 --confirm-manual-rollback`
  该脚本会先硬校验时间窗口与备份完整性、恢复 5 件套 + 2 yaml 后再执行一次官方 `wt_restart.sh`。回滚必须整包连同配置一起退，严禁单退 `libWtFutuCore.so`。
- **UI 回滚**：备份文件在 `dist/monitor/futu-ui/backups/pre_a5_v2_20261229_232504`（仓库新版前）或 `pre_a5_20261229_232137`（最初旧线上 6 文件原样）。恢复 `main.py`/`futu_ui_client.py`/`web/` 三件套后用当前仓库版 `start_ui.sh`（或干净停止 `uvicorn main:app` 后 `start_ui.sh start` 并轮询 30s HTTP）拉起，勿盲信 `start_ui.sh` 2 秒返回码。

### 6. 留给用户本人的线下事项（不阻塞本次上线闭环）
1. **SSH 密码轮换**：本机 `~/.ssh/id_rsa` 密钥免密已实测正常，请本人尽快在服务器终端执行 `passwd` 修改 `ubuntu` 密码（改完密钥登录不受影响）。本方案全程未接触/打印明文密码或任何 token。
2. **仿真账户保证金补足**：仿真 `20018`（资金不足拒单）按拍板由本人线下补足仿真保证金；参数侧 `baseQty=10`、`portfolio.maxDelta=20`、`maxConsecutiveSameSide=5` 已按拍板设置到位。
3. **公网安全收敛（可选，另议）**：`:8080` 按拍板保持 `0.0.0.0` 现状；若后续要收敛，建议优先安全组限源 IP 或 SSH 隧道，再考虑 HTTPS 反代与告警 webhook（需用户提供 webhook URL）。
