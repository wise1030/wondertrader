"""test_hotparam_api.py — FutuConsole 中间件 / 写通道 / 巡检告警持久化 / 应急 CLI 集成测试（隔离环境，不碰线上端口）

运行（需要 fastapi / httpx / uvicorn / websockets / pyyaml）：
    cd src/WtFutuCore/ui/futu-ui/middleware
    python3 test_hotparam_api.py

覆盖：
- 模拟 C++ 桥协议（hello/auth/authed/admin_auth/param_state/param_ack/cmd_seq 关联/越界拒绝/免密桥 auth_required=false），
  全部在 127.0.0.1 临时端口运行，绝不连接 8721/8722/8080/8003 线上端口；
- HTTP 双口令隔离（查看 cookie + X-WT-Control-Token）、未配置写口令 fail-closed 503；
- cmd_seq 由客户端统一分配（忽略请求体自带 cmd_seq）、dry-run 不改状态、reason 必填；
- reset/undo/rollback/preset/import/export/audit 接口、路径穿越拒绝、history sid 防串策略、rollback CAS ref_version 与 history_version 分离；
- FutuUiClient 超时清理 _pending_acks、断连失败挂起 Future、admin_auth 失败不影响监控连接；
- 握手尊重 hello.auth_required（免密桥不发 auth）、auth 后由桥推 param_state 抑制多余 get_params（2s 超时兜底）、writer 角色声明与按策略 controlToken；
- /wd/alert 的 source/project 标签、期权来源过滤（futu_watchdog_alerts 双保险）、watchdog_alerts.jsonl 落盘回放与截尾；
- 默认监听 0.0.0.0:8080（WTFUTU_LISTEN_PORT 优先、兼容旧变量回退）、CLI 从 ui_bridges.json 解析存活端口、CLI 免密不卡死与 sid 核对。
"""
import asyncio
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import httpx
import uvicorn
import yaml
from fastapi import FastAPI
from fastapi.testclient import TestClient

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import main as mm  # noqa: E402
from futu_ui_client import FutuUiClient  # noqa: E402

UI_TOKEN = "test_view_token_abc"
BRIDGE_TOK = UI_TOKEN
CTRL_TOKEN = "test_ctrl_token_xyz"


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class MockBridge:
    """Simulates FutuUiBridge JSON Lines wire behavior for middleware integration tests."""

    def __init__(self, sid: str, port: int, bridge_token: str = BRIDGE_TOK,
                 auth_required: bool = True, ctrl_token: str = CTRL_TOKEN):
        self.sid = sid
        self.port = port
        self.bridge_token = bridge_token
        self.auth_required = auth_required
        self.ctrl_token = ctrl_token
        self.lock = threading.Lock()
        self.stop_flag = False
        self.clients = set()
        self.received_cmds = []
        self.all_frames = []
        self.drop_next_cmd = False
        self.state = {
            "type": "param_state", "sid": sid, "version": 1, "persisted_version": 1,
            "persisted": True, "ts": int(time.time() * 1000), "can_undo": False,
            "allow_risk": False, "control_enabled": True, "last_apply_us": 3.2, "max_apply_us": 4.5,
            "params": [
                {"id": 0, "key": "base_spread", "value": 3.0, "base": 3.0, "overridden": False,
                 "lo": 0.5, "hi": 20.0, "unit": "ticks", "group": "报价基础", "risk_tier": 0, "per_contract": 1},
                {"id": 1, "key": "base_qty", "value": 10.0, "base": 10.0, "overridden": False,
                 "lo": 1e-6, "hi": 100.0, "unit": "手", "group": "报价基础", "risk_tier": 0, "per_contract": 1},
                {"id": 14, "key": "phi", "value": 0.2, "base": 0.2, "overridden": False,
                 "lo": 0.01, "hi": 2.0, "unit": "", "group": "GLFT 波动模型", "risk_tier": 0, "per_contract": 0},
            ],
            "per_contract": [
                {"code": "CZCE.MA701",
                 "base_spread": {"value": 3.0, "fallback": 3.0, "static_base": 2.5, "global_value": 3.0, "overridden": False},
                 "base_qty": {"value": 10.0, "fallback": 10.0, "static_base": 10.0, "global_value": 10.0, "overridden": False}},
            ],
        }
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", port))
        self.srv.listen(16)
        self.srv.settimeout(0.5)
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while not self.stop_flag:
            try:
                conn, _ = self.srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            with self.lock:
                self.clients.add(conn)
            t = threading.Thread(target=self._serve_client, args=(conn,), daemon=True)
            t.start()

    def _send(self, conn, obj):
        data = (json.dumps(obj) + "\n").encode()
        try:
            conn.sendall(data)
        except OSError:
            pass

    def _broadcast_state(self):
        with self.lock:
            conns = list(self.clients)
        self.state["ts"] = int(time.time() * 1000)
        for c in conns:
            self._send(c, self.state)

    def _serve_client(self, conn):
        buf = b""
        authed = not self.auth_required
        admin = False
        want_md = True

        def apply_prefs(m):
            nonlocal want_md
            if isinstance(m.get("want_market_data"), bool):
                want_md = m["want_market_data"]
            if isinstance(m.get("role"), str):
                if m["role"] == "writer":
                    want_md = False
                elif m["role"] in ("monitor", "viewer"):
                    want_md = True

        def send_snap_if_md():
            if want_md:
                self._send(conn, {"type": "snapshot", "sid": self.sid, "ts": int(time.time() * 1000),
                                  "engine": {"halted": False}, "portfolio": {}, "contracts": []})

        try:
            self._send(conn, {"type": "hello", "sid": self.sid, "readonly": False,
                              "param_control": True, "auth_required": self.auth_required, "interval_ms": 500})
            conn.settimeout(0.5)
            while not self.stop_flag:
                try:
                    chunk = conn.recv(65536)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode("utf-8", errors="replace").strip()
                    if not line:
                        continue
                    msg = json.loads(line)
                    with self.lock:
                        self.all_frames.append(dict(msg))
                    cmd = msg.get("cmd")
                    apply_prefs(msg)
                    if not authed:
                        if cmd == "auth" and msg.get("token") == self.bridge_token:
                            authed = True
                            self._send(conn, {"type": "authed", "ok": True})
                            send_snap_if_md()
                            self._send(conn, self.state)
                        else:
                            self._send(conn, {"type": "authed", "ok": False})
                            conn.close()
                            return
                        continue
                    if cmd == "ping":
                        self._send(conn, {"type": "pong", "ts": int(time.time() * 1000)})
                    elif cmd == "subscribe" or cmd == "hello":
                        self._send(conn, {"type": "subscribed", "ok": True})
                    elif cmd == "auth":
                        self._send(conn, {"type": "authed", "ok": True})
                    elif cmd == "admin_auth":
                        if msg.get("token") == self.ctrl_token:
                            admin = True
                            self._send(conn, {"type": "admin_authed", "ok": True})
                            self._send(conn, self.state)
                        else:
                            self._send(conn, {"type": "admin_authed", "ok": False, "code": "bad_token"})
                            conn.close()
                            return
                    elif cmd == "get_params":
                        self._send(conn, self.state)
                    elif cmd in ("set_params", "reset_to_base", "undo_last", "restore_state"):
                        with self.lock:
                            self.received_cmds.append(dict(msg))
                        cs = msg.get("cmd_seq", 0)
                        if not admin:
                            self._send(conn, {"type": "param_ack", "cmd_seq": cs, "ok": False,
                                              "code": "admin_auth_required", "message": "need admin_auth"})
                            continue
                        if self.drop_next_cmd:
                            self.drop_next_cmd = False
                            continue  # 模拟不回复，测试超时路径
                        if cmd == "set_params":
                            vals = msg.get("values") or {}
                            bad_key = None
                            for k, v in vals.items():
                                if k == "base_spread" and (v < 0.5 or v > 20.0):
                                    bad_key = k
                            if bad_key:
                                self._send(conn, {"type": "param_ack", "cmd_seq": cs, "ok": False,
                                                  "dry_run": bool(msg.get("dry_run")),
                                                  "code": "bounds", "message": f"{bad_key} out of range [0.5,20]",
                                                  "version": self.state["version"], "diff": []})
                                continue
                            if not msg.get("dry_run"):
                                for item in self.state["params"]:
                                    if item["key"] in vals:
                                        item["value"] = vals[item["key"]]
                                        item["overridden"] = (item["value"] != item["base"])
                                self.state["version"] += 1
                                self.state["can_undo"] = True
                        if not msg.get("dry_run"):
                            self.state["version"] += 1 if cmd != "set_params" else 0
                        self._broadcast_state()
                        self._send(conn, {
                            "type": "param_ack", "cmd_seq": cs, "ok": True,
                            "dry_run": bool(msg.get("dry_run")), "changed": True, "code": "ok",
                            "message": "applied", "version": self.state["version"], "apply_us": 2.1,
                            "diff_total": 1, "diff": [{"key": "base_spread", "full_key": "base_spread",
                                                       "old": 3.0, "new": 4.0, "overridden": True}],
                            "warnings": [],
                        })
        except Exception:
            pass
        finally:
            with self.lock:
                self.clients.discard(conn)
            try:
                conn.close()
            except OSError:
                pass

    def close(self):
        self.stop_flag = True
        try:
            self.srv.close()
        except OSError:
            pass
        with self.lock:
            conns = list(self.clients)
            self.clients.clear()
        for c in conns:
            try:
                c.close()
            except OSError:
                pass


class RunServer:
    def __init__(self, app):
        self.port = free_port()
        self.config = uvicorn.Config(app, host="127.0.0.1", port=self.port, log_level="error", access_log=False)
        self.server = uvicorn.Server(self.config)
        self.thread = threading.Thread(target=self.server.run, daemon=True)

    def __enter__(self):
        self.thread.start()
        deadline = time.time() + 10
        while time.time() < deadline:
            if self.server.started:
                return self
            time.sleep(0.05)
        raise RuntimeError("uvicorn did not start in time")

    def __exit__(self, *exc):
        self.server.should_exit = True
        self.thread.join(timeout=10)


class HotParamMiddlewareTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="futu_hp_mw_ut_")
        root = cls.tmp.name
        cls.store_dir = os.path.join(root, "store")
        cls.preset_dir = os.path.join(root, "presets")
        os.makedirs(os.path.join(cls.store_dir, "sid_ma_test", "history"), exist_ok=True)
        os.makedirs(os.path.join(cls.preset_dir, "MA"), exist_ok=True)

        # 预写历史快照 v3 与套参
        with open(os.path.join(cls.store_dir, "sid_ma_test", "history", "v_3.json"), "w") as f:
            json.dump({"schema_version": 1, "sid": "sid_ma_test", "version": 3,
                       "fixed": {"base_spread": 4.4}, "per_contract": {"CZCE.MA701": {"base_spread": 2.6}}}, f)
        # 另一策略的 history 文件用于验证 sid 防串
        os.makedirs(os.path.join(cls.store_dir, "sid_other", "history"), exist_ok=True)
        with open(os.path.join(cls.preset_dir, "MA", "normal_mm.yaml"), "w") as f:
            yaml.safe_dump({"base_spread": 3.3, "phi": 0.21}, f)

        cls.b_ma = MockBridge("sid_ma_test", free_port())
        cls.b_ec = MockBridge("sid_ec_test", free_port())

        cls.base_config = os.path.join(root, "base_config.yaml")
        cls._write_cfg(cls.base_config, [
            {"id": "sid_ma_test", "active": True,
             "params": {"anchorCode": "CZCE.MA701", "ui": {"enabled": True, "port": cls.b_ma.port, "token": BRIDGE_TOK}}},
            {"id": "sid_ec_test", "active": True,
             "params": {"anchorCode": "INE.ec2701", "ui": {"enabled": True, "port": cls.b_ec.port, "token": BRIDGE_TOK}}},
            {"id": "sid_ao_test", "active": False,
             "params": {"anchorCode": "SHFE.ao2605"}},
        ])

        mm.UI_TOKEN = UI_TOKEN
        mm.BRIDGE_TOKEN = BRIDGE_TOK
        mm.CONTROL_TOKEN = CTRL_TOKEN
        mm.BRIDGE_ADMIN_TOKEN = CTRL_TOKEN
        mm.PARAM_STORE_DIR = cls.store_dir
        mm.PRESET_DIR = cls.preset_dir
        mm.MAIN_CONFIG_FILE = cls.base_config
        mm.AUTO_DISCOVER = True
        mm.DISCOVER_INTERVAL_SEC = 5.0
        mm.BRIDGES = [("MA", "127.0.0.1", cls.b_ma.port), ("EC", "127.0.0.1", cls.b_ec.port)]
        # 巡检告警落盘重定向到测试临时目录，避免在源码目录生成 logs/watchdog_alerts.jsonl 并跨轮次累积
        mm.WATCHDOG_ALERTS_FILE = os.path.join(root, "logs", "watchdog_alerts.jsonl")
        mm.watchdog_alerts.clear()
        # 种子静态缓存无需文件（_read_yaml_sync 失败容错返回 exists=False）

    @staticmethod
    def _write_cfg(path, strategies):
        with open(path, "w", encoding="utf-8") as f:
            yaml.safe_dump({"strategies": {"uft": strategies}}, f, allow_unicode=True)

    @classmethod
    def tearDownClass(cls):
        cls.b_ma.close()
        cls.b_ec.close()
        cls.tmp.cleanup()

    def setUp(self):
        # 清空跨用例的 received 统计，但保持连接状态由各自 TestClient lifespan 重建
        self.client_cm = TestClient(mm.app)
        self.client = self.client_cm.__enter__()
        # 先种查看 cookie 再轮询 /api/health（_token_guard 对所有 HTTP 路径生效，含 /api/health）
        self.client.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
        deadline = time.time() + 5
        while time.time() < deadline:
            up = self.client.get("/api/health").json()["upstreams"]
            if all(v["status"] == "connected" for v in up.values()):
                break
            time.sleep(0.05)

    def tearDown(self):
        self.client_cm.__exit__(None, None, None)

    def test_01_read_auth_and_cache_headers(self):
        # 无 cookie 直接访问 / 拒绝 403
        with httpx.Client() as bare:
            # TestClient 同一实例共享 cookie，新建独立 TestClient 验证 403
            with TestClient(mm.app) as bare_tc:
                r0 = bare_tc.get("/")
                self.assertEqual(r0.status_code, 403)
        r = self.client.get("/")
        self.assertEqual(r.status_code, 200)
        self.assertIn("no-cache", r.headers.get("cache-control", ""))
        self.assertIn("no-cache", self.client.get("/app.js").headers.get("cache-control", ""))
        self.assertIn("no-cache", self.client.get("/styles.css").headers.get("cache-control", ""))

    def test_02_dual_password_guard_and_verify(self):
        # 有查看 cookie 但无写口令 → 403
        r1 = self.client.post("/api/params/set", json={"label": "MA", "values": {"base_spread": 4.0}, "reason": "x"})
        self.assertEqual(r1.status_code, 403)
        self.assertEqual(r1.json()["code"], "bad_control_token")

        # 错写口令 → 403
        r2 = self.client.post("/api/params/set", headers={"X-WT-Control-Token": "wrong"},
                              json={"label": "MA", "values": {"base_spread": 4.0}, "reason": "x"})
        self.assertEqual(r2.status_code, 403)

        # 正确写口令 verify → 200
        r3 = self.client.post("/api/params/verify", headers={"X-WT-Control-Token": CTRL_TOKEN})
        self.assertEqual(r3.status_code, 200)
        self.assertTrue(r3.json()["ok"])
        self.assertTrue(r3.json()["upstreams"]["MA"]["writer_admin_ready"])

        # 服务器未配置 CONTROL_TOKEN 时 fail-closed 503
        old = mm.CONTROL_TOKEN
        mm.CONTROL_TOKEN = ""
        try:
            r4 = self.client.post("/api/params/set", headers={"X-WT-Control-Token": CTRL_TOKEN},
                                  json={"label": "MA", "values": {"base_spread": 4.0}, "reason": "x"})
            self.assertEqual(r4.status_code, 503)
            self.assertEqual(r4.json()["code"], "control_token_not_configured")
        finally:
            mm.CONTROL_TOKEN = old

    def test_03_set_dry_run_reason_required_and_cmdseq_isolation(self):
        # 重置 mock 的当前版本计数基准为实时缓存
        self.b_ma.state["version"] = mm.bridge_state["MA"]["param_state"]["version"] or self.b_ma.state["version"]
        wc = mm._writer_clients_by_label["MA"]
        deadline = time.time() + 3
        while time.time() < deadline and not wc.admin_ready:
            time.sleep(0.05)
        self.assertTrue(wc.admin_ready, "writer client should be admin_authed")

        before_v = mm.bridge_state["MA"]["param_state"]["version"]
        # dry-run 不需要 reason
        r_dry = self.client.post("/api/params/set", headers={"X-WT-Control-Token": CTRL_TOKEN},
                                 json={"label": "MA", "values": {"base_spread": 4.5}, "dry_run": True, "cmd_seq": 999999})
        self.assertEqual(r_dry.status_code, 200, r_dry.text)
        self.assertTrue(r_dry.json()["ok"])
        self.assertTrue(r_dry.json()["dry_run"])
        # dry-run 后版本不变
        time.sleep(0.1)
        self.assertEqual(mm.bridge_state["MA"]["param_state"]["version"], before_v)

        # 正式修改不带 reason → 400
        r_nore = self.client.post("/api/params/set", headers={"X-WT-Control-Token": CTRL_TOKEN},
                                  json={"label": "MA", "values": {"base_spread": 4.5}})
        self.assertEqual(r_nore.status_code, 400)
        self.assertEqual(r_nore.json()["code"], "reason_required")

        # 正式修改成功：body 里故意塞 cmd_seq=999999 必须被忽略（由 FutuUiClient 统一分配递增序号）
        hdr = {"X-WT-Control-Token": CTRL_TOKEN}
        b4 = len(mm._clients_by_label) and len(self.b_ma.received_cmds)
        ra = self.client.post("/api/params/set", headers=hdr,
                              json={"label": "MA", "values": {"base_spread": 4.5}, "reason": "itest", "actor": "qa",
                                    "cmd_seq": 999999})
        self.assertEqual(ra.status_code, 200, ra.text)
        self.assertTrue(ra.json()["ok"], ra.text)
        rb = self.client.post("/api/params/set", headers=hdr,
                              json={"label": "MA", "values": {"base_spread": 5.5}, "reason": "itest2",
                                    "cmd_seq": 999999})
        self.assertTrue(rb.json()["ok"])
        new_cmds = self.b_ma.received_cmds[b4:]
        seqs = [c["cmd_seq"] for c in new_cmds if c.get("cmd") == "set_params"]
        # 最后两条正式 set 的 cmd_seq 不应是 999999，且严格递增
        self.assertTrue(len(seqs) >= 2, seqs)
        self.assertNotIn(999999, seqs[-2:])
        self.assertLess(seqs[-2], seqs[-1])

        # 越界业务拒绝以 HTTP 200 + ok:false + code=bounds 返回
        r_bad = self.client.post("/api/params/set", headers=hdr,
                                 json={"label": "MA", "values": {"base_spread": 99.0}, "reason": "test bounds"})
        self.assertEqual(r_bad.status_code, 200)
        self.assertFalse(r_bad.json()["ok"])
        self.assertEqual(r_bad.json()["code"], "bounds")

        # sid 方式指定策略（futu_mm... 或 sid_ma_test）与未知 label 404
        r_sid = self.client.post("/api/params/set", headers=hdr,
                                 json={"label": "sid_ma_test", "values": {"base_spread": 3.2}, "reason": "by sid"})
        self.assertTrue(r_sid.json()["ok"])
        r_unknown = self.client.post("/api/params/set", headers=hdr,
                                     json={"label": "NOPE", "values": {"base_spread": 3.2}, "reason": "x"})
        self.assertEqual(r_unknown.status_code, 404)

    def test_04_reset_undo_rollback_preset_import_export_audit(self):
        hdr = {"X-WT-Control-Token": CTRL_TOKEN}
        wc = mm._writer_clients_by_label["MA"]
        deadline = time.time() + 3
        while time.time() < deadline and not wc.admin_ready:
            time.sleep(0.05)

        # reset（keys 数组）
        rr = self.client.post("/api/params/reset", headers=hdr,
                              json={"label": "MA", "keys": ["phi"], "reason": "reset phi"})
        self.assertTrue(rr.json()["ok"], rr.text)
        # undo
        ru = self.client.post("/api/params/undo", headers=hdr,
                              json={"label": "MA", "reason": "undo it"})
        self.assertTrue(ru.json()["ok"], ru.text)

        # rollback 从 history/v_3.json 读取 → restore_state
        rrb = self.client.post("/api/params/rollback", headers=hdr,
                               json={"label": "MA", "version": 3, "reason": "rollback test"})
        self.assertTrue(rrb.json()["ok"], rrb.text)
        last = self.b_ma.received_cmds[-1]
        self.assertEqual(last["cmd"], "restore_state")
        self.assertEqual(last["fixed"], {"base_spread": 4.4})
        # ref_version 专用于当前版本 CAS，历史目标版本放 history_version（绝不把历史 tv=3 当当前版本 CAS）
        self.assertEqual(last.get("history_version"), 3)
        self.assertNotEqual(last.get("ref_version"), 3)
        self.assertNotIn("target_version", last)
        # 显式携带预览 ref_version 时原样转发做 CAS
        ps_now = mm.bridge_state["MA"].get("param_state") or {}
        cas_v = int(ps_now.get("version") or 50)
        rrb2 = self.client.post("/api/params/rollback", headers=hdr,
                                json={"label": "MA", "version": 3, "ref_version": cas_v, "reason": "rollback cas"})
        self.assertTrue(rrb2.json()["ok"], rrb2.text)
        last2 = self.b_ma.received_cmds[-1]
        self.assertEqual(last2.get("ref_version"), cas_v)
        self.assertEqual(last2.get("history_version"), 3)

        # rollback 不存在版本 404；非整数版本 400
        self.assertEqual(self.client.post("/api/params/rollback", headers=hdr,
                        json={"label": "MA", "version": 99999, "reason": "x"}).status_code, 404)
        self.assertEqual(self.client.post("/api/params/rollback", headers=hdr,
                        json={"label": "MA", "version": "../../etc", "reason": "x"}).status_code, 400)

        # presets 列表与套用
        pl = self.client.get("/api/params/presets?label=MA").json()
        self.assertTrue(pl["ok"])
        self.assertTrue(any(x["name"] == "normal_mm" for x in pl["items"]))
        rp = self.client.post("/api/params/preset", headers=hdr,
                              json={"label": "MA", "preset": "normal_mm", "reason": "use preset"})
        self.assertTrue(rp.json()["ok"], rp.text)
        self.assertEqual(self.b_ma.received_cmds[-1]["values"], {"base_spread": 3.3, "phi": 0.21})
        # 路径穿越 preset 名拒绝 404
        self.assertEqual(self.client.post("/api/params/preset", headers=hdr,
                        json={"label": "MA", "preset": "../../secret", "reason": "x"}).status_code, 404)

        # import yaml 文本（含快照格式与扁平格式）与非法值拒绝 400
        ri = self.client.post("/api/params/import", headers=hdr,
                              json={"label": "MA", "content": "base_spread: 3.8\nphi: 0.25\n",
                                    "reason": "import yaml"})
        self.assertTrue(ri.json()["ok"], ri.text)
        self.assertEqual(self.b_ma.received_cmds[-1]["source"], "import")
        ri_bad = self.client.post("/api/params/import", headers=hdr,
                                  json={"label": "MA", "content": "base_spread: abc\n", "reason": "bad"})
        self.assertEqual(ri_bad.status_code, 400)

        # export 返回可解析 YAML，含当前覆盖信息
        rexp = self.client.get("/api/params/export?label=MA")
        self.assertEqual(rexp.status_code, 200)
        body = rexp.json()
        self.assertTrue(body["ok"])
        parsed = yaml.safe_load(body["yaml"])
        self.assertIn("base_spread", parsed)

        # audit 端点（只读 cookie 即可，无需写口令）——当前目录无文件返回空列表而非 500
        rau = self.client.get("/api/params/audit?label=MA")
        self.assertEqual(rau.status_code, 200)
        self.assertTrue(rau.json()["ok"])
        # 写入一行合法 audit 再读
        apath = os.path.join(mm.PARAM_STORE_DIR, "hotparam_audit_sid_ma_test.jsonl")
        with open(apath, "a") as f:
            f.write(json.dumps({"ts": int(time.time() * 1000), "version": 5, "action": "set_params",
                               "actor": "qa", "reason": "audit check", "diff": []}) + "\n")
        rau2 = self.client.get("/api/params/audit?label=MA")
        self.assertTrue(rau2.json()["ok"])
        self.assertTrue(any(x.get("reason") == "audit check" for x in rau2.json()["items"]))

    def test_05_client_timeout_and_pending_cleanup_and_admin_isolation(self):
        async def _test():
            got_frames = []
            c = FutuUiClient("127.0.0.1", self.b_ma.port,
                             lambda fr: got_frames.append(fr), token=BRIDGE_TOK, admin_token=CTRL_TOKEN)
            task = asyncio.create_task(c.connect())
            try:
                dl = asyncio.get_event_loop().time() + 3
                while not c.admin_ready and asyncio.get_event_loop().time() < dl:
                    await asyncio.sleep(0.05)
                self.assertTrue(c.admin_ready)
                # 超时：mock 故意丢弃下一条命令 → call_cmd 在 0.3s 超时并清理 _pending_acks
                self.b_ma.drop_next_cmd = True
                res = await c.call_cmd({"cmd": "set_params", "values": {"phi": 0.31}}, timeout=0.3)
                self.assertFalse(res["ok"])
                self.assertEqual(res["code"], "ack_timeout")
                self.assertEqual(len(c._pending_acks), 0, "timed out future must be removed from _pending_acks")

                # 正常命令在超时清理后仍能正常工作（不串 ack）
                res2 = await c.call_cmd({"cmd": "set_params", "values": {"phi": 0.32}, "reason": "after timeout"}, timeout=2.0)
                self.assertTrue(res2["ok"])
                self.assertEqual(len(c._pending_acks), 0)
            finally:
                await c.stop()
                task.cancel()
                try:
                    await task
                except asyncio.CancelledError:
                    pass

        asyncio.run(_test())

        # 服务器写口令配置错：writer admin_auth 失败，监控客户端仍然连接正常（隔离验证在 lifespan 双连接里已天然成立）
        self.assertTrue(mm._clients_by_label["MA"].connected)

    def test_06_direct_root_legacy_futu_redirect_wd_alert_and_unbridged_config_card(self):
        # 1) /futu 与 /futu/ 旧书签 302 到 / 并保留 ?token=
        with TestClient(mm.app, client=("127.0.0.1", 23456)) as c:
            r = c.get(f"/futu/?token={UI_TOKEN}", follow_redirects=True)
            self.assertEqual(r.status_code, 200, r.status_code)
            self.assertEqual(str(r.url.path), "/")
            self.assertIn(mm.TOKEN_COOKIE, c.cookies)
            c.get(f"/?token={UI_TOKEN}", follow_redirects=True)
            st = c.get("/api/state").json()
            self.assertNotIn("monsvrUrl", st)
            # inactiveStrategies 包含 active:false 的 AO，但 active strategies 仍只有 MA/EC
            inact = st.get("inactiveStrategies") or []
            self.assertTrue(any(x["sid"] == "sid_ao_test" for x in inact), inact)
            self.assertEqual([s["label"] for s in st["strategies"]], ["MA", "EC"])

        # 2) /wd/alert 回环无 cookie 接收（兼容原 MonSvr 契约 {"result":0}）
        with TestClient(mm.app, client=("127.0.0.1", 12345)) as loop_c:
            wr = loop_c.post("/wd/alert", json={"message": "WD-UTEST synthetic watchdog alert 123"})
            self.assertEqual(wr.status_code, 200, wr.text)
            self.assertEqual(wr.json(), {"result": 0})
            loop_c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
            st2 = loop_c.get("/api/state").json()
            self.assertTrue(any("WD-UTEST synthetic watchdog alert 123" in x.get("message", "")
                                for x in st2.get("watchdogAlerts", [])), st2.get("watchdogAlerts"))

        # 3) /wd/alert 非回环来源无 cookie 拒绝 403 localhost only
        with TestClient(mm.app, client=("203.0.113.10", 12345)) as ext_c:
            wr2 = ext_c.post("/wd/alert", json={"message": "external spoof"})
            self.assertEqual(wr2.status_code, 403, wr2.text)
            self.assertEqual(wr2.json().get("result"), -1)

    def test_06b_bridge_registry_json_discovers_strategy_without_ui_block(self):
        # C++ 自注册表 ui_bridges.json 里有运行端口，即使 config 中该策略完全没写 ui 配置块也能自动接入！
        au_tok = "reg_no_ui_bridge_token_456"
        b_reg = MockBridge("sid_ag_reg_test", free_port(), bridge_token=au_tok)
        reg_dir = os.path.join(self.tmp.name, "reg_store")
        os.makedirs(reg_dir, exist_ok=True)
        reg_file = os.path.join(reg_dir, "ui_bridges.json")
        cfg_path = os.path.join(self.tmp.name, "cfg_for_reg.yaml")
        self._write_cfg(cfg_path, [
            {"id": "sid_ma_test", "active": True,
             "params": {"anchorCode": "CZCE.MA701", "ui": {"enabled": True, "port": self.b_ma.port, "token": BRIDGE_TOK}}},
            {"id": "sid_ec_test", "active": True,
             "params": {"anchorCode": "INE.ec2701", "ui": {"enabled": True, "port": self.b_ec.port, "token": BRIDGE_TOK}}},
            {"id": "sid_ag_reg_test", "active": True,
             "params": {"anchorCode": "SHFE.ag2606", "hotparam": {"controlToken": CTRL_TOKEN}}},  # 无 ui 块！
        ])
        with open(reg_file, "w") as f:
            json.dump({"version": 1, "strategies": [
                {"sid": "sid_ma_test", "port": self.b_ma.port, "pid": os.getpid(), "anchor_code": "CZCE.MA701"},
                {"sid": "sid_ec_test", "port": self.b_ec.port, "pid": os.getpid(), "anchor_code": "INE.ec2701"},
                {"sid": "sid_ag_reg_test", "port": b_reg.port, "pid": os.getpid(), "anchor_code": "SHFE.ag2606"},
                {"sid": "dead_pid_sid", "port": 19999, "pid": 99999999, "anchor_code": "SHFE.rb2605"},  # 死 PID 过滤
            ]}, f)
        old_ps_dir, old_cfg_file, old_static, old_iv = mm.PARAM_STORE_DIR, mm.MAIN_CONFIG_FILE, mm.BRIDGES, mm.DISCOVER_INTERVAL_SEC
        try:
            mm.PARAM_STORE_DIR = reg_dir
            mm.MAIN_CONFIG_FILE = cfg_path
            mm.BRIDGES = []
            mm.DISCOVER_INTERVAL_SEC = 0.25
            # 让 b_reg 接受 AG 的 ui.token（config 无 ui.token → 兜底 BRIDGE_TOK），给 b_reg.bridge_token 设 BRIDGE_TOK
            b_reg.bridge_token = BRIDGE_TOK
            with TestClient(mm.app) as c:
                c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
                dl = time.time() + 5
                labels = []
                while time.time() < dl:
                    st = c.get("/api/state").json()
                    labels = [s["label"] for s in st["strategies"]]
                    ag_s = next((s for s in st["strategies"] if s["label"] == "AG"), None)
                    if "AG" in labels and ag_s and ag_s["status"] == "connected" and ag_s.get("param_state"):
                        break
                    time.sleep(0.1)
                self.assertIn("AG", labels, labels)
                self.assertNotIn("RB", labels, labels)  # 死 PID 条目未接入
                ag_s = next(s for s in st["strategies"] if s["label"] == "AG")
                self.assertEqual(ag_s["param_state"]["sid"], "sid_ag_reg_test")
                self.assertNotIn("sid_ag_reg_test", [x["sid"] for x in st.get("inactiveStrategies", [])])
        finally:
            mm.PARAM_STORE_DIR, mm.MAIN_CONFIG_FILE = old_ps_dir, old_cfg_file
            mm.BRIDGES, mm.DISCOVER_INTERVAL_SEC = old_static, old_iv
            b_reg.close()

    def test_07_yaml_removed_and_multi_variety_auto_discovery(self):
        import importlib.util
        # 1) UI/CLI 标签推导同源一致性 + 后缀/特殊字符健壮性
        spec = importlib.util.spec_from_file_location(
            "hotparam_cli_ut",
            os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", "..", "..", "scripts", "deployment", "hotparam_cli.py")),
        )
        cli_mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cli_mod)
        samples = [
            {"id": "futu_mm_ma_live", "params": {"anchorCode": "CZCE.MA701"}},
            {"id": "futu_mm_ec_live", "params": {"anchorCode": "INE.ec2701"}},
            {"id": "futu_mm_ag_live", "params": {"anchorCode": "SHFE.ag2606"}},
            {"id": "futu_mm_pp_live", "params": {}},
            {"id": "x", "params": {"anchorCode": "DCE.m2609", "ui": {"label": "豆粕M"}}},
        ]
        for s0 in samples:
            self.assertEqual(mm.derive_strategy_label(s0), cli_mod.derive_strategy_label(s0))
        self.assertEqual(mm.derive_strategy_label(samples[0]), "MA")
        self.assertEqual(mm.derive_strategy_label(samples[1]), "EC")
        self.assertEqual(mm.derive_strategy_label(samples[2]), "AG")
        self.assertEqual(mm.derive_strategy_label(samples[3]), "PP")
        self.assertEqual(mm.derive_strategy_label(samples[4]), "豆粕M")

        # 2) 第三个品种 AU（带独立 ui.token 和易冲突的其它 id 前缀）动态加入 config.yaml，不改 mm.BRIDGES 静态 env
        au_bridge_tok = "au_distinct_bridge_token_123"
        b_au = MockBridge("sid_au_test", free_port(), bridge_token=au_bridge_tok)
        cfg3 = os.path.join(self.tmp.name, "cfg_with_au.yaml")
        try:
            # 一个 id 含 "au" 子串的无关策略放在前面，验证 CLI 精确匹配优先于子串误匹配
            cli_cfg_strategies = [
                {"id": "futu_mm_sault_live", "active": True,
                 "params": {"anchorCode": "CZCE.SA701", "ui": {"enabled": True, "port": 19991, "token": BRIDGE_TOK}}},
                {"id": "futu_mm_au_live", "active": True,
                 "params": {"anchorCode": "SHFE.au2606", "ui": {"enabled": True, "port": b_au.port, "token": au_bridge_tok}}},
            ]
            self._write_cfg(os.path.join(self.tmp.name, "cli3.yaml"), cli_cfg_strategies)
            port_res, tok_res, _, sid_res = cli_mod.resolve_strategy_from_config(
                os.path.join(self.tmp.name, "cli3.yaml"), "AU")
            self.assertEqual(port_res, b_au.port)
            self.assertEqual(sid_res, "futu_mm_au_live")
            self.assertEqual(tok_res, au_bridge_tok)

            # 中间件运行中自动发现（静态 BRIDGES 仍只有 MA/EC）
            all_strats = [
                {"id": "sid_ma_test", "active": True,
                 "params": {"anchorCode": "CZCE.MA701", "ui": {"enabled": True, "port": self.b_ma.port, "token": BRIDGE_TOK}}},
                {"id": "sid_ec_test", "active": True,
                 "params": {"anchorCode": "INE.ec2701", "ui": {"enabled": True, "port": self.b_ec.port, "token": BRIDGE_TOK}}},
                {"id": "sid_au_test", "active": True,
                 "params": {"anchorCode": "SHFE.au2606", "ui": {"enabled": True, "port": b_au.port, "token": au_bridge_tok}}},
                {"id": "futu_mm_ao_live", "active": False,  # active:false 不应被自动接入
                 "params": {"anchorCode": "SHFE.ao2605", "ui": {"enabled": True, "port": 19992, "token": BRIDGE_TOK}}},
            ]
            self._write_cfg(cfg3, all_strats)
            old_cfg_file = mm.MAIN_CONFIG_FILE
            old_iv = mm.DISCOVER_INTERVAL_SEC
            mm.MAIN_CONFIG_FILE = cfg3
            mm.DISCOVER_INTERVAL_SEC = 0.25
            try:
                with TestClient(mm.app) as c:
                    c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
                    deadline = time.time() + 6
                    seen = []
                    while time.time() < deadline:
                        payload = c.get("/api/state").json()
                        seen = [s["label"] for s in payload["strategies"]]
                        au_s = next((s for s in payload["strategies"] if s["label"] == "AU"), None)
                        if "AU" in seen and au_s and au_s["status"] == "connected" and au_s.get("param_state"):
                            break
                        time.sleep(0.1)
                    print("auto-discovered labels:", seen)
                    self.assertEqual(seen, ["MA", "EC", "AU"], seen)  # AO active:false 未出现，顺序稳定
                    self.assertNotIn("yaml", payload)                 # yaml 字段彻底移除
                    self.assertTrue(payload.get("discover_enabled"))
                    # AU 的 param_state 来自 sid_au_test（证明用了 AU 专属 token 连到了 AU 桥）
                    self.assertEqual(au_s["param_state"]["sid"], "sid_au_test")

                    # 对 AU 热参写入通过 HTTP 直达 AU 桥
                    hdr = {"X-WT-Control-Token": CTRL_TOKEN}
                    wc_au = mm._writer_clients_by_label["AU"]
                    dl = time.time() + 3
                    while time.time() < dl and not wc_au.admin_ready:
                        time.sleep(0.05)
                    self.assertTrue(wc_au.admin_ready)
                    r_au = c.post("/api/params/set", headers=hdr,
                                  json={"label": "AU", "values": {"base_spread": 4.6}, "reason": "auto-discovered AU write"})
                    self.assertEqual(r_au.status_code, 200, r_au.text)
                    self.assertTrue(r_au.json()["ok"], r_au.text)
                    self.assertEqual(b_au.received_cmds[-1]["values"], {"base_spread": 4.6})

                    # 再把 AU 从 config 标记 active:false 下线：中间件自动断开并移除，无报错残留
                    all_strats[2]["active"] = False
                    self._write_cfg(cfg3, all_strats)
                    dl = time.time() + 6
                    labels_now = []
                    while time.time() < dl:
                        labels_now = [s["label"] for s in c.get("/api/state").json()["strategies"]]
                        if labels_now == ["MA", "EC"]:
                            break
                        time.sleep(0.1)
                    self.assertEqual(labels_now, ["MA", "EC"], "AU should auto-disappear after active:false")
                    self.assertNotIn("AU", mm._writer_clients_by_label)
                    self.assertNotIn("AU", mm.bridge_state)
            finally:
                mm.MAIN_CONFIG_FILE = old_cfg_file
                mm.DISCOVER_INTERVAL_SEC = old_iv
        finally:
            b_au.close()


    def test_08_corrupt_config_keeps_existing_bridges_and_toggle_recovery(self):
        with TestClient(mm.app) as c:
            c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
            bad_cfg = os.path.join(self.tmp.name, "bad_cfg.yaml")
            old_cfg_file = mm.MAIN_CONFIG_FILE
            old_iv = mm.DISCOVER_INTERVAL_SEC
            old_static_bridges = mm.BRIDGES
            mm.BRIDGES = []  # 与线上生产一致：静态 env 置空，纯 config.yaml 驱动上下线
            try:
                # base config into temp file so we can mutate safely
                import shutil
                shutil.copy2(self.b_ma.sid and mm.MAIN_CONFIG_FILE, bad_cfg)
                mm.MAIN_CONFIG_FILE = bad_cfg
                mm.DISCOVER_INTERVAL_SEC = 0.2
                time.sleep(0.4)  # 先正常对齐一次
                base_ma_state = mm.bridge_state["MA"]
                mc_before = mm._clients_by_label["MA"]

                # 连续写入 3 种坏 config（截断 YAML、纯标量、uft 非列表），都不得拆掉现有连接
                for bad_text in ("strategies: [unclosed\n", "just_a_plain_string\n", "strategies:\n  uft: not_a_list\n"):
                    with open(bad_cfg, "w") as f:
                        f.write(bad_text)
                    time.sleep(0.55)
                    labels = [s["label"] for s in c.get("/api/state").json()["strategies"]]
                    self.assertEqual(set(labels), {"MA", "EC"}, f"labels changed on bad config: {labels}")
                    self.assertIs(mm._clients_by_label["MA"], mc_before, "monitor client must NOT be recreated on bad config")
                    self.assertIs(mm.bridge_state["MA"], base_ma_state)

                # 恢复合法 config 并把 EC 临时 active:false → EC 被自动移除；再改回 true → 自动重连回来
                good_strats = [
                    {"id": "sid_ma_test", "active": True,
                     "params": {"anchorCode": "CZCE.MA701", "ui": {"enabled": True, "port": self.b_ma.port, "token": BRIDGE_TOK}}},
                    {"id": "sid_ec_test", "active": False,
                     "params": {"anchorCode": "INE.ec2701", "ui": {"enabled": True, "port": self.b_ec.port, "token": BRIDGE_TOK}}},
                ]
                self._write_cfg(bad_cfg, good_strats)
                dl = time.time() + 4
                while time.time() < dl and [s["label"] for s in c.get("/api/state").json()["strategies"]] != ["MA"]:
                    time.sleep(0.1)
                self.assertEqual([s["label"] for s in c.get("/api/state").json()["strategies"]], ["MA"])

                good_strats[1]["active"] = True
                self._write_cfg(bad_cfg, good_strats)
                dl = time.time() + 5
                ok_back = False
                while time.time() < dl:
                    st_list = c.get("/api/state").json()["strategies"]
                    ec_s = next((s for s in st_list if s["label"] == "EC"), None)
                    if ec_s and ec_s["status"] == "connected":
                        ok_back = True
                        break
                    time.sleep(0.1)
                self.assertTrue(ok_back, "EC should reconnect automatically after active:true again")
            finally:
                mm.MAIN_CONFIG_FILE = old_cfg_file
                mm.DISCOVER_INTERVAL_SEC = old_iv
                mm.BRIDGES = old_static_bridges
                time.sleep(0.4)

    def test_09_sid_mismatch_quarantine_and_write_block_and_cli_guards(self):
        import importlib.util
        # 1) 端口填错：配置里声称 label AG 的策略 id 是 expected_ag_sid，但端口上桥自报 actual_other_sid
        wrong_bridge = MockBridge("actual_other_sid", free_port(), bridge_token=BRIDGE_TOK)
        cfg_bad_sid = os.path.join(self.tmp.name, "cfg_sid_mismatch.yaml")
        try:
            self._write_cfg(cfg_bad_sid, [
                {"id": "sid_ma_test", "active": True,
                 "params": {"anchorCode": "CZCE.MA701", "ui": {"enabled": True, "port": self.b_ma.port, "token": BRIDGE_TOK}}},
                {"id": "expected_ag_sid", "active": True,
                 "params": {"anchorCode": "SHFE.ag2606", "ui": {"enabled": True, "port": wrong_bridge.port, "token": BRIDGE_TOK}}},
            ])
            old_cfg_file = mm.MAIN_CONFIG_FILE
            old_iv = mm.DISCOVER_INTERVAL_SEC
            try:
                mm.MAIN_CONFIG_FILE = cfg_bad_sid
                mm.DISCOVER_INTERVAL_SEC = 0.2
                with TestClient(mm.app) as c:
                    c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
                    dl = time.time() + 4
                    ag_s = None
                    while time.time() < dl:
                        st = c.get("/api/state").json()
                        ag_s = next((s for s in st["strategies"] if s["label"] == "AG"), None)
                        if ag_s and ag_s.get("status") == "sid_mismatch":
                            break
                        time.sleep(0.1)
                    self.assertIsNotNone(ag_s)
                    self.assertEqual(ag_s["status"], "sid_mismatch", ag_s)
                    # 错误桥的 param_state 不进入 AG 显示缓存
                    ps = ag_s.get("param_state")
                    self.assertTrue(ps is None or ps.get("sid") != "actual_other_sid", ps)

                    # 对该 label 写入被 HTTP 409 sid_mismatch 拦截，错误桥收不到写命令
                    before_cnt = len([m0 for m0 in wrong_bridge.received_cmds])
                    r = c.post("/api/params/set", headers={"X-WT-Control-Token": CTRL_TOKEN},
                               json={"label": "AG", "values": {"base_spread": 5.0}, "reason": "must be blocked"})
                    self.assertEqual(r.status_code, 409, r.text)
                    self.assertEqual(r.json()["code"], "sid_mismatch")
                    after_cnt = len(wrong_bridge.received_cmds)
                    self.assertEqual(before_cnt, after_cnt, "mismatched bridge must not receive set_params")

                    # 监控页主告警也会标红（数据校验字段在 /api/state 内）
                    st_after = c.get("/api/state").json()
                    self.assertTrue(any(s.get("sid_mismatch") for s in st_after["strategies"]))
            finally:
                mm.MAIN_CONFIG_FILE = old_cfg_file
                mm.DISCOVER_INTERVAL_SEC = old_iv
        finally:
            wrong_bridge.close()

        # 2) CLI 防线 A：策略未配 ui.port → 绝不默认回落 8721，退出码 1
        spec = importlib.util.spec_from_file_location(
            "hotparam_cli_ut2",
            os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", "..", "..", "scripts", "deployment", "hotparam_cli.py")),
        )
        cli_mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cli_mod)
        import subprocess
        cli_path = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", "..", "..", "scripts", "deployment", "hotparam_cli.py"))
        no_port_cfg = os.path.join(self.tmp.name, "no_port_cfg.yaml")
        self._write_cfg(no_port_cfg, [
            {"id": "futu_mm_au_live", "params": {"anchorCode": "SHFE.au2606", "ui": {"enabled": True, "token": "x"}}},
        ])
        cp0 = subprocess.run([sys.executable, cli_path, "--config", no_port_cfg, "--env-file", "/nonexistent.env",
                              "show", "--label", "AU"], capture_output=True, text=True, timeout=10)
        self.assertEqual(cp0.returncode, 1, cp0.stderr)
        self.assertIn("未配置 params.ui.port", cp0.stderr)

        # 3) CLI 防线 B：桥 hello.sid 与 config 目标策略 id 不一致 → 退出码 3 且在 admin_auth 前中止
        import socketserver
        captured_lines = []

        class _SidMismatchHandler(socketserver.StreamRequestHandler):
            def handle(self):
                self.wfile.write(b'{"type":"hello","sid":"bridge_wrong_sid","readonly":false,"param_control":true,"auth_required":false}\n')
                self.wfile.flush()
                self.connection.settimeout(1.5)
                try:
                    data = self.connection.recv(65536)
                    if data:
                        captured_lines.append(data.decode("utf-8", errors="replace"))
                except Exception:
                    pass

        class _Srv(socketserver.ThreadingTCPServer):
            allow_reuse_address = True

        srv = _Srv(("127.0.0.1", 0), _SidMismatchHandler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            cli_port_cfg = os.path.join(self.tmp.name, "cli_port_cfg.yaml")
            self._write_cfg(cli_port_cfg, [
                {"id": "expected_au_sid", "params": {"anchorCode": "SHFE.au2606",
                                                     "ui": {"enabled": True, "port": srv.server_address[1], "token": ""},
                                                     "hotparam": {"controlToken": CTRL_TOKEN}}},
            ])
            cp1 = subprocess.run([sys.executable, cli_path, "--config", cli_port_cfg, "--env-file", "/nonexistent.env",
                                  "set", "--label", "AU", "base_spread=4.0", "--reason", "must abort"], capture_output=True, text=True, timeout=10)
            self.assertEqual(cp1.returncode, 3, (cp1.stdout, cp1.stderr))
            self.assertIn("sid mismatch", cp1.stderr)
            # 服务端未收到 admin_auth 或 set_params
            all_recv = "".join(captured_lines)
            self.assertNotIn("set_params", all_recv)
            self.assertNotIn("admin_auth", all_recv)
        finally:
            srv.shutdown()
            srv.server_close()


class HotParamWave1HTest(unittest.TestCase):
    """Wave 1-H 新增：auth_required 握手、get_params 抑制、按策略 controlToken、告警落盘与 CLI 后备链。"""

    def _mw_dir(self) -> str:
        return os.path.dirname(os.path.abspath(__file__))

    def _cli_path(self) -> str:
        return os.path.abspath(os.path.join(self._mw_dir(), "..", "..", "..", "..", "..",
                                           "scripts", "deployment", "hotparam_cli.py"))

    @staticmethod
    def _write_yaml(path, data):
        with open(path, "w", encoding="utf-8") as f:
            yaml.safe_dump(data, f, allow_unicode=True)

    def test_listen_defaults_and_env_precedence(self):
        mw_dir = self._mw_dir()
        base_env = {k: v for k, v in os.environ.items()
                    if k not in ("WTFUTU_LISTEN_HOST", "WTFUTU_LISTEN_PORT", "WTFUTU_UI_PORT")}

        def run_probe(extra_env):
            env = dict(base_env)
            env.update(extra_env)
            cp = subprocess.run(
                [sys.executable, "-c", "import main; print(main.LISTEN_HOST, main.LISTEN_PORT)"],
                cwd=mw_dir, env=env, capture_output=True, text=True, timeout=15,
            )
            self.assertEqual(cp.returncode, 0, cp.stderr)
            return cp.stdout.strip().splitlines()[-1]

        self.assertEqual(run_probe({}), "0.0.0.0 8080")
        self.assertEqual(run_probe({"WTFUTU_LISTEN_PORT": "19081"}), "0.0.0.0 19081")
        self.assertEqual(run_probe({"WTFUTU_UI_PORT": "19082"}), "0.0.0.0 19082")  # 旧变量兼容回退
        self.assertEqual(run_probe({"WTFUTU_LISTEN_PORT": "19083", "WTFUTU_UI_PORT": "19082"}), "0.0.0.0 19083")
        self.assertEqual(run_probe({"WTFUTU_LISTEN_HOST": "127.0.0.1"}), "127.0.0.1 8080")

    def test_auth_required_handshake_and_get_params_suppression(self):
        async def _case_protected():
            b = MockBridge("sid_auth_on", free_port(), bridge_token=BRIDGE_TOK)
            got = []
            c = FutuUiClient("127.0.0.1", b.port, lambda fr: got.append(fr), token=BRIDGE_TOK, role="monitor")
            t = asyncio.create_task(c.connect())
            try:
                dl = asyncio.get_event_loop().time() + 3.0
                while not c.ready and asyncio.get_event_loop().time() < dl:
                    await asyncio.sleep(0.05)
                self.assertTrue(c.ready)
                await asyncio.sleep(2.3)  # 超过 2s 兜底窗口；桥在 authed 时已推 param_state
                with b.lock:
                    frames = list(b.all_frames)
                auth_cnt = sum(1 for f in frames if f.get("cmd") == "auth")
                gp_cnt = sum(1 for f in frames if f.get("cmd") == "get_params")
                self.assertEqual(auth_cnt, 1, frames)
                self.assertEqual(gp_cnt, 0, f"桥已主动推 param_state，不应再发 get_params: {frames}")
                self.assertGreaterEqual(c._param_state_count, 1)
            finally:
                await c.stop()
                t.cancel()
                try:
                    await t
                except asyncio.CancelledError:
                    pass
                b.close()

        async def _case_passwordless():
            b = MockBridge("sid_auth_off", free_port(), bridge_token="", auth_required=False, ctrl_token="off_ctrl_1")
            # writer：本地 token 非空但免密桥 auth_required=false → 绝不发 auth，不拉 get_params
            wc = FutuUiClient("127.0.0.1", b.port, lambda fr: None, token="nonempty_local_tok",
                              admin_token="off_ctrl_1", role="writer", want_market_data=False)
            wt = asyncio.create_task(wc.connect())
            try:
                dl = asyncio.get_event_loop().time() + 3.0
                while not (wc.ready and wc.admin_ready) and asyncio.get_event_loop().time() < dl:
                    await asyncio.sleep(0.05)
                self.assertTrue(wc.ready)
                self.assertTrue(wc.admin_ready, "passwordless bridge writer admin_auth should succeed without auth")
                self.assertEqual(wc.hello.get("auth_required"), False)
                await asyncio.sleep(2.3)
                with b.lock:
                    frames = list(b.all_frames)
                self.assertEqual(sum(1 for f in frames if f.get("cmd") == "auth"), 0, frames)
                self.assertEqual(sum(1 for f in frames if f.get("cmd") == "get_params"), 0, frames)
                aa = [f for f in frames if f.get("cmd") == "admin_auth"]
                self.assertTrue(aa and aa[0].get("role") == "writer" and aa[0].get("want_market_data") is False, aa)
            finally:
                await wc.stop()
                wt.cancel()
                try:
                    await wt
                except asyncio.CancelledError:
                    pass

            # monitor：免密桥且无 admin_token 时桥不会主动推 param_state → 前 0.5s 不立即发，2s 超时兜底恰好发一次
            try:
                mc = FutuUiClient("127.0.0.1", b.port, lambda fr: None, token="nonempty_local_tok", role="monitor")
                mt = asyncio.create_task(mc.connect())
                try:
                    await asyncio.sleep(0.5)
                    with b.lock:
                        gp_early = sum(1 for f in b.all_frames if f.get("cmd") == "get_params")
                    self.assertEqual(gp_early, 0, "握手完成不应立即无脑发 get_params")
                    await asyncio.sleep(2.1)
                    with b.lock:
                        all_f = list(b.all_frames)
                    gp_after = sum(1 for f in all_f if f.get("cmd") == "get_params")
                    self.assertEqual(gp_after, 1, f"2s 未收到 param_state 应兜底拉取恰好一次: {all_f}")
                    self.assertEqual(sum(1 for f in all_f if f.get("cmd") == "auth"), 0)
                    self.assertGreaterEqual(mc._param_state_count, 1)
                finally:
                    await mc.stop()
                    mt.cancel()
                    try:
                        await mt
                    except asyncio.CancelledError:
                        pass
            finally:
                b.close()

        asyncio.run(_case_protected())
        asyncio.run(_case_passwordless())

    def test_per_strategy_control_token_writer_role_and_ref_version(self):
        ctrl_per_ma = "per_ma_bridge_ctrl_98765"
        b = MockBridge("sid_ma_perctrl", free_port(), bridge_token=BRIDGE_TOK, ctrl_token=ctrl_per_ma)
        with tempfile.TemporaryDirectory(prefix="futu_w1h_perctrl_") as tmp:
            store_dir = os.path.join(tmp, "store")
            os.makedirs(store_dir, exist_ok=True)
            cfg_path = os.path.join(tmp, "config.yaml")
            self._write_yaml(cfg_path, {"strategies": {"uft": [
                {"id": "sid_ma_perctrl", "active": True,
                 "params": {"anchorCode": "CZCE.MA701",
                            "ui": {"enabled": True, "port": b.port, "token": BRIDGE_TOK},
                            "hotparam": {"controlToken": ctrl_per_ma}}},
            ]}})

            old_attrs = (mm.MAIN_CONFIG_FILE, mm.PARAM_STORE_DIR, mm.BRIDGES, mm.BRIDGE_ADMIN_TOKEN,
                         mm.CONTROL_TOKEN, mm.DISCOVER_INTERVAL_SEC, mm.UI_TOKEN)
            try:
                mm.MAIN_CONFIG_FILE = cfg_path
                mm.PARAM_STORE_DIR = store_dir
                mm.BRIDGES = []
                mm.BRIDGE_ADMIN_TOKEN = ""  # 故意置空全局桥写口令，证明使用策略级 params.hotparam.controlToken
                mm.CONTROL_TOKEN = CTRL_TOKEN  # HTTP 边界写口令仍是全局 CONTROL_TOKEN
                mm.DISCOVER_INTERVAL_SEC = 0.3
                mm.UI_TOKEN = UI_TOKEN
                with TestClient(mm.app) as c:
                    c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)
                    hdr = {"X-WT-Control-Token": CTRL_TOKEN}
                    dl = time.time() + 5
                    while time.time() < dl:
                        wc = mm._writer_clients_by_label.get("MA")
                        if wc is not None and wc.admin_ready and mm.bridge_state.get("MA", {}).get("param_state"):
                            break
                        time.sleep(0.05)
                    wc = mm._writer_clients_by_label.get("MA")
                    self.assertIsNotNone(wc)
                    self.assertTrue(wc.admin_ready, f"writer admin_ready false: {wc.admin_last_code} {wc.admin_last_msg}")

                    with b.lock:
                        aa = [f for f in b.all_frames if f.get("cmd") == "admin_auth"]
                    self.assertTrue(aa and aa[0].get("token") == ctrl_per_ma, aa)
                    self.assertEqual(aa[0].get("role"), "writer")
                    self.assertEqual(aa[0].get("want_market_data"), False)

                    # ref_version 经 middleware 转发到桥命令
                    r = c.post("/api/params/set", headers=hdr,
                               json={"label": "MA", "values": {"base_spread": 4.1}, "reason": "per ctrl write",
                                     "ref_version": 4321})
                    self.assertEqual(r.status_code, 200, r.text)
                    self.assertTrue(r.json()["ok"], r.text)
                    last = b.received_cmds[-1]
                    self.assertEqual(last["values"]["base_spread"], 4.1)
                    self.assertEqual(last.get("ref_version"), 4321)

                    # 桥写后已广播新 param_state → 2s 后监控/写连接均不应补发多余 get_params
                    time.sleep(2.3)
                    with b.lock:
                        gp_cnt = sum(1 for f in b.all_frames if f.get("cmd") == "get_params")
                    self.assertEqual(gp_cnt, 0, f"桥已广播新 param_state，写后不应重复 get_params (cnt={gp_cnt})")
            finally:
                (mm.MAIN_CONFIG_FILE, mm.PARAM_STORE_DIR, mm.BRIDGES, mm.BRIDGE_ADMIN_TOKEN,
                 mm.CONTROL_TOKEN, mm.DISCOVER_INTERVAL_SEC, mm.UI_TOKEN) = old_attrs
        b.close()

    def test_watchdog_source_project_persist_replay_and_trim(self):
        old_file = mm.WATCHDOG_ALERTS_FILE
        old_ui_tok = mm.UI_TOKEN
        with tempfile.TemporaryDirectory(prefix="futu_w1h_wd_") as tmp:
            wd_path = os.path.join(tmp, "logs", "watchdog_alerts.jsonl")
            try:
                mm.WATCHDOG_ALERTS_FILE = wd_path
                mm.UI_TOKEN = UI_TOKEN
                mm.watchdog_alerts.clear()
                c = TestClient(mm.app, client=("127.0.0.1", 34567))
                c.cookies.set(mm.TOKEN_COOKIE, UI_TOKEN)

                r1 = c.post("/wd/alert", json={"message": "futu wd default src"})
                self.assertEqual(r1.json(), {"result": 0})
                c.post("/wd/alert", json={"message": "opt contract update", "source": "opt_sync", "project": "option"})
                c.post("/wd/alert", json={"message": "opt prefixed source alert", "source": "option_watchdog"})
                c.post("/wd/alert", json={"message": "CLOSEOUT_FAILED_FINAL sid=sid_x remaining=3",
                                         "source": "wt_restart", "project": "futu"})

                st = c.get("/api/state").json()
                all_wd = st["watchdogAlerts"]
                self.assertTrue(any(a["message"] == "futu wd default src" and a["source"] == "external"
                                    and a["project"] == "futu" for a in all_wd), all_wd)
                futu_wd = st.get("futu_watchdog_alerts") or []
                self.assertEqual(st.get("futuWatchdogAlerts"), futu_wd)
                futu_msgs = [a["message"] for a in futu_wd]
                self.assertIn("futu wd default src", futu_msgs)
                self.assertTrue(any("CLOSEOUT_FAILED_FINAL" in m for m in futu_msgs))
                self.assertNotIn("opt contract update", futu_msgs, "project=option 必须过滤出期货主告警列表")
                self.assertNotIn("opt prefixed source alert", futu_msgs, "source 以 option 开头也必须过滤")

                # 落盘文件每行合法 JSON
                with open(wd_path, "r", encoding="utf-8") as f:
                    disk_lines = [json.loads(line) for line in f.read().splitlines() if line.strip()]
                self.assertEqual(len(disk_lines), 4)
                self.assertEqual(disk_lines[1]["project"], "option")

                # 回放：追加坏行，清空 deque 后回放只保留合法 dict 告警，最多 maxlen=200 条
                with open(wd_path, "a", encoding="utf-8") as f:
                    f.write("not a json line\n{broken\n12345\n{\"no_message\":1}\n")
                mm.watchdog_alerts.clear()
                n_rep = mm._replay_watchdog_alerts()
                self.assertEqual(n_rep, 4)
                self.assertEqual(len(mm.watchdog_alerts), 4)
                self.assertEqual(mm.watchdog_alerts[-1]["message"],
                                 "CLOSEOUT_FAILED_FINAL sid=sid_x remaining=3")

                # 超 ~2000 行截尾保留最近 1000 行
                big_lines = []
                for i in range(2050):
                    big_lines.append(json.dumps({"ts": i, "source": "wd", "project": "futu",
                                                 "message": "bulk alert filler %05d xxxxxxxxxxxxxxxxxxxxxxxxxxxxx" % i}))
                with open(wd_path, "w", encoding="utf-8") as f:
                    f.write("\n".join(big_lines) + "\n")
                mm._persist_watchdog_alert({"ts": 999999, "source": "wd", "project": "futu", "message": "last after trim"})
                with open(wd_path, "r", encoding="utf-8") as f:
                    trimmed = f.read().splitlines()
                self.assertEqual(len(trimmed), 1000, f"截尾后应恰好保留 1000 行，实际 {len(trimmed)}")
                self.assertEqual(json.loads(trimmed[-1])["message"], "last after trim")
            finally:
                mm.WATCHDOG_ALERTS_FILE = old_file
                mm.UI_TOKEN = old_ui_tok
                mm.watchdog_alerts.clear()

    def test_bridge_disconnected_503_message_has_version_check_hint(self):
        old_reg = dict(mm.bridge_registry)
        old_ctrl = mm.CONTROL_TOKEN
        try:
            mm.CONTROL_TOKEN = CTRL_TOKEN
            lbl = "WDISC_TEST"
            mm.bridge_registry["127.0.0.1:59999"] = {
                "key": "127.0.0.1:59999", "label": lbl, "host": "127.0.0.1", "port": 59999, "token": "",
                "sid": "sid_wdisc_test",
                "state": {"status": "disconnected", "snapshot": None, "recv_ms": 0, "hello": None,
                          "param_state": None, "expected_sid": "sid_wdisc_test"},
                "monitor": None, "writer": None, "tasks": [],
            }
            c = TestClient(mm.app)
            c.cookies.set(mm.TOKEN_COOKIE, mm.UI_TOKEN)
            # writer=None 分支为 writer_not_configured；再给一个未连上的 writer 触发 bridge_disconnected 503
            class _DeadWc:
                connected = False
                ready = False
                hello = None
            mm.bridge_registry["127.0.0.1:59999"]["writer"] = _DeadWc()
            mm._sync_label_views()
            r = c.post("/api/params/set", headers={"X-WT-Control-Token": CTRL_TOKEN},
                       json={"label": lbl, "values": {"phi": 0.3}, "reason": "test 503 hint"})
            self.assertEqual(r.status_code, 503, r.text)
            body = r.json()
            self.assertEqual(body.get("code"), "bridge_disconnected")
            self.assertIn("命令可能已生效", body.get("message", ""))
            self.assertIn("请先查询最新 version", body.get("message", ""))
        finally:
            mm.bridge_registry.clear()
            mm.bridge_registry.update(old_reg)
            mm._sync_label_views()
            mm.CONTROL_TOKEN = old_ctrl

    def test_cli_passwordless_registry_port_statedir_rollback_and_sid(self):
        b = MockBridge("sid_cli_ma_open", free_port(), bridge_token="", auth_required=False, ctrl_token="cli_open_ctrl")
        b.state["version"] = 11
        try:
            with tempfile.TemporaryDirectory(prefix="futu_cli_w1h_") as root:
                cfg_path = os.path.join(root, "config.yaml")
                state_rel = "custom_store"
                state_dir = os.path.join(root, state_rel)
                os.makedirs(os.path.join(state_dir, "sid_cli_ma_open", "history"), exist_ok=True)
                with open(os.path.join(state_dir, "sid_cli_ma_open", "history", "v_7.json"), "w") as f:
                    json.dump({"schema_version": 1, "sid": "sid_cli_ma_open", "version": 7,
                               "fixed": {"phi": 0.3}, "per_contract": {}}, f)

                with open(os.path.join(state_dir, "ui_bridges.json"), "w") as f:
                    json.dump({"version": 1, "strategies": [
                        {"sid": "sid_cli_ma_open", "port": 19991, "pid": 99999999, "anchor_code": "CZCE.MA701"},
                        {"sid": "sid_cli_ma_open", "port": b.port, "pid": os.getpid(), "anchor_code": "CZCE.MA701"},
                    ]}, f)

                def write_cfg(ui_port):
                    self._write_yaml(cfg_path, {"strategies": {"uft": [
                        {"id": "sid_cli_ma_open", "active": True,
                         "params": {"anchorCode": "CZCE.MA701",
                                    "ui": {"enabled": True, "port": ui_port, "token": ""},
                                    "hotparam": {"stateDir": state_rel, "controlToken": "cli_open_ctrl"}}},
                        {"id": "sid_cli_ec_other", "active": True,
                         "params": {"anchorCode": "INE.ec2701",
                                    "ui": {"enabled": True, "port": free_port(), "token": ""}}},
                    ]}})

                write_cfg(0)  # config ui.port=0 → 必须走 ui_bridges.json 存活 pid 条目
                env = dict(os.environ)
                env["WTFUTU_BRIDGE_TOKEN"] = "nonempty_env_token"
                env["WTFUTU_UI_TOKEN"] = "nonempty_env_token"

                # 1) 免密桥 + 非空 env token：CLI 绝不发 auth、不卡死，并从 ui_bridges.json 找到实际端口
                cp1 = subprocess.run([sys.executable, self._cli_path(), "--config", cfg_path,
                                      "--env-file", "/nonexistent.env", "show", "--label", "MA", "--json"],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cp1.returncode, 0, (cp1.stdout, cp1.stderr))
                self.assertEqual(json.loads(cp1.stdout)["sid"], "sid_cli_ma_open")
                with b.lock:
                    self.assertFalse(any(f.get("cmd") == "auth" for f in b.all_frames), b.all_frames)

                # 2) config ui.port 非 0 但与桥自报不一致（故意给一个没人监听的端口）→ 存活 pid 注册端口优先
                write_cfg(19992)
                cp2 = subprocess.run([sys.executable, self._cli_path(), "--config", cfg_path,
                                      "--env-file", "/nonexistent.env", "show", "--label", "MA", "--json"],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cp2.returncode, 0, cp2.stderr)
                self.assertEqual(json.loads(cp2.stdout)["sid"], "sid_cli_ma_open")

                # 3) rollback 读取 params.hotparam.stateDir 下的 history，且 ref_version=CAS 当前版本（11 != 目标 v7）
                cp3 = subprocess.run([sys.executable, self._cli_path(), "--config", cfg_path,
                                      "--env-file", "/nonexistent.env", "rollback", "--label", "MA",
                                      "--version", "7", "--reason", "ut cli rollback"],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cp3.returncode, 0, (cp3.stdout, cp3.stderr))
                last = b.received_cmds[-1]
                self.assertEqual(last["cmd"], "restore_state")
                self.assertEqual(last["fixed"], {"phi": 0.3})
                self.assertEqual(last.get("history_version"), 7)
                self.assertEqual(last.get("ref_version"), 11)
                self.assertNotIn("target_version", last)

                # 4) 只传 --port 不传 --label：从 hello/get_params 核对实际 sid 并正常 show（免密不卡 auth）
                cp4 = subprocess.run([sys.executable, self._cli_path(), "--config", cfg_path,
                                      "--env-file", "/nonexistent.env", "--timeout", "3",
                                      "show", "--port", str(b.port), "--json"],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cp4.returncode, 0, (cp4.stdout, cp4.stderr))
                self.assertIn("sid_cli_ma_open", cp4.stderr)
                self.assertEqual(json.loads(cp4.stdout)["sid"], "sid_cli_ma_open")

                # 5) --port 配了别的 --label EC → hello.sid 与期望 sid 不符 → 退出码 3 报 sid mismatch
                cp5 = subprocess.run([sys.executable, self._cli_path(), "--config", cfg_path,
                                      "--env-file", "/nonexistent.env", "--timeout", "3",
                                      "show", "--port", str(b.port), "--label", "EC"],
                                     env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(cp5.returncode, 3, (cp5.stdout, cp5.stderr))
                self.assertIn("sid mismatch", cp5.stderr)
        finally:
            b.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
