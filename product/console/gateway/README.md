# Console gateway

The unprivileged HTTPS-to-LSZ1 boundary exposes no raw SIP URI, destination,
path, executable, or environment-driven control input. Every response uses
revision 1: `{"revision":1,"ok":true,"data":...}` or
`{"revision":1,"ok":false,"error":{"code":"...","message":"..."}}`.

## Module map

`gateway.h` is the only header other components may include.
`gateway_internal.h` is the interface shared by the modules below, and nothing
outside this directory may include it. Each module below is its own translation unit,
compiled and linked separately (`gateway/sources.mk`, read via
`make -s -C product/console print-gateway-sources`). `fastcgi_main.c`,
`fastcgi_request.c`, and `fastcgi_preview.c` are additional, independent
translation units that use only the public `gateway.h`/`fastcgi_*.h` interfaces.

| Module | Responsibility |
| --- | --- |
| `gateway_core.c` | Crypto, hex, JSON-shape, and verified-filesystem primitives shared by every other module |
| `gateway_account.c` | Account identity/CRUD, the login/bootstrap auth-rate budget, and `gateway.conf` policy loading |
| `gateway_account_store.c` | Deserializes and validates the persisted account/directory/recents store (v1/v2/v3) |
| `gateway_store.c` | Loads and atomically rewrites the persisted account store; password verification |
| `gateway_session.c` | Session lifecycle, cookie/token handling, Origin policy, and request authentication |
| `gateway_schema.c` | Generic JSON request-body schema helpers (`{}`, exact-keys, enum-value) |
| `gateway_idempotency.c` | Per-session mutation idempotency records and their request fingerprint |
| `gateway_preview_metadata.c` | Local preview capability projection |
| `gateway_settings.c` | Backend settings envelope validation |
| `gateway_aec.c` | Backend AEC status envelope validation |
| `gateway_status.c` | Backend call/media status envelope validation and safe media projection |
| `gateway_metrics.c` | Backend diagnostics-metrics envelope validation |
| `gateway_route_schema.c` | HTTP request-body schema validators referenced by the route table |
| `gateway_route_backend.c` | Backend response normalization (`aula_gateway_backend_response_normalize`) and status-route shaping |
| `gateway_route_events.c` | Call-state event validation and the bounded, de-duplicated event history |
| `gateway_route_directory.c` | Safe directory and recent-call collection validation, storage, and mutation |
| `gateway_route_users.c` | HTTP-driven account listing and mutation |
| `gateway_auth_routes.c` | `/auth/login` and `/auth/bootstrap` |
| `gateway.c` | The route table (`ROUTES[]`) and the per-request dispatch plan built from it |
| `gateway_route_response.c` | Shapes the HTTP response for local and backend-dispatched routes |
| `gateway_route_request.c` | Request validation and redacted/cleansed payload preparation |
| `gateway_device.c` | Unprivileged passthrough to the device companion's credential/status protocol |
| `gateway_transaction.c` | Copies and revalidates a request across control I/O; `aula_gateway_handle` |
| `gateway_control.c` | The LSZ1 wire transport to `aula-sipd` |
| `gateway_log.c` | Bounded, redacted per-request log (see "Request log" below) |

Request handling uses a state mutex and separate serialized control lanes: one
for reads from the daemon, one for reads from the device companion and one for
mutations. At most one exchange runs in each.
A read that finds its lane busy waits for at most one control timeout and is
then answered `503 BACKEND_UNAVAILABLE` (`DEVICE_UNAVAILABLE` on device routes).
Bounded transactions retain copied requests and principals across I/O, then
recheck session lifetime, token grace, CSRF, account permissions, and
idempotency before dispatch. Monotonic elapsed time advances request timestamps
while waiting. Local routes and the read lane can progress during mutation I/O.
Issued commands may finish after revocation, with stale cookies and
session-bound exports suppressed.

| Route | Method | Role | LSZ1/schema |
| --- | --- | --- | --- |
| `/auth/bootstrap`, `/auth/login` | POST | none | strict credentials schemas; bootstrap is one time |
| `/auth/logout` | POST | viewer | CSRF/idempotency; `{}` |
| `/auth/session` | GET | viewer | safe role envelope |
| `/status`, `/calls/active`, `/media` | GET | viewer | opcode 1 status request; route-specific safe projection |
| `/media/preview` | GET | viewer | gateway-local authenticated preview metadata; no daemon exchange |
| `/calls`, `/directory` | GET | viewer | persistent safe recents or directory references; no secrets |
| `/events` | GET | viewer | opcode 8; bounded, de-duplicated event history |
| `/calls` | POST | operator | opcode 2; exact `meeting_id`, `profile`, `passcode`, `layout`, `host_key`, `dial_code` object |
| `/calls/active` | DELETE | operator | opcode 3; `{}` |
| `/calls/active/dtmf` | POST | operator | opcode 4; allowed DTMF tone only |
| `/calls/active/media` | PATCH | operator | opcode 5; video mode, audio mute, keyframe request, or Zoom layout cycle |
| `/directory` | POST/DELETE | admin | revision-bound safe reference mutation; no passcode, host key, participant code, credential, or SIP destination |
| `/settings` | GET/PATCH | admin | opcode 9; authoritative safe live policy and revision-bound atomic mutation |
| `/settings/credentials` | POST | admin | opcode 6; sensitive payload is wiped after daemon exchange and reply is redacted |
| `/users` | GET/POST/DELETE | admin | bounded account listing and revision-bound mutation; passwords are write-only |
| `/diagnostics` | GET | admin | status opcode with a shaped safe response |
| `/diagnostics/export/{opaque_id}` | GET | admin | session-bound, expiring, redacted status export selected by a 32-character hexadecimal ID |
| `/diagnostics/metrics` | GET | admin | read-only opcode 10; strict revision-1 reset/streams/poll counters, independent of legacy status |
| `/diagnostics/tests` | POST | admin | opcode 7; requires the exact `{}` body and returns the bounded live diagnostic result |

All protected routes require the configured Origin policy. `allowed_origin` may
be an exact static HTTPS origin or `device`. The `device` policy derives the
exact numeric HTTPS origin for each request from nginx's `SERVER_ADDR` and
`SERVER_PORT` FastCGI parameters, so a DHCP address change does not require a
policy rewrite. A `localhost` origin is accepted only when `SERVER_ADDR` is a
loopback address. The gateway never derives this decision from `HTTP_HOST` or a
forwarding header.

Mutations additionally require CSRF and a bounded idempotency key. Each retained
key is bound to the HTTP method and SHA-256 of the validated canonical JSON
body; an exact replay returns its retained response, while reuse for different
content fails with `409 IDEMPOTENCY_CONFLICT`. The gateway derives a stable
opaque LSZ1 request ID from the session, route, and idempotency key. `sipd`
retains bounded completed command replies before delivery and binds them to a
per-daemon keyed 128-bit request fingerprint, so a dropped reply can be retried
without retaining a plaintext secret-bearing request or executing a completed
command twice. The cache is deliberately bounded and volatile across daemon
restarts. Schemas reject duplicate/unknown keys and non-object values.

Sessions are 256-bit random values retained as server-side SHA-256 hashes. They
are capped at four concurrent sessions, idle-expire in 15 minutes,
absolute-expire in eight hours, and rotate after 7.5 minutes, so an active
browser receives a renewed 15-minute cookie before the old one lapses. Up to
eight prior token hashes remain valid for a bounded 60-second delivery grace,
and a rotated cookie is retained when downstream route processing returns an
error. Cookies are always `Secure; HttpOnly; SameSite=Strict; Path=/zoom/`.
Cookie parsing accepts only exact semicolon-delimited `aula_session` pairs and
rejects duplicates; unrelated cookie names and values cannot supply a session
token.

One account holds at most two live sessions: a further login replaces that
account's oldest session. Otherwise a new login takes a free or expired slot,
then the account's own oldest session, then the least-recently-seen session
whose role is lower than or equal to its own, so a viewer login can never evict
an operator or admin session. When every slot holds another account's live
higher-role session the login (after a correct password) is refused with
`503 SESSION_LIMIT`.

Passwords use PBKDF2-HMAC-SHA256 with exactly 600000 iterations, a 16-byte salt,
and a 32-byte output. Login and bootstrap spend that work only after
application-side source, global, and account token budgets (checked in that
order, so a refused source never allocates an account bucket) admit the request;
429 responses carry `Retry-After`. While another password is being checked, the
answer is 429 as well, and that costs no budget. The account and source tables hold 16 buckets
each; when full, only a fully refilled bucket (no penalty), the one refilled
longest ago, is evicted, and if every bucket is still penalised the attempt is
refused with the same 429, so cycling keys cannot reset a budget. The FastCGI
adapter accepts the source only from nginx's `AULA_CLIENT_ID` parameter, not
client JSON or forwarding headers.

Credential failures perform the same PBKDF2 work for configured and absent
accounts. Login copies the account under the state mutex, reserves the single
hashing slot, then performs PBKDF2 outside that mutex. After hashing, the name,
role, salt and hash of the account are compared again, so an account that was
changed or deleted meanwhile gets no session; changes to other accounts do not
matter. Secret buffers are cleansed on all completion paths.

Settings mutations accept revision, profile, and media. Legacy TLS fields remain
accepted but their claim is ignored; updated clients omit the field. The daemon
projects transport policy as `required` or `not_required`. Certificate status is
always “Not observed,” including when an older backend supplies `verified`.

The daemon validates a complete candidate while idle and commits its owner-only
settings file through a synced temporary file and atomic rename. Rename
publishes the settings and revision. Pre-rename failures preserve the old state;
a later parent-directory sync failure returns `503 PERSISTENCE_UNCERTAIN` with
the new state authoritative. The gateway retains that exact uncertainty response
for idempotent replay. Stale revisions return `409 REVISION_CONFLICT`. Status,
diagnostics, event, metrics, and empty settings reads are never served from the
daemon's mutation deduplication cache. This contract does not establish
target-filesystem power-loss durability.

The diagnostics status response issues a session-bound opaque export ID. Its
export route re-fetches and revalidates the redacted status projection, expires
with the session-bound lease, and never serializes credentials or dialing
secrets. Repeated diagnostics refreshes retain the current unexpired ID and
extend its lease, so polling cannot invalidate an export action already rendered
by the browser.

`POST /diagnostics/tests` is a non-mutating opcode 7 query protected by the same
admin, Origin, CSRF, and idempotency boundaries. It returns 200 once the daemon
ran the bounded query, including when hardware checks are `unavailable` or
`not_ready`. Its fixed, duplicate-rejecting backend schema contains an overall
state and the five state-only checks `configuration`, `sip_control`,
`media_readiness`, `tls_profile_policy`, and `renderer_truth`; it accepts no
paths, credentials, identifiers, or arbitrary diagnostic detail. Renderer truth
is `unavailable` until a dedicated runtime health interface exists, and
media/overall hardware readiness never claim a pass from synthetic execution.
`GET /diagnostics` remains a separately shaped opcode 1 status projection.

Video, audio-mute, keyframe, and layout controls are live opcode-5 operations
against an established committed media session. The Zoom layout action emits the
official SIP Video Interop `1`, then `1` RFC 4733 sequence. Typed LSZ1
originate, DTMF, hangup, media-control, credential-update, and event-snapshot
routes remain separate daemon operations; a successful gateway exchange and
local proxy registration are not provider-issued credential, public Zoom, SRTP,
or hardware acceptance.

The fixed 0600 `gateway.conf` policy is strict JSON and requires
`allowed_origin`, `control_socket_path`, `account_store_path`,
`expected_sipd_uid`, `preview_enabled`, `preview_rtsp_ipv4`, and
`preview_rtsp_port`; it is parsed from a verified descriptor without argv or
environment secrets. `allowed_origin` is either `device` or one exact HTTPS
origin; missing or malformed server address/port metadata is rejected only for
the `device` policy. An optional `control_timeout_milliseconds` may reduce the
fixed two-second maximum. An optional `bootstrap_code` enables first-account
bootstrap (below).

One monotonic end-to-end deadline covers nonblocking connect, complete send, and
complete reply; stalled, partial, trailing, or truncated LSZ1 traffic closes the
socket and becomes `503 BACKEND_UNAVAILABLE`. Descriptor-walked no-symlink
ancestors and final files are checked before policy/account reads. The Unix
control socket has the same safe parent/final validation and its connected peer
must report the configured sipd UID through `SO_PEERCRED` or `getpeereid`. LSZ1
replies are duplicate-rejecting JSON with an opcode-specific response allowlist,
then compactly reserialized before they cross the HTTPS boundary.

The account/bootstrap, safe-directory, and safe recent-reference store uses a
0600 `openat` temporary file, file fsync, `renameat`, and directory fsync.
Sessions, CSRF material, and diagnostics export IDs intentionally remain
memory-only. The bounded v3 store migrates v1/v2 account data without inventing
directory or recent entries.

The store distinguishes failure before `renameat` from a committed rename whose
parent-directory durability is uncertain. Callers restore their in-memory
snapshot only for the pre-commit result; after a successful rename they retain
the visible state and never report that the write did not occur. On Darwin,
documented `EINVAL` or `ENOTSUP` directory-sync capability results are accepted
after `F_FULLFSYNC` when available (then file `fsync`).

The optional FastCGI 2.4.7 adapter and nginx 1.31.4 profile never download
third-party sources. The LSZ1 client reuses the daemon's public
`aula_sipd/control_protocol.h` directly for the magic, version, opcode enum,
header size, and frame flags; a gateway-local `GATEWAY_LSZ1_MAX_PAYLOAD`
enforces the gateway's own tighter payload bound (statically asserted against
the daemon's wire limit) over network-order flags/request ID/length and bounded
JSON. These source contracts do not establish a guest deployment or live-device
result.

For the [TI8168 media board](../../../docs/reference/ti8168-board.md),
`config/build-gateway-arm.sh` accepts only the explicit reviewed ARM sysroot,
cross-prefix, and an existing output directory. It links the pinned Jansson,
OpenSSL, and FastCGI static archives and refuses to read or write beneath the
repository evidence corpus. Generated output must resolve strictly beneath the
canonical repository `.work` directory.

Build the optional worker with
`make console-fastcgi FCGI_PREFIX=/reviewed/native/fcgi` from the repository
root.

## First-account bootstrap

`POST /zoom/api/v1/auth/bootstrap` creates the first (admin) account and is
available only while no account exists and the `gateway.conf` policy carries
`bootstrap_code`. The key is optional: when it is absent, or once an account
exists, bootstrap answers `409 BOOTSTRAP_DISABLED`. The value must be a JSON
string of at least 16 and at most 128 bytes; any other type or length makes the
whole policy fail to load.

It is a shared secret, so keep `gateway.conf` at 0600. It is not in
`config/aula-console.example.conf` because that file is strict JSON and a real
code must not be committed. Add it by hand, for example
`"bootstrap_code": "replace-with-a-long-random-string"`.

The request body is exactly `{"username", "password", "bootstrap_code"}`; the
Origin must match, the attempt consumes the same account, source and global
login budgets, and the code is compared in constant time. A wrong code returns
`403 BOOTSTRAP_INVALID`. On success (`201`) the account is stored as an admin,
the code is cleared from memory, bootstrap is disabled, and the operator should
remove `bootstrap_code` from `gateway.conf`. The route does not itself open a
session; sign in afterwards through `/auth/login`.

## Request limits and time

Request bodies are limited to 1 KiB: nginx answers larger bodies with `413`
before they reach the gateway, whose FastCGI buffer is the same size. Request
time (`aula_gateway_request.now`) comes from a monotonic clock
(`aula_gateway_clock_seconds`), so session expiry, login budgets and preview
leases are not disturbed when the device's wall clock is set or steps backwards.
nginx also limits each source address to 16 concurrent connections and closes
clients that send headers slower than 5 seconds. Connections that have sent no
request header yet are not counted against that limit.

## Request log

Every request handled by `aula_gateway_handle` writes one line to standard error
(the service log on the device), for example:

```text
aula-gateway: request method=POST route=/zoom/api/v1/auth/login status=401 code=AUTH_INVALID client=192.0.2.10 ms=412
```

Lines never contain request bodies, cookies, CSRF tokens, idempotency keys,
usernames, query strings, or diagnostics export identifiers, and
request-supplied text is reduced to a fixed character set so it cannot split or
forge a line. `client` is the nginx-supplied address. Requests the FastCGI adapter rejects before the gateway
sees them (oversized or malformed requests) are not logged here. A preview
request writes its line when the stream starts or is refused.

Volume is bounded per minute by three budgets: 30 lines for refused or failed
requests, 12 lines (about one polling console tab) for successful reads, and 120
lines for successful state-changing requests, so neither console polling nor a
flood of refused requests can hide an admin action. The first line written in
the next minute reports how many lines were suppressed.

## Device companion routes

`GET /zoom/api/v1/device/status` requires a viewer session and exchanges a
bounded revision-1 message with the privileged device companion. This runs in
the read lane, independently of SIPD mutations, and rechecks the console session
before releasing the result. The response exposes only recording/streaming
activity enums; unavailable transport returns `DEVICE_UNAVAILABLE` (503).

Optional policy keys `device_socket_path` and `expected_device_uid` default to
`/run/aula-device/control.sock` and root (UID 0). A custom socket retains the
same descriptor-walked ancestor, socket ownership, and connected-peer checks.

Non-root `expected_device_uid` is rejected unless the strict JSON boolean
`development_device_provider` is explicitly `true`. Development mode prints a
`WARNING: gateway DEVELOPMENT device provider enabled` line with the expected
UID on successful configuration. Keep it disabled in deployed policies. The
override applies to all device-client routes, including credential requests; the
synthetic provider implements only revision-1 status, so credential and
maintenance requests remain unavailable against it.

For a developer-host provider, create the socket through an external launcher
under a canonical, private directory such as the checkout's `.work/run/`
(without symlink ancestors, and with no group/world-writable ancestors). Use its
absolute path in policy and set the developer's numeric UID explicitly alongside
`development_device_provider: true`. `/tmp` and `/private/tmp` are deliberately
unsuitable socket locations: the device client rejects writable ancestors. Pass
the launcher's listening Unix stream fd to `aula-emulator serve-device --fd 3`;
the emulator never binds or removes paths. The companion server and its
root-only device deployment are unchanged.

The gateway links only the client half of the device protocol
(`device/client.c`, transport, wire framing, strict projected-status validation,
and credential *schema* validation). The companion's serving loop and its
persistent credential store (`device/server.c`, `device/credentials_store.c`)
link only into `aula-device-control`; see the
[companion contract](../device/README.md).

`GET /zoom/api/v1/library` and `/zoom/api/v1/schedule` require viewer access.
`GET /zoom/api/v1/device/settings` and `/zoom/api/v1/maintenance` require admin
access. These four workflows return `CAPABILITY_UNAVAILABLE` (501). They are
explicitly unimplemented, not empty collections. No OEM mutation route or raw
proxy is registered. See the [companion contract](../device/README.md).

`GET /zoom/api/v1/device/credentials` requires admin and projects only
credential presence, revision, and connection state. `PUT` requires admin, exact
Origin, CSRF, and an idempotency key, and accepts username, password, and the
revision read before editing. The companion persists credentials and bounded
deduplication receipts atomically. Stale revisions and conflicting operation
keys return 409; uncertain persistence returns 503 without an automatic retry.
Session validation runs before companion admission and after I/O. Credential
request copies are cleansed, and neither credentials nor OEM cookies appear in
responses.
