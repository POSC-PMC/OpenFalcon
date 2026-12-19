// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace openfalcon {

struct SelfWestonSessionResult {
    bool ok = false;
    int pid = -1;
    std::string runtimeDir;
    std::string socketPath;
};

SelfWestonSessionResult bootstrapSelfManagedWestonSession(int bufW, int bufH);
void stopSelfManagedWestonSession(int &pidInOut, std::string &socketPathInOut);

} // namespace openfalcon
