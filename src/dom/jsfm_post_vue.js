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
