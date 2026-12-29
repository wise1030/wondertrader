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

## 四、阶段 3：B 组修复实施设计（B-1、B-3、B-4、B-7 + B-8 核查）

### B-1（P0）：异步套利队列风控相位/交易时段/年龄硬门禁 + 防队列积压重放
- **改动文件**：`arb/ArbExecutionBridge.h/.cpp`、`arb/AsyncArbitrageExecutor.h/.cpp`、`core/ApplicationDeps.h`、`core/StrategyCoordinator.cpp`（或装配处接线）、`core/UftFutuMmStrategy.cpp`（仅必要时调整调用条件，优先保持外层调用不动让队列每拍清排）。
- **单点收口原理**：全仓 `processPendingOrders`（`_order_queue` 唯一消费函数）只由 `ArbExecutionBridge` 调用（已 grep 核实）。因此把队列消费门禁收敛在 `ArbExecutionBridge` 内即可封死全部异步队列发单；而 closeout/taker/强平走 `CloseoutExecutor`/`RiskCoordinator`/`RiskLiquidator` 独立直通链，**绝不经过该队列，逃生链零影响**。
- **具体规则**：
  1. 抽出私有方法 `uint32_t drainPendingOrdersUnlocked(wtp::IUftStraCtx* ctx, bool allow_open, bool allow_close)` 统一弹空队列：
     - 当 `!order.is_close`（开仓/普通套利请求）：只有 `allow_open == true` 才走原发单逻辑（同价去重、`OrderRouter::submitBuy/Sell`、pair tag 登记等原逻辑完整保留）；`allow_open == false` 时**丢弃不发单**并调用 `_deps.arb_manager->onArbSignalDropped(order.pair_id, false)` 释放 `in_flight`/防双发状态，累计 `_arb_gate_dropped_orders` 并限频日志。
     - 当 `order.is_close`（平仓请求）：在 `allow_close == true` 时走原平仓安全逻辑（`live_pos` 方向不匹配即丢弃释放、过冲 clamp、FAK 对手价替换、`submitBuy/Sell`）；`allow_close == false` 时（如 closeout flattening 期间维持原「不发新套利单」语义）**丢弃但调 `onArbSignalDropped` 释放 `in_flight`** 防恢复后陈旧平仓单重放（残余裸腿由既有 orphan 对冲链接管）。
     - **每次消费都把 `_order_queue` 当前积存全部弹空**，绝不留在队列里等下个窗口重放。
  2. `allow_open` 计算条件（全部满足才放行开仓，任一不满足即拦截并清队）：
     - `_deps.use_spread_arbitrage == true` 且 `_deps.async_arb` 非空、`_deps.order_router` 非空、`_deps.arb_manager` 配置启用（`_deps.arb_manager->getConfig().enabled` 若接口可得，先核实接口签名）；
     - `_deps.trading_state` 非空且 **`_deps.trading_state->qphase == QuotingPhase::NORMAL` 且 `phase == MmPhase::QUOTING`**（fail-closed：未注入或风控 HALT/ERROR/TOXICITY/MARKET/CLOSEOUT 相位一律拦开仓）；
     - 交易时段允许：经 `ApplicationDeps` 新增非虚 `std::function<bool(wtp::IUftStraCtx*, const std::string&)> arb_open_allowed` 回调注入（装配层/`StrategyCoordinator` 接线到 `StrategyCoordinator::isOrderSubmissionAllowed(ctx, code)` 纯只读判定）；若裸单测夹具未注入该回调，默认回退到相位门判定（避免破坏旧裸夹具单测，生产装配必注入并由集成测试断言）；
     - 年龄门：请求入队时间戳 `order.enqueue_ms`（在 `ArbOrderRequest` 新增 `uint64_t enqueue_ms` 字段，`trivially_copyable` static_assert 保持成立；不影响任何 `order.timestamp` 旧字段语义）—— 由 `AsyncArbitrageExecutor` 通过统一的时钟函数 `orderAgeNowMs()` 写入，默认 `futu::steadyNowMs()`（实盘单调域），回测/单测经非虚 `setOrderAgeClock(std::function<uint64_t()>)` 注入同一时钟给生产者和消费者，**生产者写入与 bridge 比较两侧严格同域**；阈值 `max_order_age_ms`（默认 3000ms，可 setter 配置供测试），`now_age_ms - order.enqueue_ms > max_order_age_ms`（或时钟回拨异常 `now < enqueue`）视为超龄拦截开仓。
  3. `allow_close` 规则（纯平仓逃生红线）：非 closeout flattening 下 **`allow_close` 恒 true**（即使风控 `RISK_HALTED` 或开仓超龄，平仓请求也不被风控相位门禁卡死，仍走原持仓方向安全检查），只有 `isCloseoutFlattening()` 活跃平仓窗口按原语义不发 arb 单并清队释放 `in_flight`。
  4. 外层 `UftFutuMmStrategy::on_tick` 的 `_arb_bridge.onTick` 调用条件**保持原样不改**（原本在 `RISK_HALTED` 时也会调 bridge，正好保证队列每 tick 被清排，恢复后绝不重放陈旧开仓单！）；`isCloseoutFlattening()` 分支在早退前**先调用一次 `drainPendingOrdersUnlocked(ctx, false, false)` 清排并释放 `in_flight`**，防 flattening 期间队列冻结积压、closeout 结束后一次性重放陈旧开仓单。

### B-3（P1）：GLFT `maxSpreadMult` 与 runaway 停报解耦
- **代码事实**：`computeBaseSpread`（`SpreadOptimizer.cpp:285–319`）已在内部把基础宽度 `clamp` 到 `[base*min_mult, base*max_mult]`，随后 `computeOptimalQuote:106` 又乘了低置信保护 `_smoothed_spread_mult`（未再 clamp），`:251` 算 `spread_mult = result.base_spread / params.base_spread` 并在 `:255` 以 `spread_mult >= max_spread_mult * pause_spread_mult_ratio`（默认 `0.9`）判 runaway 停报。
- **修法**：
  - `computeBaseSpread` 增加可选输出参数（默认参数 `double* unclamped_out = nullptr`，非虚内部方法兼容旧调用）输出**未按 `max_spread_mult` clamp 的原始基础宽度 `spread`**（`lo/hi` 非有限与 `NaN` 守卫与原来一致）；
  - 在 `computeOptimalQuote` 计算 `unclamped_total_mult = (params.base_spread > 0 ? (unclamped_base_spread / params.base_spread) * spread_mult : spread_mult)`（真实未封顶总需求乘子）；
  - runaway 阈值：有效比例 `const double ratio = (std::isfinite(params.pause_spread_mult_ratio) && params.pause_spread_mult_ratio >= 1.0) ? params.pause_spread_mult_ratio : 1.0;`（**存储参数值不改**，不影响 readback/热参自检），runaway 触发条件为 `unclamped_total_mult >= params.max_spread_mult * ratio`（默认 0.9 归一为 1.0，即只有**未封顶需求乘子突破 `max_spread_mult` 上限**才判 runaway 停报；正常需求在 `[0, max]` 内哪怕 clamp 到接近 `max` 也不自停；显式配 `ratio > 1.0` 则按更大缓冲倍数）；
  - 更新 `pauseSpreadMultRatio` 注释（`SpreadOptimizer.h` 与 `coordinator.yaml` 注释说明：仅作为 `>=1.0` 相对上限的 runaway 倍数，`<1` 兼容清洗为 `1.0`）。
- **测试同步**：修改原靠 `ratio=0.0001` 强制触发 pause 的测试（`test_fix_coordinator_guards.cpp` `SpreadOptimizerPauseQuotingRecoversOnNextProcessQuotingWithoutSelfLock`），改为通过构造超上限的 `volatility`/低置信度或设置较小合法 `max_spread_mult` 使 `unclamped_total_mult` 真实超过 `max_spread_mult` 来触发 runaway pause（保持原三断言：当拍撤单停报、pause 持续期间清槽也不补挂、解除后下一拍 `processQuoting` 恢复挂出）；并新增单元测试断言「当 `spread_mult` 被 clamp 到 `max` 附近但未超上限时不再误触 runaway pause」「`ratio > 1.0` 自定义缓冲生效」。

### B-4（P1）：锁板/单边盘口早退撤 MM 存量与 `_price_stale` 心跳补撤（不误伤清淡合约正常无 tick）
- **改动文件**：`core/StrategyCoordinator.cpp`（`preCheck` 或 `processTick` 早退点）、`core/UftFutuMmStrategy.cpp`（timer 维护补撤）。
- **修法（严格只撤 MM 报价单，绝不碰逃生平仓单、绝不误伤清淡合约盘中正常无 tick）**：
  1. **锁板/单边盘口 `bid<=0 || ask<=0` 分支**：在 `preCheck` 返回 `false` 前，通过 `_quoters` 查找 `tc.code` 对应 `FutuQuoter`（`preCheck` 时 `tc.quoter` 尚未赋值，直接查 `_quoters` map）执行 `quoter->cancelAll(ctx)` 并 `quoter->recordRiskExemptSample(...)`（`cancelAll` 幂等且 tracker `tryMarkPendingCancel` 去重，不会重复刷物理撤单请求；只撤 `_ob_*`/`_scout_*`/A 原生对，**不碰 `OrderRouter`/`CloseoutExecutor` 的任何平仓或套利单**）；同时 `sampleBilateral` 不污染正常 inv。非有限盘口分支保持原逻辑（数据损坏单不当作盘口状态依据，或同样仅 MM 撤单保护 —— 对非有限 NaN/Inf tick 同样在返回前撤该合约 MM 存量单更安全且不影响逃生单，一并处理）。
  2. **`_price_stale` 分支与 timer 心跳**：`UftFutuMmStrategy` 的 `handleCoordinatorTick` 在 `if (!_coordinator || _price_stale)` 分支中，当 `_price_stale` 为 true 时对 `_quoters` 执行 `cancelAll(ctx)` 撤掉通道恢复后价格未就绪窗口可能残留的旧 MM 报价单；并在现有 timer 维护检查点（`closeoutTimerLoop` 调用维护的回调/函数中，非阻塞 `try_lock` `_cb_mtx` 原则不变）对 `_price_stale == true` 的时段幂等补做一次 MM `cancelAll`（去重保证只撤残余未确认单，不会误伤正常盘中无 tick 的清淡合约，因为 `_price_stale` 仅在 `onChannelReady` 置位、正常有效 tick 即清）。
- **单测**：构造锁板 tick（`bid=0, ask>0` 或反之）验证 MM 主槽与 scout 单收到撤单、`OrderRouter` 中非 MM 单收到 0 次撤单；恢复双边盘口后下一拍正常恢复报价；`_price_stale=true` 分支验证 MM 单被撤、平仓单不受影响。

### B-7（P2）：zombie 撤单与温和重探收窄为 MM localid 定向撤
- **代码依据**：全 `WtFutuCore` 中 `UnifiedOrderTracker::trackMMOrder` 生产唯一调用点是 `FutuQuoter`（MM 主槽与 scout 槽），即 `_order_tracker` 里全是 MM 单池；closeout/arb 非 MM 单不经 `trackMMOrder`。
- **修法**：在 `core/StrategyCoordinator.cpp` `processAutoCancel` 中，将 `:1792`（zombie 首次升级兜底撤单）与 `:1834`（超 `maxHold` 30s 温和重探）的 `ctx->stra_cancel_all(orig_code)` 替换为：从 `_order_tracker->getOrderIdsForContract(zcode)`（或 `action` 对应 zombie 合约）筛选 tracker 中仍存在且非终态的订单 ID，逐个 `orderApiCall([&]{ return ctx->stra_cancel(lid); })` 并对每次尝试 `recordCancelRequest()`；删除不再使用的 `resolveOrderCodeForCancelAll` 若零调用（或保留若别处引用，先 grep）。撤单强度覆盖该合约全部 MM 在途单，同时**保证同 ctx 内 `OrderRouter` 管理的非 MM 单（arb/closeout）0 次被 zombie 重探扫到**（zombie 本身的追踪重试与升级状态机逻辑不动）。
- **单测**：构造 tracker 内 MM 单 + router/非 tracker 同合约单，触发首次 zombie 与 `maxHold` 温和重探，断言 MM 单收到撤单请求、非 MM 单 0 次被撤，且 `recordCancelRequest` 计数与撤单尝试一致。

### B-8（只读核查，不夹带行为大改）
- 对 B-8 列出的候选逐条 grep 当前代码核实状态（taker 冷却驱动、`_forceFlatPass` 在途 grace、信号 `valid` 传播、Vol `vol_tier`、`bilateral_stats` 写盘位置等）。**只修「已证实的纯计数/死代码笔误且修改零行为语义风险」的小项**（若需要改风控阈值语义、冷却语义或引入新线程，一律归入下轮方案不夹带本批），并在 `AGENTS.md` 与汇报中列出逐条核查结论表。

---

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
