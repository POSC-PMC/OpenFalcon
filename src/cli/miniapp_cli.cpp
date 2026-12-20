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
        "  ping                      Lock-free main-thread health, breadcrumb & last-launch probe\n"
        "  list                      List installed MiniApps\n"
        "  capture [out.png] [--raw-fb] Capture logical viewport (or raw physical framebuffer)\n"
        "  display                      Query display/FBDEV mode, rotation, and frame timing stats\n"
        "  touchDiag [on|off|clear]     Inspect touch calibration ring buffer and toggle visual HUD\n"
        "  services                     Inspect active background/persistent services & Ariver state\n"
        "  logs [on|off|clear] [--tail N] Control verbose JS console logs & dump JS log ring buffer\n"
        "  doctor                       Print process memory, stack limit, font fallback & crash summary\n"
        "  tap <x> <y>               Inject logical viewport tap\n"
        "  touch <down|move|up|cancel> <x> <y> [slot] Inject raw multi-touch slot event\n"
        "  swipe <x1> <y1> <x2> <y2> Inject logical viewport swipe\n"
        "  grip [left|right]         Query or set pen grip hand (180-deg screen + OCR stitch)\n"
        "  touch-mode [auto|standard|game] Query or switch dynamic touch algorithm profile\n"
        "  memoryUsage               Query QuickJS and process memory statistics\n"
        "  trimImageCache            Trim decoded image cache and run GC\n"
        "  dumpDom                   Dump active Flexbox DOM layout tree as JSON\n"
        "  dumpVue [--app <id>]      Inspect live Vue 2 component tree ($data/$props/computed/methods)\n"
        "  eval <jsExpr> [--app <id>] Evaluate JS expression in live app context\n"
        "  disasm <jsExpr> [-r]      Disassemble a single live JS function (e.g. __of_top_vm().onTap)\n"
        "  decompile <jsExpr> [-r] [--filter <s>] Decompile a live JS function to readable pseudo-JS\n"
        "  guardrail [status|enforce|warn|off|clear] [tail] Inspect or configure runtime safety guardrails\n"
        "  compat [on|mock|off|clear|report] Query or control runtime boundary compatibility auditor\n"
        "  trace [status|record <path>|replay <path>|off|cmod-on|cmod-off|cmod-clear] Control JSAPI / CModule tracer\n"
        "  pkg-diag                  Inspect package registry, flags (0x4000), and JQuick bridge state\n"
        "  pkg-reload                Reload packages.json from disk and notify Stock HOME live\n"
        "  mod-diag                  Inspect loaded native .so plugins, C modules, shims, and JS logs\n"
        "  net-diag                  Inspect runtime/sub-engine network libs, DNS/TLS, sockets, threads & JS errors\n"
        "  profile-diag              Dump effective device profile, capability axes, provenance trace & active env\n"
        "  stock-diag                Inspect stock DAL symbol resolution, guarded buffers & OCR/Voice hook stats\n"
        "  sidecar-diag              Inspect registered addons/sidecars, StockSidecar residency & plugin scan cache\n"
        "  ime-diag [status|voice-toggle|voice-start|voice-stop|voice-cancel|test-ocr <text>] Inspect/drive IME OCR & voice\n");
}

bool extractJsonStringValue(const std::string &json, const std::string &key, std::string &out) {
    std::string needle = "\"" + key + "\":\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos += needle.size();
    out.clear();
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') return true;
        if (c == '\\' && pos < json.size()) {
            char esc = json[pos++];
            switch (esc) {
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                default: out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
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
        std::string page = "index";
        if (argc >= argStart + 3 && argv[argStart + 2] && argv[argStart + 2][0]) {
            std::string rawPage = argv[argStart + 2];
            if (rawPage.rfind("--", 0) == 0 && rawPage.size() > 2) {
                page = rawPage.substr(2);
            } else if (rawPage[0] != '-') {
                page = rawPage;
            }
        }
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
    } else if (cmd == "ping") {
        method = "GET";
        uri = "/ping";
        body.clear();
    } else if (cmd == "list") {
        method = "GET";
        uri = "/list";
        body.clear();
    } else if (cmd == "capture") {
        std::string out = pickArg(2);
        if (out.empty()) out = "/tmp/miniapp_capture.png";
        bool rawFb = false;
        for (int i = argStart + 1; i < argc; ++i) {
            if (strcmp(argv[i], "--raw-fb") == 0 || strcmp(argv[i], "--raw") == 0) {
                rawFb = true;
            }
        }
        body = "{\"path\":\"" + jsonEsc(out) + "\",\"rawFb\":" + (rawFb ? "true" : "false") + "}";
    } else if (cmd == "display" || cmd == "displayDiag") {
        method = "GET";
        uri = "/displayDiag";
        body.clear();
    } else if (cmd == "touchDiag") {
        uri = "/touchDiag";
        std::string sub = (argStart + 1 < argc && argv[argStart + 1][0] != '-') ? argv[argStart + 1] : "";
        if (sub.empty()) {
            method = "GET";
            body.clear();
        } else {
            body = "{\"action\":\"" + jsonEsc(sub) + "\"}";
        }
    } else if (cmd == "services") {
        method = "GET";
        uri = "/services";
        body.clear();
    } else if (cmd == "logs") {
        uri = "/logs";
        std::string act = "tail";
        int tail = 100;
        for (int i = argStart + 1; i < argc; ++i) {
            std::string a = argv[i];
            if ((a == "--tail" || a == "-n") && i + 1 < argc) {
                tail = std::atoi(argv[++i]);
            } else if (a.rfind("--tail=", 0) == 0) {
                tail = std::atoi(a.c_str() + 7);
            } else if (!a.empty() && a[0] != '-') {
                act = a;
            }
        }
        if (tail <= 0) tail = 100;
        body = "{\"action\":\"" + jsonEsc(act) + "\",\"tail\":" + std::to_string(tail) + "}";
    } else if (cmd == "doctor") {
        method = "GET";
        uri = "/doctor";
        body.clear();
    } else if (cmd == "tap" && argc >= argStart + 3) {
        uri = "/touch";
        body = std::string("{\"action\":\"tap\",\"x\":") + argv[argStart + 1] + ",\"y\":" + argv[argStart + 2] + "}";
    } else if (cmd == "touch" && argc >= argStart + 4) {
        uri = "/touch";
        std::string slotStr = (argc >= argStart + 5) ? argv[argStart + 4] : "0";
        body = std::string("{\"action\":\"") + jsonEsc(argv[argStart + 1]) +
               "\",\"x\":" + argv[argStart + 2] +
               ",\"y\":" + argv[argStart + 3] +
               ",\"slot\":" + slotStr + "}";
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
    } else if (cmd == "dumpDom") {
        method = "GET";
        uri = "/dumpDom";
        body.clear();
    } else if (cmd == "dumpVue") {
        uri = "/dumpVue";
        std::string targetApp;
        for (int i = argStart + 1; i < argc; ++i) {
            std::string a = argv[i];
            if ((a == "--app" || a == "--appid" || a == "--id") && i + 1 < argc) {
                targetApp = argv[++i];
            }
        }
        if (!targetApp.empty()) {
            body = "{\"appID\":\"" + jsonEsc(targetApp) + "\"}";
        }
    } else if (cmd == "eval" || cmd == "disasm" || cmd == "decompile") {
        uri = "/" + cmd;
        std::string expr;
        std::string targetApp;
        std::string filter;
        bool recursive = false;
        for (int i = argStart + 1; i < argc; ++i) {
            std::string a = argv[i];
            if ((a == "--app" || a == "--appid" || a == "--id") && i + 1 < argc) {
                targetApp = argv[++i];
            } else if ((a == "--filter" || a == "-f") && i + 1 < argc) {
                filter = argv[++i];
            } else if (a == "-r" || a == "--recursive") {
                recursive = true;
            } else if (a == "--json") {
                // handled on output
            } else if (expr.empty()) {
                expr = a;
            }
        }
        if (expr.empty()) {
            puts("{\"ret\":-1,\"code\":-1,\"message\":\"missing JS expression\"}");
            return 1;
        }
        body = "{\"expr\":\"" + jsonEsc(expr) + "\"";
        if (!targetApp.empty()) body += ",\"appID\":\"" + jsonEsc(targetApp) + "\"";
        if (!filter.empty()) body += ",\"filter\":\"" + jsonEsc(filter) + "\"";
        if (recursive) body += ",\"recursive\":true";
        body += "}";
    } else if (cmd == "touch-mode" || cmd == "touchMode") {
        uri = "/touchMode";
        std::string mode = pickArg(2);
        if (!mode.empty()) {
            body = "{\"mode\":\"" + jsonEsc(mode) + "\"}";
        }
    } else if (cmd == "guardrail") {
        uri = "/guardrail";
        std::string sub = (argStart + 1 < argc && argv[argStart + 1][0] != '-') ? argv[argStart + 1] : "status";
        int tail = 50;
        if (argStart + 2 < argc && argv[argStart + 2][0] != '-') {
            tail = std::atoi(argv[argStart + 2]);
            if (tail <= 0) tail = 50;
        }
        body = "{\"action\":\"" + jsonEsc(sub) + "\",\"tail\":" + std::to_string(tail) + "}";
    } else if (cmd == "compat") {
        uri = "/compat";
        std::string sub = (argStart + 1 < argc && argv[argStart + 1][0] != '-') ? argv[argStart + 1] : "report";
        std::string targetApp;
        for (int i = argStart + 1; i < argc; ++i) {
            std::string a = argv[i];
            if ((a == "--app" || a == "--appid" || a == "--id") && i + 1 < argc) {
                targetApp = argv[++i];
            }
        }
        body = "{\"action\":\"" + jsonEsc(sub) + "\"";
        if (!targetApp.empty()) body += ",\"appID\":\"" + jsonEsc(targetApp) + "\"";
        body += "}";
    } else if (cmd == "trace") {
        uri = "/trace";
        std::string sub = (argStart + 1 < argc && argv[argStart + 1][0] != '-') ? argv[argStart + 1] : "status";
        std::string p = (argStart + 2 < argc && argv[argStart + 2][0] != '-') ? argv[argStart + 2] : "";
        if (!p.empty()) {
            char realBuf[4096];
            if (sub == "replay" && realpath(p.c_str(), realBuf)) p = realBuf;
        }
        body = "{\"action\":\"" + jsonEsc(sub) + "\"";
        if (!p.empty()) body += ",\"path\":\"" + jsonEsc(p) + "\"";
        body += "}";
    } else if (cmd == "pkg-diag" || cmd == "pkgDiag") {
        method = "GET";
        uri = "/pkg-diag";
        body.clear();
    } else if (cmd == "pkg-reload" || cmd == "pkgReload") {
        method = "POST";
        uri = "/pkg-reload";
        body = "{}";
    } else if (cmd == "mod-diag" || cmd == "modDiag") {
        method = "GET";
        uri = "/mod-diag";
        body.clear();
    } else if (cmd == "net-diag" || cmd == "netDiag") {
        method = "GET";
        uri = "/net-diag";
        body.clear();
    } else if (cmd == "profile-diag" || cmd == "profileDiag") {
        method = "GET";
        uri = "/profile-diag";
        body.clear();
    } else if (cmd == "stock-diag" || cmd == "stockDiag") {
        method = "GET";
        uri = "/stock-diag";
        body.clear();
    } else if (cmd == "sidecar-diag" || cmd == "sidecarDiag") {
        method = "GET";
        uri = "/sidecar-diag";
        body.clear();
    } else if (cmd == "ime-diag" || cmd == "imeDiag") {
        method = "POST";
        uri = "/ime-diag";
        std::string sub = (argStart + 1 < argc && argv[argStart + 1][0] != '-') ? argv[argStart + 1] : "status";
        std::string txt = (argStart + 2 < argc) ? argv[argStart + 2] : "";
        body = "{\"action\":\"" + jsonEsc(sub) + "\"";
        if (!txt.empty()) body += ",\"text\":\"" + jsonEsc(txt) + "\"";
        body += "}";
    } else if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        printUsage();
        return 0;
    }

    std::string respBody;
    if (sendHttpUnix(sockPath, method, uri, body, respBody) != 0) {
        fprintf(stderr, "{\"ret\":-1,\"code\":-1,\"message\":\"failed to connect to %s\"}\n", sockPath.c_str());
        return 1;
    }

    if (cmd == "disasm" || cmd == "decompile") {
        bool rawJson = false;
        for (int i = argStart + 1; i < argc; ++i) {
            if (strcmp(argv[i], "--json") == 0) rawJson = true;
        }
        const char *field = (cmd == "decompile") ? "source" : "bytecode";
        std::string bcText;
        if (!rawJson &&
            respBody.find("\"ret\":0") != std::string::npos &&
            extractJsonStringValue(respBody, field, bcText)) {
            printf("%s", bcText.c_str());
            if (!bcText.empty() && bcText.back() != '\n') putchar('\n');
            return 0;
        }
    }

    printf("%s\n", respBody.c_str());
    if (respBody.find("\"ret\":-1") != std::string::npos ||
        respBody.find("\"ret\": -1") != std::string::npos) {
        return 1;
    }
    return 0;
}
