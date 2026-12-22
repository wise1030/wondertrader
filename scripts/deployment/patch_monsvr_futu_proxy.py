#!/usr/bin/env python3
"""幂等给期货 MonSvr `runMonSvr.py` 挂载 `/futu` 反向代理补丁（含备份与语法校验）。

用法（线上）:
    python3 scripts/deployment/patch_monsvr_futu_proxy.py \
        --script /home/ubuntu/projects/wondertrader/dist/monitor/runMonSvr.py \
        --proxy-dir /home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/middleware

应用后用 systemd 重启（注意单元名虽为 wt-monitor-turtle，但 ExecStart 是期货 8080 的 runMonSvr.py）:
    sudo systemctl restart wt-monitor-turtle.service
切勿 kill 后手工 nohup 再起（systemd Restart=always 会自动拉起，手工进程会因端口占用退出或双跑）。
"""
import argparse
import os
import py_compile
import shutil
import stat

MARKER = "attach_futu_console_proxy"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--script", default="/home/ubuntu/projects/wondertrader/dist/monitor/runMonSvr.py")
    ap.add_argument("--proxy-dir", default="/home/ubuntu/projects/wondertrader/dist/monitor/futu-ui/middleware")
    args = ap.parse_args()

    proxy_file = os.path.join(args.proxy_dir, "monsvr_proxy.py")
    if not os.path.isfile(proxy_file):
        raise SystemExit(f"monsvr_proxy.py not found at {proxy_file} (run deploy_ui.sh first)")

    with open(args.script, encoding="utf-8") as f:
        s = f.read()

    bak = args.script + ".bak_futu_proxy"
    if not os.path.exists(bak):
        shutil.copy2(args.script, bak)

    anchor = '    print(f"[runMonSvr] console: http://{args.host}:{args.port}/console")'
    if MARKER not in s:
        if anchor not in s:
            raise SystemExit("anchor not found in runMonSvr.py; refusing to patch")
        inject = f'''    # FutuConsole 子路径反代（复用腾讯云安全组已放行的 8080 端口；异常隔离不影响 MonSvr 原功能）
    try:
        import sys as _sys
        _futu_mw_dir = {args.proxy_dir!r}
        if _futu_mw_dir not in _sys.path:
            _sys.path.insert(0, _futu_mw_dir)
        from monsvr_proxy import attach_futu_console_proxy
        attach_futu_console_proxy(svr.app, upstream_base="http://127.0.0.1:8003", prefix="/futu")
        print("[runMonSvr] FutuConsole proxy mounted at /futu/ -> http://127.0.0.1:8003")
    except Exception as _proxy_err:
        print(f"[runMonSvr] WARN: FutuConsole proxy mount failed (MonSvr unaffected): {{_proxy_err}}")

'''
        s = s.replace(anchor, inject + anchor, 1)
        tmp = args.script + ".tmp_futu"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(s)
        st = os.stat(args.script)
        os.chmod(tmp, stat.S_IMODE(st.st_mode))
        os.replace(tmp, args.script)

    py_compile.compile(args.script, doraise=True)
    py_compile.compile(proxy_file, doraise=True)
    print("PATCH_OK", args.script)


if __name__ == "__main__":
    main()
