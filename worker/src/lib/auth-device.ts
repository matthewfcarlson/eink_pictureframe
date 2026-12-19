import type { DeviceLookup, Env } from "../types";
import { DEFAULT_DEVICE_KEY } from "../types";
import { kvKeys } from "./kv-keys";

const DEVICE_CACHE_TTL_SECONDS = 60 * 60 * 24; // 24h; correctness-critical changes invalidate explicitly

/**
 * Resolve a normalized MAC to the device_key its requests should be served under.
 * Unregistered MACs resolve to the 'default' sentinel rather than being rejected
 * outright — routes/image-packed.ts and routes/hash.ts turn that into a "scan to
 * register" QR image, not any bucket's content (there is no shared bucket to fall
 * back to — see migrations/0009_bucket_ownership.sql).
 *
 * A row with no secret is treated the same as no row at all: deviceKey stays
 * 'default'. That's what forces devices claimed before the secret column existed
 * (or any row an admin created without one) back through the QR registration flow
 * — see plan §device auth. Once deviceKey resolves to an actual mac, callers MUST
 * still verify a signature (lib/device-signature.ts) before trusting it; this
 * function alone does not authenticate the request.
 */
export async function resolveDeviceKey(env: Env, mac: string): Promise<DeviceLookup> {
  const cacheKey = kvKeys.device(mac);
  const cached = await env.KV.get<DeviceLookup>(cacheKey, "json");
  if (cached) return cached;

  const row = await env.DB.prepare("SELECT mac, user_id, secret FROM devices WHERE mac = ?")
    .bind(mac)
    .first<{ mac: string; user_id: string | null; secret: string | null }>();

  const lookup: DeviceLookup =
    row && row.secret
      ? { deviceKey: row.mac, userId: row.user_id, secret: row.secret }
      : { deviceKey: DEFAULT_DEVICE_KEY, userId: null, secret: null };

  await env.KV.put(cacheKey, JSON.stringify(lookup), { expirationTtl: DEVICE_CACHE_TTL_SECONDS });
  return lookup;
}

/** Call after any admin mutation to a device row so the next request re-resolves from D1. */
export async function invalidateDeviceCache(env: Env, mac: string): Promise<void> {
  await env.KV.delete(kvKeys.device(mac));
}

export async function recordDeviceSeen(
  env: Env,
  mac: string,
  ip: string | null,
  batteryVoltage: number | null,
  firmwareVersion: string | null,
  board: string | null,
  sharingPublicKey: string | null,
  displayStatus: string | null = null,
  batteryState: string | null = null,
  tlsFallback = false
): Promise<void> {
  if (mac === DEFAULT_DEVICE_KEY) return; // matches Python: record_device_request no-ops for 'default'
  const now = Math.floor(Date.now() / 1000);
  // COALESCE keeps the previous value when this particular request didn't carry
  // one (older firmware without X-Firmware-Version/X-Device-Board, or a failed
  // battery read). `board` stays self-reported (not admin-set) for consistency
  // with the other fields here.
  //
  // sharing_public_key is the exception: it is PINNED once set, so it is only
  // ever filled from this header while still NULL (trust-on-first-report right
  // after a claim) and never overwritten by it. It used to be
  // COALESCE(header, stored), i.e. last-writer-wins on every request - the HMAC
  // doesn't cover headers, so anyone who could modify a signed request (or hold
  // the device secret, e.g. a previous owner) could swap in their own key and
  // receive the owner's next bucket-key wrap. A genuinely new key (the frame's
  // NVS was wiped) arrives through a re-claim, which binds a new secret and
  // resets this column - see routes/admin/devices.ts. Gap: the first report
  // is still unauthenticated; real pinning would need the key to travel in the
  // claim itself (BLE INFO / QR), which neither does yet.
  await env.DB.prepare(
    `UPDATE devices SET
       last_seen_at = ?1,
       last_seen_ip = ?2,
       last_battery_voltage = COALESCE(?3, last_battery_voltage),
       last_battery_at = COALESCE(?4, last_battery_at),
       running_firmware_version = COALESCE(?5, running_firmware_version),
       board = COALESCE(?6, board),
       sharing_public_key = COALESCE(sharing_public_key, ?7),
       display_status = COALESCE(?8, display_status),
       battery_state = ?9,
       battery_critical_alerted_at = CASE WHEN ?9 IS 'critical' THEN battery_critical_alerted_at ELSE NULL END,
       tls_fallback = ?11,
       tls_fallback_since = CASE WHEN ?11 = 1 THEN COALESCE(tls_fallback_since, ?1) ELSE NULL END
     WHERE mac = ?10`
  )
    .bind(
      now,
      ip,
      batteryVoltage,
      batteryVoltage !== null ? now : null,
      firmwareVersion,
      board,
      sharingPublicKey,
      // Validated by the caller against DISPLAY_STATUSES; NULL (header absent,
      // older firmware, nothing recorded yet) keeps the stored value - silence
      // never counts as a display recovery.
      displayStatus,
      // Validated against BATTERY_STATES. Unlike display_status, every check-in
      // overwrites it: `critical` must not outlive the episode (it suppresses
      // offline alerts), so any check-in that doesn't say `critical` - `ok`,
      // or no header at all from older firmware - ends it, and the next
      // episode alerts again. A frame holding for a critical battery doesn't
      // check in, so the state survives exactly as long as the silence.
      batteryState,
      mac,
      // X-TLS-Fallback: 1 (firmware tls_fallback.h). Overwritten by every
      // check-in like battery_state, so a frame that verifies again clears it.
      // Unsigned: a forger can at worst raise a spurious badge/email.
      tlsFallback ? 1 : 0
    )
    .run();
}
