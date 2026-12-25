// SPDX-License-Identifier: MIT
// Who may connect: the server side of a link asks its Authority.
//
// cm_auth implements Authority over its database (pinned keys, hashed invitation tokens, IP bans); cm_node uses
// MemoryAuthority for its modules (one-time tokens handed over at launch, keys forgotten on restart). The server
// calls the Authority on the connection's strand: an implementation shared by several connections must be thread
// safe when the io_context runs on several threads.
//
// Tokens are never stored in clear: hash_token() gives the digest to keep, and a token is burnt on first use.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/link/Error.h>
#include <cm/link/Keys.h>
#include <cm/link/Messages.h>

#include <boost/asio/ip/address.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cm::link
{

struct Peer
{
    std::uint64_t id = 0;
    PeerRole role = PeerRole::game;
    std::string name;
    Fingerprint key;
};

// Why the server turned a connection away (reported to Authority::refused; the peer only sees a generic code).
enum class Refusal : std::uint8_t
{
    tls_failed,       // TLS handshake failed: the client did not trust our key, not TLS 1.3, garbage...
    unknown_key,      // a key nobody pinned, and no token in Hello: answered `unavailable`, never a ban
    unknown_token,    // a token nobody issued
    expired_token,    // a token past its validity
    used_token,       // a token already burnt
    bad_handshake,    // malformed or unexpected message, or connection dropped, before Welcome
    version_mismatch, // the client speaks another protocol version (checked before the key and the token)
    timeout,          // handshake not finished in time
};

[[nodiscard]] std::string_view to_string(Refusal refusal) noexcept;

class Authority
{
public:
    virtual ~Authority() = default;

    // Before TLS. False drops the connection at once (e.g. a banned address).
    virtual bool admit(const boost::asio::ip::address& from)
    {
        (void)from;
        return true;
    }

    // The peer whose key has this fingerprint, if it is pinned.
    virtual std::optional<Peer> find(const Fingerprint& key) = 0;

    // Enrolment of an unknown key: checks the token and burns it, then pins `key`. Must be atomic: a token is
    // accepted once, even by concurrent connections.
    virtual cm::expected<Peer, Refusal> enrol(std::string_view token, const Fingerprint& key, std::string_view name) = 0;

    // What the server really calls: the same three questions, answered at once by the functions above, or later by an
    // implementation that reads a database. `done` is called once, from any thread; not calling it (the program stops)
    // only lets the connection run out of its handshake's time. What `token` and `name` view lives during the call only.
    virtual void ask_admit(const boost::asio::ip::address& from, std::function<void(bool)> done) { done(admit(from)); }
    virtual void ask_find(const Fingerprint& key, std::function<void(std::optional<Peer>)> done) { done(find(key)); }
    virtual void ask_enrol(std::string_view token, const Fingerprint& key, std::string_view name,
                           std::function<void(cm::expected<Peer, Refusal>)> done)
    {
        done(enrol(token, key, name));
    }

    // Every connection turned away, with the reason: for logs and IP bans (e.g. 3 refusals → banned for 1 h).
    // `detail` says more when there is more to say (a version mismatch: both versions and the peer's program).
    // Never count unknown_key (the peer got `unavailable` and retries: its key may not be registered yet) nor
    // version_mismatch (an installation to update) towards a ban.
    virtual void refused(const boost::asio::ip::address& from, Refusal reason, std::string_view detail)
    {
        (void)from;
        (void)reason;
        (void)detail;
    }
};

// The digest under which a token is stored.
[[nodiscard]] Sha256 hash_token(std::string_view token) noexcept;

// A new token: 16 random bytes (128 bits) as 22 characters of base64url.
[[nodiscard]] cm::expected<std::string, Error> new_token();

// One-time tokens in memory, stored hashed, burnt on use, with an expiry.
class TokenStore
{
public:
    using Clock = std::chrono::steady_clock;

    [[nodiscard]] cm::expected<std::string, Error> issue(PeerRole role, Clock::time_point expires);
    // The role the token was issued for, once; then used_token. Expired tokens are refused and dropped.
    [[nodiscard]] cm::expected<PeerRole, Refusal> redeem(std::string_view token, Clock::time_point now);
    // Forgets expired tokens.
    void purge(Clock::time_point now);
    [[nodiscard]] std::size_t size() const;

private:
    struct Entry
    {
        PeerRole role = PeerRole::game;
        Clock::time_point expires;
        bool used = false;
    };

    mutable std::mutex m_mutex;
    std::map<Sha256, Entry> m_entries;
};

// An Authority in memory: pinned keys and one-time tokens. Thread safe. Used by cm_node for its modules, and by
// tests. The clock is injectable, to test expiry.
class MemoryAuthority : public Authority
{
public:
    using Clock = TokenStore::Clock;

    explicit MemoryAuthority(std::function<Clock::time_point()> now = &Clock::now);

    // A one-time token for a peer of `role`, valid for `ttl`.
    [[nodiscard]] cm::expected<std::string, Error> invite(PeerRole role,
                                                          std::chrono::seconds ttl = std::chrono::hours{1});
    // Trusts a key directly (e.g. cm_auth trusting a module key reported by its node).
    Peer pin(const Fingerprint& key, PeerRole role, std::string name);
    bool revoke(const Fingerprint& key);
    [[nodiscard]] std::vector<Refusal> refusals() const;
    [[nodiscard]] std::vector<std::string> refusal_details() const; // the `detail` of each refusal, in order

    std::optional<Peer> find(const Fingerprint& key) override;
    cm::expected<Peer, Refusal> enrol(std::string_view token, const Fingerprint& key, std::string_view name) override;
    void refused(const boost::asio::ip::address& from, Refusal reason, std::string_view detail) override;

private:
    std::function<Clock::time_point()> m_now;
    TokenStore m_tokens;
    mutable std::mutex m_mutex;
    std::map<Fingerprint, Peer> m_peers;
    std::uint64_t m_next_id = 1;
    std::vector<Refusal> m_refusals;
    std::vector<std::string> m_refusal_details;
};

} // namespace cm::link
