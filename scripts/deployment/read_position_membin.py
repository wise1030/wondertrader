#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
read_position_membin.py — 只读解析 WtUftCore 本地持仓落盘文件 position.membin

用途:
  在重启/清场前后核对"策略本地账本持仓"与"柜台持仓"是否一致（尤其 P0 账实漂移告警未启用期间）。
  只读打开文件（不 map 写、不加业务锁、不触碰交易会话），可与运行中进程并存；清场编排中请在
  Runner 停止后读取作为权威终值。

磁盘布局 (src/WtUftCore/UftDataDefs.h, #pragma pack(1)):
  BlockHeader (24B): _blk_flag[8] | _type(u32) | _date(u32) | _capacity(u32) | _size(u32)
  DetailStruct (104B, stride 由文件长度与 _capacity 精确推算并校验):
    _exchg[16] @0 | _code[32] @16 | _direct(u32, 0=多 1=空) @48 | _volume(f64) @52
    | _open_price(f64) @60 | _open_time(u64) @68 | _open_tdate(u32) @76 ...

用法:
  python3 read_position_membin.py                         # 默认扫描生产 outputs 目录下全部策略
  python3 read_position_membin.py <outputs_dir> [dir2...] # 指定 generated/outputs 或策略目录
  python3 read_position_membin.py --json [路径...]         # JSON 输出便于脚本对账
"""
import argparse
import glob
import json
import os
import struct
import sys

HDR_SIZE = 24
MIN_REC_SIZE = 104
DEFAULT_OUTPUTS = "/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu/generated/outputs"


def parse_membin(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < HDR_SIZE:
        raise ValueError(f"file too small ({len(data)}B): {path}")
    magic = data[:8]
    date = struct.unpack_from("<I", data, 12)[0]
    cap = struct.unpack_from("<I", data, 16)[0]
    size = struct.unpack_from("<I", data, 20)[0]
    if magic.rstrip(b"\0") != b"&^%$#@!":
        raise ValueError(f"bad block flag {magic!r}: {path}")
    if cap == 0:
        return {"date": date, "capacity": 0, "size": 0, "positions": {}}
    if (len(data) - HDR_SIZE) % cap != 0:
        raise ValueError(f"unexpected file size {len(data)} vs capacity {cap}: {path}")
    stride = (len(data) - HDR_SIZE) // cap
    if stride < MIN_REC_SIZE:
        raise ValueError(f"record stride {stride} < {MIN_REC_SIZE}: {path}")

    agg = {}  # code -> {long, short, long_cost, short_cost}
    for i in range(min(size, cap)):
        off = HDR_SIZE + i * stride
        rec = data[off:off + stride]
        exchg = rec[0:16].split(b"\0")[0].decode(errors="ignore")
        code = rec[16:48].split(b"\0")[0].decode(errors="ignore")
        direct = struct.unpack_from("<I", rec, 48)[0]
        vol = struct.unpack_from("<d", rec, 52)[0]
        op = struct.unpack_from("<d", rec, 60)[0]
        if not code or abs(vol) < 1e-9:
            continue
        full = f"{exchg}.{code}" if exchg and "." not in code else code
        ent = agg.setdefault(full, {"long": 0.0, "short": 0.0, "_lc": 0.0, "_sc": 0.0})
        if direct == 0:
            ent["long"] += vol
            ent["_lc"] += vol * op
        else:
            ent["short"] += vol
            ent["_sc"] += vol * op

    out = {}
    for code, e in sorted(agg.items()):
        lp = e["_lc"] / e["long"] if e["long"] > 0 else 0.0
        sp = e["_sc"] / e["short"] if e["short"] > 0 else 0.0
        out[code] = {
            "long": e["long"],
            "short": e["short"],
            "net": e["long"] - e["short"],
            "avg_open_long": round(lp, 4),
            "avg_open_short": round(sp, 4),
        }
    return {"date": date, "capacity": cap, "size": size, "positions": out}


def main():
    ap = argparse.ArgumentParser(description="只读查看 position.membin 本地持仓")
    ap.add_argument("paths", nargs="*", help=f"generated/outputs 目录、策略目录或 position.membin 文件（默认 {DEFAULT_OUTPUTS}）")
    ap.add_argument("--json", action="store_true", help="JSON 输出")
    args = ap.parse_args()

    raw_paths = args.paths or [DEFAULT_OUTPUTS]
    files = []
    for p in raw_paths:
        if os.path.isfile(p):
            files.append(p)
        elif os.path.isdir(p):
            direct = os.path.join(p, "position.membin")
            if os.path.isfile(direct):
                files.append(direct)
            else:
                files.extend(sorted(glob.glob(os.path.join(p, "*", "position.membin"))))
        else:
            print(f"WARN: path not found: {p}", file=sys.stderr)
    files = sorted(set(files))

    result = {}
    for f in files:
        st = os.path.basename(os.path.dirname(f)) if os.path.basename(f) == "position.membin" else os.path.basename(f)
        try:
            r = parse_membin(f)
        except Exception as e:  # noqa: BLE001
            print(f"ERROR parsing {f}: {e}", file=sys.stderr)
            sys.exit(2)
        r["file"] = f
        result[st] = r

    if args.json:
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return

    if not files:
        print(f"No position.membin found under: {raw_paths}")
        return
    for st, r in result.items():
        print(f"== {st} (trading_date={r['date']}, records={r['size']}, file={r['file']}) ==")
        if not r["positions"]:
            print("  (all flat / 0 positions)")
        for code, p in r["positions"].items():
            print(f"  {code:<16} net={p['net']:+.1f}  (long={p['long']:.0f}@{p['avg_open_long']:.2f}, "
                  f"short={p['short']:.0f}@{p['avg_open_short']:.2f})")


if __name__ == "__main__":
    main()
