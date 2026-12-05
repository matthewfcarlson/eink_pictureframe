/**
 * Per-credential PRF wraps of the account's sharing private key
 * (migrations/0030_credential_wraps.sql). Additive by design: a synced passkey
 * is one credential used from many browsers whose PRF outputs can differ, so
 * each distinct output gets its own wrap and nothing overwrites another's.
 */

export interface CredentialWrap {
  wrapped_sharing_key: string;
  wrap_nonce: string;
}

/** More than this many distinct PRF outputs for one credential is not a real
 *  situation (browsers x devices that differ); the cap only bounds what a
 *  stolen session could pile up. At the cap the OLDEST wrap is evicted so a
 *  legitimate new browser can always enroll - a browser whose wrap was evicted
 *  just re-enrolls via recovery code + one passkey login. */
export const MAX_WRAPS_PER_CREDENTIAL = 8;

/** Newest first. */
export async function listWraps(db: D1Database, credentialId: string): Promise<CredentialWrap[]> {
  const { results } = await db
    .prepare(
      "SELECT wrapped_sharing_key, wrap_nonce FROM credential_wraps WHERE credential_id = ? ORDER BY id DESC"
    )
    .bind(credentialId)
    .all<CredentialWrap>();
  return results;
}

/** First-ever wrap for a credential (no proof needed: there is nothing to
 *  overwrite). A no-op if the credential already has any wrap. */
export async function backfillWrapIfNone(
  db: D1Database,
  userId: string,
  credentialId: string,
  wrap: CredentialWrap,
  now: number
): Promise<boolean> {
  const res = await db
    .prepare(
      `INSERT INTO credential_wraps (credential_id, user_id, wrapped_sharing_key, wrap_nonce, created_at)
       SELECT ?, ?, ?, ?, ?
       WHERE NOT EXISTS (SELECT 1 FROM credential_wraps WHERE credential_id = ?)`
    )
    .bind(credentialId, userId, wrap.wrapped_sharing_key, wrap.wrap_nonce, now, credentialId)
    .run();
  return (res.meta?.changes ?? 0) > 0;
}

/** Adds a wrap (a new PRF output enrolling), keeping every existing one;
 *  evicts the oldest beyond MAX_WRAPS_PER_CREDENTIAL. Identical ciphertext is
 *  ignored. Callers must have verified a sharing-key possession proof. */
export async function appendWrap(
  db: D1Database,
  userId: string,
  credentialId: string,
  wrap: CredentialWrap,
  now: number
): Promise<void> {
  await db
    .prepare(
      `INSERT OR IGNORE INTO credential_wraps (credential_id, user_id, wrapped_sharing_key, wrap_nonce, created_at)
       VALUES (?, ?, ?, ?, ?)`
    )
    .bind(credentialId, userId, wrap.wrapped_sharing_key, wrap.wrap_nonce, now)
    .run();
  await db
    .prepare(
      `DELETE FROM credential_wraps WHERE credential_id = ? AND id NOT IN (
         SELECT id FROM credential_wraps WHERE credential_id = ? ORDER BY id DESC LIMIT ?)`
    )
    .bind(credentialId, credentialId, MAX_WRAPS_PER_CREDENTIAL)
    .run();
}
