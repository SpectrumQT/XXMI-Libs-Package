param([string]$OutputFile = (Join-Path $PSScriptRoot '../DirectX11/ShaderCompatibility.generated.h'))
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

# Files shared with unrelated subsystems can opt into a delimited region.
# A missing or ambiguous boundary must fail the build, never reuse an old key.
function Get-ShaderSource([string]$Path, [string]$Region) {
    $text = [IO.File]::ReadAllText((Join-Path $root $Path)).Replace("`r`n", "`n")
    if ($Region) {
        $begin = "// ShaderCache begin $Region`n"
        $end = "// ShaderCache end $Region`n"
        $first = $text.IndexOf($begin, [StringComparison]::Ordinal)
        $last = $text.IndexOf($end, [StringComparison]::Ordinal)
        if ($first -lt 0 -or $last -le $first -or
            $first -ne $text.LastIndexOf($begin, [StringComparison]::Ordinal) -or
            $last -ne $text.LastIndexOf($end, [StringComparison]::Ordinal)) {
            throw "Invalid ShaderCache region $Region in $Path"
        }
        $text = $text.Substring($first, $last - $first)
    }
    return "$Path`0$text`0"
}

$regex = (Get-ShaderSource 'DirectX11/IniHandler.cpp' Regex) +
    (Get-ShaderSource 'DirectX11/ShaderRegex.cpp' Regex) +
    (Get-ShaderSource 'DirectX11/ShaderRegex.cpp' Inference) +
    (Get-ShaderSource 'DirectX11/ShaderRegex.h') + (Get-ShaderSource 'vcpkg.json')
$translation = (Get-ShaderSource 'DirectX11/ShaderPatch.cpp') + (Get-ShaderSource 'DirectX11/ShaderPatch.h') +
    (Get-ShaderSource 'DirectX11/DxbcAssembly.h') + (Get-ShaderSource 'DirectX11/ShaderControlFlow.h') +
    (Get-ShaderSource 'DirectX11/vk/SpirvDeclaration.h')
$dxc = (Get-ShaderSource 'DirectX11/dx12/Dxc.cpp') + (Get-ShaderSource 'DirectX11/dx12/Dxc.h')
$compile = Get-ShaderSource 'DirectX11/ShaderCompiler.cpp'

# Bump a domain's revision for changes outside its tracked inputs.
# Assembler.cpp also reassembles instructions while disassembling DXBC.
$domains = [ordered]@{
    DX11 = '1' + $regex + (Get-ShaderSource 'DirectX11/ShaderRegex.cpp' DX11) +
        (Get-ShaderSource 'util.h' DXBC) + (Get-ShaderSource 'D3D_Shaders/Assembler.cpp') +
        (Get-ShaderSource 'D3D_Shaders/stdafx.h') + (Get-ShaderSource 'shader.h')
    Assembly = '1' + (Get-ShaderSource 'D3D_Shaders/SignatureParser.cpp')
    DX12 = '1' + $regex + $translation + $dxc + (Get-ShaderSource 'DirectX11/dx12/DxilPatch.cpp') +
        (Get-ShaderSource 'DirectX11/dx12/DxilControlFlow.h') +
        (Get-ShaderSource 'DirectX11/vk/SpirvConvert.cpp' Cutout) +
        (Get-ShaderSource 'DirectX11/dx12/DxilPatch.h') + (Get-ShaderSource 'DirectX11/dx12/DxilPatchCache.cpp') +
        (Get-ShaderSource 'DirectX11/dx12/DxilAtlas.cpp') + (Get-ShaderSource 'DirectX11/dx12/DxilAtlas.h') +
        (Get-ShaderSource 'DirectX11/dx12/DxilMetadata.cpp') + (Get-ShaderSource 'DirectX11/dx12/DxilMetadata.h')
    Vulkan = '1' + $regex + $translation + (Get-ShaderSource 'DirectX11/vk/SpirvPatch.cpp') +
        (Get-ShaderSource 'DirectX11/vk/SpirvPatch.h') + (Get-ShaderSource 'DirectX11/vk/SpirvPatchCache.cpp') +
        (Get-ShaderSource 'DirectX11/vk/Spirv.cpp') + (Get-ShaderSource 'DirectX11/vk/Spirv.h') +
        (Get-ShaderSource 'DirectX11/vk/SpirvConvert.cpp') + (Get-ShaderSource 'DirectX11/vk/SpirvConvert.h') +
        (Get-ShaderSource 'DirectX11/vk/SpirvTools.cpp') + (Get-ShaderSource 'DirectX11/vk/SpirvTools.h')
    DXBC = '1' + $compile
    DXIL = '1' + $compile + $dxc
    SPIRV = '1' + $compile + $dxc + (Get-ShaderSource 'DirectX11/vk/shim/VkShimShader.cpp')
}
$sha = [Security.Cryptography.SHA256]::Create()
try {
    $lines = foreach ($name in $domains.Keys) {
        $bytes = [Text.Encoding]::UTF8.GetBytes("$name`0" + $domains[$name])
        $hash = [BitConverter]::ToUInt64($sha.ComputeHash($bytes), 0)
        "inline constexpr uint64_t $name = 0x{0:x16}ull;" -f $hash
    }
} finally {
    $sha.Dispose()
}
$header = "namespace ShaderCache::Compatibility {`n" + ($lines -join "`n") + "`n}`n"
if (!(Test-Path -LiteralPath $OutputFile) -or [IO.File]::ReadAllText($OutputFile) -cne $header) {
    [IO.File]::WriteAllText($OutputFile, $header)
}
