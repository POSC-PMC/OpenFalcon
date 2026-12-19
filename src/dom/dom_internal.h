// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dom_bridge.h"

#include <cstdint>

namespace openfalcon::dom_internal {

int64_t bridgeMonotonicMs();
void drainPendingMicrotasks(JSContext *ctx);

} // namespace openfalcon::dom_internal
