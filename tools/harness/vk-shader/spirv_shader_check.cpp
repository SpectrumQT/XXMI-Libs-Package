#include <windows.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "../../../DirectX11/vk/shim/VkShimShader.h"
#include "../../../DirectX11/dx12/HlslSignature.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

static const wchar_t *const stage_names[] = { L"vs", L"ps", L"gs", L"hs", L"ds", L"cs" };
static const wchar_t *const stage_macros[] = {
	L"VERTEX_SHADER=", L"PIXEL_SHADER=", L"GEOMETRY_SHADER=",
	L"HULL_SHADER=", L"DOMAIN_SHADER=", L"COMPUTE_SHADER=",
};

static int fail(const char *message)
{
	std::cerr << message << '\n';
	return 1;
}

static void write_json_string(std::ostream &out, const std::string &text)
{
	const char hex[] = "0123456789abcdef";
	out << '"';
	for (unsigned char c : text) {
		if (c == '"' || c == '\\')
			out << '\\' << c;
		else if (c < 0x20)
			out << "\\u00" << hex[c >> 4] << hex[c & 15];
		else
			out << c;
	}
	out << '"';
}

static void write_varyings(std::ostream &out, const std::vector<VkShimVarying> &varyings)
{
	out << '[';
	const char *separator = "";
	for (const VkShimVarying &varying : varyings) {
		out << separator << "\n    {\"location\": " << varying.location << ", \"components\": " << varying.components
			<< ", \"semantic\": ";
		write_json_string(out, varying.semantic);
		out << ", \"index\": " << varying.index << '}';
		separator = ",";
	}
	out << "\n  ]";
}

static bool write_reflection(const fs::path &path, const VkShimShaderInfo &info)
{
	std::ofstream out(path);
	out << std::boolalpha << "{\n  \"stage\": " << info.stage
		<< ",\n  \"read_without_format\": " << info.read_without_format
		<< ",\n  \"write_without_format\": " << info.write_without_format << ",\n  \"resources\": [";
	const char *separator = "";
	for (const VkShimResource &resource : info.resources) {
		out << separator << "\n    {\"binding\": " << resource.binding << ", \"cls\": " << resource.cls
			<< ", \"reg\": " << resource.reg << ", \"kind\": " << resource.kind
			<< ", \"bytes\": " << resource.bytes << ", \"stride\": " << resource.stride
			<< ", \"read_only\": " << resource.read_only << ", \"dim\": " << resource.dim
			<< ", \"arrayed\": " << resource.arrayed << ", \"name\": ";
		write_json_string(out, resource.name);
		out << '}';
		separator = ",";
	}
	out << "\n  ],\n  \"inputs\": ";
	write_varyings(out, info.inputs);
	out << ",\n  \"outputs\": ";
	write_varyings(out, info.outputs);
	out << "\n}\n";
	out.close();
	return bool(out);
}

int wmain(int argc, wchar_t **argv)
{
	if (argc != 6)
		return fail("Usage: spirv_shader_check.exe <dxcompiler.dll> <file.hlsl> <vs|ps|gs|hs|ds|cs> <out.spv> <out.json>");

	int stage = 0;
	while (stage < ARRAYSIZE(stage_names) && wcscmp(stage_names[stage], argv[3]))
		stage++;
	if (stage == ARRAYSIZE(stage_names))
		return fail("Invalid shader stage");

	fs::path dll_path = fs::absolute(argv[1]);
	HMODULE dll = LoadLibraryExW(dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!dll) {
		std::cerr << "Could not load dxcompiler.dll (Windows error " << GetLastError() << ")\n";
		return 1;
	}
	auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dll, "DxcCreateInstance"));
	ComPtr<IDxcCompiler3> compiler;
	ComPtr<IDxcUtils> utils;
	if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))
	    || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils))))
		return fail("Could not initialize DXC");

	fs::path source_path = fs::absolute(argv[2]);
	ComPtr<IDxcBlobEncoding> source;
	UINT32 encoding = DXC_CP_UTF8;
	if (FAILED(utils->LoadFile(source_path.c_str(), &encoding, &source)))
		return fail("Could not read shader source");
	ComPtr<IDxcIncludeHandler> includes;
	if (FAILED(utils->CreateDefaultIncludeHandler(&includes)))
		return fail("Could not create DXC include handler");

	std::wstring profile = std::wstring(stage_names[stage]) + L"_6_0";
	fs::path include_dir = source_path.parent_path();
	std::vector<std::wstring> spirv_args = VkShimSpirvArgs(stage);
	std::vector<const wchar_t*> args = {
		L"-E", L"main", L"-T", profile.c_str(), L"-HV", L"2016", L"-D", stage_macros[stage],
		source_path.c_str(), L"-I", include_dir.c_str(),
	};
	for (const std::wstring &arg : spirv_args)
		args.push_back(arg.c_str());

	DxcBuffer buffer = { source->GetBufferPointer(), source->GetBufferSize(), encoding };
	ComPtr<IDxcResult> result;
	if (FAILED(compiler->Compile(&buffer, args.data(), static_cast<UINT32>(args.size()), includes.Get(), IID_PPV_ARGS(&result))))
		return fail("DXC could not compile the shader");
	HRESULT status;
	if (FAILED(result->GetStatus(&status)) || FAILED(status)) {
		ComPtr<IDxcBlobUtf8> diagnostics;
		if (FAILED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&diagnostics), nullptr))
		    || !diagnostics || !diagnostics->GetStringLength())
			return fail("DXC rejected the shader");
		if (stage != 1 || !strstr(diagnostics->GetStringPointer(), "VUID-FrontFacing-FrontFacing-04231")
		    || !(result = CompileWithBooleanFrontFace(create, compiler.Get(), buffer, args, includes.Get())))
			return fail(diagnostics->GetStringPointer());
	}
	ComPtr<IDxcBlob> object;
	if (FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) || !object
	    || object->GetBufferSize() % sizeof(uint32_t))
		return fail("DXC did not return a SPIR-V word stream");

	std::vector<uint32_t> code(object->GetBufferSize() / sizeof(uint32_t));
	std::memcpy(code.data(), object->GetBufferPointer(), object->GetBufferSize());
	VkShimShaderInfo info;
	std::string error;
	if (!VkShimFinishSpirv(&code, stage, &info, &error))
		return fail(error.c_str());

	std::ofstream spv(fs::path(argv[4]), std::ios::binary);
	spv.write(reinterpret_cast<const char*>(code.data()), code.size() * sizeof(uint32_t));
	spv.close();
	if (!spv)
		return fail("Could not write SPIR-V output");
	if (!write_reflection(argv[5], info))
		return fail("Could not write reflection JSON");
	return 0;
}
