// SPDX-License-Identifier: MIT
#include <cm/link/Authority.h>

namespace cm::link
{

Sha256 hash_token(std::string_view token) noexcept
{
    return sha256(token);
}

cm::expected<std::string, Error> new_token()
{
    auto bytes = random_bytes(16);
    if (!bytes)
        return cm::unexpected(std::move(bytes).error());
    return base64url_encode(*bytes);
}

// ---- TokenStore ----

cm::expected<std::string, Error> TokenStore::issue(PeerRole role, Clock::time_point expires)
{
    auto token = new_token();
    if (!token)
        return token;
    std::lock_guard const lock{m_mutex};
    m_entries[hash_token(*token)] = Entry{role, expires, false};
    return token;
}

cm::expected<PeerRole, Refusal> TokenStore::redeem(std::string_view token, Clock::time_point now)
{
    std::lock_guard const lock{m_mutex};
    auto const it = m_entries.find(hash_token(token));
    if (it == m_entries.end())
        return cm::unexpected(Refusal::unknown_token);
    if (it->second.expires <= now)
    {
        m_entries.erase(it);
        return cm::unexpected(Refusal::expired_token);
    }
    if (it->second.used)
        return cm::unexpected(Refusal::used_token);
    it->second.used = true; // kept until it expires, to tell "used" from "unknown" in the logs
    return it->second.role;
}

void TokenStore::purge(Clock::time_point now)
{
    std::lock_guard const lock{m_mutex};
    for (auto it = m_entries.begin(); it != m_entries.end();)
        it = it->second.expires <= now ? m_entries.erase(it) : std::next(it);
}

std::size_t TokenStore::size() const
{
    std::lock_guard const lock{m_mutex};
    return m_entries.size();
}

// ---- MemoryAuthority ----

MemoryAuthority::MemoryAuthority(std::function<Clock::time_point()> now) : m_now(std::move(now))
{
}

cm::expected<std::string, Error> MemoryAuthority::invite(PeerRole role, std::chrono::seconds ttl)
{
    auto const now = m_now();
    m_tokens.purge(now);
    return m_tokens.issue(role, now + ttl);
}

Peer MemoryAuthority::pin(const Fingerprint& key, PeerRole role, std::string name)
{
    std::lock_guard const lock{m_mutex};
    auto& peer = m_peers[key];
    if (peer.id == 0)
        peer.id = m_next_id++;
    peer.role = role;
    peer.name = std::move(name);
    peer.key = key;
    return peer;
}

bool MemoryAuthority::revoke(const Fingerprint& key)
{
    std::lock_guard const lock{m_mutex};
    return m_peers.erase(key) != 0;
}

std::vector<std::string> MemoryAuthority::refusal_details() const
{
    std::lock_guard const lock{m_mutex};
    return m_refusal_details;
}

std::vector<Refusal> MemoryAuthority::refusals() const
{
    std::lock_guard const lock{m_mutex};
    return m_refusals;
}

std::optional<Peer> MemoryAuthority::find(const Fingerprint& key)
{
    std::lock_guard const lock{m_mutex};
    auto const it = m_peers.find(key);
    if (it == m_peers.end())
        return std::nullopt;
    return it->second;
}

cm::expected<Peer, Refusal> MemoryAuthority::enrol(std::string_view token, const Fingerprint& key,
                                                   std::string_view name)
{
    // One lock around redeem and pin: a token and a key are consumed together.
    std::lock_guard const lock{m_mutex};
    auto const role = m_tokens.redeem(token, m_now());
    if (!role)
        return cm::unexpected(role.error());
    auto& peer = m_peers[key];
    peer.id = m_next_id++;
    peer.role = *role;
    peer.name = std::string{name};
    peer.key = key;
    return peer;
}

void MemoryAuthority::refused(const boost::asio::ip::address&, Refusal reason, std::string_view detail)
{
    std::lock_guard const lock{m_mutex};
    m_refusals.push_back(reason);
    m_refusal_details.emplace_back(detail);
}

} // namespace cm::link
