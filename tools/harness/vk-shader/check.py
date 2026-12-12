import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time


HERE = Path(__file__).resolve().parent
STAGES = ("vs", "ps", "gs", "hs", "ds", "cs")
STAGE_MACROS = dict(zip(STAGES, ("VERTEX", "PIXEL", "GEOMETRY", "HULL", "DOMAIN", "COMPUTE")))
REGISTER_RANGES = ((0, 16), (16, 16), (32, 128), (160, 64))
REGISTER_PREFIXES = ("cb", "s", "t", "u")
SHADER_LINE = re.compile(r"^\s*(vs|ps|gs|hs|ds|cs)\s*=\s*(.+?\.hlsl)\s*(?:;.*)?$", re.IGNORECASE)
GOOGLE_DECORATIONS = {"UserSemantic", "HlslSemanticGOOGLE", "UserTypeGOOGLE", "HlslCounterBufferGOOGLE", "CounterBuffer"}
ATOMIC_FORMATS = {"R32ui", "R32i", "R32f"}
FORMAT_CAPABILITIES = {
    "OpImageRead": "StorageImageReadWithoutFormat",
    "OpImageWrite": "StorageImageWriteWithoutFormat",
}


def disabled(name):
    return name.lower().startswith("disabled")


def walk_error(error):
    raise error


def collect_jobs(root):
    jobs = {}
    visited = set()
    for directory, folders, files in os.walk(root, followlinks=True, onerror=walk_error):
        directory = Path(directory)
        real_directory = directory.resolve()
        if real_directory in visited:
            folders.clear()
            continue
        visited.add(real_directory)
        folders[:] = sorted(name for name in folders if not disabled(name))
        for name in sorted(files):
            ini = directory / name
            if disabled(name) or ini.suffix.lower() != ".ini":
                continue
            data = ini.read_bytes()
            encoding = "utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
            for line in data.decode(encoding, errors="surrogateescape").splitlines():
                match = SHADER_LINE.match(line)
                if not match:
                    continue
                stage, path = match.groups()
                stage = stage.lower()
                path = Path(path)
                # ResolveConfigFilePath appends shader names to the INI directory, including a leading slash.
                if path.root and not path.drive:
                    path = Path(*path.parts[1:])
                shader = Path(os.path.abspath(ini.parent / path))
                if any(disabled(part) for part in relative_path(shader, root).parts):
                    continue
                jobs.setdefault((shader.resolve(), stage), (shader, stage))
    return sorted(jobs.values())


def relative_path(path, root):
    return path.relative_to(root) if path.is_relative_to(root) else path


def run_tool(args, workdir):
    result = subprocess.run(args, cwd=workdir, capture_output=True, encoding="utf-8", errors="replace", timeout=60)
    if result.returncode:
        lines = [line.strip() for line in (result.stderr + "\n" + result.stdout).splitlines() if line.strip()]
        first_error = next((line for line in lines if re.search(r"\berror(?: [a-z]+\d+)?:", line, re.I)), None)
        raise ValueError(first_error or (lines[0] if lines else f"{args[0].name} exited with {result.returncode}"))
    return result.stdout


def find_fxc():
    kits = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits/10/bin"
    versions = {tuple(map(int, path.parents[1].name.split("."))): path
                for path in kits.glob("*/x64/fxc.exe") if re.fullmatch(r"\d+(?:\.\d+)+", path.parents[1].name)}
    if not versions:
        raise FileNotFoundError(f"Could not find x64 fxc.exe under {kits}")
    return versions[max(versions)]


def fxc_bindings(listing):
    lines = iter(listing.splitlines())
    for line in lines:
        if line.strip() == "// Resource Bindings:":
            break
    else:
        return {}

    header = next((line for line in lines if line.strip() != "//"), "")
    if header.split() != ["//", "Name", "Type", "Format", "Dim", "HLSL", "Bind", "Count"]:
        raise ValueError(f"Unexpected FXC resource table header: {header}")
    if not re.fullmatch(r"//[\s-]+", next(lines, "")):
        raise ValueError("Missing FXC resource table separator")
    bindings = {}
    for line in lines:
        if line.strip() == "//" or not line.startswith("//"):
            break
        row = re.fullmatch(r"//\s+(\S+)\s+.+?\s+(cb|[stu])(\d+)\s+(\d+)\s*", line)
        if not row or int(row[4]) < 1:
            raise ValueError(f"Invalid FXC resource binding row: {line}")
        name, prefix, register, _ = row.groups()
        first_register = int(register)
        # FXC can list individual array elements and omit unused leading elements.
        element = re.fullmatch(r"(.+)\[(\d+)\]", name)
        if element:
            name = element[1]
            first_register -= int(element[2])
        bindings.setdefault(name, f"{prefix}{first_register}")
    return bindings


@dataclass
class JobResult:
    matched: int = 0
    mismatches: list = field(default_factory=list)
    spirv_only: list = field(default_factory=list)
    fxc_only: int = 0
    fxc_error: str = ""
    error: str = ""


def compare_registers(resources, fxc, result):
    seen = set()
    for resource in resources:
        name = resource["name"]
        spirv = REGISTER_PREFIXES[resource["cls"]] + str(resource["reg"])
        seen.add(name)
        if name not in fxc:
            result.spirv_only.append((name, spirv))
        elif fxc[name] != spirv:
            result.mismatches.append(f"register mismatch {name}: fxc {fxc[name]}, spirv {spirv}")
        else:
            result.matched += 1
    result.fxc_only = len(fxc.keys() - seen)


def instructions(disassembly):
    for line in disassembly.splitlines():
        words = line.split()
        if not words or words[0].startswith(";"):
            continue
        if words[1:2] == ["="]:
            result, _, opcode, *operands = words
        else:
            opcode, *operands = words
            result = None
        yield opcode, result, operands


def check_spirv(disassembly):
    code = list(instructions(disassembly))
    images = {result: (args[5], args[6]) for op, result, args in code if op == "OpTypeImage"}
    pointers = {result: args[1] for op, result, args in code if op == "OpTypePointer"}
    image_types = images.keys() | pointers.keys()
    value_types = {
        result: args[0] for op, result, args in code
        if result and args and not op.startswith("OpType") and args[0] in image_types
    }
    atomic_images = set()
    required_capabilities = set()
    capabilities = Counter()
    binding = {}
    descriptor_set = {}
    for op, _, args in code:
        if op == "OpExtension" and args[0].startswith('"SPV_GOOGLE'):
            raise ValueError(f"Unexpected SPIR-V extension {args[0]}")
        if op in {"OpDecorate", "OpDecorateId", "OpDecorateString", "OpDecorateStringGOOGLE",
                  "OpMemberDecorate", "OpMemberDecorateString", "OpMemberDecorateStringGOOGLE"}:
            decoration = args[2] if op.startswith("OpMember") else args[1]
            if decoration in GOOGLE_DECORATIONS:
                raise ValueError(f"Unexpected SPIR-V decoration {decoration}")
        if op == "OpCapability":
            capabilities[args[0]] += 1
        elif op == "OpImageTexelPointer":
            image_type = pointers[value_types[args[1]]]
            atomic_images.add(image_type)
        elif op in FORMAT_CAPABILITIES:
            image = args[1] if op == "OpImageRead" else args[0]
            if images[value_types[image]] == ("2", "Unknown"):
                required_capabilities.add(FORMAT_CAPABILITIES[op])
        elif op == "OpDecorate" and args[1] == "Binding":
            binding[args[0]] = int(args[2])
        elif op == "OpDecorate" and args[1] == "DescriptorSet":
            descriptor_set[args[0]] = int(args[2])

    for image_type, (sampled, image_format) in images.items():
        if image_type in atomic_images:
            if image_format not in ATOMIC_FORMATS:
                raise ValueError(f"Atomic image {image_type} has format {image_format}")
        elif sampled == "2" and image_format != "Unknown":
            raise ValueError(f"Storage image {image_type} has format {image_format}, expected Unknown")
    for capability in FORMAT_CAPABILITIES.values():
        expected = int(capability in required_capabilities)
        if capabilities[capability] != expected:
            raise ValueError(f"Expected {expected} declarations of {capability}, found {capabilities[capability]}")
    if binding.keys() != descriptor_set.keys() or any(value != 0 for value in descriptor_set.values()):
        raise ValueError("SPIR-V resources must have a binding in descriptor set 0")
    return Counter(binding.values()), required_capabilities


def check_reflection(info, stage, bindings, capabilities):
    stage_index = STAGES.index(stage)
    if type(info["stage"]) is not int or info["stage"] != stage_index:
        raise ValueError(f"Reflection stage does not match {stage}")
    for operation, capability in FORMAT_CAPABILITIES.items():
        key = "read_without_format" if operation == "OpImageRead" else "write_without_format"
        if info[key] is not (capability in capabilities):
            raise ValueError(f"Reflection {key} does not match SPIR-V")
    reflected = Counter()
    for resource in info["resources"]:
        binding, cls, register = (resource[key] for key in ("binding", "cls", "reg"))
        if any(type(value) is not int for value in (binding, cls, register)) or not 0 <= cls < len(REGISTER_RANGES):
            raise ValueError(f"Invalid resource register mapping {resource}")
        base, count = REGISTER_RANGES[cls]
        if not 0 <= register < count or binding != 256 * stage_index + base + register:
            raise ValueError(f"Binding {binding} does not map to {stage} class {cls} register {register}")
        reflected[binding] += 1
    if reflected != bindings:
        raise ValueError("Reflected bindings do not match SPIR-V resources")


def check_job(job, index, workdir, tool, dxc, fxc, val, dis):
    shader, stage = job
    spv = workdir / f"{index:04d}-{stage}.spv"
    reflection = spv.with_suffix(".json")
    listing = spv.with_suffix(".asm")
    result = JobResult()
    try:
        # FXC consumes the next argument after a bare '='. Whitespace expands to zero HLSL tokens.
        try:
            run_tool([fxc, "/nologo", "/T", stage + "_5_0", "/E", "main", "/D", STAGE_MACROS[stage] + "_SHADER= ",
                      "/I", shader.parent, "/Fc", listing, "/Fo", spv.with_suffix(".cso"), shader], workdir)
            fxc_error = ""
        except ValueError as error:
            fxc_error = str(error)
        run_tool([tool, dxc, shader, stage, spv, reflection], workdir)
        result.fxc_error = fxc_error
        run_tool([val, "--target-env", "vulkan1.2", "--scalar-block-layout", spv], workdir)
        bindings, capabilities = check_spirv(run_tool([dis, "--raw-id", spv], workdir))
        info = json.loads(reflection.read_text(encoding="utf-8"))
        check_reflection(info, stage, bindings, capabilities)
        if not fxc_error:
            compare_registers(info["resources"], fxc_bindings(listing.read_text(encoding="utf-8-sig")), result)
    except (ValueError, KeyError, TypeError, IndexError, OSError, subprocess.TimeoutExpired) as error:
        result.error = str(error)
    return result


def main():
    parser = argparse.ArgumentParser(description="Compile and validate the custom shaders referenced by mod INIs.")
    parser.add_argument("mods_root", type=Path)
    parser.add_argument("--dxc", type=Path, default=HERE.parents[2] / "Dependencies" / "dxcompiler.dll")
    parser.add_argument("--fxc", type=Path, help="x64 fxc.exe (default: newest installed Windows 10 SDK)")
    args = parser.parse_args()

    start = time.perf_counter()
    root = args.mods_root.resolve()
    dxc = args.dxc.resolve()
    tool = HERE / "bin" / "spirv_shader_check.exe"
    sdk_bin = Path(os.environ.get("VULKAN_SDK") or r"C:\VulkanSDK\1.4.363.0").resolve() / "Bin"
    val, dis = sdk_bin / "spirv-val.exe", sdk_bin / "spirv-dis.exe"
    try:
        fxc = args.fxc.resolve() if args.fxc else find_fxc()
        for file in (tool, dxc, fxc, val, dis):
            if not file.is_file():
                raise FileNotFoundError(file)
        jobs = collect_jobs(root)
        if not jobs:
            raise ValueError(f"No shader jobs found under {root}")
        run_root = HERE / "run"
        run_root.mkdir(exist_ok=True)
        workdir = Path(tempfile.mkdtemp(prefix=f"{root.name}-", dir=run_root))
    except (OSError, ValueError) as error:
        print(f"CHECK FAILED ({error})")
        return 1

    print(f"Checking {len(jobs)} jobs under {root}", flush=True)
    print(f"Outputs in {workdir}", flush=True)
    failures = 0
    matched = mismatched = fxc_only = fxc_errors = 0
    spirv_only = []
    with ThreadPoolExecutor(max_workers=16) as pool:
        results = [pool.submit(check_job, job, index, workdir, tool, dxc, fxc, val, dis)
                   for index, job in enumerate(jobs, 1)]
        for (shader, stage), future in zip(jobs, results):
            result = future.result()
            shader_job = f"{relative_path(shader, root)} [{stage}]"
            if result.error or result.mismatches:
                failures += 1
            if result.error:
                print(f"FAIL {shader_job} {result.error}", flush=True)
            for mismatch in result.mismatches:
                print(f"FAIL {shader_job} {mismatch}", flush=True)
            if result.fxc_error:
                fxc_errors += 1
                print(f"FXC compile failed {shader_job} {result.fxc_error}", flush=True)
            matched += result.matched
            mismatched += len(result.mismatches)
            fxc_only += result.fxc_only
            spirv_only.extend((name, bind, shader_job) for name, bind in result.spirv_only)

    print(f"matched {matched}, mismatched {mismatched}, spirv-only {len(spirv_only)}, fxc-only {fxc_only}")
    print(f"FXC compile failures on DXC-successful jobs: {fxc_errors}")
    for name, bind, shader_job in spirv_only[:50]:
        print(f"spirv-only {name or '<unnamed>'} {bind} {shader_job}")
    status = "CHECK FAILED" if failures else "CHECK OK"
    print(f"{status} ({len(jobs)} jobs, {len(jobs) - failures} passed, {failures} failed, "
          f"{time.perf_counter() - start:.1f}s)")
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
