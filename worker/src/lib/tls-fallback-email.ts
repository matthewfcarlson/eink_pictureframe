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
 * "Your frame can't verify the server's certificate" email. Firmware 0.5.9+
 * (tls_fallback.h) validates our TLS certificate on every request; a claimed
 * frame whose check has failed for ~3 days falls back to unverified TLS and
 * sends X-TLS-Fallback: 1. That's a security downgrade the owner should hear
 * about (and usually means the firmware's root bundle needs refreshing), but
 * the frame keeps working: responses and firmware stay signed and photos stay
 * end-to-end encrypted.
 *
 * Same rules as the crash email (lib/crash-email.ts): verified addresses only,
 * one-click unsubscribe, muted frames skipped, at most one per device per 7
 * days (devices.tls_fallback_email_at, claimed with a conditional UPDATE before
 * sending), failed sends not retried. Never throws: runs in waitUntil.
 */
export const TLS_FALLBACK_EMAIL_MIN_INTERVAL_SECONDS = 7 * 24 * 3600;

export function buildTlsFallbackEmail(
  label: string | null,
  mac: string,
  baseUrl: string,
  unsubscribeToken: string
): EmailContent {
  const name = label || mac;
  const adminUrl = baseUrl + "/admin";
  const unsubscribeUrl = baseUrl + "/notifications/email/unsubscribe?token=" + encodeURIComponent(unsubscribeToken);
  const lines = [
    `${name} hasn't been able to verify this server's security certificate for several days, so it is now connecting without checking it.`,
    "The frame keeps working: its messages from the server are still signed, firmware updates are still signed, and your photos are still end-to-end encrypted. What's lost is protection against someone on the network reading when it checks in and its battery level.",
    "This usually means the server's certificate changed in a way the frame's firmware doesn't recognize yet; a firmware update fixes it, and the frame installs updates by itself. It goes back to checking the certificate as soon as the check passes again.",
    "You get at most one email like this per frame every 7 days.",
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
    subject: headerSafe(`E-Ink frame: ${name} can't verify the server's certificate`).slice(0, 200),
    text,
    html,
    headers,
  };
}

export async function notifyTlsFallback(env: Env, mac: string, now: number): Promise<void> {
  try {
    if (!emailAlertsAvailable(env)) return;
    const baseUrl = publicBaseUrl(env);
    if (!baseUrl) {
      console.error("TLS fallback email skipped: PUBLIC_BASE_URL is not set");
      return;
    }
    const device = await env.DB.prepare("SELECT user_id, label, alerts_muted FROM devices WHERE mac = ?")
      .bind(mac)
      .first<{ user_id: string | null; label: string | null; alerts_muted: number }>();
    if (!device?.user_id || device.alerts_muted) return;

    const recipients = await env.DB.prepare(
      "SELECT id, email, unsubscribe_token FROM notification_emails WHERE user_id = ? AND verified_at IS NOT NULL"
    )
      .bind(device.user_id)
      .all<EmailRecipientRow>();
    if (recipients.results.length === 0) return;

    const claimed = await env.DB.prepare(
      `UPDATE devices SET tls_fallback_email_at = ?
       WHERE mac = ? AND (tls_fallback_email_at IS NULL OR tls_fallback_email_at <= ?)`
    )
      .bind(now, mac, now - TLS_FALLBACK_EMAIL_MIN_INTERVAL_SECONDS)
      .run();
    if (!claimed.meta.changes) return;

    const outcomes = await Promise.all(
      recipients.results.map(async (recipient) => ({
        recipient,
        error: await sendEmail(env, recipient.email, buildTlsFallbackEmail(device.label, mac, baseUrl, recipient.unsubscribe_token)),
      }))
    );
    await env.DB.batch(outcomes.map(({ recipient, error }) => emailResultStatement(env, recipient.id, now, error)));
  } catch (err) {
    console.error("TLS fallback email failed:", err);
  }
}
