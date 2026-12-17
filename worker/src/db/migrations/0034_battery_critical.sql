-- Critical-battery alerts (lib/device-health.ts). The frame reports
-- X-Battery-State on /device_config: 'critical' on the wake where it makes its
-- final refresh (the image gets a small battery icon) and then stops checking
-- in until it's charged (firmware's battery_guard.h), 'ok' on every other
-- wake. Every /device_config overwrites it (an absent header, from older
-- firmware or a frame with no battery reading, stores NULL), so 'critical'
-- can't outlive the silence it explains.
-- 'critical' only counts (no offline alerts) while last_battery_voltage >= 3.1V;
-- below that it's ordinary low battery / offline (lib/device-health.ts).
-- battery_critical_alerted_at: when the "battery critical" alert went out
-- (one per episode; cleared once the frame reports 'ok' again).
ALTER TABLE devices ADD COLUMN battery_state TEXT;
ALTER TABLE devices ADD COLUMN battery_critical_alerted_at INTEGER;
