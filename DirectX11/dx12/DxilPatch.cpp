#include "DxilPatch.h"
#include "../ShaderStats.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <tuple>

#include "Dxc.h"
#include "DxilAtlas.h"
#include "DxilPatchCache.h"
#include "HashDump.h"
#include "util.h"
#include "../globals.h"

namespace {

static std::string metadata_line(const std::string &text, unsigned id)
{
	std::string key = "!" + std::to_string(id) + " = ";
	size_t start = text.find(key), end;

	if (start == std::string::npos)
		return "";
	end = text.find('\n', start);
	return text.substr(start, end == std::string::npos ? end : end - start);
}

static std::vector<unsigned> metadata_refs(const std::string &line)
{
	std::vector<unsigned> refs;
	size_t pos;

	for (pos = line.find("!{"); pos != std::string::npos && pos < line.size(); pos = line.find('!', pos + 1)) {
		char *end;
		unsigned long id;
		if (pos + 1 >= line.size() || !isdigit((unsigned char)line[pos + 1]))
			continue;
		id = strtoul(line.c_str() + pos + 1, &end, 10);
		refs.push_back((unsigned)id);
		pos = end - line.c_str() - 1;
	}
	return refs;
}

static std::vector<unsigned> metadata_i32(const std::string &line)
{
	std::vector<unsigned> values;
	size_t pos;

	for (pos = line.find("i32 "); pos != std::string::npos; pos = line.find("i32 ", pos + 4))
		values.push_back((unsigned)strtoul(line.c_str() + pos + 4, NULL, 10));
	return values;
}

static bool add_srv(std::string *text, const DxilDeclaration &declaration, unsigned *range_id, std::string *why)
{
	size_t root_start, root_end, first_srv, pos, end;
	unsigned resources_id, srv_list_id = 0, highest_id = 0;
	std::string root_line, resources_line, srv_line;
	std::vector<unsigned> root_refs, srv_refs;
	const unsigned reg = declaration.reg;
	const bool buffer = declaration.dimension == D3D_SRV_DIMENSION_BUFFER;
	const unsigned component = declaration.uint_buffer ? 5 : 9;
	const char *type_name;
	unsigned kind;
	switch (declaration.dimension) {
	case D3D_SRV_DIMENSION_TEXTURE1D: kind = 1; type_name = "Texture1D"; break;
	case D3D_SRV_DIMENSION_TEXTURE2DARRAY: kind = 7; type_name = "Texture2DArray"; break;
	case D3D_SRV_DIMENSION_BUFFER: kind = 10; type_name = "Buffer"; break;
	default: kind = 2; type_name = "Texture2D"; break;
	}
	bool has_srv_table = false;

	root_start = text->find("!dx.resources = !{");
	if (root_start == std::string::npos || (root_end = text->find('\n', root_start)) == std::string::npos) {
		*why = "the DXIL resource metadata was not found";
		return false;
	}
	root_line = text->substr(root_start, root_end - root_start);
	root_refs = metadata_refs(root_line);
	if (root_refs.empty()) {
		*why = "the DXIL resource metadata has no resource list";
		return false;
	}
	resources_id = root_refs[0];
	resources_line = metadata_line(*text, resources_id);
	pos = resources_line.find("!{");
	first_srv = pos == std::string::npos ? pos : resources_line.find_first_not_of(" \t", pos + 2);
	if (first_srv == std::string::npos) {
		*why = "the DXIL resource list is malformed";
		return false;
	}
	if (resources_line[first_srv] == '!' && first_srv + 1 < resources_line.size()
	    && isdigit((unsigned char)resources_line[first_srv + 1])) {
		srv_list_id = (unsigned)strtoul(resources_line.c_str() + first_srv + 1, NULL, 10);
		srv_line = metadata_line(*text, srv_list_id);
		if (srv_line.empty()) {
			*why = "the DXIL SRV table could not be read";
			return false;
		}
		has_srv_table = true;
		srv_refs = metadata_refs(srv_line);
	} else if (resources_line.compare(first_srv, 4, "null") != 0) {
		*why = "the DXIL SRV table reference is malformed";
		return false;
	}

	for (unsigned id : srv_refs) {
		std::string entry = metadata_line(*text, id);
		std::vector<unsigned> fields = metadata_i32(entry);
		if (fields.size() < 5)
			continue;
		highest_id = (std::max)(highest_id, fields[0]);
		if (fields[1] || reg < fields[2] || reg - fields[2] >= fields[3])
			continue;
		if (fields[4] != kind || buffer) {
			*why = "t" + std::to_string(reg) + " is already declared with an incompatible resource type";
			return false;
		}
		*range_id = fields[0];
		return true;
	}

	unsigned new_id = 0;
	for (pos = 0; (pos = text->find('!', pos)) != std::string::npos; pos++) {
		if (pos + 1 < text->size() && isdigit((unsigned char)(*text)[pos + 1])) {
			unsigned id = (unsigned)strtoul(text->c_str() + pos + 1, NULL, 10);
			new_id = (std::max)(new_id, id + 1);
		}
	}
	*range_id = srv_refs.empty() ? 0 : highest_id + 1;
	unsigned resource_id = new_id++, component_id = new_id++;
	if (!has_srv_table)
		srv_list_id = new_id++;

	const char *template_argument = "<vector<float, 4> >";
	if (buffer)
		template_argument = declaration.uint_buffer ? "<unsigned int>" : "<float>";
	const std::string type_prefix = std::string("%\"class.") + type_name + template_argument;
	const std::string type = type_prefix + '"';
	const std::string mips_type = type_prefix + "::mips_type\"";
	std::string definitions;
	if (text->find("%dx.types.ResRet.f32 = type") == std::string::npos)
		definitions += "%dx.types.ResRet.f32 = type { float, float, float, float, i32 }\n";
	if (declaration.uint_buffer && text->find("%dx.types.ResRet.i32 = type") == std::string::npos)
		definitions += "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n";
	if (text->find(type + " = type") == std::string::npos) {
		if (buffer)
			definitions += type + (declaration.uint_buffer ? " = type { i32 }\n" : " = type { float }\n");
		else
			definitions += type + " = type { <4 x float>, " + mips_type + " }\n";
	}
	if (!buffer && text->find(mips_type + " = type") == std::string::npos)
		definitions += mips_type + " = type { i32 }\n";
	if (!definitions.empty()) {
		pos = text->find("define ");
		if (pos == std::string::npos) {
			*why = "the DXIL shader has no function";
			return false;
		}
		text->insert(pos, definitions + "\n");
	}

	if (has_srv_table) {
		pos = srv_line.rfind('}');
		if (pos == std::string::npos) {
			*why = "the DXIL SRV metadata list is malformed";
			return false;
		}
		srv_line.insert(pos, (srv_refs.empty() ? "" : ", ") + std::string("!") + std::to_string(resource_id));
		pos = text->find("!" + std::to_string(srv_list_id) + " = ");
		end = text->find('\n', pos);
		text->replace(pos, end == std::string::npos ? end : end - pos, srv_line);
	} else {
		resources_line.replace(first_srv, 4, "!" + std::to_string(srv_list_id));
		pos = text->find("!" + std::to_string(resources_id) + " = ");
		end = text->find('\n', pos);
		text->replace(pos, end == std::string::npos ? end : end - pos, resources_line);
	}

	*text += "\n!" + std::to_string(resource_id) + " = !{i32 " + std::to_string(*range_id)
		+ ", " + type + "* undef, !\"\", i32 0, i32 " + std::to_string(reg)
		+ ", i32 1, i32 " + std::to_string(kind) + ", i32 0, !" + std::to_string(component_id) + "}\n"
		+ "!" + std::to_string(component_id) + " = !{i32 0, i32 " + std::to_string(component) + "}\n";
	if (!has_srv_table)
		*text += "!" + std::to_string(srv_list_id) + " = !{!" + std::to_string(resource_id) + "}\n";

	return true;
}

static bool add_shader_flags(std::string *text, UINT64 flags, std::string *why)
{
	size_t at = text->find("!dx.entryPoints = !{"), end, token;
	std::vector<unsigned> refs;
	std::string entry, properties;
	unsigned entry_id, properties_id = 0;
	if (at == std::string::npos || (end = text->find('\n', at)) == std::string::npos)
		goto malformed;
	refs = metadata_refs(text->substr(at, end - at));
	if (refs.empty())
		goto malformed;
	entry_id = refs[0];
	entry = metadata_line(*text, entry_id);
	token = entry.find("!{");
	if (token == std::string::npos)
		goto malformed;
	for (int field = 0; field < 4; field++) {
		token = entry.find(',', token + 1);
		if (token == std::string::npos)
			goto malformed;
	}
	token = entry.find_first_not_of(" \t", token + 1);
	if (token == std::string::npos)
		goto malformed;
	if (entry.compare(token, 4, "null") == 0) {
		for (size_t scan = 0; (scan = text->find('!', scan)) != std::string::npos; scan++)
			if (scan + 1 < text->size() && isdigit((unsigned char)(*text)[scan + 1]))
				properties_id = (std::max)(properties_id, (unsigned)strtoul(text->c_str() + scan + 1, NULL, 10) + 1);
		entry.replace(token, 4, "!" + std::to_string(properties_id));
		at = text->find("!" + std::to_string(entry_id) + " = ");
		end = text->find('\n', at);
		text->replace(at, end == std::string::npos ? end : end - at, entry);
		*text += "\n!" + std::to_string(properties_id) + " = !{i32 0, i64 " + std::to_string(flags) + "}\n";
		return true;
	}
	if (entry[token] != '!' || token + 1 >= entry.size() || !isdigit((unsigned char)entry[token + 1]))
		goto malformed;
	properties_id = (unsigned)strtoul(entry.c_str() + token + 1, NULL, 10);
	properties = metadata_line(*text, properties_id);
	if (properties.empty())
		goto malformed;
	at = properties.find("i32 0, i64 ");
	if (at == std::string::npos) {
		at = properties.rfind('}');
		if (at == std::string::npos)
			goto malformed;
		properties.insert(at, (properties.find("!{}") != std::string::npos ? "" : ", ") + std::string("i32 0, i64 ") + std::to_string(flags));
	} else {
		at += strlen("i32 0, i64 ");
		char *number_end;
		UINT64 value = _strtoui64(properties.c_str() + at, &number_end, 10);
		if (number_end == properties.c_str() + at)
			goto malformed;
		properties.replace(at, number_end - (properties.c_str() + at), std::to_string(value | flags));
	}
	at = text->find("!" + std::to_string(properties_id) + " = ");
	end = text->find('\n', at);
	text->replace(at, end == std::string::npos ? end : end - at, properties);
	return true;
malformed:
	*why = "the DXIL entry point flags could not be read";
	return false;
}

static bool add_aux_resource(std::string *text, unsigned reg, bool sampler, unsigned *range_id, std::string *why)
{
	size_t pos = text->find("!dx.resources = !{"), end;
	unsigned resources_id, table_id = 0, highest = 0, next_id = 0;
	std::string root, resources, table;
	std::vector<unsigned> refs, entries;
	bool has_table = false;
	const char *type = sampler ? "%struct.SamplerState" : "%struct.RWByteAddressBuffer";
	const unsigned kind = sampler ? 0 : 11;
	if (pos == std::string::npos || (end = text->find('\n', pos)) == std::string::npos)
		goto malformed;
	root = text->substr(pos, end - pos);
	refs = metadata_refs(root);
	if (refs.empty())
		goto malformed;
	resources_id = refs[0];
	resources = metadata_line(*text, resources_id);
	pos = resources.find("!{");
	for (unsigned field = 0; field < (sampler ? 3u : 1u) && pos != std::string::npos; field++)
		pos = resources.find(',', pos + 1);
	if (pos == std::string::npos || (pos = resources.find_first_not_of(" \t", pos + 1)) == std::string::npos)
		goto malformed;
	if (resources[pos] == '!' && pos + 1 < resources.size() && isdigit((unsigned char)resources[pos + 1])) {
		table_id = (unsigned)strtoul(resources.c_str() + pos + 1, NULL, 10);
		table = metadata_line(*text, table_id);
		if (table.empty())
			goto malformed;
		has_table = true;
		entries = metadata_refs(table);
	} else if (resources.compare(pos, 4, "null")) {
		goto malformed;
	}
	for (unsigned id : entries) {
		std::vector<unsigned> fields = metadata_i32(metadata_line(*text, id));
		if (fields.size() < 5)
			continue;
		highest = (std::max)(highest, fields[0]);
		if (!fields[1] && reg >= fields[2] && reg - fields[2] < fields[3]) {
			if (fields[4] != kind) {
				*why = std::string(sampler ? "s" : "u") + std::to_string(reg) + " is already declared with a different resource kind";
				return false;
			}
			*range_id = fields[0];
			return true;
		}
	}
	for (size_t scan = 0; (scan = text->find('!', scan)) != std::string::npos; scan++)
		if (scan + 1 < text->size() && isdigit((unsigned char)(*text)[scan + 1]))
			next_id = (std::max)(next_id, (unsigned)strtoul(text->c_str() + scan + 1, NULL, 10) + 1);
	*range_id = entries.empty() ? 0 : highest + 1;
	{
		unsigned resource_id = next_id++;
		if (!has_table)
			table_id = next_id++;
		if (text->find(std::string(type) + " = type") == std::string::npos) {
			size_t function = text->find("define ");
			if (function == std::string::npos)
				goto malformed;
			text->insert(function, std::string(type) + " = type { i32 }\n\n");
		}
		if (has_table) {
			size_t brace = table.rfind('}');
			if (brace == std::string::npos)
				goto malformed;
			table.insert(brace, (entries.empty() ? "" : ", ") + std::string("!") + std::to_string(resource_id));
			size_t at = text->find("!" + std::to_string(table_id) + " = ");
			size_t line_end = text->find('\n', at);
			text->replace(at, line_end == std::string::npos ? line_end : line_end - at, table);
		} else {
			resources.replace(pos, 4, "!" + std::to_string(table_id));
			size_t at = text->find("!" + std::to_string(resources_id) + " = ");
			size_t line_end = text->find('\n', at);
			text->replace(at, line_end == std::string::npos ? line_end : line_end - at, resources);
			*text += "\n!" + std::to_string(table_id) + " = !{!" + std::to_string(resource_id) + "}\n";
		}
		*text += "\n!" + std::to_string(resource_id) + " = !{i32 " + std::to_string(*range_id)
			+ ", " + type + "* undef, !\"\", i32 0, i32 " + std::to_string(reg)
			+ (sampler ? ", i32 1, i32 0, null}\n" : ", i32 1, i32 11, i1 false, i1 false, i1 false, null}\n");
	}
	return sampler || add_shader_flags(text, 16, why);
malformed:
	*why = sampler ? "the DXIL sampler metadata could not be read" : "the DXIL UAV resource metadata could not be read";
	return false;
}

static size_t shader_entry(const std::string &text)
{
	std::string entry;
	size_t start, end, brace, at;

	start = text.find("!dx.entryPoints = !{");
	if (start != std::string::npos && (end = text.find('\n', start)) != std::string::npos) {
		std::vector<unsigned> refs = metadata_refs(text.substr(start, end - start));
		if (!refs.empty()) {
			std::string metadata = metadata_line(text, refs[0]);
			at = metadata.find('@');
			if (at != std::string::npos) {
				end = at + 1;
				if (end < metadata.size() && metadata[end] == '"') {
					for (end++; end < metadata.size() && (metadata[end] != '"' || metadata[end - 1] == '\\'); end++);
					if (end < metadata.size())
						end++;
				} else {
					while (end < metadata.size() && (isalnum((unsigned char)metadata[end]) || strchr("-.$_", metadata[end])))
						end++;
				}
				entry = metadata.substr(at, end - at);
			}
		}
	}
	if (entry.empty())
		return std::string::npos;
	for (start = text.find("define "); start != std::string::npos; start = text.find("define ", brace + 1)) {
		brace = text.find('{', start);
		if (brace == std::string::npos)
			break;
		at = text.find(entry, start);
		if (at < brace && at + entry.size() < text.size() && text[at + entry.size()] == '(')
			return start;
	}
	return std::string::npos;
}

static bool add_handle(std::string *text, unsigned reg, unsigned range_id, bool uav, bool sampler, std::string *why)
{
	std::string name = std::string("%zz_d3dmigoto_") + (sampler ? "s" : uav ? "u" : "t") + std::to_string(reg);
	if (text->find(name + " =") != std::string::npos)
		return true;
	const size_t start = shader_entry(*text);
	if (start == std::string::npos) {
		*why = "the DXIL entry point was not found";
		return false;
	}
	const size_t line_end = text->find('\n', text->find('{', start));
	if (line_end == std::string::npos) {
		*why = "the DXIL entry point body is malformed";
		return false;
	}
	text->insert(line_end + 1, "  " + name + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + (sampler ? "3" : uav ? "1" : "0") + ", i32 "
		+ std::to_string(range_id) + ", i32 " + std::to_string(reg) + ", i1 false)\n");
	return true;
}

static bool add_declaration(std::string *text, const DxilDeclaration &declaration, std::string *why)
{
	unsigned range_id;
	if (declaration.uav || declaration.sampler ? !add_aux_resource(text, declaration.reg, declaration.sampler, &range_id, why)
	                    : !add_srv(text, declaration, &range_id, why))
		return false;
	return add_handle(text, declaration.reg, range_id, declaration.uav, declaration.sampler, why);
}

static std::string material_hsv(const std::string &prefix, const std::string &shift)
{
	auto code = std::format(
		"  {0}dh = extractvalue %dx.types.ResRet.f32 {1}, 0\n"
		"  {0}ds = extractvalue %dx.types.ResRet.f32 {1}, 1\n"
		"  {0}dv = extractvalue %dx.types.ResRet.f32 {1}, 2\n"
		"  {0}adjust = extractvalue %dx.types.ResRet.f32 {1}, 3\n"
		"  {0}adjusted = fcmp one float {0}adjust, 0.000000e+00\n"
		"  {0}mx = call float @dx.op.binary.f32(i32 35, float {0}rgb0, float {0}rgb1)\n"
		"  {0}high = call float @dx.op.binary.f32(i32 35, float {0}mx, float {0}rgb2)\n"
		"  {0}mn = call float @dx.op.binary.f32(i32 36, float {0}rgb0, float {0}rgb1)\n"
		"  {0}low = call float @dx.op.binary.f32(i32 36, float {0}mn, float {0}rgb2)\n"
		"  {0}chroma = fsub float {0}high, {0}low\n"
		"  {0}denom = call float @dx.op.binary.f32(i32 35, float {0}chroma, float 0x3EB0C6F7A0000000)\n"
		"  {0}peak = call float @dx.op.binary.f32(i32 35, float {0}high, float 0x3EB0C6F7A0000000)\n"
		"  {0}red = fcmp oeq float {0}high, {0}rgb0\n"
		"  {0}green = fcmp oeq float {0}high, {0}rgb1\n"
		"  {0}gb = fsub float {0}rgb1, {0}rgb2\n"
		"  {0}br = fsub float {0}rgb2, {0}rgb0\n"
		"  {0}rg = fsub float {0}rgb0, {0}rgb1\n"
		"  {0}diffgb = select i1 {0}green, float {0}br, float {0}rg\n"
		"  {0}diff = select i1 {0}red, float {0}gb, float {0}diffgb\n"
		"  {0}phasegb = select i1 {0}green, float 2.000000e+00, float 4.000000e+00\n"
		"  {0}phase = select i1 {0}red, float 0.000000e+00, float {0}phasegb\n"
		"  {0}ratio = fdiv float {0}diff, {0}denom\n"
		"  {0}sector = fadd float {0}ratio, {0}phase\n"
		"  {0}h0 = fdiv float {0}sector, 6.000000e+00\n"
		"  {0}h = fadd float {0}h0, {0}dh\n"
		"  {0}s0 = fdiv float {0}chroma, {0}peak\n"
		"  {0}s1 = fadd float {0}s0, {0}ds\n"
		"  {0}s = call float @dx.op.binary.f32(i32 35, float {0}s1, float 0.000000e+00)\n"
		"  {0}v0 = fadd float {0}high, {0}dv\n"
		"  {0}v = call float @dx.op.unary.f32(i32 7, float {0}v0)\n",
		prefix, shift);
	constexpr const char *offsets[] = {"0.000000e+00", "0x3FE5555560000000", "0x3FD5555560000000"};
	for (unsigned channel = 0; channel < 3; ++channel)
		code += std::format(
			"  {0}offset{1} = fadd float {0}h, {2}\n"
			"  {0}wrap{1} = call float @dx.op.unary.f32(i32 22, float {0}offset{1})\n"
			"  {0}wheel{1} = fmul float {0}wrap{1}, 6.000000e+00\n"
			"  {0}center{1} = fsub float {0}wheel{1}, 3.000000e+00\n"
			"  {0}dist{1} = call float @dx.op.unary.f32(i32 6, float {0}center{1})\n"
			"  {0}ramp{1} = fsub float {0}dist{1}, 1.000000e+00\n"
			"  {0}clamp{1} = call float @dx.op.unary.f32(i32 7, float {0}ramp{1})\n"
			"  {0}depth{1} = fsub float 1.000000e+00, {0}clamp{1}\n"
			"  {0}sat{1} = fmul float {0}depth{1}, {0}s\n"
			"  {0}component{1} = fsub float 1.000000e+00, {0}sat{1}\n"
			"  {0}corrected{1} = fmul float {0}component{1}, {0}v\n"
			"  {0}adjusted{1} = select i1 {0}adjusted, float {0}corrected{1}, float {0}rgb{1}\n",
			prefix, channel, offsets[channel]);
	return code;
}

static bool patch_texture_sample(std::string &text, const std::string &original, const Dx12ShaderInfo &shader, const PixelMapPatch &patch)
{
	constexpr std::string_view prefix_call = " = call %dx.types.ResRet.f32 @dx.op.sample";
	constexpr std::string_view handle_type = ", %dx.types.Handle ";
	auto at = shader_entry(original);
	if (at == original.npos)
		return false;
	const auto end = original.find("\n}", at);
	unsigned index = 0;
	while ((at = original.find(prefix_call, at)) < end) {
		const auto start = original.rfind('\n', at) + 1;
		const auto id = std::string_view(original).substr(start + 2, at - start - 2);
		const auto call_start = at;
		at += prefix_call.size();
		const auto suffix = std::string_view(original).substr(at);
		if (!suffix.starts_with("Bias.f32(i32 61,") && (patch.bias_only ||
		    (!suffix.starts_with(".f32(i32 60,") && !suffix.starts_with("Level.f32(i32 62,") &&
		     !suffix.starts_with("Grad.f32(i32 63,"))))
			continue;
		const auto parameter = original.find(handle_type, at);
		const auto newline = original.find('\n', at);
		if (parameter >= newline)
			return false;
		at = parameter + handle_type.size();
		const auto call = std::string_view(original).substr(call_start, at - call_start);
		const auto comma = original.find(',', at);
		if (comma >= newline)
			return false;
		const auto handle = original.substr(at, comma - at);
		const auto binding = original.find("\n  " + handle + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ");
		if (binding >= start)
			return false;
		unsigned slot;
		if (sscanf_s(original.c_str() + binding, "\n  %*s = call %%dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 %*u, i32 %u,", &slot) != 1 ||
		    slot >= std::size(shader.srv_dimension))
			return false;
		if (shader.srv_dimension[slot] != D3D_SRV_DIMENSION_TEXTURE2D || index++ != patch.sample_index)
			continue;

		// Earlier groups can insert lookups using the same game handle.
		const auto entry = shader_entry(text);
		const auto line = std::string_view(original).substr(start, newline + 1 - start);
		const auto instruction = text.find(line, entry);
		if (instruction >= text.find("\n}", entry))
			return false;
		const auto prefix = std::format("%zz_sample{}_", patch.sample_key());
		const auto insert = instruction + line.size();
		std::string code = std::format(
			"  {0}params = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {2}, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n"
			"  {0}flag = extractvalue %dx.types.ResRet.f32 {0}params, 0\n"
			"  {0}active = fcmp one float {0}flag, 0.000000e+00\n"
			"  {0}sample{3}%zz_d3dmigoto_t{4}{5}",
			prefix, patch.ini, patch.index, call, patch.mask, line.substr(comma - start));
		bool used = false;
		for (unsigned channel = 0; channel < 4; ++channel) {
			const auto extract = std::format(" = extractvalue %dx.types.ResRet.f32 {}, {}", id, channel);
			auto cursor = text.find(extract, insert);
			if (cursor == text.npos)
				continue;
			used = true;
			code += std::format(
				"  {0}original{1}{2}\n"
				"  {0}map{1} = extractvalue %dx.types.ResRet.f32 {0}sample, {1}\n", prefix, channel, extract);
			const auto select = std::format(" = select i1 {0}active, float {0}map{1}, float {0}original{1}", prefix, channel);
			do {
				text.replace(cursor, extract.size(), select);
				cursor = text.find(extract, cursor + select.size());
			} while (cursor != text.npos);
		}
		if (!used)
			return false;
		text.insert(insert, code);
		if (!text.contains("declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32("))
			text += "\ndeclare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32)\n";
		return true;
	}
	return false;
}

static bool patch_pixel_map(std::string &text, const std::string &original_shader, const Dx12ShaderInfo &shader,
		const PixelMapPatch &patch, size_t ordinal)
{
	if (patch.kind == PixelMapPatch::Kind::Sample)
		return patch_texture_sample(text, original_shader, shader, patch);
	std::vector<Dx12SignatureElement> inputs;
	if (!Dx12ReadSignature(shader.bytecode, shader.size, false, &inputs))
		return false;
	const auto reg = patch.automatic_uv() ? Dx12TexcoordRegister(inputs, 0) : patch.input;
	const auto uv = std::ranges::find(inputs, reg, &Dx12SignatureElement::reg);
	if (uv == inputs.end() || (uv->mask & 3) != 3 || uv->system_value != D3D_NAME_UNDEFINED ||
	    reg == UINT_MAX || std::ranges::count(inputs, reg, &Dx12SignatureElement::reg) != 1)
		return false;
	const auto entry = shader_entry(text);
	if (entry == text.npos)
		return false;
	const auto pos = text.find('\n', text.find('{', entry));
	if (pos == text.npos)
		return false;

	// Splitting a game block could invalidate a phi predecessor or move an alloca.
	// Material phis use only their own fetch and skip blocks as predecessors.
	bool guarded = patch.kind != PixelMapPatch::Kind::LegacyCutout && !text.contains(" = alloca ");
	for (auto phi = text.find(" = phi "); guarded && phi != text.npos; phi = text.find(" = phi ", phi + 1)) {
		const auto line = text.rfind('\n', phi);
		guarded = line != text.npos && std::string_view(text).substr(line + 1).starts_with("  %zz_map");
	}
	size_t at = pos + 1;
	while (std::string_view(text).substr(at).starts_with("  %zz_d3dmigoto_")) {
		at = text.find('\n', at);
		if (at == text.npos)
			return false;
		++at;
	}
	const bool color = patch.kind == PixelMapPatch::Kind::ColorShift;
	std::string sample;
	size_t end = text.npos;
	if (color) {
		end = text.find("\n}", at);
		auto cursor = shader_entry(original_shader);
		const auto original_end = original_shader.find("\n}", cursor);
		if (end == text.npos || original_end == text.npos)
			return false;
		unsigned index = 0;
		while (cursor < original_end) {
			const auto next = original_shader.find('\n', cursor);
			const auto line = std::string_view(original_shader).substr(cursor, next - cursor);
			cursor = next + 1;
			constexpr std::string_view call = " = call %dx.types.ResRet.f32 @dx.op.sample";
			const auto op = line.find(call);
			if (op == line.npos)
				continue;
			const auto suffix = line.substr(op + call.size());
			if (!suffix.starts_with(".f32(") && !suffix.starts_with("Level.f32(") &&
			    !suffix.starts_with("Bias.f32(") && !suffix.starts_with("Grad.f32("))
				continue;
			if (index++ != patch.sample_index)
				continue;
			if (!line.starts_with("  %") || line.find_first_not_of("0123456789", 3) != op)
				return false;
			const auto instruction = text.find(line, at);
			if (instruction >= end)
				return false;
			at = text.find('\n', instruction) + 1;
			sample = line.substr(2, op - 2);
			break;
		}
		if (sample.empty())
			return false;
	}
	const auto prefix = std::format("%zz_map{}_", ordinal);
	const auto input = uv - inputs.begin();
	auto literal = [](float value) { return std::format("0x{:016X}", std::bit_cast<uint64_t>(double(value))); };
	std::string code = std::format(
		"  {0}ini = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {2}, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n"
		"  {0}id = extractvalue %dx.types.ResRet.f32 {0}ini, {5}\n"
		"  {0}active = fcmp {4} float {0}id, {3}\n",
		prefix, patch.ini, patch.index, literal(patch.id), patch.blend ? "oge" : "oeq", color ? 3 : 0);
	const auto label = prefix.substr(1);
	if (guarded)
		code += std::format(
			"  br i1 {0}active, label {0}fetch, label {0}skip\n"
			"{1}skip:\n  br label {0}end\n"
			"{1}fetch:\n", prefix, label);
	code += std::format("  {}size = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle %zz_d3dmigoto_t{}, i32 0)\n",
		prefix, patch.mask);
	std::string merge;
	if (guarded)
		merge = std::format("  br label {}end\n{}end:\n", prefix, label);
	for (int axis : {0, 1})
		code += std::format(
			"  {0}uv{1} = call float @dx.op.loadInput.f32(i32 4, i32 {2}, i32 0, i8 {1}, i32 undef)\n"
			"  {0}frac{1} = call float @dx.op.unary.f32(i32 22, float {0}uv{1})\n"
			"  {0}n{1} = extractvalue %dx.types.Dimensions {0}size, {1}\n"
			"  {0}dim{1} = uitofp i32 {0}n{1} to float\n"
			"  {0}f{1} = fmul float {0}dim{1}, {0}frac{1}\n"
			"  {0}i{1} = fptoui float {0}f{1} to i32\n", prefix, axis, input);
	code += std::format(
		"  {0}mask = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {0}i0, i32 {0}i1, i32 undef, i32 undef, i32 undef, i32 undef)\n"
		"  {0}value = extractvalue %dx.types.ResRet.f32 {0}mask, {2}\n"
		"  {0}bound = icmp ne i32 {0}n0, 0\n"
		"  {0}enabled = and i1 {0}active, {0}bound\n",
		prefix, patch.mask, patch.channel);
	if (color || patch.kind == PixelMapPatch::Kind::Emission) {
		code += std::format(
			"  {0}nonzero = fcmp one float {0}value, 0.000000e+00\n"
			"  {0}lit = and i1 {0}enabled, {0}nonzero\n", prefix);
		if (guarded)
			merge += std::format("  {0}visible = phi i1 [ false, {0}skip ], [ {0}lit, {0}fetch ]\n", prefix);
		if ((color || patch.hsv || patch.blend || patch.signal) && !text.contains("declare float @dx.op.binary.f32("))
			text += "\ndeclare float @dx.op.binary.f32(i32, float, float)\n";
	}
	if (color) {
		std::string original;
		for (unsigned channel = 0; channel < 3; ++channel) {
			const auto extract = std::format(" = extractvalue %dx.types.ResRet.f32 {}, {}", sample, channel);
			original += std::format("  {}rgb{}{}\n", prefix, channel, extract);
			if (guarded)
				merge += std::format("  {0}color{1} = phi float [ {0}rgb{1}, {0}skip ], [ {0}adjusted{1}, {0}fetch ]\n", prefix, channel);
			const auto select = std::format(" = select i1 {0}{2}, float {0}{3}{1}, float {0}rgb{1}",
				prefix, channel, guarded ? "visible" : "lit", guarded ? "color" : "adjusted");
			auto cursor = text.find(extract, at);
			if (cursor >= end)
				return false;
			do {
				text.replace(cursor, extract.size(), select);
				end = end - extract.size() + select.size();
				cursor = text.find(extract, cursor + select.size());
			} while (cursor < end);
		}
		code = original + code + material_hsv(prefix, prefix + "ini");
	} else if (patch.kind == PixelMapPatch::Kind::Emission) {
		std::vector<Dx12SignatureElement> outputs;
		if (!Dx12ReadSignature(shader.bytecode, shader.size, true, &outputs))
			return false;
		if (patch.signal)
			code += std::format(
				"  {0}signal = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {2}, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n"
				"  {0}mode = extractvalue %dx.types.ResRet.f32 {0}signal, 3\n"
				"  {0}use_signal = fcmp one float {0}mode, 0.000000e+00\n"
				"  {0}max_signal = fcmp oeq float {0}mode, 2.000000e+00\n", prefix, patch.ini, patch.signal_index());
		for (unsigned channel = 0; channel < 3; ++channel) {
			code += std::format("  {0}{2}{1} = extractvalue %dx.types.ResRet.f32 {0}mask, {1}\n", prefix, channel, patch.signal ? "map" : "rgb");
			if (patch.signal)
				code += std::format(
					"  {0}signal{1} = extractvalue %dx.types.ResRet.f32 {0}signal, {1}\n"
					"  {0}signal_peak{1} = call float @dx.op.binary.f32(i32 35, float {0}map{1}, float {0}signal{1})\n"
					"  {0}source{1} = select i1 {0}max_signal, float {0}signal_peak{1}, float {0}signal{1}\n"
					"  {0}rgb{1} = select i1 {0}use_signal, float {0}source{1}, float {0}map{1}\n", prefix, channel);
		}
		if (patch.hsv) {
			code += std::format(
				"  {0}shift = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {2}, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n",
				prefix, patch.ini, patch.index + 1);
			code += material_hsv(prefix, prefix + "shift");
		}
		for (int slot : {static_cast<int>(patch.target), patch.bloom_target}) {
			if (slot < 0)
				continue;
			auto output = std::ranges::find_if(outputs, [&](const auto &element) {
				return element.index == static_cast<UINT>(slot) && !_stricmp(element.name, "SV_Target");
			});
			if (output == outputs.end())
				return false;
			const bool bloom = slot == patch.bloom_target;
			const auto name = bloom ? prefix + "bloom_" : prefix;
			if (bloom)
				code += std::format(
					"  {0}ini = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {2}, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n",
					name, patch.ini, patch.bloom_index());
			for (unsigned channel = 0; channel < (bloom ? 4u : 3u); ++channel) {
				const auto store = std::format("  call void @dx.op.storeOutput.f32(i32 5, i32 {}, i32 0, i8 {}, float ", output - outputs.begin(), channel);
				const auto start = text.find(store, at);
				if (start == text.npos || text.find(store, start + 1) != text.npos)
					return false;
				const auto value = start + store.size(), end = text.find(')', value);
				if (end == text.npos || end > text.find('\n', value))
					return false;
				const auto original = text.substr(value, end - value);
				text.replace(value, end - value, name + "out" + std::to_string(channel));
				code += std::format("  {0}gain{1} = extractvalue %dx.types.ResRet.f32 {0}ini, {2}\n",
					name, channel, bloom ? channel : channel + 1);
				if (channel < 3)
					code += std::format(
						"  {0}scale{1} = fmul float {0}gain{1}, {2}value\n"
						"  {0}hdr{1} = fmul float {2}{3}{1}, {0}scale{1}\n",
						name, channel, prefix, patch.hsv ? "adjusted" : "rgb");
				auto lit = name + (channel == 3 ? "gain" : "hdr") + std::to_string(channel);
				if (guarded) {
					merge += std::format("  {0}color{1} = phi float [ 0.000000e+00, {2}skip ], [ {3}, {2}fetch ]\n",
						name, channel, prefix, lit);
					lit = name + "color" + std::to_string(channel);
				}
				std::string result;
				if (patch.blend) {
					result += std::format(
						"  {0}max{1} = call float @dx.op.binary.f32(i32 35, float {2}, float {3})\n"
						"  {0}sum{1} = fadd float {2}, {3}\n"
						"  {0}peak{1} = select i1 {4}maximum, float {0}max{1}, float {2}\n"
						"  {0}mix{1} = select i1 {4}add, float {0}sum{1}, float {0}peak{1}\n",
						name, channel, lit, original, prefix);
					lit = name + "mix" + std::to_string(channel);
				}
				result += std::format("  {}out{} = select i1 {}{}, float {}, float {}\n",
					name, channel, prefix, guarded ? "visible" : "lit", lit, original);
				text.insert(start, result);
			}
		}
	} else {
		auto threshold = literal(patch.threshold);
		if (patch.kind == PixelMapPatch::Kind::Cutout) {
			threshold = prefix + "threshold";
			code += std::format("  {} = extractvalue %dx.types.ResRet.f32 {}ini, 1\n", threshold, prefix);
		}
		code += std::format(
			"  {0}below = fcmp olt float {0}value, {1}\n"
			"  {0}discard = and i1 {0}enabled, {0}below\n"
			"  call void @dx.op.discard(i32 82, i1 {0}discard)\n", prefix, threshold);
		if (!text.contains("declare void @dx.op.discard("))
			text += "\ndeclare void @dx.op.discard(i32, i1)\n";
	}
	if (patch.blend)
		merge += std::format(
			"  {0}maximum = fcmp oeq float {0}id, 2.000000e+00\n"
			"  {0}add = fcmp oeq float {0}id, 3.000000e+00\n", prefix);
	text.insert(at, code + merge);
	if (!text.contains("%dx.types.Dimensions = type"))
		text.insert(entry, "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n");
	for (std::string_view declaration : {
		"declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32)",
		"declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)",
		"declare float @dx.op.unary.f32(i32, float)" }) {
		if (!text.contains(declaration.substr(0, declaration.find('('))))
			text += std::format("\n{}\n", declaration);
	}
	return true;
}

static bool local_id(const std::string &line, size_t at, size_t *end, std::string *key)
{
	size_t pos = at + 1;
	if (at >= line.size() || line[at] != '%' || pos >= line.size())
		return false;
	if (isdigit((unsigned char)line[pos])) {
		while (pos < line.size() && isdigit((unsigned char)line[pos]))
			pos++;
		*key = "n" + line.substr(at + 1, pos - at - 1);
	} else if (line.compare(pos, 3, "zz_") == 0) {
		pos += 3;
		while (pos < line.size() && (isalnum((unsigned char)line[pos]) || line[pos] == '_' || line[pos] == '.'))
			pos++;
		*key = "z" + line.substr(at + 1, pos - at - 1);
	} else {
		return false;
	}
	*end = pos;
	return true;
}

static void map_local_ids(const std::string &line, std::map<std::string, unsigned> *ids, unsigned *next)
{
	size_t pos = line.find_first_not_of(" \t"), end;
	std::string key;
	if (pos == std::string::npos || !local_id(line, pos, &end, &key))
		return;
	pos = line.find_first_not_of(" \t", end);
	if (pos == std::string::npos || line[pos] != '=')
		return;
	if (!ids->count(key))
		(*ids)[key] = (*next)++;
}

// DXC's textual assembler requires consecutive numeric IDs. `%zz_*` in a
// replacement is a local SSA placeholder; this pass renumbers it together
// with the existing values and basic blocks after insertion.
static bool renumber_ids(std::string *text, std::string *why)
{
	std::vector<std::string> lines;
	for (size_t start = 0, end; start < text->size(); start = end + 1) {
		end = text->find('\n', start);
		if (end == std::string::npos)
			end = text->size();
		lines.push_back(text->substr(start, end - start));
	}

	for (size_t first = 0; first < lines.size(); first++) {
		if (lines[first].compare(0, 7, "define "))
			continue;
		size_t last = first + 1;
		while (last < lines.size() && lines[last] != "}")
			last++;
		if (last == lines.size()) {
			*why = "a DXIL function body is not closed";
			return false;
		}

		std::map<std::string, unsigned> ids;
		unsigned next = 0;
		// Numeric arguments precede the unnamed entry block in DXIL's value numbering.
		size_t header_end = lines[first].find('{');
		for (size_t at = lines[first].find('@'); header_end != std::string::npos && at < header_end;) {
			at = lines[first].find('%', at + 1);
			if (at == std::string::npos || at >= header_end)
				break;
			size_t end = at + 1;
			std::string key;
			if (local_id(lines[first], at, &end, &key) && !ids.count(key))
				ids[key] = next++;
			at = (std::max)(at + 1, end);
		}
		unsigned entry_block = next++;
		ids["n" + std::to_string(entry_block)] = entry_block;
		for (size_t line = first + 1; line < last; line++) {
			size_t label = lines[line].find("; <label>:");
			if (label != std::string::npos) {
				const char *begin = lines[line].c_str() + label + 10;
				if (isdigit((unsigned char)*begin)) {
					unsigned old = (unsigned)strtoul(begin, NULL, 10);
					std::string key = "n" + std::to_string(old);
					if (!ids.count(key))
						ids[key] = next++;
				}
			}
			map_local_ids(lines[line], &ids, &next);
		}

		for (size_t line = first; line <= last; line++) {
			std::string result;
			for (size_t at = 0; at < lines[line].size();) {
				if (lines[line][at] == ';' && lines[line].compare(at, 10, "; <label>:") == 0) {
					result.append(lines[line], at, 10);
					at += 10;
					size_t end = at;
					while (end < lines[line].size() && isdigit((unsigned char)lines[line][end]))
						end++;
					std::string key = "n" + lines[line].substr(at, end - at);
					auto found = ids.find(key);
					result += found == ids.end() ? lines[line].substr(at, end - at) : std::to_string(found->second);
					at = end;
					continue;
				}
				size_t end;
				std::string key;
				if (local_id(lines[line], at, &end, &key)) {
					auto found = ids.find(key);
					result += found == ids.end() ? lines[line].substr(at, end - at) : "%" + std::to_string(found->second);
					at = end;
				} else {
					result += lines[line][at++];
				}
			}
			lines[line].swap(result);
		}
		first = last;
	}

	text->clear();
	for (const std::string &line : lines)
		*text += line + "\n";
	return true;
}

static bool group_matches_stage(const ShaderRegexGroup *group, const Dx12ShaderInfo *shader)
{
	const char *stage = dx12_stage_names[shader->stage];
	size_t length = strlen(stage);
	return std::any_of(group->shader_models.begin(), group->shader_models.end(), [&](const std::string &model) {
		return model.compare(0, length, stage) == 0 && model.size() > length && model[length] == '_';
	});
}

struct CacheEntry {
	std::once_flag ready;
	std::atomic<bool> complete{};
	std::optional<ShaderCache::File> loaded_from;
	std::unique_ptr<CacheEntry> retry;
	DxilPatchOutcome outcome = DxilPatchOutcome::NO_MATCH;
	Dx12ShaderInfo shader = {};
	UINT64 added_srv[2] = {};
	std::vector<BYTE> bytecode;
	std::vector<std::wstring> groups;
};

// Keyed by the ShaderRegex hash as well: a draw may hold an entry of the
// configuration before a reload until DxilForgetOldPatches
static std::map<std::tuple<UINT64, uint32_t, int, MaterialSlots>, CacheEntry> cache;
static std::mutex cache_mutex;

} // namespace

static void patch_bindings(DxilPatched *patched)
{
	for (auto group : patched->groups) {
		for (const DxilDeclaration &declaration : group->dxil_declarations) {
			if (declaration.sampler)
				patched->samplers |= 1u << declaration.reg;
			else if (declaration.uav)
				patched->uav |= 1ull << declaration.reg;
			else {
				patched->srv[declaration.reg / 64] |= 1ull << (declaration.reg % 64);
				patched->srv_dimension[declaration.reg] = (BYTE)declaration.dimension;
			}
		}
	}
}

static DxilPatchOutcome inspect_patch(DxilPatched *patched, std::string *why);

static DxilPatchOutcome DxilPatchShader(const Dx12ShaderInfo *shader, const std::vector<const ShaderRegexGroup*> &groups,
		DxilPatched *patched, std::string *why)
{
	std::string original, text, errors;
	if (!Dx12DxcDisassemble(shader->bytecode, shader->size, &original, &errors)) {
		*why = "could not be disassembled: " + errors;
		return DxilPatchOutcome::FAILED;
	}
	original.erase(std::remove(original.begin(), original.end(), '\r'), original.end());
	text = original;

	std::string declaration_failure, pattern_failure;
	ShaderRegexScratch scratch;
	bool atlas_patched = false;
	bool emission_patched = false;
	for (const ShaderRegexGroup *group : groups) {
		const bool emission = group->pixel_map && group->pixel_map->kind == PixelMapPatch::Kind::Emission;
		if (emission && emission_patched)
			continue;
		std::string saved = text;
		bool match = true;

		if (group->dxil_atlas && (atlas_patched || !PatchDxilAtlas(&text, shader_entry(text), *group->dxil_atlas)))
			continue;
		for (const DxilDeclaration &declaration : group->dxil_declarations) {
			std::string declaration_error;
			if (!add_declaration(&text, declaration, &declaration_error)) {
				text = saved;
				declaration_failure = declaration_error;
				match = false;
				break;
			}
		}
		if (!match)
			continue;

		if (group->pixel_map && !patch_pixel_map(text, original, *shader, *group->pixel_map, patched->groups.size())) {
			text = saved;
			continue;
		}
		for (const auto &entry : group->dxil_patterns) {
			const ShaderRegexPattern &pattern = entry.second;
			match = pattern.do_replace ? pattern.patch_with(&text, pattern.replace, scratch) : pattern.matches(text, scratch);
			if (!match) {
				if (pattern_failure.empty())
					pattern_failure = "unmatched " + std::string(entry.first.begin(), entry.first.end());
				break;
			}
		}
		if (!match) {
			text = saved;
			continue;
		}
		atlas_patched |= bool(group->dxil_atlas);
		emission_patched |= emission;
		patched->groups.push_back(group);
	}

	if (patched->groups.empty())
		if (!declaration_failure.empty()) {
			*why = declaration_failure;
			return DxilPatchOutcome::FAILED;
		} else {
			*why = pattern_failure;
			return DxilPatchOutcome::NO_MATCH;
		}
	if (text == original)
		return DxilPatchOutcome::MATCH;
	patch_bindings(patched);
	// A replacement can write an existing game UAV without declaring a new
	// one, so the release guard must cover the original shader as well.
	if (patched->uav || shader->has_uav || !shader->reflected) {
		*why = "writable DXIL UAVs are not enabled in this build";
		return DxilPatchOutcome::FAILED;
	}
	// ResourceDescriptorHeap/SamplerDescriptorHeap access has no ordinary
	// binding metadata that can prove whether a dynamically selected resource
	// is writable. Refuse to patch such shaders conservatively.
	if (text.find("dx.op.createHandleFromHeap") != std::string::npos
	    || text.find("dx.op.createHandleForLib") != std::string::npos) {
		*why = "directly indexed DXIL descriptor heaps are not enabled in this build";
		return DxilPatchOutcome::FAILED;
	}
	if (!renumber_ids(&text, why))
		return DxilPatchOutcome::FAILED;
	if (!Dx12DxcAssemble(text, &patched->bytecode, &errors)) {
		*why = "could not be assembled or validated: " + errors;
		return DxilPatchOutcome::FAILED;
	}
	return inspect_patch(patched, why);
}

static DxilPatchOutcome inspect_patch(DxilPatched *patched, std::string *why)
{
	// DxilPattern.Replace can alter resources without InsertDeclarations.
	// Inspect the validated container even when it came from disk.
	Dx12ShaderInfo final_info = {};
	bool no_heap_handles = false;
	if (!Dx12ReflectShaderResources(patched->bytecode.data(), patched->bytecode.size(), &final_info, &no_heap_handles)
	    || final_info.has_uav) {
		patched->bytecode.clear();
		*why = "the patched shader has a writable UAV or could not be reflected";
		return DxilPatchOutcome::FAILED;
	}
	if (!no_heap_handles) {
		std::string assembled, errors;
		if (!Dx12DxcDisassemble(patched->bytecode.data(), patched->bytecode.size(), &assembled, &errors)) {
			patched->bytecode.clear();
			*why = "the patched shader could not be inspected: " + errors;
			return DxilPatchOutcome::FAILED;
		}
		if (assembled.contains("dx.op.createHandleFromHeap") || assembled.contains("dx.op.createHandleForLib")) {
			patched->bytecode.clear();
			*why = "the patched shader directly indexes a descriptor heap";
			return DxilPatchOutcome::FAILED;
		}
	}
	ID3D12ShaderReflection *reflection = NULL;
	if (!Dx12DxcReflect(patched->bytecode.data(), patched->bytecode.size(), &reflection)) {
		patched->bytecode.clear();
		*why = "the patched shader requirements could not be reflected";
		return DxilPatchOutcome::FAILED;
	}
	UINT64 requirements = reflection->GetRequiresFlags();
	D3D12_SHADER_DESC desc;
	if (SUCCEEDED(reflection->GetDesc(&desc))) {
		for (UINT i = 0; i < desc.BoundResources; i++) {
			D3D12_SHADER_INPUT_BIND_DESC bind;
			if (FAILED(reflection->GetResourceBindingDesc(i, &bind)) || bind.Space)
				continue;
			if (bind.Type != D3D_SIT_STRUCTURED && bind.Type != D3D_SIT_BYTEADDRESS
			    && bind.Type != D3D_SIT_TBUFFER && !(bind.Type == D3D_SIT_TEXTURE && bind.Dimension == D3D_SRV_DIMENSION_BUFFER))
				continue;
			for (UINT slot = bind.BindPoint; slot < 128 && slot - bind.BindPoint < max(1u, bind.BindCount); slot++) {
				patched->srv_dimension[slot] = D3D12_SRV_DIMENSION_BUFFER;
				patched->srv_buffer[slot] = Dx12BufferBinding(bind.Type, bind.ReturnType, bind.NumSamples);
			}
		}
	}
	reflection->Release();
	if (requirements & (D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING
	    | D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING)) {
		patched->bytecode.clear();
		*why = "the patched shader directly indexes a descriptor heap";
		return DxilPatchOutcome::FAILED;
	}
	return DxilPatchOutcome::PATCHED;
}

void DxilForgetOldPatches()
{
	std::lock_guard<std::mutex> guard(cache_mutex);

	for (auto i = cache.begin(); i != cache.end();) {
		if (std::get<1>(i->first) != shader_regex_hash || std::get<2>(i->first) != G->IniParamsReg)
			i = cache.erase(i);
		else
			++i;
	}
}

bool DxilRetryCachedShader(const Dx12ShaderInfo *original, const Dx12ShaderInfo *patched)
{
	std::optional<ShaderCache::File> file;
	CacheEntry *cached;
	MaterialSlots materials;
	{
		std::lock_guard guard(cache_mutex);
		auto found = cache.lower_bound({ original->hash, shader_regex_hash, G->IniParamsReg, {} });
		for (;; ++found) {
			if (found == cache.end())
				return false;
			const auto &[hash, config, reg, slots] = found->first;
			if (hash != original->hash || config != shader_regex_hash || reg != G->IniParamsReg)
				return false;
			if (&found->second.shader == patched) {
				materials = slots;
				break;
			}
		}
		if (!found->second.loaded_from)
			return false;
		cached = &found->second;
		file.swap(cached->loaded_from);
		// A draw scope may still refer to the original bytecode.
		cached->retry = std::make_unique<CacheEntry>();
	}
	// The PSO can fail for reasons unrelated to the shader, such as an incompatible layout.
	if (DxilGameShader(original, DxilPatchUse::Draw, nullptr, materials) && cached->bytecode == cached->retry->bytecode)
		return false;
	if (G->dx12_cache_patched_shaders)
		file->discard();
	return true;
}

static const CacheEntry *dxil_patch(const Dx12ShaderInfo *shader, DxilPatchUse use, MaterialSlots materials)
{
	if (!shader_regex_dxil_groups || !shader || (!shader->dxil &&
	    (!materials.any() || shader->stage != DX12_STAGE_PS || shader->has_uav || !shader->reflected)))
		return NULL;
	CacheEntry *entry;
	bool retry;
	{
		std::lock_guard guard(cache_mutex);
		auto &first = cache[{ shader->hash, shader_regex_hash, G->IniParamsReg, materials }];
		retry = bool(first.retry);
		entry = retry ? first.retry.get() : &first;
	}
	bool reused = true;
	const auto start = entry->complete.load(std::memory_order_relaxed) ? 0 : ShaderStats::now();
	std::call_once(entry->ready, [&] {
		reused = false;
		if (!shader->bytecode || !shader->size)
			return;
		std::vector<const ShaderRegexGroup*> candidates;
		ShaderRegexScratch scratch;
		for (const auto &item : shader_regex_groups) {
			const ShaderRegexGroup *group = &item.second;
			if (!shader->dxil && (!group->pixel_map || group->pixel_map->kind == PixelMapPatch::Kind::LegacyCutout))
				continue;
			if (!group->dxil() || !group_matches_stage(group, shader))
				continue;
			if (group->pixel_map) {
				const auto &patch = *group->pixel_map;
				if (patch.kind != PixelMapPatch::Kind::LegacyCutout && !materials.contains(patch.mask))
					continue;
				if (!shader->declarations || !group->patterns.begin()->second.matches(*shader->declarations, scratch) ||
				    (shader->srv[patch.ini / 64] & (1ull << (patch.ini % 64))) ||
				    (shader->srv[patch.mask / 64] & (1ull << (patch.mask % 64))) ||
				    (patch.bloom_target >= 0 && !patch.supports_bloom(shader->bytecode, shader->size)))
					continue;
			} else if (group->dxil_atlas ? !DxilAtlasMatches(*group->dxil_atlas, *shader)
			    : group->dx12_match ? !group->dx12_matches(shader) : !group->patterns.empty())
				continue;
			candidates.push_back(group);
		}
		if (candidates.empty())
			return;
		ShaderStats::Timer first_use(use == DxilPatchUse::Prepare ? ShaderStats::dxil_prepare :
			use == DxilPatchUse::Link ? ShaderStats::dxil_link : ShaderStats::dxil_draw);
		Dx12ShaderTimer processing(dx12_shader_stats.processing);
		DxilPatched patched;
		std::string why;
		DxilPatchCache disk(*shader, candidates);
		bool hit = false;
		if (!retry && disk.file) {
			Dx12ShaderTimer timer(dx12_shader_stats.cache_load);
			hit = disk.load(entry->outcome, patched);
			if (hit && entry->outcome == DxilPatchOutcome::PATCHED) {
				patch_bindings(&patched);
				hit = !patched.uav && !shader->has_uav && shader->reflected
					&& Dx12DxcValidate(patched.bytecode)
					&& inspect_patch(&patched, &why) == DxilPatchOutcome::PATCHED;
				if (hit)
					entry->loaded_from = std::move(disk.file);
			}
			if (hit)
				ShaderStats::disk_hits.add();
			if (hit && timer.active())
				dx12_shader_stats.hits.fetch_add(1, std::memory_order_relaxed);
		}
		if (!hit) {
			patched = {};
			{
				ShaderStats::Timer patch_timer(ShaderStats::patch);
				Dx12ShaderTimer timer(dx12_shader_stats.patch);
				if (shader->dxil) {
					entry->outcome = DxilPatchShader(shader, candidates, &patched, &why);
				} else {
					patched.groups = candidates;
					if (!PatchMaterialDxbc(*shader, patched.groups, patched.bytecode)) {
						why = "the material patch could not be applied to the DXBC shader";
						entry->outcome = DxilPatchOutcome::FAILED;
					} else if (patched.groups.empty()) {
						entry->outcome = DxilPatchOutcome::NO_MATCH;
					} else {
						patch_bindings(&patched);
						entry->outcome = DxilPatchOutcome::PATCHED;
					}
				}
			}
			if (!retry && disk.file && entry->outcome != DxilPatchOutcome::FAILED)
				disk.save(patched);
		}
		if (entry->outcome == DxilPatchOutcome::FAILED && G->dx12_dump_hashes)
			Dx12DumpNote("DXIL ShaderRegex patch failed for %016llx: %s\n", shader->hash, why.c_str());
		if (entry->outcome == DxilPatchOutcome::PATCHED && G->dx12_dump_hashes)
			Dx12DumpNote("DXIL ShaderRegex patch succeeded for %016llx\n", shader->hash);
		if (entry->outcome != DxilPatchOutcome::FAILED)
			for (const ShaderRegexGroup *group : patched.groups)
				entry->groups.push_back(group->ini_section);
		if (entry->outcome == DxilPatchOutcome::PATCHED) {
			entry->bytecode.swap(patched.bytecode);
			entry->shader = *shader;
			entry->shader.hash = fnv_64_buf(entry->bytecode.data(), entry->bytecode.size());
			entry->shader.size = (UINT32)entry->bytecode.size();
			entry->shader.bytecode = entry->bytecode.data();
			entry->shader.uav |= patched.uav;
			entry->shader.samplers |= patched.samplers;
			// A declaration of a register the game's shader has only names it
			entry->added_srv[0] = patched.srv[0] & ~shader->srv[0];
			entry->added_srv[1] = patched.srv[1] & ~shader->srv[1];
			for (UINT reg = 0; reg < 64; reg++)
				if (patched.uav & 1ull << reg)
					entry->shader.uav_dimension[reg] = D3D12_UAV_DIMENSION_BUFFER;
			for (UINT reg = 0; reg < 128; reg++) {
				if (patched.srv_dimension[reg] == D3D12_SRV_DIMENSION_BUFFER) {
					entry->shader.srv_dimension[reg] = patched.srv_dimension[reg];
					entry->shader.srv_buffer[reg] = patched.srv_buffer[reg];
				}
				if (patched.srv[reg / 64] & 1ull << (reg % 64)) {
					entry->shader.srv[reg / 64] |= 1ull << (reg % 64);
					entry->shader.srv_dimension[reg] = patched.srv_dimension[reg];
				}
			}
		}
	});

	if (!reused)
		entry->complete.store(true, std::memory_order_relaxed);
	else if (start)
		ShaderStats::dxil_wait.elapsed(start);
	if (reused && entry->outcome != DxilPatchOutcome::FAILED)
		ShaderStats::memory_hits.add();
	return entry;
}

std::span<const std::wstring> DxilMatchedGroups(const Dx12ShaderInfo *shader)
{
	const auto *entry = dxil_patch(shader, DxilPatchUse::Link, {});
	if (!entry)
		return {};
	return entry->groups;
}

const Dx12ShaderInfo* DxilGameShader(const Dx12ShaderInfo *shader, DxilPatchUse use, const UINT64 **added_srv, MaterialSlots materials)
{
	const auto *entry = dxil_patch(shader, use, materials);
	if (!entry)
		return nullptr;
	if (added_srv)
		*added_srv = entry->added_srv;
	return entry->outcome == DxilPatchOutcome::PATCHED ? &entry->shader : NULL;
}
