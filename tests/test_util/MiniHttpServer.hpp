#pragma once
// A tiny HTTP/1.0 server for tests: serves fixed bodies by path on 127.0.0.1 (ephemeral
// port), one request per connection, "Connection: close". "Range: bytes=a-b" gets a 206 with
// Content-Range. Optional per-response delay.

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using TestSocket = SOCKET;
inline void closeTestSocket(TestSocket s) { closesocket(s); }
constexpr TestSocket kBadTestSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using TestSocket = int;
inline void closeTestSocket(TestSocket s) { ::close(s); }
constexpr TestSocket kBadTestSocket = -1;
#endif

namespace tcng::test {

class MiniHttpServer {
public:
    MiniHttpServer() {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        listen_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::listen(listen_, 16);
        socklen_t len = sizeof(addr);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { loop(); });
    }
    ~MiniHttpServer() {
        running_ = false;
        thread_.join();
        closeTestSocket(listen_);
#ifdef _WIN32
        WSACleanup();
#endif
    }

    struct Request {
        std::string method;
        std::string path;
        std::map<std::string, std::string> headers;  // lower-cased names
        std::string body;
    };
    using Handler = std::function<std::pair<std::string, std::string>(const Request&)>;

    void serve(const std::string& path, std::string body) {
        std::lock_guard l(m_);
        bodies_[path] = std::move(body);
    }
    void setHandler(Handler handler) {
        std::lock_guard l(m_);
        handler_ = std::move(handler);
    }
    void setDelay(std::chrono::milliseconds delay) { delayMs_ = delay.count(); }
    std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port_) + path; }

private:
    void loop() {
        while (running_) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(listen_, &set);
            timeval tv{0, 50 * 1000};
            if (::select(static_cast<int>(listen_) + 1, &set, nullptr, nullptr, &tv) <= 0)
                continue;
            const TestSocket c = ::accept(listen_, nullptr, nullptr);
            if (c == kBadTestSocket)
                continue;
            handle(c);
            closeTestSocket(c);
        }
    }

    void handle(TestSocket c) {
        std::string req;
        char buf[4096];
        std::size_t headerEnd = std::string::npos;
        while ((headerEnd = req.find("\r\n\r\n")) == std::string::npos) {
            const auto n = ::recv(c, buf, sizeof(buf), 0);
            if (n <= 0)
                return;
            req.append(buf, static_cast<std::size_t>(n));
        }
        const std::string headText = req.substr(0, headerEnd);
        const auto sp1 = headText.find(' ');
        const auto sp2 = headText.find(' ', sp1 + 1);
        const std::string method = headText.substr(0, sp1);
        const std::string path = headText.substr(sp1 + 1, sp2 - sp1 - 1);
        std::map<std::string, std::string> headers;
        std::size_t linePos = headText.find("\r\n");
        while (linePos != std::string::npos) {
            linePos += 2;
            const auto next = headText.find("\r\n", linePos);
            const std::string line = headText.substr(linePos, next == std::string::npos ? std::string::npos : next - linePos);
            if (const auto colon = line.find(':'); colon != std::string::npos) {
                std::string key = line.substr(0, colon);
                for (auto& ch : key)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                std::size_t v = colon + 1;
                while (v < line.size() && (line[v] == ' ' || line[v] == '\t'))
                    ++v;
                headers[std::move(key)] = line.substr(v);
            }
            linePos = next;
        }
        std::string reqBody = req.substr(headerEnd + 4);
        if (auto it = headers.find("content-length"); it != headers.end()) {
            const std::size_t want = std::stoull(it->second);
            while (reqBody.size() < want) {
                const auto n = ::recv(c, buf, sizeof(buf), 0);
                if (n <= 0)
                    break;
                reqBody.append(buf, static_cast<std::size_t>(n));
            }
            if (reqBody.size() > want)
                reqBody.resize(want);
        }
        Handler handler;
        {
            std::lock_guard l(m_);
            handler = handler_;
        }
        if (handler) {
            if (delayMs_ > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(delayMs_.load()));
            auto [status, body] = handler(Request{method, path, std::move(headers), std::move(reqBody)});
            const std::string head = "HTTP/1.0 " + status + "\r\nContent-Length: " + std::to_string(body.size()) +
                                     "\r\nConnection: close\r\n\r\n";
            sendAll(c, head);
            sendAll(c, body);
            return;
        }
        std::string body;
        bool found = false;
        {
            std::lock_guard l(m_);
            if (auto it = bodies_.find(path); it != bodies_.end()) {
                body = it->second;
                found = true;
            }
        }
        if (delayMs_ > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs_.load()));
        std::string status = found ? "200 OK" : "404 Not Found";
        std::string extra;
        if (auto it = headers.find("range"); found && it != headers.end() && it->second.rfind("bytes=", 0) == 0) {
            const std::string& val = it->second;
            const auto dash = val.find('-', 6);
            const std::size_t total = body.size();
            const std::size_t a = std::stoull(val.substr(6, dash - 6));
            std::size_t b = dash + 1 < val.size() ? std::stoull(val.substr(dash + 1)) : total - 1;
            if (b >= total)
                b = total - 1;
            body = a < total ? body.substr(a, b - a + 1) : std::string();
            status = "206 Partial Content";
            extra = "\r\nContent-Range: bytes " + std::to_string(a) + "-" + std::to_string(b) + "/" + std::to_string(total);
        }
        const std::string head = "HTTP/1.0 " + status + extra + "\r\nContent-Length: " + std::to_string(body.size()) +
                                 "\r\nConnection: close\r\n\r\n";
        sendAll(c, head);
        sendAll(c, body);
    }

    static void sendAll(TestSocket c, const std::string& data) {
        std::size_t done = 0;
        while (done < data.size()) {
            const auto n = ::send(c, data.data() + done, static_cast<int>(data.size() - done), 0);
            if (n <= 0)
                return;
            done += static_cast<std::size_t>(n);
        }
    }

    TestSocket listen_ = kBadTestSocket;
    std::uint16_t port_ = 0;
    std::atomic<bool> running_{true};
    std::atomic<long long> delayMs_{0};
    std::mutex m_;
    std::map<std::string, std::string> bodies_;
    Handler handler_;
    std::thread thread_;
};

}  // namespace tcng::test
