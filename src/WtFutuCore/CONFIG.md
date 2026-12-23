# WtFutuCore 配置文件逐键说明（含热更新配置）

> 配套文档：README.md（架构与业务逻辑）。本文覆盖全部 yaml 的每个字段：
> 键路径｜类型｜示例值｜缺省｜说明（单位/效果/生效方式）。
> 行号锚点 = 解析代码位置，可对照检查。
>
> **生效时机三类**：
> - `启动`——进程启动读取一次，改后需重启
> - `热更`——实盘由 watcher 1Hz 轮询 hotparams.yaml 生效（回测不生效！）
> - `共享内存`——重启后残留旧值立即生效（见 §4 优先级链）
>
> **2026-09-19 更新（P1-4 配置单一来源）**：新增 §9「配置审计与单一来源」；
> 线上/回测配置的 `read_missing` 与 `unknown` 均已归零（四源：config / coordinator / hotparams / spread_arbitrage）；
> 键所有权表见 `AGENTS.md §19.12`；本次补录 `logging.*`、`performance.alertThrottleMs`、
> `zombieLatch.maxHoldMs`、`spread_arbitrage.asyncExecutor.*` 四组新键。
>
> **2026-12-22 参数体系治理更新（本轮已上线）**：
> - **报价参数四层优先级**（`baseSpread`/`baseQty` 字段级独立）：per-合约热参键 > per-合约静态 `contracts[].baseSpread/baseQty` > 全局热参 `base_spread/base_qty` > 全局静态 `quoting.baseSpread/baseQty`（详见 §4.4）。
> - **区间单一规格表 `param_spec`**（`FutuConfig.h`）：`baseSpread` 统一 `[0.5, 20]` ticks、`baseQty` 统一 `(0, 100]` 手，loader / 热参 bounds / 启动交叉校验三处同一来源，废除原 loader `(0,20]` 与热参 `[0.5,20]` 矛盾。
> - **单位显式键与别名**：`baseSpreadTicks` > `baseSpread` > `base_spread`，`baseQtyLots` > `baseQty` > `base_qty`（snake_case 兼容并打 deprecated warn）。
> - **公共参数块复用**：支持 `params.baseParamsFile` 外部 yaml，由 C++ 层递归合并（见 §2.4 `baseParamsFile`）。
> - **审计改为按源独立关闭**（`Source.closed`）：源名唯一化（`config.yaml@<策略id>`、`spread_arbitrage.yaml[<路径>]`），各源首次 report 后只关闭自身，不再拦截后续迟到策略源（见 §9）。
> - **配置审计生产基线**：2026-12-22 上线后全部 7 个已加载源实测 `unknown=0 read_missing=0`；`analyzerStrongAlphaThreshold`（默认 0.3）、`inFlightTimeoutMs`（默认 120000）、`fallbackMaxTotalPosition`（默认 20.0）已显式写入生产 yaml。
>
> **双示例口径（2026-09-20 核对）**：**§2.1–§2.4 的"示例"列 = 回测配置（`configbt_v5.yaml`）**；
> **§2.5 展示的是 src 样例/开发模板**（`src/WtFutuCore/config/config.yaml`，87 键，审计 present 口径见 §2.6，
> 身份为 ag2608 开发模板）；**生产权威 = 远程 dist 配置**（R15-a 规程：禁止整文件覆盖，单键热更/sed）。
> 回测/src 样例/远程生产在身份/合约、performance 阈值、closeout 时序等**多处取值不同**，请勿混用。

---

## 目录

- [§1 配置加载链路总览](#1-配置加载链路总览)
- [§2 主配置（configbt_v5.yaml / _ec_5d.yaml）](#2-主配置)
- [§2.5 生产配置示例（src/WtFutuCore/config/config.yaml）](#25-生产配置示例srcwtfutucorecfg)
- [§3 模块配置 coordinator.yaml](#3-模块配置-coordinatoryaml)
- [§4 热更新配置 hotparams.yaml（24 固定键 + 动态 per-合约键）](#4-热更新配置-hotparamsyaml)
- [§5 日志配置 logcfgbt.yaml](#5-日志配置-logcfgbtyaml)
- [§6 套利配置 spread_arbitrage.yaml](#6-套利配置-spread_arbitrageyaml)
- [§7 死键清单（配了也不生效）](#7-死键清单)
- [§8 易错点与排障速查](#8-易错点与排障速查)
- [§9 配置审计与单一来源（P1-4）](#9-配置审计与单一来源p1-4)

---

## 1. 配置加载链路总览

```
WtBtRunner/WtUftRunner -c <主配置.yaml>
 ├ replayer/env 节 → 引擎层解析 (HisDataReplayer.cpp:169-298 / WtBtRunner.cpp:80)
 ├ uft.strategy.params.* → 整体传给 strategy->init()
 │    → FutuConfigLoader::load (FutuConfigLoader.cpp:12) + 校验(:208-342)
 │        ├ params.coordinatorConfig → StrategyCoordinator::loadConfigFromVariant
 │        │                            (StrategyCoordinator.cpp:177-192)
 │        └ 各 modules.* 节 → FutuModuleAssembler 经 _raw_variant 分发各 fromVariant
 └ 实盘另起 hotparam watcher 轮询 hotparams.yaml(1Hz) → 共享内存 → on_tick drain 应用

读值语义(V8-R5): FutuConfig::readDouble/readBool 对 键缺失/VT_Null/空串/类型错
  回落默认值; readBool 支持数值型(YAML `1`→true)   (FutuConfig.cpp:16-75)

P1-4(2026-09-19) 增补：
 ├ **单一插桩点**：全部 readX 均经 `FutuConfig::readDouble/readUInt32/readBool/readString`
 │    （FutuConfig.cpp），即审计的读取记账点；各文件不再自带本地 readX 副本
 │    （spread_arbitrage 的局部助手已改走 FutuConfig，`SpreadArbitrageManagerInit.cpp`）
 ├ **读取审计**：`ConfigAudit`（FutuConfigAudit.cpp）按源展开键路径，启动打印
 │    `[CONFIG-AUDIT] tag=startup source=… present/read/unknown/read_missing`，见 §9
 ├ **覆盖映射唯一化**：策略层 → 协调器配置的 13 个字段覆盖集中在
 │    `FutuConfigMap::applyStrategyOverrides`（FutuConfigMap.cpp；原内联 11 字段）
 └ **closeout 单链化**（2026-09-19③ 批次B）：`FutuRiskMonitor::CloseoutConfig` 5 键改由
      CoordinatorConfig 单点填充（原 assembler 直读 `_config.closeout` 的第二填充链已消除，
      防 Trigger/RiskMonitor 收盘窗口判定分叉）；`SessionPhaseManager` 持 CoordinatorConfig
      指针（原 SessionPhaseConfig 值拷贝已删）；CloseoutExecConfig 保持装配期快照（执行语义）
```

---

## 2. 主配置

两个样例 schema 完全一致：`dist/configbt_v5.yaml`（ao 品种冒烟）与 `_ec_5d.yaml`
（EC 品种 5 日基线）。差异仅在数值与个别可选键。

### 2.1 replayer 节（回放引擎，HisDataReplayer.cpp:169-298）

| 键 | 类型 | v5 示例 | 缺省 | 说明 |
|---|---|---|---|---|
| replayer.mode | string | storage | 空 | storage/bin/wtp（引擎层） |
| replayer.path | string | ./storage/ | 空 | 历史数据根目录；有 store 子节则读 store.path |
| replayer.stime / etime | uint64 | 202606012000 / 202606051530 | 0 | 回测起止 yyyyMMddHHMM |
| replayer.tick | bool | true | false | 是否回放 tick（键缺失=false） |
| replayer.align_by_section | bool | false | false | 重采样 bar 按小节对齐 |
| replayer.dont_simtick_if_notrade | bool | true | false | 无成交不模拟 tick |
| replayer.fees | string | ./common/fees.json | 空 | 费率文件 |
| replayer.basefiles.session/commodity/contract/holiday | string | ./common/*.json | 必填 | 基础数据四件套 |

### 2.2 env 节（WtBtRunner.cpp:80-125）

| 键 | 示例 | 说明 |
|---|---|---|
| env.mocker | uft | cta/hft/sel/exec/uft 分派 |
| env.slippage | 0 | 仅 cta/sel mocker 使用（UftMocker 无滑点参数） |

### 2.3 uft 节（UftMocker.cpp:128-165）

| 键 | 示例 | 缺省 | 说明 |
|---|---|---|---|
| uft.module | ./uft/libWtFutuCore.so | 必填 | dlopen 策略工厂 |
| uft.use_newpx | false | false | 撮合新价模式（引擎层） |
| uft.error_rate | 0 | 0 | 模拟拒单错误率 ‱（压测 ERROR/HALT 路径用） |
| uft.match_this_tick | true | false | 当 tick 内即时撮合 |
| uft.strategy.id / name | futu_mm_ao_bt / FutuMM | 必填 | 实例 id 与工厂创建名 |
| uft.strategy.params.* | ↓ | ↓ | **策略层全部配置的入口**（下表） |

### 2.4 uft.strategy.params（策略层，FutuConfigLoader.cpp）

#### 身份与路径

| 键 | 类型 | 回测(v5/_ec_5d) / 生产(src) | 缺省 | 校验 | 说明 |
|---|---|---|---|---|---|
| anchorCode | string | 回测 SHFE.ao.ao2609 / **生产 SHFE.ag2608** | "" | E2/E3 error | 锚定合约（lead-lag 的 lead、closeout 时刻来源）；必须出现在 contracts |
| isBacktest | bool | 回测 true / **生产 false** | **false** | — | 回测开关。**缺失时 live-only 补挂在回调栈发单→mocker 迭代器失效死循环**（AGENTS §4） |
| coordinatorConfig | string | ./coordinator.yaml | "coordinator.yaml" | — | 模块开关/参数唯一权威文件路径（:35） |
| spreadArbitrageConfig | string | ./spread_arbitrage.yaml | 同名缺省 | — | 套利配置路径（:36） |
| baseParamsFile | string | (未配) | ""（不配则不合并） | 文件加载失败拒绝启动 | **公共默认参数模板文件路径**（2026-12-22 新增）。启动时若存在该键，C++ 层用 `WTSCfgLoader::load_from_file` 读取外部 yaml，并与本策略 `params` 递归合并：**同名对象递归合并，数组/标量由本策略覆盖公共模板，同名键只写入一次**（不依赖内置 yamlcpp 不支持的 `<<:` 合并锚点）。相对路径相对进程工作目录解析，生产建议绝对路径。读取后记入 `baseParamsFile` 审计键 |

#### monitor 节（MonSvr 文件监控桥）

| 键 | 类型 | 缺省 | 说明 |
|---|---|---|---|
| monitor.enabled | bool | false | MonSvr 快照桥总开关（生产 true）。**2026-12-23 起异步化**：回调线程只投递轻量 POD，独立后台 writer 线程写盘，JSON/磁盘 I/O 移出策略回调；`stradata/<sid>.json` 与 `trades.csv` 文件格式不变 |
| monitor.flushIntervalMs | uint32 | 1000 | 快照投递节流间隔 ms（内部仅时间戳比较，未到期零开销） |

#### ui 节（FutuConsole 桥，`FutuUiBridge.h/.cpp`）

| 键 | 类型 | 缺省 | 校验/边界 | 说明 |
|---|---|---|---|---|
| ui.enabled | bool | true | — | FutuConsole 桥开关（**默认 true 开启，仅显式 `false` 关闭单策略桥；回测强制不启动**）。经 `params.ui` 读取并记账，审计 `unknown=0` |
| ui.port | uint32 | 0 | `0..65535` | **仅绑定 `127.0.0.1`**；**默认 `0` = 操作系统自动分配空闲回环端口（多品种新增无需手工挑端口）**，显式填写（如 MA 8721/EC 8722）则固定绑定；实际端口自写入 `generated/param_store/ui_bridges.json` 供中间件自动接入。bind 失败仅告警不影响交易 |
| ui.intervalMs | uint32 | 1000 | 夹取 `[500, 5000]` ms | 快照推送周期（正常 tick 1Hz 节流 SeqLock POD 旁写；tick 静默 >300ms 由 200ms 定时器 `try_lock` 兜底 1Hz 刷新） |
| ui.token | string | `""` | 字符串 | 桥回环查看口令（`auth`）。中间件自动发现会按各策略自己的 `ui.token` 建连；桥对 CLI 也做同样 `auth` 校验。可另加可选键 `ui.label`（字符串）显式指定 UI/CLI 品种标签（不填则从 `anchorCode` 推导） |

> 桥的职责边界：**行情/持仓快照、事件流物理只读，绝不包含任何下单/撤单/风控指令**。热参写命令（`set_params`/`reset_to_base`/`undo_last`/`restore_state`）只有在 `params.hotparam.controlEnabled=true` 且 `controlToken` 非空时才开放，且必须再过一道独立写口令 `admin_auth(controlToken)`；默认 `controlEnabled=false` 时所有写命令直接回 readonly 错误。当前唯一接口文档见 `ui/futu-ui/README.md` 与 `docs/FUTU_OPS_MANUAL.md` §4/§9。

#### contracts[] 数组

| 键 | 类型 | 示例 | 缺省 | 校验 | 说明 |
|---|---|---|---|---|---|
| contracts[].code | string | INE.ec.ec2607 | 必填 | — | 三段式 stdCode |
| contracts[].multiplier / tickSize | double | (未配,-1) | -1=自动 | — | -1 时从基础数据回填；查不到→1.0/0.2+warn（Assembler:766-819） |
| contracts[].maxPosition | double | 50 | -1 | — | **风控硬顶（手，position 口径）**——触发 BLOCK_SIDE/HALT/AUTO REDUCE |
| contracts[].maxDelta | double | 50 | -1 | warn 若 >maxPosition | **单合约 delta 软限**——skew 归一化分母/block_add 阈值（delta 口径）；≤0 关单合约 skew |
| contracts[].targetPosition | double | 0 | 0 | — | 目标持仓，超出倾向减仓 |
| contracts[].baseSpread | double | (未配) | 0（=不覆盖） | `param_spec` `[0.5,20]` ticks | **per-合约静态基础价差**（2026-12-22 起 loader 读取）：`>0` 且区间内生效，越界（含非 0 的 `<0.5`）warn 后按 0（回退全局）处理。优先级低于 per-合约热参键 `base_spread.<code>`，高于全局热参 `base_spread`；支持别名 `baseSpreadTicks` / `base_spread` |
| contracts[].baseQty | double | (未配) | 0（=不覆盖） | `param_spec` `(0,100]` 手 | **per-合约静态基础报单量**：规则同上；支持别名 `baseQtyLots` / `base_qty` |

> 口径铁律：maxPosition 只进风控闸门；maxDelta 只进策略报价参数。二者数值可以不同
> （_ec_5d 相等），不同时 util 缩放变化（test_inventory_delta_separation 守护）。

#### quoting 节

| 键 | 类型 | 回测(v5) / **生产(src)** | 缺省 | 校验 | 说明 |
|---|---|---|---|---|---|
| numLevels | uint32 | 回测 1 / **生产 2** | 1 | E6 [1,10] | 报价层数 |
| baseSpread | double | 回测 2.5 / **生产按策略** | 2.0 | `param_spec` **[0.5,20]** ticks | 全局基础价差(ticks)。支持别名 `baseSpreadTicks`/`base_spread`。被热参覆盖时的完整优先级见 §4.4（per-合约热参 > per-合约静态 > 全局热参 > 本键） |
| baseQty | double | 回测 3.0 / **生产 10.0** | 5.0 | `param_spec` `(0,100]` 手 | 全局基础报单量(手)。支持别名 `baseQtyLots`/`base_qty`。优先级同上 |
| levelQtyMultiplier | double | 0.5 | 0.7 | W4 [0.1,1.0] | 层量衰减系数（旧键名 quoting.qtyDecay 已删）。热参 level_qty_multiplier 可覆盖 |
| levelStep | double | 1.0 | 1.0 | E7 (0,100] ticks | 层间价距 |
| stickyThreshold | double | 回测 1.5 / **生产 2.0** | 1.0 | W5 (0,10] ticks | **顶单黏性专用**（B1 收窄语义）：价格改善 ≥ improve_retreat_ratio×sticky 才重挂。热参可覆盖 |
| improveRetreatRatio | double | 2.0 | 2.0 | — | 改善侧容忍倍数（与 selfTradeCalibrator.retreatTicks 是**两个无关机制**） |
| maxPriceDeviation | double | 20.0 | 20.0 | W6 [0,100] ticks | 最大价格偏离（超限撤旧不挂新）。热参可覆盖 |
| useBilateralQuote | bool | false | false | E9 与 obligationLevel≠0 互斥 | 路径 A 双边报价接口（当前禁用，启用需专项验证——B+ 复核遗留） |
| priceProtection | bool | true | true | — | 价格保护总开关（protect_ticks 关闭应走此开关而非配 0） |
| protectTicks | double | 1.0 | 1.0 | — | 保护带宽度(ticks)：报价不得进入对手价×带内。热参可覆盖（下界 0.5） |
| qtyDecayFactor | double | 回测 3.0 / **src 样例 2.0** | 2.0 | — | qty 衰减软风控因子（R12 2026-09-04 远程生产已切 0.7，用户裁决 F1；非 src 取值） |
| obligationMinQty | double | 回测 3 / **生产 10.0** | 10.0 | E12 >0; W2 <scoutQty | 义务总深度阈值(手)：同侧总挂量低于此值强制补义务层 |
| obligationMaxSpreadTicks | double | 10 | 10.0 | — | 义务层最大带宽(ticks)（须>skewCrossMaxTicks） |
| obligationLevel | uint32 | 回测 (未配) / **生产 1** | 0 | E8 <numLevels | scout 多层义务层序号：level<此值为自由探测层(scoutQty)，==为义务层(baseQty)，之后 flexible 衰减层 |
| scoutQty | double | (未配)/_ec_5d=1.0 | 1.0 | W1 ≤baseQty | scout 层单量(手)；scout 成交=逆向信号→撤同侧义务层 |

#### portfolio 节

| 键 | 示例 | 缺省 | 校验 | 说明 |
|---|---|---|---|---|
| maxDelta | double | 50 | 50.0 | E4 (0,1e8] 组合 delta 软限——组合 skew 分母/WIDEN util。热参 max_delta 可覆盖 |
| hedgeRatio | double | 1.0 | 1.0 | E13 [0,1] 默认对冲比率（correlation beta 平滑的初值） |
| ~~hedgeDeltaThreshold~~ / ~~hedgeCooldownMs~~ | — | — | — | **死键**（loader 无读取点） |

#### risk 节

| 键 | 示例 | 缺省 | 校验 | 说明 |
|---|---|---|---|---|
| maxExposure | double | 35000000 | 35000000.0 | E5 >0 组合敞口上限(元) |
| maxDailyLoss | double | -200000 | -200000.0 | 日亏线(元)；装配取 abs 作正容忍度；触发=IRREVERSIBLE halt |
| frequency.maxOrdersPerSec | uint32 | 50 | 50 | E14 [1,500] 报单频控（P0-2 后 MM 报单经 recordOrders 计入） |
| frequency.maxCancelsPerSec / maxTradesPerSec | uint32 | 30/10 | 30/20 | 撤单/成交频控 |
| frequency.orderRatePauseMs | uint32 | 3000 | 3000 | V10-R8-a: ORDER_RATE 持续违规超此时长 → 单轨 ERROR 暂停（盘前拒单风暴护栏；0=禁用；经指数退避试探恢复） |
| frequency.maxDeltaChangePerSec | double | 50.0 | 3.0 | delta 变化率上限/s（DELTA_RATE 触发源） |
| frequency.deltaRateWindowSec / deltaRateCooldownMs | uint32 | 10/5000 | 2/15000 | delta 速率滑窗/冷却（恢复须过冷却） |
| frequency.positionHardBlockRatio | double | (未配)/_ec_5d=1.0 | 1.0 | block_add 阈值：\|delta\| ≥ contract_max_delta×ratio 时 flexible 加仓侧跳过（键名历史遗留，实际 delta 口径） |
| frequency.deltaCriticalMult / deltaWarningMult | double | 1.5/0.8 | 同左 | delta 分级告警倍数（CRITICAL/WARNING） |
| frequency.widenThreshold | uint32 | 1/2/3 | 同左 | 库存分级响应档位（**仅 widenThreshold 被读取**，RiskLimitsConfig.h；pause/flattenThreshold 无读取点，见 §7 死键区） |
| frequency.positionWarningL1/L2 | double | (未配) | 0.8/0.9 | 持仓预警档位 |
| frequency.maxConsecutiveSameSide / sameSideWindowMs / sameSidePauseMs | uint32 | 回测 (未配) / **生产 3**/3000/5000 | 5/3000/5000 | SideFillBreaker 同侧连续成交熔断参数（生产样例把连续同侧收紧到 3） |
| frequency.cooldownMs | uint32 | 30000 | 30000 | halt 恢复冷却 ms |
| frequency.checkIntervalMs | uint32 | 5000 | 5000 | 恢复尝试节流 ms |
| frequency.recoveryThreshold | double | 0.8 | 0.8 | 恢复条件：util 降至阈值以下比例 |
| frequency.maxRecoveryCount | uint32 | 3 | 3 | 每 session 恢复预算次数（D1 后下单错误不再消耗它） |
| frequency.pnlRecoveryRatio | double | 0.5 | 0.5 | 盈利恢复条件比例 |
| frequency.autoClearIrreversibleOnReset | bool | (_ec_5d true) | **false** | 日界自动清 IRREVERSIBLE halt（慎开——日亏线保险丝失效风险自担） |

#### closeout 节

| 键 | 示例 | 缺省 | 说明 |
|---|---|---|---|
| minutesBefore | uint32 | 回测 10 / **生产 2** | 5 | 白盘收盘前 N 分钟触发平仓（close_time 自动从 anchor session 推导，不可配 :154-155/Assembler:771-805） |
| nightMinutesBefore | uint32 | 回测 10 / **生产 2** | =minutesBefore | 夜盘版（无夜盘品种删键） |
| flattenPosition | bool | true | true | 是否实际平仓（false 仅停报） |
| maxRetries / retryIntervalMs | uint32 | 回测 10/3000 / **生产 10/2000** | 3/5000 | 平仓重试（生产把重试间隔收紧到 2s） |
| drainTimeoutMs | uint32 | 3000 | 3000 | 排空超时 |
| depthRatioPassive/Mid/Aggressive | double | 0.3/0.5/0.8 | 同左 | 渐进平仓三档深度比率（盘口占比） |
| sweepThresholdMs / sweepTicks | uint32 | 5000/3 | 同左 | 扫单判定（时间窗内价格移动超 ticks 判扫单→升档） |
| useFak | bool | true | true | 平仓用 FAK 单 |
| closeOnly | bool | false | false | V10-R7e/P1-2e: close-only 模式 —— remaining 向零截到 anchor 实际仓位/hedge，宁可留尾不翻向开仓（默认 false=组合净额口径，允许 close+open）；结算门禁含撤单宽限计数+200ms 静止窗，DRAIN 超时先撤三源再等待（2× 硬截止） |

#### order_control 根级键

| 键 | 示例 | 缺省 | 说明 |
|---|---|---|---|
| orderErrorThreshold | uint32 | 回测 3 / **生产样例 3**（线上实跑 1000 为 31 拒单事故临时值，待回收） | 10 | 连续下单错误计数阈值→qphase=ERROR+cancelAll（D1 后不再叠加 haltTrading） |
| maxOrders | uint32 | 32 | 32 | 最大在途订单数 |
| maxPendingPerSide | double | (未配)/_ec_5d=30 | 30.0 | 单侧最大挂单量(手)，超限撤旧+跳过 |
| ~~stpMinPriceGap~~ | — | — | — | **已删除**（2026-09-19③ 批次E，代码+yaml 彻底移除；审计白名单仅兼容远程旧文件）；STP 权威在 coordinator.modules.selfTradePrevention |

#### performance 节

| 键 | 示例 | 缺省 | 说明 |
|---|---|---|---|
| latencyThreshold | uint64(ns) | 回测 1000000 / **生产 500000** | 100000 | 监控延迟阈值 |
| enabled | bool | false | true | 开关（实际装配仍以 coordinator.usePerformanceMonitor 为准） |
| logInterval | uint32 | 回测 60000 / **生产 1000** | 1000(ms) | 输出间隔 |
| warnThresholdNs / criticalThresholdNs | uint32 | 回测 100000/500000 / **生产 500000/1000000** | 10000/50000 | 分级告警(ns)；生产按 V10-R8-c(4) 标定（本机 p99 ~330-390µs） |
| **alertThrottleMs** | uint32 | 300000 | 300000 | **P2(2026-09-17)**：同通道 CRITICAL 告警日志限频 ms（原每秒重复打印达 15448 行/日；0=不限频）。判定口径见 §9.3 窗口化说明 |

#### logging 节（P0-B，2026-09-18）

| 键 | 类型 | 示例 | 缺省 | 说明 |
|---|---|---|---|---|
| hotQuoteEnabled | bool | true | true | 热路径 debug 日志（`[QUOTE]/[STICKY]/[REQUOTE]/[TOXIC]/[SIGNAL_DECOMP]`）总开关；false=全不落盘 |
| hotQuoteSampleEvery | uint32 | 10 | 10 | 采样：每 N 次落 1 条（1=全落）。实测 1/10 使策略侧热日志 166k → 17k 行/日；采样精确度已在回测中验证（QUOTE 222,440→22,089） |

---

### 2.5 src 样例配置（`src/WtFutuCore/config/config.yaml`，87 键 = 审计 present 口径）

> 2026-10-18 远程生产快照另存为 `src/WtFutuCore/config/config_demo_prod.yaml`（不含凭据；仅作部署 demo，生产权威仍是远程 `config.yaml`）。

**这是 src 样例/开发模板**（ag2608 身份；线上 `dist/config.yaml` 由历史派生但**生产权威=远程配置**，
R15-a 规程：禁止整文件覆盖，单键热更/sed。见 §1）。
下列值 = 仓库样例当前取值（2026-09-20 核对）；回测示例见 §2.1–§2.4。

| 分组 | 生产样例取值 |
|---|---|
| 身份/路径 | `anchorCode: SHFE.ag2608`；`isBacktest: false`；`coordinatorConfig: ./coordinator.yaml`；`spreadArbitrageConfig: ./spread_arbitrage.yaml` |
| contracts | `[0] SHFE.ag2608`、`[1] SHFE.ag2612`（各 `maxPosition: 50`、`maxDelta: 30`、`targetPosition: 0`） |
| quoting | `numLevels: 2`；`obligationLevel: 1`；`scoutQty: 1.0`；`baseSpread: 2.0`；`baseQty: 10.0`；`levelQtyMultiplier: 0.7`；`levelStep: 1.0`；`stickyThreshold: 2.0`；`improveRetreatRatio: 2.0`；`maxPriceDeviation: 20.0`；`useBilateralQuote: false`；`priceProtection: true`；`protectTicks: 1.0`；`qtyDecayFactor: 2.0`；`obligationMinQty: 10.0`；`obligationMaxSpreadTicks: 10` |
| portfolio | `maxDelta: 30`；`hedgeRatio: 1.0` |
| risk | `maxExposure: 20000000`；`maxDailyLoss: -200000` |
| risk.frequency | `maxOrdersPerSec: 50` / `maxCancelsPerSec: 30` / `maxTradesPerSec: 20`；`cooldownMs: 30000` / `checkIntervalMs: 5000` / `recoveryThreshold: 0.8`；`maxDeltaChangePerSec: 50` / `deltaRateWindowSec: 10` / `deltaRateCooldownMs: 5000`；`maxRecoveryCount: 3` / `pnlRecoveryRatio: 0.5` / `maxLossForRecovery: 0`；`positionBreachPauseThreshold: 1.2` / `positionHardBlockRatio: 1.0` / `deltaCriticalMult: 1.5` / `deltaWarningMult: 0.8` / `positionWarningL1: 0.8` / `positionWarningL2: 0.9` / `widenThreshold: 1`；`maxConsecutiveSameSide: 3` / `sameSideWindowMs: 3000` / `sameSidePauseMs: 5000`；`orderRatePauseMs: 3000`；`autoClearIrreversibleOnReset: false` |
| closeout | `minutesBefore: 2`；`nightMinutesBefore: 2`；`flattenPosition: true`；`maxRetries: 10`；`retryIntervalMs: 2000`；`drainTimeoutMs: 3000`；`depthRatioPassive/Mid/Aggressive: 0.3/0.5/0.8`；`sweepThresholdMs: 5000`；`sweepTicks: 3`；`useFak: true`；`closeOnly: false` |
| performance | `latencyThreshold: 500000`；`enabled: false`；`logInterval: 1000`；`warnThresholdNs: 500000`；`criticalThresholdNs: 1000000`；`alertThrottleMs: 300000` |
| logging | `hotQuoteEnabled: true`；`hotQuoteSampleEvery: 10` |
| order_control | `orderErrorThreshold: 3`；`maxOrders: 32`；`maxPendingPerSide: 30` |
| monitor | `enabled: true`；`flushIntervalMs: 1000` |

**生产 coordinator.yaml 样例取值**（审计 present=114 / read=93，见 §2.6；节选关键项）：`useMarketMaking/useSpreadArbitrage/use_signal_aggregator: true`；
**`useAsyncArbThread: false`、`usePerformanceMonitor: false`（样例保守默认；线上实跑均为 true）**；`usePerformanceAnalyzer: false`；
`haltGate.mode: legacy`；`bilateralStatsLogIntervalSec: 300` / `bilateralStatsLogDir: ./Logs`；
`pipeline.paramUpdateInterval: 100` / `pipeline.alphaSensitivity: 2.0`；
`modules.zombieLatch: {reprobeMs: 45000, telemetryMs: 60000, maxHoldMs: 120000}`；`modules.skewDriver.hrSlowWindowMs: 300000`；
`modules.toxicityDetector.enabled: true`；`modules.spreadOptimizer.pauseSpreadMultRatio: 0.9`；`modules.selfTradePrevention.enabled: true`。

**生产 spread_arbitrage.yaml 样例**：`pairs[0] = {id: ag0812, leg1: SHFE.ag.ag2608, leg2: SHFE.ag.ag2612, ratio/ratio2: 1.0, leg1/leg2Multiplier: 1.0, entryZScore: 2.0, exitZScore: 0.5, stopLossZ: 4.0, stopLossPct: 0.02, maxTrendBars: 50, addSafetyRatio: 0.75, maxPosition: 20, windowSize: 200}`；
`maxTotalPosition: 20`、`maxPairs: 3`、`signalCooldownMs: 2000`、`minSignalConfidence: 0.5`、`minProfitThresholdTicks: 1.0`；
`asyncExecutor: {signalIntervalUs: 5000, maxWaitUs: 10000, ticksPerSignal: 5, waitMode: event, tickQueueSize: 1024, orderQueueSize: 256}`。
（线上对应为 `ao1112` 组合、`maxTotalPosition 5`、`maxPairs 1`、`signalCooldownMs 30000`、`maxPosition 3` —— 样例与线上按品种而不同。）

**生产 hotparams.yaml 样例**：24 键（= 24 注册，2026-09-19② 已删除 2 个死键 delta_skew_*，见 §7）；与线上唯一差异为 `base_spread: 2.0`（线上 1.5）。

### 2.6 生产样例自检（2026-09-19，与最新源码逐项比对）

**自检方法（可复用，任何配置改动后建议重跑）**
1. 复制 `src/WtFutuCore/config/config.yaml` 到临时文件，**仅把 `isBacktest` 改为 `true`**
   （AGENTS §4 铁律：回测必须显式 true，否则 live-only 补挂在回调栈发单 → mocker 迭代器失效死循环）；
2. 把 `coordinatorConfig` / `spreadArbitrageConfig` 指向 `src/WtFutuCore/config/` 的另两个文件，
   并把 `src/WtFutuCore/config/hotparams.yaml` 放到运行目录（热参审计按文件名加载）；
3. 用 `WtBtRunner` 跑一段极短回放（初始化即完成全部校验，无需真实行情）；
4. 检查四行 `[CONFIG-AUDIT]` + `parameter validation passed` + `Config validation passed (N errors, M warnings)`。

**本次结果（修正后）**

| 源 | present | read | unknown | read_missing |
|---|---|---|---|---|
| config.yaml（策略样例） | 87 | 80 | **0** | **0** |
| coordinator.yaml | 114 | 93 | **0** | **0** |
| hotparams.yaml | 26 | 24 | **0** | **0** |
| spread_arbitrage.yaml | 68 | 53 | **0** | **0** |

> 2026-09-19② 复查：hotparams.yaml 已删除 2 个死键（delta_skew_threshold/delta_skew_factor）⇒
> 该行现为 present=24 / read=24；上表数值为删除前自检记录，留档。

`parameter validation passed` ✓、`Config validation passed (0 errors, 0 warnings)` ✓（E1–E14 / W1–W6 全通过）；
`[HOTPARAM-DRIFT]` 无输出 ⇒ 样例的 `hotparams.base_spread(2.0)` 与 `quoting.baseSpread(2.0)` 一致（无静态-热参漂移）。

**本次发现并修正的样例缺陷**
- **2 个根级重复死键**：样例在 `risk` 根级重复写了 `autoClearIrreversibleOnReset` 与 `orderRatePauseMs`
  （正确位置是 `risk.frequency.*`，loader 只读后者）⇒ 运行审计报 `unknown=2`。
  已从样例删除（清理前 `unknown=2` → 清理后 `unknown=0`），并在 §7 留档。

**自检注意事项（避免误判）**
- 样例的 `contracts` 用**两段式** `SHFE.ag2608`，而 arb `pairs[].leg1/leg2` 用**三段式** `SHFE.ag.ag2608`
  —— 与线上（`SHFE.ao2611` / `SHFE.ao.ao2611`）一致，属既定约定，不是拼写错误；
- 回测夹具数据里没有 `ag` 合约的 session 信息与 tick，因此自检时会出现
  `[BILATERAL_STATS] SHFE.ag2608 setSessionInfo: nullptr, statistics DISABLED` —— 属**夹具产物**，
  与配置正确性无关（该分支由 `setSessionInfo` 在缺 session 时主动禁用统计）；
- 本自检**只覆盖初始化/校验/审计路径**，不验证策略行为；行为面仍走 §4 的回测回归流程。

---

## 3. 模块配置 coordinator.yaml

**模块开关与参数的唯一权威**（config 内同名节自 V8-R6 起零读取）。全部为启动期生效；
与 hotparams 重叠的键会被热参覆盖（见 §4 优先级链）。
> **生产样例 vs 线上（2026-09-19 核对）**：`src/WtFutuCore/config/coordinator.yaml` 是**保守样例**——
> `useAsyncArbThread: false`、`usePerformanceMonitor: false`；**线上实跑两者均为 true**（低延迟套利线程 + 性能采集）。
> `haltGate.mode` 两侧当前均为 `legacy`（P1-6 阶段 2 未激活）。其余差异见 §2.5。

### 3.1 根级开关与运行参数

| 键 | 类型 | 示例 | 缺省 | 生效 | 说明（加载点 StrategyCoordinator.cpp） |
|---|---|---|---|---|---|
| **haltGate.mode** | string | legacy | **legacy** | 启动 | **P1-6 阶段 2(2026-09-19)**：报价门禁求值模式 —— `legacy`=仅既有标志（与切换前逐比特一致）/ `union`=既有标志 ∪ 原因位图（只可能多停，不会少停）/ `bits`=仅原因位图（阶段 4 删旧标志后的目标态）。门禁点 3 处：`processQuoting` / `requoteAfterFill` / arb 复活门；恢复、相位同步、订单结果标注等位置**保持精确 legacy 语义**，不受本键影响。切换前置 = 影子期 `[PERF] kpi` 的 `halt_shadow=0`（≥3 交易日）|
| useMarketMaking | bool | true | true | 启动 | MM 总开关；false 级联关 toxicity/spreadOptimizer(:237,260-263) |
| useSpreadArbitrage | bool | true | false | 启动 | 套利开关；=true 时 STP 强制开启(Assembler:309-312) |
| useAsyncArbThread | bool | false | **true** | 启动 | **回测必须 false**（主线程同步保可复现，Assembler:145） |
| usePerformanceMonitor / usePerformanceAnalyzer | bool | false/false | false | 启动 | 延迟监控/绩效分析开关 |
| use_signal_aggregator | bool | true | true | 启动 | 新信号架构；false 走 legacy(:239) |
| takerReduceThreshold | double | 1.0 | 1.3 | 启动 | util=\|净头寸\|/maxPosition 超此值→taker 减仓；0=禁用(:321)。R8-c(3a) 起示例/生产=1.0 |
| takerReduceTargetUtil | double | 0.8 | 0.8 | 启动 | 减仓目标利用率(:322) |
| takerReduceCooldownMs | uint32 | 30000 | 30000 | 启动 | 每合约限频 ms(:323) |
| requoteAfterFillMinIntervalMs | uint32 | 500 | 500 | 启动 | 成交后重挂最小间隔 ms；0=禁用；2026-08-26 应急 500（代码构造缺省 200） |
| sectionBreakSecondsBefore | uint32 | 10 | 10 | 启动 | 每节收盘前 N 秒撤单停报（旧分钟键×60 兼容 :331-335） |
| bilateralStatsLogIntervalSec | uint32 | 300 | 300 | 启动 | 双边统计周期输出间隔 s；0=禁用(:338) |
| bilateralStatsLogDir | string | ./Logs | ./Logs | 启动 | 双边统计持久化目录（相对 CWD） |

### 3.2 pipeline 节

| 键 | 示例 | 缺省 | 说明 |
|---|---|---|---|
| paramUpdateInterval | uint32 | 100 | 100 | 自适应参数更新间隔(tick)；**配 0 强制改 1 防 SIGFPE**(:275-278) |
| alphaSensitivity | double | 2.0 | 2.0 | Alpha 灵敏度（公允价偏移系数，冷启动保护也用）。热参 alpha_sensitivity 可覆盖 |

### 3.3 modules.signalAggregator（signals/SignalAggregator.h:78-186）

presence 即启用：`signals.<name>` 存在才启用该信号源。

| 键路径 | 示例 | 缺省 | 说明 |
|---|---|---|---|
| signals.ofi.window | 50 | 50 | OFI 窗口(tick 数) |
| signals.trade_flow.window | 100 | 100 | 交易流窗口 |
| signals.trade_flow.largeTradeThreshold | 50.0 | 50.0 | 大单阈值(手)——**单一口径**：同步灌入 MarketDataContext/TickTransactionInferer(P0-4) |
| signals.book_imbalance.threshold | 0.2 | 0.2 | 盘口失衡阈值 [0,1] |
| signals.momentum.window | 50 | 50 | 动量窗口——最近 min(window,128) 收益（S6 后真实生效，行为变化已归因） |
| signals.momentum.emaAlpha | 0.1 | 0.1 | EMA 平滑系数 |
| signals.lead_lag.window | 50 | 50 | 领先滞后窗口 |
| signals.lead_lag.maxAgeMs | (未配) | 0 | lead-lag 行情报价时效老化 ms（R12 勘误 F8：alphaMaxAgeMs 从未实施）；0=关闭。唯一持久化 last-value 通道的防护 |
| model.type | linear | linear | 组合模型；仅注册表内 "linear" 合法，否则 error+拒装配(Assembler:492-495) |
| model.weights.ofi/trade_flow/book_imbalance/momentum/lead_lag | .35/.25/.20/.15/.05 | 同左 | Layer1 base 权重；和≈1 由热参交叉复查 warn。热参 ofi_weight 等 5 键可覆盖 |
| model.strongThreshold | 0.7 | 0.7 | 强信号阈值。热参 strong_threshold 可覆盖 |
| model.rollingWindow / rollingInterval / icUpdateInterval | (未配) | 500/20/50 | B3 归一化窗口/滚动节拍/IC 更新间隔(tick) |
| volatility.window | 100 | 100 | realized_vol 窗口（始终启用） |
| volatility.elevatedThreshold | 0.0005 | 0.0005 | ≥→ELEVATED+widen（EC p95 实测标定 S10） |
| volatility.extremeThreshold | 0.0017 | 0.0017 | ≥→EXTREME+pause（≈p99.5） |
| volatility.statsLogInterval | 0 | 0 | vol 分布埋点间隔 tick（标定工具，默认关） |
| warmupTicks | 20 | 50 | 预热 tick 数（is_ready 门/ColdStartPolicy 输入） |

### 3.4 modules.toxicityDetector（ToxicFlowDetector.h:53-96）

加载期边界校验：越界 warn+回落默认。

| 键路径 | 示例 | 缺省 | 边界 | 说明 |
|---|---|---|---|---|
| enabled | true | true | — | 模块级开关**唯一位置**(:255) |
| adverseThreshold | 0.75 | 0.10 | (0,1] | combined 触发阈值（R2 定标：分数密集区 0.65-0.85，0.65→0.75 敏感度低） |
| vpinThreshold | 0.60 | 0.10 | (0,1] | VPIN 独立 OR 条件（T4） |
| vpinWeight | 0.5 | 0.5 | [0,1] | combined 中 VPIN 权重（alpha=1-w） |
| window | 20 | 50 | — | VPIN 桶数窗口 |
| bucketSize | 50 | 1000 | — | VPIN 桶大小(量) |
| minWarmupBuckets | 5 | 5 | — | 预热桶数门 |
| cooloffMs | 5000 | 5000 | — | 恢复保持期 ms（V10-R10: 最后一次 is_toxic 后保持 TOXICITY 暂停的时长, 防阈值震荡抖动） |
| alphaWeight / bookWeight | 0.5/0.3 | 0.3/0.3 | 和>0 | alpha 通道内权重（通道内归一 T6） |
| selfTradeWeight | 0.4 | 0.4 | [0,1] | 自成交通道权重（单次施加 T2） |
| extremeSignalWeight | 0.8 | 0.8 | — | 极端信号兜底权重 |
| extremeSignalThreshold | 0.9 | 0.9 | [0.5,1] | extreme 判定门槛（R2：原 0.6 落在 OFI 常态区属误触发路径） |

> V10-R10 单层响应：is_toxic → TOXICITY 相位（双边报价暂停 + 边沿 cancelAll），无毒且超
> cooloffMs 恢复——单边抑制/GLFT 加宽/GLFT 毒性 pause 项全部删除（协调器单点属主）。

### 3.5 modules.spreadOptimizer（GLFTParams::fromVariant，SpreadOptimizer.h:89-120）

节点缺失时整组默认并 warn。baseSpread/tick_size/portfolio_max_delta 不读本节点。

> **R14（2026-09-08）整档量化重构**：deltaSkewThreshold/deltaSkewFactor/inventorySkewGain 三键
> **已删除**（连续幂 skew → 整档量化：`k=clamp(round(k_max×driver),±k_max)` + 滞环）。
> deltaSkewPower 默认 1.5→**1.0**（γ 保留可配置）。

| 键路径 | 示例 | fromVariant 缺省 | 说明 |
|---|---|---|---|
| phi | 0.20 | 0.20 | 波动率加价系数（实际角色=A4 澄清）。热参可覆盖 |
| deltaSkewPower | **1.0** | 1.0 | skew 驱动幂次 γ（R14 改默认；fastPow 特化 1.5/2.0/1.0/0.5） |
| **skewTickMax** | 4.0 | 4.0 | 整档 skew 最大档位（撞限穿越=减仓侧 mid−3t 可成交） |
| **skewHysteresis** | 0.05 | 0.05 | 档位切换滞环（防边界振荡换单风暴；翻转仍多时上调 0.10-0.15） |
| maxSpreadMult / minSpreadMult | 3.0/1.0 | 同左 | spread clamp 区间（min>max 由 crossCheck warn）。热参可覆盖 |
| confidenceWeightMin / Max | 0.3/1.0 | **0.2**/1.0 | 公允价置信度插值权重。热参可覆盖 |
| lowConfidenceThreshold / lowConfidenceSpreadFactor | 0.3/2.0 | 同左 | 低置信扩价(M8)。后者热参可覆盖 |
| depthSensitivity | 0.5 | 0.5 | 深度敏感度。热参可覆盖 |
| depthSensitivityScale / depthNormalization / noDepthSpreadMult | 0.2/100/1.5 | 同左 | 深度项辅助参数 |
| volScale / volPercentileScale | 5.0/50.0 | 同左 | φσ² 缩放/分位归一分母 |
| pauseSpreadMultRatio | 0.9 | 0.9 | spread_mult≥max×此值→暂停报价(SpreadOptimizer.cpp:217)；V10-R10 起 toxicitySpreadFactor/toxicityMinScore 键已删除 |
| skewCrossMaxTicks | 3.0 | 3.0 | 授权（\|r_p\|/\|r_c\|≥1.0）减仓侧穿越 mid 的最大 tick（须<obligationMaxSpreadTicks） |
| portfolioSkewWeight / contractSkewWeight | 0.5/1.0 | 同左 | 双驱动权重 w_p/w_c（R14 保留；S1 后输入=total_delta_skew 纯化口径/contract_position_util 纯手数） |

> **S1（2026-09-15）driver 输入纯化**：`r_c = position手数/contract_max_delta`（仅成交驱动）、
> `r_p = Σ position×hr_slow / portfolio_max_delta`（hr_slow=5min EMA）——隔离 hedge_ratio
> 逐 tick 价格重算噪声（实测翻转-成交相关 0-9% → 纯化后 0.04 次/min）。可观测：[QUOTE] 行
> 增打 r_p/r_c。

### 3.6 其余 modules 节点

| 键路径 | 示例 | 缺省 | 加载点 |
|---|---|---|---|
| selfTradeCalibrator.toxicityWindowMs/adverseThreshold/minSamples/moveThresholdTicks | 5000/0.6/5/1.0 | 同左 | SelfTradeCalibrator.h:131-134 |
| selfTradeCalibrator.retreatTicks | 3 | **2.0** | 成交后退让 ticks（FillRetreatPolicy 消费；与 improveRetreatRatio 无关） |
| selfTradeCalibrator.retreatCooldownMs | 5000 | **3000** | 退让冷却 ms |
| selfTradePrevention.enabled | true | true | STP 开关唯一权威（arb=true 强制 ON）。批次E(2026-09-19③)：stpMinPriceGap/allowSamePrice/priceAdjustTicks 三键删除——死键（checkSelfTrade 只读 enabled，价差/同价容忍语义从未实现） |
| autoCancel.maxAgeMs | 10000 | 10000 | 订单最大存活 ms→进入 auto-cancel 流程。热参无此键（结构参数不热更） |
| autoCancel.staleExtensionTicks | 2.0 | 2.0 | **B1 新键**：STALE 延寿价格偏离阈值(ticks)——偏离≤此值的挂单不被 auto-cancel 判死（原 sticky×2 隐式值显式化；旧 priceDeviation 键删除=死接口清理） |
| autoCancel.cancelRetryIntervalMs | 1000 | 1000 | B+ 撤单 ack 超时重发间隔 ms |
| autoCancel.cancelMaxRetries | 3 | 3 | 最大重试次数，达到→IS_ZOMBIE 升级 |
| **zombieLatch.reprobeMs** | 45000 | 45000 | **Z3a(2026-09-15)**：闩锁持有超此时长→cancelAll 重探一次（0=禁用；09-15 88min 停报→46s 的关键键） |
| **zombieLatch.telemetryMs** | 60000 | 60000 | **Z3c**：闩锁持有期遥测打点间隔（0=禁用） |
| **zombieLatch.maxHoldMs** | 120000 | 120000 | **B2(2026-09-16)**：闩锁持有上限 ms —— 超此值停止 reprobe 风暴 + 一次 `EXCEEDED maxHold` 高优告警，**保持停报**（0=不封顶）。缘起 09-16 14:13 双合约 136s 停报（重探被新 zombie 反复续期、停报时长无上界） |
| **skewDriver.hrSlowWindowMs** | 300000 | 300000 | **S1**：hedge_ratio 慢化 EMA 窗口（skew driver 纯化，隔离逐 tick 价格噪声） |
| correlationManager.windowSize/minCorrelation | 100/0.5 | 同左 | CorrelationManager.h；批次E：spreadZThreshold 死键已删 |

---

## 4. 热更新配置 hotparams.yaml（24 个固定注册参数 + 动态 per-合约键）

> **【2026-12-23 终版】热参运行模式为 UI 命令 + JSON 快照持久化（旧 yaml watcher 与 `sync_param` 共享内存代码已彻底删除下线）**：
> - 代码层面**已删除 `FutuHotParamWatcher`、`sync_param` 注册/读取、`hotparamsFile` 配置键与 yaml 热参解析函数**：`hotparams_*.yaml` 不再存在，也不被策略读取。
> - 常规热更请用 FutuConsole「热参工作台」或本地应急 `hotparam_cli.py`；持久化由策略后台线程写 `generated/param_store/hotparam_state_<sid>.json`（tmp+fsync+rename 原子写 + `.bak` 兜底 + `<sid>/history/v_<N>.json` 最近 50 版本 + `hotparam_audit_<sid>.jsonl`），重启由快照恢复（`restorePersisted=true`）。
> - 本节 24 个固定参数与 `base_spread.<code>`/`base_qty.<code>` 键名及边界（`hotLiveSpecs()` 单一来源）为当前唯一注册表；参数包导入导出用扁平 `key: value`（UI 导入导出按钮或 CLI `import`/`export`，在 Python 侧解析后转成 `set_params` 走统一执行器，C++ 不解析热参 yaml）。
> - 下表保留用于查 24 个键的边界与应用目标（表中 `dist 值` 为历史样例参考；运行时取值以 `param_state`/CLI `show` 为准）：
>   - 范围校验 `hotLiveSpecs()`；交叉区间倒置（`min_spread_mult>max_spread_mult`、`confidence_weight_min>confidence_weight_max`）**整批硬拒**，其余交叉提示（权重和偏离、深度义务、软限高于硬顶）只 WARN 不硬拦；
>   - `risk_tier=1`（`max_delta`、`contract_max_delta`）默认 `allowRiskHotUpdate=false` 时禁止 `set_params` 直接修改（`reset_to_base`/`undo_last`/`restore_state` 恢复动作允许，以支持清理历史值）；
>   - `reset_to_base` 回落静态基线值（静态 `protect_ticks=-1` 哨兵基线可恢复，但显式热写仍要求 `>=0.5`）。

**热参键全集（24 固定键 + 动态 per-合约键）**。固定键为 snake_case；动态 per-合约键为 `base_spread.<stdCode>` / `base_qty.<stdCode>`（如 `base_spread.CZCE.MA705`）。

**`params.hotparam` 配置键表（策略 params 下，共 5 个键）**：`controlEnabled`(false，线上已开 true)、`restorePersisted`(true)、`allowRiskHotUpdate`(false)、`stateDir`("generated/param_store")、`controlToken`(""，独立写口令)。详见 `docs/FUTU_OPS_MANUAL.md` §4。

> **P1-4 阶段 2 增补（2026-09-19）**：
> - 注册表 `paramNames()`（FutuHotParamManager.h）是**稳态权威**；`applyAll` 末尾新增
>   **"注册即应用"覆盖自检**——某个已注册参数若在 applyAll 中从未被取用，打 error 级
>   `[HOTPARAM] param ... registered but NEVER applied`（防"热更静默失效"，与死键同类的反向缺陷）。
> - 文件里写了但未注册的键 = **死键**（当前 2 个：`delta_skew_threshold`/`delta_skew_factor`，见 §7）。
> - `min_profit_threshold_ticks` 不在热参表内：其权威是 `spread_arbitrage.yaml`，executor 现在
>   **实时读 manager**（P1-4 阶段 2 去掉了 assembly 期拷贝），改 yaml + 重启即生效。
> - **生产样例 vs 线上（2026-09-19 核对）**：`src/WtFutuCore/config/hotparams.yaml` 与线上**仅 `base_spread` 不同**
>   （样例 2.0 / 线上 1.5）；下表"dist 值"列 = **线上实际值**，样例值见 §2.5。

### 4.1 参数总表

| 键 | dist 值 | 注册默认来源 | 热路径边界[lo,hi] | 应用目标 |
|---|---|---|---|---|
| base_spread | 生产按 hotparams_ma/ec.yaml | config.quoting.baseSpread | `param_spec` [0.5,20] | GLFTParams + FutuQuoter（受 §4.4 四层优先级约束） |
| base_qty | 10.0 | quoting.baseQty | `param_spec` [1e-6,100] | FutuQuoter（受 §4.4 四层优先级约束） |
| level_qty_multiplier | 0.7 | quoting.levelQtyMultiplier | [0,1000]（宽松，warn走复查） | FutuQuoter |
| level_step | 1.0 | quoting.levelStep | [1e-6,100] | FutuQuoter |
| max_delta | 30 | portfolio.maxDelta | [1e-6,1e8] | Portfolio.portfolio_max_delta + Coordinator |
| **contract_max_delta** | 30 | anchor 合约 ci.max_delta（B2） | [1e-6,1e8] | Portfolio.setContractMaxDelta **全部合约**（差异化需重启） |
| alpha_sensitivity | 2.0 | coordinator.pipeline | [0,1000] | Coordinator.setAlphaSensitivity |
| ofi_weight | 0.35 | signalAggregator 配置 | [0,10] | aggregator->updateWeights |
| trade_weight | 0.25 | ↑ | [0,10] | ↑ |
| book_imbalance_weight | 0.20 | ↑ | [0,10] | ↑ |
| momentum_weight | 0.15 | ↑ | [0,10] | ↑（五权和≈1 复查 warn） |
| lead_lag_weight | 0.05 | ↑ | [0,10] | ↑ |
| strong_threshold | 0.7 | model.strongThreshold | [0,1] | updateWeights |
| confidence_weight_min | 0.3 | GLFTParams | [0,1] | GLFTParams |
| confidence_weight_max | 1.0 | GLFTParams | [0,1] | GLFTParams |
| phi | 0.20 | GLFTParams | [0.01,2.0] | GLFTParams |
| ~~delta_skew_threshold~~ / ~~delta_skew_factor~~ | — | — | — | **R14 已删除**（skew 整档量化取代：skewTickMax=4/skewHysteresis=0.05/deltaSkewPower=1.0 走 coordinator.yaml 非热参；S1 后驱动输入=contract_position_util+total_delta_skew） |
| max_spread_mult | 3.0 | GLFTParams | [0,100] | GLFTParams |
| min_spread_mult | 1.0 | GLFTParams | [0,100] | GLFTParams |
| depth_sensitivity | 0.5 | GLFTParams | [0,1000] | GLFTParams |
| low_confidence_spread_factor | 2.0 | GLFTParams | [0,100] | GLFTParams |
| sticky_threshold | 2.0 | quoting.stickyThreshold | [0.01,10]（0=churn 防呆拒收） | quoter->updateStickyParams |
| improve_retreat_ratio | 2.0 | quoting.improveRetreatRatio | [0,1000] | 同上 |
| protect_ticks | 1.0 | quoting.protectTicks | [0.5,1e4]（<半 tick 拒收；关闭走 price_protection 开关） | quoter->updateProtectionParams |
| max_price_deviation | 20.0 | quoting.maxPriceDeviation | [0,1e6] | quoter->updateMaxPriceDeviation |

### 4.2 热更新链路专节

```
生效时机轴（实盘）:
  T0 进程启动 ── initial applyAll: 共享内存残留旧值 → 盖到 config/coordinator 初始化值上
                 （"重启不丢上次热更结果"; UftFutuMmStrategy.cpp:383-395）
  T0+ε        ── logDriftSummary 无条件打印 24 键 文件值 vs 注册默认 差异
                 （回测也打印! 差异键=回测/实盘行为分叉点）
  T0~1s       ── watcher 首轮: hotparams.yaml 解析值写入共享内存 → 置 pending
  下一 tick   ── on_tick 内 drain(_cb_mtx 内): consumePendingApply→applyAll
  此后每秒    ── watcher 全量 parse+值比对(mtime 门控已废——秒粒度丢修改);
                 变更才写共享内存+置脏; watcher 线程绝不 applyAll

稳态权威链（固定热参键）:  hotparams.yaml 文件值 > 共享内存残留 > config/coordinator 初始化值
  （per-合约热参键以“文件内显式存在且合法”为存在前提，见 §4.4，不看共享内存旧值残留决定生效）
回测:        watcher 不跑、共享内存热参不生效 ⇒ 回测吃的是 config/coordinator 值!
             ⇒ 排障先看 [HOTPARAM-DRIFT] 行, 别看错权威文件

parse 校验规则 (FutuHotParamManager.cpp:242-338):
  文件不可载 → 整体失败(本轮跳过)
  "abc"/"true"/空串 → strtod 全串校验拒收该键 warn(atof 会静默变0, 故显式校验)
  NaN/inf/越界(bounds 表) → 拒收该键保留旧值 warn
  固定未知键 → 不参与固定表解析(但会进 [CONFIG-AUDIT] unknown 审计! 防拼错);
  动态键 `base_spread.<code>` / `base_qty.<code>` → 仅当 `<code>` 属于本策略 `_contract_infos`
  且已注册为 slot 时解析校验，其余未知键审计报 UNKNOWN
  合法变更 → 写共享内存 + old->new 审计日志 + 变更计数

applyAll 应用顺序 (:74-203):
  GLFTParams → quoter 四参数 → SignalAggregator 权重 → alpha_sensitivity
  → Portfolio max_delta/contract_max_delta(B2) → sticky/protection/max_price_deviation
  → crossCheckIssues(warn 级 [HOTPARAM-CHECK], 五项一致性检查, 不阻断)

crossCheckIssues 五检查项 (:349-444):
  ① 五路权重和偏离 1.0 超 ±0.1          ② 满挂深度 < obligationMinQty
  ③ portfolio_max_delta > 任一合约硬顶   ③b contract_max_delta > 硬顶
  ④ min_spread_mult > max_spread_mult    ⑤ confidence_weight_min > max
```

### 4.3 热更注意事项

1. **改文件即生效，但下一 tick 才应用**（drain 机制），且仅实盘。
2. 单键拒收不影响其它键（逐键独立校验保留旧值）。
3. `contract_max_delta` 仍应用到**全部合约**同一值（合约差异需改 yaml 重启）；**注意报价参数 `baseSpread/baseQty` 自 2026-12-22 起已支持 per-合约热参键**，见 §4.4。
4. 结构性参数不在热参表（autoCancel/maxOrders/orderErrorThreshold 等）——改需重启。
5. 共享内存按**名字**注册寻址，键增删天然兼容旧布局。
6. 回测想验证某组参数 → 直接改主配置的对应键（coordinator.yaml 或 config yaml），
   并保持 dist/hotparams.yaml 与之同步以免 drift 告警误导。

### 4.4 per-合约热参键与报价参数四层优先级（2026-12-22 上线）

#### 键格式与注册

- 启动装配业务模块时（`registerPerContractHotParams`，先于 `registerParams` 的 `commit_param_watcher`），为策略 `contracts[]` 每个合约注册两个共享内存热参槽：
  - `base_spread.<code>`（如 `base_spread.CZCE.MA701`）
  - `base_qty.<code>`（如 `base_qty.CZCE.MA701`）
  其中 `<code>` 为 `ContractInfo.code`（生产 `config.yaml` 中的合约标识，如 `CZCE.MA701`、`INE.ec2701`）。
- 槽位独立保存共享内存值 `shmem` 与原子存在标志 `present`。`present` **只由 yaml 文件内当前是否显式存在且通过数值/边界校验决定**（`syncFromFile` 每次同步维护），绝不因共享内存残留非零初值而误判为启用。

#### 四层优先级（字段级独立判定）

`baseSpread` 与 `baseQty` 分开解析，同一合约可以一个字段走热参、另一个字段走静态（纯函数 `FutuHotParamManager::resolveQuotingParams`）：

```
第 1 层: per-合约热参键   —— hotparams 文件中 base_spread.<code> / base_qty.<code> 显式存在且合法(present=true, 值>0)
第 2 层: per-合约静态配置 —— config.yaml contracts[].baseSpread / baseQty > 0（loader 已用 param_spec 过滤越界值）
第 3 层: 全局热参键       —— hotparams 文件中 base_spread / base_qty 存在且合法（共享内存热参值）
第 4 层: 全局静态配置     —— config.yaml quoting.baseSpread / baseQty（作为注册默认/初始回退）
```

- 固定热参 `base_spread` 仍在热参共享内存里保留最新值（无论文件中是否显式写了该键，首次 `initial applyAll` 先吃共享内存残留），但**来源标签**用 `_global_hot_in_file_bs` / `_bq` 区分它是 `global-hotparam` 还是 `global-config`。
- **撤掉 per-合约热参**：从 yaml 中删除该键行（不要写 0 或负数——非法值会被 bounds 拒收）。下一次 1Hz `syncFromFile` 把该槽 `present` 翻为 `false` 并置 `_pending_apply`，在 `_cb_mtx` 内 `applyAll` 时自动回落到静态/全局值。

#### 校验与审计

- 校验与固定键完全同一精度：`strtod` 全串消费（拒 `"abc"`/`"true"`/空串/NaN/inf），区间用 `param_spec`：`baseSpread` `[0.5,20]`、`base_qty` `[1e-6,100]`。越界键打 warn 跳过，不写入该槽（若文件中该键存在但值非法，该槽 `present=false` 回退下一层）。
- 审计 `noteReadPath`：固定 24 键照常记已读；**动态 per-合约键仅当文件内 `hp_root->has(key)` 时才记已读**——所以未配置的可选键既不报 `UNKNOWN` 也不报 `READ-MISSING`，而文件中写了未注册合约名的 `base_spread.XXX` 键仍会被审计为 `UNKNOWN` 暴露拼错。

#### 生效日志与来源标签（`applyAll` 统一出口）

每次应用（启动首次与热更）按 quoter 打印：

```
FutuHotParam[<策略id>] Effective <code>: baseSpread=<值>(<来源>) baseQty=<值>(<来源>)
```

来源标签取值：

| 标签 | 含义 |
|---|---|
| `contract-hotparam` | 该字段由 hotparams 文件内的 `base_spread.<code>` / `base_qty.<code>` 决定 |
| `contract-config` | 该字段由 `config.yaml` 的 `contracts[].baseSpread` / `baseQty` 决定 |
| `global-hotparam` | 无该合约热参/静态覆盖，取全局热参键且文件中显式配置了 `base_spread` / `base_qty` |
| `global-config` | 无该合约覆盖，全局热参键未在文件中显式配置（使用注册默认/静态回退值） |

---

## 5. 日志配置 logcfgbt.yaml（WTSLogger.cpp:135-201）

`dyn_pattern` 节下每个子键为一个 logger 类别：

| 键 | 说明 |
|---|---|
| dyn_pattern.strategy / root | logger 名模板："root"=全局 Runner 日志；"strategy" 含 %s 替换(:149/:158) |
| *.async | false=同步 spdlog；true=async_logger(线程池 8192,2) |
| *.level | debug/info/warn/err/critical/off |
| sinks[].type | basic_file_sink/daily_file_sink/console_sink/ostream_sink |
| sinks[].filename | outputs/Strategy_%s.log、outputs/Runner.log（%s=logger 名；自动建目录） |
| sinks[].pattern | spdlog 格式串，如 '[%Y.%m.%d %H:%M:%S - %-5l] %v' |
| sinks[].truncate | basic_file_sink 覆盖写 |

> **排障要点**：策略类 debug 日志（[TOXIC]/[SIGNAL_DECOMP]/[QUOTE]/[HOTPARAM-*]）落
> **outputs/Runner.log**（root logger）；outputs/Strategy_uft.log 只含引擎/订单级行。

---

## 6. 套利配置 spread_arbitrage.yaml（SpreadArbitrageManagerInit.cpp:18-213）

> **生产样例 vs 线上（2026-09-19 核对）**：样例为 `ag0812` 组合（`ag2608/ag2612`，`maxTotalPosition 20`、`maxPairs 3`、
> `signalCooldownMs 2000`、单 pair `maxPosition 20`）；**线上为 `ao1112` 组合**（`ao2611/ao2612`，`maxTotalPosition 5`、
> `maxPairs 1`、`signalCooldownMs 30000`、单 pair `maxPosition 3`）。`asyncExecutor` 与 `leg1/leg2Multiplier` 两侧一致。

| 键路径 | 说明 |
|---|---|
| enabled | 总开关 |
| enhanceMarketMaking | MM 增强（历史遗留，R3 清理后仅观测模式） |
| primaryStrategy | 主策略标识 |
| maxTotalPosition / maxPairs | 组合限制 |
| minSignalConfidence | **单键双层统一**：Manager 放行闸 + executor 丢弃阈（R3 统一，dist=0.5） |
| signalCooldownMs | 信号冷却 |
| minProfitThresholdTicks | 平仓利润阈值(ticks)。**P1-4 阶段 2：唯一权威** —— executor 实时读 `SpreadArbitrageManager::getConfig()`（不再持 assembly 期拷贝）；`setMinProfitThreshold()` 仅作 manager 未接线时的回退 |
| **asyncExecutor.signalIntervalUs** | **P1-4 阶段 2 新增**：时间轴信号检查间隔 us（缺省 5000） |
| **asyncExecutor.maxWaitUs** | 空闲等待上限 us（缺省 10000）；事件驱动模式取 `min(距下次时间轴, 本值)` |
| **asyncExecutor.ticksPerSignal** | 每 N 个 tick 触发一次信号检查（缺省 5） |
| **asyncExecutor.waitMode** | `event`(默认)/`spin`。**P0-A(2026-09-18)**：event=条件变量事件驱动（空闲近零 CPU）；spin=旧自适应自旋（1000×pause+1000×sched_yield+50µs，实测占满 1 核且 80% 内核态，仅供排障）。**此前该组参数只有编译期默认（"无入口键"），本键组补齐 yaml 入口** |
| **asyncExecutor.tickQueueSize / orderQueueSize** | 队列容量（2 的幂；缺省 1024/256） |
| arb_close.enabled | 平仓总开关（**出厂 disabled——回测零覆盖来源**，灰度前需专项验证） |
| arb_close.allow_signals.* | 允许触发平仓的信号类型 |
| arb_close.stop_loss_policy.order_flag + timeout_ms | 止损单标记+超时 |
| arb_close.timeout_policy / close_in_flight_timeout_ms | 超时平仓策略/in_flight 超时(A5 replay 时钟后可复现) |
| arb_close.max_close_size_pct / oversold_protection / overshoot_cooldown_ms | 尺寸上限/过卖保护/过冲冷却(B-5) |
| arb_close.intent_broadcast | intent 广播开关 |
| pairs[].id / leg1 / leg2 | pair 定义（三段式 stdCode） |
| pairs[].ratio / ratio2 | 价差比率 |
| pairs[].leg1Multiplier / leg2Multiplier | **腿乘数（R4b A-1 修复死亡链后真实生效**，默认 1.0） |
| pairs[].maxPosition | 单 pair 持仓上限 |
| pairs[].entryZScore / exitZScore / stopLossZ | z-score 进出场/止损 |
| pairs[].windowSize | 统计窗口 |
| pairs[].stopLossPct / maxTrendBars / addSafetyRatio | 百分比止损/趋势条数上限/加仓安全比 |
| risk_limits.portfolioStopLoss | 组合止损线（EMERGENCY→IRREVERSIBLE halt A8） |
| risk_limits.maxTotalPosition / maxSinglePair | 组合/单 pair 上限 |
| risk_limits.maxCorrelationBreak / maxDivergenceZscore / maxDivergenceTime | 相关性断裂/发散容忍 |
| statistical.meanReversion + trendFollowing | 两族统计策略参数 |

---

## 7. 死键清单（配了也不生效）

> **自动发现（P1-4，2026-09-19）**：启动日志的 `[CONFIG-AUDIT] … unknown=N` 行 + 逐条
> `UNKNOWN key '…'` WARN 即当前死键/拼错键清单，无需人工维护本节；本节只登记**已裁定为
> "保留但不生效"**的键（白名单口径，见 §9.2）。

| 键 | 位置 | 状态 |
|---|---|---|
| `modules:` 整节 + 根级 `stpMinPriceGap` | 主配置 yaml | **零读取**——开关/毒性/STP 权威全在 coordinator.yaml（V8-R6 起）；`stpMinPriceGap` 已删除（2026-09-19③ 批次E，白名单仅兼容远程旧文件） |
| portfolio.hedgeDeltaThreshold / hedgeCooldownMs | 主配置 | loader 无读取点 |
| quoting.alwaysObligation | 主配置 | 无消费者 |
| useHedging（注释提及） | coordinator 根级 | 代码无读取点（Assembler coordBool 仅根级 Hedging 有） |
| _ec_5d 内嵌 modules.toxicityDetector.adverseThreshold=0.14/vpinThreshold=0.07 | _ec_5d.yaml | **不生效**！实际 0.75/0.60 来自 coordinator.yaml——排查毒性阈值勿看错文件 |
| env.slippage | 主配置(env) | 仅 cta/sel mocker 用，UFT 忽略 |
| ~~`delta_skew_threshold` / `delta_skew_factor`~~ | hotparams.yaml | **死键已删（2026-09-19②）**：R14 删除参数后残留、不在 `paramNames()` 注册表 ⇒ 热更不生效；已从 src/dist 样例删除（**远程 hotparams.yaml 待同步**，代码白名单暂保留防旧文件 unknown 误报）。历史：coordinator.yaml:142 注释记 "R14 已删除 deltaSkewThreshold/deltaSkewFactor 键" |
| `contracts[].alias` | 主配置 | **说明性键**：人工可读别名（ao2611/ao2612），代码无消费点（白名单） |
| `quoting.maxObligationSpread` / `obligationOnlyL0` / `qtyDecay`；`risk.frequency.flattenThreshold` / `pauseThreshold` | 历史 BT 配置（configbt_v5 旧版 / _ec_5d 系） | **归档死键**：代码已删（config.yaml:112 注释：旧 obligationOnlyL0/alwaysObligation 已从代码移除）；现行键为 `obligationMaxSpreadTicks` / `positionBreach*` / `sameSide*`（白名单） |
| `spread_arbitrage.arb_close.*` | spread_arbitrage.yaml | **未启用特性的子键**：`arb_close.enabled:false` ⇒ 子键暂无消费（白名单；启用后其键会被正常读取，不受白名单影响） |
| `spread_arbitrage.statistical.pairsTrading(.entryZThreshold)` | spread_arbitrage.yaml | **休眠子策略**：当前 primaryStrategy=mean_reversion ⇒ pairsTrading 子块不被读取（白名单，同上） |
| ~~`risk.autoClearIrreversibleOnReset` / `risk.orderRatePauseMs`（**根级**）~~ | 生产样例 | **已于 2026-09-19 从样例删除**（历史记录）：loader 只读 `risk.frequency.*`（FutuConfigLoader.cpp:181-188 / RiskLimitsConfig.h:75 / FutuRiskMonitor.h:138），根级同名键无读取点；样例当时重复书写 ⇒ 运行审计 `unknown=2`，删除后归零。**改这两项请改 `risk.frequency` 下的键** |

## 8. 易错点与排障速查

| 症状 | 先查 |
|---|---|
| 回测与实盘行为不一致 | `[HOTPARAM-DRIFT]` 行（Runner.log）——差异键即分叉点；回测不吃热参 |
| 改了 hotparams.yaml 没效果 | 是回测吗？（watcher 不跑）/ 该合约是否被更高层 per-合约键覆盖（看 `Effective` 来源标签）/ 值是否越界被拒（搜 `out of range` warn） |
| 毒性太敏感/太钝 | coordinator.yaml 的 adverseThreshold/vpinThreshold（不是主配置内嵌节！） |
| 报价不动 | qphase 状态（getPhaseStr）、TOXICITY cooloff、vol EXTREME pause、spread_mult≥max×0.9 pause、义务深度不足 force_obligation |
| 单被撤又挂反复 | sticky_threshold/improve_retreat_ratio 顶单黏性 vs staleExtensionTicks 延寿两个机制区分 |
| HALT 后不恢复 | IRREVERSIBLE?（daily-loss/arb EMERGENCY）/ maxRecoveryCount 耗尽?/ cooldown 未过?/ D1 后下单错误只走 ERROR 自探恢复（10s×2^n≤60s） |
| 重启后毫秒级 `LOSS_CRITICAL` `-持仓×价格×乘数` 整数强平（已修复 2026-12-22） | 历史 bug：`session begin` 早于 `membin` 加载导致 `pos_bod` 快照为 0 → 全额持仓市值被当日亏。现 `onSessionBegin` 后处于 `_pos_restore_pending`（`hasInvalidCloseBasis` 恒 true 降级 REVERSIBLE），`onChannelReady` 持仓同步后 `reanchorPosBodAfterSync` 重锚 `pos_bod`（日志 `pos_bod re-anchored after position sync`）。若见强平先查该日志是否存在及重启前是否账实背离 |
| 撤单"消失"但交易所还在 | zombie 升级链（cancelRetryIntervalMs×cancelMaxRetries→IS_ZOMBIE→闩锁+stra_cancel_all fullCode 兜底） |
| CSV 对比不上昨天 | **不存在逐比特判据**（splitVolume srand(time(NULL))）——用统计带 ±1.5% + 健康度指标 |
| **"配置写了不生效"/键名拼错** | 看启动 `[CONFIG-AUDIT]` 三行：`unknown=N`（配了无读取点，多为拼错/死键）+ `read_missing=N`（代码读了但文件没配→静默用默认值）。生产口径只告警不阻断；详见 §9 |
| 热更某个参数没反应 | ① 是回测吗（watcher 不跑）② 看 `[HOTPARAM-DRIFT]`（热参覆盖静态键）③ 看有没有 `[HOTPARAM] param … registered but NEVER applied`（P1-4 新增覆盖自检，error 级） |
| 套利线程占了 1 个核 | `spread_arbitrage.yaml` 的 `asyncExecutor.waitMode` —— `spin` 是旧自旋环（实测满核 + 80% 内核态）；改回 `event`（默认）即事件驱动、空闲近零 CPU（P0-A） |
| 延迟告警刷屏 / 看不到真实趋势 | `performance.alertThrottleMs`（默认 300000=5min 限频）；p99 现为"最近一个汇总周期"窗口值，`[PERF] kpi` 行含 `crit_ep/warn_ep/max_p99`（P2） |

---

## 9. 配置审计与单一来源（P1-4，2026-09-19）

### 9.1 审计源与读取入口（2026-12-22 更新为唯一源名 + 按源关闭）

| 源文件 | 内容 | 读取入口 | 审计源名（`Source.name`） |
|---|---|---|---|
| 主配置（`params` 节点） | 策略身份 + 业务参数（contracts/quoting/risk/portfolio/closeout/performance/logging/monitor/order_control/baseParamsFile） | `FutuConfigLoader::load`（合并 `baseParamsFile` 后登记源） | `config.yaml@<策略id>`（如 `config.yaml@futu_mm_ma_live`，多策略不再串源） |
| coordinator yaml | 模块开关 + 模块参数 | `StrategyCoordinator::loadConfig` → `CoordinatorConfig` | `_loaded_from` 实际路径（如 `./coordinator_ma.yaml`） |
| hotparams yaml | 24 固定热参 + 本策略动态 per-合约热参键 | `FutuHotParamManager`（`logDriftSummary` / watcher） | 文件路径（如 `hotparams_ma.yaml`） |
| spread_arbitrage yaml | 套利 pair/风控/子策略 + `asyncExecutor` | `SpreadArbitrageManager::loadConfig` | `spread_arbitrage.yaml[<config_file 路径>]`（如 `spread_arbitrage.yaml[./spread_arbitrage_ec.yaml]`） |

注：未启用 `modules.useSpreadArbitrage` 的策略（如当前 MA 纯做市）不会创建 `SpreadArbitrageManager`，因此不会有对应 `spread_arbitrage` 审计源条目，属正常现象。

规则（**硬性**）：任何新增的 coordinator.yaml 读者必须走 `FutuConfigLoader`（含审计源登记）；
`StrategyCoordinator::loadConfig` 保持唯一解析点。策略层 → 协调器的字段覆盖集中在
`FutuConfigMap::applyStrategyOverrides`（13 字段，改动需同步 `test_futu_config_map.cpp`）。

### 9.2 审计口径（三档）

| 场景 | 口径 |
|---|---|
| 生产运行 | **按源独立关闭（`Source.closed`）**：每源首次 `report()` 输出 `present/read/unknown/read_missing` 并关闭该源，后续迟到加载的其他策略源仍会完整审计；`_closed` 仅作 `closed()` 查询兼容，不再全局拦截 `noteRead`。已关闭源不重复报告；同名已关闭源不重复重开。`unknown` 逐条 WARN，**不阻断启动** |
| fixture 单测 | `unknown == 0` 硬断言（`test_futu_config_audit.cpp`） |
| BT 配置 | 同生产口径；归档死键由白名单前缀兜住（BT 夹具键已补齐，四源亦为 0） |

白名单三类（`UftFutuMmStrategy.cpp::registerConfigAuditWhitelist`）：① CONFIG.md §7 死键；
② 框架/外部拥有键（replayer/data/parsers/traders/basefiles/bspolicy/env/share_domain/notifier/writer）；
③ 归档死键与文档化可选键（`contracts.alias|multiplier|tickSize`、`delta_skew_*`、休眠子配置）。

**已知审计盲区**：仅在父节点存在时才读取的键（如 `logging.*`、`performance.*` 的部分键）在父节点
缺失时不会出现在 `read_missing` 中 —— 因此 §2.4 的键表仍是权威清单，本次已把 `logging` 节显式写入两侧配置。

### 9.3 与性能/日志相关的三处口径（顺带记录）

- `performance.alertThrottleMs`：CRITICAL 告警同通道日志限频（默认 5min）；p99 判定样本 = 最近一个 60s 汇总周期（P2 窗口化），EPISODE 计数逐窗口统计。
- `logging.hotQuote*`：热路径 debug 日志闸门（默认 true + 1/10 采样）。
- `[PERF] kpi` 行（每 5min）：`t2q_p99/fc_p99/n/crit_ep/warn_ep/max_p99/reallag/hotlog/halt_shadow`
  —— 其中 `halt_shadow` 为 P1-6 阶段 1 的原因位图影子对比不一致计数（影子期需保持 0）。

---
*文档生成：2026-08-24③，基于当时 HEAD 行号锚点；后续提交可能漂移，以方法名检索为准。*
