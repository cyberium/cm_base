// SPDX-License-Identifier: MIT
// TLS 1.3 contexts with mutual authentication by pinned keys, without any certificate authority.
//
// A context presents a self-signed certificate made at creation from the program's key pair (the certificate is
// only a wrapper for the key: its dates and names are ignored) and always asks the peer for one. Chain validation
// is switched off; what authenticates a peer is the fingerprint of the key that TLS 1.3 proved it holds:
//   - a client pins the server's fingerprint (from the invitation): any other key fails the TLS handshake;
//   - a server looks the client's fingerprint up after the handshake (Authority), and accepts an unknown key only
//     for an enrolment with a valid token.
// TLS 1.3 only, Ed25519 signatures only, no session tickets or resumption (every connection proves its key).
//
// One context serves both directions, so a program with one key (cm_node) can connect and accept with it.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/link/Error.h>
#include <cm/link/Keys.h>

#include <boost/asio/ssl/context.hpp>

#include <memory>

namespace cm::link
{

using TlsContext = std::shared_ptr<boost::asio::ssl::context>;

[[nodiscard]] cm::expected<TlsContext, Error> make_tls_context(const KeyPair& key);

// The fingerprint of the key the peer authenticated with, once a TLS handshake is done.
[[nodiscard]] cm::expected<Fingerprint, Error> peer_fingerprint(const SSL* ssl);

} // namespace cm::link
