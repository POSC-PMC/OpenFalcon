// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";
import * as pm from "pm";

function isSystemShellId(appid, snap) {
  if (!appid) return true;
  if (appid === "openpen-home" || appid === "openfalcon-sysui" ||
      appid === "8080222437664451" || appid === "8080222501178405" ||
      appid === "8080282888534774" || appid === "8001666679481944") {
    return true;
  }
  if (snap) {
    if (appid === snap.homeAppId || appid === snap.topPanelAppId || appid === snap.stockHomeAppId) {
      return true;
    }
  }
  return false;
}

export default {
  name: "OpenFalconTasks",
  data() {
    return {
      items: [],
      pollTimer: 0
    };
  },
  mounted() {
    this.reload();
    this.pollTimer = setInterval(() => this.reload(), 2500);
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
      if (!this.pollTimer) {
        this.pollTimer = setInterval(() => this.reload(), 2500);
      }
    },
    onHide() {
      if (this.pollTimer) {
        clearInterval(this.pollTimer);
        this.pollTimer = 0;
      }
    },
    reload() {
      let running = [];
      let installed = [];
      let ms = null;
      let snap = null;
      try { running = (pm.getRunningApps && pm.getRunningApps()) || []; } catch (_) {}
      try { installed = (pm.getInstalledPackages && pm.getInstalledPackages()) || []; } catch (_) {}
      try { ms = ofMod.getMediaSession ? ofMod.getMediaSession() : null; } catch (_) {}
      try { snap = ofMod.getSystemSnapshot ? ofMod.getSystemSnapshot() : null; } catch (_) {}

      const metaMap = {};
      if (Array.isArray(installed)) {
        for (let i = 0; i < installed.length; i++) {
          const pkg = installed[i];
          if (pkg && pkg.appid) metaMap[pkg.appid] = pkg;
        }
      }
      const visIconMap = {};
      try {
        const vlist = ofMod.listAppsWithVisibility ? ofMod.listAppsWithVisibility() : [];
        if (Array.isArray(vlist)) {
          for (let i = 0; i < vlist.length; i++) {
            if (vlist[i] && vlist[i].appid && vlist[i].icon) {
              visIconMap[vlist[i].appid] = vlist[i].icon;
            }
          }
        }
      } catch (_) {}

      const list = [];
      if (Array.isArray(running)) {
        for (let i = 0; i < running.length; i++) {
          const r = running[i];
          if (!r || isSystemShellId(r.appid, snap)) continue;
          const meta = metaMap[r.appid] || {};
          const isAudioPlaying = !!(r.playingAudio || (ms && ms.active && ms.playing && ms.appId === r.appid));
          const isAudioPaused = !isAudioPlaying && !!(ms && ms.active && ms.paused && ms.appId === r.appid);
          let rawIcon = visIconMap[r.appid] || meta.icon || "";
          if (rawIcon && rawIcon.charAt(0) === "/") rawIcon = "file://" + rawIcon;
          else if (rawIcon && rawIcon.indexOf("://") < 0 && (meta.installPath || meta.path)) {
            const base = (meta.installPath || meta.path).replace(/\/$/, "");
            rawIcon = "file://" + base + "/" + rawIcon;
          }
          list.push({
            appid: r.appid,
            appName: meta.appName || r.appid,
            icon: rawIcon,
            version: meta.version || "1.0",
            playingAudio: isAudioPlaying,
            pausedAudio: isAudioPaused
          });
        }
      }
      this.items = list;
    },
    goBack() {
      $falcon.finish();
    },
    switchTo(item) {
      if (!item || !item.appid) return;
      pm.startApp(item.appid, "index");
    },
    toggleAudio(e) {
      if (e && e.stopPropagation) e.stopPropagation();
      ofMod.dispatchMediaControl("toggle", 0);
      setTimeout(() => this.reload(), 80);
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
      $falcon.toast("已清理全部后台任务");
      this.reload();
      if (!this.items.length) this.goBack();
    }
  },
  style: {
    root: {
      width: "100vw",
      height: "100vh",
      backgroundColor: "#08090d",
      flexDirection: "column"
    },
    header: {
      width: "100%",
      height: "44px",
      flexShrink: "0",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      paddingLeft: "14px",
      paddingRight: "14px"
    },
    hdrTitle: {
      fontSize: "16px",
      fontWeight: "bold",
      color: "#f2f4f8"
    },
    hdrActions: {
      flexDirection: "row",
      alignItems: "center"
    },
    btnTonal: {
      height: "34px",
      paddingLeft: "14px",
      paddingRight: "14px",
      borderRadius: "17px",
      backgroundColor: "#1c1e26",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "8px",
      "opacity:active": "0.75"
    },
    btnDanger: {
      height: "34px",
      paddingLeft: "14px",
      paddingRight: "14px",
      borderRadius: "17px",
      backgroundColor: "#3d1e23",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "8px",
      "opacity:active": "0.75"
    },
    btnTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#e6ebf5"
    },
    btnDangerTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#ff9d96"
    },
    scroller: {
      flex: "1",
      width: "100%",
      paddingTop: "6px",
      paddingLeft: "14px",
      paddingRight: "14px"
    },
    card: {
      width: "198px",
      height: "194px",
      flexShrink: "0",
      borderRadius: "22px",
      backgroundColor: "#1c1e26",
      paddingTop: "14px",
      paddingBottom: "14px",
      paddingLeft: "14px",
      paddingRight: "14px",
      marginRight: "10px",
      flexDirection: "column",
      justifyContent: "space-between",
      "opacity:active": "0.85"
    },
    cardPlaying: {
      width: "198px",
      height: "194px",
      flexShrink: "0",
      borderRadius: "22px",
      backgroundColor: "#162921",
      paddingTop: "14px",
      paddingBottom: "14px",
      paddingLeft: "14px",
      paddingRight: "14px",
      marginRight: "10px",
      flexDirection: "column",
      justifyContent: "space-between",
      "opacity:active": "0.85"
    },
    cardTop: {
      flexDirection: "row",
      alignItems: "center"
    },
    iconWrap: {
      width: "48px",
      height: "48px",
      borderRadius: "14px",
      backgroundColor: "#282b36",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "10px",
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
      color: "#0a84ff"
    },
    cardTitles: {
      flex: "1",
      flexDirection: "column"
    },
    appName: {
      fontSize: "15px",
      fontWeight: "bold",
      color: "#f2f4f8",
      maxLines: "1"
    },
    statusSub: {
      fontSize: "12px",
      color: "#8e95a8",
      marginTop: "2px",
      maxLines: "1"
    },
    statusSubPlaying: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#34c759",
      marginTop: "2px",
      maxLines: "1"
    },
    cardBtns: {
      flexDirection: "row",
      justifyContent: "space-between",
      alignItems: "center"
    },
    primaryBtn: {
      flex: "1",
      height: "36px",
      borderRadius: "14px",
      backgroundColor: "#0a84ff",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px",
      "opacity:active": "0.75"
    },
    primaryTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#ffffff"
    },
    closeBtn: {
      width: "62px",
      height: "36px",
      borderRadius: "14px",
      backgroundColor: "#3d1e23",
      alignItems: "center",
      justifyContent: "center",
      "opacity:active": "0.75"
    },
    emptyBox: {
      flex: "1",
      alignItems: "center",
      justifyContent: "center"
    },
    emptyTxt: {
      fontSize: "14px",
      color: "#6e7588"
    }
  },
  render(h) {
    const cards = this.items.map((item) => {
      const cardCls = item.playingAudio ? "cardPlaying" : "card";
      const subCls = item.playingAudio ? "statusSubPlaying" : "statusSub";
      const subTxt = item.playingAudio ? "正在播放" : (item.pausedAudio ? "媒体已暂停" : ("v" + item.version));
      return h("div", {
        key: item.appid,
        staticClass: [cardCls],
        on: { click: () => this.switchTo(item) }
      }, [
        h("div", { staticClass: ["cardTop"] }, [
          h("div", { staticClass: ["iconWrap"] }, [
            item.icon
              ? h("image", { staticClass: ["iconImg"], attrs: { src: item.icon, resize: "contain" } })
              : h("text", { staticClass: ["iconGlyph"] }, [(item.appName || "A").slice(0, 1)])
          ]),
          h("div", { staticClass: ["cardTitles"] }, [
            h("text", { staticClass: ["appName"] }, [item.appName]),
            h("text", { staticClass: [subCls] }, [subTxt])
          ])
        ]),
        h("div", { staticClass: ["cardBtns"] }, [
          h("div", {
            staticClass: ["primaryBtn"],
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); this.switchTo(item); } }
          }, [h("text", { staticClass: ["primaryTxt"] }, ["切换"])]),
          (item.playingAudio || item.pausedAudio) ? h("div", {
            staticClass: ["btnTonal"],
            style: { marginLeft: "0px", marginRight: "6px", height: "36px", paddingLeft: "10px", paddingRight: "10px", backgroundColor: "#282b36" },
            on: { click: (e) => this.toggleAudio(e) }
          }, [h("text", { staticClass: ["btnTxt"] }, [item.playingAudio ? "暂停" : "播放"])]) : null,
          h("div", {
            staticClass: ["closeBtn"],
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); this.closeOne(item); } }
          }, [h("text", { staticClass: ["btnDangerTxt"] }, ["结束"])])
        ])
      ]);
    });

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["header"] }, [
        h("text", { staticClass: ["hdrTitle"] }, ["后台任务 (" + this.items.length + ")"]),
        h("div", { staticClass: ["hdrActions"] }, [
          this.items.length > 0 ? h("div", { staticClass: ["btnDanger"], on: { click: () => this.closeAll() } }, [
            h("text", { staticClass: ["btnDangerTxt"] }, ["全部清理"])
          ]) : null,
          h("div", { staticClass: ["btnTonal"], on: { click: () => this.goBack() } }, [
            h("text", { staticClass: ["btnTxt"] }, ["返回"])
          ])
        ])
      ]),
      cards.length
        ? h("scroller", { staticClass: ["scroller"], attrs: { scrollDirection: "horizontal" } }, cards)
        : h("div", { staticClass: ["emptyBox"] }, [h("text", { staticClass: ["emptyTxt"] }, ["当前没有后台运行的应用"])])
    ]);
  }
};
