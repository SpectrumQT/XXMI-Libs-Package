"""Check live config reloads in an isolated Vulkan run folder."""
import argparse
import configparser
import json
from pathlib import Path
import re
import shutil
import subprocess
from threading import Timer
import tempfile
import time


EVENT_RELOADED = 1

here = Path(__file__).resolve().parent
parser = argparse.ArgumentParser()
parser.add_argument("folder", type=Path, help="vk/setup.sh folder with Desktop.channel=1")
folder = parser.parse_args().folder.resolve()
client = here.parent / "cpu/dx11/bin/client.exe"
mod = folder / "Mods/test.ini"
original = mod.read_bytes()


def picture_lines(output):
    return [line for line in output.splitlines()
            if line.startswith(("middle:", "corner:", "picture checksum "))]


def run_with_reloads(initial_ini, steps, frames, min_seconds, *, d3d11_first=False):
    shutil.copyfile(here / "case/tests" / initial_ini, mod)
    args = [folder / "harness.exe", "--pool", "--immediate", "--frames", str(frames), "--min-seconds", str(min_seconds)]
    if d3d11_first:
        args.append("--d3d11-first")
    with subprocess.Popen(args, cwd=folder, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as game:
        timeout = Timer(45, game.kill)
        timeout.start()
        try:
            with subprocess.Popen([client, str(game.pid), "--log", "reload.log"], cwd=folder,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as channel:
                for line in channel.stdout:
                    if "connected in " in line:
                        break
                else:
                    output = game.communicate()[0]
                    raise RuntimeError(
                        f"No desktop connection (exit {game.returncode}). Check Desktop.channel.\n{output}"
                    )

                for next_ini, settle in steps:
                    if settle:
                        time.sleep(settle)
                    shutil.copyfile(here / "case/tests" / next_ini, mod)
                    try:
                        channel.stdin.write("reload\n")
                        channel.stdin.flush()
                    except BrokenPipeError:
                        output = game.communicate()[0]
                        raise RuntimeError(
                            f"Desktop channel closed before reloading {next_ini} (exit {game.returncode}).\n{output}"
                        ) from None
                    for line in channel.stdout:
                        if not line.startswith("{"):
                            continue
                        event = json.loads(line)
                        if event.get("type") == "Event" and event.get("message", {}).get("kind") == EVENT_RELOADED:
                            break
                    else:
                        output = game.communicate()[0]
                        raise RuntimeError(
                            f"Reload of {next_ini} did not complete (exit {game.returncode}).\n{output}"
                        )
                output = game.communicate()[0]
                if game.returncode:
                    raise RuntimeError(f"harness exited with {game.returncode}\n{output}")
                return output
        finally:
            timeout.cancel()


try:
    user = folder / "d3dx_user.ini"
    probe = folder / "Mods/persist.ini"
    if user.exists() or probe.exists():
        raise RuntimeError("Use a fresh run folder without d3dx_user.ini or Mods/persist.ini")
    try:
        probe.write_text("""namespace = Saved
[Constants]
global persist $choice = 0
global persist $observed = -1
[Present]
$observed = $choice
""")
        user.write_text("[Constants]\n$\\saved\\choice = 7\n")
        output = run_with_reloads("test_plain.ini", [("test_compute.ini", 0)], frames=80, min_seconds=5,
                                  d3d11_first=True)
        saved = configparser.ConfigParser()
        saved.read(user, encoding="utf-8")
        observed = saved.getfloat("Constants", r"$\saved\observed")
        if observed != 7:
            raise AssertionError(f"Expected saved choice 7 after D3D11 startup, got {observed}")
        print("PASS: Vulkan restored persistent settings after a D3D11 device probe")
    finally:
        probe.unlink(missing_ok=True)
        user.unlink(missing_ok=True)
    if "middle: 191 127 64 255" not in output or "corner: 191 127 64 255" not in output:
        raise AssertionError(f"Expected the compute override after reload.\n{output}")
    print("PASS: new compute override on the existing Vulkan pipeline")

    shutil.copyfile(here / "case/tests/test_bc7.ini", mod)
    expected = subprocess.run([folder / "harness.exe", "--pool", "--immediate", "--frames", "60", "--min-seconds", "0.5"],
                              cwd=folder, capture_output=True, text=True, check=True)
    want_bc7 = picture_lines(expected.stdout)
    if len(want_bc7) != 3:
        raise AssertionError(f"Unexpected test_bc7 baseline output:\n{expected.stdout}")

    # Swap between small 4-mip RGBA/BC1 textures and a 4096x4096 13-mip BC7 texture
    # across live reloads so freed ShimResource addresses are reused and retired
    # mod textures/mirrors must be released rather than leaked or aliased.
    output = run_with_reloads(
        "test_texture.ini",
        [("test_bc7.ini", 0.3), ("test_bc1.ini", 0.5), ("test_bc7.ini", 0.5)],
        frames=700,
        min_seconds=5,
    )
    got_bc7 = picture_lines(output)
    if got_bc7 != want_bc7:
        raise AssertionError(f"Picture after texture reloads differed.\nwant: {want_bc7}\ngot:  {got_bc7}")

    log = (folder / "d3d11_log.txt").read_text(encoding="utf-8", errors="replace")
    sections = log.split("> Reloaded config")
    if len(sections) < 4:
        raise AssertionError(f"Expected 3 config reloads in d3d11_log.txt, found {len(sections) - 1}.")
    after_last_reload = sections[-1]
    held = re.findall(r"(\d+) held in (\d+) blocks of memory", after_last_reload)
    meshes = re.findall(r"(\d+) meshes copied\)", after_last_reload)
    if not held or not meshes:
        raise AssertionError("Expected 300-frame Vulkan report after the final reload in d3d11_log.txt.")
    textures_held, texture_blocks = map(int, held[-1])
    meshes_copied = int(meshes[-1])
    # The native shim binds the read-only BC7 image directly. Only the
    # D3D12 bridge needs an additional Vulkan mirror allocation.
    settings = configparser.ConfigParser(strict=False, allow_no_value=True)
    settings.read(folder / "d3dx.ini", encoding="utf-8")
    expected_blocks = 1 if settings.get("Rendering", "vk_backend", fallback="native").lower() == "d3d12" else 0
    if textures_held != 1 or texture_blocks != expected_blocks or meshes_copied != 2:
        raise AssertionError(
            f"Stale Vulkan mod resources survived reload: "
            f"textures_held={textures_held} (want 1), texture_blocks={texture_blocks} (want {expected_blocks}), "
            f"meshes_copied={meshes_copied} (want 2)"
        )
    print(f"PASS: texture and mesh reloads released prior Vulkan resources ({textures_held} texture, {texture_blocks} mirror blocks, {meshes_copied} meshes)")

    with tempfile.TemporaryDirectory(dir=folder) as scratch:
        cases = []
        template = (here / "case/tests/filter_leak.ini").read_text()
        for label, cell, baseline in (("white", "ffffffff", "filter_leak"), ("black", "000000ff", "filter_base")):
            case = Path(scratch) / f"{label}.ini"
            case.write_text(template.replace("match_dhash = 1042084108210420", f"match_fingerprint = v1:{cell*16}")
                            .replace("ps-t0 = ResourceTex", "ps-t[FilterTest] = ref ResourceTex"))
            shutil.copyfile(here / f"case/tests/{baseline}.ini", mod)
            run = subprocess.run([folder / "harness.exe", "--pool", "--immediate", "--frames", "60", "--min-seconds", "0.5"],
                                 cwd=folder, capture_output=True, text=True, check=True)
            cases.append((case, picture_lines(run.stdout)))
        if cases[0][1] == cases[1][1] or any(len(lines) != 3 for _, lines in cases):
            raise AssertionError("Indistinguishable fingerprint baselines")
        for i, (case, expected) in enumerate(cases):
            output = run_with_reloads(cases[1-i][0], [(case, 0.6)], frames=160, min_seconds=3)
            if picture_lines(output) != expected:
                raise AssertionError(f"Unexpected picture after reload to {case.name}.\n{output}")
        print("PASS: fingerprint match and miss after live reload")
finally:
    mod.write_bytes(original)
