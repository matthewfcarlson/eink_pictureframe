import { describe, expect, it } from "vitest";
import { FIRMWARE_ASSET_NAMES, resolveBoardAsset, type GitHubRelease } from "../../src/lib/github-release";

function release(assets: GitHubRelease["assets"], tagName = "v1.2.3"): GitHubRelease {
  return { tag_name: tagName, assets };
}

describe("resolveBoardAsset", () => {
  it("finds a known board's asset by its exact name and strips the leading 'v' from the tag", () => {
    const rel = release([
      { name: "firmware-ee02-13in3.bin", browser_download_url: "https://example/ee02.bin", size: 123 },
    ]);
    expect(resolveBoardAsset(rel, "ee02-13in3")).toEqual({
      version: "1.2.3",
      tag: "v1.2.3",
      prerelease: false,
      downloadUrl: "https://example/ee02.bin",
      size: 123,
      signatureUrl: null, // no .sig asset: uncatalogable, see syncBoardRelease
    });
  });

  it("finds the detached OTA signature asset next to the binary", () => {
    const rel = release([
      { name: "firmware-ee02-13in3.bin", browser_download_url: "https://example/ee02.bin", size: 123 },
      { name: "firmware-ee02-13in3.bin.sig", browser_download_url: "https://example/ee02.bin.sig", size: 88 },
      { name: "firmware-ee04-7in3.bin.sig", browser_download_url: "https://example/ee04.bin.sig", size: 88 },
    ]);
    expect(resolveBoardAsset(rel, "ee02-13in3")?.signatureUrl).toBe("https://example/ee02.bin.sig");
  });

  it("returns null when this release doesn't include the given board's asset yet", () => {
    const rel = release([{ name: "firmware-ee02-13in3.bin", browser_download_url: "https://example/ee02.bin", size: 1 }]);
    expect(resolveBoardAsset(rel, "ee04-7in3")).toBeNull();
  });

  it("throws for a board id that isn't in FIRMWARE_ASSET_NAMES at all", () => {
    const rel = release([]);
    expect(() => resolveBoardAsset(rel, "not-a-real-board")).toThrow(/Unknown board id/);
  });

  it("resolves each known board independently out of the same multi-asset release", () => {
    const rel = release([
      { name: "firmware-ee02-13in3.bin", browser_download_url: "https://example/ee02-13in3.bin", size: 100 },
      { name: "firmware-ee04-7in3.bin", browser_download_url: "https://example/ee04-7in3.bin", size: 200 },
      { name: "firmware-ee02-7in09.bin", browser_download_url: "https://example/ee02-7in09.bin", size: 300 },
      { name: "firmware-133c02-7in09.bin", browser_download_url: "https://example/133c02-7in09.bin", size: 400 },
    ]);
    for (const board of Object.keys(FIRMWARE_ASSET_NAMES)) {
      // Each board resolves to exactly its own asset, not a prefix-sibling's.
      expect(resolveBoardAsset(rel, board)?.downloadUrl).toBe(`https://example/${board}.bin`);
    }
  });

  it("tolerates a tag with no leading 'v'", () => {
    const rel = release([{ name: "firmware-ee02-13in3.bin", browser_download_url: "u", size: 1 }], "2.0.0");
    expect(resolveBoardAsset(rel, "ee02-13in3")?.version).toBe("2.0.0");
  });
});
