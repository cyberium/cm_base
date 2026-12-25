// SPDX-License-Identifier: MIT
// Internal: OpenSSL ownership and error helpers.
#pragma once

#include <cm/link/Error.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

#include <array>
#include <memory>
#include <string>
#include <string_view>

namespace cm::link::detail
{

struct BioFree
{
    void operator()(BIO* bio) const noexcept { BIO_free(bio); }
};
struct PkeyFree
{
    void operator()(EVP_PKEY* key) const noexcept { EVP_PKEY_free(key); }
};
struct PkeyCtxFree
{
    void operator()(EVP_PKEY_CTX* context) const noexcept { EVP_PKEY_CTX_free(context); }
};
struct X509Free
{
    void operator()(X509* certificate) const noexcept { X509_free(certificate); }
};

using BioPtr = std::unique_ptr<BIO, BioFree>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyFree>;
using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, PkeyCtxFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;

// An Error naming what failed and OpenSSL's first queued reason; empties OpenSSL's error queue.
inline Error openssl_error(std::string_view what)
{
    std::string message{what};
    if (auto const code = ERR_get_error(); code != 0)
    {
        std::array<char, 256> text{};
        ERR_error_string_n(code, text.data(), text.size());
        message += ": ";
        message += text.data();
    }
    ERR_clear_error();
    return Error{Errc::crypto, std::move(message)};
}

} // namespace cm::link::detail
