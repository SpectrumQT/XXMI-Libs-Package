"""Correlate sampled D3D12 submissions. Matches are candidates, never proof of GPU execution."""

import argparse
import base64
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from functools import lru_cache
import json
from pathlib import Path
import struct
from typing import NamedTuple


def geometry_key(event):
    width = {42: 4, 57: 2}.get(event["format"])  # DXGI_FORMAT_R32_UINT and R16_UINT
    if not width or not all(event[k] for k in ("ib", "vb", "ib_id", "vb_id", "count", "stride")):
        return None
    start = event.get("start", 0)
    if "ib_bytes" in event and (start + event["count"]) * width > event["ib_bytes"]:
        return None
    return (event["vb_id"], event["vb"] + event.get("base", 0) * event["stride"], event["stride"],
            event["ib_id"], event["ib"] + start * width, width, event["count"])


def selection_key(outputs):
    fields = ("type", "vb", "vb_bytes", "stride", "ib", "ib_bytes", "format", "start", "base", "count",
              "instances", "first_instance", "skin_write", "index_id", "index_version", "index_offset")
    return tuple(tuple(draw.get(field) for field in fields) for draw in outputs)


def first_color(draws):
    return next((draw for draw in draws if draw.get("color_targets", 1)), None)


def material_candidate(passes, texture):
    """Compare only overrides of this native resource, in packed primitive order."""
    resource = texture["resource"]
    colors = [(draws, color) for draws in passes if (color := first_color(draws)) is not None]
    if not colors:
        return dict(status="missing")
    passes, first = zip(*colors)
    if not any("native_textures" in draw or "native_attributes" in draw for draw in first):
        return material_overrides(passes, resource)
    sources = []
    for draw in first:
        matches = [t if "submitted_resource" in t else {k: v for k, v in t.items() if k != "resource"}
                   for t in draw.get("native_textures", ())
                   if t["resource"] == resource or t.get("submitted_resource") == resource]
        sources.append(matches if "native_textures" in draw else None)
    active = [(draws, views) for draws, views in zip(passes, sources)
              if views != [] or any(t["original"] == resource for draw in draws for t in draw.get("textures", ()))]
    if not active:
        return dict(status="missing", sources=sources)
    passes, selected_views = zip(*active)
    candidate = material_overrides(passes, resource, selected_views)
    if any(sum(t.get("submitted_resource", resource) == resource for t in views) > 1
           for views in sources if views):
        candidate = dict(status="ambiguous")
    elif any(not t["unchanged"] for views in sources if views for t in views):
        candidate = dict(status="changed_view")
    elif candidate["status"] in ("unique", "partial"):
        if not all(selected_views):
            candidate = dict(status="unverified_slot")
        elif texture["dimension"] != 4 or any(
                texture.get(key) != views[0].get(key) for views in selected_views
                for key in ("format", "mip", "mips", "clamp", "mapping")):
            candidate = dict(status="incompatible_view")
        elif "mapping" in texture and (not texture["mapping"] or texture["clamp"]
                                       or not texture["mips"] or not texture["format"]):
            candidate = dict(status="unsupported_view")
    elif candidate["status"] == "missing" and all(selected_views) and not any(
            t["original"] == resource for draws in passes for draw in draws for t in draw.get("textures", ())):
        candidate = dict(status="no_override")
    candidate["sources"] = sources
    return candidate


def material_overrides(passes, resource, sources=None):
    slots = {}
    runs = []
    first = 0
    for draws in zip(*passes, strict=True):
        choices = []
        for index, draw in enumerate(draws):
            if not draw.get("color_targets", 1):
                continue
            matches = [t for t in draw.get("textures", ()) if t["original"] == resource]
            if len(matches) > 1:
                return dict(status="ambiguous")
            if matches:
                slot = matches[0]["slot"]
                if slots.setdefault(index, slot) != slot:
                    return dict(status="inconsistent_slot")
                if sources and sources[index] and sources[index][0]["slot"] != slot:
                    return dict(status="unverified_slot")
                choices.append(({k: v for k, v in matches[0].items() if k != "slot"}, draw.get("attributes", [])))
        if not choices:
            runs.append(dict(first=first, replacement=None))
        else:
            if len(choices) != len(draws) or any(choice != choices[0] for choice in choices[1:]):
                return dict(status="conflicting_passes")
            texture, attributes = choices[0]
            if texture.get("dimension") != 4:  # D3D12_SRV_DIMENSION_TEXTURE2D
                return dict(status="unsupported_view")
            runs.append(dict(first=first, slot=slots[0], replacement=texture["replacement"],
                             attribute_slots=sorted({a["slot"] for a in attributes})))
        first += draws[0]["count"] // 3
    if not slots:
        return dict(status="missing")
    return dict(status="partial" if any(run["replacement"] is None for run in runs) else "unique", runs=runs)


def index_coverage(draws):
    """Measure indexed ranges per view without inferring topology or filling gaps."""
    streams = defaultdict(list)
    for draw in draws:
        key = draw["ib"], draw["ib_bytes"], draw["format"], draw["base"]
        streams[key].append((draw["start"], draw["start"] + draw["count"]))
    result = []
    for (address, size, fmt, base), ranges in streams.items():
        width = {42: 4, 57: 2}.get(fmt)
        ranges.sort()
        start = end = ranges[0][0]
        gaps = omitted = repeated = 0
        for left, right in ranges:
            if left > end:
                gaps += 1
                omitted += left - end
            repeated += max(0, min(right, end) - left)
            end = max(end, right)
        result.append(dict(address=address, width=width, base=base, draws=len(ranges), first=start,
                           end=end, gaps=gaps, omitted=omitted, repeated=repeated,
                           submitted=end - start - omitted + repeated, valid=bool(address and width and end * width <= size)))
    return result


def queue_dependencies(submissions, synchronization, reasons):
    """Propagate observed signal epochs through exact waits within each sampled frame."""
    queues = {}
    clocks = defaultdict(dict)
    visible = {}
    signals = {}
    invalid = set()
    timeline = sorted(submissions + synchronization, key=lambda e: e["order"])
    for event in timeline:
        if event["type"] != "signal":
            continue
        key = event["frame"], event["fence"]
        previous = signals.get(key)
        if previous and (previous["queue"] != event["queue"] or previous["value"] >= event["value"]):
            invalid.add(key)
        signals[key] = event
    signals.clear()
    for event in timeline:
        frame, queue, order = event["frame"], event["queue"], event["order"]
        clock = clocks[frame, queue]
        clock[queue] = order
        if event["type"] == "submit":
            queues[order] = queue
            visible[order] = clock.copy()
            continue
        key = frame, event["fence"]
        value = event["value"]
        if event["type"] == "signal":
            signals[key, value] = clock.copy()
        elif not value or key in invalid or (key, value) not in signals:
            reasons["unresolved_wait"] += 1
        else:
            for producer, epoch in signals[key, value].items():
                clock[producer] = max(clock.get(producer, 0), epoch)

    def precedes(a, b):
        return a < b and visible[b[0]].get(queues[a[0]], -1) >= a[0]

    return precedes


def exported_objects(states, device, state_id, export):
    pending = [(state_id, export)]
    visited = set()
    result = []
    while pending:
        current, name = pending.pop()
        if not current or (current, name) in visited:
            continue
        visited.add((current, name))
        state = states.get((device, current))
        if not state:
            return []
        objects = state.get("subobjects", [])
        result.append((current, objects, name))
        pending.append((state.get("parent"), name))
        for sub in objects:
            if "collection" not in sub:
                continue
            exports = sub.get("exports", [])
            if exports:
                pending.extend((sub["collection"], e.get("from") or name) for e in exports if e["name"] == name)
            else:
                pending.append((sub["collection"], name))
    return result


def shader_definition(states, device, state_id, export, stage):
    definitions = []
    for _, objects, export in exported_objects(states, device, state_id, export):
        for library in objects:
            if "functions" not in library:
                continue
            exports = library.get("exports", [])
            names = {e.get("from") or e["name"] for e in exports if e["name"] == export} if exports else {export}
            for function in library.get("functions", []):
                symbol = function["name"]
                if function["stage"] == stage and any(symbol == name or symbol.startswith("\x01?" + name + "@@") for name in names):
                    definitions.append((library, function))
    return definitions[0] if len(definitions) == 1 else None


def raygen_calls(states, device, state_id, export):
    """Resolve direct TraceRay sites only in one unambiguous raygen definition."""
    definition = shader_definition(states, device, state_id, export, 7)
    if not definition:
        return []
    library, function = definition
    return [site for site in library.get("trace_calls", []) if site["function"] == function["name"]]


def hit_stages(states, device, state_id, export):
    groups = [(owner, sub) for owner, objects, name in exported_objects(states, device, state_id, export)
              for sub in objects if sub.get("hit") == name]
    if len(groups) != 1:
        return dict(declarations=None, primitive_reads=None)
    owner, group = groups[0]
    # Imports are scoped to the defining collection, including private exports.
    declarations = {}
    reads = {}
    for role, stage in (("intersection", 8), ("any", 9), ("closest", 10)):
        if symbol := group.get(role):
            definition = shader_definition(states, device, owner, symbol, stage)
            declarations[role] = definition[1].get("bindings", []) if definition else None
            if definition and "primitive_reads" in definition[1]:
                reads[role] = definition[1]["primitive_reads"]
    return dict(declarations=declarations, primitive_reads=reads)


def local_layout(states, device, state_id, export):
    layouts = []
    for _, objects, export in exported_objects(states, device, state_id, export):
        for assoc in objects:
            if "target" in assoc and export in assoc.get("names", []):
                target = objects[assoc["target"]]
                if target["type"] == 2:
                    layouts.append(target.get("parameters", []))
    return layouts[0] if len(layouts) == 1 else []


def local_offsets(layout):
    offset = 0
    for param in layout:
        if param["type"] == 1:
            yield offset, param
            offset += param["constants"] * 4
            continue
        offset = (offset + 7) & ~7
        yield offset, param
        offset += 8


def selector_source(read, layout, views, words, samples):
    selector = read["selector"]
    def selected(value, status, **location):
        index = (value >> selector["shift"]) & selector["mask"]
        if index >= read["count"]:
            return dict(status="out_of_range", index=index)
        return dict(status=status, register=read["reg"] + index, **location)

    space, reg = selector["space"], selector["reg"]
    field = selector["offset"]
    element = selector["element"]
    if selector["cbuffer"]:
        field += 16 * element
        roots = [(offset, p["constants"]) for offset, p in local_offsets(layout)
                 if p["type"] == 1 and (p["space"], p["reg"]) == (space, reg)]
        if roots:
            if len(roots) != 1:
                return dict(status="ambiguous")
            offset, count = roots[0]
            word = (offset + field) // 4
            if field % 4 or field >= count * 4 or word >= len(words):
                return dict(status="missing_constant")
            return selected(words[word], "constant", offset=offset + field)
    kind = "cbvs" if selector["cbuffer"] else "buffers"
    sources = [v for v in views.get(kind, []) if (v["space"], v["register"]) == (space, reg)]
    if len(sources) != 1:
        return dict(status="ambiguous" if sources else "missing_view")
    source, = sources
    if selector["cbuffer"]:
        if field + 4 > source["bytes"]:
            return dict(status="out_of_range")
        address = source["address"] + field
        if address in samples:
            return selected(samples[address][1], "sampled_cbv", address=address)
        return dict(status="cbv", address=address)
    if source["format"] or element >= source["elements"]:
        return dict(status="incompatible_view")
    location = dict(resource=source["resource"], element=source["first"] + element, offset=field)
    if "stride" in source:
        if field + 4 > source["stride"]:
            return dict(status="incompatible_view")
        address = source["address"] + location["element"] * source["stride"] + field
        if address in samples and samples[address][0] == source["resource"]:
            return selected(samples[address][1], "sampled_structured", **location)
    return dict(status="structured", **location)


class HitArguments:
    def __init__(self, sample, count):
        self.local = sample.get("hit_local")
        if self.local is None:
            self.handles = sample.get("hit_handles", [])
            self.arguments = sample.get("hit_words", [])
            return
        stride = self.local["stride"]
        self.data = base64.b64decode(self.local["data"], validate=True)
        if stride not in range(4, 4096 - 32 + 1, 4) or len(self.data) != count * stride:
            raise ValueError("Invalid local hit argument size")
        self.row = struct.Struct(f"<{stride // 4}I")

    def words(self, record):
        if self.local is None:
            return self.arguments[record] if record < len(self.arguments) else []
        return self.row.unpack_from(self.data, record * self.row.size)

    def slot(self, record, offset, heap):
        if self.local is None:
            i = bisect_left(self.handles, [record, offset])
            if i < len(self.handles) and self.handles[i][:2] == [record, offset]:
                return self.handles[i][2]
            return None
        if offset + 8 > self.row.size or not heap.get("hit_increment"):
            return None
        handle, = struct.unpack_from("<Q", self.data, record * self.row.size + offset)
        index, remainder = divmod(handle - heap["hit_start"], heap["hit_increment"])
        if not remainder and 0 <= index < heap["hit_count"]:
            return index
        return None


def hit_bindings(program, record, heap, arguments, samples):
    result = {"buffers": []}
    if "hit_textures" in heap:
        result["textures"] = []
    if "hit_cbvs" in heap:
        result["cbvs"] = []
    for offset, param in local_offsets(program["layout"]):
        if param["type"] != 0:
            continue
        base = arguments.slot(record, offset, heap)
        if base is None:
            continue
        for span in param.get("ranges", []):
            if span["type"] not in (0, 2) or span["count"] == 0xffffffff:
                continue
            start = base + span["offset"]
            for kind in (("cbvs",) if span["type"] == 2 else ("buffers", "textures")):
                slots = heap.get("hit_" + kind, [])
                first = bisect_left(slots, [start])
                end = bisect_left(slots, [start + span["count"]], lo=first)
                for slot, resource, *fields in slots[first:end]:
                    if not resource:
                        continue
                    view = dict(space=span["space"], register=span["reg"] + slot - start)
                    if kind == "cbvs":
                        view.update(address=resource, bytes=fields[0])
                    elif kind == "textures":
                        view.update(resource=resource, dimension=fields[0], format=fields[1])
                        if len(fields) > 2:
                            view.update(zip(("mip", "mips", "clamp", "mapping"), fields[2:], strict=True))
                    else:
                        view.update(resource=resource, first=fields[0], elements=fields[1], format=fields[2])
                        if len(fields) == 5:
                            view.update(stride=fields[3], address=fields[4])
                    result[kind].append(view)
    words = arguments.words(record)
    for stage, reads in (program["primitive_reads"] or {}).items():
        for i, read in enumerate(reads, 1):
            first, count = read["reg"], read["count"]
            if "selector" in read:
                source = selector_source(read, program["layout"], result, words, samples)
                result.setdefault("selectors", []).append(dict(stage=stage, read=i, **source))
                if source["status"] == "out_of_range":
                    continue
                if "register" in source:
                    first, count = source["register"], 1
            kind = "buffers" if read["op"] in (68, 139) else "textures"
            for view in result.get(kind, []):
                if view["space"] == read["space"] and 0 <= view["register"] - first < count:
                    view.setdefault("candidate_reads", {}).setdefault(stage, []).append(i)
    return result


def match_raw_inputs(views, geometry, buffers):
    """Locate BLAS input ranges within hit-local raw SRVs, independent of dynamic register selection."""
    width = {42: 4, 57: 2}.get(geometry["format"])
    for view in views:
        if view["format"] != 39 or "candidate_reads" not in view:
            continue
        resource = view["resource"]
        if resource not in buffers:
            continue
        address, size = buffers[resource]
        first, length = view["first"] * 4, view["elements"] * 4
        if first + length > size:
            continue
        for name, key, stride, count in (("indices", "ib", width, geometry["count"]),
                                         ("vertices", "vb", geometry["stride"], geometry["vertices"])):
            if resource != geometry[key + "_id"] or not stride or not count:
                continue
            offset = geometry[key] - address - first
            if 0 <= offset and offset + count * stride <= length:
                view.setdefault("geometry_inputs", {})[name] = dict(offset=offset, stride=stride, count=count)


def match_raster_inputs(views, passes):
    """Report native vertex elements covered by a primitive read in every prior color pass."""
    layouts = [color.get("native_attributes") for draws in passes if (color := first_color(draws)) is not None]
    if not layouts or not all(layouts):
        return
    for view in views:
        if view["format"] != 39 or not view["resource"] or not view.get("candidate_reads"):
            continue
        first, length = view["first"] * 4, view["elements"] * 4
        for element in layouts[0]:
            if element["resource"] != view["resource"] or element["offset"] >= element["stride"]:
                continue
            offset = element["buffer_offset"] - first
            if offset < 0 or element["bytes"] < element["stride"] or offset + element["bytes"] > length:
                continue
            if all(element in layout for layout in layouts[1:]):
                field = {k: element[k] for k in ("slot", "semantic", "index", "format", "stride")}
                field["offset"] = offset + element["offset"]
                view.setdefault("raster_inputs", []).append(field)


def local_bindings(states, device, state, sample, export, heap):
    layout = local_layout(states, device, state, export)
    if not layout:
        return []
    words = sample["local"]
    step = heap.get("hit_increment", heap.get("increment", 0))
    views = {v["handle"]: v for v in heap.get("local_views", [])}
    for handle, resource in heap.get("uav_slots", []):
        views[handle] = dict(kind=3, resource=resource, handle=handle)
    result = []
    for byte_offset, param in local_offsets(layout):
        if param["type"] == 1:
            continue
        offset = byte_offset // 4
        if offset + 2 > len(words):
            return []
        handle = words[offset] | (words[offset + 1] << 32)
        if param["type"] == 3:
            result.append(dict(space=param["space"], reg=param["reg"], address=handle, kind=2))
        for span in param.get("ranges", []):
            if span["type"] not in (0, 1) or not step:
                continue
            for view in views.values():
                index, remainder = divmod(view["handle"] - handle, step)
                index -= span["offset"]
                if not remainder and 0 <= index < span["count"] and view["kind"] == span["type"] + 2:
                    result.append(dict(view, space=span["space"], reg=span["reg"] + index))
    return result


def output_uses(events, sources, precedes):
    """Track resource reuse separately from proof that a shader forwards ray results."""
    pending = defaultdict(dict)
    for ref, event, local in events:
        views = event.get("views", []) + local
        reads = [v for v in views if v["kind"] == 2 and v.get("resource")]
        writes = {v["resource"] for v in views if v["kind"] == 3 and v.get("resource")}
        if event["type"] == "copy":
            reads = [{"resource": event["src_id"]}]
            writes = {event["dst_id"]}
        incoming = {}
        for view in reads:
            resource = view["resource"]
            for origin, (previous, chain, reused) in pending.get(resource, {}).items():
                if not precedes(previous, ref):
                    continue
                if event["type"] == "graphics":
                    uses = sources[origin]["graphics_reads"]
                    if len(uses) < 8:
                        uses.append(dict(call=ref, resource=resource, register=view["reg"], space=view["space"],
                                         targets=event.get("targets", []), via=chain, uav_reuses=reused))
                elif len(chain) < 4:
                    hop = dict(resource=resource, call=ref, kind=event["type"],
                               space=view.get("space"), register=view.get("reg"))
                    incoming.setdefault(origin, (ref, chain + [hop], reused))
        for target in event.get("targets", []):
            pending.pop(target, None)
        for resource in writes:
            if not resource:
                continue
            prior = pending.pop(resource, {})
            paths = pending[resource]
            if event["type"] != "copy":
                for origin, (previous, chain, reused) in prior.items():
                    if precedes(previous, ref):
                        paths[origin] = ref, chain, reused + 1
            paths.update(incoming)
            if ref in sources:
                paths[ref] = ref, [], 0


class IndexBounds(NamedTuple):
    limits: tuple[int, int] | None
    refusal: str | None
    offset: int = 0
    size: int = 0

    def unchanged(self, writers, copies, build, draw):
        first, last = sorted((bisect_left(writers, build), bisect_left(writers, draw)))
        for i in range(first, last):
            start, size = copies.get(writers[i], (0, 0))
            if not self.size or not size or (start < self.offset + self.size and self.offset < start + size):
                return False
        return True


def index_bounds(builds, samples, writers, copies, precedes):
    """Join sampled extrema to one geometry version, including deferred pool reads."""
    result = {}
    for scope, blas, desc in builds:
        for slot, geometry in enumerate(desc.get("geometry", [])):
            width = {42: 4, 57: 2}.get(geometry.get("format"))
            if geometry["type"] or not width or not geometry["count"]:
                continue
            resource = scope, geometry["ib_id"]
            key = resource, geometry["ib"], geometry["count"], width
            valid = set()
            rejected = "missing"
            for ref, offset, bounds, deferred in samples.get(key, ()):
                if not deferred and ref[:2] != blas[:2]:
                    continue
                first, last = (blas, ref) if deferred else (ref, blas)
                if not precedes(first, last):
                    if rejected == "missing":
                        rejected = "unordered"
                    continue
                for writer in writers.get(resource, ()):
                    if precedes(writer, first) or precedes(last, writer):
                        continue
                    start, size = copies.get(writer, (0, 0))
                    if not size or (start < offset + width * geometry["count"] and offset < start + size):
                        rejected = "unknown_write" if not size else "overlapping_copy"
                        break
                else:
                    valid.add((tuple(bounds), offset))
            if not valid:
                result[blas, slot] = IndexBounds(None, rejected)
            elif len(valid) > 1:
                result[blas, slot] = IndexBounds(None, "inconsistent")
            else:
                (low, high), offset = valid.pop()
                if 0 <= low <= high < geometry["vertices"]:
                    result[blas, slot] = IndexBounds((low, high), None, offset, width * geometry["count"])
                else:
                    result[blas, slot] = IndexBounds(None, "out_of_bounds")
    return result


def cache_window(event, words, layout, submitted=None):
    """Resolve DXIL word indices and descriptor-relative XYZ and blend intervals."""
    fields = [layout[key] for key in ("input_first", "output_first", "count", "blend_first", "blend_stride")]
    if max(fields) >= len(words):
        return None
    src, dst, count, blend, stride = (words[i] for i in fields)
    threads = layout["threads"]
    if not count or not threads or event["groups"] != [(count + threads - 1) // threads, 1, 1]:
        return None
    views = {}
    roles = [("positions", 2, 41, 4), ("output", 3, 41, 4), ("palette", 2, 2, 16), ("blends", 2, 42, 4)]
    if "extra" in layout:
        roles.append(("extra", 2, 41, 4))
    if "vector_input" in layout or "vector_output" in layout:
        if "vector_input" not in layout or "vector_output" not in layout:
            return None
        roles.extend([("vector_input", 2, 31, 4), ("vector_output", 3, 13, 8)])
    for role, kind, fmt, width in roles:
        matches = [v for v in event["views"] if v["kind"] == kind and not v["space"] and v["reg"] == layout[role]]
        if len(matches) != 1 or matches[0].get("format") != fmt:
            return None
        view = views[role] = matches[0]
        if not view["elements"] or (view["first"] + view["elements"]) * width > view["bytes"]:
            return None
    source, output, palette, weights = (views[key] for key in ("positions", "output", "palette", "blends"))
    if (stride % 4 or not stride or 4 * blend + count * stride > weights["elements"] * 4 or palette["elements"] % 3
            or (src + count) * 3 > source["elements"] or (dst + count) * 3 > output["elements"]):
        return None
    window = dict(input_first=src, output_first=dst, count=count, blend_stride=stride,
                  blend=(weights["resource"], (weights["first"] + blend) * 4),
                  palette=(palette["resource"], palette["first"] * 16, palette["elements"] // 3),
                  source=(source["resource"], source["first"] * 4, source["elements"] * 4),
                  output=(output["resource"], output["va"] + output["first"] * 4))
    if "extra" in views:
        extra = views["extra"]
        word = layout["extra_first"]
        if word >= len(words) or (words[word] + count) * 6 > extra["elements"]:
            return None
        window["extra"] = (extra["resource"], extra["first"] * 4 + words[word] * 24, count * 24)
    if "vector_input" in views:
        for role, first, width in (("vector_input", src, 4), ("vector_output", dst, 8)):
            view = views[role]
            if (first + count) * 2 > view["elements"]:
                return None
            window[role] = (view["resource"], (view["first"] + first * 2) * width, count * 2 * width)
    if submitted is not None:
        intervals = dict(positions=[source["first"] * 4 + src * 12, count * 12],
                         output=[output["first"] * 4 + dst * 12, count * 12],
                         blends=[window["blend"][1], count * stride],
                         palette=[window["palette"][1], window["palette"][2] * 48])
        for role in ("extra", "vector_input", "vector_output"):
            if role in window:
                intervals[role] = list(window[role][1:])
        window["submission_matches"] = submitted == intervals
    return window


def vertex_fetch(draw, views, window, limits):
    """Resolve the submitted SRV reads over the indexed interval. Matches compare addresses only."""
    layout = draw.get("raster_inputs", {}).get("vertex_fetch", {})
    # The input assembler applies BaseVertexLocation. The shader indexes SRVs with the raw SV_VertexID.
    low, high = limits
    position = draw["vb"] + (low + draw["base"]) * 12
    first = (position - window["output"][1]) // 12 - window["output_first"]
    results = {}
    for name in ("xyz", "pair", "channels", "masked"):
        if name not in layout:
            continue
        view = views.get(name)
        if (not view or (name != "xyz" and "first" not in views) or (name == "channels" and "width" not in views)
                or (name == "masked" and "index_mask" not in views)):
            results[name] = dict(status="missing")
            continue
        fmt = view["format"]
        if name == "xyz":
            size, stride, origin = {41: 4}.get(fmt), 3, 0
        elif name == "pair":
            size, stride, origin = {31: 4, 13: 8}.get(fmt), 2, views["first"]
        elif name == "masked":
            size, stride, origin = {28: 4}.get(fmt), 1, views["first"]
        else:
            size, stride, origin = {41: 4, 34: 4, 16: 8}.get(fmt), views["width"], views["first"]
        if not size:
            results[name] = dict(status="unsupported_format", format=fmt)
            continue
        start = (origin + low) * stride
        end = (origin + high + 1) * stride
        if name == "masked":
            mask = views["index_mask"]
            if mask == 0:
                start, end = 0, 1
            elif mask != 0xffffffff or end > 1 << 32:
                results[name] = dict(status="unresolved_mask", mask=mask)
                continue
        if (low + draw["base"] < 0 or (high + draw["base"] + 1) * 12 > draw["vb_bytes"]
                or not stride or end > view["elements"]
                or (view["first"] + view["elements"]) * size > view["bytes"]):
            results[name] = dict(status="out_of_bounds")
            continue
        offset = (view["first"] + start) * size
        result = results[name] = dict(status="resolved", resource=view["resource"], offset=offset,
                                      bytes=(end - start) * size, stride=stride * size, format=fmt)
        if name == "masked":
            result["mask"] = mask
            continue
        if name == "channels":
            result["lanes"] = [min(i, stride - 1) for i in range(32) if layout["channel_mask"] & (1 << i)]
            continue
        matches = result["matches"] = []
        if name == "xyz":
            source, base, _ = window["source"]
            if view["resource"] == source and offset == base + (first + window["input_first"]) * 12:
                matches.append("source")
            if view["resource"] == draw["vb_id"] and view["va"] + offset == position:
                matches.append("output")
        else:
            role = "vector_input" if fmt == 31 else "vector_output"
            if role in window:
                resource, base, _ = window[role]
                if view["resource"] == resource and offset == base + first * size * 2:
                    matches.append(role)
    return results


def palette_ranges(requests, cache, constants):
    ranges = []
    end = 0
    writers = set()
    for first, count, writer in sorted(requests):
        view = cache[writer]["palette"]
        words = constants[writer][1].get("palette_words", [])
        if (writer in writers or first < end or not 0 < count <= view[2]
                or len(words) != view[2] * 12):
            return None
        rows = words[:count * 12]
        if any(word & 0x7f800000 == 0x7f800000 for word in rows):
            return None
        ranges.append(dict(first=first, count=count, writer=writer, view=view, words=rows))
        end = first + count
        writers.add(writer)
    return ranges


def projected_mesh_status(sections):
    streams = None
    for part in sections:
        runs = part.get("projected_draws")
        if runs is None:
            return "missing"
        if not runs:
            continue
        mesh = part.get("projected_mesh")
        if not mesh or len(mesh["bounds"]) != len(runs) or not mesh["streams"]:
            return "missing"
        if streams is not None and streams != mesh["streams"]:
            return "different_streams"
        streams = mesh["streams"]
        vertices = min(v["vertices"] for v in streams)
        if any(low < 0 or high >= vertices for low, high in mesh["bounds"]):
            return "vertex_range"
    return "within_bounds" if streams else "inactive"


def projection_outcome(runs, outputs, skipped):
    if any(draw["type"] == "native" for draw in outputs):
        return "mixed_native" if any(draw["type"] == "mod" for draw in outputs) else "native"
    if not outputs:
        return "hidden" if skipped and not runs else "missing"
    if any(draw["type"] != "mod" or draw["instances"] != 1 or draw["first_instance"] for draw in outputs):
        return "unsupported"
    for draw in outputs:
        width = {42: 4, 57: 2}.get(draw["format"])
        if not width or not draw["ib"] or (draw["start"] + draw["count"]) * width > draw["ib_bytes"]:
            return "invalid_indices"
    actual = [[draw["count"], draw["start"], draw["base"]] for draw in outputs]
    return "matching_ranges" if actual == runs else "different_ranges"


def position_windows(builds, writers, constants, uav_transitions, draws, precedes, bounds, raster, emitted, skipped,
                     index_rejections, history, epochs, copies):
    """Test adjacent (first vertex, count) words against the XYZ stores of a batched writer."""
    layouts = {}
    observations = {}
    inputs = {}
    cache = {}
    cache_status = Counter()
    deformations = Counter()
    components = []
    palettes = []
    for ref, (event, sample) in constants.items():
        words = sample["cb_words"]
        if "skin_cache" in event:
            unchanged = sample.get("cache_views_unchanged")
            if not unchanged:
                cache_status["missing_submission" if unchanged is None else "changed_views"] += 1
                continue
            span = cache_window(event, words, event["skin_cache"], sample.get("submitted_window"))
            if not span:
                cache_status["invalid_window"] += 1
                continue
            if span.get("submission_matches") is False:
                cache_status["changed_window"] += 1
                continue
            if "extra" in span:
                delta = sample.get("deformation", "unobserved") if span.get("submission_matches") else "unobserved"
                span["deformation"] = delta
                if isinstance(delta, dict):
                    deformations["active" if delta["active"] else "zero"] += 1
                else:
                    deformations[delta] += 1
            cache[ref] = span
            cache_status["verified_views"] += 1
        layout = event.get("skin_cache")
        inputs[ref] = {(v["resource"], v["first"] * 4, v["elements"] * 4, v["hash_vb"], v["hash_vb_srv"])
                       for v in event["views"] if "hash_vb_srv" in v and
                       (not layout or (not v["space"] and v["reg"] == layout["positions"]))}
        if layout:
            continue
        views = [v for v in event.get("views", []) if v["kind"] == 3 and v.get("format") == 41]
        groups, y, z = event["groups"]
        if len(words) < 2 or len(views) != 1 or y != 1 or z != 1 or not groups:
            continue
        view, = views
        if (view["first"] + view["elements"]) * 4 > view["bytes"]:
            continue
        key = event["cs"], event["cb_reg"], len(words), view["space"], view["reg"]
        options = layouts.setdefault(key, {i: (1, 1024) for i in range(len(words) - 1)})
        for i, (low, high) in list(options.items()):
            start, count = words[i:i+2]
            # A rounded-up 1D dispatch must cover the range in exactly this many groups.
            low = max(low, (count + groups - 1) // groups)
            if groups > 1:
                high = min(high, (count - 1) // (groups - 1))
            if not count or (start + count) * 3 > view["elements"] or low > high:
                del options[i]
            else:
                options[i] = low, high
        observations[ref] = key, view, words

    def previous_writer(scope, draw, writer, xyz, address, relative):
        """Find one observed write to the same vertices in the immediately preceding frame."""
        device, frame, epoch = scope
        context = history.get(draw)
        if not frame or epoch or relative % 12 or not context or history.get(writer) != context:
            return None
        previous = (device, frame - 1, epochs[device, frame - 1])
        resource = xyz["resource"]
        end = address + xyz["bytes"]
        candidate = None
        for window in (previous, scope):
            if window == scope and not candidate:
                return None
            for ref in writers.get((window, resource), ()):
                if history.get(ref) != context:
                    return None
                if ref >= draw:
                    if window == previous:
                        return None
                    continue
                if ref in copies:
                    offset, length = copies[ref]
                    if not length or (offset < xyz["offset"] + xyz["bytes"] and xyz["offset"] < offset + length):
                        return None
                    continue
                span = cache.get(ref)
                if not span or span["output"][0] != resource:
                    return None
                start = span["output"][1] + span["output_first"] * 12
                if start >= end or start + span["count"] * 12 <= address:
                    continue
                if (window != previous or candidate or start + relative != address
                        or any(span[k] != cache[writer][k] for k in ("source", "input_first", "count", "blend", "blend_stride"))
                        or inputs[ref] != inputs[writer]):
                    return None
                candidate = ref
        return candidate

    stats = Counter()
    examples = []
    source_meshes = {}
    draw_matches = Counter()
    split_bases = []
    coverage = Counter()
    skin_plans = Counter()
    draw_projections = Counter()
    mesh_projections = Counter()
    palette_projections = Counter()
    deformation_projections = Counter()
    projection_outcomes = Counter()
    for scope, blas, desc in builds:
        partial = {}
        requests = defaultdict(lambda: defaultdict(set))
        plan = desc.get("skin_plan")
        if plan and "projected_deformation" in plan:
            deformation_projections[plan["projected_deformation"]] += 1
        proposed = {part["slot"]: part for part in plan["sections"]} if plan else {}
        verified = set()
        drawn = set()
        incomplete = False
        changed = False
        outcomes = Counter()
        slots = []
        index_ranges = []
        for index, geometry in enumerate(desc.get("geometry", [])):
            if (geometry["type"] or geometry["stride"] != 12 or geometry["position_format"] != 6
                    or not geometry["vertices"] or not geometry["vb_id"]):
                continue
            resource = scope, geometry["vb_id"]
            writes = writers.get(resource, [])
            transitions = uav_transitions.get(resource, [])
            n = bisect_left(transitions, blas)
            boundary = transitions[n-1] if n else None
            start = bisect_right(writes, boundary) if boundary else 0
            prior = writes[start:bisect_left(writes, blas)]
            if not prior:
                stats["missing"] += 1
                continue
            begin = geometry["vb"]
            end = begin + geometry["vertices"] * 12
            ranges = []
            rejected = None
            for ref in prior:
                if not precedes(ref, blas) or (boundary and not precedes(boundary, ref)):
                    rejected = "unresolved"
                    break
                if ref in cache:
                    span = cache[ref]
                    if span["output"][0] != geometry["vb_id"]:
                        rejected = "wrong_output"
                        break
                    first = span["output"][1] + span["output_first"] * 12
                    last = first + span["count"] * 12
                elif ref in observations:
                    key, view, words = observations[ref]
                    if len(layouts[key]) != 1 or view["resource"] != geometry["vb_id"]:
                        rejected = "ambiguous_layout"
                        break
                    offset, = layouts[key]
                    first = view["va"] + view["first"] * 4 + words[offset] * 12
                    last = first + words[offset+1] * 12
                else:
                    rejected = "unresolved"
                    break
                if first < end and begin < last:
                    ranges.append((max(first, begin), min(last, end), ref))
            if rejected:
                stats[rejected] += 1
                continue
            ranges.sort()
            if not ranges or any((a - begin) % 12 or (b - begin) % 12 for a, b, _ in ranges):
                stats["gap_or_alignment"] += 1
                continue
            if any(ranges[i-1][1] > ranges[i][0] for i in range(1, len(ranges))):
                stats["overlap"] += 1
                continue
            refs = [ref for _, _, ref in ranges]
            indices = bounds.get((blas, index), IndexBounds(None, "non_indexed"))
            limits, refusal = indices.limits, indices.refusal
            containing = []
            if limits:
                low, high = limits
                containing = [ref for a, b, ref in ranges if a <= begin + low * 12 and begin + high * 12 < b]
                coverage["one_writer" if containing else "spans_or_gap"] += 1
            else:
                coverage["unverified"] += 1
            passes = [draw for draw, *_ in draws.get((scope, geometry_key(geometry)), [])
                      if all(precedes(ref, draw) for ref in refs)
                      and bisect_left(writes, draw) == bisect_left(writes, blas)
                      and indices.unchanged(writers[scope, geometry["ib_id"]], copies, blas, draw)]
            common = set.intersection(*(inputs[ref] for ref in refs))
            if len(containing) == 1 and containing[0] in cache and len(inputs[containing[0]]) == 1:
                writer, = containing
                _, _, _, vb, srv = next(iter(inputs[writer]))
                cache_status["indexed_windows"] += 1
                cache_status["raster_draws"] += len(passes)
                calls = []
                span = cache[writer]
                part = proposed.get(index)
                if part:
                    width = {57: 2, 42: 4}.get(geometry["format"])
                    if (width and plan["ib"] + part["first_index"] * width == geometry["ib"]
                            and part["indices"] == geometry["count"] and writer == (*blas[:2], part["writer"])
                            and span.get("submission_matches") and plan["hash"] in (vb, srv)
                            and span["source"] == (plan["source"], plan["offset"], geometry["vertices"] * 12)
                            and span["output"][1] == begin and part["vertices"] == span["count"]
                            and part["first_vertex"] == span["input_first"] == span["output_first"]):
                        verified.add(index)
                for draw in passes:
                    call, views = raster[draw]
                    bindings = call.get("raster_inputs", {})
                    report = len(components) < 256 and len(calls) < 16
                    if not report and not bindings.get("palette_ranges"):
                        continue
                    fetch = vertex_fetch(call, views, span, limits)
                    xyz = fetch.get("xyz")
                    previous = None
                    if xyz and xyz["status"] == "resolved" and not xyz["matches"]:
                        relative = begin + low * 12 - span["output"][1] - span["output_first"] * 12
                        address = views["xyz"]["va"] + xyz["offset"]
                        previous = previous_writer(scope, draw, writer, xyz, address, relative)
                        if previous:
                            xyz["previous_writer"] = previous
                    matching = []
                    for request in bindings.get("palette_ranges", []):
                        if request["hash"] in (vb, srv):
                            key = span["source"], request["owner"]
                            interval = request["first"], request["count"], writer
                            requests[key][interval].add(previous)
                            if (part and request["owner"] == plan["owner"] and request["hash"] == plan["hash"]
                                    and request["first"] == part["first_group"] and request["count"] == part["groups"]
                                    and call["start"] == part["first_index"] and not call["base"]):
                                drawn.add(interval)
                                matching.append(request)
                    emission = *draw[:2], call["draw"]
                    outputs = emitted.get(emission, [])
                    if part:
                        if ("projected_draws" not in part or len(matching) != 1 or "projected_draws" not in matching[0]
                                or part.get("mesh_scale", 1) is None or matching[0].get("mesh_scale", 1) is None):
                            incomplete = True
                        elif (matching[0]["projected_draws"] != part["projected_draws"]
                              or matching[0].get("mesh_scale") != part.get("mesh_scale")
                              or matching[0].get("projected_mesh") != part.get("projected_mesh")):
                            changed = True
                        elif emission in index_rejections:
                            outcomes["rejected_indices"] += 1
                        else:
                            outcomes[projection_outcome(part["projected_draws"], outputs, emission in skipped)] += 1
                    if report:
                        matches = None
                        if "override_hashes" in bindings:
                            matches = [f"{h:08x}" for h in bindings["override_hashes"] if h in (vb, srv)]
                        calls.append(dict(draw=draw, vs=f"{call['vs']:016x}" if "vs" in call else None,
                                          start=call["start"], count=call["count"], inputs=bindings, source_overrides=matches,
                                          fetch=fetch, rejected_indices=index_rejections.get(emission, []),
                                          processed=[o.get("processed") for o in outputs if o["type"] == "native"],
                                          emitted=Counter(o["type"] for o in outputs)))
                if len(components) < 256:
                    components.append(dict(frame=scope[1], blas=blas, slot=index, bounds=limits, writer=writer,
                                           hash_vb=f"{vb:08x}", hash_vb_srv=f"{srv:08x}", passes=calls, **span))
            if sum(b - a for a, b, _ in ranges) != end - begin:
                stats["gap_or_alignment"] += 1
                if len(common) == 1 and not geometry["transform"]:
                    source, = common
                    if source[2] == end - begin:
                        base = geometry["vb_id"], begin
                        partial[base] = source, [((a - begin) // 12, (b - begin) // 12, ref) for a, b, ref in ranges]
                        slots.append((index, base, len(passes)))
                        index_ranges.append(dict(slot=index, bounds=limits, refusal=refusal, writers=containing))
                continue
            stats["partitioned" if len(ranges) > 1 else "single"] += 1
            draw_matches["matched" if passes else "missing"] += 1
            for serial, offset, size, vb, srv in sorted(common):
                key = scope[0], serial, offset, size, vb, srv
                mesh = source_meshes.setdefault(key, dict(device=scope[0], resource=serial, offset=offset, bytes=size,
                                                         hash_vb=f"{vb:08x}", hash_vb_srv=f"{srv:08x}",
                                                         geometries=0, matched=0))
                mesh["geometries"] += 1
                mesh["matched"] += bool(passes)
            rank = not containing, not common, not passes, -len(ranges)
            at = bisect_right(examples, rank, key=lambda entry: entry[0])
            if at < 32:
                example = dict(blas=blas, geometry=index, vertices=geometry["vertices"], draws=passes[:8],
                               bounds=limits, index_refusal=refusal, index_writers=containing,
                               sources=[f"{s[-1]:08x}" for s in sorted(common)],
                               intervals=[[(a - begin) // 12, (b - begin) // 12, ref]
                                          for a, b, ref in ranges[:64]])
                examples.insert(at, (rank, example))
                del examples[32:]
        matched = False
        if not desc.get("partial") and len(desc.get("geometry", [])) == desc["count"]:
            for (source, owner), spans in requests.items():
                ranges = palette_ranges(spans, cache, constants)
                if not ranges:
                    cache_status["unresolved_palette"] += 1
                    continue
                if plan and owner == plan["owner"] and drawn == spans.keys() and len(ranges) == len(proposed):
                    matched = True
                palette = dict(frame=scope[1], blas=blas, source=source, owner=owner, ranges=ranges)
                if all(len(refs) == 1 and None not in refs for refs in spans.values()):
                    prior_ranges = [(first, count, ref) for (first, count, _), (ref,) in spans.items()]
                    if earlier := palette_ranges(prior_ranges, cache, constants):
                        palette["previous_ranges"] = earlier
                palettes.append(palette)
        if "skin_plan" in desc:
            if not plan:
                skin_plans["unresolved_submission"] += 1
            elif not verified or len(verified) != len(plan["sections"]):
                skin_plans["unverified_indices"] += 1
            else:
                skin_plans["matched_draws" if matched else "indices_only"] += 1
                if matched and any("projected_draws" in part for part in plan["sections"]):
                    if changed:
                        draw_projections["changed"] += 1
                    elif incomplete:
                        draw_projections["incomplete"] += 1
                    else:
                        draw_projections["consistent"] += 1
                        status = projected_mesh_status(plan["sections"])
                        mesh_projections[status] += 1
                        if status == "within_bounds" and "projected_palette" in plan:
                            palette_projections["covered" if plan["projected_palette"] else "uncovered"] += 1
                        projection_outcomes.update(outcomes)
        # The union can identify a split mesh, but only the actual index
        # values can prove which interval each geometry reads.
        if len(partial) < 2 or len(slots) != desc["count"] or desc.get("partial"):
            continue
        sources = {source for source, _ in partial.values()}
        if len(sources) != 1:
            continue
        serial, offset, size, vb, srv = sources.pop()
        spans = sorted((a, b, base, ref) for base, (_, ranges) in partial.items() for a, b, ref in ranges)
        if (spans[0][0] or spans[-1][1] * 12 != size
                or any(spans[i-1][1] != spans[i][0] for i in range(1, len(spans)))):
            continue
        split_bases.append(dict(frame=scope[1], blas=blas, source=serial, offset=offset, vertices=size // 12,
                                hash_vb=f"{vb:08x}", hash_vb_srv=f"{srv:08x}", slots=slots, intervals=spans,
                                index_ranges=index_ranges))
    return dict(layouts=[dict(cs=f"{cs:016x}", cb=cb, words=n, space=space, uav=reg, options=options)
                         for (cs, cb, n, space, reg), options in layouts.items()], geometry=stats, draws=draw_matches,
                source_meshes=list(source_meshes.values()), split_bases=split_bases, index_coverage=coverage,
                examples=[example for _, example in examples], cache_status=cache_status, components=components,
                deformations=deformations, palettes=palettes, skin_plans=skin_plans, draw_projections=draw_projections,
                projection_outcomes=projection_outcomes, mesh_projections=mesh_projections,
                palette_projections=palette_projections, deformation_projections=deformation_projections)


def analyze(path):
    with path.open(encoding="utf-8") as stream:
        return analyze_events(map(json.loads, stream))


def analyze_events(events):
    records = defaultdict(list)
    registration = Counter()
    between_samples = Counter()
    buffers = {}
    submissions = []
    samples = defaultdict(dict)
    programs = defaultdict(list)
    states = {}
    hit_groups = defaultdict(set)
    synchronization = []
    reasons = Counter()
    for event in events:
        kind = event["type"]
        if kind == "submit":
            submissions.append(event)
        elif kind == "frame_selection":
            for key in ("draws", "native_draws", "dispatches", "private_dispatches"):
                between_samples[key] += event[key]
        elif kind == "skin_build":
            if not event["windows"]:
                between_samples["unresolved_skin_partitions"] += 1
            elif not event["pose"]:
                between_samples["missing_poses"] += 1
            elif event["writers"] > event["sections"]:
                between_samples["multi_output_builds"] += 1
        elif kind == "raster_fallback":
            for reason, count in event["reasons"].items():
                between_samples[f"raster_fallback_{reason}"] += count
        elif kind == "skin_detection":
            registration[event.get("rejected", "detections")] += 1
        elif kind in ("signal", "wait"):
            synchronization.append(event)
        elif kind == "sample":
            samples[event["order"], event["index"], event["record"], event["ordinal"]].update(event)
        elif kind == "state":
            states[event["device"], event["id"]] = event
            for shader in event.get("raygens", []):
                programs[event["device"], event["id"], shader["identifier"]].append(shader["name"])
            for group in event.get("hit_groups", []):
                hit_groups[event["device"], event["id"], group["identifier"]].add(group["name"])
            for sub in event.get("subobjects", []):
                if "hit" in sub and "identifier" in sub:
                    hit_groups[event["device"], event["id"], sub["identifier"]].add(sub["hit"])
        elif kind == "limit":
            reasons["capture_limit"] += 1
        else:
            for view in event.get("views", ()):
                if view.get("va") and view.get("resource") and view.get("bytes"):
                    buffers[view["resource"]] = view["va"], view["bytes"]
            if (kind == "indices" and (source := event.get("source")) and source.get("bytes")
                    and source["resource"] == event["resource"]):
                buffers[event["resource"]] = event["address"] - source["offset"], source["bytes"]
            records[event["record"]].append(event)

    joins = defaultdict(Counter)
    precedes = queue_dependencies(submissions, synchronization, reasons)
    builds = []
    consumers = defaultdict(list)
    passes = defaultdict(list)
    sources = {}
    hit_tables = {}
    hit_views = {}
    hit_programs = []
    hit_program_ids = {}
    hit_rows = {}
    counts = Counter()
    examples = []
    draws = defaultdict(list)
    raster = {}
    writers = defaultdict(list)
    index_samples = defaultdict(list)
    copies = {}
    uav_transitions = defaultdict(list)
    skins = defaultdict(list)
    dispatches = {}
    constants = {}
    mesh_matches = Counter()
    mesh_builds = Counter()
    mesh_results = []
    completed_meshes = defaultdict(list)
    prepared_materials = {}
    mesh_at_use = Counter()
    material_joins = Counter()
    material_probes = []
    ray_uploads = Counter()
    hit_scene_proposals = Counter()
    guard_selections = {"raster": Counter(), "dispatch": Counter()}
    inline_tables = Counter()
    inline_profiles = {}
    inline_access = Counter()
    visibility_bindings = Counter()
    index_errors = Counter()
    skin_writes = defaultdict(list)
    scenes = {}
    bottom = {}
    emitted = defaultdict(list)
    skipped = {}
    index_rejections = defaultdict(list)
    epochs = Counter()
    history = {}
    history_epoch = Counter()
    replayed = Counter(s["record"] for s in submissions)

    def collect_probes(sample, parts, frame, consumer):
        materials = {p["slot"]: p["materials"] for p in parts if "materials" in p}
        for batch in sample.get("material_hits", ()):
            versions = materials.get(batch["slot"], {}).get(str(batch["source"]))
            if not versions or len(versions) != len(batch["runs"]):
                reasons["unmatched_material_probe"] += 1
                continue
            runs = [dict(run, replacement=version) for run, version in zip(batch["runs"], versions, strict=True)]
            material_probes.append(dict(batch, frame=frame, consumer=consumer, runs=runs))

    def match(name, candidates):
        counter = joins[name]
        counter["candidates"] += len(candidates)
        if not candidates:
            counter["missing"] += 1
        elif len(candidates) > 1:
            counter["ambiguous"] += 1
        else:
            counter["unique"] += 1
            return candidates[0]
        return None

    def groups_at(ref, record):
        device, state, record_count, hits, runs = hit_tables[ref]
        if record >= record_count:
            return []
        if not runs:
            return hits[record]
        run = bisect_right(runs, record, key=lambda entry: entry[0]) - 1
        return sorted(hit_groups.get((device, state, runs[run][1]), ())) if run >= 0 else []

    # A site visits an arithmetic progression per active instance. Count
    # overlapping progressions without expanding the complete hit table.
    @lru_cache(maxsize=16)
    def hit_ranges(tlas, mask, multiplier, residue):
        starts, ends, unknown = [], [], []
        for active, base, count in hit_rows[tlas]:
            if not (active & mask) or base % multiplier != residue:
                continue
            if count:
                starts.append(base)
                ends.append(base + multiplier * count)
            else:
                unknown.append(base)
        return sorted(starts), sorted(ends), sorted(unknown)

    @lru_cache(maxsize=16)
    def shared_hits(tlas, mask):
        known, unknown = Counter(), Counter()
        for active, base, count in hit_rows[tlas]:
            if active & mask:
                if count:
                    known[base] += count
                else:
                    unknown[base] += 1
        return known, unknown

    def hit_users(ref, tlas, record):
        known = unknown_rows = unknown_sites = 0
        for call in sources[ref]["trace_calls"]:
            mask = call.get("mask", 255)
            if not mask:
                continue
            if call.get("contribution", 16) >= 16 or call.get("multiplier", 65536) >= 65536:
                unknown_sites += 1
                continue
            offset = record - call["contribution"]
            if offset < 0:
                continue
            if step := call["multiplier"]:
                starts, ends, unknown = hit_ranges(tlas, mask, step, offset % step)
                known += bisect_right(starts, offset) - bisect_right(ends, offset)
                unknown_rows += bisect_right(unknown, offset)
            else:
                hits, unknown = shared_hits(tlas, mask)
                known += hits[offset]
                unknown_rows += unknown[offset]
        return dict(known=known, unknown_rows=unknown_rows, unknown_sites=unknown_sites)

    def trace_records(ref, tlas, instance, geometry_index, geometry):
        records = []
        for site, call in enumerate(sources[ref].get("trace_calls", [])):
            if not (call.get("mask", 255) & hit_rows[tlas][instance[0]][0]):
                continue
            if call.get("contribution", 16) < 16 and call.get("multiplier", 65536) < 65536:
                record = instance[2] + call["contribution"] + geometry_index * call["multiplier"]
                groups = groups_at(ref, record)
                entry = dict(site=site, index=record, groups=groups, users=hit_users(ref, tlas, record))
                if len(groups) == 1:
                    device, state, *_ = hit_tables[ref]
                    key = device, state, groups[0]
                    if key not in hit_program_ids:
                        hit_program_ids[key] = len(hit_programs)
                        hit_programs.append(dict(device=device, state=state, group=groups[0],
                                                 **hit_stages(states, *key),
                                                 layout=local_layout(states, *key)))
                    entry["program"] = hit_program_ids[key]
                    program = hit_programs[entry["program"]]
                    if program["layout"] and ref in hit_views:
                        entry.update(hit_bindings(program, record, *hit_views[ref]))
                        match_raw_inputs(entry["buffers"], geometry, buffers)
                records.append(entry)
        return records

    next_list = None
    next_prefix = "unknown"
    for submit in sorted(submissions, key=lambda s: (s["order"], s["index"])):
        order, index, record = submit["order"], submit["index"], submit["record"]
        prefix = "first" if not index else next_prefix if next_list == (order, index) else "unknown"
        next_list = (order, index + 1)
        if submit["dropped"] or not records[record] or prefix == "unknown":
            next_prefix = "unknown"
        elif prefix == "other_commands":
            next_prefix = prefix
        else:
            next_prefix = "barriers_only"
        window = (submit["device"], submit["frame"])
        generation = submit.get("generation")
        if not generation or submit["dropped"] or not records[record]:
            history_epoch[window[0]] += 1
        reasons["dropped"] += submit["dropped"]
        for event in records[record]:
            kind = event["type"]
            if next_prefix == "barriers_only" and (kind not in ("transition", "uav") or event.get("predicated")):
                next_prefix = "other_commands"
            counts[kind] += 1
            scope = (*window, epochs[window])
            ordinal = event["ordinal"]
            ref = (order, index, ordinal)
            # Ordinary draw records enumerate only SRV tables. A missing read cannot overwrite cached positions.
            partial_writes = event.get("partial_writes", event.get("partial_tables")) and (
                kind != "draw" or event.get("inline_candidates"))
            if (kind in ("alias", "unsupported") or event.get("predicated") or event.get("overrides")
                    or partial_writes or event.get("unknown_root") or event.get("unknown_writes")):
                history_epoch[window[0]] += 1
            elif generation and kind in ("dispatch", "draw", "copy", "indirect", "rays"):
                history[ref] = (generation, submit["queue"], history_epoch[window[0]])
            sample = samples.get((order, index, record, ordinal), {})
            if kind == "draw" and "raster_selection" in sample:
                guard_selections["raster"][sample["raster_selection"]] += 1
            elif kind == "indirect" and "dispatch_selection" in sample:
                guard_selections["dispatch"][sample["dispatch_selection"]] += 1
            if "private_visibility_tlas" in event:
                visibility_bindings["private_at_recording"] += 1
            elif "pending_visibility_tlas" in event or "pending_visibility_source" in event:
                if "submitted_as" not in sample:
                    visibility_bindings["unknown_submission"] += 1
                elif "pending_visibility_source" in event and sample.get("private_visibility_tlas"):
                    visibility_bindings["private_across_lists"] += 1
                    collect_probes(sample, sample.get("visibility_parts", ()), scope[1], ref)
                elif "pending_visibility_tlas" in event and sample.get("private_visibility_tlas") == event["pending_visibility_tlas"]:
                    visibility_bindings["private_at_submission"] += 1
                else:
                    visibility_bindings["native_at_submission"] += 1
            if submit["dropped"] or event.get("predicated") or event.get("overrides") or event.get("unknown_writes"):
                epochs[window] += 1
                if submit["dropped"]:
                    reasons["partial_record"] += 1
                    break
                reason = next(key for key in ("overrides", "predicated", "unknown_writes") if event.get(key))
                reasons[reason] += 1
                continue
            if event.get("partial_tables"):
                reasons["partial_tables"] += 1
            local = []
            if kind in ("dispatch", "indirect", "rays", "graphics", "draw", "copy"):
                passes[scope].append((ref, event, local))
            if kind == "unsupported":
                reasons[event["reason"]] += 1
            elif kind == "skin":
                skin = (ref, event["mod"], event["count"], event["stride"])
                skins[scope, order, index, event["dispatch"], event["native_id"], event["native"]].append(skin)
                if "skin_write" in event:
                    skin_writes[scope, event["skin_write"]].append(skin)
            elif kind in ("dispatch", "indirect", "rays"):
                if kind == "dispatch":
                    dispatches[ref] = event["dispatch"]
                    if "cb_words" in sample:
                        constants[ref] = event, sample
                    elif "cb_sample" in event:
                        reasons["constants_" + event["cb_sample"]] += 1
                declared = event.get("cs_uav")
                outputs = {root["resource"] for root in event.get("roots", []) if root["type"] == 4 and root.get("resource")}
                for view in event.get("views", []):
                    if view["kind"] != 3 or not view.get("va"):
                        continue
                    if (declared is not None and not view["space"] and view["reg"] < 64
                            and not declared & (1 << view["reg"])):
                        continue
                    outputs.add(view["resource"])
                for resource in outputs:
                    writers[scope, resource].append(ref)
            elif kind in ("copy", "clear") and event["dst_id"]:
                writers[scope, event["dst_id"]].append(ref)
                copies[ref] = event["dst_offset"], event["bytes"]
            elif kind == "indices":
                source = event["source"]
                if "bounds" in sample and source and source["resource"] == event["resource"]:
                    key = (scope, event["resource"]), event["address"], event["count"], event["width"]
                    index_samples[key].append((ref, source["offset"], sample["bounds"], event["deferred"]))
                else:
                    reasons["indices_" + event["sample"]] += 1
            elif kind == "transition" and event["after"] == 8 and not event["flags"]:
                uav_transitions[scope, event["resource"]].append(ref)
            elif kind == "draw":
                raster[ref] = event, sample.get("vertex_views", {})
                for request in event.get("raster_inputs", {}).get("palette_ranges", ()):
                    if "mod_enabled" in request:
                        registration["enabled_candidates" if request["mod_enabled"] else "disabled_candidates"] += 1
                key = geometry_key(event)
                if key is None:
                    joins["draw_to_buffer_writer"]["rejected"] += 1
                else:
                    writes = writers.get((scope, event["vb_id"]), [])
                    writer = match("draw_to_buffer_writer", writes)
                    if writer and not precedes(writer, ref):
                        reasons["unordered_writer"] += 1
                        writer = None
                    skin = None
                    if writer in dispatches:
                        options = skins.get((scope, *writer[:2], dispatches[writer], event["vb_id"], event["vb"]), [])
                        if options:
                            skin = match("writer_to_skin", options)
                    draws[scope, key].append((ref, event["draw"], writer, skin))
            elif kind in ("native", "mod", "unsupported_draw"):
                if "native_textures" in sample:
                    event = dict(event, native_textures=sample["native_textures"])
                if "material_sources" in sample:
                    event = dict(event, material_sources=sample["material_sources"], hit_coordinates=sample.get("hit_coordinates", []))
                emitted[order, index, event["draw"]].append(event)
                if "index_error" in event:
                    index_errors[event["index_error"]] += 1
            elif kind == "rejected_indices":
                index_rejections[order, index, event["draw"]].append(event)
                index_errors["rejected_indices"] += 1
            elif kind == "mesh_build":
                if event["sample"] != "queued":
                    mesh_builds[event["sample"]] += 1
                    continue
                size = sample.get("mesh_bytes")
                writes = skin_writes[scope, event["skin_write"]]
                selected = emitted[order, index, event["draw"]]
                if size is None:
                    mesh_builds["missing_result"] += 1
                elif not 0 < size <= event["capacity"] <= event["allocated"]:
                    mesh_builds["invalid_size"] += 1
                elif len(writes) != 1 or not precedes(writes[0][0], ref):
                    mesh_builds["unresolved_skin"] += 1
                elif (len(selected) != event["draws"] or sum(d["count"] for d in selected) != event["indices"]
                      or any(d["type"] != "mod" or d.get("skin_write") != event["skin_write"]
                             or d["vb"] != writes[0][1] or d["stride"] != writes[0][3]
                             or d["vb_bytes"] != writes[0][2] * writes[0][3] or not d.get("index_id")
                             for d in selected)):
                    mesh_builds["inconsistent_draws"] += 1
                else:
                    mesh_builds["built"] += 1
                    completed_meshes[scope, writes[0][0], selection_key(selected)].append(ref)
                    if "material_sources" in sample:
                        prepared_materials[ref] = (set(sample["material_sources"]), sample.get("hit_coordinates"))
                    if len(mesh_results) < 32:
                        mesh_results.append(dict(build=ref, writer=writes[0][0], frame=scope[1],
                                                 vertices=writes[0][2], draws=len(selected), indices=event["indices"],
                                                 allocated=event["allocated"], result=size))
            elif kind == "skipped_draw":
                skipped[order, index, event["draw"]] = ref
            elif kind == "alias":
                epochs[window] += 1
                reasons["alias"] += 1
            elif kind == "copy_as":
                bottom.pop((scope, event["dst"]), None)
                scenes.pop((scope, event["dst"]), None)
                reasons["as_copy"] += 1
            elif kind == "blas":
                if "skin_plan" in sample:
                    event = dict(event, skin_plan=sample["skin_plan"])
                bottom[scope, event["dst"]] = ref, event
                builds.append((scope, ref, event))
                scenes.pop((scope, event["dst"]), None)
            elif kind == "tlas":
                for candidate in sample.get("mesh_candidates", []):
                    status = "unverified_indices" if candidate.get("packed") is False else "selected"
                    mesh_matches[candidate.get("reason", status)] += 1
                rows = defaultdict(list)
                if "rows" not in sample:
                    reasons["instances_" + event["sample"]] += 1
                sampled_rows = sample.get("rows", [])
                if sampled_rows and len(sampled_rows) != event["count"]:
                    reasons["incomplete_instances"] += 1
                    sampled_rows = []
                sizes = sample.get("geometry_counts")
                if sizes is not None and len(sizes) != len(sampled_rows):
                    reasons["incomplete_geometry_counts"] += 1
                    sizes = []
                hit_rows[ref] = []
                for row_index, row in enumerate(sampled_rows):
                    count = sizes[row_index] if sizes else 0
                    if sizes is None and (build := bottom.get((scope, row[0]))):
                        if not build[1].get("predicated") and precedes(build[0], ref):
                            count = build[1]["count"]
                    hit_rows[ref].append((row[2] if row[0] else 0, row[3], count))
                    if row[0] and row[2]:
                        rows[row[0]].append((row_index, row[1], row[3]))
                scenes[scope, event["dst"]] = ref, rows
                bottom.pop((scope, event["dst"]), None)

            indirect = kind == "indirect"
            pipeline = kind == "rays" or (indirect and "state" in event)
            if not pipeline and not event.get("inline_candidates"):
                continue
            if kind == "indirect" and event["arguments"] != 1:
                reasons["indirect_state_changes"] += 1
                continue
            trace_calls = []
            heap = {}
            if pipeline:
                if indirect:
                    counts["indirect_rays"] += 1
                    if "size" not in sample:
                        reasons["arguments_" + event["sample"]] += 1
                        continue
                if not all(sample["size"] if indirect else event["size"]):
                    reasons["empty_dispatch"] += 1
                    continue
                if "identifier" not in sample:
                    reasons["indirect_raygen_missing" if indirect else "raygen_" + event["sample"]] += 1
                raygen = match("identifier_to_export", programs.get(
                    (submit["device"], event["state"], sample.get("identifier")), []))
                if raygen:
                    trace_calls = raygen_calls(states, submit["device"], event["state"], raygen)
                if (owner := sample.get("local_heap", sample.get("hit_heap"))) is not None:
                    heap = samples.get((order, index, record, owner), {})
                if raygen and "local" in sample:
                    views = heap if "local_heap" in sample else event
                    for flag in ("partial_local_views", "partial_uavs"):
                        if views.get(flag):
                            reasons[flag] += 1
                    local.extend(local_bindings(states, submit["device"], event["state"], sample, raygen, views))
                    if not local:
                        reasons["unresolved_local_record"] += 1
                hits = [sorted(hit_groups.get((submit["device"], event["state"], value), ())) for value in sample.get("hits", [])]
                if indirect and sample.get("hit_bytes") and not sample.get("hit_runs"):
                    reasons["indirect_hit_table_missing"] += 1
                if event.get("hit_sample"):
                    if not hits and not sample.get("hit_runs"):
                        reasons["hit_table_" + event["hit_sample"]] += 1
                    elif sample.get("hit_bytes", len(hits) * event["hit_stride"]) < event["hit_bytes"]:
                        reasons["partial_direct_hit_table"] += 1
            else:
                counts["inline_candidate"] += 1
                if not all(sample.get("groups", event.get("groups", []))):
                    reasons["empty_dispatch"] += 1
                    continue
                raygen = None
                hits = []
            bindings = set()
            shaders = {stage: event[stage] for stage in event.get("inline_candidates", [])}
            if not pipeline and "inline_queries" in event:
                unresolved = False
                for stage, shader in shaders.items():
                    queries = event["inline_queries"].get(stage, [])
                    if not queries:
                        unresolved = True
                        inline_access["unresolved"] += 1
                    for site, query in enumerate(queries):
                        access = query["access"]
                        inline_access[access] += 1
                        key = stage, shader, site, query.get("param"), query.get("index")
                        if key not in inline_profiles and len(inline_profiles) < 64:
                            inline_profiles[key] = dict(stage=stage, shader=shader, site=site, calls=0,
                                                        submission_prefix=Counter(), **query)
                        if key in inline_profiles:
                            inline_profiles[key]["calls"] += 1
                            inline_profiles[key]["submission_prefix"][prefix] += 1
                        if "param" not in query or access == "unresolved":
                            unresolved = True
                        else:
                            bindings.add((query["space"], query["reg"], query["param"], query.get("index")))
                if unresolved or len(bindings) != 1:
                    reasons["unresolved_inline_query" if unresolved else "multiple_inline_bindings"] += 1
                    continue
            tables = event.get("as", [])
            if not pipeline:
                if event.get("partial_volatile_srvs"):
                    inline_tables["incomplete"] += 1
                    continue
                volatile = [s for s in tables if s.get("flags", 0) & 1]
                if event.get("volatile_srvs"):
                    if "submitted_as" not in sample:
                        inline_tables["missing_submission"] += 1
                        continue
                    submitted = sample["submitted_as"]
                    previous = [{k: v for k, v in slot.items() if k != "flags"} for slot in volatile]
                    inline_tables["unchanged" if previous == submitted else "changed"] += 1
                    tables = [s for s in tables if not s.get("flags", 0) & 1] + submitted
                elif volatile:
                    inline_tables["record_only"] += 1
            slots = tables + [r for r in event.get("roots", []) if r["type"] == 3]
            upload = sample.get("submitted_raygen")
            if pipeline and indirect and upload:
                live = sample.get("raygen_scene", {})
                if "ray_upload_match" not in sample:
                    ray_uploads["unverified"] += 1
                elif (sample["ray_upload_match"] and upload["record"] == sample.get("raygen")
                      and all(upload[k] == live.get(k) for k in ("address", "table"))):
                    ray_uploads["matched"] += 1
                else:
                    ray_uploads["mismatch"] += 1
                    upload = None
            if pipeline and (binding := sample.get("raygen_scene")):
                # Cross-check the submitted descriptor against the local root
                # association and the actual handle in the executed record.
                slots = [v for v in local if v.get("address") == binding["address"]
                         and v.get("handle") == binding["table"] + binding["offset"] * heap["hit_increment"]
                         and (v["space"], v["reg"]) == (binding["space"], binding["reg"])]
                if len(slots) != 1:
                    reasons["raygen_scene_mismatch"] += 1
                    continue
            else:
                slots.extend(v for v in local if "address" in v)
            if bindings:
                slots = [s for s in slots if (s["space"], s["reg"], s["param"], s.get("index")) in bindings]
                if len(slots) != 1:
                    reasons["ambiguous_inline_slot" if slots else "missing_inline_slot"] += 1
                    continue
            candidates = [(slot, scenes[scope, slot["address"]]) for slot in slots
                          if (scope, slot["address"]) in scenes and precedes(scenes[scope, slot["address"]][0], ref)]
            scene = match("consumer_to_tlas", candidates)
            if not scene:
                continue
            slot, (tlas, rows) = scene
            outputs = [v["resource"] for v in event.get("views", []) + local if v["kind"] == 3 and v["resource"]]
            if pipeline and not outputs:
                reasons["unresolved_pipeline_output"] += 1
            sources[ref] = dict(frame=scope[1], consumer=ref, raygen=raygen, indirect=indirect,
                                groups=sample.get("groups", event.get("groups")), size=sample.get("size", event.get("size")),
                                register=slot["reg"], space=slot["space"], outputs=outputs, graphics_reads=[], inline_shaders=shaders)
            runs = sample.get("hit_runs", [])
            record_count = sample["hit_bytes"] // sample["hit_stride"] if runs else len(hits)
            hit_tables[ref] = submit["device"], event.get("state"), record_count, hits, runs
            if "hit_heap" in sample or "hit_start" in heap:
                for flag in ("partial_hit_buffers", "partial_hit_textures", "partial_hit_cbvs"):
                    if heap.get(flag):
                        reasons[flag] += 1
                if sample.get("partial_hit_args"):
                    reasons["partial_hit_args"] += 1
                fields = {address: (resource, word) for resource, address, word in heap.get("uploaded_selector_words", [])}
                fields.update((address, (resource, word)) for source in ("submitted_selector_words", "selector_words")
                              for resource, address, word in sample.get(source, []))
                hit_views[ref] = heap, HitArguments(sample, record_count), fields

            if trace_calls:
                sources[ref]["trace_calls"] = trace_calls
            if pipeline and "raygen_scene" in sample:
                sources[ref]["raygen_scene"] = sample["raygen_scene"]
                candidate = sample.get("ray_scene_candidate")
                if candidate and upload and sample.get("ray_upload_match"):
                    if (tuple(candidate["build"]) == tlas and candidate["tlas"] == slot["address"]
                            and len(rows.get(candidate["blas"], ())) == 1):
                        sources[ref]["ray_scene_candidate"] = candidate
                        ray_uploads["linked_scene"] += 1
                        if "hit_scene" in candidate:
                            if not candidate["hit_scene"]:
                                hit_scene_proposals["native"] += 1
                            elif candidate.get("hit_geometry"):
                                hit_scene_proposals["draw_geometry"] += 1
                            elif candidate.get("hit_materials"):
                                hit_scene_proposals["mod_textures"] += 1
                            elif candidate["hit_scene"] == candidate["private"] and any(p["mod"] for p in candidate["parts"]):
                                hit_scene_proposals["mod_geometry"] += 1
                            else:
                                hit_scene_proposals["hidden_only"] += 1
                        collect_probes(sample, candidate["parts"], scope[1], ref)
                    else:
                        reasons["ray_scene_mismatch"] += 1
            for address, instances in rows.items():
                build = bottom.get((scope, address))
                if not build or not precedes(build[0], tlas):
                    joins["row_to_blas"]["missing" if not build else "rejected"] += len(instances)
                    continue
                joins["row_to_blas"]["candidates"] += len(instances)
                joins["row_to_blas"]["unique"] += len(instances)
                blas, desc = build
                # The contribution is only the base. Shader arguments can
                # add a ray offset and a multiplier times GeometryIndex().
                base_groups = [groups_at(ref, base) for _, _, base in instances[:8]] if record_count else []
                consumers[blas].append(dict(tlas=tlas, instances=instances[:8], instance_count=len(instances),
                                            consumer=ref, indirect=indirect, raygen=raygen,
                                            outputs=outputs, base_groups=base_groups, inline_shaders=shaders,
                                            inline=event.get("inline_candidates"), space=slot["space"], register=slot["reg"]))
                for geometry_index, geometry in enumerate(desc.get("geometry", [])):
                    key = geometry_key(geometry) if geometry["type"] == 0 else None
                    if not key or geometry["transform"]:
                        joins["geometry_to_draw"]["rejected"] += 1
                        continue
                    matched = match("geometry_to_draw", draws.get((scope, key), []))
                    if not matched:
                        continue
                    draw, number, writer, skin = matched
                    if any(bisect_left(writes, blas) != bisect_left(writes, draw)
                           for writes in (writers[scope, geometry["vb_id"]], writers[scope, geometry["ib_id"]])):
                        reasons["intervening_write"] += 1
                        continue
                    effective = emitted.get((*draw[:2], number), [])
                    if not effective or not writer or not precedes(writer, blas):
                        reasons["missing_draw_or_prior_writer"] += 1
                        continue
                    joins["draw_to_instance"]["candidates"] += len(instances)
                    if len(instances) != 1:
                        joins["draw_to_instance"]["ambiguous"] += 1
                        continue
                    joins["draw_to_instance"]["unique"] += 1
                    if len(examples) < 32:
                        examples.append(dict(frame=scope[1], writer=writer, draw=draw,
                                             skin=skin, effective=effective[:8], blas=blas, geometry=geometry_index,
                                             tlas=tlas, instance=instances[0], space=slot["space"], register=slot["reg"],
                                             consumer=ref, raygen=raygen, base_groups=base_groups, inline=event.get("inline_candidates"),
                                             inline_shaders=shaders, trace_records=trace_records(ref, tlas, instances[0], geometry_index, geometry),
                                             indirect=indirect, raygen_address=sample.get("raygen", event.get("raygen"))))

    # Raster and AS reads may be concurrent after a common skin write.
    # Keep every pass here, even when a TLAS snapshot is unavailable.
    comparisons = []
    for scope, blas, desc in builds:
        for index, geometry in enumerate(desc.get("geometry", [])):
            if geometry["type"] != 0 or geometry["transform"]:
                continue
            key = geometry_key(geometry)
            if not key:
                continue
            related = []
            selections = {}
            decisions = []
            for draw, number, writer, skin in draws.get((scope, key), []):
                if not writer or not skin or not precedes(skin[0], writer) or not precedes(writer, blas):
                    continue
                if any(bisect_left(writes, blas) != bisect_left(writes, draw)
                       for writes in (writers[scope, geometry["vb_id"]], writers[scope, geometry["ib_id"]])):
                    continue
                emission = *draw[:2], number
                outputs = emitted.get(emission, [])
                skip = skipped.get(emission)
                resolved = (*draw[:2], outputs[-1]["ordinal"]) if outputs else skip
                selection = selection_key(outputs)
                if resolved and emission not in index_rejections:
                    decisions.append((resolved, (skin[0], bool(skip), selection), outputs))
                selections[bool(skip), selection] = outputs
                related.append(dict(draw=draw, writer=writer, replacement=skin[1], vertices=skin[2], stride=skin[3],
                                    mod=sum(o["type"] == "mod" and o["vb"] == skin[1] for o in outputs),
                                    total=len(outputs), skipped=bool(skip), resolved=resolved,
                                    rejected_indices=index_rejections.get(emission, [])))
            if related:
                match("skinned_geometry_to_pass", related)
                uses = []
                for use in consumers[blas]:
                    invocation = use["consumer"]
                    prior = [(choice, outputs) for d, choice, outputs in decisions if precedes(d, invocation)]
                    later = sum(precedes(invocation, d) for d, *_ in decisions)
                    if use["instance_count"] != 1:
                        status = "shared_blas"
                    elif len(prior) + later != len(related):
                        status = "unordered_or_unresolved"
                    elif not prior:
                        status = "no_prior_decision"
                    elif len({choice for choice, _ in prior}) != 1:
                        status = "conflicting_passes"
                    else:
                        (writer, hidden, key), selected = prior[0]
                        if hidden and not key:
                            status = "skipped"
                        elif prior_builds := [b for b in completed_meshes.get((scope, writer, key), ()) if precedes(b, invocation)]:
                            status = "built_before_use"
                        elif any(o.get("skin_write") and not o.get("index_id") for o in selected):
                            status = "unverified_indices"
                        else:
                            status = "no_confirmed_build"
                    mesh_at_use[status] += 1
                    records = []
                    if use["instance_count"] == 1 and (len(uses) < 16 or status == "built_before_use"):
                        records = trace_records(invocation, use["tlas"], use["instances"][0], index, geometry)
                    coordinates = None
                    if status == "built_before_use":
                        sources_at_build = None
                        raster_passes = [outputs for _, outputs in prior]
                        colors = [draw for outputs in raster_passes if (draw := first_color(outputs)) is not None]
                        if any("material_sources" in draw for draw in colors):
                            sources_at_build = set().union(*(draw.get("material_sources", ()) for draw in colors))
                            for draw in colors:
                                read = {t["resource"] for t in draw.get("native_textures", ())}
                                sources_at_build -= read.difference(draw.get("material_sources", ()))
                            channels = [draw.get("hit_coordinates", ()) for draw in colors]
                            coordinates = [uv for uv in channels[0] if all(uv in other for other in channels[1:])]
                        elif len(prior_builds) == 1 and prior_builds[0] in prepared_materials:
                            sources_at_build, coordinates = prepared_materials[prior_builds[0]]
                        for record in records:
                            match_raster_inputs(record.get("buffers", ()), raster_passes)
                            for texture in record.get("textures", ()):
                                candidate = material_candidate(raster_passes, texture)
                                if candidate["status"] in ("unique", "partial") and sources_at_build is not None:
                                    candidate["prepared"] = texture["resource"] in sources_at_build
                                material_joins[candidate["status"]] += 1
                                texture["raster"] = candidate
                    if len(uses) < 16:
                        consumer = dict(use, prior_passes=len(prior), later_passes=later, mesh=status, trace_records=records)
                        if coordinates is not None:
                            consumer["hit_coordinates"] = coordinates
                        uses.append(consumer)
                if len(comparisons) < 64:
                    coverage = index_coverage(next(iter(selections.values()))) if len(selections) == 1 else None
                    comparisons.append(dict(frame=scope[1], blas=blas, address=desc["dst"], geometry=index,
                                            vertices=geometry["vertices"], count=geometry["count"], passes=related[:16],
                                            distinct_selections=len(selections), index_coverage=coverage, consumers=uses))
    for events in passes.values():
        if any(ref in sources for ref, _, _ in events):
            output_uses(events, sources, precedes)
    bounds = index_bounds(builds, index_samples, writers, copies, precedes)
    windows = position_windows(builds, writers, constants, uav_transitions, draws, precedes, bounds, raster, emitted, skipped,
                               index_rejections, history, epochs, copies)
    for mesh in windows["split_bases"] + windows["examples"]:
        mesh["consumers"] = consumers[mesh["blas"]][:16]
    return dict(submissions=len(submissions), replays=sum(n-1 for n in replayed.values()),
                events=counts, fences=Counter(e["type"] for e in synchronization), joins=joins,
                mesh_candidates=mesh_matches, position_windows=windows, inline_tables=inline_tables,
                inline_access=inline_access, inline_profiles=list(inline_profiles.values()), visibility_bindings=visibility_bindings,
                mesh_builds=mesh_builds, mesh_results=mesh_results, mesh_at_use=mesh_at_use, material_joins=material_joins,
                index_errors=index_errors, registration=registration, material_probes=material_probes, ray_uploads=ray_uploads,
                hit_scene_proposals=hit_scene_proposals, guard_selections=guard_selections, between_samples=between_samples,
                verified_index_ranges=sum(b.limits is not None for b in bounds.values()),
                index_refusals=Counter(b.refusal for b in bounds.values() if b.refusal),
                reasons=+reasons, candidates=examples, skinned_geometry=comparisons, hit_programs=hit_programs,
                output_uses=list(sources.values())[:64])


def frame_ranges(frames):
    ranges = []
    for frame in sorted(set(frames)):
        if not ranges or frame > ranges[-1][1] + 1:
            ranges.append([frame, frame])
        else:
            ranges[-1][1] = frame
    return ranges


def analyze_raster(events, frame=None, radius=30):
    """Join immutable states with retired decisions, ordered by submission rather than fence completion."""
    sections, states = {}, {}
    passes = defaultdict(lambda: defaultdict(Counter))
    failures = {}
    totals, changed, build_failures = Counter(), Counter(), Counter()
    texture_frames, build_frames = defaultdict(set), defaultdict(set)
    frames, affected, native_frames = set(), set(), set()
    private_surfaces, other_surfaces = set(), Counter()
    dropped = peak_mesh = 0
    low_pose = None
    limited = False
    context = []
    context_ids = set()
    for event in events:
        kind = event["type"]
        if kind == "header":
            if event["version"] != 1:
                raise ValueError("Unsupported raster trace version")
        elif kind == "section":
            sections[event["generation"], event["source"]] = event
        elif kind == "state":
            states[event["id"]] = event
        elif kind == "gap":
            dropped += event["entries"]
        elif kind == "limit":
            limited = True
        elif kind in ("submission", "recording"):
            generation, current = event["generation"], event["frame"]
            frames.add(current)
            if kind == "submission":
                peak_mesh = max(peak_mesh, event["mesh_bytes"])
                low_pose = event["pose_available"] if low_pose is None else min(low_pose, event["pose_available"])
                for build in event.get("builds", ()):
                    if "failure" in build:
                        build_failures[build["failure"]] += 1
                        build_frames[build["failure"]].add(current)
            draws = event.get("draws", ())
            if frame is not None and abs(current - frame) <= radius:
                context.append(event)
                context_ids.update(draw["state"] for draw in draws)
            for draw in draws:
                state = states[draw["state"]]
                outcome = draw["outcome"]
                totals[outcome] += 1
                if draw.get("hidden") and outcome == "private":
                    changed["hidden"] += 1
                if draw.get("refreshed"):
                    changed["refreshed"] += 1
                if draw.get("retained_view_table"):
                    changed["retained_view_" + outcome] += 1
                for status in {t["status"] for t in state["textures"]} & {"stale_view", "unavailable"}:
                    changed["texture_" + status] += 1
                    texture_frames[status].add(current)
                if any(state[k + "_count"] > len(state[k + "s"]) for k in ("run", "material", "texture")):
                    changed["truncated_state"] += 1
                sources = (state["source"],) if state["source"] else tuple(c["source"] for c in state["candidates"])
                # Different shaders can render the same section to the same targets.
                # A recording alone is evidence of a candidate, not an executed draw.
                if len(sources) == 1 and draw["vb"] and draw["ib"] and any(state["targets"]):
                    surface = (current, generation, sources[0], draw["vb"], draw["ib"], state["start"],
                               state["count"], tuple(state["targets"]), state["depth"], tuple(state["viewport"]))
                    if outcome == "private":
                        private_surfaces.add(surface)
                    elif outcome in ("native", "not_prepared") or (
                            outcome == "unmatched_candidate" and draw.get("reason") == "vertex_views"):
                        other_surfaces[surface, outcome] += 1
                # Keep candidate sets and distinct passes separate, even for equal index counts.
                key = (generation, sources, state["vs"], state["ps"], state["start"], state["count"],
                       len(state["targets"]), bool(state["depth"]), tuple(state["viewport"]))
                if outcome in ("private", "native"):
                    passes[key][current][outcome] += 1
                if outcome == "private":
                    continue
                affected.add(current)
                if outcome == "native":
                    native_frames.add(current)
                reason = draw.get("reason", "readback_unavailable")
                issue = failures.setdefault((key, outcome, reason), dict(
                    outcome=outcome, reason=reason, draws=0, frames=set(), examples=[], generation=generation,
                    candidates=[sections.get((generation, c["source"]), c) for c in state["candidates"]
                                if c["source"] in sources]))
                issue["draws"] += 1
                issue["frames"].add(current)
                if len(issue["examples"]) < 2:
                    issue["examples"].append(dict(frame=current, order=event["order"], index=event["index"],
                                                  record=event["record"], draw=draw, state=state))
    overlap_counts, overlap_frames = Counter(), defaultdict(set)
    for (surface, outcome), count in other_surfaces.items():
        if surface in private_surfaces:
            overlap_counts[outcome] += count
            overlap_frames[outcome].add(surface[0])
    transitions = Counter()
    for by_frame in passes.values():
        last = None
        for current, results in sorted(by_frame.items()):
            if len(results) > 1:
                transitions["mixed_pass_frames"] += 1
            elif last is not None and current == last + 1 and len(by_frame[last]) == 1:
                before, after = next(iter(by_frame[last])), next(iter(results))
                if before != after:
                    transitions[f"{before}_to_{after}"] += 1
            last = current
    issues = sorted(failures.values(), key=lambda x: (x["outcome"] != "native", -x["draws"]))
    for issue in issues:
        issue["frames"] = frame_ranges(issue["frames"])
    report = dict(frames=len(frames), outcomes=totals, changes=changed, transitions=transitions,
                  affected_frames=frame_ranges(affected), native_frames=frame_ranges(native_frames),
                  private_overlap={key: dict(draws=count, frames=frame_ranges(overlap_frames[key]))
                                   for key, count in overlap_counts.items()},
                  peak_mesh_bytes=peak_mesh, minimum_pose_available=low_pose, dropped_entries=dropped,
                  limited=limited, build_failures=build_failures,
                  build_failure_frames={key: frame_ranges(value) for key, value in build_frames.items()},
                  texture_issue_frames={key: frame_ranges(value) for key, value in texture_frames.items()}, issues=issues)
    if frame is not None:
        sources = {(event["generation"], candidate["source"]) for event in context
                   for draw in event.get("draws", ()) for candidate in states[draw["state"]]["candidates"]}
        report["context"] = dict(sections=[sections[k] for k in sorted(sources) if k in sections],
                                 states=[states[i] for i in sorted(context_ids)],
                                 submissions=sorted(context, key=lambda e: (e["frame"], e["order"], e["index"])))
    return report


def read_raster(path, frame=None, radius=30):
    with path.open("rb") as stream:
        header = json.loads(stream.readline())
        if header.get("type") != "header":
            raise ValueError("Expected dx12_raster.jsonl. For dx12_rays.jsonl omit --raster.")
        def records():
            yield header
            for line in stream:
                if not line.endswith(b"\n"):
                    yield {"type": "gap", "entries": 1}
                    return
                yield json.loads(line)
        return analyze_raster(records(), frame, radius)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--raster", action="store_true", help="Summarize dx12_raster.jsonl")
    parser.add_argument("--frame", type=int, help="Include all matched submissions around this frame")
    parser.add_argument("--radius", type=int, default=30, help="Number of frames on either side")
    args = parser.parse_args()
    if args.radius < 0 or (args.frame is not None and not args.raster):
        parser.error("--frame requires --raster and --radius must be nonnegative")
    report = read_raster(args.trace, args.frame, args.radius) if args.raster else analyze(args.trace)
    print(json.dumps(report, indent=2))
