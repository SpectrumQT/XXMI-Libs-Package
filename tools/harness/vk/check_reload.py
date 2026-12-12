"""Check a live shader override replacement in an isolated Vulkan run folder."""
import argparse
from pathlib import Path
import shutil
import subprocess
from threading import Timer


here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser()
parser.add_argument("folder", type=Path, help="vk/setup.sh folder with Desktop.channel=1")
folder = parser.parse_args().folder.resolve()
client = here.parent / "cpu/dx11/bin/client.exe"
mod = folder / "Mods/test.ini"
original = mod.read_bytes()
try:
    shutil.copyfile(here / "case/tests/test_plain.ini", mod)
    with subprocess.Popen([folder / "harness.exe", "--pool", "--frames", "80", "--min-seconds", "5"],
                          cwd=folder, stdout=subprocess.PIPE, text=True) as game:
        timeout = Timer(30, game.kill)
        timeout.start()
        try:
            with subprocess.Popen([client, str(game.pid), "--log", "reload.log"], cwd=folder,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as channel:
                for line in channel.stdout:
                    if "connected in " in line:
                        shutil.copyfile(here / "case/tests/test_compute.ini", mod)
                        channel.stdin.write("reload\n")
                        channel.stdin.flush()
                        break
                else:
                    raise RuntimeError("No desktop connection. Check Desktop.channel and the harness process.")
                output = game.communicate()[0]
                if game.returncode:
                    raise RuntimeError(output)
        finally:
            timeout.cancel()
    if "middle: 191 127 64 255" not in output or "corner: 191 127 64 255" not in output:
        raise AssertionError(f"Expected the compute override after reload.\n{output}")
    print("PASS: new compute override on the existing Vulkan pipeline")
finally:
    mod.write_bytes(original)
