#!/bin/bash
# [仓库托管] 源路径: scripts/deployment/channel_watchdog.sh → 线上 dist/monitor/channel_watchdog.sh
# 修改请改本仓库文件后经 scripts/deployment/sync_ops_scripts.sh 同步（线上同版本）。
# channel_watchdog.sh — 通道/管道 darkness 告警
#
# 检测 (交易日时段内, 周一至周五):
#   1. settlement-stuck: 日志出现 "Querying confirming state" 晚于最近一条
#      "Trading channel ready" → ALERT (TD 重连 settlement 卡死签名)
#   2. pipeline-dark: Runner 日志最新行距今 > 300s → ALERT (主链路整体沉默)
#   3. md-down: 双边统计文件(每 5min 由 MdSpi 落盘)最新 mtime 距今 > 420s → ALERT
#      (行情心跳。原 Parser 日志判定为恒误报: Parser 日志只记连接/订阅事件,
#       tick 到达不写, 交易正常也"沉默" 6h+ — 2026-11-02 修正)
#   4. td-dead: 最近一次 Login failed 晚于最近一次 Login succeed → ALERT
#      (2026-12-06 新增: "行情活+交易死"场景 —— 11-18~12-04 SimNow ErrorID=75
#       封禁 17 个交易日, MD 正常/分钟线照打, 前三探针全部不触发或仅 md-down
#       间接感知; 本探针直接盯交易通道登录态, 跨今日/昨日日志判定防午夜误报)
# 告警写 Logs/channel_watchdog.log + MonSvr 面板推送 + syslog(user.err), 不自动重启。
# cron: */2 * * * 1-5
#
# 2026-12-06 修复: 去重失效 bug —— 原时间戳提取正则 `^\[?[0-9]{4}...` 把 "["
#   捕获进 $last, date -d 解析失败 → last_epoch=0 → 10min 去重永不生效
#   (11-18~12-04 实测 MD-DOWN 每 2min 一条 ×17 天 ≈1.2 万条)。修复: tr -d '[]'。
#   重复间隔 600s → 1800s (持续态告警 30min 复读一次足够, 首报仍即时)。
set -u

DIST="${1:-/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu}"
LOGDIR="$DIST/Logs"
ALERT_LOG="$LOGDIR/channel_watchdog.log"
RUNNER=$(ls -t "$LOGDIR"/Runner_*.log 2>/dev/null | head -1)
YRUNNER=$(ls -t "$LOGDIR"/Runner_*.log 2>/dev/null | sed -n '2p')
# 行情心跳: 最新的双边统计文件 (session 内每 5min flush, 由 MdSpi tick 驱动)
BILAT=$(ls -t "$LOGDIR"/bilateral_stats_*.log 2>/dev/null | head -1)
NOW=$(date +%s)
DOW=$(date +%u)
HM=$(date +%H%M)
HM=$((10#$HM))   # 去前导零, 避免八进制歧义
REPEAT_SEC=1800  # 同类告警重复间隔 (2026-12-06: 600→1800, 持续态降频)

# 交易日时段 (当前 ec 白盘 FD0900 + MA FN2300 夜盘21:00-23:00):
#   09:00-11:30 / 13:30-15:00 / 21:00-22:55
# 2026-12-22 修正: 删除 `HM <= 59` 凌晨 00:00-00:59 误报段(MA 23:00 早已收盘);
#   夜盘尾窗收到 22:55, 22:56 起 closeout 回归/收盘静默不再误报 MD-DOWN/PIPELINE-DARK。
#   (若未来恢复跨零点夜盘品种 ao, 需把对应时段单独加回)
in_session=0
if { [ "$HM" -ge 900 ] && [ "$HM" -le 1130 ]; } ||
   { [ "$HM" -ge 1330 ] && [ "$HM" -le 1500 ]; } ||
   { [ "$HM" -ge 2100 ] && [ "$HM" -le 2255 ]; }; then
    in_session=1
fi
[ "$DOW" -ge 6 ] && [ "$HM" -lt 2100 ] && in_session=0   # 周末日盘休
[ "$DOW" -eq 7 ] && in_session=0

# 小节开盘宽限: 首份统计行落盘前有数分钟空窗,  suppress 误报
grace=0
{ [ "$HM" -ge 900 ] && [ "$HM" -le 910 ]; } ||
{ [ "$HM" -ge 1330 ] && [ "$HM" -le 1340 ]; } ||
{ [ "$HM" -ge 2100 ] && [ "$HM" -le 2110 ]; } && grace=1

# 小节休市窗: 休市内无 tick → 日志/统计沉默属预期, 豁免 pipeline-dark/md-down
# (2026-11-04 实证: 10:15-10:30 休市触发 5 条 MD-DOWN + 5 条 PIPELINE-DARK 误报上页面;
# settlement-stuck 不豁免——卡死可发生在任何时段)
in_break=0
{ [ "$HM" -ge 1015 ] && [ "$HM" -le 1030 ]; } && in_break=1
# 午休窗: 1130-1330 无 tick → 日志/统计沉默属预期, 豁免 pipeline-dark/md-down
# (2026-11-09 实证: 午休 2h 沉默触发 13:30 PIPELINE-DARK(7200s) 误报;
# settlement-stuck 不豁免——13:52 真实卡 confirm 9min 仍被正确捕获)
{ [ "$HM" -ge 1130 ] && [ "$HM" -le 1330 ]; } && in_break=1

alert() {
    local kind="$1" detail="$2"
    # 同类告警 REPEAT_SEC 去重 (2026-12-06 修复: 时间戳提取剥掉方括号,
    # 原 `\[?` 把 "[" 捕获进 $last 致 date -d 失败、去重永不生效)
    if grep -q "$(date +%F).*WD-$kind" "$ALERT_LOG" 2>/dev/null; then
        local last
        last=$(grep "WD-$kind" "$ALERT_LOG" | tail -1 | grep -oE '[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}' | head -1)
        if [ -n "$last" ]; then
            local last_epoch
            last_epoch=$(date -d "$last" +%s 2>/dev/null || echo 0)
            [ $((NOW - last_epoch)) -lt "$REPEAT_SEC" ] && return
        fi
    fi
    echo "[$(date '+%F %T')] WD-$kind $detail" >> "$ALERT_LOG"
    # 页面告警桥: 推送 MonSvr 通知面板 (2026-11-02; 仅回环, 失败不阻塞文件告警)
    python3 - "$kind" "$detail" << 'PYEOF' 2>/dev/null || true
import json, sys, urllib.request
kind, detail = sys.argv[1], sys.argv[2]
req = urllib.request.Request(
    "http://127.0.0.1:8080/wd/alert",
    data=json.dumps({"message": f"WD-{kind} {detail}"[:500]}).encode(),
    headers={"Content-Type": "application/json"}, method="POST")
urllib.request.urlopen(req, timeout=3)
PYEOF
    logger -p user.err "channel_watchdog: WD-$kind $detail" 2>/dev/null || true
}

[ "$in_session" -eq 0 ] && exit 0
[ -z "$RUNNER" ] && { alert NO-RUNNER-LOG "no Runner_*.log under $LOGDIR"; exit 0; }

# 1) settlement-stuck
last_query=$(grep -a "Querying confirming state" "$RUNNER" | tail -1 | grep -oE '^\[[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tr -d '[' | head -1)
last_ready=$(grep -a "Trading channel ready" "$RUNNER" | tail -1 | grep -oE '^\[[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | tr -d '[' | head -1)
if [ -n "$last_query" ]; then
    lq=$(date -d "${last_query//./-}" +%s 2>/dev/null || echo 0)
    lr=0
    [ -n "$last_ready" ] && lr=$(date -d "${last_ready//./-}" +%s 2>/dev/null || echo 0)
    if [ "$lq" -gt "$lr" ] && [ $((NOW - lq)) -gt 300 ]; then
        alert SETTLEMENT-STUCK "settlement-confirm at $last_query, no channel-ready since ($RUNNER)"
    fi
fi

# 2) pipeline-dark: Runner 日志沉默 > 300s (小节休市豁免)
mtime=$(stat -c %Y "$RUNNER")
age=$((NOW - mtime))
{ [ "$age" -gt 300 ] && [ "$in_break" -eq 0 ]; } && alert PIPELINE-DARK "Runner log silent ${age}s ($RUNNER)"

# 3) md-down (2026-12-08 修订): 行情心跳改为 Runner 日志 [QUOTE] 行 (hotQuote 样本 = tick 到达铁证)。
#    原探针用 bilateral_stats 文件 mtime —— 该文件行由成交/section 事件驱动, "有行情无成交"时段
#    (如 MA701 夜盘新上、盘口不动) mtime 停更 → 误报。QUOTE 行对多品种(ec/ma)天然覆盖。
if [ "$grace" -eq 0 ] && [ "$in_break" -eq 0 ]; then
    last_quote=$(grep -ah "\[QUOTE\]" "$YRUNNER" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | head -1)
    if [ -z "$last_quote" ]; then
        # QUOTE 行缺失(样本闸刚起/无 tick) —— 回退检查 bilateral 文件存在性
        [ -z "$BILAT" ] && alert MD-DOWN "no bilateral_stats log found"
    else
        lq=$(date -d "${last_quote//./-}" +%s 2>/dev/null || echo 0)
        if [ "$lq" -gt 0 ] && [ $((NOW - lq)) -gt 420 ]; then
            alert MD-DOWN "no quote heartbeat since $last_quote, all contracts silent"
        fi
    fi
fi

# 4) td-dead (2026-12-06 新增): 交易通道死亡 —— 最近一次 Login failed 晚于
#    最近一次 Login succeed (跨今日/昨日 Runner 日志, 防午夜换文件误报)。
#    覆盖 "MD 正常 + 交易通道封禁/掉线" 场景 (11-18~12-04 ErrorID=75 实证:
#    前三探针在此场景下 17 天仅 md-down 间接感知)。
last_fail=$(grep -ah "Login failed" "$YRUNNER" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | head -1)
last_ok=$(grep -ah "Login succeed" "$YRUNNER" "$RUNNER" 2>/dev/null | tail -1 | grep -oE '[0-9]{4}\.[0-9]{2}\.[0-9]{2} [0-9:]{8}' | head -1)
if [ -n "$last_fail" ]; then
    lf=$(date -d "${last_fail//./-}" +%s 2>/dev/null || echo 0)
    lo=0
    [ -n "$last_ok" ] && lo=$(date -d "${last_ok//./-}" +%s 2>/dev/null || echo 0)
    if [ "$lf" -gt "$lo" ]; then
        alert TD-DEAD "last Login FAILED at $last_fail, no success since (trading channel dead, MD may be alive)"
    fi
fi

exit 0
