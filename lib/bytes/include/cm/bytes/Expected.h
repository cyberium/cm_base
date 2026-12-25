// SPDX-License-Identifier: MIT
// cm::expected / cm::unexpected: std::expected in C++23, a small compatible subset in C++20.
//
// Code compiled into the CMaNGOS cores stays C++20, which has no std::expected. This header lets the same code use
// the same spelling in both modes. Only the subset below is provided; stay within it in shared code.
#pragma once

#include <version>

#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L

#include <expected>

namespace cm
{
using std::expected;
using std::unexpected;
} // namespace cm

#else

#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace cm
{

template <class E>
class unexpected
{
public:
    constexpr explicit unexpected(E error) noexcept(std::is_nothrow_move_constructible_v<E>)
        : m_error(std::move(error))
    {
    }

    [[nodiscard]] constexpr const E& error() const& noexcept { return m_error; }
    [[nodiscard]] constexpr E& error() & noexcept { return m_error; }
    [[nodiscard]] constexpr E&& error() && noexcept { return std::move(m_error); }

private:
    E m_error;
};

template <class E>
unexpected(E) -> unexpected<E>;

namespace detail
{
template <class T>
inline constexpr bool is_unexpected = false;
template <class E>
inline constexpr bool is_unexpected<unexpected<E>> = true;
} // namespace detail

template <class T, class E>
class expected
{
public:
    using value_type = T;
    using error_type = E;

    constexpr expected()
        requires std::is_default_constructible_v<T>
        : m_storage(std::in_place_index<0>)
    {
    }

    template <class U = T>
        requires(std::is_constructible_v<T, U &&> && !std::is_same_v<std::remove_cvref_t<U>, expected> &&
                 !detail::is_unexpected<std::remove_cvref_t<U>>)
    constexpr expected(U&& value) : m_storage(std::in_place_index<0>, std::forward<U>(value))
    {
    }

    template <class G>
    constexpr expected(const unexpected<G>& error) : m_storage(std::in_place_index<1>, error.error())
    {
    }

    template <class G>
    constexpr expected(unexpected<G>&& error) : m_storage(std::in_place_index<1>, std::move(error).error())
    {
    }

    [[nodiscard]] constexpr bool has_value() const noexcept { return m_storage.index() == 0; }
    constexpr explicit operator bool() const noexcept { return has_value(); }

    // Precondition: has_value(). Like std::expected, calling these on an error is undefined.
    [[nodiscard]] constexpr T& operator*() & noexcept { return *std::get_if<0>(&m_storage); }
    [[nodiscard]] constexpr const T& operator*() const& noexcept { return *std::get_if<0>(&m_storage); }
    [[nodiscard]] constexpr T&& operator*() && noexcept { return std::move(*std::get_if<0>(&m_storage)); }
    [[nodiscard]] constexpr T* operator->() noexcept { return std::get_if<0>(&m_storage); }
    [[nodiscard]] constexpr const T* operator->() const noexcept { return std::get_if<0>(&m_storage); }

    // Precondition: !has_value().
    [[nodiscard]] constexpr E& error() & noexcept { return *std::get_if<1>(&m_storage); }
    [[nodiscard]] constexpr const E& error() const& noexcept { return *std::get_if<1>(&m_storage); }
    [[nodiscard]] constexpr E&& error() && noexcept { return std::move(*std::get_if<1>(&m_storage)); }

    // Throws when there is no value (std::bad_variant_access here, std::bad_expected_access in C++23): for the tests.
    [[nodiscard]] constexpr T& value() & { return std::get<0>(m_storage); }
    [[nodiscard]] constexpr const T& value() const& { return std::get<0>(m_storage); }
    [[nodiscard]] constexpr T&& value() && { return std::get<0>(std::move(m_storage)); }

    template <class U>
    [[nodiscard]] constexpr T value_or(U&& fallback) const&
    {
        return has_value() ? **this : static_cast<T>(std::forward<U>(fallback));
    }

private:
    std::variant<T, E> m_storage;
};

template <class E>
class expected<void, E>
{
public:
    using value_type = void;
    using error_type = E;

    constexpr expected() noexcept = default;

    template <class G>
    constexpr expected(const unexpected<G>& error) : m_error(error.error())
    {
    }

    template <class G>
    constexpr expected(unexpected<G>&& error) : m_error(std::move(error).error())
    {
    }

    [[nodiscard]] constexpr bool has_value() const noexcept { return !m_error.has_value(); }
    constexpr explicit operator bool() const noexcept { return has_value(); }

    // Precondition: !has_value().
    [[nodiscard]] constexpr E& error() & noexcept { return *m_error; }
    [[nodiscard]] constexpr const E& error() const& noexcept { return *m_error; }
    [[nodiscard]] constexpr E&& error() && noexcept { return std::move(*m_error); }

private:
    std::optional<E> m_error;
};

} // namespace cm

#endif
