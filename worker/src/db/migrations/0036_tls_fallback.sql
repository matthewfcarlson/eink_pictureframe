-- TLS certificate fallback (firmware 0.5.9+, tls_fallback.h). A claimed frame
-- whose certificate check has failed for ~3 days retries without it and says
-- so with X-TLS-Fallback: 1 on /device_config. Every /device_config overwrites
-- tls_fallback (absent header = 0), so it clears by itself once the frame
-- verifies again. tls_fallback_since: when the current episode started (NULL
-- when not in fallback). tls_fallback_email_at: last owner email about it (at
-- most one per 7 days, lib/tls-fallback-email.ts).
ALTER TABLE devices ADD COLUMN tls_fallback INTEGER NOT NULL DEFAULT 0;
ALTER TABLE devices ADD COLUMN tls_fallback_since INTEGER;
ALTER TABLE devices ADD COLUMN tls_fallback_email_at INTEGER;
