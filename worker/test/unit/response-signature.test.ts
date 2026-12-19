import { describe, expect, it } from "vitest";
import {
  imageResponseMessage,
  sha256Hex,
  signConfigResponse,
  signImageResponse,
  type ImageResponseFields,
} from "../../src/lib/response-signature";

/**
 * Firmware before 0.5.8 validates no TLS certificate, so for those frames these
 * signatures are what make a response trustworthy. The tests pin the exact signed text because the firmware
 * (device_app.h's verifyConfigResponse/verifyImageResponse) rebuilds the same
 * string by hand - drift on either side means every frame rejects every response.
 */
const SECRET = "ab".repeat(32);
const NONCE = "42";

const img: ImageResponseFields = {
  deviceId: "dev1",
  bucketId: "bkt1",
  keyVersion: "3",
  encoding: "deflate-raw",
  imageHash: "0123456789abcdef",
  contentLength: 1234,
  kind: "enc",
  bodySha256: "",
};

describe("response signatures", () => {
  it("pins the exact text the firmware reconstructs", () => {
    expect(imageResponseMessage(NONCE, img)).toBe("eink-resp-v1|img|42|dev1|bkt1|3|deflate-raw|0123456789abcdef|1234|enc|");
    // Empty fields stay as empty slots, so the layout never shifts.
    expect(imageResponseMessage(NONCE, { ...img, bucketId: "", keyVersion: "", encoding: "", kind: "plain", bodySha256: "ff" })).toBe(
      "eink-resp-v1|img|42|dev1||||0123456789abcdef|1234|plain|ff",
    );
  });

  it("is deterministic and bound to the secret", async () => {
    expect(await signConfigResponse(SECRET, NONCE, "{}")).toBe(await signConfigResponse(SECRET, NONCE, "{}"));
    expect(await signConfigResponse("cd".repeat(32), NONCE, "{}")).not.toBe(await signConfigResponse(SECRET, NONCE, "{}"));
  });

  it("changes when the config body, or the request nonce, changes (no replay across requests)", async () => {
    const base = await signConfigResponse(SECRET, NONCE, '{"a":1}');
    expect(await signConfigResponse(SECRET, NONCE, '{"a":2}')).not.toBe(base);
    expect(await signConfigResponse(SECRET, "43", '{"a":1}')).not.toBe(base);
  });

  it("changes when any image field changes - so stripping X-Bucket-Id or flipping enc->plain fails", async () => {
    const base = await signImageResponse(SECRET, NONCE, img);
    for (const tweak of [
      { bucketId: "" },
      { keyVersion: "2" },
      { encoding: "" },
      { imageHash: "fedcba9876543210" },
      { contentLength: 1235 },
      { kind: "plain" as const },
      { bodySha256: "aa" },
      { deviceId: "dev2" },
    ]) {
      expect(await signImageResponse(SECRET, NONCE, { ...img, ...tweak })).not.toBe(base);
    }
    expect(await signImageResponse(SECRET, "43", img)).not.toBe(base);
  });

  it("does not confuse a config signature with an image signature", async () => {
    expect(await signConfigResponse(SECRET, NONCE, imageResponseMessage(NONCE, img))).not.toBe(
      await signImageResponse(SECRET, NONCE, img),
    );
  });

  it("sha256Hex matches the known digest of 'abc'", async () => {
    expect(await sha256Hex(new TextEncoder().encode("abc"))).toBe(
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
    );
  });
});
