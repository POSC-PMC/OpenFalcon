// SPDX-License-Identifier: MIT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

std::string jsonEsc(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

int sendHttpUnix(const std::string &sockPath, const std::string &method,
                 const std::string &uri, const std::string &jsonBody,
                 std::string &outBody) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv{30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);

    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    std::string req = method + " " + uri + " HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Type: application/json\r\n"
                      "Connection: close\r\n"
                      "Content-Length: " + std::to_string(jsonBody.size()) + "\r\n\r\n" +
                      jsonBody;

    if (send(fd, req.data(), req.size(), 0) < 0) {
        close(fd);
        return -1;
    }

    std::string resp;
    char buf[4096];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    close(fd);

    size_t sep = resp.find("\r\n\r\n");
    outBody = (sep != std::string::npos) ? resp.substr(sep + 4) : resp;
    return 0;
}

void printUsage() {
    fprintf(stderr,
        "Usage: miniapp_cli <command> [args]\n"
        "Commands:\n"
        "  install <path.amr>        Install .amr package into /userdisk/miniapp\n"
        "  uninstall <appID>         Uninstall MiniApp by appID\n"
        "  start <appID> [page]      Launch MiniApp (optional entry page)\n"
        "  stop [appID] [--kill]     Return to launcher or stop/kill a specific MiniApp\n"
        "  kill <appID>              Force-close foreground or background MiniApp\n"
        "  ps                        List foreground and background running MiniApps\n"
        "  list                      List installed MiniApps\n"
        "  capture [out.png]         Capture logical viewport screenshot\n"
        "  tap <x> <y>               Inject logical viewport tap\n"
        "  swipe <x1> <y1> <x2> <y2> Inject logical viewport swipe\n"
        "  grip [left|right]         Query or set pen grip hand (180-deg screen + OCR stitch)\n"
        "  memoryUsage               Query QuickJS and process memory statistics\n"
        "  trimImageCache            Trim decoded image cache and run GC\n");
}

} // namespace

int main(int argc, char **argv) {
    const char *envSock = getenv("OPENFALCON_SOCKET");
    std::string sockPath = (envSock && envSock[0]) ? envSock : "";
    int argStart = 1;
    while (argStart < argc && argv[argStart]) {
        std::string opt = argv[argStart];
        if ((opt == "--socket" || opt == "-s") && argStart + 1 < argc) {
            sockPath = argv[argStart + 1];
            argStart += 2;
        } else {
            break;
        }
    }
    if (argc - argStart < 1) {
        printUsage();
        return 1;
    }
    if (sockPath.empty()) {
        if (const char *envSock = std::getenv("OPENFALCON_SOCKET")) {
            if (envSock[0]) sockPath = envSock;
        }
    }
    if (sockPath.empty()) {
        for (const char *cand : {"/tmp/openfalcon-dbg.socket",
                                 "/userdisk/openfalcon/miniapp-dbg.socket",
                                 "/userdisk/openfalcon/tmp/miniapp-dbg.socket",
                                 "/var/run/miniapp-dbg.socket"}) {
            if (access(cand, F_OK) == 0) {
                sockPath = cand;
                break;
            }
        }
        if (sockPath.empty()) sockPath = "/var/run/miniapp-dbg.socket";
    }

    std::string cmd = argv[argStart];
    std::string method = "POST";
    std::string uri = "/" + cmd;
    std::string body = "{}";

    auto pickArg = [&](int relIdx) -> std::string {
        int startIdx = argStart - 1 + relIdx;
        for (int i = startIdx; i < argc; ++i) {
            std::string a = argv[i];
            if ((a == "-p" || a == "--path" || a == "--id" || a == "--appid") && i + 1 < argc) {
                return argv[i + 1];
            }
            if (!a.empty() && a[0] != '-') return a;
        }
        return {};
    };

    if (cmd == "install") {
        std::string p = pickArg(2);
        if (p.empty()) {
            puts("{\"ret\":-1,\"code\":-1,\"message\":\"missing .amr path\"}");
            return 1;
        }
        char realBuf[4096];
        if (realpath(p.c_str(), realBuf)) p = realBuf;
        body = "{\"path\":\"" + jsonEsc(p) + "\"}";
    } else if (cmd == "uninstall") {
        std::string id = pickArg(2);
        if (id.empty()) {
            puts("{\"ret\":-1,\"code\":-1,\"message\":\"missing appID\"}");
            return 1;
        }
        body = "{\"appID\":\"" + jsonEsc(id) + "\"}";
    } else if (cmd == "start" || cmd == "launch") {
        uri = "/start";
        std::string id = pickArg(2);
        std::string page = (argc >= argStart + 3 && argv[argStart + 2][0] != '-') ? argv[argStart + 2] : "index";
        if (id.empty()) {
            puts("{\"ret\":-1,\"code\":-1,\"message\":\"missing appID\"}");
            return 1;
        }
        body = "{\"appID\":\"" + jsonEsc(id) + "\",\"page\":\"" + jsonEsc(page) + "\"}";
    } else if (cmd == "stop" || cmd == "finish") {
        uri = "/stop";
        std::string id = pickArg(2);
        bool killFlag = false;
        for (int i = argStart + 1; i < argc; ++i) {
            if (strcmp(argv[i], "--kill") == 0 || strcmp(argv[i], "-k") == 0 || strcmp(argv[i], "--force") == 0) {
                killFlag = true;
            }
        }
        if (!id.empty()) {
            body = "{\"appID\":\"" + jsonEsc(id) + "\",\"kill\":" + (killFlag ? "true" : "false") + "}";
        } else if (killFlag) {
            body = "{\"kill\":true}";
        }
    } else if (cmd == "kill") {
        uri = "/stop";
        std::string id = pickArg(2);
        if (id.empty()) {
            puts("{\"ret\":-1,\"code\":-1,\"message\":\"missing appID\"}");
            return 1;
        }
        body = "{\"appID\":\"" + jsonEsc(id) + "\",\"kill\":true}";
    } else if (cmd == "ps" || cmd == "running") {
        method = "GET";
        uri = "/running";
        body.clear();
    } else if (cmd == "list") {
        method = "GET";
        uri = "/list";
        body.clear();
    } else if (cmd == "capture") {
        std::string out = pickArg(2);
        if (out.empty()) out = "/tmp/miniapp_capture.png";
        body = "{\"path\":\"" + jsonEsc(out) + "\"}";
    } else if (cmd == "tap" && argc >= argStart + 3) {
        uri = "/touch";
        body = std::string("{\"action\":\"tap\",\"x\":") + argv[argStart + 1] + ",\"y\":" + argv[argStart + 2] + "}";
    } else if (cmd == "swipe" && argc >= argStart + 5) {
        uri = "/touch";
        body = std::string("{\"action\":\"swipe\",\"x1\":") + argv[argStart + 1] + ",\"y1\":" + argv[argStart + 2] +
               ",\"x2\":" + argv[argStart + 3] + ",\"y2\":" + argv[argStart + 4] + "}";
    } else if (cmd == "grip") {
        uri = "/grip";
        std::string h = pickArg(2);
        if (h.empty()) {
            method = "GET";
            body.clear();
        } else {
            body = "{\"gripHand\":\"" + jsonEsc(h) + "\"}";
        }
    } else if (cmd == "memoryUsage") {
        method = "GET";
        uri = "/memoryUsage";
        body.clear();
    } else if (cmd == "trimImageCache") {
        uri = "/trimImageCache";
    } else if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        printUsage();
        return 0;
    }

    std::string respBody;
    if (sendHttpUnix(sockPath, method, uri, body, respBody) != 0) {
        fprintf(stderr, "{\"ret\":-1,\"code\":-1,\"message\":\"failed to connect to %s\"}\n", sockPath.c_str());
        return 1;
    }

    printf("%s\n", respBody.c_str());
    if (respBody.find("\"ret\":-1") != std::string::npos ||
        respBody.find("\"ret\": -1") != std::string::npos) {
        return 1;
    }
    return 0;
}
