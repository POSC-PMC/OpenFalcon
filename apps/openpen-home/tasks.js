// SPDX-License-Identifier: MIT
import * as pm from "pm";

export default {
  name: "OpenPenTasks",
  data() {
    return {
      items: [],
      pollTimer: 0
    };
  },
  mounted() {
    this.reload();
    this.pollTimer = setInterval(() => this.reload(), 4000);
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
      let running = [];
      let installed = [];
      let audioSt = null;
      try {
        running = (pm.getRunningApps && pm.getRunningApps()) || [];
      } catch (_) {}
      try {
        installed = (pm.getInstalledPackages && pm.getInstalledPackages()) || [];
      } catch (_) {}
      try {
        audioSt = (pm.getAudioStatus && pm.getAudioStatus()) || null;
      } catch (_) {}

      const metaMap = {};
      if (Array.isArray(installed)) {
        for (let i = 0; i < installed.length; i++) {
          const pkg = installed[i];
          if (pkg && pkg.appid) metaMap[pkg.appid] = pkg;
        }
      }

      const list = [];
      if (Array.isArray(running)) {
        for (let i = 0; i < running.length; i++) {
          const r = running[i];
          if (!r || !r.appid || r.appid === "openpen-home") continue;
          const meta = metaMap[r.appid] || {};
          const isAudioPlaying = !!(r.playingAudio || (audioSt && audioSt.active && audioSt.playing && audioSt.appid === r.appid));
          const isAudioPaused = !isAudioPlaying && !!(audioSt && audioSt.active && audioSt.paused && audioSt.appid === r.appid);
          list.push({
            appid: r.appid,
            appName: meta.appName || r.appid,
            icon: meta.icon || "",
            version: meta.version || "1.0",
            playingAudio: isAudioPlaying,
            pausedAudio: isAudioPaused
          });
        }
      }
      this.items = list;
    },
    goBack() {
      if ($falcon.getCurrentPages().length > 1) {
        $falcon.finish();
      } else {
        $falcon.redirectTo("index");
      }
    },
    switchTo(item) {
      if (!item || !item.appid) return;
      pm.startApp(item.appid, "index");
    },
    closeOne(item) {
      if (!item || !item.appid) return;
      try {
        if (pm.stopApp) pm.stopApp(item.appid);
        $falcon.toast("已关闭 " + (item.appName || item.appid));
      } catch (_) {}
      this.reload();
    },
    closeAll() {
      const snap = this.items.slice();
      if (!snap.length) return;
      for (let i = 0; i < snap.length; i++) {
        try {
          if (pm.stopApp) pm.stopApp(snap[i].appid);
        } catch (_) {}
      }
      $falcon.toast("已关闭全部后台应用");
      this.reload();
      if (!this.items.length) {
        this.goBack();
      }
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#000000",
      flexDirection: "column"
    },
    header: {
      width: "100vw",
      height: "40px",
      flexShrink: "0",
      backgroundColor: "#000000",
      borderBottomWidth: "1px",
      borderColor: "#1c1c21",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      paddingLeft: "14px",
      paddingRight: "14px"
    },
    backBtn: {
      height: "28px",
      paddingLeft: "12px",
      paddingRight: "12px",
      backgroundColor: "#101014",
      borderRadius: "8px",
      borderWidth: "1px",
      borderColor: "#28282f",
      justifyContent: "center",
      alignItems: "center"
    },
    backTxt: {
      fontSize: "15px",
      color: "#f5f5f7"
    },
    titleTxt: {
      fontSize: "18px",
      fontWeight: "bold",
      color: "#f5f5f7"
    },
    clearAllBtn: {
      height: "28px",
      paddingLeft: "12px",
      paddingRight: "12px",
      backgroundColor: "#2a1215",
      borderRadius: "8px",
      borderWidth: "1px",
      borderColor: "#7a262c",
      justifyContent: "center",
      alignItems: "center"
    },
    clearAllTxt: {
      fontSize: "14px",
      fontWeight: "bold",
      color: "#ff6961"
    },
    headerPlaceholder: {
      width: "92px",
      height: "28px"
    },
    scroller: {
      width: "100vw",
      flex: "1",
      backgroundColor: "#000000",
      paddingLeft: "18px",
      paddingRight: "18px",
      paddingTop: "10px",
      paddingBottom: "12px"
    },
    emptyBox: {
      width: "100%",
      height: "186px",
      alignItems: "center",
      justifyContent: "center",
      flexDirection: "column"
    },
    emptyTitle: {
      fontSize: "19px",
      fontWeight: "bold",
      color: "#8e8e93"
    },
    emptyHint: {
      fontSize: "14px",
      color: "#636366",
      marginTop: "8px"
    },
    rowCard: {
      width: "100%",
      height: "62px",
      backgroundColor: "#0b0b0e",
      borderWidth: "1px",
      borderColor: "#222227",
      borderRadius: "12px",
      marginBottom: "8px",
      paddingLeft: "12px",
      paddingRight: "12px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    rowCardPlaying: {
      width: "100%",
      height: "62px",
      backgroundColor: "#09160f",
      borderWidth: "1px",
      borderColor: "#266841",
      borderRadius: "12px",
      marginBottom: "8px",
      paddingLeft: "12px",
      paddingRight: "12px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    leftInfo: {
      flexDirection: "row",
      alignItems: "center"
    },
    iconWrap: {
      width: "42px",
      height: "42px",
      backgroundColor: "#141418",
      borderRadius: "10px",
      borderWidth: "1px",
      borderColor: "#26262c",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "12px"
    },
    iconImg: {
      width: "34px",
      height: "34px",
      borderRadius: "8px"
    },
    iconGlyph: {
      fontSize: "18px",
      fontWeight: "bold",
      color: "#0a84ff"
    },
    textCol: {
      flexDirection: "column",
      justifyContent: "center"
    },
    appName: {
      fontSize: "17px",
      fontWeight: "bold",
      color: "#f5f5f7",
      maxLines: "1"
    },
    subPlaying: {
      fontSize: "13px",
      color: "#30d158",
      marginTop: "2px",
      maxLines: "1"
    },
    subResident: {
      fontSize: "13px",
      color: "#64d2ff",
      marginTop: "2px",
      maxLines: "1"
    },
    actions: {
      flexDirection: "row",
      alignItems: "center"
    },
    btnSwitch: {
      height: "32px",
      paddingLeft: "14px",
      paddingRight: "14px",
      backgroundColor: "#141419",
      borderWidth: "1px",
      borderColor: "#2c2c34",
      borderRadius: "8px",
      justifyContent: "center",
      alignItems: "center",
      marginRight: "8px"
    },
    btnSwitchTxt: {
      fontSize: "14px",
      color: "#f2f2f7"
    },
    btnClose: {
      height: "32px",
      paddingLeft: "14px",
      paddingRight: "14px",
      backgroundColor: "#2a1215",
      borderWidth: "1px",
      borderColor: "#7a262c",
      borderRadius: "8px",
      justifyContent: "center",
      alignItems: "center"
    },
    btnCloseTxt: {
      fontSize: "14px",
      fontWeight: "bold",
      color: "#ff6961"
    }
  },
  render(h) {
    const bodyChildren = this.items.length
      ? this.items.map((item) => {
          const statusTxt = item.playingAudio
            ? "♪ 正在后台播放音频"
            : (item.pausedAudio ? "❚❚ 音频已暂停 · 后台常驻" : ("● 后台常驻 · v" + item.version));
          return h("div", {
            key: item.appid,
            staticClass: [item.playingAudio ? "rowCardPlaying" : "rowCard"]
          }, [
            h("div", { staticClass: ["leftInfo"] }, [
              h("div", { staticClass: ["iconWrap"] }, [
                item.icon
                  ? h("image", { staticClass: ["iconImg"], attrs: { src: item.icon, resize: "contain" } })
                  : h("text", { staticClass: ["iconGlyph"] }, [(item.appName || "A").slice(0, 1)])
              ]),
              h("div", { staticClass: ["textCol"] }, [
                h("text", { staticClass: ["appName"] }, [item.appName]),
                h("text", { staticClass: [item.playingAudio ? "subPlaying" : "subResident"] }, [statusTxt])
              ])
            ]),
            h("div", { staticClass: ["actions"] }, [
              h("div", { staticClass: ["btnSwitch"], on: { click: () => this.switchTo(item) } }, [
                h("text", { staticClass: ["btnSwitchTxt"] }, ["切回"])
              ]),
              h("div", { staticClass: ["btnClose"], on: { click: () => this.closeOne(item) } }, [
                h("text", { staticClass: ["btnCloseTxt"] }, ["关闭"])
              ])
            ])
          ]);
        })
      : [
          h("div", { staticClass: ["emptyBox"] }, [
            h("text", { staticClass: ["emptyTitle"] }, ["暂无后台运行的应用"]),
            h("text", { staticClass: ["emptyHint"] }, ["应用切回桌面后可在此单独关闭或一键清理"])
          ])
        ];

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["header"] }, [
        h("div", { staticClass: ["backBtn"], on: { click: () => this.goBack() } }, [
          h("text", { staticClass: ["backTxt"] }, ["← 返回桌面"])
        ]),
        h("text", { staticClass: ["titleTxt"] }, ["后台应用 (" + this.items.length + ")"]),
        this.items.length > 0
          ? h("div", { staticClass: ["clearAllBtn"], on: { click: () => this.closeAll() } }, [
              h("text", { staticClass: ["clearAllTxt"] }, ["全部关闭"])
            ])
          : h("div", { staticClass: ["headerPlaceholder"] })
      ]),
      h("scroller", { staticClass: ["scroller"] }, bodyChildren)
    ]);
  }
};
