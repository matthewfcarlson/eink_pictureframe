#pragma once
#include "Arduino.h"

// Minimal stand-in for ESP32's WiFiClientSecure. libcurl (see HTTPClient.h)
// handles TLS itself when the URL scheme is https:// - this type only exists
// to satisfy device_app.h's beginRequest()/HTTPClient::begin() call shape,
// plus enough state for the e2e suite to fake a failed certificate check
// (SIM_TLS in HTTPClient.h): whether setInsecure() was called, and the
// mbedtls error lastError() reports.
struct WiFiClientSecure {
    bool insecure = false;
    int lastErr = 0;
    void setInsecure() { insecure = true; }
    void setCACertBundle(const uint8_t *) {}
    int lastError(char *buf, size_t size) {
        if (buf && size) buf[0] = '\0';
        return lastErr;
    }
    void stop() {}
};
