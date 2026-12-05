#include "lock.h"

#include "HackerDevice.h"
#include "FrameAnalysis.h"

#include <D3Dcompiler.h>
#include <codecvt>
#include <d3d11_4.h>

#include "log.h"
#include "util.h"
#include "shader.h"
#include "DecompileHLSL.h"
#include "HackerContext.h"
#include "HackerSwapChain.h"

#include "SpriteFont.h"
#include "D3D_Shaders\stdafx.h"
#include "ResourceHash.h"
#include "ShaderRegex.h"
#include "CommandList.h"
#include "Hunting.h"
#include "ByteCodeReader.h"
#include "com_ptr.hpp"
#include "com_utils.hpp"
#include "ReShadeRuntime.hpp"

HackerDevice::HackerDevice(IDXGIAdapter* adapter, IDXGIDevice1* original_dxgi_device, ID3D11Device1* original) :
	DXGIDevice(adapter, original_dxgi_device),
	mHackerContext(nullptr),
	mHackerSwapChain(nullptr),
	mZBufferResourceView(0), mIniTexture(0), mIniResourceView(0)
{
	_orig = original;

	COM_LOG_INFO("[HackerDevice][CREATE]: this=%p@%p adapter=%p dxgi_device=%p", this, _orig, adapter, original_dxgi_device);
}

HackerDevice::~HackerDevice()
{
	ClearInputLayoutCache();

	if (mIniResourceView)
	{
		long result = mIniResourceView->Release();
		mIniResourceView = 0;
		LogInfo("  releasing ini parameters resource view, result = %d\n", result);
	}

	if (mIniTexture)
	{
		long result = mIniTexture->Release();
		mIniTexture = 0;
		LogInfo("  releasing iniparams texture, result = %d\n", result);
	}

	if (mHackerContext != nullptr)
	{
		HackerContext* const context = mHackerContext;
		mHackerContext = nullptr;

		context->ReleaseDeviceReference();
	}
}

bool HackerDevice::check_and_upgrade_interface(REFIID riid)
{
	static constexpr IID iid_lookup[] = {
		__uuidof(ID3D11Device),  // {DB6F6DDB-AC77-4E88-8253-819DF9BBF140}
		__uuidof(ID3D11Device1), // {A04BFB29-08EF-43D6-A49C-A9BDBDCBE686}
		//__uuidof(ID3D11Device2), // {9D06DFFA-D1E5-4D07-83A8-1BB123F2F841}
		//__uuidof(ID3D11Device3), // {A05C8C37-D2C6-4732-B3A0-9CE0B0DC9AE6}
		//__uuidof(ID3D11Device4), // {8992AB71-02E6-4B8D-BA48-B056DCDA42C4}
		//__uuidof(ID3D11Device5), // {8FFDE202-A0E7-45DF-9E01-E837801B5EA0}
	};

	for (unsigned short version = 0; version < std::size(iid_lookup); ++version)
	{
		if (riid != iid_lookup[version])
			continue;

		if (version > _interface_version)
		{
			IUnknown* new_interface = nullptr;
			if (FAILED(_orig->QueryInterface(riid, reinterpret_cast<void**>(&new_interface))))
				return false;
//#if RESHADE_VERBOSE_LOG
//			reshade::log::message(reshade::log::level::debug, "Upgrading ID3D11DeviceContext%hu object %p to ID3D11DeviceContext%hu.", _interface_version, this, version);
//#endif
			ID3D11Device1* const previous = _orig;
			const unsigned short previous_version = _interface_version;

			_orig->Release();
			_orig = static_cast<ID3D11Device1*>(new_interface);
			_interface_version = version;

			COM_LOG_INFO("[HackerDevice][INTERFACE_UPGRADE]: ID3D11Device%hu -> ID3D11Device%hu (wrapper=%p original_before=%p original_after=%p)",
				static_cast<unsigned int>(previous_version), static_cast<unsigned int>(_interface_version), this, previous, _orig);
		}

		return true;
	}

	return false;
}

bool HackerDevice::TryAddRef(ULONG* ref_after, ULONG* ref_orig_after)
{
	// Caller must hold G->mCriticalSection.
	if (_ref <= 0)
		return false;

	const ULONG ref_orig = _orig->AddRef();
	const LONG ref = InterlockedIncrement(&_ref);

	if (ref_after)
		*ref_after = static_cast<ULONG>(ref);

	if (ref_orig_after)
		*ref_orig_after = ref_orig;

	return true;
}

HackerDevice* HackerDevice::Lookup(IUnknown* device)
{
	if (!device)
		return nullptr;

	// Fast path for callers that already have the HackerDevice interface.
	HackerDevice* hacker_device = nullptr;
	if (SUCCEEDED(device->QueryInterface(__uuidof(HackerDevice), reinterpret_cast<void**>(&hacker_device))))
		return hacker_device; // QueryInterface already AddRef'd it.

	ID3D11Device* device11 = nullptr;
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device11))))
		return nullptr;

	ULONG ref_after = 0;
	ULONG ref_orig_after = 0;

	// GetPrivateData returns a raw pointer, not a COM reference.
	// Hold the lock until TryAddRef has safely acquired a live ref.
	{
		CriticalSectionGuard(&G->mCriticalSection);

		UINT size = sizeof(hacker_device);
		const HRESULT hr = device11->GetPrivateData(__uuidof(HackerDevice), &size, &hacker_device);

		if (FAILED(hr) || size != sizeof(hacker_device) || !hacker_device ||
			!hacker_device->TryAddRef(&ref_after, &ref_orig_after))
		{
			hacker_device = nullptr;
		}
	}

	device11->Release();

	if (!hacker_device)
		return nullptr;

	COM_LOG_INFO("[HackerDevice][REUSE]: ref=%lu ref_orig=%lu (source=private_data existing=%p@%p)",
		ref_after, ref_orig_after, hacker_device, hacker_device->GetPassThroughOrigDevice1());

	return hacker_device;
}

HRESULT HackerDevice::CreateOrGet(IUnknown* device, HackerDevice** ppHackerDevice, IDXGIAdapter* adapter, IDXGIDevice1* original_dxgi_device)
{
	if (!ppHackerDevice)
		return E_POINTER;

	*ppHackerDevice = nullptr;

	if (!device)
		return E_INVALIDARG;

	if (HackerDevice* existing = Lookup(device))
	{
		*ppHackerDevice = existing;
		return S_OK;
	}

	ID3D11Device* device11 = nullptr;
	HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device11));
	if (FAILED(hr))
		return hr;

	// Recheck after obtaining the D3D11 interface. This narrows the race with
	// another entry point creating/registering the wrapper concurrently.
	if (HackerDevice* existing = Lookup(device11))
	{
		device11->Release();
		*ppHackerDevice = existing;
		return S_OK;
	}

	ID3D11Device1* device1 = nullptr;
	hr = device11->QueryInterface(IID_PPV_ARGS(&device1));
	device11->Release();

	if (FAILED(hr))
		return hr;

	// The candidate takes ownership of the device reference.

	HackerDevice* candidate = new (std::nothrow) HackerDevice(adapter, original_dxgi_device, device1);
	if (!candidate)
	{
		device1->Release();
		return E_OUTOFMEMORY;
	}

	hr = candidate->Initialize();
	if (FAILED(hr))
	{
		COM_LOG_WARNING("[HackerDevice][INITIALIZE_FAILED]: hr=0x%08X (candidate=%p@%p)",
			static_cast<unsigned int>(hr), candidate, candidate->GetPassThroughOrigDevice1());
		candidate->Release();
		return hr;
	}

	HackerDevice* existing = nullptr;
	UINT size = sizeof(existing);

	ULONG ref_after = 0;
	ULONG ref_orig_after = 0;
	
	// Publish only after device resources and the immediate context have been initialized.
	// If another thread won the race, return that wrapper and discard this unpublished candidate.
	{
		CriticalSectionGuard(&G->mCriticalSection);

		const HRESULT lookup_hr = candidate->_orig->GetPrivateData(__uuidof(HackerDevice), &size, &existing);

		if (SUCCEEDED(lookup_hr) && size == sizeof(existing) && existing &&
			existing->TryAddRef(&ref_after, &ref_orig_after))
		{
			// Another thread registered a live wrapper first.
		}
		else
		{
			existing = nullptr;
			hr = candidate->_orig->SetPrivateData(__uuidof(HackerDevice), sizeof(candidate), &candidate);

			if (SUCCEEDED(hr))
				candidate->mRegistered = true;
		}
	}

	if (existing)
	{
		COM_LOG_INFO("[HackerDevice][REUSE]: ref=%lu ref_orig=%lu (source=publish_race existing=%p@%p)",
			ref_after, ref_orig_after, existing, existing->GetPassThroughOrigDevice1());

		// Release the losing candidate outside the critical section.
		candidate->Release();

		*ppHackerDevice = existing;
		return S_OK;
	}

	if (FAILED(hr))
	{
		COM_LOG_WARNING("[HackerDevice][REGISTER_FAILED]: hr=0x%08X (candidate=%p@%p)",
			static_cast<unsigned int>(hr), candidate, candidate->GetPassThroughOrigDevice1());
		candidate->Release();
		return hr;
	}

	*ppHackerDevice = candidate; // Transfer the initial wrapper reference.
	return S_OK;
}

HRESULT HackerDevice::Initialize()
{
	// Device resources must exist before the context binds them.
	Create3DMigotoResources();
	return EnsureImmediateContext();
}

HRESULT HackerDevice::EnsureImmediateContext()
{
	// A per-function static lock serializes lazy creation.
	// The common path (where the factory already initialized the context) exits immediately.
	CriticalSectionGuard(&G->mCriticalSection);

	if (mHackerContext != nullptr)
		return S_OK;

	ID3D11DeviceContext1* originalContext1 = mOrigContext1;

	if (originalContext1 == nullptr)
	{
		ID3D11DeviceContext* originalContext = nullptr;
		_orig->GetImmediateContext(&originalContext);

		if (originalContext == nullptr)
			return E_FAIL;

		analyse_iunknown(originalContext);

		const HRESULT query_hr = originalContext->QueryInterface(IID_PPV_ARGS(&originalContext1));

		if (SUCCEEDED(query_hr))
			originalContext->Release();
		else
			originalContext1 = reinterpret_cast<ID3D11DeviceContext1*>(originalContext);
	}

	HackerContext* context = HackerContext::Create(_orig, originalContext1, this, true);

	if (context == nullptr)
	{
		originalContext1->Release();
		mOrigContext1 = nullptr;

		COM_LOG_WARNING("[HackerDevice][CONTEXT_CREATE_FAILED] wrapper=%p original=%p", this, _orig);

		return E_OUTOFMEMORY;
	}

	// HackerContext now owns the native immediate-context reference.
	mHackerContext = context;
	mOrigContext1 = nullptr;

	return S_OK;
}

HRESULT HackerDevice::CreateIniParamResources()
{
	// No longer making this conditional. We are pretty well dependent on
	// the ini params these days and not creating this view might cause
	// issues with config reload.

	HRESULT ret;
	D3D11_SUBRESOURCE_DATA initialData;
	D3D11_TEXTURE1D_DESC desc;
	memset(&desc, 0, sizeof(D3D11_TEXTURE1D_DESC));

	// If we are resizing IniParams we must release the old versions:
	if (mIniResourceView) {
		long refcount = mIniResourceView->Release();
		mIniResourceView = NULL;
		LogInfo("  releasing ini parameters resource view, refcount = %d\n", refcount);
	}
	if (mIniTexture) {
		long refcount = mIniTexture->Release();
		mIniTexture = NULL;
		LogInfo("  releasing iniparams texture, refcount = %d\n", refcount);
	}

	if (G->iniParamsReserved > INI_PARAMS_SIZE_WARNING) {
		LogOverlay(LOG_NOTICE, "NOTICE: %d requested IniParams exceeds the recommended %d\n",
				G->iniParamsReserved, INI_PARAMS_SIZE_WARNING);
	}

	G->iniParams.resize(G->iniParamsReserved);
	if (G->iniParams.empty()) {
		LogInfo("  No IniParams used, skipping texture creation.\n");
		return S_OK;
	}

	LogInfo("  creating .ini constant parameter texture.\n");

	// Stuff the constants read from the .ini file into the subresource data structure, so 
	// we can init the texture with them.
	initialData.pSysMem = G->iniParams.data();
	initialData.SysMemPitch = sizeof(DirectX::XMFLOAT4) * (UINT)G->iniParams.size(); // Ignored for Texture1D, but still recommended for debugging

	desc.Width = (UINT)G->iniParams.size();					// n texels, .rgba as a float4
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;				// float4
	desc.Usage = D3D11_USAGE_DYNAMIC;							// Read/Write access from GPU and CPU
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;				// As resource view, access via t120
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;				// allow CPU access for hotkeys
	desc.MiscFlags = 0;
	ret = _orig->CreateTexture1D(&desc, &initialData, &mIniTexture);
	if (FAILED(ret))
	{
		LogInfo("    CreateTexture1D call failed with result = %x.\n", ret);
		return ret;
	}
	LogInfo("    IniParam texture created, handle = %p\n", mIniTexture);

	// Since we need to bind the texture to a shader input, we also need a resource view.
	// The pDesc is set to NULL so that it will simply use the desc format above.
	LogInfo("  creating IniParam resource view.\n");

	D3D11_SHADER_RESOURCE_VIEW_DESC descRV;
	memset(&descRV, 0, sizeof(D3D11_SHADER_RESOURCE_VIEW_DESC));

	ret = _orig->CreateShaderResourceView(mIniTexture, NULL, &mIniResourceView);
	if (FAILED(ret))
	{
		LogInfo("   CreateShaderResourceView call failed with result = %x.\n", ret);
		return ret;
	}

	LogInfo("    Iniparams resource view created, handle = %p.\n", mIniResourceView);
	return S_OK;
}

void HackerDevice::CreatePinkHuntingResources()
{
	// Only create special pink mode PixelShader when requested.
	if (G->hunting && (G->marking_mode == MarkingMode::PINK || G->config_reloadable))
	{
		const char* hlsl =
			"float4 pshader() : SV_Target0"
			"{"
			"	return float4(1,0,1,1);"
			"}";

		ID3D10Blob* blob = NULL;
		HRESULT hr = D3DCompile(hlsl, strlen(hlsl), "JustPink", NULL, NULL, "pshader", "ps_4_0", 0, 0, &blob, NULL);
		LogInfo("  Created pink mode pixel shader: %d\n", hr);
		if (SUCCEEDED(hr))
		{
			hr = _orig->CreatePixelShader((DWORD*)blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &G->mPinkingShader);
			CleanupShaderMaps(G->mPinkingShader);
			if (FAILED(hr))
				LogInfo("  Failed to create pinking pixel shader: %d\n", hr);
			blob->Release();
		}
	}
}

HackerInputLayout* HackerDevice::FindCachedInputLayout(uint64_t hash)
{
	EnterCriticalSectionPretty(&G->mCriticalSection);

	auto it = mInputLayoutCache.find(hash);

	if (it == mInputLayoutCache.end()) {
		LeaveCriticalSection(&G->mCriticalSection);
		return nullptr;
	}

	HackerInputLayout* layout = it->second;
	layout->AddRef();

	LeaveCriticalSection(&G->mCriticalSection);

	return layout;
}

void HackerDevice::CacheInputLayout(uint64_t hash, HackerInputLayout* layout)
{
	if (!layout)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	auto result = mInputLayoutCache.emplace(hash, layout);

	if (result.second)
		layout->AddRef();

	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerDevice::ClearInputLayoutCache()
{
	EnterCriticalSectionPretty(&G->mCriticalSection);

	auto cache = std::move(mInputLayoutCache);

	LeaveCriticalSection(&G->mCriticalSection);

	for (auto& entry : cache)
	{
		if (entry.second)
			entry.second->Release();
	}
}

// With the addition of full DXGI support, this init sequence is too dangerous
// to do at object creation time.  The NV CreateHandleFromIUnknown calls back
// into this device, so we need to have it set up and ready.

void HackerDevice::Create3DMigotoResources()
{
	LogInfo("HackerDevice::Create3DMigotoResources(%s@%p) called.\n", type_name(this), this);

	// XXX: Ignoring the return values for now because so do our callers.

	LockResourceCreationMode();

	CreateIniParamResources();
	CreatePinkHuntingResources();

	UnlockResourceCreationMode();

	optimise_command_lists(this);
}


// Save reference to corresponding HackerContext during CreateDevice, needed for GetImmediateContext.

void HackerDevice::SetHackerContext(HackerContext *pHackerContext)
{
	mHackerContext = pHackerContext;
}

HackerContext* HackerDevice::GetHackerContext()
{
	LogInfo("HackerDevice::GetHackerContext returns %p\n", mHackerContext);
	return mHackerContext;
}

void HackerDevice::SetHackerSwapChain(HackerSwapChain *pHackerSwapChain)
{
	mHackerSwapChain = pHackerSwapChain;
}

HackerSwapChain* HackerDevice::GetHackerSwapChain()
{
	return mHackerSwapChain;
}

// Use this one when you specifically don't want calls through this object to
// ever go back into 3DMigoto. If hooking is disabled this is identical to the
// above, but when hooking this will be the trampoline object instead:
ID3D11Device1* HackerDevice::GetPassThroughOrigDevice1()
{
	return _orig;
}

ID3D11DeviceContext1* HackerDevice::GetPassThroughOrigContext1()
{
	if (mHackerContext)
		return mHackerContext->GetPassThroughOrigContext1();

	return mOrigContext1;
}


// -----------------------------------------------------------------------------------------------
// ToDo: I'd really rather not have these standalone utilities here, this file should
// ideally be only HackerDevice and it's methods.  Because of our spaghetti Globals+Utils,
// it gets too involved to move these out right now.


// For any given vertex or pixel shader from the ShaderFixes folder, we need to track them at load time so
// that we can associate a given active shader with an override file.  This allows us to reload the shaders
// dynamically, and do on-the-fly fix testing.
// ShaderModel is usually something like "vs_5_0", but "bin" is a valid ShaderModel string, and tells the 
// reloader to disassemble the .bin file to determine the shader model.

// Currently, critical lock must be taken BEFORE this is called.

static void RegisterForReload(ID3D11DeviceChild* ppShader, UINT64 hash, wstring shaderType, string shaderModel,
	ID3D11ClassLinkage* pClassLinkage, ID3DBlob* byteCode, FILETIME timeStamp, wstring text, bool deferred_replacement_candidate)
{
	LogInfo("    shader registered for possible reloading: %016llx_%ls as %s - %ls\n", hash, shaderType.c_str(), shaderModel.c_str(), text.c_str());

	// Pretty sure we had a bug before since we would save a pointer to the
	// class linkage object without bumping its refcount, but I don't know
	// of any game that uses this to test it.
	if (pClassLinkage)
		pClassLinkage->AddRef();

	G->mReloadedShaders[ppShader].hash = hash;
	G->mReloadedShaders[ppShader].shaderType = shaderType;
	G->mReloadedShaders[ppShader].shaderModel = shaderModel;
	G->mReloadedShaders[ppShader].linkage = pClassLinkage;
	G->mReloadedShaders[ppShader].byteCode = byteCode;
	G->mReloadedShaders[ppShader].timeStamp = timeStamp;
	G->mReloadedShaders[ppShader].replacement = NULL;
	G->mReloadedShaders[ppShader].infoText = text;
	G->mReloadedShaders[ppShader].deferred_replacement_candidate = deferred_replacement_candidate;
	G->mReloadedShaders[ppShader].deferred_replacement_processed = false;
}


// Helper routines for ReplaceShader, as a way to factor out some of the inline code, in
// order to make it more clear, and as a first step toward full refactoring.

// This routine exports the original binary shader from the game, the cso.  It is a hidden
// feature in the d3dx.ini.  Seems like it might be nice to have them named *_orig.bin, to
// make them more clear.

static void ExportOrigBinary(UINT64 hash, const wchar_t *pShaderType, const void *pShaderBytecode, SIZE_T pBytecodeLength)
{
	wchar_t path[MAX_PATH];
	HANDLE f;
	bool exists = false;

	swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls.bin", G->SHADER_CACHE_PATH, hash, pShaderType);
	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f != INVALID_HANDLE_VALUE)
	{
		int cnt = 0;
		while (f != INVALID_HANDLE_VALUE)
		{
			// Check if same file.
			DWORD dataSize = GetFileSize(f, 0);
			char *buf = new char[dataSize];
			DWORD readSize;
			if (!ReadFile(f, buf, dataSize, &readSize, 0) || dataSize != readSize)
				LogInfo("  Error reading file.\n");
			CloseHandle(f);
			if (dataSize == pBytecodeLength && !memcmp(pShaderBytecode, buf, dataSize))
				exists = true;
			delete[] buf;
			if (exists)
				break;
			swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls_%d.bin", G->SHADER_CACHE_PATH, hash, pShaderType, ++cnt);
			f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		}
	}
	if (!exists)
	{
		FILE *fw;
		wfopen_ensuring_access(&fw, path, L"wb");
		if (fw)
		{
			LogInfoW(L"    storing original binary shader to %s\n", path);
			fwrite(pShaderBytecode, 1, pBytecodeLength, fw);
			fclose(fw);
		}
		else
		{
			LogInfoW(L"    error storing original binary shader to %s\n", path);
		}
	}
}


static bool GetFileLastWriteTime(wchar_t *path, FILETIME *ftWrite)
{
	HANDLE f;

	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return false;

	GetFileTime(f, NULL, NULL, ftWrite);
	CloseHandle(f);
	return true;
}

static bool CheckCacheTimestamp(HANDLE binHandle, wchar_t *binPath, FILETIME &pTimeStamp)
{
	FILETIME txtTime, binTime;
	wchar_t txtPath[MAX_PATH], *end = NULL;

	wcscpy_s(txtPath, MAX_PATH, binPath);
	end = wcsstr(txtPath, L".bin");
	wcscpy_s(end, sizeof(L".bin"), L".txt");
	if (GetFileLastWriteTime(txtPath, &txtTime) && GetFileTime(binHandle, NULL, NULL, &binTime)) {
		// We need to compare the timestamp on the .bin and .txt files.
		// This needs to be an exact match to ensure that the .bin file
		// corresponds to this .txt file (and we need to explicitly set
		// this timestamp when creating the .bin file). Just checking
		// for newer modification time is not enough, since the .txt
		// files in the zip files that fixes are distributed in contain
		// a timestamp that may be older than .bin files generated on
		// an end-users system.
		if (CompareFileTime(&binTime, &txtTime))
			return false;

		// It no longer matters which timestamp we save for later
		// comparison, since they need to match, but we save the .txt
		// file's timestamp since that is the one we are comparing
		// against later.
		pTimeStamp = txtTime;
		return true;
	}

	// If we couldn't get the timestamps it probably means the
	// corresponding .txt file no longer exists. This is actually a bit of
	// an odd (but not impossible) situation to be in - if a user used
	// uninstall.bat when updating a fix they should have removed any stale
	// .bin files as well, and if they didn't use uninstall.bat then they
	// should only be adding new files... so how did a shader that used to
	// be present disappear but leave the cache next to it?
	//
	// A shaderhacker might hit this if they removed the .txt file but not
	// the .bin file, but we could consider that to be user error, so it's
	// not clear any policy here would be correct. Alternatively, a fix
	// might have been shipped with only .bin files - historically we have
	// allowed (but discouraged) that scenario, so for now we issue a
	// warning but allow it.
	LogInfo("    WARNING: Unable to validate timestamp of %S"
			" - no corresponding .txt file?\n", binPath);
	return true;
}

static bool LoadCachedShader(wchar_t *binPath, const wchar_t *pShaderType,
	__out char* &pCode, SIZE_T &pCodeSize, string &pShaderModel, FILETIME &pTimeStamp)
{
	HANDLE f;
	DWORD codeSize, readSize;

	f = CreateFile(binPath, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return false;

	if (!CheckCacheTimestamp(f, binPath, pTimeStamp)) {
		LogInfoW(L"    Discarding stale cached shader: %s\n", binPath);
		goto bail_close_handle;
	}

	LogInfoW(L"    Replacement binary shader found: %s\n", binPath);
	WarnIfConflictingShaderExists(binPath, end_user_conflicting_shader_msg);

	codeSize = GetFileSize(f, 0);
	pCode = new char[codeSize];
	if (!ReadFile(f, pCode, codeSize, &readSize, 0)
		|| codeSize != readSize)
	{
		LogInfo("    Error reading binary file.\n");
		goto err_free_code;
	}

	pCodeSize = codeSize;
	LogInfo("    Bytecode loaded. Size = %Iu\n", pCodeSize);
	CloseHandle(f);

	pShaderModel = "bin";		// tag it as reload candidate, but needing disassemble

	return true;

err_free_code:
	delete[] pCode;
	pCode = NULL;
bail_close_handle:
	CloseHandle(f);
	return false;
}

// Load .bin shaders from the ShaderFixes folder as cached shaders.
// This will load either *_replace.bin, or *.bin variants.

static bool LoadBinaryShaders(__in UINT64 hash, const wchar_t *pShaderType,
	__out char* &pCode, SIZE_T &pCodeSize, string &pShaderModel, FILETIME &pTimeStamp)
{
	wchar_t path[MAX_PATH];

	swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls_replace.bin", G->SHADER_PATH, hash, pShaderType);
	if (LoadCachedShader(path, pShaderType, pCode, pCodeSize, pShaderModel, pTimeStamp))
		return true;

	// If we can't find an HLSL compiled version, look for ASM assembled one.
	swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls.bin", G->SHADER_PATH, hash, pShaderType);
	return LoadCachedShader(path, pShaderType, pCode, pCodeSize, pShaderModel, pTimeStamp);
}


// Load an HLSL text file as the replacement shader.  Recompile it using D3DCompile.
// If caching is enabled, save a .bin replacement for this new shader.

static bool ReplaceHLSLShader(__in UINT64 hash, const wchar_t *pShaderType,
	__in const void *pShaderBytecode, SIZE_T pBytecodeLength, const char *pOverrideShaderModel,
	__out char* &pCode, SIZE_T &pCodeSize, string &pShaderModel, FILETIME &pTimeStamp, wstring &pHeaderLine)
{
	wchar_t path[MAX_PATH];
	HANDLE f;
	string shaderModel;

	swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls_replace.txt", G->SHADER_PATH, hash, pShaderType);
	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f != INVALID_HANDLE_VALUE)
	{
		LogInfo("    Replacement shader found. Loading replacement HLSL code.\n");
		WarnIfConflictingShaderExists(path, end_user_conflicting_shader_msg);

		DWORD srcDataSize = GetFileSize(f, 0);
		char *srcData = new char[srcDataSize];
		DWORD readSize;
		FILETIME ftWrite;
		if (!ReadFile(f, srcData, srcDataSize, &readSize, 0)
			|| !GetFileTime(f, NULL, NULL, &ftWrite)
			|| srcDataSize != readSize)
			LogInfo("    Error reading file.\n");
		CloseHandle(f);
		LogInfo("    Source code loaded. Size = %d\n", srcDataSize);

		// Disassemble old shader to get shader model.
		shaderModel = GetShaderModel(pShaderBytecode, pBytecodeLength);
		if (shaderModel.empty())
		{
			LogInfo("    disassembly of original shader failed.\n");

			delete[] srcData;
		}
		else
		{
			// Any HLSL compiled shaders are reloading candidates, if moved to ShaderFixes
			pShaderModel = shaderModel;
			pTimeStamp = ftWrite;
			std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> utf8_to_utf16;
			pHeaderLine = utf8_to_utf16.from_bytes(srcData, strchr(srcData, '\n'));

			// Way too many obscure interractions in this function, using another
			// temporary variable to not modify anything already here and reduce
			// the risk of breaking it in some subtle way:
			const char *tmpShaderModel;
			char apath[MAX_PATH];

			if (pOverrideShaderModel)
				tmpShaderModel = pOverrideShaderModel;
			else
				tmpShaderModel = shaderModel.c_str();

			// Compile replacement.
			LogInfo("    compiling replacement HLSL code with shader model %s\n", tmpShaderModel);

			// TODO: Add #defines for StereoParams and IniParams

			ID3DBlob *errorMsgs = nullptr;
			ID3DBlob *compiledOutput = 0;
			// Pass the real filename and use the standard include handler so that
			// #include will work with a relative path from the shader itself.
			// Later we could add a custom include handler to track dependencies so
			// that we can make reloading work better when using includes:
			wcstombs(apath, path, MAX_PATH);
			MigotoIncludeHandler include_handler(apath);
			HRESULT ret = D3DCompile(srcData, srcDataSize, apath, 0,
				G->recursive_include == -1 ? D3D_COMPILE_STANDARD_FILE_INCLUDE : &include_handler,
				"main", tmpShaderModel, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compiledOutput, &errorMsgs);
			delete[] srcData; srcData = 0;
			if (compiledOutput)
			{
				pCodeSize = compiledOutput->GetBufferSize();
				pCode = new char[pCodeSize];
				memcpy(pCode, compiledOutput->GetBufferPointer(), pCodeSize);
				compiledOutput->Release(); compiledOutput = 0;
			}

			LogInfo("    compile result of replacement HLSL shader: %x\n", ret);

			if (LogFile && errorMsgs)
			{
				LPVOID errMsg = errorMsgs->GetBufferPointer();
				SIZE_T errSize = errorMsgs->GetBufferSize();
				LogInfo("--------------------------------------------- BEGIN ---------------------------------------------\n");
				fwrite(errMsg, 1, errSize - 1, LogFile);
				LogInfo("---------------------------------------------- END ----------------------------------------------\n");
			}
			if (errorMsgs)
				errorMsgs->Release();

			// Cache binary replacement.
			if (G->CACHE_SHADERS && pCode)
			{
				swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls_replace.bin", G->SHADER_PATH, hash, pShaderType);
				FILE *fw;
				wfopen_ensuring_access(&fw, path, L"wb");
				if (fw)
				{
					LogInfo("    storing compiled shader to %S\n", path);
					fwrite(pCode, 1, pCodeSize, fw);
					fclose(fw);

					// Set the last modified timestamp on the cached shader to match the
					// .txt file it is created from, so we can later check its validity:
					set_file_last_write_time(path, &ftWrite);
				} else
					LogInfo("    error writing compiled shader to %S\n", path);
			}
		}
	}
	return !!pCode;
}


// If a matching file exists, load an ASM text shader as a replacement for a shader.  
// Reassemble it, and return the binary.
//
// Changing the output of this routine to be simply .bin files. We had some old test
// code for assembler validation, but that just causes confusion.  Retiring the *_reasm.txt
// files as redundant.
// Files are like: 
//  cc79d4a79b16b59c-vs.txt  as ASM text
//  cc79d4a79b16b59c-vs.bin  as reassembled binary shader code
//
// Using this naming convention because we already have multiple fixes that use the *-vs.txt format
// to mean ASM text files, and changing all of those seems unnecessary.  This will parallel the use
// of HLSL files like:
//  cc79d4a79b16b59c-vs_replace.txt   as HLSL text
//  cc79d4a79b16b59c-vs_replace.bin   as recompiled binary shader code
//
// So it should be clear by name, what type of file they are.  

static bool ReplaceASMShader(__in UINT64 hash, const wchar_t *pShaderType, const void *pShaderBytecode, SIZE_T pBytecodeLength,
	__out char* &pCode, SIZE_T &pCodeSize, string &pShaderModel, FILETIME &pTimeStamp, wstring &pHeaderLine)
{
	wchar_t path[MAX_PATH];
	HANDLE f;
	string shaderModel;

	swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls.txt", G->SHADER_PATH, hash, pShaderType);
	f = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f != INVALID_HANDLE_VALUE)
	{
		LogInfo("    Replacement ASM shader found. Assembling replacement ASM code.\n");
		WarnIfConflictingShaderExists(path, end_user_conflicting_shader_msg);

		DWORD srcDataSize = GetFileSize(f, 0);
		vector<char> asmTextBytes(srcDataSize);
		DWORD readSize;
		FILETIME ftWrite;
		if (!ReadFile(f, asmTextBytes.data(), srcDataSize, &readSize, 0)
			|| !GetFileTime(f, NULL, NULL, &ftWrite)
			|| srcDataSize != readSize)
			LogInfo("    Error reading file.\n");
		CloseHandle(f);
		LogInfo("    Asm source code loaded. Size = %d\n", srcDataSize);

		// Disassemble old shader to get shader model.
		shaderModel = GetShaderModel(pShaderBytecode, pBytecodeLength);
		if (shaderModel.empty())
		{
			LogInfo("    disassembly of original shader failed.\n");
		}
		else
		{
			// Any ASM shaders are reloading candidates, if moved to ShaderFixes
			pShaderModel = shaderModel;
			pTimeStamp = ftWrite;
			std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> utf8_to_utf16;
			pHeaderLine = utf8_to_utf16.from_bytes(asmTextBytes.data(), strchr(asmTextBytes.data(), '\n'));

			vector<byte_t> byteCode(pBytecodeLength);
			memcpy(byteCode.data(), pShaderBytecode, pBytecodeLength);

			// Re-assemble the ASM text back to binary
			try
			{
				vector<AssemblerParseError> parse_errors;
				byteCode = AssembleFluganWithOptionalSignatureParsing(&asmTextBytes, G->assemble_signature_comments, &byteCode, &parse_errors);

				// Assuming the re-assembly worked, let's make it the active shader code.
				pCodeSize = byteCode.size();
				pCode = new char[pCodeSize];
				memcpy(pCode, byteCode.data(), pCodeSize);

				// Cache binary replacement.
				if (parse_errors.empty()) {
					if (G->CACHE_SHADERS && pCode && parse_errors.empty())
					{
						// Write reassembled binary output as a cached shader.
						FILE *fw;
						swprintf_s(path, MAX_PATH, L"%ls\\%016llx-%ls.bin", G->SHADER_PATH, hash, pShaderType);
						wfopen_ensuring_access(&fw, path, L"wb");
						if (fw)
						{
							LogInfoW(L"    storing reassembled binary to %s\n", path);
							fwrite(byteCode.data(), 1, byteCode.size(), fw);
							fclose(fw);

							// Set the last modified timestamp on the cached shader to match the
							// .txt file it is created from, so we can later check its validity:
							set_file_last_write_time(path, &ftWrite);
						}
						else
						{
							LogInfoW(L"    error storing reassembled binary to %s\n", path);
						}
					}
				} else {
					// Parse errors are currently being treated as non-fatal on
					// creation time replacement and ShaderRegex for backwards
					// compatibility (live shader reload is fatal).
					for (auto &parse_error : parse_errors)
						LogOverlay(LOG_NOTICE, "%S: %s\n", path, parse_error.what());

					// Do not record the timestamp so that F10 will reload the
					// shader even if not touched in the meantime allowing the
					// shaderhackers to see their bugs. For much the same
					// reason we disable caching these shaders above (though
					// that is not retrospective if a cache already existed).
					pTimeStamp = {0};
				}
			}
			catch (const exception &e)
			{
				LogOverlay(LOG_WARNING, "Error assembling %S: %s\n",
						path, e.what());
			}
		}
	}

	return !!pCode;
}

static bool DecompileAndPossiblyPatchShader(__in UINT64 hash,
		const wchar_t *pShaderType, const void *pShaderBytecode,
		SIZE_T BytecodeLength, __out char* &pCode, SIZE_T &pCodeSize,
		string &pShaderModel, FILETIME &pTimeStamp,
		wstring &pHeaderLine, const wchar_t *shaderType,
		string &foundShaderModel, FILETIME &timeStamp,
		const char *overrideShaderModel)
{
	wchar_t val[MAX_PATH];
	string asmText;
	FILE *fw = NULL;
	string shaderModel = "";
	bool patched = false;
	bool errorOccurred = false;
	HRESULT hr;

	if (!G->EXPORT_HLSL && !G->decompiler_settings.fixSvPosition && !G->decompiler_settings.recompileVs)
		return NULL;

	// Skip?
	swprintf_s(val, MAX_PATH, L"%ls\\%016llx-%ls_bad.txt", G->SHADER_PATH, hash, shaderType);
	if (GetFileAttributes(val) != INVALID_FILE_ATTRIBUTES) {
		LogInfo("    skipping shader marked bad. %S\n", val);
		return NULL;
	}

	// Store HLSL export files in ShaderCache, auto-Fixed shaders in ShaderFixes
	if (G->EXPORT_HLSL >= 1)
		swprintf_s(val, MAX_PATH, L"%ls\\%016llx-%ls_replace.txt", G->SHADER_CACHE_PATH, hash, shaderType);
	else
		swprintf_s(val, MAX_PATH, L"%ls\\%016llx-%ls_replace.txt", G->SHADER_PATH, hash, shaderType);

	// If we can open the file already, it exists, and thus we should skip doing this slow operation again.
	if (GetFileAttributes(val) != INVALID_FILE_ATTRIBUTES)
		return NULL;

	// Disassemble old shader for fixing.
	asmText = BinaryToAsmText(pShaderBytecode, BytecodeLength, false);
	if (asmText.empty()) {
		LogInfo("    disassembly of original shader failed.\n");
		return NULL;
	}

	// Decompile code.
	LogInfo("    creating HLSL representation.\n");

	ParseParameters p;
	p.bytecode = pShaderBytecode;
	p.decompiled = asmText.c_str();
	p.decompiledSize = asmText.size();
	p.ZeroOutput = false;
	p.G = &G->decompiler_settings;
	const string decompiledCode = DecompileBinaryHLSL(p, patched, shaderModel, errorOccurred);
	if (!decompiledCode.size() || errorOccurred)
	{
		LogInfo("    error while decompiling.\n");
		return NULL;
	}

	if ((G->EXPORT_HLSL >= 1) || (G->EXPORT_FIXED && patched))
	{
		errno_t err = wfopen_ensuring_access(&fw, val, L"wb");
		if (err != 0 || !fw)
		{
			LogInfo("    !!! Fail to open replace.txt file: 0x%x\n", err);
			return NULL;
		}

		LogInfo("    storing patched shader to %S\n", val);
		// Save decompiled HLSL code to that new file.
		fwrite(decompiledCode.c_str(), 1, decompiledCode.size(), fw);

		// Now also write the ASM text to the shader file as a set of comments at the bottom.
		// That will make the ASM code the master reference for fixing shaders, and should be more
		// convenient, especially in light of the numerous decompiler bugs we see.
		if (G->EXPORT_HLSL >= 2)
		{
			fprintf_s(fw, "\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ Original ASM ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
			fwrite(asmText.c_str(), 1, asmText.size(), fw);
			fprintf_s(fw, "\n//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");

		}
	}

	// Let's re-compile every time we create a new one, regardless.  Previously this would only re-compile
	// after auto-fixing shaders. This makes shader Decompiler errors more obvious.

	// Way too many obscure interractions in this function, using another
	// temporary variable to not modify anything already here and reduce
	// the risk of breaking it in some subtle way:
	const char *tmpShaderModel;
	char apath[MAX_PATH];

	if (overrideShaderModel)
		tmpShaderModel = overrideShaderModel;
	else
		tmpShaderModel = shaderModel.c_str();

	LogInfo("    compiling fixed HLSL code with shader model %s, size = %Iu\n", tmpShaderModel, decompiledCode.size());

	// TODO: Add #defines for StereoParams and IniParams

	ID3DBlob *pErrorMsgs = nullptr;
	ID3DBlob *pCompiledOutput = NULL;
	// Probably unecessary here since this shader is one we freshly decompiled,
	// but for consistency pass the path here as well so that the standard
	// include handler can correctly handle includes with paths relative to the
	// shader itself:
	wcstombs(apath, val, MAX_PATH);
	hr = D3DCompile(decompiledCode.c_str(), decompiledCode.size(), apath, 0, D3D_COMPILE_STANDARD_FILE_INCLUDE,
		"main", tmpShaderModel, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &pCompiledOutput, &pErrorMsgs);
	LogInfo("    compile result of fixed HLSL shader: %x\n", hr);

	if (LogFile && pErrorMsgs)
	{
		LPVOID errMsg = pErrorMsgs->GetBufferPointer();
		SIZE_T errSize = pErrorMsgs->GetBufferSize();
		LogInfo("--------------------------------------------- BEGIN ---------------------------------------------\n");
		fwrite(errMsg, 1, errSize - 1, LogFile);
		LogInfo("------------------------------------------- HLSL code -------------------------------------------\n");
		fwrite(decompiledCode.c_str(), 1, decompiledCode.size(), LogFile);
		LogInfo("\n---------------------------------------------- END ----------------------------------------------\n");

		// And write the errors to the HLSL file as comments too, as a more convenient spot to see them.
		fprintf_s(fw, "\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ HLSL errors ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
		fwrite(errMsg, 1, errSize - 1, fw);
		fprintf_s(fw, "~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
	}
	if (pErrorMsgs)
		pErrorMsgs->Release();

	// If requested by .ini, also write the newly re-compiled assembly code to the file.  This gives a direct
	// comparison between original ASM, and recompiled ASM.
	if ((G->EXPORT_HLSL >= 3) && pCompiledOutput)
	{
		asmText = BinaryToAsmText(pCompiledOutput->GetBufferPointer(), pCompiledOutput->GetBufferSize(), G->patch_cb_offsets);
		if (asmText.empty())
		{
			LogInfo("    disassembly of recompiled shader failed.\n");
		}
		else
		{
			fprintf_s(fw, "\n\n/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~ Recompiled ASM ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~\n");
			fwrite(asmText.c_str(), 1, asmText.size(), fw);
			fprintf_s(fw, "\n//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/\n");
		}
	}

	if (pCompiledOutput)
	{
		// If the shader has been auto-fixed, return it as the live shader.
		// For just caching shaders, we return zero so it won't affect game visuals.
		if (patched)
		{
			pCodeSize = pCompiledOutput->GetBufferSize();
			pCode = new char[pCodeSize];
			memcpy(pCode, pCompiledOutput->GetBufferPointer(), pCodeSize);
		}
		pCompiledOutput->Release();
		pCompiledOutput = NULL;
	}

	if (fw)
	{
		// Any HLSL compiled shaders are reloading candidates, if moved to ShaderFixes
		FILETIME ftWrite;
		GetFileTime(fw, NULL, NULL, &ftWrite);
		foundShaderModel = shaderModel;
		timeStamp = ftWrite;

		fclose(fw);
	}

	return !!pCode;
}

// Fairly bold new strategy here for ReplaceShader. 
// This is called at launch to replace any shaders that we might want patched to fix problems.
// It would previously use both ShaderCache, and ShaderFixes both to fix shaders, but this is
// problematic in that broken shaders dumped as part of universal cache could be buggy, and generated
// visual anomolies.  Moreover, we don't really want every file to patched, just the ones we need.

// I'm moving to a model where only stuff in ShaderFixes is active, and stuff in ShaderCache is for reference.
// This will allow us to dump and use the ShaderCache for offline fixes, looking for similar fix patterns, and
// also make them live by moving them to ShaderFixes.
// For auto-fixed shaders- rather than leave them in ShaderCache, when they are fixed, we'll move them into 
// ShaderFixes as being live.  

// Only used in CreateXXXShader (Vertex, Pixel, Compute, Geometry, Hull, Domain)

// This whole function is in need of major refactoring. At a quick glance I can
// see several code paths that will leak objects, and in general it is far,
// too long and complex - the human brain has between 5 an 9 (typically 7)
// general purpose registers, but this function requires far more than that to
// understand. I've added comments to a few objects that can leak, but there's
// little value in fixing one or two problems without tackling the whole thing,
// but I need to understand it better before I'm willing to start refactoring
// it. -DarkStarSword
//
// Chapter 6 of the Linux coding style guidelines is worth a read:
//   https://www.kernel.org/doc/Documentation/CodingStyle
//
// In general I (bo3b) agree, but would hesitate to apply a C style guide to kinda/sorta 
// C++ code.  A sort of mix of the linux guide and C++ is Google's Style Guide:
//   https://google.github.io/styleguide/cppguide.html
// Apparently serious C++ programmers hate it, so that must mean it makes things simpler
// and clearer. We could stand to even have just a style template in VS that would
// make everything consistent at a minimum.  I'd say refactoring this sucker is
// higher value though.
//
// I hate to make a bad thing worse, but I need to return yet another parameter here, 
// the string read from the first line of the HLSL file.  This the logical place for
// it because the file is already open and read into memory.

char* HackerDevice::_ReplaceShaderFromShaderFixes(UINT64 hash, const wchar_t *shaderType, const void *pShaderBytecode,
	SIZE_T BytecodeLength, SIZE_T &pCodeSize, string &foundShaderModel, FILETIME &timeStamp,
	wstring &headerLine, const char *overrideShaderModel)
{
	foundShaderModel = "";
	timeStamp = { 0 };

	char *pCode = 0;

	if (!G->SHADER_PATH[0] || !G->SHADER_CACHE_PATH[0])
		return NULL;

	// Export every original game shader as a .bin file.
	if (G->EXPORT_BINARY)
		ExportOrigBinary(hash, shaderType, pShaderBytecode, BytecodeLength);

	// Export every shader seen as an ASM text file.
	if (G->EXPORT_SHADERS)
		CreateAsmTextFile(G->SHADER_CACHE_PATH, hash, shaderType, pShaderBytecode, BytecodeLength, G->patch_cb_offsets);


	// Read the binary compiled shaders, as previously cached shaders.  This is how
	// fixes normally ship, so that we just load previously compiled/assembled shaders.
	if (LoadBinaryShaders(hash, shaderType, pCode, pCodeSize, foundShaderModel, timeStamp))
		return pCode;

	// Load previously created HLSL shaders, but only from ShaderFixes.
	if (ReplaceHLSLShader(hash, shaderType, pShaderBytecode, BytecodeLength, overrideShaderModel,
				pCode, pCodeSize, foundShaderModel, timeStamp, headerLine)) {
		return pCode;
	}

	// If still not found, look for replacement ASM text shaders.
	if (ReplaceASMShader(hash, shaderType, pShaderBytecode, BytecodeLength,
				pCode, pCodeSize, foundShaderModel, timeStamp, headerLine)) {
		return pCode;
	}

	if (DecompileAndPossiblyPatchShader(hash, shaderType, pShaderBytecode, BytecodeLength,
				pCode, pCodeSize, foundShaderModel, timeStamp, headerLine,
				shaderType, foundShaderModel, timeStamp, overrideShaderModel)) {
		return pCode;
	}

	return NULL;
}

// This function handles shaders replaced from ShaderFixes at load time with or
// without hunting.
//
// When hunting is disabled we don't save off the original shader unless we
// determine that we need it for depth or partner filtering.  These shaders are
// not candidates for the auto patch engine.
//
// When hunting is enabled we always save off the original shader because the
// answer to "do we need the original?" is "...maybe?"
template <class ID3D11Shader,
	 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
			 __in const void *pShaderBytecode,
			 __in SIZE_T BytecodeLength,
			 __in_opt ID3D11ClassLinkage *pClassLinkage,
			 __out_opt ID3D11Shader **ppShader)
	 >
HRESULT HackerDevice::ReplaceShaderFromShaderFixes(UINT64 hash,
		const void *pShaderBytecode, SIZE_T BytecodeLength,
		ID3D11ClassLinkage *pClassLinkage, ID3D11Shader **ppShader,
		const wchar_t *shaderType)
{
	ShaderOverrideMap::iterator override;
	const char *overrideShaderModel = NULL;
	SIZE_T replaceShaderSize;
	string shaderModel;
	wstring headerLine;
	FILETIME ftWrite;
	HRESULT hr = E_FAIL;

	// Check if the user has overridden the shader model:
	override = lookup_shaderoverride(hash);
	if (override != G->mShaderOverrideMap.end()) {
		if (override->second.model[0])
			overrideShaderModel = override->second.model;
	}

	char *replaceShader = _ReplaceShaderFromShaderFixes(hash, shaderType,
			pShaderBytecode, BytecodeLength, replaceShaderSize,
			shaderModel, ftWrite, headerLine, overrideShaderModel);
	if (!replaceShader)
		return E_FAIL;

	// Create the new shader.
	LogDebug("    HackerDevice::Create%lsShader.  Device: %p\n", shaderType, this);

	*ppShader = NULL; // Appease the static analysis gods
	hr = (_orig->*OrigCreateShader)(replaceShader, replaceShaderSize, pClassLinkage, ppShader);
	if (FAILED(hr)) {
		LogInfo("    error replacing shader.\n");
		goto out_delete;
	}

	CleanupShaderMaps(*ppShader);

	LogInfo("    shader successfully replaced.\n");

	if (G->hunting) {
		// Hunting mode:  keep byteCode around for possible replacement or marking
		ID3DBlob* blob;
		hr = D3DCreateBlob(BytecodeLength, &blob);
		if (SUCCEEDED(hr)) {
			// We save the *original* shader bytecode, not the replaced shader,
			// because we will use this in CopyToFixes and ShaderRegex in the
			// event that the shader is deleted.
			memcpy(blob->GetBufferPointer(), pShaderBytecode, blob->GetBufferSize());
			EnterCriticalSectionPretty(&G->mCriticalSection);
			RegisterForReload(*ppShader, hash, shaderType, shaderModel, pClassLinkage, blob, ftWrite, headerLine, false);
			LeaveCriticalSection(&G->mCriticalSection);
		}
	}

	// FIXME: We have some very similar data structures that we should merge together:
	// mReloadedShaders and mOriginalShader.
	KeepOriginalShader<ID3D11Shader, OrigCreateShader>
		(hash, shaderType, *ppShader, pShaderBytecode, BytecodeLength, pClassLinkage);

out_delete:
	delete replaceShader;
	return hr;
}

// This function handles shaders that were *NOT* replaced from ShaderFixes
//
// When hunting is disabled we don't save off the original shader unless we
// determine that we need it for for deferred analysis in the auto patch
// engine. These are not candidates for depth or partner filtering since that
// would require a ShaderOverride and a manually patched shader (ok,
// technically we could with an auto patched shader, but those are deprecated
// features - don't encourage them!)
//
// When hunting is enabled we always save off the original shader because the
// answer to "do we need the original?" is "...maybe?"
template <class ID3D11Shader,
	 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
			 __in const void *pShaderBytecode,
			 __in SIZE_T BytecodeLength,
			 __in_opt ID3D11ClassLinkage *pClassLinkage,
			 __out_opt ID3D11Shader **ppShader)
	 >
HRESULT HackerDevice::ProcessShaderNotFoundInShaderFixes(UINT64 hash,
		const void *pShaderBytecode, SIZE_T BytecodeLength,
		ID3D11ClassLinkage *pClassLinkage, ID3D11Shader **ppShader,
		const wchar_t *shaderType)
{
	HRESULT hr;

	*ppShader = NULL; // Appease the static analysis gods
	hr = (_orig->*OrigCreateShader)(pShaderBytecode, BytecodeLength, pClassLinkage, ppShader);
	if (FAILED(hr))
		return hr;

	CleanupShaderMaps(*ppShader);

	// When in hunting mode, make a copy of the original binary, regardless.  This can be replaced, but we'll at least
	// have a copy for every shader seen. If we are performing any sort of deferred shader replacement, such as pipline
	// state analysis we always need to keep a copy of the original bytecode for later analysis. For now the shader
	// regex engine counts as deferred, though that may change with optimisations in the future.
	if (G->hunting || !shader_regex_groups.empty()) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
			ID3DBlob* blob;
			hr = D3DCreateBlob(BytecodeLength, &blob);
			if (SUCCEEDED(hr)) {
				memcpy(blob->GetBufferPointer(), pShaderBytecode, blob->GetBufferSize());
				RegisterForReload(*ppShader, hash, shaderType, "bin", pClassLinkage, blob, {0}, L"", true);

				// Also add the original shader to the original shaders
				// map so that if it is later replaced marking_mode =
				// original and depth buffer filtering will work:
				if (lookup_original_shader(*ppShader) == end(G->mOriginalShaders)) {
					// Since we are both returning *and* storing this we need to
					// bump the refcount to 2, otherwise it could get freed and we
					// may get a crash later in RevertMissingShaders, especially
					// easy to expose with the auto shader patching engine
					// and reverting shaders:
					(*ppShader)->AddRef();
					G->mOriginalShaders[*ppShader] = *ppShader;
				}
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	return hr;
}

bool HackerDevice::NeedOriginalShader(UINT64 hash)
{
	ShaderOverride *shaderOverride;
	ShaderOverrideMap::iterator i;

	if (G->hunting && (G->marking_mode == MarkingMode::ORIGINAL || G->config_reloadable || G->show_original_enabled))
		return true;

	i = lookup_shaderoverride(hash);
	if (i == G->mShaderOverrideMap.end())
		return false;
	shaderOverride = &i->second;

	if ((shaderOverride->depth_filter == DepthBufferFilter::DEPTH_ACTIVE) ||
		(shaderOverride->depth_filter == DepthBufferFilter::DEPTH_INACTIVE)) {
		return true;
	}

	return false;
}

// This function ensures that a shader handle is expunged from all our shader
// maps. Ideally we would call this when the shader is released, but since we
// don't wrap or hook that call we can't do that. Instead, we call it just
// after any CreateXXXShader call - at that time we know the handle was
// previously invalid and is now valid, but we haven't used it yet.
//
// This is a big hammer, and we could probably cut this down, but I want to
// make very certain that we don't have any other unusual sequences that could
// lead to us using stale entries (e.g. suppose an application called
// XXGetShader() and retrieved a shader 3DMigoto had set, then later called
// XXSetShader() - we would look up that handle, and if that handle had been
// reused we might end up trying to replace it). This fixes an issue where we
// could sometimes mistakingly revert one shader to an unrelated shader on F10:
//
//   https://github.com/bo3b/3Dmigoto/issues/86
//
void CleanupShaderMaps(ID3D11DeviceChild *handle)
{
	if (!handle)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	{
		ShaderMap::iterator i = lookup_shader_hash(handle);
		if (i != G->mShaders.end()) {
			LogInfo("Shader handle %p reused, previous hash was: %016llx\n", handle, i->second);
			G->mShaders.erase(i);
		}
	}

	{
		ShaderReloadMap::iterator i = lookup_reloaded_shader(handle);
		if (i != G->mReloadedShaders.end()) {
			LogInfo("Shader handle %p reused, found in mReloadedShaders\n", handle);
			if (i->second.replacement)
				i->second.replacement->Release();
			if (i->second.byteCode)
				i->second.byteCode->Release();
			if (i->second.linkage)
				i->second.linkage->Release();
			G->mReloadedShaders.erase(i);
		}
	}

	{
		ShaderReplacementMap::iterator i = lookup_original_shader(handle);
		if (i != G->mOriginalShaders.end()) {
			LogInfo("Shader handle %p reused, releasing previous original shader\n", handle);
			i->second->Release();
			G->mOriginalShaders.erase(i);
		}
	}

	LeaveCriticalSection(&G->mCriticalSection);
}

// Keep the original shader around if it may be needed by a filter in a
// [ShaderOverride] section, or if hunting is enabled and either the
// marking_mode=original, or reload_config support is enabled
template <class ID3D11Shader,
	 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
			 __in const void *pShaderBytecode,
			 __in SIZE_T BytecodeLength,
			 __in_opt ID3D11ClassLinkage *pClassLinkage,
			 __out_opt ID3D11Shader **ppShader)
	 >
void HackerDevice::KeepOriginalShader(UINT64 hash, const wchar_t *shaderType,
		ID3D11Shader *pShader,
		const void *pShaderBytecode,
		SIZE_T BytecodeLength,
		ID3D11ClassLinkage *pClassLinkage)
{
	ID3D11Shader *originalShader = NULL;
	HRESULT hr;

	if (!NeedOriginalShader(hash))
		return;

	LogInfoW(L"    keeping original shader for filtering: %016llx-%ls\n", hash, shaderType);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		hr = (_orig->*OrigCreateShader)(pShaderBytecode, BytecodeLength, pClassLinkage, &originalShader);
		CleanupShaderMaps(originalShader);
		if (SUCCEEDED(hr))
			G->mOriginalShaders[pShader] = originalShader;

		// Unlike the *other* code path in CreateShader that can also
		// fill out this structure, we do *not* bump the refcount on
		// the originalShader here since we are *only* storing it, not
		// also returning it to the game.

	LeaveCriticalSection(&G->mCriticalSection);
}

#pragma region IUnknown

ULONG STDMETHODCALLTYPE HackerDevice::AddRef()
{
	CriticalSectionGuard(&G->mCriticalSection);

	const ULONG ref_orig = _orig->AddRef();
	const ULONG ref = InterlockedIncrement(&_ref);
	//LogDebug("[HackerDevice]: AddRef(%p) -> ref=%lu ref_orig=%lu (this=%p@%p)", this, ref, ref_orig, this, _orig);
	return ref;
}

ULONG STDMETHODCALLTYPE HackerDevice::Release()
{
	void* const wrapper = this;
	ID3D11Device1* const orig = _orig;
	LONG ref = 0;

	HRESULT unregister_hr = S_OK;
	bool unregister_attempted = false;

	{
		CriticalSectionGuard(&G->mCriticalSection);

		ref = InterlockedDecrement(&_ref);

		if (ref == 0 && mRegistered)
		{
			HackerDevice* registered = nullptr;
			UINT size = sizeof(registered);

			if (SUCCEEDED(orig->GetPrivateData(__uuidof(HackerDevice), &size, &registered)) &&
				size == sizeof(registered) &&
				registered == this)
			{
				unregister_attempted = true;
				unregister_hr = orig->SetPrivateData(__uuidof(HackerDevice), 0, nullptr);
			}

			mRegistered = false;
		}
	}

	if (unregister_attempted && FAILED(unregister_hr))
	{
		COM_LOG_ERROR("[HackerDevice][UNREGISTER_FAILED]: hr=0x%08X (this=%p@%p)",
			static_cast<unsigned int>(unregister_hr), wrapper, orig);
	}

	if (ref != 0)
	{
		const ULONG ref_orig = orig->Release();
		//LogDebug("[HackerDevice]: Release(%p) -> ref=%ld ref_orig=%lu (this=%p@%p)\n", wrapper, ref, ref_orig, wrapper, orig);
		return static_cast<ULONG>(ref);
	}

	// The destructor may release the immediate context wrapper.
	delete this;

	const ULONG ref_orig = orig->Release();

	COM_LOG_INFO("[HackerDevice][DESTROY]: ref=0 ref_orig=%lu (this=%p@%p)", ref_orig, wrapper, orig);

	return 0;
}

// If called with IDXGIDevice, that's the game trying to access the original DXGIFactory to 
// get access to the swap chain.  We need to return a HackerDXGIDevice so that we can get 
// access to that swap chain.
// 
// This is the 'secret' path to getting the DXGIFactory and thus the swap chain, without
// having to go direct to DXGI calls. As described:
// https://msdn.microsoft.com/en-us/library/windows/desktop/bb174535(v=vs.85).aspx
//
// This technique is used in Mordor for sure, and very likely others.
//
// Next up, it seems that we also need to handle a QueryInterface(IDXGIDevice1), as
// WatchDogs uses that call.  Another oddity: this device is called to return the
// same device. ID3D11Device->QueryInterface(ID3D11Device).  No idea why, but we
// need to return our wrapped version.
// 
// 1-4-18: No longer using this technique, we have a direct hook on CreateSwapChain,
// which will catch all variants. But leaving documentation for awhile.

// New addition, we need to also look for QueryInterface casts to different types.
// In Dragon Age, it seems clear that they are upcasting their ID3D11Device to an
// ID3D11Device1, and if we don't wrap that, we have an object leak where they can bypass us.
//
// Initial call needs to be LogDebug, because this is otherwise far to chatty in the
// log.  That can be kind of misleading, so careful with missing log info. To
// keep it consistent, all normal cases will be LogDebug, error states are LogInfo.

HRESULT STDMETHODCALLTYPE HackerDevice::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj)
	{
		LogDebug("[HackerDevice]: QueryInterface(%s) -> NULL_OUTPUT_POINTER (hr=0x%08X via=error this=%p@%p)\n",
			NameFromIID(riid).c_str(), static_cast<unsigned int>(E_POINTER), this, _orig);
		return E_POINTER;
	}

	*ppvObj = nullptr;

	if (riid == __uuidof(HackerDevice))
	{
		AddRef();
		*ppvObj = this;
		LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=wrapper this=%p@%p)\n",
			NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(S_OK), this, _orig);
		return S_OK;
	}

	// Do not proxy calls coming from DXGI
	// The 'IDXGIOutput1::DuplicateOutput' implementation for example queries the device, then gets the adapter from the device and attempts to call an internal function on that adapter object, which crashes if it is the proxied object
	extern std::filesystem::path get_system_path();
	if (HMODULE return_module = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(_ReturnAddress()), &return_module) &&
		return_module == GetModuleHandleW((get_system_path() / L"dxgi.dll").c_str()))
	{
		HRESULT hr = _orig->QueryInterface(riid, ppvObj);
		LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=dxgi_original this=%p@%p)\n",
			NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(hr), this, _orig);
		return hr;
	}

	if (check_and_upgrade_interface(riid))
	{
		// The Microsoft Media Foundation library unfortunately checks that the device pointers of the different D3D11 video interfaces it uses match
		// Since the D3D11 video interfaces ('ID3D11VideoContext' etc.) are not hooked, they return a pointer to the original device when queried via 'GetDevice', rather than this proxy one
		// To make things work, return a pointer to the original device here too, but only when video support is enabled and therefore it is possible this device was created by the Microsoft Media Foundation library
		if (riid == __uuidof(ID3D11Device) &&
			_orig->GetCreationFlags() & D3D11_CREATE_DEVICE_VIDEO_SUPPORT)
		{
			_orig->AddRef();
			*ppvObj = _orig;
			LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=video_original this=%p@%p)\n",
				NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(S_OK), this, _orig);
		}
		else
		{
			AddRef();
			if (riid == __uuidof(ID3D11Device1))
				*ppvObj = static_cast<ID3D11Device1*>(this);
			else
				*ppvObj = static_cast<ID3D11Device*>(this);
			LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=wrapper this=%p@%p)\n",
				NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(S_OK), this, _orig);
		}
		return S_OK;
	}

	// Note: Objects must have an identity, so use DXGIDevice for IID_IUnknown
	// See https://docs.microsoft.com/windows/desktop/com/rules-for-implementing-queryinterface
	if (DXGIDevice::check_and_upgrade_interface(riid))
	{
		AddRef();
		*ppvObj = static_cast<IDXGIDevice1*>(this);
		LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=dxgi_wrapper this=%p@%p)\n",
			NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(S_OK), this, _orig);
		return S_OK;
	}

	// Interface ID to query the original object from a proxy object
	if (riid == IID_UnwrappedObject)
	{
		_orig->AddRef();
		*ppvObj = _orig;
		LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=unwrapped_original this=%p@%p)\n",
			NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(S_OK), this, _orig);
		return S_OK;
	}

	//if (riid == __uuidof(ID3D11On12Device) ||  // {85611E73-70A9-490E-9614-A9E302777904}
	//	riid == __uuidof(ID3D11On12Device1) || // {BDB64DF4-EA2F-4C70-B861-AAAB1258BB5D}
	//	riid == __uuidof(ID3D11On12Device2))   // {DC90F331-4740-43FA-866E-67F12CB58223}
	//{
	//	if (_d3d11on12_device != nullptr)
	//		return _d3d11on12_device->QueryInterface(riid, ppvObj);
	//	else
	//		return E_NOINTERFACE;
	//}

	if (riid == __uuidof(ID3D11Device2) ||
		riid == __uuidof(ID3D11Device3) ||
		riid == __uuidof(ID3D11Device4) ||
		riid == __uuidof(ID3D11Device5))
	{
		LogDebug("[HackerDevice]: QueryInterface(%s) -> NOT_IMPLEMENTED (hr=0x%08X via=blocked this=%p@%p)\n",
			NameFromIID(riid).c_str(), static_cast<unsigned int>(E_NOINTERFACE), this, _orig);
		return E_NOINTERFACE;
	}

	// Unimplemented interfaces:
	//   ID3D11Debug        {79CF2233-7536-4948-9D36-1E4692DC5760}
	//   ID3D11InfoQueue    {6543DBB6-1B48-42F5-AB82-E97EC74326F6}
	//   ID3D11Multithread  {9B7E4E00-342C-4106-A19F-4F2704F689F0}
	//   ID3D11VideoDevice  {10EC4D5B-975A-4689-B9E4-D0AAC30FE333}
	//   ID3D11VideoDevice1 {29DA1D51-1321-4454-804B-F5FC9F861F0F}
	//   ID3D11VideoDevice2 {59C0CB01-35F0-4A70-8F67-87905C906A53}

	HRESULT hr = _orig->QueryInterface(riid, ppvObj);
	LogDebug("[HackerDevice]: QueryInterface(%s) -> %p (hr=0x%08X via=original this=%p@%p)\n",
		NameFromIID(riid).c_str(), *ppvObj, static_cast<unsigned int>(hr), this, _orig);

	return hr;
}

#pragma endregion IUnknown

#pragma region ID3D11Device

// These are the boilerplate routines that are necessary to pass through any calls to these
// to Direct3D.  Since Direct3D does not have proper objects, we can't rely on super class calls.

HRESULT STDMETHODCALLTYPE HackerDevice::CreateUnorderedAccessView(ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc, ID3D11UnorderedAccessView **ppUAView)
{
	if (pDesc) {
		TextureOverrideMatches matches;

		find_texture_overrides_for_resource(pResource, &matches, NULL);

		if (!matches.empty()) {
			TextureOverride* textureOverride = NULL;
			int override_num_elements = -1;

			for (unsigned i = 0; i < matches.size(); i++) {
				textureOverride = matches[i];
				if (textureOverride->override_num_elements > override_num_elements) {
					override_num_elements = textureOverride->override_num_elements - pDesc->Buffer.FirstElement;
				}
			}

			if (override_num_elements != -1 && pDesc->Buffer.NumElements < override_num_elements) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC pNewDesc = *pDesc;
				pNewDesc.Buffer.NumElements = override_num_elements;
				//LogOverlayW(LOG_INFO, L"UAV resized: %d->%d\n", pDesc->Buffer.NumElements, override_num_elements);
				return _orig->CreateUnorderedAccessView(pResource, &pNewDesc, ppUAView);
			}
		}
	}

	return _orig->CreateUnorderedAccessView(pResource, pDesc, ppUAView);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateRenderTargetView(ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC *pDesc, ID3D11RenderTargetView **ppRTView)
{
	LogDebug("HackerDevice::CreateRenderTargetView(%s@%p)\n", type_name(this), this);
	return _orig->CreateRenderTargetView(pResource, pDesc, ppRTView);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDepthStencilView(ID3D11Resource *pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D11DepthStencilView **ppDepthStencilView)
{
	LogDebug("HackerDevice::CreateDepthStencilView(%s@%p)\n", type_name(this), this);
	return _orig->CreateDepthStencilView(pResource, pDesc, ppDepthStencilView);
}

#pragma region InputLayout Helpers

HRESULT HackerDevice::CreateInputLayoutInternal(const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs, UINT NumElements, const void* pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, uint64_t hash, HackerInputLayout** ppLayout)
{
	if (!ppLayout)
		return E_INVALIDARG;

	*ppLayout = nullptr;

	ID3D11InputLayout* orig = nullptr;
	HRESULT hr = _orig->CreateInputLayout(pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength, &orig);

	if (FAILED(hr))
	{
		LogDebug("  Native CreateInputLayout failed: result=%x orig=%p\n", hr, orig);
		return hr;
	}

	if (SUCCEEDED(hr) && !orig)
	{
		LogDebug("  Native CreateInputLayout returned success with null layout\n");
		return E_FAIL;
	}

	try
	{
		auto* layout = new HackerInputLayout(orig, pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength, hash);

		orig = nullptr;
		*ppLayout = layout;

		LogDebug("  New input layout handle=%p hash=%016llx\n", layout, hash);
		return S_OK;
	}
	catch (const std::bad_alloc&)
	{
		LogDebug("  EXCEPTION: std::bad_alloc creating input layout (NumElements=%u BytecodeLength=%zu hash=%016llx orig=%p)\n",
			NumElements, BytecodeLength, hash, orig);
		orig->Release();
		return E_OUTOFMEMORY;
	}
	catch (const std::exception& e)
	{
		LogDebug("  EXCEPTION: %s creating input layout (NumElements=%u BytecodeLength=%zu hash=%016llx orig=%p)\n",
			e.what(), NumElements, BytecodeLength, hash, orig);
		orig->Release();
		return E_FAIL;
	}
	catch (...)
	{
		LogDebug("  EXCEPTION: unknown exception creating input layout (NumElements=%u BytecodeLength=%zu hash=%016llx orig=%p)\n",
			NumElements, BytecodeLength, hash, orig);
		orig->Release();
		return E_FAIL;
	}
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateCustomInputLayout(const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements, const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout **ppInputLayout)
{
	LogDebug("HackerDevice::CreateCustomInputLayout(%s@%p) called ppInputLayout=%p pShaderSignature=%p BytecodeLength=%zu\n",
		type_name(this), this, ppInputLayout, pShaderBytecodeWithInputSignature, BytecodeLength);

	if (!ppInputLayout)
		return E_INVALIDARG;

	*ppInputLayout = nullptr;

	const uint64_t hash = CalculateInputLayoutHash(pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength);

	HackerInputLayout* cached = FindCachedInputLayout(hash);

	if (cached)
	{
		*ppInputLayout = cached;
		LogDebug("  Cached custom layout handle=%p hash=%016llx\n", cached, hash);
		return S_OK;
	}

	HackerInputLayout* layout = nullptr;
	HRESULT hr = CreateInputLayoutInternal(pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength, hash, &layout);

	if (FAILED(hr))
		return hr;

	CacheInputLayout(hash, layout);
	*ppInputLayout = layout;

	LogDebug("  New custom layout handle=%p hash=%016llx\n", layout, hash);
	return S_OK;
}

#pragma endregion InputLayout Helpers

HRESULT STDMETHODCALLTYPE HackerDevice::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements, const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout **ppInputLayout)
{
	LogDebug("HackerDevice::CreateInputLayout(%s@%p) called ppInputLayout=%p pShaderSignature=%p BytecodeLength=%zu\n",
		type_name(this), this, ppInputLayout, pShaderBytecodeWithInputSignature, BytecodeLength);

	if (!ppInputLayout)
	{
		// Preserve the native API's validation-only behavior.
		return _orig->CreateInputLayout(pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength, nullptr);
	}

	*ppInputLayout = nullptr;

	HackerInputLayout* layout = nullptr;
	HRESULT hr = CreateInputLayoutInternal(pInputElementDescs, NumElements, pShaderBytecodeWithInputSignature, BytecodeLength, 0, &layout);

	if (SUCCEEDED(hr))
		*ppInputLayout = layout;

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateClassLinkage(ID3D11ClassLinkage **ppLinkage)
{
	return _orig->CreateClassLinkage(ppLinkage);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateBlendState(const D3D11_BLEND_DESC *pBlendStateDesc, ID3D11BlendState **ppBlendState)
{
	return _orig->CreateBlendState(pBlendStateDesc, ppBlendState);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *pDepthStencilDesc, ID3D11DepthStencilState **ppDepthStencilState)
{
	return _orig->CreateDepthStencilState(pDepthStencilDesc, ppDepthStencilState);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateSamplerState(const D3D11_SAMPLER_DESC *pSamplerDesc, ID3D11SamplerState **ppSamplerState)
{
	return _orig->CreateSamplerState(pSamplerDesc, ppSamplerState);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateQuery(const D3D11_QUERY_DESC *pQueryDesc, ID3D11Query **ppQuery)
{
	HRESULT hr = _orig->CreateQuery(pQueryDesc, ppQuery);
	if (G->hunting && SUCCEEDED(hr) && ppQuery && *ppQuery)
		G->mQueryTypes[*ppQuery] = AsyncQueryType::QUERY;
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreatePredicate(const D3D11_QUERY_DESC *pPredicateDesc, ID3D11Predicate **ppPredicate)
{
	HRESULT hr = _orig->CreatePredicate(pPredicateDesc, ppPredicate);
	if (G->hunting && SUCCEEDED(hr) && ppPredicate && *ppPredicate)
		G->mQueryTypes[*ppPredicate] = AsyncQueryType::PREDICATE;
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateCounter(const D3D11_COUNTER_DESC *pCounterDesc, ID3D11Counter **ppCounter)
{
	HRESULT hr = _orig->CreateCounter(pCounterDesc, ppCounter);
	if (G->hunting && SUCCEEDED(hr) && ppCounter && *ppCounter)
		G->mQueryTypes[*ppCounter] = AsyncQueryType::COUNTER;
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void **ppResource)
{
	return _orig->OpenSharedResource(hResource, ReturnedInterface, ppResource);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport)
{
	return _orig->CheckFormatSupport(Format, pFormatSupport);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels)
{
	return _orig->CheckMultisampleQualityLevels(Format, SampleCount, pNumQualityLevels);
}

void STDMETHODCALLTYPE HackerDevice::CheckCounterInfo(D3D11_COUNTER_INFO *pCounterInfo)
{
	return _orig->CheckCounterInfo(pCounterInfo);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CheckCounter(const D3D11_COUNTER_DESC *pDesc, D3D11_COUNTER_TYPE *pType, UINT *pActiveCounters, LPSTR szName, UINT *pNameLength, LPSTR szUnits, UINT *pUnitsLength, LPSTR szDescription, UINT *pDescriptionLength)
{
	return _orig->CheckCounter(pDesc, pType, pActiveCounters, szName, pNameLength, szUnits,
		pUnitsLength, szDescription, pDescriptionLength);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CheckFeatureSupport(D3D11_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize)
{
	return _orig->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize);
}

HRESULT STDMETHODCALLTYPE HackerDevice::GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData)
{
	return _orig->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE HackerDevice::SetPrivateData(REFGUID guid, UINT DataSize, const void *pData)
{
	return _orig->SetPrivateData(guid, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE HackerDevice::SetPrivateDataInterface(REFGUID guid, const IUnknown *pData)
{
	LogInfo("HackerDevice::SetPrivateDataInterface(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());

	return _orig->SetPrivateDataInterface(guid, pData);
}

// Doesn't seem like any games use this, but might be something we need to
// return only DX11.

D3D_FEATURE_LEVEL STDMETHODCALLTYPE HackerDevice::GetFeatureLevel()
{
	D3D_FEATURE_LEVEL featureLevel = _orig->GetFeatureLevel();

	LogDebug("HackerDevice::GetFeatureLevel(%s@%p) returns FeatureLevel:%x\n", type_name(this), this, featureLevel);
	return featureLevel;
}

UINT STDMETHODCALLTYPE HackerDevice::GetCreationFlags()
{
	return _orig->GetCreationFlags();
}

HRESULT STDMETHODCALLTYPE HackerDevice::GetDeviceRemovedReason()
{
	return _orig->GetDeviceRemovedReason();
}

HRESULT STDMETHODCALLTYPE HackerDevice::SetExceptionMode(UINT RaiseFlags)
{
	return _orig->SetExceptionMode(RaiseFlags);
}

UINT STDMETHODCALLTYPE HackerDevice::GetExceptionMode()
{
	return _orig->GetExceptionMode();
}



// -----------------------------------------------------------------------------------------------

static bool check_texture_override_iteration(TextureOverride *textureOverride)
{
	if (textureOverride->iterations.empty())
		return true;

	std::vector<int>::iterator k = textureOverride->iterations.begin();
	int currentIteration = textureOverride->iterations[0] = textureOverride->iterations[0] + 1;
	LogInfo("  current iteration = %d\n", currentIteration);

	while (++k != textureOverride->iterations.end()) {
		if (currentIteration == *k)
			return true;
	}

	LogInfo("  override skipped\n");
	return false;
}

// Template specialisations to override resource descriptions.
// TODO: Refactor this to use common code with CustomResource.
// TODO: Add overrides for BindFlags since they can affect the stereo mode.
// Maybe MiscFlags as well in case we need to do something like forcing a
// buffer to be unstructured to allow it to be steroised when
// StereoFlagsDX10=0x000C000.

template <typename DescType>
static void override_resource_desc_common_2d_3d(DescType *desc, TextureOverride *textureOverride)
{
	if (textureOverride->format != -1) {
		LogInfo("  setting custom format to %d\n", textureOverride->format);
		desc->Format = (DXGI_FORMAT) textureOverride->format;
	}

	if (textureOverride->width != -1) {
		LogInfo("  setting custom width to %d\n", textureOverride->width);
		desc->Width = textureOverride->width;
	}

	if (textureOverride->width_multiply != 1.0f) {
		desc->Width = (UINT)(desc->Width * textureOverride->width_multiply);
		LogInfo("  multiplying custom width by %f to %d\n", textureOverride->width_multiply, desc->Width);
	}

	if (textureOverride->height != -1) {
		LogInfo("  setting custom height to %d\n", textureOverride->height);
		desc->Height = textureOverride->height;
	}

	if (textureOverride->height_multiply != 1.0f) {
		desc->Height = (UINT)(desc->Height * textureOverride->height_multiply);
		LogInfo("  multiplying custom height by %f to %d\n", textureOverride->height_multiply, desc->Height);
	}
}

static void override_resource_desc(D3D11_BUFFER_DESC *desc, TextureOverride *textureOverride) {
	if (textureOverride->override_byte_width != -1) {
		if (desc->ByteWidth < textureOverride->override_byte_width) {
			LogInfo("  resizing buffer: %d->%d\n", desc->ByteWidth, textureOverride->override_byte_width);
			//LogOverlayW(LOG_WARNING, L"Buffer resized: %d->%d\n - [%s]\n", desc->ByteWidth, textureOverride->override_byte_width, textureOverride->ini_section.c_str());
			desc->ByteWidth = textureOverride->override_byte_width;
		}
	}
}
static void override_resource_desc(D3D11_TEXTURE1D_DESC *desc, TextureOverride *textureOverride) {}
static void override_resource_desc(D3D11_TEXTURE2D_DESC *desc, TextureOverride *textureOverride)
{
	override_resource_desc_common_2d_3d(desc, textureOverride);
}
static void override_resource_desc(D3D11_TEXTURE3D_DESC *desc, TextureOverride *textureOverride)
{
	override_resource_desc_common_2d_3d(desc, textureOverride);
}

template <typename DescType>
static const DescType* process_texture_override(uint32_t hash,
		const DescType *origDesc,
		DescType *newDesc)
{
	TextureOverrideMatches matches;
	TextureOverride *textureOverride = NULL;
	const DescType* ret = origDesc;
	unsigned i;

	find_texture_overrides(hash, origDesc, &matches, NULL);

	if (origDesc && !matches.empty()) {
		// There is at least one matching texture override, which means
		// we may possibly be altering the resource description. Make a
		// copy of it and adjust the return pointer to the copy:
		*newDesc = *origDesc;
		ret = newDesc;

		// We go through each matching texture override applying any
		// resource description and stereo mode overrides. The texture
		// overrides with higher priorities come later in the list, so
		// if there are any conflicts they will override the earlier
		// lower priority ones.
		for (i = 0; i < matches.size(); i++) {
			textureOverride = matches[i];

			if (LogFile) {
				char buf[256];
				StrResourceDesc(buf, 256, origDesc);
				LogInfo("  %S matched resource with hash=%08x %s\n",
						textureOverride->ini_section.c_str(), hash, buf);
			}

			if (!check_texture_override_iteration(textureOverride))
				continue;
			override_resource_desc(newDesc, textureOverride);
		}
	}

	return ret;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateBuffer(const D3D11_BUFFER_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Buffer **ppBuffer)
{
	D3D11_BUFFER_DESC newDesc;
	const D3D11_BUFFER_DESC *pNewDesc = NULL;

	LogDebug("HackerDevice::CreateBuffer called\n");
	if (pDesc)
		LogDebugResourceDesc(pDesc);

	// Create hash from the raw buffer data if available, but also include
	// the pDesc data as a unique fingerprint for a buffer.
	uint32_t data_hash = 0, hash = 0;
	if (pInitialData && pInitialData->pSysMem && pDesc)
		hash = data_hash = crc32c_hw(hash, pInitialData->pSysMem, pDesc->ByteWidth);
	if (pDesc)
		hash = crc32c_hw(hash, pDesc, sizeof(D3D11_BUFFER_DESC));

	// Override custom settings?
	pNewDesc = process_texture_override(hash, pDesc, &newDesc);

	LockResourceCreationMode();
	HRESULT hr = _orig->CreateBuffer(pNewDesc, pInitialData, ppBuffer);
	UnlockResourceCreationMode();

	if (hr == S_OK && ppBuffer && *ppBuffer)
	{
		EnterCriticalSectionPretty(&G->mResourcesLock);
			ResourceHandleInfo *handle_info = &G->mResources[*ppBuffer];
			new ResourceReleaseTracker(*ppBuffer);
			handle_info->type = D3D11_RESOURCE_DIMENSION_BUFFER;
			handle_info->hash = hash;
			handle_info->orig_hash = hash;
			handle_info->data_hash = data_hash;

			// XXX: This is only used for hash tracking, which we
			// don't enable for buffers for performance reasons:
			// if (pDesc)
			//	memcpy(&handle_info->descBuf, pDesc, sizeof(D3D11_BUFFER_DESC));

		LeaveCriticalSection(&G->mResourcesLock);
		EnterCriticalSectionPretty(&G->mCriticalSection);
			// For stat collection and hash contamination tracking:
			if (G->hunting && pDesc) {
				G->mResourceInfo[hash] = *pDesc;
				G->mResourceInfo[hash].initial_data_used_in_hash = !!data_hash;
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateTexture1D(const D3D11_TEXTURE1D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture1D **ppTexture1D)
{
	D3D11_TEXTURE1D_DESC newDesc;
	const D3D11_TEXTURE1D_DESC *pNewDesc = NULL;
	uint32_t data_hash, hash;

	LogDebug("HackerDevice::CreateTexture1D called\n");
	if (pDesc)
		LogDebugResourceDesc(pDesc);

	hash = data_hash = CalcTexture1DDataHash(pDesc, pInitialData);
	if (pDesc)
		hash = crc32c_hw(hash, pDesc, sizeof(D3D11_TEXTURE1D_DESC));
	LogDebug("  InitialData = %p, hash = %08lx\n", pInitialData, hash);

	// Override custom settings?
	pNewDesc = process_texture_override(hash, pDesc, &newDesc);

	LockResourceCreationMode();
	HRESULT hr = _orig->CreateTexture1D(pNewDesc, pInitialData, ppTexture1D);
	UnlockResourceCreationMode();

	if (hr == S_OK && ppTexture1D && *ppTexture1D)
	{
		EnterCriticalSectionPretty(&G->mResourcesLock);
			ResourceHandleInfo *handle_info = &G->mResources[*ppTexture1D];
			new ResourceReleaseTracker(*ppTexture1D);
			handle_info->type = D3D11_RESOURCE_DIMENSION_TEXTURE1D;
			handle_info->hash = hash;
			handle_info->orig_hash = hash;
			handle_info->data_hash = data_hash;

			// TODO: For hash tracking if we ever need it for Texture1Ds:
			// if (pDesc)
			// 	memcpy(&handle_info->desc1D, pDesc, sizeof(D3D11_TEXTURE1D_DESC));
		LeaveCriticalSection(&G->mResourcesLock);
		EnterCriticalSectionPretty(&G->mCriticalSection);

			// For stat collection and hash contamination tracking:
			if (G->hunting && pDesc) {
				G->mResourceInfo[hash] = *pDesc;
				G->mResourceInfo[hash].initial_data_used_in_hash = !!data_hash;
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}
	return hr;
}

static bool heuristic_could_be_possible_resolution(unsigned width, unsigned height)
{
	// Exclude very small resolutions:
	if (width < 640 || height < 480)
		return false;

	// Assume square textures are not a resolution, like 3D Vision:
	if (width == height)
		return false;

	// Special case for WATCH_DOGS2 1.09.154 update, which creates 16384 x 4096
	// shadow maps on ultra that are mistaken for the resolution. I don't
	// think that 4 is ever a valid aspect radio, so exclude it:
	if (width == height * 4)
		return false;

	return true;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateTexture2D(const D3D11_TEXTURE2D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture2D **ppTexture2D)
{
	D3D11_TEXTURE2D_DESC newDesc;
	const D3D11_TEXTURE2D_DESC *pNewDesc = NULL;

	LogDebug("HackerDevice::CreateTexture2D called with parameters\n");
	if (pDesc)
		LogDebugResourceDesc(pDesc);
	if (pInitialData && pInitialData->pSysMem)
	{
		LogDebugNoNL("  pInitialData = %p->%p, SysMemPitch: %u, SysMemSlicePitch: %u ",
			pInitialData, pInitialData->pSysMem, pInitialData->SysMemPitch, pInitialData->SysMemSlicePitch);
		const uint8_t* hex = static_cast<const uint8_t*>(pInitialData->pSysMem);
		for (size_t i = 0; i < 16; i++)
			LogDebugNoNL(" %02hX", hex[i]);
		LogDebug("\n");
	}

	// Rectangular depth stencil textures of at least 640x480 may indicate
	// the game's resolution, for games that upscale to their swap chains:
	if (pDesc &&
		(pDesc->BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
		G->mResolutionInfo.from == GetResolutionFrom::DEPTH_STENCIL &&
		heuristic_could_be_possible_resolution(pDesc->Width, pDesc->Height))
	{
		G->mResolutionInfo.width = pDesc->Width;
		G->mResolutionInfo.height = pDesc->Height;
		LogInfo("Got resolution from depth/stencil buffer: %ix%i\n",
			G->mResolutionInfo.width, G->mResolutionInfo.height);
	}

	// Hash based on raw texture data
	// TODO: Wrap these texture objects and return them to the game.
	//  That would avoid the hash lookup later.

	// We are using both pDesc and pInitialData if it exists.  Even in the 
	// pInitialData=0 case, we still need to make a hash, as these are often
	// hashes that are created on the fly, filled in later. So, even though all
	// we have to go on is the easily duplicated pDesc, we'll still use it and
	// accept that we might get collisions.

	// Also, we see duplicate hashes happen, sort-of collisions.  These don't
	// happen because of hash miscalculation, they are literally exactly the
	// same data. Like a fully black texture screen size, shows up multiple times
	// and calculates to same hash.
	// We also see the handle itself get reused. That suggests that maybe we ought
	// to be tracking Release operations as well, and removing them from the map.

	uint32_t data_hash, hash;
	hash = data_hash = CalcTexture2DDataHash(pDesc, pInitialData);
	if (pDesc)
		hash = CalcTexture2DDescHash(hash, pDesc);
	LogDebug("  InitialData = %p, hash = %08lx\n", pInitialData, hash);

	// Override custom settings?
	pNewDesc = process_texture_override(hash, pDesc, &newDesc);

	// Actual creation:
	LockResourceCreationMode();
	HRESULT hr = _orig->CreateTexture2D(pNewDesc, pInitialData, ppTexture2D);
	UnlockResourceCreationMode();

	if (ppTexture2D) LogDebug("  returns result = %x, handle = %p\n", hr, *ppTexture2D);

	// Register texture. Every one seen.
	if (hr == S_OK && ppTexture2D)
	{
		D3D11_TEXTURE2D_DESC actualDesc = {};
		(*ppTexture2D)->GetDesc(&actualDesc);

		EnterCriticalSectionPretty(&G->mResourcesLock);
			ResourceHandleInfo *handle_info = &G->mResources[*ppTexture2D];
			new ResourceReleaseTracker(*ppTexture2D);
			handle_info->type = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
			handle_info->hash = hash;
			handle_info->orig_hash = hash;
			handle_info->data_hash = data_hash;
			handle_info->InitializeSubresourceTracking(actualDesc.MipLevels, actualDesc.ArraySize, pInitialData != nullptr);
			if (pDesc)
				memcpy(&handle_info->desc2D, pDesc, sizeof(D3D11_TEXTURE2D_DESC));
		LeaveCriticalSection(&G->mResourcesLock);

		EnterCriticalSectionPretty(&G->mCriticalSection);
			if (G->hunting && pDesc) {
				G->mResourceInfo[hash] = *pDesc;
				G->mResourceInfo[hash].initial_data_used_in_hash = !!data_hash;
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateTexture3D(const D3D11_TEXTURE3D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture3D **ppTexture3D)
{
	D3D11_TEXTURE3D_DESC newDesc;
	const D3D11_TEXTURE3D_DESC *pNewDesc = NULL;

	LogInfo("HackerDevice::CreateTexture3D called with parameters\n");
	if (pDesc)
		LogDebugResourceDesc(pDesc);
	if (pInitialData && pInitialData->pSysMem) {
		LogInfo("  pInitialData = %p->%p, SysMemPitch: %u, SysMemSlicePitch: %u\n",
			pInitialData, pInitialData->pSysMem, pInitialData->SysMemPitch, pInitialData->SysMemSlicePitch);
	}

	// Rectangular depth stencil textures of at least 640x480 may indicate
	// the game's resolution, for games that upscale to their swap chains:
	if (pDesc && (pDesc->BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
		G->mResolutionInfo.from == GetResolutionFrom::DEPTH_STENCIL &&
		heuristic_could_be_possible_resolution(pDesc->Width, pDesc->Height)) {
		G->mResolutionInfo.width = pDesc->Width;
		G->mResolutionInfo.height = pDesc->Height;
		LogInfo("Got resolution from depth/stencil buffer: %ix%i\n",
			G->mResolutionInfo.width, G->mResolutionInfo.height);
	}

	// Create hash code from raw texture data and description.
	// Initial data is optional, so we might have zero data to add to the hash there.
	uint32_t data_hash, hash;
	hash = data_hash = CalcTexture3DDataHash(pDesc, pInitialData);
	if (pDesc)
		hash = CalcTexture3DDescHash(hash, pDesc);
	LogInfo("  InitialData = %p, hash = %08lx\n", pInitialData, hash);

	// Override custom settings?
	pNewDesc = process_texture_override(hash, pDesc, &newDesc);

	LockResourceCreationMode();
	HRESULT hr = _orig->CreateTexture3D(pNewDesc, pInitialData, ppTexture3D);
	UnlockResourceCreationMode();

	// Register texture.
	if (hr == S_OK && ppTexture3D)
	{
		EnterCriticalSectionPretty(&G->mResourcesLock);
			ResourceHandleInfo *handle_info = &G->mResources[*ppTexture3D];
			new ResourceReleaseTracker(*ppTexture3D);
			handle_info->type = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
			handle_info->hash = hash;
			handle_info->orig_hash = hash;
			handle_info->data_hash = data_hash;
			if (pDesc)
				memcpy(&handle_info->desc3D, pDesc, sizeof(D3D11_TEXTURE3D_DESC));
		LeaveCriticalSection(&G->mResourcesLock);
		EnterCriticalSectionPretty(&G->mCriticalSection);
			if (G->hunting && pDesc) {
				G->mResourceInfo[hash] = *pDesc;
				G->mResourceInfo[hash].initial_data_used_in_hash = !!data_hash;
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	LogInfo("  returns result = %x\n", hr);

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateShaderResourceView(ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc, ID3D11ShaderResourceView **ppSRView)
{
	LogDebug("HackerDevice::CreateShaderResourceView called\n");

	HRESULT hr = _orig->CreateShaderResourceView(pResource, pDesc, ppSRView);

	// Check for depth buffer view.
	if (hr == S_OK && G->ZBufferHashToInject && ppSRView)
	{
		EnterCriticalSectionPretty(&G->mResourcesLock);
		unordered_map<ID3D11Resource *, ResourceHandleInfo>::iterator i = lookup_resource_handle_info(pResource);
		if (i != G->mResources.end() && i->second.hash == G->ZBufferHashToInject)
		{
			LogInfo("  resource view of z buffer found: handle = %p, hash = %08lx\n", *ppSRView, i->second.hash);

			mZBufferResourceView = *ppSRView;
		}
		LeaveCriticalSection(&G->mResourcesLock);
	}

	LogDebug("  returns result = %x\n", hr);

	return hr;
}

// Whitelist bytecode sections for the bytecode hash. This should include any
// section that clearly makes the shader different from another near identical
// shader such that they are not compatible with one another, such as the
// bytecode itself as well as the input/output/patch constant signatures.
//
// It should not include metadata that might change for a reason other than the
// shader being changed. In particular, it should not include the compiler
// version (in the RDEF section), which may change if the developer upgrades
// their build environment, or debug information that includes the directory on
// the developer's machine that the shader was compiled from (in the SDBG
// section). The STAT section is also intentionally not included because it
// contains nothing useful.
//
// The RDEF section may arguably be useful to compromise between this and a
// hash of the entire shader - it includes the compiler version, which makes it
// a bad idea to hash, BUT it also includes the reflection information such as
// variable names which arguably might be useful to distinguish between
// otherwise identical shaders. However I don't think there is much advantage
// of that over just hashing the full shader, and in some cases we might like
// to ignore variable name changes, so it seems best to skip it.
static const char* hash_whitelisted_sections[] = {
	"SHDR", "SHEX",         // Bytecode
	"ISGN",         "ISG1", // Input signature
	"PCSG",         "PSG1", // Patch constant signature
	"OSGN", "OSG5", "OSG1", // Output signature
};

static uint32_t hash_shader_bytecode(struct dxbc_header *header, SIZE_T BytecodeLength)
{
	uint32_t *offsets = (uint32_t*)((char*)header + sizeof(struct dxbc_header));
	struct section_header *section;
	unsigned i, j;
	uint32_t hash = 0;

	if (BytecodeLength < sizeof(struct dxbc_header) + header->num_sections*sizeof(uint32_t))
		return 0;

	for (i = 0; i < header->num_sections; i++) {
		section = (struct section_header*)((char*)header + offsets[i]);
		if (BytecodeLength < (char*)section - (char*)header + sizeof(struct section_header) + section->size)
			return 0;

		for (j = 0; j < ARRAYSIZE(hash_whitelisted_sections); j++) {
			if (!strncmp(section->signature, hash_whitelisted_sections[j], 4))
				hash = crc32c_hw(hash, (char*)section + sizeof(struct section_header), section->size);
		}
	}

	return hash;
}

static UINT64 hash_shader(const void *pShaderBytecode, SIZE_T BytecodeLength)
{
	UINT64 hash = 0;
	struct dxbc_header *header = (struct dxbc_header *)pShaderBytecode;

	if (BytecodeLength < sizeof(struct dxbc_header))
		goto fnv;

	switch (G->shader_hash_type) {
		case ShaderHashType::FNV:
fnv:
			hash = fnv_64_buf(pShaderBytecode, BytecodeLength);
			LogInfo("       FNV hash = %016I64x\n", hash);
			break;

		case ShaderHashType::EMBEDDED:
			// Confirmed with dx11shaderanalyse that the hash
			// embedded in the file is as md5sum would have printed
			// it (that is - if md5sum used the same obfuscated
			// message size padding), so read it as big-endian so
			// that we print it the same way for consistency.
			//
			// Endian bug: _byteswap_uint64 is unconditional, but I
			// don't want to pull in all of winsock just for ntohl,
			// and since we are only targetting x86... meh.
			hash = _byteswap_uint64(header->hash[0] | (UINT64)header->hash[1] << 32);
			LogInfo("  Embedded hash = %016I64x\n", hash);
			break;

		case ShaderHashType::BYTECODE:
			hash = hash_shader_bytecode(header, BytecodeLength);
			if (!hash)
				goto fnv;
			LogInfo("  Bytecode hash = %016I64x\n", hash);
			break;
	}

	return hash;
}

static void CacheShaderBindings(uint64_t hash, const void* pShaderBytecode, SIZE_T BytecodeLength)
{
	{
		CriticalSectionGuard(&G->mShaderBindingsLock);

		if (G->mShaderBindingsCache.find(hash) != G->mShaderBindingsCache.end())
		{
			LogDebug("  Skipped parsing %016I64x shader bindings from bytecode (already cached).\n", hash);
			return;
		}
	}

	ShaderBindings bindings{};

	const bool parsed = get_shader_bindings_from_bytecode( pShaderBytecode, BytecodeLength, &bindings);

	{
		CriticalSectionGuard(&G->mShaderBindingsLock);

		// Another thread may have inserted it while we were parsing.
		std::pair<std::unordered_map<uint64_t, ShaderBindings>::iterator, bool > result = G->mShaderBindingsCache.emplace(hash, std::move(bindings));

		if (!result.second)
		{
			// Another thread won the race.
			LogDebug("  Shader bindings %016I64x were cached concurrently.\n", hash);
			return;
		}

		if (!parsed)
		{
			LogInfo("  Failed to parse %016I64x shader bindings from bytecode.\n", hash);
		}
		else
		{
			LogDebug("  Cached %016I64x shader bindings (parsed from bytecode).\n", hash);
		}
	}
}

// C++ function template of common code shared by all CreateXXXShader functions:
template <class ID3D11Shader,
	 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
			 __in const void *pShaderBytecode,
			 __in SIZE_T BytecodeLength,
			 __in_opt ID3D11ClassLinkage *pClassLinkage,
			 __out_opt ID3D11Shader **ppShader)
	 >
HRESULT STDMETHODCALLTYPE HackerDevice::CreateShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11Shader **ppShader, const wchar_t *shaderType)
{
	HRESULT hr;
	UINT64 hash;

	if (!ppShader || !pShaderBytecode) {
		// Let DX worry about the error code
		return (_orig->*OrigCreateShader)(pShaderBytecode, BytecodeLength, pClassLinkage, ppShader);
	}

	// Calculate hash
	hash = hash_shader(pShaderBytecode, BytecodeLength);

	//constexpr int iterations = 10000;
	//auto start = std::chrono::steady_clock::now();
	//for (int i = 0; i < iterations; ++i)
	//{
	CacheShaderBindings(hash, pShaderBytecode, BytecodeLength);
	//}
	//auto end = std::chrono::steady_clock::now();
	//const double total_ms = std::chrono::duration<double, std::milli>(end - start).count();
	//const double avg_ns = total_ms * 1'000'000.0 / iterations;
	//LogInfo("  CacheShaderBindings: %.2f ns/call (%.2f ms total, %d iterations)\n",
	//	avg_ns, total_ms, iterations);

	hr = ReplaceShaderFromShaderFixes<ID3D11Shader, OrigCreateShader>
		(hash, pShaderBytecode, BytecodeLength, pClassLinkage,
		 ppShader, shaderType);

	if (hr != S_OK) {
		hr = ProcessShaderNotFoundInShaderFixes<ID3D11Shader, OrigCreateShader>
			(hash, pShaderBytecode, BytecodeLength, pClassLinkage,
			 ppShader, shaderType);
	}

	if (hr == S_OK) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
			G->mShaders[*ppShader] = hash;
			LogDebugW(L"    %ls: handle = %p, hash = %016I64x\n", shaderType, *ppShader, hash);
		LeaveCriticalSection(&G->mCriticalSection);
	}

	LogInfo("  returns result = %x, handle = %p\n", hr, *ppShader);

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11VertexShader **ppVertexShader)
{
	LogInfo("HackerDevice::CreateVertexShader called with BytecodeLength = %Iu, handle = %p, ClassLinkage = %p\n", BytecodeLength, pShaderBytecode, pClassLinkage);

	return CreateShader<ID3D11VertexShader, &ID3D11Device::CreateVertexShader>
			(pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader, L"vs");
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11GeometryShader **ppGeometryShader)
{
	LogInfo("HackerDevice::CreateGeometryShader called with BytecodeLength = %Iu, handle = %p\n", BytecodeLength, pShaderBytecode);

	return CreateShader<ID3D11GeometryShader, &ID3D11Device::CreateGeometryShader>
			(pShaderBytecode, BytecodeLength, pClassLinkage, ppGeometryShader, L"gs");
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateGeometryShaderWithStreamOutput(const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY *pSODeclaration, UINT NumEntries, const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream, ID3D11ClassLinkage *pClassLinkage, ID3D11GeometryShader **ppGeometryShader)
{
	LogInfo("HackerDevice::CreateGeometryShaderWithStreamOutput called.\n");

	// TODO: This is another call that can create geometry and/or vertex
	// shaders - hook them up and allow them to be overridden as well.
	//
	// Until then, a shader created here never passes through CreateShader(),
	// so it gets no hash in G->mShaders and no cached bindings.
	// Everything keyed off that lookup passes it by: hunting never sees it,
	// and neither [ShaderOverride] nor ShaderFixes applies to it.
	// The buffers it writes are reachable from the command list as so0..3,
	// the only handle a fix has on a stream output pass.

	HRESULT hr = _orig->CreateGeometryShaderWithStreamOutput(pShaderBytecode, BytecodeLength, pSODeclaration,
		NumEntries, pBufferStrides, NumStrides, RasterizedStream, pClassLinkage, ppGeometryShader);
	LogInfo("  returns result = %x, handle = %p\n", hr, (ppGeometryShader ? *ppGeometryShader : NULL));

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11PixelShader **ppPixelShader)
{
	LogInfo("HackerDevice::CreatePixelShader called with BytecodeLength = %Iu, handle = %p, ClassLinkage = %p\n", BytecodeLength, pShaderBytecode, pClassLinkage);

	return CreateShader<ID3D11PixelShader, &ID3D11Device::CreatePixelShader>
			(pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader, L"ps");
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11HullShader **ppHullShader)
{
	LogInfo("HackerDevice::CreateHullShader called with BytecodeLength = %Iu, handle = %p\n", BytecodeLength, pShaderBytecode);

	return CreateShader<ID3D11HullShader, &ID3D11Device::CreateHullShader>
			(pShaderBytecode, BytecodeLength, pClassLinkage, ppHullShader, L"hs");
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11DomainShader **ppDomainShader)
{
	LogInfo("HackerDevice::CreateDomainShader called with BytecodeLength = %Iu, handle = %p\n", BytecodeLength, pShaderBytecode);

	return CreateShader<ID3D11DomainShader, &ID3D11Device::CreateDomainShader>
			(pShaderBytecode, BytecodeLength, pClassLinkage, ppDomainShader, L"ds");
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11ComputeShader **ppComputeShader)
{
	LogInfo("HackerDevice::CreateComputeShader called with BytecodeLength = %Iu, handle = %p\n", BytecodeLength, pShaderBytecode);

	return CreateShader<ID3D11ComputeShader, &ID3D11Device::CreateComputeShader>
			(pShaderBytecode, BytecodeLength, pClassLinkage, ppComputeShader, L"cs");
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateRasterizerState(const D3D11_RASTERIZER_DESC *pRasterizerDesc, ID3D11RasterizerState **ppRasterizerState)
{
	HRESULT hr;

	if (pRasterizerDesc) LogDebug("HackerDevice::CreateRasterizerState called with\n"
		"  FillMode = %d, CullMode = %d, DepthBias = %d, DepthBiasClamp = %f, SlopeScaledDepthBias = %f,\n"
		"  DepthClipEnable = %d, ScissorEnable = %d, MultisampleEnable = %d, AntialiasedLineEnable = %d\n",
		pRasterizerDesc->FillMode, pRasterizerDesc->CullMode, pRasterizerDesc->DepthBias, pRasterizerDesc->DepthBiasClamp,
		pRasterizerDesc->SlopeScaledDepthBias, pRasterizerDesc->DepthClipEnable, pRasterizerDesc->ScissorEnable,
		pRasterizerDesc->MultisampleEnable, pRasterizerDesc->AntialiasedLineEnable);

	if (G->SCISSOR_DISABLE && pRasterizerDesc && pRasterizerDesc->ScissorEnable)
	{
		LogDebug("  disabling scissor mode.\n");
		const_cast<D3D11_RASTERIZER_DESC*>(pRasterizerDesc)->ScissorEnable = FALSE;
	}

	hr = _orig->CreateRasterizerState(pRasterizerDesc, ppRasterizerState);

	LogDebug("  returns result = %x\n", hr);
	return hr;
}

// This method creates a Context, and we want to return a wrapped/hacker
// version as the result. The method signature requires an 
// ID3D11DeviceContext, but we return our HackerContext.

// A deferred context is for multithreading part of the drawing. 

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDeferredContext(UINT ContextFlags, ID3D11DeviceContext **ppDeferredContext)
{
	LogInfo("HackerDevice::CreateDeferredContext(%s@%p) called with flags = %#x, ptr:%p\n", 
		type_name(this), this, ContextFlags, ppDeferredContext);

	HRESULT hr = _orig->CreateDeferredContext(ContextFlags, ppDeferredContext);
	if (FAILED(hr))
	{
		LogInfo("  failed result = %x for %p\n", hr, ppDeferredContext);
		return hr;
	}

	if (ppDeferredContext != nullptr && *ppDeferredContext != nullptr)
	{
		analyse_iunknown(*ppDeferredContext);

		ID3D11DeviceContext1* origContext1 = nullptr;
		HRESULT res = (*ppDeferredContext)->QueryInterface(IID_PPV_ARGS(&origContext1));

		if (SUCCEEDED(res))
			(*ppDeferredContext)->Release();
		else
			origContext1 = reinterpret_cast<ID3D11DeviceContext1*>(*ppDeferredContext);

		HackerContext* hackerContext = HackerContext::Create(_orig, origContext1, this, false);

		if (hackerContext == nullptr)
		{
			origContext1->Release();
			*ppDeferredContext = nullptr;
			return E_OUTOFMEMORY;
		}

		*ppDeferredContext = hackerContext;
		LogInfo("  created HackerContext(%s@%p) wrapping deferred context %p\n", type_name(hackerContext), hackerContext, origContext1);
	}

	LogInfo("  returns result = %x for %p\n", hr, *ppDeferredContext);
	return hr;
}

// A variant where we want to return a HackerContext instead of the
// real one.  Creating a new HackerContext is not correct here, because we 
// need to provide the one created originally with the device.

// This is a main way to get the context when you only have the device.
// There is only one immediate context per device, so if they are requesting
// it, we need to return them the HackerContext.
// 
// It is apparently possible for poorly written games to call this function
// with null as the ppImmediateContext. This not an optional parameter, and
// that call makes no sense, but apparently happens if they pass null to
// CreateDeviceAndSwapChain for ImmediateContext.  A bug in an older SDK.
// WatchDogs seems to do this. 
// 
// Also worth noting here is that by not calling through to GetImmediateContext
// we did not properly account for references.
// "The GetImmediateContext method increments the reference count of the immediate context by one. "
//
// Fairly common to see this called all the time, so switching to LogDebug for
// this as a way to trim down normal log.

void STDMETHODCALLTYPE HackerDevice::GetImmediateContext(ID3D11DeviceContext **ppImmediateContext)
{
	LogDebug("HackerDevice::GetImmediateContext(%s@%p) called with:%p\n",
		type_name(this), this, ppImmediateContext);

	if (ppImmediateContext == nullptr)
	{
		LogInfo("  *** no return possible, nullptr input.\n");
		return;
	}

	if (FAILED(EnsureImmediateContext()))
	{
		LogInfo("*** HackerContext missing at HackerDevice::GetImmediateContext\n");
		*ppImmediateContext = nullptr;
		return;
	}

	mHackerContext->AddRef();
	*ppImmediateContext = static_cast<ID3D11DeviceContext*>(mHackerContext);
	LogDebug("  returns handle = %p\n", *ppImmediateContext);
}

#pragma endregion ID3D11Device

#pragma region ID3D11Device1

void STDMETHODCALLTYPE HackerDevice::GetImmediateContext1(ID3D11DeviceContext1 **ppImmediateContext)
{
	LogInfo("HackerDevice::GetImmediateContext1(%s@%p) called with:%p\n",
		type_name(this), this, ppImmediateContext);

	if (ppImmediateContext == nullptr)
	{
		LogInfo("  *** no return possible, nullptr input.\n");
		return;
	}

	if (FAILED(EnsureImmediateContext()))
	{
		LogInfo("*** HackerContext1 missing at HackerDevice::GetImmediateContext1\n");
		*ppImmediateContext = nullptr;
		return;
	}

	mHackerContext->AddRef();
	*ppImmediateContext = static_cast<ID3D11DeviceContext1*>(mHackerContext);
	LogInfo("  returns handle = %p\n", *ppImmediateContext);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDeferredContext1(UINT ContextFlags, ID3D11DeviceContext1 **ppDeferredContext)
{
	LogInfo("HackerDevice::CreateDeferredContext1(%s@%p) called with flags = %#x, ptr:%p\n",
		type_name(this), this, ContextFlags, ppDeferredContext);

	HRESULT hr = _orig->CreateDeferredContext1(ContextFlags, ppDeferredContext);
	if (FAILED(hr))
	{
		LogInfo("  failed result = %x for %p\n", hr, ppDeferredContext);
		return hr;
	}

	if (ppDeferredContext != nullptr && *ppDeferredContext != nullptr)
	{
		analyse_iunknown(*ppDeferredContext);

		ID3D11DeviceContext1* origContext1 = *ppDeferredContext;
		HackerContext* hackerContext = HackerContext::Create(_orig, origContext1, this, false);

		if (hackerContext == nullptr)
		{
			origContext1->Release();
			*ppDeferredContext = nullptr;
			return E_OUTOFMEMORY;
		}

		*ppDeferredContext = hackerContext;

		LogInfo("  created HackerContext(%s@%p) wrapping deferred context %p\n", type_name(hackerContext), hackerContext, origContext1);
	}

	LogInfo("  returns result = %x for %p\n", hr, *ppDeferredContext);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateBlendState1(const D3D11_BLEND_DESC1 *pBlendStateDesc, ID3D11BlendState1 **ppBlendState)
{
	return _orig->CreateBlendState1(pBlendStateDesc, ppBlendState);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateRasterizerState1(const D3D11_RASTERIZER_DESC1 *pRasterizerDesc, ID3D11RasterizerState1 **ppRasterizerState)
{
	return _orig->CreateRasterizerState1(pRasterizerDesc, ppRasterizerState);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateDeviceContextState(UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion, REFIID EmulatedInterface, D3D_FEATURE_LEVEL *pChosenFeatureLevel, ID3DDeviceContextState **ppContextState)
{
	return _orig->CreateDeviceContextState(Flags, pFeatureLevels, FeatureLevels, SDKVersion, EmulatedInterface, pChosenFeatureLevel, ppContextState);
}

HRESULT STDMETHODCALLTYPE HackerDevice::OpenSharedResource1(HANDLE hResource, REFIID returnedInterface, void **ppResource)
{
	return _orig->OpenSharedResource1(hResource, returnedInterface, ppResource);
}

HRESULT STDMETHODCALLTYPE HackerDevice::OpenSharedResourceByName(LPCWSTR lpName, DWORD dwDesiredAccess, REFIID returnedInterface, void **ppResource)
{
	return _orig->OpenSharedResourceByName(lpName, dwDesiredAccess, returnedInterface, ppResource);
}

#pragma endregion ID3D11Device1

