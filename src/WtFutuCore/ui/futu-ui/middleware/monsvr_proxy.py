"""Sub-path reverse proxy mount for FutuConsole on an existing FastAPI app.

用途：当腾讯云安全组未放行 FutuConsole 自有端口（如 8003）时，把只读面板挂载到
已经对外放行的期货 MonSvr 端口（8080）的 `/futu` 前缀下，避免额外开放云安全组端口。
上游 FutuConsole middleware 仍只监听回环或自有 token 保护，鉴权与 cookie 原样透传。

- HTTP GET（HTML/JS/CSS/JSON API）经 httpx 转发；后端 302 跳转的相对 Location 自动加 `/futu` 前缀；
- WebSocket `/futu/ws` 双向异步转发（透传 Cookie 头供上游 token 校验）；
- 不改动宿主 FastAPI 任何既有路由、中间件或登录逻辑。
"""
import asyncio
import logging

import httpx
import websockets
from fastapi import Request, WebSocket
from fastapi.responses import RedirectResponse, Response

logger = logging.getLogger("FutuConsoleProxy")

_HOP_HEADERS = {
    "connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
    "te", "trailers", "transfer-encoding", "upgrade", "content-length",
    "content-encoding", "host",
}


def attach_futu_console_proxy(app, upstream_base: str = "http://127.0.0.1:8003",
                              prefix: str = "/futu", ws_upstream: str | None = None):
    """Mount GET/WS reverse proxy under `prefix` onto an existing FastAPI `app`."""
    base_http = upstream_base.rstrip("/")
    if ws_upstream is None:
        ws_upstream = (base_http.replace("https://", "wss://").replace("http://", "ws://")) + "/ws"
    prefix = prefix.rstrip("/")

    # 【安全铁律】绝不可共享长驻 httpx.AsyncClient：其内部 cookie jar 会把某个用户 302 种下的
    # token cookie 保存下来并在后续请求自动携带，导致无 cookie 用户绕过鉴权（2026-12-23 实测踩坑）。
    # 每个请求使用全新独立 AsyncClient（独立空 cookie jar），物理杜绝跨用户凭证串用；回环建连开销 <1ms 可忽略。
    def _new_client() -> httpx.AsyncClient:
        return httpx.AsyncClient(timeout=httpx.Timeout(10.0, connect=3.0),
                                 follow_redirects=False, cookies=httpx.Cookies())

    async def _forward_get(request: Request, path: str):
        clean_path = path.lstrip("/")
        url = f"{base_http}/{clean_path}" if clean_path else f"{base_http}/"
        q = request.url.query
        if q:
            url = f"{url}?{q}"

        fwd_headers = {}
        ck = request.headers.get("cookie")
        if ck:
            fwd_headers["cookie"] = ck
        fwd_headers["accept-encoding"] = "identity"

        try:
            async with _new_client() as c:
                r = await c.get(url, headers=fwd_headers, cookies=httpx.Cookies())
        except Exception as exc:  # noqa: BLE001
            logger.warning("upstream GET %s failed: %s", url, exc)
            return Response(content=f"futu-ui upstream unavailable: {exc}".encode(),
                            status_code=502, media_type="text/plain")

        out_headers = {}
        ct = r.headers.get("content-type")
        if ct:
            out_headers["content-type"] = ct
        cc = r.headers.get("cache-control")
        if cc:
            out_headers["cache-control"] = cc
        loc = r.headers.get("location")
        if loc:
            # 后端 302 跳回根路径 '/' 或子路径时，重写回前缀下（防止跳到 MonSvr '/'）
            if loc.startswith("/") and not loc.startswith(prefix + "/") and loc != prefix:
                loc = prefix + loc
            out_headers["location"] = loc

        resp = Response(content=r.content, status_code=r.status_code, headers=out_headers)
        for sc in r.headers.get_list("set-cookie"):
            resp.headers.append("set-cookie", sc)
        return resp

    # 精确 /futu -> /futu/（保留 ?token=... 查询串，使后端种 cookie 后 302 到 /futu/ 仍带完整前缀）
    @app.get(prefix, include_in_schema=False)
    async def futu_root_no_slash(request: Request):
        q = request.url.query
        target = prefix + "/" + ("?" + q if q else "")
        return RedirectResponse(url=target, status_code=307)

    @app.get(prefix + "/", include_in_schema=False)
    async def futu_root(request: Request):
        return await _forward_get(request, "")

    @app.get(prefix + "/{path:path}", include_in_schema=False)
    async def futu_sub(request: Request, path: str):
        return await _forward_get(request, path)

    @app.websocket(prefix + "/ws")
    async def futu_ws_proxy(websocket: WebSocket):
        await websocket.accept()
        up = None
        try:
            extra = {}
            ck = websocket.headers.get("cookie")
            if ck:
                extra["Cookie"] = ck
            up = await websockets.connect(ws_upstream, additional_headers=extra, open_timeout=5)
        except Exception as exc:  # noqa: BLE001
            logger.warning("futu ws upstream connect failed: %s", exc)
            try:
                await websocket.close(code=1013)
            except Exception:  # noqa: BLE001
                pass
            return

        async def c2u():
            try:
                while True:
                    msg = await websocket.receive_text()
                    await up.send(msg)
            except Exception:  # noqa: BLE001
                pass

        async def u2c():
            try:
                async for msg in up:
                    if isinstance(msg, bytes):
                        msg = msg.decode("utf-8", errors="replace")
                    await websocket.send_text(msg)
            except Exception:  # noqa: BLE001
                pass

        t1 = asyncio.create_task(c2u())
        t2 = asyncio.create_task(u2c())
        try:
            await asyncio.wait({t1, t2}, return_when=asyncio.FIRST_COMPLETED)
        finally:
            for t in (t1, t2):
                t.cancel()
            for t in (t1, t2):
                try:
                    await t
                except (asyncio.CancelledError, Exception):  # noqa: BLE001
                    pass
            try:
                await up.close()
            except Exception:  # noqa: BLE001
                pass
            try:
                await websocket.close()
            except Exception:  # noqa: BLE001
                pass

    logger.info("FutuConsole reverse proxy mounted: %s -> %s", prefix, base_http)
