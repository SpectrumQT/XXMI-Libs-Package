#include "DxilAtlas.h"
#include "DxilControlFlow.h"
#include "../DxbcAssembly.h"

#include "../ShaderRegex.h"
#include "PipelineRegistry.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <format>
#include <optional>
#include <regex>
#include <string_view>
#include <type_traits>

namespace {
using namespace DxbcAssembly;

struct Sample {
	std::string result, sampler, u, v, slice, bias;
	std::string replacement;
	std::array<std::string, 4> channels;
	std::string coverage;
	std::string masked_coverage;
	std::string overlay, overlay_weight;
	size_t line = 0;
	unsigned extracted = 0;
	bool biased = false;
};

std::string floating(float value)
{
	return std::format("0x{:016X}", std::bit_cast<uint64_t>(static_cast<double>(value)));
}

struct Instructions {
	std::string code;
	std::string prefix;
	unsigned values = 0;

	std::string emit(const std::string &expression)
	{
		std::string name = std::format("%zz_nv_{}_{}", prefix, values++);
		code += std::format("  {} = {}\n", name, expression);
		return name;
	}

	std::string unary(unsigned opcode, const std::string &value)
	{
		return emit(std::format("call float @dx.op.unary.f32(i32 {}, float {})", opcode, value));
	}

	std::string binary(unsigned opcode, const std::string &left, const std::string &right)
	{
		return emit(std::format("call float @dx.op.binary.f32(i32 {}, float {}, float {})", opcode, left, right));
	}

	std::string arithmetic(const char *op, const std::string &left, const std::string &right)
	{
		return emit(std::format("{} float {}, {}", op, left, right));
	}

	std::string integer(const char *op, const std::string &left, const std::string &right)
	{
		return emit(std::format("{} i32 {}, {}", op, left, right));
	}

	std::string load_uint(unsigned reg, const std::string &index)
	{
		auto buffer = emit(std::format("call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, "
			"%dx.types.Handle %zz_d3dmigoto_t{}, i32 {}, i32 undef)", reg, index));
		return emit(std::format("extractvalue %dx.types.ResRet.i32 {}, 0", buffer));
	}

	std::string select(const std::string &condition, const std::string &yes, const std::string &no)
	{
		return emit(std::format("select i1 {}, float {}, float {}", condition, yes, no));
	}

	std::string channel(const std::string &sample, unsigned index)
	{
		return emit(std::format("extractvalue %dx.types.ResRet.f32 {}, {}", sample, index));
	}

	std::string lerp(const std::string &from, const std::string &to, const std::string &weight)
	{
		auto difference = arithmetic("fsub", to, from);
		return arithmetic("fadd", from, arithmetic("fmul", difference, weight));
	}

	std::string condition(unsigned reg, unsigned component, float expected)
	{
		auto buffer = emit(std::format("call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, "
			"%dx.types.Handle %zz_d3dmigoto_t{}, i32 0, i32 undef)", reg));
		auto value = channel(buffer, component);
		return emit(std::format("fcmp oeq float {}, {}", value, floating(expected)));
	}

	std::string sample_level(unsigned reg, const Sample &sample, const std::string &u, const std::string &v)
	{
		return emit(std::format("call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32 62, "
			"%dx.types.Handle %zz_d3dmigoto_t{}, %dx.types.Handle {}, float {}, float {}, float undef, float undef, "
			"i32 0, i32 0, i32 undef, float 0.000000e+00)", reg, sample.sampler, u, v));
	}

	std::string sample_texture(unsigned reg, const Sample &sample, const std::string &u, const std::string &v)
	{
		const char *operation = sample.biased ? "sampleBias.f32(i32 61" : "sample.f32(i32 60";
		const std::string bias = sample.biased ? ", float " + sample.bias : "";
		return emit(std::format("call %dx.types.ResRet.f32 @dx.op.{}, "
			"%dx.types.Handle %zz_d3dmigoto_t{}, %dx.types.Handle {}, float {}, float {}, float {}, float undef, "
			"i32 0, i32 0, i32 undef{}, float undef)", operation, reg, sample.sampler, u, v, sample.slice, bias));
	}
};

struct TextureSample {
	unsigned texture, sampler;
	std::string_view coordinates, destination, swizzle;
};

struct BufferCondition {
	unsigned slot;
	unsigned channel;
	float expected;
};

struct AtlasLayout {
	float epsilon, lod_scale, lod_offset, lod_min, lod_max, mip_step, first_atlas_mip;
	float width, clamp_inset, first_texel, split_mip, offset_scale, offset_u, offset_v, scale_u, scale_v;
};

struct DetailOverlay {
	unsigned texture;
	float width, height, offset_u, offset_v, scale_u, scale_v;
};

struct PackedMask {
	unsigned tiles, flags, tile_shift, row_stride, tile_mask, tile_width, entry_shift;
	unsigned entries_per_tile, entry_mask, flag_shift, reject, select;
	float width, height, max_x, max_y;
};

struct Constant {
	unsigned slot, offset, channel;
	bool operator==(const Constant &) const = default;
};

struct Lighting {
	Constant enabled, disabled;
	float target;
	bool scalar;
};

std::optional<TextureSample> texture_sample(const AssemblyInstruction &instruction)
{
	if (instruction.operands.size() < 4 || !instruction.opcode.starts_with("sample"))
		return std::nullopt;
	const auto texture = binding(instruction.operands[2], 't', 128);
	const auto sampler = binding(instruction.operands[3], 's', 16);
	if (!texture || !sampler)
		return std::nullopt;
	return TextureSample{ *texture, *sampler, instruction.operands[1], instruction.operands[0], swizzle(instruction.operands[2]) };
}

std::optional<Constant> constant(std::string_view operand, unsigned component)
{
	if (!operand.starts_with("cb"))
		return std::nullopt;
	const auto bracket = operand.find('[');
	const auto end = operand.find(']');
	const auto channels = swizzle(operand);
	if (bracket == operand.npos || end == operand.npos || channels.empty() || (channels.size() > 1 && component >= channels.size()))
		return std::nullopt;
	const auto slot = number<unsigned>(operand.substr(2, bracket - 2));
	const auto offset = number<unsigned>(operand.substr(bracket + 1, end - bracket - 1));
	const auto channel = std::string_view("xyzw").find(channels[channels.size() == 1 ? 0 : component]);
	if (!slot || *slot >= DX12_CB_SIZES || !offset || channel == channels.npos)
		return std::nullopt;
	return Constant{ *slot, *offset, static_cast<unsigned>(channel) };
}

std::string pattern_instruction(std::string_view fragment)
{
	std::string line;
	while (!fragment.empty() && !fragment.starts_with("\\n")) {
		if (fragment.starts_with("\\h+") || fragment.starts_with("\\h*")) {
			line += ' ';
			fragment.remove_prefix(3);
			continue;
		}
		if (fragment.front() == '\\' && fragment.size() > 1)
			fragment.remove_prefix(1);
		line += fragment.front();
		fragment.remove_prefix(1);
	}
	return line;
}

std::vector<AssemblyInstruction> replacement_instructions(std::string_view replacement, const ShaderRegexPattern &pattern)
{
	std::vector<AssemblyInstruction> instructions;
	while (!replacement.empty()) {
		const auto end = replacement.find("\\n");
		auto line = trim(replacement.substr(0, end));
		replacement.remove_prefix(end == replacement.npos ? replacement.size() : end + 2);
		while (line.starts_with("${")) {
			const auto close = line.find('}');
			if (close == line.npos || !pattern.named_capture_groups.count(std::string(line.substr(2, close - 2))))
				break;
			line = trim(line.substr(close + 1));
		}
		if (!line.empty())
			instructions.push_back(assembly_instruction(line));
	}
	return instructions;
}

std::optional<BufferCondition> buffer_condition(const AssemblyInstruction &load, const AssemblyInstruction &compare)
{
	if (load.opcode != "ld_indexable(buffer)(float,float,float,float)" || load.operands.size() != 3
	    || compare.opcode != "eq" || compare.operands.size() != 3 || literal<float>(load.operands[1]) != 0.0f
	    || reg(load.operands[0]) != reg(compare.operands[1]))
		return std::nullopt;
	const auto slot = binding(load.operands[2], 't', 128);
	const auto channels = swizzle(load.operands[2]);
	const auto read = swizzle(compare.operands[1]);
	const auto component = read.empty() ? read.npos : std::string_view("xyzw").find(read[0]);
	const auto expected = literal<float>(compare.operands[2]);
	if (!slot || !expected || *expected == 0 || component >= channels.size())
		return std::nullopt;
	const auto channel = std::string_view("xyzw").find(channels[component]);
	if (channel == channels.npos)
		return std::nullopt;
	return BufferCondition{ *slot, static_cast<unsigned>(channel), *expected };
}

bool opcodes(const std::vector<AssemblyInstruction> &code, size_t start, std::initializer_list<std::string_view> sequence)
{
	if (start > code.size() || code.size() - start < sequence.size())
		return false;
	for (auto opcode : sequence) {
		if (code[start++].opcode != opcode)
			return false;
	}
	return true;
}

std::optional<AtlasLayout> atlas_layout(const std::vector<AssemblyInstruction> &code, size_t start)
{
	if (!opcodes(code, start, { "deriv_rtx_coarse", "deriv_rty_coarse", "dp2", "dp2", "max", "max",
			"log", "mad", "add", "max", "min", "round_ni", "add", "min", "frc", "max", "exp",
			"mul", "mul", "add", "max", "min", "lt", "if_nz", "mad", "add", "add", "endif", "mul" }))
		return std::nullopt;
	struct LayoutOperand {
		float AtlasLayout::*member;
		unsigned instruction, operand, component;
	};
	static constexpr LayoutOperand operands[] = {
		{ &AtlasLayout::epsilon, 5, 2, 0 }, { &AtlasLayout::lod_scale, 7, 2, 0 },
		{ &AtlasLayout::lod_offset, 7, 3, 0 }, { &AtlasLayout::lod_min, 9, 2, 0 },
		{ &AtlasLayout::lod_max, 10, 2, 0 }, { &AtlasLayout::mip_step, 12, 2, 0 },
		{ &AtlasLayout::first_atlas_mip, 15, 2, 0 }, { &AtlasLayout::width, 17, 2, 0 },
		{ &AtlasLayout::clamp_inset, 19, 2, 0 }, { &AtlasLayout::first_texel, 20, 2, 0 },
		{ &AtlasLayout::split_mip, 22, 1, 0 }, { &AtlasLayout::offset_scale, 24, 2, 0 },
		{ &AtlasLayout::offset_u, 24, 3, 0 }, { &AtlasLayout::offset_v, 26, 2, 0 },
		{ &AtlasLayout::scale_u, 28, 2, 0 }, { &AtlasLayout::scale_v, 28, 2, 1 },
	};
	AtlasLayout layout{};
	for (const auto &field : operands) {
		const auto &instruction = code[start + field.instruction];
		if (field.operand >= instruction.operands.size())
			return std::nullopt;
		const auto value = literal<float>(instruction.operands[field.operand], field.component);
		if (!value)
			return std::nullopt;
		layout.*field.member = *value;
	}
	return layout;
}

std::optional<PackedMask> packed_mask(const std::vector<AssemblyInstruction> &code, size_t start, unsigned tiles, unsigned flags)
{
	if (!opcodes(code, start, { "mul", "max", "min", "ftou", "ushr", "imad", "ld_indexable(buffer)(uint,uint,uint,uint)",
			"and", "imad", "ushr", "imad", "ld_indexable(buffer)(uint,uint,uint,uint)", "and", "ishl", "ushr", "and", "ieq", "and" }))
		return std::nullopt;
	struct MaskOperand { unsigned PackedMask::*member; unsigned instruction, operand, component; };
	static constexpr MaskOperand operands[] = {
		{ &PackedMask::tile_shift, 4, 2, 2 }, { &PackedMask::row_stride, 5, 2, 0 },
		{ &PackedMask::tile_mask, 7, 2, 0 }, { &PackedMask::tile_width, 8, 2, 0 },
		{ &PackedMask::entry_shift, 9, 2, 0 }, { &PackedMask::entries_per_tile, 10, 2, 0 },
		{ &PackedMask::entry_mask, 12, 2, 0 }, { &PackedMask::flag_shift, 13, 2, 0 },
		{ &PackedMask::reject, 15, 2, 0 }, { &PackedMask::select, 17, 2, 0 },
	};
	PackedMask mask{ tiles, flags };
	for (const auto &field : operands) {
		const auto &instruction = code[start + field.instruction];
		if (field.operand >= instruction.operands.size())
			return std::nullopt;
		const auto value = literal<unsigned>(instruction.operands[field.operand], field.component);
		if (!value)
			return std::nullopt;
		mask.*field.member = *value;
	}
	if (code[start].operands.size() != 3 || code[start + 2].operands.size() != 3)
		return std::nullopt;
	const auto width = literal<float>(code[start].operands[2]);
	const auto height = literal<float>(code[start].operands[2], 1);
	const auto max_x = literal<float>(code[start + 2].operands[2]);
	const auto max_y = literal<float>(code[start + 2].operands[2], 1);
	if (!width || !height || !max_x || !max_y || mask.tile_shift >= 32 || mask.entry_shift >= 32 || mask.flag_shift >= 32)
		return std::nullopt;
	mask.width = *width;
	mask.height = *height;
	mask.max_x = *max_x;
	mask.max_y = *max_y;
	return mask;
}

}

struct DxilAtlas {
	std::array<unsigned, 4> original_textures;
	std::array<unsigned, 4> atlas_textures;
	unsigned original_matcap, replacement_matcap, coverage_texture, coverage_atlas;
	unsigned coverage_channel;
	BufferCondition atlas_condition, coverage_condition;
	AtlasLayout layout;
	std::optional<DetailOverlay> overlay;
	std::optional<PackedMask> mask;
	std::optional<float> mask_layer;
	std::vector<Lighting> lighting;
	unsigned minimum_targets = 0;
};

namespace {

std::optional<float> lighting_target(const std::vector<AssemblyInstruction> &code,
		const AssemblyInstruction &select, const Constant &enabled, unsigned component)
{
	for (const auto &instruction : code) {
		if (instruction.operands.size() == 3 && instruction.opcode == "add"
		    && instruction.operands[1].starts_with("-cb")
		    && constant(instruction.operands[1].substr(1), 0) == enabled) {
			if (const auto value = literal<float>(instruction.operands[2]))
				return value;
		}
	}
	for (size_t index = 0; index + 1 < code.size(); index++) {
		const auto &instruction = code[index];
		if (instruction.opcode == "add" && instruction.operands.size() == 3
		    && instruction.operands[2].starts_with('-')
		    && reg(instruction.operands[2].substr(1)) == reg(select.operands[0])
		    && code[index + 1].opcode == "mad" && code[index + 1].operands.size() == 4
		    && code[index + 1].operands[0] == select.operands[0]
		    && reg(code[index + 1].operands[1]) == reg(instruction.operands[0])) {
			const auto channels = swizzle(code[index + 1].operands[1]);
			if (component < channels.size()) {
				const auto lane = static_cast<unsigned>(std::string_view("xyzw").find(channels[component]));
				if (const auto value = literal<float>(instruction.operands[1], lane))
					return value;
			}
		}
	}
	for (size_t index = 0; index < code.size(); index++) {
		const auto &move = code[index];
		if (move.opcode != "mov" || move.operands.size() != 2 || !move.operands[0].starts_with("${"))
			continue;
		for (char lane : swizzle(move.operands[0])) {
			const auto source = static_cast<unsigned>(std::string_view("xyzw").find(lane));
			if (constant(move.operands[1], source) != enabled)
				continue;
			for (size_t next = index + 1; next < code.size(); next++) {
				const auto &write = code[next];
				if (write.opcode == "mov" && write.operands.size() == 2
				    && reg(write.operands[0]) == reg(move.operands[0])
				    && swizzle(write.operands[0]).contains(lane)) {
					if (const auto value = literal<float>(write.operands[1], source))
						return value;
				}
			}
		}
	}
	return std::nullopt;
}

std::optional<DetailOverlay> detail_overlay(const std::vector<AssemblyInstruction> &code, size_t start, size_t end,
		const TextureSample &sample)
{
	for (size_t index = start; index + 1 < end; index++) {
		const auto &affine = code[index];
		const auto &scale = code[index + 1];
		if (affine.opcode != "mad" || affine.operands.size() != 4 || scale.opcode != "mul"
		    || scale.operands.size() != 3 || reg(affine.operands[0]) != reg(sample.coordinates)
		    || scale.operands[0] != affine.operands[0] || reg(scale.operands[1]) != reg(sample.coordinates))
			continue;
		const auto width = literal<float>(affine.operands[2]);
		const auto height = literal<float>(affine.operands[2], 1);
		const auto offset_u = literal<float>(affine.operands[3]);
		const auto offset_v = literal<float>(affine.operands[3], 1);
		const auto scale_u = literal<float>(scale.operands[2]);
		const auto scale_v = literal<float>(scale.operands[2], 1);
		if (width && height && offset_u && offset_v && scale_u && scale_v)
			return DetailOverlay{ sample.texture, *width, *height, *offset_u, *offset_v, *scale_u, *scale_v };
	}
	return std::nullopt;
}

}

bool ParseDxilAtlas(const std::vector<std::string> &pattern, ShaderRegexGroup *group)
{
	if (group->patterns.size() != 1 || !group->patterns.begin()->second.do_replace)
		return false;

	DxilAtlas recipe{};
	std::vector<unsigned> original_textures;
	std::vector<std::string> lighting_lines;
	std::optional<unsigned> original_matcap;
	for (std::string_view line : pattern) {
		auto start = line.find("sample_b_indexable\\(texture2d\\)");
		if (start != line.npos) {
			const auto instruction = pattern_instruction(line.substr(start));
			if (auto sample = texture_sample(assembly_instruction(instruction)))
				original_textures.push_back(sample->texture);
		}
		start = line.find("sample_indexable\\(texture2darray\\)");
		if (start != line.npos) {
			const auto instruction = pattern_instruction(line.substr(start));
			if (auto sample = texture_sample(assembly_instruction(instruction)))
				original_matcap = sample->texture;
		}
		start = line.find("movc\\h+");
		if (start != line.npos)
			lighting_lines.push_back(pattern_instruction(line.substr(start)));
		if (line.contains("dcl_output\\h+o")) {
			auto output = line.substr(line.find("dcl_output\\h+o") + 14);
			if (auto index = number<unsigned>(output.substr(0, output.find('\\'))); index && *index < 8)
				recipe.minimum_targets = (std::max)(recipe.minimum_targets, *index + 1);
		}
	}
	if (original_textures.size() != recipe.original_textures.size() || !original_matcap || lighting_lines.empty())
		return false;
	std::copy(original_textures.begin(), original_textures.end(), recipe.original_textures.begin());
	recipe.original_matcap = *original_matcap;

	const auto &legacy_pattern = group->patterns.begin()->second;
	const auto code = replacement_instructions(legacy_pattern.replace, legacy_pattern);
	std::optional<BufferCondition> current_condition, atlas_condition, coverage_condition;
	std::optional<AtlasLayout> layout;
	std::vector<std::pair<size_t, unsigned>> packed_buffers;
	std::map<size_t, TextureSample> biased_samples, explicit_samples;
	std::optional<unsigned> replacement_matcap;
	for (size_t index = 0; index < code.size(); index++) {
		const auto &instruction = code[index];
		if (index && instruction.opcode == "eq") {
			if (const auto condition = buffer_condition(code[index - 1], instruction))
				current_condition = condition;
		} else if (!layout && current_condition && instruction.opcode == "deriv_rtx_coarse") {
			layout = atlas_layout(code, index);
			atlas_condition = current_condition;
		} else if (instruction.opcode == "sample_l_indexable(texture2d)(float,float,float,float)") {
			if (auto sample = texture_sample(instruction))
				explicit_samples.emplace(index, *sample);
		} else if (instruction.opcode == "sample_b_indexable(texture2d)(float,float,float,float)") {
			if (auto sample = texture_sample(instruction))
				biased_samples.emplace(index, *sample);
		} else if (instruction.opcode == "sample_indexable(texture2darray)(float,float,float,float)") {
			if (auto sample = texture_sample(instruction))
				replacement_matcap = sample->texture;
		} else if (instruction.opcode == "ld_indexable(buffer)(uint,uint,uint,uint)" && instruction.operands.size() == 3) {
			if (auto slot = binding(instruction.operands[2], 't', 128))
				packed_buffers.emplace_back(index, *slot);
		}
	}
	if (!layout || !atlas_condition || !replacement_matcap)
		return false;
	recipe.layout = *layout;
	recipe.atlas_condition = *atlas_condition;
	recipe.replacement_matcap = *replacement_matcap;

	std::vector<std::pair<size_t, TextureSample>> pairs;
	const TextureSample *first_low = nullptr, *first_high = nullptr;
	for (auto low = explicit_samples.begin(); low != explicit_samples.end(); ++low) {
		const auto high = std::next(low);
		if (high == explicit_samples.end())
			break;
		const auto &lower = low->second;
		const auto &upper = high->second;
		if (lower.texture != upper.texture || lower.sampler != upper.sampler || lower.coordinates == upper.coordinates
		    || lower.swizzle != upper.swizzle || lower.destination == upper.destination
		    || !lower.coordinates.starts_with("${") || !upper.coordinates.starts_with("${") || high->first - low->first > 3)
			continue;
		if (!first_low) {
			first_low = &lower;
			first_high = &upper;
		}
		if (lower.coordinates == first_low->coordinates && upper.coordinates == first_high->coordinates
		    && lower.destination == first_low->destination && upper.destination == first_high->destination)
			pairs.emplace_back(low->first, lower);
	}
	if (pairs.size() != recipe.atlas_textures.size() + 1)
		return false;
	recipe.atlas_textures = { pairs[0].second.texture, pairs[2].second.texture, pairs[3].second.texture, pairs[4].second.texture };
	recipe.coverage_atlas = pairs[1].second.texture;

	auto coverage = biased_samples.lower_bound(pairs[1].first);
	if (coverage == biased_samples.begin())
		return false;
	--coverage;
	recipe.coverage_texture = coverage->second.texture;
	if (coverage->second.swizzle.empty())
		return false;
	const auto channel = std::string_view("xyzw").find(coverage->second.swizzle[0]);
	if (channel == std::string_view::npos || pairs[1].second.swizzle != coverage->second.swizzle)
		return false;
	recipe.coverage_channel = static_cast<unsigned>(channel);
	for (size_t index = 1; index < coverage->first; index++) {
		if (auto condition = buffer_condition(code[index - 1], code[index]))
			coverage_condition = condition;
	}
	if (!coverage_condition)
		return false;
	recipe.coverage_condition = *coverage_condition;

	for (auto sample = biased_samples.upper_bound(pairs[2].first); sample != biased_samples.end() && sample->first < pairs[3].first; ++sample) {
		if (auto overlay = detail_overlay(code, pairs[2].first, sample->first, sample->second))
			recipe.overlay = overlay;
	}
	if (!packed_buffers.empty()) {
		if (packed_buffers.size() != 2 || packed_buffers[0].first < 6 || packed_buffers[1].first != packed_buffers[0].first + 5)
			return false;
		recipe.mask = packed_mask(code, packed_buffers[0].first - 6, packed_buffers[0].second, packed_buffers[1].second);
		if (!recipe.mask)
			return false;
		for (size_t index = pairs[4].first; index + 2 < code.size(); index++) {
			const auto &test = code[index];
			const auto &sample = code[index + 2];
			if (test.opcode != "eq" || test.operands.size() != 3 || !test.operands[1].ends_with(".z")
			    || code[index + 1].opcode != "if_nz" || !sample.opcode.starts_with("sample_indexable(texture2darray)"))
				continue;
			if (const auto texture = texture_sample(sample); texture && texture->texture == recipe.replacement_matcap) {
				recipe.mask_layer = literal<float>(test.operands[2]);
				break;
			}
		}
	}

	for (const auto &line : lighting_lines) {
		const auto select = assembly_instruction(line);
		if (select.operands.size() != 4)
			return false;
		const auto channels = swizzle(select.operands[0]);
		for (char lane : channels) {
			const auto component = static_cast<unsigned>(std::string_view("xyzw").find(lane));
			const auto enabled = constant(select.operands[2], component);
			const auto disabled = constant(select.operands[3], component);
			if (!enabled || !disabled)
				return false;
			const auto target = lighting_target(code, select, *enabled, component);
			if (!target)
				return false;
			recipe.lighting.push_back({ *enabled, *disabled, *target, channels.size() == 1 });
		}
	}

	std::map<unsigned, DxilDeclaration> resources;
	for (const auto &line : group->declarations) {
		const auto declaration = assembly_instruction(line);
		if (declaration.operands.size() != 1)
			continue;
		auto operand = declaration.operands[0];
		auto end = operand.find_last_of(" \t");
		if (end == operand.npos)
			continue;
		auto slot = binding(operand.substr(end + 1), 't', 128);
		if (!slot)
			continue;
		const auto format = trim(operand.substr(0, end));
		unsigned dimension;
		if (declaration.opcode == "dcl_resource_texture2d")
			dimension = D3D_SRV_DIMENSION_TEXTURE2D;
		else if (declaration.opcode == "dcl_resource_texture2darray")
			dimension = D3D_SRV_DIMENSION_TEXTURE2DARRAY;
		else if (declaration.opcode == "dcl_resource_buffer")
			dimension = D3D_SRV_DIMENSION_BUFFER;
		else
			continue;
		const bool uint_buffer = format == "(uint,uint,uint,uint)" && dimension == D3D_SRV_DIMENSION_BUFFER;
		if (uint_buffer || format == "(float,float,float,float)")
			resources.emplace(*slot, DxilDeclaration{ *slot, dimension, false, false, uint_buffer });
	}
	std::map<unsigned, DxilDeclaration> used;
	const auto require = [&](unsigned slot, unsigned dimension, bool uint_buffer = false) {
		auto resource = resources.find(slot);
		if (resource == resources.end() || resource->second.dimension != dimension || resource->second.uint_buffer != uint_buffer)
			return false;
		used.emplace(slot, resource->second);
		return true;
	};
	for (auto texture : recipe.atlas_textures)
		if (!require(texture, D3D_SRV_DIMENSION_TEXTURE2D))
			return false;
	if (!require(recipe.coverage_texture, D3D_SRV_DIMENSION_TEXTURE2D) || !require(recipe.coverage_atlas, D3D_SRV_DIMENSION_TEXTURE2D)
	    || !require(recipe.replacement_matcap, D3D_SRV_DIMENSION_TEXTURE2DARRAY)
	    || !require(recipe.atlas_condition.slot, D3D_SRV_DIMENSION_BUFFER) || !require(recipe.coverage_condition.slot, D3D_SRV_DIMENSION_BUFFER)
	    || (recipe.overlay && !require(recipe.overlay->texture, D3D_SRV_DIMENSION_TEXTURE2D))
	    || (recipe.mask && (!require(recipe.mask->tiles, D3D_SRV_DIMENSION_BUFFER, true)
			|| !require(recipe.mask->flags, D3D_SRV_DIMENSION_BUFFER, true))))
		return false;
	for (const auto &entry : used)
		group->dxil_declarations.push_back(entry.second);
	group->dxil_atlas = std::make_shared<DxilAtlas>(std::move(recipe));
	return true;
}

bool DxilAtlasMatches(const DxilAtlas &atlas, const Dx12ShaderInfo &shader)
{
	const auto has_texture = [&](unsigned slot) { return (shader.srv[slot / 64] & (1ull << (slot % 64))) != 0; };
	// Native variants can omit the scalar lighting select while keeping the color constants.
	const auto has_constant = [&](const Constant &value, bool scalar) {
		return (shader.cbv & (1ull << value.slot))
			&& (scalar || shader.cb_bytes[value.slot] >= 16ull * value.offset + 4 * (value.channel + 1));
	};
	return !shader.has_uav && shader.targets >= atlas.minimum_targets && has_texture(atlas.original_matcap)
		&& std::all_of(atlas.original_textures.begin(), atlas.original_textures.end(), has_texture)
		&& std::all_of(atlas.lighting.begin(), atlas.lighting.end(), [&](const Lighting &lighting) {
			return has_constant(lighting.enabled, lighting.scalar) && has_constant(lighting.disabled, lighting.scalar);
		});
}

namespace {

struct AtlasCoordinates {
	std::string u, v;
};

AtlasCoordinates atlas_coordinates(Instructions &ir, const AtlasLayout &layout, const Sample &sample, const std::string &level)
{
	auto scale = ir.binary(35, level, floating(layout.first_atlas_mip));
	auto width = ir.arithmetic("fmul", floating(layout.width), ir.unary(21, ir.arithmetic("fsub", "-0.000000e+00", scale)));
	auto limit = ir.arithmetic("fadd", width, floating(layout.clamp_inset));
	auto texel = [&](const std::string &uv) {
		auto position = ir.arithmetic("fmul", uv, width);
		return ir.binary(36, ir.binary(35, position, floating(layout.first_texel)), limit);
	};
	auto offset = ir.emit(std::format("fcmp ogt float {}, {}", level, floating(layout.split_mip)));
	auto offset_u = ir.arithmetic("fadd", floating(layout.offset_u), ir.arithmetic("fmul", width, floating(layout.offset_scale)));
	auto u = ir.arithmetic("fadd", texel(sample.u), ir.select(offset, offset_u, "0.000000e+00"));
	auto v = ir.arithmetic("fadd", texel(sample.v), ir.select(offset, floating(layout.offset_v), "0.000000e+00"));
	return { ir.arithmetic("fmul", u, floating(layout.scale_u)), ir.arithmetic("fmul", v, floating(layout.scale_v)) };
}

void patch_material_sample(const DxilAtlas &atlas, unsigned index, Sample &sample, const Sample &diffuse, const Sample &normal)
{
	const AtlasLayout &layout = atlas.layout;
	Instructions ir{ {}, std::to_string(index) };
	const auto &atlas_condition = atlas.atlas_condition;
	auto enabled = ir.condition(atlas_condition.slot, atlas_condition.channel, atlas_condition.expected);
	auto length_squared = [&](unsigned derivative) {
		auto x = ir.unary(derivative, sample.u);
		auto y = ir.unary(derivative, sample.v);
		return ir.arithmetic("fadd", ir.arithmetic("fmul", x, x), ir.arithmetic("fmul", y, y));
	};
	auto footprint = ir.binary(35, length_squared(83), length_squared(84));
	auto logarithm = ir.unary(23, ir.binary(35, footprint, floating(layout.epsilon)));
	auto mip = ir.arithmetic("fadd", ir.arithmetic("fmul", logarithm, floating(layout.lod_scale)), floating(layout.lod_offset));
	mip = ir.binary(36, ir.binary(35, ir.arithmetic("fadd", mip, sample.bias), floating(layout.lod_min)), floating(layout.lod_max));
	auto lower = ir.unary(27, mip);
	auto upper = ir.binary(36, ir.arithmetic("fadd", lower, floating(layout.mip_step)), floating(layout.lod_max));
	auto blend = ir.arithmetic("fsub", mip, lower);
	auto from_base = ir.emit(std::format("fcmp oeq float {}, 0.000000e+00", lower));
	auto lo = atlas_coordinates(ir, layout, sample, lower);
	auto hi = atlas_coordinates(ir, layout, sample, upper);
	const unsigned texture = atlas.atlas_textures[index];
	auto near_sample = ir.sample_level(texture, sample, lo.u, lo.v);
	auto far_sample = ir.sample_level(texture, sample, hi.u, hi.v);
	auto atlas_channel = [&](const std::string &original, const std::string &lower_sample, const std::string &upper_sample, unsigned channel) {
		auto first = ir.select(from_base, original, ir.channel(lower_sample, channel));
		return ir.select(enabled, ir.lerp(first, ir.channel(upper_sample, channel), blend), original);
	};
	if (index == 0) {
		const auto &condition = atlas.coverage_condition;
		auto coverage_enabled = ir.condition(condition.slot, condition.channel, condition.expected);
		auto original = ir.channel(ir.sample_texture(atlas.coverage_texture, sample, sample.u, sample.v), atlas.coverage_channel);
		auto lower_coverage = ir.sample_level(atlas.coverage_atlas, sample, lo.u, lo.v);
		auto upper_coverage = ir.sample_level(atlas.coverage_atlas, sample, hi.u, hi.v);
		auto coverage = atlas_channel(original, lower_coverage, upper_coverage, atlas.coverage_channel);
		sample.coverage = ir.select(coverage_enabled, coverage, "0.000000e+00");
		if (atlas.mask) {
			const auto &mask = *atlas.mask;
			auto pixel = [&](const std::string &uv, float width, float max_pixel) {
				auto scaled = ir.arithmetic("fmul", uv, floating(width));
				auto clamped = ir.binary(36, ir.binary(35, scaled, "0.000000e+00"), floating(max_pixel));
				return ir.emit(std::format("fptoui float {} to i32", clamped));
			};
			auto x = pixel(sample.u, mask.width, mask.max_x);
			auto y = pixel(sample.v, mask.height, mask.max_y);
			const auto tile_shift = std::to_string(mask.tile_shift);
			const auto tile_mask = std::to_string(mask.tile_mask);
			auto row = ir.integer("mul", ir.integer("lshr", y, tile_shift), std::to_string(mask.row_stride));
			auto tile = ir.integer("add", row, ir.integer("lshr", x, tile_shift));
			auto entry = ir.integer("mul", ir.integer("and", y, tile_mask), std::to_string(mask.tile_width));
			entry = ir.integer("add", entry, ir.integer("and", x, tile_mask));
			auto base = ir.integer("mul", ir.load_uint(mask.tiles, tile), std::to_string(mask.entries_per_tile));
			auto packed = ir.integer("add", base, ir.integer("lshr", entry, std::to_string(mask.entry_shift)));
			auto shift = ir.integer("shl", ir.integer("and", entry, std::to_string(mask.entry_mask)), std::to_string(mask.flag_shift));
			auto flags = ir.integer("lshr", ir.load_uint(mask.flags, packed), shift);
			auto allowed = ir.emit(std::format("icmp eq i32 {}, 0", ir.integer("and", flags, std::to_string(mask.reject))));
			auto selected = ir.emit(std::format("icmp ne i32 {}, 0", ir.integer("and", flags, std::to_string(mask.select))));
			auto visible = ir.emit(std::format("and i1 {}, {}", allowed, selected));
			sample.masked_coverage = ir.select(visible, sample.coverage, "0.000000e+00");
		}
	}
	if (index == 1 && atlas.overlay) {
		const auto &overlay = *atlas.overlay;
		auto coordinate = [&](const std::string &uv, float width, float offset, float scale) {
			auto pixel = ir.arithmetic("fmul", uv, floating(width));
			return ir.arithmetic("fmul", ir.arithmetic("fadd", pixel, floating(offset)), floating(scale));
		};
		auto u = coordinate(sample.u, overlay.width, overlay.offset_u, overlay.scale_u);
		auto v = coordinate(sample.v, overlay.height, overlay.offset_v, overlay.scale_v);
		auto inside = [&](const std::string &coordinate) {
			auto above = ir.emit(std::format("fcmp oge float {}, 0.000000e+00", coordinate));
			auto below = ir.emit(std::format("fcmp olt float {}, 1.000000e+00", coordinate));
			return ir.emit(std::format("and i1 {}, {}", above, below));
		};
		auto in_bounds = ir.emit(std::format("and i1 {}, {}", inside(u), inside(v)));
		sample.overlay = ir.sample_texture(overlay.texture, sample, u, v);
		sample.overlay_weight = ir.select(in_bounds, ir.arithmetic("fmul", ir.channel(sample.overlay, 3), diffuse.coverage), "0.000000e+00");
	}
	for (unsigned channel = 0; channel < 4; channel++) {
		if (!(sample.extracted & (1u << channel)))
			continue;
		auto original = ir.channel(sample.result, channel);
		auto transformed = atlas_channel(original, near_sample, far_sample, channel);
		if (index == 1 && atlas.overlay && channel < 2)
			transformed = ir.lerp(transformed, ir.channel(sample.overlay, channel + 1), sample.overlay_weight);
		else if (index == 3 && atlas.overlay && channel == 2)
			transformed = ir.lerp(transformed, ir.channel(normal.overlay, 0), normal.overlay_weight);
		sample.channels[channel] = transformed;
	}
	sample.replacement = std::move(ir.code);
}

void patch_matcap_sample(const DxilAtlas &atlas, Sample &sample, const Sample &diffuse)
{
	Instructions ir{ {}, "array" };
	auto coverage = atlas.mask ? diffuse.masked_coverage : diffuse.coverage;
	if (atlas.mask_layer) {
		auto matching_slice = ir.emit(std::format("fcmp oeq float {}, {}", sample.slice, floating(*atlas.mask_layer)));
		coverage = ir.select(matching_slice, coverage, "0.000000e+00");
	}
	auto matcap = ir.sample_texture(atlas.replacement_matcap, sample, sample.u, sample.v);
	for (unsigned channel = 0; channel < 4; channel++) {
		if (sample.extracted & (1u << channel))
			sample.channels[channel] = ir.lerp(ir.channel(sample.result, channel), ir.channel(matcap, channel), coverage);
	}
	sample.replacement = std::move(ir.code);
}

}

bool PatchDxilAtlas(std::string *shader, size_t entry, const DxilAtlas &atlas)
{
	static const std::regex handle_pattern(R"(^  (%[0-9]+) = call %dx\.types\.Handle @dx\.op\.createHandle\(i32 57, i8 ([02]), i32 [0-9]+, i32 ([0-9]+), i1 false\).*)");
	static const std::regex sample_pattern(R"(^  (%[0-9]+) = call %dx\.types\.ResRet\.f32 @dx\.op\.sample(Bias)?\.f32\(i32 (?:60|61), %dx\.types\.Handle (%[0-9]+), %dx\.types\.Handle (%[0-9]+), float ([^,]+), float ([^,]+), float ([^,]+), float undef, i32 (?:0|undef), i32 (?:0|undef), i32 (?:0|undef), (?:float ([^,]+), )?float undef\).*)");
	static const std::regex channel_pattern(R"(^  (%[0-9]+) = extractvalue %dx\.types\.ResRet\.f32 (%[0-9]+), ([0-3])$)");
	static const std::regex cbuffer_load(R"(^  (%[0-9]+) = call %dx\.types\.CBufRet\.f32 @dx\.op\.cbufferLoadLegacy\.f32\(i32 59, %dx\.types\.Handle (%[0-9]+), i32 ([0-9]+)\).*)");
	static const std::regex cbuffer_channel(R"(^  (%[0-9]+) = extractvalue %dx\.types\.CBufRet\.f32 (%[0-9]+), ([0-3])$)");
	static const std::regex material_select(R"(^  (%[0-9]+) = select i1 (%[0-9]+), float (%[0-9]+), float (%[0-9]+)$)");
	if (entry == shader->npos)
		return false;
	const auto end = shader->find("\n}", entry);
	const auto declarations = shader->find("\nattributes ");
	if (end == shader->npos || declarations == shader->npos || declarations <= end)
		return false;

	std::map<unsigned, size_t> texture_indices;
	for (size_t index = 0; index < atlas.original_textures.size(); index++)
		texture_indices.emplace(atlas.original_textures[index], index);
	const size_t matcap_index = atlas.original_textures.size();
	texture_indices.emplace(atlas.original_matcap, matcap_index);
	std::array<Sample, 5> samples;
	std::map<std::string, unsigned> textures, cbuffers;
	std::map<std::string, size_t> results;
	std::map<std::string, Constant> lighting_loads, lighting_values;
	std::vector<std::string_view> lines, line_blocks;
	DxilControlFlow flow;
	for (auto start = entry; start <= end;) {
		const auto next = shader->find('\n', start);
		lines.emplace_back(shader->data() + start, next - start);
		start = next + 1;
	}

	std::match_results<std::string_view::const_iterator> match;
	for (size_t index = 0; index < lines.size(); index++) {
		const auto line = lines[index];
		if (!flow.read_label(line))
			return false;
		line_blocks.push_back(flow.block);
		if (line.contains("@dx.op.createHandle") && std::regex_match(line.begin(), line.end(), match, handle_pattern)) {
			if (const auto slot = number<unsigned>(std::string_view(match[3].first, match[3].second))) {
				auto &handles = *match[2].first == '0' ? textures : cbuffers;
				handles.emplace(match[1].str(), *slot);
			}
		} else if (line.contains("@dx.op.sample") && std::regex_match(line.begin(), line.end(), match, sample_pattern)) {
			const auto handle = textures.find(match[3].str());
			if (handle == textures.end())
				continue;
			const auto sample_index = texture_indices.find(handle->second);
			if (sample_index == texture_indices.end())
				continue;
			auto &sample = samples[sample_index->second];
			const bool is_array = match[7].str() != "undef";
			if (is_array != (sample_index->second == matcap_index))
				continue;
			if (!sample.result.empty())
				return false;
			sample.result = match[1].str();
			sample.biased = match[2].matched;
			sample.sampler = match[4].str();
			sample.u = match[5].str();
			sample.v = match[6].str();
			sample.slice = match[7].str();
			sample.bias = match[8].str();
			sample.line = index;
			results.emplace(sample.result, sample_index->second);
		} else if (line.contains("extractvalue %dx.types.ResRet.f32")
			&& std::regex_match(line.begin(), line.end(), match, channel_pattern)) {
			const auto result = results.find(match[2].str());
			if (result != results.end())
				samples[result->second].extracted |= 1u << (*match[3].first - '0');
		} else if (line.contains("@dx.op.cbufferLoadLegacy.f32")
			&& std::regex_match(line.begin(), line.end(), match, cbuffer_load)) {
			const auto cbuffer = cbuffers.find(match[2].str());
			const auto offset = number<unsigned>(std::string_view(match[3].first, match[3].second));
			if (cbuffer != cbuffers.end() && offset)
				lighting_loads.emplace(match[1].str(), Constant{ cbuffer->second, *offset, 0 });
		} else if (line.contains("extractvalue %dx.types.CBufRet.f32")
			&& std::regex_match(line.begin(), line.end(), match, cbuffer_channel)) {
			const auto load = lighting_loads.find(match[2].str());
			if (load != lighting_loads.end())
				lighting_values.emplace(match[1].str(), Constant{ load->second.slot, load->second.offset, static_cast<unsigned>(*match[3].first - '0') });
		}
	}

	const auto dominates = [&](size_t definition, size_t use) {
		const auto from = line_blocks[definition];
		if (line_blocks[use] == from)
			return definition < use;
		return flow.dominates(from, line_blocks[use]);
	};
	for (size_t index = 0; index < matcap_index; index++) {
		if (!samples[index].extracted || !samples[index].biased || samples[index].bias.empty())
			return false;
	}
	const size_t coverage = samples[0].line;
	const bool patch_matcap = samples[matcap_index].extracted != 0;
	if ((atlas.overlay && (!dominates(coverage, samples[1].line) || !dominates(samples[1].line, samples[3].line)))
	    || (patch_matcap && !dominates(coverage, samples[matcap_index].line)))
		return false;
	for (unsigned index = 0; index < matcap_index; index++)
		patch_material_sample(atlas, index, samples[index], samples[0], samples[1]);
	if (patch_matcap)
		patch_matcap_sample(atlas, samples[matcap_index], samples[0]);

	std::string replacement;
	Instructions lighting{ {}, "light" };
	for (size_t index = 0; index < lines.size(); index++) {
		const auto line = lines[index];
		if (line.contains("@dx.op.sample") && std::regex_match(line.begin(), line.end(), match, sample_pattern)) {
			replacement.append(line).append("\n");
			const auto sample = results.find(match[1].str());
			if (sample != results.end())
				replacement += samples[sample->second].replacement;
			continue;
		}
		if (line.contains("extractvalue %dx.types.ResRet.f32") && std::regex_match(line.begin(), line.end(), match, channel_pattern)) {
			const auto sample = results.find(match[2].str());
			const unsigned channel = *match[3].first - '0';
			if (sample != results.end() && !samples[sample->second].channels[channel].empty()) {
				const auto &value = samples[sample->second].channels[channel];
				replacement += std::format("  {} = select i1 true, float {}, float {}\n", match[1].str(), value, value);
				continue;
			}
		}
		if (line.contains(" = select i1 ") && std::regex_match(line.begin(), line.end(), match, material_select)) {
			const auto yes = lighting_values.find(match[3].str());
			const auto no = lighting_values.find(match[4].str());
			if (yes != lighting_values.end() && no != lighting_values.end()) {
				const auto rule = std::ranges::find_if(atlas.lighting, [&](const Lighting &item) {
					return item.enabled == yes->second && item.disabled == no->second;
				});
				if (rule != atlas.lighting.end()) {
					if (!dominates(coverage, index))
						return false;
					const auto &diffuse = samples[0];
					const auto &weight = atlas.mask ? diffuse.masked_coverage : diffuse.coverage;
					auto adjusted = lighting.lerp(match[3].str(), floating(rule->target), weight);
					replacement += lighting.code + std::format("  {} = select i1 {}, float {}, float {}\n",
						match[1].str(), match[2].str(), adjusted, match[4].str());
					lighting.code.clear();
					continue;
				}
			}
		}
		replacement.append(line).append("\n");
	}

	std::string extra;
	const auto declare = [&](std::string_view signature, std::string_view arguments) {
		if (!shader->contains(signature))
			extra += std::format("\n{}{}\n", signature, arguments);
	};
	if (atlas.mask)
		declare("declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32", "(i32, %dx.types.Handle, i32, i32)");
	declare("declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32", "(i32, %dx.types.Handle, i32, i32)");
	declare("declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32",
		"(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)");
	declare("declare float @dx.op.unary.f32", "(i32, float)");
	declare("declare float @dx.op.binary.f32", "(i32, float, float)");
	shader->insert(declarations, extra);
	shader->replace(entry, end - entry + 1, replacement);
	return true;
}
