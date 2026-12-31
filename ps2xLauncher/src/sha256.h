#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace launcher
{
    using Digest = std::array<uint8_t, 32>;

    inline Digest sha256(const void *data, size_t size)
    {
        Digest digest{};
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0u, static_cast<PUCHAR>(const_cast<void *>(data)), static_cast<ULONG>(size), digest.data(), static_cast<ULONG>(digest.size()));
        return digest;
    }

    inline std::string hexOf(const Digest &digest)
    {
        std::string text;
        for (const uint8_t byte : digest)
        {
            text += "0123456789abcdef"[byte >> 4];
            text += "0123456789abcdef"[byte & 15];
        }
        return text;
    }
}
