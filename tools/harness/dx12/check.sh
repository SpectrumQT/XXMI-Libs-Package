#!/bin/bash
# check.sh [test] [outputs] [game-targets] [decay] [buffer-views] [refetch] [draw-batch] [fold] [move] [lowmip] [srv-type] [filter] [present] [shape-keys] [wic-cache] [rename] [rename-uav] [ref]
# Checks the D3D12 shim in the run folder setup.sh makes (default: test decay buffer-views refetch draw-batch fold
# move lowmip srv-type filter present shape-keys wic-cache rename rename-uav).
# Exits with 1 when one fails.
#   test   matching by hash (case/test.ini): which watched meshes are hidden
#   startup  render after missing the first device and during DXGI config loading
#   reshade  verify both layers with ReShade as a DLL, ASI in both orders,
#          and DXGI proxy. RESHADE_DLL names the ReShade binary.
#   outputs  isolated draw failures and depth-sorted MRT captures (requires Graphics Tools)
#   decay  test with the meshes' buffers left to D3D12's state decay (harness.cpp
#          decay): the same meshes hidden, and every index reach worked out
#   buffer-views  repeated IB lengths, VB subranges and conditional VB checks after warmup
#   refetch  a vb0 override rebinds vb1, and the next check must see it
#   draw-batch  valid splits reproduce the mesh and an invalid second range restores the whole mesh
#   fold   conditions on targets in a list of a game's draw: which meshes each
#          form leaves hidden
#   move   hashes carried along GPU copies, frame by frame (harness.cpp, move),
#          also with every upload hash deferred (dx12_defer_upload_hash = 2)
#   lowmip a copy of a texture without its top mip level, with
#          track_texture_updates = 1 and match_lower_mip_textures off and on,
#          also with every upload hash deferred
#   filter texture dHash matching, frame analysis and restoration on game draws
#   shape-keys  reuse independent buffer transforms and preserve dynamic parameter reads
#   wic-cache   texture replacement, pixel recovery and shared disk budget
#   present  with 1 and 5 presents frame generation would add (harness.cpp
#          generated=N), [Present] is left out of them, or with bb run again
#          leaving the variables and ini params as the frame did, also a
#          variable written in a custom shader section of [Present]; with two
#          draws a frame (draw-from) every present is still a frame
#   present-gbv  the mod of present without and with bb, run with GPU-based
#          validation (harness.cpp gpu-debug): no debug layer errors, so no
#          resource of ours is used in a state other than the one D3D12 has it
#          in; needs the debug layer (Graphics Tools)
#   present-fg, present-fg-bb, present-fg-var  the pictures of present
#          without bb, with bb, and of the custom shader section's variable,
#          with 1 and 5 generated presents made from a thread of their own,
#          with the scene on a second direct queue, with Reflex PRESENT_START
#          markers, or interleaved with the next frame's draws together with
#          markers (harness.cpp generated_thread, queue2, markers, interleave),
#          are those of no generated presents. Interleaved presents without
#          markers are left out: half a frame's draws before each present
#          cannot be told from a game at twice the frame rate.
#   blend-stream  a custom shader's blend state on game pipelines made from
#          pipeline state streams (harness.cpp stream) gives the picture it
#          gives on pipelines made from descriptions
#   game-targets  copy a bound target, dispatch a tint and composite it
#          before the game draws with its original pipeline
#   bb-scope  a copy of bb in the command list of a game's draw (case/bb-scope.ini)
#          records no barrier the D3D12 debug layer reports; needs the debug
#          layer (Graphics Tools)
#   side   a mod's per-draw copy on lists of a second direct queue whose
#          earlier wait is for a fence only the CPU signals (harness.cpp side)
#          gives the picture it gives on the swap chain's queue
#   rename  the mod's vertex buffer copied whole from a constant buffer at
#          every draw, which a game list still uses from the draw before: the
#          picture has to be that of the mod without the copies, with renames
#   rename-uav  a compute shader writes a texture a game list still reads:
#          the new backing resource must give the same picture as a write
#          without the game list holding the previous resource
#   ref    the pictures of test and of the mod in case/Mods against those of
#          the ref folder (setup.sh ref <older d3d11.dll>)
#   root-uav  game UAV ranges in root signatures 1.1/1.2, including table gaps
#   srv-type  a declared pixel SRV passes the override condition in DXIL and DXBC with or without RDEF
#   dxil-iniparams  a DXIL patch reads a 1D IniParams texture on a game draw
#   dxil-cache  reuse, invalidate and repair cached DXIL patches across runs
#   dxil-iniparams-no-srv  the same patch on a shader without any SRV declarations
#   dxil-typed-srvs  a DXIL patch reads typed float and uint buffers and a 2D texture array
#   dxil-legacy-atlas  a legacy material patch works on native DXIL, also with different added registers
#   dxil-material  DXIL and DXBC sampler matches, unique and ambiguous material slots
#   dxil-legacy-cutout  a legacy mask discards only with the matching IniParams value and a bound texture
#   dxil-uav-blocked  an ordinary build must refuse a writable DXIL UAV patch
#   dxil-uav-replace-blocked  also refuse a UAV injected only by replacement text
#   dxil-direct-heap-blocked  refuse quoted direct descriptor-heap handles
#   dxil-sampler  add a sampler to a game DXIL shader
#   dxil-texture-sampler  add a 2D SRV and sampler to a game DXIL shader
#   dxil-texture-table  the same with t60 inside the game's table (table=128)
#   dxil-texture-unbound  that patch with nothing bound at t60 leaves the picture as it was
#   dxil-sampler-states  change its sampler state between runs
#   dxil-sampler-switch  change the sampler state between draws in a run
#   dxil-sampler-existing  an unsupported replacement of a game static sampler stays unchanged
#   custom-sampler-restore  a custom shader restores an extra sampler after drawing
#   dxil-failures  reports a failed patch for each affected shader
#   dxil-failed-group  rejects commands belonging to a failed shader patch
#   dxil-matched-group  applies commands after a successful shader patch
#   dxil-existing-uav-blocked  reject writable shader patches using a game UAV
#   dxil-existing-space-uav-blocked  also reject a game UAV outside register space 0
#   dxil-captured-shader  assemble and validate a patch of a captured pixel shader
#   dxbc-converted-pipeline  run a converted DXBC shader with a DXIL vertex shader
#   dxbc-patch-conversion  reassemble a modified DXBC shader and execute its DXIL
#   dxil-legacy  report unsupported legacy assembly patterns once per group
#   direct-heap  the mod draws of case/Mods in a heap without room for a
#          reserve of ours copy tables to the side heap, but not where the root
#          signature lets shaders index the heap directly (harness.cpp
#          direct-heap); with room the flag leaves the picture as it was
#   bundle  test with the state of each draw set by a bundle (harness.cpp
#          bundle), also with the pipeline state given to the bundle's Reset
#          (bundle-initial): the list that executes it goes by what it set
#   bundle-draws  the draws in the bundles too: the draw path leaves them
#          alone, so test.ini changes nothing
#   video  the mod's mesh drawn with a type = Video texture (../video/case/frames.mp4,
#          frame_number clock without loop) shows the colour of the video's last
#          frame by frame 60, as a DDS of that colour does
here="$(cd "$(dirname "$0")" && pwd)"
cd "$here" || exit 1
[ -x run/harness.exe ] || { echo "no run folder: run setup.sh first"; exit 1; }
ok=1

# The state of the watched meshes the harness prints with test, in its order
expect_test="A=hidden B=hidden C=drawn control=drawn texture=hidden"
# track_texture_updates = 0 (the package's d3dx.ini): a texture written after
# it was first filled keeps the hash it had, so it no longer matches
expect_test="$expect_test texture_written=drawn texture_control=drawn"

# frame:state of mesh A with move, for the cases of the comment at move_test in
# harness.cpp, looked at some frames after each: a hash is carried when the
# copying list executes, so draws of the frame of a copy may still go by the
# old one. 1950 and 1980 last that one frame and are told apart with passes=1.
expect_move="550:hidden 650:hidden 750:hidden 850:drawn 950:drawn 1050:hidden 1150:drawn
1250:drawn 1350:drawn 1500:drawn 1630:hidden 1660:drawn 1730:drawn 1830:hidden 1920:drawn"
expect_move_one_pass="1950:hidden 1980:hidden"

# match_lower_mip_textures value:state of the full texture and of its copy
expect_lowmip="0:full=hidden,copy=drawn 1:full=hidden,copy=hidden"

watched() {
	# harness output -> name=state of each watched mesh
	sed -n 's/^  mesh *[0-9]* \(A\|B\|C\|control\|texture matches\|texture written to match\|texture control\) .* \(hidden\|drawn\)$/\1=\2/p' |
		sed 's/^texture matches=/texture=/; s/^texture written to match=/texture_written=/; s/^texture control=/texture_control=/' | tr '\n' ' ' | sed 's/ $//'
}

run_test() {
	local label=${1:-test}
	cp case/test.ini run/Mods/test.ini
	out=$(cd run && timeout 60 ./harness.exe frames=900 test "$@" dump=test.bmp 2>&1); status=$?
	rm -f run/Mods/test.ini
	got=$(echo "$out" | watched)
	if [ $status = 0 ] && [ "$got" = "$expect_test" ]; then
		echo "$label: OK ($got)"
	else
		echo "$label: FAILED (exit $status)"; echo "  expected: $expect_test"; echo "  got:      $got"
		echo "$out" | grep -v "^  mesh" | head -5 | sed 's/^/  /'
		ok=0
	fi
}

run_reshade() {
	local name=$1 order=${2:-} label="$*" out status got runtime=0
	local args=()
	[ -z "$order" ] || args+=("$order=$name")
	cp "$RESHADE_DLL" "run/$name" || { ok=0; return; }
	cp case/test.ini run/Mods/test.ini
	out=$(cd run && {
		[ "$name" != ReShade64.dll ] || export RESHADE_DISABLE_LOADING_CHECK=1
		timeout 60 ./harness.exe frames=900 test "${args[@]}" "${@:3}" dump=reshade.bmp
	} 2>&1); status=$?
	grep -qi 'recreated runtime environment' run/ReShade.log && runtime=1
	if ! rm -f run/Mods/test.ini "run/$name" run/ReShade.ini run/ReShade.log run/reshade.bmp; then
		echo "reshade $name: FAILED to clean up run files"
		ok=0
		return 1
	fi
	got=$(echo "$out" | watched)
	if [ $status = 0 ] && [ "$got" = "$expect_test" ] && [ $runtime = 1 ]; then
		echo "reshade $label: OK ($got)"
	else
		echo "reshade $label: FAILED (exit $status, runtime=$runtime)"; echo "  expected: $expect_test"; echo "  got:      $got"
		echo "$out" | grep -v "^  mesh" | head -5 | sed 's/^/  /'
		ok=0
	fi
}

run_decay() {
	local out status got reaches known failed
	cp run/d3dx.ini run/d3dx.ini.decay-backup || { ok=0; return; }
	cp case/test.ini run/Mods/test.ini
	# The counts of index reaches are in dx12_report.txt, which only the
	# hash dump writes
	sed -i 's/^;\?dx12_dump_hashes *=.*/dx12_dump_hashes = 1/' run/d3dx.ini
	rm -f run/dx12_report.txt
	out=$(cd run && timeout 60 ./harness.exe frames=900 test decay dump=test-decay.bmp 2>&1); status=$?
	mv run/d3dx.ini.decay-backup run/d3dx.ini
	rm -f run/Mods/test.ini
	got=$(echo "$out" | watched)
	reaches=$(grep -o 'index reach worked out [0-9]*, failed [0-9]*' run/dx12_report.txt 2>/dev/null \
		| awk '{ known += $5; failed += $7 } END { print known + 0, failed + 0 }')
	read known failed <<< "$reaches"
	if [ $status = 0 ] && [ "$got" = "$expect_test" ] && [ "${known:-0}" -gt 0 ] && [ "${failed:-1}" = 0 ]; then
		echo "decay: OK ($known index reaches worked out)"
	else
		echo "decay: FAILED (exit $status, index reaches worked out ${known:-?}, failed ${failed:-?})"
		echo "  expected: $expect_test"; echo "  got:      $got"
		ok=0
	fi
}

check_move_frames() {
	local expected=$1 args=$2 pair frame captures= last=0 out status got
	for pair in $expected; do
		frame=${pair%%:*}
		captures=${captures:+$captures,}$frame
		[ "$frame" -le "$last" ] || last=$frame
	done
	out=$(cd run && ./harness.exe test move frames=$((last + 1)) capture="$captures" $args 2>&1); status=$?
	got=$(echo "$out" | awk '/^capture [0-9]+:$/ { frame=$2; sub(/:$/, "", frame) }
		/^  mesh *[0-9]+ A \(vb matches\) *(hidden|drawn)$/ { print frame ":" $NF }')
	if [ "$status" = 0 ] && [ "$(echo $got)" = "$(echo $expected)" ]; then
		return 0
	fi
	echo "  move${args:+ ($args)}: exit $status"
	echo "  expected: $(echo $expected)"
	echo "  got:      $(echo $got)"
	echo "$out" | grep 'FAILED\|unknown argument\|invalid capture' | head -5 | sed 's/^/  /'
	return 1
}

# Check that unbinding the index buffer hides the game's indexed draw.
run_null_ib() {
	cp case/test.ini run/Mods/test.ini
	sed -i '/hash = 6c953b73/{n;s/handling = skip/ib = null/;}' run/Mods/test.ini
	grep -q '^ib = null$' run/Mods/test.ini || { echo 'null_ib: FAILED to prepare test'; rm -f run/Mods/test.ini; ok=0; return; }
	out=$(cd run && ./harness.exe frames=900 test dump=null_ib.bmp 2>&1); status=$?
	rm -f run/Mods/test.ini
	got=$(echo "$out" | watched)
	if [ $status = 0 ] && [ "$got" = "$expect_test" ]; then
		echo "null_ib: OK ($got)"
	else
		echo "null_ib: FAILED (exit $status)"; echo "  expected: $expect_test"; echo "  got:      $got"
		ok=0
	fi
}

fold_form() {
	# fold_form <name> <hidden|drawn> <lines>: the state of the meshes CommandListSkin
	# hides with <lines> in place of the line of harness.ini that runs it
	local name=$1 state=$2 want out status got
	want="A=$state B=$state C=drawn control=drawn"
	python -I - case/Mods/harness.ini run/Mods/harness.ini "$3" <<'EOF'
import sys
source, target, body = sys.argv[1:]
text = open(source, encoding="utf-8", newline="").read()
assert "run = CommandListSkin" in text
text = text.replace("run = CommandListSkin", body, 1).replace("[Constants]", "[Constants]\nglobal $fold_flip = 0", 1)
common = """
[Present]
$fold_flip = 1

[ResourceFoldCopy]

[ResourceBound]
type = Texture2D
width = 16
height = 16
array = 1
mips = 1
msaa = 1
format = R8G8B8A8_UNORM

[ResourceDepthBound]
type = Texture2D
width = 16
height = 16
array = 1
mips = 1
msaa = 1
format = D32_FLOAT
"""
open(target, "w", encoding="utf-8", newline="").write(text + common)
EOF
	out=$(cd run && ./harness.exe frames=900 test dump=fold.bmp 2>&1); status=$?
	got=$(echo "$out" | watched | cut -d' ' -f1-4)
	if [ $status != 0 ] || [ "$got" != "$want" ]; then
		echo "  $name: exit $status, expected $want, got $got"
		return 1
	fi
}

# Conditions on targets, which a list of a game's draw finds as mods bound them.
# The forms that bind first show that a list does see a bound target.
run_fold() {
	local bad=0
	local skin='run = CommandListSkin'
	local work='ResourceFoldCopy = copy vs-cb0'
	cp case/test.ini run/Mods/test.ini
	fold_form plain hidden "$skin" || bad=1
	fold_form dx12 hidden "if dx12
$skin
endif" || bad=1
	fold_form not_dx12 drawn "if !dx12
$skin
endif" || bad=1
	fold_form sampler_slots drawn "if dll_sampler_slots
$skin
endif" || bad=1
	fold_form unbound_target drawn "if o3 !== null
$skin
endif" || bad=1
	fold_form unbound_is_null hidden "if o3 === null
$skin
endif" || bad=1
	fold_form unbound_depth drawn "if od !== null
$skin
endif" || bad=1
	fold_form unbound_uav drawn "if ps-u1 !== null
$skin
endif" || bad=1
	fold_form else_runs hidden "if o3 !== null
$work
else
$skin
endif" || bad=1
	fold_form elif_runs hidden "if o3 !== null
$work
elif o2 === null
$skin
endif" || bad=1
	fold_form no_match drawn "if od == 924172 && DRAW_TYPE % 2 == 0
$skin
endif" || bad=1
	fold_form not_equal hidden "if od != 924172
$skin
endif" || bad=1
	fold_form or_variable_set drawn "if o3 !== null || \$costume_mods
$work
else
$skin
endif" || bad=1
	fold_form or_variable_clear hidden "if o3 !== null || !\$costume_mods
$work
else
$skin
endif" || bad=1
	fold_form and_variable_set hidden "if o3 === null && \$costume_mods
$skin
else
$work
endif" || bad=1
	fold_form and_variable_clear drawn "if o3 === null && !\$costume_mods
$skin
else
$work
endif" || bad=1
	# The variable changes after the filter was worked out
	fold_form guard_flips hidden "if o3 !== null || \$fold_flip
$work
$skin
endif" || bad=1
	fold_form bound_target hidden "o3 = ResourceBound
if o3 !== null
$skin
endif" || bad=1
	fold_form bound_depth hidden "od = ResourceDepthBound
if od !== null
$skin
endif" || bad=1
	fold_form bound_under_condition hidden "if \$costume_mods
o3 = ResourceBound
endif
if o3 !== null
$skin
endif" || bad=1
	fold_form bound_in_called_list hidden "run = CommandListFoldBind
if o3 !== null
$skin
endif

[CommandListFoldBind]
o3 = ResourceBound" || bad=1
	fold_form bound_other_slot drawn "o2 = ResourceBound
if o3 !== null
$skin
endif" || bad=1
	# Both paths check the same CB. After warmup neither path needs it until
	# the outer switch turns on, then the other branch must still see it.
	cp run/d3dx.ini run/d3dx.ini.fold || { ok=0; return; }
	sed -i 's/^;\?dx12_dump_hashes *=.*/dx12_dump_hashes = 1/' run/d3dx.ini
	cat > run/Mods/harness.ini <<'EOF'
[Constants]
global $step = 0
global $enabled = 0
global $alternate = 0

[Present]
$step = $step + 1
$enabled = $step > 620 && $step < 740
$alternate = $step > 680

[ShaderRegexChecks]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
if $enabled
    run = CommandListSelect
endif

[CommandListSelect]
if $alternate
    CheckTextureOverride = vs-cb0
else
    CheckTextureOverride = vs-cb0
endif

[TextureOverrideConstants]
match_type = Buffer
match_usage = dynamic
match_bind_flags = constant_buffer
handling = skip
EOF
	rm -f run/dx12_report.txt
	local out status got stopped
	out=$(cd run && timeout 60 ./harness.exe frames=800 meshes=64 passes=2 test capture=590,650,710,770 2>&1); status=$?
	got=$(echo "$out" | awk '/^  mesh *[0-9]+ A \(vb matches\)/ { print $NF }')
	stopped=$(awk -F 'the engine saw | draws and skipped' '/the engine saw/ { if (++n == 2) print $2 }' run/dx12_report.txt)
	if [ "$status" != 0 ] || [ "$(echo $got)" != "drawn hidden hidden drawn" ] || [ "$stopped" != 0 ]; then
		echo "  conditional CB: exit $status, expected drawn hidden hidden drawn and 0 engine draws while disabled, got $(echo $got) and $stopped"
		bad=1
	fi
	# The pixel patch still needs every draw. Once the vertex callback
	# switches off again only Present should enter a command list.
	cp case/dxil-iniparams.ini run/Mods/patch.ini
	sed -i 's/^spike_log_threshold *=.*/spike_log_threshold = 0.01/' run/d3dx.ini
	sed -i 's/^global \$step = 0/global $step = 610/' run/Mods/harness.ini
	rm -f run/d3d11_spike_log.txt
	out=$(cd run && timeout 60 ./harness.exe dxil frames=160 meshes=64 passes=2 test capture=5,40,100,150 2>&1); status=$?
	mv run/d3dx.ini.fold run/d3dx.ini
	rm -f run/Mods/patch.ini
	got=$(echo "$out" | awk '/^  mesh *[0-9]+ A \(vb matches\)/ { print $NF }')
	local runs
	runs=$(awk -F '[()]' '/command list execution \(inclusive\)/ { n=$4 } END { print n }' run/d3d11_spike_log.txt)
	if [ "$status" != 0 ] || [ "$(echo $got)" != "drawn hidden hidden drawn" ] || [ "$runs" != x1 ]; then
		echo "  guarded callback: exit $status, expected drawn hidden hidden drawn and Present only, got $(echo $got) and $runs"
		bad=1
	fi
	rm -f run/Mods/test.ini
	cp case/Mods/harness.ini run/Mods/harness.ini
	[ $bad = 0 ] && echo "fold: OK" || { echo "fold: FAILED"; ok=0; }
}

run_refetch() {
	local out status got
	mv run/Mods/harness.ini run/Mods/harness.ini.keep || { ok=0; return; }
	cp case/refetch.ini run/Mods/harness.ini
	out=$(cd run && ./harness.exe frames=900 test dump=refetch.bmp 2>&1); status=$?
	mv run/Mods/harness.ini.keep run/Mods/harness.ini
	got=$(echo "$out" | watched)
	if [ "$status" = 0 ] && [ "$got" = "A=hidden B=hidden C=drawn control=drawn texture=drawn texture_written=drawn texture_control=drawn" ]; then
		echo "refetch: OK ($got)"
	else
		echo "refetch: FAILED (exit $status, got $got)"
		ok=0
	fi
}

run_move() {
	local bad=0
	cp case/test.ini run/Mods/test.ini
	check_move_frames "$expect_move" "" || bad=1
	check_move_frames "$expect_move_one_pass" passes=1 || bad=1
	# Every upload hashed from a GPU copy some frames later, so that copies
	# take ranges whose hash is pending. The one-pass cases need the hash
	# in the frame of the upload, which a deferred hash is not.
	cp run/d3dx.ini run/d3dx.ini.keep
	sed -i 's/^;\?dx12_defer_upload_hash *=.*/dx12_defer_upload_hash = 2/' run/d3dx.ini
	check_move_frames "$expect_move" "" || { echo "  (with dx12_defer_upload_hash = 2)"; bad=1; }
	mv run/d3dx.ini.keep run/d3dx.ini
	rm -f run/Mods/test.ini
	[ $bad = 0 ] && echo "move: OK" || { echo "move: FAILED"; ok=0; }
}

lowmip_at() {
	# state of the lowmip meshes with match_lower_mip_textures = $1 and
	# dx12_defer_upload_hash = $2 (the default when empty)
	cp run/d3dx.ini run/d3dx.ini.keep
	sed -i "s/^track_texture_updates *=.*/track_texture_updates = 1/; s/^match_lower_mip_textures *=.*/match_lower_mip_textures = $1/" run/d3dx.ini
	[ -z "$2" ] || sed -i "s/^;\?dx12_defer_upload_hash *=.*/dx12_defer_upload_hash = $2/" run/d3dx.ini
	(cd run && ./harness.exe test lowmip frames=60 dump=lowmip.bmp 2>&1) |
		sed -n 's/^  mesh *[0-9]* lowmip \(full\|copy\) *\(hidden\|drawn\)$/\1=\2/p' | tr '\n' ',' | sed 's/,$//'
	mv run/d3dx.ini.keep run/d3dx.ini
}

run_lowmip() {
	local bad=0 pair value want got
	grep -q "^match_lower_mip_textures *=" run/d3dx.ini || { echo "lowmip: FAILED, run/d3dx.ini has no match_lower_mip_textures: run setup.sh again"; ok=0; return; }
	cp case/test.ini run/Mods/test.ini
	# The copies of a texture whose hash is pending get it when it comes
	for defer in "" 2; do
		for pair in $expect_lowmip; do
			value=${pair%%:*}; want=${pair#*:}
			got=$(lowmip_at $value $defer)
			[ "$got" = "$want" ] || { echo "  match_lower_mip_textures = $value${defer:+, dx12_defer_upload_hash = $defer}: ${got:-not reported}, expected $want"; bad=1; }
		done
	done
	rm -f run/Mods/test.ini
	[ $bad = 0 ] && echo "lowmip: OK" || { echo "lowmip: FAILED"; ok=0; }
}

picture() {
	# the lines of a run that tell its picture, without the timing; fails when
	# the harness fails or prints no checksum
	local out status
	out=$(cd $1 && ./harness.exe frames=$2 $3 dump=$4 2>&1); status=$?
	echo "$out" | grep -v "draws a frame\|of that\|^other processes"
	[ $status = 0 ] && echo "$out" | grep -q "^picture checksum"
}

run_buffer_views() (
	set -e
	local dir args fixed mode cycle fast bad=0
	dir=$(mktemp -d run/buffer-views.XXXXXXXX)
	trap 'rm -rf "$dir"' EXIT
	cp run/harness.exe run/*.dll "$dir/"
	python ../common/make_ini.py "$dir/d3dx.ini" System.check_foreground_window=0 Hunting.dx12_dump_hashes=1
	mkdir "$dir/Mods"
	cp case/test.ini "$dir/Mods/"
	cat > "$dir/Mods/harness.ini" <<'EOF'
[ShaderRegexChecks]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
CheckTextureOverride = vb0
EOF
	args="meshes=65 draw-from=64 passes=1"
	fixed=$(picture "$dir" 610 "$args" fixed.bmp)
	for mode in ib-views vb-views; do
		rm -f "$dir/dx12_report.txt"
		cycle=$(picture "$dir" 610 "$args $mode" cycle.bmp)
		fast=$(awk -F 'looked up; | more draws' '/buffers were answered as before/ { if (++n == 2) print $2 }' "$dir/dx12_report.txt")
		if ! cmp -s "$dir/fixed.bmp" "$dir/cycle.bmp" || [ "$fast" != 300 ]; then
			echo "$mode: FAILED ($fixed vs $cycle, ${fast:-missing}/300 draws passed the filter after warmup)"
			bad=1
		else
			echo "$mode: OK ($cycle, all 300 draws passed the filter after warmup)"
		fi
	done
	local out got stopped
	cat > "$dir/Mods/harness.ini" <<'EOF'
[Constants]
global $flag = 0

[ShaderRegexChecks]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
$flag = -0.0
if $flag === -0.0
    CheckTextureOverride = vb0
endif
$flag = 0
EOF
	args="meshes=34 draw-from=30 passes=1"
	out=$(cd "$dir" && timeout 60 ./harness.exe $args test frames=70 warmup=10 capture=60 2>&1)
	got=$(echo "$out" | watched | cut -d' ' -f1-4)
	if [ "$got" != "A=hidden B=drawn C=hidden control=drawn" ]; then
		echo "signed-zero VB guard: FAILED ($got)"
		bad=1
	else
		echo "signed-zero VB guard: OK"
	fi

	# Only the first enabled draw can hide A. B has the same hash without padding after frame 400.
	cat > "$dir/Mods/harness.ini" <<'EOF'
[Constants]
global $step = 0
global $enabled = 0

[Present]
$step = $step + 1
$enabled = $step == 920

[ShaderRegexChecks]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
; The same callback can do additional work on a virtual skinning draw.
local $kind = DRAW_TYPE
if $kind == 1 && @so0
    handling = skip
endif
if $enabled
    CheckTextureOverride = vb0
endif
EOF
	rm -f "$dir/dx12_report.txt"
	out=$(cd "$dir" && timeout 60 ./harness.exe $args padded-vb frames=930 capture=919,920,921,922 2>&1)
	got=$(echo "$out" | awk '/^  mesh *[0-9]+ [AB] / {print $NF}' | xargs)
	stopped=$(awk -F 'the engine saw | draws and skipped' '/the engine saw/ { if (++n == 3) print $2 }' "$dir/dx12_report.txt")
	if [ "$got" != "drawn drawn drawn drawn hidden hidden drawn drawn" ] || [ "$stopped" != 0 ]; then
		echo "conditional index reach: FAILED (A/B: $got, ${stopped:-missing} engine draws while disabled)"
		bad=1
	else
		echo "conditional index reach: OK (both hidden on activation, no engine draws after warmup)"
	fi

	# The first draw on activation reads the last disabled draw's local value.
	cat > "$dir/Mods/harness.ini" <<'EOF'
[Constants]
global $step = 0
global $enabled = 0

[Present]
$step = $step + 1
$enabled = $step == 60

[ShaderRegexChecks]
shader_model = vs_4_0 vs_4_1 vs_5_0 vs_5_1
run = CommandListHistory

[CommandListHistory]
local $prev
if @so0
    handling = skip
endif
if $enabled
    if $prev >= 58
        handling = skip
    endif
endif
$prev = $step
EOF
	out=$(cd "$dir" && timeout 60 ./harness.exe $args test frames=70 warmup=10 capture=59,60,61,62 2>&1)
	got=$(echo "$out" | awk '/^  mesh *[0-9]+ [AB] / {print $NF}' | xargs)
	if [ "$got" != "drawn drawn drawn drawn hidden hidden drawn drawn" ]; then
		echo "local variable across draws: FAILED (A/B: $got)"
		bad=1
	else
		echo "local variable across draws: OK"
	fi
	exit "$bad"
)

run_draw_batch() {
	local whole split name
	whole=$(picture run 120 "warmup=30 passes=1" whole.bmp) || { ok=0; return; }
	for name in draw-batch invalid-draw-batch; do
		cp "case/$name.ini" run/Mods/test.ini || { ok=0; return; }
		split=$(picture run 120 "warmup=30 passes=1" "$name.bmp") || ok=0
		rm -f run/Mods/test.ini
		if [ "$whole" = "$split" ]; then
			echo "$name: OK ($whole)"
		else
			echo "$name: FAILED, whole [$whole], split [$split]"; ok=0
		fi
	done
}

compare() {
	# compare <name> <frames> <arguments> <dump>: the picture of run against ref
	local a b sa sb
	a=$(picture run $2 "$3" $4); sa=$?
	b=$(picture ref $2 "$3" $4); sb=$?
	if [ $sa != 0 ] || [ $sb != 0 ]; then
		echo "ref $1: FAILED, a run failed or gave no picture"
		echo "$a" | head -3 | sed 's/^/  run: /'; echo "$b" | head -3 | sed 's/^/  ref: /'; ok=0
	elif [ "$a" = "$b" ]; then
		echo "ref $1: same ($(echo "$a" | grep "^picture checksum"))"
	else
		echo "ref $1: DIFFERENT"; echo "$a"; echo "$b"; ok=0
	fi
}

run_root_uav() {
	local signature shader status
	for signature in rootsig11 rootsig12 rootsig11-gap; do
		for shader in game-uav-root game-shader-uav game-shader-uav-space1; do
			(cd run && ./harness.exe nodll dxil gpu-debug "$signature" "$shader" frames=4 >root-uav.log 2>&1); status=$?
			if [ "$status" != 0 ]; then
				echo "root-uav: FAILED ($signature $shader, exit $status)"
				cat run/root-uav.log; ok=0; return
			fi
		done
	done
	echo 'root-uav: OK (9 combinations, GPU validation)'
}

run_srv_type() {
	local args baseline gated expected fixture=run/Mods/srv-type.ini
	for args in '' dxil 'dxil late-pipelines' strip-dxbc-reflection 'dxbc-5.1 strip-dxbc-reflection'; do
		sed 's/^if ps->srv_type.*$/if 0/' case/srv-type.ini > "$fixture" || { ok=0; return; }
		baseline=$(cd run && ./harness.exe $args frames=8 meshes=70 passes=1 dump=srv-type-base.bmp 2>&1) || { ok=0; echo "$baseline"; rm -f "$fixture"; return; }
		cp case/srv-type.ini "$fixture" || { ok=0; rm -f "$fixture"; return; }
		gated=$(cd run && ./harness.exe $args frames=8 meshes=70 passes=1 dump=srv-type-gated.bmp 2>&1) || { ok=0; echo "$gated"; rm -f "$fixture"; return; }
		sed -i 's/^if ps->srv_type.*$/if 1/' "$fixture" || { ok=0; rm -f "$fixture"; return; }
		expected=$(cd run && ./harness.exe $args frames=8 meshes=70 passes=1 dump=srv-type-expected.bmp 2>&1) || { ok=0; echo "$expected"; rm -f "$fixture"; return; }
		rm -f "$fixture"
		if [[ "$gated" == *'picture checksum '* && "$expected" == "$gated" && "$baseline" != "$gated" ]]; then
			echo "srv-type: OK (${args:-dxbc})"
		else
			echo "srv-type: FAILED (${args:-dxbc}, base [$baseline], gated [$gated], unconditional [$expected])"
			ok=0
		fi
	done
}

run_dxil_red_channel_patch() {
	local a b args="" name=$1 fixture=$1
	if [ "$name" = dxil-iniparams-no-srv ]; then
		fixture=dxil-iniparams
		args=no-srv
	fi
	cp "case/$fixture.ini" "run/Mods/$name.ini" || { ok=0; return; }
	if [ "$args" = no-srv ]; then
		sed -i '/^dx12_match_registers = /d' "run/Mods/$name.ini"
	fi
	(cd run && ./harness.exe dxil $args frames=60 "dump=$name-on.bmp" >"$name.log" 2>&1); a=$?
	rm -f "run/Mods/$name.ini"
	(cd run && ./harness.exe dxil $args frames=60 "dump=$name-off.bmp" >/dev/null 2>&1); b=$?
	if [ "$a" = 0 ] && [ "$b" = 0 ] && python check_dxil_iniparams.py "run/$name-on.bmp" "run/$name-off.bmp"; then
		echo "$name: OK"
	else
		echo "$name: FAILED (exit $a, $b)"; ok=0
	fi
}

run_material() {
	local mode fixture=run/Mods/material.ini
	for mode in original physical mapped ambiguous; do
		case "$mode" in
			original) : > "$fixture" ;;
			physical) sed 's/ps-t4/ps-t0/g; s/ps-t5/ps-t1/g' case/material.ini > "$fixture" ;;
			mapped) cp case/material.ini "$fixture" ;;
			ambiguous) sed 's/ && ps-t4->format == 28//' case/material.ini > "$fixture" ;;
		esac || return 1
		(cd run && ./harness.exe "$@" late-pipelines frames=8 meshes=70 passes=1 "dump=material-$mode.bmp" >"material-$mode.log" 2>&1) ||
			{ echo "dxil-material: FAILED (${*:-dxbc} $mode)"; rm -f "$fixture"; return 1; }
	done
	rm -f "$fixture"
	if cmp -s run/material-physical.bmp run/material-mapped.bmp && cmp -s run/material-original.bmp run/material-ambiguous.bmp &&
	    ! cmp -s run/material-original.bmp run/material-physical.bmp; then
		echo "dxil-material: OK (${*:-dxbc})"
	else
		echo "dxil-material: FAILED (${*:-dxbc})"
		return 1
	fi
}

run_legacy_cutout() {
	local mode fixture=run/Mods/cutout.ini
	for mode in original skipped inactive unbound active; do
		case "$mode" in
			original) : > "$fixture" ;;
			skipped) printf '[ShaderRegexSkip]\nshader_model = ps_5_0\nhandling = skip\n' > "$fixture" ;;
			inactive) sed 's/^x37 = 123$/x37 = 124/' case/legacy-cutout.ini > "$fixture" ;;
			unbound) sed '/^[[:space:]]*ps-t61 = /d' case/legacy-cutout.ini > "$fixture" ;;
			active) cp case/legacy-cutout.ini "$fixture" ;;
		esac || { ok=0; return; }
		(cd run && ./harness.exe dxil frames=12 meshes=70 passes=1 "dump=cut-$mode.bmp" >"cut-$mode.log" 2>&1) ||
			{ echo "dxil-legacy-cutout: FAILED ($mode)"; rm -f "$fixture"; ok=0; return; }
	done
	rm -f "$fixture"
	if cmp -s run/cut-original.bmp run/cut-inactive.bmp && cmp -s run/cut-original.bmp run/cut-unbound.bmp &&
	    cmp -s run/cut-skipped.bmp run/cut-active.bmp && ! cmp -s run/cut-original.bmp run/cut-active.bmp; then
		echo 'dxil-legacy-cutout: OK'
	else
		echo 'dxil-legacy-cutout: FAILED'
		ok=0
	fi
}

run_legacy_atlas() {
	local fixture=run/Mods/legacy-atlas.ini mode baseline checksum
	"${DXC:-dxc.exe}" -nologo -T ps_6_0 -E main -validator-version 1.8 -Fo run/legacy-atlas.dxil case/legacy-atlas.hlsl || { ok=0; return; }
	(cd run && ./harness.exe dxil gpu-debug frames=4 probe-shader=legacy-atlas.dxil >legacy-atlas-off.log 2>&1) || { ok=0; return; }
	baseline=$(awk '/^captured shader output / {print $4}' run/legacy-atlas-off.log)
	for mode in original relocated; do
		cp case/legacy-atlas.ini "$fixture" || { ok=0; return; }
		if [ "$mode" = relocated ]; then
			sed -i 's/AtlasFixture/OtherMaterial/; s/ShaderRegexMaterial/ShaderRegexExample/; s/t4\([1-9]\)\b/t7\1/g' "$fixture"
		fi
		if (cd run && ./harness.exe dxil gpu-debug frames=4 probe-shader=legacy-atlas.dxil >"legacy-atlas-$mode.log" 2>&1); then
			checksum=$(awk '/^captured shader output / {print $4}' "run/legacy-atlas-$mode.log")
			if [ -n "$baseline" ] && [ -n "$checksum" ] && [ "$checksum" != "$baseline" ] &&
			    ! grep -q '^D3D12 debug error:' "run/legacy-atlas-$mode.log"; then
				echo "dxil-legacy-atlas ($mode): OK"
				continue
			fi
		fi
		echo "dxil-legacy-atlas ($mode): FAILED"
		ok=0
	done
	rm -f "$fixture"
}

run_dxil_failures() {
	local status count
	cp run/d3dx.ini run/d3dx.ini.dxil-failures-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	cp case/dxil-failure.ini run/Mods/dxil-failure.ini
	(cd run && ./harness.exe dxil frames=60 >/dev/null 2>&1); status=$?
	rm -f run/Mods/dxil-failure.ini
	mv run/d3dx.ini.dxil-failures-backup run/d3dx.ini
	count=$(grep -c '^DXIL ShaderRegex patch failed for ' run/dx12_report.txt || true)
	if [ "$status" = 0 ] && [ "$count" -ge 2 ]; then
		echo "dxil-failures: OK ($count shaders reported)"
	else
		echo "dxil-failures: FAILED (exit $status, $count shaders reported)"; ok=0
	fi
}

run_dxil_failed_group() {
	local a b
	cp case/dxil-failure.ini run/Mods/dxil-failure.ini || { ok=0; return; }
	sed -i '/^dx12_match_registers = /a handling = skip' run/Mods/dxil-failure.ini
	(cd run && ./harness.exe dxil frames=4 dump=dxil-failed-group-on.bmp >/dev/null 2>&1); a=$?
	rm -f run/Mods/dxil-failure.ini
	(cd run && ./harness.exe dxil frames=4 dump=dxil-failed-group-off.bmp >/dev/null 2>&1); b=$?
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s run/dxil-failed-group-on.bmp run/dxil-failed-group-off.bmp; then
		echo 'dxil-failed-group: OK'
	else
		echo "dxil-failed-group: FAILED (exit $a, $b)"; ok=0
	fi
}

run_dxil_matched_group() {
	local a b
	cp case/dxil-iniparams.ini run/Mods/dxil-iniparams.ini || { ok=0; return; }
	sed -i '/^dx12_match_registers = /a handling = skip' run/Mods/dxil-iniparams.ini
	sed -i 's/^x172 = 0.5$/x172 = 0/' run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil frames=4 dump=dxil-matched-group-on.bmp >/dev/null 2>&1); a=$?
	rm -f run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil frames=4 dump=dxil-matched-group-off.bmp >/dev/null 2>&1); b=$?
	if [ "$a" = 0 ] && [ "$b" = 0 ] && ! cmp -s run/dxil-matched-group-on.bmp run/dxil-matched-group-off.bmp; then
		echo 'dxil-matched-group: OK'
	else
		echo "dxil-matched-group: FAILED (exit $a, $b)"; ok=0
	fi
}

run_dxil_captured_shader() {
	local status baseline on_sum off_sum report=run/dx12_report.txt
	[ -n "${DX12_PROBE_SHADER:-}" ] && [ -f "$DX12_PROBE_SHADER" ] || { echo 'dxil-captured-shader: set DX12_PROBE_SHADER'; ok=0; return; }
	cp run/d3dx.ini run/d3dx.ini.probe-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	cp "$DX12_PROBE_SHADER" run/probe-ps.dxil
	cp case/dxil-iniparams.ini run/Mods/dxil-iniparams.ini
	# Match the supplied shader's entry regardless of its name.
	sed -i 's/@ps/@[^ (]+/' run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil gpu-debug frames=4 probe-shader=probe-ps.dxil >dxil-probe.log 2>&1); status=$?
	cp "$report" run/dxil-probe-report.txt
	rm -f run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil gpu-debug frames=4 probe-shader=probe-ps.dxil >dxil-probe-baseline.log 2>&1); baseline=$?
	on_sum=$(awk '/^captured shader output / {print $4}' run/dxil-probe.log)
	off_sum=$(awk '/^captured shader output / {print $4}' run/dxil-probe-baseline.log)
	rm -f run/probe-ps.dxil
	mv run/d3dx.ini.probe-backup run/d3dx.ini
	if [ "$status" = 0 ] && [ "$baseline" = 0 ] && [ -n "$on_sum" ] && [ -n "$off_sum" ] && [ "$on_sum" != "$off_sum" ] \
	   && grep -Eq 'DXIL ShaderRegex patch succeeded for [[:xdigit:]]{16}' run/dxil-probe-report.txt; then
		echo "dxil-captured-shader: OK"
	else
		echo "dxil-captured-shader: FAILED (exit $status, $baseline; output $on_sum, $off_sum)"; ok=0
		grep -E 'FAILED|D3D12 debug error' run/dxil-probe.log | head -5
		grep 'DXIL ShaderRegex patch failed for ' run/dxil-probe-report.txt | head -1
	fi
}

run_dxbc_converted_pipeline() {
	local probe status
	(cd run && ./harness.exe probe-dxbc-conversion >dxbc-conversion.log 2>&1); probe=$?
	(cd run && ./harness.exe converted-ps gpu-debug frames=4 dump=dxbc-converted.bmp >>dxbc-conversion.log 2>&1); status=$?
	if [ "$probe" = 0 ] && [ "$status" = 0 ] && grep -q '^DXBC converted to DXIL container' run/dxbc-conversion.log && [ -s run/dxbc-converted.bmp ]; then
		echo 'dxbc-converted-pipeline: OK'
	else
		echo "dxbc-converted-pipeline: FAILED (exit $probe, $status)"; ok=0
		grep -E 'FAILED|D3D12 debug error|invalid|unavailable' run/dxbc-conversion.log | head -5
	fi
}

run_dxbc_patch_conversion() {
	local a b c d
	[ -x bin/probe_assemble.exe ] || { echo 'dxbc-patch-conversion: run build-dxbc-probe.bat first'; ok=0; return; }
	cp bin/probe_assemble.exe run/probe_assemble.exe
	(cd run && ./harness.exe probe-dxbc-conversion >dxbc-patch.log 2>&1); a=$?
	(cd run && ./probe_assemble.exe >>dxbc-patch.log 2>&1); b=$?
	(cd run && ./harness.exe converted-ps-file=probe-dxbc-patched.bin gpu-debug frames=4 dump=dxbc-patch-on.bmp >>dxbc-patch.log 2>&1); c=$?
	(cd run && ./harness.exe converted-ps-file=probe-dxbc.bin gpu-debug frames=4 dump=dxbc-patch-off.bmp >>dxbc-patch.log 2>&1); d=$?
	if [ "$a" = 0 ] && [ "$b" = 0 ] && [ "$c" = 0 ] && [ "$d" = 0 ] \
	   && python check_dxil_iniparams.py run/dxbc-patch-on.bmp run/dxbc-patch-off.bmp; then
		echo 'dxbc-patch-conversion: OK'
	else
		echo "dxbc-patch-conversion: FAILED (exit $a, $b, $c, $d)"; ok=0
		grep -E 'FAILED|D3D12 debug error|missing|unavailable' run/dxbc-patch.log | head -5
	fi
}

run_dxil_legacy() {
	local status count
	cp run/d3dx.ini run/d3dx.ini.legacy-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	cp case/dxil-legacy.ini run/Mods/dxil-legacy.ini
	(cd run && ./harness.exe dxil frames=60 >/dev/null 2>&1); status=$?
	rm -f run/Mods/dxil-legacy.ini
	mv run/d3dx.ini.legacy-backup run/d3dx.ini
	count=$(grep -ic '^No DXIL translation or projection for legacy Pattern/Replace in .*LegacyDiagnostic' run/dx12_report.txt || true)
	if [ "$status" = 0 ] && [ "$count" = 1 ]; then
		echo 'dxil-legacy: OK'
	else
		echo "dxil-legacy: FAILED (exit $status, $count reports)"; ok=0
	fi
}

run_dxil_uav_blocked() {
	local a b
	cp run/d3dx.ini run/d3dx.ini.uav-blocked-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	cp case/dxil-uav.ini run/Mods/dxil-uav.ini
	sed -i '/^dx12_match_registers = /a handling = skip' run/Mods/dxil-uav.ini
	(cd run && ./harness.exe dxil game-uav-root frames=60 dump=dxil-uav-blocked.bmp >dxil-uav-blocked.log 2>&1); a=$?
	cp run/dx12_report.txt run/dxil-uav-blocked-report.txt
	rm -f run/Mods/dxil-uav.ini
	(cd run && ./harness.exe dxil game-uav-root frames=60 dump=dxil-uav-plain.bmp >>dxil-uav-blocked.log 2>&1); b=$?
	mv run/d3dx.ini.uav-blocked-backup run/d3dx.ini
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s run/dxil-uav-blocked.bmp run/dxil-uav-plain.bmp \
	   && grep -q 'writable DXIL UAVs are not enabled in this build' run/dxil-uav-blocked-report.txt; then
		echo 'dxil-uav-blocked: OK'
	else
		echo "dxil-uav-blocked: FAILED (exit $a, $b)"; ok=0
	fi
}

run_dxil_unsafe_replace_blocked() {
	local name=$1 fixture=$2 expected=$3 a b mod=run/Mods/mod/mod.ini
	cp run/d3dx.ini run/d3dx.ini.unsafe-replace-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	mv "$mod" "$mod.unsafe-replace-backup" || { ok=0; return; }
	cp "case/$fixture" "run/Mods/$fixture" || {
		mv "$mod.unsafe-replace-backup" "$mod"; mv run/d3dx.ini.unsafe-replace-backup run/d3dx.ini; ok=0; return;
	}
	(cd run && ./harness.exe dxil frames=4 dump="$name-on.bmp" >"$name.log" 2>&1); a=$?
	cp run/dx12_report.txt "run/$name-report.txt"
	rm -f "run/Mods/$fixture"
	(cd run && ./harness.exe dxil frames=4 dump="$name-off.bmp" >>"$name.log" 2>&1); b=$?
	mv "$mod.unsafe-replace-backup" "$mod"
	mv run/d3dx.ini.unsafe-replace-backup run/d3dx.ini
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s "run/$name-on.bmp" "run/$name-off.bmp" \
	   && grep -q "$expected" "run/$name-report.txt"; then
		echo "$name: OK"
	else
		echo "$name: FAILED (exit $a, $b)"; ok=0
		grep 'DXIL ShaderRegex patch failed' "run/$name-report.txt" | head -2
	fi
}

run_dxil_existing_uav_blocked() {
	local a b
	cp run/d3dx.ini run/d3dx.ini.existing-uav-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	cp case/dxil-iniparams.ini run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil game-shader-uav frames=4 dump=dxil-existing-uav-on.bmp >dxil-existing-uav.log 2>&1); a=$?
	cp run/dx12_report.txt run/dxil-existing-uav-report.txt
	rm -f run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil game-shader-uav frames=4 dump=dxil-existing-uav-off.bmp >>dxil-existing-uav.log 2>&1); b=$?
	mv run/d3dx.ini.existing-uav-backup run/d3dx.ini
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s run/dxil-existing-uav-on.bmp run/dxil-existing-uav-off.bmp \
	   && grep -q 'writable DXIL UAVs are not enabled in this build' run/dxil-existing-uav-report.txt; then
		echo 'dxil-existing-uav-blocked: OK'
	else
		echo "dxil-existing-uav-blocked: FAILED (exit $a, $b)"; ok=0
	fi
}

run_dxil_existing_space_uav_blocked() {
	local a b
	cp run/d3dx.ini run/d3dx.ini.existing-space-uav-backup || { ok=0; return; }
	sed -i 's/^;dx12_dump_hashes = 1/dx12_dump_hashes = 1/' run/d3dx.ini
	cp case/dxil-iniparams.ini run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil game-shader-uav-space1 frames=4 dump=dxil-existing-space-uav-on.bmp >dxil-existing-space-uav.log 2>&1); a=$?
	cp run/dx12_report.txt run/dxil-existing-space-uav-report.txt
	rm -f run/Mods/dxil-iniparams.ini
	(cd run && ./harness.exe dxil game-shader-uav-space1 frames=4 dump=dxil-existing-space-uav-off.bmp >>dxil-existing-space-uav.log 2>&1); b=$?
	mv run/d3dx.ini.existing-space-uav-backup run/d3dx.ini
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s run/dxil-existing-space-uav-on.bmp run/dxil-existing-space-uav-off.bmp \
	   && grep -q 'writable DXIL UAVs are not enabled in this build' run/dxil-existing-space-uav-report.txt; then
		echo 'dxil-existing-space-uav-blocked: OK'
	else
		echo "dxil-existing-space-uav-blocked: FAILED (exit $a, $b)"; ok=0
	fi
}

run_direct_heap() {
	local run args status=() copies=() same differ i=0 n
	cp run/d3dx.ini run/d3dx.ini.direct-heap-backup || { ok=0; return; }
	# The mod draws and the notes are in dx12_report.txt
	sed -i 's/^;\?dx12_dump_hashes *=.*/dx12_dump_hashes = 1/' run/d3dx.ini
	# side: no reserve fits, so the side heap; reserve: the flag with a heap
	# that has room for the reserve; direct: the flag without
	for run in side reserve direct; do
		case $run in
		side) args="rootsig11 heap=1000000" ;;
		reserve) args="direct-heap" ;;
		direct) args="direct-heap heap=1000000" ;;
		esac
		rm -f run/dx12_report.txt
		(cd run && timeout 35 ./harness.exe $args frames=60 dump=direct-heap-$run.bmp >direct-heap-$run.log 2>&1)
		status[$i]=$?
		n=$(grep -c 'tables in our heap' run/dx12_report.txt 2>/dev/null)
		copies[$i]=${n:-0}
		rm -f run/direct-heap-$run-report.txt
		cp run/dx12_report.txt run/direct-heap-$run-report.txt 2>/dev/null
		i=$((i + 1))
	done
	mv run/d3dx.ini.direct-heap-backup run/d3dx.ini
	cmp -s run/direct-heap-side.bmp run/direct-heap-reserve.bmp; same=$?
	cmp -s run/direct-heap-side.bmp run/direct-heap-direct.bmp; differ=$?
	if [ "${status[*]}" = "0 0 0" ] && [ "${copies[0]}" -gt 0 ] && [ "${copies[2]}" = 0 ] && [ $same = 0 ] && [ $differ = 1 ] \
	   && grep -q 'index the descriptor heap directly' run/direct-heap-direct-report.txt; then
		echo "direct-heap: OK (${copies[0]} mod draws with tables in the side heap without the flag, none with it)"
	else
		echo "direct-heap: FAILED (exit ${status[*]}; mod draws with tables in the side heap ${copies[*]}; reserve picture $same, flagged picture $differ)"; ok=0
	fi
}

run_bundle() {
	local out status got mode
	cp case/test.ini run/Mods/test.ini
	for mode in bundle bundle-initial; do
		out=$(cd run && timeout 50 ./harness.exe frames=900 test $mode dump=test-$mode.bmp 2>&1); status=$?
		got=$(echo "$out" | watched)
		if [ $status = 0 ] && [ "$got" = "$expect_test" ]; then
			echo "$mode: OK ($got)"
		else
			echo "$mode: FAILED (exit $status)"; echo "  expected: $expect_test"; echo "  got:      $got"; ok=0
		fi
	done
	rm -f run/Mods/test.ini
}

run_bundle_draws() {
	local a b
	cp case/test.ini run/Mods/test.ini
	(cd run && timeout 55 ./harness.exe frames=900 test bundle-draws dump=bundle-draws-on.bmp >bundle-draws.log 2>&1); a=$?
	rm -f run/Mods/test.ini
	(cd run && timeout 55 ./harness.exe frames=900 test bundle-draws dump=bundle-draws-off.bmp >>bundle-draws.log 2>&1); b=$?
	if [ "$a$b" = 00 ] && cmp -s run/bundle-draws-on.bmp run/bundle-draws-off.bmp; then
		echo "bundle-draws: OK"
	else
		echo "bundle-draws: FAILED (exit $a, $b)"; ok=0
	fi
}

run_dxil_sampler() {
	local a b same debug="" frames=60 args="" name="dxil-${1:+$1-}sampler"
	[ "${DX12_DEBUG:-0}" = 1 ] && debug=debug
	if [ "${DX12_GPU_DEBUG:-0}" = 1 ]; then debug=gpu-debug; frames=4; fi
	[ "${DX12_ROOTSIG11:-0}" = 1 ] && args=rootsig11
	[ "${DX12_ROOTSIG_GAP:-0}" = 1 ] && args=rootsig11-gap
	[ "${DX12_ROOTSIG12:-0}" = 1 ] && args=rootsig12
	[ "${DX12_HEAP_FULL:-0}" = 1 ] && args="$args heap=1000000"
	cp case/dxil-sampler.ini run/Mods/dxil-sampler.ini || { ok=0; return; }
	if [ -n "$1" ]; then
		[ "$1" = unbound ] || sed -i '/^dx12_match_registers = /a ps-t60 = ResourceDxilTexture' run/Mods/dxil-sampler.ini
		sed -i '/^dcl_sampler s15, mode_default$/a dcl_resource_texture2d (float,float,float,float) t60' run/Mods/dxil-sampler.ini
		sed -i '/^%zz_sample = /s/${texture}/%zz_d3dmigoto_t60/' run/Mods/dxil-sampler.ini
		printf '\n[ResourceDxilTexture]\nfilename = mod/test.dds\n' >> run/Mods/dxil-sampler.ini
	fi
	# The game's table then covers t60 and has textures of its own there; a
	# heap that holds a frame of such tables before the harness reuses them
	if [ "$1" = table ] || [ "$1" = unbound ]; then
		args="table=128 heap=262144 $args"
		name="dxil-texture-$1"
	fi
	(cd run && ./harness.exe dxil $debug $args frames=$frames dump=dxil-sampler-on.bmp >dxil-sampler-debug.log 2>&1); a=$?
	rm -f run/Mods/dxil-sampler.ini
	(cd run && ./harness.exe dxil $debug $args frames=$frames dump=dxil-sampler-off.bmp >>dxil-sampler-debug.log 2>&1); b=$?
	if [ "$1" = unbound ]; then
		cmp -s run/dxil-sampler-on.bmp run/dxil-sampler-off.bmp; same=$?
	else
		python check_dxil_iniparams.py run/dxil-sampler-on.bmp run/dxil-sampler-off.bmp; same=$?
	fi
	if [ "$a" = 0 ] && [ "$b" = 0 ] && [ "$same" = 0 ]; then
		echo "$name: OK"
	else
		echo "$name: FAILED (exit $a, $b)"; ok=0
		grep '^D3D12 debug error:' run/dxil-sampler-debug.log | head -5
	fi
}

run_dxil_sampler_states() {
	local a b debug="" frames=60
	if [ "${DX12_GPU_DEBUG:-0}" = 1 ]; then debug=gpu-debug; frames=4; fi
	cp case/dxil-sampler.ini run/Mods/dxil-sampler.ini || { ok=0; return; }
	sed -i '/^dx12_match_registers = /a ps-s15 = ResourceDxilSampler' run/Mods/dxil-sampler.ini
	printf '\n[ResourceDxilSampler]\ntype = SamplerState\nfilter = point\naddress = wrap\n' >> run/Mods/dxil-sampler.ini
	if [ "$1" = switch ]; then
		printf '\n[ResourceDxilSamplerLinear]\ntype = SamplerState\nfilter = linear\naddress = clamp\n\n[Constants]\nglobal $sampler_test_toggle = 0\n' >> run/Mods/dxil-sampler.ini
	fi
	(cd run && ./harness.exe dxil $debug frames=$frames dump=dxil-sampler-point.bmp >dxil-sampler-states.log 2>&1); a=$?
	if [ "$1" = switch ]; then
		sed -i '/^ps-s15 = ResourceDxilSampler$/c\if $sampler_test_toggle == 0\nps-s15 = ResourceDxilSampler\nelse\nps-s15 = ResourceDxilSamplerLinear\nendif\n$sampler_test_toggle = 1 - $sampler_test_toggle' run/Mods/dxil-sampler.ini
	else
		sed -i 's/^filter = point$/filter = linear/; s/^address = wrap$/address = clamp/' run/Mods/dxil-sampler.ini
	fi
	(cd run && ./harness.exe dxil $debug frames=$frames dump=dxil-sampler-linear.bmp >>dxil-sampler-states.log 2>&1); b=$?
	rm -f run/Mods/dxil-sampler.ini
	if [ "$a" = 0 ] && [ "$b" = 0 ] && python check_sampler_difference.py run/dxil-sampler-point.bmp run/dxil-sampler-linear.bmp; then
		echo "dxil-sampler-${1:-states}: OK"
	else
		echo "dxil-sampler-${1:-states}: FAILED (exit $a, $b)"; ok=0
		grep '^D3D12 debug error:' run/dxil-sampler-states.log | head -5
	fi
}

run_dxil_sampler_existing() {
	local a b debug="" frames=60
	if [ "${DX12_GPU_DEBUG:-0}" = 1 ]; then debug=gpu-debug; frames=4; fi
	cp case/dxil-sampler.ini run/Mods/dxil-sampler.ini || { ok=0; return; }
	(cd run && ./harness.exe dxil $debug frames=$frames dump=dxil-sampler-existing-off.bmp >dxil-sampler-existing.log 2>&1); a=$?
	sed -i '/^dx12_match_registers = /a ps-s0 = ResourceDxilSampler' run/Mods/dxil-sampler.ini
	printf '\n[ResourceDxilSampler]\ntype = SamplerState\nfilter = linear\naddress = clamp\n' >> run/Mods/dxil-sampler.ini
	(cd run && ./harness.exe dxil $debug frames=$frames dump=dxil-sampler-existing-on.bmp >>dxil-sampler-existing.log 2>&1); b=$?
	rm -f run/Mods/dxil-sampler.ini
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s run/dxil-sampler-existing-off.bmp run/dxil-sampler-existing-on.bmp; then
		echo 'dxil-sampler-existing: OK'
	else
		echo "dxil-sampler-existing: FAILED (exit $a, $b)"; ok=0
		grep '^D3D12 debug error:' run/dxil-sampler-existing.log | head -5
	fi
}

run_custom_sampler_restore() {
	local mod=run/Mods/mod/mod.ini a b debug="" frames=60
	if [ "${DX12_GPU_DEBUG:-0}" = 1 ]; then debug=gpu-debug; frames=4; fi
	cp "$mod" "$mod.sampler-custom-backup" || { ok=0; return; }
	sed -i '/^\[TextureOverrideMesh100\]/,/^\[/{ /^ps-t0 = ResourceModDiffuse$/d; s/^drawindexed = auto$/run = CommandListSamplerCustom/; }' "$mod"
	cat case/sampler-custom.ini >> "$mod"
	cp case/sampler-custom-*.hlsl run/Mods/mod/
	(cd run && ./harness.exe dxil $debug frames=$frames dump=sampler-custom-explicit.bmp >sampler-custom.log 2>&1); a=$?
	sed -i '/^ps-s15 = ResourceSamplerLinear$/d' "$mod"
	(cd run && ./harness.exe dxil $debug frames=$frames dump=sampler-custom-restored.bmp >>sampler-custom.log 2>&1); b=$?
	mv "$mod.sampler-custom-backup" "$mod"
	rm -f run/Mods/mod/sampler-custom-*.hlsl
	if [ "$a" = 0 ] && [ "$b" = 0 ] && cmp -s run/sampler-custom-explicit.bmp run/sampler-custom-restored.bmp; then
		echo 'custom-sampler-restore: OK'
	else
		echo "custom-sampler-restore: FAILED (exit $a, $b)"; ok=0
		grep '^D3D12 debug error:' run/sampler-custom.log | head -5
	fi
}

blend_picture() {
	# blend_picture <name> <harness arguments>: the picture checksum, or
	# "exit N" (124 when it did not finish in time)
	local status
	(cd run && timeout 60 ./harness.exe "${@:2}" dump=blend-$1.bmp >blend-$1.out 2>&1); status=$?
	[ $status = 0 ] || { echo "exit $status"; return; }
	sed -n 's/^picture checksum //p' run/blend-$1.out
}

run_blend_stream() {
	local mod=run/Mods/mod/mod.ini frames=200 plain splain blend sblend red merged smerged explicit
	cp "$mod" "$mod.blend-backup" || { ok=0; return; }
	plain=$(blend_picture plain frames=$frames)
	splain=$(blend_picture stream-plain frames=$frames stream)
	red=$(blend_picture red frames=$frames red-only)
	sed -i '/^\[TextureOverrideMesh100\]/,/^\[/{ s/^drawindexed = auto$/run = CustomShaderBlendTest/; }' "$mod"
	printf '\n[CustomShaderBlendTest]\nblend = ADD BLEND_FACTOR INV_BLEND_FACTOR\nblend_factor[0] = 0.5\nblend_factor[1] = 0.5\nblend_factor[2] = 0.5\nblend_factor[3] = 1\ndrawindexed = auto\n' >> "$mod"
	blend=$(blend_picture blend frames=$frames)
	sblend=$(blend_picture stream-blend frames=$frames stream)
	printf '\nblend_state_merge = true\n' >> "$mod"
	merged=$(blend_picture merged frames=$frames red-only)
	smerged=$(blend_picture stream-merged frames=$frames red-only stream)
	printf '\nmask = 1\n' >> "$mod"
	explicit=$(blend_picture explicit frames=$frames red-only)
	mv "$mod.blend-backup" "$mod"
	if [[ "$merged" =~ ^[0-9a-f]+$ && "$red" =~ ^[0-9a-f]+$ ]] && [ "$merged" = "$smerged" ] && [ "$merged" = "$explicit" ] && [ "$merged" != "$red" ]; then
		echo "blend-merge: OK"
	else
		echo "blend-merge: FAILED (red $red, explicit $explicit, descriptor $merged, stream $smerged)"; ok=0
	fi
	if [[ "$plain" =~ ^[0-9a-f]+$ && "$blend" =~ ^[0-9a-f]+$ ]] && [ "$plain" = "$splain" ] && [ "$blend" = "$sblend" ] && [ "$blend" != "$plain" ]; then
		echo "blend-stream: OK"
	else
		echo "blend-stream: FAILED (description: $plain, blended $blend; stream: $splain, blended $sblend)"; ok=0
	fi
}

run_game_targets() {
	local name status=0
	for name in plain composite; do
		if [ "$name" = composite ]; then
			cp case/game-targets.ini case/game-targets.hlsl run/Mods/ || { ok=0; return; }
		fi
		(cd run && ./harness.exe frames=6 meshes=4 passes=1 gpu-debug dump="targets-$name.bmp") || status=1
	done
	rm -f run/Mods/game-targets.ini run/Mods/game-targets.hlsl
	if [ "$status" != 0 ]; then
		ok=0
		return
	fi
	python -I - <<'EOF' || ok=0
from pathlib import Path
from struct import unpack_from

def pixels(name):
    bmp = Path(f"run/targets-{name}.bmp").read_bytes()
    return bmp[unpack_from("<I", bmp, 10)[0]:]

plain, composite = pixels("plain"), pixels("composite")
assert len(plain) == len(composite) == 640 * 360 * 4
assert composite[0::4] == plain[0::4] and composite[1::4] == plain[1::4], "scene copy or game draw changed"
assert plain[2] != 255 and composite[2] == 255, "background was not tinted"
assert any(r != 255 and r == before and before != plain[2] for r, before in zip(composite[2::4], plain[2::4])), "game draw missing"
print("game-targets: OK")
EOF
}

run_bb_scope() {
	local status errors
	cp run/d3dx.ini run/d3dx.ini.keep || { ok=0; return; }
	cp case/bb-scope.ini run/Mods/bb-scope.ini || { ok=0; return; }
	sed -i 's/^;\?dx12_debug_layer *=.*/dx12_debug_layer = 1/; s/^log_level *=.*/log_level = info/' run/d3dx.ini
	rm -f run/d3d11_log.txt
	(cd run && timeout 60 ./harness.exe frames=300 dump=bb-scope.bmp >bb-scope.out 2>&1); status=$?
	cp run/d3d11_log.txt run/bb-scope.log 2>/dev/null
	rm -f run/Mods/bb-scope.ini
	mv run/d3dx.ini.keep run/d3dx.ini
	if [ $status != 0 ]; then
		echo "bb-scope: FAILED (exit $status)"; ok=0; return
	fi
	if ! grep -q 'dx12_debug_layer: debug layer enabled' run/bb-scope.log 2>/dev/null; then
		echo "bb-scope: FAILED, the D3D12 debug layer is not available (install Graphics Tools)"; ok=0; return
	fi
	errors=$(grep -c 'debug layer \(corruption\|error\)' run/bb-scope.log)
	if [ "$errors" = 0 ]; then
		echo "bb-scope: OK"
	else
		echo "bb-scope: FAILED ($errors debug layer errors or corruption messages, see run/bb-scope.log)"; ok=0
	fi
}

run_side() {
	local mod=run/Mods/mod/mod.ini name status one side nomod
	cp "$mod" "$mod.side-backup" || { ok=0; return; }
	sed -i '/^\[TextureOverrideMesh100\]/,/^\[/{ s/^ps-t0 = ResourceModDiffuse$/ResourceSideDiffuse = copy ResourceModDiffuse\nps-t0 = ResourceSideDiffuse/; }' "$mod"
	printf '\n[ResourceSideDiffuse]\n' >> "$mod"
	# nomod: the mesh left to the game, which the other pictures must not be
	for name in one side nomod; do
		[ $name = nomod ] && sed -i '/^\[TextureOverrideMesh100\]/,/^\[/{ s/^hash = .*/hash = 00000000/; }' "$mod"
		(cd run && timeout 60 ./harness.exe frames=600 $([ $name = side ] && echo side) dump=side-$name.bmp >side-$name.out 2>&1)
		status=$?
		if [ $status != 0 ]; then
			mv "$mod.side-backup" "$mod"; echo "side: FAILED ($name: exit $status)"; ok=0; return
		fi
		printf -v "$name" '%s' "$(sed -n 's/^picture checksum //p' run/side-$name.out)"
	done
	mv "$mod.side-backup" "$mod"
	if [[ "$one" =~ ^[0-9a-f]+$ && "$side" =~ ^[0-9a-f]+$ && "$nomod" =~ ^[0-9a-f]+$ ]] \
	   && [ "$one" = "$side" ] && [ "$one" != "$nomod" ]; then
		echo "side: OK"
	else
		echo "side: FAILED (one queue: $one, second queue: $side, without the mod: $nomod)"; ok=0
	fi
}

run_rename() {
	local mod=run/Mods/mod/mod.ini name status renamed one rename nomod
	cp "$mod" "$mod.rename-backup" || { ok=0; return; }
	for name in one rename nomod; do
		if [ $name = rename ]; then
			# The source has its contents in CPU memory (a constant buffer),
			# the copy a D3D12 resource. One copy line, run again after the
			# draw: it writes the buffer the game's list uses for that draw.
			sed -n '/^\[ResourceModPositions\]/,/^$/p' "$mod" | sed '/^$/d; s/^\[ResourceModPositions\]/[ResourceRenameSource]/' >> "$mod"
			printf 'bind_flags = vertex_buffer constant_buffer\n\n[ResourceRenamed]\nbind_flags = vertex_buffer\n\n' >> "$mod"
			printf '[CommandListRename]\nResourceRenamed = copy ResourceRenameSource\n' >> "$mod"
			sed -i 's/^vb0 = ResourceModPositions$/run = CommandListRename\nvb0 = ResourceRenamed/; s/^drawindexed = auto$/drawindexed = auto\nrun = CommandListRename/' "$mod"
		fi
		[ $name = nomod ] && sed -i 's/^hash = .*/hash = 00000000/' "$mod"
		# The count of renames is in dx12_report.txt, which only the hash
		# dump writes
		if [ $name = rename ]; then
			cp run/d3dx.ini run/d3dx.ini.rename-backup || { mv "$mod.rename-backup" "$mod"; ok=0; return; }
			sed -i 's/^;\?dx12_dump_hashes *=.*/dx12_dump_hashes = 1/' run/d3dx.ini
			rm -f run/dx12_report.txt
		fi
		(cd run && timeout 60 ./harness.exe frames=600 dump=rename-$name.bmp >rename-$name.out 2>&1)
		status=$?
		[ $name = rename ] && mv run/d3dx.ini.rename-backup run/d3dx.ini
		if [ $status != 0 ]; then
			mv "$mod.rename-backup" "$mod"; echo "rename: FAILED ($name: exit $status)"; ok=0; return
		fi
		printf -v "$name" '%s' "$(sed -n 's/^picture checksum //p' run/rename-$name.out)"
		[ $name = rename ] && renamed=$(grep -o '[0-9]* times a resource of a mod' run/dx12_report.txt 2>/dev/null \
			| awk '{ n += $1 } END { print n + 0 }')
	done
	mv "$mod.rename-backup" "$mod"
	if [[ "$one" =~ ^[0-9a-f]+$ && "$nomod" =~ ^[0-9a-f]+$ ]] && [ "$one" = "$rename" ] && [ "$one" != "$nomod" ] \
	   && [ "${renamed:-0}" -gt 0 ]; then
		echo "rename: OK ($renamed renames)"
	elif [ "${renamed:-0}" = 0 ]; then
		echo "rename: FAILED, nothing renamed (pictures: mod $one, with the copies $rename, without the mod $nomod)"; ok=0
	else
		echo "rename: FAILED (mod: $one, with the copies: $rename, without the mod: $nomod, $renamed renames)"; ok=0
	fi
}

run_rename_uav() {
	local mod=run/Mods/mod/mod.ini ini=run/d3dx.ini shader=run/Mods/mod/rename-uav.hlsl
	local name status renamed expected actual
	cp "$mod" "$mod.rename-uav-backup" || { ok=0; return; }
	if ! cp "$ini" "$ini.rename-uav-backup"; then
		rm "$mod.rename-uav-backup"
		ok=0
		return
	fi
	if sed -i '/^\[TextureOverrideMesh100\]/,/^\[/{ /^ps-t0 = ResourceModDiffuse$/d; s/^drawindexed = auto$/run = CommandListRenameUavDraw/; }' "$mod" \
		&& cat case/rename-uav.ini >> "$mod" \
		&& cp case/rename-uav.hlsl "$shader" \
		&& sed -i 's/^;\?dx12_dump_hashes *=.*/dx12_dump_hashes = 1/' "$ini"; then
		for name in expected actual; do
			if [ "$name" = actual ]; then
				sed -i 's/^global \$rename_uav_pin = 0$/global $rename_uav_pin = 1/' "$mod" || break
			fi
			rm -f run/dx12_report.txt
			(cd run && timeout 60 ./harness.exe frames=330 meshes=101 draw-from=100 passes=1 dump=rename-uav-$name.bmp >rename-uav-$name.out 2>&1)
			status=$?
			[ "$status" = 0 ] || { echo "rename-uav: $name exited $status"; break; }
			printf -v "$name" '%s' "$(sed -n 's/^picture checksum //p' "run/rename-uav-$name.out")"
		done
		renamed=$(grep -o '[0-9]* times a resource of a mod' run/dx12_report.txt 2>/dev/null \
			| awk '{ n += $1 } END { print n + 0 }')
	fi
	mv "$mod.rename-uav-backup" "$mod"
	mv "$ini.rename-uav-backup" "$ini"
	rm -f "$shader"
	if [[ "$expected" =~ ^[0-9a-f]+$ && "$expected" = "$actual" && "${renamed:-0}" -gt 0 ]]; then
		echo "rename-uav: OK ($renamed renames)"
	else
		echo "rename-uav: FAILED (without pin: ${expected:-?}, with pin: ${actual:-?}, ${renamed:-0} renames)"; ok=0
	fi
}

present_prepare() {
	# The mod of case/present.ini on the mesh, the log on for the counts,
	# fake_nvapi for markers=1
	local mod=run/Mods/mod/mod.ini
	[ -f bin/fake_nvapi/nvapi64.dll ] || { echo "no bin/fake_nvapi/nvapi64.dll: run build.bat first"; return 1; }
	mkdir -p run/fake_nvapi && cp bin/fake_nvapi/nvapi64.dll run/fake_nvapi/ || return 1
	cp "$mod" "$mod.present-backup" || return 1
	cp run/d3dx.ini run/d3dx.ini.present-backup || return 1
	sed -i '/^\[TextureOverrideMesh100\]/,/^\[/{ s/^ps-t0 = ResourceModDiffuse$/ps-t0 = ResourcePresentSum/; }' "$mod"
	cat case/present.ini >> "$mod"
	cp case/present-tint.hlsl case/present-sum.hlsl case/present-count.hlsl run/Mods/mod/
	sed -i 's/^log_level = disabled$/log_level = info/' run/d3dx.ini
}

present_restore() {
	local mod=run/Mods/mod/mod.ini
	mv "$mod.present-backup" "$mod"
	mv run/d3dx.ini.present-backup run/d3dx.ini
	rm -f run/Mods/mod/present-tint.hlsl run/Mods/mod/present-sum.hlsl run/Mods/mod/present-count.hlsl
}

present_mode() {
	# present_mode sum|bb|var: the texture the mesh shows
	#   sum  how often the compute shaders ran ($present_bb = 0)
	#   bb   the colour made of the frame count of [Present] ($present_bb = 1)
	#   var  the colour made of the count of CustomShaderPresentCount ($present_bb = 1)
	local bb=1 texture=Tint
	case $1 in sum) bb=0; texture=Sum ;; var) texture=Count ;; esac
	sed -i "s/^global \\\$present_bb = [01]\$/global \$present_bb = $bb/; s/^ps-t0 = ResourcePresent[A-Za-z]*\$/ps-t0 = ResourcePresent$texture/" run/Mods/mod/mod.ini
}

present_picture() {
	# present_picture <name> <harness arguments>: the picture checksum, or
	# "exit N" (124 when it did not finish in time); the output and the log
	# of the run go to run/present-<name>.*
	local status
	rm -f run/d3d11_log.txt
	(cd run && timeout 60 ./harness.exe "${@:2}" dump=present-$1.bmp >present-$1.out 2>&1); status=$?
	cp run/d3d11_log.txt run/present-$1.log 2>/dev/null
	[ $status = 0 ] || { echo "exit $status"; return; }
	sed -n 's/^picture checksum //p' run/present-$1.out
}

present_markers_delivered() {
	local out=run/present-$1.out frames=$2
	grep -q "^  markers: $frames PRESENT_START markers of $frames frames reached " "$out" &&
		! grep -q '^NvAPI_D3D_SetLatencyMarker at frame ' "$out"
}

present_counts() {
	# present_counts <name>: the presents frame generation added that left
	# [Present] out and that ran it again, from the report of the first 5 s
	sed -n 's/.*Frame generation presents: \([0-9]*\) left \[Present\] out, \([0-9]*\) ran it again$/\1 \2/p' run/present-$1.log 2>/dev/null | head -1
}

run_present() {
	local frames=400 fail="" s0 s1 s5 snext l0 lnext drop b0 b1 b5 v0 v1 v5 vnext vmarkers skips reruns bskips breruns
	present_prepare || { present_restore 2>/dev/null; echo "present: FAILED to prepare the mod"; ok=0; return; }

	# The mesh shows how often the compute shaders ran
	present_mode sum
	s0=$(present_picture 0 frames=$frames)
	s1=$(present_picture 1 frames=$frames generated=1)
	s5=$(present_picture 5 frames=$frames generated=5)
	snext=$(present_picture next frames=$((frames + 1)))
	# Two draws a frame, the mod's mesh among them: every present is a frame
	l0=$(present_picture low frames=$frames meshes=101 draw-from=99 passes=1)
	lnext=$(present_picture lownext frames=$((frames + 1)) meshes=101 draw-from=99 passes=1)
	drop=$(present_picture drop frames=$frames meshes=101 draw-from-after-warmup=99 passes=1)
	# Long enough for the report of the first 5 s
	present_picture long frames=4000 min-ms=6000 generated=1 >/dev/null
	read skips reruns <<< "$(present_counts long)"
	# Using the swap chain's buffer has repeats run [Present] again, which
	# leaves the variables and ini params as the frame did: the mesh shows
	# the colour made of the frame count
	present_mode bb
	b0=$(present_picture bb0 frames=$frames)
	b1=$(present_picture bb1 frames=$frames generated=1)
	b5=$(present_picture bb5 frames=$frames generated=5)
	present_picture bblong frames=4000 min-ms=6000 generated=1 >/dev/null
	read bskips breruns <<< "$(present_counts bblong)"
	# The same for a variable written in a custom shader section of [Present]
	present_mode var
	v0=$(present_picture var0 frames=$frames)
	v1=$(present_picture var1 frames=$frames generated=1)
	v5=$(present_picture var5 frames=$frames generated=5)
	vnext=$(present_picture varnext frames=$((frames + 1)))
	vmarkers=$(present_picture var-markers frames=$frames markers=1)
	present_markers_delivered var-markers "$frames" || fail="$fail marker delivery failed (see present-var-markers.out);"

	present_restore

	for sum in "$s0" "$s1" "$s5" "$snext" "$l0" "$lnext" "$drop" "$b0" "$b1" "$b5" "$v0" "$v1" "$v5" "$vnext" "$vmarkers"; do
		case $sum in ""|exit*) fail="$fail a run failed ($sum);" ;; esac
	done
	[ "$s0" != "$snext" ] || fail="$fail the picture does not show one frame more;"
	[ "$l0" != "$lnext" ] || fail="$fail with two draws a frame the picture does not show one frame more;"
	[ "$l0" = "$drop" ] || fail="$fail dropping from 101 draws to two changed the [Present] count;"
	[ "$v0" != "$vnext" ] || fail="$fail the custom shader count did not advance one frame;"
	[ "$s0" = "$s1" ] && [ "$s0" = "$s5" ] || fail="$fail repeats ran the compute shaders again;"
	[ "$b0" = "$b1" ] && [ "$b0" = "$b5" ] || fail="$fail repeats that ran [Present] again changed what the frame left;"
	[ "$v0" = "$v1" ] && [ "$v0" = "$v5" ] || fail="$fail repeats that ran [Present] again changed a variable of its custom shader section;"
	[ "$v0" = "$vmarkers" ] || fail="$fail the previous frame's pool bindings differ with Reflex markers;"
	if [ -z "$skips" ] || [ "$skips" -lt 100 ] || [ "$reruns" -gt 0 ]; then
		fail="$fail without bb: left out ${skips:-?}, ran again ${reruns:-?};"
	fi
	if [ -z "$breruns" ] || [ "$breruns" -lt 100 ] || [ "$bskips" -gt 0 ]; then
		fail="$fail with bb: left out ${bskips:-?}, ran again ${breruns:-?};"
	fi
	if [ -z "$fail" ]; then
		echo "present: OK (left out $skips times, with bb ran again $breruns times)"
	else
		echo "present: FAILED:$fail"; ok=0
	fi
}

run_present_gbv() {
	local m status errors fail=""
	present_prepare || { present_restore 2>/dev/null; echo "present-gbv: FAILED to prepare the mod"; ok=0; return; }
	sed -i 's/^log_level = info$/log_level = disabled/' run/d3dx.ini
	for m in sum bb; do
		present_mode $m
		(cd run && timeout 60 ./harness.exe gpu-debug frames=120 >present-gbv-$m.out 2>&1); status=$?
		errors=$(grep -c 'D3D12 debug error' run/present-gbv-$m.out)
		if [ "$errors" != 0 ]; then
			fail="$fail $m: $errors debug layer errors, see run/present-gbv-$m.out;"
		elif [ $status != 0 ]; then
			fail="$fail $m: exit $status, see run/present-gbv-$m.out (the debug layer needs Graphics Tools);"
		fi
	done
	present_restore
	if [ -z "$fail" ]; then
		echo "present-gbv: OK"
	else
		echo "present-gbv: FAILED:$fail"; ok=0
	fi
}

run_present_fg() {
	# run_present_fg <check name> sum|bb|var: the pictures of present_mode
	# with generated=1 and 5 made the ways frame generation makes them
	# (harness.cpp generated_thread, interleave, queue2, markers), each
	# against the picture of generated=0
	local check=$1 mode=$2 frames=400 fail="" base option option_list g name sum args part
	present_prepare || { present_restore 2>/dev/null; echo "$check: FAILED to prepare the mod"; ok=0; return; }
	present_mode $mode
	base=$(present_picture fg-$mode-0 frames=$frames)
	case $base in ""|exit*) fail="$fail generated=0 failed ($base);"; option_list="" ;; *) option_list="generated_thread queue2 markers interleave+markers generated_thread+markers" ;; esac
	for option in $option_list; do
		for g in 1 5; do
			name=fg-$mode-${option//+/-}-$g
			args=()
			for part in ${option//+/ }; do args+=("$part=1"); done
			sum=$(present_picture $name frames=$frames generated=$g "${args[@]}")
			if [[ $option == *markers* ]] && ! present_markers_delivered "$name" "$frames"; then
				fail="$fail $option generated=$g marker delivery failed (see present-$name.out);"
			fi
			case $sum in
			""|exit*) fail="$fail $option generated=$g failed ($sum);" ;;
			"$base") ;;
			*) fail="$fail $option generated=$g gives another picture;" ;;
			esac
			grep -q '^frame .* drew to back buffer' run/present-$name.out &&
				fail="$fail $option generated=$g presented another buffer than it drew to;"
		done
	done
	present_restore
	if [ -z "$fail" ]; then
		echo "$check: OK"
	else
		echo "$check: FAILED:$fail"; ok=0
	fi
}

run_ref() {
	[ -x ref/harness.exe ] && [ -f ref/d3d11.dll ] || { echo "ref: FAILED, no ref folder: setup.sh ref <older d3d11.dll>"; ok=0; return; }
	for dir in run ref; do
		cp case/test.ini $dir/Mods/test.ini
	done
	compare test 900 test test.bmp
	rm -f run/Mods/test.ini ref/Mods/test.ini
	compare mod 1300 "" mod.bmp
}

filter_picture() {
	# filter_picture <name> <lines>: the picture checksum of test with <lines>
	# in place of the skip of the meshes drawn with texture 40
	python -I - case/test.ini run/Mods/test.ini "$2" <<'EOF'
import sys
source, target, body = sys.argv[1:]
text = open(source, encoding="utf-8").read()
old = "hash = b090e28e\nhandling = skip\n"
assert old in text
text = text.replace(old, "hash = b090e28e\n" + body, 1)
text += "\n[ResourceFilterTex]\nfilename = mod/test.dds\n\n[FilterTest]\nmatch_dhash = 1042084108210420\n\n[FilterTexture40]\nmatch_format = R8G8B8A8_UNORM\nmatch_confidence = 1\nmatch_dhash = 000100ff003fffff\n"
open(target, "w", encoding="utf-8").write(text)
EOF
	[ $? = 0 ] || return
	(cd run && ./harness.exe frames=${3:-900} test ${4:-} dump=filter-$1.bmp 2>&1) | grep "^picture checksum"
	rm -f run/Mods/test.ini
}

video_picture() {
	# video_picture <name> <resource>: the picture of frame 60 with the mod's
	# mesh drawn with that texture, to run/video-<name>.bmp
	local status debug=""
	[ "${DX12_DEBUG:-0}" = 1 ] && debug=debug
	sed -i "/^\[TextureOverrideMesh100\]/,/^\[/{ s/^ps-t0 = Resource[A-Za-z]*\$/ps-t0 = $2/; }" run/Mods/mod/mod.ini
	rm -f run/d3d11_log.txt
	(cd run && timeout 60 ./harness.exe frames=60 dump=video-$1.bmp $debug >video-$1.out 2>&1); status=$?
	cp run/d3d11_log.txt run/video-$1.log 2>/dev/null
	return $status
}

run_video() {
	local mod=run/Mods/mod/mod.ini fail="" result
	cp "$mod" "$mod.video-backup" || { echo "video: FAILED to prepare the mod"; ok=0; return; }
	cp ../video/case/frames.mp4 run/Mods/mod/ && python -I check_video.py dds run/Mods/mod || fail="the files could not be made"
	cat >> "$mod" <<'EOF2'

[ResourceVideoFrames]
type = Video
filename = frames.mp4
clock = frame_number
loop = 0
sync = 1
color_space = Linear

[ResourceVideoLast]
filename = video-last.dds

[ResourceVideoFirst]
filename = video-first.dds
EOF2
	if [ -z "$fail" ]; then
		video_picture video ResourceVideoFrames && video_picture last ResourceVideoLast \
			&& video_picture first ResourceVideoFirst || fail="a run failed, see run/video-*.out"
	fi
	[ -z "$fail" ] && { result=$(python -I check_video.py compare run/video-video.bmp run/video-last.bmp run/video-first.bmp) || fail="$result"; }
	mv "$mod.video-backup" "$mod"
	rm -f run/Mods/mod/frames.mp4 run/Mods/mod/video-last.dds run/Mods/mod/video-first.dds
	if [ -z "$fail" ]; then
		echo "video: OK ($result)"
	else
		echo "video: FAILED, $fail"; ok=0
	fi
}

run_filter() {
	local base leak got
	base=$(filter_picture base "")
	leak=$(filter_picture leak "ps-t0 = ResourceFilterTex
")
	if [ -z "$base" ] || [ "$base" = "$leak" ]; then
		echo "filter: FAILED, no difference to tell: base [$base] leak [$leak]"; ok=0; return
	fi
	local direct original mode fixture
	local fp40=083f17ff083f47ff083f77ff083fa7ff086f17ff086f47ff086f77ff086fa7ff089f17ff089f47ff089f77ff089fa7ff08cf17ff08cf47ff08cf77ff08cfa7ff
	for mode in "" queue2=1; do
		direct=$(filter_picture direct "ps-t0 = ResourceFilterTex
" 240 "$mode")
		original=$(filter_picture original "" 240 "$mode")
		got=$(filter_picture dhash "if ps-t0->HammingDistance(FilterTexture40) == 0
    ps-t[FilterTexture40] = ref ResourceFilterTex
endif
" 240 "$mode")
		if [ -n "$original" ] && [ -n "$direct" ] && [ "$got" = "$direct" ] && [ "$got" != "$original" ]; then
			echo "filter: OK (matched texture 40, ${mode:-single queue})"
		else
			echo "filter: FAILED, texture 40 $mode: want [$direct], got [$got]"; ok=0
		fi
		got=$(filter_picture fingerprint "ps-t[FilterTextureV1] = ref ResourceFilterTex

[FilterTextureV1]
match_format = R8G8B8A8_UNORM
match_fingerprint = v1:$fp40
match_distance = 0
" 240 "$mode")
		if [ -n "$direct" ] && [ "$got" = "$direct" ] && [ "$got" != "$original" ]; then
			echo "filter: OK (v1 texture 40, ${mode:-single queue})"
		else
			echo "filter: FAILED, v1 texture 40 $mode: want [$direct], got [$got]"; ok=0
		fi
	done
	local ini=run/d3dx.ini
	cp "$ini" "$ini.dhash" || { ok=0; return; }
	for fixture in bc5-reserved bc5-clamp bc5-streamed dhash-rt dhash-uav dhash-uav-mip bc5-tiles bc5-mip bc7-mip bc5-refresh bc5-placed; do
		local digest=3c3c3c3c3c3c3c3c rehash=1
		case "$fixture" in
			bc7-mip) digest=000700010000ffff ;;
			bc5-tiles|bc5-refresh) digest=000000000000ffff ;;
			bc5-reserved) digest=000000000000ffff; rehash=0 ;;
			dhash-rt|dhash-uav|dhash-uav-mip) digest=ffff00000000ffff ;;
		esac
		sed '/^\[Rendering\]/a dhash_allow_rehash = '"$rehash" "$ini.dhash" > "$ini"
		local matched=$(filter_picture "$fixture-match" "if ps-t1->HammingDistance(FilterExpected) == 0
    ps-t0 = ResourceFilterTex
endif

[FilterExpected]
match_dhash = $digest
" 240 "$fixture")
		local replaced=$(filter_picture "$fixture-replaced" "ps-t0 = ResourceFilterTex
" 240 "$fixture")
		local original=$(filter_picture "$fixture-original" "" 240 "$fixture")
		if [ -n "$original" ] && [ "$matched" = "$replaced" ] && [ "$original" != "$replaced" ]; then
			echo "filter: OK ($fixture)"
		else
			echo "filter: FAILED, $fixture original [$original], want [$replaced], got [$matched]"; ok=0
		fi
	done
	# Rejected queries must leave the first qualified query uncached.
	local black=$(printf '000000ff%.0s' {1..16})
	got=$(filter_picture bc6h-distance "if FRAME_NUMBER < 40
    x9 = ps-t1->FingerprintDistance(FilterOmitted)
    y9 = ps-t1->FingerprintDistance(FilterWrong)
else if FRAME_NUMBER == 40
    \$first = ps-t1->FingerprintDistance(FilterFloat)
else if \$first == -1 && ps-t1->FingerprintDistance(FilterFloat) == 0
    ps-t0 = ResourceFilterTex
endif

[Constants]
global \$first = -2

[FilterOmitted]
match_fingerprint = v1:$black

[FilterWrong]
match_format = R16G16B16A16_FLOAT
match_fingerprint = v1:$black

[FilterFloat]
match_format = BC6H_UF16
match_fingerprint = v1:$black
" 65 bc6h-mip)
	direct=$(filter_picture bc6h-direct "ps-t0 = ResourceFilterTex
" 65 bc6h-mip)
	original=$(filter_picture bc6h-original "" 65 bc6h-mip)
	if [ -n "$original" ] && [ -n "$direct" ] && [ "$got" = "$direct" ] && [ "$got" != "$original" ]; then
		echo "filter: OK (only a qualified FLOAT query starts a readback)"
	else
		echo "filter: FAILED, FLOAT query original [$original], want [$direct], got [$got]"; ok=0
	fi
	for fixture in bc5-mip bc7-mip bc5-clamp bc5-streamed bc5-refresh bc5-other-mip dhash-rt dhash-uav-mip bc5-copy-partial bc5-split bc5-alias bc5-overwrite; do
		local fp=$(printf 'ff4000ffdf4000ff204000ff004000ff%.0s' {1..4})
		local expected=0
		case "$fixture" in
			bc7-mip) fp=$(printf '370d04fe%.0s' {1..16}) ;;
			bc5-refresh|bc5-other-mip) fp=$(printf '000000ff%.0s' {1..16}) ;;
			dhash-*) fp=$(printf 'ff0000ff%.0s' {1..16}) ;;
			bc5-copy-partial|bc5-split|bc5-alias|bc5-overwrite) expected=-1 ;;
		esac
		got=$(filter_picture "$fixture-fp" "if ps-t1->FingerprintDistance(FilterExpected) == $expected
    ps-t0 = ResourceFilterTex
endif

[FilterExpected]
match_fingerprint = v1:$fp
" 240 "$fixture")
		local want=$(filter_picture "$fixture-direct" "ps-t0 = ResourceFilterTex
" 240 "$fixture")
		if [ -n "$want" ] && [ "$got" = "$want" ]; then
			echo "filter: OK (v1 $fixture)"
		else
			echo "filter: FAILED, v1 $fixture want [$want], got [$got]"; ok=0
		fi
	done
	for fixture in bc5-region-partial bc5-partial bc5-copy-partial bc5-split bc5-alias bc5-overwrite; do
		local partial=$(filter_picture partial "if ps-t1->HammingDistance(FilterTest) == -1
    ps-t0 = ResourceFilterTex
endif
" 240 "$fixture")
		local partial_direct=$(filter_picture partial-direct "ps-t0 = ResourceFilterTex
" 240 "$fixture")
		if [ -n "$partial" ] && [ "$partial" = "$partial_direct" ]; then
			echo "filter: OK ($fixture has unknown distance)"
		else
			echo "filter: FAILED, $fixture: want [$partial_direct], got [$partial]"; ok=0
		fi
	done
	mv "$ini.dhash" "$ini"
	python -I - "$fp40" <<'EOF' || ok=0
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

def capture(fixture, preferred=256):
    with tempfile.TemporaryDirectory(dir="run") as folder:
        root = Path(folder).resolve()
        for file in ("harness.exe", "d3d11.dll", "d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
            shutil.copyfile(Path("run") / file, root / file)
        (root / "d3dx.ini").write_text(f"""[System]
check_foreground_window = 0
[Rendering]
analyse_fingerprints = 1
dhash_mip_size = {preferred}
[Hunting]
hunting = 1
analyse_frame = NO_VK_F24
""", encoding="utf-8")
        subprocess.run([root / "harness.exe", "frames=30", "meshes=64", "passes=2", "test", fixture],
                       cwd=root, check=True, timeout=60)
        logs = list(root.glob("FrameAnalysis/FrameAnalysis-*/log.txt"))
        assert logs, fixture
        return [log.read_text().splitlines() for log in logs]

for lines in capture("bc6h-mip"):
    bindings = [line for line in lines if "8x8 format=95 " in line]
    assert len(bindings) == 4, bindings
    for line in bindings:
        assert "fp_view=1,1,0,5768" in line.split(), line
        assert "fingerprint=v1:" + "000000ff"*16 + " fp_mip=01" in line, line

for lines in capture("bc5-between-draws"):
    assert any("ps-t0=b090e28e " in line and "dhash=000100ff003fffff" in line for line in lines), "texture 40 dHash"
    assert any("ps-t0=b090e28e " in line and "fp_view=0,1,0,5768" in line.split()
               and "fingerprint=v1:" + sys.argv[1] + " fp_mip=00" in line
               for line in lines), "texture 40 v1"
    before, after, next_list_t1, next_list_t0 = [line for line in lines if "8x8 format=83 " in line]
    assert "ps-t1=" in before and "dhash=" not in before and "fingerprint=" not in before, before
    assert "dhash_status=write_after_draw" in before and "fp_status=write_after_draw" in before, before
    assert {"analyse_fingerprints=1", "dhash_mip_size=256", "track_texture_subresources=1"} <= set(lines[1].split()), lines[:2]
    for line in (after, next_list_t1, next_list_t0):
        assert "dhash=000000000000ffff" in line, line
        assert "fingerprint=v1:" + "000000ff"*16 + " fp_mip=01" in line, line
print("filter: OK (frame analysis across a texture overwrite without a texture dump)")
for fixture, mip in (("tile-stream", 0), ("tile-copy", 1), ("tile-alias", None), ("tile-shared-heap", None)):
    for lines in capture(fixture):
        bindings = [line for line in lines if "256x128 format=28 " in line]
        assert len(bindings) == 4, (fixture, bindings)
        for line in bindings:
            if mip is None:
                assert "dhash_status=no_initialized_mip" in line and "fp_status=no_initialized_mip" in line, line
            else:
                assert "dhash=" in line and "fingerprint=v1:" + "ff0000ff"*16 + f" fp_mip={mip:02}" in line, line
print("filter: OK (reserved texture streaming, tile writes and shared mappings)")
for fixture, preferred in (("bc5-array-partial", 256), ("bc5-array", 256), ("bc5-reserved", 256),
                           ("bc5-alias", 256), ("bc5-unrelated-alias", 256),
                           ("bc5-late-top", 256), ("bc5-late-top", 4)):
    for lines in capture(fixture, preferred):
        bindings = [line for line in lines if "8x8 format=83 " in line]
        assert len(bindings) == 4, bindings
        for line in bindings:
            if fixture == "bc5-alias":
                assert "dhash_status=alias_barrier" in line and "fp_status=alias_barrier" in line, line
            elif fixture == "bc5-array-partial":
                assert "dhash_status=no_initialized_mip" in line and "fp_status=no_initialized_mip" in line, line
            elif fixture == "bc5-late-top" and preferred == 256:
                assert "dhash_status=write_after_draw" in line and "fp_status=write_after_draw" in line, line
            else:
                assert "dhash=" in line and "fingerprint=v1:" + "ff4000ffdf4000ff204000ff004000ff"*4 + " fp_mip=01" in line, line
print("filter: OK (same-list and cross-list texture writes and aliasing)")
EOF
	got=$(filter_picture restore "run = SnapshotInitialTextures
ps-t0 = ResourceFilterTex
ps-t[FilterTest] = ref ResourceFilterTex
run = RestoreInitialTextures
")
	if [ "$got" = "$base" ]; then
		echo "filter: OK (restore shows the game's texture)"
	else
		echo "filter: FAILED, restore: want [$base], got [$got]"; ok=0
	fi
}

for what in ${@:-test decay buffer-views refetch draw-batch fold move lowmip srv-type filter present shape-keys wic-cache rename rename-uav}; do
	case $what in
	test) run_test; run_null_ib ;;
	startup) run_test early-device; run_test concurrent-init ;;
	reshade)
		if [ ! -f "$RESHADE_DLL" ]; then
			echo "reshade: FAILED (RESHADE_DLL must name a ReShade64.dll)"; ok=0
		elif [ -e run/ReShade64.dll ] || [ -e run/ReShade64.asi ] || [ -e run/dxgi.dll ] || [ -e run/ReShade.ini ] || [ -e run/ReShade.log ]; then
			echo "reshade: FAILED (run already contains ReShade files)"; ok=0
		else
			run_reshade ReShade64.dll preload && run_reshade ReShade64.asi preload &&
				run_reshade ReShade64.asi preload concurrent-init && run_reshade ReShade64.asi postload &&
				run_reshade dxgi.dll
		fi ;;
	decay) run_decay ;;
	buffer-views) run_buffer_views; [ $? = 0 ] || ok=0 ;;
	refetch) run_refetch ;;
	draw-batch) run_draw_batch ;;
	fold) run_fold ;;
	move) run_move ;;
	lowmip) run_lowmip ;;
	filter) run_filter ;;
	present) run_present ;;
	shape-keys) python check_shape_keys.py run || ok=0 ;;
	wic-cache) python check_wic_cache.py run || ok=0 ;;
	present-gbv) run_present_gbv ;;
	present-fg) run_present_fg $what sum ;;
	present-fg-bb) run_present_fg $what bb ;;
	present-fg-var) run_present_fg $what var ;;
	blend-stream) run_blend_stream ;;
	game-targets) run_game_targets ;;
	outputs) python check_outputs.py run || ok=0 ;;
	bb-scope) run_bb_scope ;;
	side) run_side ;;
	rename) run_rename ;;
	rename-uav) run_rename_uav ;;
	ref) run_ref ;;
	root-uav) run_root_uav ;;
	srv-type) run_srv_type ;;
	dxil-iniparams|dxil-iniparams-no-srv|dxil-typed-srvs) run_dxil_red_channel_patch "$what" ;;
	dxil-cache) python check_dxil_cache.py run || ok=0 ;;
	dxil-legacy-atlas) run_legacy_atlas ;;
	dxil-legacy-cutout) run_legacy_cutout ;;
	dxil-material)
		run_material dxil || ok=0
		run_material || ok=0
		run_material dxbc-5.1 strip-dxbc-reflection || ok=0 ;;
	dxil-failures) run_dxil_failures ;;
	dxil-failed-group) run_dxil_failed_group ;;
	dxil-matched-group) run_dxil_matched_group ;;
	dxil-captured-shader) run_dxil_captured_shader ;;
	dxbc-converted-pipeline) run_dxbc_converted_pipeline ;;
	dxbc-patch-conversion) run_dxbc_patch_conversion ;;
	dxil-legacy) run_dxil_legacy ;;
	dxil-uav-blocked) run_dxil_uav_blocked ;;
	dxil-uav-replace-blocked) run_dxil_unsafe_replace_blocked "$what" dxil-uav-replace.ini 'patched shader has a writable UAV' ;;
	dxil-direct-heap-blocked) run_dxil_unsafe_replace_blocked "$what" dxil-direct-heap-replace.ini 'directly indexed DXIL descriptor heaps' ;;
	dxil-existing-uav-blocked) run_dxil_existing_uav_blocked ;;
	dxil-existing-space-uav-blocked) run_dxil_existing_space_uav_blocked ;;
	dxil-sampler) run_dxil_sampler '' ;;
	dxil-texture-sampler) run_dxil_sampler texture ;;
	dxil-texture-table) run_dxil_sampler table ;;
	dxil-texture-unbound) run_dxil_sampler unbound ;;
	dxil-sampler-states) run_dxil_sampler_states '' ;;
	dxil-sampler-switch) run_dxil_sampler_states switch ;;
	dxil-sampler-existing) run_dxil_sampler_existing ;;
	custom-sampler-restore) run_custom_sampler_restore ;;
	direct-heap) run_direct_heap ;;
	bundle) run_bundle ;;
	bundle-draws) run_bundle_draws ;;
	video) run_video ;;
	*) sed -n '2,/^[^#]/{ /^[^#]/!p; }' "$here/check.sh"; exit 1 ;;
	esac
done
[ $ok = 1 ] && echo "CHECK OK" || { echo "CHECK FAILED"; exit 1; }
