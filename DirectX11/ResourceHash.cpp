#include "ResourceHash.h"

#include <INITGUID.h>
#include "log.h"
#include "util.h"
#include "globals.h"
#include "profiling.h"
#include "overlay.h"

#include <DirectXTex.h>

// Overloaded functions to log any kind of resource description (useful to call
// from templates):

static wstring TexBindFlags(UINT bind_flags)
{
	if (bind_flags)
		return L"bind_flags=\"" + lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)bind_flags) + L"\"";
	return L"bind_flags=0";
}

static wstring TexCPUFlags(UINT cpu_flags)
{
	if (cpu_flags)
		return L"cpu_access_flags=\"" + lookup_enum_bit_names(ResourceCPUAccessFlagNames, (ResourceCPUAccessFlags)cpu_flags) + L"\"";
	return L"cpu_access_flags=0";
}

static wstring TexMiscFlags(UINT misc_flags)
{
	if (misc_flags)
		return L"misc_flags=\"" + lookup_enum_bit_names(ResourceMiscFlagNames, (ResourceMiscFlags)misc_flags) + L"\"";
	return L"misc_flags=0";
}

int StrResourceDesc(char *buf, size_t size, const D3D11_BUFFER_DESC *desc)
{
	return _snprintf_s(buf, size, size, "type=Buffer byte_width=%u "
		"usage=\"%S\" %S %S %S stride=%u",
		desc->ByteWidth, TexResourceUsage(desc->Usage),
		TexBindFlags(desc->BindFlags).c_str(),
		TexCPUFlags(desc->CPUAccessFlags).c_str(),
		TexMiscFlags(desc->MiscFlags).c_str(),
		desc->StructureByteStride);
}

int StrResourceDesc(char *buf, size_t size, const D3D11_TEXTURE1D_DESC *desc)
{
	return _snprintf_s(buf, size, size, "type=Texture1D width=%u mips=%u "
		"array=%u format=\"%s\" usage=\"%S\" %S %S %S",
		desc->Width, desc->MipLevels, desc->ArraySize,
		TexFormatStr(desc->Format), TexResourceUsage(desc->Usage),
		TexBindFlags(desc->BindFlags).c_str(),
		TexCPUFlags(desc->CPUAccessFlags).c_str(),
		TexMiscFlags(desc->MiscFlags).c_str());
}

int StrResourceDesc(char *buf, size_t size, const D3D11_TEXTURE2D_DESC *desc)
{
	return _snprintf_s(buf, size, size, "type=Texture2D width=%u height=%u mips=%u "
		"array=%u format=\"%s\" msaa=%u "
		"msaa_quality=%u usage=\"%S\" %S %S %S",
		desc->Width, desc->Height, desc->MipLevels, desc->ArraySize,
		TexFormatStr(desc->Format), desc->SampleDesc.Count,
		desc->SampleDesc.Quality, TexResourceUsage(desc->Usage),
		TexBindFlags(desc->BindFlags).c_str(),
		TexCPUFlags(desc->CPUAccessFlags).c_str(),
		TexMiscFlags(desc->MiscFlags).c_str());
}

int StrResourceDesc(char *buf, size_t size, const D3D11_TEXTURE3D_DESC *desc)
{
	return _snprintf_s(buf, size, size, "type=Texture3D width=%u height=%u depth=%u "
		"mips=%u format=\"%s\" usage=\"%S\" %S %S %S",
		desc->Width, desc->Height, desc->Depth, desc->MipLevels,
		TexFormatStr(desc->Format), TexResourceUsage(desc->Usage),
		TexBindFlags(desc->BindFlags).c_str(),
		TexCPUFlags(desc->CPUAccessFlags).c_str(),
		TexMiscFlags(desc->MiscFlags).c_str());
}

int StrResourceDesc(char *buf, size_t size, struct ResourceHashInfo &info)
{
	switch (info.type) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			return StrResourceDesc(buf, size, &info.buf_desc);
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			return StrResourceDesc(buf, size, &info.tex1d_desc);
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			return StrResourceDesc(buf, size, &info.tex2d_desc);
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			return StrResourceDesc(buf, size, &info.tex3d_desc);
		default:
			return _snprintf_s(buf, size, size, "type=%i", info.type);
	}
}

template <typename DescType>
static void LogResourceDescCommon(DescType *desc)
{
	LogInfo("    Usage = %d\n", desc->Usage);
	LogInfo("    BindFlags = 0x%x\n", desc->BindFlags);
	LogInfo("    CPUAccessFlags = 0x%x\n", desc->CPUAccessFlags);
	LogInfo("    MiscFlags = 0x%x\n", desc->MiscFlags);
}

void LogResourceDesc(const D3D11_BUFFER_DESC *desc)
{
	LogInfo("  Resource Type = Buffer\n");
	LogInfo("    ByteWidth = %d\n", desc->ByteWidth);
	LogResourceDescCommon(desc);
	LogInfo("    StructureByteStride = %d\n", desc->StructureByteStride);
}

void LogResourceDesc(const D3D11_TEXTURE1D_DESC *desc)
{
	LogInfo("  Resource Type = Texture1D\n");
	LogInfo("    Width = %d\n", desc->Width);
	LogInfo("    MipLevels = %d\n", desc->MipLevels);
	LogInfo("    ArraySize = %d\n", desc->ArraySize);
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	LogResourceDescCommon(desc);
}

void LogResourceDesc(const D3D11_TEXTURE2D_DESC *desc)
{
	LogInfo("  Resource Type = Texture2D\n");
	LogInfo("    Width = %d\n", desc->Width);
	LogInfo("    Height = %d\n", desc->Height);
	LogInfo("    MipLevels = %d\n", desc->MipLevels);
	LogInfo("    ArraySize = %d\n", desc->ArraySize);
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	LogInfo("    SampleDesc.Count = %d\n", desc->SampleDesc.Count);
	LogInfo("    SampleDesc.Quality = %d\n", desc->SampleDesc.Quality);
	LogResourceDescCommon(desc);
}

void LogResourceDesc(const D3D11_TEXTURE3D_DESC *desc)
{
	LogInfo("  Resource Type = Texture3D\n");
	LogInfo("    Width = %d\n", desc->Width);
	LogInfo("    Height = %d\n", desc->Height);
	LogInfo("    Depth = %d\n", desc->Depth);
	LogInfo("    MipLevels = %d\n", desc->MipLevels);
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	LogResourceDescCommon(desc);
}

void LogResourceDesc(ID3D11Resource *resource)
{
	D3D11_RESOURCE_DIMENSION dim;
	ID3D11Buffer *buffer;
	ID3D11Texture1D *tex_1d;
	ID3D11Texture2D *tex_2d;
	ID3D11Texture3D *tex_3d;
	D3D11_BUFFER_DESC buffer_desc;
	D3D11_TEXTURE1D_DESC desc_1d;
	D3D11_TEXTURE2D_DESC desc_2d;
	D3D11_TEXTURE3D_DESC desc_3d;

	resource->GetType(&dim);
	switch (dim) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			buffer = (ID3D11Buffer*)resource;
			buffer->GetDesc(&buffer_desc);
			return LogResourceDesc(&buffer_desc);
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex_1d = (ID3D11Texture1D*)resource;
			tex_1d->GetDesc(&desc_1d);
			return LogResourceDesc(&desc_1d);
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex_2d = (ID3D11Texture2D*)resource;
			tex_2d->GetDesc(&desc_2d);
			return LogResourceDesc(&desc_2d);
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex_3d = (ID3D11Texture3D*)resource;
			tex_3d->GetDesc(&desc_3d);
			return LogResourceDesc(&desc_3d);
	}
}

void LogViewDesc(const D3D11_SHADER_RESOURCE_VIEW_DESC *desc)
{
	LogInfo("  View Type = Shader Resource\n");
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	switch (desc->ViewDimension) {
		case D3D11_SRV_DIMENSION_UNKNOWN:
			LogInfo("    ViewDimension = UNKNOWN\n");
			break;
		case D3D11_SRV_DIMENSION_BUFFER:
			LogInfo("    ViewDimension = BUFFER\n");
			LogInfo("      Buffer.FirstElement/NumElements = %u\n", desc->Buffer.FirstElement);
			LogInfo("      Buffer.ElementOffset/ElementWidth = %u\n", desc->Buffer.ElementOffset);
			break;
		case D3D11_SRV_DIMENSION_TEXTURE1D:
			LogInfo("    ViewDimension = TEXTURE1D\n");
			LogInfo("      Texture1D.MostDetailedMip = %u\n", desc->Texture1D.MostDetailedMip);
			LogInfo("      Texture1D.MipLevels = %d\n", desc->Texture1D.MipLevels);
			break;
		case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
			LogInfo("    ViewDimension = TEXTURE1DARRAY\n");
			LogInfo("      Texture1DArray.MostDetailedMip = %u\n", desc->Texture1DArray.MostDetailedMip);
			LogInfo("      Texture1DArray.MipLevels = %d\n", desc->Texture1DArray.MipLevels);
			LogInfo("      Texture1DArray.FirstArraySlice = %u\n", desc->Texture1DArray.FirstArraySlice);
			LogInfo("      Texture1DArray.ArraySize = %u\n", desc->Texture1DArray.ArraySize);
			break;
		case D3D11_SRV_DIMENSION_TEXTURE2D:
			LogInfo("    ViewDimension = TEXTURE2D\n");
			LogInfo("      Texture2D.MostDetailedMip = %u\n", desc->Texture2D.MostDetailedMip);
			LogInfo("      Texture2D.MipLevels = %d\n", desc->Texture2D.MipLevels);
			break;
		case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
			LogInfo("    ViewDimension = TEXTURE2DARRAY\n");
			LogInfo("      Texture2DArray.MostDetailedMip = %u\n", desc->Texture2DArray.MostDetailedMip);
			LogInfo("      Texture2DArray.MipLevels = %d\n", desc->Texture2DArray.MipLevels);
			LogInfo("      Texture2DArray.FirstArraySlice = %u\n", desc->Texture2DArray.FirstArraySlice);
			LogInfo("      Texture2DArray.ArraySize = %u\n", desc->Texture2DArray.ArraySize);
			break;
		case D3D11_SRV_DIMENSION_TEXTURE2DMS:
			LogInfo("    ViewDimension = TEXTURE2DMS\n");
			break;
		case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
			LogInfo("    ViewDimension = TEXTURE2DMSARRAY\n");
			LogInfo("      Texture2DMSArray.FirstArraySlice = %u\n", desc->Texture2DMSArray.FirstArraySlice);
			LogInfo("      Texture2DMSArray.ArraySize = %u\n", desc->Texture2DMSArray.ArraySize);
			break;
		case D3D11_SRV_DIMENSION_TEXTURE3D:
			LogInfo("    ViewDimension = TEXTURE3D\n");
			LogInfo("      Texture3D.MostDetailedMip = %u\n", desc->Texture3D.MostDetailedMip);
			LogInfo("      Texture3D.MipLevels = %d\n", desc->Texture3D.MipLevels);
			break;
		case D3D11_SRV_DIMENSION_TEXTURECUBE:
			LogInfo("    ViewDimension = TEXTURECUBE\n");
			LogInfo("      TextureCube.MostDetailedMip = %u\n", desc->TextureCube.MostDetailedMip);
			LogInfo("      TextureCube.MipLevels = %d\n", desc->TextureCube.MipLevels);
			break;
		case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
			LogInfo("    ViewDimension = TEXTURECUBEARRAY\n");
			LogInfo("      TextureCubeArray.MostDetailedMip = %u\n", desc->TextureCubeArray.MostDetailedMip);
			LogInfo("      TextureCubeArray.MipLevels = %d\n", desc->TextureCubeArray.MipLevels);
			LogInfo("      TextureCubeArray.First2DArrayFace = %u\n", desc->TextureCubeArray.First2DArrayFace);
			LogInfo("      TextureCubeArray.NumCubes = %u\n", desc->TextureCubeArray.NumCubes);
			break;
		case D3D11_SRV_DIMENSION_BUFFEREX:
			LogInfo("    ViewDimension = BUFFEREX\n");
			LogInfo("      BufferEx.FirstElement = %u\n", desc->BufferEx.FirstElement);
			LogInfo("      BufferEx.NumElements = %u\n", desc->BufferEx.NumElements);
			LogInfo("      BufferEx.Flags = 0x%x\n", desc->BufferEx.Flags);
			break;
	}
}

void LogViewDesc(const D3D11_RENDER_TARGET_VIEW_DESC *desc)
{
	LogInfo("  View Type = Render Target\n");
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	switch (desc->ViewDimension) {
		case D3D11_RTV_DIMENSION_UNKNOWN:
			LogInfo("    ViewDimension = UNKNOWN\n");
			break;
		case D3D11_RTV_DIMENSION_BUFFER:
			LogInfo("    ViewDimension = BUFFER\n");
			LogInfo("      Buffer.FirstElement/NumElements = %u\n", desc->Buffer.FirstElement);
			LogInfo("      Buffer.ElementOffset/ElementWidth = %u\n", desc->Buffer.ElementOffset);
			break;
		case D3D11_RTV_DIMENSION_TEXTURE1D:
			LogInfo("    ViewDimension = TEXTURE1D\n");
			LogInfo("      Texture1D.MipSlice = %u\n", desc->Texture1D.MipSlice);
			break;
		case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
			LogInfo("    ViewDimension = TEXTURE1DARRAY\n");
			LogInfo("      Texture1DArray.MipSlice = %u\n", desc->Texture1DArray.MipSlice);
			LogInfo("      Texture1DArray.FirstArraySlice = %u\n", desc->Texture1DArray.FirstArraySlice);
			LogInfo("      Texture1DArray.ArraySize = %u\n", desc->Texture1DArray.ArraySize);
			break;
		case D3D11_RTV_DIMENSION_TEXTURE2D:
			LogInfo("    ViewDimension = TEXTURE2D\n");
			LogInfo("      Texture2D.MipSlice = %u\n", desc->Texture2D.MipSlice);
			break;
		case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
			LogInfo("    ViewDimension = TEXTURE2DARRAY\n");
			LogInfo("      Texture2DArray.MipSlice = %u\n", desc->Texture2DArray.MipSlice);
			LogInfo("      Texture2DArray.FirstArraySlice = %u\n", desc->Texture2DArray.FirstArraySlice);
			LogInfo("      Texture2DArray.ArraySize = %u\n", desc->Texture2DArray.ArraySize);
			break;
		case D3D11_RTV_DIMENSION_TEXTURE2DMS:
			LogInfo("    ViewDimension = TEXTURE2DMS\n");
			break;
		case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
			LogInfo("    ViewDimension = TEXTURE2DMSARRAY\n");
			LogInfo("      Texture2DMSArray.FirstArraySlice = %u\n", desc->Texture2DMSArray.FirstArraySlice);
			LogInfo("      Texture2DMSArray.ArraySize = %u\n", desc->Texture2DMSArray.ArraySize);
			break;
		case D3D11_RTV_DIMENSION_TEXTURE3D:
			LogInfo("    ViewDimension = TEXTURE3D\n");
			LogInfo("      Texture3D.MipSlice = %u\n", desc->Texture3D.MipSlice);
			LogInfo("      Texture3D.FirstWSlice = %u\n", desc->Texture3D.FirstWSlice);
			LogInfo("      Texture3D.WSize = %u\n", desc->Texture3D.WSize);
			break;
	}
}

void LogViewDesc(const D3D11_DEPTH_STENCIL_VIEW_DESC *desc)
{
	LogInfo("  View Type = Depth Stencil\n");
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	LogInfo("    Flags = 0x%x\n", desc->Flags);
	switch (desc->ViewDimension) {
		case D3D11_DSV_DIMENSION_UNKNOWN:
			LogInfo("    ViewDimension = UNKNOWN\n");
			break;
		case D3D11_DSV_DIMENSION_TEXTURE1D:
			LogInfo("    ViewDimension = TEXTURE1D\n");
			LogInfo("      Texture1D.MipSlice = %u\n", desc->Texture1D.MipSlice);
			break;
		case D3D11_DSV_DIMENSION_TEXTURE1DARRAY:
			LogInfo("    ViewDimension = TEXTURE1DARRAY\n");
			LogInfo("      Texture1DArray.MipSlice = %u\n", desc->Texture1DArray.MipSlice);
			LogInfo("      Texture1DArray.FirstArraySlice = %u\n", desc->Texture1DArray.FirstArraySlice);
			LogInfo("      Texture1DArray.ArraySize = %u\n", desc->Texture1DArray.ArraySize);
			break;
		case D3D11_DSV_DIMENSION_TEXTURE2D:
			LogInfo("    ViewDimension = TEXTURE2D\n");
			LogInfo("      Texture2D.MipSlice = %u\n", desc->Texture2D.MipSlice);
			break;
		case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
			LogInfo("    ViewDimension = TEXTURE2DARRAY\n");
			LogInfo("      Texture2DArray.MipSlice = %u\n", desc->Texture2DArray.MipSlice);
			LogInfo("      Texture2DArray.FirstArraySlice = %u\n", desc->Texture2DArray.FirstArraySlice);
			LogInfo("      Texture2DArray.ArraySize = %u\n", desc->Texture2DArray.ArraySize);
			break;
		case D3D11_DSV_DIMENSION_TEXTURE2DMS:
			LogInfo("    ViewDimension = TEXTURE2DMS\n");
			break;
		case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
			LogInfo("    ViewDimension = TEXTURE2DMSARRAY\n");
			LogInfo("      Texture2DMSArray.FirstArraySlice = %u\n", desc->Texture2DMSArray.FirstArraySlice);
			LogInfo("      Texture2DMSArray.ArraySize = %u\n", desc->Texture2DMSArray.ArraySize);
			break;
	}
}

void LogViewDesc(const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc)
{
	LogInfo("  View Type = Unordered Access\n");
	LogInfo("    Format = %s (%d)\n", TexFormatStr(desc->Format), desc->Format);
	switch (desc->ViewDimension) {
		case D3D11_UAV_DIMENSION_UNKNOWN:
			LogInfo("    ViewDimension = UNKNOWN\n");
			break;
		case D3D11_UAV_DIMENSION_BUFFER:
			LogInfo("    ViewDimension = BUFFER\n");
			LogInfo("      Buffer.FirstElement = %u\n", desc->Buffer.FirstElement);
			LogInfo("      Buffer.NumElements = %u\n", desc->Buffer.NumElements);
			LogInfo("      Buffer.Flags = 0x%x\n", desc->Buffer.Flags);
			break;
		case D3D11_UAV_DIMENSION_TEXTURE1D:
			LogInfo("    ViewDimension = TEXTURE1D\n");
			LogInfo("      Texture1D.MipSlice = %u\n", desc->Texture1D.MipSlice);
			break;
		case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
			LogInfo("    ViewDimension = TEXTURE1DARRAY\n");
			LogInfo("      Texture1DArray.MipSlice = %u\n", desc->Texture1DArray.MipSlice);
			LogInfo("      Texture1DArray.FirstArraySlice = %u\n", desc->Texture1DArray.FirstArraySlice);
			LogInfo("      Texture1DArray.ArraySize = %u\n", desc->Texture1DArray.ArraySize);
			break;
		case D3D11_UAV_DIMENSION_TEXTURE2D:
			LogInfo("    ViewDimension = TEXTURE2D\n");
			LogInfo("      Texture2D.MipSlice = %u\n", desc->Texture2D.MipSlice);
			break;
		case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
			LogInfo("    ViewDimension = TEXTURE2DARRAY\n");
			LogInfo("      Texture2DArray.MipSlice = %u\n", desc->Texture2DArray.MipSlice);
			LogInfo("      Texture2DArray.FirstArraySlice = %u\n", desc->Texture2DArray.FirstArraySlice);
			LogInfo("      Texture2DArray.ArraySize = %u\n", desc->Texture2DArray.ArraySize);
			break;
		case D3D11_UAV_DIMENSION_TEXTURE3D:
			LogInfo("    ViewDimension = TEXTURE3D\n");
			LogInfo("      Texture3D.MipSlice = %u\n", desc->Texture3D.MipSlice);
			LogInfo("      Texture3D.FirstWSlice = %u\n", desc->Texture3D.FirstWSlice);
			LogInfo("      Texture3D.WSize = %u\n", desc->Texture3D.WSize);
			break;
	}
}


// This special case of texture resolution is to improve the behavior of special 
// full-screen textures.  Textures can be created dynamically of course, and some
// are set to full screen resolution.  Full screen resolution can vary between
// users and we want a way to have a stable texture hash, even while the screen
// resolution is varying.  
//
// This function will modify the hashWidth and hashHeight values actually used
// in the hash calculation to be magic numbers, really just constants.  That 
// will make the hash predictable and match, even if the screen resolution changes.
//
// The other variants are for *2, *4, *8, /2, as other textures seen with specific
// resolutions, but are also dynamic based on screen resolution, like 2x or 1/2 the
// resolution.  
//
// ToDo: It might make more sense to avoid this altogether, and have the shaderhacker
// specify their desired texture in the d3dx.ini file by parameters, not by a single
// hash.  That would be a sequence found via the ShaderUsages that would specify all
// the parameters in something like the D3D11_TEXTURE2D_DESC.
// The only drawback here is to make it more complicated for the shaderhacker, having
// to specify the little niggly bits, and requiring them to understand and look for 
// the alternate sizes. 
//
// If this seems like an OK way to go, what about other interesting magic combos like
// 1.5x (720p->1080p), maybe 1080p specifically. 720/1080=2/3.
// Would it maybe make more sense to just do all the logical screen combos instead?

static void AdjustForConstResolution(UINT *hashWidth, UINT *hashHeight)
{
	int width = *hashWidth;
	int height = *hashHeight;

	if (G->mResolutionInfo.from == GetResolutionFrom::INVALID)
		return;

	if (width == G->mResolutionInfo.width && height == G->mResolutionInfo.height) {
		*hashWidth = 'SRES';
		*hashHeight = 'SRES';
	}
	else if (width == G->mResolutionInfo.width * 2 && height == G->mResolutionInfo.height * 2) {
		*hashWidth = 'SR*2';
		*hashHeight = 'SR*2';
	}
	else if (width == G->mResolutionInfo.width * 4 && height == G->mResolutionInfo.height * 4) {
		*hashWidth = 'SR*4';
		*hashHeight = 'SR*4';
	}
	else if (width == G->mResolutionInfo.width * 8 && height == G->mResolutionInfo.height * 8) {
		*hashWidth = 'SR*8';
		*hashHeight = 'SR*8';
	}
	else if (width == G->mResolutionInfo.width / 2 && height == G->mResolutionInfo.height / 2) {
		*hashWidth = 'SR/2';
		*hashHeight = 'SR/2';
	}
}

uint32_t CalcTexture2DDescHash(uint32_t initial_hash, const D3D11_TEXTURE2D_DESC *const_desc)
{
	// It concerns me that CreateTextureND can use an override if it
	// matches screen resolution, but when we record render target / shader
	// resource stats we don't use the same override.
	//
	// For textures made with CreateTextureND and later used as a render
	// target it's probably fine since the hash will still be stored, but
	// it could be a problem if we need the hash of a render target not
	// created directly with that. I don't know enough about the DX11 API
	// to know if this is an issue, but it might be worth using the screen
	// resolution override in all cases. -DarkStarSword

	// Based on that concern, and the need to have a pointer to the 
	// D3D11_TEXTURE2D_DESC struct for hash calculation, let's go ahead
	// and use the resolution override always.

	D3D11_TEXTURE2D_DESC* desc = const_cast<D3D11_TEXTURE2D_DESC*>(const_desc);

	UINT saveWidth = desc->Width;
	UINT saveHeight = desc->Height;
	AdjustForConstResolution(&desc->Width, &desc->Height);

	uint32_t hash = crc32c_hw(initial_hash, desc, sizeof(D3D11_TEXTURE2D_DESC));

	desc->Width = saveWidth;
	desc->Height = saveHeight;

	return hash;
}

uint32_t CalcTexture3DDescHash(uint32_t initial_hash, const D3D11_TEXTURE3D_DESC *const_desc)
{
	// Same comment as in CalcTexture2DDescHash above - concerned about
	// inconsistent use of these resolution overrides

	D3D11_TEXTURE3D_DESC* desc = const_cast<D3D11_TEXTURE3D_DESC*>(const_desc);

	UINT saveWidth = desc->Width;
	UINT saveHeight = desc->Height;
	AdjustForConstResolution(&desc->Width, &desc->Height);

	uint32_t hash = crc32c_hw(initial_hash, desc, sizeof(D3D11_TEXTURE3D_DESC));

	desc->Width = saveWidth;
	desc->Height = saveHeight;

	return hash;
}

// -----------------------------------------------------------------------------------------------

static UINT CompressedFormatBlockSize(DXGI_FORMAT Format)
{
	switch (Format) {
		case DXGI_FORMAT_BC1_TYPELESS:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC4_TYPELESS:
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
			return 8;

		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC5_TYPELESS:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_BC6H_TYPELESS:
		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
		case DXGI_FORMAT_BC7_TYPELESS:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return 16;
	}

	return 0;
}

static size_t Texture1DLength(
	const D3D11_TEXTURE1D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData,
	UINT level)
{
	// At the moment we are only using the first mip-map level, but this
	// should work if we wanted to use another:
	UINT mip_width = std::max(pDesc->Width >> level, 1u);

	// For Texture1Ds we can't use the row pitch, so we have to calculate
	// the size ourselves based on the format size and mip-map width. This
	// will return 0 if the texture is using some esoteric format. I don't
	// think block compressed formats work on 1D textures because those
	// operate on 4x4 blocks of pixels.
	return dxgi_format_size(pDesc->Format) * mip_width;
}

static size_t Texture2DLength(
	const D3D11_TEXTURE2D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData,
	UINT level)
{
	UINT block_size, padded_width, padded_height;

	// We might simply be able to use SysMemSlicePitch. The documentation
	// indicates that it has "no meaning" for a 2D texture, but then in the
	// Remarks section indicates that it should be set to "the size of the
	// entire 2D surface in bytes"... but somehow I don't trust it - after
	// all, we don't set it when creating the stereo texture and that works!
	// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476220(v=vs.85).aspx

	// At the moment we are only using the first mip-map level, but this
	// should work if we wanted to use another:
	UINT mip_width = std::max(pDesc->Width >> level, 1u);
	UINT mip_height = std::max(pDesc->Height >> level, 1u);

	block_size = CompressedFormatBlockSize(pDesc->Format);

	if (!block_size) {
		// Uncompressed texture - use the SysMemPitch to get
		// the width (including any padding) in bytes.
		return pInitialData->SysMemPitch * mip_height;
	}

	// In the case of compressed textures, we can't necessarily rely on
	// SysMemPitch because "lines" are meaningless until the texture has
	// been decompressed. Instead use the mip-map width + height padded to
	// a multiple of 4 with the 4x4 block size.

	padded_width = (mip_width + 3) & ~0x3;
	padded_height = (mip_height + 3) & ~0x3;

	return padded_width * padded_height / 16 * block_size;
}

static size_t Texture3DLength(
	const D3D11_TEXTURE3D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData,
	UINT level)
{
	UINT block_size, padded_width, padded_height;

	// At the moment we are only using the first mip-map level, but this
	// should work if we wanted to use another:
	UINT mip_width = std::max(pDesc->Width >> level, 1u);
	UINT mip_height = std::max(pDesc->Height >> level, 1u);
	UINT mip_depth = std::max(pDesc->Depth >> level, 1u);

	block_size = CompressedFormatBlockSize(pDesc->Format);

	if (!block_size) {
		// Uncompressed texture - use the SysMemSlicePitch to get the
		// width*height (including any padding) in bytes.
		return pInitialData->SysMemSlicePitch * mip_depth;
	}

	// Not sure if SysMemSlicePitch is reliable for compressed 3D textures.
	// Use the mip-map width, height + depth padded to a multiple of 4 with
	// the 4x4 block size.

	padded_width = (mip_width + 3) & ~0x3;
	padded_height = (mip_height + 3) & ~0x3;

	return padded_width * padded_height * mip_depth / 16 * block_size;
}

static uint32_t hash_tex2d_data(uint32_t hash, const void *data, size_t length,
		const D3D11_TEXTURE2D_DESC *pDesc, bool zero_padding,
		bool skip_padding, UINT mapped_row_pitch)
{
	size_t row_pitch, slice_pitch, row_count;

	// Each row in a 2D texture has some alignment constraint, and the
	// unused bytes at the end of each row can be garbage, interfering with
	// the hash calculation. We should probably have always been discarding
	// these bytes for the hash calculations, but it wasn't easily apparent
	// that would be necessary and now too many fixes depend on it to just
	// change it, but we might consider adding an option to do this.
	//
	// However, these garbage bytes are proven to interfere with frame
	// analysis de-duplication - not fatally so, but they do mess up the
	// hashes on many resources so the hashes are not fully de-duped
	// (easily observable dumping HUD textures in DOAXVV twice in a row and
	// many of the de-duped hashes will have changed).
	//
	// Replacing the padding bytes with zeroes makes the hashes consistent
	// and fixes about half the hashes to match the texture hashes of those
	// that should, however the other half are still incorrect (but
	// consistent at least) and further investigation is required.
	//
	// Two possibilities come to mind to investigate:
	// - The textures may have been created with garbage in the padding
	//   bytes that we ideally should ignore.
	// - The SysMemPitch used to create the resources may not be preserved
	//   by DirectX, so the RowPitch we use here may not match leading to
	//   the zero hash being incorrect. Ideally we would skip the padding
	//   rather than replace it with zeroes.
	//
	// This is based partially from DirectXTK's SaveDDSTextureToFile, but
	// with the length capped based on our length calculation, and with the
	// padding replaced with zeroes rather than skipped.

	if (!zero_padding && !skip_padding)
		return crc32c_hw(hash, data, length);

	HRESULT hr = DirectX::ComputePitch(pDesc->Format, pDesc->Width, pDesc->Height, row_pitch, slice_pitch);

	if (FAILED(hr))
		return crc32c_hw(hash, data, length);

	row_count = DirectX::ComputeScanlines(pDesc->Format, pDesc->Height);

	if (!row_count)
		return crc32c_hw(hash, data, length);

	uint8_t *sptr = (uint8_t*)data;
	size_t msize = std::min(row_pitch, (size_t)mapped_row_pitch);

	signed padding = (signed)mapped_row_pitch - (signed)row_pitch;
	uint8_t *zeroes = NULL;
	if (zero_padding && padding > 0) {
		zeroes = new uint8_t[padding];
		memset(zeroes, 0, padding);
	}

	signed remaining = (signed)length;
	for (size_t h = 0; h < row_count && remaining > 0; h++) {
		hash = crc32c_hw(hash, sptr, std::min(msize, (size_t)remaining));
		sptr += mapped_row_pitch;
		remaining -= (signed)msize;

		if (zeroes && remaining > 0) {
			hash = crc32c_hw(hash, zeroes, std::min(padding, remaining));
			remaining -= padding;
		}
	}

	delete [] zeroes;
	return hash;
}

uint32_t CalcTexture2DDataHash(
	const D3D11_TEXTURE2D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData,
	bool zero_padding)
{
	uint32_t hash = 0;
	size_t length_v12;
	size_t length;

	if (!pDesc || !pInitialData || !pInitialData->pSysMem)
		return 0;

	if (G->texture_hash_version)
		return CalcTexture2DDataHashAccurate(pDesc, pInitialData);

	// In 3DMigoto v1.2, this is what we were using as the length of the
	// buffer in bytes. Unfortunately this is not right since pDesc->Width
	// is in texels, not bytes, and if pDesc->ArraySize was greater than 1
	// it signifies that there are additional separate buffers to consider,
	// while we treated it as making the first buffer longer. Additionally,
	// compressed textures complicate the buffer size calculation further.
	//
	// The result is that we might not consider the entire buffer when
	// calculating the hash (which may not be ideal, but it is generally
	// acceptable), or we might overflow the buffer. If we overflow we
	// might get an exception if there is nothing mapped after the buffer
	// (which we catch and log), but we could just as easily process
	// gargage after the buffer as being part of the texture, which would
	// lead to us creating unpredictable hashes.
	length_v12 = pDesc->Width * pDesc->Height * pDesc->ArraySize;

	// Compare the old broken length to the length of just the first item.
	// If the broken length is shorter, we will just use that and skip
	// considering additional entries in the array. While not ideal, this
	// will minimise the pain of changing the texture hash so soon after
	// the last time.
	//
	// TODO: We might consider an ini setting to disable this fallback for
	// new games, or possibly to force it for old games.
	length = Texture2DLength(pDesc, &pInitialData[0], 0);
	LogDebug("  Texture2D length: %Iu bad v1.2.1 length: %Iu\n", length, length_v12);
	if (length_v12 <= length) {
		if (length_v12 < length || pDesc->ArraySize > 1) {
			LogDebug("  Using 3DMigoto v1.2.1 compatible Texture2D CRC calculation\n");
		}
		return hash_tex2d_data(hash, pInitialData[0].pSysMem, length_v12,
				pDesc, zero_padding, false, pInitialData[0].SysMemPitch);
	}

	// If we are here it means the old length had overflowed the buffer,
	// which means we could not rely on it being a consistent value unless
	// we got lucky and the memory following the buffer was always
	// consistent (and even if we did, can we be sure every player will,
	// and that it won't change when the game is updated?).
	//
	// In that case, let's do it right... and hopefully this will be the
	// last time we need to change this.

	LogDebug("  Using 3DMigoto v1.2.11+ Texture2D CRC calculation\n");

	// We are no longer taking multiple subresources into account in the
	// hash. We did for a short time between 3DMigoto 1.2.9 and 1.2.10, but
	// then it was discovered that some games are updating resources which
	// made matching their hash impossible without tracking the updates.
	//
	// This complicates matters if a multi-element resource gets an update
	// to only a single subresource. In that case, we would have no way to
	// recalculate the hash from all subresources (well, not unless we pull
	// the other subresources back from the GPU and kill performance) and
	// would not be able to track them.
	//
	// For now, we are solving this dilemma by only using the hash from the
	// first subresource for all subresources in the texture. In the
	// future, we could consider an alternate approach that calculates
	// individual hashes for each subresource and xors them all together
	// for the texture as a whole, thereby allowing each subresource to be
	// tracked individually, but this would be a pretty fundamental change
	// since we would probably want to change all hashes, not just those of
	// multi-element resources - so not something we would do unless
	// necessary.
	//
	// 3DMigoto 1.2.9 already changed the hash of multi-element resources,
	// but none of our fixes were reported broken by that change. Therefore
	// I am fairly confident that there won't be any impact to this change
	// either.
	//
	// This is now fairly ingrained that we only consider the first
	// subresource. Changing this would break hash tracking and frame
	// analysis de-duplication.

	length = Texture2DLength(pDesc, &pInitialData[0], 0);
	hash = hash_tex2d_data(hash, pInitialData[0].pSysMem, length,
			pDesc, false, true, pInitialData[0].SysMemPitch);

	return hash;
}

uint32_t CalcTexture2DDataHashAccurate(
	const D3D11_TEXTURE2D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData)
{
	uint32_t hash = 0;

	// The regular data hash we are using is woefully innaccurate, as it
	// will not hash the entire image. Mostly OK for texture filtering, but
	// no good for frame analysis deduplication - especially evident when
	// the HUD is being rendered, as only HUD elements that alter the upper
	// third of the image cause the hash to change, while HUD elements in
	// the mid to lower half of the image don't affect the hash at all
	// (observed in DOAXVV).
	//
	// This function throws away all backwards compatibility with our
	// legacy hashing code to just try to do it right. The hashes won't
	// match those used for texture filtering at all, but it's more
	// important that this get it right.

	if (!pDesc || !pInitialData || !pInitialData->pSysMem)
		return 0;

	// Passing length=INT_MAX, since that is an upper bound and
	// hash_tex2d_data will work it out from DirectXTK
	hash = hash_tex2d_data(hash, pInitialData[0].pSysMem, INT_MAX,
			pDesc, false, true, pInitialData[0].SysMemPitch);

	return hash;
}

// Must be called with the critical section held to protect mResources against
// simultaneous reads & modifications (hmm, tempted to implement a lock free
// map given that it's add only, or use RCU). Is there anything on Windows like
// lockdep to statically prove this is called with the lock held?
ResourceHandleInfo* GetResourceHandleInfo(ID3D11Resource *resource)
{
	std::unordered_map<ID3D11Resource *, ResourceHandleInfo>::iterator j;
	ResourceHandleInfo* ret = NULL;

	EnterCriticalSectionPretty(&G->mResourcesLock);

	j = lookup_resource_handle_info(resource);
	if (j != G->mResources.end())
		ret = &j->second;

	LeaveCriticalSection(&G->mResourcesLock);

	return ret;
}

// Must be called with the critical section held to protect mResources against
// simultaneous reads & modifications
uint32_t GetOrigResourceHash(ID3D11Resource *resource)
{
	ResourceHandleInfo *handle_info = GetResourceHandleInfo(resource);
	if (handle_info)
		return handle_info->orig_hash;

	return 0;
}

// Must be called with the critical section held to protect mResources against
// simultaneous reads & modifications
uint32_t GetResourceHash(ID3D11Resource *resource)
{
	ResourceHandleInfo *handle_info = GetResourceHandleInfo(resource);
	if (handle_info)
		return handle_info->hash;

	// We can get here for a few legitimate reasons where a resource has
	// not been hashed. Resources created by 3DMigoto bypass the
	// CreateTexture wrapper and are not hashed, and the swap chain's back
	// buffer will not have been hashed. We used to hash these on demand
	// here, but it's not clear that we ever needed their hashes - if we
	// ever do we could consider hashing them at the time of creation
	// instead.
	//
	// Return a 0 so it is obvious that this resource has not been hashed.

	return 0;
}

static ResourceHandleInfo* FindTrackedTexture2DNoLock(ID3D11Resource* resource)
{
	if (!resource)
		return nullptr;

	auto it = lookup_resource_handle_info(resource);

	if (it == G->mResources.end())
		return nullptr;

	ResourceHandleInfo& info = it->second;

	if (info.type != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
		return nullptr;

	return &info;
}

void UpdateTextureSubresourceState(ID3D11Resource* resource, UINT subresource, bool fullSubresource, bool discard)
{
    if (!resource)
        return;

	{
		CriticalSectionGuard(&G->mResourcesLock);

		ResourceHandleInfo* info = FindTrackedTexture2DNoLock(resource);

		if (!info)
			return;

		info->ProcessSubresourceUpdate(subresource, fullSubresource, discard);
	}
}

void UpdateTextureResourceStateFromCopy(ID3D11Resource* dstResource, ID3D11Resource* srcResource)
{
	if (!dstResource)
		return;

	{
		CriticalSectionGuard(&G->mResourcesLock);

		ResourceHandleInfo* dstInfo = FindTrackedTexture2DNoLock(dstResource);

		if (!dstInfo)
			return;

		ResourceHandleInfo* srcInfo = srcResource ? FindTrackedTexture2DNoLock(srcResource) : nullptr;
		dstInfo->ProcessResourceCopy(srcInfo);
	}
}

struct Texture2DViewRange
{
	UINT mostDetailedMip = 0;
	UINT mipLevels = 0;
	UINT firstArraySlice = 0;
	UINT arraySize = 0;
};

bool GetTexture2DViewRange(const D3D11_SHADER_RESOURCE_VIEW_DESC& desc, Texture2DViewRange& range)
{
	switch (desc.ViewDimension)
	{
	case D3D11_SRV_DIMENSION_TEXTURE2D:
		range.mostDetailedMip = desc.Texture2D.MostDetailedMip;
		range.mipLevels = desc.Texture2D.MipLevels;
		range.firstArraySlice = 0;
		range.arraySize = 1;
		return true;

	case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
		range.mostDetailedMip = desc.Texture2DArray.MostDetailedMip;
		range.mipLevels = desc.Texture2DArray.MipLevels;
		range.firstArraySlice = desc.Texture2DArray.FirstArraySlice;
		range.arraySize = desc.Texture2DArray.ArraySize;
		return true;

	case D3D11_SRV_DIMENSION_TEXTURE2DMS:
		range.mostDetailedMip = 0;
		range.mipLevels = 1;
		range.firstArraySlice = 0;
		range.arraySize = 1;
		return true;

	case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
		range.mostDetailedMip = 0;
		range.mipLevels = 1;
		range.firstArraySlice = desc.Texture2DMSArray.FirstArraySlice;
		range.arraySize = desc.Texture2DMSArray.ArraySize;
		return true;

	case D3D11_SRV_DIMENSION_TEXTURECUBE:
		range.mostDetailedMip = desc.TextureCube.MostDetailedMip;
		range.mipLevels = desc.TextureCube.MipLevels;
		range.firstArraySlice = 0;
		range.arraySize = 6;
		return true;

	case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
		if (desc.TextureCubeArray.NumCubes > UINT_MAX / 6)
			return false;
		range.mostDetailedMip = desc.TextureCubeArray.MostDetailedMip;
		range.mipLevels = desc.TextureCubeArray.MipLevels;
		range.firstArraySlice = desc.TextureCubeArray.First2DArrayFace;
		range.arraySize = desc.TextureCubeArray.NumCubes * 6;
		return true;

	default:
		return false;
	}
}

void UpdateTextureGenerateMipsState(ID3D11ShaderResourceView* pShaderResourceView)
{
	if (!pShaderResourceView)
		return;

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	pShaderResourceView->GetDesc(&srvDesc);

	Texture2DViewRange range;

	if (!GetTexture2DViewRange(srvDesc, range))
		return;

	ID3D11Resource* resource = nullptr;
	pShaderResourceView->GetResource(&resource);

	if (!resource)
		return;

	{
		CriticalSectionGuard(&G->mResourcesLock);

		ResourceHandleInfo* info = FindTrackedTexture2DNoLock(resource);

		if (!info)
			return;
		
		info->ProcessGenerateMips(range.mostDetailedMip, range.mipLevels, range.firstArraySlice, range.arraySize);
	}

	resource->Release();
}

void UpdateTextureSubresourceStateFromResolve(ID3D11Resource* pDstResource, UINT DstSubresource, ID3D11Resource* pSrcResource, UINT SrcSubresource)
{
	if (!pDstResource || !pSrcResource)
		return;

	{
		CriticalSectionGuard(&G->mResourcesLock);

		ResourceHandleInfo* dstInfo = FindTrackedTexture2DNoLock(pDstResource);

		if (!dstInfo)
			return;

		ResourceHandleInfo* srcInfo = FindTrackedTexture2DNoLock(pSrcResource);

		const bool sourceInitialized = srcInfo && srcInfo->IsSubresourceUploaded(SrcSubresource);

		// Resolve always replaces the entire destination subresource.
		dstInfo->ProcessSubresourceCopy(DstSubresource, sourceInitialized, true, false);
	}
}

static UINT GetMipDimension(UINT dimension, UINT mip)
{
	while (mip-- && dimension > 1)
		dimension >>= 1;

	return (std::max)(1u, dimension);
}

static bool IsFullTexture2DCopy(
	const ResourceHandleInfo* dstInfo,
	UINT dstSubresource,
	UINT dstX,
	UINT dstY,
	UINT dstZ,
	const ResourceHandleInfo* srcInfo,
	UINT srcSubresource,
	const D3D11_BOX* pSrcBox)
{
	if (!dstInfo || !srcInfo ||
		dstInfo->mip_levels == 0 ||
		srcInfo->mip_levels == 0 ||
		dstSubresource >= dstInfo->subresource_generations.size() ||
		srcSubresource >= srcInfo->subresource_generations.size())
		return false;

	// Destination must start at the origin.
	if (dstX != 0 || dstY != 0 || dstZ != 0)
		return false;

	const UINT dstMip = dstSubresource % dstInfo->mip_levels;
	const UINT srcMip = srcSubresource % srcInfo->mip_levels;

	const UINT dstWidth = GetMipDimension(dstInfo->desc2D.Width, dstMip);
	const UINT dstHeight = GetMipDimension(dstInfo->desc2D.Height, dstMip);

	const UINT srcWidth = GetMipDimension(srcInfo->desc2D.Width, srcMip);
	const UINT srcHeight = GetMipDimension(srcInfo->desc2D.Height, srcMip);

	UINT copyWidth = srcWidth;
	UINT copyHeight = srcHeight;

	if (pSrcBox)
	{
		if (pSrcBox->left >= pSrcBox->right ||
			pSrcBox->top >= pSrcBox->bottom ||
			pSrcBox->front != 0 ||
			pSrcBox->back != 1 ||
			pSrcBox->right > srcWidth ||
			pSrcBox->bottom > srcHeight)
			return false;

		copyWidth = pSrcBox->right - pSrcBox->left;
		copyHeight = pSrcBox->bottom - pSrcBox->top;
	}

	return copyWidth == dstWidth && copyHeight == dstHeight;
}

void UpdateTextureSubresourceStateFromCopy(
	ID3D11Resource* pDstResource,
	UINT DstSubresource,
	UINT DstX,
	UINT DstY,
	UINT DstZ,
	ID3D11Resource* pSrcResource,
	UINT SrcSubresource,
	const D3D11_BOX* pSrcBox,
	UINT CopyFlags)
{
	if (!pDstResource || !pSrcResource)
		return;

	// Empty source boxes are no-op copies.
	if (pSrcBox &&
		(pSrcBox->left >= pSrcBox->right ||
			pSrcBox->top >= pSrcBox->bottom ||
			pSrcBox->front >= pSrcBox->back))
		return;

	const bool discard = (CopyFlags & D3D11_COPY_DISCARD) != 0;

	{
		CriticalSectionGuard(&G->mResourcesLock);

		ResourceHandleInfo* dstInfo = FindTrackedTexture2DNoLock(pDstResource);

		if (!dstInfo)
			return;

		ResourceHandleInfo* srcInfo = FindTrackedTexture2DNoLock(pSrcResource);

		// Read source state before modifying destination state.
		const bool sourceInitialized = srcInfo && srcInfo->IsSubresourceUploaded(SrcSubresource);

		const bool fullDestinationSubresource =
			IsFullTexture2DCopy(dstInfo, DstSubresource, DstX, DstY, DstZ, srcInfo, SrcSubresource, pSrcBox);

		dstInfo->ProcessSubresourceCopy(DstSubresource, sourceInitialized, fullDestinationSubresource, discard);
	}
}

uint32_t CalcTexture1DDataHash(
	const D3D11_TEXTURE1D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData)
{
	size_t length;

	if (!pDesc || !pInitialData || !pInitialData->pSysMem)
		return 0;

	length = Texture1DLength(pDesc, &pInitialData[0], 0);
	return crc32c_hw(0, pInitialData[0].pSysMem, length);
}

uint32_t CalcTexture3DDataHash(
	const D3D11_TEXTURE3D_DESC *pDesc,
	const D3D11_SUBRESOURCE_DATA *pInitialData)
{
	uint32_t hash = 0;
	size_t length_v12;
	size_t length;

	if (!pDesc || !pInitialData || !pInitialData->pSysMem)
		return 0;

	// In 3DMigoto v1.2, this is what we were using as the length of the
	// buffer in bytes. Unfortunately this is not right since pDesc->Width
	// is in texels, not bytes. Additionally, compressed textures
	// complicate the buffer size calculation further.
	//
	// The result is that we might not consider the entire buffer when
	// calculating the hash (which may not be ideal, but it is generally
	// acceptable), or we might overflow the buffer. If we overflow we
	// might get an exception if there is nothing mapped after the buffer
	// (which we catch and log), but we could just as easily process
	// gargage after the buffer as being part of the texture, which would
	// lead to us creating unpredictable hashes.
	length_v12 = pDesc->Width * pDesc->Height * pDesc->Depth;

	// Compare the old broken length to the actual length. If the broken
	// length is shorter, we will just use that. While not ideal, this will
	// minimise the pain of changing the texture hash so soon after the
	// last time.
	//
	// TODO: We might consider an ini setting to disable this fallback for
	// new games, or possibly to force it for old games.
	length = Texture3DLength(pDesc, &pInitialData[0], 0);
	LogDebug("  Texture3D length: %Iu bad v1.2.1 length: %Iu\n", length, length_v12);
	if (length_v12 <= length) {
		if (length_v12 < length) {
			LogDebug("  Using 3DMigoto v1.2.1 compatible Texture3D CRC calculation\n");
		}
		return crc32c_hw(hash, pInitialData[0].pSysMem, length_v12);
	}

	// If we are here it means the old length had overflowed the buffer,
	// which means we could not rely on it being a consistent value unless
	// we got lucky and the memory following the buffer was always
	// consistent (and even if we did, can we be sure every player will,
	// and that it won't change when the game is updated?).
	//
	// In that case, let's do it right... and hopefully this will be the
	// last time we need to change this.

	LogDebug("  Using 3DMigoto v1.2.9+ Texture3D CRC calculation\n");

	hash = crc32c_hw(hash, pInitialData[0].pSysMem, length);

	return hash;
}

static bool supports_hash_tracking(ResourceHandleInfo *handle_info)
{
	// We only support hash tracking and contamination detection for 2D and
	// 3D textures currently. We could probably add 1D textures relatively
	// safely, but buffers would kill performance because of how often they
	// are updated, so we're skipping them for now. If we do want to add
	// support for them later, we should add a means to turn off the
	// contamination detection on a per-resource type basis:
	return (handle_info->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D ||
		handle_info->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D);
}

static bool GetResourceInfoFields(struct ResourceHashInfo *info, UINT subresource,
		UINT *width, UINT *height, UINT *depth,
		UINT *idx, UINT *mip, UINT *array_size)
{
	UINT mips;
	switch (info->type) {
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			mips = std::max(info->tex2d_desc.MipLevels, 1u);
			*idx = subresource / mips;
			*mip = subresource % mips;
			*width = std::max(info->tex2d_desc.Width >> *mip, 1u);
			*height = std::max(info->tex2d_desc.Height >> *mip, 1u);
			*depth = 1;
			*array_size = info->tex2d_desc.ArraySize;
			return true;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			mips = std::max(info->tex3d_desc.MipLevels, 1u);
			*idx = subresource / mips;
			*mip = subresource % mips;
			*width = std::max(info->tex3d_desc.Width >> *mip, 1u);
			*height = std::max(info->tex3d_desc.Height >> *mip, 1u);
			*depth = std::max(info->tex3d_desc.Depth >> *mip, 1u);
			*array_size = 1;
			return true;
	}
	return false;
}

void MarkResourceHashContaminated(ID3D11Resource *dest, UINT DstSubresource,
		ID3D11Resource *src, UINT srcSubresource, char type,
		UINT DstX, UINT DstY, UINT DstZ, const D3D11_BOX *SrcBox)
{
	ResourceHandleInfo *dst_handle_info;
	struct ResourceHashInfo *dstInfo, *srcInfo = NULL;
	uint32_t srcHash = 0, dstHash = 0;
	UINT srcWidth = 1, srcHeight = 1, srcDepth = 1, srcMip = 0, srcIdx = 0, srcArraySize = 1;
	UINT dstWidth = 1, dstHeight = 1, dstDepth = 1, dstMip = 0, dstIdx = 0, dstArraySize = 1;
	bool partial = false;
	ResourceInfoMap::iterator info_i;
	D3D11_RESOURCE_DIMENSION dim;
	Profiling::State profiling_state;

	if (!dest)
		return;

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		Profiling::hash_tracking_overhead.count++;
		Profiling::start(&profiling_state);
	}

	// Contamination is only tracked for 2D/3D textures (see
	// supports_hash_tracking), but the bulk of the calls here are for
	// buffers - constant buffers Mapped or UpdateSubresource'd on every
	// draw. Ask the resource for its type up front so those bail before
	// taking the locks and searching the resource map for nothing:
	dest->GetType(&dim);
	if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D && dim != D3D11_RESOURCE_DIMENSION_TEXTURE3D)
		goto out_profile;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	dst_handle_info = GetResourceHandleInfo(dest);
	if (!dst_handle_info)
		goto out_unlock;

	if (!supports_hash_tracking(dst_handle_info))
		goto out_unlock;

	dstHash = dst_handle_info->orig_hash;
	if (!dstHash)
		goto out_unlock;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::hash_tracking_overhead.hits++;

	// Faster than catching an out_of_range exception from .at():
	info_i = G->mResourceInfo.find(dstHash);
	if (info_i == G->mResourceInfo.end())
		goto out_unlock;
	dstInfo = &info_i->second;

	GetResourceInfoFields(dstInfo, DstSubresource,
			&dstWidth, &dstHeight, &dstDepth,
			&dstIdx, &dstMip, &dstArraySize);

	// We don't care if a mip-map has been updated since we don't hash those.
	// We could collect info about the copy anyway (below code will work to
	// do so), but it adds a lot of irrelevant noise to the ShaderUsage.txt
	if (dstMip)
		goto out_unlock;

	if (src) {
		srcHash = GetOrigResourceHash(src);
		G->mCopiedResourceInfo.insert(srcHash);

		// Faster than catching an out_of_range exception from .at():
		info_i = G->mResourceInfo.find(srcHash);
		if (info_i != G->mResourceInfo.end()) {
			srcInfo = &info_i->second;
			GetResourceInfoFields(srcInfo, srcSubresource,
					&srcWidth, &srcHeight, &srcDepth,
					&srcIdx, &srcMip, &srcArraySize);

			if (dstHash != srcHash && srcInfo->initial_data_used_in_hash) {
				dstInfo->initial_data_used_in_hash = true;
				if (G->track_texture_updates == 0)
					dstInfo->hash_contaminated = true;
			}
		}
	}

	switch (type) {
		case 'U':
			dstInfo->update_contamination.insert(DstSubresource);
			dstInfo->initial_data_used_in_hash = true;
			if (G->track_texture_updates == 0)
				dstInfo->hash_contaminated = true;
			break;
		case 'M':
			dstInfo->map_contamination.insert(DstSubresource);
			dstInfo->initial_data_used_in_hash = true;
			if (G->track_texture_updates == 0)
				dstInfo->hash_contaminated = true;
			break;
		case 'C':
			dstInfo->copy_contamination.insert(srcHash);
			break;
		case 'S':

			// We especially want to know if a region copy copied
			// the entire texture, or only part of it. This may be
			// important if we end up changing the hash due to a
			// copy operation - if it copied the whole resource, we
			// can just use the hash of the source. If it only
			// copied a partial resource there's no good answer.

			partial = partial || dstWidth != srcWidth;
			partial = partial || dstHeight != srcHeight;
			partial = partial || dstDepth != srcDepth;

			partial = partial || DstX || DstY || DstZ;
			if (SrcBox) {
				partial = partial ||
					(SrcBox->right - SrcBox->left != dstWidth) ||
					(SrcBox->bottom - SrcBox->top != dstHeight) ||
					(SrcBox->back - SrcBox->front != dstDepth);
			}

			// TODO: Need to think about the implications of
			// copying between textures with > 1 array element.
			// Might want to reconsider how these are hashed (e.g.
			// hash each non-mipmap subresource separately and xor
			// the hashes together so we can efficiently change a
			// single subhash)
			partial = partial || dstArraySize > 1 || srcArraySize > 1;

			dstInfo->region_contamination[
					std::make_tuple(srcHash, dstIdx, dstMip, srcIdx, srcMip)
				].Update(partial, DstX, DstY, DstZ, SrcBox);
	}

out_unlock:
	LeaveCriticalSection(&G->mCriticalSection);

out_profile:
	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::hash_tracking_overhead);
}

void UpdateResourceHashFromCPU(ID3D11Resource *resource,
	const void *data, UINT rowPitch, UINT depthPitch)
{
	D3D11_RESOURCE_DIMENSION dim;
	D3D11_SUBRESOURCE_DATA initialData;
	ID3D11Texture2D *tex2D;
	ID3D11Texture3D *tex3D;
	D3D11_TEXTURE2D_DESC *desc2D;
	D3D11_TEXTURE3D_DESC *desc3D;
	uint32_t old_data_hash, old_hash;
	ResourceHandleInfo *info = NULL;
	Profiling::State profiling_state;

	if (!resource || !data)
		return;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	EnterCriticalSectionPretty(&G->mCriticalSection);

	info = GetResourceHandleInfo(resource);
	if (!info)
		goto out_unlock;

	if (!supports_hash_tracking(info))
		goto out_unlock;

	// Ever noticed that D3D11_SUBRESOURCE_DATA is binary identical to
	// D3D11_MAPPED_SUBRESOURCE but they changed all the names around?
	initialData.pSysMem = data;
	initialData.SysMemPitch = rowPitch;
	initialData.SysMemSlicePitch = depthPitch;

	// TODO: We currently store the desc structure that was originally used
	// when the resource was created. We can query the desc from the
	// resource directly to save memory, but there are some potential
	// differences between what we stored and what we get from the query.
	// MipMaps may be set to 0 at creation time, which will cause DX to
	// generate them and I presume would then be set when we query the
	// desc. Most of the other fields should be the same, but I'm not
	// positive about all the misc flags. Once we understand all possible
	// differences we could just store those instead of the whole struct.

	old_data_hash = info->data_hash;
	old_hash = info->hash;

	resource->GetType(&dim);
	switch (dim) {
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2D = (ID3D11Texture2D*)resource;

			desc2D = &info->desc2D;
			// TODO: tex2D->GetDesc(&desc2D); then fix up mip-maps if necessary

			info->data_hash = CalcTexture2DDataHash(desc2D, &initialData);
			info->hash = CalcTexture2DDescHash(info->data_hash, desc2D);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3D = (ID3D11Texture3D*)resource;

			desc3D = &info->desc3D;
			// TODO: tex3D->GetDesc(&desc3D); then fix up mip-maps if necessary

			info->data_hash = CalcTexture3DDataHash(desc3D, &initialData);
			info->hash = CalcTexture3DDescHash(info->data_hash, desc3D);
			break;
	}

	LogDebug("Updated resource hash\n");
	LogDebug("  old data: %08x new data: %08x\n", old_data_hash, info->data_hash);
	LogDebug("  old hash: %08x new hash: %08x\n", old_hash, info->hash);

out_unlock:
	LeaveCriticalSection(&G->mCriticalSection);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::hash_tracking_overhead);
}

void PropagateResourceHash(ID3D11Resource *dst, ID3D11Resource *src)
{
	ResourceHandleInfo *dst_info, *src_info;
	D3D11_RESOURCE_DIMENSION dim;
	D3D11_TEXTURE2D_DESC *desc2D;
	D3D11_TEXTURE3D_DESC *desc3D;
	uint32_t old_data_hash, old_hash;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	EnterCriticalSectionPretty(&G->mCriticalSection);

	dst_info = GetResourceHandleInfo(dst);
	if (!dst_info)
		goto out_unlock;

	if (!supports_hash_tracking(dst_info))
		goto out_unlock;

	src_info = GetResourceHandleInfo(src);
	if (!src_info)
		goto out_unlock;

	// If there was no initial data in either source or destination, or
	// they both contain the same data, we don't need to recalculate the
	// hash as it will not change:
	if (src_info->data_hash == dst_info->data_hash)
		goto out_unlock;

	// XXX: If the destination had an initial data but the source did not
	// we will currently discard the data part of the hash - is that the
	// best thing to do, or should we leave the destination untouched? I'm
	// going on the assumption that we care more about what the hash
	// represents *now* rather than when it was created and if a texture is
	// being dynamically updated by the GPU it doesn't make sense to use
	// the initial data hash... but I'm not certain that will be the best
	// decision for every game... We could always make it an option in the
	// d3dx.ini if need be...

	old_data_hash = dst_info->data_hash;
	old_hash = dst_info->hash;

	dst_info->data_hash = src_info->data_hash;

	dst->GetType(&dim);
	switch (dim) {
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			desc2D = &dst_info->desc2D;
			// TODO: tex2D->GetDesc(&desc2D); then fix up mip-maps if necessary

			dst_info->hash = CalcTexture2DDescHash(dst_info->data_hash, desc2D);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			desc3D = &dst_info->desc3D;
			// TODO: tex3D->GetDesc(&desc3D); then fix up mip-maps if necessary

			dst_info->hash = CalcTexture3DDescHash(dst_info->data_hash, desc3D);
			break;
	}

	LogDebug("Propagated resource hash\n");
	LogDebug("  old data: %08x new data: %08x\n", old_data_hash, dst_info->data_hash);
	LogDebug("  old hash: %08x new hash: %08x\n", old_hash, dst_info->hash);

out_unlock:
	LeaveCriticalSection(&G->mCriticalSection);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::hash_tracking_overhead);
}

bool MapTrackResourceHashUpdate(ID3D11Resource *pResource, UINT Subresource)
{
	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pResource, Subresource, NULL, 0, 'M', 0, 0, 0, NULL);
	}

	// TODO: If track_texture_updated is disabled, but we are in hunting
	// with a reloadable config, we might consider tracking the data hash
	// updates regardless (just not the full resource hash) so the option
	// can be turned on live and work. But there's a few pieces we would
	// need for that to work so for now let's not over-complicate things.
	return G->track_texture_updates == 1 && Subresource == 0;
}

// -----------------------------------------------------------------------------------------------
//                       Automatic Data Structure Cleanup on Resource Release
// -----------------------------------------------------------------------------------------------

// {4A40BF2F-6358-470F-BA0A-662E3E2D8CD3}
DEFINE_GUID(ResourceReleaseTrackerGuid,
0x4a40bf2f, 0x6358, 0x470f, 0xba, 0xa, 0x66, 0x2e, 0x3e, 0x2d, 0x8c, 0xd3);

ResourceReleaseTracker::ResourceReleaseTracker(ID3D11Resource *resource) :
	resource(resource)
{
	ref = 0;
	HRESULT hr = resource->SetPrivateDataInterface(ResourceReleaseTrackerGuid, this);
	// LogDebug("ResourceReleaseTracker %p tracking %p: 0x%x\n", this, resource, hr);
}

HRESULT STDMETHODCALLTYPE ResourceReleaseTracker::QueryInterface(REFIID riid, _COM_Outptr_ void **ppvObject)
{
	LogInfo("ResourceReleaseTracker::QueryInterface(%p:%p) called with IID: %s\n", this, resource, NameFromIID(riid).c_str());

	// The only interface we support is IUnknown
	if (ppvObject && IsEqualIID(riid, IID_IUnknown)) {
		AddRef();
		*ppvObject = this;
		return S_OK;
	}

	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE ResourceReleaseTracker::AddRef(void)
{
	ULONG ret = ++ref;
	// LogDebug("ResourceReleaseTracker::AddRef(%p:%p) -> %lu\n", this, resource, ret);
	return ret;
}

ULONG STDMETHODCALLTYPE ResourceReleaseTracker::Release(void)
{
	ULONG ret = --ref;
	// LogDebug("ResourceReleaseTracker::Release(%p:%p) -> %lu\n", this, resource, ret);
	if (ret == 0) {
		// LogDebug("Removing %p from mResources\n", resource);

		////////////////////////////////////////////////////////////
		//                                                        //
		//            <==============================>            //
		//            < AB-BA TYPE DEADLOCK WARNING! >            //
		//            <==============================>            //
		//                                                        //
		// DirectX has called us with a lock held, and we are now //
		// taking our critical section to update mResources.      //
		// If we ever call into DirectX with our critical section //
		// held and it tries to take it's lock we have a possible //
		// AB-BA type deadlock scenario!                          //
		//                                                        //
		// We should aim to never call into DirectX with this     //
		// particular lock held. If we ever do need to call into  //
		// DirectX with this lock held, split the lock into two   //
		// finer grained locks so that the mResources lock is not //
		// held while calling DirectX. Be mindful that adding too //
		// many locks without lockdep is risky in and of itself.  //
		//                                                        //
		// Issue uncovered in the Resident Evil 2 remake when the //
		// overlay called into DirectX to draw notices with this  //
		// lock held to protect it's notices data structure.      //
		//                                                        //
		////////////////////////////////////////////////////////////
		EnterCriticalSectionPretty(&G->mResourcesLock);
		G->mResources.erase(resource);
		LeaveCriticalSection(&G->mResourcesLock);
		delete this;
	}
	return ret;
}

// -----------------------------------------------------------------------------------------------
//                       Fuzzy Texture Override Matching Support
// -----------------------------------------------------------------------------------------------

FuzzyMatch::FuzzyMatch()
{
	op = FuzzyMatchOp::ALWAYS;
	rhs_type1 = FuzzyMatchOperandType::VALUE;
	rhs_type2 = FuzzyMatchOperandType::VALUE;
	val = 0;
	mask = 0xffffffff;
	numerator = 1;
	denominator = 1;
}

static UINT get_resource_width(const D3D11_BUFFER_DESC *desc)    { return 0; }
static UINT get_resource_width(const D3D11_TEXTURE1D_DESC *desc) { return desc->Width; }
static UINT get_resource_width(const D3D11_TEXTURE2D_DESC *desc) { return desc->Width; }
static UINT get_resource_width(const D3D11_TEXTURE3D_DESC *desc) { return desc->Width; }

static UINT get_resource_height(const D3D11_BUFFER_DESC *desc)    { return 0; }
static UINT get_resource_height(const D3D11_TEXTURE1D_DESC *desc) { return 0; }
static UINT get_resource_height(const D3D11_TEXTURE2D_DESC *desc) { return desc->Height; }
static UINT get_resource_height(const D3D11_TEXTURE3D_DESC *desc) { return desc->Height; }

static UINT get_resource_depth(const D3D11_BUFFER_DESC *desc)    { return 0; }
static UINT get_resource_depth(const D3D11_TEXTURE1D_DESC *desc) { return 0; }
static UINT get_resource_depth(const D3D11_TEXTURE2D_DESC *desc) { return 0; }
static UINT get_resource_depth(const D3D11_TEXTURE3D_DESC *desc) { return desc->Depth; }

static UINT get_resource_array(const D3D11_BUFFER_DESC *desc)    { return 0; }
static UINT get_resource_array(const D3D11_TEXTURE1D_DESC *desc) { return desc->ArraySize; }
static UINT get_resource_array(const D3D11_TEXTURE2D_DESC *desc) { return desc->ArraySize; }
static UINT get_resource_array(const D3D11_TEXTURE3D_DESC *desc) { return 0; }

template <typename DescType>
static UINT eval_field(FuzzyMatchOperandType type, UINT val, const DescType *desc)
{
	switch (type) {
		case FuzzyMatchOperandType::VALUE:
			return val;
		case FuzzyMatchOperandType::WIDTH:
			return get_resource_width(desc);
		case FuzzyMatchOperandType::HEIGHT:
			return get_resource_height(desc);
		case FuzzyMatchOperandType::DEPTH:
			return get_resource_depth(desc);
		case FuzzyMatchOperandType::ARRAY:
			return get_resource_array(desc);
		case FuzzyMatchOperandType::RES_WIDTH:
			return G->mResolutionInfo.width;
		case FuzzyMatchOperandType::RES_HEIGHT:
			return G->mResolutionInfo.height;
	};

	LogOverlay(LOG_DIRE, "BUG: Invalid fuzzy field %u\n", type);

	return val;
}

template <typename DescType>
bool FuzzyMatch::matches(UINT lhs, const DescType *desc) const
{
	UINT effective;

	// Common case:
	if (op == FuzzyMatchOp::ALWAYS)
		return true;

	effective = eval_field(rhs_type1, val, desc);

	// Second named field, for match_byte_width = res_width * res_height in RE7
	effective *= eval_field(rhs_type2, 1, desc);

	return matches_common(lhs, effective);
}

bool FuzzyMatch::matches_uint(UINT lhs) const
{
	// Common case:
	if (op == FuzzyMatchOp::ALWAYS)
		return true;

	if (rhs_type1 != FuzzyMatchOperandType::VALUE)
		return false;

	return matches_common(lhs, val);
}

bool FuzzyMatch::matches_common(UINT lhs, UINT effective) const
{
	// For now just supporting a single integer numerator and denominator,
	// which should be sufficient to match most aspect ratios, downsampled
	// textures and so on. TODO: Add a full expression evaluator.
	if (!denominator)
		return false;
	effective = effective * numerator / denominator;

	switch (op) {
		case FuzzyMatchOp::EQUAL:
			// Only case that the mask applies to, for flags fields
			return ((lhs & mask) == effective);
		case FuzzyMatchOp::LESS:
			return (lhs < effective);
		case FuzzyMatchOp::LESS_EQUAL:
			return (lhs <= effective);
		case FuzzyMatchOp::GREATER:
			return (lhs > effective);
		case FuzzyMatchOp::GREATER_EQUAL:
			return (lhs >= effective);
		case FuzzyMatchOp::NOT_EQUAL:
			return (lhs != effective);
	};

	return false;
}

FuzzyMatchResourceDesc::FuzzyMatchResourceDesc(std::wstring section) :
	matches_buffer(true),
	matches_tex1d(true),
	matches_tex2d(true),
	matches_tex3d(true)
{
	// TODO: Statically contain this once we sort out our header files:
	texture_override = new TextureOverride();
	texture_override->ini_section = section;
}

FuzzyMatchResourceDesc::~FuzzyMatchResourceDesc()
{
	delete texture_override;
}

template <typename DescType>
bool FuzzyMatchResourceDesc::check_common_resource_fields(const DescType *desc) const
{
	if (!Usage.matches(desc->Usage, desc))
		return false;
	if (!BindFlags.matches(desc->BindFlags, desc))
		return false;
	if (!CPUAccessFlags.matches(desc->CPUAccessFlags, desc))
		return false;
	if (!MiscFlags.matches(desc->MiscFlags, desc))
		return false;
	return true;
}

template <typename DescType>
bool FuzzyMatchResourceDesc::check_common_texture_fields(const DescType *desc) const
{
	if (!MipLevels.matches(desc->MipLevels, desc))
		return false;
	if (!Format.matches(desc->Format, desc))
		return false;
	if (!Width.matches(desc->Width, desc))
		return false;
	return true;
}

bool FuzzyMatchResourceDesc::matches(const D3D11_BUFFER_DESC *desc) const
{
	if (!matches_buffer)
		return false;

	if (!check_common_resource_fields(desc))
		return false;

	if (!ByteWidth.matches(desc->ByteWidth, desc))
		return false;
	if (!StructureByteStride.matches(desc->StructureByteStride, desc))
		return false;
	return true;
}

bool FuzzyMatchResourceDesc::matches(const D3D11_TEXTURE1D_DESC *desc) const
{
	if (!matches_tex1d)
		return false;

	if (!check_common_resource_fields(desc))
		return false;
	if (!check_common_texture_fields(desc))
		return false;

	if (!ArraySize.matches(desc->ArraySize, desc))
		return false;
	return true;
}

bool FuzzyMatchResourceDesc::matches(const D3D11_TEXTURE2D_DESC *desc) const
{
	if (!matches_tex2d)
		return false;

	if (!check_common_resource_fields(desc))
		return false;
	if (!check_common_texture_fields(desc))
		return false;

	if (!Height.matches(desc->Height, desc))
		return false;
	if (!ArraySize.matches(desc->ArraySize, desc))
		return false;
	if (!SampleDesc_Count.matches(desc->SampleDesc.Count, desc))
		return false;
	if (!SampleDesc_Quality.matches(desc->SampleDesc.Quality, desc))
		return false;
	return true;
}

bool FuzzyMatchResourceDesc::matches(const D3D11_TEXTURE3D_DESC *desc) const
{
	if (!matches_tex3d)
		return false;

	if (!check_common_resource_fields(desc))
		return false;
	if (!check_common_texture_fields(desc))
		return false;

	if (!Height.matches(desc->Height, desc))
		return false;
	if (!Depth.matches(desc->Depth, desc))
		return false;
	return true;
}

void FuzzyMatchResourceDesc::set_resource_type(D3D11_RESOURCE_DIMENSION type)
{
	switch(type) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			matches_tex1d = matches_tex2d = matches_tex3d = false;
			return;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			matches_buffer = matches_tex2d = matches_tex3d = false;
			return;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			matches_buffer = matches_tex1d = matches_tex3d = false;
			return;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			matches_buffer = matches_tex1d = matches_tex2d = false;
			return;
	}
}

bool FuzzyMatchResourceDesc::update_types_matched()
{
	// This will remove the flags for types of resources we cannot match
	// based on what fields we are matching and what resource types they
	// apply to. We do not set a flag if it was already cleared, since the
	// user may have already specified a specific resource type. If we are
	// left with no possible resource types we can match we will return
	// false so that the caller knows this is invalid.

	if (FuzzyMatchOp::ALWAYS != ByteWidth.op
	 || FuzzyMatchOp::ALWAYS != StructureByteStride.op)
		matches_tex1d = matches_tex2d = matches_tex3d = false;

	if (FuzzyMatchOp::ALWAYS != MipLevels.op
	 || FuzzyMatchOp::ALWAYS != Format.op
	 || FuzzyMatchOp::ALWAYS != Width.op)
		matches_buffer = false;

	if (FuzzyMatchOp::ALWAYS != Height.op)
		matches_buffer = matches_tex1d = false;

	if (FuzzyMatchOp::ALWAYS != Depth.op)
		matches_buffer = matches_tex1d = matches_tex2d = false;

	if (FuzzyMatchOp::ALWAYS != ArraySize.op)
		matches_buffer = matches_tex3d = false;

	if (FuzzyMatchOp::ALWAYS != SampleDesc_Count.op
	 || FuzzyMatchOp::ALWAYS != SampleDesc_Quality.op)
		matches_buffer = matches_tex1d = matches_tex3d = false;

	return matches_buffer || matches_tex1d || matches_tex2d || matches_tex3d;
}

static bool matches_draw_info(TextureOverride *tex_override, DrawCallInfo *call_info)
{
	if (!tex_override->has_draw_context_match)
		return true;

	if (!call_info)
		return false;

	if (!tex_override->match_index_count.matches_uint(call_info->IndexCount))
		return false;
	if (!tex_override->match_first_index.matches_uint(call_info->FirstIndex))
		return false;
	if (!tex_override->match_vertex_count.matches_uint(call_info->VertexCount))
		return false;
	if (!tex_override->match_first_vertex.matches_uint(call_info->FirstVertex))
		return false;
	if (!tex_override->match_instance_count.matches_uint(call_info->InstanceCount))
		return false;
	if (!tex_override->match_first_instance.matches_uint(call_info->FirstInstance))
		return false;

	return true;
}

void find_texture_override_for_hash(uint32_t hash, TextureOverrideMatches *matches, DrawCallInfo *call_info)
{
	TextureOverrideMap::iterator i;
	TextureOverrideList::iterator j;

	i = lookup_textureoverride(hash);
	if (i == G->mTextureOverrideMap.end())
		return;

	for (j = i->second.begin(); j != i->second.end(); j++) {
		if (matches_draw_info(&(*j), call_info))
			matches->push_back(&(*j));
	}
}

static uint32_t get_hash_for_resource(ID3D11Resource* resource)
{
	if (!resource)
		return 0;

	EnterCriticalSectionPretty(&G->mCriticalSection);
	uint32_t hash = GetResourceHash(resource);
	LeaveCriticalSection(&G->mCriticalSection);

	return hash;
}

TextureOverrideFuzzyMatches* get_fuzzy_matches_by_draw_info(DrawCallInfo* call_info)
{
	if (call_info->IndexCount)
	{
		auto it = G->mTextureOverrideDrawIndexMap.find(call_info->IndexCount);
		if (it != G->mTextureOverrideDrawIndexMap.end()) {
			return &it->second;
		}
	}
	else if (call_info->VertexCount)
	{
		auto it = G->mTextureOverrideDrawVertexMap.find(call_info->VertexCount);
		if (it != G->mTextureOverrideDrawVertexMap.end()){
			return &it->second;
		}
	}
	return nullptr;
}

void find_texture_overrides_by_hash_from_fuzzy_matches(uint32_t hash, TextureOverrideFuzzyMatches* fuzzy_matches, TextureOverrideMatches* matches, DrawCallInfo* call_info)
{
	TextureOverrideFuzzyMatches::iterator it;

	for (it = fuzzy_matches->begin(); it != fuzzy_matches->end(); ++it) {
		if (it->hash == hash && matches_draw_info(it->texture_override, call_info)) {
			matches->push_back(it->texture_override);
		}
	}
}

void find_texture_overrides_for_resource_by_hash_from_fuzzy_matches(ID3D11Resource* resource, TextureOverrideFuzzyMatches* fuzzy_matches, TextureOverrideMatches* matches, DrawCallInfo* call_info)
{
	uint32_t hash = get_hash_for_resource(resource);
	if (!hash)
		return;

	find_texture_overrides_by_hash_from_fuzzy_matches(hash, fuzzy_matches, matches, call_info);
}

// find_texture_overrides_for_desc without the draw context filter, for caching:
template <typename DescType>
static void collect_fuzzy_texture_overrides_for_desc(const DescType *desc, std::vector<TextureOverride*> *out)
{
	FuzzyTextureOverrides::iterator i;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		Profiling::texture_override_fuzzy_match_overhead.count++;
		Profiling::start(&profiling_state);
	}

	for (i = G->mFuzzyTextureOverrides.begin(); i != G->mFuzzyTextureOverrides.end(); i++) {
		if ((*i)->matches(desc))
			out->push_back((*i)->texture_override);
	}

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		Profiling::end(&profiling_state, &Profiling::texture_override_fuzzy_match_overhead);
		if (!out->empty())
			Profiling::texture_override_fuzzy_match_overhead.hits++;
	}
}

static void collect_fuzzy_texture_overrides_for_resource(ID3D11Resource *resource, std::vector<TextureOverride*> *out)
{
	D3D11_RESOURCE_DIMENSION dimension;
	resource->GetType(&dimension);
	switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
		{
			D3D11_BUFFER_DESC desc;
			((ID3D11Buffer*)resource)->GetDesc(&desc);
			return collect_fuzzy_texture_overrides_for_desc(&desc, out);
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		{
			D3D11_TEXTURE1D_DESC desc;
			((ID3D11Texture1D*)resource)->GetDesc(&desc);
			return collect_fuzzy_texture_overrides_for_desc(&desc, out);
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		{
			D3D11_TEXTURE2D_DESC desc;
			((ID3D11Texture2D*)resource)->GetDesc(&desc);
			return collect_fuzzy_texture_overrides_for_desc(&desc, out);
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		{
			D3D11_TEXTURE3D_DESC desc;
			((ID3D11Texture3D*)resource)->GetDesc(&desc);
			return collect_fuzzy_texture_overrides_for_desc(&desc, out);
		}
	}
}

void InvalidateTextureOverrideCandidates()
{
	EnterCriticalSectionPretty(&G->mResourcesLock);

	for (auto &entry : G->mResources) {
		entry.second.texture_override_candidates_valid = false;
		entry.second.texture_override_candidates.hash_matches = NULL;
		entry.second.texture_override_candidates.fuzzy_matches.clear();
	}

	LeaveCriticalSection(&G->mResourcesLock);
}

// Must be called with G->mCriticalSection held, and the returned candidates
// read before releasing it: they are built and stored in ResourceHandleInfo
// here, so concurrent draws on deferred contexts must not race on them.
//
// hash_matches is keyed on the whole-resource hash (handle_info->hash), so
// it is only valid for lookups by that hash. Region hash lookups (a vertex
// or index buffer shared by several meshes, see track_region_hashes) do
// their own hash matching by region_hash and only use fuzzy_matches from
// here, which depend on the resource description alone and are therefore
// the same for every region of the buffer.
TextureOverrideCandidates* get_texture_override_candidates(ID3D11Resource *resource)
{
	ResourceHandleInfo *handle_info = GetResourceHandleInfo(resource);
	if (!handle_info)
		return NULL;

	TextureOverrideCandidates *candidates = &handle_info->texture_override_candidates;

	if (!handle_info->texture_override_candidates_valid) {
		if (!G->mFuzzyTextureOverrides.empty())
			collect_fuzzy_texture_overrides_for_resource(resource, &candidates->fuzzy_matches);

		handle_info->texture_override_candidates_valid = true;
		handle_info->texture_override_hash = handle_info->hash + 1; // force rebuild below
	}

	if (handle_info->texture_override_hash != handle_info->hash) {
		candidates->hash_matches = NULL;

		if (handle_info->hash && !G->mTextureOverrideMap.empty()) {
			TextureOverrideMap::iterator i = lookup_textureoverride(handle_info->hash);
			if (i != G->mTextureOverrideMap.end())
				candidates->hash_matches = &i->second;
		}

		handle_info->texture_override_hash = handle_info->hash;
	}

	return candidates;
}

// Fuzzy (match_*) matching only, from the per resource cache. Used by the
// region hash path, which has already done its hash matching by region_hash
// and must not use the cached whole-resource hash_matches.
void find_fuzzy_texture_overrides_for_resource(ID3D11Resource *resource, TextureOverrideMatches *matches, DrawCallInfo *call_info)
{
	if (G->mFuzzyTextureOverrides.empty())
		return;

	Profiling::State profiling_state;
	size_t matches_before = 0;
	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		matches_before = matches->size();
		Profiling::texture_override_candidates_lookup_overhead.count++;
		Profiling::start(&profiling_state);
	}

	EnterCriticalSectionPretty(&G->mCriticalSection);
	TextureOverrideCandidates *candidates = get_texture_override_candidates(resource);
	if (candidates) {
		for (TextureOverride *to : candidates->fuzzy_matches) {
			if (matches_draw_info(to, call_info))
				matches->push_back(to);
		}
	}
	LeaveCriticalSection(&G->mCriticalSection);

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		Profiling::end(&profiling_state, &Profiling::texture_override_candidates_lookup_overhead);
		if (matches->size() > matches_before)
			Profiling::texture_override_candidates_lookup_overhead.hits++;
	}
}

template <typename DescType>
static void find_texture_overrides_for_desc(const DescType *desc, TextureOverrideMatches *matches, DrawCallInfo *call_info)
{
	FuzzyTextureOverrides::iterator i;
	Profiling::State profiling_state;
	size_t matches_before = 0;

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		matches_before = matches->size();
		Profiling::texture_override_fuzzy_match_overhead.count++;
		Profiling::start(&profiling_state);
	}

	for (i = G->mFuzzyTextureOverrides.begin(); i != G->mFuzzyTextureOverrides.end(); i++) {
		if ((*i)->matches(desc) && matches_draw_info((*i)->texture_override, call_info))
			matches->push_back((*i)->texture_override);
	}

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		Profiling::end(&profiling_state, &Profiling::texture_override_fuzzy_match_overhead);
		if (matches->size() > matches_before)
			Profiling::texture_override_fuzzy_match_overhead.hits++;
	}
}

template <typename DescType>
void find_texture_overrides(uint32_t hash, const DescType *desc, TextureOverrideMatches *matches, DrawCallInfo *call_info)
{
	find_texture_override_for_hash(hash, matches, call_info);
	if (!matches->empty()) {
		// If we got a result it was matched by hash - that's an exact
		// match and we don't process any fuzzy matches
		return;
	}

	find_texture_overrides_for_desc(desc, matches, call_info);
}
// Explicit template expansion is necessary to generate these functions for
// the compiler to generate them so they can be used from other source files:
template void find_texture_overrides<D3D11_BUFFER_DESC>(uint32_t hash, const D3D11_BUFFER_DESC *desc, TextureOverrideMatches *matches, DrawCallInfo *call_info);
template void find_texture_overrides<D3D11_TEXTURE1D_DESC>(uint32_t hash, const D3D11_TEXTURE1D_DESC *desc, TextureOverrideMatches *matches, DrawCallInfo *call_info);
template void find_texture_overrides<D3D11_TEXTURE2D_DESC>(uint32_t hash, const D3D11_TEXTURE2D_DESC *desc, TextureOverrideMatches *matches, DrawCallInfo *call_info);
template void find_texture_overrides<D3D11_TEXTURE3D_DESC>(uint32_t hash, const D3D11_TEXTURE3D_DESC *desc, TextureOverrideMatches *matches, DrawCallInfo *call_info);

void find_texture_overrides_for_resource(ID3D11Resource *resource, TextureOverrideMatches *matches, DrawCallInfo *call_info)
{
	if (G->mTextureOverrideMap.empty() && G->mFuzzyTextureOverrides.empty())
		return;

	Profiling::State profiling_state;
	size_t matches_before = 0;
	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		matches_before = matches->size();
		Profiling::texture_override_candidates_lookup_overhead.count++;
		Profiling::start(&profiling_state);
	}

	// Hash matches first, then fuzzy matches, as the uncached lookup did.
	// Resources without handle info (custom resources, back buffer, shared
	// resources) have no candidates and match nothing:
	EnterCriticalSectionPretty(&G->mCriticalSection);
	TextureOverrideCandidates *candidates = get_texture_override_candidates(resource);
	if (candidates) {
		if (candidates->hash_matches) {
			for (TextureOverride &to : *candidates->hash_matches) {
				if (matches_draw_info(&to, call_info))
					matches->push_back(&to);
			}
		}
		for (TextureOverride *to : candidates->fuzzy_matches) {
			if (matches_draw_info(to, call_info))
				matches->push_back(to);
		}
	}
	LeaveCriticalSection(&G->mCriticalSection);

	if (Profiling::mode == Profiling::Mode::SUMMARY) {
		Profiling::end(&profiling_state, &Profiling::texture_override_candidates_lookup_overhead);
		if (matches->size() > matches_before)
			Profiling::texture_override_candidates_lookup_overhead.hits++;
	}
}

template <typename DescType>
static const TextureOverride *find_texture_override_filter_index_for_desc(const DescType *desc, DrawCallInfo *call_info, bool *any_match)
{
	// The fuzzy set is sorted in ascending priority order, so reverse iteration
	// finds the highest priority matches first. The first one that both matches
	// and sets a filter_index is our answer, so we don't have to scan the rest.
	FuzzyTextureOverrides::reverse_iterator i;

	for (i = G->mFuzzyTextureOverrides.rbegin(); i != G->mFuzzyTextureOverrides.rend(); i++) {
		if ((*i)->matches(desc) && matches_draw_info((*i)->texture_override, call_info)) {
			if (any_match)
				*any_match = true;
			if ((*i)->texture_override->filter_index != FLT_MAX)
				return (*i)->texture_override;
		}
	}

	return NULL;
}

static const TextureOverride *find_texture_override_filter_index_for_resource_desc(ID3D11Resource* resource, DrawCallInfo* call_info, bool* any_match)
{
	D3D11_RESOURCE_DIMENSION dimension;
	const TextureOverride *best;

	resource->GetType(&dimension);
	switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
		{
			ID3D11Buffer* buf = (ID3D11Buffer*)resource;
			D3D11_BUFFER_DESC buf_desc;
			buf->GetDesc(&buf_desc);
			best = find_texture_override_filter_index_for_desc(&buf_desc, call_info, any_match);
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		{
			ID3D11Texture1D* tex1d = (ID3D11Texture1D*)resource;
			D3D11_TEXTURE1D_DESC tex1d_desc;
			tex1d->GetDesc(&tex1d_desc);
			best = find_texture_override_filter_index_for_desc(&tex1d_desc, call_info, any_match);
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		{
			ID3D11Texture2D* tex2d = (ID3D11Texture2D*)resource;
			D3D11_TEXTURE2D_DESC tex2d_desc;
			tex2d->GetDesc(&tex2d_desc);
			best = find_texture_override_filter_index_for_desc(&tex2d_desc, call_info, any_match);
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		{
			ID3D11Texture3D* tex3d = (ID3D11Texture3D*)resource;
			D3D11_TEXTURE3D_DESC tex3d_desc;
			tex3d->GetDesc(&tex3d_desc);
			best = find_texture_override_filter_index_for_desc(&tex3d_desc, call_info, any_match);
			break;
		}
		default:
			best = NULL;
			break;
	}

	return best;
}

static const TextureOverride *find_texture_override_filter_index_for_hash(uint32_t hash, DrawCallInfo *call_info, bool *any_match)
{
	TextureOverrideMap::iterator i;
	TextureOverrideList::reverse_iterator j;

	if (G->mTextureOverrideMap.empty())
		return NULL;

	i = lookup_textureoverride(hash);
	if (i == G->mTextureOverrideMap.end())
		return NULL;

	// The override list for a hash is sorted by priority, so reverse iteration
	// finds the highest priority entry that set a filter_index first.
	for (j = i->second.rbegin(); j != i->second.rend(); j++) {
		if (matches_draw_info(&(*j), call_info)) {
			if (any_match)
				*any_match = true;
			if (j->filter_index != FLT_MAX)
				return &(*j);
		}
	}

	return NULL;
}

const TextureOverride *find_texture_override_filter_index_for_resource_fuzzy(ID3D11Resource *resource, DrawCallInfo *call_info, bool *any_match)
{
	if (G->mFuzzyTextureOverrides.empty())
		return NULL;

	return find_texture_override_filter_index_for_resource_desc(resource, call_info, any_match);
}

// Exact-hash-match tail of the filter_index lookups: the fuzzy scan that runs
// before this (see FindTextureFilterIndex) can skip the hashing entirely when
// a fuzzy match wins, so this only handles the hash-dependent paths.
const TextureOverride *find_texture_override_filter_index_for_resource_by_hash(ID3D11Resource *resource, DrawCallInfo *call_info, bool *any_match)
{
	if (G->mTextureOverrideMap.empty())
		return NULL;

	uint32_t hash = get_hash_for_resource(resource);
	if (!hash)
		return NULL;

	return find_texture_override_filter_index_for_hash(hash, call_info, any_match);
}

const TextureOverride *find_texture_override_filter_index_from_fuzzy_matches(ID3D11Resource *resource, uint32_t region_hash, TextureOverrideFuzzyMatches *fuzzy_matches, DrawCallInfo *call_info, bool *any_match)
{
	uint32_t hash = region_hash;
	const TextureOverride *best = NULL;
	TextureOverrideFuzzyMatches::iterator it;

	// Same as FindTextureOverrides - if we couldn't compute a region hash, fall
	// back to matching candidates by the full resource hash.
	if (!hash)
		hash = get_hash_for_resource(resource);
	if (!hash)
		return NULL;

	// These candidates aren't sorted by priority, so we iterate forward and
	// remember the latest match that set a filter_index to reproduce the
	// "last entry in the list wins" rule.
	for (it = fuzzy_matches->begin(); it != fuzzy_matches->end(); ++it) {
		if (it->hash == hash && matches_draw_info(it->texture_override, call_info)) {
			if (any_match)
				*any_match = true;
			if (it->texture_override->filter_index != FLT_MAX)
				best = it->texture_override;
		}
	}

	return best;
}

bool TextureOverrideLess(const struct TextureOverride &lhs, const struct TextureOverride &rhs)
{
	// For texture create time overrides we want the highest priority
	// texture override to take precedence, which will happen if it is
	// processed last. Same goes for texture filtering. If the priorities
	// are equal, we use the ini section name for sorting to make sure that
	// we get consistent results.

	if (lhs.priority != rhs.priority)
		return lhs.priority < rhs.priority;
	return lhs.ini_section < rhs.ini_section;
}

bool FuzzyMatchResourceDescLess::operator() (const std::shared_ptr<FuzzyMatchResourceDesc> &lhs, const std::shared_ptr<FuzzyMatchResourceDesc> &rhs) const
{
	return TextureOverrideLess(*lhs->texture_override, *rhs->texture_override);
}

// Initialize page versioning used for fast invalidation.
// Each page tracks a monotonically increasing "version" that invalidates
// all cached entries (offsets) that belong to that page.
// NOTE: Pages do NOT store hashes; they only invalidate offset-based entries.
void RegionHashesCache::Initialize(size_t buffer_size)
{
	if (data_size != buffer_size) {
		//LogInfo("RegionHashesCache::Initialize buffer_size=%d \n", buffer_size);
		UINT num_pages = (UINT)((buffer_size + PAGE_SIZE - 1) / PAGE_SIZE);
		page_versions.assign(num_pages, 0);
		if (cache)
			cache->clear();
	}
	else
	{
		Clear();
	}
}

// Store hash together with the current page version.
// This allows fast invalidation by comparing stored version vs current page version.
void RegionHashesCache::Add(const RegionHashKeyL2& key, uint32_t hash)
{
	if (!cache)
		cache = std::make_unique<FlatHashMap<RegionHashKeyL2, RegionCacheEntry, RegionHashKeyHasherL2>>(page_versions.size() / (PAGE_SIZE / HASHES_PER_PAGE));

	// Compute page index for this offset.
	UINT page = key.offset / PAGE_SIZE;
	if (page >= page_versions.size())
		return;

	RegionCacheEntry entry;
	entry.hash = hash;
	entry.version = page_versions[page];

	cache->insert(key, entry);
}

uint32_t RegionHashesCache::Get(const RegionHashKeyL2& key)
{
	if (!cache)
		return 0;

	UINT page = key.offset / PAGE_SIZE;
	if (page >= page_versions.size())
		return 0;

	// Lookup exact offset (hot path, performance critical).
	const RegionCacheEntry* entry = cache->find_ptr(key);
	if (!entry)
		return 0;

	// Validate against page version
	// If page version changed, this entry is stale.
	if (entry->version != page_versions[page])
		return 0;

	return entry->hash;
}

size_t RegionHashesCache::GetSize()
{
	return cache ? cache->size() : 0;
}

// Invalidate a byte range by bumping page versions.
// This avoids iterating over cache entries.
void RegionHashesCache::Invalidate(UINT start, UINT end)
{
	if (page_versions.empty())
		return;

	UINT start_page = start / PAGE_SIZE;
	if (start_page >= page_versions.size())
		return;

	UINT end_page = (end - 1) / PAGE_SIZE;
	end_page = std::min(end_page, (UINT)page_versions.size() - 1);

	if (start_page > end_page)
		return;

	// Incrementing version invalidates ALL entries mapped to that page.
	// This is O(pages), not O(entries), very important for performance.
	for (UINT p = start_page; p <= end_page; ++p) {
		++page_versions[p];
	}

	//LogInfo("RegionHashesCache::Invalidate start=%d, end=%d, start_page=%d, end_page=%d\n", start, end, start_page, end_page);
}

// Full reset of cache and versioning.
// Used when buffer contents are fully replaced or invalid.
void RegionHashesCache::Clear()
{
	//LogInfo("RegionHashesCache::Clear\n");
	if (cache)
		cache->clear();
	// Reset all versions so existing entries (if any reused) become invalid.
	std::fill(page_versions.begin(), page_versions.end(), 0);
}

// Initializes CPU-side snapshot buffer.
// This buffer allows hashing without repeated GPU Map() calls.
void ResourceHandleInfo::InitializeDataCache(size_t size, size_t offset)
{
	//LogInfo("InitializeDataCache size=%d\n", size);
	cached_data.reset();
	cached_data_offset = offset;
	cached_data_size = size;

	// Initialize region hashes cache.
	if (!region_hashes_cache)
		region_hashes_cache = std::make_unique<RegionHashesCache>();
	// Initialize region cache for this buffer size.
	region_hashes_cache->Initialize(size);
}

void ResourceHandleInfo::SetDataCache(void* src, size_t size)
{
	if (!src)
		return;

	InitializeDataCache(size);

	// Adopt memory pointer as shared_ptr, no re-allocation involved.
	cached_data = std::shared_ptr<uint8_t[]>(static_cast<uint8_t*>(src), free);

	//cached_data_hash = crc32c_hw(0, GetCachedData(), size);
	//LogInfo("SetDataCache size=%d, data_hash=%08lx\n", size, cached_data_hash);
}

void ResourceHandleInfo::SetDataCacheRegion(const void* src, size_t region_size, UINT offset)
{
	if (!src || !region_size)
		return;

	// Cannot write partial region if cache not initialized.
	if (!cached_data_size) {
		LogInfo("SetDataCacheRegion Failed (not initialized): offset=%u, region_size=%zu!\n", offset, region_size);
		return;
	}

	if (offset > cached_data_size || region_size > cached_data_size - offset){
		LogInfo("SetDataCacheRegion Failed (out of bounds): offset=%u, region_size=%zu, dst_size=%zu!\n", offset, region_size, cached_data_size);
		return;
	}

	//LogInfo("SetDataCacheRegion: offset=%d, region_size=%d!\n", offset, region_size);

	// Recreate cache if it was invalidated but size is still known.
	if (!cached_data) {
		cached_data = std::shared_ptr<uint8_t[]>(new uint8_t[cached_data_size]);
		cached_data_offset = 0;
	}
		
	// Update only the affected region.
	memcpy(GetCachedData() + offset, src, region_size);

	// Invalidate only affected pages (cheap, avoids clearing the whole cache).
	if (region_hashes_cache)
		region_hashes_cache->Invalidate(offset, offset + (UINT)region_size);

	//cached_data_hash = crc32c_hw(0, cached_data, cached_data_size);
}

uint8_t* ResourceHandleInfo::GetCachedData() {
	return cached_data.get() + cached_data_offset;
}

// Clears all cached region hashes and invalidates the CPU-side buffer snapshot.
// This forces region hashes to be recomputed the next time they are requested.
void ResourceHandleInfo::ClearDataCache()
{
	if (!cached_data_size)
		return;

	//LogInfo("ResourceHandleInfo::ClearDataCache\n");

	cached_data.reset();
	cached_data_offset = 0;
	cached_data_size = 0;

	// Drop all cached hashes and CPU snapshot.
	if (region_hashes_cache)
		region_hashes_cache->Clear();
}

void ResourceHandleInfo::CacheRegionHash(const RegionHashKeyL2& key, uint32_t hash)
{
	if (region_hashes_cache)
		region_hashes_cache->Add(key, hash);
}

uint32_t ResourceHandleInfo::GetCachedRegionHash(const RegionHashKeyL2& key)
{
	if (!region_hashes_cache)
		return 0;
	return region_hashes_cache->Get(key);
}

void ResourceHandleInfo::InitializeSubresourceTracking(UINT mipLevels, UINT arraySize, bool dataUploaded)
{
	mip_levels = mipLevels;
	array_size = arraySize;

	resource_generation = 0;

	const UINT subresource_count = mipLevels * arraySize;

	subresource_generations.assign(subresource_count, 0);

	if (dataUploaded && subresource_count > 0) {
		// Treat initial data as one resource-generation event.
		++resource_generation;
		std::fill(subresource_generations.begin(), subresource_generations.end(), resource_generation);
	}
}

void ResourceHandleInfo::ProcessSubresourceUpdate(UINT subresource, bool fullSubresource, bool discard)
{
	if (mip_levels == 0 || subresource >= subresource_generations.size())
		return;

	const bool wasInitialized = subresource_generations[subresource] != 0;

	// Every update/discard is a new generation event.
	// Never reset this counter.
	++resource_generation;

	// With discard, previous resource contents are no longer guaranteed.
	if (discard)
		std::fill(subresource_generations.begin(), subresource_generations.end(), 0);

	// A full upload initializes the destination subresource.
	// A partial non-discard update preserves initialization
	// only if the subresource was already initialized.
	if (fullSubresource || (!discard && wasInitialized))
		subresource_generations[subresource] = resource_generation;
}

void ResourceHandleInfo::ProcessResourceCopy(const ResourceHandleInfo* srcInfo)
{
	if (mip_levels == 0)
		return;

	// A CopyResource operation is one generation event for the destination.
	++resource_generation;

	const size_t count = subresource_generations.size();

	// If the source isn't tracked, or its subresource layout doesn't match,
	// we cannot reliably determine which destination subresources are valid.
	if (!srcInfo ||
		srcInfo->mip_levels != mip_levels ||
		srcInfo->array_size != array_size ||
		srcInfo->subresource_generations.size() != count)
	{
		std::fill(subresource_generations.begin(), subresource_generations.end(), 0);
	}
	else
	{
		// Copy initialization state, not generation numbers.
		// Every initialized destination subresource was updated by this copy.
		for (size_t i = 0; i < count; ++i)
		{
			subresource_generations[i] = srcInfo->subresource_generations[i] != 0 ? resource_generation : 0;
		}
	}
}

void ResourceHandleInfo::ProcessSubresourceCopy(UINT dstSubresource, bool sourceInitialized, bool fullDestinationSubresource, bool discard)
{
	if (mip_levels == 0 || dstSubresource >= subresource_generations.size())
		return;

	const bool wasInitialized = IsSubresourceUploaded(dstSubresource);

	// One generation event per copy operation.
	++resource_generation;

	// Discard can invalidate contents outside the copied region, including other subresources.
	if (discard)
		std::fill(subresource_generations.begin(), subresource_generations.end(), 0);

	if (sourceInitialized && (fullDestinationSubresource || (!discard && wasInitialized)))
		subresource_generations[dstSubresource] = resource_generation;
	else if (!sourceInitialized)
		subresource_generations[dstSubresource] = 0;
}

void ResourceHandleInfo::ProcessGenerateMips(UINT mostDetailedMip, UINT viewMipLevels, UINT firstArraySlice, UINT viewArraySize)
{
	if (mip_levels == 0 ||
		mostDetailedMip >= mip_levels ||
		firstArraySlice >= array_size)
		return;

	// UINT_MAX means all remaining mip levels / array slices.
	const UINT availableMips = mip_levels - mostDetailedMip;
	const UINT availableSlices = array_size - firstArraySlice;

	viewMipLevels = (viewMipLevels == UINT_MAX) ? availableMips : (std::min)(viewMipLevels, availableMips);

	viewArraySize = (viewArraySize == UINT_MAX) ? availableSlices : (std::min)(viewArraySize, availableSlices);

	// Nothing to generate if the view contains only one mip.
	if (viewMipLevels <= 1 || viewArraySize == 0)
		return;

	// One generation event for the entire GenerateMips operation.
	++resource_generation;

	for (UINT slice = firstArraySlice; slice < firstArraySlice + viewArraySize; ++slice)
	{
		const UINT sourceSubresource = D3D11CalcSubresource(mostDetailedMip, slice, mip_levels);

		// Generated mips are only considered initialized when
		// their source mip was already initialized.
		const bool sourceInitialized = subresource_generations[sourceSubresource] != 0;

		// The source mip itself is unchanged.
		for (UINT mip = mostDetailedMip + 1; mip < mostDetailedMip + viewMipLevels; ++mip)
		{
			const UINT subresource = D3D11CalcSubresource(mip, slice, mip_levels);
			subresource_generations[subresource] = sourceInitialized ? resource_generation : 0;
		}
	}
}

bool ResourceHandleInfo::IsSubresourceUploaded(UINT subresource) const
{
	return subresource < subresource_generations.size() && subresource_generations[subresource];
}

uint64_t ResourceHandleInfo::GetSubresourceGeneration(UINT subresource) const
{
	return subresource < subresource_generations.size() ? subresource_generations[subresource] : 0;
}

UINT ResourceHandleInfo::GetSubresourceIndex(UINT mip, UINT arraySlice) const
{
	if (mip >= mip_levels || arraySlice >= array_size)
		return UINT_MAX;

	return D3D11CalcSubresource(mip, arraySlice, mip_levels);
}

UINT ResourceHandleInfo::FindOptimalMip(const D3D11_TEXTURE2D_DESC& desc, UINT min_mip_size, uint64_t min_generation)
{
	if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.MipLevels == 0)
		return UINT_MAX;

	for (UINT i = 0; i < desc.MipLevels; ++i)
	{
		// Search from smallest to largest, or largest to smallest.
		const UINT mip = min_mip_size ? desc.MipLevels - 1 - i : i;

		// Enforce minimum side length only when preferring smaller mips.
		// Mip 0 is always eligible as a fallback.
		if (min_mip_size && mip != 0)
		{
			const UINT width = (std::max)(1u, desc.Width >> mip);
			const UINT height = (std::max)(1u, desc.Height >> mip);

			if ((std::min)(width, height) < min_mip_size)
				continue;
		}

		const UINT subresource = D3D11CalcSubresource(mip, 0, desc.MipLevels);
		const uint64_t generation = GetSubresourceGeneration(subresource);

		// Skip mip without uploaded data or below required generation.
		if (!generation || (min_generation && generation < min_generation))
			continue;

		return mip;
	}

	return UINT_MAX;
}

// Helper function that clears region hash cache for a specific D3D resource.
// Used when the underlying resource contents may have changed.
void ClearResourceRegionHashCache(ID3D11Resource* resource)
{
	CriticalSectionGuard(&G->mCriticalSection);
	ResourceHandleInfo* info = GetResourceHandleInfo(resource);
	if (!info)
		return;
	info->ClearDataCache();
}

// Creates a CPU-readable snapshot of the buffer contents and stores it
// in handle_info->cached_data. The snapshot is taken through a staging
// resource so the GPU buffer can be safely read by the CPU.
static bool CacheBufferData(HackerContext* context, ID3D11Buffer* buffer, ResourceHandleInfo* handle_info)
{
	// WARNING: Everything below may cause GPU/CPU sync and stall.
	// This is the slow path and should be rare.

	ID3D11DeviceContext* mOrigContext1 = context->GetPassThroughOrigContext1();

	// Query the buffer size.
	D3D11_BUFFER_DESC desc;
	buffer->GetDesc(&desc);

	// Prevent caching if it's not enabled for any of this buffer's bind flags.
	if ((desc.BindFlags & (D3D11_BIND_FLAG)G->cache_resource_data) == 0)
		return false;

	// Acquire a cached staging buffer. Buffers are pooled by size and reused
	// across calls to avoid repeated CreateBuffer() overhead.
	ID3D11Buffer* staging = context->GetReadbackBuffer(desc.ByteWidth);

	if (!staging) {
		LogInfo("CacheBufferData: Failed to acquire staging buffer\n");
		return false;
	}

	// Allocate a CPU-owned copy. The mapped staging memory becomes invalid
	// after Unmap(), so the contents must be copied before releasing it.
	void* copy = malloc(desc.ByteWidth);
	if (!copy) {
		LogInfo("CacheBufferData: Out of memory\n");
		return false;
	}

	// Copy the original GPU buffer contents into the staging buffer.
	// Copy only the valid region. Staged destination buffer can be larger than source.
	D3D11_BOX box = {};
	box.left = 0;
	box.right = desc.ByteWidth;
	box.top = 0;
	box.bottom = 1;
	box.front = 0;
	box.back = 1;

	mOrigContext1->CopySubresourceRegion(staging, 0, 0, 0, 0, buffer, 0, &box);

	// Map the staging buffer for CPU readback.
	D3D11_MAPPED_SUBRESOURCE mapped;
	HRESULT hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);

	if (FAILED(hr)) {
		LogInfo("CacheBufferData: Map(D3D11_MAP_READ) failed (hr=0x%08X)\n", hr);
		free(copy);
		return false;
	}

	// Preserve the contents before unmapping the staging resource.
	memcpy(copy, mapped.pData, desc.ByteWidth);

	context->Unmap(staging, 0);

	// Store a CPU copy of the entire buffer so region hashes can be
	// computed without re-mapping the resource multiple times.
	EnterCriticalSectionPretty(&G->mCriticalSection);
	handle_info->SetDataCache(copy, desc.ByteWidth);
	LeaveCriticalSection(&G->mCriticalSection);

	//handle_info->cached_data_hash = crc32c_hw(0, handle_info->cached_data, handle_info->cached_data_size);
	//LogInfo("Fallback CacheBufferData size=%d, hash=%08lx, data_hash=%08lx, pResource=0x%p\n", desc.ByteWidth, handle_info->hash, handle_info->cached_data_hash, buffer);

	return true;
}

UINT GetVertexBufferRegionOffset(UINT stride, DrawCallInfo* call_info, UINT byte_offset)
{
	UINT byte_size = stride * call_info->FirstVertex;
	return byte_offset + byte_size;
}

UINT GetIndexBufferRegionOffset(DXGI_FORMAT format, DrawCallInfo* call_info, UINT byte_offset)
{
	UINT index_stride = (format == DXGI_FORMAT_R32_UINT) ? 4 : 2;
	UINT byte_size = index_stride * call_info->FirstIndex;
	return byte_offset + byte_size;
}

// Computes the byte size of the vertex buffer region used by a draw call.
// Used to determine how much data should be hashed for change detection.
UINT GetVertexBufferRegionSize(UINT stride, DrawCallInfo* call_info)
{
	// If VertexCount is not provided, estimate it from the index count.
	// 0.15 * x + 3
	UINT vertex_count = call_info->VertexCount > 0 ? call_info->VertexCount : (3 * call_info->IndexCount + 10) / 20 + 3;
	UINT region_size = stride * vertex_count;
	//LogInfo("GetVertexBufferRegionSize region_size=%d, stride=%d, VertexCount=%d, IndexCount=%d \n", region_size, stride, call_info->VertexCount, call_info->IndexCount);
	return region_size;
}

// Computes the byte size of the index buffer region referenced by a draw call.
UINT GetIndexBufferRegionSize(DXGI_FORMAT format, DrawCallInfo* call_info)
{
	UINT index_stride = (format == DXGI_FORMAT_R32_UINT) ? 4 : 2;
	UINT region_size = index_stride * call_info->IndexCount;
	//LogInfo("GetIndexBufferRegionSize region_size=%d, stride=%d, IndexCount=%d \n", region_size, index_stride, call_info->IndexCount);
	return region_size;
}

// Global "L3" cache with per-frame reset in HackerSwapChain::Present.
// Optimized for single global "entry point" into TextureOverride's, e.g. `CheckTextureOverride = ib` from global ShaderRegEx.
// Usually, total number of handles is 5-10 times bigger than of ones bound to some specific slot.
// So lookup in dedicated continuous container is expected to be always faster than one in huge unordered map. 
FlatHashMap<RegionHashKeyL3, uint32_t, RegionHashKeyHasherL3> region_hashes_global_cache(1024);

void ClearRegionHashesGlobalCache()
{
	region_hashes_global_cache.clear();
}

// Returns a CRC32 hash for a specific region of the buffer.
// The hash is cached per offset to avoid recomputing it for repeated draw calls.
// When `custom_resource` is supplied, it's used instead of a `buffer` as input.
uint32_t GetRegionHash(HackerContext* context, ID3D11Buffer* buffer, UINT offset, UINT size, CustomResource* custom_resource)
{
	if (!context || !buffer || !size) {
		return 0;
	}

	// Lookup offset in fast L3 cache without any locking involved.
	RegionHashKeyL3 level_3_cache_key{ (uint64_t)buffer, offset, size };
	if (uint32_t* h = region_hashes_global_cache.find_ptr(level_3_cache_key))
	{
		//LogInfo("GetRegionHash: From L3 cache: hash=%08lx, offset=%d, size=%d, pResource=0x%p, cache_size=%d \n", *h, offset, size, buffer, region_hashes_global_cache.size());
		return *h;
	}

	EnterCriticalSectionPretty(&G->mCriticalSection);

	// Acquire HandleInfo. For dozens of thousands of handles in unordered_map, usually it's more expensive than L3 cache lookup. 
	ResourceHandleInfo* handle_info = (custom_resource == nullptr) ? GetResourceHandleInfo(buffer) : custom_resource->GetHandleInfo();
	if (!handle_info) {
		LeaveCriticalSection(&G->mCriticalSection);
		return 0;
	}

	uint32_t hash;

	// Lookup offset in L2 cache. This one is slower and requires `handle_info` lookup.
	RegionHashKeyL2 level_2_cache_key{ (uint64_t)offset, size };
	hash = handle_info->GetCachedRegionHash(level_2_cache_key);
	if (hash) {
		region_hashes_global_cache.insert(level_3_cache_key, hash);
		LeaveCriticalSection(&G->mCriticalSection);
		//LogInfo("GetRegionHash: From L2 cache: hash=%08lx, offset=%d, size=%d, full_hash=%08lx, pResource=0x%p, cache_size=%d \n", hash, offset, size, handle_info->hash, buffer, handle_info->region_hashes_cache->GetSize());
		return hash;
	}

	// Check if cached buffer snapshot exists in RAM
	if (!handle_info->cached_data_size) {
		LeaveCriticalSection(&G->mCriticalSection);
		if (custom_resource == nullptr) {
			// Stall GPU to fetch buffer data from VRAM.
			if (!CacheBufferData(context, buffer, handle_info)) {
				return 0;
			}
		} else {
			// Region hashing of custom resources is allowed only for lightweight "views" to cached pipeline data (ref or full copies).
			// Avoid stalling GPU for custom resources if data is not available.
			return 0;
		}
		EnterCriticalSectionPretty(&G->mCriticalSection);
	}

	// Pointer to the start of the requested region within the cached buffer cannot be outside of upper bound.
	if (offset >= handle_info->cached_data_size) {
		LeaveCriticalSection(&G->mCriticalSection);
		return 0;
	}

	// Upper bound of requested region must stay within the buffer size.
	UINT max_region_size = (UINT)(handle_info->cached_data_size - offset);
	if (size > max_region_size) {
		size = max_region_size;
	}

	// Make pointer for given offset in L1 cache (raw data).
	const uint8_t* ptr = handle_info->GetCachedData() + offset;

	// Compute CRC32 hash for the region.
	hash = crc32c_hw(0, ptr, size);

	// Store computed region hash in the L2 cache (local per ResourceHandleInfo).
	handle_info->CacheRegionHash(level_2_cache_key, hash);
	// Store computed region hash in the L3 cache (global per-frame).
	region_hashes_global_cache.insert(level_3_cache_key, hash);

	LeaveCriticalSection(&G->mCriticalSection);

	//LogInfo("GetRegionHash: New hash: frame=%d, hash=%08lx, offset=%d, size=%d, full_hash=%08lx, pResource=0x%p, cache_size=%d, data_hash=%08lx \n", G->frame_no, hash, offset, size, handle_info->hash, buffer, handle_info->region_hashes_cache->GetSize(), handle_info->cached_data_hash);

	return hash;
}

float BitCastToFloat(uint32_t bits)
{
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

uint32_t BitCastToUint(float bits)
{
	uint32_t value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

float EncodeFloat30(const uint32_t hash)
{
	// IEEE-754 float layout:
	//   [ sign:1 ][ exponent:8 ][ mantissa:23 ]
	//
	// We encode 30 bits as:
	//   [ exponent payload:7 ][ mantissa payload:23 ]
	//
	// The sign bit is always zero, and the exponent range is limited to [1, 128] so we never produce:
	//   exponent == 0   -> zero / subnormal values
	//   exponent == 255 -> infinity / NaN values
	//
	// This guarantees that float equality behaves exactly like integer equality for all encoded values.

	// Keep 30 bits.
	constexpr uint32_t payload_mask = 0x3FFFFFFFu; // Lower 30 bits
	uint32_t payload = hash & payload_mask;

	// Upper 7 bits become the exponent.
	// Add 1 so the exponent range is [1, 128] instead of [0, 127].
	uint32_t exponent = 1u + (payload >> 23);

	// Lower 23 bits become the mantissa.
	constexpr uint32_t mantissa_mask = 0x007FFFFFu; // Lower 23 bits
	uint32_t mantissa = payload & mantissa_mask;

	// Construct the final IEEE-754 bit pattern.
	uint32_t float_bits = (exponent << 23) | mantissa;

	// TODO: Replace with std::bit_cast<float> after C++20 upgrade
	return BitCastToFloat(float_bits);
}

uint64_t HashPointer(const void* p)
{
	uint64_t x = reinterpret_cast<uint64_t>(p);

	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;  // Murmur finalizer for better bit-mixing
	x ^= x >> 33;

	return x;
}

uint32_t HashUnsigned32(uint32_t u)
{
	u ^= u >> 16;
	u *= 0x85ebca6b; // Murmur finalizer for better bit-mixing
	u ^= u >> 13;

	return u;
}

// Number of bits allocated to each axis.
constexpr uint32_t X_BITS = 12; // Points to the right.
constexpr uint32_t Y_BITS = 8;  // Points straight up.
constexpr uint32_t Z_BITS = 12; // Points away from the camera (depth increases deeper into the screen).

constexpr uint32_t X_MASK = (1u << X_BITS) - 1; // 4095
constexpr uint32_t Y_MASK = (1u << Y_BITS) - 1; // 255
constexpr uint32_t Z_MASK = (1u << Z_BITS) - 1; // 4095

constexpr uint32_t X_SIZE = 1u << X_BITS; // 4096
constexpr uint32_t Y_SIZE = 1u << Y_BITS; // 256
constexpr uint32_t Z_SIZE = 1u << Z_BITS; // 4096

constexpr uint32_t X_SHIFT = Y_BITS + Z_BITS;
constexpr uint32_t Y_SHIFT = Z_BITS;
constexpr uint32_t Z_SHIFT = 0;

// Quantizes XYZ coords to grid cells.
inline int32_t WorldToCell(float v, float cell_size)
{
	return (int32_t)std::floor(v / cell_size);
}

// Wraps coordinate into the representable range for a given axis, forcing it to stay within 4096x256x4096 cells grid. 
// Coordinates are stored modulo the axis size, effectively treating the grid as a torus along each dimension.
inline uint32_t WrapCellCoord(int32_t c, uint32_t mask)
{
    return static_cast<uint32_t>(c) & mask;
}

// Converts world position to grid cell coordinates and packs them into a 32-bit unsigned integer.
// X and Z receive more bits because most scenes span a much larger horizontal area than vertical height.
// Layout: [ X:12 bits ][ Y:8 bits ][ Z:12 bits ]
uint32_t PackCellCoords(float x, float y, float z, float cell_size)
{
    return (WrapCellCoord(WorldToCell(x, cell_size), X_MASK) << X_SHIFT) |
           (WrapCellCoord(WorldToCell(y, cell_size), Y_MASK) << Y_SHIFT) |
            WrapCellCoord(WorldToCell(z, cell_size), Z_MASK);
}

// Unpacks packed grid coordinates back into their wrapped integer ranges:
//   X: 0..4095, Y: 0..255, Z: 0..4095
GridPos UnpackCellCoords(uint32_t packed)
{
	return {
		(packed >> (Y_BITS + Z_BITS)) & X_MASK,
		(packed >> Z_BITS) & Y_MASK,
		 packed & Z_MASK
	};
}

// Computes the shortest wrapped distance between two coordinates along a single axis.
template <uint32_t Size>
inline uint32_t AxisDistance(uint32_t a, uint32_t b)
{
	uint32_t d = (a > b) ? (a - b) : (b - a);

	// Wrap around the torus.
	uint32_t wrapped = Size - d;
	return d < wrapped ? d : wrapped;
}

// Computes Chebyshev distance between two packed grid positions.
// Diagonal movement has the same cost as axis-aligned movement:
//   0 0      0 1
//   1 0  ->  0 0
//         ^- Chebyshev Distance == 1.
uint32_t SpatialDistanceChebyshev(const GridPos& a, const GridPos& b)
{
	uint32_t dx = AxisDistance<X_SIZE>(a.x, b.x);
	uint32_t dy = AxisDistance<Y_SIZE>(a.y, b.y);
	uint32_t dz = AxisDistance<Z_SIZE>(a.z, b.z);

	return (std::max)(dx, (std::max)(dy, dz));
}

// Returns the packed 4096x256x4096 cell grid coordinates corresponding to the world position.
// The packed value can be compared directly for cell equality and stored in single 32-bit container.
// When `custom_resource` is supplied, it's used instead of a `buffer` as input.
uint32_t GetSpatialHash(HackerContext* context, ID3D11Buffer* buffer, UINT offset_x, UINT offset_y, UINT offset_z, float cell_size, CustomResource* custom_resource)
{
	if (!context || !buffer) {
		return 0;
	}

	// Use zero size to share the cache with region hashes, which are always non-zero.
	uint32_t size = 0;

	// Lookup offset in fast L3 cache without any locking involved.
	//RegionHashKeyL3 level_3_cache_key{ (uint64_t)buffer, offset_x, size };
	//if (uint32_t* h = region_hashes_global_cache.find_ptr(level_3_cache_key))
	//{
	//	//LogInfo("GetSpatialHash: From L3 cache: hash=%08lx, pResource=0x%p, cache_size=%d \n", *h, buffer, region_hashes_global_cache.size());
	//	return *h;
	//}

	EnterCriticalSectionPretty(&G->mCriticalSection);

	// Acquire HandleInfo. For dozens of thousands of handles in unordered_map, usually it's more expensive than L3 cache lookup. 
	ResourceHandleInfo* handle_info = (custom_resource == nullptr) ? GetResourceHandleInfo(buffer) : custom_resource->GetHandleInfo();
	if (!handle_info) {
		LeaveCriticalSection(&G->mCriticalSection);
		return 0;
	}

	uint32_t hash;

	// Lookup offset in L2 cache. This one is slower and requires `handle_info` lookup.
	RegionHashKeyL2 level_2_cache_key{ (uint64_t)offset_x, size };
	hash = handle_info->GetCachedRegionHash(level_2_cache_key);
	if (hash) {
		//region_hashes_global_cache.insert(level_3_cache_key, hash);
		LeaveCriticalSection(&G->mCriticalSection);
		//LogInfo("GetSpatialHash: From L2 cache: hash=%08lx, full_hash=%08lx, pResource=0x%p, cache_size=%d \n", hash, handle_info->hash, buffer, handle_info->region_hashes_cache->GetSize());
		return hash;
	}

	// Check if cached buffer snapshot exists in RAM
	if (!handle_info->cached_data_size) {
		LeaveCriticalSection(&G->mCriticalSection);
		if (custom_resource == nullptr) {
			// Stall GPU to fetch buffer data from VRAM.
			if (!CacheBufferData(context, buffer, handle_info)) {
				return 0;
			}
		}
		else {
			// Region hashing of custom resources is allowed only for lightweight "views" to cached pipeline data (ref or full copies).
			// Avoid stalling GPU for custom resources if data is not available.
			return 0;
		}
		EnterCriticalSectionPretty(&G->mCriticalSection);
	}

	// Calculate the minimal buffer size required to fit requested X Y Z offsets.
	UINT min_buffer_size = std::max({offset_x, offset_y, offset_z}) * 4 + 4;

	// Ensure upper bound does not exceed buffer size.
	if (min_buffer_size >= handle_info->cached_data_size) {
		LeaveCriticalSection(&G->mCriticalSection);
		return 0;
	}

	// Make pointer for given offset in L1 cache (raw data).
	const uint8_t* ptr = handle_info->GetCachedData();

	const float* data = reinterpret_cast<const float*>(ptr);

	// Compute spatial hash for the 3D coordinates.
	hash = PackCellCoords(data[offset_x], data[offset_y], data[offset_z], cell_size);

	// Store computed region hash in the L2 cache (local per ResourceHandleInfo).
	handle_info->CacheRegionHash(level_2_cache_key, hash);
	// Store computed region hash in the L3 cache (global per-frame).
	//region_hashes_global_cache.insert(level_3_cache_key, hash);

	LeaveCriticalSection(&G->mCriticalSection);

	//LogInfo("GetSpatialHash: New hash: frame=%d, hash=%08lx, x=%.3f, y=%.3f, z=%.3f, full_hash=%08lx, pResource=0x%p, cache_size=%d\n", G->frame_no, hash, data[offset_x], data[offset_y], data[offset_z], handle_info->hash, buffer, handle_info->region_hashes_cache->GetSize());

	return hash;
}

// Returns a 64-bit difference hash (dHash) for a Texture2D resource.
// The hash is cached per resource and generation to avoid redundant GPU computations.
// Selects an appropriate mip level based on the preferred size and available texture data.
// - When `rehash_updated_mip` is enabled, the hash is recalculated using the latest updated mip.
// - When `view` is supplied, its format is used for shader resource sampling.
bool GetDhash(HackerContext* context, ID3D11Resource* resource, UINT prefer_mip_size, bool rehash_updated_mip, uint64_t& out_hash, ID3D11View* view)
{
	out_hash = 0;

	if (!context || !resource)
		return false;

	D3D11_RESOURCE_DIMENSION dimension;
	resource->GetType(&dimension);

	if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
		return false;

	auto* texture = static_cast<ID3D11Texture2D*>(resource);

	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);

	DXGI_FORMAT format = desc.Format;

	// Prefer the format of the actual SRV (may be required for typeless resources and sRGB views).
	if (view)
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		static_cast<ID3D11ShaderResourceView*>(view)->GetDesc(&srvDesc);
		format = srvDesc.Format;
	}

	UINT mip_level = UINT_MAX;

	ResourceHandleInfo* handle_info = nullptr;

	bool has_resource_dhash = false;

	// Check the cache and select a mip while holding the global lock.
	{
		CriticalSectionGuard(&G->mCriticalSection);

		handle_info = GetResourceHandleInfo(resource);

		if (handle_info)
		{
			if (handle_info->dhash_generation == handle_info->resource_generation && handle_info->dhash_generation != 0)
			{
				// Use cached dhash. Same generation means there were no data uploads to texture resource since last calculation.
				out_hash = handle_info->dhash;
				has_resource_dhash = true;
			}
			else
			{
				// By default, calculate dhash only if it wasn't calculated yet.
				bool compute_dhash = handle_info->dhash_generation == 0;
				uint64_t min_mip_generation = 0;

				// If requested, recalculate a cached dHash if new texture data was uploaded to any mip level.
				if (!compute_dhash)
				{
					compute_dhash = rehash_updated_mip;
					// Request the latest updated mip.
					if (compute_dhash)
						min_mip_generation = handle_info->resource_generation;
				}

				if (!compute_dhash)
					handle_info->dhash_generation = handle_info->resource_generation;
				else
					mip_level = handle_info->FindOptimalMip(desc, prefer_mip_size, min_mip_generation);
			}
		}
	}

	// Compute outside the global critical section.
	if (!has_resource_dhash && handle_info && mip_level != UINT_MAX)
	{
		HRESULT hr = context->ComputeDHash(texture, mip_level, format, out_hash);

		if (FAILED(hr))
		{
			LogDebugW(L"DHash calculation failed. mip=%u, hr=0x%08X\n", mip_level, hr);

			return false;
		}

		has_resource_dhash = true;

		// Store the computed hash.
		{
			CriticalSectionGuard(&G->mCriticalSection);

			handle_info = GetResourceHandleInfo(resource);

			if (handle_info)
			{
				handle_info->dhash = out_hash;
				handle_info->dhash_generation = handle_info->resource_generation;
				handle_info->dhash_mip_level = mip_level;
			}
		}
	}

	return true;
}

unsigned HammingDistance(uint64_t a, uint64_t b)
{
	// Treat an all-zero dHash as maximally different from any non-zero dHash.
	// A zero dHash is produced when:
	// * All 64 luminance comparison operations produce zero bits.
	// * The flat-color fallback produces an all-zero RGBA value.
	// This safeguard prevents false near-matches between zero-hash images
	// and non-zero hashes that differ in only a few bits.
	if ((a == 0) != (b == 0))
		return 64;

	return static_cast<unsigned>(__popcnt64(a ^ b));
}