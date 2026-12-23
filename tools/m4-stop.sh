#!/system/bin/sh
# One-command safe stop & USB restore for Redmi K90 Pro Max (myron).
# ALWAYS run this BEFORE unplugging the USB cable when in HOST mode!
set -u

SOCK="${SOCK:-/data/data/io.github.hypercar/cache/carplay_usb.sock}"
AUDIO_SOCK="${AUDIO_SOCK:-/data/data/io.github.hypercar/cache/carplay_audio.sock}"

echo "[m4-stop] stopping HyperCar wired session..."
am broadcast -n io.github.hypercar/.wired.WiredUsbReceiver -a io.github.hypercar.STOP_WIRED_USB >/dev/null 2>&1 || true
sleep 0.5

echo "[m4-stop] stopping carplay-usbd & audio helper..."
pkill -f "carplay-usbd watch-gadget" 2>/dev/null || true
pkill -f "carplay-usbd daemon" 2>/dev/null || true
pkill -f "WiredAudioHelper" 2>/dev/null || true
pkill -f "HyperCarWiredUI" 2>/dev/null || true
sleep 0.3

echo "[m4-stop] cleaning IPv6 policy route pref 10500..."
ip -6 rule del pref 10500 2>/dev/null || true
rm -f "$SOCK" "$AUDIO_SOCK"

if [ -x /data/local/tmp/m2-restore.sh ]; then
  sh /data/local/tmp/m2-restore.sh
else
  echo "[m4-stop] warning: /data/local/tmp/m2-restore.sh missing"
fi

if lsmod | grep -q '^carplay_gadget '; then
  echo "[m4-stop] WARNING: carplay_gadget is STILL loaded — do NOT unplug cable yet!"
  exit 1
fi
echo "[m4-stop] SAFE: carplay_gadget=UNLOADED, sys.usb.config=$(getprop sys.usb.config)"
