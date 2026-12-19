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

function computeTasksMetrics(rtInfo) {
  const scrW = Number(rtInfo && rtInfo.screenWidth) || 960;
  const scrH = Number(rtInfo && rtInfo.screenHeight) || 266;
  const compact = scrH < 250;
  if (compact) {
    const hdrH = 34;
    const padTop = 4;
    const cardH = Math.max(114, scrH - hdrH - padTop - 6);
    return {
      compact: true,
      headerStyle: { height: hdrH + "px", paddingLeft: "10px", paddingRight: "10px" },
      hdrTitleStyle: { fontSize: "14px" },
      hdrBtnStyle: { height: "26px", paddingLeft: "10px", paddingRight: "10px", borderRadius: "13px", marginLeft: "6px" },
      hdrBtnTxtStyle: { fontSize: "11px" },
      scrollerStyle: { paddingTop: padTop + "px", paddingLeft: "10px", paddingRight: "10px" },
      cardStyle: {
        width: (scrW < 700 ? 184 : 210) + "px",
        height: cardH + "px",
        borderRadius: "16px",
        paddingTop: "8px",
        paddingBottom: "8px",
        paddingLeft: "10px",
        paddingRight: "10px",
        marginRight: "8px"
      },
      iconWrapStyle: { width: "34px", height: "34px", borderRadius: "10px", marginRight: "8px" },
      iconImgStyle: { width: "26px", height: "26px", borderRadius: "8px" },
      iconGlyphStyle: { fontSize: "15px" },
      appNameStyle: { fontSize: "13px" },
      subStyle: { fontSize: "10px" },
      pinPillStyle: { height: "22px", borderRadius: "8px", paddingLeft: "8px", paddingRight: "8px" },
      pinTxtStyle: { fontSize: "10px" },
      actionBtnStyle: { height: "26px", borderRadius: "9px" },
      closeBtnStyle: { width: "48px", height: "26px", borderRadius: "9px" },
      actionTxtStyle: { fontSize: "11px" },
      audioBtnStyle: { marginLeft: "0px", marginRight: "5px", height: "26px", paddingLeft: "8px", paddingRight: "8px", borderRadius: "9px", backgroundColor: "#282b36" }
    };
  }
  const cardH = Math.min(194, scrH - 54);
  return {
    compact: false,
    headerStyle: {},
    hdrTitleStyle: {},
    hdrBtnStyle: {},
    hdrBtnTxtStyle: {},
    scrollerStyle: {},
    cardStyle: { width: "218px", height: cardH + "px" },
    iconWrapStyle: {},
    iconImgStyle: {},
    iconGlyphStyle: {},
    appNameStyle: {},
    subStyle: {},
    pinPillStyle: {},
    pinTxtStyle: {},
    actionBtnStyle: {},
    closeBtnStyle: {},
    actionTxtStyle: {},
    audioBtnStyle: { marginLeft: "0px", marginRight: "6px", height: "36px", paddingLeft: "10px", paddingRight: "10px", backgroundColor: "#282b36" }
  };
}

export default {
  name: "OpenFalconTasks",
  data() {
    return {
      rtInfo: ofMod.getRuntimeInfo ? ofMod.getRuntimeInfo() : {},
      items: [],
      pinnedCount: 0,
      maxPinned: (function () {
        const n = ofMod.getMaxPinnedApps ? Number(ofMod.getMaxPinnedApps()) : NaN;
        return (Number.isFinite(n) && n >= 0) ? n : 4;
      })(),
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
      let pinnedList = [];
      try { running = (pm.getRunningApps && pm.getRunningApps()) || []; } catch (_) {}
      try { installed = (pm.getInstalledPackages && pm.getInstalledPackages()) || []; } catch (_) {}
      try { ms = ofMod.getMediaSession ? ofMod.getMediaSession() : null; } catch (_) {}
      try { snap = ofMod.getSystemSnapshot ? ofMod.getSystemSnapshot() : null; } catch (_) {}
      try { pinnedList = (ofMod.getPinnedApps && ofMod.getPinnedApps()) || []; } catch (_) {}
      try {
        if (ofMod.getMaxPinnedApps) this.maxPinned = ofMod.getMaxPinnedApps();
      } catch (_) {}

      const pinnedMap = {};
      if (Array.isArray(pinnedList)) {
        for (let i = 0; i < pinnedList.length; i++) {
          if (pinnedList[i]) pinnedMap[pinnedList[i]] = true;
        }
      }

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
            pausedAudio: isAudioPaused,
            pinned: !!(r.pinned || pinnedMap[r.appid]),
            hasActiveServices: !!r.hasActiveServices,
            jsHeapBytes: Number(r.jsHeapBytes) || 0
          });
        }
      }
      this.items = list;
      this.pinnedCount = list.filter((it) => it.pinned).length;
    },
    formatMemMb(bytes) {
      const n = Number(bytes) || 0;
      if (n <= 0) return "";
      const mb = n / (1024 * 1024);
      return mb >= 1 ? mb.toFixed(1) + " MB" : Math.max(1, Math.round(n / 1024)) + " KB";
    },
    togglePin(item, e) {
      if (e && e.stopPropagation) e.stopPropagation();
      if (!item || !item.appid) return;
      this._lastCloseMs = Date.now();
      const setFn = ofMod.setAppPinned || pm.setAppPinned;
      if (!setFn) {
        $falcon.toast("当前系统不支持应用保活");
        return;
      }
      const next = !item.pinned;
      let res = null;
      try { res = setFn(item.appid, next); } catch (_) {}
      if (!res || !res.ok) {
        const msg = (res && res.error === "max_pinned_reached")
          ? ("最多同时保活 " + this.maxPinned + " 个应用")
          : "保活设置失败";
        $falcon.toast(msg);
      } else {
        $falcon.toast(res.pinned ? ("已锁定保活 " + item.appName) : ("已取消保活 " + item.appName));
      }
      this.reload();
    },
    goBack() {
      $falcon.finish();
    },
    switchTo(item) {
      if (!item || !item.appid) return;
      if (this._lastCloseMs && (Date.now() - this._lastCloseMs) < 280) return;
      pm.startApp(item.appid, "index");
    },
    toggleAudio(e) {
      if (e && e.stopPropagation) e.stopPropagation();
      ofMod.dispatchMediaControl("toggle", 0);
      setTimeout(() => this.reload(), 80);
    },
    closeOne(item) {
      if (!item || !item.appid) return;
      this._lastCloseMs = Date.now();
      try {
        if (pm.stopApp) pm.stopApp(item.appid);
        $falcon.toast("已关闭 " + (item.appName || item.appid));
      } catch (_) {}
      this.reload();
    },
    closeAll() {
      const snap = this.items.slice();
      if (!snap.length) return;
      this._lastCloseMs = Date.now();
      const toClose = snap.filter((it) => !it.pinned);
      const kept = snap.filter((it) => it.pinned);
      if (!toClose.length && kept.length) {
        $falcon.toast("保活应用已受保护，如需关闭请点卡片「结束」");
        return;
      }
      let closedCount = 0;
      for (let i = 0; i < toClose.length; i++) {
        try {
          if (pm.stopApp && pm.stopApp(toClose[i].appid)) closedCount += 1;
        } catch (_) {}
      }
      $falcon.toast(kept.length > 0
        ? ("已清理 " + closedCount + " 个任务，保留 " + kept.length + " 个保活应用")
        : "已清理全部后台任务");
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
      width: "218px",
      height: "194px",
      flexShrink: "0",
      borderRadius: "22px",
      backgroundColor: "#162921",
      borderWidth: "1px",
      borderColor: "#2f6e52",
      paddingTop: "14px",
      paddingBottom: "14px",
      paddingLeft: "14px",
      paddingRight: "14px",
      marginRight: "10px",
      flexDirection: "column",
      justifyContent: "space-between",
      "opacity:active": "0.85"
    },
    cardPinned: {
      width: "218px",
      height: "194px",
      flexShrink: "0",
      borderRadius: "22px",
      backgroundColor: "#211d15",
      borderWidth: "1px",
      borderColor: "#6e5322",
      paddingTop: "14px",
      paddingBottom: "14px",
      paddingLeft: "14px",
      paddingRight: "14px",
      marginRight: "10px",
      flexDirection: "column",
      justifyContent: "space-between",
      "opacity:active": "0.85"
    },
    pinPill: {
      height: "28px",
      borderRadius: "10px",
      backgroundColor: "#252834",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "center",
      "opacity:active": "0.75"
    },
    pinPillActive: {
      height: "28px",
      borderRadius: "10px",
      backgroundColor: "#3a2e16",
      borderWidth: "1px",
      borderColor: "#8a6726",
      paddingLeft: "10px",
      paddingRight: "10px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "center",
      "opacity:active": "0.75"
    },
    pinTxt: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#a8b0c4"
    },
    pinTxtActive: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffca62"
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
    statusSubPinned: {
      fontSize: "12px",
      fontWeight: "bold",
      color: "#ffca62",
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
    const m = computeTasksMetrics(this.rtInfo);
    const cards = this.items.map((item) => {
      const cardCls = item.playingAudio ? "cardPlaying" : (item.pinned ? "cardPinned" : "card");
      const subCls = item.playingAudio ? "statusSubPlaying" : (item.pinned ? "statusSubPinned" : "statusSub");
      const memTxt = this.formatMemMb(item.jsHeapBytes);
      const subTxt = item.playingAudio
        ? ("正在播放" + (memTxt ? " · " + memTxt : ""))
        : (item.pausedAudio
          ? ("媒体已暂停" + (memTxt ? " · " + memTxt : ""))
          : (item.pinned
            ? ("已保活" + (memTxt ? " · " + memTxt : " · 免清理"))
            : ("后台挂起" + (memTxt ? " · " + memTxt : (" · v" + item.version)))));
      return h("div", {
        key: item.appid,
        staticClass: [cardCls],
        style: m.cardStyle,
        on: { click: () => this.switchTo(item) }
      }, [
        h("div", { staticClass: ["cardTop"] }, [
          h("div", { staticClass: ["iconWrap"], style: m.iconWrapStyle }, [
            item.icon
              ? h("image", { staticClass: ["iconImg"], style: m.iconImgStyle, attrs: { src: item.icon, resize: "contain" } })
              : h("text", { staticClass: ["iconGlyph"], style: m.iconGlyphStyle }, [(item.appName || "A").slice(0, 1)])
          ]),
          h("div", { staticClass: ["cardTitles"] }, [
            h("text", { staticClass: ["appName"], style: m.appNameStyle }, [item.appName]),
            h("text", { staticClass: [subCls], style: m.subStyle }, [subTxt])
          ])
        ]),
        h("div", {
          staticClass: [item.pinned ? "pinPillActive" : "pinPill"],
          style: m.pinPillStyle,
          on: { click: (e) => this.togglePin(item, e) }
        }, [
          h("text", {
            staticClass: [item.pinned ? "pinTxtActive" : "pinTxt"],
            style: m.pinTxtStyle
          }, [item.pinned ? "★ 已保活 · 免清理" : "☆ 设为保活"])
        ]),
        h("div", { staticClass: ["cardBtns"] }, [
          h("div", {
            staticClass: ["primaryBtn"],
            style: m.actionBtnStyle,
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); this.switchTo(item); } }
          }, [h("text", { staticClass: ["primaryTxt"], style: m.actionTxtStyle }, ["切换"])]),
          (item.playingAudio || item.pausedAudio) ? h("div", {
            staticClass: ["btnTonal"],
            style: m.audioBtnStyle,
            on: { click: (e) => this.toggleAudio(e) }
          }, [h("text", { staticClass: ["btnTxt"], style: m.actionTxtStyle }, [item.playingAudio ? "暂停" : "播放"])]) : null,
          h("div", {
            staticClass: ["closeBtn"],
            style: m.closeBtnStyle,
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); this.closeOne(item); } }
          }, [h("text", { staticClass: ["btnDangerTxt"], style: m.actionTxtStyle }, ["结束"])])
        ])
      ]);
    });

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["header"], style: m.headerStyle }, [
        h("text", { staticClass: ["hdrTitle"], style: m.hdrTitleStyle }, [
          "后台任务 (" + this.items.length + ")" + (this.pinnedCount > 0 ? (" · 保活 " + this.pinnedCount + "/" + this.maxPinned) : "")
        ]),
        h("div", { staticClass: ["hdrActions"] }, [
          this.items.length > 0 ? h("div", { staticClass: ["btnDanger"], style: m.hdrBtnStyle, on: { click: () => this.closeAll() } }, [
            h("text", { staticClass: ["btnDangerTxt"], style: m.hdrBtnTxtStyle }, ["全部清理"])
          ]) : null,
          h("div", { staticClass: ["btnTonal"], style: m.hdrBtnStyle, on: { click: () => this.goBack() } }, [
            h("text", { staticClass: ["btnTxt"], style: m.hdrBtnTxtStyle }, ["返回"])
          ])
        ])
      ]),
      cards.length
        ? h("scroller", { staticClass: ["scroller"], style: m.scrollerStyle, attrs: { scrollDirection: "horizontal" } }, cards)
        : h("div", { staticClass: ["emptyBox"] }, [h("text", { staticClass: ["emptyTxt"] }, ["当前没有后台运行的应用"])])
    ]);
  }
};
