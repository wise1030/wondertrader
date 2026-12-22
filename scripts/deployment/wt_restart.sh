#!/bin/bash
# [仓库托管] 源路径: scripts/deployment/wt_restart.sh → 线上 dist/monitor/wt_restart.sh
# 修改请改本仓库文件后经 scripts/deployment/sync_ops_scripts.sh 同步。
# WtUftRunner 重启脚本 (防重复实例)
# 用途: cron 定时调用 / 手动重启
#
# 2026-12-06 新增 (审计报告 U1-2): 登录结果检测 —— 原"验证"环节只确认进程存在,
#   登录失败被原样写进无人看的 cron 日志; 11-18~12-04 SimNow ErrorID=75 封禁期间,
#   本脚本每天 2 次盲目重启注定失败的进程, 每次重启新增失败尝试持续给封禁续期。
#   现: 启动后检测登录结果; 连续 3 个值守窗失败 → 自动注释 crontab 值守行
#   (停止给封禁续期) + 高等级告警; 登录成功自动清零计数。
DIST="${WT_DIST:-/home/ubuntu/projects/wondertrader/dist/WtRunnerFutu}"
ALERT_LOG=$DIST/Logs/channel_watchdog.log
FAIL_COUNT_FILE=/tmp/wt_restart_login_fail_count
# 2026-12-22: nohup 日志不再每次重启截断(历史崩溃堆栈曾因截断丢失)
START_LOG="/tmp/wt_uft_cron_restart_$(date +%Y%m%d_%H%M%S)_$$.log"

echo "$(date): === 重启 WtUftRunner ==="

# 停止所有旧进程 (避免重复实例)
PIDS=$(pgrep -f "WtUftRunner.*config.yaml")
if [ -n "$PIDS" ]; then
  echo "$(date): 停止旧进程: $PIDS"
  echo "$PIDS" | xargs kill 2>/dev/null
  sleep 2
  # 强杀残留
  PIDS2=$(pgrep -f "WtUftRunner.*config.yaml")
  if [ -n "$PIDS2" ]; then
    echo "$(date): 强杀残留: $PIDS2"
    echo "$PIDS2" | xargs kill -9 2>/dev/null
    sleep 1
  fi
fi

# 启动新进程
cd $DIST
# 12-06 U1-6: CTP flow 目录在 tmpfs (tdtraders.yaml flowdir=/dev/shm/ctp_flow),
# tmpfs 重启即空, 每次启动前确保存在
mkdir -p /dev/shm/ctp_flow
nohup bash start.sh > $START_LOG 2>&1 &
# 固定软链指向最新日志, 保持 /tmp/wt_uft_cron_restart.log 查看兼容; 清理 7 天前旧日志
ln -sf "$START_LOG" /tmp/wt_uft_cron_restart.log
find /tmp -maxdepth 1 -name 'wt_uft_cron_restart_2*.log' -mtime +7 -delete 2>/dev/null || true
sleep 3

# 验证
NEW_PID=$(pgrep -f "WtUftRunner.*config.yaml" | head -1)
if [ -z "$NEW_PID" ]; then
  echo "$(date): 启动失败!"
  echo "[$(date '+%F %T')] WD-RESTART-FAIL WtUftRunner 进程未起来 (见 $START_LOG)" >> "$ALERT_LOG"
  exit 1
fi
echo "$(date): 新进程 $NEW_PID 已启动"

# 等待登录尝试完成 (实测启动后 ~3-5s 出登录结果)
sleep 12

LOGIN_OK=$(grep -ac "Login succeed" $START_LOG 2>/dev/null || true)
LOGIN_FAIL=$(grep -ac "Login failed" $START_LOG 2>/dev/null || true)
LOGIN_OK=${LOGIN_OK:-0}
LOGIN_FAIL=${LOGIN_FAIL:-0}

if [ "$LOGIN_OK" -gt 0 ]; then
  echo "$(date): 登录成功"
  echo 0 > "$FAIL_COUNT_FILE"
elif [ "$LOGIN_FAIL" -gt 0 ]; then
  FAILS=$(cat "$FAIL_COUNT_FILE" 2>/dev/null || echo 0)
  FAILS=$((FAILS + 1))
  echo "$FAILS" > "$FAIL_COUNT_FILE"
  echo "$(date): 登录失败 (连续第 $FAILS 个值守窗)"
  echo "[$(date '+%F %T')] WD-TD-LOGIN-FAIL 登录失败 (连续 ${FAILS} 窗): $(grep -a 'Login failed' $START_LOG | tail -1 | cut -c1-160)" >> "$ALERT_LOG"
  if [ "$FAILS" -ge 3 ]; then
    # 连续 3 窗失败 → 自动停值守 (停止给柜台封禁续期), 人工解封后恢复
    if crontab -l 2>/dev/null | grep -q "^40 .*monitor/wt_restart.sh"; then
      crontab -l 2>/dev/null | sed "s|^\(40 .*monitor/wt_restart.sh.*\)$|# DISABLED-LOGINFAIL-$(date +%F)(连续${FAILS}窗登录失败,解封后人工恢复): \1|" | crontab -
      echo "$(date): 已连续 $FAILS 窗登录失败, 值守行已自动注释 (crontab 标记 DISABLED-LOGINFAIL)"
      echo "[$(date '+%F %T')] WD-TD-CRON-DISABLED 连续 ${FAILS} 窗登录失败, wt_restart 值守行已自动注释 —— 停止无效重试给封禁续期; 解封后人工恢复 crontab 并重启" >> "$ALERT_LOG"
    fi
  fi
else
  echo "$(date): 登录结果未知 (无 Login 行, 可能启动缓慢), 不计数"
fi
