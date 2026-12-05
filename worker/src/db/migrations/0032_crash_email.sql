-- Crash / failed-update alert emails (lib/crash-email.ts): when a frame reports a
-- crash or rolled-back update, or an OTA update that failed to install, its
-- owner's verified addresses get one email - at most one per device per 7 days
-- PER KIND (a crash doesn't hold back a failed-update notice, or vice versa).
-- These are when the last of each went out; claimed with a conditional UPDATE so
-- two reports landing at once can't both send.
ALTER TABLE devices ADD COLUMN last_crash_email_at INTEGER;
ALTER TABLE devices ADD COLUMN last_ota_email_at INTEGER;
