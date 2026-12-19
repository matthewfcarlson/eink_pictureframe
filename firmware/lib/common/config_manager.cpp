#include "config_manager.h"
#include <esp_system.h>

// NVS namespace and keys
static const char* NVS_NAMESPACE = "eink_config";
static const char* KEY_WIFI_SSID = "wifi_ssid";
static const char* KEY_WIFI_PASSWORD = "wifi_pass";
static const char* KEY_HOST = "host";
static const char* KEY_PORT = "port";
static const char* KEY_USE_HTTPS = "use_https";
static const char* KEY_ENDPOINT = "endpoint";
static const char* KEY_SLEEP = "sleep_min";
static const char* KEY_ACTIVE_START = "active_st";
static const char* KEY_ACTIVE_END = "active_end";
static const char* KEY_TZ_OFFSET = "tz_offset";
static const char* KEY_DEVICE_SECRET = "dev_secret";
static const char* KEY_DEVICE_REGISTERED = "dev_reg";
static const char* KEY_AUTH_FAILURES = "auth_fails";
static const char* KEY_BATTERY_HOLD = "batt_hold";
static const char* KEY_BATTERY_REPORT_RETRIES = "batt_retry";
static const char* KEY_BATTERY_FLOOR_REPORTED = "batt_floor";
static const char* KEY_BATTERY_BROWNOUT_STRIKE = "batt_bo";
static const char* KEY_TLS_FAIL_COUNT = "tls_fail_n";
static const char* KEY_TLS_FAIL_SECONDS = "tls_fail_s";
static const char* KEY_REQUEST_NONCE = "req_nonce";
static const char* KEY_SHARING_PRIV = "share_priv";
static const char* KEY_SHARING_PUB = "share_pub";

ConfigManager::ConfigManager()
    : wifiSsid_(""),
      wifiPassword_(""),
      serverHost_(DEFAULT_SERVER_HOST),
      serverPort_(DEFAULT_SERVER_PORT),
      useHttps_(DEFAULT_USE_HTTPS),
      imageEndpoint_(DEFAULT_IMAGE_ENDPOINT),
      sleepMinutes_(DEFAULT_SLEEP_MINUTES),
      activeStartHour_(DEFAULT_ACTIVE_START_HOUR),
      activeEndHour_(DEFAULT_ACTIVE_END_HOUR),
      timezoneOffsetMinutes_(DEFAULT_TIMEZONE_OFFSET_MINUTES),
      deviceSecret_(""),
      deviceRegistered_(false),
      authFailureCount_(0),
      batteryHold_(false),
      batteryReportRetries_(0),
      batteryFloorReported_(false),
      batteryBrownoutStrike_(false),
      tlsFailCount_(0),
      tlsFailSeconds_(0),
      requestNonce_(0),
      sharingPrivateKeyHex_(""),
      sharingPublicKeyBase64_("") {
}

void ConfigManager::begin() {
    loadFromNVS();
}

void ConfigManager::loadFromNVS() {
    // Read-only. nvs_open fails with NOT_FOUND on a fresh flash - the
    // namespace doesn't exist until the first write creates it (see
    // ensureDeviceSecret()/saveToNVS()). That's not an error: every getX
    // below would return its default on the unopened object anyway (empty
    // SSID -> auto config mode), so return early with a friendly message
    // instead of letting the core log a scary [E] Preferences line.
    if (!prefs_.begin(NVS_NAMESPACE, true)) {
        Serial.println("ConfigManager: fresh NVS - no saved config yet, using defaults");
        return;
    }

    // Load with defaults if not present
    wifiSsid_ = prefs_.getString(KEY_WIFI_SSID, "");
    wifiPassword_ = prefs_.getString(KEY_WIFI_PASSWORD, "");
    serverHost_ = prefs_.getString(KEY_HOST, DEFAULT_SERVER_HOST);
    serverPort_ = prefs_.getUShort(KEY_PORT, DEFAULT_SERVER_PORT);
    useHttps_ = prefs_.getBool(KEY_USE_HTTPS, DEFAULT_USE_HTTPS);
    imageEndpoint_ = prefs_.getString(KEY_ENDPOINT, DEFAULT_IMAGE_ENDPOINT);
    sleepMinutes_ = prefs_.getUShort(KEY_SLEEP, DEFAULT_SLEEP_MINUTES);
    activeStartHour_ = prefs_.getUChar(KEY_ACTIVE_START, DEFAULT_ACTIVE_START_HOUR);
    activeEndHour_ = prefs_.getUChar(KEY_ACTIVE_END, DEFAULT_ACTIVE_END_HOUR);
    timezoneOffsetMinutes_ = prefs_.getShort(KEY_TZ_OFFSET, DEFAULT_TIMEZONE_OFFSET_MINUTES);
    deviceSecret_ = prefs_.getString(KEY_DEVICE_SECRET, "");
    deviceRegistered_ = prefs_.getBool(KEY_DEVICE_REGISTERED, false);
    authFailureCount_ = prefs_.getUInt(KEY_AUTH_FAILURES, 0);
    batteryHold_ = prefs_.getBool(KEY_BATTERY_HOLD, false);
    batteryReportRetries_ = prefs_.getUChar(KEY_BATTERY_REPORT_RETRIES, 0);
    batteryFloorReported_ = prefs_.getBool(KEY_BATTERY_FLOOR_REPORTED, false);
    batteryBrownoutStrike_ = prefs_.getBool(KEY_BATTERY_BROWNOUT_STRIKE, false);
    tlsFailCount_ = prefs_.getUShort(KEY_TLS_FAIL_COUNT, 0);
    tlsFailSeconds_ = prefs_.getUInt(KEY_TLS_FAIL_SECONDS, 0);
    requestNonce_ = prefs_.getUInt(KEY_REQUEST_NONCE, 0);
    sharingPrivateKeyHex_ = prefs_.getString(KEY_SHARING_PRIV, "");
    sharingPublicKeyBase64_ = prefs_.getString(KEY_SHARING_PUB, "");

    prefs_.end();
}

void ConfigManager::saveToNVS() {
    prefs_.begin(NVS_NAMESPACE, false);  // Read-write mode

    prefs_.putString(KEY_HOST, serverHost_);
    prefs_.putUShort(KEY_PORT, serverPort_);
    prefs_.putBool(KEY_USE_HTTPS, useHttps_);
    prefs_.putString(KEY_ENDPOINT, imageEndpoint_);
    prefs_.putUShort(KEY_SLEEP, sleepMinutes_);
    prefs_.putUChar(KEY_ACTIVE_START, activeStartHour_);
    prefs_.putUChar(KEY_ACTIVE_END, activeEndHour_);
    prefs_.putShort(KEY_TZ_OFFSET, timezoneOffsetMinutes_);

    prefs_.end();
    Serial.println("ConfigManager: Saved to NVS");
}

String ConfigManager::getWifiSsid() {
    return wifiSsid_;
}

String ConfigManager::getWifiPassword() {
    return wifiPassword_;
}

void ConfigManager::setWifiCredentials(const String& ssid, const String& password) {
    if (ssid.length() == 0) return;
    wifiSsid_ = ssid;
    wifiPassword_ = password;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putString(KEY_WIFI_SSID, wifiSsid_);
    prefs_.putString(KEY_WIFI_PASSWORD, wifiPassword_);
    prefs_.end();
    Serial.println("ConfigManager: WiFi credentials updated");
}

String ConfigManager::getServerHost() {
    return serverHost_;
}

uint16_t ConfigManager::getServerPort() {
    return serverPort_;
}

bool ConfigManager::getUseHttps() {
    return useHttps_;
}

String ConfigManager::getImageEndpoint() {
    return imageEndpoint_;
}

uint16_t ConfigManager::getSleepMinutes() {
    return sleepMinutes_;
}

uint8_t ConfigManager::getActiveStartHour() {
    return activeStartHour_;
}

uint8_t ConfigManager::getActiveEndHour() {
    return activeEndHour_;
}

int16_t ConfigManager::getTimezoneOffsetMinutes() {
    return timezoneOffsetMinutes_;
}

String ConfigManager::getFullURL() {
    return String(useHttps_ ? "https://" : "http://") + serverHost_ + ":" + String(serverPort_) + imageEndpoint_;
}

void ConfigManager::setServerHost(const String& host) {
    if (host.length() > 0 && host.length() < MAX_HOST_LENGTH) {
        serverHost_ = host;
        saveToNVS();
    }
}

void ConfigManager::setServerPort(uint16_t port) {
    if (port > 0) {
        serverPort_ = port;
        saveToNVS();
    }
}

void ConfigManager::setUseHttps(bool useHttps) {
    useHttps_ = useHttps;
    saveToNVS();
}

void ConfigManager::setImageEndpoint(const String& endpoint) {
    if (endpoint.length() > 0 && endpoint.length() < MAX_ENDPOINT_LENGTH) {
        // Ensure endpoint starts with /
        if (endpoint.charAt(0) != '/') {
            imageEndpoint_ = "/" + endpoint;
        } else {
            imageEndpoint_ = endpoint;
        }
        saveToNVS();
    }
}

void ConfigManager::setSleepMinutes(uint16_t minutes) {
    if (minutes > 0 && minutes <= 1440) {  // Max 24 hours
        sleepMinutes_ = minutes;
        saveToNVS();
    }
}

void ConfigManager::setActiveStartHour(uint8_t hour) {
    if (hour <= 23) {
        activeStartHour_ = hour;
        saveToNVS();
    }
}

void ConfigManager::setActiveEndHour(uint8_t hour) {
    if (hour <= 23) {
        activeEndHour_ = hour;
        saveToNVS();
    }
}

void ConfigManager::setTimezoneOffsetMinutes(int16_t minutes) {
    if (minutes >= -720 && minutes <= 840) {
        timezoneOffsetMinutes_ = minutes;
        saveToNVS();
    }
}

void ConfigManager::setConfig(const String& host, uint16_t port, bool useHttps, const String& endpoint,
                              uint16_t sleepMinutes, uint8_t activeStartHour,
                              uint8_t activeEndHour, int16_t timezoneOffsetMinutes) {
    bool changed = false;

    if (host.length() > 0 && host.length() < MAX_HOST_LENGTH) {
        serverHost_ = host;
        changed = true;
    }

    if (port > 0) {
        serverPort_ = port;
        changed = true;
    }

    if (useHttps != useHttps_) {
        useHttps_ = useHttps;
        changed = true;
    }

    if (endpoint.length() > 0 && endpoint.length() < MAX_ENDPOINT_LENGTH) {
        if (endpoint.charAt(0) != '/') {
            imageEndpoint_ = "/" + endpoint;
        } else {
            imageEndpoint_ = endpoint;
        }
        changed = true;
    }

    if (sleepMinutes > 0 && sleepMinutes <= 1440) {
        sleepMinutes_ = sleepMinutes;
        changed = true;
    }

    if (activeStartHour <= 23) {
        activeStartHour_ = activeStartHour;
        changed = true;
    }

    if (activeEndHour <= 23) {
        activeEndHour_ = activeEndHour;
        changed = true;
    }

    if (timezoneOffsetMinutes >= -720 && timezoneOffsetMinutes <= 840) {
        timezoneOffsetMinutes_ = timezoneOffsetMinutes;
        changed = true;
    }

    if (changed) {
        saveToNVS();
    }
}

void ConfigManager::resetToDefaults() {
    serverHost_ = DEFAULT_SERVER_HOST;
    serverPort_ = DEFAULT_SERVER_PORT;
    useHttps_ = DEFAULT_USE_HTTPS;
    imageEndpoint_ = DEFAULT_IMAGE_ENDPOINT;
    sleepMinutes_ = DEFAULT_SLEEP_MINUTES;
    activeStartHour_ = DEFAULT_ACTIVE_START_HOUR;
    activeEndHour_ = DEFAULT_ACTIVE_END_HOUR;
    timezoneOffsetMinutes_ = DEFAULT_TIMEZONE_OFFSET_MINUTES;
    saveToNVS();
    Serial.println("ConfigManager: Reset to defaults");
}

String ConfigManager::getDeviceSecret() {
    return deviceSecret_;
}

void ConfigManager::ensureDeviceSecret() {
    if (deviceSecret_.length() > 0) return;

    uint8_t randomBytes[16];
    esp_fill_random(randomBytes, sizeof(randomBytes));

    static const char* hexChars = "0123456789abcdef";
    String secret;
    secret.reserve(sizeof(randomBytes) * 2);
    for (size_t i = 0; i < sizeof(randomBytes); i++) {
        secret += hexChars[randomBytes[i] >> 4];
        secret += hexChars[randomBytes[i] & 0x0F];
    }

    deviceSecret_ = secret;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putString(KEY_DEVICE_SECRET, deviceSecret_);
    prefs_.end();
    Serial.println("ConfigManager: Generated new device secret");
}

bool ConfigManager::getDeviceRegistered() {
    return deviceRegistered_;
}

void ConfigManager::setDeviceRegistered(bool registered) {
    if (registered == deviceRegistered_) return;
    deviceRegistered_ = registered;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putBool(KEY_DEVICE_REGISTERED, registered);
    prefs_.end();
    Serial.printf("ConfigManager: Device registered = %s\n", registered ? "true" : "false");
}

bool ConfigManager::getBatteryHold() {
    return batteryHold_;
}

void ConfigManager::setBatteryHold(bool hold) {
    if (hold == batteryHold_) return;
    batteryHold_ = hold;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putBool(KEY_BATTERY_HOLD, hold);
    prefs_.end();
    Serial.printf("ConfigManager: Battery hold = %s\n", hold ? "true" : "false");
}

uint8_t ConfigManager::getBatteryReportRetries() {
    return batteryReportRetries_;
}

void ConfigManager::setBatteryReportRetries(uint8_t retries) {
    if (retries == batteryReportRetries_) return;
    batteryReportRetries_ = retries;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putUChar(KEY_BATTERY_REPORT_RETRIES, retries);
    prefs_.end();
}

bool ConfigManager::getBatteryFloorReported() {
    return batteryFloorReported_;
}

void ConfigManager::setBatteryFloorReported(bool reported) {
    if (reported == batteryFloorReported_) return;
    batteryFloorReported_ = reported;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putBool(KEY_BATTERY_FLOOR_REPORTED, reported);
    prefs_.end();
}

bool ConfigManager::getBatteryBrownoutStrike() {
    return batteryBrownoutStrike_;
}

void ConfigManager::setBatteryBrownoutStrike(bool strike) {
    if (strike == batteryBrownoutStrike_) return;
    batteryBrownoutStrike_ = strike;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putBool(KEY_BATTERY_BROWNOUT_STRIKE, strike);
    prefs_.end();
}

uint16_t ConfigManager::getTlsFailureCount() {
    return tlsFailCount_;
}

uint32_t ConfigManager::getTlsFailingSeconds() {
    return tlsFailSeconds_;
}

void ConfigManager::recordTlsCertFailure(uint32_t sleptSinceLastWake) {
    // The first failing wake starts the clock at 0: the sleep before it
    // followed a wake that was still fine.
    if (tlsFailCount_ > 0) {
        uint64_t total = static_cast<uint64_t>(tlsFailSeconds_) + sleptSinceLastWake;
        tlsFailSeconds_ = total > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(total);
    } else {
        tlsFailSeconds_ = 0;
    }
    if (tlsFailCount_ < 0xFFFF) tlsFailCount_++;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putUShort(KEY_TLS_FAIL_COUNT, tlsFailCount_);
    prefs_.putUInt(KEY_TLS_FAIL_SECONDS, tlsFailSeconds_);
    prefs_.end();
}

void ConfigManager::clearTlsFailures() {
    if (tlsFailCount_ == 0 && tlsFailSeconds_ == 0) return;
    tlsFailCount_ = 0;
    tlsFailSeconds_ = 0;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putUShort(KEY_TLS_FAIL_COUNT, 0);
    prefs_.putUInt(KEY_TLS_FAIL_SECONDS, 0);
    prefs_.end();
}

uint32_t ConfigManager::getConsecutiveAuthFailures() {
    return authFailureCount_;
}

void ConfigManager::recordAuthFailure() {
    authFailureCount_++;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putUInt(KEY_AUTH_FAILURES, authFailureCount_);
    prefs_.end();
}

void ConfigManager::clearAuthFailures() {
    if (authFailureCount_ == 0) return;
    authFailureCount_ = 0;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putUInt(KEY_AUTH_FAILURES, 0);
    prefs_.end();
}

uint32_t ConfigManager::nextNonce() {
    requestNonce_++;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putUInt(KEY_REQUEST_NONCE, requestNonce_);
    prefs_.end();
    return requestNonce_;
}

bool ConfigManager::hasSharingKeyPair() {
    return sharingPrivateKeyHex_.length() > 0;
}

String ConfigManager::getSharingPrivateKeyHex() {
    return sharingPrivateKeyHex_;
}

String ConfigManager::getSharingPublicKeyBase64() {
    return sharingPublicKeyBase64_;
}

void ConfigManager::setSharingKeyPair(const String& privateKeyHex, const String& publicKeyBase64) {
    sharingPrivateKeyHex_ = privateKeyHex;
    sharingPublicKeyBase64_ = publicKeyBase64;
    prefs_.begin(NVS_NAMESPACE, false);
    prefs_.putString(KEY_SHARING_PRIV, sharingPrivateKeyHex_);
    prefs_.putString(KEY_SHARING_PUB, sharingPublicKeyBase64_);
    prefs_.end();
}

void ConfigManager::printConfig() {
    Serial.println("Current Configuration:");
    Serial.printf("  WiFi: %s\n", wifiSsid_.length() > 0 ? wifiSsid_.c_str() : "(not configured)");
    Serial.printf("  Server: %s:%d (%s)\n", serverHost_.c_str(), serverPort_, useHttps_ ? "https" : "http");
    Serial.printf("  Endpoint: %s\n", imageEndpoint_.c_str());
    Serial.printf("  Full URL: %s\n", getFullURL().c_str());
    Serial.printf("  Refresh interval: %d minutes\n", sleepMinutes_);
    Serial.printf("  Active window: %02d:00-%02d:00\n", activeStartHour_, activeEndHour_);
    Serial.printf("  Timezone offset: %d minutes from UTC\n", timezoneOffsetMinutes_);
    Serial.printf("  Sharing keypair: %s\n", hasSharingKeyPair() ? "generated" : "(not yet generated)");
}
