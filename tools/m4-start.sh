#!/system/bin/sh
# One-command M4 end-to-end wired CarPlay launcher for Redmi K90 Pro Max (myron).
# Always keep wireless ADB enabled!
# SAFETY: Before unplugging the USB cable in HOST mode, ALWAYS run m4-stop.sh / m2-restore.sh!
set -eu

KO="${KO:-/data/local/tmp/carplay_gadget.ko}"
DAEMON="${DAEMON:-/data/local/tmp/carplay-usbd}"
SOCK="${SOCK:-/data/data/io.github.hypercar/cache/carplay_usb.sock}"
AUDIO_SOCK="${AUDIO_SOCK:-/data/data/io.github.hypercar/cache/carplay_audio.sock}"
LOG="${LOG:-/data/local/tmp/m4_daemon.log}"
AUDIO_LOG="${AUDIO_LOG:-/data/local/tmp/m4_audio.log}"
APP_LOG="${APP_LOG:-/data/local/tmp/m4_app.log}"
PROFILE="${PROFILE:-generic}"
MODE="${MODE:-test}"
AUDIO="${AUDIO:-false}"
TONE="${TONE:-false}"
ACK_51="${ACK_51:-1}"

[ -f "$KO" ] || { echo "ERROR: missing $KO" >&2; exit 1; }
[ -x "$DAEMON" ] || { echo "ERROR: missing executable $DAEMON" >&2; exit 1; }

APP_UID=$(stat -c '%u' /data/data/io.github.hypercar)
APP_GID=$(stat -c '%g' /data/data/io.github.hypercar)
APP_CTX=$(ls -Zd /data/data/io.github.hypercar/cache | awk '{print $1}')

# Ensure live SELinux allows untrusted_app_34 to use SCM_RIGHTS sockets from ksu daemon.
KSUD=$(which ksud 2>/dev/null || echo /data/adb/ksu/bin/ksud)
if [ -x "$KSUD" ]; then
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu tcp_socket { read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu udp_socket { read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu unix_stream_socket { connectto read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
fi

echo "[m4] cleaning previous session..."
am broadcast -n io.github.hypercar/.wired.WiredUsbReceiver -a io.github.hypercar.STOP_WIRED_USB >/dev/null 2>&1 || true
pkill -f "carplay-usbd watch-gadget" 2>/dev/null || true
pkill -f "carplay-usbd daemon" 2>/dev/null || true
pkill -f "WiredAudioHelper" 2>/dev/null || true
pkill -f "logcat.*m4_app.log" 2>/dev/null || true
pkill -f "HyperCarWiredUI" 2>/dev/null || true
if lsmod | grep -q '^carplay_gadget '; then
  i=0
  while lsmod | grep -q '^carplay_gadget ' && [ "$i" -lt 6 ]; do
    rmmod carplay_gadget 2>/dev/null || true
    if lsmod | grep -q '^carplay_gadget '; then
      i=$((i + 1))
      echo "[m4] carplay_gadget still busy (retry $i/6)..."
      sleep 0.4
    fi
  done
  if lsmod | grep -q '^carplay_gadget '; then
    echo "ERROR: carplay_gadget is STILL loaded — aborting to prevent dwc3_msm panic!" >&2
    exit 1
  fi
fi
rm -f "$SOCK" "$AUDIO_SOCK" "$LOG" "$AUDIO_LOG" "$APP_LOG"
ip -6 rule del pref 10500 2>/dev/null || true
logcat -c
# Persist key CarPlay/audio/bitrate logs across logcat rotation for post-drive diagnosis.
nohup logcat -v time -s HyperCarWired HyperCarWiredUI HyperCarWiredShell > "$APP_LOG" 2>&1 </dev/null &

# Save current phone orientation lock once so m4-stop.sh can restore it (CarWith may unlock it).
ROT_FILE=/data/local/tmp/m4_saved_rot
if [ ! -f "$ROT_FILE" ]; then
  ACC_ROT=$(settings get system accelerometer_rotation 2>/dev/null || echo "")
  USR_ROT=$(settings get system user_rotation 2>/dev/null || echo "")
  if [ -n "$ACC_ROT" ] && [ "$ACC_ROT" != "null" ]; then
    printf '%s %s\n' "$ACC_ROT" "${USR_ROT:-0}" > "$ROT_FILE"
    echo "[m4] saved rotation lock: accel=$ACC_ROT user=${USR_ROT:-0}"
  fi
fi

# SAFETY: Never insmod carplay_gadget while dwc3_msm is still in/leaving HOST mode.
# Fast HOST->NONE->insmod races hit a NULL dereference at +0x168 inside
# dwc3_msm_notify_event() via entry_dwc3_gadget_pullup() kretprobe.
ROLE_NODE=/sys/class/usb_role/a600000.ssusb-role-switch/role
CUR_ROLE=$(cat "$ROLE_NODE" 2>/dev/null || echo "")
if [ "$CUR_ROLE" = "host" ]; then
  echo "[m4] DWC3 currently in host role; resetting to none and settling 2.5s..."
  if [ -w "$ROLE_NODE" ]; then
    echo none > "$ROLE_NODE" 2>/dev/null || true
  fi
  k=0
  while [ "$(cat "$ROLE_NODE" 2>/dev/null || echo "")" = "host" ] && [ "$k" -lt 20 ]; do
    sleep 0.1
    k=$((k + 1))
  done
  sleep 2.5
fi

echo "[m4] unbinding g1 and loading $KO (ack_51=$ACK_51)..."
setprop sys.usb.config none || true
k=0
while [ "$(getprop sys.usb.config)" != "none" ] && [ "$k" -lt 20 ]; do
  sleep 0.1
  k=$((k + 1))
done
echo "none" > /config/usb_gadget/g1/UDC 2>/dev/null || true
sleep 0.8
insmod "$KO" udc_name=a600000.dwc3 "ack_51=$ACK_51"

echo "[m4] starting carplay-usbd daemon on $SOCK..."
nohup "$DAEMON" daemon "$SOCK" > "$LOG" 2>&1 </dev/null &
i=0
while [ ! -S "$SOCK" ] && [ "$i" -lt 20 ]; do
  sleep 0.1
  i=$((i + 1))
done
[ -S "$SOCK" ] || { echo "ERROR: socket $SOCK did not appear" >&2; cat "$LOG"; exit 1; }
chown "$APP_UID:$APP_GID" "$SOCK"
chcon "$APP_CTX" "$SOCK" 2>/dev/null || true

if [ "$AUDIO" = "true" ] && [ "$TONE" != "true" ]; then
  APK_PATH=$(pm path io.github.hypercar 2>/dev/null | head -n 1 | sed 's/^package://')
  if [ -n "$APK_PATH" ]; then
    echo "[m4] starting WiredAudioHelper (REMOTE_SUBMIX, zero-Shizuku) on $AUDIO_SOCK..."
    CLASSPATH="$APK_PATH" nohup app_process64 / io.github.hypercar.wired.WiredAudioHelper "$AUDIO_SOCK" > "$AUDIO_LOG" 2>&1 </dev/null &
    j=0
    while [ ! -S "$AUDIO_SOCK" ] && [ "$j" -lt 25 ]; do
      sleep 0.1
      j=$((j + 1))
    done
    if [ -S "$AUDIO_SOCK" ]; then
      chown "$APP_UID:$APP_GID" "$AUDIO_SOCK"
      chcon "$APP_CTX" "$AUDIO_SOCK" 2>/dev/null || true
      echo "[m4] WiredAudioHelper ready on $AUDIO_SOCK"
    else
      echo "[m4] WARNING: $AUDIO_SOCK did not appear; check $AUDIO_LOG"
    fi
  else
    echo "[m4] WARNING: could not locate io.github.hypercar APK for WiredAudioHelper"
  fi
fi

if ! pidof io.github.hypercar >/dev/null 2>&1; then
  echo "[m4] waking io.github.hypercar (HyperOS drops broadcasts to cold apps)..."
  am start -n io.github.hypercar/.ui.MainActivity >/dev/null 2>&1 || true
  sleep 1.5
fi

echo "[m4] triggering HyperCar wired session (profile=$PROFILE mode=$MODE audio=$AUDIO tone=$TONE)..."
am broadcast -n io.github.hypercar/.wired.WiredUsbReceiver \
  -a io.github.hypercar.START_WIRED_USB \
  --es socket_path "$SOCK" \
  --ez observe_only false \
  --es profile "$PROFILE" \
  --es mode "$MODE" \
  --ez audio "$AUDIO" \
  --ez tone "$TONE"

echo "[m4] ready! Monitor with: logcat -s HyperCarWired"
echo "[m4] SAFETY: run 'sh /data/local/tmp/m4-stop.sh' BEFORE unplugging USB cable!"
