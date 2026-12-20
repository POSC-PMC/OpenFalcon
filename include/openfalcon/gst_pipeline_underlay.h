// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace openfalcon {

// Hardware capability probe: returns true only if kmssink and overlay planeId are valid/safe on this device.
bool probeDrmOverlayPlane(int planeId);
bool isKmssinkOverlayPlaneSafe(int planeId);
bool isVideoBackendBlocked();
std::string queryDrmOverlayProbeDetail();
std::string queryVideoBackendSummary();

struct VideoVirtualizedScreenSize {
    int width = 0;
    int height = 0;
    int rotation = 0;
    int xoffset = 0;
    int yoffset = 0;
};
bool computeVirtualizedScreenSizeForVideo(VideoVirtualizedScreenSize &out);

// Track active compositor window 180-degree flip state (left vs right grip hand) for video virtualization.
void setActiveWindowRotated180(bool rotated180);
bool isActiveWindowRotated180();

// Patch third-party plugin ELF GOT/PLT hooks (e.g. VHAL + gst_parse_launch via dlsym) and register media cleanup callbacks.
void installPluginMediaHooks(const std::string &pluginSoPath, const std::string &ownerAppId = "");
void forceReleasePluginMediaPipelines();
void forceReleasePluginMediaPipelinesForApp(const std::string &appId);
std::string rewriteGstPipelineForDevice(const std::string &desc);

// Hook used by VHAL's dlsym trampoline to intercept gst_parse_launch lookups without coupling VHAL to GStreamer.
void *vhalLookupGstPluginDlsym(void *handle, const char *symbol);

// Shared BGRx underlay frame bridge when third-party GStreamer pipelines (e.g. shota/loli)
// run inside an active Wayland compositor without Rockchip bottom-layer waylandsink.
uint64_t getExternalVideoUnderlaySeq();
bool lockExternalVideoUnderlayFrame(const uint32_t **outArgb,
                                    int *outW,
                                    int *outH,
                                    int *outStrideBytes,
                                    uint64_t *outSeq);
void unlockExternalVideoUnderlayFrame();
void clearExternalVideoUnderlayFrame();
void setExternalVideoUnderlayWakeCallback(std::function<void()> cb);

} // namespace openfalcon
