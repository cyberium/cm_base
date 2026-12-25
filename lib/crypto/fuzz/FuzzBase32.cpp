// SPDX-License-Identifier: MIT
// Base32 decoding and TOTP on any text: no crash, no read out of bounds, codes always within their digit count.
#include <cm/crypto/Totp.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    std::string_view const text{reinterpret_cast<const char*>(data), size};
    auto const key = cm::crypto::base32_decode(text);
    if (!key)
        return 0;
    if (key->size() > size)
        __builtin_trap(); // base32 never decodes to more bytes than characters
    // Encoding what was decoded gives it back.
    auto const again = cm::crypto::base32_decode(cm::crypto::base32_encode(*key));
    if (!again || *again != *key)
        __builtin_trap();
    auto const code = cm::crypto::totp(*key, static_cast<std::int64_t>(size) * 1000003, 30, 6);
    if (code && *code >= 1000000)
        __builtin_trap();
    return 0;
}
