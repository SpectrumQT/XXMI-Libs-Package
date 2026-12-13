#include "Dxc.h"
#include "../ShaderStats.h"

#include <d3dcompiler.h>
#include <dxcapi.h>
#include "HlslSignature.h"

#include <algorithm>
#include <fstream>
#include <mutex>
#include <wrl/client.h>

#include <map>
#include <unordered_map>

#include "Dx12Common.h"
#include "HashDump.h"
#include "PipelineRegistry.h"
#include "util.h"
#include "../globals.h"
#include "../Hunting.h"
#include "../vk/shim/VkShimShader.h"

using Microsoft::WRL::ComPtr;

static SRWLOCK compiler_lock = SRWLOCK_INIT;
static bool tried;
static IDxcCompiler3 *compiler;
static IDxcUtils *utils;
static IDxcAssembler *dxc_assembler;
static IDxcValidator *dxc_validator;
static DxcCreateInstanceProc create_instance;
static uint64_t cache_identity;

static void acquire_compiler()
{
	if (ShaderStats::enabled.load(std::memory_order_relaxed)) {
		if (TryAcquireSRWLockExclusive(&compiler_lock))
			return;
		ShaderStats::Timer timer(ShaderStats::compiler_wait);
		AcquireSRWLockExclusive(&compiler_lock);
	} else {
		AcquireSRWLockExclusive(&compiler_lock);
	}
}

static bool load()
{
	wchar_t path[MAX_PATH];
	size_t dir;
	HMODULE dll;
	DxcCreateInstanceProc create;

	if (tried)
		return compiler != NULL;
	tried = true;

	if (!GetModuleFileName(migoto_handle, path, MAX_PATH))
		return false;
	dir = wcsrchr(path, L'\\') - path + 1;

	// The validator is looked for by name when a shader is compiled, which
	// finds it once it is loaded. Without it the DXIL is not signed and
	// D3D12 does not take it.
	wcscpy_s(path + dir, MAX_PATH - dir, L"dxil.dll");
	HMODULE validator = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!validator)
		Dx12DumpNote("*** %S is not there: the shaders of mods cannot be compiled to DXIL\n", path);
	wcscpy_s(path + dir, MAX_PATH - dir, L"dxcompiler.dll");
	dll = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!dll) {
		Dx12DumpNote("*** %S is not there: the shaders of mods cannot be compiled to DXIL or SPIR-V\n", path);
		return false;
	}
	create = (DxcCreateInstanceProc)GetProcAddress(dll, "DxcCreateInstance");
	if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) || FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))) {
		Dx12DumpNote("*** %S could not be set up: the shaders of mods cannot be compiled to DXIL or SPIR-V\n", path);
		if (compiler)
			compiler->Release();
		if (utils)
			utils->Release();
		compiler = NULL;
		utils = NULL;
		return false;
	}
	create_instance = create;
	if (validator) {
		UINT32 identity[3][2];
		unsigned i = 0;
		for (HMODULE module : { migoto_handle, dll, validator }) {
			auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
			auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>((const BYTE*)module + dos->e_lfanew);
			identity[i][0] = nt->FileHeader.TimeDateStamp;
			identity[i][1] = nt->OptionalHeader.SizeOfImage;
			++i;
		}
		cache_identity = fnv_64_buf(identity, sizeof(identity));
	}
	Dx12DumpNote("Loaded %S\n", path);
	return true;
}

bool Dx12DxcAvailable()
{
	static const bool available = [] {
		acquire_compiler();
		bool loaded = load();
		ReleaseSRWLockExclusive(&compiler_lock);
		return loaded;
	}();
	return available;
}

uint64_t Dx12DxcCacheIdentity()
{
	static const uint64_t identity = Dx12DxcAvailable() ? cache_identity : 0;
	return identity;
}

bool Dx12DxcValidate(const std::vector<BYTE> &bytecode)
{
	ShaderStats::Timer timer(ShaderStats::validate);
	ComPtr<IDxcBlobEncoding> source;
	ComPtr<IDxcOperationResult> result;
	HRESULT status = E_FAIL;
	acquire_compiler();
	if (load() && (dxc_validator || SUCCEEDED(create_instance(CLSID_DxcValidator, IID_PPV_ARGS(&dxc_validator))))
	    && SUCCEEDED(utils->CreateBlob(bytecode.data(), (UINT32)bytecode.size(), DXC_CP_ACP, &source))
	    && SUCCEEDED(dxc_validator->Validate(source.Get(), DxcValidatorFlags_Default, &result)) && result)
		result->GetStatus(&status);
	ReleaseSRWLockExclusive(&compiler_lock);
	return SUCCEEDED(status);
}

bool Dx12DxcDisassemble(const void *bytecode, size_t size, std::string *text, std::string *errors)
{
	ShaderStats::Timer timer(ShaderStats::disassemble);
	DxcBuffer buffer = { bytecode, size, DXC_CP_ACP };
	IDxcResult *result = NULL;
	IDxcBlobUtf8 *disassembly = NULL, *diagnostics = NULL;
	HRESULT hr, status = E_FAIL;
	bool success = false;

	text->clear();
	errors->clear();
	acquire_compiler();
	if (!load()) {
		errors->assign("the DXC compiler is not available");
		goto out;
	}
	hr = compiler->Disassemble(&buffer, IID_PPV_ARGS(&result));
	if (FAILED(hr) || !result) {
		errors->assign("DXC could not disassemble the shader");
		goto out;
	}
	result->GetStatus(&status);
	if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&diagnostics), NULL)) && diagnostics && diagnostics->GetStringLength())
		errors->assign(diagnostics->GetStringPointer(), diagnostics->GetStringLength());
	if (FAILED(status) || FAILED(result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&disassembly), NULL)) || !disassembly) {
		if (errors->empty())
			errors->assign("DXC did not return a disassembly");
		goto out;
	}
	text->assign(disassembly->GetStringPointer(), disassembly->GetStringLength());
	success = true;

out:
	if (diagnostics)
		diagnostics->Release();
	if (disassembly)
		disassembly->Release();
	if (result)
		result->Release();
	ReleaseSRWLockExclusive(&compiler_lock);
	return success;
}

bool Dx12DxcAssemble(const std::string &text, std::vector<BYTE> *bytecode, std::string *errors)
{
	ShaderStats::Timer timer(ShaderStats::assembly);
	IDxcBlobEncoding *source = NULL, *diagnostics = NULL;
	IDxcBlob *object = NULL, *validated = NULL;
	IDxcBlobEncoding *validation_diagnostics = NULL;
	IDxcOperationResult *result = NULL, *validation = NULL;
	HRESULT hr, status = E_FAIL;
	bool success = false;

	bytecode->clear();
	errors->clear();
	acquire_compiler();
	if (!load()) {
		errors->assign("the DXC compiler is not available");
		goto out;
	}
	if (!dxc_assembler && (!create_instance || FAILED(create_instance(CLSID_DxcAssembler, IID_PPV_ARGS(&dxc_assembler))))) {
		errors->assign("the DXC assembler is not available");
		goto out;
	}
	if (!dxc_validator && (!create_instance || FAILED(create_instance(CLSID_DxcValidator, IID_PPV_ARGS(&dxc_validator))))) {
		errors->assign("the DXIL validator is not available");
		goto out;
	}
	hr = utils->CreateBlob(text.data(), (UINT32)text.size(), DXC_CP_UTF8, &source);
	if (FAILED(hr) || !source) {
		errors->assign("DXC could not read the disassembled text");
		goto out;
	}
	hr = dxc_assembler->AssembleToContainer(source, &result);
	if (FAILED(hr) || !result) {
		errors->assign("DXC could not assemble the patched shader");
		goto out;
	}
	result->GetStatus(&status);
	if (FAILED(result->GetErrorBuffer(&diagnostics)) && FAILED(status))
		diagnostics = NULL;
	if (diagnostics && diagnostics->GetBufferSize())
		errors->assign((const char*)diagnostics->GetBufferPointer(), diagnostics->GetBufferSize());
	if (FAILED(status) || FAILED(result->GetResult(&object)) || !object) {
		if (errors->empty())
			errors->assign("DXC rejected the patched shader");
		goto out;
	}
	hr = dxc_validator->Validate(object, DxcValidatorFlags_Default, &validation);
	if (FAILED(hr) || !validation) {
		errors->append("\nthe DXIL validator could not run");
		goto out;
	}
	validation->GetStatus(&status);
	if (SUCCEEDED(validation->GetErrorBuffer(&validation_diagnostics)) && validation_diagnostics
	    && validation_diagnostics->GetBufferSize()) {
		if (!errors->empty())
			errors->push_back('\n');
		errors->append((const char*)validation_diagnostics->GetBufferPointer(), validation_diagnostics->GetBufferSize());
	}
	if (FAILED(status) || FAILED(validation->GetResult(&validated)) || !validated) {
		if (errors->empty())
			errors->assign("the DXIL validator rejected the patched shader");
		goto out;
	}
	bytecode->assign((const BYTE*)validated->GetBufferPointer(), (const BYTE*)validated->GetBufferPointer() + validated->GetBufferSize());
	success = true;

out:
	if (validation_diagnostics)
		validation_diagnostics->Release();
	if (validated)
		validated->Release();
	if (validation)
		validation->Release();
	if (object)
		object->Release();
	if (diagnostics)
		diagnostics->Release();
	if (result)
		result->Release();
	if (source)
		source->Release();
	ReleaseSRWLockExclusive(&compiler_lock);
	return success;
}

static std::wstring widen(const std::string &text)
{
	std::wstring wide(MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), NULL, 0), 0);

	MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), &wide[0], (int)wide.size());
	return wide;
}

static std::string narrow(const std::wstring &text)
{
	std::string utf8(WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), NULL, 0, NULL, NULL), 0);

	WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), &utf8[0], (int)utf8.size(), NULL, NULL);
	return utf8;
}

// What the preprocessor takes for space within a directive
static size_t skip_blank(const char *text, size_t pos, size_t size)
{
	for (;;) {
		if (pos < size && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\v' || text[pos] == '\f')) {
			pos++;
		} else if (pos + 1 < size && text[pos] == '\\' && text[pos + 1] == '\n') {
			pos += 2;
		} else if (pos + 2 < size && text[pos] == '\\' && text[pos + 1] == '\r' && text[pos + 2] == '\n') {
			pos += 3;
		} else if (pos + 1 < size && text[pos] == '/' && text[pos + 1] == '*') {
			for (pos += 2; pos + 1 < size && (text[pos] != '*' || text[pos + 1] != '/'); pos++);
			pos = pos + 1 < size ? pos + 2 : size;
		} else {
			return pos;
		}
	}
}

// The compiler looks for an #include "" next to the file that has it and for
// an #include <> not even there, and does not tell its include handler which
// file that was. 3DMigoto takes both forms alike and looks next to the file
// with recursive_include, and without it where D3DCompile's standard include
// handler does: next to the shader itself, then in the working directory.
// Neither can be decided in the handler, so the name in each #include of a
// file is replaced by the path of the file that gives before the compiler
// reads it. The lines stay where they were.
static std::string resolve_includes(const char *text, size_t size, const std::wstring &dir, bool working_dir)
{
	std::string resolved;
	size_t line, pos, name, end, copied = 0;

	for (line = 0; line < size; line = pos + 1) {
		const char *newline;
		size_t line_end;
		std::wstring file, found;
		bool include;

		name = skip_blank(text, line, size);
		include = name < size && text[name] == '#';
		if (include) {
			name = skip_blank(text, name + 1, size);
			include = size - name >= 7 && !memcmp(text + name, "include", 7);
		}
		if (include)
			name = skip_blank(text, name + 7, size);
		// A comment or line continuation may have crossed a physical line.
		newline = (const char*)memchr(text + name, '\n', size - name);
		pos = line_end = newline ? newline - text : size;
		if (!include || name == line_end || (text[name] != '"' && text[name] != '<'))
			continue;
		for (end = name + 1; end < line_end && text[end] != (text[name] == '"' ? '"' : '>'); end++);
		if (end == line_end || end == ++name)
			continue;

		file = widen(std::string(text + name, end - name));
		if (file[0] == L'\\' || file[0] == L'/' || (file.size() > 1 && file[1] == L':'))
			continue;
		found = dir + file;
		if (working_dir && GetFileAttributesW(long_path_for_open(found).c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES)
			found = full_path_name(file);

		// Quoted, for the compiler to take the path as it is
		resolved.append(text + copied, name - 1 - copied);
		resolved += '"' + narrow(found) + '"';
		copied = end + 1;
	}
	resolved.append(text + copied, size - copied);
	return resolved;
}

static std::wstring dir_of(const std::wstring &path)
{
	return path.substr(0, path.find_last_of(L"\\/") + 1);
}

class IncludeHandler : public IDxcIncludeHandler
{
	std::wstring root;
	ComPtr<IDxcUtils> include_utils;
	bool recursive;
	std::vector<ShaderIncludeFile> *dependencies;
public:
	IncludeHandler(const std::wstring &root, bool recursive, std::vector<ShaderIncludeFile> *dependencies)
		: root(root), recursive(recursive), dependencies(dependencies) {}

	std::string resolve(const char *text, size_t size, const std::wstring &path)
	{
		return resolve_includes(text, size, recursive ? dir_of(path) : root, !recursive);
	}

	STDMETHOD(QueryInterface)(REFIID riid, void **object)
	{
		if (riid != __uuidof(IUnknown) && riid != __uuidof(IDxcIncludeHandler)) {
			*object = NULL;
			return E_NOINTERFACE;
		}
		*object = this;
		return S_OK;
	}
	// On the stack of the compile that uses it
	STDMETHOD_(ULONG, AddRef)() { return 1; }
	STDMETHOD_(ULONG, Release)() { return 1; }

	STDMETHOD(LoadSource)(LPCWSTR filename, IDxcBlob **source)
	{
		IDxcBlobEncoding *blob = NULL;
		std::string text;
		FILE *file = NULL;
		long size;
		HRESULT hr;

		{
			ShaderStats::Timer timer(ShaderStats::includes);
			*source = NULL;
			if (_wfopen_s(&file, long_path_for_open(filename).c_str(), L"rb") || !file) {
				if (dependencies)
					dependencies->push_back({filename, std::nullopt});
				return E_FAIL;
			}
			fseek(file, 0, SEEK_END);
			size = ftell(file);
			fseek(file, 0, SEEK_SET);
			text.resize(size > 0 ? size : 0);
			if (size > 0 && fread(&text[0], 1, size, file) != (size_t)size) {
				fclose(file);
				return E_FAIL;
			}
			fclose(file);
		}

		if (dependencies)
			dependencies->push_back({filename, text});
		text = resolve(text.data(), text.size(), filename);
		if (!include_utils && FAILED(create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&include_utils))))
			return E_FAIL;
		hr = include_utils->CreateBlob(text.data(), (UINT32)text.size(), DXC_CP_UTF8, &blob);
		if (FAILED(hr))
			return hr;
		*source = blob;
		return S_OK;
	}
};

enum class HlslSource { Original, Preprocess, Preprocessed };

static ComPtr<IDxcResult> compile_hlsl(const char *source, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags, bool recursive, HlslSource kind, std::string *errors,
		const std::vector<std::wstring> &extra = {}, std::vector<ShaderIncludeFile> *dependencies = nullptr)
{
	std::vector<std::wstring> owned;
	std::vector<const wchar_t*> args;
	std::wstring file = full_path_name(path);
	// -1 and 0 use the same lookup locations as D3DCompile's standard handler.
	IncludeHandler includes(dir_of(file), recursive, dependencies);
	std::string resolved;
	DxcBuffer buffer = { source, size, DXC_CP_UTF8 };
	if (kind != HlslSource::Preprocessed) {
		resolved = includes.resolve(source, size, file);
		buffer = { resolved.data(), resolved.size(), DXC_CP_UTF8 };
	}

	args.push_back(L"-E");
	args.push_back(L"main");
	args.push_back(L"-T");
	args.push_back(target);
	// The language D3DCompile took: the HLSL 3DMigoto decompiles selects
	// with a vector condition, which later versions want select() for
	args.push_back(L"-HV");
	args.push_back(L"2016");
	// With a non-ASCII input name DXC can reopen the file instead of using
	// the supplied buffer, or crash compiling preprocessed HLSL to SPIR-V.
	if (std::ranges::all_of(file, [](wchar_t c) { return c <= 0x7f; }))
		args.push_back(file.c_str());
	for (; macros && macros->Name; macros++) {
		std::wstring define(macros->Name, macros->Name + strlen(macros->Name));

		// Without the = the macro would be 1, and D3DCompile leaves it empty
		define += L"=";
		if (macros->Definition)
			define += std::wstring(macros->Definition, macros->Definition + strlen(macros->Definition));
		owned.push_back(L"-D");
		owned.push_back(define);
	}
	if (compile_flags & D3DCOMPILE_DEBUG)
		args.push_back(L"-Zi");
	// Level 2 is the bits of level 0 and 3 together, and level 1 neither
	if (compile_flags & D3DCOMPILE_SKIP_OPTIMIZATION) {
		args.push_back(L"-Od");
	} else {
		switch (compile_flags & D3DCOMPILE_OPTIMIZATION_LEVEL2) {
		case D3DCOMPILE_OPTIMIZATION_LEVEL0: args.push_back(L"-O0"); break;
		case D3DCOMPILE_OPTIMIZATION_LEVEL1: args.push_back(L"-O1"); break;
		case D3DCOMPILE_OPTIMIZATION_LEVEL2: args.push_back(L"-O2"); break;
		case D3DCOMPILE_OPTIMIZATION_LEVEL3: args.push_back(L"-O3"); break;
		}
	}
	if (compile_flags & D3DCOMPILE_PACK_MATRIX_ROW_MAJOR)
		args.push_back(L"-Zpr");
	if (compile_flags & D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR)
		args.push_back(L"-Zpc");
	if (compile_flags & D3DCOMPILE_WARNINGS_ARE_ERRORS)
		args.push_back(L"-WX");
	if (compile_flags & D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY)
		args.push_back(L"-Gec");
	if (compile_flags & D3DCOMPILE_IEEE_STRICTNESS)
		args.push_back(L"-Gis");
	if (compile_flags & D3DCOMPILE_ALL_RESOURCES_BOUND)
		args.push_back(L"-all-resources-bound");
	for (const std::wstring &arg : owned)
		args.push_back(arg.c_str());
	for (const std::wstring &arg : extra)
		args.push_back(arg.c_str());

	if (kind == HlslSource::Preprocess)
		args.push_back(L"-P");

	ComPtr<IDxcResult> result;
	ComPtr<IDxcBlobUtf8> diagnostics;
	HRESULT status;
	errors->clear();
	// A background compile must not hold the lock needed by draw-time reflection.
	ComPtr<IDxcCompiler3> hlsl;
	if (!Dx12DxcAvailable())
		return {};
	if (SUCCEEDED(create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&hlsl))))
		hlsl->Compile(&buffer, args.data(), (UINT32)args.size(),
			kind == HlslSource::Preprocessed ? nullptr : &includes, IID_PPV_ARGS(&result));

	if (!result) {
		*errors = "the DXC compiler did not run";
		return {};
	}
	if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&diagnostics), nullptr))
	    && diagnostics && diagnostics->GetStringLength())
		errors->assign(diagnostics->GetStringPointer(), diagnostics->GetStringLength());
	if (FAILED(result->GetStatus(&status)) || FAILED(status)) {
		if (kind == HlslSource::Preprocess || extra.empty() || wcscmp(target, L"ps_6_0")
		    || errors->find("VUID-FrontFacing-FrontFacing-04231") == std::string::npos)
			return {};
		auto retry = CompileWithBooleanFrontFace(create_instance, hlsl.Get(), buffer, args, &includes);
		if (!retry)
			return {};
		errors->clear();
		return retry;
	}
	return result;
}

static bool get_bytecode(IDxcResult *result, ID3DBlob **bytecode)
{
	ComPtr<IDxcBlob> object;
	*bytecode = nullptr;
	if (!result || FAILED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr))
	    || !object || FAILED(D3DCreateBlob(object->GetBufferSize(), bytecode)))
		return false;
	memcpy((*bytecode)->GetBufferPointer(), object->GetBufferPointer(), object->GetBufferSize());
	return true;
}

bool Dx12DxcCompile(const char *source, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags, Dx12HlslInput input, ID3DBlob **bytecode, std::string *errors,
		const std::vector<std::wstring> &extra)
{
	ShaderStats::Timer timer(std::ranges::find(extra, L"-spirv") == extra.end() ? ShaderStats::dxil : ShaderStats::spirv);
	auto result = compile_hlsl(source, size, path, target, macros, compile_flags, input == Dx12HlslInput::Recursive,
		input == Dx12HlslInput::Preprocessed ? HlslSource::Preprocessed : HlslSource::Original, errors, extra);
	return get_bytecode(result.Get(), bytecode);
}

bool Dx12DxcPreprocess(const char *source, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags, bool recursive, std::string *text, std::string *errors,
		const std::vector<std::wstring> &extra, std::vector<ShaderIncludeFile> *dependencies)
{
	ShaderStats::Timer timer(ShaderStats::preprocess);
	auto result = compile_hlsl(source, size, path, target, macros, compile_flags, recursive, HlslSource::Preprocess, errors, extra, dependencies);
	ComPtr<IDxcBlobUtf8> preprocessed;
	if (!result || FAILED(result->GetOutput(DXC_OUT_HLSL, IID_PPV_ARGS(&preprocessed), nullptr)) || !preprocessed)
		return false;
	text->assign(preprocessed->GetStringPointer(), preprocessed->GetStringLength());
	return true;
}

bool Dx12DxcSpirvAvailable()
{
	static const bool available = [] {
		static const char source[] = "[numthreads(1, 1, 1)] void main() {}";
		ComPtr<ID3DBlob> code;
		std::string errors;

		ShaderStats::Timer timer(ShaderStats::spirv_probe);
		auto result = compile_hlsl(source, sizeof(source) - 1, L"SPIR-V probe", L"cs_6_0", nullptr, 0, false,
			HlslSource::Original, &errors, VkShimSpirvArgs(DX12_STAGE_CS));
		return get_bytecode(result.Get(), &code);
	}();
	return available;
}

bool Dx12DxcReflect(const void *bytecode, size_t size, ID3D12ShaderReflection **reflection)
{
	ShaderStats::Timer timer(ShaderStats::reflect);
	DxcBuffer buffer = { bytecode, size, DXC_CP_ACP };
	HRESULT hr;

	*reflection = NULL;
	acquire_compiler();
	hr = load() ? utils->CreateReflection(&buffer, IID_PPV_ARGS(reflection)) : E_FAIL;
	ReleaseSRWLockExclusive(&compiler_lock);
	return SUCCEEDED(hr) && *reflection;
}

// -----------------------------------------------------------------------------
// Compiling a shader again to fit the stage before it

struct Origin {
	std::wstring path, target;
	std::vector<std::pair<std::string, std::string>> macros;
	UINT compile_flags;
};

static SRWLOCK origins_lock = SRWLOCK_INIT;
// By the fnv hash of the bytecode, as ShimShader::hash has it
static std::unordered_map<UINT64, Origin> origins;

void Dx12DxcRemember(const void *bytecode, size_t size, const wchar_t *path, const wchar_t *target,
		const D3D_SHADER_MACRO *macros, UINT compile_flags)
{
	Origin origin;

	origin.path = path;
	origin.target = target;
	for (; macros && macros->Name; macros++)
		origin.macros.emplace_back(macros->Name, macros->Definition ? macros->Definition : "");
	origin.compile_flags = compile_flags;

	AcquireSRWLockExclusive(&origins_lock);
	origins[fnv_64_buf(bytecode, size)] = origin;
	ReleaseSRWLockExclusive(&origins_lock);
}

static bool same_semantic(const char *a, const char *b)
{
	return !_stricmp(a, b);
}

struct Fitted {
	int result = 0;
	unsigned generation = 0;
	std::string why;
	std::vector<BYTE> bytecode;
	Dx12ShaderInfo info;
};

static std::mutex fitted_lock;
static std::map<std::pair<UINT64, UINT64>, Fitted> fitted_shaders;

int Dx12DxcFitPixelShader(const Dx12ShaderInfo *ps, const Dx12ShaderInfo *upstream, const Dx12ShaderInfo **fitted, std::string *why)
{
	std::vector<Dx12SignatureElement> inputs, outputs;
	std::vector<HlslInputFit> fits;
	std::vector<D3D_SHADER_MACRO> macros;
	std::string source, errors, cut;
	Origin origin;
	ComPtr<ID3DBlob> blob;
	std::string preprocessed;
	ComPtr<IDxcResult> result;
	bool known;

	*fitted = NULL;
	if (why)
		why->clear();
	if (!ps->bytecode || !upstream->bytecode)
		return 0;

	std::unique_lock guard(fitted_lock, std::try_to_lock);
	if (!guard) {
		ShaderStats::Timer timer(ShaderStats::fit_wait);
		guard.lock();
	}
	const unsigned generation = custom_shaders_generation.load();
	auto key = std::make_pair(ps->hash, upstream->hash);
	auto made = fitted_shaders.find(key);
	if (made != fitted_shaders.end() && (made->second.result >= 0 || made->second.generation == generation)) {
		Fitted *entry = &made->second;

		if (entry->result > 0)
			*fitted = &entry->info;
		else if (entry->result < 0 && why)
			*why = entry->why;
		return entry->result;
	}
	Fitted *entry = &fitted_shaders[key];
	AcquireSRWLockShared(&origins_lock);
	auto found = origins.find(ps->hash);
	known = found != origins.end();
	if (known)
		origin = found->second;
	ReleaseSRWLockShared(&origins_lock);

	if (!Dx12ReadSignature(ps->bytecode, ps->size, false, &inputs) || !Dx12ReadSignature(upstream->bytecode, upstream->size, true, &outputs)) {
		entry->why = "the signatures of the shaders could not be read";
		goto failed;
	}
	for (const Dx12SignatureElement &input : inputs) {
		const Dx12SignatureElement *output = NULL;
		HlslInputFit fit = { input.name, input.index, 0 };

		for (const Dx12SignatureElement &candidate : outputs) {
			if (same_semantic(candidate.name, input.name) && candidate.index == input.index)
				output = &candidate;
		}
		// What the rasterizer makes up is not written upstream
		if (!output && !_strnicmp(input.name, "SV_", 3) && !same_semantic(input.name, "SV_InstanceID"))
			continue;
		if (output && !(input.mask & ~output->mask))
			continue;
		if (output) {
			// Components from x up, as a declaration gives them
			if (output->mask & (output->mask + 1)) {
				entry->why = "the stage before writes components of a semantic the shader reads that no declaration gives";
				goto failed;
			}
			for (UINT mask = output->mask; mask; mask >>= 1)
				fit.components++;
		}
		fits.push_back(fit);
		cut += (cut.empty() ? "" : ", ") + fit.name + std::to_string(fit.index) + " to " + std::to_string(fit.components);
	}
	if (fits.empty()) {
		entry->result = 0;
		return 0;
	}
	if (!known) {
		entry->why = "where the shader was compiled from is not known";
		goto failed;
	}

	{
		std::ifstream file(long_path_for_open(origin.path).c_str(), std::ios::binary);
		source.assign(std::istreambuf_iterator<char>(file), {});
		if (source.empty() || file.bad()) {
			entry->why = "its source could not be read";
			goto failed;
		}
	}

	for (const auto &macro : origin.macros)
		macros.push_back({ macro.first.c_str(), macro.second.c_str() });
	macros.push_back({ nullptr, nullptr });
	if (!Dx12DxcPreprocess(source.data(), source.size(), origin.path.c_str(), origin.target.c_str(), macros.data(),
			origin.compile_flags, G->recursive_include > 0, &preprocessed, &errors)) {
		entry->why = "preprocessing its source failed: " + errors;
		goto failed;
	}
	source = std::move(preprocessed);
	if (!FitHlslInputs(create_instance, &source, narrow(origin.target), fits, &entry->why))
		goto failed;

	{
		ShaderStats::Timer timer(ShaderStats::signature_fit);
		result = compile_hlsl(source.data(), source.size(), origin.path.c_str(), origin.target.c_str(), nullptr,
			origin.compile_flags, false, HlslSource::Preprocessed, &errors);
	}
	if (!get_bytecode(result.Get(), &blob)) {
		entry->why = "compiling it cut down failed: " + errors;
		goto failed;
	}

	entry->bytecode.assign((const BYTE*)blob->GetBufferPointer(), (const BYTE*)blob->GetBufferPointer() + blob->GetBufferSize());
	entry->info = *ps;
	entry->info.hash = fnv_64_buf(entry->bytecode.data(), entry->bytecode.size());
	entry->info.size = (UINT32)entry->bytecode.size();
	entry->info.bytecode = entry->bytecode.data();
	entry->result = 1;
	Dx12DumpNote("A mod's pixel shader %016llx was compiled again as %016llx with its inputs cut down to what the game's %s %016llx writes: %s\n",
		ps->hash, entry->info.hash, dx12_stage_names[upstream->stage], upstream->hash, cut.c_str());
	*fitted = &entry->info;
	return 1;

failed:
	entry->result = -1;
	entry->generation = generation;
	if (why)
		*why = entry->why;
	return -1;
}
