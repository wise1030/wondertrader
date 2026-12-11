# T9.4 生产配置清理清单（发布窗口执行 spec）

- **依据**：修复后 ConfigValidator 对生产参数 fixture 的输出（`validator_after_t13_t14.txt`，errors=0/warnings=8）
- **执行方式**：发布窗口在服务器上对生产 `config.yaml` 应用以下变更，应用后跑 `run_config_validator` 断言 warnings=0

## 1. 删除 dead key（D5，8 条告警的来源）

### 1.1 `pricer.quoting` 段（3 个键）
```yaml
pricer:
  quoting:
    numLevels: ...     # 删除 — schema 无此键，loader 从不读取（2026-12-11 validator 实证）
    baseSpread: ...    # 删除 — 同上
    baseQty: ...       # 删除 — 同上
    sticky_base: ...   # 保留 — 真实消费键
    improve_retreat_ratio: ...  # 保留 — 真实消费键
```

### 1.2 `scanners[]` 上非 GarchScanner 的 GARCH 私有键（5 个键）
```yaml
scanners:
- type: StrikeSpreadScanner
  enable: true
  ...
  garch_omega: 1e-10            # 删除 — 仅 GarchScanner 读取，StrikeSpreadScanner 上是死键
  garch_alpha: 0.08             # 删除
  garch_beta: 0.9               # 删除
  warmup_returns: 50            # 删除
  annualization_factor: 60480.0 # 删除
```
（若未来启用 GarchScanner，其专属 schema 已由 `scannerGarch()` 校验。）

### 1.3 `blackCalc` 幻影利率/股息键（第 19 章定稿 #3 附带 D5 清理）
```yaml
pricer:
  blackCalc:
    risk_free: ...   # 删除 — 幻影键（quantbox 亦无此键）；实际用根级 riskFreeRate / riskFreeRateCurve
    dividend: ...    # 删除 — 幻影键；期货期权远期由平价合成，股息已隐含在 synFwd 中，单独扣减会重复计息
    volCurve: ...    # 保留
```

### 1.4 `leave_outer_orders`（第 19 章定稿 #3：quantbox 源项目即未实现的 autogen 死键）
```yaml
orderManager:
  option:
    leave_outer_orders: ...   # 删除 — 零运行期消费者（OQM 为单合约实例，改价处理不受其控制）
```
（生产 fixture 未配置该键；如完整 config.yaml 有则删除。）

## 2. 保留确认（勿误删）

- `riskLimits.pnlMarkGuardEnable/pnlMarkGuardMaxDev` — T1.4 已补 schema，真实消费键
- `ui.*` 8 键 — T1.4 已补 schema，UiBridge 真实消费
- `pricer.batch_validate.*` — T1.4 已补 schema（默认 disabled）
- `orderManager.*.hard_flat_after_n_new_orders` — T1.4 已补 schema
- 根级 `riskFreeRate` / `riskFreeRateCurve` — **无风险利率的唯一权威入口**（替代幻影键 `blackCalc.risk_free`，见第 19 章定稿 #3）

## 3. 可选清理（当前生产 fixture 未包含，发布前 grep 确认）

- `orderManager.*.order_delay_ms` — loader 读后归零的死键（T1.5 出 schema）；若存在则删除
- `pricer.trade_shock_ticks` — 热参专用键（T1.6 出 config schema）；config 中出现即为误放（热参走 SETPARAM/hot_params.json）
- `scanners[].params` — 通用 params 子树撤回（第 19 章定稿 #4）；生产使用率为 0，若存在则删除
- `orderManager.riskFilters.future.max_open_per_expiry_day` — option-only 键（定稿 #2）；若存在则移至 option 或删除
- `orderManager.future.right_flag` — option-only 键（定稿 #3）；若存在则删除
- `orderManager.future.hard_flat_after_n_fills` — **保留合法**（定稿 #3，默认 0=关闭），勿删

## 4. 验证步骤

```bash
# 1) 备份
cp config.yaml config.yaml.bak_$(date +%Y%m%d_%H%M)
# 2) 应用上述删除
# 3) 重复键检查
python3 scripts/check_yaml_dupkeys.py config.yaml
# 4) 校验（需 libWtOptionCore.so 与 run_config_validator 同目录）
LD_LIBRARY_PATH=. ./run_config_validator config.yaml
# 期望: [CONFIG-VALIDATION] errors=0 warnings=0 unknown=0 deprecated=0
# 5) strict 预演（可选）: params 根级加 config_strict: true 后重启，
#    ERROR>0 会拒启——预演通过后再移除该键或保留（见 T1.1）
```

## 5. 发布窗口纪律（清单第 15/16 章）

- futures QuoteMode 保持 off；`max_cancels_allowed` 语义验收（T3.1/T3.2）在 QuoteMode on 之后单独观察
- gamma/predictor/Scanner 新参数保持默认关
- 重启使用 `dist/monitor/wt_restart_option.sh`（先跑 dupkeys 校验）
- 回滚：保留旧 `.so` 与旧 config，回滚命令按 T9.8 脚本化
