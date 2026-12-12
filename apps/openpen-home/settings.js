// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";

export default {
  name: "OpenPenSettings",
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
        shellMode: "openfalcon",
        stockShellAvailable: true
      },
      visApps: [],
      pollTimer: 0
    };
  },
  onLoad(query) {
    if (query && query.tab) {
      if (query.tab === "net" || query.tab === "desktop" || query.tab === "about") {
        this.activeTab = query.tab;
      }
    }
  },
  mounted() {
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
    onShow() {
      this.reload();
    },
    reload() {
      this.reloadSnapshotOnly();
      try {
        const list = ofMod.listAppsWithVisibility ? ofMod.listAppsWithVisibility() : [];
        this.visApps = Array.isArray(list) ? list : [];
      } catch (_) {
        this.visApps = [];
      }
    },
    reloadSnapshotOnly() {
      try {
        const s = ofMod.getSystemSnapshot();
        if (s) this.snap = s;
      } catch (_) {}
    },
    selectTab(k) {
      this.activeTab = k;
      if (k === "desktop") this.reload();
    },
    goBack() {
      if ($falcon.getCurrentPages().length > 1) {
        $falcon.finish();
      } else {
        $falcon.redirectTo("index");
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
      $falcon.toast(hand === "right" ? "已切至右手握持 (180°)" : "已切至左手握持");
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
        title: "OpenFalcon Material Design 3",
        body: "顶部悬浮提示与三栏通知中心联动正常",
        priority: 2
      });
      $falcon.toast("已发送顶部通知横幅");
    },
    switchShell(mode) {
      ofMod.setShellMode(mode);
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
          $falcon.toast("OpenFalcon Hub 在原厂锁定显示");
          return;
        }
        if (!app.canToggleStock) {
          $falcon.toast("该系统应用暂不支持从原厂隐藏");
          return;
        }
        ofMod.setAppVisibility(app.appid, { showOnStock: !app.showOnStock });
      } else {
        ofMod.setAppVisibility(app.appid, { showOnOpenFalcon: !app.showOnOpenFalcon });
      }
      this.reload();
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#0c0f16",
      flexDirection: "row",
      paddingTop: "8px",
      paddingBottom: "8px",
      paddingLeft: "8px",
      paddingRight: "10px"
    },
    rail: {
      width: "122px",
      flexShrink: "0",
      backgroundColor: "#141821",
      borderRadius: "18px",
      borderWidth: "1px",
      borderColor: "#242b3a",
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
      height: "36px",
      borderRadius: "12px",
      justifyContent: "center",
      paddingLeft: "10px",
      marginBottom: "4px",
      backgroundColor: "transparent"
    },
    railBtnActive: {
      height: "36px",
      borderRadius: "12px",
      justifyContent: "center",
      paddingLeft: "10px",
      marginBottom: "4px",
      backgroundColor: "#263854"
    },
    railTxt: {
      fontSize: "13px",
      color: "#9aa4b8",
      maxLines: "1"
    },
    railTxtActive: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#c8deff",
      maxLines: "1"
    },
    backBtn: {
      height: "34px",
      borderRadius: "12px",
      backgroundColor: "#232a38",
      alignItems: "center",
      justifyContent: "center"
    },
    backTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#e2e6f2"
    },
    pane: {
      flex: "1",
      height: "100%"
    },
    card: {
      borderRadius: "16px",
      backgroundColor: "#171c26",
      borderWidth: "1px",
      borderColor: "#262e3e",
      paddingTop: "10px",
      paddingBottom: "10px",
      paddingLeft: "12px",
      paddingRight: "12px",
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
      color: "#eff2fb",
      maxLines: "1"
    },
    sub: {
      fontSize: "12px",
      color: "#9aa4b8",
      maxLines: "2",
      marginTop: "2px"
    },
    btnRow: {
      flexDirection: "row",
      alignItems: "center"
    },
    chip: {
      height: "30px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "11px",
      backgroundColor: "#232a38",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "6px"
    },
    chipActive: {
      height: "30px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "11px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "6px"
    },
    chipWarn: {
      height: "30px",
      paddingLeft: "10px",
      paddingRight: "10px",
      borderRadius: "11px",
      backgroundColor: "#4a2428",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "6px"
    },
    chipTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#dce3f5"
    },
    chipTxtDark: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#092140"
    },
    chipTxtWarn: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffb4ab"
    }
  },
  render(h) {
    const s = this.snap || {};
    const wifiObj = s.wifi || {};
    const btObj = s.bluetooth || {};
    const route = s.audioRoute || {};

    const railTabs = [
      { k: "display", label: "显示声音" },
      { k: "net", label: "连接与通知" },
      { k: "desktop", label: "桌面与显隐" },
      { k: "about", label: "关于系统" }
    ];

    const contentCards = [];
    if (this.activeTab === "display") {
      contentCards.push(
        h("div", { key: "bright", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["屏幕亮度 · " + (s.brightness || 0) + "%"]),
              h("text", { staticClass: ["sub"] }, ["全局背光与护眼调节"])
            ]),
            h("div", { staticClass: ["btnRow"] }, [
              ...[20, 50, 80, 100].map((v) =>
                h("div", {
                  staticClass: [Math.abs((s.brightness || 0) - v) <= 12 ? "chipActive" : "chip"],
                  on: { click: () => this.setBright(v) }
                }, [h("text", { staticClass: [Math.abs((s.brightness || 0) - v) <= 12 ? "chipTxtDark" : "chipTxt"] }, [v + "%"])])
              )
            ])
          ])
        ]),
        h("div", { key: "vol", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["音量 · " + (s.volume || 0) + "%"]),
              h("text", { staticClass: ["sub"] }, [
                "当前路由: " + (route.btConnected && !route.manualSpeakerOverride ? ("蓝牙 " + (route.deviceName || "")) : "本机扬声器")
              ])
            ]),
            h("div", { staticClass: ["btnRow"] }, [
              ...[0, 35, 70, 100].map((v) =>
                h("div", {
                  staticClass: [Math.abs((s.volume || 0) - v) <= 12 ? "chipActive" : "chip"],
                  on: { click: () => this.setVol(v) }
                }, [h("text", { staticClass: [Math.abs((s.volume || 0) - v) <= 12 ? "chipTxtDark" : "chipTxt"] }, [v === 0 ? "静音" : (v + "%")])])
              )
            ])
          ])
        ]),
        h("div", { key: "route_grip", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["握持方向与扬声器路由"]),
              h("text", { staticClass: ["sub"] }, [
                route.btConnected ? ("检测到蓝牙耳机 " + (route.deviceName || "")) : "未连接蓝牙音频设备"
              ])
            ]),
            h("div", { staticClass: ["btnRow"] }, [
              s.supportsLeftHandMode ? h("div", {
                staticClass: [s.gripHand === "left" ? "chipActive" : "chip"],
                on: { click: () => this.setGrip("left") }
              }, [h("text", { staticClass: [s.gripHand === "left" ? "chipTxtDark" : "chipTxt"] }, ["左手"])]) : null,
              s.supportsLeftHandMode ? h("div", {
                staticClass: [s.gripHand === "right" ? "chipActive" : "chip"],
                on: { click: () => this.setGrip("right") }
              }, [h("text", { staticClass: [s.gripHand === "right" ? "chipTxtDark" : "chipTxt"] }, ["右手 180°"])]) : null,
              route.btConnected ? h("div", {
                staticClass: [route.manualSpeakerOverride ? "chipActive" : "chip"],
                on: { click: () => this.toggleSpeakerOverride() }
              }, [h("text", { staticClass: [route.manualSpeakerOverride ? "chipTxtDark" : "chipTxt"] }, [route.manualSpeakerOverride ? "扬声器中" : "切回BT"])]) : null
            ])
          ])
        ])
      );
    } else if (this.activeTab === "net") {
      contentCards.push(
        h("div", { key: "wifi", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["Wi-Fi · " + (wifiObj.connected ? (wifiObj.ssid || "已连接") : "未连接")]),
              h("text", { staticClass: ["sub"] }, [wifiObj.ip ? ("IP: " + wifiObj.ip) : "请至原厂设置或系统网络配置热点"])
            ]),
            h("div", {
              staticClass: [wifiObj.enabled ? "chipActive" : "chip"],
              on: { click: () => this.toggleWifi() }
            }, [h("text", { staticClass: [wifiObj.enabled ? "chipTxtDark" : "chipTxt"] }, [wifiObj.enabled ? "已开启" : "已关闭"])])
          ])
        ]),
        h("div", { key: "bt", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["蓝牙 · " + (btObj.connected ? (btObj.deviceName || "已连接") : (btObj.enabled ? "已开启" : "已关闭"))]),
              h("text", { staticClass: ["sub"] }, [btObj.deviceMac ? ("MAC: " + btObj.deviceMac) : "连接蓝牙耳机后所有音频将自动路由至 A2DP"])
            ]),
            h("div", {
              staticClass: [btObj.enabled ? "chipActive" : "chip"],
              on: { click: () => this.toggleBt() }
            }, [h("text", { staticClass: [btObj.enabled ? "chipTxtDark" : "chipTxt"] }, [btObj.enabled ? "开启" : "关闭"])])
          ])
        ]),
        h("div", { key: "notif_test", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["通知与顶部悬浮横幅"]),
              h("text", { staticClass: ["sub"] }, ["发送一条测试通知以预览 Material 3 顶部胶囊横幅与控制栏通知中心"])
            ]),
            h("div", { staticClass: ["chipActive"], on: { click: () => this.sendTestNotification() } }, [
              h("text", { staticClass: ["chipTxtDark"] }, ["发送测试通知"])
            ])
          ])
        ])
      );
    } else if (this.activeTab === "desktop") {
      contentCards.push(
        h("div", { key: "shell_mode", staticClass: ["card"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("div", { staticClass: ["colText"] }, [
              h("text", { staticClass: ["title"] }, ["默认桌面与运行环境"]),
              h("text", { staticClass: ["sub"] }, ["支持 OpenFalcon Material 3 桌面与原厂桌面秒切；也可在原厂桌面隐藏 OpenFalcon 专属应用"])
            ]),
            h("div", { staticClass: ["btnRow"] }, [
              s.stockShellAvailable ? h("div", {
                staticClass: ["chipActive"],
                on: { click: () => this.switchShell("stock") }
              }, [h("text", { staticClass: ["chipTxtDark"] }, ["切原厂桌面"])]) : null,
              h("div", {
                staticClass: ["chip"],
                on: { click: () => this.hideAllOfOnStock() }
              }, [h("text", { staticClass: ["chipTxt"] }, ["原厂隐OF专属"])]),
              h("div", {
                staticClass: ["chipWarn"],
                on: { click: () => this.restoreStockRuntime() }
              }, [h("text", { staticClass: ["chipTxtWarn"] }, ["退回原厂系统"])])
            ])
          ])
        ])
      );
      for (let i = 0; i < this.visApps.length; i++) {
        const a = this.visApps[i];
        contentCards.push(
          h("div", { key: "vis_" + a.appid, staticClass: ["card"] }, [
            h("div", { staticClass: ["rowBetween"] }, [
              h("div", { staticClass: ["colText"] }, [
                h("text", { staticClass: ["title"] }, [a.appName || a.appid]),
                h("text", { staticClass: ["sub"] }, [
                  (a.isOpenFalconExclusive ? "依赖 OpenFalcon 运行时 · " : "") + a.appid
                ])
              ]),
              h("div", { staticClass: ["btnRow"] }, [
                h("div", {
                  staticClass: [a.showOnOpenFalcon ? "chipActive" : "chip"],
                  on: { click: () => this.toggleVis(a, "openfalcon") }
                }, [h("text", { staticClass: [a.showOnOpenFalcon ? "chipTxtDark" : "chipTxt"] }, [a.showOnOpenFalcon ? "OF:显示" : "OF:隐藏"])]),
                h("div", {
                  staticClass: [a.showOnStock ? "chipActive" : "chip"],
                  on: { click: () => this.toggleVis(a, "stock") }
                }, [
                  h("text", { staticClass: [a.showOnStock ? "chipTxtDark" : "chipTxt"] }, [
                    a.lockedOnStock ? "原厂:锁定" : (a.showOnStock ? "原厂:显示" : "原厂:隐藏")
                  ])
                ])
              ])
            ])
          ])
        );
      }
    } else {
      const r = this.rtInfo || {};
      contentCards.push(
        h("div", { key: "about_main", staticClass: ["card"] }, [
          h("text", { staticClass: ["title"] }, ["OpenFalcon Runtime · " + (r.version || "1.0")]),
          h("text", { staticClass: ["sub"] }, [
            (r.deviceModel || r.shortModel || "Device") + " (" + (r.platformId || "") + ") · " + (r.osName || "")
          ]),
          h("text", { staticClass: ["sub"] }, [
            "渲染引擎: " + (r.renderer || "GLES2") + " · 分辨率 " + (r.screenWidth || 0) + "x" + (r.screenHeight || 0)
          ])
        ]),
        h("div", { key: "about_audio", staticClass: ["card"] }, [
          h("text", { staticClass: ["title"] }, ["音频混合器与虚拟化层 (VHAL 2.0)"]),
          h("text", { staticClass: ["sub"] }, [
            "支持 Sidecar 跨 glibc 共享内存混音、BlueALSA 蓝牙路由热切换、媒体会话联动与顶部通知横幅"
          ])
        ])
      );
    }

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["rail"] }, [
        h("div", { staticClass: ["railItems"] },
          railTabs.map((t) =>
            h("div", {
              key: t.k,
              staticClass: [this.activeTab === t.k ? "railBtnActive" : "railBtn"],
              on: { click: () => this.selectTab(t.k) }
            }, [
              h("text", { staticClass: [this.activeTab === t.k ? "railTxtActive" : "railTxt"] }, [t.label])
            ])
          )
        ),
        h("div", { staticClass: ["backBtn"], on: { click: () => this.goBack() } }, [
          h("text", { staticClass: ["backTxt"] }, ["返回桌面"])
        ])
      ]),
      h("scroller", { staticClass: ["pane"], attrs: { scrollDirection: "vertical" } }, contentCards)
    ]);
  }
};
