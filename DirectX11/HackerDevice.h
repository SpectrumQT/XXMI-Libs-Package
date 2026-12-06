#pragma once

#include <unordered_map>

#include <d3d11_1.h>
#include <INITGUID.h>

#include "dxgi_device.hpp"

#include "HackerContext.h"
#include "HackerSwapChain.h"

// {83FFD841-A5C9-46F4-8109-BC259558FEF4}
DEFINE_GUID(IID_HackerDevice,
0x83ffd841, 0xa5c9, 0x46f4, 0x81, 0x9, 0xbc, 0x25, 0x95, 0x58, 0xfe, 0xf4);

// Forward declaration to allow circular reference between HackerContext and HackerDevice. 
// We need this to allow each to reference the other as needed.

class HackerContext;
class HackerSwapChain;


// 1-6-18:  Current approach will be to only create one level of wrapping,
// specifically HackerDevice and HackerContext, based on the ID3D11Device1,
// and ID3D11DeviceContext1.  ID3D11Device1/ID3D11DeviceContext1 is supported
// on Win7+platform_update, and thus is a superset of what we need.  By
// using the highest level object supported, we can kill off a lot of conditional
// code that just complicates things. 
//
// The ID3D11Device1 will be supported on all OS except Win7 minus the 
// platform_update.  In that scenario, we will save a reference to the 
// ID3D11Device object instead, but store it and wrap it in HackerDevice.
// 
// Specifically decided to not name everything *1, because frankly that is 
// was an awful choice on Microsoft's part to begin with.  Meaningless number
// completely unrelated to version/revision or functionality.  Bad.
// We will use the *1 notation for object names that are specific types,
// like the mOrigDevice1 to avoid misleading types.
//
// Any HackerDevice will be the superset object ID3D11Device1 in all cases
// except for Win7 missing the evil platform_update.

// Hierarchy:
//  HackerDevice <- ID3D11Device1 <- ID3D11Device <- IUnknown

class DECLSPEC_UUID("83FFD841-A5C9-46F4-8109-BC259558FEF4") HackerDevice : public DXGIDevice, public ID3D11Device1
{
private:
	ID3D11Device1* _orig;
	ID3D11DeviceContext1 *mOrigContext1 = nullptr;
	LONG _ref = 1;

	HackerContext *mHackerContext;
	HackerSwapChain *mHackerSwapChain;
	std::unordered_map<uint64_t, HackerInputLayout*> mInputLayoutCache;

	bool mRegistered = false;

	bool TryAddRef(ULONG* ref_after = nullptr, ULONG* orig_ref_after = nullptr);
	static HackerDevice* Lookup(IUnknown * device);
	HRESULT Initialize();
	HRESULT EnsureImmediateContext();

	// Utility routines
	char *_ReplaceShaderFromShaderFixes(UINT64 hash, const wchar_t *shaderType, const void *pShaderBytecode,
		SIZE_T BytecodeLength, SIZE_T &pCodeSize, string &foundShaderModel, FILETIME &timeStamp,
		wstring &headerLine, const char *overrideShaderModel);

	template <class ID3D11Shader,
		 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
				 __in const void *pShaderBytecode,
				 __in SIZE_T BytecodeLength,
				 __in_opt ID3D11ClassLinkage *pClassLinkage,
				 __out_opt ID3D11Shader **ppShader)
		 >
	HRESULT ReplaceShaderFromShaderFixes(UINT64 hash, const void *pShaderBytecode, SIZE_T BytecodeLength,
		ID3D11ClassLinkage *pClassLinkage, ID3D11Shader **ppShader, const wchar_t *shaderType);

	template <class ID3D11Shader,
		 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
				 __in const void *pShaderBytecode,
				 __in SIZE_T BytecodeLength,
				 __in_opt ID3D11ClassLinkage *pClassLinkage,
				 __out_opt ID3D11Shader **ppShader)
		 >
	HRESULT ProcessShaderNotFoundInShaderFixes(UINT64 hash, const void *pShaderBytecode, SIZE_T BytecodeLength,
			ID3D11ClassLinkage *pClassLinkage, ID3D11Shader **ppShader, const wchar_t *shaderType);

	bool NeedOriginalShader(UINT64 hash);

	template <class ID3D11Shader,
		 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
				 __in const void *pShaderBytecode,
				 __in SIZE_T BytecodeLength,
				 __in_opt ID3D11ClassLinkage *pClassLinkage,
				 __out_opt ID3D11Shader **ppShader)
			 >
	void KeepOriginalShader(UINT64 hash, const wchar_t *shaderType, ID3D11Shader *pShader,
		const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage);

	void CreatePinkHuntingResources();

	// Templates of nearly identical functions
	template <class ID3D11Shader,
		 HRESULT (__stdcall ID3D11Device::*OrigCreateShader)(THIS_
				 __in const void *pShaderBytecode,
				 __in SIZE_T BytecodeLength,
				 __in_opt ID3D11ClassLinkage *pClassLinkage,
				 __out_opt ID3D11Shader **ppShader)
		 >
	STDMETHODIMP CreateShader(THIS_
		/* [annotation] */
		__in  const void *pShaderBytecode,
		/* [annotation] */
		__in  SIZE_T BytecodeLength,
		/* [annotation] */
		__in_opt  ID3D11ClassLinkage *pClassLinkage,
		/* [annotation] */
		__out_opt  ID3D11Shader **ppShader,
		const wchar_t *shaderType);

	HackerInputLayout* FindCachedInputLayout(uint64_t hash);
	void CacheInputLayout(uint64_t hash, HackerInputLayout* layout);
	void ClearInputLayoutCache();
	HRESULT CreateInputLayoutInternal(const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs, UINT NumElements, const void* pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, uint64_t hash, HackerInputLayout** ppLayout);

public:
	ID3D11ShaderResourceView *mZBufferResourceView;
	ID3D11Texture1D *mIniTexture;
	ID3D11ShaderResourceView *mIniResourceView;

	// Returns an AddRef'd HackerDevice.
	// Creates and initializes one when the incoming object is not already associated with a live HackerDevice.
	static HRESULT CreateOrGet(IUnknown* device, HackerDevice** ppHackerDevice, IDXGIAdapter* adapter, IDXGIDevice1* original_dxgi_device);

	HackerDevice(IDXGIAdapter* adapter, IDXGIDevice1* original_dxgi_device, ID3D11Device1* original);
	~HackerDevice();

	HRESULT CreateIniParamResources();
	void Create3DMigotoResources();
	void SetHackerContext(HackerContext *pHackerContext);
	void SetHackerSwapChain(HackerSwapChain *pHackerSwapChain);

	HackerContext* GetHackerContext();
	HackerSwapChain* GetHackerSwapChain();
	ID3D11Device1* GetPassThroughOrigDevice1();
	ID3D11DeviceContext1* GetPassThroughOrigContext1();

	HRESULT STDMETHODCALLTYPE CreateCustomInputLayout(const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs, UINT NumElements, const void* pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout** ppInputLayout);

	#pragma region IUnknown
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override;
	ULONG STDMETHODCALLTYPE AddRef() override;
	ULONG STDMETHODCALLTYPE Release() override;
	#pragma endregion IUnknown

	#pragma region ID3D11Device
	HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Buffer **ppBuffer) override;
	HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture1D **ppTexture1D) override;
	HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture2D **ppTexture2D) override;
	HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture3D **ppTexture3D) override;
	HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc, ID3D11ShaderResourceView **ppSRView) override;
	HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc, ID3D11UnorderedAccessView **ppUAView) override;
	HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC *pDesc, ID3D11RenderTargetView **ppRTView) override;
	HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource *pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D11DepthStencilView **ppDepthStencilView) override;
	HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements, const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout **ppInputLayout) override;
	HRESULT STDMETHODCALLTYPE CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11VertexShader **ppVertexShader) override;
	HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11GeometryShader **ppGeometryShader) override;
	HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D11_SO_DECLARATION_ENTRY *pSODeclaration, UINT NumEntries, const UINT *pBufferStrides, UINT NumStrides, UINT RasterizedStream, ID3D11ClassLinkage *pClassLinkage, ID3D11GeometryShader **ppGeometryShader) override;
	HRESULT STDMETHODCALLTYPE CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11PixelShader **ppPixelShader) override;
	HRESULT STDMETHODCALLTYPE CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11HullShader **ppHullShader) override;
	HRESULT STDMETHODCALLTYPE CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11DomainShader **ppDomainShader) override;
	HRESULT STDMETHODCALLTYPE CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11ComputeShader **ppComputeShader) override;
	HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage **ppLinkage) override;
	HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC *pBlendStateDesc, ID3D11BlendState **ppBlendState) override;
	HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *pDepthStencilDesc, ID3D11DepthStencilState **ppDepthStencilState) override;
	HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC *pRasterizerDesc, ID3D11RasterizerState **ppRasterizerState) override;
	HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC *pSamplerDesc, ID3D11SamplerState **ppSamplerState) override;
	HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC *pQueryDesc, ID3D11Query **ppQuery) override;
	HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC *pPredicateDesc, ID3D11Predicate **ppPredicate) override;
	HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC *pCounterDesc, ID3D11Counter **ppCounter) override;
	HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT ContextFlags, ID3D11DeviceContext **ppDeferredContext) override;
	HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) override;
	HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) override;
	HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels) override;
	void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO *pCounterInfo) override;
	HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC *pDesc, D3D11_COUNTER_TYPE *pType, UINT *pActiveCounters, LPSTR szName, UINT *pNameLength, LPSTR szUnits, UINT *pUnitsLength, LPSTR szDescription, UINT *pDescriptionLength) override;
	HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize) override;
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override;
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override;
	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override;
	D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override;
	UINT STDMETHODCALLTYPE GetCreationFlags() override;
	HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override;
	void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext **ppImmediateContext) override;
	HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT RaiseFlags) override;
	UINT STDMETHODCALLTYPE GetExceptionMode() override;
	#pragma endregion ID3D11Device

	#pragma region ID3D11Device1
	void STDMETHODCALLTYPE GetImmediateContext1(ID3D11DeviceContext1 **ppImmediateContext) override;
	HRESULT STDMETHODCALLTYPE CreateDeferredContext1(UINT ContextFlags, ID3D11DeviceContext1 **ppDeferredContext) override;
	HRESULT STDMETHODCALLTYPE CreateBlendState1(const D3D11_BLEND_DESC1 *pBlendStateDesc, ID3D11BlendState1 **ppBlendState) override;
	HRESULT STDMETHODCALLTYPE CreateRasterizerState1(const D3D11_RASTERIZER_DESC1 *pRasterizerDesc, ID3D11RasterizerState1 **ppRasterizerState) override;
	HRESULT STDMETHODCALLTYPE CreateDeviceContextState(UINT Flags, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, UINT SDKVersion, REFIID EmulatedInterface, D3D_FEATURE_LEVEL *pChosenFeatureLevel, ID3DDeviceContextState **ppContextState) override;
	HRESULT STDMETHODCALLTYPE OpenSharedResource1(HANDLE hResource, REFIID returnedInterface, void **ppResource) override;
	HRESULT STDMETHODCALLTYPE OpenSharedResourceByName(LPCWSTR lpName, DWORD dwDesiredAccess, REFIID returnedInterface, void **ppResource) override;
	#pragma endregion ID3D11Device1

	unsigned short _interface_version = 1;

	bool check_and_upgrade_interface(REFIID riid);
};
