#include "ShaderRecords.h"
#include "ShaderRegex.h"
#include "ShaderCache.h"
#include "ShaderPatch.h"
#include "ShaderCompatibility.generated.h"
#include "ShaderStats.h"
#include "RenderTrace.h"
#include "CommandList.h"
#include "IniHandler.h"
#include "globals.h" // For ShaderOverride FIXME: This should be in a separate header
#include "log.h"
#include "Overlay.h"
#include "dx12/PipelineRegistry.h"
#include "dx12/DxilPatch.h"
#include "dx12/HashDump.h"
#include "ByteCodeReader.h"
#include <Shlwapi.h>

#include <algorithm>
#include <bit>
#include <bitset>
#include <ranges>
#include <string_view>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

void ShaderBindings::index_texture_ranges()
{
	if (sampled.empty())
		return;
	// FXC can schedule samples in reverse order. Vulkan ranges must also
	// follow sampling order and stay within the same descriptor set.
	std::array<uint8_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> order{};
	for (size_t i = 0; i < sampled.size(); ++i)
		if (resources[sampled[i]].dimension == D3D_SRV_DIMENSION_TEXTURE2D)
			order[sampled[i]] = static_cast<uint8_t>(i + 1);
	texture_ranges.reserve(sampled.size());
	uint8_t length = 0;
	for (size_t i = order.size(); i-- > 0;) {
		if (!order[i]) {
			length = 0;
			continue;
		}
		if (length && (resources[i].set != resources[i + 1].set ||
		    (resources[i].set >= 0 && order[i] + 1 != order[i + 1])))
			length = 0;
		texture_ranges.push_back({static_cast<uint8_t>(i), ++length});
	}
}

ShaderRegexGroups shader_regex_groups;
bool shader_regex_d3d_groups;
bool shader_regex_dxil_groups;
uint32_t shader_regex_hash;

// The outcome of ShaderRegex analysis for one shader hash, kept in memory so
// that a config reload which leaves the ShaderRegex sections alone, or a
// shader the game creates again, is served without reading the cache files
// or disassembling the shader again. Only valid while regex_hash matches
// shader_regex_hash. Accessed with G->mCriticalSection held. A result taken
// from a background job has no patched_bytecode, see restore_patched_bytecode().
struct ShaderRegexResult {
	uint32_t regex_hash = 0;
	std::wstring shader_type;
	std::string model;
	bool patched = false;
	std::vector<uint32_t> match_ids;
	std::vector<BYTE> patched_bytecode;
	std::wstring tagline;
};
static std::unordered_map<UINT64, ShaderRegexResult> shader_regex_results;

static std::mutex shader_regex_analysis_lock;

static void log_pcre2_error_nonl(int err, const char *fmt, ...)
{
	PCRE2_UCHAR buf[120]; // doco says "120 code units is ample"
	va_list ap;

	pcre2_get_error_message(err, buf, sizeof(buf));

	va_start(ap, fmt);
	vLogInfo(fmt, ap);
	va_end(ap);

	LogInfo(": %s\n", buf);
}

static bool get_shader_model(std::string *asm_text, std::string *shader_model)
{
	size_t shader_model_pos;

	for (
		shader_model_pos = asm_text->find("\n");
		shader_model_pos != std::string::npos && (*asm_text)[shader_model_pos + 1] == '/';
		shader_model_pos = asm_text->find("\n", shader_model_pos + 1)
	) {}

	if (shader_model_pos == std::string::npos)
		return false;

	*shader_model = asm_text->substr(shader_model_pos + 1, asm_text->find("\n", shader_model_pos + 1) - shader_model_pos - 1);
	return true;
}

// ShaderCache begin Regex
static bool find_dcl_end(std::string *asm_text, size_t *dcl_end_pos)
{
	// FIXME: Might be better to scan forwards

	*dcl_end_pos = asm_text->rfind("\ndcl_");
	*dcl_end_pos = asm_text->find("\n", *dcl_end_pos + 1);

	if (*dcl_end_pos == std::string::npos) {
		LogInfo("WARNING: Unable to locate end of shader declarations!\n");
		return false;
	}

	return true;
}

static bool insert_declarations(std::string *asm_text, const ShaderRegexDeclarations *declarations)
{
	ShaderRegexDeclarations::const_iterator i;
	std::string insert_str;
	size_t dcl_end;
	bool patch = false;

	if (!find_dcl_end(asm_text, &dcl_end))
		return false;

	for (i = declarations->begin(); i != declarations->end(); i++) {
		insert_str = std::string("\n") + *i;

		if (asm_text->find(insert_str + std::string("\n")) != std::string::npos)
			continue;

		asm_text->insert(dcl_end, insert_str);
		dcl_end += insert_str.size();

		patch = true;
	}

	return patch;
}

static bool find_dcl_temps(std::string *asm_text, size_t *dcl_temps_pos)
{
	// Could use regex for this as well, but given we only need to find a
	// constant string it will be more efficient to just do this:
	*dcl_temps_pos = asm_text->find("\ndcl_temps ", 0);

	if (*dcl_temps_pos == std::string::npos)
		return false;

	return true;
}

static unsigned get_dcl_temps(std::string *asm_text)
{
	size_t dcl_temps;
	unsigned tmp_regs = 0;

	if (!find_dcl_temps(asm_text, &dcl_temps))
		return 0;

	tmp_regs = stoul(asm_text->substr(dcl_temps + 10, 4));
	LogInfo("Found dcl_temps %d\n", tmp_regs);

	return tmp_regs;
}

static bool update_dcl_temps(std::string *asm_text, size_t new_val)
{
	size_t dcl_temps, dcl_temps_end, dcl_end;
	std::string insert_str;

	if (find_dcl_temps(asm_text, &dcl_temps)) {
		dcl_temps += 11;
		dcl_temps_end = asm_text->find("\n", dcl_temps);
		LogInfo("Updating dcl_temps %Iu\n", new_val);
		asm_text->replace(dcl_temps, dcl_temps_end - dcl_temps, std::to_string(new_val));
		return true;
	}

	if (!find_dcl_end(asm_text, &dcl_end))
		return false;

	insert_str = std::string("\ndcl_temps ") + std::to_string(new_val);
	LogInfo("Inserting dcl_temps %Iu\n", new_val);
	asm_text->insert(dcl_end, insert_str);
	dcl_end += insert_str.size();

	return true;
}

ShaderRegexPattern::ShaderRegexPattern() :
	regex(NULL),
	do_replace(false)
{
}

ShaderRegexPattern::~ShaderRegexPattern()
{
	pcre2_code_free(regex);
}

bool ShaderRegexPattern::compile(std::string *pattern)
{
	mentions_sample = StrStrIA(pattern->c_str(), "sample") != nullptr;
	const auto multiply = StrStrIA(pattern->c_str(), "mul");
	const auto returns = StrStrIA(pattern->c_str(), "ret");
	mentions_normalization = multiply && returns &&
		StrStrIA(pattern->c_str(), "dp3") && StrStrIA(pattern->c_str(), "rsq");
	mentions_dot_transform = StrStrIA(pattern->c_str(), "dp4") && StrStrIA(pattern->c_str(), "mov") && StrStrIA(pattern->c_str(), "cb");
	mentions_matrix_product = multiply && StrStrIA(pattern->c_str(), "cb");
	mentions_translation = mentions_matrix_product && StrStrIA(pattern->c_str(), "add");
	mentions_transform = multiply && returns && StrStrIA(pattern->c_str(), "mad") && StrStrIA(pattern->c_str(), "cb");
	mentions_limit = StrStrIA(pattern->c_str(), "min") || StrStrIA(pattern->c_str(), "max");
	mentions_discard = StrStrIA(pattern->c_str(), "discard") != nullptr;
	const auto mad = StrStrIA(pattern->c_str(), "mad");
	mentions_discard_offset = mentions_discard && mad && StrStrIA(mad + 3, "discard") && StrStrIA(pattern->c_str(), "and");
	mentions_dither = mentions_discard && mentions_sample && StrStrIA(pattern->c_str(), "dcl_immediateConstantBuffer") &&
		StrStrIA(pattern->c_str(), "ftou") && StrStrIA(pattern->c_str(), "bfi");
	mentions_temps = StrStrIA(pattern->c_str(), "dcl_temps") != nullptr;
	uint32_t name_table_entry_size;
	uint32_t name_table_count;
	uint32_t i;
	PCRE2_SPTR name_table;
	PCRE2_SIZE err_off;
	int err;

	// CASELESS is for compatibility with d3dcompiler_46 & 47 without
	// having to always remember to account for the dcl_constantbuffer
	// differences:
	regex = pcre2_compile((PCRE2_SPTR)pattern->c_str(),
			pattern->length(), // or PCRE2_ZERO_TERMINATED
			PCRE2_CASELESS | PCRE2_MULTILINE,
			&err, &err_off, NULL);
	if (!regex) {
		log_pcre2_error_nonl(err, "  WARNING: PCRE2 regex compilation failed at offset %u", (unsigned)err_off);
		return false;
	}

	{
		ShaderStats::Timer timer(ShaderStats::jit);
		pcre2_jit_compile(regex, PCRE2_JIT_COMPLETE);
	}

	pcre2_pattern_info(regex, PCRE2_INFO_NAMECOUNT, &name_table_count);
	pcre2_pattern_info(regex, PCRE2_INFO_NAMEENTRYSIZE, &name_table_entry_size);
	pcre2_pattern_info(regex, PCRE2_INFO_NAMETABLE, &name_table);

	static_assert(PCRE2_CODE_UNIT_WIDTH == 8, "Need to fix name table parsing for non-8bit pcre2");
	for (i = 0; i < name_table_count; i++)
		named_capture_groups.insert(std::string((char*)(name_table + name_table_entry_size*i + 2)));

	return true;
}

bool ShaderRegexPattern::named_group_overlaps(ShaderRegexTemps &other_set)
{
	ShaderRegexTemps intersection;

	// C++ why you be so verbose?
	std::set_intersection(
				named_capture_groups.begin(),
				named_capture_groups.end(),
				other_set.begin(),
				other_set.end(),
				std::inserter(intersection, intersection.begin()));

	return intersection.size() != 0;
}

pcre2_match_data *ShaderRegexScratch::match_data(pcre2_code *pattern)
{
	uint32_t captures;
	pcre2_pattern_info(pattern, PCRE2_INFO_CAPTURECOUNT, &captures);
	if (!data || pcre2_get_ovector_count(data.get()) <= captures)
		data.reset(pcre2_match_data_create(captures + 1, nullptr));
	return data.get();
}

bool ShaderRegexPattern::matches(const std::string &text, ShaderRegexScratch &scratch, bool partial) const
{
	auto data = scratch.match_data(regex);
	if (!data)
		return false;
	auto input = reinterpret_cast<PCRE2_SPTR>(text.data());
	const auto options = partial ? PCRE2_PARTIAL_SOFT : 0;
	int rc = pcre2_match(regex, input, text.size(), 0, options, data, nullptr);
	if (rc == PCRE2_ERROR_JIT_STACKLIMIT)
		rc = pcre2_match(regex, input, text.size(), 0, options | PCRE2_NO_JIT, data, nullptr);
	if (partial && rc == PCRE2_ERROR_PARTIAL)
		return true;
	if (rc < 0 && rc != PCRE2_ERROR_NOMATCH)
		log_pcre2_error_nonl(rc, "  WARNING: regex match error");
	return rc >= 0;
}

static void replacement_search_and_replace(std::string &str, const std::string *search, const std::string *replace)
{
	size_t pos;

	for (pos = str.find(*search); pos != std::string::npos; pos = str.find(*search, pos + 1)) {
		if (pos > 0 && (str[pos-1] == '$' || str[pos-1] == '\\'))
			continue;

		str.replace(pos, search->length(), *replace);
	}
}

void substitute_shader_regex_temp(std::string &replacement, const std::string &temp, const std::string &with)
{
	std::string search_str;

	search_str = std::string("$") + temp;
	replacement_search_and_replace(replacement, &search_str, &with);

	search_str = std::string("${") + temp + std::string("}");
	replacement_search_and_replace(replacement, &search_str, &with);
}

static void substitute_temp_regs(std::string &replacement, const ShaderRegexTemps *temp_regs, unsigned dcl_temps)
{
	ShaderRegexTemps::const_iterator i;
	unsigned tmp_reg = dcl_temps;

	for (i = temp_regs->begin(); i != temp_regs->end(); i++, tmp_reg++)
		substitute_shader_regex_temp(replacement, *i, std::string("r") + std::to_string(tmp_reg));
}

bool ShaderRegexPattern::patch_with(std::string *asm_text, const std::string &replacement, ShaderRegexScratch &scratch,
		std::string *before) const
{
	auto data = scratch.match_data(regex);
	if (!data)
		return false;
	auto &output = scratch.output;
	size_t capacity = asm_text->size() + replacement.size() + 1024;
	uint32_t options = PCRE2_SUBSTITUTE_EXTENDED | PCRE2_SUBSTITUTE_OVERFLOW_LENGTH;
	for (;;) {
		if (output.size() < capacity)
			output.resize(capacity);
		PCRE2_SIZE size = output.size();
		int rc = pcre2_substitute(regex, reinterpret_cast<PCRE2_SPTR>(asm_text->data()), asm_text->size(), 0,
			options, data, nullptr, reinterpret_cast<PCRE2_SPTR>(replacement.data()), replacement.size(), output.data(), &size);
		if (rc == PCRE2_ERROR_JIT_STACKLIMIT && !(options & PCRE2_NO_JIT)) {
			options |= PCRE2_NO_JIT;
			continue;
		}
		if (rc == PCRE2_ERROR_NOMEMORY && (options & PCRE2_SUBSTITUTE_OVERFLOW_LENGTH)
				&& size != PCRE2_UNSET && size > output.size()) {
			options &= ~PCRE2_SUBSTITUTE_OVERFLOW_LENGTH;
			capacity = size;
			continue;
		}
		if (rc < 0)
			log_pcre2_error_nonl(rc, "  WARNING: regex replace error");
		if (rc > 0) {
			if (before)
				before->swap(*asm_text);
			asm_text->assign(reinterpret_cast<const char*>(output.data()), size);
		}
		return rc > 0;
	}
}

bool parse_spirv_declaration(const std::string &line, int ini_params_reg, SpirvDeclaration *declaration)
{
	unsigned reg;
	int len = 0;

	static constexpr std::pair<const char *, SpirvDeclarationKind> resources[] = {
		{"dcl_resource_buffer (float,float,float,float) t%u%n", SpirvDeclarationKind::FLOAT_BUFFER},
		{"dcl_resource_texture2d (float,float,float,float) t%u%n", SpirvDeclarationKind::TEXTURE2D},
		{"dcl_resource_texture2darray (float,float,float,float) t%u%n", SpirvDeclarationKind::TEXTURE2DARRAY},
		{"dcl_resource_texturecube (float,float,float,float) t%u%n", SpirvDeclarationKind::TEXTURECUBE},
	};
	for (const auto &[format, kind] : resources) {
		if (sscanf_s(line.c_str(), format, &reg, &len) == 1 && (size_t)len == line.size() &&
		    reg < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
			*declaration = { kind, reg };
			return true;
		}
	}
	len = 0;
	if (sscanf_s(line.c_str(), "dcl_resource_texture1d (float,float,float,float) t%u%n", &reg, &len) == 1
	    && (size_t)len == line.size() && reg < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT && (int)reg == ini_params_reg) {
		*declaration = { SpirvDeclarationKind::INI_PARAMS, reg };
		return true;
	}
	len = 0;
	if (sscanf_s(line.c_str(), "dcl_sampler s%u, mode_default%n", &reg, &len) == 1
	    && (size_t)len == line.size() && reg < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) {
		*declaration = { SpirvDeclarationKind::SAMPLER, reg };
		return true;
	}
	return false;
}

bool parse_dxil_declaration(const std::string &line, DxilDeclaration *declaration)
{
	const char *reg_text = NULL;
	size_t reg_pos;
	declaration->uint_buffer = false;
	declaration->sampler = false;
	if (!_strnicmp(line.c_str(), "dcl_sampler ", 12)) {
		unsigned reg;
		int len = 0;
		const char *text = line.c_str() + 12;
		if (sscanf_s(text, "s%u, mode_default%n", &reg, &len) != 1 || (size_t)len != strlen(text) || reg >= 16)
			return false;
		declaration->reg = reg;
		declaration->dimension = 0;
		declaration->uav = false;
		declaration->sampler = true;
		return true;
	}
	if (!_strnicmp(line.c_str(), "dcl_uav_raw ", 12)) {
		unsigned reg;
		int len = 0;
		const char *text = line.c_str() + 12;
		if (sscanf_s(text, "u%u%n", &reg, &len) != 1 || (size_t)len != strlen(text) || reg >= 64)
			return false;
		declaration->reg = reg;
		declaration->dimension = D3D11_UAV_DIMENSION_BUFFER;
		declaration->uav = true;
		return true;
	}
	declaration->uav = false;
	unsigned reg;
	int len = 0;

	static constexpr struct {
		const char *prefix;
		D3D_SRV_DIMENSION dimension;
		bool uint_buffer;
	} resources[] = {
		{ "texture1d ", D3D_SRV_DIMENSION_TEXTURE1D, false },
		{ "texture2d ", D3D_SRV_DIMENSION_TEXTURE2D, false },
		{ "texture2darray ", D3D_SRV_DIMENSION_TEXTURE2DARRAY, false },
		{ "buffer<float> ", D3D_SRV_DIMENSION_BUFFER, false },
		{ "buffer<uint> ", D3D_SRV_DIMENSION_BUFFER, true },
	};
	for (const auto &resource : resources) {
		const size_t length = strlen(resource.prefix);
		if (!_strnicmp(line.c_str(), resource.prefix, length)) {
			declaration->dimension = resource.dimension;
			declaration->uint_buffer = resource.uint_buffer;
			reg_text = line.c_str() + length;
			break;
		}
	}
	if (!reg_text) {
		if (!_strnicmp(line.c_str(), "dcl_resource_texture1d ", 23))
			declaration->dimension = D3D_SRV_DIMENSION_TEXTURE1D;
		else if (!_strnicmp(line.c_str(), "dcl_resource_texture2d ", 23))
			declaration->dimension = D3D_SRV_DIMENSION_TEXTURE2D;
		else
			return false;
		reg_pos = line.rfind(" t");
		if (reg_pos == std::string::npos)
			return false;
		reg_text = line.c_str() + reg_pos + 1;
	}

	if (sscanf_s(reg_text, "t%u%n", &reg, &len) != 1 || (size_t)len != strlen(reg_text) || reg >= 128)
		return false;
	declaration->reg = reg;
	return true;
}

// Earlier regex groups can add their own lookups. Keep ordinals tied to the game's instructions.
static std::vector<std::string> texture_instructions(std::string_view text)
{
	std::vector<std::string> samples;
	for (auto pos = text.find("sample"); pos != text.npos; pos = text.find("sample", pos)) {
		const auto end = text.find('\n', pos);
		if (end == text.npos)
			break;
		const auto line = text.substr(pos, end + 1 - pos);
		auto suffix = line.substr(6);
		if (suffix.starts_with("_b") || suffix.starts_with("_l") || suffix.starts_with("_d"))
			suffix.remove_prefix(2);
		if (suffix.starts_with("_indexable(") || suffix.starts_with("_aoffimmi_indexable("))
			samples.emplace_back(line);
		pos = end + 1;
	}
	return samples;
}

static bool patch_sample(std::string &text, const ShaderRegexPattern &pattern, const std::string &replacement,
		ShaderRegexScratch &scratch, std::span<const std::string> samples, const PixelMapPatch &patch)
{
	auto index = patch.sample_index;
	if (patch.kind == PixelMapPatch::Kind::Sample) {
		unsigned ordinal = 0;
		for (index = 0; index < samples.size(); ++index)
			if (samples[index].contains("(texture2d)") &&
			    (!patch.bias_only || samples[index].starts_with("sample_b_")) && ordinal++ == patch.sample_index)
				break;
	}
	if (index >= samples.size())
		return false;
	const auto &original = samples[index];
	auto occurrence = std::ranges::count(samples.first(index), original);
	auto pos = text.find(original);
	while (pos != text.npos && occurrence-- > 0)
		pos = text.find(original, pos + original.size());
	if (pos == text.npos)
		return false;
	auto instruction = original;
	if (!pattern.patch_with(&instruction, replacement, scratch))
		return false;
	text.replace(pos, original.size(), instruction);
	return true;
}

void ShaderRegexGroup::apply_regex_patterns(std::string *asm_text, bool *match, bool *patch, ShaderRegexScratch &scratch, UINT texcoord,
		std::span<const std::string> samples, uint64_t *sample_source_out) const
{
	ShaderRegexPatterns::const_iterator i;
	const ShaderRegexPattern *pattern;
	unsigned dcl_temps = 0;

	// Match defaults to true so that if there are no patterns we can still
	// apply the command list. Patch defaults to false because we don't
	// want to waste time re-assembling the shader if we didn't change it.
	*match = true;
	*patch = false;
	const bool automatic_uv = pixel_map && pixel_map->automatic_uv();
	if (automatic_uv) {
		const auto uv = " v" + std::to_string(texcoord) + ".xy";
		if (texcoord == UINT_MAX || (!asm_text->contains("\ndcl_input_ps linear" + uv) &&
		    !asm_text->contains("\ndcl_input_ps linear sample" + uv) &&
		    !asm_text->contains("\ndcl_input_ps linear centroid" + uv))) {
			*match = false;
			return;
		}
	}

	std::string original;
	const bool multiple = patterns.size() > 1 && std::ranges::any_of(patterns, [](const auto &entry) {
		return entry.second.do_replace;
	});
	if (multiple)
		original = *asm_text;
	auto *before = sample_source_out && !multiple ? &original : nullptr;
	if (!temp_regs.empty())
		dcl_temps = get_dcl_temps(asm_text);

	for (i = patterns.begin(); i != patterns.end(); i++) {
		pattern = &i->second;

		if (!pattern->do_replace) {
			*match = pattern->matches(*asm_text, scratch);
		} else if (temp_regs.empty()) {
			*match = *patch = pattern->patch_with(asm_text, pattern->replace, scratch, before);
		} else {
			auto replacement = pattern->replace;
			substitute_temp_regs(replacement, &temp_regs, dcl_temps);
			if (automatic_uv)
				substitute_shader_regex_temp(replacement, "texcoord", "v" + std::to_string(texcoord));
			*match = *patch = pixel_map && pixel_map->targets_sample()
				? patch_sample(*asm_text, *pattern, replacement, scratch, samples, *pixel_map)
				: pattern->patch_with(asm_text, replacement, scratch, before);
		}

		if (!*match) {
			if (multiple)
				asm_text->swap(original);
			*patch = false;
			return;
		}
	}

	// Compare this rule's actual edit before declaration insertion shifts the instruction offsets.
	if (*patch && sample_source_out)
		*sample_source_out = ShaderPatchInference::observe_sample(original, *asm_text, *this, dcl_temps);

	if (*patch && pixel_map && pixel_map->blend) {
		// DXBC outputs are write-only. Retain all partial writes until the final export.
		size_t body;
		find_dcl_end(asm_text, &body);
		for (int slot : {static_cast<int>(pixel_map->target), pixel_map->bloom_target}) {
			if (slot < 0)
				continue;
			const auto reg = temp_regs.find(slot == pixel_map->bloom_target ? "bloom_base" : "base");
			const auto base = "r" + std::to_string(dcl_temps + std::distance(temp_regs.begin(), reg));
			const auto output = " o" + std::to_string(slot) + ".";
			auto pos = asm_text->rfind(output);
			while ((pos = asm_text->rfind(output, pos - 1)) != std::string::npos && pos > body)
				asm_text->replace(pos + 1, 2, base);
		}
	}

	// Only update dcl_temps if we are patching:
	if (*patch && !temp_regs.empty())
		*patch = update_dcl_temps(asm_text, dcl_temps + temp_regs.size());

	// But we can update declarations even if we aren't doing a regex
	// replace in some cases, so long as the patterns all matched (e.g.
	// globally disable the driver stereo cb):
	if (!declarations.empty())
		*patch = insert_declarations(asm_text, &declarations) || *patch;
}

// ShaderCache end Regex
void ShaderRegexGroup::link_command_lists_and_filter_index(UINT64 shader_hash)
{
	ShaderOverride *shader_override = NULL;
	CommandList::Commands::reverse_iterator i;

	// Only link the command lists if we have something in ours to link in,
	// because this will create ShaderOverride sections for shaders that
	// don't already have one, adding more work in the draw calls.

	if (!has_callbacks())
		return;

	LogDebug("ShaderRegex: %016I64x callback [%S]\n", shader_hash, ini_section.c_str());
	shader_override = &G->mShaderOverrideMap[shader_hash];
	shader_override->draw_checks.reset();
	G->shader_override_generation++;

	// Initialise the ShaderOverride's command lists if they aren't already:
	if (shader_override->command_list.ini_section.empty()) {
		const auto match_section = command_list.ini_section + L".Match";
		shader_override->command_list.ini_section = match_section;
		shader_override->post_command_list.ini_section = match_section;
		shader_override->post_command_list.post = true;
	}

	// Set the filter index for partner filtering:
	if (shader_override->filter_index == FLT_MAX)
		shader_override->filter_index = filter_index;
	if (!fingerprint && shader_override->shader_regex_filter == FLT_MAX)
		shader_override->shader_regex_filter = filter_index;

	// If we have previously linked a command list (on any matched shader)
	// we will reuse the link command here, after checking that this
	// matched shader has not already been linked. Avoids the command lists
	// growing endlessly and eventually killing performance.
	if (link) {
		for (i = shader_override->command_list.commands.rbegin();
		         i != shader_override->command_list.commands.rend(); i++) {
			if (*i == link)
				return;
		}
		shader_override->command_list.AppendLink(link);
		if (post_link) {
			shader_override->post_command_list.AppendLink(post_link);
		}
		return;
	} else if (post_link) {
		for (i = shader_override->post_command_list.commands.rbegin();
		         i != shader_override->post_command_list.commands.rend(); i++) {
			if (*i == post_link)
				return;
		}
		shader_override->post_command_list.AppendLink(post_link);
		return;
	}

	// This is the first shader this pattern has matched. Create a new
	// RunLinkedCommandList command and link it up:
	const auto ini_line = L"[" + command_list.ini_section + L".Match] run = linked command list";
	using Source = RunLinkedCommandList::Source;
	const auto source = fingerprint ? Source::FingerprintRegex : Source::ShaderRegex;

	if (!command_list.noop()) {
		link = std::make_shared<RunLinkedCommandList>(&command_list, source);
		link->ini_line = ini_line;
		shader_override->command_list.AppendLink(link);
	}

	if (!post_command_list.noop()) {
		post_link = std::make_shared<RunLinkedCommandList>(&post_command_list, source);
		post_link->ini_line = ini_line;
		shader_override->post_command_list.AppendLink(post_link);
	}
}

bool ShaderRegexGroup::dx12_matches(const Dx12ShaderInfo *shader) const
{
	UINT i;

	// Nothing is known about a shader that could not be read
	if (!shader->reflected)
		return false;
	if ((shader->srv[0] & dx12_srv[0]) != dx12_srv[0] || (shader->srv[1] & dx12_srv[1]) != dx12_srv[1]
	    || (shader->cbv & dx12_cbv) != dx12_cbv || (shader->uav & dx12_uav) != dx12_uav)
		return false;
	if (!dx12_targets.matches_uint(shader->targets))
		return false;
	for (i = 0; i < ARRAYSIZE(dx12_cb_bytes) && i < DX12_CB_SIZES; i++) {
		if (!dx12_cb_bytes[i].matches_uint(shader->cb_bytes[i]))
			return false;
	}
	return true;
}

bool ShaderRegexGroup::has_callbacks()
{
	return filter_index != FLT_MAX || !command_list.noop() || !post_command_list.noop();
}

// ShaderCache begin Inference
ShaderRegexGroup::Inference ShaderRegexGroup::infer_patch() const
{
	if (shader_models.size() == 1 && shader_models.contains("vs_5_0") && patterns.size() == 1) {
		const auto &pattern = patterns.begin()->second;
		if (pattern.do_replace && pattern.mentions_dot_transform)
			return TransformVertex;
		if (pattern.do_replace && pattern.mentions_translation)
			return TranslateVertex;
		if (pattern.do_replace && pattern.mentions_matrix_product)
			return MatrixProduct;
	}
	if (!shader_models.contains("ps_5_0"))
		return NoInference;
	if (patterns.size() == 1) {
		const auto &pattern = patterns.begin()->second;
		const bool conditional = pattern.mentions_discard && !pattern.mentions_sample &&
			pattern.replace.contains(R"(\nif_)") && !pattern.replace.contains(R"(else\n)");
		if (pattern.do_replace && (conditional || pattern.mentions_dither) &&
		    std::ranges::contains(spirv_declarations, SpirvDeclarationKind::INI_PARAMS, &SpirvDeclaration::kind) &&
		    std::ranges::all_of(spirv_declarations, [](auto resource) {
			    return resource.kind == SpirvDeclarationKind::TEXTURE2D || resource.kind == SpirvDeclarationKind::INI_PARAMS;
		    }))
			return GuardInstruction;
	}
	if (patterns.size() == 1 && patterns.begin()->second.do_replace && patterns.begin()->second.mentions_sample &&
	    std::ranges::count(spirv_declarations, SpirvDeclarationKind::TEXTURE2D, &SpirvDeclaration::kind) >= 2 &&
	    spirv_declarations.size() > 2 && patterns.begin()->second.replace.contains("resinfo_indexable(texture2d)") &&
	    patterns.begin()->second.replace.contains(R"(else\n)"))
		return SelectSamples;
	if (patterns.size() == 1 && patterns.begin()->second.do_replace && patterns.begin()->second.mentions_temps &&
	    patterns.begin()->second.replace.contains("discard_") &&
	    std::ranges::all_of(spirv_declarations, [](auto resource) {
		    return resource.srv() || resource.kind == SpirvDeclarationKind::INI_PARAMS;
	    }))
		return InsertAfterDeclarations;
	if ((spirv_declarations.size() == 1 || (spirv_declarations.size() == 2 && spirv_declarations[0].reg != spirv_declarations[1].reg)) &&
	    std::ranges::all_of(spirv_declarations, [](auto d) { return d.kind == SpirvDeclarationKind::TEXTURE2D; }) &&
	    std::ranges::any_of(patterns, [](const auto &p) {
		    const auto &body = p.second.replace;
		    return p.second.do_replace && body.contains("resinfo_indexable(texture2d)") &&
		           body.contains("if_nz ") && body.contains(R"(else\n)") && body.contains(R"(endif\n)");
	    }))
		return SelectTexture;
	if (patterns.size() == 1 && patterns.begin()->second.do_replace && patterns.begin()->second.mentions_sample &&
	    !patterns.begin()->second.replace.contains("discard_nz ") && !patterns.begin()->second.replace.contains("discard_z ") &&
	    std::ranges::all_of(spirv_declarations, [](auto resource) {
		    return resource.kind == SpirvDeclarationKind::INI_PARAMS || resource.kind == SpirvDeclarationKind::TEXTURE2D ||
		           resource.kind == SpirvDeclarationKind::FLOAT_BUFFER;
	    }))
		return UpdateSample;
	if (patterns.size() == 1 && spirv_declarations.size() == 1 && spirv_declarations.front().kind == SpirvDeclarationKind::INI_PARAMS) {
		const auto &pattern = patterns.begin()->second;
		const auto &body = pattern.replace;
		const bool alternate = body.contains(R"(else\n)");
		if (pattern.do_replace && pattern.mentions_discard_offset && alternate && body.contains(R"(\nif_)"))
			return GuardInstruction;
		if (pattern.do_replace && pattern.guards_buffer_limits() && body.contains(R"(\nif_)"))
			return GuardInstruction;
		if (pattern.do_replace && body.ends_with(R"(endif\n)") && body.contains(R"(\nif_)") &&
		    (alternate ? pattern.mentions_limit : pattern.mentions_discard || pattern.mentions_limit))
			return GuardInstruction;
	}
	if (patterns.size() == 1 && patterns.begin()->second.do_replace) {
		const auto &pattern = patterns.begin()->second;
		if (pattern.mentions_transform)
			return TransformNormal;
		if (spirv_declarations.empty() && pattern.replace.contains("iadd ") &&
		    pattern.replace.contains("mul ") && pattern.replace.contains("mad "))
			return InitializeNormal;
		if (pattern.mentions_normalization)
			return NormalizeVector;
	}
	return NoInference;
}

bool ShaderRegexPattern::guards_buffer_limits() const
{
	return mentions_limit && !mentions_discard && !replace.contains(R"(else\n)") && replace.contains(R"(\nmov )");
}

bool ShaderRegexGroup::needs_guard_source() const
{
	if (inference != GuardInstruction)
		return false;
	const auto &pattern = patterns.begin()->second;
	return pattern.mentions_limit && !pattern.replace.contains(R"(\nmov )") &&
		(!pattern.mentions_discard || pattern.replace.contains(R"(else\n)"));
}

bool ShaderRegexGroup::inference_matches(const std::string &header, ShaderRegexScratch &scratch) const
{
	if (inference == MatrixProduct)
		return !vertex_sources.empty() && patterns.begin()->second.matches(header + "mul r", scratch, true);
	if (inference == TransformVertex)
		return header.contains("dcl_constantbuffer ") && patterns.begin()->second.matches(header + "dp4 r", scratch, true);
	if (inference == TranslateVertex)
		return header.contains("dcl_constantbuffer ") && patterns.begin()->second.matches(header + "add r", scratch, true);
	if (inference == NormalizeVector)
		return header.contains("dcl_constantbuffer ") && patterns.begin()->second.matches(header + "dp3 r", scratch, true);
	if (inference == InitializeNormal)
		return header.contains("dcl_constantbuffer ") && patterns.begin()->second.matches(header + "mov r", scratch, true);
	if (inference == TransformNormal)
		return header.contains("dcl_constantbuffer ") && patterns.begin()->second.matches(header + "mul r", scratch, true);
	if (inference == InsertAfterDeclarations)
		return patterns.begin()->second.matches(header, scratch);
	if (inference == GuardInstruction) {
		if (patterns.begin()->second.mentions_dither)
			return header.contains("dcl_constantbuffer ") && header.contains("dcl_input_ps linear ") &&
				header.contains("dcl_resource_texture2d ") && header.contains("dcl_sampler ");
		if (patterns.begin()->second.mentions_discard_offset)
			return patterns.begin()->second.matches(header + "and r0.x, r1.x, r2.x\ndiscard_nz r0.x\nmad r", scratch, true);
		if (patterns.begin()->second.guards_buffer_limits())
			return header.contains("dcl_constantbuffer ") &&
				(patterns.begin()->second.matches(header + "min r0.x, cb", scratch, true) ||
				 patterns.begin()->second.matches(header + "max r0.x, cb", scratch, true));
		const auto &pattern = patterns.begin()->second;
		const bool prior = needs_guard_source();
		if (prior && (!guard_source || guard_source == UINT64_MAX))
			return false;
		if (!prior && !pattern.replace.contains(R"(else\n)"))
			return pattern.matches(header + "discard_nz r0.x\n", scratch) ||
			       (pattern.mentions_discard && pattern.matches(header, scratch, true)) ||
			       pattern.matches(header + "ge r0.x, cb", scratch, true);
		// A lookahead may need the dependent arithmetic from the native instructions.
		return pattern.matches(header + "min r0.x, r1.x, r2.x\n", scratch, true) ||
		       pattern.matches(header + "max r0.x, r1.x, r2.x\n", scratch, true);
	}
	return header.contains("dcl_resource_texture2d ") && header.contains("dcl_sampler ");
}

// ShaderCache end Inference
bool ShaderRegexGroup::declaration_only() const
{
	return !patterns.empty() && declarations.empty() && !dx12_match &&
		std::none_of(patterns.begin(), patterns.end(), [](const auto &p) { return p.second.do_replace; });
}

ShaderRegexLinks link_shader_regex_groups(const char *shader_type, UINT64 hash, const std::string *declarations,
	const Dx12ShaderInfo *shader, std::span<const std::wstring> matches, const std::string *entry_declarations,
	std::span<const uint32_t> spirv)
{
	static uint32_t reported_hash;
	static std::unordered_set<std::wstring> reported_legacy;
	static std::mutex reported_mutex;
	std::string_view stage(shader_type);
	size_t length = stage.size();
	ShaderRegexLinks result;
	std::optional<std::array<std::string, 2>> transfer;
	ShaderRegexScratch scratch;
	std::unique_lock<std::mutex> report_guard(reported_mutex, std::defer_lock);
	if (shader && shader->dxil && G->dx12_dump_hashes)
		report_guard.lock();
	if (report_guard.owns_lock() && reported_hash != shader_regex_hash) {
		reported_hash = shader_regex_hash;
		reported_legacy.clear();
	}

	// A classifier can set a variable read by a later, unconditional group
	// during this same draw. Link both kinds in the original section order.
	for (auto &[name, group] : shader_regex_groups) {
		if (group.fingerprint && !ShaderRecords::Matches(hash, *group.fingerprint))
			continue;
		if ((group.spirv() && (!group.fingerprint || shader)) || (group.dxil() && !shader && group.patterns.empty()))
			continue;
		if (std::none_of(group.shader_models.begin(), group.shader_models.end(), [&](const std::string &model) {
			return model.size() > length && model.starts_with(stage) && model[length] == '_'; }))
			continue;
		if (report_guard.owns_lock() && !group.dxil() && !group.inference && !std::ranges::contains(matches, name) && std::any_of(group.patterns.begin(), group.patterns.end(),
			    [](const auto &pattern) { return pattern.second.do_replace; }) && reported_legacy.insert(name).second)
			if (std::ranges::none_of(shader_regex_groups, [&](const auto &item) {
				    return item.second.dxil() && item.second.projection && std::ranges::contains(item.second.projection->providers, &group);
			    }))
				Dx12DumpNote("No DXIL translation or projection for legacy Pattern/Replace in [%S].\n", name.c_str());
		if (!group.has_callbacks())
			continue;

		if ((group.dxil() && shader) || group.spirv() || group.translated || group.projection_provider) {
			if (!std::ranges::contains(matches, name))
				continue;
		} else if (group.dx12_match && !group.fingerprint) {
			if (!shader || !group.dx12_matches(shader))
				continue;
		} else if (!group.patterns.empty()) {
			const auto *text = group.fingerprint && entry_declarations ? entry_declarations : declarations;
			if (!text || text->empty() || !group.declaration_only())
				continue;
			if (!std::all_of(group.patterns.begin(), group.patterns.end(), [&](const auto &pattern) {
				const auto &rule = pattern.second;
				if (rule.matches(*text, scratch))
					return true;
				if (stage != "vs" || !rule.mentions_transform || !rule.matches(*text, scratch, true))
					return false;
				if (!transfer && (shader || !spirv.empty())) {
					auto &variants = transfer.emplace();
					auto site = shader ? VertexTransfer::from_dxil(*shader) : VertexTransfer::from_spirv(spirv);
					if (site) {
						// Temporary registers have no native identity.
						variants[0] = site->assembly(*text, 0);
						variants[1] = site->assembly(*text, 6);
					}
				}
				return transfer && !transfer->front().empty() && rule.matches(transfer->front(), scratch) &&
					rule.matches(transfer->back(), scratch);
			}))
				continue;
			result.classified = true;
		}
		group.link_command_lists_and_filter_index(hash);
		if (ShaderStats::enabled || RenderTrace::enabled())
			RenderTrace::shader({shader ? "DX12.Link" : "Vulkan.Link", G->frame_no.load(), hash, 0, 0, 0, 0, 0, 0, 0,
				name.c_str(), G->mShaderOverrideMap.at(hash).filter_index});
		result.linked = true;
	}
	return result;
}

bool unlink_shader_regex_command_lists_and_filter_index(UINT64 shader_hash)
{
	ShaderOverride *shader_override = NULL;
	CommandList::Commands::iterator i, next;
	RunLinkedCommandList *link;
	bool ret = false;

	auto shader_override_i = G->mShaderOverrideMap.find(shader_hash);
	if (shader_override_i == G->mShaderOverrideMap.end())
		return false;

	shader_override = &shader_override_i->second;
	shader_override->draw_checks.reset();

	for (i = shader_override->command_list.commands.begin(), next = i;
	    i != shader_override->command_list.commands.end(); i = next) {
		next++;
		link = dynamic_cast<RunLinkedCommandList*>(i->get());
		if (link && link->source != RunLinkedCommandList::Source::FingerprintOverride) {
			shader_override->command_list.program.reset();
			next = shader_override->command_list.commands.erase(i);
			ret = true;
		}
	}

	for (i = shader_override->post_command_list.commands.begin(), next = i;
	    i != shader_override->post_command_list.commands.end(); i = next) {
		next++;
		link = dynamic_cast<RunLinkedCommandList*>(i->get());
		if (link && link->source != RunLinkedCommandList::Source::FingerprintOverride) {
			shader_override->post_command_list.program.reset();
			next = shader_override->post_command_list.commands.erase(i);
			ret = true;
		}
	}

	shader_override->shader_regex_filter = FLT_MAX;
	if (shader_override->filter_index != shader_override->backup_filter_index) {
		shader_override->filter_index = shader_override->backup_filter_index;
		ret = true;
	}

	return ret;
}

// ShaderCache begin DX11
struct ShaderRegexCandidates {
	uint64_t configuration = 0;
	bool needs_text = false;
	bool fingerprints = false;
	bool needs_samples = false;
	bool color_shift = false;
	std::vector<ShaderRegexGroup*> groups;
};

static std::map<std::string, ShaderRegexCandidates> shader_regex_candidates;

// Blending redirects writes to oN, including samples that write directly to the output.
// Keep their original destinations until all instruction matches are complete.
static void order_dxbc_patches(auto &groups)
{
	std::ranges::stable_partition(groups, [](const ShaderRegexGroup *group) {
		return !group->pixel_map || !group->pixel_map->blend;
	});
}

struct ShaderObservation {
	enum class Kind : uint32_t { None, Guard, Sample, Vertex };
	struct Key {
		uint64_t rule, context;
		Kind kind;
		VertexSource::Key vertex;
		uint32_t version = ShaderPatchInference::observation_version;
		auto operator<=>(const Key &) const = default;
	} key;
	struct Value {
		uint64_t signature;
		VertexSource::Lanes lanes;
		unsigned index_slot;
		bool operator==(const Value &) const = default;
	} value;

	static Kind kind(const ShaderRegexGroup &group)
	{
		if (group.observes_sample())
			return Kind::Sample;
		if (group.inference == ShaderRegexGroup::MatrixProduct)
			return Kind::Vertex;
		return group.needs_guard_source() ? Kind::Guard : Kind::None;
	}

	bool valid() const
	{
		return key.version == ShaderPatchInference::observation_version && key.kind > Kind::None && key.kind <= Kind::Vertex &&
			value.lanes <= VertexSource::Lanes::IndexedZ && value.index_slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
	}
};
static_assert(std::has_unique_object_representations_v<ShaderObservation>);

using Evidence = std::map<ShaderObservation::Key, ShaderObservation::Value>;
static Evidence accumulated;
static std::wstring evidence_profile;
static std::mutex evidence_mutex;

static ShaderCache::File evidence_file()
{
	return {G->SHADER_CACHE_PATH, ShaderCache::Kind::Evidence,
		{0, ShaderCache::fxc_identity(), ShaderPatchInference::observation_version, 0, 0, sizeof(ShaderObservation)}};
}

static void merge_observations(std::span<const ShaderObservation> observations)
{
	for (const auto &[key, value] : observations) {
		if (!value.signature)
			continue;
		auto [found, added] = accumulated.emplace(key, value);
		if (!added && found->second != value)
			found->second = {UINT64_MAX, VertexSource::Lanes::Conflict, 0};
	}
}

static std::vector<ShaderObservation> read_evidence(ShaderCache::File &file)
{
	std::vector<BYTE> bytes;
	std::vector<uint32_t> groups;
	if (!file.load(bytes, groups, 0) || bytes.empty() || bytes.size() % sizeof(ShaderObservation))
		return {};
	std::vector<ShaderObservation> records(bytes.size() / sizeof(ShaderObservation));
	memcpy(records.data(), bytes.data(), bytes.size());
	if (!std::ranges::all_of(records, &ShaderObservation::valid))
		return {};
	return records;
}

static void publish_evidence(std::span<const ShaderObservation> observations)
{
	if (observations.empty())
		return;
	std::lock_guard lock(evidence_mutex);
	merge_observations(observations);
	auto file = evidence_file();
	const auto mutex = CreateMutexW(nullptr, FALSE, L"Local\\XXMI.ShaderObservations");
	if (!mutex)
		return;
	const auto wait = WaitForSingleObject(mutex, INFINITE);
	if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
		CloseHandle(mutex);
		return;
	}
	const auto release = [](HANDLE handle) { ReleaseMutex(handle); CloseHandle(handle); };
	std::unique_ptr<void, decltype(release)> guard(mutex, release);
	auto stored = read_evidence(file);
	merge_observations(stored);
	std::vector<ShaderObservation> snapshot;
	snapshot.reserve(accumulated.size());
	for (const auto &[key, value] : accumulated)
		snapshot.push_back({key, value});
	const auto bytes = snapshot.size() * sizeof(ShaderObservation);
	if (bytes && (stored.size() != snapshot.size() || memcmp(stored.data(), snapshot.data(), bytes)))
		file.save({reinterpret_cast<const BYTE*>(snapshot.data()), bytes}, {});
}

void index_shader_regex_groups(uint32_t settings)
{
	shader_regex_candidates.clear();
	for (auto &[name, group] : shader_regex_groups) {
		if (name.starts_with(L"ShaderRegex\\"))
			LogInfoW(L"ShaderRegex: [%ls] source %ls\n", name.c_str(), GetIniSectionSource(name.c_str()).c_str());
		group.observation_context = 0;
		group.sample_source = group.guard_source = 0;
		group.vertex_sources.clear();
		const bool dxbc = !group.spirv() && (!group.dxil() || !group.patterns.empty());
		const bool needs_access = (group.dxil() && group.projection) || group.translated || group.inference ||
			(dxbc && (group.pixel_map || (!group.dxil() && group.declaration_only())));
		for (const auto &model : group.shader_models) {
			if (needs_access) {
				if (model.starts_with("vs_"))
					G->pending_dxil_access_stages |= 1u << DX12_STAGE_VS;
				if (model.starts_with("ps_"))
					G->pending_dxil_access_stages |= 1u << DX12_STAGE_PS;
			}
			if (!dxbc)
				continue;
			auto &candidates = shader_regex_candidates[model];
			candidates.needs_text |= !group.patterns.empty();
			candidates.fingerprints |= !!group.fingerprint;
			candidates.needs_samples |= group.pixel_map && group.pixel_map->kind == PixelMapPatch::Kind::Sample;
			candidates.color_shift |= group.pixel_map && group.pixel_map->kind == PixelMapPatch::Kind::ColorShift;
			candidates.groups.push_back(&group);
		}
	}
	for (auto &[model, candidates] : shader_regex_candidates) {
		if (candidates.needs_samples)
			order_dxbc_patches(candidates.groups);
		candidates.configuration = fnv_64_buf(model.c_str(), model.size() + 1, settings);
		auto prefix = candidates.configuration;
		for (auto *group : candidates.groups) {
			const auto &name = group->ini_section;
			uint64_t key = fnv_64_buf(name.c_str(), (name.size() + 1) * sizeof(wchar_t), group->dx11_hash);
			if (ShaderObservation::kind(*group) != ShaderObservation::Kind::None) {
				// A rule sees the edits of preceding groups in each of its shader models.
				auto &context = group->observation_context;
				context = fnv_64_buf(&prefix, sizeof(prefix), context);
				key = fnv_64_buf(&ShaderPatchInference::observation_version, sizeof(ShaderPatchInference::observation_version), key);
			}
			for (const auto &temp : group->temp_regs)
				key = fnv_64_buf(temp.c_str(), temp.size() + 1, key);
			if (ShaderObservation::kind(*group) != ShaderObservation::Kind::None)
				group->observation_context = fnv_64_buf(&key, sizeof(key), group->observation_context);
			candidates.configuration = fnv_64_buf(&key, sizeof(key), candidates.configuration);
			if (!group->declarations.empty() || std::ranges::any_of(group->patterns, [](const auto &p) { return p.second.do_replace; }))
				prefix = fnv_64_buf(&key, sizeof(key), prefix);
		}
	}

	ShaderStats::evidence_revision = 0;
	if (!G->CACHE_SHADERS || !G->SHADER_CACHE_PATH[0] || !ShaderCache::fxc_identity())
		return;
	std::lock_guard lock(evidence_mutex);
	auto file = evidence_file();
	if (evidence_profile != file.filename()) {
		evidence_profile = file.filename();
		accumulated.clear();
	}
	merge_observations(read_evidence(file));
	uint64_t revision = 0;
	for (const auto &[key, value] : accumulated) {
		revision = fnv_64_buf(&key, sizeof(key), revision);
		revision = fnv_64_buf(&value, sizeof(value), revision);
	}
	ShaderStats::evidence_revision = revision;
	for (auto &group : shader_regex_groups | std::views::values) {
		const auto kind = ShaderObservation::kind(group);
		if (kind == ShaderObservation::Kind::None)
			continue;
		ShaderObservation::Key prefix{group.dx11_hash, group.observation_context, kind};
		for (auto it = accumulated.lower_bound(prefix); it != accumulated.end(); ++it) {
			const auto &[key, value] = *it;
			if (key.rule != prefix.rule || key.context != prefix.context || key.kind != kind)
				break;
			if (kind == ShaderObservation::Kind::Vertex)
				group.vertex_sources.push_back({key.vertex, value.lanes, value.index_slot});
			else if (kind == ShaderObservation::Kind::Sample)
				group.sample_source = value.signature;
			else
				group.guard_source = value.signature;
			const ShaderObservation observation{key, value};
			group.text_hash = crc32c_hw(group.text_hash, &observation, sizeof(observation));
			shader_regex_hash = crc32c_hw(shader_regex_hash, &observation, sizeof(observation));
		}
	}
}

static const ShaderRegexCandidates &candidates_for(const std::string &model)
{
	static const ShaderRegexCandidates empty;
	auto it = shader_regex_candidates.find(model);
	return it == shader_regex_candidates.end() ? empty : it->second;
}

static ShaderCache::File shader_regex_file(UINT64 hash, const wchar_t *type, const void *data, size_t size,
		const ShaderRegexCandidates &candidates)
{
	UINT64 source = G->shader_hash_type == ShaderHashType::FNV ? hash : fnv_64_buf(data, size);
	auto configuration = candidates.configuration;
	if (candidates.fingerprints)
		for (auto group : candidates.groups)
			if (group->fingerprint) {
				const bool matched = ShaderRecords::Matches(hash, *group->fingerprint);
				configuration = fnv_64_buf(&matched, sizeof(matched), configuration);
			}
	return {G->SHADER_CACHE_PATH, ShaderCache::Kind::DX11,
		{source, ShaderCache::fxc_identity(), configuration, hash, uint32_t(*type), uint32_t(size)}};
}

static bool load_shader_regex_cache(UINT64 hash, const wchar_t *type, ID3DBlob *original, ShaderRegexResult *result)
{
	// The cached bytecode lacks the assembly comments needed by export_fixed.
	if (!G->CACHE_SHADERS || G->EXPORT_FIXED || !G->SHADER_CACHE_PATH[0] || !original || !ShaderCache::fxc_identity())
		return false;
	if (!get_shader_model_from_bytecode(original->GetBufferPointer(), original->GetBufferSize(), &result->model))
		return false;
	const auto &candidates = candidates_for(result->model);
	auto file = shader_regex_file(hash, type, original->GetBufferPointer(), original->GetBufferSize(), candidates);
	RenderTrace::Span cache_read("DX11.ShaderCache", hash);
	cache_read.result = "miss";
	if (!file.load(result->patched_bytecode, result->match_ids, candidates.groups.size()))
		return false;
	result->patched = !result->patched_bytecode.empty();
	result->regex_hash = shader_regex_hash;
	result->shader_type = type;
	result->tagline = L"//";
	std::vector<ShaderObservation> observations;
	if (result->patched) {
		// A signature parser change only invalidates results that were assembled.
		auto &code = result->patched_bytecode;
		const auto revision = ShaderCache::Compatibility::Assembly;
		if (code.size() <= sizeof(revision) || memcmp(code.data() + code.size() - sizeof(revision), &revision, sizeof(revision))) {
			ShaderStats::assembly_mismatch.add();
			return false;
		}
		code.resize(code.size() - sizeof(revision));
		const auto count = std::ranges::count_if(result->match_ids, [&](auto id) {
			return ShaderObservation::kind(*candidates.groups[id]) != ShaderObservation::Kind::None;
		});
		const auto bytes = count * sizeof(ShaderObservation);
		if (code.size() <= bytes)
			return false;
		if (bytes) {
			observations.resize(count);
			memcpy(observations.data(), code.data() + code.size() - bytes, bytes);
			code.resize(code.size() - bytes);
			auto next = observations.begin();
			for (auto id : result->match_ids) {
				auto &group = *candidates.groups[id];
				const auto kind = ShaderObservation::kind(group);
				if (kind == ShaderObservation::Kind::None)
					continue;
				const auto &record = *next++;
				if (!record.valid() || record.key.kind != kind || record.key.rule != group.dx11_hash ||
				    record.key.context != group.observation_context)
					return false;
			}
		}
		std::string model;
		if (result->match_ids.empty() || !get_shader_model_from_bytecode(result->patched_bytecode.data(),
				result->patched_bytecode.size(), &model) || model[0] != *type)
			return false;
		for (uint32_t id : result->match_ids)
			result->tagline += L"[" + candidates.groups[id]->ini_section + L"]";
	}
	publish_evidence(observations);
	cache_read.result = "hit";
	ShaderStats::disk_hits.add();
	return true;
}

static void export_shader_regex(UINT64 hash, const wchar_t *type, const std::string *text, const std::wstring *tagline)
{
	if (!G->EXPORT_FIXED || !G->SHADER_CACHE_PATH[0])
		return;
	wchar_t name[48];
	swprintf_s(name, L"\\%016llx-%ls_regex.txt", hash, type);
	auto path = long_path_for_open(std::wstring(G->SHADER_CACHE_PATH) + name);
	if (!text) {
		DeleteFileW(path.c_str());
		return;
	}
	FILE *file;
	wfopen_ensuring_access(&file, path.c_str(), L"wb");
	if (file) {
		fprintf_s(file, "%S\n", tagline->c_str());
		if (!G->strict_shader_cache)
			fputs(shader_assembly_header().c_str(), file);
		fwrite(text->data(), 1, text->size(), file);
		fclose(file);
	}
}

bool get_shader_model_from_bytecode(const void* data, size_t size, std::string* out_model)
{
	if (!data || size < 32 || !out_model)
		return false;

	const uint8_t* buffer = static_cast<const uint8_t*>(data);

	// Validate DXBC header
	if (memcmp(buffer, "DXBC", 4) != 0)
		return false;

	const uint8_t* ptr = buffer + 4 + 16; // Skip FOURCC + hash

	// Read header fields
	if (ptr + 12 > buffer + size)
		return false;

	uint32_t one, totalSize, numChunks;
	memcpy(&one, ptr, 4); ptr += 4;
	memcpy(&totalSize, ptr, 4); ptr += 4;
	memcpy(&numChunks, ptr, 4); ptr += 4;

	if (numChunks == 0)
		return false;

	// Validate chunk table bounds
	if (ptr + numChunks * sizeof(uint32_t) > buffer + size)
		return false;

	const uint32_t* chunkOffsets = reinterpret_cast<const uint32_t*>(ptr);

	// Iterate chunks backwards (same as disassembler)
	for (int32_t i = (int32_t)numChunks - 1; i >= 0; --i)
	{
		uint32_t offset = chunkOffsets[i];

		if (offset + 12 > size)
			continue;

		const uint8_t* chunk = buffer + offset;

		// Look for shader code chunk
		if (memcmp(chunk, "SHEX", 4) != 0 && memcmp(chunk, "SHDR", 4) != 0)
			continue;

		// Version token is at +8
		uint32_t versionToken;
		memcpy(&versionToken, chunk + 8, 4);

		uint32_t type = (versionToken >> 16) & 0xFFFF;
		uint32_t major = (versionToken >> 4) & 0xF;
		uint32_t minor = (versionToken >> 0) & 0xF;

		const char* prefix = "xx";
		switch (type)
		{
			case 0: prefix = "ps"; break;
			case 1: prefix = "vs"; break;
			case 2: prefix = "gs"; break;
			case 3: prefix = "hs"; break;
			case 4: prefix = "ds"; break;
			case 5: prefix = "cs"; break;
		}

		char buf[16];
		snprintf(buf, sizeof(buf), "%s_%u_%u", prefix, major, minor);

		*out_model = buf;
		return true;
	}

	return false;
}

std::string disassemble_shader_regex(const void *data, size_t size)
{
	return BinaryToAsmText(data, size, G->patch_cb_offsets, G->disassemble_undecipherable_custom_data,
			0, true, G->strict_shader_cache);
}

bool PixelMapPatch::supports_outputs(const void *bytecode, size_t size, bool dxil) const
{
	// DXIL matches the primary RGB stores by type. DXBC declarations only give the write mask.
	if (kind != Kind::Emission || (dxil && bloom_target < 0))
		return true;
	std::vector<Dx12SignatureElement> outputs;
	if (!Dx12ReadSignature(bytecode, size, true, &outputs))
		return false;
	auto float4_target = [&](UINT index) {
		return std::ranges::any_of(outputs, [index](const auto &output) {
			return output.index == index && !_stricmp(output.name, "SV_Target") &&
				output.component_type == D3D_REGISTER_COMPONENT_FLOAT32 && output.mask == 0xf;
		});
	};
	return (dxil || float4_target(target)) && (bloom_target < 0 || float4_target(bloom_target));
}

static UINT material_texcoord(std::span<const BYTE> bytecode)
{
	std::vector<Dx12SignatureElement> inputs;
	if (!Dx12ReadSignature(bytecode.data(), bytecode.size(), false, &inputs))
		return UINT_MAX;
	return Dx12TexcoordRegister(inputs, 0);
}

bool PatchMaterialDxbc(const Dx12ShaderInfo &shader, std::vector<const ShaderRegexGroup*> &groups, std::vector<BYTE> &bytecode)
{
	std::lock_guard guard(shader_regex_analysis_lock);
	try {
		auto text = disassemble_shader_regex(shader.bytecode, shader.size);
		ShaderRegexScratch scratch;
		const auto texcoord = material_texcoord({static_cast<const BYTE*>(shader.bytecode), shader.size});
		const auto samples = std::ranges::any_of(groups, [](const auto *g) {
			return g->pixel_map && g->pixel_map->targets_sample();
		}) ? texture_instructions(text) : std::vector<std::string>{};
		order_dxbc_patches(groups);
		std::erase_if(groups, [&](const ShaderRegexGroup *group) {
			bool matched, patched;
			group->apply_regex_patterns(&text, &matched, &patched, scratch, texcoord, samples);
			return !matched || !patched;
		});
		if (groups.empty())
			return true;
		std::vector<char> assembly(text.begin(), text.end());
		std::vector<AssemblerParseError> errors;
		return SUCCEEDED(AssembleFluganWithSignatureParsing(&assembly, &bytecode, &errors)) && errors.empty();
	} catch (const std::exception &error) {
		LogInfo("Material: DXBC assembly failed: %s\n", error.what());
		return false;
	}
}

bool apply_shader_regex_groups(std::string *asm_text, const wchar_t *shader_type, const std::string &shader_model,
		std::span<const BYTE> bytecode, UINT64 hash, std::wstring *tagline, std::vector<uint32_t> *match_ids_out,
		std::vector<ShaderObservation> *observations)
{
	ShaderRegexScratch scratch;
	bool patched = false;
	bool match, patch;
	vector<uint32_t> match_ids;
	const auto &candidates = candidates_for(shader_model);
	const auto &groups = candidates.groups;
	std::vector<std::string> samples;
	std::bitset<2 * PixelMapPatch::sample_limit> matched_samples;
	if (candidates.needs_samples) {
		ShaderBindings bindings;
		if (get_shader_bindings_from_bytecode(bytecode.data(), bytecode.size(), &bindings))
			matched_samples = MaterialSampleMask(bindings);
	}
	if (candidates.color_shift || matched_samples.any())
		samples = texture_instructions(*asm_text);
	const auto texcoord = material_effects && shader_model.starts_with("ps_") ? material_texcoord(bytecode) : UINT_MAX;
	for (uint32_t j = 0; j < groups.size(); j++) {
		auto *group = groups[j];
		if (group->fingerprint && !ShaderRecords::Matches(hash, *group->fingerprint))
			continue;

		if (group->pixel_map && !group->pixel_map->supports_outputs(bytecode.data(), bytecode.size(), false))
			continue;
		if (group->pixel_map && group->pixel_map->kind == PixelMapPatch::Kind::Sample &&
		    !matched_samples[group->pixel_map->sample_key()])
			continue;

		// Match/patch only ShaderRegEx with Pattern.
		if (!group->patterns.empty()) {
			// Run patch.
			const auto kind = observations ? ShaderObservation::kind(*group) : ShaderObservation::Kind::None;
			ShaderObservation observation{{group->dx11_hash, group->observation_context, kind}};
			if (kind == ShaderObservation::Kind::Guard)
				observation.value.signature = ShaderPatchInference::observe_guard(*asm_text, *group);
			if (kind == ShaderObservation::Kind::Vertex) {
				if (auto observed = ShaderPatchInference::observe_vertex(*asm_text, *group, bytecode.data(), bytecode.size())) {
					observation.key.vertex = observed->key;
					observation.value = {1, observed->lanes, observed->index_slot};
				}
			}
			group->apply_regex_patterns(asm_text, &match, &patch, scratch, texcoord, samples,
				kind == ShaderObservation::Kind::Sample ? &observation.value.signature : nullptr);
			if (!match)
				continue;
			if (kind != ShaderObservation::Kind::None)
				observations->push_back(observation);

			LogInfo("ShaderRegex: %s %016I64x matches [%S]\n", shader_model.c_str(), hash, group->ini_section.c_str());
			patched = patched || patch;

			// Append section to patch sequence.
			if (patch && tagline)
				tagline->append(std::wstring(L"[") + group->ini_section + std::wstring(L"]"));
		}

		match_ids.push_back(j);
	}

	export_shader_regex(hash, shader_type, patched ? asm_text : nullptr, tagline);
	if (match_ids_out)
		*match_ids_out = std::move(match_ids);

	return patched;
}

static ShaderRegexResult* store_shader_regex_result(UINT64 hash, ShaderRegexResult *result)
{
	ShaderRegexResult *stored = &shader_regex_results[hash];
	*stored = std::move(*result);
	return stored;
}

static bool build_shader_regex_result(UINT64 hash, const wchar_t *shader_type, const void *bytecode, size_t bytecode_size,
		const ShaderRegexCandidates &candidates, ShaderRegexResult *result, std::vector<ShaderObservation> *observations)
{
	bool patch_regex = false;
	string asm_text;
	vector<char> asm_vector;
	HRESULT hr;

	// One at a time, so that the background threads leave a core to the
	// game. A render thread that could not use them for a shader may be in
	// here as well:
	std::lock_guard<std::mutex> guard(shader_regex_analysis_lock);
	ShaderStats::Timer timer(ShaderStats::patch);
	Profiling::Spike::Scope spike(Profiling::Spike::SHADER_REGEX_ANALYSIS);

	if (candidates.needs_text) {
		asm_text = disassemble_shader_regex(bytecode, bytecode_size);
		if (asm_text.empty())
			return false;
	}

	// Apply patches from ShaderRegex with Patterns (and Templates).
	try {
		patch_regex = apply_shader_regex_groups(&asm_text, shader_type, result->model,
			{static_cast<const BYTE*>(bytecode), bytecode_size}, hash, &result->tagline, &result->match_ids, observations);
	} catch (...) {
		LogInfo("    *** Exception while patching shader\n");
		return false;
	}

	if (!patch_regex)
		return true;

	asm_vector.assign(asm_text.begin(), asm_text.end());

	try {
		vector<AssemblerParseError> parse_errors;
		hr = AssembleFluganWithSignatureParsing(&asm_vector, &result->patched_bytecode, &parse_errors);
		if (FAILED(hr)) {
			LogInfo("    *** Assembling patched shader failed\n");
			return false;
		}
		// Parse errors are currently being treated as non-fatal on
		// creation time replacement and ShaderRegex for backwards
		// compatibility (live shader reload is fatal).
		for (auto &parse_error : parse_errors)
			LogOverlayW(LOG_NOTICE, L"%016I64x-%ls %ls: %S\n",
					hash, shader_type, result->tagline.c_str(), parse_error.what());
	} catch (const exception &e) {
		LogOverlayW(LOG_WARNING, L"Error assembling ShaderRegex patched %016I64x-%ls\n%ls\n%S\n",
				hash, shader_type, result->tagline.c_str(), e.what());
		return false;
	}

	result->patched = true;
	return true;
}

static bool analyse_shader_regex_bytecode(UINT64 hash, const wchar_t *type, const void *data, size_t size,
		ShaderRegexResult *result)
{
	const auto &candidates = candidates_for(result->model);
	const auto start = RenderTrace::now();
	const bool cache = G->CACHE_SHADERS && G->SHADER_CACHE_PATH[0] && ShaderCache::fxc_identity();
	std::vector<ShaderObservation> observations;
	const bool success = build_shader_regex_result(hash, type, data, size, candidates, result, cache ? &observations : nullptr);
	RenderTrace::record(start, "DX11.ShaderPatch", hash, size,
		!success ? "failed" : result->patched ? "patched" : "unchanged");
	if (!success)
		return false;
	if (cache) {
		std::vector<BYTE> code;
		if (result->patched) {
			publish_evidence(observations);
			const auto revision = ShaderCache::Compatibility::Assembly;
			code.reserve(result->patched_bytecode.size() + observations.size() * sizeof(ShaderObservation) + sizeof(revision));
			code.append_range(result->patched_bytecode);
			for (auto source : observations)
				code.append_range(std::bit_cast<std::array<BYTE, sizeof(source)>>(source));
			code.append_range(std::bit_cast<std::array<BYTE, sizeof(revision)>>(revision));
		}
		auto file = shader_regex_file(hash, type, data, size, candidates);
		// A collision during analysis may have changed the gate bits used for this key.
		if (!candidates.fingerprints || !ShaderRecords::IsAmbiguous(hash))
			file.save_async(std::move(code), result->match_ids);
	}
	return true;
}
// ShaderCache end DX11

// ShaderRegex in the background
//
// Working out a shader's ShaderRegex outcome for the first time means
// disassembling, matching and reassembling it, and a patched shader then has
// to be compiled by the driver, which together stalls the first draw that uses
// it for 100ms or more. With shader_regex_background enabled those two steps
// run on our own threads instead, starting when the game creates the shader.
// A draw that comes before they are done either uses the shader as the game
// made it and checks again on the next draw, or waits, depending on the mode.
//
// The threads never take G->mCriticalSection, so the render thread may wait
// for them while holding it. They read the ShaderRegex sections under
// shader_regex_config_lock, which a config reload holds exclusively, and leave
// linking the command lists of the matched groups to the render thread.

// 0: off, 1: draw unpatched until ready, 2: wait at the draw
static int shader_regex_background_mode;

static SRWLOCK shader_regex_config_lock = SRWLOCK_INIT;

ShaderRegexConfigUpdate::ShaderRegexConfigUpdate()
{
	AcquireSRWLockExclusive(&shader_regex_config_lock);
}

ShaderRegexConfigUpdate::~ShaderRegexConfigUpdate()
{
	ReleaseSRWLockExclusive(&shader_regex_config_lock);
}

ShaderRegexConfigRead::ShaderRegexConfigRead()
{
	AcquireSRWLockShared(&shader_regex_config_lock);
}

ShaderRegexConfigRead::~ShaderRegexConfigRead()
{
	ReleaseSRWLockShared(&shader_regex_config_lock);
}

void set_shader_regex_background(int mode)
{
	shader_regex_background_mode = mode;
}

enum class ShaderRegexJobState {
	QUEUED,
	RUNNING,
	DONE,
	FAILED,
};

enum class ShaderRegexJobStatus {
	NONE,
	PENDING,
	READY,
	FAILED,
};

// One per shader hash. Stays around once done to hand its shader object to
// every shader of that hash, until the ShaderRegex sections change:
struct ShaderRegexJob {
	LONGLONG queued = 0;
	LONGLONG trace_queued = 0;
	uint64_t id = 0;
	ShaderRegexJobState state = ShaderRegexJobState::QUEUED;
	bool urgent = false;
	std::wstring shader_type;
	ID3D11Device *device = NULL;
	// The game's bytecode, for the analysis:
	ID3DBlob *bytecode = NULL;
	// Set when the render thread already found there are no cache files:
	bool cache_checked = false;
	// Either passed in by the render thread, leaving only the patched
	// shader to create, or worked out by the job. The command lists of its
	// groups have not been linked. The patched bytecode is dropped once the
	// shader has been created from it:
	bool have_result = false;
	ShaderRegexResult result;
	ID3D11DeviceChild *shader = NULL;
};

struct ShaderRegexJobs {
	std::mutex lock;
	std::condition_variable wake;
	std::condition_variable done;
	std::unordered_map<UINT64, ShaderRegexJob> jobs;
	std::deque<UINT64> urgent;
	std::deque<UINT64> normal;
	uint64_t next_id = 1;
	bool threads_started = false;
	unsigned threads = 0;
};

static ShaderRegexJobs& shader_regex_jobs()
{
	// Never freed: the threads may still be running when the statics of
	// the DLL are destroyed at exit.
	static ShaderRegexJobs *jobs = new ShaderRegexJobs();
	return *jobs;
}

static ShaderRegexResult copy_shader_regex_result_without_bytecode(const ShaderRegexResult &result)
{
	ShaderRegexResult copy;

	copy.regex_hash = result.regex_hash;
	copy.shader_type = result.shader_type;
	copy.model = result.model;
	copy.patched = result.patched;
	copy.match_ids = result.match_ids;
	copy.tagline = result.tagline;
	return copy;
}

static ID3D11DeviceChild* create_patched_shader(ID3D11Device *device, const wstring &type,
		ID3D11ClassLinkage *linkage, const std::vector<BYTE> &patched_bytecode)
{
	const void *bytecode = patched_bytecode.data();
	SIZE_T size = patched_bytecode.size();
	ID3D11DeviceChild *shader = NULL;
	HRESULT hr;
	ShaderStats::Timer timer(ShaderStats::driver);
	Profiling::Spike::Scope spike(Profiling::Spike::SHADER_REGEX_DRIVER);

	if (type == L"vs")
		hr = device->CreateVertexShader(bytecode, size, linkage, (ID3D11VertexShader**)&shader);
	else if (type == L"ps")
		hr = device->CreatePixelShader(bytecode, size, linkage, (ID3D11PixelShader**)&shader);
	else if (type == L"cs")
		hr = device->CreateComputeShader(bytecode, size, linkage, (ID3D11ComputeShader**)&shader);
	else if (type == L"gs")
		hr = device->CreateGeometryShader(bytecode, size, linkage, (ID3D11GeometryShader**)&shader);
	else if (type == L"hs")
		hr = device->CreateHullShader(bytecode, size, linkage, (ID3D11HullShader**)&shader);
	else if (type == L"ds")
		hr = device->CreateDomainShader(bytecode, size, linkage, (ID3D11DomainShader**)&shader);
	else
		hr = E_INVALIDARG;

	if (FAILED(hr) && shader) {
		shader->Release();
		shader = NULL;
	}
	if (shader)
		note_replacement_srv_slots(shader, bytecode, size);

	return shader;
}

// The outcome from the cache files, else by analysis, without linking any
// command lists. Call with shader_regex_config_lock or G->mCriticalSection held:
static bool prepare_shader_regex_result(UINT64 hash, const wchar_t *shader_type, ID3DBlob *bytecode,
		bool cache_checked, ShaderRegexResult *result)
{
	if (!cache_checked) {
		Profiling::Spike::Scope spike(Profiling::Spike::SHADER_REGEX_CACHE);
		if (load_shader_regex_cache(hash, shader_type, bytecode, result))
			return true;
	}

	*result = ShaderRegexResult();
	result->regex_hash = shader_regex_hash;
	result->shader_type = shader_type;
	result->tagline = L"//";

	if (!bytecode || !get_shader_model_from_bytecode(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), &result->model))
		return false;

	return analyse_shader_regex_bytecode(hash, shader_type, bytecode->GetBufferPointer(),
			bytecode->GetBufferSize(), result);
}

static void release_shader_regex_job(ShaderRegexJob *job)
{
	if (job->bytecode)
		job->bytecode->Release();
	if (job->shader)
		job->shader->Release();
	if (job->device)
		job->device->Release();
	job->bytecode = NULL;
	job->shader = NULL;
	job->device = NULL;
}

static ShaderRegexJob* next_shader_regex_job(ShaderRegexJobs &j, UINT64 *hash)
{
	for (std::deque<UINT64> *queue : {&j.urgent, &j.normal}) {
		while (!queue->empty()) {
			*hash = queue->front();
			queue->pop_front();
			// A job may be queued in both, or have been taken back
			// by the render thread:
			auto i = j.jobs.find(*hash);
			if (i != j.jobs.end() && i->second.state == ShaderRegexJobState::QUEUED)
				return &i->second;
		}
	}

	return NULL;
}

static DWORD WINAPI shader_regex_thread(void *param)
{
	ShaderRegexJobs &j = shader_regex_jobs();

	// Whatever a draw is not waiting on should not take CPU time from the game:
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	for (;;) {
		ID3D11DeviceChild *shader = NULL;
		ID3DBlob *bytecode = NULL, *job_bytecode = NULL;
		ID3D11Device *device = NULL;
		ShaderRegexResult result;
		std::wstring shader_type;
		bool cache_checked, have_result;
		UINT64 hash = 0;
		uint64_t id;

		{
			std::unique_lock<std::mutex> lock(j.lock);
			ShaderRegexJob *job;

			while (!(job = next_shader_regex_job(j, &hash)))
				j.wake.wait(lock);

			ShaderStats::queue_wait.elapsed(job->queued);
			RenderTrace::record(job->trace_queued, "DX11.QueueDelay", hash);
			job->state = ShaderRegexJobState::RUNNING;
			id = job->id;
			shader_type = job->shader_type;
			cache_checked = job->cache_checked;
			have_result = job->have_result;
			result = std::move(job->result);
			bytecode = job->bytecode;
			if (bytecode)
				bytecode->AddRef();
			device = job->device;
			device->AddRef();
		}

		RenderTrace::Span worker("DX11.Worker", hash);
		if (!have_result) {
			AcquireSRWLockShared(&shader_regex_config_lock);
			have_result = prepare_shader_regex_result(hash, shader_type.c_str(), bytecode, cache_checked, &result);
			ReleaseSRWLockShared(&shader_regex_config_lock);
		}

		if (have_result && result.patched) {
			RenderTrace::Span driver("DX11.DriverShader", hash, result.patched_bytecode.size());
			shader = create_patched_shader(device, shader_type, NULL, result.patched_bytecode);
			if (!shader)
				LogInfo("    *** Creating replacement shader for %S %016I64x failed\n", shader_type.c_str(), hash);
			std::vector<BYTE>().swap(result.patched_bytecode);
		}

		{
			std::lock_guard<std::mutex> lock(j.lock);

			auto i = j.jobs.find(hash);
			if (i != j.jobs.end() && i->second.id == id) {
				ShaderRegexJob *job = &i->second;

				job->result = std::move(result);
				job->have_result = have_result;
				job->shader = shader;
				shader = NULL;
				job_bytecode = job->bytecode;
				job->bytecode = NULL;
				job->state = have_result ? ShaderRegexJobState::DONE : ShaderRegexJobState::FAILED;
			}
		}
		j.done.notify_all();

		if (shader)
			shader->Release();
		if (job_bytecode)
			job_bytecode->Release();
		if (bytecode)
			bytecode->Release();
		device->Release();
	}

	return 0;
}

// Call with the lock of the jobs held, and no job for this hash present.
// result is consumed if passed.
static bool queue_shader_regex_job(ShaderRegexJobs &j, UINT64 hash, const wchar_t *shader_type, ID3D11Device *device,
		ID3DBlob *bytecode, bool cache_checked, ShaderRegexResult *result, bool urgent)
{
	if (!j.threads_started) {
		j.threads_started = true;
		// Two, so that a slow driver compile does not hold up everything
		// else. The analysis itself is serialised.
		for (int i = 0; i < 2; i++) {
			HANDLE thread = CreateThread(NULL, 0, shader_regex_thread, NULL, 0, NULL);
			if (thread) {
				CloseHandle(thread);
				j.threads++;
			}
		}
		if (!j.threads)
			LogInfo("  *** Unable to start the ShaderRegex background threads\n");
	}
	if (!j.threads)
		return false;

	ShaderRegexJob *job = &j.jobs[hash];
	job->queued = ShaderStats::now();
	job->trace_queued = RenderTrace::now();
	job->id = j.next_id++;
	job->urgent = urgent;
	job->shader_type = shader_type;
	job->device = device;
	job->device->AddRef();
	job->bytecode = bytecode;
	if (job->bytecode)
		job->bytecode->AddRef();
	job->cache_checked = cache_checked;
	if (result) {
		job->have_result = true;
		job->result = std::move(*result);
	}

	(urgent ? j.urgent : j.normal).push_back(hash);
	j.wake.notify_one();
	return true;
}

// A draw needs this one, so it goes ahead of the shaders that were queued
// when the game created them. Returns true if the caller should come back for
// it later, false if it has waited for the job to finish.
static bool await_shader_regex_job(ShaderRegexJobs &j, std::unique_lock<std::mutex> &lock, UINT64 hash)
{
	auto i = j.jobs.find(hash);

	if (i != j.jobs.end() && i->second.state == ShaderRegexJobState::QUEUED && !i->second.urgent) {
		i->second.urgent = true;
		j.urgent.push_back(hash);
		j.wake.notify_one();
	}

	if (shader_regex_background_mode != 2)
		return true;
	ShaderStats::Timer timer(ShaderStats::draw_wait);
	RenderTrace::Span waiting("DX11.ShaderWait", hash);

	j.done.wait(lock, [&] {
		auto i = j.jobs.find(hash);
		return i == j.jobs.end()
			|| i->second.state == ShaderRegexJobState::DONE
			|| i->second.state == ShaderRegexJobState::FAILED;
	});
	return false;
}

// Class linkage belongs to the one shader object it was passed with, and a
// device created single threaded must not be called from our threads at all:
static bool shader_regex_background_allowed(ID3D11Device *device, ID3D11ClassLinkage *linkage)
{
	return shader_regex_background_mode && !linkage
		&& !(device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED);
}

void prewarm_shader_regex(ID3D11Device *device, UINT64 hash, const wchar_t *shader_type,
		ID3DBlob *bytecode, ID3D11ClassLinkage *linkage)
{
	if (!shader_regex_d3d_groups || !bytecode || !shader_regex_background_allowed(device, linkage)
			|| shader_regex_results.contains(hash))
		return;

	ShaderRegexJobs &j = shader_regex_jobs();
	std::lock_guard<std::mutex> lock(j.lock);

	if (j.jobs.count(hash))
		return;

	queue_shader_regex_job(j, hash, shader_type, device, bytecode, false, NULL, false);
}

static bool valid_shader_regex_result(const ShaderRegexResult &result, const wchar_t *type)
{
	return result.regex_hash == shader_regex_hash && result.shader_type == type &&
		(result.match_ids.empty() || result.match_ids.back() < candidates_for(result.model).groups.size());
}

// Hands over what a job worked out for a shader the render thread has no
// result for yet, without the command lists linked:
static ShaderRegexJobStatus take_shader_regex_job_result(UINT64 hash, const wchar_t *shader_type, ShaderRegexResult *result)
{
	ShaderRegexJobs &j = shader_regex_jobs();
	std::unique_lock<std::mutex> lock(j.lock);

	for (;;) {
		auto i = j.jobs.find(hash);
		if (i == j.jobs.end())
			return ShaderRegexJobStatus::NONE;
		ShaderRegexJob *job = &i->second;

		switch (job->state) {
		case ShaderRegexJobState::QUEUED:
			if (!job->cache_checked && shader_regex_background_mode != 2) {
				// Not started, and for most shaders the cache
				// files answer in less time than a frame of
				// drawing them unpatched would be noticed for:
				release_shader_regex_job(job);
				j.jobs.erase(i);
				return ShaderRegexJobStatus::NONE;
			}
			// Fall through
		case ShaderRegexJobState::RUNNING:
			if (await_shader_regex_job(j, lock, hash))
				return ShaderRegexJobStatus::PENDING;
			continue;
		case ShaderRegexJobState::DONE: {
			if (!job->have_result || !valid_shader_regex_result(job->result, shader_type)) {
				release_shader_regex_job(job);
				j.jobs.erase(i);
				return ShaderRegexJobStatus::NONE;
			}

			*result = copy_shader_regex_result_without_bytecode(job->result);
			return ShaderRegexJobStatus::READY;
		}
		case ShaderRegexJobState::FAILED:
			if (job->result.regex_hash == shader_regex_hash)
				return ShaderRegexJobStatus::FAILED;
			release_shader_regex_job(job);
			j.jobs.erase(i);
			return ShaderRegexJobStatus::NONE;
		}
	}
}

// Hands over the patched shader of a job, queueing one to create it from
// result if there is none. NONE means the caller has to create it itself:
static ShaderRegexJobStatus take_shader_regex_job_shader(ID3D11Device *device, UINT64 hash, ShaderRegexResult *result,
		ID3D11DeviceChild **shader)
{
	ShaderRegexJobs &j = shader_regex_jobs();
	std::unique_lock<std::mutex> lock(j.lock);

	for (;;) {
		auto i = j.jobs.find(hash);
		if (i == j.jobs.end()) {
			if (result->patched_bytecode.empty())
				return ShaderRegexJobStatus::NONE;

			// The job gets the only copy:
			ShaderRegexResult job_result = copy_shader_regex_result_without_bytecode(*result);
			job_result.patched_bytecode = std::move(result->patched_bytecode);
			if (!queue_shader_regex_job(j, hash, result->shader_type.c_str(), device, NULL, true, &job_result, true)) {
				result->patched_bytecode = std::move(job_result.patched_bytecode);
				return ShaderRegexJobStatus::NONE;
			}

			if (await_shader_regex_job(j, lock, hash))
				return ShaderRegexJobStatus::PENDING;
			continue;
		}
		ShaderRegexJob *job = &i->second;

		switch (job->state) {
		case ShaderRegexJobState::QUEUED:
		case ShaderRegexJobState::RUNNING:
			if (await_shader_regex_job(j, lock, hash))
				return ShaderRegexJobStatus::PENDING;
			continue;
		case ShaderRegexJobState::DONE:
			if (job->device != device)
				return ShaderRegexJobStatus::NONE;
			if (!job->have_result || !job->result.patched || job->result.regex_hash != result->regex_hash) {
				release_shader_regex_job(job);
				j.jobs.erase(i);
				continue;
			}
			// The driver refused it, which it would do again:
			if (!job->shader)
				return ShaderRegexJobStatus::FAILED;
			*shader = job->shader;
			(*shader)->AddRef();
			return ShaderRegexJobStatus::READY;
		case ShaderRegexJobState::FAILED:
			release_shader_regex_job(job);
			j.jobs.erase(i);
			continue;
		}
	}
}

static ShaderRegexResult* resolve_shader_regex(ID3D11Device *device, OriginalShaderInfo *orig_info, bool background, bool *pending)
{
	const wchar_t *shader_type = orig_info->shaderType.c_str();
	UINT64 hash = orig_info->hash;
	ShaderRegexResult result;

	for (;;) {
		auto stored = shader_regex_results.find(hash);
		if (stored != shader_regex_results.end()) {
			ShaderRegexResult *r = &stored->second;
			if (valid_shader_regex_result(*r, shader_type)) {
				RenderTrace::regex_memory_hit();
				return r;
			}

			shader_regex_results.erase(stored);
		}

		if (background) {
			switch (take_shader_regex_job_result(hash, shader_type, &result)) {
			case ShaderRegexJobStatus::PENDING:
				*pending = true;
				return NULL;
			case ShaderRegexJobStatus::READY:
				LogInfo("%S %016I64x ShaderRegex outcome taken from the background\n", shader_type, hash);
				return store_shader_regex_result(hash, &result);
			case ShaderRegexJobStatus::FAILED:
				return NULL;
			case ShaderRegexJobStatus::NONE:
				break;
			}
		}

		{
			Profiling::Spike::Scope spike(Profiling::Spike::SHADER_REGEX_CACHE);
			if (load_shader_regex_cache(hash, shader_type, orig_info->byteCode, &result))
				return store_shader_regex_result(hash, &result);
		}

		if (!background)
			break;

		{
			ShaderRegexJobs &j = shader_regex_jobs();
			std::unique_lock<std::mutex> lock(j.lock);

			if (!j.jobs.count(hash) && !queue_shader_regex_job(j, hash, shader_type, device, orig_info->byteCode, true, NULL, true))
				break;
		}
		// Comes back as pending, or as its outcome after waiting for it:
	}

	if (!prepare_shader_regex_result(hash, shader_type, orig_info->byteCode, true, &result))
		return nullptr;
	return store_shader_regex_result(hash, &result);
}

// Results taken from a background job come without the patched bytecode:
static bool restore_patched_bytecode(OriginalShaderInfo *orig_info, ShaderRegexResult *result)
{
	ShaderRegexResult restored;

	if (!prepare_shader_regex_result(orig_info->hash, orig_info->shaderType.c_str(), orig_info->byteCode, false, &restored))
		return false;
	if (!restored.patched || restored.patched_bytecode.empty())
		return false;

	result->patched_bytecode = std::move(restored.patched_bytecode);
	return true;
}

static bool create_shader_regex_replacement(ID3D11Device *device, OriginalShaderInfo *orig_info, ShaderRegexResult *result,
		bool background, bool *pending)
{
	ID3D11DeviceChild *replacement = NULL;

	if (background) {
		switch (take_shader_regex_job_shader(device, orig_info->hash, result, &replacement)) {
		case ShaderRegexJobStatus::PENDING:
			*pending = true;
			return false;
		case ShaderRegexJobStatus::FAILED:
			return false;
		case ShaderRegexJobStatus::READY:
		case ShaderRegexJobStatus::NONE:
			break;
		}
	}

	if (!replacement) {
		if (result->patched_bytecode.empty() && !restore_patched_bytecode(orig_info, result))
			return false;
		RenderTrace::Span driver("DX11.DriverShader", orig_info->hash, result->patched_bytecode.size());
		replacement = create_patched_shader(device, orig_info->shaderType, orig_info->linkage, result->patched_bytecode);
	}

	CleanupShaderMaps(replacement);
	if (!replacement) {
		LogInfo("    *** Creating replacement shader failed\n");
		return false;
	}

	// Update replacement map so we don't have to repeat this process.
	// Not updating the bytecode in the replaced shader map - we do that
	// elsewhere, but I think that is a bug. Need to untangle that first.
	if (orig_info->replacement)
		orig_info->replacement->Release();
	orig_info->replacement = replacement;
	orig_info->replacement_from_regex = true;
	orig_info->replacement_regex_hash = result->regex_hash;
	orig_info->infoText = result->tagline;

	return true;
}

bool apply_shader_regex_to_shader(ID3D11Device *device, OriginalShaderInfo *orig_info, bool *pending)
{
	bool background = shader_regex_background_allowed(device, orig_info->linkage);
	ShaderRegexResult *result;
	bool replaced = false;

	*pending = false;

	result = shader_regex_d3d_groups ? resolve_shader_regex(device, orig_info, background, pending) : nullptr;
	if (!*pending && !orig_info->linkage && (!result || !result->patched) && ShaderRecords::fixes) {
		if (auto binary = ShaderRecords::LookupFix(orig_info->hash)) {
			// D3D11 may return a live game shader for identical code. Its
			// original registration must survive even when it is our fix.
			if (auto shader = create_patched_shader(device, orig_info->shaderType, nullptr, binary->code)) {
				if (orig_info->replacement)
					orig_info->replacement->Release();
				orig_info->replacement = shader;
				orig_info->replacement_from_fingerprint = true;
				replaced = true;
			}
		}
	}
	if (!result)
		return replaced;

	orig_info->shaderModel = result->model;
	if (result->patched) {
		replaced = orig_info->replacement && orig_info->replacement_from_regex
			&& orig_info->replacement_regex_hash == result->regex_hash;
		if (!replaced)
			replaced = create_shader_regex_replacement(device, orig_info, result, background, pending);
	}

	// The command lists were written for the patched shader, so they wait
	// for it, and stay out if the driver refused it:
	if (!*pending && (!result->patched || replaced) && !result->match_ids.empty()) {
		const auto &groups = candidates_for(result->model).groups;
		for (uint32_t id : result->match_ids)
			groups[id]->link_command_lists_and_filter_index(orig_info->hash);
	}

	return replaced;
}

void invalidate_shader_regex(UINT64 hash)
{
	unlink_shader_regex_command_lists_and_filter_index(hash);
	shader_regex_results.erase(hash);
	auto &jobs = shader_regex_jobs();
	std::lock_guard guard(jobs.lock);
	if (auto job = jobs.jobs.find(hash); job != jobs.jobs.end()) {
		// A running worker owns references and publishes only to the same job ID.
		release_shader_regex_job(&job->second);
		jobs.jobs.erase(job);
		jobs.done.notify_all();
	}
}

void drop_stale_shader_regex_results()
{
	for (auto i = shader_regex_results.begin(); i != shader_regex_results.end();) {
		if (G->EXPORT_FIXED || i->second.regex_hash != shader_regex_hash)
			i = shader_regex_results.erase(i);
		else
			i++;
	}

	ShaderRegexJobs &j = shader_regex_jobs();
	std::lock_guard<std::mutex> lock(j.lock);

	for (auto i = j.jobs.begin(); i != j.jobs.end();) {
		ShaderRegexJob *job = &i->second;
		// Running jobs are found stale when their outcome is taken.
		// Queued ones without a result work with the new sections:
		bool stale = G->EXPORT_FIXED || (job->state != ShaderRegexJobState::RUNNING
			&& (job->have_result || job->state == ShaderRegexJobState::FAILED)
			&& job->result.regex_hash != shader_regex_hash);

		if (stale) {
			release_shader_regex_job(job);
			i = j.jobs.erase(i);
		} else
			i++;
	}
}
