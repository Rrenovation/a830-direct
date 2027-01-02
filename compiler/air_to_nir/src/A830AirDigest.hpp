/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef A830_AIR_DIGEST_HPP
#define A830_AIR_DIGEST_HPP

#include <stddef.h>
#include <stdint.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#endif

namespace a830_air {

/* Hardware-accelerated SHA-256 on Darwin (CommonCrypto in libSystem, zero extra link libs).
 * Returns false on non-Apple hosts so callers seamlessly fall back to built-in pure C++ SHA-256
 * with zero OpenSSL dependency. */
inline bool digest(const uint8_t *prefix, size_t prefixSize,
                   const uint8_t *payload, size_t payloadSize,
                   uint8_t result[32])
{
    if ((!prefix && prefixSize) || (!payload && payloadSize) || !result)
        return false;
#ifdef __APPLE__
    CC_SHA256_CTX context{};
    auto append = [&](const uint8_t *data, size_t length) {
        while (length) {
            const CC_LONG bytes =
                length > UINT32_MAX ? UINT32_MAX : static_cast<CC_LONG>(length);
            if (!CC_SHA256_Update(&context, data, bytes))
                return false;
            data += bytes;
            length -= bytes;
        }
        return true;
    };
    return CC_SHA256_Init(&context) &&
           append(prefix, prefixSize) &&
           append(payload, payloadSize) &&
           CC_SHA256_Final(result, &context);
#else
    (void)prefix;
    (void)prefixSize;
    (void)payload;
    (void)payloadSize;
    (void)result;
    return false;
#endif
}

} // namespace a830_air

#endif /* A830_AIR_DIGEST_HPP */
