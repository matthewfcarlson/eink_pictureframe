import { readdirSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { describe, expect, it } from "vitest";
import {
  CRASH_EMAIL_MIN_INTERVAL_SECONDS,
  buildCrashEmail,
  crashEmailKind,
  notifyDeviceCrash,
  type CrashEmailReport,
} from "../../src/lib/crash-email";
import type { Env } from "../../src/types";

/** Real schema (every migration, node:sqlite behind a minimal D1 adapter). */
const MIGRATIONS_DIR = join(__dirname, "../../src/db/migrations");
type Param = string | number | null;

function makeEnv(opts: { emailConfigured?: boolean } = {}) {
  const db = new DatabaseSync(":memory:");
  for (const f of readdirSync(MIGRATIONS_DIR).filter((f) => f.endsWith(".sql")).sort()) {
    db.exec(readFileSync(join(MIGRATIONS_DIR, f), "utf8"));
  }
  const stmt = (sql: string, args: Param[] = []) => ({
    bind: (...a: Param[]) => stmt(sql, a),
    async first<T>() { return (db.prepare(sql).get(...args) as T) ?? null; },
    async all() { return { results: db.prepare(sql).all(...args) }; },
    async run() { return { meta: { changes: Number(db.prepare(sql).run(...args).changes) } }; },
    __run: () => db.prepare(sql).run(...args),
  });
  const sent: Array<{ to: string; subject: string; text: string }> = [];
  const env = {
    DB: {
      prepare: (sql: string) => stmt(sql),
      batch: async (stmts: Array<{ __run: () => unknown }>) => stmts.map((s) => s.__run()),
    },
    EMAIL: { send: async (m: { to: string; subject: string; text: string }) => void sent.push(m) },
    EMAIL_FROM: opts.emailConfigured === false ? undefined : "alerts@example.com",
    PUBLIC_BASE_URL: "https://eink.example.com",
  } as unknown as Env;
  if (opts.emailConfigured === false) delete (env as { EMAIL?: unknown }).EMAIL;
  return { env, db, sent };
}

function seed(db: DatabaseSync, o: { verified?: boolean; muted?: boolean; emails?: string[] } = {}) {
  db.prepare("INSERT INTO users (id, created_at) VALUES ('u1', 1)").run();
  db.prepare("INSERT INTO devices (mac, user_id, label, created_at, secret, alerts_muted) VALUES ('aabbccddeeff','u1','Kitchen',1,'ab',?)").run(
    o.muted ? 1 : 0
  );
  (o.emails ?? ["owner@example.com"]).forEach((email, i) =>
    db
      .prepare("INSERT INTO notification_emails (id, user_id, email, verified_at, unsubscribe_token, created_at) VALUES (?,?,?,?,?,1)")
      .run(`e${i}`, "u1", email, o.verified === false ? null : 1, `tok${i}`)
  );
}

const T0 = 1_800_000_000;
const crash = (over: Partial<CrashEmailReport> = {}): CrashEmailReport => ({
  mac: "aabbccddeeff",
  firmwareVersion: "0.5.5",
  rolledBack: false,
  resetReason: "panic",
  crashTask: "loopTask",
  crashPc: "0x420182a0",
  otaError: null,
  receivedAt: T0,
  ...over,
});

describe("crashEmailKind", () => {
  it("emails crashes, rollbacks and failed updates, not bare brownouts", () => {
    expect(crashEmailKind(crash())).toBe("crash");
    expect(crashEmailKind(crash({ rolledBack: true, resetReason: "brownout", crashPc: null }))).toBe("rollback");
    expect(crashEmailKind(crash({ otaError: "sha256_mismatch" }))).toBe("ota_failure");
    expect(crashEmailKind(crash({ resetReason: "brownout", crashPc: null }))).toBeNull();
    expect(crashEmailKind(crash({ resetReason: "brownout", crashPc: "0x4200" }))).toBe("crash");
  });
});

describe("notifyDeviceCrash", () => {
  it("emails every verified address of the owner, naming the frame", async () => {
    const { env, db, sent } = makeEnv();
    seed(db, { emails: ["a@example.com", "b@example.com"] });
    await notifyDeviceCrash(env, crash());
    expect(sent.map((m) => m.to).sort()).toEqual(["a@example.com", "b@example.com"]);
    expect(sent[0]!.subject).toBe("E-Ink frame: Kitchen crashed");
    expect(sent[0]!.text).toContain("0.5.5");
  });

  it("sends at most once per device per 7 days, then again after the window", async () => {
    const { env, db, sent } = makeEnv();
    seed(db);
    await notifyDeviceCrash(env, crash());
    await notifyDeviceCrash(env, crash({ receivedAt: T0 + 3600 }));
    await notifyDeviceCrash(env, crash({ receivedAt: T0 + CRASH_EMAIL_MIN_INTERVAL_SECONDS - 1 }));
    expect(sent).toHaveLength(1);
    await notifyDeviceCrash(env, crash({ receivedAt: T0 + CRASH_EMAIL_MIN_INTERVAL_SECONDS }));
    expect(sent).toHaveLength(2);
  });

  it("two reports landing at once send only one email", async () => {
    const { env, db, sent } = makeEnv();
    seed(db);
    await Promise.all([notifyDeviceCrash(env, crash()), notifyDeviceCrash(env, crash())]);
    expect(sent).toHaveLength(1);
  });

  it("doesn't spend the week when nobody has a verified address", async () => {
    const { env, db, sent } = makeEnv();
    seed(db, { verified: false });
    await notifyDeviceCrash(env, crash());
    expect(sent).toHaveLength(0);
    db.prepare("UPDATE notification_emails SET verified_at = 1").run();
    await notifyDeviceCrash(env, crash({ receivedAt: T0 + 60 }));
    expect(sent).toHaveLength(1);
  });

  it("emails a failed OTA update, with its own 7-day window separate from crashes", async () => {
    const { env, db, sent } = makeEnv();
    seed(db);
    await notifyDeviceCrash(env, crash());
    await notifyDeviceCrash(env, crash({ otaError: "bad_signature", otaTargetVersion: "0.5.6", receivedAt: T0 + 60 }));
    expect(sent.map((m) => m.subject)).toEqual(["E-Ink frame: Kitchen crashed", "E-Ink frame: Kitchen couldn't update"]);
    expect(sent[1]!.text).toContain("0.5.6");
    expect(sent[1]!.text).toContain("signature didn't verify");
    // ...and a second failed update inside the window is silent.
    await notifyDeviceCrash(env, crash({ otaError: "http_404", receivedAt: T0 + 120 }));
    expect(sent).toHaveLength(2);
  });

  it("describes an HTTP download failure readably", () => {
    const e = buildCrashEmail(crash({ otaError: "http_503", otaTargetVersion: "0.5.6" }), "Hall", "https://e.example", "t");
    expect(e.text).toContain("download failed (HTTP 503)");
  });

  it("skips muted frames and servers without email configured", async () => {
    const muted = makeEnv();
    seed(muted.db, { muted: true });
    await notifyDeviceCrash(muted.env, crash());
    expect(muted.sent).toHaveLength(0);

    const none = makeEnv({ emailConfigured: false });
    seed(none.db);
    await notifyDeviceCrash(none.env, crash());
    expect(none.sent).toHaveLength(0);
  });

  it("records the delivery outcome on the recipient and never throws on a send failure", async () => {
    const { env, db } = makeEnv();
    seed(db);
    (env as unknown as { EMAIL: { send: () => Promise<void> } }).EMAIL.send = async () => {
      throw Object.assign(new Error("rejected"), { code: "E_REJECTED" });
    };
    await expect(notifyDeviceCrash(env, crash())).resolves.toBeUndefined();
    const row = db.prepare("SELECT last_error FROM notification_emails").get() as { last_error: string };
    expect(row.last_error).toContain("E_REJECTED");
  });
});

describe("buildCrashEmail", () => {
  it("describes a rollback differently and carries an https one-click unsubscribe", () => {
    const e = buildCrashEmail(crash({ rolledBack: true }), "Hall", "https://eink.example.com", "tok");
    expect(e.subject).toBe("E-Ink frame: Hall rolled back an update");
    expect(e.text).toContain("went back to the previous version");
    expect(e.headers["List-Unsubscribe"]).toContain("https://eink.example.com/notifications/email/unsubscribe?token=tok");
  });

  it("keeps a hostile label out of the subject's header and out of raw HTML", () => {
    const e = buildCrashEmail(crash(), "x\r\nBcc: evil@example.com<script>", "https://e.example", "t");
    expect(e.subject).not.toMatch(/[\r\n]/);
    expect(e.html).not.toContain("<script>");
  });
});
