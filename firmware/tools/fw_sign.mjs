// OTA release signing. The frame refuses any firmware whose (board, version,
// SHA-256) isn't signed by the key compiled into it (lib/common/ota_signing_key.h),
// so a network attacker - or a compromised server - can't push their own binary
// (the frame validates no TLS certificate, so the transport can't vouch for it).
//
//   node tools/fw_sign.mjs keygen <private-key.pem>   create a P-256 key; writes the
//                                                      public half to lib/common/ota_signing_key.h
//   node tools/fw_sign.mjs sign <private-key.pem> <board> <version> <firmware.bin>
//                                                      print the base64 signature (64-byte r||s)
//   node tools/fw_sign.mjs verify <board> <version> <firmware.bin> <signature-b64> [public-key-hex]
//
// Signed text: "eink-fw-v1|<board>|<version>|<sha256 hex of the binary>" -
// binding the board and version stops one release's signature being replayed as
// another (a downgrade), and the frame also insists the version is newer.
//
// CUSTOM FIRMWARE: flash your own build over USB with your OWN key - run `keygen`
// (it rewrites ota_signing_key.h) or pass -DOTA_SIGNING_PUBLIC_KEY_HEX=<hex> at
// build time, point the frame at your own Worker, and sign your releases with
// your own private key. Such a frame will (correctly) reject official releases.
import { createHash, createPrivateKey, createPublicKey, generateKeyPairSync, sign, verify } from "node:crypto";
import { chmodSync, existsSync, readFileSync, writeFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const HEADER = join(here, "../lib/common/ota_signing_key.h");

const signedText = (board, version, sha256Hex) => `eink-fw-v1|${board}|${version}|${sha256Hex}`;
const sha256Hex = (path) => createHash("sha256").update(readFileSync(path)).digest("hex");
const rawPublicHex = (publicKey) => {
  // JWK x/y -> 0x04 || X || Y, the 65-byte uncompressed point the firmware reads.
  const jwk = publicKey.export({ format: "jwk" });
  return "04" + Buffer.from(jwk.x, "base64url").toString("hex") + Buffer.from(jwk.y, "base64url").toString("hex");
};

const [cmd, ...args] = process.argv.slice(2);

if (cmd === "keygen") {
  const [out] = args;
  if (!out) throw new Error("usage: keygen <private-key.pem>");
  if (existsSync(out)) throw new Error(`${out} already exists - refusing to overwrite a signing key`);
  const { privateKey, publicKey } = generateKeyPairSync("ec", { namedCurve: "P-256" });
  writeFileSync(out, privateKey.export({ type: "pkcs8", format: "pem" }), { mode: 0o600 });
  chmodSync(out, 0o600);
  const hex = rawPublicHex(publicKey);
  writeFileSync(
    HEADER,
    `#pragma once
// OTA signing PUBLIC key (P-256, uncompressed point, hex). Written by
// tools/fw_sign.mjs keygen. The matching private key signs every release in CI
// (secret OTA_SIGNING_KEY) and is never committed. A custom build may instead
// pass -DOTA_SIGNING_PUBLIC_KEY_HEX=\\"...\\" - see the header of tools/fw_sign.mjs.
#ifndef OTA_SIGNING_PUBLIC_KEY_HEX
#define OTA_SIGNING_PUBLIC_KEY_HEX "${hex}"
#endif
`
  );
  console.log(`private key written to ${out} (mode 600) - keep it secret and out of the repo`);
  console.log(`public key written to lib/common/ota_signing_key.h`);
} else if (cmd === "sign") {
  const [keyPath, board, version, bin] = args;
  if (!bin) throw new Error("usage: sign <private-key.pem> <board> <version> <firmware.bin>");
  const key = createPrivateKey(readFileSync(keyPath));
  const sig = sign("sha256", Buffer.from(signedText(board, version, sha256Hex(bin))), { key, dsaEncoding: "ieee-p1363" });
  process.stdout.write(sig.toString("base64"));
} else if (cmd === "verify") {
  const [board, version, bin, sigB64, pubHex] = args;
  if (!sigB64) throw new Error("usage: verify <board> <version> <firmware.bin> <signature-b64> [public-key-hex]");
  const hex = pubHex ?? /OTA_SIGNING_PUBLIC_KEY_HEX "([0-9a-f]+)"/.exec(readFileSync(HEADER, "utf8"))[1];
  const raw = Buffer.from(hex, "hex");
  const publicKey = createPublicKey({
    key: { kty: "EC", crv: "P-256", x: raw.subarray(1, 33).toString("base64url"), y: raw.subarray(33, 65).toString("base64url") },
    format: "jwk",
  });
  const ok = verify("sha256", Buffer.from(signedText(board, version, sha256Hex(bin))), { key: publicKey, dsaEncoding: "ieee-p1363" }, Buffer.from(sigB64, "base64"));
  console.log(ok ? "OK" : "BAD SIGNATURE");
  process.exit(ok ? 0 : 1);
} else {
  console.error("usage: fw_sign.mjs keygen|sign|verify ...");
  process.exit(2);
}
