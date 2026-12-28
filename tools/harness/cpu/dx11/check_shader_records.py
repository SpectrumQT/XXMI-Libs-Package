"""Check original shader capture and offline replay with the DX11 WARP harness."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

from check_frame_analysis import HERE, prepare, replay


def main():
    release = Path(os.environ.get("XXMI_HARNESS_RELEASE", HERE.parents[3] / "x64" / "Release"))
    tool = release / "ShaderFingerprintTool.exe"
    with tempfile.TemporaryDirectory() as root:
        directory = Path(root) / "game"
        prepare(directory, release / "d3d11.dll", "disabled", 1, fingerprints=True)
        replay(directory, "single")
        for folder in (directory / "capture-1", directory / "capture-2"):
            records = [json.loads(path.read_bytes()) for path in folder.glob("*.sfc")]
            ids = {record["id"]: record for record in records}
            draws = (folder / "shader-draws.tsv").read_text().splitlines()
            assert len(records) == len(ids) < len(draws)
            assert {int(row.split("\t")[-1]) for row in draws} == ids.keys()
            assert {0, 4} <= {record["features"]["stage"] for record in records}
            rows = subprocess.check_output([tool, "replay", folder], text=True).splitlines()
            assert {(int(row.split()[0]), int(row.split()[1], 16)) for row in rows} == {
                (key, value["hash"]) for key, value in ids.items()}
            print(f"{len(records)} originals, {len(draws)} draw references")
        invalid = Path(root) / "invalid.sfc"
        original = next(folder.glob("*.sfc")).read_bytes()
        versions = (json.dumps(dict(records[0], version=v), separators=(",", ":")).encode() for v in (2, 99))
        for data in (original[:-1], *versions):
            invalid.write_bytes(data)
            assert subprocess.run([tool, "replay", invalid], capture_output=True).returncode == 1


if __name__ == "__main__":
    main()
