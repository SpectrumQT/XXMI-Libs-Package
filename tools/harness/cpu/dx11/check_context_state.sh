#!/bin/bash
# Run after build.bat. Optional argument: the d3d11.dll to test.
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
common="$here/../../common"
run=$(mktemp -d "$here/bin/context-state-XXXXXX")
trap 'rm -rf -- "$run"' EXIT
"$common/install_dll.sh" "$run" "$@"
python "$common/make_ini.py" "$run/d3dx.ini" Loader.target=context_state.exe Logging.log_level=info \
	System.allow_platform_update=1 System.config_initialization_delay=-1 Rendering.auto_lod=1
python "$common/make_lod.py" "$run" dx11 remap
cp "$here/bin/context_state.exe" "$run/"
"$run/context_state.exe" "$(cygpath -aw "$run")"
python "$common/make_lod.py" "$run" dx11 remap shifted
"$run/context_state.exe" "$(cygpath -aw "$run")" shifted
python "$common/make_lod.py" "$run" dx11 remap padded
"$run/context_state.exe" "$(cygpath -aw "$run")" padded
python "$common/make_lod.py" "$run" dx11 automatic
"$run/context_state.exe" "$(cygpath -aw "$run")" automatic
python "$common/make_lod.py" "$run" dx11 sparse
"$run/context_state.exe" "$(cygpath -aw "$run")" automatic
python "$common/make_lod.py" "$run" dx11 skin
"$run/context_state.exe" "$(cygpath -aw "$run")" skin
python "$common/make_lod.py" "$run" dx11 skin guarded
"$run/context_state.exe" "$(cygpath -aw "$run")" skin
python "$common/make_lod.py" "$run" dx11 skin separate-uv
"$run/context_state.exe" "$(cygpath -aw "$run")" separate-uv
python "$common/make_lod.py" "$run" dx11 packed
"$run/context_state.exe" "$(cygpath -aw "$run")" split
