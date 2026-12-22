#pragma once

#include <d3d12shader.h>
#include <d3dcommon.h>
#include <stdint.h>

#include <string>
#include <vector>

// The DirectX Shader Compiler, for shaders of mods on a D3D12 game whose own
// shaders are DXIL (a pipeline state does not take shader model 5 and 6
// together) and for those of mods on a Vulkan game. dxcompiler.dll and
// dxil.dll, which signs the DXIL it compiles, are loaded from next to
// d3d11.dll the first time they are needed.

bool Dx12DxcAvailable();
uint64_t Dx12DxcCacheIdentity();
bool Dx12DxcValidate(const std::vector<BYTE> &bytecode);

// Disassemble and assemble a DXIL container for ShaderRegex patches, then
// validate and sign the assembled container for D3D12.
bool Dx12DxcDisassemble(const void *bytecode, size_t size, std::string *text, std::string *errors);
bool Dx12DxcAssemble(const std::string &text, std::vector<BYTE> *bytecode, std::string *errors);

enum class Dx12HlslInput { Original, Recursive, Preprocessed };

// Compiles HLSL to DXIL for the shader model 6.0 profile of the stage (the
// first letter of the target, as D3DCompile takes it) with the same macros and
// compile flags as D3DCompile would, as far as the compiler has them. What
// the compiler said goes to errors whether it succeeded or not.
bool Dx12DxcCompile(const char *source, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags, Dx12HlslInput input, ID3DBlob **bytecode, std::string *errors,
		const std::vector<std::wstring> &extra = {});
struct ShaderIncludeFile;
bool Dx12DxcPreprocess(const char *source, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags, bool recursive, std::string *text, std::string *errors,
		const std::vector<std::wstring> &extra = {}, std::vector<ShaderIncludeFile> *dependencies = nullptr);

// Whether dxcompiler.dll compiles to SPIR-V. Builds without SPIR-V code
// generation, such as DXC 1.8 as 3DMigoto shipped it, do not.
bool Dx12DxcSpirvAvailable();

// What D3DReflect gives for DXBC
bool Dx12DxcReflect(const void *bytecode, size_t size, REFIID iid, void **reflection);
inline bool Dx12DxcReflect(const void *bytecode, size_t size, ID3D12ShaderReflection **reflection)
{
	return Dx12DxcReflect(bytecode, size, IID_PPV_ARGS(reflection));
}

// Where the bytecode came from, for compiling it again another way
void Dx12DxcRemember(const void *bytecode, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags);

struct Dx12ShaderInfo;

// A pixel shader of a mod was written for the vertex shader of the D3D11 game,
// and the D3D12 game's may write fewer components of a semantic or not have it
// at all, which D3D12 refuses to link. This compiles the mod's again with its
// inputs cut down to what upstream (the stage before it) writes, the missing
// components read as 0. Returns 0 where the shader fits as it is, 1 with
// *fitted set to one that does (kept for good, with the hash, size and
// bytecode of the new one and the rest of ps), -1 if it cannot be done, with
// *why set unless why is NULL.
int Dx12DxcFitPixelShader(const Dx12ShaderInfo *ps, const Dx12ShaderInfo *upstream, const Dx12ShaderInfo **fitted, std::string *why);
