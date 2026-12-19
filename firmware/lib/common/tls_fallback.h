#ifndef TLS_FALLBACK_H
#define TLS_FALLBACK_H

#include <stdint.h>

/**
 * When a claimed frame may stop validating the server's TLS certificate.
 *
 * Since 0.5.8 every HTTPS request validates the chain against the embedded
 * root bundle (device_app.h's beginRequest()/caBundle()). If the chain the
 * server serves ever ends at an issuer the bundle lacks (Cloudflare switches
 * CA, a cross-sign changes), every request would fail - and a frame that can't
 * check in can't be updated, so only USB would recover it. So:
 *
 * - Only certificate failures count (mbedtls X509 errors from the handshake),
 *   not a WiFi/DNS outage or a timeout, which say nothing about the chain.
 * - The clock is time *slept* since the first failing wake (RTC memory carries
 *   each sleep's length; a wake after a power loss adds nothing), not wall
 *   time - a frame that can't reach the server has no clock.
 * - It must have lasted FALLBACK_AFTER_SECONDS over at least
 *   FALLBACK_MIN_FAILURES wakes, and the frame must already be claimed: the
 *   check matters most when the device secret is sent (claiming) and the first
 *   key report. After that, responses are HMAC-signed with the device secret,
 *   firmware is ECDSA-signed and photos are end-to-end encrypted, so unverified
 *   TLS exposes only request metadata - as long as nothing acts on an unsigned
 *   answer: syncRemoteConfigAndTime() never counts a 401 or unsigned config
 *   toward the "removed from account" reset while unverified (anyone on the
 *   path could otherwise send the frame back to config mode, secret and all).
 * - Every wake still tries a verified connection first and only retries
 *   unverified after a certificate failure, so frames heal by themselves once
 *   the chain (or a bundle update, which still installs - it's signed) fixes it.
 * - The fallback /device_config carries X-TLS-Fallback: 1, so the owner and
 *   /admin know.
 */
namespace TlsFallback {

constexpr uint32_t FALLBACK_AFTER_SECONDS = 3u * 24u * 3600u;
constexpr uint16_t FALLBACK_MIN_FAILURES = 3;

/** mbedtls's X509 error range (MBEDTLS_ERR_X509_FEATURE_UNAVAILABLE -0x2080
 *  .. MBEDTLS_ERR_X509_FATAL_ERROR -0x3000): what a handshake returns when the
 *  chain or hostname doesn't verify (the bundle callback returns FATAL_ERROR,
 *  a hostname mismatch CERT_VERIFY_FAILED -0x2700). */
inline bool isCertificateError(int mbedtlsError) {
    return mbedtlsError <= -0x2080 && mbedtlsError >= -0x3000;
}

inline bool mayFallBack(bool registered, uint16_t failures, uint32_t failingSeconds) {
    return registered && failures >= FALLBACK_MIN_FAILURES && failingSeconds >= FALLBACK_AFTER_SECONDS;
}

}  // namespace TlsFallback

#endif  // TLS_FALLBACK_H
