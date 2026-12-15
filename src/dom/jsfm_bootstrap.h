// SPDX-License-Identifier: MIT
#pragma once

namespace openfalcon {

// Phase 1: Evaluated BEFORE third_party/vue2/vue.runtime.common.prod.js
static const char *const kPreVueBootstrapJs = R"JS(
(function(g) {
  g.global = g;
  Object.defineProperty(g, "window", {
    get: function() { return g; },
    set: function() {},
    configurable: false,
    enumerable: true
  });
  g.self = g;

  var _proc = g.process || { env: { NODE_ENV: "production" }, nextTick: function(fn) { Promise.resolve().then(fn); } };
  Object.defineProperty(g, "process", {
    get: function() { return _proc; },
    set: function() {},
    configurable: false,
    enumerable: true
  });
  if (!g.navigator) {
    var uaModel = g.__of_shortModel || g.__of_deviceModel || "OpenFalcon";
    g.navigator = { userAgent: "OpenFalcon/1.0 (Linux; " + uaModel + ")", language: "zh-CN", platform: "Linux" };
  }
  if (!g.location) {
    g.location = { href: "falcon://app/index", protocol: "falcon:", host: "app", pathname: "/index", search: "", hash: "" };
  }
  if (!g.performance) {
    g.performance = {
      timeOrigin: Date.now(),
      now: function() {
        return typeof g.__of_monotonic_ms === "function" ? g.__of_monotonic_ms() : Date.now();
      }
    };
  }
  if (typeof g.queueMicrotask !== "function") {
    g.queueMicrotask = function(cb) {
      if (typeof cb !== "function") throw new TypeError("queueMicrotask expects a function");
      Promise.resolve().then(cb);
    };
  }

  // Base64 & UTF-8 TextEncoder/TextDecoder polyfills (required by mini-apps without DOM globals)
  var kB64Chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  var kB64Lookup = (function() {
    var m = {};
    for (var i = 0; i < kB64Chars.length; i++) m[kB64Chars.charAt(i)] = i;
    return m;
  })();
  if (typeof g.btoa !== "function") {
    g.btoa = function(input) {
      var s = String(input == null ? "" : input);
      var chunks = [];
      for (var c = 0; c < s.length; c += 3072) {
        var end = Math.min(s.length, c + 3072);
        var codes = [];
        for (var i = c; i < end; i += 3) {
          var b0 = s.charCodeAt(i) & 0xff;
          var has1 = (i + 1) < s.length;
          var has2 = (i + 2) < s.length;
          var b1 = has1 ? (s.charCodeAt(i + 1) & 0xff) : 0;
          var b2 = has2 ? (s.charCodeAt(i + 2) & 0xff) : 0;
          var triplet = (b0 << 16) | (b1 << 8) | b2;
          codes.push(
            kB64Chars.charCodeAt((triplet >> 18) & 0x3f),
            kB64Chars.charCodeAt((triplet >> 12) & 0x3f),
            has1 ? kB64Chars.charCodeAt((triplet >> 6) & 0x3f) : 61,
            has2 ? kB64Chars.charCodeAt(triplet & 0x3f) : 61
          );
        }
        chunks.push(String.fromCharCode.apply(null, codes));
      }
      return chunks.join("");
    };
  }
  if (typeof g.atob !== "function") {
    g.atob = function(input) {
      var s = String(input == null ? "" : input).replace(/[\t\n\f\r ]+/g, "").replace(/-/g, "+").replace(/_/g, "/");
      var chunks = [];
      var codes = [];
      var acc = 0, bits = 0;
      for (var i = 0; i < s.length; i++) {
        var ch = s.charAt(i);
        if (ch === "=") break;
        var v = kB64Lookup[ch];
        if (v === undefined) continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
          bits -= 8;
          codes.push((acc >> bits) & 0xff);
          if (codes.length >= 4096) {
            chunks.push(String.fromCharCode.apply(null, codes));
            codes.length = 0;
          }
        }
      }
      if (codes.length > 0) chunks.push(String.fromCharCode.apply(null, codes));
      return chunks.join("");
    };
  }
  if (typeof g.TextEncoder !== "function") {
    g.TextEncoder = function TextEncoder() { this.encoding = "utf-8"; };
    g.TextEncoder.prototype.encode = function(str) {
      var s = str == null ? "" : String(str);
      var bytes = [];
      for (var i = 0; i < s.length; i++) {
        var cp = s.charCodeAt(i);
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < s.length) {
          var lo = s.charCodeAt(i + 1);
          if (lo >= 0xdc00 && lo <= 0xdfff) {
            cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
            i++;
          }
        }
        if (cp < 0x80) {
          bytes.push(cp);
        } else if (cp < 0x800) {
          bytes.push(0xc0 | (cp >> 6), 0x80 | (cp & 0x3f));
        } else if (cp < 0x10000) {
          bytes.push(0xe0 | (cp >> 12), 0x80 | ((cp >> 6) & 0x3f), 0x80 | (cp & 0x3f));
        } else {
          bytes.push(0xf0 | (cp >> 18), 0x80 | ((cp >> 12) & 0x3f), 0x80 | ((cp >> 6) & 0x3f), 0x80 | (cp & 0x3f));
        }
      }
      return new Uint8Array(bytes);
    };
  }
  if (typeof g.TextDecoder !== "function") {
    g.TextDecoder = function TextDecoder(label, options) {
      this.encoding = label ? String(label).toLowerCase().trim() : "utf-8";
      this.fatal = !!(options && options.fatal);
      this.ignoreBOM = !!(options && options.ignoreBOM);
      this._pending = [];
      this._bomSeen = false;
    };
    g.TextDecoder.prototype.decode = function(input, options) {
      var streaming = !!(options && options.stream);
      var bytes;
      if (!input) {
        if (!streaming && this._pending.length > 0) {
          this._pending = [];
          return "\ufffd";
        }
        return "";
      }
      var u8;
      if (input instanceof ArrayBuffer) u8 = new Uint8Array(input);
      else if (ArrayBuffer.isView(input)) u8 = new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
      else u8 = new Uint8Array(input);

      if (this._pending.length > 0) {
        var combined = new Uint8Array(this._pending.length + u8.length);
        combined.set(this._pending, 0);
        combined.set(u8, this._pending.length);
        bytes = combined;
        this._pending = [];
      } else {
        bytes = u8;
      }

      var out = "";
      var len = bytes.length;
      for (var i = 0; i < len; ) {
        var b0 = bytes[i];
        var need = 1;
        if (b0 < 0x80) need = 1;
        else if (b0 >= 0xc2 && b0 <= 0xdf) need = 2;
        else if (b0 >= 0xe0 && b0 <= 0xef) need = 3;
        else if (b0 >= 0xf0 && b0 <= 0xf4) need = 4;
        else {
          out += "\ufffd";
          i += 1;
          continue;
        }

        if (i + need > len) {
          if (streaming) {
            var allCont = true;
            for (var k = i + 1; k < len; k++) {
              if ((bytes[k] & 0xc0) !== 0x80) { allCont = false; break; }
            }
            if (allCont) {
              for (var p = i; p < len; p++) this._pending.push(bytes[p]);
              break;
            }
          }
          out += "\ufffd";
          i += 1;
          continue;
        }

        if (need === 1) {
          out += String.fromCharCode(b0);
          i += 1;
        } else if (need === 2) {
          var b1 = bytes[i + 1];
          if ((b1 & 0xc0) !== 0x80) { out += "\ufffd"; i += 1; continue; }
          out += String.fromCharCode(((b0 & 0x1f) << 6) | (b1 & 0x3f));
          i += 2;
        } else if (need === 3) {
          var b1 = bytes[i + 1], b2 = bytes[i + 2];
          if ((b1 & 0xc0) !== 0x80 || (b2 & 0xc0) !== 0x80 ||
              (b0 === 0xe0 && b1 < 0xa0) || (b0 === 0xed && b1 >= 0xa0)) {
            out += "\ufffd"; i += 1; continue;
          }
          var cp3 = ((b0 & 0x0f) << 12) | ((b1 & 0x3f) << 6) | (b2 & 0x3f);
          if (!this._bomSeen && !this.ignoreBOM && cp3 === 0xfeff && out.length === 0) {
            // strip leading UTF-8 BOM
          } else {
            out += String.fromCharCode(cp3);
          }
          i += 3;
        } else {
          var b1 = bytes[i + 1], b2 = bytes[i + 2], b3 = bytes[i + 3];
          if ((b1 & 0xc0) !== 0x80 || (b2 & 0xc0) !== 0x80 || (b3 & 0xc0) !== 0x80 ||
              (b0 === 0xf0 && b1 < 0x90) || (b0 === 0xf4 && b1 > 0x8f)) {
            out += "\ufffd"; i += 1; continue;
          }
          var cp = (((b0 & 0x07) << 18) | ((b1 & 0x3f) << 12) | ((b2 & 0x3f) << 6) | (b3 & 0x3f)) - 0x10000;
          out += String.fromCharCode(0xd800 + (cp >> 10), 0xdc00 + (cp & 0x3ff));
          i += 4;
        }
        this._bomSeen = true;
      }
      if (!streaming) this._bomSeen = false;
      return out;
    };
  }

  // structuredClone polyfill with cycle handling
  if (typeof g.structuredClone !== "function") {
    g.structuredClone = function structuredClone(value) {
      var seen = new Map();
      function cloneRec(v) {
        if (v === null || typeof v !== "object") {
          if (typeof v === "function" || typeof v === "symbol") {
            var err = new Error("DataCloneError: value could not be cloned");
            err.name = "DataCloneError";
            throw err;
          }
          return v;
        }
        if (seen.has(v)) return seen.get(v);
        if (v instanceof Date) return new Date(v.getTime());
        if (v instanceof RegExp) return new RegExp(v.source, v.flags);
        if (v instanceof ArrayBuffer) return v.slice(0);
        if (ArrayBuffer.isView(v)) {
          if (v instanceof DataView) {
            return new DataView(v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength));
          }
          var Ctor = v.constructor;
          return new Ctor(v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength));
        }
        if (Array.isArray(v)) {
          var arr = [];
          seen.set(v, arr);
          for (var i = 0; i < v.length; i++) arr[i] = cloneRec(v[i]);
          return arr;
        }
        if (v instanceof Map) {
          var m = new Map();
          seen.set(v, m);
          v.forEach(function(val, key) { m.set(cloneRec(key), cloneRec(val)); });
          return m;
        }
        if (v instanceof Set) {
          var s = new Set();
          seen.set(v, s);
          v.forEach(function(val) { s.add(cloneRec(val)); });
          return s;
        }
        var out = {};
        seen.set(v, out);
        var keys = Object.keys(v);
        for (var j = 0; j < keys.length; j++) {
          var k = keys[j];
          out[k] = cloneRec(v[k]);
        }
        return out;
      }
      return cloneRec(value);
    };
  }

  // Event / CustomEvent / EventTarget / AbortSignal / AbortController
  if (typeof g.Event !== "function") {
    g.Event = function Event(type, init) {
      this.type = String(type);
      this.bubbles = !!(init && init.bubbles);
      this.cancelable = !!(init && init.cancelable);
      this.composed = !!(init && init.composed);
      this.defaultPrevented = false;
      this.timeStamp = g.performance ? g.performance.now() : Date.now();
      this.target = null;
      this.currentTarget = null;
      this._stopped = false;
      this._stoppedImmediate = false;
    };
    g.Event.prototype.preventDefault = function() {
      if (this.cancelable) this.defaultPrevented = true;
    };
    g.Event.prototype.stopPropagation = function() { this._stopped = true; };
    g.Event.prototype.stopImmediatePropagation = function() {
      this._stopped = true;
      this._stoppedImmediate = true;
    };
  }
  if (typeof g.CustomEvent !== "function") {
    g.CustomEvent = function CustomEvent(type, init) {
      g.Event.call(this, type, init);
      this.detail = (init && init.detail !== undefined) ? init.detail : null;
    };
    g.CustomEvent.prototype = Object.create(g.Event.prototype);
    g.CustomEvent.prototype.constructor = g.CustomEvent;
  }
  if (typeof g.EventTarget !== "function") {
    g.EventTarget = function EventTarget() {
      this._listeners = Object.create(null);
    };
    g.EventTarget.prototype.addEventListener = function(type, listener, options) {
      if (typeof listener !== "function") return;
      var t = String(type);
      var once = !!(options && (options === true ? false : options.once));
      var arr = this._listeners[t];
      if (!arr) arr = this._listeners[t] = [];
      for (var i = 0; i < arr.length; i++) {
        if (arr[i].fn === listener) return;
      }
      arr.push({ fn: listener, once: once });
    };
    g.EventTarget.prototype.removeEventListener = function(type, listener) {
      var arr = this._listeners[String(type)];
      if (!arr) return;
      for (var i = 0; i < arr.length; i++) {
        if (arr[i].fn === listener) {
          arr.splice(i, 1);
          return;
        }
      }
    };
    g.EventTarget.prototype.dispatchEvent = function(evt) {
      if (!evt || typeof evt.type !== "string") {
        throw new TypeError("Failed to execute 'dispatchEvent': parameter 1 is not an Event");
      }
      if (!evt.target) evt.target = this;
      evt.currentTarget = this;
      var arr = this._listeners[evt.type];
      if (!arr || arr.length === 0) return !evt.defaultPrevented;
      var snap = arr.slice();
      for (var i = 0; i < snap.length; i++) {
        if (evt._stoppedImmediate) break;
        var entry = snap[i];
        if (entry.once) this.removeEventListener(evt.type, entry.fn);
        try { entry.fn.call(this, evt); } catch (err) {
          g.setTimeout(function() { throw err; }, 0);
        }
      }
      evt.currentTarget = null;
      return !evt.defaultPrevented;
    };
  }
  function makeAbortError(reason) {
    if (reason !== undefined) return reason;
    var err = new Error("The operation was aborted.");
    err.name = "AbortError";
    return err;
  }
  if (typeof g.AbortSignal !== "function") {
    g.AbortSignal = function AbortSignal() {
      g.EventTarget.call(this);
      this.aborted = false;
      this.reason = undefined;
      this.onabort = null;
    };
    g.AbortSignal.prototype = Object.create(g.EventTarget.prototype);
    g.AbortSignal.prototype.constructor = g.AbortSignal;
    g.AbortSignal.prototype.throwIfAborted = function() {
      if (this.aborted) throw this.reason;
    };
    g.AbortSignal.prototype._triggerAbort = function(reason) {
      if (this.aborted) return;
      this.aborted = true;
      this.reason = makeAbortError(reason);
      var evt = new g.Event("abort");
      if (typeof this.onabort === "function") {
        try { this.onabort.call(this, evt); } catch (_) {}
      }
      this.dispatchEvent(evt);
    };
    g.AbortSignal.abort = function(reason) {
      var sig = new g.AbortSignal();
      sig.aborted = true;
      sig.reason = makeAbortError(reason);
      return sig;
    };
    g.AbortSignal.timeout = function(ms) {
      var sig = new g.AbortSignal();
      var delay = Math.max(0, Number(ms) || 0);
      g.setTimeout(function() {
        var err = new Error("signal timed out");
        err.name = "TimeoutError";
        sig._triggerAbort(err);
      }, delay);
      return sig;
    };
    g.AbortSignal.any = function(signals) {
      var sig = new g.AbortSignal();
      var list = Array.isArray(signals) ? signals : [];
      for (var i = 0; i < list.length; i++) {
        var s = list[i];
        if (s && s.aborted) {
          sig.aborted = true;
          sig.reason = s.reason;
          return sig;
        }
      }
      for (var j = 0; j < list.length; j++) {
        (function(src) {
          if (!src || typeof src.addEventListener !== "function") return;
          src.addEventListener("abort", function() {
            sig._triggerAbort(src.reason);
          }, { once: true });
        })(list[j]);
      }
      return sig;
    };
  }
  if (typeof g.AbortController !== "function") {
    g.AbortController = function AbortController() {
      this.signal = new g.AbortSignal();
    };
    g.AbortController.prototype.abort = function(reason) {
      this.signal._triggerAbort(reason);
    };
  }

  // URLSearchParams & URL
  function encodeFormComponent(str) {
    return encodeURIComponent(String(str))
      .replace(/!/g, "%21").replace(/'/g, "%27")
      .replace(/\(/g, "%28").replace(/\)/g, "%29")
      .replace(/\*/g, "%2A").replace(/%20/g, "+");
  }
  function decodeFormComponent(str) {
    try { return decodeURIComponent(String(str).replace(/\+/g, " ")); }
    catch (_) { return String(str).replace(/\+/g, " "); }
  }
  if (typeof g.URLSearchParams !== "function") {
    g.URLSearchParams = function URLSearchParams(init) {
      this._pairs = [];
      this._onChange = null;
      if (init instanceof g.URLSearchParams) {
        for (var i = 0; i < init._pairs.length; i++) {
          this._pairs.push([init._pairs[i][0], init._pairs[i][1]]);
        }
      } else if (Array.isArray(init)) {
        for (var j = 0; j < init.length; j++) {
          var item = init[j];
          if (item && item.length >= 2) this._pairs.push([String(item[0]), String(item[1])]);
        }
      } else if (init && typeof init === "object") {
        var ks = Object.keys(init);
        for (var k = 0; k < ks.length; k++) {
          this._pairs.push([String(ks[k]), String(init[ks[k]])]);
        }
      } else if (typeof init === "string") {
        this._parseFromString(init);
      }
    };
    g.URLSearchParams.prototype._parseFromString = function(raw) {
      this._pairs = [];
      var s = raw ? String(raw) : "";
      if (s.charAt(0) === "?") s = s.slice(1);
      if (!s) return;
      var parts = s.split("&");
      for (var i = 0; i < parts.length; i++) {
        var part = parts[i];
        if (!part) continue;
        var eq = part.indexOf("=");
        if (eq < 0) this._pairs.push([decodeFormComponent(part), ""]);
        else this._pairs.push([decodeFormComponent(part.slice(0, eq)), decodeFormComponent(part.slice(eq + 1))]);
      }
    };
    g.URLSearchParams.prototype._notify = function() {
      if (typeof this._onChange === "function") this._onChange();
    };
    Object.defineProperty(g.URLSearchParams.prototype, "size", {
      get: function() { return this._pairs.length; }
    });
    g.URLSearchParams.prototype.append = function(name, value) {
      this._pairs.push([String(name), String(value)]);
      this._notify();
    };
    g.URLSearchParams.prototype["delete"] = function(name) {
      var n = String(name);
      this._pairs = this._pairs.filter(function(p) { return p[0] !== n; });
      this._notify();
    };
    g.URLSearchParams.prototype.get = function(name) {
      var n = String(name);
      for (var i = 0; i < this._pairs.length; i++) {
        if (this._pairs[i][0] === n) return this._pairs[i][1];
      }
      return null;
    };
    g.URLSearchParams.prototype.getAll = function(name) {
      var n = String(name);
      var out = [];
      for (var i = 0; i < this._pairs.length; i++) {
        if (this._pairs[i][0] === n) out.push(this._pairs[i][1]);
      }
      return out;
    };
    g.URLSearchParams.prototype.has = function(name) {
      var n = String(name);
      for (var i = 0; i < this._pairs.length; i++) {
        if (this._pairs[i][0] === n) return true;
      }
      return false;
    };
    g.URLSearchParams.prototype.set = function(name, value) {
      var n = String(name), v = String(value);
      var next = [];
      var replaced = false;
      for (var i = 0; i < this._pairs.length; i++) {
        if (this._pairs[i][0] === n) {
          if (!replaced) { next.push([n, v]); replaced = true; }
        } else {
          next.push(this._pairs[i]);
        }
      }
      if (!replaced) next.push([n, v]);
      this._pairs = next;
      this._notify();
    };
    g.URLSearchParams.prototype.sort = function() {
      this._pairs.sort(function(a, b) { return a[0] < b[0] ? -1 : (a[0] > b[0] ? 1 : 0); });
      this._notify();
    };
    g.URLSearchParams.prototype.toString = function() {
      return this._pairs.map(function(p) {
        return encodeFormComponent(p[0]) + "=" + encodeFormComponent(p[1]);
      }).join("&");
    };
    g.URLSearchParams.prototype.keys = function() {
      return this._pairs.map(function(p) { return p[0]; })[Symbol.iterator]();
    };
    g.URLSearchParams.prototype.values = function() {
      return this._pairs.map(function(p) { return p[1]; })[Symbol.iterator]();
    };
    g.URLSearchParams.prototype.entries = function() {
      return this._pairs.map(function(p) { return [p[0], p[1]]; })[Symbol.iterator]();
    };
    g.URLSearchParams.prototype.forEach = function(cb, thisArg) {
      for (var i = 0; i < this._pairs.length; i++) {
        cb.call(thisArg, this._pairs[i][1], this._pairs[i][0], this);
      }
    };
    g.URLSearchParams.prototype[Symbol.iterator] = g.URLSearchParams.prototype.entries;
  }
  if (typeof g.URL !== "function") {
    function normalizeUrlPath(p) {
      var segs = String(p || "/").split("/");
      var stack = [];
      for (var i = 0; i < segs.length; i++) {
        var seg = segs[i];
        if (seg === "." || (seg === "" && i > 0 && i < segs.length - 1)) continue;
        if (seg === "..") {
          if (stack.length > 0) stack.pop();
        } else if (seg !== "") {
          stack.push(seg);
        }
      }
      var trailingSlash = (p.length > 1 && p.charAt(p.length - 1) === "/") || p === "/";
      var joined = "/" + stack.join("/");
      if (trailingSlash && joined.length > 1 && joined.charAt(joined.length - 1) !== "/") joined += "/";
      return joined;
    }
    function parseAbsoluteUrl(raw) {
      var m = /^([a-zA-Z][a-zA-Z0-9+.-]*):\/\/([^/?#]*)([^?#]*)(\?[^#]*)?(#.*)?$/.exec(raw);
      if (!m) return null;
      var protocol = m[1].toLowerCase() + ":";
      var authHost = m[2] || "";
      var username = "", password = "", hostPart = authHost;
      var atIdx = authHost.lastIndexOf("@");
      if (atIdx >= 0) {
        var creds = authHost.slice(0, atIdx);
        hostPart = authHost.slice(atIdx + 1);
        var cIdx = creds.indexOf(":");
        if (cIdx >= 0) { username = creds.slice(0, cIdx); password = creds.slice(cIdx + 1); }
        else username = creds;
      }
      var hostname = hostPart, port = "";
      if (hostPart.charAt(0) === "[") {
        var rb = hostPart.indexOf("]");
        if (rb >= 0) {
          hostname = hostPart.slice(0, rb + 1);
          if (hostPart.charAt(rb + 1) === ":") port = hostPart.slice(rb + 2);
        }
      } else {
        var colon = hostPart.indexOf(":");
        if (colon >= 0) {
          hostname = hostPart.slice(0, colon);
          port = hostPart.slice(colon + 1);
        }
      }
      if ((protocol === "http:" && port === "80") || (protocol === "https:" && port === "443")) port = "";
      var host = port ? (hostname + ":" + port) : hostname;
      var pathname = normalizeUrlPath(m[3] || "/");
      var search = m[4] || "";
      if (search === "?") search = "";
      var hash = m[5] || "";
      if (hash === "#") hash = "";
      return {
        protocol: protocol, username: username, password: password,
        hostname: hostname, port: port, host: host,
        pathname: pathname, search: search, hash: hash
      };
    }
    g.URL = function URL(url, base) {
      var raw = String(url);
      var parsed = parseAbsoluteUrl(raw);
      if (!parsed && base !== undefined) {
        var b = base instanceof g.URL ? base : new g.URL(String(base));
        if (raw.indexOf("//") === 0) {
          parsed = parseAbsoluteUrl(b.protocol + raw);
        } else if (raw.charAt(0) === "#") {
          parsed = parseAbsoluteUrl(b.origin + b.pathname + b.search + raw);
        } else if (raw.charAt(0) === "?") {
          parsed = parseAbsoluteUrl(b.origin + b.pathname + raw);
        } else if (raw.charAt(0) === "/") {
          parsed = parseAbsoluteUrl(b.origin + raw);
        } else {
          var baseDir = b.pathname.slice(0, b.pathname.lastIndexOf("/") + 1);
          parsed = parseAbsoluteUrl(b.origin + baseDir + raw);
        }
      }
      if (!parsed) throw new TypeError("Invalid URL: " + raw);
      this._data = parsed;
      var self = this;
      this._searchParams = new g.URLSearchParams(parsed.search);
      this._searchParams._onChange = function() {
        var q = self._searchParams.toString();
        self._data.search = q ? ("?" + q) : "";
      };
    };
    ["protocol", "username", "password", "hostname", "port", "pathname", "hash"].forEach(function(prop) {
      Object.defineProperty(g.URL.prototype, prop, {
        get: function() { return this._data[prop]; },
        set: function(v) {
          var s = String(v);
          if (prop === "pathname") s = normalizeUrlPath(s);
          else if (prop === "hash") s = (s && s !== "#") ? (s.charAt(0) === "#" ? s : "#" + s) : "";
          else if (prop === "protocol") s = s.toLowerCase().replace(/:?$/, ":");
          this._data[prop] = s;
          if (prop === "hostname" || prop === "port") {
            this._data.host = this._data.port ? (this._data.hostname + ":" + this._data.port) : this._data.hostname;
          }
        }
      });
    });
    Object.defineProperty(g.URL.prototype, "host", {
      get: function() { return this._data.host; },
      set: function(v) {
        var s = String(v);
        var colon = s.indexOf(":");
        if (colon >= 0) { this._data.hostname = s.slice(0, colon); this._data.port = s.slice(colon + 1); }
        else { this._data.hostname = s; this._data.port = ""; }
        this._data.host = this._data.port ? (this._data.hostname + ":" + this._data.port) : this._data.hostname;
      }
    });
    Object.defineProperty(g.URL.prototype, "origin", {
      get: function() { return this._data.protocol + "//" + this._data.host; }
    });
    Object.defineProperty(g.URL.prototype, "search", {
      get: function() { return this._data.search; },
      set: function(v) {
        var s = String(v || "");
        if (s && s.charAt(0) !== "?") s = "?" + s;
        if (s === "?") s = "";
        this._data.search = s;
        this._searchParams._parseFromString(s);
      }
    });
    Object.defineProperty(g.URL.prototype, "searchParams", {
      get: function() { return this._searchParams; }
    });
    Object.defineProperty(g.URL.prototype, "href", {
      get: function() {
        var auth = "";
        if (this._data.username || this._data.password) {
          auth = this._data.username + (this._data.password ? ":" + this._data.password : "") + "@";
        }
        return this._data.protocol + "//" + auth + this._data.host +
               this._data.pathname + this._data.search + this._data.hash;
      },
      set: function(v) {
        var next = new g.URL(String(v));
        this._data = next._data;
        this._searchParams._parseFromString(this._data.search);
      }
    });
    g.URL.prototype.toString = function() { return this.href; };
    g.URL.prototype.toJSON = function() { return this.href; };
  }

  // Headers polyfill
  if (typeof g.Headers !== "function") {
    g.Headers = function Headers(init) {
      this._map = Object.create(null);
      if (init instanceof g.Headers) {
        var ks = Object.keys(init._map);
        for (var i = 0; i < ks.length; i++) this._map[ks[i]] = init._map[ks[i]];
      } else if (Array.isArray(init)) {
        for (var j = 0; j < init.length; j++) {
          var pair = init[j];
          if (pair && pair.length >= 2) this.append(pair[0], pair[1]);
        }
      } else if (init && typeof init === "object") {
        var objKeys = Object.keys(init);
        for (var k = 0; k < objKeys.length; k++) {
          this.set(objKeys[k], init[objKeys[k]]);
        }
      }
    };
    g.Headers.prototype.append = function(name, value) {
      var k = String(name).toLowerCase();
      var v = String(value);
      this._map[k] = (k in this._map) ? (this._map[k] + ", " + v) : v;
    };
    g.Headers.prototype.set = function(name, value) {
      this._map[String(name).toLowerCase()] = String(value);
    };
    g.Headers.prototype.get = function(name) {
      var k = String(name).toLowerCase();
      return (k in this._map) ? this._map[k] : null;
    };
    g.Headers.prototype.has = function(name) {
      return String(name).toLowerCase() in this._map;
    };
    g.Headers.prototype["delete"] = function(name) {
      delete this._map[String(name).toLowerCase()];
    };
    g.Headers.prototype.keys = function() { return Object.keys(this._map)[Symbol.iterator](); };
    g.Headers.prototype.values = function() {
      var map = this._map;
      return Object.keys(map).map(function(k) { return map[k]; })[Symbol.iterator]();
    };
    g.Headers.prototype.entries = function() {
      var map = this._map;
      return Object.keys(map).map(function(k) { return [k, map[k]]; })[Symbol.iterator]();
    };
    g.Headers.prototype.forEach = function(cb, thisArg) {
      var ks = Object.keys(this._map);
      for (var i = 0; i < ks.length; i++) cb.call(thisArg, this._map[ks[i]], ks[i], this);
    };
    g.Headers.prototype[Symbol.iterator] = g.Headers.prototype.entries;
  }

  // Web Crypto polyfill (getRandomValues / randomUUID / subtle.digest)
  if (!g.crypto) {
    function getCryptoMod() { return __of_require_jsapi("crypto") || null; }
    g.crypto = {
      getRandomValues: function(typedArray) {
        if (!typedArray || !ArrayBuffer.isView(typedArray) ||
            typedArray instanceof DataView ||
            typedArray instanceof Float32Array || typedArray instanceof Float64Array) {
          throw new TypeError("crypto.getRandomValues expects an integer TypedArray");
        }
        if (typedArray.byteLength > 65536) {
          var qErr = new Error("QuotaExceededError: byteLength exceeds 65536");
          qErr.name = "QuotaExceededError";
          throw qErr;
        }
        var dst = new Uint8Array(typedArray.buffer, typedArray.byteOffset, typedArray.byteLength);
        var cm = getCryptoMod();
        if (cm && typeof cm.randomBytes === "function") {
          var ab = cm.randomBytes(dst.length);
          var src = new Uint8Array(ab);
          dst.set(src.subarray(0, dst.length));
        } else {
          for (var i = 0; i < dst.length; i++) dst[i] = Math.floor(Math.random() * 256) & 0xff;
        }
        return typedArray;
      },
      randomUUID: function() {
        var cm = getCryptoMod();
        if (cm && typeof cm.randomUUID === "function") return String(cm.randomUUID());
        var b = new Uint8Array(16);
        g.crypto.getRandomValues(b);
        b[6] = (b[6] & 0x0f) | 0x40;
        b[8] = (b[8] & 0x3f) | 0x80;
        var hex = "";
        for (var i = 0; i < 16; i++) {
          hex += (b[i] < 16 ? "0" : "") + b[i].toString(16);
          if (i === 3 || i === 5 || i === 7 || i === 9) hex += "-";
        }
        return hex;
      },
      subtle: {
        digest: function(algorithm, data) {
          try {
            var algName = typeof algorithm === "string" ? algorithm : (algorithm && algorithm.name);
            var norm = String(algName || "").toUpperCase().replace(/[^A-Z0-9]/g, "");
            var cm = getCryptoMod();
            if (!cm) return Promise.reject(new Error("crypto native module unavailable"));
            var bytes = data instanceof ArrayBuffer ? data :
              (ArrayBuffer.isView(data) ? data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength) : String(data));
            if (norm === "SHA256" && typeof cm.sha256 === "function") {
              return Promise.resolve(cm.sha256(bytes, "buffer"));
            }
            if (norm === "SHA1" && typeof cm.sha1 === "function") {
              return Promise.resolve(cm.sha1(bytes, "buffer"));
            }
            return Promise.reject(new Error("Unsupported digest algorithm: " + String(algName)));
          } catch (e) {
            return Promise.reject(e);
          }
        }
      }
    };
  }

  // navigator.clipboard Web Standard bridge
  if (g.navigator && !g.navigator.clipboard) {
    g.navigator.clipboard = {
      readText: function() {
        return Promise.resolve().then(function() {
          var m = __of_require_jsapi("openfalcon");
          return (m && typeof m.getClipboardText === "function") ? String(m.getClipboardText()) : "";
        });
      },
      writeText: function(text) {
        return Promise.resolve().then(function() {
          var m = __of_require_jsapi("openfalcon");
          if (m && typeof m.setClipboardText === "function") {
            m.setClipboardText(String(text == null ? "" : text));
          }
        });
      }
    };
  }

  // Console wired to native stderr logger (can be wrapped by PStore's hookConsole)
  function fmtArgs(args) {
    var out = [];
    for (var i = 0; i < args.length; i++) {
      var a = args[i];
      if (typeof a === "string") out.push(a);
      else if (a && (typeof a === "object" || typeof a === "function") && (a.stack || a.message)) {
        out.push((a.message || String(a)) + (a.stack ? "\n" + a.stack : ""));
      } else {
        try {
          var js = JSON.stringify(a);
          out.push(js !== undefined ? js : String(a));
        } catch (_) { out.push(String(a)); }
      }
    }
    return out.join(" ");
  }
  g.console = {
    log:   function() { if (!g.__of_js_log_verbose) return; __of_log("I", fmtArgs(arguments)); },
    info:  function() { if (!g.__of_js_log_verbose) return; __of_log("I", fmtArgs(arguments)); },
    debug: function() { if (!g.__of_js_log_verbose) return; __of_log("D", fmtArgs(arguments)); },
    warn:  function() { __of_log("W", fmtArgs(arguments)); },
    error: function() { __of_log("E", fmtArgs(arguments)); }
  };

  // Window-level event listeners (e.g. PStore unhandledrejection / error hooks)
  var winListeners = {};
  g.addEventListener = function(type, fn) {
    if (!winListeners[type]) winListeners[type] = [];
    winListeners[type].push(fn);
  };
  g.removeEventListener = function(type, fn) {
    var arr = winListeners[type];
    if (!arr) return;
    var idx = arr.indexOf(fn);
    if (idx >= 0) arr.splice(idx, 1);
  };
  g.dispatchEvent = function(evt) {
    var arr = evt && winListeners[evt.type];
    if (!arr) return true;
    for (var i = 0; i < arr.length; i++) {
      try { arr[i](evt); } catch (_) {}
    }
    return true;
  };
  var initScrW = g.__of_screenWidth || 800;
  var initScrH = g.__of_screenHeight || 254;
  g.innerWidth = initScrW;
  g.innerHeight = initScrH;
  g.screen = { width: initScrW, height: initScrH, availWidth: initScrW, availHeight: initScrH };
  g.devicePixelRatio = 1;
  g.HTMLElement = function() {};
  g.HTMLUnknownElement = function() {};
  g.SVGElement = function() {};
  g.getComputedStyle = function(el) { return (el && el._inlineStyle) || {}; };

  // Timers backed by C++ JQuick::Looper (shared state across Pre/Post Vue bootstrap IIFEs)
  var rtState = g.__of_rt_state;
  if (!rtState) {
    rtState = { pageStack: [], timerMap: {}, serviceCallDepth: 0 };
    Object.defineProperty(g, "__of_rt_state", { value: rtState, configurable: true });
  }
  var nextTimerId = 1;
  var timerMap = rtState.timerMap;
  var pageStack = rtState.pageStack;
  g.__of_fire_timer = function(id) {
    var entry = timerMap[id];
    if (!entry) return;
    if (!entry.repeat) delete timerMap[id];
    if (entry.inService) rtState.serviceCallDepth++;
    try {
      entry.fn.apply(null, entry.args);
    } catch (e) {
      g.console.error("Timer exception:", e);
    } finally {
      if (entry.inService && rtState.serviceCallDepth > 0) rtState.serviceCallDepth--;
    }
  };
  g.setTimeout = function(fn, ms) {
    if (typeof fn !== "function") return 0;
    var id = nextTimerId++;
    var args = Array.prototype.slice.call(arguments, 2);
    var inSvc = rtState.serviceCallDepth > 0;
    var ownerPage = (!inSvc && pageStack.length > 0) ? pageStack[pageStack.length - 1] : null;
    timerMap[id] = { fn: fn, args: args, repeat: false, inService: inSvc, page: ownerPage };
    __of_schedule_timer(id, Math.max(0, Number(ms) || 0), false, ownerPage !== null);
    return id;
  };
  g.clearTimeout = function(id) {
    if (timerMap[id]) {
      delete timerMap[id];
      __of_cancel_timer(Number(id) || 0);
    }
  };
  g.setInterval = function(fn, ms) {
    if (typeof fn !== "function") return 0;
    var id = nextTimerId++;
    var args = Array.prototype.slice.call(arguments, 2);
    var interval = Math.max(4, Number(ms) || 16);
    var inSvc = rtState.serviceCallDepth > 0;
    var ownerPage = (!inSvc && pageStack.length > 0) ? pageStack[pageStack.length - 1] : null;
    timerMap[id] = { fn: fn, args: args, repeat: true, inService: inSvc, page: ownerPage };
    __of_schedule_timer(id, interval, true, ownerPage !== null);
    return id;
  };
  g.clearInterval = g.clearTimeout;
  var activeCanvases = [];
  function flushAllCanvases() {
    for (var i = 0; i < activeCanvases.length; i++) {
      var c = activeCanvases[i];
      if (c && typeof c._flush === "function") c._flush();
    }
  }
  g.requestAnimationFrame = function(fn) {
    return g.setTimeout(function() {
      try {
        fn(Date.now());
      } finally {
        flushAllCanvases();
      }
    }, 16);
  };
  g.cancelAnimationFrame = g.clearTimeout;

  if (typeof g.Image !== "function") {
    g.Image = function OfImage() {
      var self = this;
      this._src = "";
      this.width = 0;
      this.height = 0;
      this.complete = false;
      this.onload = null;
      this.onerror = null;
      Object.defineProperty(this, "src", {
        get: function() { return self._src; },
        set: function(v) {
          self._src = String(v == null ? "" : v);
          self.complete = false;
          self.width = 0;
          self.height = 0;
          if (self._src && typeof __of_image_probe === "function") {
            var info = __of_image_probe(self._src);
            if (info && info.ok) {
              self.width = info.width || 0;
              self.height = info.height || 0;
              self.complete = true;
              if (typeof self.onload === "function") {
                Promise.resolve().then(function() {
                  if (typeof self.onload === "function") self.onload({ target: self });
                });
              }
              return;
            }
          }
          if (typeof self.onerror === "function") {
            Promise.resolve().then(function() {
              if (typeof self.onerror === "function") self.onerror({ target: self });
            });
          }
        }
      });
    };
  }

  // Active Vue VM stack so created elements capture component style maps automatically
  g.__of_vm_stack = [];
  g.__of_global_styles = {};
  g.__of_global_style_ver = 1;
  var nextStyleMapId = 1;
  var frozenStyleMapIds = typeof WeakMap === "function" ? new WeakMap() : null;
  function getStyleMapId(sm) {
    if (sm._ofSid) return sm._ofSid;
    if (Object.isExtensible(sm)) {
      var id = nextStyleMapId++;
      Object.defineProperty(sm, "_ofSid", { value: id, enumerable: false });
      return id;
    }
    if (frozenStyleMapIds) {
      var fid = frozenStyleMapIds.get(sm);
      if (!fid) {
        fid = nextStyleMapId++;
        frozenStyleMapIds.set(sm, fid);
      }
      return fid;
    }
    return 0;
  }
  var nodeRegistry = {};
  g.__of_node_registry = nodeRegistry;

  function registerAttachedSubtree(node) {
    if (!node) return;
    if (!node._attached) {
      node._attached = true;
      nodeRegistry[node._nid] = node;
    }
    var ch = node.childNodes;
    for (var i = 0; i < ch.length; i++) {
      if (ch[i] && !ch[i]._attached) registerAttachedSubtree(ch[i]);
    }
  }
  function unregisterDetachedSubtree(node) {
    if (!node || !node._attached) return;
    node._attached = false;
    delete nodeRegistry[node._nid];
    var ch = node.childNodes;
    for (var i = 0; i < ch.length; i++) {
      if (ch[i] && ch[i]._attached) unregisterDetachedSubtree(ch[i]);
    }
  }
  g.__of_register_root = registerAttachedSubtree;
  g.__of_teardown_dom_tree = function(root) {
    if (!root) return;
    var rootNid = root._nid || 0;
    var stack = [root];
    while (stack.length > 0) {
      var cur = stack.pop();
      if (!cur) continue;
      cur._attached = false;
      if (cur._nid) delete nodeRegistry[cur._nid];
      var ch = cur.childNodes;
      if (ch && ch.length) {
        for (var i = 0; i < ch.length; i++) stack.push(ch[i]);
        cur.childNodes = [];
      }
      cur.parentNode = null;
      cur._listeners = {};
      cur._styleMaps = null;
      cur._styleProxy = null;
      if (cur._ctx2d) {
        var cidx = activeCanvases.indexOf(cur._ctx2d);
        if (cidx >= 0) activeCanvases.splice(cidx, 1);
      }
      cur._ctx2d = null;
      cur._rawAttrs = null;
    }
    if (rootNid > 0 && typeof __of_destroy_subtree === "function") {
      __of_destroy_subtree(rootNid);
    }
  };

  function createCanvas2D(el) {
    var state = {
      fillStyle: "#ffffff",
      strokeStyle: "#ffffff",
      lineWidth: 1,
      font: "18px sans-serif",
      textAlign: "left",
      globalAlpha: 1,
      imageSmoothingEnabled: true
    };
    var queue = [];
    var flushScheduled = false;
    var lastStateSig = "";
    function flush() {
      flushScheduled = false;
      if (!queue.length) return;
      var ops = queue;
      queue = [];
      if (typeof __of_canvas_batch === "function") {
        __of_canvas_batch(el._nid, ops);
      } else {
        for (var i = 0; i < ops.length; i++) {
          __of_canvas_cmd.apply(null, [el._nid].concat(ops[i]));
        }
      }
    }
    function scheduleFlush() {
      if (flushScheduled) return;
      flushScheduled = true;
      Promise.resolve().then(flush);
    }
    function pushOp(args) {
      queue.push(args);
      if (queue.length >= 256) flush();
      else scheduleFlush();
    }
    function sync() {
      var sig = state.fillStyle + "|" + state.strokeStyle + "|" + (Number(state.lineWidth) || 1) + "|" +
                state.font + "|" + state.textAlign + "|" + (Number(state.globalAlpha) || 1);
      if (sig === lastStateSig) return;
      lastStateSig = sig;
      pushOp(["state", state.fillStyle, state.strokeStyle,
              Number(state.lineWidth) || 1, state.font, state.textAlign, Number(state.globalAlpha) || 1]);
    }
    var ctx2d = {
      canvas: el,
      _flush: flush,
      get fillStyle() { return state.fillStyle; },
      set fillStyle(v) { state.fillStyle = String(v); },
      get strokeStyle() { return state.strokeStyle; },
      set strokeStyle(v) { state.strokeStyle = String(v); },
      get lineWidth() { return state.lineWidth; },
      set lineWidth(v) { state.lineWidth = Number(v) || 1; },
      get font() { return state.font; },
      set font(v) { state.font = String(v); },
      get textAlign() { return state.textAlign; },
      set textAlign(v) { state.textAlign = String(v); },
      get globalAlpha() { return state.globalAlpha; },
      set globalAlpha(v) { state.globalAlpha = Number(v); },
      get imageSmoothingEnabled() { return state.imageSmoothingEnabled; },
      set imageSmoothingEnabled(v) {
        var b = !!v;
        if (b !== state.imageSmoothingEnabled) {
          state.imageSmoothingEnabled = b;
          pushOp(["imageSmoothing", b]);
        }
      },
      save: function() { pushOp(["save"]); },
      restore: function() { pushOp(["restore"]); lastStateSig = ""; },
      scale: function(x, y) { pushOp(["scale", Number(x)||1, Number(y)||1]); },
      translate: function(x, y) { pushOp(["translate", Number(x)||0, Number(y)||0]); },
      rotate: function(rad) { pushOp(["rotate", Number(rad)||0]); },
      transform: function(a, b, c, d, e, f) { pushOp(["transform", +a||0, +b||0, +c||0, +d||0, +e||0, +f||0]); },
      setTransform: function(a, b, c, d, e, f) { pushOp(["setTransform", +a||0, +b||0, +c||0, +d||0, +e||0, +f||0]); },
      resetTransform: function() { pushOp(["resetTransform"]); },
      clearRect: function(x, y, w, h) { pushOp(["clearRect", +x||0, +y||0, +w||0, +h||0]); },
      fillRect: function(x, y, w, h) { sync(); pushOp(["fillRect", +x||0, +y||0, +w||0, +h||0]); },
      strokeRect: function(x, y, w, h) { sync(); pushOp(["strokeRect", +x||0, +y||0, +w||0, +h||0]); },
      beginPath: function() { pushOp(["beginPath"]); },
      closePath: function() { pushOp(["closePath"]); },
      moveTo: function(x, y) { pushOp(["moveTo", +x||0, +y||0]); },
      lineTo: function(x, y) { pushOp(["lineTo", +x||0, +y||0]); },
      arc: function(x, y, r, s, e, ccw) { pushOp(["arc", +x||0, +y||0, +r||0, +s||0, +e||0, !!ccw]); },
      fill: function() { sync(); pushOp(["fill"]); },
      stroke: function() { sync(); pushOp(["stroke"]); },
      fillText: function(t, x, y) { sync(); pushOp(["fillText", String(t), +x||0, +y||0]); },
      measureText: function(t) {
        sync();
        flush();
        return { width: Number(__of_canvas_cmd(el._nid, "measureText", String(t || ""))) || 0 };
      },
      drawImage: function(img) {
        var srcArg = null;
        if (typeof img === "string") srcArg = img;
        else if (img && typeof img === "object") {
          if (typeof img._nid === "number" && img._nid > 0) srcArg = img._nid;
          else if (typeof img._src === "string" && img._src) srcArg = img._src;
          else if (typeof img.src === "string" && img.src) srcArg = img.src;
          else if (img._attrs && typeof img._attrs.src === "string") srcArg = img._attrs.src;
        }
        if (srcArg == null || srcArg === "") return;
        sync();
        if (arguments.length >= 9) {
          pushOp(["drawImage", srcArg, +arguments[1]||0, +arguments[2]||0, +arguments[3]||0, +arguments[4]||0,
                  +arguments[5]||0, +arguments[6]||0, +arguments[7]||0, +arguments[8]||0]);
        } else if (arguments.length >= 5) {
          pushOp(["drawImage", srcArg, +arguments[1]||0, +arguments[2]||0, +arguments[3]||0, +arguments[4]||0]);
        } else {
          pushOp(["drawImage", srcArg, +arguments[1]||0, +arguments[2]||0]);
        }
      },
      createImageData: function(wOrObj, h) {
        var cw = 1, ch = 1;
        if (wOrObj && typeof wOrObj === "object") {
          cw = Math.max(1, Math.floor(Number(wOrObj.width) || 1));
          ch = Math.max(1, Math.floor(Number(wOrObj.height) || 1));
        } else {
          cw = Math.max(1, Math.floor(Number(wOrObj) || 1));
          ch = Math.max(1, Math.floor(Number(h) || 1));
        }
        return { width: cw, height: ch, data: new Uint8ClampedArray(cw * ch * 4) };
      },
      getImageData: function(sx, sy, sw, sh) {
        flush();
        var cw = Math.max(1, Math.floor(Number(sw) || 1));
        var ch = Math.max(1, Math.floor(Number(sh) || 1));
        var raw = (typeof __of_canvas_get_image_data === "function")
          ? __of_canvas_get_image_data(el._nid, +sx || 0, +sy || 0, cw, ch)
          : null;
        var data = raw ? new Uint8ClampedArray(raw) : new Uint8ClampedArray(cw * ch * 4);
        return { width: cw, height: ch, data: data };
      },
      putImageData: function(imgData, dx, dy) {
        flush();
        if (!imgData || !imgData.data || typeof __of_canvas_put_image_data !== "function") return;
        var d = imgData.data;
        var buf = (d.buffer instanceof ArrayBuffer) ? d.buffer : d;
        var off = Number(d.byteOffset) || 0;
        var iw = Math.max(1, Math.floor(Number(imgData.width) || 1));
        var ih = Math.max(1, Math.floor(Number(imgData.height) || 1));
        __of_canvas_put_image_data(el._nid, buf, off, iw, ih, +dx || 0, +dy || 0);
      },
      putRgbaBuffer: function(dataOrBuf, width, height, dx, dy) {
        flush();
        if (!dataOrBuf || typeof __of_canvas_put_image_data !== "function") return;
        var buf = (dataOrBuf instanceof ArrayBuffer) ? dataOrBuf
          : ((dataOrBuf.buffer instanceof ArrayBuffer) ? dataOrBuf.buffer : null);
        if (!buf) return;
        var off = Number(dataOrBuf.byteOffset) || 0;
        var iw = Math.max(1, Math.floor(Number(width) || 1));
        var ih = Math.max(1, Math.floor(Number(height) || 1));
        __of_canvas_put_image_data(el._nid, buf, off, iw, ih, +dx || 0, +dy || 0);
      },
      flush: flush
    };
    activeCanvases.push(ctx2d);
    return ctx2d;
  }
  g.createCanvasContext = function(el) {
    return (el && typeof el.getContext === "function") ? el.getContext("2d") : null;
  };

  function recomputeElementStyle(el) {
    var rawCls = el._rawClass || "";
    var cacheKey = "";
    if (!el._hasInlineStyle) {
      cacheKey = g.__of_global_style_ver + "|" + el._styleMapSig + "|" + rawCls;
      if (__of_apply_cached_style(el._nid, cacheKey)) {
        return;
      }
    }
    var merged = {};
    var classes = el._classList || [];
    var maps = el._styleMaps || [];
    for (var c = 0; c < classes.length; c++) {
      var cname = classes[c];
      if (!cname) continue;
      if (g.__of_global_styles && g.__of_global_styles[cname]) {
        Object.assign(merged, g.__of_global_styles[cname]);
      }
      for (var m = maps.length - 1; m >= 0; m--) {
        var sm = maps[m];
        if (sm && sm[cname]) Object.assign(merged, sm[cname]);
      }
    }
    var animName = merged.animationName || (el._hasInlineStyle && el._inlineStyle.animationName);
    if (animName && animName !== "none") {
      var iter = (el._hasInlineStyle && el._inlineStyle.animationIterationCount !== undefined)
        ? el._inlineStyle.animationIterationCount
        : merged.animationIterationCount;
      var fill = (el._hasInlineStyle && el._inlineStyle.animationFillMode !== undefined)
        ? el._inlineStyle.animationFillMode
        : merged.animationFillMode;
      if (iter !== "infinite" && iter !== Infinity && String(fill || "forwards") !== "backwards") {
        var kfReg = g.$falcon && g.$falcon.__KEYFRAMES;
        var frames = kfReg && kfReg[animName];
        if (!frames) {
          for (var km = maps.length - 1; km >= 0; km--) {
            var ksm = maps[km];
            if (ksm && ksm["@KEYFRAMES"] && ksm["@KEYFRAMES"][animName]) {
              frames = ksm["@KEYFRAMES"][animName];
              break;
            }
          }
        }
        var endFrame = null;
        if (Array.isArray(frames) && frames.length > 0) {
          for (var fi = 0; fi < frames.length; fi++) {
            if (frames[fi] && (frames[fi].p === 1 || frames[fi].offset === 1 || frames[fi].percent === 100)) {
              endFrame = frames[fi];
            }
          }
          if (!endFrame) endFrame = frames[frames.length - 1];
        } else if (frames && typeof frames === "object") {
          endFrame = frames["100%"] || frames["100"] || frames.to || frames["1"] || null;
        }
        if (endFrame && typeof endFrame === "object") {
          var kfSrc = (endFrame.styles && typeof endFrame.styles === "object") ? endFrame.styles : endFrame;
          var kfKeys = Object.keys(kfSrc);
          for (var ki = 0; ki < kfKeys.length; ki++) {
            var kk = kfKeys[ki];
            if (kk !== "p" && kk !== "offset" && kk !== "percent") {
              merged[kk] = kfSrc[kk];
            }
          }
        }
      }
    }
    if (el._hasInlineStyle) {
      Object.assign(merged, el._inlineStyle);
    }
    __of_apply_style_Batch(el._nid, merged, cacheKey);
  }

  function normStyleKey(k) {
    return String(k).indexOf("-") >= 0
      ? String(k).replace(/-([a-z])/g, function(_, ch) { return ch.toUpperCase(); })
      : String(k);
  }

  function createStyleProxy(selfEl) {
    return new Proxy(selfEl._inlineStyle, {
      has: function(_target, prop) {
        return typeof prop === "string";
      },
      set: function(target, prop, value) {
        if (typeof prop === "string") {
          var nk = normStyleKey(prop);
          if (value === "" || value === null || value === undefined) {
            if (!(nk in target)) return true;
            delete target[nk];
            selfEl._hasInlineStyle = Object.keys(target).length > 0;
          } else {
            var sv = String(value);
            if (target[nk] === sv) return true;
            target[nk] = sv;
            selfEl._hasInlineStyle = true;
          }
          recomputeElementStyle(selfEl);
        }
        return true;
      },
      get: function(target, prop) {
        if (prop === "setProperty") {
          return function(k, v) {
            var nk = normStyleKey(k);
            if (v === "" || v === null || v === undefined) {
              if (!(nk in target)) return;
              delete target[nk];
              selfEl._hasInlineStyle = Object.keys(target).length > 0;
            } else {
              var sv = String(v);
              if (target[nk] === sv) return;
              target[nk] = sv;
              selfEl._hasInlineStyle = true;
            }
            recomputeElementStyle(selfEl);
          };
        }
        if (prop === "removeProperty") {
          return function(k) {
            var nk = normStyleKey(k);
            if (!(nk in target)) return;
            delete target[nk];
            selfEl._hasInlineStyle = Object.keys(target).length > 0;
            recomputeElementStyle(selfEl);
          };
        }
        if (typeof prop === "string") {
          var nk = normStyleKey(prop);
          return target[nk] || "";
        }
        return "";
      }
    });
  }

  function DomNodeJS(nid, tag, nodeType, textVal) {
    this._nid = nid;
    this.nodeType = nodeType;
    this.tagName = tag.toUpperCase();
    this.localName = tag;
    this.parentNode = null;
    this.childNodes = [];
    this._attrs = {};
    this._rawAttrs = {};
    this._inlineStyle = {};
    this._hasInlineStyle = false;
    this._styleProxy = null;
    this._rawClass = "";
    this._classList = [];
    this._listeners = {};
    this._text = textVal || "";
    this._styleMaps = [];
    this._styleMapSig = "";

    // Capture style maps from current rendering VM chain (elements only)
    if (nodeType === 1) {
      var stk = g.__of_vm_stack;
      if (stk.length > 0) {
        var cur = stk[stk.length - 1];
        var sigParts = [];
        while (cur) {
          var thm = (g.$falcon && ((g.$falcon.env && g.$falcon.env.custom && g.$falcon.env.custom.theme) || g.$falcon.theme)) || g.__of_theme;
          var copts = cur.$options;
          var sm = copts && ((thm && copts.themes && copts.themes[thm]) || copts.style);
          if (sm) {
            this._styleMaps.push(sm);
            sigParts.push(getStyleMapId(sm));
          }
          if (copts && copts.style && copts.style !== sm) {
            this._styleMaps.push(copts.style);
            sigParts.push(getStyleMapId(copts.style));
          }
          cur = cur.$parent;
        }
        if (sigParts.length > 0) {
          this._styleMapSig = sigParts.join(",");
        }
      }
    }

    this._attached = false;
    this._gcRef = (typeof __of_bind_node_gc === "function") ? __of_bind_node_gc(nid) : null;
  }

  Object.defineProperties(DomNodeJS.prototype, {
    style: {
      get: function() {
        if (!this._styleProxy) {
          this._styleProxy = createStyleProxy(this);
        }
        return this._styleProxy;
      }
    },
    nextSibling: {
      get: function() {
        if (!this.parentNode) return null;
        var s = this.parentNode.childNodes;
        var idx = s.indexOf(this);
        return (idx >= 0 && idx + 1 < s.length) ? s[idx + 1] : null;
      }
    },
    previousSibling: {
      get: function() {
        if (!this.parentNode) return null;
        var s = this.parentNode.childNodes;
        var idx = s.indexOf(this);
        return idx > 0 ? s[idx - 1] : null;
      }
    },
    firstChild: {
      get: function() { return this.childNodes.length ? this.childNodes[0] : null; }
    },
    children: {
      get: function() { return this.childNodes.filter(function(n) { return n.nodeType === 1; }); }
    },
    textContent: {
      get: function() { return this._text; },
      set: function(v) {
        var sv = v == null ? "" : String(v);
        if (sv === this._text) return;
        this._text = sv;
        __of_set_text(this._nid, sv);
      }
    },
    nodeValue: {
      get: function() { return this._text; },
      set: function(v) {
        var sv = v == null ? "" : String(v);
        if (sv === this._text) return;
        this._text = sv;
        __of_set_text(this._nid, sv);
      }
    },
    data: {
      get: function() { return this._text; },
      set: function(v) {
        var sv = v == null ? "" : String(v);
        if (sv === this._text) return;
        this._text = sv;
        __of_set_text(this._nid, sv);
      }
    },
    value: {
      get: function() { return this._attrs.value || ""; },
      set: function(v) {
        var sv = v == null ? "" : String(v);
        if (this._attrs.value === sv) return;
        this._attrs.value = sv;
        __of_set_attr(this._nid, "value", sv);
      }
    },
    className: {
      get: function() { return this._classList.join(" "); },
      set: function(v) { this.setAttribute("class", v); }
    }
  });

  DomNodeJS.prototype.insertBefore = function(newChild, refChild) {
    if (!newChild) return null;
    if (newChild.parentNode) {
      newChild.parentNode.removeChild(newChild);
    }
    var idx = refChild ? this.childNodes.indexOf(refChild) : -1;
    if (idx >= 0) {
      this.childNodes.splice(idx, 0, newChild);
    } else {
      this.childNodes.push(newChild);
      refChild = null;
    }
    newChild.parentNode = this;
    if (this._attached) registerAttachedSubtree(newChild);
    __of_insert_before(this._nid, newChild._nid, refChild ? refChild._nid : 0);
    return newChild;
  };

  DomNodeJS.prototype.appendChild = function(child) {
    return this.insertBefore(child, null);
  };

  DomNodeJS.prototype.removeChild = function(child) {
    if (!child) return null;
    var idx = this.childNodes.indexOf(child);
    if (idx >= 0) {
      this.childNodes.splice(idx, 1);
      child.parentNode = null;
      if (child._attached) unregisterDetachedSubtree(child);
      __of_remove_child(this._nid, child._nid);
    }
    return child;
  };

  DomNodeJS.prototype.setAttribute = function(key, val) {
    if (key === "class") {
      var csv = val == null ? "" : String(val);
      if (csv === this._rawClass) return;
      this._rawClass = csv;
      this._classList = csv ? csv.split(/[\s,]+/).filter(Boolean) : [];
      recomputeElementStyle(this);
      return;
    }
    var sv;
    if (key === "pseudoRef" || key === "pseudo-ref") {
      if (!this._rawAttrs) this._rawAttrs = {};
      this._rawAttrs[key] = val;
      if (val && typeof val === "object") {
        try { sv = JSON.stringify(val); } catch (_) { sv = String(val); }
      } else {
        sv = val == null ? "" : String(val);
      }
    } else {
      sv = val == null ? "" : String(val);
    }
    if (Object.prototype.hasOwnProperty.call(this._attrs, key) && this._attrs[key] === sv &&
        !(this.localName === "slider" && key === "index")) return;
    this._attrs[key] = sv;
    __of_set_attr(this._nid, key, sv);
  };

  DomNodeJS.prototype.removeAttribute = function(key) {
    if (key === "class") {
      if (!this._rawClass) return;
      this._rawClass = "";
      this._classList = [];
      recomputeElementStyle(this);
      return;
    }
    if (this._rawAttrs && Object.prototype.hasOwnProperty.call(this._rawAttrs, key)) {
      delete this._rawAttrs[key];
    }
    if (!Object.prototype.hasOwnProperty.call(this._attrs, key)) return;
    delete this._attrs[key];
    __of_set_attr(this._nid, key, "");
  };

  DomNodeJS.prototype.getAttribute = function(key) {
    return Object.prototype.hasOwnProperty.call(this._attrs, key) ? this._attrs[key] : null;
  };

  DomNodeJS.prototype.hasAttribute = function(key) {
    return Object.prototype.hasOwnProperty.call(this._attrs, key);
  };

  DomNodeJS.prototype.addEventListener = function(type, fn) {
    if (!type || typeof fn !== "function") return;
    if (!this._listeners[type]) this._listeners[type] = [];
    this._listeners[type].push(fn);
    __of_set_event_flag(this._nid, type, true);
  };

  DomNodeJS.prototype.removeEventListener = function(type, fn) {
    var arr = this._listeners[type];
    if (!arr) return;
    var idx = arr.indexOf(fn);
    if (idx >= 0) arr.splice(idx, 1);
    if (arr.length === 0) __of_set_event_flag(this._nid, type, false);
  };

  DomNodeJS.prototype.focus = function() {
    if (this.localName === "textarea" || this.localName === "input") {
      // Allow component @click / NativeTextEditor to run first on current tick
      var selfEl = this;
      g.setTimeout(function() {
        if (!__of_is_ime_active() &&
            (typeof __of_is_node_mounted !== "function" || __of_is_node_mounted(selfEl._nid)) &&
            selfEl._listeners && (selfEl._listeners.input || selfEl._listeners.change)) {
          __of_open_element_ime(selfEl._nid, selfEl._attrs.value || "", selfEl._attrs.placeholder || "",
                                Number(selfEl._attrs.maxlength) || -1);
        }
      }, 30);
    }
  };
  DomNodeJS.prototype.blur = function() {};
  DomNodeJS.prototype.getCursorPosition = function() {
    var val = String((this._attrs && this._attrs.value) || "");
    if (typeof this._cursorPos !== "number") return val.length;
    return Math.max(0, Math.min(val.length, this._cursorPos));
  };
  DomNodeJS.prototype.setCursorPosition = function(pos) {
    var val = String((this._attrs && this._attrs.value) || "");
    var n = Number(pos);
    this._cursorPos = isNaN(n) ? val.length : Math.max(0, Math.min(val.length, Math.floor(n)));
    return this._cursorPos;
  };
  function updateInputValueAndNotify(node, nextVal, nextCursor) {
    if (!node._attrs) node._attrs = {};
    node._attrs.value = nextVal;
    node._cursorPos = Math.max(0, Math.min(nextVal.length, nextCursor));
    __of_set_attr(node._nid, "value", nextVal);
    if (node._listeners && node._listeners.input) {
      __of_dispatch_dom_event(node._nid, "input", 0, 0, false, { value: nextVal, detail: { value: nextVal } });
    }
  }
  DomNodeJS.prototype.appendText = function(txt) {
    var s = String(txt == null ? "" : txt);
    var cur = String((this._attrs && this._attrs.value) || "");
    var pos = this.getCursorPosition();
    var next = cur.slice(0, pos) + s + cur.slice(pos);
    updateInputValueAndNotify(this, next, pos + s.length);
  };
  DomNodeJS.prototype.popBack = function() {
    var cur = String((this._attrs && this._attrs.value) || "");
    var pos = this.getCursorPosition();
    if (pos <= 0) return;
    var next = cur.slice(0, pos - 1) + cur.slice(pos);
    updateInputValueAndNotify(this, next, pos - 1);
  };
  DomNodeJS.prototype.commitText = function(txt) {
    var s = String(txt == null ? "" : txt);
    updateInputValueAndNotify(this, s, s.length);
  };
  DomNodeJS.prototype.commitComplete = function() {
    var val = String((this._attrs && this._attrs.value) || "");
    if (this._listeners && this._listeners.change) {
      __of_dispatch_dom_event(this._nid, "change", 0, 0, false, { value: val, detail: { value: val } });
    }
  };
  DomNodeJS.prototype.resetLoadmore = function() {
    __of_set_attr(this._nid, "__resetLoadmore", "1");
  };
  DomNodeJS.prototype.reload = function() {
    if (typeof __of_reload_image === "function") {
      __of_reload_image(this._nid);
    }
  };
  DomNodeJS.prototype.start = function() {
    __of_set_attr(this._nid, "__anim_cmd", "start");
  };
  DomNodeJS.prototype.play = function(pos) {
    if (this.localName === "video" && typeof __of_video_cmd === "function") {
      __of_video_cmd(this._nid, "play", Number(pos) || 0);
      return;
    }
    __of_set_attr(this._nid, "__anim_cmd", "play");
  };
  DomNodeJS.prototype.stop = function(arg) {
    if (this.localName === "video" && typeof __of_video_cmd === "function") {
      __of_video_cmd(this._nid, "stop", Number(arg) || 0);
      return;
    }
    __of_set_attr(this._nid, "__anim_cmd", "stop");
  };
  DomNodeJS.prototype.pause = function() {
    if (this.localName === "video" && typeof __of_video_cmd === "function") {
      __of_video_cmd(this._nid, "pause", 0);
      return;
    }
    __of_set_attr(this._nid, "__anim_cmd", "pause");
  };
  DomNodeJS.prototype.resume = function() {
    if (this.localName === "video" && typeof __of_video_cmd === "function") {
      __of_video_cmd(this._nid, "resume", 0);
      return;
    }
    __of_set_attr(this._nid, "__anim_cmd", "resume");
  };
  DomNodeJS.prototype.seekto = function(pos) {
    if (this.localName === "video" && typeof __of_video_cmd === "function") {
      __of_video_cmd(this._nid, "seekto", Number(pos) || 0);
    }
  };
  DomNodeJS.prototype.seek = function(pos) {
    this.seekto(pos);
  };
  DomNodeJS.prototype.setRate = function(rate) {
    var nr = Number(rate);
    if (!isFinite(nr) || nr <= 0) nr = 1;
    nr = Math.max(0.5, Math.min(2.0, nr));
    this._videoRate = nr;
    if (this.localName === "video" && typeof __of_video_cmd === "function") {
      __of_video_cmd(this._nid, "setRate", nr);
    }
  };
  DomNodeJS.prototype.getRate = function() {
    return (typeof this._videoRate === "number" && this._videoRate > 0) ? this._videoRate : 1;
  };
  Object.defineProperty(DomNodeJS.prototype, "playbackRate", {
    configurable: true,
    get: function() { return this.getRate(); },
    set: function(v) { this.setRate(v); }
  });
  Object.defineProperty(DomNodeJS.prototype, "currentTime", {
    configurable: true,
    get: function() { return Number(this._videoPosSec || 0); },
    set: function(v) {
      var s = Math.max(0, Number(v) || 0);
      this._videoPosSec = s;
      if (this.localName === "video") this.seekto(s);
    }
  });
  Object.defineProperty(DomNodeJS.prototype, "duration", {
    configurable: true,
    get: function() { return Number(this._videoDurationSec || 0); }
  });
  Object.defineProperty(DomNodeJS.prototype, "paused", {
    configurable: true,
    get: function() { return this._videoPaused !== false; }
  });
  Object.defineProperty(DomNodeJS.prototype, "ended", {
    configurable: true,
    get: function() { return !!this._videoEnded; }
  });
  Object.defineProperty(DomNodeJS.prototype, "volume", {
    configurable: true,
    get: function() { return typeof this._videoVolume === "number" ? this._videoVolume : 1; },
    set: function(v) {
      var nv = Math.max(0, Math.min(1, Number(v)));
      if (!isFinite(nv)) nv = 1;
      this._videoVolume = nv;
      if (this.localName === "video" && typeof __of_video_cmd === "function") {
        __of_video_cmd(this._nid, "setVolume", nv);
      }
    }
  });
  Object.defineProperty(DomNodeJS.prototype, "muted", {
    configurable: true,
    get: function() { return !!this._videoMuted; },
    set: function(v) {
      this._videoMuted = !!v;
      if (this.localName === "video" && typeof __of_video_cmd === "function") {
        __of_video_cmd(this._nid, "setMuted", this._videoMuted ? 1 : 0);
      }
    }
  });
  Object.defineProperty(DomNodeJS.prototype, "loop", {
    configurable: true,
    get: function() { return !!(this._videoLoop || (this._attrs && this._attrs.loop && this._attrs.loop !== "false")); },
    set: function(v) {
      this._videoLoop = !!v;
      if (this.localName === "video" && typeof __of_video_cmd === "function") {
        __of_video_cmd(this._nid, "setLoop", this._videoLoop ? 1 : 0);
      }
    }
  });
  Object.defineProperty(DomNodeJS.prototype, "width", {
    configurable: true,
    get: function() {
      var v = this._attrs && this._attrs.width;
      if (v != null && v !== "") return Number(v) || 0;
      return this.localName === "canvas" ? 300 : 0;
    },
    set: function(v) {
      var n = Math.max(1, Math.floor(Number(v) || 0));
      this.setAttribute("width", String(n));
    }
  });
  Object.defineProperty(DomNodeJS.prototype, "height", {
    configurable: true,
    get: function() {
      var v = this._attrs && this._attrs.height;
      if (v != null && v !== "") return Number(v) || 0;
      return this.localName === "canvas" ? 150 : 0;
    },
    set: function(v) {
      var n = Math.max(1, Math.floor(Number(v) || 0));
      this.setAttribute("height", String(n));
    }
  });
  DomNodeJS.prototype.slideTo = function(idx) {
    var n = Math.max(0, Math.floor(Number(idx) || 0));
    this.setAttribute("index", String(n));
  };
  DomNodeJS.prototype.scrollTo = function(arg) {
    if (this.localName === "slider" && (typeof arg === "number" || typeof arg === "string")) {
      this.slideTo(arg);
      return;
    }
    var off = 0;
    if (typeof arg === "number") off = arg;
    else if (arg && typeof arg === "object") off = Number(arg.offset || arg.y || arg.x || 0) || 0;
    __of_scroll_to_node(this._nid, off);
  };

  DomNodeJS.prototype.getBoundingClientRect = function() {
    return __of_get_rect(this._nid);
  };

  DomNodeJS.prototype.getContext = function(kind) {
    if (kind === "2d") {
      if (!this._ctx2d) this._ctx2d = createCanvas2D(this);
      return this._ctx2d;
    }
    return null;
  };

  g.__of_dispatch_dom_event = function(nid, type, x, y, bubble, extra) {
    var target = nodeRegistry[nid];
    if (!target) return;
    var stopped = false;
    var pid = (extra && typeof extra.pointerId === "number") ? extra.pointerId : 0;
    var touchPt = { clientX: x, clientY: y, pageX: x, pageY: y, screenX: x, screenY: y, identifier: pid };
    var activeTouches = (extra && Array.isArray(extra.touches))
      ? extra.touches
      : ((type === "touchend" || type === "touchcancel") ? [] : [touchPt]);
    var evt = Object.assign({
      type: type,
      target: target,
      currentTarget: target,
      clientX: x,
      clientY: y,
      pageX: x,
      pageY: y,
      touches: activeTouches,
      targetTouches: activeTouches,
      changedTouches: [touchPt],
      stopPropagation: function() { stopped = true; },
      preventDefault: function() {}
    }, extra || {});

    if (type === "input" || type === "change") {
      if (extra && typeof extra.value === "string") {
        target._attrs.value = extra.value;
      }
      if (extra && typeof extra.index === "number") {
        target._attrs.index = String(extra.index);
      }
      evt.detail = Object.assign({ value: target._attrs.value || "" }, evt.detail || {});
    }

    if (target.localName === "video" && extra) {
      if (type === "info" && typeof extra.duration === "number") {
        target._videoDurationSec = Math.max(0, extra.duration);
      } else if (type === "position" && typeof extra.position === "number") {
        target._videoPosSec = Math.max(0, extra.position);
      } else if (type === "state" && typeof extra.state === "number") {
        target._videoPaused = (extra.state !== 4);
        if (extra.state === 4) target._videoEnded = false;
      } else if (type === "complete" || type === "ended") {
        target._videoPaused = true;
        target._videoEnded = true;
      }
    }

    var cur = target;
    while (cur) {
      evt.currentTarget = cur;
      var list = cur._listeners && cur._listeners[type];
      if (list && list.length) {
        var copy = list.slice();
        for (var i = 0; i < copy.length; i++) {
          try { copy[i].call(cur, evt); } catch (e) { g.console.error("Event handler error:", e); }
        }
      }
      if (!bubble || stopped) break;
      cur = cur.parentNode;
    }

    // Auto-open pure-black keyboard on <input>/<textarea> tap if app didn't already open IME
    if (type === "click" && (target.localName === "input" || target.localName === "textarea")) {
      target.focus();
    }
  };

  var docBody = null;
  g.document = {
    nodeType: 9,
    createElement: function(tag) {
      var t = String(tag || "div").toLowerCase();
      var nid = __of_create_node(t);
      return new DomNodeJS(nid, t, 1, "");
    },
    createElementNS: function(_ns, tag) {
      return g.document.createElement(tag);
    },
    createTextNode: function(text) {
      var s = text == null ? "" : String(text);
      var nid = __of_create_text(s);
      return new DomNodeJS(nid, "#text", 3, s);
    },
    createComment: function(text) {
      var s = text == null ? "" : String(text);
      var nid = __of_create_comment(s);
      return new DomNodeJS(nid, "#comment", 8, s);
    },
    createEvent: function(type) {
      return {
        type: String(type || "Event"),
        timeStamp: Date.now(),
        initEvent: function(t, b, c) { this.type = t; this.bubbles = !!b; this.cancelable = !!c; }
      };
    },
    activeElement: null,
    getElementById: function(id) {
      if (id == null) return null;
      var target = String(id);
      var roots = [];
      if (pageStack.length > 0 && pageStack[pageStack.length - 1]._rootContainer) {
        roots.push(pageStack[pageStack.length - 1]._rootContainer);
      }
      if (docBody) roots.push(docBody);
      for (var r = 0; r < roots.length; r++) {
        var stk = [roots[r]];
        while (stk.length > 0) {
          var cur = stk.pop();
          if (!cur) continue;
          if (cur._attrs && cur._attrs.id != null && String(cur._attrs.id) === target) return cur;
          var ch = cur.childNodes;
          if (ch && ch.length) {
            for (var i = ch.length - 1; i >= 0; i--) stk.push(ch[i]);
          }
        }
      }
      var regKeys = Object.keys(nodeRegistry);
      for (var k = 0; k < regKeys.length; k++) {
        var rn = nodeRegistry[regKeys[k]];
        if (rn && rn._attrs && rn._attrs.id != null && String(rn._attrs.id) === target) return rn;
      }
      return null;
    },
    querySelector: function() { return docBody; },
    addEventListener: g.addEventListener,
    removeEventListener: g.removeEventListener
  };
  docBody = g.document.createElement("div");
  registerAttachedSubtree(docBody);
  g.document.body = docBody;
  g.document.documentElement = docBody;

  // Compatibility boundary audit prototypes & auto-mock factory
  var kIgnoredAuditProps = {
    then:1, toJSON:1, valueOf:1, toString:1, toLocaleString:1, constructor:1,
    hasOwnProperty:1, isPrototypeOf:1, propertyIsEnumerable:1, __proto__:1,
    default:1, __esModule:1, splice:1, nodeType:1, tagName:1, localName:1,
    _isVue:1, __ob__:1, __v_skip:1, _isVNode:1, _isDestroyed:1, _beingDestroyed:1,
    render:1, staticRenderFns:1, _compiled:1, $el:1, _nid:1, length:1, name:1,
    prototype:1, arguments:1, caller:1, Symbol:1
  };
  var auditProtoCache = Object.create(null);
  var mockMemberCache = Object.create(null);

  function captureJsStack() {
    try {
      return (new Error()).stack || "";
    } catch (_) {
      return "";
    }
  }

  function formatAuditArgs(args) {
    var parts = [];
    var lim = Math.min(args.length, 4);
    for (var i = 0; i < lim; i++) {
      var a = args[i];
      if (typeof a === "function") parts.push("[Function]");
      else if (a === undefined) parts.push("undefined");
      else {
        try {
          var s = JSON.stringify(a);
          parts.push(s && s.length > 80 ? s.slice(0, 80) + "..." : String(s));
        } catch (_) {
          parts.push(String(a));
        }
      }
    }
    if (args.length > lim) parts.push("...");
    return parts.join(", ");
  }

  function makeMockCallable(fullKey, category) {
    if (mockMemberCache[fullKey]) return mockMemberCache[fullKey];
    var stub = function() {
      if (typeof __of_report_compat_issue === "function") {
        __of_report_compat_issue(category + "_call", fullKey,
                                 "args=(" + formatAuditArgs(arguments) + ")",
                                 captureJsStack());
      }
      var mockRes = { ret: 0, code: 0, success: true, result: true, data: {} };
      for (var i = 0; i < arguments.length; i++) {
        var arg = arguments[i];
        if (typeof arg === "function") {
          try { g.setTimeout(function(cb) { try { cb(mockRes); } catch (_) {} }, 0, arg); } catch (_) {}
        } else if (arg && typeof arg === "object") {
          if (typeof arg.success === "function") {
            try { g.setTimeout(function(o) { try { o.success(mockRes); if (typeof o.complete === "function") o.complete(mockRes); } catch (_) {} }, 0, arg); } catch (_) {}
          }
        }
      }
      return Promise.resolve(mockRes);
    };
    stub.on = function(_cb) {
      if (typeof __of_report_compat_issue === "function") {
        __of_report_compat_issue("missing_jsapi_signal", fullKey + ".on", "", captureJsStack());
      }
      return 1;
    };
    stub.off = function() {};
    mockMemberCache[fullKey] = stub;
    return stub;
  }

  function getOrCreateAuditProto(scopeLabel, isDomProto) {
    var key = (isDomProto ? "dom:" : "api:") + scopeLabel;
    if (auditProtoCache[key]) return auditProtoCache[key];
    var baseTarget = {};
    var p = new Proxy(baseTarget, {
      get: function(target, prop, receiver) {
        if (prop in Object.prototype) {
          return Reflect.get(target, prop, receiver);
        }
        var mode = (typeof __of_compat_audit_mode === "function") ? __of_compat_audit_mode() : 0;
        if (!mode || typeof prop !== "string" || !prop || kIgnoredAuditProps[prop]) {
          return undefined;
        }
        if (prop.charCodeAt(0) === 95) {
          // Ignore internal '_' / '__' expandos probed by Vue 2 patch/transition/reactivity
          if (isDomProto || prop.charCodeAt(1) === 95) return undefined;
        }
        var cat = isDomProto ? "missing_dom_member" : "missing_jsapi_member";
        var itemName;
        if (isDomProto && receiver && typeof receiver.localName === "string") {
          itemName = "<" + receiver.localName + ">." + prop;
        } else {
          itemName = scopeLabel + "." + prop;
        }
        if (typeof __of_report_compat_issue === "function") {
          __of_report_compat_issue(cat, itemName, "", captureJsStack());
        }
        if (mode === 2) {
          return makeMockCallable(itemName, cat);
        }
        return undefined;
      }
    });
    auditProtoCache[key] = p;
    return p;
  }

  g.__of_attach_audit_proto = function(obj, scopeLabel) {
    if (!obj || (typeof obj !== "object" && typeof obj !== "function")) return obj;
    try {
      var curProto = Object.getPrototypeOf(obj);
      if (curProto === Object.prototype) {
        Object.setPrototypeOf(obj, getOrCreateAuditProto(String(scopeLabel || "object"), false));
      }
    } catch (_) {}
    return obj;
  };

  var mockModuleCache = Object.create(null);
  g.__of_make_audit_mock_module = function(modName) {
    var mn = String(modName || "unknown");
    if (mockModuleCache[mn]) return mockModuleCache[mn];
    var modTarget = function() {
      return g.__of_make_audit_mock_module(mn + "()");
    };
    var proxy = new Proxy(modTarget, {
      get: function(_t, prop) {
        if (prop === "default") return proxy;
        if (prop === "__esModule") return true;
        if (typeof prop !== "string" || !prop || kIgnoredAuditProps[prop]) return undefined;
        var fullKey = "mock_mod:" + mn + "." + prop;
        if (typeof __of_report_compat_issue === "function") {
          __of_report_compat_issue("missing_jsapi_member", fullKey, "on mocked module", captureJsStack());
        }
        return makeMockCallable(fullKey, "missing_jsapi_member");
      },
      construct: function(_t, args) {
        if (typeof __of_report_compat_issue === "function") {
          __of_report_compat_issue("missing_jsapi_ctor", "new " + mn,
                                   "args=(" + formatAuditArgs(args || []) + ")",
                                   captureJsStack());
        }
        return g.__of_make_audit_mock_module(mn + "#instance");
      }
    });
    mockModuleCache[mn] = proxy;
    return proxy;
  };

  Object.setPrototypeOf(DomNodeJS.prototype, getOrCreateAuditProto("DomNode", true));
  g.__of_attach_audit_proto(g.document, "document");
})(globalThis);
)JS";

// Phase 2: Evaluated AFTER third_party/vue2/vue.runtime.common.prod.js
static const char *const kPostVueBootstrapJs = R"JS(
(function(g) {
  var Vue = g.Vue || (g.module && g.module.exports);
  if (!Vue) throw new Error("Vue 2 runtime failed to initialize");
  g.Vue = Vue;

  var rtState = g.__of_rt_state;
  if (!rtState) {
    rtState = { pageStack: [], timerMap: {}, serviceCallDepth: 0 };
    Object.defineProperty(g, "__of_rt_state", { value: rtState, configurable: true });
  }
  var timerMap = rtState.timerMap;
  var pageStack = rtState.pageStack;

  Vue.config.silent = true;
  Vue.config.productionTip = false;
  Vue.config.devtools = false;
  Vue.config.errorHandler = function(err, vm, info) {
    var compName = (vm && vm.$options && (vm.$options.name || vm.$options._componentTag)) || "VueVM";
    var msg = (err && (err.message || String(err))) || "VueError";
    var stk = (err && err.stack) || "";
    g.console.error("[Vue error in " + compName + " (" + (info || "hook") + ")]:", err);
    if (typeof __of_compat_audit_mode === "function" && __of_compat_audit_mode() > 0 &&
        typeof __of_report_compat_issue === "function") {
      __of_report_compat_issue("vue_error", compName + ":" + (info || "hook"), msg, stk);
    }
  };
  g.addEventListener("unhandledrejection", function(evt) {
    if (typeof __of_compat_audit_mode === "function" && __of_compat_audit_mode() > 0 &&
        typeof __of_report_compat_issue === "function") {
      var reason = evt && (evt.reason !== undefined ? evt.reason : evt);
      var msg = (reason && (reason.message || String(reason))) || "UnhandledRejection";
      var stk = (reason && reason.stack) || "";
      __of_report_compat_issue("unhandled_rejection", msg, "", stk);
    }
  });
  var kReserved = {
    div:1, text:1, image:1, img:1, scroller:1, list:1, cell:1, header:1,
    textarea:1, input:1, richtext:1, canvas:1, span:1, p:1, a:1, button:1,
    switch:1, slider:1, seekbar:1, modal:1, qrcode:1, hole:1, "image-frame":1, lottie:1,
    indicator:1, loading:1, refresh:1, waterfall:1
  };
  Vue.config.isReservedTag = function(tag) {
    return !!kReserved[String(tag || "")];
  };
  Vue.config.parsePlatformTagName = function(tag) { return tag; };
  Vue.config.mustUseProp = function(tag, _type, name) {
    return name === "value" && (tag === "input" || tag === "textarea");
  };

  // Normalize Falcon's staticClass Array (e.g. ["cover-boot"]) into space-separated string!
  var origCreateElement = Vue.prototype.$createElement;
  function wrapVNodeData(data) {
    if (data && Array.isArray(data.staticClass)) {
      data.staticClass = data.staticClass.join(" ");
    }
    return data;
  }

  var origRender = Vue.prototype._render;
  Vue.prototype._render = function() {
    var vm = this;
    if (!vm._ofWrappedC && typeof vm._c === "function") {
      var origC = vm._c;
      vm._c = function(a, b, c, d) {
        if (b && typeof b === "object" && !Array.isArray(b)) wrapVNodeData(b);
        return origC.call(vm, a, b, c, d);
      };
      var origDollarC = vm.$createElement;
      vm.$createElement = function(a, b, c, d) {
        if (b && typeof b === "object" && !Array.isArray(b)) wrapVNodeData(b);
        return origDollarC.call(vm, a, b, c, d);
      };
      vm._ofWrappedC = true;
    }
    var vnode = origRender.call(vm);
    if (vnode && vnode.componentOptions && vm.$vnode && !vm.$options.props && vm.$attrs) {
      var cOpts = vnode.componentOptions;
      var cProps = cOpts.Ctor && cOpts.Ctor.options && cOpts.Ctor.options.props;
      if (cProps) {
        var pd = cOpts.propsData || (cOpts.propsData = {});
        var attrKeys = Object.keys(vm.$attrs);
        for (var ai = 0; ai < attrKeys.length; ai++) {
          var ak = attrKeys[ai];
          if (Object.prototype.hasOwnProperty.call(cProps, ak) &&
              !Object.prototype.hasOwnProperty.call(pd, ak)) {
            pd[ak] = vm.$attrs[ak];
          }
        }
      }
    }
    return vnode;
  };

  var origUpdate = Vue.prototype._update;
  Vue.prototype._update = function(vnode, hydrating) {
    g.__of_vm_stack.push(this);
    try {
      return origUpdate.call(this, vnode, hydrating);
    } finally {
      g.__of_vm_stack.pop();
    }
  };

  // Persistent storage API compatible with both Web Storage and Falcon async storage
  function serializeStorageVal(val) {
    if (val == null) return "";
    return typeof val === "string" ? val : JSON.stringify(val);
  }
  var storageApi = {
    getItem: function(key, cb) {
      if (key && typeof key === "object") {
        var v = __of_storage_get(String(key.key || ""));
        if (typeof key.success === "function") key.success(v != null ? v : (key.default || ""));
        if (typeof key.complete === "function") key.complete();
        return v;
      }
      var resVal = __of_storage_get(String(key == null ? "" : key));
      if (typeof cb === "function") {
        Promise.resolve().then(function() {
          cb({ result: resVal != null ? "success" : "failed", data: resVal != null ? resVal : "undefined" });
        });
      }
      return resVal;
    },
    setItem: function(key, val, cb) {
      if (key && typeof key === "object") {
        var kv = key.value !== undefined ? key.value : key.data;
        __of_storage_set(String(key.key || ""), serializeStorageVal(kv));
        if (typeof key.success === "function") key.success();
        if (typeof key.complete === "function") key.complete();
        return;
      }
      __of_storage_set(String(key == null ? "" : key), serializeStorageVal(val));
      if (typeof cb === "function") {
        Promise.resolve().then(function() { cb({ result: "success", data: "undefined" }); });
      }
    },
    removeItem: function(key, cb) {
      if (key && typeof key === "object") {
        __of_storage_remove(String(key.key || ""));
        if (typeof key.success === "function") key.success();
        if (typeof key.complete === "function") key.complete();
        return;
      }
      __of_storage_remove(String(key == null ? "" : key));
      if (typeof cb === "function") {
        Promise.resolve().then(function() { cb({ result: "success", data: "undefined" }); });
      }
    },
    clear: function(cb) {
      __of_storage_clear();
      if (typeof cb === "function") {
        Promise.resolve().then(function() { cb({ result: "success", data: "undefined" }); });
      }
    },
    key: function(index) {
      var keys = __of_storage_keys();
      var idx = Math.floor(Number(index));
      return (idx >= 0 && idx < keys.length) ? keys[idx] : null;
    },
    getAllKeys: function(cb) {
      var keys = __of_storage_keys();
      if (typeof cb === "function") {
        Promise.resolve().then(function() { cb({ result: "success", data: keys }); });
      }
      return keys;
    },
    getItemSync: function(k) { return storageApi.getItem(k); },
    setItemSync: function(k, v) { return storageApi.setItem(k, v); },
    removeItemSync: function(k) { return storageApi.removeItem(k); },
    keysSync: function() { return __of_storage_keys(); },
    getKeysSync: function() { return __of_storage_keys(); },
    getStorageSync: function(k) {
      var v = __of_storage_get(String(k || ""));
      return v != null ? v : "";
    },
    setStorageSync: function(k, v) {
      __of_storage_set(String(k || ""), serializeStorageVal(v));
    },
    removeStorageSync: function(k) {
      __of_storage_remove(String(k || ""));
    },
    clearStorageSync: function() {
      __of_storage_clear();
    },
    get: function(opts) {
      if (typeof opts === "string") return __of_storage_get(opts);
      var k = opts && opts.key != null ? String(opts.key) : "";
      var v = __of_storage_get(k);
      if (opts && typeof opts === "object") {
        var val = v != null ? v : (opts.default || "");
        Promise.resolve().then(function() {
          if (typeof opts.success === "function") opts.success(val);
          if (typeof opts.complete === "function") opts.complete();
        });
      }
      return Promise.resolve(v);
    },
    set: function(opts, maybeVal) {
      if (typeof opts === "string") {
        __of_storage_set(opts, serializeStorageVal(maybeVal));
        return Promise.resolve(true);
      }
      if (opts && opts.key != null) {
        var raw = opts.value !== undefined ? opts.value : opts.data;
        __of_storage_set(String(opts.key), serializeStorageVal(raw));
      }
      if (opts && typeof opts.success === "function") opts.success();
      if (opts && typeof opts.complete === "function") opts.complete();
      return Promise.resolve(true);
    },
    remove: function(opts) {
      var k = typeof opts === "string" ? opts : (opts && opts.key ? String(opts.key) : "");
      __of_storage_remove(k);
      if (opts && typeof opts.success === "function") opts.success();
      if (opts && typeof opts.complete === "function") opts.complete();
      return Promise.resolve(true);
    },
    getStorage: function(opts, cb) {
      var k = typeof opts === "string" ? opts : (opts && opts.key != null ? String(opts.key) : "");
      var v = __of_storage_get(k);
      var hasDef = (opts && typeof opts === "object" && opts.default !== undefined);
      var ok = (v != null) || hasDef;
      var res = ok
        ? { success: true, error: 0, code: 0, data: v != null ? v : opts.default }
        : { success: false, error: 1, code: -1, data: "" };
      Promise.resolve().then(function() {
        if (opts && typeof opts === "object") {
          if (ok && typeof opts.success === "function") opts.success(res);
          else if (!ok && typeof opts.fail === "function") opts.fail(res);
          else if (!ok && typeof opts.success === "function") opts.success(res);
          if (typeof opts.complete === "function") opts.complete(res);
        }
        if (typeof cb === "function") cb(res);
      });
      return Promise.resolve(res);
    },
    setStorage: function(opts, maybeVal, cb) {
      if (typeof opts === "string") {
        __of_storage_set(opts, serializeStorageVal(maybeVal));
      } else if (opts && opts.key != null) {
        var raw = opts.data !== undefined ? opts.data : opts.value;
        __of_storage_set(String(opts.key), serializeStorageVal(raw));
      }
      var res = { success: true, code: 0 };
      if (opts && typeof opts.success === "function") opts.success(res);
      if (opts && typeof opts.complete === "function") opts.complete(res);
      if (typeof maybeVal === "function") maybeVal(res);
      else if (typeof cb === "function") cb(res);
      return Promise.resolve(res);
    },
    removeStorage: function(opts, cb) {
      var k = typeof opts === "string" ? opts : (opts && opts.key != null ? String(opts.key) : "");
      __of_storage_remove(k);
      var res = { success: true, code: 0 };
      if (opts && typeof opts.success === "function") opts.success(res);
      if (opts && typeof opts.complete === "function") opts.complete(res);
      if (typeof cb === "function") cb(res);
      return Promise.resolve(res);
    },
    clearStorage: function(opts, cb) {
      __of_storage_clear();
      var res = { success: true, code: 0 };
      if (opts && typeof opts.success === "function") opts.success(res);
      if (opts && typeof opts.complete === "function") opts.complete(res);
      if (typeof opts === "function") opts(res);
      else if (typeof cb === "function") cb(res);
      return Promise.resolve(res);
    },
    getStorageKeys: function(opts, cb) {
      var keys = __of_storage_keys();
      var res = { success: true, code: 0, data: keys, keys: keys };
      if (opts && typeof opts.success === "function") opts.success(res);
      if (opts && typeof opts.complete === "function") opts.complete(res);
      if (typeof opts === "function") opts(res);
      else if (typeof cb === "function") cb(res);
      return Promise.resolve(res);
    }
  };
  Object.defineProperty(storageApi, "length", {
    get: function() { return __of_storage_keys().length; },
    enumerable: false,
    configurable: true
  });
  g.localStorage = storageApi;

  // IME callback dispatch for modal.prompt / global.openKeyboard
  var imePromptCbs = Object.create(null);
  var nextImePromptSeq = 1;
  g.__of_invoke_ime_cb = function(uuid, text, confirmed) {
    var fn = imePromptCbs[uuid];
    if (!fn) return;
    delete imePromptCbs[uuid];
    try { fn(text == null ? "" : String(text), !!confirmed); }
    catch (e) { g.console.error("IME callback error:", e); }
  };
  function openPromptImePromise(initText, placeholder, maxLen) {
    return new Promise(function(resolve) {
      if (typeof __of_open_ime !== "function") {
        resolve(null);
        return;
      }
      var uuid = "of_ime_" + (nextImePromptSeq++) + "_" + Date.now();
      imePromptCbs[uuid] = function(txt, confirmed) {
        resolve(confirmed ? String(txt) : null);
      };
      var ok = __of_open_ime(uuid, String(initText == null ? "" : initText),
                             String(placeholder == null ? "" : placeholder),
                             Number(maxLen) > 0 ? Number(maxLen) : 1024);
      if (!ok) {
        delete imePromptCbs[uuid];
        resolve(null);
      }
    });
  }

  var modalApi = {
    toast: function(opts) {
      var msg = "";
      var durMs = 2200;
      if (typeof opts === "string") msg = opts;
      else if (opts && typeof opts === "object") {
        msg = String(opts.message || opts.title || opts.content || opts.text || "");
        var d = Number(opts.duration);
        if (d > 0) durMs = (d < 60) ? Math.round(d * 1000) : Math.round(d);
      }
      if (msg && typeof __of_show_toast === "function") __of_show_toast(msg, durMs);
    },
    alert: function(opts, cb) {
      var msg = (typeof opts === "string") ? opts : String((opts && (opts.message || opts.title)) || "");
      if (msg && typeof __of_show_toast === "function") __of_show_toast(msg, 2600);
      var okTitle = (opts && opts.okTitle) ? String(opts.okTitle) : "OK";
      Promise.resolve().then(function() { if (typeof cb === "function") cb(okTitle); });
      return Promise.resolve(okTitle);
    },
    confirm: function(opts, cb) {
      var okTitle = (opts && opts.okTitle) ? String(opts.okTitle) : "OK";
      Promise.resolve().then(function() { if (typeof cb === "function") cb(okTitle); });
      return Promise.resolve(okTitle);
    },
    prompt: function(opts, cb) {
      var msg = (opts && opts.message) ? String(opts.message) : "请输入";
      var defVal = (opts && opts.default !== undefined) ? String(opts.default) : "";
      return openPromptImePromise(defVal, msg, (opts && opts.maxLength) || 1024).then(function(txt) {
        var res = (txt !== null)
          ? { result: (opts && opts.okTitle) ? String(opts.okTitle) : "OK", data: txt }
          : { result: (opts && opts.cancelTitle) ? String(opts.cancelTitle) : "Cancel", data: "" };
        if (typeof cb === "function") cb(res);
        return res;
      });
    }
  };
  if (!g.modal) g.modal = modalApi;
  if (typeof g.openKeyboard !== "function") {
    g.openKeyboard = function(initOrOpts, maybeOpts) {
      var initStr = "";
      var phStr = "请输入内容...";
      var maxLen = 1024;
      if (typeof initOrOpts === "string") {
        initStr = initOrOpts;
        if (maybeOpts && typeof maybeOpts === "object") {
          if (maybeOpts.placeholder || maybeOpts.title) phStr = String(maybeOpts.placeholder || maybeOpts.title);
          if (maybeOpts.maxLength) maxLen = Number(maybeOpts.maxLength) || 1024;
        } else if (typeof maybeOpts === "string") {
          phStr = maybeOpts;
        }
      } else if (initOrOpts && typeof initOrOpts === "object") {
        initStr = String(initOrOpts.value || initOrOpts.text || initOrOpts.default || "");
        if (initOrOpts.placeholder || initOrOpts.title || initOrOpts.hint) {
          phStr = String(initOrOpts.placeholder || initOrOpts.title || initOrOpts.hint);
        }
        if (initOrOpts.maxLength) maxLen = Number(initOrOpts.maxLength) || 1024;
      }
      return openPromptImePromise(initStr, phStr, maxLen);
    };
  }

  // FalconBaseApp & FalconBasePage
  var nextPageId = 1;
  function makeNativePage() {
    var np = {
      _supportBack: true,
      _listeners: {},
      setSupportTopPanel: function() {},
      setSupportBack: function(b) { this._supportBack = b !== false; },
      on: function(evt, fn) {
        if (!evt || typeof fn !== "function") return;
        if (!this._listeners[evt]) this._listeners[evt] = [];
        this._listeners[evt].push(fn);
      },
      off: function(evt, fn) {
        var a = this._listeners[evt];
        if (!a) return;
        if (!fn) { delete this._listeners[evt]; return; }
        var i = a.indexOf(fn);
        if (i >= 0) a.splice(i, 1);
      },
      emit: function(evt, payload) {
        var a = this._listeners[evt];
        if (!a) return false;
        var handled = false;
        var c = a.slice();
        for (var i = 0; i < c.length; i++) {
          try {
            if (c[i](payload) === true) handled = true;
          } catch (e) { g.console.error("$npage listener err:", e); }
        }
        return handled;
      }
    };
    if (typeof g.__of_attach_audit_proto === "function") g.__of_attach_audit_proto(np, "$npage");
    return np;
  }

  function applyViewPort(vpOrW, maybeH) {
    if (vpOrW && typeof vpOrW === "object") {
      var ow = Number(vpOrW.width || vpOrW.designWidth || 0);
      var oh = Number(vpOrW.designHeight || vpOrW.height || 0);
      var byH = (vpOrW.scaleMode === "fixed-height");
      if ((ow > 0 && !isNaN(ow)) || (oh > 0 && !isNaN(oh))) {
        if (ow > 0) g.__of_viewportWidth = ow;
        if (oh > 0) g.__of_designHeight = oh;
        if (typeof __of_set_viewport === "function") {
          __of_set_viewport(ow > 0 ? ow : 0, oh > 0 ? oh : 0, byH);
        }
        return true;
      }
      return false;
    }
    var w = (typeof vpOrW === "number") ? vpOrW : Number(vpOrW);
    var h = (typeof maybeH === "number") ? maybeH : 0;
    if (w > 0 && !isNaN(w)) {
      g.__of_viewportWidth = w;
      if (typeof __of_set_viewport === "function") __of_set_viewport(w, h > 0 ? h : 0, false);
      return true;
    }
    return false;
  }

  function FalconApp() {
    this.$options = {};
    this.$workspace = g.$workspace || "";
    this.$dataDir = g.$dataDir || "";
    this.$appid = g.$appid || "";
  }
  FalconApp.prototype.$workspace = g.$workspace || "";
  FalconApp.prototype.$dataDir = g.$dataDir || "";
  FalconApp.prototype.$appid = g.$appid || "";
  FalconApp.prototype.onLaunch = function() {};
  FalconApp.prototype.onShow = function() {};
  FalconApp.prototype.onHide = function() {};
  FalconApp.prototype.onDestroy = function() {};
  FalconApp.prototype.setBasePage = function(cls) { if (typeof cls === "function") $falcon.Page = cls; };
  FalconApp.prototype.useDefaultBasePageClass = function(cls) { if (typeof cls === "function") $falcon.Page = cls; };
  FalconApp.prototype.setViewPort = applyViewPort;
  FalconApp.prototype.finish = function() { $falcon.finish(); };
  FalconApp.prototype.closeApp = function(appid) { $falcon.closeApp(appid); };
  FalconApp.prototype.destroyApp = function(appid) { $falcon.closeApp(appid); };

  function FalconPage(compOrOpts, maybeOpts) {
    if (compOrOpts && (compOrOpts.render || compOrOpts._compiled || compOrOpts.methods || compOrOpts.template)) {
      this._comp = compOrOpts;
      this.options = maybeOpts || {};
    } else {
      this._comp = this.vueOptions || this._component || null;
      this.options = compOrOpts || {};
    }
    this._component = this._comp;
    this.vueOptions = this._comp;
    this.loadOptions = this.options;
    this.$options = this.options;
    this.$pageId = nextPageId++;
    this.pageName = "";
    this.$pageName = "";
    this.route = "";
    this.$vm = null;
    this.$root = {};
    this.$npage = makeNativePage();
    this.$dom = domModuleApi;
    this._rootContainer = null;
    this._mountComp = null;
    this._listeners = {};
  }
  FalconPage.prototype.on = function(evt, fn) {
    if (!this._listeners[evt]) this._listeners[evt] = [];
    this._listeners[evt].push(fn);
  };
  FalconPage.prototype.off = function(evt, fn) {
    var a = this._listeners[evt];
    if (!a) return;
    if (!fn) { delete this._listeners[evt]; return; }
    var i = a.indexOf(fn);
    if (i >= 0) a.splice(i, 1);
  };
  FalconPage.prototype.emit = function(evt, data) {
    var a = this._listeners[evt];
    if (!a) return;
    for (var i = 0; i < a.length; i++) {
      try { a[i].call(this, data); } catch (_) {}
    }
  };
  FalconPage.prototype.setRootComponent = function(comp) {
    if (!comp) return;
    if (comp._isVue) {
      this.$root = comp;
      return;
    }
    this._comp = comp;
    this._component = comp;
    this.vueOptions = comp;
    if (this._readyToMount && typeof this._mountComp === "function" && !this.$vm) {
      this._mountComp(comp);
    }
  };
  FalconPage.prototype.getRootComponent = function() {
    return this._component || this._comp || this.vueOptions || null;
  };
  FalconPage.prototype.beforeVueInstantiate = function(_Vue) {};
  FalconPage.prototype.onLoad = function(opts) {
    if (opts && typeof opts === "object") this.options = opts;
  };
  FalconPage.prototype.onNewOptions = function(opts) {
    if (opts && typeof opts === "object") this.options = opts;
  };
  FalconPage.prototype.onReady = function() {};
  FalconPage.prototype.onShow = function() {};
  FalconPage.prototype.onHide = function() {};
  FalconPage.prototype.onUnload = function() {};
  FalconPage.prototype.finish = function(res) {
    if (pageStack.length && pageStack[pageStack.length - 1] === this) {
      $falcon.finish(res);
      return;
    }
    var idx = pageStack.indexOf(this);
    if (idx >= 0) {
      pageStack.splice(idx, 1);
      callPageHide(this);
      callPageUnload(this);
      teardownPageInstance(this);
    }
  };

  function unwrapDomRef(refOrEl) {
    var r = refOrEl;
    if (Array.isArray(r)) r = r.length ? r[0] : null;
    if (r && r.$el) r = r.$el;
    return (r && typeof r._nid === "number") ? r : null;
  }

  var domModuleApi = {
    getComponentRect: function(ref, cb) {
      var rect;
      if (ref === "viewport") {
        var natW = g.__of_screenWidth || 800;
        var natH = g.__of_screenHeight || 254;
        var vw = g.__of_viewportWidth || natW;
        var vh = Math.round(natH * vw / natW);
        rect = { x: 0, y: 0, left: 0, top: 0, width: vw, height: vh, right: vw, bottom: vh };
      } else {
        var el = unwrapDomRef(ref);
        if (!el) {
          var failRes = { result: false, size: { width: 0, height: 0, left: 0, top: 0, right: 0, bottom: 0 } };
          if (typeof cb === "function") cb(failRes);
          return failRes;
        }
        rect = __of_get_rect(el._nid);
      }
      var okRes = { result: true, size: rect };
      if (typeof cb === "function") cb(okRes);
      return okRes;
    },
    scrollToElement: function(ref, opts) {
      var el = unwrapDomRef(ref);
      if (!el) return;
      var off = (opts && typeof opts === "object" && opts.offset != null) ? (Number(opts.offset) || 0) : 0;
      __of_scroll_to_node(el._nid, off);
    }
  };

  var appInstance = null;

  function safeDecodeURIComponent(s) {
    var str = String(s == null ? "" : s);
    try { return decodeURIComponent(str); } catch (_) {}
    var cleaned = str.replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, "%25");
    try { return decodeURIComponent(cleaned); } catch (_) { return str; }
  }

  function normalizePageKey(rawUrl) {
    var u = String(rawUrl || "index").trim();
    var qIdx = u.indexOf("?");
    var query = {};
    if (qIdx >= 0) {
      var qs = u.slice(qIdx + 1);
      u = u.slice(0, qIdx);
      qs.split("&").forEach(function(kv) {
        if (!kv) return;
        var eq = kv.indexOf("=");
        if (eq >= 0) query[safeDecodeURIComponent(kv.slice(0, eq))] = safeDecodeURIComponent(kv.slice(eq + 1));
        else query[safeDecodeURIComponent(kv)] = "";
      });
    }
    u = u.replace(/^\.\//, "").replace(/^\//, "");
    if ($falcon.__AppClazz && $falcon.__AppClazz.meta && $falcon.__AppClazz.meta.pages) {
      var pages = $falcon.__AppClazz.meta.pages;
      if (Array.isArray(pages)) {
        for (var ai = 0; ai < pages.length; ai++) {
          if (pages[ai] === u || pages[ai] === u + ".vue" || ("pages/" + pages[ai] + "/" + pages[ai]) === u) {
            return { key: pages[ai], query: query };
          }
        }
      } else {
        if (pages[u]) return { key: u, query: query };
        for (var k in pages) {
          if (pages[k] === u || pages[k] === u + ".vue" || ("pages/" + k + "/" + k) === u) {
            return { key: k, query: query };
          }
        }
      }
    }
    u = u.replace(/\.vue$/, "").replace(/\.js(\.bin)?$/, "");
    return { key: u || "index", query: query };
  }

  Vue.mixin({
    beforeCreate: function() {
      var opts = this.$options;
      if (opts && opts.$page) {
        this.$page = opts.$page;
        this.$app = opts.$app;
        if (opts.$isRootPageComp && !opts.$page.$vm) {
          opts.$page.$vm = this;
          opts.$page.$root = this;
        }
      } else if (this.$parent) {
        this.$page = this.$parent.$page;
        this.$app = this.$parent.$app;
      }
      if (this.$page && this.$page.$npage && !this.$npage) {
        this.$npage = this.$page.$npage;
      }
      this.$falcon = g.$falcon;
      this.$workspace = g.$workspace || "";
      this.$dataDir = g.$dataDir || "";
      this.$appid = g.$appid || "";
      if (opts) {
        var hookNames = ["onLoad", "onReady", "onShow", "onHide", "onUnload",
                         "onNewOptions", "onPageShow", "onPageHide", "onBackPress"];
        for (var i = 0; i < hookNames.length; i++) {
          var hn = hookNames[i];
          if (typeof opts[hn] === "function" &&
              !(opts.methods && typeof opts.methods[hn] === "function") &&
              typeof this[hn] !== "function") {
            this[hn] = opts[hn].bind(this);
          }
        }
      }
    }
  });

  function resolveVmHook(vm, name) {
    if (!vm) return null;
    if (typeof vm[name] === "function") return vm[name];
    if (vm.$options && typeof vm.$options[name] === "function") return vm.$options[name];
    return null;
  }

  function callPageShow(p, arg) {
    if (!p) return;
    try { p.onShow(arg); } catch (e) { g.console.error("page.onShow err:", e); }
    if (p.onShow === FalconPage.prototype.onShow && p.$vm) {
      var fn = resolveVmHook(p.$vm, "onShow");
      if (fn) {
        try { fn.call(p.$vm, arg); } catch (e) { g.console.error("vm.onShow err:", e); }
      }
    }
    try { p.emit("show", arg); } catch (_) {}
  }
  function callPageHide(p) {
    if (!p) return;
    try { p.onHide(); } catch (_) {}
    if (p.onHide === FalconPage.prototype.onHide && p.$vm) {
      var fn = resolveVmHook(p.$vm, "onHide");
      if (fn) {
        try { fn.call(p.$vm); } catch (_) {}
      }
    }
    try { p.emit("hide"); } catch (_) {}
  }
  function teardownPageInstance(p) {
    if (!p) return;
    try { if (p.$vm) p.$vm.$destroy(); } catch (_) {}
    var tids = Object.keys(timerMap);
    for (var ti = 0; ti < tids.length; ti++) {
      var tid = tids[ti];
      if (timerMap[tid] && timerMap[tid].page === p) {
        delete timerMap[tid];
        __of_cancel_timer(Number(tid) || 0);
      }
    }
    if (p._rootContainer) {
      if (typeof g.__of_teardown_dom_tree === "function") {
        g.__of_teardown_dom_tree(p._rootContainer);
      }
      p._rootContainer = null;
    }
    p.$vm = null;
    p.$root = null;
    p._mountComp = null;
    p._listeners = {};
  }

  function callPageUnload(p) {
    if (!p) return;
    try { p.onUnload(); } catch (_) {}
    if (p.onUnload === FalconPage.prototype.onUnload && p.$vm) {
      var fn = resolveVmHook(p.$vm, "onUnload");
      if (fn) {
        try { fn.call(p.$vm); } catch (_) {}
      }
    }
    try { p.emit("unload"); } catch (_) {}
  }

  function resolveFallbackEntryKey(excludeKey) {
    var pages = $falcon.__AppClazz && $falcon.__AppClazz.meta && $falcon.__AppClazz.meta.pages;
    if (Array.isArray(pages) && pages.length) {
      if (pages.indexOf("index") >= 0 && excludeKey !== "index") return "index";
      for (var i = 0; i < pages.length; i++) {
        var pk = String(pages[i] || "");
        if (pk && pk !== excludeKey && !/-[0-9a-f]{6,}$/i.test(pk)) return pk;
      }
      for (var j = 0; j < pages.length; j++) {
        var pk2 = String(pages[j] || "");
        if (pk2 && pk2 !== excludeKey) return pk2;
      }
    }
    return excludeKey !== "index" ? "index" : "";
  }

  async function loadPageModuleDef(key) {
    g.__of_last_page_error = "";
    var def = null;
    var lastErr = null;
    var captureErr = function(e) {
      if (!e) return;
      var msg = String((e && (e.message || e)) || "");
      if (!lastErr || msg.indexOf("could not load module") < 0) {
        lastErr = e;
      }
    };
    var loader = $falcon.__loadModuleDefault;
    if (typeof loader === "function") {
      try { def = await loader(key); } catch (e) { def = null; captureErr(e); }
    }
    var baseDir = g.__of_entry_base_dir || "./";
    if (!def && baseDir !== "./") {
      try {
        var modSub = await import(baseDir + key + ".js");
        def = modSub && (modSub.default || modSub);
      } catch (e) { def = null; captureErr(e); }
    }
    if (!def) {
      try {
        var mod = await import("./" + key + ".js");
        def = mod && (mod.default || mod);
      } catch (e) { def = null; captureErr(e); }
    }
    if (!def && lastErr) {
      var errStr = String((lastErr && (lastErr.message || lastErr)) || "");
      g.__of_last_page_error = errStr;
      if (errStr.indexOf("could not load module") < 0) {
        g.console.error("[OpenFalcon] Page module load error (" + key + "):",
                        (lastErr && lastErr.stack) ? (String(lastErr) + "\n" + lastErr.stack) : String(lastErr));
      }
    }
    return def;
  }

  async function openPageInternal(rawUrl, extraOpts, replaceTop, isFallback) {
    var parsed = normalizePageKey(rawUrl);
    var pageKey = parsed.key;
    var pageOpts = Object.assign({}, parsed.query, extraOpts || {});

    var PageDef = await loadPageModuleDef(pageKey);
    if (!PageDef && !isFallback && pageStack.length === 0) {
      var fbKey = resolveFallbackEntryKey(pageKey);
      if (fbKey && fbKey !== pageKey) {
        pageKey = fbKey;
        PageDef = await loadPageModuleDef(pageKey);
      }
    }
    if (!PageDef) {
      g.console.error("[OpenFalcon] Page module not found:", pageKey, g.__of_last_page_error || "");
      if (pageStack.length === 0) {
        g.__of_boot_failed = true;
      }
      return;
    }

    var prev = pageStack.length ? pageStack[pageStack.length - 1] : null;
    if (prev) {
      callPageHide(prev);
      if (replaceTop) {
        pageStack.pop();
        callPageUnload(prev);
        teardownPageInstance(prev);
      }
    }

    var pageInst;
    var vueComp = null;
    if (typeof PageDef === "function") {
      pageInst = new PageDef(pageOpts);
      vueComp = pageInst._component || pageInst._comp || pageInst.vueOptions || PageDef.vueOptions || null;
      if (vueComp) {
        pageInst._comp = vueComp;
        pageInst._component = vueComp;
        pageInst.vueOptions = vueComp;
      }
    } else {
      var PageCtor = $falcon.Page || FalconPage;
      pageInst = new PageCtor(PageDef, pageOpts);
      pageInst._comp = PageDef;
      pageInst._component = PageDef;
      pageInst.vueOptions = PageDef;
      vueComp = PageDef;
    }
    pageInst.pageName = pageKey;
    pageInst.$pageName = pageKey;
    pageInst.route = pageKey;
    pageInst.options = pageOpts;
    pageInst.loadOptions = pageOpts;
    pageInst.$options = pageOpts;
    if (!pageInst.$pageId) pageInst.$pageId = nextPageId++;
    if (!pageInst.$npage || typeof pageInst.$npage.on !== "function") pageInst.$npage = makeNativePage();
    if (!pageInst.$dom) pageInst.$dom = domModuleApi;
    pageInst.$app = appInstance;

    var rootWrap = g.document.createElement("div");
    if (typeof g.__of_register_root === "function") g.__of_register_root(rootWrap);
    rootWrap.style.width = "100vw";
    rootWrap.style.height = "100vh";
    rootWrap.style.backgroundColor = "#000000";
    var mountEl = g.document.createElement("div");
    rootWrap.appendChild(mountEl);
    pageInst._rootContainer = rootWrap;
    pageInst._aborted = false;
    pageStack.push(pageInst);

    function mountVueComponent(comp) {
      if (!comp || pageInst.$vm || pageInst._aborted) return;
      var hasPageDataProp = false;
      if (comp.props) {
        hasPageDataProp = Array.isArray(comp.props)
          ? (comp.props.indexOf("pageData") >= 0)
          : Object.prototype.hasOwnProperty.call(comp.props, "pageData");
      }
      var vmOpts = Object.assign({}, comp, {
        $page: pageInst,
        $app: appInstance,
        $isRootPageComp: true
      });
      if (hasPageDataProp) {
        vmOpts.propsData = Object.assign({}, vmOpts.propsData || {}, { pageData: pageOpts });
      }
      var vm = new Vue(vmOpts);
      pageInst.$vm = vm;
      pageInst.$root = vm;
      var loadFn = resolveVmHook(vm, "onLoad");
      if (loadFn) {
        try { loadFn.call(vm, pageOpts); } catch (e) { g.console.error("vm.onLoad err:", e); }
      }
      vm.$mount(mountEl);
      var hasPageOpts = false;
      if (pageOpts && typeof pageOpts === "object") {
        for (var pok in pageOpts) {
          if (Object.prototype.hasOwnProperty.call(pageOpts, pok)) { hasPageOpts = true; break; }
        }
      }
      if (hasPageOpts && typeof pageInst.onNewOptions === "function" &&
          pageInst.onNewOptions !== FalconPage.prototype.onNewOptions) {
        try { pageInst.onNewOptions(pageOpts); } catch (e) { g.console.error("page.onNewOptions err:", e); }
      }
      var newOptsFn = resolveVmHook(vm, "onNewOptions");
      if (newOptsFn) {
        try { newOptsFn.call(vm, pageOpts); } catch (e) { g.console.error("vm.onNewOptions err:", e); }
      }
    }
    pageInst._mountComp = mountVueComponent;
    pageInst._readyToMount = false;

    try { pageInst.onLoad(pageOpts); } catch (e) { g.console.error("onLoad err:", e); }
    if (pageInst._aborted) return;

    if (!pageInst._component) {
      pageInst._component = pageInst._comp || pageInst.vueOptions || (PageDef && PageDef.vueOptions) || vueComp || null;
    }
    try { pageInst.beforeVueInstantiate(Vue); } catch (e) { g.console.error("beforeVueInstantiate err:", e); }
    if (pageInst._aborted) return;

    pageInst._readyToMount = true;
    if (!pageInst.$vm) {
      var fallbackComp = pageInst._component || pageInst._comp || pageInst.vueOptions || (PageDef && PageDef.vueOptions) || vueComp;
      if (fallbackComp && (typeof fallbackComp.render === "function" || typeof fallbackComp === "function")) {
        mountVueComponent(fallbackComp);
      }
    }
    if (pageInst._aborted) return;

    if (!pageInst.$vm) {
      var badIdx = pageStack.indexOf(pageInst);
      if (badIdx >= 0) pageStack.splice(badIdx, 1);
      teardownPageInstance(pageInst);
      g.console.error("[OpenFalcon] Page failed to mount component:", pageKey);
      if (!isFallback && !prev) {
        var fb2 = resolveFallbackEntryKey(pageKey);
        if (fb2 && fb2 !== pageKey) {
          return openPageInternal(fb2, extraOpts, true, true);
        }
      }
      if (prev && prev._rootContainer && pageStack[pageStack.length - 1] === prev) {
        __of_set_active_root(prev._rootContainer._nid, prev.pageName || "");
        callPageShow(prev);
      }
      return;
    }

    if (pageStack[pageStack.length - 1] === pageInst) {
      __of_set_active_root(rootWrap._nid, pageInst.pageName || "");
      callPageShow(pageInst);
    }
    try { pageInst.onReady(); } catch (e) { g.console.error("page.onReady err:", e); }
  }

  var eventMap = {};
  var nextEventTokenId = 1;
  function callHttpRequest(opts, cb, errCb) {
    var h = __of_require_jsapi("http");
    if (h && typeof h.request === "function") {
      return h.request(opts, cb, errCb);
    }
    return Promise.reject(new Error("http module unavailable"));
  }
  var jsapiBase = {
    storage: storageApi,
    "storage.getGlobalStorage": function(opts, cb) { return storageApi.getStorage(opts, cb); },
    "storage.setGlobalStorage": function(opts, cb) { return storageApi.setStorage(opts, cb); },
    "storage.removeGlobalStorage": function(opts, cb) { return storageApi.removeStorage(opts, cb); },
    setViewPort: applyViewPort,
    request: callHttpRequest,
    "http.request": callHttpRequest
  };
  var jsapiProxy = new Proxy(jsapiBase, {
    get: function(target, prop) {
      if (prop in target) return target[prop];
      if (typeof prop === "string") {
        var mod = __of_require_jsapi(prop);
        if (mod) {
          target[prop] = mod;
          return mod;
        }
        var dot = prop.indexOf(".");
        if (dot > 0) {
          var pfx = prop.slice(0, dot);
          var mem = prop.slice(dot + 1);
          var pmod = __of_require_jsapi(pfx);
          if (pmod && pmod[mem] !== undefined) {
            return (typeof pmod[mem] === "function") ? pmod[mem].bind(pmod) : pmod[mem];
          }
        }
        var br = __of_require_jsapi("bridge") || __of_require_jsapi("custom");
        if (br && prop in br) return br[prop];
      }
      return undefined;
    }
  });

  g.__JSAPI = new Proxy(Object.create(null), {
    get: function(_, prop) { return jsapiProxy[prop]; },
    has: function(_, prop) { return jsapiProxy[prop] !== undefined; }
  });

  g.require = function(name) {
    var n = String(name);
    if (n === "storage") return storageApi;
    if (n === "modal") return modalApi;
    if (n.indexOf("./") === 0 || n.indexOf("../") === 0 ||
        /\.(png|jpe?g|gif|webp|svg|bmp|ttf|otf|woff2?|mp3|wav|aac|mp4)$/i.test(n)) {
      return n.replace(/^\.\//, "");
    }
    return __of_require_jsapi(n);
  };

  function ServiceProvider() {}
  ServiceProvider.prototype.onCreate = function() {};
  ServiceProvider.prototype.onNewOptions = function() {};
  ServiceProvider.prototype.onConnected = function() {};
  ServiceProvider.prototype.onDisconnected = function() {};
  ServiceProvider.prototype.onCommand = function() {};
  ServiceProvider.prototype.onDestroy = function() {};
  ServiceProvider.prototype.finish = function() {};

  function FalconService() {
    this._serviceKey = "";
    this._serviceName = "";
    this._persistent = false;
    this._hasProvider = false;
  }
  FalconService.prototype.onCreate = function() {};
  FalconService.prototype.onNewOptions = function() {};
  FalconService.prototype.onConnected = function() {};
  FalconService.prototype.onDisconnected = function() {};
  FalconService.prototype.onCommand = function() {};
  FalconService.prototype.onDestroy = function() {};
  FalconService.prototype.sendMessage = function(topic, payload) {
    if (!this._serviceKey || typeof __of_service_send_message !== "function") return;
    var jsonStr = "";
    if (payload !== undefined) {
      try { jsonStr = JSON.stringify(payload); }
      catch (_) { jsonStr = JSON.stringify(String(payload)); }
    }
    __of_service_send_message(this._serviceKey, String(topic || ""), jsonStr);
  };
  FalconService.prototype.sendDLinkMessage = FalconService.prototype.sendMessage;
  FalconService.prototype.sendCommand = function(action, params, cb) {
    if (typeof cb === "function") cb(0, undefined);
    return true;
  };
  FalconService.prototype.sendDLinkCommand = FalconService.prototype.sendCommand;
  FalconService.prototype.hasConnection = function() {
    if (!this._serviceKey || typeof __of_service_has_connection !== "function") return false;
    return !!__of_service_has_connection(this._serviceKey);
  };
  FalconService.prototype.hasProvider = function() {
    return !!this._hasProvider;
  };
  FalconService.prototype.isProviderLinked = function() {
    return this.hasProvider();
  };
  FalconService.prototype.hasLinked = FalconService.prototype.hasConnection;
  FalconService.prototype.addProvider = function() { this._hasProvider = true; return true; };
  FalconService.prototype.setProvider = function() { this._hasProvider = true; return true; };
  FalconService.prototype.linkProvider = function() { this._hasProvider = true; return true; };
  FalconService.prototype.removeProvider = function(cb) { this._hasProvider = false; if (typeof cb === "function") cb(0); return true; };
  FalconService.prototype.unlinkProvider = function(cb) { this._hasProvider = false; if (typeof cb === "function") cb(0); return true; };
  FalconService.prototype.disconnectProvider = function(cb) { this._hasProvider = false; if (typeof cb === "function") cb(0); return true; };
  FalconService.prototype.unlinkDLink = function(cb) { this._hasProvider = false; if (typeof cb === "function") cb(0); return true; };
  FalconService.prototype.$persistent = function(flag) {
    this._persistent = (flag === undefined) ? true : !!flag;
    if (this._serviceKey && typeof __of_service_set_persistent === "function") {
      __of_service_set_persistent(this._serviceKey, this._persistent);
    }
    return true;
  };
  FalconService.prototype.persistent = FalconService.prototype.$persistent;
  FalconService.prototype.setTimeout = function() {
    rtState.serviceCallDepth++;
    try { return g.setTimeout.apply(g, arguments); }
    finally { if (rtState.serviceCallDepth > 0) rtState.serviceCallDepth--; }
  };
  FalconService.prototype.setInterval = function() {
    rtState.serviceCallDepth++;
    try { return g.setInterval.apply(g, arguments); }
    finally { if (rtState.serviceCallDepth > 0) rtState.serviceCallDepth--; }
  };
  FalconService.prototype.clearTimeout = function(id) { return g.clearTimeout(id); };
  FalconService.prototype.clearInterval = function(id) { return g.clearInterval(id); };
  FalconService.prototype.$attachApp = function() { return true; };
  FalconService.prototype.attachApp = FalconService.prototype.$attachApp;
  FalconService.prototype.$detachApp = function() { return true; };
  FalconService.prototype.detachApp = FalconService.prototype.$detachApp;
  FalconService.prototype.finish = function() {
    var sk = this._serviceKey;
    if (!sk) return;
    if (g.__of_services && g.__of_services[sk] === this) {
      delete g.__of_services[sk];
    }
    try {
      if (typeof this.onDestroy === "function") this.onDestroy();
    } catch (e) {
      g.console.error("service.onDestroy err:", e);
    }
    if (typeof __of_service_finish === "function") __of_service_finish(sk);
  };

  function closePageAtIndex(idx) {
    if (idx < 0 || idx >= pageStack.length) return false;
    var isTop = (idx === pageStack.length - 1);
    if (pageStack[idx]) pageStack[idx]._aborted = true;
    if (pageStack.length === 1) {
      __of_exit_app();
      return true;
    }
    var p = pageStack.splice(idx, 1)[0];
    if (p) p._aborted = true;
    if (isTop) callPageHide(p);
    callPageUnload(p);
    teardownPageInstance(p);
    if (isTop && pageStack.length) {
      var prev = pageStack[pageStack.length - 1];
      if (prev && prev._rootContainer) {
        __of_set_active_root(prev._rootContainer._nid, prev.pageName || "");
        callPageShow(prev);
      }
    }
    return true;
  }

  g.__of_close_all_pages_keep_services = function() {
    while (pageStack.length > 0) {
      var p = pageStack.pop();
      if (!p) continue;
      p._aborted = true;
      callPageHide(p);
      callPageUnload(p);
      teardownPageInstance(p);
    }
    __of_set_active_root(0, "");
  };

  var platStr = g.__of_platform || "x3s_platform";
  var defaultTheme = g.__of_theme || ("theme-" + String(platStr).split("_")[0]);

  var baseCustomEnv = {
    locale: "cn",
    theme: defaultTheme,
    closeScreenTime: 30,
    ocrMultilineEnabled: false,
    switchAppUpdate: false,
    preset_app_installed: true,
    isVerified: true
  };
  if (typeof g.__of_customEnvJson === "string" && g.__of_customEnvJson.length > 1) {
    try {
      var parsedEnv = JSON.parse(g.__of_customEnvJson);
      if (parsedEnv && typeof parsedEnv === "object") {
        Object.assign(baseCustomEnv, parsedEnv);
      }
    } catch (_) {}
  }
  if (typeof g.__of_runtimeCustomEnvJson === "string" && g.__of_runtimeCustomEnvJson.length > 1) {
    try {
      var parsedRtEnv = JSON.parse(g.__of_runtimeCustomEnvJson);
      if (parsedRtEnv && typeof parsedRtEnv === "object") {
        Object.assign(baseCustomEnv, parsedRtEnv);
      }
    } catch (_) {}
  }
  if (!baseCustomEnv.theme) baseCustomEnv.theme = defaultTheme;
  defaultTheme = baseCustomEnv.theme;

  var customEnv = (typeof Vue.observable === "function")
    ? Vue.observable(baseCustomEnv)
    : baseCustomEnv;
  Object.defineProperty(customEnv, "$set", {
    value: function(k, v) {
      var oldVal = customEnv[k];
      if (typeof Vue.set === "function") Vue.set(customEnv, k, v);
      else customEnv[k] = v;
      if (k === "theme" && $falcon) $falcon.theme = v;
      if (typeof __of_sync_custom_env === "function") {
        try { __of_sync_custom_env(String(k), v); } catch (_) {}
      }
      if ($falcon && typeof $falcon.trigger === "function") {
        $falcon.trigger("system_env_custom_" + k, { o: oldVal, n: v });
      }
      return v;
    },
    enumerable: false,
    configurable: true,
    writable: true
  });
  g.__of_on_native_custom_env = function(k, v) {
    if (customEnv[k] === v) return;
    var oldVal = customEnv[k];
    if (typeof Vue.set === "function") Vue.set(customEnv, k, v);
    else customEnv[k] = v;
    if (k === "theme" && $falcon) $falcon.theme = v;
    if ($falcon && typeof $falcon.trigger === "function") {
      $falcon.trigger("system_env_custom_" + k, { o: oldVal, n: v });
    }
  };
  Object.defineProperty(customEnv, "$get", {
    value: function(k) { return customEnv[k]; },
    enumerable: false,
    configurable: true,
    writable: true
  });

  var ofNativeMod = null;
  function getOfNativeMod() {
    if (!ofNativeMod) ofNativeMod = __of_require_jsapi("openfalcon");
    return ofNativeMod;
  }
  var ofRuntimeObj = {
    engine: "OpenFalcon",
    version: g.__of_engineVersion || "0.2.0",
    apiLevel: Number(g.__of_apiLevel) || 1,
    tier: g.__of_tier || "pro",
    platform: platStr,
    getRuntimeInfo: function() {
      var m = getOfNativeMod();
      return (m && typeof m.getRuntimeInfo === "function") ? m.getRuntimeInfo() : {
        engine: "OpenFalcon",
        version: g.__of_engineVersion || "0.2.0",
        apiLevel: Number(g.__of_apiLevel) || 1,
        tier: g.__of_tier || "pro",
        platformId: platStr,
        screenWidth: g.__of_screenWidth || 800,
        screenHeight: g.__of_screenHeight || 254
      };
    },
    hasCapability: function(cap) {
      var m = getOfNativeMod();
      return (m && typeof m.hasCapability === "function") ? !!m.hasCapability(String(cap || "")) : false;
    },
    getCapabilities: function() {
      var m = getOfNativeMod();
      return (m && typeof m.getCapabilities === "function") ? m.getCapabilities() : [];
    },
    resolvePath: function(uri) {
      var m = getOfNativeMod();
      return (m && typeof m.resolvePath === "function") ? m.resolvePath(String(uri || "")) : String(uri || "");
    }
  };
  if (typeof g.getVolumeManager !== "function") {
    g.getVolumeManager = function() {
      return __of_require_jsapi("volume");
    };
  }
  g.__openfalcon__ = ofRuntimeObj;

  var $falcon = {
    App: FalconApp,
    Page: FalconPage,
    Service: FalconService,
    ServiceProvider: ServiceProvider,
    runtime: ofRuntimeObj,
    startService: function() { return true; },
    startProvider: function(url, opts) { return this.startService ? this.startService(url, opts) : true; },
    theme: defaultTheme,
    $_appInfo: { id: g.$appid || "", appid: g.$appid || "" },
    $workspace: g.$workspace || "",
    $dataDir: g.$dataDir || "",
    $appid: g.$appid || "",
    get $app() { return appInstance; },
    get page() { return pageStack.length ? pageStack[pageStack.length - 1] : null; },
    get route() {
      var p = pageStack.length ? pageStack[pageStack.length - 1] : null;
      return (p && (p.route || p.pageName)) || "";
    },
    get bridge() { return g.bridge || jsapiProxy.bridge; },
    get _pageMap() { return ($falcon.__AppClazz && $falcon.__AppClazz.meta && $falcon.__AppClazz.meta.pages) || {}; },
    destroyApp: function(appid) { return this.closeApp ? this.closeApp(appid) : undefined; },
    setBasePage: function(cls) {
      if (typeof cls === "function") $falcon.Page = cls;
    },
    useDefaultBasePageClass: function(cls) {
      if (typeof cls === "function") $falcon.Page = cls;
    },
    setViewPort: applyViewPort,
    __AppClazz: null,
    __loadModuleDefault: null,
    eventMap: eventMap,
    storage: storageApi,
    jsapi: jsapiProxy,
    get soundPlayer() { return jsapiProxy.soundPlayer; },
    env: {
      appid: g.$appid || "",
      workspace: g.$workspace || "",
      $workspace: g.$workspace || "",
      dataDir: g.$dataDir || "",
      platform: platStr,
      deviceModel: g.__of_deviceModel || "OpenFalcon Device",
      osName: g.__of_osName || "OpenPenOS",
      version: "1.5.0",
      apiVersion: 5,
      jsframeworkVersion: "0.4.5",
      screenWidth: g.__of_screenWidth || 800,
      screenHeight: g.__of_screenHeight || 254,
      deviceWidth: g.__of_screenWidth || 800,
      deviceHeight: g.__of_screenHeight || 254,
      custom: customEnv,
      options: {}
    },
    on: function(evt, fn, ctx) {
      if (!evt || typeof fn !== "function") return null;
      if (!eventMap[evt]) eventMap[evt] = [];
      var id = nextEventTokenId++;
      eventMap[evt].push({ id: id, callback: fn, ctx: ctx || null });
      return id;
    },
    off: function(evt, fnOrId) {
      if (!evt || !eventMap[evt]) return;
      if (fnOrId === undefined || fnOrId === null) { delete eventMap[evt]; return; }
      eventMap[evt] = eventMap[evt].filter(function(item) {
        return item !== fnOrId && (!item || (item.callback !== fnOrId && item.id !== fnOrId));
      });
      if (!eventMap[evt].length) delete eventMap[evt];
    },
    trigger: function(evt, payload) {
      var list = eventMap[evt];
      if (list && list.length) {
        var envEvt;
        if (payload && typeof payload === "object" && !Array.isArray(payload) &&
            payload.type === evt && Object.prototype.hasOwnProperty.call(payload, "data")) {
          envEvt = payload;
        } else {
          envEvt = { type: evt, data: payload, timestamp: Date.now() };
          if (payload && typeof payload === "object" && !Array.isArray(payload)) {
            var pkeys = Object.keys(payload);
            for (var pi = 0; pi < pkeys.length; pi++) {
              var pk = pkeys[pi];
              if (pk !== "type" && pk !== "data" && pk !== "timestamp") {
                envEvt[pk] = payload[pk];
              }
            }
          }
        }
        var copy = list.slice();
        for (var i = 0; i < copy.length; i++) {
          try {
            var item = copy[i];
            var cb = (typeof item === "function") ? item : (item && item.callback);
            var ctxObj = (item && item.ctx) ? item.ctx : $falcon;
            if (typeof cb === "function") cb.call(ctxObj, envEvt);
          } catch (e) { g.console.error("$falcon.trigger err:", e); }
        }
      }
    },
    toast: function(opts) {
      var msg = "";
      var dur = 2200;
      if (typeof opts === "string") msg = opts;
      else if (opts && typeof opts === "object") {
        msg = String(opts.message || opts.title || opts.content || opts.text || "");
        if (opts.duration) dur = Number(opts.duration) || 2200;
      }
      if (msg) __of_show_toast(msg, dur);
    },
    navTo: function(url, opts) {
      if (typeof url === "object" && url !== null) {
        opts = url.query || url.params || opts;
        url = url.url || url.page || "index";
      }
      if (typeof url === "string" && url.indexOf("falcon://") === 0) {
        // Cross-app / foreground-restore URI: falcon://<appid>/<page>
        var rest = url.slice(9).replace(/^\/+/, "");
        var slash = rest.indexOf("/");
        var targetApp = slash >= 0 ? rest.slice(0, slash) : rest;
        var targetPage = slash >= 0 ? rest.slice(slash + 1) : "index";
        if (opts && typeof opts === "object") {
          var qParts = [];
          for (var ok in opts) {
            if (Object.prototype.hasOwnProperty.call(opts, ok) &&
                opts[ok] !== undefined &&
                typeof opts[ok] !== "object" &&
                typeof opts[ok] !== "function") {
              qParts.push(encodeURIComponent(ok) + "=" + encodeURIComponent(String(opts[ok])));
            }
          }
          if (qParts.length > 0) {
            targetPage = (targetPage || "index") + ((targetPage || "").indexOf("?") >= 0 ? "&" : "?") + qParts.join("&");
          }
        }
        if (targetApp) {
          __of_launch_app(targetApp, targetPage || "index");
          return Promise.resolve();
        }
        url = targetPage || "index";
      }
      return openPageInternal(url, opts, false);
    },
    redirectTo: function(url, opts) {
      if (typeof url === "object" && url !== null) {
        opts = url.query || url.params || opts;
        url = url.url || url.page || "index";
      }
      return openPageInternal(url, opts, true);
    },
    navigateBack: function() {
      $falcon.finish();
    },
    finish: function(res) {
      if (pageStack.length > 1) {
        var top = pageStack.pop();
        if (top) top._aborted = true;
        callPageHide(top);
        callPageUnload(top);
        teardownPageInstance(top);

        var prev = pageStack[pageStack.length - 1];
        if (prev && prev._rootContainer) {
          __of_set_active_root(prev._rootContainer._nid, prev.pageName || "");
          callPageShow(prev, res);
        }
        return;
      }
      if (pageStack.length === 1 && pageStack[0]) {
        pageStack[0]._aborted = true;
      }
      __of_exit_app();
    },
    closeApp: function(appid) {
      __of_close_app(appid == null ? "" : String(appid));
    },
    exitApp: function() {
      __of_close_app("");
    },
    getCurrentPages: function() {
      return pageStack.slice();
    },
    getPage: function(idOrName) {
      for (var i = pageStack.length - 1; i >= 0; i--) {
        var p = pageStack[i];
        if (p.$pageId === idOrName || p.pageName === idOrName || p.$pageName === idOrName) return p;
      }
      return null;
    },
    closePageById: function(id) {
      for (var i = pageStack.length - 1; i >= 0; i--) {
        if (pageStack[i].$pageId === id) return closePageAtIndex(i);
      }
      return false;
    },
    closePageByName: function(name) {
      for (var i = pageStack.length - 1; i >= 0; i--) {
        var p = pageStack[i];
        if (p.pageName === name || p.$pageName === name) return closePageAtIndex(i);
      }
      return false;
    }
  };
  $falcon.emit = $falcon.trigger;
  $falcon.navBack = $falcon.navigateBack;
  var amApi = Object.assign({
    startApp: function(id, page) {
      return __of_launch_app(String(id || ""), String(page || "index"));
    },
    launchApp: function(id, page) {
      return __of_launch_app(String(id || ""), String(page || "index"));
    },
    closeApp: function(id) { $falcon.closeApp(id); },
    exitApp: function() { $falcon.exitApp(); },
    navigateBack: function() { $falcon.navigateBack(); }
  }, __of_require_jsapi("am") || {});
  $falcon.$am = amApi;
  $falcon.am = amApi;
  g.$falcon = $falcon;
  g.WXEnvironment = $falcon.env;
  g.$fs = {
    env: $falcon.env,
    storage: storageApi,
    jsapi: jsapiProxy,
    setViewPort: applyViewPort,
    request: callHttpRequest,
    fetch: g.fetch
  };
  g.weex = {
    config: { env: $falcon.env },
    requireModule: function(name) {
      var n = String(name || "");
      if (n === "dom") return domModuleApi;
      if (n === "storage") return storageApi;
      if (n === "modal") return modalApi;
      return g.require(n) || {};
    }
  };

  if (typeof g.fetch !== "function") {
    function headersToPlain(hdrs) {
      var out = {};
      if (!hdrs) return out;
      if (typeof hdrs.forEach === "function") {
        hdrs.forEach(function(v, k) { out[k] = v; });
      } else if (typeof hdrs === "object") {
        var ks = Object.keys(hdrs);
        for (var i = 0; i < ks.length; i++) out[ks[i]] = String(hdrs[ks[i]]);
      }
      return out;
    }
    function makeAbortErr(sig) {
      if (sig && sig.reason !== undefined) return sig.reason;
      var e = new Error("The operation was aborted.");
      e.name = "AbortError";
      return e;
    }
    function buildStreamingResponse(url, statusCode, hdrsObj, readNextChunkFn, cancelFn) {
      var st = Number(statusCode) || 0;
      var headersInst = new g.Headers(hdrsObj || {});
      var bodyUsed = false;
      var readerLocked = false;
      var resp = {
        ok: st >= 200 && st < 300,
        status: st,
        statusText: String(st),
        url: url,
        headers: headersInst,
        get bodyUsed() { return bodyUsed; },
        body: {
          get locked() { return readerLocked; },
          getReader: function() {
            if (readerLocked) throw new TypeError("ReadableStream is already locked");
            readerLocked = true;
            bodyUsed = true;
            return {
              read: function() { return readNextChunkFn(); },
              cancel: function(reason) {
                readerLocked = false;
                if (cancelFn) cancelFn(reason);
                return Promise.resolve();
              },
              releaseLock: function() { readerLocked = false; }
            };
          }
        },
        arrayBuffer: function() {
          if (bodyUsed && !readerLocked) return Promise.reject(new TypeError("Body already used"));
          var r = resp.body.getReader();
          var parts = [];
          var total = 0;
          function pump() {
            return r.read().then(function(step) {
              if (step.done) {
                var merged = new Uint8Array(total);
                var off = 0;
                for (var i = 0; i < parts.length; i++) {
                  merged.set(parts[i], off);
                  off += parts[i].length;
                }
                return merged.buffer;
              }
              if (step.value) {
                var u8 = step.value instanceof Uint8Array ? step.value : new Uint8Array(step.value);
                parts.push(u8);
                total += u8.length;
              }
              return pump();
            });
          }
          return pump();
        },
        bytes: function() {
          return resp.arrayBuffer().then(function(ab) { return new Uint8Array(ab); });
        },
        text: function() {
          return resp.arrayBuffer().then(function(ab) {
            return new g.TextDecoder("utf-8").decode(ab);
          });
        },
        json: function() {
          return resp.text().then(function(txt) { return JSON.parse(txt); });
        }
      };
      return resp;
    }

    g.fetch = function(input, init) {
      var opts = init || {};
      var url = (typeof input === "string") ? input : (input && input.href ? input.href : (input && input.url ? input.url : String(input)));
      var signal = opts.signal || null;
      if (signal && signal.aborted) {
        return Promise.reject(makeAbortErr(signal));
      }
      var httpApi = $falcon && $falcon.jsapi && $falcon.jsapi.http;
      var plainHdrs = headersToPlain(opts.headers);

      if (httpApi && typeof httpApi.requestStream === "function") {
        return new Promise(function(resolveFetch, rejectFetch) {
          var chunks = [];
          var waiters = [];
          var ended = false;
          var streamErr = null;
          var headersSent = false;
          var streamHandle = null;
          var aborted = false;

          function failWaiters(err) {
            streamErr = err;
            ended = true;
            while (waiters.length > 0) waiters.shift().reject(err);
          }
          function finishWaiters() {
            ended = true;
            while (waiters.length > 0) waiters.shift().resolve({ done: true, value: undefined });
          }
          function pushChunk(ab) {
            var u8 = ab instanceof Uint8Array ? ab : new Uint8Array(ab);
            if (u8.length === 0) return;
            if (waiters.length > 0) waiters.shift().resolve({ done: false, value: u8 });
            else chunks.push(u8);
          }
          function readNext() {
            if (chunks.length > 0) return Promise.resolve({ done: false, value: chunks.shift() });
            if (streamErr) return Promise.reject(streamErr);
            if (ended) return Promise.resolve({ done: true, value: undefined });
            return new Promise(function(res, rej) { waiters.push({ resolve: res, reject: rej }); });
          }
          function cancelStream(reason) {
            if (aborted) return;
            aborted = true;
            if (streamHandle && typeof streamHandle.abort === "function") {
              streamHandle.abort();
            } else if (streamHandle && streamHandle.id && typeof httpApi.abort === "function") {
              httpApi.abort(streamHandle.id);
            }
            var err = reason || makeAbortErr(signal);
            if (!headersSent) rejectFetch(err);
            failWaiters(err);
          }
          if (signal && typeof signal.addEventListener === "function") {
            signal.addEventListener("abort", function() { cancelStream(makeAbortErr(signal)); }, { once: true });
          }

          streamHandle = httpApi.requestStream(
            {
              url: url,
              method: opts.method || "GET",
              headers: plainHdrs,
              body: opts.body,
              binary: true
            },
            {
              onHeaders: function(info) {
                if (headersSent || aborted) return;
                headersSent = true;
                var st = (info && Number(info.statusCode || info.status)) || 0;
                var hdrs = (info && info.headers) || {};
                resolveFetch(buildStreamingResponse(url, st, hdrs, readNext, cancelStream));
              },
              onChunk: function(chunk) {
                if (aborted) return;
                if (chunk) pushChunk(chunk);
              },
              onComplete: function(res) {
                if (aborted) return;
                var st = (res && Number(res.statusCode || res.status)) || 0;
                if (!headersSent) {
                  if (st > 0) {
                    headersSent = true;
                    resolveFetch(buildStreamingResponse(url, st, res && res.headers, readNext, cancelStream));
                  } else {
                    var nErr = new Error((res && (res.error || res.message)) || "Network request failed");
                    rejectFetch(nErr);
                    failWaiters(nErr);
                    return;
                  }
                }
                if (res && !res.ok && st === 0 && res.error) {
                  failWaiters(new Error(res.error));
                } else {
                  finishWaiters();
                }
              },
              onError: function(res) {
                if (aborted) return;
                var err = new Error((res && (res.error || res.message)) || "Network request failed");
                if (!headersSent) rejectFetch(err);
                failWaiters(err);
              }
            }
          );
          if (streamHandle && streamHandle.promise && typeof streamHandle.promise["catch"] === "function") {
            streamHandle.promise["catch"](function() {});
          }
        });
      }

      return httpApi.request({
        url: url,
        method: opts.method || "GET",
        headers: plainHdrs,
        body: opts.body,
        responseType: "arraybuffer"
      }).then(function(res) {
        if (signal && signal.aborted) throw makeAbortErr(signal);
        var st = (res && Number(res.statusCode)) || 0;
        var hdrs = (res && res.headers) || {};
        var ab = (res && res.data instanceof ArrayBuffer) ? res.data : null;
        if (!ab && res && typeof res.body === "string") {
          ab = new g.TextEncoder().encode(res.body).buffer;
        }
        var consumed = false;
        return buildStreamingResponse(
          url,
          st,
          hdrs,
          function() {
            if (!consumed && ab && ab.byteLength > 0) {
              consumed = true;
              return Promise.resolve({ done: false, value: new Uint8Array(ab) });
            }
            return Promise.resolve({ done: true, value: undefined });
          },
          null
        );
      });
    };
  }
  if (!g.$fs.fetch) g.$fs.fetch = g.fetch;

  if (typeof g.Audio !== "function") {
    function AudioElement(src) {
      g.EventTarget.call(this);
      this._src = src ? String(src) : "";
      this._uuid = "";
      this._paused = true;
      this._ended = false;
      this._loop = false;
      this._volume = 1;
      this._muted = false;
      this._playbackRate = 1;
      this._autoplay = false;
      this._durationSec = 0;
      this._positionSec = 0;
      this.onplay = null;
      this.onpause = null;
      this.onended = null;
      this.ontimeupdate = null;
      this.onloadedmetadata = null;
      this.onerror = null;

      var self = this;
      var sp = g.__of_require_jsapi("soundPlayer");
      if (sp && typeof sp.on === "function") {
        var dispatchEv = function(name, payload) {
          var ev = new g.CustomEvent(name, { detail: payload || {} });
          var prop = self["on" + name];
          if (typeof prop === "function") {
            try { prop.call(self, ev); } catch (e) { g.console.error("Audio handler error:", e); }
          }
          self.dispatchEvent(ev);
        };
        this._spMeta = function(id, ev) {
          if (!self._uuid || id !== self._uuid) return;
          if (ev && typeof ev.durationMs === "number") self._durationSec = ev.durationMs / 1000;
          dispatchEv("loadedmetadata", ev);
        };
        this._spTime = function(id, ev) {
          if (!self._uuid || id !== self._uuid) return;
          if (ev && typeof ev.position === "number") self._positionSec = ev.position / 1000;
          if (ev && typeof ev.durationMs === "number" && ev.durationMs > 0) self._durationSec = ev.durationMs / 1000;
          dispatchEv("timeupdate", ev);
        };
        this._spEnd = function(id, ev) {
          if (!self._uuid || id !== self._uuid) return;
          self._paused = true;
          self._ended = true;
          dispatchEv("ended", ev);
        };
        this._spErr = function(id, ev) {
          if (self._uuid && id !== self._uuid) return;
          self._paused = true;
          dispatchEv("error", ev);
        };
        sp.on("loadedmetadata", this._spMeta);
        sp.on("timeupdate", this._spTime);
        sp.on("playFinished", this._spEnd);
        sp.on("playError", this._spErr);
      }
      if (this._src && this._autoplay) {
        this.play().catch(function() {});
      }
    }
    AudioElement.prototype = Object.create(g.EventTarget.prototype);
    AudioElement.prototype.constructor = AudioElement;
    Object.defineProperties(AudioElement.prototype, {
      src: {
        get: function() { return this._src; },
        set: function(v) {
          this._src = v ? String(v) : "";
          this._durationSec = 0;
          this._positionSec = 0;
          this._ended = false;
          if (!this._paused) {
            this.pause();
          }
          this._uuid = "";
        }
      },
      currentTime: {
        get: function() {
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && this._uuid && !this._paused && typeof sp.getStatus === "function") {
            var st = sp.getStatus();
            if (st && st.uuid === this._uuid) return Number(st.positionMs || 0) / 1000;
          }
          return this._positionSec;
        },
        set: function(v) {
          var sec = Math.max(0, Number(v) || 0);
          this._positionSec = sec;
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && this._uuid && typeof sp.seek === "function") {
            sp.seek(this._uuid, Math.round(sec * 1000));
          }
        }
      },
      duration: {
        get: function() {
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && this._uuid && typeof sp.getStatus === "function") {
            var st = sp.getStatus();
            if (st && st.uuid === this._uuid && st.durationMs > 0) return st.durationMs / 1000;
          }
          return this._durationSec;
        }
      },
      paused: { get: function() { return this._paused; } },
      ended: { get: function() { return this._ended; } },
      loop: {
        get: function() { return this._loop; },
        set: function(v) {
          this._loop = !!v;
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && this._uuid && typeof sp.setLoop === "function") {
            sp.setLoop(this._uuid, this._loop);
          }
        }
      },
      volume: {
        get: function() { return this._volume; },
        set: function(v) {
          var nv = Math.max(0, Math.min(1, Number(v)));
          if (!isFinite(nv)) nv = 1;
          this._volume = nv;
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && typeof sp.setVolume === "function") {
            sp.setVolume(this._muted ? 0 : this._volume);
          }
        }
      },
      muted: {
        get: function() { return this._muted; },
        set: function(v) {
          this._muted = !!v;
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && typeof sp.setVolume === "function") {
            sp.setVolume(this._muted ? 0 : this._volume);
          }
        }
      },
      playbackRate: {
        get: function() { return this._playbackRate; },
        set: function(v) {
          var nr = Number(v);
          if (!isFinite(nr) || nr <= 0) nr = 1;
          this._playbackRate = Math.max(0.25, Math.min(4.0, nr));
          var sp = g.__of_require_jsapi("soundPlayer");
          if (sp && this._uuid && typeof sp.setRate === "function") {
            sp.setRate(this._uuid, this._playbackRate);
          }
        }
      },
      autoplay: {
        get: function() { return this._autoplay; },
        set: function(v) { this._autoplay = !!v; }
      }
    });
    AudioElement.prototype.play = function() {
      var self = this;
      var sp = g.__of_require_jsapi("soundPlayer");
      if (!sp || typeof sp.playFile !== "function") {
        return Promise.reject(new Error("soundPlayer unavailable"));
      }
      if (!self._src) {
        return Promise.reject(new Error("Audio src is empty"));
      }
      if (self._uuid && self._paused && !self._ended && typeof sp.resume === "function") {
        var st = typeof sp.getStatus === "function" ? sp.getStatus() : null;
        if (st && st.active && st.uuid === self._uuid) {
          sp.resume(self._uuid);
          self._paused = false;
          var pev = new g.CustomEvent("play");
          if (typeof self.onplay === "function") try { self.onplay(pev); } catch (_) {}
          self.dispatchEvent(pev);
          return Promise.resolve();
        }
      }
      return new Promise(function(resolve, reject) {
        var startMs = self._ended ? 0 : Math.round(self._positionSec * 1000);
        self._ended = false;
        sp.playFile({
          src: self._src,
          startPosition: startMs,
          rate: self._playbackRate,
          volume: self._muted ? 0 : self._volume,
          loop: self._loop,
          success: function(uuid) {
            self._uuid = uuid;
            self._paused = false;
            var ev = new g.CustomEvent("play");
            if (typeof self.onplay === "function") try { self.onplay(ev); } catch (_) {}
            self.dispatchEvent(ev);
            resolve();
          },
          fail: function(err) {
            self._paused = true;
            reject(new Error((err && (err.message || err.error)) || "Audio play failed"));
          }
        });
      });
    };
    AudioElement.prototype.pause = function() {
      var sp = g.__of_require_jsapi("soundPlayer");
      if (sp && this._uuid && typeof sp.pause === "function") {
        sp.pause(this._uuid);
      }
      this._paused = true;
      var ev = new g.CustomEvent("pause");
      if (typeof this.onpause === "function") try { this.onpause(ev); } catch (_) {}
      this.dispatchEvent(ev);
    };
    AudioElement.prototype.load = function() {
      var sp = g.__of_require_jsapi("soundPlayer");
      if (sp && this._uuid && typeof sp.stop === "function") {
        sp.stop(this._uuid);
      }
      this._uuid = "";
      this._paused = true;
      this._ended = false;
      this._positionSec = 0;
    };
    g.Audio = AudioElement;
  }

  g.__of_boot_app_only = async function(entryPage) {
    g.__of_boot_failed = false;
    try {
      if (!appInstance) {
        var appEntrySpec = g.__of_app_entry || "./app.js";
        await import(appEntrySpec);
        var AppCtor = $falcon.__AppClazz || FalconApp;
        if (AppCtor.meta && AppCtor.meta.styles) {
          g.__of_global_styles = AppCtor.meta.styles;
          g.__of_global_style_ver = (g.__of_global_style_ver || 1) + 1;
        }
        appInstance = new AppCtor();
        g.$app = appInstance;
        $falcon.$app = appInstance;
        try {
          var lr = appInstance.onLaunch({ page: entryPage || "" });
          if (lr && typeof lr.then === "function") lr.catch(function(e) { g.console.error("app.onLaunch async err:", e); });
        } catch (e) { g.console.error("app.onLaunch err:", e); }
      }
      return true;
    } catch (e) {
      g.__of_boot_failed = true;
      g.console.error("[OpenFalcon] Boot app_only error:", e);
      return false;
    }
  };

  g.__of_boot_app = async function(entryPage) {
    g.__of_boot_failed = false;
    g.__of_last_page_error = "";
    try {
      await g.__of_boot_app_only(entryPage || "index");
      if (!appInstance) return;
      try {
        var sr = appInstance.onShow({ page: entryPage || "index" });
        if (sr && typeof sr.then === "function") sr.catch(function(e) { g.console.error("app.onShow async err:", e); });
      } catch (e) { g.console.error("app.onShow err:", e); }
      await openPageInternal(entryPage || "index", {}, false);
    } catch (e) {
      g.__of_boot_failed = true;
      g.console.error("[OpenFalcon] Boot app error:", e);
    }
  };

  g.__of_mount_guard_page = function(titleText, detailText, btnLabel) {
    try {
      var rootWrap = g.document.createElement("div");
      if (typeof g.__of_register_root === "function") g.__of_register_root(rootWrap);
      rootWrap.style.width = "100%";
      rootWrap.style.height = "100%";
      rootWrap.style.backgroundColor = "#000000";
      rootWrap.style.justifyContent = "center";
      rootWrap.style.alignItems = "center";
      rootWrap.style.paddingLeft = "24px";
      rootWrap.style.paddingRight = "24px";

      var card = g.document.createElement("div");
      card.style.backgroundColor = "#141418";
      card.style.borderWidth = "1px";
      card.style.borderColor = "#383842";
      card.style.borderRadius = "14px";
      card.style.paddingTop = "12px";
      card.style.paddingBottom = "12px";
      card.style.paddingLeft = "22px";
      card.style.paddingRight = "22px";
      card.style.alignItems = "center";
      card.style.maxWidth = "560px";

      var titleEl = g.document.createElement("text");
      titleEl.style.fontSize = "19px";
      titleEl.style.fontWeight = "bold";
      titleEl.style.color = "#ff9f0a";
      titleEl.style.textAlign = "center";
      titleEl.style.maxLines = "1";
      titleEl.textContent = String(titleText || "无法运行此应用");

      var subEl = g.document.createElement("text");
      subEl.style.fontSize = "14px";
      subEl.style.color = "#d1d1d6";
      subEl.style.textAlign = "center";
      subEl.style.maxLines = "3";
      subEl.style.marginTop = "6px";
      subEl.textContent = String(detailText || "");

      var btn = g.document.createElement("div");
      btn.style.marginTop = "10px";
      btn.style.paddingTop = "6px";
      btn.style.paddingBottom = "6px";
      btn.style.paddingLeft = "22px";
      btn.style.paddingRight = "22px";
      btn.style.borderRadius = "14px";
      btn.style.backgroundColor = "#2c2c34";
      btn.style.borderWidth = "1px";
      btn.style.borderColor = "#52525e";
      btn.style.alignItems = "center";
      btn.style.justifyContent = "center";
      btn.addEventListener("click", function() {
        __of_exit_app();
      });

      var btnTxt = g.document.createElement("text");
      btnTxt.style.fontSize = "14px";
      btnTxt.style.fontWeight = "bold";
      btnTxt.style.color = "#f5f5f7";
      btnTxt.style.textAlign = "center";
      btnTxt.textContent = String(btnLabel || "返回桌面");

      btn.appendChild(btnTxt);
      card.appendChild(titleEl);
      if (detailText) card.appendChild(subEl);
      card.appendChild(btn);
      rootWrap.appendChild(card);

      while (pageStack.length > 0) {
        teardownPageInstance(pageStack.pop());
      }
      var guardPage = new FalconPage();
      guardPage.pageName = "__guard__";
      guardPage._rootContainer = rootWrap;
      pageStack.push(guardPage);
      __of_set_active_root(rootWrap._nid, "__guard__");
      return true;
    } catch (e) {
      g.console.error("[OpenFalcon] Guard page mount error:", e);
      return false;
    }
  };

  g.__of_services = Object.create(null);

  g.__of_start_service = async function(serviceKey, serviceName, opts) {
    try {
      await g.__of_boot_app_only("");
      var existing = g.__of_services[serviceKey];
      if (existing) {
        rtState.serviceCallDepth++;
        try {
          if (typeof existing.onNewOptions === "function") existing.onNewOptions(opts || {});
        } catch (e) {
          g.console.error("service.onNewOptions err:", e);
        } finally {
          if (rtState.serviceCallDepth > 0) rtState.serviceCallDepth--;
        }
        if (typeof __of_service_ready === "function") __of_service_ready(serviceKey);
        return true;
      }
      var svcBaseDir = g.__of_entry_base_dir || "./";
      var mod = null;
      if (svcBaseDir !== "./") {
        try { mod = await import(svcBaseDir + "services/" + serviceName + ".js"); } catch (_) { mod = null; }
      }
      if (!mod) {
        mod = await import("./services/" + serviceName + ".js");
      }
      var Def = mod && (mod.default || mod);
      var svc = null;
      var createPromise = null;
      rtState.serviceCallDepth++;
      try {
        if (typeof Def === "function") {
          svc = new Def();
        } else if (Def && typeof Def === "object") {
          svc = new FalconService();
          Object.assign(svc, Def);
        } else {
          svc = new FalconService();
        }
        var svcProtoKeys = [
          "sendMessage", "sendDLinkMessage", "sendCommand", "sendDLinkCommand",
          "hasConnection", "hasProvider", "isProviderLinked", "hasLinked",
          "addProvider", "setProvider", "linkProvider",
          "removeProvider", "unlinkProvider", "disconnectProvider", "unlinkDLink",
          "$persistent", "persistent", "$attachApp", "attachApp", "$detachApp", "detachApp",
          "setTimeout", "setInterval", "clearTimeout", "clearInterval",
          "finish"
        ];
        for (var spi = 0; spi < svcProtoKeys.length; spi++) {
          var spk = svcProtoKeys[spi];
          if (typeof svc[spk] !== "function") svc[spk] = FalconService.prototype[spk];
        }
        svc._serviceKey = serviceKey;
        svc._serviceName = serviceName;
        g.__of_services[serviceKey] = svc;
        if (svc._persistent && typeof __of_service_set_persistent === "function") {
          __of_service_set_persistent(serviceKey, true);
        }
        try {
          if (typeof svc.onCreate === "function") {
            var cr = svc.onCreate(opts || {});
            if (cr && typeof cr.then === "function") createPromise = cr;
          }
        } catch (e) { g.console.error("service.onCreate err:", e); }
      } finally {
        if (rtState.serviceCallDepth > 0) rtState.serviceCallDepth--;
      }
      if (createPromise) {
        try { await createPromise; }
        catch (e) { g.console.error("service.onCreate async err:", e); }
      }
      if (svc && svc._persistent && typeof __of_service_set_persistent === "function") {
        __of_service_set_persistent(serviceKey, true);
      }
      if (typeof __of_service_ready === "function") __of_service_ready(serviceKey);
      return true;
    } catch (e) {
      g.console.error("[OpenFalcon] Start service error (" + serviceKey + "):", e);
      return false;
    }
  };

  g.__of_dispatch_service_command = function(serviceKey, reqId, action, paramsJson) {
    var svc = g.__of_services && g.__of_services[serviceKey];
    var reply = function(a, b) {
      var code = 0;
      var result = a;
      if (arguments.length >= 2) {
        code = Number(a) || 0;
        result = b;
      }
      var s = "";
      if (result !== undefined) {
        try { s = JSON.stringify(result); }
        catch (_) { s = JSON.stringify(String(result)); }
      }
      if (typeof __of_service_command_reply === "function") {
        __of_service_command_reply(reqId, code, s);
      }
    };
    if (!svc || typeof svc.onCommand !== "function") {
      reply(2, undefined);
      return;
    }
    var params = {};
    if (typeof paramsJson === "string" && paramsJson.length > 0) {
      try {
        var parsed = JSON.parse(paramsJson);
        if (parsed !== undefined && parsed !== null) params = parsed;
      } catch (_) {
        params = paramsJson;
      }
    }
    rtState.serviceCallDepth++;
    try {
      svc.onCommand(action, params, reply);
    } catch (e) {
      g.console.error("service.onCommand err:", e);
      reply(-1, undefined);
    } finally {
      if (rtState.serviceCallDepth > 0) rtState.serviceCallDepth--;
    }
  };

  g.__of_dispatch_service_link = function(serviceKey, connected) {
    var svc = g.__of_services && g.__of_services[serviceKey];
    if (!svc) return;
    rtState.serviceCallDepth++;
    try {
      if (connected && typeof svc.onConnected === "function") svc.onConnected();
      else if (!connected && typeof svc.onDisconnected === "function") svc.onDisconnected();
    } catch (e) {
      g.console.error("service link cb err:", e);
    } finally {
      if (rtState.serviceCallDepth > 0) rtState.serviceCallDepth--;
    }
  };

  g.__of_stop_all_services = function() {
    if (!g.__of_services) return;
    var keys = Object.keys(g.__of_services);
    for (var i = 0; i < keys.length; i++) {
      var s = g.__of_services[keys[i]];
      delete g.__of_services[keys[i]];
      try {
        if (s && typeof s.onDestroy === "function") s.onDestroy();
      } catch (_) {}
    }
  };

  g.__of_handle_back = function() {
    var top = pageStack.length ? pageStack[pageStack.length - 1] : null;
    if (top) {
      if (top.$npage) {
        if (typeof top.$npage.emit === "function" && top.$npage.emit("backpressed") === true) return true;
        if (top.$npage._supportBack === false) return true;
      }
      if (typeof top.onBackPress === "function" && top.onBackPress() === true) return true;
      var vmBack = resolveVmHook(top.$vm, "onBackPress");
      if (vmBack && vmBack.call(top.$vm) === true) return true;
      if (top.$vm && typeof top.$vm.back === "function" && pageStack.length > 1) {
        top.$vm.back();
        return true;
      }
    }
    if (pageStack.length > 1) {
      $falcon.finish();
      return true;
    }
    return false;
  };

  g.__of_notify_visibility = function(visible) {
    var top = pageStack.length ? pageStack[pageStack.length - 1] : null;
    if (visible) {
      try { if (appInstance) appInstance.onShow({}); } catch (_) {}
      callPageShow(top);
      $falcon.trigger("appShow", {});
    } else {
      callPageHide(top);
      try { if (appInstance) appInstance.onHide(); } catch (_) {}
      $falcon.trigger("appHide", {});
    }
  };

  if (typeof g.__of_attach_audit_proto === "function") {
    g.__of_attach_audit_proto($falcon, "$falcon");
    g.__of_attach_audit_proto($falcon.env, "$falcon.env");
    g.__of_attach_audit_proto(domModuleApi, "$dom");
    g.__of_attach_audit_proto(storageApi, "storage");
  }

  // Live Vue 2 instance & DOM introspection helpers for /dumpVue and /eval
  g.__of_get_node = function(nid) {
    return (g.__of_node_registry && g.__of_node_registry[Number(nid)]) || null;
  };
  g.__of_top_page = function() {
    return pageStack.length ? pageStack[pageStack.length - 1] : null;
  };
  g.__of_top_vm = function() {
    var p = g.__of_top_page();
    return (p && p.$vm) || null;
  };
  g.__of_all_vms = function() {
    var out = [];
    function walk(vm) {
      if (!vm) return;
      out.push(vm);
      var ch = vm.$children || [];
      for (var i = 0; i < ch.length; i++) walk(ch[i]);
    }
    for (var i = 0; i < pageStack.length; i++) {
      if (pageStack[i] && pageStack[i].$vm) walk(pageStack[i].$vm);
    }
    return out;
  };
  g.__of_vm = function(uidOrName) {
    var all = g.__of_all_vms();
    for (var i = 0; i < all.length; i++) {
      var vm = all[i];
      if (vm._uid === uidOrName || String(vm._uid) === String(uidOrName)) return vm;
      var nm = vm.$options && (vm.$options.name || vm.$options._componentTag);
      if (nm && nm === uidOrName) return vm;
    }
    return null;
  };

  function safePreviewValue(val, depth, seen) {
    if (val === null || val === undefined) return val;
    var t = typeof val;
    if (t === "boolean" || t === "number") {
      return (t === "number" && !isFinite(val)) ? String(val) : val;
    }
    if (t === "string") {
      return val.length > 160 ? (val.slice(0, 160) + "...(" + val.length + " chars)") : val;
    }
    if (t === "function") {
      return "[Function " + (val.name || "anonymous") + "]";
    }
    if (t !== "object") return String(val);
    if (val._isVue) return "[VueVM uid=" + val._uid + "]";
    if (typeof val._nid === "number") return "[DomNode <" + (val.localName || "node") + "> nid=" + val._nid + "]";
    if (depth <= 0) {
      return Array.isArray(val) ? ("[Array(" + val.length + ")]") : "[Object]";
    }
    if (seen.indexOf(val) >= 0) return "[Circular]";
    seen.push(val);
    if (Array.isArray(val)) {
      var arrOut = [];
      var lim = Math.min(val.length, 20);
      for (var i = 0; i < lim; i++) {
        arrOut.push(safePreviewValue(val[i], depth - 1, seen));
      }
      if (val.length > lim) arrOut.push("...+" + (val.length - lim) + " more");
      seen.pop();
      return arrOut;
    }
    var objOut = {};
    var keys = Object.keys(val);
    var klim = Math.min(keys.length, 40);
    for (var k = 0; k < klim; k++) {
      var key = keys[k];
      if (key === "__ob__" || key === "_watchers") continue;
      try {
        objOut[key] = safePreviewValue(val[key], depth - 1, seen);
      } catch (e) {
        objOut[key] = "[GetterError: " + (e && e.message ? e.message : String(e)) + "]";
      }
    }
    if (keys.length > klim) objOut.__truncatedKeys = keys.length - klim;
    seen.pop();
    return objOut;
  }

  function serializeVmNode(vm, maxDepth, curDepth) {
    if (!vm || curDepth > maxDepth) return null;
    var opts = vm.$options || {};
    var name = opts.name || opts._componentTag ||
               (vm.$vnode && vm.$vnode.tag) ||
               (opts.$isRootPageComp ? "PageRoot" : "AnonymousComponent");
    var el = vm.$el;
    var elInfo = null;
    if (el && typeof el._nid === "number") {
      elInfo = {
        nid: el._nid,
        tag: el.localName || el.tagName,
        className: el._rawClass || "",
        listeners: el._listeners ? Object.keys(el._listeners) : []
      };
    }
    var dataSnap = {};
    if (vm._data && typeof vm._data === "object") {
      dataSnap = safePreviewValue(vm._data, 2, []);
    }
    var propsSnap = {};
    if (vm._props && typeof vm._props === "object") {
      propsSnap = safePreviewValue(vm._props, 2, []);
    }
    var computedSnap = {};
    if (vm._computedWatchers && typeof vm._computedWatchers === "object") {
      var ckeys = Object.keys(vm._computedWatchers);
      for (var i = 0; i < ckeys.length && i < 32; i++) {
        var ck = ckeys[i];
        try {
          computedSnap[ck] = safePreviewValue(vm[ck], 2, []);
        } catch (e) {
          computedSnap[ck] = "[Error: " + (e && e.message ? e.message : String(e)) + "]";
        }
      }
    }
    var methodsList = opts.methods ? Object.keys(opts.methods) : [];
    var styleClasses = opts.style ? Object.keys(opts.style) : [];
    var refsSnap = {};
    if (vm.$refs && typeof vm.$refs === "object") {
      var rkeys = Object.keys(vm.$refs);
      for (var r = 0; r < rkeys.length; r++) {
        var rk = rkeys[r];
        var rv = vm.$refs[rk];
        refsSnap[rk] = safePreviewValue(rv, 1, []);
      }
    }
    var childrenOut = [];
    var ch = vm.$children || [];
    for (var c = 0; c < ch.length; c++) {
      var childSnap = serializeVmNode(ch[c], maxDepth, curDepth + 1);
      if (childSnap) childrenOut.push(childSnap);
    }
    return {
      uid: vm._uid,
      name: name,
      el: elInfo,
      props: propsSnap,
      data: dataSnap,
      computed: computedSnap,
      methods: methodsList,
      refs: refsSnap,
      styleClassCount: styleClasses.length,
      children: childrenOut
    };
  }

  function collectInteractiveDomListeners(rootEl, outArr) {
    if (!rootEl || outArr.length >= 200) return;
    var ls = rootEl._listeners ? Object.keys(rootEl._listeners) : [];
    if (ls.length > 0) {
      outArr.push({
        nid: rootEl._nid,
        tag: rootEl.localName || rootEl.tagName,
        className: rootEl._rawClass || "",
        events: ls,
        text: (rootEl._text || "").slice(0, 40)
      });
    }
    var ch = rootEl.childNodes || [];
    for (var i = 0; i < ch.length; i++) {
      collectInteractiveDomListeners(ch[i], outArr);
    }
  }

  g.__of_dump_vue_tree = function(maxDepth) {
    var md = (typeof maxDepth === "number" && maxDepth > 0) ? maxDepth : 12;
    var pagesOut = [];
    for (var i = 0; i < pageStack.length; i++) {
      var p = pageStack[i];
      if (!p) continue;
      var listeners = [];
      if (p._rootContainer) collectInteractiveDomListeners(p._rootContainer, listeners);
      pagesOut.push({
        pageId: p.$pageId,
        pageName: p.pageName || p.$pageName || "",
        isTop: i === pageStack.length - 1,
        options: safePreviewValue(p.options || {}, 2, []),
        rootVm: p.$vm ? serializeVmNode(p.$vm, md, 0) : null,
        interactiveNodes: listeners
      });
    }
    var servicesOut = Object.keys(g.__of_services || {});
    return JSON.stringify({
      ret: 0,
      code: 0,
      app: g.$appid || "",
      theme: $falcon.theme || "",
      pageCount: pagesOut.length,
      activeServices: servicesOut,
      pages: pagesOut
    });
  };
})(globalThis);
)JS";

} // namespace openfalcon
