"""Run after build.bat, optionally passing the d3d11.dll to check."""
from contextlib import contextmanager
import ctypes
import msvcrt
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from threading import Timer
from time import monotonic, sleep


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]


def configure(directory, shader, *, recursive=True, disk=False, memory=128, policy=1):
    (directory / "d3dx.ini").write_text(f"""[Logging]
log_level = info
[System]
skip_early_includes_load = 0
config_initialization_delay = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Rendering]
cache_directory = ShaderCache
cache_shaders = {int(disk)}
shader_cache_policy = {policy}
shader_cache_memory_mb = {memory}
recursive_include = {int(recursive)}
[CustomShaderReload]
ps = {shader}
""")


@contextmanager
def harness(directory, *args):
    with subprocess.Popen([directory / "harness.exe", "warp", "reload", *args], cwd=directory,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        def wait_for(prefix):
            for line in proc.stdout:
                if line.startswith("FAIL"):
                    raise AssertionError(line.rstrip())
                if line.startswith(prefix):
                    return
            raise AssertionError(f"harness stopped before {prefix}")

        def reload():
            proc.stdin.write("\n")
            proc.stdin.flush()
            wait_for("F10 Present ")

        timeout = Timer(60, proc.kill)
        timeout.start()
        try:
            wait_for("Ready for F10")
            yield reload
        finally:
            proc.stdin.close()
            proc.wait()
            timeout.cancel()
        assert proc.returncode == 0, proc.returncode


def check_user32_reload(directory):
    ini = directory / "d3dx.ini"
    config = """[System]
skip_early_includes_load = 0
config_initialization_delay = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Device]
hide_cursor = 1
width = 640
height = 480
"""
    ini.write_text(config + "upscaling = 1\n")
    with harness(directory, "user32-hooks") as reload:
        ini.write_text(config + "full_screen = 2\n")
        reload()
        reload()


def reload_logs(directory):
    return (directory / "d3d11_log.txt").read_text(errors="replace").split("Reloading d3dx.ini...")[1:]


def compiled(section, include):
    return any("#include " in line and include in line for line in section.splitlines())


def check_nested(directory):
    configure(directory, "reload.hlsl")
    (directory / "reload.hlsl").write_text('#include "nested/middle.hlsl"\nfloat4 main(): SV_Target { return COLOR; }')
    nested = directory / "nested"
    nested.mkdir()
    (nested / "middle.hlsl").write_text('#include "leaf.hlsl"\n')
    leaf = nested / "leaf.hlsl"
    leaf.write_text("#define COLOR 1\n")

    with harness(directory) as reload:
        for edit in (None, "#error changed_leaf\n", "#define COLOR 2\n", None):
            if edit:
                leaf.write_text(edit)
            reload()
    sections = reload_logs(directory)
    errors = ["Error compiling custom shader" in section for section in sections]
    assert errors == [False, True, False, False], f"nested include errors: {errors}"
    compiles = [compiled(section, "middle.hlsl") for section in sections]
    assert compiles == [False, True, True, False], f"compiled on each reload: {compiles}"
    assert not list(directory.rglob("*.bin")), "disk shader cache was enabled"


def check_working_directory(directory):
    configure(directory, "mod/fallback.hlsl", recursive=False)
    mod = directory / "mod"
    mod.mkdir()
    include = "./" * 140 + "cwd-leaf.hlsl"
    (mod / "fallback.hlsl").write_text(f'#include "{include}"\nfloat4 main(): SV_Target {{ return COLOR; }}')
    (directory / "cwd-leaf.hlsl").write_text("#define COLOR 1\n")
    other = directory / "other"
    other.mkdir()
    (other / "cwd-leaf.hlsl").write_text("#error changed_working_directory\n")
    with harness(directory, "reload-cwd=other") as reload:
        reload()
    section, = reload_logs(directory)
    assert "changed_working_directory" in section, "F10 reused the previous working directory's include"


def check_long_working_directory(directory):
    configure(directory, "long-mod/main.hlsl", recursive=False)
    mod = directory / "long-mod"
    mod.mkdir()
    include = "h" * 90 + ".hlsl"
    shader = mod / "main.hlsl"
    source = f'#include "{include}"\nfloat4 main(): SV_Target {{ return COLOR; }}'
    shader.write_text(source)
    (directory / include).write_text("#define COLOR 1\n")
    other = directory / ("d" * max(1, 225 - len(str(directory))))
    other.mkdir()
    leaf = Path("\\\\?\\" + str(other / include))
    leaf.write_text("#define COLOR 1\n")
    try:
        with harness(directory, f"reload-cwd={other.name}") as reload:
            reload()
            shader.write_text(source + "\n")
            reload()
    finally:
        leaf.unlink()
    cached, rebuilt = reload_logs(directory)
    assert any("Reused compiled custom shader:" in line and "main.hlsl" in line for line in cached.splitlines())
    assert compiled(rebuilt, include) and "Error compiling custom shader" not in rebuilt, \
        "recompiling could not open the long working-directory path used by cache validation"


def check_locked_include(directory):
    configure(directory, "lock-mod/main.hlsl", recursive=False)
    mod = directory / "lock-mod"
    mod.mkdir()
    include = "locked-leaf.hlsl"
    (mod / "main.hlsl").write_text(f'#include "{include}"\nfloat4 main(): SV_Target {{ return COLOR; }}')
    (directory / include).write_text("#define COLOR 1\n")
    with (mod / include).open("w") as writer, harness(directory) as reload:
        writer.write("#error preferred_header_unlocked\n")
        writer.flush()
        reload()
        writer.close()
        reload()
    locked, unlocked = reload_logs(directory)
    assert not compiled(locked, include) and "Error compiling custom shader" not in locked, \
        "unchanged fallback recompiled while the preferred header was locked"
    assert "preferred_header_unlocked" in unlocked, "unlocking the preferred header did not invalidate the fallback"


def check_volume_guid_include(directory):
    header = directory / "volume-header.hlsl"
    header.write_text('#include "./volume-leaf.hlsl"\n')
    with header.open("rb") as file:
        handle = ctypes.c_void_p(msvcrt.get_osfhandle(file.fileno()))
        path = ctypes.create_unicode_buffer(32768)
        # VOLUME_NAME_GUID returns the path on the volume holding the open file.
        length = ctypes.windll.kernel32.GetFinalPathNameByHandleW(handle, path, len(path), 1)
        if not 0 < length < len(path):
            raise ctypes.WinError()
    (directory / "volume.hlsl").write_text(
        f'#include "{path.value}"\nfloat4 main(): SV_Target {{ return COLOR; }}', encoding="utf-8")
    leaf = directory / "volume-leaf.hlsl"
    for recursive in (False, True):
        leaf.write_text("#define COLOR 1\n")
        configure(directory, "volume.hlsl", recursive=recursive)
        with harness(directory) as reload:
            reload()
            leaf.write_text("#error volume_header_changed\n")
            reload()
        cached, changed = reload_logs(directory)
        assert any("Reused compiled custom shader:" in line and "volume.hlsl" in line for line in cached.splitlines()), \
            f"volume GUID include was not compiled and reused with recursive_include={int(recursive)}"
        assert "volume_header_changed" in changed, "F10 missed the change to the volume GUID include"


def wait_for_publication(folder, expected=None, *, exclude=()):
    deadline = monotonic() + 10
    while monotonic() < deadline:
        for path in folder.glob("*.bin"):
            if path not in exclude and path.is_file() and (expected is None or path.read_bytes() == expected):
                return path
        sleep(0.01)
    raise AssertionError("the compiled shader was not published with the expected contents")


def check_disk_cache(directory):
    folder = directory / "ShaderCache/Shaders/v2/Compiled/DXBC"
    configure(directory, "disk.hlsl", disk=True)
    (directory / "disk.hlsl").write_text(
        '#include "disk-leaf.hlsl"\nfloat4 main(): SV_Target { float x = float2(COLOR, 0); return x; }')
    leaf = directory / "disk-leaf.hlsl"
    leaf.write_text("#define COLOR 1".ljust(len("#error disk_include_changed")) + "\n")
    with harness(directory) as reload:
        reload()
        binary = wait_for_publication(folder)
    first, = reload_logs(directory)
    assert "Reused compiled custom shader:" in first, "a disk write discarded the in-memory result"
    assert list(folder.glob("*.bin")) == [binary]
    cached_bytes = binary.read_bytes()
    binary.write_bytes(cached_bytes[:-1] + bytes([cached_bytes[-1] ^ 1]))
    with harness(directory) as reload:
        assert wait_for_publication(folder, cached_bytes) == binary, "a damaged shader was not rebuilt"
        binary.unlink()
    binary.mkdir()
    with harness(directory) as reload:
        reload()
        binary.rmdir()
        reload()
        assert wait_for_publication(folder, cached_bytes) == binary, "F10 did not retry saving the disk cache"
    retry, _ = reload_logs(directory)
    assert "Reused compiled custom shader:" in retry, "a failed disk write caused repeated shader compilation"
    configure(directory, "disk.hlsl", disk=True, memory=0)
    with harness(directory) as reload:
        reload()
    uncached, = reload_logs(directory)
    assert "Loaded cached shader:" in uncached, "zero memory budget must preserve disk reuse on F10"
    assert uncached.count("X3206") == 1, "disk reuse lost or duplicated the compiler warning after retry"
    with harness(directory) as reload:
        configure(directory, "disk.hlsl", disk=True, memory=0, policy=0)
        with read_handle(directory / "d3d11.dll", share=0):
            reload()
            reload()
            assert list(folder.glob("*.bin")) == [binary], "strict mode wrote a cache without identifying the DLL"
        reload()
        wait_for_publication(folder, exclude={binary})
        reload()
    locked, retry, restored, warm = reload_logs(directory)
    assert all("Loaded cached shader:" not in section for section in (locked, retry, restored)), \
        "strict mode reused a cache without identifying the DLL"
    assert "Loaded cached shader:" in warm, "strict mode did not recover after unlocking the DLL"
    configure(directory, "disk.hlsl", disk=True)
    os.utime(binary, (1000000000, 1000000000))
    with harness(directory) as reload:
        reload()
        assert binary.stat().st_mtime == 1000000000, "a disk hit rewrote a valid shader"
        stamp = leaf.stat().st_mtime_ns
        leaf.write_text("#error disk_include_changed\n")
        os.utime(leaf, ns=(stamp, stamp))
        reload()
        configure(directory, "disk.hlsl", disk=False)
        reload()
    assert "Loaded cached shader:" in (directory / "d3d11_log.txt").read_text(errors="replace").split("Reloading d3dx.ini...")[0]
    cached, changed, disabled = reload_logs(directory)
    assert "Reused compiled custom shader:" in cached, "a disk hit was not reused in memory"
    assert "disk_include_changed" in changed, "F10 accepted stale bytecode after a disk-cached include changed"
    assert "disk_include_changed" in disabled and "Loaded cached shader:" not in disabled, \
        "F10 read an existing cache with cache_shaders disabled"


def check_disk_cache_preprocessor_warning(directory):
    configure(directory, "warning.hlsl", disk=True)
    folder = directory / "ShaderCache/Shaders/v2/Compiled/DXBC"
    previous = set(folder.glob("*.bin"))
    leaf = directory / "color.hlsli"
    # Redefining either unused macro produces the same preprocessed shader.
    (directory / "warning.hlsl").write_text(
        '#define COLOR 1\n#define ALPHA 1\n#include "color.hlsli"\nfloat4 main(): SV_Target { return 1; }')
    leaf.write_text("#define COLOR 2\n")
    with harness(directory) as reload:
        reload()
        wait_for_publication(folder, exclude=previous)
    reused, = reload_logs(directory)
    assert "Reused compiled custom shader:" in reused, \
        "F10 recompiled a shader whose preprocessing warned while cache_shaders was enabled"
    assert reused.count("X1519") == 1
    with harness(directory) as reload:
        leaf.write_text("#define ALPHA 2\n")
        reload()
        leaf.write_text("#define COLOR 1\n")
        reload()
        leaf.write_text("#define COLOR 2\n")
        with (directory / "d3dx.ini").open("a") as ini:
            ini.write("flags = optimization_level3 warnings_are_errors\n")
        reload()
    log = (directory / "d3d11_log.txt").read_text(errors="replace")
    warm, different, changed, strict = log.split("Reloading d3dx.ini...")
    assert "Loaded cached shader:" in warm, "a fresh process recompiled a shader with a preprocessing warning"
    assert warm.count("X1519: 'COLOR'") == 1, "disk reuse lost or duplicated the preprocessing warning"
    assert "X1519: 'ALPHA'" in different, "identical preprocessed text reused a different macro's warning"
    assert "X1519" not in changed and "Error compiling" not in changed, "changing an include kept stale diagnostics"
    assert "Error compiling custom shader" in strict, "warnings_are_errors accepted a cached shader"


def check_regex_cache(directory):
    cache = directory / "RegexCache"
    ini = directory / "d3dx.ini"

    def render(enabled, background=0, model="ps_5_0", *, export=False, color="1.0, 0.0", deep=False,
               extra="", command="", policy=1, replace_header="[ShaderRegexProbe.Pattern.Replace]"):
        instruction = f"mov o0.xyzw, l({color}, 0.0, 1.0)"
        # Grow the intermediate text past the output buffer and exhaust the default JIT stack.
        patterns = f"""[ShaderRegexA]
shader_model = {model}
[ShaderRegexA.Pattern]
^ret$
[ShaderRegexA.Pattern.Replace]
{'x' * 256}ret
[ShaderRegexB]
shader_model = {model}
[ShaderRegexB.Pattern]
^(?<prefix>x+)ret$
[ShaderRegexB.Pattern.Replace]
{'${prefix}' * 24}ret
""" if deep else ""
        ini.write_text(f"""[System]
config_initialization_delay = -1
[Rendering]
override_directory = ShaderFixes
cache_directory = RegexCache
cache_shaders = {int(enabled)}
export_fixed = {int(export)}
shader_regex_background = {background}
shader_cache_policy = {policy}
{extra}{patterns}[ShaderRegexProbe]
shader_model = {model}
{command}
[ShaderRegexProbe.Pattern]
{"^(?<part>x|y)+ret$" if deep else "^ret$"}
{replace_header}
{instruction}\\nret
""")
        subprocess.run([directory / "harness.exe", "warp", "check", "chars=0", "frames=8",
                        "warmup=2", "scenery=5", "ui=1", "materials=2"], cwd=directory,
                       check=True, stdout=subprocess.DEVNULL, timeout=60)
        if export:
            exports = list(cache.glob("*_regex.txt"))
            assert exports and all(instruction.encode() in path.read_bytes().splitlines() for path in exports), \
                "exported assembly does not match the active patch"
        return (directory / "frames.txt").read_bytes()

    baseline = render(False, model="ps_4_0")
    expected = render(True, export=True)
    assert expected != baseline, "probe did not change the pixel shaders"
    entries = list(cache.rglob("*.bin"))
    assert entries, "missing ShaderRegex patch"
    originals = {entry: entry.read_bytes() for entry in entries}
    for entry, data in originals.items():
        entry.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    assert render(False) == expected, "disabled cache read a damaged patch"
    assert all(entry.read_bytes() != data for entry, data in originals.items()), "disabled cache wrote files"
    assert render(True) == expected, "corrupt patch changed the draw trace"
    assert all(entry.read_bytes() == data for entry, data in originals.items()), "damaged entries not repaired"
    for entry in entries:
        entry.write_bytes(b"")
    assert render(True, 2) == expected, "background recovery changed the draw trace"
    assert all(entry.read_bytes() == data for entry, data in originals.items()), "background writes lost a patch"
    for entry in entries:
        os.utime(entry, (1000000000, 1000000000))
    assert render(True, 2) == expected, "cached background patch changed the draw trace"
    assert all(entry.stat().st_mtime == 1000000000 for entry in entries), "valid patches were rewritten"
    unrelated = "[ShaderRegexA]\nshader_model = cs_5_0\nhandling = skip\n"
    assert render(True, extra=unrelated) == expected, "cached patch linked the wrong group's commands"
    assert set(cache.rglob("*.bin")) == set(entries), "unrelated model invalidated ShaderRegex entries"
    skipped = render(False, command="handling = skip")
    assert skipped != expected, "skip command did not affect the probe"
    assert render(True, 2, extra=unrelated, command="handling = skip") == skipped, "stale cached commands"
    assert set(cache.rglob("*.bin")) == set(entries), "command-only change invalidated the patch"
    assert all(entry.stat().st_mtime == 1000000000 for entry in entries), "matching entries were rebuilt"
    assert render(True, policy=0) == expected
    assert set(cache.rglob("*.bin")) != set(entries), "strict and compatible entries overlapped"
    # The same text without brackets is part of the pattern, which can no longer match.
    assert render(True, replace_header="ShaderRegexProbe.Pattern.Replace") == baseline, \
        "a pattern line was mistaken for a replacement section in the disk cache"
    version = ("[ShaderRegexA]\nshader_model = ps_5_0\nhandling = skip\n"
               "[ShaderRegexA.Pattern]\nusing 3Dmigoto v\n")
    assert render(False, extra=version, policy=0) == skipped, "strict mode lost version-dependent patterns"
    assert render(False, extra=version) == expected, "compatible analysis exposed build metadata"
    green = render(True, color="0.0, 1.0")
    assert green != expected, "changed replacement reused a stale patch"
    assert render(True, export=True, color="0.0, 1.0") == green
    assert render(True, 2, export=True) == expected
    assert render(False, deep=True) == expected, "deep regex lost the replacement"


def check_command_list_redirect(directory):
    ini = directory / "d3dx.ini"
    settings = directory / "d3dx_user.ini"
    settings.write_text("[Constants]\n$result = 0\n")

    def configure_redirect(digit):
        ini.write_text(f"""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Constants]
global persist $result = 0
[CommandListDefault]
$result = $result * 10 + 1
post $result = $result * 10 + 2
[CommandListOther]
$result = $result * 10 + {digit}
post $result = $result * 10 + 4
[Present]
$result = 0
pre CommandListDefault = ref CommandListOther
pre run = CommandListDefault
pre CommandListDefault = null
pre run = CommandListDefault
""")

    configure_redirect(3)
    with harness(directory) as reload:
        configure_redirect(5)
        reload()
        assert "$result = 3412" in settings.read_text().splitlines(), "run lost the redirected or restored pre/post commands"
        reload()
        assert "$result = 5412" in settings.read_text().splitlines(), "F10 kept the previous command list"


def check_command_dependencies(directory):
    settings = directory / "d3dx_user.ini"
    settings.write_text("[Constants]\n$result = 0\n")
    (directory / "d3dx.ini").write_text("""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Constants]
global persist $result = 0
global $mode = 0
global $digit = 0
[CommandListAppend]
if $mode == 0
    if x0 === -0.0
        $digit = 2
    else
        $digit = 1
    endif
else if $mode == 1
    $digit = 3
else
    $digit = 4
endif
y0 = ($digit + 1) * 2
$result = $result * 10 + y0 / 2
[Present]
$result = 0
$mode = 0
x0 = 0
run = CommandListAppend
y0 = 0
run = CommandListAppend
x0 = -0.0
run = CommandListAppend
$mode = 1
run = CommandListAppend
$mode = 2
run = CommandListAppend
""")
    with harness(directory) as reload:
        reload()
        assert "$result = 22345" in settings.read_text().splitlines(), "a repeated run lost a write or used stale inputs"


def check_command_paths(directory):
    settings = directory / "d3dx_user.ini"
    settings.write_text("[Constants]\n$result = 0\n")
    tests = "".join(f"if x{i} == 1\n    $sum = $sum + {i + 1}\nendif\n" for i in range(19))
    (directory / "d3dx.ini").write_text(f"""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Constants]
global persist $result = 0
global $sum = 0
[CommandListPick]
$sum = 0
if (y0 + 1) * 2 == 4
    $sum = time
endif
{tests}if $sum == 35
    $sum = 8
endif
$result = $result * 100 + $sum
[Present]
$result = 0
y0 = 0
x0 = 0
x18 = 0
x15 = 1
run = CommandListPick
x18 = 1
run = CommandListPick
x18 = 0
run = CommandListPick
x0 = 1
run = CommandListPick
""")
    with harness(directory) as reload:
        reload()
        assert "$result = 16081617" in settings.read_text().splitlines(), "a cached path missed a changed input or a dependent write"


def check_reference_bindings(directory):
    settings = directory / "d3dx_user.ini"
    settings.write_text("[Constants]\n$result = 0\n")

    def configure_buffers(data):
        (directory / "d3dx.ini").write_text(f"""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Constants]
global persist $result = 0
global $sizes = 0
[ResourceA]
type = Buffer
bind_flags = shader_resource
format = R32_UINT
data = 7
[ResourceB]
type = Buffer
bind_flags = shader_resource
format = R32_UINT
data = {data}
[ResourceAlias]
[CommandListBind]
ps-t63 = ref ResourceAlias
ps-t64 = ref ResourceA
vs-t127 = ref ResourceAlias
$sizes = $sizes * 10 + ps-t63->size / 4
$sizes = $sizes * 10 + vs-t127->size / 4
[Present]
$sizes = 0
pre ResourceAlias = ref ResourceA
pre run = CommandListBind
pre ResourceAlias = ref ResourceB
pre run = CommandListBind
post $result = $sizes * 10 + ps-t64->size / 4
post $result = $result * 10 + vs-t127->size / 4
""")

    configure_buffers("8 9")
    with harness(directory) as reload:
        configure_buffers("8 9 10")
        reload()
        assert "$result = 112212" in settings.read_text().splitlines(), "a batch or single bind lost a view across Present"
        reload()
        assert "$result = 113313" in settings.read_text().splitlines(), "F10 kept the old resource binding"


def check_stream_output_identity(directory):
    (directory / "scene.txt").write_text("""object Plain
vb2 87654321 36
so0 12345678 36
object Skinned
vb1 23456789 36
vb2 87654322 36
so0 12345678 36
""")
    (directory / "positions.buf").write_bytes(bytes(40 * 40))
    (directory / "d3dx.ini").write_text("""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
[Rendering]
extended_rendering = 1
[ResourcePosition]
type = Buffer
stride = 40
filename = positions.buf
[ResourceResult]
type = RWByteAddressBuffer
stride = 40
filename = positions.buf
[ResourceSaved]
[ResourceUV]
type = Buffer
stride = 20
filename = positions.buf
[ResourceWeights]
type = Buffer
stride = 32
filename = positions.buf
[TextureOverrideOutput]
hash = 12345678
override_byte_stride = 40
override_vertex_count = 40
[TextureOverrideUV]
hash = 23456789
vb1 = ResourceUV
[ShaderRegexStreamOutput]
shader_model = vs_5_0
if DRAW_TYPE == 1 && VERTEX_COUNT == 36
    vs-t0 = ref ps-t0
    checktextureoverride = vb2
endif
[TextureOverrideWeights]
hash = 87654321
if @so0 && @vs-t0 && !@cs-t2
    so0 = null
    draw = 12, 0
endif
[TextureOverrideSkinned]
hash = 87654322
if DRAW_TYPE == 1
    ResourceResult = copy ResourcePosition
    if FRAME_NUMBER > 0
        ResourceSaved = ref ResourcePosition
    endif
    vb0 = ref ResourcePosition
    vb0 = ref ResourceResult unless_null
    vb2 = ResourceWeights
    if @so0 && @vs-t0 && @cs-t2 == @vs-t0
        so0 = null
        draw = 40, 0
    endif
else
    vb1 = ResourceUV
    vb2 = ResourceWeights
    checktextureoverride = ib
endif
""")
    subprocess.run([directory / "harness.exe", "warp", "check", "scene=scene.txt", "frames=2", "warmup=0",
                    "scenery=0", "passes=1", "materials=1", "ui=0", "text=0-1"],
                   cwd=directory, check=True, timeout=60)
    draws = [line.split()[1] for line in (directory / "trace.txt").read_text().splitlines()
             if line.lstrip().startswith("Draw ")]
    assert "12" in draws, "an unbound cs-t2 must have zero identity outside a skin override"
    assert "40" in draws, "the shape-key result must retain the stream-output palette identity"


def check_async_store(directory):
    from check_toggle_lock import RELOAD, process, send, wait_for

    (directory / "d3dx.ini").write_text("""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Rendering]
cache_resource_data = none
[ResourceState]
type = Buffer
stride = 16
bind_flags = shader_resource
filename = state.buf
[PoolSamples]
pool_size = 1
pool_index_type = fifo
pool_variable_default_value = -9
[Constants]
global $key = 1
global persist $retained = 0
global persist $switched = 0
global persist $result = 0
global $frame = 0
global $offset = 1
global $sample = -1
global persist $first = 0
global persist $previous = 0
global persist $changed = 0
global persist $latest = 0
[Present]
$frame = $frame + 1
if $frame == 20
    $previous = $sample
    $sample = -2
    $offset = 2
    $key = 2
endif
if $frame == 1
    $PoolSamples[3] = 77
endif
store_async = $PoolSamples[$key], ResourceState, 2
store_async = $sample, ResourceState, $offset
if $frame == 1
    $first = $sample
    $retained = $PoolSamples[3]
endif
if $frame == 20
    $changed = $sample
    $switched = $PoolSamples[2]
endif
$latest = $sample
$result = $PoolSamples[2]
""")
    (directory / "state.buf").write_bytes(struct.pack("<4f", 1, 23, 45, 6))
    settings = directory / "d3dx_user.ini"
    settings.write_text("[Constants]\n")
    args = [directory / "harness.exe", "warp", "step-input", "materials=0", "scenery=0"]
    with process(args, directory) as (proc, lines):
        wait_for(lines, "Ready for input")
        for key in [0] * 45 + [RELOAD]:
            send(proc, f"{key} 16")
            wait_for(lines, "Presented input")
        saved = settings.read_text().splitlines()
        assert {"$first = -1", "$previous = 23", "$changed = -2", "$latest = 45"} <= set(saved), saved
        assert {"$retained = 77", "$switched = -9", "$result = 45"} <= set(saved), saved
        send(proc, "quit")
        assert proc.wait(timeout=10) == 0


def check_resource_cache_reload(directory):
    settings = directory / "d3dx_user.ini"
    settings.write_text("[Constants]\n$result = 0\n")
    (directory / "d3dx.ini").write_text("""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Rendering]
resource_cache_mb = 8
[ResourceFirst]
type = Buffer
stride = 16
filename = input.buf
[ResourceSecond]
type = Buffer
stride = 16
filename = input.buf
[ResourceFile]
type = Buffer
format = R32_FLOAT
bind_flags = shader_resource
filename = input.buf
[Constants]
global $probe = 0
global persist $result = 0
global persist $distinct = 0
[Present]
pre cs-t9 = copy ResourceFirst
pre cs-t10 = copy ResourceSecond
pre $distinct = @cs-t9 && @cs-t10 && @cs-t9 != @cs-t10
pre store = $probe, ResourceFile, 0
pre $result = $probe
""")
    source = directory / "input.buf"
    source.write_bytes(struct.pack("<f", 123) + bytes((1 << 20) - 4))
    stamp = source.stat()
    with harness(directory) as reload:
        reload()
        reload()
        assert "$result = 123" in settings.read_text().splitlines()
        assert "$distinct = 1" in settings.read_text().splitlines(), "two file copies need independent buffers"
        with source.open("r+b") as handle:
            handle.write(struct.pack("<f", 456))
        os.utime(source, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        # The first F10 saves the old frame. The next saves the new binding.
        reload()
        reload()
        assert "$result = 456" in settings.read_text().splitlines(), "F10 reused stale file bytes"

    (directory / "d3dx.ini").write_text("""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
[Rendering]
shader_regex_background = 0
[ResourceFile]
type = Buffer
stride = 16
filename = input.buf
[ShaderRegexConcurrent]
shader_model = ps_5_0
cs-t9 = copy ResourceFile
[ShaderRegexConcurrent.Pattern]
^ret$
""")
    with source.open("r+b") as file:
        file.truncate(16 << 20)
    subprocess.run([directory / "harness.exe", "warp", "concurrent-bind", "materials=1"],
                   cwd=directory, check=True, timeout=60)


@contextmanager
def read_handle(path, share):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [
        ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
        ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
    ]
    kernel.CreateFileW.restype = ctypes.c_void_p
    kernel.CloseHandle.argtypes = [ctypes.c_void_p]
    reader = kernel.CreateFileW(str(path), 0x80000000, share, None, 3, 0x80, None)
    if reader == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        kernel.CloseHandle(reader)


def check_locked_user_config(directory):
    ini = directory / "d3dx.ini"
    settings = directory / "d3dx_user.ini"
    config = """[Logging]
log_level = info
[System]
skip_early_includes_load = 0
config_initialization_delay = -1
settings_auto_save_interval = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Constants]
global persist $probe = 0
"""
    ini.write_text(config + "[Present]\n$probe = 9\n")
    settings.write_text("[Constants]\n$probe = 1\n")

    # A reader allows the reload to read stale settings but blocks replacing the file.
    with harness(directory) as reload:
        ini.write_text(config)
        with read_handle(settings, share=0x3):
            reload()
        reload()
    assert len(reload_logs(directory)) == 2, "F10 was canceled because the persistent settings could not be saved"
    assert "$probe = 9" in settings.read_text(), "F10 lost the pending value after the failed save"


if __name__ == "__main__":
    dll = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "x64/Release/d3d11.dll"
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        shutil.copy2(HERE / "bin/harness.exe", directory)
        shutil.copy2(dll, directory / "d3d11.dll")
        for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
            shutil.copy2(ROOT / "Dependencies" / name, directory)
        check_user32_reload(directory)
        check_nested(directory)
        check_working_directory(directory)
        check_long_working_directory(directory)
        check_locked_include(directory)
        check_volume_guid_include(directory)
        check_disk_cache(directory)
        check_disk_cache_preprocessor_warning(directory)
        check_regex_cache(directory)
        check_command_list_redirect(directory)
        check_command_dependencies(directory)
        check_command_paths(directory)
        check_reference_bindings(directory)
        check_stream_output_identity(directory)
        check_async_store(directory)
        check_resource_cache_reload(directory)
        check_locked_user_config(directory)
    print("F10 cursor, window position, custom shader and persistent settings checks passed")
