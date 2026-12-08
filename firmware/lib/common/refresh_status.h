#ifndef REFRESH_STATUS_H
#define REFRESH_STATUS_H

#include <Arduino.h>

/**
 * Passive e-paper health check, shared by every board driver.
 *
 * Measured: with NO panel attached the driver's refresh "took 20 ms" (just the
 * trailing delay in waitUntilIdle()) because BUSY never asserted; with a real
 * panel - even a broken one - BUSY held for a ~32 s refresh and ~9 s power-off.
 * So "BUSY never asserted after the refresh command" means no display (cable
 * loose / panel unplugged) or an unresponsive controller. No extra commands are
 * sent and the refresh is never retried within a wake.
 *
 * BUSY is active LOW on every supported board (EE02, EE04, GDEB0709).
 */
enum class RefreshStatus : uint8_t {
    Unknown = 0,  // nothing recorded (never refreshed this boot, or init failed)
    Ok,           // BUSY asserted and released within the limit
    NoBusy,       // BUSY never asserted, or released in under REFRESH_MIN_BUSY_MS
    Timeout,      // BUSY still asserted past the refresh time limit
};

inline const char* refreshStatusName(RefreshStatus s) {
    switch (s) {
        case RefreshStatus::Ok: return "ok";
        case RefreshStatus::NoBusy: return "no_busy";
        case RefreshStatus::Timeout: return "timeout";
        default: return nullptr;
    }
}

// How long after the refresh command to wait for BUSY to assert. The controller
// raises it within microseconds on real hardware; this is generous.
#define REFRESH_BUSY_ASSERT_WINDOW_MS 200
// A real Spectra 6 / ED2208 refresh takes tens of seconds; anything shorter
// than this didn't refresh a panel.
#define REFRESH_MIN_BUSY_MS 1000

/**
 * Call immediately after sending the display-refresh command (0x12). Blocks
 * until BUSY releases (like the drivers' old waitUntilIdle(timeoutMs) call it
 * replaces) and classifies the result. `busyMsOut` gets how long it stayed busy.
 */
inline RefreshStatus observeRefreshBusy(int busyPin, uint32_t timeoutMs, uint32_t* busyMsOut = nullptr) {
#ifdef SIM_STATE_DIR
    // The simulator's digitalRead() is always HIGH (no panel model).
    (void)busyPin; (void)timeoutMs;
    if (busyMsOut) *busyMsOut = 0;
    return RefreshStatus::Ok;
#else
    uint32_t start = millis();
    bool asserted = false;
    while (millis() - start < REFRESH_BUSY_ASSERT_WINDOW_MS) {
        if (digitalRead(busyPin) == LOW) { asserted = true; break; }
        delay(1);
    }
    if (!asserted) {
        if (busyMsOut) *busyMsOut = 0;
        return RefreshStatus::NoBusy;
    }
    uint32_t busyStart = millis();
    while (digitalRead(busyPin) == LOW) {
        delay(10);
        if (millis() - busyStart > timeoutMs) {
            if (busyMsOut) *busyMsOut = millis() - busyStart;
            return RefreshStatus::Timeout;
        }
    }
    uint32_t busyMs = millis() - busyStart;
    if (busyMsOut) *busyMsOut = busyMs;
    return busyMs < REFRESH_MIN_BUSY_MS ? RefreshStatus::NoBusy : RefreshStatus::Ok;
#endif
}

#endif
