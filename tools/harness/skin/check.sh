#!/bin/bash
# check.sh: every mode of make_mod.py with the skin.exe arguments it is for,
# against what each has to show, then queuelife, queuegone, queuegone rtss and
# devicelife, in the run folder setup.sh makes. Exits with 1 when one fails.
cd "$(dirname "$0")" || exit 1
[ -x run/skin.exe ] || { echo "no run folder: run setup.sh first"; exit 1; }
ok=1

# mode|skin.exe arguments|the spots that have to be drawn, all others empty|the
# colour the mod's spots have to be, if any|number of frames, if not 60:
# square (the game's mesh), bar (the mod's, as in its file), low (the lower
# rows of the mod's bar), moved (the mod's, moved by its compute shader), second
# (the second game mesh)
cases="0||bar low
1||moved
2||bar low
3||square
4||square
5||bar low
6||bar low
7|second|bar low second
8|drawfirst|low
9|unhashed second second_at=10|bar low second
10|reuse_at=10|bar low
11|replace_at=10|bar low second
12||bar low
13||bar low|green
13|second place rs11|bar low second|green
13|noheap|bar low|green
13|noheap second place rs11|bar low second|green
14|bindings second rs11|bar low second|green
15|bindings second rs11|bar low second|green
16||bar low
17|rigid|bar low
18||square
19|rigid|bar low
20|rigid|rigid
21|unusedblend||
22||bar low
23||bar low
24|skinmotion|moved-second-bone||2
24|skinmotion|moved-second-bone
24|skinmotion|moved||59
24|skinmotion twopass|moved-second-bone||2
25|skinmotion|moved-second-bone
26|skinmotion|moved-second-bone
27||bar low
28|second|bar low second
29|second|bar low second
30|second|bar low second
31|second|bar low second
32|second|bar low second
33|second|bar low second
34|second|bar low second
35|second|bar low second
36|second uv|bar low second
37|second uv|square second
38|second sameib|bar low second
39|second|bar low second
40|second|bar low second
41|second|bar low second
42|second|bar low second
43|second|bar low second
44|second|bar low second
45|second|bar low second
46|second|bar low second
47|second uv|bar low second
48|second|moved second
49|second|bar low second
50|second|bar low second
51|second|bar low second
52|second uv|bar low second
53|second|bar low second
54|second|bar low second
55|second|moved second||22
55|second|moved second
56|second|bar low second||110
57|second|bar low second
58|second|bar low second
59|skinmotion second|moved||59
59|skinmotion second|moved-second-bone
76||moved||2
76|rootbones rs11|moved||2
77|skinmotion|moved-second-bone||2
77|skinmotion|moved||3
78|skinmotion|moved-second-bone||2
79||square||2
80|merged|moved||3
80|merged|moved-second-bone||4
81|uv|square||1
81|uv splitskin sharedweights|low second||8
81|uv rotate|low||3
81|uv rotate|low||4
81|uv drawfirst|low||8
81|uv place|square||8
81|unuseduv|square||3
81|discarduv|low||3
81|submituv|square||3
81|submituv|square||130
81|partialuv|square||3
81|conflictinguv|square||8
81||square||8
83|second splitskin|square||8
83|reuse_at=6|||5
83|reuse_at=6|square||8
84|second twopass|second||8
85|uv splitskin sharedweights|low second||8
86|second twopass|square second||8
87|second twopass rs11|second||8
88|uv second|moved second||8
88|second|bar low second||8
89|uv second|moved second||8
90|uv second|moved second||8
91|uv second|moved second||8
92|uv second|bar low second||8
93|uv second|square second||8
94|uv second|square second||8
95|uv second|square second||8"
# Mode 12 is a mod copying so0 where it had more vertices skinned than the
# game's buffer holds; the copy has to stay within that buffer.
# Mode 13's shaders read registers the game's root signature has nothing for:
# drawn with the game's they are orange, and magenta if what they read is wrong.
# With place the game's draws read a root constant buffer, which has to be set
# again after the root signature is changed for the mod's draw and back.
# With noheap the mod needs the first allocation in a side heap, and its
# bindings must be restored to a state with no view heap afterwards.
# Mode 8's draws do not check the index buffer, so the mod's ...IB section is
# not run: the game's draw gets the mod's skinned vertices but keeps its own
# indices, which reach the bar's lower rows only, as on D3D11.
# Mode 9's weights are copied from GPU buffers whose data has a hash, which a
# copy carries since the D3D12 shim follows them, so the square is the mod's;
# the second mesh, of as many vertices, must stay the game's.

spots() {
	# skin.exe output -> the names of the spots drawn
	sed -n 's/^ *\(.*[^ ]\) *DRAWN .*/\1/p' | sed 's/^game square$/square/; s/^mod bar where it is in its file$/bar/; s/^mod bar, its lower rows$/low/;
		s/^mod bar where its compute shader moves it$/moved/; s/^second game square$/second/; s/^mod bar moved by rigid bone$/rigid/; s/^\.\.\. with the game.s vertices: \(.*\) wrong$/\1-wrong/;
		s/^mod bar moved by its compute shader at the second bone position$/moved-second-bone/' |
		tr '\n' ' ' | sed 's/ $//'
}

colours() {
	# skin.exe output -> the colours of the mod's spots drawn
	sed -n 's/^ *mod bar.* DRAWN (\([0-9]*\),\([0-9]*\),\([0-9]*\))$/\1 \2 \3/p' |
		awk '{ print ($2 > 150 && $1 < 100 && $3 < 100) ? "green" : ($1 > 150 && $3 > 150 && $2 < 100) ? "magenta" : "other" }' |
		sort -u | tr '\n' ' ' | sed 's/ $//'
}

run_case() {
	local mode=$1 args=$2 want=$3 colour=$4 frames=${5:-60} out status got
	out=$(bash try.sh "$mode" "$frames" "$args" 2>&1); status=$?
	got=$(echo "$out" | spots)
	[ -n "$colour" ] && want="$want $colour" && got="$got $(echo "$out" | colours)"
	# A list of ours that failed to close removes the device when executed
	if [ $status = 0 ] && [ "$got" = "$want" ] && ! echo "$out" | grep -q "failed to close\|debug layer error\|debug layer corruption"; then
		echo "mode $mode${args:+ ($args)} [$frames frames]: OK ($got)"
	else
		echo "mode $mode${args:+ ($args)} [$frames frames]: FAILED (exit $status), expected [$want], got [$got]"
		echo "$out" | grep "FAILED\|\*\*\*" | head -3 | sed 's/^/  /'
		ok=0
	fi
}

if (cd run && ./skin.exe frames=2 nodll dump=original-skin-frame.bmp) >/dev/null; then
	for mode in 23 44; do
		if bash try.sh "$mode" 2 >/dev/null && cmp -s "run/mode$mode.bmp" run/original-skin-frame.bmp; then
			echo "mode $mode: original mesh while mod skinning is pending: OK"
		else
			echo "mode $mode: original mesh while mod skinning is pending: FAILED"
			ok=0
		fi
	done
else
	echo "original skinning reference frame: FAILED"
	ok=0
fi

if (cd run && ./skin.exe frames=2 nodll nonindexed dump=original-nonindexed-frame.bmp) >/dev/null &&
    bash try.sh 62 2 nonindexed >/dev/null && cmp -s run/mode62.bmp run/original-nonindexed-frame.bmp; then
	echo 'mode 62: original non-indexed draw while mod skinning is pending: OK'
else
	echo 'mode 62: original non-indexed draw while mod skinning is pending: FAILED'
	ok=0
fi
run_case 61 '' 'square rigid' '' 2
run_case 63 '' 'square rigid' '' 2
run_case 64 '' 'bar low' '' 2
run_case 62 'nonindexed' 'bar low' '' 3

while IFS='|' read -r mode args want colour frames; do
	run_case "$mode" "$args" "$want" "$colour" "$frames"
done <<< "$cases"

run_case 65 '' 'bar low' '' 6
run_case 65 'skinmotion' 'moved-second-bone' '' 14
run_case 65 'skinmotion' 'moved' '' 15
run_case 65 '' 'bar low' '' 301
dispatches=$(sed -n 's/^Frame .* and dispatched \([0-9]*\);.*/\1/p' run/dx12_report.txt)
if [ "$dispatches" != 3 ]; then
	echo "skin transform: FAILED (expected 3 dispatches, got ${dispatches:-none})"
	ok=0
fi

run_case 60 'second' 'bar low second' '' 20
run_case 60 'second second_shader_at=5' 'bar low' '' 7
run_case 60 'second second_shader_at=5' 'bar low' '' 20
report=run/dx12_report.txt
if [ "$(grep -ac '^Skinning: .* inferred candidates,' "$report")" = 1 ] &&
	grep -aExq $'Skinning: 129 inferred candidates, 514 output links, 66306 candidate-output combinations\r?' "$report" &&
	! grep -aq '^Skinning: inferred position ' "$report"; then
	echo 'skinning candidate collection: OK'
else
	echo 'skinning candidate collection: FAILED (expected one summary and no per-candidate lines)'
	ok=0
fi

rm -rf run/Mods/skin
for life in queuelife queuegone "queuegone rtss" devicelife; do
	out=$(cd run && ./skin.exe frames=30 $life 2>&1); status=$?
	# RTSS's queue that the swap chain presented on before it was made again
	replaced=1
	[ "$life" = "queuegone rtss" ] && ! grep -q "no swap chain presents on ID3D12CommandQueue" run/d3d11_log.txt && replaced=0
	if [ $status = 0 ] && [ $replaced = 1 ] && echo "$out" | grep -q "^frame"; then
		echo "$life: OK ($(echo "$out" | grep "^${life%% *}" | head -1))"
	else
		echo "$life: FAILED (exit $status)"; echo "$out" | grep "^${life%% *}\|FAILED" | head -3 | sed 's/^/  /'
		ok=0
	fi
done
python check_analysis.py || ok=0
(
	backup=$(mktemp run/d3dx.ini.XXXXXX) || exit 1
	cp run/d3dx.ini "$backup" || exit 1
	trap 'mv "$backup" run/d3dx.ini' EXIT
	python ../common/make_ini.py run/d3dx.ini System.check_foreground_window=0 Hunting.dx12_dump_hashes=1 \
		Rendering.dx12_debug_layer=1 Logging.log_level=info Logging.unbuffered=1 Rendering.auto_lod=1 || exit 1
	run_case 92 'uv second' 'bar low second' '' 8
	run_case 93 'uv second' 'bar low second' '' 8
	cmp run/mode92.bmp run/mode93.bmp || ok=0
	run_case 93 'uv second' 'bar low second' '' 125
	run_case 93 'second' 'square second' '' 8
	for mode in 94 95 96 97; do
		run_case "$mode" 'uv second' 'square second' '' 8
	done
	run_case 98 'uv second' 'bar low second' '' 8
	run_case 99 'uv second' 'square second' '' 8
	run_case 100 'uv reuse_at=6' 'bar low' '' 7
	run_case 100 'uv reuse_at=6 splitskin' 'bar low' '' 7
	run_case 100 'discarduv reuse_at=2' 'bar low' '' 3
	run_case 100 'uv reuse_at=6 splitskin overwrite_part' 'square' '' 7
	run_case 100 'uv reuse_at=6 skinqueue' 'bar low' '' 7
	run_case 100 'unuseduv reuse_at=6' 'square' '' 7
	run_case 100 'uv second' 'bar low second' '' 30
	run_case 101 'uv second' 'square second' '' 30
	run_case 102 'uv second' 'bar low second' '' 30
	run_case 103 'uv sparse_palette' 'bar low' '' 30
	run_case 104 'uv sparse_palette' 'square' '' 30
	[ "$ok" = 1 ]
) || ok=0
(
	set -e
	dir=$(mktemp -d bin/lod-XXXXXX)
	trap 'rm -rf -- "$dir"' EXIT
	bash setup.sh "$dir" "$PWD/run/d3d11.dll" Rendering.auto_lod=1
	rm "$dir/Mods/harness.ini"
	python ../common/make_lod.py "$dir" dx12 parts
	out=$(cd "$dir" && ./skin.exe lod_parts frames=12)
	[ "$(echo "$out" | grep -c 'DRAWN (64,191,0)')" = 3 ] || { echo "LOD parts failed: $out"; exit 1; }
	echo "LOD parts: OK"
	python ../common/make_lod.py "$dir" dx12
	out=$(cd "$dir" && ./skin.exe lod_compact frames=64)
	[ "$(echo "$out" | grep -c 'DRAWN (64,191,0)')" = 2 ] || { echo "Compact LOD failed: $out"; exit 1; }
	echo "LOD compact vertex streams: OK"
	python ../common/make_lod.py "$dir" dx12 direct shifted
	out=$(cd "$dir" && ./skin.exe lod_compact lod_shifted frames=64)
	[ "$(echo "$out" | grep -c 'DRAWN (64,191,0)')" = 2 ] || { echo "LOD slot selection failed: $out"; exit 1; }
	out=$(cd "$dir" && ./skin.exe lod_compact lod_shifted lod_instance frames=64)
	[ "$(echo "$out" | grep -c 'DRAWN (191,64,0)')" = 2 ] || { echo "LOD replaced per-instance input: $out"; exit 1; }
	echo "LOD vertex slot selection: OK"
	python ../common/make_lod.py "$dir" dx12 packed
	out=$(cd "$dir" && ./skin.exe lod_split frames=32)
	[ "$(echo "$out" | grep -c 'DRAWN (64,191,0)')" = 3 ] || { echo "Split LOD failed: $out"; exit 1; }
	echo "LOD split vertex streams: OK"
)
[ $? = 0 ] || ok=0
[ $ok = 1 ] && echo "CHECK OK" || { echo "CHECK FAILED"; exit 1; }
