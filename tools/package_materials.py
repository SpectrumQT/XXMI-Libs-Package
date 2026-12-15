"""Build the optional material profile assets next to the staged runtime."""
import hashlib
import json
from pathlib import Path
import sys
from zipfile import ZipFile, ZipInfo


def digest(data):
    return hashlib.sha256(data).hexdigest()


def package(directory):
    source = Path(__file__).resolve().parents[1] / "docs/ini-language-extensions/materials"
    profiles = []
    importers = json.loads(Path(__file__).with_name("material-importers.json").read_bytes())
    for importer in importers:
        if not importer.isascii() or not importer.isalnum() or not importer.isupper():
            raise ValueError(f"Invalid importer: {importer}")
        asset = directory / f"NativeMaterials-{importer}.zip"
        files = []
        with ZipFile(asset, "w") as archive:
            for name in ("RabbitFXProfiles.ini", "TexturePolicy.ini", f"{importer}.ini"):
                data = (source / name).read_text(encoding="utf-8-sig").encode("utf-8")
                if not data.strip():
                    raise ValueError(f"Empty material profile file: {name}")
                path = f"NativeMaterials/{name}"
                archive.writestr(ZipInfo(path), data)
                files.append({"path": path, "size": len(data), "sha256": digest(data)})
        data = asset.read_bytes()
        profiles.append({"importer": importer, "asset": asset.name, "size": len(data),
                         "sha256": digest(data), "files": files})
    manifest = {"schema": 1, "dllSha256": digest((directory / "d3d11.dll").read_bytes()), "profiles": profiles}
    (directory / "material-profiles.json").write_bytes((json.dumps(manifest, indent=2) + "\n").encode())


if __name__ == "__main__":
    package(Path(sys.argv[1]))
