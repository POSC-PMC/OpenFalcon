// SPDX-License-Identifier: MIT
import * as fs from "fs";
import * as ofMod from "openfalcon";
import * as pm from "pm";

const MEDIA_EXTS = {
  ".mp4": "video",
  ".mkv": "video",
  ".webm": "video",
  ".avi": "video",
  ".mov": "video",
  ".m4v": "video",
  ".ts": "video",
  ".flv": "video",
  ".mp3": "audio",
  ".flac": "audio",
  ".wav": "audio",
  ".ogg": "audio",
  ".m4a": "audio",
  ".aac": "audio"
};

const SCAN_ROOTS = [
  "/userdisk/Videos",
  "/userdisk/Movies",
  "/userdisk/Download",
  "/userdisk/Music",
  "/userdisk",
  "/userdata/media",
  "/oem"
];

const SKIP_DIRS = {
  ".": true,
  "..": true,
  "openfalcon": true,
  "miniapp": true,
  "cache": true,
  "lost+found": true,
  "libs": true
};

function getExtLower(name) {
  if (!name) return "";
  const idx = name.lastIndexOf(".");
  if (idx <= 0) return "";
  return name.slice(idx).toLowerCase();
}

function formatTime(sec) {
  const s = Math.max(0, Math.floor(Number(sec) || 0));
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const r = s % 60;
  const mm = (h > 0 && m < 10) ? ("0" + m) : String(m);
  const rr = (r < 10) ? ("0" + r) : String(r);
  return h > 0 ? (h + ":" + mm + ":" + rr) : (mm + ":" + rr);
}

function formatSize(bytes) {
  const b = Number(bytes) || 0;
  if (b <= 0) return "";
  if (b >= 1024 * 1024 * 1024) return (b / (1024 * 1024 * 1024)).toFixed(1) + " GB";
  if (b >= 1024 * 1024) return (b / (1024 * 1024)).toFixed(1) + " MB";
  if (b >= 1024) return Math.round(b / 1024) + " KB";
  return b + " B";
}

function scanMediaFiles() {
  const seen = {};
  const results = [];

  function walk(dir, depth) {
    let entries;
    try {
      if (!fs.existsSync(dir)) return;
      entries = fs.readdirSync(dir);
    } catch (_) {
      return;
    }
    if (!Array.isArray(entries)) return;
    for (let i = 0; i < entries.length; i++) {
      const entry = entries[i];
      const name = typeof entry === "string" ? entry : (entry && entry.name);
      if (!name || name.charAt(0) === "." || SKIP_DIRS[name]) continue;
      const full = dir === "/" ? ("/" + name) : (dir + "/" + name);
      if (seen[full]) continue;
      let st = null;
      try {
        st = fs.statSync(full);
      } catch (_) {
        continue;
      }
      if (!st) continue;
      const isDir = typeof st.isDirectory === "function" ? st.isDirectory() : !!st.isDirectory;
      if (isDir) {
        if (depth < 2) {
          walk(full, depth + 1);
        }
        continue;
      }
      const ext = getExtLower(name);
      const kind = MEDIA_EXTS[ext];
      if (!kind) continue;
      seen[full] = true;
      results.push({
        path: full,
        name: name,
        dir: dir,
        ext: ext.slice(1).toUpperCase(),
        kind: kind,
        size: Number(st.size) || 0
      });
    }
  }

  for (let i = 0; i < SCAN_ROOTS.length; i++) {
    walk(SCAN_ROOTS[i], 0);
  }

  results.sort((a, b) => {
    if (a.kind !== b.kind) return a.kind === "video" ? -1 : 1;
    return a.name.localeCompare(b.name);
  });
  return results;
}

export default {
  name: "OpenFalconVideoPlayer",
  data() {
    return {
      files: [],
      scanning: false,
      currentItem: null,
      playingSrc: "",
      paused: false,
      loop: false,
      muted: false,
      rateIndex: 1,
      rates: [0.75, 1.0, 1.25, 1.5, 2.0],
      currentTime: 0,
      duration: 0,
      showHud: true,
      hudHideAt: 0,
      tickTimer: 0,
      isCompact: false
    };
  },
  mounted() {
    try {
      const snap = ofMod.getSystemSnapshot && ofMod.getSystemSnapshot();
      if (snap && snap.screenWidth && snap.screenWidth <= 600) {
        this.isCompact = true;
      }
    } catch (_) {}

    this.refreshFiles();
    const initOpts = this.collectPageOptions();
    if (initOpts.src) {
      this.applyLaunchOptions(initOpts);
    } else {
      const directSrc = this.resolveInitialSrc();
      if (directSrc) {
        this.applyLaunchOptions({ src: directSrc, title: "" });
      }
    }
  },
  beforeDestroy() {
    this.stopPlayerAndTimer();
  },
  methods: {
    collectPageOptions(explicitOpts) {
      const pick = (obj, key) => (obj && typeof obj === "object" && obj[key] ? String(obj[key]) : "");
      const sources = [
        explicitOpts,
        this.$page && this.$page.loadOptions,
        this.$page && this.$page.options,
        this.$page && this.$page.$options,
        this.$page && this.$page.query,
        typeof globalThis !== "undefined" ? globalThis.__pageQuery : null
      ];
      let src = this.url || this.videoPath || this.src || this.path || "";
      let title = this.title || "";
      for (let i = 0; i < sources.length; i++) {
        const o = sources[i];
        if (!src) src = pick(o, "url") || pick(o, "videoPath") || pick(o, "src") || pick(o, "path");
        if (!title) title = pick(o, "title");
      }
      return { src: typeof src === "string" ? src : "", title: typeof title === "string" ? title : "" };
    },
    resolveInitialSrc() {
      return this.collectPageOptions().src;
    },
    applyLaunchOptions(opts) {
      const resolved = this.collectPageOptions(opts);
      const rawSrc = resolved.src;
      if (!rawSrc) return;
      const parts = rawSrc.split("/");
      const rawName = (parts[parts.length - 1] || rawSrc).split("?")[0] || rawSrc;
      const displayName = resolved.title || rawName;
      this.openItem({
        path: rawSrc,
        name: displayName,
        dir: rawSrc.indexOf("://") >= 0 ? rawSrc.split("/").slice(0, 3).join("/") : (rawSrc.slice(0, Math.max(0, rawSrc.length - rawName.length - 1)) || "/"),
        ext: getExtLower(rawName).slice(1).toUpperCase() || "MEDIA",
        kind: "video",
        size: 0
      });
    },
    onLoad(opts) {
      this.applyLaunchOptions(opts);
    },
    onNewOptions(opts) {
      this.applyLaunchOptions(opts);
    },
    onShow() {
      if (!this.currentItem) {
        this.refreshFiles();
      }
    },
    onHide() {
      if (this.currentItem && !this.paused) {
        this.togglePlayPause();
      }
    },
    refreshFiles() {
      this.scanning = true;
      this.files = scanMediaFiles();
      this.scanning = false;
    },
    exitApp() {
      this.stopPlayerAndTimer();
      try {
        pm.startApp("openpen-home", "index");
      } catch (_) {
        try {
          if (this.$app && this.$app.exit) this.$app.exit();
        } catch (__) {}
      }
    },
    openItem(item) {
      if (!item || !item.path) return;
      this.currentItem = item;
      this.playingSrc = item.path.indexOf("://") >= 0 ? item.path : ("file://" + item.path);
      this.paused = false;
      this.currentTime = 0;
      this.duration = 0;
      this.rateIndex = 1;
      this.bumpHud();
      this.startTimer();
      this.$nextTick(() => {
        const p = this.$refs.player;
        if (p) {
          if (p.setRate) p.setRate(1.0);
          if (p.play) p.play(0);
        }
      });
    },
    backToList() {
      this.stopPlayerAndTimer();
      this.currentItem = null;
      this.playingSrc = "";
    },
    stopPlayerAndTimer() {
      if (this.tickTimer) {
        clearInterval(this.tickTimer);
        this.tickTimer = 0;
      }
      const p = this.$refs.player;
      if (p && p.stop) {
        try { p.stop(0); } catch (_) {}
      }
    },
    startTimer() {
      if (this.tickTimer) clearInterval(this.tickTimer);
      this.tickTimer = setInterval(() => {
        const p = this.$refs.player;
        if (!p) return;
        const pos = Number(p.currentTime);
        const dur = Number(p.duration);
        if (isFinite(pos) && pos >= 0) this.currentTime = pos;
        if (isFinite(dur) && dur > 0) this.duration = dur;
        this.paused = !!p.paused;
        if (this.showHud && !this.paused && this.hudHideAt > 0 && Date.now() >= this.hudHideAt) {
          this.showHud = false;
        }
      }, 250);
    },
    bumpHud() {
      this.showHud = true;
      this.hudHideAt = Date.now() + 4500;
    },
    onVideoTap() {
      if (this.showHud) {
        this.showHud = false;
        this.hudHideAt = 0;
      } else {
        this.bumpHud();
      }
    },
    onVideoEnded() {
      this.paused = true;
      this.showHud = true;
      this.hudHideAt = 0;
    },
    togglePlayPause(e) {
      if (e && e.stopPropagation) e.stopPropagation();
      const p = this.$refs.player;
      if (!p) return;
      if (p.paused) {
        if (p.ended && p.seekto) {
          p.seekto(0);
        }
        if (p.resume) p.resume();
        else if (p.play) p.play(this.currentTime);
        this.paused = false;
      } else {
        if (p.pause) p.pause();
        this.paused = true;
      }
      this.bumpHud();
    },
    seekRelative(deltaSec, e) {
      if (e && e.stopPropagation) e.stopPropagation();
      const p = this.$refs.player;
      if (!p) return;
      const maxD = this.duration > 0 ? this.duration : (this.currentTime + 60);
      const target = Math.max(0, Math.min(maxD, this.currentTime + deltaSec));
      this.currentTime = target;
      if (p.seekto) p.seekto(target);
      this.bumpHud();
    },
    onSeekChange(e) {
      const p = this.$refs.player;
      if (!p) return;
      const raw = e && (e.value !== undefined ? e.value : (e.detail ? e.detail.value : 0));
      const sec = Math.max(0, Number(raw) || 0);
      this.currentTime = sec;
      if (p.seekto) p.seekto(sec);
      this.bumpHud();
    },
    cycleRate(e) {
      if (e && e.stopPropagation) e.stopPropagation();
      this.rateIndex = (this.rateIndex + 1) % this.rates.length;
      const r = this.rates[this.rateIndex];
      const p = this.$refs.player;
      if (p && p.setRate) p.setRate(r);
      this.bumpHud();
    },
    toggleLoop(e) {
      if (e && e.stopPropagation) e.stopPropagation();
      this.loop = !this.loop;
      const p = this.$refs.player;
      if (p) p.loop = this.loop;
      this.bumpHud();
    },
    renderLibrary(h) {
      const padH = this.isCompact ? "14px" : "22px";
      const rowNodes = [];

      if (this.files.length === 0) {
        rowNodes.push(
          h("div", {
            style: {
              flex: 1,
              flexDirection: "column",
              alignItems: "center",
              justifyContent: "center",
              padding: "24px"
            }
          }, [
            h("text", {
              style: { color: "#CBD5E1", fontSize: "17px", fontWeight: "bold", marginBottom: "8px" }
            }, [this.scanning ? "正在扫描媒体文件..." : "未找到本地视频或音频文件"]),
            h("text", {
              style: { color: "#64748B", fontSize: "13px" }
            }, ["支持扫描 /userdisk/Videos、Movies、Download、Music 与 /oem 中的 MP4/MKV/MP3 等媒体"])
          ])
        );
      } else {
        for (let i = 0; i < this.files.length; i++) {
          const item = this.files[i];
          const isVideo = item.kind === "video";
          rowNodes.push(
            h("div", {
              key: item.path,
              on: { click: () => this.openItem(item) },
              style: {
                flexDirection: "row",
                alignItems: "center",
                justifyContent: "space-between",
                backgroundColor: "#141B26",
                borderRadius: "10px",
                paddingTop: "10px",
                paddingBottom: "10px",
                paddingLeft: "14px",
                paddingRight: "14px",
                marginBottom: "8px",
                borderWidth: "1px",
                borderColor: "#1F2937"
              }
            }, [
              h("div", {
                style: { flexDirection: "row", alignItems: "center", flex: 1, overflow: "hidden" }
              }, [
                h("div", {
                  style: {
                    width: "44px",
                    height: "32px",
                    borderRadius: "8px",
                    backgroundColor: isVideo ? "#0F3D3E" : "#2D2246",
                    alignItems: "center",
                    justifyContent: "center",
                    marginRight: "12px"
                  }
                }, [
                  h("text", {
                    style: {
                      color: isVideo ? "#34D399" : "#C084FC",
                      fontSize: "11px",
                      fontWeight: "bold"
                    }
                  }, [item.ext || "FILE"])
                ]),
                h("div", { style: { flexDirection: "column", flex: 1, overflow: "hidden" } }, [
                  h("text", {
                    style: {
                      color: "#F8FAFC",
                      fontSize: "15px",
                      fontWeight: "bold",
                      lines: 1,
                      textOverflow: "ellipsis"
                    }
                  }, [item.name]),
                  h("text", {
                    style: {
                      color: "#94A3B8",
                      fontSize: "11px",
                      lines: 1,
                      textOverflow: "ellipsis",
                      marginTop: "2px"
                    }
                  }, [item.dir + (item.size > 0 ? ("  ·  " + formatSize(item.size)) : "")])
                ])
              ]),
              h("text", {
                style: { color: "#38BDF8", fontSize: "14px", fontWeight: "bold", marginLeft: "10px" }
              }, ["播放 ▶"])
            ])
          );
        }
      }

      return h("div", {
        style: {
          width: "100%",
          height: "100%",
          backgroundColor: "#0B111A",
          flexDirection: "column"
        }
      }, [
        h("div", {
          style: {
            height: "48px",
            paddingLeft: padH,
            paddingRight: padH,
            backgroundColor: "#111827",
            borderBottomWidth: "1px",
            borderColor: "#1F2937",
            flexDirection: "row",
            alignItems: "center",
            justifyContent: "space-between"
          }
        }, [
          h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
            h("text", {
              style: { color: "#F8FAFC", fontSize: "17px", fontWeight: "bold", marginRight: "10px" }
            }, ["媒体播放器"]),
            h("text", {
              style: { color: "#94A3B8", fontSize: "12px" }
            }, [this.files.length + " 个文件"])
          ]),
          h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
            h("div", {
              on: { click: this.refreshFiles },
              style: {
                paddingLeft: "12px",
                paddingRight: "12px",
                paddingTop: "6px",
                paddingBottom: "6px",
                borderRadius: "8px",
                backgroundColor: "#1E293B",
                marginRight: "8px"
              }
            }, [
              h("text", { style: { color: "#E2E8F0", fontSize: "13px" } }, ["刷新"])
            ]),
            h("div", {
              on: { click: this.exitApp },
              style: {
                paddingLeft: "12px",
                paddingRight: "12px",
                paddingTop: "6px",
                paddingBottom: "6px",
                borderRadius: "8px",
                backgroundColor: "#1E293B"
              }
            }, [
              h("text", { style: { color: "#E2E8F0", fontSize: "13px" } }, ["退出"])
            ])
          ])
        ]),
        h("list", {
          style: {
            flex: 1,
            paddingLeft: padH,
            paddingRight: padH,
            paddingTop: "10px",
            paddingBottom: "10px"
          }
        }, rowNodes)
      ]);
    },
    renderPlayer(h) {
      const rateVal = this.rates[this.rateIndex];
      const maxSeek = this.duration > 1 ? Math.floor(this.duration) : 100;
      const curSeek = this.duration > 1 ? Math.min(maxSeek, Math.floor(this.currentTime)) : 0;

      const children = [
        h("video", {
          ref: "player",
          attrs: {
            src: this.playingSrc,
            autoplay: "true",
            loop: this.loop ? "true" : "false",
            muted: this.muted ? "true" : "false"
          },
          on: {
            click: this.onVideoTap,
            ended: this.onVideoEnded
          },
          style: {
            width: "100%",
            height: "100%",
            backgroundColor: "#000000"
          }
        })
      ];

      if (this.showHud) {
        children.push(
          h("div", {
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); } },
            style: {
              position: "absolute",
              top: "0px",
              left: "0px",
              right: "0px",
              height: "44px",
              paddingLeft: "16px",
              paddingRight: "16px",
              backgroundColor: "rgba(10, 14, 20, 0.78)",
              flexDirection: "row",
              alignItems: "center",
              justifyContent: "space-between"
            }
          }, [
            h("div", {
              on: { click: this.backToList },
              style: {
                paddingLeft: "12px",
                paddingRight: "12px",
                paddingTop: "5px",
                paddingBottom: "5px",
                borderRadius: "8px",
                backgroundColor: "rgba(255, 255, 255, 0.14)",
                marginRight: "12px"
              }
            }, [
              h("text", { style: { color: "#F8FAFC", fontSize: "13px", fontWeight: "bold" } }, ["← 列表"])
            ]),
            h("text", {
              style: {
                flex: 1,
                color: "#F8FAFC",
                fontSize: "14px",
                fontWeight: "bold",
                lines: 1,
                textOverflow: "ellipsis"
              }
            }, [this.currentItem ? this.currentItem.name : ""])
          ])
        );

        children.push(
          h("div", {
            on: { click: (e) => { if (e && e.stopPropagation) e.stopPropagation(); } },
            style: {
              position: "absolute",
              bottom: "0px",
              left: "0px",
              right: "0px",
              paddingLeft: "16px",
              paddingRight: "16px",
              paddingTop: "6px",
              paddingBottom: "8px",
              backgroundColor: "rgba(10, 14, 20, 0.82)",
              flexDirection: "column"
            }
          }, [
            h("div", { style: { flexDirection: "row", alignItems: "center", marginBottom: "6px" } }, [
              h("text", {
                style: { color: "#CBD5E1", fontSize: "11px", width: "44px" }
              }, [formatTime(this.currentTime)]),
              h("seekbar", {
                attrs: {
                  min: "0",
                  max: String(maxSeek),
                  value: String(curSeek),
                  trackColor: "#334155",
                  activeColor: "#34D399",
                  thumbColor: "#FFFFFF"
                },
                on: { change: this.onSeekChange },
                style: { flex: 1, height: "22px", marginLeft: "6px", marginRight: "6px" }
              }),
              h("text", {
                style: { color: "#94A3B8", fontSize: "11px", width: "44px", textAlign: "right" }
              }, [this.duration > 0 ? formatTime(this.duration) : "--:--"])
            ]),
            h("div", {
              style: { flexDirection: "row", alignItems: "center", justifyContent: "space-between" }
            }, [
              h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
                h("div", {
                  on: { click: (e) => this.seekRelative(-10, e) },
                  style: {
                    paddingLeft: "10px", paddingRight: "10px", paddingTop: "5px", paddingBottom: "5px",
                    borderRadius: "8px", backgroundColor: "#1E293B", marginRight: "8px"
                  }
                }, [h("text", { style: { color: "#E2E8F0", fontSize: "12px" } }, ["-10s"])]),
                h("div", {
                  on: { click: this.togglePlayPause },
                  style: {
                    paddingLeft: "16px", paddingRight: "16px", paddingTop: "5px", paddingBottom: "5px",
                    borderRadius: "8px", backgroundColor: "#10B981", marginRight: "8px"
                  }
                }, [h("text", { style: { color: "#052E16", fontSize: "13px", fontWeight: "bold" } }, [this.paused ? "播放" : "暂停"])]),
                h("div", {
                  on: { click: (e) => this.seekRelative(10, e) },
                  style: {
                    paddingLeft: "10px", paddingRight: "10px", paddingTop: "5px", paddingBottom: "5px",
                    borderRadius: "8px", backgroundColor: "#1E293B"
                  }
                }, [h("text", { style: { color: "#E2E8F0", fontSize: "12px" } }, ["+10s"])])
              ]),
              h("div", { style: { flexDirection: "row", alignItems: "center" } }, [
                h("div", {
                  on: this.cycleRate,
                  style: {
                    paddingLeft: "10px", paddingRight: "10px", paddingTop: "5px", paddingBottom: "5px",
                    borderRadius: "8px", backgroundColor: "#1E293B", marginRight: "8px"
                  }
                }, [h("text", { style: { color: "#38BDF8", fontSize: "12px", fontWeight: "bold" } }, [rateVal + "x"])]),
                h("div", {
                  on: this.toggleLoop,
                  style: {
                    paddingLeft: "10px", paddingRight: "10px", paddingTop: "5px", paddingBottom: "5px",
                    borderRadius: "8px",
                    backgroundColor: this.loop ? "#0F3D3E" : "#1E293B"
                  }
                }, [h("text", { style: { color: this.loop ? "#34D399" : "#94A3B8", fontSize: "12px" } }, [this.loop ? "循环开" : "单次"])])
              ])
            ])
          ])
        );
      }

      return h("div", {
        style: {
          width: "100%",
          height: "100%",
          backgroundColor: "#000000",
          position: "relative"
        }
      }, children);
    }
  },
  render(h) {
    return this.currentItem ? this.renderPlayer(h) : this.renderLibrary(h);
  }
};
