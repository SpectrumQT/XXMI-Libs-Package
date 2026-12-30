#!/bin/bash
# check.sh [tests] [game-targets] [blend] [material] [rounding] [postdraw] [fg] [upload] [lowmip] [filter] [bind2] [resetsets] [submits] [queues] [video] [native] [native-draw] [native-present] [native-overlay] [native-fg]: the checks of the Vulkan side, in the
# run folder setup.sh makes (default: all). Exits with 1 when one fails.
#   tests  every case/tests/test_*.ini and bench_*.ini drawn with the DLL of run
#          and with that of ref (setup.sh ref <older d3d11.dll>): the pixels
#          and the checksum of the picture have to be the same
#   lod  check Blend replacement, topology changes, palette maps and cache recovery
#   game-targets  condition the mesh override on the active framebuffer
#   blend  check custom blend factors, game state restoration and patched shaders
#   material a displaced texture is classified, replaced and restored across command lists
#   rounding the conditional triangle must match test_plain only when the
#          final frame switches to upward rounding with unchanged draw inputs.
#   postdraw replaces a skipped draw from a post command list. The picture,
#          including a following game draw (--tail), must match test_plain.
#          If a post draw fails after a valid pre draw, the picture must match
#          a run without the DLL.
#   fg     the fg_*.ini with 1 and 5 generated presents, also on an overlay thread
#          and with a frame drawn by 6 submissions, and both with an overlay
#          of 3 draws, more than one submission of the frame has, also with
#          only the last submission signalling a semaphore: the triangle of
#          the mod has to be there at the end, which a corner pixel unlike
#          that of a run without the DLL tells
#   upload test_plain with the indices copied from a staging buffer into
#          memory that is not mapped (no --pool), as a game does without
#          resizable BAR, also with --upload late, unmapped and discard: the
#          pixels have to be those of --pool; with --upload fill, srcfill and
#          lastfill those of a run without the DLL, as the indices the mod is
#          for are gone
#   lowmip lowmip_texhash with the texture copied from the second level of one
#          with two (--lowmip), whose hash the ini has, also 2x1 from 4x1
#          (--wide): with
#          track_texture_updates = 1 and match_lower_mip_textures = 1 the
#          pixels have to be those of test_texhash, which matches the texture
#          itself; with either at 0 those of the texture not replaced
#   filter filter_restore (snapshot, ps-t0 and a ps-t[Filter] line, restore)
#          and filter_identity (@FilterTest) have to show the game's texture
#          as filter_base does; filter_leak, which binds the mod's texture,
#          has to differ from it
#   bind2  test_plain with --tail (a draw of 3 indices after the one the mod
#          replaces, which has to find the game's buffers bound again),
#          the mesh bound with vkCmdBindVertexBuffers2EXT (--vb2) and also
#          vkCmdBindIndexBuffer2KHR (--bind2): the pixels have to be those of
#          vkCmdBindVertexBuffers and vkCmdBindIndexBuffer. Needs Vulkan
#          1.3, VK_EXT_extended_dynamic_state and VK_KHR_maintenance5, and
#          fails naming what the device lacks
#   resetsets test_texture and test_cb_ranges, whose mods read the texture
#          and the buffers of the game's descriptor sets, with the descriptor
#          pool reset and its sets allocated and written again every frame,
#          with 64 more (--reset-sets 64): the pixels have to be those of sets
#          allocated once and unlike those of a run without the DLL
#   submits test_gpuvb, a mesh from a vertex buffer a compute shader of the mod
#          wrote, drawn by 2 submissions that are both recorded before the
#          first is submitted (--record-ahead): the pixels have to be those of
#          2 submissions recorded one after the other and unlike those of a
#          run without the DLL, and the second submission has to be counted as
#          reading a copy handed to the D3D12 device before it (not on the
#          native backend, which has no such copies). How often it had to
#          wait for that copy depends on the GPU and is only printed.
#   queues test_texture must retain the current frame's colour when a second
#          graphics queue submits unrelated work via vkQueueSubmit or vkQueueSubmit2.
#          Native Vulkan readback must work after a later render signal or
#          when the display queue relays the render signal.
#          Presenting the previous image on that queue must also complete
#          while the next render is waiting for that presentation.
#   native-present  [Present] back-buffer draws, dependent clears, resize and native frame counts
#   native-overlay  the overlay's notice drawn on the native backend has to
#          cover the same pixels as on the D3D12 one
#   native-fg  native_present on the native backend with presents of frame
#          generation (--generated, also from an overlay thread drawing 3
#          times, and with Reflex markers): $frames and FRAME_NUMBER have to
#          go up once per frame of the game, and the last picture has to be
#          that of a run without generated presents
#   native-draw  mod render targets and repeated UAV-only draws on both backends
#   native resource creation, copies, clears and staging reads in [Constants],
#          checked against the expected values on both shim backends
#   video  filter_leak with its texture a type = Video one (../video/case/frames.mp4,
#          frame_number clock without loop) has to show what a DDS of the colour
#          of the video's last frame shows, and that has to differ from the
#          picture of a DDS of the first frame's colour
here="$(cd "$(dirname "$0")" && pwd)"
# CHECK_DIR names another run folder, such as one setup.sh made with
# Rendering.vk_backend=d3d12
cd "$here/${CHECK_DIR:-run}" 2>/dev/null || { echo "no ${CHECK_DIR:-run} folder: run setup.sh first"; exit 1; }
ok=1

# tests keeps the DLL of run as d3d11.dll.new while ref's is in place. A check
# stopped then gets it back at its exit or, killed outright, at the next start;
# else the next one would compare ref with itself.
restore_dll() {
	[ ! -f d3d11.dll.new ] || mv -f d3d11.dll.new d3d11.dll
}
restore_dll || { echo "cannot put d3d11.dll.new back as d3d11.dll"; exit 1; }
trap restore_dll EXIT
trap 'exit 1' INT TERM HUP

harness() {
	./harness.exe --frames "${CHECK_FRAMES:-60}" --min-seconds "${CHECK_SECONDS:-0.5}" "$@"
}

picture() {
	# the lines of a run that tell its picture, and its exit code
	local out status
	out=$(harness "$@" 2>&1); status=$?
	echo "$out" | grep "^middle\|^corner\|^picture checksum\|^FAILED" | tr '\n' ' '
	echo "exit $status"
}

run_tests() {
	[ -f ../ref/d3d11.dll ] || { echo "tests: FAILED, no ref folder: setup.sh ref <older d3d11.dll>"; ok=0; return; }
	mv d3d11.dll d3d11.dll.new || { echo "tests: FAILED, cannot set the DLL of run aside"; ok=0; return; }
	local ini name want got args
	for ini in ../case/tests/test_*.ini ../case/tests/bench_*.ini; do
		[ -f "$ini" ] || { echo "tests: FAILED, no test inis in case/tests"; ok=0; break; }
		name=$(basename "$ini" .ini)
		args=(--pool)
		if [[ "$name" = test_srv_ranges || "$name" = test_srv_retained ]]; then
			args+=(--bonetick --frames 100 --min-seconds 0)
		elif [[ "$name" = test_texwrite ]]; then
			# The compute shader must keep writing the texture as its descriptor heap recycles.
			args+=(--draws 64)
		elif [[ "$name" = test_cb_copy ]]; then
			# Switch UAVs across recording batches while earlier draws retain their copied constants.
			args+=(--draws 64)
		fi
		cp "$ini" Mods/test.ini
		cp ../ref/d3d11.dll d3d11.dll || { echo "tests: FAILED, cannot put the DLL of ref in place"; ok=0; break; }
		want=$(picture "${args[@]}")
		if [ -f "../case/tests/$name.want" ] && ! echo "$want" | grep -Eqf "../case/tests/$name.want"; then
			echo "FAILED $name: reference does not match $name.want: $want"
			ok=0
		fi
		cp d3d11.dll.new d3d11.dll || { echo "tests: FAILED, cannot put the DLL of run back"; ok=0; break; }
		if [[ "$name" = test_cb_copy ]]; then
			# Keep both writes in one batch without later draws covering a stale read.
			got=$(picture --pool --draws 1)
			if [ "$got" != "$want" ]; then
				echo "DIFF  $name single draw: ref [$want] new [$got]"
				ok=0
			fi
		fi
		got=$(picture "${args[@]}")
		if [ "$want" = "$got" ] && echo "$got" | grep -q "^middle.*checksum.*exit 0$" &&! echo "$got" | grep -q FAILED; then
			echo "same  $name: $got"
		else
			echo "DIFF  $name: ref [$want] new [$got]"
			ok=0
		fi
	done
	restore_dll || { echo "tests: FAILED, cannot put d3d11.dll.new back as d3d11.dll"; ok=0; }
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_game_targets() {
	local plain=../case/tests/test_plain.ini want got original missing queried
	cp "$plain" Mods/test.ini || return 1
	want=$(picture --pool)
	original=$(picture --pool --nodll)
	sed 's/^if \$enable_mods$/if dll_game_targets \&\& !dll_game_texture_copy \&\& o0 !== null \&\& o0->Width > 0 \&\& o1 === null/' "$plain" >Mods/test.ini || return 1
	got=$(picture --pool)
	queried=$(picture --pool --occlusion)
	sed 's/^if \$enable_mods$/if o0 === null/' "$plain" >Mods/test.ini || return 1
	missing=$(picture --pool)
	cp ../case/tests/test_texture.ini Mods/test.ini || return 1
	if [ "$got" = "$want" ] && [ "$queried" = "$want" ] && [ "$missing" = "$original" ] && [ "$want" != "$original" ] &&
		echo "$got" | grep -q "^middle.*checksum.*exit 0$" &&
		echo "$missing" | grep -q "^middle.*checksum.*exit 0$"; then
		echo "same  game-targets: $got"
	else
		echo "DIFF  game-targets: populated [$got] during query [$queried] expected [$want], missing [$missing] expected [$original]"
		return 1
	fi
}

run_material() {
	local want got
	cp ../case/tests/test_plain.ini Mods/test.ini || return 1
	want=$(picture --pool)
	cp ../case/tests/material.ini Mods/test.ini || return 1
	got=$(picture --pool)
	cp ../case/tests/test_texture.ini Mods/test.ini || return 1
	if [ "$got" = "$want" ] && echo "$got" | grep -q "^middle.*checksum.*exit 0$"; then
		echo "same  material: $got"
	else
		echo "DIFF  material: want [$want] got [$got]"
		return 1
	fi
}

run_rounding() {
	local want nearest upward
	local args=(--pool --frames 15 --min-seconds 0)
	cp ../case/tests/test_plain.ini Mods/test.ini || return 1
	want=$(picture "${args[@]}")
	cp ../case/tests/rounding.ini Mods/test.ini || return 1
	nearest=$(picture "${args[@]}")
	upward=$(picture "${args[@]}" --round-up-last)
	cp ../case/tests/test_texture.ini Mods/test.ini || return 1
	if [ "$upward" = "$want" ] && [ "$nearest" != "$want" ] &&
		echo "$upward" | grep -q "^middle.*checksum.*exit 0$" &&
		echo "$nearest" | grep -q "^middle.*checksum.*exit 0$"; then
		echo "same  rounding: $upward"
	else
		echo "DIFF  rounding: want [$want] nearest [$nearest] upward [$upward]"
		return 1
	fi
}

run_postdraw() {
	local want got original
	cp ../case/tests/test_plain.ini Mods/test.ini || { ok=0; return; }
	want=$(picture --pool --tail)
	original=$(picture --pool --tail --nodll)
	cp ../case/tests/post_draw.ini Mods/test.ini || { ok=0; return; }
	got=$(picture --pool --tail)
	if [ "$want" = "$got" ] && [ "$got" != "$original" ] && echo "$got" | grep -q "^middle.*exit 0$"; then
		echo "same  postdraw: $got"
	else
		echo "DIFF  postdraw: want [$want] got [$got] without the DLL [$original]"
		ok=0
	fi
	cp ../case/tests/post_draw_fallback.ini Mods/test.ini || { ok=0; return; }
	got=$(picture --pool --tail)
	if [ "$got" = "$original" ] && echo "$got" | grep -q "^middle.*exit 0$"; then
		echo "same  postdraw fallback: $got"
	else
		echo "DIFF  postdraw fallback: want original [$original] got [$got]"
		ok=0
	fi
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_fg() {
	local ini name variant background got out status
	background=$(harness --pool --generated 1 --nodll 2>&1) && background=$(echo "$background" | sed -n 's/^corner: //p') || background=
	[ -n "$background" ] || { echo "fg: FAILED, no picture without the DLL"; ok=0; return; }
	for ini in ../case/tests/fg_*.ini; do
		name=$(basename "$ini" .ini)
		cp "$ini" Mods/test.ini
		for variant in 1 5 "5 --overlay" "1 --submits 6" "5 --submits 6" "5 --overlay --overlay-draws 3 --submits 6" \
			"5 --overlay --overlay-draws 3 --submits 6 --unsignalled-parts"; do
			out=$(harness --pool --generated $variant 2>&1); status=$?
			got=$(echo "$out" | sed -n 's/^corner: //p')
			if [ $status = 0 ] && [ -n "$got" ] && [ "$got" != "$background" ]; then
				echo "kept  $name (--generated $variant): corner $got"
			else
				echo "LOST  $name (--generated $variant): exit $status, corner ${got:-not reported}, without the DLL $background"
				ok=0
			fi
		done
	done
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_upload() {
	local want got how pooled
	cp ../case/tests/test_plain.ini Mods/test.ini
	pooled=$(picture --pool | sed 's/picture checksum [0-9a-f]* //')
	for how in plain late unmapped discard fill srcfill lastfill; do
		local args=()
		[ $how = plain ] || args=(--upload $how)
		if [ $how = fill ] || [ $how = srcfill ] || [ $how = lastfill ]; then
			want=$(picture "${args[@]}" --nodll | sed 's/picture checksum [0-9a-f]* //')
		else
			want=$pooled
		fi
		got=$(picture "${args[@]}" | sed 's/picture checksum [0-9a-f]* //')
		if [ "$want" = "$got" ] && echo "$got" | grep -q "^middle.*exit 0$"; then
			echo "same  upload $how: $got"
		else
			echo "DIFF  upload $how: want [$want] got [$got]"
			ok=0
		fi
	done
	cp ../case/tests/test_texture.ini Mods/test.ini
}

lowmip_at() {
	# the picture of lowmip_texhash with track_texture_updates = $1 and
	# match_lower_mip_textures = $2, with the further harness arguments
	local track=$1 match=$2
	shift 2
	cp d3dx.ini d3dx.ini.keep
	sed -i "s/^track_texture_updates *=.*/track_texture_updates = $track/; s/^match_lower_mip_textures *=.*/match_lower_mip_textures = $match/" d3dx.ini
	picture --pool --lowmip "$@" | sed 's/picture checksum [0-9a-f]* //'
	mv d3dx.ini.keep d3dx.ini
}

run_lowmip() {
	local replaced kept got want settings shape
	grep -q "^match_lower_mip_textures *=" d3dx.ini || { echo "lowmip: FAILED, d3dx.ini has no match_lower_mip_textures: run setup.sh again"; ok=0; return; }
	cp ../case/tests/test_texhash.ini Mods/test.ini
	replaced=$(picture --pool | sed 's/picture checksum [0-9a-f]* //')
	for shape in "" --wide; do
		cp ../case/tests/test_texhash.ini Mods/test.ini
		# Its hash is that of the texture of a run without --lowmip
		kept=$(picture --pool --lowmip $shape | sed 's/picture checksum [0-9a-f]* //')
		cp ../case/tests/lowmip_texhash.ini Mods/test.ini
		if [ "$replaced" = "$kept" ] || ! echo "$replaced" | grep -q "^middle.*exit 0$"; then
			echo "lowmip$shape: FAILED, no difference to tell: replaced [$replaced] kept [$kept]"; ok=0
			continue
		fi
		for settings in "1 1 replaced" "1 0 kept" "0 1 kept"; do
			set -- $settings
			got=$(lowmip_at $1 $2 $shape)
			[ $3 = replaced ] && want=$replaced || want=$kept
			if [ "$got" = "$want" ]; then
				echo "same  lowmip$shape track_texture_updates=$1 match_lower_mip_textures=$2: $3"
			else
				echo "DIFF  lowmip$shape track_texture_updates=$1 match_lower_mip_textures=$2: want $3 [$want], got [$got]"
				ok=0
			fi
		done
	done
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_filter() {
	local base leak got name
	cp ../case/tests/filter_base.ini Mods/test.ini
	base=$(picture --pool)
	cp ../case/tests/filter_leak.ini Mods/test.ini
	leak=$(picture --pool)
	if [ "$base" = "$leak" ] || ! echo "$base" | grep -q "^middle.*exit 0$"; then
		echo "filter: FAILED, no difference to tell: base [$base] leak [$leak]"; ok=0
	else
		sed -e 's/match_dhash = 1042084108210420/match_dhash = ffffffffffffffff/' \
		    -e 's/^    ps-t0 = ResourceTex$/    if ps-t0->HammingDistance(FilterTest) == 0\n        ps-t[FilterTest] = ref ResourceTex\n    endif/' \
		    ../case/tests/filter_leak.ini > Mods/test.ini
		got=$(picture --pool)
		if [ "$got" = "$leak" ]; then
			echo "filter: OK (matched the white game texture)"
		else
			echo "filter: FAILED, white texture: want [$leak], got [$got]"; ok=0
		fi
		cp d3dx.ini d3dx.ini.dhash || { ok=0; return; }
		sed -i '/^\[Rendering\]/a dhash_allow_rehash = 1' d3dx.ini
		for fixture in bc5-tiles bc5-mip bc7-mip bc5-refresh bc5-discard bc5-inline bc5-submit2 bc5-khr-instance bc5-block-copy bc5-mip-order; do
			[ "$fixture" = bc5-mip-order ] && sed -i '/^\[Rendering\]/a dhash_mip_size = 4' d3dx.ini
			local digest=3c3c3c3c3c3c3c3c
			[ "$fixture" = bc7-mip ] && digest=000700010000ffff
			case "$fixture" in bc5-tiles|bc5-refresh|bc5-inline) digest=000000000000ffff ;; esac
			sed -e "s/match_dhash = 1042084108210420/match_dhash = $digest/" \
			    -e 's/^    ps-t0 = ResourceTex$/    if ps-t0->HammingDistance(FilterTest) == 0\n        ps-t[FilterTest] = ref ResourceTex\n    endif/' \
			    ../case/tests/filter_leak.ini > Mods/test.ini
			got=$(picture --pool "--$fixture")
			cp ../case/tests/filter_base.ini Mods/test.ini
			local original=$(picture --pool "--$fixture")
			if [ "$got" = "$leak" ] && [ "$original" != "$leak" ]; then
				echo "filter: OK ($fixture)"
			else
				echo "filter: FAILED, $fixture original [$original], want [$leak], got [$got]"; ok=0
			fi
		done
		sed 's/^    ps-t0 = ResourceTex$/    if ps-t0->HammingDistance(FilterTest) == -1\n        ps-t0 = ResourceTex\n    endif/' \
			../case/tests/filter_leak.ini > Mods/test.ini
		for fixture in bc5-discard-mip bc5-partial bc5-stage; do
			got=$(picture --pool "--$fixture")
			if [ "$got" = "$leak" ]; then
				echo "filter: OK ($fixture has unknown distance)"
			else
				echo "filter: FAILED, $fixture: want [$leak], got [$got]"; ok=0
			fi
		done
		for fixture in bc6h-mip bc5-mip bc7-mip bc5-refresh bc5-submit2 bc5-block-copy bc5-mip-order; do
			local format=''
			local fp=$(printf 'ff4000ffdf4000ff204000ff004000ff%.0s' {1..4})
			case "$fixture" in
				bc6h-mip) fp=$(printf '000000ff%.0s' {1..16}); format='\nmatch_format = BC6H_UF16' ;;
				bc7-mip) fp=$(printf '370d04fe%.0s' {1..16}) ;;
				bc5-refresh) fp=$(printf '000000ff%.0s' {1..16}) ;;
			esac
			sed -e "s/match_dhash = 1042084108210420/match_fingerprint = v1:$fp$format/" \
			    -e 's/^    ps-t0 = ResourceTex$/    if ps-t0->FingerprintDistance(FilterTest) == 0\n        ps-t[FilterTest] = ref ResourceTex\n    endif/' \
			    ../case/tests/filter_leak.ini > Mods/test.ini
			got=$(picture --pool "--$fixture")
			if [ "$got" = "$leak" ]; then
				echo "filter: OK (v1 $fixture)"
			else
				echo "filter: FAILED, v1 $fixture want [$leak], got [$got]"; ok=0
			fi
		done
		fp=$(printf '000000ff%.0s' {1..16})
		# The command buffer rewrites the mip before every draw after frame 20.
		# Neither the first image nor the last completed image can identify it.
		sed -e "s/match_dhash = 1042084108210420/match_fingerprint = v1:$fp/" \
		    -e 's/^    ps-t0 = ResourceTex$/    if ps-t0->FingerprintDistance(FilterTest) == -1\n        ps-t0 = ResourceTex\n    endif/' \
		    ../case/tests/filter_leak.ini > Mods/test.ini
		got=$(picture --pool --bc5-inline)
		if [ "$got" = "$leak" ]; then
			echo "filter: OK (v1 unavailable during inline writes)"
		else
			echo "filter: FAILED, v1 inline writes want [$leak], got [$got]"; ok=0
		fi
		mv d3dx.ini.dhash d3dx.ini
		for name in filter_restore filter_identity; do
			cp ../case/tests/$name.ini Mods/test.ini
			got=$(picture --pool)
			if [ "$got" = "$base" ]; then
				echo "same  $name: the game's texture"
			else
				echo "DIFF  $name: want [$base], got [$got]"
				ok=0
			fi
		done
		python -I - <<'EOF' || ok=0
from pathlib import Path
import shutil
import subprocess
import tempfile

def capture(root, fixture, expected):
    for pattern in ("harness.exe", "*.dll", "*.spv"):
        for file in Path.cwd().glob(pattern):
            shutil.copyfile(file, root / file.name)
    (root / "d3dx.ini").write_text("""[Loader]
target = harness.exe
[System]
check_foreground_window = 0
[Rendering]
analyse_fingerprints = 1
[Hunting]
hunting = 1
analyse_frame = NO_VK_F24
""")
    subprocess.run([root / "harness.exe", "--pool", fixture, "--submits", "2", "--record-ahead",
                    "--frames", "30", "--min-seconds", "0"],
                   cwd=root, check=True, timeout=60)
    assert any(log.read_text().count(expected) == 2 for log in root.glob("FrameAnalysis/FrameAnalysis-*/log.txt")), expected
    print("filter: OK (frame analysis of", fixture, "view)")

with tempfile.TemporaryDirectory() as directory:
    capture(Path(directory), "--bc5-mip", "ps-t0 format=83 fingerprint=v1:" + "ff4000ffdf4000ff204000ff004000ff"*4 + " fp_mip=01")
with tempfile.TemporaryDirectory() as directory:
    capture(Path(directory), "--bc6h-mip", "ps-t0 format=95 fingerprint=v1:" + "000000ff"*16 + " fp_mip=01")
EOF
	fi
	cp ../case/tests/test_texture.ini Mods/test.ini
}

video_ini() {
	# video_ini <lines>: filter_leak.ini with those lines in [ResourceTex]
	python -I - ../case/tests/filter_leak.ini Mods/test.ini "$1" <<'EOF'
import sys
source, target, body = sys.argv[1:]
text = open(source, encoding="utf-8").read()
old = "[ResourceTex]\nfilename = tex_rgba.dds\n"
assert old in text
open(target, "w", encoding="utf-8").write(text.replace(old, "[ResourceTex]\n" + body))
EOF
}

run_video() {
	local video last first
	if ! cp ../../video/case/frames.mp4 Mods/ || ! python -I ../../dx12/check_video.py dds Mods; then
		echo "video: FAILED, the files could not be made"; ok=0; return
	fi
	video_ini $'type = Video\nfilename = frames.mp4\nclock = frame_number\nloop = 0\nsync = 1\ncolor_space = Linear\n' && video=$(picture --pool)
	video_ini $'filename = video-last.dds\n' && last=$(picture --pool)
	video_ini $'filename = video-first.dds\n' && first=$(picture --pool)
	rm -f Mods/frames.mp4 Mods/video-last.dds Mods/video-first.dds
	if [ "$last" = "$first" ] || ! echo "$last" | grep -q "^middle.*exit 0$"; then
		echo "video: FAILED, no difference to tell: last [$last] first [$first]"; ok=0
	elif [ "$video" = "$last" ]; then
		echo "same  video: the last frame's colour"
	else
		echo "DIFF  video: want [$last], got [$video]"; ok=0
	fi
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_bind2() {
	local want got how
	cp ../case/tests/test_plain.ini Mods/test.ini
	want=$(picture --tail)
	for how in --vb2 --bind2; do
		got=$(picture --tail $how)
		if echo "$got" | grep -q "FAILED the device lacks"; then
			echo "bind2: FAILED, $(echo "$got" | grep -o "the device lacks [^ ]*")"
			ok=0
			break
		elif [ "$want" = "$got" ] && echo "$got" | grep -q "^middle.*exit 0$"; then
			echo "same  bind2 $how: $got"
		else
			echo "DIFF  bind2 $how: want [$want] got [$got]"
			ok=0
		fi
	done
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_resetsets() {
	local name background want got
	for name in test_texture test_cb_ranges; do
		cp ../case/tests/$name.ini Mods/test.ini
		background=$(picture --nodll)
		want=$(picture)
		got=$(picture --reset-sets 64)
		if [ "$want" = "$got" ] && [ "$got" != "$background" ] && echo "$got" | grep -q "^middle.*exit 0$"; then
			echo "same  resetsets $name --reset-sets 64: $got"
		else
			echo "DIFF  resetsets $name --reset-sets 64: want [$want] got [$got] without the DLL [$background]"
			ok=0
		fi
	done
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_submits() {
	local background want got counts after waited
	cp ../case/tests/test_gpuvb.ini Mods/test.ini
	# The counts are logged every 300 frames
	background=$(CHECK_FRAMES=310 picture --pool --submits 2 --nodll)
	want=$(CHECK_FRAMES=310 picture --pool --submits 2)
	got=$(CHECK_FRAMES=310 picture --pool --submits 2 --record-ahead)
	counts=$(sed -n 's/.*D3D12 device before them: \([0-9]*\), \([0-9]*\) of them waited.*/\1 \2/p' d3d11_log.txt |
		awk '{a += $1; w += $2} END {print a + 0, w + 0}')
	after=${counts% *}
	waited=${counts#* }
	# The native backend hands no copies to a D3D12 device: its commands go
	# to the game's queue ahead of the submission that reads them
	grep -q "created on the native Vulkan shim" d3d11_log.txt && after=native
	if [ "$want" = "$got" ] && [ "$got" != "$background" ] && echo "$got" | grep -q "^middle.*exit 0$" \
	    && { [ "$after" = native ] || [ "$after" -gt 0 ]; }; then
		if [ "$after" = native ]; then
			echo "same  submits --record-ahead: $got, native backend"
		else
			echo "same  submits --record-ahead: $got, read earlier copies $after times, waited for them $waited times"
		fi
	else
		echo "DIFF  submits --record-ahead: want [$want] got [$got] without the DLL [$background], read earlier copies $after times"
		ok=0
	fi
	cp ../case/tests/test_texture.ini Mods/test.ini
}

run_queues() {
	local want got variant background dir readback
	cp ../case/tests/test_texture.ini Mods/test.ini || return 1
	want=$(picture --pool --frames 32 --min-seconds 0)
	background=$(picture --pool --frames 32 --min-seconds 0 --nodll)
	if [[ "$want" != middle:*"exit 0" || "$background" != middle:*"exit 0" || "$want" = "$background" ]]; then
		echo "queues: invalid reference [$want] without the DLL [$background]"
		return 1
	fi
	bash "$here/setup.sh" "${CHECK_DIR:-run}/queue-present" "$PWD/d3d11.dll" Rendering.vk_backend=native Logging.log_level=debug || return 1
	for variant in --aux-queue --aux-queue2 --split-present --extra-signal --relay-signal; do
		dir=.
		if [[ "$variant" != --aux-queue* ]]; then
			dir=queue-present
			cp ../case/tests/test_texture.ini "$dir/Mods/test.ini" || return 1
		fi
		if [ "$variant" = --extra-signal ] || [ "$variant" = --relay-signal ]; then
			# CustomShaderFill writes 1 to the first component. The final draw
			# needs the preceding present to read it back after the extra signal.
			cat >> "$dir/Mods/test.ini" <<'INI'

$enable_mods = 2

[Present]
if $enable_mods == 2
    $enable_mods = 0
    store = $enable_mods, ResourceConfigRW, 0
endif
INI
		elif [ "$variant" = --split-present ]; then
			# Only the delayed present follows two renders without a reset.
			cat >> "$dir/Mods/test.ini" <<'INI'

$enable_mods = $enable_mods - 1

[Present]
if $enable_mods == 0
    preset = PresetRead
endif
$enable_mods = 1
post $enable_mods = $enable_mods * 2

[PresetRead]
run = CommandListRead

[CommandListRead]
local $sample = -1
store = $sample, ResourceConfigRW, 0
local $check_readback = $sample
INI
		fi
		got=$(cd "$dir" && picture --pool --frames 32 --min-seconds 0 "$variant")
		if [ "$variant" = --split-present ]; then
			readback=$(awk '/^3DMigoto .*local \$check_readback =/ { sample=1; next }
				sample && /^3DMigoto += / { print $3 + 0; sample=0 }' "$dir/d3d11_log.txt")
			if [ "$readback" != 1 ]; then
				echo "DIFF queues $variant: expected one preset readback of 1, got [$readback]"
				ok=0
				continue
			fi
		fi
		if [ "$want" != "$got" ]; then
			echo "DIFF queues $variant: want [$want] got [$got]"
			ok=0
		else
			echo "same queues $variant: $got"
		fi
	done
}

run_native() {
	local fixture=${1:-resources} group=resource-check backend dir got
	[ "$fixture" = draw ] && group=draw-check
	for backend in d3d12 native; do
		dir="$here/run/$group/$backend"
		bash "$here/setup.sh" "run/$group/$backend" "$here/run/d3d11.dll" Rendering.vk_backend="$backend" Logging.log_level=debug || return 1
		if [ "$fixture" = draw ]; then
			cp "$here/case/tests/test_crossib.ini" "$dir/Mods/test.ini" || return 1
			got=$(cd "$dir" && picture --pool --extra-target)
			if [[ "$got" != *"exit 0" ]] || ! grep -Eqf "$here/case/tests/test_crossib.want" <<<"$got"; then
				echo "DIFF crossib $backend: $got"
				return 1
			fi
			echo "same crossib $backend: $got"
			cp "$here"/case/tests/native_draw_*.hlsl "$dir/Mods/" || return 1
		else
			cp "$here/case/tests/native_read.hlsl" "$dir/Mods/" || return 1
			mkdir "$dir/Mods/셰이더" || return 1
			cp "$here/case/tests/native_write.hlsl" "$dir/Mods/셰이더/write.hlsli" || return 1
			printf '%s\n' '#include \' ' "write.hlsli"' > "$dir/Mods/셰이더/native_write.hlsl" || return 1
			echo '#error Included write.hlsli from the working directory' > "$dir/write.hlsli" || return 1
			python - "$dir/Mods" <<'PY' || return 1
from pathlib import Path
import struct
import sys

mods = Path(sys.argv[1])
texture = mods / "tex_rgba.dds"
rgba = texture.read_bytes()
header = list(struct.unpack_from("<31I", rgba, 4))
height, pitch = header[2], header[4]
header[1] = (header[1] & ~0x20000) | 0x800000  # DDSD_DEPTH, one mip
header[5], header[6] = 4, 1
header[26], header[27] = 0x1008, 0x200000  # DDSCAPS_COMPLEX | TEXTURE, DDSCAPS2_VOLUME
pixels = rgba[128:128 + height * pitch]
(mods / "native_volume.dds").write_bytes(b"DDS " + struct.pack("<31I", *header) + pixels * header[5])
# The fixture has identical colours at every level. Distinguish mip 0 from the sampled mip 1.
texture.write_bytes(rgba[:128] + bytes(len(pixels)) + rgba[128 + len(pixels):])
PY
		fi
		cp "$here/case/tests/native_$fixture.ini" "$dir/Mods/test.ini" || return 1
		: > "$dir/d3d11_log.txt" || return 1
		(cd "$dir" && timeout 115 ./harness.exe --pool --frames 2 --min-seconds 0) || return 1
		python - "$dir/d3d11_log.txt" "$backend" "$dir/values.txt" "$fixture" <<'PY' || return 1
import re
import sys
from pathlib import Path

path, backend, output, fixture = sys.argv[1:]
log = Path(path).read_text(errors="replace")
expected = dict(typed=2.5, structured=6.5, rw_typed=7.5, rw_structured=8.5,
                gpu_copy=2.5, cpu_round_trip=2.5, clear_uint=12.0, clear_float=13.5,
                pair_x=11, pair_y=29, pixel=14, cb_first=10, cb_second=32,
                dds=1, clamp=1, bound=23, unbound=0, typed_as_structured=36, file_buffer=3)
if fixture == "draw":
    expected = dict(top=7, bottom=1, left=7, right=8, sum=14, near=7, far=7, empty_scissor=1,
                    texture_cb=12, linked=19, clockwise=7, counterclockwise=1, gs_source=1, gs_offset=7)
d3d_host = "created on the D3D11 shim" in log
native_host = "created on the native Vulkan shim" in log
if (d3d_host, native_host) != (backend == "d3d12", backend == "native"):
    sys.exit(f"{backend}: incorrect shim host")
skip_gs = (fixture == "draw" and backend == "native" and
           re.search(r"^\[VK\] Native shim features: .*geometryShader 0/0$", log, re.M))
if skip_gs:
    print("Skipping GS readbacks: geometryShader unsupported")
    del expected["gs_source"], expected["gs_offset"]
found = {}
lines = log.splitlines()
for i, line in enumerate(lines):
    assignment = re.fullmatch(r"3DMigoto\s+\[Constants\] \$check_(\w+) = \$value", line)
    if assignment:
        name = assignment[1]
        if skip_gs and name in ("gs_source", "gs_offset"):
            continue
        # The next line of 3DMigoto: other threads log in between
        after = next((l for l in lines[i + 1:] if l.startswith("3DMigoto")), "")
        value = re.fullmatch(r"3DMigoto\s+= ([+-]?[0-9]+\.[0-9]+)", after)
        if not value or name not in expected or float(value[1]) != expected[name]:
            sys.exit(f"{backend}: $check_{name} expected {expected.get(name)}, logged {after!r}")
        found[name] = float(value[1])
if found.keys() != expected.keys():
    sys.exit(f"{backend}: missing assignments {sorted(expected.keys() - found.keys())}")
for command, operation in [("clear = resourcerwtexture", "clearing UAV (float)"),
                           ("resourcetexturecopy = copy resourcedds", "performing full copy"),
                           ("clear = resourcecolortarget", "clearing RTV"),
                           ("clear = resourcedepthtarget", "clearing DSV")]:
    if fixture == "resources" and not re.search(r"^3DMigoto\s+\[Constants\] " + command + r"[^\n]*\n(?:(?!^3DMigoto\s+\[Constants\]).)*?^3DMigoto\s+" +
                     re.escape(operation), log, re.M | re.S):
        sys.exit(f"{backend}: {command} did not reach {operation}")
values = "".join(f"$check_{name} = {found[name]:.6f}\n" for name in expected)
print(backend, values, sep="\n", end="")
Path(output).write_text(values)
PY
	done
	if [ "$fixture" = draw ] && grep -Eq 'Native shim features: .*geometryShader 0/0[[:space:]]*$' "$here/run/$group/native/d3d11_log.txt"; then
		grep -v '^\$check_gs_' "$here/run/$group/d3d12/values.txt" | cmp - "$here/run/$group/native/values.txt"
	else
		cmp "$here/run/$group/d3d12/values.txt" "$here/run/$group/native/values.txt"
	fi
}

run_native_present() {
	local backend dir mode resize
	for backend in d3d12 native; do
		dir="$here/run/present-check/$backend"
		bash "$here/setup.sh" "run/present-check/$backend" "$here/run/d3d11.dll" Rendering.vk_backend="$backend" \
			Logging.log_level=debug System.config_initialization_delay=-1 || return 1
		cp "$here/case/tests/native_present.ini" "$dir/Mods/test.ini" || return 1
		cp "$here"/case/tests/native_present_*.hlsl "$dir/Mods/" || return 1
		for mode in normal resize; do
			resize=()
			[ "$mode" = resize ] && resize=(--resize 80)
			(cd "$dir" && timeout 115 ./harness.exe --pool --rotate --frames 160 --min-seconds 0 "${resize[@]}" > "$mode.out" 2>&1) || return 1
			cp "$dir/d3d11_log.txt" "$dir/$mode.log" || return 1
			python "$here/check_present.py" "$dir" "$backend" "$mode" || return 1
		done
	done
	for mode in normal resize; do
		cmp "$here/run/present-check/d3d12/$mode.values" "$here/run/present-check/native/$mode.values" || return 1
	done
}

run_native_overlay() {
	local backend dir
	for backend in d3d12 native; do
		dir="$here/run/overlay-check/$backend"
		bash "$here/setup.sh" "run/overlay-check/$backend" "$here/run/d3d11.dll" Rendering.vk_backend="$backend" \
			Logging.log_level=debug Logging.show_warnings=1 System.config_initialization_delay=-1 || return 1
		cp "$here/case/tests/native_overlay.ini" "$dir/Mods/test.ini" || return 1
		cp "$here/case/tests/native_overlay_count.hlsl" "$dir/Mods/" || return 1
		(cd "$dir" && timeout 115 ./harness.exe --pool --frames 8 --min-seconds 0 > overlay.out 2>&1) || return 1
		python - "$dir/d3d11_log.txt" "$backend" "$dir/overlay.values" <<'PY' || return 1
import re
import sys
from pathlib import Path

path, backend, output = sys.argv[1:]
log = Path(path).read_text(errors="replace")
if ("created on the native Vulkan shim" in log) != (backend == "native"):
    sys.exit(f"{backend}: incorrect shim host")
names = ("shade", "ink", "top", "bottom", "left")
values = {}
for name in names:
    found = re.findall(rf"^3DMigoto\s+\[Present\] \$check_{name} = [^\n]*\n(?:(?!3DMigoto)[^\n]*\n)*3DMigoto\s+= ([-\d.]+)$", log, re.M)
    if not found:
        sys.exit(f"{backend}: no value of $check_{name}")
    values[name] = float(found[-1])
if values["shade"] < 100 or values["ink"] < 100:
    sys.exit(f"{backend}: no notice drawn: {values}")
text = "".join(f"$check_{name} = {values[name]:g}\n" for name in names)
print(backend, text, sep="\n", end="")
Path(output).write_text(text)
PY
	done
	cmp "$here/run/overlay-check/d3d12/overlay.values" "$here/run/overlay-check/native/overlay.values"
}

run_native_fg() {
	local dir="$here/run/fg-check" variant want got
	bash "$here/setup.sh" "run/fg-check" "$here/run/d3d11.dll" Rendering.vk_backend=native \
		Logging.log_level=debug System.config_initialization_delay=-1 || return 1
	cp "$here/case/tests/native_present.ini" "$dir/Mods/test.ini" || return 1
	cp "$here"/case/tests/native_present_*.hlsl "$dir/Mods/" || return 1
	# FIFO stalls can exceed the idle interval used to classify repeated presents.
	local args=(--pool --immediate --frames 40 --min-seconds 0)
	want=$(cd "$dir" && timeout 115 ./harness.exe "${args[@]}" 2>&1 | sed -n 's/^corner: //p')
	[ -n "$want" ] || { echo "native-fg: no picture without generated presents"; return 1; }
	for variant in "1" "3" "3 --overlay --overlay-draws 3 --submits 6" "1 --markers" "3 --overlay --overlay-draws 3 --submits 6 --markers"; do
		(cd "$dir" && timeout 115 ./harness.exe "${args[@]}" --generated $variant > fg.out 2>&1) || {
			echo "native-fg (--generated $variant): harness failed"; tail -3 "$dir/fg.out"; return 1; }
		got=$(sed -n 's/^corner: //p' "$dir/fg.out")
		python - "$dir/d3d11_log.txt" "$dir/fg.out" "$variant" <<'PY' || return 1
import re
import sys
from pathlib import Path

log, out, variant = Path(sys.argv[1]).read_text(errors="replace"), Path(sys.argv[2]).read_text(errors="replace"), sys.argv[3]
frames = int(re.search(r"^frames: (\d+)$", out, re.M)[1])
if ("--markers" in variant) != ("Frame boundaries from Reflex latency markers of the Vulkan device" in log):
    sys.exit(f"native-fg (--generated {variant}): marker boundaries not as expected")
for name, first in (("frames", 1), ("frame_number", 0)):
    values = [int(float(v)) for v in re.findall(
        rf"^3DMigoto\s+\[Present\] \$check_{name} = [^\n]*\n(?:(?!3DMigoto)[^\n]*\n)*3DMigoto\s+= ([-\d.]+)$", log, re.M)]
    collapsed = [v for i, v in enumerate(values) if i == 0 or v != values[i - 1]]
    if collapsed != list(range(first, first + frames)):
        sys.exit(f"native-fg (--generated {variant}): ${name} went {collapsed[:12]}... over {frames} frames")
# Every present runs [Present], the generated ones again for their frame; with
# markers the boundary pass runs it as well, from the second frame on, as the
# first marker comes before the first present makes the shim.
presents = frames * (int(variant.split()[0]) + 1)
runs = presents + (frames - 1 if "--markers" in variant else 0)
if len(values) != runs:
    sys.exit(f"native-fg (--generated {variant}): {len(values)} [Present] runs, expected {runs}")
print(f"native-fg (--generated {variant}): {frames} frames, {len(values)} [Present] runs")
PY
		[ "$got" = "$want" ] || { echo "native-fg (--generated $variant): corner $got, without generated presents $want"; return 1; }
	done
}

run_lod() (
	set -eu
	local dir
	dir=$(mktemp -d "$here/bin/lod-XXXXXX")
	trap 'rm -rf -- "$dir"' EXIT
	bash "$here/setup.sh" "$dir" "$PWD/d3d11.dll" Rendering.auto_lod=1
	cp "$here/case/tests/lod_texture.ini" "$dir/Mods/test.ini"
	mkdir "$dir/Mods/material"
	cp "$dir/Mods/tex_rgba.dds" "$dir/Mods/material/"
	local result
	result=$(cd "$dir" && ./harness.exe --pool --d3d11-late --frames 12 --min-seconds 0)
	echo "$result" | grep -q '^middle: 64 127 96 255' || { echo "LOD texture slot failed: $result"; exit 1; }
	echo 'LOD texture slot: OK'
	python "$here/../common/make_lod.py" "$dir" vk automatic
	result=$(cd "$dir" && ./harness.exe --lod-automatic --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD0 discovery failed: $result"; exit 1; }
	echo 'LOD0 discovery: OK'
	python "$here/../common/make_lod.py" "$dir" vk sparse
	result=$(cd "$dir" && ./harness.exe --lod-automatic --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "Sparse palette failed: $result"; exit 1; }
	echo 'LOD sparse palette: OK'
	python "$here/../common/make_lod.py" "$dir" vk
	cd "$dir"
	result=$(./harness.exe --lod --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD replacement failed: $result"; exit 1; }
	echo 'LOD replacement: OK'
	result=$(./harness.exe --lod-once --frames 24)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Unverified LOD transition: $result"; exit 1; }
	result=$(./harness.exe --lod-transition --frames 32)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD transition failed: $result"; exit 1; }
	result=$(./harness.exe --lod-once --frames 24)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD restart failed: $result"; exit 1; }
	local records=(ShaderCache/Shaders/v2/Observations/LOD/*.bin)
	[ -f "${records[0]}" ] || exit 1
	printf 'truncated' > "${records[0]}"
	result=$(./harness.exe --lod-once --frames 24)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Invalid LOD cache accepted: $result"; exit 1; }
	echo 'LOD cache: OK'
	result=$(./harness.exe --lod-transition --tail --frames 32)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "LOD overlap failed: $result"; exit 1; }
	echo 'LOD transition and overlap: OK'
	result=$(./harness.exe --lod-reversed --frames 32)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Reversed LOD face accepted: $result"; exit 1; }
	result=$(./harness.exe --lod-compact --lod-once --frames 32)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Premature compact LOD: $result"; exit 1; }
	result=$(./harness.exe --lod-compact --frames 64)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "Compact LOD failed: $result"; exit 1; }
	result=$(./harness.exe --lod-compact --lod-once --frames 64)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "Compact LOD restart failed: $result"; exit 1; }
	result=$(./harness.exe --lod-mismatch --frames 64)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Incompatible LOD accepted: $result"; exit 1; }
	echo 'LOD compact vertex streams: OK'
	python "$here/../common/make_lod.py" . vk poses
	result=$(./harness.exe --lod --frames 24)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD pose mapping failed: $result"; exit 1; }
	for invalid in diverged ambiguous; do
		python "$here/../common/make_lod.py" . vk "$invalid"
		result=$(./harness.exe --lod --frames 24)
		echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Invalid pose mapping ($invalid): $result"; exit 1; }
	done
	echo 'LOD pose mapping: OK'
	python "$here/../common/make_lod.py" . vk missing
	result=$(./harness.exe --lod --frames 16)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Incomplete bone map accepted: $result"; exit 1; }
	python "$here/../common/make_lod.py" . vk parts
	result=$(./harness.exe --lod-parts --frames 32)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD parts failed: $result"; exit 1; }
	result=$(./harness.exe --lod-transition --frames 32)
	echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Partial LOD parts accepted: $result"; exit 1; }
	echo 'LOD bones and parts: OK'
	python "$here/../common/make_lod.py" . vk remap shifted
	result=$(./harness.exe --lod-compact --lod-shifted --frames 64)
	echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD slot selection failed: $result"; exit 1; }
	echo 'LOD vertex slot selection: OK'
	python "$here/../common/make_lod.py" . vk chain
	for mesh in shared compact; do
		local args=(--lod-chain)
		if [ "$mesh" = compact ]; then args+=(--lod-compact); fi
		result=$(./harness.exe "${args[@]}" --frames 24)
		echo "$result" | grep -q '^middle: 0 64 191 0' || { echo "Counted a repeated level as a second trip ($mesh): $result"; exit 1; }
		for frames in 60 8 12; do
			result=$(./harness.exe "${args[@]}" --frames "$frames")
			echo "$result" | grep -q '^middle: 0 191 64 0' || { echo "LOD chain failed ($mesh, $frames frames): $result"; exit 1; }
		done
	done
	echo 'LOD multi-level transitions and restart: OK'
	python "$here/../common/make_lod.py" "$dir" vk packed
	result=$(./harness.exe --lod-packed --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 255' || { echo "Packed component not replaced: $result"; exit 1; }
	result=$(./harness.exe --lod-packed --lod-once --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 255' || { echo "Packed restart failed: $result"; exit 1; }
	result=$(./harness.exe --lod-split --lod-once --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 255' || { echo "Split stream restart failed: $result"; exit 1; }
	python - "$here/../common" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
from lod_cache import read_mappings, crc32c

path, = Path('ShaderCache/Shaders/v2/Observations/LOD').glob('*-00000005-*.bin')
level, = read_mappings(path)['levels']
end = -42 * 2
data = Path('Mods/streams.buf').read_bytes()
geometry = data[end - 40 * (16 + 8 + 12):end]
if (level['backend'] != 'vulkan' or level['source']['count'] != level['target']['count']
        or level['source_streams']['geometry'] != f'{crc32c(data[:1600]):08x}'
        or level['evidence'] != {'source_points': 40, 'target_points': 40, 'exclusive': 40, 'matching_weights': 40}
        or level['target_streams'] != {'geometry': f'{crc32c(geometry):08x}', 'vertices': 40}):
    sys.exit(f'Invalid packed component report: {level}')
PY
	for invalid in rival changed_source; do
		python "$here/../common/make_lod.py" "$dir" vk "$invalid"
		result=$(./harness.exe --lod-packed --frames 16)
		echo "$result" | grep -q '^middle: 0 64 191 255' || { echo "Stale component accepted ($invalid): $result"; exit 1; }
		python "$here/../common/make_lod.py" "$dir" vk packed
		result=$(./harness.exe --lod-split --lod-once --frames 10)
		echo "$result" | grep -q '^middle: 0 64 191 255' || { echo "Revoked component restored ($invalid): $result"; exit 1; }
		result=$(./harness.exe --lod-packed --frames 16)
		echo "$result" | grep -q '^middle: 0 191 64 255' || { echo "Component relearning failed ($invalid): $result"; exit 1; }
	done
	echo 'LOD component revocation and relearning: OK'
	python "$here/../common/make_lod.py" "$dir" vk unrelated
	result=$(./harness.exe --lod-packed --frames 10)
	echo "$result" | grep -q '^middle: 0 64 191 255' || { echo "Unrelated UVs accepted: $result"; exit 1; }
	python "$here/../common/make_lod.py" "$dir" vk uniform
	result=$(./harness.exe --lod-uniform --frames 10)
	echo "$result" | grep -q '^middle: 0 191 64 255' || { echo "Same-stride LOD failed: $result"; exit 1; }
	echo 'LOD packed components: OK'
)

for what in ${@:-tests game-targets blend material rounding postdraw fg upload lowmip filter bind2 resetsets submits queues native native-draw native-present native-overlay native-fg lod}; do
	case $what in
	tests) run_tests ;;
	game-targets) run_game_targets || ok=0 ;;
	blend) python -I ../check_blend.py || ok=0 ;;
	material) run_material || ok=0 ;;
	rounding) run_rounding || ok=0 ;;
	postdraw) run_postdraw ;;
	fg) run_fg ;;
	upload) run_upload ;;
	lowmip) run_lowmip ;;
	filter) run_filter ;;
	bind2) run_bind2 ;;
	resetsets) run_resetsets ;;
	submits) run_submits ;;
	queues) run_queues || ok=0 ;;
	video) run_video ;;
	native) run_native || ok=0 ;;
	native-draw) run_native draw || ok=0 ;;
	native-present) run_native_present || ok=0 ;;
	native-overlay) run_native_overlay || ok=0 ;;
	native-fg) run_native_fg || ok=0 ;;
	lod) run_lod; [ $? = 0 ] || ok=0 ;;
	*) sed -n '2,20p' "$0"; exit 1 ;;
	esac
done
[ $ok = 1 ] && echo "CHECK OK" || { echo "CHECK FAILED"; exit 1; }
