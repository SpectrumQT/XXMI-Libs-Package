import unittest

from analyze import Timeline, read_events
from frames import Frame, report


class FrameCorrelation(unittest.TestCase):
    def test_end_without_start_invalidates_the_capture(self):
        complete = [b'Mark, 1000, xxmi-phase-start on', b'Mark, 2000, xxmi-phase-end on']
        for previous in ([], complete):
            with self.subTest(previous=previous), self.assertRaises(ValueError):
                read_events(previous + [b'Mark, 4000, xxmi-phase-end off'], 'game.exe', Timeline(42))

    def test_joins_on_pid_chain_and_variant_and_clips_at_phase(self):
        events = b"""
Mark, 1000, xxmi-phase-start trace
CSwitch, 5000, other.exe (20), 5, 0, 0, 0, 0, game.exe (42), 7
Stack, 5000, game.exe (42), 7, 0, d3d11.dll!Dx12PipelineVariant
SampledProfile, 5500, game.exe (42), 8, 0, 1, 0
Stack, 5500, game.exe (42), 8, 0, driver.dll!Compile
XXMI.Render/RenderSpan/, 8000, game.exe (142), 6, 0, , , , , "DX12.DrawPSO", 11, 3, 6000, "created"
XXMI.Render/RenderSpan/, 8000, game.exe (42), 8, 0, , , , , "DX12.PreparePSO", 11, 3, 6000, "created"
XXMI.Render/RenderSpan/, 8100, game.exe (42), 9, 0, , , , , "DX12.DrawPSO", 11, 4, 6000, "created"
CSwitch, 8200, game.exe (42), 7, 0, 0, 0, 0, other.exe (20), 5
XXMI.Render/RenderSpan/, 8300, game.exe (42), 7, 0, , , , , "DX12.PipelineWait", 11, 3, 3400, ""
Microsoft-Windows-DXGI/Present/win:Start, 9000, game.exe (42), 7, 0, , , , , 0xAA, 0, 1
Microsoft-Windows-DXGI/Present/win:Start, 9000, game.exe (42), 6, 0, , , , , 0xBB, 0, 1
Mark, 10000, xxmi-phase-end trace
"""
        timeline = Timeline(42)
        phases, _, _ = read_events(events.splitlines(), 'game.exe', timeline)
        frames = [Frame(3000, 2200, None, None, 100, 30, 10, 50, 1400, 800, 400, 'Flip'),
                  Frame(9000, 6000, 5000, 2000, 100, 30, 10, 50, 5000, 1000, 400, 'Flip')]
        phase, = report(frames, 0xaa, phases, timeline, 20)
        self.assertEqual(phase['worst'], [9000])
        detail = phase['details'][9000]
        self.assertEqual(detail['matches'], [(7, 8, '0x3', 'created')])
        self.assertEqual(detail['samples'], [[8, 'driver.dll!Compile', 1]])
        self.assertEqual(detail['off'][0]['name'], 'd3d11.dll!Dx12PipelineVariant')
        self.assertEqual(phase['slowDisplay'], [])

    def test_wait_preserves_unsuccessful_pso_outcome_without_phase_markers(self):
        frame = Frame(9000, 6000, None, None, 100, 30, 10, 50, 5000, 1000, 400, 'Flip')
        for result in ('failed', 'retry'):
            with self.subTest(result=result):
                events = f"""
XXMI.Render/RenderSpan/, 8000, game.exe (42), 8, 0, , , , , "DX12.DrawPSO", 11, 3, 6000, "{result}"
XXMI.Render/RenderSpan/, 8300, game.exe (42), 7, 0, , , , , "DX12.PipelineWait", 11, 3, 3400, ""
"""
                timeline = Timeline(42)
                phases, _, _ = read_events(events.encode().splitlines(), 'game.exe', timeline)
                phase, = report([frame], 0xaa, phases, timeline, 20)
                self.assertEqual(phase['details'][9000]['matches'], [(7, 8, '0x3', result)])
