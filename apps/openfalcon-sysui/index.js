// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";
import * as pm from "pm";

function fmtMs(ms) {
  const sec = Math.max(0, Math.floor((ms || 0) / 1000));
  const m = Math.floor(sec / 60);
  const s = sec % 60;
  return (m < 10 ? "0" + m : String(m)) + ":" + (s < 10 ? "0" + s : String(s));
}

export default {
  name: "OpenFalconControlShade",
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
        supportsLeftHandMode: true,
        shellMode: "openfalcon",
        stockShellAvailable: true,
        unreadNotifications: 0,
        mediaSession: { active: false, playing: false, paused: false, appId: "", appName: "", title: "", artist: "", positionMs: 0, durationMs: 0 }
      },
      notifications: [],
      runningCount: 0,
      pollTimer: 0
    };
  },
  mounted() {
    this.refresh();
    this.pollTimer = setInterval(() => this.refresh(), 1000);
  },
  beforeDestroy() {
    if (this.pollTimer) {
      clearInterval(this.pollTimer);
      this.pollTimer = 0;
    }
  },
  methods: {
    onShow() {
      this.refresh();
      try { ofMod.markNotificationsRead(); } catch (_) {}
      if (!this.pollTimer) {
        this.pollTimer = setInterval(() => this.refresh(), 1000);
      }
    },
    onHide() {
      if (this.pollTimer) {
        clearInterval(this.pollTimer);
        this.pollTimer = 0;
      }
    },
    refresh() {
      try {
        const s = ofMod.getSystemSnapshot();
        if (s) this.snap = s;
      } catch (_) {}
      try {
        const list = ofMod.listNotifications();
        this.notifications = Array.isArray(list) ? list : [];
      } catch (_) {}
      try {
        const run = (pm.getRunningApps && pm.getRunningApps()) || [];
        let c = 0;
        for (let i = 0; i < run.length; i++) {
          const it = run[i];
          if (it && it.appid && it.appid !== "openpen-home" && it.appid !== "openfalcon-sysui") c++;
        }
        this.runningCount = c;
      } catch (_) {}
    },
    toggleWifi() {
      const next = !(this.snap.wifi && this.snap.wifi.enabled);
      try { ofMod.setWifiEnabled(next); } catch (_) {}
      $falcon.toast(next ? "正在开启 Wi-Fi..." : "正在关闭 Wi-Fi");
      this.refresh();
    },
    toggleAudioRoute() {
      const rt = this.snap.audioRoute || {};
      if (rt.btConnected) {
        const nextOverride = !rt.manualSpeakerOverride;
        ofMod.setManualSpeakerOverride(nextOverride);
        $falcon.toast(nextOverride ? "已临时切至本机扬声器" : ("已切回蓝牙: " + (rt.deviceName || "BT")));
      } else {
        const nextBt = !(this.snap.bluetooth && this.snap.bluetooth.enabled);
        ofMod.setBluetoothEnabled(nextBt);
        $falcon.toast(nextBt ? "已开启蓝牙" : "已关闭蓝牙");
      }
      this.refresh();
    },
    toggleGripHand() {
      if (!this.snap.supportsLeftHandMode) return;
      const next = this.snap.gripHand === "right" ? "left" : "right";
      ofMod.setGripHand(next);
      $falcon.toast(next === "right" ? "右手握持 (180°)" : "左手握持");
      this.refresh();
    },
    switchShell() {
      if (this.snap && this.snap.shellMode === "stock") {
        ofMod.setShellMode("openfalcon");
      } else if (this.snap && this.snap.stockShellAvailable) {
        ofMod.setShellMode("stock");
      } else {
        this.openSettings();
      }
    },
    goHome() {
      try { ofMod.closeControlShade(); } catch (_) {}
      const target = (this.snap && this.snap.shellMode === "stock") ? "8080222437664451" : "openpen-home";
      pm.startApp(target, "index");
    },
    stepVolume(delta) {
      const cur = typeof this.snap.volume === "number" ? this.snap.volume : 60;
      const next = Math.max(0, Math.min(100, cur + delta));
      this.snap.volume = ofMod.setVolume(next);
    },
    setVolumePreset(pct) {
      this.snap.volume = ofMod.setVolume(pct);
    },
    stepBrightness(delta) {
      const cur = typeof this.snap.brightness === "number" ? this.snap.brightness : 70;
      const next = Math.max(5, Math.min(100, cur + delta));
      this.snap.brightness = ofMod.setBrightness(next);
    },
    setBrightPreset(pct) {
      this.snap.brightness = ofMod.setBrightness(pct);
    },
    mediaAction(act) {
      ofMod.dispatchMediaControl(act, 0);
      setTimeout(() => this.refresh(), 80);
    },
    openMediaApp() {
      const ms = this.snap.mediaSession || {};
      if (!ms.active || !ms.appId) return;
      pm.startApp(ms.appId, "index");
    },
    openNotification(n) {
      if (!n) return;
      try { ofMod.dismissNotification(n.id); } catch (_) {}
      if (n.actionUrl) {
        let rest = String(n.actionUrl);
        if (rest.indexOf("falcon://") === 0) rest = rest.slice(9);
        const sl = rest.indexOf("/");
        const appId = sl >= 0 ? rest.slice(0, sl) : rest;
        const page = sl >= 0 ? (rest.slice(sl + 1) || "index") : "index";
        if (appId) pm.startApp(appId, page);
      } else if (n.appId) {
        pm.startApp(n.appId, "index");
      }
    },
    dismissNotification(id, e) {
      if (e && e.stopPropagation) e.stopPropagation();
      ofMod.dismissNotification(id);
      this.refresh();
    },
    clearAllNotifications() {
      ofMod.clearNotifications(false);
      this.refresh();
    },
    openTasks() {
      pm.startApp("openpen-home", "tasks");
    },
    openSettings() {
      pm.startApp("openpen-home", "settings");
    },
    closeShade() {
      try {
        if (!ofMod.closeControlShade()) {
          $falcon.finish();
        }
      } catch (_) {
        $falcon.finish();
      }
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#0c0f16",
      flexDirection: "column",
      paddingTop: "8px",
      paddingBottom: "6px",
      paddingLeft: "12px",
      paddingRight: "12px",
      justifyContent: "space-between"
    },
    columns: {
      width: "100%",
      flex: "1",
      flexDirection: "row",
      alignItems: "stretch"
    },
    colLeft: {
      width: "300px",
      flexShrink: "0",
      flexDirection: "column",
      justifyContent: "space-between",
      marginRight: "10px"
    },
    tileRow: {
      flexDirection: "row",
      justifyContent: "space-between",
      marginBottom: "6px"
    },
    tileBase: {
      width: "145px",
      height: "52px",
      borderRadius: "16px",
      backgroundColor: "#1b202b",
      borderWidth: "1px",
      borderColor: "#2a3140",
      paddingLeft: "12px",
      paddingRight: "10px",
      flexDirection: "column",
      justifyContent: "center"
    },
    tileActive: {
      width: "145px",
      height: "52px",
      borderRadius: "16px",
      backgroundColor: "#263854",
      borderWidth: "1px",
      borderColor: "#5c85c7",
      paddingLeft: "12px",
      paddingRight: "10px",
      flexDirection: "column",
      justifyContent: "center"
    },
    tileTitle: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#e6e9f2",
      maxLines: "1"
    },
    tileSub: {
      fontSize: "11px",
      color: "#9aa4b8",
      maxLines: "1",
      marginTop: "2px"
    },
    tileSubActive: {
      fontSize: "11px",
      color: "#a8c7fa",
      maxLines: "1",
      marginTop: "2px"
    },
    sliderCard: {
      height: "50px",
      borderRadius: "14px",
      backgroundColor: "#171b24",
      borderWidth: "1px",
      borderColor: "#262c3a",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      marginTop: "4px"
    },
    sliderLbl: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#d4daf0",
      width: "66px",
      maxLines: "1"
    },
    sliderSteps: {
      flexDirection: "row",
      alignItems: "center",
      flex: "1",
      justifyContent: "flex-end"
    },
    stepBtn: {
      width: "30px",
      height: "28px",
      borderRadius: "10px",
      backgroundColor: "#242b38",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "4px"
    },
    stepPill: {
      height: "28px",
      paddingLeft: "8px",
      paddingRight: "8px",
      borderRadius: "10px",
      backgroundColor: "#1f2736",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "4px"
    },
    stepPillActive: {
      height: "28px",
      paddingLeft: "8px",
      paddingRight: "8px",
      borderRadius: "10px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "4px"
    },
    stepTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#dce3f5"
    },
    stepTxtDark: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#092140"
    },
    colCenter: {
      width: "268px",
      flexShrink: "0",
      borderRadius: "18px",
      backgroundColor: "#161b25",
      borderWidth: "1px",
      borderColor: "#293244",
      paddingTop: "10px",
      paddingBottom: "10px",
      paddingLeft: "12px",
      paddingRight: "12px",
      flexDirection: "column",
      justifyContent: "space-between",
      marginRight: "10px"
    },
    mediaHdr: {
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    mediaApp: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#a8c7fa",
      maxLines: "1"
    },
    routeBadge: {
      height: "22px",
      paddingLeft: "8px",
      paddingRight: "8px",
      borderRadius: "11px",
      backgroundColor: "#243147",
      justifyContent: "center",
      alignItems: "center"
    },
    routeBadgeTxt: {
      fontSize: "11px",
      color: "#c5dcff",
      maxLines: "1"
    },
    mediaTitleBox: {
      flexDirection: "column",
      justifyContent: "center",
      paddingTop: "6px",
      paddingBottom: "6px"
    },
    mediaTitle: {
      fontSize: "16px",
      fontWeight: "bold",
      color: "#f1f4fc",
      maxLines: "1"
    },
    mediaArtist: {
      fontSize: "12px",
      color: "#98a2b8",
      maxLines: "1",
      marginTop: "2px"
    },
    mediaCtrlRow: {
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    mediaSmBtn: {
      width: "44px",
      height: "36px",
      borderRadius: "12px",
      backgroundColor: "#232a38",
      alignItems: "center",
      justifyContent: "center"
    },
    mediaPlayBtn: {
      width: "76px",
      height: "38px",
      borderRadius: "14px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center"
    },
    mediaCtrlTxt: {
      fontSize: "14px",
      fontWeight: "bold",
      color: "#e6ecf8"
    },
    mediaPlayTxt: {
      fontSize: "15px",
      fontWeight: "bold",
      color: "#092140"
    },
    progWrap: {
      width: "100%",
      flexDirection: "column",
      marginTop: "6px"
    },
    progTrack: {
      width: "100%",
      height: "4px",
      borderRadius: "2px",
      backgroundColor: "#283040",
      flexDirection: "row"
    },
    progFill: {
      height: "4px",
      borderRadius: "2px",
      backgroundColor: "#a8c7fa"
    },
    progTime: {
      fontSize: "10px",
      color: "#8892a8",
      marginTop: "3px"
    },
    colRight: {
      flex: "1",
      borderRadius: "18px",
      backgroundColor: "#141821",
      borderWidth: "1px",
      borderColor: "#252c3b",
      paddingTop: "8px",
      paddingBottom: "8px",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "column"
    },
    notifHdr: {
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      marginBottom: "6px",
      flexShrink: "0"
    },
    notifHdrTitle: {
      fontSize: "14px",
      fontWeight: "bold",
      color: "#e6e9f2"
    },
    hdrBtnRow: {
      flexDirection: "row",
      alignItems: "center"
    },
    miniPill: {
      height: "24px",
      paddingLeft: "6px",
      paddingRight: "6px",
      borderRadius: "12px",
      backgroundColor: "#242b38",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "4px"
    },
    miniPillTxt: {
      fontSize: "11px",
      color: "#d4dcf0"
    },
    notifScroller: {
      flex: "1",
      width: "100%"
    },
    notifItem: {
      borderRadius: "12px",
      backgroundColor: "#1d2330",
      paddingTop: "7px",
      paddingBottom: "7px",
      paddingLeft: "10px",
      paddingRight: "8px",
      marginBottom: "6px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    notifTexts: {
      flex: "1",
      flexDirection: "column",
      marginRight: "6px"
    },
    notifTitle: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#eff2fb",
      maxLines: "1"
    },
    notifBody: {
      fontSize: "11px",
      color: "#a1aac0",
      maxLines: "1",
      marginTop: "1px"
    },
    notifDismiss: {
      width: "24px",
      height: "24px",
      borderRadius: "12px",
      backgroundColor: "#2c3344",
      alignItems: "center",
      justifyContent: "center"
    },
    notifEmpty: {
      flex: "1",
      alignItems: "center",
      justifyContent: "center"
    },
    notifEmptyTxt: {
      fontSize: "12px",
      color: "#6e778c"
    },
    handleRow: {
      height: "18px",
      width: "100%",
      alignItems: "center",
      justifyContent: "center",
      flexShrink: "0",
      marginTop: "4px"
    },
    handleBar: {
      width: "84px",
      height: "4px",
      borderRadius: "2px",
      backgroundColor: "#4b5468"
    }
  },
  render(h) {
    const s = this.snap || {};
    const wifiObj = s.wifi || {};
    const btObj = s.bluetooth || {};
    const route = s.audioRoute || {};
    const ms = s.mediaSession || {};

    const wifiActive = !!wifiObj.connected || !!wifiObj.enabled;
    const btActive = !!route.btConnected || !!btObj.enabled;
    const routeText = route.btConnected
      ? (route.manualSpeakerOverride ? "已切外放 (点击回BT)" : ("蓝牙 · " + (route.deviceName || "BT")))
      : (btObj.enabled ? "蓝牙已开 · 未连接" : "蓝牙已关闭");

    const pct = ms.durationMs > 0
      ? Math.max(0, Math.min(100, Math.round(((ms.positionMs || 0) * 100) / ms.durationMs)))
      : (ms.playing ? 50 : 0);

    const notifChildren = this.notifications.length
      ? [
          h("scroller", { staticClass: ["notifScroller"], attrs: { scrollDirection: "vertical" } },
            this.notifications.map((n) =>
              h("div", {
                key: String(n.id),
                staticClass: ["notifItem"],
                on: { click: () => this.openNotification(n) }
              }, [
                h("div", { staticClass: ["notifTexts"] }, [
                  h("text", { staticClass: ["notifTitle"] }, [(n.appName ? n.appName + " · " : "") + (n.title || "通知")]),
                  n.body ? h("text", { staticClass: ["notifBody"] }, [n.body]) : null
                ]),
                h("div", {
                  staticClass: ["notifDismiss"],
                  on: { click: (e) => this.dismissNotification(n.id, e) }
                }, [h("text", { staticClass: ["miniPillTxt"] }, ["×"])])
              ])
            )
          )
        ]
      : [
          h("div", { staticClass: ["notifEmpty"] }, [
            h("text", { staticClass: ["notifEmptyTxt"] }, ["暂无新通知"])
          ])
        ];

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["columns"] }, [
        // Left Column: 2x2 Quick Tiles + Volume & Brightness
        h("div", { staticClass: ["colLeft"] }, [
          h("div", { staticClass: ["tileRow"] }, [
            h("div", {
              staticClass: [wifiActive ? "tileActive" : "tileBase"],
              on: { click: () => this.toggleWifi() }
            }, [
              h("text", { staticClass: ["tileTitle"] }, ["Wi-Fi"]),
              h("text", { staticClass: [wifiActive ? "tileSubActive" : "tileSub"] }, [
                wifiObj.connected ? (wifiObj.ssid || "已连接") : (wifiObj.enabled ? "未连接" : "已关闭")
              ])
            ]),
            h("div", {
              staticClass: [btActive && !route.manualSpeakerOverride ? "tileActive" : "tileBase"],
              on: { click: () => this.toggleAudioRoute() }
            }, [
              h("text", { staticClass: ["tileTitle"] }, [route.btConnected ? "音频输出" : "蓝牙"]),
              h("text", { staticClass: [btActive ? "tileSubActive" : "tileSub"] }, [routeText])
            ])
          ]),
          h("div", { staticClass: ["tileRow"] }, [
            h("div", {
              staticClass: ["tileBase"],
              on: { click: () => this.toggleGripHand() }
            }, [
              h("text", { staticClass: ["tileTitle"] }, ["握持方向"]),
              h("text", { staticClass: ["tileSub"] }, [s.gripHand === "right" ? "右手 180°" : "左手默认"])
            ]),
            h("div", {
              staticClass: ["tileBase"],
              on: { click: () => this.switchShell() }
            }, [
              h("text", { staticClass: ["tileTitle"] }, [
                s.shellMode === "stock" ? "OF 桌面" : (s.stockShellAvailable ? "原厂桌面" : "系统设置")
              ]),
              h("text", { staticClass: ["tileSub"] }, [
                s.shellMode === "stock" ? "切回 M3 桌面" : (s.stockShellAvailable ? "切回原厂风格" : "完整硬件选项")
              ])
            ])
          ]),
          h("div", { staticClass: ["sliderCard"] }, [
            h("text", { staticClass: ["sliderLbl"] }, ["音量 " + (s.volume || 0) + "%"]),
            h("div", { staticClass: ["sliderSteps"] }, [
              h("div", { staticClass: ["stepBtn"], on: { click: () => this.stepVolume(-10) } }, [
                h("text", { staticClass: ["stepTxt"] }, ["-"])
              ]),
              ...[30, 65, 100].map((v) =>
                h("div", {
                  staticClass: [Math.abs((s.volume || 0) - v) <= 12 ? "stepPillActive" : "stepPill"],
                  on: { click: () => this.setVolumePreset(v) }
                }, [
                  h("text", { staticClass: [Math.abs((s.volume || 0) - v) <= 12 ? "stepTxtDark" : "stepTxt"] }, [String(v)])
                ])
              ),
              h("div", { staticClass: ["stepBtn"], on: { click: () => this.stepVolume(10) } }, [
                h("text", { staticClass: ["stepTxt"] }, ["+"])
              ])
            ])
          ]),
          h("div", { staticClass: ["sliderCard"] }, [
            h("text", { staticClass: ["sliderLbl"] }, ["亮度 " + (s.brightness || 0) + "%"]),
            h("div", { staticClass: ["sliderSteps"] }, [
              h("div", { staticClass: ["stepBtn"], on: { click: () => this.stepBrightness(-10) } }, [
                h("text", { staticClass: ["stepTxt"] }, ["-"])
              ]),
              ...[25, 60, 95].map((v) =>
                h("div", {
                  staticClass: [Math.abs((s.brightness || 0) - v) <= 12 ? "stepPillActive" : "stepPill"],
                  on: { click: () => this.setBrightPreset(v) }
                }, [
                  h("text", { staticClass: [Math.abs((s.brightness || 0) - v) <= 12 ? "stepTxtDark" : "stepTxt"] }, [String(v)])
                ])
              ),
              h("div", { staticClass: ["stepBtn"], on: { click: () => this.stepBrightness(10) } }, [
                h("text", { staticClass: ["stepTxt"] }, ["+"])
              ])
            ])
          ])
        ]),

        // Center Column: Media Session Card
        h("div", { staticClass: ["colCenter"] }, [
          h("div", { staticClass: ["mediaHdr"] }, [
            h("text", { staticClass: ["mediaApp"] }, [ms.active ? (ms.appName || ms.appId || "媒体会话") : "媒体控制"]),
            h("div", { staticClass: ["routeBadge"], on: { click: () => this.toggleAudioRoute() } }, [
              h("text", { staticClass: ["routeBadgeTxt"] }, [
                route.btConnected && !route.manualSpeakerOverride ? ("BT · " + (route.deviceName || "音频")) : "本机扬声器"
              ])
            ])
          ]),
          h("div", { staticClass: ["mediaTitleBox"], on: { click: () => this.openMediaApp() } }, [
            h("text", { staticClass: ["mediaTitle"] }, [
              ms.active ? (ms.title || ms.appName || "正在播放音频") : "当前暂无媒体播放"
            ]),
            h("text", { staticClass: ["mediaArtist"] }, [
              ms.active
                ? (ms.artist || (ms.playing ? "点击进入媒体应用" : "已暂停 · 点击继续或切换"))
                : "播放音乐、网课或语音后将显示在此"
            ])
          ]),
          h("div", null, [
            h("div", { staticClass: ["mediaCtrlRow"] }, [
              h("div", { staticClass: ["mediaSmBtn"], on: { click: () => this.mediaAction("previous") } }, [
                h("text", { staticClass: ["mediaCtrlTxt"] }, ["|<"])
              ]),
              h("div", { staticClass: ["mediaPlayBtn"], on: { click: () => this.mediaAction("toggle") } }, [
                h("text", { staticClass: ["mediaPlayTxt"] }, [ms.playing && !ms.paused ? "暂停" : "播放"])
              ]),
              h("div", { staticClass: ["mediaSmBtn"], on: { click: () => this.mediaAction("next") } }, [
                h("text", { staticClass: ["mediaCtrlTxt"] }, [">|"])
              ]),
              h("div", { staticClass: ["mediaSmBtn"], on: { click: () => this.mediaAction("stop") } }, [
                h("text", { staticClass: ["mediaCtrlTxt"] }, ["停止"])
              ])
            ]),
            h("div", { staticClass: ["progWrap"] }, [
              h("div", { staticClass: ["progTrack"] }, [
                h("div", { staticClass: ["progFill"], style: { width: pct + "%" } })
              ]),
              h("text", { staticClass: ["progTime"] }, [
                ms.active
                  ? (fmtMs(ms.positionMs) + (ms.durationMs > 0 ? (" / " + fmtMs(ms.durationMs)) : ""))
                  : (s.timeStr + " · 电量 " + ((s.battery && s.battery.level) || 100) + "%")
              ])
            ])
          ])
        ]),

        // Right Column: Notification Center
        h("div", { staticClass: ["colRight"] }, [
          h("div", { staticClass: ["notifHdr"] }, [
            h("text", { staticClass: ["notifHdrTitle"] }, ["通知 (" + this.notifications.length + ")"]),
            h("div", { staticClass: ["hdrBtnRow"] }, [
              h("div", { staticClass: ["miniPill"], on: { click: () => this.goHome() } }, [
                h("text", { staticClass: ["miniPillTxt"] }, ["回桌面"])
              ]),
              h("div", { staticClass: ["miniPill"], on: { click: () => this.openTasks() } }, [
                h("text", { staticClass: ["miniPillTxt"] }, ["任务 " + this.runningCount])
              ]),
              h("div", { staticClass: ["miniPill"], on: { click: () => this.openSettings() } }, [
                h("text", { staticClass: ["miniPillTxt"] }, ["设置"])
              ]),
              h("div", { staticClass: ["miniPill"], on: { click: () => this.clearAllNotifications() } }, [
                h("text", { staticClass: ["miniPillTxt"] }, ["清空"])
              ])
            ])
          ]),
          ...notifChildren
        ])
      ]),
      h("div", { staticClass: ["handleRow"], on: { click: () => this.closeShade() } }, [
        h("div", { staticClass: ["handleBar"] })
      ])
    ]);
  }
};
