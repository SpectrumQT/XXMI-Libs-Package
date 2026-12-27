"""Compare guarded discards to draws that always pass or always fail."""
import argparse
from pathlib import Path

from check_transfer import RULE, render


TESTS = {
    "dot": ("dot(i.uv, i.uv) < LIMIT", r"dp2 .+\nlt .+\n"),
    "difference": ("scene[uint(i.uv.x * 3) & 3].x - i.uv.y < LIMIT",
                   r"add .+, -r\d\.\w, cb\d+\[r\d\.\w \+ 0\]\.x\nlt .+\n"),
    "maximum": ("and(eligible, below)",
                r"ge .+, cb0\[0\]\.x, l\(.+\)\nmax .+, cb0\[1\]\.y, cb0\[2\]\.z\nlt .+\nand .+\n"),
}


def selector(api, test, toggle, mask, bound):
    declarations = end = ""
    if test == "dot":
        end = r"(?<tail>ret)" if api == "vk" else ""
        tail = "${tail}" if end else ""
    else:
        declarations = "dcl_resource_texture2d (float,float,float,float) t61"
        tail = r"""ld_indexable(texture1d)(float,float,float,float) $flag.xyzw, l(172, 0), t120.xyzw\n
if_nz $flag.x\n
resinfo_indexable(texture2d)(float,float,float,float) $size.xyyy, l(0), t61.xyzw\n
add $sum.x, $size.x, $size.y\n
if_nz $sum.x\n
discard_z l(0)\n
endif\n
endif\n"""
    return fr"""[ResourceMask]
filename = tex_rgba.dds
[ShaderRegexMaterial]
shader_model = ps_5_0
w172 = {toggle}
x172 = {int(mask)}
ps-t61 = {"ref ResourceMask" if bound else "null"}
handling = skip
drawindexed = INDEX_COUNT, 0, 0
[ShaderRegexFilter]
shader_model = ps_4_0 ps_5_0
temps = flag size sum
[ShaderRegexFilter.InsertDeclarations]
dcl_resource_texture1d (float,float,float,float) t120
{declarations}
[ShaderRegexFilter.Pattern]
(?<head>dcl_temps \d+\n)(?<body>{TESTS[test][1]})(?<kill>discard_nz r\d+\.\w\n){end}
[ShaderRegexFilter.Pattern.Replace]
${{head}}${{body}}
ld_indexable(texture1d)(float,float,float,float) $flag.xyzw, l(172, 0), t120.xyzw\n
if_z $flag.w\n
${{kill}}endif\n
{tail}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dll", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--api", nargs="+", choices=("dxil", "vk"), default=("dxil", "vk"))
    parser.add_argument("--test", nargs="+", choices=TESTS, default=TESTS)
    args = parser.parse_args()
    root = args.output.resolve()
    root.mkdir()
    for api in args.api:
        for test in args.test:
            depth = test == "dot" and api == "vk"
            signature = "void ps(VSOut i)" if depth else "float4 ps(VSOut i) : SV_Target"
            color = "" if depth else "return float4(1, 0, 0, 1);"
            setup = ("bool eligible = scene[0].x >= -2; bool below = max(scene[1].y, scene[2].z) < LIMIT;"
                     if test == "maximum" else "")
            shaders = [f"#define LIMIT {limit}\n{signature} {{ {setup} if ({TESTS[test][0]}) discard; {color} }}\n"
                       for limit in (-10, 10)]
            references = [render(root, args.dll, api, "transfer", f"{test}-ref-{i}", "", shader, depth)
                          for i, shader in enumerate(shaders)]
            if references[0] == references[1]:
                raise AssertionError(f"{api}: {test} controls are indistinguishable")
            other = "maximum" if test == "difference" else "difference"
            unrelated = render(root, args.dll, api, "transfer", test + "-unrelated",
                               selector(api, other, 1, False, False), shaders[1], depth)
            if unrelated != references[1]:
                raise AssertionError(f"{api}: {test} selected an unrelated discard")
            if test == "difference":
                shifted = shaders[1].replace("uint(i.uv.x * 3) & 3", "1 + (uint(i.uv.x * 3) % 3)")
                for base in (0, 1):
                    rule = selector(api, test, 1, False, False).replace(r"\+ 0", rf"\+ {base}")
                    result = render(root, args.dll, api, "transfer", f"offset-{base}", rule, shifted)
                    if result != references[1 - base]:
                        raise AssertionError(f"{api}: wrong discard for indexed row base {base}")
            for original, shader in enumerate(shaders):
                for toggle in (0, 1):
                    for mask, bound in ([(False, False)] if test == "dot" else
                                        [(False, False), (False, True), (True, False), (True, True)]):
                        case = f"{test}-{original}-{toggle}-{int(mask)}-{int(bound)}"
                        result = render(root, args.dll, api, "transfer", case, selector(api, test, toggle, mask, bound),
                                        shader, depth)
                        if result != references[(original and not toggle) or (mask and bound)]:
                            raise AssertionError(f"{api}: wrong visibility for {case}")
            if test == "dot":
                combined = RULE.replace("COUNT", "1") + "\n" + selector(api, test, "$phase", False, False)
                for mode, expected in (("transfer", references[0]), ("transfer-uv", references[1])):
                    if render(root, args.dll, api, mode, "callback", combined, shaders[1], depth) != expected:
                        raise AssertionError(f"{api}: {mode} callback and pixel guard disagreed")
            print(f"{api}: {test} discard passed", flush=True)


if __name__ == "__main__":
    main()
