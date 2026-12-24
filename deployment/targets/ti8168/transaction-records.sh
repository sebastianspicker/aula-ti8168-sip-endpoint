# shellcheck shell=sh
# Transaction records; callers retain ownership checks and recovery policy.

release_manifest_digest() {
    trust_version=$1
    case $trust_version in ''|.|..|*[!A-Za-z0-9._-]*) die 'release trust version is unsafe' ;; esac
    [ "$(grep -Fxc "release:$trust_version" "$JOURNAL")" = 1 ] || die 'release is not uniquely owned'
    trust_digest=$(awk -F: -v version="$trust_version" '
        $1 == "release-sha256" && $2 == version { count++; digest=$3; if (NF != 3) bad=1 }
        END { if (count != 1 || bad) exit 1; print digest }
    ' "$JOURNAL") || die 'independent release digest is absent or ambiguous'
    case $trust_digest in ''|*[!0-9a-f]*) die 'release digest is unsafe' ;; esac
    [ "${#trust_digest}" = 64 ] || die 'release digest is not SHA-256'
    printf '%s\n' "$trust_digest"
}

validate_sha256_entry() {
    digest=${1##*:}
    case $digest in *[!0-9a-f]*|'') die "unsafe SHA-256 journal entry: $1" ;; esac
    [ "${#digest}" -eq 64 ] || die "unsafe SHA-256 journal entry: $1"
}
validate_release_digest_entry() {
    digest_version=${1#release-sha256:}; digest_version=${digest_version%:*}
    [ "$(release_manifest_digest "$digest_version")" = "${1##*:}" ] || die 'release digest journal mismatch'
}

verify_installed_release() {
    trust_version=$1
    trust_digest=$(release_manifest_digest "$trust_version") || return 1
    trust_verifier=$BASE/live-verify-payload.sh
    [ "$(grep -Fxc "file:$trust_verifier" "$JOURNAL")" = 1 ] || die 'trusted verifier is not uniquely owned'
    [ -f "$trust_verifier" ] && [ ! -L "$trust_verifier" ] || die 'trusted verifier is absent or unsafe'
    [ "$(LC_ALL=C ls -lnd "$trust_verifier" | awk 'NR == 1 {print $3 ":" $4}')" = 0:0 ] || die 'trusted verifier must be root-owned'
    find "$trust_verifier" -prune \( -perm -020 -o -perm -002 \) | grep -q . && die 'trusted verifier is writable by others'
    sh "$trust_verifier" --payload "$BASE/releases/$trust_version" \
        --manifest-sha256 "$trust_digest" >/dev/null || die 'installed release verification failed'
}

# Rewrites the journal without one row.
remove_journal_row() {
    temporary=$(mktemp "$BASE/.live-owned-files.XXXXXX") || die 'cannot create journal temporary'
    while IFS= read -r entry; do [ "$entry" = "$1" ] || printf '%s\n' "$entry" >> "$temporary"; done < "$JOURNAL"
    chown 0:0 "$temporary"; chmod 0600 "$temporary"
    mv "$temporary" "$JOURNAL" || die 'cannot atomically update the ownership journal'
    durability_barrier
}
# Follows a recorded disable-v1:prepared, so a stop at any point can be finished.
finish_disabling_autostart() {
    rm -f "$AUTOSTART_ENABLED"
    durability_barrier
    [ "$(grep -Fxc "file:$AUTOSTART_ENABLED" "$JOURNAL" || true)" = 0 ] || remove_journal_row "file:$AUTOSTART_ENABLED"
    clear_transaction "$AUTOSTART_TX"
}

write_autostart_tx() {
    temporary=$(mktemp "$BASE/.autostart-transaction.XXXXXX") || die 'cannot create autostart transaction temporary'
    printf '%s\n' "$1" > "$temporary"; chown 0:0 "$temporary"; chmod 0600 "$temporary"
    mv "$temporary" "$AUTOSTART_TX" || die 'cannot atomically record autostart transaction'
    durability_barrier
}

read_rollback_values() {
    awk '
        $0 == "rollback-v1" { header++; next }
        /^old:[A-Za-z0-9._-]+$/ { old++; old_value=substr($0, 5); next }
        /^new:[A-Za-z0-9._-]+$/ { new++; new_value=substr($0, 5); next }
        /^phase:(prepared|applied|healthy)$/ { phase++; phase_value=substr($0, 7); next }
        { exit 1 }
        END { if (header == 1 && old == 1 && new == 1 && phase == 1) print old_value, new_value, phase_value; else exit 1 }
    ' "$ROLLBACK_TX"
}

reconcile_pending_autostart() {
    # shellcheck disable=SC2154 # phase is assigned by the sourcing caller (start.sh) before this is called
    if [ "$phase" = disable-v1:prepared ]; then
        [ ! -e "$AUTOSTART_ENABLED" ] && [ ! -L "$AUTOSTART_ENABLED" ] || "$1"
        finish_disabling_autostart
        return
    fi
    case $phase in enable-v1:prepared|enable-v1:applied) ;; *) die 'autostart transaction is unsafe' ;; esac
    if [ -e "$AUTOSTART_ENABLED" ] || [ -L "$AUTOSTART_ENABLED" ]; then
        "$1"
        record "file:$AUTOSTART_ENABLED"
    elif [ "$phase" = enable-v1:applied ]; then
        die 'autostart transaction lost its enabled marker'
    fi
    clear_transaction "$AUTOSTART_TX"
}

require_secure_autostart_marker() {
    require_secure_file "$AUTOSTART_ENABLED"
    [ "$(cat "$AUTOSTART_ENABLED")" = enabled-v1 ] || die 'autostart marker is unsafe'
}
