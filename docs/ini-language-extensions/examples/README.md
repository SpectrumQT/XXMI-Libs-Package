# Examples

## Requires the fork

These examples use syntax specific to [XXMI-Libs-Package-Forked](../README.md#fork-extensions). Each link opens the example in its reference page.

* [Capture the mouse wheel](../commands/README.md#vertical-wheel) — scroll a panel while the cursor is inside its bounds
* [Read a buffer asynchronously](../commands/README.md#store_async) — use the newest completed value on the D3D11 immediate context
* [Match an RGBA fingerprint](../filters/fingerprints.md#capture-and-use) — replace a normal map and restore the original bindings
* [Check sampler support](../resources/sampler-states.md#detecting-support) — select a fallback shader when full slot bindings are unavailable
* [Play a sound](../sound-effects.md) — trigger a WAV file from a key binding
* [Build a web menu](../../webview2-mod-ui-authoring.md#build-a-settings-panel) — connect a settings panel to an INI (v1 preview)

## Upstream XXMI and the fork

The scripts below use [shared D3D11 syntax](../README.md#upstream-xxmi-syntax). Replace example hashes, filenames and slot numbers with the values for the target draw.

* [Binary Flags](binary-flags.md) — pack up to 24 flags into one variable with bitwise operators
* [Pool-Based Tracker](pool-based-tracker.md) — keep resource results from the last N frames using a Ring pool
* [Per-Object State](per-object-state.md) — track per-object variables and resources with a FIFO pool and expiration
* [Slot Range Capture](slot-range-capture.md) — save, rebind and restore a whole range of pipeline slots through a pool
* [Slot Scan](slot-scan.md) — loop over slots with a dynamic slot index and resource metadata
* [Command List Callbacks](command-list-callbacks.md) — expose hook points between namespaces with proxy command lists
* [GPU Readback](gpu-readback.md) — read a value from a GPU resource with `store` without stalling every frame
* [Constant Buffer Region](constant-buffer-region.md) — bind or copy part of a constant buffer with `->Region` and `->Offset`
* [Custom Texture Filtering](custom-textures-filtering.md) — implement dHash matching in INI using slot iteration and pools
