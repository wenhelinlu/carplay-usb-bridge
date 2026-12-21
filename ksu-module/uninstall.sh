#!/system/bin/sh
# Safely unload carplay_gadget and restore default USB ADB/ConfigFS state.
if lsmod | grep -q '^carplay_gadget '; then
  rmmod carplay_gadget || true
fi
if [ -e /sys/class/usb_role/a600000.ssusb-role-switch/role ]; then
  echo none > /sys/class/usb_role/a600000.ssusb-role-switch/role 2>/dev/null || true
fi
if [ -e /sys/devices/platform/soc/a600000.ssusb/mode ]; then
  echo none > /sys/devices/platform/soc/a600000.ssusb/mode 2>/dev/null || true
fi
if [ -e /config/usb_gadget/g1/UDC ]; then
  echo a600000.dwc3 > /config/usb_gadget/g1/UDC 2>/dev/null || true
fi
setprop sys.usb.config adb 2>/dev/null || true
