[CmdletBinding()]
param(
    [string]$VcpkgRoot = $env:VCPKG_ROOT
)

$ErrorActionPreference = "Stop"

$RepositoryRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$ManifestPath = Join-Path $RepositoryRoot "vcpkg.json"
$Manifest = Get-Content -LiteralPath $ManifestPath -Raw | ConvertFrom-Json
$VcpkgRevision = $Manifest.'builtin-baseline'

if ([string]::IsNullOrWhiteSpace($VcpkgRevision)) {
    throw "vcpkg.json must define builtin-baseline."
}

if ([string]::IsNullOrWhiteSpace($VcpkgRoot)) {
    $VcpkgRoot = Join-Path $RepositoryRoot ".tools\vcpkg"
}
$VcpkgRoot = [System.IO.Path]::GetFullPath($VcpkgRoot)
$VcpkgExe = Join-Path $VcpkgRoot "vcpkg.exe"
$BootstrapScript = Join-Path $VcpkgRoot "bootstrap-vcpkg.bat"
$OverlayTriplets = Join-Path $RepositoryRoot "vcpkg-overlays\triplets"
$InstallRoot = Join-Path $RepositoryRoot "vcpkg-installed"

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

# Restore the source submodules at the exact commits recorded by the superproject.
Push-Location $RepositoryRoot
try {
    Invoke-Checked -FilePath "git" -ArgumentList @("submodule", "sync", "--recursive") -FailureMessage "Failed to sync Git submodules"
    Invoke-Checked -FilePath "git" -ArgumentList @("submodule", "update", "--init", "--recursive") -FailureMessage "Failed to restore Git submodules"
} finally {
    Pop-Location
}

# A previous run may have left a partial clone. Re-clone it so versioned port
# tree objects are present locally and restore does not require lazy network fetches.
if (Test-Path -LiteralPath (Join-Path $VcpkgRoot ".git")) {
    $PromisorRemote = & git -C $VcpkgRoot config --get remote.origin.promisor 2>$null
    if ($LASTEXITCODE -eq 0 -and $PromisorRemote -eq "true") {
        Write-Host "Replacing partial vcpkg checkout with a complete clone."
        Remove-Item -LiteralPath $VcpkgRoot -Recurse -Force
    }
}

# Keep the vcpkg tool version aligned with the registry baseline in vcpkg.json.
if (!(Test-Path -LiteralPath (Join-Path $VcpkgRoot ".git"))) {
    if (Test-Path -LiteralPath $VcpkgRoot) {
        throw "VcpkgRoot exists but is not a Git checkout: $VcpkgRoot"
    }

    $VcpkgParent = Split-Path -Parent $VcpkgRoot
    New-Item -ItemType Directory -Force -Path $VcpkgParent | Out-Null
    Invoke-Checked -FilePath "git" -ArgumentList @("clone", "https://github.com/microsoft/vcpkg.git", $VcpkgRoot) -FailureMessage "Failed to clone vcpkg"
} else {
    Invoke-Checked -FilePath "git" -ArgumentList @("-C", $VcpkgRoot, "fetch", "origin", "master") -FailureMessage "Failed to update the vcpkg checkout"
}

Invoke-Checked -FilePath "git" -ArgumentList @("-C", $VcpkgRoot, "checkout", "--detach", $VcpkgRevision) -FailureMessage "Failed to check out pinned vcpkg revision"

$env:VCPKG_ROOT = $VcpkgRoot
$env:VCPKG_DISABLE_METRICS = "1"

Invoke-Checked -FilePath $BootstrapScript -ArgumentList @("-disableMetrics") -FailureMessage "Failed to bootstrap vcpkg"

New-Item -ItemType Directory -Force -Path $InstallRoot | Out-Null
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

# Fail early if a package or configuration needed by DirectX11.vcxproj is missing.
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

$MissingLibraries = @(
    $RequiredLibraries | Where-Object {
        !(Test-Path -LiteralPath (Join-Path $InstallRoot $_))
    }
)

if ($MissingLibraries.Count -gt 0) {
    throw ("vcpkg installation is incomplete. Missing: " + ($MissingLibraries -join ", "))
}

Write-Host "Dependencies restored successfully to '$InstallRoot'." -ForegroundColor Green
