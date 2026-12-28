#!/bin/bash
# Run after building both harnesses, optionally passing the DLL to check.
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
dll=$(realpath "${1:-$here/../../../x64/Release/d3d11.dll}")
for backend in dx12 native d3d12; do (
    settings=()
    if [ "$backend" = dx12 ]; then
        cd "$here/../dx12"
        args=(frames=25 warmup=4 meshes=2 passes=1 generated=1 markers=1)
    else
        cd "$here/../vk"
        settings=(Rendering.vk_backend="$backend")
        args=(--pool --immediate --frames 25 --min-seconds 0 --generated 1 --markers)
    fi
    dir=$(mktemp -d "$PWD/store-XXXXXXXX")
    trap 'cd "$here" && rm -rf -- "$dir"' EXIT
    bash setup.sh "$dir" "$dll" System.config_initialization_delay=-1 System.settings_auto_save_interval=0 Logging.log_level=info "${settings[@]}"
    if [ "$backend" = dx12 ]; then
        cp -r bin/fake_nvapi "$dir/"
    fi
    cp "$here/store.ini" "$dir/Mods/test.ini"
    cd "$dir"
    timeout 60 ./harness.exe "${args[@]}" > store.out 2>&1 || { tail -12 store.out; exit 1; }
    python - "$backend" <<'PY'
import configparser
import sys
from pathlib import Path

log = Path("d3d11_log.txt").read_text(errors="replace")
device = "D3D" if sys.argv[1] == "dx12" else "Vulkan"
shim = "native Vulkan" if sys.argv[1] == "native" else "D3D11"
if f"created on the {shim} shim" not in log:
    sys.exit(f"{sys.argv[1]}: incorrect shim")
if f"Frame boundaries from Reflex latency markers of the {device} device" not in log:
    sys.exit(f"{sys.argv[1]}: no separate frame boundaries")
config = configparser.ConfigParser()
config.read("d3dx_user.ini", encoding="utf-8-sig")
expected = dict(result=121, count=1, through_param=37, next_param=37, branch_param=16, slot_0=0, slot_1=55)
values = {key: config.getfloat("Constants", rf"$\mods\test.ini\{key}") for key in expected}
if values != expected:
    sys.exit(f"{sys.argv[1]}: expected {expected}, got {values}")
print(f"{sys.argv[1]}: store OK")
PY
)
done
