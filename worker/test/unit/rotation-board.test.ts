import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { describe, expect, it } from "vitest";
import { getRotationSnapshot } from "../../src/lib/rotation";
import type { Env } from "../../src/types";

/**
 * Rotation only offers a frame the images that have a variant for its board
 * (real schema in node:sqlite): a deprecated board's frame keeps cycling its
 * old photos instead of hitting the "no images" screen for new ones.
 */

const MIGRATIONS_DIR = join(__dirname, "../../src/db/migrations");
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
  });
  const kv = new Map<string, string>();
  const KV = {
    get: async (k: string, type?: string) => {
      const v = kv.get(k);
      return v == null ? null : type === "json" ? JSON.parse(v) : v;
    },
    put: async (k: string, v: string) => void kv.set(k, v),
    delete: async (k: string) => void kv.delete(k),
  };
  db.exec("INSERT INTO buckets (id, owner_id, label, created_at) VALUES ('b1', NULL, 'Photos', 0)");
  return { env: { DB: { prepare: (sql: string) => statement(sql) }, KV } as unknown as Env, db };
}

function seed(db: DatabaseSync, mac: string, board: string | null) {
  db.prepare("INSERT INTO devices (mac, board, created_at) VALUES (?, ?, 0)").run(mac, board);
  db.prepare("INSERT INTO device_buckets (device_mac, bucket_id) VALUES (?, 'b1')").run(mac);
}

function image(db: DatabaseSync, id: string, boards: string[]) {
  db.prepare(
    "INSERT INTO images (id, device_key, filename, raw_bytes, created_at) VALUES (?, 'b1', ?, 1, 0)"
  ).run(id, `${id}.jpg`);
  for (const board of boards) {
    db.prepare("INSERT INTO image_variants (image_id, board, packed_hash, packed_bytes) VALUES (?, ?, 'h', 1)").run(id, board);
  }
}

describe("rotation by board", () => {
  it("offers each frame only the images with a variant for its board", async () => {
    const { env, db } = makeEnv();
    image(db, "old", ["ee02-13in3", "ee04-7in3", "ee02-7in09"]);
    image(db, "new", ["ee02-13in3", "ee02-7in09"]); // uploaded after ee04-7in3 was deprecated
    seed(db, "ee04", "ee04-7in3");
    seed(db, "ee02", "ee02-13in3");
    seed(db, "kit", "133c02-7in09"); // an alias: served ee02-7in09's variants
    seed(db, "legacy", null); // never reported a board: the default (ee02-13in3)

    const ids = async (mac: string) => (await getRotationSnapshot(env, mac)).images.map((i) => i.id);
    expect(await ids("ee04")).toEqual(["old"]);
    expect(await ids("ee02")).toEqual(["new", "old"]);
    expect(await ids("kit")).toEqual(["new", "old"]);
    expect(await ids("legacy")).toEqual(["new", "old"]);
  });
});
