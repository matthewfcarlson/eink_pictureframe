#ifndef DEVICE_APP_H
#define DEVICE_APP_H

// Shared firmware core for every board (EE02, EE04, ...). Header-only so it
// compiles as ordinary translation-unit-local code with no extra .cpp to add
// to the build — each board's own PlatformIO environment only ever compiles
// one main.cpp (via build_src_filter), so there is never more than one
// translation unit including this header, and no ODR risk from that.
//
// IMPORTANT: each board's main.cpp MUST `#include "config.h"` (its own,
// board-specific one, e.g. src/ee04/config.h) BEFORE `#include "device_app.h"`.
// This header relies on macros from that file (BOARD_ID, pin numbers, buffer
// size, timeouts, and optionally PIN_POWER) already being defined in the
// translation unit by the time these function bodies are compiled - it does
// NOT #include "config.h" itself, since a quote-include from lib/common/
// would not reliably resolve to a specific board's src/<board>/config.h.
//
// Display-specific code (the `DisplayT` template parameter here) only needs
// to expose begin()/loadImageData()/refresh()/clear()/drawString()/sleep()/
// getBufferSize() - the same shape Spectra6Display and SixColor73Display
// already share. Templating (not a virtual interface) avoids any vtable/
// flash overhead, and each environment only ever instantiates its own board's
// Display type.

#include <Arduino.h>
#include "refresh_status.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <mbedtls/sha256.h>
#include <mbedtls/md.h>
// Before <ArduinoJson.h> deliberately: on the macOS simulator, this
// transitively pulls in Security.framework (see
// firmware/simulator/stubs/mbedtls/ecp.h), whose MacTypes.h declares a
// global `Ptr` typedef. ArduinoJson.h ends with `using namespace
// ArduinoJson;`, which injects vendor/ArduinoJson's own `ArduinoJson::Ptr`
// class template into unqualified lookup — if that happens first,
// MacTypes.h's later (header-guarded, so only matters on first processing)
// `typedef Ptr* Handle` becomes ambiguous between the two. Real hardware
// builds are unaffected either way (no Security.framework there), but this
// order must not be swapped back without re-checking the simulator build.
#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/gcm.h>
#include "ota_signing_key.h"
#include <ArduinoJson.h>
#include <sys/time.h>
#include <time.h>
#include "config_manager.h"
#include "ota_health.h"
#include "version.h"
// Packed-blob compression (see root CLAUDE.md's "Encrypted Image Buckets" ->
// packed-blob compression plan): a single-file, inflate-only extract of
// miniz's tinfl - see that header's own comment for provenance.
#include "tinfl.h"
#include "battery_guard.h"
#include "tls_fallback.h"
#include "battery_icon.h"
#include <esp_system.h>
#include <driver/gpio.h>

// Encrypted image buckets (see root CLAUDE.md's plan): the device's own P-256
// keypair is generated once (ensureSharingKeyPair()) and used to unwrap each
// assigned bucket's AES-256-GCM content key (unwrapBucketKeys(), called from
// syncRemoteConfigAndTime() below) before fetchAndDisplayImage() can decrypt
// anything. A device can subscribe to more than one bucket at once — see
// worker/src/db/schema.sql's device_buckets — so this is a small fixed array,
// not a single key.
// Sized for the Worker's MAX_BUCKETS_PER_DEVICE (16, worker/src/lib/bucket-keys.ts)
// plus headroom for the old+new wrap of a bucket mid-key-rotation. Each slot is
// ~50 bytes of RAM; the bigger cost is the /device_config JSON (~250 bytes per
// wrap) held in memory while TLS is up, which is what bounds this on EE04.
#define MAX_BUCKET_KEYS 24
#define BUCKET_KEY_BYTES 32

#ifndef IMAGE_INITIAL_RESPONSE_TIMEOUT_MS
#define IMAGE_INITIAL_RESPONSE_TIMEOUT_MS 60000
#endif

#ifndef IMAGE_STALL_TIMEOUT_MS
#define IMAGE_STALL_TIMEOUT_MS 20000
#endif

#define DEVICE_CONFIG_ENDPOINT "/device_config"
#define MIN_SLEEP_SECONDS 60
#define VALID_UNIX_TIME 1704067200LL  // 2024-01-01 00:00:00 UTC

namespace DeviceApp {

// RTC-persisted state (survives deep sleep) - each board declares its own
// instance with RTC_DATA_ATTR in its own main.cpp (that attribute can't be
// applied safely from inside a shared/templated header), e.g.:
//   RTC_DATA_ATTR DeviceApp::RtcState rtcState;
// A plain aggregate with no constructor, so normal C++ static-storage
// zero-initialization applies on first power-on only - the same guarantee
// the original per-field RTC_DATA_ATTR globals in main.cpp relied on.
struct RtcState {
    int bootCount;
    char lastImageHash[17];  // 16 hex chars + null terminator
    uint8_t lastApBssid[6];
    uint8_t lastApChannel;
    bool haveLastAp;
    // Display health (see refresh_status.h and recordRefreshStatus()). Appended
    // at the end so older field offsets are unchanged; both are sanitised on use
    // since RTC memory isn't guaranteed to be zero after an OTA/software reset.
    uint8_t displayFaultStreak;     // consecutive non-ok refreshes
    uint8_t displayReportedStatus;  // RefreshStatus to send as X-Display-Status; 0 = nothing recorded
    // Power telemetry for the previous wake, reported on the next
    // /device_config (X-Last-Wake-Ms / X-Last-Refresh-Ms) - a wake can't report
    // its own length before it ends. Only trusted when telemetryMagic matches:
    // RTC memory after a power-on, brownout or OTA reboot may hold anything.
    uint32_t telemetryMagic;
    uint32_t lastWakeMs;     // millis() at deep sleep (app start to sleep; excludes the ~0.2s bootloader)
    uint32_t lastRefreshMs;  // time spent in display.refresh() that wake; 0 = no refresh
    uint32_t lastSleepSeconds;  // how long that wake then slept (tls_fallback.h's clock); same magic
};

constexpr uint32_t RTC_TELEMETRY_MAGIC = 0x57414B45;  // "WAKE"

// Regular (non-RTC) per-boot state - re-derived fresh every wake.
struct BucketKey {
    String bucketId;
    // Which of the bucket's key generations this wrap is for — see
    // migrations/0016_bucket_key_rotation.sql. A device mid-rotation can hold
    // both an old and new key for the SAME bucketId at once (two slots, two
    // key_versions), so lookups must match on both fields together, never
    // bucketId alone.
    int keyVersion = 1;
    uint8_t key[BUCKET_KEY_BYTES];
};

struct RunState {
    String firmwareTargetVersion;
    String firmwareTargetSha256;
    String firmwareTargetSignature;  // base64 r||s, over (board, version, sha256) - see verifyFirmwareSignature()
    float batteryVoltage = -1.0;
    // X-Display-Status to send on /device_config (nullptr = nothing recorded:
    // send no header rather than defaulting to "ok").
    const char* displayStatusToReport = nullptr;
    // Previous wake's length / refresh time (0 = unknown), from RtcState.
    uint32_t prevWakeMs = 0;
    uint32_t prevRefreshMs = 0;
    // How long the frame slept before this wake (0 = unknown, e.g. after a
    // power loss), from RtcState - the clock for tls_fallback.h.
    uint32_t prevSleepSeconds = 0;
    // X-Battery-State: "critical" on the wake that latches the low-battery
    // hold (battery_guard.h), "ok" otherwise; nullptr = no battery reading.
    const char* batteryState = nullptr;
    // Draw the low-battery icon over this wake's image (the final refresh).
    bool lowBatteryIcon = false;
    // Unwrapped fresh every wake by unwrapBucketKeys() (called from
    // syncRemoteConfigAndTime()) — never persisted, same as everything else
    // here; re-deriving via ECDH+HKDF each wake is cheap and means a dropped
    // bucket assignment takes effect immediately rather than needing an RTC
    // invalidation path.
    BucketKey bucketKeys[MAX_BUCKET_KEYS];
    int bucketKeyCount = 0;
};

enum class ImageFetchResult { UNCHANGED, UPDATED, FAILED };

inline String getBaseURL(ConfigManager& configManager) {
    String scheme = configManager.getUseHttps() ? "https://" : "http://";
    return scheme + configManager.getServerHost() + ":" + String(configManager.getServerPort());
}

/**
 * Root CAs for validating the server's certificate: Mozilla's list (via curl)
 * plus the dropped roots a served chain still ends at, built by
 * tools/gen_ca_bundle.mjs and embedded by platformio.ini's
 * board_build.embed_files. The core's check only looks up the issuer of the
 * *last* certificate the server sends, so Cloudflare's chain (leaf -> WE1 ->
 * GTS Root R4 cross-signed by GlobalSign Root CA R1) needs R1 even though GTS
 * Root R4 is in Mozilla's list - run `node tools/gen_ca_bundle.mjs check`
 * after any bundle refresh. Not on the simulator (no ESP_PLATFORM): libcurl
 * does its own TLS there, and the e2e suite uses plain http anyway.
 */
#if defined(ESP_PLATFORM)
extern const uint8_t eink_ca_bundle_start[] asm("_binary_certs_ca_bundle_bin_start");
inline const uint8_t* caBundle() { return eink_ca_bundle_start; }
#else
inline const uint8_t* caBundle() { return nullptr; }
#endif

/**
 * One TLS connection shared by /device_config and /image_packed, so a normal
 * wake pays for one handshake instead of two: HTTPClient::end() leaves the
 * socket open when the server allows keep-alive, and the next begin() on the
 * same HTTPClient reuses it (or reconnects by itself if it was closed). Both
 * the HTTPClient and the TLS client must outlive the two requests -
 * ~HTTPClient() calls stop() on its client, so a function-local HTTPClient
 * (Arduino core 2.0.17) would close the socket on return and nothing would be
 * reused. The rarer requests (crash reports, OTA) keep their own clients and
 * close this connection first: two TLS sessions at once is more RAM than EE04
 * can spare.
 */
inline WiFiClientSecure& sharedSecureClient() {
    static WiFiClientSecure client;
    return client;
}

inline HTTPClient& sharedHttpClient() {
    static HTTPClient http;
    return http;
}

inline void closeSharedConnection() {
    sharedSecureClient().stop();
}

/**
 * Starts an HTTP(S) request, choosing a plain or TLS transport based on config.
 * HTTPS validates the server's certificate chain and hostname against
 * caBundle() (since 0.5.8; earlier firmware used setInsecure()). mbedtls here
 * is built without MBEDTLS_HAVE_TIME_DATE, so validity dates aren't checked -
 * deliberate: the frame only learns the time from /device_config, and has no
 * clock after a power-on or brownout. A server whose chain doesn't end at a
 * bundled root (a self-signed self-hosted Worker, a CA dropped from the
 * bundle) is refused: every request fails, and a frame that just updated
 * rolls back after 3 wakes (OtaHealth). A claimed frame whose certificate
 * check has failed for days falls back to unverified TLS (tls_fallback.h,
 * tlsUnverifiedThisWake()). Every TLS client in the firmware goes through
 * here - keep it that way, and call setInsecure() nowhere else: the core
 * checks the insecure flag first, and setCACertBundle() doesn't clear it.
 */
/** Set for the rest of a wake once /device_config has fallen back to
 *  unverified TLS (tls_fallback.h); every later request this wake - image,
 *  crash report, OTA - then skips the certificate check too. A wake only ever
 *  goes verified -> unverified, never back (the next wake starts verified). */
inline bool& tlsUnverifiedThisWake() {
    static bool unverified = false;
    return unverified;
}

inline bool beginRequest(HTTPClient& http, WiFiClientSecure& secureClient, ConfigManager& configManager, const String& url) {
    if (configManager.getUseHttps()) {
        if (tlsUnverifiedThisWake()) {
            secureClient.setInsecure();
        } else {
            secureClient.setCACertBundle(caBundle());
        }
        return http.begin(secureClient, url);
    }
    return http.begin(url);
}

/** Get the WiFi MAC address as a clean string (lowercase, no separators). */
inline String getMACAddressClean() {
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char macStr[13];
    snprintf(macStr, sizeof(macStr), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(macStr);
}

/**
 * Read battery voltage via the on-board voltage divider.
 * GPIO6 enables the divider circuit, GPIO1 reads the divided voltage - same
 * circuit on every board (EE02's was copied from EE04's reference docs).
 * Returns voltage in volts (e.g., 3.85), or -1.0 if reading seems invalid.
 * `rawOut`, if given, gets the unfiltered reading (-1 with no battery
 * circuit): above 5V means external power, which the low-battery hold treats
 * as "plugged in" even though it's no use as a battery reading.
 */
inline float readBatteryVoltage(float* rawOut = nullptr) {
    if (rawOut != nullptr) *rawOut = -1.0f;
#ifndef PIN_BATTERY_ADC
    // Boards with no battery circuit (e.g. the 133c02-7in09 dev kit) don't
    // define the ADC pins; -1 means "no reading" to every caller.
    return -1.0;
#else
    pinMode(PIN_ADC_ENABLE, OUTPUT);
    digitalWrite(PIN_ADC_ENABLE, HIGH);
    delay(10);  // Let the ADC circuit stabilize

    analogReadResolution(12);

    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) {
        sum += analogRead(PIN_BATTERY_ADC);
    }
    float avgAdc = sum / 16.0;

    digitalWrite(PIN_ADC_ENABLE, LOW);

    float voltage = (avgAdc / 4096.0) * BATTERY_SCALE;
    if (rawOut != nullptr) *rawOut = voltage;

    if (voltage < 0.5 || voltage > 5.0) {
        Serial.printf("Battery: ADC=%.0f, voltage=%.2fV (out of range)\n", avgAdc, voltage);
        return -1.0;
    }

    Serial.printf("Battery: ADC=%.0f, voltage=%.2fV\n", avgAdc, voltage);
    return voltage;
#endif
}

inline String bytesToHex(const uint8_t* bytes, size_t len) {
    static const char* hexChars = "0123456789abcdef";
    String result;
    result.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        result += hexChars[bytes[i] >> 4];
        result += hexChars[bytes[i] & 0x0F];
    }
    return result;
}

inline void hexToBytes(const String& hex, uint8_t* out, size_t outLen) {
    for (size_t i = 0; i < outLen; i++) {
        out[i] = static_cast<uint8_t>(strtoul(hex.substring(i * 2, i * 2 + 2).c_str(), nullptr, 16));
    }
}

// Standard (not URL-safe) base64, matching worker/src/client/crypto.ts's
// toBase64()/fromBase64() — every WrappedKey field (ephemeral_pub, nonce,
// ciphertext) and the X-Device-Sharing-Public-Key header use this alphabet,
// not the base64url one the invite-link fragment uses (that decode only ever
// happens in the browser, never here).
inline String bytesToBase64(const uint8_t* data, size_t len) {
    static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    String out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t chunk = (uint32_t)data[i] << 16;
        if (i + 1 < len) chunk |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) chunk |= (uint32_t)data[i + 2];
        out += alphabet[(chunk >> 18) & 0x3F];
        out += alphabet[(chunk >> 12) & 0x3F];
        out += (i + 1 < len) ? alphabet[(chunk >> 6) & 0x3F] : '=';
        out += (i + 2 < len) ? alphabet[chunk & 0x3F] : '=';
    }
    return out;
}

/** Returns the decoded byte count, or 0 on a malformed input/oversized output
 *  (never partially fills `out` in that case). */
inline size_t base64Decode(const String& b64, uint8_t* out, size_t outCapacity) {
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    size_t outLen = 0;
    uint32_t buffer = 0;
    int bitsCollected = 0;
    for (size_t i = 0; i < b64.length(); i++) {
        char c = b64[i];
        if (c == '=' || c == '\0') break;
        int v = value(c);
        if (v < 0) return 0;
        buffer = (buffer << 6) | (uint32_t)v;
        bitsCollected += 6;
        if (bitsCollected >= 8) {
            bitsCollected -= 8;
            if (outLen >= outCapacity) return 0;
            out[outLen++] = (uint8_t)((buffer >> bitsCollected) & 0xFF);
        }
    }
    return outLen;
}

inline int esp32RandomForMbedtls(void* /*ctx*/, unsigned char* buf, size_t len) {
    esp_fill_random(buf, len);
    return 0;
}

/**
 * HKDF-SHA256 (RFC 5869), hand-rolled from mbedtls_md's HMAC primitive
 * (already linked in for computeDeviceSignature() above) rather than calling
 * mbedtls_hkdf() directly: this project's ESP32 Arduino core ships mbedtls
 * with MBEDTLS_HKDF_C compiled out (the header declares mbedtls_hkdf(), but
 * linking against it fails with "undefined reference" — confirmed via a real
 * `pio run` build, not assumed), even though the lower-level HMAC/ECP/ECDH/
 * GCM modules this same feature needs are all present. Matches
 * worker/src/client/crypto.ts's hkdfDeriveAesKey() exactly (empty salt,
 * meaning a zeroed HashLen-byte salt per RFC 5869 §2.2) — verified against
 * real WebCrypto HKDF output before being written here.
 */
inline void hkdfSha256(const uint8_t* ikm, size_t ikmLen, const uint8_t* info, size_t infoLen,
                        uint8_t* okm, size_t okmLen) {
    const mbedtls_md_info_t* mdInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    uint8_t zeroSalt[32] = {0};
    uint8_t prk[32];

    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    mbedtls_md_setup(&ctx, mdInfo, 1);
    mbedtls_md_hmac_starts(&ctx, zeroSalt, sizeof(zeroSalt));
    mbedtls_md_hmac_update(&ctx, ikm, ikmLen);
    mbedtls_md_hmac_finish(&ctx, prk);
    mbedtls_md_free(&ctx);

    uint8_t t[32];
    size_t tLen = 0;
    size_t generated = 0;
    uint8_t counter = 1;
    while (generated < okmLen) {
        mbedtls_md_init(&ctx);
        mbedtls_md_setup(&ctx, mdInfo, 1);
        mbedtls_md_hmac_starts(&ctx, prk, sizeof(prk));
        mbedtls_md_hmac_update(&ctx, t, tLen);
        mbedtls_md_hmac_update(&ctx, info, infoLen);
        mbedtls_md_hmac_update(&ctx, &counter, 1);
        mbedtls_md_hmac_finish(&ctx, t);
        mbedtls_md_free(&ctx);
        tLen = sizeof(t);

        size_t n = okmLen - generated < sizeof(t) ? okmLen - generated : sizeof(t);
        memcpy(okm + generated, t, n);
        generated += n;
        counter++;
    }
}

/**
 * Generates this device's P-256 keypair on first boot and persists it (see
 * ConfigManager::setSharingKeyPair()) — a no-op on every later boot. The
 * public half is later sent to the Worker via addCommonHeaders()'
 * X-Device-Sharing-Public-Key, the same self-reported-on-every-request
 * pattern as X-Device-Board; the private half never leaves this device.
 *
 * The private key's raw byte length is sized dynamically via
 * mbedtls_mpi_size() rather than assumed to be 32 — real mbedtls represents
 * a P-256 scalar in exactly 32 bytes, but the macOS simulator's stub (see
 * firmware/simulator/stubs/mbedtls/ecp.h) needs more, and this code has to
 * work unmodified against both.
 */
inline void ensureSharingKeyPair(ConfigManager& configManager) {
    if (configManager.hasSharingKeyPair()) return;

    mbedtls_ecp_group grp;
    mbedtls_ecp_group_init(&grp);
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) != 0) {
        Serial.println("ensureSharingKeyPair: group_load failed");
        mbedtls_ecp_group_free(&grp);
        return;
    }

    mbedtls_mpi d;
    mbedtls_ecp_point Q;
    mbedtls_mpi_init(&d);
    mbedtls_ecp_point_init(&Q);

    int rc = mbedtls_ecp_gen_keypair(&grp, &d, &Q, esp32RandomForMbedtls, nullptr);
    if (rc == 0) {
        size_t privLen = mbedtls_mpi_size(&d);
        uint8_t privBuf[128];  // comfortably covers a real 32-byte scalar or the simulator's 97-byte blob
        uint8_t pubBuf[65];
        size_t pubLen = 0;
        if (privLen > sizeof(privBuf) ||
            mbedtls_mpi_write_binary(&d, privBuf, privLen) != 0 ||
            mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &pubLen, pubBuf, sizeof(pubBuf)) != 0) {
            Serial.println("ensureSharingKeyPair: failed to export generated keypair");
        } else {
            String privHex;
            privHex.reserve(privLen * 2);
            static const char* hexChars = "0123456789abcdef";
            for (size_t i = 0; i < privLen; i++) {
                privHex += hexChars[privBuf[i] >> 4];
                privHex += hexChars[privBuf[i] & 0x0F];
            }
            configManager.setSharingKeyPair(privHex, bytesToBase64(pubBuf, pubLen));
            Serial.println("ensureSharingKeyPair: generated new P-256 sharing keypair");
        }
    } else {
        Serial.printf("ensureSharingKeyPair: gen_keypair failed (%d)\n", rc);
    }

    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&grp);
}

/**
 * ECDH(our sharing private key, ephemeralPub) -> HKDF-SHA256(info) ->
 * AES-256-GCM key -> decrypts `ciphertextB64` (plaintext || 16-byte tag,
 * matching WebCrypto's AES-GCM output layout) into `outKey`. Mirrors
 * worker/src/client/crypto.ts's unwrapKeyWith() exactly, including the HKDF
 * info string, which must match byte-for-byte or the tag check (rightly)
 * fails closed. Returns false on any parse/crypto failure, leaving `outKey`
 * untouched — a bucket this device can't unwrap the key for just doesn't get
 * added to run.bucketKeys, so images from it fail closed too (see
 * fetchAndDisplayImage()'s bucket-key lookup).
 */
inline bool unwrapBucketKey(ConfigManager& configManager, const String& ephemeralPubB64,
                             const String& nonceB64, const String& ciphertextB64,
                             uint8_t outKey[BUCKET_KEY_BYTES]) {
    static const char* HKDF_INFO_BUCKET_WRAP = "eink-bucket-wrap-v1";

    uint8_t ephemeralPub[65];
    uint8_t nonce[12];
    uint8_t ciphertext[BUCKET_KEY_BYTES + 16];
    if (base64Decode(ephemeralPubB64, ephemeralPub, sizeof(ephemeralPub)) != sizeof(ephemeralPub)) return false;
    if (base64Decode(nonceB64, nonce, sizeof(nonce)) != sizeof(nonce)) return false;
    if (base64Decode(ciphertextB64, ciphertext, sizeof(ciphertext)) != sizeof(ciphertext)) return false;

    String privHex = configManager.getSharingPrivateKeyHex();
    if (privHex.length() == 0 || privHex.length() % 2 != 0) return false;
    size_t privLen = privHex.length() / 2;
    uint8_t privBuf[128];
    if (privLen > sizeof(privBuf)) return false;
    hexToBytes(privHex, privBuf, privLen);

    mbedtls_ecp_group grp;
    mbedtls_mpi d, z;
    mbedtls_ecp_point ephemeralQ;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&ephemeralQ);

    bool ok = false;
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_mpi_read_binary(&d, privBuf, privLen) == 0 &&
        mbedtls_ecp_point_read_binary(&grp, &ephemeralQ, ephemeralPub, sizeof(ephemeralPub)) == 0 &&
        mbedtls_ecdh_compute_shared(&grp, &z, &ephemeralQ, &d, esp32RandomForMbedtls, nullptr) == 0 &&
        mbedtls_mpi_size(&z) <= BUCKET_KEY_BYTES) {
        // The shared secret is the point's x-coordinate as a FIXED 32-byte
        // big-endian value (what WebCrypto's deriveBits returns on the
        // browser side). mbedtls_mpi_size() is the MINIMAL byte length, so one
        // secret in 256 (leading byte 0x00) is 31 bytes or fewer - the old
        // `== 32` check rejected those, permanently, for that wrap (and every
        // key rotation re-rolled the dice). Accept <= 32 and let
        // mbedtls_mpi_write_binary() left-pad into the full 32 bytes.
        uint8_t sharedSecret[BUCKET_KEY_BYTES];
        if (mbedtls_mpi_write_binary(&z, sharedSecret, sizeof(sharedSecret)) != 0) {
            mbedtls_mpi_free(&d);
            mbedtls_mpi_free(&z);
            mbedtls_ecp_point_free(&ephemeralQ);
            mbedtls_ecp_group_free(&grp);
            return false;
        }

        uint8_t kek[32];
        hkdfSha256(sharedSecret, sizeof(sharedSecret), reinterpret_cast<const uint8_t*>(HKDF_INFO_BUCKET_WRAP),
                   strlen(HKDF_INFO_BUCKET_WRAP), kek, sizeof(kek));

        mbedtls_gcm_context gcmCtx;
        mbedtls_gcm_init(&gcmCtx);
        if (mbedtls_gcm_setkey(&gcmCtx, MBEDTLS_CIPHER_ID_AES, kek, 256) == 0 &&
            mbedtls_gcm_auth_decrypt(&gcmCtx, BUCKET_KEY_BYTES, nonce, sizeof(nonce), nullptr, 0,
                                      ciphertext + BUCKET_KEY_BYTES, 16, ciphertext, outKey) == 0) {
            ok = true;
        }
        mbedtls_gcm_free(&gcmCtx);
    }

    mbedtls_mpi_free(&d);
    mbedtls_mpi_free(&z);
    mbedtls_ecp_point_free(&ephemeralQ);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

/**
 * HMAC-SHA256 over `message`, keyed by the device's own secret (see
 * ConfigManager::ensureDeviceSecret()). This — not the mac address, which is
 * public and trivially spoofable — is what proves a request actually came from
 * this device. Mirrors worker/src/lib/device-signature.ts's verification exactly.
 */
inline String computeDeviceSignature(const String& secretHex, const String& message) {
    uint8_t secretBytes[32];
    size_t secretLen = min(secretHex.length() / 2, sizeof(secretBytes));
    hexToBytes(secretHex, secretBytes, secretLen);

    uint8_t hmacResult[32];
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1 /* HMAC */);
    mbedtls_md_hmac_starts(&ctx, secretBytes, secretLen);
    mbedtls_md_hmac_update(&ctx, reinterpret_cast<const uint8_t*>(message.c_str()), message.length());
    mbedtls_md_hmac_finish(&ctx, hmacResult);
    mbedtls_md_free(&ctx);

    return bytesToHex(hmacResult, sizeof(hmacResult));
}

/** One-shot SHA-256 via the streaming API (the same calls the OTA path uses). */
inline void sha256Once(const uint8_t* data, size_t len, uint8_t out[32]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);  // 0 = SHA-256 (not the SHA-224 variant)
    mbedtls_sha256_update(&ctx, data, len);
    mbedtls_sha256_finish(&ctx, out);
    mbedtls_sha256_free(&ctx);
}

/**
 * The nonce of the most recent request addCommonHeaders() signed. The Worker
 * folds it into every response signature (worker/src/lib/response-signature.ts),
 * which is what stops a captured response being replayed against a later request.
 */
inline String& lastRequestNonce() {
    static String nonce;
    return nonce;
}

/** Constant-time compare of two hex strings (response signatures are not secret,
 *  but there's no reason to leak how many leading characters matched). */
inline bool hexEqualsConstantTime(const String& a, const String& b) {
    if (a.length() != b.length() || a.length() == 0) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < a.length(); i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'F') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'F') y = (char)(y - 'A' + 'a');
        diff |= (uint8_t)(x ^ y);
    }
    return diff == 0;
}

/** Verifies the Worker's signature over a /device_config body: HMAC-SHA256 under
 *  this device's secret of "eink-resp-v1|cfg|<request nonce>|<exact body>". The
 *  frame talks TLS without validating the certificate, so this - not the
 *  transport - is what makes the response trustworthy. */
inline bool verifyConfigResponse(const String& secretHex, const String& payload, const String& signatureHex) {
    if (secretHex.length() == 0 || signatureHex.length() == 0 || lastRequestNonce().length() == 0) return false;
    String expected = computeDeviceSignature(secretHex, "eink-resp-v1|cfg|" + lastRequestNonce() + "|" + payload);
    return hexEqualsConstantTime(expected, signatureHex);
}

/** Same for /image_packed headers. Field order is the contract with the Worker's
 *  imageResponseMessage(). `kind` ("enc"/"plain") and `bodySha256` are inside the
 *  signed text, so stripping or editing a header changes the message and fails. */
inline bool verifyImageResponse(const String& secretHex, const String& deviceId, const String& bucketId,
                                const String& keyVersion, const String& encoding, const String& imageHash,
                                int contentLength, const String& kind, const String& bodySha256,
                                const String& signatureHex) {
    if (secretHex.length() == 0 || signatureHex.length() == 0 || lastRequestNonce().length() == 0) return false;
    String message = "eink-resp-v1|img|" + lastRequestNonce() + "|" + deviceId + "|" + bucketId + "|" + keyVersion +
                     "|" + encoding + "|" + imageHash + "|" + String(contentLength) + "|" + kind + "|" + bodySha256;
    return hexEqualsConstantTime(computeDeviceSignature(secretHex, message), signatureHex);
}

/** Consecutive faulty refreshes before a fault is reported (debounce). */
#define DISPLAY_FAULT_REPORT_AFTER 2

/**
 * Folds one refresh's status into the RTC-persisted display health: one ok
 * clears the streak and reports "ok"; a fault only becomes the reported status
 * once DISPLAY_FAULT_REPORT_AFTER happen in a row (until then the previous
 * report stands). Unknown (driver recorded nothing) changes nothing. The
 * result goes out on the *next* wake's /device_config.
 */
inline void recordRefreshStatus(RtcState& rtc, RefreshStatus status) {
    if (status == RefreshStatus::Ok) {
        rtc.displayFaultStreak = 0;
        rtc.displayReportedStatus = static_cast<uint8_t>(RefreshStatus::Ok);
    } else if (status == RefreshStatus::NoBusy || status == RefreshStatus::Timeout) {
        if (rtc.displayFaultStreak >= 200) rtc.displayFaultStreak = 0;  // garbage RTC guard
        if (rtc.displayFaultStreak < 255) rtc.displayFaultStreak++;
        if (rtc.displayFaultStreak >= DISPLAY_FAULT_REPORT_AFTER) {
            rtc.displayReportedStatus = static_cast<uint8_t>(status);
        }
    }
}

/** The X-Display-Status value to send, or nullptr when nothing is recorded. */
inline const char* displayStatusToReport(const RtcState& rtc) {
    if (rtc.displayReportedStatus > static_cast<uint8_t>(RefreshStatus::Timeout)) return nullptr;  // garbage RTC guard
    return refreshStatusName(static_cast<RefreshStatus>(rtc.displayReportedStatus));
}

/**
 * Adds identity/auth headers common to every request. `path` must match the
 * route being called (e.g. "/hash", "/image_packed") — it's folded into the
 * signature so a captured signature for one endpoint can't be replayed against
 * another. X-Device-Board is the compiled-in BOARD_ID (see each board's
 * config.h) - the same string used for the GitHub release asset name and the
 * worker's firmware_releases.board column, so the worker can serve the right
 * binary back. X-Device-Secret is only sent pre-registration, to bootstrap the
 * registration QR (see qr-registration.ts) — after the server confirms this
 * device is claimed (device_config's device_id field), it's never sent again.
 *
 * X-Device-Nonce is an NVS-persisted counter, NOT a timestamp — see
 * ConfigManager::nextNonce().
 */
inline void addCommonHeaders(HTTPClient& http, const String& path, ConfigManager& configManager, float batteryVoltage,
                             const char* displayStatus = nullptr) {
    String macAddress = getMACAddressClean();
    http.addHeader("X-Device-MAC", macAddress);

    if (batteryVoltage > 0) {
        http.addHeader("X-Battery-Voltage", String(batteryVoltage, 2));
    }

    // Unsigned, like the battery voltage; the Worker validates it. Only sent when
    // a refresh has actually been observed.
    if (displayStatus != nullptr) {
        http.addHeader("X-Display-Status", displayStatus);
    }

    http.addHeader("X-Firmware-Version", FIRMWARE_VERSION);
    http.addHeader("X-Device-Board", BOARD_ID);

    // Self-reported every request, same pattern as X-Device-Board — see
    // ensureSharingKeyPair()'s docs. Empty only if key generation itself
    // failed (logged there); never blocks the request.
    String sharingPublicKey = configManager.getSharingPublicKeyBase64();
    if (sharingPublicKey.length() > 0) {
        http.addHeader("X-Device-Sharing-Public-Key", sharingPublicKey);
    }

    String secret = configManager.getDeviceSecret();
    String nonce = String(configManager.nextNonce());
    lastRequestNonce() = nonce;
    String message = macAddress + "|" + path + "|" + nonce;
    String signature = computeDeviceSignature(secret, message);
    http.addHeader("X-Device-Nonce", nonce);
    http.addHeader("X-Device-Signature", signature);

    bool sendingSecret = !configManager.getDeviceRegistered();
    if (sendingSecret) {
        http.addHeader("X-Device-Secret", secret);
    }

    Serial.printf("Request headers -> X-Device-MAC: %s, X-Device-Board: %s, X-Device-Nonce: %s, X-Device-Signature: %s%s\n",
                  macAddress.c_str(), BOARD_ID, nonce.c_str(), signature.c_str(),
                  sendingSecret ? (", X-Device-Secret: " + secret).c_str() : "");
}

/** Parses "major.minor.patch" (digits only). False for anything else. */
inline bool parseSemver(const String& v, int out[3]) {
    int part = 0;
    long cur = -1;
    for (size_t i = 0; i <= v.length(); i++) {
        char c = i < v.length() ? v[i] : '.';
        if (c >= '0' && c <= '9') {
            cur = (cur < 0 ? 0 : cur) * 10 + (c - '0');
            if (cur > 100000) return false;
        } else if (c == '.' && cur >= 0 && part < 3) {
            out[part++] = (int)cur;
            cur = -1;
        } else {
            return false;
        }
    }
    return part == 3;
}

/** True only if `offered` is strictly newer than `current`. Unparseable = false:
 *  the frame never installs a version it can't order, so a replayed old (but
 *  validly signed) release can't downgrade it. */
inline bool isNewerVersion(const String& offered, const String& current) {
    int a[3], b[3];
    if (!parseSemver(offered, a) || !parseSemver(current, b)) return false;
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    return false;
}

/**
 * Verifies an OTA release signature: ECDSA P-256 / SHA-256, a 64-byte r||s
 * signature (base64) over "eink-fw-v1|<this board>|<version>|<sha256 hex>",
 * against OTA_SIGNING_PUBLIC_KEY_HEX (lib/common/ota_signing_key.h, or a
 * -D override for a custom build). Binding the board and version keeps one
 * release's signature from standing in for another; binding the SHA-256 ties it
 * to the exact bytes. This - not the transport, which accepts any certificate -
 * is what stops a network attacker or a compromised server installing their own
 * firmware. Sign releases with tools/fw_sign.mjs.
 */
inline bool verifyFirmwareSignature(const String& version, const String& sha256Hex, const String& signatureB64) {
    uint8_t sig[64];
    if (base64Decode(signatureB64, sig, sizeof(sig)) != sizeof(sig)) return false;

    const String pubHex = OTA_SIGNING_PUBLIC_KEY_HEX;
    uint8_t pub[65];
    if (pubHex.length() != 2 * sizeof(pub)) return false;
    hexToBytes(pubHex, pub, sizeof(pub));

    String lowerSha;
    for (size_t i = 0; i < sha256Hex.length(); i++) {
        char c = sha256Hex[i];
        lowerSha += (c >= 'A' && c <= 'F') ? (char)(c - 'A' + 'a') : c;
    }
    const String text = String("eink-fw-v1|") + BOARD_ID + "|" + version + "|" + lowerSha;
    uint8_t digest[32];
    sha256Once(reinterpret_cast<const uint8_t*>(text.c_str()), text.length(), digest);

    mbedtls_ecp_group grp;
    mbedtls_ecp_point Q;
    mbedtls_mpi r, s;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&Q);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_ecp_point_read_binary(&grp, &Q, pub, sizeof(pub)) == 0 &&
              mbedtls_mpi_read_binary(&r, sig, 32) == 0 && mbedtls_mpi_read_binary(&s, sig + 32, 32) == 0 &&
              mbedtls_ecdsa_verify(&grp, digest, sizeof(digest), &Q, &r, &s) == 0;
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    mbedtls_ecp_point_free(&Q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

/**
 * Downloads /firmware_bin?version=<version>, verifying its SHA-256 against
 * expectedSha256Hex while streaming — before Update.end() commits to booting it —
 * then flashes it to the inactive OTA partition. Caller reboots on success. On
 * failure, errorOut is set to a short token (e.g. "http_404", "sha256_mismatch")
 * for OtaHealth::recordOtaFailure() - becomes the report's ota_error and part of
 * the Worker's GitHub-issue dedup signature, so keep tokens stable.
 */
inline bool performFirmwareOTA(const String& version, const String& expectedSha256Hex,
                                const String& signatureB64, ConfigManager& configManager, float batteryVoltage,
                                String& errorOut) {
    // Before anything is downloaded: the offer must be a strictly newer version
    // and carry a valid signature over exactly (this board, this version, this
    // SHA-256). Checked up front because the SHA-256 below only proves the bytes
    // match what the server SAID - the server (or whoever is on the path) says
    // whatever it likes. The download is then held to that now-signed hash.
    if (!isNewerVersion(version, FIRMWARE_VERSION)) {
        Serial.printf("Refusing firmware %s: not newer than the running %s\n", version.c_str(), FIRMWARE_VERSION);
        errorOut = "not_newer";
        return false;
    }
    if (!verifyFirmwareSignature(version, expectedSha256Hex, signatureB64)) {
        Serial.printf("Refusing firmware %s: its signature does not verify against this build's OTA key\n", version.c_str());
        errorOut = "bad_signature";
        return false;
    }

    String url = getBaseURL(configManager) + "/firmware_bin?version=" + version;
    Serial.printf("Firmware update available: %s -> %s\n", FIRMWARE_VERSION, version.c_str());
    Serial.printf("Downloading from: %s\n", url.c_str());

    HTTPClient http;
    WiFiClientSecure secureClient;
    beginRequest(http, secureClient, configManager, url);
    http.setTimeout(IMAGE_INITIAL_RESPONSE_TIMEOUT_MS);
    addCommonHeaders(http, "/firmware_bin", configManager, batteryVoltage);

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        Serial.printf("Firmware download failed, HTTP code: %d\n", httpCode);
        errorOut = "http_" + String(httpCode);
        http.end();
        return false;
    }

    int contentLength = http.getSize();
    if (contentLength <= 0) {
        Serial.printf("Invalid firmware content length: %d\n", contentLength);
        errorOut = "bad_content_length";
        http.end();
        return false;
    }

    if (!Update.begin(contentLength, U_FLASH)) {
        Serial.printf("Update.begin() failed: %s\n", Update.errorString());
        errorOut = "update_begin_" + String(Update.getError());
        http.end();
        return false;
    }

    mbedtls_sha256_context shaCtx;
    mbedtls_sha256_init(&shaCtx);
    mbedtls_sha256_starts(&shaCtx, 0);  // 0 = SHA-256 (not the SHA-224 variant)

    WiFiClient* stream = http.getStreamPtr();
    uint8_t buf[2048];
    size_t bytesRead = 0;
    uint32_t startTime = millis();
    uint32_t lastDataTime = startTime;
    bool writeFailed = false;
    bool stalled = false;

    while (bytesRead < (size_t)contentLength && http.connected()) {
        size_t available = stream->available();
        if (available > 0) {
            size_t toRead = min(available, sizeof(buf));
            size_t n = stream->readBytes(buf, toRead);
            if (n > 0) {
                mbedtls_sha256_update(&shaCtx, buf, n);
                if (Update.write(buf, n) != n) {
                    Serial.printf("Update.write() failed: %s\n", Update.errorString());
                    writeFailed = true;
                    break;
                }
                bytesRead += n;
                lastDataTime = millis();

                if ((bytesRead % 102400) == 0) {
                    Serial.printf("Firmware downloaded: %d / %d bytes\n", bytesRead, contentLength);
                }
            }
        }
        yield();

        if (millis() - lastDataTime > IMAGE_STALL_TIMEOUT_MS) {
            Serial.printf("Firmware download stalled - no data for %u ms\n", IMAGE_STALL_TIMEOUT_MS);
            stalled = true;
            break;
        }
    }
    http.end();

    if (writeFailed || bytesRead != (size_t)contentLength) {
        Serial.printf("Incomplete/failed firmware download: %d / %d bytes\n", bytesRead, contentLength);
        errorOut = writeFailed ? "update_write_" + String(Update.getError())
                 : stalled     ? String("stalled")
                               : String("disconnected");
        mbedtls_sha256_free(&shaCtx);
        Update.abort();
        return false;
    }

    uint8_t digest[32];
    mbedtls_sha256_finish(&shaCtx, digest);
    mbedtls_sha256_free(&shaCtx);
    String actualSha256Hex = bytesToHex(digest, sizeof(digest));

    if (!actualSha256Hex.equalsIgnoreCase(expectedSha256Hex)) {
        Serial.printf("Firmware SHA-256 mismatch! expected=%s actual=%s\n",
                      expectedSha256Hex.c_str(), actualSha256Hex.c_str());
        errorOut = "sha256_mismatch";
        Update.abort();
        return false;
    }

    if (!Update.end(true)) {
        Serial.printf("Update.end() failed: %s\n", Update.errorString());
        errorOut = "update_end_" + String(Update.getError());
        return false;
    }

    Serial.printf("Firmware update verified and flashed in %lu ms\n", millis() - startTime);
    return true;
}

/**
 * Uploads whatever crash/rollback report OtaHealth has queued (see ota_health.h) —
 * a boot-time panic/watchdog reset, a bootloader/self-triggered OTA rollback, or
 * an OTA download/flash failure. Only called once WiFi + an authenticated round trip already succeeded this
 * wake, so there's nothing new to prove here. Leaves the queued report in place on
 * any failure - NVS storage is cheap and it'll just retry next wake.
 */
inline void sendCrashReportIfPending(OtaHealth& otaHealth, ConfigManager& configManager, float batteryVoltage) {
    if (!otaHealth.hasPendingReport()) return;

    String url = getBaseURL(configManager) + "/crash_report";
    HTTPClient http;
    WiFiClientSecure secureClient;
    beginRequest(http, secureClient, configManager, url);
    http.setTimeout(HTTP_TIMEOUT_MS);
    addCommonHeaders(http, "/crash_report", configManager, batteryVoltage);
    http.addHeader("Content-Type", "application/json");

    String body = otaHealth.getPendingReportJson();
    int httpCode = http.POST(body);
    http.end();

    if (httpCode == HTTP_CODE_OK || httpCode == 201) {
        Serial.println("Crash report uploaded");
        otaHealth.clearPendingReport();
    } else {
        Serial.printf("Crash report upload failed (HTTP %d) - will retry next wake\n", httpCode);
    }
}

inline bool isClockValid(time_t now = time(nullptr)) {
    return now >= VALID_UNIX_TIME;
}

inline void setClockFromEpoch(time_t epochSeconds) {
    struct timeval tv;
    tv.tv_sec = epochSeconds;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
}

inline int32_t getLocalSecondsOfDay(time_t utcNow, int16_t timezoneOffsetMinutes) {
    int64_t localSeconds = static_cast<int64_t>(utcNow) + static_cast<int64_t>(timezoneOffsetMinutes) * 60LL;
    int32_t secondsOfDay = static_cast<int32_t>(localSeconds % 86400LL);
    if (secondsOfDay < 0) {
        secondsOfDay += 86400;
    }
    return secondsOfDay;
}

inline bool isWithinActiveWindow(time_t utcNow, uint8_t startHour, uint8_t endHour, int16_t timezoneOffsetMinutes) {
    if (startHour == endHour) {
        return true;  // Same start/end means always active.
    }

    int32_t secondsOfDay = getLocalSecondsOfDay(utcNow, timezoneOffsetMinutes);
    int32_t startSeconds = static_cast<int32_t>(startHour) * 3600;
    int32_t endSeconds = static_cast<int32_t>(endHour) * 3600;

    if (startHour < endHour) {
        return secondsOfDay >= startSeconds && secondsOfDay < endSeconds;
    }

    return secondsOfDay >= startSeconds || secondsOfDay < endSeconds;
}

inline uint32_t secondsUntilNextActiveWindow(time_t utcNow, uint8_t startHour, int16_t timezoneOffsetMinutes) {
    int32_t secondsOfDay = getLocalSecondsOfDay(utcNow, timezoneOffsetMinutes);
    int32_t startSeconds = static_cast<int32_t>(startHour) * 3600;

    if (secondsOfDay < startSeconds) {
        return static_cast<uint32_t>(startSeconds - secondsOfDay);
    }

    return static_cast<uint32_t>((86400 - secondsOfDay) + startSeconds);
}

inline uint32_t secondsUntilWindowEnd(time_t utcNow, uint8_t startHour, uint8_t endHour, int16_t timezoneOffsetMinutes) {
    if (startHour == endHour) {
        return UINT32_MAX;
    }

    int32_t secondsOfDay = getLocalSecondsOfDay(utcNow, timezoneOffsetMinutes);
    int32_t startSeconds = static_cast<int32_t>(startHour) * 3600;
    int32_t endSeconds = static_cast<int32_t>(endHour) * 3600;

    if (startHour < endHour) {
        return static_cast<uint32_t>(endSeconds - secondsOfDay);
    }

    if (secondsOfDay >= startSeconds) {
        return static_cast<uint32_t>((86400 - secondsOfDay) + endSeconds);
    }

    return static_cast<uint32_t>(endSeconds - secondsOfDay);
}

inline void printClockStatus(ConfigManager& configManager) {
    time_t now = time(nullptr);
    if (!isClockValid(now)) {
        Serial.println("Clock status: invalid (no recent server time sync yet)");
        return;
    }

    int32_t localSeconds = getLocalSecondsOfDay(now, configManager.getTimezoneOffsetMinutes());
    int localHour = localSeconds / 3600;
    int localMinute = (localSeconds % 3600) / 60;
    bool isActive = isWithinActiveWindow(now,
                                         configManager.getActiveStartHour(),
                                         configManager.getActiveEndHour(),
                                         configManager.getTimezoneOffsetMinutes());

    Serial.printf("Clock status: utc=%lld, local=%02d:%02d, active_window=%s\n",
                  static_cast<long long>(now), localHour, localMinute,
                  isActive ? "yes" : "no");
}

inline uint32_t calculateSleepSeconds(ConfigManager& configManager) {
    uint32_t refreshSeconds = static_cast<uint32_t>(configManager.getSleepMinutes()) * 60U;
    time_t now = time(nullptr);

    if (!isClockValid(now)) {
        Serial.println("Clock invalid - using fixed refresh interval for sleep");
        return max(refreshSeconds, static_cast<uint32_t>(MIN_SLEEP_SECONDS));
    }

    uint8_t activeStart = configManager.getActiveStartHour();
    uint8_t activeEnd = configManager.getActiveEndHour();
    int16_t timezoneOffset = configManager.getTimezoneOffsetMinutes();

    if (!isWithinActiveWindow(now, activeStart, activeEnd, timezoneOffset)) {
        uint32_t untilNextWindow = secondsUntilNextActiveWindow(now, activeStart, timezoneOffset);
        Serial.printf("Outside active window - sleeping until next active start in %lu seconds\n", untilNextWindow);
        return max(untilNextWindow, static_cast<uint32_t>(MIN_SLEEP_SECONDS));
    }

    uint32_t untilWindowEnd = secondsUntilWindowEnd(now, activeStart, activeEnd, timezoneOffset);
    if (refreshSeconds < untilWindowEnd) {
        return max(refreshSeconds, static_cast<uint32_t>(MIN_SLEEP_SECONDS));
    }

    uint32_t untilNextWindow = secondsUntilNextActiveWindow(now, activeStart, timezoneOffset);
    Serial.printf("Next refresh would land in quiet hours - sleeping %lu seconds instead\n", untilNextWindow);
    return max(untilNextWindow, static_cast<uint32_t>(MIN_SLEEP_SECONDS));
}

inline bool syncRemoteConfigAndTime(ConfigManager& configManager, RunState& run) {
    String configUrl = getBaseURL(configManager) + DEVICE_CONFIG_ENDPOINT;
    Serial.printf("Fetching device config from: %s\n", configUrl.c_str());

    HTTPClient& http = sharedHttpClient();
    auto sendConfigRequest = [&]() -> int {
        beginRequest(http, sharedSecureClient(), configManager, configUrl);
        http.setTimeout(HTTP_TIMEOUT_MS);
        addCommonHeaders(http, DEVICE_CONFIG_ENDPOINT, configManager, run.batteryVoltage, run.displayStatusToReport);
        // Unsigned, like X-Battery-Voltage (the Worker validates the values). A
        // forged X-Battery-State can send a spurious email and hold back offline
        // alerts, but the Worker caps that at 14 days of silence.
        if (run.batteryState != nullptr) http.addHeader("X-Battery-State", run.batteryState);
        if (run.prevWakeMs > 0) {
            http.addHeader("X-Last-Wake-Ms", String(run.prevWakeMs));
            http.addHeader("X-Last-Refresh-Ms", String(run.prevRefreshMs));
        }
        // Unsigned too: a forger can at worst raise a spurious badge/email.
        if (tlsUnverifiedThisWake()) http.addHeader("X-TLS-Fallback", "1");
        // Only headers named here are readable back (see fetchAndDisplayImage()).
        const char* configHeaderKeys[] = {"X-Response-Signature"};
        http.collectHeaders(configHeaderKeys, 1);
        return http.GET();
    };

    int httpCode = sendConfigRequest();
    // A failed certificate check (not a WiFi/DNS/timeout failure): count it,
    // and once it has lasted long enough on a claimed frame, retry this wake
    // without the check (tls_fallback.h).
    if (httpCode < 0 && configManager.getUseHttps() && !tlsUnverifiedThisWake()) {
        char tlsErrorText[1];
        int tlsError = sharedSecureClient().lastError(tlsErrorText, sizeof(tlsErrorText));
        if (TlsFallback::isCertificateError(tlsError)) {
            configManager.recordTlsCertFailure(run.prevSleepSeconds);
            Serial.printf("Server certificate check failed (mbedtls -0x%04X): %u wake(s), %lu s so far\n",
                          static_cast<unsigned>(-tlsError), configManager.getTlsFailureCount(),
                          static_cast<unsigned long>(configManager.getTlsFailingSeconds()));
            if (TlsFallback::mayFallBack(configManager.getDeviceRegistered(), configManager.getTlsFailureCount(),
                                         configManager.getTlsFailingSeconds())) {
                Serial.println("Falling back to unverified TLS for this wake (frame is claimed; responses and firmware stay signed)");
                http.end();
                closeSharedConnection();
                tlsUnverifiedThisWake() = true;
                httpCode = sendConfigRequest();
            }
        }
    }
    if (httpCode != HTTP_CODE_OK) {
        Serial.printf("Device config fetch failed, HTTP code: %d\n", httpCode);
        http.end();
        // 401 means the server explicitly rejected our signature - the secret
        // it has on file for this MAC doesn't match ours (e.g. NVS was wiped
        // and regenerated a new one after the device was already claimed).
        // Any other failure (network error, timeout, 5xx) says nothing about
        // whether the signature itself is right, so leave the counter alone -
        // see AUTH_FAILURE_CONFIG_MODE_THRESHOLD's comment in config_manager.h.
        // Not over unverified TLS (tls_fallback.h), though: then anyone on the
        // path could answer, and three of these would reset the frame into
        // config mode with its secret back on BLE. A frame really removed from
        // its account waits until it can verify the server again.
        if (httpCode == 401 && !tlsUnverifiedThisWake()) {
            configManager.recordAuthFailure();
        }
        return false;
    }

    String responseSignature = http.header("X-Response-Signature");
    String payload = http.getString();
    http.end();

    // The Worker signs a registered device's config with its secret (see
    // worker/src/lib/response-signature.ts), so a network attacker can't feed
    // it a clock, schedule, firmware offer, bucket wraps - or flip it between
    // registered and unregistered, which would make it resend its secret.
    bool trusted = verifyConfigResponse(configManager.getDeviceSecret(), payload, responseSignature);
    if (!trusted && configManager.getDeviceRegistered()) {
        // Includes the Worker answering "default" (this frame was unregistered
        // from the account): that response is unsigned, and acting on any
        // unsigned say-so would let an attacker do the same. Counted like a 401
        // so a frame that really was removed falls back to config mode after a
        // few wakes (AUTH_FAILURE_CONFIG_MODE_THRESHOLD) instead of being stuck.
        Serial.println("Device config is unsigned or its signature is invalid - ignoring it");
        if (tlsUnverifiedThisWake()) {
            // See the 401 case above: unverified answers never count.
            Serial.println("Not counted as an auth failure (unverified TLS this wake)");
        } else {
            configManager.recordAuthFailure();
        }
        return false;
    }
    // A successful authenticated round trip proves the signature is fine.
    configManager.clearAuthFailures();
    // ...and, if it went through the certificate check, that the chain is fine.
    if (!tlsUnverifiedThisWake()) configManager.clearTlsFailures();

    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, payload);
    if (error) {
        Serial.printf("Failed to parse device config JSON: %s\n", error.c_str());
        return false;
    }

    if (!doc["server_time_epoch"].is<int64_t>()) {
        Serial.println("Device config missing server_time_epoch");
        return false;
    }

    time_t serverEpoch = static_cast<time_t>(doc["server_time_epoch"].as<int64_t>());
    setClockFromEpoch(serverEpoch);
    Serial.printf("Clock synchronized from server epoch: %lld\n", static_cast<long long>(serverEpoch));

    if (!trusted) {
        // Unregistered frame, unsigned config (the Worker holds no secret for
        // it yet): the clock is all we use, exactly as before. Never the
        // registered flag, schedule, firmware offer or bucket keys - none of
        // which an unauthenticated response may set.
        return true;
    }

    const char* deviceId = doc["device_id"] | "";
    bool nowRegistered = strcasecmp(deviceId, getMACAddressClean().c_str()) == 0;
    if (nowRegistered != configManager.getDeviceRegistered()) {
        configManager.setDeviceRegistered(nowRegistered);
    }

    uint16_t refreshMinutes = configManager.getSleepMinutes();
    uint8_t activeStart = configManager.getActiveStartHour();
    uint8_t activeEnd = configManager.getActiveEndHour();
    int16_t timezoneOffset = configManager.getTimezoneOffsetMinutes();
    bool scheduleChanged = false;

    if (doc["refresh_interval_minutes"].is<int>()) {
        int value = doc["refresh_interval_minutes"].as<int>();
        if (value > 0 && value <= 1440 && value != refreshMinutes) {
            refreshMinutes = static_cast<uint16_t>(value);
            scheduleChanged = true;
        }
    }

    if (doc["active_start_hour"].is<int>()) {
        int value = doc["active_start_hour"].as<int>();
        if (value >= 0 && value <= 23 && value != activeStart) {
            activeStart = static_cast<uint8_t>(value);
            scheduleChanged = true;
        }
    }

    if (doc["active_end_hour"].is<int>()) {
        int value = doc["active_end_hour"].as<int>();
        if (value >= 0 && value <= 23 && value != activeEnd) {
            activeEnd = static_cast<uint8_t>(value);
            scheduleChanged = true;
        }
    }

    if (doc["timezone_offset_minutes"].is<int>()) {
        int value = doc["timezone_offset_minutes"].as<int>();
        if (value >= -720 && value <= 840 && value != timezoneOffset) {
            timezoneOffset = static_cast<int16_t>(value);
            scheduleChanged = true;
        }
    }

    if (scheduleChanged) {
        configManager.setConfig(configManager.getServerHost(),
                                configManager.getServerPort(),
                                configManager.getUseHttps(),
                                configManager.getImageEndpoint(),
                                refreshMinutes,
                                activeStart,
                                activeEnd,
                                timezoneOffset);
        Serial.println("Applied schedule overrides from server");
        configManager.printConfig();
    }

    const char* configSource = doc["config_source"] | "none";
    Serial.printf("Remote config source: %s\n", configSource);

    run.firmwareTargetVersion = "";
    run.firmwareTargetSha256 = "";
    run.firmwareTargetSignature = "";
    // An offer with no signature is no offer at all: the frame only ever
    // installs a release signed by the key compiled into it (see
    // verifyFirmwareSignature()), so there is nothing it could do with one.
    if (doc["firmware_version"].is<const char*>() && doc["firmware_sha256"].is<const char*>() &&
        doc["firmware_signature"].is<const char*>()) {
        run.firmwareTargetVersion = doc["firmware_version"].as<String>();
        run.firmwareTargetSha256 = doc["firmware_sha256"].as<String>();
        run.firmwareTargetSignature = doc["firmware_signature"].as<String>();
    }

    // Unwrap every bucket key this device has been assigned, fresh each wake
    // (see RunState::bucketKeys' comment). A bucket key this device can't
    // unwrap (stale wrap from a since-regenerated keypair, corrupt data) is
    // just skipped, not fatal — fetchAndDisplayImage() fails closed for any
    // image from that specific bucket, same as if it weren't assigned at all.
    run.bucketKeyCount = 0;
    if (doc["bucket_keys"].is<JsonArray>()) {
        for (JsonObject entry : doc["bucket_keys"].as<JsonArray>()) {
            if (run.bucketKeyCount >= MAX_BUCKET_KEYS) {
                Serial.println("Warning: more bucket_keys than MAX_BUCKET_KEYS - ignoring the rest");
                break;
            }
            const char* bucketId = entry["bucket_id"] | "";
            int keyVersion = entry["key_version"] | 1;
            String ephemeralPub = entry["ephemeral_pub"] | "";
            String nonce = entry["nonce"] | "";
            String ciphertext = entry["ciphertext"] | "";
            if (!bucketId[0] || !ephemeralPub.length() || !nonce.length() || !ciphertext.length()) continue;

            BucketKey& slot = run.bucketKeys[run.bucketKeyCount];
            if (unwrapBucketKey(configManager, ephemeralPub, nonce, ciphertext, slot.key)) {
                slot.bucketId = bucketId;
                slot.keyVersion = keyVersion;
                run.bucketKeyCount++;
            } else {
                Serial.printf("Failed to unwrap bucket key for bucket %s (version %d) - images from it will fail to decrypt\n",
                              bucketId, keyVersion);
            }
        }
    }

    return true;
}

// A plain timer wakeup is the routine case on every normal-mode cycle - not
// worth a line every few minutes forever. Only prints it when firstBoot is
// true, or the cause is something other than the routine timer (cold boot,
// external/button signal) - both already-notable, non-routine situations.
inline void printWakeupReason(bool firstBoot) {
    esp_sleep_wakeup_cause_t wakeupReason = esp_sleep_get_wakeup_cause();
    if (!firstBoot && wakeupReason == ESP_SLEEP_WAKEUP_TIMER) {
        return;
    }
    switch (wakeupReason) {
        case ESP_SLEEP_WAKEUP_TIMER:
            Serial.println("Wakeup caused by timer");
            break;
        case ESP_SLEEP_WAKEUP_EXT0:
            Serial.println("Wakeup caused by external signal (RTC_IO)");
            break;
        case ESP_SLEEP_WAKEUP_EXT1:
            Serial.println("Wakeup caused by external signal (RTC_CNTL)");
            break;
        default:
            Serial.printf("Wakeup was not from deep sleep (code: %d)\n", wakeupReason);
            break;
    }
}

/**
 * True only for a genuine deep-sleep timer/pin wakeup — false for a cold boot
 * (power-on, reset button, fresh flash).
 */
inline bool wasDeepSleepWakeup() {
    esp_sleep_wakeup_cause_t wakeupReason = esp_sleep_get_wakeup_cause();
    return wakeupReason == ESP_SLEEP_WAKEUP_TIMER ||
           wakeupReason == ESP_SLEEP_WAKEUP_EXT0 ||
           wakeupReason == ESP_SLEEP_WAKEUP_EXT1;
}

#define CONFIG_BUTTON_HOLD_MS 1000

// Boards whose config button reads HIGH when pressed (e.g. the 133c02-7in09
// dev kit's SW2) define PIN_BUTTON_ACTIVE_HIGH; the default is active LOW with
// the internal pull-up, as on EE02/EE04.
#ifdef PIN_BUTTON_ACTIVE_HIGH
#define CONFIG_BUTTON_PRESSED_LEVEL HIGH
#define CONFIG_BUTTON_PIN_MODE INPUT_PULLDOWN
#else
#define CONFIG_BUTTON_PRESSED_LEVEL LOW
#define CONFIG_BUTTON_PIN_MODE INPUT_PULLUP
#endif

inline bool checkConfigButton() {
    pinMode(PIN_BUTTON_1, CONFIG_BUTTON_PIN_MODE);

    if (digitalRead(PIN_BUTTON_1) == CONFIG_BUTTON_PRESSED_LEVEL) {
        Serial.println("Config button pressed - hold for 1 second to enter config mode...");

        uint32_t startTime = millis();
        while (digitalRead(PIN_BUTTON_1) == CONFIG_BUTTON_PRESSED_LEVEL) {
            if (millis() - startTime >= CONFIG_BUTTON_HOLD_MS) {
                Serial.println("*** CONFIG BUTTON HELD - Entering config mode ***");
                return true;
            }
            delay(50);
        }
        Serial.println("Button released too early - continuing normal operation");
    }

    return false;
}

inline bool connectWiFi(ConfigManager& configManager, RtcState& rtc) {
    String ssid = configManager.getWifiSsid();
    if (ssid.length() == 0) {
        Serial.println("No WiFi credentials configured - skipping connect attempt");
        return false;
    }

    WiFi.mode(WIFI_STA);
    String password = configManager.getWifiPassword();

    // Fast reconnect: skip the AP scan by reusing the channel/BSSID we associated
    // with last time (cached in RTC memory, so it survives deep sleep).
    if (rtc.haveLastAp) {
        Serial.printf("Connecting to WiFi: %s (fast reconnect, channel %d)\n", ssid.c_str(), rtc.lastApChannel);
        WiFi.begin(ssid.c_str(), password.c_str(), rtc.lastApChannel, rtc.lastApBssid);

        uint32_t fastStart = millis();
        while (WiFi.status() != WL_CONNECTED) {
            delay(100);
            if (millis() - fastStart > WIFI_FAST_RECONNECT_TIMEOUT_MS) {
                Serial.println("\nFast reconnect failed - falling back to full scan");
                WiFi.disconnect();
                rtc.haveLastAp = false;
                break;
            }
        }
    }

    if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("Connecting to WiFi: %s\n", ssid.c_str());
        WiFi.begin(ssid.c_str(), password.c_str());

        uint32_t startTime = millis();
        while (WiFi.status() != WL_CONNECTED) {
            delay(500);
            Serial.print(".");

            if (millis() - startTime > WIFI_TIMEOUT_MS) {
                Serial.println("\nWiFi connection timeout!");
                return false;
            }
        }
        Serial.println();
    }

    Serial.printf("Connected! IP: %s\n", WiFi.localIP().toString().c_str());

    uint8_t* bssid = WiFi.BSSID();
    if (bssid != nullptr) {
        memcpy(rtc.lastApBssid, bssid, sizeof(rtc.lastApBssid));
        rtc.lastApChannel = WiFi.channel();
        rtc.haveLastAp = true;
    }

    return true;
}

inline void disconnectWiFi() {
    // Every way out of a wake goes through here, including into config mode,
    // where BLE needs the RAM a kept-alive TLS session would still hold.
    closeSharedConnection();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println("WiFi disconnected");
}

/** Reads exactly `len` bytes from `stream` into `buf`, same
 *  connected/stall-timeout convention the rest of this file uses. Returns
 *  false (having read a possibly-partial amount) on disconnect/stall. */
inline bool readExactlyFromStream(WiFiClient* stream, HTTPClient& http, uint8_t* buf, size_t len, uint32_t stallTimeoutMs) {
    size_t bytesRead = 0;
    uint32_t lastDataTime = millis();
    while (bytesRead < len && http.connected()) {
        size_t available = stream->available();
        if (available > 0) {
            size_t toRead = min(available, len - bytesRead);
            size_t n = stream->readBytes(buf + bytesRead, toRead);
            bytesRead += n;
            lastDataTime = millis();
        }
        yield();
        if (millis() - lastDataTime > stallTimeoutMs) break;
    }
    return bytesRead == len;
}

// Ciphertext is pulled off the network and through mbedtls_gcm_update() this
// many bytes at a time - must be a multiple of 16 (the AES block size), since
// mbedtls_gcm_update() requires every call except the last before
// mbedtls_gcm_finish() to be block-aligned. Deliberately small and fixed
// (not scaled to the image buffer): this is the whole point of the streaming
// approach over the old decrypt-into-a-second-buffer-then-inflate shape -
// EE04 (no PSRAM, ~320KB internal SRAM) can afford two of these on the stack
// but not a second full 384-960KB buffer alongside the display's own.
#define GCM_INFLATE_CHUNK_SIZE 512

/**
 * Streams `cipherLen` bytes of AES-256-GCM ciphertext through `readExact`
 * (must fill the given buffer with exactly the requested byte count, or
 * return false) GCM_INFLATE_CHUNK_SIZE bytes at a time, decrypting each chunk
 * via the streaming mbedtls_gcm_update() (never mbedtls_gcm_auth_decrypt(),
 * which needs the whole ciphertext contiguously in one buffer) into a small
 * scratch buffer, then either copies it (`inflateIt` false - packed_encoding
 * "identity") or DEFLATE-raw-inflates it (`inflateIt` true - "deflate-raw",
 * via tinfl_decompress() with TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF, so
 * `outBuf` itself serves as the inflate window with no second allocation)
 * straight into `outBuf`.
 *
 * `gcmCtx` must already have had mbedtls_gcm_starts(MBEDTLS_GCM_DECRYPT, ...)
 * called on it, and the caller must call mbedtls_gcm_finish() and compare its
 * output against the stream's trailing 16-byte tag BEFORE trusting anything
 * written to `outBuf` or calling display.refresh() - this function only
 * moves/transforms bytes, it never itself checks authenticity (the tag isn't
 * even available until every ciphertext byte has passed through
 * mbedtls_gcm_update(), i.e. until after this function returns).
 *
 * Returns false on any failure (read/stall, GCM error, malformed or
 * oversized-for-outBuf deflate stream) - having possibly already written
 * partial/not-yet-authenticated bytes into outBuf, same "leave it
 * undisplayed, retry next wake" contract every other failure path in
 * fetchAndDisplayImage() already uses.
 *
 * sizeof(tinfl_decompressor) is ~11KB (mostly its three Huffman fast-lookup
 * tables) - real measurement, not a guess: a first version of this function
 * declared it as an ordinary local variable, which built fine (PlatformIO's
 * reported RAM usage only counts .data/.bss, not stack) but would have blown
 * clean through the Arduino-ESP32 core's entire 8192-byte default loop-task
 * stack (CONFIG_ARDUINO_LOOP_STACK_SIZE) on its own, before even accounting
 * for HTTPClient/WiFiClientSecure/TLS's own stack usage in the same call
 * chain - caught by actually computing sizeof() and checking the default
 * stack size, not assumed safe from "the build succeeded." `static` moves it
 * off the stack into .bss instead (a fixed, one-time RAM cost, visible in
 * PlatformIO's own size report), which is safe here specifically because
 * this function is never reentrant or called concurrently - one FreeRTOS
 * task (the Arduino loop task), one call per wake, always run to completion
 * (return or fall through) before the next call.
 */
template <typename ReadExactFn>
inline bool decryptChunksInflate(mbedtls_gcm_context& gcmCtx, size_t cipherLen, bool inflateIt, ReadExactFn readExact,
                                  uint8_t* outBuf, size_t outCapacity, size_t& outWritten) {
    uint8_t cipherChunk[GCM_INFLATE_CHUNK_SIZE];
    uint8_t plainChunk[GCM_INFLATE_CHUNK_SIZE];
    static tinfl_decompressor inflator;
    if (inflateIt) tinfl_init(&inflator);
    size_t remaining = cipherLen;
    outWritten = 0;

    while (remaining > 0) {
        size_t n = remaining < GCM_INFLATE_CHUNK_SIZE ? remaining : GCM_INFLATE_CHUNK_SIZE;
        if (!readExact(cipherChunk, n)) return false;
        if (mbedtls_gcm_update(&gcmCtx, n, cipherChunk, plainChunk) != 0) return false;
        remaining -= n;

        if (!inflateIt) {
            if (outWritten + n > outCapacity) return false;
            memcpy(outBuf + outWritten, plainChunk, n);
            outWritten += n;
            continue;
        }

        size_t inOfs = 0;
        while (inOfs < n) {
            size_t inSize = n - inOfs;
            size_t outSize = outCapacity - outWritten;
            // HAS_MORE_INPUT reflects whether more CIPHERTEXT chunks remain overall
            // (not just more of this already-decrypted chunk) - tinfl only needs to
            // know whether asking for another byte could ever succeed.
            uint32_t flags = (uint32_t)TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF |
                              (remaining > 0 ? (uint32_t)TINFL_FLAG_HAS_MORE_INPUT : 0);
            tinfl_status st = tinfl_decompress(&inflator, plainChunk + inOfs, &inSize, outBuf,
                                                outBuf + outWritten, &outSize, flags);
            inOfs += inSize;
            outWritten += outSize;

            if (st == TINFL_STATUS_DONE) return remaining == 0;
            if (st < 0) return false;  // TINFL_STATUS_FAILED*/BAD_PARAM/ADLER32_MISMATCH
            if (st == TINFL_STATUS_HAS_MORE_OUTPUT) return false;  // would overflow outBuf - reject
            if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
                if (inOfs < n) return false;  // shouldn't happen: see tinfl's own contract
                break;                        // go read the next ciphertext chunk
            }
            // else: loop again with whatever's left of this already-decrypted chunk
        }
    }
    return true;
}

/**
 * Fetches the pending image, folding the old separate hash pre-check into this
 * same request via ?known_hash= (see worker/src/routes/image-packed.ts). A 304
 * means the server confirmed the image is unchanged; the display buffer is only
 * allocated and display.begin() only called once we know we actually have bytes
 * to show.
 *
 * The response body is AES-256-GCM ciphertext (12-byte nonce || ciphertext ||
 * 16-byte tag — see root CLAUDE.md's encrypted-buckets plan) of either the
 * plain packed 4bpp buffer ("identity") or that buffer DEFLATE-raw-compressed
 * ("deflate-raw" - see packed-blob compression in the same plan section),
 * selected by the X-Packed-Encoding response header.
 *
 * For "identity", Content-Length is exactly display.getBufferSize() + 28, and
 * the ciphertext is streamed directly into the display's own buffer (decrypted
 * in place afterward via one-shot mbedtls_gcm_auth_decrypt() - AES-GCM's
 * CTR-mode keystream XOR is safe to apply in place) exactly as before this
 * feature existed - zero extra allocation, only the 12-byte nonce and 16-byte
 * tag need their own (trivial, stack) buffers.
 *
 * For "deflate-raw", the compressed ciphertext's length isn't known ahead of
 * time (it varies per image) and can't be validated with an exact match, only
 * a sane upper bound (it must be smaller than the uncompressed buffer, or
 * compression wouldn't have been worth shipping - see client/compress.ts).
 * It's decrypted+inflated in small fixed-size chunks (decryptChunksInflate()
 * above, via mbedtls's streaming GCM API) straight into the display buffer,
 * since a second full-size buffer to hold ciphertext contiguously wouldn't
 * fit on a PSRAM-less board (EE04).
 *
 * Either way, the GCM tag is fully verified (mbedtls_gcm_auth_decrypt()'s
 * return code for "identity"; a manual compare against mbedtls_gcm_finish()'s
 * output for "deflate-raw", since the streaming API can't produce a tag until
 * every ciphertext byte has passed through) before display.refresh() is ever
 * called: on a mismatch, the buffer may hold not-yet-authenticated (and, for
 * "deflate-raw", not even fully inflated) bytes, so this returns FAILED
 * without presenting them, same as an incomplete download today.
 */
template <typename DisplayT>
ImageFetchResult fetchAndDisplayImage(DisplayT& display, ConfigManager& configManager, RtcState& rtc, RunState& run) {
    String url = configManager.getFullURL();
    // The low-battery final refresh always downloads: a 304 would leave
    // nothing to draw the battery icon on.
    if (rtc.lastImageHash[0] != '\0' && !run.lowBatteryIcon) {
        url += (url.indexOf('?') >= 0 ? "&" : "?");
        url += "known_hash=";
        url += rtc.lastImageHash;
    }
    Serial.printf("Fetching image from: %s\n", url.c_str());

    HTTPClient& http = sharedHttpClient();
    beginRequest(http, sharedSecureClient(), configManager, url);
    http.setTimeout(IMAGE_INITIAL_RESPONSE_TIMEOUT_MS);
    addCommonHeaders(http, configManager.getImageEndpoint(), configManager, run.batteryVoltage);

    // ESP32's HTTPClient only surfaces header(name) values for names
    // registered here - unregistered headers read back as "". (The
    // simulator's HTTPClient stub returns every response header, so this
    // real-core behavior never showed up in simulator testing.) Without
    // this, X-Packed-Encoding read as empty and a compressed image body was
    // misidentified as identity encoding; X-Bucket-Id/X-Device-ID similarly
    // broke plaintext-image detection, and known_hash/304 never worked.
    const char* responseHeaderKeys[] = {
        "X-Image-Hash", "X-Image-Name", "X-Device-ID",
        "X-Bucket-Id", "X-Bucket-Key-Version", "X-Packed-Encoding",
        "X-Body-Kind", "X-Body-Sha256", "X-Response-Signature",
    };
    http.collectHeaders(responseHeaderKeys, sizeof(responseHeaderKeys) / sizeof(responseHeaderKeys[0]));

    int httpCode = http.GET();

    if (httpCode == 304) {
        Serial.println("Server reports image unchanged (304) - skipping download");
        http.end();
        return ImageFetchResult::UNCHANGED;
    }

    if (httpCode != HTTP_CODE_OK) {
        Serial.printf("HTTP GET failed, code: %d\n", httpCode);
        http.end();
        return ImageFetchResult::FAILED;
    }

    String responseImageHash = http.header("X-Image-Hash");
    String responseImageName = http.header("X-Image-Name");
    String responseDeviceId = http.header("X-Device-ID");
    String responseBucketId = http.header("X-Bucket-Id");
    // Absent (older server) means version 1 - the only version that existed
    // before bucket-key rotation (migrations/0016) did. A device mid-rotation
    // can hold two wraps for the SAME bucketId (old and new key_version), so
    // this header is what disambiguates which one decrypts THIS image.
    int responseKeyVersion = http.header("X-Bucket-Key-Version").length() > 0
        ? http.header("X-Bucket-Key-Version").toInt()
        : 1;
    // Absent (older server, or the unregistered-device QR-registration
    // response) means "identity" - the only encoding that existed before this
    // header did.
    String responsePackedEncoding = http.header("X-Packed-Encoding");
    bool useDeflate = responsePackedEncoding == "deflate-raw";
    // Both the unregistered-device "scan to register" QR screen AND the
    // registered-but-no-bucket-assigned "no images yet" QR screen
    // (qr-registration.ts's renderRegistrationBuffer()/renderNoBucketBuffer(),
    // both built on the same plaintext renderQrScreenBuffer()) are plaintext,
    // exact-buffer-size bytes - there's no bucket key to encrypt either one
    // under (no claimed device yet, or no bucket to source a key from at
    // all). X-Device-ID: default is the sentinel resolveDeviceKey()/
    // DEFAULT_DEVICE_KEY use server-side for the first case; the second case
    // sends the device's real X-Device-ID but omits X-Bucket-Id entirely
    // (there's no bucket to name), which is what distinguishes it here.
    // Together these flag "no GCM envelope, skip the bucket-key requirement
    // entirely" for every other (encrypted) response below.
    bool isRegistrationImage = responseDeviceId == "default";
    bool isNoBucketImage = !isRegistrationImage && responseBucketId.length() == 0;
    bool isPlaintextImage = isRegistrationImage || isNoBucketImage;

    // A REGISTERED frame never decides "no GCM envelope" from unauthenticated
    // headers: the Worker signs them (worker/src/lib/response-signature.ts), so
    // stripping X-Bucket-Id to slip a body past the tag check no longer works.
    // The signed X-Body-Kind says whether this is ciphertext or a plaintext
    // screen; a plaintext screen's signed SHA-256 is checked below before it is
    // shown. (An unregistered frame has no secret on the Worker yet - it keeps
    // the old behaviour, and its only possible content is the registration QR.)
    const bool registered = configManager.getDeviceRegistered();
    String signedBodySha256 = http.header("X-Body-Sha256");
    if (registered) {
        String bodyKind = http.header("X-Body-Kind");
        bool signatureOk = verifyImageResponse(configManager.getDeviceSecret(), responseDeviceId, responseBucketId,
                                               http.header("X-Bucket-Key-Version"), responsePackedEncoding,
                                               responseImageHash, http.getSize(), bodyKind, signedBodySha256,
                                               http.header("X-Response-Signature"));
        if (!signatureOk || (bodyKind != "enc" && bodyKind != "plain") ||
            (bodyKind == "enc" && responseBucketId.length() == 0) ||
            (bodyKind == "plain" && signedBodySha256.length() != 64)) {
            Serial.println("Image response is unsigned or its signature is invalid - not showing it");
            http.end();
            return ImageFetchResult::FAILED;
        }
        isPlaintextImage = bodyKind == "plain";
    }
    if (responseImageName.length() > 0 || responseImageHash.length() > 0 || responseDeviceId.length() > 0) {
        Serial.printf("Response headers: X-Image-Name=%s, X-Image-Hash=%s, X-Device-ID=%s, X-Bucket-Id=%s, X-Bucket-Key-Version=%d, X-Packed-Encoding=%s\n",
                      responseImageName.length() > 0 ? responseImageName.c_str() : "(none)",
                      responseImageHash.length() > 0 ? responseImageHash.c_str() : "(none)",
                      responseDeviceId.length() > 0 ? responseDeviceId.c_str() : "(none)",
                      responseBucketId.length() > 0 ? responseBucketId.c_str() : "(none)",
                      responseKeyVersion,
                      responsePackedEncoding.length() > 0 ? responsePackedEncoding.c_str() : "(none)");
    }

    const uint8_t* bucketKey = nullptr;
    if (!isPlaintextImage) {
        for (int i = 0; i < run.bucketKeyCount; i++) {
            if (responseBucketId == run.bucketKeys[i].bucketId && responseKeyVersion == run.bucketKeys[i].keyVersion) {
                bucketKey = run.bucketKeys[i].key;
                break;
            }
        }
        if (!bucketKey) {
            Serial.printf("No unwrapped key for bucket %s at version %d - can't decrypt this image (see syncRemoteConfigAndTime's log)\n",
                          responseBucketId.c_str(), responseKeyVersion);
            http.end();
            return ImageFetchResult::FAILED;
        }
    }

    int contentLength = http.getSize();
    int cipherLen = contentLength - 12 /* nonce */ - 16 /* tag */;
    bool contentLengthOk;
    if (isPlaintextImage) {
        // No nonce/tag envelope on this one - the body is the raw packed
        // buffer, exactly bufferSize bytes.
        contentLengthOk = contentLength == (int)display.getBufferSize();
    } else if (useDeflate) {
        // Compressed length varies per image and isn't known ahead of time -
        // only a sane upper bound is checkable: it must be positive, and
        // smaller than the uncompressed buffer (client/compress.ts only ever
        // ships "deflate-raw" when it measured a meaningful size reduction -
        // see PACKED_COMPRESSION_MIN_SAVINGS_FRACTION - so a compressed body
        // that isn't actually smaller indicates a corrupt/malicious response).
        contentLengthOk = cipherLen > 0 && (size_t)cipherLen <= display.getBufferSize();
    } else {
        contentLengthOk = cipherLen == (int)display.getBufferSize();
    }
    Serial.printf("Content length: %d bytes (cipher %d, encoding %s)\n", contentLength, cipherLen,
                  useDeflate ? "deflate-raw" : "identity");

    if (!contentLengthOk) {
        Serial.printf("Invalid content length: %d (cipher %d) for encoding %s\n", contentLength, cipherLen,
                      useDeflate ? "deflate-raw" : "identity");
        http.end();
        return ImageFetchResult::FAILED;
    }

    // Stream ciphertext directly into (or, for "deflate-raw", straight through
    // decrypt+inflate into) the display's own buffer rather than a separate
    // temp allocation + copy - on a PSRAM-less board (EE04) a second
    // full-size buffer alongside the display's own wouldn't reliably fit in
    // ~320KB of internal SRAM once WiFi/TLS/BLE overhead is accounted for,
    // and it's wasted PSRAM churn on EE02 too. display.begin() must run
    // first so the buffer is actually allocated/valid before writing into it.
    if (!display.begin()) {
        Serial.println("Display initialization failed!");
        http.end();
        return ImageFetchResult::FAILED;
    }
    uint8_t* imageBuffer = display.getBuffer();
    size_t bufferSize = display.getBufferSize();

    WiFiClient* stream = http.getStreamPtr();
    uint32_t startTime = millis();

    uint8_t nonce[12];
    // Plaintext responses (see isPlaintextImage above) have no nonce/tag
    // envelope at all - nothing to read or set up a GCM key for.
    bool ok = isPlaintextImage || readExactlyFromStream(stream, http, nonce, sizeof(nonce), IMAGE_STALL_TIMEOUT_MS);

    mbedtls_gcm_context gcmCtx;
    mbedtls_gcm_init(&gcmCtx);
    int gcmRc = 0;
    if (!isPlaintextImage) {
        gcmRc = ok ? mbedtls_gcm_setkey(&gcmCtx, MBEDTLS_CIPHER_ID_AES, bucketKey, 256) : -1;
        ok = ok && gcmRc == 0;
    }

    size_t bodyBytesRead = 0;   // "identity"/plaintext: raw bytes read into imageBuffer
    size_t plaintextWritten = 0;  // "deflate-raw": plaintext bytes decryptChunksInflate() produced
    if (ok && (isPlaintextImage || !useDeflate)) {
        // Unchanged from before this feature existed: read exactly bufferSize
        // bytes straight into imageBuffer - ciphertext to be decrypted in
        // place below, or (isPlaintextImage) already-plaintext bytes.
        uint32_t lastDataTime = millis();
        while (bodyBytesRead < bufferSize && http.connected()) {
            size_t available = stream->available();
            if (available > 0) {
                size_t toRead = min(available, bufferSize - bodyBytesRead);
                size_t n = stream->readBytes(imageBuffer + bodyBytesRead, toRead);
                bodyBytesRead += n;
                lastDataTime = millis();
                if ((bodyBytesRead % 102400) == 0) {
                    Serial.printf("Downloaded: %d / %d bytes\n", bodyBytesRead, bufferSize);
                }
            }
            yield();
            if (millis() - lastDataTime > IMAGE_STALL_TIMEOUT_MS) {
                Serial.printf("Download stalled - no data for %u ms\n", IMAGE_STALL_TIMEOUT_MS);
                break;
            }
        }
        ok = bodyBytesRead == bufferSize;
    } else if (ok) {
        ok = mbedtls_gcm_starts(&gcmCtx, MBEDTLS_GCM_DECRYPT, nonce, sizeof(nonce), nullptr, 0) == 0;
        if (ok) {
            auto readExact = [&](uint8_t* buf, size_t len) {
                return readExactlyFromStream(stream, http, buf, len, IMAGE_STALL_TIMEOUT_MS);
            };
            ok = decryptChunksInflate(gcmCtx, (size_t)cipherLen, /*inflateIt=*/true, readExact, imageBuffer,
                                       bufferSize, plaintextWritten);
            if (ok && plaintextWritten != bufferSize) {
                Serial.printf("Inflated %u bytes, expected exactly %u - rejecting\n", (unsigned)plaintextWritten,
                              (unsigned)bufferSize);
                ok = false;
            }
        }
    }

    uint8_t tag[16];
    if (ok && !isPlaintextImage) ok = readExactlyFromStream(stream, http, tag, sizeof(tag), IMAGE_STALL_TIMEOUT_MS);

    http.end();

    Serial.printf("Downloaded %d bytes in %lu ms\n",
                  isPlaintextImage ? (int)bodyBytesRead
                                      : (int)(sizeof(nonce) + (useDeflate ? (size_t)cipherLen : bodyBytesRead) + sizeof(tag)),
                  millis() - startTime);

    if (!ok) {
        Serial.println("Incomplete/failed download! Display buffer may hold partial/undecrypted or "
                        "not-yet-authenticated bytes - will retry next wake since lastImageHash is left unset below.");
        mbedtls_gcm_free(&gcmCtx);
        // display.begin() above already powered the panel on - power it back
        // down without drawing anything, or it stays powered (and draining
        // battery) for the whole sleep interval on a board with no
        // PIN_POWER rail-cut (e.g. EE04).
        display.sleep();
        return ImageFetchResult::FAILED;
    }

    if (isPlaintextImage) {
        // Already plaintext, so there is no GCM tag. A registered frame
        // instead checks the body against the SHA-256 the Worker signed; only
        // an unregistered frame (the registration QR, nothing secret to
        // protect) shows it unchecked.
        if (registered) {
            uint8_t digest[32];
            sha256Once(imageBuffer, bufferSize, digest);
            if (!hexEqualsConstantTime(bytesToHex(digest, sizeof(digest)), signedBodySha256)) {
                Serial.println("Plaintext screen doesn't match its signed SHA-256 - not showing it");
                gcmRc = -1;
            }
        }
    } else if (!useDeflate) {
        // Decrypts imageBuffer in place (safe: AES-GCM's CTR-mode keystream XOR
        // doesn't need input/output to differ) only once the tag has verified -
        // never trust/present ciphertext-shaped bytes as if they were the real
        // plaintext.
        gcmRc = mbedtls_gcm_auth_decrypt(&gcmCtx, bufferSize, nonce, sizeof(nonce), nullptr, 0, tag, sizeof(tag),
                                          imageBuffer, imageBuffer);
    } else {
        // The streaming API can't produce a tag until every ciphertext byte has
        // passed through mbedtls_gcm_update() (already done above, inside
        // decryptChunksInflate()) - compare it ourselves rather than trusting
        // whatever tinfl already wrote into imageBuffer.
        uint8_t computedTag[16];
        gcmRc = mbedtls_gcm_finish(&gcmCtx, computedTag, sizeof(computedTag));
        if (gcmRc == 0) {
            uint8_t diff = 0;
            for (int i = 0; i < 16; i++) diff |= (uint8_t)(computedTag[i] ^ tag[i]);
            if (diff != 0) gcmRc = MBEDTLS_ERR_GCM_AUTH_FAILED;
        }
    }
    mbedtls_gcm_free(&gcmCtx);
    if (gcmRc != 0) {
        Serial.printf("Image decryption/authentication failed (%d) - not displaying, will retry next wake\n", gcmRc);
        display.sleep();
        return ImageFetchResult::FAILED;
    }

    if (run.lowBatteryIcon) {
        Serial.println("Battery critical - drawing the battery icon on this (final) image");
        BatteryIcon::draw(display);
    }

    // Nothing after the download needs the network: drop WiFi before the
    // ~30s refresh rather than after it. Saves the radio's idle current for
    // the whole refresh and lowers the peak draw while the panel's booster is
    // running - the moment a weak battery browns out.
    closeSharedConnection();
    disconnectWiFi();

    uint32_t refreshStart = millis();
    display.refresh();
    rtc.lastRefreshMs = millis() - refreshStart;

    // A refresh that never saw BUSY (no panel) or never got it released must not
    // count as "displayed": clearing the committed hash makes every wake refetch
    // and retry (one attempt per wake, never within a wake), which is also what
    // lets a reconnected panel report recovery. Otherwise the next /image_packed
    // would match the hash and 304 forever.
    RefreshStatus refreshStatus = display.lastRefreshStatus();
    recordRefreshStatus(rtc, refreshStatus);
    if (refreshStatus == RefreshStatus::NoBusy || refreshStatus == RefreshStatus::Timeout) {
        Serial.printf("Display refresh looks faulty (%s) - not committing image hash, will retry next wake\n",
                      refreshStatusName(refreshStatus));
        rtc.lastImageHash[0] = '\0';
        return ImageFetchResult::UPDATED;
    }

    if (responseImageHash.length() == 16) {
        strncpy(rtc.lastImageHash, responseImageHash.c_str(), 16);
        rtc.lastImageHash[16] = '\0';
    } else {
        Serial.println("Warning: response had no X-Image-Hash - next wake will re-fetch this image");
    }
    Serial.printf("Committed displayed image hash: %s\n", rtc.lastImageHash[0] ? rtc.lastImageHash : "(none)");

    return ImageFetchResult::UPDATED;
}

/**
 * Pins that must stay LOW through deep sleep: the panel's power switch and the
 * battery divider's enable. In deep sleep the chip stops driving its pads, so
 * a plain digitalWrite(LOW) before sleeping only lasts until the chip is
 * asleep; after that the pin floats (or follows a board pull-up) and can
 * leave the panel rail or the divider partly on for the whole night. Battery
 * history from a field EE02 showed sleep using about half the battery, far
 * more than the ESP32's own deep-sleep current. gpio_hold_en() latches the
 * pad; gpio_deep_sleep_hold_en() extends that through deep sleep for the
 * digital pads (GPIO43).
 *
 * A held pad ignores every write until released, so each board's setup()
 * calls releaseSleepHolds() before anything (display, ADC) touches these pins.
 */
inline void holdPinLow(int pin) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    gpio_hold_en(static_cast<gpio_num_t>(pin));
}

inline void releaseSleepHolds() {
    // Configure LOW while still held, then release: the pad goes straight from
    // held-LOW to driven-LOW with no floating moment in between.
#ifdef PIN_POWER
    pinMode(PIN_POWER, OUTPUT);
    digitalWrite(PIN_POWER, LOW);
    gpio_hold_dis(static_cast<gpio_num_t>(PIN_POWER));
#endif
#ifdef PIN_ADC_ENABLE
    pinMode(PIN_ADC_ENABLE, OUTPUT);
    digitalWrite(PIN_ADC_ENABLE, LOW);
    gpio_hold_dis(static_cast<gpio_num_t>(PIN_ADC_ENABLE));
#endif
    gpio_deep_sleep_hold_dis();
}

/**
 * Manual escape from the low-battery hold: entering config mode (button held
 * at boot, or re-provisioning) clears it, so a frame can't be stuck holding
 * because of a battery reading that never recovers. If the battery really is
 * empty, the next wake latches again.
 */
inline void clearBatteryHold(ConfigManager& configManager) {
    configManager.setBatteryHold(false);
    configManager.setBatteryReportRetries(0);
    configManager.setBatteryFloorReported(false);
}

inline void enterDeepSleep(uint32_t sleepSeconds, RtcState& rtc) {
    uint32_t sleepMinutes = sleepSeconds / 60;
    uint32_t remainderSeconds = sleepSeconds % 60;
    Serial.printf("Entering deep sleep for %lu minutes %lu seconds...\n", sleepMinutes, remainderSeconds);

    uint64_t sleepTime = static_cast<uint64_t>(sleepSeconds) * 1000000ULL;
    esp_sleep_enable_timer_wakeup(sleepTime);

#ifdef PIN_POWER
    // Display power off (boards with a power-enable pin), and kept off. With
    // the rail cut, stop driving the panel's inputs too:
    // gpio_deep_sleep_hold_en() holds *every* digital pad at its current
    // state, and a control line held HIGH into an unpowered panel back-feeds
    // it all night through its input protection diodes. (EE02's driver already
    // released them after its refresh; this covers every path and board.)
    holdPinLow(PIN_POWER);
    const int panelSignalPins[] = {PIN_CS_MASTER, PIN_CS_SLAVE, PIN_DC, PIN_RESET, PIN_SPI_CLK, PIN_SPI_MOSI};
    for (int pin : panelSignalPins) pinMode(pin, INPUT);
#endif
#ifdef PIN_ADC_ENABLE
    holdPinLow(PIN_ADC_ENABLE);
#endif
    gpio_deep_sleep_hold_en();

    rtc.lastWakeMs = millis();
    rtc.lastSleepSeconds = sleepSeconds;
    rtc.telemetryMagic = RTC_TELEMETRY_MAGIC;
    Serial.printf("Awake for %lu ms (refresh %lu ms)\n", static_cast<unsigned long>(rtc.lastWakeMs),
                  static_cast<unsigned long>(rtc.lastRefreshMs));

    Serial.println("Going to sleep now...");
    Serial.flush();
    esp_deep_sleep_start();
}

// runNormalMode()'s outcome: SLEEPING covers every path that already put the
// device into deep sleep (or, for a firmware OTA, already rebooted) - the
// normal case on real hardware, which never returns from either. NEEDS_
// PROVISIONING is the one path that deliberately skips deep sleep: the caller
// (each board's own main.cpp) must call its own runConfigMode() instead - see
// that function's own "never returns" comment.
enum class NormalModeResult { SLEEPING, NEEDS_PROVISIONING };

/**
 * The full normal-operation wake cycle: WiFi, device_config/time sync, OTA
 * check, quiet-hours check, image fetch/display, sleep. Each board's own
 * main.cpp calls this from setup() after handling config-mode/first-boot
 * cases itself (those still need board-specific display layout - see
 * showConfigModeScreen() in each board's main.cpp).
 */
template <typename DisplayT>
NormalModeResult runNormalMode(DisplayT& display, ConfigManager& configManager, OtaHealth& otaHealth, RtcState& rtc, RunState& run) {
    Serial.println("\n========================================");
    Serial.println("NORMAL OPERATION MODE");
    Serial.println("========================================\n");

    // The previous wake's length, for X-Last-Wake-Ms; then start this one's.
    if (rtc.telemetryMagic == RTC_TELEMETRY_MAGIC) {
        run.prevWakeMs = rtc.lastWakeMs;
        run.prevRefreshMs = rtc.lastRefreshMs;
        run.prevSleepSeconds = rtc.lastSleepSeconds;
    }
#if !defined(ESP_PLATFORM)
    // Simulator only: its RTC memory doesn't survive between runs, so the e2e
    // suite says how long the "previous sleep" was (tls_fallback.h's clock).
    if (const char* s = getenv("SIM_PREV_SLEEP_S")) run.prevSleepSeconds = static_cast<uint32_t>(strtoul(s, nullptr, 10));
#endif
    rtc.telemetryMagic = 0;
    rtc.lastWakeMs = 0;
    rtc.lastRefreshMs = 0;
    rtc.lastSleepSeconds = 0;

    // Read battery voltage before WiFi (ADC can be noisy during WiFi), and
    // before anything heavy: it decides what this wake may do.
    float rawBatteryVoltage = -1.0f;
    run.batteryVoltage = readBatteryVoltage(&rawBatteryVoltage);
    run.displayStatusToReport = displayStatusToReport(rtc);

    const bool brownoutReset = esp_reset_reason() == ESP_RST_BROWNOUT;
    const bool wasHolding = configManager.getBatteryHold();
    // External power (> 5V on the divider) isn't a battery reading, but for the
    // hold it means "plugged in": let decide() see it, so it resumes.
    const float guardVoltage =
        rawBatteryVoltage > BATTERY_EXTERNAL_POWER_VOLTAGE ? rawBatteryVoltage : run.batteryVoltage;
    BatteryGuard::Action battery =
        BatteryGuard::decide(guardVoltage, wasHolding, brownoutReset, configManager.getBatteryBrownoutStrike());
    if (battery == BatteryGuard::Action::Hold && run.batteryVoltage > 0 && configManager.getBatteryReportRetries() > 0) {
        // The wake that latched never reached the server: try the report (and,
        // if the battery allows, the icon refresh) again, a bounded number of times.
        configManager.setBatteryReportRetries(configManager.getBatteryReportRetries() - 1);
        battery = BatteryGuard::retryAction(run.batteryVoltage, brownoutReset);
        Serial.printf("Battery critical report still undelivered - retrying (%u left)\n",
                      configManager.getBatteryReportRetries());
    } else if (battery == BatteryGuard::Action::Hold &&
               BatteryGuard::shouldReportFloor(run.batteryVoltage, configManager.getBatteryFloorReported())) {
        // Fell below the floor while holding: tell the Worker once (no panel),
        // so it reports this frame as low battery / offline from here on.
        Serial.println("Battery fell below the no-refresh floor while holding - reporting it");
        battery = BatteryGuard::Action::CheckInOnly;
        // Up to BATTERY_REPORT_RETRIES more hold wakes retry it if this one
        // doesn't get through (the retry path above, cleared on success).
        configManager.setBatteryReportRetries(BATTERY_REPORT_RETRIES);
    }
    if (battery == BatteryGuard::Action::CheckInOnly && run.batteryVoltage > 0 &&
        run.batteryVoltage < BATTERY_NO_REFRESH_VOLTAGE) {
        // Set before the attempt (like the latch), so a brownout during it
        // can't restart the floor report with a fresh retry budget.
        configManager.setBatteryFloorReported(true);
    }
    if (battery != BatteryGuard::Action::Normal) {
        Serial.printf("Battery %.2fV%s - %s\n", run.batteryVoltage, brownoutReset ? " after a brownout" : "",
                      BatteryGuard::actionName(battery));
    }
    switch (battery) {
        case BatteryGuard::Action::SkipRefresh:
            // First brownout on a cell that's otherwise fine: no latch, no
            // alarm, and no WiFi either (its peak may be what browned it
            // out). Sleep to the next scheduled wake; if that one browns out
            // too before completing, decide() latches.
            Serial.println("Browned out last boot - sleeping to the next scheduled wake");
            configManager.setBatteryBrownoutStrike(true);
            otaHealth.uncountBoot();  // no network tried: says nothing about the firmware
            enterDeepSleep(calculateSleepSeconds(configManager), rtc);
            return NormalModeResult::SLEEPING;
        case BatteryGuard::Action::Hold:
            // Still low: no WiFi, no panel. The last image (with its battery
            // icon) stays up on its own - e-paper needs no power to hold it.
            otaHealth.uncountBoot();
            enterDeepSleep(BATTERY_HOLD_CHECK_SECONDS, rtc);
            return NormalModeResult::SLEEPING;
        case BatteryGuard::Action::Resume:
            configManager.setBatteryBrownoutStrike(false);
            configManager.setBatteryHold(false);
            configManager.setBatteryReportRetries(0);
            configManager.setBatteryFloorReported(false);
            // Always download a fresh image to replace the one with the icon,
            // even if the server would otherwise call it unchanged.
            rtc.lastImageHash[0] = '\0';
            break;
        case BatteryGuard::Action::FinalRefresh:
        case BatteryGuard::Action::CheckInOnly:
            // Latch first: if WiFi or the refresh browns the chip out, the
            // reboot finds the latch and holds instead of trying again.
            if (!wasHolding) {
                configManager.setBatteryHold(true);
                configManager.setBatteryReportRetries(BATTERY_REPORT_RETRIES);
            }
            break;
        case BatteryGuard::Action::Normal:
            break;
    }
    const bool batteryCritical =
        battery == BatteryGuard::Action::FinalRefresh || battery == BatteryGuard::Action::CheckInOnly;
    if (run.batteryVoltage > 0) run.batteryState = batteryCritical ? "critical" : "ok";
    run.lowBatteryIcon = battery == BatteryGuard::Action::FinalRefresh;
    const uint32_t criticalSleepSeconds = batteryCritical ? BATTERY_HOLD_CHECK_SECONDS : 0;

    if (!connectWiFi(configManager, rtc)) {
        Serial.println("WiFi connection failed!");
        disconnectWiFi();
        enterDeepSleep(criticalSleepSeconds ? criticalSleepSeconds : calculateSleepSeconds(configManager), rtc);
        return NormalModeResult::SLEEPING;
    }

    bool remoteConfigSynced = syncRemoteConfigAndTime(configManager, run);
    printClockStatus(configManager);
    if (battery == BatteryGuard::Action::CheckInOnly && remoteConfigSynced) {
        configManager.setBatteryReportRetries(0);  // the owner has been told
    }
    // (FinalRefresh keeps its retries until the icon refresh itself succeeds:
    // a failed download would otherwise leave the frame silent with no icon.)

    if (configManager.getConsecutiveAuthFailures() >= AUTH_FAILURE_CONFIG_MODE_THRESHOLD) {
        // The server has explicitly rejected our signature AUTH_FAILURE_CONFIG_MODE_THRESHOLD
        // times in a row - it has a different secret on file for this MAC than we
        // do (e.g. NVS was wiped/regenerated after this device was already
        // claimed). Retrying on a timer forever would just keep 401ing with the
        // display frozen on whatever it last showed - fall back into config mode
        // instead so this is visible and actionable.
        Serial.printf("Server rejected our device signature %lu times in a row - "
                       "falling back to config mode for re-registration.\n",
                       static_cast<unsigned long>(configManager.getConsecutiveAuthFailures()));
        configManager.clearAuthFailures();
        // Clearing this makes BLEProvisioning::refreshInfoCharacteristic() include
        // our current secret again (it's normally withheld once "registered" - see
        // ConfigManager::getDeviceRegistered()'s doc comment) so /provision's
        // "Register device" button re-sends it and the server updates its
        // stale copy - without this, re-registering over BLE would silently
        // succeed without actually fixing the mismatch.
        configManager.setDeviceRegistered(false);
        disconnectWiFi();
        return NormalModeResult::NEEDS_PROVISIONING;
    }

    if (remoteConfigSynced) {
        // A successful authenticated round trip is our proof this firmware actually
        // works - cancel any pending OTA rollback watch and flush any queued crash/
        // rollback report now that we have connectivity. See ota_health.h.
        otaHealth.confirmHealthy();
        if (otaHealth.hasPendingReport()) closeSharedConnection();
        sendCrashReportIfPending(otaHealth, configManager, run.batteryVoltage);
    }

    // Firmware OTA check happens regardless of quiet hours — it's rare and the
    // device is already awake and connected. firmwareTargetVersion is only ever
    // non-empty when this device's channel (stable/beta - set in /admin, not
    // a device-side concept) resolves to a release for THIS board (see
    // syncRemoteConfigAndTime / worker's lib/firmware-target.ts).
    const bool updateOffered = run.firmwareTargetVersion.length() > 0 && run.firmwareTargetVersion != FIRMWARE_VERSION;
    const bool batteryTooLowForOta =
        batteryCritical || (run.batteryVoltage > 0 && run.batteryVoltage < BATTERY_OTA_MIN_VOLTAGE);
    if (updateOffered && batteryTooLowForOta) {
        Serial.printf("Firmware %s offered, but the battery is too low (%.2fV) - postponing the update\n",
                      run.firmwareTargetVersion.c_str(), run.batteryVoltage);
    } else if (updateOffered) {
        closeSharedConnection();
        String otaError;
        if (performFirmwareOTA(run.firmwareTargetVersion, run.firmwareTargetSha256, run.firmwareTargetSignature, configManager, run.batteryVoltage, otaError)) {
            Serial.println("Rebooting into new firmware...");
            otaHealth.recordOtaAttempt(FIRMWARE_VERSION, run.firmwareTargetVersion);
            disconnectWiFi();
            ESP.restart();
        } else {
            Serial.printf("Firmware OTA failed (%s) - continuing with current firmware this cycle\n", otaError.c_str());
            // Report it now while we're still connected (deduped on-device per
            // target+error, and server-side into a GitHub issue - see ota_health.h).
            // "not_newer" isn't a failure worth a report: a frame running a newer
            // local (USB) build than the catalog will see it every wake.
            if (otaError != "not_newer") {
                otaHealth.recordOtaFailure(run.firmwareTargetVersion, otaError);
                sendCrashReportIfPending(otaHealth, configManager, run.batteryVoltage);
            }
        }
    }

    if (batteryCritical && !remoteConfigSynced) {
        // The critical report didn't get through (and without /device_config's
        // bucket keys the image couldn't be decrypted anyway): leave the panel
        // alone; a later hold wake retries (BATTERY_REPORT_RETRIES).
        Serial.println("Battery critical but the server wasn't reached - holding; will retry the report");
        disconnectWiFi();
        enterDeepSleep(BATTERY_HOLD_CHECK_SECONDS, rtc);
        return NormalModeResult::SLEEPING;
    }


    if (battery == BatteryGuard::Action::CheckInOnly) {
        // Too low (or just browned out): the owner has been told via
        // X-Battery-State; don't risk the panel.
        Serial.println("Battery critical - not refreshing the panel; holding until charged");
        disconnectWiFi();
        enterDeepSleep(BATTERY_HOLD_CHECK_SECONDS, rtc);
        return NormalModeResult::SLEEPING;
    }

    // The final low-battery refresh goes ahead even in quiet hours: it's the
    // last one, and the icon is the owner's cue to charge the frame.
    if (!run.lowBatteryIcon &&
        wasDeepSleepWakeup() &&
        isClockValid() &&
        !isWithinActiveWindow(time(nullptr),
                              configManager.getActiveStartHour(),
                              configManager.getActiveEndHour(),
                              configManager.getTimezoneOffsetMinutes())) {
        Serial.println("Currently in quiet hours - skipping image fetch");
        disconnectWiFi();
        enterDeepSleep(calculateSleepSeconds(configManager), rtc);
        return NormalModeResult::SLEEPING;
    }

    switch (fetchAndDisplayImage(display, configManager, rtc, run)) {
        case ImageFetchResult::UNCHANGED:
            Serial.println("Image unchanged - going back to sleep");
            configManager.setBatteryBrownoutStrike(false);  // a clean wake
            break;
        case ImageFetchResult::UPDATED:
            if (run.lowBatteryIcon) configManager.setBatteryReportRetries(0);  // icon is up
            configManager.setBatteryBrownoutStrike(false);  // refreshed without browning out
            break;
        case ImageFetchResult::FAILED:
            Serial.println("Image fetch/display failed - keeping previous image on display");
            break;
    }

    if (run.lowBatteryIcon) {
        // Resuming must always redraw (the icon has to go), whatever the
        // server says about the image being unchanged.
        rtc.lastImageHash[0] = '\0';
    }

    disconnectWiFi();
    enterDeepSleep(criticalSleepSeconds ? criticalSleepSeconds : calculateSleepSeconds(configManager), rtc);
    return NormalModeResult::SLEEPING;
}

} // namespace DeviceApp

#endif // DEVICE_APP_H
