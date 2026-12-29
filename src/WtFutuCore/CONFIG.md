# WtFutuCore 配置文件逐键说明（含热更新配置）

> 配套文档：README.md（架构与业务逻辑）。本文覆盖全部 yaml 的每个字段：
> 键路径｜类型｜示例值｜缺省｜说明（单位/效果/生效方式）。
> 行号锚点 = 解析代码位置，可对照检查。
>
> **生效时机三类**：
> - `启动`——进程启动读取一次，改后需重启
> - `热更`——实盘经 FutuConsole UI / `hotparam_cli.py` 命令 → 桥 `_cb_mtx` 单写者执行器应用并原子落盘 JSON 快照（回测不生效！）
> - `静态基线`——`config.yaml` / `coordinator.yaml` 静态值：热参键未被显式覆盖时以此为准；已被覆盖键重启从 JSON 快照恢复覆盖值（见 §4）
>
> **2026-09-19 更新（P1-4 配置单一来源，历史里程碑）**：新增 §9「配置审计与单一来源」；
> 当时静态配置文件源（config / coordinator / spread_arbitrage，另加早期 hotparams 文件源）`read_missing` 与 `unknown` 归零；
> **现行审计源只含静态配置文件源**（`config.yaml@<sid>`、coordinator 实际路径、启用套利时的 `spread_arbitrage.yaml[<路径>]` 等；热参覆盖键走 live 内核与 JSON 快照，不纳入旧 yaml 文件热更审计，源数随启用策略/套利文件数变化，不写死），见 §9。
> 键所有权与逐键说明以本文件为现行来源（历史 `AGENTS.md §19.12` 键表见 `docs/archive/AGENTS_FULL_BACKUP_PRE_SIMPLIFY_2026-12-29.md`）；`logging.*`、`performance.alertThrottleMs`、`zombieLatch.maxHoldMs`、`spread_arbitrage.asyncExecutor.*` 已收录。
>
> **2026-12-22 参数体系治理更新（本轮已上线）**：
> - **报价参数四层优先级**（`baseSpread`/`baseQty` 字段级独立）：per-合约热参键 > per-合约静态 `contracts[].baseSpread/baseQty` > 全局热参 `base_spread/base_qty` > 全局静态 `quoting.baseSpread/baseQty`（详见 §4.4）。
> - **区间单一规格表 `param_spec`**（`FutuConfig.h`）：`baseSpread` 统一 `[0.5, 20]` ticks、`baseQty` 统一 `(0, 100]` 手，loader / 热参 bounds / 启动交叉校验三处同一来源，废除原 loader `(0,20]` 与热参 `[0.5,20]` 矛盾。
> - **单位显式键与别名**：`baseSpreadTicks` > `baseSpread` > `base_spread`，`baseQtyLots` > `baseQty` > `base_qty`（snake_case 兼容并打 deprecated warn）。
> - **公共参数块复用**：支持 `params.baseParamsFile` 外部 yaml，由 C++ 层递归合并（见 §2.4 `baseParamsFile`）。
> - **审计改为按源独立关闭**（`Source.closed`）：源名唯一化（`config.yaml@<策略id>`、`spread_arbitrage.yaml[<路径>]`），各源首次 report 后只关闭自身，不再拦截后续迟到策略源（见 §9）。
> - **配置审计生产基线（2026-12-22 当时记录）**：上线后当时全部已加载静态源实测 `unknown=0 read_missing=0`（当前源数取决于启用策略与套利文件，验收以各活跃静态源 `unknown=0 read_missing=0` 为准）；`analyzerStrongAlphaThreshold`（默认 0.3）、`inFlightTimeoutMs`（默认 120000）、`fallbackMaxTotalPosition`（默认 20.0）已显式写入生产 yaml。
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
- [§4 热更新配置 UI 命令与 JSON 快照（24 固定键 + 动态 per-合约键）](#4-热更新配置-ui-命令与-json-快照)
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
 └ 实盘热参（独立链路，不读热参 yaml、无共享内存热参输入）:
      FutuConsole (:8080) 热参工作台 / 本地 hotparam_cli.py / 导入导出
        → FutuUiBridge 受控命令队列 → 策略 _cb_mtx 单写者执行器 (set_params/reset_to_base/undo_last/restore_state)
        → 后台原子写 generated/param_store/hotparam_state_<sid>.json 持久化; 启动由快照恢复显式覆盖项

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
| isBacktest | bool | 回测 true / **生产 false** | **false** | — | 回测开关。**缺失时装配层不会注入回放时钟域而按实盘 wall/steady 时钟与实盘持久化路径运行，导致回测不确定性/误写实盘状态文件**（见 `AGENTS.md` §2.5 与 §5.3） |
| coordinatorConfig | string | ./coordinator.yaml | "coordinator.yaml" | — | 模块开关/参数唯一权威文件路径（:35） |
| spreadArbitrageConfig | string | ./spread_arbitrage.yaml | 同名缺省 | — | 套利配置路径（:36） |
| baseParamsFile | string | (未配) | ""（不配则不合并） | 文件加载失败拒绝启动 | **公共默认参数模板文件路径**（2026-12-22 新增）。启动时若存在该键，C++ 层用 `WTSCfgLoader::load_from_file` 读取外部 yaml，并与本策略 `params` 递归合并：**同名对象递归合并，数组/标量由本策略覆盖公共模板，同名键只写入一次**（不依赖内置 yamlcpp 不支持的 `<<:` 合并锚点）。相对路径相对进程工作目录解析，生产建议绝对路径。读取后记入 `baseParamsFile` 审计键 |

#### monitor 节（MonitorBridge 文件格式桥，非现行 Web 监控链路）

| 键 | 类型 | 缺省 | 说明 |
|---|---|---|---|
| monitor.enabled | bool | false | `MonitorBridge` 文件落盘开关（生产 true）。写 `generated/stradata/<sid>.json` 与 `generated/outputs/<sid>/trades.csv`、`funds.csv` 供既有离线复盘/历史格式契约使用（**MonSvr 已退役禁用，现行 FutuConsole 走 `FutuUiBridge` + middleware `:8080` 直连，不读 `stradata`、也不依赖 `MonitorBridge` 在线链路**）。**2026-12-23 起异步化**：回调线程只投递轻量 POD，独立后台 writer 线程写盘；`convert_trades.py` 默认另写 `trades_membin_reconcile.csv` 对照文件，不再覆盖 `trades.csv` |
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
| quoteMode | string | B1 | B1 | A/B1/B2 大小写精确 | **v2.1 三主模式唯一选择键**（无 legacy/多层混排）：A=原生 quote 对义务；B1=普通单做市义务（缺省）；B2=自由做市可挂单边。三模式手数/retreat/价格同源，B2 唯一区别为单腿独立准入无 W_max 成对联考 |
| scoutEnabled / scoutOffsetTicks / scoutMoveCancelTicks / scoutCancelBudgetRatio | bool/double | false / 1.0 / 2.0 / 0.6 | 同左 | 开启时 scoutQty 整数 `[1,baseQty]`、offset>=0、move>0、0<budget<=1 | **可选 scout 插件（v2.1 起 A/B1/B2 均可开启，默认全 false）**。scout 成交快撤剩余 scout 并**强制连带整对撤主做市剩余**（A 走 `stra_cancel_quote`），不写主 retreat 锚；子参数无条件 `read` 记账，`scoutEnabled:false` 配子键也不产生 unknown |
| ~~numLevels~~ | uint32 | 镜像保留 | 1 | loader 保留 [1,10] 校验 | **v2.1 主 Quoter 已删 `QuoterConfig.num_levels` 字段不消费**；仅为 24 槽热参历史镜像兼容保留读取（主报价恒单对） |
| baseSpread | double | 回测 2.5 / **src 模板 15.0（拍板优选）** | 2.0 | `param_spec` **[0.5,20]** ticks | 全局基础价差(ticks)。支持别名 `baseSpreadTicks`/`base_spread`。被热参覆盖时的完整优先级见 §4.4（per-合约热参 > per-合约静态 > 全局热参 > 本键）。注：15.0/20 优选组合的回测证据来自 EC 口径（第 1 周 +20.83 万、周外 -3.05 万），MA 等 1 tick 盘口品种线上不照搬 15 跳 |
| baseQty | double | 回测 3.0 / **生产 10.0** | 5.0 | `param_spec` `(0,100]` 手 | 全局基础报单量(手)。支持别名 `baseQtyLots`/`base_qty`。优先级同上 |
| ~~levelQtyMultiplier~~ / ~~levelStep~~ / ~~stickyThreshold~~ / ~~improveRetreatRatio~~ | double | 镜像保留 | 0.7 / 1.0 / 1.0 / 2.0 | 保留 loader 既有读取 | **v2.1 主 Quoter 已删对应 4 个 `QuoterConfig` 字段与 `updateStickyParams`，不消费**；仅为 24 槽热参固定数组与 UI 契约兼容保留 `FutuMmConfig` 镜像（`Quoter` 只热更 `base_spread`/`base_qty`/`protect_ticks`/`max_price_deviation`） |
| maxPriceDeviation | double | 20.0 | 20.0 | W6 [0,100] ticks | 最大价格偏离（超限撤旧不挂新）。热参可覆盖 |
| useBilateralQuote | bool | false | false | E9 与 obligationLevel≠0 互斥 | 路径 A 双边报价接口（当前禁用，启用需专项验证——B+ 复核遗留） |
| priceProtection | bool | true | true | — | 价格保护总开关（protect_ticks 关闭应走此开关而非配 0） |
| protectTicks | double | 1.0 | 1.0 | — | 保护带宽度(ticks)：报价不得进入对手价×带内。热参可覆盖（下界 0.5） |
| ~~qtyDecayFactor~~ / ~~obligTargetSpreadTicks~~ / ~~scoutCancelOnFill~~ / ~~scoutEscalateMain~~ | — | **v2.1 已彻底删读取** | — | **白名单豁免** | **已废止死键/假开关**（v2.1 代码零读取，字段全删）：历史/线上 yaml 残留（含线上历史 `qtyDecayFactor: 0.7`）由 `quoting.*` 白名单豁免保证 `unknown=0`、不拒启动、**绝不假生效**。主手数统一满 `baseQty` 不衰减；scout 成交恒连带撤主单；内钳无软目标宽度参数 |
| obligationMinQty | double | 回测 3 / **生产 10.0** | 10.0 | E12 >0; W2 <scoutQty | 义务总深度阈值(手)：同侧总挂量低于此值强制补义务层 |
| obligationMaxSpreadTicks | double | **src 模板 20** | 10.0 | — | 双边全宽上限 W_max (ticks)：A/B1 成对宽度硬上限，B2 不做成对联考；v2.1 拍板优选组合中为 20（代码缺省仍为 10.0） |
| ~~obligationLevel~~ | uint32 | 镜像保留 | 0 | 仅记账 | 旧混排义务层序号已忽略（loader 告警提示已废弃，模式只看 `quoteMode`）；保留 `read` 记账避免 unknown |
| scoutQty | double | (未配)/1.0 | 1.0 | 开启时整数 [1,baseQty] | scout 插件固定手数（仅 `scoutEnabled:true` 时使用，不衰减） |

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
`haltGate.mode: legacy`（已废弃兼容键，门禁固定为 `evaluateQuoteGate`）；`bilateralStatsLogIntervalSec: 300` / `bilateralStatsLogDir: ./Logs`；
`pipeline.paramUpdateInterval: 100` / `pipeline.alphaSensitivity: 2.0`；
`modules.zombieLatch: {reprobeMs: 45000, telemetryMs: 60000, maxHoldMs: 120000}`；`modules.skewDriver.hrSlowWindowMs: 300000`；
`modules.toxicityDetector.enabled: true`；`modules.spreadOptimizer.pauseSpreadMultRatio: 0.9`；`modules.selfTradePrevention.enabled: true`。

**生产 spread_arbitrage.yaml 样例**：`pairs[0] = {id: ag0812, leg1: SHFE.ag.ag2608, leg2: SHFE.ag.ag2612, ratio/ratio2: 1.0, leg1/leg2Multiplier: 1.0, entryZScore: 2.0, exitZScore: 0.5, stopLossZ: 4.0, stopLossPct: 0.02, maxTrendBars: 50, addSafetyRatio: 0.75, maxPosition: 20, windowSize: 200}`；
`maxTotalPosition: 20`、`maxPairs: 3`、`signalCooldownMs: 2000`、`minSignalConfidence: 0.5`、`minProfitThresholdTicks: 1.0`；
`asyncExecutor: {signalIntervalUs: 5000, maxWaitUs: 10000, ticksPerSignal: 5, waitMode: event, tickQueueSize: 1024, orderQueueSize: 256}`。
（线上对应为 `ao1112` 组合、`maxTotalPosition 5`、`maxPairs 1`、`signalCooldownMs 30000`、`maxPosition 3` —— 样例与线上按品种而不同。）

**运行期热参取值与覆盖项**：`src/WtFutuCore/config/` **不再提供 `hotparams.yaml`**（旧文件热参已彻底删除）。当前生效值、静态基线与覆盖状态以 FutuConsole「热参工作台」、`hotparam_cli.py show --label MA` 或 `generated/param_store/hotparam_state_<sid>.json` 为准；注册键全集与边界见 §4.1（`hotLiveSpecs()` 单一来源，24 固定键）。

### 2.6 生产样例自检（2026-09-19，与最新源码逐项比对）

**当前自检方法（可复用，任何配置改动后建议重跑）**
1. 复制 `src/WtFutuCore/config/config.yaml` 到临时目录，**仅把 `isBacktest` 改为 `true`**
   （见 `AGENTS.md` §5.3 回测纪律：回测必须显式 `isBacktest: true` 并 `useAsyncArbThread: false` 以启用纯回放时钟与同步线程模型）；
2. 把 `coordinatorConfig` / `spreadArbitrageConfig` 指向 `src/WtFutuCore/config/` 的另两个文件
   （**不需要、也不要再放 `hotparams.yaml`**；回测只读静态配置、不读 JSON 快照）；
3. 用 `WtBtRunner` 跑一段极短回放（初始化即完成全部校验，无需真实行情）；
4. 检查各静态源 `[CONFIG-AUDIT]` 行（`config.yaml@<id>`、coordinator、启用套利时的 `spread_arbitrage.yaml[...]`）+ `parameter validation passed` + `Config validation passed (N errors, M warnings)`；实盘启动另看 `hotparam kernel ready ... restored_from_snapshot=...` 与 `FutuHotParam[<sid>] Effective ...` 行确认覆盖恢复与报价参数。

**2026-09-19 历史自检留档（含已删除的 hotparams 文件审计源，数值仅作历史参考，不可当现行口径）**

当时自检覆盖 `config.yaml`（present=87/read=80）、`coordinator.yaml`（114/93）、早期 `hotparams.yaml`（26/24，后删 2 死键为 24/24）、`spread_arbitrage.yaml`（68/53），`unknown=0 read_missing=0`；`parameter validation passed` 与 `Config validation passed (0 errors, 0 warnings)` 通过。当时用 `[HOTPARAM-DRIFT]` 对账热参文件与静态值——**该日志与 yaml 热参源现已不存在**；现行核对静态与热参覆盖差异改用 UI/`hotparam_cli.py show` 的静态基线 vs 当前生效值对比。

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
与热参注册键重叠的字段，仅在该键被显式热参覆盖时运行时取热参值；未被显式覆盖的键仍以本静态文件为基线（见 §4 优先级链）。
> **生产样例 vs 线上（2026-09-19 核对）**：`src/WtFutuCore/config/coordinator.yaml` 是**保守样例**——
> `useAsyncArbThread: false`、`usePerformanceMonitor: false`；**线上实跑两者均为 true**（低延迟套利线程 + 性能采集）。
> `haltGate.mode` 两侧当前均为 `legacy`（现已废弃兼容读取，不再切换门禁模式）。其余差异见 §2.5。

### 3.1 根级开关与运行参数

| 键 | 类型 | 示例 | 缺省 | 生效 | 说明（加载点 StrategyCoordinator.cpp） |
|---|---|---|---|---|---|
| **haltGate.mode** | string | legacy | **legacy** | 启动 | **已废弃兼容键（2026-12-26 起）**：`HaltGate` 三模式开关与影子位图已废除，报价门禁固定为单一纯只读 `StrategyCoordinator::evaluateQuoteGate`（`QuoteGate.h`）。本键仅兼容读取以防 `ConfigAudit` 报 unknown：`legacy` 静默，非 `legacy` 值打 WARN 忽略 |
| useMarketMaking | bool | true | true | 启动 | MM 总开关；false 级联关 toxicity/spreadOptimizer(:237,260-263) |
| useSpreadArbitrage | bool | true | false | 启动 | 套利开关；=true 时 STP 强制开启(Assembler:309-312) |
| useAsyncArbThread | bool | false | **true** | 启动 | **回测必须 false**（主线程同步保可复现，Assembler:145） |
| usePerformanceMonitor / usePerformanceAnalyzer | bool | false/false | false | 启动 | 延迟监控/绩效分析开关 |
| use_signal_aggregator | bool | true | true | 启动 | 新信号架构；false 走 legacy(:239) |
| takerReduceThreshold | double | 1.0 | 1.3 | 启动 | util=\|净头寸\|/maxPosition 超此值→taker 减仓；0=禁用(:321)。R8-c(3a) 起示例/生产=1.0 |
| takerReduceTargetUtil | double | 0.8 | 0.8 | 启动 | 减仓目标利用率(:322) |
| takerReduceCooldownMs | uint32 | 30000 | 30000 | 启动 | 每合约限频 ms(:323) |
| ~~requoteAfterFillMinIntervalMs~~ | uint32 | **v2.1 已删读取** | — | 白名单 `requoteAfterFillMinIntervalMs` | **随 `requoteAfterFill` 一并退役**：事件补挂入口已删除，所有报价重算/重挂唯一收敛到行情线程下一 tick `processQuoting`；成交回报线程只写主 retreat 锚 + 整对撤，撤成回报只做清理。历史 coordinator.yaml 残留键由白名单豁免 `unknown=0` |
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
| pauseSpreadMultRatio | 0.9 | 0.9 | B-3 起 runaway 停报余量比例：对未按 maxSpreadMult 封顶的需求乘子判定且有效值取 max(1.0, 本值)，即默认仅需求乘子突破 maxSpreadMult(3.0) 才停报，正常落入 [2.7,3.0] 上限区间不再自停；V10-R10 起 toxicitySpreadFactor/toxicityMinScore 键已删除 |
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

## 4. 热更新配置 UI 命令与 JSON 快照

> **【2026-12-23 起唯一现行模型】UI 主导命令 → `_cb_mtx` 单写者执行器 → JSON 快照持久化**：
> - **唯一运行模型**：FutuConsole（**`:8080`** 直连）「热参工作台」→ middleware 写通道 → 策略内 `FutuUiBridge` →
>   策略回调线程在 **`_cb_mtx` 锁内单写者执行器**执行受控桥命令（`set_params` / `reset_to_base` / `undo_last` / `restore_state`）。
>   本地应急 CLI `hotparam_cli.py`（经同一 `FutuUiBridge` 桥直连）与 UI 导入导出为**共用同一执行器**的入口/后备（导入导出先在 Python 侧解析参数包成扁平键值，再转成 `set_params` 走同一执行器；C++ 不解析热参 yaml）。
> - **持久化与恢复**：策略后台写盘线程原子写 `generated/param_store/hotparam_state_<sid>.json`
>   （tmp+fsync+rename 原子替换 + `.bak` 兜底 + `generated/param_store/<sid>/history/v_<version>.json` 版本快照 + `hotparam_audit_<sid>.jsonl` 审计流水）。
>   重启时（`restorePersisted=true`）从该 JSON 快照恢复显式覆盖项（`restored_from_snapshot=true`）。
>   **旧 `hotparams.yaml` / `hotparams_*.yaml` 文件热更、`FutuHotParamWatcher` 轮询、`sync_param` 共享内存、`hotparamsFile` 键与回退开关已全部删除下线**——改热参 yaml、放旧文件或删热参 yaml 键**都不会**热生效。
> - **JSON 快照结构（`FutuHotParamLive.cpp:480-512,558-594`）**：顶层含 `schema_version:1`、`sid`、`version`、`updated_wall_ms`、
>   `last_actor`、`last_reason`、`fixed`、`per_contract`：
>   - `fixed` 是对象，**只写当前被显式覆盖的固定键**（键 → 值）；解码恢复时只把 `fixed` 中出现的键标记 `overridden=1`。
>   - `per_contract` 是对象，**只写有合约覆盖的 `<code>`**，内部只写有覆盖的 `base_spread` / `base_qty`；恢复时对应置 `has_bs` / `has_bq` 标记。
>   - 内存 `HotLiveState` 与桥 `param_state` 查询接口均显式携带 `overridden` / `has_bs` / `has_bq` 标记；未出现在快照 `fixed`/`per_contract` 中的键视为**未覆盖**，重启仍跟随最新静态基线。

> **⚠ 撤覆盖铁律（极易踩坑，务必加粗牢记）**：
> **改 yaml 或删除 yaml 里的热参键，不会撤掉 JSON 快照 `fixed` / `per_contract` 里的显式覆盖！**
> 因为覆盖状态的唯一持久化载体是 JSON 快照，不再有任何热参 yaml 被读取；删 `hotparams*.yaml` 的键、或只改 `config.yaml` 同名静态键，对已被覆盖的热参键都不起作用（重启仍被快照覆盖项压住）。
> **撤掉覆盖、回落静态基线必须走以下受控命令**：
> - **UI（首选）**：FutuConsole `:8080`「热参工作台」→ 单键「**恢复基线**」（支持全局键与合约键）、「**全部恢复基线**」（二次确认）或「Undo 撤销上一批」（上一批为 Undo 时变为 Redo）。
> - **本地 CLI（与 UI 同一执行器）**：`scripts/deployment/hotparam_cli.py` 的 `reset` 子命令（位置参数给 `KEY ...` 或 `--all`，对应桥命令 **`reset_to_base`**，`hotparam_cli.py:511-521`）：
>   ```bash
>   # 先 dry-run 预览（不生效）
>   python3 hotparam_cli.py reset --label MA base_spread phi --dry-run
>   # 恢复指定键（支持合约键如 base_spread.CZCE.MA705；位置参数列键名，不是 --keys 选项）
>   python3 hotparam_cli.py reset --label MA base_spread phi base_spread.CZCE.MA701 --reason "撤掉显式覆盖回落基线"
>   # 恢复全部固定键与全部合约覆盖（必须显式 --all 防误清）
>   python3 hotparam_cli.py reset --label MA --all --reason "全部恢复静态基线"
>   ```
>   撤销上一批用 `hotparam_cli.py undo --label MA --reason "..."`（桥命令 `undo_last`）。
> - 另注：`params.hotparam.restorePersisted=false` 重启会忽略快照回静态基线并把旧快照改名 `.bak`（属启动配置开关，需重启；日常运行中撤覆盖请用上面的 UI/CLI `reset`/`reset_to_base`）。

**`params.hotparam` 配置键表（策略 `params` 下，共 5 个静态键，启动读取）**：

| 键 | 默认 | 线上 | 说明 |
|---|---|---|---|
| `controlEnabled` | `false` | `true` | 策略侧热参写总开关；`false` 时所有写命令 fail-closed 拒绝 |
| `controlToken` | `""` | 必配 | 桥 `admin_auth` 独立写口令；`controlEnabled=true` 而它为 `""` 时 fail-closed 拒写（与 middleware `WTFUTU_CONTROL_TOKEN` 一致） |
| `restorePersisted` | `true` | `true` | 重启是否从 `generated/param_store/hotparam_state_<sid>.json`（或 `.bak`）恢复显式覆盖；`false` 忽略快照回静态基线并改旧快照名 `.bak` |
| `allowRiskHotUpdate` | `false` | `false` | 是否允许 `set_params` 直接写 `risk_tier=1` 参数（`max_delta`、`contract_max_delta`）；`reset_to_base`/`undo_last`/`restore_state` 恢复类操作不受此限以便清理历史覆盖 |
| `stateDir` | `"generated/param_store"` | 同左 | JSON 快照、`history/`、`hotparam_audit_<sid>.jsonl` 存放目录（相对 Runner 工作目录） |

> - 注册表 `hotLiveSpecs()`（`FutuHotParamLive.cpp`）是热参键名与范围 `[lo,hi]` 单一来源，`FutuHotParamManager::paramNames()` 与其一一对应；
>   `applyAll`/应用链路带「注册即应用」覆盖自检——已注册参数若从未被取用打 error 级 `[HOTPARAM] param ... registered but NEVER applied`。
> - 参数包导入导出格式是扁平 `key: value` YAML（UI 导入/导出按钮或 CLI `import`/`export`），仅作**一次性导入载体**（导入后写入 live 内核与 JSON 快照），**绝不监听该文件**；`presets/*.yaml` 套参同样仅被动一次性读取。
> - `min_profit_threshold_ticks` 不在热参表内：权威是 `spread_arbitrage.yaml`，executor 实时读 `SpreadArbitrageManager` 配置，改该 yaml + 重启生效。

### 4.1 参数总表

| 键 | 未覆盖时基线来源 | 注册默认来源 | 热路径边界[lo,hi] | 应用目标 |
|---|---|---|---|---|
| base_spread | config.quoting.baseSpread（未覆盖时） | config.quoting.baseSpread | `param_spec` [0.5,20] | GLFTParams + FutuQuoter（受 §4.4 四层优先级约束） |
| base_qty | 10.0 | quoting.baseQty | `param_spec` (0,100] | FutuQuoter（受 §4.4 四层优先级约束） |
| ~~level_qty_multiplier~~ / ~~level_step~~ | 0.7 / 1.0 | 镜像保留 | 同原规格 | **仅 FutuMmConfig 镜像**（v2.1 `QuoterConfig` 已删字段，Quoter 零消费；24 槽表不动） |
| max_delta | 30 | portfolio.maxDelta | [1e-6,1e8] | Portfolio.portfolio_max_delta + Coordinator（`risk_tier=1`） |
| **contract_max_delta** | 30 | anchor 合约 ci.max_delta（B2） | [1e-6,1e8] | Portfolio.setContractMaxDelta **全部合约**（差异化需重启；`risk_tier=1`） |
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
| ~~delta_skew_threshold~~ / ~~delta_skew_factor~~ | — | — | — | **已删除，非注册热参**（skew 走 coordinator.yaml 非热参键：`skewTickMax=4`/`skewHysteresis=0.05`/`deltaSkewPower=1.0` 等） |
| max_spread_mult | 3.0 | GLFTParams | [0,100] | GLFTParams |
| min_spread_mult | 1.0 | GLFTParams | [0,100] | GLFTParams |
| depth_sensitivity | 0.5 | GLFTParams | [0,1000] | GLFTParams |
| low_confidence_spread_factor | 2.0 | GLFTParams | [0,100] | GLFTParams |
| sticky_threshold | 2.0 | quoting.stickyThreshold | [0.01,10]（0=churn 防呆拒收） | quoter->updateStickyParams |
| improve_retreat_ratio | 2.0 | quoting.improveRetreatRatio | [0,1000] | 同上 |
| protect_ticks | 1.0 | quoting.protectTicks | [0.5,1e4]（<半 tick 拒收；关闭走 price_protection 开关） | quoter->updateProtectionParams |
| max_price_deviation | 20.0 | quoting.maxPriceDeviation | [0,1e6] | quoter->updateMaxPriceDeviation |

### 4.2 生效链路、快照恢复与校验规则

```
启动 T0 (实盘 restorePersisted=true):
  静态加载 (config.yaml + coordinator.yaml) 作为热参基线 base_defaults
  → 读取 generated/param_store/hotparam_state_<sid>.json (主文件损坏尝试 .bak; 双损坏回静态基线并告警)
  → 解码快照: 仅 fixed 中出现的键置 overridden=1, 仅 per_contract 中出现的字段置 has_bs/has_bq;
    未注册键跳过并记 warning ("snapshot fixed key ... not in registry; skipped"), 越界值跳过并记 warning
  → 应用覆盖值并打印:
      UftFutuMmStrategy[...] hotparam kernel ready: version=... restored_from_snapshot=true/false overlaid_fixed=... snapshot=...
      FutuHotParam[<sid>] Effective <code>: baseSpread=<值> baseQty=<值>

运行期 (FutuConsole UI :8080 / hotparam_cli.py / 导入导出):
  客户端提交命令 (UI 默认先 dry-run 预览 old->new 与交叉提示, 确认后正式提交, 带 reason / actor)
  → FutuUiBridge 受控命令通道 (校验 auth + admin_auth(controlToken), controlEnabled=true)
  → 策略侧 _cb_mtx 单写者执行器 (串行化所有来源, 无并发写竞争, 无文件 watcher):
      键合法性/有限数/bounds 校验 → 交叉区间硬拒检查 → 计算 next HotLiveState
      → 刷组件 (GLFTParams/quoter/SignalAggregator/Portfolio/Coordinator) → 组件回读校验
      (回读不一致自动回滚并报错) → 更新 cur state, version+1, 返回 ok:true 回执
  → 后台写盘线程异步原子落盘 hotparam_state_<sid>.json + 追加 hotparam_audit_<sid>.jsonl + 写 history/v_<version>.json
  → 前端/CLI 通过 param_state 观察 version 与 persisted_version (UI 上分别为内存版本与落盘版本, 相差 >2s 亮红告警)

回测 (isBacktest=true): 不读 JSON 快照、不启动热参写盘线程、不开放 live 桥写 → 只吃 config/coordinator 静态配置!
```

**校验与交叉复查口径**：
- 数值校验：非有限数（NaN/inf）/越出 `hotLiveSpecs()` `[lo,hi]` / 未注册固定键 / 非法合约键 → 拒收（批量 `set_params` **整批原子拒收**，不半批生效；旧值保留）。
- 交叉区间倒置（`min_spread_mult > max_spread_mult`、`confidence_weight_min > confidence_weight_max`）**整批硬拒**；其余交叉提示（五路权重和偏离 1.0 超 ±0.1、满挂深度 `< obligationMinQty`、`portfolio_max_delta >` 合约硬顶、`contract_max_delta >` 硬顶）只 WARN 不硬拦（`[HOTPARAM-CHECK]`）。
- `protect_ticks` 静态基线哨兵：`config.yaml` 静态若为 `-1`，`reset_to_base` 回落基线允许恢复 `-1`（静态原语义）；显式热写仍要求 `>=0.5`。
- 来源标签由 `getQuotingSourceTag` / `getQuotingSourceTagsBatch` 计算并经 `param_state` / UI / CLI `show` 暴露（注：代码中 `FutuHotParamManager.cpp:563` 的 `Effective` 日志行打印的是最终数值 `baseSpread=... baseQty=...`，来源标签以查询接口/页面显示为准）：

| 标签 | 真实判定（`FutuHotParamManager.cpp:1118-1126`） |
|---|---|
| `contract-hotparam` | live 状态该合约 `pc[cidx].has_bs && bs > 0`（或 `has_bq && bq > 0`）：有该合约显式覆盖 |
| `contract-config` | 无该合约覆盖，但 `config.yaml` 的 `contracts[].baseSpread` / `baseQty` 静态值 > 0 |
| `global-hotparam` | 无合约覆盖且无合约静态值，且全局键 `st.overridden[HP_BASE_SPREAD/BASE_QTY]` 为真（全局被显式覆盖） |
| `global-config` | 上述覆盖均不存在，使用全局未覆盖当前值（即静态基线值） |

### 4.3 热更注意事项

1. **回执即生效，落盘异步可观测**：命令在 `_cb_mtx` 内完成刷组件与回读校验后才回 `ok:true`；快照 JSON 由后台线程原子落盘，UI 顶部同时显示内存版本与落盘版本。
2. **单批原子与双口令**：批量任一值非法整批拒收；HTTP 写需查看 Cookie + `X-WT-Control-Token` 头，桥侧还需 `controlEnabled=true` 且 `admin_auth(controlToken)` 通过。
3. `contract_max_delta` 仍应用到**全部合约**同一值（合约差异需改静态配置重启）；`baseSpread/baseQty` 支持 per-合约显式覆盖（见 §4.4）。
4. 结构性参数不在热参表（`autoCancel`/`maxOrders`/`orderErrorThreshold` 等）——改静态 yaml 需重启。
5. **回测只走静态配置**：回测验证某组参数直接改主配置 / `coordinator.yaml` 静态键；不要在回测目录放热参 yaml 或依赖快照（回测忽略快照）。
6. **撤覆盖只能用 `reset`/`reset_to_base`（或 UI 恢复基线）/ Undo**：删除或修改任何 yaml 键都不会撤掉 JSON 快照中的覆盖项。

### 4.4 per-合约热参键与报价参数四层优先级

#### 键格式与覆盖标记

- per-合约键名为 `base_spread.<code>` / `base_qty.<code>`（如 `base_spread.CZCE.MA701`、`base_qty.INE.ec2701`），`<code>` 为 `ContractInfo.code`（`config.yaml` 中的合约标识，如 `CZCE.MA701`、`INE.ec2701`）。
- 在 live 内核 `HotLiveState` 中每个合约槽以 `pc[cidx].has_bs` / `has_bq` 表示**是否显式覆盖**及对应覆盖值；JSON 快照 `per_contract` 段只保存 `has_*` 为真的合约字段。
- 覆盖标记**只由受控命令（`set_params` 合约键、`reset_to_base` 合约恢复、`restore_state` 快照恢复）改变**，不存在 `syncFromFile`、文件 `present` 或删除 yaml 行导致的自动回落。

#### 四层优先级（字段级独立判定）

`baseSpread` 与 `baseQty` 分开解析（同一合约可一个字段走覆盖、另一个走静态；纯函数 `FutuHotParamManager::resolveQuotingParams` 与 live 内核 `getQuotingSourceTagsBatch` 同口径）：

```
第 1 层: per-合约显式覆盖   —— live 状态 pc.has_bs / has_bq (JSON 快照 per_contract.<code>.base_spread / base_qty)
第 2 层: per-合约静态配置   —— config.yaml contracts[].baseSpread / baseQty > 0 (loader 已用 param_spec 过滤越界)
第 3 层: 全局热参当前值     —— live 状态全局 base_spread / base_qty 当前值 (若被显式覆盖则标签为 global-hotparam)
第 4 层: 全局静态基线       —— config.yaml quoting.baseSpread / baseQty (未显式覆盖的全局键值, 标签 global-config)
```

- **撤掉 per-合约覆盖**：对相应合约键执行 `reset` / `reset_to_base`（如 `python3 hotparam_cli.py reset --label MA base_spread.CZCE.MA701 --reason "撤合约覆盖"`）或 UI 对该合约键点「恢复基线」，使 `has_bs`/`has_bq` 清零并同步从快照 `per_contract` 移除该字段，下一拍即按上表回落到第 2/3/4 层。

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
| ~~`delta_skew_threshold` / `delta_skew_factor`~~ | 非注册热参键（静态配置白名单兼容历史残留） | **已删除，不在 `hotLiveSpecs()` / `paramNames()` 注册表**：热更命令若传此二键会因未注册拒收；JSON 快照 `fixed` 若残留未注册键在恢复解码时跳过并记 warning（`FutuHotParamLive.cpp:571-574`），不会生效。代码静态审计白名单保留 `delta_skew_*` 仅用于兼容含历史注释残留的静态 yaml |
| `contracts[].alias` | 主配置 | **说明性键**：人工可读别名（ao2611/ao2612），代码无消费点（白名单） |
| `quoting.qtyDecayFactor` / `quoting.obligTargetSpreadTicks` / `quoting.scoutCancelOnFill` / `quoting.scoutEscalateMain` / 根级 `requoteAfterFillMinIntervalMs` | 主配置 quoting / coordinator 根 | **v2.1 退役死键（白名单）**：代码读取与字段已彻底删除（含 `obligTargetSpreadTicks` 超范围拒载校验），线上旧 yaml 残留不触发 unknown 也不生效 |
| `quoting.maxObligationSpread` / `obligationOnlyL0` / `qtyDecay`；`risk.frequency.flattenThreshold` / `pauseThreshold` | 历史 BT 配置（configbt_v5 旧版 / _ec_5d 系） | **归档死键**：代码已删（config.yaml:112 注释：旧 obligationOnlyL0/alwaysObligation 已从代码移除）；现行键为 `obligationMaxSpreadTicks` / `positionBreach*` / `sameSide*`（白名单） |
| `spread_arbitrage.arb_close.*` | spread_arbitrage.yaml | **未启用特性的子键**：`arb_close.enabled:false` ⇒ 子键暂无消费（白名单；启用后其键会被正常读取，不受白名单影响） |
| `spread_arbitrage.statistical.pairsTrading(.entryZThreshold)` | spread_arbitrage.yaml | **休眠子策略**：当前 primaryStrategy=mean_reversion ⇒ pairsTrading 子块不被读取（白名单，同上） |
| ~~`risk.autoClearIrreversibleOnReset` / `risk.orderRatePauseMs`（**根级**）~~ | 生产样例 | **已于 2026-09-19 从样例删除**（历史记录）：loader 只读 `risk.frequency.*`（FutuConfigLoader.cpp:181-188 / RiskLimitsConfig.h:75 / FutuRiskMonitor.h:138），根级同名键无读取点；样例当时重复书写 ⇒ 运行审计 `unknown=2`，删除后归零。**改这两项请改 `risk.frequency` 下的键** |

## 8. 易错点与排障速查

| 症状 | 先查 |
|---|---|
| 回测与实盘行为不一致 | 回测只吃静态 config/coordinator，实盘还会叠加 JSON 快照显式覆盖（`restorePersisted`）——用 UI/`hotparam_cli.py show` 对比 `static_base` 与当前值/`overridden` 找出实盘被覆盖键 |
| 改了 `hotparams*.yaml` 没效果 / 删了 yaml 键覆盖还在 | **正常现象（旧文件热更已删除下线）**：覆盖持久化在 `generated/param_store/hotparam_state_<sid>.json`；请改走 FutuConsole UI 或 `hotparam_cli.py set`，撤覆盖用 UI「恢复基线」或 `hotparam_cli.py reset`（`reset_to_base`） |
| 毒性太敏感/太钝 | coordinator.yaml 的 adverseThreshold/vpinThreshold（不是主配置内嵌节！） |
| 报价不动 | qphase 状态（getPhaseStr）、TOXICITY cooloff、vol EXTREME pause、spread_mult≥max×0.9 pause、义务深度不足 force_obligation |
| 单被撤又挂反复 | sticky_threshold/improve_retreat_ratio 顶单黏性 vs staleExtensionTicks 延寿两个机制区分 |
| HALT 后不恢复 | IRREVERSIBLE?（daily-loss/arb EMERGENCY）/ maxRecoveryCount 耗尽?/ cooldown 未过?/ D1 后下单错误只走 ERROR 自探恢复（10s×2^n≤60s） |
| 重启后毫秒级 `LOSS_CRITICAL` `-持仓×价格×乘数` 整数强平（已修复 2026-12-22） | 历史 bug：`session begin` 早于 `membin` 加载导致 `pos_bod` 快照为 0 → 全额持仓市值被当日亏。现 `onSessionBegin` 后处于 `_pos_restore_pending`（`hasInvalidCloseBasis` 恒 true 降级 REVERSIBLE），`onChannelReady` 持仓同步后 `reanchorPosBodAfterSync` 重锚 `pos_bod`（日志 `pos_bod re-anchored after position sync`）。若见强平先查该日志是否存在及重启前是否账实背离 |
| 撤单"消失"但交易所还在 | zombie 升级链（cancelRetryIntervalMs×cancelMaxRetries→IS_ZOMBIE→闩锁+stra_cancel_all fullCode 兜底） |
| CSV 对比不上昨天 | **不存在逐比特判据**（splitVolume srand(time(NULL))）——用统计带 ±1.5% + 健康度指标 |
| **"配置写了不生效"/键名拼错** | 看启动 `[CONFIG-AUDIT]` 三行：`unknown=N`（配了无读取点，多为拼错/死键）+ `read_missing=N`（代码读了但文件没配→静默用默认值）。生产口径只告警不阻断；详见 §9 |
| 热更命令返回 ok 但生效值与预期不符 / 被拒 | ① 看回执/`param_state` 中 `overridden` 与来源标签（合约键是否被 per-合约显式覆盖挡住：`contract-hotparam` > `contract-config` > `global-*`）② 查 `hotparam_audit_<sid>.jsonl` 与日志 `[HOTPARAM]` / `[HOTPARAM-CHECK]` / `out of range` / `risk_forbidden` / `readonly` 拒收原因 ③ 看是否有 `[HOTPARAM] param … registered but NEVER applied`（error 级覆盖自检） |
| 套利线程占了 1 个核 | `spread_arbitrage.yaml` 的 `asyncExecutor.waitMode` —— `spin` 是旧自旋环（实测满核 + 80% 内核态）；改回 `event`（默认）即事件驱动、空闲近零 CPU（P0-A） |
| 延迟告警刷屏 / 看不到真实趋势 | `performance.alertThrottleMs`（默认 300000=5min 限频）；p99 现为"最近一个汇总周期"窗口值，`[PERF] kpi` 行含 `crit_ep/warn_ep/max_p99`（P2） |

---

## 9. 配置审计与单一来源（P1-4，2026-09-19）

### 9.1 审计源与读取入口（静态配置文件源；热参走 live 内核与 JSON 快照，源名唯一 + 按源关闭）

| 源文件 | 内容 | 读取入口 | 审计源名（`Source.name`） |
|---|---|---|---|
| 主配置（`params` 节点） | 策略身份 + 业务参数（contracts/quoting/risk/portfolio/closeout/performance/logging/monitor/order_control/baseParamsFile） | `FutuConfigLoader::load`（合并 `baseParamsFile` 后登记源） | `config.yaml@<策略id>`（如 `config.yaml@futu_mm_ma_live`，多策略不再串源） |
| coordinator yaml | 模块开关 + 模块参数 | `StrategyCoordinator::loadConfig` → `CoordinatorConfig` | `_loaded_from` 实际路径（如 `./coordinator_ma.yaml`） |
| spread_arbitrage yaml | 套利 pair/风控/子策略 + `asyncExecutor` | `SpreadArbitrageManager::loadConfig` | `spread_arbitrage.yaml[<config_file 路径>]`（如 `spread_arbitrage.yaml[./spread_arbitrage_ec.yaml]`） |

注：未启用 `modules.useSpreadArbitrage` 的策略（如当前 MA 纯做市）不会创建 `SpreadArbitrageManager`，因此不会有对应 `spread_arbitrage` 审计源条目，属正常现象（所以审计源总数随启用策略与套利文件而变，不写死）。**热参覆盖键走 live 内核与 JSON 快照（`param_state` / `hotparam_audit_<sid>.jsonl`），不纳入旧 yaml 文件热更审计源**。

规则（**硬性**）：任何新增的 coordinator.yaml 读者必须走 `FutuConfigLoader`（含审计源登记）；
`StrategyCoordinator::loadConfig` 保持唯一解析点。策略层 → 协调器的字段覆盖集中在
`FutuConfigMap::applyStrategyOverrides`（13 字段，改动需同步 `test_futu_config_map.cpp`）。

### 9.2 审计口径（三档）

| 场景 | 口径 |
|---|---|
| 生产运行 | **按源独立关闭（`Source.closed`）**：每源首次 `report()` 输出 `present/read/unknown/read_missing` 并关闭该源，后续迟到加载的其他策略源仍会完整审计；`_closed` 仅作 `closed()` 查询兼容，不再全局拦截 `noteRead`。已关闭源不重复报告；同名已关闭源不重复重开。`unknown` 逐条 WARN，**不阻断启动** |
| fixture 单测 | `unknown == 0` 硬断言（`test_futu_config_audit.cpp`） |
| BT 配置 | 同生产口径；归档死键由白名单前缀兜住（BT 夹具静态源均已补齐，`unknown=0 read_missing=0`） |

白名单三类（`UftFutuMmStrategy.cpp::registerConfigAuditWhitelist`）：① CONFIG.md §7 死键；
② 框架/外部拥有键（replayer/data/parsers/traders/basefiles/bspolicy/env/share_domain/notifier/writer）；
③ 归档死键与文档化可选键（`contracts.alias|multiplier|tickSize`、`delta_skew_*`、休眠子配置）。

**已知审计盲区**：仅在父节点存在时才读取的键（如 `logging.*`、`performance.*` 的部分键）在父节点
缺失时不会出现在 `read_missing` 中 —— 因此 §2.4 的键表仍是权威清单，本次已把 `logging` 节显式写入两侧配置。

### 9.3 与性能/日志相关的三处口径（顺带记录）

- `performance.alertThrottleMs`：CRITICAL 告警同通道日志限频（默认 5min）；p99 判定样本 = 最近一个 60s 汇总周期（P2 窗口化），EPISODE 计数逐窗口统计。
- `logging.hotQuote*`：热路径 debug 日志闸门（默认 true + 1/10 采样）。
- `[PERF] kpi` 行（每 5min）：`t2q_p99/fc_p99/n/crit_ep/warn_ep/max_p99/reallag/hotlog`（原 `halt_shadow` 与 `[PERF] halt-gate` 位图行随影子双写一并删除）。

---
*文档生成：2026-08-24③，基于当时 HEAD 行号锚点；后续提交可能漂移，以方法名检索为准。*
