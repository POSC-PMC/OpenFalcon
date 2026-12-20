// SPDX-License-Identifier: MIT
#include "jquick/jquick_json.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/elf_got_patcher.h"
#include "openfalcon/mini_json.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/stock_dal_symbols.h"
#include "openfalcon/stock_ocr_voice.h"
#include "openfalcon/subengine_ipc.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace JQuick {
int setCustomEnvBool(const std::string &, bool) { return 0; }
int setCustomEnvInt(const std::string &, int) { return 0; }
int setCustomEnvString(const std::string &, const std::string &) { return 0; }
void setSliderEchoSuppression(bool) {}
} // namespace JQuick

namespace openfalcon {
static bool g_stubRotated180 = false;
void setActiveWindowRotated180(bool r) { g_stubRotated180 = r; }
bool isActiveWindowRotated180() { return g_stubRotated180; }
void clearLayoutFontCaches() {}
} // namespace openfalcon

namespace {

int g_failures = 0;

void check(bool cond, const char *msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        ++g_failures;
    } else {
        std::fprintf(stderr, "[PASS] %s\n", msg);
    }
}

std::string readFileAll(const std::string &path) {
    std::ifstream ifs(path);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void testChunkedIpc() {
    int sv[2] = {-1, -1};
    check(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0,
          "socketpair(AF_UNIX, SOCK_SEQPACKET)");
    if (sv[0] < 0 || sv[1] < 0) return;

    openfalcon::OfSubIpcChunkAssembler asmbl;

    // 1. Short inline payload (<= 1935 bytes) -> 1 packet, reserved == 0
    const std::string shortPayload = "{\"ok\":true,\"msg\":\"hello\"}";
    check(openfalcon::sendOfSubEngineTextMsg(sv[0], openfalcon::OfSubMsgType::ChannelRpcResp,
                                             42u, 1u, "system.getSnapshot", shortPayload, true),
          "send short inline IPC message");
    openfalcon::OfSubEngineMsg rx{};
    ssize_t n = ::recv(sv[1], &rx, sizeof(rx), 0);
    check(n == static_cast<ssize_t>(sizeof(rx)), "recv short inline IPC packet size == 2048");
    check(rx.reserved == 0u, "short inline IPC leaves reserved == 0");
    std::string out;
    check(asmbl.consume(rx, out) && out == shortPayload, "short inline IPC payload round-trip");

    // 2. Large 64KB payload with interleaved FramePresented (non-zero reserved)
    std::string bigPayload = "{\"items\":[";
    while (bigPayload.size() < 64u * 1024u) {
        bigPayload += "{\"id\":\"8080123456789012\",\"name\":\"测试应用\"},";
    }
    bigPayload += "{\"end\":true}]}";

    // Send chunked message from a thread or verify buffer fits; SOCK_SEQPACKET buf size can be bumped.
    int sndBuf = 512 * 1024;
    ::setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
    ::setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &sndBuf, sizeof(sndBuf));

    check(openfalcon::sendOfSubEngineTextMsg(sv[0], openfalcon::OfSubMsgType::ChannelRpcResp,
                                             77u, 1u, "pm.listAppsWithVisibility", bigPayload, true),
          "send 64KB chunked IPC message");

    bool gotFinal = false;
    bool injectedFrame = false;
    std::string assembled;
    int packets = 0;
    while (packets < 100) {
        n = ::recv(sv[1], &rx, sizeof(rx), MSG_DONTWAIT);
        if (n <= 0) break;
        ++packets;
        if (!injectedFrame && packets == 5) {
            injectedFrame = true;
            openfalcon::OfSubEngineMsg frame{};
            frame.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::FramePresented);
            frame.param0 = 9u;
            frame.param1 = 1u;
            frame.reserved = (800u << 16) | 254u;
            std::string fText;
            check(asmbl.consume(frame, fText), "interleaved FramePresented delivered immediately");
        }
        if (asmbl.consume(rx, assembled)) {
            if (static_cast<openfalcon::OfSubMsgType>(rx.type) == openfalcon::OfSubMsgType::ChannelRpcResp) {
                gotFinal = true;
                check(rx.param0 == 77u && rx.param1 == 1u, "final chunk preserves param0/param1");
                break;
            }
        }
    }
    check(packets > 33, "64KB payload split into >33 chunks");
    check(gotFinal && assembled == bigPayload, "64KB chunked IPC reassembled byte-for-byte");

    // 3. Reject oversized (> 256KB) payload cleanly
    std::string hugePayload(openfalcon::kOfSubMsgMaxChunkedBytes + 128u, 'x');
    check(!openfalcon::sendOfSubEngineTextMsg(sv[0], openfalcon::OfSubMsgType::ChannelRpcResp,
                                              99u, 1u, "", hugePayload, true),
          "oversized >256KB chunked payload rejected");

    // 4. Out-of-order chunk does not crash or emit garbage
    openfalcon::OfSubEngineMsg badChunk{};
    badChunk.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::PayloadChunk);
    badChunk.param0 = 55u;
    badChunk.param1 = 2u; // skipped 0 and 1
    badChunk.reserved = 4u;
    std::snprintf(badChunk.text, sizeof(badChunk.text), "%s", "orphan");
    std::string badOut;
    check(!asmbl.consume(badChunk, badOut), "out-of-order orphan chunk ignored");

    openfalcon::OfSubEngineMsg badFinal{};
    badFinal.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::ChannelRpcResp);
    badFinal.reserved = openfalcon::kOfSubMsgHasChunksMagic | 55u;
    std::snprintf(badFinal.text, sizeof(badFinal.text), "%s", "tail");
    check(asmbl.consume(badFinal, badOut) && badOut.empty(),
          "missing-prefix chunked final yields empty string instead of corrupt tail");

    ::close(sv[0]);
    ::close(sv[1]);
}

void testMiniJsonAndOcrVoice() {
    using namespace openfalcon::mini_json;

    const std::string raw =
        "prefix_noise {\"code\":0,\"event\":\"asr.result\","
        "\"data\":{\"asr_result\":\"\\u4e2d\\u6587 \\uD83D\\uDE00 \\\"action\\\":\\\"stopSpeech\\\"\","
        "\"is_final\":true,\"nested\":{\"action\":\"fake\"}},\"action\":\"real\"} trailing";

    std::string_view slice = extractFirstJsonObjectSlice(raw);
    check(!slice.empty(), "extractFirstJsonObjectSlice finds object inside noisy frame");

    Value root;
    std::string err;
    check(parse(slice, root, &err) && root.isObject(), "mini_json::parse succeeds");
    check(root.getInt("code", -1) == 0, "mini_json getInt code == 0");
    check(root.getString("action") == "real", "mini_json ignores nested/inner 'action' strings");

    const Value *data = root.find("data");
    check(data && data->isObject(), "mini_json finds nested data object");
    if (data) {
        const std::string txt = data->getString("asr_result");
        check(txt == "中文 \xF0\x9F\x98\x80 \"action\":\"stopSpeech\"",
              "mini_json decodes \\uXXXX + UTF-16 surrogate pair + escaped quotes");
        check(data->getBool("is_final", false), "mini_json getBool is_final == true");
    }

    // End-to-end StockOcrVoiceBridge synthetic OCR callback emission & idle text safety
    std::string lastEv;
    std::string lastJson;
    openfalcon::StockOcrVoiceCallbacks cbs;
    cbs.emitAidEvent = [&](const std::string &ev, const std::string &json) {
        lastEv = ev;
        lastJson = json;
    };
    cbs.isOcrCaptureActive = []() { return true; };

    auto &bridge = openfalcon::StockOcrVoiceBridge::instance();
    bridge.init("almond_platform", /*preloadMode=*/false, cbs);
    bridge.injectSyntheticOcrForTest("Hello\nYoudao");
    check(lastEv == "scan_result", "injectSyntheticOcrForTest emits scan_result");
    Value ocrVal;
    check(parse(lastJson, ocrVal) && ocrVal.getBool("ok", false) &&
              ocrVal.getString("text") == "Hello Youdao",
          "injectSyntheticOcrForTest normalizes newline and emits valid JSON");

    // Idle handlePreloadTextMsg must be a safe no-op
    char idleMsg[] = "AsrLocal{\"code\":0,\"event\":\"asr.result\"}";
    bridge.handlePreloadTextMsg(nullptr, idleMsg, std::strlen(idleMsg), nullptr);
    bridge.shutdown();
}

void testWifiHelpers() {
    check(openfalcon::unescapeWpaSsidString("\\xe4\\xb8\\xad\\xe6\\x96\\x87_5G") == "中文_5G",
          "unescapeWpaSsidString decodes UTF-8 hex escapes");

    const std::string sampleScan =
        "bssid / frequency / signal level / flags / ssid\n"
        "aa:bb:cc:dd:ee:01\t2412\t-70\t[WPA2-PSK-CCMP][ESS]\tOfficeNet\n"
        "aa:bb:cc:dd:ee:02\t5180\t-45\t[WPA2-PSK-CCMP][ESS]\tOfficeNet\n"
        "aa:bb:cc:dd:ee:03\t2437\t-60\t[WPA2-EAP-CCMP][ESS]\tCampusEAP\n"
        "aa:bb:cc:dd:ee:04\t2462\t-80\t[ESS]\tFreeCafe\n"
        "aa:bb:cc:dd:ee:05\t2462\t-55\t[WPA2-PSK-CCMP][ESS]\t\\xe4\\xb8\\xad\\xe6\\x96\\x87_5G\n"
        "aa:bb:cc:dd:ee:06\t2462\t-50\t[ESS]\t\n";

    const auto entries = openfalcon::parseWpaScanResultsText(sampleScan);
    check(entries.size() == 4, "parseWpaScanResultsText deduplicates SSID and drops empty");
    if (entries.size() == 4) {
        check(entries[0].ssid == "OfficeNet" && entries[0].rssi == -45 && entries[0].security == "PSK",
              "strongest BSSID kept and sorted first (PSK)");
        check(entries[1].ssid == "中文_5G", "hex-escaped UTF-8 SSID sorted second");
        check(entries[2].ssid == "CampusEAP" && entries[2].security == "EAP" && entries[2].secure,
              "EAP network classified correctly");
        check(entries[3].ssid == "FreeCafe" && entries[3].security == "OPEN" && !entries[3].secure,
              "OPEN network classified correctly");
    }
}

void testDalRegistryAndDiag() {
    void *buf = openfalcon::allocateGuardedDalObjectBuffer(4096u);
    check(buf != nullptr, "allocateGuardedDalObjectBuffer succeeds");
    if (buf) {
        auto *bytes = static_cast<unsigned char *>(buf);
        check(bytes[0] == 0 && bytes[4095] == 0, "guarded DAL buffer is zero-initialized");
        bytes[0] = 0x5Au;
        bytes[4095] = 0xA5u;
        check(bytes[0] == 0x5Au && bytes[4095] == 0xA5u, "guarded DAL buffer usable range is writable");
    }

    auto snap = openfalcon::StockOcrVoiceBridge::instance().getDiagSnapshot();
    std::string diagJson = openfalcon::exportStockDiagJson(true, "almond_platform", &snap);
    openfalcon::mini_json::Value parsed;
    check(openfalcon::mini_json::parse(diagJson, parsed) &&
              parsed.getBool("ok", false) &&
              parsed.getBool("sidecarMode", false) &&
              parsed.getString("platformId") == "almond_platform",
          "exportStockDiagJson returns valid structured JSON");
}

void testSettingsNormAndX7pQuirk() {
    check(openfalcon::normalizeStockSettingsPage("") == "index?explicit=1",
          "normalizeStockSettingsPage empty -> index?explicit=1");
    check(openfalcon::normalizeStockSettingsPage("main") == "index?explicit=1",
          "normalizeStockSettingsPage main -> index?explicit=1");
    check(openfalcon::normalizeStockSettingsPage("index") == "index?explicit=1",
          "normalizeStockSettingsPage index -> index?explicit=1");
    check(openfalcon::normalizeStockSettingsPage("bluetooth") == "bt",
          "normalizeStockSettingsPage bluetooth -> bt");
    check(openfalcon::normalizeStockSettingsPage("wlan") == "wifi",
          "normalizeStockSettingsPage wlan -> wifi");
    check(openfalcon::normalizeStockSettingsPage("about") == "about",
          "normalizeStockSettingsPage custom page preserved");

#ifdef OF_PROFILES_DIR
    const std::string pDir = OF_PROFILES_DIR;
    auto evalProfile = [&](const char *file) {
        openfalcon::ProfileDetectTestInputs in;
        in.simulateYoudaoStockDefaults = true;
        in.boardProfileJsonText = readFileAll(pDir + "/" + file);
        return openfalcon::evaluatePlatformProfileForTest(in);
    };
    const auto x7p = evalProfile("youdao-x7pro-stock.json");
    const auto x7 = evalProfile("youdao-x7-stock.json");
    const auto x6pRk = evalProfile("youdao-x6pro-rk3562-stock.json");
    const auto p6 = evalProfile("youdao-p6-stock.json");
    check(x7p.quirks.migrateInvertedGripHandOnce,
          "youdao-x7pro-stock.json enables migrateInvertedGripHandOnce");
    check(!x7.quirks.migrateInvertedGripHandOnce,
          "youdao-x7-stock.json does NOT enable migrateInvertedGripHandOnce");
    check(!x6pRk.quirks.migrateInvertedGripHandOnce,
          "youdao-x6pro-rk3562-stock.json does NOT enable migrateInvertedGripHandOnce");
    check(!p6.quirks.migrateInvertedGripHandOnce,
          "youdao-p6-stock.json does NOT enable migrateInvertedGripHandOnce");
#endif
}

void testYyjsonJQuickAndMiniJsonParity() {
    using namespace openfalcon::mini_json;

    // 1. JQuick::Json::parse STANDARD + COMMENTS + int/double + surrogate pair + depth guard
    {
        std::string err;
        JQuick::Json j = JQuick::Json::parse(
            "{\"i\":42,\"big\":3000000000,\"neg\":-7,\"s\":\"\\uD83D\\uDE80ok\",\"arr\":[true,null,1.5]}",
            err, JQuick::STANDARD);
        check(err.empty() && j.is_object(), "JQuick::Json::parse STANDARD succeeds");
        check(j["i"].is_number() && j["i"].int_value() == 42, "JQuick int value == 42");
        check(j["neg"].is_number() && j["neg"].int_value() == -7, "JQuick neg int == -7");
        check(j["big"].number_value() == 3000000000.0, "JQuick >INT32_MAX stored as double");
        check(j["s"].string_value() == "\xF0\x9F\x9A\x80ok", "JQuick decodes UTF-16 surrogate pair");
        check(j["arr"].is_array() && j["arr"][0].bool_value() && j["arr"][1].is_null() &&
                  j["arr"][2].number_value() == 1.5,
              "JQuick decodes bool/null/real array");

        std::string cerr;
        JQuick::Json jc = JQuick::Json::parse(
            "// line comment\n{\"a\": /* block */ 1}\n", cerr, JQuick::COMMENTS);
        check(cerr.empty() && jc["a"].int_value() == 1, "JQuick::Json::parse COMMENTS succeeds");

        std::string serr;
        (void)JQuick::Json::parse("// disallowed\n{\"a\":1}", serr, JQuick::STANDARD);
        check(!serr.empty(), "JQuick STANDARD rejects comments");

        std::string deep(210, '[');
        deep.append(210, ']');
        std::string derr;
        (void)JQuick::Json::parse(deep, derr, JQuick::STANDARD);
        check(!derr.empty(), "JQuick rejects nesting depth > 200");

        std::string multi = "/* head */ {\"x\":1} // mid\n {\"x\":2}  ";
        std::string::size_type stopPos = 0;
        std::string merr;
        auto vec = JQuick::Json::parse_multi(multi, stopPos, merr, JQuick::COMMENTS);
        check(merr.empty() && vec.size() == 2 && vec[0]["x"].int_value() == 1 &&
                  vec[1]["x"].int_value() == 2 && stopPos == multi.size(),
              "JQuick::Json::parse_multi parses 2 objects and advances stopPos accurately");
    }

    // 2. mini_json::parse allowComments=false vs true + coercions
    {
        Value v;
        std::string err;
        check(!parse("/* c */ {\"k\":1}", v, &err, false),
              "mini_json strict mode rejects comments");
        err.clear();
        check(parse("/* c */ {\"k\":1,\"flag\":\"true\",\"n\":\"42\",}", v, &err, true) &&
                  v.getInt("k") == 1 && v.getBool("flag") && v.getInt("n") == 42,
              "mini_json allowComments parses comments/trailing comma with coercions");
        check(!parse("", v, &err), "mini_json rejects empty input");
    }
}

} // namespace

int main() {
    testChunkedIpc();
    testMiniJsonAndOcrVoice();
    testYyjsonJQuickAndMiniJsonParity();
    testWifiHelpers();
    testDalRegistryAndDiag();
    testSettingsNormAndX7pQuirk();

    if (g_failures > 0) {
        std::fprintf(stderr, "[ERROR] stock_integration_test failed (%d failure(s))\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "[PASS] stock_integration_test all checks passed.\n");
    return 0;
}
