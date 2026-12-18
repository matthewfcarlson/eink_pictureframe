import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { afterEach, describe, expect, it, vi } from "vitest";
import { pickReleasesToSync, type GitHubRelease } from "../../src/lib/github-release";
import { resolveFirmwareTarget } from "../../src/lib/firmware-target";
import { syncLatestFirmwareRelease } from "../../src/routes/admin/firmware";
import type { Env } from "../../src/types";

/**
 * The beta channel end to end against the real schema (every migration in
 * node:sqlite): GitHub pre-releases are cataloged for 'beta' only, and
 * un-marking one on GitHub promotes it to 'stable' on the next sync.
 */

const MIGRATIONS_DIR = join(__dirname, "../../src/db/migrations");
const BOARD = "ee02-13in3";
const SIG = "A".repeat(86) + "==";
type Param = string | number | null;

function makeEnv() {
  const db = new DatabaseSync(":memory:");
  for (const file of readdirSync(MIGRATIONS_DIR).filter((f) => f.endsWith(".sql")).sort()) {
    db.exec(readFileSync(join(MIGRATIONS_DIR, file), "utf8"));
  }
  const statement = (sql: string, args: Param[] = []) => ({
    bind: (...bound: unknown[]) => statement(sql, bound.map((v) => (v === undefined ? null : (v as Param)))),
    async all() {
      return { results: db.prepare(sql).all(...args) };
    },
    async first() {
      return db.prepare(sql).get(...args) ?? null;
    },
    async run() {
      return { meta: { changes: Number(db.prepare(sql).run(...args).changes) } };
    },
  });
  const kv = new Map<string, unknown>();
  const KV = {
    get: async (k: string) => kv.get(k) ?? null,
    put: async (k: string, v: unknown) => void kv.set(k, v),
    delete: async (k: string) => void kv.delete(k),
  };
  const env = { DB: { prepare: (sql: string) => statement(sql) }, KV, GITHUB_REPO: "owner/repo" } as unknown as Env;
  return { env, db, kv };
}

function release(version: string, prerelease: boolean, draft = false): GitHubRelease {
  const asset = (name: string) => ({ name, browser_download_url: `https://dl/${version}/${name}`, size: 3 });
  return {
    tag_name: `v${version}`,
    prerelease,
    draft,
    assets: [asset(`firmware-${BOARD}.bin`), asset(`firmware-${BOARD}.bin.sig`)],
  };
}

/** Stubs GitHub: the release list (newest first) plus every asset/signature download. */
function stubGitHub(list: GitHubRelease[]) {
  vi.stubGlobal(
    "fetch",
    vi.fn(async (url: string) => {
      if (url.includes("/releases?")) return new Response(JSON.stringify(list));
      if (url.endsWith(".sig")) return new Response(SIG);
      return new Response(new Uint8Array([1, 2, 3]));
    })
  );
}

function setChannel(db: DatabaseSync, mac: string, channel: "stable" | "beta") {
  db.prepare("INSERT INTO firmware_targets (target, channel, updated_at) VALUES (?, ?, 0)").run(mac, channel);
}

afterEach(() => vi.unstubAllGlobals());

describe("pickReleasesToSync", () => {
  it("takes the newest full release, plus a pre-release only when it's newer", () => {
    expect(pickReleasesToSync([release("0.5.8", true), release("0.5.7", false)])).toMatchObject({
      stable: { tag_name: "v0.5.7" },
      beta: { tag_name: "v0.5.8" },
    });
    expect(pickReleasesToSync([release("0.5.7", false), release("0.5.6", true)]).beta).toBeNull();
    expect(pickReleasesToSync([release("0.5.8", true)])).toMatchObject({ stable: null, beta: { tag_name: "v0.5.8" } });
  });

  it("never syncs drafts", () => {
    expect(pickReleasesToSync([release("0.5.9", true, true), release("0.5.8", false, true), release("0.5.7", false)])).toMatchObject({
      stable: { tag_name: "v0.5.7" },
      beta: null,
    });
  });
});

describe("beta channel", () => {
  it("offers a pre-release to beta frames only, then to everyone once promoted on GitHub", async () => {
    const { env, db } = makeEnv();
    setChannel(db, "stable-frame", "stable");
    setChannel(db, "beta-frame", "beta");

    // 0.5.6 is out; 0.5.7 is tagged and published as a pre-release by CI.
    vi.spyOn(Date, "now").mockReturnValue(1_000_000);
    stubGitHub([release("0.5.6", false)]);
    await syncLatestFirmwareRelease(env);
    vi.spyOn(Date, "now").mockReturnValue(2_000_000);
    stubGitHub([release("0.5.7", true), release("0.5.6", false)]);
    expect(await syncLatestFirmwareRelease(env)).toMatchObject({
      [BOARD]: { version: "0.5.6", isNew: false },
      [`${BOARD} (beta)`]: { version: "0.5.7", isNew: true },
    });

    // Deprecated boards aren't looked for any more (release-firmware.yml stopped building them).
    const synced = Object.keys(await syncLatestFirmwareRelease(env));
    expect(synced.some((k) => k.startsWith("ee04-7in3") || k.startsWith("133c02-7in09"))).toBe(false);
    expect((await resolveFirmwareTarget(env, "stable-frame", BOARD))?.version).toBe("0.5.6");
    expect((await resolveFirmwareTarget(env, "beta-frame", BOARD))?.version).toBe("0.5.7");
    expect(await resolveFirmwareTarget(env, "unset-frame", BOARD)).toBeNull();

    // Promoted: un-marked as a pre-release on GitHub. Same row, now stable.
    stubGitHub([release("0.5.7", false), release("0.5.6", false)]);
    expect(await syncLatestFirmwareRelease(env)).toMatchObject({ [BOARD]: { version: "0.5.7", isNew: false } });
    expect((await resolveFirmwareTarget(env, "stable-frame", BOARD))?.version).toBe("0.5.7");
    expect(db.prepare("SELECT COUNT(*) AS n FROM firmware_releases WHERE board = ?").get(BOARD)).toEqual({ n: 2 });
  });

  it("gives a beta frame a full release that's newer than every pre-release", async () => {
    const { env, db } = makeEnv();
    setChannel(db, "beta-frame", "beta");
    vi.spyOn(Date, "now").mockReturnValue(1_000_000);
    stubGitHub([release("0.5.7", true)]);
    await syncLatestFirmwareRelease(env);
    vi.spyOn(Date, "now").mockReturnValue(2_000_000);
    stubGitHub([release("0.5.8", false), release("0.5.7", true)]);
    await syncLatestFirmwareRelease(env);
    expect((await resolveFirmwareTarget(env, "beta-frame", BOARD))?.version).toBe("0.5.8");
  });
});
