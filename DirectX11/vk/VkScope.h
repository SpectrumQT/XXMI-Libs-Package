#pragma once

struct TextureHashQuery;

#include <stdint.h>

#include <memory>
#include <span>
#include <string>
#include <vector>

#include <d3d11.h>

// What the engine is answered while it runs for a draw of a Vulkan game, see
// VkDrawPath.h. Asked through dx12/DrawPath, which the shim context goes to
// for whatever the mods have not bound themselves, with the lock of
// dx12/Bridge.h held.

bool VkInDrawScope();
class FrameCapture;
void VkScopeDump(FrameCapture &session, ID3D11Resource *resource, const std::wstring &name, UINT stride, UINT offset);
ID3D11RenderTargetView* VkScopeRenderTarget(UINT slot);
ID3D11DepthStencilView* VkScopeDepthStencil();
void VkScopeNoteConstantCopy(ID3D11Resource *destination, ID3D11Resource *source);
// stage is a Dx12ShaderStage
bool VkScopeHasShader(int stage);
// Buffer offsets are relative to the binding, including when several slots share one allocation.
ID3D11Buffer* VkScopeVertexBuffer(UINT slot, UINT *stride);
ID3D11Buffer* VkScopeIndexBuffer(DXGI_FORMAT *format);
// The constant buffer a D3D11 shader of the stage would have at the register,
// with what the draw has there for its contents. Not referenced.
ID3D11Buffer* VkScopeConstantBuffer(int stage, UINT slot);
bool VkScopeReadConstant(int stage, UINT slot, UINT offset, void *data, UINT bytes, bool require_read_only);
// The same for a buffer the shader reads as a whole, which is what it has at
// a t register. NULL for a texture. Not referenced.
ID3D11ShaderResourceView* VkScopeShaderResource(int stage, UINT slot);
struct VkBufferBinding;
std::shared_ptr<VkBufferBinding> VkScopeRetainBuffer(ID3D11Resource *resource);
DXGI_FORMAT VkScopeOriginalPixelFormat(UINT slot);
void VkScopePrefetchShaderResources(int stage, UINT slots, bool formats_only = false);
// What the shader of the stage declares, by the same registers. NULL if it
// has none.
struct ShaderBindings;
struct MaterialMaps {
	uint32_t resolved = 0;
	uint8_t slots[32];
};
MaterialMaps *VkScopeMaterialMaps(const ShaderBindings &bindings);
const ShaderBindings* VkScopeShaderBindings(int stage);
// The vertex input of the draw's pipeline as an input layout would describe
// it, for the engine to make one of that reads the vertices of a mod. Vulkan
// has no semantics: an element of four unsigned integers is taken for
// BLENDINDICES, and the others are ATTRIBUTE with their location for index.
// False if the pipeline could not be made again with another.
bool VkScopeInputElements(std::vector<D3D11_INPUT_ELEMENT_DESC> *elements);
// The layout the engine made of those, which the context has set until a mod
// sets another. Not referenced.
void VkScopeSetGameLayout(ID3D11InputLayout *layout);
ID3D11InputLayout* VkScopeGameLayout();
// The hash the engine keeps that layout by, 0 until one was made for the
// pipeline of the draw: the elements are not put together for every draw of
// a mod to find the layout they make
UINT64 VkScopeLayoutHash();
void VkScopeSetLayoutHash(UINT64 hash);
struct ModDraw;
void VkScopeDraw(bool indexed, std::span<const ModDraw> draws);

// A resource of the shim that is marked as mirrored is going
struct ShimResource;
void VkScopeForgetResource(ShimResource *resource);
// That much of the shadow of a resource that is marked as shadow_pending is
// about to be read. The version of the resource changes if that had the
// shadow written.
void VkScopeFillShadow(ShimResource *resource, UINT64 offset, UINT64 size);
// The resource of one that is marked as upload_pending is about to be read by
// a list of the shim, and is given what the game has there by now. False if
// the requested range could not be uploaded.
bool VkScopeUploadShadow(ShimResource *resource, UINT64 offset, UINT64 size);
// Before the shadow of a resource is written: what the above has threads of
// its own fill in is waited for
void VkScopeFinishRefresh(const ShimResource *resource);
// Before returning the game's mapped buffers to it at submission.
void VkScopeFinishRefresh();

// After the configuration was read again
void VkModsConfigReloaded();

// With the shim lock held: true while the frames of the engine are counted by
// what the game's Vulkan device submits. VkModsFramesBySubmission stops that
// when the game has submitted nothing for a while, VkModsCountsFrames only
// tells.
bool VkModsFramesBySubmission(uint64_t ticks);
bool VkModsCountsFrames();
// With the lock of dx12/Bridge.h held: true while the game has a Vulkan
// device, whose draws D3D12 frame analysis does not see
bool VkModsHaveDevice();
std::shared_ptr<const std::vector<uint32_t>> VkShaderCode(UINT64 hash);

// For GetRegionHash. False if the buffer is not one of the above, and the
// hash is the engine's to work out.
bool VkScopeRegionHash(ID3D11Buffer *buffer, UINT offset, UINT size, uint32_t *hash);

bool VkScopeTextureDHash(ID3D11View *view, UINT preferred, bool rehash, TextureHashQuery &query);
