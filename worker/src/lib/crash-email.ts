import type { Env } from "../types";
import {
  emailAlertsAvailable,
  emailResultStatement,
  escapeHtml,
  headerSafe,
  layoutHtml,
  publicBaseUrl,
  sendEmail,
  type EmailContent,
  type EmailRecipientRow,
} from "./email-alerts";

/**
 * "Your frame crashed / couldn't update" email. A crash report (POST /crash_report) is stored
 * either way; this tells the owner, to the addresses they already verified for
 * health alerts (migrations/0026) - same opt-in, same one-click unsubscribe.
 *
 * Deliberately quiet: at most ONE email per device per 7 days PER KIND
 * (devices.last_crash_email_at for crashes and rollbacks, last_ota_email_at for
 * updates that failed to install), because a crash loop would otherwise send one
 * per wake. A frame reports an OTA failure once per (release, error) anyway. The window is claimed with a conditional UPDATE *before* sending, so
 * concurrent reports can't double-send, and - like the hourly health check - a
 * failed delivery isn't retried (last_error shows in /admin's Alerts card).
 * Frames muted in /admin ("Watched frames") never email.
 */
export const CRASH_EMAIL_MIN_INTERVAL_SECONDS = 7 * 24 * 3600;

export interface CrashEmailReport {
  mac: string;
  firmwareVersion: string;
  rolledBack: boolean;
  resetReason: string;
  crashTask: string | null;
  crashPc: string | null;
  otaError: string | null;
  otaTargetVersion?: string | null;
  receivedAt: number;
}

export type CrashEmailKind = "crash" | "rollback" | "ota_failure";

/** Which email this report earns, or null for none. A failed OTA (download,
 *  signature or flash error before the reboot) is worth telling the owner: the
 *  frame is fine but is stuck on its current firmware. A rolled-back update and a
 *  real crash are too. A bare brownout with no core dump is a power problem the
 *  low-battery alert already covers. */
export function crashEmailKind(
  r: Pick<CrashEmailReport, "otaError" | "rolledBack" | "resetReason" | "crashPc">
): CrashEmailKind | null {
  if (r.otaError) return "ota_failure";
  if (r.rolledBack) return "rollback";
  return r.resetReason === "brownout" && !r.crashPc ? null : "crash";
}

const OTA_ERRORS: Record<string, string> = {
  bad_signature: "its signature didn't verify, so the frame refused it (it only installs firmware signed by its maintainer)",
  sha256_mismatch: "the download didn't match its checksum, so it was thrown away",
  not_newer: "it wasn't newer than what the frame already runs",
};

function describeOtaError(token: string): string {
  if (OTA_ERRORS[token]) return OTA_ERRORS[token]!;
  if (/^http_\d+$/.test(token)) return `the download failed (HTTP ${token.slice(5)})`;
  return `it failed (${token})`;
}

const REASONS: Record<string, string> = {
  panic: "the firmware hit a fatal error and restarted",
  int_wdt: "the firmware stopped responding (watchdog) and restarted",
  task_wdt: "the firmware stopped responding (watchdog) and restarted",
  wdt: "the firmware stopped responding (watchdog) and restarted",
  brownout: "the power dipped too low and it restarted",
};

export function buildCrashEmail(
  r: CrashEmailReport,
  label: string | null,
  baseUrl: string,
  unsubscribeToken: string
): EmailContent {
  const name = label || r.mac;
  const adminUrl = baseUrl + "/admin";
  const unsubscribeUrl = baseUrl + "/notifications/email/unsubscribe?token=" + encodeURIComponent(unsubscribeToken);

  const kind = crashEmailKind(r) ?? "crash";
  const what =
    kind === "ota_failure"
      ? `${name} couldn't install firmware ${r.otaTargetVersion ?? "update"}: ${describeOtaError(r.otaError ?? "unknown")}.`
      : kind === "rollback"
      ? `${name} installed a firmware update that didn't work, so it went back to the previous version on its own.`
      : `${name} crashed: ${REASONS[r.resetReason] ?? `it restarted unexpectedly (${r.resetReason})`}.`;
  const detail =
    kind === "ota_failure"
      ? `It is still running firmware ${r.firmwareVersion} and keeps working normally. The details are in the Firmware panel at /admin.`
      : `It was running firmware ${r.firmwareVersion}${r.crashTask ? `, in task "${r.crashTask}"` : ""}. ` +
        "The details are in the Firmware panel at /admin, and the project has been told so a fix can follow.";
  const lines = [
    what,
    detail,
    (kind === "ota_failure" ? "It will try again on a later wake. " : "The frame keeps working and will try again on its next wake. ") +
      "You get at most one email like this per frame every 7 days, even if it happens again in between.",
  ];

  const text = lines.join("\n\n") + `\n\nSee your frames: ${adminUrl}\nStop these emails: ${unsubscribeUrl}\n`;
  const html = layoutHtml(
    lines.map(escapeHtml),
    `<a href="${escapeHtml(adminUrl)}">See your frames</a> · <a href="${escapeHtml(unsubscribeUrl)}">Unsubscribe</a>`
  );
  const headers: Record<string, string> = unsubscribeUrl.startsWith("https://")
    ? { "List-Unsubscribe": `<${unsubscribeUrl}>`, "List-Unsubscribe-Post": "List-Unsubscribe=One-Click" }
    : {};
  return {
    subject: headerSafe(
      `E-Ink frame: ${name} ${kind === "ota_failure" ? "couldn't update" : kind === "rollback" ? "rolled back an update" : "crashed"}`
    ).slice(0, 200),
    text,
    html,
    headers,
  };
}

/** Emails the frame's owner about a stored crash report, subject to the 7-day
 *  window. Never throws (it runs in waitUntil, behind the device's response). */
export async function notifyDeviceCrash(env: Env, r: CrashEmailReport): Promise<void> {
  try {
    const kind = crashEmailKind(r);
    if (!kind || !emailAlertsAvailable(env)) return;
    // Separate 7-day windows: a crash mustn't hold back a failed-update notice.
    const column = kind === "ota_failure" ? "last_ota_email_at" : "last_crash_email_at";
    const baseUrl = publicBaseUrl(env);
    if (!baseUrl) {
      console.error("Crash email skipped: PUBLIC_BASE_URL is not set");
      return;
    }

    const device = await env.DB.prepare("SELECT user_id, label, alerts_muted FROM devices WHERE mac = ?")
      .bind(r.mac)
      .first<{ user_id: string | null; label: string | null; alerts_muted: number }>();
    if (!device?.user_id || device.alerts_muted) return;

    // Look for recipients BEFORE claiming the window, so a frame whose owner has
    // no verified address doesn't spend its week on nobody.
    const recipients = await env.DB.prepare(
      "SELECT id, email, unsubscribe_token FROM notification_emails WHERE user_id = ? AND verified_at IS NOT NULL"
    )
      .bind(device.user_id)
      .all<EmailRecipientRow>();
    if (recipients.results.length === 0) return;

    const claimed = await env.DB.prepare(
      `UPDATE devices SET ${column} = ?
       WHERE mac = ? AND (${column} IS NULL OR ${column} <= ?)`
    )
      .bind(r.receivedAt, r.mac, r.receivedAt - CRASH_EMAIL_MIN_INTERVAL_SECONDS)
      .run();
    if (!claimed.meta.changes) return;

    const outcomes = await Promise.all(
      recipients.results.map(async (recipient) => ({
        recipient,
        error: await sendEmail(env, recipient.email, buildCrashEmail(r, device.label, baseUrl, recipient.unsubscribe_token)),
      }))
    );
    await env.DB.batch(outcomes.map(({ recipient, error }) => emailResultStatement(env, recipient.id, r.receivedAt, error)));
  } catch (err) {
    console.error("Crash email failed:", err);
  }
}
