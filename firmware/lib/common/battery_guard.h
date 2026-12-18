#ifndef BATTERY_GUARD_H
#define BATTERY_GUARD_H

#include <stdint.h>

/**
 * Low-battery protection: what a wake is allowed to do, decided from a fresh
 * ADC reading taken at boot (before WiFi or the panel draw any current) and
 * the reset reason. Pure logic, no hardware - device_app.h's runNormalMode()
 * acts on the result.
 *
 * Why: a Spectra 6 refresh is the biggest current draw a frame makes. On an
 * empty LiPo it browns the ESP32 out partway through, leaving a half-driven
 * (mostly black) panel, and the brownout reboot used to start another fetch
 * and refresh straight away (the field frame that prompted this did it three
 * times in two minutes, from 2.92V at rest down to 2.78V). E-paper keeps its
 * image with no power at all, so the fix is to make the *last* refresh a
 * deliberate one - the next image with a small battery icon in the corner -
 * and then stop touching the panel until the battery is charged.
 *
 * Thresholds are resting voltages from readBatteryVoltage(). The field data
 * (EE02, 13.3"): refreshes were still clean at 3.02V and the first brownout
 * came at ~2.92V, so the final refresh at <= 3.25V leaves roughly ten
 * refreshes of margin for a cold or aged cell. /admin's battery pill maps
 * 3.2V..4.1V linearly to 0..100%, so 3.25V shows as about 5%.
 *
 * The latch ("holding") lives in NVS, not RTC memory: RTC slow memory isn't
 * guaranteed to survive the brownout reset this exists to stop.
 */

// At or below this (resting), the wake's image gets the battery icon and is the
// last refresh until the battery is charged.
#ifndef BATTERY_CRITICAL_VOLTAGE
#define BATTERY_CRITICAL_VOLTAGE 3.25f
#endif

// Below this, not even that final refresh is attempted: too close to where the
// panel's draw browns the chip out. The frame still checks in once (so its
// owner hears about it) and then holds. It's also where the Worker stops
// treating the frame's silence as "waiting to be charged" and reports it like
// any other frame - low battery, then offline after a day
// (CRITICAL_HOLD_FLOOR_VOLTAGE in worker/src/lib/device-health.ts, same
// value). So a frame that started holding above this checks in once more, no
// panel, when its hourly reading first drops below it.
#ifndef BATTERY_NO_REFRESH_VOLTAGE
#define BATTERY_NO_REFRESH_VOLTAGE 3.10f
#endif

// Holding ends (normal refreshes resume) at or above this. Same value as the
// Worker's LOW_BATTERY_RECOVER_VOLTAGE (lib/device-health.ts), so the frame
// resumes at the point the owner gets "battery ok". USB power reads >4.2V.
#ifndef BATTERY_RESUME_VOLTAGE
#define BATTERY_RESUME_VOLTAGE 3.70f
#endif

// A brownout only latches the hold at or below this. Above it (a healthy-ish
// cell that sagged under a WiFi or refresh peak, a cold morning) the frame just
// skips that wake's refresh and tries again on its next scheduled wake: latching
// there would stop a frame with plenty of charge until someone plugged it in,
// since a resting cell never climbs back to BATTERY_RESUME_VOLTAGE on its own.
#ifndef BATTERY_BROWNOUT_LATCH_VOLTAGE
#define BATTERY_BROWNOUT_LATCH_VOLTAGE 3.40f
#endif

// Readings above this are external (USB) power, not a battery - the divider
// sees the charger's rail. readBatteryVoltage() reports them as "no reading",
// but for the hold they mean "plugged in": resume.
#ifndef BATTERY_EXTERNAL_POWER_VOLTAGE
#define BATTERY_EXTERNAL_POWER_VOLTAGE 5.0f
#endif

// Firmware updates are postponed below this: a download plus a flash write is
// a long, heavy wake, and a brownout halfway through costs a rollback.
#ifndef BATTERY_OTA_MIN_VOLTAGE
#define BATTERY_OTA_MIN_VOLTAGE 3.50f
#endif

// While holding, wake this often just to read the ADC (no WiFi, no panel), so
// plugging the frame in resumes it within the hour. Such a wake costs a few
// hundred milliseconds of CPU, small next to an hour of sleep.
#ifndef BATTERY_HOLD_CHECK_SECONDS
#define BATTERY_HOLD_CHECK_SECONDS (60U * 60U)
#endif

// If the wake that latched the hold couldn't deliver its "critical" report
// (no WiFi, server unreachable), this many of the hourly hold wakes try again:
// a check-in, plus the icon refresh if the battery still allows it. Bounded,
// because each attempt costs a WiFi connect on an almost empty battery.
#ifndef BATTERY_REPORT_RETRIES
#define BATTERY_REPORT_RETRIES 3
#endif

namespace BatteryGuard {

enum class Action : uint8_t {
    Normal,        // business as usual
    Resume,        // was holding, battery is back: clear the latch, then a normal wake (full fetch)
    FinalRefresh,  // latch, check in, then one last refresh with the battery icon
    CheckInOnly,   // latch, check in, never touch the panel
    SkipRefresh,   // no latch, no WiFi: sleep to the next scheduled wake (a first brownout on a decent cell)
    Hold,          // latched and still low: ADC only, straight back to sleep
};

/**
 * `voltage` <= 0 means "no reading" (a board without a battery circuit, or a
 * failed read) and never triggers anything: we can't tell an empty battery
 * from no battery. A frame that is already holding keeps holding on a failed
 * read, though: the latch was set from a real low reading, and resuming blind
 * is exactly how a brownout loop starts. `brownoutReset` is
 * esp_reset_reason() == ESP_RST_BROWNOUT.
 */
inline Action decide(float voltage, bool latched, bool brownoutReset, bool priorBrownoutStrike = false) {
    if (voltage <= 0.0f) return latched ? Action::Hold : Action::Normal;
    if (latched) return voltage >= BATTERY_RESUME_VOLTAGE ? Action::Resume : Action::Hold;
    // A brownout means this battery couldn't carry the load just now, whatever
    // it reads at rest a moment later - unless it's plainly healthy or on USB.
    // Near empty that's the end (latch). Otherwise the first brownout just
    // sleeps to the next scheduled wake, with no WiFi either (the radio's
    // peak may be what browned it out); a second one before any wake has
    // completed cleanly means this cell can't run the frame: latch.
    if (brownoutReset && voltage < BATTERY_RESUME_VOLTAGE) {
        if (voltage <= BATTERY_BROWNOUT_LATCH_VOLTAGE || priorBrownoutStrike) return Action::CheckInOnly;
        return Action::SkipRefresh;
    }
    if (voltage < BATTERY_NO_REFRESH_VOLTAGE) return Action::CheckInOnly;
    if (voltage <= BATTERY_CRITICAL_VOLTAGE) return Action::FinalRefresh;
    return Action::Normal;
}

/**
 * A hold wake: should it spend one check-in reporting that the battery has
 * fallen below the floor? Only once per hold (`alreadyReported`, set before
 * the attempt so a brownout during it can't repeat it).
 */
inline bool shouldReportFloor(float voltage, bool alreadyReported) {
    return voltage > 0.0f && voltage < BATTERY_NO_REFRESH_VOLTAGE && !alreadyReported;
}

/**
 * A hold wake with an undelivered "critical" report: what the retry may do.
 * Never the panel right after a brownout or below the no-refresh floor.
 */
inline Action retryAction(float voltage, bool brownoutReset) {
    if (brownoutReset || voltage < BATTERY_NO_REFRESH_VOLTAGE) return Action::CheckInOnly;
    return Action::FinalRefresh;
}

inline const char* actionName(Action a) {
    switch (a) {
        case Action::Normal: return "normal";
        case Action::Resume: return "resume";
        case Action::FinalRefresh: return "final refresh";
        case Action::CheckInOnly: return "check in only";
        case Action::Hold: return "hold";
        case Action::SkipRefresh: return "skip this refresh";
    }
    return "?";
}

}  // namespace BatteryGuard

#endif  // BATTERY_GUARD_H
