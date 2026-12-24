#!/bin/sh
# Remove only files and bind mounts recorded by the live profile journal.
set -eu
umask 077
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH

BASE=/var/lib/cbox/aula-ti8168-sip-endpoint
RELEASES=$BASE/releases
IDENTITY=$BASE/live-identities
JOURNAL=$BASE/live-owned-files
CURRENT=$BASE/current
ROOT_CRON=/var/lib/cbox/crontabs/root
CRON_COMMENT='# aula-ti8168-sip-endpoint live autostart'
CRON_MARKER_PREFIX='# aula-ti8168-sip-endpoint live autostart'
CRON_JOB="* * * * * $BASE/live-autostart.sh >/dev/null 2>&1"
MEDIA_GATE_RECORD=$BASE/media-ready-gate
AUTOSTART_ENABLED=$BASE/autostart-enabled
PRIVATE_LAB_TX=$BASE/private-lab-transaction; BOOTSTRAP_TX=$BASE/bootstrap-transaction
LOCK=/var/run/aula-ti8168-sip-endpoint-operation.lock
CRON_TX=$BASE/cron-transaction
AUTOSTART_TX=$BASE/autostart-transaction
PURGE_TX=$BASE/purge-transaction
REMOVE_TX=$BASE/remove-transaction
ROLLBACK_TX=$BASE/rollback-transaction
STARTER=$BASE/live-start.sh
INTERNAL_LOCK=aula-ti8168-sip-endpoint-live-internal-v1; SIP_CA=$BASE/tls/sip-ca.crt; SIP_CA_UID=$(id -u aula-sip 2>/dev/null || true); SIP_CA_GID=0
DEVICE_UID=0

die() { printf '%s\n' "live-remove: $*" >&2; exit 1; }
durability_barrier() { sync || die 'filesystem durability barrier failed'; }
clear_transaction() { rm -f "$1"; durability_barrier; }
write_transaction() {
    transaction=$1
    temporary=$(mktemp "$2") || die "cannot create $4 transaction temporary"
    printf '%s\n' "$3" > "$temporary"; chown 0:0 "$temporary"; chmod 0600 "$temporary"
    mv "$temporary" "$transaction" || die "cannot atomically record $4 transaction"
    durability_barrier
}
write_purge_tx() { write_transaction "$PURGE_TX" "$BASE/.purge-transaction.XXXXXX" "purge-v1:$1" purge; }
read_purge_tx() {
    require_regular "$PURGE_TX"; purge_phase=$(cat "$PURGE_TX")
    case $purge_phase in purge-v1:prepared|purge-v1:profile-removed|purge-v1:state-purged) ;; *) die 'purge transaction is unsafe' ;; esac
}
write_remove_tx() { write_transaction "$REMOVE_TX" "$BASE/.remove-transaction.XXXXXX" "remove-v1:$1" removal; }
require_version() { case $1 in ''|.|..|*[!A-Za-z0-9._-]*) die 'release version is unsafe' ;; esac; }
read_remove_tx() {
    require_regular "$REMOVE_TX"; root_owned_not_writable "$REMOVE_TX" || die 'removal transaction is unsafe'
    unfinished_removal=$(cat "$REMOVE_TX")
    case $unfinished_removal in
        remove-v1:apply) ;;
        remove-v1:release:*) require_version "${unfinished_removal#remove-v1:release:}" ;;
        *) die 'removal transaction is unsafe' ;;
    esac
}
mounted_from() {
    [ -e "$1" ] && [ -e "$2" ] && [ "$1" -ef "$2" ] || return 1
    awk -v target="$2" '$5 == target { count++ } END { exit count != 1 }' /proc/self/mountinfo
}
mount_root_for_target() { awk -v target="$1" '$5 == target {count++; root=$4} END {if (count == 1) print root; else print "invalid"}' /proc/self/mountinfo; }
ROOT_SSH_PROVISION=/var/lib/cbox/root-ssh-provision
ROOT_SSH_BACKUP=$BASE/root-ssh-passwd.before
ROOT_PASSWD_SOURCE='' ROOT_SSH_APPLY='' ROOT_PASSWD_MOUNT=''
validate_root_ssh_overlay() {
    ROOT_PASSWD_MOUNT=$(mount_root_for_target /etc/passwd)
    case $ROOT_PASSWD_MOUNT in /root-ssh-provision/account-overlays/*/passwd) ;; *) die 'expected managed root-SSH passwd bind mount is absent' ;; esac
    root_user=${ROOT_PASSWD_MOUNT#/root-ssh-provision/account-overlays/}; root_user=${root_user%/passwd}
    case $root_user in ''|*[!a-z0-9_-]*) die 'managed root-SSH account marker is unsafe' ;; esac
    ROOT_PASSWD_SOURCE=$ROOT_SSH_PROVISION/account-overlays/$root_user/passwd
    shadow_source=$ROOT_SSH_PROVISION/account-overlays/$root_user/shadow
    ROOT_SSH_APPLY=$ROOT_SSH_PROVISION/account-overlays/$root_user/apply.sh
    marker=$ROOT_SSH_PROVISION/account-overlays/$root_user/.ls200-root-shell-managed
    cron=/var/lib/cbox/crontabs/root
    [ -f "$ROOT_PASSWD_SOURCE" ] && [ ! -L "$ROOT_PASSWD_SOURCE" ] && [ -f "$shadow_source" ] && [ ! -L "$shadow_source" ] && [ -x "$ROOT_SSH_APPLY" ] && [ ! -L "$ROOT_SSH_APPLY" ] && [ -f "$marker" ] && [ ! -L "$marker" ] && [ -f "$cron" ] && [ ! -L "$cron" ] || die 'managed root-SSH overlay files are unsafe'
    [ "$(wc -l < "$marker" | tr -d ' ')" = 2 ] && [ "$(grep -Fxc 'managed-by=open-ls200-root-shell.sh' "$marker")" -eq 1 ] && [ "$(grep -Fxc "account=$root_user" "$marker")" -eq 1 ] || die 'managed root-SSH overlay marker does not match mount'
    comment="# ls200-root-ssh-$root_user managed cron-bind"; job="* * * * * $ROOT_SSH_APPLY >/dev/null 2>&1"
    [ "$(grep -Fxc "$comment" "$cron")" -eq 1 ] && [ "$(grep -Fxc "$job" "$cron")" -eq 1 ] || die 'managed root-SSH cron apply contract does not match mount'
    grep -Fx "passwd_source='$ROOT_PASSWD_SOURCE'" "$ROOT_SSH_APPLY" >/dev/null && grep -Fx "shadow_source='$shadow_source'" "$ROOT_SSH_APPLY" >/dev/null && grep -F "/etc/passwd '$ROOT_PASSWD_MOUNT'" "$ROOT_SSH_APPLY" >/dev/null || die 'managed root-SSH apply contract does not match mount'
    cmp -s "$ROOT_PASSWD_SOURCE" /etc/passwd || die 'managed root-SSH passwd source does not match its active bind view'
}

purge=0 purge_device=0 one_release=''
case ${1:-}:${2:-} in
    --apply:) ;;
    --release:?*) one_release=$2; require_version "$one_release" ;;
    --purge-owned-state:) purge=1 ;;
    --purge-owned-state:--purge-device-state) purge=1 purge_device=1 ;;
    *) printf '%s\n' "usage: $0 {--apply|--release VERSION|--purge-owned-state [--purge-device-state]}" >&2; exit 64 ;;
esac
[ "$(id -u)" = 0 ] || die 'must run as root on the target'
if [ -f "$JOURNAL" ] && [ ! -L "$JOURNAL" ]; then
    journal_present=1
elif [ "$purge" = 1 ] && [ -f "$PURGE_TX" ] && [ ! -L "$PURGE_TX" ]; then
    # The final durable phase can remove the journal before it unlinks itself.
    # It is handled after taking the shared lock below.
    journal_present=0
else
    die 'ownership journal is absent or unsafe'
fi

root_owned_not_writable() {
    [ -e "$1" ] && [ ! -L "$1" ] || return 1
    [ "$(ls -nd "$1" | awk 'NR == 1 { print $3 }')" = 0 ] || return 1
    find "$1" -prune \( -perm -020 -o -perm -002 \) | grep -q . && return 1
    return 0
}
require_secure_path_chain() { path=$1; while [ "$path" != / ]; do root_owned_not_writable "$path" || die "unsafe root-owned path chain: $path"; path=$(dirname "$path"); done; }
acquire_lock() {
    if mkdir "$LOCK" 2>/dev/null; then printf '%s\n' "$$" > "$LOCK/pid"; return; fi
    [ -d "$LOCK" ] && [ ! -L "$LOCK" ] || die 'live operation lock is unsafe'
    # A crash between mkdir and the pid write leaves an empty lock; reclaim it once it is stale.
    if [ ! -e "$LOCK/pid" ] && [ ! -L "$LOCK/pid" ] && [ -n "$(find "$LOCK" -prune -mmin +1 2>/dev/null)" ]; then
        rm -f "$LOCK"/stale.*
        (set -C; printf '%s\n' "$$" > "$LOCK/pid") 2>/dev/null || die 'another live operation is active'
        return
    fi
    [ -f "$LOCK/pid" ] && [ ! -L "$LOCK/pid" ] || die 'another live operation is active'
    pid=$(cat "$LOCK/pid") || die 'another live operation is active'
    case $pid in ''|*[!0-9]*) die 'live operation lock is unsafe' ;; esac
    kill -0 "$pid" 2>/dev/null && die 'another live operation is active'
    # The owner is dead. Only one of several contenders can rename its record;
    # one that got the record of a new owner instead puts it back.
    mv "$LOCK/pid" "$LOCK/stale.$$" 2>/dev/null || die 'another live operation is active'
    if [ "$(cat "$LOCK/stale.$$")" != "$pid" ]; then
        mv "$LOCK/stale.$$" "$LOCK/pid"
        die 'another live operation is active'
    fi
    printf '%s\n' "$$" > "$LOCK/pid"
    rm -f "$LOCK/stale.$$"
}
release_lock() { rm -f "$LOCK/pid"; rmdir "$LOCK" 2>/dev/null || true; }
require_regular() { [ -f "$1" ] && [ ! -L "$1" ] || die "recorded file is absent or unsafe: $1"; }
require_rollback_release() {
    rollback_version=$1
    case $rollback_version in ''|.|..|*[!A-Za-z0-9._-]*) die 'rollback transaction release is unsafe' ;; esac
    rollback_release=$RELEASES/$rollback_version
    [ -d "$rollback_release" ] && [ ! -L "$rollback_release" ] || die 'rollback transaction release is absent or unsafe'
    verify_installed_release "$rollback_version"
}
rollback_selector_version() {
    [ -L "$CURRENT" ] || die 'active selector is absent during rollback recovery'
    rollback_selector=$(readlink "$CURRENT") || die 'cannot read active selector during rollback recovery'
    case $rollback_selector in releases/*) rollback_selector=${rollback_selector#releases/} ;; *) die 'active selector is unsafe during rollback recovery' ;; esac
    case $rollback_selector in ''|.|..|*[!A-Za-z0-9._-]*) die 'active selector is unsafe during rollback recovery' ;; esac
    printf '%s\n' "$rollback_selector"
}
read_rollback_transaction() {
    require_regular "$ROLLBACK_TX"; root_owned_not_writable "$ROLLBACK_TX" || die 'rollback transaction is unsafe'
    rollback_values=$(read_rollback_values) || die 'rollback transaction is unsafe'
    set -- $rollback_values; [ "$#" -eq 3 ] || die 'rollback transaction is unsafe'
    rollback_old=$1 rollback_new=$2 rollback_phase=$3
    [ "$rollback_old" != "$rollback_new" ] || die 'rollback transaction selectors are unsafe'
    require_rollback_release "$rollback_old"; require_rollback_release "$rollback_new"
}
restore_rollback_selector_and_service() {
    current_rollback_version=$(rollback_selector_version)
    require_rollback_release "$current_rollback_version"
    if [ "$current_rollback_version" != "$rollback_old" ]; then
        "$CURRENT/etc/init.d/S99aula" stop >/dev/null 2>&1 || true
        replacement=$BASE/.rollback-remove-recover-$rollback_old-$$
        ln -s "releases/$rollback_old" "$replacement" || die 'cannot prepare rollback recovery selector'
        "$RELEASES/$rollback_old/bin/aula-atomic-replace" "$replacement" "$CURRENT" || die 'cannot restore rollback recovery selector'
        durability_barrier
    fi
    "$STARTER" start --internal-lock "$INTERNAL_LOCK" || die 'cannot restore service during rollback recovery'
    "$STARTER" health --internal-lock "$INTERNAL_LOCK" || die 'cannot verify service during rollback recovery'
}
reconcile_rollback_transaction() {
    [ -e "$ROLLBACK_TX" ] || [ -L "$ROLLBACK_TX" ] || return 0
    read_rollback_transaction
    current_rollback_version=$(rollback_selector_version)
    require_rollback_release "$current_rollback_version"
    case $rollback_phase:$current_rollback_version in
        prepared:"$rollback_old") clear_transaction "$ROLLBACK_TX" ;;
        prepared:*) die 'prepared rollback transaction changed the active selector' ;;
        applied:"$rollback_old"|applied:"$rollback_new")
            restore_rollback_selector_and_service
            clear_transaction "$ROLLBACK_TX"
            ;;
        applied:*) die 'applied rollback transaction has an unexpected active selector' ;;
        healthy:"$rollback_new") clear_transaction "$ROLLBACK_TX" ;;
        healthy:*) die 'healthy rollback transaction has an unexpected active selector' ;;
        *) die 'rollback transaction is unsafe' ;;
    esac
}
sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk 'NR == 1 { print $1 }'
    elif command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | awk 'NR == 1 { print $1 }'
    else die 'sha256sum or shasum is required'; fi
}
require_integrity_evidence() {
    target=$1
    [ "$(grep -Fxc "file:$target" "$JOURNAL")" -eq 1 ] ||
        die "managed immutable file is not uniquely journaled: $target"
    evidence=$(awk -v prefix="sha256:$target:" 'index($0, prefix) == 1 { count++; line=$0 } END { if (count != 1) exit 1; print line }' "$JOURNAL") ||
        die "managed immutable file lacks unique SHA-256 evidence: $target"
    digest=${evidence#sha256:$target:}
    case $digest in *[!0-9a-f]*|'') die "managed immutable SHA-256 evidence is unsafe: $target" ;; esac
    [ "${#digest}" -eq 64 ] || die "managed immutable SHA-256 evidence has an unsafe length: $target"
    require_regular "$target"
    actual=$(sha256_file "$target") || die "cannot hash managed immutable file: $target"
    [ "$actual" = "$digest" ] || die "managed immutable file changed outside the campaign: $target"
}
# SIP_CA_UID is resolved before the passwd restore. A purge rerun after the restore
# compares against aula-sipd.conf, which install.sh chowned to aula-sip and which a
# purge deletes only after the TLS files.
sip_ca_ownership_ok() {
    expected=$SIP_CA_UID
    [ -n "$expected" ] || expected=$(ls -nd "$BASE/aula-sipd.conf" 2>/dev/null | awk 'NR == 1 { print $3 }')
    case $expected in ''|0|*[!0-9]*) return 1 ;; esac
    [ "$(ls -nd "$1" | awk 'NR == 1 { print $3 ":" $4 }')" = "$expected:$SIP_CA_GID" ]
}
validate_runtime_leaf() {
    relative=${1#"$BASE"/}
    [ -f "$1" ] && [ ! -L "$1" ] || die "campaign runtime state is unsafe: $relative"
    [ "$relative" != tls/sip-ca.crt ] || { sip_ca_ownership_ok "$1" || die 'SIP CA ownership is unsafe'; find "$1" -prune -perm 0600 | grep -Fx "$1" >/dev/null || die 'SIP CA mode is unsafe'; }
    case $relative in
        gateway/service.log.1|nginx/service.log.1|sip/service.log.1|gateway/.account.json.pending) ;; # cut off or from older releases
        gateway/.account.json.tmp.*)
            suffix=${relative#gateway/.account.json.tmp.}
            case $suffix in *[!0-9a-f]*) die "unexpected object blocks owned-state purge: $relative" ;; esac
            [ "${#suffix}" -eq 16 ] || die "unexpected object blocks owned-state purge: $relative"
            ;;
        sip/.aula-settings-*)
            suffix=${relative#sip/.aula-settings-}
            case ${suffix%%-*}:${suffix#*-} in :*|*:|*[!0-9:]*) die "unexpected object blocks owned-state purge: $relative" ;; esac
            case $suffix in *:*) die "unexpected object blocks owned-state purge: $relative" ;; esac
            [ "$suffix" = "${suffix%%-*}-${suffix#*-}" ] || die "unexpected object blocks owned-state purge: $relative"
            ;;
        gateway/account.json|gateway/service.log|nginx/service.log|nginx/nginx-error.log|nginx/nginx-access.log|nginx/nginx.pid|sip/settings.json|sip/service.log|tls/server.crt|tls/server.key|tls/sip-ca.crt|aula-sipd.conf|aula-sipd.conf.before|gateway.conf|bootstrap-token) ;;
        *) die "unexpected object blocks owned-state purge: $relative" ;;
    esac
}
validate_runtime_directory() {
    relative=${1#"$BASE"/}
    [ -d "$1" ] && [ ! -L "$1" ] || die "campaign runtime directory is unsafe: $relative"
    case $relative in
        nginx/client_body_temp|nginx/fastcgi_temp) ;;
        *) die "unexpected directory blocks owned-state purge: $relative" ;;
    esac
    find "$1" -mindepth 1 -print | grep -q . &&
        die "campaign runtime directory is not empty: $relative"
    return 0
}
validate_service_directory() {
    directory=$1
    [ -e "$directory" ] || [ -L "$directory" ] || return 0
    [ -d "$directory" ] && [ ! -L "$directory" ] || die "campaign directory is unsafe: $directory"
    while IFS= read -r object; do
        [ -z "$object" ] || if [ -f "$object" ] && [ ! -L "$object" ]; then
            validate_runtime_leaf "$object"
        elif [ -d "$object" ] && [ ! -L "$object" ]; then
            validate_runtime_directory "$object"
        else
            die "campaign directory contains a special object: $object"
        fi
    done <<EOF
$(find "$directory" -mindepth 1 -maxdepth 1 -print)
EOF
}
# install.sh creates $BASE/device as root:root 0700; the device companion adds
# only these names.  Anything else blocks the purge before it deletes anything.
validate_device_state() {
    device=$BASE/device
    [ -e "$device" ] || [ -L "$device" ] || return 0
    [ "$purge_device" = 1 ] || die "campaign device state exists: $device; rerun with --purge-device-state to remove it"
    [ -d "$device" ] && [ ! -L "$device" ] || die "campaign device directory is unsafe: $device"
    [ "$(ls -nd "$device" | awk 'NR == 1 { print $3 }')" = "$DEVICE_UID" ] && find "$device" -prune -perm 0700 | grep -q . ||
        die "campaign device directory ownership or mode is unsafe: $device"
    while IFS= read -r object; do
        [ -z "$object" ] || {
            case ${object##*/} in
                jobs.json|jobs.pending|jobs.lock|listener.lock|oem-credentials.json|oem-credentials.pending|service.log|service.log.1) ;;
                *) die "unexpected object blocks device-state purge: $object" ;;
            esac
            [ -f "$object" ] && [ ! -L "$object" ] || die "campaign device state is unsafe: $object"
        }
    done <<EOF
$(find "$device" -mindepth 1 -maxdepth 1 -print)
EOF
}
remove_device_state() {
    validate_device_state
    [ -d "$BASE/device" ] || return 0
    for leaf in jobs.json jobs.pending jobs.lock listener.lock oem-credentials.json oem-credentials.pending service.log service.log.1; do
        rm -f "$BASE/device/$leaf"
    done
    rmdir "$BASE/device" || die 'campaign device directory did not become empty'
}
# An object that nothing records would stop the purge at its last steps, when the
# operator's accounts, settings and TLS files are already gone.
validate_owned_directories() {
    while IFS= read -r object; do
        [ -n "$object" ] || continue
        case $object in
            "$RELEASES"/*) [ "$(journal_count "release:${object##*/}")" = 1 ] || die "unexpected object blocks owned-state purge: ${object#"$BASE"/}" ;;
            "$IDENTITY/group"|"$IDENTITY/group.before") ;;
            "$CURRENT") [ "$(journal_count "link:$CURRENT")" = 1 ] || die 'unexpected object blocks owned-state purge: current' ;;
            "$RELEASES"|"$IDENTITY"|"$JOURNAL"|"$PURGE_TX"|"$ROOT_SSH_BACKUP"|"$MEDIA_GATE_RECORD"|"$AUTOSTART_ENABLED") ;;
            "$BASE/gateway"|"$BASE/nginx"|"$BASE/sip"|"$BASE/tls"|"$BASE/device") ;;
            "$BASE/aula-sipd.conf"|"$BASE/aula-sipd.conf.before"|"$BASE/gateway.conf"|"$BASE/bootstrap-token") ;;
            "$BASE/live-start.sh"|"$BASE/live-autostart.sh"|"$BASE/live-rollback.sh"|"$BASE/live-remove.sh"|"$BASE/live-transaction-records.sh"|"$BASE/live-verify-payload.sh") ;;
            *) die "unexpected object blocks owned-state purge: ${object#"$BASE"/}" ;;
        esac
    done <<EOF
$(for directory in "$BASE" "$RELEASES" "$IDENTITY"; do [ ! -d "$directory" ] || find "$directory" -mindepth 1 -maxdepth 1 -print; done)
EOF
}
validate_runtime_state() {
    validate_owned_directories
    validate_device_state
    for directory in "$BASE/gateway" "$BASE/nginx" "$BASE/sip" "$BASE/tls"; do validate_service_directory "$directory"; done
    for leaf in "$BASE/aula-sipd.conf" "$BASE/aula-sipd.conf.before" "$BASE/gateway.conf" "$BASE/bootstrap-token"; do [ ! -e "$leaf" ] && [ ! -L "$leaf" ] || validate_runtime_leaf "$leaf"; done
}
purge_runtime_state() {
    validate_runtime_state
    for directory in "$BASE/gateway" "$BASE/nginx" "$BASE/sip" "$BASE/tls"; do
        [ ! -d "$directory" ] || find "$directory" -mindepth 1 -maxdepth 1 -type f -exec rm -f {} \;
    done
    for directory in "$BASE/nginx/client_body_temp" "$BASE/nginx/fastcgi_temp"; do
        [ ! -d "$directory" ] || rmdir "$directory" || die "owned nginx runtime directory did not become empty: $directory"
    done
    rm -f "$BASE/aula-sipd.conf" "$BASE/aula-sipd.conf.before" "$BASE/gateway.conf" "$BASE/bootstrap-token"
    rm -f "$IDENTITY/group" "$IDENTITY/group.before" "$ROOT_SSH_BACKUP"
    for directory in "$BASE/gateway" "$BASE/nginx" "$BASE/sip" "$BASE/tls" "$IDENTITY" "$RELEASES"; do
        [ ! -d "$directory" ] || rmdir "$directory" || die "owned directory did not become empty: $directory"
    done
    durability_barrier
}
validate_purge_integrity_evidence() {
    require_integrity_evidence "$BASE/aula-sipd.conf"
    tls_present=0
    for target in "$BASE/tls/server.crt" "$BASE/tls/server.key"; do
        [ ! -e "$target" ] && [ ! -L "$target" ] || tls_present=1
    done
    if [ "$tls_present" -eq 1 ]; then
        require_integrity_evidence "$BASE/tls/server.crt"
        require_integrity_evidence "$BASE/tls/server.key"
    else
        for target in "$BASE/tls/server.crt" "$BASE/tls/server.key"; do
            grep -F "file:$target" "$JOURNAL" >/dev/null 2>&1 && die "absent TLS file remains journaled: $target"
            grep -F "sha256:$target:" "$JOURNAL" >/dev/null 2>&1 && die "absent TLS file retains SHA-256 evidence: $target"
        done
    fi
    if [ -e "$SIP_CA" ] || [ -L "$SIP_CA" ]; then require_integrity_evidence "$SIP_CA"; else grep -F "file:$SIP_CA" "$JOURNAL" >/dev/null 2>&1 && die "absent SIP CA remains journaled: $SIP_CA"; grep -F "sha256:$SIP_CA:" "$JOURNAL" >/dev/null 2>&1 && die "absent SIP CA retains SHA-256 evidence: $SIP_CA"; fi
    validate_runtime_state
    return 0
}
require_root_crontab() {
    [ -f "$ROOT_CRON" ] && [ ! -L "$ROOT_CRON" ] && root_owned_not_writable "$ROOT_CRON" ||
        die 'root crontab is absent or unsafe'
    [ -d /var/lib/cbox/crontabs ] && root_owned_not_writable /var/lib/cbox/crontabs ||
        die 'root crontab directory is unsafe'
    [ ! -s "$ROOT_CRON" ] || [ "$(tail -c 1 "$ROOT_CRON" | od -An -tu1 | tr -d ' ')" = 10 ] ||
        die 'root crontab is not safely line-terminated'
}
validate_owned_cron() {
    require_root_crontab
    [ "$(cron_state)" = present ] || die 'owned aula-ti8168-sip-endpoint cron lines are absent or ambiguous'
}
cron_state() {
    markers=$(grep -F "$CRON_MARKER_PREFIX" "$ROOT_CRON" | wc -l | tr -d ' '); comments=$(grep -Fxc "$CRON_COMMENT" "$ROOT_CRON" || true); jobs=$(grep -Fxc "$CRON_JOB" "$ROOT_CRON" || true)
    case $markers:$comments:$jobs in 0:0:0) printf '%s\n' absent ;; 1:1:1) printf '%s\n' present ;; *) die 'root crontab contains an ambiguous or conflicting aula-ti8168-sip-endpoint marker' ;; esac
}
write_cron_tx() { write_transaction "$CRON_TX" "$BASE/.cron-transaction.XXXXXX" "$1" cron; }
remove_cron_journal_entries() {
    temporary=$(mktemp "$BASE/.live-owned-files.XXXXXX") || die 'cannot create journal temporary'
    while IFS= read -r entry; do
        [ "$entry" = "cron-comment:$CRON_COMMENT" ] || [ "$entry" = "cron-job:$CRON_JOB" ] || printf '%s\n' "$entry" >> "$temporary"
    done < "$JOURNAL"
    chown 0:0 "$temporary"; chmod 0600 "$temporary"
    mv "$temporary" "$JOURNAL" || die 'cannot atomically reconcile cron ownership journal'
    durability_barrier
}
record() {
    if ! grep -Fx "$1" "$JOURNAL" >/dev/null 2>&1; then printf '%s\n' "$1" >> "$JOURNAL"; durability_barrier; fi
}
recover_cron_transaction() {
    [ -e "$CRON_TX" ] || [ -L "$CRON_TX" ] || return 0
    require_regular "$CRON_TX"; root_owned_not_writable "$CRON_TX" || die 'cron transaction is unsafe'; phase=$(cat "$CRON_TX")
    case $phase in cron-v1:prepared|cron-v1:applied|cron-v1:remove-prepared|cron-v1:remove-applied) ;; *) die 'cron transaction is unsafe' ;; esac
    case $phase:$(cron_state) in
        cron-v1:prepared:absent|cron-v1:remove-prepared:present) clear_transaction "$CRON_TX" ;;
        cron-v1:prepared:present|cron-v1:applied:present)
            record "cron-comment:$CRON_COMMENT"; record "cron-job:$CRON_JOB"; clear_transaction "$CRON_TX"
            ;;
        cron-v1:remove-prepared:absent|cron-v1:remove-applied:absent)
            remove_cron_journal_entries; clear_transaction "$CRON_TX"
            ;;
        cron-v1:applied:absent) die 'cron transaction lost its applied rows' ;;
        cron-v1:remove-applied:present) die 'cron removal transaction retained owned rows' ;;
    esac
}
require_autostart_marker() {
    require_regular "$AUTOSTART_ENABLED"; root_owned_not_writable "$AUTOSTART_ENABLED" || die 'autostart marker is unsafe'
    [ "$(cat "$AUTOSTART_ENABLED")" = enabled-v1 ] || die 'autostart marker is unsafe'
}
reconcile_autostart_transaction() {
    if [ -e "$AUTOSTART_TX" ] || [ -L "$AUTOSTART_TX" ]; then
        require_regular "$AUTOSTART_TX"; root_owned_not_writable "$AUTOSTART_TX" || die 'autostart transaction is unsafe'; phase=$(cat "$AUTOSTART_TX")
        reconcile_pending_autostart require_autostart_marker
        return
    fi
    if [ -e "$AUTOSTART_ENABLED" ] || [ -L "$AUTOSTART_ENABLED" ]; then
        require_autostart_marker
        grep -Fxc "file:$AUTOSTART_ENABLED" "$JOURNAL" | grep -qx 1 || die 'unjournaled autostart marker is rejected'
    fi
}
remove_owned_cron() {
    cron_remove_original=$(mktemp /var/lib/cbox/crontabs/.root.aula-ti8168-sip-endpoint-remove-original.XXXXXX) || die 'cannot snapshot root crontab'
    cron_remove_temporary=$(mktemp /var/lib/cbox/crontabs/.root.aula-ti8168-sip-endpoint-remove.XXXXXX) || { rm -f "$cron_remove_original"; die 'cannot create root crontab temporary'; }
    cp -p "$ROOT_CRON" "$cron_remove_original" || { rm -f "$cron_remove_original" "$cron_remove_temporary"; die 'cannot snapshot root crontab'; }
    while IFS= read -r line; do
        [ "$line" = "$CRON_COMMENT" ] || [ "$line" = "$CRON_JOB" ] || printf '%s\n' "$line" >> "$cron_remove_temporary"
    done < "$cron_remove_original"
    chown 0:0 "$cron_remove_temporary"; chmod 0600 "$cron_remove_temporary"
    write_cron_tx cron-v1:remove-prepared
    cmp -s "$cron_remove_original" "$ROOT_CRON" || { rm -f "$cron_remove_original" "$cron_remove_temporary"; die 'root crontab changed concurrently'; }
    mv "$cron_remove_temporary" "$ROOT_CRON" || die 'cannot atomically remove aula-ti8168-sip-endpoint cron lines'
    rm -f "$cron_remove_original"
    durability_barrier
    write_cron_tx cron-v1:remove-applied
    remove_cron_journal_entries
    clear_transaction "$CRON_TX"
}
validate_current() {
    if [ -L "$CURRENT" ]; then
        target=$(readlink "$CURRENT") || die 'cannot read active release link'
        case $target in releases/*) version=${target#releases/} ;; *) die 'active release link changed outside profile' ;; esac
        case $version in ''|.|..|*[!A-Za-z0-9._-]*) die 'active release link changed outside profile' ;; esac
        [ -d "$RELEASES/$version" ] && [ ! -L "$RELEASES/$version" ] || die 'active release target is absent or unsafe'
        if [ -e "$CURRENT/etc/init.d/S99aula" ] || [ -L "$CURRENT/etc/init.d/S99aula" ]; then
            require_regular "$CURRENT/etc/init.d/S99aula"
        fi
    elif [ -e "$CURRENT" ]; then
        die 'active release path changed outside profile'
    fi
}
journal_recovery=0
journal_count() { grep -Fxc "$1" "$JOURNAL" || true; }
remove_journaled() { [ "$(journal_count "$1")" = 0 ] || rm -f "$2"; }
require_complete_journal_set() {
    incomplete_message=$1; shift; present=0 absent=0
    for journal_entry in "$@"; do
        case $(journal_count "$journal_entry") in 0) absent=1 ;; 1) present=1 ;; esac
    done
    [ "$present" = 0 ] || [ "$absent" = 0 ] || die "$incomplete_message"
}
require_journal_file() {
    [ "$journal_recovery" = 1 ] || require_regular "$1"
}
validate_entry() {
    entry=$1
    [ "$(grep -Fxc "$entry" "$JOURNAL")" -eq 1 ] || die "duplicate journal entry: $entry"
    # The cron-job pattern stays unquoted: CRON_JOB begins with "* * * * *",
    # and existing journals must keep matching exactly as before.
    # shellcheck disable=SC2254
    case $entry in
        release-sha256:*) validate_release_digest_entry "$entry" ;;
        release:*)
            version=${entry#release:}; case $version in ''|.|..|*[!A-Za-z0-9._-]*) die "unsafe journal release entry: $entry" ;; esac
            [ "$journal_recovery" = 1 ] || { [ -d "$RELEASES/$version" ] && [ ! -L "$RELEASES/$version" ]; } || die "recorded release is absent or unsafe: $RELEASES/$version"
            ;;
        mount:/run/aula-state:"$BASE")
            if [ "$journal_recovery" = 0 ] && awk -v target=/run/aula-state '$2 == target { found = 1 } END { exit !found }' /proc/mounts; then mounted_from "$BASE" /run/aula-state || die 'runtime state mount changed outside profile'; fi
            ;;
        mount:/etc/group:"$IDENTITY/group")
            [ "$journal_recovery" = 1 ] || { mounted_from "$IDENTITY/group" /etc/group && require_regular "$IDENTITY/group"; } || die 'recorded group bind mount changed outside profile'
            ;;
        root-ssh-passwd:*)
            source=${entry#root-ssh-passwd:}; [ "$source" = "$ROOT_PASSWD_SOURCE" ] || die 'root-SSH passwd journal source does not match active overlay'
            ;;
        root-ssh-passwd-backup:"$ROOT_SSH_BACKUP") require_journal_file "$ROOT_SSH_BACKUP" ;;
        root-ssh-apply:*) [ "${entry#root-ssh-apply:}" = "$ROOT_SSH_APPLY" ] || die 'root-SSH apply journal path does not match active overlay' ;;
        sha256:"$BASE/aula-sipd.conf":*|sha256:"$BASE/tls/server.crt":*|sha256:"$BASE/tls/server.key":*|sha256:"$SIP_CA":*)
            validate_sha256_entry "$entry"
            ;;
        file:"$IDENTITY/group"|file:"$IDENTITY/group.before"|file:"$BASE/aula-sipd.conf"|file:"$BASE/gateway.conf"|file:"$BASE/bootstrap-token"|file:"$BASE/tls/server.crt"|file:"$BASE/tls/server.key"|file:"$SIP_CA") require_journal_file "${entry#file:}" ;;
        file:"$BASE/live-start.sh"|file:"$BASE/live-autostart.sh"|file:"$BASE/live-rollback.sh"|file:"$BASE/live-remove.sh"|file:"$BASE/live-transaction-records.sh"|file:"$BASE/live-verify-payload.sh") require_journal_file "${entry#file:}" ;;
        file:"$MEDIA_GATE_RECORD")
            require_journal_file "$MEDIA_GATE_RECORD"
            [ "$journal_recovery" = 1 ] || [ "$(cat "$MEDIA_GATE_RECORD")" = /usr/share/media/wait_media_ready ] || die 'media-ready gate record is unsafe'
            ;;
        file:"$AUTOSTART_ENABLED")
            require_journal_file "$AUTOSTART_ENABLED"
            [ "$journal_recovery" = 1 ] || [ "$(cat "$AUTOSTART_ENABLED")" = enabled-v1 ] || die 'autostart marker is unsafe'
            ;;
        cron-comment:"$CRON_COMMENT"|cron-job:$CRON_JOB) [ "$journal_recovery" = 1 ] || validate_owned_cron ;;
        link:"$CURRENT")
            [ "$journal_recovery" = 1 ] || { [ -L "$CURRENT" ] && validate_current; } || die 'recorded active release link is absent'
            ;;
        *) die "unsupported journal entry: $entry" ;;
    esac
}
validate_journal() {
    journal_recovery=${1:-0}
    root_owned_not_writable "$JOURNAL" || die 'ownership journal is unsafe'
    [ "$journal_recovery" = 1 ] || validate_current
    while IFS= read -r entry; do validate_entry "$entry"; done < "$JOURNAL"
    if [ "$journal_recovery" = 0 ]; then
        require_complete_journal_set 'incomplete root-SSH restore journal' "root-ssh-passwd:$ROOT_PASSWD_SOURCE" "root-ssh-passwd-backup:$ROOT_SSH_BACKUP" "root-ssh-apply:$ROOT_SSH_APPLY"
        require_complete_journal_set 'incomplete aula-ti8168-sip-endpoint autostart journal' "file:$BASE/live-autostart.sh" "file:$MEDIA_GATE_RECORD"
    fi
    file_count=$(journal_count "file:$SIP_CA"); digest_count=$(grep -Fc "sha256:$SIP_CA:" "$JOURNAL" || true); case $file_count:$digest_count in 0:0|1:1) ;; *) die 'incomplete SIP CA integrity journal' ;; esac
    require_complete_journal_set 'incomplete aula-ti8168-sip-endpoint cron journal' "cron-comment:$CRON_COMMENT" "cron-job:$CRON_JOB"
}

# A prepared purge has already completed the full mutable-state preflight and
# has a durable, root-owned recovery record.  A later invocation must accept
# exact journaled objects that an earlier interrupted pass has already removed,
# but must never broaden the fixed journal grammar into a best-effort delete.
validate_purge_recovery_journal() {
    validate_journal 1
}
delete_release() {
    release=$RELEASES/$1
    [ -e "$release" ] || [ -L "$release" ] || return 0
    require_secure_path_chain "$release"
    awk -v base="$BASE" -v releases="$RELEASES" -v release="$release" '$5 == base || $5 == releases || $5 == release || index($5, release "/") == 1 { found = 1 } END { exit !found }' /proc/self/mountinfo && die 'recorded release or managed ancestor is mounted'
    rm -rf "$release"
    durability_barrier
}
# Rewrites the journal without the rows for which the given function succeeds.
drop_rows() {
    temporary=$(mktemp "$BASE/.live-owned-files.XXXXXX") || die 'cannot create journal temporary'
    while IFS= read -r entry; do "$1" "$entry" || printf '%s\n' "$entry" >> "$temporary"; done < "$JOURNAL"
    chown 0:0 "$temporary"; chmod 0600 "$temporary"
    mv "$temporary" "$JOURNAL" || die 'cannot atomically update the ownership journal'
    durability_barrier
}
# What --apply removes. A row stays for as long as its object is there.
is_removed() {
    case $1 in
        release:*) object=$RELEASES/${1#release:} ;;
        release-sha256:*) object=${1#release-sha256:}; object=$RELEASES/${object%:*} ;;
        link:"$CURRENT"|file:"$BASE/live-start.sh"|file:"$BASE/live-autostart.sh"|file:"$BASE/live-rollback.sh"|file:"$BASE/live-verify-payload.sh"|file:"$MEDIA_GATE_RECORD"|file:"$AUTOSTART_ENABLED") object=${1#*:} ;;
        mount:/etc/group:*) if mounted_from "$IDENTITY/group" /etc/group; then return 1; else return 0; fi ;;
        mount:/run/aula-state:*) if mounted_from "$BASE" /run/aula-state; then return 1; else return 0; fi ;;
        root-ssh-passwd:*|root-ssh-passwd-backup:*|root-ssh-apply:*) return 0 ;; # restored and compared before
        *) return 1 ;;
    esac
    [ ! -e "$object" ] && [ ! -L "$object" ]
}
finish_apply() {
    drop_rows is_removed
    # Its bytes are in use again, so this copy of them has no purpose any more.
    if [ -f "$ROOT_SSH_BACKUP" ] && [ ! -L "$ROOT_SSH_BACKUP" ] && cmp -s "$ROOT_SSH_BACKUP" /etc/passwd; then
        rm -f "$ROOT_SSH_BACKUP"
    fi
    clear_transaction "$REMOVE_TX"
}
is_row_of_old_release() { case $1 in "release:$old_release"|"release-sha256:$old_release:"*) return 0 ;; esac; return 1; }
finish_one_release() {
    old_release=$1
    if [ -L "$CURRENT" ] && [ "$(rollback_selector_version)" = "$old_release" ]; then
        clear_transaction "$REMOVE_TX"
        die "release is active again and stays: $old_release"
    fi
    delete_release "$old_release"
    drop_rows is_row_of_old_release
    clear_transaction "$REMOVE_TX"
    printf '%s\n' "live-remove: release removed: $old_release"
}
remove_one_release() {
    [ "$(journal_count "release:$one_release")" = 1 ] || die "release is not recorded: $one_release"
    active_release=
    [ ! -L "$CURRENT" ] || active_release=$(rollback_selector_version)
    [ "$one_release" != "$active_release" ] || die "release is active: $one_release"
    # The newest other one is what an operator goes back to if the active one fails.
    way_back=$(awk -v active="$active_release" 'index($0, "release:") == 1 { version = substr($0, 9); if (version != active) newest = version } END { print newest }' "$JOURNAL")
    [ "$one_release" != "$way_back" ] || die "release is the way back from the active one: $one_release"
    write_remove_tx "release:$one_release"
    finish_one_release "$one_release"
}
# An interrupted removal comes first, whatever was asked for this time.
resume_removal() {
    [ -e "$REMOVE_TX" ] || [ -L "$REMOVE_TX" ] || return 0
    read_remove_tx
    if [ "$unfinished_removal" = remove-v1:apply ]; then
        validate_journal 1
        purge_requested=$purge purge=0
        remove_profile
        finish_apply
        purge=$purge_requested
        return
    fi
    finish_one_release "${unfinished_removal#remove-v1:release:}"
    [ "$unfinished_removal" != "remove-v1:release:$one_release" ] || exit 0
}
finalize_purge() {
    # This is reachable only after `state-purged` was durably recorded.  The
    # final unlinks are exact recovery artifacts; rmdir still rejects any
    # unexpected object rather than deleting it.
    remove_device_state
    rm -f "$BASE/live-start.sh" "$BASE/live-autostart.sh" "$BASE/live-rollback.sh"
    rm -f "$JOURNAL"; durability_barrier
    rm -f "$BASE/live-remove.sh" "$BASE/live-transaction-records.sh" "$BASE/live-verify-payload.sh"; durability_barrier
    rm -f "$PURGE_TX"
    rmdir "$BASE" || die 'owned campaign root did not become empty'
    durability_barrier
    printf '%s\n' 'live-remove: campaign-owned state purged; managed root-SSH substrate preserved'
}

# Cron must stop re-invoking the profile before the first service stop.  The
# rewrite removes only the two exact owned lines and preserves every other row.
remove_profile() {
    [ "$(journal_count "cron-comment:$CRON_COMMENT")" = 0 ] || remove_owned_cron

    if [ -L "$CURRENT" ] && [ -x "$CURRENT/etc/init.d/S99aula" ]; then
        stop_version=$(rollback_selector_version)
        verify_installed_release "$stop_version"
        "$CURRENT/etc/init.d/S99aula" stop >/dev/null 2>&1 || die 'cannot stop active services'
    fi

    # Pass 1: the passwd restore, before any unmount or deletion, so a failed restore
    # leaves every other journaled object in place and a rerun can retry it.
    while IFS= read -r entry; do
        case $entry in
            root-ssh-passwd:*)
                require_secure_path_chain "$ROOT_SSH_APPLY"
                temporary=$ROOT_SSH_PROVISION/account-overlays/${ROOT_PASSWD_MOUNT#/root-ssh-provision/account-overlays/}; temporary=${temporary%/passwd}/.passwd.aula-ti8168-sip-endpoint-restore.$$
                cp "$ROOT_SSH_BACKUP" "$temporary"; chown 0:0 "$temporary"; chmod 0644 "$temporary"; mv "$temporary" "$ROOT_PASSWD_SOURCE"
                "$ROOT_SSH_APPLY" || die 'managed root-SSH apply failed while restoring passwd source'
                cmp -s "$ROOT_SSH_BACKUP" /etc/passwd || die 'managed root-SSH passwd restore did not activate exact prior bytes'
                ;;
            *) : ;;
        esac
    done < "$JOURNAL"
    # Pass 2: bind mounts.
    while IFS= read -r entry; do
        case $entry in
            mount:/run/aula-state:"$BASE")
                if mounted_from "$BASE" /run/aula-state; then umount /run/aula-state; fi
                ;;
            mount:/etc/group:"$IDENTITY/group")
                if mounted_from "$IDENTITY/group" /etc/group; then umount /etc/group || die 'cannot remove managed group bind mount'; fi
                ;;
            *) : ;;
        esac
    done < "$JOURNAL"
    # The selector goes first: a rerun must not verify a half-deleted release.
    remove_journaled "link:$CURRENT" "$CURRENT"
    # Pass 3: release deletions.
    while IFS= read -r entry; do
        case $entry in
            release:*)
                delete_release "${entry#release:}"
                ;;
            *) : ;;
        esac
    done < "$JOURNAL"

    [ "$purge" = 1 ] || remove_journaled "file:$BASE/live-start.sh" "$BASE/live-start.sh"
    [ "$purge" = 1 ] || remove_journaled "file:$BASE/live-autostart.sh" "$BASE/live-autostart.sh"
    remove_journaled "file:$MEDIA_GATE_RECORD" "$MEDIA_GATE_RECORD"
    remove_journaled "file:$AUTOSTART_ENABLED" "$AUTOSTART_ENABLED"
    [ "$purge" = 1 ] || remove_journaled "file:$BASE/live-rollback.sh" "$BASE/live-rollback.sh"
    [ "$purge" = 1 ] || remove_journaled "file:$BASE/live-verify-payload.sh" "$BASE/live-verify-payload.sh"
}

# Validate every journal target before the first service stop, unmount, restore,
# unlink, or release deletion.  remove_profile is mutation-only.
acquire_lock; trap release_lock EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
[ ! -e "$BOOTSTRAP_TX" ] && [ ! -L "$BOOTSTRAP_TX" ] || die 'bootstrap transaction is unresolved; rerun the installer before removal'
if [ "$purge" = 1 ] && [ "$journal_present" = 0 ]; then
    read_purge_tx
    [ "$purge_phase" = purge-v1:state-purged ] || die 'purge transaction lost its recovery journal'
    finalize_purge
    exit 0
fi
require_secure_path_chain "$BASE/live-transaction-records.sh"
require_regular "$BASE/live-transaction-records.sh"
# shellcheck source=transaction-records.sh
. "$BASE/live-transaction-records.sh"
reconcile_rollback_transaction
if grep -q '^root-ssh-passwd:' "$JOURNAL"; then
    validate_root_ssh_overlay
fi
[ ! -e "$PRIVATE_LAB_TX" ] && [ ! -L "$PRIVATE_LAB_TX" ] || die 'private-lab configuration transaction is unresolved; recover it before removal'
recover_cron_transaction
reconcile_autostart_transaction
resume_removal
if [ -n "$one_release" ]; then
    [ ! -e "$PURGE_TX" ] && [ ! -L "$PURGE_TX" ] || die 'a purge is unfinished; run it again first'
    validate_journal
    remove_one_release
    exit 0
fi
profile_removal=1
if [ "$purge" = 1 ] && { [ -e "$PURGE_TX" ] || [ -L "$PURGE_TX" ]; }; then
    read_purge_tx
    validate_purge_recovery_journal
    case $purge_phase in
        purge-v1:prepared) : ;;
        purge-v1:profile-removed) profile_removal=0 ;;
        purge-v1:state-purged) finalize_purge; exit 0 ;;
    esac
    validate_runtime_state
else
    validate_journal
    if [ "$purge" = 1 ]; then
        validate_purge_integrity_evidence
        write_purge_tx prepared
    else
        write_remove_tx apply
    fi
fi

if [ "$profile_removal" = 1 ]; then
    remove_profile
    if [ "$purge" = 1 ]; then write_purge_tx profile-removed; fi
fi
if [ "$purge" = 1 ]; then
    # Revalidate the fixed allowlist so a retry can complete a partial purge
    # without trusting state that changed after the durable preflight.
    purge_runtime_state
    write_purge_tx state-purged
    finalize_purge
else
    finish_apply
    printf '%s\n' 'live-remove: recorded releases and managed bind mounts removed; audit journal retained'
fi
