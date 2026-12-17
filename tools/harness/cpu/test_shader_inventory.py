import tempfile
import unittest
from pathlib import Path

from shader_inventory import inventory


class ProviderSourceTests(unittest.TestCase):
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
