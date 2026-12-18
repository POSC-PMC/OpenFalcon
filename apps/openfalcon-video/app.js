// SPDX-License-Identifier: MIT
class OpenFalconVideoApp extends $falcon.App {
  onLaunch(options) {
    if (typeof globalThis !== "undefined") {
      globalThis.__pageQuery = (options && typeof options === "object") ? options : {};
    }
  }
  onShow() {}
  onHide() {}
}

OpenFalconVideoApp.meta = {
  name: "媒体播放器",
  version: "1.0.0",
  isSingleJsBundle: false,
  pages: {
    index: "index"
  }
};

$falcon.__AppClazz = OpenFalconVideoApp;
$falcon.__loadModuleDefault = async function(pageName) {
  const mod = await import("./" + pageName + ".js");
  return mod.default;
};

export default OpenFalconVideoApp;
