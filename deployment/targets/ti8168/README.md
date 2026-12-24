# Physical target deployment profile

This profile installs the maintained payload on one owned target device. It is
separate from the QEMU installer and operates only below the persistent JFFS2
state root at `/var/lib/cbox/aula-ti8168-sip-endpoint`. It never writes recovered dumps, MTD
devices, firmware partitions, or the read-only UBIFS root.

Use the root [physical-lab workflow](../../../docs/operator/physical-private-lab.md)
for the gated end-to-end campaign. The scripts in this directory are low-level
target lifecycle components, not general discovery or release commands.

## Runtime and persistent state

The live payload is built for the fixed runtime selector
`/run/aula-state/current`. Persistent releases, configuration, ownership
journal, and recovery state remain under `/var/lib/cbox/aula-ti8168-sip-endpoint`; controlled
binds expose only the required state below `/run`.

The installer requires the separately managed root-SSH identity overlay and its
recovery contract. It adds dedicated non-login service identities through that
managed mechanism and maintains a separate owned group overlay. It never
rewrites the root password database, unrelated cron rows, or the vendor firmware
root. Project removal deliberately preserves the root-SSH substrate.
Board-specific access and provisioning are not included. An operator must
establish and review that prerequisite through an authorized private workflow
before using these deployment tools.

Install and removal retain recognition of the existing
`managed-by=open-ls200-root-shell.sh` marker for safe ownership checks and
cleanup; the marker is not a public provisioning command.

## Install and activation

The payload builder emits an independent `payload-manifest.sha256` receipt
beside the runtime directory. Packaging and gate checks retain that digest;
transfer requires `--manifest-sha256` and verifies the payload locally before
any contact. Keep this receipt with the reviewed build records.

Installation records `release-sha256:VERSION:DIGEST` in the root-owned journal
and installs the trusted verifier at `live-verify-payload.sh`, outside the
release. Start, rollback, removal service stops, and reboot checks use this
fixed verifier and the journaled digest before executing release code.

A trusted installer may atomically replace the fixed verifier only after its
replacement accepts every owned release against that release's independent
journal digest. Legacy releases without an independent digest cannot be
activated or executed for cleanup. Recover those releases through the authorized
maintenance workflow using an independently retained build receipt; never derive
a new trust record from an installed candidate manifest.

`install.sh` accepts a complete manifest-verified payload and creates an
immutable versioned release. It validates object type, mode, hash, ownership,
path ancestry, and the supplied manifest digest before executing payload code.
Activation swaps the `current` selector atomically through the payload's
audited `rename(2)` helper and verifies the active manifest afterward.

The installer ships with `bootstrap-transaction.sh`. It records the verified
release digest, SIP UID, and first-use token before publishing gateway
configuration and the matching token. A retry validates and completes the pair
and its ownership records before the same-version check. Changed published bytes
stop recovery; removal refuses pending transactions or orphaned bootstrap staging
files. Keep the helper alongside the installer when assembling a transfer.

A rerun of the installer continues an installation that a power cut or a lost
connection interrupted, or whose first start failed. It takes over a file that
the interrupted run left without a journal row, or a release that is recorded
but not active, only if root owns it and its bytes are those of this run. The
managed passwd source counts as such if it is `root-ssh-passwd.before` plus
exactly the three `aula-*` accounts that this run would add. Anything else stops
the installer and is named. Hidden `releases/.staging-VERSION-PID` folders of
interrupted runs are deleted.
If that run has already published the release, only the reserve of 2 MiB has to
be free.

"Release is already active" means that there is nothing left to install. If the
interrupted run used `--start`, run `live-start.sh enable-autostart` then. To
repeat an installation of the active version, install the payload under another
version name.

Installation is inert by default. `--start` starts only after the fixed vendor
media-readiness helper and service health checks pass. Failure stops the new
release and restores the prior selector when one exists.

Run the non-mutating target-side validation shape from this directory:

```sh
sh install.sh --payload /path/to/payload --version VERSION \
  --manifest-sha256 LOWERCASE_SHA256_OF_PAYLOAD_MANIFEST --dry-run
```

The target verifier rejects special, writable, symlinked, or unlisted files.

## Start and autostart

Services start in privileged companion, daemon, gateway, nginx order and stop in
reverse order. The companion retains its protected credentials and jobs in the
persistent device state directory across replacement and rollback. The fixed
vendor readiness helper runs once for each start attempt. There is no
environment override for that production gate. A failed start attempts to stop
every managed component and release the runtime state mount. Stop likewise
attempts every cleanup step before reporting an aggregate failure.

`start` and `enable-autostart` leave healthy running services alone. If only some
of the services are still running, `start` changes nothing and says so; run
`stop`, then `start`.

Service and nginx logs lie on flash. While a service runs, its log is cut back to
the newest 256 KiB once it exceeds 1 MiB. nginx does not log the routes that the
console polls; the gateway log still names every change.

The physical start profile selects `/usr/bin/ffmpeg` through
`AULA_SIPD_RECEIVE_MONITOR`. It verifies that this firmware executable is a
root-owned, non-writable regular executable before starting services. The SIP
daemon opens and verifies the executable again when spawning bounded receive
workers under its unprivileged service identity. These workers process incoming
H.264 and audio for a send/receive call; they do not provide HDMI or speaker
playback. A missing or unsafe decoder fails the physical start gate.

Autostart requires both the exact owned cron rows and a root-owned enable
marker recorded in the ownership journal. Installing the rows alone cannot
start the product. `start.sh enable-autostart` publishes the marker only after
service health succeeds. Runtime readiness markers and the autostart sentinel
require safe root-owned parents and reject symlink leaves; absent files are
created exclusively. Each boot has one start attempt. A held operation lock or
service users that do not resolve yet do not use it up.

While autostart is enabled, the same cron job restarts a service that has
crashed, at most three times within ten minutes. After that it leaves the
services alone until an operator runs `live-start.sh stop` and `live-start.sh
start`, or the board boots. A crash leaves a PID file without a process. A stop
with `live-start.sh stop` switches this off until the next start, even if the
stop itself was cut off, so a stopped service stays stopped.

Automatic startup keeps the output of the latest attempt and of later restarts
in `/run/aula-ti8168-sip-endpoint-autostart.log`, a root-only file. It does not
survive a reboot. Inspect it when cron cannot bring up the console or has given
up on a service.

Cron and enable-marker changes use explicit prepared/applied transactions,
durable phase writes, and recovery on every lifecycle entry point. External
changes to the live crontab abort the update rather than being overwritten.

## Transfer boundary

On macOS, `transfer-run.sh` is dry-run by default. `--apply` requires an explicit
private target IPv4 address, interface, expected target MAC, approved SSH host-key
fingerprint, management port, payload path, version, and operator account. Keep
the real target address in private operator records outside maintained source.
The helper verifies only the named
target and performs no subnet discovery. The target refuses the payload before unpacking
it when its free space is less than twice the payload plus 2 MiB. Authentication remains interactive;
credentials are never accepted in arguments, stored, or logged.

```sh
sh transfer-run.sh --target PRIVATE_TARGET_IPV4 --payload /absolute/payload --version VERSION \
  --manifest-sha256 LOWERCASE_SHA256_FROM_INDEPENDENT_RECEIPT \
  --user OPERATOR --interface INTERFACE --expected-mac EXPECTED_MAC \
  --host-key APPROVED_SHA256_FINGERPRINT --port MANAGEMENT_PORT --apply
```

`--apply` installs but does not start the inert example configuration. Start
only through the reviewed campaign after private SIP, media, and TLS state has
been configured.

## Private-lab configuration

`configure-private-lab.sh` writes an isolated-lab profile from explicit numeric
peer and device values plus an optional approved TLS certificate/key pair. It
requires distinct canonical RFC1918 IPv4 addresses for the peer and device. It
uses the native RTSP backend and `plain_compat`; it never creates Zoom
credentials or accepts an HTTP-supplied SIP destination.

Keep all real addresses, identities, and certificate material in the private
session boundary. The command shape is:

```sh
sh configure-private-lab.sh --sip-peer-ip PEER_IPV4 \
  --sip-peer-port PEER_PORT --device-ip DEVICE_IPV4 \
  --tls-cert /absolute/private/server.crt \
  --tls-key /absolute/private/server.key
```

Configuration and TLS publication is transaction-journaled and hash-checked.
Unexpected staged or final bytes stop recovery for manual review.

Private-lab configuration does not enable Zoom direct calls. A separately
authorized Zoom deployment needs the static SIP TLS/public-network baseline and
required SRTP described in the
[configuration reference](../../../product/sipd/docs/operator/configuration-reference.md).
Changing only the console profile cannot supply that baseline. After a static
configuration change and service restart, use the console settings to select
Zoom direct: persisted settings take precedence over the file's profile.

For an invitation-supplied regional CRC address, set optional `[sip] crc_address`
in the owned SIP configuration. Empty or omitted uses normal `zoomcrc.com` DNS.
The regional value is one public IPv4 address; TLS still verifies `zoomcrc.com`.
Validate the staged configuration as the SIP service user, stop services, publish
the configuration and its matching ownership-journal digest, and restart. Retain
the prior configuration for recovery. Remove the key before rollback to a release
that does not recognize it. This setting is independent of the console profile.

An operator-provisioned SIP CA bundle may be stored at
`/var/lib/cbox/aula-ti8168-sip-endpoint/tls/sip-ca.crt`, owned by the `aula-sip` UID (`id -u aula-sip`),
group 0, mode 0600. Configure `tls_ca_file` with its service-visible path,
`/run/aula-state/tls/sip-ca.crt`; the vendor `/var` hierarchy is not
traversable by the service. Preserve the ownership journal's paired `file:` and
`sha256:` entries for this optional file. Removal validates its ownership and
digest before purge. Validate configuration as the SIP service identity through
the runtime mount before activation. The SIP CA bundle is independent of the
console's HTTPS server certificate and key.

Before dropping privileges, service startup reads the current DHCP resolver
file and passes its first three valid IPv4 nameservers through `AULA_SIPD_DNS_SERVERS`
to the SIP daemon only. The daemon configures the system resolver with those
addresses and retains its normal peer authorization and TLS verification.
This avoids granting access through the vendor's root-only directories. A
service restart refreshes the nameservers after a DHCP DNS configuration change.

To replace an expired managed TLS pair without changing the SIP configuration,
runtime settings, or console accounts, first disable autostart and stop all
managed services through the installed trusted lifecycle helper. Then supply a
new root-owned pair from restrictive absolute paths:

```sh
sh /var/lib/cbox/aula-ti8168-sip-endpoint/live-start.sh disable-autostart
sh /var/lib/cbox/aula-ti8168-sip-endpoint/live-start.sh stop
sh configure-private-lab.sh --replace-tls \
  --tls-cert /absolute/private/replacement.crt \
  --tls-key /absolute/private/replacement.key
```

TLS replacement takes the shared live-operation lock, verifies the stopped PID,
executable, socket, autostart, file-owner, mode, journal, and old-hash
contracts, then durably stages both the replacement pair and recovery copies of
the old pair. Its transaction accepts only the recorded old and new hashes at
each publication cut point. Unexpected bytes stop recovery without overwriting
them.

The command leaves services stopped and autostart disabled; the operator must
use `live-start.sh start`, verify `live-start.sh health`, and enable autostart
separately when authorized. An interrupted replacement retains its transaction
and blocks removal until this command validates and completes the recorded
state. Recovery paths are temporary transaction evidence and never become
persistent ownership-journal entries.

After a power cut, look for `private-lab-transaction` in the state root. If it
exists, run the same command again; it completes the replacement. If it does not
exist but the command reports staging state, nothing was published yet and the
old pair is still in place. Delete the hidden files that are there, then run the
command again: `.aula-sipd.private-lab.stage` in the state root, and in `tls/`
`.server.crt.private-lab.stage`, `.server.key.private-lab.stage`,
`.server.crt.private-lab.recovery` and `.server.key.private-lab.recovery`.

## Rollback and removal

Release arguments accept letters, digits, dots, underscores, and hyphens, but
reject `.` and `..`. Installer activation verifies the prior release before
attempting startup. If activation fails, automatic recovery restores its
selector using that prior release's verified atomic helper and leaves services
stopped. The error distinguishes restored selection, failed recovery, and
deactivation of a failed first installation. Inspect the selector and recovery
output before using the normal start and health commands; an installer failure
alone does not establish which release is selected or running.

The installed rollback helper takes the shared operation lock, records old and
new selectors in a transaction, swaps atomically, and declares completion only
after health succeeds:

```sh
sh /var/lib/cbox/aula-ti8168-sip-endpoint/live-rollback.sh --to VERSION
```

Every upgrade keeps the older releases. This command deletes one of them:

```sh
sh /var/lib/cbox/aula-ti8168-sip-endpoint/live-remove.sh --release VERSION
```

It refuses the active release and the newest other one, which is the way back if
the active one fails. After a failed upgrade the newest other one is the release
that failed: keep the older one that last worked, too.

`live-remove.sh --apply` removes verified releases, the managed runtime binds and
the service accounts, but retains the audit journal and product SIP/TLS state.
Afterwards the product can be installed again, with the same state, or purged.
`--purge-owned-state`
attempts final removal only after validating the complete ownership journal,
configuration/TLS records, transactions, mount ancestry, and target objects:

```sh
sh /var/lib/cbox/aula-ti8168-sip-endpoint/live-remove.sh --purge-owned-state
```

After a reboot in which nothing was started, run `live-start.sh stop` once before
any removal: it restores the group mount, which removal checks. An interrupted
removal is continued by the next call of `live-remove.sh`; until then the
installer refuses to run.

Missing, duplicate, malformed, unowned, changed, or unexpected state fails
closed. `install.sh` always creates `device/` (job store, OEM credentials,
service log). The purge refuses to start, before deleting anything, while
`device/` exists; add `--purge-device-state` to remove it. The flag deletes only
a root-owned 0700 real directory holding exactly the known files (`jobs.json`,
`jobs.pending`, `jobs.lock`, `listener.lock`, `oem-credentials.json`,
`oem-credentials.pending`, `service.log`, `service.log.1`) and rejects anything
else. In the other state folders the purge also accepts what an interrupted write
or an older release leaves behind: `service.log.1`, `gateway/.account.json.pending`,
`gateway/.account.json.tmp.` with 16 hexadecimal digits, and
`sip/.aula-settings-PID-N`.

An object that the profile did not record also stops the purge before it deletes
anything. After a power cut this can be a hidden `releases/.staging-*` or
`.live-incoming-*` folder, or a hidden temporary file. Inspect it, delete it by
hand, and run the purge again. An interrupted purge can be rerun; if the installed
`live-remove.sh` is already gone, use `remove.sh` from the transferred scripts.

Do not delete other preserved paths manually. Neither removal mode removes the
separately owned root-SSH substrate, so a successful project purge is not
restoration of the original device security posture.

### Migrating a device installed before the service-ID fix

Earlier installers gave `aula-web`, `aula-gateway`, `aula-sip` and all eight
service groups the same ID, 1000, which a pre-existing account also uses. The
fixed installer allocates distinct IDs, but only when it creates the identities.
`--apply` keeps the group overlay, so a reinstall after `--apply` alone reuses the
old IDs; migrate with a purge instead. The purge deletes the state files listed below, so copy them
off the device first.

1. Copy `gateway/account.json`, `sip/settings.json`, `tls/server.crt`,
   `tls/server.key` and `tls/sip-ca.crt` from
   `/var/lib/cbox/aula-ti8168-sip-endpoint` to a safe place.
2. Run `live-remove.sh --purge-owned-state --purge-device-state`. It stops
   services, restores the passwd backup, removes the group bind mount and
   removes `device/` (the companion job store and OEM credentials; copy
   those off too if you need them). If the passwd
   restore itself fails, wait one minute for the managed root-SSH apply job and
   rerun the purge.
3. Reboot. Until then `/run/aula-device` keeps the old group ID.
4. Reinstall with the fixed `install.sh`. Check that `id -u aula-web
   aula-gateway aula-sip` prints three distinct values, none of them 1000.
5. Restore the TLS pair through `configure-private-lab.sh --tls-cert … --tls-key …`,
   which also records it. A pair copied by hand is not recorded and blocks a later
   purge.
6. Run `live-start.sh start` once, which creates `sip/`, then `live-start.sh stop`.
7. The installer re-chowns the state directories (`gateway`, `nginx`, `tls`,
   `device`) on every run, but never the files inside them. `aula-sipd.conf`,
   `gateway.conf` and the bootstrap token are generated fresh with the new UIDs;
   do not restore them. Put the other copied files back, re-own each one
   explicitly and record the optional SIP CA:

```sh
B=/var/lib/cbox/aula-ti8168-sip-endpoint
chown aula-gateway:aula-gateway "$B/gateway/account.json"
chown aula-sip:aula-sip "$B/sip/settings.json"
chown aula-sip:root "$B/tls/sip-ca.crt"
chmod 0600 "$B/gateway/account.json" "$B/sip/settings.json" "$B/tls/sip-ca.crt"
printf '%s\n' "file:$B/tls/sip-ca.crt" \
  "sha256:$B/tls/sip-ca.crt:$(sha256sum "$B/tls/sip-ca.crt" | cut -d ' ' -f 1)" \
  >> "$B/live-owned-files"
```

8. Start the services with `live-start.sh start`.

Do not use `find -uid 1000` to find files to re-own: UID 1000 is also a
pre-existing account, and its files must keep their owner.

Physical acceptance requires the separately authorized campaign.
