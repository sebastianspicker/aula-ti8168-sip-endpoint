# Device-control companion

The C17 companion provides a protected Unix socket, a strict projected status
schema, a durable job journal, and revisioned credential state. It does not
contact firmware. Its default status reports `recording` and `streaming` as
`unknown`; credential connection state is `unknown`.

From the repository root, run `make -C product/console device-control`.
The executable is `.work/build/console/aula-device-control`. Product builds
consume explicit reviewed dependencies and write outputs below `.work/`.

It runs only on the device: it must be root, needs the `aula-gateway`
account, and uses the fixed paths `/run/aula-device/control.sock` and
`/run/aula-state/device`. On a developer host it refuses to start and says
which requirement is missing (exit status 2); `--help` describes the modes.

## Local contract

The gateway defaults to `/run/aula-device/control.sock`, verifies a root peer,
and sends one bounded JSON request per Unix connection. The companion accepts
only the configured gateway UID. The launcher checks socket ownership, type,
permissions, inode stability, and a lifetime lock before accepting or
recovering a stale socket. Frames contain a four-byte big-endian length and
at most 4096 bytes of UTF-8 JSON. Duplicate and unknown fields are rejected.

Revision 1 accepts `{"revision":1,"operation":"status"}` and returns exactly
`revision`, `recording`, and `streaming`. Each activity is `active`, `inactive`,
`paused`, or `unknown`. Revision 2 accepts correlated `status`, `jobs.list`,
`credentials.status`, and `credentials.replace` operations. It replies with
`revision`, `operation`, `correlation`, `outcome`, and `data`. Correlations are
bounded ASCII identifiers. The gateway validates responses before browser
exposure. The companion validates the three-field status shape before sending
it, including any future provider's response. No raw device response schema is
accepted at this boundary.

The default status provider is unavailable, so no recording or stream activity
is inferred from hardware. The job and credential APIs retain their persistent
schemas and idempotency receipts. `jobs.list` exposes only bounded safe fields;
there is no job worker or browser mutation workflow. Credentials remain
write-only and do not alter console accounts or SIP credentials. Credential
state lives under the protected deployment state path in
`oem-credentials.json`, schema version 2: each idempotency receipt records the
revision it produced and the 32 most recent receipts are kept, so credentials
can be changed without a lifetime limit. A retry whose receipt was evicted
carries an older revision and is rejected as `revision_conflict`. A version 1
file is validated, converted in memory, and rewritten as version 2 on the next
successful save.

The installer provisions `device/` below persistent deployment state as a
root-owned mode-0700 directory. The companion validates ancestors, opens an
exclusive lifetime lock, and rejects unsafe, incompatible, or concurrently
owned journal and credential files. Writes use owner-only temporary files,
file synchronization, atomic rename, and directory synchronization. A failed
journal write disables further dispatch until restart; after a failed credential
write the next request first repeats the startup checks. Accepted jobs and receipts are
retained through replacement and rollback.

This separation intentionally removes the old firmware HTTP/login client and
raw recorder projection; operators must not treat the safe `unknown` status as
an observation of the TI8168 media board. The SIP daemon LSZ1 interface is
independent of the companion.

## Synthetic host activity provider

`lab/emulator` can answer the revision-1 status request over an inherited Unix
stream socket, including `paused` and `unknown`. It reads fresh synthetic state
for each request; it supplies no hardware or recording-control behavior and
rejects all revision-2 credential/job requests. The production companion's
root requirement, fixed paths, and peer checks are unchanged.

Host gateway policies may set `device_socket_path`; non-root
`expected_device_uid` additionally requires `development_device_provider: true`
and emits a startup warning. These operator-owned settings apply only to the
gateway client, including its credential requests; do not enable development
mode in production. See the [gateway policy instructions](../gateway/README.md#device-companion-routes)
for path restrictions and socket activation.
