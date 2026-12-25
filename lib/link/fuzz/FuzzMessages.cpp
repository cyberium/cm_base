// SPDX-License-Identifier: MIT
// Decodes the input as one of the payloads (chosen by the first byte), or as an invitation line, a fingerprint or free
// text to sanitise.
// Whatever the bytes:
//   - no read out of bounds (AddressSanitizer), no undefined behaviour (UBSan);
//   - what decodes is canonical: encoding it again gives exactly the input, and decoding that gives the same value.
#include <cm/link/Registry.h>
#include <cm/link/Invitation.h>
#include <cm/link/Keys.h>
#include <cm/link/Text.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace
{

using Check = void (*)(std::span<const std::uint8_t>);

template <class T>
void check_payload(std::span<const std::uint8_t> payload)
{
    auto const decoded = cm::link::decode<T>(payload);
    if (!decoded)
        return;
    auto const encoded = cm::link::encode(*decoded);
    if (!encoded || !std::equal(encoded->begin(), encoded->end(), payload.begin(), payload.end()))
        __builtin_trap();
    auto const again = cm::link::decode<T>(*encoded);
    if (!again || !(*again == *decoded))
        __builtin_trap();
}

void check_invitation(std::span<const std::uint8_t> payload)
{
    std::string_view const line{reinterpret_cast<const char*>(payload.data()), payload.size()};
    auto const invitation = cm::link::Invitation::parse(line);
    if (!invitation)
        return;
    auto const text = invitation->to_string();
    if (!text || *text != line)
        __builtin_trap();
}

void check_fingerprint(std::span<const std::uint8_t> payload)
{
    std::string_view const text{reinterpret_cast<const char*>(payload.data()), payload.size()};
    auto const fingerprint = cm::link::Fingerprint::parse(text);
    if (fingerprint && fingerprint->to_string() != text)
        __builtin_trap();
}

// Sanitised text is always valid, within its limit, and valid text within the limit comes back unchanged.
void check_text(std::span<const std::uint8_t> payload)
{
    std::string_view const text{reinterpret_cast<const char*>(payload.data()), payload.size()};
    std::size_t const limit = payload.empty() ? 0 : payload[0] % 64;
    auto const clean = cm::link::sanitize_text(text, limit);
    if (!cm::link::is_valid_text(clean) || clean.size() > limit)
        __builtin_trap();
    if (cm::link::is_valid_text(text) && text.size() <= limit && clean != text)
        __builtin_trap();
}

template <class... T>
constexpr auto checks_of(cm::link::TypeList<T...>)
{
    return std::array<Check, sizeof...(T) + 3>{&check_payload<T>..., &check_invitation, &check_fingerprint,
                                               &check_text};
}

constexpr auto checks = checks_of(cm::link::AllPayloads{});

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static_assert(checks.size() <= 256, "one byte selects the check");
    if (size == 0)
        return 0;
    checks[data[0] % checks.size()](std::span<const std::uint8_t>{data + 1, size - 1});
    return 0;
}
