import type { Hono } from "hono";
import { DEFAULT_DEVICE_KEY, resolveImageBoard, type Env } from "../types";
import { normalizeMac } from "../lib/mac";
import { resolveDeviceKey } from "../lib/auth-device";
import { verifyDeviceSignature } from "../lib/device-signature";
import { rotationDate, getRotationSnapshot, peekPendingImage } from "../lib/rotation";
import { getImageVariant } from "../lib/image-store";
import { renderRegistrationBuffer } from "../lib/qr-registration";
import { registrationUrl } from "../lib/registration-url";
import { checkRateLimit, rateLimitedResponse, RATE_LIMITS } from "../lib/rate-limit";
import { isValidMac } from "../lib/validate";

/**
 * GET /hash — contract-critical (firmware/src/main.cpp checkImageChanged()).
 * MUST be plain text, exactly 16 chars on success, and MUST NOT advance rotation —
 * only /image_packed's markServed() does that. Any non-200 makes firmware fail-open
 * (treats it as "changed"), so a 404 here is safe when there's nothing to serve.
 */
export function registerHashRoute(app: Hono<{ Bindings: Env }>) {
  app.get("/hash", async (c) => {
    const macHeader = c.req.header("X-Device-MAC");
    // A device identifies itself via X-Device-MAC on every request; with no
    // header there is nothing to authenticate and nothing to serve. Bucket
    // content must never be reachable without it — see migrations/0009_bucket_ownership.sql.
    if (!macHeader) return c.text("X-Device-MAC header required", 400);

    const mac = normalizeMac(macHeader);
    // Same validity gate as /image_packed — see that route's comment.
    if (!isValidMac(mac)) return c.text("X-Device-MAC header is not a valid MAC address", 400);
    if (!(await checkRateLimit(c.env, "device", mac, RATE_LIMITS.device.limit, RATE_LIMITS.device.windowSeconds))) {
      return rateLimitedResponse(RATE_LIMITS.device.windowSeconds);
    }
    const lookup = await resolveDeviceKey(c.env, mac);
    const deviceKey = lookup.deviceKey;

    const reportedBoard = c.req.header("X-Device-Board");
    const board = resolveImageBoard(reportedBoard);

    if (deviceKey !== DEFAULT_DEVICE_KEY) {
      const valid = await verifyDeviceSignature(
        c.env,
        mac,
        lookup.secret!,
        "/hash",
        c.req.header("X-Device-Nonce"),
        c.req.header("X-Device-Signature")
      );
      if (!valid) return c.text("Invalid or missing device signature", 401);
    }

    // A real but unregistered MAC gets a "scan to register" QR instead of any
    // bucket's rotation — see plan §QR registration.
    if (deviceKey === DEFAULT_DEVICE_KEY) {
      const { hash } = await renderRegistrationBuffer(
        mac,
        registrationUrl(c.req.url, mac, c.req.header("X-Device-Secret")),
        board
      );
      return c.text(hash, 200, { "Content-Type": "text/plain" });
    }

    const snapshot = await getRotationSnapshot(c.env, deviceKey);
    const pending = peekPendingImage(deviceKey, snapshot, await rotationDate(c.env, deviceKey, snapshot));
    if (!pending) return c.text("No image", 404);

    const variant = await getImageVariant(c.env, pending.id, board);
    if (!variant) return c.text("No image", 404);

    return c.text(variant.packedHash, 200, { "Content-Type": "text/plain" });
  });
}
