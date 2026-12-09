// SPDX-License-Identifier: MIT
import * as wifi from "wifi";
import * as volume from "volume";
import * as systemInfo from "systemInfo";
import * as globalMod from "global";
import * as aiMod from "ai";

export default {
  name: "OpenPenSettings",
  data() {
    return {
      brightness: 65,
      vol: 60,
      gripHand: "right",
      defaultDesktop: "openfalcon",
      denialInstalled: false,
      denialVersion: "",
      ocrModel: "ppocrv5-mobile",
      asrModel: "sense-voice-zh-en-ja-ko-yue",
      ocrModels: [],
      asrModels: [],
      inputPreview: "",
      wifiConnected: false,
      connectedSsid: "",
      wifiState: "未连接",
      wifiIp: "",
      scanning: false,
      connectingSsid: "",
      scanHint: "正在搜索附近 2.4GHz 热点...",
      networks: [],
      sn: "",
      mac: "",
      renderer: "GLES2",
      imeUuid: "",
      pollTimer: 0
    };
  },
  mounted() {
    this.reload();
    this.scanWifi(true);
  },
  beforeDestroy() {
    if (this.pollTimer) clearInterval(this.pollTimer);
  },
  methods: {
    reload() {
      try { this.brightness = globalMod.getBrightness(); } catch (_) {}
      try {
        const gh = globalMod.getGripHand();
        if (gh === "left" || gh === "right") this.gripHand = gh;
      } catch (_) {}
      try {
        if (globalMod.getDesktopInfo) {
          const d = globalMod.getDesktopInfo();
          if (d) {
            this.defaultDesktop = d.defaultDesktop || "openfalcon";
            this.denialInstalled = !!d.denialInstalled;
            this.denialVersion = d.denialVersion || "";
          }
        }
      } catch (_) {}
      try {
        const v = volume.getVolume();
        if (v && typeof v.volume === "number") this.vol = v.volume;
      } catch (_) {}
      try {
        const w = wifi.getStatus();
        if (w) {
          this.wifiConnected = !!w.connected;
          this.connectedSsid = w.connected ? (w.ssid || "") : "";
          if (w.connected) {
            this.wifiState = "已连接: " + (w.ssid || "");
          } else if (w.state === "ASSOCIATING" || w.state === "AUTHENTICATING" || w.state === "FOUR_WAY_HANDSHAKE" || w.state === "GROUP_HANDSHAKE") {
            this.wifiState = "正在握手: " + (w.ssid || this.connectingSsid || "");
          } else {
            this.wifiState = "未连接";
          }
          this.wifiIp = w.ip || "";
        }
      } catch (_) {}
      try {
        const s = systemInfo.getSystemInfo();
        if (s) {
          this.sn = s.sn || "";
          this.mac = s.mac || "";
          this.renderer = s.renderer || "Cairo-SHM";
        }
      } catch (_) {}
      try {
        aiMod.getModels({
          success: (res) => {
            if (!res || !res.ok) return;
            if (res.active_ocr) this.ocrModel = res.active_ocr;
            if (res.active_asr) this.asrModel = res.active_asr;
            const list = Array.isArray(res.models) ? res.models : [];
            this.ocrModels = list.filter((m) => m.task === "ocr");
            this.asrModels = list.filter((m) => m.task === "asr");
          }
        });
      } catch (_) {}
    },
    cycleModel(task) {
      const list = task === "ocr" ? this.ocrModels : this.asrModels;
      if (!list.length) {
        $falcon.toast("未检测到可用 " + task.toUpperCase() + " 模型");
        return;
      }
      const cur = task === "ocr" ? this.ocrModel : this.asrModel;
      let idx = list.findIndex((m) => m.id === cur);
      const next = list[(idx + 1) % list.length];
      if (!next || next.id === cur) {
        $falcon.toast("当前仅安装 1 个 " + task.toUpperCase() + " 模型 (" + cur + ")，可将新模型放入 /userdata/models/" + task);
        return;
      }
      $falcon.toast("正在切换 " + task.toUpperCase() + " 模型: " + next.id + " ...");
      aiMod.selectModel({
        task: task,
        id: next.id,
        success: () => {
          if (task === "ocr") this.ocrModel = next.id;
          else this.asrModel = next.id;
          $falcon.toast("已切换模型: " + next.id);
        },
        fail: (e) => {
          $falcon.toast("切换失败: " + ((e && e.error) || "未知错误"));
        }
      });
    },
    openInputSandbox() {
      const onDone = (uuid, jsonStr) => {
        if (uuid !== this.imeUuid) return;
        globalMod.off("textEditFinished", onDone);
        try {
          const res = JSON.parse(jsonStr || "{}");
          if (res.editConfirmed) {
            this.inputPreview = res.text || "";
            if (this.inputPreview) {
              $falcon.toast("输入内容: " + this.inputPreview);
            }
          }
        } catch (_) {}
      };
      globalMod.on("textEditFinished", onDone);
      this.imeUuid = globalMod.startTextEdit({
        text: this.inputPreview,
        placeholder: "支持拼音26键/9键、直接提笔扫入或点「语音」输入..."
      });
    },
    goBack() {
      if ($falcon.getCurrentPages().length > 1) {
        $falcon.finish();
      } else {
        $falcon.redirectTo("index");
      }
    },
    setBright(v) {
      globalMod.setBrightness(v);
      this.brightness = v;
    },
    setVol(v) {
      volume.setVolume(v);
      this.vol = v;
    },
    setGrip(hand) {
      if (hand !== "left" && hand !== "right") return;
      try { globalMod.setGripHand(hand); } catch (_) {}
      this.gripHand = hand;
      $falcon.toast(hand === "right"
        ? "已切换为右手握笔（屏幕旋转 180° · 右手拼图方向）"
        : "已切换为左手握笔（默认方向 · 左手 OCR 拼图方向）");
    },
    setDefaultDesktopEnv(target) {
      if (!globalMod.setDefaultDesktop) {
        $falcon.toast("当前运行时未启用桌面切换接口");
        return;
      }
      const res = globalMod.setDefaultDesktop(target);
      if (res && res.ok) {
        this.defaultDesktop = target;
        $falcon.toast(target === "denial"
          ? "已将开机默认桌面设为 Denial（重启后自动进入）"
          : "已将开机默认桌面设为 OpenFalcon");
      } else {
        $falcon.toast((res && res.error) || "设置默认桌面失败");
      }
    },
    switchToDenialNow() {
      if (!this.denialInstalled) {
        $falcon.toast("未检测到 /mnt/userdisk/denial，请先执行 scripts/deploy-denial.sh 部署");
        return;
      }
      if (!globalMod.switchDesktop) return;
      $falcon.toast("正在热切换至 Denial 桌面...");
      const res = globalMod.switchDesktop("denial");
      if (res && res.ok === false) {
        $falcon.toast(res.error || "切换失败");
      }
    },
    scanWifi(silent) {
      if (this.scanning) return;
      this.scanning = true;
      this.scanHint = "正在扫描附近 2.4GHz 热点...";
      if (!silent) {
        $falcon.toast("正在扫描附近 2.4GHz Wi-Fi...");
      }
      try {
        wifi.scan({
          success: (list) => {
            this.scanning = false;
            const arr = Array.isArray(list) ? list : [];
            this.networks = arr;
            this.reload();
            if (arr.length > 0) {
              this.scanHint = "已发现 " + arr.length + " 个热点（上下滑动查看更多）";
              if (!silent) {
                $falcon.toast("扫描完成，发现 " + arr.length + " 个热点");
              }
            } else {
              this.scanHint = "未发现附近 2.4GHz 热点（本机仅支持 2.4GHz 频段）";
              if (!silent) {
                $falcon.toast("未发现附近 2.4GHz 热点");
              }
            }
          },
          complete: () => {
            this.scanning = false;
          }
        });
      } catch (_) {
        this.scanning = false;
        this.scanHint = "Wi-Fi 扫描调用失败";
      }
    },
    startConnectPoll(targetSsid) {
      if (this.pollTimer) clearInterval(this.pollTimer);
      this.connectingSsid = targetSsid;
      let ticks = 0;
      this.pollTimer = setInterval(() => {
        ticks++;
        this.reload();
        if (this.wifiConnected && this.connectedSsid === targetSsid) {
          if (this.wifiIp || ticks >= 4) {
            clearInterval(this.pollTimer);
            this.pollTimer = 0;
            this.connectingSsid = "";
            $falcon.toast("已连接 " + targetSsid + (this.wifiIp ? (" · " + this.wifiIp) : ""));
          }
        } else if (ticks >= 8) {
          clearInterval(this.pollTimer);
          this.pollTimer = 0;
          this.connectingSsid = "";
          $falcon.toast("连接未完成，请检查密码或热点认证");
        }
      }, 1500);
    },
    disconnectWifi() {
      try {
        wifi.disconnect();
        this.wifiConnected = false;
        this.connectedSsid = "";
        this.wifiIp = "";
        this.wifiState = "已断开";
        $falcon.toast("已断开当前 Wi-Fi");
        setTimeout(() => this.reload(), 800);
      } catch (_) {}
    },
    connectNetwork(net) {
      if (!net || !net.ssid) return;
      const ssid = net.ssid;
      const sec = net.security || (net.secure ? "PSK" : "OPEN");

      if (sec === "OPEN") {
        wifi.connect({ ssid: ssid, password: "", security: "OPEN" });
        $falcon.toast("正在直连开放网络 " + ssid + " ...");
        this.startConnectPoll(ssid);
        return;
      }

      const onDone = (uuid, jsonStr) => {
        if (uuid !== this.imeUuid) return;
        globalMod.off("textEditFinished", onDone);
        try {
          const res = JSON.parse(jsonStr || "{}");
          if (res.editConfirmed) {
            const pwd = res.text || "";
            if (!pwd) {
              $falcon.toast("密码不能为空");
              return;
            }
            wifi.connect({ ssid: ssid, password: pwd, security: sec });
            $falcon.toast("正在连接 " + ssid + " ...");
            this.startConnectPoll(ssid);
          }
        } catch (_) {}
      };
      globalMod.on("textEditFinished", onDone);
      this.imeUuid = globalMod.startTextEdit({
        text: "",
        inputType: "password",
        placeholder: sec === "EAP"
          ? ("输入 账号:密码 连接企业网 " + ssid)
          : ("输入 " + ssid + " 密码（至少 8 位）")
      });
    },
    formatNetRight(n) {
      const secTxt = n.security === "OPEN" ? "开放直连" : (n.security === "EAP" ? "企业网" : "加密");
      if (this.wifiConnected && n.ssid === this.connectedSsid) {
        return "当前已连接" + (this.wifiIp ? (" · " + this.wifiIp) : "");
      }
      if (this.connectingSsid && n.ssid === this.connectingSsid) {
        return "正在连接...";
      }
      return secTxt + " · " + n.rssi + " dBm · 点击连接";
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
      paddingRight: "16px"
    },
    backBtn: {
      height: "28px",
      paddingLeft: "12px",
      paddingRight: "12px",
      backgroundColor: "#101014",
      borderRadius: "8px",
      borderWidth: "1px",
      borderColor: "#28282f",
      justifyContent: "center"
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
    scroller: {
      width: "100vw",
      flex: "1",
      backgroundColor: "#000000",
      paddingLeft: "18px",
      paddingRight: "18px",
      paddingTop: "8px",
      paddingBottom: "14px"
    },
    dualRow: {
      width: "100%",
      flexDirection: "row",
      justifyContent: "space-between",
      marginBottom: "8px"
    },
    halfSection: {
      width: "49.2%",
      backgroundColor: "#0b0b0e",
      borderWidth: "1px",
      borderColor: "#222227",
      borderRadius: "12px",
      padding: "10px",
      flexDirection: "column"
    },
    section: {
      width: "100%",
      backgroundColor: "#0b0b0e",
      borderWidth: "1px",
      borderColor: "#222227",
      borderRadius: "12px",
      padding: "11px",
      marginBottom: "10px",
      flexDirection: "column"
    },
    gripSection: {
      width: "100%",
      backgroundColor: "#0b0b0e",
      borderWidth: "1px",
      borderColor: "#222227",
      borderRadius: "12px",
      paddingTop: "9px",
      paddingBottom: "9px",
      paddingLeft: "12px",
      paddingRight: "12px",
      marginBottom: "8px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    gripInfoCol: {
      flex: "1",
      marginRight: "10px",
      flexDirection: "column"
    },
    aiInfoCol: {
      flex: "1",
      marginRight: "10px",
      flexDirection: "column"
    },
    rowBetween: {
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    },
    btnGroup: {
      flexDirection: "row",
      alignItems: "center"
    },
    chipRow: {
      flexDirection: "row",
      alignItems: "center",
      marginTop: "6px"
    },
    chipSm: {
      height: "30px",
      paddingLeft: "12px",
      paddingRight: "12px",
      backgroundColor: "#141419",
      borderWidth: "1px",
      borderColor: "#2c2c34",
      borderRadius: "7px",
      marginRight: "7px",
      justifyContent: "center",
      alignItems: "center"
    },
    chipSmActive: {
      height: "30px",
      paddingLeft: "12px",
      paddingRight: "12px",
      backgroundColor: "#0a84ff",
      borderRadius: "7px",
      marginRight: "7px",
      justifyContent: "center",
      alignItems: "center"
    },
    chip: {
      height: "30px",
      paddingLeft: "14px",
      paddingRight: "14px",
      backgroundColor: "#141419",
      borderWidth: "1px",
      borderColor: "#2c2c34",
      borderRadius: "8px",
      marginLeft: "8px",
      justifyContent: "center",
      alignItems: "center"
    },
    chipActive: {
      height: "30px",
      paddingLeft: "14px",
      paddingRight: "14px",
      backgroundColor: "#0a84ff",
      borderRadius: "8px",
      marginLeft: "8px",
      justifyContent: "center",
      alignItems: "center"
    },
    chipTxt: {
      fontSize: "14px",
      color: "#f2f2f7"
    },
    ssidName: {
      fontSize: "15px",
      color: "#f5f5f7"
    },
    ssidConnected: {
      fontSize: "15px",
      fontWeight: "bold",
      color: "#30d158"
    },
    label: {
      fontSize: "16px",
      fontWeight: "bold",
      color: "#f5f5f7"
    },
    sub: {
      fontSize: "13px",
      color: "#8e8e93"
    },
    hintTxt: {
      fontSize: "13px",
      color: "#8e8e93",
      marginTop: "4px"
    },
    ssidRow: {
      height: "36px",
      borderTopWidth: "1px",
      borderColor: "#1c1c22",
      marginTop: "5px",
      flexDirection: "row",
      alignItems: "center",
      justifyContent: "space-between"
    }
  },
  render(h) {
    const bLevels = [
      { label: "省电 25", val: 25 },
      { label: "标准 65", val: 65 },
      { label: "明亮 130", val: 130 },
      { label: "最高 220", val: 220 }
    ];
    const vLevels = [
      { label: "静音", val: 0 },
      { label: "40%", val: 40 },
      { label: "70%", val: 70 },
      { label: "100%", val: 100 }
    ];

    return h("div", { staticClass: ["root"] }, [
      h("div", { staticClass: ["header"] }, [
        h("div", { staticClass: ["backBtn"], on: { click: () => this.goBack() } }, [
          h("text", { staticClass: ["backTxt"] }, ["← 返回桌面"])
        ]),
        h("text", { staticClass: ["titleTxt"] }, ["系统设置"]),
        h("text", { staticClass: ["sub"] }, ["OpenFalcon PureBlack"])
      ]),
      h("scroller", { staticClass: ["scroller"] }, [
        h("div", { staticClass: ["dualRow"] }, [
          h("div", { staticClass: ["halfSection"] }, [
            h("text", { staticClass: ["label"] }, ["屏幕亮度（纯黑省电）"]),
            h("div", { staticClass: ["chipRow"] }, bLevels.map((b) =>
              h("div", {
                key: "b" + b.val,
                staticClass: [Math.abs(this.brightness - b.val) < 15 ? "chipSmActive" : "chipSm"],
                on: { click: () => this.setBright(b.val) }
              }, [h("text", { staticClass: ["chipTxt"] }, [b.label])])
            ))
          ]),
          h("div", { staticClass: ["halfSection"] }, [
            h("text", { staticClass: ["label"] }, ["扬声器音量"]),
            h("div", { staticClass: ["chipRow"] }, vLevels.map((v) =>
              h("div", {
                key: "v" + v.val,
                staticClass: [Math.abs(this.vol - v.val) < 12 ? "chipSmActive" : "chipSm"],
                on: { click: () => this.setVol(v.val) }
              }, [h("text", { staticClass: ["chipTxt"] }, [v.label])])
            ))
          ])
        ]),
        h("div", { staticClass: ["gripSection"] }, [
          h("div", { staticClass: ["gripInfoCol"] }, [
            h("text", { staticClass: ["label"] }, ["握笔方式"]),
            h("text", { staticClass: ["hintTxt"] }, [
              this.gripHand === "right"
                ? "当前：右手握笔 · 屏幕旋转 180° · 右手 OCR 拼图方向"
                : "当前：左手握笔 · 屏幕默认方向 · 左手 OCR 拼图方向"
            ])
          ]),
          h("div", { staticClass: ["btnGroup"] }, [
            h("div", {
              staticClass: [this.gripHand === "right" ? "chipActive" : "chip"],
              on: { click: () => this.setGrip("right") }
            }, [h("text", { staticClass: ["chipTxt"] }, ["右手握笔"])]),
            h("div", {
              staticClass: [this.gripHand === "left" ? "chipActive" : "chip"],
              on: { click: () => this.setGrip("left") }
            }, [h("text", { staticClass: ["chipTxt"] }, ["左手握笔"])])
          ])
        ]),
        h("div", { staticClass: ["gripSection"] }, [
          h("div", { staticClass: ["gripInfoCol"] }, [
            h("text", { staticClass: ["label"] }, ["桌面环境 (OpenFalcon / Denial)"]),
            h("text", { staticClass: ["hintTxt"] }, [
              this.denialInstalled
                ? ("已部署 Denial " + (this.denialVersion || "") + " · 开机默认: " + (this.defaultDesktop === "denial" ? "Denial" : "OpenFalcon"))
                : "Denial 未部署 · 可在宿主机运行 ./scripts/deploy-denial.sh 安装至 userdisk"
            ])
          ]),
          h("div", { staticClass: ["btnGroup"] }, [
            h("div", {
              staticClass: [this.defaultDesktop === "openfalcon" ? "chipActive" : "chip"],
              on: { click: () => this.setDefaultDesktopEnv("openfalcon") }
            }, [h("text", { staticClass: ["chipTxt"] }, ["默认Falcon"])]),
            h("div", {
              staticClass: [this.defaultDesktop === "denial" ? "chipActive" : "chip"],
              on: { click: () => this.setDefaultDesktopEnv("denial") }
            }, [h("text", { staticClass: ["chipTxt"] }, ["默认Denial"])]),
            ...(this.denialInstalled ? [
              h("div", {
                staticClass: ["chipActive"],
                on: { click: () => this.switchToDenialNow() }
              }, [h("text", { staticClass: ["chipTxt"] }, ["进入Denial"])])
            ] : [])
          ])
        ]),
        h("div", { staticClass: ["gripSection"] }, [
          h("div", { staticClass: ["aiInfoCol"] }, [
            h("text", { staticClass: ["label"] }, ["OCR 与语音模型 (openpen-aid)"]),
            h("text", { staticClass: ["hintTxt"] }, [
              this.inputPreview
                ? ("最近输入: " + this.inputPreview)
                : ("OCR: " + this.ocrModel + " · 语音: " + this.asrModel + " · 双击回桌面/长按语音")
            ])
          ]),
          h("div", { staticClass: ["btnGroup"] }, [
            h("div", {
              staticClass: ["chip"],
              on: { click: () => this.cycleModel("ocr") }
            }, [h("text", { staticClass: ["chipTxt"] }, ["换OCR"])]),
            h("div", {
              staticClass: ["chip"],
              on: { click: () => this.cycleModel("asr") }
            }, [h("text", { staticClass: ["chipTxt"] }, ["换语音"])]),
            h("div", {
              staticClass: ["chipActive"],
              on: { click: () => this.openInputSandbox() }
            }, [h("text", { staticClass: ["chipTxt"] }, ["测试输入"])])
          ])
        ]),
        h("div", { staticClass: ["section"] }, [
          h("div", { staticClass: ["rowBetween"] }, [
            h("text", { staticClass: ["label"] }, [
              "无线网络 (" + this.wifiState + (this.wifiIp ? " · " + this.wifiIp : "") + ")"
            ]),
            h("div", { staticClass: ["btnGroup"] }, [
              ...(this.wifiConnected ? [
                h("div", { staticClass: ["chip"], on: { click: () => this.disconnectWifi() } }, [
                  h("text", { staticClass: ["chipTxt"] }, ["断开"])
                ])
              ] : []),
              h("div", {
                staticClass: [this.scanning ? "chipActive" : "chip"],
                on: { click: () => this.scanWifi(false) }
              }, [
                h("text", { staticClass: ["chipTxt"] }, [this.scanning ? "扫描中..." : "扫描热点"])
              ])
            ])
          ]),
          h("text", { staticClass: ["hintTxt"] }, [this.scanHint]),
          ...this.networks.slice(0, 24).map((n) =>
            h("div", {
              key: n.ssid,
              staticClass: ["ssidRow"],
              on: { click: () => this.connectNetwork(n) }
            }, [
              h("text", {
                staticClass: [(this.wifiConnected && n.ssid === this.connectedSsid) ? "ssidConnected" : "ssidName"]
              }, [n.ssid]),
              h("text", { staticClass: ["sub"] }, [this.formatNetRight(n)])
            ])
          )
        ]),
        h("div", { staticClass: ["section"] }, [
          h("text", { staticClass: ["label"] }, ["设备信息"]),
          h("text", { staticClass: ["sub"] }, [
            "SN: " + this.sn + "   MAC: " + this.mac +
            "   握笔: " + (this.gripHand === "right" ? "右手(180°)" : "左手(0°)") +
            "   图形渲染: " + this.renderer
          ])
        ])
      ])
    ]);
  }
};
