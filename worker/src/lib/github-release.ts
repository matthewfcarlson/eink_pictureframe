import type { Env } from "../types";

// Every release built by .github/workflows/release-firmware.yml attaches each
// board's compiled binary under a board-specific asset name (not a generic
// "firmware.bin"), so multiple boards' binaries can coexist as distinct
// assets on the same release. Keys match devices.board /
// firmware_releases.board / each board's PlatformIO environment name — one
// board-id vocabulary used everywhere. Add a board here once its firmware
// gains OTA support (see firmware/README.md).
export const FIRMWARE_ASSET_NAMES: Record<string, string> = {
  "ee02-13in3": "firmware-ee02-13in3.bin",
  "ee04-7in3": "firmware-ee04-7in3.bin",
  "ee02-7in09": "firmware-ee02-7in09.bin",
  "133c02-7in09": "firmware-133c02-7in09.bin",
};

export const KNOWN_BOARDS = Object.keys(FIRMWARE_ASSET_NAMES);

/**
 * Boards CI no longer builds (release-firmware.yml). Still KNOWN_BOARDS - their
 * frames run the last release and still send crash reports - but the sync
 * doesn't look for their assets, and the last release cataloged for them stays
 * their newest. Deprecated 2026-12: ee04-7in3 (800x480 panel) and
 * 133c02-7in09 (Good Display dev kit; the panel lives on as ee02-7in09).
 */
export const DEPRECATED_FIRMWARE_BOARDS: readonly string[] = ["ee04-7in3", "133c02-7in09"];

/** The boards each release is expected to carry, and the sync catalogs. */
export const RELEASED_BOARDS = KNOWN_BOARDS.filter((b) => !DEPRECATED_FIRMWARE_BOARDS.includes(b));

interface GitHubAsset {
  name: string;
  browser_download_url: string;
  size: number;
}

export interface GitHubRelease {
  tag_name: string;
  assets: GitHubAsset[];
  /** Published as a pre-release: cataloged for the 'beta' channel only. */
  prerelease?: boolean;
  draft?: boolean;
}

export interface LatestFirmwareRelease {
  version: string; // tag_name with a leading 'v' stripped
  tag: string;
  prerelease: boolean;
  downloadUrl: string;
  size: number;
  /** URL of the detached OTA signature asset (`<binary asset name>.sig`), or
   *  null if the release has none - which makes it uncatalogable, since a frame
   *  only installs signed releases. */
  signatureUrl: string | null;
}

function githubHeaders(env: Env): HeadersInit {
  // GitHub's API rejects requests with no User-Agent.
  const headers: Record<string, string> = {
    "User-Agent": "eink-worker",
    Accept: "application/vnd.github+json",
  };
  if (env.GITHUB_TOKEN) headers["Authorization"] = `Bearer ${env.GITHUB_TOKEN}`;
  return headers;
}

/** One GET to GitHub's release list (newest first, pre-releases included,
 *  unlike releases/latest) — call once per sync and reuse across every board via
 *  pickReleasesToSync + resolveBoardAsset, rather than re-fetching per board. */
export async function fetchRecentGitHubReleases(env: Env): Promise<GitHubRelease[]> {
  const res = await fetch(`https://api.github.com/repos/${env.GITHUB_REPO}/releases?per_page=20`, {
    headers: githubHeaders(env),
  });
  if (!res.ok) {
    throw new Error(`GitHub releases list failed: ${res.status} ${await res.text()}`);
  }
  return (await res.json()) as GitHubRelease[];
}

/**
 * What a sync catalogs out of GitHub's newest-first release list: the newest
 * full release (the 'stable' channel) and, if there's a pre-release newer than
 * it, that too (the 'beta' channel). Drafts are never public, so never synced.
 */
export function pickReleasesToSync(releases: GitHubRelease[]): { stable: GitHubRelease | null; beta: GitHubRelease | null } {
  const published = releases.filter((r) => !r.draft);
  const stableIndex = published.findIndex((r) => !r.prerelease);
  const betaIndex = published.findIndex((r) => r.prerelease);
  return {
    stable: published[stableIndex] ?? null,
    beta: stableIndex < 0 || betaIndex < stableIndex ? (published[betaIndex] ?? null) : null,
  };
}

/**
 * Resolves one board's asset out of an already-fetched GitHub release. Not
 * every release necessarily includes every known board's asset (e.g. a board
 * added to FIRMWARE_ASSET_NAMES before its release workflow step exists yet)
 * — that's a per-board "not in this release" condition for the caller to
 * handle, not a hard failure here.
 */
export function resolveBoardAsset(release: GitHubRelease, board: string): LatestFirmwareRelease | null {
  const assetName = FIRMWARE_ASSET_NAMES[board];
  if (!assetName) throw new Error(`Unknown board id: ${board}`);

  const asset = release.assets.find((a) => a.name === assetName);
  if (!asset) return null;

  return {
    version: release.tag_name.replace(/^v/, ""),
    tag: release.tag_name,
    prerelease: release.prerelease === true,
    downloadUrl: asset.browser_download_url,
    size: asset.size,
    signatureUrl: release.assets.find((a) => a.name === `${assetName}.sig`)?.browser_download_url ?? null,
  };
}

/** Downloads a release asset's raw bytes (redirects to GitHub's CDN are followed automatically). */
export async function downloadFirmwareAsset(env: Env, downloadUrl: string): Promise<Uint8Array> {
  const res = await fetch(downloadUrl, {
    headers: { "User-Agent": "eink-worker", Accept: "application/octet-stream" },
  });
  if (!res.ok) {
    throw new Error(`Failed to download firmware asset: ${res.status} ${await res.text()}`);
  }
  return new Uint8Array(await res.arrayBuffer());
}

/** Downloads a release's detached signature (base64 text). Validated to be a
 *  base64 string of exactly 64 bytes - the shape the frame's verifier expects. */
export async function downloadFirmwareSignature(signatureUrl: string): Promise<string> {
  const res = await fetch(signatureUrl, { headers: { "User-Agent": "eink-worker", Accept: "application/octet-stream" } });
  if (!res.ok) throw new Error(`Failed to download firmware signature: ${res.status}`);
  const text = (await res.text()).trim();
  if (!/^[A-Za-z0-9+/]{86}==$/.test(text)) throw new Error("Firmware signature is not a base64 64-byte ECDSA signature");
  return text;
}
