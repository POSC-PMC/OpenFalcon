// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";
import * as pm from "pm";

export default {
  name: "OpenPenHome",
  data() {
    return {
      snap: {
        timeStr: "--:--",
        dateStr: "",
        battery: { level: 100, charging: false },
        wifi: { enabled: true, connected: false, ssid: "" },
        bluetooth: { supported: false, enabled: false, connected: false, deviceName: "" },
        audioRoute: { kind: "speaker", deviceName: "扬声器", btConnected: false, manualSpeakerOverride: false },
        volume: 65,
        brightness: 80,
        gripHand: "right",
        shellMode: "openfalcon",
        stockShellAvailable: true,
        unreadNotifications: 0,
        mediaSession: { active: false, playing: false, paused: false, appId: "", appName: "", title: "" }
      },
      apps: [],
      visMap: {},
      runningMap: {},
      runningCount: 0,
      imgErrorMap: {},
      menuApp: null,
      tickTimer: 0
    };
  },
  mounted() {
    this.refreshAll();
    try {
      if (pm.on) {
        this._pkgListener = () => this.refreshApps();
        pm.on("packageChanged", this._pkgListener);
      }
    } catch (_) {}
    this.startTick();
  },
  beforeDestroy() {
    this.stopTick();
    try {
      if (pm.off && this._pkgListener) pm.off("packageChanged", this._pkgListener);
    } catch (_) {}
  },
  methods: {
    startTick() {
      if (this.tickTimer) return;
      this.tickTimer = setInterval(() => {
        this.refreshStatus();
      }, 2500);
    },
    stopTick() {
      if (this.tickTimer) {
        clearInterval(this.tickTimer);
        this.tickTimer = 0;
      }
    },
    onShow() {
      this.menuApp = null;
      this.refreshAll();
      this.startTick();
    },
    onHide() {
      this.stopTick();
    },
    refreshAll() {
      this.refreshStatus();
      this.refreshApps();
    },
    refreshStatus() {
      try {
        const s = ofMod.getSystemSnapshot();
        if (s) this.snap = s;
      } catch (_) {}
      try {
        const rlist = (pm.getRunningApps && pm.getRunningApps()) || [];
        const map = {};
        let count = 0;
        if (Array.isArray(rlist)) {
          for (let i = 0; i < rlist.length; i++) {
            const it = rlist[i];
            if (it && it.appid &&
                it.appid !== "openpen-home" &&
                it.appid !== "openfalcon-sysui" &&
                it.appid !== (this.snap && this.snap.homeAppId) &&
                it.appid !== (this.snap && this.snap.topPanelAppId) &&
                it.appid !== (this.snap && this.snap.stockHomeAppId)) {
              map[it.appid] = {
                playingAudio: !!it.playingAudio,
                foreground: !!it.foreground
              };
              count++;
            }
          }
        }
        this.runningMap = map;
        this.runningCount = count;
      } catch (_) {
        this.runningMap = {};
        this.runningCount = 0;
      }
    },
    isSystemFallbackHiddenApp(item) {
      if (!item) return true;
      const appid = String(item.appid || item.id || "");
      if (!appid || appid === "openpen-home" || appid === "openfalcon-sysui") return true;
      if (appid === "8080222437664451" || appid === "8080222501178405" ||
          appid === "8080282888534774" || appid === "8001666679481944" ||
          appid === "8080272540443923") {
        return true;
      }
      const cat = String(item.category || "");
      if (cat === "HOME" || cat === "TOP_PANEL" || cat === "GUIDE" ||
          cat === "Youdao_IM" || cat === "INPUT_METHOD" || cat === "IM_PANEL_DICT") {
        return true;
      }
      const flag = Number(item.flag || 0);
      if ((flag & 0x3000) !== 0) return true;
      if (item.invisible === true || item.showOnDesktop === false) return true;
      if (item.props && (item.props.addDesktop === false || item.props.Invisible === true)) return true;
      return false;
    },

    refreshApps() {
      const visById = {};
      const out = [];
      const outById = {};
      const seen = {};
      const normalizeIconUri = (rawIcon, installPath) => {
        if (!rawIcon) return "";
        if (rawIcon.indexOf("file://") === 0 || rawIcon.indexOf("http") === 0) return rawIcon;
        if (rawIcon.charAt(0) === "/") return "file://" + rawIcon;
        if (installPath) {
          const base = installPath.charAt(installPath.length - 1) === "/" ? installPath.slice(0, -1) : installPath;
          return "file://" + base + "/" + rawIcon;
        }
        return rawIcon;
      };
      try {
        const visList = ofMod.listAppsWithVisibility ? ofMod.listAppsWithVisibility() : [];
        const hasVisCatalog = Array.isArray(visList);
        if (hasVisCatalog && visList.length > 0) {
          for (let i = 0; i < visList.length; i++) {
            const vr = visList[i];
            if (!vr || !vr.appid) continue;
            visById[vr.appid] = vr;
            if (vr.appid === "openpen-home" || vr.appid === "openfalcon-sysui") continue;
            if (!vr.showOnOpenFalcon) continue;
            seen[vr.appid] = true;
            const entry = {
              appid: vr.appid,
              appName: vr.appName || vr.appid,
              version: vr.version || "1.0",
              icon: normalizeIconUri(vr.icon || "", "")
            };
            out.push(entry);
            outById[vr.appid] = entry;
          }
        }
      } catch (_) {}
      this.visMap = visById;

      try {
        const list = (pm.getInstalledPackages && pm.getInstalledPackages()) || [];
        for (let i = 0; i < list.length; i++) {
          const item = list[i];
          if (!item || !item.appid) continue;
          if (item.appid === "openpen-home" || item.appid === "openfalcon-sysui") continue;
          if (seen[item.appid]) {
            const existing = outById[item.appid];
            if (existing && !existing.icon && item.icon) {
              existing.icon = normalizeIconUri(item.icon, item.installPath || item.path || "");
            }
            continue;
          }
          if (hasVisCatalog) {
            const vr = visById[item.appid];
            if (!vr || !vr.showOnOpenFalcon) continue;
          } else {
            if (this.isSystemFallbackHiddenApp(item)) continue;
          }
          const entry = {
            appid: item.appid,
            appName: item.appName || item.name || item.appid,
            version: item.version || "1.0",
            icon: normalizeIconUri(item.icon || "", item.installPath || item.path || "")
          };
          out.push(entry);
          outById[item.appid] = entry;
        }
      } catch (_) {}
      let sig = "";
      for (let i = 0; i < out.length; i++) {
        const x = out[i];
        sig += x.appid + "\t" + x.appName + "\t" + x.version + "\t" + x.icon + "\n";
      }
      if (this._lastAppsSig !== sig || this.apps.length !== out.length) {
        this._lastAppsSig = sig;
        this.apps = out;
      }
    },
    onIconError(appid) {
      if (!appid) return;
      const next = Object.assign({}, this.imgErrorMap);
      next[appid] = true;
      this.imgErrorMap = next;
    },
    launchApp(app) {
      if (!app || !app.appid) return;
      try {
        pm.startApp(app.appid, "index");
      } catch (_) {
        $falcon.toast("启动失败: " + (app.appName || app.appid));
      }
    },
    toggleMedia(e) {
      if (e && e.stopPropagation) e.stopPropagation();
      try { ofMod.dispatchMediaControl("toggle", 0); } catch (_) {}
      setTimeout(() => this.refreshStatus(), 80);
    },
    openMediaApp() {
      const ms = this.snap.mediaSession || {};
      if (!ms.active || !ms.appId) return;
      pm.startApp(ms.appId, "index");
    },
    openShade() {
      try { ofMod.openControlShade(); } catch (_) {}
    },
    openSettings(tab) {
      if (ofMod.openSystemSettings) {
        ofMod.openSystemSettings(tab || "");
      } else {
        pm.startApp("SYSTEM_UI", tab ? ("settings?tab=" + tab) : "settings");
      }
    },
    openTasks() {
      if (ofMod.openMultitasking) {
        ofMod.openMultitasking();
      } else {
        pm.startApp("SYSTEM_UI", "tasks");
      }
    },
    switchToStockShell() {
      try { ofMod.setShellMode("stock"); } catch (_) {}
    },
    openCardMenu(app, e) {
      if (e && e.stopPropagation) e.stopPropagation();
      this.menuApp = app;
    },
    closeCardMenu() {
      this.menuApp = null;
    },
    toggleMenuAppVisibility(side) {
      const app = this.menuApp;
      if (!app) return;
      const vr = this.visMap[app.appid] || {
        showOnOpenFalcon: true,
        showOnStock: true,
        canToggleStock: true,
        lockedOnStock: false
      };
      if (side === "stock") {
        if (vr.lockedOnStock) {
          $falcon.toast("OpenFalcon Hub 在原厂桌面保持显示");
          return;
        }
        if (vr.canToggleStock === false) {
          $falcon.toast("系统预设应用暂不支持在原厂隐藏");
          return;
        }
        ofMod.setAppVisibility(app.appid, { showOnStock: !vr.showOnStock });
        $falcon.toast(!vr.showOnStock ? "已在原厂桌面设为显示" : "已在原厂桌面隐藏");
      } else {
        ofMod.setAppVisibility(app.appid, { showOnOpenFalcon: !vr.showOnOpenFalcon });
        $falcon.toast(!vr.showOnOpenFalcon ? "已在 OpenFalcon 恢复显示" : "已在 OpenFalcon 桌面隐藏");
        this.menuApp = null;
      }
      this.refreshApps();
    },
    stopBgApp(app) {
      if (!app || !app.appid) return;
      try {
        if (pm.stopApp) pm.stopApp(app.appid);
        $falcon.toast("已结束 " + (app.appName || app.appid));
      } catch (_) {}
      this.menuApp = null;
      this.refreshStatus();
    },
    setMenuAppEngine(engine) {
      const app = this.menuApp;
      if (!app || !ofMod.setAppRuntimePolicy) return;
      const res = ofMod.setAppRuntimePolicy(app.appid, { engine: engine });
      this.refreshApps();
      this.refreshStatus();
      const effName = res && res.effectiveEngine === "stock" ? "原厂 Sidecar" : "OpenFalcon 原生";
      $falcon.toast("运行环境已设: " + effName + " (下次启动生效)");
    },
    setMenuAppGuardrail(guardrail) {
      const app = this.menuApp;
      if (!app || !ofMod.setAppRuntimePolicy) return;
      const res = ofMod.setAppRuntimePolicy(app.appid, { guardrail: guardrail });
      this.refreshApps();
      const eff = res && res.effectiveGuardrail;
      const lbl = eff === "off" ? "已关闭 (高危)" : (eff === "warn" ? "仅告警" : "严格拦截");
      $falcon.toast("安全护栏已设: " + lbl);
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#0c0f16",
      flexDirection: "column",
      paddingTop: "6px",
      paddingBottom: "8px",
      paddingLeft: "10px",
      paddingRight: "10px"
    },
    topbar: {
      width: "100%",
      height: "36px",
      flexShrink: "0",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      marginBottom: "8px"
    },
    leftCluster: {
      flexDirection: "row",
      alignItems: "center"
    },
    clockText: {
      fontSize: "20px",
      fontWeight: "bold",
      color: "#eff2fb",
      marginRight: "8px"
    },
    dateText: {
      fontSize: "12px",
      color: "#8f98ad",
      marginRight: "10px"
    },
    mediaPill: {
      height: "28px",
      paddingLeft: "10px",
      paddingRight: "6px",
      borderRadius: "14px",
      backgroundColor: "#1f2e47",
      borderWidth: "1px",
      borderColor: "#4b72b0",
      flexDirection: "row",
      alignItems: "center",
      maxWidth: "240px"
    },
    mediaPillText: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#c8deff",
      maxLines: "1",
      marginRight: "6px"
    },
    mediaMiniBtn: {
      width: "22px",
      height: "20px",
      borderRadius: "10px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center"
    },
    mediaMiniBtnTxt: {
      fontSize: "11px",
      fontWeight: "bold",
      color: "#092140"
    },
    rightCluster: {
      flexDirection: "row",
      alignItems: "center"
    },
    pill: {
      height: "28px",
      paddingLeft: "9px",
      paddingRight: "9px",
      borderRadius: "14px",
      backgroundColor: "#1a202c",
      borderWidth: "1px",
      borderColor: "#2a3242",
      justifyContent: "center",
      alignItems: "center",
      marginLeft: "6px"
    },
    pillAccent: {
      height: "28px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "14px",
      backgroundColor: "#253552",
      borderWidth: "1px",
      borderColor: "#4f74b3",
      justifyContent: "center",
      alignItems: "center",
      marginLeft: "6px"
    },
    pillText: {
      fontSize: "12px",
      color: "#d9e0f2",
      maxLines: "1"
    },
    pillAccentText: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#b8d4ff",
      maxLines: "1"
    },
    pillBattChg: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#7ee89d",
      maxLines: "1"
    },
    gridScroller: {
      width: "100%",
      flex: "1"
    },
    colPair: {
      width: "168px",
      height: "198px",
      flexShrink: "0",
      flexDirection: "column",
      justifyContent: "space-between",
      marginRight: "8px"
    },
    tile: {
      width: "168px",
      height: "95px",
      borderRadius: "18px",
      backgroundColor: "#171c26",
      borderWidth: "1px",
      borderColor: "#252d3d",
      paddingLeft: "10px",
      paddingRight: "8px",
      paddingTop: "10px",
      paddingBottom: "10px",
      flexDirection: "row",
      alignItems: "center",
      position: "relative"
    },
    tileRunning: {
      width: "168px",
      height: "95px",
      borderRadius: "18px",
      backgroundColor: "#1a2538",
      borderWidth: "1px",
      borderColor: "#4c78bd",
      paddingLeft: "10px",
      paddingRight: "8px",
      paddingTop: "10px",
      paddingBottom: "10px",
      flexDirection: "row",
      alignItems: "center",
      position: "relative"
    },
    tilePlaying: {
      width: "168px",
      height: "95px",
      borderRadius: "18px",
      backgroundColor: "#142921",
      borderWidth: "1px",
      borderColor: "#36b877",
      paddingLeft: "10px",
      paddingRight: "8px",
      paddingTop: "10px",
      paddingBottom: "10px",
      flexDirection: "row",
      alignItems: "center",
      position: "relative"
    },
    tileBuiltin: {
      width: "168px",
      height: "95px",
      borderRadius: "18px",
      backgroundColor: "#1d222e",
      borderWidth: "1px",
      borderColor: "#313a4d",
      paddingLeft: "10px",
      paddingRight: "8px",
      paddingTop: "10px",
      paddingBottom: "10px",
      flexDirection: "row",
      alignItems: "center",
      position: "relative"
    },
    iconWrap: {
      width: "46px",
      height: "46px",
      borderRadius: "14px",
      backgroundColor: "#232a3a",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "9px",
      flexShrink: "0"
    },
    iconImg: {
      width: "38px",
      height: "38px",
      borderRadius: "10px"
    },
    iconGlyph: {
      fontSize: "20px",
      fontWeight: "bold",
      color: "#a8c7fa"
    },
    tileTextCol: {
      flex: "1",
      flexDirection: "column",
      justifyContent: "center"
    },
    tileTitle: {
      fontSize: "15px",
      fontWeight: "bold",
      color: "#f0f3fc",
      maxLines: "1"
    },
    tileSub: {
      fontSize: "11px",
      color: "#8c95ab",
      maxLines: "1",
      marginTop: "3px"
    },
    tileSubPlaying: {
      fontSize: "11px",
      fontWeight: "bold",
      color: "#7ee89d",
      maxLines: "1",
      marginTop: "3px"
    },
    tileSubRunning: {
      fontSize: "11px",
      color: "#a8c7fa",
      maxLines: "1",
      marginTop: "3px"
    },
    tileMoreBtn: {
      position: "absolute",
      top: "5px",
      right: "5px",
      width: "24px",
      height: "20px",
      borderRadius: "10px",
      backgroundColor: "#232a39",
      alignItems: "center",
      justifyContent: "center"
    },
    tileMoreTxt: {
      fontSize: "11px",
      color: "#9aa5be"
    },
    modalOverlay: {
      position: "absolute",
      left: "0px",
      top: "0px",
      right: "0px",
      bottom: "0px",
      backgroundColor: "rgba(6,8,12,0.82)",
      alignItems: "center",
      justifyContent: "center",
      zIndex: "20"
    },
    modalCard: {
      width: "600px",
      borderRadius: "18px",
      backgroundColor: "#1b202b",
      borderWidth: "1px",
      borderColor: "#3a4559",
      paddingTop: "10px",
      paddingBottom: "10px",
      paddingLeft: "14px",
      paddingRight: "14px",
      flexDirection: "column"
    },
    modalHeaderRow: {
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      marginBottom: "6px"
    },
    modalTitle: {
      fontSize: "16px",
      fontWeight: "bold",
      color: "#eff2fb",
      maxLines: "1",
      flex: "1"
    },
    modalBadgeTxt: {
      fontSize: "11px",
      color: "#9db8e8",
      maxLines: "1",
      marginLeft: "8px"
    },
    modalPolicyRow: {
      flexDirection: "row",
      alignItems: "center",
      marginBottom: "5px"
    },
    modalPolicyLbl: {
      fontSize: "12px",
      color: "#9aa4b8",
      width: "66px",
      flexShrink: "0"
    },
    modalChipRow: {
      flexDirection: "row",
      alignItems: "center",
      flexWrap: "wrap",
      flex: "1"
    },
    modalChip: {
      height: "26px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "13px",
      backgroundColor: "#252e40",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "6px"
    },
    modalChipActive: {
      height: "26px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "13px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "6px"
    },
    modalChipWarnActive: {
      height: "26px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "13px",
      backgroundColor: "#5c262a",
      borderWidth: "1px",
      borderColor: "#ff897d",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "6px"
    },
    modalChipTxt: {
      fontSize: "12px",
      color: "#d4def3"
    },
    modalChipActiveTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#092140"
    },
    modalChipWarnTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffb4ab"
    },
    modalWarnLine: {
      fontSize: "11px",
      color: "#ff9b8f",
      marginBottom: "5px",
      maxLines: "1"
    },
    modalBtnRow: {
      flexDirection: "row",
      alignItems: "center",
      flexWrap: "wrap"
    },
    modalBtnPrimary: {
      height: "32px",
      paddingLeft: "12px",
      paddingRight: "12px",
      borderRadius: "11px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      marginTop: "3px"
    },
    modalBtnPrimaryTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#092140"
    },
    modalBtnTonal: {
      height: "32px",
      paddingLeft: "11px",
      paddingRight: "11px",
      borderRadius: "11px",
      backgroundColor: "#283244",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      marginTop: "3px"
    },
    modalBtnTonalTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#d8e2f8"
    },
    modalBtnDanger: {
      height: "32px",
      paddingLeft: "11px",
      paddingRight: "11px",
      borderRadius: "11px",
      backgroundColor: "#472227",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      marginTop: "3px"
    },
    modalBtnDangerTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffb4ab"
    }
  },
  render(h) {
    const s = this.snap || {};
    const ms = s.mediaSession || {};
    const wifiObj = s.wifi || {};
    const route = s.audioRoute || {};
    const bat = s.battery || { level: 100, charging: false };

    const allCards = [];
    for (let i = 0; i < this.apps.length; i++) {
      const app = this.apps[i];
      const runInfo = this.runningMap[app.appid];
      const isPlaying = (ms.active && ms.playing && ms.appId === app.appid) || !!(runInfo && runInfo.playingAudio);
      const isRun = !!runInfo;
      const cls = isPlaying ? "tilePlaying" : (isRun ? "tileRunning" : "tile");
      const subCls = isPlaying ? "tileSubPlaying" : (isRun ? "tileSubRunning" : "tileSub");
      const vrTile = this.visMap[app.appid];
      let idleSub = "v" + (app.version || "1.0");
      if (vrTile) {
        if (vrTile.effectiveGuardrail === "off") idleSub += " · 护栏关";
        else if (vrTile.enginePolicy === "openfalcon") idleSub += " · OF原生";
        else if (vrTile.enginePolicy === "stock") idleSub += " · Sidecar";
      }
      const subTxt = isPlaying ? "正在播放" : (isRun ? "● 后台运行" : idleSub);

      allCards.push(
        h("div", {
          key: app.appid,
          staticClass: [cls],
          on: { click: () => this.launchApp(app) }
        }, [
          h("div", { staticClass: ["iconWrap"] }, [
            app.icon && !this.imgErrorMap[app.appid]
              ? h("image", {
                  staticClass: ["iconImg"],
                  attrs: { src: app.icon, resize: "contain" },
                  on: { error: () => this.onIconError(app.appid) }
                })
              : h("text", { staticClass: ["iconGlyph"] }, [(app.appName || "A").slice(0, 1)])
          ]),
          h("div", { staticClass: ["tileTextCol"] }, [
            h("text", { staticClass: ["tileTitle"] }, [app.appName || app.appid]),
            h("text", { staticClass: [subCls] }, [subTxt])
          ]),
          h("div", {
            staticClass: ["tileMoreBtn"],
            on: { click: (e) => this.openCardMenu(app, e) }
          }, [h("text", { staticClass: ["tileMoreTxt"] }, ["⋯"])])
        ])
      );
    }

    // Built-in system M3 cards
    allCards.push(
      h("div", {
        key: "__sysui__",
        staticClass: ["tileBuiltin"],
        on: { click: () => this.openShade() }
      }, [
        h("div", { staticClass: ["iconWrap"] }, [h("text", { staticClass: ["iconGlyph"] }, ["控"])]),
        h("div", { staticClass: ["tileTextCol"] }, [
          h("text", { staticClass: ["tileTitle"] }, ["控制与通知"]),
          h("text", { staticClass: ["tileSub"] }, [
            s.unreadNotifications > 0 ? (s.unreadNotifications + " 条未读") : "快捷开关 · 媒体"
          ])
        ])
      ]),
      h("div", {
        key: "__settings__",
        staticClass: ["tileBuiltin"],
        on: { click: () => this.openSettings("") }
      }, [
        h("div", { staticClass: ["iconWrap"] }, [h("text", { staticClass: ["iconGlyph"] }, ["设"])]),
        h("div", { staticClass: ["tileTextCol"] }, [
          h("text", { staticClass: ["tileTitle"] }, ["系统设置"]),
          h("text", { staticClass: ["tileSub"] }, ["显示 · 蓝牙 · 显隐"])
        ])
      ])
    );

    if (s.stockShellAvailable) {
      allCards.push(
        h("div", {
          key: "__stock_shell__",
          staticClass: ["tileBuiltin"],
          on: { click: () => this.switchToStockShell() }
        }, [
          h("div", { staticClass: ["iconWrap"] }, [h("text", { staticClass: ["iconGlyph"] }, ["原"])]),
          h("div", { staticClass: ["tileTextCol"] }, [
            h("text", { staticClass: ["tileTitle"] }, ["原厂桌面"]),
            h("text", { staticClass: ["tileSub"] }, ["切换原厂样式"])
          ])
        ])
      );
    }

    // Group into 2-row columns for compact strip grid
    const colNodes = [];
    for (let i = 0; i < allCards.length; i += 2) {
      const topCard = allCards[i];
      const botCard = allCards[i + 1] || h("div", { style: { height: "95px" } });
      colNodes.push(
        h("div", { key: "col_" + i, staticClass: ["colPair"] }, [topCard, botCard])
      );
    }

    const leftNodes = [
      h("text", { staticClass: ["clockText"] }, [s.timeStr || "--:--"]),
      h("text", { staticClass: ["dateText"] }, [s.dateStr || ""])
    ];
    if (ms.active) {
      leftNodes.push(
        h("div", { staticClass: ["mediaPill"], on: { click: () => this.openMediaApp() } }, [
          h("text", { staticClass: ["mediaPillText"] }, [
            (ms.playing && !ms.paused ? "播放中: " : "媒体: ") + (ms.title || ms.appName || "音频")
          ]),
          h("div", {
            staticClass: ["mediaMiniBtn"],
            style: { width: "36px" },
            on: { click: (e) => this.toggleMedia(e) }
          }, [
            h("text", { staticClass: ["mediaMiniBtnTxt"] }, [ms.playing && !ms.paused ? "暂停" : "播放"])
          ])
        ])
      );
    }

    const rightNodes = [];
    if (this.runningCount > 0) {
      rightNodes.push(
        h("div", { staticClass: ["pillAccent"], on: { click: () => this.openTasks() } }, [
          h("text", { staticClass: ["pillAccentText"] }, ["任务 " + this.runningCount])
        ])
      );
    }
    rightNodes.push(
      h("div", {
        staticClass: [s.unreadNotifications > 0 ? "pillAccent" : "pill"],
        on: { click: () => this.openShade() }
      }, [
        h("text", { staticClass: [s.unreadNotifications > 0 ? "pillAccentText" : "pillText"] }, [
          s.unreadNotifications > 0 ? ("通知 " + s.unreadNotifications) : "控制栏"
        ])
      ])
    );
    if (route.btConnected && !route.manualSpeakerOverride) {
      rightNodes.push(
        h("div", { staticClass: ["pillAccent"], on: { click: () => this.openShade() } }, [
          h("text", { staticClass: ["pillAccentText"] }, ["BT · " + (route.deviceName || "音频")])
        ])
      );
    }
    rightNodes.push(
      h("div", { staticClass: ["pill"], on: { click: () => this.openSettings("net") } }, [
        h("text", { staticClass: ["pillText"] }, [wifiObj.connected ? (wifiObj.ssid || "Wi-Fi") : "离线"])
      ]),
      h("div", { staticClass: ["pill"] }, [
        h("text", { staticClass: [bat.charging ? "pillBattChg" : "pillText"] }, [
          (bat.charging ? "充电 " : "") + (bat.level || 100) + "%"
        ])
      ]),
      h("div", { staticClass: ["pill"], on: { click: () => this.openSettings("") } }, [
        h("text", { staticClass: ["pillText"] }, ["设置"])
      ])
    );

    const children = [
      h("div", { staticClass: ["topbar"] }, [
        h("div", { staticClass: ["leftCluster"] }, leftNodes),
        h("div", { staticClass: ["rightCluster"] }, rightNodes)
      ]),
      h("scroller", {
        staticClass: ["gridScroller"],
        attrs: { scrollDirection: "horizontal" }
      }, colNodes)
    ];

    if (this.menuApp) {
      const mApp = this.menuApp;
      const vr = this.visMap[mApp.appid] || {
        showOnOpenFalcon: true,
        showOnStock: true,
        lockedOnStock: false,
        canToggleStock: true,
        isOpenFalconExclusive: false,
        stockSidecarAvailable: !!s.stockSidecarAvailable,
        enginePolicy: "auto",
        effectiveEngine: "openfalcon",
        guardrailPolicy: "inherit",
        effectiveGuardrail: s.guardrailMode || "enforce"
      };
      const isRun = !!(this.runningMap && this.runningMap[mApp.appid]);
      const effEngLbl = vr.effectiveEngine === "stock" ? "原厂Sidecar" : "OF原生";
      const effGuardLbl = vr.effectiveGuardrail === "off"
        ? "护栏关"
        : (vr.effectiveGuardrail === "warn" ? "仅告警" : "严格护栏");
      const curEngChoice = vr.enginePolicy || "auto";
      const curGuardChoice = vr.guardrailPolicy || "inherit";
      const showRuntimeControls = !vr.isOpenFalconExclusive && !!ofMod.setAppRuntimePolicy;
      const modalChildren = [
        h("div", { staticClass: ["modalHeaderRow"] }, [
          h("text", { staticClass: ["modalTitle"] }, [mApp.appName || mApp.appid]),
          h("text", { staticClass: ["modalBadgeTxt"] }, ["当前: " + effEngLbl + " · " + effGuardLbl])
        ])
      ];
      if (showRuntimeControls) {
        const engChips = [
          { k: "auto", label: "自动" },
          { k: "openfalcon", label: "OF原生" }
        ];
        if (vr.stockSidecarAvailable || s.stockSidecarAvailable) {
          engChips.push({ k: "stock", label: "原厂Sidecar" });
        }
        modalChildren.push(
          h("div", { staticClass: ["modalPolicyRow"] }, [
            h("text", { staticClass: ["modalPolicyLbl"] }, ["运行环境"]),
            h("div", { staticClass: ["modalChipRow"] }, engChips.map((ec) =>
              h("div", {
                key: "eng_" + ec.k,
                staticClass: [curEngChoice === ec.k ? "modalChipActive" : "modalChip"],
                on: { click: () => this.setMenuAppEngine(ec.k) }
              }, [
                h("text", { staticClass: [curEngChoice === ec.k ? "modalChipActiveTxt" : "modalChipTxt"] }, [ec.label])
              ])
            ))
          ])
        );
        const guardChips = [
          { k: "inherit", label: "跟随全局" },
          { k: "enforce", label: "严格拦截" },
          { k: "warn", label: "仅告警" },
          { k: "off", label: "关闭" }
        ];
        modalChildren.push(
          h("div", { staticClass: ["modalPolicyRow"] }, [
            h("text", { staticClass: ["modalPolicyLbl"] }, ["安全护栏"]),
            h("div", { staticClass: ["modalChipRow"] }, guardChips.map((gc) => {
              const active = (curGuardChoice === gc.k);
              const clsName = active
                ? (gc.k === "off" ? "modalChipWarnActive" : "modalChipActive")
                : "modalChip";
              const txtCls = active
                ? (gc.k === "off" ? "modalChipWarnTxt" : "modalChipActiveTxt")
                : "modalChipTxt";
              return h("div", {
                key: "grd_" + gc.k,
                staticClass: [clsName],
                on: { click: () => this.setMenuAppGuardrail(gc.k) }
              }, [h("text", { staticClass: [txtCls] }, [gc.label])]);
            }))
          ])
        );
        if (vr.effectiveGuardrail === "off") {
          modalChildren.push(
            h("text", { staticClass: ["modalWarnLine"] }, [
              "⚠ 护栏已关闭：侵入性野生应用可能抢占物理按键或写坏系统分区"
            ])
          );
        }
      }
      modalChildren.push(
        h("div", { staticClass: ["modalBtnRow"] }, [
          h("div", {
            staticClass: ["modalBtnPrimary"],
            on: { click: () => { this.closeCardMenu(); this.launchApp(mApp); } }
          }, [h("text", { staticClass: ["modalBtnPrimaryTxt"] }, ["打开应用"])]),
          h("div", {
            staticClass: ["modalBtnTonal"],
            on: { click: () => this.toggleMenuAppVisibility("openfalcon") }
          }, [h("text", { staticClass: ["modalBtnTonalTxt"] }, [vr.showOnOpenFalcon ? "OF隐藏" : "OF显示"])]),
          h("div", {
            staticClass: ["modalBtnTonal"],
            on: { click: () => this.toggleMenuAppVisibility("stock") }
          }, [
            h("text", { staticClass: ["modalBtnTonalTxt"] }, [
              vr.lockedOnStock ? "原厂锁定" : (vr.showOnStock ? "原厂隐藏" : "原厂显示")
            ])
          ]),
          isRun ? h("div", {
            staticClass: ["modalBtnDanger"],
            on: { click: () => this.stopBgApp(mApp) }
          }, [h("text", { staticClass: ["modalBtnDangerTxt"] }, ["结束运行"])]) : null,
          h("div", {
            staticClass: ["modalBtnTonal"],
            on: { click: () => this.closeCardMenu() }
          }, [h("text", { staticClass: ["modalBtnTonalTxt"] }, ["取消"])])
        ])
      );
      children.push(
        h("div", { staticClass: ["modalOverlay"], on: { click: () => this.closeCardMenu() } }, [
          h("div", {
            staticClass: ["modalCard"],
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); } }
          }, modalChildren)
        ])
      );
    }

    return h("div", { staticClass: ["root"] }, children);
  }
};
