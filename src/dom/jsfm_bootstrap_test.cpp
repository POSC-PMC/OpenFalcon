// SPDX-License-Identifier: MIT
#include "jsfm_bootstrap.h"

extern "C" {
#include "quickjs.h"
}

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

static void assertCompiles(JSContext *ctx, const char *name, const char *code) {
    JSValue compiled = JS_Eval(ctx, code, std::strlen(code), name, JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(compiled)) {
        JSValue exc = JS_GetException(ctx);
        const char *msg = JS_ToCString(ctx, exc);
        fprintf(stderr, "[FAIL] Syntax error compiling %s: %s\n", name, msg ? msg : "?");
        if (msg) JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, exc);
        std::exit(1);
    }
    JS_FreeValue(ctx, compiled);
    printf("[PASS] compile: %s (%zu bytes)\n", name, std::strlen(code));
}

int main() {
    JSRuntime *rt = JS_NewRuntime();
    assert(rt);
    JSContext *ctx = JS_NewContext(rt);
    assert(ctx);

    assertCompiles(ctx, "jsfm_pre_vue.js", openfalcon::kPreVueBootstrapJs);
    assertCompiles(ctx, "jsfm_post_vue.js", openfalcon::kPostVueBootstrapJs);

    // Provide a minimal stub for C++ DOM bridge globals expected by jsfm_pre_vue.js
    const char *stubs =
        "globalThis.__of_create_node = function(){ return 1; };\n"
        "globalThis.__of_set_attr = function(){};\n"
        "globalThis.__of_set_style = function(){};\n"
        "globalThis.__of_append = function(){};\n"
        "globalThis.__of_insert_before = function(){};\n"
        "globalThis.__of_remove = function(){};\n"
        "globalThis.__of_set_text = function(){};\n"
        "globalThis.__of_set_root = function(){};\n"
        "globalThis.__of_mark_dirty = function(){};\n"
        "globalThis.__of_add_event = function(){};\n"
        "globalThis.__of_set_timeout = function(){ return 1; };\n"
        "globalThis.__of_clear_timeout = function(){};\n"
        "globalThis.__of_now_ms = function(){ return 0; };\n"
        "globalThis.__of_log = function(){};\n"
        "globalThis.__of_viewport_w = 800;\n"
        "globalThis.__of_viewport_h = 254;\n";
    JSValue sr = JS_Eval(ctx, stubs, std::strlen(stubs), "<stubs>", JS_EVAL_TYPE_GLOBAL);
    assert(!JS_IsException(sr));
    JS_FreeValue(ctx, sr);

    // Smoke-evaluate kPreVueBootstrapJs in a fresh QuickJS context
    JSValue r = JS_Eval(ctx, openfalcon::kPreVueBootstrapJs,
                        std::strlen(openfalcon::kPreVueBootstrapJs),
                        "jsfm_pre_vue.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        JSValue exc = JS_GetException(ctx);
        const char *msg = JS_ToCString(ctx, exc);
        fprintf(stderr, "[FAIL] Evaluating jsfm_pre_vue.js threw: %s\n", msg ? msg : "?");
        if (msg) JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, exc);
        return 1;
    }
    JS_FreeValue(ctx, r);

    const char *checkExpr =
        "(globalThis.window === globalThis) && "
        "(typeof globalThis.setTimeout === 'function') && "
        "(typeof globalThis.URL === 'function') && "
        "(typeof globalThis.TextEncoder === 'function')";
    JSValue ok = JS_Eval(ctx, checkExpr, std::strlen(checkExpr), "<check>", JS_EVAL_TYPE_GLOBAL);
    assert(!JS_IsException(ok));
    assert(JS_ToBool(ctx, ok) == 1);
    JS_FreeValue(ctx, ok);
    printf("[PASS] pre-vue bootstrap runtime smoke checks\n");

    // Verify inline style delta fast-path (__of_apply_inline_style) avoids re-invoking __of_apply_style_Batch
    const char *inlineCheck =
        "(function(){"
        "  var batchCalls = 0, inlineCalls = 0;"
        "  globalThis.__of_apply_style_Batch = function(){ batchCalls++; };"
        "  globalThis.__of_apply_inline_style = function(){ inlineCalls++; return true; };"
        "  globalThis.__of_apply_cached_style = function(){ return false; };"
        "  globalThis.__of_global_styles = { danmaku: { position: 'absolute', color: '#fff', fontSize: '20px' } };"
        "  var el = globalThis.document.createElement('div');"
        "  el.setAttribute('class', 'danmaku');"
        "  batchCalls = 0; inlineCalls = 0;"
        "  el.style.transform = 'translateX(-10px)';"
        "  var b1 = batchCalls, i1 = inlineCalls;"
        "  el.style.transform = 'translateX(-20px)';"
        "  return (b1 === 1 && i1 === 0 && batchCalls === 1 && inlineCalls === 1);"
        "})()";
    JSValue inlineOk = JS_Eval(ctx, inlineCheck, std::strlen(inlineCheck), "<inline_check>", JS_EVAL_TYPE_GLOBAL);
    assert(!JS_IsException(inlineOk));
    assert(JS_ToBool(ctx, inlineOk) == 1);
    JS_FreeValue(ctx, inlineOk);
    printf("[PASS] inline style delta fast-path (__of_apply_inline_style)\n");

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    printf("ALL jsfm_bootstrap_test PASSED\n");
    return 0;
}
