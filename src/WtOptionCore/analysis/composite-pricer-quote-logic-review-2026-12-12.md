# CompositeOptionPricer 定价报价逻辑专项复核

- 日期：2026-12-12
- 对象：`src/WtOptionCore/CompositeOptionPricer.{h,cpp}`（2241 行）及其上游定价 `OptionPricer2`、`OptionGrid`，下游消费 `ControllableTradingGrid` / `check_markets` / `OptionQuoteManager`
- 对照源项目：`/mnt/d/gf_pc/WonderTrader/quantbox/quantbox/strategy/optioncore/CompositeOptionPricer.cc`
- 证据纪律：全部结论来自源码；标注 ✅ = 本次由我直接读码（两边函数体）验证；⚠️ = 子代理报告、我未逐行复核；未采信任何 .md 分析文档
- 未执行编译与测试（`/mnt/d` 为 drvfs）；结论为静态代码复核
- **二次复核（18:44）**：§1–§4 以"与源项目对照"组织；§7 以**本项目自身需要**为准绳重判每一条，给出超越源项目的改进设计，最终优先级以 §7.3 为准
- **第三轮复核（19:20）**：他人指出的 4 处瑕疵 + 2 项遗漏缺陷已逐条回源核验。本报告受影响的只有 §7.2-3 / §0-2 的「只剩对冲器」表述（已补限定），另新增一项**直接进入本报告报价链**的缺陷：`ToxicitySignal` 按合约毒性检测恒不触发，其加宽因子是 `getRiskWidenFactorByCode` 的唯一外部输入（§8.2）。完整处置见总报告 §10。

---

## 0. 结论摘要

**定价（理论价）侧：数学自洽，未发现量纲或方向错误。** 合成远期、Black 定价、put-call parity 腿、vega 口径（元/波动率点）、FAST 增量更新、报价侧单位换算彼此一致；`vega()=bc.vega(T)/100`（每 1 波动率点）× `sprd_atmvol`（波动率点）= 元，**不存在 StressAnalyzer 那种 100 倍量纲错**。

**报价（our market）侧：方向、单位、取整、交叉保护均正确，且保护强于源项目**（多了 `bid>ask` 撤单、0 价/非有限输入拦截、深度门）。报价恒满足 `bid ≤ theo ≤ ask`（由 shift clamp 到 ±halfSpread 在结构上保证）。

**问题分三类（按本项目自身需要，不按与源项目的差异）**：
1. **硬缺陷（与源项目是否一致无关，必须修）**：期货腿无单笔量上限（用 `max_pos_fut` 而非 `max_qsize`，样例配置下可达 2 倍）；`__getOptionCosts` 交叉项用带符号 delta（`sprd_corr=0` 时潜伏）；期货腿缺成交防抖与手续费项；下游 `FUTQMODE off` 不撤期货挂单；重试缺口与静止批次 TTL/重试不执行。
2. **源项目做法本身不够、应做得更好**：排队量报价门当前是死代码（源项目是二值门，本项目已有 10 档深度可做期望收益判断）；teenie 只看最优价不看深度；**风险响应饱和**——shift 被 clamp 到 ±halfSpread、软缩量默认关闭（`risk_shrink_start=1.0`）、`min_quote_qty` 地板为 1，重度风险下报价层**价格维度**无边际响应（**19:20 补限定**：并非「只剩对冲器」，见 §8.1）；单边盘口直接停报（有报价义务的合约会静默停报）。
3. **当前优于源项目、不应回退**：QM_ON 受 δ 带约束、auto-close 不锁存、FAST/SLOW 要求 fit 完成、成交后 back-away 而非撤单、`bid>ask` 撤单与输入校验。详见 §7.4。

---

## 1. 定价侧核查（理论价）

| 环节 | 结论 | 证据 |
|---|---|---|
| 合成远期 | 公式正确：`syn = K + (C_mid − P_mid)/df`，`synSprd = ((C_ask−C_bid)+(P_ask−P_bid))/df`，按 1/spread 加权，期货中价同池 | ✅ `OptionGrid.cpp:857-882` |
| 远期准入 | **单点即可锚定**：`validCount >= effectiveMinStrikes()`，默认 1（`min_strikes_for_synthetic=1`）→ 单个行权价 parity 或单条期货中价即可置 forwardReady，噪声直接进 Black 远期 | ✅ `OptionGrid.cpp:893`、`ExpiryData.h:254`、`CompositeOptionPricer.h:186` |
| 远期缓存 | 仅缓存非 NaN，每 cycle 清空 | ✅ `OptionGrid.cpp:791-799,971` |
| Black 定价 | `BlackCalc(type,K,F, vol·√T, df)`；theo 取 `max(0, value)` | ✅ `OptionPricer2.cpp:900-903` |
| parity 腿 | `val = other.theo + sign·df·(F−K)`，delta `±df`，其余 greeks 复制 | ✅ `OptionPricer2.cpp:879-895` |
| parity 腿 theta | 复制成立的前提是 rate=0，当前 `thetaPerDay(0, vol)` 确实传 0 → 自洽；若将来接入真实利率，parity 腿 theta 会差 `r·df·(F−K)/365` | ✅ `OptionPricer2.cpp:907` |
| vega 口径 | `vega()=bc.vega(T)/100`（每 1 波动率点）；`vegaTW=vega/√max(5/252,T)`；与源 `OptionPricer2.cc:629` 一致 | ✅ `OptionPricer2.cpp:905,911` |
| 波动率混合 | `vol=curve(K,F)·atmvol`，按 gvv_weight 混合并对 0 权重短路（避免 0·inf）；非有限 theoVol 直接 `priced=false`（不用 1% 兜底） | ✅ `OptionPricer2.cpp:940-960,1010-1017` |
| FAST 增量 | `theo += δ·dF (+½γ·dF²)`，`δ += γ·dF`，forward 同步；`|dF|>` 阈值则全量重算；vega/theta 在 FAST 不更新 | ✅ `OptionPricer2.cpp:1069-1085` |
| 日历口径 | `maturity=(bdays+intraday)/252`，贴现用日历日/365 → 双日历；theo 与 IV 反解共用同一 T（自洽），仅贴现因子口径不同 | ✅ `ExpiryData.cpp:107,175-177` |

---

## 2. 报价侧核查（computeOurMarkets，`CompositeOptionPricer.cpp:1013-1433`）

执行顺序：过期/未启用/输入校验（`:1017-1066`）→ 成本与半价差（`:1069-1085`）→ `shiftRaw=alpha+adj+ddAdj`（`:1103`）→ clamp 到 ±halfSpread（`:1123`）→ `center=mid+shift`、`bid/ask=center∓half`（`:1125`）→ sticky（`:894-911`）→ `bid==ask` 展宽（`:1146`）→ 成交冲击 back-away（`:1155-1170`）→ 报价模式/δ带/近月（`:1185-1243`）→ teenie（`:1274/1306`）+ passiveTouch（`:1280/1312`，仅 shift≠0）→ 报价量（`:940-978`）→ 末次取整（`:1291/1323`）→ 交叉撤单（`:1339`）→ panic 撤双边（`:1363`）。

| 检查项 | 结论 | 证据 |
|---|---|---|
| 买卖方向 | 正确。ddAdj：净多 delta 月份压低 call 报价、抬高 put 报价（`expiryDeltaSkew`）；`delta_risk2=-sign(δ)·pgn·cost`、`vega_risk2=-pgn_v·cost` 方向均使减险侧变激进 | ✅ `QuoteRiskHelpers.h:53-56`、`:1948,1960`、`:1994` |
| 半价差单位 | `our_cost`（元）= √(δ²s_f² + vega²s_v² + 2·δ·s_f·vega·s_v·corr)/2 + fees；`halfSpread=max(our_cost,(0.5+sticky_base)·tick)` | ✅ `:834-856,1085` |
| tick 取整方向 | 买价不高于 mid、卖价不低于 mid；与源 `cc:1144-1165` 逐行等价（递归时传 FLT_MAX/0，即"只修正一格"而非严格封顶——两边一致） | ✅ `:71-85` vs 源 `cc:1144-1165` |
| 取整时机 | 取整是最后一次价格变换（冲击→teenie→passive→取整），正确 | ✅ `:1291/1323` |
| 交叉保护 | 三道：pricer `withdrawCrossedPair`（`bid>=ask` 撤双边）、CTG 合并后（`ControllableTradingGrid.cpp:330-336`）、OQM STP（`OptionQuoteManager.cpp:155-159`）。源项目只有 `bid==ask` 展宽，无 `bid>ask` 检查 | ✅ |
| 0/负/非有限价 | `inputs_good` 要求 mid≠0、市场双边>0、alpha/adj 有限；`rejectInvalidQuote` 拦非有限成本/半价差 | ✅ `:1044-1051,1104-1120` |
| 过期合约 | `daysToExpiry()<0` → 清 ourMarket + deactivate | ✅ `:1019-1026` |
| panic | 期权腿撤双边；**期货腿不撤**（CTG 在 panic 下保留期货 desired，注释称 by design） | ✅ `:1363`、`ControllableTradingGrid.cpp:404-412` |

---

## 3. 与源项目的语义偏离（影响报价正确性的按风险排序）

| # | 偏离 | 当前 | 源项目 | 后果 | 可信度 |
|---|---|---|---|---|---|
| 1 | 期货腿单笔量上限用错字段 | `min(erc.max_pos_fut, …)`（`:1488-1489`） | `min(erc.max_qsize, …)`（`cc:1546-1547`） | 样例配置 `max_pos_fut=10 / max_qsize=5` → 期货单笔挂单可达上限的 2 倍 | ✅ |
| 2 | 期货腿无 QuoteMode / 主月限制 | `erc.enable` 即对所有月份双边报价（`:1434-1526`） | AUTO 仅 `exp==m_prop_primary_exp` 报价，ON 才无条件（`cc:1540-1548`） | 非主月对冲腿也挂单，库存与敞口大于源 | ✅ |
| 3 | teenie 缺"盘口量小于我方量则不越过最优价"分支 | `teenieCapPrice = min(our, mkt+ts)`（`QuoteRiskHelpers.h:113-118`） | `teenie_amt=tick; if(mkt.sz()<our_sz) teenie_amt=0;`（`cc:1799-1811`） | 盘口最优档挂量小于我方量时，当前仍会越过最优价 1 tick 抢队 | ✅ |
| 4 | 价差相关项用带符号 delta | `delta=black_greeks.delta()` 进交叉项，`abs` 赋值在其后且为死赋值（`:843-848`） | `delta=std::abs(...)` 后进交叉项（`cc:1229-1232`） | `sprd_corr≠0` 时 put 的 halfSpread 偏差；样例配置 `sprd_corr=0.0` → 当前潜伏 | ✅ |
| 5 | 报价门 `__compute_interesting` 未接线 | 定义在 `:979-1002`，全工程零调用点，恒返回 true | 盘口排队量门：`size_at_price<max_size_ahead(10)` 或 `size_ahead<max_size_ahead_inside(50)`，否则撤该侧（`cc:1778-1797`，调用点 `cc:1869-1878/1937-1946`） | 场外报价一律放行，挂单更远离盘口、逆向选择风险更高 | ✅ |
| 6 | 期货腿缺成交防抖 | 无 lastbuy/lastsell 处理 | 保留 `ask=max(fill+1tick,ask)`、`bid=min(fill−1tick,bid)`（仅注释掉 back-away）（`cc:1528-1543`） | 期货腿成交后可能立即被同价反向穿价 | ✅ |
| 7 | 期货腿风险调整与核心价差丢手续费 | `adj=-pgn·|0.5·sprd_fut|`（`:1994`）；`primary_future_spread=erc.sprd_fut`（`:626`） | `mrkp_fut=fees+|cost|`（`cc:2466`）；`__getFutureMarkup=sprd_fut+2·fees`（`cc:915-918,937`） | 期货报价偏窄、风险调整幅度偏小 | ✅ |
| 8 | onFill 不清 ourMarket / 不 deactivate | 只记 lastbuy/lastsell + 触发重算（`:2001-2016`） | `ourmkt.clear(); otd->setActive(false);`（期权 `cc:2629`、期货 `cc:2658`，注释"deactive immediately upon fill"） | 成交后原挂单保留到下一轮 compute，靠 back-away 改价而非撤单 | ✅ |
| 9 | shift 被 clamp 到 ±halfSpread | `clampQuoteShift`（`:1123`） | 无上界：`bid=mid−max(0,cost−s)`、`ask=mid+max(0,cost+s)`（`cc:1294-1295`） | `|s|≤half` 时两边完全等价；`|s|>half` 时当前响应被截断（大 alpha/大风险不再继续拉宽） | ✅ |
| 10 | `min_quote_qty` 地板可越过持仓限额 | `return max(bid_size, min_quote_qty)`（`:961-972`） | 无地板（`cc:1740-1752`） | `min_quote_qty>` 剩余额度时超限报价；`ceil` 使 1 手时收缩失效。默认与样例配置均为 1 → 当前不可见 | ✅ |
| 11 | QM_ON 也受 δ 带约束 | `QM_ON && is_within_delta_band`（`:1222-1224`） | ON 无条件双边，δ 带只作用于 AUTO（`cc:1376-1388`） | 强制报价模式下漏掉带外合约 | ✅ |
| 12 | auto-close 不锁存 | 只改局部 `qmode`（`:1200-1205`） | `otd->setQuoteMode(CLOSE)` 写回（`cc:1389-1390`） | 仓位回落后自动恢复双边报价（源会停在 CLOSE） | ✅ |
| 13 | pricer 级 sticky 默认值 | `sticky_base=0.0 / improve_retreat_ratio=1.0`（`.h:170-171`） | 0.5 / 3.0（XML:50-51） | 绕过策略层直接用 pricer 时完全不粘价；策略层默认 0.5/3.0（`HftOptionStrategy.cpp:254-255`）→ 生产不受影响 | ✅ |
| 14 | vega 归一化改 delta 分桶 | 0.05 宽桶 + `repDelta`（`:1669-1697,1754`） | 逐持仓精确 delta（`cc:2243-2266`） | 桶级误差；`pgn` 接近 `shrinkStart` 阈值时可能翻转方向（源为逐持仓 `instr1 != instr0` + 精确 `delta1`，当前以桶中心 `repDelta` 代替，桶宽 0.05 → 指数参数误差 ≤0.025） | ✅ |
| 15 | FAST/SLOW 准入门更严 | `ed->isValuesReady()`（forward 且 fit，`:467,550`） | `ed->isForwardReady()`（`cc:662,766`，注释"不需要 fit ready"） | 首次拟合完成前不出价（源注释明写 "We do not need fit ready to quote"，当前为有意修复） | ✅ |
| 16 | total_risk 含 L3 shift | `delta_risk+vega_risk+…`（`:1982-1986`） | 仅 `vega_risk2+delta_risk2−cov`，L3 被注释丢弃（`cc:2442`） | 当前激活了源项目注释掉的 L3 通道（v3 复活）；另当前对 `cov=h/markup` 加了除零保护，源无保护 | ✅ |

---

## 4. 下游消费链新发现

| # | 严重度 | 问题 | 证据 | 后果 |
|---|---|---|---|---|
| 1 | 高 | `FUTQMODE off` 只 `setActive(false)`，不撤单 | ✅ `HftOptionStrategy.cpp:6020-6023`；`ControllableTradingGrid.cpp:406` `if(!utd->isActive()) continue;` 直接跳过 `check_markets` | 期货挂单留在交易所，裸露 delta。对比期权腿 QM_OFF 会清 ourMarket → UT_CANCEL → 撤单（`:1189-1193` + `check_markets.cpp:14-28`） |
| 2 | 中高 | "撤单成功 + 新单失败"后 desired 被镜像成 current，重试只覆盖部分场景 | ✅ `InstrumentTradingDataBase.h:91-94`（`txns>0` 即 `m_currentMarket=m_multiMarket`）；CTG 用 `getCurrentMarket()` 比较（`ControllableTradingGrid.cpp:350,353`）；OQM 先撤后发，发送失败不计 txns（`OptionQuoteManager.cpp:453-500`） | **存在拒单重试闭包**：OQM 在整单被撤且零成交（`:662-666`）与 entrust 拒单（`onOrderRejected :722-726`）时置 `m_retryPending`，CTG `drainPendingQuotes:741-757` 绕过 `check_markets` 直接重驱 `updateOrders(false)`。**但三个缺口**：① 重试预算 `m_rejectRetryCount < m_rejectMaxRetries` 耗尽后不再重试；② 非拒单型失败（如 `sendSingle` 因 0 价/未接网关返回 id==0）不置位，无重试；③ 当批 `m_pendingQuotes` 为空时 `drainPendingQuotes:689` 提前 return，重试闭包根本不执行 |
| 3 | 中 | theo < 1 tick 时买价写成 `PriceSize(0, sz>0)` | ✅ `round_to_tick_by_side` 在 `mid<tick` 时 return 0（`:71-85`）→ `:1291-1295` 写入 0 价买单；`PriceSize::empty()` 只看量（`OptionValues.h:151`）；OQM `sendSingle` 拒 0 价（`OptionQuoteManager.cpp:924`） | 买边实际无报价（深虚值，可接受）。**空转范围（20:05 收窄）**：`m_currentMarket` 镜像有 `txns > 0` 门槛（✅ `InstrumentTradingDataBase.h:92-94`），而 `updateOrders` 仅在 `id != 0` 时 `++txns`（✅ `:503-507`）——0 价买边被 `:924` 拒后 id==0，不计 txns。因此**当 0 价买边是该批唯一差异时**（卖价未变、无撤单）`txns == 0` → 不镜像 → 下一批 `check_side(desired(0,sz), current 空)` 走 `!d_empty && c_empty` → **UT_NEW，每轮复现**；若同批另有腿成交使 `txns > 0`，则 (0,sz) 随整市镜像、下一批 `check_markets.cpp:26-29` 比价量相等返回 UT_NONE，不再空转。改 `eraseBids()` 仍更干净（让 desired 侧直接为空，不再依赖镜像副作用），但后果不是「无条件每轮」 |
| 4 | 中 | TTL 与拒单重试都只在 `updateOrders` 被调用时执行，而静止批次根本不调 | ✅ TTL 块在 `OptionQuoteManager.cpp:116-151`；`updateOrders` 的调用点只有 `ControllableTradingGrid.cpp:721,728`（有 pending quote 时）、`:744,752`（重试闭包）与 `HftOptionStrategy.cpp:5933`（cancel-only）；而 `drainPendingQuotes:689` 在 `m_pendingQuotes.empty()` 时直接 return | 行情静止（desired 与 current 全等）时 TTL 与重试闭包都不执行：挂单可无限期留存，被拒的报价也不会补回 |
| 5 | 低 | OQM STP 命中 `return 0` 不撤旧单 | ✅ `OptionQuoteManager.cpp:155-159` | 上游已有两道交叉保护，基本是死分支 |
| 6 | 低 | OQM 量下限 `max(1, sz·scale)` | ✅ `OptionQuoteManager.cpp:163-166` | `scale_factor<1` 对 1 手无效 |
| 7 | 未闭环 | 单边 quote 意图与交易所 quote API 替换语义 | ✅ **代码路径已确证（20:05 升级）**：`updateOrders` 每侧调 `sendSingle`（`:503`）；QS_PAIRED 下它构造**一腿量为 0 的 pair 意图**（`:925-928`）；期权侧 `sendQuote` 绑定到 `OrderGateway::submitQuote`（✅ `OptionTradingGrid.cpp:129-135`）；而 `OrderGateway::submitQuote` 仅在**非** (Paired && quoteCapable) 时才拆单（✅ `:84-86` vs `:88-101`），网关注释自述「Paired + venue quote-capable (options) → quote handler (quoteInsert); everything else (futures, buy_sell, …) → order handler」（`:55-65`）。且 `QS_PAIRED=0` 是默认值（`OptionQuoteManager.h:85-86`）、期权默认 paired（✅ `OqmConfigLoader.cpp:44-45`） | **期权单边更新确实会以「一腿量为 0 的组合报价」进入交易所 quote API**；交易所若按整对替换处理会抹掉另一腿。**仍未知的是交易所语义本身**（模块内无法判定）——`OrderGateway.h:88-90` 注释称单边 quote insert「field-invalid」，该判断来自 12-09 期货 field-error-15 事故，**未必适用于期权**。**20:05 复核驳回**了「已在 Gateway 层闭环」的说法：所引 `:88-101` 拆分与 `:105-113` `submitLeg` 正是**期货/非 quote-capable 路径**（12-09 修复对象），不覆盖期权默认路径 |

---

## 5. 修复建议（初版：以来源项目对齐组织）

> 本节是初版结论。二次复核后按项目自身需要重排的**最终优先级见 §7.3**，其中多条"对齐源项目"的建议已被更强的设计取代（例如不必照搬源项目的二值排队门与固定 tick sticky）。

**P0（报价正确性/裸露风险，1–2 天）**
1. 期货腿量上限改用 `erc.max_qsize`（与源一致），或显式确认 `max_pos_fut` 是有意口径。
2. `FUTQMODE off` / UTD inactive 时不要 `continue`，改为清 desired 让 `check_markets` 产生 UT_CANCEL（与期权腿、disabled 分支一致）。
3. 补齐重试缺口：重试预算耗尽或非拒单型失败后仍能补单（建议 CTG 改读 OQM `m_orderMarketTracker` 作为真实状态，或在 `drainPendingQuotes` 早退前先跑重试闭包）。

**P1（与源项目语义对齐，3–5 天）**
4. teenie 补 `mkt.sz() < our_sz → amt=0` 分支（`QuoteRiskHelpers.h:113-118` + `:1274/1306` 调用点）。
5. `__getOptionCosts` 交叉项改用 `abs(delta)` 并删除 `:848` 死赋值。
6. 期货腿补 QuoteMode / 主月限制与成交防抖；`primary_future_spread` 与 `risk_adjustment_future` 补手续费项。
7. 明确 `onFill` 是否保留"成交即撤单 + deactivate"（源项目行为）；若放弃，补注释说明改用 back-away 的取舍。

**P2（能力补齐）**
8. 接线 `__compute_interesting`（需新增 `max_size_ahead` / `max_size_ahead_inside` / `interesting_ticks` 配置 + 五档深度查询），用回放 A/B 观察成交率与逆向选择。
9. theo<1tick 时直接 `eraseBids()` 而非写 0 价买单，消除空转。
10. 复核 `sprd_corr≠0` 场景（当前配置为 0，#4 处于潜伏）。

---

## 6. 未验证事项

- 未编译、未运行测试；所有结论为静态读码（含两边函数体逐行对照）。
- 第 3 节 #14–#16 与第 4 节 #4 已于复核后回到源码逐行验证（源 `cc:2243-2266`、`cc:662`、`cc:2442`，以及 `ControllableTradingGrid.cpp:689-757`），标注已升为 ✅。
- 仍未验证：第 4 节 #7（交易所对单边 combined quote 的替换语义，超出模块范围）。
- 源项目 `longbeach` 头文件不在树内，`inside_or_at` / `get_size_at_price` / `get_size_ahead` 的实现未能核对。
- 交易所对单边 combined quote 的替换语义超出 `src/WtOptionCore` 范围。

---

## 7. 二次复核：以项目自身需要为准绳的重判

源项目是**参照物，不是标准**。本节按本项目自己的四条目标重判每一条：
**A 风险可控**（报价不能把组合推向更坏的风险，且重度风险下仍有边际响应）、**B 义务合规**（有义务的合约不能因行情残缺或风控门静默停报）、**C 成交质量**（报价位置要反映排队成本与逆向选择）、**D 可维护可观测**（参数语义明确、默认值与生产一致、异常路径可解释）。

### 7.1 重新分档

| 档 | 条目 | 判据 |
|---|---|---|
| **保留**（当前优于源项目，不回退） | QM_ON 受 δ 带约束（§3-11）、auto-close 不锁存（§3-12）、FAST/SLOW 要求 fit（§3-15）、成交后 back-away 而非撤单（§3-8 的方向）、`bid>ask` 撤单与输入校验（§2）、cov 除零保护（§3-16） | 源项目做法在本项目会重现已发生过的生产问题，或与报价义务冲突（理由见 §7.4） |
| **修复**（确属缺陷，与源项目是否一致无关） | 期货腿无单笔量上限（§3-1）、价差相关项符号（§3-4）、期货腿缺成交防抖（§3-6）、期货腿丢手续费（§3-7）、`FUTQMODE off` 不撤单（§4-1）、重试缺口（§4-2）、静止批次 TTL/重试不执行（§4-4）、theo<1tick 写 0 价买单（§4-3） | 违反 A/B/C 中至少一条，与源项目无关 |
| **超越**（源项目做法本身不够） | 排队量报价门（§3-5）、teenie（§3-3）、风险响应饱和（§3-9 的另一面）、vega 分桶（§3-14）、sticky（§3-13）、期货腿 QuoteMode（§3-2）、min_quote_qty 地板（§3-10）、单边盘口停报（§2 输入校验）、back-away 固定 1 tick（§3-8） | 源项目的解法是启发式或静态规则，本项目有条件做得更好 |

### 7.2 "超越"条目的设计方向

1. **排队量报价门**：源项目是二值门（`size_at_price < max_size_ahead` 或 `size_ahead < max_size_ahead_inside` 即放行，否则撤该侧；默认阈值 10/50 为子代理报告 ⚠️）。本项目 `OptionMarket` 已存 10 档深度（✅ `OptionData.h:34-66`，含 `getBidLevel/getAskLevel`），**无需新数据管线**即可做期望收益判断：估排队位置 → 成交概率 → `期望edge = P(fill)·edge − (1−P)·逆向选择成本`，阈值可配；同时把源项目硬编码的 `interesting_ticks` 参数化。现状 `__compute_interesting` 恒返回 true 且零调用点。
2. **teenie**：源项目 `mkt.sz() < our_sz → 不越过最优价` 是单档启发式。应改为**深度感知**：仅当越过最优价的期望收益 > 1 tick 成本、且不会显著推高被逆向选择概率时才越过；并明确"不越过"≠"不报价"（当前 teenie 关闭时正常报价，源项目关闭时该侧完全不报价——本项目行为更合理，应保留）。
3. **风险响应饱和（本次新识别的结构性问题）**：shift 被 clamp 到 ±halfSpread（`:1123`），软缩量默认关闭（`risk_shrink_start=1.0`），`min_quote_qty` 地板为 1（`:961-972`）→ **|pgn| 超过 1 之后报价层价格维度不再有任何边际响应**。**19:20 复核补限定（见 §8.1）**：`__computeQuoteSize`（✅ `CompositeOptionPricer.cpp:940-978`）仍受 `max_pos_stk - stk_pos` / `max_pos_opt - opt_pos` 硬持仓余量约束，`BatchQuoteValidator`（✅ `HftOptionStrategy.cpp:1809`）仍可否决整批，期货对冲器也在工作——**并非「风险处置只剩对冲器」**。准确表述：价格维度封顶；数量维度只有硬持仓余量上限（总量约束，不随 `|pgn|` 渐进收缩）；批次否决与对冲器仍在工作。核心结论（价格维度无边际响应）不变。改进：让 cap 随风险递增（如 `cap = halfSpread·(1 + k·max(0,|pgn|−1))`），并默认开启软缩量（地板仍为 1，但价格更远），使重度风险下报价仍能继续远离。
4. **vega 归一化**：源项目 O(期权×持仓) 精确、当前 0.05 分桶近似。建议改为**按 delta 排序 + 前缀和**（O(n log n)、精确），既消除阈值附近的方向翻转风险又保住性能——比源项目两头都好。
5. **sticky**〔**20:05 更正：原「移到取整之后」的建议已撤回**〕：原文称「取整以 theo 为参考，会把粘住的报价再拉回一格，等于粘性被部分抵消」——**不成立**。✅ `round_to_tick` 是 `std::round(px/tick)*tick`（`optioncoretypes.h:78-81`），对已在网格上的输入恒等；而粘性引用的 `our_q.px()` 来自上一轮**已取整**后写入的 `multmkt`（期权 `:1291`→`:1295`、`:1323`→`:1327`；期货 `:1476-1477`→`:1506/1510`），**必然在 tick 网格上**。因此 `round_to_tick_by_side(our_q.px(), …)` 只会走两条分支：`mid < tick_size` 返回 0（theo<1tick 场景，见 §4-3）与 `px1 > mid`（BID）/ `px1 < mid`（ASK）向网格内收一格——后者正是防止报价越过理论价的安全网，**对粘性是保护而非削弱**。**反向风险**：若真把 sticky 移到取整之后，当 theo 下跌穿过我方粘性买价时，买价会被粘在 theo 之上（卖价同理粘在 theo 之下），**反而制造定价错误**。**保留的部分**：把固定 tick 粘性带改为与排队位置/成交概率挂钩（`:861` `sticky_base * tick_size * m_stickyScale`）仍是有效增强，只是不动取整先后顺序。
6. **期货腿 QuoteMode**：源项目"AUTO 仅主月"是静态规则；本项目期货腿实质是对冲腿（CTG 注释"they are the hedge leg"），应改为**按对冲需求驱动**——由 delta 缺口决定是否挂、挂哪一侧、挂多少，而不是按月份；同时补齐 AUTO/ON 语义（当前 `computeOurMarketsFuture` 只看 `utd->isActive()`，FUTQMODE 的 AUTO/ON 区分被吞掉）。
7. **min_quote_qty 地板**：保留义务地板，但必须 `min(min_quote_qty, 剩余额度)`，且缩量用 round 而非 ceil（`ceil` 使 1 手时缩量完全失效）。
8. **单边盘口**：当前 `inputs_good` 要求市场双边 > 0（比源项目严），单边盘口直接停报。对有报价义务的合约这是合规风险。改进：单边有参考时用"对手价 + parity/远期"推算参考价并加宽价差继续报价，而不是停报。
9. **成交后 back-away**：源项目"成交即撤双边 + deactivate"与报价义务冲突且放大撤改 TPS；当前固定 `trade_shock_ticks=1`、窗口 `trade_shock_interval=60s`（✅ `.h`）。改进：按成交毒性（OFI/TradeBias、成交价偏离 theo 的幅度）自适应 back-away 幅度、按时间衰减、只退被击中的一侧。**并补护栏**：back-away 在 `:1155-1170` 不受 ±halfSpread 约束，60s 窗口内的陈旧成交价可能把报价钉在远离 theo 的位置，需加"不超过 k×halfSpread"的限制。

### 7.3 修正后的最终优先级

**P0（风险裸露 / 硬缺陷，1–2 天）**
1. `FUTQMODE off` / UTD inactive 不撤期货挂单（§4-1）。
2. 期货腿单笔量上限：`min(max_qsize, 持仓余量)`，当前用 `max_pos_fut` 相当于没有单笔上限（§3-1）。
3. 重试缺口：预算耗尽 / 非拒单型失败 / 静止批次不补单（§4-2、§4-4）。

**P1（正确性与合规，3–5 天）**
4. `__getOptionCosts` 交叉项改 `abs(delta)`、删死赋值（§3-4）。
5. 期货腿补成交防抖与手续费项（`UnderlyingTradingData::getFees(price)` 已存在，✅ `UnderlyingTradingData.h:155-156`）（§3-6、§3-7）。
6. 静止批次仍要跑 TTL 与重试闭包（§4-4）。
7. 单边盘口不停报，改为加宽报价（§7.2-8）；`min_quote_qty` 不得越过剩余额度（§7.2-7）。
8. theo<1tick 时 `eraseBids()` 而非写 0 价买单（§4-3）。

**P2（成交质量与风险响应，1–2 周）**
9. 排队量期望收益门（用现成 10 档深度）（§7.2-1）。
10. 深度感知 teenie（§7.2-2）。
11. 风险响应饱和：cap 随 |pgn| 递增 + 默认开启软缩量（§7.2-3）。
12. back-away 自适应 + `k×halfSpread` 护栏（§7.2-9）。
13. vega 归一化改精确前缀和（§7.2-4）。

**P3（工程，择机）**
14. sticky 粘性带与排队位置/成交概率挂钩（§7.2-5；**取整先后顺序保持不变**，原“移到取整之后”已于 20:05 撤回）；pricer 级 sticky 默认值与生产一致（§3-13）。
15. 期货腿按对冲需求驱动报价（§7.2-6）。
16. auto-close 加迟滞带（进入 `>thresh`、退出 `<thresh/2`），避免在阈值附近单边/双边来回切换。

### 7.4 明确不应回退到源项目的四点

1. **QM_ON 受 δ 带约束**：当前注释记录了 12-03 实盘发现的"qmode=on 时 delta 带不起作用、带外期权也参与报价"问题，是有意的生产修复；回退会重现该问题。若确需强制报价，应加显式 override 开关，而不是取消 δ 带。
2. **auto-close 不锁存**：源项目把合约锁在 CLOSE 直到外部改回，会出现"仓位已回落仍只挂单边"的死锁（当前注释也记录了 B11b 的死锁修复）；应保留每轮重算，只补迟滞带。
3. **FAST/SLOW 要求 fit 完成**：源项目明写"不需要 fit ready"，本项目曾因此在启动期用默认/bootstrap IV 报价并引发拒单风暴（`computeValues_FAST` 注释记录的 11-25 事件）；不应回退。若要恢复早盘报价，应改为"拟合前用加宽价差报价"而不是直接报价。
4. **成交后不撤单**：源项目"成交即撤双边 + deactivate"与报价义务冲突，且每次成交都触发撤改、放大 TPS 压力；应保留 back-away 方向并做自适应，而不是回退。

### 7.5 本次复核新增的未验证点

- 源项目 `max_size_ahead` / `max_size_ahead_inside` / `interesting_ticks` 的默认值来自子代理报告（⚠️），我只核实了 `__compute_interesting` 的函数体机制（✅ 源 `cc:1778-1797`）。
- §7.2 中的改进设计（期望收益门、深度感知 teenie、cap 随风险递增、前缀和 vega、按对冲需求驱动期货腿）均为**设计提案**，尚未实现、未经回放验证；落地前建议用 `dist/WtBtFutu` 回放做 A/B（成交率、逆向选择、撤改次数、义务达成率四项）。

---

## 8. 第三轮复核（19:20）：本报告受影响的部分

本轮输入为他人指出的 4 处瑕疵 + 2 项遗漏缺陷。逐条回源核验后，**4 处瑕疵全部成立**（其中「100µs 漏通知 P1→P3」为部分接受），**2 项遗漏缺陷全部成立**。完整处置见总报告 `source-code-audit-2026-12-12.md` §10；本节只记录与本报告报价链直接相关的部分。

### 8.1 风险响应饱和的限定（对应瑕疵 3）

原文「风险处置只剩对冲器」**过绝对**，已就地修正（§0-2、§7.2-3）。✅ 核实：

- `__computeQuoteSize`（`CompositeOptionPricer.cpp:940-978`）仍受 `max_pos_stk - stk_pos` / `max_pos_opt - opt_pos` **硬持仓余量**约束；
- `BatchQuoteValidator`（`HftOptionStrategy.cpp:1809`）仍可否决整批报价；
- 期货对冲器（`OptionHedgeCoordinator` 多腿 + 冷却 + 在途抑制）仍在工作。

**准确表述**：`|pgn| ≥ 1` 后，**价格维度**封顶（shift 被 clamp 到 ±halfSpread）；**数量维度**只剩硬持仓余量上限——那是总量约束，不随 `|pgn|` 渐进收缩；批次否决与对冲器仍在工作。

**对优先级的影响：无。** §7.3 的 P2-11「cap 随 |pgn| 递增 + 默认开启软缩量」解决的是「价格维度无边际响应」，该结论不受限定影响；限定只是收窄了「数量维度」与「其他防线是否存在」这两点。

### 8.2 ToxicitySignal 恒不触发 —— 直接进入本报告报价链的缺陷〔P1〕

总报告 §10.2.1 的完整证据在此只列与报价链相关的部分：

**缺陷**：`ToxicitySignal::onFill`（`Signals/RiskSignals.cpp:26-64`）在 push 新记录（`:33`）后遍历 `hist` 做 resolve（`:36-49`），而 `hist` 已含刚 push 的新记录——它与自身同价比较，`:39` / `:44` 两个不等式恒为假，`adverse` 保持 false，`:42` / `:47` 把它标为已决。随后 `:53-56` 的反向计数循环从 `hist.rbegin()`（即这条最新、`adverse=false` 的记录）开始，`else break`（`:55`）在首元素就退出 → `m_consecutiveAdverse[code]`（`:57`）**恒为 0**。

**第二处独立缺陷**：即使 resolve 循环跳过新记录，最新记录仍保持 `resolved=false`（`Signals/RiskSignals.h:28-34`），反向计数循环首元素仍是它、仍 `break` → 计数仍恒为 0。正确写法是对未决记录 `continue` 而非 `break`。**两处各自独立成立，任一处单独存在都足以让该功能恒不触发。**

**为什么本报告必须记**：`getWidenFactorByCode`（`:134-139`）有且仅有一个消费点——`CompositeOptionPricer::getRiskWidenFactorByCode`（✅ `CompositeOptionPricer.cpp:2232-2239`，`:2236` 取 `std::max`），其返回值进入报价加宽链路。也就是说，**报价侧的按合约毒性加宽这一路输入恒为 1.0**，报价链路上存在一条从不出力的分支。

**当前唯一仍在工作的**：`onBatchEnd`（`:84-103`）的全局成交频率加宽（`:96` `totalRecentFills > m_maxFillRatePerMin`），判据用 `hist.size()`，不区分方向也不区分合约，是纯频率门。`getAction()` 的 Panic 升级（`:113-121`）读 `m_consecutiveAdverse`，同样永不触发。

**生产已启用（更正复核意见）**：✅ `dist/WtRunnerOption/config.yaml:262-263` `type: Toxicity` / `enable: true`（`max_adverse_fills: 3`、`panic_adverse_fills: 6`、`widen_factor: 2.0`）；`src/WtOptionCore/config/option_strategy_full.json:220-231` 与 `analysis/evidence/prod_config_cleaned_20261212.yaml:284-285` 同为启用。复核所称「当前 dist/ 配置未启用」不成立。

**与本报告 §7.2-9 的关系**：§7.2-9 提出「按成交毒性（OFI/TradeBias、成交价偏离 theo 的幅度）自适应 back-away」。需要注意的是，现有的 `ToxicitySignal` 本应是这条能力的现成载体，但它当前恒不触发，且其判定基准（**下一笔成交价**，`:39` / `:44`）本身也不严谨——相邻两笔成交间隔可长可短，价格变化可能来自市场整体移动而非本次成交的逆向选择。**正确基准应是成交时刻的 mid / theo（markout）**。因此 §7.2-9 若落地，应重新设计判定基准，而不是简单修复 `ToxicitySignal` 的两处缺陷后直接复用。

**建议**：修两处缺陷 + 改判定基准，作为总报告 §6.1 的 S0-10（已列入），定级 P1。

### 8.3 同批确认但属报告外的两项（交叉引用）

- **前端 cmdSeq 跨通道撞号〔P3〕**：`ui/optiontrader-ui/frontend/src/**` 14 处 `Date.now() % 100000` 与 `middleware/main.py:55-58,113` 的单调计数器 `_next_cmd_seq()` 共存于同一 `_pending_acks` 键空间，桥端 `UiBridge.cpp:483` 原样回显 cmdSeq。影响面比原意见更窄（前端 `dataReducer.ts:169-176` 不做 cmdSeq 关联，只有 REST 等待者会受损）。详见总报告 §10.2.2。
- **`test_ctg_ranking.cpp` 文件头宣称覆盖排序/TPS 但实际一条未实现**（✅ `:3-11` vs `:37,110,135,181,207,233,267`）：本报告 §4 的下游消费链包含 `ControllableTradingGrid` 排序与 TPS 限流，而该测试文件是唯一以「排序 + TPS」命名的用例集——读者会据此误判该段已被覆盖。详见总报告 §10.4。
