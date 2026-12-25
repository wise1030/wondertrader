"""Asyncio JSON Lines TCP client for the futures FutuUiBridge (loopback only).

支持：
- 严格按 `hello.auth_required` 决定是否在收到 hello 后发送查看 token `auth`（免密桥即使本地 token 非空也不发 auth）；
- 独立写口令 `admin_auth`（断线重连自动重做两级认证；必须等查看认证就绪后再发 admin_auth）；
- writer 角色（role="writer" / want_market_data=False）在 auth/admin_auth 中声明不订阅行情，
  C++ 桥只向其推送 param_state / param_ack / admin_authed 等控制帧；
- authed/admin_authed 后不立即发多余 `get_params`（桥已主动推 param_state）；monitor 若 2s 内未收到
  桥推来的 `param_state` 才兜底拉取一次，收到 `param_state` 即取消兜底定时器；
- 热参命令 `call_cmd`：`cmd_seq` 由客户端统一单调分配防碰撞，`cmd_seq -> asyncio.Future`
  关联 `param_ack` 并带超时等待；
- 连接断开时立即失败全部未完成的 Future，绝不把已断连请求挂到超时。
"""
import asyncio
import json
import logging

logger = logging.getLogger("FutuUiClient")

# 命令已入桥队列后断连/超时：命令可能已在策略侧生效，提示操作员先核对 version 再决定重试/Undo
DISCONNECT_UNCERTAIN_HINT = "命令可能已生效，重试或 Undo 前请先查询最新 version"


class FutuUiClient:
    """Connects to one strategy's FutuUiBridge and forwards parsed frames.

    on_frame(frame: dict) -> None  (invoked on the asyncio event loop thread)
    on_status(status: str) -> None ("connecting" / "connected" / "disconnected" / "auth_failed")
    """

    def __init__(self, host: str, port: int, on_frame, on_status=None,
                 token: str = "", admin_token: str = "",
                 role: str = "monitor", want_market_data=None):
        self.host = host
        self.port = port
        self.on_frame = on_frame
        self.on_status = on_status
        self.token = token or ""
        self.admin_token = admin_token or ""
        self.role = role or "monitor"
        self.want_market_data = (self.role != "writer") if want_market_data is None else bool(want_market_data)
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
        self._param_state_count = 0
        self._gp_fallback_task: asyncio.Task | None = None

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

    def _role_fields(self) -> dict:
        return {"role": self.role, "want_market_data": self.want_market_data}

    async def _send_admin_auth_if_ready(self):
        # 必须等 read token 认证通过（self.ready=True）后再发 admin_auth：桥的 !authed 分支只接受 auth，
        # 提前发送会被当认证失败直接断开连接！
        if not self.admin_token or not self.connected or not self.ready or self.admin_ready:
            return
        if self.auth_failed:
            return
        msg = {"cmd": "admin_auth", "token": self.admin_token}
        msg.update(self._role_fields())
        await self.send(msg)

    def _cancel_gp_fallback(self):
        t = self._gp_fallback_task
        self._gp_fallback_task = None
        if t is not None and not t.done():
            t.cancel()

    def _schedule_gp_fallback(self, delay: float = 2.0):
        # 仅行情订阅（monitor）连接需要主动兜底拉 param_state；writer 只收桥主动推的 param_state，不拉 params
        if not self.want_market_data:
            return
        self._cancel_gp_fallback()
        self._gp_fallback_task = asyncio.create_task(self._gp_fallback_after(delay))

    async def _gp_fallback_after(self, delay: float):
        try:
            await asyncio.sleep(delay)
            if self._stopping or not self.connected or not self.ready or self._status == "auth_failed":
                return
            # 若期间已收到任何 param_state（兜底定时器正常也会因收到 param_state 被取消），不再多发 get_params
            await self.send({"cmd": "get_params"})
        except asyncio.CancelledError:
            pass
        finally:
            if asyncio.current_task() is self._gp_fallback_task:
                self._gp_fallback_task = None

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
                self._cancel_gp_fallback()
                backoff = 1.0
                logger.info("Connected to FutuUiBridge %s:%s", self.host, self.port)
                # 不在读 hello 前抢发 auth：先读桥 hello.auth_required 再决定是否认证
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
                        if ftype == "param_state":
                            self._param_state_count += 1
                            # 桥已主动推 param_state：取消未触发的 2s 兜底 get_params
                            self._cancel_gp_fallback()
                        if ftype == "hello":
                            self.hello = frame
                            if not frame.get("auth_required"):
                                # 免密桥：即使本地 token 非空也不发 auth，直接就绪
                                self.ready = True
                                if self._status != "auth_failed":
                                    self._set_status("connected")
                                await self._send_admin_auth_if_ready()
                                self._schedule_gp_fallback(2.0)
                            elif self.token:
                                self._auth_sent = True
                                msg = {"cmd": "auth", "token": self.token}
                                msg.update(self._role_fields())
                                await self.send(msg)
                            else:
                                logger.error("Bridge %s:%s requires auth (auth_required=true) but no token configured",
                                             self.host, self.port)
                                self.auth_failed = True
                                self.ready = False
                                self._set_status("auth_failed")
                        elif ftype == "authed":
                            if frame.get("ok"):
                                self.auth_failed = False
                                self.ready = True
                                self._set_status("connected")
                                await self._send_admin_auth_if_ready()
                                self._schedule_gp_fallback(2.0)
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
                    self._cancel_gp_fallback()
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
                    "message": f"bridge {self.host}:{self.port} not connected/ready（未发送命令）", "cmd_seq": seq}

        loop = asyncio.get_running_loop()
        fut = loop.create_future()
        self._pending_acks[seq] = fut
        ok = await self.send(msg)
        if not ok:
            self._pending_acks.pop(seq, None)
            return {"ok": False, "code": "bridge_disconnected",
                    "message": f"failed to write command to bridge socket；{DISCONNECT_UNCERTAIN_HINT}", "cmd_seq": seq}
        try:
            return await asyncio.wait_for(fut, timeout=timeout)
        except asyncio.TimeoutError:
            self._pending_acks.pop(seq, None)
            return {"ok": False, "code": "ack_timeout",
                    "message": (f"strategy ack timeout after {timeout}s；{DISCONNECT_UNCERTAIN_HINT}"),
                    "cmd_seq": seq}
        except ConnectionError as exc:
            self._pending_acks.pop(seq, None)
            return {"ok": False, "code": "bridge_disconnected",
                    "message": f"{exc}；{DISCONNECT_UNCERTAIN_HINT}", "cmd_seq": seq}
        except asyncio.CancelledError:
            self._pending_acks.pop(seq, None)
            if not fut.done():
                fut.cancel()
            raise

    async def stop(self):
        self._stopping = True
        self._cancel_gp_fallback()
        self._set_status("disconnected")
        self._fail_all_pending(ConnectionError("client stopping"))
        try:
            if self._writer:
                self._writer.close()
        except Exception:
            pass
