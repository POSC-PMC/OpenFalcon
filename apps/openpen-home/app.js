// SPDX-License-Identifier: MIT
class HomeApp extends $falcon.App {
  onLaunch() {}
  onShow() {}
  onHide() {}
}

HomeApp.meta = {
  name: "OpenPen 桌面",
  version: "1.0.0",
  isSingleJsBundle: false,
  pages: {
    index: "index"
  }
};

$falcon.__AppClazz = HomeApp;
$falcon.__loadModuleDefault = async function(pageName) {
  const mod = await import("./" + pageName + ".js");
  return mod.default;
};

export default HomeApp;
