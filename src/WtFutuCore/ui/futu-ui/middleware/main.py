"""FutuConsole FastAPI 中间件：只读行情聚合 + 受控热参命令通道（双口令隔离）。

上游：每个策略进程内的 FutuUiBridge（仅 127.0.0.1 回环 TCP JSON Lines）。FutuConsole 独立运行，不依赖 MonSvr 进程；本地巡检告警 /wd/alert 由本中间件直接接管。
架构纪律：
- 行情/持仓监控面：保持只读聚合，通过原 WS/GET 通道推送；监控长连接从不发送 admin_auth，
  确保任何写口令配置错误都不会干扰行情监控推流。
- 多品种自动发现（WTFUTU_AUTO_DISCOVER 默认 1）：定期读取主 config.yaml 中 active=true 且 ui.enabled=true 的
  uft 策略，按 ui.port 自动并入桥列表；新增品种无需改环境变量或重启中间件，下线（active:false / 关闭 ui）自动断开清理。
  每个策略使用自己的 ui.token 连接桥；标签优先级 ui.label > anchorCode 品种字母 > 策略 id 品种段。
- 彻底退役 yaml 热参展示：不再读取或向页面推送 hotparams_*.yaml / 静态对照 yaml 缓存（参数包导出 yaml 除外）。
- 热参写通道（独立 writer_client 长连接，非浏览器直连桥）：
    ① HTTP 边界双口令：浏览器必须持有查看 cookie `wtfutu_ui`（由 _token_guard 强制），
       且在请求头 `X-WT-Control-Token` 携带写口令（本中间件用 secrets.compare_digest 逐请求校验
       环境变量 `WTFUTU_CONTROL_TOKEN`）；`WTFUTU_CONTROL_TOKEN` 未配置时写接口一律 503 fail-closed。
    ② TCP 桥边界双口令：writer_client 连接先过 bridge `token`（auth），再过 `admin_auth(controlToken)`；
       只有桥收到策略执行器刷完组件并回读校验后的 `param_ack`（cmd_seq 关联）才返回 ok。
- 运行期 yaml 文件不再热更：yaml 仅作首次迁移种子/参数包导入导出载体；本中间件对 yaml 保持只读。
- 非回环监听无查看口令拒绝启动（fail-closed）；静态页/app.js 返回 Cache-Control: no-cache。
"""
import asyncio
import json
import logging
import math
import os
import re
import secrets
import time
import threading
from collections import deque
from contextlib import asynccontextmanager

import yaml
from fastapi import FastAPI, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse, PlainTextResponse, RedirectResponse
from fastapi.staticfiles import StaticFiles

from futu_ui_client import FutuUiClient, DISCONNECT_UNCERTAIN_HINT

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(name)s %(levelname)s %(message)s")
logger = logging.getLogger("FutuUiMiddleware")

UI_TOKEN = os.environ.get("WTFUTU_UI_TOKEN", "")
BRIDGE_TOKEN = os.environ.get("WTFUTU_BRIDGE_TOKEN") or UI_TOKEN
# 监听默认统一 0.0.0.0:8080（lifespan 强制：非回环监听未配置 WTFUTU_UI_TOKEN 拒绝启动）；兼容旧变量 WTFUTU_UI_PORT
LISTEN_HOST = os.environ.get("WTFUTU_LISTEN_HOST", "0.0.0.0")
LISTEN_PORT = int(os.environ.get("WTFUTU_LISTEN_PORT") or os.environ.get("WTFUTU_UI_PORT") or "8080")

DEFAULT_BASE = "/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu"
BRIDGES_SPEC = os.environ.get("WTFUTU_BRIDGES", "")  # 默认空：纯 config.yaml / 桥自注册自动发现（不固定任何品种）
AUTO_DISCOVER = os.environ.get("WTFUTU_AUTO_DISCOVER", "1").strip() not in ("0", "false", "False", "")
DISCOVER_INTERVAL_SEC = float(os.environ.get("WTFUTU_DISCOVER_INTERVAL_SEC", "8"))
MAIN_CONFIG_FILE = os.environ.get("WTFUTU_MAIN_CONFIG", f"{DEFAULT_BASE}/config.yaml")
# 写口令与热参存储目录（均可由 futu_ui.env 覆盖；默认与 dist/WtRunnerFutu 下 params.hotparam 默认配置对齐）
CONTROL_TOKEN = os.environ.get("WTFUTU_CONTROL_TOKEN", "")
BRIDGE_ADMIN_TOKEN = os.environ.get("WTFUTU_BRIDGE_ADMIN_TOKEN") or CONTROL_TOKEN
PARAM_STORE_DIR = os.environ.get("WTFUTU_PARAM_STORE_DIR", f"{DEFAULT_BASE}/generated/param_store")
PRESET_DIR = os.environ.get("WTFUTU_PRESET_DIR", f"{DEFAULT_BASE}/presets")


def parse_bridges(spec: str):
    out = []
    for item in spec.split(","):
        item = item.strip()
        if not item:
            continue
        parts = item.split(":")
        if len(parts) == 2:
            label, port_s = parts
            host = "127.0.0.1"
        elif len(parts) == 3:
            label, host, port_s = parts
        else:
            raise ValueError(f"bad bridge spec item: {item!r} (expect LABEL:PORT or LABEL:HOST:PORT)")
        out.append((label.strip(), host.strip(), int(port_s)))
    return out


# 静态 env 桥列表（向后兼容引导/固定显式声明；AUTO_DISCOVER 打开时会与 config.yaml 动态合并）
BRIDGES = parse_bridges(BRIDGES_SPEC)

# ---- 动态桥注册表（键为 host:port；回调闭包直接持有 entry 对象引用，彻底免疫 label 改名/下线重加的迟到帧污染） ----
bridge_registry = {}         # key="host:port" -> entry {"key","label","host","port","token","state","monitor","writer","tasks"}
bridge_state = {}            # label -> entry["state"]（兼容镜像，每次 reconcile 重建）
_clients_by_label = {}       # label -> 监控 FutuUiClient（镜像）
_writer_clients_by_label = {} # label -> 写 FutuUiClient（镜像）
clients = {}                 # websocket -> {"last_mid": int}
events_deque = deque(maxlen=1000)
watchdog_alerts = deque(maxlen=200)  # 接管本地巡检脚本 /wd/alert 告警（与 logs/watchdog_alerts.jsonl 同步持久化）
_next_mid = 0

# 与 start_ui.sh 日志目录习惯一致：futu-ui/logs/（middleware 的上一级目录下 logs/），可用环境变量覆盖
WATCHDOG_ALERTS_FILE = os.environ.get(
    "WTFUTU_WATCHDOG_ALERTS_FILE",
    os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "logs", "watchdog_alerts.jsonl"),
)
_WD_PERSIST_TRIM_LINES = 2000
_WD_PERSIST_KEEP_LINES = 1000
_wd_persist_lock = threading.Lock()


def _is_option_alert(a: dict) -> bool:
    proj = str(a.get("project") or "").strip().lower()
    src = str(a.get("source") or "").strip().lower()
    return proj == "option" or src.startswith("option")


def _persist_watchdog_alert(item: dict):
    path = WATCHDOG_ALERTS_FILE
    if not path:
        return
    try:
        with _wd_persist_lock:
            parent = os.path.dirname(os.path.abspath(path))
            if parent:
                os.makedirs(parent, exist_ok=True)
            with open(path, "a", encoding="utf-8") as f:
                f.write(json.dumps(item, ensure_ascii=False) + "\n")
            # 超 ~2000 行简单截尾保留最近 1000 行（尺寸门控避免每条告警全量数行）
            if os.path.getsize(path) > 64 * 1024:
                with open(path, "r", encoding="utf-8", errors="replace") as f:
                    lines = f.readlines()
                if len(lines) > _WD_PERSIST_TRIM_LINES:
                    tail = lines[-_WD_PERSIST_KEEP_LINES:]
                    tmp = path + ".tmp.%d" % os.getpid()
                    with open(tmp, "w", encoding="utf-8") as tf:
                        tf.writelines(tail)
                    os.replace(tmp, path)
    except Exception as exc:  # noqa: BLE001
        logger.warning("persist watchdog alert to %s failed: %s", path, exc)


def _replay_watchdog_alerts():
    """启动回放最近 maxlen(200) 条持久化告警（坏行/非 JSON 对象跳过）。"""
    path = WATCHDOG_ALERTS_FILE
    items = []
    if path and os.path.isfile(path):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        obj = json.loads(line)
                    except Exception:  # noqa: BLE001
                        continue
                    if isinstance(obj, dict) and obj.get("message"):
                        items.append(obj)
        except Exception as exc:  # noqa: BLE001
            logger.warning("replay watchdog alerts from %s failed: %s", path, exc)
    watchdog_alerts.clear()
    for it in items[-int(watchdog_alerts.maxlen or 200):]:
        watchdog_alerts.append(it)
    return len(watchdog_alerts)


def _strategy_control_token(s_cfg: dict) -> str:
    """各策略独立写口令：config 该策略 params.hotparam.controlToken 优先，缺省回落全局 WTFUTU_CONTROL_TOKEN。"""
    hp = ((s_cfg or {}).get("params") or {}).get("hotparam") or {}
    ct = hp.get("controlToken")
    return str(ct) if ct else CONTROL_TOKEN


def _opt_ref_version(body: dict):
    rv = body.get("ref_version")
    if isinstance(rv, int) and not isinstance(rv, bool) and rv > 0:
        return rv
    return None


# 模块启动即回放持久化看门狗告警到内存 deque
_replay_watchdog_alerts()


def _derive_label_from_parts(anchor: str, sid: str, ui_label: str = "") -> str:
    if isinstance(ui_label, str) and ui_label.strip():
        return ui_label.strip()
    if isinstance(anchor, str) and anchor:
        m = re.match(r"^([A-Za-z]+)", anchor.rsplit(".", 1)[-1])
        if m:
            return m.group(1).upper()
    generic = {"futu", "mm", "live", "uft", "strategy", "sim"}
    for tok in (sid or "").split("_"):
        if tok and tok.lower() not in generic:
            return tok.upper()
    return sid or "STRAT"


def derive_strategy_label(strategy_cfg: dict) -> str:
    """与 hotparam_cli.py 完全同源：ui.label > anchorCode 品种字母 > 策略 id 非通用段 > sid。"""
    s = strategy_cfg or {}
    p = s.get("params") or {}
    ui = p.get("ui") or {}
    return _derive_label_from_parts(p.get("anchorCode") or "", str(s.get("id") or ""), ui.get("label"))


def _unique_label(base: str, used: set) -> str:
    if base not in used:
        return base
    i = 2
    while f"{base}{i}" in used:
        i += 1
    return f"{base}{i}"


_cfg_cache_lock = threading.Lock()
_cfg_cache = {"sig": None, "uft": None}


def _read_runner_config_uft_sync():
    """读取合法 strategies.uft 列表（按 mtime/size 缓存）；读取失败/结构不合法返回 None。"""
    try:
        st = os.stat(MAIN_CONFIG_FILE)
        sig = (st.st_mtime_ns, st.st_size)
    except Exception:
        return None
    with _cfg_cache_lock:
        if _cfg_cache["sig"] == sig and _cfg_cache["uft"] is not None:
            return _cfg_cache["uft"]
    try:
        with open(MAIN_CONFIG_FILE, "r", encoding="utf-8") as f:
            cfg = yaml.safe_load(f)
    except Exception as exc:  # noqa: BLE001
        logger.warning("auto-discover read %s failed: %s (skip reconcile, keep existing bridges)", MAIN_CONFIG_FILE, exc)
        return None
    if not isinstance(cfg, dict):
        return None
    strategies = cfg.get("strategies")
    if strategies is None or not isinstance(strategies, dict):
        return None
    uft_list = strategies.get("uft")
    if not isinstance(uft_list, list):
        return None
    with _cfg_cache_lock:
        _cfg_cache["sig"] = sig
        _cfg_cache["uft"] = uft_list
    return uft_list


def _read_json_file_sync(path: str):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    except Exception:
        return None


def _pid_alive(pid: int) -> bool:
    try:
        os.kill(int(pid), 0)
        return True
    except Exception:
        return False


def _discover_from_config_sync():
    """汇总运行态桥端点：
    1) 优先采用 C++ 桥自注册表 ui_bridges.json（OS 分配/实际 boundPort，按存活 PID 过滤）；
    2) 补充 config.yaml 中显式配置了 ui.port 的活跃策略（ui.enabled 未显式 false 即可）。
    返回 None 仅表示 config 本身读取/结构失败（调用方跳过本轮对齐）。
    """
    uft_list = _read_runner_config_uft_sync()
    if uft_list is None:
        return None

    cfg_by_sid = {str(s0["id"]): s0 for s0 in uft_list if isinstance(s0, dict) and s0.get("id")}
    out = []
    seen_ports = set()

    reg_path = os.path.join(PARAM_STORE_DIR, "ui_bridges.json") if PARAM_STORE_DIR else ""
    reg = _read_json_file_sync(reg_path) if reg_path else None
    if isinstance(reg, dict) and isinstance(reg.get("strategies"), list):
        for item in reg["strategies"]:
            if not isinstance(item, dict):
                continue
            sid = str(item.get("sid") or "")
            pid = item.get("pid")
            try:
                port = int(item.get("port"))
            except (TypeError, ValueError):
                continue
            if port <= 0 or port > 65535 or port in seen_ports:
                continue
            if not isinstance(pid, int) or not _pid_alive(pid):
                continue
            s_cfg = cfg_by_sid.get(sid) or {}
            p_cfg = s_cfg.get("params") or {}
            ui_cfg = p_cfg.get("ui") or {}
            if ui_cfg.get("enabled") is False or s_cfg.get("active", True) is False:
                continue
            anchor = item.get("anchor_code") or p_cfg.get("anchorCode") or ""
            tok = ui_cfg.get("token")
            tok = str(tok) if tok else BRIDGE_TOKEN
            out.append({
                "label": _derive_label_from_parts(anchor, sid, ui_cfg.get("label")),
                "host": "127.0.0.1", "port": port, "token": tok, "sid": sid,
                "control_token": _strategy_control_token(s_cfg),
            })
            seen_ports.add(port)

    for s in uft_list:
        if not isinstance(s, dict) or s.get("active", True) is False:
            continue
        p = s.get("params") or {}
        ui = p.get("ui") or {}
        if ui.get("enabled") is False:
            continue
        try:
            port = int(ui.get("port") or 0)
        except (TypeError, ValueError):
            continue
        if port <= 0 or port > 65535 or port in seen_ports:
            continue
        sid = str(s.get("id") or "")
        tok = ui.get("token")
        tok = str(tok) if tok else BRIDGE_TOKEN
        out.append({
            "label": derive_strategy_label(s),
            "host": "127.0.0.1", "port": port, "token": tok, "sid": sid,
            "control_token": _strategy_control_token(s),
        })
        seen_ports.add(port)
    return out


def _unbridged_config_strategies_sync():
    """config.yaml 中存在但未接入当前活桥的策略（供 UI 显示灰色「未启用/未接入」卡，不固定显示个数）。"""
    uft_list = _read_runner_config_uft_sync()
    if uft_list is None:
        return []
    active_sids = set()
    for entry in bridge_registry.values():
        for cand in (entry.get("sid"), (entry.get("state") or {}).get("expected_sid")):
            if cand:
                active_sids.add(str(cand))
        st = entry.get("state") or {}
        snap = st.get("snapshot") or {}
        ps = st.get("param_state") or {}
        if snap.get("sid"):
            active_sids.add(str(snap["sid"]))
        if ps.get("sid"):
            active_sids.add(str(ps["sid"]))
    out = []
    for s in uft_list:
        if not isinstance(s, dict):
            continue
        sid = str(s.get("id") or "")
        if not sid or sid in active_sids:
            continue
        reason = "active=false（未启用）" if s.get("active", True) is False else "桥未运行/未配置端口"
        out.append({"sid": sid, "label": derive_strategy_label(s), "reason": reason})
    return out


def _compute_desired_endpoints() -> list:
    """合并静态 env BRIDGES（引导顺序/显式 label 优先）与 config 自动发现的活跃 ui.enabled 策略。"""
    static_labels = set()
    static_ports = {}
    for lb, h, p in BRIDGES:
        static_labels.add(lb)
        static_ports[(h, p)] = lb

    discovered = _discover_from_config_sync() if AUTO_DISCOVER else []
    if AUTO_DISCOVER and discovered is None:
        return None  # config 暂不可读/半写状态：本轮不做任何增删，保持现有桥连接不动
    by_port_token = {d["port"]: d["token"] for d in discovered}
    by_port_sid = {d["port"]: d["sid"] for d in discovered}
    by_port_ctrl = {d["port"]: d.get("control_token") or CONTROL_TOKEN for d in discovered}

    desired = []
    used_labels = set()
    seen_keys = set()
    for lb, h, p in BRIDGES:
        key = f"{h}:{p}"
        if key in seen_keys:
            continue
        seen_keys.add(key)
        tok = by_port_token.get(p, BRIDGE_TOKEN)
        lb_final = _unique_label(lb, used_labels)
        used_labels.add(lb_final)
        desired.append({"key": key, "label": lb_final, "host": h, "port": p, "token": tok,
                        "sid": by_port_sid.get(p, ""),
                        "control_token": by_port_ctrl.get(p) or BRIDGE_ADMIN_TOKEN or CONTROL_TOKEN})

    for d in discovered:
        key = f"{d['host']}:{d['port']}"
        if key in seen_keys:
            continue
        seen_keys.add(key)
        lb_final = _unique_label(d["label"], used_labels)
        used_labels.add(lb_final)
        item = dict(d)
        item["label"] = lb_final
        item["key"] = key
        desired.append(item)
    return desired


def now_ms() -> int:
    return int(time.time() * 1000)


def _on_entry_status(entry: dict, status: str):
    st = entry["state"]
    if st["status"] == "auth_failed" and status in ("disconnected", "connecting"):
        return
    if st.get("sid_mismatch") and status in ("connected", "connecting"):
        return  # 身份隔离未解除前不显示为正常 connected
    st["status"] = status
    logger.info("Bridge[%s %s] status -> %s", entry["label"], entry["key"], status)


def _on_entry_frame(entry: dict, frame: dict):
    global _next_mid
    st = entry["state"]
    ftype = frame.get("type")
    exp_sid = entry.get("sid") or st.get("expected_sid") or ""
    fsid = frame.get("sid") if isinstance(frame, dict) else None

    # SID 身份铁律：桥上来的 sid 与该条目在 config 里期望的策略 id 不符 → 隔离（不进缓存、不允许写），防改错品种
    if exp_sid and isinstance(fsid, str) and fsid and ftype in ("hello", "snapshot", "param_state"):
        if fsid != exp_sid:
            st["status"] = "sid_mismatch"
            st["sid_mismatch"] = {"expected": exp_sid, "actual": fsid}
            if not entry.get("_sid_warned"):
                entry["_sid_warned"] = True
                logger.error("Bridge[%s %s] SID MISMATCH: expected=%s actual=%s — quarantined (no cache overwrite, writes blocked)",
                             entry["label"], entry["key"], exp_sid, fsid)
            return
        elif st.get("sid_mismatch"):
            # 桥恢复为正确 sid：解除隔离
            st.pop("sid_mismatch", None)
            entry["_sid_warned"] = False

    if st.get("sid_mismatch"):
        return  # 隔离期间其它帧也不进缓存

    if ftype == "snapshot":
        st["snapshot"] = frame
        st["recv_ms"] = now_ms()
        if st["status"] not in ("auth_failed", "sid_mismatch"):
            st["status"] = "connected"
    elif ftype == "hello":
        st["hello"] = frame
        if not frame.get("auth_required") and st["status"] not in ("auth_failed", "sid_mismatch"):
            st["status"] = "connected"
    elif ftype == "events":
        for item in frame.get("items", []):
            if not isinstance(item, dict):
                continue
            e = dict(item)
            e["label"] = entry["label"]
            sid = ((st.get("snapshot") or {}).get("sid")
                   or st.get("expected_sid")
                   or (st.get("param_state") or {}).get("sid"))
            e["sid"] = sid
            _next_mid += 1
            e["midSeq"] = _next_mid
            events_deque.append(e)
    elif ftype == "param_state":
        st["param_state"] = frame


def _on_writer_frame_entry(entry: dict, frame: dict):
    # 写连接的 on_frame 必须是空操作：param_ack 由 FutuUiClient 内部按 cmd_seq 解 Future，
    # 展示状态只允许经过 SID 核验的监控连接单一路径写入（防止旁路绕过 sid_mismatch 隔离）。
    return


def _spawn_entry_clients(entry: dict):
    mc = FutuUiClient(entry["host"], entry["port"],
                      lambda fr, e=entry: _on_entry_frame(e, fr),
                      lambda st, e=entry: _on_entry_status(e, st),
                      token=entry["token"], role="monitor", want_market_data=True)
    entry["monitor"] = mc
    t_mon = asyncio.create_task(mc.connect())

    wc = None
    t_wr = None
    w_ctrl_tok = entry.get("control_token")
    if w_ctrl_tok is None:
        w_ctrl_tok = BRIDGE_ADMIN_TOKEN or CONTROL_TOKEN
    if w_ctrl_tok:
        wc = FutuUiClient(entry["host"], entry["port"],
                          lambda fr, e=entry: _on_writer_frame_entry(e, fr), None,
                          token=entry["token"], admin_token=w_ctrl_tok,
                          role="writer", want_market_data=False)
        entry["writer"] = wc
        t_wr = asyncio.create_task(wc.connect())
    entry["tasks"] = [t for t in (t_mon, t_wr) if t is not None]


async def _stop_entry_clients(entry: dict):
    for t in entry.get("tasks") or []:
        t.cancel()
    for c in (entry.get("monitor"), entry.get("writer")):
        if c is not None:
            try:
                await c.stop()
            except Exception:  # noqa: BLE001
                pass
    for t in entry.get("tasks") or []:
        try:
            await t
        except (asyncio.CancelledError, Exception):  # noqa: BLE001
            pass
    entry["tasks"] = []
    entry["monitor"] = None
    entry["writer"] = None


def _sync_label_views():
    bridge_state.clear()
    _clients_by_label.clear()
    _writer_clients_by_label.clear()
    for entry in bridge_registry.values():
        lb = entry["label"]
        bridge_state[lb] = entry["state"]
        if entry.get("monitor") is not None:
            _clients_by_label[lb] = entry["monitor"]
        if entry.get("writer") is not None:
            _writer_clients_by_label[lb] = entry["writer"]


async def _reconcile_bridges_once():
    """对齐注册表与期望桥端点列表：新增动态建连、下线自动断开清理、token 变更重连、label 改名即时更新。"""
    desired = await asyncio.to_thread(_compute_desired_endpoints)
    if desired is None:
        return  # config 读取失败：保留当前全部桥与状态不动
    desired_keys = [d["key"] for d in desired]
    desired_by_key = {d["key"]: d for d in desired}

    # 1) 下线移除
    for key in list(bridge_registry.keys()):
        if key not in desired_by_key:
            entry = bridge_registry.pop(key)
            logger.info("Auto-discover removing bridge %s (%s) from registry", entry["label"], key)
            await _stop_entry_clients(entry)

    # 2) 按 desired 顺序重排并处理新增/变更
    new_order = {}
    for d in desired:
        key = d["key"]
        entry = bridge_registry.get(key)
        if entry is None:
            entry = {
                "key": key, "label": d["label"], "host": d["host"], "port": d["port"], "token": d["token"],
                "control_token": d.get("control_token"),
                "sid": d.get("sid") or "",
                "state": {"status": "disconnected", "snapshot": None, "recv_ms": 0, "hello": None,
                          "param_state": None, "expected_sid": d.get("sid") or ""},
                "monitor": None, "writer": None, "tasks": [],
            }
            logger.info("Auto-discover adding bridge %s (%s)", entry["label"], key)
            _spawn_entry_clients(entry)
            bridge_registry[key] = entry
            new_order[key] = entry
            continue
        d_ctrl = d.get("control_token")
        token_changed = (entry["token"] != d["token"]) or (entry.get("control_token") != d_ctrl)
        if token_changed:
            logger.info("Bridge %s view/control token changed -> restarting its clients", key)
            await _stop_entry_clients(entry)
            entry["token"] = d["token"]
            entry["control_token"] = d_ctrl
            entry["state"] = {"status": "disconnected", "snapshot": None, "recv_ms": 0, "hello": None,
                              "param_state": None, "expected_sid": entry.get("sid") or ""}
            _spawn_entry_clients(entry)
        if (d.get("sid") or "") != (entry.get("sid") or ""):
            entry["sid"] = d.get("sid") or ""
            entry["state"]["expected_sid"] = entry["sid"]
            entry["state"].pop("sid_mismatch", None)
            entry["_sid_warned"] = False
        entry["label"] = d["label"]
        bridge_registry.pop(key, None)
        new_order[key] = entry

    bridge_registry.clear()
    bridge_registry.update(new_order)
    _sync_label_views()


async def _bridge_reconcile_loop():
    while True:
        try:
            await asyncio.sleep(max(0.2, DISCOVER_INTERVAL_SEC))
            await _reconcile_bridges_once()
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001
            logger.warning("bridge reconcile loop error: %s", exc)


def _strategy_payload(label: str):
    st = bridge_state[label]
    now = now_ms()
    snap = st["snapshot"]
    ps0 = st.get("param_state") or {}
    out = {
        "label": label,
        "sid": st.get("expected_sid") or snap.get("sid") or ps0.get("sid"),
        "status": st["status"],
        "sid_mismatch": st.get("sid_mismatch"),
        "hello": st["hello"],
        "snapshot": snap,
        "param_state": st.get("param_state"),
        "param_control": bool((st.get("hello") or {}).get("param_control")),
        "bridgeRecvAgeMs": (now - st["recv_ms"]) if st["recv_ms"] else None,
    }
    if snap and isinstance(snap.get("ts"), (int, float)):
        out["snapshotAgeMs"] = max(0, now - snap["ts"])
    else:
        out["snapshotAgeMs"] = None
    return out


def _build_base_payload():
    wd_all = list(watchdog_alerts)
    futu_wd = [a for a in wd_all if not _is_option_alert(a)][-50:]
    risk_evts = [e for e in list(events_deque) if (e.get("etype") or e.get("type")) == "risk_alert"][-100:]
    return {
        "type": "state",
        "ts": now_ms(),
        "readonly": True,
        "control_configured": bool(CONTROL_TOKEN),
        "discover_enabled": bool(AUTO_DISCOVER),
        "strategies": [_strategy_payload(label) for label in bridge_state],
        "inactiveStrategies": _unbridged_config_strategies_sync(),
        # 兼容原数组（含全部来源，每条带 source/project），同时提供过滤好期货来源的列表防前端误显期权告警
        "watchdogAlerts": wd_all[-50:],
        "futu_watchdog_alerts": futu_wd,
        "futuWatchdogAlerts": futu_wd,
        "riskAlerts": risk_evts,
    }


async def _broadcaster_loop():
    while True:
        await asyncio.sleep(1.0)
        if not clients:
            continue
        base = _build_base_payload()
        dead = []
        for ws, cur in list(clients.items()):
            evs = [e for e in list(events_deque) if e["midSeq"] > cur["last_mid"]]
            msg = dict(base)
            msg["events"] = evs
            msg["resetEvents"] = False
            try:
                # 慢/卡死浏览器最多拖自己 1.5s，绝不长时间阻塞整个广播任务影响其他客户端
                await asyncio.wait_for(ws.send_text(json.dumps(msg, ensure_ascii=False)), timeout=1.5)
                if evs:
                    cur["last_mid"] = evs[-1]["midSeq"]
            except Exception:  # noqa: BLE001
                dead.append(ws)
        for ws in dead:
            clients.pop(ws, None)


@asynccontextmanager
async def lifespan(app: FastAPI):
    if LISTEN_HOST not in ("127.0.0.1", "localhost", "::1") and not UI_TOKEN:
        raise RuntimeError(
            f"refusing to bind non-loopback {LISTEN_HOST}:{LISTEN_PORT} without WTFUTU_UI_TOKEN")

    # 立即完成一次注册表对齐（先按静态/配置列表拉起连接任务，不阻塞等待远端就绪）
    await _reconcile_bridges_once()
    tasks = [
        asyncio.create_task(_bridge_reconcile_loop()),
        asyncio.create_task(_broadcaster_loop()),
    ]
    logger.info("FutuConsole middleware started: static_bridges=%s auto_discover=%s interval=%ss listen=%s:%s token_set=%s",
                BRIDGES_SPEC, AUTO_DISCOVER, DISCOVER_INTERVAL_SEC, LISTEN_HOST, LISTEN_PORT, bool(UI_TOKEN))
    try:
        yield
    finally:
        for t in tasks:
            t.cancel()
        for t in tasks:
            try:
                await t
            except (asyncio.CancelledError, Exception):  # noqa: BLE001
                pass
        entries = list(bridge_registry.values())
        for entry in entries:
            await _stop_entry_clients(entry)
        bridge_registry.clear()
        _sync_label_views()


app = FastAPI(title="FutuConsole (Monitor + HotParam Command Channel)", lifespan=lifespan)

TOKEN_COOKIE = "wtfutu_ui"


@app.middleware("http")
async def _token_guard(request: Request, call_next):
    if request.url.path == "/wd/alert":
        # 本地巡检告警入口：免 cookie，由路由自身强制校验对端 IP 必须回环（与 MonSvr 原安全边界一致）
        return await call_next(request)
    if not UI_TOKEN:
        return await call_next(request)
    q = request.query_params.get("token", "")
    if q and secrets.compare_digest(q, UI_TOKEN):
        if request.url.path == "/ws":
            return PlainTextResponse("unauthorized: open /?token=... first", 403)
        resp = RedirectResponse(url=request.url.path, status_code=302)
        resp.set_cookie(TOKEN_COOKIE, UI_TOKEN, max_age=7 * 86400,
                        httponly=True, samesite="strict",
                        secure=(request.url.scheme == "https"))
        return resp
    cookie = request.cookies.get(TOKEN_COOKIE, "")
    if cookie and secrets.compare_digest(cookie, UI_TOKEN):
        return await call_next(request)
    return PlainTextResponse("unauthorized: append ?token=<WTFUTU_UI_TOKEN> once", status_code=403)


@app.websocket("/ws")
async def ws_endpoint(websocket: WebSocket):
    if UI_TOKEN:
        cookie = websocket.cookies.get(TOKEN_COOKIE, "")
        if not (cookie and secrets.compare_digest(cookie, UI_TOKEN)):
            await websocket.close(code=4401)
            return
    await websocket.accept()
    # 首次连接补最近 100 条事件并标记 resetEvents，之后每 1s 只推增量
    recent = list(events_deque)[-100:]
    msg = _build_base_payload()
    msg["events"] = recent
    msg["resetEvents"] = True
    last_mid = recent[-1]["midSeq"] if recent else _next_mid
    try:
        await websocket.send_text(json.dumps(msg, ensure_ascii=False))
    except Exception:  # noqa: BLE001
        return
    clients[websocket] = {"last_mid": last_mid}
    logger.info("Browser WS connected (total=%d)", len(clients))
    try:
        while True:
            data = await websocket.receive_text()
            # 只读 WS：忽略除 pong 外的一切上行内容，绝不转发给策略桥
            if '"pong"' in data:
                continue
    except WebSocketDisconnect:
        pass
    except Exception as exc:  # noqa: BLE001
        logger.info("Browser WS closed: %s", exc)
    finally:
        clients.pop(websocket, None)


@app.get("/api/health")
async def api_health():
    now = now_ms()
    return {
        "ok": True,
        "readonly": True,
        "ts": now,
        "ws_clients": len(clients),
        "upstreams": {
            label: {
                "status": st["status"],
                "has_snapshot": st["snapshot"] is not None,
                "bridge_recv_age_ms": (now - st["recv_ms"]) if st["recv_ms"] else None,
            }
            for label, st in bridge_state.items()
        },
    }


@app.get("/api/state")
async def api_state():
    msg = _build_base_payload()
    msg["events"] = list(events_deque)[-200:]
    msg["resetEvents"] = True
    return JSONResponse(msg)


# ==================== 热参只读/写入 REST API ====================

_NO_CACHE = {"Cache-Control": "no-cache, must-revalidate"}
_SAFE_NAME_RE = re.compile(r"^[A-Za-z0-9_-]{1,64}$")
_SAFE_PRESET_RE = re.compile(r"^[A-Za-z0-9_-]{1,32}$")


def _resolve_label(raw: str | None):
    """支持传 'MA'/'EC'（标签，大小写不敏感）或策略 sid（如 futu_mm_ma_live）。"""
    s0 = (raw or "").strip()
    if not s0:
        return None
    if s0 in bridge_registry:
        return bridge_registry[s0]["label"]
    for label in bridge_state:
        if label.upper() == s0.upper():
            return label
    for label in bridge_state:
        if bridge_state[label].get("expected_sid") == s0:
            return label
    for label in bridge_state:
        snap = bridge_state[label].get("snapshot") or {}
        ps = bridge_state[label].get("param_state") or {}
        if snap.get("sid") == s0 or ps.get("sid") == s0:
            return label
    return None


def _require_control_token(request: Request) -> JSONResponse | None:
    """HTTP 写口令二次校验（查看 cookie 已由 _token_guard 全局校验）。失败返回非 None Response。"""
    if not CONTROL_TOKEN:
        return JSONResponse({
            "ok": False, "code": "control_token_not_configured",
            "message": "服务器未配置 WTFUTU_CONTROL_TOKEN，写接口按安全默认关闭（fail-closed）",
        }, status_code=503)
    hdr = request.headers.get("x-wt-control-token", "")
    if not hdr or not secrets.compare_digest(hdr, CONTROL_TOKEN):
        return JSONResponse({
            "ok": False, "code": "bad_control_token",
            "message": "写口令错误或缺失（X-WT-Control-Token 不正确）",
        }, status_code=403)
    return None


def _wrap_bridge_result(res: dict) -> JSONResponse:
    """桥/策略业务拒绝统一以 HTTP 200 + {ok:false, code, message} 返回，便于前端直接弹原因；
    鉴权/限流/超时/断连用语义化 HTTP 状态码。"""
    if res.get("ok"):
        return JSONResponse(res)
    code = res.get("code") or ""
    if code == "ack_timeout":
        status = 504
    elif code in ("rate_limited", "busy"):
        status = 429
    elif code in ("bridge_disconnected",):
        status = 503
    elif code in ("admin_not_ready", "admin_auth_required", "control_disabled"):
        status = 403
    else:
        status = 200
    if code == "bridge_disconnected" and DISCONNECT_UNCERTAIN_HINT not in str(res.get("message") or ""):
        res = dict(res)
        res["message"] = f"{res.get('message') or ''}；{DISCONNECT_UNCERTAIN_HINT}".strip("；")
    return JSONResponse(res, status_code=status)


async def _send_write(label: str, msg: dict) -> JSONResponse:
    entry = next((e for e in bridge_registry.values() if e["label"] == label), None)
    st_entry = entry["state"] if entry else bridge_state.get(label, {})
    if st_entry.get("sid_mismatch"):
        mm_info = st_entry["sid_mismatch"]
        return JSONResponse({
            "ok": False, "code": "sid_mismatch",
            "message": (f"目标桥身份不匹配（期望 sid={mm_info['expected']}，实际桥 sid={mm_info['actual']}），"
                        f"写保护已拦截。请检查 config.yaml 中该策略的 params.ui.port 配置。"),
        }, status_code=409)
    exp_sid = (entry.get("sid") if entry else st_entry.get("expected_sid")) or ""
    wc = entry.get("writer") if entry else _writer_clients_by_label.get(label)
    if wc is None:
        return JSONResponse({
            "ok": False, "code": "writer_not_configured",
            "message": "写通道未初始化（服务器未配置 WTFUTU_CONTROL_TOKEN、策略未配 params.hotparam.controlToken 或 writer 未启动）",
        }, status_code=503)
    if not wc.connected or not wc.ready:
        return JSONResponse({
            "ok": False, "code": "bridge_disconnected",
            "message": f"策略 {label} 桥连接未就绪（状态={st_entry.get('status', 'unknown')}）；{DISCONNECT_UNCERTAIN_HINT}",
        }, status_code=503)
    if exp_sid and wc.hello and wc.hello.get("sid") and wc.hello.get("sid") != exp_sid:
        return JSONResponse({
            "ok": False, "code": "sid_mismatch",
            "message": (f"写通道所连桥 sid={wc.hello.get('sid')} != 目标策略 sid={exp_sid}，已拦截。请检查 ui.port。"),
        }, status_code=409)
    if not wc.admin_ready:
        acode = getattr(wc, "admin_last_code", "") or ""
        if acode == "control_disabled":
            detail = "策略侧 params.hotparam.controlEnabled=false（桥明确返回 control_disabled）——请开启该开关后重启 Runner，或检查 params.hotparam"
        elif acode == "bad_token":
            detail = "桥拒绝 admin_auth (bad_token)：服务器 futu_ui.env 的 WTFUTU_CONTROL_TOKEN 与策略 params.hotparam.controlToken 不一致"
        else:
            detail = "写连接尚未完成 admin_auth（正在连接/握手），请稍候 1~2 秒重试"
        return JSONResponse({
            "ok": False, "code": "admin_not_ready",
            "admin_subcode": acode,
            "message": f"策略 {label} 桥写权限未就绪：{detail}",
        }, status_code=403)
    res = await wc.call_cmd(msg, timeout=3.5)
    # 写成功后信任桥广播的新 param_state（监控连接按 version 更新缓存）；仅 2s 兜底检查仍未见到新版本才补拉一次
    if res.get("ok") and not res.get("dry_run"):
        asyncio.create_task(_post_write_params_fallback(entry, res))
    return _wrap_bridge_result(res)


async def _post_write_params_fallback(entry: dict | None, res: dict):
    try:
        await asyncio.sleep(2.0)
        if entry is None:
            return
        st = entry.get("state") or {}
        if st.get("sid_mismatch"):
            return
        cur_ps = st.get("param_state") or {}
        try:
            cur_ver = int(cur_ps.get("version") or 0)
            ack_ver = int(res.get("version") or 0)
        except (TypeError, ValueError):
            cur_ver, ack_ver = 0, 0
        if cur_ps and cur_ver >= ack_ver and ack_ver > 0:
            return  # 桥已推送最新 param_state（即使 ack 先于 state 到达也已追平），不重复 get_params
        mc = entry.get("monitor")
        if mc is not None and mc.connected and mc.ready:
            await mc.send({"cmd": "get_params"})
    except asyncio.CancelledError:
        pass


def _audit_params(req_body: dict, default_actor: str = "web") -> tuple[str, str]:
    reason = str(req_body.get("reason") or "").strip()[:200]
    actor = str(req_body.get("actor") or default_actor).strip()[:48] or default_actor
    return reason, actor


async def _parse_body(request: Request):
    try:
        body = await request.json()
    except Exception:
        return None, JSONResponse({"ok": False, "code": "bad_json", "message": "request body must be JSON object"}, status_code=400)
    if not isinstance(body, dict):
        return None, JSONResponse({"ok": False, "code": "bad_json", "message": "request body must be JSON object"}, status_code=400)
    return body, None


def _resolve_label_or_404(body_or_query: str | None):
    label = _resolve_label(body_or_query)
    if label is None:
        return None, JSONResponse({"ok": False, "code": "unknown_strategy",
                                   "message": f"unknown strategy label/sid: {body_or_query!r}"}, status_code=404)
    return label, None


def _sid_for_label(label: str) -> str | None:
    ps = bridge_state[label].get("param_state") or {}
    snap = bridge_state[label].get("snapshot") or {}
    sid = ps.get("sid") or snap.get("sid")
    if sid and _SAFE_NAME_RE.match(str(sid)):
        return str(sid)
    return None


def _validate_flat_values(values) -> str | None:
    if not isinstance(values, dict) or not values:
        return "values must be a non-empty object of {param_key: number}"
    for k, v in values.items():
        if not isinstance(k, str) or not k or len(k) > 96:
            return f"invalid parameter key: {k!r}"
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
            return f"value for {k!r} must be a finite number"
    return None


@app.post("/api/params/verify")
async def api_params_verify(request: Request):
    """只验证写口令是否正确（不产生任何命令到策略），供前端「解锁写权限」按钮即时反馈。"""
    err = _require_control_token(request)
    if err is not None:
        return err
    return JSONResponse({
        "ok": True,
        "upstreams": {
            label: {
                "connected": bridge_state[label]["status"] == "connected",
                "param_control": bool((bridge_state[label].get("hello") or {}).get("param_control")),
                "writer_admin_ready": bool(_writer_clients_by_label[label].admin_ready) if label in _writer_clients_by_label else False,
            }
            for label in bridge_state
        },
    })


@app.post("/api/params/refresh")
async def api_params_refresh(request: Request):
    """只读参数状态刷新（版本冲突或手动刷新后调用）：经监控连接请求 get_params 并返回最新 param_state 缓存。"""
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy") or body.get("sid"))
    if lerr is not None:
        return lerr
    mc = _clients_by_label.get(label)
    before_cnt = getattr(mc, "_param_state_count", 0) if mc is not None else 0
    if mc is not None and mc.connected and mc.ready:
        await mc.send({"cmd": "get_params"})
        deadline = time.monotonic() + 0.4
        while time.monotonic() < deadline and getattr(mc, "_param_state_count", 0) <= before_cnt:
            await asyncio.sleep(0.02)
    ps = bridge_state.get(label, {}).get("param_state")
    return {"ok": True, "label": label, "param_state": ps}


@app.post("/api/params/set")
async def api_params_set(request: Request):
    err = _require_control_token(request)
    if err is not None:
        return err
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy") or body.get("sid"))
    if lerr is not None:
        return lerr
    values = body.get("values")
    verr = _validate_flat_values(values)
    if verr:
        return JSONResponse({"ok": False, "code": "bad_values", "message": verr}, status_code=400)
    dry_run = bool(body.get("dry_run", False))
    reason, actor = _audit_params(body)
    if not dry_run and not reason:
        return JSONResponse({"ok": False, "code": "reason_required",
                             "message": "正式修改必须填写操作原因（reason）"}, status_code=400)
    msg = {"cmd": "set_params", "values": values, "reason": reason or "(dry-run)",
           "actor": actor, "source": str(body.get("source") or "ui")[:12], "dry_run": dry_run}
    rv = _opt_ref_version(body)
    if rv is not None:
        msg["ref_version"] = rv
    return await _send_write(label, msg)


@app.post("/api/params/reset")
async def api_params_reset(request: Request):
    err = _require_control_token(request)
    if err is not None:
        return err
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy"))
    if lerr is not None:
        return lerr
    keys = body.get("keys")
    if keys is None:
        keys = []
    if not isinstance(keys, list) or any(not isinstance(k, str) for k in keys):
        return JSONResponse({"ok": False, "code": "bad_keys",
                             "message": "keys must be an array of strings (empty array = reset all)"}, status_code=400)
    dry_run = bool(body.get("dry_run", False))
    reason, actor = _audit_params(body)
    if not dry_run and not reason:
        return JSONResponse({"ok": False, "code": "reason_required",
                             "message": "恢复基线必须填写操作原因（reason）"}, status_code=400)
    msg = {"cmd": "reset_to_base", "keys": keys, "reason": reason or "(dry-run)",
           "actor": actor, "source": "ui", "dry_run": dry_run}
    rv = _opt_ref_version(body)
    if rv is not None:
        msg["ref_version"] = rv
    return await _send_write(label, msg)


@app.post("/api/params/undo")
async def api_params_undo(request: Request):
    err = _require_control_token(request)
    if err is not None:
        return err
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy"))
    if lerr is not None:
        return lerr
    dry_run = bool(body.get("dry_run", False))
    reason, actor = _audit_params(body)
    if not dry_run and not reason:
        return JSONResponse({"ok": False, "code": "reason_required",
                             "message": "撤销操作必须填写操作原因（reason）"}, status_code=400)
    msg = {"cmd": "undo_last", "reason": reason or "(dry-run)",
           "actor": actor, "source": "ui", "dry_run": dry_run}
    rv = _opt_ref_version(body)
    if rv is not None:
        msg["ref_version"] = rv
    return await _send_write(label, msg)


def _read_history_snapshot_sync(path: str):
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    if not isinstance(data, dict):
        raise ValueError("history snapshot is not an object")
    return data


@app.post("/api/params/rollback")
async def api_params_rollback(request: Request):
    """回滚到指定版本状态：从 history/v_<version>.json 读取后转成 restore_state 走同一执行器（产生新版本与新审计）。"""
    err = _require_control_token(request)
    if err is not None:
        return err
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy"))
    if lerr is not None:
        return lerr
    tv = body.get("version")
    if isinstance(tv, bool) or not isinstance(tv, int) or tv < 1 or tv > 10**12:
        return JSONResponse({"ok": False, "code": "bad_version",
                             "message": "version must be a positive integer"}, status_code=400)
    sid = _sid_for_label(label)
    if not sid:
        return JSONResponse({"ok": False, "code": "sid_unknown",
                             "message": "strategy sid not available yet"}, status_code=503)
    path = os.path.join(PARAM_STORE_DIR, sid, "history", f"v_{tv}.json")
    try:
        data = await asyncio.to_thread(_read_history_snapshot_sync, path)
    except FileNotFoundError:
        return JSONResponse({"ok": False, "code": "history_not_found",
                             "message": f"history snapshot v{tv} not found on disk (may have been pruned after 50 versions)"},
                            status_code=404)
    except Exception as exc:  # noqa: BLE001
        return JSONResponse({"ok": False, "code": "history_read_error", "message": str(exc)[:200]}, status_code=400)
    if data.get("sid") and data.get("sid") != sid:
        return JSONResponse({"ok": False, "code": "history_sid_mismatch",
                             "message": f"history file sid={data.get('sid')} != strategy sid={sid}"}, status_code=400)

    dry_run = bool(body.get("dry_run", False))
    reason, actor = _audit_params(body)
    if not dry_run and not reason:
        return JSONResponse({"ok": False, "code": "reason_required",
                             "message": "回滚必须填写操作原因（reason）"}, status_code=400)
    # 注意：ref_version 在 C++ 执行器里专用于「预览时当前版本」乐观 CAS（正式执行须等于 ld.version），
    # 历史目标版本 tv 绝不能塞进 ref_version/target_version（否则被当作当前版本校验必报 version_conflict）。
    msg = {"cmd": "restore_state",
           "fixed": data.get("fixed") or {},
           "per_contract": data.get("per_contract") or {},
           "history_version": tv,
           "reason": reason or f"rollback to v{tv}", "actor": actor, "source": "rollback", "dry_run": dry_run}
    rv = _opt_ref_version(body)
    if rv is not None:
        msg["ref_version"] = rv
    return await _send_write(label, msg)


def _preset_file_for(label: str, preset: str) -> str | None:
    if not _SAFE_PRESET_RE.match(preset or ""):
        return None
    candidates = [
        os.path.join(PRESET_DIR, label, preset + ".yaml"),
        os.path.join(PRESET_DIR, preset + ".yaml"),
    ]
    for p in candidates:
        if os.path.isfile(p):
            return p
    return None


def _flatten_preset_dict(data) -> tuple[dict | None, str | None]:
    if data is None:
        data = {}
    if not isinstance(data, dict):
        return None, "preset/param file root must be a mapping of key: value"
    values = {}
    # 兼容完整快照格式（fixed + per_contract）与扁平 yaml 格式
    if "fixed" in data or "per_contract" in data:
        fixed = data.get("fixed") or {}
        pc = data.get("per_contract") or {}
        if not isinstance(fixed, dict) or not isinstance(pc, dict):
            return None, "fixed/per_contract must be mappings"
        for k, v in fixed.items():
            values[str(k)] = v
        for code, sub in pc.items():
            if not isinstance(sub, dict):
                return None, f"per_contract.{code} must be mapping"
            for pk in ("base_spread", "base_qty"):
                if pk in sub:
                    values[f"{pk}.{code}"] = sub[pk]
    else:
        for k, v in data.items():
            if not isinstance(k, str):
                return None, f"non-string parameter key: {k!r}"
            values[k] = v
    for k, v in values.items():
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
            return None, (f"parameter {k!r} value {v!r} is not a finite number "
                          "(expect flat 'param_key: number' YAML or {fixed, per_contract} snapshot format)")
    if not values:
        return None, "no parameter keys found in preset/import file"
    return values, None


@app.get("/api/params/presets")
async def api_params_presets(label: str = ""):
    """列出服务器 presets/ 下真实存在的套参文件（不硬编码幽灵选项）。"""
    resolved = _resolve_label(label) if label else None
    labels_to_scan = [resolved] if resolved else list(bridge_state.keys())
    found = {}

    def _scan():
        for lb in labels_to_scan:
            dirs = [os.path.join(PRESET_DIR, lb), PRESET_DIR]
            for d in dirs:
                if not os.path.isdir(d):
                    continue
                for fn in sorted(os.listdir(d)):
                    if not fn.endswith(".yaml"):
                        continue
                    stem = fn[:-5]
                    if not _SAFE_PRESET_RE.match(stem):
                        continue
                    # 策略专属目录优先（若已收录同名则根目录不覆盖）
                    if stem in found and d == PRESET_DIR:
                        continue
                    if stem in found and found[stem]["scope"] == lb:
                        continue
                    p = os.path.join(d, fn)
                    found[stem] = {"name": stem, "scope": lb if d != PRESET_DIR else "common",
                                   "mtime_ms": int(os.path.getmtime(p) * 1000)}
        return list(found.values())

    items = await asyncio.to_thread(_scan)
    return {"ok": True, "items": items}


@app.post("/api/params/preset")
async def api_params_preset(request: Request):
    err = _require_control_token(request)
    if err is not None:
        return err
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy"))
    if lerr is not None:
        return lerr
    preset = str(body.get("preset") or "").strip()
    path = _preset_file_for(label, preset)
    if not path:
        return JSONResponse({"ok": False, "code": "preset_not_found",
                             "message": f"preset '{preset}' not found under {PRESET_DIR}"}, status_code=404)
    try:
        raw = await asyncio.to_thread(_read_yaml_text_sync, path)
        values, verr = _flatten_preset_dict(raw)
    except Exception as exc:  # noqa: BLE001
        return JSONResponse({"ok": False, "code": "preset_parse_error", "message": str(exc)[:200]}, status_code=400)
    if verr:
        return JSONResponse({"ok": False, "code": "preset_invalid", "message": verr}, status_code=400)
    dry_run = bool(body.get("dry_run", False))
    reason, actor = _audit_params(body)
    if not dry_run and not reason:
        return JSONResponse({"ok": False, "code": "reason_required",
                             "message": "套用套参必须填写操作原因（reason）"}, status_code=400)
    msg = {"cmd": "set_params", "values": values, "reason": reason or f"preset:{preset}",
           "actor": actor, "source": "preset", "dry_run": dry_run}
    rv = _opt_ref_version(body)
    if rv is not None:
        msg["ref_version"] = rv
    return await _send_write(label, msg)


def _read_yaml_text_sync(path: str):
    with open(path, "r", encoding="utf-8") as f:
        return yaml.safe_load(f)


@app.post("/api/params/import")
async def api_params_import(request: Request):
    """显式导入参数包（yaml/json 文本）：被动一次性读取转 set_params，绝不启动文件监听。"""
    err = _require_control_token(request)
    if err is not None:
        return err
    body, berr = await _parse_body(request)
    if berr is not None:
        return berr
    label, lerr = _resolve_label_or_404(body.get("label") or body.get("strategy"))
    if lerr is not None:
        return lerr
    content = body.get("content")
    if not isinstance(content, str) or not content.strip() or len(content) > 1024 * 1024:
        return JSONResponse({"ok": False, "code": "bad_content",
                             "message": "content must be non-empty yaml/json text (<=1MB)"}, status_code=400)
    try:
        raw = yaml.safe_load(content)
    except Exception as exc:  # noqa: BLE001
        return JSONResponse({"ok": False, "code": "yaml_parse_error", "message": str(exc)[:200]}, status_code=400)
    values, verr = _flatten_preset_dict(raw)
    if verr:
        return JSONResponse({"ok": False, "code": "import_invalid", "message": verr}, status_code=400)
    if len(values) > 128:
        return JSONResponse({"ok": False, "code": "too_many_items",
                             "message": f"import has {len(values)} keys, max 128 per batch"}, status_code=400)
    dry_run = bool(body.get("dry_run", False))
    reason, actor = _audit_params(body)
    if not dry_run and not reason:
        return JSONResponse({"ok": False, "code": "reason_required",
                             "message": "导入参数必须填写操作原因（reason）"}, status_code=400)
    msg = {"cmd": "set_params", "values": values, "reason": reason or "import params file",
           "actor": actor, "source": "import", "dry_run": dry_run}
    rv = _opt_ref_version(body)
    if rv is not None:
        msg["ref_version"] = rv
    return await _send_write(label, msg)


@app.get("/api/params/export")
async def api_params_export(label: str = ""):
    """导出当前实际生效参数为扁平 YAML（含当前全部 per-合约覆盖），供回测对照或导入投产。"""
    resolved, lerr = _resolve_label_or_404(label)
    if lerr is not None:
        return lerr
    ps = bridge_state[resolved].get("param_state")
    if not ps:
        return JSONResponse({"ok": False, "code": "param_state_unavailable",
                             "message": "no param_state received from strategy yet"}, status_code=503)
    flat = {}
    for item in ps.get("params") or []:
        if isinstance(item, dict) and item.get("key"):
            flat[item["key"]] = item.get("value")
    for pc in ps.get("per_contract") or []:
        if not isinstance(pc, dict) or not pc.get("code"):
            continue
        code = pc["code"]
        bs = (pc.get("base_spread") or {})
        bq = (pc.get("base_qty") or {})
        if bs.get("overridden"):
            flat[f"base_spread.{code}"] = bs.get("value")
        if bq.get("overridden"):
            flat[f"base_qty.{code}"] = bq.get("value")
    text = yaml.safe_dump(flat, allow_unicode=True, sort_keys=False, default_flow_style=False)
    ver = int(ps.get("version") or 0)
    return {"ok": True, "filename": f"params_{resolved}_v{ver}.yaml", "yaml": text, "values": flat}


def _read_audit_tail_sync(path: str, limit: int):
    if not os.path.isfile(path):
        return []
    size = os.path.getsize(path)
    with open(path, "rb") as f:
        # 最多回读末尾 1MB，足够覆盖最近几百上千条记录
        f.seek(max(0, size - 1024 * 1024))
        raw = f.read().decode("utf-8", errors="replace")
    lines = raw.splitlines()
    out = []
    for line in reversed(lines):
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
            if isinstance(obj, dict):
                out.append(obj)
        except Exception:  # noqa: BLE001
            continue
        if len(out) >= limit:
            break
    return out


@app.get("/api/params/audit")
async def api_params_audit(label: str = "", limit: int = 50):
    """只读最近热参审计记录（含每次变更版本、actor、reason、old→new），供审计表与回滚选择。"""
    resolved, lerr = _resolve_label_or_404(label)
    if lerr is not None:
        return lerr
    sid = _sid_for_label(resolved)
    limit = max(1, min(int(limit), 200))
    if not sid:
        return JSONResponse({"ok": False, "code": "sid_unknown", "message": "strategy sid not available"}, status_code=503)
    path = os.path.join(PARAM_STORE_DIR, f"hotparam_audit_{sid}.jsonl")
    try:
        items = await asyncio.to_thread(_read_audit_tail_sync, path, limit)
    except Exception as exc:  # noqa: BLE001
        return JSONResponse({"ok": False, "code": "audit_read_error", "message": str(exc)[:200]}, status_code=500)
    return {"ok": True, "sid": sid, "items": items}


@app.post("/wd/alert", include_in_schema=False)
async def wd_alert_ingest(req: Request):
    """兼容并取代 MonSvr 的本地巡检告警入口：接收 {"message": "..."}，回 {"result":0}，并在 FutuConsole 展示。"""
    peer = req.client.host if req.client else ""
    if peer not in ("127.0.0.1", "::1", "localhost"):
        return JSONResponse({"result": -1, "message": "localhost only"}, status_code=403)
    try:
        body = await req.json()
    except Exception:  # noqa: BLE001
        return JSONResponse({"result": -1, "message": "bad json"}, status_code=400)
    if not isinstance(body, dict):
        return JSONResponse({"result": -1, "message": "bad json"}, status_code=400)
    msg = str(body.get("message") or "")[:500]
    if msg:
        src = str(body.get("source") or "external").strip()[:64] or "external"
        proj = str(body.get("project") or "futu").strip()[:32] or "futu"
        item = {"ts": now_ms(), "source": src, "project": proj, "message": msg}
        watchdog_alerts.append(item)
        await asyncio.to_thread(_persist_watchdog_alert, item)
    return {"result": 0}


@app.get("/futu", include_in_schema=False)
async def legacy_futu_prefix_root(req: Request):
    q = req.url.query
    return RedirectResponse(url="/" + ("?" + q if q else ""), status_code=302)


@app.get("/futu/", include_in_schema=False)
async def legacy_futu_prefix_slash(req: Request):
    q = req.url.query
    return RedirectResponse(url="/" + ("?" + q if q else ""), status_code=302)


WEB_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "web")
app.mount("/static", StaticFiles(directory=WEB_DIR), name="static")


@app.get("/")
async def index():
    return FileResponse(os.path.join(WEB_DIR, "index.html"), headers=_NO_CACHE)


@app.get("/app.js")
async def web_app_js():
    return FileResponse(os.path.join(WEB_DIR, "app.js"), headers=_NO_CACHE)


@app.get("/styles.css")
async def web_styles_css():
    return FileResponse(os.path.join(WEB_DIR, "styles.css"), headers=_NO_CACHE)
