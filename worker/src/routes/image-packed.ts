import type { Hono } from "hono";
import { DEFAULT_DEVICE_KEY, resolveImageBoard, type Env } from "../types";
import { normalizeMac } from "../lib/mac";
import { resolveDeviceKey } from "../lib/auth-device";
import { RESPONSE_SIGNATURE_HEADER, sha256Hex, signImageResponse } from "../lib/response-signature";
import { verifyDeviceSignature } from "../lib/device-signature";
import { rotationDate, getRotationSnapshot, markServed, peekPendingImage } from "../lib/rotation";
import { getImageVariant, getPackedImage } from "../lib/image-store";
import { renderNoBucketBuffer, renderRegistrationBuffer } from "../lib/qr-registration";
import { assignBucketUrl, registrationUrl } from "../lib/registration-url";
import { recordRefresh } from "../lib/battery-history";
import { checkRateLimit, rateLimitedResponse, RATE_LIMITS } from "../lib/rate-limit";
import { isValidMac } from "../lib/validate";

/**
 * GET /image_packed — contract-critical (firmware/src/main.cpp fetchAndDisplayImage()).
 * Content-Length must exactly match the body; X-Image-Hash must be the same 16-char
 * hash /hash would have returned for this same pending image. Rotation only advances
 * after we've successfully read the object from R2 — never on a failed/missing fetch.
 *
 * Optional ?known_hash=<16-char hash> lets current firmware fold the old separate
 * /hash pre-check into this same request/TLS-handshake: if it matches the pending
 * image's hash, respond 304 with no body and don't touch rotation (same "unchanged"
 * contract /hash has). Omitting it (older firmware) behaves exactly as before -
 * always 200 with the full image - so this is purely additive, /hash stays untouched.
 */
export function registerImagePackedRoute(app: Hono<{ Bindings: Env }>) {
  app.get("/image_packed", async (c) => {
    const macHeader = c.req.header("X-Device-MAC");
    // A device identifies itself via X-Device-MAC on every request; with no
    // header there is nothing to authenticate and nothing to serve. Bucket
    // content must never be reachable without it — see migrations/0009_bucket_ownership.sql.
    if (!macHeader) return c.text("X-Device-MAC header required", 400);

    const mac = normalizeMac(macHeader);
    // Real firmware always sends its 6-byte MAC (12 hex chars after
    // normalizeMac) — anything else can't come from a device, so reject it
    // before it can be rendered into the registration QR path below.
    if (!isValidMac(mac)) return c.text("X-Device-MAC header is not a valid MAC address", 400);
    if (!(await checkRateLimit(c.env, "device", mac, RATE_LIMITS.device.limit, RATE_LIMITS.device.windowSeconds))) {
      return rateLimitedResponse(RATE_LIMITS.device.windowSeconds);
    }
    const lookup = await resolveDeviceKey(c.env, mac);
    const deviceKey = lookup.deviceKey;

    // Read straight off this request rather than any devices.board read-back
    // — same bootstrap-safe pattern device-config.ts uses (an unregistered
    // device has no devices row yet for that column to live in at all).
    const reportedBoard = c.req.header("X-Device-Board");
    const board = resolveImageBoard(reportedBoard);

    // A registered device's mac isn't enough on its own — see lib/device-signature.ts.
    // Without this, anyone who knows/guesses a registered mac could impersonate that
    // device just by sending X-Device-MAC.
    if (deviceKey !== DEFAULT_DEVICE_KEY) {
      const valid = await verifyDeviceSignature(
        c.env,
        mac,
        lookup.secret!,
        "/image_packed",
        c.req.header("X-Device-Nonce"),
        c.req.header("X-Device-Signature")
      );
      if (!valid) return c.text("Invalid or missing device signature", 401);
    }

    // A real but unregistered MAC gets a "scan to register" QR instead of any
    // bucket's rotation — see plan §QR registration. Never touches rotation
    // state, since it isn't part of any device's image rotation.
    if (deviceKey === DEFAULT_DEVICE_KEY) {
      const { packed, hash } = await renderRegistrationBuffer(
        mac,
        registrationUrl(c.req.url, mac, c.req.header("X-Device-Secret")),
        board
      );
      return new Response(packed, {
        status: 200,
        headers: {
          "Content-Type": "application/octet-stream",
          "Content-Length": String(packed.byteLength),
          "Content-Disposition": "attachment; filename=image.bin",
          "X-Image-Hash": hash,
          "X-Image-Name": "register-device",
          "X-Device-ID": deviceKey,
        },
      });
    }

    const snapshot = await getRotationSnapshot(c.env, deviceKey);
    const pending = peekPendingImage(deviceKey, snapshot, await rotationDate(c.env, deviceKey, snapshot));

    // A bucket is never board-scoped (any mix of EE02/EE04 devices can
    // subscribe to the same one — see migrations/0019_image_board_variants.sql),
    // but a given image may still lack a variant for this device's board if
    // it predates that migration and was never re-uploaded. This is a
    // last-resort check: if it ever happens, serving nothing would be safer
    // than the firmware's content-length check failing (or worse, rendering
    // garbage), so it's treated the same as "no pending image" below.
    const variant = pending ? await getImageVariant(c.env, pending.id, board) : null;

    // Registered but nothing to show — no bucket assigned, every assigned
    // bucket has zero images, removed from every bucket it had, or (see
    // variant lookup above) its one pending image has no rendition for this
    // device's board. Same "never leave the screen on a bare error"
    // reasoning as the unregistered-device QR branch above, just one step
    // later in the device's lifecycle. Unencrypted, like that branch: there
    // may be no bucket (and so no key) to encrypt under here at all.
    if (!pending || !variant) {
      const { packed, hash } = await renderNoBucketBuffer(mac, assignBucketUrl(c.req.url, mac), board);
      const bodySha256 = await sha256Hex(packed);
      return new Response(packed, {
        status: 200,
        headers: {
          "Content-Type": "application/octet-stream",
          "Content-Length": String(packed.byteLength),
          "Content-Disposition": "attachment; filename=image.bin",
          "X-Image-Hash": hash,
          "X-Image-Name": "no-images-available",
          "X-Device-ID": deviceKey,
          // Plaintext body: the signature pins its SHA-256 (the frame hashes
          // what it downloaded and compares) since there's no GCM tag to
          // authenticate it - see lib/response-signature.ts.
          "X-Body-Kind": "plain",
          "X-Body-Sha256": bodySha256,
          [RESPONSE_SIGNATURE_HEADER]: await signImageResponse(lookup.secret!, c.req.header("X-Device-Nonce") ?? "", {
            deviceId: deviceKey,
            bucketId: "",
            keyVersion: "",
            encoding: "",
            imageHash: hash,
            contentLength: packed.byteLength,
            kind: "plain",
            bodySha256,
          }),
        },
      });
    }

    const knownHash = c.req.query("known_hash");
    if (knownHash && knownHash === variant.packedHash) {
      return new Response(null, { status: 304, headers: { "X-Image-Hash": variant.packedHash } });
    }

    const bytes = await getPackedImage(c.env, pending.sourceDeviceKey, pending.id, board);
    if (!bytes) return c.text("Failed to process image", 500);

    const writeback = await markServed(c.env, deviceKey, snapshot, pending);
    c.executionCtx.waitUntil(writeback());
    // Counts toward the device's "refreshes" history (battery modal in /admin).
    c.executionCtx.waitUntil(recordRefresh(c.env, deviceKey, Math.floor(Date.now() / 1000)));

    return new Response(bytes, {
      status: 200,
      headers: {
        "Content-Type": "application/octet-stream",
        "Content-Length": String(bytes.byteLength),
        "Content-Disposition": "attachment; filename=image.bin",
        "X-Image-Hash": variant.packedHash,
        "X-Image-Name": pending.filename,
        "X-Device-ID": deviceKey,
        // Which of this device's (possibly several) subscribed buckets the
        // ciphertext body is encrypted under — device_app.h looks this up in
        // the bucket_keys it already unwrapped from /device_config to pick
        // the right AES-256-GCM key before decrypting.
        "X-Bucket-Id": pending.sourceDeviceKey,
        // Which of that bucket's key versions this specific image is encrypted
        // under (see migrations/0016_bucket_key_rotation.sql) — mid-rotation a
        // device can hold both an old and a new wrapped key for the same
        // bucket_id, so it needs this to pick the right one.
        "X-Bucket-Key-Version": String(pending.keyVersion),
        // 'identity' or 'deflate-raw' - see migrations/0017_packed_encoding.sql. Tells
        // device_app.h's fetchAndDisplayImage() whether to stream ciphertext straight
        // into the display buffer (identity) or decrypt+inflate it chunk-by-chunk.
        "X-Packed-Encoding": variant.packedEncoding,
        // Signed headers (lib/response-signature.ts): tells the frame this is
        // ciphertext and stops anyone stripping X-Bucket-Id & co. to get a
        // body past it as plaintext.
        "X-Body-Kind": "enc",
        [RESPONSE_SIGNATURE_HEADER]: await signImageResponse(lookup.secret!, c.req.header("X-Device-Nonce") ?? "", {
          deviceId: deviceKey,
          bucketId: pending.sourceDeviceKey,
          keyVersion: String(pending.keyVersion),
          encoding: variant.packedEncoding,
          imageHash: variant.packedHash,
          contentLength: bytes.byteLength,
          kind: "enc",
          bodySha256: "",
        }),
      },
    });
  });
}
