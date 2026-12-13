// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";
import * as pm from "pm";

function fmtMs(ms) {
  const sec = Math.max(0, Math.floor((ms || 0) / 1000));
  const m = Math.floor(sec / 60);
  const s = sec % 60;
  return (m < 10 ? "0" + m : String(m)) + ":" + (s < 10 ? "0" + s : String(s));
}

function clampInt(v, minV, maxV) {
  const n = Math.round(Number(v));
  if (!isFinite(n)) return minV;
  return Math.max(minV, Math.min(maxV, n));
}

function computeMetrics(rawW, rawH) {
  const scrW = Math.max(320, Math.round(Number(rawW) || 960));
  const scrH = Math.max(140, Math.round(Number(rawH) || 266));
  const compact = scrH < 210 || scrW < 720;

  const padX = scrW >= 900 ? 12 : (scrW >= 750 ? 10 : 8);
  const padTop = compact ? 4 : 6;
  const padBottom = compact ? 2 : 4;
  const hdrH = compact ? 22 : 28;
  const hdrGap = compact ? 4 : 6;
  const handleH = compact ? 10 : 14;
  const handleGap = compact ? 2 : 4;
  const bodyH = Math.max(96, scrH - padTop - padBottom - hdrH - hdrGap - handleH - handleGap);

  const gapY = compact ? 6 : 10;
  const gapX = scrW >= 900 ? 12 : (scrW >= 750 ? 10 : 8);
  const tileGap = scrW >= 900 ? 10 : (scrW >= 750 ? 8 : 6);
  const rowH = Math.floor((bodyH - gapY) / 2);

  const innerW = scrW - padX * 2;
  const availP0 = innerW - gapX * 2;
  const leftW = Math.round(availP0 * 0.34);
  const rightW = Math.round(availP0 * 0.27);
  const midW = availP0 - leftW - rightW;
  const tileW = Math.floor((leftW - tileGap) / 2);
  const actW = Math.floor((rightW - tileGap) / 2);

  const backW = scrW >= 900 ? 74 : (scrW >= 750 ? 64 : 52);
  const availP1 = innerW - backW - gapX * 2;
  const mediaW = Math.round(availP1 * 0.43);
  const notifW = availP1 - mediaW;

  const iconSize = compact ? 18 : 22;
  const tileBadgeSize = compact ? 28 : 34;
  const actIconSize = compact ? 20 : 24;
  const sliderIconSize = compact ? 22 : 26;
  const sliderBadgeSize = compact ? 32 : 40;

  return {
    scrW,
    scrH,
    compact,
    padX,
    padTop,
    padBottom,
    hdrH,
    hdrGap,
    handleH,
    handleGap,
    bodyH,
    gapX,
    gapY,
    tileGap,
    rowH,
    innerW,
    leftW,
    midW,
    rightW,
    tileW,
    actW,
    backW,
    mediaW,
    notifW,
    cardRad: compact ? 14 : 20,
    sliderRad: compact ? 16 : 22,
    iconSize,
    tileBadgeSize,
    actIconSize,
    sliderIconSize,
    sliderBadgeSize
  };
}

function drawVectorIcon(canvasEl, kind, color, size) {
  if (!canvasEl || typeof canvasEl.getContext !== "function") return;
  const key = kind + "|" + color + "|" + size;
  if (canvasEl._ofIconKey === key) return;
  canvasEl._ofIconKey = key;

  const ctx = canvasEl.getContext("2d");
  if (!ctx) return;

  const s = size;
  const u = s / 24.0;
  ctx.clearRect(0, 0, s, s);
  ctx.save();
  ctx.fillStyle = color;
  ctx.strokeStyle = color;

  const dot = (x, y, r) => {
    ctx.beginPath();
    ctx.arc(x * u, y * u, r * u, 0, Math.PI * 2, false);
    ctx.fill();
  };

  const lw = (w) => {
    ctx.lineWidth = Math.max(1.4, w * u);
  };

  if (kind === "wifi" || kind === "wifi-off") {
    dot(12, 18.2, 1.8);
    lw(2.1);
    ctx.beginPath();
    ctx.arc(12 * u, 18.2 * u, 5.2 * u, -2.35, -0.79, false);
    ctx.stroke();
    ctx.beginPath();
    ctx.arc(12 * u, 18.2 * u, 9.0 * u, -2.35, -0.79, false);
    ctx.stroke();
    ctx.beginPath();
    ctx.arc(12 * u, 18.2 * u, 12.8 * u, -2.32, -0.82, false);
    ctx.stroke();
    if (kind === "wifi-off") {
      lw(2.3);
      ctx.beginPath();
      ctx.moveTo(4 * u, 4 * u);
      ctx.lineTo(20 * u, 20 * u);
      ctx.stroke();
    }
  } else if (kind === "bt" || kind === "bt-off") {
    lw(2.0);
    ctx.beginPath();
    ctx.moveTo(7 * u, 7.5 * u);
    ctx.lineTo(16.5 * u, 16.5 * u);
    ctx.lineTo(12 * u, 20.5 * u);
    ctx.lineTo(12 * u, 3.5 * u);
    ctx.lineTo(16.5 * u, 7.5 * u);
    ctx.lineTo(7 * u, 16.5 * u);
    ctx.stroke();
    if (kind === "bt-off") {
      lw(2.2);
      ctx.beginPath();
      ctx.moveTo(4 * u, 4 * u);
      ctx.lineTo(20 * u, 20 * u);
      ctx.stroke();
    }
  } else if (kind === "speaker" || kind === "vol-0" || kind === "vol-1" || kind === "vol-2" || kind === "vol-3") {
    // Speaker cone
    ctx.beginPath();
    ctx.moveTo(3 * u, 9.2 * u);
    ctx.lineTo(7.4 * u, 9.2 * u);
    ctx.lineTo(12.6 * u, 4.8 * u);
    ctx.lineTo(12.6 * u, 19.2 * u);
    ctx.lineTo(7.4 * u, 14.8 * u);
    ctx.lineTo(3 * u, 14.8 * u);
    ctx.closePath();
    ctx.fill();

    if (kind === "vol-0") {
      lw(2.1);
      ctx.beginPath();
      ctx.moveTo(15.5 * u, 9.0 * u);
      ctx.lineTo(20.5 * u, 15.0 * u);
      ctx.moveTo(20.5 * u, 9.0 * u);
      ctx.lineTo(15.5 * u, 15.0 * u);
      ctx.stroke();
    } else {
      lw(2.0);
      const level = kind === "vol-1" ? 1 : (kind === "vol-2" ? 2 : 3);
      if (level >= 1) {
        ctx.beginPath();
        ctx.arc(13.2 * u, 12 * u, 3.6 * u, -0.82, 0.82, false);
        ctx.stroke();
      }
      if (level >= 2) {
        ctx.beginPath();
        ctx.arc(13.2 * u, 12 * u, 6.4 * u, -0.82, 0.82, false);
        ctx.stroke();
      }
      if (level >= 3) {
        ctx.beginPath();
        ctx.arc(13.2 * u, 12 * u, 9.2 * u, -0.78, 0.78, false);
        ctx.stroke();
      }
    }
  } else if (kind === "sun") {
    dot(12, 12, 4.4);
    lw(2.0);
    for (let i = 0; i < 8; i++) {
      const ang = (i * Math.PI) / 4;
      const r1 = 6.8 * u;
      const r2 = 10.0 * u;
      ctx.beginPath();
      ctx.moveTo(12 * u + Math.cos(ang) * r1, 12 * u + Math.sin(ang) * r1);
      ctx.lineTo(12 * u + Math.cos(ang) * r2, 12 * u + Math.sin(ang) * r2);
      ctx.stroke();
    }
  } else if (kind === "grip") {
    lw(2.1);
    ctx.beginPath();
    ctx.arc(12 * u, 12 * u, 7.5 * u, -2.3, 1.4, false);
    ctx.stroke();
    // Arrowhead at top-right of arc
    ctx.beginPath();
    ctx.moveTo(18.5 * u, 5.2 * u);
    ctx.lineTo(19.6 * u, 10.6 * u);
    ctx.lineTo(14.3 * u, 9.4 * u);
    ctx.closePath();
    ctx.fill();
    dot(12, 12, 2.1);
  } else if (kind === "shell") {
    lw(2.0);
    ctx.strokeRect(3.5 * u, 5 * u, 11.5 * u, 9.5 * u);
    ctx.fillRect(9.0 * u, 10.0 * u, 11.5 * u, 9.5 * u);
  } else if (kind === "home") {
    ctx.beginPath();
    ctx.moveTo(12 * u, 3.2 * u);
    ctx.lineTo(21 * u, 10.8 * u);
    ctx.lineTo(18.4 * u, 10.8 * u);
    ctx.lineTo(18.4 * u, 20.0 * u);
    ctx.lineTo(14.0 * u, 20.0 * u);
    ctx.lineTo(14.0 * u, 14.2 * u);
    ctx.lineTo(10.0 * u, 14.2 * u);
    ctx.lineTo(10.0 * u, 20.0 * u);
    ctx.lineTo(5.6 * u, 20.0 * u);
    ctx.lineTo(5.6 * u, 10.8 * u);
    ctx.lineTo(3 * u, 10.8 * u);
    ctx.closePath();
    ctx.fill();
  } else if (kind === "tasks") {
    lw(2.0);
    ctx.strokeRect(4 * u, 5 * u, 11 * u, 11 * u);
    ctx.fillRect(9.5 * u, 9.5 * u, 10.5 * u, 10.5 * u);
  } else if (kind === "settings") {
    lw(2.5);
    ctx.beginPath();
    ctx.arc(12 * u, 12 * u, 5.4 * u, 0, Math.PI * 2, false);
    ctx.stroke();
    lw(2.6);
    for (let i = 0; i < 8; i++) {
      const ang = (i * Math.PI) / 4;
      ctx.beginPath();
      ctx.moveTo(12 * u + Math.cos(ang) * 6.6 * u, 12 * u + Math.sin(ang) * 6.6 * u);
      ctx.lineTo(12 * u + Math.cos(ang) * 9.8 * u, 12 * u + Math.sin(ang) * 9.8 * u);
      ctx.stroke();
    }
  } else if (kind === "note") {
    dot(8.2, 17.5, 2.7);
    dot(16.8, 15.6, 2.7);
    lw(2.2);
    ctx.beginPath();
    ctx.moveTo(10.4 * u, 17.2 * u);
    ctx.lineTo(10.4 * u, 6.2 * u);
    ctx.lineTo(19.0 * u, 4.4 * u);
    ctx.lineTo(19.0 * u, 15.3 * u);
    ctx.stroke();
    lw(2.8);
    ctx.beginPath();
    ctx.moveTo(10.4 * u, 6.8 * u);
    ctx.lineTo(19.0 * u, 5.0 * u);
    ctx.stroke();
  } else if (kind === "bell") {
    ctx.beginPath();
    ctx.arc(12 * u, 10.2 * u, 5.2 * u, Math.PI, 0, false);
    ctx.lineTo(17.5 * u, 15.2 * u);
    ctx.lineTo(19.4 * u, 17.2 * u);
    ctx.lineTo(4.6 * u, 17.2 * u);
    ctx.lineTo(6.5 * u, 15.2 * u);
    ctx.closePath();
    ctx.fill();
    dot(12, 19.3, 1.9);
    dot(12, 4.1, 1.2);
  } else if (kind === "back") {
    lw(2.6);
    ctx.beginPath();
    ctx.moveTo(15.5 * u, 5.5 * u);
    ctx.lineTo(8.5 * u, 12 * u);
    ctx.lineTo(15.5 * u, 18.5 * u);
    ctx.stroke();
  } else if (kind === "prev") {
    ctx.fillRect(5.0 * u, 6.2 * u, 2.4 * u, 11.6 * u);
    ctx.beginPath();
    ctx.moveTo(18.5 * u, 6.2 * u);
    ctx.lineTo(9.2 * u, 12.0 * u);
    ctx.lineTo(18.5 * u, 17.8 * u);
    ctx.closePath();
    ctx.fill();
  } else if (kind === "next") {
    ctx.fillRect(16.6 * u, 6.2 * u, 2.4 * u, 11.6 * u);
    ctx.beginPath();
    ctx.moveTo(5.5 * u, 6.2 * u);
    ctx.lineTo(14.8 * u, 12.0 * u);
    ctx.lineTo(5.5 * u, 17.8 * u);
    ctx.closePath();
    ctx.fill();
  } else if (kind === "play") {
    ctx.beginPath();
    ctx.moveTo(7.2 * u, 5.2 * u);
    ctx.lineTo(19.2 * u, 12.0 * u);
    ctx.lineTo(7.2 * u, 18.8 * u);
    ctx.closePath();
    ctx.fill();
  } else if (kind === "pause") {
    ctx.fillRect(6.4 * u, 5.5 * u, 3.8 * u, 13.0 * u);
    ctx.fillRect(13.8 * u, 5.5 * u, 3.8 * u, 13.0 * u);
  } else if (kind === "stop") {
    ctx.fillRect(6.5 * u, 6.5 * u, 11.0 * u, 11.0 * u);
  }

  ctx.restore();
}

export default {
  name: "OpenFalconControlShade",
  data() {
    let initW = 960;
    let initH = 266;
    try {
      const rt = ofMod.getRuntimeInfo ? ofMod.getRuntimeInfo() : null;
      if (rt && rt.screenWidth) initW = rt.screenWidth;
      if (rt && rt.screenHeight) initH = rt.screenHeight;
    } catch (_) {}

    return {
      scrW: initW,
      scrH: initH,
      pageIndex: 0,
      displayVolume: 65,
      displayBrightness: 80,
      volLockUntil: 0,
      briLockUntil: 0,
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
    this.syncScreenMetrics();
    this.refresh();
    this.pollTimer = setInterval(() => this.refresh(), 1000);
    this.$nextTick(() => this.renderIcons());
  },
  updated() {
    this.$nextTick(() => this.renderIcons());
  },
  beforeDestroy() {
    if (this.pollTimer) {
      clearInterval(this.pollTimer);
      this.pollTimer = 0;
    }
  },
  methods: {
    syncScreenMetrics() {
      try {
        const rt = ofMod.getRuntimeInfo ? ofMod.getRuntimeInfo() : null;
        if (rt && rt.screenWidth > 0 && rt.screenHeight > 0) {
          this.scrW = rt.screenWidth;
          this.scrH = rt.screenHeight;
        }
      } catch (_) {}
    },
    onShow() {
      this.syncScreenMetrics();
      this.pageIndex = 0;
      this.refresh();
      try { ofMod.markNotificationsRead(); } catch (_) {}
      if (!this.pollTimer) {
        this.pollTimer = setInterval(() => this.refresh(), 1000);
      }
      this.$nextTick(() => this.renderIcons());
    },
    onHide() {
      if (this.pollTimer) {
        clearInterval(this.pollTimer);
        this.pollTimer = 0;
      }
    },
    refresh() {
      const now = Date.now();
      try {
        const s = ofMod.getSystemSnapshot();
        if (s) {
          this.snap = s;
          if (now >= this.volLockUntil && typeof s.volume === "number") {
            this.displayVolume = clampInt(s.volume, 0, 100);
          }
          if (now >= this.briLockUntil && typeof s.brightness === "number") {
            this.displayBrightness = clampInt(s.brightness, 5, 100);
          }
        }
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
    renderIcons() {
      const refs = this.$refs || {};
      const m = computeMetrics(this.scrW, this.scrH);
      const s = this.snap || {};
      const wifiObj = s.wifi || {};
      const btObj = s.bluetooth || {};
      const route = s.audioRoute || {};
      const ms = s.mediaSession || {};

      const wifiOn = !!wifiObj.connected || !!wifiObj.enabled;
      const btOn = !!route.btConnected || !!btObj.enabled;
      const routeSpeakerOverride = !!route.btConnected && !!route.manualSpeakerOverride;
      const gripRight = s.gripHand === "right";
      const isPlaying = !!ms.active && !!ms.playing && !ms.paused;

      const volVal = this.displayVolume;
      const volKind = volVal <= 0 ? "vol-0" : (volVal <= 33 ? "vol-1" : (volVal <= 66 ? "vol-2" : "vol-3"));

      const btKind = routeSpeakerOverride ? "speaker" : (btOn ? "bt" : "bt-off");
      const btActive = btOn && !route.manualSpeakerOverride;

      const shellStock = s.shellMode === "stock";
      const specs = [
        ["ic_wifi", wifiOn ? "wifi" : "wifi-off", wifiOn ? "#0b2242" : "#9aa8c4", m.iconSize],
        ["ic_bt", btKind, btActive ? "#0b2242" : (routeSpeakerOverride ? "#ffd166" : "#9aa8c4"), m.iconSize],
        ["ic_grip", "grip", gripRight ? "#0b2242" : "#9aa8c4", m.iconSize],
        ["ic_shell", "shell", shellStock ? "#0b2242" : "#c8deff", m.iconSize],
        ["ic_vol", volKind, "#ffffff", m.sliderIconSize],
        ["ic_bri", "sun", "#ffffff", m.sliderIconSize],
        ["ic_home", "home", "#e6ecf8", m.actIconSize],
        ["ic_tasks", "tasks", this.runningCount > 0 ? "#a8c7fa" : "#e6ecf8", m.actIconSize],
        ["ic_settings", "settings", "#e6ecf8", m.actIconSize],
        ["ic_media_notif", ms.active ? "note" : "bell", isPlaying ? "#072617" : (this.notifications.length > 0 ? "#092140" : "#e6ecf8"), m.actIconSize],
        ["ic_back", "back", "#d5e3ff", m.iconSize],
        ["ic_prev", "prev", ms.active ? "#eef3ff" : "#5e687f", m.iconSize],
        ["ic_play", isPlaying ? "pause" : "play", "#092140", m.iconSize],
        ["ic_next", "next", ms.active ? "#eef3ff" : "#5e687f", m.iconSize],
        ["ic_stop", "stop", ms.active ? "#eef3ff" : "#5e687f", m.iconSize],
        ["ic_empty", "bell", "#535e75", m.compact ? 22 : 28]
      ];

      for (let i = 0; i < specs.length; i++) {
        const sp = specs[i];
        const el = refs[sp[0]];
        if (el) drawVectorIcon(el, sp[1], sp[2], sp[3]);
      }
    },
    goToPage(idx) {
      const next = idx ? 1 : 0;
      if (this.pageIndex !== next) {
        this.pageIndex = next;
      }
    },
    onSliderChange(e) {
      let raw = 0;
      if (e && e.detail && typeof e.detail.index === "number") raw = e.detail.index;
      else if (e && typeof e.index === "number") raw = e.index;
      else if (e && e.detail && e.detail.index !== undefined) raw = Number(e.detail.index);
      const idx = raw >= 1 ? 1 : 0;
      this.pageIndex = idx;
    },
    onVolumeSeek(e, commit) {
      let raw = this.displayVolume;
      if (e && e.detail && typeof e.detail.value === "number") raw = e.detail.value;
      else if (e && typeof e.value === "number") raw = e.value;
      else if (e && e.detail && e.detail.value !== undefined) raw = Number(e.detail.value);
      const next = clampInt(raw, 0, 100);
      this.volLockUntil = Date.now() + (commit ? 650 : 450);
      if (next !== this.displayVolume) {
        this.displayVolume = next;
        this.snap.volume = next;
        try { ofMod.setVolume(next); } catch (_) {}
      } else if (commit) {
        try { ofMod.setVolume(next); } catch (_) {}
      }
    },
    onBrightnessSeek(e, commit) {
      let raw = this.displayBrightness;
      if (e && e.detail && typeof e.detail.value === "number") raw = e.detail.value;
      else if (e && typeof e.value === "number") raw = e.value;
      else if (e && e.detail && e.detail.value !== undefined) raw = Number(e.detail.value);
      const next = clampInt(raw, 5, 100);
      this.briLockUntil = Date.now() + (commit ? 650 : 450);
      if (next !== this.displayBrightness) {
        this.displayBrightness = next;
        this.snap.brightness = next;
        try { ofMod.setBrightness(next); } catch (_) {}
      } else if (commit) {
        try { ofMod.setBrightness(next); } catch (_) {}
      }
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
      this.refresh();
      const rot = (this.snap && this.snap.screenRotation) || 0;
      $falcon.toast((next === "right" ? "右手握持" : "左手握持") + (rot === 180 ? " (180°)" : ""));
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
    openSettings(tab) {
      pm.startApp("openpen-home", tab ? ("settings?tab=" + tab) : "settings");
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
  render(h) {
    const m = computeMetrics(this.scrW, this.scrH);
    const s = this.snap || {};
    const wifiObj = s.wifi || {};
    const btObj = s.bluetooth || {};
    const route = s.audioRoute || {};
    const ms = s.mediaSession || {};
    const bat = s.battery || { level: 100, charging: false };

    const wifiOn = !!wifiObj.connected || !!wifiObj.enabled;
    const wifiSub = wifiObj.connected
      ? (wifiObj.ssid || "已连接")
      : (wifiObj.enabled ? "未连接" : "已关闭");

    const btOn = !!route.btConnected || !!btObj.enabled;
    const btActive = btOn && !route.manualSpeakerOverride;
    const btTitle = route.btConnected ? (route.manualSpeakerOverride ? "扬声器" : "蓝牙音频") : "蓝牙";
    const btSub = route.btConnected
      ? (route.manualSpeakerOverride ? "已切外放 · 点回BT" : (route.deviceName || "已连接"))
      : (btObj.enabled ? "已开 · 未连接" : "已关闭");

    const gripRight = s.gripHand === "right";
    const isPlaying = !!ms.active && !!ms.playing && !ms.paused;
    const notifLen = this.notifications.length;

    const volVal = clampInt(this.displayVolume, 0, 100);
    const briVal = clampInt(this.displayBrightness, 5, 100);
    const volFillPx = Math.round((volVal / 100) * m.midW);
    const briRatio = (briVal - 5) / 95;
    const briFillPx = Math.round(Math.max(0.06, briRatio) * m.midW);

    const volSubText = route.btConnected && !route.manualSpeakerOverride
      ? ("BT · " + (route.deviceName || "音频"))
      : (volVal === 0 ? "已静音" : "扬声器");

    const pct = ms.durationMs > 0
      ? Math.max(0, Math.min(100, Math.round(((ms.positionMs || 0) * 100) / ms.durationMs)))
      : (ms.playing ? 50 : 0);

    const batPct = clampInt(bat.level !== undefined ? bat.level : 100, 0, 100);
    const batColor = bat.charging ? "#6ee79a" : (batPct <= 20 ? "#ffd166" : "#dce5f7");
    const batFillW = Math.max(2, Math.round((batPct / 100) * 18));

    const pressFeedback = { "opacity:active": "0.75" };

    // Helper for 2x2 quick toggle tile in Page 0 Left Zone
    const renderQuickTile = (opts) => {
      const bg = opts.active
        ? { background: "linear-gradient(135deg, #2a4773, #1e3559)", borderColor: "#5c8fe0" }
        : { backgroundColor: "#171d2a", borderColor: "#283144" };
      const badgeBg = opts.active ? "#a8c7fa" : "#242c3d";
      return h("div", {
        style: Object.assign({
          width: m.tileW + "px",
          height: m.rowH + "px",
          borderRadius: m.cardRad + "px",
          borderWidth: "1px",
          paddingLeft: (m.compact ? 8 : 11) + "px",
          paddingRight: (m.compact ? 7 : 10) + "px",
          flexDirection: "row",
          alignItems: "center"
        }, bg, pressFeedback),
        on: { click: opts.onClick }
      }, [
        h("div", {
          style: {
            width: m.tileBadgeSize + "px",
            height: m.tileBadgeSize + "px",
            borderRadius: Math.round(m.tileBadgeSize / 2) + "px",
            backgroundColor: badgeBg,
            alignItems: "center",
            justifyContent: "center",
            marginRight: (m.compact ? 6 : 9) + "px",
            flexShrink: "0"
          }
        }, [
          h("canvas", {
            ref: opts.iconRef,
            attrs: { width: String(m.iconSize), height: String(m.iconSize) },
            style: { width: m.iconSize + "px", height: m.iconSize + "px", pointerEvents: "none" }
          })
        ]),
        h("div", {
          style: {
            flex: "1",
            flexDirection: "column",
            justifyContent: "center"
          }
        }, [
          h("text", {
            style: {
              fontSize: (m.compact ? 12 : 14) + "px",
              fontWeight: "bold",
              color: opts.active ? "#ffffff" : "#e6ecf8",
              maxLines: "1"
            }
          }, [opts.title]),
          h("text", {
            style: {
              fontSize: (m.compact ? 10 : 11) + "px",
              color: opts.active ? "#bdd6ff" : "#8e9ab2",
              maxLines: "1",
              marginTop: "2px"
            }
          }, [opts.sub])
        ])
      ]);
    };

    // Helper for thick-pill native <seekbar> slider in Page 0 Center Zone
    const renderPillSlider = (opts) => {
      const fillCornerR = opts.pct >= 97 ? "0px" : "10px";
      return h("div", {
        style: {
          width: m.midW + "px",
          height: m.rowH + "px",
          borderRadius: m.sliderRad + "px",
          backgroundColor: "#151b27",
          borderWidth: "1px",
          borderColor: opts.borderCol,
          overflow: "hidden",
          position: "relative"
        }
      }, [
        // Visual fill layer (non-interactive)
        h("div", {
          style: {
            position: "absolute",
            left: "0px",
            top: "0px",
            width: Math.max(0, opts.fillPx) + "px",
            height: m.rowH + "px",
            background: opts.gradient,
            borderTopRightRadius: fillCornerR,
            borderBottomRightRadius: fillCornerR,
            flexDirection: "row",
            justifyContent: "flex-end",
            alignItems: "center",
            paddingRight: "7px",
            pointerEvents: "none"
          }
        }, opts.fillPx >= m.sliderBadgeSize + 28 ? [
          h("div", {
            style: {
              width: "4px",
              height: Math.round(m.rowH * 0.36) + "px",
              borderRadius: "2px",
              backgroundColor: "rgba(255,255,255,0.72)",
              pointerEvents: "none"
            }
          })
        ] : []),

        // Native interactive <seekbar> spanning 100% of pill area
        h("seekbar", {
          attrs: {
            min: String(opts.min),
            max: "100",
            step: "1",
            value: String(opts.value),
            handleSize: "0",
            trackSize: String(m.rowH),
            changingInterval: "35",
            backgroundColor: "rgba(0,0,0,0)",
            activeColor: "rgba(0,0,0,0)"
          },
          style: {
            position: "absolute",
            left: "0px",
            top: "0px",
            width: m.midW + "px",
            height: m.rowH + "px"
          },
          on: {
            changing: (e) => opts.onSeek(e, false),
            change: (e) => opts.onSeek(e, true)
          }
        }),

        // Foreground icon + label + live numeric overlay (non-interactive)
        h("div", {
          style: {
            position: "absolute",
            left: "0px",
            top: "0px",
            width: m.midW + "px",
            height: m.rowH + "px",
            paddingLeft: (m.compact ? 10 : 14) + "px",
            paddingRight: (m.compact ? 12 : 16) + "px",
            flexDirection: "row",
            alignItems: "center",
            justifyContent: "space-between",
            pointerEvents: "none"
          }
        }, [
          h("div", {
            style: {
              flexDirection: "row",
              alignItems: "center",
              flex: "1",
              pointerEvents: "none"
            }
          }, [
            h("div", {
              style: {
                width: m.sliderBadgeSize + "px",
                height: m.sliderBadgeSize + "px",
                borderRadius: Math.round(m.sliderBadgeSize / 2) + "px",
                backgroundColor: "rgba(10,14,22,0.34)",
                alignItems: "center",
                justifyContent: "center",
                marginRight: (m.compact ? 8 : 11) + "px",
                flexShrink: "0",
                pointerEvents: "none"
              }
            }, [
              h("canvas", {
                ref: opts.iconRef,
                attrs: { width: String(m.sliderIconSize), height: String(m.sliderIconSize) },
                style: { width: m.sliderIconSize + "px", height: m.sliderIconSize + "px", pointerEvents: "none" }
              })
            ]),
            h("div", {
              style: {
                flexDirection: "column",
                justifyContent: "center",
                pointerEvents: "none"
              }
            }, [
              h("text", {
                style: {
                  fontSize: (m.compact ? 13 : 15) + "px",
                  fontWeight: "bold",
                  color: "#ffffff",
                  maxLines: "1"
                }
              }, [opts.title]),
              h("text", {
                style: {
                  fontSize: (m.compact ? 10 : 11) + "px",
                  color: "rgba(240,245,255,0.82)",
                  maxLines: "1",
                  marginTop: "2px"
                }
              }, [opts.sub])
            ])
          ]),
          h("text", {
            style: {
              fontSize: (m.compact ? 16 : 22) + "px",
              fontWeight: "bold",
              color: "#ffffff",
              marginLeft: "8px",
              maxLines: "1"
            }
          }, [opts.readout])
        ])
      ]);
    };

    // Helper for 2x2 jumbo system action tiles in Page 0 Right Zone
    const renderActionTile = (opts) => {
      const boxStyle = opts.tone === "emerald"
        ? { background: "linear-gradient(135deg, #278054, #1b5e3d)", borderColor: "#48cc8b" }
        : (opts.tone === "blue"
          ? { background: "linear-gradient(135deg, #2a4c82, #1e3761)", borderColor: "#639bf5" }
          : { backgroundColor: "#171d2a", borderColor: "#293246" });
      const titleCol = opts.tone === "emerald" || opts.tone === "blue" ? "#ffffff" : "#edf2fc";
      const subCol = opts.tone === "emerald" ? "#c2f7da" : (opts.tone === "blue" ? "#bdd6ff" : "#8f9cb4");

      return h("div", {
        style: Object.assign({
          width: m.actW + "px",
          height: m.rowH + "px",
          borderRadius: m.cardRad + "px",
          borderWidth: "1px",
          paddingLeft: "6px",
          paddingRight: "6px",
          flexDirection: "column",
          alignItems: "center",
          justifyContent: "center",
          position: "relative"
        }, boxStyle, pressFeedback),
        on: { click: opts.onClick }
      }, [
        opts.badgeText ? h("div", {
          style: {
            position: "absolute",
            top: (m.compact ? 4 : 7) + "px",
            right: (m.compact ? 5 : 8) + "px",
            height: (m.compact ? 16 : 20) + "px",
            paddingLeft: "6px",
            paddingRight: "6px",
            borderRadius: "10px",
            backgroundColor: opts.badgeBg || "#a8c7fa",
            alignItems: "center",
            justifyContent: "center"
          }
        }, [
          h("text", {
            style: {
              fontSize: (m.compact ? 10 : 11) + "px",
              fontWeight: "bold",
              color: opts.badgeFg || "#092140"
            }
          }, [opts.badgeText])
        ]) : null,
        h("div", {
          style: {
            width: (m.compact ? 28 : 34) + "px",
            height: (m.compact ? 28 : 34) + "px",
            borderRadius: "17px",
            backgroundColor: opts.tone === "emerald" ? "#5ef0a5" : (opts.tone === "blue" ? "#a8c7fa" : "#242c3e"),
            alignItems: "center",
            justifyContent: "center",
            marginBottom: (m.compact ? 3 : 5) + "px"
          }
        }, [
          h("canvas", {
            ref: opts.iconRef,
            attrs: { width: String(m.actIconSize), height: String(m.actIconSize) },
            style: { width: m.actIconSize + "px", height: m.actIconSize + "px", pointerEvents: "none" }
          })
        ]),
        h("text", {
          style: {
            fontSize: (m.compact ? 12 : 14) + "px",
            fontWeight: "bold",
            color: titleCol,
            maxLines: "1"
          }
        }, [opts.title]),
        h("text", {
          style: {
            fontSize: (m.compact ? 9 : 11) + "px",
            color: subCol,
            maxLines: "1",
            marginTop: "1px"
          }
        }, [opts.sub])
      ]);
    };

    const mediaNotifTone = isPlaying ? "emerald" : (notifLen > 0 ? "blue" : "neutral");
    const mediaNotifSub = ms.active
      ? (ms.title || (isPlaying ? "正在播放" : "已暂停"))
      : (notifLen > 0 ? (notifLen + " 条未读") : "查看消息");

    const notifChildren = notifLen > 0
      ? [
          h("scroller", {
            attrs: { scrollDirection: "vertical" },
            style: { flex: "1", width: "100%" }
          }, this.notifications.map((n) =>
            h("div", {
              key: String(n.id),
              style: Object.assign({
                minHeight: (m.compact ? 44 : 58) + "px",
                borderRadius: (m.compact ? 12 : 15) + "px",
                backgroundColor: "#1c2332",
                borderWidth: "1px",
                borderColor: "#2a3347",
                paddingTop: (m.compact ? 6 : 9) + "px",
                paddingBottom: (m.compact ? 6 : 9) + "px",
                paddingLeft: (m.compact ? 9 : 12) + "px",
                paddingRight: (m.compact ? 6 : 8) + "px",
                marginBottom: (m.compact ? 5 : 8) + "px",
                flexDirection: "row",
                alignItems: "center",
                justifyContent: "space-between"
              }, pressFeedback),
              on: { click: () => this.openNotification(n) }
            }, [
              h("div", {
                style: {
                  flex: "1",
                  flexDirection: "column",
                  justifyContent: "center",
                  marginRight: "8px"
                }
              }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 12 : 14) + "px",
                    fontWeight: "bold",
                    color: "#f2f5fd",
                    maxLines: "1"
                  }
                }, [(n.appName ? n.appName + " · " : "") + (n.title || "通知")]),
                n.body ? h("text", {
                  style: {
                    fontSize: (m.compact ? 10 : 12) + "px",
                    color: "#9aa5be",
                    maxLines: "1",
                    marginTop: "2px"
                  }
                }, [n.body]) : null
              ]),
              h("div", {
                style: Object.assign({
                  width: (m.compact ? 34 : 42) + "px",
                  height: (m.compact ? 34 : 42) + "px",
                  borderRadius: (m.compact ? 17 : 21) + "px",
                  backgroundColor: "#2b3448",
                  alignItems: "center",
                  justifyContent: "center",
                  flexShrink: "0"
                }, pressFeedback),
                on: { click: (e) => this.dismissNotification(n.id, e) }
              }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 16 : 19) + "px",
                    fontWeight: "bold",
                    color: "#d6e0f5"
                  }
                }, ["×"])
              ])
            ])
          ))
        ]
      : [
          h("div", {
            style: {
              flex: "1",
              alignItems: "center",
              justifyContent: "center",
              flexDirection: "column"
            }
          }, [
            h("canvas", {
              ref: "ic_empty",
              attrs: { width: String(m.compact ? 22 : 28), height: String(m.compact ? 22 : 28) },
              style: {
                width: (m.compact ? 22 : 28) + "px",
                height: (m.compact ? 22 : 28) + "px",
                marginBottom: "6px",
                pointerEvents: "none"
              }
            }),
            h("text", {
              style: {
                fontSize: (m.compact ? 11 : 13) + "px",
                color: "#77829b"
              }
            }, ["暂无新通知"])
          ])
        ];

    return h("div", {
      style: {
        width: "100vw",
        height: "100vh",
        backgroundColor: "#0b0e15",
        flexDirection: "column",
        paddingTop: m.padTop + "px",
        paddingBottom: m.padBottom + "px"
      }
    }, [
      // Top Glance Strip
      h("div", {
        style: {
          width: m.scrW + "px",
          height: m.hdrH + "px",
          paddingLeft: m.padX + "px",
          paddingRight: m.padX + "px",
          marginBottom: m.hdrGap + "px",
          flexDirection: "row",
          alignItems: "center",
          justifyContent: "space-between",
          flexShrink: "0"
        }
      }, [
        // Left: Time + Date + Network state (flex:1 balances right cluster so switcher stays centered)
        h("div", {
          style: { flex: "1", flexDirection: "row", alignItems: "center", paddingRight: "8px" }
        }, [
          h("text", {
            style: {
              fontSize: (m.compact ? 13 : 16) + "px",
              fontWeight: "bold",
              color: "#f2f5fd",
              marginRight: "8px",
              flexShrink: "0"
            }
          }, [s.timeStr || "--:--"]),
          h("text", {
            style: {
              fontSize: (m.compact ? 11 : 12) + "px",
              color: "#8f9bb3",
              marginRight: "10px",
              flexShrink: "0"
            }
          }, [s.dateStr || ""]),
          h("text", {
            style: {
              fontSize: (m.compact ? 10 : 11) + "px",
              color: wifiObj.connected ? "#80b3ff" : "#67728a",
              maxLines: "1",
              flex: "1"
            }
          }, [wifiObj.connected ? (wifiObj.ssid || "Wi-Fi") : (wifiObj.enabled ? "Wi-Fi 未连" : "Wi-Fi 关")])
        ]),

        // Center: Interactive 2-page pill switcher
        h("div", {
          style: {
            flexDirection: "row",
            alignItems: "center",
            backgroundColor: "#141925",
            borderRadius: "14px",
            borderWidth: "1px",
            borderColor: "#242c3e",
            paddingLeft: "3px",
            paddingRight: "3px",
            height: (m.hdrH - 2) + "px",
            flexShrink: "0"
          }
        }, [
          h("div", {
            style: Object.assign({
              height: (m.hdrH - 6) + "px",
              paddingLeft: (m.compact ? 8 : 12) + "px",
              paddingRight: (m.compact ? 8 : 12) + "px",
              borderRadius: "11px",
              backgroundColor: this.pageIndex === 0 ? "#2a436e" : "transparent",
              alignItems: "center",
              justifyContent: "center"
            }, pressFeedback),
            on: { click: () => this.goToPage(0) }
          }, [
            h("text", {
              style: {
                fontSize: (m.compact ? 10 : 12) + "px",
                fontWeight: "bold",
                color: this.pageIndex === 0 ? "#ffffff" : "#8894ad"
              }
            }, ["控制中心"])
          ]),
          h("div", {
            style: Object.assign({
              height: (m.hdrH - 6) + "px",
              paddingLeft: (m.compact ? 8 : 12) + "px",
              paddingRight: (m.compact ? 8 : 12) + "px",
              borderRadius: "11px",
              backgroundColor: this.pageIndex === 1 ? "#2a436e" : "transparent",
              flexDirection: "row",
              alignItems: "center",
              justifyContent: "center"
            }, pressFeedback),
            on: { click: () => this.goToPage(1) }
          }, [
            h("text", {
              style: {
                fontSize: (m.compact ? 10 : 12) + "px",
                fontWeight: "bold",
                color: this.pageIndex === 1 ? "#ffffff" : "#8894ad"
              }
            }, ["媒体与通知" + (notifLen > 0 ? (" · " + notifLen) : "")]),
            isPlaying ? h("div", {
              style: {
                width: "6px",
                height: "6px",
                borderRadius: "3px",
                backgroundColor: "#5ef0a5",
                marginLeft: "5px"
              }
            }) : null
          ])
        ]),

        // Right: Running count + visual battery indicator
        h("div", {
          style: { flex: "1", flexDirection: "row", alignItems: "center", justifyContent: "flex-end", paddingLeft: "8px" }
        }, [
          this.runningCount > 0 ? h("text", {
            style: {
              fontSize: (m.compact ? 10 : 11) + "px",
              color: "#99b8ef",
              marginRight: "8px"
            }
          }, ["后台 " + this.runningCount]) : null,
          h("div", {
            style: { flexDirection: "row", alignItems: "center" }
          }, [
            h("div", {
              style: {
                width: "24px",
                height: "13px",
                borderRadius: "3px",
                borderWidth: "1px",
                borderColor: batColor,
                paddingLeft: "2px",
                paddingRight: "2px",
                flexDirection: "row",
                alignItems: "center"
              }
            }, [
              h("div", {
                style: {
                  width: batFillW + "px",
                  height: "7px",
                  borderRadius: "1px",
                  backgroundColor: batColor
                }
              })
            ]),
            h("div", {
              style: {
                width: "2px",
                height: "6px",
                borderTopRightRadius: "1px",
                borderBottomRightRadius: "1px",
                backgroundColor: batColor,
                marginRight: "5px"
              }
            }),
            h("text", {
              style: {
                fontSize: (m.compact ? 11 : 12) + "px",
                fontWeight: "bold",
                color: batColor
              }
            }, [batPct + "%"])
          ])
        ])
      ]),

      // Swipeable 2-Page Main Body
      h("slider", {
        attrs: { index: String(this.pageIndex) },
        style: {
          width: m.scrW + "px",
          height: m.bodyH + "px",
          flexDirection: "row",
          flexShrink: "0"
        },
        on: {
          change: (e) => this.onSliderChange(e)
        }
      }, [
        // PAGE 0: Control Center (Quick Toggles + Jumbo Sliders + Jumbo System Actions)
        h("div", {
          key: "page0",
          style: {
            width: m.scrW + "px",
            height: m.bodyH + "px",
            flexShrink: "0",
            flexDirection: "row",
            alignItems: "stretch",
            paddingLeft: m.padX + "px",
            paddingRight: m.padX + "px"
          }
        }, [
          // Left Zone: 2x2 Quick Toggles
          h("div", {
            style: {
              width: m.leftW + "px",
              height: m.bodyH + "px",
              flexShrink: "0",
              flexDirection: "column",
              justifyContent: "space-between",
              marginRight: m.gapX + "px"
            }
          }, [
            h("div", {
              style: {
                width: m.leftW + "px",
                height: m.rowH + "px",
                flexDirection: "row",
                justifyContent: "space-between"
              }
            }, [
              renderQuickTile({
                active: wifiOn,
                iconRef: "ic_wifi",
                title: "Wi-Fi",
                sub: wifiSub,
                onClick: () => this.toggleWifi()
              }),
              renderQuickTile({
                active: btActive,
                iconRef: "ic_bt",
                title: btTitle,
                sub: btSub,
                onClick: () => this.toggleAudioRoute()
              })
            ]),
            h("div", {
              style: {
                width: m.leftW + "px",
                height: m.rowH + "px",
                flexDirection: "row",
                justifyContent: "space-between"
              }
            }, [
              renderQuickTile({
                active: gripRight,
                iconRef: "ic_grip",
                title: "握持方向",
                sub: gripRight
                  ? (s.screenRotation === 180 ? "右手 · 180°" : "右手握持")
                  : (s.screenRotation === 180 ? "左手 · 180°" : "左手握持"),
                onClick: () => this.toggleGripHand()
              }),
              renderQuickTile({
                active: s.shellMode === "stock",
                iconRef: "ic_shell",
                title: s.shellMode === "stock" ? "OF 桌面" : (s.stockShellAvailable ? "原厂桌面" : "系统设置"),
                sub: s.shellMode === "stock" ? "切回 M3 桌面" : (s.stockShellAvailable ? "切回原厂系统" : "完整选项"),
                onClick: () => this.switchShell()
              })
            ])
          ]),

          // Center Zone: Jumbo Thick-Pill Continuous Volume & Brightness Sliders
          h("div", {
            style: {
              width: m.midW + "px",
              height: m.bodyH + "px",
              flexShrink: "0",
              flexDirection: "column",
              justifyContent: "space-between",
              marginRight: m.gapX + "px"
            }
          }, [
            renderPillSlider({
              min: 0,
              value: volVal,
              pct: volVal,
              fillPx: volFillPx,
              gradient: "linear-gradient(90deg, #2b5cb8, #579dff)",
              borderCol: "#344f7d",
              iconRef: "ic_vol",
              title: "音量",
              sub: volSubText,
              readout: volVal === 0 ? "静音" : (volVal + "%"),
              onSeek: (e, c) => this.onVolumeSeek(e, c)
            }),
            renderPillSlider({
              min: 5,
              value: briVal,
              pct: briVal,
              fillPx: briFillPx,
              gradient: "linear-gradient(90deg, #b3660f, #e8a730)",
              borderCol: "#634c29",
              iconRef: "ic_bri",
              title: "亮度",
              sub: "滑动或点按调节",
              readout: briVal + "%",
              onSeek: (e, c) => this.onBrightnessSeek(e, c)
            })
          ]),

          // Right Zone: 2x2 Jumbo System Actions (replacing the 4 tiny 24px pills)
          h("div", {
            style: {
              width: m.rightW + "px",
              height: m.bodyH + "px",
              flexShrink: "0",
              flexDirection: "column",
              justifyContent: "space-between"
            }
          }, [
            h("div", {
              style: {
                width: m.rightW + "px",
                height: m.rowH + "px",
                flexDirection: "row",
                justifyContent: "space-between"
              }
            }, [
              renderActionTile({
                tone: "neutral",
                iconRef: "ic_home",
                title: "回桌面",
                sub: "主屏幕",
                onClick: () => this.goHome()
              }),
              renderActionTile({
                tone: "neutral",
                iconRef: "ic_tasks",
                title: "多任务",
                sub: this.runningCount > 0 ? (this.runningCount + " 个运行中") : "无后台",
                badgeText: this.runningCount > 0 ? String(this.runningCount) : "",
                badgeBg: "#2e4670",
                badgeFg: "#d5e4ff",
                onClick: () => this.openTasks()
              })
            ]),
            h("div", {
              style: {
                width: m.rightW + "px",
                height: m.rowH + "px",
                flexDirection: "row",
                justifyContent: "space-between"
              }
            }, [
              renderActionTile({
                tone: "neutral",
                iconRef: "ic_settings",
                title: "设置",
                sub: s.guardrailMode === "off"
                  ? "⚠ 护栏已关"
                  : (s.guardrailMode === "warn"
                      ? "护栏:仅告警"
                      : (s.guardrailInterceptCount > 0
                          ? ("护栏已拦 " + s.guardrailInterceptCount)
                          : "系统与护栏")),
                onClick: () => this.openSettings("")
              }),
              renderActionTile({
                tone: mediaNotifTone,
                iconRef: "ic_media_notif",
                title: ms.active ? "媒体/通知" : "通知/媒体",
                sub: mediaNotifSub,
                badgeText: notifLen > 0 ? String(notifLen) : "",
                badgeBg: isPlaying ? "#c2f7da" : "#a8c7fa",
                badgeFg: "#092140",
                onClick: () => this.goToPage(1)
              })
            ])
          ])
        ]),

        // PAGE 1: Media Session + Notification Center
        h("div", {
          key: "page1",
          style: {
            width: m.scrW + "px",
            height: m.bodyH + "px",
            flexShrink: "0",
            flexDirection: "row",
            alignItems: "stretch",
            paddingLeft: m.padX + "px",
            paddingRight: m.padX + "px"
          }
        }, [
          // Left Vertical Return Pill
          h("div", {
            style: Object.assign({
              width: m.backW + "px",
              height: m.bodyH + "px",
              borderRadius: m.cardRad + "px",
              background: "linear-gradient(180deg, #1f2b42, #151c2b)",
              borderWidth: "1px",
              borderColor: "#314263",
              flexDirection: "column",
              alignItems: "center",
              justifyContent: "center",
              flexShrink: "0",
              marginRight: m.gapX + "px"
            }, pressFeedback),
            on: { click: () => this.goToPage(0) }
          }, [
            h("canvas", {
              ref: "ic_back",
              attrs: { width: String(m.iconSize), height: String(m.iconSize) },
              style: {
                width: m.iconSize + "px",
                height: m.iconSize + "px",
                marginBottom: "6px",
                pointerEvents: "none"
              }
            }),
            h("text", {
              style: {
                fontSize: (m.compact ? 11 : 13) + "px",
                fontWeight: "bold",
                color: "#d5e3ff"
              }
            }, ["控制"])
          ]),

          // Center Media Session Card
          h("div", {
            style: {
              width: m.mediaW + "px",
              height: m.bodyH + "px",
              borderRadius: m.cardRad + "px",
              backgroundColor: "#141a26",
              borderWidth: "1px",
              borderColor: isPlaying ? "#337558" : "#283246",
              paddingTop: (m.compact ? 8 : 12) + "px",
              paddingBottom: (m.compact ? 8 : 12) + "px",
              paddingLeft: (m.compact ? 10 : 14) + "px",
              paddingRight: (m.compact ? 10 : 14) + "px",
              flexDirection: "column",
              justifyContent: "space-between",
              flexShrink: "0",
              marginRight: m.gapX + "px"
            }
          }, [
            h("div", {
              style: {
                flexDirection: "row",
                alignItems: "center",
                justifyContent: "space-between"
              }
            }, [
              h("text", {
                style: {
                  fontSize: (m.compact ? 11 : 13) + "px",
                  fontWeight: "bold",
                  color: isPlaying ? "#6ee79a" : "#a8c7fa",
                  maxLines: "1",
                  flex: "1",
                  marginRight: "8px"
                }
              }, [ms.active ? (ms.appName || ms.appId || "媒体会话") : "媒体播放"]),
              h("div", {
                style: Object.assign({
                  height: (m.compact ? 26 : 32) + "px",
                  paddingLeft: "11px",
                  paddingRight: "11px",
                  borderRadius: "16px",
                  backgroundColor: route.btConnected && !route.manualSpeakerOverride ? "#25406b" : "#232b3d",
                  borderWidth: "1px",
                  borderColor: route.btConnected && !route.manualSpeakerOverride ? "#4e7ecc" : "#354059",
                  justifyContent: "center",
                  alignItems: "center"
                }, pressFeedback),
                on: { click: () => this.toggleAudioRoute() }
              }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 10 : 12) + "px",
                    fontWeight: "bold",
                    color: "#d4e4ff",
                    maxLines: "1"
                  }
                }, [route.btConnected && !route.manualSpeakerOverride ? ("BT · " + (route.deviceName || "音频")) : "本机扬声器"])
              ])
            ]),

            h("div", {
              style: Object.assign({
                flexDirection: "column",
                justifyContent: "center"
              }, pressFeedback),
              on: { click: () => this.openMediaApp() }
            }, [
              h("text", {
                style: {
                  fontSize: (m.compact ? 14 : 17) + "px",
                  fontWeight: "bold",
                  color: "#f2f5fd",
                  maxLines: "1"
                }
              }, [ms.active ? (ms.title || ms.appName || "正在播放音频") : "暂无媒体播放"]),
              h("text", {
                style: {
                  fontSize: (m.compact ? 11 : 12) + "px",
                  color: "#909cb4",
                  maxLines: "1",
                  marginTop: "2px"
                }
              }, [ms.active ? (ms.artist || (ms.playing ? "点击进入媒体应用" : "已暂停 · 点击继续")) : "播放音乐、网课或语音后将在此控制"])
            ]),

            h("div", { style: { flexDirection: "column" } }, [
              h("div", {
                style: {
                  width: "100%",
                  height: "6px",
                  borderRadius: "3px",
                  backgroundColor: "#252e40",
                  flexDirection: "row",
                  marginBottom: (m.compact ? 4 : 6) + "px"
                }
              }, [
                h("div", {
                  style: {
                    width: pct + "%",
                    height: "6px",
                    borderRadius: "3px",
                    backgroundColor: isPlaying ? "#5ef0a5" : "#a8c7fa"
                  }
                })
              ]),
              h("div", {
                style: {
                  flexDirection: "row",
                  alignItems: "center",
                  justifyContent: "space-between"
                }
              }, [
                h("div", {
                  style: Object.assign({
                    width: (m.compact ? 40 : 54) + "px",
                    height: (m.compact ? 34 : 48) + "px",
                    borderRadius: "14px",
                    backgroundColor: "#21293a",
                    alignItems: "center",
                    justifyContent: "center"
                  }, pressFeedback),
                  on: { click: () => this.mediaAction("previous") }
                }, [
                  h("canvas", {
                    ref: "ic_prev",
                    attrs: { width: String(m.iconSize), height: String(m.iconSize) },
                    style: { width: m.iconSize + "px", height: m.iconSize + "px", pointerEvents: "none" }
                  })
                ]),
                h("div", {
                  style: Object.assign({
                    width: (m.compact ? 74 : 104) + "px",
                    height: (m.compact ? 36 : 50) + "px",
                    borderRadius: "18px",
                    backgroundColor: isPlaying ? "#5ef0a5" : "#a8c7fa",
                    alignItems: "center",
                    justifyContent: "center",
                    flexDirection: "row"
                  }, pressFeedback),
                  on: { click: () => this.mediaAction("toggle") }
                }, [
                  h("canvas", {
                    ref: "ic_play",
                    attrs: { width: String(m.iconSize), height: String(m.iconSize) },
                    style: { width: m.iconSize + "px", height: m.iconSize + "px", pointerEvents: "none" }
                  })
                ]),
                h("div", {
                  style: Object.assign({
                    width: (m.compact ? 40 : 54) + "px",
                    height: (m.compact ? 34 : 48) + "px",
                    borderRadius: "14px",
                    backgroundColor: "#21293a",
                    alignItems: "center",
                    justifyContent: "center"
                  }, pressFeedback),
                  on: { click: () => this.mediaAction("next") }
                }, [
                  h("canvas", {
                    ref: "ic_next",
                    attrs: { width: String(m.iconSize), height: String(m.iconSize) },
                    style: { width: m.iconSize + "px", height: m.iconSize + "px", pointerEvents: "none" }
                  })
                ]),
                h("div", {
                  style: Object.assign({
                    width: (m.compact ? 40 : 54) + "px",
                    height: (m.compact ? 34 : 48) + "px",
                    borderRadius: "14px",
                    backgroundColor: "#21293a",
                    alignItems: "center",
                    justifyContent: "center"
                  }, pressFeedback),
                  on: { click: () => this.mediaAction("stop") }
                }, [
                  h("canvas", {
                    ref: "ic_stop",
                    attrs: { width: String(m.iconSize), height: String(m.iconSize) },
                    style: { width: m.iconSize + "px", height: m.iconSize + "px", pointerEvents: "none" }
                  })
                ])
              ]),
              ms.active && ms.durationMs > 0 ? h("text", {
                style: {
                  fontSize: "10px",
                  color: "#808da6",
                  marginTop: "3px"
                }
              }, [fmtMs(ms.positionMs) + " / " + fmtMs(ms.durationMs)]) : null
            ])
          ]),

          // Right Notification Center Card
          h("div", {
            style: {
              width: m.notifW + "px",
              height: m.bodyH + "px",
              borderRadius: m.cardRad + "px",
              backgroundColor: "#141923",
              borderWidth: "1px",
              borderColor: "#262f42",
              paddingTop: (m.compact ? 8 : 11) + "px",
              paddingBottom: (m.compact ? 8 : 11) + "px",
              paddingLeft: (m.compact ? 10 : 14) + "px",
              paddingRight: (m.compact ? 10 : 14) + "px",
              flexDirection: "column",
              flexShrink: "0"
            }
          }, [
            h("div", {
              style: {
                flexDirection: "row",
                alignItems: "center",
                justifyContent: "space-between",
                marginBottom: (m.compact ? 6 : 9) + "px",
                flexShrink: "0"
              }
            }, [
              h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 13 : 16) + "px",
                    fontWeight: "bold",
                    color: "#edf2fc"
                  }
                }, ["通知中心"]),
                notifLen > 0 ? h("div", {
                  style: {
                    height: "22px",
                    paddingLeft: "8px",
                    paddingRight: "8px",
                    borderRadius: "11px",
                    backgroundColor: "#283a5c",
                    alignItems: "center",
                    justifyContent: "center",
                    marginLeft: "8px"
                  }
                }, [
                  h("text", {
                    style: {
                      fontSize: "12px",
                      fontWeight: "bold",
                      color: "#b8d4ff"
                    }
                  }, [String(notifLen)])
                ]) : null
              ]),
              notifLen > 0 ? h("div", {
                style: Object.assign({
                  height: (m.compact ? 30 : 38) + "px",
                  paddingLeft: "14px",
                  paddingRight: "14px",
                  borderRadius: "19px",
                  backgroundColor: "#252e42",
                  borderWidth: "1px",
                  borderColor: "#384561",
                  alignItems: "center",
                  justifyContent: "center"
                }, pressFeedback),
                on: { click: () => this.clearAllNotifications() }
              }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 11 : 13) + "px",
                    fontWeight: "bold",
                    color: "#e2eafc"
                  }
                }, ["清空全部"])
              ]) : null
            ]),
            ...notifChildren
          ])
        ])
      ]),

      // Bottom Close Grabber
      h("div", {
        style: Object.assign({
          width: m.scrW + "px",
          height: m.handleH + "px",
          alignItems: "center",
          justifyContent: "center",
          flexShrink: "0",
          marginTop: m.handleGap + "px"
        }, pressFeedback),
        on: { click: () => this.closeShade() }
      }, [
        h("div", {
          style: {
            width: "96px",
            height: "4px",
            borderRadius: "2px",
            backgroundColor: "#4f5b75"
          }
        })
      ])
    ]);
  }
};
