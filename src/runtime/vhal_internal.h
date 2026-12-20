// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon::vhal_internal {

struct VhalHookSlotSpec {
    const char *symName;
    void *replacement;
};

std::string resolvePathReal(const std::string &path);
bool hasDirPrefix(const std::string &path, const char *prefix);
std::string inferAppIdFromPluginPath(const std::string &canonPath);

bool isSubEngineMode();
const std::vector<VhalHookSlotSpec> &vhalHookTable(bool fsAndOpenOnly);
void ensureRealLibcLoaded();

} // namespace openfalcon::vhal_internal
