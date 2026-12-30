#include <algorithm>

#include "util.h"

#include "HackerInputLayout.h"

uint64_t CalculateInputLayoutHash(const D3D11_INPUT_ELEMENT_DESC* pElements, UINT numElements, const void* shaderSignature, SIZE_T signatureSize)
{
	uint32_t layoutHash = crc32c_hw(0, &numElements, sizeof(numElements));

	for (UINT i = 0; i < numElements; ++i)
	{
		const D3D11_INPUT_ELEMENT_DESC& element = pElements[i];

		if (element.SemanticName)
		{
			// Normalize semantic name the same way HackerInputLayout does (case-insensitive comparison).
			// Not toupper: that asks for the locale for every letter, of every
			// draw a mod reads its vertices another way for. A piece at a time
			// gives the hash a letter at a time does.
			char upper[64];
			size_t length = 0;

			for (const char* p = element.SemanticName; *p; ++p)
			{
				upper[length++] = (*p >= 'a' && *p <= 'z') ? static_cast<char>(*p - 'a' + 'A') : *p;
				if (length == sizeof(upper))
				{
					layoutHash = crc32c_hw(layoutHash, upper, length);
					length = 0;
				}
			}
			if (length)
				layoutHash = crc32c_hw(layoutHash, upper, length);
		}

		// The six members after the name, which are one after the other
		static_assert(offsetof(D3D11_INPUT_ELEMENT_DESC, InstanceDataStepRate) + sizeof(element.InstanceDataStepRate)
			- offsetof(D3D11_INPUT_ELEMENT_DESC, SemanticIndex) == 6 * sizeof(UINT), "members of D3D11_INPUT_ELEMENT_DESC not packed");
		layoutHash = crc32c_hw(layoutHash, &element.SemanticIndex, 6 * sizeof(UINT));
	}

	uint32_t signatureHash = 0;
	if (shaderSignature && signatureSize)
		signatureHash = crc32c_hw(0, shaderSignature, signatureSize);

	return (static_cast<uint64_t>(signatureHash) << 32) | static_cast<uint64_t>(layoutHash);
}

static UINT element_end(const D3D11_INPUT_ELEMENT_DESC &element, UINT next)
{
	const UINT size = dxgi_format_size(element.Format);
	if (!size)
		return UINT_MAX;
	UINT offset = element.AlignedByteOffset;
	if (offset == D3D11_APPEND_ALIGNED_ELEMENT) {
		const UINT alignment = (std::min)(size, 4u);
		if (next > UINT_MAX - (alignment - 1))
			return UINT_MAX;
		offset = (next + alignment - 1) & ~(alignment - 1);
	}
	return offset <= UINT_MAX - size ? offset + size : UINT_MAX;
}

HackerInputLayout::HackerInputLayout(
	ID3D11InputLayout* orig, const D3D11_INPUT_ELEMENT_DESC* pElements, UINT numElements, const void* shaderSignature, SIZE_T signatureSize, uint64_t hash
) : mOrigLayout(orig)
{
	mElements.resize(numElements);
	mSemanticNames.resize(numElements);

	UINT next = 0;
	for (UINT i = 0; i < numElements; ++i)
	{
		mElements[i] = pElements[i];
		const auto &element = pElements[i];
		const auto slot = element.InputSlot;
		if (slot < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
			auto &slots = element.InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA ? mInstanceSlots : mVertexSlots;
			slots |= 1u << slot;
			if (slot == 1) {
				next = element_end(element, next);
				mUVExtent = (std::max)(mUVExtent, next);
			}
		}

		if (pElements[i].SemanticName)
		{
			mSemanticNames[i] = pElements[i].SemanticName;
			std::transform(mSemanticNames[i].begin(), mSemanticNames[i].end(), mSemanticNames[i].begin(), ::toupper);
			mElements[i].SemanticName = mSemanticNames[i].c_str();
		}
		else
		{
			mElements[i].SemanticName = nullptr;
		}
	}

	mShaderSignature.resize(signatureSize);
	if (signatureSize)
		memcpy(mShaderSignature.data(), shaderSignature, signatureSize);

	mLayoutHash = hash ? hash : CalculateInputLayoutHash(pElements, numElements, shaderSignature, signatureSize);
}

ID3D11InputLayout *HackerInputLayout::SplitBlendLayout(ID3D11Device *device, UINT uvStride)
{
	// Some indexed passes append ushort4 indices and float4 weights to the UV stream.
	// Read both from the same 32-byte blend buffer that produced the replacement pose.
	if (mUVExtent != uvStride + 24)
		return nullptr;
	// Only the device's immediate context uses this cache.
	if (mSplitBlendChecked)
		return mSplitBlend.Get();
	mSplitBlendChecked = true;
	auto elements = mElements;
	bool indices = false, weights = false;
	UINT next = 0;
	for (auto &element : elements) {
		if (element.InputSlot != 1)
			continue;
		next = element_end(element, next);
		if (next <= uvStride)
			continue;
		if (!indices && next == uvStride + 8 && element.Format == DXGI_FORMAT_R16G16B16A16_UINT) {
			indices = true;
			element.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			element.AlignedByteOffset = 16;
		} else if (!weights && next == mUVExtent && element.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) {
			weights = true;
			element.AlignedByteOffset = 0;
		} else {
			return nullptr;
		}
		element.InputSlot = 2;
	}
	if (indices && weights)
		device->CreateInputLayout(elements.data(), GetElementCount(), GetShaderSignature(), GetShaderSignatureSize(), &mSplitBlend);
	return mSplitBlend.Get();
}

HackerInputLayout::~HackerInputLayout()
{
}

ID3D11InputLayout* HackerInputLayout::GetOrigInputLayout() const
{
	return mOrigLayout;
}

const void* HackerInputLayout::GetShaderSignature() const
{
	return mShaderSignature.empty() ? nullptr : mShaderSignature.data();
}

SIZE_T HackerInputLayout::GetShaderSignatureSize() const
{
	return static_cast<SIZE_T>(mShaderSignature.size());
}

UINT HackerInputLayout::GetElementCount() const
{
	return static_cast<UINT>(mElements.size());
}

const D3D11_INPUT_ELEMENT_DESC* HackerInputLayout::GetElements() const
{
	return mElements.data();
}

uint64_t HackerInputLayout::GetLayoutHash() const
{
	return mLayoutHash;
}

#pragma region IUnknown
HRESULT STDMETHODCALLTYPE HackerInputLayout::QueryInterface(REFIID riid, void** ppvObject)
{
	if (!ppvObject)
		return E_POINTER;

	*ppvObject = nullptr;

	if (riid == __uuidof(IUnknown))
	{
		*ppvObject = static_cast<IUnknown*>(static_cast<ID3D11InputLayout*>(this));
	}
	else if (riid == __uuidof(ID3D11DeviceChild))
	{
		*ppvObject = static_cast<ID3D11DeviceChild*>(this);
	}
	else if (riid == __uuidof(ID3D11InputLayout))
	{
		*ppvObject = static_cast<ID3D11InputLayout*>(this);
	}
	else
	{
		return E_NOINTERFACE;
	}

	AddRef();
	return S_OK;
}

ULONG STDMETHODCALLTYPE HackerInputLayout::AddRef()
{
	return ++mRefCount;
}

ULONG STDMETHODCALLTYPE HackerInputLayout::Release()
{
	ULONG ref = --mRefCount;

	if (ref == 0)
	{
		if (mOrigLayout)
			mOrigLayout->Release();
		delete this;
	}

	return ref;
}
#pragma endregion IUnknown

#pragma region ID3D11DeviceChild
void STDMETHODCALLTYPE HackerInputLayout::GetDevice(ID3D11Device** ppDevice)
{
	mOrigLayout->GetDevice(ppDevice);
}

HRESULT STDMETHODCALLTYPE HackerInputLayout::GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData)
{
	return mOrigLayout->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE HackerInputLayout::SetPrivateData(REFGUID guid, UINT DataSize, const void* pData)
{
	return mOrigLayout->SetPrivateData(guid, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE HackerInputLayout::SetPrivateDataInterface(REFGUID guid, const IUnknown* pData)
{
	return mOrigLayout->SetPrivateDataInterface(guid, pData);
}
#pragma endregion ID3D11DeviceChild
