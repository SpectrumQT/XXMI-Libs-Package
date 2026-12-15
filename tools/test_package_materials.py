import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from zipfile import ZipFile

from package_materials import package


class MaterialPackageTest(unittest.TestCase):
    def test_launcher_install(self):
        with TemporaryDirectory() as tmp:
            release = Path(tmp)
            dll = release / "d3d11.dll"
            dll.write_bytes(b"test runtime")
            package(release)
            manifest = json.loads((release / "material-profiles.json").read_bytes())
            self.assertEqual(manifest["schema"], 1)
            self.assertEqual(manifest["dllSha256"], hashlib.sha256(dll.read_bytes()).hexdigest())
            self.assertCountEqual([p["importer"] for p in manifest["profiles"]], ["EFMI", "WWMI", "ZZMI"])
            source = Path(__file__).resolve().parents[1] / "docs/ini-language-extensions/materials"
            for profile in manifest["profiles"]:
                game = profile["importer"]
                with self.subTest(game=game):
                    asset = release / profile["asset"]
                    self.assertEqual(asset.name, f"NativeMaterials-{game}.zip")
                    self.assertEqual(asset.stat().st_size, profile["size"])
                    self.assertEqual(hashlib.sha256(asset.read_bytes()).hexdigest(), profile["sha256"])
                    names = ["RabbitFXProfiles.ini", "TexturePolicy.ini", f"{game}.ini"]
                    expected = [f"NativeMaterials/{name}" for name in names]
                    self.assertCountEqual([entry["path"] for entry in profile["files"]], expected)
                    with ZipFile(asset) as archive:
                        self.assertCountEqual(archive.namelist(), expected)
                        for entry in profile["files"]:
                            data = archive.read(entry["path"])
                            self.assertEqual(len(data), entry["size"])
                            self.assertEqual(hashlib.sha256(data).hexdigest(), entry["sha256"])
                            self.assertEqual(data.decode(), (source / Path(entry["path"]).name).read_text(encoding="utf-8-sig"))
