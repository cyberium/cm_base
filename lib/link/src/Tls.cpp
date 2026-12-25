// SPDX-License-Identifier: MIT
#include <cm/link/Tls.h>

#include "OpenSsl.h"

#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <memory>

#include <cstring>
#include <exception>

namespace cm::link
{

namespace
{

// Chain validation is replaced by fingerprint pinning (client: per connection, in Connection; server: after the
// handshake, through the Authority). The certificate is still required, so that TLS proves the key.
int accept_any_certificate(int, X509_STORE_CTX*)
{
    return 1;
}

cm::expected<detail::X509Ptr, Error> make_certificate(EVP_PKEY* key)
{
    detail::X509Ptr certificate{X509_new()};
    if (!certificate)
        return cm::unexpected(detail::openssl_error("X509_new"));
    auto serial = random_bytes(8);
    if (!serial)
        return cm::unexpected(std::move(serial).error());
    std::uint64_t bits = 0;
    for (auto const b : *serial)
        bits = (bits << 8) | b;
    auto const serial_number = static_cast<std::int64_t>(bits >> 1); // positive

    // A name of our own: from OpenSSL 4 on, that of a certificate cannot be changed in place.
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> const name{X509_NAME_new(), &X509_NAME_free};
    static constexpr char common_name[] = "cm_link";
    bool const ok =
        name != nullptr && X509_set_version(certificate.get(), 2) == 1 &&
        ASN1_INTEGER_set_int64(X509_get_serialNumber(certificate.get()), serial_number) == 1 &&
        X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -86'400) != nullptr &&
        X509_time_adj_ex(X509_getm_notAfter(certificate.get()), 365 * 30, 0, nullptr) != nullptr &&
        X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(common_name), -1,
                                   -1, 0) == 1 &&
        X509_set_subject_name(certificate.get(), name.get()) == 1 &&
        X509_set_issuer_name(certificate.get(), name.get()) == 1 && X509_set_pubkey(certificate.get(), key) == 1 &&
        X509_sign(certificate.get(), key, nullptr) > 0; // Ed25519 signs without a separate digest
    if (!ok)
        return cm::unexpected(detail::openssl_error("making the self-signed certificate"));
    return certificate;
}

} // namespace

cm::expected<TlsContext, Error> make_tls_context(const KeyPair& key)
{
    if (key.native() == nullptr)
        return cm::unexpected(Error{Errc::invalid_argument, "no key"});
    SSL_CTX* raw = SSL_CTX_new(TLS_method());
    if (raw == nullptr)
        return cm::unexpected(detail::openssl_error("SSL_CTX_new"));
    TlsContext context;
    try
    {
        context = std::make_shared<boost::asio::ssl::context>(raw); // takes ownership
    }
    catch (const std::exception& e)
    {
        SSL_CTX_free(raw);
        return cm::unexpected(Error{Errc::crypto, e.what()});
    }
    SSL_CTX* ctx = context->native_handle();

    auto certificate = make_certificate(key.native());
    if (!certificate)
        return cm::unexpected(std::move(certificate).error());

    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    bool const ok = SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) == 1 &&
                    SSL_CTX_set_num_tickets(ctx, 0) == 1 && SSL_CTX_set1_sigalgs_list(ctx, "ed25519") == 1 &&
                    SSL_CTX_use_certificate(ctx, certificate->get()) == 1 &&
                    SSL_CTX_use_PrivateKey(ctx, key.native()) == 1 && SSL_CTX_check_private_key(ctx) == 1;
    if (!ok)
        return cm::unexpected(detail::openssl_error("setting up the TLS context"));
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, &accept_any_certificate);
    return context;
}

cm::expected<Fingerprint, Error> peer_fingerprint(const SSL* ssl)
{
    if (ssl == nullptr)
        return cm::unexpected(Error{Errc::invalid_argument, "no TLS session"});
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    detail::X509Ptr certificate{SSL_get1_peer_certificate(ssl)};
#else
    detail::X509Ptr certificate{SSL_get_peer_certificate(ssl)};
#endif
    if (!certificate)
        return cm::unexpected(Error{Errc::tls_failed, "the peer presented no certificate"});
    return Fingerprint::of_certificate(certificate.get());
}

} // namespace cm::link
