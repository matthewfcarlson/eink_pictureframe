#ifndef CONFIG_MANAGER_H
#define CONFIG_MANAGER_H

#include <Arduino.h>
#include <Preferences.h>

/**
 * Configuration Manager
 *
 * Handles persistent storage of configuration values in NVS (Non-Volatile Storage).
 * Values persist across reboots and deep sleep cycles.
 *
 * Stored configuration:
 *   - Server host (e.g., "192.168.86.100" or "myserver.example.com")
 *   - Server port (e.g., 5000)
 *   - Whether to use HTTPS (e.g., for a Cloudflare Worker backend) or plain HTTP
 *     (e.g., for a local Flask dev server with no TLS)
 *   - Image endpoint path (e.g., "/image_packed")
 *   - Refresh interval in minutes
 *   - Active window start/end hour (0-23, local time)
 *   - Local timezone offset from UTC in minutes
 */

// Default values (used on first boot or after NVS reset)
#define DEFAULT_SERVER_HOST "eink.matthewc.dev"
#define DEFAULT_SERVER_PORT 443
#define DEFAULT_USE_HTTPS true
#define DEFAULT_IMAGE_ENDPOINT "/image_packed"
#define DEFAULT_SLEEP_MINUTES 60
#define DEFAULT_ACTIVE_START_HOUR 8
#define DEFAULT_ACTIVE_END_HOUR 20
#define DEFAULT_TIMEZONE_OFFSET_MINUTES -360

// Maximum string lengths
#define MAX_HOST_LENGTH 128
#define MAX_ENDPOINT_LENGTH 64

// After this many consecutive HTTP 401s from /device_config (the server
// explicitly rejecting our signature - a stale/regenerated secret, not a
// network hiccup), runNormalMode() gives up on normal operation for this
// wake cycle and falls back into config mode instead - see device_app.h's
// use of getConsecutiveAuthFailures(). Same shape as ota_health.h's
// OTA_MAX_UNCONFIRMED_BOOT_ATTEMPTS.
#define AUTH_FAILURE_CONFIG_MODE_THRESHOLD 3

class ConfigManager {
public:
    ConfigManager();

    // Initialize and load config from NVS
    void begin();

    // WiFi credentials (NVS-backed, set via BLE provisioning — see ble_provisioning.h).
    // No compile-time default: an empty SSID means "never provisioned," which
    // main.cpp's setup() treats as "force config mode" rather than attempting to
    // connect. Deliberately NOT touched by OTA firmware updates (NVS is a separate
    // flash partition from the app image) so a firmware update can never disconnect
    // a device from its WiFi network.
    String getWifiSsid();
    String getWifiPassword();
    void setWifiCredentials(const String& ssid, const String& password);

    // Get current configuration
    String getServerHost();
    uint16_t getServerPort();
    bool getUseHttps();
    String getImageEndpoint();
    uint16_t getSleepMinutes();
    uint8_t getActiveStartHour();
    uint8_t getActiveEndHour();
    int16_t getTimezoneOffsetMinutes();

    // Build full URL from components
    String getFullURL();

    // Set configuration (automatically saves to NVS)
    void setServerHost(const String& host);
    void setServerPort(uint16_t port);
    void setUseHttps(bool useHttps);
    void setImageEndpoint(const String& endpoint);
    void setSleepMinutes(uint16_t minutes);
    void setActiveStartHour(uint8_t hour);
    void setActiveEndHour(uint8_t hour);
    void setTimezoneOffsetMinutes(int16_t minutes);

    // Set all at once
    void setConfig(const String& host, uint16_t port, bool useHttps, const String& endpoint,
                   uint16_t sleepMinutes, uint8_t activeStartHour,
                   uint8_t activeEndHour, int16_t timezoneOffsetMinutes);

    // Reset to defaults
    void resetToDefaults();

    // Print current config to Serial
    void printConfig();

    // Per-device HMAC secret (hex string), used to sign requests so a device's
    // mac address alone isn't enough to impersonate it — see main.cpp's
    // computeDeviceSignature() and worker/src/lib/device-signature.ts. Generated
    // once on first boot and persisted; never regenerated automatically.
    String getDeviceSecret();
    void ensureDeviceSecret();

    // Anti-replay nonce for signed requests: an NVS-persisted counter, NOT the
    // wall clock. time(nullptr) was tried first and doesn't survive a real power
    // loss (only deep sleep keeps the RTC running), so a device that ever
    // browns out sends a "time" far below what the server already has on file
    // and gets stuck 401ing forever. A flash-backed counter only ever goes up.
    // Each call both advances and returns the new value — never re-read the
    // same nonce twice.
    uint32_t nextNonce();

    // Whether the server has confirmed (via device_config's device_id field)
    // that this device is claimed. While false, requests include the raw secret
    // (X-Device-Secret) so the registration QR can be built; once true, the
    // secret itself is never sent again, only signatures derived from it.
    bool getDeviceRegistered();
    void setDeviceRegistered(bool registered);

    // Consecutive HTTP 401s from /device_config - see AUTH_FAILURE_CONFIG_MODE_THRESHOLD
    // above. NVS-persisted (not RTC memory) so a genuinely wrong secret keeps
    // being noticed across a full power cycle, not just deep sleep.
    uint32_t getConsecutiveAuthFailures();
    void recordAuthFailure();
    void clearAuthFailures();

    // Low-battery latch (see battery_guard.h): set when the frame has made its
    // final refresh (or decided not to risk one) and must leave the panel alone
    // until the battery is charged. NVS, not RTC memory, because it has to
    // survive the brownout reset it exists to prevent.
    bool getBatteryHold();
    void setBatteryHold(bool hold);
    // Check-ins left to deliver the "critical" report if the wake that latched
    // the hold couldn't reach the server (0 = delivered / nothing pending).
    uint8_t getBatteryReportRetries();
    void setBatteryReportRetries(uint8_t retries);
    // Whether this hold has already reported a reading below
    // BATTERY_NO_REFRESH_VOLTAGE (one attempt per hold - see battery_guard.h).
    bool getBatteryFloorReported();
    void setBatteryFloorReported(bool reported);
    // A brownout skipped a refresh and no wake has completed cleanly since:
    // a second brownout then latches the hold (battery_guard.h).
    bool getBatteryBrownoutStrike();
    void setBatteryBrownoutStrike(bool strike);

    // Consecutive wakes whose /device_config failed the TLS certificate check,
    // and the time slept since the first of them (tls_fallback.h). Cleared by
    // any verified round trip.
    uint16_t getTlsFailureCount();
    uint32_t getTlsFailingSeconds();
    void recordTlsCertFailure(uint32_t sleptSinceLastWake);
    void clearTlsFailures();

    // This device's own P-256 keypair for encrypted-bucket key-wrapping (see
    // root CLAUDE.md's encrypted-buckets plan and device_app.h's
    // ensureSharingKeyPair()/unwrapBucketKey()). Generated once and never
    // regenerated automatically, same policy as the device secret above.
    //
    // Stored as hex/base64 strings, not raw bytes: the private key's true
    // byte length isn't a portable constant across build targets (a real
    // P-256 scalar is 32 bytes on hardware; the macOS simulator's stub needs
    // more — see firmware/simulator/stubs/mbedtls/ecp.h) so a variable-length
    // hex string sidesteps needing a separately-stored length field.
    bool hasSharingKeyPair();
    String getSharingPrivateKeyHex();
    // Base64 (not hex) since this is sent as-is in the X-Device-Sharing-Public-Key
    // header and stored as-is in the Worker's bucket_keys/devices tables.
    String getSharingPublicKeyBase64();
    void setSharingKeyPair(const String& privateKeyHex, const String& publicKeyBase64);

private:
    Preferences prefs_;
    String wifiSsid_;
    String wifiPassword_;
    String serverHost_;
    uint16_t serverPort_;
    bool useHttps_;
    String imageEndpoint_;
    uint16_t sleepMinutes_;
    uint8_t activeStartHour_;
    uint8_t activeEndHour_;
    int16_t timezoneOffsetMinutes_;
    String deviceSecret_;
    bool deviceRegistered_;
    uint32_t authFailureCount_;
    bool batteryHold_;
    uint8_t batteryReportRetries_;
    bool batteryFloorReported_;
    bool batteryBrownoutStrike_;
    uint16_t tlsFailCount_;
    uint32_t tlsFailSeconds_;
    uint32_t requestNonce_;
    String sharingPrivateKeyHex_;
    String sharingPublicKeyBase64_;

    void loadFromNVS();
    void saveToNVS();
};

#endif // CONFIG_MANAGER_H
