import tempfile
import unittest
from pathlib import Path

from shader_inventory import inventory


class ProviderSourceTests(unittest.TestCase):
    def test_match_only_rules_do_not_enter_replacement_probes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "passes.ini").write_text(r"""namespace = Passes
[ShaderRegexAll]
shader_model = vs_5_0
checktextureoverride = ib
[ShaderRegexLayout]
shader_model = vs_5_0
filter_index = 201
[ShaderRegexLayout.PatternCB]
dcl_constantbuffer CB2\[4096\], dynamicIndexed\n
[ShaderRegexTransfer]
shader_model = vs_4_0
run = CommandListBefore
post run = CommandListAfter
[ShaderRegexTransfer.Pattern]
dcl_temps\h+\d+\n
mul\h+r\d+.*\nret
""", encoding="utf-8")
            report = inventory([root], False)
            self.assertEqual(report["groups"], 0)
            rules = {entry["group"]: entry for entry in report["match_only"]}
            self.assertEqual(set(rules), {"shaderregexall", "shaderregexlayout", "shaderregextransfer"})
            self.assertEqual(rules["shaderregexall"]["patterns"], [])
            self.assertEqual(rules["shaderregexall"]["callbacks"], ["checktextureoverride"])
            self.assertEqual(rules["shaderregexlayout"]["patterns"], ["patterncb"])
            self.assertEqual(rules["shaderregexlayout"]["callbacks"], ["filter_index"])
            transfer = rules["shaderregextransfer"]
            self.assertEqual(transfer["callbacks"], ["post run", "run"])
            self.assertEqual(transfer["instruction_hints"], ["mul", "ret"])

    def test_vulkan_group_with_brackets_in_mod_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "Mods"
            folder = root / "[Pack] Surface"
            folder.mkdir(parents=True)
            (folder / "mod.ini").write_text(
                "[ShaderRegexLight]\nshader_model = ps_5_0\n[ShaderRegexLight.Pattern.Replace]\nmov o0.x, l(1.0)\\n\n",
                encoding="utf-8")
            group = r"ShaderRegex\Mods\[Pack] Surface\mod.ini\Light"
            (root.parent / "vk_report.txt").write_text(
                f"ShaderRegex: the pixel shader abc is patched by [{group}], [Other], as kept in the cache\n",
                encoding="utf-8")
            record, = inventory([root], False, runtime=root.parent)["replacements"]
            self.assertEqual(record["runtime"], {"vulkan": ["abc"]})

    def test_source_disambiguates_same_named_groups(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "Mods"
            root.mkdir()
            for name in ("provider", "layout"):
                (root / f"{name}.ini").write_text(
                    "namespace = Fabric\n[ShaderRegexTint]\nshader_model = ps_5_0\n"
                    "[ShaderRegexTint.Pattern.Replace]\nmov o0.x, l(1.0)\\n\n", encoding="utf-8")
            group = r"ShaderRegex\Fabric\Tint"
            log = root.parent / "d3d11_log.txt"
            log.write_text(f"ShaderPatchReject [{group}] selector\nShaderRegex: [{group}] source Mods\\layout.ini\n",
                           encoding="utf-8")
            (root.parent / "dx12_report.txt").write_text(f"DXIL projected [{group}] for abc\n", encoding="utf-8")
            (root.parent / "vk_report.txt").write_text(
                f"ShaderRegex: the pixel shader def is patched by [{group}]\n", encoding="utf-8")
            report = inventory([root], False, runtime=root.parent)
            self.assertEqual(report["groups"], 2)
            layout, provider = report["replacements"]
            self.assertEqual(layout["instructions"], {"mov": 1})
            self.assertEqual(layout["runtime"], {"section": group, "ir_rejections": ["selector"],
                                                 "dxil": ["abc"], "vulkan": ["def"]})
            self.assertEqual(provider["runtime"], {})
            with log.open("a", encoding="utf-8") as stream:
                stream.write(f"ShaderRegex: [{group}] source Mods\\provider.ini\n")
            for record in inventory([root], False, runtime=root.parent)["replacements"]:
                self.assertEqual(record["runtime"], {"ambiguous_namespace": True})
