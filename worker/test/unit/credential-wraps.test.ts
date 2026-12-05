import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { describe, expect, it } from "vitest";
import {
  aesGcmDecryptFromStrings,
  aesGcmEncryptToStrings,
  deriveKekFromPrf,
} from "../../src/client/crypto";
import {
  MAX_WRAPS_PER_CREDENTIAL,
  appendWrap,
  backfillWrapIfNone,
  listWraps,
} from "../../src/lib/credential-wraps";

/**
 * The bug this guards: a synced passkey is ONE credential used from several
 * browsers whose PRF outputs can differ. A single wrap slot that "repair"
 * overwrote meant browser A repairing locked out browser B (and vice versa).
 * These run against the real schema (every migration, node:sqlite behind a
 * minimal D1 adapter) and real WebCrypto wraps.
 */

const MIGRATIONS_DIR = join(__dirname, "../../src/db/migrations");
type Param = string | number | null;

function makeDb(upTo?: string) {
  const db = new DatabaseSync(":memory:");
  for (const f of readdirSync(MIGRATIONS_DIR).filter((f) => f.endsWith(".sql")).sort()) {
    if (upTo && f > upTo) break;
    db.exec(readFileSync(join(MIGRATIONS_DIR, f), "utf8"));
  }
  const stmt = (sql: string, args: Param[] = []) => ({
    bind: (...a: Param[]) => stmt(sql, a),
    async all() { return { results: db.prepare(sql).all(...args) }; },
    async run() { return { meta: { changes: Number(db.prepare(sql).run(...args).changes) } }; },
  });
  return { raw: db, d1: { prepare: (sql: string) => stmt(sql) } as unknown as D1Database };
}

function seedCredential(db: DatabaseSync, legacy?: { wrap: string; nonce: string }) {
  db.exec("PRAGMA foreign_keys = ON");
  db.prepare("INSERT INTO users (id, created_at) VALUES ('u1', 1)").run();
  db.prepare(
    "INSERT INTO credentials (id, user_id, public_key, counter, created_at, wrapped_sharing_key, wrap_nonce) VALUES ('c1','u1','pk',0,1,?,?)"
  ).run(legacy?.wrap ?? null, legacy?.nonce ?? null);
}

const prf = (n: number) => new Uint8Array(32).fill(n).buffer;
async function wrapWith(prfByte: number, secret: Uint8Array) {
  const { nonce, ciphertext } = await aesGcmEncryptToStrings(await deriveKekFromPrf(prf(prfByte)), secret);
  return { wrapped_sharing_key: ciphertext, wrap_nonce: nonce };
}
/** What the login client does: try each wrap with this browser's PRF output. */
async function tryUnlock(wraps: { wrapped_sharing_key: string; wrap_nonce: string }[], prfByte: number) {
  const kek = await deriveKekFromPrf(prf(prfByte));
  for (const w of wraps) {
    try { return await aesGcmDecryptFromStrings(kek, w.wrap_nonce, w.wrapped_sharing_key); } catch { /* next */ }
  }
  return null;
}

describe("credential_wraps", () => {
  const secret = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]);

  it("two browsers with different PRF outputs can both unlock, whichever enrolled last", async () => {
    const { raw, d1 } = makeDb();
    seedCredential(raw);
    // Browser A enrolls first, then B (different PRF output) - the old code
    // would have overwritten A's wrap here.
    await backfillWrapIfNone(d1, "u1", "c1", await wrapWith(0xaa, secret), 10);
    await appendWrap(d1, "u1", "c1", await wrapWith(0xbb, secret), 20);

    const wraps = await listWraps(d1, "c1");
    expect(wraps).toHaveLength(2);
    expect(await tryUnlock(wraps, 0xaa)).toEqual(secret);
    expect(await tryUnlock(wraps, 0xbb)).toEqual(secret);
    expect(await tryUnlock(wraps, 0xcc)).toBeNull(); // a third browser: none open -> it must enroll
  });

  it("a third browser enrolling leaves the first two intact", async () => {
    const { raw, d1 } = makeDb();
    seedCredential(raw);
    await backfillWrapIfNone(d1, "u1", "c1", await wrapWith(0xaa, secret), 10);
    await appendWrap(d1, "u1", "c1", await wrapWith(0xbb, secret), 20);
    await appendWrap(d1, "u1", "c1", await wrapWith(0xcc, secret), 30);
    const wraps = await listWraps(d1, "c1");
    for (const b of [0xaa, 0xbb, 0xcc]) expect(await tryUnlock(wraps, b)).toEqual(secret);
  });

  it("backfill only writes a credential's first wrap", async () => {
    const { raw, d1 } = makeDb();
    seedCredential(raw);
    expect(await backfillWrapIfNone(d1, "u1", "c1", await wrapWith(0xaa, secret), 10)).toBe(true);
    expect(await backfillWrapIfNone(d1, "u1", "c1", await wrapWith(0xbb, secret), 20)).toBe(false);
    expect(await listWraps(d1, "c1")).toHaveLength(1);
  });

  it("re-sending an identical wrap does not duplicate it", async () => {
    const { raw, d1 } = makeDb();
    seedCredential(raw);
    const w = await wrapWith(0xaa, secret);
    await appendWrap(d1, "u1", "c1", w, 10);
    await appendWrap(d1, "u1", "c1", w, 11);
    expect(await listWraps(d1, "c1")).toHaveLength(1);
  });

  it("at the cap the oldest wrap is evicted, never a newer one", async () => {
    const { raw, d1 } = makeDb();
    seedCredential(raw);
    for (let i = 0; i < MAX_WRAPS_PER_CREDENTIAL + 2; i++) {
      await appendWrap(d1, "u1", "c1", await wrapWith(i + 1, secret), 100 + i);
    }
    const wraps = await listWraps(d1, "c1");
    expect(wraps).toHaveLength(MAX_WRAPS_PER_CREDENTIAL);
    expect(await tryUnlock(wraps, 1)).toBeNull(); // oldest two gone
    expect(await tryUnlock(wraps, 2)).toBeNull();
    expect(await tryUnlock(wraps, MAX_WRAPS_PER_CREDENTIAL + 2)).toEqual(secret); // newest kept
  });

  it("the migration carries an existing single wrap into the new table", async () => {
    const { raw, d1 } = makeDb("0029_image_pipeline_version.sql");
    const legacy = await wrapWith(0xaa, secret);
    seedCredential(raw, { wrap: legacy.wrapped_sharing_key, nonce: legacy.wrap_nonce });
    raw.exec(readFileSync(join(MIGRATIONS_DIR, "0030_credential_wraps.sql"), "utf8"));
    const wraps = await listWraps(d1, "c1");
    expect(wraps).toEqual([legacy]);
    expect(await tryUnlock(wraps, 0xaa)).toEqual(secret);
  });

  it("deleting a credential removes its wraps", async () => {
    const { raw, d1 } = makeDb();
    seedCredential(raw);
    await appendWrap(d1, "u1", "c1", await wrapWith(0xaa, secret), 10);
    raw.exec("DELETE FROM credentials WHERE id = 'c1'");
    expect(await listWraps(d1, "c1")).toHaveLength(0);
  });
});
