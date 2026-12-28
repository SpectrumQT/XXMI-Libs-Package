"""Run on an interactive Windows desktop with WebView2 and a real GPU."""

import _winapi
import configparser
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from time import monotonic, sleep
from unittest.mock import patch

from check import CPU, FIXTURE, ROOT, configure, process, send, wait_for


def browsers():
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    class ProcessEntry(ctypes.Structure):
        _fields_ = [("size", wintypes.DWORD), ("usage", wintypes.DWORD), ("pid", wintypes.DWORD),
                    ("heap", ctypes.c_size_t), ("module", wintypes.DWORD), ("threads", wintypes.DWORD),
                    ("parent", wintypes.DWORD), ("priority", wintypes.LONG), ("flags", wintypes.DWORD),
                    ("name", wintypes.WCHAR * 260)]
    kernel.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    parents = {}
    entry = ProcessEntry()
    entry.size = ctypes.sizeof(entry)
    snapshot = wintypes.HANDLE(kernel.CreateToolhelp32Snapshot(2, 0))
    try:
        if not kernel.Process32FirstW(snapshot, ctypes.byref(entry)):
            raise ctypes.WinError(ctypes.get_last_error())
        while True:
            if entry.name.lower() == "msedgewebview2.exe":
                parents[entry.pid] = entry.parent
            if not kernel.Process32NextW(snapshot, ctypes.byref(entry)):
                break
    finally:
        kernel.CloseHandle(snapshot)
    return parents


def stop_test_browser(game, frame, state):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = wintypes.HANDLE
    deadline = monotonic() + 13
    stopped = False
    while monotonic() < deadline and game.poll() is None:
        for pid, parent in browsers().items():
            if parent != game.pid:
                continue
            child = wintypes.HANDLE(kernel.OpenProcess(1, False, pid))
            try:
                if child and kernel.TerminateProcess(child, 1):
                    stopped = True
            finally:
                if child:
                    kernel.CloseHandle(child)
        frame()
        info = state()
        assert not info["ready"], "Browser reached ready before startup interruption"
        if stopped and info["revoked"]:
            return
    raise AssertionError("Browser startup was not interrupted")


def check(directory, case):
    cycles = {"lifecycle": 2, "stress": 100}.get(case, 0)
    configure(directory, idle=3 if cycles else 0)
    if case == "lazy":
        (directory / "Mods").mkdir()
        (directory / "Mods/plain.ini").write_text("[Constants]\nglobal $outfit = 0\n")
        run_case(directory, case, 0, False)
        return
    mod = directory / "Mods/Wardrobe"
    shutil.copytree(FIXTURE, mod)
    if cycles:
        other = directory / "Mods/Other"
        shutil.copytree(FIXTURE, other)
        ini = configparser.ConfigParser(allow_no_value=True, strict=False)
        ini.optionxform = str
        ini.read(other / "Wardrobe.ini")
        ini["KeyWardrobeMenu"]["key"] = "F7"
        with (other / "Wardrobe.ini").open("w") as file:
            ini.write(file)
    with (mod / "ui/theme.css").open("a") as css:
        css.write("\nbody::before { content: ''; position: fixed; inset: 0; background: #37d194; z-index: 4; pointer-events: none; }\n")
    if case in ("linked-mods", "linked-entry"):
        link = directory / "Mods" if case == "linked-mods" else mod / "ui"
        target = directory / "storage"
        link.rename(target)
        _winapi.CreateJunction(str(target), str(link))
    if case == "invalid":
        (mod / "ui/index.html").write_text('<button type="button" data-xxmi-action="unknown">Go</button>')
    interactive = case in ("pointer", "drag", "cancel", "focus", "capture")
    if interactive:
        shutil.copyfile(Path(__file__).with_name("pointer.css"), mod / "ui/theme.css")
        with (mod / "Wardrobe.ini").open("a") as ini:
            ini.write("\n[KeyMouse]\nkey = VK_LBUTTON\ntype = activate\nrun = CommandListChanged\n")
    if case == "policy":
        with (mod / "ui/index.html").open("a") as html:
            html.write("""<script>document.body.remove()</script>
                <img src="not-an-image.ini" onerror="document.body.remove()">
                <iframe src="other.html"></iframe>
                <meta http-equiv="refresh" content="0;url=https://other.invalid/">""")
        (mod / "ui/other.html").write_text("<p>unavailable</p>")
        (mod / "ui/other.ini").write_text("body {display:none}")
    if case == "oversize":
        (mod / "ui/large.css").write_bytes(b" " * (8 * 1024 * 1024 + 1))
    if case == "image":
        (mod / "ui/renamed.png").write_bytes(bytes.fromhex(
            "47494638396101000100800000000000ffffff2c00000000010001000002024401003b"))
    run_case(directory, case, cycles, interactive)
    if case == "drag":
        run_case(directory, "restart")
        ini = configparser.ConfigParser()
        ini.optionxform = str
        ini.read(mod / "Wardrobe.ini")
        ini["WebUIWardrobe"]["persist_position"] = "0"
        with (mod / "Wardrobe.ini").open("w") as file:
            ini.write(file)
        run_case(directory, "session", interactive=True)
        shutil.copyfile(FIXTURE / "Wardrobe.ini", mod / "Wardrobe.ini")
        run_case(directory, "restart")


def run_case(directory, case, cycles=0, interactive=False):
    env = {"XH_VISIBLE": "1", "WEBVIEW2_USER_DATA_FOLDER": str(directory / "profile")}
    if case == "missing":
        (directory / "empty").mkdir()
        env["WEBVIEW2_BROWSER_EXECUTABLE_FOLDER"] = str(directory / "empty")
    with patch.dict(os.environ, env), process([directory / "harness.exe", "warp", "step-input",
                                               "materials=0", "scenery=0"], directory) as (game, frames):
        wait_for(frames, "Ready for input")

        def state(command="status"):
            send(game, "webui " + command)
            return json.loads(frames.get(timeout=5))

        def frame(key=0):
            send(game, f"{key} 16")
            wait_for(frames, "Presented input")
            sleep(0.01)

        def pixel(x, y, color):
            with subprocess.Popen([Path(__file__).parent / "bin/pixel.exe", str(info["window"]),
                                   str(x), str(y), color]) as result:
                try:
                    deadline = monotonic() + 6
                    while result.poll() is None and monotonic() < deadline:
                        frame()
                    assert result.returncode == 0, state()
                finally:
                    if result.poll() is None:
                        result.kill()

        def until(predicate):
            deadline = monotonic() + 15
            while monotonic() < deadline:
                info = state()
                if predicate(info):
                    return info
                frame()
            raise AssertionError(info)

        if case == "lazy":
            for _ in range(10):
                frame()
            assert game.pid not in browsers().values()
            assert not (directory / "profile").exists()
            shutil.copytree(FIXTURE, directory / "Mods/Wardrobe")
            frame(121)
            until(lambda s: r"Mods\Wardrobe\Wardrobe.ini" in s)
            frame()
            assert game.pid not in browsers().values()
            assert not (directory / "profile").exists()
        if case == "occupied":
            assert state("occupy")["occupied"]
        if case == "visible":
            frame(117)
            frame()
            assert not state().get("active"), "Unmodified F6 is reserved by ZZMI"
        if case == "policy":
            policy = state("policy")
            assert policy["assets"] and policy["messages"], policy
        if case in ("pointer", "visible"):
            send(game, "webui cursor hidden")
        frame(191)
        if case == "exit":
            stop_test_browser(game, frame, state)
        info = until(lambda s: s.get("ready") or s.get("revoked"))
        if cycles:
            assert info["ready"], info
            counts = []
            for index in range(cycles):
                previous = info
                frame()
                frame(191)
                hidden = until(lambda s: s["suspended"] or not s["worker"])
                assert hidden["suspended"] and not hidden["ready"] and not hidden["captured"], hidden
                frame()
                frame(191)
                warm = until(lambda s: s["ready"] or s["revoked"])
                assert warm["ready"] and warm["generation"] > previous["generation"], warm
                assert warm["browser"] == previous["browser"], warm
                frame()
                frame(118)
                other = until(lambda s: s["ready"] or s["revoked"])
                assert other["source"].startswith("Mods\\Other\\") and other["generation"] > warm["generation"], other
                assert other["ready"] and not other["captured"]
                table = browsers()
                roots = {pid for pid, parent in table.items() if parent == game.pid}
                counts.append(len(roots) + sum(parent in roots for parent in table.values()))
                assert other["browser"] in roots
                frame()
                frame(121)
                closed = until(lambda s: not s["active"] and not s["worker"])
                assert closed["revoked"] and not closed["captured"], closed
                frame()
                if (index + 1) % 10 == 0:
                    print(index + 1, "cycles, process count", counts[-1], flush=True)
                frame(191)
                info = until(lambda s: s["ready"] or s["revoked"])
                assert info["ready"] and info["source"].startswith("Mods\\Wardrobe\\"), info
                assert info["generation"] > other["generation"] and not info["captured"]
            frame()
            frame(191)
            until(lambda s: s["suspended"])
            until(lambda s: not s["worker"])
            until(lambda s: game.pid not in browsers().values())
            if cycles >= 20:
                assert min(counts[-10:]) <= max(counts[:10]), counts
            print("Browser processes per cycle", min(counts), "to", max(counts))
        elif interactive:
            assert info["ready"], info
            down, up, move = 0x201, 0x202, 0x200
            def pointer(message, x, y, keys=0, passed=False):
                response = state(f"pointer {message} {x} {y} {keys}")
                assert response["passed"] == passed, (message, x, y, response)

            def observed(revision):
                def reached(s):
                    return s[r"Mods\Wardrobe\Wardrobe.ini"]["bindings"]["revision"]["value"] >= revision
                bindings = until(reached)[r"Mods\Wardrobe\Wardrobe.ini"]["bindings"]
                assert bindings["revision"]["value"] == revision, bindings
                return bindings

            def reload_panel():
                frame(121)
                until(lambda s: not s["active"] and not s["worker"])
                frame()
                frame(191)
                reopened = until(lambda s: s["ready"] or s["revoked"])
                assert reopened["ready"], reopened
                return reopened

            for _ in range(15):
                frame()
            if case == "session":
                pixel(1063, 84, "ff528c")
                pointer(down, 948, 54, 1)
                pointer(move, 60, 30, 1)
                pointer(up, 60, 30)
                pixel(175, 60, "ff528c")
                info = reload_panel()
                pixel(1063, 84, "ff528c")
                frame()
                frame(191)
            elif case == "drag":
                pointer(down, 948, 54, 1)
                pointer(move, 408, 176, 1)
                pixel(525, 205, "37d194")
                pointer(move, 460, 230, 1)
                pointer(up, 460, 230)
                pixel(575, 265, "37d194")
                pointer(move, 970, 122, passed=True)
                pointer(down, 475, 240, 1)
                send(game, "webui cursor confined")
                pointer(move, 640, 360, 1)
                pointer(up, 640, 360)
                send(game, "webui cursor visible")
                pointer(down, 482, 298, 1)
                pointer(up, 482, 298)
                assert observed(1)["outfit"]["value"] == 1
                pointer(down, 475, 240, 1)
                pointer(move, -40, -20, 1)
                pointer(up, -40, -20)
                pixel(175, 60, "ff528c")
                pointer(down, 262, 98, 1)
                pointer(up, 262, 98)
                until(lambda s: s["revoked"] and not s["worker"])
                frame()
                frame(191)
                info = until(lambda s: s["ready"] or s["revoked"])
                assert info["ready"], info
                pixel(175, 60, "ff528c")
                info = reload_panel()
                pixel(175, 60, "ff528c")
                pointer(down, 60, 30, 1)
                pointer(move, 460, 230, 1)
                pointer(up, 460, 230)
                pixel(575, 265, "ff528c")
                frame()
                frame(191)
            else:
                if case == "pointer":
                    for cursor in ("hidden", "confined"):
                        send(game, "webui cursor " + cursor)
                        pointer(move, 970, 122, passed=True)
                        pointer(0x20A, 970, 122, (-120 & 65535) << 16, True)
                        pointer(down, 970, 122, 1, True)
                        pointer(up, 970, 122, passed=True)
                        frame()
                        assert state()["ready"]
                    send(game, "webui cursor visible")
                    assert state()["generation"] == info["generation"]
                pointer(down, 500, 200, 1, True)
                pointer(move, 970, 122, 1, True)
                pointer(up, 970, 122, passed=True)
                pointer(move, 970, 122)
                pointer(down, 970, 122, 1)
                frame(1)
                assert state()[r"Mods\Wardrobe\Wardrobe.ini"]["bindings"]["revision"]["value"] == 0
                if case == "capture":
                    pointer(0x215, 0, 0)
                    frame(1)
                    assert state()[r"Mods\Wardrobe\Wardrobe.ini"]["bindings"]["revision"]["value"] == 0
                    pointer(up, 700, 200)
                frame()
                if case == "pointer":
                    pointer(up, 970, 122)
                    assert observed(1)["outfit"]["value"] == 1
                    send(game, "webui cursor hidden")
                    pointer(move, 970, 122, passed=True)
                    pointer(down, 970, 122, 1, True)
                    send(game, "webui cursor visible")
                    pointer(up, 970, 122, passed=True)
                    # Grab the 0.75 thumb. Pressing the track can commit a separate jump.
                    pointer(down, 1139, 177, 1)
                    frame()
                    send(game, "webui cursor confined")
                    pointer(move, 700, 220, 1)
                    frame()
                    pointer(up, 700, 220)
                    assert observed(2)["intensity"]["value"] == 0
                    send(game, "webui cursor visible")
                    assert state()["generation"] == info["generation"]
                    pointer(move, 700, 220, passed=True)
                    pointer(down, 1070, 122, 1)
                    pointer(up, 1070, 122)
                    reset = observed(3)
                    assert reset["intensity"]["value"] == 0.75 and reset["outfit"]["value"] == 0
                    pointer(0x204, 970, 122, 2, True)
                    pointer(0x205, 970, 122, passed=True)
                    pointer(0x20A, 1010, 122, (-120 & 65535) << 16)
                    pointer(0x20A, 500, 122, 120 << 16, True)
                    pointer(down, 1150, 122, 1)
                    pointer(up, 1150, 122)
                elif case == "cancel":
                    frame(191)
                    pointer(up, 700, 200)
                elif case == "focus":
                    pointer(0x1C, 0, 0)
                until(lambda s: s["revoked"])
                pointer(down, 970, 122, 1, True)
                frame(1)
                observed(4 if case == "pointer" else 1)
                pointer(up, 970, 122, passed=True)
        elif case == "lazy":
            assert info["ready"] and game.pid in browsers().values(), info
            frame()
            frame(191)
        elif case == "restart":
            assert info["ready"], info
            pixel(575, 265, "ff528c")
            frame()
            frame(191)
        elif case in ("visible", "policy", "linked-mods"):
            assert info["ready"], {k: v for k, v in info.items() if not isinstance(v, dict)}
            pixel(1050, 145, "37d194")
            assert state()["ready"]
            frame()
            frame(191)
        else:
            assert info["revoked"] and info["failure"] < 0, info
        until(lambda s: s.get("revoked") and not s["worker"])
        frame()
        game.stdin.close()
        assert game.wait(timeout=10) == 0
        print(case, "passed")


if __name__ == "__main__":
    for case in sys.argv[1:] or ["lazy", "visible", "policy", "linked-mods", "linked-entry",
                                "invalid", "oversize", "image", "occupied", "missing", "exit",
                                "pointer", "drag", "cancel", "focus", "capture", "lifecycle"]:
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            shutil.copy2(CPU / "bin/harness.exe", directory)
            shutil.copy2(ROOT / "x64/Release/d3d11.dll", directory)
            for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
                shutil.copy2(ROOT / "Dependencies" / name, directory)
            try:
                check(directory, case)
            finally:
                for link in (directory / "Mods", directory / "Mods/Wardrobe/ui"):
                    if link.is_junction():
                        link.rmdir()
                        break
                deadline = monotonic() + 30
                profile = directory / "profile"
                while profile.exists():
                    try:
                        shutil.rmtree(profile)
                    except OSError as error:
                        if error.winerror not in (5, 32, 145) or monotonic() > deadline:
                            raise
                        sleep(0.25)
