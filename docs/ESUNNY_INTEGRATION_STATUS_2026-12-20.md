# Esunny 集成状态与处置（2026-12-20）

> 结论先行（**2026-12-20 生产只读巡检后更正**）：
> **仓库层面** Esunny 仍未进入默认构建（干净 HEAD 不含、其依赖的 `src/ParserEsunny/` 未入库）；
> 但**生产层面它已经是期货链的正式交易通道**——`dist/WtRunnerFutu` 以 `module: TraderEsunny`
> 运行 `WtUftRunner`，12-18 单日 14394 次撤单应答、43711 条委托通知。
> 原文「视为未启用插件」的结论**只对仓库成立，对生产不成立**，此处更正。
> 生产未使用原生 quote 路径（期权侧 `enable_quote_api: false` / `quote_style: buy_sell`）。

## 1. 实测事实（2026-12-20）

| 项 | 状态 | 证据 |
|------|------|------|
| 顶层构建是否包含 Esunny（干净 HEAD） | **否** | `git show HEAD:src/CMakeLists.txt` 中无 `Esunny` 字样 |
| 顶层构建是否包含 Esunny（工作区） | 是（**未提交**） | `src/CMakeLists.txt:70-71` `ADD_SUBDIRECTORY(ParserEsunny)`、`:95-96` `ADD_SUBDIRECTORY(TraderEsunny)` |
| `src/TraderEsunny/*` 是否入库 | 是（7 个文件，含 `tests/test_quote_state.cpp`） | `git ls-tree -r HEAD src | grep -i esunny` |
| `src/ParserEsunny/` 是否入库 | **否**（整目录未跟踪） | `git status --short` → `?? src/ParserEsunny/` |
| `src/TraderEsunny/tdtraders.yaml` | 未跟踪 | 同上 |
| 隔离验证树（`git archive HEAD src`） | 含 `src/TraderEsunny/`，**不被构建** | 顶层 CMake 无 `ADD_SUBDIRECTORY` |

## 2. 风险

1. **工作区与干净 HEAD 的构建行为不一致**：带着未提交的 `src/CMakeLists.txt` 构建会把 Esunny
   拉进来；换一台机器按 HEAD 克隆则不会。排障时必须先确认用的是哪一棵树。
2. **只提交 CMake 改动会导致构建失败**：`ADD_SUBDIRECTORY(ParserEsunny)` 指向的目录未入库，
   任何按该提交克隆的构建都会在 configure 阶段报错。二者必须同批提交或都不提交。
3. **已入库但不被构建的 TraderEsunny 源码**属于事实上的死代码：修改它不会在常规构建中暴露
   编译错误。

## 3. 处置决定

- **不启用**：本次不改顶层 `src/CMakeLists.txt`、不提交 `src/ParserEsunny/` 与
  `tdtraders.yaml`（均为他人未提交工作）。
- **文档声明为未启用插件**：任何部署/排障文档在引用 Esunny 时必须注明「需显式加入顶层构建，
  且生产 quote 门禁仍禁用」。
- **启用前置条件**（缺一不可）：
  1. `ParserEsunny/` 与 `tdtraders.yaml` 入库，且与顶层 CMake 改动同批提交；
  2. Reference / OrderId / Match 三项实测通过；
  3. 生产 `quoting_mode` 保持 `buy_sell`，quote 门禁继续禁用。

## 4. 独立构建（SDK 无关部分）

`src/TraderEsunny/CMakeLists.txt` 自带 `PROJECT()` 与 `test_esunny_quote_state` 目标，
不依赖 Esunny SDK，可独立构建并运行（2026-12-20 实测通过，输出
`All Esunny quote-state tests passed`）：

```bash
cmake -S src/TraderEsunny -B ~/build/esunny
cmake --build ~/build/esunny --target test_esunny_quote_state -j4
~/build/esunny/test_esunny_quote_state
```

注意：同一 CMakeLists 的 `TraderEsunny` 库目标依赖 `${INCS}` / `${LNKS}` 与 SDK 头文件，
独立构建时不在本次验证范围内。

## 5. 生产实际运行情况（2026-12-20 只读巡检）

| 项 | 实测 | 证据 |
|---|---|---|
| 期货链进程 | `WtUftRunner -c dist/WtRunnerFutu/config.yaml`（UFT 框架，运行 42.6h） | `ps` |
| 期货链通道 | `id: trader_esunny` / `module: TraderEsunny` | `dist/WtRunnerFutu/tdtraders.yaml:4-5` |
| 部署产物 | `traders/libTraderEsunny.so`，Dec 9 23:36 | 目录列表 |
| 期权链 | `WtRunner`（HFT）+ `id: simnow` / `module: TraderCTP` | `dist/WtRunnerOption/tdtraders.yaml:3-4` |
| 12-18 交易量 | 撤单应答 14394、委托通知 43711、撤单被拒 285（284×`20029` 指定委托状态无法撤单 + 1×`20035` 系统号异常） | `Logs/Trader/trader_esunny_2026-12-18.log` |
| 报价模式 | 期权 `enable_quote_api: false` + `quote_style: buy_sell` | `dist/WtRunnerOption/config.yaml:221-222,228-229` |

### 5.1 由此产生的风险（对原文第 2 节的修正）

1. 原文「已入库但不被构建的 TraderEsunny 源码属于事实上的死代码」**不准确**：生产跑的
   `libTraderEsunny.so` 是用**未提交的 `src/CMakeLists.txt`** 构建的。也就是说，
   **按 HEAD 重建不出生产二进制**——排障时必须先确认用的是哪一棵树（原文风险 1 的升级版）。
2. 生产 Esunny 撤单被拒 285 次/日，但适配器侧 UFT Z1 逻辑全天 **0 触发**
   （`strings libWtUftCore.so` 含 Z1 字符串，日志中 `cancel-error`/`CANCEL-UNCONFIRMED` 为 0 条）：
   根因是网关 `onTraderError(err)` 不传 action，Z1 首行 `pData == NULL` 即返回。
3. 撤单被拒的直接诱因是**同一秒重复撤单**（89% 的被拒订单此前已有成功撤单应答），
   属策略/适配器侧重试逻辑，不在网关。

### 5.2 处置决定的修订

- 「不启用」的表述改为：**仓库默认构建仍不启用**（本次仍不改顶层 `src/CMakeLists.txt`、
  不提交他人未跟踪的 `src/ParserEsunny/` 与 `tdtraders.yaml`）。
- 「生产 quote 门禁保持禁用」继续成立：生产期权侧确认为 `buy_sell`，未使用原生 quote。
- 原文「启用前置条件」中「Reference / OrderId / Match 三项实测通过」在生产已有**真实柜台证据**
  （撤单/委托/成交回报均正常），但**该证据来自未入库的构建配置**，仍需在入库后复现。
