#!/usr/bin/env python3
"""Offline, hermetic unit tests for Wave 1-Ops scripts.

Isolation guarantees:
  - Every test uses tempfile.TemporaryDirectory().
  - Never touches real crontab, real WtUftRunner/Esunny sessions, real remote SSH/rsync, or public network.
  - Never executes esunny_cleanup (only sources build.sh precheck with ES_CLEAN_LIB_ONLY=1 and runs run_cleanup.sh with a fake --bin).
  - HTTP POST assertions use a local 127.0.0.1 random-port http.server in a daemon thread, or --alert-url '' / mock curl-free python urllib against closed loopback port.
"""
import csv
import http.server
import importlib.util
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
SCRIPTS_DIR = REPO_ROOT / "scripts"
DEP_DIR = SCRIPTS_DIR / "deployment"
ES_CLEAN_DIR = DEP_DIR / "esunny_cleanup"

HDR = struct.Struct("<8sIIII")
REC = struct.Struct("<16s32sIIddIQ")  # 84 bytes pack(1)
CST = timezone(timedelta(hours=8))


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, str(path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class AlertHTTPServer:
    """In-process loopback HTTP server capturing POST bodies."""

    def __init__(self):
        self.received = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw = self.rfile.read(length) if length else b""
                try:
                    body = json.loads(raw.decode("utf-8"))
                except Exception:
                    body = {"_raw": raw.decode("utf-8", errors="replace")}
                outer.received.append((self.path, body))
                payload = json.dumps({"result": 0}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *args):
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.port = self.server.server_address[1]
        self.url = f"http://127.0.0.1:{self.port}/wd/alert"

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, exc_type, exc, tb):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


def write_exe(path, text):
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text, encoding="utf-8")
    p.chmod(0o755)
    return p


def base_env():
    env = os.environ.copy()
    for k in ("BASH_ENV", "WT_RESTART_LIB_ONLY", "ES_CLEAN_LIB_ONLY", "SSHPASS",
              "CRONTAB_CMD", "WT_CRONTAB_CMD", "WT_PROC_FAKE_DIR"):
        env.pop(k, None)
    return env


def make_membin(path, records, stride=84, cap_pad=0):
    """records: list of (exchg, code, direct, offset, vol, price, tdate, ttime)."""
    assert stride >= 84
    cap = max(1, len(records) + cap_pad)
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    hdr = HDR.pack(b"&^%$#@!", 0, 0, cap, len(records))
    body = bytearray()
    for exchg, code, direct, offset, vol, price, tdate, ttime in records:
        raw = REC.pack(exchg.encode()[:15], code.encode()[:31], direct, offset, vol, price, tdate, ttime)
        body.extend(raw)
        body.extend(b"\x00" * (stride - 84))
    body.extend(b"\x00" * (stride * (cap - len(records))))
    p.write_bytes(hdr + bytes(body))
    return p


def rec_ts(y, mo, d, hh, mm, ss, ms=0):
    dt = datetime(y, mo, d, hh, mm, ss, tzinfo=CST)
    return int(dt.timestamp() * 1000) + ms


class BaseTmpTest(unittest.TestCase):
    def setUp(self):
        self._td = tempfile.TemporaryDirectory(prefix="w1ops_test_")
        self.addCleanup(self._td.cleanup)
        self.tmp = Path(self._td.name)

    def run_cmd(self, argv, env=None, cwd=None, input_text=None, timeout=40):
        e = base_env()
        if env:
            e.update({k: str(v) for k, v in env.items()})
        return subprocess.run(
            [str(x) for x in argv],
            env=e,
            cwd=str(cwd) if cwd else None,
            input=input_text,
            text=True,
            capture_output=True,
            timeout=timeout,
        )


class TestConvertTrades(BaseTmpTest):
    def test_open_close_direction_time_and_no_double_write(self):
        outdir = self.tmp / "outputs" / "futu_mm_ma_live"
        t_ms = rec_ts(2026, 12, 23, 14, 58, 1, ms=456)  # epoch ms with ms fraction -> truncated to second
        recs = [
            ("CZCE", "MA701", 0, 0, 2.0, 3392.0, 20261223, t_ms),   # open long -> LONG,OPEN
            ("CZCE", "MA701", 0, 1, 1.0, 3393.0, 20261223, t_ms),   # close long -> LONG,CLOSE (not inverted!)
            ("CZCE", "MA701", 1, 0, 3.0, 3390.0, 20261223, t_ms),   # open short -> SHORT,OPEN
            ("CZCE", "MA701", 1, 1, 1.0, 3391.0, 20261223, t_ms),   # close short -> SHORT,CLOSE
            ("CZCE", "MA701", 0, 0, 0.0, 3392.0, 20261223, t_ms),   # zero vol skipped
        ]
        membin = make_membin(outdir / "trade.membin", recs, stride=88, cap_pad=4)  # padded stride 88 tests stride calc
        live_csv = outdir / "trades.csv"
        live_csv.write_text("LIVE_SENTINEL_DO_NOT_TOUCH\n", encoding="utf-8")

        cp = self.run_cmd([sys.executable, SCRIPTS_DIR / "convert_trades.py", membin], cwd=self.tmp)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertEqual(live_csv.read_text(encoding="utf-8"), "LIVE_SENTINEL_DO_NOT_TOUCH\n")

        recon_csv = outdir / "trades_membin_reconcile.csv"
        self.assertTrue(recon_csv.is_file())
        with recon_csv.open(encoding="utf-8", newline="") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 4)
        expected_pairs = [("LONG", "OPEN"), ("LONG", "CLOSE"), ("SHORT", "OPEN"), ("SHORT", "CLOSE")]
        self.assertEqual([(r["direct"], r["action"]) for r in rows], expected_pairs)
        for r in rows:
            self.assertEqual(r["time"], "20261223145801")
            self.assertEqual(len(r["time"]), 14)
            self.assertEqual(r["code"], "CZCE.MA701")

        # Verify downstream analyze_toxicity_markout.py contract directly (read-only import)
        markout_mod = load_module("analyze_toxicity_markout", SCRIPTS_DIR / "analyze_toxicity_markout.py")
        fills = markout_mod.parse_trades(str(recon_csv), tick_size=1.0)
        self.assertIn("CZCE.MA701", fills)
        # parse_trades sorts by ts and keeps all 4 (same timestamp); sides must be buy/sell aggressor side
        sides = sorted(f[1] for f in fills["CZCE.MA701"])
        self.assertEqual(sides, [-1, -1, 1, 1])  # LONG,OPEN(+1), SHORT,CLOSE(+1), LONG,CLOSE(-1), SHORT,OPEN(-1)

    def test_format_trade_time_fallback_encodings(self):
        mod = load_module("convert_trades", SCRIPTS_DIR / "convert_trades.py")
        self.assertEqual(mod.format_trade_time(20261223, 1458), "20261223145800")  # HHMM + 00s
        self.assertEqual(mod.format_trade_time(20261223, 145801999), "20261223145801")  # HHMMSSmmm no extra /100
        self.assertEqual(mod.format_trade_time(20261223, 145801), "20261223145801")
        ms = rec_ts(2026, 12, 23, 21, 5, 9, ms=777)
        self.assertEqual(mod.format_trade_time(20261224, ms), "20261224210509")

    def test_no_arg_scans_active_strategies_not_ao_and_inplace_flag(self):
        dist = self.tmp / "dist"
        (dist / "config.yaml").parent.mkdir(parents=True)
        (dist / "config.yaml").write_text(
            "strategies:\n"
            "  uft:\n"
            "    - active: true\n      id: futu_mm_ma_live\n"
            "    - active: true\n      id: futu_mm_ec_live\n"
            "    - active: false\n      id: futu_mm_ao_live\n",
            encoding="utf-8",
        )
        t_ms = rec_ts(2026, 12, 23, 10, 0, 0)
        for sid in ("futu_mm_ma_live", "futu_mm_ec_live", "futu_mm_ao_live"):
            make_membin(dist / "generated" / "outputs" / sid / "trade.membin",
                        [("CZCE", "MA701", 0, 0, 1.0, 100.0, 20261223, t_ms)])

        cp = self.run_cmd([sys.executable, SCRIPTS_DIR / "convert_trades.py", "--dist", dist], cwd=dist)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertTrue((dist / "generated/outputs/futu_mm_ma_live/trades_membin_reconcile.csv").is_file())
        self.assertTrue((dist / "generated/outputs/futu_mm_ec_live/trades_membin_reconcile.csv").is_file())
        self.assertFalse((dist / "generated/outputs/futu_mm_ao_live/trades_membin_reconcile.csv").exists())

        # --in-place explicitly writes trades.csv
        cp2 = self.run_cmd([sys.executable, SCRIPTS_DIR / "convert_trades.py",
                            dist / "generated/outputs/futu_mm_ma_live/trade.membin", "--in-place"], cwd=dist)
        self.assertEqual(cp2.returncode, 0)
        self.assertTrue((dist / "generated/outputs/futu_mm_ma_live/trades.csv").is_file())


    def test_fallback_active_parser_no_pyyaml(self):
        mod = load_module("convert_trades_no_yaml", SCRIPTS_DIR / "convert_trades.py")
        cfg = self.tmp / "c.yaml"
        cfg.write_text(
            "strategies:\n  uft:\n"
            "    - active: true\n      id: s_ma\n"
            "    - active: false\n      id: s_ao\n"
            "    - id: s_ec\n      active: true\n",
            encoding="utf-8",
        )
        orig = mod.yaml
        try:
            mod.yaml = None
            ids = mod.parse_active_strategy_ids(str(cfg))
        finally:
            mod.yaml = orig
        self.assertEqual(ids, ["s_ma", "s_ec"])


class ReconcileBase(BaseTmpTest):
    def make_fixture_dist(self, root_level="info", trader_level="info", td=20261223):
        dist = self.tmp / "dist"
        (dist / "Logs" / "Trader").mkdir(parents=True, exist_ok=True)
        cfg = (
            "strategies:\n"
            "  uft:\n"
            "    - active: true\n"
            "      id: futu_mm_ma_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: CZCE.MA701\n"
            "          - code: CZCE.MA705\n"
            "    - active: true\n"
            "      id: futu_mm_ec_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: INE.ec2701\n"
            "    - active: false\n"
            "      id: futu_mm_ao_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: SHFE.ao2701\n"
        )
        (dist / "config.yaml").write_text(cfg, encoding="utf-8")
        logcfg = (
            "root:\n"
            f"  level: {root_level}\n"
            "  sinks:\n"
            "    - type: daily_file_sink\n"
            "      filename: Logs/Runner.log\n"
            "dyn_pattern:\n"
            "  trader:\n"
            f"    level: {trader_level}\n"
            "    sinks:\n"
            "      - type: daily_file_sink\n"
            "        filename: Logs/Trader/%s.log\n"
        )
        (dist / "logcfg.yaml").write_text(logcfg, encoding="utf-8")
        return dist

    @staticmethod
    def log_line(ts_str, chan, qty, price=3392, inst="CZCE.MA701", level="debug"):
        return (f"[{ts_str} - {level:<5}] [{chan}] Trade notified, instrument: {inst}, "
                f"usertag: wtp.{chan}.123, trdqty: {qty}, trdprice: {price}\n")


class TestReconcileJournals(ReconcileBase):
    def test_scenario_1_match_debug_enabled_exit0_and_trader_ctp_compat(self):
        dist = self.make_fixture_dist(root_level="debug", trader_level="debug", td=20261223)
        make_membin(dist / "generated/outputs/futu_mm_ma_live/trade.membin",
                    [("CZCE", "MA701", 0, 0, 1, 3392.0, 20261223, 1),
                     ("CZCE", "MA701", 1, 1, 1, 3393.0, 20261223, 2)])
        make_membin(dist / "generated/outputs/futu_mm_ec_live/trade.membin",
                    [("INE", "ec2701", 0, 0, 2, 4100.0, 20261223, 3)])
        # Both channels present (esunny & ctp pattern compatibility); MA gets MA fills, EC gets EC fills
        logf = dist / "Logs/Trader/trader_esunny_2026-12-23.log"
        logf.write_text(
            self.log_line("2026.12.23 10:00:01", "trader_esunny", 1, 3392, "CZCE.MA701") +
            self.log_line("2026.12.23 10:00:05", "trader_ctp", 1, 3393, "CZCE.MA701") +
            self.log_line("2026.12.23 10:00:10", "trader_esunny", 2, 4100, "INE.ec2701"),
            encoding="utf-8",
        )
        with AlertHTTPServer() as srv:
            cp = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                               "--config", dist / "config.yaml", "--dist", dist,
                               "--alert-url", srv.url], cwd=dist)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("sid=futu_mm_ma_live", cp.stdout)
        self.assertIn("sid=futu_mm_ec_live", cp.stdout)
        self.assertEqual(sum(1 for l in cp.stdout.splitlines() if l.startswith("RECONCILE sid=") and "status=OK" in l), 2)
        self.assertNotIn("status=MISMATCH", cp.stdout)
        self.assertNotIn("futu_mm_ao_live", cp.stdout)
        self.assertEqual(len(srv.received), 0)
        rlog = (dist / "Logs/reconcile.log").read_text(encoding="utf-8")
        self.assertIn("status=OK", rlog)

    def test_scenario_2_mismatch_debug_enabled_exit2_and_alert_and_url_off(self):
        dist = self.make_fixture_dist(root_level="debug", trader_level="debug")
        # MA journal has 2 rows total vol 5, log only has 1 fill vol 1 -> mismatch
        make_membin(dist / "generated/outputs/futu_mm_ma_live/trade.membin",
                    [("CZCE", "MA701", 0, 0, 2, 3392.0, 20261223, 1),
                     ("CZCE", "MA701", 0, 0, 3, 3392.0, 20261223, 2)])
        make_membin(dist / "generated/outputs/futu_mm_ec_live/trade.membin",
                    [("INE", "ec2701", 0, 0, 2, 4100.0, 20261223, 3)])
        logf = dist / "Logs/Runner_2026-12-23.log"  # root debug visible in Runner log
        logf.write_text(
            self.log_line("2026.12.23 10:00:01", "trader_esunny", 1, 3392, "CZCE.MA701") +
            self.log_line("2026.12.23 10:00:10", "trader_esunny", 2, 4100, "INE.ec2701"),
            encoding="utf-8",
        )
        with AlertHTTPServer() as srv:
            cp = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                               "--config", dist / "config.yaml", "--dist", dist,
                               "--alert-url", srv.url], cwd=dist)
            self.assertEqual(cp.returncode, 2, cp.stdout + cp.stderr)
            self.assertIn("status=MISMATCH", cp.stdout)
            self.assertEqual(len(srv.received), 1)
            path, body = srv.received[0]
            self.assertEqual(path, "/wd/alert")
            self.assertEqual(body["source"], "reconcile_journals")
            self.assertEqual(body["project"], "futu")
            self.assertIn("WD-RECONCILE-MISMATCH", body["message"])

        # --alert-url "" disables POST but still exits 2
        cp2 = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                            "--config", dist / "config.yaml", "--dist", dist,
                            "--alert-url", ""], cwd=dist)
        self.assertEqual(cp2.returncode, 2, cp2.stdout + cp2.stderr)

        # Unreachable loopback port: network failure does not change non-zero exit code
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            closed_port = s.getsockname()[1]
        cp3 = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                            "--config", dist / "config.yaml", "--dist", dist,
                            "--alert-url", f"http://127.0.0.1:{closed_port}/wd/alert",
                            "--alert-timeout", "1"], cwd=dist, timeout=20)
        self.assertEqual(cp3.returncode, 2, cp3.stdout + cp3.stderr)

    def test_scenario_3_info_level_no_debug_exit0_disabled_status_no_alert(self):
        # root=warn/info disables BOTH Runner log and Trader log debug (global m_logLevel gate + root logger level).
        # (root=debug,trader=info is deliberately NOT here: debug lines still go to Runner log via m_rootLogger,
        #  which is tested positively in scenario 1 / explicit Trader file test.)
        for root_lv, tr_lv, log_kind in [("info", "info", "runner"), ("warn", "debug", "runner")]:
            with self.subTest(root=root_lv, trader=tr_lv, kind=log_kind):
                d = self.tmp / f"d_{root_lv}_{tr_lv}_{log_kind}"
                # Build fixture inside subdir by temporarily re-rooting self.tmp? Use explicit fixture builder paths:
                (d / "Logs" / "Trader").mkdir(parents=True)
                (d / "config.yaml").write_text(
                    "strategies:\n  uft:\n"
                    "    - active: true\n      id: futu_mm_ma_live\n"
                    "      params:\n        contracts:\n          - code: CZCE.MA701\n",
                    encoding="utf-8",
                )
                (d / "logcfg.yaml").write_text(
                    f"root:\n  level: {root_lv}\ndyn_pattern:\n  trader:\n    level: {tr_lv}\n",
                    encoding="utf-8",
                )
                make_membin(d / "generated/outputs/futu_mm_ma_live/trade.membin",
                            [("CZCE", "MA701", 0, 0, 3, 3392.0, 20261223, 1)])
                # Auto-discovery picks Trader dir only when BOTH root and trader are debug;
                # otherwise it picks Runner_*.log (where root.level governs debug visibility).
                if root_lv in ("debug", "all") and tr_lv in ("debug", "all"):
                    lp = d / "Logs/Trader/trader_esunny_2026-12-23.log"
                else:
                    lp = d / "Logs/Runner_2026-12-23.log"
                lp.write_text("[2026.12.23 10:00:00 - info ] [trader_esunny] Trader module loaded\n", encoding="utf-8")

                with AlertHTTPServer() as srv:
                    cp = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                                       "--config", d / "config.yaml", "--dist", d,
                                       "--alert-url", srv.url], cwd=d)
                self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
                self.assertIn("status=INFO_DEBUG_TRADE_LOG_DISABLED", cp.stdout)
                self.assertNotIn("status=MISMATCH", cp.stdout)
                self.assertEqual(len(srv.received), 0, "must NOT alert MISMATCH when debug probe disabled")
                self.assertIn("INFO_DEBUG_TRADE_LOG_DISABLED", (d / "Logs/reconcile.log").read_text(encoding="utf-8"))

    def test_explicit_trader_file_requires_both_root_and_trader_debug(self):
        dist = self.make_fixture_dist(root_level="debug", trader_level="info")
        make_membin(dist / "generated/outputs/futu_mm_ma_live/trade.membin",
                    [("CZCE", "MA701", 0, 0, 2, 3392.0, 20261223, 1)])
        tf = dist / "Logs/Trader/trader_esunny_2026-12-23.log"
        tf.write_text("[2026.12.23 10:00:00 - info ] [trader_esunny] module loaded\n", encoding="utf-8")
        cp = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py", tf, "--strategy", "futu_mm_ma_live",
                           "--config", dist / "config.yaml", "--dist", dist,
                           "--alert-url", "", "--no-reconcile-log"], cwd=dist)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("status=INFO_DEBUG_TRADE_LOG_DISABLED", cp.stdout)
        (dist / "logcfg.yaml").write_text("root:\n  level: debug\ndyn_pattern:\n  trader:\n    level: debug\n", encoding="utf-8")
        cp2 = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py", tf, "--strategy", "futu_mm_ma_live",
                            "--config", dist / "config.yaml", "--dist", dist,
                            "--alert-url", "", "--no-reconcile-log"], cwd=dist)
        self.assertEqual(cp2.returncode, 2, cp2.stdout + cp2.stderr)
        self.assertIn("status=MISMATCH", cp2.stdout)

    def test_scenario_4_default_reads_active_ma_ec_not_ao_even_with_ao_log_fills(self):
        dist = self.make_fixture_dist(root_level="debug", trader_level="debug")
        make_membin(dist / "generated/outputs/futu_mm_ma_live/trade.membin",
                    [("CZCE", "MA701", 0, 0, 2, 3392.0, 20261223, 1)])
        make_membin(dist / "generated/outputs/futu_mm_ec_live/trade.membin",
                    [("INE", "ec2701", 0, 0, 1, 4100.0, 20261223, 2)])
        # Inactive AO has stale membin with lots of volume that would never match cleanly
        make_membin(dist / "generated/outputs/futu_mm_ao_live/trade.membin",
                    [("SHFE", "ao2701", 0, 0, 999, 3000.0, 20261223, 3)])
        logf = dist / "Logs/Trader/trader_esunny_2026-12-23.log"
        logf.write_text(
            self.log_line("2026.12.23 10:00:01", "trader_esunny", 2, 3392, "CZCE.MA701") +
            self.log_line("2026.12.23 10:00:05", "trader_esunny", 1, 4100, "INE.ec2701") +
            self.log_line("2026.12.23 10:00:07", "trader_esunny", 5, 3000, "SHFE.ao2701"),
            encoding="utf-8",
        )
        cp = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                           "--config", dist / "config.yaml", "--dist", dist,
                           "--alert-url", ""], cwd=dist)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("sid=futu_mm_ma_live", cp.stdout)
        self.assertIn("sid=futu_mm_ec_live", cp.stdout)
        self.assertNotIn("sid=futu_mm_ao_live", cp.stdout)
        self.assertIn("RECONCILE_SUMMARY status=OK strategies=2", cp.stdout)

        src = (DEP_DIR / "reconcile_journals.py").read_text(encoding="utf-8")
        self.assertNotIn("futu_mm_ao_live", src, "script source must not hardcode default ao strategy")

    def test_backward_compat_positional_and_month_end_date_fix(self):
        d = self.tmp / "compat"
        d.mkdir()
        # Journal td is 20270101 (night of 2026-12-31 21:05 belongs to next calendar day, not 20261232!)
        make_membin(d / "custom.membin",
                    [("SHFE", "ao2701", 0, 0, 2, 3000.0, 20270101, 1),
                     ("SHFE", "ao2701", 0, 0, 1, 3001.0, 20270101, 2)])
        log1 = d / "r1.log"
        log1.write_text(self.log_line("2026.12.31 21:05:01", "trader_ctp", 2, 3000, "SHFE.ao2701"), encoding="utf-8")
        log2 = d / "r2.log"
        log2.write_text(self.log_line("2026.12.31 21:06:01", "trader_ctp", 1, 3001, "SHFE.ao2701"), encoding="utf-8")
        logcfg = d / "logcfg.yaml"
        logcfg.write_text("root:\n  level: debug\ndyn_pattern:\n  trader:\n    level: debug\n", encoding="utf-8")

        cp = self.run_cmd([sys.executable, DEP_DIR / "reconcile_journals.py",
                           log1, log2, d / "custom.membin",
                           "--logcfg", logcfg, "--alert-url", "", "--no-reconcile-log"], cwd=d)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("td=20270101", cp.stdout)
        self.assertIn("status=OK", cp.stdout)

    def test_fallback_parser_without_pyyaml(self):
        mod = load_module("reconcile_no_yaml", DEP_DIR / "reconcile_journals.py")
        cfg = self.tmp / "c.yaml"
        cfg.write_text(
            "strategies:\n"
            "  uft:\n"
            "    - active: true\n"
            "      id: futu_mm_ma_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: CZCE.MA701\n"
            "    - active: false\n"
            "      id: futu_mm_ao_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: SHFE.ao2701\n"
            "    - active: true\n"
            "      id: futu_mm_ec_live\n",
            encoding="utf-8",
        )
        logcfg = self.tmp / "logcfg.yaml"
        logcfg.write_text(
            "root:\n"
            "  level: info\n"
            "  sinks:\n"
            "    - type: console_sink\n"
            "      level: debug\n"
            "dyn_pattern:\n"
            "  trader:\n"
            "    level: warn\n"
            "    sinks:\n"
            "      - type: file\n"
            "        level: debug\n",
            encoding="utf-8",
        )
        orig_yaml = mod.yaml
        try:
            mod.yaml = None
            res = mod.parse_active_strategies(str(cfg))
            lv = mod.read_logcfg_levels(str(logcfg))
        finally:
            mod.yaml = orig_yaml
        self.assertEqual(lv["root"], "info", f"logcfg root level parsed wrong: {lv}")
        self.assertEqual(lv["trader"], "warn", f"logcfg trader level parsed wrong (sinks child level must be ignored): {lv}")
        ids = [r["id"] for r in res]
        self.assertEqual(ids, ["futu_mm_ma_live", "futu_mm_ec_live"])
        ma = next(r for r in res if r["id"] == "futu_mm_ma_live")
        self.assertIn("CZCE.MA701", ma["codes"])


class TestValidateMannual(BaseTmpTest):
    def run_val(self, text):
        p = self.tmp / "mannual.yaml"
        p.write_text(text, encoding="utf-8")
        before_bytes = p.read_bytes()
        before_mtime = p.stat().st_mtime_ns
        cp = self.run_cmd([sys.executable, DEP_DIR / "validate_mannual.py", p])
        self.assertEqual(p.read_bytes(), before_bytes, "validator must never modify file content")
        self.assertEqual(p.stat().st_mtime_ns, before_mtime, "validator must never touch/rename file")
        self.assertFalse((self.tmp / "mannual.yaml.bak").exists())
        self.assertEqual(list(self.tmp.glob("mannual.yaml.*")), [], "validator must never rename mannual.yaml")
        return cp

    def test_valid_fixture_exit0_and_warnings(self):
        cp = self.run_val(
            "details:\n"
            "  - exchg: CZCE\n    code: MA701\n    direct: 0\n    volume: 5\n    openprice: 3400.0\n"
            "  - exchg: CZCE\n    code: MA701\n    direct: 1\n    volume: 2\n    openprice: 3390.0\n"
            "  - exchg: INE\n    code: ec2701\n    direct: 1\n    volume: 4\n    openprice: 4100\n"
        )
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("VALIDATE OK", cp.stdout)
        self.assertIn("规范化行数=3", cp.stdout)
        self.assertIn("CZCE.MA701", cp.stdout)
        self.assertIn("net=+3.00", cp.stdout)
        self.assertIn("INE.ec2701", cp.stdout)
        self.assertIn("同日盘中不会重载", cp.stdout)
        self.assertIn("position.membin", cp.stdout)
        self.assertIn("假成功/吞文件", cp.stdout)

    def test_invalid_fixtures_exit_nonzero(self):
        cases = {
            "bad_yaml": "details: [unclosed\n  - : [",
            "neg_volume": "details:\n  - {exchg: CZCE, code: MA701, direct: 0, volume: -2}\n",
            "nan_volume": "details:\n  - {exchg: CZCE, code: MA701, direct: 0, volume: .nan}\n",
            "str_volume": "details:\n  - {exchg: CZCE, code: MA701, direct: 0, volume: abc}\n",
            "bool_volume": "details:\n  - {exchg: CZCE, code: MA701, direct: 0, volume: true}\n",
            "bad_direct": "details:\n  - {exchg: CZCE, code: MA701, direct: 2, volume: 1}\n",
            "direction_alias_trap": "details:\n  - {exchg: CZCE, code: MA701, direction: 1, volume: 1}\n",
            "missing_details": "foo: 1\n",
            "empty_details": "details: []\n",
            "non_dict_item": "details:\n  - hello\n",
            "top_list": "- a\n- b\n",
        }
        for name, text in cases.items():
            with self.subTest(case=name):
                cp = self.run_val(text)
                self.assertNotEqual(cp.returncode, 0, f"{name} unexpectedly passed:\n{cp.stdout}")


class MockBridgeTCPServer:
    """Hermetic local UiBridge mock speaking the real FutuUiBridge TCP JSON-lines handshake."""

    def __init__(self, sid, token, contracts):
        self.sid = sid
        self.token = token
        self.contracts = contracts
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.sock.listen(16)
        self._stop = False
        self._t = threading.Thread(target=self._serve, daemon=True)

    def __enter__(self):
        self._t.start()
        return self

    def __exit__(self, *exc):
        self._stop = True
        try:
            self.sock.close()
        except Exception:
            pass
        self._t.join(timeout=2.0)

    def _serve(self):
        self.sock.settimeout(0.2)
        while not self._stop:
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                conn.settimeout(1.5)
                conn.sendall((json.dumps({
                    "type": "hello", "sid": self.sid, "auth_required": bool(self.token),
                    "interval_ms": 1000, "ts": int(time.time() * 1000),
                }) + "\n").encode("utf-8"))
                buf = b""
                while b"\n" not in buf:
                    ch = conn.recv(4096)
                    if not ch:
                        break
                    buf += ch
                snap = {
                    "type": "snapshot", "sid": self.sid, "ts": int(time.time() * 1000),
                    "contracts": self.contracts,
                }
                out = (json.dumps({"type": "authed", "ok": True}) + "\n" + json.dumps(snap) + "\n").encode("utf-8")
                conn.sendall(out)
                time.sleep(0.05)
            except Exception:
                pass
            finally:
                try:
                    conn.close()
                except Exception:
                    pass


class TestChannelWatchdog(BaseTmpTest):
    def setUp(self):
        super().setUp()
        self.mockbin = self.tmp / "mockbin"
        # pgrep controlled by MOCK_PROC_RUNNING: prints fake pid only when =1
        write_exe(self.mockbin / "pgrep",
                  "#!/usr/bin/env bash\nif [ \"${MOCK_PROC_RUNNING:-1}\" = \"1\" ]; then echo 999999; exit 0; fi\nexit 1\n")
        write_exe(self.mockbin / "logger", "#!/usr/bin/env bash\nexit 0\n")
        self.script = DEP_DIR / "channel_watchdog.sh"

    def run_wd(self, dist, hm, dow, now_epoch, extra_env=None, alert_url="http://127.0.0.1:1/wd/alert"):
        env = {
            "PATH": f"{self.mockbin}:{os.environ['PATH']}",
            "WD_TEST_HM": str(hm),
            "WD_TEST_DOW": str(dow),
            "WD_NOW_EPOCH": str(now_epoch),
            "WD_ALERT_URL": alert_url,
            "MOCK_PROC_RUNNING": "1",
        }
        if extra_env:
            env.update(extra_env)
        return self.run_cmd(["bash", self.script, dist], env=env, cwd=dist)

    def make_runner_log(self, dist, lines, mtime_epoch):
        logdir = Path(dist) / "Logs"
        logdir.mkdir(parents=True, exist_ok=True)
        now_str = time.strftime("%Y-%m-%d", time.localtime(mtime_epoch))
        p = logdir / f"Runner_{now_str}.log"
        p.write_text("".join(lines), encoding="utf-8")
        os.utime(p, (mtime_epoch, mtime_epoch))
        return p

    @staticmethod
    def ts_fmt(epoch, with_bracket=True):
        s = time.strftime("%Y.%m.%d %H:%M:%S", time.localtime(epoch))
        return f"[{s} - info ]" if with_bracket else s

    def test_saturday_2130_no_md_down_or_pipeline_dark_and_sunday_2130_md_down(self):
        now = int(time.time())
        # 1) Saturday 21:30 (DOW=6, HM=2130): stale QUOTE >600s ago and stale log mtime -> NO MD-DOWN / PIPELINE-DARK
        d_sat = self.tmp / "sat_dist"
        (d_sat / "tdtraders.yaml").parent.mkdir(parents=True)
        (d_sat / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        self.make_runner_log(d_sat, [f"{self.ts_fmt(now - 900)} [QUOTE] mid=100\n"], now - 900)
        with AlertHTTPServer() as srv:
            cp = self.run_wd(d_sat, 2130, 6, now, alert_url=srv.url)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        alog = d_sat / "Logs/channel_watchdog.log"
        txt = alog.read_text(encoding="utf-8") if alog.exists() else ""
        self.assertNotIn("WD-MD-DOWN", txt)
        self.assertNotIn("WD-PIPELINE-DARK", txt)
        self.assertEqual(len(srv.received), 0)

        # 2) Sunday 21:30 (DOW=7, HM=2130): MA night contract silent -> MD-DOWN fires for MA only;
        #    EC day-only contract stale too but NOT in its trading session at 21:30 -> must NOT fire for EC.
        d_sun = self.tmp / "sun_dist"
        self.make_runner_log(d_sun, [f"{self.ts_fmt(now - 5)} [BILATERAL_STATS] ts=2130 type=periodic\n"], now - 5)
        with MockBridgeTCPServer("futu_mm_ma_live", "tok_ma", [
            {"code": "CZCE.MA701", "md_age_ms": 900000},
        ]) as b_ma, MockBridgeTCPServer("futu_mm_ec_live", "tok_ec", [
            {"code": "INE.ec2701", "md_age_ms": 900000},
        ]) as b_ec, AlertHTTPServer() as srv:
            self.write_md_cfg(d_sun, [
                ("futu_mm_ma_live", b_ma.port, "tok_ma"),
                ("futu_mm_ec_live", b_ec.port, "tok_ec"),
            ])
            cp2 = self.run_wd(d_sun, 2130, 7, now, alert_url=srv.url)
        self.assertEqual(cp2.returncode, 0, cp2.stdout + cp2.stderr)
        txt2 = (d_sun / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-MD-DOWN", txt2)
        md_posts = [b for _, b in srv.received if "WD-MD-DOWN" in b.get("message", "")]
        self.assertEqual(len(md_posts), 1, md_posts)
        self.assertIn("CZCE.MA701", md_posts[0]["message"])
        self.assertNotIn("INE.ec2701", md_posts[0]["message"])
        self.assertNotIn("all contracts silent", md_posts[0]["message"])
        self.assertEqual(md_posts[0]["source"], "channel_watchdog")
        self.assertEqual(md_posts[0]["project"], "futu")

    def write_md_cfg(self, dist, specs):
        Path(dist).mkdir(parents=True, exist_ok=True)
        (Path(dist) / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        (Path(dist) / "common").mkdir(parents=True, exist_ok=True)
        (Path(dist) / "common" / "commodities.json").write_text(json.dumps({
            "CZCE": {"MA": {"session": "MA_SESS"}},
            "INE": {"ec": {"session": "EC_SESS"}},
        }), encoding="utf-8")
        (Path(dist) / "common" / "sessions.json").write_text(json.dumps({
            "MA_SESS": {"sections": [{"from": 2100, "to": 2300}, {"from": 900, "to": 1500}]},
            "EC_SESS": {"sections": [{"from": 900, "to": 1500}]},
        }), encoding="utf-8")
        uft = []
        for sid, port, token in specs:
            codes = ["CZCE.MA701"] if sid.endswith("ma_live") else ["INE.ec2701"]
            uft.append({
                "id": sid, "active": True,
                "params": {"ui": {"enabled": True, "port": port, "token": token},
                           "contracts": [{"code": c} for c in codes]},
            })
        (Path(dist) / "config.yaml").write_text(json.dumps({
            "basefiles": {"commodity": "./common/commodities.json", "session": "./common/sessions.json"},
            "strategies": {"uft": uft},
        }), encoding="utf-8")

    def test_md_down_info_log_without_quote_fresh_no_false_alarm_and_per_code_isolation(self):
        now = int(time.time())
        # No [QUOTE] at all in Runner log (logcfg=info reality) + fresh bridges -> ZERO false MD-DOWN.
        d = self.tmp / "md_info_ok"
        self.make_runner_log(d, [f"{self.ts_fmt(now - 5)} [BILATERAL_STATS] ts=1000 type=periodic\n"], now - 5)
        with MockBridgeTCPServer("futu_mm_ma_live", "t1", [
            {"code": "CZCE.MA701", "md_age_ms": 5000},
        ]) as b_ma, MockBridgeTCPServer("futu_mm_ec_live", "t2", [
            {"code": "INE.ec2701", "md_age_ms": 6000},
        ]) as b_ec:
            self.write_md_cfg(d, [("futu_mm_ma_live", b_ma.port, "t1"), ("futu_mm_ec_live", b_ec.port, "t2")])
            with AlertHTTPServer() as srv:
                cp = self.run_wd(d, 1000, 3, now, alert_url=srv.url)
            self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
            self.assertFalse((d / "Logs/channel_watchdog.log").exists(),
                             (d / "Logs/channel_watchdog.log").read_text() if (d / "Logs/channel_watchdog.log").exists() else "")
            self.assertEqual(len([b for _, b in srv.received if "MD-DOWN" in b.get("message", "")]), 0)

        # Only MA705-like second MA contract stale -> only that code reported, sibling fresh code untouched.
        d2 = self.tmp / "md_partial_stale"
        self.make_runner_log(d2, [f"{self.ts_fmt(now - 5)} [BILATERAL_STATS] ts=1000 type=periodic\n"], now - 5)
        with MockBridgeTCPServer("futu_mm_ma_live", "t1", [
            {"code": "CZCE.MA701", "md_age_ms": 4000},
            {"code": "CZCE.MA705", "md_age_ms": 800000},
        ]) as b_ma2:
            self.write_md_cfg(d2, [("futu_mm_ma_live", b_ma2.port, "t1")])
            with AlertHTTPServer() as srv:
                cp2 = self.run_wd(d2, 1000, 3, now, alert_url=srv.url)
            self.assertEqual(cp2.returncode, 0, cp2.stdout + cp2.stderr)
            md_posts = [b for _, b in srv.received if "WD-MD-DOWN" in b.get("message", "")]
            self.assertEqual(len(md_posts), 1, md_posts)
            self.assertIn("CZCE.MA705", md_posts[0]["message"])
            self.assertNotIn("contract CZCE.MA701 ", md_posts[0]["message"])
            txt = (d2 / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
            self.assertEqual(txt.count("WD-MD-DOWN"), 1)

    def test_alert_dedup_subkey_keeps_distinct_strategies_and_td_ready_stuck(self):
        now = int(time.time())
        # Two different strategies both stuck in ERROR-PAUSED in the same 30min window -> BOTH alerted.
        d = self.tmp / "ep_two_sids"
        lines = [f"{self.ts_fmt(now - 5)} [BILATERAL_STATS] t\n"]
        for sid in ("futu_mm_ma_live", "futu_mm_ec_live"):
            for ago in (90, 60, 30):
                lines.append(f"{self.ts_fmt(now - ago)} UftFutuMmStrategy[{sid}] Quoting ERROR-PAUSED (count=1000/threshold=1000)\n")
        self.make_runner_log(d, lines, now)
        self.run_wd(d, 1000, 3, now, extra_env={"WD_SKIP_MD_CHECK": "1"})
        txt = (d / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("futu_mm_ma_live", txt)
        self.assertIn("futu_mm_ec_live", txt)
        self.assertEqual(txt.count("WD-QUOTING-ERROR-PAUSE"), 2, txt)

        # Esunny TD-READY-STUCK: login succeed 120s ago, no Trading channel ready after -> fires even before in_session/break.
        d2 = self.tmp / "ready_stuck"
        self.make_runner_log(d2, [
            f"{self.ts_fmt(now - 120)} [TraderEsunny] Trader login succeed, trading date: 20261224\n",
            f"{self.ts_fmt(now - 2)} [BILATERAL_STATS] t\n",
        ], now)
        self.run_wd(d2, 1000, 3, now, extra_env={"WD_SKIP_MD_CHECK": "1"})
        t2 = (d2 / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-TD-READY-STUCK", t2, t2)

        # Negative control: Trading channel ready after login -> no TD-READY-STUCK.
        d3 = self.tmp / "ready_ok"
        self.make_runner_log(d3, [
            f"{self.ts_fmt(now - 120)} [TraderEsunny] Trader login succeed, trading date: 20261224\n",
            f"{self.ts_fmt(now - 110)} [TraderEsunny] Trading channel ready\n",
            f"{self.ts_fmt(now - 2)} [BILATERAL_STATS] t\n",
        ], now)
        self.run_wd(d3, 1000, 3, now, extra_env={"WD_SKIP_MD_CHECK": "1"})
        p3 = d3 / "Logs/channel_watchdog.log"
        t3 = p3.read_text(encoding="utf-8") if p3.exists() else ""
        self.assertNotIn("WD-TD-READY-STUCK", t3)

    def test_td_dead_failure_patterns_after_success_and_before_in_session_check(self):
        now = int(time.time())
        patterns = [
            "[TraderEsunny] Login initialization failed:1001 (retry 1/3)",
            "[TraderEsunny] Login initialization FAILED_FINAL:1001 after 3 retries",
            "[trader_esunny] Login failed: 75",
        ]
        for i, fail_msg in enumerate(patterns):
            for hm in (1000, 2305):  # also test outside in_session (23:05 > 22:55) not swallowed
                with self.subTest(pat=fail_msg, hm=hm):
                    d = self.tmp / f"td_{i}_{hm}"
                    (d / "tdtraders.yaml").mkdir(parents=True, exist_ok=False)
                    # mkdir parent Logs and write tdtraders.yaml
                    (d / "tdtraders.yaml").rmdir()
                    (d / "Logs").mkdir(parents=True)
                    (d / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
                    logp = self.make_runner_log(d, [
                        f"{self.ts_fmt(now - 180)} [TraderEsunny][acc] Login succeed...,TradeDate:20261223\n",
                        f"{self.ts_fmt(now - 60, False).replace('info', 'error')} {fail_msg}\n".replace(
                            self.ts_fmt(now - 60, False), self.ts_fmt(now - 60)),
                        f"{self.ts_fmt(now - 5)} [QUOTE] tick\n",
                    ], now)
                    # Fix second line cleanly with proper prefix
                    lines = logp.read_text(encoding="utf-8").splitlines()
                    lines[1] = f"{self.ts_fmt(now - 60)} {fail_msg}"
                    logp.write_text("\n".join(lines) + "\n", encoding="utf-8")
                    os.utime(logp, (now, now))

                    cp = self.run_wd(d, hm, 3, now)
                    self.assertEqual(cp.returncode, 0)
                    txt = (d / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
                    self.assertIn("WD-TD-DEAD", txt, f"missing TD-DEAD for {fail_msg}:\n{txt}")

    def test_td_dead_not_fired_when_success_after_failure(self):
        now = int(time.time())
        d = self.tmp / "td_ok"
        (d / "Logs").mkdir(parents=True)
        (d / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        self.make_runner_log(d, [
            f"{self.ts_fmt(now - 180)} [trader_ctp] Login failed: ErrorID=75\n",
            f"{self.ts_fmt(now - 60)} [trader_ctp] Trader login succeed, trading date: 20261223\n",
            f"{self.ts_fmt(now - 5)} [QUOTE] tick\n",
        ], now)
        cp = self.run_wd(d, 1000, 3, now)
        self.assertEqual(cp.returncode, 0)
        alog = d / "Logs/channel_watchdog.log"
        txt = alog.read_text(encoding="utf-8") if alog.exists() else ""
        self.assertNotIn("WD-TD-DEAD", txt)

    def test_settlement_stuck_ctp_only(self):
        now = int(time.time())
        # Esunny config: even if string appears, must NOT fire
        d_es = self.tmp / "es_settle"
        (d_es / "Logs").mkdir(parents=True)
        (d_es / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        self.make_runner_log(d_es, [
            f"{self.ts_fmt(now - 600)} [TraderEsunny] Querying confirming state\n",
            f"{self.ts_fmt(now - 5)} [QUOTE] tick\n",
        ], now)
        self.run_wd(d_es, 1000, 3, now)
        alog = d_es / "Logs/channel_watchdog.log"
        txt = alog.read_text(encoding="utf-8") if alog.exists() else ""
        self.assertNotIn("WD-SETTLEMENT-STUCK", txt)

        # CTP config: fires when Querying confirming state after channel ready
        d_ctp = self.tmp / "ctp_settle"
        (d_ctp / "Logs").mkdir(parents=True)
        (d_ctp / "tdtraders.yaml").write_text("traders:\n  - module: TraderCTP\n", encoding="utf-8")
        self.make_runner_log(d_ctp, [
            f"{self.ts_fmt(now - 900)} [TraderCTP] Trading channel ready\n",
            f"{self.ts_fmt(now - 600)} [TraderCTP] Querying confirming state\n",
            f"{self.ts_fmt(now - 5)} [QUOTE] tick\n",
        ], now)
        self.run_wd(d_ctp, 1000, 3, now)
        txt2 = (d_ctp / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-SETTLEMENT-STUCK", txt2)

    def test_no_process_duty_and_maintenance_window_exemption(self):
        now = int(time.time())
        # 20:30 is in 20:00-20:42 planned maintenance exemption -> NO NO-PROCESS even with pgrep empty
        d1 = self.tmp / "np_maint"
        (d1 / "Logs").mkdir(parents=True)
        (d1 / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        self.make_runner_log(d1, [f"{self.ts_fmt(now - 5)} [QUOTE] t\n"], now)
        self.run_wd(d1, 2030, 3, now, extra_env={"MOCK_PROC_RUNNING": "0"})
        p1 = d1 / "Logs/channel_watchdog.log"
        t1 = p1.read_text(encoding="utf-8") if p1.exists() else ""
        self.assertNotIn("WD-NO-PROCESS", t1)

        # 21:20 (in duty window, not maintenance) with pgrep empty -> NO-PROCESS fires; at Saturday 10:00 -> NO NO-PROCESS
        d2 = self.tmp / "np_duty"
        (d2 / "Logs").mkdir(parents=True)
        (d2 / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        self.make_runner_log(d2, [f"{self.ts_fmt(now - 5)} [QUOTE] t\n"], now)
        self.run_wd(d2, 2120, 3, now, extra_env={"MOCK_PROC_RUNNING": "0"})
        t2 = (d2 / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-NO-PROCESS", t2)

    def test_error_paused_loop_and_closeout_failed_probes(self):
        now = int(time.time())
        # ERROR-PAUSED 3 times within 3 min, no auto-resumed after last -> fires for that sid
        d = self.tmp / "ep_pause"
        (d / "Logs").mkdir(parents=True)
        (d / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        lines = [
            f"{self.ts_fmt(now - 5)} [QUOTE] t\n",
            f"{self.ts_fmt(now - 90)} UftFutuMmStrategy[futu_mm_ma_live] Quoting ERROR-PAUSED due to consecutive order errors\n",
            f"{self.ts_fmt(now - 60)} UftFutuMmStrategy[futu_mm_ma_live] Quoting ERROR-PAUSED due to consecutive order errors\n",
            f"{self.ts_fmt(now - 30)} UftFutuMmStrategy[futu_mm_ma_live] Quoting ERROR-PAUSED due to consecutive order errors\n",
        ]
        self.make_runner_log(d, lines, now)
        self.run_wd(d, 1000, 3, now)
        txt = (d / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-QUOTING-ERROR-PAUSE", txt)
        self.assertIn("futu_mm_ma_live", txt)

        # Negative control: auto-resumed after last pause -> no alert
        d2 = self.tmp / "ep_resumed"
        (d2 / "Logs").mkdir(parents=True)
        (d2 / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        lines2 = lines[:-1] + [
            f"{self.ts_fmt(now - 30)} UftFutuMmStrategy[futu_mm_ma_live] Quoting ERROR-PAUSED due to consecutive order errors\n",
            f"{self.ts_fmt(now - 20)} UftFutuMmStrategy[futu_mm_ma_live] Quoting auto-resumed after 20000ms\n",
        ]
        self.make_runner_log(d2, lines2, now)
        self.run_wd(d2, 1000, 3, now)
        p2 = d2 / "Logs/channel_watchdog.log"
        t2 = p2.read_text(encoding="utf-8") if p2.exists() else ""
        self.assertNotIn("WD-QUOTING-ERROR-PAUSE", t2)

        # CLOSEOUT_FAILED_FINAL outside in_session (22:58 after 22:55 window end) -> still reported
        d3 = self.tmp / "co_fail"
        (d3 / "Logs").mkdir(parents=True)
        (d3 / "tdtraders.yaml").write_text("traders:\n  - module: TraderEsunny\n", encoding="utf-8")
        self.make_runner_log(d3, [
            f"{self.ts_fmt(now - 60)} [RISK] CLOSEOUT_FAILED_FINAL: Closeout retries exhausted (10/10)\n",
        ], now)
        self.run_wd(d3, 2258, 3, now)
        t3 = (d3 / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-CLOSEOUT-FAILED", t3)


class TestWtRestart(BaseTmpTest):
    def test_lib_only_cron_comment_and_pid_filtering(self):
        script = DEP_DIR / "wt_restart.sh"
        cron_text = (
            "40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh >> /tmp/r.log 2>&1\n"
            "40 20 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh\n"
            "# 40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh (already disabled)\n"
            "40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart_option.sh\n"
            "*/2 * * * * /home/ubuntu/projects/wondertrader/dist/monitor/channel_watchdog.sh\n"
        )
        bash_code = (
            "export WT_RESTART_LIB_ONLY=1\n"
            f"source '{script}'\n"
            "comment_restart_cron_lines 3\n"
        )
        cp = self.run_cmd(["bash", "-c", bash_code], input_text=cron_text)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        lines = cp.stdout.splitlines()
        self.assertEqual(len(lines), 5)
        self.assertTrue(lines[0].startswith("# DISABLED-LOGINFAIL-"), lines[0])
        self.assertTrue(lines[1].startswith("# DISABLED-LOGINFAIL-"), lines[1])
        self.assertIn("40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh", lines[0])
        self.assertEqual(lines[2], "# 40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh (already disabled)")
        self.assertEqual(lines[3], "40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart_option.sh")
        self.assertEqual(lines[4], "*/2 * * * * /home/ubuntu/projects/wondertrader/dist/monitor/channel_watchdog.sh")

        # find_matching_pids filters by exe/cmdline (exclude other directory instances)
        dist = self.tmp / "mydist"
        fake_proc = self.tmp / "fakeproc"
        fake_proc.mkdir()
        (fake_proc / "101.exe").write_text(str(dist / "WtUftRunner"))
        (fake_proc / "102.exe").write_text("/other/dist/WtUftRunner")
        (fake_proc / "102.cmdline").write_text("/other/dist/WtUftRunner -c /other/dist/config.yaml")
        (fake_proc / "103.exe").write_text("/weird/launcher")
        (fake_proc / "103.cmdline").write_text(f"bash {dist}/config.yaml")
        mockbin = self.tmp / "mockbin"
        write_exe(mockbin / "pgrep", "#!/usr/bin/env bash\nprintf '101\\n102\\n103\\n999\\n'\n")
        cp2 = self.run_cmd(
            ["bash", "-c", f"export WT_RESTART_LIB_ONLY=1; source '{script}'; find_matching_pids"],
            env={"WT_DIST": dist, "WT_PROC_FAKE_DIR": fake_proc, "PATH": f"{mockbin}:{os.environ['PATH']}"},
        )
        self.assertEqual(cp2.stdout.split(), ["101", "103"], cp2.stdout + cp2.stderr)

    def test_lib_only_stop_old_timeout_and_kill9_fail_closed(self):
        script = DEP_DIR / "wt_restart.sh"
        code_clean = r'''
set -u
export WT_RESTART_LIB_ONLY=1
source "$1"
DIST="/fake/dist"
ALERT_LOG="$2/alerts.log"
KDIR="$2"
MODE="$3"
state="501 502"
sleep() { :; }
kill() {
    echo "KILL $*" >> "$KDIR/kill.log"
    if [ "$MODE" = "normal" ] || { [ "$MODE" = "kill9" ] && [[ "$*" == *"-9"* ]]; }; then
        state=""
    fi
    return 0
}
pgrep() { for x in $state; do echo "$x"; done; }
pid_exe_path() { echo "$DIST/WtUftRunner"; }
pid_cmdline_str() { echo ""; }
if stop_old_instances; then echo "STOP_OK"; else echo "STOP_FAIL"; fi
'''
        d1 = self.tmp / "case_normal"
        d1.mkdir()
        cp1 = self.run_cmd(["bash", "-c", code_clean, "bash", script, d1, "normal"])
        self.assertIn("STOP_OK", cp1.stdout, cp1.stderr)
        klog1 = (d1 / "kill.log").read_text(encoding="utf-8")
        self.assertIn("KILL 501 502", klog1)
        self.assertNotIn("-9", klog1)

        d2 = self.tmp / "case_kill9"
        d2.mkdir()
        cp2 = self.run_cmd(["bash", "-c", code_clean, "bash", script, d2, "kill9"])
        self.assertIn("STOP_OK", cp2.stdout, cp2.stderr)
        self.assertIn("-9", (d2 / "kill.log").read_text(encoding="utf-8"))

        d3 = self.tmp / "case_stuck"
        d3.mkdir()
        cp3 = self.run_cmd(["bash", "-c", code_clean, "bash", script, d3, "stuck"])
        self.assertIn("STOP_FAIL", cp3.stdout, cp3.stderr)
        self.assertIn("WD-RESTART-FAIL", (d3 / "alerts.log").read_text(encoding="utf-8"))

    def _make_e2e_env(self, dist, mode, with_mock_crontab=True):
        mockbin = self.tmp / f"mockbin_{mode}_{abs(hash(str(dist))) % 100000}"
        state_dir = self.tmp / f"state_{mockbin.name}"
        state_dir.mkdir(parents=True)
        fake_proc = state_dir / "fake_proc"
        fake_proc.mkdir()
        proc_file = state_dir / "pids"
        proc_file.write_text("")
        kill_log = state_dir / "kill.log"
        kill_log.write_text("")

        # BASH_ENV provides mock pgrep/kill/logger functions (script does not define these names)
        bash_env = write_exe(state_dir / "env_hook.sh", r'''
pgrep() {
    if [ "${1:-}" = "-x" ]; then
        [ -f "$MOCK_PROC_FILE" ] && cat "$MOCK_PROC_FILE"
        return 0
    fi
    return 0
}
kill() {
    local sig="TERM"
    local pids=()
    for a in "$@"; do
        case "$a" in
            -9|-KILL) sig="KILL" ;;
            -*) ;;
            *) pids+=("$a") ;;
        esac
    done
    echo "$sig ${pids[*]}" >> "$MOCK_KILL_LOG"
    if [ "${MOCK_DIE_ON_TERM:-1}" = "1" ] || [ "$sig" = "KILL" ]; then
        for p in "${pids[@]}"; do
            if [ -f "$MOCK_PROC_FILE" ]; then
                grep -vx "$p" "$MOCK_PROC_FILE" > "$MOCK_PROC_FILE.tmp" 2>/dev/null || true
                mv "$MOCK_PROC_FILE.tmp" "$MOCK_PROC_FILE"
            fi
        done
    fi
    return 0
}
logger() { return 0; }
''')

        # Mock start.sh writes fake proc entries and appends login lines to Logs/Runner_<today>.log
        write_exe(Path(dist) / "start.sh", r'''#!/usr/bin/env bash
set -u
FAKE_DIR="$WT_PROC_FAKE_DIR"
: > "$MOCK_PROC_FILE"
for p in $MOCK_NEW_PIDS; do
    printf '%s' "$MOCK_DIST/WtUftRunner" > "$FAKE_DIR/$p.exe"
    printf '%s' "$MOCK_DIST/WtUftRunner -c $MOCK_DIST/config.yaml" > "$FAKE_DIR/$p.cmdline"
    echo "$p" >> "$MOCK_PROC_FILE"
done
sleep "${MOCK_LOGIN_DELAY:-0.2}"
LOG="$MOCK_DIST/Logs/Runner_$(date +%F).log"
mkdir -p "$MOCK_DIST/Logs"
TS="$(date '+%Y.%m.%d %H:%M:%S')"
case "$MOCK_START_MODE" in
    success)
        echo "[$TS - info ] [trader_esunny] Login succeed..." >> "$LOG"
        ;;
    fail_init)
        echo "[$TS - error] [TraderEsunny] Login initialization failed:1001 (retry 1/3)" >> "$LOG"
        ;;
    fail_final)
        echo "[$TS - error] [TraderEsunny] Login initialization FAILED_FINAL:1001 after 3 retries — trading channel dead until next restart" >> "$LOG"
        ;;
    fail_classic)
        echo "[$TS - error] [trader_ctp] Login failed: ErrorID=75" >> "$LOG"
        ;;
esac
exit 0
''')
        # Keep a pre-start PID entry for an "old" process (different pid so new start overwrites)
        proc_file.write_text("4001\n")
        (fake_proc / "4001.exe").write_text(f"{dist}/WtUftRunner")
        (fake_proc / "4001.cmdline").write_text(f"{dist}/WtUftRunner -c {dist}/config.yaml")

        env = {
            "BASH_ENV": str(bash_env),
            "PATH": f"{mockbin}:{os.environ['PATH']}",
            "WT_DIST": str(dist),
            "WT_PROC_FAKE_DIR": str(fake_proc),
            "WT_FAIL_COUNT_FILE": str(state_dir / "fail_count"),
            "WT_START_LOG": str(state_dir / "nohup.log"),
            "WT_START_LOG_LINK": str(state_dir / "latest_link"),
            "WT_CTP_FLOW_DIR": str(state_dir / "ctp_flow"),
            "WT_SKIP_TMP_CLEANUP": "1",
            "WT_DUPKEY_CHECKER": str(SCRIPTS_DIR / "check_yaml_dupkeys.py"),
            "WT_LOGIN_WAIT_SEC": "6",
            "WT_LOGIN_POLL_SEC": "1",
            "WT_CRONTAB_CMD": str(state_dir / "mock_crontab.sh"),
            "MOCK_PROC_FILE": str(proc_file),
            "MOCK_KILL_LOG": str(kill_log),
            "MOCK_FAKE_PROC_DIR": str(fake_proc),
            "MOCK_DIST": str(dist),
            "MOCK_START_MODE": mode,
            "MOCK_NEW_PIDS": "5001",
        }

        # Mock crontab command file (never calls real crontab)
        cron_file = state_dir / "crontab.txt"
        cron_file.write_text(
            "40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh >> /tmp/r.log 2>&1\n"
            "40 20 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh\n"
            "40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart_option.sh\n"
            "# 40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh (pre-commented)\n",
            encoding="utf-8",
        )
        write_exe(state_dir / "mock_crontab.sh", r'''#!/usr/bin/env bash
set -u
if [ "${1:-}" = "-l" ]; then
    cat "$MOCK_CRONTAB_FILE"
    exit 0
fi
# crontab - reads stdin (write temp then atomic rename, no self-truncate race)
cat > "$MOCK_CRONTAB_FILE.new"
mv "$MOCK_CRONTAB_FILE.new" "$MOCK_CRONTAB_FILE"
exit 0
''')
        env["MOCK_CRONTAB_FILE"] = str(cron_file)
        return env, state_dir, cron_file, proc_file

    def test_e2e_slow_login_success_clears_fail_count_and_reads_only_new_bytes(self):
        dist = self.tmp / "e2e_success"
        (dist / "Logs").mkdir(parents=True)
        (dist / "config.yaml").write_text("anchorCode: MA701\nstrategies:\n  uft: []\n", encoding="utf-8")
        # Pre-existing Runner log has an OLD failure line BEFORE start; byte-offset reading must ignore it
        rlog = dist / "Logs" / f"Runner_{time.strftime('%Y-%m-%d')}.log"
        rlog.write_text("[2026.12.23 09:00:00 - error] [trader_ctp] Login failed: OLD_PRE_START_FAILURE\n", encoding="utf-8")

        env, state_dir, _, _ = self._make_e2e_env(dist, "success")
        env["MOCK_LOGIN_DELAY"] = "1.2"  # slower than first check -> proves polling catches success after delay
        (Path(env["WT_FAIL_COUNT_FILE"])).write_text("2\n")
        env["TMPDIR"] = str(state_dir / "tmpdir")
        Path(env["TMPDIR"]).mkdir(parents=True, exist_ok=True)
        with AlertHTTPServer() as srv:
            env["WT_ALERT_URL"] = srv.url
            cp = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("登录成功", cp.stdout)
        self.assertNotIn("unbound variable", cp.stderr)
        self.assertEqual(list(Path(env["TMPDIR"]).glob("wt_restart_state.*")), [])
        self.assertEqual(Path(env["WT_FAIL_COUNT_FILE"]).read_text().strip(), "0")
        posts = [b for _, b in srv.received]
        self.assertFalse(any("WD-TD-LOGIN-FAIL" in b.get("message", "") for b in posts))
        # Old process 4001 was TERM-killed, new instance exactly 5001 running
        self.assertEqual(proc_file_ids(env["MOCK_PROC_FILE"]), ["5001"])

    def test_e2e_login_failures_count_to_3_comment_crontab_and_alert_posts(self):
        dist = self.tmp / "e2e_fail"
        (dist / "Logs").mkdir(parents=True)
        (dist / "config.yaml").write_text("anchorCode: MA701\n", encoding="utf-8")
        env, state_dir, cron_file, proc_file = self._make_e2e_env(dist, "fail_init")

        with AlertHTTPServer() as srv:
            env["WT_ALERT_URL"] = srv.url
            # Run 1 and 2: exit non-zero, fail count increments, crontab unchanged
            for expected_count in (1, 2):
                env["MOCK_START_MODE"] = "fail_init" if expected_count == 1 else "fail_final"
                cp = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)
                self.assertNotEqual(cp.returncode, 0, f"expected non-zero exit on login failure:\n{cp.stdout}")
                self.assertNotIn("unbound variable", cp.stderr)
                self.assertEqual(Path(env["WT_FAIL_COUNT_FILE"]).read_text().strip(), str(expected_count))
                self.assertIn("40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart.sh", cron_file.read_text())

            # Run 3: triggers crontab comment + WD-TD-CRON-DISABLED alert
            env["MOCK_START_MODE"] = "fail_classic"
            cp3 = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)
            self.assertNotEqual(cp3.returncode, 0)
            self.assertEqual(Path(env["WT_FAIL_COUNT_FILE"]).read_text().strip(), "3")
            cron_after = cron_file.read_text(encoding="utf-8")
            cron_lines = cron_after.splitlines()
            active_restart = [l for l in cron_lines if "monitor/wt_restart.sh" in l and "DISABLED-LOGINFAIL" in l]
            self.assertEqual(len(active_restart), 2, cron_after)
            self.assertIn("40 8 * * 1-5 /home/ubuntu/projects/wondertrader/dist/monitor/wt_restart_option.sh", cron_lines)
            self.assertTrue(any(l.startswith("# 40 8 * * 1-5") and "pre-commented" in l for l in cron_lines))
            # Pre-commented line was NOT double commented
            self.assertFalse(any(l.count("#") >= 2 and "pre-commented" in l for l in cron_lines))

            alog = (dist / "Logs/channel_watchdog.log").read_text(encoding="utf-8")
            self.assertIn("WD-TD-LOGIN-FAIL", alog)
            self.assertIn("WD-TD-CRON-DISABLED", alog)
            bodies = [b for _, b in srv.received]
            self.assertTrue(any(b.get("source") == "wt_restart" and b.get("project") == "futu"
                                and b.get("message", "").startswith("WD-TD-LOGIN-FAIL") for b in bodies))
            self.assertTrue(any("WD-TD-CRON-DISABLED" in b.get("message", "") for b in bodies))

        # Run 4: crontab not modified again (no duplicate comments)
        env["WT_ALERT_URL"] = ""
        before4 = cron_file.read_text(encoding="utf-8")
        cp4 = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)
        self.assertNotEqual(cp4.returncode, 0)
        self.assertEqual(cron_file.read_text(encoding="utf-8"), before4)

    def test_e2e_precheck_dupkeys_refuses_before_killing_old_process(self):
        dist = self.tmp / "e2e_dup"
        (dist / "Logs").mkdir(parents=True)
        (dist / "config.yaml").write_text("anchorCode: MA701\nanchorCode: MA705\n", encoding="utf-8")
        env, state_dir, _, proc_file = self._make_e2e_env(dist, "success")
        # Old process 4001 listed in mock pgrep and fake /proc; if script mistakenly kills it, kill log records 4001
        with AlertHTTPServer() as srv:
            env["WT_ALERT_URL"] = srv.url
            cp = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)
        self.assertNotEqual(cp.returncode, 0)
        kill_log = (state_dir / "kill.log").read_text(encoding="utf-8")
        self.assertEqual(kill_log.strip(), "", f"old process must NOT be killed when precheck fails: {kill_log}")
        self.assertIn("WD-RESTART-FAIL", (dist / "Logs/channel_watchdog.log").read_text(encoding="utf-8"))
        self.assertFalse((dist / "start.sh").exists() and (state_dir / "nohup.log").exists() and proc_file.read_text().strip() != "4001\n")

    def test_e2e_multiple_instances_rejected_and_dead_on_start_rejected(self):
        # Multi-instance: start.sh registers 2 pids
        dist = self.tmp / "e2e_multi"
        (dist / "Logs").mkdir(parents=True)
        (dist / "config.yaml").write_text("anchorCode: MA701\n", encoding="utf-8")
        env, state_dir, _, _ = self._make_e2e_env(dist, "success")
        env["MOCK_NEW_PIDS"] = "5001 5002"
        env["MOCK_LOGIN_DELAY"] = "0.1"
        env["WT_ALERT_URL"] = ""
        cp = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)
        self.assertNotEqual(cp.returncode, 0)
        self.assertIn("WD-RESTART-FAIL", (dist / "Logs/channel_watchdog.log").read_text(encoding="utf-8"))

        # Process dies right after start (no fake pids written by start.sh -> empty pgrep result)
        dist2 = self.tmp / "e2e_dead"
        (dist2 / "Logs").mkdir(parents=True)
        (dist2 / "config.yaml").write_text("anchorCode: MA701\n", encoding="utf-8")
        env2, _, _, _ = self._make_e2e_env(dist2, "success")
        env2["MOCK_NEW_PIDS"] = ""
        env2["MOCK_LOGIN_DELAY"] = "0.05"
        env2["WT_ALERT_URL"] = ""
        cp2 = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env2, cwd=dist2)
        self.assertNotEqual(cp2.returncode, 0)
        self.assertIn("WD-RESTART-FAIL", (dist2 / "Logs/channel_watchdog.log").read_text(encoding="utf-8"))


def proc_file_ids(path):
    return [x for x in Path(path).read_text(encoding="utf-8").split() if x]


class TestSyncOpsPrecheck(BaseTmpTest):
    def _build_fake_repo(self, script_copy_dir):
        # Copy sync_ops_scripts.sh and replicate minimal tree for every MAPPINGS local source
        Path(script_copy_dir, "scripts/deployment").mkdir(parents=True, exist_ok=True)
        shutil.copy2(DEP_DIR / "sync_ops_scripts.sh", Path(script_copy_dir) / "scripts/deployment/sync_ops_scripts.sh")
        sync_src = (DEP_DIR / "sync_ops_scripts.sh").read_text(encoding="utf-8")
        m = re.search(r"MAPPINGS=\((.*?)\n\)", sync_src, re.S)
        assert m
        rels = []
        for line in m.group(1).splitlines():
            line = line.strip().strip('"')
            if "|" in line and line.startswith("scripts/"):
                rels.append(line.split("|", 1)[0])
        for rel in set(rels):
            target = Path(script_copy_dir) / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            if not target.exists():
                shutil.copy2(REPO_ROOT / rel, target)
        return Path(script_copy_dir)

    def test_real_repo_precheck_only_passes(self):
        cp = self.run_cmd(["bash", DEP_DIR / "sync_ops_scripts.sh"],
                          env={"SYNC_OPS_PRECHECK_ONLY": "1"})
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("Precheck OK", cp.stdout)
        sync_src = (DEP_DIR / "sync_ops_scripts.sh").read_text(encoding="utf-8")
        self.assertIn('"scripts/convert_trades.py|$RUNNER_DIR/convert_trades.py"', sync_src)

    def test_apply_precheck_blocks_rollback_and_zero_ssh_called(self):
        mockbin = self.tmp / "mockbin"
        ssh_log = self.tmp / "ssh_calls.log"
        write_exe(mockbin / "ssh", f'#!/usr/bin/env bash\necho "SSH $*" >> "{ssh_log}"\nexit 0\n')
        write_exe(mockbin / "scp", f'#!/usr/bin/env bash\necho "SCP $*" >> "{ssh_log}"\nexit 0\n')

        variants = [
            ("missing_init_failed", "channel_watchdog.sh", "initialization failed", "removed_init"),
            ("missing_failed_final", "channel_watchdog.sh", "FAILED_FINAL", "removed_ff"),
        ]
        for name, fname, needle, repl in variants:
            with self.subTest(name=name):
                rdir = self._build_fake_repo(self.tmp / f"repo_{name}")
                wd = rdir / "scripts/deployment/channel_watchdog.sh"
                txt = wd.read_text(encoding="utf-8").replace(needle, repl)
                wd.write_text(txt, encoding="utf-8")
                if ssh_log.exists():
                    ssh_log.unlink()
                cp = self.run_cmd(["bash", rdir / "scripts/deployment/sync_ops_scripts.sh", "--apply"],
                                  env={"PATH": f"{mockbin}:{os.environ['PATH']}"})
                self.assertNotEqual(cp.returncode, 0)
                self.assertIn("precheck failed", cp.stderr, cp.stdout + cp.stderr)
                self.assertFalse(ssh_log.exists(), f"ssh must NEVER be invoked when precheck fails:\n{ssh_log.read_text() if ssh_log.exists() else ''}")

        # Legacy wt_restart.sh only greps START_LOG for Login succeed -> also blocked before ssh
        rdir = self._build_fake_repo(self.tmp / "repo_legacy_wr")
        wr = rdir / "scripts/deployment/wt_restart.sh"
        wr.write_text('PIDS=$(pgrep -f "WtUftRunner.*config.yaml")\nLOGIN_OK=$(grep -ac "Login succeed" $START_LOG)\n', encoding="utf-8")
        if ssh_log.exists():
            ssh_log.unlink()
        cp2 = self.run_cmd(["bash", rdir / "scripts/deployment/sync_ops_scripts.sh", "--apply"],
                           env={"PATH": f"{mockbin}:{os.environ['PATH']}"})
        self.assertNotEqual(cp2.returncode, 0)
        self.assertIn("precheck failed", cp2.stderr, cp2.stdout + cp2.stderr)
        self.assertFalse(ssh_log.exists())

    def test_apply_good_scripts_uses_mock_ssh_only(self):
        mockbin = self.tmp / "mockbin_ok"
        ssh_log = self.tmp / "ssh_ok.log"
        write_exe(mockbin / "ssh", f'#!/usr/bin/env bash\necho "SSH $*" >> "{ssh_log}"\nexit 0\n')
        write_exe(mockbin / "scp", f'#!/usr/bin/env bash\necho "SCP $*" >> "{ssh_log}"\nexit 0\n')
        rdir = self._build_fake_repo(self.tmp / "repo_ok")
        env = {"PATH": f"{mockbin}:{os.environ['PATH']}"}
        env.pop("SSHPASS", None)
        cp = self.run_cmd(["bash", rdir / "scripts/deployment/sync_ops_scripts.sh", "--apply"],
                          env=env)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertTrue(ssh_log.exists() and "SSH " in ssh_log.read_text())
        self.assertIn("mode=APPLY", cp.stdout)


class TestEsunnyCleanupScripts(BaseTmpTest):
    def test_build_precheck_spi_abi_consistency_matrix(self):
        hdr_dir = self.tmp / "hdr"
        hdr_dir.mkdir()
        hdr18 = hdr_dir / "spi18.h"
        hdr18.write_text(
            "class ITraderApi { public: virtual int orderInsert(int a); virtual int quoteInsertRfq(int x); };\n"
            "class ITraderSpi {\n"
            "public:\n"
            + "".join(f"    virtual void f{i}() {{}}\n" for i in range(17))
            + "    virtual void onPushInstrumentStatus(const char* a, const char* b) {}\n"
            "};\n",
            encoding="utf-8",
        )
        hdr19 = hdr_dir / "spi19.h"
        hdr19.write_text(hdr18.read_text(encoding="utf-8").replace("};", "    virtual void onRtnRfq(const void* rfq) {}\n};", 1), encoding="utf-8")
        # Note: replace first '};' in file is ITraderApi closing brace! Write explicit header 19 cleanly:
        hdr19.write_text(
            "class ITraderSpi {\n"
            "public:\n"
            + "".join(f"    virtual void f{i}() {{}}\n" for i in range(18))
            + "    virtual void onRtnRfq(const void* rfq) {}\n"
            "};\n",
            encoding="utf-8",
        )

        so_rfq = self.tmp / "libTraderEsunny_rfq.so"
        so_rfq.write_text("binary prefix \x00\x01 [TraderEsunny] OnRtnEnquiry id={} code={} direct={}\n", encoding="latin-1")
        so_base = self.tmp / "libTraderEsunny_base.so"
        so_base.write_text("binary prefix \x00\x01 baseline stripped no rfq strings\n", encoding="latin-1")

        def run_precheck(h, so, force=False):
            code = f'ES_CLEAN_LIB_ONLY=1 source "{ES_CLEAN_DIR / "build.sh"}"; precheck_spi_abi "{h}" "{so}"'
            env = {"FORCE": "1"} if force else {"FORCE": "0"}
            return self.run_cmd(["bash", "-c", code], env=env)

        self.assertEqual(run_precheck(hdr18, so_base).returncode, 0)      # baseline pair OK
        self.assertEqual(run_precheck(hdr19, so_rfq).returncode, 0)       # RFQ pair OK
        cp_danger = run_precheck(hdr18, so_rfq)                            # 18-slot tool vs RFQ plugin -> OOB!
        self.assertEqual(cp_danger.returncode, 2, cp_danger.stdout + cp_danger.stderr)
        self.assertIn("slot 18", cp_danger.stderr)
        self.assertEqual(run_precheck(hdr19, so_base).returncode, 2)       # header/plugin baseline mismatch
        self.assertEqual(run_precheck(hdr18, so_rfq, force=True).returncode, 0)  # explicit FORCE override

    def test_run_cleanup_timeout_124_137_fail_safe_no_restart_and_clean_spec_rule(self):
        dist = self.tmp / "dist"
        (dist / "traders").mkdir(parents=True)
        mockbin = self.tmp / "mockbin"
        write_exe(mockbin / "pgrep", "#!/usr/bin/env bash\nexit 1\n")  # no WtUftRunner running
        restart_marker = self.tmp / "restart_was_called"
        restart_script = write_exe(self.tmp / "fake_restart.sh", f'#!/usr/bin/env bash\ntouch "{restart_marker}"\n')

        # 1) Ignores SIGTERM -> -k SIGKILL (rc 137 or 124) triggers fail-safe exit 20, never restarts
        stubborn_bin = write_exe(self.tmp / "stubborn_bin",
                                 '#!/usr/bin/env bash\ntrap "" TERM\nsleep 10\n')
        cp = self.run_cmd(
            ["bash", ES_CLEAN_DIR / "run_cleanup.sh",
             "--mode", "clean", "--spec", "CZCE.MA701:3400:0", "--yes",
             "--bin", stubborn_bin, "--dist", dist, "--restart",
             "--restart-script", restart_script],
            env={
                "PATH": f"{mockbin}:{os.environ['PATH']}",
                "CLEANUP_TIMEOUT_SEC": "1",
                "CLEANUP_KILL_AFTER_SEC": "1",
                "CLEANUP_LOG_DIR": str(self.tmp / "logs"),
            },
            timeout=20,
        )
        self.assertEqual(cp.returncode, 20, cp.stdout + cp.stderr)
        self.assertIn("FAIL-SAFE", cp.stderr)
        self.assertFalse(restart_marker.exists(), "Runner must NEVER be restarted after cleanup timeout/failure")
        # Verify --spec was passed to underlying command invocation (only explicit spec logic)
        self.assertIn("--mode" if False else "CZCE.MA701:3400:0", cp.stdout)

        # 2) Plain sleeper -> TERM timeout rc 124 -> fail-safe exit 20
        sleepy_bin = write_exe(self.tmp / "sleepy_bin", '#!/usr/bin/env bash\nsleep 10\n')
        cp2 = self.run_cmd(
            ["bash", ES_CLEAN_DIR / "run_cleanup.sh", "--mode", "check", "--bin", sleepy_bin, "--dist", dist],
            env={"PATH": f"{mockbin}:{os.environ['PATH']}",
                 "CLEANUP_TIMEOUT_SEC": "1", "CLEANUP_KILL_AFTER_SEC": "1",
                 "CLEANUP_LOG_DIR": str(self.tmp / "logs2")},
            timeout=20,
        )
        self.assertEqual(cp2.returncode, 20, cp2.stdout + cp2.stderr)

        # 3) Clean without --spec refuses with exit 2 before executing binary
        touch_bin = write_exe(self.tmp / "touch_bin", f'#!/usr/bin/env bash\ntouch "{self.tmp}/clean_ran"\n')
        cp3 = self.run_cmd(
            ["bash", ES_CLEAN_DIR / "run_cleanup.sh", "--mode", "clean", "--yes", "--bin", touch_bin, "--dist", dist],
            env={"PATH": f"{mockbin}:{os.environ['PATH']}", "CLEANUP_LOG_DIR": str(self.tmp / "logs3")},
        )
        self.assertEqual(cp3.returncode, 2)
        self.assertFalse((self.tmp / "clean_ran").exists())

        # 4) Fake successful check without --restart exits 0 and leaves Runner stopped (no restart called)
        ok_bin = write_exe(self.tmp / "ok_bin", '#!/usr/bin/env bash\necho "CHECK_DONE positions: {}"\nexit 0\n')
        cp4 = self.run_cmd(
            ["bash", ES_CLEAN_DIR / "run_cleanup.sh", "--mode", "check", "--bin", ok_bin, "--dist", dist,
             "--restart-script", restart_script],
            env={"PATH": f"{mockbin}:{os.environ['PATH']}", "CLEANUP_LOG_DIR": str(self.tmp / "logs4")},
        )
        self.assertEqual(cp4.returncode, 0, cp4.stdout + cp4.stderr)
        self.assertFalse(restart_marker.exists())

    def test_no_position_match_gate_in_cleanup_scripts(self):
        s = (ES_CLEAN_DIR / "run_cleanup.sh").read_text(encoding="utf-8")
        r = (DEP_DIR / "wt_restart.sh").read_text(encoding="utf-8")
        self.assertNotIn("position.membin", s)
        self.assertNotIn("position.membin", r)
        code_lines = "\n".join(l for l in r.splitlines() if not l.strip().startswith("#"))
        self.assertNotIn("esunny_cleanup", code_lines)


class TestGuardsAndReleaseScript(BaseTmpTest):
    def test_deploy_futu_password_removed_and_default_hard_block(self):
        p = DEP_DIR / "deploy-futu.sh"
        s = p.read_text(encoding="utf-8")
        self.assertNotIn("Clx@", s)
        self.assertNotIn("Clx@1028", s)

        cp = self.run_cmd(["bash", p, "local", "--dest", self.tmp / "should_not_exist"])
        self.assertNotEqual(cp.returncode, 0)
        self.assertIn("自包含", cp.stderr)
        self.assertFalse((self.tmp / "should_not_exist").exists())

        env = base_env()
        env.pop("SSHPASS", None)
        cp2 = subprocess.run(["bash", str(p), "--i-know-legacy", "local", "--dest", str(self.tmp / "legacy_dest")],
                             env=env, capture_output=True, text=True, timeout=15)
        self.assertNotEqual(cp2.returncode, 0)
        self.assertIn("SSHPASS", cp2.stderr)
        self.assertFalse((self.tmp / "legacy_dest").exists())

    def test_manage_linux_hard_block_and_make_no_error_swallow(self):
        p = DEP_DIR / "manage_linux.sh"
        cp = self.run_cmd(["bash", p, "build", "futu", "Release"])
        self.assertNotEqual(cp.returncode, 0)
        self.assertIn("DEPRECATED", cp.stderr)

        # --i-know-deprecated passes guard and reaches print_usage (no command given -> prints Usage)
        cp2 = self.run_cmd(["bash", p, "--i-know-deprecated"])
        self.assertIn("Usage:", cp2.stdout, cp2.stdout + cp2.stderr)
        self.assertNotIn("DEPRECATED / DISABLED BY DEFAULT", cp2.stderr)

        # No non-comment `make ... || true` left
        code_lines = [l for l in p.read_text(encoding="utf-8").splitlines() if l.strip().startswith("make ")]
        for l in code_lines:
            self.assertNotIn("|| true", l)

    def test_build_futu_release_help_guards_and_manifest_static(self):
        script = DEP_DIR / "build_futu_release.sh"
        self.assertTrue(os.access(script, os.X_OK), "build_futu_release.sh must be executable")
        cp = self.run_cmd(["bash", script, "--help"])
        self.assertEqual(cp.returncode, 0)
        self.assertIn("Usage:", cp.stdout)

        # /mnt workdir rejected before creating anything under /mnt
        forbidden = Path("/mnt/w1ops_forbidden_should_never_exist")
        self.assertFalse(forbidden.exists())
        cp2 = self.run_cmd(["bash", script, "--workdir", str(forbidden), "--out", self.tmp / "out_mnt"])
        self.assertEqual(cp2.returncode, 2)
        self.assertFalse(forbidden.exists(), "script must not create /mnt dir before rejecting")

        # non-empty --out rejected before build
        non_empty = self.tmp / "non_empty_out"
        non_empty.mkdir()
        (non_empty / "keep.txt").write_text("x")
        cp3 = self.run_cmd(["bash", script, "--workdir", self.tmp / "work", "--out", non_empty])
        self.assertEqual(cp3.returncode, 2)

        # --deploy-dist without --confirm-stopped-deploy rejected before build
        cp4 = self.run_cmd(["bash", script, "--workdir", self.tmp / "work2", "--out", self.tmp / "out2",
                            "--deploy-dist", self.tmp])
        self.assertEqual(cp4.returncode, 2)

        src = script.read_text(encoding="utf-8")
        self.assertIn("不可分单库回滚/混用", src)
        self.assertIn("pgrep -x WtUftRunner", src)

    def test_build_futu_release_mock_packaging_rpath_manifest_and_deploy(self):
        import hashlib

        repo_root = self.tmp / "repo"
        (repo_root / "src").mkdir(parents=True)
        (repo_root / "src" / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.12)\n")

        mockbin = self.tmp / "mockbin_build"
        # mock rsync: create dst/CMakeLists.txt marker from src
        write_exe(mockbin / "rsync", r'''#!/usr/bin/env bash
set -u
args=("$@")
n=${#args[@]}
dst="${args[$((n-1))]}"
mkdir -p "$dst"
echo "marker" > "$dst/CMakeLists.txt"
exit 0
''')
        # mock cmake: configure writes Cache; build writes target outputs at verified CMake paths
        write_exe(mockbin / "cmake", r'''#!/usr/bin/env bash
set -u
if [ "${1:-}" = "-S" ]; then
    bdir=""
    prev=""
    for a in "$@"; do
        [ "$prev" = "-B" ] && bdir="$a"
        prev="$a"
    done
    bin="$bdir/build_x64/Release/bin"
    mkdir -p "$bin/WtUftRunner/futu" "$bin/WtUftRunner/traders" "$bin/WtUftRunner/parsers"
    printf 'CMAKE_CXX_COMPILER:FILEPATH=/usr/bin/g++\nCMAKE_CXX_FLAGS:STRING=-O2 -DTESTFLAG\n' > "$bdir/CMakeCache.txt"
    exit 0
fi
if [ "${1:-}" = "--build" ]; then
    bdir="$2"
    target=""
    prev=""
    for a in "$@"; do
        [ "$prev" = "--target" ] && target="$a"
        prev="$a"
    done
    if [ "$target" = "help" ]; then
        echo "... WtUftRunner"
        echo "... WtUftCore"
        echo "... WtFutuCore"
        echo "... TraderEsunny"
        echo "... ParserEsunny"
        exit 0
    fi
    bin="$bdir/build_x64/Release/bin"
    mkdir -p "$bin/WtUftRunner/futu" "$bin/WtUftRunner/traders" "$bin/WtUftRunner/parsers"
    case "$target" in
        WtUftCore)      echo "BIN_WtUftCore" > "$bin/libWtUftCore.so" ;;
        TraderEsunny)   echo "BIN_TraderEs" > "$bin/libTraderEsunny.so" ;;
        ParserEsunny)   echo "BIN_ParserEs" > "$bin/libParserEsunny.so" ;;
        TraderCTP)      echo "BIN_TraderCTP" > "$bin/libTraderCTP.so" ;;
        ParserCTP)      echo "BIN_ParserCTP" > "$bin/libParserCTP.so" ;;
        WtFutuCore)     echo "BIN_WtFutuCore" > "$bin/WtUftRunner/futu/libWtFutuCore.so" ;;
        WtUftRunner)    echo "BIN_WtUftRunner" > "$bin/WtUftRunner/WtUftRunner" ;;
    esac
    exit 0
fi
exit 0
''')
        patchelf_log = self.tmp / "patchelf.log"
        write_exe(mockbin / "patchelf", f'#!/usr/bin/env bash\necho "$*" >> "{patchelf_log}"\nexit 0\n')
        # Mock pgrep for deploy-stopped state (MOCK_RUNNER_RUNNING env)
        write_exe(mockbin / "pgrep", '#!/usr/bin/env bash\nif [ "${MOCK_RUNNER_RUNNING:-0}" = "1" ]; then echo 424242; exit 0; fi\nexit 1\n')

        script = DEP_DIR / "build_futu_release.sh"
        out_pkg = self.tmp / "pkg_out"
        work = self.tmp / "native_work"
        env = {
            "PATH": f"{mockbin}:/usr/bin:/bin",  # includes mock patchelf
        }
        cp = self.run_cmd(["bash", script, "--workdir", work, "--out", out_pkg, "--repo-root", repo_root, "--jobs", "2"],
                          env=env, cwd=self.tmp, timeout=60)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)

        expected = {
            "WtUftRunner": "BIN_WtUftRunner\n",
            "libWtUftCore.so": "BIN_WtUftCore\n",
            "uft/libWtFutuCore.so": "BIN_WtFutuCore\n",
            "traders/libTraderEsunny.so": "BIN_TraderEs\n",
            "parsers/libParserEsunny.so": "BIN_ParserEs\n",
        }
        for rel, content in expected.items():
            self.assertEqual((out_pkg / rel).read_text(), content, f"mapping mismatch for {rel}")

        # patchelf called 4 times with $ORIGIN:$ORIGIN/.. on .so files
        plog = patchelf_log.read_text(encoding="utf-8").splitlines()
        self.assertEqual(len(plog), 4, plog)
        for l in plog:
            self.assertIn("$ORIGIN:$ORIGIN/..", l)

        manifest = json.loads((out_pkg / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(len(manifest["files"]), 5)
        for entry in manifest["files"]:
            data = (out_pkg / entry["package_path"]).read_bytes()
            self.assertEqual(entry["sha256"], hashlib.sha256(data).hexdigest())
            self.assertTrue(entry["source_build_path"])
        self.assertIn("不可分单库回滚/混用", manifest["red_warning"])
        self.assertIn("on_cancel_reject", manifest["red_warning"])
        self.assertIn("libTraderEsunny.so 不可配旧", manifest["red_warning"])
        self.assertTrue(manifest["patchelf_applied"])
        self.assertIn("TESTFLAG", manifest["cxxflags"])
        self.assertTrue((out_pkg / "MANIFEST.md").is_file())

        # Deploy mode: without --confirm-stopped-deploy refused
        deploy_dist = self.tmp / "prod_dist"
        (deploy_dist / "uft").mkdir(parents=True)
        (deploy_dist / "WtUftRunner").write_text("OLD_RUNNER")
        (deploy_dist / "uft/libWtFutuCore.so").write_text("OLD_FUTU")
        cp_no_flag = self.run_cmd(
            ["bash", script, "--workdir", self.tmp / "w3", "--out", self.tmp / "pkg3", "--repo-root", repo_root,
             "--deploy-dist", deploy_dist],
            env={"PATH": f"{mockbin}:/usr/bin:/bin"}, cwd=self.tmp, timeout=60)
        self.assertEqual(cp_no_flag.returncode, 2)

        # Deploy mode WITH --confirm-stopped-deploy while pgrep reports RUNNING -> refused exit 3, old file intact
        cp_busy = self.run_cmd(
            ["bash", script, "--workdir", self.tmp / "w4", "--out", self.tmp / "pkg4", "--repo-root", repo_root,
             "--deploy-dist", deploy_dist, "--confirm-stopped-deploy"],
            env={"PATH": f"{mockbin}:/usr/bin:/bin", "MOCK_RUNNER_RUNNING": "1"}, cwd=self.tmp, timeout=60)
        self.assertEqual(cp_busy.returncode, 3, cp_busy.stdout + cp_busy.stderr)
        self.assertEqual((deploy_dist / "WtUftRunner").read_text(), "OLD_RUNNER")

        # Deploy mode when STOPPED -> atomic replacement + backup in bak_*/
        cp_ok = self.run_cmd(
            ["bash", script, "--workdir", self.tmp / "w5", "--out", self.tmp / "pkg5", "--repo-root", repo_root,
             "--deploy-dist", deploy_dist, "--confirm-stopped-deploy"],
            env={"PATH": f"{mockbin}:/usr/bin:/bin", "MOCK_RUNNER_RUNNING": "0"}, cwd=self.tmp, timeout=60)
        self.assertEqual(cp_ok.returncode, 0, cp_ok.stdout + cp_ok.stderr)
        self.assertEqual((deploy_dist / "WtUftRunner").read_text(), "BIN_WtUftRunner\n")
        self.assertEqual((deploy_dist / "uft/libWtFutuCore.so").read_text(), "BIN_WtFutuCore\n")
        bak_dirs = sorted(deploy_dist.glob("bak_*"))
        self.assertEqual(len(bak_dirs), 1)
        self.assertEqual((bak_dirs[0] / "WtUftRunner").read_text(), "OLD_RUNNER")
        self.assertEqual((bak_dirs[0] / "uft/libWtFutuCore.so").read_text(), "OLD_FUTU")

        # Run without patchelf in PATH -> skips with warning and manifest records patchelf_applied=False
        pkg_no_pe = self.tmp / "pkg_no_patchelf"
        cp_nope = self.run_cmd(
            ["bash", script, "--workdir", self.tmp / "w6", "--out", pkg_no_pe, "--repo-root", repo_root],
            env=self._no_patchelf_env(mockbin),
            cwd=self.tmp, timeout=60)
        self.assertEqual(cp_nope.returncode, 0, cp_nope.stdout + cp_nope.stderr)
        m2 = json.loads((pkg_no_pe / "manifest.json").read_text(encoding="utf-8"))
        self.assertFalse(m2["patchelf_applied"])

    def _no_patchelf_env(self, mockbin):
        # Build a minimal PATH containing mocks + symlinks to needed system tools, strictly excluding patchelf
        nb = self.tmp / "mockbin_no_pe"
        nb.mkdir(exist_ok=True)
        for tool in ("rsync", "cmake", "pgrep"):
            shutil.copy2(mockbin / tool, nb / tool)
            (nb / tool).chmod(0o755)
        needed = (
            "env", "bash", "sh", "dirname", "basename", "pwd", "mkdir", "find", "grep", "awk", "sed", "tr",
            "head", "tail", "cut", "ls", "cp", "mv", "chmod", "cat", "git", "python3", "sha256sum", "df",
            "rm", "sort", "readlink", "stat", "sleep", "printf", "uname",
        )
        for t in needed:
            for cand in (Path("/usr/bin") / t, Path("/bin") / t):
                if cand.exists():
                    link = nb / t
                    if not link.exists():
                        link.symlink_to(cand.resolve())
                    break
        return {"PATH": str(nb)}

    def test_wt_runner_start_tz_and_lib_order(self):
        d = self.tmp / "runner_dir"
        d.mkdir()
        shutil.copy2(DEP_DIR / "wt_runner_start.sh", d / "start.sh")
        write_exe(d / "WtUftRunner", '#!/usr/bin/env bash\necho "TZ_VAL=$TZ"\necho "LD_VAL=$LD_LIBRARY_PATH"\n')
        cp = self.run_cmd(["bash", d / "start.sh"], env={"TZ": "UTC"})
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("TZ_VAL=CST-8", cp.stdout)
        ld_line = next(l for l in cp.stdout.splitlines() if l.startswith("LD_VAL="))
        ld_val = ld_line[len("LD_VAL="):].split(":")
        self.assertLess(ld_val.index(str(d)), ld_val.index(str(d / "uft")))


class TestFutuUiGuard(BaseTmpTest):
    def test_port_8080_precedence_and_failure_alerts(self):
        ui_dir = self.tmp / "ui"
        ui_dir.mkdir()
        start_marker = self.tmp / "start_calls"
        write_exe(ui_dir / "start_ui.sh",
                  f'#!/usr/bin/env bash\necho "$1" >> "{start_marker}"\nexit 1\n')
        # Mock ss: reports listening on port in MOCK_LISTEN_PORT if non-empty
        mockbin = self.tmp / "mockbin"
        write_exe(mockbin / "ss",
                  '#!/usr/bin/env bash\nif [ -n "${MOCK_LISTEN_PORT:-}" ]; then\n'
                  '  echo "LISTEN 0 128 0.0.0.0:${MOCK_LISTEN_PORT} 0.0.0.0:*"\n'
                  'fi\nexit 0\n')
        script = DEP_DIR / "futu_ui_guard.sh"

        def run_guard(extra):
            env = {
                "WTFUTU_UI_DIR": str(ui_dir),
                "WTFUTU_UI_ENV": str(self.tmp / "nonexistent.env"),
                "PATH": f"{mockbin}:{os.environ['PATH']}",
                "WTFUTU_GUARD_SLEEP": "0",
            }
            env.update({k: str(v) for k, v in extra.items()})
            return self.run_cmd(["bash", script], env=env, cwd=self.tmp)

        # 1) Default port 8080 when no env set: listening on 8080 -> no restart
        run_guard({"MOCK_LISTEN_PORT": "8080", "WTFUTU_LISTEN_PORT": "", "WTFUTU_UI_PORT": ""})
        # Clear env vars explicitly by passing empty values is not same as unset -> run fresh with explicit unset via bash -c:
        cp = self.run_cmd(
            ["bash", "-c", f'unset WTFUTU_LISTEN_PORT WTFUTU_UI_PORT; export MOCK_LISTEN_PORT=8080; bash "{script}"'],
            env={"WTFUTU_UI_DIR": str(ui_dir), "WTFUTU_UI_ENV": str(self.tmp / "nonexistent.env"),
                 "PATH": f"{mockbin}:{os.environ['PATH']}", "WTFUTU_GUARD_SLEEP": "0"},
        )
        self.assertEqual(cp.returncode, 0)
        self.assertFalse(start_marker.exists(), "should not restart UI when :8080 is listening by default")

        # 2) Listening only on 8003 must NOT count (no :8003 fallback)
        run_guard({"MOCK_LISTEN_PORT": "8003", "WTFUTU_GUARD_MAX_FAILS": "5", "WTFUTU_ALERT_URL": ""})
        self.assertTrue(start_marker.exists(), "listening on 8003 only must NOT suppress restart of :8080")
        guard_log = (ui_dir / "logs/guard.log").read_text(encoding="utf-8")
        self.assertIn(":$8080" if False else ":8080", guard_log)
        code_lines = "\n".join(l for l in script.read_text(encoding="utf-8").splitlines() if not l.strip().startswith("#"))
        self.assertNotIn("8003", code_lines)

        # 3) Precedence: WTFUTU_LISTEN_PORT beats WTFUTU_UI_PORT
        start_marker.unlink()
        run_guard({"MOCK_LISTEN_PORT": "9091", "WTFUTU_LISTEN_PORT": "9091", "WTFUTU_UI_PORT": "8080",
                   "WTFUTU_ALERT_URL": ""})
        self.assertFalse(start_marker.exists(), "WTFUTU_LISTEN_PORT must take precedence over WTFUTU_UI_PORT")

        # 4) Consecutive failures reach threshold -> POST alert with source futu_ui_guard, throttled thereafter
        with AlertHTTPServer() as srv:
            env_base = {
                "WTFUTU_UI_DIR": str(ui_dir),
                "WTFUTU_UI_ENV": str(self.tmp / "nonexistent.env"),
                "PATH": f"{mockbin}:{os.environ['PATH']}",
                "WTFUTU_GUARD_SLEEP": "0",
                "MOCK_LISTEN_PORT": "",  # never listening
                "WTFUTU_LISTEN_PORT": "8080",
                "WTFUTU_ALERT_URL": srv.url,
                "WTFUTU_GUARD_MAX_FAILS": "3",
            }
            # Reset fail counter to clean state
            fail_file = ui_dir / "logs/guard_fail_count"
            fail_file.write_text("0\n")
            for _ in range(3):
                cp_f = self.run_cmd(["bash", script], env=env_base, cwd=self.tmp)
                self.assertEqual(cp_f.returncode, 0)
            self.assertEqual(fail_file.read_text().strip(), "3")
            self.assertEqual(len(srv.received), 1, f"expected 1 threshold alert POST, got {srv.received}")
            body = srv.received[0][1]
            self.assertEqual(body["source"], "futu_ui_guard")
            self.assertEqual(body["project"], "futu")

            # 4th run while paused: throttled (REPEAT_SEC default 1800) -> still 1 POST, start_ui not called again
            calls_before = len(start_marker.read_text().splitlines()) if start_marker.exists() else 0
            self.run_cmd(["bash", script], env=env_base, cwd=self.tmp)
            self.assertEqual(len(srv.received), 1)
            calls_after = len(start_marker.read_text().splitlines()) if start_marker.exists() else 0
            self.assertEqual(calls_before, calls_after)


class TestStrategyUniquenessPrecheck(BaseTmpTest):
    """C1-S1 / D1-03: 策略 id 唯一 + 归一合约冲突预检 (CLI / fallback / wt_restart / start.sh e2e)。"""

    CORE_BEGIN = "# === STRATEGY_UNIQUENESS_CORE_BEGIN ==="
    CORE_END = "# === STRATEGY_UNIQUENESS_CORE_END ==="
    CLI_PATH = DEP_DIR / "check_strategy_uniqueness.py"

    def _write_cfg(self, name, text):
        p = self.tmp / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
        return p

    def _run_cli(self, cfg, extra=()):
        return self.run_cmd([sys.executable, self.CLI_PATH, str(cfg), *extra], cwd=self.tmp)

    @staticmethod
    def _ma_ec_cfg(extra_items="", ao_active="false"):
        return (
            "strategies:\n"
            "  uft:\n"
            "    - active: true\n"
            "      id: futu_mm_ma_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: CZCE.MA701\n"
            "          - code: CZCE.MA705\n"
            "    - active: true\n"
            "      id: futu_mm_ec_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: INE.ec2701\n"
            "          - code: INE.ec.ec2705\n"
            "    - active: " + ao_active + "\n"
            "      id: futu_mm_ao_live\n"
            "      params:\n"
            "        contracts:\n"
            "          - code: CZCE.MA701\n"
            "          - code: INE.ec2701\n"
            + extra_items
        )

    def test_cli_normal_ma_ec_multicontract_ok(self):
        cfg = self._write_cfg("ok.yaml", self._ma_ec_cfg())
        cp = self._run_cli(cfg)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        # MA(2) + EC(2) = 4 contracts; active:false ao 的 2 个合约与重复 sid 冲突均不计入
        self.assertIn("STRATEGY_UNIQUENESS OK (checked 2 active/loaded strategies, 4 contracts)", cp.stdout)
        for extra in (["--allow-inactive-conflicts"],):
            cp2 = self._run_cli(cfg, extra=extra)
            self.assertEqual(cp2.returncode, 0, cp2.stdout + cp2.stderr)
        cp3 = self.run_cmd([sys.executable, self.CLI_PATH, "--allow-inactive-conflicts", str(cfg)], cwd=self.tmp)
        self.assertEqual(cp3.returncode, 0, cp3.stdout + cp3.stderr)

    def test_duplicate_or_empty_id_and_inactive_id_scope(self):
        dup = (
            "strategies:\n  uft:\n"
            "    - active: true\n      id: dup_sid\n      params:\n        contracts:\n          - code: CZCE.MA701\n"
            "    - active: true\n      id: dup_sid\n      params:\n        contracts:\n          - code: INE.ec2701\n"
        )
        cfg = self._write_cfg("dup.yaml", dup)
        cp = self._run_cli(cfg)
        self.assertEqual(cp.returncode, 2, cp.stdout + cp.stderr)
        self.assertIn("dup_sid", cp.stderr)

        for bad_id_yaml in ("id: \"\"\n", "id: \"   \"\n", ""):
            body = "strategies:\n  uft:\n    - active: true\n      " + (
                bad_id_yaml.strip() or "# no id") + "\n      params:\n        contracts:\n          - code: CZCE.MA701\n"
            cp_b = self._run_cli(self._write_cfg("empty_id.yaml", body))
            self.assertEqual(cp_b.returncode, 2, cp_b.stdout + cp_b.stderr)

        # F5 后 Runner `cfgItem->getBoolean("active")` (asBoolean) 认 true/yes/on/1 与非零数值:
        # active:false / 缺省 active / active:0 / active:"off" 不被实例化 -> 不触发同 id 冲突, 也不计入 N
        not_loaded_ids = (
            "strategies:\n  uft:\n"
            "    - active: true\n      id: only_live\n      params:\n        contracts:\n          - code: CZCE.MA701\n"
            "    - active: false\n      id: only_live\n      params:\n        contracts:\n          - code: INE.ec2701\n"
            "    - id: only_live\n      params:\n        contracts:\n          - code: INE.ec2702\n"
            "    - active: 0\n      id: only_live\n      params:\n        contracts:\n          - code: INE.ec2703\n"
            '    - active: "off"\n      id: only_live\n      params:\n        contracts:\n          - code: INE.ec2704\n'
        )
        cp_n = self._run_cli(self._write_cfg("inactive_same_id.yaml", not_loaded_ids))
        self.assertEqual(cp_n.returncode, 0, cp_n.stdout + cp_n.stderr)
        self.assertIn("checked 1 active/loaded strategies, 1 contracts", cp_n.stdout)

        # active: 1 现在与 active: true 一样会被 Runner 实例化 -> 与 true 同 id 构成真实重复加载冲突 (rc=2)
        active1_dup = (
            "strategies:\n  uft:\n"
            "    - active: true\n      id: only_live\n      params:\n        contracts:\n          - code: CZCE.MA701\n"
            "    - active: 1\n      id: only_live\n      params:\n        contracts:\n          - code: INE.ec2703\n"
        )
        cp_a1 = self._run_cli(self._write_cfg("active1_same_id.yaml", active1_dup))
        self.assertEqual(cp_a1.returncode, 2, cp_a1.stdout + cp_a1.stderr)

        # 完整真值表逐值核对 (PyYAML 路径): true/yes/on/1/2/"on" 加载; false/no/off/0/"0"/"off"/"no"/"abc" 不加载
        for aval, exp_loaded in (
            ("true", True), ("yes", True), ("on", True), ("1", True), ("2", True), ('"1"', True), ('"on"', True),
            ("false", False), ("no", False), ("off", False), ("0", False), ('"0"', False), ('"off"', False), ('"no"', False), ("abc", False),
        ):
            y = "strategies:\n  uft:\n    - active: " + aval + "\n      id: tv_s\n"
            cp_tv = self._run_cli(self._write_cfg("tv_active.yaml", y))
            self.assertEqual(cp_tv.returncode, 0, "aval={} out={}".format(aval, cp_tv.stdout + cp_tv.stderr))
            exp_str = "checked 1 active/loaded strategies" if exp_loaded else "checked 0 active/loaded strategies"
            self.assertIn(exp_str, cp_tv.stdout, "aval={} out={}".format(aval, cp_tv.stdout))

        # 无 PyYAML fallback 解析路径同样与 _runner_active 真值表一致
        mod_tv = load_module("csu_truth_table_mod", self.CLI_PATH)
        for raw_s, exp_b in (("true", True), ("on", True), ("1", True), ("2", True), ("false", False), ("off", False), ("0", False), ("abc", False)):
            self.assertEqual(mod_tv._runner_active(raw_s), exp_b, "fallback _runner_active({})".format(raw_s))
        self.assertEqual(mod_tv._runner_active(True), True)
        self.assertEqual(mod_tv._runner_active(False), False)
        self.assertEqual(mod_tv._runner_active(1), True)
        self.assertEqual(mod_tv._runner_active(0), False)
        self.assertEqual(mod_tv._runner_active(None), False)

        yes_cfg = self._write_cfg("yes_active.yaml",
                                  "strategies:\n  uft:\n    - active: yes\n      id: y1\n")
        cp_y = self._run_cli(yes_cfg)
        self.assertEqual(cp_y.returncode, 0, cp_y.stdout + cp_y.stderr)
        self.assertIn("checked 1 active/loaded strategies, 0 contracts", cp_y.stdout)

    def test_cross_strategy_two_three_seg_normalized_conflict_and_same_strategy_dup(self):
        conflict = (
            "strategies:\n  uft:\n"
            "    - active: true\n      id: sid_a\n      params:\n        contracts:\n          - code: INE.ec.ec2701\n"
            "    - active: true\n      id: sid_b\n      params:\n        contracts:\n          - code: INE.ec2701\n"
        )
        cp = self._run_cli(self._write_cfg("cross2_3.yaml", conflict))
        self.assertEqual(cp.returncode, 2, cp.stdout + cp.stderr)
        self.assertIn("INE.ec2701", cp.stderr)
        self.assertIn("sid_a", cp.stderr)
        self.assertIn("sid_b", cp.stderr)

        # 三段末段纯数字 INE.ec.2701 与两段 INE.ec2701 归一后亦冲突
        num_seg = conflict.replace("INE.ec.ec2701", "INE.ec.2701")
        cp2 = self._run_cli(self._write_cfg("cross_num_seg.yaml", num_seg))
        self.assertEqual(cp2.returncode, 2, cp2.stdout + cp2.stderr)
        self.assertIn("INE.ec2701", cp2.stderr)

        same_sid_dup = (
            "strategies:\n  uft:\n"
            "    - active: true\n      id: sid_dup\n      params:\n        contracts:\n"
            "          - code: CZCE.MA701\n          - code: CZCE.MA.701\n"
        )
        cp3 = self._run_cli(self._write_cfg("same_dup.yaml", same_sid_dup))
        self.assertEqual(cp3.returncode, 2, cp3.stdout + cp3.stderr)
        self.assertIn("duplicate contract", cp3.stderr)

    def test_bare_and_malformed_codes_and_usage_file_errors(self):
        for bad in ("MA701", "INE..ec2701", ".MA701", "INE.ec.", "SHFE.ag.x.2701", "   "):
            body = (
                "strategies:\n  uft:\n"
                "    - active: true\n      id: badc\n      params:\n"
                "        contracts:\n          - code: \"" + bad + "\"\n"
            )
            cp = self._run_cli(self._write_cfg("badcode.yaml", body))
            self.assertNotEqual(cp.returncode, 0, f"{bad!r} must fail: {cp.stdout}")
            self.assertEqual(cp.returncode, 2, f"{bad!r}: {cp.stdout}{cp.stderr}")

        cp_missing = self._run_cli(self.tmp / "does_not_exist.yaml")
        self.assertEqual(cp_missing.returncode, 1)
        cp_usage = self.run_cmd([sys.executable, self.CLI_PATH], cwd=self.tmp)
        self.assertEqual(cp_usage.returncode, 1)
        cp_bad_yaml = self._run_cli(self._write_cfg("broken.yaml", "strategies:\n  uft: [\n"))
        self.assertEqual(cp_bad_yaml.returncode, 1, cp_bad_yaml.stdout + cp_bad_yaml.stderr)

    def test_normalize_matches_cpp_rules_and_ine_ec_2607_case(self):
        mod = load_module("csu_norm_check", self.CLI_PATH)
        cases = {
            "INE.ec.2607": "INE.ec2607",
            "INE.ec.ec2607": "INE.ec2607",
            "INE.ec.ec2701": "INE.ec2701",
            "CZCE.MA701": "CZCE.MA701",
            "SHFE.ag.ag2702": "SHFE.ag2702",
            "  INE.ec.2607\t": "INE.ec2607",
            # C++ FutuConfigLoader.cpp:61 规则是 code[0] 为数字即拼回 seg2 (非整段纯数字判断)
            "SHFE.ag.12a": "SHFE.ag12a",
            "CZCE.MA.701": "CZCE.MA701",
        }
        for raw, want in cases.items():
            self.assertEqual(mod._normalize_two_seg_code(raw), want, raw)
        for bad in ("MA701", "", "INE..ec2701", "INE.ec.", "A.B.C.D", None):
            self.assertIsNone(mod._normalize_two_seg_code(bad), repr(bad))

        # CLI 路径上 INE.ec.2607 与 INE.ec2607 混写被判同一合约冲突
        cfg = self._write_cfg("norm2607_conflict.yaml",
                              "strategies:\n  uft:\n"
                              "    - active: true\n      id: p1\n      params:\n        contracts:\n          - code: INE.ec.2607\n"
                              "    - active: true\n      id: p2\n      params:\n        contracts:\n          - code: INE.ec2607\n")
        cp = self._run_cli(cfg)
        self.assertEqual(cp.returncode, 2, cp.stdout + cp.stderr)
        self.assertIn("INE.ec2607", cp.stderr)

    def test_inactive_ao_contracts_not_counted_and_flag_never_relaxes_loaded_conflict(self):
        cfg = self._write_cfg("ao_inactive.yaml", self._ma_ec_cfg(ao_active="false"))
        cp = self._run_cli(cfg)
        self.assertEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertIn("checked 2 active/loaded strategies, 4 contracts", cp.stdout)

        # --allow-inactive-conflicts 绝不放宽两个 active:true 之间的冲突
        active_conflict = self._ma_ec_cfg().replace("id: futu_mm_ec_live", "id: futu_mm_ec_live").replace(
            "- code: INE.ec2701\n          - code: INE.ec.ec2705",
            "- code: CZCE.MA701\n          - code: INE.ec.ec2705")
        cp2 = self._run_cli(self._write_cfg("active_conflict_flag.yaml", active_conflict),
                            extra=["--allow-inactive-conflicts"])
        self.assertEqual(cp2.returncode, 2, cp2.stdout + cp2.stderr)

    def test_pyyaml_absent_fallback_matches_pyyaml_results(self):
        import contextlib
        import io

        mod = load_module("csu_fallback_test", self.CLI_PATH)

        decoy_nested = (
            "strategies:\n  uft:\n"
            "    - active: true\n"
            "      params:\n"
            "        id: decoy_wrong_id\n"
            "        active: false\n"
            "        contracts:\n"
            "          - code: INE.ec.2607\n"
            "          - code:\n"
            "              INE.ec2612\n"
            "      id: real_ec_sid\n"
        )
        cases = [
            ("ok_ma_ec", self._ma_ec_cfg()),
            ("dup_id",
             "strategies:\n  uft:\n"
             "    - active: true\n      id: same\n"
             "    - active: true\n      id: same\n"),
            ("cross_conflict",
             "strategies:\n  uft:\n"
             "    - active: true\n      id: a1\n      params:\n        contracts:\n          - code: INE.ec.ec2701\n"
             "    - active: true\n      id: a2\n      params:\n        contracts:\n          - code: INE.ec2701\n"),
            ("bare_code",
             "strategies:\n  uft:\n"
             "    - active: true\n      id: b1\n      params:\n        contracts:\n          - code: MA701\n"),
            ("inactive_ao_ok", self._ma_ec_cfg(ao_active="false")),
            ("decoy_nested_ok", decoy_nested),
            ("indentless",
             "strategies:\n  uft:\n"
             "  - active: true\n    id: k1\n    params:\n      contracts:\n      - code: INE.ec2701\n"
             "  - active: true\n    id: k2\n    params:\n      contracts:\n      - code: INE.ec.2701\n"),
        ]

        def invoke(cfg_path, no_yaml):
            out, err = io.StringIO(), io.StringIO()
            orig_yaml = mod.yaml
            try:
                if no_yaml:
                    mod.yaml = None
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    rc = mod._cli([str(cfg_path)])
            finally:
                mod.yaml = orig_yaml
            return rc, out.getvalue(), err.getvalue()

        for name, text in cases:
            with self.subTest(case=name):
                cfg = self._write_cfg(f"fb_{name}.yaml", text)
                got_py = invoke(cfg, False)
                got_fb = invoke(cfg, True)
                self.assertEqual(got_fb, got_py, f"fallback 与 PyYAML 结果不一致: {name}\nfb={got_fb}\npy={got_py}")
        self.assertEqual(invoke(self.tmp / "fb_ok_ma_ec.yaml", True)[0], 0)
        self.assertEqual(invoke(self.tmp / "fb_dup_id.yaml", True)[0], 2)
        self.assertEqual(invoke(self.tmp / "fb_cross_conflict.yaml", True)[0], 2)
        self.assertEqual(invoke(self.tmp / "fb_bare_code.yaml", True)[0], 2)
        self.assertEqual(invoke(self.tmp / "fb_inactive_ao_ok.yaml", True)[0], 0)
        self.assertEqual(invoke(self.tmp / "fb_indentless.yaml", True)[0], 2)

    def test_embedded_shell_python_blocks_byte_identical_and_stdin_invocation_matches_cli(self):
        py_text = self.CLI_PATH.read_text(encoding="utf-8")
        wr_text = (DEP_DIR / "wt_restart.sh").read_text(encoding="utf-8")
        ws_text = (DEP_DIR / "wt_runner_start.sh").read_text(encoding="utf-8")

        def extract_core(text):
            self.assertEqual(text.count(self.CORE_BEGIN), 1)
            self.assertEqual(text.count(self.CORE_END), 1)
            s = text.index(self.CORE_BEGIN)
            e = text.index(self.CORE_END) + len(self.CORE_END)
            return text[s:e]

        core_py = extract_core(py_text)
        self.assertEqual(extract_core(wr_text), core_py, "wt_restart.sh 内嵌 Python 核心与 CLI 不一致")
        self.assertEqual(extract_core(ws_text), core_py, "wt_runner_start.sh 内嵌 Python 核心与 CLI 不一致")

        # 直接以脚本真实调用方式 `python3 - <cfg>` (stdin 传核心代码) 运行内嵌块, 核对与独立 CLI 完全等价
        for name, text in [
            ("embedded_ok", self._ma_ec_cfg()),
            ("embedded_dup",
             "strategies:\n  uft:\n"
             "    - active: true\n      id: same_id\n"
             "    - active: true\n      id: same_id\n"),
            ("embedded_conflict",
             "strategies:\n  uft:\n"
             "    - active: true\n      id: s1\n      params:\n        contracts:\n          - code: INE.ec.2607\n"
             "    - active: true\n      id: s2\n      params:\n        contracts:\n          - code: INE.ec.ec2607\n"),
        ]:
            cfg = self._write_cfg(f"{name}.yaml", text)
            cli_cp = self._run_cli(cfg)
            stdin_cp = self.run_cmd([sys.executable, "-", str(cfg)],
                                    input_text=core_py + "\nsys.exit(_cli(sys.argv[1:]))\n", cwd=self.tmp)
            self.assertEqual((stdin_cp.returncode, stdin_cp.stdout, stdin_cp.stderr),
                             (cli_cp.returncode, cli_cp.stdout, cli_cp.stderr), name)

    def test_wt_restart_duplicate_id_refuses_before_killing_old_process(self):
        dist = self.tmp / "dist_dup_id"
        (dist / "Logs").mkdir(parents=True)
        (dist / "config.yaml").write_text(
            "anchorCode: CZCE.MA701\n"
            "strategies:\n  uft:\n"
            "    - active: true\n      id: futu_mm_live\n"
            "    - active: true\n      id: futu_mm_live\n",
            encoding="utf-8",
        )
        fake_proc = self.tmp / "fake_proc"
        fake_proc.mkdir()
        (fake_proc / "4001.exe").write_text(str(dist / "WtUftRunner"), encoding="utf-8")
        (fake_proc / "4001.cmdline").write_text(f"{dist}/WtUftRunner -c {dist}/config.yaml", encoding="utf-8")
        kill_log = self.tmp / "kill.log"
        kill_log.write_text("", encoding="utf-8")
        start_marker = dist / "STARTED"
        (dist / "start.sh").write_text(f"#!/usr/bin/env bash\ntouch '{start_marker}'\n", encoding="utf-8")
        (dist / "start.sh").chmod(0o755)

        state = self.tmp / "state"
        state.mkdir()
        bash_env = write_exe(state / "env_hook.sh", r'''
pgrep() { if [ "${1:-}" = "-x" ]; then echo 4001; fi; return 0; }
kill() { echo "KILL $*" >> "$MOCK_KILL_LOG"; return 0; }
logger() { return 0; }
''')
        env = {
            "BASH_ENV": str(bash_env),
            "WT_DIST": str(dist),
            "WT_PROC_FAKE_DIR": str(fake_proc),
            "MOCK_KILL_LOG": str(kill_log),
            "WT_FAIL_COUNT_FILE": str(state / "fail_count"),
            "WT_START_LOG": str(state / "nohup.log"),
            "WT_START_LOG_LINK": str(state / "latest_link"),
            "WT_CTP_FLOW_DIR": str(state / "ctp_flow"),
            "WT_DUPKEY_CHECKER": str(SCRIPTS_DIR / "check_yaml_dupkeys.py"),
            "WT_SKIP_TMP_CLEANUP": "1",
        }
        with AlertHTTPServer() as srv:
            env["WT_ALERT_URL"] = srv.url
            cp = self.run_cmd(["bash", DEP_DIR / "wt_restart.sh"], env=env, cwd=dist)

        self.assertNotEqual(cp.returncode, 0, cp.stdout + cp.stderr)
        self.assertEqual(kill_log.read_text(encoding="utf-8").strip(), "",
                         f"重复 id 预检失败必须在 kill 旧进程前拒绝: {kill_log.read_text()}")
        self.assertFalse(start_marker.exists(), "预检失败绝不能启动 start.sh")
        alog = (dist / "Logs" / "channel_watchdog.log").read_text(encoding="utf-8")
        self.assertIn("WD-RESTART-FAIL", alog)
        self.assertTrue(any("WD-RESTART-FAIL" in b.get("message", "") for _, b in srv.received))

        # 对照: 同 fixture 换成合法唯一 id 配置时 precheck_config 通过 (直接 lib-only 调用预检函数)
        (dist / "config.yaml").write_text(
            self._ma_ec_cfg(), encoding="utf-8")
        cp_ok = self.run_cmd(
            ["bash", "-c", "export WT_RESTART_LIB_ONLY=1; source \"$1\"; precheck_config", "bash",
             str(DEP_DIR / "wt_restart.sh")],
            env={**env, "WT_ALERT_URL": "", "PATH": os.environ["PATH"]}, cwd=dist)
        # pgrep/kill 在 lib-only precheck_config 中不会被调用, 无需 BASH_ENV
        self.assertEqual(cp_ok.returncode, 0, cp_ok.stdout + cp_ok.stderr)

    def test_wt_runner_start_duplicate_id_or_conflict_does_not_exec_runner(self):
        d = self.tmp / "runner_start"
        d.mkdir()
        shutil.copy2(DEP_DIR / "wt_runner_start.sh", d / "start.sh")
        executed_marker = d / "RUNNER_EXECUTED"
        write_exe(d / "WtUftRunner",
                  f'#!/usr/bin/env bash\ntouch "{executed_marker}"\necho "TZ_VAL=$TZ"\necho "LD_VAL=$LD_LIBRARY_PATH"\n')

        # 1) 重复 id -> exit 2, 绝不 exec Runner
        (d / "config.yaml").write_text(
            "strategies:\n  uft:\n"
            "    - active: true\n      id: dup_s\n      params:\n        contracts:\n          - code: CZCE.MA701\n"
            "    - active: true\n      id: dup_s\n      params:\n        contracts:\n          - code: INE.ec2701\n",
            encoding="utf-8",
        )
        cp1 = self.run_cmd(["bash", d / "start.sh"], env={"TZ": "UTC"}, cwd=d)
        self.assertEqual(cp1.returncode, 2, cp1.stdout + cp1.stderr)
        self.assertFalse(executed_marker.exists(), "重复 id 时 wt_runner_start.sh 绝不 exec WtUftRunner")
        self.assertIn("STRATEGY_UNIQUENESS", cp1.stdout + cp1.stderr)

        # 2) 跨策略归一合约冲突 (两段 vs 三段) -> exit 2, 不 exec
        (d / "config.yaml").write_text(
            "strategies:\n  uft:\n"
            "    - active: true\n      id: s1\n      params:\n        contracts:\n          - code: INE.ec.ec2701\n"
            "    - active: true\n      id: s2\n      params:\n        contracts:\n          - code: INE.ec2701\n",
            encoding="utf-8",
        )
        cp2 = self.run_cmd(["bash", d / "start.sh"], cwd=d)
        self.assertEqual(cp2.returncode, 2, cp2.stdout + cp2.stderr)
        self.assertFalse(executed_marker.exists())

        # 3) 合法 MA+EC 配置 (active:false ao 与 MA 重叠不误杀) -> rc 0, exec Runner 且 TZ/LD 顺序保持
        (d / "config.yaml").write_text(self._ma_ec_cfg(), encoding="utf-8")
        cp3 = self.run_cmd(["bash", d / "start.sh"], env={"TZ": "UTC"}, cwd=d)
        self.assertEqual(cp3.returncode, 0, cp3.stdout + cp3.stderr)
        self.assertTrue(executed_marker.exists())
        self.assertIn("TZ_VAL=CST-8", cp3.stdout)
        ld_line = next(l for l in cp3.stdout.splitlines() if l.startswith("LD_VAL="))
        ld_val = ld_line[len("LD_VAL="):].split(":")
        self.assertLess(ld_val.index(str(d)), ld_val.index(str(d / "uft")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
