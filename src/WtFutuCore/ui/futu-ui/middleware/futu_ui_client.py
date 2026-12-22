"""Asyncio JSON Lines TCP client for the futures FutuUiBridge (loopback only)."""
import asyncio
import json
import logging

logger = logging.getLogger("FutuUiClient")


class FutuUiClient:
    """Connects to one strategy's FutuUiBridge and forwards parsed frames.

    on_frame(frame: dict) -> None  (invoked on the asyncio event loop thread)
    on_status(status: str) -> None ("connecting" / "connected" / "disconnected" / "auth_failed")
    """

    def __init__(self, host: str, port: int, on_frame, on_status=None, token: str = ""):
        self.host = host
        self.port = port
        self.on_frame = on_frame
        self.on_status = on_status
        self.token = token or ""
        self._writer: asyncio.StreamWriter | None = None
        self._stopping = False
        self.connected = False
        self.ready = False
        self.auth_failed = False
        self._status = "disconnected"

    def _set_status(self, status: str):
        if status == self._status:
            return
        self._status = status
        if self.on_status:
            try:
                self.on_status(status)
            except Exception:
                logger.exception("on_status callback failed")

    def _safe_frame(self, frame: dict):
        try:
            self.on_frame(frame)
        except Exception:
            logger.exception("on_frame failed")

    async def connect(self):
        backoff = 1.0
        while not self._stopping:
            try:
                if not self.auth_failed:
                    self._set_status("connecting")
                self._reader, self._writer = await asyncio.open_connection(
                    self.host, self.port, limit=4 * 1024 * 1024
                )
                self.connected = True
                self.ready = False
                backoff = 1.0
                logger.info("Connected to FutuUiBridge %s:%s", self.host, self.port)
                if self.token:
                    await self.send({"cmd": "auth", "token": self.token})
                try:
                    async for raw in self._reader:
                        line = raw.decode("utf-8", errors="replace").strip()
                        if not line:
                            continue
                        try:
                            frame = json.loads(line)
                        except json.JSONDecodeError:
                            logger.warning("Dropping non-JSON line from %s:%s", self.host, self.port)
                            continue
                        ftype = frame.get("type")
                        if ftype == "hello":
                            self.ready = (not frame.get("auth_required")) or self.ready
                            if not frame.get("auth_required"):
                                self._set_status("connected")
                        elif ftype == "authed":
                            if frame.get("ok"):
                                self.auth_failed = False
                                self.ready = True
                                self._set_status("connected")
                            else:
                                self.auth_failed = True
                                self.ready = False
                                self._set_status("auth_failed")
                        self._safe_frame(frame)
                finally:
                    self.connected = False
                    self.ready = False
                    try:
                        if self._writer:
                            self._writer.close()
                    except Exception:
                        pass
                    if not self.auth_failed:
                        self._set_status("disconnected")
                    logger.warning("FutuUiBridge %s:%s connection lost (auth_failed=%s)", self.host, self.port, self.auth_failed)
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                self._set_status("disconnected")
                logger.warning("FutuUiBridge connect failed %s:%s: %s", self.host, self.port, exc)
            if not self._stopping:
                if self.auth_failed:
                    # 口令错误时固定 30s 慢探一次（运维改 token 后无需重启中间件即可自动恢复），
                    # 避免每 1~2s 刷断连日志与反复覆盖 UI 状态灯
                    backoff = 30.0
                await asyncio.sleep(backoff)
                backoff = min(backoff * 2.0, 30.0)

    async def send(self, obj: dict):
        if not self._writer or not self.connected:
            return
        try:
            self._writer.write(json.dumps(obj).encode("utf-8") + b"\n")
            await self._writer.drain()
        except Exception as exc:
            logger.warning("send failed: %s", exc)

    async def stop(self):
        self._stopping = True
        self._set_status("disconnected")
        try:
            if self._writer:
                self._writer.close()
        except Exception:
            pass
