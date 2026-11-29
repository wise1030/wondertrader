# 热更新参数体系：对齐与优化设计方案（2026-11-28，v3 决策修订）

> 依据：[hot-params-parity-review-20261127.md](hot-params-parity-review-20261127.md)
> （三轮复核定稿）的差异清单与 7 项建议。目标：**对齐**源项目的 per-expiry
> 热调能力与持久化恢复；**优化**其缺失的护栏（范围/量纲校验、审计、义务联动）
> ——源项目 set 路径无任何校验，11-27 风暴证明护栏必要。
>
> **v2（同日复核修订）**：对照两侧源码逐条验证 v1 的接线点假设后修订。
> 主要变更（详见 §I）：
> ① 新增 P0-1——EXPIRYENABLE on 分支不重推 sprd 的**现存 bug**，并入批次 2；
> ② 重写 D1 时序设计；③ 指出交易日历盲区，部署清单显式化；
> ④ 修正 §A"重推（已有）"的误导表述；⑤ §E 收窄——`appendParamAudit` 已存在；
> ⑥ B1 tick 口径统一。
>
> **v3（同日决策修订）**：持久化语义**定稿**——**全部热参数跨日持久、持续有效，
> 仅 UI 修改才变更**（否决 D1 跨日失效；tdate 不参与失效判断）。
> §A/§D/§F/§H/§I 已按此决策收敛，批次 1 工作量回落。
> 本文仍仅为方案，未动代码。

## 0. 设计原则

1. 参数语义/量纲必须与品种合约事实对齐（tick、实际价差），不允许"合法但无意义"的值；
2. 热调是 config 之上的**覆盖层**：config 是基线，热调可审计、可回滚、生效语义显式；
3. 义务相关参数（max_qsize / min_quote_qty / sprd）联动校验，单点热调不得破坏义务合规；
4. alpha 权重维持不可热调（既定要求）；持久化语义已决策为**全部跨日持久**
   （与源项目一致，v3 定稿，见 §D）——护栏（§C）与可观测（§E）因此承担主要风险防线；
5. **先修存量缺口再扩参数面**：EXPIRYENABLE 重置缺口（P0-1）不修，批次 2 新参数会复制同样的静默重置模式。

## A. per-expiry 参数补齐（对齐，8 个缺口 → 两批）

现状机制（源码实证）：
- per-expiry 热调生效路径 = `setHotParam`（:4970，range clamp + 写 hot map +
  `_hotUpdatePending`）→ worker 下一拍 `applyHotParams` → **per-expiry 重推块**（:5405-5427，
  现仅有 targ 对 + sprd trio 两块）→ erc；
- 报价路径 **live-read erc**（max_qsize :846、delta 带 :1066、sprd_fwd :702/:731、
  rp_delta :1631）——**不重推 erc 就不生效**；
- UI 面板 schema 由 `_paramRegistry` 自动生成（:5693）✔；但 per-expiry **值回显**
  （`UiExpiryView` 的 ev.targDelta/ev.sprdFwd 等，:5639-5657）是**手写路径**，
  新参数须补 ExpiryView 字段 + echo + 前端渲染。

| 批次 | 参数 | 范围（cu 校准） | 接线（v2 修正） |
|---|---|---|---|
| A1（义务/运营急需） | `max_qsize:exp` | [1,10] | setter `setMaxPosQty` 已有（:186）；**applyHotParams 重推块需新增**（读 hot map ∪ config 默认后重推） |
| | `delta_min:exp` / `delta_max:exp` | [0,0.5] / [0.5,1] | **新增 setDeltaBand**（enableExpiry 会把 delta 带与 sprd_\* 一并重置为硬编码默认 :169-182，不可复用） |
| A2（完整对齐） | `max_pos_stk:exp` / `max_pos_opt:exp` | [0,500] | 同 max_qsize：setter 已有、重推块需新增 |
| | `sprd_fut:exp` | [0,100]（元） | **新增 setSprdFut**（硬编码三处：ExpiryRiskConfig::init :111、enableExpiry :175、pricer lazy-init :1803） |
| | `enable_auto_close:exp` | 0/1 | setter `setExpiryCloseParams` 已有（:196）；**重推块需新增** |

公共改动点：
- `mkExp` 注册（HftOptionStrategy.cpp:4712 段）+ ExpiryConfig 聚合结构**末尾**加字段
  （聚合初始化顺序必须匹配——11-27 教训，min_quote_qty 注释已示范）；
- ConfigValidator `expiries[]` 键同步；
- **applyHotParams 新增 per-expiry 重推块**（每参数组一块，hot map ∪ config 默认合并后重推——模式照抄 :5405-5427）；
- **UiExpiryView 值回显字段 + :5639 段 echo + 前端渲染**（"ParamDesc 自动获得"仅覆盖面板 schema，不覆盖回显）；
- 持久化经 registry persist 自动进 hot_params.json（v3：全部持久，无分类）。

## B. 量纲校准（cu 品种适配）

| 项 | 现状 | 方案 | 影响评估（v2 修正口径） |
|---|---|---|---|
| B1 `sprd_fwd` | config 0.02（语义=forward 实际价差，**元，期货侧**；cu 期货 tick=10 元）| config → **10.0**；mkExp 范围 [0,1]→[0,50] | **已量化（2026-11-29，公式精确，corr=0）**：core_spread 半价差 ATM +0.37 元（8.70→9.07）、δ0.77 腿 +1.02 元、δ0.10 腿 +0.03 元——价差通道影响温和；**主导效应在 rp_delta 通道**（:1631 cost 项 |δ|·s_f/2：ATM 0.005→2.55 元）——义务批次恢复的 delta_risk2 cost 轻倾斜从死值变为有效表达，属设计意图。s_f=1（残留值）与 0.02 行为等价（半价差差 0.01 元），清理残留是语义修正而非行为变化 |
| B2 `sprd_fut` | 硬编码 100 元（三处 :111/:175/:1803） | 配置化（expiries[].sprd_fut），初值维持 100（只解决"不可配"） | **三处硬编码须同步改造**：setupPricer loop 补 `setSprdFut(exp, ec.sprd_fut)`，enableExpiry/lazy-init 的默认值来源改为"未配置时不覆盖"；EXPIRYENABLE on 分支重推（见 P0-1）须含 sprd_fut |
| B3 `sprd_atmvol` | 0.15（14:14 曾被热调 0.05） | 维持 0.15；热调收窄护栏见 C1 | 无行为变化 |

**tick 口径约定（v2 新增）**：所有以"tick"表达的护栏/回显（C1、C4），凡涉及
sprd_fwd / sprd_fut 一律用**期货 tick**（语义是期货侧价差，cu=10 元）；凡涉及
sprd_atmvol 换算出的期权报价半价差，用**期权 tick**（cu≈2 元）并显式标注单位。

## C. 护栏（v3：持久语义下的主要风险防线）

> v3 决策后，热调不再有"隔日自动失效"的兜底——本节护栏从"提示"升级为
> **防 11-27 式参数残留的主要防线**。

- **C1 量纲合理性告警**（生效但 WARN + UI toast）：
  - `sprd_fwd` < 1 **期货** tick → "低于 1 tick，core_spread 的 delta 项将失效"；
  - `sprd_atmvol` 较 config 默认收窄 >50% → "价差过窄，趋势行情改价/成交风险"；
  - `max_qsize < min_quote_qty` → **直接拒绝**（义务冲突，唯一硬拒绝项）；
  - **replay 路径豁免**：setHotParam 是 SETPARAM 与 replay 共用入口（:4860）；
    replay 时 ctx 未就绪（tick 查询不可用）且 `_replayingHotParams=true`——
    C1/C2 校验仅限**非 replay 且 ctx ready** 时生效，replay 只做 range clamp；
- **C2 收窄类热调二次确认**：UI ConfirmButton 流（已有组件）扩展到"spread 类参数收窄 >30%"；
- **C3 范围按品种配置化**：config 新增 `param_ranges` 段覆盖 mkExp 默认范围（换品种不改代码）；
- **C4 生效回显**：SETPARAM 响应附带"生效值 + 影响预估"（如按 B 的 tick 口径换算的半价差）。
  **异步语义**：写 hot map 即回显，erc 重推发生在 worker 下一拍
  （`_hotUpdatePending`）——回显措辞用"已接受，下一拍生效"，避免操作者误判即时生效。

## D. 持久化语义（v3 已决策：全部跨日持久，持续有效直到 UI 修改）

**决策（2026-11-28）**：否决 D1 跨日失效方案；采用源项目语义——**全部热参数
跨日持久、跨重启持久，持续生效，直到操作者经 UI（SETPARAM）显式修改**。
tdate 字段**不参与失效判断**，保留为信息性记录字段（写入 + session-begin 归一化
现状不变，:4779-4825 / :3256-3259）。

该决策的三个操作后果（风险防线相应转移）：

1. **热调键永久遮蔽 config**：某参数存在热调键后，改 config.yaml 对该参数不再生效
   （replay 恒覆盖 config 值）——运营改 config 前必须先清除/覆盖对应热调键。
   缓解：① UI"与 config 默认的差异徽标"（§E）；② **启动 replay 逐键打印恢复清单**
   （现为计数日志 :813，改为逐键 `key = value`，使"当前哪些参数被热调遮蔽"
   开盘即入日志）；③ §E 差异徽标面板常态化可见；
2. **11-27 式热调（如 sprd_atmvol 0.05）会无限期带入后续交易日**——C1 量纲护栏
   为主要防线；§H 止血的残留键清理为**强制步骤**（不存在自动失效）；
3. **RESET 需求（v3 新增，纳入批次 3）**：持久语义下需要与 SETPARAM 对称的
   恢复动作——`PARAMRESET,<key>[,<expiry>]`：删除 hot map 条目 + hot_params.json 键，
   重推 config 默认值（"热调是覆盖层"原则的反向操作）。UI 参数面板每项配
   "恢复默认"按钮（差异徽标显示非默认时可用）。

v2 曾论证的 D1 时序问题（replay 时 `_curSessionDate==0` 会破坏盘中重启恢复，
:805/:3205/:3257）随 D1 否决而消解，留档于 §I #2/#3。

**hot_params.json 仍升级 v2 格式（§E）**——ts/by 在"值永久有效"语义下更为关键：
每个长期生效的热调值都必须可溯源（何时、经何通道设置）。

## E. 审计与可观测（v2 收窄为增量——audit log 已存在）

现状（v1 遗漏）：`appendParamAudit`（:4754）已在每次 SETPARAM 时追加
`generated/param_audit.log`（`时间,key,old,new`）——操作追溯已不靠 grep Runner 日志。
本节为增量项：

- hot_params.json v2：`{"tdate":…, "params":{key:{"v":…,"ts":…,"by":"ui|replay"}}}`
  ——补"**当前值来源**"视角（audit log 是流水，json 是终态）；向后兼容读取 v1（裸数值）；
  v2 写入须同步适配 `persistHotParamsForSession`（session-begin 的 tdate 归一化重写路径）；
- UI 参数面板：每项显示"最后修改时间"（uibridge 从 v2 ts 带回）+ "与 config 默认的
  **差异徽标**"（v3：持久遮蔽风险的常态化可见手段）；
- **param_audit.log 增加轮转**（按日或按大小，防无限增长）；
- 对账脚本（`scripts/reconcile_oqm_counters.py` 同目录）消费 param_audit.log
  出当日 SETPARAM 流水——比"从 Runner 日志提取"更稳（结构化、已含 old/new）。

## F. 实施批次（每批独立部署窗口 + 显式部署清单 + 回滚）

| 批次 | 内容 | 测试点 | 工作量 |
|---|---|---|---|
| 1 | B1/B3 量纲 + C1 护栏（含 replay 豁免）+ **replay 逐键恢复日志**（§D-1） | replay 回归量化 B1 价差变化；量纲告警单测（生效 + replay 豁免）；WtOptionCore 现有 9 测试回归 | **~1 天** |
| 2 | **P0-1 修复** + A1+A2 参数补齐 + B2 | EXPIRYENABLE off→on 后 sprd/delta 带/sprd_fut/close params 全部 hot-aware 恢复用例；每参数 SETPARAM→生效→持久→replay 全链路用例；setDeltaBand 不重置 erc 其它字段用例；UiExpiryView 回显字段用例 | **~2 天** |
| 3 | C2/C3/C4 + E 审计/UI + **PARAMRESET**（§D-3） | uibridge 测试扩展；v1→v2 兼容读取用例；param_audit.log 轮转用例；PARAMRESET 清键 + 重推 config 默认用例 | ~1 天 |

**部署清单（固定动作，每批适用）**：
1. 停进程（`pkill -f` 技巧、与启动分两条 ssh）——**先停再改文件**：
   运行中进程的周期 dump（每 300s）会回写 hot_params.json，手工编辑会被覆盖；
2. 备份：`cp hot_params.json hot_params.json.bak-<date>`、config 备份
   （与 so 的 `.bak-<date>` 惯例一致）；
3. 改 config.yaml + **显式清理 hot_params.json 残留键**（11-27 残留：
   `sprd_fwd:202701`、`sprd_atmvol:202701`、`targ_vega:202701`——v3 持久语义下
   不存在自动失效，此步为强制项）；
4. so 用 `.new` + `mv -f` 原子替换（若该批含代码）；
5. 启动后核验：replay 逐键日志无残留键、"PARAMS HOT UPDATE"后的生效值、
   UI 面板与 erc 实际值一致。

**批次 1 部署记录（2026-11-29 22:23，生产 129.211.5.54）**：

- so md5 `1e0a106d`（新批次 1 构建，备份 `libWtOptionCore.so.bak-20261129-batch1` =
  45ce5277 义务合规版）；config/hot_params.json 同名 `.bak-20261129-batch1` 备份；
- hot_params.json 清理：`sprd_fwd:202701`、`sprd_atmvol:202701` 移除，保留 4 键
  （sticky_base / targ_vega:202701 / trade_shock_ticks / volcurve_weight），
  replay 日志核对一致（"4 params restored"）；
- 止血项落地（option OQM）：`wait_for_cancels: false`、`cancel_max_retries: 1`、
  `cancel_ack_timeout_ms: 5000`——future OQM 未动（最小变更面，可归因）；
- **canary 功能验证**（nc 直发 wire）：`SETPARAM sprd_fwd:202701 = 5` →
  被接受（新 clamp [0,50] 生效，旧 [0,1] 会拒绝）+ 触发 C1 告警
  `"sprd_fwd = 5 is below 1 futures tick (10)"`（tick 正确取自 hedge comminfo）
  + 回显 `(was 10)`（config 10.0 已进 erc）→ 设回 10 无告警（无告警路径 ✓）；
- 遗留：canary 在 hot_params.json 留下 `sprd_fwd:202701=10.0`（与 config 等值的
  良性覆盖，v3 持久语义下无害；批次 3 PARAMRESET 上线后可清）；
- 日志观察项：`enableExpiry` 行仍显示硬编码默认（sprd_fwd=0.01）——其调用先于
  `setExpirySpread` 推送 config 值，日志位置具误导性，批次 2 修复 EXPIRYENABLE
  重推缺口时一并调整。

**批次 2 部署记录（2026-11-29 22:43，生产 129.211.5.54）**：

- so md5 `b116ebd8`（批次 2 构建，备份 `libWtOptionCore.so.bak-20261129-batch2` =
  1e0a106d 批次 1 版）；config 无变更（sprd_fut 默认 100 = 现状行为）；进程 517809；
- 启动日志确认新语义：`enableExpiry 202701 ... (cold defaults)`；replay 5 键一致；
- **canary 序列全过**（nc 直发 wire，日志实证）：
  | 动作 | 结果 |
  |---|---|
  | `SETPARAM max_qsize:202701,0` | 被 range [1,10] 拒绝（lo=1 与 min_quote_qty=1 重合，义务硬拒绝待协议数值确认后实战验证） |
  | `SETPARAM delta_min:202701,0.2` | 接受，`(was 0.1)` ✓ |
  | `EXPIRYENABLE 202701 off→on` | ok ✓ |
  | `SETPARAM delta_min:202701,0.2`（再验） | **`(was 0.2)`——热调在报价切换后保持，P0-1 修复实证**（旧代码此处显示 was 0.1） |
  | `SETPARAM sprd_fut:202701,50 → 100` | `(was 100)` / `(was 50)` ✓ B2 热调通道通 |
  | `SETPARAM max_qsize:202701,2 → 1` | ✓ |
  | `SETPARAM enable_auto_close:202701,1 → 0` | ✓ |
- 结束状态：全部热调值设回 config 等值；hot_params.json 含 canary 留下的 4 个
  良性覆盖键（delta_min=0.1 / max_qsize=1 / sprd_fut=100 / enable_auto_close=0，
  与 config 等值行为无差异，批次 3 PARAMRESET 上线后可清）；日志 0 错误。

**批次 3 部署记录（2026-11-29 23:06，生产 129.211.5.54）**：

- so md5 `de82f9e2`（批次 3 构建，备份 `libWtOptionCore.so.bak-20261129-batch3` =
  b116ebd8 批次 2 版）；config 无变更（param_ranges 段暂不配——代码级默认即 cu
  校准值，通道留待换品种时实战启用）；进程 523752；
- **canary 实证**：
  - `PARAMRESET` ×5（delta_min/max_qsize/sprd_fut/enable_auto_close/sprd_fwd）
    全部 ok——热调键删除、回落 config 默认、批次 1/2 canary 遗留覆盖键清零；
  - hot_params.json **已转 v2 格式**：剩余 4 键全部带溯源戳
    （`{"v":0.5,"ts":...,"by":"session"}`）——重启后 by=session 即"昨日热调仍在生效"
    的可视化标志；
  - `param_audit.log`：`RESET:` 前缀 + SETPARAM 流水完整；
  - C1 护栏回归正常（sprd_fwd=5 sub-tick 告警仍触发，tick=10 数据源与 C4 共用）；
- 验证边界：C4 的 toast 预估文本为连接期瞬时帧（nc 回抓不到），其换算数据源
  （futuresPriceTick）已被 C1 告警实证，UI 实际查看留待下一交易日；C2/C3 为
  UI/配置通道，留待实战（param_ranges 段配置后即生效）。

## G. 明确不做

- alpha 权重热调（既定要求）；
- ~~源项目"一切跨日持久"不照搬~~ **v3 已反转：采纳源项目"一切跨日持久"语义**，
  配套 §C 护栏 + §E 可观测 + §D-3 RESET 承担风险防线；
- tdate 参与失效判断（否决；字段保留为信息性记录）；
- 热调写回 config.yaml（保持"config 基线 / 热调覆盖"两层清晰）；
- **min_quote_qty 热调暂缓**：义务协议数值未确认（现 config 默认 1）；
  协议确认后若出现按月份微调需求，再评估纳入 A3——C1 硬拒绝项在协议确认前
  以 config 值参与校验，不阻塞。

## H. 与既有待办的衔接（v3 更新止血步骤）

- 11-27 深夜止血项（`wait_for_cancels` 回滚 false、`cancel_max_retries 3→1`、
  `sprd_atmvol:202701` 热调回 0.15、`sprd_fwd:202701` 残留 1 的清理）并入批次 1
  的 §F 部署清单一并处理——**v3 持久语义下热调键不存在自动失效，
  残留键清理是强制步骤**；
- `min_quote_qty` 协议数值确认后，A1 的 max_qsize 热调即具备义务联动校验的
  完整语义（C1 硬拒绝项）；协议数值本身也是批次 1 前应向交易所/协议方确认的事项。

## I. 复核与决策修订记录（2026-11-28）

| # | 级别 | 修订前 | 修订后 | 依据 |
|---|---|---|---|---|
| 1 | P0 | 未列 | 新增：EXPIRYENABLE on 分支不重推 sprd trio（现存 bug：off→on 静默重置热调，且 UI echo 显示 hot map 值与生效 erc 不一致），并入批次 2 | HftOptionStrategy.cpp:4895-4910（仅 targ hot-aware）；CompositeOptionPricer.cpp:169-182（enableExpiry 重置 sprd+delta 带）；echo :5639-5657 |
| 2 | P0 | v1"replay 时校验 tdate" | v2 重写为 session-begin 失效；**v3 随 D1 否决而消解**（若日后重启失效设计，须回到此时序约束） | replay :805；赋值 :3205；:3257 注释自证 tdate=0 |
| 3 | P0 | 未列 | 交易日历盲区留档：周五夜盘与周一同一交易日（20261130）——v3 持久语义下仅影响止血步骤表述（清理为强制项） | 生产 hot_params.json tdate=20261130 实证 |
| 4 | P1 | "setMaxPosQty 重推（已有）" | 修正表述：setter 已有，**applyHotParams per-expiry 重推块需新增**（现仅 targ+sprd 两块）；UiExpiryView 值回显为手写路径需补字段 | applyHotParams :5405-5427；live-read erc :846/:1066/:702/:1631；echo :5639-5657 |
| 5 | P1 | "hot_params.json 无审计，追溯靠 grep" | 收窄：`appendParamAudit` 已写 `generated/param_audit.log`（时间,key,old,new）——§E 改为增量（v2 终态来源/UI ts/轮转/脚本消费） | :4754-4766 |
| 6 | P2 | "+2.5 元 ≈ +1.2 tick" | tick 口径统一并修正：期货 tick=10 元 → +0.21 tick（ATM 半价差 8.0→10.1 元）；期权侧回显用期权 tick；C1 明确用期货 tick | core_spread :725-737 静态核算 |
| 7 | P2 | B2 "硬编码"单点描述 | 三处硬编码（:111/:175/:1803）须同步改造；EXPIRYENABLE 重推含 sprd_fut | grep sprd_fut=100 三处实证 |
| 8 | P2 | C1 未提 replay | 护栏限非 replay 且 ctx ready（setHotParam 为共用入口，replay 时 tick 不可用） | :4860（replay 调 setHotParam）、:4970 |
| 9 | P2 | §D 参数分类 | v3 后无分类（全部持久）；§A 对应行删除 | 用户决策 |
| 10 | 优化 | C4 措辞 | 异步生效语义（`_hotUpdatePending` → worker 下一拍）写入回显设计 | :5008 `_hotUpdatePending` |
| 11 | **决策** | D1 分层失效（targ/sprd 类跨日失效 + dayScoped 标志） | **v3 定稿：全部跨日持久、持续有效直到 UI 修改**；tdate 不参与失效判断；§D 重写；批次 1 工作量回落 ~1 天 | 用户决策 2026-11-28 |
| 12 | 优化 | — | 持久语义的对称配套：**PARAMRESET 命令 + UI"恢复默认"**（§D-3，批次 3）、**replay 逐键恢复日志**（§D-1，批次 1） | — |

## J. 证据索引

- 生效链路：`HftOptionStrategy.cpp:4970-5018`（setHotParam：clamp/写 map/persist/audit/toast）、
  `:5335-5427`（applyHotParams：全局块 + per-expiry targ/sprd 重推块）、
  `:4754-4766`（appendParamAudit → generated/param_audit.log）、
  `:4779-4825`（writeHotParams 全文件重写）、`:805-813`（init 期 replay 计数日志）、
  `:3195-3262`（session-begin/end：`_curSessionDate` 赋值 + persistHotParamsForSession 归一化）；
- erc 消费：`CompositeOptionPricer.cpp:702-715`（__getForwardSpread/__getFutureSpread/
  __getAtmvolSpread）、`:725-745`（core_spread）、`:846-858`（max_qsize/min_quote_qty）、
  `:1066`（delta 带）、`:1631-1632`（rp_delta）、`:111/:175/:1803`（sprd_fut=100 三处）、
  `:169-182`（enableExpiry 重置）、`:1795-1810`（lazy-init 默认）；
- EXPIRYENABLE：`HftOptionStrategy.cpp:4885-4915`（on 分支重推清单，缺 sprd）；
- UI：`:5639-5657`（ExpiryView 手写 echo）、`:5693-5702`（pSchema registry 生成）；
- 源项目对照：见 [hot-params-parity-review-20261127.md](hot-params-parity-review-20261127.md) §1-§3。
