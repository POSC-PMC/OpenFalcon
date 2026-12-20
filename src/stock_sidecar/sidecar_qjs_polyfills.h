// SPDX-License-Identifier: MIT
#pragma once

extern "C" {
#include "quickjs.h"
}

#include <string>

#pragma GCC visibility push(hidden)
namespace openfalcon::sidecar_internal {

// Provided by stock_sidecar_preload.cpp
bool isSidecarEnabled();
bool isSidecarOwner();
std::string sidecarCanonicalLexPath(const std::string &raw);
bool checkSidecarPathMutationHook(const char *rawPath,
                                  int dirfd,
                                  const char *apiName,
                                  std::string *outResolved = nullptr);
std::string querySidecarFallbackAppId();

// Provided by sidecar_qjs_polyfills.cpp
void ensureStockSidecarJqPolyfills();

} // namespace openfalcon::sidecar_internal
#pragma GCC visibility pop
