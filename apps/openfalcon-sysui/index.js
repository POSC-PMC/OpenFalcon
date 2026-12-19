// SPDX-License-Identifier: MIT
import * as ofMod from "openfalcon";
import * as pm from "pm";

function clampInt(v, minV, maxV) {
  const n = Math.round(Number(v));
  if (!isFinite(n)) return minV;
  return Math.max(minV, Math.min(maxV, n));
}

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

function computeMetrics(rawW, rawH) {
  const scrW = Math.max(320, Math.round(Number(rawW) || 960));
  const scrH = Math.max(140, Math.round(Number(rawH) || 266));
  const compact = scrH < 210 || scrW < 720;

  const padX = scrW >= 900 ? 16 : (scrW >= 750 ? 12 : 8);
  const padTop = compact ? 4 : 6;
  const padBottom = compact ? 2 : 4;
  const hdrH = compact ? 18 : 22;
  const hdrGap = compact ? 4 : 6;
  const handleH = compact ? 8 : 10;
  const handleGap = compact ? 2 : 4;
  const bodyH = Math.max(96, scrH - padTop - padBottom - hdrH - hdrGap - handleH - handleGap);

  const rowGap = compact ? 6 : 8;
  const colGap = scrW >= 900 ? 12 : (scrW >= 750 ? 10 : 8);
  const subGap = compact ? 6 : 8;

  const rowH = Math.floor((bodyH - rowGap * 2) / 3);
  const innerW = scrW - padX * 2;

  const col1W = Math.round(innerW * 0.225);
  const col2W = Math.round(innerW * 0.285);
  const col3W = innerW - col1W - col2W - colGap * 2;

  const half1W = Math.floor((col1W - subGap) / 2);
  const half1W2 = col1W - half1W - subGap;

  const triW = Math.floor((col2W - subGap * 2) / 3);
  const triW3 = col2W - triW * 2 - subGap * 2;

  const mediaH = compact ? Math.max(46, Math.round(bodyH * 0.42)) : 72;
  const notifH = bodyH - mediaH - rowGap;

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
    rowGap,
    colGap,
    subGap,
    rowH,
    innerW,
    col1W,
    col2W,
    col3W,
    half1W,
    half1W2,
    triW,
    triW3,
    mediaH,
    notifH,
    cardRad: compact ? 14 : 22,
    iconSize: compact ? 18 : 22,
    modeIconSize: compact ? 20 : 24,
    mediaIconSize: compact ? 16 : 20,
    transportBtn: compact ? 30 : 38,
    playBtn: compact ? 34 : 44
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
      lw(2.2);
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
    ctx.beginPath();
    ctx.moveTo(18.5 * u, 5.2 * u);
    ctx.lineTo(19.6 * u, 10.6 * u);
    ctx.lineTo(14.3 * u, 9.4 * u);
    ctx.closePath();
    ctx.fill();
    dot(12, 12, 2.0);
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
    ctx.moveTo(7.4 * u, 5.2 * u);
    ctx.lineTo(19.2 * u, 12.0 * u);
    ctx.lineTo(7.4 * u, 18.8 * u);
    ctx.closePath();
    ctx.fill();
  } else if (kind === "pause") {
    ctx.fillRect(6.4 * u, 5.5 * u, 3.8 * u, 13.0 * u);
    ctx.fillRect(13.8 * u, 5.5 * u, 3.8 * u, 13.0 * u);
  }

  ctx.restore();
}

export default {
  name: "OpenFalconControlShade",
  data() {
    let initW = 960;
    let initH = 266;
    let initSnap = {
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
      gripRightRotates180: false,
      screenRotation: 0,
      guardrailMode: "enforce",
      guardrailInterceptCount: 0,
      shellMode: "openfalcon",
      stockShellAvailable: true,
      homeAppId: "openpen-home",
      topPanelAppId: "openfalcon-sysui",
      stockHomeAppId: "8080222437664451",
      unreadNotifications: 0,
      mediaSession: { active: false, playing: false, paused: false, appId: "", appName: "", title: "", artist: "", positionMs: 0, durationMs: 0 }
    };
    try {
      const rt = ofMod.getRuntimeInfo ? ofMod.getRuntimeInfo() : null;
      if (rt && rt.screenWidth) initW = rt.screenWidth;
      if (rt && rt.screenHeight) initH = rt.screenHeight;
      const s = ofMod.getSystemSnapshot ? ofMod.getSystemSnapshot() : null;
      if (s) initSnap = s;
    } catch (_) {}

    return {
      scrW: initW,
      scrH: initH,
      displayVolume: clampInt(typeof initSnap.volume === "number" ? initSnap.volume : 65, 0, 100),
      displayBrightness: clampInt(typeof initSnap.brightness === "number" ? initSnap.brightness : 80, 5, 100),
      volLockUntil: 0,
      briLockUntil: 0,
      snap: initSnap,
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
          if (it && !isSystemShellId(it.appid, this.snap)) c++;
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
      const btActive = btOn && !route.manualSpeakerOverride;
      const rot180 = s.screenRotation === 180;
      const shellStock = s.shellMode === "stock";
      const isPlaying = !!ms.active && !!ms.playing && !ms.paused;

      const volVal = this.displayVolume;
      const volKind = volVal <= 0 ? "vol-0" : (volVal <= 33 ? "vol-1" : (volVal <= 66 ? "vol-2" : "vol-3"));
      const btKind = routeSpeakerOverride ? "speaker" : (btOn ? "bt" : "bt-off");

      const specs = [
        ["ic_wifi", wifiOn ? "wifi" : "wifi-off", wifiOn ? "#ffffff" : "#9aa1b2", m.iconSize],
        ["ic_bt", btKind, btActive ? "#ffffff" : (routeSpeakerOverride ? "#111318" : "#9aa1b2"), m.iconSize],
        ["ic_grip", "grip", rot180 ? "#111318" : "#e2e6f0", m.modeIconSize],
        ["ic_shell", "shell", shellStock ? "#111318" : "#e2e6f0", m.modeIconSize],
        ["ic_vol", volKind, "#ffffff", m.iconSize],
        ["ic_bri", "sun", "#ffffff", m.iconSize],
        ["ic_home", "home", "#e2e6f0", m.modeIconSize],
        ["ic_tasks", "tasks", "#e2e6f0", m.modeIconSize],
        ["ic_settings", "settings", "#e2e6f0", m.modeIconSize],
        ["ic_note", "note", isPlaying ? "#ffffff" : "#9aa1b2", m.mediaIconSize],
        ["ic_prev", "prev", ms.active ? "#eef2fa" : "#555c6e", m.mediaIconSize],
        ["ic_play", isPlaying ? "pause" : "play", ms.active ? "#111318" : "#8e95a5", m.mediaIconSize],
        ["ic_next", "next", ms.active ? "#eef2fa" : "#555c6e", m.mediaIconSize],
        ["ic_empty", "bell", "#586074", m.iconSize]
      ];

      for (let i = 0; i < specs.length; i++) {
        const sp = specs[i];
        const el = refs[sp[0]];
        if (el) drawVectorIcon(el, sp[1], sp[2], sp[3]);
      }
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
      $falcon.toast(next ? "正在开启 Wi-Fi..." : "已关闭 Wi-Fi");
      this.refresh();
    },
    openStockWifi() {
      if (this.snap && this.snap.stockShellAvailable && ofMod.openStockSettings) {
        ofMod.openStockSettings("wifi");
      } else {
        this.openSettings("net");
      }
    },
    toggleAudioRoute() {
      const rt = this.snap.audioRoute || {};
      if (rt.btConnected) {
        const nextOverride = !rt.manualSpeakerOverride;
        ofMod.setManualSpeakerOverride(nextOverride);
        $falcon.toast(nextOverride ? "已切至本机扬声器" : ("蓝牙: " + (rt.deviceName || "BT")));
      } else {
        const nextBt = !(this.snap.bluetooth && this.snap.bluetooth.enabled);
        ofMod.setBluetoothEnabled(nextBt);
        $falcon.toast(nextBt ? "已开启蓝牙" : "已关闭蓝牙");
      }
      this.refresh();
    },
    openStockBt() {
      if (this.snap && this.snap.stockShellAvailable && ofMod.openStockSettings) {
        ofMod.openStockSettings("bt");
      } else {
        this.openSettings("net");
      }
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
      if (this.snap && !this.snap.stockShellAvailable) {
        this.openSettings("desktop");
        return;
      }
      if (ofMod.switchDesktop) {
        ofMod.switchDesktop("toggle");
      } else if (this.snap && this.snap.shellMode === "stock") {
        ofMod.setShellMode("openfalcon");
      } else {
        ofMod.setShellMode("stock");
      }
    },
    goHome() {
      if (ofMod.goHome) {
        ofMod.goHome();
      } else {
        const target = (this.snap && this.snap.homeAppId) || ((this.snap && this.snap.shellMode === "stock") ? "8080222437664451" : "openpen-home");
        pm.startApp(target, "index");
      }
    },
    openTasks() {
      if (ofMod.openMultitasking) {
        ofMod.openMultitasking();
      } else {
        pm.startApp("SYSTEM_UI", "tasks");
      }
    },
    openSettings(tab) {
      if (ofMod.openSystemSettings) {
        ofMod.openSystemSettings(tab || "");
      } else {
        pm.startApp("SYSTEM_UI", tab ? ("settings?tab=" + tab) : "settings");
      }
    },
    openStockSettings() {
      if (this.snap && this.snap.stockShellAvailable && ofMod.openStockSettings) {
        ofMod.openStockSettings("index");
      } else {
        this.openSettings("");
      }
    },
    mediaAction(act) {
      ofMod.dispatchMediaControl(act, 0);
      setTimeout(() => this.refresh(), 80);
      setTimeout(() => this.refresh(), 320);
    },
    openMediaApp() {
      const ms = (this.snap && this.snap.mediaSession) || {};
      if (!ms.active || !ms.appId) return;
      if (ms.actionUrl) {
        let rest = String(ms.actionUrl);
        if (rest.indexOf("falcon://") === 0) rest = rest.slice(9);
        const sl = rest.indexOf("/");
        const appId = sl >= 0 ? rest.slice(0, sl) : rest;
        const page = sl >= 0 ? (rest.slice(sl + 1) || "index") : "index";
        if (appId) {
          pm.startApp(appId, page);
          return;
        }
      }
      if (this.snap && ms.appId === this.snap.homeAppId) {
        this.closeShade();
        return;
      }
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
    const wifiLabel = wifiObj.connected ? (wifiObj.ssid || "Wi-Fi") : "Wi-Fi";

    const btOn = !!route.btConnected || !!btObj.enabled;
    const routeSpeakerOverride = !!route.btConnected && !!route.manualSpeakerOverride;
    const btActive = btOn && !route.manualSpeakerOverride;
    const btLabel = route.btConnected
      ? (routeSpeakerOverride ? "扬声器" : (route.deviceName || "蓝牙"))
      : "蓝牙";

    const rot180 = s.screenRotation === 180;
    const shellStock = s.shellMode === "stock";
    const isPlaying = !!ms.active && !!ms.playing && !ms.paused;
    const notifLen = this.notifications.length;

    const volVal = clampInt(this.displayVolume, 0, 100);
    const briVal = clampInt(this.displayBrightness, 5, 100);
    const volFillPx = Math.round((volVal / 100) * m.col2W);
    const briRatio = (briVal - 5) / 95;
    const briFillPx = Math.round(Math.max(0.06, briRatio) * m.col2W);

    const pct = ms.durationMs > 0
      ? Math.max(0, Math.min(100, Math.round(((ms.positionMs || 0) * 100) / ms.durationMs)))
      : (ms.playing ? 50 : 0);

    const batPct = clampInt(bat.level !== undefined ? bat.level : 100, 0, 100);
    const batColor = bat.charging ? "#34c759" : (batPct <= 20 ? "#ff9f0a" : "#d6dae6");
    const batFillW = Math.max(2, Math.round((batPct / 100) * 16));

    const press = { "opacity:active": "0.72" };

    const renderConnectivityCapsule = (opts) => {
      const bgStyle = opts.tone === "blue"
        ? { backgroundColor: "#0a84ff" }
        : (opts.tone === "amber" ? { backgroundColor: "#ff9f0a" } : { backgroundColor: "#1c1e26" });
      const fgCol = opts.tone === "blue" ? "#ffffff" : (opts.tone === "amber" ? "#111318" : "#e5e9f2");
      const chevCol = opts.tone === "blue" ? "rgba(255,255,255,0.68)" : (opts.tone === "amber" ? "rgba(17,19,24,0.62)" : "#5c6375");
      const onObj = { click: opts.onClick };
      if (opts.onLongPress) onObj.longpress = opts.onLongPress;
      return h("div", {
        style: Object.assign({
          width: m.col1W + "px",
          height: m.rowH + "px",
          borderRadius: m.cardRad + "px",
          paddingLeft: (m.compact ? 11 : 15) + "px",
          paddingRight: (m.compact ? 10 : 13) + "px",
          flexDirection: "row",
          alignItems: "center",
          justifyContent: "space-between"
        }, bgStyle, press),
        on: onObj
      }, [
        h("div", {
          style: { flex: "1", flexDirection: "row", alignItems: "center", marginRight: "4px" }
        }, [
          h("canvas", {
            ref: opts.iconRef,
            attrs: { width: String(m.iconSize), height: String(m.iconSize) },
            style: { width: m.iconSize + "px", height: m.iconSize + "px", marginRight: (m.compact ? 8 : 11) + "px", flexShrink: "0", pointerEvents: "none" }
          }),
          h("text", {
            style: {
              fontSize: (m.compact ? 12 : 14) + "px",
              fontWeight: "bold",
              color: fgCol,
              maxLines: "1",
              flex: "1"
            }
          }, [opts.label])
        ]),
        h("text", {
          style: {
            fontSize: (m.compact ? 14 : 16) + "px",
            fontWeight: "bold",
            color: chevCol,
            flexShrink: "0"
          }
        }, ["›"])
      ]);
    };

    const renderSquircleIcon = (opts) => {
      const onObj = { click: opts.onClick };
      if (opts.onLongPress) onObj.longpress = opts.onLongPress;
      return h("div", {
        style: Object.assign({
          width: opts.w + "px",
          height: m.rowH + "px",
          borderRadius: m.cardRad + "px",
          backgroundColor: opts.active ? "#f2f4f8" : "#1c1e26",
          alignItems: "center",
          justifyContent: "center",
          position: "relative"
        }, press),
        on: onObj
      }, [
        opts.badgeCount > 0 ? h("div", {
          style: {
            position: "absolute",
            top: (m.compact ? 4 : 6) + "px",
            right: (m.compact ? 5 : 7) + "px",
            height: (m.compact ? 14 : 18) + "px",
            paddingLeft: "5px",
            paddingRight: "5px",
            borderRadius: "9px",
            backgroundColor: "#0a84ff",
            alignItems: "center",
            justifyContent: "center"
          }
        }, [
          h("text", {
            style: {
              fontSize: (m.compact ? 9 : 11) + "px",
              fontWeight: "bold",
              color: "#ffffff"
            }
          }, [String(opts.badgeCount)])
        ]) : null,
        opts.warnDot ? h("div", {
          style: {
            position: "absolute",
            top: (m.compact ? 6 : 9) + "px",
            right: (m.compact ? 6 : 9) + "px",
            width: "7px",
            height: "7px",
            borderRadius: "4px",
            backgroundColor: "#ff9f0a"
          }
        }) : null,
        h("canvas", {
          ref: opts.iconRef,
          attrs: { width: String(m.modeIconSize), height: String(m.modeIconSize) },
          style: { width: m.modeIconSize + "px", height: m.modeIconSize + "px", pointerEvents: "none" }
        })
      ]);
    };

    const renderCapsuleSlider = (opts) => {
      const fillCornerR = opts.pct >= 96 ? "0px" : "8px";
      return h("div", {
        style: {
          width: m.col2W + "px",
          height: m.rowH + "px",
          borderRadius: m.cardRad + "px",
          backgroundColor: "#1c1e26",
          overflow: "hidden",
          position: "relative"
        }
      }, [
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
            pointerEvents: "none"
          }
        }),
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
            width: m.col2W + "px",
            height: m.rowH + "px"
          },
          on: {
            changing: (e) => opts.onSeek(e, false),
            change: (e) => opts.onSeek(e, true)
          }
        }),
        h("div", {
          style: {
            position: "absolute",
            left: "0px",
            top: "0px",
            width: m.col2W + "px",
            height: m.rowH + "px",
            paddingLeft: (m.compact ? 12 : 16) + "px",
            paddingRight: (m.compact ? 12 : 16) + "px",
            flexDirection: "row",
            alignItems: "center",
            justifyContent: "space-between",
            pointerEvents: "none"
          }
        }, [
          h("canvas", {
            ref: opts.iconRef,
            attrs: { width: String(m.iconSize), height: String(m.iconSize) },
            style: { width: m.iconSize + "px", height: m.iconSize + "px", pointerEvents: "none" }
          }),
          h("text", {
            style: {
              fontSize: (m.compact ? 12 : 14) + "px",
              fontWeight: "bold",
              color: "rgba(255,255,255,0.88)",
              maxLines: "1"
            }
          }, [opts.readout])
        ])
      ]);
    };

    const notifWellContent = notifLen > 0
      ? [
          h("div", {
            style: {
              flexDirection: "row",
              alignItems: "center",
              justifyContent: "space-between",
              marginBottom: (m.compact ? 4 : 6) + "px",
              flexShrink: "0"
            }
          }, [
            h("text", {
              style: {
                fontSize: (m.compact ? 11 : 12) + "px",
                fontWeight: "bold",
                color: "#8e96a8"
              }
            }, ["通知 · " + notifLen]),
            h("div", {
              style: Object.assign({
                height: (m.compact ? 22 : 26) + "px",
                paddingLeft: "11px",
                paddingRight: "11px",
                borderRadius: "13px",
                backgroundColor: "#222632",
                alignItems: "center",
                justifyContent: "center"
              }, press),
              on: { click: () => this.clearAllNotifications() }
            }, [
              h("text", {
                style: {
                  fontSize: (m.compact ? 10 : 11) + "px",
                  fontWeight: "bold",
                  color: "#d6dce8"
                }
              }, ["清空"])
            ])
          ]),
          h("scroller", {
            attrs: { scrollDirection: "vertical" },
            style: { flex: "1", width: "100%" }
          }, this.notifications.map((n) =>
            h("div", {
              key: String(n.id),
              style: Object.assign({
                minHeight: (m.compact ? 38 : 48) + "px",
                borderRadius: (m.compact ? 12 : 14) + "px",
                backgroundColor: "#1e212b",
                paddingTop: (m.compact ? 5 : 7) + "px",
                paddingBottom: (m.compact ? 5 : 7) + "px",
                paddingLeft: (m.compact ? 9 : 11) + "px",
                paddingRight: (m.compact ? 6 : 7) + "px",
                marginBottom: (m.compact ? 4 : 6) + "px",
                flexDirection: "row",
                alignItems: "center",
                justifyContent: "space-between"
              }, press),
              on: { click: () => this.openNotification(n) }
            }, [
              h("div", {
                style: { flex: "1", flexDirection: "column", justifyContent: "center", marginRight: "6px" }
              }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 11 : 13) + "px",
                    fontWeight: "bold",
                    color: "#f2f4f8",
                    maxLines: "1"
                  }
                }, [(n.appName ? n.appName + " · " : "") + (n.title || "通知")]),
                n.body ? h("text", {
                  style: {
                    fontSize: (m.compact ? 10 : 11) + "px",
                    color: "#8e96a8",
                    maxLines: "1",
                    marginTop: "1px"
                  }
                }, [n.body]) : null
              ]),
              h("div", {
                style: Object.assign({
                  width: (m.compact ? 28 : 36) + "px",
                  height: (m.compact ? 28 : 36) + "px",
                  borderRadius: (m.compact ? 14 : 18) + "px",
                  backgroundColor: "#282c38",
                  alignItems: "center",
                  justifyContent: "center",
                  flexShrink: "0"
                }, press),
                on: { click: (e) => this.dismissNotification(n.id, e) }
              }, [
                h("text", {
                  style: {
                    fontSize: (m.compact ? 14 : 17) + "px",
                    fontWeight: "bold",
                    color: "#cfd6e6"
                  }
                }, ["×"])
              ])
            ])
          ))
        ]
      : [
          h("div", {
            style: { flex: "1", alignItems: "center", justifyContent: "center", flexDirection: "row" }
          }, [
            h("canvas", {
              ref: "ic_empty",
              attrs: { width: String(m.iconSize), height: String(m.iconSize) },
              style: { width: m.iconSize + "px", height: m.iconSize + "px", marginRight: "7px", pointerEvents: "none" }
            }),
            h("text", {
              style: {
                fontSize: (m.compact ? 11 : 13) + "px",
                color: "#586074"
              }
            }, ["无通知"])
          ])
        ];

    return h("div", {
      style: {
        width: "100vw",
        height: "100vh",
        backgroundColor: "#08090d",
        flexDirection: "column",
        paddingTop: m.padTop + "px",
        paddingBottom: m.padBottom + "px",
        paddingLeft: m.padX + "px",
        paddingRight: m.padX + "px"
      }
    }, [
      // Top Minimal Status Strip
      h("div", {
        style: {
          width: m.innerW + "px",
          height: m.hdrH + "px",
          marginBottom: m.hdrGap + "px",
          flexDirection: "row",
          alignItems: "center",
          justifyContent: "space-between",
          flexShrink: "0"
        }
      }, [
        h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
          h("text", {
            style: {
              fontSize: (m.compact ? 12 : 14) + "px",
              fontWeight: "bold",
              color: "#f2f4f8",
              marginRight: "8px"
            }
          }, [s.timeStr || "--:--"]),
          h("text", {
            style: {
              fontSize: (m.compact ? 10 : 11) + "px",
              color: "#7b8296"
            }
          }, [s.dateStr || ""])
        ]),
        h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
          h("div", {
            style: {
              width: "22px",
              height: "12px",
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
                height: "6px",
                borderRadius: "1px",
                backgroundColor: batColor
              }
            })
          ]),
          h("div", {
            style: {
              width: "2px",
              height: "5px",
              borderTopRightRadius: "1px",
              borderBottomRightRadius: "1px",
              backgroundColor: batColor,
              marginRight: "5px"
            }
          }),
          h("text", {
            style: {
              fontSize: (m.compact ? 10 : 12) + "px",
              fontWeight: "bold",
              color: batColor
            }
          }, [batPct + "%"])
        ])
      ]),

      // Main 3-Column Bento Grid
      h("div", {
        style: {
          width: m.innerW + "px",
          height: m.bodyH + "px",
          flexDirection: "row",
          alignItems: "stretch",
          flexShrink: "0"
        }
      }, [
        // Column 1: Connectivity Capsules + Rotation & Shell Mode Squircles
        h("div", {
          style: {
            width: m.col1W + "px",
            height: m.bodyH + "px",
            flexDirection: "column",
            justifyContent: "space-between",
            flexShrink: "0",
            marginRight: m.colGap + "px"
          }
        }, [
          renderConnectivityCapsule({
            tone: wifiOn ? "blue" : "neutral",
            iconRef: "ic_wifi",
            label: wifiLabel,
            onClick: () => this.toggleWifi(),
            onLongPress: () => this.openStockWifi()
          }),
          renderConnectivityCapsule({
            tone: routeSpeakerOverride ? "amber" : (btActive ? "blue" : "neutral"),
            iconRef: "ic_bt",
            label: btLabel,
            onClick: () => this.toggleAudioRoute(),
            onLongPress: () => this.openStockBt()
          }),
          h("div", {
            style: {
              width: m.col1W + "px",
              height: m.rowH + "px",
              flexDirection: "row",
              justifyContent: "space-between"
            }
          }, [
            renderSquircleIcon({
              w: m.half1W,
              active: rot180,
              iconRef: "ic_grip",
              onClick: () => this.toggleGripHand()
            }),
            renderSquircleIcon({
              w: m.half1W2,
              active: shellStock,
              iconRef: "ic_shell",
              onClick: () => this.switchShell()
            })
          ])
        ]),

        // Column 2: Volume & Brightness Capsule Sliders + Home / Tasks / Settings Squircles
        h("div", {
          style: {
            width: m.col2W + "px",
            height: m.bodyH + "px",
            flexDirection: "column",
            justifyContent: "space-between",
            flexShrink: "0",
            marginRight: m.colGap + "px"
          }
        }, [
          renderCapsuleSlider({
            min: 0,
            value: volVal,
            pct: volVal,
            fillPx: volFillPx,
            gradient: "linear-gradient(90deg, #0a84ff, #3b9eff)",
            iconRef: "ic_vol",
            readout: volVal === 0 ? "静音" : String(volVal),
            onSeek: (e, c) => this.onVolumeSeek(e, c)
          }),
          renderCapsuleSlider({
            min: 5,
            value: briVal,
            pct: briVal,
            fillPx: briFillPx,
            gradient: "linear-gradient(90deg, #c97a00, #f59e0b)",
            iconRef: "ic_bri",
            readout: String(briVal),
            onSeek: (e, c) => this.onBrightnessSeek(e, c)
          }),
          h("div", {
            style: {
              width: m.col2W + "px",
              height: m.rowH + "px",
              flexDirection: "row",
              justifyContent: "space-between"
            }
          }, [
            renderSquircleIcon({
              w: m.triW,
              active: false,
              iconRef: "ic_home",
              onClick: () => this.goHome()
            }),
            renderSquircleIcon({
              w: m.triW,
              active: false,
              iconRef: "ic_tasks",
              badgeCount: this.runningCount,
              onClick: () => this.openTasks()
            }),
            renderSquircleIcon({
              w: m.triW3,
              active: false,
              iconRef: "ic_settings",
              warnDot: s.guardrailMode === "off",
              onClick: () => this.openSettings(""),
              onLongPress: () => this.openStockSettings()
            })
          ])
        ]),

        // Column 3: Now Playing Card + Notification Well
        h("div", {
          style: {
            width: m.col3W + "px",
            height: m.bodyH + "px",
            flexDirection: "column",
            justifyContent: "space-between",
            flexShrink: "0"
          }
        }, [
          // Now Playing Card
          h("div", {
            style: {
              width: m.col3W + "px",
              height: m.mediaH + "px",
              borderRadius: m.cardRad + "px",
              backgroundColor: "#1c1e26",
              paddingLeft: (m.compact ? 10 : 14) + "px",
              paddingRight: (m.compact ? 10 : 12) + "px",
              paddingTop: (m.compact ? 6 : 9) + "px",
              paddingBottom: (m.compact ? 6 : 8) + "px",
              flexDirection: "column",
              justifyContent: "space-between",
              overflow: "hidden"
            }
          }, [
            h("div", {
              style: {
                flex: "1",
                flexDirection: "row",
                alignItems: "center",
                justifyContent: "space-between"
              }
            }, [
              h("div", {
                style: Object.assign({
                  flex: "1",
                  flexDirection: "row",
                  alignItems: "center",
                  marginRight: "8px"
                }, press),
                on: { click: () => this.openMediaApp() }
              }, [
                h("div", {
                  style: {
                    width: (m.compact ? 32 : 40) + "px",
                    height: (m.compact ? 32 : 40) + "px",
                    borderRadius: (m.compact ? 10 : 12) + "px",
                    backgroundColor: isPlaying ? "#0a84ff" : "#282c38",
                    alignItems: "center",
                    justifyContent: "center",
                    marginRight: (m.compact ? 8 : 11) + "px",
                    flexShrink: "0"
                  }
                }, [
                  h("canvas", {
                    ref: "ic_note",
                    attrs: { width: String(m.mediaIconSize), height: String(m.mediaIconSize) },
                    style: { width: m.mediaIconSize + "px", height: m.mediaIconSize + "px", pointerEvents: "none" }
                  })
                ]),
                h("div", {
                  style: { flex: "1", flexDirection: "column", justifyContent: "center" }
                }, [
                  h("text", {
                    style: {
                      fontSize: (m.compact ? 12 : 14) + "px",
                      fontWeight: "bold",
                      color: ms.active ? "#f2f4f8" : "#8e95a8",
                      maxLines: "1"
                    }
                  }, [ms.active ? (ms.title || ms.appName || "正在播放") : "未在播放"]),
                  ms.active && ms.artist ? h("text", {
                    style: {
                      fontSize: (m.compact ? 10 : 11) + "px",
                      color: "#8e95a8",
                      maxLines: "1",
                      marginTop: "2px"
                    }
                  }, [ms.artist]) : null
                ])
              ]),
              h("div", {
                style: { flexDirection: "row", alignItems: "center", flexShrink: "0" }
              }, [
                h("div", {
                  style: Object.assign({
                    width: m.transportBtn + "px",
                    height: m.transportBtn + "px",
                    borderRadius: Math.round(m.transportBtn / 2) + "px",
                    backgroundColor: "#282c38",
                    alignItems: "center",
                    justifyContent: "center",
                    marginRight: "6px"
                  }, press),
                  on: { click: () => this.mediaAction("previous") }
                }, [
                  h("canvas", {
                    ref: "ic_prev",
                    attrs: { width: String(m.mediaIconSize), height: String(m.mediaIconSize) },
                    style: { width: m.mediaIconSize + "px", height: m.mediaIconSize + "px", pointerEvents: "none" }
                  })
                ]),
                h("div", {
                  style: Object.assign({
                    width: m.playBtn + "px",
                    height: m.playBtn + "px",
                    borderRadius: Math.round(m.playBtn / 2) + "px",
                    backgroundColor: ms.active ? "#f2f4f8" : "#282c38",
                    alignItems: "center",
                    justifyContent: "center",
                    marginRight: "6px"
                  }, press),
                  on: { click: () => this.mediaAction("toggle") }
                }, [
                  h("canvas", {
                    ref: "ic_play",
                    attrs: { width: String(m.mediaIconSize), height: String(m.mediaIconSize) },
                    style: { width: m.mediaIconSize + "px", height: m.mediaIconSize + "px", pointerEvents: "none" }
                  })
                ]),
                h("div", {
                  style: Object.assign({
                    width: m.transportBtn + "px",
                    height: m.transportBtn + "px",
                    borderRadius: Math.round(m.transportBtn / 2) + "px",
                    backgroundColor: "#282c38",
                    alignItems: "center",
                    justifyContent: "center"
                  }, press),
                  on: { click: () => this.mediaAction("next") }
                }, [
                  h("canvas", {
                    ref: "ic_next",
                    attrs: { width: String(m.mediaIconSize), height: String(m.mediaIconSize) },
                    style: { width: m.mediaIconSize + "px", height: m.mediaIconSize + "px", pointerEvents: "none" }
                  })
                ])
              ])
            ]),
            ms.active && ms.durationMs > 0 ? h("div", {
              style: {
                width: "100%",
                height: "3px",
                borderRadius: "2px",
                backgroundColor: "#282c38",
                flexDirection: "row",
                marginTop: "4px"
              }
            }, [
              h("div", {
                style: {
                  width: pct + "%",
                  height: "3px",
                  borderRadius: "2px",
                  backgroundColor: isPlaying ? "#0a84ff" : "#8e95a8"
                }
              })
            ]) : null
          ]),

          // Notification Well
          h("div", {
            style: {
              width: m.col3W + "px",
              height: m.notifH + "px",
              borderRadius: m.cardRad + "px",
              backgroundColor: "#13151b",
              paddingTop: (m.compact ? 6 : 9) + "px",
              paddingBottom: (m.compact ? 6 : 9) + "px",
              paddingLeft: (m.compact ? 9 : 12) + "px",
              paddingRight: (m.compact ? 9 : 12) + "px",
              flexDirection: "column",
              flexShrink: "0"
            }
          }, notifWellContent)
        ])
      ]),

      // Bottom Grabber
      h("div", {
        style: Object.assign({
          width: m.innerW + "px",
          height: m.handleH + "px",
          alignItems: "center",
          justifyContent: "center",
          flexShrink: "0",
          marginTop: m.handleGap + "px"
        }, press),
        on: { click: () => this.closeShade() }
      }, [
        h("div", {
          style: {
            width: "52px",
            height: "4px",
            borderRadius: "2px",
            backgroundColor: "#343946"
          }
        })
      ])
    ]);
  }
};
