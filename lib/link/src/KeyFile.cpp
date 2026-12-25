// SPDX-License-Identifier: MIT
#include <cm/link/KeyFile.h>

#include <cm/link/PrivateFiles.h>

#include <format>
#include <system_error>

namespace cm::link
{

namespace
{

constexpr std::size_t max_key_file = 16 * 1024;

} // namespace

cm::expected<KeyFile, std::string> load_or_create_key(std::filesystem::path const& file)
{
    KeyFile out{};
    std::error_code ec;
    if (std::filesystem::exists(file, ec))
    {
        if (files::open_to_others(file))
        {
            if (files::make_private(file))
                out.warnings.push_back(std::format("{} was open to other users: made private (0600)", file.string()));
            else
                out.warnings.push_back(std::format("{} is open to other users: 'chmod 600 {}' is advised",
                    file.string(), file.string()));
        }
        auto const pem = files::read(file, max_key_file);
        if (!pem)
            return cm::unexpected(pem.error());
        auto key = KeyPair::from_pem(*pem);
        if (!key)
            return cm::unexpected(std::format("{} is not an Ed25519 private key ({}); it is left as it is: move it "
                                              "away to make a new key (whoever knows the old one will need a new invitation)",
                file.string(), key.error().message));
        out.key = std::move(*key);
        return out;
    }
    if (ec)
        return cm::unexpected(std::format("cannot look at {}: {}", file.string(), ec.message()));

    auto key = KeyPair::generate();
    if (!key)
        return cm::unexpected("cannot make a key pair: " + key.error().message);
    auto const pem = key->private_pem();
    if (!pem)
        return cm::unexpected("cannot write the key pair: " + pem.error().message);
    if (auto const written = files::write_private(file, *pem); !written)
        return cm::unexpected(written.error());
    out.key = std::move(*key);
    out.created = true;
    return out;
}

} // namespace cm::link
