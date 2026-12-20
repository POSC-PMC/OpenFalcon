// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dom_bridge.h"

#include <cstdint>

namespace openfalcon::dom_internal {

int64_t bridgeMonotonicMs();
void drainPendingMicrotasks(JSContext *ctx);

bool computeNodeScreenRect(DomNode *node, float vw, float vh,
                           float &outX, float &outY, float &outW, float &outH);

JSValue js_of_canvas_cmd(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv);
JSValue js_of_canvas_batch(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv);
JSValue js_of_image_probe(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv);
JSValue js_of_canvas_get_image_data(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv);
JSValue js_of_canvas_put_image_data(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv);

} // namespace openfalcon::dom_internal
