-- Display fault alerts (lib/device-health.ts): the frame reports, via the
-- X-Display-Status header on /device_config, whether its last e-paper refresh
-- looked healthy ('ok') or the panel never raised BUSY / never released it
-- ('no_busy' / 'timeout' - disconnected or unresponsive). NULL = never
-- reported (older firmware, or no refresh recorded yet); an absent header
-- leaves this column alone, so silence is never mistaken for recovery.
-- display_alerted_at / display_next_reminder_at mirror offline_alerted_at /
-- next_reminder_at: when the fault alert fired, and when the next "still
-- failing" reminder is due (NULL on an alerted device counts as due).
ALTER TABLE devices ADD COLUMN display_status TEXT;
ALTER TABLE devices ADD COLUMN display_alerted_at INTEGER;
ALTER TABLE devices ADD COLUMN display_next_reminder_at INTEGER;
