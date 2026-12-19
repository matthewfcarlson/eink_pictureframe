import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { Hono } from "hono";
import { describe, expect, it, vi } from "vitest";
import type { DateWindow } from "../../src/lib/date-windows";
import {
  deviceLocalDate,
  effectivePool,
  getRotationSnapshot,
  markServed,
  peekPendingImage,
} from "../../src/lib/rotation";
import { registerAdminBucketRoutes } from "../../src/routes/admin/buckets";
import type { Env, RotationSnapshot } from "../../src/types";

// The admin routes run as "owner" (or whoever x-test-user names), skipping
// passkey sessions and rate limits, which have their own tests.
vi.mock("../../src/lib/admin-middleware", () => ({
  requireAdmin: async (c: any, next: () => Promise<void>) => {
    c.set("user", { id: c.req.header("x-test-user") ?? "owner", is_superuser: false });
    await next();
  },
}));

/**
 * Date-bound buckets (migrations/0037_bucket_date_windows.sql) against the
 * real schema in node:sqlite: outside its windows a date-bound bucket offers
 * nothing; inside one it takes over the frame's rotation; an active bucket
 * with nothing for the frame's board falls back to the normal buckets.
 */

const MIGRATIONS_DIR = join(__dirname, "../../src/db/migrations");
type Param = string | number | null;

const CHRISTMAS: DateWindow = { start_month: 12, start_day: 24, end_month: 12, end_day: 26 };
const NOVEMBER: DateWindow = { start_month: 11, start_day: 1, end_month: 11, end_day: 30 };
const md = (month: number, day: number) => ({ month, day });

function makeEnv() {
  const db = new DatabaseSync(":memory:");
  for (const file of readdirSync(MIGRATIONS_DIR).filter((f) => f.endsWith(".sql")).sort()) {
    db.exec(readFileSync(join(MIGRATIONS_DIR, file), "utf8"));
  }
  const statement = (sql: string, args: Param[] = []) => ({
    sql,
    args,
    bind: (...bound: unknown[]) => statement(sql, bound.map((v) => (v === undefined ? null : (v as Param)))),
    async all() {
      return { results: db.prepare(sql).all(...args) };
    },
    async first() {
      return db.prepare(sql).get(...args) ?? null;
    },
    async run() {
      db.prepare(sql).run(...args);
      return { success: true, meta: {} };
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
  const DB = {
    prepare: (sql: string) => statement(sql),
    batch: async (stmts: ReturnType<typeof statement>[]) => Promise.all(stmts.map((s) => s.run())),
  };
  db.exec("INSERT INTO users (id, created_at) VALUES ('owner', 0), ('other', 0)");
  return { env: { DB, KV } as unknown as Env, db, kv };
}

function bucket(db: DatabaseSync, id: string, windows: DateWindow[] | null = null) {
  db.prepare("INSERT INTO buckets (id, owner_id, label, created_at, date_windows) VALUES (?, 'owner', ?, 0, ?)").run(
    id,
    id,
    windows ? JSON.stringify(windows) : null
  );
}

function device(db: DatabaseSync, mac: string, buckets: string[], board = "ee02-13in3") {
  db.prepare("INSERT INTO devices (mac, user_id, board, created_at) VALUES (?, 'owner', ?, 0)").run(mac, board);
  for (const b of buckets) db.prepare("INSERT INTO device_buckets (device_mac, bucket_id) VALUES (?, ?)").run(mac, b);
}

function images(db: DatabaseSync, bucketId: string, count: number, boards = ["ee02-13in3"]) {
  for (let i = 0; i < count; i++) {
    const id = `${bucketId}-${i}`;
    db.prepare("INSERT INTO images (id, device_key, filename, raw_bytes, created_at) VALUES (?, ?, ?, 1, 0)").run(
      id,
      bucketId,
      `${id}.jpg`
    );
    for (const board of boards) {
      db.prepare("INSERT INTO image_variants (image_id, board, packed_hash, packed_bytes) VALUES (?, ?, 'h', 1)").run(id, board);
    }
  }
}

const bucketsOf = (pool: { sourceDeviceKey: string }[]) => [...new Set(pool.map((i) => i.sourceDeviceKey))].sort();

describe("date-bound buckets in rotation", () => {
  async function setup() {
    const t = makeEnv();
    bucket(t.db, "normal");
    bucket(t.db, "xmas", [CHRISTMAS]);
    bucket(t.db, "thanksgiving", [NOVEMBER]);
    images(t.db, "normal", 20);
    images(t.db, "xmas", 3);
    images(t.db, "thanksgiving", 4);
    device(t.db, "frame", ["normal", "xmas", "thanksgiving"]);
    return { ...t, snapshot: await getRotationSnapshot(t.env, "frame") };
  }

  it("caches every bucket's images plus the windows, unfiltered", async () => {
    const { snapshot } = await setup();
    expect(snapshot.images).toHaveLength(27);
    expect(snapshot.bucketWindows).toEqual({ xmas: [CHRISTMAS], thanksgiving: [NOVEMBER] });
  });

  it("outside every window, date-bound buckets offer nothing", async () => {
    const { snapshot } = await setup();
    expect(bucketsOf(effectivePool(snapshot, md(6, 1)))).toEqual(["normal"]);
    expect(bucketsOf(effectivePool(snapshot, md(12, 27)))).toEqual(["normal"]);
  });

  it("inside a window, the active date-bound buckets take over", async () => {
    const { snapshot } = await setup();
    expect(bucketsOf(effectivePool(snapshot, md(12, 25)))).toEqual(["xmas"]);
    // A whole-month window, first and last day.
    expect(bucketsOf(effectivePool(snapshot, md(11, 1)))).toEqual(["thanksgiving"]);
    expect(bucketsOf(effectivePool(snapshot, md(11, 30)))).toEqual(["thanksgiving"]);
    expect(peekPendingImage("frame", snapshot, md(12, 25))!.sourceDeviceKey).toBe("xmas");
  });

  it("two overlapping active date-bound buckets share the takeover", async () => {
    const t = makeEnv();
    bucket(t.db, "normal");
    bucket(t.db, "a", [CHRISTMAS]);
    bucket(t.db, "b", [{ start_month: 12, start_day: 20, end_month: 1, end_day: 5 }]);
    images(t.db, "normal", 5);
    images(t.db, "a", 2);
    images(t.db, "b", 2);
    device(t.db, "frame", ["normal", "a", "b"]);
    const snapshot = await getRotationSnapshot(t.env, "frame");
    expect(bucketsOf(effectivePool(snapshot, md(12, 25)))).toEqual(["a", "b"]);
    expect(bucketsOf(effectivePool(snapshot, md(1, 2)))).toEqual(["b"]);
  });

  it("an active bucket with nothing for this board falls back to the normal buckets", async () => {
    const t = makeEnv();
    bucket(t.db, "normal");
    bucket(t.db, "xmas", [CHRISTMAS]);
    images(t.db, "normal", 5, ["ee02-7in09"]);
    images(t.db, "xmas", 3, ["ee02-13in3"]); // no ee02-7in09 variant
    device(t.db, "small", ["normal", "xmas"], "ee02-7in09");
    const snapshot = await getRotationSnapshot(t.env, "small");
    expect(bucketsOf(effectivePool(snapshot, md(12, 25)))).toEqual(["normal"]);
    expect(peekPendingImage("small", snapshot, md(12, 25))).not.toBeNull();
  });

  it("a frame with only date-bound buckets has nothing off-season", async () => {
    const t = makeEnv();
    bucket(t.db, "xmas", [CHRISTMAS]);
    images(t.db, "xmas", 3);
    device(t.db, "frame", ["xmas"]);
    const snapshot = await getRotationSnapshot(t.env, "frame");
    expect(peekPendingImage("frame", snapshot, md(7, 1))).toBeNull();
    expect(peekPendingImage("frame", snapshot, md(12, 24))).not.toBeNull();
  });

  it("is deterministic for a given date (/hash and /image_packed agree)", async () => {
    const { snapshot } = await setup();
    const first = peekPendingImage("frame", snapshot, md(12, 25));
    expect(peekPendingImage("frame", snapshot, md(12, 25))).toEqual(first);
  });

  it("serving through a takeover never repeats back to back, and keeps the normal buckets cached", async () => {
    const { env, kv } = await setup();
    let previous: string | null = null;
    const seen = new Set<string>();
    for (let i = 0; i < 12; i++) {
      const snapshot = await getRotationSnapshot(env, "frame");
      const pending = peekPendingImage("frame", snapshot, md(12, 25))!;
      expect(pending.sourceDeviceKey).toBe("xmas");
      expect(pending.id).not.toBe(previous);
      previous = pending.id;
      seen.add(pending.id);
      await (await markServed(env, "frame", snapshot, pending))();
    }
    expect(seen.size).toBe(3); // the small bucket's recency window is sized from its own 3 images
    const cached = JSON.parse(kv.get("rotation:frame")!) as RotationSnapshot;
    expect(cached.images).toHaveLength(27);
    expect(cached.bucketWindows).toEqual({ xmas: [CHRISTMAS], thanksgiving: [NOVEMBER] });
    // After the season, back to normal photos straight away.
    expect(peekPendingImage("frame", cached, md(12, 27))!.sourceDeviceKey).toBe("normal");
  });

  it("an old cached snapshot without bucketWindows means no date-bound buckets", async () => {
    const { env, kv } = await setup();
    const snapshot = await getRotationSnapshot(env, "frame");
    const { bucketWindows: _dropped, ...legacy } = snapshot;
    kv.set("rotation:frame", JSON.stringify(legacy));
    const reread = await getRotationSnapshot(env, "frame");
    expect(reread.bucketWindows).toEqual({});
    expect(effectivePool(reread, md(12, 25))).toHaveLength(27);
  });
});

describe("deviceLocalDate", () => {
  it("uses the device's schedule offset, else UTC", async () => {
    const { env, db } = makeEnv();
    const at = Date.UTC(2026, 11, 31, 20); // Dec 31 20:00 UTC
    expect(await deviceLocalDate(env, "aa", at)).toEqual(md(12, 31));
    db.prepare("INSERT INTO schedule_overrides (target, timezone_offset_minutes, updated_at) VALUES ('bb', 600, 0)").run();
    expect(await deviceLocalDate(env, "bb", at)).toEqual(md(1, 1)); // UTC+10: already New Year's Day
    db.prepare("INSERT INTO schedule_overrides (target, timezone_offset_minutes, updated_at) VALUES ('cc', -480, 0)").run();
    expect(await deviceLocalDate(env, "cc", Date.UTC(2027, 0, 1, 3))).toEqual(md(12, 31)); // UTC-8: still Dec 31
  });
});

describe("PATCH /admin/buckets/:id date_windows", () => {
  function app() {
    const t = makeEnv();
    const hono = new Hono<{ Bindings: Env }>();
    registerAdminBucketRoutes(hono);
    const call = (method: string, path: string, body?: unknown, user = "owner") =>
      hono.request(
        path,
        {
          method,
          headers: { "Content-Type": "application/json", "x-test-user": user },
          body: body === undefined ? undefined : JSON.stringify(body),
        },
        t.env
      );
    return { ...t, call };
  }

  it("sets, lists and clears windows, busting subscribed frames' snapshots", async () => {
    const { db, kv, call } = app();
    bucket(db, "b1");
    images(db, "b1", 2);
    device(db, "frame", ["b1"]);
    kv.set("rotation:frame", JSON.stringify({ images: [] }));

    const res = await call("PATCH", "/admin/buckets/b1", { date_windows: [CHRISTMAS, NOVEMBER] });
    expect(res.status).toBe(200);
    expect(kv.has("rotation:frame")).toBe(false);

    const list = (await (await call("GET", "/admin/buckets")).json()) as { buckets: any[] };
    expect(list.buckets.find((b) => b.id === "b1").date_windows).toEqual([CHRISTMAS, NOVEMBER]);

    expect((await call("PATCH", "/admin/buckets/b1", { date_windows: [] })).status).toBe(200);
    expect(db.prepare("SELECT date_windows FROM buckets WHERE id = 'b1'").get()).toEqual({ date_windows: null });
    const cleared = (await (await call("GET", "/admin/buckets")).json()) as { buckets: any[] };
    expect(cleared.buckets.find((b) => b.id === "b1").date_windows).toEqual([]);
  });

  it("rejects invalid windows without writing anything", async () => {
    const { db, call } = app();
    bucket(db, "b1");
    const res = await call("PATCH", "/admin/buckets/b1", {
      label: "Renamed",
      date_windows: [{ start_month: 2, start_day: 30, end_month: 3, end_day: 1 }],
    });
    expect(res.status).toBe(400);
    expect(db.prepare("SELECT label, date_windows FROM buckets WHERE id = 'b1'").get()).toEqual({
      label: "b1",
      date_windows: null,
    });
    expect((await call("PATCH", "/admin/buckets/b1", { date_windows: "december" })).status).toBe(400);
  });

  it("is owner-only, like rename", async () => {
    const { db, call } = app();
    bucket(db, "b1");
    db.prepare("INSERT INTO bucket_shares (bucket_id, user_id, created_at) VALUES ('b1', 'other', 0)").run();
    expect((await call("PATCH", "/admin/buckets/b1", { date_windows: [CHRISTMAS] }, "other")).status).toBe(403);
    expect(db.prepare("SELECT date_windows FROM buckets WHERE id = 'b1'").get()).toEqual({ date_windows: null });
  });
});
