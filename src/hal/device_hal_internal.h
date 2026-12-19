// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon::hal_internal {

int64_t halNowMs();
std::string readSmallText(const std::string &path);
bool writeSmallText(const std::string &path, const char *text);
void spawnDetachedShell(const char *cmd);
bool runBinaryWaitTimeout(const char *path, char *const argv[], int timeoutMs);
bool isWifiIfaceUp(const std::string &iface, bool *outExists = nullptr);

const std::vector<std::string> &writableTouchSuspendNodes();
bool isAnyTouchscreenSuspended();
void resumeKnownTouchscreenNodes();

} // namespace openfalcon::hal_internal
