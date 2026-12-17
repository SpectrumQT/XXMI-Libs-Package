"""Build a self-contained HTML report from a WPR graphics trace."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import csv
from dataclasses import asdict, dataclass
import json
import math
from pathlib import Path
import subprocess
import tempfile

from analyze import Phase, Timeline, XPERF, parse

HERE = Path(__file__).resolve().parent


@dataclass(slots=True)
class Frame:
    at: int
    interval: int
    display: int | None
    until_display: int | None
    present: int | None
    busy: int | None
    gpu_wait: int | None
    latency: int | None
    cpu_busy: int | None
    cpu_wait: int | None
    gpu_latency: int | None
    mode: str

    @property
    def start(self):
        return self.at - self.interval


def read_frames(rows, pid, chain):
    streams = defaultdict(list)
    for row in rows:
        if 'TimeInMs' not in row or 'MsBetweenPresents' not in row:
            raise ValueError('Expected PresentMon 2.6.1 columns TimeInMs and MsBetweenPresents.')
        key = int(row['ProcessID']), int(row['SwapChainAddress'], 0)
        if (pid is not None and pid != key[0]) or (chain is not None and chain != key[1]):
            continue
        values = [None if row.get(field) in (None, '', 'NA') else round(float(row[field]) * 1000) for field in (
            'TimeInMs', 'MsBetweenPresents', 'MsBetweenDisplayChange', 'MsUntilDisplayed',
            'MsInPresentAPI', 'MsGPUBusy', 'MsGPUWait', 'MsRenderPresentLatency',
            'MsCPUBusy', 'MsCPUWait', 'MsGPULatency')]
        if values[0] is not None and values[1] and values[1] > 0:
            streams[key].append(Frame(*values, row.get('PresentMode', 'Unavailable')))
    if not streams:
        raise ValueError('No matching presents. Check the process name, PID and graphics profiles. '
                         'For DXGI-only traces, retry with --present-only and --pid.')
    selected = max(streams, key=lambda k: len(streams[k]))
    alternatives = [f'PID {p} / {s:#x} ({len(frames)} frames)' for (p, s), frames in streams.items()
                    if (p, s) != selected]
    return selected, sorted(streams[selected], key=lambda f: f.at), alternatives


def summary(values):
    if not values:
        return None
    values = sorted(values)
    return dict(count=len(values), percentiles=[values[math.ceil(len(values) * p) - 1]
                                               for p in (.5, .95, .99, .999, 1)],
                over=[sum(v > threshold for v in values) for threshold in (25000, 33333, 50000)])


def evidence(frame, timeline, chain, spans, switches):
    start, end = frame.start, frame.at
    tid = next((timeline.presents[t, chain] for t in (end, end - 1, end + 1)
                if (t, chain) in timeline.presents), None)
    samples = Counter()
    i = bisect_left(timeline.samples, (start,))
    while i < len(timeline.samples) and timeline.samples[i][0] < end:
        _, thread, label, count = timeline.samples[i]
        samples[thread, label] += count
        i += 1
    off = [s for s in switches if s.tid == tid]
    # Match the same parent pipeline and variant across the waiting and creating threads.
    creations = defaultdict(list)
    for span in spans:
        if span.name in ('DX12.PreparePSO', 'DX12.DrawPSO'):
            creations[span.object_id, span.value].append(span)
    matches = [(wait.tid, creation.tid, f'{wait.value:#x}', creation.result) for wait in spans
               if wait.name == 'DX12.PipelineWait' for creation in creations[wait.object_id, wait.value]
               if creation.tid != wait.tid
               and wait.start < creation.end and creation.start < wait.end]
    spans.sort(key=lambda s: min(s.end, end) - max(start, s.start), reverse=True)
    return dict(tid=tid, samples=[[thread, label, count] for (thread, label), count in samples.most_common(12)],
                matches=matches, off=[asdict(s) for s in off],
                spans=[dict(start=s.start, end=s.end, tid=s.tid, name=s.name,
                            key=f'{s.object_id:#x}', value=f'{s.value:#x}' if s.name.endswith(
                                ('PSO', 'PipelineWait', 'Reload')) else str(s.value),
                            result=s.result) for s in spans[:80]], total=len(spans))


def index_spans(windows, spans):
    ends = [f.at for f in windows]
    by_frame = defaultdict(list)
    for span in spans:
        i = bisect_right(ends, span.start)
        while i < len(windows) and windows[i].start <= span.end:
            if windows[i].start < span.end or span.start == span.end:
                by_frame[ends[i]].append(span)
            i += 1
    return by_frame


def report(frames, chain, phases, timeline, limit):
    marked = bool(phases)
    if not phases:
        phase = Phase('trace')
        phase.start, phase.end = frames[0].start, frames[-1].at + 1
        phases = [phase]
    if any(p.end is None or p.end <= p.start for p in phases):
        raise ValueError('Incomplete phase markers. Check for dropped ETW events.')
    timeline.samples.sort()
    result = []
    for phase in phases:
        selected = [f for f in frames if phase.start <= f.start and f.at < phase.end]
        displayed = [f for f in selected if f.display and f.display > 0 and f.until_display is not None
                     and (not marked or phase.start <= f.at + f.until_display - f.display
                          and f.at + f.until_display < phase.end)]
        worst = sorted(selected, key=lambda f: -f.interval)[:limit]
        slow_display = sorted(displayed, key=lambda f: -f.display)[:limit]
        chosen = sorted({f.at: f for f in worst + slow_display}.values(), key=lambda f: f.at)
        spans = index_spans(selected, timeline.spans)
        associated = Counter()
        for frame in selected:
            if frame.interval > 25000:
                names = {s.name for s in spans.get(frame.at, ()) if s.name != 'Shader.MemoryHits'
                         and min(frame.at, s.end) - max(frame.start, s.start) >= 1000}
                associated.update(names or {'No XXMI span ≥1 ms'})
        switches = index_spans(chosen, timeline.off_cpu)
        details = {f.at: dict(**asdict(f), **evidence(f, timeline, chain, spans[f.at], switches[f.at]))
                   for f in chosen}
        displayed_at = {f.at for f in displayed}
        result.append(dict(name=phase.name, start=phase.start, end=phase.end,
                           present=summary([f.interval for f in selected]), associated=associated.most_common(),
                           display=summary([f.display for f in displayed]),
                           series=[[f.at, f.interval, f.display if f.at in displayed_at else None, f.busy]
                                   for f in selected],
                           worst=[f.at for f in worst], slowDisplay=[f.at for f in slow_display], details=details))
    if not any(p['present'] for p in result):
        raise ValueError('No full present intervals inside the marked phases.')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    parser.add_argument('process')
    parser.add_argument('--pid', type=int)
    parser.add_argument('--present-only', action='store_true', help='use DXGI events in traces without GPU data')
    parser.add_argument('--chain', type=lambda s: int(s, 0))
    parser.add_argument('--presentmon', type=Path, default=HERE / 'bin/PresentMon.exe')
    parser.add_argument('--pdb', type=Path, help='directory containing the matching d3d11.pdb')
    parser.add_argument('--limit', type=int, default=20)
    args = parser.parse_args()
    if args.limit < 1:
        parser.error('Use a positive number of frames.')
    if not Path(XPERF).is_file():
        parser.error('Install Windows Performance Toolkit to use xperf.')
    trace = args.trace.resolve(strict=True)
    if trace.suffix.lower() != '.etl':
        parser.error('Expected an ETL trace.')
    pdb = args.pdb or next((path for path in [trace.parent, HERE.parents[2] / 'x64/Release']
                            if (path / 'd3d11.pdb').is_file()), None)
    if args.pdb and not (args.pdb / 'd3d11.pdb').is_file():
        parser.error('--pdb should point to a directory containing d3d11.pdb.')
    warnings = []
    with tempfile.TemporaryDirectory(prefix='xxmi-frames-') as directory:
        output = Path(directory) / 'frames.csv'
        target = ['--process_id', str(args.pid)] if args.pid else ['--process_name', args.process]
        flags = ['--no_track_display', '--no_track_gpu'] if args.present_only else []
        subprocess.run([args.presentmon, '--etl_file', trace, *target, *flags,
                        '--output_file', output, '--no_console_stats', '--no_track_input'], check=True)
        if not output.exists():
            parser.error('PresentMon produced no frames. Check the target name or specify --pid.')
        try:
            with output.open(encoding='utf-8-sig', errors='replace', newline='') as data:
                (pid, chain), frames, others = read_frames(csv.DictReader(data), args.pid, args.chain)
            if args.present_only:
                for frame in frames:
                    frame.latency = None
                warnings.append('Present-only mode. GPU and display tracking are disabled.')
            timeline = Timeline(pid)
            phases, lost, sample_ms = parse(trace, args.process, pdb, directory, timeline)
            results = report(frames, chain, phases, timeline, args.limit)
        except ValueError as error:
            parser.error(str(error))

    if lost:
        warnings.append(f'Lost events or buffers (largest count {lost}). Timing and matches may be incomplete.')
    if not phases:
        warnings.append('No phase markers. Showing the entire trace.')
    if others:
        warnings.append('Other streams excluded. Use --pid and --chain to select one. ' + ', '.join(others))
    if not timeline.spans:
        warnings.append('No XXMI spans for this PID. Check the DLL build and graphics profile.')
    if not timeline.samples:
        warnings.append('No CPU samples for this PID.')
    if not any((frame.at + delta, chain) in timeline.presents for frame in frames for delta in (0, -1, 1)):
        warnings.append('No matching DXGI or D3D9 calls. Present thread scheduling is unavailable.')
    if not args.present_only and not any(f.busy for f in frames):
        warnings.append('No positive GPU busy times. Check the GPU profile and driver support.')
    if not args.present_only and not any(f.display for f in frames):
        warnings.append('No display intervals available.')
    data = dict(trace=trace.name, process=args.process, pid=pid, chain=f'{chain:#x}',
                sampleMs=sample_ms if timeline.samples else None,
                warnings=warnings, phases=results)
    target = trace.with_suffix('.html')
    template = (HERE / 'report.html').read_text(encoding='utf-8')
    target.write_text(template.replace('/*DATA*/', json.dumps(data, allow_nan=False).replace('<', '\\u003c')),
                      encoding='utf-8')
    for warning in warnings:
        print(warning)
    for phase in data['phases']:
        if phase['present']:
            stats = phase['present']
            print(f"{phase['name']} | {stats['count']} Present intervals | "
                  f"P99 {stats['percentiles'][2] / 1000:.2f} ms | "
                  f"worst {stats['percentiles'][-1] / 1000:.2f} ms | {stats['over'][0]} over 25 ms")
    print(target)


if __name__ == '__main__':
    main()
