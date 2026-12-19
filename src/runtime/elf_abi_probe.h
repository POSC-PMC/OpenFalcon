// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon::runtime_internal {

struct HostAbiCaps {
    int glibcMinor = 29;
    int glibcxxPatch = 28;
    int cxxabiMinor = 11;
};

struct FailedPluginDiag {
    std::string fileName;
    std::string elfArch;
    int elfBits = 0;
    std::string libcKind;
    std::vector<std::string> dtNeeded;
    int maxGlibcMinor = 0;
    int maxGlibcxxPatch = 0;
    int maxCxxabiMinor = 0;
    std::string dlError;
    std::string summary;
    std::string uiTitle;
    std::string uiDetail;
};

std::string readTextFile(const std::string &path);
bool readBinaryFile(const std::string &path, std::vector<uint8_t> &out);
std::string executableDir();
std::string runtimeModuleDir();
std::string findFirstExisting(const std::vector<std::string> &candidates);
std::vector<std::string> resolveExtraLibsDirs();
void appendColonPathUnique(std::string &colonList, const std::string &dir);
void appendColonEnvUnique(const char *envName, const std::string &dir);

const HostAbiCaps &getHostAbiCaps();
std::string jsonEscapeStr(const std::string &s);
std::string jsonExtractFieldStr(const std::string &json, const std::string &key);
int jsonExtractFieldInt(const std::string &json, const std::string &key, int defVal = 0);
bool jsonExtractFieldBool(const std::string &json, const std::string &key, bool defVal = false);
std::string urlEncodeComponent(const std::string &s);
FailedPluginDiag inspectFailedPluginElf(const std::string &fullPath,
                                        const std::string &fileName,
                                        const std::string &dlError);
bool forwardHttpUnixCommand(const std::string &sockPath,
                            const std::string &method,
                            const std::string &uri,
                            const std::string &body,
                            std::string &outResp);
long readMemAvailableKB();
long readMemTotalKB();

} // namespace openfalcon::runtime_internal
