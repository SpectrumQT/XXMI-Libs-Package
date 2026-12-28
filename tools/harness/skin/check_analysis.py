"""Check virtual skinning hashes without resource dumps or desktop input."""

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
source = here / "run"

for mode in (None, 55, 82):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for name in ("skin.exe", "d3d11.dll", "d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
            shutil.copyfile(source / name, root / name)
        for shader in source.glob("*.cso"):
            shutil.copyfile(shader, root / shader.name)
        mods = root / "Mods"
        mods.mkdir()
        if mode:
            shutil.copyfile(here.parent / "dx12/case/Mods/harness.ini", mods / "harness.ini")
            subprocess.run([sys.executable, here / "make_mod.py", mods / "skin", str(mode)], check=True)
        subprocess.run([sys.executable, here.parent / "common/make_ini.py", root / "d3dx.ini",
                        "Loader.target=skin.exe", "Loader.require_admin=false", "System.check_foreground_window=0",
                        "Hunting.hunting=1", "Hunting.analyse_frame=NO_VK_F24",
                        "Hunting.analyse_options=hold"], check=True)
        subprocess.run([root / "skin.exe", "frames=24", "second"], cwd=root, check=True,
                       stdout=subprocess.DEVNULL, timeout=30)
        log, = root.glob("FrameAnalysis/FrameAnalysis-*/log.txt")
        assert list(log.parent.iterdir()) == [log], "log-only capture wrote resources"
        draws = {}
        for line in log.read_text().splitlines():
            if line and not line.startswith(" "):
                draw = line.split()[0]
            elif line.startswith("       skinning "):
                draws[draw] = dict(field.split("=", 1) for field in line.split()[1:])
        first = {"vertex_count": "300", "vertex_stride": "40", "virtual_vlr_hash": "d0c85681",
                 "virtual_blend_hash": "69bfccb7", "virtual_position_hash": "b96ad156"}
        aliased = first | {"virtual_position_hash": "0badf00d", "original_position_hash": "b96ad156"}
        if mode == 82:
            assert draws["1.000001"] == aliased, draws["1.000001"]
        elif mode == 55:
            # Mode 55 switches to an exact Blend override after 20 presents.
            assert draws["20.000001"] == aliased, draws["20.000001"]
            assert draws["21.000001"] == first, draws["21.000001"]
        else:
            assert draws.get("1.000001") == first, draws
            assert draws["1.000002"]["virtual_blend_hash"] == "79be3ffa", draws
print("log-only skinning hashes: OK")
