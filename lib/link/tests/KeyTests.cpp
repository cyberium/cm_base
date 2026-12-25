// SPDX-License-Identifier: MIT
#include <boost/test/unit_test.hpp>

#include <cm/test/TempDir.h>

#include <cm/link/PrivateFiles.h>
#include <cm/link/Authority.h>
#include <cm/link/Invitation.h>
#include <cm/link/Keys.h>
#include <cm/link/Tls.h>

#include <chrono>
#include <string>
#include <string_view>

using namespace cm::link;

namespace
{

// RFC 8410 §10.3: an Ed25519 private key. Its SPKI (RFC 8410 §10.1) is
// 302a300506032b6570032100 19bf4409...3166e1; the expected fingerprint is SHA-256 of those 44 bytes, computed with
// `openssl pkey -pubout -outform DER | openssl dgst -sha256 -binary | basenc --base64url`.
constexpr std::string_view rfc8410_key = "-----BEGIN PRIVATE KEY-----\n"
                                         "MC4CAQAwBQYDK2VwBCIEINTuctv5E1hK1bbY8fdp+K06/nwoy/HU++CXqI9EdVhC\n"
                                         "-----END PRIVATE KEY-----\n";
constexpr std::string_view rfc8410_fingerprint = "oekVYFTgT6yJmunydRMs3Ael28TqLCrTof_G4NJTaB8";

std::vector<std::uint8_t> bytes_of(std::string_view text)
{
    return {text.begin(), text.end()};
}

} // namespace

BOOST_AUTO_TEST_SUITE(keys)

BOOST_AUTO_TEST_CASE(base64url_rfc4648_vectors)
{
    std::pair<std::string_view, std::string_view> const vectors[] = {
        {"", ""},         {"f", "Zg"},          {"fo", "Zm8"},       {"foo", "Zm9v"},
        {"foob", "Zm9vYg"}, {"fooba", "Zm9vYmE"}, {"foobar", "Zm9vYmFy"},
    };
    for (auto const& [plain, encoded] : vectors)
    {
        BOOST_TEST(base64url_encode(bytes_of(plain)) == encoded);
        auto const decoded = base64url_decode(encoded);
        BOOST_REQUIRE(decoded.has_value());
        BOOST_TEST((*decoded == bytes_of(plain)));
    }
    std::vector<std::uint8_t> const url_chars{0xFB, 0xFF};
    BOOST_TEST(base64url_encode(url_chars) == "-_8");
}

BOOST_AUTO_TEST_CASE(base64url_is_strict)
{
    BOOST_TEST(!base64url_decode("Zg==").has_value()); // padding
    BOOST_TEST(!base64url_decode("Zh").has_value());   // non-zero trailing bits: not canonical
    BOOST_TEST(!base64url_decode("Z").has_value());    // impossible length
    BOOST_TEST(!base64url_decode("Zm+v").has_value()); // standard alphabet
    BOOST_TEST(!base64url_decode("Zm9 v").has_value());
}

BOOST_AUTO_TEST_CASE(fingerprint_is_sha256_of_the_spki)
{
    auto const key = KeyPair::from_pem(rfc8410_key);
    BOOST_REQUIRE(key.has_value());
    BOOST_TEST(key->fingerprint().to_string() == rfc8410_fingerprint);
}

BOOST_AUTO_TEST_CASE(generated_keys_survive_pem)
{
    auto const a = KeyPair::generate();
    auto const b = KeyPair::generate();
    BOOST_REQUIRE(a.has_value());
    BOOST_REQUIRE(b.has_value());
    BOOST_TEST((a->fingerprint() != b->fingerprint()));
    BOOST_TEST(!a->fingerprint().is_zero());

    auto const pem = a->private_pem();
    BOOST_REQUIRE(pem.has_value());
    BOOST_TEST(pem->starts_with("-----BEGIN PRIVATE KEY-----"));
    auto const reloaded = KeyPair::from_pem(*pem);
    BOOST_REQUIRE(reloaded.has_value());
    BOOST_TEST((reloaded->fingerprint() == a->fingerprint()));
}

BOOST_AUTO_TEST_CASE(bad_pem_is_refused)
{
    auto const garbage = KeyPair::from_pem("not a key");
    BOOST_REQUIRE(!garbage.has_value());
    BOOST_TEST((garbage.error().code == Errc::crypto));
}

BOOST_AUTO_TEST_CASE(fingerprint_text)
{
    auto const parsed = Fingerprint::parse(rfc8410_fingerprint);
    BOOST_REQUIRE(parsed.has_value());
    BOOST_TEST(parsed->to_string() == rfc8410_fingerprint);
    BOOST_TEST(!Fingerprint::parse("short").has_value());
    BOOST_TEST(!Fingerprint::parse(std::string(43, '*')).has_value());
}

BOOST_AUTO_TEST_CASE(tls_context_from_a_key)
{
    auto const key = KeyPair::generate();
    BOOST_REQUIRE(key.has_value());
    auto const context = make_tls_context(*key);
    BOOST_REQUIRE(context.has_value());
    BOOST_TEST(*context != nullptr);
    BOOST_TEST(!make_tls_context(KeyPair{}).has_value());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(invitation)

BOOST_AUTO_TEST_CASE(round_trip)
{
    auto const key = Fingerprint::parse(rfc8410_fingerprint);
    BOOST_REQUIRE(key.has_value());
    for (std::string_view const host : {"192.168.1.10", "auth.example.org", "::1", "fe80::1:2"})
    {
        Invitation const invitation{std::string{host}, 3725, "q2Yb3cVhQ0mWb4m5xF9h1w", *key};
        auto const line = invitation.to_string();
        BOOST_REQUIRE(line.has_value());
        BOOST_TEST(line->starts_with("cmlink1/"));
        BOOST_TEST(line->find(' ') == std::string::npos);
        auto const parsed = Invitation::parse(*line);
        BOOST_REQUIRE(parsed.has_value());
        BOOST_TEST((*parsed == invitation));
    }
}

BOOST_AUTO_TEST_CASE(known_line)
{
    // The example of Invitation.h.
    auto const parsed = Invitation::parse("cmlink1/192.168.1.10:3725/q2Yb3cVhQ0mWb4m5xF9h1w/"
                                          "oekVYFTgT6yJmunydRMs3Ael28TqLCrTof_G4NJTaB8/PZpJ-A");
    BOOST_REQUIRE(parsed.has_value());
    BOOST_TEST(parsed->host == "192.168.1.10");
    BOOST_TEST(parsed->port == 3725);
    BOOST_TEST(parsed->server_key.to_string() == rfc8410_fingerprint);
}

BOOST_AUTO_TEST_CASE(damaged_lines)
{
    auto const key = *Fingerprint::parse(rfc8410_fingerprint);
    auto const line = *Invitation{"pc1", 3725, "q2Yb3cVhQ0mWb4m5xF9h1w", key}.to_string();

    auto damaged = line;
    damaged[damaged.find("q2Yb")] = 'Q'; // one character of the token
    auto const parsed = Invitation::parse(damaged);
    BOOST_REQUIRE(!parsed.has_value());
    BOOST_TEST((parsed.error() == InvitationError::bad_check));

    BOOST_TEST(!Invitation::parse(line.substr(0, line.size() - 1)).has_value()); // cut
    BOOST_TEST(!Invitation::parse(line + "/x").has_value());                     // extra part
    BOOST_TEST((Invitation::parse("cmlink2/" + line.substr(8)).error() == InvitationError::bad_format));
    BOOST_TEST((Invitation::parse("").error() == InvitationError::bad_format));
}

BOOST_AUTO_TEST_CASE(invalid_fields_cannot_be_written)
{
    auto const key = *Fingerprint::parse(rfc8410_fingerprint);
    BOOST_TEST((Invitation{"pc/1", 3725, "q2Yb3cVhQ0mWb4m5xF9h1w", key}.to_string().error() ==
                InvitationError::bad_host));
    BOOST_TEST((Invitation{"pc1", 0, "q2Yb3cVhQ0mWb4m5xF9h1w", key}.to_string().error() ==
                InvitationError::bad_port));
    BOOST_TEST((Invitation{"pc1", 3725, "short", key}.to_string().error() == InvitationError::bad_token));
    BOOST_TEST((Invitation{"pc1", 3725, "not base64 at all!!", key}.to_string().error() ==
                InvitationError::bad_token));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(tokens)

BOOST_AUTO_TEST_CASE(single_use_and_expiry)
{
    TokenStore store;
    auto const now = TokenStore::Clock::now();
    auto const token = store.issue(PeerRole::game, now + std::chrono::hours{1});
    BOOST_REQUIRE(token.has_value());
    BOOST_TEST(token->size() == 22u);

    auto const first = store.redeem(*token, now);
    BOOST_REQUIRE(first.has_value());
    BOOST_TEST((*first == PeerRole::game));
    auto const second = store.redeem(*token, now);
    BOOST_REQUIRE(!second.has_value());
    BOOST_TEST((second.error() == Refusal::used_token));

    auto const late = store.issue(PeerRole::auth, now + std::chrono::seconds{1});
    BOOST_REQUIRE(late.has_value());
    auto const expired = store.redeem(*late, now + std::chrono::seconds{2});
    BOOST_REQUIRE(!expired.has_value());
    BOOST_TEST((expired.error() == Refusal::expired_token));

    auto const unknown = store.redeem("AAAAAAAAAAAAAAAAAAAAAA", now);
    BOOST_REQUIRE(!unknown.has_value());
    BOOST_TEST((unknown.error() == Refusal::unknown_token));

    store.purge(now + std::chrono::hours{2});
    BOOST_TEST(store.size() == 0u);
}

BOOST_AUTO_TEST_CASE(tokens_are_stored_hashed)
{
    BOOST_TEST((hash_token("abc") == sha256(std::string_view{"abc"})));
    BOOST_TEST((hash_token("abc") != hash_token("abd")));
    auto const a = new_token();
    auto const b = new_token();
    BOOST_REQUIRE(a.has_value() && b.has_value());
    BOOST_TEST(*a != *b);
    BOOST_TEST(is_base64url(*a));
}

BOOST_AUTO_TEST_CASE(memory_authority_pins_on_enrolment)
{
    MemoryAuthority authority;
    auto const key = Fingerprint::parse(rfc8410_fingerprint);
    BOOST_REQUIRE(key.has_value());
    BOOST_TEST(!authority.find(*key).has_value());
    auto const token = authority.invite(PeerRole::game);
    BOOST_REQUIRE(token.has_value());
    auto const peer = authority.enrol(*token, *key, "pc2");
    BOOST_REQUIRE(peer.has_value());
    BOOST_TEST(peer->name == "pc2");
    auto const found = authority.find(*key);
    BOOST_REQUIRE(found.has_value());
    BOOST_TEST(found->id == peer->id);
    BOOST_TEST(authority.revoke(*key));
    BOOST_TEST(!authority.find(*key).has_value());
}

BOOST_AUTO_TEST_CASE(files_for_their_owner)
{
    cm::test::TempDir const place{"cm_link_files"};
    auto const dir = place / "a" ;
    BOOST_REQUIRE(files::make_private_dir(dir / "b").has_value());
    BOOST_TEST(files::make_private_dir(dir / "b").has_value()); // already there
    BOOST_TEST(!files::open_to_others(dir / "b"));
    auto const file = dir / "b" / "secret";
    for (std::string const text : {"one\n", "another, longer\n", ""})
    {
        BOOST_REQUIRE(files::write_private(file, text).has_value());
        BOOST_TEST(!files::open_to_others(file));
        auto const back = files::read(file, 100);
        BOOST_REQUIRE(back.has_value());
        BOOST_TEST(*back == text);
    }
    BOOST_TEST(std::distance(std::filesystem::directory_iterator{dir / "b"}, {}) == 1); // no temporary file left
    BOOST_TEST(files::make_private(file));
    BOOST_TEST(!files::write_private(dir / "nowhere" / "secret", "x").has_value());
}

BOOST_AUTO_TEST_SUITE_END()
