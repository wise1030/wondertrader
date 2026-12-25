#!/usr/bin/env python3
"""Journal 对账: trade.membin (各策略簿记) vs Trader 日志成交回报 (CORE-10c + logcfg=info 联动).

关键事实与防误报设计 (均已核对源码):
  1. `Trade notified, instrument: ..., usertag: ..., trdqty: ..., trdprice: ...` 在
     `src/WtUftCore/TraderAdapter.cpp:2194-2196` 是 **LL_DEBUG** 级别, logger 类别为 `trader`, 实例名为
     通道 `_id` (如 `trader_esunny` / `trader_ctp` / `trader_simnow`, 不是固定 `trader_ctp`)。
  2. WTSLogger 路由 (`src/WTSTools/WTSLogger.cpp:399,437-454,262-272`):
     - `log_dyn_raw` 先过全局门 `m_logLevel` (= `root.level`, 非 debug/all 直接丢弃 debug);
     - 之后分别写 category logger (`Logs/Trader/<通道id>_*.log`, 受 `dyn_pattern.trader.level` 控制)
       与 root logger (`Logs/Runner_*.log`, 受 `root.level` 控制) —— 同一文件只取一处, 绝不把
       `Logs/Trader/` 与 `Logs/Runner_` 混读导致双计!
     - 因此对 `Logs/Trader/` 文件, debug 行可见需 `root=debug 且 trader=debug`; 对 `Logs/Runner_` 文件,
       debug 行可见需 `root=debug`。
  3. 跨网关 `LL_INFO` 单笔成交日志不存在: CTP `OnRtnTrade` 不打 LL_INFO 成交行, Esunny `OnRtnMatch` 虽为
     LL_INFO 但在去重前打印且无交易所前缀, 不能替代统一对账探针。故当 level 非 debug (或日志中无 debug 成交行
     且 level 非显式 debug) 时, **不判 MISMATCH**, 输出 `INFO_DEBUG_TRADE_LOG_DISABLED` 展示 journal 统计,
     退出码 0, 不发 MISMATCH 告警。
  4. 多策略共享同一交易通道: `usertag` 前缀只是 `wtp.<通道id>` (`TraderAdapter.cpp:99`), 不含策略 id;
     默认按活跃策略自动对账时, 用策略 `contracts[].code` ∪ 该策略 journal 合约集合过滤 `instrument`
     归属该策略。显式传 `<membin>` 路径时保持旧口径: 对传入日志的全部 `Trade notified` 成交对账。
  5. 笔数口径: 策略净持仓簿记可能把一笔同时含平+开的成交拆成 2 条记录 (`UftStraContext.cpp:207-270`),
     但两条记录手数之和等于该笔成交量; 故手数必须相等 (容差 1e-6), 笔数要求 journal rows >= log fills
     (可用 `--exact-rows` 强制笔数完全相等)。

用法:
  # 默认自动模式: 从 config.yaml 取全部 active:true 策略, 对各自 generated/outputs/<sid>/trade.membin 对账
  python3 reconcile_journals.py [--config /path/to/config.yaml] [--dist /path/to/DIST] [--td YYYYMMDD]

  # 向后兼容位置参数: <log1> [log2 ...] [trade.membin]  (显式 membin 时对该 membin 与日志全量成交对账)
  python3 reconcile_journals.py Runner_a.log Runner_b.log generated/outputs/<sid>/trade.membin
  # 也可位置传策略 id: python3 reconcile_journals.py futu_mm_ma_live

退出码: 0 = 全部 OK 或 INFO_DEBUG_TRADE_LOG_DISABLED; 2 = 存在真实 MISMATCH (并已尝试 POST /wd/alert);
        1 = 输入缺失/无法解析等运行错误 (日志文件找不到、membin 损坏等)。
"""

import argparse
import glob
import json
import os
import re
import struct
import sys
import urllib.request
from collections import defaultdict
from datetime import date, datetime, timedelta

try:
    import yaml
except ImportError:  # pragma: no cover
    yaml = None

HDR = struct.Struct("<8sIIII")  # 24B
REC = struct.Struct("<16s32sIIddIQ")  # 84B, pack(1)
MIN_REC_SIZE = REC.size

# 兼容 [trader_esunny]/[trader_ctp]/任意 [trader_*] 通道 id、debug/info 级别字段宽度与可选其它前缀标签
TRE = re.compile(
    r"\[(\d{4})\.(\d{2})\.(\d{2}) (\d{2}):(\d{2}):(\d{2})\s*-\s*[^\]]+\]\s*"
    r"(?:\[[^\]]*\]\s*)*"
    r"Trade notified,\s*instrument:\s*([^,]+?)\s*,\s*usertag:\s*(.*?),\s*"
    r"trdqty:\s*([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)\s*,\s*"
    r"trdprice:\s*([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?)"
)

NUM_FMT = lambda v: int(v) if abs(v - round(v)) < 1e-9 else round(v, 6)  # noqa: E731


def _truthy_active(v, default=True):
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


def _norm_code_variants(code):
    """生成合约匹配键: 完整 EXCH.CODE 与末段裸 CODE 都收录, 便于 3 段/2 段配置对齐日志 fullCode。"""
    s = str(code).strip()
    parts = s.split(".")
    out = {s}
    if len(parts) >= 2:
        exchg = parts[0]
        short = parts[-1]
        out.add(f"{exchg}.{short}")
        out.add(short)
    return out


def parse_active_strategies(config_path):
    """返回 [{'id': sid, 'codes': set(归一化匹配合约键)}], 仅 active: true (排除显式 active: false)。"""
    with open(config_path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    result = []
    if yaml is not None:
        data = yaml.safe_load(text)
        uft_list = []
        if isinstance(data, dict) and isinstance(data.get("strategies"), dict):
            raw_uft = data["strategies"].get("uft")
            if isinstance(raw_uft, list):
                uft_list = raw_uft
        for item in uft_list:
            if not isinstance(item, dict):
                continue
            if not _truthy_active(item.get("active"), True) or not item.get("id"):
                continue
            codes = set()
            params = item.get("params") if isinstance(item.get("params"), dict) else {}
            contracts = params.get("contracts") if isinstance(params.get("contracts"), list) else []
            for c in contracts:
                if isinstance(c, dict) and c.get("code"):
                    codes |= _norm_code_variants(c["code"])
                elif isinstance(c, str):
                    codes |= _norm_code_variants(c)
            result.append({"id": str(item["id"]), "codes": codes})
        return result

    # 无 PyYAML 轻量缩进解析 strategies: -> uft: -> 列表项顶层 active/id 及 params.contracts[].code
    lines = text.splitlines()
    in_s = in_u = False
    is_ind = u_ind = 0
    cur = None
    strategy_dash_indent = None
    contracts_indent = None
    items = []

    def flush():
        nonlocal cur
        if cur is not None:
            items.append(cur)
            cur = None

    def _kv(text_line):
        k, v = text_line.split(":", 1)
        return k.strip(), v.strip().strip("'\"")

    for raw in lines:
        stripped = raw.split("#", 1)[0].rstrip()
        if not stripped.strip():
            continue
        indent = len(stripped) - len(stripped.lstrip(" "))
        content = stripped.strip()
        if not in_s:
            if content == "strategies:":
                in_s = True
                is_ind = indent
            continue
        if indent <= is_ind:
            break
        if not in_u:
            if content == "uft:":
                in_u = True
                u_ind = indent
            continue
        if indent <= u_ind:
            flush()
            break

        if content.startswith("- ") or content == "-":
            if strategy_dash_indent is None:
                strategy_dash_indent = indent
            if indent <= strategy_dash_indent:
                # 新的策略列表项
                flush()
                strategy_dash_indent = indent
                contracts_indent = None
                cur = {"id": None, "active": True, "_active_set": False, "_codes": set(), "field_indent": indent + 2}
                rest = content[1:].strip()
                if ":" in rest:
                    k, v = _kv(rest)
                    if k == "active":
                        cur["active"] = v
                        cur["_active_set"] = True
                    elif k == "id":
                        cur["id"] = v
            elif cur is not None and contracts_indent is not None and indent > contracts_indent:
                # contracts 列表项 `- code: ...`
                rest = content[1:].strip()
                if rest.startswith("code:"):
                    _, cv = _kv(rest)
                    cur["_codes"] |= _norm_code_variants(cv)
            continue

        if cur is None or ":" not in content:
            continue

        # 退出 contracts 子块 (遇到缩进 <= contracts: 的普通键行)
        if contracts_indent is not None and indent <= contracts_indent:
            contracts_indent = None

        # 仅认策略列表项直属顶层字段 (indent == field_indent), 防止 params 内同名键污染策略 id/active
        k2, v2 = _kv(content)
        if indent == cur["field_indent"]:
            if k2 == "id" and cur["id"] is None:
                cur["id"] = v2
            elif k2 == "active" and not cur["_active_set"]:
                cur["active"] = v2
                cur["_active_set"] = True

        # params.contracts: 子块起始 (更深缩进) 或其中的 `code: ...`
        if k2 == "contracts" and content.endswith(":"):
            contracts_indent = indent
            continue
        if contracts_indent is not None and indent > contracts_indent and k2 == "code":
            cur["_codes"] |= _norm_code_variants(v2)

    flush()
    out = []
    for it in items:
        if it["id"] and _truthy_active(it["active"], True):
            out.append({"id": it["id"], "codes": it["_codes"]})
    return out


def read_logcfg_levels(logcfg_path):
    """返回 {'root': level_str_or_None, 'trader': level_str_or_None, 'loaded': bool}。"""
    out = {"root": None, "trader": None, "loaded": False}
    if not logcfg_path or not os.path.isfile(logcfg_path):
        return out
    try:
        with open(logcfg_path, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError:
        return out

    if yaml is not None:
        try:
            data = yaml.safe_load(text)
        except Exception:  # noqa: BLE001
            data = None
        if isinstance(data, dict):
            root_cfg = data.get("root") if isinstance(data.get("root"), dict) else {}
            dyn_cfg = data.get("dyn_pattern") if isinstance(data.get("dyn_pattern"), dict) else {}
            tr_cfg = dyn_cfg.get("trader") if isinstance(dyn_cfg.get("trader"), dict) else {}
            rv = root_cfg.get("level")
            tv = tr_cfg.get("level")
            out["root"] = str(rv).strip().lower() if rv is not None else None
            out["trader"] = str(tv).strip().lower() if tv is not None else None
            out["loaded"] = True
            return out

    # 文本兜底解析 (只取块直属 child 层级的 level, 忽略 sinks 列表里更深缩进的 level 键)
    section = None
    sub = None
    sec_indent = 0
    sub_ind = -1
    child_ind = None
    sub_child_ind = None
    for raw in text.splitlines():
        s = raw.split("#", 1)[0].rstrip()
        if not s.strip():
            continue
        ind = len(s) - len(s.lstrip(" "))
        c = s.strip()
        if ":" not in c:
            continue
        if section is None or ind <= sec_indent:
            if not c.endswith(":"):
                section = None
                continue
            section = c[:-1].strip()
            sec_indent = ind
            sub = None
            sub_ind = -1
            child_ind = None
            sub_child_ind = None
            continue
        if section == "dyn_pattern":
            if sub is not None and ind <= sub_ind:
                sub = None
                sub_child_ind = None
            if sub is None:
                if c.endswith(":") and ind > sec_indent:
                    sub = c[:-1].strip()
                    sub_ind = ind
                    sub_child_ind = None
                continue
            if sub == "trader" and ind > sub_ind:
                if sub_child_ind is None:
                    sub_child_ind = ind
                if ind == sub_child_ind:
                    k, v = c.split(":", 1)
                    if k.strip() == "level":
                        out["trader"] = v.strip().strip("'\"").lower()
                        out["loaded"] = True
        elif section == "root":
            if child_ind is None:
                child_ind = ind
            if ind == child_ind:
                k, v = c.split(":", 1)
                if k.strip() == "level":
                    out["root"] = v.strip().strip("'\"").lower()
                    out["loaded"] = True
    return out


def trading_day_of(y, mo, d, hh):
    """日志墙钟日期归属交易日: h>=20 夜盘归下一自然日, 若落到周末则顺延到周一 (修原 d+1 月末溢出 bug)。"""
    dt = date(y, mo, d)
    if hh >= 20:
        dt = dt + timedelta(days=1)
    while dt.weekday() >= 5:  # 5=Sat, 6=Sun -> 下周一
        dt = dt + timedelta(days=1)
    return dt.year * 10000 + dt.month * 100 + dt.day


def _is_trader_category_file(path):
    norm = path.replace("\\", "/")
    base = os.path.basename(norm)
    return "/Trader/" in norm or base.startswith("trader_")


def parse_log(paths):
    """解析日志列表 (调用方保证同一物理日志只传一次, 避免 Logs/Trader 与 Runner 双计)。

    返回:
      by_td_inst: {td: {instrument: [fills, vol]}}  (instrument 原样 fullCode 字符串)
      raw_debug_lines: int  ('Trade notified' 子串出现的总行数, 含正则不匹配的用于诊断)
      matched_lines: int
    """
    by_td_inst = defaultdict(lambda: defaultdict(lambda: [0, 0.0]))
    raw_debug_lines = 0
    matched_lines = 0
    for path in paths:
        try:
            f = open(path, "r", errors="replace")
        except OSError:
            continue
        with f:
            for line in f:
                if "Trade notified" in line:
                    raw_debug_lines += 1
                m = TRE.search(line)
                if not m:
                    continue
                matched_lines += 1
                y, mo, d, hh = int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))
                td = trading_day_of(y, mo, d, hh)
                inst = m.group(7).strip()
                qty = float(m.group(9))
                a = by_td_inst[td][inst]
                a[0] += 1
                a[1] += qty
    return by_td_inst, raw_debug_lines, matched_lines


def sum_log_for_td(by_td_inst, td, allowed_codes=None):
    """汇总目标 td 的日志笔数与手数; allowed_codes=None 表示不过滤 (显式 membin 兼容模式)。

    注意: 同一 td 下不同 instrument 若都匹配同一策略才计入, 不会跨日志文件重复 (parse_log 按行累加)。
    """
    inst_map = by_td_inst.get(td, {})
    fills = 0
    vol = 0.0
    for inst, (cnt, v) in inst_map.items():
        if allowed_codes is not None and inst not in allowed_codes:
            continue
        fills += cnt
        vol += v
    return fills, vol


def parse_membin(path):
    """解析 trade.membin -> {td: {'rows': int, 'vol': float, 'codes': set(full_code)}}。"""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < HDR.size:
        raise ValueError(f"membin too small ({len(data)}B): {path}")
    magic, typ, hdate, cap, size = HDR.unpack_from(data, 0)
    if magic.rstrip(b"\x00") not in (b"&^%$#@!", b"&^%$#@"):
        raise ValueError(f"bad block flag {magic!r}: {path}")
    by_td = defaultdict(lambda: {"rows": 0, "vol": 0.0, "codes": set()})
    if cap == 0:
        return dict(by_td)
    body = len(data) - HDR.size
    if body % cap != 0:
        raise ValueError(f"unexpected membin size {len(data)} vs capacity {cap}: {path}")
    stride = body // cap
    if stride < MIN_REC_SIZE:
        raise ValueError(f"record stride {stride} < {MIN_REC_SIZE}: {path}")

    for i in range(min(size, cap)):
        off = HDR.size + i * stride
        exchg, code, direct, offset, vol, price, tdate, ttime = REC.unpack_from(data, off)
        if vol == 0 or tdate == 0:
            continue
        exchg_s = exchg.split(b"\x00")[0].decode(errors="replace")
        code_s = code.split(b"\x00")[0].decode(errors="replace")
        if not code_s:
            continue
        full_code = f"{exchg_s}.{code_s}" if exchg_s and "." not in code_s else code_s
        rec = by_td[tdate]
        rec["rows"] += 1
        rec["vol"] += vol
        rec["codes"] |= _norm_code_variants(full_code)
    return dict(by_td)


def _dates_near_td(td, days_before=7):
    dt = datetime.strptime(str(td), "%Y%m%d").date()
    out = []
    for k in range(0, days_before + 1):
        out.append((dt - timedelta(days=k)).strftime("%Y-%m-%d"))
    return out


def discover_log_files(dist, td, prefer_trader_debug):
    """默认自动发现日志文件: debug 可见优先 Logs/Trader/trader_*.log (全通道一份), 否则 Logs/Runner_*.log。

    绝不同时返回 Trader 与 Runner 两套日志 (同一笔成交会被 WTSLogger 写两处导致双计)。
    返回 (paths, kind): kind 为 'trader_dir' 或 'runner'。
    """
    logdir = os.path.join(dist, "Logs")
    trader_dir = os.path.join(logdir, "Trader")
    date_strs = _dates_near_td(td)

    if prefer_trader_debug and os.path.isdir(trader_dir):
        all_t = sorted(glob.glob(os.path.join(trader_dir, "*.log")))
        dated_t = [p for p in all_t if any(ds in os.path.basename(p) for ds in date_strs)]
        chosen = dated_t if dated_t else all_t
        if chosen:
            return sorted(chosen), "trader_dir"

    all_r = sorted(glob.glob(os.path.join(logdir, "Runner_*.log")), reverse=True)
    dated_r = [p for p in all_r if any(ds in os.path.basename(p) for ds in date_strs)]
    chosen_r = dated_r if dated_r else all_r[:3]
    if chosen_r:
        return sorted(chosen_r), "runner"
    return [], "runner"


def resolve_debug_probe(levels, log_paths, kind, matched_lines_for_td):
    """判定 debug 成交探针是否可用。

    返回 (probe_usable: bool, reason: str):
      - logcfg 明确非 debug 导致对应日志源不产出 debug 行 -> False (INFO_DEBUG_TRADE_LOG_DISABLED);
      - logcfg 显示 debug 开启 -> True;
      - logcfg 缺失/未知但日志里确实找到目标 td 的 Trade notified 行 -> True (实测可见);
      - logcfg 缺失且没找到 -> False。
    """
    root_lv = levels.get("root")
    tr_lv = levels.get("trader")
    root_debug = root_lv in ("debug", "all")
    trader_debug = tr_lv in ("debug", "all")

    if levels.get("loaded"):
        if kind == "trader_dir":
            ok = root_debug and trader_debug
            desc = f"logcfg root.level={root_lv!r}, dyn_pattern.trader.level={tr_lv!r} (Logs/Trader 可见 debug 需两者均 debug)"
        else:
            # 显式混合路径时逐一核对 (Runner 看 root, Trader 看 root+trader)
            ok = True
            for p in log_paths:
                if _is_trader_category_file(p):
                    ok = ok and root_debug and trader_debug
                else:
                    ok = ok and root_debug
            desc = f"logcfg root.level={root_lv!r}, dyn_pattern.trader.level={tr_lv!r} (按各日志文件所属 logger 判定 debug 可见性)"
        if not ok:
            return False, desc
        return True, desc

    # logcfg 未读取到 level
    if matched_lines_for_td > 0:
        return True, "logcfg level unknown but Trade notified lines found in target logs (empirically debug-visible)"
    return False, f"logcfg level unknown ({levels.get('path')}) and no Trade notified debug lines found"


def post_alert(alert_url, message, timeout=3.0):
    """POST 告警到 FutuConsole /wd/alert; 网络失败只打 stderr, 绝不吞掉或改变对账退出码。"""
    if not alert_url:
        return False
    body = {
        "message": message[:500],
        "source": "reconcile_journals",
        "project": "futu",
    }
    req = urllib.request.Request(
        alert_url,
        data=json.dumps(body).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            resp.read()
        return True
    except Exception as exc:  # noqa: BLE001
        print(f"WARN: reconcile alert POST failed ({alert_url}): {exc}", file=sys.stderr)
        return False


def _append_reconcile_log(path, lines):
    if not path:
        return
    try:
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        with open(path, "a", encoding="utf-8") as f:
            for ln in lines:
                f.write(ln + "\n")
    except OSError as exc:
        print(f"WARN: cannot append reconcile.log at {path}: {exc}", file=sys.stderr)


def _infer_dist(config_path, dist_arg):
    if dist_arg:
        return os.path.abspath(dist_arg)
    script_dir = os.path.dirname(os.path.abspath(__file__))
    if config_path:
        return os.path.dirname(os.path.abspath(config_path))
    cwd = os.getcwd()
    if os.path.isfile(os.path.join(cwd, "config.yaml")):
        return cwd
    if os.path.isfile(os.path.join(script_dir, "config.yaml")):
        return script_dir
    # 线上部署在 dist/monitor/reconcile_journals.py, Runner 在兄弟目录 dist/WtRunnerFutu
    sibling_runner = os.path.normpath(os.path.join(script_dir, "..", "WtRunnerFutu"))
    if os.path.isfile(os.path.join(sibling_runner, "config.yaml")):
        return sibling_runner
    return cwd


def main(argv=None):
    ap = argparse.ArgumentParser(description="trade.membin vs 日志成交回报对账 (logcfg 非 debug 自动豁免不误报)")
    ap.add_argument("paths", nargs="*",
                    help="向后兼容: <log1> [log2 ...] [trade.membin], 或策略 id; 缺省自动从 config 活跃策略+Logs 发现")
    ap.add_argument("--config", default=None, help="config.yaml 路径 (默认 $DIST/config.yaml 或 $PWD/config.yaml)")
    ap.add_argument("--dist", default=None, help="自包含 Runner 部署目录 (默认由 config/脚本目录推断)")
    ap.add_argument("--logcfg", default=None, help="logcfg.yaml 路径 (默认 <dist>/logcfg.yaml)")
    ap.add_argument("--outputs-dir", default=None, help="generated/outputs 目录 (默认 <dist>/generated/outputs)")
    ap.add_argument("--strategy", action="append", default=[], help="只对该策略 id (可多次) 对账, 默认全部活跃策略")
    ap.add_argument("--td", type=int, default=None, help="指定交易日 YYYYMMDD (默认各策略 membin 中最大 _trading_date)")
    ap.add_argument("--exact-rows", action="store_true", help="严格模式: 笔数也必须完全相等 (默认允许 split 使 rows>=fills)")
    ap.add_argument("--alert-url", default=os.environ.get("WT_RECONCILE_ALERT_URL", "http://127.0.0.1:8080/wd/alert"),
                    help="MISMATCH 告警 POST 地址; 传空字符串 '' 关闭 POST")
    ap.add_argument("--alert-timeout", type=float, default=3.0, help="告警 POST 超时秒数 (默认 3s)")
    ap.add_argument("--reconcile-log", default=None, help="对账日志文件路径 (默认 <dist>/Logs/reconcile.log)")
    ap.add_argument("--no-reconcile-log", action="store_true", help="不写 reconcile.log (仍输出 stdout)")
    args = ap.parse_args(argv)

    pos_membins = []
    pos_logs = []
    pos_sids = []
    for p in args.paths:
        if p.endswith(".membin"):
            pos_membins.append(p)
        elif p.endswith(".log") or os.path.isfile(p):
            pos_logs.append(p)
        else:
            pos_sids.append(p)
    strategy_filters = list(args.strategy) + pos_sids

    dist = _infer_dist(args.config, args.dist)
    config_path = args.config or os.path.join(dist, "config.yaml")
    logcfg_path = args.logcfg or os.path.join(dist, "logcfg.yaml")
    outputs_dir = args.outputs_dir or os.path.join(dist, "generated", "outputs")
    levels = read_logcfg_levels(logcfg_path)
    levels["path"] = logcfg_path

    # 组装待对账目标列表: [{sid, membin_path, codes(set or None), filter_logs(bool)}]
    targets = []
    if pos_membins:
        # 显式 membin 路径覆盖: 向后兼容旧口径, 对该 membin 与传入日志全部成交对账
        for mp in pos_membins:
            mp_abs = os.path.abspath(mp)
            if not os.path.isfile(mp_abs):
                print(f"RECONCILE ERROR membin not found: {mp_abs}")
                return 1
            label = os.path.basename(os.path.dirname(mp_abs)) if os.path.basename(mp_abs) == "trade.membin" else os.path.basename(mp_abs)
            targets.append({"sid": label, "membin_path": mp_abs, "codes": None, "filter_logs": False})
    else:
        if not os.path.isfile(config_path):
            print(f"RECONCILE ERROR config.yaml not found: {config_path} (pass --config or explicit .membin)")
            return 1
        try:
            active = parse_active_strategies(config_path)
        except Exception as exc:  # noqa: BLE001
            print(f"RECONCILE ERROR failed to parse config {config_path}: {exc}")
            return 1
        if strategy_filters:
            flt = set(strategy_filters)
            # 支持完整 id 精确匹配或短品种标签 (如 MA -> futu_mm_ma_live 子串匹配)
            def _match_sid(sid):
                if sid in flt:
                    return True
                low = sid.lower()
                return any(f.lower() in low for f in flt)
            active = [s for s in active if _match_sid(s["id"])]
        if not active:
            print(f"RECONCILE ERROR no matching active:true strategies in {config_path} (filters={strategy_filters})")
            return 1
        for s in active:
            mp = os.path.join(outputs_dir, s["id"], "trade.membin")
            if not os.path.isfile(mp):
                print(f"RECONCILE ERROR journal missing for active strategy {s['id']}: {mp}")
                return 1
            targets.append({"sid": s["id"], "membin_path": mp, "codes": s["codes"], "filter_logs": True})

    # 解析各 membin, 确定目标 td (显式 --td 优先, 否则该目标 membin 最大交易日; 若多目标 td 不同则逐目标取其 max)
    journal_cache = {}
    max_td_all = 0
    for t in targets:
        try:
            j = parse_membin(t["membin_path"])
        except Exception as exc:  # noqa: BLE001
            print(f"RECONCILE ERROR parse membin failed ({t['membin_path']}): {exc}")
            return 1
        journal_cache[t["sid"]] = j
        if j:
            max_td_all = max(max_td_all, max(j.keys()))
    if max_td_all == 0 and not args.td:
        print("RECONCILE ERROR no nonzero journal records in target membin files")
        return 1

    # 确定日志文件列表
    if pos_logs:
        log_paths = pos_logs
        for lp in log_paths:
            if not os.path.isfile(lp):
                print(f"RECONCILE ERROR log file not found: {lp}")
                return 1
        kind = "explicit"
    else:
        # 自动发现: 先按 debug 预期选源 (root+trader 都 debug 时优先 Trader 目录, 否则 Runner 日志)
        r_ok = levels.get("root") in ("debug", "all")
        t_ok = levels.get("trader") in ("debug", "all")
        probe_td = args.td or max_td_all
        log_paths, kind = discover_log_files(dist, probe_td, prefer_trader_debug=(r_ok and t_ok))
        if not log_paths:
            print(f"RECONCILE ERROR no log files found under {dist}/Logs (pass log paths explicitly)")
            return 1

    by_td_inst, raw_debug_lines, matched_lines = parse_log(log_paths)
    probe_td_for_check = args.td or max_td_all
    all_fills_at_td, all_vol_at_td = sum_log_for_td(by_td_inst, probe_td_for_check, None)
    probe_usable, probe_reason = resolve_debug_probe(levels, log_paths, kind, matched_lines_for_td=all_fills_at_td)

    out_lines = []
    overall_status = "OK"
    any_mismatch = False

    # 汇总 debug 探针状态行 (清晰说明为何豁免, 写入 reconcile.log)
    out_lines.append(
        f"RECONCILE_PROBE logs={len(log_paths)} kind={kind} raw_trade_notified_lines={raw_debug_lines} "
        f"regex_matched_lines={matched_lines} td={probe_td_for_check} log_fills_at_td={all_fills_at_td} "
        f"log_vol_at_td={NUM_FMT(all_vol_at_td)} debug_probe_usable={int(probe_usable)} :: {probe_reason}"
    )

    for t in targets:
        sid = t["sid"]
        j = journal_cache[sid]
        td = args.td or (max(j.keys()) if j else probe_td_for_check)
        jrec = j.get(td, {"rows": 0, "vol": 0.0, "codes": set()})
        j_rows, j_vol = jrec["rows"], jrec["vol"]

        if t["filter_logs"] and not t["codes"]:
            # 配置未列出 contracts 时退回该 td journal 出现的合约集合做过滤, 避免把别的策略成交算进来
            allowed_codes = set(jrec["codes"]) if jrec["codes"] else set()
        elif t["filter_logs"]:
            allowed_codes = set(t["codes"]) | set(jrec["codes"])
        else:
            allowed_codes = None  # 显式 membin 兼容模式: 全量日志

        l_fills, l_vol = sum_log_for_td(by_td_inst, td, allowed_codes)

        if not probe_usable:
            status = "INFO_DEBUG_TRADE_LOG_DISABLED"
            note = (f"trade notified debug probe unavailable ({probe_reason}); "
                    f"skip MISMATCH judgement (journal only, exit 0); raw_debug_lines_in_files={raw_debug_lines}")
        else:
            notes = []
            if j_rows < l_fills or (args.exact_rows and j_rows != l_fills):
                status = "MISMATCH"
                notes.append(f"journal rows {j_rows} vs log fills {l_fills} (row count mismatch)")
            else:
                status = "OK"
            vol_tol = 1e-6
            if abs(j_vol - l_vol) > vol_tol:
                status = "MISMATCH"
                notes.append(f"volume mismatch journal {NUM_FMT(j_vol)} vs log {NUM_FMT(l_vol)}")
            note = "; ".join(notes) if notes else (
                f"journal rows {j_rows} >= log fills {l_fills} (split-aware), volume exact ({NUM_FMT(j_vol)} == {NUM_FMT(l_vol)})"
            )

        line = (f"RECONCILE sid={sid} td={td} status={status} "
                f"journal(rows={j_rows},vol={NUM_FMT(j_vol)}) log(fills={l_fills},vol={NUM_FMT(l_vol)}) "
                f"membin={t['membin_path']} :: {note}")
        out_lines.append(line)

        if status == "MISMATCH":
            any_mismatch = True
            overall_status = "MISMATCH"
            alert_msg = (f"WD-RECONCILE-MISMATCH sid={sid} td={td} journal(rows={j_rows},vol={NUM_FMT(j_vol)}) "
                         f"log(fills={l_fills},vol={NUM_FMT(l_vol)}) :: {note}")
            # POST 告警失败不影响非零退出码; --alert-url '' 关闭
            post_alert(args.alert_url, alert_msg, timeout=args.alert_timeout)
        elif status == "INFO_DEBUG_TRADE_LOG_DISABLED" and overall_status != "MISMATCH":
            overall_status = "INFO_DEBUG_TRADE_LOG_DISABLED"

    # 汇总打印与落盘 reconcile.log
    out_lines.append(f"RECONCILE_SUMMARY status={overall_status} strategies={len(targets)}")
    for ln in out_lines:
        print(ln)

    if args.no_reconcile_log:
        rlog = None
    else:
        rlog = args.reconcile_log or os.path.join(dist, "Logs", "reconcile.log")
    _append_reconcile_log(rlog, out_lines)

    if any_mismatch:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
