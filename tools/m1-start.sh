#!/system/bin/sh
# On-device M1/M2 launcher for Redmi K90 Pro Max (myron / a600000.dwc3).
# Always keep wireless ADB enabled before running.
# Usage:
#   M1 (observe-only): su -c 'sh /data/local/tmp/m1-start.sh'
#   M2 (auto-switch):  su -c 'ACK_51=1 AUTO_SWITCH=1 sh /data/local/tmp/m1-start.sh'
set -eu

KO="${KO:-/data/local/tmp/carplay_gadget.ko}"
DAEMON="${DAEMON:-/data/local/tmp/carplay-usbd}"
LOG="${LOG:-/data/local/tmp/m1_events.jsonl}"
ACK_51="${ACK_51:-0}"
AUTO_SWITCH="${AUTO_SWITCH:-0}"
EXTRA_PARAMS="${EXTRA_PARAMS:-}"

[ -f "$KO" ] || { echo "ERROR: missing $KO" >&2; exit 1; }
[ -x "$DAEMON" ] || { echo "ERROR: missing executable $DAEMON" >&2; exit 1; }

echo "[m1] stopping old watcher and unloading carplay_gadget..."
pkill -f "carplay-usbd watch-gadget" 2>/dev/null || true
if lsmod | grep -q '^carplay_gadget '; then
  rmmod carplay_gadget || true
fi
rm -f "$LOG"

echo "[m1] unbinding ConfigFS g1 (writing 'none' to g1/UDC)..."
setprop sys.usb.config none || true
echo "none" > /config/usb_gadget/g1/UDC 2>/dev/null || true

echo "[m1] loading $KO (ack_51=$ACK_51 $EXTRA_PARAMS)..."
insmod "$KO" udc_name=a600000.dwc3 "ack_51=$ACK_51" $EXTRA_PARAMS

WATCH_ARGS=""
if [ "$AUTO_SWITCH" = "1" ]; then
  WATCH_ARGS="--auto-switch"
fi

echo "[m1] starting watcher -> $LOG (auto_switch=$AUTO_SWITCH)..."
nohup "$DAEMON" watch-gadget $WATCH_ARGS > "$LOG" 2>&1 </dev/null &
sleep 1

echo "[m1] UDC function = $(cat /sys/class/udc/a600000.dwc3/function 2>/dev/null)"
echo "[m1] UDC state    = $(cat /sys/class/udc/a600000.dwc3/state 2>/dev/null)"
echo "[m1] initial events:"
cat "$LOG" 2>/dev/null || true
echo "[m1] ready. Plug into car USB-A port, wait 5-10s, then inspect $LOG."
echo "[m1] restore with: su -c 'pkill -f \"carplay-usbd watch-gadget\" 2>/dev/null || true; sh /data/local/tmp/m2-restore.sh'"
