#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "TidalConnect.hpp"
#include "core/MessageCore.hpp"
#include "core/MessageIds.hpp"
#include "core/PlaybackController.hpp"
#include "media/FakePlayer.hpp"
#include "media/PlaybackEngineTidal.hpp"
#include "media/PythonTidalFetchTask.hpp"
#include "media/TidalUrlFetchTask.hpp"
#include "test_util/MiniHttpServer.hpp"
#include "test_util/Unique.hpp"
#include "test_util/TestCert.hpp"
#include "test_util/WsClient.hpp"
#include "util/HttpClient.hpp"

using namespace std::chrono_literals;
using Json = nlohmann::json;

namespace {

// Next message from the phone socket with the given command. Messages from different
// services may arrive in any order, so skipped ones are kept for later calls.
Json receiveCommand(tcng::test::WsClient& phone, const std::string& command) {
    static std::vector<Json> backlog;
    for (auto it = backlog.begin(); it != backlog.end(); ++it) {
        if (it->value("command", "") == command) {
            Json j = *it;
            backlog.erase(it);
            return j;
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto text = phone.receive(1s);
        if (text.empty())
            continue;
        auto j = Json::parse(text);
        if (j.value("command", "") == command)
            return j;
        backlog.push_back(std::move(j));
    }
    return {};
}

}  // namespace

TEST_CASE("end to end: a phone starts a session, sets volume, loads a queue and ends") {
    const auto dir = std::filesystem::temp_directory_path();
    tcng::test::TempPem pem{"tcng-app"};
    REQUIRE(pem.ok);

    tcng::Config config;
    config.tcCertificatePath = pem.path;
    config.websocketPort = tcng::test::uniquePort(2);
    config.controllerSocketPath = tcng::test::uniqueSocketPath("tcng-app");
    config.clientId = "test-client";
    config.friendlyName = "TCNG test";
    config.volume = "off";  // never touch the machine's real output volume
    tcng::TidalConnect app(config);
    app.start();

    tcng::test::WsClient phone(config.websocketPort);
    REQUIRE(phone.waitConnected());

    phone.send(R"({"command":"startSession","appId":"tidal","appName":"TIDAL","sessionCredential":"cred"})");
    const Json started = receiveCommand(phone, "notifySessionStarted");
    REQUIRE(started.is_object());
    CHECK(started["joined"] == false);
    const std::string sessionId = started["sessionId"];

    // Casting start pushes the current volume (0.2) first; then our change arrives.
    CHECK(receiveCommand(phone, "notifyDeviceStatusChanged")["volume"]["level"] == 0.2);
    phone.send(R"({"command":"setVolume","requestId":5,"level":0.4})");
    const Json status = receiveCommand(phone, "notifyDeviceStatusChanged");
    CHECK(status["volume"]["level"] == 0.4);
    const Json result = receiveCommand(phone, "notifyRequestResult");
    CHECK(result["requestId"] == 5);
    CHECK(result["resultCode"] == 0);

    // A local queue whose only item has an unreachable URL: the queue loads, playback
    // reports the media and then a playback error.
    phone.send(Json{{"command", "loadLocalQueue"},
                    {"requestId", 6},
                    {"queueInfo", {{"queueId", "q1"}, {"repeatMode", "OFF"}, {"shuffled", false}}},
                    {"currentMediaInfo",
                     {{"itemId", "i1"}, {"srcUrl", "http://127.0.0.1:1/x.flac"}, {"metadata", {{"title", "t"}}}}},
                    {"position", 0},
                    {"autoplay", false}}
                   .dump());
    const Json media = receiveCommand(phone, "notifyMediaChanged");
    CHECK(media["mediaInfo"]["itemId"] == "i1");
    const Json request = receiveCommand(phone, "requestQueueItems");
    REQUIRE(request.is_object());
    phone.send(Json{{"command", "respondQueueItems"},
                    {"requestId", 7},
                    {"queueRequestId", request["queueRequestId"]},
                    {"mediaInfos", Json::array({{{"itemId", "i1"}, {"srcUrl", "http://127.0.0.1:1/x.flac"},
                                                 {"metadata", {{"title", "t"}}}}})},
                    {"hasBegin", true},
                    {"hasEnd", true}}
                   .dump());
    CHECK(receiveCommand(phone, "notifyRequestResult").is_object());

    phone.send(Json{{"command", "endSession"}, {"sessionId", sessionId}, {"stopCasting", true}}.dump());
    const Json ended = receiveCommand(phone, "notifySessionEnded");
    CHECK(ended["suspended"] == false);
    CHECK(phone.waitClosed());

    app.stop();
}

TEST_CASE("python-tidal: the fetch task factory follows the config") {
    using tcng::Config;
    using tcng::TidalConnect;
    namespace fs = std::filesystem;
    Config off;
    CHECK(dynamic_cast<const tcng::media::TidalUrlFetchTaskFactory*>(TidalConnect::makeFetchTaskFactory(off).get()));

    const fs::path dir = fs::temp_directory_path() / ("tcng-app-pytidal-" + std::to_string(tcng::test::uniquePort()));
    fs::create_directories(dir / "checkout");
    std::ofstream(dir / "session.json") << "{}";
    Config on;
    on.pythonTidalPath = (dir / "checkout").string();
    on.pythonTidalSession = (dir / "session.json").string();
    if (tcng::media::PythonTidalFetchTask::resolvePython(""))
        CHECK(dynamic_cast<const tcng::media::PythonTidalFetchTaskFactory*>(TidalConnect::makeFetchTaskFactory(on).get()));

    Config badDir = on;
    badDir.pythonTidalPath = (dir / "missing").string();
    CHECK_THROWS_WITH(TidalConnect::makeFetchTaskFactory(badDir), Catch::Matchers::ContainsSubstring("not a directory"));
    Config badSession = on;
    badSession.pythonTidalSession = (dir / "missing.json").string();
    CHECK_THROWS_WITH(TidalConnect::makeFetchTaskFactory(badSession), Catch::Matchers::ContainsSubstring("login"));
    Config badBin = on;
    badBin.pythonBin = (dir / "no-python").string();
    CHECK_THROWS_WITH(TidalConnect::makeFetchTaskFactory(badBin), Catch::Matchers::ContainsSubstring("--python-bin"));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("PlaybackController: updating contentServerInfo clears the cached switched token") {
    tcng::util::HttpClient::globalInit("");
    tcng::test::MiniHttpServer server;
    std::mutex authMutex;
    std::vector<std::string> streamAuthHeaders;
    // {"mimeType":"audio/flac","codecs":"flac","encryptionType":"NONE","urls":["https://cdn.example/t.flac"]}
    const std::string b64Manifest =
        "eyJtaW1lVHlwZSI6ImF1ZGlvL2ZsYWMiLCJjb2RlY3MiOiJmbGFjIiwiZW5jcnlwdGlvblR5cGUiOiJOT05FIiwidXJscyI6WyJodHRwczovL2Nkbi5leGFtcGxlL3QuZmxhYyJdfQ==";
    const std::string playbackInfo = Json{{"trackId", 1},
                                          {"audioMode", "STEREO"},
                                          {"audioQuality", "LOSSLESS"},
                                          {"manifestMimeType", "application/vnd.tidal.bts"},
                                          {"manifest", b64Manifest}}
                                         .dump();
    server.setHandler([&](const tcng::test::MiniHttpServer::Request& req) -> std::pair<std::string, std::string> {
        if (req.path == "/oauth2/token") {
            const auto pos = req.body.find("access_token=");
            const auto end = req.body.find('&', pos);
            const std::string tok = pos == std::string::npos
                                        ? ""
                                        : req.body.substr(pos + 13, end == std::string::npos ? std::string::npos : end - pos - 13);
            return {"200 OK", Json{{"access_token", "SW-" + tok}}.dump()};
        }
        if (req.path.rfind("/v1/tracks/", 0) == 0) {
            std::lock_guard l(authMutex);
            auto it = req.headers.find("authorization");
            streamAuthHeaders.push_back(it != req.headers.end() ? it->second : "");
            return {"200 OK", playbackInfo};
        }
        return {"404 Not Found", ""};
    });

    class SinkService : public tcng::core::Service {
    public:
        explicit SinkService(std::string name) : Service(std::move(name)) {}
    protected:
        void handleMessage(std::uint32_t, const Json&) override {}
    };

    auto manager = std::make_shared<tcng::core::ServiceManager>();
    auto player = std::make_shared<tcng::test::FakePlayer>();
    auto playback = std::make_shared<tcng::core::PlaybackController>(player);
    playback->registerPlaybackEngine("tidal", std::make_shared<tcng::media::PlaybackEngineTidal>("CID"));
    manager->registerService(std::make_shared<SinkService>(tcng::core::service::clientcomm));
    manager->registerService(std::make_shared<SinkService>(tcng::core::service::queue));
    manager->registerService(std::make_shared<SinkService>(tcng::core::service::speaker));
    manager->registerService(playback);
    manager->startAll();

    auto contentServerInfo = [&](const std::string& token) {
        return Json{{"serverUrl", server.url("/v1")},
                    {"authInfo", {{"headerAuth", "Bearer " + token},
                                  {"oauthServerInfo", {{"serverUrl", server.url("/oauth2/token")}}}}}};
    };
    auto waitPreparedCount = [&](std::size_t n) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard l(player->m);
                if (player->prepared.size() >= n)
                    return true;
            }
            std::this_thread::sleep_for(10ms);
        }
        return false;
    };

    playback->postMessage(tcng::core::msg::NotifySessionState,
                          {{"state", 2}, {"appInfo", {{"appId", "tidal"}, {"appName", "TIDAL"}}}});
    playback->postMessage(tcng::core::msg::PlaybackSetServerInfo, contentServerInfo("TOKEN_V1"));
    playback->postMessage(tcng::core::msg::PlaybackSetMedia,
                          {{"mediaSeqNo", 1}, {"position", 0},
                           {"mediaInfo", {{"mediaId", "101"}, {"mediaType", 0}, {"metadata", {{"duration", 1000}}}}}});
    REQUIRE(waitPreparedCount(1));

    // App pushes a refreshed token via updateServerInfo (or a new loadCloudQueue).
    playback->postMessage(tcng::core::msg::PlaybackSetServerInfo, contentServerInfo("TOKEN_V2"));
    playback->postMessage(tcng::core::msg::PlaybackSetMedia,
                          {{"mediaSeqNo", 2}, {"position", 0},
                           {"mediaInfo", {{"mediaId", "102"}, {"mediaType", 0}, {"metadata", {{"duration", 1000}}}}}});
    REQUIRE(waitPreparedCount(2));

    manager->finishAll();

    std::lock_guard l(authMutex);
    REQUIRE(streamAuthHeaders.size() == 2);
    CHECK(streamAuthHeaders[0] == "Bearer SW-TOKEN_V1");
    CHECK(streamAuthHeaders[1] == "Bearer SW-TOKEN_V2");
}
