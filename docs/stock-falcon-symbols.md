# Youdao Stock `libfalcon.so` & P5 Hardware Analysis Reference

This document consolidates verified reverse-engineering and symbol analysis findings for Youdao Dictionary Pen P5 (`almond_platform`) stock `libfalcon.so` (greenui / JQuick / falcon runtime) and built-in MiniApps, so future OpenFalcon debugging and compatibility work can reuse these exact symbols, addresses, and behavioral contracts without repeating IDA Pro analysis.

## 1. P5 Device & Display Geometry

- **Platform / SKU**: `almond_platform` (Youdao Dictionary Pen P5, Rockchip RK3566, aarch64).
- **Display & Weston**:
  - Physical DSI panel mode (`/sys/class/drm/card0-DSI-1/modes`): `480x960`
  - Weston config (`/etc/xdg/weston/weston.ini`): `name=DSI-1`, `transform=270`
  - Stock `/etc/miniapp/resources/cfg.json`:
    - `screen.width = 960`, `screen.height = 266`, `xoffset = 0`, `yoffset = 107`, `direction = 270`, `tp_direction = 270`, `tp_xoffset = 113`, `tp_yoffset = 0`
    - Effective full Wayland surface: `960x480` with active strip centered at `yOffset = 107` (`107 + 266 + 107 = 480`).
- **Touchscreen Input Device**:
  - Kernel input node: `TPYD_sec_touchscreen` (`5-0020/input0`, `/dev/input/event5`, symlink `/dev/input/by-path/platform-fe5e0000.i2c-event`).
  - `EV_ABS` ranges: `ABS_MT_POSITION_X [0..480]`, `ABS_MT_POSITION_Y [0..960]`, `ABS_MT_SLOT [0..1]`, `INPUT_PROP_DIRECT`, with **`fuzz = 0` and `res = 0`** (neither kernel `defuzz` nor `libinput` default resolution-based hysteresis filters raw ADC jitter or capacitive lift-off jumps; OpenFalcon compensates in `include/openfalcon/touch_filter.h`).
  - Note: `/usr/lib/libydhal_devices.so` logs `there are 8 input devices / device TPYD_sec_touchscreen has evt type 3` when HAL device probing is triggered (e.g., via `YBrightnessModule::keepScreenOn()`).
- **Fonts & Locale**:
  - P5 `/usr/share/fonts/youdao/` ships `Noto Sans SC` (`NotoSansSC-Regular.otf`, `NotoSansSC-Bold.otf`), `OPPOSans`, `STXihei_CP.ttf`, plus Latin-only fonts (`Poppins`, `Nunito Sans`), and does **not** ship `WenQuanYi Micro Hei`.
  - Without `LC_ALL=zh_CN.utf8`, fontconfig falls back to `Poppins` (causing Chinese tofu boxes) when requesting `WenQuanYi Micro Hei`; OpenFalcon selects `Noto Sans SC` via `defaultUiFontFamily()` and ensures `LC_ALL`/`LANG` default to `zh_CN.utf8` on stock targets.

---

## 2. Stock `libfalcon.so` Touch & Rendering Pipeline

All addresses below are relative to the P5 stock `/usr/lib/libfalcon.so` (`7,606,624` bytes, IDA database `libfalcon.so.i64`).

### 2.1 Wayland Input & Choreographer (`greenui::WLNativeWindow`)
- `greenui::WLNativeWindow::init()` (`0x249fe0`) -> calls `JQuick::Looper::prepareMainLooper`, then `greenui::NativeWindow::init()` (`0x2d5080`).
- `wl_touch` listener callbacks:
  - `touch_handle_down` (`sub_24B520`, `0x24b520`): converts `wl_fixed_t` (`>> 8`), tracks active pointers in `greenui::_eventsOnGoing`, emits `MotionEvent` action `1` (`ACTION_DOWN`) for first pointer or `5` (`ACTION_POINTER_DOWN`) for additional pointers.
  - `touch_handle_motion` (`sub_24AFB0`, `0x24afb0`): updates ongoing pointer coordinates and inserts into `_eventsOnMoving` **without** immediately dispatching.
  - `touch_handle_frame` (`sub_24B240`, `0x24b240`): coalesces all `_eventsOnMoving` updates from a single hardware report into one `ACTION_MOVE` (`3`) `MotionEvent` passed to `WLNativeWindow::inputTouchEvent()`, then clears `_eventsOnMoving`.
  - `touch_handle_up` (`sub_24B370`, `0x24b370`): removes pointer from `_eventsOnGoing` and emits `ACTION_UP` (`2`) when last pointer lifts or `ACTION_POINTER_UP` (`6`) otherwise.
  - `touch_handle_cancel` (`sub_24AF00`, `0x24af00`): logs `touch_handle_cancel` and cancels active touch sequence (`ACTION_CANCEL` = `4`), never emitting `ACTION_UP` / click.
- `greenui::WLNativeWindow::inputTouchEvent(const greenui::MotionEvent&)` (`0x24b100`): offsets by window origin, queues into vector, and schedules `doInputTouchEvent()` (`0x24ac80`) via `greenui::Choreographer::postCallback` (`0x268630`).
- `greenui::Choreographer` (`0x268500`–`0x2687c0`): batches input callbacks (`0`), animations (`1`), and traversal/draw (`2`) per frame on `JQuick::Handler`.

### 2.2 Window & Global Gesture Routing
- `greenui::WindowManager::dispatchTouchEvent(greenui::MotionEvent)` (`0x2d2cc0`):
  - Passes event through `greenui::GlobalGestureHelper::dispatchTouchEvent` (`0x2d41e0`), which runs detectors:
    - `LeftSwipeBackGesture(30.0f, 20.0f)` (`0x2d4830` / `0x2d4b20`): starts at `x <= max(30, W/100)`, triggers `WindowManager::handleBackPress()` when rightward `dx >= 20` and `dx >= |dy|` within `2000ms`.
    - `TopSettingPanelGesture` (`0x344720` / `0x344e40`, subclass of `TopSwipeGesture(20.0f, 5.0f)` at `0x5392e0`): starts at `y <= 20` and `x in [max(40, W/20), W - max(40, W/20)]`, calls `SettingPanel::pullToShow` to show `top_panel` (`8080222501178405`).
    - `BottomSettingPanelGesture` (`0x345400` / `0x344e80`, subclass of `BottomSwipeGesture(20.0f, 5.0f)` at `0x538ab0`): starts at `y >= H - 20` and `x in [max(40, H/20), W - max(40, H/20)]`, calls `SettingPanel::pullToHide` when `top_panel` is active.
    - *(OpenFalcon implements non-blocking equivalents in `main.cpp` that never swallow `TouchPhase::Down`, keeping edge buttons 1-tap clickable while delivering `TouchPhase::Cancel` on confirmed edge swipes.)*
  - If a global gesture intercepts during `ACTION_UP`, action is converted to `ACTION_CANCEL` (`4`) before forwarding to the focused window.
- `greenui::NWindow::dispatchTouchEvent(greenui::MotionEvent&)` (`0x507320`):
  - Only dispatches `MOVE`/`UP`/`CANCEL` if an initial `DOWN` (`action == 1`) was accepted (`*(this + 29) = 1`). Clears gate on `UP` (`2`) or `CANCEL` (`4`).
- `falcon::SettingPanel` (`0x3442b0`–`0x345400`): manages `top_panel` pull-to-show, pull-to-hide, fling, and touch dispatch (`0x344b00`).

### 2.3 View / ViewGroup Hit-Testing & Click/Longpress Semantics
- `greenui::ViewGroup::dispatchTouchEvent(greenui::MotionEvent&)` (`0x522060`):
  - Traverses children in reverse paint order (topmost first).
  - Checks `View::isVisible(child)` and `ViewGroup::isTransformedTouchPointInView` (`0x521c60`).
  - Calls `ViewGroup::dispatchTransformedTouchEvent` (`0x521d60`); **if a non-interactive child returns `0` (not handled), traversal continues to siblings underneath!**
  - Once a child returns `1` on `DOWN`, it becomes the sticky touch target (`*(this + 55)`), receiving subsequent `MOVE`/`UP`/`CANCEL` unless parent `onInterceptTouchEvent` steals the stream and sends `ACTION_CANCEL` (`4`) to the child.
- `greenui::View::onTouchEvent(greenui::MotionEvent&)` (`0x51e2f0`):
  - Returns `0` immediately if neither `isClickable()` (`0x51cb80`) nor `isLongClickable()` (`0x51cd10`).
  - On `ACTION_DOWN` (`1`): sets pressed flag `0x800`, calls `setActivated(true)`, schedules long-click message at **`800ms`** delay (`JQuick::Handler::sendMessageDelayed(..., 800, -1)`).
  - On `ACTION_MOVE` (`3`): calls `View::pointInView(x, y, 8.0f)` (8px slop margin outside view bounds); if outside, clears `0x800` and cancels long-click timer.
  - On `ACTION_UP` (`2`): only calls `performClick` if `0x800` flag is still set and long-click did not already consume it; removes long-click message and clears `0x800`.
  - On `ACTION_CANCEL` (`4`): clears `0x800`, removes long-click message, never clicks.
- Event handlers (`0x468430`, `0x46c090`, `0x46c1e0`):
  - `JQuick::Component::onAddEvent` registers `click`, `longpress` (`LongClickHandler::onLongClick` fires `"longpress"` and returns `1`), `touchstart`/`touchmove`/`touchend`/`touchcancel`, `keydown`/`keyup`.

### 2.4 Scrolling, Velocity, Fling & Carousel (`ScrollView`, `SplineOverScroller`, `VelocityTracker`, `SliderView`)
- `greenui::VelocityTracker` (`0x51bd30`–`0x51bda0`):
  - 20-sample circular buffer storing `(x, y, eventTimeNs)`.
  - `computeCurrentVelocity(1000, 8000.0f)` fits polynomial over samples within the last `100,000,000 ns` (`100ms`), clamped to `±8000 px/s`.
- `greenui::ScrollView` (`0x50fef0`–`0x512070`):
  - `onInterceptTouchEvent` (`0x5112a0`):
    - Returns `0` if cannot scroll along its axis (`canScrollVertically` / `canScrollHorizontally`).
    - On `ACTION_DOWN` (`1`): checks `!Scroller::isFinished()`. **If a fling animation was active**, aborts animation and returns `true` (`mIsBeingDragged = 1`) so the tap stops the scroll cleanly without triggering child `click`!
    - On `ACTION_MOVE` (`3`): steals gesture only when displacement along scroll axis exceeds `touchSlop` AND dominates perpendicular axis (`v_main > v_cross`). Sends `requestDisallowInterceptTouchEvent(1)` to parents.
  - `onTouchEvent` (`0x511630`):
    - On `ACTION_UP` (`2`): calls `VelocityTracker::computeCurrentVelocity(1000, 8000.0f)`. If `|velocity| > 50.0f`, calls `ScrollView::fling(-v)`.
- `greenui::SplineOverScroller` (`0x5129e0`–`0x513400`):
  - Uses Android spline deceleration curve (`flt_755010` 100-entry LUT, `scroller_getSplineDeceleration` `log(|v| * 0.35 / 778.353)`, duration `exp(decel / 1.3582) * 1000`, distance `exp(decel * 1.73627) * 778.353`).
- `greenui::SliderView` (`0x513b90`–`0x515fd0`) & `WXSlider` (`0x481c60`–`0x4841b0`):
  - Directional axis locking in `onInterceptTouchEvent` (`0x5155b0`) and `onTouchEvent` (`0x5158f0`) based on orientation flag `*(this + 698)` (`vertical`).
  - `dragFling` (`0x5152f0`): uses `VelocityTracker` (`50.0f` threshold) and start-vs-end position (`lastX`/`lastY` vs `initialX`/`initialY`) to decide whether to advance/retreat page or snap back via `scrollToItem`.

### 2.5 Seekbar (`JQuick::WXExternalSlider` & `greenui::ExternalSlider`)
- Registered tag: `"seekbar"` in `JQuick::init_runtime` (`0x450b90`), implemented by `JQuick::WXExternalSlider` (`0x46fbe0`–`0x471550`).
- Child view hierarchy inside `ExternalSlider` (`0x50cfc0`):
  1. `ExternalSliderBar` (`0x50ce00`, `onTouchEvent` returns `0`).
  2. `ExternalSliderHandle` (`0x50cf60`, `onTouchEvent` at `0x50dc30`).
- Supported properties (`WXExternalSlider::setProperty`, `0x4705b0`):
  - `min`, `max`, `step`, `value`, `lvalue`, `disabled`
  - `backgroundColor` (inactive track color), `activeColor`, `disabledColor`
  - `trackSize`, `handleSize`, `handleColor`, `handleInnerColor`
  - `changingInterval` (ms throttle for `changing` events), `range` (bool), `borderRadius`
- `ExternalSliderHandle::onTouchEvent` (`0x50dc30`):
  - Returns `0` immediately if `disabled` (`*(v3 + 496)`).
  - `ACTION_DOWN` (`1`): records initial X, returns `1` (does **not** immediately jump/fire `changing`).
  - `ACTION_MOVE` (`3`): requires `|x - downX| > 8` before setting dragging flag; once dragging, maps X into `[0, width]` (accounting for `handleSize`), calls `calculateCurrentValue`, and calls `requestDisallowInterceptTouchEvent(1)` on parent so ancestor scrollers do not steal horizontal drags.
  - `ACTION_UP` (`2`): updates value and invokes `ExternalSlider::onChange()`.
- Event payloads (`SliderChangeHandler::change` `0x470c20` & `SliderChangingHandler::changing` `0x471550`):
  - Both `"change"` and `"changing"` populate top-level `value`, `lvalue`, and nested `detail: { value, lvalue }`.

---

## 3. Built-in P5 Apps Touch/Layout Notes

### 3.1 Pull-Down Control Bar (`top_panel`, `8080222501178405`)
- Structure around both Volume and Brightness sliders (`div.seekbar-container`):
  ```xml
  <div class="seekbar-container" :style="seekbarStyle">
    <img class="seekbar-bg" :style="seekbarBgStyle" />
    <seekbar class="seekbar-item"
             backgroundColor="rgba(255, 255, 255, 0.0)"
             activeColor="rgba(255, 255, 255, 0.0)"
             handleSize="0"
             trackSize="97px"
             :value="volumeValue"
             @changing="volumeChanging"
             @change="volumeChanging" />
    <div class="seekbar-mask" :style="volumeStyle" />
    <img class="seekbar-icon" :style="volumeIconStyle" :src="volumeIcon" />
  </div>
  ```
- **Critical implication**: `seekbar-mask` (dark `#171930` right-anchored overlay whose width shrinks as value increases) and `seekbar-icon` sit **above** `<seekbar>` in paint order. Neither has click/touch handlers. Hit-testing MUST pass through non-interactive overlays so touches land on `<seekbar>`.
- Also, `<seekbar>` uses `backgroundColor="rgba(255, 255, 255, 0.0)"`, `activeColor="rgba(255, 255, 255, 0.0)"`, and `handleSize="0"` so it is invisible and lets `seekbar-bg` + `seekbar-mask` provide the custom UI.

### 3.2 Stock Home (`8080222437664451`)
- Uses a vertical `<slider class="slider-outer">` switching between Page 0 (main cards) and Page 1 (app grid).
- Each page contains a `HorizontalScroller` (`<scroller scrollDirection="horizontal">`) with `scrollstart` / `scrollend` listeners and cards/icons with `@click` and `@longpress`.

### 3.3 Stock Text Edit (`JSGlobalProxy::startTextEdit`) & Input Method (`8080272540443923`)
- Stock `libjsapi_export.so` registers `startTextEdit(jsonOpts)` and `closeTextEdit(uuid)` on `Global`, plus a `textEditFinished(uuid, payloadJson)` signal (`payloadJson`: `{"text":..., "editConfirmed":..., "editCanceled":..., "cursorIndex":...}`).
- Stock `JSGlobalProxy::startTextEdit` launches built-in IME app `8080272540443923` (`INPUT_METHOD`). That MiniApp imports native C module `'im'` (`supportChinese`, `searchWord`, `append`, `delete`, `confirm`) and expects single-child page roots (`page-root`) without explicit `height` to stretch to the full viewport (`960x266`).
- On `OF_PLATFORM_YOUDAO_STOCK`, `JQObjectTemplate::Caller` (`libjsapi_proxy.so`) intercepts `startTextEdit` / `closeTextEdit` via `JQuick::registerTextEditHooks` (`DomBridge::attachContext`) to open OpenFalcon's responsive native IME overlay and publish `textEditFinished` directly on `Global` without switching away from the foreground app.
- Note: Changes to `src/jsapi_proxy/` require pushing both `libfalcon.so` and `libjsapi_proxy.so` to `/tmp/openfalcon_test/`.

### 3.4 Yoga Defaults (`YGStyle::YGStyle`) & Layout Parity
- Stock `libfalcon.so` `YGStyle::YGStyle` (`0x5362c0`) sets `useWebDefaults = false`, initializing `flexGrow = 0.0f` and `flexShrink = 0.0f`. Column containers must not implicitly shrink children unless `flexShrink` is explicitly non-zero.
- Unitless `lineHeight` values (`<= 4.0f`) are line-height multipliers rather than pixel heights scaled by `pxScale`.

### 3.5 Stock RichText (`WXRichText`, `RichtextConverter`, `richtext::Layout`)
- Stock symbols in `libfalcon.so`:
  - `JQuick::WXRichText` (`0x4b05e0`–`0x4b3890`) & `JQuick::RichTextView::performClick` (`0x4b23c0`)
  - `richtext::HtmlNode` (`0x1fdb20` / `0x4d8ef0`+) & `richtext::Layout` (`0x4b4b30`–`0x4b4e80`, `findNodeRef` at `0x207f60` / `0x4b4e80`)
  - `RichtextConverter` (`0x43c6a0`–`0x441360`, `parseStyle` `0x43c7e0`, `parseStyleNodeExp` `0x43cba0`)
- Supported tags include `b, div, font, h1..h4, i, image, img, latex, p, small, span, strong, sub, sup`; styles include `backgroundColor, color, fontFamily, fontSize, fontStyle, fontWeight, lineHeight, margin, marginLeft, marginRight, textDecoration, textDecorationColor, textDecorationThickness, verticalAlign`.
- `RichTextView::performClick` resolves hit nodes via `findNodeRef` and emits `"itemclick"` with `{ pseudoRef }`. `TranslResultHeader` calls `JSON.parse(e.pseudoRef)`, so object `:pseudo-ref` attributes must be JSON-stringified.
- Vue 2 `<richtext>` templates emit indentation whitespace (e.g. `"\n            "` inside `<span>`) that must be collapsed rather than treated as hard line breaks or underlined trailing whitespace.

### 3.6 Stock Dictionary UI (`8080252464522508` `ScanTransl`) & IPA Font Fallback
- `ScanTransl` uses `<image-frame src="img0.png,img1.png,...">` for animated speaker icons inside translation/example cards.
- IPA phonetic glyphs (such as `ː` `U+02D0`) are absent from `Noto Sans SC` and require Cairo glyph fallback probing (`Noto Sans` at `/usr/share/fonts/youdao/NotoSans-Regular.ttf`, `DejaVu Sans`, `Noto Sans Math`, `Noto Sans Symbols`, `Noto Sans Symbols 2`).

### 3.7 Background Services (`$service_proxy`, `falcon::Service`, `bootupServices`)
- `$service_proxy` (`sub_2F1FE0`, init `sub_2F3500`, registered via `falcon::register_service_jsapi` `0x2f50e0`) exposes constructible `ServiceProxy` backed by `falcon::JSDLink`: `connect` (`linkToPoint` `0x2faa10`), `isConnected` (`isDLinkLinked` `0x2f2ad0`), `sendCommand` (`0x2f9850`), `disconnect` (`unlinkDLink` `0x2f2bf0`), and `JQPublishObject` `on`/`off` returning numeric tokens.
- `falcon::Service` (`0x20a300`, `0x2f12b0`–`0x2fa510`: `sendDLinkMessage` `0x2f4750`, `onCmdCallback` `0x2f5760`) and `falcon::bootupServices` (`0x2e67b0`, reading manifest `props.Bootup` and invoking `FalconStack::startAppService`) manage app-scoped background services.
- Compiled `.js.bin` modules in `<pkg>/services/*.js.bin` record bare filenames (e.g. `lookup.js`) rather than `services/lookup.js`, so `moduleNormalize` must strip leading `..` when `parts` is empty (`../lookupWordManager-*.js`).
- Background service `DomBridge::attachContext` calls must pass `foreground = false` so background services do not overwrite the foreground window's `mWorkspaceDir`.

---

## 4. Stock Hardware JSAPI Symbols (`libjsapi_export.so`)

- `YDALBASEAPI::YSingleton<YDALAPI::YBrightnessModule>::instance()`:
  `_ZN11YDALBASEAPI10YSingletonIN7YDALAPI17YBrightnessModuleEE8instanceEv`
- `YDALAPI::YBrightnessModule::keepScreenOn()`:
  `_ZN7YDALAPI17YBrightnessModule12keepScreenOnEv`
  - **CRITICAL WARNING**: `keepScreenOn()` calls `YBrightnessAdapterPrivate::keepScreenOn` (`libyddal_adapter.so` `0x4b184`) -> `sub_A274` (`libydhal_devices.so` `0xa274`) -> `yd_hal_tap` (`0xa070`), which opens `/dev/input/event5` (`TPYD_sec_touchscreen`) and injects synthetic `(1024,1024)`/`(1025,1025)` + `ABS_MT_TRACKING_ID=-1` MT-B packets (~54–113ms synchronous latency) to poke `input-event-daemon` during touchless JS video/audio playback. **NEVER** call `keepScreenOn()` on physical `TouchPhase::Down` (`input-event-daemon` already monitors `/dev/input/event5`), and filter out off-panel `yd_hal_tap` sentinels in `WlCairoWindow`.
- `YDALBASEAPI::YSingleton<YDALAPI::YButtonEventModule>::instance()`:
  `_ZN11YDALBASEAPI10YSingletonIN7YDALAPI18YButtonEventModuleEE8instanceEv`

---

## 5. Repeatable Build, IDA & P5 Testing Workflows

### 5.1 IDA Pro 9.3 Headless Decompilation (Read-Only `.i64`)
Always call `idaapi.set_database_flag(idaapi.DBFL_KILL)` in headless scripts so `.i64` files are not modified:
```bash
/home/xiaoheng/ida-pro-9.3/idat -A -S"/path/to/script.py /tmp/out.txt" /path/to/libfalcon.so.i64
```

### 5.2 Build & Deploy `libfalcon.so` to P5 `/tmp/openfalcon_test`
```bash
# Build P5 stock target + host target
make -C openfalcon p5-stock
make -C openfalcon

# Push to connected P5 via ADB and restart miniapp
adb push openfalcon/build/p5-stock/libfalcon.so /tmp/openfalcon_test/libfalcon.so
adb push openfalcon/build/p5-stock/libjsapi_proxy.so /tmp/openfalcon_test/libjsapi_proxy.so
adb shell "killall miniapp 2>/dev/null || true; sleep 1; sh -c '. /etc/profile; cd /oem/YoudaoDictPen/output && export LC_ALL=zh_CN.utf8 && export OPENFALCON_VUE_RUNTIME=/tmp/openfalcon_test/vue.runtime.common.prod.js && export LD_LIBRARY_PATH=/tmp/openfalcon_test:/oem/YoudaoDictPen/output/libs:\$LD_LIBRARY_PATH && setsid /usr/bin/miniapp </dev/null >/tmp/openfalcon_test.log 2>&1 &'"
```
