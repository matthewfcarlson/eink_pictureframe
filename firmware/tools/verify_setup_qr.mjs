// Decodes a rendered welcome screen (binary PPM, as written by a host build of
// lib/common/setup_screen.h) with jsQR, at full size and downscaled, and checks
// it yields the expected URL. Usage:
//   node tools/verify_setup_qr.mjs <jsqr-dir> <expected-url> screen1.ppm [screen2.ppm ...]
import { readFileSync } from "node:fs";
import { createRequire } from "node:module";
const [jsqrDir, expected, ...files] = process.argv.slice(2);
const jsQR = createRequire(jsqrDir + "/")("jsqr");

function readPPM(p) {
  const b = readFileSync(p);
  const m = /^P6\s+(\d+)\s+(\d+)\s+255\s/.exec(b.subarray(0, 40).toString("latin1"));
  const w = +m[1], h = +m[2], off = m[0].length;
  const rgba = new Uint8ClampedArray(w * h * 4);
  for (let i = 0; i < w * h; i++) { rgba[i*4] = b[off+i*3]; rgba[i*4+1] = b[off+i*3+1]; rgba[i*4+2] = b[off+i*3+2]; rgba[i*4+3] = 255; }
  return { w, h, rgba };
}
function down(img, k) { // box-filter downscale by integer k
  const w = Math.floor(img.w / k), h = Math.floor(img.h / k), out = new Uint8ClampedArray(w * h * 4);
  for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) for (let ch = 0; ch < 3; ch++) {
    let s = 0; for (let dy = 0; dy < k; dy++) for (let dx = 0; dx < k; dx++) s += img.rgba[((y*k+dy)*img.w + x*k+dx)*4 + ch];
    out[(y*w+x)*4+ch] = s / (k*k);
  }
  for (let i = 0; i < w*h; i++) out[i*4+3] = 255;
  return { w, h, rgba: out };
}
let bad = 0;
for (const f of files) {
  const img = readPPM(f);
  for (const k of [1, 2, 3]) {
    const s = k === 1 ? img : down(img, k);
    const r = jsQR(s.rgba, s.w, s.h);
    const ok = r?.data === expected;
    if (!ok) bad++;
    console.log(`${ok ? "OK  " : "FAIL"} ${f.split("/").pop()} /${k}: ${r ? JSON.stringify(r.data) : "no decode"}`);
  }
}
process.exit(bad ? 1 : 0);
