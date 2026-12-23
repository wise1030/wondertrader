"""Asyncio JSON Lines TCP client for the futures FutuUiBridge (loopback only).

支持：
- 查看 token `auth` 与独立写口令 `admin_auth`（断线重连自动重做两级认证）；
- 热参命令 `call_cmd`：`cmdSeq` 由客户端统一单调分配防碰撞，`cmd_seq -> asyncio.Future`
  关联 `param_ack` 并带超时等待（借鉴 WtOptionCore 实盘验证闭环）；
- 连接断开时立即失败全部未完成的 Future，绝不把已断连请求挂到超时；
- `param_state` 等业务帧照常回调 on_frame 供缓存与广播。
"""
import asyncio
import json
import logging

logger = logging.getLogger("FutuUiClient")


class FutuUiClient:
    """Connects to one strategy's FutuUiBridge and forwards parsed frames.

    on_frame(frame: dict) -> None  (invoked on the asyncio event loop thread)
    on_status(status: str) -> None ("connecting" / "connected" / "disconnected" / "auth_failed")
    """

    def __init__(self, host: str, port: int, on_frame, on_status=None,
                 token: str = "", admin_token: str = ""):
        self.host = host
        self.port = port
        self.on_frame = on_frame
        self.on_status = on_status
        self.token = token or ""
        self.admin_token = admin_token or ""
        self._reader: asyncio.StreamReader | None = None
        self._writer: asyncio.StreamWriter | None = None
        self._stopping = False
        self.connected = False
        self.ready = False
        self.admin_ready = False
        self.auth_failed = False
        self.admin_auth_failed = False
        self.admin_last_code = ""
        self.admin_last_msg = ""
        self.hello = None
        self._status = "disconnected"
        self._next_cmd_seq = 0
        self._pending_acks: dict[int, asyncio.Future] = {}
        self._auth_sent = False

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

    def _fail_all_pending(self, exc: Exception):
        pending = list(self._pending_acks.values())
        self._pending_acks.clear()
        for fut in pending:
            if not fut.done():
                fut.set_exception(exc)

    async def _send_admin_auth_if_ready(self):
        # 必须等 read token 认证通过（self.ready=True）后再发 admin_auth：桥的 !authed 分支只接受 auth，
        # 提前发送会被当认证失败直接断开连接！
        if not self.admin_token or not self.connected or not self.ready or self.admin_ready:
            return
        if self.auth_failed:
            return
        await self.send({"cmd": "admin_auth", "token": self.admin_token})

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
                self.admin_ready = False
                self.admin_auth_failed = False
                self.hello = None
                self._auth_sent = False
                backoff = 1.0
                logger.info("Connected to FutuUiBridge %s:%s", self.host, self.port)
                if self.token:
                    self._auth_sent = True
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
                        if not isinstance(frame, dict):
                            continue
                        ftype = frame.get("type")
                        if ftype == "param_ack":
                            seq = frame.get("cmd_seq")
                            if isinstance(seq, int) and seq in self._pending_acks:
                                fut = self._pending_acks.pop(seq)
                                if not fut.done():
                                    fut.set_result(frame)
                            # 同时回调（可用于链路诊断），不影响 Future 关联
                        if ftype == "hello":
                            self.hello = frame
                            if not frame.get("auth_required"):
                                self.ready = True
                                if self._status != "auth_failed":
                                    self._set_status("connected")
                                await self.send({"cmd": "get_params"})
                                await self._send_admin_auth_if_ready()
                        elif ftype == "authed":
                            if frame.get("ok"):
                                self.auth_failed = False
                                self.ready = True
                                self._set_status("connected")
                                await self.send({"cmd": "get_params"})
                                await self._send_admin_auth_if_ready()
                            else:
                                self.auth_failed = True
                                self.ready = False
                                self.admin_ready = False
                                self._set_status("auth_failed")
                        elif ftype == "admin_authed":
                            if frame.get("ok"):
                                self.admin_ready = True
                                self.admin_auth_failed = False
                                self.admin_last_code = "ok"
                                self.admin_last_msg = ""
                                logger.info("Bridge %s:%s admin_auth OK (hot param write ready)", self.host, self.port)
                            else:
                                self.admin_ready = False
                                code = frame.get("code") or "unknown"
                                self.admin_last_code = code
                                self.admin_last_msg = str(frame.get("msg") or frame.get("message") or "")
                                if code == "bad_token":
                                    self.admin_auth_failed = True
                                if code == "control_disabled":
                                    logger.info("Bridge %s:%s param control disabled on strategy", self.host, self.port)
                                else:
                                    logger.warning("Bridge %s:%s admin_auth failed: %s %s",
                                                   self.host, self.port, code, frame.get("msg") or frame.get("message"))
                        self._safe_frame(frame)
                finally:
                    self.connected = False
                    self.ready = False
                    self.admin_ready = False
                    self.hello = None
                    self._fail_all_pending(ConnectionError(f"FutuUiBridge {self.host}:{self.port} connection lost"))
                    try:
                        if self._writer:
                            self._writer.close()
                    except Exception:
                        pass
                    if not self.auth_failed:
                        self._set_status("disconnected")
                    logger.warning("FutuUiBridge %s:%s connection lost (auth_failed=%s)",
                                   self.host, self.port, self.auth_failed)
            except asyncio.CancelledError:
                self.connected = False
                self.ready = False
                self.admin_ready = False
                self._fail_all_pending(ConnectionError("FutuUiClient cancelled"))
                raise
            except Exception as exc:
                self.connected = False
                self.admin_ready = False
                self._fail_all_pending(ConnectionError(f"connect error: {exc}"))
                self._set_status("disconnected")
                logger.warning("FutuUiBridge connect failed %s:%s: %s", self.host, self.port, exc)
            if not self._stopping:
                if self.auth_failed or self.admin_auth_failed:
                    # 查看口令或写口令错误时固定 30s 慢探一次，避免频繁建连/断连刷日志
                    backoff = 30.0
                await asyncio.sleep(backoff)
                backoff = min(backoff * 2.0, 30.0)

    async def send(self, obj: dict) -> bool:
        if not self._writer or not self.connected:
            return False
        try:
            self._writer.write(json.dumps(obj, allow_nan=False).encode("utf-8") + b"\n")
            await self._writer.drain()
            return True
        except (ValueError, TypeError) as exc:
            logger.warning("send refused non-JSON-finite payload: %s", exc)
            return False
        except Exception as exc:
            logger.warning("send failed: %s", exc)
            return False

    async def call_cmd(self, obj: dict, timeout: float = 3.5) -> dict:
        """发送热参命令并同步等待策略 param_ack（cmd_seq 关联）。返回解析后的回执 dict。

        绝不修改调用方原 dict；失败时返回 ok=False + code 的标准 dict，不抛异常给上层。
        """
        seq = self._next_cmd_seq + 1
        self._next_cmd_seq = seq
        msg = dict(obj)
        msg["cmd_seq"] = seq

        if not self.connected or not self.ready:
            return {"ok": False, "code": "bridge_disconnected",
                    "message": f"bridge {self.host}:{self.port} not connected/ready", "cmd_seq": seq}

        loop = asyncio.get_running_loop()
        fut = loop.create_future()
        self._pending_acks[seq] = fut
        ok = await self.send(msg)
        if not ok:
            self._pending_acks.pop(seq, None)
            return {"ok": False, "code": "bridge_disconnected",
                    "message": "failed to write command to bridge socket", "cmd_seq": seq}
        try:
            return await asyncio.wait_for(fut, timeout=timeout)
        except asyncio.TimeoutError:
            self._pending_acks.pop(seq, None)
            return {"ok": False, "code": "ack_timeout",
                    "message": (f"strategy ack timeout after {timeout}s; if command was queued it may still execute — "
                                "please check current param version before retrying"),
                    "cmd_seq": seq}
        except ConnectionError as exc:
            self._pending_acks.pop(seq, None)
            return {"ok": False, "code": "bridge_disconnected", "message": str(exc), "cmd_seq": seq}
        except asyncio.CancelledError:
            self._pending_acks.pop(seq, None)
            if not fut.done():
                fut.cancel()
            raise

    async def stop(self):
        self._stopping = True
        self._set_status("disconnected")
        self._fail_all_pending(ConnectionError("client stopping"))
        try:
            if self._writer:
                self._writer.close()
        except Exception:
            pass
