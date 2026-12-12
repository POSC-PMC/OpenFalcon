// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";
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
    },
    reload() {
      let running = [];
      let installed = [];
      let ms = null;
      try { running = (pm.getRunningApps && pm.getRunningApps()) || []; } catch (_) {}
      try { installed = (pm.getInstalledPackages && pm.getInstalledPackages()) || []; } catch (_) {}
      try { ms = ofMod.getMediaSession ? ofMod.getMediaSession() : null; } catch (_) {}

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
          if (!r || !r.appid || r.appid === "openpen-home" || r.appid === "openfalcon-sysui") continue;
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
      backgroundColor: "#0c0f16",
      flexDirection: "column"
    },
    header: {
      width: "100%",
      height: "42px",
      flexShrink: "0",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between",
      paddingLeft: "12px",
      paddingRight: "12px",
      borderBottomWidth: "1px",
      borderColor: "#1f2533"
    },
    hdrTitle: {
      fontSize: "16px",
      fontWeight: "bold",
      color: "#eff2fb"
    },
    hdrActions: {
      flexDirection: "row",
      alignItems: "center"
    },
    btnTonal: {
      height: "28px",
      paddingLeft: "12px",
      paddingRight: "12px",
      borderRadius: "14px",
      backgroundColor: "#232a38",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "8px"
    },
    btnDanger: {
      height: "28px",
      paddingLeft: "12px",
      paddingRight: "12px",
      borderRadius: "14px",
      backgroundColor: "#4a2428",
      alignItems: "center",
      justifyContent: "center",
      marginLeft: "8px"
    },
    btnTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#e2e6f2"
    },
    btnDangerTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffb4ab"
    },
    scroller: {
      flex: "1",
      width: "100%",
      paddingTop: "10px",
      paddingLeft: "12px",
      paddingRight: "12px"
    },
    card: {
      width: "194px",
      height: "192px",
      flexShrink: "0",
      borderRadius: "20px",
      backgroundColor: "#171c26",
      borderWidth: "1px",
      borderColor: "#2a3244",
      paddingTop: "12px",
      paddingBottom: "12px",
      paddingLeft: "12px",
      paddingRight: "12px",
      marginRight: "10px",
      flexDirection: "column",
      justifyContent: "space-between"
    },
    cardPlaying: {
      width: "194px",
      height: "192px",
      flexShrink: "0",
      borderRadius: "20px",
      backgroundColor: "#142921",
      borderWidth: "1px",
      borderColor: "#36b877",
      paddingTop: "12px",
      paddingBottom: "12px",
      paddingLeft: "12px",
      paddingRight: "12px",
      marginRight: "10px",
      flexDirection: "column",
      justifyContent: "space-between"
    },
    cardTop: {
      flexDirection: "row",
      alignItems: "center"
    },
    iconWrap: {
      width: "48px",
      height: "48px",
      borderRadius: "14px",
      backgroundColor: "#232a3a",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "10px",
      flexShrink: "0"
    },
    iconImg: {
      width: "40px",
      height: "40px",
      borderRadius: "10px"
    },
    iconGlyph: {
      fontSize: "20px",
      fontWeight: "bold",
      color: "#a8c7fa"
    },
    cardTitles: {
      flex: "1",
      flexDirection: "column"
    },
    appName: {
      fontSize: "15px",
      fontWeight: "bold",
      color: "#f0f3fc",
      maxLines: "1"
    },
    statusSub: {
      fontSize: "12px",
      color: "#9aa4b8",
      marginTop: "2px",
      maxLines: "1"
    },
    statusSubPlaying: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#7ee89d",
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
      height: "34px",
      borderRadius: "12px",
      backgroundColor: "#a8c7fa",
      alignItems: "center",
      justifyContent: "center",
      marginRight: "8px"
    },
    primaryTxt: {
      fontSize: "13px",
      fontWeight: "bold",
      color: "#092140"
    },
    closeBtn: {
      width: "62px",
      height: "34px",
      borderRadius: "12px",
      backgroundColor: "#472227",
      alignItems: "center",
      justifyContent: "center"
    },
    emptyBox: {
      flex: "1",
      alignItems: "center",
      justifyContent: "center"
    },
    emptyTxt: {
      fontSize: "15px",
      color: "#8892a8"
    }
  },
  render(h) {
    const cards = this.items.map((item) => {
      const cardCls = item.playingAudio ? "cardPlaying" : "card";
      const subCls = item.playingAudio ? "statusSubPlaying" : "statusSub";
      const subTxt = item.playingAudio ? "正在播放" : (item.pausedAudio ? "媒体已暂停" : ("后台常驻 · v" + item.version));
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
          }, [h("text", { staticClass: ["primaryTxt"] }, ["切换进入"])]),
          (item.playingAudio || item.pausedAudio) ? h("div", {
            staticClass: ["btnTonal"],
            style: { marginLeft: "0px", marginRight: "6px", height: "34px", paddingLeft: "10px", paddingRight: "10px" },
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
        h("text", { staticClass: ["hdrTitle"] }, ["后台任务管理 (" + this.items.length + ")"]),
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
