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
            if (it && it.appid && it.appid !== "openpen-home" && it.appid !== "openfalcon-sysui") {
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
    refreshApps() {
      const visById = {};
      const out = [];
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
        if (Array.isArray(visList) && visList.length > 0) {
          for (let i = 0; i < visList.length; i++) {
            const vr = visList[i];
            if (!vr || !vr.appid) continue;
            visById[vr.appid] = vr;
            if (vr.appid === "openpen-home" || vr.appid === "openfalcon-sysui") continue;
            if (!vr.showOnOpenFalcon) continue;
            seen[vr.appid] = true;
            out.push({
              appid: vr.appid,
              appName: vr.appName || vr.appid,
              version: vr.version || "1.0",
              icon: normalizeIconUri(vr.icon || "", "")
            });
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
            const existing = out.find((x) => x.appid === item.appid);
            if (existing && !existing.icon && item.icon) {
              existing.icon = normalizeIconUri(item.icon, item.installPath || item.path || "");
            }
            continue;
          }
          if (Object.keys(visById).length > 0) {
            const vr = visById[item.appid];
            if (vr && !vr.showOnOpenFalcon) continue;
          }
          out.push({
            appid: item.appid,
            appName: item.appName || item.name || item.appid,
            version: item.version || "1.0",
            icon: normalizeIconUri(item.icon || "", item.installPath || item.path || "")
          });
        }
      } catch (_) {}
      this.apps = out;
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
      $falcon.navigateTo(tab ? ("settings?tab=" + tab) : "settings");
    },
    openTasks() {
      $falcon.navigateTo("tasks");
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
      width: "520px",
      borderRadius: "20px",
      backgroundColor: "#1b202b",
      borderWidth: "1px",
      borderColor: "#3a4559",
      paddingTop: "14px",
      paddingBottom: "14px",
      paddingLeft: "16px",
      paddingRight: "16px",
      flexDirection: "column"
    },
    modalTitle: {
      fontSize: "17px",
      fontWeight: "bold",
      color: "#eff2fb",
      marginBottom: "10px",
      maxLines: "1"
    },
    modalBtnRow: {
      flexDirection: "row",
      alignItems: "center",
      flexWrap: "wrap"
    },
    modalBtnPrimary: {
      height: "36px",
      paddingLeft: "14px",
      paddingRight: "14px",
      borderRadius: "12px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      marginTop: "4px"
    },
    modalBtnPrimaryTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#092140"
    },
    modalBtnTonal: {
      height: "36px",
      paddingLeft: "12px",
      paddingRight: "12px",
      borderRadius: "12px",
      backgroundColor: "#283244",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      marginTop: "4px"
    },
    modalBtnTonalTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#d8e2f8"
    },
    modalBtnDanger: {
      height: "36px",
      paddingLeft: "12px",
      paddingRight: "12px",
      borderRadius: "12px",
      backgroundColor: "#472227",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      marginTop: "4px"
    },
    modalBtnDangerTxt: {
      fontSize: "13px",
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
      const subTxt = isPlaying ? "正在播放" : (isRun ? "● 后台运行" : ("v" + (app.version || "1.0")));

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
      const vr = this.visMap[mApp.appid] || { showOnOpenFalcon: true, showOnStock: true, lockedOnStock: false, canToggleStock: true };
      const isRun = !!(this.runningMap && this.runningMap[mApp.appid]);
      children.push(
        h("div", { staticClass: ["modalOverlay"], on: { click: () => this.closeCardMenu() } }, [
          h("div", {
            staticClass: ["modalCard"],
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); } }
          }, [
            h("text", { staticClass: ["modalTitle"] }, [mApp.appName || mApp.appid]),
            h("div", { staticClass: ["modalBtnRow"] }, [
              h("div", {
                staticClass: ["modalBtnPrimary"],
                on: { click: () => { this.closeCardMenu(); this.launchApp(mApp); } }
              }, [h("text", { staticClass: ["modalBtnPrimaryTxt"] }, ["打开应用"])]),
              h("div", {
                staticClass: ["modalBtnTonal"],
                on: { click: () => this.toggleMenuAppVisibility("openfalcon") }
              }, [h("text", { staticClass: ["modalBtnTonalTxt"] }, [vr.showOnOpenFalcon ? "OpenFalcon 隐藏" : "OpenFalcon 显示"])]),
              h("div", {
                staticClass: ["modalBtnTonal"],
                on: { click: () => this.toggleMenuAppVisibility("stock") }
              }, [
                h("text", { staticClass: ["modalBtnTonalTxt"] }, [
                  vr.lockedOnStock ? "原厂: 锁定显示" : (vr.showOnStock ? "原厂桌面隐藏" : "原厂桌面恢复显示")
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
          ])
        ])
      );
    }

    return h("div", { staticClass: ["root"] }, children);
  }
};
