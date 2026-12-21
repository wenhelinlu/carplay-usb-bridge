#!/system/bin/sh
MODDIR="${0%/*}"

# Wait for boot completion before touching USB services
until [ "$(getprop sys.boot_completed)" = "1" ]; do
  sleep 2
done

# Do NOT auto-hijack USB gadget on boot during M1/M2 bring-up.
# Users launch carplay-usbd explicitly or via hypercar-wired once M2 is verified.
if [ -x "$MODDIR/bin/carplay-usbd" ]; then
  chmod 0755 "$MODDIR/bin/carplay-usbd"
fi
