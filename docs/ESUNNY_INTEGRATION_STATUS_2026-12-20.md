# Esunny 集成状态与处置（2026-12-20）

> 结论先行：**Esunny 视为「未启用插件」**。干净 HEAD 的构建产物不含 Esunny；工作区里存在的
> Esunny 集成改动尚未提交，且其依赖的 `src/ParserEsunny/` 完全未入库。在 Reference / OrderId /
> Match 实测完成前，生产 quote 门禁保持禁用。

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
