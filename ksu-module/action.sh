#!/system/bin/sh
# KernelSU Manager "Action" button handler:
# Toggles opt-in hands-free BT + USB auto-start/disconnect watcher on/off immediately.

FLAG=/data/local/tmp/carplay_autostart.enabled
WATCHER=/data/local/tmp/wired-auto-watch.sh
PIDFILE=/data/local/tmp/wired_auto_watch.pid
MODDIR="${0%/*}"

# Ensure watcher script is deployed in /data/local/tmp
if [ ! -x "$WATCHER" ] && [ -f "$MODDIR/scripts/wired-auto-watch.sh" ]; then
  cp -f "$MODDIR/scripts/wired-auto-watch.sh" "$WATCHER" && chmod 0755 "$WATCHER"
fi

stop_watcher() {
  if [ -f "$PIDFILE" ]; then
    oldpid=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$oldpid" ] && kill -0 "$oldpid" 2>/dev/null; then
      kill "$oldpid" 2>/dev/null || true
    fi
    rm -f "$PIDFILE"
  fi
  pkill -f "wired-auto-watch.sh" 2>/dev/null || true
}

echo "========================================"
echo " CarPlay USB Bridge - 自动拉起开关"
echo "========================================"

if [ -f "$FLAG" ]; then
  rm -f "$FLAG"
  stop_watcher
  echo "状态: 已关闭"
  echo "已移除开关文件并停止后台监听。"
  echo "说明: 如当前正在投屏，请仍先在 App 内点「安全停止有线 CarPlay」再拔线。"
else
  if [ ! -x "$WATCHER" ]; then
    echo "错误: 未找到可执行脚本 $WATCHER"
    exit 1
  fi
  touch "$FLAG"
  stop_watcher
  nohup sh "$WATCHER" >/dev/null 2>&1 </dev/null &
  sleep 0.5
  newpid=$(cat "$PIDFILE" 2>/dev/null)
  echo "状态: 已开启"
  echo "监听 PID: ${newpid:-启动中}"
  echo "默认目标蓝牙: BT_PEUGEOT (可在 /data/local/tmp/carplay_bt_target 修改)"
  echo "默认启动参数: PROFILE=peugeot_rcc MODE=ui AUDIO=true"
  echo "日志: /data/local/tmp/wired_auto_watch.log"
fi

echo "========================================"
