# Web menus v1 preview

> [!NOTE]
> **[Fork extension](ini-language-extensions/README.md)** — The [menu declaration and JavaScript bridge](webview2-mod-ui-authoring.md#reference) require a fork build with the v1 preview.

This preview adds optional local HTML and CSS menus to the x64 XXMI importer. The version number identifies the mod declaration and bridge contract. It does not identify a launcher or package release. Web menus are enabled by default. Existing mods keep their current input and rendering paths. There is no automatic conversion of shader menus.

## Try the sample

1. Use a build of this fork containing the preview and a current x64 [Microsoft Edge WebView2 Evergreen Runtime](https://developer.microsoft.com/en-us/microsoft-edge/webview2/). The importer links the loader statically. It does not install a browser. Nahida Desktop is optional.
2. With the game stopped, select the preview DLL in the launcher. Keep the existing importer configuration and dependencies. Copy the [Wardrobe folder](../testdata/webui/Wardrobe) into the importer's `Mods` directory. If using the sample ZIP, extract it directly into `Mods`. Verify `Mods/Wardrobe/Wardrobe.ini` exists.
3. If the primary `d3dx.ini` explicitly disables menus, set `enable_web_ui = 1` under `[System]`. Omitted settings use the defaults below. Included mod files cannot override them.

```ini
[System]
enable_web_ui = 1
web_ui_idle_seconds = 30
```

4. Start the game in windowed or borderless mode. Press `/` on the main keyboard without modifiers. The panel stays visible while the game hides or pins the cursor. Use the game's own control to show a movable system cursor when you want to interact. The Wardrobe sample uses this key. Change it in `[KeyWardrobeMenu]` if another mod uses it.
5. Drag the **Wardrobe** header with the left mouse button. The panel stays inside the window. Press F10 and reopen with `/` to check the saved position. Wardrobe sets `persist_position = 1` to retain it across game restarts. Authors can [choose the draggable areas](webview2-mod-ui-authoring.md#draggable-areas) in CSS and [configure position storage](webview2-mod-ui-authoring.md#remembering-panel-positions) per panel.
6. Select **Travel**, release **Intensity** on a new value and press **Reset**. Revision advances once per change or Reset. Close with **Close** or `/`. Reopen to check the current values. To test persistence, change a value, reload with F10 and open again. The sample changes local settings only.

The [authoring guide](webview2-mod-ui-authoring.md) explains how to connect these controls to real mod variables and CommandLists. V1 supports checkboxes, radio groups, sliders, numeric output and buttons. A single panel receives left-button, movement and vertical wheel events. The entire viewport participates in hit testing, including transparent pixels. Reserve keyboard shortcuts in the INI. Text entry, gamepad navigation, persistent HUDs and simultaneous panels are outside v1.

## Resource use and recovery

The first open starts a browser. The default idle period keeps a suspended browser for up to 30 seconds after closing. The setting accepts 0 through 300 seconds. Set it to 0 to release immediately and accept a cold start on the next open. Each new panel gets a fresh document. WebView2 can keep profile data under `%LOCALAPPDATA%\XXMI\WebUI\<executable-path-hash>-<slot>`. To clear this cache, exit all game instances and wait for their WebView2 processes to exit before removing the matching profile directory. Persistent settings use the normal XXMI user INI.

An unavailable runtime, occupied DirectComposition layer or incompatible document prevents activation. Check the WebUI diagnostic for the section and error code. Regain focus before retrying. Cursor visibility affects interaction only. If a menu interferes with input or frame pacing, set `enable_web_ui = 0` in the primary configuration and reload with F10 or restart. Remove the sample folder if its slash key conflicts. Disabling the web host leaves standard INI hotkeys in place.

Use mods from trusted sources. The host restricts web assets, navigation and operations exposed to the document. Ordinary mod INI commands retain their existing capabilities.

## Game and window-mode matrix

The [integrated Release tests](webview2-mod-ui-validation.md) used a windowed Windows host at 96 DPI. They passed all 12 pointer and visual checks per API with simulated foreground and cursor state. A real game can handle raw input, cursor locking and presentation differently. The earlier live ZZMI test used the embedded prototype page. It does not qualify this importer.

| Game and importer | API to check | Windowed | Borderless |
|---|---|---|---|
| Genshin Impact · GIMI | DX11 | Unverified | Unverified |
| Honkai: Star Rail · SRMI | DX11 | Unverified | Unverified |
| Zenless Zone Zero · ZZMI | DX12 | Unverified | [Startup, edits, close and reload observed](webview2-mod-ui-validation.md#live-startup-investigation). Partial. |
| Wuthering Waves · WWMI | DX12 | Unverified | Unverified |
| Arknights: Endfield · EFMI | Vulkan | Unverified | Unverified |

All unverified combinations are experimental, including other API choices, mixed DPI and render scaling. Exclusive fullscreen and raw-only mouse input are unsupported. The visual is composed on the window and may be absent from game screenshots or back-buffer captures.

For each tested cell record the DLL hash, game version, runtime, active API, resolution, scaling and window mode. Confirm the panel in the actual window, verify that the game ignores panel gestures and receives outside clicks, then test a drag across the boundary in both directions. Check focus loss, resize, F10, saved values, browser exit after the idle timer and a clean game restart. Report any camera movement during panel interaction. Keep the cell unverified until the integrated importer passes these checks.

The [performance report](webview2-mod-ui-validation.md#results) includes a DX12 static throughput loss above the 1% review threshold. Avoid continuous animation on panels that stay visible.
