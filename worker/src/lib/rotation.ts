import type { Env, ImageMeta, RotationSnapshot } from "../types";
import { kvKeys } from "./kv-keys";
import { resolveImageBoard, type BoardId } from "./media-constants";
import { isAnyDateWindowActive, localMonthDay, parseStoredDateWindows, type DateWindow, type MonthDay } from "./date-windows";
import { resolveScheduleConfig } from "./schedule";

/** How many served image ids we keep around per device. The pick only ever
 *  consults the newest recentWindow(imageCount) of them; the rest are kept so
 *  the window can grow again after images are added, without a cold history.
 *  Capped because this list rides along in every KV snapshot read. */
const RECENT_HISTORY_CAP = 32;

/** How far back "don't show me that again yet" reaches: about half the
 *  collection. 1 image -> 0 (the only image has to repeat); 2 -> 1 (strict
 *  alternation); 10 -> 5; 100 -> capped at RECENT_HISTORY_CAP. */
function recentWindow(imageCount: number): number {
  return Math.min(RECENT_HISTORY_CAP, Math.floor(imageCount / 2));
}

/** Only images with a variant for `board`: one without (uploaded after the
 *  board was deprecated, or from before it existed) would just be the
 *  "no images" screen on that frame, so it isn't offered at all. */
async function loadImagesForKey(env: Env, deviceKey: string, board: BoardId): Promise<ImageMeta[]> {
  const imagesResult = await env.DB.prepare(
    `SELECT id, filename, key_version FROM images
     WHERE device_key = ?1
       AND EXISTS (SELECT 1 FROM image_variants v WHERE v.image_id = images.id AND v.board = ?2)
     ORDER BY filename ASC`
  )
    .bind(deviceKey, board)
    .all<{ id: string; filename: string; key_version: number }>();

  return imagesResult.results.map((row) => ({
    id: row.id,
    filename: row.filename,
    sourceDeviceKey: deviceKey,
    keyVersion: row.key_version,
  }));
}

/** Bucket ids a device's rotation merges together — see migrations/0007_buckets.sql.
 *  Only ever called with a real, registered device's mac: routes/image-packed.ts
 *  and routes/hash.ts short-circuit to the QR-registration image before ever
 *  reaching rotation for an unclaimed device, so there's no 'default'-deviceKey
 *  case to special-case here (see lib/auth-device.ts's resolveDeviceKey). */
async function getSubscribedBucketIds(env: Env, deviceKey: string): Promise<string[]> {
  const rows = await env.DB.prepare("SELECT bucket_id FROM device_buckets WHERE device_mac = ?")
    .bind(deviceKey)
    .all<{ bucket_id: string }>();
  return rows.results.map((row) => row.bucket_id);
}

function parseRecentImageIds(raw: string | null | undefined): string[] {
  if (!raw) return [];
  try {
    const parsed = JSON.parse(raw);
    if (!Array.isArray(parsed)) return [];
    return parsed.filter((id): id is string => typeof id === "string").slice(0, RECENT_HISTORY_CAP);
  } catch {
    return []; // Corrupt history just means a less-spaced-out pick, never a 500.
  }
}

/**
 * KV holds the live, hot-path rotation state. D1's rotation_state table is a
 * durable mirror written asynchronously (via ctx.waitUntil) — see plan §KV design.
 * If KV is missing the key (cold start / eviction), we rebuild from D1 and re-seed KV.
 */
async function loadSnapshotFromD1(env: Env, deviceKey: string): Promise<RotationSnapshot> {
  const bucketIds = await getSubscribedBucketIds(env, deviceKey);
  // The board it last reported (on /device_config, which precedes every
  // /image_packed), mapped the same way the image routes map X-Device-Board.
  const device = await env.DB.prepare("SELECT board FROM devices WHERE mac = ?")
    .bind(deviceKey)
    .first<{ board: string | null }>();
  const board = resolveImageBoard(device?.board);
  const perBucketImages = await Promise.all(bucketIds.map((bucketId) => loadImagesForKey(env, bucketId, board)));
  const images = perBucketImages.flat().sort((a, b) => a.filename.localeCompare(b.filename));
  const { bucketWindows, takeoverBucketIds } = await loadBucketWindows(env, deviceKey);

  const stateRow = await env.DB.prepare(
    `SELECT last_returned, last_bucket_id, recent_image_ids FROM rotation_state WHERE device_key = ?`
  )
    .bind(deviceKey)
    .first<{ last_returned: string | null; last_bucket_id: string | null; recent_image_ids: string | null }>();

  return {
    lastReturned: stateRow?.last_returned ?? null,
    lastBucketId: stateRow?.last_bucket_id ?? null,
    recentImageIds: parseRecentImageIds(stateRow?.recent_image_ids),
    images,
    bucketWindows,
    takeoverBucketIds,
  };
}

/** Date windows of the device's date-bound subscribed buckets (only those
 *  with at least one window), and which of those take over the frame while
 *  active. Cached in the snapshot *unfiltered*: which of them is active is
 *  decided at pick time (effectivePool), since the KV snapshot has no TTL and
 *  would otherwise go stale at midnight. A takeover flag on a bucket with no
 *  windows is ignored. */
async function loadBucketWindows(
  env: Env,
  deviceKey: string
): Promise<{ bucketWindows: Record<string, DateWindow[]>; takeoverBucketIds: string[] }> {
  const rows = await env.DB.prepare(
    `SELECT b.id AS id, b.date_windows AS date_windows, b.date_takeover AS date_takeover FROM buckets b
     JOIN device_buckets db ON db.bucket_id = b.id
     WHERE db.device_mac = ? AND b.date_windows IS NOT NULL
     ORDER BY b.id`
  )
    .bind(deviceKey)
    .all<{ id: string; date_windows: string | null; date_takeover: number | null }>();
  const bucketWindows: Record<string, DateWindow[]> = {};
  const takeoverBucketIds: string[] = [];
  for (const row of rows.results) {
    const windows = parseStoredDateWindows(row.date_windows);
    if (windows.length === 0) continue;
    bucketWindows[row.id] = windows;
    if (row.date_takeover) takeoverBucketIds.push(row.id);
  }
  return { bucketWindows, takeoverBucketIds };
}

/**
 * The device's local calendar date "now", from its schedule override's
 * timezone_offset_minutes (UTC if it has none — a schedule set only over BLE
 * isn't reported to the Worker). /hash, /current and /image_packed all resolve
 * it here so they agree on which date-bound buckets are active.
 */
export async function deviceLocalDate(env: Env, deviceKey: string, nowMs: number = Date.now()): Promise<MonthDay> {
  const { config } = await resolveScheduleConfig(env, deviceKey);
  return localMonthDay(nowMs, config.timezone_offset_minutes ?? 0);
}

/** Any fixed date: effectivePool never reads it for a snapshot with no
 *  date-bound buckets. */
const DATE_IRRELEVANT: MonthDay = { month: 1, day: 1 };

/** The date to pass to peekPendingImage: deviceLocalDate, but skipping the
 *  schedule lookup on the hot path when none of the frame's buckets has
 *  windows (the pick then doesn't depend on the date at all). */
export async function rotationDate(
  env: Env,
  deviceKey: string,
  snapshot: RotationSnapshot,
  nowMs: number = Date.now()
): Promise<MonthDay> {
  if (Object.keys(snapshot.bucketWindows ?? {}).length === 0) return DATE_IRRELEVANT;
  return deviceLocalDate(env, deviceKey, nowMs);
}

/**
 * The images rotation may draw from on `today`:
 *  - a date-bound bucket outside all its windows offers nothing;
 *  - an active "takeover" bucket (buckets.date_takeover) that has an image for
 *    this board wins outright: only the active takeover buckets are offered
 *    (several share), pausing normal and mix-in buckets;
 *  - otherwise the normal (window-less) buckets plus the active "mix-in"
 *    date-bound buckets, which just join the usual rotation for their dates.
 *    So an active but empty takeover bucket falls back here, not to "no images".
 * Pure and order-preserving, so the seeded pick stays deterministic.
 */
export function effectivePool(snapshot: RotationSnapshot, today: MonthDay): ImageMeta[] {
  const windows = snapshot.bucketWindows ?? {};
  if (Object.keys(windows).length === 0) return snapshot.images;
  const takeover = new Set(snapshot.takeoverBucketIds ?? []);
  const activeTakeover: ImageMeta[] = [];
  const mixed: ImageMeta[] = [];
  for (const img of snapshot.images) {
    const w = windows[img.sourceDeviceKey];
    if (!w) mixed.push(img);
    else if (!isAnyDateWindowActive(today, w)) continue;
    else if (takeover.has(img.sourceDeviceKey)) activeTakeover.push(img);
    else mixed.push(img);
  }
  return activeTakeover.length > 0 ? activeTakeover : mixed;
}

export async function getRotationSnapshot(env: Env, deviceKey: string): Promise<RotationSnapshot> {
  const cacheKey = kvKeys.rotation(deviceKey);
  const cached = await env.KV.get<Partial<RotationSnapshot>>(cacheKey, "json");
  // Field-by-field rather than `return cached`: a snapshot cached by an older
  // deploy (sequential cursor, no history) is still a usable starting point.
  if (cached) {
    return {
      lastReturned: cached.lastReturned ?? null,
      lastBucketId: cached.lastBucketId ?? null,
      recentImageIds: cached.recentImageIds ?? [],
      images: cached.images ?? [],
      bucketWindows: cached.bucketWindows ?? {},
      takeoverBucketIds: cached.takeoverBucketIds ?? [],
    };
  }

  const snapshot = await loadSnapshotFromD1(env, deviceKey);
  await env.KV.put(cacheKey, JSON.stringify(snapshot));
  return snapshot;
}

/** Call after any admin image upload/delete for `deviceKey` so the next request re-reads D1. */
export async function invalidateRotationCache(env: Env, deviceKey: string): Promise<void> {
  await env.KV.delete(kvKeys.rotation(deviceKey));
}

/** Call in addition to invalidateRotationCache(bucketId) after any upload/delete against
 *  a bucket — every device subscribed to it has its own cached snapshot that also needs
 *  busting, since it embeds this bucket's images at cache-population time. */
export async function invalidateRotationCacheForBucketConsumers(env: Env, bucketId: string): Promise<void> {
  const rows = await env.DB.prepare("SELECT device_mac FROM device_buckets WHERE bucket_id = ?")
    .bind(bucketId)
    .all<{ device_mac: string }>();
  await Promise.all(rows.results.map((row) => invalidateRotationCache(env, row.device_mac)));
}

/** FNV-1a over the state the pick is derived from. Not a security hash — it
 *  just has to smear neighbouring states (one image id different) into
 *  unrelated seeds. */
function seedFor(deviceKey: string, snapshot: RotationSnapshot): number {
  const material = [
    deviceKey, // two frames in one house share buckets; they must not share picks
    snapshot.lastReturned ?? "",
    snapshot.recentImageIds.join(","),
    snapshot.images.map((img) => img.id).join(","),
  ].join("|");

  let hash = 0x811c9dc5;
  for (let i = 0; i < material.length; i++) {
    hash ^= material.charCodeAt(i);
    hash = Math.imul(hash, 0x01000193);
  }
  return hash >>> 0;
}

/** mulberry32 — a tiny seeded PRNG. Workers have crypto.getRandomValues, but the
 *  pick has to be *reproducible from stored state*: /hash and the /image_packed
 *  that follows it must agree on which image is next (and /current must report
 *  that same one), and only /image_packed writes state. Seeding from the
 *  snapshot gets that for free — the state changes on every serve, so the
 *  sequence still looks shuffled. */
function mulberry32(seed: number): () => number {
  let a = seed;
  return () => {
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

/** No eligible bucket weighs more than this many times the smallest one, so a
 *  2000-photo bucket can't bury a 30-photo one: at 4x, those two split 80/20
 *  rather than 98.5/1.5. */
const MAX_BUCKET_WEIGHT_RATIO = 4;

/** Picks one pool with probability proportional to its size — capped at
 *  MAX_BUCKET_WEIGHT_RATIO times the smallest pool — given a uniform roll in
 *  [0, 1). Pools are never empty — they come from grouping real images. */
function pickWeightedBucket(pools: ImageMeta[][], roll: number): ImageMeta[] {
  const cap = Math.min(...pools.map((pool) => pool.length)) * MAX_BUCKET_WEIGHT_RATIO;
  const weights = pools.map((pool) => Math.min(pool.length, cap));
  const total = weights.reduce((sum, weight) => sum + weight, 0);
  let target = Math.floor(roll * total);
  for (let i = 0; i < pools.length; i++) {
    if (target < weights[i]!) return pools[i]!;
    target -= weights[i]!;
  }
  return pools[pools.length - 1]!; // unreachable for roll < 1; keeps the type total
}

/**
 * The image that would be served next, without advancing. Never mutates state,
 * and returns the same image for the same snapshot — see mulberry32 above.
 *
 * "Human random" rather than sequential or uniform-random-over-images:
 *  - Never twice in a row from the same bucket, as long as some other
 *    subscribed bucket has an image to offer. Someone flipping through their
 *    own albums by hand doesn't serve one album to exhaustion.
 *  - Bucket chosen weighted by its image count, so among the eligible
 *    buckets every image has roughly the same chance — but capped at
 *    MAX_BUCKET_WEIGHT_RATIO times the smallest eligible bucket, so a huge
 *    bucket can't starve a small one. With exactly two buckets the rule still forces
 *    strict alternation however lopsided they are; weighting only matters
 *    from three buckets up.
 *  - Within the chosen bucket, images inside the recency window are skipped, so
 *    the same photo doesn't come back around immediately.
 */
export function peekPendingImage(deviceKey: string, fullSnapshot: RotationSnapshot, today: MonthDay): ImageMeta | null {
  // Everything below (seed, recency window, bucket alternation) works on the
  // pool offered today, never on the whole snapshot: a 3-photo holiday bucket
  // next to 200 normal photos must size its recency window from 3, or every
  // pick would be "recent" and could repeat the last one forever.
  const snapshot: RotationSnapshot = { ...fullSnapshot, images: effectivePool(fullSnapshot, today) };
  if (snapshot.images.length === 0) return null;

  // Insertion order follows snapshot.images (filename-sorted), so bucket order
  // — and therefore the pick — is stable across requests.
  const byBucket = new Map<string, ImageMeta[]>();
  for (const img of snapshot.images) {
    const pool = byBucket.get(img.sourceDeviceKey);
    if (pool) pool.push(img);
    else byBucket.set(img.sourceDeviceKey, [img]);
  }

  const random = mulberry32(seedFor(deviceKey, snapshot));

  let bucketIds = [...byBucket.keys()];
  if (bucketIds.length > 1 && snapshot.lastBucketId) {
    const others = bucketIds.filter((bucketId) => bucketId !== snapshot.lastBucketId);
    if (others.length > 0) bucketIds = others;
  }
  const pool = pickWeightedBucket(bucketIds.map((bucketId) => byBucket.get(bucketId)!), random());

  // A bucket smaller than the recency window can't avoid repeats — fall back to
  // the whole bucket rather than abandoning the bucket rule to dodge one.
  const recent = new Set(snapshot.recentImageIds.slice(0, recentWindow(snapshot.images.length)));
  const fresh = pool.filter((img) => !recent.has(img.id));
  const candidates = fresh.length > 0 ? fresh : pool;
  return candidates[Math.floor(random() * candidates.length)] ?? null;
}

/**
 * Record a successful /image_packed response, which is what makes the next
 * peekPendingImage() pick something else (there's no cursor to bump — the pick
 * is derived from this state).
 * `snapshot` must be the full one from getRotationSnapshot (not a filtered
 * pool): it's written back to KV as-is.
 * Writes KV synchronously (the hot-path source of truth) and returns a thunk the
 * caller should pass to ctx.waitUntil() to mirror the change into D1 asynchronously.
 */
export async function markServed(
  env: Env,
  deviceKey: string,
  snapshot: RotationSnapshot,
  servedImage: ImageMeta
): Promise<() => Promise<void>> {
  // Drop ids that are no longer in any subscribed bucket along the way: a
  // deleted image left in the history would otherwise sit in the recency window
  // blocking nothing, and the window is sized in ids, so ghosts cost spacing.
  const live = new Set(snapshot.images.map((img) => img.id));
  const recentImageIds = [
    servedImage.id,
    ...snapshot.recentImageIds.filter((id) => id !== servedImage.id && live.has(id)),
  ].slice(0, RECENT_HISTORY_CAP);
  const updated: RotationSnapshot = {
    ...snapshot,
    lastReturned: servedImage.id,
    lastBucketId: servedImage.sourceDeviceKey,
    recentImageIds,
  };

  await env.KV.put(kvKeys.rotation(deviceKey), JSON.stringify(updated));

  return async () => {
    const now = Math.floor(Date.now() / 1000);
    await env.DB.prepare(
      `INSERT INTO rotation_state (device_key, last_returned, last_bucket_id, recent_image_ids, updated_at)
       VALUES (?, ?, ?, ?, ?)
       ON CONFLICT(device_key) DO UPDATE SET
         last_returned = excluded.last_returned,
         last_bucket_id = excluded.last_bucket_id,
         recent_image_ids = excluded.recent_image_ids,
         updated_at = excluded.updated_at`
    )
      .bind(deviceKey, servedImage.id, servedImage.sourceDeviceKey, JSON.stringify(recentImageIds), now)
      .run();
  };
}
