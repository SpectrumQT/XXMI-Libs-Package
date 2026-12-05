[CmdletBinding()]
param(
    [string]$VcpkgRoot,
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$RepositoryRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$ManifestPath = Join-Path $RepositoryRoot "vcpkg.json"
$Manifest = Get-Content -LiteralPath $ManifestPath -Raw | ConvertFrom-Json
$VcpkgRevision = $Manifest.'builtin-baseline'

if ([string]::IsNullOrWhiteSpace($VcpkgRevision)) {
    throw "vcpkg.json must define builtin-baseline."
}

# Keep the pinned tool checkout local to this repository. A machine-wide
# VCPKG_ROOT must not be modified by building this project.
if ([string]::IsNullOrWhiteSpace($VcpkgRoot)) {
    $VcpkgRoot = Join-Path $RepositoryRoot ".tools\vcpkg"
}
$VcpkgRoot = [System.IO.Path]::GetFullPath($VcpkgRoot)
$VcpkgExe = Join-Path $VcpkgRoot "vcpkg.exe"
$BootstrapScript = Join-Path $VcpkgRoot "bootstrap-vcpkg.bat"
$OverlayTriplets = Join-Path $RepositoryRoot "vcpkg-overlays\triplets"
$InstallRoot = Join-Path $RepositoryRoot "vcpkg-installed"
$RestoreStatePath = Join-Path $InstallRoot ".restore-state.json"

$RequiredLibraries = @(
    "x64-windows-static\lib\DirectXTK.lib",
    "x64-windows-static\lib\DirectXTex.lib",
    "x64-windows-static\lib\minhook.x64.lib",
    "x64-windows-static\lib\pcre2-8.lib",
    "x64-windows-static\debug\lib\DirectXTK.lib",
    "x64-windows-static\debug\lib\DirectXTex.lib",
    "x64-windows-static\debug\lib\minhook.x64d.lib",
    "x64-windows-static\debug\lib\pcre2-8d.lib"
)

function Invoke-Checked {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$ArgumentList,
        [Parameter(Mandatory = $true)][string]$FailureMessage
    )

    & $FilePath @ArgumentList
    if ($LASTEXITCODE -ne 0) {
        throw "$FailureMessage (exit code $LASTEXITCODE)"
    }
}

function Get-MissingLibraries {
    return @(
        $RequiredLibraries | Where-Object {
            !(Test-Path -LiteralPath (Join-Path $InstallRoot $_))
        }
    )
}

# Restore source submodules at the exact commits recorded by the superproject.
Push-Location $RepositoryRoot
try {
    Invoke-Checked -FilePath "git" -ArgumentList @("submodule", "sync", "--recursive") -FailureMessage "Failed to sync Git submodules"
    Invoke-Checked -FilePath "git" -ArgumentList @("submodule", "update", "--init", "--recursive") -FailureMessage "Failed to restore Git submodules"

    $SubmoduleStatus = & git submodule status --recursive
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to read Git submodule status."
    }
} finally {
    Pop-Location
}

# Hash all inputs that determine the dependency graph and build options.
# This makes ordinary subsequent IDE builds a quick no-op, while manifest,
# overlay-triplet, or submodule pin changes trigger a fresh vcpkg install.
$FingerprintFiles = @(
    $ManifestPath,
    (Join-Path $RepositoryRoot "vcpkg-configuration.json"),
    (Join-Path $RepositoryRoot ".gitmodules")
)
$OverlayRoot = Join-Path $RepositoryRoot "vcpkg-overlays"
if (Test-Path -LiteralPath $OverlayRoot) {
    $FingerprintFiles += @(
        Get-ChildItem -LiteralPath $OverlayRoot -File -Recurse |
            Sort-Object -Property FullName |
            ForEach-Object { $_.FullName }
    )
}

$FingerprintBuilder = New-Object System.Text.StringBuilder
foreach ($FilePath in $FingerprintFiles) {
    if (!(Test-Path -LiteralPath $FilePath)) {
        throw "Dependency input file not found: $FilePath"
    }

    $RelativePath = $FilePath.Substring($RepositoryRoot.Length).TrimStart('\', '/')
    [void]$FingerprintBuilder.Append($RelativePath).Append("`n")
    [void]$FingerprintBuilder.Append([System.IO.File]::ReadAllText($FilePath)).Append("`n")
}
[void]$FingerprintBuilder.Append("Submodule revisions`n")
[void]$FingerprintBuilder.Append(($SubmoduleStatus -join "`n"))

$Sha256 = [System.Security.Cryptography.SHA256]::Create()
try {
    $FingerprintBytes = [System.Text.Encoding]::UTF8.GetBytes($FingerprintBuilder.ToString())
    $Fingerprint = [System.BitConverter]::ToString($Sha256.ComputeHash($FingerprintBytes)).Replace("-", "").ToLowerInvariant()
} finally {
    $Sha256.Dispose()
}

New-Item -ItemType Directory -Force -Path $InstallRoot | Out-Null
$MissingLibraries = Get-MissingLibraries

if (!$Force -and $MissingLibraries.Count -eq 0 -and (Test-Path -LiteralPath $RestoreStatePath)) {
    try {
        $RestoreState = Get-Content -LiteralPath $RestoreStatePath -Raw | ConvertFrom-Json
        if ($RestoreState.fingerprint -eq $Fingerprint) {
            Write-Host "Pinned vcpkg dependencies are already up to date." -ForegroundColor Green
            return
        }
    } catch {
        # A missing or damaged stamp simply causes a normal dependency restore.
    }
}

# Replace a previous partial clone: vcpkg needs the registry's versioned Git
# objects locally and should not rely on lazy network fetches during install.
if (Test-Path -LiteralPath (Join-Path $VcpkgRoot ".git")) {
    $PromisorRemote = & git -C $VcpkgRoot config --get remote.origin.promisor 2>$null
    if ($LASTEXITCODE -eq 0 -and $PromisorRemote -eq "true") {
        Write-Host "Replacing partial vcpkg checkout with a complete clone."
        Remove-Item -LiteralPath $VcpkgRoot -Recurse -Force
    }
}

$NeedsBootstrap = $false
if (!(Test-Path -LiteralPath (Join-Path $VcpkgRoot ".git"))) {
    if (Test-Path -LiteralPath $VcpkgRoot) {
        throw "VcpkgRoot exists but is not a Git checkout: $VcpkgRoot"
    }

    $VcpkgParent = Split-Path -Parent $VcpkgRoot
    New-Item -ItemType Directory -Force -Path $VcpkgParent | Out-Null
    Invoke-Checked -FilePath "git" -ArgumentList @("clone", "https://github.com/microsoft/vcpkg.git", $VcpkgRoot) -FailureMessage "Failed to clone vcpkg"
    $NeedsBootstrap = $true
}

$CurrentRevision = & git -C $VcpkgRoot rev-parse HEAD
if ($LASTEXITCODE -ne 0) {
    throw "Failed to read the local vcpkg revision."
}
if ($CurrentRevision.Trim() -ne $VcpkgRevision) {
    $PinnedRevisionObject = "{0}^{{commit}}" -f $VcpkgRevision
    & git -C $VcpkgRoot cat-file -e $PinnedRevisionObject 2>$null
    if ($LASTEXITCODE -ne 0) {
        Invoke-Checked -FilePath "git" -ArgumentList @("-C", $VcpkgRoot, "fetch", "origin", "master") -FailureMessage "Failed to fetch the pinned vcpkg revision"
    }

    Invoke-Checked -FilePath "git" -ArgumentList @("-C", $VcpkgRoot, "checkout", "--detach", $VcpkgRevision) -FailureMessage "Failed to check out pinned vcpkg revision"
    $NeedsBootstrap = $true
}

if (!(Test-Path -LiteralPath $VcpkgExe)) {
    $NeedsBootstrap = $true
}

$env:VCPKG_ROOT = $VcpkgRoot
$env:VCPKG_DISABLE_METRICS = "1"

if ($NeedsBootstrap) {
    Invoke-Checked -FilePath $BootstrapScript -ArgumentList @("-disableMetrics") -FailureMessage "Failed to bootstrap vcpkg"
}

Push-Location $RepositoryRoot
try {
    Invoke-Checked -FilePath $VcpkgExe -ArgumentList @(
        "install",
        "--triplet", "x64-windows-static",
        "--overlay-triplets=$OverlayTriplets",
        "--x-install-root=$InstallRoot",
        "--disable-metrics"
    ) -FailureMessage "vcpkg dependency installation failed"
} finally {
    Pop-Location
}

$MissingLibraries = Get-MissingLibraries
if ($MissingLibraries.Count -gt 0) {
    throw ("vcpkg installation is incomplete. Missing: " + ($MissingLibraries -join ", "))
}

$RestoreState = @{
    fingerprint = $Fingerprint
    vcpkg_revision = $VcpkgRevision
}
$RestoreState | ConvertTo-Json | Set-Content -LiteralPath $RestoreStatePath -Encoding UTF8

Write-Host "Dependencies restored successfully to '$InstallRoot'." -ForegroundColor Green
