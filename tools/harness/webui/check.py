"""Check the actual importer on WARP with the test-only Probe.targets endpoint."""

import configparser
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from queue import Empty
from time import monotonic


ROOT = Path(__file__).resolve().parents[3]
FIXTURE = ROOT / "testdata/webui/Wardrobe"
CPU = ROOT / "tools/harness/cpu/dx11"
sys.path.insert(0, str(CPU))
from check_toggle_lock import process, send, wait_for


def configure(directory, enabled=None, desktop=False, idle=0):
    setting = "" if enabled is None else f"enable_web_ui = {int(enabled)}"
    (directory / "d3dx.ini").write_text(f"""[System]
{setting}
web_ui_idle_seconds = {idle}
skip_early_includes_load = 0
config_initialization_delay = -1
[Hunting]
reload_config = no_modifiers VK_F10
[Desktop]
channel = {int(desktop)}
[Include]
include_recursive = Mods
user_config = user.ini
""")


def run(directory, enabled, commands):
    configure(directory, enabled)
    result = subprocess.run(
        [directory / "harness.exe", "warp", "step-input", "materials=0", "scenery=0"],
        input="\n".join(commands) + "\n", capture_output=True, text=True, errors="replace",
        cwd=directory, timeout=45,
    )
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    return [json.loads(line) for line in result.stdout.splitlines() if line.startswith("{")]


def check_config(directory):
    mods = directory / "Mods"
    shutil.copytree(FIXTURE, mods / "Wardrobe")
    source = (FIXTURE / "Wardrobe.ini").read_text()
    mixed = configparser.RawConfigParser()
    mixed.optionxform = str
    mixed.read_string(source)
    panel = mixed["WebUIWardrobe"]
    panel["range.intensity"] = "0, 1, 0.25"
    for key in list(panel):
        prefix, dot, alias = key.partition(".")
        panel[prefix.upper() + dot + alias] = panel.pop(key)
    with (mods / "other.ini").open("w") as output:
        output.write("namespace = Other\n")
        mixed.write(output)
    (mods / "grant.ini").write_text("[System]\nenable_web_ui = 1\n")
    for name in ("first", "second"):
        (mods / f"{name}.ini").write_text("namespace = shared\n" + source)
    for name, field in {
        "missing": "bind.intensity = $absent",
        "foreign": r"action.reset = CommandList\Other\Reset",
        "offgrid": "range.intensity = 0, 1, 0.3",
        "collapsed": "range.intensity = 8388609.5, 8388610.5, 1",
        "roundtrip": "range.intensity = 8388608.5, 8388609.5, 1",
        "alias": "action.Other = CommandListReset",
        "collision": "bind.intensity = $outfit",
        "escape": "entry = ../private/index.html",
        "duplicates": "choices.outfit = 1, 1",
        "invalid": "range.intensity = 0, 1, nan",
    }.items():
        ini = configparser.RawConfigParser()
        ini.optionxform = str
        ini.read_string(source)
        key, value = field.split(" = ")
        ini["WebUIWardrobe"][key] = value
        with (mods / f"{name}.ini").open("w") as output:
            ini.write(output)
    (mods / "duplicate.ini").write_text(source + "\n[WebUIWardrobe]\nversion = 1\n")
    locked = configparser.RawConfigParser()
    locked.read_string(source)
    del locked["Constants"]["global persist $outfit"]
    locked["Constants"]["global locked $outfit"] = "0"
    with (mods / "locked.ini").open("w") as output:
        locked.write(output)
    for case, effect in {
        "post": "post $outfit = 1",
        "foreignwrite": r"$\Other\outfit = 1",
        "foreignread": r"$revision = $\Other\outfit",
        "cycle": "run = CommandListReset",
        "nested": "run = CommandListUnsafe\n[CommandListUnsafe]\nif $outfit == 1\nx = 1\nendif",
        "dynamic": "[Constants]\nCommandListChanged = ref CommandListReset",
    }.items():
        (mods / f"{case}.ini").write_text(source + "\n" + effect + "\n")
    (mods / "redeclared.ini").write_text("[Constants]\nglobal $outfit = 0\n" + source)
    (mods / "conflict.ini").write_text(source + """
[WebUISecond]
version = 1
entry = ui/index.html
size = 100, 100
visible = $menu_open
""")
    assert run(directory, False, ["webui state"]) == [{}]
    state, reloaded = run(directory, True, ["webui state", "121 0", "0 0", "webui state"])
    assert state == reloaded, (state, reloaded)
    assert set(state) == {r"Mods\Wardrobe\Wardrobe.ini", "Other"}, state
    for namespace, panel in state.items():
        prefix = "$\\" + namespace.lower() + "\\"
        assert panel["visible"] == prefix + "menu_open"
        assert panel["bindings"]["outfit"]["name"] == prefix + "outfit"
        assert panel["bindings"]["outfit"]["choices"] == [0, 1, 2]
        assert panel["bindings"]["intensity"]["ticks"] == (4 if namespace == "Other" else 20)
        assert panel["bindings"]["intensity"]["callback"]
        assert not panel["bindings"]["revision"]["callback"]
        assert panel["actions"] == ["reset"]
    assert state["Other"]["source"] == r"Mods\other.ini"


def check_runtime(directory):
    mod = directory / "Mods/Wardrobe"
    shutil.copytree(FIXTURE, mod)
    with (mod / "Wardrobe.ini").open("a") as ini:
        ini.write("""
[KeyHold]
key = F2
type = hold
$outfit = 2

[KeyExternal]
key = F3
type = activate
$outfit = 1

[KeyTransition]
key = F4
type = activate
transition = 60000
$outfit = 2
""")
    commands = ["191 0", "0 0", "webui {}"]

    def enqueue(seq, control, value=None, revision=1):
        request = {"seq": seq, "id": control}
        if value is not None:
            request.update(value=value, revision=revision)
        commands.append("webui " + json.dumps(request))

    enqueue(1, 0, 15)
    enqueue(2, 0, 10)
    enqueue(3, 1, 2)
    enqueue(3, 1, 2)
    enqueue(4, 1, 3, 2)
    enqueue(5, 2, 3)
    commands += ["0 0", "webui {}", "webui state"]
    enqueue(6, 0)
    commands += ["0 0", "webui {}", "webui state"]
    enqueue(7, 1, 2, 3)
    commands += ["114 0", "webui {}", "0 0"]
    enqueue(8, 0)
    commands += ["113 0", "webui {}", "webui state", "0 0"]
    enqueue(9, 0)
    commands += ["121 0", "0 0", "webui {}", "webui state", "191 0", "0 0", "webui {}"]
    replies = run(directory, True, commands)
    assert replies[0].get("document"), replies
    assert sum(bool(r.get("accepted")) for r in replies) == 10, replies
    results = [event for reply in replies for event in reply.get("results", [])]
    assert results == [[1, "unchanged"], [2, "applied"], [3, "applied"], [3, "applied"],
                       [4, "invalid"], [5, "invalid"], [6, "applied"], [7, "conflict"],
                       [8, "locked"]], results
    ns = r"Mods\Wardrobe\Wardrobe.ini"
    states = [{k: v["value"] for k, v in reply[ns]["bindings"].items()} for reply in replies if ns in reply]
    assert states == [
        dict(outfit=2, intensity=0.5, revision=2),
        dict(outfit=0, intensity=0.75, revision=3),
        dict(outfit=2, intensity=0.75, revision=3),
        dict(outfit=1, intensity=0.75, revision=0),
    ], states
    assert replies[-3] == {} and replies[-1]["document"] != replies[0]["document"]
    restored, = run(directory, True, ["webui state"])
    assert restored[ns]["bindings"]["outfit"]["value"] == 1
    commands = ["191 0", "0 0", "115 0"]
    enqueue(1, 0)
    commands += ["0 0", "webui {}"]
    accepted, rejected = run(directory, True, commands)
    assert accepted["accepted"] and rejected["results"] == [[1, "locked"]]
    commands = ["191 0", "0 0"]
    enqueue(1, 0)
    commands.append('webui {"sync":true}')
    enqueue(3, 0)
    enqueue(2, 0)
    commands += ["0 0", "webui {}", "webui state"]
    *_, response, state = run(directory, True, commands)
    assert response["results"] == [[1, "applied"], [1, "resync"], [1, "resync"], [2, "applied"]]
    assert state[ns]["bindings"]["revision"]["value"] == 2

    commands = ["191 0", "0 0"]
    for sequence in range(1, 66):
        enqueue(sequence, 0)
    commands += ["0 0", "webui {}", "webui state"]
    *requests, response, state = run(directory, True, commands)
    assert [r["accepted"] for r in requests] == [True] * 64 + [False]
    assert len(response["results"]) == 8 and state[ns]["bindings"]["revision"]["value"] == 8


def check_trial(directory):
    configure(directory, desktop=True)
    shutil.copytree(FIXTURE, directory / "Mods/Wardrobe")
    with process([directory / "harness.exe", "warp", "step-input", "materials=0", "scenery=0"],
                 directory) as (game, frames):
        wait_for(frames, "Ready for input")

        def frame(key=0):
            send(game, f"{key} 0")
            wait_for(frames, "Presented input")

        def query(command):
            send(game, "webui " + command)
            return json.loads(frames.get(timeout=10))

        with process([CPU / "bin/client.exe", str(game.pid), "--log", directory / "client.log"],
                     directory) as (client, replies):
            wait_for(replies, "  connected in")

            def trial(command):
                send(client, command)
                deadline = monotonic() + 10
                while monotonic() < deadline:
                    frame()
                    try:
                        line = replies.get(timeout=0.03)
                    except Empty:
                        continue
                    if line.startswith("{"):
                        reply = json.loads(line)
                        if reply["type"] == "Event":
                            continue
                        assert reply["type"] == "TrialState", reply
                        return reply["message"]["status"]
                raise AssertionError(command)

            frame(191)
            frame()
            assert trial(r"trial 42 30000 $\mods\wardrobe\wardrobe.ini\outfit 2") == 1
            query('{"seq":1,"id":0}')
            frame()
            assert query("{}")["results"] == [[1, "locked"]]
            assert trial("end-trial 42") == 2
            state = query("state")[r"Mods\Wardrobe\Wardrobe.ini"]["bindings"]
            assert state["outfit"]["value"] == 0 and state["revision"]["value"] == 0, state


def check_dx12(directory):
    bin_dir = ROOT / "tools/harness/dx12/bin"
    shutil.copytree(bin_dir / "fake_nvapi", directory / "fake_nvapi")
    mod = directory / "Mods/Wardrobe"
    shutil.copytree(FIXTURE, mod)
    with (mod / "Wardrobe.ini").open("a") as ini:
        ini.write("\n[Constants]\n$menu_open = 1\n")
    subprocess.run([sys.executable, ROOT / "tools/harness/common/make_ini.py", directory / "d3dx.ini",
                    "Loader.target=harness.exe", "Loader.require_admin=false",
                    "System.config_initialization_delay=-1", "Desktop.channel=0"], check=True)
    for markers in (False, True):
        args = [directory / "harness.exe", "webui", "frames=118", "meshes=64", "generated=2"]
        if markers:
            args.append("markers=1")
        result = subprocess.run(args, cwd=directory, capture_output=True, text=True, errors="replace", timeout=60)
        assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
        events = {}
        for line in result.stdout.splitlines():
            if line.startswith("webui "):
                _, event, payload = line.split(" ", 2)
                events[event] = json.loads(payload)
        assert events["request"].get("accepted"), events
        for event, expected in (("repeat", 0), ("boundary", int(markers)), ("present", 1)):
            state, = events[event].values()
            assert state["bindings"]["revision"]["value"] == expected, (event, markers, events)


if __name__ == "__main__":
    dll = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "x64/Release/d3d11.dll"
    for check in (check_config, check_runtime, check_trial, check_dx12):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            harness = ROOT / "tools/harness/dx12" if check is check_dx12 else CPU
            shutil.copy2(harness / "bin/harness.exe", directory)
            shutil.copy2(dll, directory / "d3d11.dll")
            for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
                shutil.copy2(ROOT / "Dependencies" / name, directory)
            check(directory)
        print(check.__name__, "passed")
