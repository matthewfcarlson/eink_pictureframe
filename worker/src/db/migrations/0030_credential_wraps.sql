-- A credential can have SEVERAL PRF-wrapped copies of the account's sharing
-- private key, instead of the single credentials.wrapped_sharing_key.
--
-- Why: a synced passkey (iCloud Keychain) is one credentials row used from many
-- browsers/devices, and the PRF output it returns is not guaranteed identical
-- across them. With one slot, "repair" (re-wrap under this browser's PRF
-- output) overwrote the slot, so repairing in browser A locked out browser B,
-- whose repair then locked out A - and using the recovery code in one browser
-- made it the next one to repair. Now each distinct PRF output gets its own
-- wrap; the client trial-decrypts the credential's wraps and appends a new one
-- only when none open. Nothing ever overwrites another browser's wrap.
--
-- The old credentials.wrapped_sharing_key/wrap_nonce columns are left in place
-- but no longer read or written (SQLite column drops are not worth the risk).
CREATE TABLE credential_wraps (
  id                  INTEGER PRIMARY KEY AUTOINCREMENT,
  credential_id       TEXT    NOT NULL REFERENCES credentials(id) ON DELETE CASCADE,
  user_id             TEXT    NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  wrapped_sharing_key TEXT    NOT NULL,
  wrap_nonce          TEXT    NOT NULL,
  created_at          INTEGER NOT NULL,
  UNIQUE (credential_id, wrapped_sharing_key)
);
CREATE INDEX idx_credential_wraps_credential ON credential_wraps(credential_id);

INSERT INTO credential_wraps (credential_id, user_id, wrapped_sharing_key, wrap_nonce, created_at)
SELECT id, user_id, wrapped_sharing_key, wrap_nonce, created_at
FROM credentials
WHERE wrapped_sharing_key IS NOT NULL AND wrap_nonce IS NOT NULL;
