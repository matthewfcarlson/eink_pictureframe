import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { Hono } from "hono";
import { describe, expect, it } from "vitest";
import { hashApiKey } from "../../src/lib/auth-admin";
import { kvKeys } from "../../src/lib/kv-keys";
import { registerAdminDeviceRoutes } from "../../src/routes/admin/devices";
import type { Env } from "../../src/types";

const MIGRATIONS_DIR = join(__dirname, "../../src/db/migrations");

type Param = string | number | null;
const norm = (v: unknown): Param => (v === undefined ? null : typeof v === "boolean" ? (v ? 1 : 0) : (v as Param));

function makeEnv() {
  const db = new DatabaseSync(":memory:");
  for (const file of readdirSync(MIGRATIONS_DIR).filter((f) => f.endsWith(".sql")).sort()) {
    db.exec(readFileSync(join(MIGRATIONS_DIR, file), "utf8"));
  }
  // Enforce foreign keys like D1 does in production (where crash_reports.device_mac
  // references devices(mac)).
  db.exec("PRAGMA foreign_keys = ON");

  const kv = new Map<string, string>();
  const KV = {
    async get(k: string) {
      return kv.get(k) ?? null;
    },
    async put(k: string, v: string) {
      kv.set(k, v);
    },
    async delete(k: string) {
      kv.delete(k);
    },
  };

  const statement = (sql: string, args: Param[] = []) => ({
    sql,
    args,
    bind: (...bound: unknown[]) => statement(sql, bound.map(norm)),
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

  const DB = {
    prepare: (sql: string) => statement(sql),
    async batch(stmts: ReturnType<typeof statement>[]) {
      db.exec("BEGIN");
      try {
        for (const s of stmts) db.prepare(s.sql).run(...s.args);
        db.exec("COMMIT");
      } catch (err) {
        db.exec("ROLLBACK");
        throw err;
      }
      return [];
    },
  };

  return { env: { DB, KV } as unknown as Env, db, kv };
}

describe("DELETE /admin/devices/:mac", () => {
  it("deletes a device that has crash reports, schedule overrides, rotation state, bucket keys, and firmware targets", async () => {
    const { env, db, kv } = makeEnv();
    const token = "eink_test_delete_device_token";
    const tokenHash = await hashApiKey(token);
    const mac = "b81f3fd7acf8";
    const now = Math.floor(Date.now() / 1000);

    db.prepare("INSERT INTO users (id, created_at) VALUES ('u1', ?)").run(now);
    db.prepare(
      "INSERT INTO user_sessions (id, user_id, token_hash, created_at, last_used_at) VALUES ('s1', 'u1', ?, ?, ?)"
    ).run(tokenHash, now, now);
    db.prepare("INSERT INTO devices (mac, user_id, label, secret, created_at) VALUES (?, 'u1', 'Test', '0123456789abcdef', ?)").run(
      mac,
      now
    );
    db.prepare("INSERT INTO buckets (id, owner_id, label, created_at) VALUES ('b1', 'u1', 'Photos', ?)").run(now);
    db.prepare("INSERT INTO device_buckets (device_mac, bucket_id) VALUES (?, 'b1')").run(mac);
    db.prepare(
      "INSERT INTO bucket_keys (bucket_id, principal_type, principal_id, key_version, ephemeral_pub, nonce, ciphertext, created_at) VALUES ('b1', 'device', ?, 1, 'ep', 'nc', 'ct', ?)"
    ).run(mac, now);
    db.prepare("INSERT INTO firmware_targets (target, channel, updated_at) VALUES (?, 'stable', ?)").run(mac, now);
    db.prepare("INSERT INTO schedule_overrides (target, refresh_interval_minutes, updated_at) VALUES (?, 30, ?)").run(mac, now);
    db.prepare("INSERT INTO rotation_state (device_key, last_returned, updated_at) VALUES (?, 'img1', ?)").run(mac, now);
    db.prepare(
      "INSERT INTO crash_reports (id, device_mac, firmware_version, rolled_back, reset_reason, boot_attempts, received_at) VALUES ('cr1', ?, '0.5.5', 0, 'brownout', 0, ?)"
    ).run(mac, now);

    kv.set(kvKeys.device(mac), "cached");
    kv.set(kvKeys.firmwareTarget(mac), "cached");
    kv.set(kvKeys.schedule(mac), "cached");
    kv.set(kvKeys.rotation(mac), "cached");

    const app = new Hono<{ Bindings: Env }>();
    registerAdminDeviceRoutes(app);

    const res = await app.fetch(
      new Request(`http://localhost/admin/devices/${mac}`, {
        method: "DELETE",
        headers: { Authorization: `Bearer ${token}` },
      }),
      env,
      { waitUntil: () => {}, passThroughOnException: () => {} } as unknown as ExecutionContext
    );

    expect(res.status).toBe(200);
    expect(await res.json()).toEqual({ deleted: mac });

    expect(db.prepare("SELECT * FROM devices WHERE mac = ?").get(mac)).toBeUndefined();
    expect(db.prepare("SELECT * FROM crash_reports WHERE device_mac = ?").get(mac)).toBeUndefined();
    expect(db.prepare("SELECT * FROM device_buckets WHERE device_mac = ?").get(mac)).toBeUndefined();
    expect(db.prepare("SELECT * FROM bucket_keys WHERE principal_id = ?").get(mac)).toBeUndefined();
    expect(db.prepare("SELECT * FROM firmware_targets WHERE target = ?").get(mac)).toBeUndefined();
    expect(db.prepare("SELECT * FROM schedule_overrides WHERE target = ?").get(mac)).toBeUndefined();
    expect(db.prepare("SELECT * FROM rotation_state WHERE device_key = ?").get(mac)).toBeUndefined();

    expect(kv.has(kvKeys.device(mac))).toBe(false);
    expect(kv.has(kvKeys.firmwareTarget(mac))).toBe(false);
    expect(kv.has(kvKeys.schedule(mac))).toBe(false);
    expect(kv.has(kvKeys.rotation(mac))).toBe(false);
  });
});
