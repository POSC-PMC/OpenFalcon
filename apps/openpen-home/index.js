// SPDX-License-Identifier: MIT
import * as pm from "pm";
import * as batteryInfo from "batteryInfo";
import * as wifi from "wifi";
import * as globalMod from "global";

function pad2(n) {
  return n < 10 ? "0" + n : String(n);
}

function nowClock() {
  const d = new Date();
  return pad2(d.getHours()) + ":" + pad2(d.getMinutes());
}

export default {
  name: "OpenPenHome",
  data() {
    return {
      clock: nowClock(),
      batteryPct: 100,
      charging: false,
      wifiText: "Wi-Fi",
      apps: [],
      runningMap: {},
      runningCount: 0,
      audioPlaying: false,
      audioPaused: false,
      audioAppId: "",
      audioAppName: "",
      denialInstalled: false,
      denialVersion: "",
      tickTimer: 0
    };
  },
  mounted() {
    this.refreshStatus();
    this.refreshApps();
    this.startTick();
  },
  beforeDestroy() {
    this.stopTick();
  },
  methods: {
    startTick() {
      if (this.tickTimer) return;
      this.tickTimer = setInterval(() => {
        this.clock = nowClock();
        this.refreshStatus();
      }, 8000);
    },
    stopTick() {
      if (this.tickTimer) {
        clearInterval(this.tickTimer);
        this.tickTimer = 0;
      }
    },
    onShow() {
      this.clock = nowClock();
      this.refreshStatus();
      this.refreshApps();
      this.startTick();
    },
    onHide() {
      this.stopTick();
    },
    refreshStatus() {
      try {
        const b = batteryInfo.getBatteryInfo();
        if (b && typeof b.level === "number") {
          this.batteryPct = b.level;
          this.charging = !!b.charging;
        }
      } catch (_) {}
      try {
        const w = wifi.getStatus();
        if (w && w.connected && w.ssid) {
          this.wifiText = w.ssid;
        } else {
          this.wifiText = "未连接";
        }
      } catch (_) {}
      try {
        if (globalMod.getDesktopInfo) {
          const d = globalMod.getDesktopInfo();
          if (d) {
            this.denialInstalled = !!d.denialInstalled;
            this.denialVersion = d.denialVersion || "";
          }
        }
      } catch (_) {}
      this.refreshRunningState();
    },
    refreshRunningState() {
      try {
        const rlist = (pm.getRunningApps && pm.getRunningApps()) || [];
        const map = {};
        let count = 0;
        if (Array.isArray(rlist)) {
          for (let i = 0; i < rlist.length; i++) {
            const item = rlist[i];
            if (item && item.appid && item.appid !== "openpen-home") {
              map[item.appid] = {
                playingAudio: !!item.playingAudio,
                foreground: !!item.foreground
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
      try {
        const ast = pm.getAudioStatus ? pm.getAudioStatus() : null;
        if (ast && ast.active && ast.appid && ast.appid !== "openpen-home") {
          this.audioPlaying = !!ast.playing;
          this.audioPaused = !!ast.paused;
          this.audioAppId = ast.appid;
          this.audioAppName = ast.appName || "音频应用";
        } else {
          this.audioPlaying = false;
          this.audioPaused = false;
          this.audioAppId = "";
          this.audioAppName = "";
        }
      } catch (_) {
        this.audioPlaying = false;
        this.audioPaused = false;
        this.audioAppId = "";
        this.audioAppName = "";
      }
    },
    refreshApps() {
      try {
        const list = pm.getInstalledPackages() || [];
        this.apps = Array.isArray(list) ? list : [];
      } catch (_) {
        this.apps = [];
      }
      try {
        if (globalMod.getDesktopInfo) {
          const d = globalMod.getDesktopInfo();
          if (d) {
            this.denialInstalled = !!d.denialInstalled;
            this.denialVersion = d.denialVersion || "";
          }
        }
      } catch (_) {}
      this.refreshRunningState();
    },
    launchApp(app) {
      if (!app || !app.appid) return;
      pm.startApp(app.appid, "index");
    },
    resumeAudioApp() {
      if (!this.audioAppId) return;
      pm.startApp(this.audioAppId, "index");
    },
    closeBgApp(app) {
      if (!app || !app.appid) return;
      try {
        if (pm.stopApp) pm.stopApp(app.appid);
        $falcon.toast("已关闭 " + (app.appName || app.appid));
      } catch (_) {}
      try {
        if (globalMod.getDesktopInfo) {
          const d = globalMod.getDesktopInfo();
          if (d) {
            this.denialInstalled = !!d.denialInstalled;
            this.denialVersion = d.denialVersion || "";
          }
        }
      } catch (_) {}
      this.refreshRunningState();
    },
    openTasks() {
      $falcon.navTo("tasks");
    },
    openSettings() {
      $falcon.navTo("settings");
    },
    enterDenialDesktop() {
      if (!globalMod.switchDesktop) {
        $falcon.toast("当前运行时未启用桌面切换接口");
        return;
      }
      $falcon.toast("正在切换至 Denial 桌面...");
      const r = globalMod.switchDesktop("denial");
      if (r && r.ok === false) {
        $falcon.toast(r.error || "无法切换至 Denial 桌面");
      }
    },
    openPower() {
      globalMod.openPowerMenu();
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#000000",
      flexDirection: "column"
    },
    topbar: {
      width: "100vw",
      height: "40px",
      flexShrink: "0",
      backgroundColor: "#000000",
      borderBottomWidth: "1px",
      borderColor: "#18181c",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      paddingLeft: "18px",
      paddingRight: "14px"
    },
    brandRow: {
      flexDirection: "row",
      alignItems: "center"
    },
    brandTitle: {
      fontSize: "19px",
      fontWeight: "bold",
      color: "#f5f5f7",
      marginRight: "12px"
    },
    clockText: {
      fontSize: "17px",
      color: "#98989f"
    },
    audioPill: {
      height: "26px",
      paddingLeft: "10px",
      paddingRight: "10px",
      backgroundColor: "#0c2216",
      borderWidth: "1px",
      borderColor: "#24633e",
      borderRadius: "13px",
      justifyContent: "center",
      alignItems: "center",
      marginLeft: "12px"
    },
    audioPillText: {
      fontSize: "13px",
      color: "#30d158",
      maxLines: "1"
    },
    statusRow: {
      flexDirection: "row",
      alignItems: "center"
    },
    pill: {
      height: "28px",
      paddingLeft: "10px",
      paddingRight: "10px",
      backgroundColor: "#0d0d10",
      borderWidth: "1px",
      borderColor: "#242429",
      borderRadius: "14px",
      justifyContent: "center",
      alignItems: "center",
      marginLeft: "8px"
    },
    pillWifi: {
      height: "28px",
      maxWidth: "155px",
      paddingLeft: "10px",
      paddingRight: "10px",
      backgroundColor: "#0d0d10",
      borderWidth: "1px",
      borderColor: "#242429",
      borderRadius: "14px",
      justifyContent: "center",
      alignItems: "center",
      marginLeft: "8px",
      overflow: "hidden"
    },
    pillTasks: {
      height: "28px",
      paddingLeft: "10px",
      paddingRight: "10px",
      backgroundColor: "#0c1b2a",
      borderWidth: "1px",
      borderColor: "#254b73",
      borderRadius: "14px",
      justifyContent: "center",
      alignItems: "center",
      marginLeft: "8px"
    },
    pillTasksText: {
      fontSize: "14px",
      color: "#64d2ff",
      maxLines: "1"
    },
    pillText: {
      fontSize: "14px",
      color: "#d1d1d6",
      maxLines: "1"
    },
    pillBattCharging: {
      fontSize: "14px",
      color: "#30d158"
    },
    bodyScroller: {
      width: "100vw",
      flex: "1",
      backgroundColor: "#000000",
      paddingTop: "14px",
      paddingBottom: "18px",
      paddingLeft: "18px",
      paddingRight: "18px",
      alignItems: "center"
    },
    card: {
      width: "170px",
      height: "180px",
      flexShrink: "0",
      backgroundColor: "#0b0b0e",
      borderWidth: "1px",
      borderColor: "#222227",
      borderRadius: "16px",
      marginRight: "10px",
      paddingTop: "16px",
      paddingBottom: "13px",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "column",
      alignItems: "center",
      justifyContent: "space-between"
    },
    cardPlaying: {
      width: "170px",
      height: "180px",
      flexShrink: "0",
      backgroundColor: "#09160f",
      borderWidth: "1px",
      borderColor: "#266841",
      borderRadius: "16px",
      marginRight: "10px",
      paddingTop: "16px",
      paddingBottom: "13px",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "column",
      alignItems: "center",
      justifyContent: "space-between"
    },
    cardResident: {
      width: "170px",
      height: "180px",
      flexShrink: "0",
      backgroundColor: "#0b0e14",
      borderWidth: "1px",
      borderColor: "#26384f",
      borderRadius: "16px",
      marginRight: "10px",
      paddingTop: "16px",
      paddingBottom: "13px",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "column",
      alignItems: "center",
      justifyContent: "space-between"
    },
    iconWrap: {
      width: "66px",
      height: "66px",
      backgroundColor: "#141418",
      borderRadius: "16px",
      borderWidth: "1px",
      borderColor: "#26262c",
      alignItems: "center",
      justifyContent: "center"
    },
    iconImg: {
      width: "54px",
      height: "54px",
      borderRadius: "12px"
    },
    iconGlyph: {
      fontSize: "26px",
      fontWeight: "bold",
      color: "#0a84ff"
    },
    appTitle: {
      fontSize: "19px",
      fontWeight: "bold",
      color: "#f5f5f7",
      textAlign: "center",
      maxLines: "1"
    },
    appSub: {
      fontSize: "13px",
      color: "#7c7c84",
      textAlign: "center",
      maxLines: "1"
    },
    appSubPlaying: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#30d158",
      textAlign: "center",
      maxLines: "1"
    },
    appSubResident: {
      fontSize: "13px",
      color: "#64d2ff",
      textAlign: "center",
      maxLines: "1"
    },
    cardCloseBtn: {
      position: "absolute",
      top: "8px",
      right: "8px",
      width: "30px",
      height: "30px",
      borderRadius: "15px",
      backgroundColor: "#2a1215",
      borderWidth: "1px",
      borderColor: "#7a262c",
      alignItems: "center",
      justifyContent: "center",
      zIndex: "5"
    },
    cardCloseTxt: {
      fontSize: "18px",
      fontWeight: "bold",
      color: "#ff6961",
      textAlign: "center"
    }
  },
  render(h) {
    const cards = this.apps.map((app) => {
      const runInfo = this.runningMap && this.runningMap[app.appid];
      const isPlaying = (this.audioAppId === app.appid && this.audioPlaying) ||
                        !!(runInfo && runInfo.playingAudio);
      const isResident = !!runInfo;
      const cardCls = isPlaying ? "cardPlaying" : (isResident ? "cardResident" : "card");
      const subCls = isPlaying ? "appSubPlaying" : (isResident ? "appSubResident" : "appSub");
      const subText = isPlaying
        ? "♪ 后台播放中"
        : (isResident ? ("● 后台常驻 · v" + (app.version || "1.0")) : ("v" + (app.version || "1.0")));

      const cardChildren = [
        h("div", { staticClass: ["iconWrap"] }, [
          app.icon
            ? h("image", { staticClass: ["iconImg"], attrs: { src: app.icon, resize: "contain" } })
            : h("text", { staticClass: ["iconGlyph"] }, [(app.appName || "A").slice(0, 1)])
        ]),
        h("text", { staticClass: ["appTitle"] }, [app.appName || app.appid]),
        h("text", { staticClass: [subCls] }, [subText])
      ];
      if (isResident || isPlaying) {
        cardChildren.push(
          h("div", {
            staticClass: ["cardCloseBtn"],
            on: {
              click: (e) => {
                if (e && e.stopPropagation) e.stopPropagation();
                this.closeBgApp(app);
              }
            }
          }, [
            h("text", { staticClass: ["cardCloseTxt"] }, ["×"])
          ])
        );
      }

      return h("div", {
        key: app.appid,
        staticClass: [cardCls],
        on: { click: () => this.launchApp(app) }
      }, cardChildren);
    });

    // Optional second desktop environment card (Denial Flutter/Wayland ecosystem)
    if (this.denialInstalled) {
      cards.push(
        h("div", {
          key: "__denial_desktop__",
          staticClass: ["cardResident"],
          on: { click: () => this.enterDenialDesktop() }
        }, [
          h("div", { staticClass: ["iconWrap"] }, [
            h("text", { staticClass: ["iconGlyph"] }, ["D"])
          ]),
          h("text", { staticClass: ["appTitle"] }, ["Denial 桌面"]),
          h("text", { staticClass: ["appSubResident"] }, [
            "Flutter 生态 · " + (this.denialVersion || "点击切换")
          ])
        ])
      );
    }

    // Built-in pure-black System Settings card
    cards.push(
      h("div", {
        key: "__sys_settings__",
        staticClass: ["card"],
        on: { click: () => this.openSettings() }
      }, [
        h("div", { staticClass: ["iconWrap"] }, [
          h("text", { staticClass: ["iconGlyph"] }, ["≡"])
        ]),
        h("text", { staticClass: ["appTitle"] }, ["系统设置"]),
        h("text", { staticClass: ["appSub"] }, ["握笔 · 网络 · 音量"])
      ])
    );

    const brandChildren = [
      h("text", { staticClass: ["brandTitle"] }, ["OpenPenOS"]),
      h("text", { staticClass: ["clockText"] }, [this.clock])
    ];
    if (this.audioAppId && (this.audioPlaying || this.audioPaused)) {
      brandChildren.push(
        h("div", {
          staticClass: ["audioPill"],
          on: { click: () => this.resumeAudioApp() }
        }, [
          h("text", { staticClass: ["audioPillText"] }, [
            (this.audioPlaying ? "♪ " : "❚❚ ") + this.audioAppName
          ])
        ])
      );
    }

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["topbar"] }, [
        h("div", { staticClass: ["brandRow"] }, brandChildren),
        h("div", { staticClass: ["statusRow"] }, [
          ...(this.runningCount > 0 ? [
            h("div", { staticClass: ["pillTasks"], on: { click: () => this.openTasks() } }, [
              h("text", { staticClass: ["pillTasksText"] }, ["后台 " + this.runningCount])
            ])
          ] : []),
          h("div", { staticClass: ["pillWifi"], on: { click: () => this.openSettings() } }, [
            h("text", { staticClass: ["pillText"] }, ["Wi-Fi: " + this.wifiText])
          ]),
          h("div", { staticClass: ["pill"] }, [
            h("text", { staticClass: [this.charging ? "pillBattCharging" : "pillText"] }, [
              (this.charging ? "充电 " : "") + this.batteryPct + "%"
            ])
          ]),
          h("div", { staticClass: ["pill"], on: { click: () => this.openPower() } }, [
            h("text", { staticClass: ["pillText"] }, ["电源"])
          ])
        ])
      ]),
      h("scroller", {
        staticClass: ["bodyScroller"],
        attrs: { scrollDirection: "horizontal" }
      }, cards)
    ]);
  }
};
