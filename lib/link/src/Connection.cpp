// SPDX-License-Identifier: MIT
#include <cm/link/Connection.h>

#include <cm/net/ServerPort.h>

#include <boost/asio/connect.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/verify_context.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/write.hpp>

#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <exception>
#include <limits>

namespace cm::link
{

namespace asio = boost::asio;
using tcp = asio::ip::tcp;
using std::chrono::microseconds;
using std::chrono::milliseconds;

namespace
{

// Frames are concatenated into one TLS write while they fit in this many bytes (a single larger frame, a full chunk,
// goes alone).
constexpr std::size_t batch_bytes = 64 * 1024;

// What a heartbeat costs in its queue: its frame, payload included (u64, u64, u32).
constexpr std::size_t heartbeat_cost = frame_header_size + 20;

// Our clock as heartbeats announce it: Unix time in µs.
std::uint64_t wall_us()
{
    auto const now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<microseconds>(now).count());
}

std::int64_t to_us(std::chrono::steady_clock::duration duration)
{
    return std::chrono::duration_cast<microseconds>(duration).count();
}

Timing sane(Timing timing)
{
    timing.handshake_timeout = std::max(timing.handshake_timeout, milliseconds{10});
    timing.heartbeat_interval = std::clamp(timing.heartbeat_interval, milliseconds{10}, milliseconds{60'000});
    timing.missed_heartbeats = std::max<std::uint32_t>(timing.missed_heartbeats, 2);
    timing.request_timeout = std::max(timing.request_timeout, milliseconds{1});
    timing.linger = std::max(timing.linger, milliseconds{0});
    return timing;
}

// Free text for an error or Goodbye message: UTF-8 without NUL, within the limit.
std::string clip(std::string_view text)
{
    return sanitize_text(text, limits::text);
}

std::string or_unknown(std::string_view software)
{
    return software.empty() ? std::string{"the peer"} : std::string{software};
}

std::string to_text(VersionRange range)
{
    return range.oldest == range.newest ? std::to_string(range.newest)
                                        : std::to_string(range.oldest) + " to " + std::to_string(range.newest);
}

// Why two programs without a common version cannot talk: what each speaks, and the one to update (the older).
std::string version_mismatch_text(VersionRange server, std::string_view server_software, VersionRange client,
                                  std::string_view client_software)
{
    auto const& older = client.newest < server.oldest ? client_software : server_software;
    return or_unknown(server_software) + " speaks protocol " + to_text(server) + ", " + or_unknown(client_software) +
           " speaks " + to_text(client) + ": update " + or_unknown(older);
}

std::string describe(const boost::system::error_code& error)
{
    if (error == asio::error::eof || error == asio::ssl::error::stream_truncated)
        return "closed by the peer";
    return error.message();
}

std::string name_of(std::uint16_t opcode)
{
    auto const known = to_string(static_cast<Opcode>(opcode));
    return known == "unknown" ? "opcode " + std::to_string(opcode) : std::string{known};
}

// Why a frame is refused for its priority.
std::string wrong_priority(const Frame& frame, Priority expected)
{
    return name_of(frame.opcode) + (frame.is_reply() ? " reply" : "") + " at " +
           std::string{to_string(frame.priority())} + ", its type travels at " + std::string{to_string(expected)};
}

} // namespace

// ---- Admission ----

AdmissionGate::AdmissionGate(Admission settings, std::function<Clock::time_point()> now)
    : m_settings(settings), m_now(std::move(now))
{
    m_tokens = static_cast<double>(std::max<std::uint32_t>(m_settings.burst, 1));
    m_last = m_next_slot = m_now();
}

std::optional<milliseconds> AdmissionGate::admit()
{
    if (m_settings.per_second == 0)
        return std::nullopt;
    std::lock_guard lock{m_mutex};
    auto const now = m_now();
    auto const rate = static_cast<double>(m_settings.per_second);
    auto const burst = static_cast<double>(std::max<std::uint32_t>(m_settings.burst, 1));
    auto const elapsed = std::chrono::duration<double>(now - m_last).count();
    m_tokens = std::min(burst, m_tokens + std::max(elapsed, 0.0) * rate);
    m_last = now;
    if (m_tokens >= 1.0)
    {
        m_tokens -= 1.0;
        return std::nullopt;
    }
    // Full: this client gets the next free slot, one interval after the previous refused one.
    auto const interval = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate));
    auto const slot = std::max(m_next_slot, now + interval);
    m_next_slot = slot + interval;
    auto const wait = std::chrono::ceil<milliseconds>(slot - now);
    return std::clamp(wait, milliseconds{1}, std::max(m_settings.max_delay, milliseconds{1}));
}

// ---- Construction ----

Connection::Connection(Side side, tcp::socket socket, TlsContext tls, std::string software, Timing timing,
                       Limits limits)
    : m_side(side), m_tls(std::move(tls)), m_stream(std::move(socket), *m_tls), m_resolver(m_stream.get_executor()),
      m_deadline(m_stream.get_executor()), m_ticker(m_stream.get_executor()), m_abort_at(m_stream.get_executor()),
      m_software(std::move(software)),
      m_timing(sane(timing)), m_limits(limits), m_assembler(limits.max_message)
{
}

Connection::~Connection() = default;

// ---- Client ----

void Connection::connect(const asio::any_io_executor& executor, const TlsContext& tls, ClientOptions options,
                         ConnectHandler handler)
{
    auto fail = [&](Error error) {
        asio::post(executor, [handler = std::move(handler), error = std::move(error)]() mutable {
            handler(cm::unexpected(std::move(error)));
        });
    };
    if (!tls || options.host.empty() || options.port == 0)
        return fail(Error{Errc::invalid_argument, "connect: a TLS context, a host and a port are required"});
    std::shared_ptr<Connection> connection;
    try
    {
        auto const timing = options.timing;
        Limits const limits{options.send, options.max_backlog, options.max_message};
        connection.reset(new Connection(Side::client, tcp::socket{asio::make_strand(executor)}, tls, options.software,
                                        timing, limits));
    }
    catch (const std::exception& e)
    {
        return fail(Error{Errc::internal, e.what()});
    }
    connection->start_client(std::move(options), std::move(handler));
}

void Connection::start_client(ClientOptions options, ConnectHandler handler)
{
    post([self = shared_from_this(), options = std::move(options), handler = std::move(handler)]() mutable {
        self->m_client = std::move(options);
        self->m_connect_handler = std::move(handler);
        self->arm_handshake_deadline();
        self->m_resolver.async_resolve(
            self->m_client.host, std::to_string(self->m_client.port),
            [self](const boost::system::error_code& error, const tcp::resolver::results_type& results) {
                self->on_resolved(error, results);
            });
    });
}

void Connection::on_resolved(const boost::system::error_code& error, const tcp::resolver::results_type& results)
{
    if (m_state != State::starting)
        return;
    if (error)
        return finish(Error{Errc::connect_failed, "resolving " + m_client.host + ": " + error.message()});
    asio::async_connect(m_stream.lowest_layer(), results,
                        [self = shared_from_this()](const boost::system::error_code& e, const tcp::endpoint& endpoint) {
                            self->on_connected(e, endpoint);
                        });
}

void Connection::on_connected(const boost::system::error_code& error, const tcp::endpoint& endpoint)
{
    if (m_state != State::starting)
        return;
    if (error)
        return finish(Error{Errc::connect_failed,
                            "connecting to " + m_client.host + ":" + std::to_string(m_client.port) + ": " +
                                error.message()});
    m_remote = endpoint;
    boost::system::error_code ignored;
    m_stream.lowest_layer().set_option(tcp::no_delay{true}, ignored);

    // The pin: at depth 0 (the key that signs the TLS handshake), only the expected fingerprint passes.
    boost::system::error_code error_code;
    m_stream.set_verify_callback(
        [this](bool, asio::ssl::verify_context& context) {
            X509_STORE_CTX* store = context.native_handle();
            if (X509_STORE_CTX_get_error_depth(store) != 0)
                return true;
            auto const key = Fingerprint::of_certificate(X509_STORE_CTX_get_current_cert(store));
            if (key && *key == m_client.server_key)
                return true;
            m_key_mismatch = true;
            return false;
        },
        error_code);
    if (error_code)
        return finish(Error{Errc::tls_failed, error_code.message()});
    m_stream.async_handshake(asio::ssl::stream_base::client,
                             [self = shared_from_this()](const boost::system::error_code& e) { self->on_client_tls(e); });
}

void Connection::on_client_tls(const boost::system::error_code& error)
{
    if (m_state != State::starting)
        return;
    if (error && m_key_mismatch)
        return finish(Error{Errc::key_mismatch, "the server's key is not " + m_client.server_key.to_string()});
    if (error)
        return finish(Error{Errc::tls_failed, error.message()});
    auto const key = peer_fingerprint(m_stream.native_handle());
    if (!key || *key != m_client.server_key)
        return finish(Error{Errc::key_mismatch, "the server's key is not " + m_client.server_key.to_string()});
    m_peer.key = *key;
    m_state = State::handshake;
    start_reading();
    send_hello();
}

void Connection::send_hello()
{
    msg::Hello hello;
    hello.version = m_client.versions.newest;
    hello.oldest_version = m_client.versions.oldest;
    hello.software = m_software;
    if (!m_client.enrol_token.empty())
    {
        hello.token = m_client.enrol_token;
        hello.name = m_client.name;
    }
    auto payload = encode(hello);
    if (!payload)
        return finish(Error{Errc::invalid_argument,
                            "Hello cannot be encoded: " + std::string{to_string(payload.error())}});
    // Read as a frame, not as a Welcome: a server of another version is told apart by the frozen start of its reply.
    auto const cost = payload->size() + frame_header_size;
    (void)reserve(priority_of<msg::Hello>(), cost, false);
    // Kept in m_pending until the reply: a weak_ptr, or the connection would keep itself alive if its io_context
    // stopped during the handshake (Connection.h, request()).
    send_request(raw(Opcode::hello), priority_of<msg::Hello>(), std::move(*payload), m_timing.handshake_timeout,
                 [weak = weak_from_this()](cm::expected<Frame, Error> result) {
                     if (auto const self = weak.lock())
                         self->on_welcome(std::move(result));
                 },
                 cost);
}

void Connection::on_welcome(cm::expected<Frame, Error> result)
{
    if (m_state != State::handshake)
        return;
    if (!result)
        return finish(std::move(result).error());
    auto const server = m_client.host + ":" + std::to_string(m_client.port);
    if (result->is_error())
    {
        auto error = decode<msg::Error>(result->payload);
        if (!error)
            return finish(Error{Errc::malformed, server + " sent an unreadable error (another protocol version?)"});
        if (error->code == Errc::version_mismatch)
            return finish(Error{Errc::version_mismatch, server + " refused us: " + error->message});
        if (error->code == Errc::malformed)
            error->message += " (a server of another protocol version?)";
        return finish(Error{error->code, server + ": " + error->message, milliseconds{error->retry_after_ms}});
    }
    // The version first, from the frozen start of Welcome.
    auto const greeting = decode_prefix<msg::Greeting>(result->payload);
    if (!greeting)
        return finish(Error{Errc::protocol, server + " sent an unreadable Welcome"});
    if (greeting->version < m_client.versions.oldest || greeting->version > m_client.versions.newest)
        return finish(Error{Errc::version_mismatch,
                            server + ": " + version_mismatch_text({greeting->version, greeting->version},
                                                                  greeting->software, m_client.versions, m_software)});
    m_version = greeting->version;
    auto welcome = decode<msg::Welcome>(result->payload, m_version);
    if (!welcome)
        return finish(Error{Errc::malformed, server + " sent a malformed Welcome: " +
                                                 std::string{to_string(welcome.error())}});
    if (m_client.server_role && welcome->server_role != *m_client.server_role)
        return finish(Error{Errc::protocol, server + " is a " + std::string{to_string(welcome->server_role)} +
                                                ", not a " + std::string{to_string(*m_client.server_role)}});
    if (m_client.role && welcome->client_role != *m_client.role)
        return finish(Error{Errc::protocol, server + " knows this key as a " +
                                                std::string{to_string(welcome->client_role)} + ", not a " +
                                                std::string{to_string(*m_client.role)} +
                                                " (an invitation of the wrong kind?)"});
    m_peer.role = welcome->server_role;
    m_peer.name = std::move(welcome->server_name);
    m_peer_software = std::move(welcome->software);
    m_own_id = welcome->client_id;
    m_own_role = welcome->client_role;
    m_timing.heartbeat_interval =
        std::clamp(milliseconds{welcome->heartbeat_ms}, milliseconds{10}, milliseconds{60'000});
    open();
    auto handler = std::exchange(m_connect_handler, nullptr);
    if (handler)
        handler(shared_from_this());
}

// ---- Server ----

void Connection::start_server(std::shared_ptr<Authority> authority, std::shared_ptr<AdmissionGate> admission,
                              ServerOptions options, AcceptHandler handler)
{
    post([self = shared_from_this(), authority = std::move(authority), admission = std::move(admission),
          options = std::move(options), handler = std::move(handler)]() mutable {
        self->m_authority = std::move(authority);
        self->m_admission = std::move(admission);
        self->m_server = std::move(options);
        self->m_accept_handler = std::move(handler);
        self->m_decoder.set_max_payload(self->m_server.max_unauthenticated_payload);
        boost::system::error_code error;
        self->m_remote = self->m_stream.lowest_layer().remote_endpoint(error);
        if (error)
            return self->finish(Error{Errc::closed, error.message()});
        self->m_stream.lowest_layer().set_option(tcp::no_delay{true}, error);
        self->arm_handshake_deadline();
        self->m_stream.async_handshake(asio::ssl::stream_base::server,
                                       [self](const boost::system::error_code& e) { self->on_server_tls(e); });
    });
}

void Connection::on_server_tls(const boost::system::error_code& error)
{
    if (m_state != State::starting)
        return;
    if (error)
    {
        report(Refusal::tls_failed);
        return finish(Error{Errc::tls_failed, error.message()});
    }
    auto const key = peer_fingerprint(m_stream.native_handle());
    if (!key)
    {
        report(Refusal::tls_failed);
        return finish(key.error());
    }
    m_authority->ask_find(*key, [self = shared_from_this(), key = *key](std::optional<Peer> known) {
        asio::dispatch(self->m_stream.get_executor(),
                       [self, key, known = std::move(known)]() mutable { self->on_key(key, std::move(known)); });
    });
}

void Connection::on_key(const Fingerprint& key, std::optional<Peer> known)
{
    if (m_state != State::starting)
        return; // its time ran out meanwhile
    if (known)
    {
        m_peer = std::move(*known);
        m_authenticated = true;
    }
    m_peer.key = key;
    m_state = State::handshake;
    start_reading();
}

void Connection::server_handshake(Frame& frame)
{
    if (m_enrolling)
        return refuse(Refusal::bad_handshake, frame, Errc::protocol, "a message before Welcome");
    if (!frame.is_request() || frame.opcode != raw(Opcode::hello))
        return refuse(Refusal::bad_handshake, frame, Errc::protocol, "expected Hello");

    // Hello is the same in every version. The version comes before the key, the token or anything else.
    auto hello = decode<msg::Hello>(frame.payload);
    if (!hello)
        return refuse(Refusal::bad_handshake, frame, Errc::malformed, std::string{to_string(hello.error())});
    if (frame.priority() != priority_of<msg::Hello>())
        return refuse(Refusal::bad_handshake, frame, Errc::protocol, wrong_priority(frame, priority_of<msg::Hello>()));
    if (hello->oldest_version > hello->version)
        return refuse(Refusal::bad_handshake, frame, Errc::malformed, "Hello: a reversed version range");
    if (hello->version < m_server.versions.oldest || hello->oldest_version > m_server.versions.newest)
        return refuse(Refusal::version_mismatch, frame, Errc::version_mismatch,
                      version_mismatch_text(m_server.versions, m_software, {hello->oldest_version, hello->version},
                                            hello->software));
    m_version = std::min(hello->version, m_server.versions.newest);

    // Progressive admission: before the key and the token (a token is not burnt by a client sent away), and never
    // counted as a refusal (no IP ban for coming back with everybody else).
    if (m_admission)
    {
        if (auto const wait = m_admission->admit())
        {
            send_error_reply(frame.request_id, frame.opcode, frame.priority(), Errc::unavailable,
                             "too many connections at once: retry in " + std::to_string(wait->count()) + " ms",
                             *wait);
            return close_gracefully(Error{Errc::unavailable, "admission: too many connections at once"});
        }
    }

    if (!m_authenticated) // a key already pinned has nothing to enrol: a token it sends is left unused
    {
        // An unknown key without a token is not refused for good: it may be a process that reached this service
        // before the peer registry did. `unavailable` with a delay, and the peer retries;
        // reported for the logs, never a reason for an IP ban (Authority::refused).
        if (hello->token.empty())
            return refuse(Refusal::unknown_key, frame, Errc::unavailable,
                          "unknown key: not registered yet, or join with an invitation first; retry later",
                          m_server.unknown_key_retry);
        m_enrolling = true;
        m_peer_software = std::move(hello->software);
        Frame request = frame;
        request.payload.clear();
        return m_authority->ask_enrol(hello->token, m_peer.key, hello->name,
            [self = shared_from_this(), request = std::move(request)](cm::expected<Peer, Refusal> peer) {
                asio::dispatch(self->m_stream.get_executor(), [self, request, peer = std::move(peer)]() mutable {
                    self->on_enrolled(request, std::move(peer));
                });
            });
    }
    m_peer_software = std::move(hello->software);
    accept(frame);
}

void Connection::on_enrolled(const Frame& hello, cm::expected<Peer, Refusal> peer)
{
    m_enrolling = false;
    if (m_state != State::handshake)
        return; // gone, or refused, meanwhile
    if (!peer)
        return refuse(peer.error(), hello, Errc::enrol_refused, "invalid, expired or already used token");
    auto const key = m_peer.key;
    m_peer = std::move(*peer);
    m_peer.key = key;
    m_authenticated = true;
    accept(hello);
}

void Connection::accept(const Frame& hello)
{
    msg::Welcome welcome;
    welcome.version = m_version;
    welcome.software = m_software;
    welcome.heartbeat_ms = static_cast<std::uint32_t>(m_timing.heartbeat_interval.count());
    welcome.server_role = m_server.role;
    welcome.server_name = m_server.name;
    welcome.client_id = m_peer.id;
    welcome.client_role = m_peer.role;
    send_reply(hello, welcome);
    if (m_state != State::handshake)
        return;
    open();
    auto handler = std::exchange(m_accept_handler, nullptr);
    if (handler)
        handler(shared_from_this());
}

Error Connection::not_supported(std::string_view message) const
{
    return Error{Errc::not_supported, std::string{message} + ": " + or_unknown(m_peer_software) +
                                          " speaks protocol " + std::to_string(m_version) + ", without it"};
}

void Connection::report(Refusal reason, std::string_view detail)
{
    if (m_refused || !m_authority)
        return;
    m_refused = true;
    m_authority->refused(m_remote.address(), reason, detail);
}

void Connection::refuse(Refusal reason, const Frame& frame, Errc code, std::string message, milliseconds retry_after)
{
    report(reason, message);
    if (frame.is_request())
        send_error_reply(frame.request_id, frame.opcode, frame.priority(), code, message, retry_after);
    else
        send_error(code, message);
    close_gracefully(Error{code, std::move(message), retry_after});
}

// ---- Both sides: receiving ----

void Connection::arm_handshake_deadline()
{
    m_deadline.expires_after(m_timing.handshake_timeout);
    m_deadline.async_wait([self = shared_from_this()](const boost::system::error_code& error) {
        if (error || (self->m_state != State::starting && self->m_state != State::handshake))
            return;
        if (self->m_side == Side::server)
            self->report(Refusal::timeout);
        self->finish(Error{Errc::timeout, "handshake not finished in time"});
    });
}

void Connection::start_reading()
{
    m_stream.async_read_some(asio::buffer(m_read_buffer),
                             [self = shared_from_this()](const boost::system::error_code& error, std::size_t size) {
                                 self->on_read(error, size);
                             });
}

void Connection::on_read(const boost::system::error_code& error, std::size_t size)
{
    if (m_state == State::closed)
        return;
    if (error)
    {
        if (m_state == State::closing)
            return finish(m_close_reason);
        if (m_side == Side::server && m_state == State::handshake)
            report(Refusal::bad_handshake);
        return finish(Error{Errc::closed, describe(error)});
    }
    m_last_received = Clock::now();
    if (m_state == State::closing) // waiting for the peer to close: whatever it still sends is dropped
        return start_reading();

    m_decoder.feed(std::span<const std::uint8_t>{m_read_buffer.data(), size});
    while (m_state == State::handshake || m_state == State::open)
    {
        auto next = m_decoder.next();
        cm::expected<std::optional<Frame>, FrameError> message = std::optional<Frame>{};
        if (!next)
            message = cm::unexpected(next.error());
        else if (!next->has_value())
            break;
        else
        {
            auto& lane = m_lanes[index((*next)->priority())];
            lane.frames_in.fetch_add(1, std::memory_order_relaxed);
            lane.bytes_in.fetch_add(frame_header_size + (*next)->payload.size(), std::memory_order_relaxed);
            if (m_state == State::handshake && (*next)->more())
                message = cm::unexpected(FrameError::chunked); // no chunks before Welcome
            else
                message = m_assembler.push(std::move(**next));
        }
        if (!message)
        {
            if (m_side == Side::server && m_state == State::handshake)
                report(Refusal::bad_handshake);
            auto text = std::string{to_string(message.error())};
            send_error(Errc::malformed, text);
            close_gracefully(Error{Errc::malformed, std::move(text)});
            break;
        }
        if (!message->has_value())
            continue; // a chunk: the rest of its message is to come
        m_lanes[index((*message)->priority())].messages_in.fetch_add(1, std::memory_order_relaxed);
        handle(**message);
    }
    if (m_state != State::closed)
        start_reading();
}

void Connection::handle(Frame& frame)
{
    if (m_state == State::open)
        return dispatch(frame);
    if (m_side == Side::server)
        return server_handshake(frame);
    if (frame.is_reply())
        return complete(frame);
    send_error(Errc::protocol, "unexpected message before Welcome");
    close_gracefully(Error{Errc::protocol, "the server sent a message before Welcome"});
}

void Connection::dispatch(Frame& frame)
{
    if (frame.is_reply())
        return complete(frame);
    switch (static_cast<Opcode>(frame.opcode))
    {
    case Opcode::heartbeat:
    case Opcode::goodbye:
    case Opcode::error:
        // The library's own notifications: as a request, the peer is wrong; it is told so, the link stays.
        if (frame.is_request())
            return send_error_reply(frame.request_id, frame.opcode, frame.priority(), Errc::protocol,
                                    name_of(frame.opcode) + " is a notification, not a request");
        if (frame.priority() != Priority::p0) // the library's own frames are control: P0
        {
            auto text = wrong_priority(frame, Priority::p0);
            send_error(Errc::protocol, text);
            return close_gracefully(Error{Errc::protocol, std::move(text)});
        }
        break;
    default: break;
    }
    switch (static_cast<Opcode>(frame.opcode))
    {
    case Opcode::heartbeat: return on_heartbeat(frame);
    case Opcode::goodbye:
    {
        auto goodbye = decode<msg::Goodbye>(frame.payload);
        if (goodbye && goodbye->reason == GoodbyeReason::drain)
        {
            // Not an end: the peer asks us to finish what is in flight. The link stays open.
            m_peer_draining = true;
            if (m_on_drain)
                m_on_drain(goodbye->message);
            return;
        }
        if (goodbye)
            m_goodbye = goodbye->reason;
        return finish(Error{Errc::goodbye, goodbye ? std::move(goodbye->message) : std::string{}});
    }
    case Opcode::error:
    {
        auto error = decode<msg::Error>(frame.payload);
        return finish(error ? Error{error->code, std::move(error->message), milliseconds{error->retry_after_ms}}
                            : Error{Errc::malformed, "undecodable Error message"});
    }
    default: break;
    }

    auto const it = m_handlers.find(frame.opcode);
    if (it == m_handlers.end())
    {
        // Nothing handles it on this link (a message for another role): a request is answered unknown_opcode, a
        // notification is dropped.
        if (frame.is_request())
            send_error_reply(frame.request_id, frame.opcode, frame.priority(), Errc::unknown_opcode,
                             "no handler for " + name_of(frame.opcode));
        return;
    }
    // A frame of the wrong kind never reaches the handler, and never closes the link: a request for a notification
    // is answered `protocol`; a notification for a request (no id to answer) is dropped.
    if (it->second.request != frame.is_request())
    {
        if (frame.is_request())
            send_error_reply(frame.request_id, frame.opcode, frame.priority(), Errc::protocol,
                             name_of(frame.opcode) + " is a notification, not a request");
        return;
    }
    // A message travels at the priority its type fixes. A request at another one is answered `protocol`; a
    // notification closes the link (dropping it could hide a lost durable write).
    if (frame.priority() != it->second.priority)
    {
        auto text = wrong_priority(frame, it->second.priority);
        if (frame.is_request())
            return send_error_reply(frame.request_id, frame.opcode, frame.priority(), Errc::protocol, std::move(text));
        send_error(Errc::protocol, text);
        return close_gracefully(Error{Errc::protocol, std::move(text)});
    }
    auto const result = it->second.run(frame);
    if (result == Errc::none)
        return;
    if (frame.is_request())
        return send_error_reply(frame.request_id, frame.opcode, frame.priority(), result, "undecodable request");
    // A notification we know but cannot decode: the peer is broken; dropping it silently would hide lost state.
    send_error(result, "undecodable notification " + name_of(frame.opcode));
    close_gracefully(Error{result, "undecodable notification " + name_of(frame.opcode)});
}

void Connection::on_heartbeat(const Frame& frame)
{
    auto const heartbeat = decode<msg::Heartbeat>(frame.payload);
    if (!heartbeat)
    {
        send_error(Errc::malformed, "undecodable Heartbeat");
        return close_gracefully(Error{Errc::malformed, "undecodable Heartbeat"});
    }
    auto const now = Clock::now();
    m_peer_send_time = heartbeat->send_time;
    m_peer_heartbeat_at = now;
    if (heartbeat->echo_time == 0)
        return;
    auto const sent = std::ranges::find(m_sent_heartbeats, heartbeat->echo_time, &SentHeartbeat::send_time);
    if (sent == m_sent_heartbeats.end())
        return; // too old: an echo of a heartbeat we no longer remember
    auto const rtt = std::max<std::int64_t>(to_us(now - sent->at) - std::int64_t{heartbeat->echo_delay}, 0);
    auto const ours = static_cast<std::int64_t>(wall_us()) + m_clock_skew.count();
    auto const offset = static_cast<std::int64_t>(heartbeat->send_time) + rtt / 2 - ours;
    m_rtt_us = rtt;
    auto const smoothed = m_smoothed_rtt_us.load();
    m_smoothed_rtt_us = smoothed < 0 ? rtt : smoothed + (rtt - smoothed) / 8;
    if (!m_has_clock_offset.load())
    {
        m_clock_offset_us = offset;
        m_has_clock_offset = true;
    }
    else
    {
        auto const previous = m_clock_offset_us.load();
        m_clock_offset_us = previous + (offset - previous) / 8;
    }
}

void Connection::complete(Frame& frame)
{
    auto const it = m_pending.find(frame.request_id);
    if (it == m_pending.end())
        return; // a late reply: its request already timed out
    auto pending = std::move(it->second);
    m_pending.erase(it);
    if (frame.opcode != pending.opcode)
        return pending.handler(cm::unexpected(Error{Errc::protocol, "reply opcode does not match the request"}));
    if (frame.priority() != pending.priority) // a reply travels at its request's priority
        return pending.handler(cm::unexpected(Error{Errc::protocol, wrong_priority(frame, pending.priority)}));
    pending.handler(std::move(frame));
}

void Connection::open()
{
    m_state = State::open;
    m_opened = true;
    m_open = true;
    m_deadline.cancel();
    m_decoder.set_max_payload(max_chunk_payload);
    m_last_received = Clock::now();
    m_last_heartbeat = Clock::now();
    m_peer_heartbeat_at = Clock::now();
    queue_heartbeat(); // at once: the first round trip is known after one exchange
    tick();
}

void Connection::tick()
{
    auto const period = std::clamp(m_timing.heartbeat_interval / 4, milliseconds{5}, milliseconds{250});
    m_ticker.expires_after(period);
    m_ticker.async_wait([self = shared_from_this()](const boost::system::error_code& error) {
        if (error || self->m_state != State::open)
            return;
        self->on_tick();
        if (self->m_state == State::open)
            self->tick();
    });
}

void Connection::on_tick()
{
    auto const now = Clock::now();
    if (now - m_last_received.load() > m_timing.heartbeat_interval * m_timing.missed_heartbeats)
        return finish(Error{Errc::timeout, "the peer went silent"});
    if (now - m_last_heartbeat >= m_timing.heartbeat_interval)
    {
        m_last_heartbeat = now;
        queue_heartbeat();
    }
    std::vector<std::uint32_t> expired;
    for (auto const& [id, pending] : m_pending)
        if (pending.deadline <= now)
            expired.push_back(id);
    for (auto const id : expired)
    {
        auto const it = m_pending.find(id);
        if (it == m_pending.end())
            continue;
        auto handler = std::move(it->second.handler);
        m_pending.erase(it);
        handler(cm::unexpected(Error{Errc::timeout, "no reply in time"}));
        if (m_state != State::open)
            return;
    }
}

void Connection::post(std::function<void()> work)
{
    asio::post(m_stream.get_executor(), std::move(work));
}

// ---- Both sides: sending ----

bool Connection::reserve(Priority priority, std::size_t bytes, bool limited)
{
    auto& lane = m_lanes[index(priority)];
    auto current = lane.queued_bytes.load();
    auto const limit = m_limits.send.queue_bytes[index(priority)];
    do
    {
        if (limited && current != 0 && current + bytes > limit)
            return false;
    } while (!lane.queued_bytes.compare_exchange_weak(current, current + bytes));
    lane.queued_messages.fetch_add(1);
    return true;
}

void Connection::release(Priority priority, Outgoing& message, std::size_t bytes)
{
    auto const amount = std::min(bytes, message.reserved);
    message.reserved -= amount;
    m_lanes[index(priority)].queued_bytes.fetch_sub(amount);
}

cm::expected<void, Error> Connection::send_notification(std::uint16_t opcode, Priority priority, bool stream,
                                                        std::vector<std::uint8_t> payload)
{
    if (!m_open.load())
        return cm::unexpected(Error{Errc::closed, "the connection is not open"});
    auto const cost = payload.size() + frame_header_size;
    if (!reserve(priority, cost, true))
    {
        auto& lane = m_lanes[index(priority)];
        (stream ? lane.dropped : lane.refused).fetch_add(1);
        lane.blocked = true;
        // The queue may have drained since: the strand checks again, so that on_writable is never missed.
        post([self = shared_from_this()] { self->check_writable(); });
        return cm::unexpected(Error{Errc::would_block, std::string{stream ? "stream dropped: " : ""} + "the " +
                                                           std::string{to_string(priority)} + " queue is full"});
    }
    Outgoing message;
    message.payload = std::move(payload);
    message.opcode = opcode;
    message.flags = priority_flags(priority);
    message.reserved = cost;
    post([self = shared_from_this(), priority, message = std::move(message)]() mutable {
        self->queue(priority, std::move(message));
    });
    return {};
}

void Connection::send_request_any(std::uint16_t opcode, Priority priority, std::vector<std::uint8_t> payload,
                                  milliseconds timeout, PendingHandler handler)
{
    auto const cost = payload.size() + frame_header_size;
    if (!m_open.load() || !reserve(priority, cost, true))
    {
        Error error{Errc::closed, "the connection is not open"};
        if (m_open.load())
        {
            auto& lane = m_lanes[index(priority)];
            lane.refused.fetch_add(1);
            lane.blocked = true;
            post([self = shared_from_this()] { self->check_writable(); });
            error = Error{Errc::would_block, "the " + std::string{to_string(priority)} + " queue is full"};
        }
        return post([handler = std::move(handler), error = std::move(error)]() mutable {
            handler(cm::unexpected(std::move(error)));
        });
    }
    post([self = shared_from_this(), opcode, priority, payload = std::move(payload), timeout,
          handler = std::move(handler), cost]() mutable {
        self->send_request(opcode, priority, std::move(payload), timeout, std::move(handler), cost);
    });
}

void Connection::send_reply_any(std::uint16_t opcode, Priority priority, std::uint32_t request_id,
                                std::vector<std::uint8_t> payload)
{
    auto const cost = payload.size() + frame_header_size;
    (void)reserve(priority, cost, false);
    Outgoing message;
    message.payload = std::move(payload);
    message.opcode = opcode;
    message.flags = static_cast<std::uint16_t>(frame_flags::reply | priority_flags(priority));
    message.request_id = request_id;
    message.reserved = cost;
    post([self = shared_from_this(), priority, message = std::move(message)]() mutable {
        self->queue(priority, std::move(message));
    });
}

void Connection::send_request(std::uint16_t opcode, Priority priority, std::vector<std::uint8_t> payload,
                              milliseconds timeout, PendingHandler handler, std::size_t reserved)
{
    Outgoing message;
    message.payload = std::move(payload);
    message.opcode = opcode;
    message.flags = priority_flags(priority);
    message.reserved = reserved;
    if (m_state != State::open && m_state != State::handshake)
    {
        release(priority, message, reserved);
        m_lanes[index(priority)].queued_messages.fetch_sub(1);
        return handler(cm::unexpected(Error{Errc::closed, "the connection is closed"}));
    }
    std::uint32_t id = m_next_request_id;
    while (id == 0 || m_pending.contains(id))
        ++id;
    m_next_request_id = id + 1;
    message.request_id = id;
    auto const wait = timeout.count() > 0 ? timeout : m_timing.request_timeout;
    m_pending.emplace(id, Pending{opcode, Clock::now() + wait, std::move(handler), priority});
    queue(priority, std::move(message));
}

template <Payload T>
void Connection::send_reply(const Frame& request, const T& payload)
{
    auto encoded = encode(payload, m_version);
    if (!encoded)
        return send_error_reply(request.request_id, request.opcode, request.priority(), Errc::internal,
                                "the reply cannot be encoded");
    queue_own(request.priority(), request.opcode, frame_flags::reply, request.request_id, std::move(*encoded));
}

void Connection::send_error_reply(std::uint32_t request_id, std::uint16_t opcode, Priority priority, Errc code,
                                  std::string message, milliseconds retry_after)
{
    if (m_state != State::handshake && m_state != State::open)
        return;
    auto const retry = std::clamp<std::int64_t>(retry_after.count(), 0, std::numeric_limits<std::uint32_t>::max());
    auto payload = encode(msg::Error{wire_code(code), clip(message), static_cast<std::uint32_t>(retry)});
    if (payload)
        queue_own(priority, opcode, frame_flags::reply | frame_flags::error, request_id, std::move(*payload));
}

void Connection::send_error(Errc code, std::string message)
{
    if (auto payload = encode(msg::Error{wire_code(code), clip(message)}))
        queue_own(priority_of<msg::Error>(), raw(Opcode::error), 0, 0, std::move(*payload));
}

void Connection::queue_own(Priority priority, std::uint16_t opcode, std::uint16_t flags, std::uint32_t request_id,
                           std::vector<std::uint8_t> payload)
{
    auto const cost = payload.size() + frame_header_size;
    (void)reserve(priority, cost, false);
    Outgoing message;
    message.payload = std::move(payload);
    message.opcode = opcode;
    message.flags = static_cast<std::uint16_t>(flags | priority_flags(priority));
    message.request_id = request_id;
    message.reserved = cost;
    queue(priority, std::move(message));
}

void Connection::queue(Priority priority, Outgoing message)
{
    if (m_state != State::handshake && m_state != State::open)
    {
        release(priority, message, message.reserved);
        m_lanes[index(priority)].queued_messages.fetch_sub(1);
        return;
    }
    m_queues[index(priority)].push_back(std::move(message));
    std::size_t total = 0;
    for (auto const& lane : m_lanes)
        total += lane.queued_bytes.load();
    if (total > m_limits.max_backlog)
        return finish(Error{Errc::backlog, "the peer does not read: " + std::to_string(total) + " bytes waiting"});
    pump();
}

void Connection::queue_heartbeat()
{
    if (m_heartbeat_queued)
        return; // the previous one is still waiting: its payload is made when it leaves, so it is never stale
    m_heartbeat_queued = true;
    (void)reserve(priority_of<msg::Heartbeat>(), heartbeat_cost, false);
    Outgoing message;
    message.opcode = raw(Opcode::heartbeat);
    message.flags = priority_flags(priority_of<msg::Heartbeat>());
    message.reserved = heartbeat_cost;
    message.heartbeat = true;
    queue(priority_of<msg::Heartbeat>(), std::move(message));
}

void Connection::make_heartbeat(Outgoing& message)
{
    m_heartbeat_queued = false;
    auto const now = Clock::now();
    msg::Heartbeat heartbeat;
    heartbeat.send_time = static_cast<std::uint64_t>(static_cast<std::int64_t>(wall_us()) + m_clock_skew.count());
    if (m_peer_send_time != 0)
    {
        heartbeat.echo_time = m_peer_send_time;
        heartbeat.echo_delay = static_cast<std::uint32_t>(
            std::clamp<std::int64_t>(to_us(now - m_peer_heartbeat_at), 0, std::numeric_limits<std::uint32_t>::max()));
    }
    m_sent_heartbeats[m_next_sent_heartbeat++ % m_sent_heartbeats.size()] = {heartbeat.send_time, now};
    if (auto payload = encode(heartbeat))
        message.payload = std::move(*payload);
}

void Connection::pump()
{
    if (m_writing || m_state == State::closed || m_state == State::starting)
        return;
    m_batch.clear();
    while (true)
    {
        auto const queue = std::ranges::find_if(m_queues, [](const auto& q) { return !q.empty(); });
        if (queue == m_queues.end())
            break;
        auto const priority = static_cast<Priority>(queue - m_queues.begin());
        auto& lane = m_lanes[index(priority)];
        auto& message = queue->front();
        if (!message.started)
        {
            message.started = true;
            if (message.heartbeat)
                make_heartbeat(message);
            if (m_send_filter && m_send_filter(message.opcode)) // a test drops it before encryption
            {
                release(priority, message, message.reserved);
                lane.queued_messages.fetch_sub(1);
                queue->pop_front();
                continue;
            }
            if (m_duplicate_filter && !message.heartbeat && m_duplicate_filter(message.opcode)) // a test replays it
            {
                Outgoing copy;
                copy.payload = message.payload;
                copy.opcode = message.opcode;
                copy.flags = message.flags;
                copy.request_id = message.request_id;
                copy.started = true;
                copy.reserved = message.payload.size() + frame_header_size;
                (void)reserve(priority, copy.reserved, false);
                queue->insert(queue->begin() + 1, std::move(copy));
                continue; // the deque moved: take its front again
            }
        }
        auto const chunk = next_chunk_size(message.payload.size(), message.offset);
        if (!m_batch.empty() && m_batch.size() + frame_header_size + chunk > batch_bytes)
            break;
        append_chunk(m_batch, message.opcode, message.flags, message.request_id, message.payload, message.offset);
        message.offset += chunk;
        lane.frames_out.fetch_add(1, std::memory_order_relaxed);
        lane.bytes_out.fetch_add(frame_header_size + chunk, std::memory_order_relaxed);
        release(priority, message, frame_header_size + chunk);
        if (message.offset >= message.payload.size())
        {
            release(priority, message, message.reserved);
            lane.queued_messages.fetch_sub(1);
            lane.messages_out.fetch_add(1, std::memory_order_relaxed);
            queue->pop_front();
        }
    }
    if (m_batch.empty())
    {
        if (m_state != State::closing)
            return;
        if (!m_final) // everything is out: tell the peer we are done, and wait (linger) for it to close
            return half_close();
        m_batch = std::move(*m_final);
        m_final.reset();
    }
    m_writing = true;
    asio::async_write(m_stream, asio::buffer(m_batch),
                      [self = shared_from_this()](const boost::system::error_code& error, std::size_t) {
                          self->on_written(error);
                      });

    check_writable();
}

void Connection::check_writable()
{
    // The queues that refused a message and have room again: at most half full.
    if (!m_on_writable || m_state != State::open)
        return;
    for (std::size_t i = 0; i < priority_count; ++i)
    {
        auto& lane = m_lanes[i];
        if (lane.blocked.load() && lane.queued_bytes.load() <= m_limits.send.queue_bytes[i] / 2 &&
            lane.blocked.exchange(false))
        {
            m_on_writable(static_cast<Priority>(i));
            if (m_state != State::open)
                return;
        }
    }
}

void Connection::on_written(const boost::system::error_code& error)
{
    m_writing = false;
    if (m_state == State::closed)
        return;
    if (error)
        return finish(m_state == State::closing ? m_close_reason : Error{Errc::closed, describe(error)});
    if (m_state == State::closing && !m_half_closed)
        arm_closing_deadline(m_timing.heartbeat_interval * m_timing.missed_heartbeats); // the flush goes on
    pump();
}

void Connection::goodbye(GoodbyeReason reason, std::string message)
{
    post([self = shared_from_this(), reason, message = clip(message)]() mutable {
        if (self->m_state != State::open)
            return;
        auto payload = encode(msg::Goodbye{reason, std::move(message)});
        if (!payload)
            return;
        if (reason == GoodbyeReason::drain)
        {
            self->m_draining = true;
            return self->queue_own(priority_of<msg::Goodbye>(), raw(Opcode::goodbye), 0, 0, std::move(*payload));
        }
        // The last frame: after everything already queued, so that nothing sent before it is lost.
        auto frame = encode_frame(raw(Opcode::goodbye), priority_flags(priority_of<msg::Goodbye>()), 0, *payload);
        if (frame)
            self->m_final = std::move(*frame);
        self->close_gracefully(Error{Errc::closed, "goodbye sent"});
    });
}

void Connection::close()
{
    post([self = shared_from_this()] { self->close_gracefully(Error{Errc::closed, "closed locally"}); });
}

void Connection::abort()
{
    post([self = shared_from_this()] { self->abort_now(); });
}

void Connection::abort_after(std::chrono::milliseconds delay)
{
    post([self = shared_from_this(), delay] {
        if (self->m_state == State::closed)
            return;
        self->m_abort_at.expires_after(delay);
        self->m_abort_at.async_wait([self](const boost::system::error_code& error) {
            if (!error)
                self->abort_now();
        });
    });
}

void Connection::abort_now()
{
    if (m_state == State::closed)
        return;
    auto reason = m_state == State::closing ? m_close_reason : Error{Errc::closed, "aborted locally"};
    reason.message += " (aborted: what was queued is dropped)";
    finish(std::move(reason));
}

void Connection::close_gracefully(Error reason)
{
    if (m_state == State::closing || m_state == State::closed)
        return;
    if (m_state == State::starting)
        return finish(std::move(reason));
    m_state = State::closing;
    m_open = false;
    m_close_reason = std::move(reason);
    m_ticker.cancel();
    // What is queued goes out first, however long it takes while the peer takes it (each write that completes gives
    // it the link's silence again, as the heartbeats would); a peer that takes nothing for that long is gone. The
    // linger counts from the half-close only: started here, it cut a long flush
    // short and lost what was queued before the Goodbye.
    arm_closing_deadline(m_timing.heartbeat_interval * m_timing.missed_heartbeats);
    pump(); // flushes what is queued, then the final frame, then half-closes
}

void Connection::arm_closing_deadline(std::chrono::milliseconds after)
{
    m_deadline.expires_after(after); // cancels the wait armed before
    m_deadline.async_wait([self = shared_from_this()](const boost::system::error_code& error) {
        if (!error && self->m_state == State::closing)
            self->finish(self->m_close_reason);
    });
}

void Connection::half_close()
{
    if (m_half_closed)
        return;
    m_half_closed = true;
    boost::system::error_code ignored;
    m_stream.lowest_layer().shutdown(tcp::socket::shutdown_send, ignored);
    arm_closing_deadline(m_timing.linger); // everything is out: the peer has this long to close
}

void Connection::finish(Error reason)
{
    if (m_state == State::closed)
        return;
    m_state = State::closed;
    m_open = false;
    m_ticker.cancel();
    m_deadline.cancel();
    m_abort_at.cancel();
    m_resolver.cancel();
    boost::system::error_code ignored;
    m_stream.lowest_layer().shutdown(tcp::socket::shutdown_both, ignored);
    m_stream.lowest_layer().close(ignored);
    for (std::size_t i = 0; i < priority_count; ++i)
    {
        for (auto& message : m_queues[i])
        {
            release(static_cast<Priority>(i), message, message.reserved);
            m_lanes[i].queued_messages.fetch_sub(1);
        }
        m_queues[i].clear();
    }
    m_final.reset();

    // Everything that may hold a reference to this connection is released here, after the last calls.
    auto pending = std::exchange(m_pending, {});
    auto handlers = std::exchange(m_handlers, {});
    auto on_close = std::exchange(m_on_close, nullptr);
    auto on_writable = std::exchange(m_on_writable, nullptr);
    auto on_drain = std::exchange(m_on_drain, nullptr);
    auto send_filter = std::exchange(m_send_filter, nullptr);
    auto duplicate_filter = std::exchange(m_duplicate_filter, nullptr);
    auto connect_handler = std::exchange(m_connect_handler, nullptr);
    auto accept_handler = std::exchange(m_accept_handler, nullptr);
    m_authority.reset();
    m_admission.reset();

    for (auto& [id, request] : pending)
        request.handler(cm::unexpected(reason));
    if (connect_handler)
        connect_handler(cm::unexpected(reason));
    else if (on_close && m_opened)
        on_close(reason);
}

LinkStats Connection::stats() const
{
    LinkStats stats;
    for (std::size_t i = 0; i < priority_count; ++i)
    {
        auto const& lane = m_lanes[i];
        auto& out = stats.priorities[i];
        out.messages_out = lane.messages_out.load(std::memory_order_relaxed);
        out.frames_out = lane.frames_out.load(std::memory_order_relaxed);
        out.bytes_out = lane.bytes_out.load(std::memory_order_relaxed);
        out.messages_in = lane.messages_in.load(std::memory_order_relaxed);
        out.frames_in = lane.frames_in.load(std::memory_order_relaxed);
        out.bytes_in = lane.bytes_in.load(std::memory_order_relaxed);
        out.queued_messages = lane.queued_messages.load();
        out.queued_bytes = lane.queued_bytes.load();
        out.refused = lane.refused.load(std::memory_order_relaxed);
        out.dropped = lane.dropped.load(std::memory_order_relaxed);
    }
    if (auto const rtt = m_rtt_us.load(); rtt >= 0)
        stats.rtt = microseconds{rtt};
    if (auto const smoothed = m_smoothed_rtt_us.load(); smoothed >= 0)
        stats.smoothed_rtt = microseconds{smoothed};
    if (m_has_clock_offset.load())
        stats.clock_offset = microseconds{m_clock_offset_us.load()};
    return stats;
}

// ---- Listener ----

Listener::Listener(const asio::any_io_executor& executor, TlsContext tls, std::shared_ptr<Authority> authority,
                   ServerOptions options, AcceptHandler handler)
    : m_executor(executor), m_acceptor(asio::make_strand(executor)), m_retry(m_acceptor.get_executor()),
      m_tls(std::move(tls)), m_authority(std::move(authority)),
      m_admission(std::make_shared<AdmissionGate>(options.admission)), m_options(std::move(options)),
      m_handler(std::move(handler))
{
}

cm::expected<std::shared_ptr<Listener>, Error> Listener::listen(const asio::any_io_executor& executor,
                                                                const TlsContext& tls, const tcp::endpoint& endpoint,
                                                                std::shared_ptr<Authority> authority,
                                                                ServerOptions options, AcceptHandler handler)
{
    if (!tls || !authority)
        return cm::unexpected(Error{Errc::invalid_argument, "listen: a TLS context and an authority are required"});
    std::shared_ptr<Listener> listener;
    try
    {
        listener.reset(new Listener(executor, tls, std::move(authority), std::move(options), std::move(handler)));
    }
    catch (const std::exception& e)
    {
        return cm::unexpected(Error{Errc::internal, e.what()});
    }
    auto& acceptor = listener->m_acceptor;
    boost::system::error_code error;
    acceptor.open(endpoint.protocol(), error);
    if (!error)
        acceptor.set_option(net::ServerPort{true}, error);
    if (!error)
        acceptor.bind(endpoint, error);
    if (!error)
        acceptor.listen(asio::socket_base::max_listen_connections, error);
    if (!error)
        listener->m_endpoint = acceptor.local_endpoint(error);
    if (error)
        return cm::unexpected(Error{Errc::connect_failed, "listening on " + endpoint.address().to_string() + ":" +
                                                              std::to_string(endpoint.port()) + ": " +
                                                              error.message()});
    asio::post(acceptor.get_executor(), [listener] { listener->accept_next(); });
    return listener;
}

void Listener::stop()
{
    asio::post(m_acceptor.get_executor(), [self = shared_from_this()] {
        boost::system::error_code ignored;
        self->m_acceptor.close(ignored);
        self->m_retry.cancel();
    });
}

void Listener::accept_next()
{
    if (!m_acceptor.is_open())
        return;
    // Each connection gets its own strand.
    m_acceptor.async_accept(asio::any_io_executor{asio::make_strand(m_executor)},
                            [self = shared_from_this()](const boost::system::error_code& error, tcp::socket socket) {
                                if (!self->m_acceptor.is_open())
                                    return;
                                if (!error)
                                {
                                    self->on_accepted(std::move(socket));
                                    return self->accept_next();
                                }
                                // Out of descriptors and the like: wait a little instead of spinning.
                                self->m_retry.expires_after(milliseconds{100});
                                self->m_retry.async_wait([self](const boost::system::error_code& e) {
                                    if (!e)
                                        self->accept_next();
                                });
                            });
}

void Listener::on_accepted(tcp::socket socket)
{
    boost::system::error_code error;
    auto const remote = socket.remote_endpoint(error);
    if (error)
        return;
    // Kept in a shared_ptr: a std::function is copyable, a socket is not. The next ones are accepted meanwhile.
    auto const waiting = std::make_shared<tcp::socket>(std::move(socket));
    m_authority->ask_admit(remote.address(), [self = shared_from_this(), waiting](bool admitted) {
        asio::dispatch(self->m_acceptor.get_executor(),
                       [self, waiting, admitted] { self->on_admitted(std::move(*waiting), admitted); });
    });
}

void Listener::on_admitted(tcp::socket socket, bool admitted)
{
    if (!admitted || !m_acceptor.is_open())
        return; // the socket closes
    std::shared_ptr<Connection> connection;
    try
    {
        Connection::Limits const limits{m_options.send, m_options.max_backlog, m_options.max_message};
        connection.reset(new Connection(Connection::Side::server, std::move(socket), m_tls, m_options.software,
                                        m_options.timing, limits));
    }
    catch (const std::exception&)
    {
        return; // out of memory: the socket closes with the failed connection
    }
    connection->start_server(m_authority, m_admission, m_options, m_handler);
}

} // namespace cm::link
