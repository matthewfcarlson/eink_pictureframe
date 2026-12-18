/**
 * Device health detection for owner alerts (see migrations/0025_device_alerts.sql).
 * Pure functions only — lib/health-check.ts (run hourly from index.ts's
 * scheduled()) does the D1 reads and writes, and lib/notify.ts does delivery.
 */

/**
 * A dead frame can't report that it's dead, so "offline" is inferred from
 * silence: no authenticated request for a day. Firmware never deliberately
 * sleeps longer than 24h (device_app.h's calculateSleepSeconds caps at
 * max(refresh interval ≤ 1440 min, time until the next active-window start)),
 * so any schedule wakes at least daily. Edge: a device on a full 1440-minute
 * interval sleeps right up to this line and can alert (then recover) if a
 * wake runs a few minutes long.
 */
export const OFFLINE_AFTER_SECONDS = 24 * 3600;

/**
 * Follow-up pacing while a device stays offline (devices.next_reminder_at —
 * see migrations/0027_offline_reminder_schedule.sql): weekly for its first
 * month offline, then roughly monthly, until it recovers or is muted.
 */
export const WEEKLY_REMINDER_SECONDS = 7 * 86400;
export const MONTHLY_REMINDER_AFTER_SECONDS = 30 * 86400;
export const MONTHLY_REMINDER_SECONDS = 30 * 86400;

/**
 * What a frame says about its e-paper panel (X-Display-Status on
 * /device_config; devices.display_status). Firmware watches BUSY after the
 * refresh command: `no_busy` = it never asserted (no panel / cable loose),
 * `timeout` = it never released. Firmware only reports a fault after two in a
 * row, so one of these is already debounced.
 */
export const DISPLAY_STATUSES = ["ok", "no_busy", "timeout"] as const;
export type DisplayStatus = (typeof DISPLAY_STATUSES)[number];
export const DISPLAY_FAULT_STATUSES: readonly string[] = ["no_busy", "timeout"];

export function parseDisplayStatus(value: string | null | undefined): DisplayStatus | null {
  return (DISPLAY_STATUSES as readonly string[]).includes(value ?? "") ? (value as DisplayStatus) : null;
}

/**
 * What the frame says about its battery (X-Battery-State on /device_config;
 * devices.battery_state). `critical` is sent once, on the wake where the frame
 * makes its final refresh (with a battery icon) and stops checking in until it
 * is charged (firmware battery_guard.h, at <= 3.25V resting or after a
 * brownout); `ok` on every other wake.
 */
export const BATTERY_STATES = ["ok", "critical"] as const;
export type BatteryState = (typeof BATTERY_STATES)[number];

export function parseBatteryState(value: string | null | undefined): BatteryState | null {
  return (BATTERY_STATES as readonly string[]).includes(value ?? "") ? (value as BatteryState) : null;
}

/**
 * Below this the "battery empty, waiting to be charged" treatment ends and the
 * frame is reported like any other: low battery, then offline once it's been
 * silent for a day. Same value as the firmware's BATTERY_NO_REFRESH_VOLTAGE
 * (battery_guard.h): under it the frame won't refresh at all, and a holding
 * frame checks in once when it drifts below it, so the Worker sees the drop.
 */
export const CRITICAL_HOLD_FLOOR_VOLTAGE = 3.1;

/**
 * ...and only for this long after the frame last checked in. A holding frame
 * can't always tell us it has died (its one floor report can fail on a sub-3.1V
 * cell), and X-Battery-State is unsigned, so a forged `critical` mustn't hide a
 * dead or stolen frame indefinitely: after two weeks of silence it's reported
 * offline like any other ("probably run out of charge", from its last voltage).
 */
export const CRITICAL_HOLD_MAX_SECONDS = 14 * 86400;

/** Below this, alert: roughly the last ~10% of a LiPo's usable range on this
 *  board's divider (see CLAUDE.md's battery notes: 3.0V empty, 4.2V full; the
 *  admin UI's battery pill treats 3.2V as 0%). */
export const LOW_BATTERY_VOLTAGE = 3.5;
/** Hysteresis: once alerted, only call it recovered at/above this, so a
 *  reading wobbling around 3.5V doesn't flap low/ok every hour. Plugging in
 *  USB reads >4.2V, comfortably above. */
export const LOW_BATTERY_RECOVER_VOLTAGE = 3.7;

export interface DeviceHealthInput {
  mac: string;
  label: string | null;
  lastSeenAt: number | null;
  batteryVoltage: number | null;
  offlineAlertedAt: number | null;
  lowBatteryAlertedAt: number | null;
  /** When the next "still_offline" reminder is due (only meaningful while
   *  offlineAlertedAt is set; evaluateDeviceHealth ignores it). */
  nextReminderAt?: number | null;
  /** Last X-Display-Status the frame reported (null = never; an absent header
   *  never overwrites it, so null/stale is not evidence of recovery). */
  displayStatus?: string | null;
  displayAlertedAt?: number | null;
  /** When the next "still failing" display reminder is due (NULL on an alerted
   *  device counts as due). */
  displayNextReminderAt?: number | null;
  /** Last X-Battery-State the frame reported (null = never). */
  batteryState?: string | null;
  batteryCriticalAlertedAt?: number | null;
}

export interface DeviceHealth {
  offline: boolean;
  lowBattery: boolean;
  /**
   * The frame reported a faulty panel (no_busy / timeout). Only evaluated while
   * the frame is checking in: an offline frame's last report is stale and the
   * offline alert already says something is wrong, so it isn't also a display
   * fault (and can't count as a display recovery either).
   */
  displayFault: boolean;
  /**
   * The frame said its battery is critical and it has gone quiet on purpose
   * (it wakes only to check the battery), with a last reading still at or
   * above CRITICAL_HOLD_FLOOR_VOLTAGE. Holds until it reports `ok` (or a
   * reading below the floor), so the silence that follows isn't also
   * reported as "offline".
   */
  batteryCritical: boolean;
  /** null when the device has never checked in (nothing to be overdue against). */
  offlineAfter: number | null;
}

export function evaluateDeviceHealth(d: DeviceHealthInput, now: number): DeviceHealth {
  const offlineAfter = d.lastSeenAt != null ? d.lastSeenAt + OFFLINE_AFTER_SECONDS : null;
  const v = d.batteryVoltage;
  // Hysteresis: the threshold that applies depends on whether we're already
  // in the alerted state.
  const lowBattery =
    v != null && v > 0 && (d.lowBatteryAlertedAt != null ? v < LOW_BATTERY_RECOVER_VOLTAGE : v < LOW_BATTERY_VOLTAGE);
  const offline = offlineAfter != null && now > offlineAfter;
  const displayFault = !offline && d.displayStatus != null && DISPLAY_FAULT_STATUSES.includes(d.displayStatus);
  const batteryCritical =
    d.batteryState === "critical" &&
    v != null &&
    v >= CRITICAL_HOLD_FLOOR_VOLTAGE &&
    d.lastSeenAt != null &&
    now - d.lastSeenAt <= CRITICAL_HOLD_MAX_SECONDS;
  return { offline, lowBattery, displayFault, batteryCritical, offlineAfter };
}

/** How long until the next "still offline" reminder, given how long the
 *  device has been silent as of this one. */
export function reminderIntervalSeconds(lastSeenAt: number, now: number): number {
  return now - lastSeenAt < MONTHLY_REMINDER_AFTER_SECONDS ? WEEKLY_REMINDER_SECONDS : MONTHLY_REMINDER_SECONDS;
}

export type AlertKind =
  | "offline"
  | "still_offline"
  | "back_online"
  | "low_battery"
  | "battery_ok"
  | "battery_critical"
  | "still_battery_critical"
  | "display_fault"
  | "still_display_fault"
  | "display_ok";

export interface DeviceAlert {
  kind: AlertKind;
  mac: string;
  label: string | null;
  lastSeenAt: number | null;
  batteryVoltage: number | null;
  /** The reported panel status behind a display_* alert (no_busy / timeout / ok). */
  displayStatus?: string | null;
  /** When the display fault was first alerted (for "failing for N days"). */
  displayAlertedAt?: number | null;
}

export interface DeviceAlertPlan {
  alerts: DeviceAlert[];
  /** New alert-state columns to persist (unchanged values when nothing fired). */
  offlineAlertedAt: number | null;
  lowBatteryAlertedAt: number | null;
  nextReminderAt: number | null;
  displayAlertedAt: number | null;
  displayNextReminderAt: number | null;
  batteryCriticalAlertedAt: number | null;
}

export interface PlanOptions {
  /**
   * Fleet-outage guard (see isFleetOutage): withhold the first "offline"
   * alert for devices last seen at/after this epoch — the ones that just
   * crossed the 24h line together. They stay un-alerted, so they're
   * reconsidered next run; once they fall out of the window (another day of
   * silence) they alert normally, and if they come back nothing was sent.
   */
  suppressNewOfflineSince?: number | null;
}

/**
 * State transitions for one device. Alerts fire when health differs from
 * what was last alerted, plus a "still_offline" follow-up whenever
 * `nextReminderAt` has passed (weekly for the first 30 days offline, then
 * monthly — see reminderIntervalSeconds). A NULL nextReminderAt on an
 * alerted device counts as due.
 *
 * lib/health-check.ts's candidate query mirrors these conditions in SQL so
 * only devices with something to do are loaded — keep the two in sync
 * (test/unit/health-check.test.ts checks them against each other).
 */
export function planDeviceAlerts(d: DeviceHealthInput, now: number, opts: PlanOptions = {}): DeviceAlertPlan {
  const health = evaluateDeviceHealth(d, now);
  const alerts: DeviceAlert[] = [];
  const base = { mac: d.mac, label: d.label, lastSeenAt: d.lastSeenAt, batteryVoltage: d.batteryVoltage };
  let offlineAlertedAt = d.offlineAlertedAt;
  let lowBatteryAlertedAt = d.lowBatteryAlertedAt;
  let nextReminderAt = d.nextReminderAt ?? null;
  let displayAlertedAt = d.displayAlertedAt ?? null;
  let displayNextReminderAt = d.displayNextReminderAt ?? null;
  let batteryCriticalAlertedAt = d.batteryCriticalAlertedAt ?? null;

  // A frame that reported a critical battery has gone quiet deliberately and
  // its owner was told why, so its silence isn't news: no offline alert or
  // reminder until it reports `ok` again. (Already-alerted offline state is
  // left as it is, so back_online still pairs with an offline alert.)
  if (health.offline && !health.batteryCritical) {
    const suppressed =
      offlineAlertedAt == null && opts.suppressNewOfflineSince != null && d.lastSeenAt! >= opts.suppressNewOfflineSince;
    const reminderDue = offlineAlertedAt != null && (nextReminderAt == null || nextReminderAt <= now);
    if ((offlineAlertedAt == null && !suppressed) || reminderDue) {
      alerts.push({ kind: offlineAlertedAt == null ? "offline" : "still_offline", ...base });
      offlineAlertedAt ??= now;
      nextReminderAt = now + reminderIntervalSeconds(d.lastSeenAt!, now);
    }
  } else if (!health.offline && offlineAlertedAt != null) {
    alerts.push({ kind: "back_online", ...base });
    offlineAlertedAt = null;
    nextReminderAt = null;
  }

  if (health.batteryCritical && batteryCriticalAlertedAt == null) {
    // Also counts as the low-battery alert (sent instead of it if both are due
    // at once), so charging it produces one "battery_ok".
    alerts.push({ kind: "battery_critical", ...base });
    batteryCriticalAlertedAt = now;
    lowBatteryAlertedAt ??= now;
    nextReminderAt = now + WEEKLY_REMINDER_SECONDS;
  } else if (
    health.batteryCritical &&
    offlineAlertedAt == null && // next_reminder_at belongs to the offline alert while one is open
    (nextReminderAt ?? batteryCriticalAlertedAt! + WEEKLY_REMINDER_SECONDS) <= now
  ) {
    // Weekly "still waiting to be charged" nudges. next_reminder_at is free
    // for this: offline reminders never run while batteryCritical holds. Once
    // the hold stops counting (below 3.1V, or CRITICAL_HOLD_MAX_SECONDS of
    // silence) the offline alert and its own reminders take over. No schedule
    // yet (alerted before reminders existed) counts a week from the alert.
    alerts.push({ kind: "still_battery_critical", ...base });
    nextReminderAt = now + WEEKLY_REMINDER_SECONDS;
  }
  // No recovery message of its own: the frame resumes at the same 3.7V that
  // ends low_battery, so battery_ok carries the good news, and the `ok` report
  // itself clears battery_critical_alerted_at (auth-device.ts's
  // recordDeviceSeen), ready for the next episode. Any check-in that doesn't
  // say `critical` (including older firmware, e.g. after a rollback) ends it.

  // A critical report counts as low whatever the voltage says (a brownout can
  // report critical at a resting 3.6V), so it never pairs with battery_ok.
  const lowNow = health.lowBattery || health.batteryCritical;
  if (lowNow && lowBatteryAlertedAt == null) {
    alerts.push({ kind: "low_battery", ...base });
    lowBatteryAlertedAt = now;
  } else if (!lowNow && lowBatteryAlertedAt != null) {
    alerts.push({ kind: "battery_ok", ...base });
    lowBatteryAlertedAt = null;
  }

  // Display faults: same one-alert/recovery/reminder shape as offline, but
  // driven by an explicit report, so the fleet-outage guard doesn't apply.
  // Recovery needs a *fresh* "ok" report while the frame is checking in -
  // never mere absence of a fault, a missing header, or a stale status.
  const displayInput = { ...base, displayStatus: d.displayStatus ?? null };
  if (health.displayFault) {
    const reminderDue = displayAlertedAt != null && (displayNextReminderAt == null || displayNextReminderAt <= now);
    if (displayAlertedAt == null || reminderDue) {
      const kind = displayAlertedAt == null ? "display_fault" : "still_display_fault";
      alerts.push({ kind, ...displayInput, displayAlertedAt });
      displayAlertedAt ??= now;
      displayNextReminderAt = now + reminderIntervalSeconds(displayAlertedAt, now);
    }
  } else if (displayAlertedAt != null && !health.offline && d.displayStatus === "ok") {
    alerts.push({ kind: "display_ok", ...displayInput });
    displayAlertedAt = null;
    displayNextReminderAt = null;
  }

  return {
    alerts,
    offlineAlertedAt,
    lowBatteryAlertedAt,
    nextReminderAt,
    displayAlertedAt,
    displayNextReminderAt,
    batteryCriticalAlertedAt,
  };
}

/** A spike only counts as an outage at this size — a household's 3 frames
 *  losing the same WiFi is a real alert, not our outage. */
export const OUTAGE_MIN_DEVICES = 20;
/** ...and when at least this share of recently active devices went silent
 *  in the same day. A handful of frames dying daily stays far below it. */
export const OUTAGE_FRACTION = 0.2;

/**
 * Whether this run looks like *our* outage (a bad deploy, a firmware bug,
 * a Cloudflare incident) rather than many owners' frames independently
 * dying: `justOffline` devices crossed the 24h line within the last day, out
 * of `recentlyActive` seen within the last two days (which includes them).
 */
export function isFleetOutage(recentlyActive: number, justOffline: number): boolean {
  return justOffline >= OUTAGE_MIN_DEVICES && justOffline >= OUTAGE_FRACTION * recentlyActive;
}
