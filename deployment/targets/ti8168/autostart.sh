#!/bin/sh
# Root-cron wrapper: one quiet start attempt per boot, then a bounded number of
# restarts for services that have crashed.
set -eu
umask 077
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

BASE=/var/lib/cbox/aula-ti8168-sip-endpoint
CURRENT=$BASE/current
STARTER=$BASE/live-start.sh
MEDIA_GATE_RECORD=$BASE/media-ready-gate
VENDOR_MEDIA_WAIT=/usr/share/media/wait_media_ready
SENTINEL=/run/aula-ti8168-sip-endpoint-autostart.ok
STARTUP_LOG=/run/aula-ti8168-sip-endpoint-autostart.log
ATTEMPT=/run/aula-ti8168-sip-endpoint-autostart.attempt
RESTARTS=/run/aula-ti8168-sip-endpoint-autostart.restarts
PID_DIR=/var/run/aula-ti8168-sip-endpoint
AUTOSTART_ENABLED=$BASE/autostart-enabled
JOURNAL=$BASE/live-owned-files
LOCK=/var/run/aula-ti8168-sip-endpoint-operation.lock

root_owned_not_writable() {
    [ -e "$1" ] && [ ! -L "$1" ] || return 1
    [ "$(ls -nd "$1" | awk 'NR == 1 { print $3 }')" = 0 ] || return 1
    find "$1" -prune \( -perm -020 -o -perm -002 \) | grep -q . && return 1
    return 0
}
safe_executable() { [ -f "$1" ] && [ -x "$1" ] && root_owned_not_writable "$1"; }
validate_current() {
    [ -L "$CURRENT" ] || return 1
    target=$(readlink "$CURRENT") || return 1
    case $target in releases/*) version=${target#releases/} ;; *) return 1 ;; esac
    case $version in ''|.|..|*[!A-Za-z0-9._-]*) return 1 ;; esac
    [ -d "$BASE/releases/$version" ] && [ ! -L "$BASE/releases/$version" ]
}
validated_preflight() {
    [ -f "$MEDIA_GATE_RECORD" ] && [ ! -L "$MEDIA_GATE_RECORD" ] && root_owned_not_writable "$MEDIA_GATE_RECORD" || return 1
    [ "$(cat "$MEDIA_GATE_RECORD")" = "$VENDOR_MEDIA_WAIT" ] || return 1
    safe_executable "$VENDOR_MEDIA_WAIT"
}
operation_is_active() {
    [ -d "$LOCK" ] || return 1
    if [ ! -e "$LOCK/pid" ]; then
        [ -z "$(find "$LOCK" -prune -mmin +1 2>/dev/null)" ]
        return
    fi
    owner=$(cat "$LOCK/pid") || return 0
    case $owner in ''|*[!0-9]*) return 1 ;; esac
    kill -0 "$owner" 2>/dev/null
}
service_users_resolve() { id aula-web >/dev/null 2>&1 && id aula-gateway >/dev/null 2>&1 && id aula-sip >/dev/null 2>&1; }
record_healthy_sentinel() {
    sentinel_parent=$(dirname "$SENTINEL")
    [ -d "$sentinel_parent" ] && root_owned_not_writable "$sentinel_parent" || return 1
    (set -C; : > "$SENTINEL") 2>/dev/null || return 1
    chown 0:0 "$SENTINEL" && chmod 0600 "$SENTINEL" || {
        rm -f "$SENTINEL"
        return 1
    }
}
prepare_startup_log() {
    [ -d /run ] && root_owned_not_writable /run || return 1
    if [ -e "$STARTUP_LOG" ] || [ -L "$STARTUP_LOG" ]; then
        [ -f "$STARTUP_LOG" ] && root_owned_not_writable "$STARTUP_LOG" || return 1
    fi
    : > "$STARTUP_LOG" || return 1
    chmod 0600 "$STARTUP_LOG"
}
# A stop removes the PID files, so one without a process is left by a crash.
crashed_services() {
    for service in device sip gateway web; do
        pid=$PID_DIR/$service.pid
        [ -f "$pid" ] && [ ! -L "$pid" ] || continue
        value=$(cat "$pid") || continue
        case $value in ''|*[!0-9]*) continue ;; esac
        kill -0 "$value" 2>/dev/null || printf ' %s' "$service"
    done
}
log_restart() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$STARTUP_LOG"; }
# At most three times in ten minutes, then not again until an operator starts the
# services or the board boots. Uptime does not jump when the clock is set.
restart_crashed_services() {
    [ -d /run ] && root_owned_not_writable /run || return 0
    for state in "$RESTARTS" "$STARTUP_LOG"; do
        [ ! -e "$state" ] && [ ! -L "$state" ] || { [ -f "$state" ] && root_owned_not_writable "$state"; } || return 0
        : >> "$state" && chmod 0600 "$state" || return 0
    done
    ! grep -qx stopped "$RESTARTS" || return 0
    [ "$(wc -c < "$STARTUP_LOG")" -le 65536 ] || : > "$STARTUP_LOG"
    uptime=$(sed 's/[^0-9].*//;q' /proc/uptime) || return 0
    case $uptime in ''|*[!0-9]*) return 0 ;; esac
    recent=$(awk -v now="$uptime" '$1 + 600 > now' "$RESTARTS")
    if [ "$(printf '%s\n' "$recent" | grep -c .)" -ge 3 ]; then
        printf 'stopped\n' > "$RESTARTS"
        log_restart "no further restart after three in ten minutes, ended again:$1. Look at the service.log, then run live-start.sh stop and live-start.sh start."
        return 0
    fi
    printf '%s\n' "$recent" "$uptime" | grep . > "$RESTARTS"
    log_restart "restarting:$1"
    "$STARTER" restart-crashed >> "$STARTUP_LOG" 2>&1 || log_restart 'the restart failed'
}

[ "$(id -u)" = 0 ] || exit 0
[ -f "$AUTOSTART_ENABLED" ] && [ ! -L "$AUTOSTART_ENABLED" ] && root_owned_not_writable "$AUTOSTART_ENABLED" && [ "$(cat "$AUTOSTART_ENABLED")" = enabled-v1 ] || exit 0
[ -f "$JOURNAL" ] && [ ! -L "$JOURNAL" ] && root_owned_not_writable "$JOURNAL" && grep -Fxc "file:$AUTOSTART_ENABLED" "$JOURNAL" | grep -qx 1 || exit 0
crashed=$(crashed_services)
if [ -n "$crashed" ]; then
    if validate_current && safe_executable "$STARTER" && validated_preflight && ! operation_is_active; then
        restart_crashed_services "$crashed"
    fi
    exit 0
fi
[ ! -e "$SENTINEL" ] && [ ! -L "$SENTINEL" ] || exit 0
[ ! -e "$ATTEMPT" ] && [ ! -L "$ATTEMPT" ] || exit 0
validate_current && safe_executable "$STARTER" && validated_preflight || exit 0
[ ! -e "$SENTINEL" ] && [ ! -L "$SENTINEL" ] || exit 0
validate_current && safe_executable "$STARTER" && validated_preflight || exit 0
# Both pass by themselves shortly after boot. The next minute tries again, so
# they must not use up the one attempt below.
if operation_is_active || ! service_users_resolve; then exit 0; fi
if "$STARTER" health >/dev/null 2>&1; then
    record_healthy_sentinel || exit 0
    exit 0
fi
# One attempt per boot: /run is tmpfs, so the marker disappears on reboot.
(set -C; : > "$ATTEMPT") 2>/dev/null || exit 0
prepare_startup_log || exit 0
"$STARTER" start >"$STARTUP_LOG" 2>&1 || exit 0
"$STARTER" health >/dev/null 2>&1 || exit 0
record_healthy_sentinel || exit 0
