#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <thread>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "media/TidalUrlFetchTask.hpp"
#include "media/stream/Operation.hpp"
#include "test_util/Unique.hpp"
#include "util/HttpClient.hpp"

using namespace tcng::media;

namespace {

std::string base64(const std::string& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const unsigned v = (static_cast<unsigned char>(in[i]) << 16) | (static_cast<unsigned char>(in[i + 1]) << 8) |
                           static_cast<unsigned char>(in[i + 2]);
        out += t[(v >> 18) & 63];
        out += t[(v >> 12) & 63];
        out += t[(v >> 6) & 63];
        out += t[v & 63];
    }
    if (i + 1 == in.size()) {
        const unsigned v = static_cast<unsigned char>(in[i]) << 16;
        out += t[(v >> 18) & 63];
        out += t[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == in.size()) {
        const unsigned v = (static_cast<unsigned char>(in[i]) << 16) | (static_cast<unsigned char>(in[i + 1]) << 8);
        out += t[(v >> 18) & 63];
        out += t[(v >> 12) & 63];
        out += t[(v >> 6) & 63];
        out += "=";
    }
    return out;
}

ServerInfo sampleServerInfo() {
    const auto j = nlohmann::json::parse(R"({
        "serverUrl": "https://api.example.com/v1",
        "authInfo": {
            "headerAuth": "Bearer APPTOKEN",
            "oauthServerInfo": {
                "serverUrl": "https://auth.example.com/oauth2/token",
                "authInfo": {"headerAuth": "x", "oauthParameters": {"accessToken": "ACC", "refreshToken": "REF"}},
                "httpHeaderFields": ["A: b"],
                "formParameters": {"Grant_Type": "switch_client", "scope": "r_usr"}
            }
        },
        "queryParameters": {"AudioQuality": "lossless", "countryCode": "us", "assetpresentation": "PREVIEW"},
        "httpHeaderFields": ["X-Foo: bar"]
    })");
    return ServerInfo::fromJson(j);
}

}  // namespace

TEST_CASE("ServerInfo::fromJson walks contentServerInfo and lower-cases map keys") {
    const ServerInfo si = sampleServerInfo();
    CHECK(si.serverUrl == "https://api.example.com/v1");
    CHECK(si.headerAuth == "Bearer APPTOKEN");
    CHECK(si.oauth.serverUrl == "https://auth.example.com/oauth2/token");
    CHECK(si.oauth.accessToken == "ACC");
    CHECK(si.oauth.refreshToken == "REF");
    CHECK(si.oauth.formParameters.at("grant_type") == "switch_client");
    CHECK(si.queryParameters.at("audioquality") == "lossless");
    CHECK(si.httpHeaderFields == std::vector<std::string>{"X-Foo: bar"});
}

TEST_CASE("stream URL request: path, header and query (defaults win, quality upper-cased)") {
    const ServerInfo si = sampleServerInfo();
    const tcng::util::HttpRequest req = TidalUrlFetchTask::buildStreamUrlRequest(si, "TOK", "12345", 0);
    CHECK(req.method == tcng::util::HttpMethod::Get);
    CHECK(req.url == "https://api.example.com/v1/tracks/12345/playbackinfopostpaywall");
    CHECK(req.headers == std::vector<std::string>{"authorization: Bearer TOK"});
    CHECK(tcng::util::HttpClient::buildUrl(req.url, req.query) ==
          "https://api.example.com/v1/tracks/12345/playbackinfopostpaywall"
          "?assetpresentation=FULL&audioquality=LOSSLESS&countrycode=us&playbackmode=STREAM");

    const tcng::util::HttpRequest video = TidalUrlFetchTask::buildStreamUrlRequest(si, "TOK", "9", 1);
    CHECK(video.url == "https://api.example.com/v1/videos/9/playbackinfopostpaywall");
    CHECK(video.query.at("videoquality") == "AUDIO_ONLY");
}

TEST_CASE("token switch request: POST form body sorted, defaults not overridden") {
    ServerInfo si = sampleServerInfo();
    si.oauth.formParameters["client_id"] = "ignored";
    const tcng::util::HttpRequest req = TidalUrlFetchTask::buildTokenSwitchUrlRequest(si, "APP", "CID");
    CHECK(req.method == tcng::util::HttpMethod::Post);
    CHECK(req.url == "https://auth.example.com/oauth2/token");
    CHECK(req.headers == std::vector<std::string>{"Content-Type: application/x-www-form-urlencoded"});
    CHECK(req.body == "access_token=APP&client_id=CID&grant_type=switch_client&scope=r_usr");
}

TEST_CASE("app token from headerAuth, accessToken fallback") {
    ServerInfo si;
    si.headerAuth = "Bearer abc";
    CHECK(TidalUrlFetchTask::appTokenFrom(si) == "abc");
    si.headerAuth = "abc";  // no "Bearer ": TCNG uses the whole value
    CHECK(TidalUrlFetchTask::appTokenFrom(si) == "abc");
    si.headerAuth.clear();
    si.oauth.accessToken = "acc";
    CHECK(TidalUrlFetchTask::appTokenFrom(si) == "acc");
    si.oauth.accessToken.clear();
    CHECK(TidalUrlFetchTask::appTokenFrom(si).empty());
}

TEST_CASE("token switch response parsing") {
    CHECK(TidalUrlFetchTask::parseTokenSwitchUrlRequest(R"({"access_token":"T1","expires_in":5})") == "T1");
    CHECK_FALSE(TidalUrlFetchTask::parseTokenSwitchUrlRequest(R"({"token":"T1"})"));
    CHECK_FALSE(TidalUrlFetchTask::parseTokenSwitchUrlRequest("not json"));
}

TEST_CASE("base64 decoding") {
    CHECK(TidalUrlFetchTask::decodeBase64(base64("hello world!")) == "hello world!");
    CHECK(TidalUrlFetchTask::decodeBase64(base64("ab")) == "ab");
    CHECK(TidalUrlFetchTask::decodeBase64(base64("a")) == "a");
    CHECK_FALSE(TidalUrlFetchTask::decodeBase64("ab$c"));
}

TEST_CASE("playbackinfo response with a BTS manifest -> AudioItem") {
    auto make = [](const std::string& codecs, const std::string& enc = "NONE") {
        const nlohmann::json manifest = {{"mimeType", "audio/flac"},
                                         {"codecs", codecs},
                                         {"encryptionType", enc},
                                         {"keyId", "KEY"},
                                         {"urls", {"https://cdn.example.com/a.flac?token=x"}}};
        const nlohmann::json body = {{"trackId", 1},
                                     {"audioMode", "STEREO"},
                                     {"audioQuality", "LOSSLESS"},
                                     {"manifestMimeType", "application/vnd.tidal.bts"},
                                     {"manifest", base64(manifest.dump())}};
        return body.dump();
    };
    AudioItem item;
    REQUIRE(TidalUrlFetchTask::parseStreamUrlRequest(make("flac"), item));
    CHECK(item.mediaformat == media_format::kFlac);
    CHECK(item.audioCodec == audio_codec::kFlac);
    CHECK(item.streamType == 0);
    CHECK(item.url == "https://cdn.example.com/a.flac?token=x");
    CHECK(item.keyId.empty());
    CHECK(item.customData == R"({"audioMode":"STEREO","audioQuality":"LOSSLESS"})");

    AudioItem aac;
    REQUIRE(TidalUrlFetchTask::parseStreamUrlRequest(make("mp4a.40.2", "OLD_AES"), aac));
    CHECK(aac.mediaformat == media_format::kAac);
    CHECK(aac.audioCodec == audio_codec::kAacLc);
    CHECK(aac.keyId == "KEY");

    AudioItem he;
    REQUIRE(TidalUrlFetchTask::parseStreamUrlRequest(make("mp4a.40.5"), he));
    CHECK(he.audioCodec == audio_codec::kHeAac);

    AudioItem mqa;
    REQUIRE(TidalUrlFetchTask::parseStreamUrlRequest(make("mqa"), mqa));
    CHECK(mqa.mediaformat == media_format::kUnknown);
    CHECK(mqa.audioCodec == audio_codec::kUnknown);

    AudioItem bad;
    CHECK_FALSE(TidalUrlFetchTask::parseStreamUrlRequest(R"({"manifest":"!!!"})", bad));
    CHECK_FALSE(TidalUrlFetchTask::parseStreamUrlRequest(R"({"nomanifest":1})", bad));
}

TEST_CASE("tcng::util::HttpClient helpers") {
    CHECK(tcng::util::HttpClient::buildUrl("https://x/y", {}) == "https://x/y");
    CHECK(tcng::util::HttpClient::buildUrl("https://x/y", {{"b", "2"}, {"a", "1"}}) == "https://x/y?a=1&b=2");
    CHECK(tcng::util::HttpClient::hostOf("https://api.tidal.com:443/v1/x") == "api.tidal.com:443");
    CHECK(tcng::util::HttpClient::hostOf("api.tidal.com") == "api.tidal.com");
    CHECK(tcng::util::HttpClient::statusFromCurlCode(0) == 200);
    CHECK(tcng::util::HttpClient::statusFromCurlCode(28) == 11);
    CHECK(tcng::util::HttpClient::statusFromCurlCode(60) == 99);
    CHECK(tcng::util::HttpClient::statusFromCurlCode(35) == 10);
    CHECK(tcng::util::HttpClient::statusFromCurlCode(42) == 20);
    CHECK(tcng::util::HttpClient::statusFromCurlCode(7) == 99);
}

namespace {

bool writeLoopbackCaPem(const std::string& path) {
    EVP_PKEY* key = EVP_RSA_gen(2048);
    if (!key)
        return false;
    X509* cert = X509_new();
    X509_set_version(cert, 2);  // v3 for extensions
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -60);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, key);
    X509_NAME* name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_set_issuer_name(cert, name);
    X509_NAME_free(name);

    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);
    auto addExt = [&](int nid, const char* value) {
        if (X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value)) {
            X509_add_ext(cert, ext, -1);
            X509_EXTENSION_free(ext);
        }
    };
    addExt(NID_basic_constraints, "critical,CA:TRUE");
    addExt(NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
    X509_sign(cert, key, EVP_sha256());

    bool ok = false;
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        ok = PEM_write_X509(f, cert) && PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
        std::fclose(f);
    }
    X509_free(cert);
    EVP_PKEY_free(key);
    return ok;
}

class MiniHttpsServer {
public:
    explicit MiniHttpsServer(const std::string& pemPath) {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#else
        std::signal(SIGPIPE, SIG_IGN);
#endif
        ctx_ = SSL_CTX_new(TLS_server_method());
        REQUIRE(ctx_ != nullptr);
        REQUIRE(SSL_CTX_use_certificate_chain_file(ctx_, pemPath.c_str()) == 1);
        REQUIRE(SSL_CTX_use_PrivateKey_file(ctx_, pemPath.c_str(), SSL_FILETYPE_PEM) == 1);

        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_, 8) == 0);
        socklen_t len = sizeof(addr);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { loop(); });
    }
    ~MiniHttpsServer() {
        running_ = false;
        if (thread_.joinable())
            thread_.join();
#ifdef _WIN32
        closesocket(listen_);
        WSACleanup();
#else
        ::close(listen_);
#endif
        if (ctx_)
            SSL_CTX_free(ctx_);
    }

    std::string url(const std::string& path) const { return "https://127.0.0.1:" + std::to_string(port_) + path; }

private:
    void loop() {
        while (running_) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(listen_, &set);
            timeval tv{0, 50 * 1000};
            if (::select(static_cast<int>(listen_) + 1, &set, nullptr, nullptr, &tv) <= 0)
                continue;
            const auto c = ::accept(listen_, nullptr, nullptr);
#ifdef _WIN32
            if (c == INVALID_SOCKET)
                continue;
#else
            if (c < 0)
                continue;
#endif
            SSL* ssl = SSL_new(ctx_);
            SSL_set_fd(ssl, static_cast<int>(c));
            if (SSL_accept(ssl) == 1) {
                char buf[1024];
                if (SSL_read(ssl, buf, sizeof(buf)) > 0) {
                    static constexpr char kReply[] =
                        "HTTP/1.0 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
                    SSL_write(ssl, kReply, sizeof(kReply) - 1);
                }
                SSL_shutdown(ssl);
            }
            SSL_free(ssl);
#ifdef _WIN32
            closesocket(c);
#else
            ::close(c);
#endif
        }
    }

    SSL_CTX* ctx_ = nullptr;
#ifdef _WIN32
    SOCKET listen_ = INVALID_SOCKET;
#else
    int listen_ = -1;
#endif
    std::uint16_t port_ = 0;
    std::atomic<bool> running_{true};
    std::thread thread_;
};

}  // namespace

TEST_CASE("web-ca-path accepts a PEM CA bundle file for HttpClient and Operation") {
    const std::string serverPem = tcng::test::uniqueSocketPath("tcng-ca-srv") + ".pem";
    const std::string otherPem = tcng::test::uniqueSocketPath("tcng-ca-other") + ".pem";
    struct Cleanup {
        std::string a, b;
        ~Cleanup() {
            tcng::util::HttpClient::globalInit("");
            std::error_code ec;
            std::filesystem::remove(a, ec);
            std::filesystem::remove(b, ec);
        }
    } cleanup{serverPem, otherPem};

    REQUIRE(writeLoopbackCaPem(serverPem));
    REQUIRE(writeLoopbackCaPem(otherPem));
    MiniHttpsServer server(serverPem);

    tcng::util::HttpClient::globalInit(serverPem);
    tcng::util::HttpClient client(false);
    tcng::util::HttpRequest req;
    req.url = server.url("/ok");
    const auto& resp = client.request(req);
    CHECK(resp.status == 200);
    CHECK(resp.bodyString() == "ok");

    Operation op;
    op.send(server.url("/ok"), {}, 0);
    CHECK(op.status() == Operation::Status::Ok);
    CHECK(op.httpStatus() == 200);

    // A different CA bundle must still be rejected.
    tcng::util::HttpClient::globalInit(otherPem);
    const auto& badResp = client.request(req);
    CHECK(badResp.status != 200);
    Operation badOp;
    badOp.send(server.url("/ok"), {}, 0);
    CHECK(badOp.status() == Operation::Status::Error);
}
