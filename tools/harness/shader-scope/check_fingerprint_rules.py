"""Exercise the INI to original-shader callback path with DX11 WARP."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from fingerprint_cases import execute, fnv64, render


def main(harness, dll, features, corpus):
    manifest = json.loads((corpus / "cases.json").read_text())
    tokens = {}
    captures = {}
    for row in subprocess.check_output([features, corpus, "--measure"], text=True).splitlines():
        if "\t" in row:
            name, _, token, record = row.split("\t")
            tokens[name] = token
            captures[name] = record
    day = tokens["day.dxbc"]
    night = tokens["night.dxbc"]
    known = fnv64((corpus / "day.dxbc").read_bytes())
    strict = f"[FingerprintOverrideA]\nmatch_fingerprint = {day}\n"
    family = strict + f"match_mode = family\nmatch_fingerprint = {night}\nmatch_outputs = o1.xyzw o2.xyzw o3.xyzw\n"
    combined = f"""[Constants]
global $calls = 0
[ShaderOverrideExact]
hash = {known}
$calls = 1
[FingerprintOverrideZ]
hash = {known}
match_fingerprint = {day}
match_fingerprint = {day}
$calls = $calls + 1
{family}
if $calls == 2
    handling = skip
endif
"""
    with tempfile.TemporaryDirectory() as temp:
        shaders = Path(temp)
        execute(harness, ["compile", shaders], shaders)
        stages = ("hs", "ds", "gs")
        for stage in stages:
            shutil.copyfile(corpus / f"{stage}.dxbc", shaders / f"{stage}.bin")
        for api in ("dx11-patch", "dx12-patch"):
            for primary in stages:
                rule = f"[FingerprintOverridePatch]\nmatch_fingerprint = {tokens[primary + '.dxbc']}\n"
                for stage in stages:
                    if stage != primary:
                        rule += f"match_{stage}_fingerprint = {tokens[stage + '.dxbc']}\n"
                rule += "handling = skip\n"
                if render(harness, dll, shaders, rule, api)["black"] != 256:
                    raise RuntimeError(f"{api} missed {primary} with both companion stages")
                other = next(stage for stage in stages if stage != primary)
                mismatch = rule.replace(tokens[other + ".dxbc"], tokens[other + "-variant.dxbc"])
                pixels = render(harness, dll, shaders, mismatch, api)
                if pixels["red"] != 256:
                    raise RuntimeError(f"{api} {primary} mismatched {other} companion: {pixels}")
        for fmt in ("dxbc", "dxil"):
            shutil.copyfile(corpus / f"dispatch.{fmt}", shaders / "cb_cs.bin")
            token = tokens[f"dispatch.{fmt}"]
            fix = f"[FingerprintFixDispatch]\nmatch_fingerprint = {token}\nreplace_{fmt} = "
            for name, expected in (("dispatch-fix", "red"), ("dispatch-incompatible", "black")):
                binary = corpus / f"{name}.{fmt}"
                for api in ("dx12-dispatch", "dx12-dispatch-indirect"):
                    pixels = render(harness, dll, shaders, fix + binary.name + "\n", api, [binary])
                    if pixels[expected] != 256:
                        raise AssertionError(f"{api} {binary.name}: expected {expected}, got {pixels}")
            binary = corpus / f"dispatch-fix.{fmt}"
            skip = f"""[Constants]
global $index = 0
[FingerprintOverrideSkipDispatch]
match_fingerprint = {token}
$index = $index + 1
if $index == 3
    handling = skip
endif
"""
            pixels = render(harness, dll, shaders, skip + fix + binary.name + "\n", "dx12-dispatch-indirect", [binary])
            if pixels["black"] != 256:
                raise AssertionError(f"indirect skip {fmt}: {pixels}")
            for skip_indirect, expected in ((False, -1), (True, 702)):
                rule = f"""[Constants]
global $calls = 0
global $inherited = 0
[FingerprintOverrideRoot]
match_fingerprint = {token}
$calls = $calls + 1
if $calls == 2
    $inherited = cs-cb0->Uint(65 * 16 + 4)
    handling = skip
elif {int(skip_indirect)}
    handling = skip
endif
[ShaderOverrideDraw]
hash = {fnv64((shaders / "vs.bin").read_bytes())}
if $inherited == {expected}
    handling = skip
endif
"""
                pixels = render(harness, dll, shaders, rule, "dx12-cb-indirect")
                if pixels["black"] != 256:
                    raise AssertionError(f"indirect root CBV {fmt} {skip_indirect=}: {pixels}")
            for api, vertex, count in (("dx12-cb-warm", "vs.bin", 5), ("dx12-dispatch-indirect", "slices.bin", 4)):
                rule = f"""[Constants]
global $calls = 0
global $posts = 0
[FingerprintOverrideDispatch]
match_fingerprint = {token}
$calls = $calls + 1
post $posts = $posts + 1
[ShaderOverrideDraw]
hash = {fnv64((shaders / vertex).read_bytes())}
if $calls == {count} && $posts == {count}
    handling = skip
endif
"""
                if api == "dx12-dispatch-indirect":
                    rule += fix + binary.name + "\n"
                pixels = render(harness, dll, shaders, rule, api, [binary])
                if pixels["black"] != 256:
                    raise AssertionError(f"{api} compute callback {fmt}: {pixels}")
        shutil.copyfile(corpus / "day.dxbc", shaders / "ps.bin")
        shutil.copyfile(corpus / "stripped.dxbc", shaders / "stripped.dxbc")
        fix = strict.replace("OverrideA", "FixA") + "replace_dxbc = night.dxbc\n"
        gate = strict.replace("OverrideA", "RegexA") + """shader_model = ps_5_0
handling = skip
[FingerprintRegexA.Pattern]
dcl_output o1
"""
        skip = strict + "handling = skip"
        partner = skip + """
[ShaderRegexPartner]
shader_model = vs_5_0
if ps == 1
    handling = skip
endif
"""
        for api, rule, expected in (
            ("dx11-early", skip, "black"), ("dx12-early", skip, "black"),
            ("dx11-early", fix, "other"), ("dx12-early", fix, "other"),
            ("dx11-early", gate, "black"), ("dx11-collision", partner, "red"),
            ("dx11-collision", fix, "red"), ("dx11-collision", gate, "red"),
            ("dx11-collision-reload", gate, "red"),
        ):
            pixels = render(harness, dll, shaders, rule, api, [corpus / "night.dxbc"])
            if pixels[expected] != 256:
                raise AssertionError(f"{api} {rule.splitlines()[0]} expected {expected}, got {pixels}")
        for key, data in captures.items():
            (shaders / (key + ".sfc")).write_bytes(data.encode())
        tool = dll.with_name("ShaderFingerprintTool.exe")
        legacy = json.loads(captures["day.dxbc"])
        legacy["features"].pop("textures")
        (shaders / "legacy.sfc").write_text(json.dumps(legacy, separators=(",", ":")))
        command = [tool, "family", "legacy.ini", "--include", "legacy.sfc"]
        if subprocess.run(command, cwd=shaders, capture_output=True).returncode != 1:
            raise AssertionError("accepted a capture without texture access data")
        stages = ("cs", "gs", "hs", "ds")
        subprocess.run([tool, "family", "stages.ini", "--include",
                        *(f"{stage}.{fmt}.sfc" for stage in stages for fmt in ("dxbc", "dxil", "spirv")),
                        "--exclude", *(f"{stage}-variant.dxbc.sfc" for stage in stages)], cwd=shaders, check=True)
        include = ["day.dxbc.sfc", "night.dxbc.sfc", "day.spirv.sfc"]
        labels = ["--exclude", "discard.dxbc.sfc", "--review", "update.dxbc.sfc"]
        for filename, examples in (("first.ini", include), ("second.ini", [*reversed(include), include[1]])):
            result = subprocess.check_output([tool, "family", filename, "--include", *examples, *labels],
                                             cwd=shaders, text=True)
            if "review match" not in result:
                raise AssertionError(result)
        auto = (shaders / "first.ini").read_text()
        assert auto == (shaders / "second.ini").read_text()
        for output, excluded in (("first.ini", "partial.dxbc.sfc"), ("conflict.ini", "stripped.dxbc.sfc")):
            command = [tool, "family", output, "--include", *include, "--exclude", excluded]
            assert subprocess.run(command, cwd=shaders, capture_output=True).returncode == 1
        assert (shaders / "first.ini").read_text() == auto and not (shaders / "conflict.ini").exists()
        for name, rule, expected in (
            ("update", auto + "handling = skip", True),
            ("discard", auto + "handling = skip", False),
            ("day", auto.replace("family", "strict") + "handling = skip", False),
            ("stripped", strict + "handling = skip", True),
            ("update", strict + "handling = skip", False),
            ("update", family + "handling = skip", True),
            ("discard", family + "handling = skip", False),
            ("partial", family + "handling = skip", False),
            ("day", combined, True),
            ("day", strict + f"hash = {known}\nmatch_outputs = o0.xyz\nhandling = skip", False),
            ("day", strict + "match_unknown = 1\nhandling = skip", False),
            ("day", strict + "map_resource = t5\nhandling = skip", False),
            ("day", strict + "match_fingerprint = sfp1-00\nhandling = skip", False),
            ("day", strict + f"match_fingerprint = sfp2-{day[5:]}\nhash = {known}\nhandling = skip", False),
            ("day", strict.replace("sfp1-", "sfp2-") + f"hash = {known}\nhandling = skip", False),
            ("day", auto.replace("sff1-", "sff2-") + f"hash = {known}\nhandling = skip", False),
            ("day", strict + "match_resources = cb=1\nhandling = skip", False),
        ):
            shutil.copyfile(corpus / f"{name}.dxbc", shaders / "ps.bin")
            pixels = render(harness, dll, shaders, rule)
            wanted = (dict(red=0, green=0, black=256, other=0) if expected
                      else manifest["dx11"][name]["original"])
            if pixels != wanted:
                raise AssertionError(f"{name} expected {wanted}, got {pixels} for {rule}")
            print(name, "skip" if expected else "original")
        shutil.copyfile(corpus / "music.dxbc", shaders / "ps.bin")
        shifted = f"""[FingerprintOverrideShift]
match_fingerprint = {tokens['shifted.dxbc']}
map_resources = t5
pre ps-t5 = ref ps-t3
post ps-t5 = ref ps-t0
"""
        for fmt in ("dxbc", "dxil"):
            rule = shifted.replace(tokens["shifted.dxbc"], tokens[f"shifted.{fmt}"])
            if render(harness, dll, shaders, rule, "dx11-music")["green"] != 256:
                raise AssertionError(f"{fmt} reference t5 did not follow the sampled texture to t1")
        for texture, color in (("ffff00000000ffff", "green"), ("ffffffffffffffff", "red")):
            music = f"""[FilterOriginal]
match_dhash = {texture}
match_confidence = 1
match_format = R8G8B8A8_UNORM
[FingerprintOverrideMusic]
match_fingerprint = {tokens['music.dxbc']}
match_resources = texture=1 sampler=1 cb=1
pre ps-t[FilterOriginal] = ref ps-t3
post ps-t1 = ref ps-t0
"""
            actual = render(harness, dll, shaders, music, "dx11-music")
            if actual[color] != 256:
                raise AssertionError(f"expected {color} music texture, got {actual}")
            print("music", color, "restored")
        incompatible = []
        sampler = f"[FingerprintFixMusic]\nmatch_fingerprint = {tokens['music.dxbc']}\nreplace_dxbc = comparison.dxbc\n"
        if render(harness, dll, shaders, sampler, "dx11-music", [corpus / "comparison.dxbc"])["red"] != 256:
            incompatible.append("DX11 comparison sampler")
        shutil.copyfile(corpus / "load.dxbc", shaders / "ps.bin")
        for name, expected in (("linear-blue", "other"), ("uint-load", "red"), ("flat-blue", "red")):
            fix = f"[FingerprintFixLoad]\nmatch_fingerprint = {tokens['load.dxbc']}\nreplace_dxbc = {name}.dxbc\n"
            pixels = render(harness, dll, shaders, fix, "dx11-music", [corpus / f"{name}.dxbc"])
            if pixels[expected] != 256:
                raise AssertionError(f"DX11 {name} expected {expected}, got {pixels}")
        for fmt in ("dxbc", "dxil"):
            shutil.copyfile(corpus / f"triangle.{fmt}", shaders / "vs.bin")
            for api in (["dx11", "dx12-warm"] if fmt == "dxbc" else ["dx12-warm"]):
                shutil.copyfile(corpus / f"day.{fmt}", shaders / "ps.bin")
                for primary, stage, other, skip in (("day", "vs", "triangle", True),
                                                     ("day", "vs", "prop", False),
                                                     ("triangle", "ps", "day", True),
                                                     ("triangle", "ps", "discard", False)):
                    rule = (f"[FingerprintOverridePair]\nmatch_fingerprint = {tokens[primary + '.' + fmt]}\n"
                            f"match_{stage}_fingerprint = {tokens[other + '.' + fmt]}\nhandling = skip")
                    pixels = render(harness, dll, shaders, rule, api)
                    if pixels["black" if skip else "red"] != 256:
                        raise AssertionError(f"{api} {fmt} {primary} with {other} got {pixels}")
                shutil.copyfile(corpus / f"discard.{fmt}", shaders / "ps.bin")
                early = (f"[FingerprintFixEarly]\nmatch_fingerprint = {tokens['discard.' + fmt]}\n"
                         f"replace_{fmt} = early.{fmt}\n")
                if render(harness, dll, shaders, early, api, [corpus / f"early.{fmt}"]) != manifest["dx11"]["discard"]["original"]:
                    incompatible.append(f"{api} {fmt} early depth")
                shutil.copyfile(corpus / f"early.{fmt}", shaders / "ps.bin")
                skip = f"[FingerprintOverrideEarly]\nmatch_fingerprint = {tokens['discard.' + fmt]}\nhandling = skip\n"
                if render(harness, dll, shaders, skip, api)["other"] != 128:
                    incompatible.append(f"{api} {fmt} early depth override")
                shutil.copyfile(corpus / f"update.{fmt}", shaders / "ps.bin")
                fix = f"[FingerprintFixMap]\nmatch_mode = family\nmatch_fingerprint = {tokens['day.' + fmt]}\n"
                binary = fix + f"replace_{fmt} = night.{fmt}\n"
                conflict = binary + fix.replace("FixMap", "FixOther") + f"replace_{fmt} = day.{fmt}\n"
                exact = binary.replace("FixMap", "FixExact") + f"hash = {fnv64((corpus / ('update.' + fmt)).read_bytes())}\n"
                strict_fix = binary.replace("FixMap", "FixStrict").replace("family", "strict").replace(
                    tokens["day." + fmt], tokens["update." + fmt])
                files = [corpus / f"{name}.{fmt}" for name in ("night", "partial", "day", "music")]
                for rule, replaced in ((binary, True), (conflict, False), (conflict + exact, True),
                                       (conflict + strict_fix, True), (binary.replace("night", "partial"), False),
                                       (binary.replace("night", "music"), False), (binary.replace("night", "absent"), False)):
                    pixels = render(harness, dll, shaders, rule, api, files)
                    if pixels != manifest["dx11"]["night" if replaced else "update"]["original"]:
                        raise AssertionError(f"{api} {fmt} replacement={replaced} got {pixels}")
                if api == "dx11":
                    initial = shaders / "replace.dxbc"
                    changed = shaders / "next.dxbc"
                    shutil.copyfile(corpus / "night.dxbc", initial)
                    shutil.copyfile(corpus / "discard.dxbc", changed)
                    for replacements, name, fixes in (([initial, changed], "discard", False),
                                                      ([initial], "update", False), ([initial], "update", True)):
                        pixels = render(harness, dll, shaders, binary.replace("night", "replace"), "dx11-reload",
                                        replacements, reload_fixes=fixes)
                        if pixels != manifest["dx11"][name]["original"]:
                            raise AssertionError(f"after reload expected {name}, got {pixels}")
                print(api, fmt, "whole shader replacement, conflicts, layout and missing file passed")
            for name, skip in (("update", True), ("discard", False)):
                shutil.copyfile(corpus / f"{name}.{fmt}", shaders / "ps.bin")
                pixels = render(harness, dll, shaders, family + "handling = skip", "dx12-warm")
                if (pixels["black"] == 256) != skip:
                    raise AssertionError(f"dx12 {fmt} {name} got {pixels}")
                print("dx12", fmt, name, pixels)
        if incompatible:
            raise AssertionError(f"accepted incompatible replacements: {incompatible}")
        shutil.copyfile(corpus / "day.dxil", shaders / "ps.bin")
        for textures, color in ((0, "green"), (1, "red")):
            projection = fr"""[ShaderRegexMap]
shader_model = ps_5_0
dx12_match_render_targets = >=1
dx12_projection = mov r4.xyz, r8.xyzx
[ShaderRegexMap.DxilPattern]
define void @mapPS\(\)
[FingerprintRegexColor]
shader_model = ps_5_0
match_fingerprint = {tokens['day.dxil']}
match_resources = texture={textures}
[FingerprintRegexColor.Pattern]
(?<normal>mov r\d+\.xyz, r\d+\.xyzx\n)ret\n
[FingerprintRegexColor.Pattern.Replace]
${{normal}}mov o0.xyzw, l(0.000000, 1.000000, 0.000000, 1.000000)\n
ret\n
"""
            pixels = render(harness, dll, shaders, projection, "dx12-warm")
            if pixels[color] != 256:
                raise AssertionError(f"DXIL projection texture={textures} expected {color}, got {pixels}")
        for reference, pattern, skip in (("day", "storeOutput", True), ("discard", "storeOutput", False), ("day", "discard", False)):
            regex = fr"""[FingerprintRegexSkip]
shader_model = ps_6_0
match_fingerprint = {tokens[reference + '.dxil']}
handling = skip
[FingerprintRegexSkip.DxilPattern]
@dx\.op\.{pattern}
"""
            pixels = render(harness, dll, shaders, regex, "dx12-warm")
            if (pixels["black"] == 256) != skip:
                raise AssertionError(f"DXIL regex {reference} {pattern} {pixels}")


if __name__ == "__main__":
    main(*(Path(arg).resolve() for arg in sys.argv[1:]))
