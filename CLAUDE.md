# E-Ink Picture Frame

Custom firmware + backend for Seeed Studio XIAO ePaper Display boards driving
e-ink displays, replacing Seeed's SenseCraft HMI web app with our own direct
API. Two boards are supported:

- **EE02**: ESP32-S3, drives a 13.3" Spectra 6 (6-color) display via dual
  UC8179 controllers.
- **EE04**: a second board, drives a 7.3" Six-Color 800×480 panel via a
  single ED2208 controller. **Deprecated (2026-12)**, along with
  `133c02-7in09` below: CI no longer builds or releases either (last release
  v0.5.7; `DEPRECATED_FIRMWARE_BOARDS` in `lib/github-release.ts`), and
  uploads no longer render an EE04 image variant (`DEPRECATED_IMAGE_BOARDS` /
  `RENDERED_BOARD_IDS` in `lib/media-constants.ts`). The source and
  PlatformIO environments stay for local builds. An EE04 frame keeps rotating
  through the photos that still have its variant: rotation only offers a frame
  images with a variant for its board (`lib/rotation.ts`). Any re-render or
  key rotation of an image drops its EE04 variant, since a variant left behind
  across a key rotation couldn't be decrypted. A rotated bucket, or one with
  no EE04 variants left, leaves that frame on the "no images" screen.

Two more **experimental, hardware-unverified** targets drive Good Display's
7.09" GDEB0709E01 (1200x1600 portrait Spectra 6, dual controller) from one
driver, `firmware/src/gdeb0709/`, selected by `TARGET_*` flag:
`133c02-7in09` (Good Display ESP32-133C02 dev kit, no battery circuit;
temporary bring-up, now deprecated - see EE04 above) and `ee02-7in09` (the same panel on the EE02 carrier, the
intended end state). Init values are Good Display's own GDEB0709E01 demo, not
the 13.3" ones; see `GDEB0709E01-COMPATIBILITY.md`. The Worker treats them as
one image board, `ee02-7in09` (`needsRotation: false`); `133c02-7in09` is an
alias (`IMAGE_BOARD_ALIASES`/`resolveImageBoard()` in
`lib/media-constants.ts`) so uploads render one extra variant, not two, while
each still has its own OTA asset. Images uploaded before this board existed
have no `ee02-7in09` variant, so rotation skips them on these devices until
they're re-rendered.

Reference docs:
- Seeed EE02 getting-started: https://wiki.seeedstudio.com/getting_started_with_ee02/
- Seeed EE04 battery ADC circuit: https://wiki.seeedstudio.com/epaper_ee04/
- Seeed GFX library (cloned at `~/Seeed_GFX`): official T133A01 driver our
  init sequences were checked against (`BOARD_SCREEN_COMBO 510`,
  `USE_XIAO_EPAPER_DISPLAY_BOARD_EE02`)
- Display driver ported from: https://github.com/acegallagher/esphome-bigink
  (also has the 13.3" Spectra 6 datasheet)
- 13.3" datasheet: `13_3_E6_eInk_Display_module_Datasheet.pdf` (in that repo)

There is no local Python server anymore — an early Flask prototype
(`image_server.py`) has been removed. All storage, rotation, scheduling, and
device management live in the Cloudflare Worker (`worker/`). Don't reintroduce
a Python server; new backend behavior belongs in `worker/src/`.

## Architecture

```
[Cloudflare Worker]              [ESP32 Board]
worker/ (Hono + D1 + KV)          Arduino Firmware
      │                                │
      │ GET /image_packed              │
      │◄──────────────────────────────│ (wake from deep sleep)
      │ Returns encrypted 4bpp binary  │
      │──────────────────────────────►│ Display image, deep sleep
```

Device wakes on a timer -> connects WiFi -> HMAC-authenticated request to the
Worker -> decrypts + displays image -> sleeps. The Worker rotates through each
device's assigned image bucket(s).

## Repo Layout

- `firmware/` - one PlatformIO project, three environments: `ee02-13in3`,
  `ee04-7in3` (full product firmware, sharing logic via `lib/common/`), and
  `ee04-7in3-bringup` (EE04 standalone display-driver smoke test, no
  WiFi/BLE/OTA — never shipped as a release). Each environment's
  `build_src_filter` compiles only its `src/<board>/`; `lib/common/` is
  shared by all.
  - `lib/common/device_app.h` - shared app logic (WiFi, HMAC signing,
    `/device_config` sync, image fetch/decrypt, OTA, schedule math, sleep),
    templated on each board's `Display` type
  - `lib/common/config_manager.*` - NVS-persisted config (WiFi creds, server
    endpoint, schedule)
  - `lib/common/ble_provisioning.*` - BLE GATT provisioning (NimBLE)
  - `lib/common/ota_health.*` - bootloader-rollback + crash-report safety net
  - `lib/common/eink_text_display.h` - shared bitmap-font text rendering +
    4bpp buffer access, used by both boards' display drivers (CRTP)
  - `lib/common/tinfl.*` - inflate-only DEFLATE decoder (from miniz)
  - `lib/common/version.h` - one `FIRMWARE_VERSION` shared by every board
  - `src/ee02/`, `src/ee04/` - per-board `config.h` (pins/`BOARD_ID`),
    `display.h/.cpp` (driver), `main.cpp` (wiring + `setup()`/`loop()`)
  - `simulator/` - native Mac build of the real firmware (SDL2 window),
    targets local `wrangler dev`; see `simulator/README.md`
- `worker/` - Cloudflare Worker (Hono + D1 + KV): device registry, buckets,
  rotation, schedules, firmware catalog, crash reports, admin UI,
  provisioning UI. `worker/openapi.yaml` has the full API;
  `worker/src/index.ts` registers routes.

## Display Hardware (EE02)

Dual UC8179 controllers, master/slave, sharing CLK/MOSI:

| Signal | GPIO | Notes |
|---|---|---|
| CS Master | 44 | rows 0-599 |
| CS Slave | 41 | rows 600-1199 |
| CLK | 7 | shared |
| MOSI | 9 | shared |
| DC | 10 | |
| Reset | 38 | |
| Busy | 4 | HIGH = busy |
| Power | 43 | |
| Battery ADC | 1 (A0) | via voltage divider |
| ADC Enable | 6 (A5) | HIGH to enable divider, LOW to save power |

Buttons are GPIO2/3/5 (not GPIO1, despite earlier assumptions). Power: the
panel rail (GPIO43) is switched on only inside `refresh()` (`powerUp()`), and
cut with the control pins released to inputs right after (`powerDown()`), so
it's off through WiFi and the download; `begin()` only allocates the buffer.
`enterDeepSleep()` latches GPIO43 and the divider enable (GPIO6) LOW with
`gpio_hold_en` + `gpio_deep_sleep_hold_en` - without that a sleeping pad
floats - and every board's `setup()` calls `releaseSleepHolds()` before
touching them (a held pad ignores writes; forget it and the panel never
powers). `gpio_deep_sleep_hold_en` holds *every* digital pad, so with the
rail cut `enterDeepSleep()` also releases the panel's CS/DC/RESET/SPI pins to
inputs (a line held HIGH into an unpowered panel back-feeds it). Field battery
history showed sleep using ~half the battery before this; unconfirmed on a
meter. `/device_config` and `/image_packed` share one `HTTPClient` + TLS
client (`sharedHttpClient()`/`sharedSecureClient()`) so keep-alive can reuse
the connection - both must be long-lived because `~HTTPClient()` stop()s its
client; whether Cloudflare actually keeps it open is unverified on hardware
(check the serial log for "reusing connection" at debug level). Crash reports
and OTA close it first (EE04 can't afford two TLS sessions). Frame buffer:
4 bits/pixel (2px/byte), 960,000 bytes total; transposed during transfer
(buffer columns -> output rows). Battery scaling factor 7.16 (from EE04
reference); typical LiPo range 3.0V (empty) - 4.2V (full); above 4.2V means
USB power.

**Color palette:** Black `0x00`, White `0x01`, Yellow `0x02`, Red `0x03`,
Blue `0x05`, Green `0x06`.

## Runtime Configuration (BLE)

WiFi credentials and server settings are provisioned over Bluetooth LE, not
flashed in — there's no on-device HTTP config server. Hold Button 1 (GPIO2)
at boot, or just power on an unprovisioned device (empty SSID auto-enters
config mode); device advertises as `EInk-Setup`. The out-of-box screen
(`lib/common/setup_screen.h`, shared by all boards) is a welcome card with a
rainbow "Welcome" (one band per ink, from each board's `main.cpp`), and a
decorative QR for `eink.matthewc.dev/provision` (round dots, rounded blue
finders, red heart in a cleared centre, corners trimmed - spending the spare
ECC-H capacity on looks); the matrix is precomputed into
`lib/common/setup_qr.h` by `firmware/tools/gen_setup_qr.mjs` (rerun it if the
URL changes) so no encoder runs on-device. Text uses scalable
signed-distance-field glyphs (`lib/common/setup_font.h`, drawn by
`setup_font_render.h`): Quicksand Bold for words, DM Mono for the URL and
device id, both SIL OFL (licences and pinned `.ttf` files in
`firmware/tools/fonts/`). `tools/gen_setup_font.py` (Pillow + numpy) emits
only the glyphs listed in its `SCREEN_TEXT` - **new wording or a changed URL
must be added there and the script rerun**, or those letters are skipped
(the script fails if `setup_qr.h`'s URL has a character it lacks). The glyph
data is `constexpr`, so it lands in flash (about +126 KB), not EE04's tight
RAM. After changing the look, render
the screen on the host (any `Display` with `setPixel`/`setPixelPortrait`
works) for 1200x1600 portrait, 1200x1600 native and 480x800 portrait, and run
`tools/verify_setup_qr.mjs` (jsQR) to prove it still decodes. From Chrome/Edge (desktop or
Android — Web Bluetooth isn't in Safari/iOS), open the Worker's `/provision`
page and connect. Exchanges WiFi SSID/password, server host/port/HTTPS flag,
image path, refresh interval, active hours, and a fixed UTC offset (no DST
awareness; the UIs pick a named timezone via `client/timezones.ts` and store only its
current offset) as JSON over a custom GATT service
(schema in `ble_provisioning.h`; browser side in `worker/src/provision-ui.ts`).
Characteristics are unencrypted — Web Bluetooth can't trigger BLE bonding —
so the WiFi password crosses the air in the clear during the brief
provisioning window. Stored in NVS; survives reboots and OTA.

## Building and Flashing

```bash
cd firmware
pio run -e ee02-13in3 -t upload   # or ee04-7in3
```
A fresh flash has no WiFi credentials and boots straight into config mode —
provision over BLE as above.

## Running the Worker

```bash
cd worker && npm install
# wire D1/KV resource ids into wrangler.toml (see repo README)
npm run db:migrate:remote && npm run deploy   # or `npm run dev` for local wrangler dev
```

**Device-facing endpoints** (all require `X-Device-MAC` +
HMAC `X-Device-Nonce`/`X-Device-Signature`, see
`worker/src/lib/device-signature.ts` — not the admin API key):

| Endpoint | Purpose |
|---|---|
| `GET /image_packed` | encrypted 4bpp image (advances rotation) |
| `GET /hash` | change-detection hash |
| `GET /device_config` | resolved schedule/firmware target, epoch time, wrapped bucket keys |
| `GET /firmware_bin` | OTA binary download |
| `POST /crash_report` | crash/rollback reporting |

**Response authentication** (`lib/response-signature.ts`). Firmware before
0.5.8 doesn't validate certificates (see **TLS certificate validation** below),
so a network attacker could otherwise rewrite what the Worker says; for 0.5.8+
it's defence in depth. For a *registered* device the Worker HMACs (device secret, bound
to the request's own nonce) the exact `/device_config` body
(`X-Response-Signature`) and the `/image_packed` headers
(device id, bucket, key version, encoding, image hash, length, `X-Body-Kind`
`enc`/`plain`, and for plaintext screens the body's SHA-256). The firmware
(`verifyConfigResponse`/`verifyImageResponse`) refuses an unsigned or
mismatching response *before* acting on it, so config, schedule, firmware
offers, bucket keys and the "plaintext, no GCM tag" decision can't be forged
or have `X-Bucket-Id` stripped to smuggle a body past the tag check. An
unsigned `/device_config` is also rejected when the answer would be
"unregistered" (counted like a 401): a frame removed from its account keeps its
last image, then after 3 wakes drops into config mode (welcome screen + BLE) and
must be re-claimed through `/provision` — it no longer self-demotes to the
"scan to register" QR on the first wake (covered by the e2e suite). Not covered: an
*unregistered* frame (no secret server-side yet; it only ever shows the
registration QR and uses just the clock), 304s, and the moment of claiming,
when the secret is sent over the same TLS - unvalidated before 0.5.8, which
certificate validation closes. Older firmware ignores the new
headers, so the Worker stays compatible with 0.5.4 devices.

**TLS certificate validation** (0.5.8+; `beginRequest()`/`caBundle()` in
`device_app.h`). Every HTTPS request validates the chain and hostname against a
root-CA bundle embedded in flash (`firmware/certs/ca_bundle.bin`, ~52 KB, via
`board_build.embed_files`), built by `firmware/tools/gen_ca_bundle.mjs` from
Mozilla's list (`certs/cacert.pem`, from curl.se) plus `certs/extra/`. The
core's check (`esp_crt_bundle.c`) only looks up the *issuer of the last
certificate the server sends*, so a dropped root can still be load-bearing:
Cloudflare serves leaf -> WE1 -> GTS Root R4 **cross-signed by GlobalSign Root
CA (R1)**, R1 left Mozilla's list, and the stock bundle refuses our own server.
`certs/extra/globalsign-root-ca-r1.pem` (from macOS's system roots, SHA-256
`EB:D4:10:40...1C:99`) fixes that. **After any bundle refresh run
`node tools/gen_ca_bundle.mjs check [host]`** - it fetches the chain the frame
is served (TLS 1.2, ECDHE) and repeats the ESP32's lookup; it must print OK.
Dates aren't checked (mbedtls built without `MBEDTLS_HAVE_TIME_DATE`; the frame
has no clock until `/device_config`). Not leaf/root pinning: Cloudflare rotates
edge certs and may switch CA. **Risk:** if the served chain ever ends at an
issuer not in a frame's bundle, a 0.5.8 frame can't check in and so can't be
updated - only USB recovers it. Refresh the bundle in releases now and then.
**Fallback** (0.5.9+, `lib/common/tls_fallback.h`): a *claimed* frame whose
`/device_config` has failed the certificate check (mbedtls X509 errors only,
not WiFi/DNS/timeouts) on >= 3 consecutive wakes spanning >= 3 days of sleep
(NVS `tls_fail_n`/`tls_fail_s`; each sleep's length rides in `RtcState`, a
power loss adds nothing) retries that wake without the check
(`tlsUnverifiedThisWake()`, used by every later request that wake) and sends
`X-TLS-Fallback: 1`. Every wake still tries verified first, so it heals by
itself; any verified round trip clears the counters. Never for an unclaimed
frame: claiming and the first key report are what the check protects, while a
claimed frame's responses are HMAC-signed, firmware ECDSA-signed and photos
E2E-encrypted, so the downgrade exposes only request metadata. Worker:
`0036_tls_fallback.sql` - `devices.tls_fallback` (overwritten every
check-in), `tls_fallback_since`, and one owner email per 7 days
(`lib/tls-fallback-email.ts`, crash-email rules); `/admin` shows a yellow
"unverified TLS" pill. A frame in fallback usually means the bundle needs a
refresh. e2e: `SIM_TLS=ok|cert_fail` (stubs/HTTPClient.h) emulates https over
local http and fails checked requests; `SIM_PREV_SLEEP_S` fakes the previous
sleep's length, since the simulator's RTC memory doesn't survive between runs.
While unverified, a 401 or unsigned `/device_config` is never counted toward
the 3-strikes "removed from account" reset (`recordAuthFailure`) - anyone on
the path could otherwise send a claimed frame back to config mode with its
secret on BLE; a really-removed frame waits until it can verify again. (The
simulator Makefile now rebuilds on `lib/common/*.h` changes - it used to
silently test a stale binary after a header-only edit.)
Migrate before pushing (`npm run db:migrate:remote`).
A server whose chain doesn't end at a public root (self-signed self-hosting)
is refused (until the fallback kicks in for a claimed frame); the simulator
uses libcurl's own TLS, so the certificate check itself never runs there. A newly-updated frame that can't validate rolls
back to the previous firmware after 3 wakes (`OtaHealth`), and is offered the
release again (no failed-version skip), so watch for repeated `rolled_back`
reports.

Firmware also sends `X-Battery-Voltage`, `X-Device-Board` (selects firmware
target/image variant), and `X-Device-Sharing-Public-Key` (P-256, base64).

## Multi-Device / Buckets

Devices are identified by MAC and assigned to **buckets** (named image
collections; `worker/src/lib/rotation.ts`, `buckets`/`device_buckets`
tables). An unregistered MAC gets a "scan to register" QR code
(`worker/src/lib/qr-registration.ts`) — never a shared/default fallback. Claim
via `/admin?claim=<mac>`; each device tracks its own rotation state. Buckets
can be shared across accounts via invite link
(`POST /admin/buckets/{id}/invite`). MAC and admin device list both show a
device's MAC for registration.

A bucket is never board-scoped. Instead, every image gets a packed+thumbnail
variant per rendered board (`RENDERED_BOARD_IDS`: `ee02-13in3`/`ee02-7in09` - see `lib/media-constants.ts`'s
`BoardGeometry`, `migrations/0019_image_board_variants.sql`'s `image_variants`
table), generated automatically on every upload
(`worker/src/client/admin.ts`'s `processAndUploadImage`/`reencryptOneImage` loop over
both boards from the same crop). Any device subscribed to a bucket is served
whichever variant matches its own `X-Device-Board`
(`lib/image-store.ts`'s `getImageVariant`), so one bucket happily mixes EE02
and EE04 devices. An image with no variant for a device's board (it
predates that board, or the board is deprecated) isn't in that device's
rotation at all (`loadImagesForKey` filters on `image_variants`, using the
board in `devices.board`). Only if a device has no such image left does it
get the "no images assigned" QR; `/image_packed` keeps that QR as a fallback
rather than ever streaming a wrong-sized buffer.

**Date-bound buckets** (`0037_bucket_date_windows.sql`, `lib/date-windows.ts`):
a bucket may carry up to 12 yearly-recurring, inclusive month/day windows
(`buckets.date_windows`, JSON, validated server-side; NULL = shown all year),
e.g. Dec 24 – Dec 26, all of November, or Dec 31 – Jan 1 (a start after the
end wraps the year). No year and no length cap; Feb 29 is just a month/day pair.
Per bucket, `buckets.date_takeover` (default 0; ignored without windows)
picks what an active window does. Set by the bucket's **owner** (like rename)
via `PATCH /admin/buckets/:id` `date_windows` (`[]`/null clears) /
`date_takeover`, which busts every subscribed frame's rotation snapshot.
Rules, in `rotation.ts`'s `effectivePool`: outside all its windows a
date-bound bucket offers nothing. If an active *takeover* bucket has an image
for the frame's board, the frame draws only from its active takeover buckets
(several share; normal and mix-in buckets pause). Otherwise it draws from its
normal buckets plus its active *mix-in* buckets, which join with the usual
weighting/alternation rules - so an empty takeover bucket falls back, never to
"no images". "Today" is the frame's local date from its schedule override's
`timezone_offset_minutes`, else UTC (`deviceLocalDate`; a BLE-only schedule
isn't reported, so those frames use UTC); `rotationDate` skips that lookup when
none of the frame's buckets has windows. The snapshot caches windows and
takeover ids *unfiltered* and the filter runs at pick time
(`peekPendingImage(..., today)`), because the KV snapshot has no TTL; recency
window, seed and bucket alternation all use the filtered pool. Worth knowing: a
frame subscribed only to date-bound buckets shows "no images" off-season, and an
owner's settings also apply to collaborators' and public subscribers' frames.
`/admin` shows a pill per window ("· takes over" when set; green "showing now"
by the *browser's* date) and an owner-only "Show on dates" editor with the
takeover checkbox. **Deploy note:** run `npm run db:migrate:remote` *before*
pushing - the rotation query reads the new columns.

## Encrypted Image Buckets

Every image (raw/packed/thumbnail) is AES-256-GCM encrypted **client-side**
before upload — the Worker stores/serves ciphertext only and cannot decrypt
it. The full ingest pipeline (decode, EXIF-correct, crop/resize, dither, pack,
hash) runs in the browser (`worker/src/client/decode.ts`, `thumbnail.ts`,
reusing `worker/src/lib/dither.ts`/`palette.ts`, which stayed server-side only
because the QR-registration screen also needs them).

**Threat model:** defends against passive/infrastructure access (a KV/D1
dump, backup leak, an operator reading storage directly) — not against a
malicious operator shipping modified client JS to a target's browser (that JS
does the actual encrypting/decrypting; SRI doesn't help since the same Worker
serves both the HTML and the JS). What's in place is *detection*, not
prevention: `worker/scripts/record-dist-hashes.mjs` (wired into `predeploy`)
hashes the built bundles and writes `public/static/build-info.json` so the
live site self-reports what it's serving. Real deploys run via Cloudflare
Workers Builds (git-connected — push triggers a build in Cloudflare's own
ephemeral container, checked out fresh from that commit), so the record of
truth is Cloudflare's own retained per-deployment build log — the script
prints a clearly-labeled `INTEGRITY-RECORD ...` line specifically so it lands
there, immutably tied to the commit that produced it. It also appends the
same line to `worker/dist-hashes.log` (git-tracked), but that only means
anything for a local/manual `npm run deploy` — a write to it inside Workers
Builds' ephemeral container vanishes with the container, commits nothing.
Either way: reproduce a build from its claimed commit and a hash mismatch is
a contradiction anyone can catch; a `-dirty` commit suffix means the entry
is unverifiable.

**Crypto** (`worker/src/client/crypto.ts`): each bucket has its own random
AES-256-GCM key (`nonce(12) || ciphertext || tag(16)` per blob), generated
client-side and never uploaded raw. Every principal (user or device) has a
P-256 keypair; wrapping a bucket key for a principal is hand-rolled ECIES
(ephemeral P-256 -> ECDH -> HKDF-SHA256 -> AES-256-GCM), domain-separated by
HKDF `info` string per purpose. `bucket_keys` (D1) holds one wrapped copy per
`(bucket_id, principal_type, principal_id, key_version)`.

A user's sharing keypair is protected by their passkey's WebAuthn PRF
extension (`users.sharing_public_key`, `credentials.wrapped_sharing_key` —
per-credential, since PRF output is scoped to the credential). No usable PRF
result falls back to keeping the keypair in that browser's IndexedDB only
(`worker/src/client/keystore.ts`) — bucket access then works only from that
browser. This IndexedDB cache is written on every successful PRF recovery,
not just the no-PRF path, trading broader convenience for a bigger exposure
window if that browser's storage is read. A synced passkey (iCloud Keychain,
Google Password Manager) recovers the same key on a second browser, when PRF
comes through — it often doesn't over hybrid/QR cross-device auth. If a
ceremony can't recover an *already-established* server identity, the client
now throws rather than silently minting a new, unrecognized keypair; it only
auto-generates when the server has no identity yet.

A locked browser shows a "This browser isn't unlocked yet" banner
(`renderLockedBanner`) with two ways out:
- **Per-browser wraps** (`0030_credential_wraps.sql`, `lib/credential-wraps.ts`):
  a synced passkey (iCloud Keychain) is one credential used from many
  browsers, and the PRF output it returns can differ between them (even
  between `create()` and `get()`). So a credential holds *several* wraps of
  the sharing key (`credential_wraps`), one per distinct PRF output, and
  nothing ever overwrites another's. At login the client trial-decrypts the
  credential's wraps; only if none open (and this browser holds the key, from
  its cache or a recovery code) does it *append* its own via
  `PUT /admin/me/sharing-key/repair`. The old single-slot overwrite is why
  using the recovery code in one browser locked out the other: the next
  passkey login there "repaired" the shared slot to its own PRF output.
  Capped at 8 wraps per credential, evicting the oldest. After a recovery-code
  unlock a persistent banner ("Set up your passkey on this browser"; flag in localStorage until
  done) offers the one passkey prompt that enrolls that browser. It has to be a button the user taps, not
  a `confirm()` plus an automatic prompt: Safari refuses WebAuthn without a fresh tap, which silently left
  iPhones unenrolled. The locked banner's Details say what the browser had to work with (PRF result,
  wraps on file, cached key) since a phone has no console. The legacy
  `credentials.wrapped_sharing_key/wrap_nonce` columns are unused.
  **Deploy note:** Workers Builds runs plain `wrangler deploy`, which does not
  apply D1 migrations - run `npm run db:migrate:remote` *before* pushing a
  change that depends on a new table.
- **Recovery code** (`0025_recovery_code.sql`): 160 random bits shown as
  `RC1-XXXX-…` (Crockford base32, `client/crypto.ts`). It wraps the sharing
  private key into `users.recovery_wrapped_sharing_key` and can only be
  created from an unlocked browser (Account card, plus a dismissible nudge).
  The server can't create one, so existing accounts get a code only when
  their owner makes one. Pasting it unlocks any browser without PRF.
Both endpoints that overwrite a wrap require proof that the caller holds the
sharing private key, not just a session token: ECDH against a single-use
server key from `POST /admin/me/sharing-key/challenge`, HMAC over purpose +
challenge id (`lib/sharing-key-proof.ts`).

Sharing a bucket: the invite link carries the raw key in a `#key=` URL
fragment (never sent to the server/logs); the invitee's browser reads it,
re-wraps a durable copy for their own key, then drops the fragment.

**Firmware side** (`device_app.h`): generates a P-256 keypair on first boot,
persists it via `ConfigManager`, reports the public half via
`X-Device-Sharing-Public-Key`. `syncRemoteConfigAndTime()` unwraps bucket
keys fresh each wake (ECDH+HKDF) into `RunState`. `/image_packed` streams
straight into the display buffer and decrypts/inflates in place — `display.
refresh()` is only called after the GCM tag verifies, so a tampered or
incomplete download is never shown.

Two mbedtls gotchas found by building this, not from docs:
- Stock ESP32 Arduino mbedtls declares `mbedtls_hkdf()` but doesn't link it —
  `device_app.h` hand-rolls RFC 5869 from `mbedtls_md`'s HMAC instead.
- Simulator's mbedtls stubs (`simulator/stubs/mbedtls/{ecp,ecdh,gcm}.h`) must
  be `#include`d before `<ArduinoJson.h>` — `MacTypes.h`'s global `Ptr`
  typedef collides with ArduinoJson's `using namespace ArduinoJson;`.

**Bucket-key rotation** (`0016_bucket_key_rotation.sql`): owner-triggered from
`/admin` — new key, every blob re-encrypted, re-wrapped for currently
authorized principals, old-version `bucket_keys` rows deleted (the actual
revocation). Client-driven (Worker can't decrypt): `POST /admin/buckets/:id/
rotate/start` -> per-image `.../reencrypt-image/:imageId` (resumable via
`.../rotate/status`) -> `.../finalize`. Expensive — a full re-download/
re-upload of every image — and the UI says so.

**Packed-blob compression** (`0017_packed_encoding.sql`): client deflates the
packed buffer before encrypting when it clears a savings threshold
(`worker/src/client/compress.ts`; `images.packed_encoding`, echoed via
`X-Packed-Encoding`). Firmware inflates via `tinfl` (miniz's inflate-only
extract) in small streaming chunks straight into the display buffer,
alongside GCM decryption. EE04 static RAM is ~78% used after this feature —
tight, worth watching before adding more.

**Collaborators, invites and removal.** Removing someone from a bucket
(`routes/admin/buckets.ts`) deletes their share and wrap, *and* their devices'
assignments and wraps for that bucket, and every outstanding invite link for it
(the removed person could otherwise rejoin from the link they already hold, and
the key in the link's `#key=` fragment is the *old* key anyway). Finalizing a
key rotation requires wraps only for the **owner's own** devices — a
collaborator's frame can't be re-wrapped by the owner's browser, so it would
otherwise wedge every rotation; those frames get re-wrapped by their own owner's
browser the next time they open `/admin` (`rewrapStaleDeviceKeys`, driven by
`bucket_wrap_versions` in `GET /admin/devices`) and **show no image from that
bucket until then**. Finalize also deletes invites (they carry the old key).
Flipping a bucket public→private removes the strangers' frames the same way.

**Device identity.** `devices.sharing_public_key` is trust-on-first-report: the
`X-Device-Sharing-Public-Key` header only fills a NULL, never replaces a value
(`lib/auth-device.ts`), so a request that merely knows the MAC and secret can't
swap in a key it controls to get bucket keys wrapped for it. Re-claiming with a
new secret (`POST /admin/devices`) resets the key and deletes the device's
wraps. **Gap:** neither claim path (QR URL, BLE INFO) carries the key, so the
first report is still trusted; real pinning needs the key delivered at claim
time (firmware + BLE change). Certificate validation (0.5.8+) stops a network
attacker from intercepting that first report; it doesn't help against someone
who already has the MAC and secret. A device secret survives resale until the new
owner re-claims it (reset flow rotates it).

**Uploads vs rotation.** `POST /admin/images/upload` takes the `key_version` the
client encrypted under and 409s (`key_version_mismatch`) if a rotation moved
it, so a blob can't land under a retired key and become undecryptable; the
client refreshes and retries once. A device holds up to 16 buckets (server cap
`MAX_BUCKETS_PER_DEVICE`; firmware `MAX_BUCKET_KEYS` is 24 slots, since two key
versions of one bucket can coexist mid-rotation).

**Known gaps:**
- No way to add a second passkey. Losing your only passkey loses every bucket
  unless you made a recovery code (the operator can't recover it either way).
  Even with a code you still need a session, and a session needs a passkey,
  so in practice the code helps on a new browser more than after a lost
  passkey.
- No ESP32 flash encryption — a stolen device's on-device private key (and
  every bucket key wrapped for it) isn't protected at rest.
- Rotating a bucket's key re-derives each board's variant from that board's
  stored **cropped source** (below), so a custom crop survives. Images
  uploaded before cropped sources existed have none and are re-cropped
  centered/no-zoom from the raw original (that crop is then stored). A board
  added later (e.g. `ee02-7in09`) with no crop of its own first borrows the
  stored crop of another board with the *same upright size* (`findCropSibling`
  in `client/admin.ts`) so the framing survives; only a board with no such
  sibling (EE04's 3:5) falls back to centered. Cosmetic,
  not a security issue.
- The upload crop UI shows one reference board's aspect ratio (EE02's
  portrait 3:4); the other board's variant is derived from the same
  `panX`/`panY`/`zoom` fractions applied to its own aspect ratio, not a
  second interactive preview — reasonable for centered content, imprecise
  for an off-center manual crop on boards with very different shapes.
- No devices have shipped yet, so encrypted buckets were a breaking change
  with no plaintext migration path. Once real devices exist, firmware must be
  OTA'd and confirmed running before any future breaking Worker change ships.

## Image Rotation

Accepted upload formats: JPEG, PNG, WebP, GIF, BMP (HEIC/HEIF depends on the
browser's `createImageBitmap` support). All processing (EXIF correction,
crop/resize, dithering, palette-packing, encryption) happens client-side at
upload time; the Worker's `/admin/images/upload` just validates and stores
ciphertext. Selection is "human random" rather than sequential
(`worker/src/lib/rotation.ts`): never twice in a row from the same bucket
while another subscribed bucket has an image to offer, and never an image
still inside a recency window of about half the collection. The bucket is
picked weighted by image count, so among eligible buckets every image has
roughly an equal chance — but no bucket weighs more than 4x the smallest
eligible one (`MAX_BUCKET_WEIGHT_RATIO`), so a 2000-photo bucket can't bury a
30-photo one (80/20, not 98.5/1.5). With
exactly two buckets the rule still forces strict alternation however
lopsided they are; weighting only matters from three buckets up. The pick is a
seeded PRNG over persisted state (`rotation_state`'s `last_returned`,
`last_bucket_id`, `recent_image_ids` — see
`migrations/0022_random_rotation.sql`), not `crypto.getRandomValues`, so
`/hash`, `/current` and the `/image_packed` that follows them all agree on
which image is next while only `/image_packed` writes state. Rotation state
is tracked per-device, and two devices sharing the same buckets are seeded
with their own MAC so they don't march in lockstep. Uploading/deleting takes
effect on the device's next `/image_packed` request, which also records what
was served.

**Cropped source** (`migrations/0028_image_cropped_source.sql`): alongside
each board's packed variant the client stores `img:cropped:<bucket>:<id>:<board>`
— an encrypted JPEG (q0.92) of the user's upright crop at that board's full
resolution, *before* enhance/dither. It's the input for any future re-render
(e.g. a color-pipeline change) or key rotation, so the user's framing is
never lost, and the dashboard thumbnail is derived from the same crop at its
true aspect (EE02 3:4 -> 120x160, EE04 3:5 -> 96x160; it used to be forced to
120x160 for both). Optional on the wire (`cropped__<board>`); a re-upload or
rotation that omits it deletes the old one, and `image_variants.cropped_bytes`
is NULL. Fetched via `GET /admin/images/:id/cropped/:board` (404 = none).

**Pipeline version** (`migrations/0029_image_pipeline_version.sql`):
`images.pipeline_version` records which `IMAGE_PIPELINE_VERSION`
(`lib/media-constants.ts`, with a history comment) produced an image's
variants; the client sends it as `pipeline_version` on upload and
reencrypt-image (absent = 1). The gallery shows a small yellow ↻ badge on
any tile below the current version (`outdatedPipelineBadge`). Bump the
constant whenever a pipeline change alters output (tone curve, palette,
dither), and every older photo gets flagged. Currently 5; everything
uploaded before cropped sources is 1, 2 is cropped sources with the old
color pipeline, 3 the tone stage + measured-ink matching, 4 the fixed
serpentine/damped dither, 5 the reworked tone stage (below). A key rotation re-renders, so it
brings images up to the rotating client's version. A bucket with outdated
photos also shows "Re-render them…" (writers only): `rerenderOutdatedImages`
re-runs the current pipeline per image from its cropped source (raw original
+ centered crop when none, downloaded only then) and posts the variants to
`POST /admin/images/:id/rerender` under the bucket's current key — raw is
untouched. It shares `renderStoredImageVariants` with rotation. The route
409s on a `key_version` that isn't current or while a rotation is in
progress. Narrow race left open: a rotation started between that check and
the KV writes could get one image overwritten with old-key blobs; rotation's
finalize doesn't detect it. Image transfers (upload, raw/cropped fetches,
rerender, reencrypt-image) count against their own per-user rate-limit
bucket, `RATE_LIMITS.adminImages` (1,200 per 150 s, vs 300 for the rest of
`/admin`; `adminRateLimitBucket` in `lib/rate-limit.ts`), since a bulk job
costs 3-4 requests per photo. If a job still hits a 429, the client waits
out `Retry-After` and continues (`withRateLimitRetry`) instead of failing.

**Color pipeline (v3)** (`lib/dither.ts`'s `enhanceAndDither`, shared by
every upload path): `lib/tone.ts`'s `prepareForPanel` analyzes each photo's
luma histogram and applies only what it needs (auto-levels capped at ~1.5x
stretch, a midtone gamma that lifts dark photos but slightly darkens
already-bright ones, a baseline S-curve on every photo with more for flat
ones), a 1.35x saturation boost (v5; v3/v4 were gentler: gamma floor 1.08,
S-curve only for flat photos, 1.2x - faces washed out pale on the 7.09"
panel in side-by-side tests), then maps every
channel linearly into the panel's measured black..white so photo-white lands
on paper-white. It then error-diffuses against the measured inks
(`PANEL_APPEARANCE`, not ideal RGB) with OKLab nearest-color, hue terms
weighted 3x (`PANEL_MATCHER`; plain OKLab drifted bright reds orange). The
ideal-RGB `PALETTE`/`nearestPaletteIndex` remain for the QR-registration
screen. The old fixed contrast-1.2-around-the-mean step is gone.

**Dithering is not user-selectable** (since v4): the upload modal has no
dither picker and tiles show no dither pill. Every path uses
`PIPELINE_DITHER` (`lib/dither.ts`): Floyd-Steinberg via the generic
`errorDiffuse`, scanned serpentine (no diagonal worms) at 85% strength
(fewer lone off-color dots on flat areas). `images.dither_algorithm` is
still written (`PIPELINE_DITHER_NAME`) but is informational only.
Comparison on synthetic scenes (2026-10): Stucki/Sierra kernels
(`DIFFUSION_KERNELS`) give a slightly more organic texture at ~1.2-1.4x the
cost, hard to tell apart at viewing size; plain blue-noise ordered
dithering badly shifts hues with these six irregular inks (would need
Yliluoma-style pattern dithering). Re-evaluate with real photos before
switching kernels.

**Display preview** (`worker/src/client/display-preview.ts`): the upload
modal's "Preview on display" toggle runs the real pipeline (same
`enhanceAndDither()` in `lib/dither.ts` the upload uses, on the same
board-oriented buffer) for the current crop/dither, then paints each palette
index in `PANEL_APPEARANCE` (`lib/palette.ts`) — what that ink looks like on
the panel (gray paper white, muted inks), the same colors the ditherer
targets — and shows it over the crop box, debounced on every crop change. Previews the reference board (EE02), whose 3:4 shape the crop
box uses. `PANEL_APPEARANCE` is epdoptimize's published, measured
`spectra6` profile (Apache-2.0, credited in the comment), not a measurement
of our own panels; calibrating on our hardware (instructions in its comment)
would make the preview exact and is the input the planned color fixes need.

**Duplicate detection** (`migrations/0020_image_content_hash.sql`): uploads
may carry a `content_hash` — a bucket-key-keyed HMAC-SHA256 over the default
board's *plaintext* packed buffer, computed client-side before
compression/encryption (`worker/src/client/crypto.ts`'s
`computeContentHash`; the existing `packed_hash` hashes ciphertext, whose
random GCM nonce makes it useless for this). The Worker rejects a duplicate
rendition with 409 naming the existing filename; the UI offers "upload
anyway" (retries with `?allow_duplicate=1`). Keying with the bucket key
means the Worker can only compare hashes within one bucket — no cross-bucket
correlation of identical photos. Bucket-key rotation recomputes every image's
hash under the new key via the reencrypt path. Trusted client metadata (the
Worker can't verify it) — a courtesy check, not a security boundary.

## Device Health Alerts

Owners get told when a frame stops checking in or its battery runs low, by
email and/or webhooks they add in `/admin`'s Alerts card
(`migrations/0025_device_alerts.sql`, `0026_notification_emails.sql`,
`routes/admin/notifications.ts`). Web Push was considered and dropped: iOS
only delivers it to sites added to the Home Screen, too much friction.

**Email** (`lib/email-alerts.ts`, `routes/email-links.ts`): Cloudflare Email
Service's `send_email` binding (`env.EMAIL`, beta), from `EMAIL_FROM` (must
be on a domain onboarded for Email Sending), linking back to
`PUBLIC_BASE_URL` (the cron has no request origin). Missing binding/sender =
feature reports unavailable, UI hides the form. The first personal contact
data in the schema, so: addresses start unverified and get nothing but a
confirmation link (24h, SHA-256-hashed token) until confirmed; the public
confirm/unsubscribe pages never act on GET (mail scanners pre-fetch links) —
a button POSTs; every alert carries RFC 8058 one-click `List-Unsubscribe`
(https only, so local http dev omits it); unsubscribe/removal deletes the
row outright. Caller-triggered sends (confirm, resend, test) share a tight
per-user limit. `wrangler dev` simulates the binding — messages are logged
with paths to their text/html bodies, nothing is sent.

**Webhooks** formats: `json` (structured,
signed `X-Eink-Signature: sha256=HMAC(signing_secret, "<X-Eink-Timestamp>.<body>")`),
`slack`, `discord` (mentions disabled), `ntfy`. URLs are https-only and
treated as secrets (Slack/Discord embed a token): the API only returns a
masked `url_preview`, and `signing_secret` is shown once at creation.

**Detection** (`lib/device-health.ts`, pure): a dead frame can't report it's
dead, so offline is inferred: no authenticated request for 24h
(`OFFLINE_AFTER_SECONDS`). Deliberately schedule-agnostic — firmware never
sleeps > 24h whatever its schedule, and a BLE-provisioned schedule isn't
reported to the Worker anyway. Edge: a device on a full 1440-minute interval
sleeps right up to that line and can alert/recover if a wake runs long. Low
battery: < 3.5V, recovers at >= 3.7V (hysteresis). The offline message uses
the last voltage to guess dead battery (< 3.6V) vs WiFi/power.

**Display faults** (`0033_display_status.sql`): firmware watches the e-paper
BUSY line after the refresh command (`lib/common/refresh_status.h`; a missing
panel never asserts BUSY, a real one holds it for ~30s) and reports
`X-Display-Status: ok|no_busy|timeout` on `/device_config` — `no_busy` = BUSY
never asserted / released in <1s (unplugged or cable loose), `timeout` = still
busy past 60s. Passive: no extra commands, no retry within a wake. Firmware
keeps a consecutive-fault counter in RTC memory and only reports a fault after
2 in a row; a failed refresh does NOT commit `lastImageHash`, so every wake
retries (that retry is also what produces the recovery report). A refresh's
status goes out on the *next* wake; with nothing recorded the header is omitted.
Config-mode screens (BLE setup) are deliberately not recorded — no network then.
Worker: `recordDeviceSeen` stores a valid header value in `devices.display_status`
(absent/unknown = unchanged, so silence is never recovery). Alerts
`display_fault` / `still_display_fault` / `display_ok` follow the offline rules
(one on the transition, weekly reminders for the first 30 days since the alert,
then monthly, via `display_next_reminder_at`; muted skipped) but are *not*
subject to the fleet-outage guard, since they come from an explicit report.
They're only evaluated while the frame is checking in (not offline: the status
is stale and the offline alert already covers it), and `display_ok` needs a
fresh `ok` report. `/admin` shows a red "display?" badge from `health.display_fault`.
The header is unsigned like `X-Battery-Voltage`, so a forger can at worst
trigger a spurious email. Firmware older than this change never sends it.
**Deploy note:** run `npm run db:migrate:remote` *before* pushing — Workers
Builds doesn't apply migrations, and the new columns are read by the hourly check.

**Critical battery** (`0034_battery_critical.sql`; firmware
`lib/common/battery_guard.h`, `battery_icon.h`): a refresh on an empty LiPo
browns the ESP32 out mid-refresh and leaves a mostly black panel, and the
brownout reboot used to refetch and refresh again (a field EE02 did it three
times in two minutes, 2.92V -> 2.78V). Now the boot ADC reading (taken before
WiFi or the panel) plus `esp_reset_reason()` decide each wake: at <= 3.25V
resting the frame latches a hold in NVS *first*, checks in with
`X-Battery-State: critical`, downloads one more image (no `known_hash`, so no
304), draws a small battery icon in the top-right corner after the GCM tag
verifies, refreshes, and from then on wakes hourly for an ADC read only (no
WiFi, no panel; e-paper holds the picture unpowered) until it reads >= 3.7V,
when it clears the latch and fetches a fresh image; a reading above 5V
(external power, which `readBatteryVoltage()` otherwise reports as "no
reading") also resumes, and entering config mode clears the hold by hand
(`clearBatteryHold`). Below 3.10V, or after a brownout reset at <= 3.40V, it
checks in but never touches the panel; a first brownout on a better cell
(3.40-3.70V) just sleeps to the next scheduled wake (no WiFi, no latch; NVS
`batt_bo` strike, cleared by any wake that completes), and a second one before
a clean wake latches. Hold wakes are taken back off
`OtaHealth`'s unconfirmed-boot count (`uncountBoot()`), so they can't trigger an
update rollback. If the
latching wake can't reach the server, or its final download fails, up to 3
hold wakes retry (NVS `batt_retry`, cleared only once the icon refresh
succeeds; the refresh only if still >= 3.10V and not after a brownout). OTA waits for >= 3.5V. WiFi is switched off before every refresh
(nothing after the download needs it; lower peak draw). Worker:
`X-Battery-State` (`ok|critical`, unsigned) lands in `devices.battery_state`,
overwritten by *every* `/device_config` (absent = NULL), so `critical` can't
outlive the silence it explains (e.g. after a rollback to older firmware);
`battery_critical` alerts once per episode (`battery_critical_alerted_at`,
cleared in `recordDeviceSeen` by any non-critical check-in), counts as low
battery whatever the voltage (a brownout can report critical at 3.6V) so
charging sends exactly one `battery_ok`, and suppresses offline
alerts/reminders while `critical` (that silence is deliberate); instead
`still_battery_critical` reminds weekly that it's waiting to be charged (shares
`next_reminder_at`, unused by offline reminders then; no schedule = a week
after the critical alert) - but only while the last
reading is >= 3.1V (`CRITICAL_HOLD_FLOOR_VOLTAGE`, = firmware's
`BATTERY_NO_REFRESH_VOLTAGE`). Below that the frame is reported like any other:
low battery, then offline after 24h of silence. A frame holding since above
3.1V checks in once more (no panel; NVS `batt_floor`, set before the attempt,
with the same 3-retry budget) when its hourly reading first drops below 3.1V,
so the Worker sees it. Either way the suppression lasts at most 14 days of
silence (`CRITICAL_HOLD_MAX_SECONDS`): the floor report can fail, and the
header is unsigned, so a forged `critical` can't hide a dead frame forever. `/admin` shows "battery empty"
instead of "overdue". The e2e suite covers it (`SIM_ADC_RAW` fakes the ADC in
the simulator). Same deploy note: migrate before pushing.

**Wake telemetry**: `/device_config` carries `X-Last-Wake-Ms` /
`X-Last-Refresh-Ms` for the *previous* wake (RTC memory, guarded by a magic
number since a brownout/power-on leaves it garbage); stored as `w`/`r` in the
battery sample's KV metadata and averaged in the battery modal. Use it before
optimising further (image caching, CPU clock, static IP were all deferred
until there's data).

**Battery history** (`lib/battery-history.ts`): the `/admin` Battery cell opens a
modal charting battery % over 7/30/90/365 days plus image refreshes per day
(`GET /admin/devices/:mac/battery-history`). KV only: one key per battery sample or
image refresh, `hist:v1:<mac>:<rev>:<b|r>`, 365-day TTL each, so there's no
read-modify-write to race. `rev` is a reversed, zero-padded timestamp so
`KV.list({prefix})` returns newest-first and short ranges stop paging early; the
voltage lives in key metadata, so one list call returns the series with no gets.
Samples are written from authenticated `/device_config` (the request carrying
`X-Battery-Voltage`); refreshes from `/image_packed` when a real image is served
(not 304s or QR screens).

**Delivery** (`lib/health-check.ts`, `lib/notify.ts`): the cron is now hourly
(`index.ts`'s `scheduled()`; firmware sync still only every 6th hour). Alerts
fire on transitions only — `devices.offline_alerted_at`/
`low_battery_alerted_at` record what was sent, so each problem gets one
message and one recovery message, batched per owner. While a device stays
offline, `still_offline` reminders go out weekly for its first 30 days
offline, then about monthly, forever until it recovers or is muted, paced by
`devices.next_reminder_at` (`0027_offline_reminder_schedule.sql`; NULL on an
alerted device = due, cleared on recovery). State is written before delivery
regardless of outcome: a broken webhook shows `last_error` in `/admin` rather
than retrying every hour, at the cost of a failed alert never being retried.
`devices.alerts_muted` (the "Watched frames" checkboxes) skips a device
entirely. `GET /admin/devices` returns the same `health` evaluation, shown as
an "overdue" badge.

**Crash and failed-update emails** (`lib/crash-email.ts`, `0032_crash_email.sql`):
when a frame's `POST /crash_report` stores a real crash, a rolled-back update,
or an OTA that failed to install (download/signature/flash error), its owner's
verified addresses get one email (same opt-in and one-click unsubscribe as the
health alerts; email only, no webhooks). **At most one per device per 7 days per
kind** (`devices.last_crash_email_at` for crashes + rollbacks,
`last_ota_email_at` for failed updates — a crash doesn't hold back a
failed-update notice), claimed with a conditional `UPDATE` before sending so
simultaneous reports can't double-send; a failed send isn't retried
(`last_error` on the recipient). Not emailed: bare brownouts with no core dump
(a power problem the low-battery alert covers), `not_newer` (never reported),
muted frames, and owners with no verified address (checked first, so they don't
use up the week). Runs in `waitUntil`, never delaying the device.

**Scale** (designed for thousands of frames; per-invocation caps are 1,000
KV ops, 1,000 D1 queries, 10,000 subrequests): a run is a fixed number of D1
calls regardless of fleet size — one aggregate, one candidate query, one
batched state write, two recipient lookups, one batched delivery-result
write — and no KV. The candidate query (`selectAlertCandidates`) is the SQL
form of `planDeviceAlerts`, returning only devices with something to send
(normally a handful), capped at `MAX_DEVICES_PER_RUN` (200); the rest stay
candidates for the next hour. Keep the two in sync —
`test/unit/health-check.test.ts` runs every migration in `node:sqlite` and
checks the query against the TS rules on a randomized fleet, plus 6,000-frame
scenarios. Outage guard (`isFleetOutage`): if >= 20 devices and >= 20% of
those seen in the last 2 days crossed the 24h line within the same day, it's
treated as our outage (bad deploy, firmware bug, Cloudflare incident) and
their first offline alerts are held; frames that come back cost nothing, and
ones still silent once out of that window (~a day later) alert normally.
Reminders, recoveries, and battery alerts are never held.

## OTA Firmware Updates

Channel-based (`stable`/`beta`), not admin-picked versions
(`firmware_targets.channel`, `worker/src/lib/firmware-target.ts`). CI publishes
every tag as a GitHub **pre-release**; the sync (`pickReleasesToSync`) catalogs
the newest full release and any newer pre-release, recording which it is in
`firmware_releases.prerelease` (`0035`). `beta` resolves to the newest release
including pre-releases (so it never trails `stable`); `stable` only sees full
releases. **Promote** a release by un-marking it on GitHub
(`gh release edit vX.Y.Z --prerelease=false --latest`) and syncing: same row,
binary and signature, the flag just flips. `stable` resolves to the newest
cataloged full release for that device's board (devices self-report board via
`X-Device-Board`; `firmware_releases` is keyed by `(board, version)`). No
channel set = never touched. Claiming a new device (`POST /admin/devices`,
from `/provision` or the `/admin` QR-claim modal) sets it to `stable` unless
the owner unticks "Automatically install firmware updates" (`auto_update:
false`); unregistering clears it. There's deliberately no shared "default"
target any account could set for every device — removed as a cross-tenant
risk (2026-07-13 privacy review).

**Flow:** bump `FIRMWARE_VERSION` in `lib/common/version.h` (one version for
every board) -> commit -> `git tag vX.Y.Z` -> push (Workers Builds deploys the Worker; run any new migration first). CI
(`.github/workflows/release-firmware.yml`) builds every product-firmware
environment still released and attaches board-specific assets
(`firmware-ee02-13in3.bin`, `firmware-ee02-7in09.bin`; not the deprecated
`ee04-7in3`/`133c02-7in09`, never `ee04-7in3-bringup`) to the GitHub release.
The Worker catalogs new releases via a 6h cron or an admin's "Sync from
GitHub" click (`worker/src/routes/admin/firmware.ts`) — every `stable`
device on that board gets it on its next wake. Admin sets a device's channel
via `PUT /admin/firmware/target/:target`. On wake, `/device_config` includes
`firmware_version`/`firmware_sha256` if different from the running version;
firmware downloads `/firmware_bin?version=X`, verifies SHA-256, flashes via
`Update`, reboots. A failed/corrupt download aborts and leaves the running
firmware untouched.

**Signed releases.** Firmware before 0.5.8 validates no TLS certificate
(`setInsecure()`), and a bundle is only as good as its roots, so the transport
doesn't vouch for a firmware binary — the signature does. CI
(`release-firmware.yml`, "Sign firmware") signs every asset with
`firmware/tools/fw_sign.mjs` (ECDSA P-256/SHA-256 over
`eink-fw-v1|<board>|<version>|<sha256>`, private key in the `OTA_SIGNING_KEY`
repo secret, PKCS#8 PEM) and attaches `firmware-<board>.bin.sig`. The Worker
refuses to catalog a release without that asset (`syncBoardRelease`), stores
the signature in `firmware_releases.signature` (`0031`), never offers an
unsigned row, and ships it as `firmware_signature` in `/device_config`. The
firmware (`verifyFirmwareSignature` in `device_app.h`) checks it against the
public key compiled in from `lib/common/ota_signing_key.h`, *before*
downloading: the board and version are inside the signed text, and the offered
version must be strictly newer than the running one, so a replayed older (but
validly signed) release can't downgrade a frame. The download is then held to
the now-signed SHA-256. The private key lives outside the repo (generated with
`node firmware/tools/fw_sign.mjs keygen <file>`, which also rewrites the public
header); back it up — lose it and no frame already in the field can be updated
(a new key means a USB flash). **Custom firmware:** flash your own build over
USB with your own public key (`keygen`, or `-DOTA_SIGNING_PUBLIC_KEY_HEX=...`),
point it at your own Worker and sign your releases with your own key; such a
frame rejects the official releases, and official frames reject yours.
Frames running < 0.5.5 predate verification and install whatever they're
offered, so the first signed release must go out *with* a Worker that has the
signature; unsigned legacy rows are simply never offered.

**Tradeoff:** no way to pin a device to a known-good version; the only staging
is beta-then-promote — every `stable` device on a board moves together once a
release is promoted.

**Safety net** (`lib/common/ota_health.*`, uses the ESP32 Arduino core's
default bootloader-rollback + coredump-to-flash support):
- Crash before boot confirms itself -> bootloader auto-reverts to the
  previous partition on next boot (no app code needed).
- Boots but never completes an authenticated `/device_config` round trip
  within `OTA_MAX_UNCONFIRMED_BOOT_ATTEMPTS` (3) wakes -> app forces a
  rollback itself.
- Either path (or an unrelated core dump in flash) queues a JSON crash report
  (reset reason, crashing task/PC/backtrace) uploaded to `POST /crash_report`
  once connectivity returns; `/admin`'s Firmware panel lists recent reports.
- An OTA that fails before rebooting (download HTTP error, stall, SHA-256
  mismatch, `Update` error) is queued the same way via
  `OtaHealth::recordOtaFailure()` with an `ota_error` token and sent
  immediately — deduped on-device per `(target, error)` until the next
  successful flash, so a broken release retried every wake reports once.
- **GitHub issues** (`worker/src/lib/github-issues.ts`, ported from
  `~/git/epaper_clock`'s relay Worker): every stored report is also filed via
  a GitHub App (`GITHUB_APP_ID`/`_INSTALLATION_ID`/`_PRIVATE_KEY` secrets;
  unset = skipped) in `waitUntil`, never delaying the device. Deduped by a
  `<!-- device-failure-signature: ... -->` marker (kind + board + version +
  PC/error, nothing device-specific) — an open match gets a comment instead of
  a new issue; the same device+signature touches GitHub at most once/24h;
  20 issue actions/hour globally. Plain brownouts (no core dump, no rollback)
  aren't filed. The repo is public, so issues carry only a hashed MAC, never
  the MAC or owner.
- This does **not** catch firmware that boots and syncs fine but is otherwise
  broken (e.g. garbled display) — watch a release's first few devices in
  `/admin` after syncing rather than relying on staged rollout.
