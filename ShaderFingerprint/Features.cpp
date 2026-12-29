#include "Features.h"
#include "Semantics.h"
#include "Fnv.h"
#include "Container.h"
#include "../DirectX11/ByteCodeReader.h"
#include "../DirectX11/dx12/DxilMetadata.h"
#include "../DirectX11/vk/Spirv.h"

#include "um/d3d11TokenizedProgramFormat.hpp"

#include <algorithm>
#include <bit>
#include <unordered_map>

namespace ShaderFingerprint {
namespace {
Dimension dimension(unsigned d)
{
	// The D3D11 and D3D12 SRV dimension values agree through TextureCubeArray.
	return d <= D3D_SRV_DIMENSION_TEXTURECUBEARRAY ? Dimension(d) : Dimension::None;
}

void samplers(Features &features, const ShaderSamplers &bindings)
{
	for (uint32_t slot = 0; slot < bindings.slots.size(); ++slot)
		if (bindings.slots[slot] != ShaderSamplers::None)
			features.resources.push_back({Kind::Sampler, Dimension::None, 0, slot, 0, {}, {}, bindings.slots[slot]});
}

Resource &texture(Features &features, Dimension dim, uint32_t space, uint32_t slot, Scalar type, uint8_t sample_count)
{
	features.resources_known &= type != Scalar::Unknown && dim != Dimension::None;
	auto &resource = features.resources.emplace_back(Kind::Texture, dim, space, slot);
	resource.texture_type = type;
	resource.sample_count = sample_count;
	return resource;
}

bool read_interpolation(Features &features, auto mode_for_register)
{
	if (features.stage != Stage::Pixel)
		return true;
	for (auto &field : features.inputs) {
		if (field.location == UINT32_MAX)
			continue;
		if (field.location >= D3D11_PS_INPUT_REGISTER_COUNT)
			return false;
		field.interpolation = Interpolation(mode_for_register(field));
		if (field.interpolation > Interpolation::NoPerspectiveSample ||
			(field.interpolation == Interpolation::Undefined && field.active && !field.semantic.starts_with("sv_")))
			return false;
	}
	return true;
}

// Coverage inputs have no register in the D3D input signature.
void add_coverage_inputs(Features &features, bool coverage, bool inner_coverage)
{
	if (coverage)
		features.inputs.push_back({UINT32_MAX, 1, Scalar::Unsigned, "sv_coverage", 0, 1});
	if (inner_coverage)
		features.inputs.push_back({UINT32_MAX, 1, Scalar::Unsigned, "sv_innercoverage", 0, 1});
}

bool dxbc(std::span<const uint8_t> code, Features &features)
{
	ShaderBindings bindings;
	ShaderSamplers states;
	DxbcOperations operations;
	IR::Graph graph(features);
	if (!IR::read_dxbc(code, bindings, states, operations,
			features.stage == Stage::Vertex || features.stage == Stage::Pixel ? &graph : nullptr) ||
		operations.early_depth_stencil || !read_interpolation(features, [&](const Interface &field) { return operations.interpolation[field.location]; }))
		return false;
	features.operations = std::move(operations.instructions);
	features.execution = operations.execution;
	features.access = operations.access;
	features.textures = operations.textures;
	add_coverage_inputs(features, operations.coverage, operations.inner_coverage);
	features.resources_known = operations.resources_known;
	for (auto uav : operations.uavs) {
		auto &resource = features.resources.emplace_back(Kind::Storage, dimension(uav.dimension), 0, uav.slot, uav.stride);
		resource.has_counter = uav.flags & D3D11_SB_UAV_HAS_ORDER_PRESERVING_COUNTER;
		resource.globally_coherent = uav.flags & D3D11_SB_GLOBALLY_COHERENT_ACCESS;
		resource.rasterizer_ordered = uav.flags & (1u << 17);
		if (uav.return_type) {
			resource.texture_type = uav.return_type == D3D_RETURN_TYPE_FLOAT ? Scalar::Float :
				uav.return_type == D3D_RETURN_TYPE_UINT ? Scalar::Unsigned :
				uav.return_type == D3D_RETURN_TYPE_SINT ? Scalar::Signed : Scalar::Unknown;
			features.resources_known &= resource.texture_type != Scalar::Unknown;
		}
		features.resources_known &= requires_execution(features.stage);
	}
	features.discards = bindings.discard_count;
	features.samples = operations.samples;
	for (uint32_t i = 0; i < bindings.constant_buffers.size(); ++i) {
		const auto &cb = bindings.constant_buffers[i];
		if (cb.type == ShaderConstantBufferType::NONE)
			continue;
		if (cb.size > UINT32_MAX / 16)
			return false;
		features.resources.push_back({Kind::Constants, Dimension::None, 0, i, cb.size * 16,
			std::nullopt, cb.type == ShaderConstantBufferType::DYNAMIC_INDEXED});
	}
	for (uint32_t i = 0; i < bindings.resources.size(); ++i) {
		const auto &resource = bindings.resources[i];
		if (resource.type == ShaderResourceType::NONE)
			continue;
		if (resource.type == ShaderResourceType::TYPED) {
			if (operations.texture_reads[i])
				features.uses.push_back({Kind::Texture, 0, i, i, operations.texture_reads[i]});
			const auto type = operations.return_types[i];
			texture(features, dimension(resource.dimension), 0, i,
				type == D3D_RETURN_TYPE_FLOAT ? Scalar::Float : type == D3D_RETURN_TYPE_UINT ? Scalar::Unsigned :
				type == D3D_RETURN_TYPE_SINT ? Scalar::Signed : Scalar::Unknown, operations.sample_counts[i]);
		} else {
			const auto kind = resource.type == ShaderResourceType::STRUCTURED ? Kind::Structured : Kind::Raw;
			features.resources.push_back({kind, Dimension::Buffer, 0, i, resource.stride});
		}
	}
	samplers(features, states);
	graph.finish(features);
	return true;
}

bool dxil(std::span<const uint8_t> program, Features &features)
{
	Dx12DxilResources bindings;
	DxilStageInfo stage;
	DxilSignature signature;
	bool fixed;
	DxilTextureAccess textures;
	IR::Graph graph(features);
	if (!Dx12ReadDxilResources(program, &bindings, &fixed, false, nullptr,
			requires_execution(features.stage) ? &stage : nullptr, requires_execution(features.stage) ? nullptr : &signature, &textures) || bindings.early_depth_stencil ||
		!read_interpolation(features, [&](const Interface &field) -> BYTE {
			for (auto &[id, e] : signature.inputs)
				if (field.location >= e.start && field.location - e.start < e.rows &&
					(field.mask & (((1u << e.width) - 1) << e.column)))
					return e.interpolation;
			return 0;
		}) ||
		!IR::read_dxil(program, features, signature, bindings, textures, graph))
		return false;
	features.resources_known = fixed && bindings.complete;
	features.textures = textures.access;
	features.execution = stage.execution;
	constexpr uint8_t I32 = 4, U32 = 5, F32 = 9;
	for (auto uav : stage.uavs) {
		auto &resource = features.resources.emplace_back(Kind::Storage, dimension(uav.dimension), uav.space, uav.reg);
		resource.globally_coherent = uav.coherent;
		resource.rasterizer_ordered = uav.ordered;
		if (uav.component) {
			resource.texture_type = uav.component == F32 ? Scalar::Float :
				uav.component == I32 ? Scalar::Signed : uav.component == U32 ? Scalar::Unsigned : Scalar::Unknown;
			features.resources_known &= resource.texture_type != Scalar::Unknown;
		}
	}
	for (auto raw : bindings.raw_srvs)
		features.resources.push_back({Kind::Raw, Dimension::Buffer, raw.space, raw.reg});
	for (auto &cb : bindings.cbuffers) {
		features.resources_known &= cb.count == 1;
		features.resources.push_back({Kind::Constants, Dimension::None, cb.space, cb.reg, cb.bytes});
	}
	for (auto &buffer : bindings.structured) {
		features.resources_known &= buffer.count == 1;
		auto &resource = features.resources.emplace_back(buffer.uav ? Kind::Storage : Kind::Structured,
			Dimension::Buffer, buffer.space, buffer.reg, buffer.stride);
		resource.has_counter = buffer.has_counter;
		resource.globally_coherent = buffer.globally_coherent;
		resource.rasterizer_ordered = buffer.rasterizer_ordered;
	}
	for (uint32_t i = 0; i < bindings.srv_dimensions.size(); ++i) {
		if (auto d = bindings.srv_dimensions[i]) {
			if (textures.access.reads_complete && textures.reads[i])
				features.uses.push_back({Kind::Texture, 0, i, i, textures.reads[i]});
			const auto type = bindings.srv_component_types[i];
			texture(features, dimension(d), 0, i, type == F32 ? Scalar::Float :
				type == I32 ? Scalar::Signed : type == U32 ? Scalar::Unsigned : Scalar::Unknown, bindings.srv_sample_counts[i]);
		}
	}
	samplers(features, bindings.samplers);
	uint32_t samples = 0;
	bool coverage = false, inner_coverage = false;
	for (auto op : features.operations) {
		coverage |= op == 512 + 91; // dx.op.coverage
		inner_coverage |= op == 512 + 92; // dx.op.innerCoverage
		if (op == 512 + 82) // dx.op.discard
			++features.discards;
		if (op == 512 + 60 || op == 512 + 61 || op == 512 + 62 || op == 512 + 63)
			++samples;
	}
	features.samples = samples;
	add_coverage_inputs(features, coverage, inner_coverage);
	graph.finish(features);
	return true;
}

void canonicalize(Features &features)
{
	std::ranges::sort(features.inputs);
	std::ranges::sort(features.outputs);
	std::ranges::sort(features.resources);
}

Dimension dimension(const SpirvEntryBinding &binding)
{
	switch (binding.dim) {
	case 0: return binding.arrayed ? Dimension::D1Array : Dimension::D1;
	case 1:
		if (binding.multisampled)
			return binding.arrayed ? Dimension::D2MSArray : Dimension::D2MS;
		return binding.arrayed ? Dimension::D2Array : Dimension::D2;
	case 2: return Dimension::D3;
	case 3: return binding.arrayed ? Dimension::CubeArray : Dimension::Cube;
	case 5: return Dimension::Buffer;
	default: return Dimension::None;
	}
}
}

VaryingLocations::VaryingLocations(std::span<const Interface> fields)
{
	uint32_t user = 0;
	for (const auto &field : fields) {
		if (field.location >= 32)
			continue;
		auto &mask = field.semantic.starts_with("sv_") && field.semantic != "sv_target" ? builtins : user;
		mask |= 1u << field.location;
	}
	builtins &= ~user;
}

uint32_t VaryingLocations::operator()(uint32_t location) const
{
	return location < 32 ? location - std::popcount(builtins & ((1u << location) - 1)) : location;
}

std::optional<Features> AnalyzeD3D(std::span<const uint8_t> code)
{
	ShaderContainer::Blob container{code.data(), code.size()}, part;
	UINT size, version;
	if (!ShaderContainer::read32(container, 24, &size) || size != code.size())
		return {};
	bool modern = ShaderContainer::find_part(container, "DXIL", &part);
	if (!modern && !ShaderContainer::find_part(container, "SHEX", &part) &&
		!ShaderContainer::find_part(container, "SHDR", &part))
		return {};
	static constexpr Stage stages[] = {Stage::Pixel, Stage::Vertex, Stage::Geometry, Stage::Hull, Stage::Domain, Stage::Compute};
	if (!ShaderContainer::read32(part, 0, &version) || (version >> 16) >= std::size(stages))
		return {};
	Features features{modern ? Format::DXIL : Format::DXBC, stages[version >> 16]};
	if (features.stage != Stage::Compute) {
		std::vector<Dx12SignatureElement> signature;
		for (bool output : {false, true}) {
			if (!Dx12ReadSignature(code.data(), code.size(), output, &signature))
				return {};
			for (const auto &element : signature) {
				if (!element.mask || element.mask > 15 || strlen(element.name) == sizeof(element.name) - 1)
					return {};
				auto scalar = element.component_type == D3D_REGISTER_COMPONENT_FLOAT32 ? Scalar::Float :
					element.component_type == D3D_REGISTER_COMPONENT_UINT32 ? Scalar::Unsigned :
					element.component_type == D3D_REGISTER_COMPONENT_SINT32 ? Scalar::Signed : Scalar::Unknown;
				auto &field = (output ? features.outputs : features.inputs).emplace_back(
					element.reg, uint8_t(element.mask), scalar, std::string(element.name), element.index,
					uint8_t(element.mask & (output ? ~element.read_write_mask : element.read_write_mask)));
				for (char &c : field.semantic)
					if (c >= 'A' && c <= 'Z')
						c += 'a' - 'A';
				if (output && field.semantic == "sv_target")
					field.location = element.index;
			}
		}
	}
	if (!(modern ? dxil({part.data, part.size}, features) : dxbc(code, features)) || features.operations.empty())
		return {};
	if (features.stage == Stage::Hull || features.stage == Stage::Domain || features.stage == Stage::Geometry) {
		// Patch constants and GS output streams aren't represented by the rasterized signature.
		const auto kind = features.stage == Stage::Geometry ? SignatureKind::AllStreams : SignatureKind::Patch;
		std::vector<Dx12SignatureElement> signature;
		if (!Dx12ReadSignature(code.data(), code.size(), kind, &signature))
			return {};
		std::vector<uint64_t> keys;
		keys.reserve(signature.size());
		for (const auto &e : signature) {
			const auto length = strlen(e.name);
			if (!length || length == sizeof(e.name) - 1)
				return {};
			const UINT shape[] = {e.stream, e.index, e.system_value, e.component_type, e.reg,
				e.mask, e.read_write_mask, e.precision};
			keys.push_back(fnv_64_buf(e.name, length, fnv_64_buf(shape, sizeof(shape))));
		}
		std::ranges::sort(keys);
		features.execution = fnv_64_buf(keys.data(), keys.size() * sizeof(uint64_t), features.execution);
	}
	canonicalize(features);
	return features;
}

std::optional<Features> AnalyzeSpirv(std::span<const uint32_t> code, Stage stage, std::string_view entry)
{
	if (code.size() < 5 || code.front() != 0x07230203 || !code[3] || code[3] > (1u << 22) ||
		entry.empty() || stage > Stage::Compute)
		return {};
	Features features{Format::SPIRV, stage};
	SpirvEntry selected;
	selected.stage_interface = requires_execution(stage);
	uint32_t local_size[3]{};
	bool primitive = false, vertices = false, topology = false, domain = false;
	std::unordered_map<uint32_t, std::span<const uint32_t>> functions;
	uint32_t root = 0, function = 0, glsl = 0;
	bool replaces_depth = false;
	uint32_t depth_mode = 0;
	std::vector<uint64_t> execution;
	std::unordered_set<uint32_t> precise;
	std::unordered_map<uint32_t, uint32_t> widths;
	size_t begin = 0;
	unsigned entries = 0;
	for (size_t pos = 5; pos < code.size();) {
		uint32_t length = code[pos] >> 16, op = code[pos] & 0xffff;
		if (!length || length > code.size() - pos)
			return {};
		auto words = code.subspan(pos, length);
		if (op == 11 && length == 6 && !memcmp(words.data() + 2, "GLSL.std.450", 13))
			glsl = words[1];
		if (op == 23 && length == 4 && words[3] <= 4)
			widths[words[1]] = words[3];
		if (op == 71 && length == 3 && words[2] == 42) // NoContraction
			precise.insert(words[1]);
		if (stage == Stage::Compute && op == 71 && length == 4 && words[2] == 11 && words[3] == 25) { // BuiltIn WorkgroupSize
			if (!words[1] || selected.workgroup_size)
				return {};
			selected.workgroup_size = words[1];
		}
		if (op == 15) { // OpEntryPoint
			++entries;
			if (length < 4)
				return {};
			const char *name = reinterpret_cast<const char *>(words.data() + 3);
			const size_t bytes = (length - 3) * sizeof(uint32_t);
			const size_t n = strnlen(name, bytes);
			if (n == bytes)
				return {};
			if (words[1] == uint32_t(stage) && entry == std::string_view(name, n)) {
				if (root || !words[2])
					return {};
				root = words[2];
				for (auto id : words.subspan(4 + n / 4))
					selected.variables.insert(id);
			}
		} else if ((op == 16 || op == 331) && length >= 3 && words[1] == root && selected.stage_interface) {
			const auto mode = words[2];
			if (op == 331 || mode == 17) { // LocalSizeId or LocalSize
				if (stage != Stage::Compute || (op == 331 && mode != 38) || local_size[0] || selected.local_size_ids[0] ||
						length != 6 || !words[3] || !words[4] || !words[5])
					return {};
				std::copy_n(words.data() + 3, 3, op == 331 ? selected.local_size_ids : local_size);
			}
			if (mode == 26) { // OutputVertices
				if (vertices || length != 4 || !words[3])
					return {};
				vertices = true;
			}
			primitive |= mode >= 19 && mode <= 23;
			domain |= mode == 22 || mode == 24 || mode == 25;
			topology |= mode >= 27 && mode <= 29;
			if (op == 16 && mode != 17)
				execution.push_back(fnv_64_buf(words.data() + 2, (length - 2) * 4, 1));
		} else if (op == 16 && length >= 3 && words[1] == root && stage == Stage::Pixel) {
			switch (words[2]) {
			case 9: // EarlyFragmentTests
			case 5027: // StencilRefReplacingEXT
				return {};
			case 12: // DepthReplacing
				replaces_depth = true;
				break;
			case 14: // DepthGreater
			case 15: // DepthLess
			case 16: // DepthUnchanged
				depth_mode = words[2];
				break;
			}
		} else if (op == 54) { // OpFunction
			if (length != 5 || function || !words[2])
				return {};
			function = words[2];
			begin = pos + length;
		} else if (op == 56) { // OpFunctionEnd
			if (!function || !functions.emplace(function, code.subspan(begin, pos - begin)).second)
				return {};
			function = 0;
		} else if (op >= 48 && op <= 52) {
			features.specialized = true;
		}
		pos += length;
	}
	if (!root || function || (stage == Stage::Compute && !selected.workgroup_size && !local_size[0] && !selected.local_size_ids[0]) ||
		(stage == Stage::Geometry && (!primitive || !vertices || !topology)) ||
		(stage == Stage::Hull && !vertices) || (stage == Stage::Domain && !domain))
		return {};
	std::vector<uint32_t> pending{root};
	std::unordered_set<uint32_t> sampled;
	for (size_t i = 0; i < pending.size(); ++i) {
		if (!selected.functions.insert(pending[i]).second)
			continue;
		auto body = functions.find(pending[i]);
		if (body == functions.end())
			return {};
		for (auto words = body->second; !words.empty(); words = words.subspan(words[0] >> 16)) {
			const uint32_t op = words[0] & 0xffff;
			auto instruction = words.first(words[0] >> 16);
			if (op == 57) { // OpFunctionCall
				if (instruction.size() < 4)
					return {};
				pending.push_back(instruction[3]);
			}
			if (op == 8 || op == 317) // OpLine, OpNoLine
				continue;
			if (op >= 87 && op <= 98 && instruction.size() >= 3)
				sampled.insert(instruction[2]);
			if (op == 81 && instruction.size() == 5 && sampled.contains(instruction[3])) {
				const uint32_t read[] = {op, instruction[4]};
				features.access = fnv_64_buf(read, sizeof(read), features.access);
			}
			if (op == 79 && instruction.size() >= 6 && (sampled.contains(instruction[3]) || sampled.contains(instruction[4]))) {
				features.access = fnv_64_buf(instruction.data() + 5, (instruction.size() - 5) * 4, features.access);
				sampled.insert(instruction[2]);
			}
			const bool exact = instruction.size() >= 3 && precise.contains(instruction[2]);
			const auto width = instruction.size() >= 3 && widths.contains(instruction[1]) ? widths.at(instruction[1]) : 1u;
			if (op == 12) { // OpExtInst
				if (!glsl || instruction.size() < 5 || instruction[3] != glsl || instruction[4] > 0xffff)
					return {};
				features.operations.push_back(op | (instruction[4] << 16) |
					(instruction[4] == 50 ? (width << 24) | (exact ? 0x80000000u : 0u) : 0u));
			} else {
				const bool arithmetic = op == 129 || op == 131 || op == 133 || op == 142;
				features.operations.push_back(op | (arithmetic ? width << 24 : 0u) |
					(op >= 126 && op <= 148 && exact ? 0x80000000u : 0u));
			}
		}
	}
	// Prior to SPIR-V 1.4 the entry-point list only covers stage inputs and outputs.
	const bool incomplete = entries > 1 && code[1] < 0x10400;
	SpirvEntryInfo info;
	SpirvReflectEntry(code.data(), code.size(), selected, &info);
	features.textures = info.textures;
	if (!info.valid || features.operations.empty())
		return {};
	for (const auto &read : info.uniform_reads) {
		const uint32_t fields[] = {61, read.offset, read.bytes};
		features.access = fnv_64_buf(fields, sizeof(fields), features.access);
	}
	if (stage == Stage::Compute)
		features.execution = fnv_64_buf(info.local_size[0] ? info.local_size : local_size, sizeof(local_size), features.execution);
	if (stage == Stage::Pixel) {
		constexpr uint32_t FragDepth = 22;
		if (replaces_depth) {
			if (info.builtin_outputs.size() != 1 || info.builtin_outputs.front().builtin != FragDepth ||
					info.builtin_outputs.front().bytes != 4)
				return {};
			features.outputs.push_back({UINT32_MAX, 1, Scalar::Float, "sv_depth", depth_mode, 1});
		} else if (depth_mode || !info.builtin_outputs.empty())
			return {};
	} else if (stage == Stage::Vertex) {
		for (auto [builtin, bytes] : info.builtin_outputs) {
			switch (builtin) {
			case 0: // Position
				if (bytes != 16)
					return {};
				features.outputs.push_back({UINT32_MAX, 15, Scalar::Float, "sv_position", 0, 15});
				break;
			case 1: // PointSize
				if (bytes != 4)
					return {};
				features.outputs.push_back({UINT32_MAX, 1, Scalar::Float, "psize", 0, 1});
				break;
			case 3: // ClipDistance
			case 4: // CullDistance
				if (!bytes || bytes % 4 || bytes > 32)
					return {};
				for (uint32_t i = 0; i < bytes / 4; ++i)
					features.outputs.push_back({UINT32_MAX, 1, Scalar::Float,
						builtin == 3 ? "sv_clipdistance" : "sv_culldistance", i, 1});
				break;
			default:
				return {};
			}
		}
	}
	features.resources_known = !incomplete && !features.specialized && !info.incomplete_bindings;
	features.discards = info.discard_count;
	features.samples = uint32_t(std::ranges::count_if(features.operations, [](uint32_t op) { return op == 87 || op == 88; }));
	for (bool output : {false, true}) {
		for (const auto &field : output ? info.out : info.in) {
			if (field.component > 3 || field.components > 4 - field.component || field.scalar == SpirvVarying::Unknown)
				return {};
			auto mask = ((1u << field.components) - 1) << field.component;
			Interface slot{field.location, uint8_t(mask), Scalar(field.scalar), {}, field.index};
			if (selected.stage_interface) {
				if (field.location == UINT32_MAX && field.builtin == UINT32_MAX)
					return {};
				const uint32_t shape[] = {output, field.location, field.builtin, field.array_count, field.member_count, field.patch,
					field.component, field.index, field.flat, field.no_perspective, field.centroid, field.sample, field.scalar, field.components};
				execution.push_back(fnv_64_buf(shape, sizeof(shape), 2));
			} else if (!output && field.location == UINT32_MAX) {
				constexpr uint32_t VertexIndex = 42, InstanceIndex = 43, FragCoord = 15;
				if (stage == Stage::Vertex && (field.builtin == VertexIndex || field.builtin == InstanceIndex) &&
					field.components == 1 && field.scalar != SpirvVarying::Float)
					slot.semantic = field.builtin == VertexIndex ? "sv_vertexid" : "sv_instanceid";
				else if (stage == Stage::Pixel && field.builtin == FragCoord &&
						field.components == 4 && field.scalar == SpirvVarying::Float)
					slot.semantic = "sv_position";
				else
					return {};
			} else if (!output && stage == Stage::Pixel) {
				if (field.flat)
					slot.interpolation = Interpolation::Flat;
				else if (field.sample)
					slot.interpolation = field.no_perspective ? Interpolation::NoPerspectiveSample : Interpolation::Sample;
				else if (field.centroid)
					slot.interpolation = field.no_perspective ? Interpolation::NoPerspectiveCentroid : Interpolation::Centroid;
				else
					slot.interpolation = field.no_perspective ? Interpolation::NoPerspective : Interpolation::Linear;
			}
			(output ? features.outputs : features.inputs).push_back(std::move(slot));
		}
	}
	// Vulkan command slots follow module declaration order, not descriptor binding numbers.
	uint32_t cb = 0, srv = 0;
	const bool stable_views = stage == Stage::Pixel || stage == Stage::Compute || std::ranges::none_of(info.bindings,
		[](const auto &b) { return b.kind == SPIRV_SSBO && b.is_view(); });
	for (auto &b : info.bindings) {
		if (entries == 1 && b.kind == SPIRV_UBO)
			features.uses.push_back({Kind::Constants, b.set, b.binding, cb++, 0});
		if (entries == 1 && stable_views && b.is_view())
			features.uses.push_back({b.kind == SPIRV_SSBO ? Kind::Structured : Kind::Texture,
				b.set, b.binding, srv++, b.texture_reads});
		switch (b.kind) {
		case SPIRV_UBO:
			features.resources.emplace_back(Kind::Constants, Dimension::None, b.set, b.binding, b.bytes,
				b.used ? std::optional(b.used) : std::nullopt, b.dynamic).uniforms = std::move(b.uniforms);
			break;
		case SPIRV_SSBO: {
			auto &resource = features.resources.emplace_back(b.read_only ? Kind::Structured : Kind::Storage,
				Dimension::Buffer, b.set, b.binding, b.stride);
			if (!b.uniforms.members.empty() || !b.uniforms.matrices.empty()) {
				features.resources_known &= selected.stage_interface;
				resource.uniforms = std::move(b.uniforms);
			}
			resource.array_offset = b.array_offset;
			resource.array_count = b.array_count;
			resource.element_type = Scalar(b.element_type);
			resource.element_bits = b.element_bits;
			resource.element_components = b.element_components;
			break;
		}
		case SPIRV_STORAGE_IMAGE:
		case SPIRV_STORAGE_TEXEL_BUFFER:
			if (!selected.stage_interface || b.multisampled || dimension(b) == Dimension::None || !b.sampled_type)
				features.resources_known = false;
			else {
				auto &resource = features.resources.emplace_back(Kind::Storage, dimension(b), b.set, b.binding);
				resource.texture_type = Scalar(b.sampled_type);
				const uint32_t storage[] = {b.image_format, uint32_t(resource.dimension), uint32_t(resource.texture_type)};
				execution.push_back(fnv_64_buf(storage, sizeof(storage), 3));
			}
			break;
		case SPIRV_TEXTURE_SAMPLER:
		case SPIRV_TEXTURE:
		case SPIRV_TEXEL_BUFFER:
			texture(features, dimension(b), b.set, b.binding, Scalar(b.sampled_type), 0).depth = b.depth;
			if (b.kind != SPIRV_TEXTURE_SAMPLER)
				break;
			[[fallthrough]];
		case SPIRV_SAMPLER:
			features.resources.emplace_back(Kind::Sampler, Dimension::None, b.set, b.binding).sampler_mode =
				b.comparison ? ShaderSamplers::Comparison : ShaderSamplers::None;
			break;
		default:
			features.resources_known = false;
		}
	}
	if (!execution.empty()) {
		std::ranges::sort(execution);
		features.execution = fnv_64_buf(execution.data(), execution.size() * sizeof(uint64_t), features.execution);
	}
	canonicalize(features);
	if (selected.functions.size() == 1 && features.resources_known && (entries == 1 || features.resources.empty()) &&
		(stage == Stage::Pixel || stage == Stage::Vertex))
		IR::read_spirv(code, root, precise, features);
	return features;
}
}
