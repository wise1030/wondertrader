#!/usr/bin/env python3
"""hotparam_cli.py — 期货做市热参应急/批量 CLI（直连策略 FutuUiBridge，与 UI 共用同一执行器）

定位：
  - UI 为主、CLI 为逃生门与批量脚本入口：当浏览器/反代/端口异常时，在服务器本地直连
    127.0.0.1:8721(MA)/8722(EC) 仍可完成热参调整、预览、Undo、恢复基线与回滚；
  - 只走 FutuUiBridge 受控热参命令（set_params/reset_to_base/undo_last/restore_state），
    绝不修改 hotparams yaml 文件、绝不触碰订单/撤单/持仓通道；
  - 口令安全：默认自动从服务器本地 config.yaml（params.ui.token、params.hotparam.controlToken）
    与 futu_ui.env（chmod 600）读取口令，避免明文口令出现在 ps 命令行和 shell history 中；
    也支持环境变量 WTFUTU_UI_TOKEN / WTFUTU_CONTROL_TOKEN 覆盖或显式 --token/--control-token。

示例（在服务器本地执行）：
  python3 hotparam_cli.py show --label MA
  python3 hotparam_cli.py set --label MA base_spread=4.0 --dry-run
  python3 hotparam_cli.py set --label MA base_spread=4.0 base_spread.CZCE.MA701=3.2 --reason "午盘测试后已撤回" --actor ops
  python3 hotparam_cli.py undo --label MA --reason "撤回刚才测试"
  python3 hotparam_cli.py reset --label MA --keys base_spread,phi --reason "恢复两项基线"
  python3 hotparam_cli.py reset --label MA --all --reason "全部恢复静态基线"
  python3 hotparam_cli.py rollback --label MA --version 12 --reason "回滚到 v12 状态"
  python3 hotparam_cli.py export --label MA -o /tmp/ma_params.yaml
  python3 hotparam_cli.py import --label MA /tmp/ma_params.yaml --dry-run
  python3 hotparam_cli.py import --label MA /tmp/ma_params.yaml --reason "导入回测验证后的参数"

退出码：0=成功；1=本地用法/文件/解析错误；2=策略业务拒绝（bounds/cross_check/risk_forbidden 等）；
       3=连接/认证失败；4=等待策略 ack 超时（命令若已入队仍可能生效，请先 show 核对 version）。
"""
import argparse
import getpass
import json
import math
import os
import re
import socket
import sys
import time

try:
    import yaml
except ImportError:  # 极简无 PyYAML 环境下仅 yaml 导入导出受限，set/show/undo 仍可用
    yaml = None

DEFAULT_CONFIG = "/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu/config.yaml"
DEFAULT_ENV_FILE = "/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/futu_ui.env"
_SAFE_PRESET_RE = re.compile(r"^[A-Za-z0-9_-]{1,32}$")


def read_env_file(path: str) -> dict:
    out = {}
    if not os.path.isfile(path):
        return out
    try:
        with open(path, "r", encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                v = v.strip().strip('"').strip("'")
                out[k.strip()] = v
    except Exception:
        pass
    return out


def load_yaml_file(path: str):
    if yaml is None:
        # 退化 JSON 解析（JSON 是 YAML 子集）
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    with open(path, "r", encoding="utf-8") as f:
        return yaml.safe_load(f)


def derive_strategy_label(strategy_cfg: dict) -> str:
    """与中间件 main.py 完全同源：ui.label > anchorCode 品种字母 > 策略 id 非通用段 > sid。"""
    s = strategy_cfg or {}
    p = s.get("params") or {}
    ui = p.get("ui") or {}
    lbl = ui.get("label")
    if isinstance(lbl, str) and lbl.strip():
        return lbl.strip()
    anchor = p.get("anchorCode") or ""
    if isinstance(anchor, str) and anchor:
        tail = anchor.rsplit(".", 1)[-1]
        m = re.match(r"^([A-Za-z]+)", tail)
        if m:
            return m.group(1).upper()
    sid = str(s.get("id") or "")
    generic = {"futu", "mm", "live", "uft", "strategy", "sim"}
    for tok in sid.split("_"):
        if tok and tok.lower() not in generic:
            return tok.upper()
    return sid or "STRAT"


def _find_strategy_entry(uft_list, label: str):
    target = None
    label_u = (label or "").upper()
    # Pass 1：精确匹配（完整 id 或派生/显式 label）——防 "AU" 子串误命中其它含 au 的 id
    for s in uft_list:
        if not isinstance(s, dict):
            continue
        sid = str(s.get("id") or "")
        if sid.upper() == label_u or derive_strategy_label(s).upper() == label_u:
            target = s
            break
    # Pass 2：id 下划线分词匹配（如传 MA 匹配 futu_mm_ma_live）
    if target is None:
        for s in uft_list:
            if not isinstance(s, dict):
                continue
            if label_u in str(s.get("id") or "").upper().split("_"):
                target = s
                break
    # Pass 3：唯一子串兜底
    if target is None and label:
        matches = [s for s in uft_list if isinstance(s, dict) and label.lower() in str(s.get("id", "")).lower()]
        if len(matches) == 1:
            target = matches[0]
    return target


def _load_uft_list(cfg_path: str):
    data = load_yaml_file(cfg_path) or {}
    return ((data.get("strategies") or {}).get("uft")) or []


def resolve_strategy_from_config(cfg_path: str, label: str):
    """返回 (port, bridge_token, control_token, sid)。支持派生 label（如 MA/AU）、ui.label、完整 id。"""
    target = _find_strategy_entry(_load_uft_list(cfg_path), label)
    if target is None:
        raise ValueError(f"strategy label/sid {label!r} not found in {cfg_path} strategies.uft")
    params = target.get("params") or {}
    ui = params.get("ui") or {}
    hp = params.get("hotparam") or {}
    # 绝不默认回落 8721：未显式配置 ui.port 时返回 None，由 main 结合 ui_bridges.json / --port 解析
    port = int(ui["port"]) if ui.get("port") is not None else None
    token = str(ui.get("token") or "")
    ctrl = str(hp.get("controlToken") or "")
    sid = str(target.get("id") or "")
    return port, token, ctrl, sid


def resolve_state_dir(cfg_path: str, strategy_cfg: dict | None = None, cli_state_dir: str | None = None) -> str:
    """解析与 C++ 快照一致的 stateDir：显式 --state-dir > 策略 params.hotparam.stateDir > <runner_root>/generated/param_store。
    相对路径按 runner 根目录（config.yaml 所在目录，即 Runner 工作目录）解析。"""
    runner_root = os.path.dirname(os.path.abspath(cfg_path))
    raw = cli_state_dir
    if not raw and strategy_cfg:
        raw = (((strategy_cfg.get("params") or {}).get("hotparam") or {}).get("stateDir"))
    if not raw:
        return os.path.join(runner_root, "generated", "param_store")
    raw = str(raw)
    if os.path.isabs(raw):
        return os.path.normpath(raw)
    return os.path.normpath(os.path.join(runner_root, raw))


def _pid_alive(pid: int) -> bool:
    try:
        os.kill(int(pid), 0)
        return True
    except Exception:
        return False


def lookup_registered_bridge_port(state_dir: str, sid: str) -> int | None:
    """从 <state_dir>/ui_bridges.json 取匹配 sid 且 pid 存活的最晚一条自报监听端口（C++ upsert 将最新条目放末尾）。"""
    if not state_dir or not sid:
        return None
    reg_path = os.path.join(state_dir, "ui_bridges.json")
    if not os.path.isfile(reg_path):
        return None
    try:
        with open(reg_path, "r", encoding="utf-8") as f:
            reg = json.load(f)
    except Exception:
        return None
    if not isinstance(reg, dict) or not isinstance(reg.get("strategies"), list):
        return None
    found = None
    for item in reg["strategies"]:
        if not isinstance(item, dict):
            continue
        if str(item.get("sid") or "") != str(sid):
            continue
        try:
            port = int(item.get("port"))
            pid = int(item.get("pid"))
        except (TypeError, ValueError):
            continue
        if port <= 0 or port > 65535 or pid <= 0:
            continue
        if not _pid_alive(pid):
            continue
        found = port  # 继续往后扫，保留最晚一条存活记录
    return found


class BridgeSession:
    def __init__(self, host: str, port: int, token: str, control_token: str, timeout: float = 5.0):
        self.host = host
        self.port = port
        self.token = token or ""
        self.control_token = control_token or ""
        self.timeout = timeout
        self.sock = None
        self.buf = b""
        self.hello = None
        self._seq = int(time.time() * 1000) % 10**10

    def _next_seq(self) -> int:
        self._seq += 1
        return self._seq

    def connect(self):
        try:
            self.sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        except OSError as exc:
            raise ConnectionError(f"cannot connect to {self.host}:{self.port}: {exc}") from exc
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.settimeout(self.timeout)
        deadline = time.time() + self.timeout
        while time.time() < deadline:
            line = self._read_line(deadline)
            if not line:
                continue
            try:
                obj = json.loads(line)
            except Exception:
                continue
            if isinstance(obj, dict) and obj.get("type") == "hello":
                self.hello = obj
                break
        if self.hello is None:
            raise ConnectionError("did not receive hello frame from bridge")

        # 严格尊重桥握手 auth_required：仅 true 才发 auth 并等 authed；免密桥（false）即便本地 token 非空也绝不发 auth
        if self.hello.get("auth_required"):
            if not self.token:
                raise PermissionError("bridge requires view token but none provided (set --token or check config.yaml)")
            self._send({"cmd": "auth", "token": self.token})
            deadline = time.time() + self.timeout
            while time.time() < deadline:
                obj = self._read_json(deadline)
                if obj and obj.get("type") == "authed":
                    if not obj.get("ok"):
                        raise PermissionError("bridge view token rejected (authed ok=false)")
                    break
            else:
                raise ConnectionError("timeout waiting for authed reply")

    def _send(self, obj: dict):
        data = (json.dumps(obj, ensure_ascii=False, allow_nan=False) + "\n").encode("utf-8")
        self.sock.sendall(data)

    def _read_line(self, deadline: float) -> bytes:
        while True:
            nl = self.buf.find(b"\n")
            if nl >= 0:
                line = self.buf[:nl]
                self.buf = self.buf[nl + 1:]
                return line.decode("utf-8", errors="replace").strip()
            rem = deadline - time.time()
            if rem <= 0:
                return ""
            self.sock.settimeout(max(0.05, min(rem, self.timeout)))
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                return ""
            if not chunk:
                raise ConnectionError("bridge closed TCP connection")
            self.buf += chunk
            if len(self.buf) > 8 * 1024 * 1024:
                raise ConnectionError("bridge line buffer overflow (>8MB)")

    def _read_json(self, deadline: float):
        line = self._read_line(deadline)
        if not line:
            return None
        try:
            obj = json.loads(line)
            return obj if isinstance(obj, dict) else None
        except Exception:
            return None

    def get_param_state(self) -> dict:
        self._send({"cmd": "get_params"})
        deadline = time.time() + self.timeout
        latest = None
        while time.time() < deadline:
            obj = self._read_json(deadline)
            if obj is None:
                if time.time() >= deadline:
                    break
                continue
            if obj.get("type") == "param_state":
                latest = obj
                break
            if obj.get("type") == "error" and "param state unavailable" in str(obj.get("msg", "")):
                raise RuntimeError("strategy bridge has no live param_state published yet")
        if latest is None:
            raise TimeoutError("timed out waiting for param_state from strategy")
        return latest

    def call_write(self, cmd: dict, timeout: float = 5.0) -> dict:
        if not self.hello.get("param_control"):
            raise PermissionError(
                "bridge param_control=false（策略未开启热参写：params.hotparam.controlEnabled=true + 非空 controlToken，且需重启策略生效）")
        if not self.control_token:
            raise PermissionError("no controlToken provided (check params.hotparam.controlToken or futu_ui.env)")
        self._send({"cmd": "admin_auth", "token": self.control_token})
        deadline = time.time() + self.timeout
        authed = False
        while time.time() < deadline:
            obj = self._read_json(deadline)
            if obj is None:
                if time.time() >= deadline:
                    break
                continue
            if obj.get("type") == "admin_authed":
                if not obj.get("ok"):
                    raise PermissionError(f"admin_auth failed: {obj.get('code')} {obj.get('msg') or obj.get('message')}")
                authed = True
                break
        if not authed:
            raise PermissionError("timeout waiting for admin_authed reply from bridge")

        seq = self._next_seq()
        msg = dict(cmd)
        msg["cmd_seq"] = seq
        self._send(msg)
        deadline = time.time() + timeout
        while time.time() < deadline:
            obj = self._read_json(deadline)
            if obj is None:
                if time.time() >= deadline:
                    break
                continue
            if obj.get("type") == "param_ack" and obj.get("cmd_seq") == seq:
                return obj
        raise TimeoutError(
            f"no param_ack within {timeout}s for cmd_seq={seq}; command may still execute if delayed — run 'show' to check version")

    def close(self):
        try:
            if self.sock:
                self.sock.close()
        except Exception:
            pass


def flatten_params_doc(data: dict):
    if not isinstance(data, dict):
        raise ValueError("parameter document root must be a mapping")
    values = {}
    if "fixed" in data or "per_contract" in data:
        for k, v in (data.get("fixed") or {}).items():
            values[str(k)] = v
        for code, sub in (data.get("per_contract") or {}).items():
            if not isinstance(sub, dict):
                raise ValueError(f"per_contract.{code} must be mapping")
            for pk in ("base_spread", "base_qty"):
                if pk in sub:
                    values[f"{pk}.{code}"] = sub[pk]
    else:
        for k, v in data.items():
            values[str(k)] = v
    for k, v in values.items():
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
            raise ValueError(f"parameter {k!r} value {v!r} is not a finite number")
    if not values:
        raise ValueError("no parameter keys found in document")
    return values


def print_diff_and_ack(res: dict):
    ok = bool(res.get("ok"))
    tag = "OK" if ok else "REJECTED"
    dry = " [DRY-RUN 未改状态]" if res.get("dry_run") else ""
    print(f"[{tag}]{dry} code={res.get('code')} version={res.get('version')} changed={res.get('changed')} "
          f"apply_us={res.get('apply_us')} msg={res.get('message') or ''}")
    diffs = res.get("diff") or []
    if diffs:
        print("  变更明细 (old -> new):")
        for d in diffs:
            fk = d.get("full_key") or d.get("key")
            ov = "覆盖" if d.get("overridden") else "基线/未覆盖"
            print(f"    {fk:<28} {d.get('old')} -> {d.get('new')}  [{ov}]")
        if res.get("diff_truncated"):
            print(f"    ... 其余差异省略（共 diff_total={res.get('diff_total')} 项，完整快照见 JSON 状态文件）")
    warns = res.get("warnings") or []
    for w in warns:
        print(f"  [WARN] {w}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Futu MM hot param CLI (direct loopback FutuUiBridge, UI-shared executor)")
    ap.add_argument("--config", default=DEFAULT_CONFIG, help=f"runner config.yaml path (default {DEFAULT_CONFIG})")
    ap.add_argument("--env-file", default=DEFAULT_ENV_FILE, help="futu_ui.env path (fallback for tokens)")
    ap.add_argument("--timeout", type=float, default=5.0)
    sub = ap.add_subparsers(dest="cmd_name", required=True)

    def add_target(p):
        p.add_argument("--label", default=None, help="策略标签 MA / EC 或完整 sid（如 futu_mm_ma_live）")
        p.add_argument("--port", type=int, default=None, help="直接指定桥端口（覆盖按 label 查找）")
        p.add_argument("--host", default="127.0.0.1", help="桥主机（仅允许回环）")
        p.add_argument("--token", default=None, help="桥查看 token（默认自动读取，无需手填）")
        p.add_argument("--control-token", default=None, help="写口令 controlToken（默认自动读取）")
        p.add_argument("--state-dir", default=None, help="generated/param_store 目录（rollback 读取 history 用）")

    p_show = sub.add_parser("show", help="查看当前生效热参、基线、覆盖状态、版本与锁内耗时")
    add_target(p_show)
    p_show.add_argument("--json", action="store_true", help="输出原始 JSON")

    p_set = sub.add_parser("set", help="原子批设置参数 KEY=VALUE ...（支持 base_spread.CODE 合约键）")
    add_target(p_set)
    p_set.add_argument("pairs", nargs="+", metavar="KEY=VAL")
    p_set.add_argument("--reason", default="", help="操作原因（正式执行必填）")
    p_set.add_argument("--actor", default=None)
    p_set.add_argument("--source", default="cli", choices=["cli", "preset", "import", "ui"])
    p_set.add_argument("--dry-run", action="store_true")

    p_rst = sub.add_parser("reset", help="恢复静态基线：指定 KEY ... 或 --all")
    add_target(p_rst)
    p_rst.add_argument("keys", nargs="*", metavar="KEY")
    p_rst.add_argument("--all", action="store_true", help="恢复全部固定键与全部合约覆盖到静态基线")
    p_rst.add_argument("--reason", default="")
    p_rst.add_argument("--actor", default=None)
    p_rst.add_argument("--dry-run", action="store_true")

    p_undo = sub.add_parser("undo", help="撤回上一批正式变更（内存快照恢复）")
    add_target(p_undo)
    p_undo.add_argument("--reason", default="")
    p_undo.add_argument("--actor", default=None)
    p_undo.add_argument("--dry-run", action="store_true")

    p_rb = sub.add_parser("rollback", help="回滚到指定历史版本状态（读 history/v_N.json，产生新版本）")
    add_target(p_rb)
    p_rb.add_argument("--version", type=int, required=True, dest="target_version")
    p_rb.add_argument("--reason", default="")
    p_rb.add_argument("--actor", default=None)
    p_rb.add_argument("--dry-run", action="store_true")

    p_ps = sub.add_parser("preset", help="套用服务器 presets/ 下的套参 yaml")
    add_target(p_ps)
    p_ps.add_argument("--name", required=True, help="套参名（不含 .yaml）")
    p_ps.add_argument("--preset-dir", default=None)
    p_ps.add_argument("--reason", default="")
    p_ps.add_argument("--actor", default=None)
    p_ps.add_argument("--dry-run", action="store_true")

    p_exp = sub.add_parser("export", help="导出当前实际生效参数为扁平 yaml")
    add_target(p_exp)
    p_exp.add_argument("-o", "--output", default=None, help="输出文件路径（缺省打印到 stdout）")

    p_imp = sub.add_parser("import", help="一次性导入 yaml/json 参数包（不监听文件）")
    add_target(p_imp)
    p_imp.add_argument("file", help="yaml 或 json 参数文件路径")
    p_imp.add_argument("--reason", default="")
    p_imp.add_argument("--actor", default=None)
    p_imp.add_argument("--dry-run", action="store_true")

    args = ap.parse_args()
    env_map = read_env_file(args.env_file)
    default_actor = f"cli:{getpass.getuser()}"
    actor = getattr(args, "actor", None) or default_actor

    # 解析目标 port / token / sid / stateDir
    cfg_port, cfg_tok, cfg_ctrl, cfg_sid = None, None, None, None
    matched_strategy_cfg = None
    try:
        if args.label:
            cfg_port, cfg_tok, cfg_ctrl, cfg_sid = resolve_strategy_from_config(args.config, args.label)
            matched_strategy_cfg = _find_strategy_entry(_load_uft_list(args.config), args.label)
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    state_dir = resolve_state_dir(args.config, matched_strategy_cfg, args.state_dir)

    # 端口优先级规则（注释明确）：
    # 1) 显式 --port (>0) 最优先（运维手工指定逃生口）；
    # 2) 指定了 --label/sid 时，其次取 stateDir/ui_bridges.json 中该 sid 且 pid 存活的最晚自报 port ——
    #    因为 ui_bridges.json 记录的是 C++ 桥 bind 成功的实际 boundPort（config ui.port=0 动态分配时唯一可靠来源，
    #    config 固定端口与桥自报不一致时以存活进程的桥自报为准）；
    # 3) 再回落 config 中非 0 的 params.ui.port；仍为 0/空则明确报错（绝不回落 8721 防改错品种）。
    port = args.port if (args.port and args.port > 0) else None
    if not port and cfg_sid:
        reg_port = lookup_registered_bridge_port(state_dir, cfg_sid)
        if reg_port:
            port = reg_port
    if not port and cfg_port and cfg_port > 0:
        port = cfg_port
    if not port:
        if args.label and cfg_sid:
            print(f"ERROR: 策略 {cfg_sid} 未配置 params.ui.port 且 ui_bridges.json 无存活注册端口，且未指定 --port"
                  f"（出于防改错品种安全考虑，不再默认回落 8721；已查 stateDir={state_dir}）", file=sys.stderr)
        else:
            print("ERROR: specify --label (MA/EC/sid) or --port", file=sys.stderr)
        return 1
    host = args.host or "127.0.0.1"
    if host not in ("127.0.0.1", "localhost", "::1"):
        print("ERROR: hotparam_cli only connects to loopback bridge (127.0.0.1)", file=sys.stderr)
        return 1

    token = (args.token if args.token is not None else
             (cfg_tok or os.environ.get("WTFUTU_BRIDGE_TOKEN") or os.environ.get("WTFUTU_UI_TOKEN") or
              env_map.get("WTFUTU_BRIDGE_TOKEN") or env_map.get("WTFUTU_UI_TOKEN") or ""))
    ctrl_tok = (args.control_token if args.control_token is not None else
                (cfg_ctrl or os.environ.get("WTFUTU_CONTROL_TOKEN") or env_map.get("WTFUTU_CONTROL_TOKEN") or ""))

    sess = BridgeSession(host, port, token, ctrl_tok, timeout=args.timeout)
    try:
        sess.connect()
    except Exception as exc:
        print(f"ERROR: bridge connect/auth failed: {exc}", file=sys.stderr)
        return 3

    # 桥身份铁律：按 config 解析到目标 sid 时，桥自报的 hello.sid 必须与之完全一致，防端口填错改错品种；
    # 只传 --port 未传 --label 时，也从 hello.sid（缺失时 get_param_state 的 sid）确认实际连接的 sid 并用于 history 定位。
    bridge_hello_sid = str((sess.hello or {}).get("sid") or "")
    actual_sid = bridge_hello_sid
    if not cfg_sid:
        try:
            ps_probe = sess.get_param_state()
            ps_sid = str(ps_probe.get("sid") or "")
            if bridge_hello_sid and ps_sid and bridge_hello_sid != ps_sid:
                print(f"ERROR: sid mismatch — 桥 hello.sid='{bridge_hello_sid}' 与 param_state.sid='{ps_sid}' 不一致，已中止。", file=sys.stderr)
                sess.close()
                return 3
            actual_sid = ps_sid or bridge_hello_sid
        except Exception as exc:
            print(f"ERROR: --port {port} 已连接但无法核对桥实际 sid（get_param_state 失败）: {exc}，为防改错品种已中止。", file=sys.stderr)
            sess.close()
            return 3
        print(f"[INFO] --port {port} 直连未指定 --label，核对到桥实际 sid='{actual_sid}'", file=sys.stderr)
    if cfg_sid and bridge_hello_sid and bridge_hello_sid != cfg_sid:
        print(f"ERROR: sid mismatch — 端口 {port} 上的桥属于 sid='{bridge_hello_sid}'，但你指定的目标策略是 sid='{cfg_sid}'。"
              f"已中止，未发送任何读写命令（请检查 config.yaml 中该策略的 params.ui.port 是否填错）。", file=sys.stderr)
        sess.close()
        return 3

    try:
        if args.cmd_name == "show":
            ps = sess.get_param_state()
            if args.json:
                print(json.dumps(ps, ensure_ascii=False, indent=2))
                return 0
            print(f"sid={ps.get('sid')}  version=v{ps.get('version')}  persisted=v{ps.get('persisted_version')} "
                  f"({'已落盘一致' if ps.get('persisted') else '落盘追赶中/滞后'})  can_undo={ps.get('can_undo')}")
            print(f"control_enabled={ps.get('control_enabled')}  allow_risk={ps.get('allow_risk')}  "
                  f"锁内应用耗时 last={ps.get('last_apply_us')}us / max={ps.get('max_apply_us')}us")
            groups = []
            for it in ps.get("params") or []:
                g = it.get("group") or "其他"
                if g not in groups:
                    groups.append(g)
            for g in groups:
                print(f"\n[{g}]")
                print(f"  {'参数':<30} {'当前生效':>12} {'静态基线':>12}  {'状态':<10} {'范围 / 单位'}")
                for it in ps.get("params") or []:
                    if (it.get("group") or "其他") != g:
                        continue
                    ov = "显式覆盖" if it.get("overridden") else "基线"
                    lock = " [风控锁]" if it.get("risk_tier") and not ps.get("allow_risk") else ""
                    rng = f"[{it.get('lo')}, {it.get('hi')}] {it.get('unit') or ''}".strip()
                    print(f"  {it.get('key'):<30} {it.get('value'):>12} {it.get('base'):>12}  {ov:<10} {rng}{lock}")
            pcs = ps.get("per_contract") or []
            if pcs:
                print("\n[合约报价覆盖 (base_spread.<code> / base_qty.<code>)]")
                for pc in pcs:
                    bs = pc.get("base_spread") or {}
                    bq = pc.get("base_qty") or {}
                    print(f"  {pc.get('code'):<14} spread={bs.get('value')}({'合约覆盖' if bs.get('overridden') else '回落/静态'}) "
                          f"qty={bq.get('value')}({'合约覆盖' if bq.get('overridden') else '回落/静态'})")
            return 0

        dry_run = bool(getattr(args, "dry_run", False))
        reason = (getattr(args, "reason", "") or "").strip()
        is_readonly_cmd = args.cmd_name in ("show", "export")
        if not dry_run and not reason and not is_readonly_cmd:
            print("ERROR: 正式修改必须提供 --reason \"操作原因\"（加 --dry-run 可先预览不生效）", file=sys.stderr)
            return 1

        cmd = None
        cname = args.cmd_name
        if cname == "set":
            values = {}
            for pair in args.pairs:
                if "=" not in pair:
                    print(f"ERROR: invalid KEY=VAL pair: {pair!r}", file=sys.stderr)
                    return 1
                k, v = pair.split("=", 1)
                k = k.strip()
                try:
                    fv = float(v)
                except ValueError:
                    print(f"ERROR: value for {k} not a number: {v!r}", file=sys.stderr)
                    return 1
                if not math.isfinite(fv):
                    print(f"ERROR: non-finite value for {k}", file=sys.stderr)
                    return 1
                values[k] = fv
            cmd = {"cmd": "set_params", "values": values, "dry_run": dry_run,
                   "reason": reason or "(dry-run)", "actor": actor, "source": args.source}

        elif cname == "reset":
            if args.all and args.keys:
                print("ERROR: --all and explicit keys cannot be used together", file=sys.stderr)
                return 1
            if not args.all and not args.keys:
                print("ERROR: 为避免误清空全部覆盖，请指定要恢复的 KEY ... 或显式加 --all", file=sys.stderr)
                return 1
            cmd = {"cmd": "reset_to_base", "keys": (args.keys if not args.all else []),
                   "dry_run": dry_run, "reason": reason or "(dry-run)", "actor": actor, "source": "cli"}

        elif cname == "undo":
            cmd = {"cmd": "undo_last", "dry_run": dry_run,
                   "reason": reason or "(dry-run)", "actor": actor, "source": "cli"}

        elif cname == "rollback":
            ps = sess.get_param_state()
            sid = str(ps.get("sid") or cfg_sid or actual_sid or "")
            if cfg_sid and ps.get("sid") and str(ps.get("sid")) != cfg_sid:
                print(f"ERROR: sid mismatch — param_state sid={ps.get('sid')} != 期望 {cfg_sid}", file=sys.stderr)
                return 3
            path = os.path.join(state_dir, str(sid), "history", f"v_{args.target_version}.json")
            try:
                snap = load_yaml_file(path)
            except Exception as exc:
                print(f"ERROR: cannot read history snapshot {path} (stateDir={state_dir}): {exc}", file=sys.stderr)
                return 1
            if not isinstance(snap, dict):
                print(f"ERROR: bad history snapshot content in {path}", file=sys.stderr)
                return 1
            if snap.get("sid") and str(snap.get("sid")) != str(sid):
                print(f"ERROR: history file sid {snap.get('sid')} != current strategy sid {sid}", file=sys.stderr)
                return 1
            # ref_version 传当前版本（刚读到的 ps.version，CAS 防并发改参冲突）；目标历史版本放 history_version，
            # 绝不放进 ref_version/target_version（C++ parseHotLiveCommandJson 会把二者都映射到 CAS ref_version）
            cmd = {"cmd": "restore_state",
                   "fixed": snap.get("fixed") or {},
                   "per_contract": snap.get("per_contract") or {},
                   "history_version": args.target_version,
                   "dry_run": dry_run, "reason": reason or f"rollback to v{args.target_version}",
                   "actor": actor, "source": "rollback"}
            cas_v = ps.get("version")
            if isinstance(cas_v, int) and cas_v > 0:
                cmd["ref_version"] = cas_v

        elif cname == "preset":
            if not _SAFE_PRESET_RE.match(args.name):
                print("ERROR: preset name only allows [A-Za-z0-9_-], 1..32 chars", file=sys.stderr)
                return 1
            base_dir = args.preset_dir or os.path.join(
                os.path.dirname(os.path.abspath(args.config)), "presets")
            label_up = (args.label or "").upper()
            short_label = label_up if label_up in ("MA", "EC") else ""
            cands = []
            if short_label:
                cands.append(os.path.join(base_dir, short_label, args.name + ".yaml"))
            cands.append(os.path.join(base_dir, args.name + ".yaml"))
            found = next((p for p in cands if os.path.isfile(p)), None)
            if not found:
                print(f"ERROR: preset file not found, tried: {cands}", file=sys.stderr)
                return 1
            try:
                values = flatten_params_doc(load_yaml_file(found))
            except Exception as exc:
                print(f"ERROR: invalid preset file {found}: {exc}", file=sys.stderr)
                return 1
            cmd = {"cmd": "set_params", "values": values, "dry_run": dry_run,
                   "reason": reason or f"preset:{args.name}", "actor": actor, "source": "preset"}

        elif cname == "export":
            ps = sess.get_param_state()
            flat = {}
            for it in ps.get("params") or []:
                flat[it["key"]] = it["value"]
            for pc in ps.get("per_contract") or []:
                code = pc["code"]
                if (pc.get("base_spread") or {}).get("overridden"):
                    flat[f"base_spread.{code}"] = pc["base_spread"]["value"]
                if (pc.get("base_qty") or {}).get("overridden"):
                    flat[f"base_qty.{code}"] = pc["base_qty"]["value"]
            if yaml is not None:
                text = yaml.safe_dump(flat, allow_unicode=True, sort_keys=False, default_flow_style=False)
            else:
                text = json.dumps(flat, indent=2, ensure_ascii=False) + "\n"
            if args.output:
                with open(args.output, "w", encoding="utf-8") as f:
                    f.write(text)
                print(f"exported {len(flat)} effective params (v{ps.get('version')}) to {args.output}")
            else:
                sys.stdout.write(text)
            return 0

        elif cname == "import":
            try:
                values = flatten_params_doc(load_yaml_file(args.file))
            except Exception as exc:
                print(f"ERROR: cannot parse parameter file {args.file}: {exc}", file=sys.stderr)
                return 1
            cmd = {"cmd": "set_params", "values": values, "dry_run": dry_run,
                   "reason": reason or f"import {os.path.basename(args.file)}", "actor": actor, "source": "import"}

        else:
            print(f"ERROR: unsupported command {cname}", file=sys.stderr)
            return 1

        try:
            res = sess.call_write(cmd, timeout=args.timeout)
        except TimeoutError as exc:
            print(f"TIMEOUT: {exc}", file=sys.stderr)
            return 4
        except (PermissionError, ConnectionError) as exc:
            print(f"AUTH/CONN ERROR: {exc}", file=sys.stderr)
            return 3

        print_diff_and_ack(res)
        return 0 if res.get("ok") else 2
    except Exception as exc:  # noqa: BLE001
        print(f"ERROR: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 1
    finally:
        sess.close()


if __name__ == "__main__":
    sys.exit(main())
