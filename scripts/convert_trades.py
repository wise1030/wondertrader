#!/usr/bin/env python3
"""Convert UFT engine trade.membin (binary) to an offline reconcile CSV.

单写者边界 (消除与 C++ MonitorBridge 实时 append 的 lost-update 双写竞争):
  - C++ `MonitorBridge` 实时 append 的主文件是 `generated/outputs/<sid>/trades.csv`。
  - 本脚本默认全量重建**独立对照文件** `<同目录>/trades_membin_reconcile.csv` (临时文件 + os.replace 原子替换),
    **绝不默认覆盖 `trades.csv`**。
  - 仅显式传 `--in-place` (写同目录 `trades.csv`) 或显式给第 2 个位置参数 `<out.csv>` 才写指定目标;
    `--in-place` 覆盖实时文件仅限 Runner 停机离线使用。

CSV 列契约 (与 MonitorBridge.cpp:335,344-348 及 scripts/analyze_toxicity_markout.py:79-98 一致):
  `code,time,direct,action,price,qty,tag,fee,barno`
  - `direct` 列是持仓域方向: `LONG` (多) / `SHORT` (空)。
    源码依据 `src/WtUftCore/UftStraContext.cpp`:
      - 买平平空 → ts._direct = 1 (空仓位域), ts._offset = 1 (平), :215-216
      - 买开多   → ts._direct = 0,          ts._offset = 0 (开), :264-265
      - 卖平多   → ts._direct = 0 (多仓位域), ts._offset = 1 (平), :335-336
      - 卖开空   → ts._direct = 1,          ts._offset = 0 (开), :384-385
    故 `_direct` 在平/开两个分支统一为 `"LONG" if direct == 0 else "SHORT"` (**平仓不再取反!**),
    `offset` 只决定 `action` 列 OPEN/CLOSE。`analyze_toxicity_markout.py:98` 正是按
    `(LONG and OPEN) or (SHORT and CLOSE)` 还原真实买卖方向 (买平空=SHORT,CLOSE→+1, 卖平多=LONG,CLOSE→-1)。

  - `time` 列是 14 位字符串 `YYYYMMDDHHMMSS` (`analyze_toxicity_markout.py:92-94` 按 14 位解析):
    `_trading_time` 写入值在 `UftStraContext.cpp:143` 为 `now = TimeUtils::getLocalTimeNow()`,
    其定义 (`src/Share/TimeUtils.hpp:67-90`) 在 Linux 下是 **Unix epoch 毫秒** (`tv_sec*1000 + tv_nsec/1000000`),
    不是 HHMMSSmmm, 也不是 HHMM! 转换时按真实编码识别 (epoch ms / epoch s / HHMMSSmmm / HHMMSS / HHMM 兜底),
    毫秒截断到秒、HHMM 补 `00` 秒, 日期部分取 `_trading_date` (`_tradingday`, YYYYMMDD), 输出 14 位字符串。

记录布局 (`src/WtUftCore/UftDataDefs.h:10-24,73-88`, `#pragma pack(1)`):
  BlockHeader 24B: `_blk_flag[8]` ("&^%$#@!\0") | `_type` u32 | `_date` u32 | `_capacity` u32 | `_size` u32
  TradeStruct 最小 84B: `_exchg[16]` @0 | `_code[32]` @16 | `_direct` u32 @48 | `_offset` u32 @52
    | `_volume` double @56 | `_price` double @64 | `_trading_date` u32 @72 | `_trading_time` u64 @76
  stride 按 `(file_size - 24) // _capacity` 精确推算并校验 >= 84 (兼容尾部扩展字段)。
"""
import argparse
import glob
import os
import struct
import sys
from datetime import datetime, timezone, timedelta

try:
    import yaml
except ImportError:  # pragma: no cover - fallback path tested explicitly
    yaml = None

HEADER = struct.Struct("<8sIIII")
RECORD = struct.Struct("<16s32sIIddIQ")
MIN_RECORD_SIZE = RECORD.size  # 84

CST = timezone(timedelta(hours=8))
OFFSET_MAP = {0: "OPEN", 1: "CLOSE", 2: "CLOSE"}
DEFAULT_OUT_NAME = "trades_membin_reconcile.csv"


def format_trade_time(tdate, ttime):
    """按核实编码把 _trading_date(YYYYMMDD) + _trading_time 转成 14 位 YYYYMMDDHHMMSS。"""
    tdate_i = int(tdate)
    ttime_i = int(ttime)
    hh, mm, ss = 0, 0, 0
    epoch_dt = None

    if ttime_i >= 100_000_000_000:  # >= 1e11: Unix epoch 毫秒 (TimeUtils::getLocalTimeNow 实际编码)
        epoch_dt = datetime.fromtimestamp(ttime_i / 1000.0, tz=CST)
        hh, mm, ss = epoch_dt.hour, epoch_dt.minute, epoch_dt.second
    elif 946_684_800 <= ttime_i <= 4_102_444_800 and ttime_i >= 1_000_000_000:
        # [2000-01-01, 2100-01-01] 内且 >=1e9 的整数视为 Unix epoch 秒
        epoch_dt = datetime.fromtimestamp(ttime_i, tz=CST)
        hh, mm, ss = epoch_dt.hour, epoch_dt.minute, epoch_dt.second
    elif ttime_i >= 10_000_000:  # 8~9 位 HHMMSSmmm (最大 235959999 < 1e9)
        hh = ttime_i // 10_000_000
        mm = (ttime_i // 100_000) % 100
        ss = (ttime_i // 1_000) % 100
    elif ttime_i >= 10_000:  # 5~6 位 HHMMSS (如 145801)
        hh = ttime_i // 10_000
        mm = (ttime_i // 100) % 100
        ss = ttime_i % 100
    else:  # 0~4 位 HHMM (如 1458 或 958 补零), 补 00 秒, 绝不再 /100 丢分钟
        hh = ttime_i // 100
        mm = ttime_i % 100
        ss = 0

    if tdate_i > 0:
        date_s = f"{tdate_i:08d}"
    elif epoch_dt is not None:
        date_s = epoch_dt.strftime("%Y%m%d")
    else:
        date_s = "19700101"
    return f"{date_s}{hh:02d}{mm:02d}{ss:02d}"


def _parse_active_bool(v, default=True):
    if v is None:
        return default
    if isinstance(v, bool):
        return v
    if isinstance(v, (int, float)):
        return v != 0
    s = str(v).strip().strip("'\"{} ").lower()
    if s in ("false", "0", "no", "off", ""):
        return False
    if s in ("true", "1", "yes", "on"):
        return True
    return default


def parse_active_strategy_ids(config_path):
    """从 config.yaml 提取 strategies.uft 下 active: true 的策略 id 列表 (PyYAML 优先, 纯文本兜底)。"""
    with open(config_path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    if yaml is not None:
        data = yaml.safe_load(text)
        if isinstance(data, dict):
            uft_list = ((data.get("strategies") or {}).get("uft")) if isinstance(data.get("strategies"), dict) else None
            out = []
            if isinstance(uft_list, list):
                for item in uft_list:
                    if not isinstance(item, dict):
                        continue
                    if _parse_active_bool(item.get("active"), True) and item.get("id"):
                        out.append(str(item["id"]))
            return out

    # 无 PyYAML 的轻量缩进解析: 只跟踪 strategies: -> uft: -> 列表项的顶层 active / id 键
    lines = text.splitlines()
    in_strategies = False
    in_uft = False
    strat_indent = 0
    uft_indent = 0
    cur = None
    items = []
    for raw in lines:
        stripped = raw.split("#", 1)[0].rstrip()
        if not stripped.strip():
            continue
        indent = len(stripped) - len(stripped.lstrip(" "))
        content = stripped.strip()
        if not in_strategies:
            if content == "strategies:":
                in_strategies = True
                strat_indent = indent
            continue
        if indent <= strat_indent:
            break
        if not in_uft:
            if content == "uft:":
                in_uft = True
                uft_indent = indent
            continue
        if indent <= uft_indent:
            break
        if content.startswith("- ") or content == "-":
            if cur is not None:
                items.append(cur)
            cur = {"active": True, "id": None}
            rest = content[1:].strip()
            if rest.startswith("active:"):
                cur["active"] = rest.split(":", 1)[1].strip()
            elif rest.startswith("id:"):
                cur["id"] = rest.split(":", 1)[1].strip().strip("'\"")
            continue
        if cur is not None and ":" in content:
            k, v = content.split(":", 1)
            k, v = k.strip(), v.strip().strip("'\"")
            if k == "active" and "active_seen" not in cur:
                cur["active"] = v
                cur["active_seen"] = True
            elif k == "id" and cur["id"] is None:
                cur["id"] = v
    if cur is not None:
        items.append(cur)
    return [it["id"] for it in items if it["id"] and _parse_active_bool(it["active"], True)]


def parse_membin(path):
    trades = []
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < HEADER.size:
        raise ValueError(f"file too small ({len(data)}B): {path}")
    magic, typ, hdate, capacity, size = HEADER.unpack_from(data, 0)
    if magic.rstrip(b"\x00") not in (b"&^%$#@!", b"&^%$#@"):
        raise ValueError(f"bad block flag {magic!r}: {path}")
    if capacity == 0:
        return trades
    body_len = len(data) - HEADER.size
    if body_len % capacity != 0:
        raise ValueError(f"unexpected file size {len(data)} vs capacity {capacity}: {path}")
    stride = body_len // capacity
    if stride < MIN_RECORD_SIZE:
        raise ValueError(f"record stride {stride} < {MIN_RECORD_SIZE}: {path}")

    for i in range(min(size, capacity)):
        off = HEADER.size + i * stride
        raw = data[off:off + MIN_RECORD_SIZE]
        exchg, code, direct, offset, volume, price, tdate, ttime = RECORD.unpack(raw)
        if volume == 0.0:
            continue
        exchg_s = exchg.split(b"\x00")[0].decode(errors="replace")
        code_s = code.split(b"\x00")[0].decode(errors="replace")
        if not code_s:
            continue
        full_code = f"{exchg_s}.{code_s}" if exchg_s and "." not in code_s else code_s
        time_s = format_trade_time(tdate, ttime)
        # 持仓域方向: 开多/平多都写 LONG (direct==0), 开空/平空都写 SHORT (direct==1), 平仓不取反
        direct_s = "LONG" if direct == 0 else "SHORT"
        offset_s = OFFSET_MAP.get(offset, "CLOSE" if offset else "OPEN")
        trades.append((full_code, time_s, direct_s, offset_s, price, volume))
    return trades


def write_csv(trades, csv_path):
    """临时文件 + os.replace 原子重建目标 CSV (不原地 truncate)。"""
    abs_path = os.path.abspath(csv_path)
    os.makedirs(os.path.dirname(abs_path), exist_ok=True)
    tmp_path = abs_path + f".tmp.{os.getpid()}"
    try:
        with open(tmp_path, "w", encoding="utf-8") as f:
            f.write("code,time,direct,action,price,qty,tag,fee,barno\n")
            for code, t, direct, offset, price, qty in trades:
                f.write(f"{code},{t},{direct},{offset},{price:.10g},{qty:.10g},,0,0\n")
        os.replace(tmp_path, abs_path)
    finally:
        if os.path.exists(tmp_path):
            try:
                os.remove(tmp_path)
            except OSError:
                pass


def _resolve_dist_dir(args):
    script_dir = os.path.dirname(os.path.abspath(__file__))
    if args.dist:
        return os.path.abspath(args.dist)
    if args.config:
        return os.path.dirname(os.path.abspath(args.config))
    if os.path.isfile(os.path.join(script_dir, "config.yaml")):
        return script_dir
    if os.path.isfile(os.path.join(os.getcwd(), "config.yaml")):
        return os.getcwd()
    return script_dir


def _default_csv_for(membin_path, in_place, out_dir):
    mdir = os.path.dirname(os.path.abspath(membin_path))
    if in_place:
        return os.path.join(mdir, "trades.csv")
    return os.path.join(out_dir if out_dir else mdir, DEFAULT_OUT_NAME)


def main(argv=None):
    ap = argparse.ArgumentParser(description="trade.membin -> 独立对照 CSV (默认不碰实时 trades.csv)")
    ap.add_argument("paths", nargs="*", help="可选位置参数: <trade.membin> [out.csv] (兼容旧调用)")
    ap.add_argument("--config", default=None, help="config.yaml 路径 (默认 $DIST/config.yaml)")
    ap.add_argument("--dist", default=None, help="自包含 Runner 部署目录 (默认脚本所在目录)")
    ap.add_argument("--outputs-dir", default=None, help="generated/outputs 目录覆盖")
    ap.add_argument("--out-dir", default=None, help="对照 CSV 输出目录覆盖 (文件名仍为 trades_membin_reconcile.csv)")
    ap.add_argument("--in-place", action="store_true",
                    help="危险离线开关: 覆盖写 trades.csv (仅限 Runner 停机使用; 默认写 trades_membin_reconcile.csv)")
    args = ap.parse_args(argv)

    if len(args.paths) > 2:
        print("ERROR: too many positional args (expected [membin] [out.csv])", file=sys.stderr)
        return 2

    if args.paths:
        membin_path = os.path.abspath(args.paths[0])
        if not os.path.isfile(membin_path):
            print(f"ERROR: membin not found: {membin_path}", file=sys.stderr)
            return 1
        if len(args.paths) == 2:
            csv_path = args.paths[1]
        else:
            csv_path = _default_csv_for(membin_path, args.in_place, args.out_dir)
        targets = [(membin_path, csv_path)]
    else:
        dist_dir = _resolve_dist_dir(args)
        config_path = args.config or os.path.join(dist_dir, "config.yaml")
        outputs_dir = args.outputs_dir or os.path.join(dist_dir, "generated", "outputs")
        active_ids = []
        if os.path.isfile(config_path):
            try:
                active_ids = parse_active_strategy_ids(config_path)
            except Exception as exc:  # noqa: BLE001
                print(f"WARN: failed to parse active strategies from {config_path}: {exc}", file=sys.stderr)

        membins = []
        if active_ids:
            for sid in active_ids:
                mp = os.path.join(outputs_dir, sid, "trade.membin")
                if os.path.isfile(mp):
                    membins.append(mp)
                else:
                    print(f"INFO: active strategy {sid} has no trade.membin yet, skip ({mp})")
        else:
            # config 不可用或无活跃列表时兜底扫描 outputs 下全部含 trade.membin 的目录并显式打印
            membins = sorted(glob.glob(os.path.join(outputs_dir, "*", "trade.membin")))
            print(f"WARN: no active strategy list from config, scanning all trade.membin dirs under {outputs_dir}: "
                  + ", ".join(os.path.basename(os.path.dirname(m)) for m in membins))

        if not membins:
            print(f"ERROR: no trade.membin found to convert (outputs_dir={outputs_dir})", file=sys.stderr)
            return 1
        if len(args.paths) == 2 and len(membins) > 1:
            print("ERROR: explicit out.csv given for multiple membin files", file=sys.stderr)
            return 2
        targets = [(m, _default_csv_for(m, args.in_place, args.out_dir)) for m in membins]

    for membin_path, csv_path in targets:
        if os.path.basename(csv_path) == "trades.csv":
            print(f"WARNING: writing live trades.csv ({csv_path}) — only safe while Runner is STOPPED!",
                  file=sys.stderr)
        trades = parse_membin(membin_path)
        write_csv(trades, csv_path)
        print(f"Converted {len(trades)} trades from {membin_path} -> {csv_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
