#pragma once
#include "ecp.h"
#include <vector>

// The one mbedtls ECDSA call device_app.h makes (verifying an OTA release
// signature against the compiled-in public key), via Security.framework -
// CommonCrypto has no EC API on this SDK. Verifies for real (so a bad
// signature fails in the simulator exactly as on hardware).

namespace sim_ecdsa_detail {
// One DER INTEGER from a big-endian unsigned value: strip leading zeros, then
// prepend 0x00 if the top bit is set (DER integers are signed).
inline void appendDerInteger(std::vector<uint8_t>& out, const std::vector<uint8_t>& be) {
    size_t i = 0;
    while (i + 1 < be.size() && be[i] == 0) i++;
    std::vector<uint8_t> v(be.begin() + i, be.end());
    if (v[0] & 0x80) v.insert(v.begin(), 0x00);
    out.push_back(0x02);
    out.push_back((uint8_t)v.size());
    out.insert(out.end(), v.begin(), v.end());
}
}  // namespace sim_ecdsa_detail

/** Same contract as mbedtls_ecdsa_verify(): 0 on a valid signature. `r`/`s` hold
 *  the big-endian components set via mbedtls_mpi_read_binary(). */
inline int mbedtls_ecdsa_verify(mbedtls_ecp_group* grp, const unsigned char* buf, size_t blen,
                                const mbedtls_ecp_point* Q, const mbedtls_mpi* r, const mbedtls_mpi* s) {
    if (grp->id != MBEDTLS_ECP_DP_SECP256R1 || !Q->valid || blen != 32) return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    std::vector<uint8_t> body;
    sim_ecdsa_detail::appendDerInteger(body, r->blob);
    sim_ecdsa_detail::appendDerInteger(body, s->blob);
    std::vector<uint8_t> der = {0x30, (uint8_t)body.size()};
    der.insert(der.end(), body.begin(), body.end());

    SecKeyRef pub = sim_ecdh_detail::createPublicKeyFromPoint(Q->bytes);
    if (!pub) return MBEDTLS_ERR_ECP_BAD_INPUT_DATA;
    CFDataRef digest = CFDataCreate(nullptr, buf, (CFIndex)blen);
    CFDataRef sig = CFDataCreate(nullptr, der.data(), (CFIndex)der.size());
    CFErrorRef error = nullptr;
    bool ok = SecKeyVerifySignature(pub, kSecKeyAlgorithmECDSASignatureDigestX962SHA256, digest, sig, &error);
    if (error) CFRelease(error);
    CFRelease(sig);
    CFRelease(digest);
    CFRelease(pub);
    return ok ? 0 : MBEDTLS_ERR_ECP_VERIFY_FAILED;
}
