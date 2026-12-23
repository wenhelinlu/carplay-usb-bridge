#!/system/bin/sh
# KernelSU Manager "Action" button handler:
# Toggles opt-in hands-free BT + USB auto-start/disconnect watcher on/off immediately
# and updates module.prop description with a traffic-light indicator (🟢 / 🔴).

FLAG=/data/local/tmp/carplay_autostart.enabled
WATCHER=/data/local/tmp/wired-auto-watch.sh
PIDFILE=/data/local/tmp/wired_auto_watch.pid
MODDIR="${0%/*}"
PROP="$MODDIR/module.prop"
BASE_DESC="Root USB gadget and role-switch bridge for wired CarPlay (SM8850 / Android 17). Tap Action to toggle."

update_prop_status() {
  state_label="$1"
  [ -f "$PROP" ] || PROP="/data/adb/modules/carplay_usb_bridge/module.prop"
  [ -f "$PROP" ] || return 0
  tmp="${PROP}.tmp.$$"
  grep -v '^description=' "$PROP" > "$tmp" 2>/dev/null || true
  printf 'description=%s | %s\n' "$state_label" "$BASE_DESC" >> "$tmp"
  mv -f "$tmp" "$PROP" && chmod 0644 "$PROP"
}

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
  update_prop_status "🔴 自动拉起: 已关闭"
  echo "状态: 🔴 已关闭"
  echo "已移除开关文件并停止后台监听。"
  echo "说明: 如当前正在投屏，请仍先在 App 内点「安全停止有线 CarPlay」再拔线。"
else
  if [ ! -x "$WATCHER" ]; then
    update_prop_status "🟡 自动拉起: 缺少脚本"
    echo "错误: 🟡 未找到可执行脚本 $WATCHER"
    exit 1
  fi
  touch "$FLAG"
  stop_watcher
  nohup sh "$WATCHER" >/dev/null 2>&1 </dev/null &
  sleep 0.5
  newpid=$(cat "$PIDFILE" 2>/dev/null)
  if [ -n "$newpid" ] && kill -0 "$newpid" 2>/dev/null; then
    update_prop_status "🟢 自动拉起: 已开启"
    echo "状态: 🟢 已开启"
    echo "监听 PID: $newpid"
  else
    update_prop_status "🟡 自动拉起: 启动异常"
    echo "状态: 🟡 开关已开启，但监听进程未确认运行"
  fi
  echo "默认目标蓝牙: BT_PEUGEOT (可在 /data/local/tmp/carplay_bt_target 修改)"
  echo "默认启动参数: PROFILE=peugeot_rcc MODE=ui AUDIO=true"
  echo "日志: /data/local/tmp/wired_auto_watch.log"
fi

echo "========================================"
echo "提示: 返回 KernelSU 模块列表刷新即可看到红绿灯状态。"
