# Authoring an XXMI web menu

> [!NOTE]
> **[Fork extension](ini-language-extensions/README.md)** — Web menus require a fork build with the v1 preview and the x64 WebView2 Runtime. Existing INI variables and command lists can also be used without a web menu.

**Version 1 · preview.** Start with the [Wardrobe sample](../testdata/webui/Wardrobe) and the [runtime requirements and game matrix](webview2-mod-ui-preview-v1.md). The [integration design](webview2-mod-ui-plan.md) describes the execution order and security boundaries.

## Build a settings panel

This example adds a panel to a mod that already uses `$outfit` and `$intensity`. The INI owns the settings and actions. The HTML chooses controls, labels and layout. The stylesheet can change independently. No JavaScript, shader, cursor arithmetic or per-frame draw command is required for the panel.

Keep the panel declaration in the INI that owns its variables and CommandLists. For an existing mod, reuse its declarations and merge the relevant lines into existing sections. Leave its resource bindings and shaders in place.

Web menus are enabled by default. Players can set `enable_web_ui = 0` under `[System]` in the importer's primary `d3dx.ini`. Mods cannot override this setting. Keep existing hotkeys usable when menus are off.

Copy the entire `Wardrobe` directory into `Mods`. Reload the configuration with F10 and press `/` with the game in the foreground. If the game hides the cursor, use its normal cursor control to interact with the open panel. Choose Travel and watch Revision increase. Press Close to return to the game. F10 closes open menus. Reopen the panel after changing its INI.

```text
Mods/
  Wardrobe/
    Wardrobe.ini
    ui/
      index.html
      theme.css
```

### Wardrobe.ini

```ini
[Constants]
global $menu_open = 0
global persist $outfit = 0
global persist $intensity = 0.75
global $revision = 0

[KeyWardrobeMenu]
key = no_modifiers /
type = activate
run = CommandListToggleMenu

[CommandListToggleMenu]
$menu_open = 1 - $menu_open

[WebUIWardrobe]
version = 1
entry = ui/index.html
visible = $menu_open
anchor = top-right
offset = 24, 24
persist_position = 1
size = 368, 420
bind.outfit = $outfit
choices.outfit = 0, 1, 2
bind.intensity = $intensity
range.intensity = 0, 1, 0.05
read.revision = $revision
on_commit.outfit = CommandListChanged
on_commit.intensity = CommandListChanged
action.reset = CommandListReset

[CommandListChanged]
$revision = $revision + 1

[CommandListReset]
$outfit = 0
$intensity = 0.75
run = CommandListChanged
```

The example uses the main keyboard slash key without modifiers. This is distinct from keypad Divide. Pick a free key or reuse a menu toggle already in the mod. The importer reserves no menu shortcut. A normal `[Key]` or an existing CommandList can set `$menu_open` to 1 or 0. Use a dedicated, non-persistent flag so closing from HTML and opening from a key always refer to the same state. A `type = cycle` key with a separate internal index can get out of sync with an external close.

### ui/index.html

```html
<!doctype html>
<html lang="en">
  <head>
    <meta charset="utf-8">
    <title>Wardrobe</title>
    <link rel="stylesheet" href="theme.css">
  </head>
  <body>
    <main>
      <header>
        <h1>Wardrobe</h1>
        <button type="button" data-xxmi-close aria-label="Close menu">Close</button>
      </header>
      <fieldset>
        <legend>Outfit</legend>
        <label><input type="radio" name="outfit" data-xxmi-bind="outfit" value="0"> Original</label>
        <label><input type="radio" name="outfit" data-xxmi-bind="outfit" value="1"> Travel</label>
        <label><input type="radio" name="outfit" data-xxmi-bind="outfit" value="2"> Formal</label>
      </fieldset>
      <label for="intensity">Intensity <output data-xxmi-text="intensity"></output></label>
      <input id="intensity" type="range" data-xxmi-bind="intensity">
      <footer>
        <span>Revision <output data-xxmi-text="revision"></output></span>
        <button type="button" data-xxmi-action="reset">Reset</button>
      </footer>
      <output role="status" data-xxmi-status></output>
    </main>
  </body>
</html>
```

### ui/theme.css

```css
:root {
  color-scheme: dark;
  --accent: #65e4ca;
  font: 15px/1.4 "Segoe UI", sans-serif;
}
* { box-sizing: border-box; }
body { margin: 0; background: transparent; }
main {
  display: grid;
  gap: 14px;
  padding: 20px;
  height: 100vh;
  overflow: auto;
  border: 1px solid #ffffff38;
  border-radius: 16px;
  background: rgb(16 25 41 / 94%);
  color: #f6f8ff;
}
header, footer { display: flex; align-items: center; justify-content: space-between; }
header { -webkit-app-region: drag; user-select: none; }
header button { -webkit-app-region: no-drag; }
h1 { font-size: 21px; margin: 0; }
fieldset { display: grid; gap: 6px; border: 1px solid #ffffff38; }
label:has(:checked), output { color: var(--accent); }
input { accent-color: var(--accent); }
input[type="range"] { width: 100%; margin: 0; }
button {
  border: 0;
  border-radius: 8px;
  padding: 9px 14px;
  background: #304465;
  color: inherit;
  transition: background-color 120ms;
}
button:hover { background: #445f8f; }
:disabled { opacity: 0.55; }
@media (prefers-reduced-motion: reduce) {
  button { transition: none; }
}
```

### Draggable areas

The sample lets players drag the header with the left mouse button. The Close button stays clickable. Use the WebView2 [drag region CSS rules](https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2compositioncontroller4#getnonclientregionatpoint) on any number of elements in a local stylesheet. For example, a second handle can share the same class as the title bar.

```html
<header class="handle">
  <h1>Wardrobe</h1>
  <button type="button" data-xxmi-close>Close</button>
</header>
<div class="handle" aria-hidden="true"></div>
```

```css
.handle { -webkit-app-region: drag; user-select: none; min-height: 20px; }
.handle :is(button, input, label, .fixed) { -webkit-app-region: no-drag; }
```

Each handle moves the whole panel. Exclude interactive elements and any other areas that need ordinary pointer input with `no-drag`. Keep scrollable content outside the handles. Omit `drag` to keep a panel fixed. These rules require no script, key binding or CommandList.

`anchor` and `offset` set the initial position. The panel stays inside the game client area. For each axis the player moves, XXMI remembers the fraction of available space between the two edges. This keeps the panel at the same relative position when the window size or DPI changes. An untouched axis continues to follow its configured anchor and offset.

### Remembering panel positions

Set `persist_position = 1` in each `[WebUI<Name>]` section that should remember the player's position across F10 reloads and game restarts. Wardrobe enables it. The importer saves the position when the player releases the handle or the panel closes during a move. No persistent INI variables or callbacks are required.

Omit the setting or use `persist_position = 0` to keep the position only until F10 or game exit. Closing and reopening the same panel still preserves the position during that session. Disabling persistence leaves earlier saved positions untouched. Enabling it again restores them.

Positions are keyed by the namespaced panel section in a separate file next to `[Include] user_config`. The default filename is `d3dx_user.ini.webui`. Changing the namespace or section name selects a different position. A missing or invalid record uses the authored position. To reset all saved panel positions for a profile, exit the game and rename the `.webui` file. The user INI and mod settings stay intact.

### Expected behavior

1. Open the menu. It displays the current values, including any saved settings. Opening never writes defaults or runs callbacks.
2. Choose Travel. XXMI writes `$outfit = 1` and runs `CommandListChanged` once. A mod that reads `$outfit` in an existing override sees the new value on its next execution.
3. Drag intensity. The thumb previews locally. Releasing at 0.5 sends a single write of 0.5. The callback sees the new value. The revision increases once. A canceled drag writes nothing.
4. Click Reset. XXMI runs the existing reset list once. Its nested `run` updates the revision once. Reflecting the resulting variable changes in HTML never invokes either `on_commit` again.
5. Change a bound variable using another key or CommandList. The next snapshot updates all matching controls. If an external change invalidates a pending edit, the panel shows the current value and a conflict message.
6. Close the menu. `$menu_open` returns to 0. The revision is session state. Only `$outfit` and `$intensity` participate in the existing persistent settings workflow.

The sample demonstrates state changes. It does not supply an outfit or replace any textures on its own.

## Reference

### Panel declaration

Each `[WebUI<Name>]` is a regular namespaced section. Use a unique suffix such as `Wardrobe`. One panel is active per game process. Opening another panel closes the current one. A mod with several pages can use a single document with `details`, radio groups, CSS selectors and grid layouts.

| Key | Contract |
|---|---|
| `version` | Required integer 1. An unknown version disables that panel. |
| `entry` | Required relative path to an HTML file under a dedicated UI subdirectory of the declaring INI. Assets resolve relative to the HTML or CSS file and must stay under the entry directory. |
| `visible` | Required local writable global initialized to 0. Reserved for this panel. Exactly 1 requests open. Close, loss of application focus and failed activation reset it to 0. |
| `anchor` | `top-left` (default), `top-right`, `bottom-left`, `bottom-right` or `center`. |
| `size` | Required positive integer width and height in 96-DPI units. The viewport shrinks to fit the game client. Use scrollable content. |
| `offset` | Two nonnegative integers in the same units. Default 0, 0. Insets from the selected edges. For `center`, only 0, 0 is valid. |
| `persist_position` | Optional. `0` (default) keeps a moved position until F10 or game exit. `1` saves and restores it across reloads and restarts. |
| `read.id` | Expose a local numeric global for display only. |
| `bind.id` | Expose a writable local numeric global with exactly one of the constraints below. |
| `range.id` | Minimum, maximum and positive step. The endpoints must lie on the same step grid. The bridge supplies HTML min, max and step. |
| `choices.id` | Two or more distinct integer values. A checkbox requires exactly 0, 1. Radio groups require one choice per value. |
| `on_commit.id` | Optional CommandList for a changed value from a successful UI edit. Applies only to `bind.id`. |
| `action.id` | Expose a named CommandList to a button. No arguments or dynamic command text. |

Use lowercase ASCII aliases such as `outfit` or `show_hat`, beginning with a letter and followed by letters, digits or underscores, up to 48 characters. Aliases belong to one panel. Use one alias per variable and reuse it in as many display elements as needed. Declare a variable once as either `read` or `bind`. A read-only alias prevents direct edits through the bridge. Explicitly exposed INI actions can still change local state.

| Element | Attribute | Effect |
|---|---|---|
| `input type="checkbox"` | `data-xxmi-bind="hat"` | Commit 0 or 1 on change. |
| `input type="radio"` | `data-xxmi-bind="outfit"` | Commit the checked item's numeric value. Use one group name per alias. |
| `input type="range"` | `data-xxmi-bind="intensity"` | Preview during drag and commit once on change. |
| `output` or `span` | `data-xxmi-text="id"` | Show a number as plain text. While dragging, matching outputs show the local preview. |
| `button type="button"` | `data-xxmi-action="id"` | Request one action per click. Disable while awaiting acknowledgment. |
| `button type="button"` | `data-xxmi-close` | Dismiss without a custom action. |
| `output role="status"` | `data-xxmi-status` | Display pending or rejected edits. Keep one visible status element. |

For a checkbox, add `global persist $hat = 1` to `[Constants]` and these two lines to the panel declaration.

```ini
bind.hat = $hat
choices.hat = 0, 1
```

```html
<label><input type="checkbox" data-xxmi-bind="hat"> Show hat</label>
```

### Document and asset limits

- Include one `data-xxmi-close` button and one visible `data-xxmi-status` element. Every `input` needs a valid binding. Unsupported inputs, missing aliases and incomplete radio groups prevent activation. Forms, text entry, editable content and autofocus are unsupported.
- Keep the entry page and assets in a dedicated directory with matching file and path case. Use UTF-8 `.html` and external UTF-8 `.css` files. Use relative URLs for WOFF2 fonts and single-frame PNG, JPEG or WebP images recognized by Windows Imaging Component. A launcher can relocate the mod library to another local drive with a directory junction. The importer resolves the declaring INI directory first. Use ordinary directories and files beneath it for the page and all assets. Junctions, symbolic links and hard-linked assets within the UI are rejected. Remote content, inline styles, event attributes and page scripts are blocked. The importer supplies the only script required to bind controls.
- The host reads all eligible assets under the entry directory on open, including unused files. It accepts up to 1,024 entries, 1 MiB for the page, 8 MiB per asset and 32 MiB combined. Keep each image within 8,192 pixels per side and 16,777,216 pixels total. Empty files or invalid images can prevent the panel from opening.
- Each panel accepts up to 128 variable aliases and 32 button actions. Each action has a budget of 256 expanded command and expression nodes. A choice list accepts 2 to 256 integers from −16,777,216 through 16,777,216. A range accepts up to 1,000,000 steps that remain distinct at INI float precision.

### Reusing existing logic

For example, a mod may already have a hotkey that cycles outfits and performs additional calculations. Keep that logic in one CommandList and expose the same action to a button. Append the following sections to the example INI.

```ini
[KeyNextOutfit]
key = F7
type = activate
run = CommandListNextOutfit

[CommandListNextOutfit]
if $outfit >= 2
    $outfit = 0
else
    $outfit = $outfit + 1
endif
run = CommandListChanged
```

Add `action.next = CommandListNextOutfit` inside `[WebUIWardrobe]`. Place this button inside `main`.

```html
<button type="button" data-xxmi-action="next">Next outfit</button>
```

Pressing F7 and clicking Next outfit each advance the selection once. The radio group follows `$outfit`. The explicit `run` updates the revision for both entry points. Choosing a radio directly uses `on_commit.outfit` instead.

### Integration rules

- Bind stable local globals. If the mod resets a value every frame, bind a separate preference and have the existing logic read it. A draw-local or temporary value cannot be bound.
- Use an action for operations that change several settings. Use a commit callback for dependent calculations. A key that needs the same callback must invoke it explicitly.
- V1 actions support local scalar assignments, arithmetic, comparisons, conditionals and static calls to other eligible local lists. Use ordinary pre commands. Explicit post work, dynamic list references, cross-mod targets, resource operations, custom shaders and draw commands are ineligible. Keep graphics work in its existing rendering scope.
- For a GPU-dependent action, set a request flag in the button's CommandList and consume it in the appropriate existing override. Define whether multiple presses before that override should collapse. Keep a counter if each request matters. A successful acknowledgment only confirms the INI state change.
- Style controls with local CSS, packaged fonts and raster images. Use short transitions. Changes to HTML, CSS and INI take effect after a configuration reload and reopening. V1 supplies pointer interaction when the game cursor is available. The panel's full rectangular viewport captures the left button, motion and vertical wheel, including visually transparent padding. Keep the viewport tight.

### Interaction and recovery

The importer observes external changes about every 33 ms while frames are running. Each accepted edit reads back the final values after the callback. A conflicting write cancels a pending drag. After five seconds without a result, the bridge requests a fresh snapshot. After another five seconds without a refresh it requests close. It never retries a button action automatically.

The game keeps keyboard and right-button input. A left drag belongs to the window region where the press began, even when it ends outside that region. Hiding or confining the cursor to a point leaves the panel visible and passes new gestures to the game. Restoring a movable system cursor enables interaction again without reopening the document. Focus loss or minimization can close a panel. Reopen explicitly after returning to the game. Prefer brief transitions with a reduced-motion rule. Continuous CSS animation can increase rendering cost even when INI values stay constant.

### Troubleshooting

| Symptom | Check |
|---|---|
| The panel never appears | Check the importer feature switch, runtime availability, active game window, input lock and the panel diagnostic. Use a supported windowed or borderless mode. |
| The panel is visible but does not respond during gameplay | Use the game's cursor control. A hidden or pinned system cursor disables new pointer gestures. The importer does not track a particular key. A game that draws its own cursor may still hide the system cursor. |
| A control is disabled | Check the alias, element type, allowed values, variable lock, active transition and temporary Desktop trial. A value outside the declared domain is displayed as invalid until corrected in the INI or by a valid reset action. |
| A button cannot be registered | Check the logged section and failing operation, including nested `run` targets. Move rendering work to the normal render path. |
| Two copies fail to register | Check for conflicting explicit namespaces. Duplicate or ambiguous owners must be diagnosed before either panel can open. |
| Styling or an image is missing | Use a relative file inside the entry directory. Remote URLs, inline styles, scripts and active embedded documents are disabled. |
