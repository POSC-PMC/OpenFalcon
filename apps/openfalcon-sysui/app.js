// SPDX-License-Identifier: MIT
class OpenFalconSysUiApp extends $falcon.App {
  onLaunch() {}
  onShow() {}
  onHide() {}
}

OpenFalconSysUiApp.meta = {
  name: "控制与通知中心",
  version: "1.0.0",
  isSingleJsBundle: false,
  pages: {
    index: "index",
    tasks: "tasks",
    settings: "settings"
  }
};

$falcon.__AppClazz = OpenFalconSysUiApp;
$falcon.__loadModuleDefault = async function (pageName) {
  const mod = await import("./" + (pageName || "index") + ".js");
  return mod.default;
};

export default OpenFalconSysUiApp;
