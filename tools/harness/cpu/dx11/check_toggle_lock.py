"""Exercise mod key bindings on WARP using the Desktop channel to observe their effects."""

from contextlib import contextmanager
import json
from pathlib import Path
from queue import Empty, Queue
import shutil
import subprocess
import sys
import tempfile
from threading import Thread
from time import monotonic


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
F1, F2, F3, F4, F5, F6, F7 = range(0x70, 0x77)
LEFT_CLICK = 0x01
RELOAD = 0x79
EVENT_TOGGLE_LOCK_BLOCKED = 3


@contextmanager
def process(args, directory, *, stderr_only=False):
    with subprocess.Popen(args, cwd=directory, stdin=subprocess.PIPE,
                          stdout=subprocess.DEVNULL if stderr_only else subprocess.PIPE,
                          stderr=subprocess.PIPE if stderr_only else subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace") as proc:
        lines = Queue()

        def read_lines():
            for line in (proc.stderr if stderr_only else proc.stdout):
                lines.put(line.rstrip())

        Thread(target=read_lines, daemon=True).start()
        try:
            yield proc, lines
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()


def send(proc, command):
    proc.stdin.write(command + "\n")
    proc.stdin.flush()


def wait_for(lines, expected):
    deadline = monotonic() + 10
    seen = []
    while (remaining := deadline - monotonic()) > 0:
        try:
            line = lines.get(timeout=remaining)
        except Empty:
            break
        if line.startswith(expected):
            return
        seen.append(line)
    raise AssertionError(f"no {expected!r}: {seen}")


def check(directory):
    mod = directory / "Mods/Character/Main Costume"
    user_config = mod / "user_keys.ini"
    (directory / "d3dx.ini").write_text(f"""[System]
skip_early_includes_load = 0
config_initialization_delay = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Desktop]
channel = 1
[Include]
include_recursive = Mods
exclude_recursive = {user_config.name}
exclude_recursive = DISABLED*
user_config = {user_config.relative_to(directory)}
""")
    marker = mod / "nhd.toggle-lock"
    nested = mod / "nested"
    nested.mkdir(parents=True)
    marker.touch()
    (mod / "global.ini").write_text(r"""namespace =
[KeyGlobal]
key = F6
$\appearance\outfit = 9
""")
    user_config.write_text(r"""[KeyUserConfig]
key = F5
$\appearance\user_key = 1
""")
    (nested / "mod.ini").write_text("""namespace = appearance
[Constants]
global $visible = 1
global $outfit = 0
global $held = 0
global $delayed = 0
global $clicks = 0
global $user_key = 0
[KeyCycle]
key = F1
back = F2
type = cycle
smart = false
condition = $visible
$outfit = 1, 2, 3
[KeyHold]
key = F3
type = hold
$held = 1
[KeyDelay]
key = F4
delay = 100
$delayed = 1
[KeyGuiClick]
key = VK_LBUTTON
condition = $visible
run = CommandListGuiClick
[CommandListGuiClick]
$clicks = $clicks + 1
""")
    peer = mod.parent / "Main Costume Copy"
    peer.mkdir()
    (peer / "mod.ini").write_text("""namespace = peer
[Constants]
global $outfit = 0
[KeyCycle]
key = F1
$outfit = 1
""")

    with process([directory / "harness.exe", "warp", "step-input", "materials=0", "scenery=0"],
                 directory) as (game, frames):
        wait_for(frames, "Ready for input")
        with process([HERE / "bin/client.exe", str(game.pid), "--log", directory / "client.log"],
                     directory) as (client, responses):
            wait_for(responses, "  connected in")
            key = 0
            blocked_events = 0

            def take_blocked_events():
                nonlocal blocked_events
                count = blocked_events
                blocked_events = 0
                return count

            def present(vk, ms=0):
                nonlocal key
                key = vk
                send(game, f"{vk} {ms}")
                wait_for(frames, "Presented input")

            def tap(vk):
                present(vk)
                present(0)

            def request(command, expected):
                nonlocal blocked_events
                send(client, command)
                deadline = monotonic() + 10
                while monotonic() < deadline:
                    present(key)
                    try:
                        line = responses.get(timeout=0.02)
                    except Empty:
                        continue
                    if line.startswith("{"):
                        reply = json.loads(line)
                        if reply["type"] == "Event":
                            if reply["message"]["kind"] == EVENT_TOGGLE_LOCK_BLOCKED:
                                blocked_events += 1
                            continue
                        assert reply["type"] == expected, reply
                        return reply["message"]
                raise AssertionError(f"no reply to {command}")

            def expect(label, **values):
                want = {f"$\\appearance\\{name}": value for name, value in values.items() if name != "peer"}
                if "peer" in values:
                    want[r"$\peer\outfit"] = values["peer"]
                reply = request("get " + " ".join(want), "VarsReply")
                got = {entry["name"]: entry["value"] for entry in reply["values"] if entry["exists"]}
                assert got == want, f"{label}: got {got}, want {want}"

            locked_directory = str(mod.relative_to(directory))

            def set_lock(locked, path=locked_directory):
                want = {"directory": path, "locked": locked}
                got = request(f'set-lock {int(locked)} "{path}"', "ToggleLockApplied")
                assert got == want, (got, want)

            assert request("get-locks", "ToggleLocks") == {"directories": []}
            tap(LEFT_CLICK)
            expect("the legacy file has no effect on a new session", clicks=1)
            set_lock(True, locked_directory.upper())
            for invalid in ("", r"C:\Mods", r"\Mods", r"Mods\..\Peer", r"Mods\.\Peer",
                            "Mods\\", r"Mods\\Peer", "Mods/Peer"):
                reply = request(f'set-lock 1 "{invalid}"', "Error")
                assert reply["code"] == "INVALID_DIRECTORY", reply
            assert request("get-locks", "ToggleLocks") == {"directories": [locked_directory.upper()]}

            tap(F1)
            expect("shared forward key only reaches the unlocked mod", outfit=0, peer=1)
            assert take_blocked_events() == 1
            tap(F6)
            expect("global key retains its source folder under lock", outfit=0)
            bindings = request("keys", "KeyBindingsReply")["bindings"]
            source = str((mod / "global.ini").relative_to(directory))
            assert any(b["iniPath"] == source and b["toggleLocked"] for b in bindings), bindings
            assert take_blocked_events() == 1
            tap(F2)
            tap(LEFT_CLICK)
            tap(F5)
            expect("reverse, menu click and user config key are blocked", outfit=0, clicks=1, user_key=0)
            assert take_blocked_events() == 3

            request(r"set $\appearance\visible 0", "VarsApplied")
            tap(F1)
            tap(F2)
            tap(LEFT_CLICK)
            expect("blocked keys whose condition is false do not emit an event", outfit=0, clicks=1)
            assert take_blocked_events() == 0
            request(r"set $\appearance\visible 1", "VarsApplied")

            set_lock(False)
            tap(F6)
            expect("global key can still address the named variable", outfit=9)
            tap(F1)
            expect("forward cycle starts at its first entry after unlock", outfit=1)
            tap(F2)
            tap(LEFT_CLICK)
            tap(F5)
            expect("reverse, menu click and user config key resume", outfit=3, clicks=2, user_key=1)
            assert take_blocked_events() == 0

            present(F3)
            expect("hold starts unlocked", held=1)
            set_lock(True)
            expect("lock does not end an active hold", held=1)
            present(0)
            expect("active hold releases under lock", held=0)
            assert take_blocked_events() == 0
            present(F3)
            present(F3)
            expect("new hold is blocked", held=0)
            present(0)
            expect("holding or releasing a blocked key does not repeat the event", held=0)
            assert take_blocked_events() == 1

            tap(F4)
            expect("brief tap of a delayed key under lock does not emit an event", delayed=0)
            assert take_blocked_events() == 0
            present(F4)
            set_lock(False)
            present(F4, 150)
            expect("press made under lock is discarded", delayed=0)
            assert take_blocked_events() == 1
            present(0)
            present(F4)
            set_lock(True)
            present(F4, 150)
            set_lock(False)
            present(F4, 150)
            expect("lock at the delay deadline cancels the queued press", delayed=0)
            assert take_blocked_events() == 1
            present(0)
            present(F4)
            present(F4, 150)
            expect("a fresh delayed press works unlocked", delayed=1)
            assert take_blocked_events() == 0

            set_lock(True)
            var = r"$\appearance\outfit"
            reply = request(f"set {var} 7", "VarsApplied")
            assert reply["values"] == [{"name": var, "exists": True, "value": 7}], reply
            tap(F1)
            expect("the applied Desktop value survives a locked key press", outfit=7)
            assert take_blocked_events() == 1

        with process([HERE / "bin/client.exe", str(game.pid), "--log", directory / "client.log"],
                     directory) as (client, responses):
            wait_for(responses, "  connected in")
            assert request("get-locks", "ToggleLocks") == {"directories": [locked_directory]}
            tap(RELOAD)
            tap(F1)
            expect("lock survives configuration reload and remains in effect", outfit=0)
            assert request("get-locks", "ToggleLocks") == {"directories": [locked_directory]}

            def check_path(folder):
                tap(RELOAD)
                tap(F1)
                tap(F6)
                expect(f"keys in {folder.name} remain blocked", outfit=0)
                assert request("get-locks", "ToggleLocks") == {"directories": [str(folder.relative_to(directory))]}

            renamed = mod.rename(mod.with_name("Renamed"))
            check_path(renamed)
            disabled = renamed.rename(mod.with_name("DISABLED Renamed"))
            tap(RELOAD)
            assert request("get-locks", "ToggleLocks") == {"directories": [str(renamed.relative_to(directory))]}
            moved = disabled.rename(directory / "Mods/Moved")
            renamed.mkdir()
            (renamed / "replacement.ini").write_text(r"""[KeyReplacement]
key = F7
$\appearance\outfit = 8
""")
            check_path(moved)
            tap(F7)
            expect("another mod at the former path is not locked", outfit=8)
            group = moved.parent / "New Group"
            group.mkdir()
            moved = moved.rename(group / moved.name)
            check_path(moved)
            group = group.rename(group.with_name("Renamed Group"))
            moved = group / moved.name
            check_path(moved)
            replacement = group / "Update"
            shutil.copytree(moved, replacement)
            moved.rename(directory / "Backup")
            replacement.rename(moved)
            check_path(moved)
            check_path(moved.rename(group / "Updated"))


if __name__ == "__main__":
    dll = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "x64/Release/d3d11.dll"
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        shutil.copy2(HERE / "bin/harness.exe", directory)
        shutil.copy2(dll, directory / "d3d11.dll")
        for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
            shutil.copy2(ROOT / "Dependencies" / name, directory)
        check(directory)
    print("Toggle lock checks passed")
