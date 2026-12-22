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

# Allow untrusted_app_34 (hypercar-wired) to use SCM_RIGHTS sockets from ksu daemon.
KSUD=$(which ksud 2>/dev/null || echo /data/adb/ksu/bin/ksud)
if [ -x "$KSUD" ]; then
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu tcp_socket { read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu udp_socket { read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu unix_stream_socket { connectto read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
fi
