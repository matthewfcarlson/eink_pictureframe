// Split out of types.ts so client/ code (the browser-side image pipeline) can
// import these without dragging in types.ts's `Env` interface, which
// references ambient Cloudflare Workers types (D1Database/KVNamespace) that
// don't exist — and shouldn't be assumed to — in a browser TS program. Plain
// re-exported from types.ts for every existing Worker-side import.

// Every board the encrypted image pipeline knows how to pack for. Kept in
// sync with each board's firmware/src/<board>/config.h DISPLAY_WIDTH/HEIGHT
// and the same vocabulary used by devices.board/firmware_releases.board
// (see lib/github-release.ts's FIRMWARE_ASSET_NAMES).
export type BoardId = "ee02-13in3" | "ee04-7in3" | "ee02-7in09";

/**
 * `displayWidth`/`displayHeight`: the final packed-buffer geometry the
 * firmware expects, exactly matching that board's DISPLAY_WIDTH/HEIGHT.
 * `needsRotation`: true means the source photo is cropped to an upright
 * (portrait) `displayHeight`x`displayWidth` canvas and then rotated 90°CW —
 * both boards are mounted physically rotated and their drivers expect the
 * native landscape buffer (EE02's dual-UC8179 at 1600x1200, EE04's ED2208 at
 * 800x480) with no on-device rotation, so the server/client pipeline does
 * the rotation once, ahead of time. false would mean the board's own driver
 * does no rotation at all and the source photo is cropped directly to
 * `displayWidth`x`displayHeight` — no board currently ships mounted flat,
 * but the flag stays generic in case one does later.
 */
export interface BoardGeometry {
  displayWidth: number;
  displayHeight: number;
  needsRotation: boolean;
}

export const BOARD_GEOMETRY: Record<BoardId, BoardGeometry> = {
  "ee02-13in3": { displayWidth: 1600, displayHeight: 1200, needsRotation: true },
  "ee04-7in3": { displayWidth: 800, displayHeight: 480, needsRotation: true },
  // Good Display GDEB0709E01 (7.09", 1200x1600), driven in its native
  // portrait orientation - the first board with needsRotation: false.
  "ee02-7in09": { displayWidth: 1200, displayHeight: 1600, needsRotation: false },
};

/**
 * Firmware board ids that are a different *firmware build* but render
 * identically to an existing BoardId, so they share its image variants
 * instead of doubling every upload's work and storage. "133c02-7in09" is the
 * Good Display ESP32-133C02 dev kit carrying the same 7.09" panel as
 * "ee02-7in09" - only pins/battery differ, which matters to firmware
 * (own OTA asset, see github-release.ts) but not to pixels.
 */
export const IMAGE_BOARD_ALIASES: Record<string, BoardId> = {
  "133c02-7in09": "ee02-7in09",
};

/** Maps a device-reported X-Device-Board to the BoardId whose image variants
 *  it should be served; unknown/missing falls back to DEFAULT_BOARD_ID. */
export function resolveImageBoard(reported: string | null | undefined): BoardId {
  if (!reported) return DEFAULT_BOARD_ID;
  if (isValidBoardId(reported)) return reported;
  return IMAGE_BOARD_ALIASES[reported] ?? DEFAULT_BOARD_ID;
}

/** Every board an image variant can exist for: lookups, validation, deletes. */
export const BOARD_IDS = Object.keys(BOARD_GEOMETRY) as BoardId[];

/**
 * Boards no longer rendered: new uploads, key rotations and re-renders skip
 * them, and drop the board's existing variant for any image they touch (a
 * variant left behind across a key rotation would be undecryptable). Frames
 * on such a board keep showing the photos that still have a variant for it -
 * rotation only offers those (lib/rotation.ts) - until none are left.
 * ee04-7in3 (800x480): deprecated 2026-12, no longer released either.
 */
export const DEPRECATED_IMAGE_BOARDS: readonly BoardId[] = ["ee04-7in3"];

/** The boards every upload / rotation / re-render produces a variant for. */
export const RENDERED_BOARD_IDS = BOARD_IDS.filter((b) => !DEPRECATED_IMAGE_BOARDS.includes(b));

export function isValidBoardId(value: string): value is BoardId {
  return (BOARD_IDS as string[]).includes(value);
}

// The only board the image pipeline supported before per-board variants
// existed — migrations/0019_image_board_variants.sql backfills every
// pre-existing image's variant under this board id, and it's the fallback
// for a request that omits/mis-sends X-Device-Board (e.g. an old firmware
// build).
export const DEFAULT_BOARD_ID: BoardId = "ee02-13in3";

/**
 * Bump whenever the client-side image pipeline changes what it produces, so
 * the dashboard can flag images rendered by an older one
 * (migrations/0029_image_pipeline_version.sql). History:
 *   1 - original pipeline; no stored cropped source.
 *   2 - stores each board's undithered cropped source
 *       (migrations/0028_image_cropped_source.sql) and aspect-correct
 *       thumbnails.
 *   3 - photo-driven tone stage (lib/tone.ts: levels/brighten/contrast as
 *       needed, fit into the panel's range) and dithering against the
 *       measured Spectra 6 inks in OKLab, replacing fixed contrast 1.2 and
 *       pure-RGB targets.
 *   4 - dithering is fixed (dither.ts's PIPELINE_DITHER: serpentine
 *       Floyd-Steinberg at 85% strength) instead of a per-upload choice.
 *   5 - tone stage reworked after side-by-side tests on a real 7.09" panel:
 *       gamma floor 0.9 (was 1.08), baseline S-curve 0.35 on every photo,
 *       saturation 1.35 (was 1.2). Faces/skin were washing out pale.
 */
export const IMAGE_PIPELINE_VERSION = 5;

export type DitherAlgorithm = "floyd_steinberg" | "atkinson" | "ordered";
export const DITHER_ALGORITHMS: DitherAlgorithm[] = ["floyd_steinberg", "atkinson", "ordered"];

// Packed-blob compression (see root CLAUDE.md's "Encrypted Image Buckets" ->
// packed-blob compression plan). "identity" is the plain packed 4bpp buffer;
// "deflate-raw" is that buffer run through CompressionStream('deflate-raw')
// client-side, before AES-256-GCM encryption - see client/compress.ts.
export type PackedEncoding = "identity" | "deflate-raw";
export const PACKED_ENCODINGS: PackedEncoding[] = ["identity", "deflate-raw"];

/** Shared by every route that accepts a client-reported packed_encoding field
 *  (admin/images.ts's upload, admin/buckets.ts's reencrypt-image) - kept here
 *  rather than duplicated per-route, same reasoning as DITHER_ALGORITHMS. */
export function isValidPackedEncoding(value: string): value is PackedEncoding {
  return (PACKED_ENCODINGS as string[]).includes(value);
}
