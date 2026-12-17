// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace openfalcon {

constexpr uint32_t kOfSubEngineShmMagic = 0x4F465348u; // "OFSH"
constexpr uint32_t kOfSubEngineShmVersion = 1u;
constexpr uint32_t kOfSubEngineShmPageAlign = 4096u;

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
    uint32_t bootDone;    // 1 once sub-engine initial launch finishes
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
};

struct alignas(8) OfSubEngineMsg {
    uint32_t type;        // OfSubMsgType
    uint32_t param0;      // TouchPhase / rotate180 / forceClose / frameSeq / reqId / maxLen
    uint32_t param1;      // uiReadySlot / pointerSlot / durationMs / visible / ok / initialPage
    uint32_t reserved;
    float x;              // logical x
    float y;              // logical y
    int64_t timestampMs;  // monotonic event time
    char appId[80];       // NavRequest target appId / IME uuid / RPC method / AidEvent type
    char text[1936];      // NavRequest page / Toast text / IME JSON / RPC JSON / AidEvent JSON
};
static_assert(sizeof(OfSubEngineMsg) == 2048, "OfSubEngineMsg must be 2048 bytes");

} // namespace openfalcon
