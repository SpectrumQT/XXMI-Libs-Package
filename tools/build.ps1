[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release", "Zip Release")]
    [string]$Configuration = "Zip Release",

    [ValidateSet("x64")]
    [string]$Platform = "x64",

    [switch]$SkipDependencyRestore,

    [switch]$Rebuild
)

$ErrorActionPreference = "Stop"
$RepositoryRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))

$MsBuild = Get-Command "msbuild.exe" -ErrorAction SilentlyContinue
if (!$MsBuild) {
    throw "MSBuild was not found. Run this script from a Visual Studio Developer PowerShell or install Visual Studio 2022 Build Tools."
}

$Arguments = @(
    "StereovisionHacks.sln",
    "-property:Configuration=$Configuration",
    "-property:Platform=$Platform",
    "-verbosity:minimal"
)

if ($SkipDependencyRestore) {
    # CI or callers that have already restored dependencies can disable
    # the project-level automatic restore target explicitly.
    $Arguments += "-property:SkipVcpkgRestore=true"
}

if ($Rebuild) {
    $Arguments += "-target:Rebuild"
}

Push-Location $RepositoryRoot
try {
    & $MsBuild.Source @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "MSBuild failed with exit code $LASTEXITCODE."
    }
} finally {
    Pop-Location
}
