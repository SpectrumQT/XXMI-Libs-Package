"""Check persistent WIC pixels through linear and sRGB shader reads."""
import configparser
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from contextlib import contextmanager
from pathlib import Path

here = Path(__file__).resolve().parent
run = Path(sys.argv[1]).resolve()


def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))


def png(red):
    header = struct.pack(">IIBBBBB", 512, 512, 8, 6, 0, 0, 0)
    rows = bytearray((b"\0" + bytes((128, 180, 50, 255)) * 512) * 512)
    rows[16 * (1 + 512 * 4) + 1 + 16 * 4] = red
    # Keep both the edited pixel and the IDAT checksum outside the three samples.
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(rows, 0)) + chunk(b"tEXt", b"pad\0" + b"x" * 2048)
            + chunk(b"IEND", b""))


@contextmanager
def paused(root, frame, frames):
    with subprocess.Popen([*command, f"frames={frames}", f"sync={frame}"], cwd=root,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            for line in process.stdout:
                if line.strip() == b"sync":
                    break
            else:
                sys.exit(f"Harness ended before frame {frame}")
            yield
            process.communicate(b"\n", timeout=60)
            if process.returncode:
                sys.exit(f"Harness failed with {process.returncode}")
        finally:
            if process.poll() is None:
                process.kill()


def check(root, linear, srgb):
    settings = root / "d3dx_user.ini"
    settings.unlink(missing_ok=True)
    subprocess.run([*command, "frames=25"], cwd=root, check=True, timeout=60)
    config = configparser.ConfigParser()
    config.read(settings, encoding="utf-8-sig")
    actual = [config.getfloat("Constants", rf"$\mods\wic.ini\{name}") for name in ("linear", "srgb")]
    if actual[0] != linear or abs(actual[1] - srgb) > 1:
        sys.exit(f"Expected linear {linear} and sRGB {srgb}, got {actual}")


with tempfile.TemporaryDirectory(dir=here / "bin") as folder:
    root = Path(folder)
    command = [root / "harness.exe", "meshes=8", "passes=1", "warmup=4", "dxil"]
    for file in ("harness.exe", "d3d11.dll", "d3dcompiler_47.dll", "dxcompiler.dll",
                 "dxil.dll", "SPIRV-Tools-shared.dll"):
        shutil.copyfile(run / file, root / file)
    mods = root / "Mods"
    mods.mkdir()
    (mods / "base.buf").write_bytes(bytes(16))
    for name in ("wic.ini", "wic.hlsl"):
        shutil.copyfile(here / "case" / name, mods / name)
    subprocess.run([sys.executable, here.parent / "common" / "make_ini.py", root / "d3dx.ini",
                    "System.check_foreground_window=0", "System.settings_auto_save_interval=0",
                    "Rendering.wic_cache_size_mb=3", "Hunting.hunting=2"], check=True)
    image = mods / "image.png"
    (mods / "other.png").write_bytes(png(12))
    image.write_bytes(png(128))
    check(root, 128, 55)
    entries = list((root / "ShaderCache").glob("xxmi-wic-*.bin"))
    if len(entries) != 1:
        sys.exit(f"Expected one shared pixel cache entry, got {len(entries)}")
    check(root, 128, 55)
    entry = entries[0]
    original = entry.read_bytes()
    with entry.open("r+b") as stream:
        stream.seek(image.stat().st_size + (16 * 512 + 16) * 4)
        stream.write(bytes(4))
    check(root, 128, 55)
    if entry.read_bytes() != original:
        sys.exit("Corrupt pixel cache was not repaired")
    timestamp = image.stat().st_mtime_ns
    image.write_bytes(png(12))
    os.utime(image, ns=(timestamp, timestamp))
    check(root, 12, 1)
    entries = list((root / "ShaderCache").glob("xxmi-wic-*.bin"))
    if len(entries) != 1 or entries[0].read_bytes() == original:
        sys.exit("Two 2 MiB entries cannot coexist in a 3 MiB budget, expected only the replacement")
    replacement = entries[0]
    replacement_data = replacement.read_bytes()
    with paused(root, 24, 48):
        image.write_bytes(png(128))
        os.utime(image, ns=(timestamp, timestamp))
        (mods / "other.png").write_bytes(png(128))
    settings = root / "d3dx_user.ini"
    config = configparser.ConfigParser()
    config.read(settings, encoding="utf-8-sig")
    values = [config.getfloat("Constants", rf"$\mods\wic.ini\{name}") for name in ("linear", "other", "same")]
    if values != [12, 128, 128]:
        sys.exit(f"GPU reads before and after in-place replacement: {values}")

    replacement.write_bytes(replacement_data)
    settings.write_text("[Rendering]\ncache_wic_textures = 0\n")
    subprocess.run([*command, "frames=25"], cwd=root, check=True, timeout=60)
    if not (entry.exists() and replacement.exists()):
        sys.exit("Startup removed cache entries before applying the user configuration")

    settings.unlink(missing_ok=True)
    entry.unlink()
    replacement.unlink()
    with paused(root, 8, 25):
        # A second writer publishes an entry after this process configured its cache.
        replacement.write_bytes(replacement_data)
    if replacement.exists() or not entry.exists():
        sys.exit("Cache budget ignored an entry published by another writer")

    for i in range(24):
        with entry.with_name(f"xxmi-wic-v2-{i:016x}.bin").open("wb") as stream:
            stream.truncate(1 << 20)
    with paused(root, 4, 60):
        if len(list(entry.parent.glob("xxmi-wic-*.bin"))) <= 3:
            sys.exit("Startup evicted the entire excess in the first four frames")
    if list(entry.parent.glob("xxmi-wic-*.bin")) != [entry]:
        sys.exit("Incremental eviction did not finish within the disk budget")
    print("WIC pixels, replacement, recovery, user settings and incremental eviction: OK")
