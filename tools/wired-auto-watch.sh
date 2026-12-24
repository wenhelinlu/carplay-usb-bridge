#!/system/bin/sh
# wired-auto-watch.sh - Hands-free auto start/stop for wired CarPlay on BT + USB events.
# Enable:  touch /data/local/tmp/carplay_autostart.enabled
# Disable: rm -f /data/local/tmp/carplay_autostart.enabled
# Optional config: /data/local/tmp/carplay_autostart.conf (PROFILE/MODE/AUDIO/TONE)
# POSIX/toybox sh compatible. Never writes power_role=source; always stops via m4-stop.sh.

BASE=/data/local/tmp
PIDFILE=$BASE/wired_auto_watch.pid
LOGFILE=$BASE/wired_auto_watch.log
ENABLE_FLAG=$BASE/carplay_autostart.enabled
CONF_FILE=$BASE/carplay_autostart.conf
BT_TARGET_FILE=$BASE/carplay_bt_target
DAEMON_LOG=$BASE/m4_daemon.log
START_SCRIPT=$BASE/m4-start.sh
STOP_SCRIPT=$BASE/m4-stop.sh

USB_ONLINE=/sys/class/power_supply/usb/online
TYPEC_PARTNER=/sys/class/typec/port0-partner
GADGET_MOD=carplay_gadget

POLL=2
COOLDOWN=20
START_GRACE=12
OFFLINE_CONFIRM=2
LOG_MAX=65536

log() {
    ts=$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "?")
    printf '%s %s\n' "$ts" "$*" >> "$LOGFILE" 2>/dev/null
}

rotate_log() {
    [ -f "$LOGFILE" ] || return 0
    size=$(wc -c < "$LOGFILE" 2>/dev/null || echo 0)
    if [ "$size" -gt "$LOG_MAX" ]; then
        tail -c 32768 "$LOGFILE" > "$LOGFILE.tmp" 2>/dev/null && mv "$LOGFILE.tmp" "$LOGFILE"
    fi
}

# --- single instance guard ---
if [ -f "$PIDFILE" ]; then
    oldpid=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$oldpid" ] && kill -0 "$oldpid" 2>/dev/null; then
        echo "already running (pid $oldpid)" >&2
        exit 0
    fi
fi
echo $$ > "$PIDFILE"
trap 'rm -f "$PIDFILE"; log "watcher exiting (signal)"; exit 0' INT TERM HUP

# --- helpers ---
bt_connected() {
    target="BT_PEUGEOT"
    [ -f "$BT_TARGET_FILE" ] && target=$(cat "$BT_TARGET_FILE" 2>/dev/null)
    [ -n "$target" ] || target="BT_PEUGEOT"
    command -v dumpsys >/dev/null 2>&1 || return 1
    # Single dumpsys call; match bonded/connected state for the exact target name.
    dumpsys bluetooth_manager 2>/dev/null | grep -A6 "$target" | grep -qiE "Connected: true|state=CONNECTED|mConnectionState: 2" && return 0
    return 1
}

usb_online() {
    if [ -f "$USB_ONLINE" ]; then
        v=$(cat "$USB_ONLINE" 2>/dev/null)
        [ "$v" = "1" ] && return 0
    fi
    [ -e "$TYPEC_PARTNER" ] && return 0
    return 1
}

gadget_loaded() {
    lsmod 2>/dev/null | grep -q "^$GADGET_MOD " && return 0
    [ -d "/sys/module/$GADGET_MOD" ] && return 0
    return 1
}

daemon_disconnect() {
    [ -f "$DAEMON_LOG" ] || return 1
    tail -n 20 "$DAEMON_LOG" 2>/dev/null | grep -qE "os error 108|ENOTCONN|Broken pipe" && return 0
    return 1
}

do_start() {
    PROFILE="peugeot_rcc"
    MODE="ui"
    AUDIO="true"
    TONE="false"
    [ -f "$CONF_FILE" ] && . "$CONF_FILE"
    log "START: bt+usb detected, launching m4-start.sh (PROFILE=$PROFILE MODE=$MODE AUDIO=$AUDIO TONE=$TONE)"
    PROFILE="$PROFILE" MODE="$MODE" AUDIO="$AUDIO" TONE="$TONE" sh "$START_SCRIPT" >> "$LOGFILE" 2>&1 &
    now=$(date +%s 2>/dev/null || echo 0)
    starting_until=$((now + START_GRACE))
}

do_stop() {
    log "STOP: usb offline/disconnect, launching m4-stop.sh"
    sh "$STOP_SCRIPT" >> "$LOGFILE" 2>&1
    last_stop=$(date +%s 2>/dev/null || echo 0)
    starting_until=0
}

# --- main loop ---
last_stop=0
starting_until=0
offline_count=0
saw_usb_online=0

log "watcher started (pid $$)"

while true; do
    rotate_log

    if [ ! -f "$ENABLE_FLAG" ]; then
        sleep "$POLL"
        continue
    fi

    now=$(date +%s 2>/dev/null || echo 0)
    loaded=0
    gadget_loaded && loaded=1

    if [ "$loaded" -eq 1 ]; then
        # Skip disconnect checks during initial role-switch enumeration grace window.
        if [ "$now" -lt "$starting_until" ]; then
            offline_count=0
            sleep "$POLL"
            continue
        fi

        if usb_online; then
            saw_usb_online=1
            offline_count=0
        elif [ "$saw_usb_online" -eq 1 ]; then
            offline_count=$((offline_count + 1))
        else
            # Started manually before plugging in USB; keep waiting instead of stopping after 4s.
            offline_count=0
        fi

        if [ "$saw_usb_online" -eq 1 ] && [ "$offline_count" -ge "$OFFLINE_CONFIRM" ]; then
            do_stop
            offline_count=0
            saw_usb_online=0
        elif [ "$saw_usb_online" -eq 1 ] && ! usb_online && daemon_disconnect; then
            do_stop
            offline_count=0
            saw_usb_online=0
        fi
    else
        offline_count=0
        saw_usb_online=0
        since_stop=$((now - last_stop))
        if bt_connected && usb_online && [ "$since_stop" -ge "$COOLDOWN" ]; then
            do_start
        fi
    fi

    sleep "$POLL"
done
