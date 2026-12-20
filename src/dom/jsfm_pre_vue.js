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
    var baseKey = rawCls ? (g.__of_global_style_ver + "|" + el._styleMapSig + "|" + rawCls) : "";
    var cacheKey = "";
    if (!el._hasInlineStyle) {
      cacheKey = baseKey;
      if (__of_apply_cached_style(el._nid, cacheKey)) {
        return;
      }
    } else if (typeof __of_apply_inline_style === "function" &&
               (!el._inlineStyle.animationName || el._inlineStyle.animationName === "none")) {
      if (baseKey === "" || (el._cachedBaseKey === baseKey && !el._hasClassKeyframes)) {
        if (__of_apply_inline_style(el._nid, baseKey, el._inlineStyle)) {
          return;
        }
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
    var classAnimName = merged.animationName;
    var hasClassKf = !!(classAnimName && classAnimName !== "none");
    var baseOnly = null;
    if (el._hasInlineStyle && baseKey && !hasClassKf) {
      baseOnly = Object.assign({}, merged);
    }
    var animName = classAnimName || (el._hasInlineStyle && el._inlineStyle.animationName);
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
      if (baseOnly) {
        el._cachedBaseKey = baseKey;
        el._hasClassKeyframes = false;
        __of_apply_style_Batch(el._nid, merged, cacheKey, baseKey, baseOnly);
        return;
      }
      el._hasClassKeyframes = hasClassKf;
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
