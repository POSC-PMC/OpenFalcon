// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

namespace openfalcon {

constexpr uint32_t kOfSubEngineShmMagic = 0x4F465348u; // "OFSH"
constexpr uint32_t kOfSubEngineShmVersion = 1u;
constexpr uint32_t kOfSubEngineShmPageAlign = 4096u;
constexpr uint32_t kOfSubBootCapChunkedIpc = (1u << 16);
constexpr uint32_t kOfSubBootCapDmaBuf     = (1u << 17);
constexpr uint32_t kOfSubFrameFlagDmaBuf   = (1u << 31);
constexpr size_t   kOfSubDmaBufSlots       = 4u;
constexpr size_t   kOfSubMaxAncillaryFds   = 4u;
constexpr uint32_t kOfDrmFormatArgb8888    = 0x34325241u; // 'AR24' (BGRA8 in LE)
constexpr uint32_t kOfSubReqCapChunkedIpc  = (1u << 31);
constexpr uint32_t kOfSubMsgHasChunksMagic = 0x43480000u; // "CH" << 16 | streamId
constexpr size_t   kOfSubMsgMaxInlineText  = 1935u;
constexpr size_t   kOfSubMsgMaxChunkedBytes = 256u * 1024u;

struct alignas(8) OfSubEngineShmHeader {
    uint32_t magic;       // kOfSubEngineShmMagic
    uint32_t version;     // kOfSubEngineShmVersion
    uint32_t width;       // logical viewport width
    uint32_t height;      // logical viewport height
    uint32_t stride;      // width * 4 (ARGB32)
    uint32_t frameBytes;  // stride * height
    uint32_t uiOffset[2]; // byte offsets for double-buffered UI planes
    uint32_t uiReadySlot; // 0 or 1
    uint32_t uiFrameSeq;  // incremented by child on each presented frame
    uint32_t vfbActive;   // 1 when child holds virtual /dev/fb0 open
    uint32_t vfbYOffset;  // current pan yoffset (0 or height)
    uint32_t vfbFrameSeq; // incremented when virtual /dev/fb0 updates
    uint32_t rotate180;   // 1 when host screen is rotated 180 deg
    uint32_t bootDone;    // 1 (+ optional capability bits like kOfSubBootCapChunkedIpc) once ready
    uint32_t bootFailed;  // 1 if sub-engine initial launch failed
};
static_assert(sizeof(OfSubEngineShmHeader) == 64, "OfSubEngineShmHeader must be 64 bytes");

enum class OfSubMsgType : uint32_t {
    // Child -> Host
    FramePresented  = 1,
    NavRequest      = 2,
    ToastRequest    = 3,
    ImeOpenRequest  = 5,
    ImeCloseRequest = 6,
    ChannelRpcReq   = 7,
    GuardrailEvent  = 8, // param0=action(0=blocked,1=sanitized,2=warned), appId=app, text="category|api|target|reason"
    SetImmersiveMode = 9, // param0=active(0/1)
    SetTouchProfile = 10, // param0=0(Auto),1(Standard),2(GameUi),3(GamePlay)
    DmaBufSetup     = 11, // param0=(w<<16)|h, param1=drmFourcc, reserved=ringGen, text="p0,p1,p2,p3", SCM_RIGHTS=4 fds

    // Host -> Child
    TouchEvent      = 100, // param0=TouchPhase, param1=pointerSlot
    NavigateBack    = 101,
    SetRotate180    = 102,
    LifecycleShow   = 103,
    Shutdown        = 104,
    FrameAck        = 105, // param0=frameSeq, timestampMs=hostNowMs
    ImeResult       = 106, // param0=confirmed(0/1), appId=uuid, text=UTF-8
    ChannelRpcResp  = 107, // param0=reqId, param1=ok(0/1), text=JSON result/error
    AidEvent        = 108, // appId=evType, text=rawJson
    LaunchStockApp  = 109, // param0=allowStockHome(0/1), param1=mode|flags|preset, appId=targetAppId, text=page
    CloseStockApp   = 110, // param0=force(0/1), appId=targetAppId
    SetShellMode    = 111, // param0=1 for stock home mode, 0 for openfalcon MD3 home mode
    SetGuardrailPolicy = 112, // param0=globalMode(0..2), param1=categoryFlags, text=json({"presets":[...],"overrides":{...}})
    SetImeCapture   = 113, // param0=active(0/1)
    VoiceControl    = 114, // param0=StockVoiceAction(0=Toggle,1=Start,2=Stop,3=Cancel)
    SetAudioRoute   = 115, // param0=stockType(0=speaker,4=bt), appId=btMac, text=deviceName
    KeyEvent        = 116, // param0=action(1=down,0=up), param1=linuxKeyCode, appId=keyName
    InjectTestOcr   = 117, // text=synthetic OCR UTF-8 string
    SyncStockToggle = 118, // param0=0(wifi)/1(bluetooth), param1=0(off)/1(on)
    DmaBufAck       = 119, // param0=ringGen, param1=ok(0/1)

    // Bidirectional chunked continuation for text > kOfSubMsgMaxInlineText (1935 bytes)
    PayloadChunk    = 200, // param0=streamId(1..65535), param1=chunkIndex, reserved=totalChunks, text=chunk
};

struct alignas(8) OfSubEngineMsg {
    uint32_t type;        // OfSubMsgType
    uint32_t param0;      // TouchPhase / rotate180 / forceClose / frameSeq / reqId / maxLen / streamId
    uint32_t param1;      // uiReadySlot / pointerSlot / durationMs / visible / ok / initialPage / chunkIndex
    uint32_t reserved;    // FramePresented packed dims / PayloadChunk totalChunks / final chunk "CH"|streamId
    float x;              // logical x
    float y;              // logical y
    int64_t timestampMs;  // monotonic event time
    char appId[80];       // NavRequest target appId / IME uuid / RPC method / AidEvent type
    char text[1936];      // NavRequest page / Toast text / IME JSON / RPC JSON / AidEvent JSON / chunk
};
static_assert(sizeof(OfSubEngineMsg) == 2048, "OfSubEngineMsg must be 2048 bytes");
static_assert(sizeof(OfSubEngineMsg{}.text) - 1 == kOfSubMsgMaxInlineText, "kOfSubMsgMaxInlineText mismatch");

inline bool sendOfSubEnginePacketReliable(int fd, const OfSubEngineMsg &msg, int maxWaitMs = 250) {
    if (fd < 0) return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs > 0 ? maxWaitMs : 1);
    for (;;) {
        ssize_t n = ::send(fd, &msg, sizeof(msg), MSG_NOSIGNAL);
        if (n == static_cast<ssize_t>(sizeof(msg))) {
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && maxWaitMs > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            int remMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (remMs <= 0) remMs = 1;
            struct pollfd pfd{fd, POLLOUT, 0};
            int prc = ::poll(&pfd, 1, remMs);
            if (prc > 0 && (pfd.revents & POLLOUT)) continue;
            if (prc < 0 && errno == EINTR) continue;
        }
        return false;
    }
}

inline bool sendOfSubEnginePacketWithFds(int fd,
                                         const OfSubEngineMsg &msg,
                                         const int *fds,
                                         size_t fdCount,
                                         int maxWaitMs = 250) {
    if (fd < 0) return false;
    if (fdCount == 0 || !fds) {
        return sendOfSubEnginePacketReliable(fd, msg, maxWaitMs);
    }
    if (fdCount > kOfSubMaxAncillaryFds) {
        return false;
    }
    struct iovec iov{};
    iov.iov_base = const_cast<OfSubEngineMsg *>(&msg);
    iov.iov_len = sizeof(msg);

    alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * kOfSubMaxAncillaryFds)];
    std::memset(cbuf, 0, sizeof(cbuf));

    struct msghdr msgh{};
    msgh.msg_iov = &iov;
    msgh.msg_iovlen = 1;
    msgh.msg_control = cbuf;
    msgh.msg_controllen = static_cast<socklen_t>(CMSG_SPACE(sizeof(int) * fdCount));

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msgh);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = static_cast<socklen_t>(CMSG_LEN(sizeof(int) * fdCount));
    std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fdCount);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs > 0 ? maxWaitMs : 1);
    for (;;) {
        ssize_t n = ::sendmsg(fd, &msgh, MSG_NOSIGNAL);
        if (n == static_cast<ssize_t>(sizeof(msg))) {
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && maxWaitMs > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            int remMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (remMs <= 0) remMs = 1;
            struct pollfd pfd{fd, POLLOUT, 0};
            int prc = ::poll(&pfd, 1, remMs);
            if (prc > 0 && (pfd.revents & POLLOUT)) continue;
            if (prc < 0 && errno == EINTR) continue;
        }
        return false;
    }
}

inline ssize_t recvOfSubEnginePacketWithFds(int fd,
                                            OfSubEngineMsg &outMsg,
                                            int *outFds,
                                            size_t maxFds,
                                            size_t &outFdCount) {
    outFdCount = 0;
    if (fd < 0) return -1;

    struct iovec iov{};
    iov.iov_base = &outMsg;
    iov.iov_len = sizeof(outMsg);

    alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * (kOfSubMaxAncillaryFds + 2u))];
    std::memset(cbuf, 0, sizeof(cbuf));

    struct msghdr msgh{};
    msgh.msg_iov = &iov;
    msgh.msg_iovlen = 1;
    msgh.msg_control = cbuf;
    msgh.msg_controllen = sizeof(cbuf);

    ssize_t n = ::recvmsg(fd, &msgh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n <= 0) {
        return n;
    }

    const bool badPacket = (static_cast<size_t>(n) < sizeof(OfSubEngineMsg)) ||
                           ((msgh.msg_flags & MSG_CTRUNC) != 0);
    size_t kept = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msgh); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msgh, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        if (cmsg->cmsg_len < CMSG_LEN(0)) {
            continue;
        }
        const size_t dataBytes = static_cast<size_t>(cmsg->cmsg_len) - static_cast<size_t>(CMSG_LEN(0));
        const size_t nFds = dataBytes / sizeof(int);
        const auto *fdData = reinterpret_cast<const unsigned char *>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < nFds; ++i) {
            int rfd = -1;
            std::memcpy(&rfd, fdData + i * sizeof(int), sizeof(int));
            if (rfd < 0) continue;
            if (!badPacket && outFds && kept < maxFds) {
#if MSG_CMSG_CLOEXEC == 0
                int fl = ::fcntl(rfd, F_GETFD, 0);
                if (fl >= 0) (void)::fcntl(rfd, F_SETFD, fl | FD_CLOEXEC);
#endif
                outFds[kept++] = rfd;
            } else {
                ::close(rfd);
            }
        }
    }

    if (badPacket) {
        if (outFds) {
            for (size_t i = 0; i < kept; ++i) {
                if (outFds[i] >= 0) ::close(outFds[i]);
                outFds[i] = -1;
            }
        }
        outFdCount = 0;
        errno = EPROTO;
        return -1;
    }

    outFdCount = kept;
    return n;
}

inline uint16_t nextOfSubChunkStreamId() {
    static std::atomic<uint32_t> sSeq{1u};
    uint32_t v = sSeq.fetch_add(1u, std::memory_order_relaxed);
    uint16_t id = static_cast<uint16_t>(v & 0xFFFFu);
    if (id == 0) {
        id = static_cast<uint16_t>(sSeq.fetch_add(1u, std::memory_order_relaxed) & 0xFFFFu);
        if (id == 0) id = 1u;
    }
    return id;
}

inline bool sendOfSubEngineTextMsg(int fd,
                                   OfSubMsgType type,
                                   uint32_t p0,
                                   uint32_t p1,
                                   const std::string &appId,
                                   const std::string &fullText,
                                   bool peerSupportsChunking,
                                   int maxWaitMs = 250) {
    if (fd < 0) return false;

    if (fullText.size() <= kOfSubMsgMaxInlineText || !peerSupportsChunking) {
        OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(type);
        msg.param0 = p0;
        msg.param1 = p1;
        msg.reserved = 0;
        if (!appId.empty()) {
            std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
        }
        if (!fullText.empty()) {
            const size_t copyLen = fullText.size() < kOfSubMsgMaxInlineText
                                       ? fullText.size()
                                       : kOfSubMsgMaxInlineText;
            std::memcpy(msg.text, fullText.data(), copyLen);
            msg.text[copyLen] = '\0';
        }
        return sendOfSubEnginePacketReliable(fd, msg, maxWaitMs);
    }

    if (fullText.size() > kOfSubMsgMaxChunkedBytes) {
        return false;
    }

    const uint16_t streamId = nextOfSubChunkStreamId();
    const size_t totalChunks = (fullText.size() + kOfSubMsgMaxInlineText - 1u) / kOfSubMsgMaxInlineText;
    for (size_t idx = 0; idx + 1u < totalChunks; ++idx) {
        const size_t off = idx * kOfSubMsgMaxInlineText;
        OfSubEngineMsg chunk{};
        chunk.type = static_cast<uint32_t>(OfSubMsgType::PayloadChunk);
        chunk.param0 = static_cast<uint32_t>(streamId);
        chunk.param1 = static_cast<uint32_t>(idx);
        chunk.reserved = static_cast<uint32_t>(totalChunks);
        std::memcpy(chunk.text, fullText.data() + off, kOfSubMsgMaxInlineText);
        chunk.text[kOfSubMsgMaxInlineText] = '\0';
        if (!sendOfSubEnginePacketReliable(fd, chunk, maxWaitMs)) {
            return false;
        }
    }

    const size_t lastOff = (totalChunks - 1u) * kOfSubMsgMaxInlineText;
    const size_t lastLen = fullText.size() - lastOff;
    OfSubEngineMsg finalMsg{};
    finalMsg.type = static_cast<uint32_t>(type);
    finalMsg.param0 = p0;
    finalMsg.param1 = p1;
    finalMsg.reserved = kOfSubMsgHasChunksMagic | static_cast<uint32_t>(streamId);
    if (!appId.empty()) {
        std::snprintf(finalMsg.appId, sizeof(finalMsg.appId), "%s", appId.c_str());
    }
    std::memcpy(finalMsg.text, fullText.data() + lastOff, lastLen);
    finalMsg.text[lastLen] = '\0';
    return sendOfSubEnginePacketReliable(fd, finalMsg, maxWaitMs);
}

class OfSubIpcChunkAssembler {
public:
    bool consume(const OfSubEngineMsg &msg, std::string &outFullText) {
        if (static_cast<OfSubMsgType>(msg.type) == OfSubMsgType::PayloadChunk) {
            const uint32_t streamId = msg.param0 & 0xFFFFu;
            const uint32_t chunkIdx = msg.param1;
            const uint32_t totalChunks = msg.reserved;
            if (streamId == 0 || totalChunks < 2u || chunkIdx + 1u >= totalChunks) {
                return false;
            }
            const size_t len = ::strnlen(msg.text, sizeof(msg.text));
            if (chunkIdx == 0) {
                Slot *slot = findOrEvictSlot(streamId);
                slot->active = true;
                slot->streamId = streamId;
                slot->expectedIdx = 1u;
                slot->totalChunks = totalChunks;
                slot->buf.assign(msg.text, len);
                return false;
            }
            Slot *slot = findSlot(streamId);
            if (!slot || !slot->active || slot->expectedIdx != chunkIdx ||
                slot->totalChunks != totalChunks ||
                slot->buf.size() + len > kOfSubMsgMaxChunkedBytes) {
                if (slot) resetSlot(*slot);
                return false;
            }
            slot->buf.append(msg.text, len);
            slot->expectedIdx = chunkIdx + 1u;
            return false;
        }

        if ((msg.reserved & 0xFFFF0000u) == kOfSubMsgHasChunksMagic) {
            const uint32_t streamId = msg.reserved & 0xFFFFu;
            Slot *slot = findSlot(streamId);
            if (!slot || !slot->active || slot->expectedIdx + 1u != slot->totalChunks) {
                if (slot) resetSlot(*slot);
                outFullText.clear();
                return true;
            }
            const size_t len = ::strnlen(msg.text, sizeof(msg.text));
            if (slot->buf.size() + len > kOfSubMsgMaxChunkedBytes) {
                resetSlot(*slot);
                outFullText.clear();
                return true;
            }
            slot->buf.append(msg.text, len);
            outFullText = std::move(slot->buf);
            resetSlot(*slot);
            return true;
        }

        outFullText.assign(msg.text, ::strnlen(msg.text, sizeof(msg.text)));
        return true;
    }

    void reset() {
        for (auto &s : mSlots) {
            resetSlot(s);
        }
    }

private:
    static constexpr size_t kMaxSlots = 8;
    struct Slot {
        bool active = false;
        uint32_t streamId = 0;
        uint32_t expectedIdx = 0;
        uint32_t totalChunks = 0;
        std::string buf;
    };

    Slot *findSlot(uint32_t streamId) {
        for (auto &s : mSlots) {
            if (s.active && s.streamId == streamId) return &s;
        }
        return nullptr;
    }

    Slot *findOrEvictSlot(uint32_t streamId) {
        if (Slot *existing = findSlot(streamId)) {
            resetSlot(*existing);
            return existing;
        }
        for (auto &s : mSlots) {
            if (!s.active) return &s;
        }
        Slot *victim = &mSlots[mNextEvict % kMaxSlots];
        ++mNextEvict;
        resetSlot(*victim);
        return victim;
    }

    static void resetSlot(Slot &s) {
        s.active = false;
        s.streamId = 0;
        s.expectedIdx = 0;
        s.totalChunks = 0;
        s.buf.clear();
    }

    Slot mSlots[kMaxSlots]{};
    size_t mNextEvict = 0;
};

} // namespace openfalcon
