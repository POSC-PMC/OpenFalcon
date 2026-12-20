// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/platform_config.h"

#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon::hal_internal {

struct ParsedHeadSetStatus {
    bool present = false;
    int code = 0;
    std::string payload;
};

int64_t halNowMs();
std::string readSmallText(const std::string &path);
bool writeSmallText(const std::string &path, const char *text);
void spawnDetachedShell(const char *cmd);
bool runBinaryWaitTimeout(const char *path, char *const argv[], int timeoutMs);
std::string runBinaryCaptureTimeout(const char *path, char *const argv[], int timeoutMs);
bool isWifiIfaceUp(const std::string &iface, bool *outExists = nullptr);

int codecRawToPercentHal(int raw, const HardwareHalConfig &hal);
int percentToCodecRawHal(int pct, const HardwareHalConfig &hal);
ParsedHeadSetStatus parseStockHeadSetStatusText(const std::string &raw);
bool isValidMacAddress(const std::string &s);

const std::vector<std::string> &writableTouchSuspendNodes();
bool isAnyTouchscreenSuspended();
void resumeKnownTouchscreenNodes();

} // namespace openfalcon::hal_internal
