#include "PipelineRegistry.h"
#include "RayTrace.h"

#include <algorithm>
#include <charconv>
#include <deque>
#include <memory>
#include <mutex>
#include <ranges>
#include <wrl/client.h>
#include <unordered_map>
#include <type_traits>

#include "util.h"
#include "CmdState.h"
#include "DrawPath.h"
#include "../globals.h"

#include "Dxc.h"
#include "DxilMetadata.h"
#include "../ShaderDeclarations.h"
#include "DxilPatch.h"
#include "HashDump.h"
#include "ResourceTracker.h"
#include "../ByteCodeReader.h"
#include "../profiling.h"
#include "../ShaderCache.h"
#include "../ShaderStats.h"
#include "../RenderTrace.h"

const char *const dx12_stage_names[DX12_STAGE_COUNT] = { "vs", "ps", "gs", "hs", "ds", "cs" };

static SRWLOCK shader_lock = SRWLOCK_INIT;
static std::unordered_map<UINT64, Dx12ShaderInfo*> shaders;
static std::vector<const Dx12ShaderInfo*> shader_list;

static SRWLOCK pipeline_lock = SRWLOCK_INIT;
static std::unordered_map<ID3D12PipelineState*, std::shared_ptr<Dx12PipelineInfo>> pipelines;

volatile bool dx12_keep_shader_bytecode;
volatile bool dx12_config_loaded;
std::atomic<unsigned> dx12_access_stages;
static volatile bool graphics_dxil;

static SRWLOCK signature_lock = SRWLOCK_INIT;
static std::unordered_map<ID3D12RootSignature*, Dx12RootSignatureInfo*> signatures;
static std::vector<Dx12RootSignatureInfo*> retired_signatures;

// -----------------------------------------------------------------------------
// Shader and root signature blobs share the DXBC container format: a 32 byte
// header ending in the number of parts, the offset of each part, and parts
// made of a four character code, a size and that many bytes of data.
//
// Everything is read through bounds checked loads. These blobs come from the
// game and a root signature can be created from any memory it likes.

struct Blob {
	const BYTE *data;
	size_t size;
};

static bool read32(Blob blob, size_t offset, UINT32 *value)
{
	if (offset > blob.size || blob.size - offset < 4)
		return false;
	memcpy(value, blob.data + offset, 4);
	return true;
}

static bool find_part(Blob container, const char *fourcc, Blob *part)
{
	UINT32 count, offset, size, i;

	if (!container.data || container.size < 32 || memcmp(container.data, "DXBC", 4))
		return false;
	if (!read32(container, 28, &count) || count > 256)
		return false;

	for (i = 0; i < count; i++) {
		if (!read32(container, 32 + (size_t)i * 4, &offset) || !read32(container, (size_t)offset + 4, &size))
			return false;
		if (memcmp(container.data + offset, fourcc, 4))
			continue;
		if (container.size - offset - 8 < size)
			return false;
		part->data = container.data + offset + 8;
		part->size = size;
		return true;
	}

	return false;
}

std::span<const BYTE> Dx12DxilProgram(const D3D12_SHADER_BYTECODE &bytecode)
{
	Blob part;
	if (!find_part({static_cast<const BYTE*>(bytecode.pShaderBytecode), bytecode.BytecodeLength}, "DXIL", &part))
		return {};
	return {part.data, part.size};
}

static bool same_string(Blob blob, UINT32 a, UINT32 b)
{
	for (; a < blob.size && b < blob.size; a++, b++) {
		if (blob.data[a] != blob.data[b])
			return false;
		if (!blob.data[a])
			return true;
	}
	return false;
}

// The output signature: a count, 4 bytes that are not used, and an element for
// each output that starts with the offset of its semantic name. OSG1, which
// DXIL has, puts a stream number before that and is 8 bytes longer.
UINT Dx12ReadPixelTargets(const void *bytecode, size_t size, UINT &mask)
{
	static const char name[] = "SV_Target";
	Blob container = { (const BYTE*)bytecode, size }, part;
	const bool wide = find_part(container, "OSG1", &part);
	mask = 0xff;
	UINT32 count, offset, index, targets = 0, slots = 0;
	if ((!wide && !find_part(container, "OSGN", &part)) || !read32(part, 0, &count) || count > 64)
		return 0;

	for (UINT i = 0; i < count; i++) {
		const size_t base = 8 + i * (wide ? 32 : 24) + (wide ? 4 : 0);
		if (!read32(part, base, &offset) || offset >= part.size || !read32(part, base + 4, &index))
			return 0;
		if (part.size - offset >= sizeof(name) && !_strnicmp((const char*)part.data + offset, name, sizeof(name))) {
			if (index >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
				return 0;
			slots |= 1u << index;
			targets++;
		}
	}
	mask = slots;
	return targets;
}

// The elements of the signature parts in full: name, index, system value,
// component type, register, mask, read/write mask. The *SG1 form has a
// stream number in front and a minimum precision after. OSG5, the output of
// a DXBC geometry shader with streams, has only the stream number in front.
// Of an output with stream numbers only the elements of stream 0, the one
// rasterized, are read.
bool Dx12ReadSignature(const void *bytecode, size_t size, bool output, std::vector<Dx12SignatureElement> *elements)
{
	Blob container = { (const BYTE*)bytecode, size }, part;
	UINT32 count, offset, value, stream, i;
	size_t entry, base;
	bool stream_first, stream_zero_only = false;

	elements->clear();
	if (find_part(container, output ? "OSG1" : "ISG1", &part)) {
		entry = 32;
		stream_first = true;
		stream_zero_only = output;
	} else if (find_part(container, output ? "OSGN" : "ISGN", &part)) {
		entry = 24;
		stream_first = false;
	} else if (output && find_part(container, "OSG5", &part)) {
		entry = 28;
		stream_first = stream_zero_only = true;
	} else {
		return false;
	}

	if (!read32(part, 0, &count) || count > 64)
		return false;
	for (i = 0; i < count; i++) {
		Dx12SignatureElement element = {};

		base = 8 + i * entry + (stream_first ? 4 : 0);
		if (stream_zero_only && (!read32(part, base - 4, &stream) || stream != 0))
			continue;
		if (!read32(part, base, &offset) || offset >= part.size)
			return false;
		strncpy_s(element.name, (const char*)part.data + offset, min(sizeof(element.name) - 1, part.size - offset));
		if (!read32(part, base + 4, &element.index) || !read32(part, base + 8, &element.system_value)
		    || !read32(part, base + 12, &element.component_type) || !read32(part, base + 16, &element.reg)
		    || !read32(part, base + 20, &value))
			return false;
		element.mask = value & 0xff;
		element.read_write_mask = (value >> 8) & 0xff;
		elements->push_back(element);
	}
	return true;
}

UINT Dx12TexcoordRegister(const std::vector<Dx12SignatureElement> &inputs, UINT index)
{
	for (const auto &input : inputs)
		if (input.index == index && !_stricmp(input.name, "TEXCOORD") && (input.mask & 3) == 3 &&
		    input.system_value == D3D_NAME_UNDEFINED && input.component_type == D3D_REGISTER_COMPONENT_FLOAT32)
			return input.reg;
	return UINT_MAX;
}

static void mark_registers(UINT64 *mask, unsigned words, UINT32 first, UINT32 count)
{
	UINT32 reg;

	for (reg = first; count && reg < words * 64; reg++, count--)
		mask[reg / 64] |= 1ull << (reg % 64);
}

static void record_srv_types(Dx12ShaderInfo *info, UINT first, UINT count, ShaderResourceType type)
{
	for (UINT slot = first; count && slot < ARRAYSIZE(info->srv_types); ++slot, --count)
		info->srv_types[slot] = type;
}

// PSV0, the pipeline state validation part of a DXIL container
// (DxilPipelineStateValidation.h in DirectXShaderCompiler):
//
//   u32 size of PSVRuntimeInfo, followed by that structure
//   u32 number of resources
//   u32 size of a resource record, if there are any resources
//   the records: u32 type, space, lower bound, upper bound, ...
static bool reflect_psv0(Blob psv, Dx12ShaderInfo *info)
{
	UINT32 info_size, count, record_size, type, space, lower, upper, i;
	size_t pos;

	if (!read32(psv, 0, &info_size))
		return false;
	pos = (size_t)info_size + 4;
	if (!read32(psv, pos, &count))
		return false;
	if (!count)
		return true;
	if (!read32(psv, pos + 4, &record_size) || record_size < 16 || count > 65536)
		return false;
	pos += 8;

	for (i = 0; i < count; i++, pos += record_size) {
		if (!read32(psv, pos, &type) || !read32(psv, pos + 4, &space)
		    || !read32(psv, pos + 8, &lower) || !read32(psv, pos + 12, &upper))
			return false;
		// PSVResourceType: 2 is a CBV, 3-5 SRVs, 6-9 UAVs
		if (upper < lower || type < 2)
			continue;
		if (type >= 6 && type <= 9)
			info->has_uav = true;
		if (space || type > 9) {
			info->unmasked = true;
			continue;
		}

		if (type == 2) {
			info->unmasked |= upper >= 64;
			mark_registers(&info->cbv, 1, lower, upper - lower + 1);
		} else if (type <= 5) {
			constexpr ShaderResourceType srv_types[] = {
				ShaderResourceType::TYPED, ShaderResourceType::RAW, ShaderResourceType::STRUCTURED
			};
			record_srv_types(info, lower, upper == UINT_MAX ? UINT_MAX : upper - lower + 1, srv_types[type - 3]);
			if (upper == UINT_MAX) {
				info->unbounded_srv = true;
			} else {
				info->unmasked |= upper >= 128;
				mark_registers(info->srv, 2, lower, upper - lower + 1);
				if (type == 4 || type == 5) {
					for (UINT slot = lower; slot < 128 && slot <= upper; slot++) {
						info->srv_dimension[slot] = D3D12_SRV_DIMENSION_BUFFER;
						info->srv_buffer[slot] = type == 4 ? DX12_BUFFER_RAW : 0;
					}
				}
			}
		} else {
			info->unmasked |= upper >= 64;
			mark_registers(&info->uav, 1, lower, upper == UINT_MAX ? 64 : upper - lower + 1);
			if (type >= 7) {
				for (UINT slot = lower; slot < 64 && slot <= upper; slot++) {
					info->uav_dimension[slot] = D3D12_UAV_DIMENSION_BUFFER;
					info->uav_buffer[slot] = type == 7 ? DX12_BUFFER_RAW : 0;
				}
			}
		}
	}

	return true;
}

// RDEF, the resource definitions of a DXBC shader: the number of resource
// bindings at offset 8, the offset of the first at 12 and the shader model
// version at 16. A binding is name, type, return type, dimension, samples,
// bind point, bind count and flags, each a u32, plus space and id for shader
// model 5.1.
UINT16 Dx12BufferBinding(D3D_SHADER_INPUT_TYPE type, D3D_RESOURCE_RETURN_TYPE component, UINT stride)
{
	switch (type) {
	case D3D_SIT_BYTEADDRESS:
	case D3D_SIT_UAV_RWBYTEADDRESS:
		return DX12_BUFFER_RAW;
	case D3D_SIT_STRUCTURED:
	case D3D_SIT_UAV_RWSTRUCTURED:
	case D3D_SIT_UAV_APPEND_STRUCTURED:
	case D3D_SIT_UAV_CONSUME_STRUCTURED:
	case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
		return stride && !(stride % 4) && stride <= D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ? (UINT16)stride : 0;
	default:
		switch (component) {
		case D3D_RETURN_TYPE_SINT: return DX12_BUFFER_SINT;
		case D3D_RETURN_TYPE_FLOAT:
		case D3D_RETURN_TYPE_UNORM:
		case D3D_RETURN_TYPE_SNORM: return DX12_BUFFER_FLOAT;
		default: return DX12_BUFFER_UINT;
		}
	}
}

static bool reflect_rdef(Blob rdef, Dx12ShaderInfo *info)
{
	UINT32 count, offset, version, type, reg, reg_count, space, i;
	UINT32 cb_count, cb_offset, name, cb_name, cb_size, j;
	size_t pos, record_size;

	if (!read32(rdef, 8, &count) || !read32(rdef, 12, &offset) || !read32(rdef, 16, &version) || count > 65536)
		return false;
	if (!read32(rdef, 0, &cb_count) || !read32(rdef, 4, &cb_offset) || cb_count > 65536)
		return false;
	record_size = (version & 0xffff) == 0x0501 ? 40 : 32;

	for (i = 0, pos = offset; i < count; i++, pos += record_size) {
		UINT32 component, dimension, stride;
		if (!read32(rdef, pos + 4, &type) || !read32(rdef, pos + 8, &component)
		    || !read32(rdef, pos + 12, &dimension) || !read32(rdef, pos + 16, &stride)
		    || !read32(rdef, pos + 20, &reg) || !read32(rdef, pos + 24, &reg_count))
			return false;
		space = 0;
		if (record_size == 40 && !read32(rdef, pos + 32, &space))
			return false;
		switch (type) {
			case D3D_SIT_UAV_RWTYPED:
			case D3D_SIT_UAV_RWSTRUCTURED:
			case D3D_SIT_UAV_RWBYTEADDRESS:
			case D3D_SIT_UAV_APPEND_STRUCTURED:
			case D3D_SIT_UAV_CONSUME_STRUCTURED:
			case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
				info->has_uav = true;
				break;
		}
		if (space) {
			info->unmasked |= type != D3D_SIT_SAMPLER;
			continue;
		}

		switch (type) {
			case D3D_SIT_CBUFFER:
				info->unmasked |= !reg_count || (UINT64)reg + reg_count > 64;
				mark_registers(&info->cbv, 1, reg, reg_count ? reg_count : 1);
				// The sizes are with the constant buffers, a list
				// of 24 byte records that starts with the name
				// and has the size at offset 12
				if (reg >= DX12_CB_SIZES || !read32(rdef, pos, &name))
					break;
				for (j = 0; j < cb_count; j++) {
					if (!read32(rdef, (size_t)cb_offset + j * 24, &cb_name)
					    || !read32(rdef, (size_t)cb_offset + j * 24 + 12, &cb_size))
						break;
					if (same_string(rdef, name, cb_name)) {
						info->cb_bytes[reg] = cb_size;
						break;
					}
				}
				break;
			case D3D_SIT_TBUFFER:
			case D3D_SIT_TEXTURE:
			case D3D_SIT_STRUCTURED:
			case D3D_SIT_BYTEADDRESS: {
				ShaderResourceType srv_type = ShaderResourceType::TYPED;
				if (type == D3D_SIT_STRUCTURED)
					srv_type = ShaderResourceType::STRUCTURED;
				else if (type == D3D_SIT_BYTEADDRESS)
					srv_type = ShaderResourceType::RAW;
				record_srv_types(info, reg, reg_count ? reg_count : UINT_MAX, srv_type);
				// A bind count of 0 is an unbounded array
				if (!reg_count) {
					info->unbounded_srv = true;
				} else {
					info->unmasked |= (UINT64)reg + reg_count > 128;
					mark_registers(info->srv, 2, reg, reg_count);
					BYTE view_dimension = type == D3D_SIT_TEXTURE && dimension != D3D_SRV_DIMENSION_BUFFEREX
						? (BYTE)dimension : (BYTE)D3D12_SRV_DIMENSION_BUFFER;
					for (UINT slot = reg; slot < 128 && slot - reg < reg_count; slot++) {
						info->srv_dimension[slot] = view_dimension;
						if (view_dimension == D3D12_SRV_DIMENSION_BUFFER)
							info->srv_buffer[slot] = Dx12BufferBinding((D3D_SHADER_INPUT_TYPE)type, (D3D_RESOURCE_RETURN_TYPE)component, stride);
					}
				}
				break;
			}
			case D3D_SIT_UAV_RWTYPED:
			case D3D_SIT_UAV_RWSTRUCTURED:
			case D3D_SIT_UAV_RWBYTEADDRESS:
			case D3D_SIT_UAV_APPEND_STRUCTURED:
			case D3D_SIT_UAV_CONSUME_STRUCTURED:
			case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
				info->unmasked |= !reg_count || (UINT64)reg + reg_count > 64;
				mark_registers(&info->uav, 1, reg, reg_count ? reg_count : 64);
				if (type != D3D_SIT_UAV_RWTYPED || dimension == D3D_SRV_DIMENSION_BUFFER) {
					for (UINT slot = reg; slot < 64 && slot - reg < reg_count; slot++) {
						info->uav_dimension[slot] = D3D12_UAV_DIMENSION_BUFFER;
						info->uav_buffer[slot] = Dx12BufferBinding((D3D_SHADER_INPUT_TYPE)type, (D3D_RESOURCE_RETURN_TYPE)component, stride);
					}
				}
				break;
			case D3D_SIT_SAMPLER:
				break;
			default:
				info->unmasked = true;
				break;
		}
	}

	return true;
}

bool Dx12ReflectShaderResources(const void *bytecode, size_t size, Dx12ShaderInfo *info, bool *no_heap_handles,
		ShaderSamplers *samplers)
{
	Blob container = { (const BYTE*)bytecode, size }, part;

	if (!bytecode || !size || !info)
		return false;
	if (find_part(container, "PSV0", &part)) {
		info->reflected = reflect_psv0(part, info);
		Dx12DxilResources resources;
		if (find_part(container, "DXIL", &part) && Dx12ReadDxilResources({ part.data, part.size }, &resources, no_heap_handles, dx12_track_rays)) {
			info->queries = std::move(resources.queries);
			info->skin_cache = std::move(resources.skin_cache);
			info->vertex_fetch = std::move(resources.vertex_fetch);
			info->input_rows = resources.input_rows;
			info->target_ids = resources.target_ids;
			if (samplers)
				*samplers = resources.samplers;
			for (const auto &cbuffer : resources.cbuffers) {
				if (!cbuffer.space && cbuffer.reg < DX12_CB_SIZES)
					info->cb_bytes[cbuffer.reg] = cbuffer.bytes;
			}
			for (UINT i = 0; i < resources.srv_dimensions.size(); ++i) {
				if (resources.srv_dimensions[i] && info->srv_types[i] == ShaderResourceType::TYPED)
					info->srv_dimension[i] = resources.srv_dimensions[i];
			}
			for (const auto &buffer : resources.structured) {
				if (buffer.space)
					continue;
				UINT16 stride = Dx12BufferBinding(D3D_SIT_STRUCTURED, D3D_RETURN_TYPE_MIXED, buffer.stride);
				if (!stride)
					continue;
				UINT limit = buffer.uav ? ARRAYSIZE(info->uav_buffer) : ARRAYSIZE(info->srv_buffer);
				auto *dimensions = buffer.uav ? info->uav_dimension : info->srv_dimension;
				auto *bindings = buffer.uav ? info->uav_buffer : info->srv_buffer;
				for (UINT slot = buffer.reg; slot < limit && slot - buffer.reg < buffer.count; slot++) {
					dimensions[slot] = buffer.uav ? (BYTE)D3D12_UAV_DIMENSION_BUFFER : (BYTE)D3D12_SRV_DIMENSION_BUFFER;
					bindings[slot] = stride;
				}
			}
		}
		return info->reflected;
	}
	if (find_part(container, "RDEF", &part))
		return info->reflected = reflect_rdef(part, info);
	return false;
}

struct GameShader : Dx12ShaderInfo {
	DxilPatchState patch;
	ShaderBindings declared;
	std::string text;
};

// The DXC disassembly names handles by SSA value. An indirect handle or
// unsupported load cannot establish a DX11 register and vector count.
static bool dxil_accesses(Blob code, ShaderBindings &bindings, const DxilTargetIds &target_ids)
{
	std::string assembly, errors;
	if (!Dx12DxcDisassemble(code.data, code.size, &assembly, &errors))
		return false;

	std::unordered_map<UINT, UINT> constants, textures;
	decltype(bindings.constant_buffers) accessed{};
	std::vector<uint8_t> sampled;
	std::vector<ShaderSample> samples;
	std::unordered_map<UINT, size_t> sample_values;
	struct Output {
		size_t sample = SIZE_MAX;
		unsigned channels = 0;
	};
	std::array<Output, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> outputs{};
	UINT discards = 0;
	for (auto range : std::string_view(assembly) | std::views::split('\n')) {
		std::string_view line(range.begin(), range.end());
		if (line.starts_with("  call void @dx.op.discard("))
			++discards;
		UINT id, slot, handle, index;
		auto number = [&](UINT &value) {
			const auto end = line.data() + line.size();
			auto result = std::from_chars(line.data(), end, value);
			if (result.ec != std::errc())
				return false;
			line.remove_prefix(result.ptr - line.data());
			return true;
		};
		auto consume = [&](std::string_view prefix) {
			if (!line.starts_with(prefix))
				return false;
			line.remove_prefix(prefix.size());
			return true;
		};
		if (consume("  call void @dx.op.storeOutput.f32(i32 5, i32 ")) {
			UINT channel;
			if (!number(index))
				continue;
			auto target = std::ranges::find(target_ids, index);
			if (target == target_ids.end())
				continue;
			auto &output = outputs[target - target_ids.begin()];
			if (!consume(", i32 0, i8 ") || !number(channel) || channel >= 4 || !consume(", float %") ||
			    !number(id) || !consume(")") || (output.channels & (1u << channel))) {
				output.channels = UINT_MAX;
				continue;
			}
			const auto source = sample_values.find(id);
			if (source == sample_values.end() || (output.channels && output.sample != source->second))
				output.channels = UINT_MAX;
			else {
				output.sample = source->second;
				output.channels |= 1u << channel;
			}
			continue;
		}
		if (!consume("  %") || !number(id))
			continue;
		if (consume(" = extractvalue %dx.types.ResRet.f32 %")) {
			UINT channel;
			if (number(handle) && consume(", ") && number(channel) && channel < 4) {
				auto found = sample_values.find(handle);
				if (found != sample_values.end())
					sample_values.emplace(id, found->second);
			}
			continue;
		}
		if (!line.starts_with(" = call %dx.types."))
			continue;
		if (consume(" = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 ")) {
			UINT kind, range_id;
			if (number(kind) && (kind == 0 || kind == 2) && consume(", i32 ") && number(range_id) &&
			    consume(", i32 ") && number(slot) && consume(", i1 false)"))
				(kind == 2 ? constants : textures).emplace(id, slot);
			continue;
		}
		const size_t call = line.find("@dx.op.");
		if (call == line.npos)
			continue;
		line.remove_prefix(call + 7);
		const bool cb_load = line.starts_with("cbufferLoad");
		if (!cb_load && !line.starts_with("sample") && !line.starts_with("textureLoad"))
			continue;
		const size_t args = line.find("(i32 ");
		if (args == line.npos)
			return false;
		line.remove_prefix(args + 5);
		UINT opcode;
		if (!number(opcode) || !consume(", %dx.types.Handle %") || !number(handle))
			return false;
		if (!cb_load) {
			auto found = textures.find(handle);
			if (found == textures.end() || found->second >= bindings.resources.size())
				return false;
			if (opcode >= 60 && opcode <= 63 && bindings.resources[found->second].dimension == D3D_SRV_DIMENSION_TEXTURE2D) {
				sample_values.emplace(id, samples.size());
				samples.push_back({discards, static_cast<uint8_t>(found->second), opcode == 61});
			}
			if (!std::ranges::contains(sampled, found->second))
				sampled.push_back(static_cast<uint8_t>(found->second));
			continue;
		}
		auto found = constants.find(handle);
		if (opcode != 59 || found == constants.end() || found->second >= accessed.size() || !consume(", i32 "))
			return false;
		slot = found->second;
		auto &cb = accessed[slot];
		if (line.starts_with('%')) {
			cb = { ShaderConstantBufferType::DYNAMIC_INDEXED, bindings.constant_buffers[slot].size };
		} else {
			if (!number(index) || !consume(")") || index >= bindings.constant_buffers[slot].size)
				return false;
			if (cb.type != ShaderConstantBufferType::DYNAMIC_INDEXED) {
				cb.type = ShaderConstantBufferType::IMMEDIATE_INDEXED;
				cb.size = (std::max)(cb.size, index + 1);
			}
		}
	}
	for (UINT i = 0; i < accessed.size(); ++i)
		if (bindings.constant_buffers[i].size && !accessed[i].size)
			return false;
	for (size_t i = 0; i < outputs.size(); ++i)
		if (outputs[i].channels == 0xf)
			samples[outputs[i].sample].direct_outputs |= static_cast<uint8_t>(1u << i);
	bindings.constant_buffers = accessed;
	bindings.sampled = std::move(sampled);
	bindings.samples = std::move(samples);
	bindings.discard_count = discards;
	return true;
}

static void reflect_bindings(GameShader &shader, Blob code, ShaderSamplers &samplers)
{
	auto &bindings = shader.declared;
	if (!shader.dxil) {
		if (get_shader_bindings_from_bytecode(code.data, code.size, &bindings, &samplers)) {
			shader.bindings = &bindings;
			return;
		}
		bindings = {};
		samplers = {};
	}
	if (!shader.reflected)
		return;

	bindings.target_count = shader.targets;
	for (UINT i = 0; i < bindings.resources.size(); ++i) {
		auto &resource = bindings.resources[i];
		resource.type = shader.srv_types[i];
		if (resource.type == ShaderResourceType::NONE)
			continue;
		bindings.resource_slots.include(i);
		resource.dimension = static_cast<D3D_SRV_DIMENSION>(shader.srv_dimension[i]);
		if (resource.type == ShaderResourceType::STRUCTURED)
			resource.stride = shader.srv_buffer[i];
		if (resource.type == ShaderResourceType::RAW)
			resource.dimension = D3D_SRV_DIMENSION_BUFFEREX;
	}
	for (UINT i = 0; i < bindings.constant_buffers.size(); ++i) {
		if (!(shader.cbv & (1ull << i)))
			continue;
		bindings.constant_buffer_slots.include(i);
		bindings.constant_buffers[i].size = (shader.cb_bytes[i] + 15) / 16;
	}
	shader.bindings = &bindings;
}

static std::string shader_declarations(const GameShader &shader, Blob code, const ShaderSamplers &samplers)
{
	ShaderDeclarations declarations(dx12_stage_names[shader.stage]);
	const auto &bindings = *shader.bindings;
	for (UINT i = 0; i < bindings.constant_buffers.size(); ++i) {
		const auto &cb = bindings.constant_buffers[i];
		if (cb.type != ShaderConstantBufferType::NONE && cb.size)
			declarations.constant_buffer(i, cb.size, cb.type == ShaderConstantBufferType::DYNAMIC_INDEXED);
	}
	for (UINT i = 0; i < samplers.slots.size(); ++i)
		if (samplers.slots[i] != ShaderSamplers::None)
			declarations.sampler(i, samplers.slots[i]);
	for (UINT i = 0; i < bindings.resources.size(); ++i) {
		const auto &resource = bindings.resources[i];
		if (resource.type == ShaderResourceType::STRUCTURED && resource.stride)
			declarations.structured(i, resource.stride);
		else if (resource.type == ShaderResourceType::RAW)
			declarations.text += std::format("dcl_resource_raw t{}\n", i);
		else if (resource.type == ShaderResourceType::TYPED && resource.dimension != D3D_SRV_DIMENSION_UNKNOWN) {
			static const char *const types[] = { "", "buffer", "texture1d", "texture1darray", "texture2d",
				"texture2darray", "texture2dms", "texture2dmsarray", "texture3d", "texturecube", "texturecubearray" };
			if (resource.dimension < ARRAYSIZE(types))
				declarations.texture(i, types[resource.dimension]);
		}
	}
	std::vector<Dx12SignatureElement> signature;
	for (bool output : {false, true}) {
		if (!Dx12ReadSignature(code.data, code.size, output, &signature))
			return {};
		std::ranges::stable_sort(signature, {}, &Dx12SignatureElement::reg);
		for (auto &element : signature) {
			if (element.reg == UINT_MAX || !element.mask)
				continue;
			declarations.signature(output, shader.stage == DX12_STAGE_PS, element.reg, element.mask,
				element.system_value == D3D_NAME_POSITION);
		}
	}
	return declarations.finish();
}

static const Dx12ShaderInfo* shader_info(Dx12ShaderStage stage, const D3D12_SHADER_BYTECODE *bytecode)
{
	Dx12ShaderInfo *existing = NULL;
	Blob container, part;
	BYTE *copy = NULL;
	UINT64 hash;

	if (!bytecode->pShaderBytecode || !bytecode->BytecodeLength)
		return NULL;

	// The same hash HackerDevice gives a D3D11 shader with the default
	// shader_hash setting
	{
		Dx12ShaderTimer timer(dx12_shader_stats.hash);
		hash = fnv_64_buf(bytecode->pShaderBytecode, bytecode->BytecodeLength);
	}

	AcquireSRWLockShared(&shader_lock);
	auto i = shaders.find(hash);
	if (i != shaders.end())
		existing = i->second;
	ReleaseSRWLockShared(&shader_lock);
	if (existing)
		return existing;

	auto *info = new GameShader();
	info->patch_state = &info->patch;
	info->hash = hash;
	info->stage = stage;
	info->size = (UINT32)bytecode->BytecodeLength;

	container.data = (const BYTE*)bytecode->pShaderBytecode;
	container.size = bytecode->BytecodeLength;
	info->dxil = find_part(container, "DXIL", &part);
	if (stage == DX12_STAGE_VS) {
		std::vector<Dx12SignatureElement> inputs;
		if (Dx12ReadSignature(bytecode->pShaderBytecode, bytecode->BytecodeLength, false, &inputs)) {
			for (const auto &input : inputs) {
				if (!_stricmp(input.name, "POSITION") && input.index == 0 && input.read_write_mask)
					info->reads_position = true;
			}
		}
	}
	if (stage == DX12_STAGE_PS)
		info->targets = Dx12ReadPixelTargets(container.data, container.size, info->target_mask);
	{
		Dx12ShaderTimer timer(dx12_shader_stats.reflection);
		ShaderSamplers samplers;
		Dx12ReflectShaderResources(container.data, container.size, info, nullptr, &samplers);
		reflect_bindings(*info, container, samplers);
		const bool need_declarations = !info->dxil || !dx12_config_loaded || (dx12_access_stages.load() & (1u << stage));
		if (need_declarations && (stage == DX12_STAGE_VS || stage == DX12_STAGE_PS) &&
		    info->bindings && !info->unmasked && !info->unbounded_srv &&
		    (!info->dxil || dxil_accesses(container, info->declared, info->target_ids))) {
			info->text = shader_declarations(*info, container, samplers);
			info->declarations = &info->text;
		}
		if (stage == DX12_STAGE_PS)
			info->declared.index_texture_ranges();
	}

	// DXIL ShaderRegex groups patch shaders the game made before the mods
	// were loaded, at the first present. A group added by a later reload only
	// reaches those made after.
	if (((info->dxil || stage == DX12_STAGE_PS) && !dx12_config_loaded) || G->hunting || dx12_keep_shader_bytecode) {
		copy = (BYTE*)malloc(info->size);
		if (copy)
			memcpy(copy, bytecode->pShaderBytecode, info->size);
		info->bytecode = copy;
	}

	AcquireSRWLockExclusive(&shader_lock);
	auto inserted = shaders.emplace(hash, info);
	if (inserted.second)
		shader_list.push_back(info);
	ReleaseSRWLockExclusive(&shader_lock);

	if (!inserted.second) {
		free(copy);
		delete info;
		return inserted.first->second;
	}
	if (info->dxil && stage != DX12_STAGE_CS)
		graphics_dxil = true;

	Dx12DumpShader(stage, info);
	return info;
}

bool Dx12BytecodeIsDxil(const void *bytecode, size_t size)
{
	Blob container = { (const BYTE*)bytecode, size }, part;

	return find_part(container, "DXIL", &part);
}

bool Dx12GameHasDxilShaders()
{
	return graphics_dxil;
}

// -----------------------------------------------------------------------------
// The RTS0 part of a serialized root signature (DxilRootSignature.h in
// DirectXShaderCompiler). All offsets are from the start of the part.
//
//   header:     version, parameter count, parameters offset, static sampler
//               count, static samplers offset, flags
//   parameter:  type, shader visibility, payload offset
//   payloads:   table       range count, ranges offset
//               constants   register, space, number of values
//               descriptor  register, space (and flags from version 1.1)
//   range:      type, descriptor count, base register, space, (flags from
//               version 1.1,) offset from the start of the table
//
// Version is 1 for root signature 1.0, 2 for 1.1 and 3 for 1.2.

static bool parse_root_signature(Blob rts, Dx12RootSignatureInfo *info)
{
	UINT32 version, count, offset, type, visibility, payload, range_count, range_offset, i, j;
	UINT32 next_offset, signature_flags;
	size_t pos, range_size;

	if (!read32(rts, 0, &version) || !read32(rts, 4, &count) || !read32(rts, 8, &offset) || !read32(rts, 20, &signature_flags)
	    || count > 64)
		return false;
	info->flags = (D3D12_ROOT_SIGNATURE_FLAGS)signature_flags;
	range_size = version >= 2 ? 24 : 20;

	UINT constants = 0;
	info->parameters.resize(count);
	for (i = 0, pos = offset; i < count; i++, pos += 12) {
		Dx12RootParameter *parameter = &info->parameters[i];

		if (!read32(rts, pos, &type) || !read32(rts, pos + 4, &visibility) || !read32(rts, pos + 8, &payload))
			return false;
		parameter->type = (D3D12_ROOT_PARAMETER_TYPE)type;
		parameter->visibility = (D3D12_SHADER_VISIBILITY)visibility;
		parameter->reg = parameter->space = 0;

		if (type == D3D12_ROOT_PARAMETER_TYPE_UAV)
			info->uav_parameters |= 1ull << i;
		if (type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
			if (!read32(rts, payload, &parameter->reg) || !read32(rts, (size_t)payload + 4, &parameter->space))
				return false;
			if (type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
				if (!read32(rts, (size_t)payload + 8, &parameter->constant_count) ||
				    parameter->constant_count > D3D12_MAX_ROOT_COST - constants)
					return false;
				parameter->constant_offset = constants;
				constants += parameter->constant_count;
			}
			continue;
		}

		if (!read32(rts, payload, &range_count) || !read32(rts, (size_t)payload + 4, &range_offset) || range_count > 4096)
			return false;

		parameter->ranges.resize(range_count);
		next_offset = 0;
		for (j = 0; j < range_count; j++) {
			Dx12RootRange *range = &parameter->ranges[j];
			size_t range_pos = range_offset + j * range_size;
			UINT32 range_type;

			if (!read32(rts, range_pos, &range_type) || !read32(rts, range_pos + 4, &range->count)
			    || !read32(rts, range_pos + 8, &range->base) || !read32(rts, range_pos + 12, &range->space)
			    || !read32(rts, range_pos + range_size - 4, &range->offset))
				return false;
			range->type = (D3D12_DESCRIPTOR_RANGE_TYPE)range_type;
			if (range->type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
				info->uav_parameters |= 1ull << i;
			UINT32 flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
			if (version >= 2 && !read32(rts, range_pos + 16, &flags))
				return false;
			range->flags = (D3D12_DESCRIPTOR_RANGE_FLAGS)flags;

			if (range->offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
				range->offset = next_offset;
			// Only the last range of a table may be unbounded
			next_offset = range->count == UINT_MAX ? UINT_MAX : range->offset + range->count;
		}
	}

	return true;
}

static void CALLBACK release_retired_signatures(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	Dx12ReleaseRetiredRootSignatures();
}

static void signature_destroyed(void *object)
{
	Dx12RootSignatureInfo *info = NULL;
	bool schedule_release = false;

	AcquireSRWLockExclusive(&signature_lock);
	auto i = signatures.find((ID3D12RootSignature*)object);
	if (i != signatures.end()) {
		info = i->second;
		signatures.erase(i);
		if (!info->extended.empty()) {
			// WARP can hold its root-signature lock while releasing private data.
			schedule_release = retired_signatures.empty();
			retired_signatures.push_back(info);
			info = NULL;
		}
	}
	ReleaseSRWLockExclusive(&signature_lock);

	delete info;
	if (schedule_release) {
		HMODULE module;
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
				reinterpret_cast<LPCWSTR>(&release_retired_signatures), &module)
		    && !TrySubmitThreadpoolCallback(release_retired_signatures, module, NULL))
			FreeLibrary(module);
	}
}

void Dx12ReleaseRetiredRootSignatures()
{
	std::vector<Dx12RootSignatureInfo*> retired;
	AcquireSRWLockExclusive(&signature_lock);
	retired.swap(retired_signatures);
	ReleaseSRWLockExclusive(&signature_lock);
	for (auto *info : retired)
		delete info;
}

void Dx12RegisterRootSignature(void **ppvRootSignature, const void *blob, SIZE_T size)
{
	ID3D12RootSignature *signature = NULL;
	Dx12RootSignatureInfo *info;
	Blob container, rts;
	bool inserted;

	if (!ppvRootSignature || !*ppvRootSignature)
		return;
	if (FAILED(((IUnknown*)*ppvRootSignature)->QueryInterface(IID_PPV_ARGS(&signature))))
		return;

	// D3D12 returns the object it already has for a root signature it has
	// seen before
	AcquireSRWLockShared(&signature_lock);
	inserted = signatures.count(signature) != 0;
	ReleaseSRWLockShared(&signature_lock);
	if (inserted) {
		signature->Release();
		return;
	}

	info = new Dx12RootSignatureInfo();
	container.data = (const BYTE*)blob;
	container.size = size;
	if (!find_part(container, "RTS0", &rts) || !parse_root_signature(rts, info)) {
		Dx12LogInfo("*** Failed to parse the %Iu bytes ID3D12RootSignature %p was created from\n", size, signature);
		info->parameters.clear();
	} else {
		info->blob.assign((const BYTE*)blob, (const BYTE*)blob + size);
		for (UINT reg = 0; reg < std::size(info->pixel_srvs); ++reg) {
			Dx12RegisterLocation location;
			if (Dx12LocateRegister(info, DX12_STAGE_PS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg, &location) && location.table)
				info->pixel_srvs[reg] = { location.offset, location.parameter };
		}
		for (int stage = DX12_STAGE_VS; stage < DX12_STAGE_CS; stage++) {
			for (UINT reg = 0; reg < DX12_CB_SIZES; reg++) {
				Dx12RegisterLocation location;
				if (Dx12LocateRegister(info, (Dx12ShaderStage)stage, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, reg, &location))
					info->cbv_registers[stage] |= 1u << reg;
			}
		}
	}

	AcquireSRWLockExclusive(&signature_lock);
	inserted = signatures.emplace(signature, info).second;
	ReleaseSRWLockExclusive(&signature_lock);

	if (inserted)
		Dx12NotifyDestruction(signature, signature_destroyed);
	else
		delete info;

	signature->Release();
}

const Dx12RootSignatureInfo* Dx12FindRootSignature(ID3D12RootSignature *signature)
{
	const Dx12RootSignatureInfo *info = NULL;

	AcquireSRWLockShared(&signature_lock);
	auto i = signatures.find(signature);
	if (i != signatures.end())
		info = i->second;
	ReleaseSRWLockShared(&signature_lock);

	return info;
}

Dx12RootSignatureInfo::~Dx12RootSignatureInfo()
{
	for (Dx12ExtendedSignature &made : extended)
		made.signature->Release();
}

// -----------------------------------------------------------------------------
// Root signatures of the game extended for the shaders of mods
//
// A shader of a mod may read registers the game's shaders do not, like t120
// for IniParams, which the game's root signature has nothing for and D3D12
// then refuses a pipeline with. The root signature it gets instead is the
// game's as the game created it, with a descriptor table appended for each
// stage that reads such registers.

static const D3D12_SHADER_VISIBILITY extra_visibility[DX12_STAGE_COUNT] = {
	D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_GEOMETRY,
	D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_ALL,
};
static const D3D12_ROOT_SIGNATURE_FLAGS extra_denied[DX12_STAGE_COUNT] = {
	D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS, D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS,
	D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS, D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS,
	D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS, D3D12_ROOT_SIGNATURE_FLAG_NONE,
};

static void volatile_range(D3D12_DESCRIPTOR_RANGE *range)
{
}

// What mods bind changes from draw to draw, as with root signature 1.0
static void volatile_range(D3D12_DESCRIPTOR_RANGE1 *range)
{
	range->Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
}

static void set_versioned(D3D12_VERSIONED_ROOT_SIGNATURE_DESC *versioned, const D3D12_ROOT_SIGNATURE_DESC *desc)
{
	versioned->Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
	versioned->Desc_1_0 = *desc;
}

static void set_versioned(D3D12_VERSIONED_ROOT_SIGNATURE_DESC *versioned, const D3D12_ROOT_SIGNATURE_DESC1 *desc)
{
	versioned->Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	versioned->Desc_1_1 = *desc;
}

static void set_versioned(D3D12_VERSIONED_ROOT_SIGNATURE_DESC *versioned, const D3D12_ROOT_SIGNATURE_DESC2 *desc)
{
	versioned->Version = D3D_ROOT_SIGNATURE_VERSION_1_2;
	versioned->Desc_1_2 = *desc;
}

typedef HRESULT (WINAPI *VersionedSerializer)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

// Ranges of consecutive registers, so that the descriptors of the table are
// in the order of Dx12ExtendedSignature
template <class Desc, class Parameter, class Range>
static HRESULT serialize_extended(const Desc *game, VersionedSerializer serialize, Dx12ExtendedSignature *extended,
		ID3DBlob **blob, ID3DBlob **errors)
{
	std::vector<Parameter> parameters(game->pParameters, game->pParameters + game->NumParameters);
	typedef typename std::remove_const<typename std::remove_pointer<decltype(game->pStaticSamplers)>::type>::type StaticSampler;
	std::vector<StaticSampler> samplers;
	std::vector<Range> ranges[DX12_STAGE_COUNT];
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned = {};
	Desc desc = *game;
	UINT stage, kind, reg;
	bool extra;
	if (game->NumStaticSamplers)
		samplers.assign(game->pStaticSamplers, game->pStaticSamplers + game->NumStaticSamplers);
	for (const D3D12_STATIC_SAMPLER_DESC &wanted : extended->samplers) {
		bool exists = false;
		for (const StaticSampler &current : samplers) {
			if (current.ShaderRegister == wanted.ShaderRegister && current.RegisterSpace == wanted.RegisterSpace
			    && (current.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL || current.ShaderVisibility == wanted.ShaderVisibility)) {
				exists = true;
				break;
			}
		}
		if (exists)
			continue;
		StaticSampler added = {};
		added.Filter = wanted.Filter;
		added.AddressU = wanted.AddressU;
		added.AddressV = wanted.AddressV;
		added.AddressW = wanted.AddressW;
		added.MipLODBias = wanted.MipLODBias;
		added.MaxAnisotropy = wanted.MaxAnisotropy;
		added.ComparisonFunc = wanted.ComparisonFunc;
		added.BorderColor = wanted.BorderColor;
		added.MinLOD = wanted.MinLOD;
		added.MaxLOD = wanted.MaxLOD;
		added.ShaderRegister = wanted.ShaderRegister;
		added.RegisterSpace = wanted.RegisterSpace;
		added.ShaderVisibility = wanted.ShaderVisibility;
		samplers.push_back(added);
		for (stage = 0; stage < DX12_STAGE_CS; stage++)
			if (wanted.ShaderVisibility == extra_visibility[stage])
				desc.Flags &= ~extra_denied[stage];
	}

	for (stage = 0; stage < DX12_STAGE_CS; stage++) {
		for (kind = 0; kind < 3; kind++) {
			D3D12_DESCRIPTOR_RANGE_TYPE type = kind == 0 ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
				: kind == 1 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;

			for (reg = 0; reg < (kind == 1 ? 128u : 64u); reg++) {
				extra = kind == 0 ? !!(extended->extra.cbv[stage] & (1ull << reg))
					: kind == 1 ? !!(extended->extra.srv[stage][reg / 64] & (1ull << (reg % 64)))
					: !!(extended->extra.uav[stage] & (1ull << reg));
				if (!extra)
					continue;
				if (!ranges[stage].empty() && ranges[stage].back().RangeType == type
				    && ranges[stage].back().BaseShaderRegister + ranges[stage].back().NumDescriptors == reg) {
					ranges[stage].back().NumDescriptors++;
					continue;
				}
				Range range = {};
				range.RangeType = type;
				range.NumDescriptors = 1;
				range.BaseShaderRegister = reg;
				range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
				volatile_range(&range);
				ranges[stage].push_back(range);
			}
		}
		if (ranges[stage].empty())
			continue;

		Parameter table = {};
		table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		table.DescriptorTable.NumDescriptorRanges = (UINT)ranges[stage].size();
		table.DescriptorTable.pDescriptorRanges = ranges[stage].data();
		table.ShaderVisibility = extra_visibility[stage];
		extended->parameters[stage] = (int)parameters.size();
		parameters.push_back(table);
		desc.Flags &= ~extra_denied[stage];
	}
	if (parameters.size() > DX12_MAX_ROOT_ARGUMENTS)
		return E_INVALIDARG;
	// Recreating an unchanged signature can retain the original in its own extension cache.
	if (parameters.size() == game->NumParameters && samplers.size() == game->NumStaticSamplers)
		return S_FALSE;

	desc.NumParameters = (UINT)parameters.size();
	desc.pParameters = parameters.data();
	desc.NumStaticSamplers = (UINT)samplers.size();
	desc.pStaticSamplers = samplers.data();
	set_versioned(&versioned, &desc);
	return serialize(&versioned, blob, errors);
}

static BOOL CALLBACK read_static_samplers(PINIT_ONCE, void *context, void **)
{
	const auto *info = static_cast<const Dx12RootSignatureInfo*>(context);
	typedef HRESULT (WINAPI *Deserialize)(LPCVOID, SIZE_T, REFIID, void**);
	HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
	Deserialize deserialize = d3d12 ? (Deserialize)GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer") : NULL;
	Microsoft::WRL::ComPtr<ID3D12VersionedRootSignatureDeserializer> decoder;
	if (!deserialize || FAILED(deserialize(info->blob.data(), info->blob.size(), IID_PPV_ARGS(&decoder))))
		return FALSE;
	const auto *signature = decoder->GetUnconvertedRootSignatureDesc();
	if (!signature)
		return FALSE;
	auto collect = [&](const auto &desc) {
		for (UINT i = 0; i < desc.NumStaticSamplers; i++) {
			const auto &sampler = desc.pStaticSamplers[i];
			if (sampler.RegisterSpace || sampler.ShaderRegister >= 32)
				continue;
			for (UINT s = 0; s < DX12_STAGE_CS; s++)
				if (sampler.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL || sampler.ShaderVisibility == extra_visibility[s])
					info->static_samplers[s] |= 1u << sampler.ShaderRegister;
		}
	};
	switch (signature->Version) {
	case D3D_ROOT_SIGNATURE_VERSION_1_0: collect(signature->Desc_1_0); break;
	case D3D_ROOT_SIGNATURE_VERSION_1_1: collect(signature->Desc_1_1); break;
	case D3D_ROOT_SIGNATURE_VERSION_1_2: collect(signature->Desc_1_2); break;
	default: return FALSE;
	}
	return TRUE;
}

std::optional<bool> Dx12HasStaticSampler(const Dx12RootSignatureInfo *info, Dx12ShaderStage stage, UINT reg)
{
	if (!info || reg >= 32 || !InitOnceExecuteOnce(&info->static_samplers_once, read_static_samplers,
			const_cast<Dx12RootSignatureInfo*>(info), nullptr))
		return {};
	return !!(info->static_samplers[stage] & (1u << reg));
}

bool Dx12ExtensionLayout::operator==(const Dx12ExtensionLayout &other) const
{
	return extra == other.extra && std::ranges::equal(
		std::as_bytes(std::span(samplers)), std::as_bytes(std::span(other.samplers)));
}

HRESULT Dx12ExtendRootSignature(const Dx12RootSignatureInfo *info, ID3D12Device *device, Dx12ExtendedSignature *extended)
{
	static HRESULT (WINAPI *deserialize)(LPCVOID, SIZE_T, REFIID, void**);
	static VersionedSerializer serialize;
	static bool loaded;
	ID3D12VersionedRootSignatureDeserializer *deserializer = NULL;
	const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *game = NULL;
	ID3DBlob *blob = NULL, *errors = NULL;
	int stage;

	extended->signature = NULL;
	for (stage = 0; stage < DX12_STAGE_COUNT; stage++)
		extended->parameters[stage] = -1;
	if (info->blob.empty())
		return E_INVALIDARG;

	if (!loaded) {
		// Not linked against, see Dx12ShimPipelineInit
		HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");

		*(FARPROC*)&deserialize = d3d12 ? GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer") : NULL;
		*(FARPROC*)&serialize = d3d12 ? GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature") : NULL;
		loaded = true;
	}
	if (!deserialize || !serialize)
		return E_NOTIMPL;

	HRESULT hr = deserialize(info->blob.data(), info->blob.size(), IID_PPV_ARGS(&deserializer));
	if (SUCCEEDED(hr)) {
		game = deserializer->GetUnconvertedRootSignatureDesc();
		hr = E_INVALIDARG;
	}
	if (game) {
		switch (game->Version) {
		case D3D_ROOT_SIGNATURE_VERSION_1_0:
			hr = serialize_extended<D3D12_ROOT_SIGNATURE_DESC, D3D12_ROOT_PARAMETER, D3D12_DESCRIPTOR_RANGE>(
				&game->Desc_1_0, serialize, extended, &blob, &errors);
			break;
		case D3D_ROOT_SIGNATURE_VERSION_1_1:
			hr = serialize_extended<D3D12_ROOT_SIGNATURE_DESC1, D3D12_ROOT_PARAMETER1, D3D12_DESCRIPTOR_RANGE1>(
				&game->Desc_1_1, serialize, extended, &blob, &errors);
			break;
		case D3D_ROOT_SIGNATURE_VERSION_1_2:
			hr = serialize_extended<D3D12_ROOT_SIGNATURE_DESC2, D3D12_ROOT_PARAMETER1, D3D12_DESCRIPTOR_RANGE1>(
				&game->Desc_1_2, serialize, extended, &blob, &errors);
			break;
		}
	}
	if (hr == S_OK) {
		extended->blob_hash = fnv_64_buf(blob->GetBufferPointer(), blob->GetBufferSize());
		hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&extended->signature));
	}
	if (FAILED(hr)) {
		Dx12LogInfo("*** A root signature of the game could not be extended for registers of a mod's shaders: 0x%x %s\n", hr,
			errors ? (const char*)errors->GetBufferPointer() : "");
		extended->signature = NULL;
	}

	if (deserializer)
		deserializer->Release();
	if (blob)
		blob->Release();
	if (errors)
		errors->Release();
	return hr;
}

// -----------------------------------------------------------------------------

static void pipeline_destroyed(void *object)
{
	AcquireSRWLockExclusive(&pipeline_lock);
	auto removed = pipelines.extract(static_cast<ID3D12PipelineState*>(object));
	ReleaseSRWLockExclusive(&pipeline_lock);
}

std::atomic<unsigned> dx12_patch_queue_limit;

namespace {
using Microsoft::WRL::ComPtr;
struct PipelineJob {
	std::weak_ptr<Dx12PipelineInfo> info;
	ComPtr<ID3D12DeviceChild> owner;
	unsigned generation;
	LONGLONG queued;
	LONGLONG trace_queued;
};

std::mutex prepare_lock;
struct PipelineQueue {
	std::deque<PipelineJob> jobs;
	bool running = false;
};

PipelineQueue shader_jobs, driver_jobs;

template<bool Driver>
void CALLBACK prepare_worker(PTP_CALLBACK_INSTANCE instance, void *module);

// Called with prepare_lock held. A slow driver compilation must not block
// patching shaders for unrelated draws.
template<bool Driver>
bool enqueue(const PipelineJob &job, unsigned limit)
{
	auto &queue = Driver ? driver_jobs : shader_jobs;
	if (queue.jobs.size() >= limit) {
		ShaderStats::queue_full.add();
		return false;
	}
	if (!queue.running && !ShaderCache::submit_worker(prepare_worker<Driver>)) {
		ShaderStats::submit_failed.add();
		return false;
	}
	queue.running = true;
	queue.jobs.push_back(job);
	return true;
}

template<bool Driver>
void CALLBACK prepare_worker(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	auto &queue = Driver ? driver_jobs : shader_jobs;
	for (;;) {
		PipelineJob job;
		{
			std::lock_guard lock(prepare_lock);
			if (queue.jobs.empty()) {
				queue.running = false;
				return;
			}
			job = std::move(queue.jobs.front());
			queue.jobs.pop_front();
		}
		ShaderStats::queue_wait.elapsed(job.queued);
		auto info = job.info.lock();
		if (!info)
			continue;
		RenderTrace::record(job.trace_queued, Driver ? "DX12.DriverQueueDelay" : "DX12.QueueDelay", UINT64(info.get()));
		RenderTrace::Span worker(Driver ? "DX12.DriverWorker" : "DX12.Worker", UINT64(info.get()));
		ShaderRegexConfigRead config;
		if (job.generation != custom_shaders_generation.load() || !shader_regex_dxil_groups)
			continue;
		if constexpr (Driver) {
			Dx12PreparePatchedPipeline(info.get(), job.owner.Get());
		} else {
			bool patched = false;
			for (auto shader : info->shaders)
				if (shader)
					patched |= DxilGameShader(shader, DxilPatchUse::Prepare, nullptr) != nullptr;
			if (patched) {
				job.queued = ShaderStats::now();
				job.trace_queued = RenderTrace::now();
				std::lock_guard lock(prepare_lock);
				enqueue<true>(job, dx12_patch_queue_limit.load());
			}
		}
	}
}

bool patch_candidate(const Dx12PipelineInfo &info)
{
	return info.shaders_known && !info.creation.empty() && info.shaders[DX12_STAGE_VS]
		&& info.shaders[DX12_STAGE_VS]->dxil && std::ranges::any_of(info.shaders, DxilMayPatchBase);
}

bool queue_pipeline(const std::shared_ptr<Dx12PipelineInfo> &info, ID3D12DeviceChild *owner, unsigned limit)
{
	const auto generation = custom_shaders_generation.load();
	if (info->queued_generation == generation)
		return true;
	if (!enqueue<false>({info, owner, generation, ShaderStats::now(), RenderTrace::now()}, limit))
		return false;
	info->queued_generation = generation;
	return true;
}
}

void Dx12PrepareExistingPipelines()
{
	const auto limit = dx12_patch_queue_limit.load();
	if (!limit)
		return;
	std::vector<std::shared_ptr<Dx12PipelineInfo>> candidates;
	candidates.reserve(limit);
	// A registry key can already be in its destruction callback. Only the
	// retained description and its root signature are safe to use here.
	AcquireSRWLockShared(&pipeline_lock);
	for (auto &[pipeline, info] : pipelines) {
		if (info->root_signature && patch_candidate(*info)) {
			candidates.push_back(info);
			if (candidates.size() == limit)
				break;
		}
	}
	ReleaseSRWLockShared(&pipeline_lock);
	std::deque<PipelineJob> stale;
	std::lock_guard lock(prepare_lock);
	for (auto queue : {&shader_jobs, &driver_jobs}) {
		while (!queue->jobs.empty() && queue->jobs.front().generation != custom_shaders_generation.load()) {
			stale.push_back(std::move(queue->jobs.front()));
			queue->jobs.pop_front();
		}
	}
	for (const auto &info : candidates)
		if (!queue_pipeline(info, info->root_signature, limit))
			break;
}

static void register_pipeline(void **ppPipelineState, const std::shared_ptr<Dx12PipelineInfo> &info)
{
	ID3D12PipelineState *pipeline = NULL;
	bool inserted;

	if (!ppPipelineState || !*ppPipelineState
	    || FAILED(((IUnknown*)*ppPipelineState)->QueryInterface(IID_PPV_ARGS(&pipeline))))
		return;

	// Like root signatures, identical pipelines are one object
	AcquireSRWLockExclusive(&pipeline_lock);
	inserted = pipelines.emplace(pipeline, info).second;
	ReleaseSRWLockExclusive(&pipeline_lock);

	if (inserted) {
		Dx12NotifyDestruction(pipeline, pipeline_destroyed);
		auto limit = dx12_patch_queue_limit.load();
		if (limit && patch_candidate(*info)) {
			std::lock_guard lock(prepare_lock);
			queue_pipeline(info, pipeline, limit);
		}
	}

	pipeline->Release();
}

static void set_input_layout(Dx12PipelineInfo *info, const D3D12_INPUT_LAYOUT_DESC *layout)
{
	UINT i;

	if (!layout->pInputElementDescs)
		return;

	info->input_layout.resize(layout->NumElements);
	for (i = 0; i < layout->NumElements; i++) {
		const D3D12_INPUT_ELEMENT_DESC *element = &layout->pInputElementDescs[i];
		Dx12InputElement *out = &info->input_layout[i];

		out->semantic = element->SemanticName ? element->SemanticName : "";
		out->index = element->SemanticIndex;
		out->format = element->Format;
		out->slot = element->InputSlot;
		out->offset = element->AlignedByteOffset;
		out->per_instance = element->InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
		out->step_rate = element->InstanceDataStepRate;
		if (element->InputSlot < 32)
			info->vb_slots |= 1u << element->InputSlot;
	}
}

static void set_input_slots_read(Dx12PipelineInfo *info, const D3D12_SHADER_BYTECODE *shader)
{
	std::vector<Dx12SignatureElement> inputs;

	if (!shader || !shader->pShaderBytecode || !shader->BytecodeLength
	    || !Dx12ReadSignature(shader->pShaderBytecode, shader->BytecodeLength, false, &inputs))
		return;
	info->vb_reads_known = true;
	bool position = false, texcoord = false;
	for (const Dx12InputElement &layout : info->input_layout) {
		if (layout.slot >= 32)
			continue;
		for (const Dx12SignatureElement &input : inputs) {
			if (input.read_write_mask && input.index == layout.index && !_stricmp(input.name, layout.semantic.c_str())) {
				info->vb_read_slots |= 1u << layout.slot;
				if (!layout.per_instance) {
					position |= layout.slot == 0 && !layout.index && !_stricmp(input.name, "POSITION");
					texcoord |= layout.slot == 1 && !_stricmp(input.name, "TEXCOORD");
				}
				break;
			}
		}
	}
	info->reads_skin_texcoord = position && texcoord;
}

Dx12PipelineInfo::~Dx12PipelineInfo()
{
	for (auto &variant : variants) {
		if (variant.pipeline)
			variant.pipeline->Release();
	}
	if (root_signature)
		root_signature->Release();
}

static void keep_creation(Dx12PipelineInfo *info, const void *creation, size_t size, bool stream, ID3D12RootSignature *signature)
{
	info->creation.assign((const BYTE*)creation, (const BYTE*)creation + size);
	info->creation_stream = stream;
	info->root_signature = signature;
	if (signature)
		signature->AddRef();
}

void Dx12RegisterPipeline(void **ppPipelineState, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc)
{
	if (!desc)
		return;

	auto info = std::make_shared<Dx12PipelineInfo>();
	info->shaders[DX12_STAGE_VS] = shader_info(DX12_STAGE_VS, &desc->VS);
	info->shaders[DX12_STAGE_PS] = shader_info(DX12_STAGE_PS, &desc->PS);
	info->shaders[DX12_STAGE_GS] = shader_info(DX12_STAGE_GS, &desc->GS);
	info->shaders[DX12_STAGE_HS] = shader_info(DX12_STAGE_HS, &desc->HS);
	info->shaders[DX12_STAGE_DS] = shader_info(DX12_STAGE_DS, &desc->DS);
	info->depth_stencil = Dx12DepthStencilAccess::From(desc->DepthStencilState);
	info->color_writes = Dx12ColorWriteMask(desc->BlendState);
	info->blend_offset = offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, BlendState);
	info->sample_mask = desc->SampleMask;
	set_input_layout(info.get(), &desc->InputLayout);
	set_input_slots_read(info.get(), &desc->VS);
	keep_creation(info.get(), desc, sizeof(*desc), false, desc->pRootSignature);

	register_pipeline(ppPipelineState, info);
}

void Dx12RegisterPipeline(void **ppPipelineState, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc)
{
	if (!desc)
		return;

	auto info = std::make_shared<Dx12PipelineInfo>();
	info->shaders[DX12_STAGE_CS] = shader_info(DX12_STAGE_CS, &desc->CS);

	register_pipeline(ppPipelineState, info);
}

// A pipeline state stream is a sequence of these, each aligned like a pointer
template <class T>
struct alignas(void*) StreamSubobject {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
	T value;
};

template <class T>
static void append_stream_subobject(std::vector<BYTE> *stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T &value)
{
	StreamSubobject<T> subobject = {};
	subobject.type = type;
	subobject.value = value;
	const BYTE *bytes = (const BYTE*)&subobject;
	stream->insert(stream->end(), bytes, bytes + sizeof(subobject));
}

template <class T>
static void patch_depth_stencil_core(T *dst, const D3D12_DEPTH_STENCIL_DESC &src)
{
	dst->DepthEnable = src.DepthEnable;
	dst->DepthWriteMask = src.DepthWriteMask;
	dst->DepthFunc = src.DepthFunc;
	dst->StencilEnable = src.StencilEnable;
	dst->FrontFace.StencilFailOp = src.FrontFace.StencilFailOp;
	dst->FrontFace.StencilDepthFailOp = src.FrontFace.StencilDepthFailOp;
	dst->FrontFace.StencilPassOp = src.FrontFace.StencilPassOp;
	dst->FrontFace.StencilFunc = src.FrontFace.StencilFunc;
	dst->BackFace.StencilFailOp = src.BackFace.StencilFailOp;
	dst->BackFace.StencilDepthFailOp = src.BackFace.StencilDepthFailOp;
	dst->BackFace.StencilPassOp = src.BackFace.StencilPassOp;
	dst->BackFace.StencilFunc = src.BackFace.StencilFunc;
}

static void patch_depth_stencil_state(D3D12_DEPTH_STENCIL_DESC1 *dst, const D3D12_DEPTH_STENCIL_DESC &src)
{
	patch_depth_stencil_core(dst, src);
	dst->StencilReadMask = src.StencilReadMask;
	dst->StencilWriteMask = src.StencilWriteMask;
}

static void patch_depth_stencil_state(D3D12_DEPTH_STENCIL_DESC2 *dst, const D3D12_DEPTH_STENCIL_DESC &src)
{
	patch_depth_stencil_core(dst, src);
	dst->FrontFace.StencilReadMask = src.StencilReadMask;
	dst->FrontFace.StencilWriteMask = src.StencilWriteMask;
	dst->BackFace.StencilReadMask = src.StencilReadMask;
	dst->BackFace.StencilWriteMask = src.StencilWriteMask;
}

// Where the value is in the subobjects that have a pointer in them. Values
// aligned to less than a pointer come right after the type (stream_value).
const size_t STREAM_VALUE = offsetof(StreamSubobject<void*>, value);

template <class T>
static T* stream_value(BYTE *subobject)
{
	return &reinterpret_cast<StreamSubobject<T>*>(subobject)->value;
}

template <class T>
static const T* stream_value(const BYTE *subobject)
{
	return &reinterpret_cast<const StreamSubobject<T>*>(subobject)->value;
}

// 0 for a subobject this code does not know
static size_t subobject_size(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, BYTE *cache_key = nullptr)
{
	// Streams are pointer-aligned. The producer need not initialize the
	// padding before or after each value, even for identical pipelines.
	auto size = [cache_key]<typename T>() {
		using Part = StreamSubobject<T>;
		if (cache_key) {
			constexpr auto offset = offsetof(Part, value);
			std::fill(cache_key + sizeof(Part::type), cache_key + offset, BYTE{});
			std::fill(cache_key + offset + sizeof(T), cache_key + sizeof(Part), BYTE{});
		}
		return sizeof(Part);
	};
#define SUBOBJECT(T) return size.operator()<T>();
	switch (type) {
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: SUBOBJECT(D3D12_SHADER_BYTECODE)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: SUBOBJECT(D3D12_INPUT_LAYOUT_DESC)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: SUBOBJECT(ID3D12RootSignature*)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: SUBOBJECT(D3D12_STREAM_OUTPUT_DESC)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: SUBOBJECT(D3D12_BLEND_DESC)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: SUBOBJECT(UINT)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: SUBOBJECT(D3D12_RASTERIZER_DESC)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: SUBOBJECT(D3D12_RASTERIZER_DESC1)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: SUBOBJECT(D3D12_RASTERIZER_DESC2)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: SUBOBJECT(D3D12_DEPTH_STENCIL_DESC)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: SUBOBJECT(D3D12_DEPTH_STENCIL_DESC1)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: SUBOBJECT(D3D12_DEPTH_STENCIL_DESC2)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: SUBOBJECT(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: SUBOBJECT(D3D12_PRIMITIVE_TOPOLOGY_TYPE)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: SUBOBJECT(D3D12_RT_FORMAT_ARRAY)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: SUBOBJECT(DXGI_FORMAT)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: SUBOBJECT(DXGI_SAMPLE_DESC)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: SUBOBJECT(UINT)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: SUBOBJECT(D3D12_CACHED_PIPELINE_STATE)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: SUBOBJECT(D3D12_PIPELINE_STATE_FLAGS)
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: SUBOBJECT(D3D12_VIEW_INSTANCING_DESC)
	}
#undef SUBOBJECT
	return 0;
}

// DX12_STAGE_COUNT for a subobject that is no shader of those stages
static Dx12ShaderStage subobject_stage(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
{
	switch (type) {
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: return DX12_STAGE_VS;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: return DX12_STAGE_PS;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: return DX12_STAGE_GS;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: return DX12_STAGE_HS;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: return DX12_STAGE_DS;
		case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: return DX12_STAGE_CS;
	}
	return DX12_STAGE_COUNT;
}

void Dx12RegisterPipeline(void **ppPipelineState, const D3D12_PIPELINE_STATE_STREAM_DESC *desc)
{
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
	ID3D12RootSignature *signature = NULL;
	D3D12_SHADER_BYTECODE vs = {};
	Dx12ShaderStage stage;
	const BYTE *stream, *value;
	size_t pos = 0, size;

	if (!desc || !desc->pPipelineStateSubobjectStream)
		return;

	auto info = std::make_shared<Dx12PipelineInfo>();
	stream = (const BYTE*)desc->pPipelineStateSubobjectStream;

	while (desc->SizeInBytes - pos >= sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)) {
		type = *(const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*)(stream + pos);
		size = subobject_size(type);
		// A subobject this code does not know the size of, or a
		// truncated stream. Shaders come first in the streams engines
		// build, so what was found so far is still worth keeping.
		if (!size || desc->SizeInBytes - pos < size)
			break;

		value = stream + pos + STREAM_VALUE;
		stage = subobject_stage(type);
		if (stage != DX12_STAGE_COUNT) {
			info->shaders[stage] = shader_info(stage, (const D3D12_SHADER_BYTECODE*)value);
			if (stage == DX12_STAGE_VS)
				vs = *(const D3D12_SHADER_BYTECODE*)value;
		} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS)
			// A stream may have the subobject and no shader in it
			info->shaders_known &= !((const D3D12_SHADER_BYTECODE*)value)->pShaderBytecode;
		else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT)
			set_input_layout(info.get(), (const D3D12_INPUT_LAYOUT_DESC*)value);
		else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE)
			signature = *(ID3D12RootSignature *const*)value;
		else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
			info->blend_offset = pos + offsetof(StreamSubobject<D3D12_BLEND_DESC>, value);
			info->color_writes = Dx12ColorWriteMask(*stream_value<D3D12_BLEND_DESC>(stream + pos));
		} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK)
			info->sample_mask = *stream_value<UINT>(stream + pos);
		else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL)
			info->depth_stencil = Dx12DepthStencilAccess::From(*stream_value<D3D12_DEPTH_STENCIL_DESC>(stream + pos));
		else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1)
			info->depth_stencil = Dx12DepthStencilAccess::From(*stream_value<D3D12_DEPTH_STENCIL_DESC1>(stream + pos));
		else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2)
			info->depth_stencil = Dx12DepthStencilAccess::From(*stream_value<D3D12_DEPTH_STENCIL_DESC2>(stream + pos));
		pos += size;
	}
	info->stream_bytes = (UINT)desc->SizeInBytes;
	info->stream_read = (UINT)pos;
	set_input_slots_read(info.get(), &vs);
	if (desc->SizeInBytes - pos >= sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)) {
		info->stream_stopped_at = *(const UINT*)(stream + pos);
		info->shaders_known = false;
	} else if (!info->shaders[DX12_STAGE_CS]) {
		keep_creation(info.get(), stream, pos, true, signature);
	}

	register_pipeline(ppPipelineState, info);
}

// The copy of what a pipeline was created from has the game's pointer to a
// shader, which is gone. A shader of a mod goes in whether the game had one
// for the stage or not, and so does none where a mod wants none.
static bool revive_shader(D3D12_SHADER_BYTECODE *bytecode, const Dx12ShaderInfo *shader, bool mod, bool removed)
{
	if (removed) {
		*bytecode = {};
		return true;
	}
	if (!mod && (!bytecode->pShaderBytecode || !bytecode->BytecodeLength))
		return true;
	if (!shader || !shader->bytecode)
		return false;

	bytecode->pShaderBytecode = shader->bytecode;
	bytecode->BytecodeLength = shader->size;
	return true;
}

static const char* stage_list(UINT stages, char *text, size_t size)
{
	Dx12ShaderStage stage;

	text[0] = 0;
	for (stage = DX12_STAGE_VS; stage < DX12_STAGE_COUNT; stage = (Dx12ShaderStage)(stage + 1)) {
		if (stages & 1u << stage) {
			if (text[0])
				strcat_s(text, size, " ");
			strcat_s(text, size, dx12_stage_names[stage]);
		}
	}
	return text;
}

template<class T>
static void patch_rasterizer(T &dst, const D3D12_RASTERIZER_DESC &src)
{
	dst.FillMode = src.FillMode;
	dst.CullMode = src.CullMode;
	dst.FrontCounterClockwise = src.FrontCounterClockwise;
	dst.DepthBias = static_cast<decltype(dst.DepthBias)>(src.DepthBias);
	dst.DepthBiasClamp = src.DepthBiasClamp;
	dst.SlopeScaledDepthBias = src.SlopeScaledDepthBias;
	dst.DepthClipEnable = src.DepthClipEnable;
	if constexpr (requires { dst.MultisampleEnable; }) {
		dst.MultisampleEnable = src.MultisampleEnable;
		dst.AntialiasedLineEnable = src.AntialiasedLineEnable;
	}
}

static UINT64 variant_key(const Dx12PipelineVariantDesc *variant)
{
	UINT64 key = variant->layout_hash;
	if (variant->topology)
		key = key * 0x9e3779b97f4a7c15ull ^ (UINT64(variant->topology) << 32) ^ variant->strip_cut;
	if (variant->targets)
		key = key * 0x9e3779b97f4a7c15ull ^ fnv_64_buf(variant->targets, sizeof(*variant->targets));
	for (auto shader : variant->shaders)
		key = key * 0x9e3779b97f4a7c15ull ^ (shader ? shader->hash : 0);
	key = key * 0x9e3779b97f4a7c15ull ^ variant->removed_stages;
	key = key * 0x9e3779b97f4a7c15ull ^ (UINT64)(uintptr_t)variant->root_signature;
	key = key * 0x9e3779b97f4a7c15ull ^ (UINT64)variant->blend_override;
	if (variant->blend_override)
		key = key * 0x9e3779b97f4a7c15ull ^ fnv_64_buf(&variant->blend, sizeof(variant->blend));
	key = key * 0x9e3779b97f4a7c15ull ^ (UINT64)variant->sample_mask_override;
	if (variant->sample_mask_override)
		key = key * 0x9e3779b97f4a7c15ull ^ variant->sample_mask;
	key = key * 0x9e3779b97f4a7c15ull ^ (UINT64)variant->depth_stencil_override;
	if (variant->depth_stencil_override)
		key = key * 0x9e3779b97f4a7c15ull ^ fnv_64_buf(&variant->depth_stencil, sizeof(variant->depth_stencil));
	return key;
}

static UINT64 adapter_identity(ID3D12Device *device)
{
	const auto luid = device->GetAdapterLuid();
	static thread_local LUID last{};
	static thread_local UINT64 identity;
	if (last.LowPart == luid.LowPart && last.HighPart == luid.HighPart)
		return identity;
	last = luid;
	ComPtr<IDXGIFactory4> factory;
	ComPtr<IDXGIAdapter> adapter;
	DXGI_ADAPTER_DESC desc;
	LARGE_INTEGER version;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
			FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
			FAILED(adapter->GetDesc(&desc)) ||
			FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version)))
		return identity = 0;
	const UINT hardware[] = {desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision};
	return identity = fnv_64_buf(hardware, sizeof(hardware), version.QuadPart);
}

static std::optional<ShaderCache::File> pipeline_cache(ID3D12Device *device, const Dx12PipelineInfo *info,
		const Dx12PipelineVariantDesc *variant, std::vector<BYTE> state)
{
	const auto adapter = adapter_identity(device);
	if (!adapter)
		return {};
	UINT64 root = variant->root_hash;
	if (!variant->root_signature && info->root_signature) {
		auto signature = Dx12FindRootSignature(info->root_signature);
		if (!signature || signature->blob.empty())
			return {};
		root = fnv_64_buf(signature->blob.data(), signature->blob.size());
	}

	// Hash the final descriptor with addresses replaced by their contents.
	UINT64 code = 0, layout = 0;
	auto shader = [&](D3D12_SHADER_BYTECODE &bytecode) {
		if (bytecode.BytecodeLength)
			code = fnv_64_buf(bytecode.pShaderBytecode, bytecode.BytecodeLength, code);
		bytecode.pShaderBytecode = nullptr;
	};
	auto inputs = [&](D3D12_INPUT_LAYOUT_DESC &input) {
		layout = fnv_64_buf(&input.NumElements, sizeof(input.NumElements), layout);
		for (UINT i = 0; i < input.NumElements; i++) {
			auto element = input.pInputElementDescs[i];
			if (element.SemanticName)
				layout = fnv_64_buf(element.SemanticName, strlen(element.SemanticName) + 1, layout);
			element.SemanticName = nullptr;
			layout = fnv_64_buf(&element, sizeof(element), layout);
		}
		std::memset(&input, 0, sizeof(input));
	};
	auto clear_padding = [](auto &field, auto *next) {
		std::fill(reinterpret_cast<BYTE*>(&field + 1), reinterpret_cast<BYTE*>(next), BYTE{});
	};
	auto blend = [&](D3D12_BLEND_DESC &desc) {
		for (auto &target : desc.RenderTarget)
			clear_padding(target.RenderTargetWriteMask, &target + 1);
	};
	auto depth = [&](auto &desc) {
		clear_padding(desc.StencilWriteMask, &desc.FrontFace);
	};
	if (!info->creation_stream) {
		auto &desc = *reinterpret_cast<D3D12_GRAPHICS_PIPELINE_STATE_DESC*>(state.data());
		desc.pRootSignature = nullptr;
		for (auto stage : {&desc.VS, &desc.PS, &desc.DS, &desc.HS, &desc.GS})
			shader(*stage);
		inputs(desc.InputLayout);
		blend(desc.BlendState);
		depth(desc.DepthStencilState);
		clear_padding(desc.StreamOutput.NumEntries, &desc.StreamOutput.pBufferStrides);
		clear_padding(desc.DepthStencilState, &desc.InputLayout);
		clear_padding(desc.NodeMask, &desc.CachedPSO);
		clear_padding(desc.Flags, &desc + 1);
	} else {
		for (size_t pos = 0; pos < state.size();) {
			auto subobject = state.data() + pos;
			auto type = *reinterpret_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(subobject);
			if (subobject_stage(type) != DX12_STAGE_COUNT)
				shader(*stream_value<D3D12_SHADER_BYTECODE>(subobject));
			else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT)
				inputs(*stream_value<D3D12_INPUT_LAYOUT_DESC>(subobject));
			else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE)
				*stream_value<ID3D12RootSignature*>(subobject) = nullptr;
			else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT) {
				auto &output = *stream_value<D3D12_STREAM_OUTPUT_DESC>(subobject);
				clear_padding(output.NumEntries, &output.pBufferStrides);
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) {
				auto &views = *stream_value<D3D12_VIEW_INSTANCING_DESC>(subobject);
				views.pViewInstanceLocations = nullptr;
				clear_padding(views.ViewInstanceCount, &views.pViewInstanceLocations);
				clear_padding(views.Flags, &views + 1);
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND)
				blend(*stream_value<D3D12_BLEND_DESC>(subobject));
			else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL)
				depth(*stream_value<D3D12_DEPTH_STENCIL_DESC>(subobject));
			else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1)
				depth(*stream_value<D3D12_DEPTH_STENCIL_DESC1>(subobject));
			else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) {
				auto &desc = *stream_value<D3D12_DEPTH_STENCIL_DESC2>(subobject);
				clear_padding(desc.FrontFace.StencilWriteMask, &desc.BackFace);
				clear_padding(desc.BackFace.StencilWriteMask, &desc.DepthBoundsTestEnable);
			}
			pos += subobject_size(type, subobject);
		}
	}
	return ShaderCache::File(G->SHADER_CACHE_PATH, ShaderCache::Kind::Pipeline,
		{code, adapter, root, fnv_64_buf(state.data(), state.size(), layout), info->creation_stream, UINT(state.size())});
}

template<typename Create>
static HRESULT create_pipeline(const Dx12PipelineInfo *info, ID3D12Device *device, const Dx12PipelineVariantDesc *variant,
		const std::vector<BYTE> &creation, D3D12_CACHED_PIPELINE_STATE *cached, ID3D12PipelineState **pipeline, Create create)
{
	std::optional<ShaderCache::File> file;
	std::vector<BYTE> blob;
	if (cached) {
		RenderTrace::Span read("DX12.PipelineCache", UINT64(info));
		file = pipeline_cache(device, info, variant, creation);
		std::vector<uint32_t> groups;
		if (file && file->load(blob, groups, 0) && !blob.empty())
			*cached = {blob.data(), blob.size()};
	}
	const bool loaded = cached && cached->CachedBlobSizeInBytes;
	auto start = RenderTrace::now();
	auto hr = create();
	if (loaded && SUCCEEDED(hr)) {
		RenderTrace::record(start, "DX12.DriverPSO", UINT64(info), 0, "hit");
		return hr;
	}
	if (loaded) {
		*cached = {};
		hr = create();
	}
	RenderTrace::record(start, "DX12.DriverPSO", UINT64(info), 0, loaded ? "retry" : file ? "miss" : "uncached");
	if (SUCCEEDED(hr) && file)
		file->save_async({}, {}, *pipeline);
	return hr;
}

static ID3D12PipelineState* make_variant(const Dx12PipelineInfo *info, ID3D12Device *device, const Dx12PipelineVariantDesc *variant,
		const char **why_failed, bool &retry_patch, bool preparing)
{
	static UINT reported;
	std::vector<BYTE> creation;
	// The game's layout where the variant keeps it: the pointer in the copy
	// is the game's and gone
	std::vector<D3D12_INPUT_ELEMENT_DESC> game_elements;
	const D3D12_INPUT_ELEMENT_DESC *elements = variant->elements;
	UINT count = variant->element_count;
	ID3D12PipelineState *pipeline = NULL;
	ID3D12Device2 *device2 = NULL;
	const Dx12ShaderInfo *shaders[DX12_STAGE_COUNT];
	const char *failed = NULL;
	UINT mod_stages = 0, patched = 0;
	Dx12ShaderStage stage;
	char stages[32];
	size_t pos, size;
	bool has_signature = false;
	const bool cache = G->CACHE_SHADERS && G->dx12_cache_pipelines && G->SHADER_CACHE_PATH[0];
	bool changed_states = variant->targets || variant->topology || variant->blend_override || variant->sample_mask_override || variant->depth_stencil_override;
	HRESULT hr = S_OK;

	for (stage = DX12_STAGE_VS; stage < DX12_STAGE_COUNT; stage = (Dx12ShaderStage)(stage + 1)) {
		shaders[stage] = variant->shaders[stage] ? variant->shaders[stage] : info->shaders[stage];
		if (variant->shaders[stage])
			mod_stages |= 1u << stage;
	}
	UINT changed_stages = mod_stages | variant->removed_stages;

	auto start = preparing ? ShaderStats::now() : 0;
	if (!elements) {
		for (const Dx12InputElement &input : info->input_layout) {
			game_elements.push_back({ input.semantic.c_str(), input.index, input.format, input.slot, input.offset,
				input.per_instance ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
				input.step_rate });
		}
		elements = game_elements.data();
		count = (UINT)game_elements.size();
	}

	creation = info->creation;
	if (creation.empty() || !info->shaders_known) {
		failed = "what the game created it from is not known";
	} else if (!info->creation_stream) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc = (D3D12_GRAPHICS_PIPELINE_STATE_DESC*)creation.data();
		D3D12_SHADER_BYTECODE *const bytecodes[] = { &desc->VS, &desc->PS, &desc->GS, &desc->HS, &desc->DS };

		for (stage = DX12_STAGE_VS; stage <= DX12_STAGE_DS; stage = (Dx12ShaderStage)(stage + 1)) {
			if (!revive_shader(bytecodes[stage], shaders[stage], !!(mod_stages & 1u << stage), !!(variant->removed_stages & 1u << stage)))
				failed = "the game's shaders were not kept";
		}
		if (!failed && (desc->StreamOutput.NumEntries || desc->StreamOutput.NumStrides))
			failed = "it has a stream output";
		desc->StreamOutput = {};
		if (variant->root_signature)
			desc->pRootSignature = variant->root_signature;
		if (variant->blend_override)
			desc->BlendState = variant->blend;
		if (variant->sample_mask_override)
			desc->SampleMask = variant->sample_mask;
		if (variant->depth_stencil_override)
			desc->DepthStencilState = variant->depth_stencil;
		if (variant->topology) {
			desc->PrimitiveTopologyType = variant->topology;
			desc->IBStripCutValue = variant->strip_cut;
		}
		if (const auto *targets = variant->targets) {
			desc->NumRenderTargets = targets->colors.NumRenderTargets;
			memcpy(desc->RTVFormats, targets->colors.RTFormats, sizeof(desc->RTVFormats));
			desc->DSVFormat = targets->depth;
			desc->SampleDesc = targets->samples;
			if (targets->rasterizer.FillMode)
				patch_rasterizer(desc->RasterizerState, targets->rasterizer);
		}
		desc->InputLayout.pInputElementDescs = elements;
		desc->InputLayout.NumElements = count;
		desc->CachedPSO = {};
		if (!failed) {
			Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_PIPELINE, L"a pipeline of the game with a mod's input layout");
			Dx12ShaderTimer timer(dx12_shader_stats.pipeline);
			hr = create_pipeline(info, device, variant, creation, cache ? &desc->CachedPSO : nullptr, &pipeline,
				[&] { return device->CreateGraphicsPipelineState(desc, IID_PPV_ARGS(&pipeline)); });
		}
	} else {
		bool blend_patched = false, sample_mask_patched = false, depth_stencil_patched = false;
		bool colors_patched = false, depth_format_patched = false, samples_patched = false, rasterizer_patched = false;
		bool topology_patched = false, strip_cut_patched = false;
		size_t cached_offset = SIZE_MAX;
		const auto *targets = variant->targets;

		for (pos = 0; !failed && pos < creation.size(); pos += size) {
			BYTE *subobject = creation.data() + pos;
			D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = *(const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*)subobject;
			BYTE *value = subobject + STREAM_VALUE;

			stage = subobject_stage(type);
			size = subobject_size(type);
			if (!size) {
				failed = "the game's pipeline state stream has a subobject this code does not know";
			} else if (stage != DX12_STAGE_COUNT) {
				if (!revive_shader((D3D12_SHADER_BYTECODE*)value, shaders[stage], !!(mod_stages & 1u << stage),
						!!(variant->removed_stages & 1u << stage)))
					failed = "the game's shaders were not kept";
				patched |= 1u << stage;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
				((D3D12_INPUT_LAYOUT_DESC*)value)->pInputElementDescs = elements;
				((D3D12_INPUT_LAYOUT_DESC*)value)->NumElements = count;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
				if (variant->root_signature)
					*(ID3D12RootSignature**)value = variant->root_signature;
				has_signature = true;
			} else if (variant->topology && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
				*stream_value<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(subobject) = variant->topology;
				topology_patched = true;
			} else if (variant->topology && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE) {
				*stream_value<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(subobject) = variant->strip_cut;
				strip_cut_patched = true;
			} else if (targets && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
				*stream_value<D3D12_RT_FORMAT_ARRAY>(subobject) = targets->colors;
				colors_patched = true;
			} else if (targets && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
				*stream_value<DXGI_FORMAT>(subobject) = targets->depth;
				depth_format_patched = true;
			} else if (targets && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) {
				*stream_value<DXGI_SAMPLE_DESC>(subobject) = targets->samples;
				samples_patched = true;
			} else if (targets && targets->rasterizer.FillMode && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
				patch_rasterizer(*stream_value<D3D12_RASTERIZER_DESC>(subobject), targets->rasterizer);
				rasterizer_patched = true;
			} else if (targets && targets->rasterizer.FillMode && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) {
				patch_rasterizer(*stream_value<D3D12_RASTERIZER_DESC1>(subobject), targets->rasterizer);
				rasterizer_patched = true;
			} else if (targets && targets->rasterizer.FillMode && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) {
				patch_rasterizer(*stream_value<D3D12_RASTERIZER_DESC2>(subobject), targets->rasterizer);
				rasterizer_patched = true;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND && variant->blend_override) {
				*stream_value<D3D12_BLEND_DESC>(subobject) = variant->blend;
				blend_patched = true;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK && variant->sample_mask_override) {
				*stream_value<UINT>(subobject) = variant->sample_mask;
				sample_mask_patched = true;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL && variant->depth_stencil_override) {
				*stream_value<D3D12_DEPTH_STENCIL_DESC>(subobject) = variant->depth_stencil;
				depth_stencil_patched = true;
			} else if ((type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1
			        || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) && variant->depth_stencil_override) {
				// These versions add fields D3D11 has no equivalent for. Keep those
				// game-specific fields and replace only the state D3D11 exposes.
				if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1)
					patch_depth_stencil_state(stream_value<D3D12_DEPTH_STENCIL_DESC1>(subobject), variant->depth_stencil);
				else
					patch_depth_stencil_state(stream_value<D3D12_DEPTH_STENCIL_DESC2>(subobject), variant->depth_stencil);
				depth_stencil_patched = true;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
				*(D3D12_CACHED_PIPELINE_STATE*)value = {};
				cached_offset = pos;
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT) {
				D3D12_STREAM_OUTPUT_DESC *output = (D3D12_STREAM_OUTPUT_DESC*)value;

				if (output->NumEntries || output->NumStrides)
					failed = "it has a stream output";
				*output = {};
			} else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) {
				if (((D3D12_VIEW_INSTANCING_DESC*)value)->ViewInstanceCount)
					failed = "it has view instancing";
			}
		}
		if (!failed && variant->blend_override && !blend_patched)
			append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, variant->blend);
		if (!failed && variant->sample_mask_override && !sample_mask_patched)
			append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, variant->sample_mask);
		if (!failed && variant->depth_stencil_override && !depth_stencil_patched)
			append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, variant->depth_stencil);
		if (!failed && variant->topology && !topology_patched)
			append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, variant->topology);
		if (!failed && variant->strip_cut && !strip_cut_patched)
			append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, variant->strip_cut);
		if (!failed && targets) {
			if (!colors_patched)
				append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, targets->colors);
			if (!depth_format_patched && targets->depth != DXGI_FORMAT_UNKNOWN)
				append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, targets->depth);
			if (!samples_patched)
				append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, targets->samples);
			if (!rasterizer_patched && targets->rasterizer.FillMode)
				append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, targets->rasterizer);
			if (mod_stages & ~patched & (1u << DX12_STAGE_GS)) {
				const auto *gs = shaders[DX12_STAGE_GS];
				append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, D3D12_SHADER_BYTECODE{gs->bytecode, gs->size});
				patched |= 1u << DX12_STAGE_GS;
			}
		}
		if (!failed && (mod_stages & ~patched))
			failed = "the game's pipeline state stream has no subobject for a shader of the mod's";
		if (!failed && variant->root_signature && !has_signature)
			failed = "the game's pipeline state stream has no root signature to extend";
		if (!failed && FAILED(device->QueryInterface(IID_PPV_ARGS(&device2))))
			failed = "the device takes no pipeline state streams";
		if (!failed) {
			if (cache && cached_offset == SIZE_MAX) {
				cached_offset = creation.size();
				append_stream_subobject(&creation, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, D3D12_CACHED_PIPELINE_STATE{});
			}
			D3D12_PIPELINE_STATE_STREAM_DESC desc = { creation.size(), creation.data() };

			Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_PIPELINE, L"a pipeline of the game with a mod's input layout");
			Dx12ShaderTimer timer(dx12_shader_stats.pipeline);
			auto cached = cache ? stream_value<D3D12_CACHED_PIPELINE_STATE>(creation.data() + cached_offset) : nullptr;
			hr = create_pipeline(info, device, variant, creation, cached, &pipeline,
				[&] { return device2->CreatePipelineState(&desc, IID_PPV_ARGS(&pipeline)); });
		}
		if (device2)
			device2->Release();
	}

	if (FAILED(hr) && !variant->quiet) {
		for (UINT i = 0; i < DX12_STAGE_COUNT; ++i)
			if (variant->shaders[i] && info->shaders[i] && DxilRetryCachedShader(info->shaders[i], variant->shaders[i]))
				retry_patch = true;
		if (retry_patch)
			return nullptr;
	}
	if (!pipeline && !variant->quiet && reported < 16) {
		reported++;
		if (!changed_stages && changed_states && failed)
			Dx12DumpNote("*** A mod's blend or depth/stencil state cannot be applied to the game's pipeline: %s. The game's state is used.\n", failed);
		else if (!changed_stages && changed_states)
			Dx12DumpNote("*** Creating a pipeline of the game with a mod's blend or depth/stencil state failed: 0x%x. The game's state is used.\n", hr);
		else if (!changed_stages && failed)
			Dx12DumpNote("*** A mod's input layout cannot be given to a pipeline of the game: %s. The game's layout is used."
				" (%zu bytes kept, %s, shaders %s, stream of %u bytes read to %u, stopped at subobject %u)\n", failed,
				info->creation.size(), info->creation_stream ? "a stream" : "a description",
				info->shaders_known ? "known" : "not all known", info->stream_bytes, info->stream_read, info->stream_stopped_at);
		else if (!changed_stages)
			Dx12DumpNote("*** Creating a pipeline of the game again with a mod's input layout failed: 0x%x. The game's layout is used.\n", hr);
		else if (failed)
			Dx12DumpNote("*** A mod's %s shader cannot be given to a pipeline of the game: %s. (%zu bytes kept, %s, shaders %s)\n",
				stage_list(changed_stages, stages, sizeof(stages)), failed, info->creation.size(),
				info->creation_stream ? "a stream" : "a description", info->shaders_known ? "known" : "not all known");
		else
			Dx12DumpNote("*** Creating a pipeline of the game again with a mod's %s shader failed: 0x%x. The game's vs is %s; "
				"its ps %016llx writes %u render targets%s\n",
				stage_list(changed_stages, stages, sizeof(stages)), hr,
				!info->shaders[DX12_STAGE_VS] ? "none" : info->shaders[DX12_STAGE_VS]->dxil ? "DXIL" : "DXBC",
				info->shaders[DX12_STAGE_PS] ? info->shaders[DX12_STAGE_PS]->hash : 0,
				info->shaders[DX12_STAGE_PS] ? info->shaders[DX12_STAGE_PS]->targets : 0,
				variant->shaders[DX12_STAGE_PS] ? "" : ", and the mod keeps it");
		if (!pipeline && shaders[DX12_STAGE_PS])
			Dx12DumpNote("    The chosen ps %016llx is %s and writes %u render targets%s\n",
				shaders[DX12_STAGE_PS]->hash, shaders[DX12_STAGE_PS]->dxil ? "DXIL" : "DXBC",
				shaders[DX12_STAGE_PS]->targets, variant->shaders[DX12_STAGE_PS] ? " (replacement)" : " (original)");
	}
	if (why_failed && !pipeline)
		*why_failed = failed ? failed : "D3D12 refused it";

	if (pipeline)
		ShaderStats::pipeline_prepare.elapsed(start);
	return pipeline;
}

ID3D12PipelineState* Dx12PipelineVariant(const Dx12PipelineInfo *info, ID3D12Device *device, const Dx12PipelineVariantDesc *variant,
		const char **why_failed, bool &retry_patch, bool preparing)
{
	const auto key = variant_key(variant);
	auto &variants = info->variants;
	AcquireSRWLockExclusive(&info->variants_lock);
	for (;;) {
		auto entry = std::ranges::find(variants, key, &Dx12PipelineInfo::Variant::key);
		if (entry == variants.end())
			break;
		if (!entry->creating || preparing) {
			auto pipeline = entry->pipeline;
			if (!preparing && entry->prepared) {
				entry->prepared = false;
				ShaderStats::pipeline_hits.add();
			}
			ReleaseSRWLockExclusive(&info->variants_lock);
			if (why_failed && !pipeline && !preparing)
				*why_failed = "it could not be made before";
			return pipeline;
		}
		ShaderStats::Timer wait(ShaderStats::draw_wait);
		RenderTrace::Span waiting("DX12.PipelineWait", UINT64(info), key);
		SleepConditionVariableSRW(&info->variant_ready, &info->variants_lock, INFINITE, 0);
	}
	variants.push_back({key, nullptr, true});
	ReleaseSRWLockExclusive(&info->variants_lock);

	RenderTrace::Span creation(preparing ? "DX12.PreparePSO" : "DX12.DrawPSO", UINT64(info), key);
	auto pipeline = make_variant(info, device, variant, why_failed, retry_patch, preparing);
	creation.result = pipeline ? "created" : retry_patch ? "retry" : "failed";

	AcquireSRWLockExclusive(&info->variants_lock);
	auto entry = std::ranges::find(variants, key, &Dx12PipelineInfo::Variant::key);
	if (retry_patch || (!pipeline && preparing))
		variants.erase(entry);
	else
		*entry = {key, pipeline, false, preparing};
	ReleaseSRWLockExclusive(&info->variants_lock);
	WakeAllConditionVariable(&info->variant_ready);
	return pipeline;
}

const Dx12ShaderInfo* Dx12FindShader(UINT64 hash)
{
	const Dx12ShaderInfo *info = NULL;

	AcquireSRWLockShared(&shader_lock);
	auto i = shaders.find(hash);
	if (i != shaders.end())
		info = i->second;
	ReleaseSRWLockShared(&shader_lock);

	return info;
}

void Dx12GetShaders(size_t from, std::vector<const Dx12ShaderInfo*> *found)
{
	AcquireSRWLockShared(&shader_lock);
	if (from < shader_list.size())
		found->insert(found->end(), shader_list.begin() + from, shader_list.end());
	ReleaseSRWLockShared(&shader_lock);
}

const Dx12PipelineInfo* Dx12FindPipeline(ID3D12PipelineState *pipeline)
{
	const Dx12PipelineInfo *info = NULL;

	AcquireSRWLockShared(&pipeline_lock);
	auto i = pipelines.find(pipeline);
	if (i != pipelines.end())
		info = i->second.get();
	ReleaseSRWLockShared(&pipeline_lock);

	return info;
}

void Dx12GetPipelineCounts(size_t *pipeline_count, size_t *signature_count, size_t *shader_count)
{
	AcquireSRWLockShared(&pipeline_lock);
	*pipeline_count = pipelines.size();
	ReleaseSRWLockShared(&pipeline_lock);

	AcquireSRWLockShared(&signature_lock);
	*signature_count = signatures.size();
	ReleaseSRWLockShared(&signature_lock);

	AcquireSRWLockShared(&shader_lock);
	*shader_count = shaders.size();
	ReleaseSRWLockShared(&shader_lock);
}
