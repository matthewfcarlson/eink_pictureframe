#!/usr/bin/env node
// Builds the root-CA bundle the firmware validates the server's TLS
// certificate against (WiFiClientSecure::setCACertBundle, Arduino core 2.0.17),
// and checks a server's chain against it the way the ESP32 will.
//
//   node tools/gen_ca_bundle.mjs build        # certs/*.pem -> certs/ca_bundle.bin
//   node tools/gen_ca_bundle.mjs check [host] # fetch host's chain (openssl), verify
//   node tools/gen_ca_bundle.mjs check --chain chain.pem
//
// Inputs (all in firmware/certs/):
//   cacert.pem  Mozilla's roots as published by curl (https://curl.se/ca/cacert.pem).
//               Refresh it, rebuild, run `check`, and ship in a release now and then:
//               a frame only ever trusts the roots of the firmware it runs.
//   extra/*.pem Roots Mozilla has dropped that a served chain still ends at.
//               The ESP32's check (esp_crt_bundle.c, esp_crt_verify_callback) only
//               looks up the *issuer of the last certificate the server sends* - it
//               can't stop early at a trusted root mid-chain. Cloudflare serves
//               leaf -> WE1 -> GTS Root R4 cross-signed by GlobalSign Root CA (R1),
//               and R1 left Mozilla's list (root age, not compromise), so without it
//               every handshake to our own server fails.
//
// Bundle format (esp_crt_bundle.c): u16 count, then per root, sorted by subject
// DER: u16 name_len, u16 key_len, subject Name DER (incl. its SEQUENCE header,
// compared with memcmp against mbedtls's issuer_raw), SubjectPublicKeyInfo DER.

import { X509Certificate, createPublicKey } from "node:crypto";
import { readFileSync, writeFileSync, readdirSync, existsSync } from "node:fs";
import { execFileSync } from "node:child_process";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const certsDir = join(dirname(fileURLToPath(import.meta.url)), "..", "certs");
const bundlePath = join(certsDir, "ca_bundle.bin");

// ---- minimal DER walking -------------------------------------------------
function tlv(buf, off) {
  const tag = buf[off];
  let len = buf[off + 1];
  let hdr = 2;
  if (len & 0x80) {
    const n = len & 0x7f;
    len = 0;
    for (let i = 0; i < n; i++) len = len * 256 + buf[off + 2 + i];
    hdr = 2 + n;
  }
  return { tag, start: off, body: off + hdr, end: off + hdr + len };
}
function children(buf, node) {
  const out = [];
  for (let off = node.body; off < node.end; ) {
    const c = tlv(buf, off);
    out.push(c);
    off = c.end;
  }
  return out;
}
/** Raw issuer / subject Name DER (full TLV) of a DER certificate. */
function names(der) {
  const cert = tlv(der, 0);
  const tbs = children(der, cert)[0];
  let f = children(der, tbs);
  if (f[0].tag === 0xa0) f = f.slice(1); // explicit [0] version
  // serial, signature alg, issuer, validity, subject, spki
  const raw = (n) => der.subarray(n.start, n.end);
  return { issuer: raw(f[2]), subject: raw(f[4]) };
}

function splitPem(text) {
  return [...text.matchAll(/-----BEGIN CERTIFICATE-----[\s\S]+?-----END CERTIFICATE-----/g)].map((m) => m[0]);
}

// ---- build -----------------------------------------------------------------
function build() {
  const pems = splitPem(readFileSync(join(certsDir, "cacert.pem"), "utf8"));
  const extraDir = join(certsDir, "extra");
  const extras = existsSync(extraDir)
    ? readdirSync(extraDir).filter((f) => f.endsWith(".pem")).sort()
    : [];
  for (const f of extras) pems.push(...splitPem(readFileSync(join(extraDir, f), "utf8")));

  const seen = new Set();
  const entries = [];
  for (const pem of pems) {
    const x = new X509Certificate(pem);
    if (seen.has(x.fingerprint256)) continue;
    seen.add(x.fingerprint256);
    const { subject } = names(x.raw);
    const key = x.publicKey.export({ type: "spki", format: "der" });
    entries.push({ name: Buffer.from(subject), key });
  }
  entries.sort((a, b) => Buffer.compare(a.name, b.name));

  const parts = [Buffer.from([entries.length >> 8, entries.length & 0xff])];
  for (const e of entries) {
    const h = Buffer.alloc(4);
    h.writeUInt16BE(e.name.length, 0);
    h.writeUInt16BE(e.key.length, 2);
    parts.push(h, e.name, e.key);
  }
  const out = Buffer.concat(parts);
  writeFileSync(bundlePath, out);
  console.log(`${entries.length} roots (${extras.length} extra file(s)) -> ${bundlePath} (${out.length} bytes)`);
}

// ---- check -----------------------------------------------------------------
function loadBundle(path) {
  const b = readFileSync(path);
  const n = (b[0] << 8) | b[1];
  const crts = [];
  let off = 2;
  for (let i = 0; i < n; i++) {
    const nl = b.readUInt16BE(off), kl = b.readUInt16BE(off + 2);
    crts.push({ name: b.subarray(off + 4, off + 4 + nl), key: b.subarray(off + 4 + nl, off + 4 + nl + kl) });
    off += 4 + nl + kl;
  }
  return crts;
}

/** The binary search esp_crt_verify_callback does: memcmp(issuer_raw, name, name_len). */
function lookup(crts, issuer) {
  let lo = 0, hi = crts.length - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    const name = crts[mid].name;
    const cmp = Buffer.compare(issuer.subarray(0, name.length), name);
    if (cmp === 0) return crts[mid];
    if (cmp < 0) hi = mid - 1;
    else lo = mid + 1;
  }
  return null;
}

function check(args) {
  let chainPem;
  const ci = args.indexOf("--chain");
  const bi = args.indexOf("--bundle");
  const bundle = bi >= 0 ? args[bi + 1] : bundlePath;
  if (ci >= 0) {
    chainPem = readFileSync(args[ci + 1], "utf8");
  } else {
    const host = args.find((a, i) => !a.startsWith("--") && (bi < 0 || i !== bi + 1)) ?? "eink.matthewc.dev";
    // TLS 1.2 + the ECDHE suites mbedtls 2.28 offers: the chain the frame is served.
    chainPem = execFileSync("openssl", [
      "s_client", "-showcerts", "-tls1_2",
      "-cipher", "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256",
      "-connect", `${host}:443`, "-servername", host,
    ], { input: "", stdio: ["pipe", "pipe", "ignore"] }).toString();
  }
  const chain = splitPem(chainPem).map((p) => new X509Certificate(p));
  if (chain.length === 0) throw new Error("no certificates in chain");
  for (let i = 0; i + 1 < chain.length; i++) {
    if (!chain[i].verify(chain[i + 1].publicKey)) throw new Error(`cert ${i} not signed by cert ${i + 1}`);
  }
  const top = chain[chain.length - 1];
  const entry = lookup(loadBundle(bundle), Buffer.from(names(top.raw).issuer));
  console.log(`served chain tops out at: ${top.subject.replace(/\n/g, ", ")}`);
  console.log(`  issued by: ${top.issuer.replace(/\n/g, ", ")}`);
  if (!entry) {
    console.error("FAIL: that issuer is not in the bundle - the frame would refuse this server");
    process.exit(1);
  }
  const key = createPublicKey({ key: Buffer.from(entry.key), format: "der", type: "spki" });
  if (!top.verify(key)) {
    console.error("FAIL: issuer found in the bundle, but its key doesn't verify the certificate");
    process.exit(1);
  }
  console.log("OK: the frame would accept this chain");
}

const [cmd, ...rest] = process.argv.slice(2);
if (cmd === "build") build();
else if (cmd === "check") check(rest);
else {
  console.error("usage: gen_ca_bundle.mjs build | check [host] [--chain file.pem] [--bundle file.bin]");
  process.exit(2);
}
