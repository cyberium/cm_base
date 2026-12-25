// SPDX-License-Identifier: MIT
// Names of the link's enums, for logs and error messages.
#include <cm/link/Authority.h>
#include <cm/link/Codec.h>
#include <cm/link/Error.h>
#include <cm/link/Frame.h>
#include <cm/link/Invitation.h>
#include <cm/link/Messages.h>
#include <cm/link/Registry.h>

namespace cm::link
{

std::string_view to_string(Errc code) noexcept
{
    switch (code)
    {
    case Errc::none: return "no error";
    case Errc::protocol: return "protocol error";
    case Errc::unknown_opcode: return "unknown request";
    case Errc::malformed: return "malformed message";
    case Errc::version_mismatch: return "no common protocol version";
    case Errc::not_authenticated: return "unknown key";
    case Errc::enrol_refused: return "enrolment refused";
    case Errc::internal: return "internal error";
    case Errc::unavailable: return "unavailable";
    case Errc::refused: return "refused";
    case Errc::connect_failed: return "connection failed";
    case Errc::tls_failed: return "TLS handshake failed";
    case Errc::key_mismatch: return "server key does not match the pinned fingerprint";
    case Errc::timeout: return "timeout";
    case Errc::closed: return "connection closed";
    case Errc::goodbye: return "peer said goodbye";
    case Errc::invalid_argument: return "invalid argument";
    case Errc::crypto: return "crypto failure";
    case Errc::backlog: return "send backlog full: the peer does not read";
    case Errc::not_supported: return "message unknown to the peer's protocol version";
    case Errc::would_block: return "send queue full";
    }
    return "unknown";
}

std::string_view to_string(FrameError error) noexcept
{
    switch (error)
    {
    case FrameError::too_large: return "frame too large";
    case FrameError::bad_opcode: return "bad opcode";
    case FrameError::bad_flags: return "bad frame flags";
    case FrameError::bad_request_id: return "reply without request id";
    case FrameError::bad_chunk: return "bad chunk";
    case FrameError::chunked: return "chunk not allowed here";
    }
    return "unknown";
}

std::string_view to_string(CodecError error) noexcept
{
    switch (error)
    {
    case CodecError::truncated: return "truncated payload";
    case CodecError::too_long: return "field too long";
    case CodecError::invalid_value: return "invalid value";
    case CodecError::trailing_bytes: return "trailing bytes";
    case CodecError::invalid_text: return "text not UTF-8 or with a NUL";
    case CodecError::too_large: return "message too large";
    }
    return "unknown";
}

std::string_view to_string(Opcode opcode) noexcept
{
    auto const* info = find_message(opcode);
    return info ? info->name : std::string_view{"unknown"};
}

std::string_view to_string(MessageClass message_class) noexcept
{
    switch (message_class)
    {
    case MessageClass::control: return "control";
    case MessageClass::command: return "command";
    case MessageClass::action: return "action";
    case MessageClass::read: return "read";
    case MessageClass::resync: return "resync";
    case MessageClass::state: return "state";
    case MessageClass::stream: return "stream";
    }
    return "unknown";
}

std::string_view to_string(Priority priority) noexcept
{
    switch (priority)
    {
    case Priority::p0: return "P0";
    case Priority::p1: return "P1";
    case Priority::p2: return "P2";
    case Priority::p3: return "P3";
    }
    return "unknown";
}

std::string_view to_string(PeerRole role) noexcept
{
    switch (role)
    {
    case PeerRole::auth: return "login server";
    case PeerRole::game: return "game server";
    }
    return "unknown";
}

std::string_view to_string(GoodbyeReason reason) noexcept
{
    switch (reason)
    {
    case GoodbyeReason::shutdown: return "shutdown";
    case GoodbyeReason::restart: return "restart";
    case GoodbyeReason::revoked: return "revoked";
    case GoodbyeReason::replaced: return "replaced";
    case GoodbyeReason::drain: return "drain";
    }
    return "unknown";
}

std::string_view to_string(Refusal refusal) noexcept
{
    switch (refusal)
    {
    case Refusal::tls_failed: return "TLS handshake failed";
    case Refusal::unknown_key: return "unknown key without enrolment";
    case Refusal::unknown_token: return "unknown token";
    case Refusal::expired_token: return "expired token";
    case Refusal::used_token: return "token already used";
    case Refusal::bad_handshake: return "bad handshake";
    case Refusal::version_mismatch: return "no common protocol version";
    case Refusal::timeout: return "handshake timeout";
    }
    return "unknown";
}

std::string_view to_string(InvitationError error) noexcept
{
    switch (error)
    {
    case InvitationError::bad_format: return "not an invitation line (cmlink1/host:port/token/fingerprint/check)";
    case InvitationError::bad_host: return "bad host";
    case InvitationError::bad_port: return "bad port";
    case InvitationError::bad_token: return "bad token";
    case InvitationError::bad_fingerprint: return "bad fingerprint";
    case InvitationError::bad_check: return "damaged line (check failed): copy it again";
    }
    return "unknown";
}

} // namespace cm::link
