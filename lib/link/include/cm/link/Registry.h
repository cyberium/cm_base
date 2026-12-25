// SPDX-License-Identifier: MIT
// The registration list: every family of messages of the link, one entry each.
//
// A family is a header (msg/<Family>.h) and a TypeList of its payload types: messages,
// their replies, and the records they carry. Adding a family = its header, plus its include and its list below;
// nothing else changes. From this one list come:
//   - AllPayloads: every payload type, walked by the round-trip tests and the fuzzer;
//   - registered_messages: every message (a payload with an opcode), sorted by opcode, with its name, class and
//     priority; checked at compile time: no opcode twice, no message without a class (R1);
//   - to_string(Opcode) and find_message(), for logs and diagnostics.
#pragma once

#include <cm/link/Message.h>
#include <cm/link/Messages.h>
#include <cm/link/msg/Account.h>
#include <cm/link/msg/Control.h>
#include <cm/link/msg/Realm.h>
#include <cm/link/msg/Session.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace cm::link
{

// ---- The registration list ----
using Families = TypeList<msg::ControlFamily, // 0x00xx: the link itself
                          msg::RealmFamily,   // 0x01xx: the realm of a game server
                          msg::SessionFamily, // 0x02xx, 0x03xx: game sessions, character counts
                          msg::AccountFamily, // 0x04xx: accounts
                          msg::BanFamily      // 0x05xx: bans
                          >;

namespace detail
{

template <class... Lists>
struct Flatten
{
    using type = TypeList<>;
};

template <class... A, class... Rest>
struct Flatten<TypeList<A...>, Rest...>
{
    using type = decltype(concat_lists(TypeList<A...>{}, typename Flatten<Rest...>::type{}));
};

template <class List>
struct FlattenFamilies;

template <class... F>
struct FlattenFamilies<TypeList<F...>>
{
    using type = typename Flatten<F...>::type;
};

} // namespace detail

// Every payload type of every family.
using AllPayloads = typename detail::FlattenFamilies<Families>::type;

// A registered message.
struct MessageInfo
{
    Opcode opcode{};
    std::string_view name;
    MessageClass message_class = MessageClass::control;
    Priority priority = Priority::p0;
    bool request = false; // a request (with a Reply), or a notification
};

namespace detail
{

template <class T>
constexpr void add_message(MessageInfo* table, std::size_t& count)
{
    if constexpr (HasOpcode<T>)
    {
        static_assert(Classified<T>, "every message declares its class (static constexpr MessageClass message_class)");
        table[count++] = MessageInfo{T::opcode, message_name<T>(), T::message_class, priority_of<T>(), Request<T>};
    }
}

template <class... T>
constexpr auto message_table(TypeList<T...>)
{
    constexpr std::size_t size = (std::size_t{0} + ... + (HasOpcode<T> ? std::size_t{1} : std::size_t{0}));
    std::array<MessageInfo, size> table{};
    std::size_t count = 0;
    (add_message<T>(table.data(), count), ...);
    std::ranges::sort(table, {}, &MessageInfo::opcode);
    return table;
}

} // namespace detail

// Every registered message, sorted by opcode.
inline constexpr auto registered_messages = detail::message_table(AllPayloads{});

static_assert(std::ranges::adjacent_find(registered_messages, {}, &MessageInfo::opcode) ==
                  registered_messages.end(),
              "two registered messages share an opcode");
static_assert(std::ranges::none_of(registered_messages,
                                   [](const MessageInfo& info) { return raw(info.opcode) == 0; }),
              "opcode 0 is reserved");

// The registered message with this opcode, or null.
[[nodiscard]] constexpr const MessageInfo* find_message(Opcode opcode) noexcept
{
    auto const it = std::ranges::lower_bound(registered_messages, opcode, {}, &MessageInfo::opcode);
    return it != registered_messages.end() && it->opcode == opcode ? &*it : nullptr;
}

} // namespace cm::link
