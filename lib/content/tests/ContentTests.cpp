// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_content
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/test/included/unit_test.hpp>

#include <cm/content/Content.h>
#include <cm/content/Custom.h>
#include <cm/test/TempDir.h>

#include "../src/Base.h"
#include "../src/Download.h"
#include "../src/Zip.h"

#include <openssl/evp.h>
#include <openssl/x509.h>
#include <zlib.h>

#include <atomic>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

using namespace cm::content;
namespace asio = boost::asio;
namespace fs = std::filesystem;
using asio::ip::tcp;
using namespace std::chrono_literals;

namespace
{

void put(fs::path const& file, std::string_view text)
{
    fs::create_directories(file.parent_path());
    std::ofstream{file, std::ios::binary} << text;
}

std::string get(fs::path const& file)
{
    std::ifstream in{file, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, {}};
}

bool has(std::string const& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

// It does not get smaller in a zip.
std::string noise(std::size_t size)
{
    std::string text;
    auto const letters = std::string_view{"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-"};
    for (unsigned int x = 1; text.size() < size; x = x * 1103515245U + 12345U)
        text += letters[(x >> 16U) % 64U];
    return text;
}

std::string little(std::uint64_t value, int size)
{
    std::string text;
    for (int i = 0; i < size; ++i)
        text += static_cast<char>(value >> (8 * i));
    return text;
}

std::string zip_of(std::vector<std::pair<std::string, std::string>> const& files, bool deflated = true)
{
    std::string zip, list;
    for (auto const& [name, plain] : files)
    {
        std::string packed = plain;
        if (deflated)
        {
            packed.resize(compressBound(static_cast<uLong>(plain.size())) + 64);
            z_stream stream{};
            BOOST_REQUIRE(deflateInit2(&stream, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
            std::string in = plain;
            stream.next_in = reinterpret_cast<Bytef*>(in.data());
            stream.avail_in = static_cast<uInt>(in.size());
            stream.next_out = reinterpret_cast<Bytef*>(packed.data());
            stream.avail_out = static_cast<uInt>(packed.size());
            BOOST_REQUIRE(deflate(&stream, Z_FINISH) == Z_STREAM_END);
            packed.resize(packed.size() - stream.avail_out);
            deflateEnd(&stream);
        }
        auto const crc = crc32(0, reinterpret_cast<Bytef const*>(plain.data()), static_cast<uInt>(plain.size()));
        auto const common = little(0, 2) + little(deflated ? 8 : 0, 2) + little(0, 4) + little(crc, 4) + little(packed.size(), 4) + little(plain.size(), 4) + little(name.size(), 2) + little(0, 2);
        auto const at = zip.size();
        zip += std::string{"PK\3\4", 4} + little(20, 2) + common + name + packed;
        list += std::string{"PK\1\2", 4} + little(20, 2) + little(20, 2) + common + little(0, 2) + little(0, 2) + little(0, 2) + little(0, 4) + little(at, 4) + name;
    }
    auto const at = zip.size();
    return zip + list + std::string{"PK\5\6", 4} + little(0, 4) + little(files.size(), 2) + little(files.size(), 2) + little(list.size(), 4) + little(at, 4) + little(0, 2);
}

// The bytes of a database of the world.
std::string world(std::string const& schema, std::string const& content, std::string const& seller = "Innkeeper")
{
    cm::test::TempDir const dir{"cm_content_world"};
    {
        Base base;
        BOOST_REQUIRE(base.open(dir / "w.db", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE));
        BOOST_REQUIRE(base.execute(("CREATE TABLE db_version (version TEXT, `required_" + schema + "` INTEGER, `content_" + content + "` INTEGER);"
                                    "CREATE TABLE npc (entry INTEGER PRIMARY KEY, name TEXT); INSERT INTO npc VALUES (1, '" + seller + "')").c_str()));
    }
    return get(dir / "w.db");
}

// Files on http://127.0.0.1, or https://localhost
class Server
{
public:
    explicit Server(asio::ssl::context* tls = nullptr) : m_tls{tls}, m_acceptor{m_io, {asio::ip::address_v4::loopback(), 0}}
    {
        m_thread = std::thread{[this] { serve(); }};
    }
    ~Server()
    {
        m_stop = true;
        boost::system::error_code ignored;
        tcp::socket last{m_io};
        last.connect(m_acceptor.local_endpoint(), ignored);
        m_thread.join();
    }

    void set(std::string const& path, std::string body, std::string status = "200 OK")
    {
        std::lock_guard const lock{m_mutex};
        m_files["/" + path] = {std::move(status), std::move(body)};
    }
    void cut_after(std::size_t size) { m_cut = size; }
    void ranges(bool ranges) { m_ranges = ranges; }
    void silent(bool silent) { m_silent = silent; }
    [[nodiscard]] std::string address(std::string const& host = "127.0.0.1") const
    {
        return (m_tls != nullptr ? "https://" : "http://") + host + ":" + std::to_string(m_acceptor.local_endpoint().port());
    }
    [[nodiscard]] int asked() const { return m_asked; }

    void publish(std::string const& schema, std::string const& content, std::string const& date, std::string const& database)
    {
        auto const zip = zip_of({{"tbcmangos.sqlite", database}});
        set("w-" + schema + ".zip", zip);
        set("w-" + schema + ".txt", "schema = " + schema + "\r\ncontent = " + content + "\r\ndate = " + date + "\r\nsize = " + std::to_string(zip.size()) + "\r\nsha256 = " + sha256_of(zip) + "\r\n");
    }

private:
    template <typename Stream>
    void answer(Stream& stream)
    {
        boost::system::error_code error;
        std::string request;
        asio::read_until(stream, asio::dynamic_buffer(request), "\r\n\r\n", error);
        if (error)
            return;
        ++m_asked;
        for (int i = 0; m_silent && !m_stop && i < 500; ++i)
            std::this_thread::sleep_for(10ms);
        auto const begin = request.find(' ') + 1;
        std::pair<std::string, std::string> file{"404 Not Found", ""};
        {
            std::lock_guard const lock{m_mutex};
            if (auto const found = m_files.find(request.substr(begin, request.find(' ', begin) - begin)); found != m_files.end())
                file = found->second;
        }
        if (auto const range = request.find("Range: bytes="); m_ranges && range != std::string::npos && file.first.starts_with("200"))
            file = {"206 Partial Content", file.second.substr(std::stoul(request.substr(range + 13)))};
        auto text = "HTTP/1.1 " + file.first + "\r\n" + (file.first.starts_with("302") ? "Location: " + file.second + "\r\nContent-Length: 0\r\n\r\n" : "Content-Length: " + std::to_string(file.second.size()) + "\r\n\r\n" + file.second);
        if (m_cut > 0 && text.size() > m_cut)
            text.resize(m_cut);
        asio::write(stream, asio::buffer(text), error);
    }
    void serve()
    {
        while (!m_stop)
        {
            boost::system::error_code error;
            tcp::socket socket{m_io};
            m_acceptor.accept(socket, error);
            if (error || m_stop)
                continue;
            if (m_tls == nullptr)
            {
                answer(socket);
                continue;
            }
            asio::ssl::stream<tcp::socket> stream{std::move(socket), *m_tls};
            stream.handshake(asio::ssl::stream_base::server, error);
            if (!error)
                answer(stream);
        }
    }

    asio::ssl::context* m_tls;
    asio::io_context m_io;
    tcp::acceptor m_acceptor;
    std::mutex m_mutex;
    std::map<std::string, std::pair<std::string, std::string>> m_files;
    std::atomic<std::size_t> m_cut{0};
    std::atomic<bool> m_silent{false}, m_stop{false}, m_ranges{true};
    std::atomic<int> m_asked{0};
    std::thread m_thread;
};

struct Folder
{
    cm::test::TempDir dir{"cm_content"};
    fs::path database = dir / "world.db";
    std::string said;
    std::string asked;
    std::optional<std::size_t> answer;
    std::string address;

    Options options(std::string const& schema)
    {
        Options o;
        o.database = database;
        o.published_name = "w";
        o.schema = schema;
        o.address = address;
        o.look_limit = 2s;
        o.retry_after = 1ms;
        o.command = "server --world";
        o.say = [this](Level level, std::string const& text) { said += (level == Level::problem ? "! " : "") + text + "\n"; };
        o.ask = [this](std::string const& question, std::vector<std::string> const&, std::size_t) { asked += question; return answer; };
        return o;
    }
    // The error; empty when it went well.
    std::string start(std::string const& schema, Action action = Action::none)
    {
        said.clear();
        asked.clear();
        auto o = options(schema);
        o.action = action;
        auto const done = prepare(o);
        return done ? "" : done.error();
    }
    std::string value(std::string const& sql, fs::path const& file = {})
    {
        Base base;
        BOOST_REQUIRE(base.open(file.empty() ? database : file, SQLITE_OPEN_READWRITE));
        return base.text(sql).value_or("(none)");
    }
    void change(std::string const& sql)
    {
        Base base;
        BOOST_REQUIRE(base.open(database, SQLITE_OPEN_READWRITE));
        BOOST_REQUIRE_MESSAGE(base.execute(sql.c_str()), base.error());
    }
    std::string npc(int entry) { return value("SELECT name FROM npc WHERE entry = " + std::to_string(entry)); }
    void file(std::string const& name, std::string const& text) { put(dir / ("custom/world/" + name), text); }
    std::vector<Change> changes() { return list_changes(custom_database(database), "world").value(); }
    int count(std::string_view part)
    {
        int n = 0;
        for (auto const& one : fs::directory_iterator{dir.path()})
            n += has(one.path().filename().string(), part);
        return n;
    }
};

struct Installed : Folder
{
    Server server;
    Installed()
    {
        address = server.address();
        server.publish("s1", "c1", "2026-01-01", world("s1", "c1"));
        BOOST_REQUIRE_EQUAL(start("s1"), "");
    }
};

} // namespace

BOOST_AUTO_TEST_CASE(zip_reads_what_it_should)
{
    cm::test::TempDir const dir;
    std::string big(3'000'000, 'x');
    for (std::size_t i = 0; i < big.size(); i += 7)
        big[i] = static_cast<char>(i * 31 >> 3);
    for (bool const deflated : {true, false})
    {
        put(dir / "a.zip", zip_of({{"readme.txt", "hello"}, {"in/World.SQLITE", big}}, deflated));
        BOOST_REQUIRE(unzip_database(dir / "a.zip", dir / "out").has_value());
        BOOST_TEST((get(dir / "out") == big));
    }
    auto const good = get(dir / "a.zip");
    auto const refused = [&](std::string const& bytes, std::string_view why) {
        put(dir / "b.zip", bytes);
        auto const done = unzip_database(dir / "b.zip", dir / "out");
        BOOST_TEST_REQUIRE(!done.has_value());
        BOOST_TEST(has(done.error(), why), done.error());
    };
    refused("", "not a zip");
    refused("hello, this is not a zip but a text long enough", "not a zip");
    refused(good.substr(0, good.size() / 2), "not a zip");
    refused(zip_of({{"readme.txt", "hello"}}), "no database");
    refused(zip_of({{"a.db", "1"}, {"b.db", "2"}}), "several");
    auto damaged = good;
    damaged[good.size() / 2] = static_cast<char>(damaged[good.size() / 2] ^ 1);
    refused(damaged, "damaged");
    BOOST_TEST(!unzip_database(dir / "none.zip", dir / "out").has_value());
}

// Whatever the bytes are: an error, or the right file.
BOOST_AUTO_TEST_CASE(zip_damaged_anywhere)
{
    cm::test::TempDir const dir;
    std::string const plain = "a small database, a small database, a small database";
    auto const good = zip_of({{"a.db", plain}});
    for (std::size_t i = 0; i < good.size(); ++i)
        for (int const bit : {1, 0x80, 0xFF})
        {
            auto bad = good;
            bad[i] = static_cast<char>(bad[i] ^ bit);
            put(dir / "a.zip", bad);
            if (unzip_database(dir / "a.zip", dir / "out"))
                BOOST_TEST_REQUIRE(get(dir / "out") == plain);
        }
}

BOOST_AUTO_TEST_CASE(download_follows_and_refuses)
{
    Server server;
    std::string text;
    auto const take = [&](std::string_view part) { return text.append(part), true; };
    DownloadLimits const limits{.size = 1000, .silence = 5s};
    server.set("a", "the file");
    server.set("moved", server.address() + "/a", "302 Found");
    server.set("loop", server.address() + "/loop", "302 Found");
    server.set("away", "ftp://example.org/a", "302 Found");
    server.set("big", std::string(1001, 'x'));
    BOOST_REQUIRE(download(server.address() + "/moved", limits, take).has_value());
    BOOST_TEST(text == "the file");
    BOOST_TEST(download(server.address() + "/none", limits, take).error().missing);
    BOOST_TEST(has(download(server.address() + "/loop", limits, take).error().text, "redirections"));
    BOOST_TEST(has(download(server.address() + "/away", limits, take).error().text, "not an address"));
    BOOST_TEST(has(download(server.address() + "/big", limits, take).error().text, "larger"));
    for (auto const* const wrong : {"", "ftp://a/b", "https://", "https://user@host/x", "https://a b/", "https://127.0.0.1:port/"})
        BOOST_TEST(!download(wrong, limits, take).has_value(), wrong);
    server.cut_after(60);
    BOOST_TEST(!download(server.address() + "/big", limits, take).has_value());
}

BOOST_AUTO_TEST_CASE(download_does_not_wait_for_ever)
{
    Server server;
    server.set("a", "the file");
    server.silent(true);
    auto const take = [](std::string_view) { return true; };
    auto const begin = std::chrono::steady_clock::now();
    BOOST_TEST(has(download(server.address() + "/a", {.size = 9, .silence = 200ms}, take).error().text, "in time"));
    BOOST_TEST(has(download(server.address() + "/a", {.size = 9, .whole = 200ms}, take).error().text, "in time"));
    BOOST_TEST((std::chrono::steady_clock::now() - begin < 20s)); // two silences of 5 s at most
}

BOOST_AUTO_TEST_CASE(download_with_https)
{
    // Nobody knows this certificate: it is not verified
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> const key{EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"), EVP_PKEY_free};
    std::unique_ptr<X509, decltype(&X509_free)> const cert{X509_new(), X509_free};
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
    X509_set_pubkey(cert.get(), key.get());
    // Not that of the certificate, which cannot be changed any more with OpenSSL 4
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> const name{X509_NAME_new(), X509_NAME_free};
    X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, reinterpret_cast<unsigned char const*>("test"), -1, -1, 0);
    X509_set_subject_name(cert.get(), name.get());
    X509_set_issuer_name(cert.get(), name.get());
    BOOST_REQUIRE(X509_sign(cert.get(), key.get(), EVP_sha256()) > 0);
    asio::ssl::context tls{asio::ssl::context::tls_server};
    SSL_CTX_use_certificate(tls.native_handle(), cert.get());
    SSL_CTX_use_PrivateKey(tls.native_handle(), key.get());
    Server server{&tls};
    server.set("a", "the file");
    std::string text;
    auto const done = download(server.address("localhost") + "/a", {.size = 99, .silence = 5s}, [&](std::string_view part) { return text.append(part), true; });
    BOOST_TEST(done.has_value(), (done ? "" : done.error().text));
    BOOST_TEST(text == "the file");
}

BOOST_FIXTURE_TEST_CASE(nothing_there_it_is_installed, Folder)
{
    Server server;
    address = server.address() + "/";
    server.publish("s1", "c1", "2026-01-01", world("s1", "c1"));
    database = dir / "new folder/é/world.db";
    std::uint64_t last = 0, total = 0;
    auto o = options("s1");
    o.progress = [&](std::uint64_t done, std::uint64_t all) { last = done, total = all; };
    auto const done = prepare(o);
    BOOST_TEST_REQUIRE(done.has_value(), (done ? "" : done.error()));
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(last == total);
    BOOST_TEST(total > 0U);
    BOOST_TEST(asked.empty());
    auto const before = server.asked();
    BOOST_TEST(start("s1") == ""); // the next start only looks for a newer content
    BOOST_TEST(server.asked() == before + 1);
    BOOST_TEST(said == "");
}

BOOST_FIXTURE_TEST_CASE(nothing_there_and_it_cannot_be, Folder)
{
    Server server;
    BOOST_TEST(has(start("s1"), "Put w-s1.zip beside"));
    address = server.address();
    BOOST_TEST(has(start("s1"), "is not published yet"));
    server.set("w-s1.txt", "rubbish");
    BOOST_TEST(has(start("s1"), "not what this program expects"));
    auto const good = world("s1", "c1");
    server.publish("s1", "c1", "2026-01-01", good);
    server.set("w-s1.zip", zip_of({{"a.db", good + "x"}}));
    BOOST_TEST(!start("s1").empty());
    server.publish("s1", "c1", "2026-01-01", world("s2", "c1")); // published under a wrong name
    BOOST_TEST(has(start("s1"), "its version is s2"));
    server.publish("s1", "c1", "2026-01-01", good);
    server.publish("s1", "c1", "2026-01-01", world("s1", "c1", noise(20000)));
    server.ranges(false);
    server.cut_after(2000);
    BOOST_TEST(has(start("s1"), "cannot be downloaded"));
    BOOST_TEST(!fs::exists(database));
    BOOST_TEST(count(".part") + count(".new") + count(".ready") == 0);
    server.ranges(true); // the same, with a server that can go on
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(has(said, "It goes on"));
    fs::remove(database);
    fs::remove(dir / "w-s1.zip");
    server.cut_after(0);
    database = dir / "127.0.0.1"; // the address of a server, not whole
    BOOST_TEST(has(start("s1"), "does not exist"));
    BOOST_TEST(!fs::exists(database));
}

BOOST_FIXTURE_TEST_CASE(a_zip_put_there_by_hand, Folder)
{
    put(dir / "w-s1.zip", zip_of({{"tbcmangos.sqlite", world("s1", "c1")}}));
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Innkeeper");
    put(dir / "w-s2.zip", zip_of({{"tbcmangos.sqlite", world("s2", "c1", "Two")}}));
    BOOST_TEST(start("s2") == "");
    BOOST_TEST(npc(1) == "Two");
    BOOST_TEST(fs::exists(dir / "w-s1.zip")); // the user's
}

BOOST_FIXTURE_TEST_CASE(another_schema, Installed)
{
    change("PRAGMA journal_mode = WAL; UPDATE npc SET name = 'Mine'");
    BOOST_TEST(has(start("s2"), "is not published yet")); // too recent a program
    BOOST_TEST(npc(1) == "Mine");
    server.publish("s2", "c1", "2026-01-02", world("s2", "c1", "Two"));
    BOOST_TEST(start("s2") == "");
    BOOST_TEST(npc(1) == "Two");
    BOOST_TEST(value("SELECT name FROM npc", dir / "world.before-s1.db") == "Mine");
    BOOST_TEST(!fs::exists(dir / "w-s1.zip")); // ours
    change("UPDATE npc SET name = 'Mine too'");
    address.clear(); // no need of a network for that
    BOOST_TEST(start("s1") == ""); // an older program again: it takes its own back
    BOOST_TEST(npc(1) == "Mine");
    BOOST_TEST(start("s2") == "");
    BOOST_TEST(npc(1) == "Mine too");
    BOOST_TEST(count(".before") == 1);
}

// The SQLite of macOS leaves them when a database is closed.
BOOST_FIXTURE_TEST_CASE(files_left_beside_the_old_one, Installed)
{
    server.publish("s2", "c1", "2026-01-02", world("s2", "c1", "Two"));
    put(dir / "world.db-shm", "left there");
    BOOST_TEST(start("s2") == "");
    BOOST_TEST(npc(1) == "Two");
    BOOST_TEST(count("-shm") + count("-wal") == 0);
    BOOST_TEST(count(".before") == 1);
}

BOOST_FIXTURE_TEST_CASE(used_by_another_program, Installed)
{
    server.publish("s2", "c1", "2026-01-02", world("s2", "c1", "Two"));
    Base other;
    BOOST_REQUIRE(other.open(database, SQLITE_OPEN_READWRITE));
    BOOST_REQUIRE(other.execute("PRAGMA journal_mode = WAL"));
    BOOST_REQUIRE(other.text("SELECT name FROM npc").has_value());
    BOOST_TEST(has(start("s2"), "another program uses it"));
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(count(".before") + count(".ready") == 0);
}

BOOST_FIXTURE_TEST_CASE(stopped_between_the_two_last_steps, Installed)
{
    fs::rename(database, dir / "world.before-s0.db");
    put(dir / "world.db.ready", world("s1", "c1", "Ready"));
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Ready");
}

BOOST_FIXTURE_TEST_CASE(one_that_we_did_not_install, Folder)
{
    Server server;
    address = server.address();
    server.publish("s2", "c1", "2026-01-01", world("s2", "c1", "Two"));
    for (auto const& mine : {world("s1", "c1", "Mine"), std::string{"not a database"}, std::string{}})
    {
        put(database, mine);
        BOOST_TEST(has(start("s2"), "Nothing was changed"));
        BOOST_TEST((get(database) == mine));
        BOOST_TEST(!asked.empty());
        answer = 1;
        BOOST_TEST(start("s2") == "");
        BOOST_TEST(npc(1) == "Two");
        answer.reset();
    }
    BOOST_TEST(count(".before") == 3);
    put(database, world("s2", "c0", "Mine")); // the right version: it is not our business
    BOOST_TEST(start("s2") == "");
    BOOST_TEST(npc(1) == "Mine");
    BOOST_TEST(said.empty());
}

BOOST_FIXTURE_TEST_CASE(a_newer_content_is_offered_once, Installed)
{
    server.publish("s1", "c1", "2026-01-05", world("s1", "c1", "Other")); // published again every day: nothing new
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(asked.empty());
    server.publish("s1", "c2", "2026-01-06", world("s1", "c2", "Newer"));
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(has(asked, "c2, of 2026-01-06"));
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(asked.empty());
    BOOST_TEST(has(said, "server --world update"));
    server.publish("s1", "c3", "2026-01-07", world("s1", "c3", "Third"));
    answer = 0;
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Third");
    server.publish("s1", "c4", "2026-01-08", world("s1", "c4", "Fourth"));
    answer.reset();
    BOOST_TEST(start("s1", Action::update) == "");
    BOOST_TEST(npc(1) == "Fourth");
    BOOST_TEST(asked.empty());
    BOOST_TEST(count("before-s1") == 2);
    BOOST_TEST(start("s1", Action::update) == "");
    BOOST_TEST(has(said, "already the newest"));
    server.publish("s1", "c5", "2026-01-09", world("s1", "c5", "Fifth"));
    server.set("w-s1.zip", "rubbish");
    BOOST_TEST(start("s1", Action::update) == ""); // the present one is used
    BOOST_TEST(has(said, "! The world was not updated"));
    BOOST_TEST(npc(1) == "Fourth");
}

BOOST_FIXTURE_TEST_CASE(no_network_does_not_stop_a_server, Installed)
{
    server.silent(true);
    auto o = options("s1");
    o.look_limit = 200ms;
    said.clear();
    BOOST_TEST(prepare(o).has_value());
    BOOST_TEST(said.empty());
}

BOOST_FIXTURE_TEST_CASE(files_of_changes, Installed)
{
    file("seller.sql", "\xEF\xBB\xBF-- A seller\r\n-- Asked by the guild;\r\n--\r\n-- to be removed\r\nDELETE FROM npc WHERE entry = 2;\r\nINSERT INTO npc VALUES (2, 'L''orc; -- x');\r\n");
    file("plain.sql", "UPDATE npc SET name = name || '!' WHERE entry = 1");
    file("notes.txt", "not a change");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(2) == "L'orc; -- x");
    BOOST_TEST(npc(1) == "Innkeeper!");
    BOOST_TEST(has(said, "2 changes of yours"));
    auto list = changes();
    BOOST_REQUIRE(list.size() == 2U);
    BOOST_TEST(list[0].title == "plain");
    BOOST_TEST(list[1].title == "A seller");
    BOOST_TEST(list[1].comment == "Asked by the guild;\n\nto be removed");
    BOOST_TEST(list[1].origin == "file");

    BOOST_TEST(start("s1") == ""); // never twice
    BOOST_TEST(npc(1) == "Innkeeper!");
    BOOST_TEST(said.empty());
    file("plain.sql", "UPDATE npc SET name = name || '!' WHERE entry = 1"); // written again, the same
    file("copy of plain.sql", "UPDATE npc SET name = name || '!' WHERE entry = 1\n");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Innkeeper!");
    BOOST_TEST(has(said, "the same as the change plain"));
    BOOST_TEST(changes().size() == 2U);

    file("seller.sql", "DELETE FROM npc WHERE entry = 2;\nINSERT INTO npc VALUES (2, 'New')"); // changed
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(2) == "New");
    BOOST_TEST(npc(1) == "Innkeeper!");
    BOOST_TEST(changes().size() == 2U);

    server.publish("s2", "c1", "2026-01-02", world("s2", "c1")); // a new world: all of them again, once
    BOOST_TEST(start("s2") == "");
    BOOST_TEST(npc(2) == "New");
    BOOST_TEST(npc(1) == "Innkeeper!");
}

BOOST_FIXTURE_TEST_CASE(changes_with_mistakes, Installed)
{
    file("a.sql", "INSERT INTO npc VALUES (3, 'Three');\n\n-- the next one\nINSERT INTO npc VALUES (1, 'Again');");
    file("b.sql", "INSERT INTO npc VALUES (4, 'It\\'s');");
    file("c.sql", "INSERT INTO npc VALUES (5, 'Five'); COMMIT; INSERT INTO rubbish VALUES (1)");
    file("d.sql", "ATTACH DATABASE 'other.db' AS other");
    file("e.sql", "INSERT INTO npc VALUES (6, 'Six')");
    file("f.sql", "-- only words\n");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(has(said, "! The change a was not made, line 4: UNIQUE"));
    BOOST_TEST(has(said, "DELETE it first"));
    BOOST_TEST(has(said, "write '' and not \\'"));
    BOOST_TEST(has(said, "The change c was not made, line 1: BEGIN"));
    BOOST_TEST(value("SELECT count(*) FROM npc") == "2");
    BOOST_TEST(npc(6) == "Six");
    BOOST_TEST(has(changes()[0].error, "UNIQUE"));
    file("a.sql", "INSERT INTO npc VALUES (3, 'Three');");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(3) == "Three");
    BOOST_TEST(changes()[0].error == "");
}

BOOST_FIXTURE_TEST_CASE(changes_made_elsewhere, Installed)
{
    auto const custom = custom_database(database);
    file("one.sql", "INSERT INTO npc VALUES (7, 'File')");
    BOOST_TEST(start("s1") == "");
    Change page;
    page.name = "ONE"; // the same name
    page.title = "From the page";
    page.sql = "REPLACE INTO npc VALUES (7, 'Page')";
    page.origin = "web";
    BOOST_REQUIRE(put_change(custom, "world", page).has_value());
    page.name = "two";
    page.sql = "INSERT INTO npc VALUES (8, 'Before'); INSERT INTO npc VALUES (9, now_text())";
    page.position = 5;
    BOOST_REQUIRE(put_change(custom, "world", page).has_value());
    auto o = options("s1");
    o.add_functions = [](sqlite3* base) {
        return sqlite3_create_function(base, "now_text", 0, SQLITE_UTF8, nullptr, [](sqlite3_context* context, int, sqlite3_value**) { sqlite3_result_text(context, "now", 3, SQLITE_STATIC); }, nullptr, nullptr) == SQLITE_OK;
    };
    BOOST_TEST(prepare(o).has_value());
    BOOST_TEST(npc(7) == "Page"); // the file, which did not change, does not come back over it
    BOOST_TEST(npc(9) == "now");
    BOOST_TEST(changes().size() == 2U);
    BOOST_TEST(changes()[0].name == "two");
    file("one.sql", "REPLACE INTO npc VALUES (7, 'File again')");
    BOOST_TEST(prepare(o).has_value());
    BOOST_TEST(npc(7) == "File again");
    BOOST_TEST(has(put_change(custom, "world", Change{}).error(), "needs a name"));
}

BOOST_FIXTURE_TEST_CASE(a_change_that_is_taken_out, Installed)
{
    auto const custom = custom_database(database);
    file("one.sql", "UPDATE npc SET name = 'Changed' WHERE entry = 1");
    file("two.sql", "INSERT INTO npc VALUES (2, 'Two')");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(!set_active(custom, "world", "none", false).has_value());
    BOOST_REQUIRE(set_active(custom, "world", "One", false).has_value());
    address.clear(); // the zip that was kept is enough
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(npc(2) == "Two");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(said.empty());
    BOOST_REQUIRE(set_active(custom, "world", "one", true).has_value());
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Changed");
    BOOST_TEST(count("before") == 1);
}

// Something is wrong with the new one.
BOOST_FIXTURE_TEST_CASE(put_the_old_one_back, Installed)
{
    BOOST_TEST(has(start("s1", Action::restore), "Nothing was changed"));
    file("one.sql", "INSERT INTO npc VALUES (2, 'File')");
    BOOST_TEST(start("s1") == "");
    change("INSERT INTO npc VALUES (3, 'In the game')");
    server.publish("s1", "c2", "2026-01-06", world("s1", "c2", "Bad"));
    BOOST_TEST(start("s1", Action::update) == "");
    BOOST_TEST(has(said, "server --world restore"));
    BOOST_TEST(npc(3) == "(none)");
    BOOST_TEST(start("s1", Action::restore) == "");
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(npc(3) == "In the game");
    BOOST_TEST(npc(2) == "File");
    answer = 0;
    BOOST_TEST(start("s1") == ""); // the bad one is not offered again
    BOOST_TEST(asked.empty());
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(start("s1", Action::restore) == ""); // and back
    BOOST_TEST(npc(1) == "Bad");
    BOOST_TEST(count("before") == 1);
    BOOST_TEST(has(start("s3", Action::restore), "version s1"));
}

BOOST_FIXTURE_TEST_CASE(put_a_clean_one, Installed)
{
    change("DELETE FROM npc");
    BOOST_TEST(start("s1", Action::repair) == "");
    BOOST_TEST(npc(1) == "Innkeeper");
    auto damaged = get(database);
    for (std::size_t i = 100; i < damaged.size(); ++i)
        damaged[i] = 'x';
    put(database, damaged);
    BOOST_TEST(has(start("s1"), "server --world repair"));
    put(dir / "w-s1.zip", "damaged too");
    BOOST_TEST(start("s1", Action::repair) == "");
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(count("before") == 2);
}

// The program is stopped after the first step of a return: the kept one is in .ready.
BOOST_FIXTURE_TEST_CASE(stopped_during_a_return, Installed)
{
    put(dir / "world.db.ready", world("s1", "c1", "Kept"));
    put(dir / "world.db.new", "half");
    put(dir / "w-s1.zip.part", "half");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(npc(1) == "Innkeeper");
    BOOST_TEST(value("SELECT name FROM npc", dir / "world.before-s1.db") == "Kept");
    BOOST_TEST(count(".new") + count(".part") + count(".ready") == 0);
}

BOOST_FIXTURE_TEST_CASE(what_is_said_to_help, Installed)
{
    file("bad.sql", "rubbish");
    file("good.sql", "UPDATE npc SET name = 'x'");
    BOOST_TEST(start("s1") == "");
    auto const text = describe(options("s1"));
    BOOST_TEST(has(text, "version     s1\n"), text);
    BOOST_TEST(has(text, "content     c1, of 2026-01-01"), text);
    BOOST_TEST(has(text, "file        good"), text);
    BOOST_TEST(has(text, "change      bad: NOT MADE, line 1"), text);
    BOOST_TEST(has(text, "change      good\n"), text);
    BOOST_TEST(has(describe(options("s2")), "not the one that is needed"));
    fs::remove(database);
    BOOST_TEST(has(describe(options("s1")), "it does not exist"));
    BOOST_TEST(!fs::exists(database));
}

BOOST_FIXTURE_TEST_CASE(a_custom_database_that_cannot_be_used, Installed)
{
    put(dir / "custom.db", std::string(5000, 'x'));
    file("one.sql", "INSERT INTO npc VALUES (2, 'File')");
    BOOST_TEST(start("s1") == "");
    BOOST_TEST(has(said, "custom.damaged.db"));
    BOOST_TEST(npc(2) == "File");
    {
        Base base;
        BOOST_REQUIRE(base.open(dir / "custom.db", SQLITE_OPEN_READWRITE));
        BOOST_REQUIRE(base.execute("PRAGMA user_version = 9"));
    }
    file("two.sql", "INSERT INTO npc VALUES (3, 'Two')");
    BOOST_TEST(start("s1") == ""); // the program starts
    BOOST_TEST(has(said, "later version"));
    BOOST_TEST(npc(2) == "File");
    BOOST_TEST(npc(3) == "(none)");
}
