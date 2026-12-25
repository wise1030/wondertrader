#!/usr/bin/env python3
"""validate_mannual.py — 只读校验 UFT `mannual.yaml` 手工持仓导入文件 (绝不写/改/移动任何文件)。

源码依据 (`src/WtUftCore/UftStraContext.cpp::load_local_data`, :1088-1170):
  - 文件路径: `<outputs_dir>/<策略id>/mannual.yaml` (即 `generated/outputs/<sid>/mannual.yaml`)。
  - 顶层 YAML 必须含 `details` 列表 (`manual->get("details")`, :1103); 每项是 dict (`ayDetails->get(i)`)。
  - 每项真实字段键名 (:1137-1151, **是 `direct` 不是 `direction`!**):
      `exchg`    : `getCString("exchg")`      交易所代码 (如 SHFE, CZCE, INE, DCE), 非空字符串
      `code`     : `getCString("code")`       合约代码 (如 ao2701, MA701 —— 传给 `getContract(code, exchg)`,
                                              不含交易所前缀; 若写 `SHFE.ao2701` 会查不到合约被 skip!)
      `direct`   : `getUInt32("direct")`      方向 `0`=多仓, `1`=空仓 (`uint32_t`, 其它整数也会静默写入!)
      `volume`   : `getDouble("volume")`      持仓手数 (有限非负数字; 0 会写入一条 0 手记录且仍计 `_size`)
      `openprice`: `getDouble("openprice")`   开仓均价 (:1151, 缺失时 `getDouble` 静默回 0.0 → 均价/浮盈失真!)
  - 导入行为 (:1114-1170):
      1) 一旦进入导入, 先强制 truncate/新建 `position.membin` (:1118-1124) 再逐条写;
      2) 合约查不到 `cInfo == NULL` 只打 error 并 `continue` (:1140-1144), 但 `ds = _details[i]` 用循环下标 `i`
         而 `_size++` 只在成功时递增 (:1146,1155) —— 跳过项会造成槽位下标空洞/尾部记录错位风险;
      3) **不管前面解析/导入是否成功**, 最后都会打 `loading mannual file ... done, N details imported`
         并把 `mannual.yaml` 重命名为 `mannual.yaml.<YYYYMMDDHHMMSS>` (:1159,1168-1170) —— 假成功 + 吞文件!
      4) 本函数只在启动加载本地数据时执行一次 (`load_local_data`), 盘中丢文件进去不会被重载;
         而只要重启时文件仍在 (未成功改名), 每次启动都会无条件重建覆盖本地 `position.membin`。

用法:
  python3 validate_mannual.py /path/to/mannual.yaml
退出码: 0 = 全部校验通过 (仍请阅读运维警告); 1 = 校验失败 (或文件/YAML 无法解析);
        2 = 运行环境缺 PyYAML (无法可靠按 YAML 语义校验) 或用法错误。
"""
import argparse
import json
import math
import sys

try:
    import yaml
except ImportError:
    yaml = None

MAX_EXCHANGE_LEN = 16   # src/Includes/WTSMarcos.h:19
MAX_INSTRUMENT_LEN = 32  # src/Includes/WTSMarcos.h:18


def is_number(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def validate_data(data):
    """返回 (errors: list[str], warnings: list[str], summary: dict)。纯函数便于单测。"""
    errors = []
    warnings = []
    net_by_contract = {}
    detail_norm = []

    if not isinstance(data, dict):
        return ["top-level YAML must be a mapping/dict"], [], {}
    if "details" not in data:
        return ["missing required top-level key 'details' (framework: manual->get('details'))"], [], {}
    details = data["details"]
    if not isinstance(details, list):
        return ["'details' must be a list"], [], {}
    if len(details) == 0:
        errors.append("'details' must be non-empty (empty list would still truncate position.membin to 0 records and rename yaml)")
        return errors, warnings, {}

    for idx, item in enumerate(details):
        prefix = f"details[{idx}]"
        if not isinstance(item, dict):
            errors.append(f"{prefix}: must be a dict, got {type(item).__name__}")
            continue

        exchg = item.get("exchg")
        if not isinstance(exchg, str) or not exchg.strip():
            errors.append(f"{prefix}: 'exchg' must be a non-empty string")
            exchg_s = ""
        else:
            exchg_s = exchg.strip()
            if len(exchg_s.encode("utf-8")) >= MAX_EXCHANGE_LEN:
                warnings.append(f"{prefix}: exchg {exchg_s!r} length >= {MAX_EXCHANGE_LEN} bytes buffer limit")

        code = item.get("code")
        if not isinstance(code, str) or not code.strip():
            errors.append(f"{prefix}: 'code' must be a non-empty string")
            code_s = ""
        else:
            code_s = code.strip()
            if "." in code_s:
                warnings.append(
                    f"{prefix}: 'code' contains '.' ({code_s!r}); framework calls getContract(code, exchg) with separate keys — "
                    f"expected bare code like 'ao2701'/'MA701', not exchange-prefixed (would be skipped as not exist)"
                )
            if len(code_s.encode("utf-8")) >= MAX_INSTRUMENT_LEN:
                warnings.append(f"{prefix}: code {code_s!r} length >= {MAX_INSTRUMENT_LEN} bytes buffer limit")

        # 真实键名是 direct; 只写 direction 会被 getUInt32("direct") 静默当 0 (多仓)!
        if "direct" not in item:
            if "direction" in item:
                errors.append(f"{prefix}: found 'direction' instead of 'direct' — framework reads getUInt32('direct') and would silently treat missing direct as 0 (LONG)! Rename key to 'direct' (0=long, 1=short).")
            else:
                errors.append(f"{prefix}: missing required key 'direct' (0=long, 1=short)")
        else:
            dv = item["direct"]
            if isinstance(dv, bool) or not isinstance(dv, int) or dv not in (0, 1):
                errors.append(f"{prefix}: 'direct' must be integer 0 (long) or 1 (short), got {dv!r} ({type(dv).__name__})")

        if "volume" not in item:
            errors.append(f"{prefix}: missing required key 'volume'")
        else:
            vv = item["volume"]
            if not is_number(vv):
                errors.append(f"{prefix}: 'volume' must be a finite numeric value (no NaN/inf/string/bool), got {vv!r}")
            elif vv < 0:
                errors.append(f"{prefix}: 'volume' must be >= 0 (long/short already expressed by direct), got {vv!r}")
            elif vv == 0:
                warnings.append(f"{prefix}: volume is 0 — framework writes a 0-lot detail and still increments _size")

        if "openprice" in item:
            op = item["openprice"]
            if not is_number(op) or op < 0:
                errors.append(f"{prefix}: 'openprice' (if present) must be finite and >= 0, got {op!r}")
        else:
            warnings.append(f"{prefix}: 'openprice' omitted — framework getDouble('openprice') defaults to 0.0 (open cost / PnL basis distorted)")

        if exchg_s and code_s:
            key = f"{exchg_s}.{code_s}"
            agg = net_by_contract.setdefault(key, {"long": 0.0, "short": 0.0, "net": 0.0})
            vv = item.get("volume")
            dv = item.get("direct")
            if is_number(vv) and vv >= 0 and isinstance(dv, int) and dv in (0, 1):
                if dv == 0:
                    agg["long"] += vv
                else:
                    agg["short"] += vv
                agg["net"] = agg["long"] - agg["short"]
            detail_norm.append({"exchg": exchg_s, "code": code_s, "direct": item.get("direct"), "volume": item.get("volume")})

    summary = {
        "row_count": len(details),
        "net_by_contract": {k: net_by_contract[k] for k in sorted(net_by_contract)},
        "details": detail_norm,
    }
    return errors, warnings, summary


def print_warnings_block():
    print("=" * 72)
    print("运维警告 (必读 —— 本工具只读校验, 未触碰任何文件):")
    print("  1. [同日盘中不会重载 / 重启强制覆盖] mannual.yaml 只在策略启动 load_local_data 读取一次, "
          "盘中放入不会生效; 重启时只要文件存在就会先清空重建 position.membin 覆盖本地持仓, "
          "且无论成败都会被重命名为 mannual.yaml.<YYYYMMDDHHMMSS>。")
    print("  2. [先备份 position.membin] 导入会在校验/写条目之前直接 truncate/重建 position.membin "
          "(UftStraContext.cpp:1118-1124)。操作前务必在 Runner 完全停机确认后, 备份 "
          "generated/outputs/<sid>/position.membin (建议整目录备份) 与现有 mannual.yaml。")
    print("  3. [校验不过框架会假成功/吞文件] YAML 解析失败、details 缺失或部分合约 not exist 时, "
          "框架只打日志跳过/break, 最后照样打印 'loading mannual file ... done, N details imported' "
          "并把原 yaml 改名移走 (:1099-1105,1142-1159,1168-1170), 且未知合约 skip 会造成 _details[i] "
          "下标空洞与 _size 不一致。看到 'done' 或 yaml 消失不等于全部导入! 必须核对导入条数 N 与上方规范化行数一致。")
    print("=" * 72)


def main(argv=None):
    ap = argparse.ArgumentParser(description="只读校验 UFT mannual.yaml (键名 exchg/code/direct/volume/openprice)")
    ap.add_argument("path", help="mannual.yaml 文件路径 (只读打开, 绝不修改或改名)")
    ap.add_argument("--json", action="store_true", help="额外以 JSON 打印规范化摘要 (仍保留人类可读摘要与运维警告)")
    args = ap.parse_args(argv)

    if yaml is None:
        print("ERROR: PyYAML is required to validate YAML semantics reliably (install python3-yaml / pip install pyyaml).", file=sys.stderr)
        return 2

    try:
        with open(args.path, "r", encoding="utf-8") as f:
            text = f.read()
    except OSError as exc:
        print(f"ERROR: cannot read file {args.path}: {exc}", file=sys.stderr)
        return 1

    try:
        data = yaml.safe_load(text)
    except Exception as exc:  # noqa: BLE001
        print(f"ERROR: invalid YAML in {args.path}: {exc}", file=sys.stderr)
        print_warnings_block()
        return 1

    errors, warnings, summary = validate_data(data)
    if errors:
        print(f"VALIDATE FAILED: {args.path} ({len(errors)} error(s))")
        for e in errors:
            print(f"  [ERROR] {e}")
    else:
        print(f"VALIDATE OK: {args.path} 规范化行数={summary.get('row_count', 0)}")

    for w in warnings:
        print(f"  [WARN] {w}")

    if summary:
        print("各合约净仓预览 (基于导入后详情汇总, 非柜台实际持仓):")
        nbc = summary.get("net_by_contract", {})
        if not nbc:
            print("  (无可汇总合约)")
        for code, agg in nbc.items():
            print(f"  {code:<20} net={agg['net']:+.2f} (long={agg['long']:.2f}, short={agg['short']:.2f})")

    if args.json:
        print(json.dumps({"ok": not errors, "errors": errors, "warnings": warnings, "summary": summary}, ensure_ascii=False))

    print_warnings_block()
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
