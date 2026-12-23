#!/system/bin/sh
# Emergency on-device restore script for Redmi K90 Pro Max (myron / a600000.dwc3).
# Run via wireless ADB: su -c 'sh /data/local/tmp/m2-restore.sh'
set -u

echo "[restore] unloading carplay_gadget (if loaded)..."
if lsmod | grep -q '^carplay_gadget '; then
  rmmod carplay_gadget || echo "[restore] warning: rmmod failed"
  sleep 0.5
fi

echo "[restore] resetting DWC3 role to none..."
if [ -w /sys/class/usb_role/a600000.ssusb-role-switch/role ]; then
  echo none > /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null || true
elif [ -w /sys/devices/platform/soc/a600000.ssusb/mode ]; then
  echo none > /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || true
fi
sleep 1.5

echo "[restore] rebinding ConfigFS g1 to a600000.dwc3..."
if [ -w /config/usb_gadget/g1/UDC ]; then
  echo a600000.dwc3 > /config/usb_gadget/g1/UDC 2>/dev/null || true
fi

echo "[restore] setting sys.usb.config=adb..."
setprop sys.usb.config adb || true

echo "[restore] current state:"
echo "  sys.usb.config = $(getprop sys.usb.config)"
echo "  g1/UDC         = $(cat /config/usb_gadget/g1/UDC 2>/dev/null)"
echo "  ssusb role     = $(cat /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null)"
echo "  ssusb mode     = $(cat /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null)"
echo "  data_role      = $(cat /sys/class/typec/port0/data_role 2>/dev/null)"
echo "  power_role     = $(cat /sys/class/typec/port0/power_role 2>/dev/null)"
