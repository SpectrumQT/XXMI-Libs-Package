#!/bin/bash
# run.sh [new|old|stock|<d3d11.dll>] [frames] [warp]: a fresh run folder with that DLL
# and case/, then the harness, which checks the last frame (exit 2 on a
# failed check). new is x64/Release/d3d11.dll (the default); old and stock
# are a package DLL from before sampler slots and the upstream one, under
# XXMI_PACKAGES (the packages folder of the launcher), to compare with.
here="$(cd "$(dirname "$0")" && pwd)"
cd "$here" || exit 1
[ -x bin/harness.exe ] || { echo "no bin/harness.exe: run build.bat first"; exit 1; }
which=${1:-new}
case "$which" in
	new) dll=../../../x64/Release/d3d11.dll ;;
	old|stock)
		[ -n "$XXMI_PACKAGES" ] || { echo "set XXMI_PACKAGES to the launcher's packages folder"; exit 1; }
		dll=$XXMI_PACKAGES/xxmi-libs-myparsleycat/1.2.2-nhd.12/d3d11.dll
		[ $which = stock ] && dll=$XXMI_PACKAGES/xxmi-libs/1.2.2/d3d11.dll ;;
	*) dll=$which; which=other ;;
esac
[ -f "$dll" ] || { echo "no DLL at $dll"; exit 1; }
dir=run/$which
rm -rf "$dir"
mkdir -p "$dir"
cp case/* "$dir"/ || exit 1
cp "$dll" "$dir"/d3d11.dll || exit 1
./bin/harness.exe "$(cygpath -aw "$dir")" "${2:-7}" "${3:-}"
status=$?
# Every line of [CommandListBad] and every bad key of [ResourceBadKeys] has a
# warning of its own (the configuration is loaded twice, so each comes twice)
warned() {
	grep -B1 "^ - \[$1\]" "$dir/d3d11_log.txt" 2>/dev/null | grep -v "^ - \|^--" | sort -u | wc -l
}
if [ $which != stock ] && [ $which != old ]; then
	for want in commandlistbad:9 ResourceBadKeys:5; do
		section=${want%:*}
		got=$(warned $section)
		if [ "$got" = "${want#*:}" ]; then
			echo "PASS $got warnings for [$section]"
		else
			echo "FAIL $got warnings for [$section], expected ${want#*:}"
			status=2
		fi
	done
	python -I - "$dir" "$3" <<'EOF' || status=2
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

source = Path(sys.argv[1])
with tempfile.TemporaryDirectory(dir=source) as tmp:
    root = Path(tmp).resolve()
    for path in Path("case").iterdir():
        if path.is_file():
            shutil.copyfile(path, root / path.name)
    shutil.copyfile(source / "d3d11.dll", root / "d3d11.dll")
    config = root / "d3dx.ini"
    ini = config.read_text().replace("hunting = 0", "hunting = 1\nanalyse_frame = NO_VK_F24")
    ini = ini.replace("[System]", "[System]\ncheck_foreground_window = 0")
    config.write_text(ini.replace("[Rendering]", "[Rendering]\nanalyse_fingerprints = 1"))
    subprocess.run(["bin/harness.exe", root, "5", sys.argv[2]], check=True, stdout=subprocess.DEVNULL, timeout=60)
    fields = "dhash=00ff00ff00ffffff fingerprint=v1:" + "808080ff"*16 + " fp_mip=00 fp_format=28"
    assert any(fields in log.read_text(errors="replace") for log in root.glob("FrameAnalysis/FrameAnalysis-*/log.txt")), fields
    print("PASS frame analysis of the UNORM view")
EOF
	for tracking in 0 1; do
		hashdir="$dir/hash-$tracking"
		mkdir -p "$hashdir" || exit 1
		cp "$dll" "$hashdir/d3d11.dll" || exit 1
		cp hash.ini "$hashdir/d3dx.ini" || exit 1
		echo "track_region_hashes = $tracking" >> "$hashdir/d3dx.ini" || exit 1
		mode=hash
		[ "${3:-}" = warp ] && mode=hash-warp
		echo "$mode, track_region_hashes=$tracking"
		./bin/harness.exe "$(cygpath -aw "$hashdir")" 1 "$mode" || status=$?
	done
fi
exit $status
