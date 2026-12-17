// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";

function computeSettingsMetrics(rtInfo) {
  const scrW = Number(rtInfo && rtInfo.screenWidth) || 960;
  const scrH = Number(rtInfo && rtInfo.screenHeight) || 266;
  const ultraCompact = scrH < 210;
  const compact = ultraCompact || scrH < 260 || scrW < 840;
  if (ultraCompact) {
    return {
      ultraCompact: true,
      compact: true,
      rootStyle: { paddingTop: "4px", paddingBottom: "4px", paddingLeft: "8px", paddingRight: "8px" },
      railStyle: {
        width: "104px",
        borderRadius: "14px",
        paddingTop: "4px",
        paddingBottom: "4px",
        paddingLeft: "5px",
        paddingRight: "5px",
        marginRight: "8px"
      },
      railBtnStyle: { height: "24px", borderRadius: "9px", paddingLeft: "8px", marginBottom: "2px", flexShrink: "0" },
      railTxtStyle: { fontSize: "11px" },
      backBtnStyle: { height: "26px", borderRadius: "9px", marginTop: "2px", flexShrink: "0" },
      backTxtStyle: { fontSize: "11px" },
      cardStyle: { borderRadius: "14px", paddingTop: "7px", paddingBottom: "7px", paddingLeft: "10px", paddingRight: "10px", marginBottom: "5px" },
      colTextStyle: { marginRight: "6px" },
      titleStyle: { fontSize: "13px" },
      subStyle: { fontSize: "11px", marginTop: "1px" },
      btnRowStyle: { flexWrap: "wrap", alignItems: "center" },
      chipStyle: { height: "26px", paddingLeft: "8px", paddingRight: "8px", borderRadius: "9px", marginLeft: "4px", marginTop: "2px", marginBottom: "2px" },
      chipTxtStyle: { fontSize: "11px" }
    };
  }
  if (compact) {
    return {
      ultraCompact: false,
      compact: true,
      rootStyle: {},
      railStyle: { width: "114px", marginRight: "8px" },
      railBtnStyle: { height: "31px", paddingLeft: "9px", marginBottom: "3px" },
      railTxtStyle: { fontSize: "12px" },
      backBtnStyle: { height: "32px" },
      backTxtStyle: { fontSize: "12px" },
      cardStyle: { paddingTop: "9px", paddingBottom: "9px", paddingLeft: "12px", paddingRight: "12px", marginBottom: "7px" },
      colTextStyle: {},
      titleStyle: { fontSize: "14px" },
      subStyle: { fontSize: "11px" },
      btnRowStyle: { flexWrap: "wrap" },
      chipStyle: { height: "30px", paddingLeft: "9px", paddingRight: "9px", marginLeft: "5px", marginTop: "2px", marginBottom: "2px" },
      chipTxtStyle: { fontSize: "12px" }
    };
  }
  return {
    ultraCompact: false,
    compact: false,
    rootStyle: {},
    railStyle: {},
    railBtnStyle: {},
    railTxtStyle: {},
    backBtnStyle: {},
    backTxtStyle: {},
    cardStyle: {},
    colTextStyle: {},
    titleStyle: {},
    subStyle: {},
    btnRowStyle: {},
    chipStyle: {},
    chipTxtStyle: {}
  };
}

export default {
  name: "OpenFalconSettings",
  data() {
    return {
      activeTab: "display",
      rtInfo: ofMod.getRuntimeInfo ? ofMod.getRuntimeInfo() : {},
      snap: {
        battery: { level: 100, charging: false },
        wifi: { enabled: true, connected: false, ssid: "", ip: "" },
        bluetooth: { supported: false, enabled: false, connected: false, deviceName: "", deviceMac: "" },
        audioRoute: { kind: "speaker", deviceName: "扬声器", btConnected: false, manualSpeakerOverride: false },
        volume: 65,
        brightness: 80,
        gripHand: "right",
        supportsLeftHandMode: true,
        gripRightRotates180: false,
        screenRotation: 0,
        stockSidecarAvailable: true,
        guardrailMode: "enforce",
        guardrailInterceptCount: 0,
        guardrailWarnCount: 0,
        shellMode: "openfalcon",
        stockShellAvailable: true,
        touchMode: "auto",
        effectiveTouchProfile: "standard"
      },
      shellConfig: {
        shellMode: "openfalcon",
        stockShellAvailable: false,
        selectedHomeAppId: "openpen-home",
        selectedHomeAppName: "OpenFalcon 桌面",
        selectedSysUiAppId: "openfalcon-sysui",
        selectedSysUiAppName: "控制与通知中心",
        launchers: [],
        sysuis: []
      },
      visApps: [],
      guardPolicy: {
        globalMode: "enforce",
        thirdPartyPreferEngine: "stock",
        stockSidecarAvailable: true,
        protectInputGrab: true,
        protectSystemFs: true,
        protectCoreDaemons: true,
        protectDisplayHijack: true,
        stats: { blockedCount: 0, sanitizedCount: 0, warnedCount: 0, reapedGrabCount: 0 },
        recentEvents: []
      },
      showAllGuardApps: false,
      desktopPage: 0,
      guardPage: 0,
      pageSize: 12,
      pollTimer: 0
    };
  },
  onLoad(query) {
    this.applyTabQuery(query);
  },
  onNewOptions(query) {
    this.applyTabQuery(query);
  },
  mounted() {
    this._visAppsDirty = true;
    this._guardDirty = true;
    this.reload();
    this.pollTimer = setInterval(() => this.reloadSnapshotOnly(), 2500);
  },
  beforeDestroy() {
    if (this.pollTimer) {
      clearInterval(this.pollTimer);
      this.pollTimer = 0;
    }
  },
  methods: {
    applyTabQuery(query) {
      if (query && query.tab) {
        if (query.tab === "display" || query.tab === "net" || query.tab === "desktop" || query.tab === "guard" || query.tab === "about") {
          this.activeTab = query.tab;
        }
      }
    },
    onShow() {
      this._visAppsDirty = true;
      this._guardDirty = true;
      this.reload();
      if (!this.pollTimer) {
        this.pollTimer = setInterval(() => this.reloadSnapshotOnly(), 2500);
      }
    },
    onHide() {
      if (this.pollTimer) {
        clearInterval(this.pollTimer);
        this.pollTimer = 0;
      }
    },
    ensureAppsLoaded(force) {
      if (!force && !this._visAppsDirty && this.visApps.length > 0) return;
      try {
        const list = ofMod.listAppsWithVisibility ? ofMod.listAppsWithVisibility() : [];
        this.visApps = Array.isArray(list) ? list : [];
        this._visAppsDirty = false;
      } catch (_) {
        this.visApps = [];
      }
    },
    ensureGuardLoaded(force) {
      if (!force && !this._guardDirty) return;
      try {
        if (ofMod.getGuardrailPolicy) {
          const gp = ofMod.getGuardrailPolicy();
          if (gp) {
            this.guardPolicy = gp;
            this._guardDirty = false;
          }
        }
      } catch (_) {}
    },
    reload() {
      this.reloadSnapshotOnly();
      try {
        const sc = ofMod.getShellConfig ? ofMod.getShellConfig() : null;
        if (sc) this.shellConfig = sc;
      } catch (_) {}
      if (this.activeTab === "desktop" || this.activeTab === "guard") {
        this.ensureAppsLoaded(true);
      }
      if (this.activeTab === "guard") {
        this.ensureGuardLoaded(true);
      }
    },
    reloadSnapshotOnly() {
      try {
        const s = ofMod.getSystemSnapshot();
        if (s) this.snap = s;
      } catch (_) {}
      if (this.activeTab === "guard" && ofMod.getGuardrailPolicy) {
        try {
          const gp = ofMod.getGuardrailPolicy();
          if (gp) {
            this.guardPolicy = gp;
            this._guardDirty = false;
          }
        } catch (_) {}
      }
    },
    selectTab(k) {
      this.activeTab = k;
      if (k === "desktop") {
        this.desktopPage = 0;
        this.ensureAppsLoaded(false);
      } else if (k === "guard") {
        this.guardPage = 0;
        this.ensureAppsLoaded(false);
        this.ensureGuardLoaded(false);
      }
    },
    goBack() {
      $falcon.finish();
    },
    openStockSettingsPage(page) {
      if (ofMod.openStockSettings) {
        ofMod.openStockSettings(page || "index");
      }
    },
    setVol(pct) {
      this.snap.volume = ofMod.setVolume(Math.max(0, Math.min(100, pct)));
    },
    setBright(pct) {
      this.snap.brightness = ofMod.setBrightness(Math.max(5, Math.min(100, pct)));
    },
    setGrip(hand) {
      ofMod.setGripHand(hand);
      this.reloadSnapshotOnly();
      const rot = (this.snap && this.snap.screenRotation) || 0;
      $falcon.toast(
        (hand === "right" ? "已切至右手握持" : "已切至左手握持") +
        (rot === 180 ? " (翻转 180°)" : "")
      );
    },
    setTouchMode(mode) {
      if (!ofMod.setTouchMode) return;
      ofMod.setTouchMode(mode);
      this.reloadSnapshotOnly();
      $falcon.toast(
        mode === "standard"
          ? "已设为日常防误触模式"
          : (mode === "game" ? "已设为全局高灵敏触控" : "已设为自动触控 (游戏灵敏 / 日常防误触)")
      );
    },
    setGlobalGuardMode(mode) {
      if (!ofMod.setGuardrailPolicy) return;
      const gp = ofMod.setGuardrailPolicy({ globalMode: mode });
      if (gp) this.guardPolicy = gp;
      this.reloadSnapshotOnly();
      $falcon.toast(
        mode === "off"
          ? "⚠ 已关闭全局护栏：请谨慎运行未知来源应用"
          : (mode === "warn" ? "护栏已设为仅告警模式" : "护栏已设为严格拦截模式")
      );
    },
    setDefault3pEngine(engine) {
      if (!ofMod.setGuardrailPolicy) return;
      const gp = ofMod.setGuardrailPolicy({ thirdPartyPreferEngine: engine });
      if (gp) this.guardPolicy = gp;
      this.reload();
      $falcon.toast(engine === "stock" ? "第三方应用默认: 原厂 Sidecar 优先" : "第三方应用默认: OpenFalcon 原生优先");
    },
    toggleGuardCategory(key) {
      if (!ofMod.setGuardrailPolicy) return;
      const cur = !!(this.guardPolicy && this.guardPolicy[key]);
      const patch = {};
      patch[key] = !cur;
      const gp = ofMod.setGuardrailPolicy(patch);
      if (gp) this.guardPolicy = gp;
    },
    reapInputGrabsNow() {
      if (!ofMod.reapInputGrabs) return;
      const r = ofMod.reapInputGrabs();
      const cnt = (r && r.reaped) ? r.reaped : 0;
      this.reload();
      $falcon.toast(cnt > 0 ? ("已清理 " + cnt + " 个按键抢占进程") : "未发现按键抢占进程");
    },
    clearGuardEventsNow() {
      if (ofMod.clearGuardrailEvents) ofMod.clearGuardrailEvents();
      this.reload();
      $falcon.toast("已清空护栏拦截记录");
    },
    cycleAppEngine(app) {
      if (!app || !ofMod.setAppRuntimePolicy) return;
      const order = ["auto", "openfalcon", "stock"];
      const availStock = !!(this.guardPolicy && this.guardPolicy.stockSidecarAvailable);
      const cur = app.enginePolicy || "auto";
      let idx = order.indexOf(cur);
      let next = order[(idx + 1) % order.length];
      if (!availStock && next === "stock") next = "auto";
      const res = ofMod.setAppRuntimePolicy(app.appid, { engine: next });
      if (res && typeof res === "object") {
        app.enginePolicy = res.engine || next;
        if (res.effectiveEngine) app.effectiveEngine = res.effectiveEngine;
      } else {
        app.enginePolicy = next;
      }
      this._visAppsDirty = true;
    },
    cycleAppGuardrail(app) {
      if (!app || !ofMod.setAppRuntimePolicy) return;
      const order = ["inherit", "enforce", "warn", "off"];
      const cur = app.guardrailPolicy || "inherit";
      let idx = order.indexOf(cur);
      const next = order[(idx + 1) % order.length];
      const res = ofMod.setAppRuntimePolicy(app.appid, { guardrail: next });
      if (res && typeof res === "object") {
        app.guardrailPolicy = res.guardrail || next;
        if (res.effectiveGuardrail) app.effectiveGuardrail = res.effectiveGuardrail;
      } else {
        app.guardrailPolicy = next;
      }
      this._visAppsDirty = true;
    },
    toggleSpeakerOverride() {
      const next = !(this.snap.audioRoute && this.snap.audioRoute.manualSpeakerOverride);
      ofMod.setManualSpeakerOverride(next);
      this.reloadSnapshotOnly();
      $falcon.toast(next ? "已强制切至本机扬声器" : "已恢复蓝牙优先路由");
    },
    toggleWifi() {
      const next = !(this.snap.wifi && this.snap.wifi.enabled);
      ofMod.setWifiEnabled(next);
      this.reloadSnapshotOnly();
    },
    toggleBt() {
      const next = !(this.snap.bluetooth && this.snap.bluetooth.enabled);
      ofMod.setBluetoothEnabled(next);
      this.reloadSnapshotOnly();
    },
    sendTestNotification() {
      ofMod.postNotification({
        appName: "系统测试",
        tag: "test_pill",
        title: "OpenFalcon 通知测试",
        body: "顶部悬浮提示与控制栏通知中心联动正常",
        priority: 2
      });
      $falcon.toast("已发送顶部通知横幅");
    },
    switchShell(mode) {
      ofMod.setShellMode(mode);
    },
    selectLauncher(appid) {
      if (!appid || !ofMod.selectHomeApp) return;
      const activateNow = !(this.snap && this.snap.shellMode === "stock");
      ofMod.selectHomeApp(appid, { activateNow: activateNow });
      setTimeout(() => this.reload(), 120);
      $falcon.toast("已选择桌面: " + appid);
    },
    selectSysUi(appid) {
      if (!appid || !ofMod.selectSysUiApp) return;
      ofMod.selectSysUiApp(appid);
      setTimeout(() => this.reload(), 120);
      $falcon.toast("已选择控制中心: " + appid);
    },
    restoreStockRuntime() {
      const r = ofMod.switchToStockRuntime();
      $falcon.toast(r && r.ok ? "正在切回原厂系统..." : "未检测到 of-agent，当前以模拟模式运行");
    },
    hideAllOfOnStock() {
      ofMod.hideOpenFalconOnlyOnStock();
      this.reload();
      $falcon.toast("已在原厂桌面隐藏所有 OpenFalcon 专属应用");
    },
    toggleVis(app, side) {
      if (side === "stock") {
        if (app.lockedOnStock) {
          $falcon.toast("OpenFalcon Hub 在原厂桌面保持显示");
          return;
        }
        if (!app.canToggleStock) {
          $falcon.toast("该系统应用暂不支持从原厂隐藏");
          return;
        }
        const nextStock = !app.showOnStock;
        if (ofMod.setAppVisibility(app.appid, { showOnStock: nextStock })) {
          app.showOnStock = nextStock;
        }
      } else {
        const nextOf = !app.showOnOpenFalcon;
        if (ofMod.setAppVisibility(app.appid, { showOnOpenFalcon: nextOf })) {
          app.showOnOpenFalcon = nextOf;
        }
      }
      this._visAppsDirty = true;
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#08090d",
      flexDirection: "row",
      paddingTop: "8px",
      paddingBottom: "8px",
      paddingLeft: "10px",
      paddingRight: "10px"
    },
    rail: {
      width: "122px",
      flexShrink: "0",
      backgroundColor: "#14161d",
      borderRadius: "20px",
      paddingTop: "8px",
      paddingBottom: "8px",
      paddingLeft: "6px",
      paddingRight: "6px",
      flexDirection: "column",
      justifyContent: "space-between",
      marginRight: "10px"
    },
    railItems: {
      flexDirection: "column"
    },
    railBtn: {
      height: "34px",
      borderRadius: "12px",
      justifyContent: "center",
      paddingLeft: "10px",
      marginBottom: "3px",
      backgroundColor: "transparent",
      "opacity:active": "0.75"
    },
    railBtnActive: {
      height: "34px",
      borderRadius: "12px",
      justifyContent: "center",
      paddingLeft: "10px",
      marginBottom: "3px",
      backgroundColor: "#0a84ff",
      "opacity:active": "0.8"
    },
    railTxt: {
      fontSize: "13px",
      color: "#8e95a8",
      maxLines: "1"
    },
    railTxtActive: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#ffffff",
      maxLines: "1"
    },
    backBtn: {
      height: "36px",
      borderRadius: "12px",
      backgroundColor: "#222632",
      alignItems: "center",
      justifyContent: "center",
      "opacity:active": "0.75"
    },
    backTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#e6ebf5"
    },
    pane: {
      flex: "1",
      height: "100%"
    },
    card: {
      borderRadius: "18px",
      backgroundColor: "#1c1e26",
      paddingTop: "11px",
      paddingBottom: "11px",
      paddingLeft: "14px",
      paddingRight: "14px",
      marginBottom: "8px",
      flexDirection: "column"
    },
    rowBetween: {
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    colText: {
      flex: "1",
      flexDirection: "column",
      marginRight: "8px"
    },
    title: {
      fontSize: "15px",
      fontWeight: "bold",
      color: "#f2f4f8",
      maxLines: "1"
    },
    sub: {
      fontSize: "12px",
      color: "#8e95a8",
      maxLines: "2",
      marginTop: "2px"
    },
    btnRow: {
      flexDirection: "row",
      alignItems: "center"
    },
    chip: {
      height: "32px",
      paddingLeft: "11px",
      paddingRight: "11px",
      borderRadius: "12px",
      backgroundColor: "#282b36",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "6px",
      "opacity:active": "0.75"
    },
    chipActive: {
      height: "32px",
      paddingLeft: "11px",
      paddingRight: "11px",
      borderRadius: "12px",
      backgroundColor: "#0a84ff",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "6px",
      "opacity:active": "0.75"
    },
    chipWarn: {
      height: "32px",
      paddingLeft: "11px",
      paddingRight: "11px",
      borderRadius: "12px",
      backgroundColor: "#3d1e23",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "6px",
      "opacity:active": "0.75"
    },
    chipTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#dce3f2"
    },
    chipTxtDark: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffffff"
    },
    chipTxtWarn: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ff9d96"
    }
  },
  render(h) {
    const m = computeSettingsMetrics(this.rtInfo);
    const s = this.snap || {};
    const wifiObj = s.wifi || {};
    const btObj = s.bluetooth || {};
    const route = s.audioRoute || {};

    const railTabs = [
      { k: "display", label: "显示声音" },
      { k: "net", label: "连接与通知" },
      { k: "desktop", label: "桌面与显隐" },
      { k: "guard", label: "护栏与兼容" },
      { k: "about", label: "关于系统" }
    ];
    const mkChipStyle = (extra) => (extra ? Object.assign({}, m.chipStyle, extra) : m.chipStyle);

    const contentCards = [];
    if (this.activeTab === "display") {
      contentCards.push(
        h("div", { key: "bright", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["屏幕亮度 · " + (s.brightness || 0) + "%"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, ["全局背光与护眼调节"])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              ...[20, 50, 80, 100].map((v) =>
                h("div", {
                  staticClass: [Math.abs((s.brightness || 0) - v) <= 12 ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.setBright(v) }
                }, [h("text", { staticClass: [Math.abs((s.brightness || 0) - v) <= 12 ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [v + "%"])])
              )
            ])
          ])
        ]),
        h("div", { key: "vol", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["音量 · " + (s.volume || 0) + "%"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [
                "当前路由: " + (route.btConnected && !route.manualSpeakerOverride ? ("蓝牙 " + (route.deviceName || "")) : "本机扬声器")
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              ...[0, 35, 70, 100].map((v) =>
                h("div", {
                  staticClass: [Math.abs((s.volume || 0) - v) <= 12 ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.setVol(v) }
                }, [h("text", { staticClass: [Math.abs((s.volume || 0) - v) <= 12 ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [v === 0 ? "静音" : (v + "%")])])
              )
            ])
          ])
        ]),
        h("div", { key: "route_grip", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["握持方向与扬声器路由"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [
                route.btConnected ? ("检测到蓝牙耳机 " + (route.deviceName || "")) : "未连接蓝牙音频设备"
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              s.supportsLeftHandMode ? h("div", {
                staticClass: [s.gripHand === "left" ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.setGrip("left") }
              }, [h("text", { staticClass: [s.gripHand === "left" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [
                s.gripRightRotates180 === false ? "左手 180°" : "左手"
              ])]) : null,
              s.supportsLeftHandMode ? h("div", {
                staticClass: [s.gripHand === "right" ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.setGrip("right") }
              }, [h("text", { staticClass: [s.gripHand === "right" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [
                s.gripRightRotates180 === false ? "右手" : "右手 180°"
              ])]) : null,
              route.btConnected ? h("div", {
                staticClass: [route.manualSpeakerOverride ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.toggleSpeakerOverride() }
              }, [h("text", { staticClass: [route.manualSpeakerOverride ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [route.manualSpeakerOverride ? "扬声器中" : "切回BT"])]) : null
            ])
          ])
        ]),
        h("div", { key: "touch_mode", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["触控算法与游戏防断触"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [
                "当前生效: " + (
                  s.effectiveTouchProfile === "game_play"
                    ? "游戏局内高灵敏"
                    : (s.effectiveTouchProfile === "game_ui" ? "游戏界面防脱手" : "日常稳重防误触")
                )
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              ...[
                { id: "auto", label: "自动(推荐)" },
                { id: "standard", label: "日常防误触" },
                { id: "game", label: "游戏高灵敏" }
              ].map((opt) => {
                const active = (s.touchMode || "auto") === opt.id;
                return h("div", {
                  staticClass: [active ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.setTouchMode(opt.id) }
                }, [h("text", { staticClass: [active ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [opt.label])]);
              })
            ])
          ])
        ])
      );
    } else if (this.activeTab === "net") {
      contentCards.push(
        h("div", { key: "wifi", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["Wi-Fi · " + (wifiObj.connected ? (wifiObj.ssid || "已连接") : "未连接")]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [wifiObj.ip ? ("IP: " + wifiObj.ip) : "可在原厂网络设置中配网与切换热点"])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              s.stockShellAvailable ? h("div", {
                staticClass: ["chip"],
                style: m.chipStyle,
                on: { click: () => this.openStockSettingsPage("wifi") }
              }, [h("text", { staticClass: ["chipTxt"], style: m.chipTxtStyle }, ["原厂配网"])]) : null,
              h("div", {
                staticClass: [wifiObj.enabled ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.toggleWifi() }
              }, [h("text", { staticClass: [wifiObj.enabled ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [wifiObj.enabled ? "已开启" : "已关闭"])])
            ])
          ])
        ]),
        h("div", { key: "bt", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["蓝牙 · " + (btObj.connected ? (btObj.deviceName || "已连接") : (btObj.enabled ? "已开启" : "已关闭"))]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [btObj.deviceMac ? ("MAC: " + btObj.deviceMac) : "连接蓝牙耳机后所有音频将自动路由至 A2DP"])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              s.stockShellAvailable ? h("div", {
                staticClass: ["chip"],
                style: m.chipStyle,
                on: { click: () => this.openStockSettingsPage("bt") }
              }, [h("text", { staticClass: ["chipTxt"], style: m.chipTxtStyle }, ["原厂配对"])]) : null,
              h("div", {
                staticClass: [btObj.enabled ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.toggleBt() }
              }, [h("text", { staticClass: [btObj.enabled ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [btObj.enabled ? "开启" : "关闭"])])
            ])
          ])
        ]),
        h("div", { key: "notif_test", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["通知与顶部悬浮横幅"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, ["发送一条测试通知以预览顶部胶囊横幅与控制栏通知中心"])
            ]),
            h("div", { staticClass: ["chipActive"], style: m.chipStyle, on: { click: () => this.sendTestNotification() } }, [
              h("text", { staticClass: ["chipTxtDark"], style: m.chipTxtStyle }, ["发送测试通知"])
            ])
          ])
        ])
      );
    } else if (this.activeTab === "desktop") {
      const sc = this.shellConfig || {};
      const launchers = Array.isArray(sc.launchers) ? sc.launchers : [];
      const sysuis = Array.isArray(sc.sysuis) ? sc.sysuis : [];
      const selHomeId = sc.selectedHomeAppId || s.selectedHomeAppId || "openpen-home";
      const selHomeName = sc.selectedHomeAppName || s.selectedHomeAppName || selHomeId;
      const selSysUiId = sc.selectedSysUiAppId || s.selectedSysUiAppId || "openfalcon-sysui";
      const selSysUiName = sc.selectedSysUiAppName || s.selectedSysUiAppName || selSysUiId;
      const isStockMode = s.shellMode === "stock";

      contentCards.push(
        h("div", { key: "shell_mode", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["桌面切换与运行环境"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [
                "当前: " + (isStockMode ? "原厂桌面" : selHomeName) + " · 切换在原厂桌面与所选三方桌面之间进行"
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              s.stockShellAvailable ? h("div", {
                staticClass: ["chipActive"],
                style: m.chipStyle,
                on: { click: () => this.switchShell(isStockMode ? "openfalcon" : "stock") }
              }, [h("text", { staticClass: ["chipTxtDark"], style: m.chipTxtStyle }, [isStockMode ? "切所选桌面" : "切原厂桌面"])]) : null,
              h("div", {
                staticClass: ["chip"],
                style: m.chipStyle,
                on: { click: () => this.hideAllOfOnStock() }
              }, [h("text", { staticClass: ["chipTxt"], style: m.chipTxtStyle }, ["原厂隐OF专属"])]),
              h("div", {
                staticClass: ["chipWarn"],
                style: m.chipStyle,
                on: { click: () => this.restoreStockRuntime() }
              }, [h("text", { staticClass: ["chipTxtWarn"], style: m.chipTxtStyle }, ["退回原厂系统"])])
            ])
          ])
        ]),
        h("div", { key: "shell_launcher_pick", staticClass: ["card"], style: m.cardStyle }, [
          h("text", { staticClass: ["title"], style: m.titleStyle }, ["三方桌面选择 · " + selHomeName]),
          h("text", { staticClass: ["sub"], style: m.subStyle }, ["安装声明 openfalcon.role=\"launcher\" 的应用即可在此选用"]),
          h("div", { staticClass: ["btnRow"], style: { marginTop: m.ultraCompact ? "5px" : "8px", flexWrap: "wrap" } },
            launchers.map((l) => {
              const active = l.appid === selHomeId;
              return h("div", {
                key: "ln_" + l.appid,
                staticClass: [active ? "chipActive" : "chip"],
                style: mkChipStyle({ marginLeft: "0px", marginRight: m.ultraCompact ? "4px" : "6px" }),
                on: { click: () => this.selectLauncher(l.appid) }
              }, [
                h("text", { staticClass: [active ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [
                  (l.appName || l.appid) + (l.isBuiltin ? " (默认)" : "")
                ])
              ]);
            })
          )
        ]),
        h("div", { key: "shell_sysui_pick", staticClass: ["card"], style: m.cardStyle }, [
          h("text", { staticClass: ["title"], style: m.titleStyle }, ["控制中心 (SysUI) 选择 · " + selSysUiName]),
          h("text", { staticClass: ["sub"], style: m.subStyle }, ["支持接管下拉控制栏、多任务或设置；未实现的子页面自动回退内置"]),
          h("div", { staticClass: ["btnRow"], style: { marginTop: m.ultraCompact ? "5px" : "8px", flexWrap: "wrap" } },
            sysuis.map((su) => {
              const active = su.appid === selSysUiId;
              const caps = ["控制栏"];
              if (su.sysui && su.sysui.tasks) caps.push("多任务");
              if (su.sysui && su.sysui.settings) caps.push("设置");
              return h("div", {
                key: "su_" + su.appid,
                staticClass: [active ? "chipActive" : "chip"],
                style: mkChipStyle({ marginLeft: "0px", marginRight: m.ultraCompact ? "4px" : "6px" }),
                on: { click: () => this.selectSysUi(su.appid) }
              }, [
                h("text", { staticClass: [active ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [
                  (su.appName || su.appid) + " [" + caps.join("/") + "]"
                ])
              ]);
            })
          )
        ])
      );
      const dTotal = this.visApps.length;
      const dSize = this.pageSize || 12;
      const dPages = Math.max(1, Math.ceil(dTotal / dSize));
      const dPage = Math.max(0, Math.min(this.desktopPage || 0, dPages - 1));
      const dSlice = this.visApps.slice(dPage * dSize, (dPage + 1) * dSize);
      contentCards.push(
        h("div", { key: "vis_pager", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, [
                "应用桌面显隐 (" + dTotal + " 款 · 第 " + (dPage + 1) + "/" + dPages + " 页)"
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              h("div", {
                staticClass: [dPage > 0 ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => { if (dPage > 0) this.desktopPage = dPage - 1; } }
              }, [h("text", { staticClass: [dPage > 0 ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["上一页"])]),
              h("div", {
                staticClass: [dPage + 1 < dPages ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => { if (dPage + 1 < dPages) this.desktopPage = dPage + 1; } }
              }, [h("text", { staticClass: [dPage + 1 < dPages ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["下一页"])])
            ])
          ])
        ])
      );
      for (let i = 0; i < dSlice.length; i++) {
        const a = dSlice[i];
        contentCards.push(
          h("div", { key: "vis_" + a.appid, staticClass: ["card"], style: m.cardStyle }, [
            h("div", { staticClass: ["rowBetween"] }, [
              h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
                h("text", { staticClass: ["title"], style: m.titleStyle }, [a.appName || a.appid]),
                h("text", { staticClass: ["sub"], style: m.subStyle }, [
                  (a.isOpenFalconExclusive ? "依赖 OpenFalcon 运行时 · " : "") + a.appid
                ])
              ]),
              h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
                h("div", {
                  staticClass: [a.showOnOpenFalcon ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.toggleVis(a, "openfalcon") }
                }, [h("text", { staticClass: [a.showOnOpenFalcon ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [a.showOnOpenFalcon ? "OF:显示" : "OF:隐藏"])]),
                h("div", {
                  staticClass: [a.showOnStock ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.toggleVis(a, "stock") }
                }, [
                  h("text", { staticClass: [a.showOnStock ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [
                    a.lockedOnStock ? "原厂:锁定" : (a.showOnStock ? "原厂:显示" : "原厂:隐藏")
                  ])
                ])
              ])
            ])
          ])
        );
      }
    } else if (this.activeTab === "guard") {
      const gp = this.guardPolicy || {};
      const st = gp.stats || {};
      const evs = gp.recentEvents || [];
      contentCards.push(
        h("div", { key: "guard_mode", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["全局安全护栏 (原生 + Sidecar)"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [
                gp.globalMode === "off"
                  ? "⚠ 已关闭：高危野生插件可直接抢占按键或改写系统分区，存在变砖风险"
                  : (gp.globalMode === "warn"
                      ? "仅告警观测：放行调用但记录审计日志，适合调试兼容问题"
                      : "严格拦截 [推荐]：自动中和 evtest/kmssink 并拦截写系统分区与杀 adb")
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              h("div", {
                staticClass: [gp.globalMode === "enforce" ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.setGlobalGuardMode("enforce") }
              }, [h("text", { staticClass: [gp.globalMode === "enforce" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["严格"])]),
              h("div", {
                staticClass: [gp.globalMode === "warn" ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.setGlobalGuardMode("warn") }
              }, [h("text", { staticClass: [gp.globalMode === "warn" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["告警"])]),
              h("div", {
                staticClass: [gp.globalMode === "off" ? "chipWarn" : "chip"],
                style: m.chipStyle,
                on: { click: () => this.setGlobalGuardMode("off") }
              }, [h("text", { staticClass: [gp.globalMode === "off" ? "chipTxtWarn" : "chipTxt"], style: m.chipTxtStyle }, ["关闭"])])
            ])
          ])
        ])
      );
      if (gp.stockSidecarAvailable) {
        contentCards.push(
          h("div", { key: "guard_3p_eng", staticClass: ["card"], style: m.cardStyle }, [
            h("div", { staticClass: ["rowBetween"] }, [
              h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
                h("text", { staticClass: ["title"], style: m.titleStyle }, ["第三方野生应用默认引擎"]),
                h("text", { staticClass: ["sub"], style: m.subStyle }, [
                  "原厂 Sidecar 兼容性高且已内置 LD 护栏；也可切为 OpenFalcon 原生沙箱，或在桌面 ⋯ 单独设置"
                ])
              ]),
              h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
                h("div", {
                  staticClass: [gp.thirdPartyPreferEngine !== "openfalcon" ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.setDefault3pEngine("stock") }
                }, [h("text", { staticClass: [gp.thirdPartyPreferEngine !== "openfalcon" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["Sidecar"])]),
                h("div", {
                  staticClass: [gp.thirdPartyPreferEngine === "openfalcon" ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.setDefault3pEngine("openfalcon") }
                }, [h("text", { staticClass: [gp.thirdPartyPreferEngine === "openfalcon" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["OF原生"])])
              ])
            ])
          ])
        );
      }
      contentCards.push(
        h("div", { key: "guard_cats", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["细分防护项与按键救援"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, ["按需开关某类拦截（按键抢占/系统分区/核心服务/DRM显示）"])
            ]),
            h("div", {
              staticClass: ["chipActive"],
              style: m.chipStyle,
              on: { click: () => this.reapInputGrabsNow() }
            }, [h("text", { staticClass: ["chipTxtDark"], style: m.chipTxtStyle }, ["清理按键抢占"])])
          ]),
          h("div", { staticClass: ["btnRow"], style: { marginTop: m.ultraCompact ? "5px" : "8px", flexWrap: "wrap" } }, [
            h("div", {
              staticClass: [gp.protectInputGrab ? "chipActive" : "chip"],
              style: mkChipStyle({ marginLeft: "0px", marginRight: m.ultraCompact ? "4px" : "6px" }),
              on: { click: () => this.toggleGuardCategory("protectInputGrab") }
            }, [h("text", { staticClass: [gp.protectInputGrab ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["防按键抢占"])]),
            h("div", {
              staticClass: [gp.protectSystemFs ? "chipActive" : "chip"],
              style: mkChipStyle({ marginLeft: "0px", marginRight: m.ultraCompact ? "4px" : "6px" }),
              on: { click: () => this.toggleGuardCategory("protectSystemFs") }
            }, [h("text", { staticClass: [gp.protectSystemFs ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["防系统篡改"])]),
            h("div", {
              staticClass: [gp.protectCoreDaemons ? "chipActive" : "chip"],
              style: mkChipStyle({ marginLeft: "0px", marginRight: m.ultraCompact ? "4px" : "6px" }),
              on: { click: () => this.toggleGuardCategory("protectCoreDaemons") }
            }, [h("text", { staticClass: [gp.protectCoreDaemons ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["防杀ADB/进程"])]),
            h("div", {
              staticClass: [gp.protectDisplayHijack ? "chipActive" : "chip"],
              style: mkChipStyle({ marginLeft: "0px", marginRight: m.ultraCompact ? "4px" : "6px" }),
              on: { click: () => this.toggleGuardCategory("protectDisplayHijack") }
            }, [h("text", { staticClass: [gp.protectDisplayHijack ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["防显示劫持"])])
          ])
        ]),
        h("div", { key: "guard_log", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, [
                "拦截统计 · 拦截 " + (st.blockedCount || 0) + " / 中和 " + (st.sanitizedCount || 0) + " / 告警 " + (st.warnedCount || 0)
              ]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, [
                evs.length > 0
                  ? ("最近[" + (evs[0].engine || "of") + "] " + (evs[0].appId || "-") + ": " + (evs[0].category || "") + " (" + (evs[0].target || "") + ")")
                  : "暂无高危调用拦截记录"
              ])
            ]),
            evs.length > 0 ? h("div", {
              staticClass: ["chip"],
              style: m.chipStyle,
              on: { click: () => this.clearGuardEventsNow() }
            }, [h("text", { staticClass: ["chipTxt"], style: m.chipTxtStyle }, ["清空记录"])]) : null
          ])
        ])
      );
      const editableApps = this.visApps.filter((a) => !a.isOpenFalconExclusive && (this.showAllGuardApps || !a.isSystemPreset));
      const gTotal = editableApps.length;
      const gSize = this.pageSize || 12;
      const gPages = Math.max(1, Math.ceil(gTotal / gSize));
      const gPage = Math.max(0, Math.min(this.guardPage || 0, gPages - 1));
      const gSlice = editableApps.slice(gPage * gSize, (gPage + 1) * gSize);
      contentCards.push(
        h("div", { key: "guard_apps_hdr", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, [
                "单应用运行环境与护栏 (" + gTotal + " · 第 " + (gPage + 1) + "/" + gPages + " 页)"
              ])
            ]),
            h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
              h("div", {
                staticClass: [gPage > 0 ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => { if (gPage > 0) this.guardPage = gPage - 1; } }
              }, [h("text", { staticClass: [gPage > 0 ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["上一页"])]),
              h("div", {
                staticClass: [gPage + 1 < gPages ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => { if (gPage + 1 < gPages) this.guardPage = gPage + 1; } }
              }, [h("text", { staticClass: [gPage + 1 < gPages ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, ["下一页"])]),
              h("div", {
                staticClass: [this.showAllGuardApps ? "chipActive" : "chip"],
                style: m.chipStyle,
                on: { click: () => { this.showAllGuardApps = !this.showAllGuardApps; this.guardPage = 0; } }
              }, [h("text", { staticClass: [this.showAllGuardApps ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [
                this.showAllGuardApps ? "含系统应用" : "显示全部应用"
              ])])
            ])
          ])
        ])
      );
      for (let i = 0; i < gSlice.length; i++) {
        const a = gSlice[i];
        const engTxt = a.enginePolicy === "openfalcon"
          ? "引擎:OF原生"
          : (a.enginePolicy === "stock"
              ? "引擎:Sidecar"
              : ("自动(" + (a.effectiveEngine === "stock" ? "Sidecar" : "OF") + ")"));
        const grdTxt = a.guardrailPolicy === "off"
          ? "护栏:关闭"
          : (a.guardrailPolicy === "warn"
              ? "护栏:告警"
              : (a.guardrailPolicy === "enforce"
                  ? "护栏:严格"
                  : ("跟随(" + (a.effectiveGuardrail === "off" ? "关" : (a.effectiveGuardrail === "warn" ? "告警" : "严格")) + ")")));
        contentCards.push(
          h("div", { key: "ga_" + a.appid, staticClass: ["card"], style: m.cardStyle }, [
            h("div", { staticClass: ["rowBetween"] }, [
              h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
                h("text", { staticClass: ["title"], style: m.titleStyle }, [a.appName || a.appid]),
                h("text", { staticClass: ["sub"], style: m.subStyle }, [(a.isSystemPreset ? "系统预设 · " : "第三方 · ") + a.appid])
              ]),
              h("div", { staticClass: ["btnRow"], style: m.btnRowStyle }, [
                h("div", {
                  staticClass: [a.enginePolicy !== "auto" ? "chipActive" : "chip"],
                  style: m.chipStyle,
                  on: { click: () => this.cycleAppEngine(a) }
                }, [h("text", { staticClass: [a.enginePolicy !== "auto" ? "chipTxtDark" : "chipTxt"], style: m.chipTxtStyle }, [engTxt])]),
                h("div", {
                  staticClass: [a.effectiveGuardrail === "off" ? "chipWarn" : (a.guardrailPolicy !== "inherit" ? "chipActive" : "chip")],
                  style: m.chipStyle,
                  on: { click: () => this.cycleAppGuardrail(a) }
                }, [h("text", {
                  staticClass: [a.effectiveGuardrail === "off" ? "chipTxtWarn" : (a.guardrailPolicy !== "inherit" ? "chipTxtDark" : "chipTxt")],
                  style: m.chipTxtStyle
                }, [grdTxt])])
              ])
            ])
          ])
        );
      }
    } else {
      const r = this.rtInfo || {};
      contentCards.push(
        h("div", { key: "about_main", staticClass: ["card"], style: m.cardStyle }, [
          h("text", { staticClass: ["title"], style: m.titleStyle }, ["OpenFalcon Runtime · " + (r.version || "1.0")]),
          h("text", { staticClass: ["sub"], style: m.subStyle }, [
            (r.deviceModel || r.shortModel || "Device") + " (" + (r.platformId || "") + ") · " + (r.osName || "")
          ]),
          h("text", { staticClass: ["sub"], style: m.subStyle }, [
            "渲染引擎: " + (r.renderer || "GLES2") + " · 分辨率 " + (r.screenWidth || 0) + "x" + (r.screenHeight || 0)
          ])
        ]),
        h("div", { key: "about_audio", staticClass: ["card"], style: m.cardStyle }, [
          h("text", { staticClass: ["title"], style: m.titleStyle }, ["音频混合器与虚拟化层 (VHAL 2.0)"]),
          h("text", { staticClass: ["sub"], style: m.subStyle }, [
            "支持 Sidecar 跨 glibc 共享内存混音、BlueALSA 蓝牙路由热切换、媒体会话联动与顶部通知横幅"
          ])
        ]),
        s.stockShellAvailable ? h("div", { key: "about_stock_set", staticClass: ["card"], style: m.cardStyle }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"], style: m.colTextStyle }, [
              h("text", { staticClass: ["title"], style: m.titleStyle }, ["原厂系统设置"]),
              h("text", { staticClass: ["sub"], style: m.subStyle }, ["管理原厂网络、蓝牙配对、词典与笔端系统参数"])
            ]),
            h("div", { staticClass: ["chipActive"], style: m.chipStyle, on: { click: () => this.openStockSettingsPage("index") } }, [
              h("text", { staticClass: ["chipTxtDark"], style: m.chipTxtStyle }, ["打开原厂设置"])
            ])
          ])
        ]) : null
      );
    }

    return h("div", { staticClass: ["root"], style: m.rootStyle }, [
      h("div", { staticClass: ["rail"], style: m.railStyle }, [
        h("scroller", {
          attrs: { scrollDirection: "vertical" },
          style: { flex: "1", width: "100%" }
        }, [
          h("div", { staticClass: ["railItems"] },
            railTabs.map((t) =>
              h("div", {
                key: t.k,
                staticClass: [this.activeTab === t.k ? "railBtnActive" : "railBtn"],
                style: m.railBtnStyle,
                on: { click: () => this.selectTab(t.k) }
              }, [
                h("text", { staticClass: [this.activeTab === t.k ? "railTxtActive" : "railTxt"], style: m.railTxtStyle }, [t.label])
              ])
            )
          )
        ]),
        h("div", { staticClass: ["backBtn"], style: m.backBtnStyle, on: { click: () => this.goBack() } }, [
          h("text", { staticClass: ["backTxt"], style: m.backTxtStyle }, ["返回"])
        ])
      ]),
      h("scroller", { staticClass: ["pane"], attrs: { scrollDirection: "vertical" } }, contentCards)
    ]);
  }
};
