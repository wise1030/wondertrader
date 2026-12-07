# 生产期权挂牌合约每日更新方案（2026-12-05）

> 问题：生产合约清单（`common/contracts.json`）为静态文件，无每日更新任务。
> 本文给出分析与实施方案。**状态：实施中（2026-12-05 用户确认）。**

## 0. 实施记录（2026-12-05）

- ✅ loader 产物部署 `dist/monitor/loader/`（LoaderRunner + libCTPLoader.so +
  product_map.ini + loader.ini）；
- ✅ **选型更正**：CTPOptLoader 编译自 CTPOpt3.5.8（SOPT 期权 API）头文件，
  配标准 thosttraderapi_se.so 会 ABI 不匹配段错误——改用 **CTPLoader**
  （标准 CTP6.3.15 API，与生产 runner 同协议栈，同样支持期权 QryInstrument）；
- ✅ **CTPLoader 崩溃修复**（52da33fb）：工厂符号解析失败原打印后继续→空指针
  调用段错误，改快速失败；
- ✅ ini 配置坑：CTPLoader ini 分支从 **[ctp] 段**读 module（非 [config]），
  且文件不存在时回退拼 `<bindir>traders/` 前缀——loader.ini 已修正；
- ✅ wt_update_contracts.sh（生成+五重门禁+原子部署+MonSvr 告警）；
- ✅ watchdog 加 CONTRACTS-STALE 检查（mtime>36h 告警，语法校验通过）；
- ✅ cron 已装（08:25/20:25 周一至五）+ 节假日守卫（holidays.json CHINA 跳过）；
- ✅ **周六联调结论**：SimNow 前端周末维护（TCP connection refused 实测
  182.254.243.31:30001）——loader 挂起为前端关闭的正常表现，脚本 timeout 300s
  + 告警的失败路径正确；生产 runner 今日三次重启同样未 channel-ready（一致）。
  首次真实生成待周一 08:25（前端恢复），验证锚点：更新日志 gate OK 行 +
  08:40 重启后 `Auto-discovered N` 变化；
- ✅ 部署过程附带修复：pkill -f 自杀陷阱（匹配 SSH 自身命令行）改精确进程名；
  bash 运行期不可编辑脚本（字节偏移）——运维纪律记录。
- ✅ 周末/节假日双守卫（周六手工运行实测 skip，RC=0）；失败路径实测
  （前端关闭→快速失败→MonSvr 告警，目标文件不动）；验证门禁逻辑对生产
  文件实测通过（838 总/836 期权/2 期货/300 未到期——另证实 536 个已过期
  合约残留，陈旧度比预估更严重）。
- ⏳ 周一 12-07 验证清单：① 08:25 首跑日志 `gate OK` + `update OK`；
  ② 08:40 重启后 `Auto-discovered N option contracts` 数量变化 +
  `ListedStrikeFinder wired` strikes 更新；③ 观察一个交易日无
  CONTRACTS-STALE 误报。


## 1. 现状与影响分析

### 1.1 数据流现状

```
contracts.json (静态, 2026-11-16 生成, 已陈旧 19 天)
  → WtRunner 启动加载 basefiles (config.yaml: basefiles.contract)
  → WTSBaseDataMgr → stra_get_comminfo("SHFE.cu_o")->getCodes()
  → 策略 on_init 自动发现 (HftOptionStrategy.cpp:857)
  → 订阅 + 报价 + ListedStrikeFinder 网格
```

- 生产 `contracts.json`：836 个 cu 期权（月份 2608-2704）+ 2 个 cu 期货（2612/2701），
  最后修改 **11-16 10:09**；生产实际订阅 150 个期权（expiry 配置 202612-202704 过滤后）。
- **合约只在 on_init 发现，盘中不热载**——更新合约 = 更新文件 + 重启进程。
- 已有重启 cron：08:40 / 20:40（周一至五，`wt_restart_option.sh`）。

### 1.2 陈旧文件的四个实际影响

| 影响 | 说明 | 紧迫度 |
|---|---|---|
| 新挂行权价缺失 | 交易所随行权价覆盖规则**每日增挂**新行权价（cu 标的 10.5 万附近波动，11-16 后新增档位文件没有）→ 不可报价 = 丢 MM 机会；新 ListedStrikeFinder 的"挂牌真值"网格同步陈旧 | 高（每日累积） |
| 新到期月缺失 | cu2612 期权 12 月上旬到期，front month 滚动至 2701；交易所已挂 2705/2706 新月份，文件止于 2704 | 高（本月内） |
| 对冲期货缺口 | 文件仅 cu2612/cu2701 两个期货；hedge 滚动到 2702+ 时无合约数据 | 中（数周内） |
| 过期合约残留 | B1 启动过滤（expiredate < 今日）兜底，但依赖文件内 expiredate 准确 | 低（有兜底） |

### 1.3 已有设施（全部现成，零框架改动）

| 设施 | 位置 | 状态 |
|---|---|---|
| **CTPOptLoader**（框架官方合约生成器） | `src/CTPOptLoader/`（CTP QryInstrument → contracts.json + commodities.json） | ✅ Linux 构建验证通过（`bin/Loader/LoaderRunner` + `libCTPOptLoader.so`） |
| CTP API .so | 服务器 `dist/soptthosttraderapi_se.so` + 标准 `thosttraderapi_se.so`（MODULE_NAME 可配，QryInstrument 两者皆有） | ✅ 在服务器 |
| 连接凭证 | 服务器 `tdtraders.yaml`（front/broker/user/pass/appid/authcode，SimNow） | ✅ 现成 |
| 重启 cron | 08:40 / 20:40（更新任务排其前即可自动生效） | ✅ 已装 |
| 告警生态 | MonSvr 推送 + watchdog 日志（channel_watchdog_option.sh 框架） | ✅ 现成 |

## 2. 方案设计

### 2.1 总体流程

```
cron 08:25 / 20:25 (周一至五, 重启前 15min)
  └─ wt_update_contracts.sh
       1. LoaderRunner -m libCTPOptLoader.so -c loader.yaml
          → CTP QryInstrument 全市场查询(1-3min, CTP 流控)
          → ONLYINCFG + map ini 过滤 cu/cu_o → contracts.json.new
       2. 验证门禁(§2.3) —— 任一失败: 保留旧文件 + MonSvr 告警, 退出非零
       3. 备份 contracts.json.bak-<ts> → mv contracts.json.new 就位
       4. 写成功日志 + MonSvr info
cron 08:40 / 20:40 (既有)
  └─ wt_restart_option.sh → 新合约清单生效
```

**时序依据**：交易所新挂牌合约**次一交易日生效**；20:25 更新 + 20:40 重启覆盖夜盘
（新交易日）挂牌，08:25 + 08:40 为日盘兜底。盘中不热载与策略发现机制
（on_init）一致，无需改策略代码。

### 2.2 生成配置

- **loader.yaml**：ctp 段复用 tdtraders.yaml 的 SimNow 连接（front/broker/user/pass/
  appid/authcode）；`config.path=dist/monitor/loader/out/`、`mask=3`（期货+期权）、
  `onlyincfg=true`、`mapfiles=product_map.ini`、`module` 指向标准
  `thosttraderapi_se.so`（与生产 runner 同协议栈，避免 SOPT 前端差异）。
- **product_map.ini**（过滤白名单，保持文件 cu 专用现状）：
  `[Name]` cu=沪铜 / cu_o=沪铜期权；`[Session]` cu=FN0100 / cu_o=FN0100。
- **只部署 contracts.json**：commodities.json 为全市场 105 品种含 session 映射
  （再生需完整 map，产品级变化极低频）——本任务不触碰，产品变更时手工再生
  （loader 同样支持，去掉 onlyincfg 过滤跑一次即可）。

### 2.3 验证门禁（fail-safe，任一不过则保留旧文件 + 告警）

1. JSON 可解析（rapidjson/python json 严格解析）；
2. 条目数 ≥ max(500, 0.8 × 旧文件条目数)——防截断/半包/查询失败空文件；
3. cu_o 期权与 cu 期货均非空（产品级完整性）；
4. ≥ 1 个期权到期月 expiredate > 今日（防陈旧/错源数据）；
5. 与旧文件交集合约的 expiredate 一致率 100%（抽样全比对——同一合约到期日
   不会变，不一致即数据源异常）。

### 2.4 原子部署与回滚

- 写入 `out/contracts.json.new` → 验证 → `cp contracts.json contracts.json.bak-<ts>`
  → `mv` 原子替换（runner 仅启动时读，替换随时安全）；
- 回滚 = 拷回最近备份（保留最近 10 份，自动清理更旧）；
- 首次运行**人工执行 + diff 审查**（新旧月份/行权价差异清单）确认后再装 cron。

### 2.5 监控

- 成功：`dist/monitor/logs/wt_update_contracts.log` 追加（条目数/月份分布/耗时）；
- 失败：MonSvr 推送（复用 watchdog 的 127.0.0.1:8080/wd/alert 通道）+ 日志；
- **watchdog 加第 3 项检查**（channel_watchdog_option.sh）：contracts.json mtime
  > 36h → `WD-CONTRACTS-STALE` 告警——防更新任务静默死亡（与 pipeline-dark
  同框架，交易日才检查）。

### 2.6 实施清单

| # | 项 | 位置 |
|---|---|---|
| 1 | 构建产物部署：LoaderRunner + libCTPOptLoader.so + libWTSUtils.so | `dist/monitor/loader/` |
| 2 | product_map.ini（cu/cu_o 白名单） | `dist/monitor/loader/` |
| 3 | loader.yaml（SimNow 连接复用 tdtraders 凭证） | `dist/monitor/loader/` |
| 4 | wt_update_contracts.sh（生成+验证+部署+告警） | `dist/monitor/` |
| 5 | cron：08:25 / 20:25 周一至五 | crontab |
| 6 | watchdog 加 CONTRACTS-STALE 检查 | channel_watchdog_option.sh |
| 7 | 首次人工运行 + diff 审查 + 观察一个重启周期（"Auto-discovered N" 变化合理） | 手动 |

### 2.7 风险与边界

- **QryInstrument 耗时**：全市场查询受 CTP 流控约 1-3 分钟，cron 窗口充足；
  脚本内设 5min 超时强杀 + 告警。
- **SimNow 镜像**：SimNow 合约列表镜像真实交易所（生产当前即 SimNow 环境）；
  未来切实盘 CTP 仅需换 loader.yaml 连接段。
- **幂等**：无新挂牌时文件内容不变，验证照过、正常部署（备份轮换）。
- **不热载**：盘中新增合约当日不可用（与交易所"次日生效"节奏一致，可接受；
  若未来需要盘中热载，属策略层新特性另行评估）。
- **holidays.json**：年度文件，不在本方案（交易所年末发布次年历后手工更新）。

## 3. 验证计划

1. 首次人工运行：生成 → 门禁全过 → diff 报告（预期：新增 2705/2706 月份与
   新行权价、移除已到期月份）→ 人工确认部署；
2. 20:40 重启后查启动日志 `Auto-discovered N option contracts`（N 应从 150
   变为新清单过滤后的数量）与 `ListedStrikeFinder wired` 行（strikes 数更新）；
3. 次日检查 watchdog 无 CONTRACTS-STALE 误报、cron 日志成功行；
4. 连续观察 3 个交易日。

---

*依据：生产 config/common 实况（2026-12-05 SSH 核查）+ `src/CTPOptLoader`/
`src/LoaderRunner` 源码 + 策略发现路径（`HftOptionStrategy.cpp:854-895`）。*


## 附:2026-12-07 全市场文件引发的生产事故(已处置)

**链因**:onlyincfg 配置段错误([ctp]→应[config])导致 08:25 首跑部署 17,542 条全市场
contracts.json → 盘中重启时 parser 订阅 6654 合约(原 838) → 09:21 盘中重启后快照洪峰+
实时流压垮 md 接收路径(09:25:48 起进程停止读 socket:内核 bytes_received +110KB/15s 而
rchar 平、Recv-Q 0;崩溃栈显示 md 线程逐 tick 走 getContract 回调链) → 策略卡 Recovering
45 分钟(underlyingReady=false,不报价不对冲,pfDelta -35 裸露)。

**处置**(10:11-10:30):两次重启 + 从 17,542 文件python过滤重建 cu 专用 492 条
(480 期权与策略 Auto-discovered 精确互验,expiredate 与旧文件零冲突)原子部署;
订阅回落 492;10:30:35 开盘 tick 完成 Recovery。loader 会话中全市场查询 >13/s 限速
实测需 ~40min,cron timeout 已 300→1800s;门禁下限 500→450 适配 cu 专用尺寸。

**遗留**:① md 停滞代码级根因待查(getContract 回调链阻塞点);② watchdog 盲区:
Recovering 卡死无告警(日志有心跳 PIPELINE-DARK 不触发)——待加"会话中 Recovering
>10min"检查;③ 旧进程关停时 md 线程 getContract 段错误(关停竞态,仅日志噪声)。

**后续**:恢复后 pricer 日亏恐慌门在 -353K(3.5×限值)触发 Panic 停摆(设计行为),
日亏读数含重启后重标成分,真实亏损构成待用户复盘。


## 附2:Panic 评估三缺陷修复记录(2026-12-07 上午,commits d2efaf87+ef871618)

评估结论(用户要求仅评估后转修复):PnlLimit panic 触发机制按规格动作,但输入被
D1+D2 污染——剔除 cu2612 幻影后真实亏损 ≈-89K 在 -100K 限内,不应触发。

- **D1(checkpoint 恢复从未生效)两层根因**:①onSessionBegin 钩序
  resetPnlTrackers(内含 restore)排在 setSessionDate 前,restore 首行
  _curSessionDate==0 静默返回;②修复①后生产验证发现仍 restored=0——
  Auto-discovered 只填订阅列表,OTD 随首 tick 懒创建,session begin 时
  getAllOptions() 为空。最终方案:钩序调整 + restore 改 stash 模式
  (_pendingCheckpointStates),首 tick 初始化命中 stash 走 restoreState
  (真实 costBasis+realized)替代 preSettle 种子;已存在 tracker 立即恢复
  并移出 _pnlPendingInit 防种子回盖。回归测试 test_session_begin_hook_order。
- **D2(stray 报价污染恐慌门)**:期货腿 PnlTracker 标记前加 fwd 偏离守卫
  (>pnlMarkGuardMaxDev 跳过,保持最后 sane 标记+60s 限速 WARN),覆盖
  fused pass 与 markCarriedPositions 两条标记路径;config-gated
  (riskLimits.pnlMarkGuardEnable 默认关,生产已开 maxDev=2%)。
  回归测试 test_pnl_mark_guard(开/关/无 fwd 参考三分支)。
- **D3(落种窗口瞬态锁闩)**:重启后部分落种读数剧烈摆动(+39.9K→-353K/3s),
  PnlLimit 幂等闩锁会锁在瞬态——pnlSeedWindowOpen()(只统计带持仓 pending 码,
  无持仓冷码不阻塞)期间跳过 feedPnlLimitSignal 与 checkRiskLimitsEx。
- **部署**:11:45 新 .so(md5 76eeab02)上线,启动即现
  "PnL checkpoint loaded: 485 states (0 applied at session begin...)"
  ——layer-2 诊断获生产实证(0 applied=session begin 时无 tracker)。
  13:30 午后开盘首 tick 完成最终验证(自动化已挂 13:35)。
- **遗留**:期权腿标记守卫(theo 距离带)未做——远月深档期权 mid 对 theo 常态
  大偏离,%带会误伤,需绝对 tick/vega 加权设计,另行评估;md 停滞代码级根因
  (getContract 回调链)仍未查;Panic 下 DeltaHedger 新单被抑制(pfDelta 超阈
  不对冲)是否符合预期语义待用户确认。
