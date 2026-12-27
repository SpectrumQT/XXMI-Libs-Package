"""Inventory D3D11 ShaderRegex selectors and replacements without loading any mod code."""
import argparse
from collections import Counter, defaultdict
import json
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import subprocess
import sys
import tempfile

import ini


REJECTIONS = {"ShaderPatchReject": "ir_rejection", "ShaderProjectionReject": "projection_rejection"}
INSTRUCTION_HINTS = re.compile(
    r"(?:\\[nht]|\b)(add|mul|mad|movc?|dp[234]|discard_n?z|if_n?z|ret|sample(?:_\w+)?|ld(?:_\w+)?)\b")


def instructions(replacement):
    # A capture or the end of a conditional replacement can touch the next opcode.
    for line in replacement.split(r"\n"):
        line = line.lstrip("} \t")
        while line.startswith("${"):
            capture, _, tail = line.partition("}")
            key, colon, branch = capture.partition(":")
            if colon and branch.startswith(("+", "-")):
                line = line[len(key) + 2:].lstrip()
            else:
                line = tail.lstrip("} \t")
        if line:
            opcode = line.split()[0].partition("(")[0].removesuffix("_sat")
            if opcode.isidentifier() and opcode.isascii():
                yield opcode.lower()


def stage_group(parts, index):
    name = f"ShaderRegexProbe{index}"
    lines = [f"[{name}]"]
    for line in parts[""]:
        key = (line.key or "").lower()
        if key in ("shader_model", "temps") or key.startswith("dx12_match_"):
            lines.append(line.text)
    for key, body in parts.items():
        if key == "insertdeclarations" or key.startswith("pattern"):
            lines.append(f"[{name}.{key}]")
            lines.extend(line.text for line in body)
    return lines


def compile_groups(dll, probes, records):
    harness = Path(__file__).resolve().parents[1]
    binaries = harness / "vk/bin"
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        shutil.copyfile(dll, directory / "d3d11.dll")
        for name in ("d3dcompiler_47.dll", "dxcompiler.dll", "dxil.dll", "SPIRV-Tools-shared.dll"):
            shutil.copy2(harness.parents[1] / "Dependencies" / name, directory)
        shutil.copy2(binaries / "harness.exe", directory)
        for path in binaries.glob("*.spv"):
            shutil.copy2(path, directory)
        folders = {}
        for i, (path, lines) in enumerate(probes.items()):
            folder = directory / "Mods" / str(folders.setdefault(path.parent, len(folders)))
            folder.mkdir(parents=True, exist_ok=True)
            (folder / f"{i}.ini").write_text("\n".join(lines) + "\n", encoding="utf-8")
        subprocess.run([sys.executable, harness / "common/make_ini.py", directory / "d3dx.ini",
                        "Loader.target=harness.exe", "Loader.require_admin=false", "System.check_foreground_window=0",
                        "System.skip_early_includes_load=0", "Hunting.vk_dump_hashes=1", "Rendering.ini_params=120",
                        "Logging.unbuffered=1", "Logging.log_level=info", "System.config_initialization_delay=0"], check=True)
        subprocess.run([directory / "harness.exe", "--pool", "--frames", "3", "--min-seconds", "0.1"],
                       cwd=directory, stdout=subprocess.DEVNULL, check=True, timeout=120)
        for filename in ("vk_report.txt", "d3d11_log.txt"):
            for line in (directory / filename).read_text(encoding="utf-8", errors="replace").splitlines():
                tag, _, message = line.partition(" [ShaderRegex\\")
                tag = tag.rpartition(" ")[2]
                if tag != "ShaderPatchPlan" and tag not in REJECTIONS:
                    continue
                name, sep, fields = message.partition("] ")
                if not sep:
                    continue
                suffix = name.rsplit("\\", 1)[-1]
                index = suffix.removeprefix("Probe")
                if index == suffix or not index.isdecimal():
                    continue
                record = records[int(index)]
                if tag == "ShaderPatchPlan":
                    record["dxil"], record["vulkan"] = fields.split()
                else:
                    record[REJECTIONS[tag]] = fields.strip()
        for record in records:
            if "dxil" not in record:
                raise RuntimeError(f"No compiler result for {record['file']} [{record['group']}]. Check the DLL version.")


def inspect_file(path, probes, first_index):
    sections = defaultdict(lambda: defaultdict(list))
    text = ini.read_text(path)
    if text is None:
        raise OSError(f"Cannot read {path}")
    if "shaderregex" not in text.lower():
        return
    own_vulkan = False
    namespace = None
    for line in ini.lines(text, included=True):
        if line.kind == "preamble" and (line.key or "").lower() == "namespace":
            namespace = line.value
        section = (line.section or "").lower()
        if line.kind == "section" and "vulkan" in section:
            own_vulkan = True
        if not section.startswith("shaderregex"):
            continue
        name, _, subsection = section.partition(".")
        fields = sections[name][subsection]
        if line.kind != "section":
            fields.append(line)
    if probes is not None:
        if own_vulkan:
            probes[path].append("[CommandListVulkanMarker]")
        if any(key.startswith("spirvpattern") for parts in sections.values() for key in parts):
            probes[path].extend(("[ShaderRegexNative]", "shader_model = ps_5_0",
                                 "[ShaderRegexNative.SpirvPattern]", "^NO_MATCH$"))
    for name, parts in sections.items():
        replacements = [k for k in parts if k.startswith("pattern") and k.endswith(".replace")]
        models = [m.lower() for line in parts[""] if line.key and line.key.lower() == "shader_model"
                  for m in line.value.split()]
        callbacks = sorted({line.key.lower() for line in parts[""] if line.key and
                            line.key.lower() in ("run", "pre run", "post run", "filter_index",
                                                 "checktextureoverride", "pre checktextureoverride", "post checktextureoverride")})
        record = dict(group=name, namespace=namespace, models=models, callbacks=callbacks)
        native = [api for api, prefix in (("dxil", "dxilpattern"), ("vulkan", "spirvpattern"))
                  if any(k.startswith(prefix) for k in parts)]
        if not replacements:
            if not models or native or "insertdeclarations" in parts:
                continue
            patterns = [key for key in parts if key.startswith("pattern") and "." not in key]
            hints = {op for key in patterns for line in parts[key] for op in INSTRUCTION_HINTS.findall(line.text)}
            yield dict(record, patterns=patterns, instruction_hints=sorted(hints))
            continue
        counts = Counter()
        for key in replacements:
            counts.update(instructions("".join(line.text for line in parts[key])))
        resources = sorted({line.text.split()[0] for line in parts["insertdeclarations"]})
        restrictions = []
        vertex = set(models) == {"vs_5_0"}
        if not vertex and ("ps_5_0" not in models or any(not m.startswith("ps_") for m in models)):
            restrictions.append("shader_model")
        if sum(k.startswith("pattern") and "." not in k for k in parts) != 1:
            restrictions.append("pattern_count")
        if native:
            restrictions.append("native_pattern")
        supported = {"dcl_resource_texture1d", "dcl_resource_buffer"}
        if not vertex:
            supported.update(("dcl_resource_texture2d", "dcl_resource_texture2darray", "dcl_resource_texturecube", "dcl_sampler"))
            if not any(op != "store_raw" and op.startswith(("store_", "atomic_", "imm_atomic_")) for op in counts):
                supported.add("dcl_uav_raw")
        if set(resources) - supported:
            restrictions.append("resource_kind")
        if any(line.key and line.key.lower().startswith("dx12_match_") for line in parts[""]):
            restrictions.append("dx12_match")
        record.update(resources=resources, restrictions=restrictions,
                      instructions=dict(sorted(counts.items())))
        if probes is not None:
            if native:
                for api in ("dxil", "vulkan"):
                    record[api] = "native_declared" if api in native else "not_probed"
            else:
                probes[path].extend(stage_group(parts, first_index))
            first_index += 1
        yield record


def runtime_evidence(directory, root, records):
    groups = defaultdict(list)
    for record in records:
        record["runtime"] = {}
        source = str(PureWindowsPath(root.name, record["file"]))
        name = record["group"].removeprefix("shaderregex")
        namespace = record["namespace"] or source
        groups[ini.fold(f"ShaderRegex\\{namespace}\\{name}")].append(record)

    sources = []
    failures = []
    applied = defaultdict(set)
    rejected = defaultdict(lambda: defaultdict(set))
    origins = defaultdict(dict)
    for filename in ("dx12_report.txt", "vk_report.txt", "d3d11_log.txt"):
        path = directory / filename
        if not path.is_file():
            continue
        sources.append(filename)
        with path.open(encoding="utf-8-sig", errors="replace") as stream:
            for line in stream:
                line = line.rstrip()
                if filename == "d3d11_log.txt":
                    if "ShaderRegex: [" in line:
                        name, sep, source = line.partition("ShaderRegex: [")[2].partition("] source ")
                        if sep:
                            origins[ini.fold(name)][ini.fold(str(PureWindowsPath(source)))] = name
                    elif "ShaderPatchReject [" in line or "ShaderProjectionReject [" in line:
                        tag, _, message = line.partition(" [")
                        stage = REJECTIONS.get(tag.rpartition(" ")[2])
                        name, sep, reason = message.rpartition("] ")
                        if stage and sep:
                            rejected[ini.fold(name)][stage + "s"].add(reason)
                elif filename == "dx12_report.txt":
                    if line.startswith(("DXIL patched [", "DXIL projected [")):
                        name, sep, shader = line.partition("[")[2].partition("] for ")
                        if sep:
                            applied[ini.fold(name), "dxil"].add(shader)
                    elif line.startswith("DXIL ShaderRegex patch failed for "):
                        failures.append(line)
                elif line.startswith("ShaderRegex: the ") and " is patched by " in line:
                    prefix, _, names = line.partition(" is patched by ")
                    shader = prefix.rsplit(" ", 1)[-1]
                    names = names.removesuffix(", as kept in the cache")
                    if names.startswith("[") and names.endswith("]"):
                        for name in names[1:-1].split("], ["):
                            applied[ini.fold(name), "vulkan"].add(shader)
                elif line.startswith("*** ShaderRegex:") and "is patched again" not in line:
                    failures.append(line)
    if not sources:
        raise FileNotFoundError(f"No shader reports or d3d11_log.txt in {directory}")
    for key, paths in origins.items():
        groups[key] = [r for r in groups[key] if ini.fold(str(PureWindowsPath(root.name, r["file"]))) in paths]
    for key, matches in groups.items():
        if len(matches) != 1 or len(origins.get(key, ())) > 1:
            for record in matches:
                record["runtime"] = {"ambiguous_namespace": True}
            continue
        evidence = {api: sorted(applied[key, api]) for api in ("dxil", "vulkan") if (key, api) in applied}
        if key in rejected:
            evidence.update({stage: sorted(reasons) for stage, reasons in rejected[key].items()})
        if key in origins:
            evidence["section"] = next(iter(origins[key].values()))
        matches[0]["runtime"] = evidence
    return dict(sources=sources, failures=failures)


def inventory(roots, include_disabled, dll=None, runtime=None):
    probes = defaultdict(list) if dll else None
    records = []
    selectors = []
    files = 0
    counts = Counter()
    for root in roots:
        if not root.is_dir():
            raise NotADirectoryError(root)
        for folder, directories, names in os.walk(root, onerror=raise_error):
            directories[:] = sorted(d for d in directories if include_disabled or not d.lower().startswith("disabled"))
            for name in sorted(names):
                if not name.lower().endswith(".ini") or not include_disabled and name.lower().startswith("disabled"):
                    continue
                path = Path(folder) / name
                files += 1
                for entry in inspect_file(path, probes, len(records)):
                    entry.update(root=str(root), file=str(path.relative_to(root)))
                    if "patterns" in entry:
                        selectors.append(entry)
                        continue
                    counts.update(entry["instructions"].keys())
                    records.append(entry)
    report = dict(files=files, groups=len(records), groups_by_opcode=dict(counts.most_common()),
                  replacements=records, match_only=selectors)
    if runtime:
        if len(roots) != 1:
            raise ValueError("Use one Mods root per runtime report directory")
        report["runtime"] = runtime_evidence(runtime, roots[0], records)
    if dll and records:
        if any("dxil" not in record for record in records):
            compile_groups(dll, probes, records)
        report["routes"] = {api: dict(Counter(record[api] for record in records)) for api in ("dxil", "vulkan")}
        report["rejections"] = {
            key: dict(Counter(record[key] for record in records if key in record).most_common())
            for key in ("ir_rejection", "projection_rejection")
        }
    return report


def raise_error(error):
    raise error


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("roots", type=Path, nargs="+")
    parser.add_argument("--include-disabled", action="store_true")
    parser.add_argument("--dll", type=Path, help="Probe compiler decisions with a local DLL and the Vulkan harness")
    parser.add_argument("--runtime", type=Path, help="Match a single Mods root to captured DX12, Vulkan and loader reports")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = inventory(args.roots, args.include_disabled, args.dll, args.runtime)
    with args.output.open("x", encoding="utf-8") as output:
        json.dump(report, output, indent=2)
    print(f"{report['files']} INIs, {report['groups']} replacement groups, {len(report['match_only'])} match-only groups")
    for api, routes in report.get("routes", {}).items():
        print(api, ", ".join(f"{name}={count}" for name, count in routes.items()))
    for stage, reasons in report.get("rejections", {}).items():
        for reason, count in reasons.items():
            print(f"{stage} ({count}): {reason}")
