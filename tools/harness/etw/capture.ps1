# Use -Game game.exe for a graphics trace and an offline frame report.
# Without -Game or -Graphics, only CPU activity is recorded.
#
#   capture.ps1 [-Output <folder>] [-Phases on,off] [-Seconds 20] [-Settle 5]
#
# Beeps once when a phase starts and three times when it ends. After a phase
# there are Settle seconds to change the state of the game for the next one.
# Needs an elevated prompt for the kernel provider, and asks for one itself.
# Uses wpr and not xperf -on: Windows may hold the session xperf would need.
param(
	[string]$Output = (Join-Path $env:USERPROFILE 'xxmi-etw'),
	[string[]]$Phases,
	[ValidateRange(1, 3600)][int]$Seconds = 20,
	[ValidateRange(0, 3600)][int]$Settle = 5,
	[ValidateRange(0, 3600)][int]$StartDelay = 10,
	[string]$Game,
	[string]$PresentMon = (Join-Path $PSScriptRoot 'bin\PresentMon.exe'),
	[string]$Pdb,
	[switch]$Graphics,
	[switch]$FileIO,
	[switch]$Hotkey,
	[ValidatePattern('^[a-zA-Z0-9_-]+$')][string]$Name = (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
)
$ErrorActionPreference = 'Stop'

$Output = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
$trace = Join-Path $Output "$Name.etl"
if (Test-Path -LiteralPath $trace) { throw "Trace already exists: $trace" }
if ($Game) {
	$Graphics = $true
	if ($Pdb -and !(Test-Path -LiteralPath (Join-Path $Pdb 'd3d11.pdb') -PathType Leaf)) {
		throw "No d3d11.pdb in $Pdb"
	}
	if (!(Test-Path -LiteralPath "${env:ProgramFiles(x86)}\Windows Kits\10\Windows Performance Toolkit\xperf.exe")) {
		throw 'Install Windows Performance Toolkit before analyzing a graphics trace.'
	}
	$PresentMon = (Get-Command $PresentMon -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
	$python = (Get-Command python.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
	& $python -B -c 'import sys; sys.exit(sys.version_info < (3, 10))'
	if ($LASTEXITCODE) { throw 'The frame analyzer requires Python 3.10 or later.' }
}
if (!$Phases) {
	$Phases = if ($Graphics) { 'play' } else { 'on', 'off' }
}
$Phases = @($Phases -split ',')
foreach ($phase in $Phases) {
	if ($phase -notmatch '^[\w.-]+$') { throw "Invalid phase: $phase" }
}

function Write-FrameReport {
	$options = @()
	if ($Pdb) { $options += @('--pdb', $Pdb) }
	& $python -B (Join-Path $PSScriptRoot 'frames.py') $trace $Game --presentmon $PresentMon @options
	if ($LASTEXITCODE) { throw "Analysis failed. Trace saved at $trace" }
}

$log = Join-Path $Output "$Name-capture.txt"
$principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
	$arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"",
		'-Output', "`"$Output`"", '-Phases', ($Phases -join ','),
		'-Seconds', $Seconds, '-Settle', $Settle, '-StartDelay', $StartDelay, '-Name', $Name)
	if ($Graphics) { $arguments += '-Graphics' }
	if ($FileIO) { $arguments += '-FileIO' }
	if ($Hotkey) { $arguments += '-Hotkey' }
	$shell = (Get-Process -Id $PID).Path
	if ($Hotkey) {
		Write-Host "After elevation, switch to the game. Press Ctrl+Alt+F9 to start and again to finish each phase."
	} else {
		Write-Host "After elevation, switch to the game within $StartDelay seconds. Recording starts at the beep."
	}
	$process = Start-Process $shell -ArgumentList $arguments -Verb RunAs -WindowStyle Hidden -PassThru -Wait
	if ($process.ExitCode) {
		if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log -Tail 20 | Write-Host }
		throw "Recorder exited with code $($process.ExitCode)"
	}
	Write-Host "Trace: $trace"
	if ($Game) { Write-FrameReport }
	return
}

New-Item -ItemType Directory -Force $Output | Out-Null
$session = "XXMI-$Name"

function Invoke-Wpr {
	$result = & "$env:SystemRoot\System32\wpr.exe" @args -instancename $session 2>&1
	if ($LASTEXITCODE) {
		$result | Out-File -LiteralPath $log -Append
		throw "wpr $args failed with $LASTEXITCODE. See $log"
	}
}

if ($Hotkey -and !('CaptureHotkey' -as [type])) {
	Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;

public static class CaptureHotkey {
    [StructLayout(LayoutKind.Sequential)]
    private struct Message {
        public IntPtr window;
        public uint id;
        public UIntPtr wParam;
        public IntPtr lParam;
        public uint time;
        public int x, y;
        public uint extra;
    }

    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool RegisterHotKey(IntPtr window, int id, uint modifiers, uint key);
    [DllImport("user32.dll")]
    private static extern bool UnregisterHotKey(IntPtr window, int id);
    [DllImport("user32.dll")]
    private static extern bool PeekMessageW(out Message message, IntPtr window, uint min, uint max, uint remove);

    public static void Register() {
        const uint controlAltNoRepeat = 0x4003, f9 = 0x78;
        if (!RegisterHotKey(IntPtr.Zero, 1, controlAltNoRepeat, f9))
            throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
    }

    public static void Release() { UnregisterHotKey(IntPtr.Zero, 1); }

    private static bool TryRead(out Message message) {
        const uint hotkey = 0x0312, remove = 1;
        return PeekMessageW(out message, new IntPtr(-1), hotkey, hotkey, remove);
    }

    public static void DiscardPending() {
        Message message;
        while (TryRead(out message)) {}
    }

    public static bool Wait(int seconds) {
        var timer = Stopwatch.StartNew();
        while (timer.Elapsed.TotalSeconds < seconds) {
            Message message;
            if (TryRead(out message) && message.wParam.ToUInt64() == 1)
                return true;
            Thread.Sleep(10);
        }
        return false;
    }
}
'@
}

Write-Host "Tracing starts in $StartDelay seconds: bring the game to the front."
Start-Sleep $StartDelay

$profiles = @('-start', 'CPU')
if ($Graphics) {
	$profiles += @('-start', 'GPU', '-start', 'DesktopComposition', '-start', "$PSScriptRoot\graphics.wprp!XXMI")
}
if ($FileIO) { $profiles += @('-start', 'DiskIO', '-start', 'FileIO') }
if ($Hotkey) { [CaptureHotkey]::Register() }
$recording = $false
try {
	Invoke-Wpr @profiles -filemode -recordtempto $Output
	$recording = $true
	for ($i = 0; $i -lt $Phases.Count; $i++) {
		$phase = $Phases[$i]
		if ($Hotkey) {
			[CaptureHotkey]::DiscardPending()
			"Waiting for Ctrl+Alt+F9 ($phase)" | Out-File -LiteralPath $log -Append
			if (![CaptureHotkey]::Wait(60)) {
				"Timed out waiting for Ctrl+Alt+F9" | Out-File -LiteralPath $log -Append
				throw 'No start hotkey within 60 seconds.'
			}
		} else { [Console]::Beep(880, 300) }
		Invoke-Wpr -marker "xxmi-phase-start $phase"
		Write-Host "Phase $phase, $Seconds seconds"
		if ($Hotkey) {
			"Started $phase" | Out-File -LiteralPath $log -Append
			$finished = [CaptureHotkey]::Wait($Seconds)
		} else { Start-Sleep $Seconds }
		Invoke-Wpr -marker "xxmi-phase-end $phase"
		if ($Hotkey) {
			"Ended $phase (hotkey: $finished)" | Out-File -LiteralPath $log -Append
		} else { 1..3 | ForEach-Object { [Console]::Beep(440, 150) } }
		if ($i + 1 -lt $Phases.Count) { Start-Sleep $Settle }
	}
	Write-Host 'Merging the trace'
	Invoke-Wpr -stop $trace
	$recording = $false
} finally {
	if ($Hotkey) { [CaptureHotkey]::Release() }
	if ($recording) { Invoke-Wpr -cancel }
}
if (!$Hotkey) { [Console]::Beep(1320, 500) }
Write-Host "Trace: $trace"
if ($Game) { Write-FrameReport }
