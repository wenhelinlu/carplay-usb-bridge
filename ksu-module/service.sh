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

# Sync bundled binaries and helper scripts to /data/local/tmp so HyperCar's
# one-tap button works out of the box even after clearing /data/local/tmp.
if [ -d "$MODDIR/scripts" ]; then
  for f in "$MODDIR"/scripts/*.sh; do
    [ -f "$f" ] || continue
    base="${f##*/}"
    cp -f "$f" "/data/local/tmp/$base" && chmod 0755 "/data/local/tmp/$base"
  done
fi
if [ -f "$MODDIR/bin/carplay-usbd" ]; then
  cp -f "$MODDIR/bin/carplay-usbd" /data/local/tmp/carplay-usbd && chmod 0755 /data/local/tmp/carplay-usbd
fi
if [ -f "$MODDIR/modules/carplay_gadget.ko" ]; then
  cp -f "$MODDIR/modules/carplay_gadget.ko" /data/local/tmp/carplay_gadget.ko && chmod 0644 /data/local/tmp/carplay_gadget.ko
fi

# Allow untrusted_app_34 (hypercar-wired) to use SCM_RIGHTS sockets from ksu daemon.
KSUD=$(which ksud 2>/dev/null || echo /data/adb/ksu/bin/ksud)
if [ -x "$KSUD" ]; then
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu tcp_socket { read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu udp_socket { read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
  "$KSUD" sepolicy patch "allow untrusted_app_34 ksu unix_stream_socket { connectto read write getattr getopt setopt shutdown ioctl }" >/dev/null 2>&1 || true
fi

# Opt-in hands-free BT+USB auto start/stop watcher (disabled unless flag file exists).
BASE_DESC="Root USB gadget and role-switch bridge for wired CarPlay (SM8850 / Android 17). Tap Action to toggle."
PROP="$MODDIR/module.prop"
set_prop_status() {
  [ -f "$PROP" ] || PROP="/data/adb/modules/carplay_usb_bridge/module.prop"
  [ -f "$PROP" ] || return 0
  tmp="${PROP}.tmp.$$"
  grep -v '^description=' "$PROP" > "$tmp" 2>/dev/null || true
  printf 'description=%s | %s\n' "$1" "$BASE_DESC" >> "$tmp"
  mv -f "$tmp" "$PROP" && chmod 0644 "$PROP"
}

if [ -f /data/local/tmp/carplay_autostart.enabled ] && [ -x /data/local/tmp/wired-auto-watch.sh ]; then
  nohup sh /data/local/tmp/wired-auto-watch.sh >/dev/null 2>&1 </dev/null &
  set_prop_status "🟢 自动拉起: 已开启"
else
  set_prop_status "🔴 自动拉起: 已关闭"
fi
