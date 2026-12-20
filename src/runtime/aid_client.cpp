// SPDX-License-Identifier: MIT
#include "openfalcon/aid_client.h"
#include "openfalcon/mini_json.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace openfalcon {

namespace {

int openUnixSock(const std::string &path, int timeoutMs) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (timeoutMs > 0) {
        struct timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

} // namespace

AidClient::~AidClient() {
    stop();
}

std::string AidClient::socketPath() {
    if (const char *env = getenv("OPENPEN_AI_SOCK")) {
        if (env[0]) return env;
    }
    return "/run/openpen/ai.sock";
}

bool AidClient::request(const std::string &method,
                        const std::string &path,
                        const std::string &jsonBody,
                        std::string &respOut,
                        int timeoutMs,
                        int *httpCodeOut) {
    int fd = openUnixSock(socketPath(), timeoutMs);
    if (fd < 0) {
        respOut = "{\"ok\":false,\"error\":\"openpen-aid unavailable\"}";
        if (httpCodeOut) *httpCodeOut = 503;
        return false;
    }

    std::ostringstream oss;
    oss << method << " " << path << " HTTP/1.1\r\n"
        << "Host: localhost\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << jsonBody.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << jsonBody;
    std::string req = oss.str();

    size_t off = 0;
    while (off < req.size()) {
        ssize_t w = send(fd, req.data() + off, req.size() - off, MSG_NOSIGNAL);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }

    std::string raw;
    char buf[4096];
    ssize_t n;
    while ((n = recv(fd, buf, sizeof(buf), 0)) > 0) {
        raw.append(buf, static_cast<size_t>(n));
    }
    close(fd);

    size_t sp = raw.find(' ');
    int code = (sp != std::string::npos) ? std::atoi(raw.c_str() + sp + 1) : 0;
    if (httpCodeOut) *httpCodeOut = code;

    size_t sep = raw.find("\r\n\r\n");
    respOut = (sep != std::string::npos) ? raw.substr(sep + 4) : raw;
    while (!respOut.empty() && (respOut.back() == '\n' || respOut.back() == '\r' || respOut.back() == ' ')) {
        respOut.pop_back();
    }
    return code >= 200 && code < 300;
}

void AidClient::requestAsync(const std::string &method,
                             const std::string &path,
                             const std::string &jsonBody,
                             int timeoutMs,
                             std::function<void(bool ok, const std::string &resp)> done) {
    std::thread([method, path, jsonBody, timeoutMs, done = std::move(done)]() {
        std::string resp;
        bool ok = AidClient::request(method, path, jsonBody, resp, timeoutMs);
        if (done) done(ok, resp);
    }).detach();
}

void AidClient::start(EventCallback onEvent) {
    if (mRunning.exchange(true)) return;
    mOnEvent = std::move(onEvent);
    mWatchThread = std::thread(&AidClient::watchLoop, this);
}

void AidClient::stop() {
    mRunning.store(false);
    int fd = mSubFd.exchange(-1);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    if (mWatchThread.joinable()) mWatchThread.join();
}

void AidClient::watchLoop() {
    while (mRunning.load()) {
        int fd = openUnixSock(socketPath(), 0);
        if (fd < 0) {
            mVoiceRecording.store(false);
            for (int i = 0; i < 8 && mRunning.load(); ++i) usleep(100000);
            continue;
        }
        mSubFd.store(fd);

        const char *req = "GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n";
        if (send(fd, req, strlen(req), MSG_NOSIGNAL) <= 0) {
            int old = mSubFd.exchange(-1);
            if (old >= 0) close(old);
            for (int i = 0; i < 8 && mRunning.load(); ++i) usleep(100000);
            continue;
        }

        std::string buf;
        bool headersSkipped = false;
        char chunk[2048];

        while (mRunning.load()) {
            struct pollfd pfd{fd, POLLIN, 0};
            int pr = poll(&pfd, 1, 500);
            if (pr < 0) break;
            if (pr == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP)) break;
            if (!(pfd.revents & POLLIN)) continue;

            ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buf.append(chunk, static_cast<size_t>(n));

            if (!headersSkipped) {
                size_t sep = buf.find("\r\n\r\n");
                if (sep == std::string::npos) continue;
                buf.erase(0, sep + 4);
                headersSkipped = true;
            }

            size_t nl;
            while ((nl = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.empty()) continue;

                mini_json::Value parsed;
                if (!mini_json::parse(line, parsed) || !parsed.isObject()) {
                    continue;
                }
                std::string ev = parsed.getString("event");
                if (ev == "hello") {
                    mVoiceRecording.store(parsed.getBool("recording", false));
                } else if (ev == "asr_start") {
                    mVoiceRecording.store(true);
                } else if (ev == "asr_stop" || ev == "asr_cancel" || ev == "asr_result") {
                    mVoiceRecording.store(false);
                }

                if (mOnEvent && !ev.empty()) {
                    mOnEvent(ev, line);
                }
            }
        }

        mVoiceRecording.store(false);
        int old = mSubFd.exchange(-1);
        if (old >= 0) close(old);
        for (int i = 0; i < 5 && mRunning.load(); ++i) usleep(100000);
    }
}

} // namespace openfalcon
