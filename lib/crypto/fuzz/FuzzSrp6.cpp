// SPDX-License-Identifier: MIT
// SRP6 with every input chosen by the fuzzer: salt, verifier, private key, client public key, proof, account name.
// Whatever the bytes, nothing may crash, and a proof the fuzzer made up must never be accepted.
#include <cm/bytes/Reader.h>
#include <cm/crypto/Srp6.h>

#include <cstddef>
#include <cstdint>
#include <span>

using namespace cm::crypto;
using namespace cm::crypto::srp6;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    cm::bytes::Reader r{std::span<const std::uint8_t>{data, size}};
    auto const salt = r.array<salt_size>();
    auto const verifier = r.array<key_size>();
    auto const private_key = r.array<private_key_size>();
    auto const client_public_key = r.array<key_size>();
    auto const proof = r.array<sha1_size>();
    auto const account = r.string_u8(16);
    if (!r.ok())
        return 0;

    auto const server = Server::start(salt, verifier, private_key);
    if (server)
    {
        auto const key = server->verify(account, client_public_key, proof);
        if (key)
            __builtin_trap(); // a made-up proof was accepted
    }

    // The client side with a made-up B.
    auto const client = client_compute(account, "password", salt, client_public_key, private_key);
    if (client && server)
    {
        auto const key = server->verify(account, client->public_key, client->proof);
        (void)key;
    }
    return 0;
}
