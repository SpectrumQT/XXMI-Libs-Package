"""Migrate RabbitFX calls to native materials. Preview changes unless --apply is set."""
import argparse
from collections import defaultdict
from dataclasses import dataclass
import difflib
import hashlib
import math
from pathlib import Path
import shutil
import sys
import tempfile

from harness.cpu import ini


TEXTURES = {"diffuse": "diffuse", "lightmap": "lightmap", "normalmap": "normal", "materialmap": "material_map",
            "rainmap": "rain", "specialmap": "special", "discardmap": "discard_map", "cutoutmap": "cutout_map",
            "charfxmap0": "char_fx0", "charfxmap1": "char_fx1"}
EFFECTS = {"fxmap": "cutout", "glowmap": "emission"}
RESOURCE = "resource\\rabbitfx\\"
COMMAND = "commandlist\\rabbitfx\\"
DIRECT_TEXTURE_CALLS = {
    COMMAND + "settexturesdx12": {"diffuse", "lightmap", "normal", "material_map"},
    COMMAND + "settexturesvulkan": {"diffuse", "lightmap", "normal"},
}
PARAMETERS = {"h": "hue", "s": "saturation", "v": "value", "interpolate": "interpolate", "brightness": "brightness",
              "blendmode": "emission_blend", "syncbrightnessonly": "sync_brightness_only"}
DEFAULTS = {"hue": 0, "saturation": 0, "value": 0, "interpolate": 1, "brightness": 1, "emission_blend": 0,
            "sync_brightness_only": 0}


@dataclass(frozen=True)
class TextureLayout:
    name: str
    roles: frozenset[str]
    filters: frozenset[str]

    @staticmethod
    def read(path: Path):
        namespace = section = None
        roles = set()
        filters = set()
        has_filter = False
        has_condition = False
        supplemental = False
        destinations = None
        for line in ini.lines(path.read_text(encoding="utf-8-sig"), included=True):
            key = (line.key or "").lower()
            if line.kind == "preamble" and key == "namespace":
                namespace = line.value
            elif line.kind == "section" and (line.section or "").lower().startswith("texturelayout"):
                if section:
                    raise ValueError("expected just one TextureLayout section")
                section = line.section
            elif section and line.section == section:
                if key == "match":
                    if destinations == set():
                        raise ValueError("empty layout rule")
                    destinations = set()
                    has_filter = False
                elif key == "filter_index":
                    index = float(line.value)
                    if (supplemental or destinations is None or has_filter or not math.isfinite(index) or index <= 0
                            or not line.value.isascii() or "_" in line.value):
                        raise ValueError(f"invalid layout filter {line.text!r}")
                    filters.add(line.value)
                    has_filter = True
                elif key in ("condition", "supplement"):
                    if (destinations == set() or (destinations is None and has_condition) or not line.value
                            or (key == "supplement" and destinations is None) or (supplemental and key == "condition")):
                        raise ValueError("empty or misplaced layout group")
                    supplemental = key == "supplement"
                    destinations = None
                    has_condition = True
                else:
                    prefixes = ("ps-bias", "ps-sample") if supplemental else ("ps-bias", "ps-sample", "ps-t")
                    prefix = next((p for p in prefixes if key.startswith(p)), None)
                    if not prefix:
                        raise ValueError(f"invalid layout destination {line.key!r}")
                    slot = key[len(prefix):]
                    if slot.isascii() and slot.isdecimal() and int(slot) < (128 if prefix == "ps-t" else 32):
                        destination = prefix + str(int(slot))
                    elif prefix == "ps-t" and slot.startswith("[") and slot.endswith("]") and slot[1:-1].strip() and ":" not in slot:
                        destination = slot
                    else:
                        raise ValueError(f"invalid layout destination {line.key!r}")
                    if (destinations is None or destination in destinations
                            or line.value.lower() not in TEXTURES.values()):
                        raise ValueError(f"invalid layout mapping {line.text!r}")
                    destinations.add(destination)
                    roles.add(line.value.lower())
        if not namespace or not section or not destinations:
            raise ValueError("expected an explicit namespace and a nonempty TextureLayout")
        return TextureLayout(f"TextureLayout\\{namespace}\\{section[len('TextureLayout'):]}", frozenset(roles), frozenset(filters))


@dataclass(frozen=True)
class MaterialFlow:
    calls: set[str]
    shared: dict[str, str]
    run_inputs: dict[str, str]
    owner: Path

    @staticmethod
    def analyze(group: dict[Path, str], sources: dict[str, str]):
        inputs = {RESOURCE + name: role for name, role in EFFECTS.items()}
        inputs.update({"$\\rabbitfx\\" + name: role for name, role in PARAMETERS.items()})
        inputs.update(sources)
        calls = set()
        roles = set()
        carried = set()
        runs = 0
        split = False
        digest = hashlib.sha256()
        for source in group.values():
            digest.update(source.encode())
            pending = False
            effects = set()
            depth = 0
            for line in ini.lines(source, included=True):
                key = (line.key or "").lower()
                if line.kind == "section":
                    split |= pending
                    pending = False
                    depth = 0
                    effects.clear()
                elif (keyword := line.text.split(maxsplit=1)[0].lower()) in ("if", "elif", "else", "endif"):
                    split |= pending
                    if keyword == "if":
                        depth += 1
                    elif keyword == "endif":
                        depth -= 1
                elif key == "run":
                    call = line.value.lower()
                    if call == COMMAND + "run":
                        runs += 1
                        # A skipped Run leaves its inputs available to another section or file.
                        if depth:
                            carried.update(effects)
                    if call in (COMMAND + "run", COMMAND + "colorshift", COMMAND + "erun"):
                        effects.clear()
                    if call in DIRECT_TEXTURE_CALLS:
                        # Direct helpers keep the selected resources for subsequent calls.
                        split = True
                        call = COMMAND + "settextures"
                    calls.add(call)
                    if call == COMMAND + "settextures":
                        pending = False
                    elif pending and (call == COMMAND + "run" or not call.startswith(COMMAND)):
                        # Run consumes only effects. A nested command list may consume the textures.
                        split = True
                elif key.startswith(RESOURCE) and (role := TEXTURES.get(key[len(RESOURCE):])):
                    roles.add(role)
                    pending = True
                elif key in inputs:
                    effects.add(inputs[key])
            split |= pending

        suffix = digest.hexdigest()[:12]
        shared = {}
        if split and COMMAND + "settextures" in calls:
            shared = {role: f"ResourceMaterialShared_{suffix}_{role}" for role in sorted(roles)}
        run_inputs = {}
        if runs > 1 and carried:
            if COMMAND + "erun" in calls:
                raise ValueError("cannot share conditional Run inputs with an FX buffer")
            for role in sorted(carried):
                prefix = "$material" if role in DEFAULTS else "ResourceMaterial"
                run_inputs[role] = f"{prefix}Shared_{suffix}_{role}"
        return MaterialFlow(calls, shared, run_inputs, next(iter(group)))


def redirect_assignment(source: str, line: ini.Line, proxy: str, newline: str) -> tuple[int, int, str]:
    start = line.end - len(line.text)
    reference, separator, comment = line.value.partition(";")
    if not separator:
        return start, start + len(line.key), proxy
    indent = source[source.rfind("\n", 0, start) + 1:start]
    return start, line.end, f";{comment}{newline}{indent}{proxy} = {reference.rstrip()}"


def pass_edit(line: ini.Line, layout: TextureLayout, passes: dict[str, str]) -> tuple[int, int, str] | None:
    words = line.text.split(maxsplit=4)
    if (len(words) < 4 or words[0].lower() not in ("if", "elif") or words[1].lower() != "ps"
            or words[2] not in ("==", "!=") or words[3].lower() not in passes
            or (len(words) == 5 and (not words[4].startswith(("&&", "||")) or "\\rabbitfx\\" in words[4].lower()))):
        return None
    begin = line.text.index(words[1], len(words[0]))
    end = line.text.index(words[3], begin + len(words[1]) + 1) + len(words[3])
    query = f"ps->material_pass({layout.name}) {words[2]} {passes[words[3].lower()]}"
    offset = line.end - len(line.text)
    return offset + begin, offset + end, query


def apply_edits(source: str, edits: list[tuple[int, int, str]]) -> str:
    chunks = []
    at = 0
    for start, end, replacement in sorted(edits):
        chunks.extend((source[at:start], replacement))
        at = end
    chunks.append(source[at:])
    return "".join(chunks)


@dataclass(frozen=True)
class FxBuffer:
    resource: str
    constant: str
    vector: int

    @staticmethod
    def parse(spec: str):
        resource, _, binding = spec.lower().partition("=")
        constant, _, vector = binding.partition("[")
        slot = constant.removeprefix("ps-cb")
        index = vector.removesuffix("]")
        if (not resource.startswith("resource") or not resource.isidentifier() or not constant.startswith("ps-cb")
                or not slot.isascii() or not slot.isdecimal() or int(slot) >= 14
                or not vector.endswith("]") or not index.isascii() or not index.isdecimal() or int(index) >= 4096):
            raise argparse.ArgumentTypeError("expected ResourceName=ps-cbN[vector] with slot 0..13 and vector 0..4095")
        return FxBuffer(resource, constant, int(index))


def convert(path: Path, source: str, slots: dict[str, str], sources: dict[str, str], flow: MaterialFlow,
            prepare: str | None = None, condition: str | None = None, aliases: dict[str, str] | None = None,
            layout: TextureLayout | None = None, buffer: FxBuffer | None = None,
            passes: dict[str, str] | None = None) -> str:
    """Reject a whole file if a reference cannot be translated without moving an operation."""
    newline = "\r\n" if "\r\n" in source else "\n"
    edits = []
    definitions = {}
    names = set()
    pending = {}
    assignments = []
    indirect = False
    references = set(flow.shared.values()) if path == flow.owner else set()
    calls = flow.calls
    variables = set()
    if path == flow.owner:
        for role, proxy in flow.run_inputs.items():
            if role in DEFAULTS:
                variables.add((proxy, DEFAULTS[role]))
            else:
                references.add(proxy)
    position, number = 0, 1
    legacy_slot = False
    suffix = hashlib.sha256(source.encode()).hexdigest()[:12]
    signal = f"EmissionSource_{suffix}"
    bound = False
    uses_buffer = False
    consumes_buffer = False
    unmapped_uavs = set()

    def material(fields: list[str]) -> str:
        body = newline.join(fields)
        name = "Material_" + hashlib.sha256((suffix + body).encode()).hexdigest()[:16]
        definitions[name] = body
        return name

    for line in ini.lines(source, included=True):
        key = (line.key or "").lower()
        value = (line.value or "").lower()
        if line.kind == "section" and line.section:
            names.add(line.section.lower())
        if passes and layout and line.section and not bound and (edit := pass_edit(line, layout, passes)):
            edits.append(edit)
            indirect |= bool(pending)
            continue
        uav = key.startswith("ps-u") and key[4:].isdecimal()
        if buffer and buffer.resource in line.text.lower() and line.kind != "section":
            start = line.end - len(line.text)
            if key == buffer.resource and value == "copy " + RESOURCE + "fxbuffer" and (line.section or "").lower() == "constants":
                uses_buffer = True
            elif (key == RESOURCE + "setfxbuffer" or uav) and value in (
                    buffer.resource, "ref " + buffer.resource, "reference " + buffer.resource):
                if bound or not line.section:
                    raise ValueError("ambiguous FX buffer assignment")
                bound = uses_buffer = True
            else:
                raise ValueError(f"unsupported use of {buffer.resource}: {line.text}")
            begin = source.rfind("\n", 0, start) + 1
            end = source.find("\n", line.end)
            edits.append((begin, end + 1 if end >= 0 else len(source), ""))
            continue
        if COMMAND + "run" in calls:
            if uav:
                if value == "null":
                    unmapped_uavs.discard(key)
                else:
                    unmapped_uavs.add(key)
            elif unmapped_uavs and (line.kind in ("section", "line") or key == "run"):
                raise ValueError(f"unmapped pixel UAV {sorted(unmapped_uavs)}, verify --fx-buffer before converting Run")
        if "\\rabbitfx\\" not in line.text.lower() and key not in sources:
            if bound:
                raise ValueError(f"interleaved FX buffer command: {line.text}")
            if pending:
                if line.kind == "section":
                    raise ValueError("texture selection extends across sections")
                if legacy_slot and (key == "run" or key.startswith(("draw", "dispatch"))):
                    raise ValueError("effect source used before RabbitFX call")
                indirect = True
            continue

        start = line.end - len(line.text)
        number += source.count("\n", position, start)
        position = start
        if bound and key == "run" and value == COMMAND + "updatefxbuffer" and not pending:
            edits.append((start, line.end, f"expire_emission = {signal}"))
            bound = False
            continue
        if bound and key == "run" and value == COMMAND + "erun":
            if indirect or pending.keys() - {"brightness", "hue", "saturation", "value", "interpolate"}:
                raise ValueError(f"line {number}: ERun requires direct color parameters")
            fields = [f"constant = {buffer.constant}", f"vector = {buffer.vector}"]
            if condition:
                fields.append(f"condition = {condition}")
            fields.extend(f"{role} = {expression}" for role, expression in sorted(pending.items()))
            definition = newline.join(fields)
            if definitions.setdefault(signal, definition) != definition:
                raise ValueError(f"line {number}: conflicting ERun settings for {buffer.resource}")
            for offset, assignment, _ in assignments:
                edits.append((source.rfind("\n", 0, offset) + 1, source.find("\n", assignment.end) + 1, ""))
            edits.append((start, line.end, f"capture_emission = {signal}"))
            assignments.clear()
            pending.clear()
            bound = False
            continue
        if bound and key == "run" and value != COMMAND + "run":
            raise ValueError(f"line {number}: unsupported FX buffer command")
        if aliases and line.section and not pending and not bound:
            words = line.text.split()
            if words[0].lower() in ("if", "elif") and line.text.lower().count("\\rabbitfx\\") == 1:
                token = next((word for word in words if word.lower() in aliases), None)
                if token:
                    offset = start + line.text.index(token)
                    edits.append((offset, offset + len(token), aliases[token.lower()]))
                    continue
            if key.startswith("ps-t[") and key.endswith("]") and key[5:-1] in aliases and "\\rabbitfx\\" not in value:
                edits.append((start + 5, start + len(key) - 1, aliases[key[5:-1]]))
                continue
        if key.startswith("$\\rabbitfx\\") and line.section and value and "\\rabbitfx\\" not in value:
            role = PARAMETERS.get(key.removeprefix("$\\rabbitfx\\"))
            if not role or ";" in value:
                raise ValueError(f"line {number}: unsupported parameter {line.text}")
            indirect |= role in pending or "$" in value
            pending[role] = f"({line.value}) != 0" if role == "emission_blend" else line.value
            assignments.append((start, line, role))
            continue
        if key.startswith(RESOURCE) or key in sources:
            legacy_slot |= key in sources
            name = key[len(RESOURCE):]
            role = sources.get(key) or TEXTURES.get(name) or EFFECTS.get(name)
            if not role or not line.section:
                raise ValueError(f"line {number}: unsupported input {line.key}")
            reference, separator, _ = line.value.partition(";")
            parts = reference.split()
            if value == "null" and role in flow.shared:
                edits.append((start, start + len(line.key), flow.shared[role]))
                continue
            if value == "null" and role in TEXTURES.values() and role not in pending:
                begin = source.rfind("\n", 0, start) + 1
                edits.append((begin, line.end, ""))
                pending[role] = None
                continue
            if role in pending and pending[role] is None:
                raise ValueError(f"line {number}: conditional null assignment to {role}")
            if len(parts) == 2 and parts[0].lower() in ("ref", "reference"):
                parts = parts[1:]
            slot = parts[0].lower() if len(parts) == 1 else ""
            if slot.startswith("ps-t") and slot[4:].isdecimal() and int(slot[4:]) < 128:
                indirect = True
            elif not slot.startswith("resource") or "\\rabbitfx\\" in value:
                raise ValueError(f"line {number}: expected a direct resource reference")
            if layout and role in TEXTURES.values() and role not in layout.roles:
                raise ValueError(f"line {number}: {layout.name} has no mapping for {role}")
            if not layout and role in TEXTURES.values() and role not in ("diffuse", "normal", "lightmap") and role not in slots:
                raise ValueError(f"line {number}: {role} requires --slot {role}=EXPRESSION")
            if role in flow.shared:
                edits.append(redirect_assignment(source, line, flow.shared[role], newline))
                continue
            indirect |= role in pending or bool(separator)
            pending[role] = parts[0]
            assignments.append((start, line, role))
            continue
        direct = value if key == "run" and value in DIRECT_TEXTURE_CALLS else None
        if direct:
            if not flow.shared or not flow.shared.keys() <= DIRECT_TEXTURE_CALLS[value]:
                raise ValueError(f"line {number}: the direct helper needs a known set of supported texture roles")
            if value == COMMAND + "settexturesdx12" and not layout and not flow.shared.keys() <= slots.keys():
                raise ValueError(f"line {number}: SetTexturesDX12 requires a matching --layout or explicit --slot assignments")
            value = COMMAND + "settextures"
        if key == "run" and value == COMMAND + "settextures" and flow.shared:
            pending.update(flow.shared)
            indirect = True
        if bound and key == "run" and "emission" not in pending:
            raise ValueError(f"line {number}: FX buffer requires an emission map")
        if key == "run" and value == COMMAND + "run" and flow.run_inputs:
            pending.update(flow.run_inputs)
            indirect = True
        if (key == "run" and value == COMMAND + "run" and COMMAND + "settextures" in calls
                and all(role in TEXTURES.values() for role in pending)):
            edits.append((start, line.end, "material_effects = null"))
            continue
        if key == "run" and value in (COMMAND + "settextures", COMMAND + "run", COMMAND + "colorshift") and pending:
            color = value == COMMAND + "colorshift"
            effects = value != COMMAND + "settextures"
            if any((role not in TEXTURES.values()) != effects for role in pending):
                raise ValueError(f"line {number}: interleaved texture and effect assignments")
            if "sync_brightness_only" in pending and not bound:
                raise ValueError(f"line {number}: syncBrightnessOnly requires an FX buffer")
            if color:
                if ("cutout" not in pending or not pending.keys() & {"hue", "saturation", "value"}
                        or pending.keys() - {"hue", "saturation", "value", "interpolate", "cutout"}):
                    raise ValueError(f"line {number}: ColorShift needs FXMap and HSV parameters only")
                pending["color_mask"] = pending.pop("cutout")
            elif pending.keys() & DEFAULTS.keys() and "emission" not in pending:
                raise ValueError(f"line {number}: color adjustment without a glow map")
            reset = []
            for offset, assignment, role in assignments:
                if color and role == "cutout":
                    role = "color_mask"
                if indirect:
                    # Keep branch decisions and assignment timing in the original command list.
                    if value == COMMAND + "run" and role in flow.run_inputs:
                        proxy = flow.run_inputs[role]
                    elif role in DEFAULTS:
                        proxy = f"$material_{suffix}_{role}"
                        variables.add((proxy, DEFAULTS[role]))
                    else:
                        proxy = f"ResourceMaterial_{suffix}_{role}"
                        references.add(proxy)
                    pending[role] = proxy
                    if role == "emission_blend":
                        edits.append((offset, assignment.end, f"{proxy} = ({assignment.value}) != 0"))
                    else:
                        edits.append(redirect_assignment(source, assignment, proxy, newline))
                else:
                    begin = source.rfind("\n", 0, offset) + 1
                    end = source.find("\n", assignment.end)
                    edits.append((begin, end + 1, ""))
            predicate = condition
            if direct == COMMAND + "settexturesvulkan" and not layout and not slots:
                selector = "ps->srv_set(ps->srv_sampled(0)) == 1"
                predicate = f"({condition}) && {selector}" if condition else selector
            common = [f"condition = {predicate}"] if predicate else []
            if layout:
                common.append(f"layout = {layout.name}")
            fields = common.copy()
            separate_mask = indirect and "cutout" in pending and "emission" in pending
            if bound:
                fields.append(f"emission_source = {signal}")
                consumes_buffer = True
                bound = False
            for role, resource in sorted(pending.items()):
                if resource is None:
                    continue
                optional = " optional" if indirect and not effects else ""
                if not separate_mask or role != "cutout":
                    fields.append(f"{role} = {resource}{optional}")
                if indirect and not direct:
                    reset.append(f"{resource} = {DEFAULTS.get(role, 'null')}")
                if role in slots:
                    fields.append(f"{role}_slot = {slots[role]}")
            indent = source[source.rfind("\n", 0, start) + 1:start]
            command = "material_color" if color else "material_effects" if effects else "material_textures"
            commands = [f"run = {prepare}"] if prepare and not effects else []
            if separate_mask:
                mask = f"cutout = {pending['cutout']}"
                commands.extend([
                    f"if {pending['emission']} !== null && {pending['cutout']} !== null",
                    f"    material_effects = {material([*fields, mask])}",
                    f"elif {pending['emission']} !== null",
                    f"    material_effects = {material(fields)}",
                    "else",
                    f"    material_effects = {material([*common, mask])}",
                    "endif",
                ])
            else:
                name = material(fields) if any(pending.values()) else "null"
                commands.append(f"{command} = {name}")
            replacement = (newline + indent).join([*commands, *reset])
            pending.clear()
            assignments.clear()
            indirect = False
            legacy_slot = False
        elif key == "run" and value == COMMAND + "settextures" and not pending:
            replacement = "material_textures = null"
        elif key == "run" and not pending and value in (
                COMMAND + "clear", COMMAND + "clean", COMMAND + "cleantextures", COMMAND + "cleartsr"):
            textures = value.endswith(("textures", "tsr"))
            cleanup = {"settextures": "material_textures"} if textures else {"run": "material_effects", "colorshift": "material_color"}
            commands = [f"{command} = null" for call, command in cleanup.items() if COMMAND + call in calls]
            if not commands:
                raise ValueError(f"line {number}: no matching material in this namespace")
            indent = source[source.rfind("\n", 0, start) + 1:start]
            replacement = (newline + indent).join(commands)
        else:
            raise ValueError(f"line {number}: cannot migrate {line.text!r} without changing control flow or effects")
        edits.append((start, line.end, replacement))

    if unmapped_uavs:
        raise ValueError(f"unresolved pixel UAV {sorted(unmapped_uavs)}")
    if bound or (uses_buffer and (signal not in definitions or not consumes_buffer)):
        raise ValueError("a direct FX buffer producer and consumer are required in the same file")
    if pending:
        raise ValueError("unfinished texture assignments")
    if not edits:
        return source
    chunks = [apply_edits(source, edits)]
    if variables:
        chunks.append(f"{newline}[Constants]{newline}")
        for variable, default in sorted(variables):
            chunks.append(f"global {variable} = {default}{newline}")
    for name in sorted(references):
        if name.lower() in names:
            raise ValueError(f"existing section [{name}]")
        chunks.append(f"{newline}[{name}]{newline}")
    for name, body in definitions.items():
        if name.lower() in names:
            raise ValueError(f"existing section [{name}]")
        chunks.append(f"{newline}{newline}[{name}]{newline}{body}{newline}")
    return "".join(chunks)


@dataclass(frozen=True)
class Change:
    path: Path
    before: str
    after: str

    @property
    def backup(self) -> Path:
        return self.path.with_suffix(self.path.suffix + ".bak")


def apply(changes: list[Change]):
    with tempfile.TemporaryDirectory(dir=changes[0].path.parent, prefix="DISABLED") as directory:
        staging = Path(directory)
        for change in changes:
            if change.path.is_symlink() or change.backup.exists():
                raise ValueError(f"symbolic link or existing backup for {change.path}")
            staged = staging / change.path.name
            staged.write_bytes(change.after.encode("utf-8"))
            shutil.copymode(change.path, staged)
        for change in changes:
            with change.backup.open("xb") as stream:
                stream.write(change.before.encode("utf-8"))
        written = []
        try:
            for change in changes:
                if change.path.read_bytes() != change.before.encode("utf-8"):
                    raise ValueError(f"{change.path} changed during conversion")
                (staging / change.path.name).replace(change.path)
                written.append(change)
        except (OSError, ValueError, KeyboardInterrupt):
            for change in reversed(written):
                if change.path.read_bytes() == change.after.encode("utf-8"):
                    staged = staging / change.path.name
                    staged.write_bytes(change.before.encode("utf-8"))
                    shutil.copymode(change.path, staged)
                    staged.replace(change.path)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="+", type=Path)
    parser.add_argument("--apply", action="store_true", help="back up and replace supported files")
    routing = parser.add_mutually_exclusive_group()
    routing.add_argument("--slot", action="append", default=[], metavar="ROLE=EXPRESSION")
    routing.add_argument("--layout", type=Path, metavar="PROFILE.ini", help="read a shared texture layout from an importer profile")
    parser.add_argument("--pass", dest="passes", action="append", default=[], metavar="NAME=INDEX",
                        help="match a RabbitFX pixel shader filter against an explicit --layout filter_index")
    parser.add_argument("--prepare", metavar="COMMANDLIST", help="resolve profile slots immediately before SetTextures")
    parser.add_argument("--condition", metavar="EXPRESSION", help="restrict the generated materials to matching draws")
    parser.add_argument("--variable", action="append", default=[], metavar="NAME=$VARIABLE",
                        help="map a RabbitFX variable read to an existing profile variable")
    parser.add_argument("--source", action="append", default=[], metavar="ROLE=ps-tN",
                        help="treat assignments to this legacy slot as emission or cutout inputs")
    parser.add_argument("--fx-buffer", type=FxBuffer.parse, metavar="RESOURCE=ps-cbN[VECTOR]",
                        help="use a verified RGB constant for direct ERun and Run pairs in one file")
    parser.add_argument("--summary", action="store_true", help="omit diffs")
    options = parser.parse_args()
    try:
        layout = TextureLayout.read(options.layout) if options.layout else None
    except (OSError, ValueError) as error:
        parser.error(f"{options.layout}: {error}")
    passes = {}
    for arg in options.passes:
        name, _, index = arg.partition("=")
        token = "$\\rabbitfx\\" + name.lower()
        if not layout or index not in layout.filters or not name.isidentifier() or token in passes:
            parser.error(f"expected a filter name and an explicit --layout filter_index: {arg!r}")
        passes[token] = passes[index.lower()] = index
    if options.prepare is not None and (not options.prepare.lower().startswith("commandlist")
                                        or options.prepare.splitlines() != [options.prepare]):
        parser.error("--prepare requires a command list name")
    if options.condition is not None and (not options.condition.strip() or options.condition.splitlines() != [options.condition]):
        parser.error("--condition requires a single INI expression")
    aliases = {}
    for arg in options.variable:
        name, _, variable = arg.partition("=")
        key = "$\\rabbitfx\\" + name.lower()
        if (not name.isidentifier() or key in aliases or not variable.startswith("$")
                or not all(word.isidentifier() for word in variable[1:].removeprefix("\\").split("\\"))
                or "\\rabbitfx\\" in variable.lower()):
            parser.error(f"invalid variable reference: {arg!r}")
        aliases[key] = variable
    slots = {}
    for arg in options.slot:
        role, _, expression = arg.partition("=")
        if (role not in TEXTURES.values() or role in slots or not expression.strip()
                or expression.splitlines() != [expression]):
            parser.error(f"invalid slot assignment: {arg!r}")
        slots[role] = expression.strip()
    sources = {}
    for arg in options.source:
        role, _, slot = arg.lower().partition("=")
        number = slot.removeprefix("ps-t")
        if (role not in EFFECTS.values() or not slot.startswith("ps-t") or not number.isdecimal()
                or not 0 <= int(number) < 128 or slot in sources or role in sources.values()):
            parser.error(f"invalid source assignment: {arg!r}")
        sources[slot] = role

    candidates = set()
    for path in options.paths:
        if path.is_dir():
            candidates.update(f for f in path.rglob("*.ini") if not any(
                part.lower().startswith("disabled") for part in f.relative_to(path).parts))
        elif path.is_file() and path.suffix.lower() == ".ini":
            candidates.add(path)
        else:
            parser.error(f"expected an INI file or directory: {path}")
    groups: dict[tuple[Path, str | Path], dict[Path, str]] = defaultdict(dict)
    guards: dict[tuple[Path, str], list[Change]] = defaultdict(list)
    indices = {index.lower().encode() for index in passes.values()}
    unreadable = set()
    changed = skipped = 0
    for path in sorted(candidates):
        try:
            data = path.read_bytes()
            folded = data.lower()
            if b"\\rabbitfx\\" not in folded and not any(index in folded for index in indices):
                continue
            source = data.decode("utf-8")
            namespace = None
            edits = []
            for line in ini.lines(source, included=True):
                if line.kind == "preamble" and line.key.lower() == "namespace":
                    namespace = line.value.lower()
                elif "\\rabbitfx\\" in line.text.lower():
                    if namespace != "rabbitfx":
                        groups[path.parent, namespace or path][path] = source
                    break
                elif namespace and passes and layout and line.section and (edit := pass_edit(line, layout, passes)):
                    edits.append(edit)
            else:
                if edits:
                    guards[path.parent, namespace].append(Change(path, source, apply_edits(source, edits)))
        except (ValueError, OSError) as error:
            unreadable.add(path.parent)
            print(f"skipped {path}: {error}", file=sys.stderr)
            skipped += 1
    for (folder, namespace), group in groups.items():
        siblings = guards.get((folder, namespace), ())
        members = [*group, *(change.path for change in siblings)]
        if folder in unreadable:
            print(f"skipped {folder}: unreadable INI in this folder", file=sys.stderr)
            skipped += len(members)
            continue
        changes = []
        path = None
        try:
            flow = MaterialFlow.analyze(group, sources)
            variables = aliases.copy()
            if COMMAND + "settextures" in flow.calls:
                for old, role in (("vk_diffuse", "diffuse"), ("vk_lightmap", "lightmap"), ("vk_normalmap", "normal")):
                    variables.setdefault("$\\rabbitfx\\" + old, f"ps->material_slot({role})")
            for path, source in group.items():
                result = convert(path, source, slots, sources, flow, options.prepare, options.condition, variables, layout, options.fx_buffer, passes)
                if result != source:
                    changes.append(Change(path, source, result))
            path = None
            changes.extend(siblings)
            if changes and options.apply:
                apply(changes)
        except (ValueError, OSError) as error:
            for member in members:
                cause = f"{path.name}: " if path and member != path else ""
                print(f"skipped {member}: {cause}{error}", file=sys.stderr)
            skipped += len(members)
            continue
        for change in changes:
            print("converted" if options.apply else "preview", change.path)
            if not options.summary:
                sys.stdout.writelines(difflib.unified_diff(change.before.splitlines(True), change.after.splitlines(True),
                                                          str(change.path), str(change.path)))
            changed += 1
    print(f"{changed} {'converted' if options.apply else 'convertible'}, {skipped} skipped")
    return int(skipped != 0)


if __name__ == "__main__":
    sys.stdout.reconfigure(errors="backslashreplace")
    raise SystemExit(main())
