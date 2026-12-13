#pragma once

#include "ShimObjects.h"

bool ShimAnalyzeElementwiseCompute(const ShimShader &shader, std::vector<UINT> &param_rows);
HRESULT ShimCreateBuffer(const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *data, ID3D11Buffer **out,
		bool prefer_mapped);

// The D3D11 device the engine creates its objects on. There is one, and it
// lives as long as the process.
class ShimDevice final : public ID3D11Device1
{
public:
	volatile LONG mRef;
	ShimPrivateData mPrivate;

	ShimDevice();

#include "generated/ShimDevice.decl.inl"
};

// Copy CPU memory into a resource of ours. For a texture the data is one
// whole subresource with rows row_pitch apart. A resource that is evicted and
// cannot be made resident now keeps the write in deferred_writes. A buffer
// write that covers byte_width has a rename for it skip copying the old
// contents.
bool ShimWriteBuffer(ShimResource *resource, UINT64 offset, const void *data, UINT64 size, bool allow_defer = true);
class FileContents;
bool ShimUploadFile(ShimResource *resource, const FileContents &file, size_t offset, size_t bytes);
// Gives a buffer that only had its contents in CPU memory a resource with
// those contents, for the GPU to write to
bool ShimBufferToGpu(ShimResource *resource);
bool ShimUploadShadow(ShimResource *resource, UINT64 offset, UINT64 size);
void ShimCopyTextureRows(BYTE *dst, SIZE_T dst_pitch, const BYTE *src, SIZE_T src_pitch, SIZE_T src_slice_pitch,
		SIZE_T row_size, UINT rows, UINT depth);
bool ShimWriteSubresource(ShimResource *resource, UINT subresource, const void *data, UINT row_pitch, UINT slice_pitch,
		bool allow_defer = true);
// How subresource 0 lies in an upload, as GetCopyableFootprints says. Any of
// the four may be NULL.
void ShimFootprint(ShimResource *resource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout, UINT *rows, UINT64 *row_size, UINT64 *total);
// Copies the shadow of a texture with write_pending to it. Dx12ShimTransition
// does, which whatever uses a resource goes through first.
bool ShimFlushWrite(ShimResource *resource);
// Makes the writes kept in deferred_writes. Dx12ShimTransition does, once the
// resource is resident again. False if some are still kept.
bool ShimApplyDeferredWrites(ShimResource *resource);
// Gives the resource a fresh D3D12 resource with the contents of the one it
// has, which the game's lists that use it keep: for a write those lists are
// not to see, see Bridge.h. Dx12ShimTransition does it for any write. Without
// keep_contents the fresh one is left as it is, for a write of all of it.
bool ShimRenameResource(ShimResource *resource, bool keep_contents);
// Lets go of the spares no list has used for a while, of every resource
void ShimTrimSpares();
// Lets go of all of a resource's spares, which ShimCountResource has
// already taken out of dx12_memory
void ShimForgetSpares(ShimResource *resource);
// Adds what the resource takes to dx12_memory, or with -1 takes it away
void ShimCountResource(ShimResource *resource, int sign);

bool Dx12ShimBufferDesc(const D3D11_BUFFER_DESC &buffer, D3D12_RESOURCE_DESC *desc);

// Gives a shader of ours the DXIL it was compiled to as well, see
// ShimShader::dxil_form
void ShimSetShaderDxil(ID3D11DeviceChild *shader, const void *bytecode, size_t length);

bool ShimSupportsShaderSpirv(const std::vector<uint32_t> &code);
bool ShimSetShaderSpirv(ID3D11DeviceChild *shader, ID3DBlob *bytecode, std::string *errors);

static inline UINT64 ShimAlign(UINT64 value, UINT64 alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}
