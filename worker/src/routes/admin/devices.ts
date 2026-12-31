import type { Hono } from "hono";
import { resolveImageBoard, type Env } from "../../types";
import { normalizeMac } from "../../lib/mac";
import { invalidateDeviceCache } from "../../lib/auth-device";
import { invalidateFirmwareTargetCache, setFirmwareChannel } from "../../lib/firmware-target";
import { invalidateScheduleCache } from "../../lib/schedule";
import { getRotationSnapshot, invalidateRotationCache } from "../../lib/rotation";
import { getThumbnailCiphertextB64 } from "../../lib/image-store";
import { requireAdmin } from "../../lib/admin-middleware";
import { assertBucketReadAccess } from "../../lib/bucket-access";
import { MAX_BUCKETS_PER_DEVICE, deleteBucketKey, parseWrappedBucketKey, upsertBucketKey } from "../../lib/bucket-keys";
import { MAX_DEVICE_LABEL, isValidMac, isValidP256PublicKeyB64, validateLabel } from "../../lib/validate";
import { MAX_HISTORY_DAYS, getBatteryHistory } from "../../lib/battery-history";
import { evaluateDeviceHealth, type DeviceHealth } from "../../lib/device-health";

/** snake_case like the rest of this API's JSON. */
function toHealthJson(h: DeviceHealth) {
  return {
    offline: h.offline,
    low_battery: h.lowBattery,
    display_fault: h.displayFault,
    battery_critical: h.batteryCritical,
    offline_after: h.offlineAfter,
  };
}

type DeviceHealthColumns = {
  mac: string;
  alerts_muted: number;
  offline_alerted_at: number | null;
  low_battery_alerted_at: number | null;
  display_status: string | null;
  display_alerted_at: number | null;
};

// The device's self-generated HMAC key (hex), scanned off its own display via the
// registration QR — see lib/device-signature.ts. Loose length bound since the
// firmware picks the byte count, not this validator; just guards against empty/
// junk values getting stored as a secret.
const SECRET_PATTERN = /^[0-9a-f]{16,64}$/i;

/** What a device was last successfully sent, per its rotation state (see lib/rotation.ts's
 *  markServed) — not necessarily what's on the physical screen. markServed records the serve
 *  as soon as the response body starts streaming, so a device that dies mid-download
 *  or mid-refresh will still show as having "sent" the new image here, even though the e-ink
 *  panel — which holds its last completed refresh through power loss — is still showing the
 *  previous one. Falls back to a thumbnail-less entry if that image has since been deleted
 *  from its bucket(s). */
async function buildCurrentImage(env: Env, deviceKey: string, deviceBoard: string | null) {
  const snapshot = await getRotationSnapshot(env, deviceKey);
  if (!snapshot.lastReturned) return null;
  const image = snapshot.images.find((img) => img.id === snapshot.lastReturned);
  if (!image) return { id: null, filename: snapshot.lastReturned, source_bucket_id: null, thumbnail_ciphertext_b64: null };
  // This device's own board's thumbnail variant (a bucket isn't board-scoped
  // — see migrations/0019_image_board_variants.sql — so its current image
  // isn't necessarily rendered the same way for every device subscribed to
  // that bucket). Falls back to DEFAULT_BOARD_ID if this device hasn't
  // self-reported one yet.
  const board = resolveImageBoard(deviceBoard);
  return {
    id: image.id,
    filename: image.filename,
    // Which bucket's key decrypts this thumbnail — a device can subscribe to
    // several, so its current image isn't necessarily from its own bucket id.
    source_bucket_id: image.sourceDeviceKey,
    thumbnail_ciphertext_b64: await getThumbnailCiphertextB64(env, image.sourceDeviceKey, image.id, board),
  };
}

export function registerAdminDeviceRoutes(app: Hono<{ Bindings: Env }>) {
  app.post("/admin/devices", requireAdmin, async (c) => {
    const body = await c.req
      .json<{ mac?: string; label?: string; secret?: string; sharing_public_key?: string; auto_update?: boolean }>()
      .catch(() => ({}) as never);
    if (!body.mac) return c.json({ error: "mac is required" }, 400);
    if (body.auto_update !== undefined && typeof body.auto_update !== "boolean") {
      return c.json({ error: "auto_update must be a boolean" }, 400);
    }
    if (body.secret !== undefined && !SECRET_PATTERN.test(body.secret)) {
      return c.json({ error: "secret must be a hex string" }, 400);
    }
    const mac = normalizeMac(body.mac);
    if (!isValidMac(mac)) {
      return c.json({ error: "mac must normalize to exactly 12 hex characters" }, 400);
    }
    // sharing_public_key comes from the device (surfaced during provisioning/claim) or
    // the provisioning page's manual-entry form — validate the wire format so a typo
    // can't poison the column the whole bucket-key-wrap flow depends on.
    if (body.sharing_public_key !== undefined && !isValidP256PublicKeyB64(body.sharing_public_key)) {
      return c.json({ error: "sharing_public_key must be base64 of the device's raw 65-byte P-256 public point" }, 400);
    }
    // Label is optional; when present it must fit the column's display role.
    // Empty string is normalized to null so "no label" has one representation.
    let label: string | null = null;
    if (body.label !== undefined && body.label !== "") {
      label = validateLabel(body.label, MAX_DEVICE_LABEL);
      if (!label) return c.json({ error: `label must be at most ${MAX_DEVICE_LABEL} characters` }, 400);
    }
    const user = c.var.user;

    const existing = await c.env.DB.prepare("SELECT user_id, secret FROM devices WHERE mac = ?")
      .bind(mac)
      .first<{ user_id: string | null; secret: string | null }>();
    if (existing && existing.user_id !== user.id) {
      return c.json({ error: "Device already registered to another user" }, 409);
    }
    // Every board on this product shares the same vendor OUI, so a MAC address by
    // itself is guessable/enumerable, not a secret — without this check, anyone
    // with an account could mass-claim the whole address space before its real
    // owner ever provisions it. `secret` is this device's self-generated HMAC key,
    // only obtainable out-of-band (scanning its screen's QR code, or pairing with
    // it over Bluetooth — see ble_provisioning.h's INFO characteristic), so
    // requiring it here on first claim is a proof-of-possession check. Editing a
    // device already owned by this user (label, bucket assignment, etc.) never
    // needs it again.
    if (!existing && !body.secret) {
      return c.json(
        { error: "secret is required to register a new device — scan its QR code or pair with it over Bluetooth" },
        400
      );
    }

    const now = Math.floor(Date.now() / 1000);
    // COALESCE keeps any existing secret when the caller doesn't send one (e.g. an
    // admin editing just the label) rather than accidentally locking the device out.
    // last_nonce resets to 0 whenever a *new* secret is bound: a fresh secret means
    // the device's NVS was wiped (see ConfigManager::ensureDeviceSecret()), so its
    // nonce counter restarted at 0 too — carrying over the old high-water mark here
    // would reject every request from the "new" device as a replay forever.
    // sharing_public_key: the device's own P-256 public key, generated on first
    // boot and surfaced during provisioning/claim (see root CLAUDE.md's
    // encrypted-buckets plan) — same out-of-band delivery pattern as `secret`.
    // COALESCE'd the same way: never overwritten once set by a stray claim
    // retry that omits it.
    //
    // A claim that binds a DIFFERENT secret than the one on file means the
    // frame's NVS was wiped - and a wiped frame also generated a new P-256
    // keypair. The stored public key is now stale, and (since
    // recordDeviceSeen only fills a NULL key, it's pinned) would otherwise stay
    // stale forever, so every bucket wrap made for the old key could never be
    // opened again. Reset it (taking the claim's own key if it carried one,
    // else the frame's next check-in fills it) and drop the dead device wraps;
    // the owner's browser re-wraps them (client/admin.ts's
    // rewrapStaleDeviceKeys) once the new key is known. Same secret re-sent
    // (a label edit that re-posts it) changes nothing.
    const secretChanged = !!existing && !!body.secret && existing.secret !== body.secret;
    await c.env.DB.prepare(
      `INSERT INTO devices (mac, user_id, label, secret, last_nonce, created_at, sharing_public_key)
       VALUES (?, ?, ?, ?, 0, ?, ?)
       ON CONFLICT(mac) DO UPDATE SET
         label = excluded.label,
         secret = COALESCE(excluded.secret, devices.secret),
         last_nonce = CASE WHEN excluded.secret IS NOT NULL THEN 0 ELSE devices.last_nonce END,
         sharing_public_key = CASE WHEN ? THEN excluded.sharing_public_key
                                   ELSE COALESCE(devices.sharing_public_key, excluded.sharing_public_key) END`
    )
      .bind(mac, user.id, label, body.secret ?? null, now, body.sharing_public_key ?? null, secretChanged ? 1 : 0)
      .run();
    if (secretChanged) {
      await c.env.DB.prepare("DELETE FROM bucket_keys WHERE principal_type = 'device' AND principal_id = ?").bind(mac).run();
      await invalidateRotationCache(c.env, mac);
    }

    await invalidateDeviceCache(c.env, mac);

    // A newly claimed device is opted into 'stable' OTA by default (the
    // provisioning page's "Automatically install firmware updates" box);
    // auto_update: false opts out. Always written on a new claim — even the
    // opt-out — so a firmware_targets row left behind by a previous owner
    // can't carry over. For a device this user already owns, only touched
    // when auto_update is explicitly sent (e.g. a label-only edit leaves
    // whatever channel /admin's Firmware panel has set alone).
    const autoUpdate = body.auto_update ?? (existing ? undefined : true);
    if (autoUpdate !== undefined) {
      await setFirmwareChannel(c.env, mac, autoUpdate ? "stable" : null);
    }
    return c.json({ mac, label, firmware_channel: autoUpdate === undefined ? undefined : autoUpdate ? "stable" : null }, 201);
  });

  app.get("/admin/devices", requireAdmin, async (c) => {
    const rows = await c.env.DB.prepare(
      `SELECT mac, label, created_at, last_seen_at, last_seen_ip, last_battery_voltage, last_battery_at,
              running_firmware_version, board, sharing_public_key,
              alerts_muted, offline_alerted_at, low_battery_alerted_at,
              display_status, display_alerted_at, battery_state,
              tls_fallback, tls_fallback_since
       FROM devices WHERE user_id = ?`
    )
      .bind(c.var.user.id)
      .all<Record<string, unknown> & DeviceHealthColumns>();

    // One extra query, grouped in JS, rather than N+1 per device.
    const bucketRows =
      rows.results.length > 0
        ? await c.env.DB.prepare(
            `SELECT device_mac, bucket_id FROM device_buckets WHERE device_mac IN (${rows.results.map(() => "?").join(",")})`
          )
            .bind(...rows.results.map((row) => row.mac))
            .all<{ device_mac: string; bucket_id: string }>()
        : { results: [] as { device_mac: string; bucket_id: string }[] };
    const bucketIdsByMac = new Map<string, string[]>();
    for (const row of bucketRows.results) {
      const list = bucketIdsByMac.get(row.device_mac) ?? [];
      list.push(row.bucket_id);
      bucketIdsByMac.set(row.device_mac, list);
    }

    // The highest key version each assigned bucket is wrapped for on each
    // device, so the owner's browser can tell which frames hold a stale (or no)
    // wrap after a rotation / re-claim and re-wrap them - rewrapStaleDeviceKeys.
    const wrapRows =
      rows.results.length > 0
        ? await c.env.DB.prepare(
            `SELECT principal_id AS device_mac, bucket_id, MAX(key_version) AS key_version FROM bucket_keys
             WHERE principal_type = 'device' AND principal_id IN (${rows.results.map(() => "?").join(",")})
             GROUP BY principal_id, bucket_id`
          )
            .bind(...rows.results.map((row) => row.mac))
            .all<{ device_mac: string; bucket_id: string; key_version: number }>()
        : { results: [] as { device_mac: string; bucket_id: string; key_version: number }[] };
    const wrapVersionsByMac = new Map<string, Record<string, number>>();
    for (const row of wrapRows.results) {
      const map = wrapVersionsByMac.get(row.device_mac) ?? {};
      map[row.bucket_id] = row.key_version;
      wrapVersionsByMac.set(row.device_mac, map);
    }

    const now = Math.floor(Date.now() / 1000);
    const devices = await Promise.all(
      rows.results.map(async ({ offline_alerted_at, low_battery_alerted_at, display_alerted_at, alerts_muted, ...row }) => ({
        ...row,
        alerts_muted: !!alerts_muted,
        tls_fallback: !!row.tls_fallback,
        // Same evaluation the hourly alert check runs (lib/health-check.ts), so the
        // dashboard's "overdue"/"low" badges always agree with what gets alerted.
        health: toHealthJson(evaluateDeviceHealth(
          {
            mac: row.mac,
            label: (row.label as string | null) ?? null,
            lastSeenAt: (row.last_seen_at as number | null) ?? null,
            batteryVoltage: (row.last_battery_voltage as number | null) ?? null,
            offlineAlertedAt: offline_alerted_at,
            lowBatteryAlertedAt: low_battery_alerted_at,
            displayStatus: row.display_status,
            displayAlertedAt: display_alerted_at,
            batteryState: (row.battery_state as string | null) ?? null,
          },
          now
        )),
        bucket_ids: bucketIdsByMac.get(row.mac) ?? [],
        bucket_wrap_versions: wrapVersionsByMac.get(row.mac) ?? {},
        current_image: await buildCurrentImage(c.env, row.mac, (row.board as string | null) ?? null),
      }))
    );
    return c.json({ devices });
  });

  // Daily battery samples + image-refresh counts for the /admin battery modal
  // (KV-backed, 365-day retention — lib/battery-history.ts). ?days= defaults to 30.
  app.get("/admin/devices/:mac/battery-history", requireAdmin, async (c) => {
    const mac = normalizeMac(c.req.param("mac") ?? "");
    if (!isValidMac(mac)) return c.json({ error: "mac must normalize to exactly 12 hex characters" }, 400);
    const daysParam = c.req.query("days");
    const days = daysParam === undefined ? 30 : Number(daysParam);
    if (!Number.isInteger(days) || days < 1 || days > MAX_HISTORY_DAYS) {
      return c.json({ error: `days must be an integer from 1 to ${MAX_HISTORY_DAYS}` }, 400);
    }
    const row = await c.env.DB.prepare("SELECT user_id FROM devices WHERE mac = ?")
      .bind(mac)
      .first<{ user_id: string | null }>();
    if (!row) return c.json({ error: "Not found" }, 404);
    if (row.user_id !== c.var.user.id) return c.json({ error: "Forbidden" }, 403);

    return c.json({ mac, days: await getBatteryHistory(c.env, mac, days, Math.floor(Date.now() / 1000)) });
  });

  app.patch("/admin/devices/:mac", requireAdmin, async (c) => {
    const macParam = c.req.param("mac");
    if (!macParam) return c.json({ error: "mac is required" }, 400);
    const mac = normalizeMac(macParam);
    if (!isValidMac(mac)) return c.json({ error: "mac must normalize to exactly 12 hex characters" }, 400);
    const body = await c.req.json<{ label?: string; alerts_muted?: boolean }>().catch(() => ({}) as never);
    if (body.label !== undefined && body.label !== null && typeof body.label !== "string") {
      return c.json({ error: "label must be a string" }, 400);
    }
    if (body.alerts_muted !== undefined && typeof body.alerts_muted !== "boolean") {
      return c.json({ error: "alerts_muted must be a boolean" }, 400);
    }
    // Empty/null clears the label; a value must be within the display limit.
    if (body.label && body.label.length > MAX_DEVICE_LABEL) {
      return c.json({ error: `label must be at most ${MAX_DEVICE_LABEL} characters` }, 400);
    }

    const row = await c.env.DB.prepare("SELECT user_id FROM devices WHERE mac = ?")
      .bind(mac)
      .first<{ user_id: string | null }>();
    if (!row) return c.json({ error: "Not found" }, 404);
    if (row.user_id !== c.var.user.id) return c.json({ error: "Forbidden" }, 403);

    if (body.label !== undefined) {
      await c.env.DB.prepare("UPDATE devices SET label = ? WHERE mac = ?").bind(body.label, mac).run();
    }
    if (body.alerts_muted !== undefined) {
      await c.env.DB.prepare("UPDATE devices SET alerts_muted = ? WHERE mac = ?")
        .bind(body.alerts_muted ? 1 : 0, mac)
        .run();
    }

    return c.json({ mac, label: body.label, alerts_muted: body.alerts_muted });
  });

  // Replaces this device's full bucket subscription set. Every id must be
  // readable by the caller — owned, shared, or public (migrations/
  // 0018_public_buckets.sql) — see lib/bucket-access.ts's assertBucketReadAccess.
  // `keys`: the caller's own wrap of each bucket's raw key for this device's
  // sharing_public_key (see client/crypto.ts's wrapKeyFor) — the Worker never
  // computes these itself, it only stores what the browser hands it. For an
  // owned/shared bucket the browser already holds the raw key via its own
  // bucket_keys wrap; for a public bucket it doesn't own, it reads the raw
  // key straight from that bucket's public_key_raw instead (surfaced by
  // GET /admin/buckets) — same wrapKeyFor call either way, so this route
  // can't tell (and doesn't need to) which source a given key came from.
  // Required for every bucket_id in the new set; buckets dropped from the set
  // have their now-stale device key cleaned up (cosmetic, not a real
  // revocation — see root CLAUDE.md's Non-goals).
  app.patch("/admin/devices/:mac/buckets", requireAdmin, async (c) => {
    const macParam = c.req.param("mac");
    if (!macParam) return c.json({ error: "mac is required" }, 400);
    const mac = normalizeMac(macParam);
    if (!isValidMac(mac)) return c.json({ error: "mac must normalize to exactly 12 hex characters" }, 400);
    const body = await c.req
      .json<{ bucket_ids?: string[]; keys?: Record<string, unknown> }>()
      .catch(() => ({}) as never);
    if (!Array.isArray(body.bucket_ids)) return c.json({ error: "bucket_ids must be an array" }, 400);
    // The frame holds one unwrapped key per assigned bucket in RAM
    // (firmware MAX_BUCKET_KEYS) and silently ignores any beyond that, so
    // refuse the assignment instead of letting some buckets never show.
    if (new Set(body.bucket_ids).size > MAX_BUCKETS_PER_DEVICE) {
      return c.json({ error: `A frame can subscribe to at most ${MAX_BUCKETS_PER_DEVICE} buckets` }, 400);
    }

    const row = await c.env.DB.prepare("SELECT user_id FROM devices WHERE mac = ?")
      .bind(mac)
      .first<{ user_id: string | null }>();
    if (!row) return c.json({ error: "Not found" }, 404);
    if (row.user_id !== c.var.user.id) return c.json({ error: "Forbidden" }, 403);

    const bucketIds = [...new Set(body.bucket_ids)];
    const wrappedKeys = new Map<string, ReturnType<typeof parseWrappedBucketKey>>();
    const bucketKeyVersions = new Map<string, number>();
    for (const bucketId of bucketIds) {
      // Read-shaped: a caller may assign a public bucket they don't own to
      // their own device — this only reads that bucket's key (already public),
      // never writes anything to the bucket itself. See lib/bucket-access.ts.
      if (!(await assertBucketReadAccess(c.env, bucketId, c.var.user.id))) {
        return c.json({ error: `Forbidden: no access to bucket ${bucketId}` }, 403);
      }
      const key = parseWrappedBucketKey(body.keys?.[bucketId]);
      if (!key) return c.json({ error: `keys.${bucketId} (wrapped bucket key for this device) is required` }, 400);
      wrappedKeys.set(bucketId, key);
      // Assigning a bucket always wraps its CURRENT version's key for the
      // device — mid-rotation that's still the old version until finalize
      // bumps buckets.key_version, which is correct: a newly-assigned device
      // needs whatever version the bucket's images are actually encrypted
      // under right now.
      const bucket = await c.env.DB.prepare("SELECT key_version FROM buckets WHERE id = ?")
        .bind(bucketId)
        .first<{ key_version: number }>();
      bucketKeyVersions.set(bucketId, bucket?.key_version ?? 1);
    }

    const previousBucketIds = await c.env.DB.prepare("SELECT bucket_id FROM device_buckets WHERE device_mac = ?")
      .bind(mac)
      .all<{ bucket_id: string }>();

    await c.env.DB.batch([
      c.env.DB.prepare("DELETE FROM device_buckets WHERE device_mac = ?").bind(mac),
      ...bucketIds.map((bucketId) =>
        c.env.DB.prepare("INSERT INTO device_buckets (device_mac, bucket_id) VALUES (?, ?)").bind(mac, bucketId)
      ),
    ]);
    await Promise.all(
      bucketIds.map((bucketId) => upsertBucketKey(c.env, bucketId, "device", mac, wrappedKeys.get(bucketId)!, bucketKeyVersions.get(bucketId)!))
    );
    const droppedBucketIds = previousBucketIds.results.map((r) => r.bucket_id).filter((id) => !bucketIds.includes(id));
    await Promise.all(droppedBucketIds.map((bucketId) => deleteBucketKey(c.env, bucketId, "device", mac)));

    await invalidateRotationCache(c.env, mac);
    return c.json({ mac, bucket_ids: bucketIds });
  });

  app.delete("/admin/devices/:mac", requireAdmin, async (c) => {
    const macParam = c.req.param("mac");
    if (!macParam) return c.json({ error: "mac is required" }, 400);
    const mac = normalizeMac(macParam);
    if (!isValidMac(mac)) return c.json({ error: "mac must normalize to exactly 12 hex characters" }, 400);
    const row = await c.env.DB.prepare("SELECT user_id FROM devices WHERE mac = ?")
      .bind(mac)
      .first<{ user_id: string | null }>();

    if (!row) return c.json({ error: "Not found" }, 404);
    if (row.user_id !== c.var.user.id) return c.json({ error: "Forbidden" }, 403);

    await c.env.DB.batch([
      c.env.DB.prepare("DELETE FROM crash_reports WHERE device_mac = ?").bind(mac),
      c.env.DB.prepare("DELETE FROM device_buckets WHERE device_mac = ?").bind(mac),
      c.env.DB.prepare("DELETE FROM bucket_keys WHERE principal_type = 'device' AND principal_id = ?").bind(mac),
      c.env.DB.prepare("DELETE FROM firmware_targets WHERE target = ?").bind(mac),
      c.env.DB.prepare("DELETE FROM schedule_overrides WHERE target = ?").bind(mac),
      c.env.DB.prepare("DELETE FROM rotation_state WHERE device_key = ?").bind(mac),
      c.env.DB.prepare("DELETE FROM devices WHERE mac = ?").bind(mac),
    ]);
    await Promise.all([
      invalidateDeviceCache(c.env, mac),
      invalidateFirmwareTargetCache(c.env, mac),
      invalidateScheduleCache(c.env, mac),
      invalidateRotationCache(c.env, mac),
    ]);
    return c.json({ deleted: mac });
  });
}
