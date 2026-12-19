import { describe, expect, it } from "vitest";
import { buildTlsFallbackEmail } from "../../src/lib/tls-fallback-email";

describe("buildTlsFallbackEmail", () => {
  it("names the frame, says it still works, and carries one-click unsubscribe", () => {
    const email = buildTlsFallbackEmail("Kitchen <b>", "94a990cf79e4", "https://eink.example", "tok en");
    expect(email.subject).toBe("E-Ink frame: Kitchen <b> can't verify the server's certificate");
    expect(email.text).toContain("still end-to-end encrypted");
    expect(email.text).toContain("https://eink.example/notifications/email/unsubscribe?token=tok%20en");
    expect(email.html).toContain("Kitchen &lt;b&gt;");
    expect(email.html).not.toContain("Kitchen <b>");
    expect(email.headers?.["List-Unsubscribe-Post"]).toBe("List-Unsubscribe=One-Click");
  });

  it("falls back to the MAC and omits List-Unsubscribe over http", () => {
    const email = buildTlsFallbackEmail(null, "94a990cf79e4", "http://localhost:8787", "t");
    expect(email.subject).toContain("94a990cf79e4");
    expect(email.headers).toEqual({});
  });
});
