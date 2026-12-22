# esunny_cleanup — 易盛(Esunny)应急撤单与平仓对账工具

用于处理**旧进程孤儿挂单跨重启成交**、**账实背离需人工平仓对齐**等紧急场景（P0 启动清扫未上线期间的兜底工具）。
2026-12-22 夜盘 MA 持仓背离（柜台多 21/22 vs 本地 0）即由本工具清场恢复。

## 运行前提（不可违反）

1. **严禁在 `WtUftRunner` 运行时运行本工具**——同一 Esunny 账号多会话会互踢交易通道（含只读 `check`）。
   请通过 `run_cleanup.sh` 执行，它默认拒绝在 Runner 存活时运行，只有显式传 `--stop-runner` 才会先停机。
2. **严禁用开发分支 `src/Includes` 直接编译**——开发分支 `ITraderApi.h` 若含 RFQ 等新增虚函数，
   虚表槽位与线上 `traders/libTraderEsunny.so` 错位会导致段错误或调错接口。必须使用 `build.sh`。
3. 本工具**只改账户侧挂单与柜台持仓，不修改策略 `position.membin`**。
   因此 `clean` 的 `TARGET_NET` 必须设置为**策略本地账本持仓**（可用 `../read_position_membin.py` 只读核对），
   使平完后柜台净仓 == 本地 `membin` 净仓，重启后本地与柜台天然一致、无漂移。
4. `clean` 失败时 `run_cleanup.sh` **不会重启 Runner**（失败关闭），把 Runner 保持停机交由人工排查，避免带病开仓。

## 文件清单

| 文件 | 作用 |
|---|---|
| `esunny_cleanup.cpp` | C++ 源码（自带最小 `IBaseDataMgr` 桩，防 `m_bdMgr` 空指针解引用） |
| `build.sh` | 基线头文件隔离构建脚本（`git archive <ref> Includes Share FasterLibs` + `nm` 虚表预检） |
| `run_cleanup.sh` | 安全编排包装（停机门控、模式确认 `--yes`、日志留档 `/tmp/es_cleanup_runs/`、`CLEAN_OK` 校验后才可选重启） |

## 构建

```bash
cd scripts/deployment/esunny_cleanup

# 在 Runner 部署机上构建（能直接找到 libTraderEsunny.so / libWtShareHelper.so）:
./build.sh
# 指定构建产物输出目录 / 指定其他基线 commit（默认基线 26f7b758）:
RUNNER_DIST=/path/to/WtRunnerFutu ./build.sh 26f7b758 /tmp/es_clean_build

# 在开发机交叉预编译（rpath 写目标机路径，本机库用于链接与预检）:
# 先将目标机 libWtShareHelper.so 放到 /tmp/host_libs/，traders/libTraderEsunny.so 放到 /tmp/host_libs/traders/，
HOST_LIB_DIR=/tmp/host_libs ./build.sh 26f7b758 /tmp/prod_build_tool
```

构建脚本内置预检：对比头文件 `quoteInsertRfq` 引用与远端 `libTraderEsunny.so` 导出符号是否一致，
若不一致直接拒绝编译（防止 `ITraderApi` 虚表错位）。

## 使用示例（在 Runner 所在服务器上执行）

```bash
# A. 临时停机 → 只读查询柜台持仓与全部在场挂单（不改动任何订单，不重启）
./run_cleanup.sh --mode check --stop-runner

# B. 临时停机 → 撤光全账户残留挂单（含旧进程孤儿单）→ 查看结果（不重启）
./run_cleanup.sh --mode cancel --stop-runner --yes

# C. 临时停机 → 撤全账户挂单 + 把 MA701/MA705 平到与本地一致的 0 仓 → 校验 CLEAN_OK 后重启 Runner
./run_cleanup.sh --mode clean --stop-runner --restart --yes \
    --spec CZCE.MA701:3426:0 --spec CZCE.MA705:2988:0

# D. Runner 已经停了，只想清场并把 Runner 保持停机供人工复核（不加 --restart 即不重启）
./run_cleanup.sh --mode cancel --yes
```

规格格式：`--spec EXCH.CODE:参考价:目标净仓`（可多个，任意支持合约）。
- `EXCH.CODE`：如 `CZCE.MA701`、`INE.ec2701`（内部自动拆成裸合约号传给下单接口，**必须带交易所前缀**）。
- `参考价`：仅用于生成 `参考价 ∓ band`（默认 `band=40` ticks，可用 `--band` 覆盖）的激进限价保护；
  报单类型为 `FAK` 限价单，按对手最优价撮合成交，不保证成交在参考价，也不会因价格偏离挂单滞留。
- `目标净仓`：正数=净多手数，负数=净空手数，0=清仓。平仓严格按 `availPre`（平昨 `WOT_CLOSE`）与
  `availNew`（平今 `WOT_CLOSETODAY`）拆分，且不超过可用可平量。

## 部署到线上

仓库脚本通过上级目录 `sync_ops_scripts.sh` 统一同步（不会重启 Runner）：

```bash
# 1) 本地交叉/本地编译好二进制后（也可在远端用 build.sh 现场编译）：
SSHPASS='密码' ../sync_ops_scripts.sh --apply --with-binary ./build/esunny_cleanup
# 同步位置: <dist>/monitor/esunny_cleanup/{esunny_cleanup, esunny_cleanup.cpp, build.sh, run_cleanup.sh, README.md}
```

## C++ 接口陷阱备忘（改动源码前必读）

1. `WTSEntrustAction::createCancelAction` 是裸 `new` → 必须 `delete`；调 `->release()` 会走未初始化对象池锁导致 SIGSEGV。
2. `WTSEntrust::create` 是内存池分配 → 用 `->release()`。
3. 下单 `code` 用裸合约号（`"MA701"`），`setExchange("CZCE")`；传 `"CZCE.MA701"` 报 `ContractIndex not found`。
4. 平仓方向用 `WDT_LONG`（平多，网关转成 SELL）/ `WOT_CLOSE` 或 `WOT_CLOSETODAY`，与 `TraderAdapter` 一致。
5. 撤单 `WTSEntrustAction` 的 `OrderID` 与 `EntrustID` 直接用 `WTSOrderInfo` 返回值（网关已按 `Reference` 生成 `#` 格式 EntrustID）。
6. `flowdir`/`logpath` 固定用独立的 `/tmp/es_cleanup_flow/`、`/tmp/es_cleanup_logs/`，绝不与 Runner 的 `./EsunnyTDFlow` 混用。
