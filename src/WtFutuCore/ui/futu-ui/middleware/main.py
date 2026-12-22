"""FutuConsole P1-Lite 只读 FastAPI 中间件（多策略桥聚合，无任何写命令端点）。

上游：每个策略进程内的 FutuUiBridge（仅 127.0.0.1 回环 TCP JSON Lines，如 MA 8721 / EC 8722）。
特性：
- 纯只读：无 POST 命令转发、不连 mq 下单通道；策略侧桥也物理无命令队列。
- 聚合多策略桥：按 1Hz 向浏览器 WebSocket 合并推送最新快照增量事件 + 桥链路状态 + 快照年龄；
  快照年龄（snapshotAgeMs）在消费侧按当前时间计算，EC 稀疏行情/桥卡死一目了然。
- 热参文件只读对照：后台线程定期（5s）读取 hotparams_*.yaml 与主 config.yaml（仅静态展示对照，绝不写回）。
- 鉴权：WTFUTU_UI_TOKEN 非空时启用共享口令（?token=... 首次访问种 HttpOnly cookie 并 302 去掉 URL 参数）。
"""
import asyncio
import json
import logging
import os
import secrets
import time
from collections import deque
from contextlib import asynccontextmanager

import yaml
from fastapi import FastAPI, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse, PlainTextResponse, RedirectResponse
from fastapi.staticfiles import StaticFiles

from futu_ui_client import FutuUiClient

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(name)s %(levelname)s %(message)s")
logger = logging.getLogger("FutuUiMiddleware")

UI_TOKEN = os.environ.get("WTFUTU_UI_TOKEN", "")
BRIDGE_TOKEN = os.environ.get("WTFUTU_BRIDGE_TOKEN") or UI_TOKEN
LISTEN_HOST = os.environ.get("WTFUTU_LISTEN_HOST", "127.0.0.1")
LISTEN_PORT = int(os.environ.get("WTFUTU_LISTEN_PORT", "8003"))

DEFAULT_BASE = "/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu"
BRIDGES_SPEC = os.environ.get("WTFUTU_BRIDGES", "MA:127.0.0.1:8721,EC:127.0.0.1:8722")
HP_FILES_SPEC = os.environ.get(
    "WTFUTU_HOTPARAMS",
    f"MA={DEFAULT_BASE}/hotparams_ma.yaml,EC={DEFAULT_BASE}/hotparams_ec.yaml",
)
MAIN_CONFIG_FILE = os.environ.get("WTFUTU_MAIN_CONFIG", f"{DEFAULT_BASE}/config.yaml")
MONSVR_URL = os.environ.get("WTFUTU_MONSVR_URL", "http://127.0.0.1:8080/console")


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


def parse_kv_files(spec: str):
    out = {}
    for item in spec.split(","):
        item = item.strip()
        if not item or "=" not in item:
            continue
        k, p = item.split("=", 1)
        out[k.strip()] = p.strip()
    return out


BRIDGES = parse_bridges(BRIDGES_SPEC)
HP_FILES = parse_kv_files(HP_FILES_SPEC)

# ---- 运行态缓存（全部在事件循环线程内读写） ----
bridge_state = {}   # label -> {"status":..., "snapshot":..., "recv_ms":..., "hello":...}
clients = {}        # websocket -> {"last_mid": int}
events_deque = deque(maxlen=1000)
_next_mid = 0
yaml_cache = {"ts": 0, "hotparams": {}, "static_config": {}}
clients_tasks = []

for _label, _h, _p in BRIDGES:
    bridge_state[_label] = {"status": "disconnected", "snapshot": None, "recv_ms": 0, "hello": None}


def now_ms() -> int:
    return int(time.time() * 1000)


def _on_bridge_status(label: str, status: str):
    st = bridge_state[label]
    # auth_failed 不被断线或下一轮 connecting 立刻覆盖，便于前端持续提示口令不一致；仅 connected 清除
    if st["status"] == "auth_failed" and status in ("disconnected", "connecting"):
        return
    st["status"] = status
    logger.info("Bridge[%s] status -> %s", label, status)


def _on_bridge_frame(label: str, frame: dict):
    global _next_mid
    st = bridge_state[label]
    ftype = frame.get("type")
    if ftype == "snapshot":
        st["snapshot"] = frame
        st["recv_ms"] = now_ms()
        if st["status"] != "auth_failed":
            st["status"] = "connected"
    elif ftype == "hello":
        st["hello"] = frame
        if not frame.get("auth_required"):
            st["status"] = "connected"
    elif ftype == "events":
        for item in frame.get("items", []):
            if not isinstance(item, dict):
                continue
            e = dict(item)
            e["label"] = label
            sid = st["snapshot"].get("sid") if st["snapshot"] else None
            e["sid"] = sid
            _next_mid += 1
            e["midSeq"] = _next_mid
            events_deque.append(e)


def _read_yaml_sync():
    """后台线程执行：只读解析 yaml 文件（失败返回空值，绝不抛崩中间件）。"""
    hp_out = {}
    for label, path in HP_FILES.items():
        try:
            with open(path, "r", encoding="utf-8") as f:
                data = yaml.safe_load(f) or {}
            if not isinstance(data, dict):
                data = {}
            per_c = {}
            for k, v in data.items():
                if not isinstance(k, str):
                    continue
                if k.startswith("base_spread.") or k.startswith("base_qty."):
                    _, code = k.split(".", 1)
                    per_c.setdefault(code, {})
                    per_c[code]["base_spread" if k.startswith("base_spread.") else "base_qty"] = v
            hp_out[label] = {
                "path": path,
                "exists": True,
                "mtime_ms": int(os.path.getmtime(path) * 1000),
                "base_spread": data.get("base_spread"),
                "base_qty": data.get("base_qty"),
                "per_contract": per_c,
                "file_key_count": len(data),
            }
        except Exception as exc:  # noqa: BLE001
            hp_out[label] = {"path": path, "exists": False, "error": str(exc)[:160]}

    static_out = {}
    try:
        with open(MAIN_CONFIG_FILE, "r", encoding="utf-8") as f:
            cfg = yaml.safe_load(f) or {}
        uft_list = ((cfg.get("strategies") or {}).get("uft")) or []
        for s in uft_list:
            if not isinstance(s, dict):
                continue
            p = s.get("params") or {}
            q = p.get("quoting") or {}
            c_map = {}
            def _named(d, k1, k2, k3):
                # 与 C++ readNamedDouble 完全一致：只按 has(k) 顺序取第一个存在的键（含值为 null 的键）
                for k in (k1, k2, k3):
                    if k in d:
                        return d[k]
                return None
            for c in p.get("contracts") or []:
                if isinstance(c, dict) and c.get("code"):
                    c_map[c["code"]] = {
                        "baseSpread": _named(c, "baseSpreadTicks", "baseSpread", "base_spread"),
                        "baseQty": _named(c, "baseQtyLots", "baseQty", "base_qty"),
                        "maxPosition": c.get("maxPosition"),
                    }
            sid = s.get("id")
            static_out[sid] = {
                "active": s.get("active", True),
                "anchorCode": p.get("anchorCode"),
                "baseSpread": _named(q, "baseSpreadTicks", "baseSpread", "base_spread"),
                "baseQty": _named(q, "baseQtyLots", "baseQty", "base_qty"),
                "maxLoss": (p.get("risk") or {}).get("maxLoss") if isinstance(p.get("risk"), dict) else None,
                "contracts": c_map,
            }
    except Exception as exc:  # noqa: BLE001
        logger.warning("read main config failed: %s", exc)

    return {"ts": now_ms(), "hotparams": hp_out, "static_config": static_out}


async def _yaml_refresh_loop():
    global yaml_cache
    while True:
        try:
            yaml_cache = await asyncio.to_thread(_read_yaml_sync)
        except Exception as exc:  # noqa: BLE001
            logger.warning("yaml refresh failed: %s", exc)
        await asyncio.sleep(5.0)


def _strategy_payload(label: str):
    st = bridge_state[label]
    now = now_ms()
    snap = st["snapshot"]
    out = {
        "label": label,
        "status": st["status"],
        "hello": st["hello"],
        "snapshot": snap,
        "bridgeRecvAgeMs": (now - st["recv_ms"]) if st["recv_ms"] else None,
    }
    if snap and isinstance(snap.get("ts"), (int, float)):
        out["snapshotAgeMs"] = max(0, now - snap["ts"])
    else:
        out["snapshotAgeMs"] = None
    return out


def _build_base_payload():
    return {
        "type": "state",
        "ts": now_ms(),
        "readonly": True,
        "monsvrUrl": MONSVR_URL,
        "strategies": [_strategy_payload(label) for label, _, _ in BRIDGES],
        "yaml": yaml_cache,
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
        # fail-closed：非回环监听无 token 拒绝启动，绝不做 warn 后继续裸奔
        raise RuntimeError(
            f"refusing to bind non-loopback {LISTEN_HOST}:{LISTEN_PORT} without WTFUTU_UI_TOKEN")

    tasks = []
    clients_obj = []
    for label, host, port in BRIDGES:
        c = FutuUiClient(host, port, lambda fr, lb=label: _on_bridge_frame(lb, fr),
                         lambda st, lb=label: _on_bridge_status(lb, st), token=BRIDGE_TOKEN)
        clients_obj.append(c)
        tasks.append(asyncio.create_task(c.connect()))
    tasks.append(asyncio.create_task(_yaml_refresh_loop()))
    tasks.append(asyncio.create_task(_broadcaster_loop()))
    logger.info("FutuConsole middleware started: bridges=%s listen=%s:%s token_set=%s",
                BRIDGES_SPEC, LISTEN_HOST, LISTEN_PORT, bool(UI_TOKEN))
    try:
        yield
    finally:
        for t in tasks:
            t.cancel()
        for c in clients_obj:
            await c.stop()
        for t in tasks:
            try:
                await t
            except (asyncio.CancelledError, Exception):  # noqa: BLE001
                pass


app = FastAPI(title="FutuConsole P1-Lite (readonly)", lifespan=lifespan)

TOKEN_COOKIE = "wtfutu_ui"


@app.middleware("http")
async def _token_guard(request: Request, call_next):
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


WEB_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "web")
app.mount("/static", StaticFiles(directory=WEB_DIR), name="static")


@app.get("/")
async def index():
    return FileResponse(os.path.join(WEB_DIR, "index.html"))


@app.get("/app.js")
async def web_app_js():
    return FileResponse(os.path.join(WEB_DIR, "app.js"))


@app.get("/styles.css")
async def web_styles_css():
    return FileResponse(os.path.join(WEB_DIR, "styles.css"))
