import { hmacHex } from "./device-signature";

/**
 * Response authentication for a REGISTERED device (the mirror of
 * device-signature.ts, which authenticates requests).
 *
 * Why: the frame talks HTTPS without validating the server's certificate (an
 * accepted tradeoff - see root CLAUDE.md), so a network attacker could rewrite
 * what the Worker says: flip the registered flag, feed a different
 * `/device_config` (clock, schedule, firmware offer, bucket wraps), or strip
 * `X-Bucket-Id` from an image response so a plaintext-looking body of the right
 * size reaches the display without ever meeting a GCM tag. Both sides already
 * share the device's secret, so the Worker HMACs what it sends with it and the
 * frame refuses anything that doesn't verify.
 *
 * Bound to the request's own nonce (strictly increasing per device,
 * device-signature.ts), so a captured response can't be replayed against a
 * later request. Domain-separated by a version prefix and a per-endpoint tag so
 * a signature for one kind of response can't stand in for another.
 *
 * Not covered: a response to an UNREGISTERED device (the Worker holds no secret
 * for it yet; those are the registration QR and plaintext by design), and 304s.
 * The key is the device secret, which an unregistered frame sends over that same
 * TLS - unvalidated before firmware 0.5.8, so someone intercepting an older
 * frame at provisioning time could still forge. 0.5.8+ validates the server's
 * certificate, which closes that.
 */
export const RESPONSE_SIGNATURE_HEADER = "X-Response-Signature";
const PREFIX = "eink-resp-v1";

/** /device_config: the exact body bytes, so nothing in the JSON can change. */
export function signConfigResponse(secretHex: string, requestNonce: string, body: string): Promise<string> {
  return hmacHex(secretHex, `${PREFIX}|cfg|${requestNonce}|${body}`);
}

export interface ImageResponseFields {
  deviceId: string;
  bucketId: string; // "" when the response names none (no-bucket QR screen)
  keyVersion: string; // "" likewise
  encoding: string; // X-Packed-Encoding, "" when absent
  imageHash: string;
  contentLength: number;
  /** 'enc' = GCM ciphertext (the tag authenticates the body); 'plain' = a
   *  plaintext screen, whose bytes bodySha256 pins. Part of the signed text, so
   *  a man in the middle can't turn one into the other by dropping a header. */
  kind: "enc" | "plain";
  bodySha256: string; // "" for 'enc'
}

/** The exact string both ends sign/verify - field order is the contract with
 *  firmware/lib/common/device_app.h's verifyImageResponse(). */
export function imageResponseMessage(requestNonce: string, f: ImageResponseFields): string {
  return [
    PREFIX,
    "img",
    requestNonce,
    f.deviceId,
    f.bucketId,
    f.keyVersion,
    f.encoding,
    f.imageHash,
    String(f.contentLength),
    f.kind,
    f.bodySha256,
  ].join("|");
}

export function signImageResponse(secretHex: string, requestNonce: string, f: ImageResponseFields): Promise<string> {
  return hmacHex(secretHex, imageResponseMessage(requestNonce, f));
}

export async function sha256Hex(bytes: Uint8Array): Promise<string> {
  const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", bytes as BufferSource));
  return [...digest].map((b) => b.toString(16).padStart(2, "0")).join("");
}
