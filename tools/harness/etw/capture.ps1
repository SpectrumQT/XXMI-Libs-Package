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
	$shell = (Get-Process -Id $PID).Path
	Write-Host "After elevation, switch to the game within $StartDelay seconds. Recording starts at the beep."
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

Write-Host "Recording starts in $StartDelay seconds: bring the game to the front."
Start-Sleep $StartDelay

$profiles = @('-start', 'CPU')
if ($Graphics) {
	$profiles += @('-start', 'GPU', '-start', 'DesktopComposition', '-start', "$PSScriptRoot\graphics.wprp!XXMI")
}
if ($FileIO) { $profiles += @('-start', 'DiskIO', '-start', 'FileIO') }
Invoke-Wpr @profiles -filemode -recordtempto $Output
$recording = $true
try {
	for ($i = 0; $i -lt $Phases.Count; $i++) {
		$phase = $Phases[$i]
		[Console]::Beep(880, 300)
		Invoke-Wpr -marker "xxmi-phase-start $phase"
		Write-Host "Phase $phase, $Seconds seconds"
		Start-Sleep $Seconds
		Invoke-Wpr -marker "xxmi-phase-end $phase"
		1..3 | ForEach-Object { [Console]::Beep(440, 150) }
		if ($i + 1 -lt $Phases.Count) { Start-Sleep $Settle }
	}
	Write-Host 'Merging the trace'
	Invoke-Wpr -stop $trace
	$recording = $false
} finally {
	if ($recording) { Invoke-Wpr -cancel }
}
[Console]::Beep(1320, 500)
Write-Host "Trace: $trace"
if ($Game) { Write-FrameReport }
