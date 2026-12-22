#!/system/bin/sh
# Capture a complete M4/M5 wired CarPlay diagnostic snapshot to /data/local/tmp.
set -u

TS=$(date +%Y%m%d_%H%M%S)
OUT="${1:-/data/local/tmp/m4_diag_${TS}.txt}"

{
  echo "=== M4/M5 Diagnostic Snapshot ($TS) ==="
  echo "--- Build / Kernel ---"
  uname -a
  getprop ro.build.display.id
  getprop sys.usb.config
  echo "--- Module & USB Role ---"
  lsmod | grep carplay_gadget || echo "carplay_gadget=UNLOADED"
  echo "g1/UDC=$(cat /config/usb_gadget/g1/UDC 2>/dev/null)"
  echo "role=$(cat /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null)"
  echo "mode=$(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null)"
  echo "data_role=$(cat /sys/class/typec/port0/data_role 2>/dev/null)"
  echo "power_role=$(cat /sys/class/typec/port0/power_role 2>/dev/null)"
  echo "--- usb0 & IPv6 policy routing ---"
  ip -6 addr show dev usb0 2>&1 || true
  ip -6 rule show 2>&1 || true
  ip -6 neigh show dev usb0 2>&1 || true
  echo "--- carplay-usbd processes ---"
  ps -ef | grep carplay-usbd | grep -v grep || echo "no carplay-usbd running"
  echo "--- /data/local/tmp/m4_daemon.log ---"
  if [ -f /data/local/tmp/m4_daemon.log ]; then
    tail -n 200 /data/local/tmp/m4_daemon.log
  else
    echo "(missing)"
  fi
  echo "--- logcat -d -s HyperCarWired AndroidRuntime:E ---"
  logcat -d -s HyperCarWired AndroidRuntime:E 2>&1 | tail -n 500
  echo "--- dmesg (last 80 lines) ---"
  dmesg 2>&1 | tail -n 80
} > "$OUT" 2>&1

chmod 644 "$OUT"
echo "[m4-diag] saved $OUT ($(wc -c < "$OUT") bytes)"
