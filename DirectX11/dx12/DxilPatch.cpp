#include "../ShaderRecords.h"
#include "DxilPatch.h"
#include "../ShaderStats.h"
#include "../RenderTrace.h"
#include "../ShaderPatch.h"
#include "../DxbcAssembly.h"
#include <ranges>
#include <wrl/client.h>
#include <unordered_map>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

#include "Dxc.h"
#include "DxilAtlas.h"
#include "DxilControlFlow.h"
#include "DxilPatchCache.h"
#include "DrawPath.h"
#include "HashDump.h"
#include "util.h"
#include "../globals.h"

static bool named_block(std::string_view line)
{
	return DxbcAssembly::trim(line.substr(0, line.find(';'))).ends_with(':');
}

size_t DxilBodyStart(std::string_view text, size_t entry)
{
	auto newline = text.find('\n', text.find('{', entry));
	if (newline == text.npos)
		return text.npos;
	auto first = newline + 1;
	auto end = text.find('\n', first);
	if (end == text.npos)
		return text.npos;
	// DXBC conversion can give the first basic block an explicit LLVM label.
	auto line = text.substr(first, end - first);
	if (named_block(line))
		first = end + 1;
	while (text.substr(first).starts_with("  %zz_")) {
		auto last = text.find('\n', first);
		if (last == text.npos)
			return text.npos;
		if (!text.substr(first, last - first).contains(" = call %dx.types.Handle @dx.op.createHandle("))
			break;
		first = last + 1;
	}
	return first;
}

namespace {

static std::string metadata_line(const std::string &text, unsigned id, size_t start_at = 0)
{
	std::string key = "!" + std::to_string(id) + " = ";
	size_t start = text.find(key, start_at), end;
	if (start == std::string::npos && start_at)
		start = text.find(key);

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

static unsigned next_metadata_id(const std::string &text)
{
	unsigned next = 0;
	for (size_t at = 0; (at = text.find('!', at)) != text.npos; ++at)
		if (at + 1 < text.size() && isdigit((unsigned char)text[at + 1]))
			next = (std::max)(next, (unsigned)strtoul(text.c_str() + at + 1, nullptr, 10) + 1);
	return next;
}

static bool initialize_resources(std::string &text)
{
	auto root = text.find("!dx.entryPoints = !{");
	auto function = text.find("define ");
	if (root == text.npos || function >= root || text.contains("!dx.resources") || text.contains("@dx.op.createHandle"))
		return false;
	auto entries = metadata_refs(text.substr(root, text.find('\n', root) - root));
	if (entries.size() != 1)
		return false;
	auto entry = metadata_line(text, entries.front());
	auto properties = entry.rfind(", ");
	if (properties == entry.npos || !std::string_view(entry).substr(0, properties).ends_with(", null"))
		return false;
	auto id = "!" + std::to_string(next_metadata_id(text));
	text.replace(text.find(entry) + properties - 4, 4, id);
	text += "\n!dx.resources = !{" + id + "}\n" + id + " = !{null, null, null, null}\n";
	if (!text.contains("%dx.types.Handle = type"))
		text.insert(function, "%dx.types.Handle = type { i8* }\n");
	text.insert(text.find("define "), "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1)\n\n");
	return true;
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
	case D3D_SRV_DIMENSION_TEXTURECUBE: kind = 5; type_name = "TextureCube"; break;
	case D3D_SRV_DIMENSION_TEXTURE2DARRAY: kind = 7; type_name = "Texture2DArray"; break;
	case D3D_SRV_DIMENSION_BUFFER: kind = 10; type_name = "Buffer"; break;
	default: kind = 2; type_name = "Texture2D"; break;
	}
	bool has_srv_table = false;

	root_start = text->find("!dx.resources = !{");
	if (root_start == text->npos && initialize_resources(*text))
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
	resources_line = metadata_line(*text, resources_id, root_start);
	pos = resources_line.find("!{");
	first_srv = pos == std::string::npos ? pos : resources_line.find_first_not_of(" \t", pos + 2);
	if (first_srv == std::string::npos) {
		*why = "the DXIL resource list is malformed";
		return false;
	}
	if (resources_line[first_srv] == '!' && first_srv + 1 < resources_line.size()
	    && isdigit((unsigned char)resources_line[first_srv + 1])) {
		srv_list_id = (unsigned)strtoul(resources_line.c_str() + first_srv + 1, NULL, 10);
		srv_line = metadata_line(*text, srv_list_id, root_start);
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
		std::string entry = metadata_line(*text, id, root_start);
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

	unsigned new_id = next_metadata_id(*text);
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
		properties_id = next_metadata_id(*text);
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

static bool add_aux_resource(std::string *text, unsigned reg, bool sampler, unsigned *range_id, std::string *why, bool existing_only = false)
{
	const auto root_start = text->find("!dx.resources = !{");
	size_t pos = root_start, end;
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
	resources = metadata_line(*text, resources_id, root_start);
	pos = resources.find("!{");
	for (unsigned field = 0; field < (sampler ? 3u : 1u) && pos != std::string::npos; field++)
		pos = resources.find(',', pos + 1);
	if (pos == std::string::npos || (pos = resources.find_first_not_of(" \t", pos + 1)) == std::string::npos)
		goto malformed;
	if (resources[pos] == '!' && pos + 1 < resources.size() && isdigit((unsigned char)resources[pos + 1])) {
		table_id = (unsigned)strtoul(resources.c_str() + pos + 1, NULL, 10);
		table = metadata_line(*text, table_id, root_start);
		if (table.empty())
			goto malformed;
		has_table = true;
		entries = metadata_refs(table);
	} else if (resources.compare(pos, 4, "null")) {
		goto malformed;
	}
	for (unsigned id : entries) {
		std::vector<unsigned> fields = metadata_i32(metadata_line(*text, id, root_start));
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
	if (existing_only)
		return false;
	next_id = next_metadata_id(*text);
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

static bool add_handle(std::string *text, unsigned reg, unsigned range_id, bool uav, bool sampler, std::string *why,
		std::string name = {})
{
	if (name.empty())
		name = std::string("%zz_d3dmigoto_") + (sampler ? "s" : uav ? "u" : "t") + std::to_string(reg);
	if (text->find(name + " =") != std::string::npos)
		return true;
	const size_t start = shader_entry(*text);
	if (start == std::string::npos) {
		*why = "the DXIL entry point was not found";
		return false;
	}
	const size_t body = DxilBodyStart(*text, start);
	if (body == std::string::npos) {
		*why = "the DXIL entry point body is malformed";
		return false;
	}
	text->insert(body, "  " + name + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + (sampler ? "3" : uav ? "1" : "0") + ", i32 "
		+ std::to_string(range_id) + ", i32 " + std::to_string(reg) + ", i1 false)\n");
	return true;
}

static bool add_declaration(std::string *text, DxilDeclaration declaration, std::string *why, std::span<const Dx12RawRead> reads)
{
	unsigned range_id;
	std::string name;
	if (declaration.raw_read) {
		auto binding = std::ranges::find(reads, declaration.reg, &Dx12RawRead::uav);
		if (binding == reads.end())
			return false;
		name = "%zz_raw_u" + std::to_string(declaration.reg);
		if (text->contains(name + " ="))
			return true;
		declaration.reg = binding->srv;
	}
	if (declaration.uav || declaration.sampler ? !add_aux_resource(text, declaration.reg, declaration.sampler, &range_id, why)
	                    : !add_srv(text, declaration, &range_id, why))
		return false;
	return add_handle(text, declaration.reg, range_id, declaration.uav, declaration.sampler, why, std::move(name));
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

static bool select_sample(std::string &text, size_t insert, std::string_view id, const std::string &prefix, std::string code,
	const std::string &previous = {})
{
	auto selection = [](const std::string &name, unsigned channel) {
		return std::format(" = select i1 {0}active, float {0}map{1}, float {0}original{1}", name, channel);
	};
	if (!previous.empty()) {
		// The previous layer's channel extracts must dominate the new fallback.
		auto last = text.rfind("\n  " + previous + "map", text.find("\n}", insert));
		if (last == text.npos || last < insert)
			return false;
		insert = text.find('\n', last + 1) + 1;
	}
	auto end = text.find("\n}", insert);
	if (end == text.npos)
		return false;
	bool used = false;
	for (unsigned channel = 0; channel < 4; ++channel) {
		const auto extract = previous.empty() ? std::format(" = extractvalue %dx.types.ResRet.f32 {}, {}", id, channel) :
			selection(previous, channel);
		auto cursor = text.find(extract, insert);
		if (cursor >= end)
			continue;
		used = true;
		code += std::format(
			"  {0}original{1}{2}\n"
			"  {0}map{1} = extractvalue %dx.types.ResRet.f32 {0}sample, {1}\n", prefix, channel, extract);
		const auto select = selection(prefix, channel);
		do {
			text.replace(cursor, extract.size(), select);
			end = end - extract.size() + select.size();
			cursor = text.find(extract, cursor + select.size());
		} while (cursor < end);
	}
	if (!used)
		return false;
	text.insert(insert, code);
	return true;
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
		if (!select_sample(text, insert, id, prefix, std::move(code)))
			return false;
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
	    uv->component_type != D3D_REGISTER_COMPONENT_FLOAT32 || reg >= shader.input_rows.size() ||
	    shader.input_rows[reg].id == UINT8_MAX || std::ranges::count(inputs, reg, &Dx12SignatureElement::reg) != 1)
		return false;
	const auto entry = shader_entry(text);
	if (entry == text.npos)
		return false;
	auto at = DxilBodyStart(text, entry);
	if (at == text.npos)
		return false;

	// Splitting a game block could invalidate a phi predecessor or move an alloca.
	// Material phis use only their own fetch and skip blocks as predecessors.
	bool guarded = patch.kind != PixelMapPatch::Kind::LegacyCutout && !text.contains(" = alloca ");
	for (auto phi = text.find(" = phi "); guarded && phi != text.npos; phi = text.find(" = phi ", phi + 1)) {
		const auto line = text.rfind('\n', phi);
		guarded = line != text.npos && std::string_view(text).substr(line + 1).starts_with("  %zz_map");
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
	const auto input = shader.input_rows[reg];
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
			"  {0}uv{1} = call float @dx.op.loadInput.f32(i32 4, i32 {2}, i32 {3}, i8 {1}, i32 undef)\n"
			"  {0}frac{1} = call float @dx.op.unary.f32(i32 22, float {0}uv{1})\n"
			"  {0}n{1} = extractvalue %dx.types.Dimensions {0}size, {1}\n"
			"  {0}dim{1} = uitofp i32 {0}n{1} to float\n"
			"  {0}f{1} = fmul float {0}dim{1}, {0}frac{1}\n"
			"  {0}i{1} = fptoui float {0}f{1} to i32\n", prefix, axis, input.id, input.row);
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
			if (static_cast<size_t>(slot) >= shader.target_ids.size() || !shader.target_ids[slot])
				return false;
			const bool bloom = slot == patch.bloom_target;
			const auto name = bloom ? prefix + "bloom_" : prefix;
			if (bloom)
				code += std::format(
					"  {0}ini = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0, i32 {2}, i32 undef, i32 undef, i32 undef, i32 undef, i32 undef)\n",
					name, patch.ini, patch.bloom_index());
			for (unsigned channel = 0; channel < (bloom ? 4u : 3u); ++channel) {
				const auto store = std::format("  call void @dx.op.storeOutput.f32(i32 5, i32 {}, i32 0, i8 {}, float ", *shader.target_ids[slot], channel);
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

static void map_local_ids(const std::string &line, std::unordered_map<std::string, unsigned> *ids, unsigned *next)
{
	size_t pos = line.find_first_not_of(" \t"), end;
	std::string key;
	if (pos == std::string::npos || !local_id(line, pos, &end, &key))
		return;
	pos = line.find_first_not_of(" \t", end);
	if (pos == std::string::npos || line[pos] != '=')
		return;
	if (ids->try_emplace(std::move(key), *next).second)
		++(*next);
}

// The DXBC converter places the immediate constant buffer in address space 5.
// DXC emits an internal constant array in the default address space.
static void lower_immediate_buffer(std::vector<std::string> &lines)
{
	constexpr std::string_view space = " addrspace(5)";
	std::set<std::string, std::less<>> pointers;
	for (auto &line : lines) {
		if (line.starts_with("define "))
			pointers.clear();
		auto pos = line.find(space);
		if (pos == line.npos)
			continue;
		std::string_view instruction = DxbcAssembly::trim(line);
		if (!instruction.starts_with("@dx.icb = internal addrspace(5) constant [")) {
			auto eq = instruction.find(" = ");
			if (eq == instruction.npos || !instruction.starts_with('%'))
				continue;
			auto rhs = instruction.substr(eq + 3);
			if (rhs.starts_with("getelementptr ") && rhs.contains("addrspace(5)* @dx.icb,")) {
				pointers.emplace(instruction.substr(0, eq));
			} else if (rhs.starts_with("load ")) {
				auto pointer = rhs.find("* %");
				if (pointer == rhs.npos)
					continue;
				auto operand = rhs.substr(pointer + 2);
				if (!pointers.contains(operand.substr(0, operand.find(','))))
					continue;
			} else
				continue;
		}
		line.erase(pos, space.size());
	}
}

// Converted DXBC can omit the target triple and retain dead register intrinsics
// or an immediate constant buffer after scalarization. DXC rejects both on reassembly.
static void normalize_converted_dxil(std::string_view text, std::vector<std::string> &lines)
{
	std::unordered_map<std::string_view, size_t> references;
	for (auto raw : text | std::views::split('\n')) {
		std::string_view line(raw);
		line = line.substr(0, line.find(';'));
		for (auto pos = line.find("@dx."); pos != line.npos; pos = line.find("@dx.", pos)) {
			auto first = pos;
			pos = (std::min)(line.size(), line.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._", pos + 1));
			++references[line.substr(first, pos - first)];
		}
	}
	std::erase_if(lines, [&](std::string_view line) {
		if (line.starts_with("@dx.icb = internal "))
			return references.at("@dx.icb") == 1;
		if (!line.starts_with("declare "))
			return false;
		auto pos = line.find("@dx.op.");
		if (pos == line.npos)
			return false;
		auto symbol = line.substr(pos, line.find('(', pos) - pos);
		auto entry = references.find(symbol);
		return entry != references.end() && entry->second == 1;
	});
	if (references.contains("@dx.icb"))
		lower_immediate_buffer(lines);
	lines.insert(lines.begin(), "target triple = \"dxil-ms-dx\"");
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

	if (!text->contains("target triple = ") && text->contains("!dx.version = "))
		normalize_converted_dxil(*text, lines);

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

		std::unordered_map<std::string, unsigned> ids;
		ids.reserve(last - first);
		unsigned next = 0;
		// Numeric arguments precede the unnamed entry block in DXIL's value numbering.
		size_t header_end = lines[first].find('{');
		for (size_t at = lines[first].find('@'); header_end != std::string::npos && at < header_end;) {
			at = lines[first].find('%', at + 1);
			if (at == std::string::npos || at >= header_end)
				break;
			size_t end = at + 1;
			std::string key;
			if (local_id(lines[first], at, &end, &key) && ids.try_emplace(std::move(key), next).second)
				++next;
			at = (std::max)(at + 1, end);
		}
		if (!named_block(lines[first + 1])) {
			unsigned entry_block = next++;
			ids["n" + std::to_string(entry_block)] = entry_block;
		}
		for (size_t line = first + 1; line < last; line++) {
			size_t label = lines[line].find("; <label>:");
			if (label != std::string::npos) {
				const char *begin = lines[line].c_str() + label + 10;
				if (isdigit((unsigned char)*begin)) {
					unsigned old = (unsigned)strtoul(begin, NULL, 10);
					std::string key = "n" + std::to_string(old);
					if (ids.try_emplace(std::move(key), next).second)
						++next;
				}
			}
			map_local_ids(lines[line], &ids, &next);
		}

		for (size_t line = first; line <= last; line++) {
			std::string result;
			result.reserve(lines[line].size());
			for (size_t at = 0; at < lines[line].size();) {
				auto marker = lines[line].find_first_of("%;", at);
				result.append(lines[line], at, marker - at);
				if (marker == std::string::npos)
					break;
				at = marker;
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
	for (const std::string &line : lines) {
		text->append(line);
		text->push_back('\n');
	}
	return true;
}

static bool group_matches_stage(const ShaderRegexGroup *group, const char *stage)
{
	size_t length = strlen(stage);
	return std::any_of(group->shader_models.begin(), group->shader_models.end(), [&](const std::string &model) {
		return model.compare(0, length, stage) == 0 && model.size() > length && model[length] == '_';
	});
}

static bool resolved(DxilPatchOutcome outcome)
{
	return outcome == DxilPatchOutcome::NO_MATCH || outcome == DxilPatchOutcome::MATCH || outcome == DxilPatchOutcome::PATCHED;
}

struct CacheEntry {
	const MaterialSlots *materials = nullptr;
	std::atomic<bool> retired{};
	std::mutex build;
	std::atomic<bool> complete{};
	std::unique_ptr<ShaderRecovery::Ticket> recovery;
	std::weak_ptr<const Dx12ShaderInfo> owner;
	std::optional<ShaderCache::File> loaded_from;
	std::unique_ptr<CacheEntry> retry;
	DxilPatchOutcome outcome = DxilPatchOutcome::NO_MATCH;
	Dx12ShaderInfo shader = {};
	UINT64 added_srv[2] = {};
	std::vector<Dx12RawRead> raw_reads;
	std::vector<BYTE> bytecode;
	std::vector<std::wstring> groups;
};

struct PatchKey {
	UINT64 hash;
	uint32_t config;
	int reg;
	MaterialSlots materials;
	UINT32 checksum, size;
	Dx12ShaderStage stage;
	uint64_t environment;
	std::vector<std::pair<std::wstring, uint32_t>> rules;
	auto operator<=>(const PatchKey &) const = default;
};

static std::map<PatchKey, CacheEntry> cache;
static std::mutex cache_mutex;

} // namespace

static void patch_bindings(DxilPatched *patched, const Dx12ShaderInfo *projection_bindings = nullptr)
{
	for (auto group : patched->groups) {
		if (group->projection_provider != (projection_bindings != nullptr))
			continue;
		for (auto declaration : group->dxil_declarations) {
			if (declaration.raw_read) {
				auto binding = std::ranges::find(patched->raw_reads, declaration.reg, &Dx12RawRead::uav);
				if (binding == patched->raw_reads.end())
					continue;
				declaration.reg = binding->srv;
			}
			if (projection_bindings) {
				if (declaration.uav)
					continue;
				const unsigned slot = declaration.reg;
				if (declaration.sampler ? !(projection_bindings->samplers & (1u << slot)) :
				    !(projection_bindings->srv[slot / 64] & (1ull << (slot % 64))))
					continue;
			}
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

struct DxilOutputs {
	using View = std::string_view;
	std::unordered_map<View, View> definitions;
	std::vector<View> sample_order;
	std::vector<View> vertex_ops;
	std::optional<VertexSite::MatrixProduct> matrix_product(const Dx12ShaderInfo &shader,
		std::span<const View> ops, const std::array<View, 4> &dots) const;
	std::optional<VertexSite::IndexedDot> indexed_dot(const Dx12ShaderInfo &shader, View id,
		std::span<const View, 4> weights, View insertion) const;
	std::optional<VertexSite> selected_product(const Dx12ShaderInfo &shader, std::span<const View> block,
		size_t multiply) const;
	void bind_vertex_rows(VertexSite &site, const std::string &text, const Dx12ShaderInfo &shader) const;
	std::vector<VertexSite> vertex_sites(const Dx12ShaderInfo &shader) const;
	std::array<std::array<View, 4>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> colors{};

	static std::optional<float> literal(View value)
	{
		if (!value.starts_with("0x"))
			return DxbcAssembly::number<float>(value);
		uint64_t bits;
		const auto end = value.data() + value.size();
		auto parsed = std::from_chars(value.data() + 2, end, bits, 16);
		if (parsed.ec != std::errc() || parsed.ptr != end)
			return {};
		const auto number = std::bit_cast<double>(bits);
		if (!std::isfinite(number) || static_cast<float>(number) != number)
			return {};
		return static_cast<float>(number);
	}
	bool packs_vector(const std::array<View, 3> &components) const;
	View unbias(View id, View op) const;
	bool available_at_return(const std::string &text, const std::array<View, 3> &ids) const;
	ShaderCandidates<VectorNormalization, std::array<View, 3>> unit_vectors() const;
	bool read(const std::string &text, const Dx12ShaderInfo &shader, const DxilTargetIds *vertex_targets = nullptr);
	View squared_length(View scale) const;
	View unclamp_length(View squared, std::optional<float> &minimum) const;
	std::optional<std::array<View, 3>> squared_terms(View id) const;
	std::optional<std::array<View, 3>> dot_source(View id) const;
	ShaderCandidates<ConstantBufferRow, DxilNormalTransform> normal_transforms(const Dx12ShaderInfo &shader) const;
	struct HalfNormal {
		unsigned target;
		std::array<View, 3> components;
	};
	std::optional<HalfNormal> encoded_half_normal() const;
	std::optional<DxilNormalTransform> view_transform(const Dx12ShaderInfo &shader,
		std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch) const;
	bool color_sample(const Dx12ShaderInfo &shader, unsigned target, DxilProjectionInputs &inputs) const;
	bool replace_samples(std::string &text, const Dx12ShaderInfo &shader, std::span<const SampleReplacement> replacements);

	struct Sample {
		SampleMethod method;
		unsigned texture;
		View handle, sampler;
		std::array<View, 2> uv;
		std::optional<View> argument;
	};
	struct Match {
		View id;
		Sample lookup;
		unsigned sequence;
	};
	std::optional<SampleIndex<Match>> sample_index;
	SampleBlends<View> blends;
	SampleIndex<Match> &index_samples(const Dx12ShaderInfo &shader);
	std::unordered_map<View, NormalDecode> normal_decodes() const;
	std::vector<SampleContext> contexts(const Dx12ShaderInfo &shader, std::vector<SampleContext> *sequence = nullptr);
	static constexpr View buffer_value = "extractvalue %dx.types.CBufRet.f32 ";
	std::optional<ConstantBufferRow> buffer(const Dx12ShaderInfo &shader, View source, bool integer = false, bool indexed = false) const;
	std::optional<ConstantBufferComponent> vertex_weight(const Dx12ShaderInfo &shader, View id) const;
	static View buffer_source(View value)
	{
		return value.substr(buffer_value.size(), value.size() - buffer_value.size() - 3);
	}
	std::optional<ConstantBufferComponent> component(const Dx12ShaderInfo &shader, View id) const;
	std::vector<GuardSite> guard_sites(const std::string &text, const Dx12ShaderInfo &shader) const;
	std::optional<Sample> sample(const Dx12ShaderInfo &shader, View call) const;

	View expression(View id) const {
		auto it = definitions.find(id);
		return it == definitions.end() ? View{} : it->second;
	}
	std::pair<View, View> binary(View id, View op, View type = "float ") const {
		auto rhs = expression(id);
		if (!rhs.starts_with(op))
			return {};
		rhs.remove_prefix(op.size());
		if (rhs.starts_with("fast "))
			rhs.remove_prefix(5);
		if (rhs.starts_with("nuw "))
			rhs.remove_prefix(4);
		if (rhs.starts_with("nsw "))
			rhs.remove_prefix(4);
		auto comma = rhs.find(", ");
		if (!rhs.starts_with(type) || comma == View::npos)
			return {};
		return {rhs.substr(type.size(), comma - type.size()), rhs.substr(comma + 2)};
	}
};

std::vector<GuardSite> DxilOutputs::guard_sites(const std::string &text, const Dx12ShaderInfo &shader) const
{
	auto comparison = [&](View id, View predicate) -> std::pair<View, View> {
		auto compare = expression(id);
		if (!compare.starts_with("fcmp "))
			return {};
		compare.remove_prefix(5);
		if (compare.starts_with("fast "))
			compare.remove_prefix(5);
		auto comma = compare.find(", ");
		if (!compare.starts_with(predicate) || comma == View::npos)
			return {};
		return {compare.substr(predicate.size(), comma - predicate.size()), compare.substr(comma + 2)};
	};
	GuardThresholds<View> tests;
	for (const auto &[id, op] : definitions) {
		auto record = [&](View arg, std::optional<uint32_t> mask = {}) {
			auto [sum, threshold] = comparison(arg, "oge float ");
			auto [source, amount] = binary(sum, "fadd ");
			auto offset = literal(amount), reference = literal(threshold);
			if (offset && reference && source.starts_with('%'))
				tests.record(source, *offset, *reference, op.data() - text.data(), mask);
		};
		if (op.starts_with("and i1 ")) {
			for (auto arg : op.substr(7) | std::views::split(View(", ")))
				record(View(arg));
		} else if (op.starts_with("select i1 ")) {
			auto first = op.find(", float "), last = op.rfind(", float ");
			if (first == last)
				continue;
			auto value = literal(op.substr(first + 8, last - first - 8)), other = literal(op.substr(last + 8));
			if (value && *value != 0 && other && !std::bit_cast<uint32_t>(*other))
				record(op.substr(10, first - 10), std::bit_cast<uint32_t>(*value));
		}
	}
	std::vector<GuardSite> sites;
	auto entry = shader_entry(text);
	auto end = text.find("\n}", entry);
	if (end == text.npos)
		return {};
	constexpr View discard = "call void @dx.op.discard(i32 82, i1 ";
	constexpr View minimum = "call float @dx.op.binary.f32(i32 36, float ";
	constexpr View maximum = "call float @dx.op.binary.f32(i32 35, float ";
	std::vector<View> lines;
	for (auto raw : View(text).substr(entry, end - entry) | std::views::split('\n'))
		if (!raw.empty())
			lines.emplace_back(raw);
	auto instruction = [&](size_t i) {
		auto line = lines[i];
		return DxbcAssembly::trim(line.substr(0, line.find(';')));
	};
	auto label = [&](size_t i) -> View {
		constexpr View marker = "; <label>:";
		if (!lines[i].starts_with(marker))
			return {};
		auto name = lines[i].substr(marker.size());
		return name.substr(0, name.find(' '));
	};
	auto discard_branch = [&](size_t i) -> std::pair<View, bool> {
		if (i < 3 || i + 2 >= lines.size() || label(i - 1).empty() || label(i + 2).empty() ||
		    lines[i - 1].contains(',') || !lines[i - 1].contains("; preds = %") ||
		    instruction(i) != "call void @dx.op.discard(i32 82, i1 true)")
			return {};
		auto branch = instruction(i - 2);
		auto kill = "%" + std::string(label(i - 1));
		auto merge = "%" + std::string(label(i + 2));
		auto comma = branch.find(',');
		if (!branch.starts_with("br i1 %") || comma == View::npos || instruction(i + 1) != "br label " + merge)
			return {};
		bool inverted = branch.substr(comma) == ", label " + merge + ", label " + kill;
		if (!inverted && branch.substr(comma) != ", label " + kill + ", label " + merge)
			return {};
		return {branch.substr(6, comma - 6), inverted};
	};
	struct Limit {
		GuardSite::Kind kind;
		View left, right;
	};
	auto limit = [&](View call) -> std::optional<Limit> {
		call = call.substr(0, call.find(", !"));
		bool low = call.starts_with(minimum);
		if ((!low && !call.starts_with(maximum)) || !call.ends_with(')'))
			return {};
		call.remove_prefix(minimum.size());
		call.remove_suffix(1);
		auto comma = call.find(", float ");
		if (comma == View::npos || !call.starts_with('%'))
			return {};
		return Limit{low ? GuardSite::Minimum : GuardSite::Maximum, call.substr(0, comma), call.substr(comma + 8)};
	};
	GuardReferences references;
	size_t block = 0;
	auto clip = [&](View condition, bool inverted) {
		auto [sum, threshold] = comparison(condition, inverted ? "uge float " : "olt float ");
		auto [outer_id, amount] = binary(sum, "fadd ");
		auto outer = limit(expression(outer_id));
		if (!outer || !outer->right.starts_with('%'))
			return;
		auto inner = limit(expression(outer->left));
		if (!inner)
			return;
		auto bound = literal(inner->right), offset = literal(amount), reference = literal(threshold);
		if (!bound || !offset || !reference)
			return;
		for (auto id : {outer->left, outer_id, sum, condition})
			if (!id.starts_with('%') || !references.single_use(lines, id.substr(1)))
				return;
		GuardSite::link_clip(sites, block, expression(outer->left).data() - text.data(),
			inner->kind, outer->kind, *bound, *offset, *reference);
	};
	auto dither = [&](size_t i, View condition, bool immediate) -> std::optional<GuardSite::Dither> {
		auto [difference, zero] = comparison(condition, "olt float ");
		if (literal(zero) != 0.0f || i + 3 >= lines.size())
			return {};
		auto [product, lookup] = binary(difference, "fsub ");
		auto [a, b] = binary(product, "fmul ");
		auto left = component(shader, a), right = component(shader, b);
		if (!left)
			std::swap(left, right);
		// A fast multiply can reassociate the uniform factor with either varying factor.
		if (!left && expression(product).starts_with("fmul fast ")) {
			for (View factor : {a, b}) {
				if (!expression(factor).starts_with("fmul fast "))
					continue;
				auto [first, second] = binary(factor, "fmul ");
				for (View operand : {first, second}) {
					if (auto source = component(shader, operand)) {
						if (left)
							return {};
						left = source;
					}
				}
			}
		}
		auto load = expression(lookup);
		constexpr View pointer = "load float, float* ";
		if (!left || !a.starts_with('%') || !b.starts_with('%') || !load.starts_with(pointer))
			return {};
		load.remove_prefix(pointer.size());
		auto address = expression(load.substr(0, load.find(',')));
		constexpr View gep = "getelementptr inbounds [";
		if (!address.starts_with(gep))
			return {};
		address.remove_prefix(gep.size());
		auto count = DxbcAssembly::number<unsigned>(address.substr(0, address.find(' ')));
		if (!count || *count < 4 || *count > 4096 || !std::has_single_bit(*count) || std::countr_zero(*count) % 2)
			return {};
		const unsigned bits = std::countr_zero(*count) / 2;
		auto type = std::format("{} x float]", *count);
		auto prefix = type + ", [" + type + "* ";
		constexpr View indices = ", i32 0, i32 ";
		auto split = address.rfind(indices);
		if (!address.starts_with(prefix) || split == View::npos || split <= prefix.size())
			return {};
		auto table = address.substr(prefix.size(), split - prefix.size());
		auto [x, y] = binary(address.substr(split + indices.size()), "or ", "i32 ");
		auto [high, high_mask] = binary(x, "and ", "i32 ");
		auto [low, low_mask] = binary(y, "and ", "i32 ");
		const unsigned mask = (1u << bits) - 1;
		if (DxbcAssembly::number<unsigned>(high_mask) != mask << bits || DxbcAssembly::number<unsigned>(low_mask) != mask)
			return {};
		auto [horizontal, shift] = binary(high, "shl ", "i32 ");
		if (DxbcAssembly::number<unsigned>(shift) != bits)
			return {};
		std::vector<Dx12SignatureElement> inputs;
		if (!Dx12ReadSignature(shader.bytecode, shader.size, false, &inputs))
			return {};
		auto position = std::ranges::find(inputs, D3D_NAME_POSITION, &Dx12SignatureElement::system_value);
		if (position == inputs.end() || position->reg >= shader.input_rows.size())
			return {};
		auto row = shader.input_rows[position->reg];
		auto coordinate = [&](View id, unsigned lane) {
			auto cast = expression(id);
			constexpr View from = "fptoui float ", to = " to i32";
			return cast.starts_with(from) && cast.ends_with(to) &&
				expression(cast.substr(from.size(), cast.size() - from.size() - to.size())) ==
				std::format("call float @dx.op.loadInput.f32(i32 4, i32 {}, i32 {}, i8 {}, i32 undef)", row.id, row.row, lane);
		};
		if (!coordinate(horizontal, 0) || !coordinate(low, 1))
			return {};
		auto block = i - (immediate ? 1 : 3);
		while (block && label(block).empty())
			--block;
		if (!block || label(i + 2).empty() || instruction(i + 1) != "br label %" + std::string(label(i + 2)))
			return {};
		auto outer = instruction(block - 1);
		auto comma = outer.find(',');
		if (!outer.starts_with("br i1 %") || comma == View::npos ||
		    outer.substr(comma, outer.find(", !") - comma) != std::format(", label %{}, label %{}", label(block), label(i + 2)))
			return {};
		auto test = outer.substr(6, comma - 6);
		auto [opacity, threshold] = comparison(test, "olt float ");
		if (opacity.empty())
			std::tie(opacity, threshold) = comparison(test, "ult float ");
		auto limit = literal(threshold);
		if (!limit || opacity != product)
			return {};
		size_t next = i + 3;
		while (next < lines.size() && instruction(next).starts_with('%'))
			++next;
		if (next + 1 >= lines.size() || label(next + 1).empty())
			return {};
		auto branch = instruction(next);
		comma = branch.find(',');
		if (!branch.starts_with("br i1 %") || comma == View::npos ||
		    !branch.substr(comma).starts_with(std::format(", label %{}, label %", label(next + 1))))
			return {};
		auto compare = expression(branch.substr(6, comma - 6));
		if (!compare.starts_with("fcmp ") || (!compare.contains(" olt float ") && !compare.contains(" ogt float ")))
			return {};
		unsigned samples = 0;
		for (next += 2; next < lines.size() && instruction(next).starts_with('%'); ++next)
			samples += instruction(next).contains(" = call %dx.types.ResRet.f32 @dx.op.sample");
		if (samples < 2)
			return {};
		auto declaration = std::format("\n{} = internal unnamed_addr constant [{} [", table, type);
		auto begin = text.find(declaration);
		if (begin == View::npos)
			return {};
		auto values = View(text).substr(begin + declaration.size());
		values = values.substr(0, values.find(']'));
		GuardSite::Dither result{*left, right, *limit, bits};
		result.table.reserve(*count);
		for (auto field : values | std::views::split(View(", "))) {
			View value(field);
			if (!value.starts_with("float "))
				return {};
			auto number = literal(value.substr(6));
			if (!number)
				return {};
			result.table.push_back(*number);
		}
		if (result.table.size() != *count)
			return {};
		return result;
	};
	auto discard_offset = [&](size_t i, View condition, bool immediate) -> std::optional<GuardSite::DiscardOffset> {
		const size_t distance = immediate ? 1 : 3;
		if (i < distance || !expression(condition).starts_with("and i1 "))
			return {};
		size_t mad = i + distance;
		size_t second = mad + 1 + distance;
		if (second + distance >= lines.size())
			return {};
		auto test = instruction(mad + 1);
		auto split = test.find(" = ");
		if (split == View::npos)
			return {};
		auto id = test.substr(0, split);
		if (immediate ? instruction(second) != std::string(discard) + std::string(id) + ")" :
			discard_branch(second) != std::pair{id, false})
			return {};
		auto [product, threshold] = comparison(id, "olt float ");
		auto reference = literal(threshold);
		auto call = expression(product);
		constexpr View prefix = "call float @dx.op.tertiary.f32(i32 46, float ";
		if (!reference || !product.starts_with('%') || !instruction(mad).starts_with(std::string(product) + " = ") ||
		    !call.starts_with(prefix) || !call.ends_with(')') || !references.single_use(lines, product.substr(1)))
			return {};
		auto last = call.rfind(", float ");
		auto arg = call.substr(last + 8, call.size() - last - 9);
		auto offset = literal(arg);
		if (!offset || !lines[mad].contains(call))
			return {};
		for (size_t next = second + distance; next < lines.size(); ++next) {
			auto op = instruction(next);
			if (op.contains(" = bitcast float ") || op.contains(" = extractvalue "))
				continue;
			if (op.contains(" = and i32 ") || op.contains(" = and i1 "))
				return GuardSite::DiscardOffset{std::string(lines[mad]), std::string(arg), *offset, *reference};
			break;
		}
		return {};
	};
	auto discard_test = [&](View condition, bool terminal) -> std::optional<GuardSite::DiscardTest> {
		using Test = GuardSite::DiscardTest;
		auto [a, b] = binary(condition, "and ", "i1 ");
		if (!a.empty()) {
			if (!comparison(b, "oge float ").first.empty())
				std::swap(a, b);
			auto [input, reference] = comparison(a, "oge float ");
			auto [source, threshold] = comparison(b, "olt float ");
			auto bound = limit(expression(source));
			if (!bound || bound->kind != GuardSite::Maximum || expression(a).data() >= expression(source).data())
				return {};
			auto first = component(shader, input), left = component(shader, bound->left), right = component(shader, bound->right);
			auto ref = literal(reference), value = literal(threshold);
			if (first && left && right && ref && value)
				return Test{Test::Maximum{*first, *left, *right, *ref}, *value, terminal};
			return {};
		}
		auto [input, threshold] = comparison(condition, "olt float ");
		auto value = literal(threshold);
		if (!value)
			return {};
		if (expression(input).starts_with("call float @dx.op.dot2.f32(i32 54, "))
			return Test{Test::Dot2{}, *value, terminal};
		auto [indexed, subtrahend] = binary(input, "fsub ");
		auto extract = expression(indexed);
		if (!subtrahend.starts_with('%') || !extract.starts_with(buffer_value) || extract.size() <= buffer_value.size() + 3 ||
		    extract.back() < '0' || extract.back() > '3')
			return {};
		if (auto row = buffer(shader, buffer_source(extract), false, true))
			return Test{Test::Difference{{*row, unsigned(extract.back() - '0')}}, *value, terminal};
		return {};
	};
	auto predicate = [&](size_t i, GuardSite &site) {
		auto [condition, inverted] = discard_branch(i);
		bool immediate = site.result != "true";
		if (immediate)
			condition = site.result;
		if (condition.empty() || !instruction(i - (immediate ? 1 : 3)).starts_with(std::string(condition) + " = "))
			return;
		if (!immediate)
			site.instruction += "\n" + std::string(lines[i + 1]);
		const auto next = i + (immediate ? 1 : 3);
		if (!inverted) {
			site.discard_test = discard_test(condition, next < lines.size() && instruction(next) == "ret void");
			// An additional rejection must also run when the original kill arm is not taken.
			if (site.discard_test && !immediate) {
				site.instruction = lines[i - 2];
				site.result = condition;
			}
			site.discard_offset = discard_offset(i, condition, immediate);
		}
		auto [input, threshold] = comparison(condition, inverted ? "ult float " : "oge float ");
		if (input.empty()) {
			if (!inverted)
				site.dither = dither(i, condition, immediate);
			clip(condition, inverted);
			return;
		}
		auto source = component(shader, input);
		auto reference = literal(threshold);
		if (!source || !reference)
			return;
		auto &following = site.predicate.emplace(*source, *reference).next;
		for (size_t next = i + (immediate ? 1 : 3); next < lines.size(); ++next) {
			auto op = instruction(next);
			auto split = op.find(" = ");
			if (split == View::npos)
				break;
			auto id = op.substr(0, split);
			auto rhs = expression(id);
			if (rhs.starts_with("extractvalue ") || rhs.starts_with("call %dx.types.CBufRet.f32 ") || rhs.starts_with("bitcast float "))
				continue;
			if (rhs.starts_with("fcmp ") && discard_branch(next + 3).first == id) {
				following = GuardSite::Predicate::NextDiscard{};
			} else if (auto [value, amount] = binary(id, "fadd "); value.starts_with('%')) {
				if (auto offset = literal(amount))
					following = *offset;
			} else if (rhs.starts_with("and i32 ") && rhs.contains(", ")) {
				auto separator = rhs.find(", ");
				auto cast = expression(rhs.substr(8, separator - 8));
				auto bits = DxbcAssembly::number<unsigned>(rhs.substr(separator + 2));
				if (bits && cast.starts_with("bitcast float ") && cast.ends_with(" to i32")) {
					cast.remove_prefix(View("bitcast float ").size());
					cast.remove_suffix(View(" to i32").size());
					if (auto mask = component(shader, cast))
						following = GuardSite::Predicate::Mask{*mask, *bits};
				}
			}
			break;
		}
	};
	unsigned discards = 0;
	for (size_t i = 0; i < lines.size(); ++i) {
		auto line = lines[i];
		auto call = instruction(i);
		if (!label(i).empty() && (i + 1 >= lines.size() || !instruction(i + 1).starts_with(discard)))
			block = sites.size();
		if (call.starts_with(discard)) {
			++discards;
			call.remove_prefix(discard.size());
			if ((call.starts_with('%') || call == "true)") && call.ends_with(')')) {
				sites.push_back({GuardSite::Discard, std::string(line), std::string(call.substr(0, call.size() - 1))});
				predicate(i, sites.back());
			}
			continue;
		}
		auto split = call.find(" = ");
		if (!call.starts_with('%') || split == View::npos)
			continue;
		auto id = call.substr(0, split);
		auto operation = limit(call.substr(split + 3));
		if (operation && operation->right.starts_with('%')) {
			sites.push_back({operation->kind, std::string(line), std::string(id), std::string(operation->left),
				std::string(operation->right), tests.find(id)});
			auto &site = sites.back();
			auto a = component(shader, operation->left), b = component(shader, operation->right);
			if (a && b)
				site.inputs = GuardSite::Inputs{{
					{*a, std::string(buffer_source(expression(operation->left)))},
					{*b, std::string(buffer_source(expression(operation->right)))}}};
			if (!site.threshold)
				continue;
			auto left = limit(expression(operation->left)), right = limit(expression(operation->right));
			if (bool(left) == bool(right))
				continue;
			auto &inner = left ? *left : *right;
			if (auto value = literal(inner.right))
				site.bound = GuardSite::Bound{inner.kind, *value, bool(right)};
		}
	}
	if (discards > 1)
		for (auto &site : sites)
			site.single_discard = false;
	return sites;
}

bool DxilOutputs::read(const std::string &text, const Dx12ShaderInfo &shader, const DxilTargetIds *vertex_targets)
{
	const auto &targets = vertex_targets ? *vertex_targets : shader.target_ids;
	const auto entry = shader_entry(text);
	const auto end = text.find("\n}", entry);
	if (end == text.npos)
		return false;
	constexpr View store = "call void @dx.op.storeOutput.f32(";
	bool storing = false;
	bool ambiguous_outputs = false;
	for (auto raw : View(text).substr(entry, end - entry) | std::views::split('\n')) {
		View line(raw);
		line = DxbcAssembly::trim(line.substr(0, line.find(';')));
		if (line.starts_with('%')) {
			auto eq = line.find(" = ");
			if (eq != View::npos) {
				auto id = line.substr(0, eq), call = line.substr(eq + 3);
				definitions.emplace(id, call);
				if (shader.stage == DX12_STAGE_VS && !call.starts_with("call %dx.types.CBufRet.") &&
				    !call.starts_with("extractvalue %dx.types.CBufRet."))
					vertex_ops.push_back(id);
				if (call.starts_with("call %dx.types.ResRet."))
					sample_order.push_back(id);
			}
		} else if (!ambiguous_outputs && line.starts_with(store) && line.ends_with(')')) {
			storing = true;
			auto args = line.substr(store.size(), line.size() - store.size() - 1);
			auto fields = args | std::views::split(View(", ")) | std::views::transform([](auto part) { return View(part); })
				| std::ranges::to<std::vector>();
			if (fields.size() != 5 || fields[0] != "i32 5" || !fields[1].starts_with("i32 ") ||
			    fields[2] != "i32 0" || !fields[3].starts_with("i8 ") || !fields[4].starts_with("float "))
				continue;
			auto id = DxbcAssembly::number<unsigned>(fields[1].substr(4));
			auto lane = DxbcAssembly::number<unsigned>(fields[3].substr(3));
			if (!id || !lane || *lane >= 4)
				continue;
			auto target = std::ranges::find(targets, *id);
			if (target == targets.end())
				continue;
			auto &value = colors[target - targets.begin()][*lane];
			ambiguous_outputs = !value.empty();
			value = fields[4].substr(6);
		} else if (line.starts_with("br ") || line.starts_with("switch ")) {
			if (shader.stage == DX12_STAGE_VS)
				vertex_ops.emplace_back();
			ambiguous_outputs |= storing;
			sample_order.emplace_back();
		}
	}
	// Output provenance can be ambiguous even when a sample has a unique source.
	if (ambiguous_outputs)
		colors = {};
	return true;
}

bool DxilOutputs::color_sample(const Dx12ShaderInfo &shader, unsigned target, DxilProjectionInputs &inputs) const
{
	constexpr View extract = "extractvalue %dx.types.ResRet.f32 ";
	auto factor = [&](View operand) {
		return expression(operand).starts_with("call float @dx.op.loadInput.f32(") ||
			DxbcAssembly::number<float>(operand).has_value();
	};
	View source;
	for (unsigned lane = 0; lane < 3; ++lane) {
		auto id = colors[target][lane];
		while (true) {
			auto [left, right] = binary(id, "fmul ");
			if (left.empty())
				break;
			auto next = factor(left) ? right : factor(right) ? left : View{};
			if (next.empty() || next.data() >= id.data())
				return false;
			id = next;
		}
		auto def = expression(id);
		if (!def.starts_with(extract))
			return false;
		def.remove_prefix(extract.size());
		auto comma = def.find(", ");
		if (comma == View::npos || DxbcAssembly::number<unsigned>(def.substr(comma + 2)) != lane)
			return false;
		if (lane && def.substr(0, comma) != source)
			return false;
		source = def.substr(0, comma);
	}
	auto lookup = sample(shader, expression(source));
	if (!lookup)
		return false;
	inputs.sample = source;
	inputs.uv = lookup->uv;
	return true;
}

static std::optional<unsigned> dxil_handle_slot(std::string_view definition, std::string_view create)
{
	constexpr std::string_view suffix = ", i1 false)";
	if (!definition.starts_with(create) || !definition.ends_with(suffix))
		return {};
	definition.remove_suffix(suffix.size());
	return DxbcAssembly::number<unsigned>(definition.substr(definition.rfind(' ') + 1));
}

std::optional<ConstantBufferRow> DxilOutputs::buffer(const Dx12ShaderInfo &shader, View source, bool integer, bool indexed) const
{
	const View load = integer ? "call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle " :
		"call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle ";
	auto value = expression(source);
	if (!value.starts_with(load) || !value.ends_with(')'))
		return {};
	value.remove_prefix(load.size());
	value.remove_suffix(1);
	auto split = value.find(", i32 ");
	if (split == View::npos)
		return {};
	auto slot = dxil_handle_slot(expression(value.substr(0, split)), "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 ");
	if (!slot || *slot >= 64 || !(shader.cbv & (1ull << *slot)))
		return {};
	auto index = value.substr(split + 6);
	auto row = DxbcAssembly::number<unsigned>(index);
	if (indexed) {
		if (!index.starts_with('%'))
			return {};
		row = 0;
		if (expression(index).starts_with("add ")) {
			auto [left, right] = binary(index, "add ", "i32 ");
			row = DxbcAssembly::number<unsigned>(left.starts_with('%') ? right : left);
			if (!row || *slot >= DX12_CB_SIZES || *row >= shader.cb_bytes[*slot] / 16)
				return {};
		}
	}
	if (!row)
		return {};
	return ConstantBufferRow{*slot, *row};
}

std::optional<ConstantBufferComponent> DxilOutputs::component(const Dx12ShaderInfo &shader, View id) const
{
	auto value = expression(id);
	if (!value.starts_with(buffer_value) || value.size() <= buffer_value.size() + 3 || value.back() < '0' || value.back() > '3')
		return {};
	auto row = buffer(shader, buffer_source(value));
	if (!row)
		return {};
	return ConstantBufferComponent{*row, unsigned(value.back() - '0')};
}

std::optional<ConstantBufferComponent> DxilOutputs::vertex_weight(const Dx12ShaderInfo &shader, View id) const
{
	constexpr View cast = "call float @dx.op.bitcastI32toF32(i32 126, i32 ";
	auto op = expression(id);
	if (!op.starts_with(cast) || !op.ends_with(')'))
		return component(shader, id);
	auto extract = expression(op.substr(cast.size(), op.size() - cast.size() - 1));
	if (!extract.starts_with("extractvalue %dx.types.CBufRet.i32 ") || extract.size() <= buffer_value.size() + 3 ||
	    extract.back() < '0' || extract.back() > '3')
		return {};
	auto row = buffer(shader, buffer_source(extract), true);
	if (!row)
		return {};
	return ConstantBufferComponent{*row, unsigned(extract.back() - '0')};
}

template<size_t N>
static std::optional<std::array<std::string_view, N>> float_operands(std::string_view call, std::string_view prefix)
{
	using View = std::string_view;
	if (!call.starts_with(prefix))
		return {};
	auto close = call.find(')');
	if (close == View::npos)
		return {};
	std::array<View, N> values;
	size_t i = 0;
	for (auto item : call.substr(prefix.size(), close - prefix.size()) | std::views::split(View(", float "))) {
		if (i == values.size())
			return {};
		values[i++] = View(item);
	}
	if (i != values.size())
		return {};
	return values;
}

template<size_t N>
static std::optional<std::array<std::string_view, N * 2>> dot_operands(std::string_view call)
{
	using View = std::string_view;
	constexpr View prefix = N == 4 ? "call float @dx.op.dot4.f32(i32 56, float " : "call float @dx.op.dot3.f32(i32 55, float ";
	return float_operands<N * 2>(call, prefix);
}

std::optional<VertexTransfer> VertexTransfer::from_dxil(const Dx12ShaderInfo &shader)
{
	using View = std::string_view;
	std::vector<Dx12SignatureElement> in, out;
	if (!shader.dxil || shader.has_uav || shader.srv[0] || shader.srv[1] || std::popcount(shader.cbv) != 2 ||
	    !Dx12ReadSignature(shader.bytecode, shader.size, false, &in) || in.size() != 2 ||
	    !Dx12ReadSignature(shader.bytecode, shader.size, true, &out) || out.size() != 3)
		return {};
	std::ranges::sort(in, {}, &Dx12SignatureElement::reg);
	std::ranges::sort(out, {}, &Dx12SignatureElement::reg);
	if (in[0].mask != 7 || in[1].mask != 3 || out[0].system_value != D3D_NAME_POSITION ||
	    out[0].mask != 15 || out[1].mask != 3 || out[2].mask != 15 ||
	    in[1].reg >= shader.input_rows.size())
		return {};
	ShaderContainer::Blob part;
	Dx12DxilResources resources;
	DxilInputRows rows{};
	if (!ShaderContainer::find_part({shader.bytecode, shader.size}, "DXIL", &part) ||
	    !Dx12ReadDxilResources({part.data, part.size}, &resources, nullptr, false, &rows))
		return {};
	DxilTargetIds targets{};
	for (unsigned i = 0; i < out.size(); ++i) {
		const auto reg = out[i].reg;
		if (reg >= rows.size() || rows[reg].id == UINT8_MAX || rows[reg].row || std::ranges::contains(targets, rows[reg].id))
			return {};
		targets[i] = rows[reg].id;
	}
	std::string text, errors;
	DxilOutputs ops;
	if (!Dx12DxcDisassemble(shader.bytecode, shader.size, &text, &errors) ||
	    !ops.read(text, shader, &targets) || std::ranges::contains(ops.vertex_ops, View{}))
		return {};
	auto input = [&](View value, unsigned reg, unsigned lane) {
		const auto row = shader.input_rows[reg];
		return row.id != UINT8_MAX && ops.expression(value).starts_with(std::format(
			"call float @dx.op.loadInput.f32(i32 4, i32 {}, i32 {}, i8 {}, i32 undef)", row.id, row.row, lane));
	};
	for (unsigned lane = 0; lane < 2; ++lane)
		if (!input(ops.colors[1][lane], in[1].reg, lane))
			return {};
	for (auto value : ops.colors[2])
		if (ops.literal(value) != 0.0f)
			return {};

	VertexTransfer transfer{{}, {}, in[0].reg, in[1].reg, out[0].reg, out[1].reg, out[2].reg};
	std::array<View, 4> local{};
	for (bool object : {false, true}) {
		auto &weights = object ? transfer.object : transfer.scene;
		for (unsigned lane = 0; lane < 4; ++lane) {
			auto result = object ? local[lane] : ops.colors[0][lane];
			for (unsigned step : {3u, 2u, 1u, 0u}) {
				View value, coefficient;
				const bool offset = object && step == 3;
				if (!step || offset) {
					std::tie(value, coefficient) = ops.binary(result, offset ? "fadd " : "fmul ");
					coefficient = coefficient.substr(0, coefficient.find(", !"));
				} else {
					auto mad = float_operands<3>(ops.expression(result), "call float @dx.op.tertiary.f32(i32 46, float ");
					if (!mad)
						return {};
					std::tie(coefficient, value, result) = std::tie((*mad)[0], (*mad)[1], (*mad)[2]);
				}
				auto weight = ops.component(shader, coefficient);
				if (!weight) {
					std::swap(value, coefficient);
					weight = ops.component(shader, coefficient);
				}
				if (!weight || weight->lane != lane || (lane && weights[step] != weight->row))
					return {};
				weights[step] = weight->row;
				const unsigned axis = step < 2 ? 1 - step : step;
				if (offset)
					result = value;
				else if (object) {
					if (!input(value, transfer.position, axis))
						return {};
				} else if (lane && local[axis] != value)
					return {};
				else
					local[axis] = value;
			}
		}
	}
	return transfer;
}

std::optional<VertexSite::MatrixProduct> DxilOutputs::matrix_product(const Dx12ShaderInfo &shader,
	std::span<const View> ops, const std::array<View, 4> &dots) const
{
	if (ops.size() < 16)
		return {};
	std::array<ConstantBufferRow, 4> rows{};
	for (unsigned i = 0; i < rows.size(); ++i) {
		const auto factor = dots[i < 2 ? 1 - i : i];
		for (unsigned lane = 0; lane < 4; ++lane) {
			const auto index = 4 * i + lane;
			auto id = ops[index];
			View a, b;
			if (i == 0) {
				std::tie(a, b) = binary(id, "fmul ");
				b = b.substr(0, b.find(", !"));
			} else {
				auto mad = float_operands<3>(expression(id), "call float @dx.op.tertiary.f32(i32 46, float ");
				if (!mad || (*mad)[2] != ops[index - 4])
					return {};
				a = (*mad)[0];
				b = (*mad)[1];
			}
			if (a != factor)
				std::swap(a, b);
			if (a != factor)
				return {};
			auto weight = component(shader, b);
			if (!weight || weight->lane != lane || (lane && rows[i] != weight->row))
				return {};
			rows[i] = weight->row;
		}
	}
	return VertexSite::MatrixProduct::match(rows);
}

static std::string_view cast_input(std::string_view call, std::string_view prefix)
{
	if (!call.starts_with(prefix) || !call.ends_with(')'))
		return {};
	return call.substr(prefix.size(), call.size() - prefix.size() - 1);
}

static constexpr std::string_view as_float = "call float @dx.op.bitcastI32toF32(i32 126, i32 ";

std::optional<VertexSite::IndexedDot> DxilOutputs::indexed_dot(const Dx12ShaderInfo &shader,
	View id, std::span<const View, 4> weights, View insertion) const
{
	constexpr View load = "call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle ";
	VertexSite::IndexedDot result{};
	result.instruction = std::format("  {} = {}", id, expression(id));
	for (unsigned i = 0; i < weights.size(); ++i) {
		auto extract = expression(cast_input(expression(weights[i]), as_float));
		if (!extract.starts_with("extractvalue %dx.types.CBufRet.i32 ") || !extract.ends_with(", 3"))
			return {};
		auto source = expression(buffer_source(extract));
		auto args = cast_input(source, load);
		auto split = args.find(", i32 ");
		if (split == View::npos)
			return {};
		auto handle = args.substr(0, split), index = args.substr(split + 6);
		if (!i) {
			auto slot = dxil_handle_slot(expression(handle), "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 ");
			auto base = expression(index);
			if (!slot || *slot >= std::size(shader.cb_bytes) || !shader.cb_bytes[*slot] || shader.cb_bytes[*slot] % 16 ||
			    base.empty() || base.data() >= insertion.data() || expression(handle).data() >= insertion.data())
				return {};
			result.slot = *slot;
			result.rows = shader.cb_bytes[*slot] / 16;
			result.base = index;
			result.handle = handle;
		} else if (handle != result.handle || expression(index) != std::format("add i32 {}, {}", result.base, i))
			return {};
	}
	result.weights_start = result.instruction.size() - (expression(id).data() + expression(id).size() - weights.front().data());
	result.weights_size = weights.back().data() + weights.back().size() - weights.front().data();
	return result;
}

std::optional<VertexSite> DxilOutputs::selected_product(const Dx12ShaderInfo &shader, std::span<const View> block,
	size_t multiply) const
{
	if (multiply < 3 || block.size() - multiply < 17)
		return {};
	auto ops = block.subspan(multiply);
	std::array<View, 4> factors{}, position{};
	View selector;
	// The converter may delay a bitcast past another select. Match each
	// cast by its SSA operand while preserving the order of the selects.
	bool integer = expression(block[multiply - 1]).starts_with(as_float);
	size_t count = integer ? 6 : 3;
	if (multiply < count)
		return {};
	auto selection = block.subspan(multiply - count, count);
	unsigned i = 0;
	for (auto id : selection) {
		auto select = expression(id);
		if (integer && select.starts_with(as_float))
			continue;
		if (i == 3 || !select.starts_with("select i1 "))
			return {};
		factors[i] = id;
		if (integer) {
			auto cast = std::ranges::find_if(selection, [&](View op) { return cast_input(expression(op), as_float) == id; });
			if (cast == selection.end())
				return {};
			factors[i] = *cast;
		}
		auto sep = select.rfind(integer ? ", i32 " : ", float ");
		if (sep == View::npos || (i && select.substr(0, sep) != selector))
			return {};
		selector = select.substr(0, sep);
		auto value = select.substr(sep + (integer ? 6 : 8));
		if (integer)
			value = cast_input(expression(value), "call i32 @dx.op.bitcastF32toI32(i32 127, float ");
		auto dot = dot_operands<4>(expression(value));
		if (!dot)
			return {};
		auto vector = std::span(*dot).last<4>();
		if (i && !std::ranges::equal(position, vector))
			return {};
		std::ranges::copy(vector, position.begin());
		++i;
	}
	if (i != 3)
		return {};

	// The W dot is independent of the selection and may be scheduled after
	// the first three rows, with address arithmetic between the two parts.
	size_t fourth = 12;
	while (fourth < ops.size() && (expression(ops[fourth]).starts_with(as_float) ||
	       expression(ops[fourth]).starts_with("add i32 ")))
		++fourth;
	if (ops.size() - fourth < 5)
		return {};
	factors[3] = ops[fourth];
	auto dot = dot_operands<4>(expression(factors[3]));
	if (!dot || !std::ranges::equal(std::span(*dot).last<4>(), position))
		return {};
	std::array<View, 16> product;
	std::ranges::copy(ops.first(12), product.begin());
	std::ranges::copy(ops.subspan(fourth + 1, 4), product.begin() + 12);
	auto matrix = matrix_product(shader, product, factors);
	if (!matrix)
		return {};
	auto anchor = expression(selection.back());
	matrix->selected = true;
	matrix->indexed_dot = indexed_dot(shader, factors[3], std::span(*dot).first<4>(), anchor);
	return VertexSite{std::move(*matrix), std::format("  {} = {}", selection.back(), anchor),
		VertexSite::Scalars(factors.begin(), factors.begin() + 3)};
}

void DxilOutputs::bind_vertex_rows(VertexSite &site, const std::string &text, const Dx12ShaderInfo &shader) const
{
	auto entry = shader_entry(text);
	auto end = text.find(site.instruction, entry);
	if (end == text.npos)
		return;
	DxilControlFlow flow;
	struct Load {
		std::string &source;
		View id, block;
	};
	std::vector<Load> loads;
	for (auto raw : View(text).substr(entry, end - entry) | std::views::split('\n')) {
		View line(raw);
		if (!flow.read_label(line))
			return;
		line = DxbcAssembly::trim(line);
		if (!line.starts_with('%'))
			continue;
		auto id = line.substr(0, line.find(' '));
		if (auto row = buffer(shader, id)) {
			auto target = site.rows.find(*row);
			if (target != site.rows.end())
				loads.push_back({target->second, id, flow.block});
		}
	}
	for (const auto &load : loads)
		if (load.source.empty() && flow.dominates(load.block, flow.block))
			load.source = load.id;
}

std::vector<VertexSite> DxilOutputs::vertex_sites(const Dx12ShaderInfo &shader) const
{
	std::vector<VertexSite> sites;
	size_t block = 0;
	std::array<View, 4> dots{}, position{};
	unsigned count = 0;
	for (size_t i = 0; i < vertex_ops.size(); ++i) {
		auto id = vertex_ops[i];
		if (id.empty()) {
			block = i + 1;
			count = 0;
			continue;
		}
		auto call = expression(id);
		if (auto dot = dot_operands<4>(call)) {
			auto source = std::span(*dot).last<4>();
			auto canonical = [&](View id) {
				auto op = expression(id);
				return op.starts_with("call float @dx.op.bitcastI32toF32(") ? op : id;
			};
			if (!count || !std::ranges::equal(position, source, {}, canonical, canonical)) {
				std::ranges::copy(source, position.begin());
				count = 0;
			}
			if (count < dots.size())
				dots[count] = id;
			++count;
			continue;
		}
		if (call.starts_with("call float @dx.op.bitcastI32toF32("))
			continue;
		if (count == 4) {
			auto dot = dot_operands<3>(call);
			auto append = [&](auto op) {
				if (op)
					sites.push_back({*op, std::format("  {} = {}", dots[3], expression(dots[3])),
						VertexSite::Scalars(dots.begin(), dots.begin() + 3)});
			};
			if (dot && std::ranges::equal(std::span(*dot).last<3>(), std::span(dots).first<3>()))
				append(VertexSite::DotTransform::match({vertex_weight(shader, (*dot)[0]),
					vertex_weight(shader, (*dot)[1]), vertex_weight(shader, (*dot)[2])}));
			else if (call.starts_with("fmul "))
				append(matrix_product(shader, std::span(vertex_ops).subspan(i), dots));
		}
		if (call.starts_with("fmul ") && i > block) {
			auto prior = expression(vertex_ops[i - 1]);
			if (prior.starts_with(as_float) || prior.starts_with("select i1 ")) {
				if (auto site = selected_product(shader, std::span(vertex_ops).subspan(block), i - block))
					sites.push_back(std::move(*site));
			}
		}
		count = 0;
		if (i + 8 > vertex_ops.size())
			continue;
		auto ops = std::span(vertex_ops).subspan(i, 8);
		if (!expression(ops[0]).starts_with("fadd ") || !expression(ops[4]).starts_with("fmul "))
			continue;
		VertexSite::Translation site{};
		VertexSite::Scalars inputs(6);
		auto row_operand = [&](View id, View op, unsigned lane, ConstantBufferRow &row) -> View {
			auto [a, b] = binary(id, op);
			for (auto [constant, value] : {std::pair{a, b}, std::pair{b, a}}) {
				auto source = component(shader, constant);
				if (source && source->lane == lane && (!lane || source->row == row)) {
					row = source->row;
					return value;
				}
			}
			return {};
		};
		// DXIL splits a full-register instruction into four scalar definitions.
		// The local xyz must be a distinct, contiguous set of computed values.
		View factor;
		unsigned lane = 0;
		for (; lane < 4; ++lane) {
			auto local = row_operand(ops[lane], "fadd ", lane, site.offset);
			auto value = row_operand(ops[lane + 4], "fmul ", lane, site.scale);
			if (!local.starts_with('%') || value.empty() || (lane && value != factor))
				break;
			factor = value;
			if (lane < 3) {
				auto rhs = expression(local);
				if (!(rhs.starts_with("fmul ") || rhs.starts_with("fadd ") || rhs.starts_with("call float @dx.op.tertiary.f32(")))
					break;
				inputs[lane] = ops[lane];
				inputs[lane + 3] = local;
			}
		}
		if (lane != 4 || !std::ranges::contains(ops.first(3), factor))
			continue;
		// All six definitions must share the insertion block. Earlier uses of
		// the local position (including output stores) retain the original IDs.
		auto prior = std::span(vertex_ops).subspan(block, i - block);
		auto start = std::ranges::lower_bound(prior, expression(inputs[3]).data(), {},
			[&](View id) { return expression(id).data(); });
		if (prior.end() - start < 3 || !std::ranges::equal(std::span(start, 3), std::span(inputs).last(3)))
			continue;
		site.component = unsigned(std::ranges::find(ops, factor) - ops.begin());
		sites.push_back({site, std::format("  {} = {}", ops[3], expression(ops[3])), std::move(inputs)});
	}
	return sites;
}

std::optional<DxilOutputs::Sample> DxilOutputs::sample(const Dx12ShaderInfo &shader, View call) const
{
	constexpr View prefix = "call %dx.types.ResRet.f32 @dx.op.sample";
	if (!call.starts_with(prefix) || !call.ends_with(')'))
		return {};
	call.remove_prefix(prefix.size());
	Sample lookup{};
	if (call.starts_with(".f32(i32 60,"))
		lookup.method = SampleMethod::Implicit;
	else if (call.starts_with("Bias.f32(i32 61,"))
		lookup.method = SampleMethod::Bias;
	else if (call.starts_with("Level.f32(i32 62,"))
		lookup.method = SampleMethod::Level;
	else if (call.starts_with("Grad.f32(i32 63,"))
		lookup.method = SampleMethod::Grad;
	else
		return {};
	constexpr View handle = "%dx.types.Handle ";
	auto args = call | std::views::split(View(", ")) | std::views::transform([](auto arg) { return View(arg); })
		| std::ranges::to<std::vector>();
	if (args.size() < 7 || !args[1].starts_with(handle) || !args[2].starts_with(handle))
		return {};
	lookup.handle = args[1].substr(handle.size());
	lookup.sampler = args[2].substr(handle.size());
	auto slot = dxil_handle_slot(expression(lookup.handle), "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 ");
	if (!slot || *slot >= std::size(shader.srv_dimension) || shader.srv_dimension[*slot] != D3D_SRV_DIMENSION_TEXTURE2D)
		return {};
	lookup.texture = *slot;
	for (unsigned i = 0; i < 2; ++i) {
		if (!args[3 + i].starts_with("float ") || args[3 + i] == "float undef")
			return {};
		lookup.uv[i] = args[3 + i].substr(6);
	}
	if (args.size() >= 11 && args[7] == "i32 0" && args[8] == "i32 0" && args[9] == "i32 undef") {
		if (lookup.method == SampleMethod::Implicit && args[10] == "float undef)")
			lookup.argument = View{};
		else if (args[10].starts_with("float ") && (lookup.method == SampleMethod::Level ||
		         (lookup.method == SampleMethod::Bias && args.size() == 12 && args[11] == "float undef)")))
			lookup.argument = args[10].substr(6, args[10].size() - 6 - args[10].ends_with(')'));
	}
	return lookup;
}

SampleIndex<DxilOutputs::Match> &DxilOutputs::index_samples(const Dx12ShaderInfo &shader)
{
	if (!sample_index) {
		auto &index = sample_index.emplace();
		for (unsigned i = 0; i < sample_order.size(); ++i) {
			auto id = sample_order[i];
			auto lookup = sample(shader, expression(id));
			if (!lookup)
				continue;
			auto sampler = dxil_handle_slot(expression(lookup->sampler), "call %dx.types.Handle @dx.op.createHandle(i32 57, i8 3, i32 ");
			if (sampler)
				index.add({lookup->method, lookup->texture, *sampler}, {id, *lookup, i});
		}
	}
	return *sample_index;
}

std::unordered_map<std::string_view, NormalDecode> DxilOutputs::normal_decodes() const
{
	std::unordered_map<View, NormalDecode> result;
	auto extract = [&](View id, char lane) -> View {
		constexpr View prefix = "extractvalue %dx.types.ResRet.f32 ";
		auto def = expression(id);
		if (!def.starts_with(prefix) || def.size() <= prefix.size() + 3 || def.back() != lane ||
		    def.substr(def.size() - 3, 2) != ", ")
			return {};
		return def.substr(prefix.size(), def.size() - prefix.size() - 3);
	};
	auto scaled = [&](View id) {
		auto [a, b] = binary(id, "fmul ");
		return b == "2.000000e+00" ? a : a == "2.000000e+00" ? b : View{};
	};
	auto remap = [&](View id) {
		auto [a, b] = binary(id, "fadd ");
		return b == "-1.000000e+00" ? a : a == "-1.000000e+00" ? b : View{};
	};
	constexpr View root = "call float @dx.op.unary.f32(i32 24, float ";
	for (const auto &[id, def] : definitions) {
		if (!def.starts_with(root) || !def.ends_with(')'))
			continue;
		auto [one, bound] = binary(def.substr(root.size(), def.size() - root.size() - 1), "fsub ");
		if (one != "1.000000e+00")
			continue;
		constexpr View minimum = "call float @dx.op.binary.f32(i32 36, float ";
		constexpr View saturate = "call float @dx.op.unary.f32(i32 7, float ";
		auto clamp = expression(bound);
		if (!clamp.ends_with(')'))
			continue;
		clamp.remove_suffix(1);
		View length;
		if (clamp.starts_with(minimum)) {
			clamp.remove_prefix(minimum.size());
			auto comma = clamp.find(", float ");
			if (comma == View::npos)
				continue;
			auto a = clamp.substr(0, comma), b = clamp.substr(comma + 8);
			length = a == one ? b : b == one ? a : View{};
		} else if (clamp.starts_with(saturate))
			length = clamp.substr(saturate.size());
		constexpr View dot = "call float @dx.op.dot2.f32(i32 54, float ";
		auto call = expression(length);
		if (!call.starts_with(dot) || !call.ends_with(')'))
			continue;
		auto args = call.substr(dot.size(), call.size() - dot.size() - 1) | std::views::split(View(", float "))
			| std::views::transform([](auto arg) { return View(arg); }) | std::ranges::to<std::vector>();
		if (args.size() != 4 || args[0] != args[2] || args[1] != args[3])
			continue;
		auto x = remap(args[0]), y = scaled(remap(args[1]));
		if (auto sample = extract(y, '3'); !sample.empty() && extract(scaled(x), '2') == sample)
			result[sample].ba = true;
		auto sample = extract(y, '1');
		if (sample.empty())
			continue;
		auto red = scaled(x);
		if (extract(red, '0') == sample) {
			result[sample].rg = true;
			continue;
		}
		// Fast math can reassociate 2 * (red * alpha).
		auto [a, b] = binary(red.empty() ? x : red, "fmul ");
		if (red.empty()) {
			if (auto value = scaled(a); !value.empty())
				a = value;
			else
				b = scaled(b);
		}
		if (extract(a, '3') == sample)
			std::swap(a, b);
		if (extract(a, '0') == sample && extract(b, '3') == sample)
			result[sample].red_alpha_green = true;
	}
	return result;
}

// A sample regex can constrain the operations between two lookups without
// capturing their operands. Collapse scalar lanes with the same dependencies.
static std::optional<std::string> sample_operations(std::string_view first, std::string_view next)
{
	using View = std::string_view;
	struct Operation {
		View name;
		std::vector<unsigned> inputs;
		unsigned lanes = 1;
		bool squared_length = false;
	};
	std::vector<Operation> ops{{"sample", {}}};
	std::unordered_map<View, unsigned> origins{{first, 0}};
	auto text = View(first.data(), next.data() - first.data());
	for (auto raw : text | std::views::split('\n')) {
		View line(raw);
		line = DxbcAssembly::trim(line.substr(0, line.find(';')));
		auto eq = line.find(" = ");
		if (!line.starts_with('%') || eq == View::npos)
			continue;
		const auto id = line.substr(0, eq);
		auto rhs = line.substr(eq + 3);
		std::vector<unsigned> inputs;
		std::array<View, 4> args;
		for (size_t p = rhs.find('%'); p != View::npos;) {
			auto last = rhs.find_first_not_of("0123456789", p + 1);
			auto operand = rhs.substr(p, last - p);
			if (auto it = origins.find(operand); it != origins.end()) {
				if (inputs.size() < args.size())
					args[inputs.size()] = operand;
				inputs.push_back(it->second);
			}
			p = rhs.find('%', last);
		}
		if (inputs.empty())
			continue;
		if (rhs.starts_with("extractvalue %dx.types.ResRet.f32 ")) {
			origins.emplace(id, inputs.front());
			continue;
		}
		View name;
		if (rhs.starts_with("fmul "))
			name = "mul";
		else if (rhs.starts_with("fadd ") || rhs.starts_with("fsub "))
			name = "add";
		else if (rhs.starts_with("call float @dx.op.dot2."))
			name = "dp2";
		else if (rhs.starts_with("call float @dx.op.dot3."))
			name = "dp3";
		else if (rhs.starts_with("call float @dx.op.dot4."))
			name = "dp4";
		else if (rhs.starts_with("call float @dx.op.tertiary.f32(i32 46,"))
			name = "mad";
		else if (rhs.starts_with("call float @dx.op.unary.f32(i32 7,"))
			name = ops[inputs.front()].squared_length ? "min" : "mov_sat";
		else if (rhs.starts_with("call float @dx.op.unary.f32(i32 24,"))
			name = "sqrt";
		else if (rhs.starts_with("call float @dx.op.unary.f32(i32 25,"))
			name = "rsq";
		else
			name = "unknown";
		const bool square = name == "dp2" && inputs.size() == 4 && args[0] == args[2] && args[1] == args[3];
		auto group = std::ranges::find_if(ops, [&](const Operation &op) {
			return op.name == name && op.inputs == inputs && op.lanes < 4 && op.squared_length == square;
		});
		if (group == ops.end()) {
			if (ops.size() >= 64)
				return {};
			origins.emplace(id, unsigned(ops.size()));
			ops.push_back({name, std::move(inputs), 1, square});
		} else {
			++group->lanes;
			origins.emplace(id, unsigned(group - ops.begin()));
		}
	}
	std::string result;
	for (size_t i = 1; i < ops.size(); ++i) {
		auto name = ops[i].name;
		if (name == "mul" && i + 1 < ops.size() && ops[i + 1].name == "add" &&
		    ops[i + 1].inputs.size() == 1 && ops[i + 1].inputs.front() == i && ops[i + 1].lanes == ops[i].lanes) {
			name = "mad";
			++i;
		}
		result += name;
		result += " _\n";
	}
	return result;
}

std::vector<SampleContext> DxilOutputs::contexts(const Dx12ShaderInfo &shader, std::vector<SampleContext> *sequence)
{
	auto &index = index_samples(shader);
	struct Multiplier {
		View source;
		unsigned mask = 0;
	};
	std::unordered_map<View, Multiplier> multipliers;
	constexpr View sample_value = "extractvalue %dx.types.ResRet.f32 ";
	auto term = [&](View id, unsigned &lane) -> std::optional<SampleBlends<View>::Term> {
		auto [sample, weight] = binary(id, "fmul ");
		if (weight.starts_with('%'))
			std::swap(sample, weight);
		auto factor = DxbcAssembly::number<float>(weight);
		auto value = expression(sample);
		if (!factor || !std::isfinite(*factor) || !value.starts_with(sample_value) || value.size() <= sample_value.size() + 3 ||
		    value.back() < '0' || value.back() > '3')
			return {};
		lane = value.back() - '0';
		return SampleBlends<View>::Term{value.substr(sample_value.size(), value.size() - sample_value.size() - 3), *factor};
	};
	for (const auto &[id, def] : definitions) {
		if (def.starts_with("fadd ")) {
			auto [left, right] = binary(id, "fadd ");
			unsigned x, y;
			auto a = term(left, x), b = term(right, y);
			if (a && b && x == y)
				blends.record(*a, *b, x, id);
			continue;
		}
		if (!def.starts_with("fmul "))
			continue;
		auto [a, b] = binary(id, "fmul ");
		auto operand = [&](View value) {
			auto source = expression(value);
			// DXC can fold a later scalar gain into just some lanes of the tint.
			if (def.starts_with("fmul fast ") && source.starts_with("fmul fast ")) {
				auto [x, y] = binary(value, "fmul ");
				if (x.starts_with('%'))
					std::swap(x, y);
				if (auto gain = DxbcAssembly::number<float>(x); gain && std::isfinite(*gain) && *gain != 0)
					return expression(y);
			}
			return source;
		};
		auto color = operand(a), factor = operand(b);
		if (factor.starts_with(sample_value))
			std::swap(color, factor);
		if (!color.starts_with(sample_value) || !factor.starts_with(buffer_value) ||
		    color.size() <= sample_value.size() + 3 || factor.size() <= buffer_value.size() + 3 ||
		    color.substr(color.size() - 3) != factor.substr(factor.size() - 3) || color.back() < '0' || color.back() > '3')
			continue;
		auto &item = multipliers[color.substr(sample_value.size(), color.size() - sample_value.size() - 3)];
		auto source = buffer_source(factor);
		if (!item.mask)
			item.source = source;
		item.mask |= item.source == source ? 1u << (color.back() - '0') : 16u;
	}
	auto normals = normal_decodes();
	return index.contexts([&](SampleKey key, const Match &match, std::vector<SampleContext> &result) {
		const auto &lookup = match.lookup;
		if (!lookup.argument)
			return;
		auto uv = lookup.uv;
		UVTransform transform = InputUV{0, 1};
		std::array<View, 2> zw;
		const auto x = expression(uv[0]);
		if (x.starts_with("select ")) {
			uint32_t condition = 0;
			for (unsigned i = 0; i < 2; ++i) {
				auto select = DxbcAssembly::assembly_instruction(expression(uv[i]));
				const auto &args = select.operands;
				if (select.opcode != "select" || args.size() != 3 || !args[0].starts_with("i1 %") ||
				    !args[1].starts_with("float %") || !args[2].starts_with("float %"))
					return;
				auto id = DxbcAssembly::number<uint32_t>(args[0].substr(4));
				if (!id || (i && condition != *id))
					return;
				condition = *id;
				zw[i] = args[1].substr(6);
				uv[i] = args[2].substr(6);
			}
			transform = SelectedUV{condition};
		} else if (x.starts_with("fmul ")) {
			for (unsigned i = 0; i < 2; ++i) {
				auto [coordinate, factor] = binary(uv[i], "fmul ");
				if (expression(coordinate).starts_with(buffer_value))
					std::swap(coordinate, factor);
				auto scale = component(shader, factor);
				if (!scale || (i && std::get<ConstantBufferComponent>(transform) != *scale))
					return;
				transform = *scale;
				uv[i] = coordinate;
			}
		} else if (x.starts_with("fsub ") || x.starts_with("fadd ")) {
			const bool subtract = x.starts_with("fsub ");
			std::array<View, 2> factors[2];
			for (unsigned i = 0; i < 2; ++i) {
				auto [base, offset] = binary(uv[i], subtract ? "fsub " : "fadd ");
				if (!subtract && expression(base).starts_with("fmul "))
					std::swap(base, offset);
				auto [a, b] = binary(offset, "fmul ");
				if (!a.starts_with('%') || !b.starts_with('%') || a == b)
					return;
				factors[i] = {a, b};
				uv[i] = base;
			}
			// DXIL scalarizes the vector multiply and may commute either lane.
			if (std::ranges::count_if(factors[0], [&](View factor) { return std::ranges::contains(factors[1], factor); }) != 1)
				return;
			transform = subtract ? UVOffset::Subtract : UVOffset::Add;
		}
		std::array<unsigned, 2> components;
		unsigned input = 0;
		for (; input < shader.input_rows.size(); ++input) {
			auto row = shader.input_rows[input];
			if (row.id == UINT8_MAX)
				continue;
			const auto prefix = std::format("call float @dx.op.loadInput.f32(i32 4, i32 {}, i32 {}, i8 ", row.id, row.row);
			auto lane = [&](View source) -> unsigned {
				constexpr View suffix = ", i32 undef)";
				auto load = expression(source);
				if (load.size() != prefix.size() + 1 + suffix.size() || !load.starts_with(prefix) || !load.ends_with(suffix))
					return UINT_MAX;
				return load[prefix.size()] - '0';
			};
			components = {lane(uv[0]), lane(uv[1])};
			if (std::holds_alternative<InputUV>(transform) && components[0] < 4 && components[1] < 4) {
				transform = components;
				break;
			}
			if (components[0] == 0 && components[1] == 1 &&
			    (!std::holds_alternative<SelectedUV>(transform) || (lane(zw[0]) == 2 && lane(zw[1]) == 3)))
				break;
		}
		if (input == shader.input_rows.size())
			return;
		SampleContext context{key, input, match.sequence, transform};
		if (auto it = normals.find(match.id); it != normals.end())
			context.normal = it->second;
		if (auto arg = *lookup.argument; !arg.empty()) {
			if (auto number = DxbcAssembly::number<float>(arg))
				context.argument = *number;
			else if (auto source = component(shader, arg); source && !source->lane)
				context.argument = source->row;
			else {
				auto [left, right] = binary(arg, "fadd ");
				auto a = component(shader, left), b = component(shader, right);
				if (!a || !b || a->lane || b->lane) {
					if (sequence)
						sequence->push_back(std::move(context));
					return;
				}
				context.argument.emplace<BufferSum>(a->row, b->row);
			}
		}
		if (!result.empty() && context.forms_pair_with(result.back()))
			if (auto first = index.resolve(result.back().key))
				if (auto blend = blends.find(first->id, match.id)) {
					context.blend_with_previous = blend->weights;
					auto target = std::ranges::find(colors, blend->result);
					if (target != colors.end() && std::find(target + 1, colors.end(), blend->result) == colors.end())
						context.blend_target = unsigned(target - colors.begin());
				}
		if (auto it = multipliers.find(match.id); it != multipliers.end() && (it->second.mask == 7 || it->second.mask == 15)) {
			context.multiplier = buffer(shader, it->second.source);
			if (it->second.mask == 7)
				context.mask = "xyz";
		}
		if (sequence)
			sequence->push_back(context);
		result.push_back(std::move(context));
	});
}

bool DxilOutputs::replace_samples(std::string &text, const Dx12ShaderInfo &shader, std::span<const SampleReplacement> replacements)
{
	auto &index = index_samples(shader);
	const auto entry = shader_entry(text);
	for (const auto &request : replacements) {
		auto match = index.resolve(request.source);
		if (!match)
			return false;
		const auto id = match->id, handle = match->lookup.handle;
		const auto call = expression(id);
		const auto at = text.find(std::format("\n  {} = {}", id, call), entry);
		if (at >= text.find("\n}", entry))
			return false;
		const auto insert = text.find('\n', at + 1) + 1;
		const auto prefix = SampleReplacement::prefix(id.substr(1), request.layers);
		const auto previous = request.layers > 1 ? SampleReplacement::prefix(id.substr(1), request.layers - 1) : std::string{};
		if (text.contains(prefix + "size = "))
			return false;
		const auto offset = handle.data() - call.data();
		auto code = std::format(
			"  {0}size = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle %zz_d3dmigoto_t{1}, i32 0)\n"
			"  {0}width = extractvalue %dx.types.Dimensions {0}size, 0\n"
			"  {0}active = icmp ne i32 {0}width, 0\n"
			"  {0}sample = {2}%zz_d3dmigoto_t{1}{3}\n",
			prefix, request.replacement, call.substr(0, offset), call.substr(offset + handle.size()));
		if (!select_sample(text, insert, id, prefix, std::move(code), previous))
			return false;
	}
	if (!text.contains("%dx.types.Dimensions = type"))
		text.insert(entry, "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n");
	if (!text.contains("declare %dx.types.Dimensions @dx.op.getDimensions("))
		text += "\ndeclare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)\n";
	return true;
}

std::string_view DxilOutputs::squared_length(View scale) const
{
	constexpr View rsqrt = "call float @dx.op.unary.f32(i32 25, float ";
	auto inverse = expression(scale);
	if (!inverse.starts_with(rsqrt) || !inverse.ends_with(')'))
		return {};
	return inverse.substr(rsqrt.size(), inverse.size() - rsqrt.size() - 1);
}

std::optional<std::array<std::string_view, 3>> DxilOutputs::dot_source(View id) const
{
	auto dot = dot_operands<3>(expression(id));
	if (!dot || !std::ranges::equal(std::span(*dot).first<3>(), std::span(*dot).last<3>()))
		return {};
	return std::array{(*dot)[0], (*dot)[1], (*dot)[2]};
}

bool DxilOutputs::available_at_return(const std::string &text, const std::array<View, 3> &ids) const
{
	const auto entry = shader_entry(text);
	auto ret = text.find("ret void", entry);
	if (ret == text.npos || ret >= text.find("\n}", entry))
		return false;
	DxilControlFlow flow;
	std::array locations{expression(ids[0]).data(), expression(ids[1]).data(), expression(ids[2]).data()};
	std::array<View, 3> blocks{};
	for (auto raw : View(text).substr(entry, ret - entry) | std::views::split('\n')) {
		View line(raw);
		if (!flow.read_label(line))
			return false;
		for (size_t i = 0; i < locations.size(); ++i)
			if (locations[i] >= line.data() && locations[i] < line.data() + line.size())
				blocks[i] = flow.block;
	}
	for (size_t i = 0; i < blocks.size(); ++i)
		if (blocks[i].empty() || ((!i || blocks[i] != blocks[i - 1]) && !flow.dominates(blocks[i], flow.block)))
			return false;
	return true;
}

std::string_view DxilOutputs::unclamp_length(View squared, std::optional<float> &minimum) const
{
	constexpr View maximum = "call float @dx.op.binary.f32(i32 35, float ";
	auto bound = expression(squared);
	if (!bound.starts_with(maximum) || !bound.ends_with(')'))
		return squared;
	auto args = bound.substr(maximum.size(), bound.size() - maximum.size() - 1);
	auto comma = args.find(", float ");
	if (comma == View::npos)
		return {};
	auto a = args.substr(0, comma), b = args.substr(comma + 8);
	if (!a.starts_with('%'))
		std::swap(a, b);
	minimum = literal(b);
	return minimum ? a : View{};
}

std::optional<std::array<std::string_view, 3>> DxilOutputs::squared_terms(View id) const
{
	if (auto source = dot_source(id))
		return source;
	auto [pair, last] = binary(id, "fadd ");
	if (pair.empty())
		return {};
	if (!expression(pair).starts_with("fadd "))
		std::swap(pair, last);
	auto [first, second] = binary(pair, "fadd ");
	std::array terms{first, second, last};
	for (auto &term : terms) {
		auto [a, b] = binary(term, "fmul ");
		if (a.empty() || a != b)
			return {};
		term = a;
	}
	return terms;
}

std::string_view DxilOutputs::unbias(View id, View op) const
{
	auto [left, right] = binary(id, op);
	constexpr View half = "5.000000e-01";
	return left == half ? right : right == half ? left : View{};
}

bool DxilOutputs::packs_vector(const std::array<View, 3> &components) const
{
	// The compiler can hoist either part of n * 0.5 + 0.5 across the merge
	// with a different encoding. All three lanes must come from the same edge.
	auto matches = [&](View value, View component, View &edge) {
		constexpr View prefix = "phi float [ ", separator = " ], [ ";
		constexpr std::array<View, 2> operations{"fadd ", "fmul "};
		auto remaining = std::span<const View>(operations);
		while (!remaining.empty() && !expression(value).starts_with(prefix)) {
			value = unbias(value, remaining.front());
			remaining = remaining.subspan(1);
		}
		if (remaining.empty() && value == component)
			return true;
		auto phi = expression(value);
		if (!phi.starts_with(prefix) || !phi.ends_with(" ]"))
			return false;
		phi.remove_prefix(prefix.size());
		phi.remove_suffix(2);
		auto split = phi.find(separator);
		if (split == View::npos || phi.find(separator, split + separator.size()) != View::npos)
			return false;
		for (auto arm : {phi.substr(0, split), phi.substr(split + separator.size())}) {
			auto comma = arm.find(", %");
			if (comma == View::npos)
				return false;
			auto label = arm.substr(comma + 2);
			if (!edge.empty() && edge != label)
				continue;
			auto source = arm.substr(0, comma);
			for (auto op : remaining)
				source = unbias(source, op);
			if (source == component) {
				edge = label;
				return true;
			}
		}
		return false;
	};
	for (const auto &target : colors) {
		View edge;
		if (matches(target[0], components[0], edge) && matches(target[1], components[1], edge) &&
		    matches(target[2], components[2], edge))
			return true;
	}
	return false;
}

ShaderCandidates<VectorNormalization, std::array<std::string_view, 3>> DxilOutputs::unit_vectors() const
{
	struct Candidate {
		VectorNormalization unit;
		View squared;
		std::array<View, 3> source;
		std::array<View, 3> components{};
	};
	std::unordered_map<View, Candidate> candidates;
	for (auto [id, op] : definitions) {
		if (!op.starts_with("call float @dx.op.unary.f32("))
			continue;
		VectorNormalization unit{.has_length = false};
		auto squared = unclamp_length(squared_length(id), unit.minimum);
		if (auto source = dot_source(squared))
			candidates.emplace(id, Candidate{unit, squared, *source});
	}
	if (candidates.empty())
		return {};
	for (auto [id, op] : definitions) {
		if (!op.starts_with("fmul "))
			continue;
		auto [a, b] = binary(id, "fmul ");
		for (int i = 0; i < 2; ++i, std::swap(a, b)) {
			auto found = candidates.find(a);
			if (found == candidates.end())
				continue;
			auto &candidate = found->second;
			if (b == candidate.squared)
				candidate.unit.has_length = true;
			for (unsigned lane = 0; lane < 3; ++lane)
				if (b == candidate.source[lane]) {
					auto &component = candidate.components[lane];
					if (!component.empty() && component != id)
						return {};
					component = id;
				}
		}
	}
	ShaderCandidates<VectorNormalization, std::array<View, 3>> result;
	for (auto &[scale, candidate] : candidates) {
		auto &unit = candidate.unit;
		if (std::ranges::contains(candidate.components, View{}))
			continue;
		unit.packed = !unit.has_length && packs_vector(candidate.components);
		result.add(unit, candidate.components);
	}
	return result;
}

ShaderCandidates<ConstantBufferRow, DxilNormalTransform> DxilOutputs::normal_transforms(const Dx12ShaderInfo &shader) const
{
	struct Product {
		ConstantBufferComponent coefficient;
		View value, normal;
	};
	auto product = [&](View a, View b) -> std::optional<Product> {
		if (auto row = component(shader, a))
			return Product{*row, a, b};
		if (auto row = component(shader, b))
			return Product{*row, b, a};
		return {};
	};
	auto accumulate = [&](View id) -> std::pair<std::optional<Product>, View> {
		constexpr View mad = "call float @dx.op.tertiary.f32(i32 46, float ";
		auto call = expression(id);
		if (call.starts_with(mad) && call.ends_with(')')) {
			auto args = call.substr(mad.size(), call.size() - mad.size() - 1);
			auto first = args.find(", float "), last = args.rfind(", float ");
			if (first != last)
				return {product(args.substr(0, first), args.substr(first + 8, last - first - 8)), args.substr(last + 8)};
		}
		auto [left, right] = binary(id, "fadd ");
		for (int i = 0; i < 2; ++i, std::swap(left, right)) {
			auto [a, b] = binary(left, "fmul ");
			if (auto term = product(a, b))
				return {term, right};
		}
		return {};
	};
	struct Partial {
		DxilNormalTransform transform;
		unsigned lanes = 0;
	};
	std::map<std::pair<ConstantBufferRow, std::array<View, 3>>, Partial> products;
	for (auto [id, op] : definitions) {
		if (!op.starts_with("fadd ") && !op.starts_with("call float @dx.op.tertiary.f32("))
			continue;
		auto [outer, sum] = accumulate(id);
		if (!outer || outer->coefficient.lane >= 2)
			continue;
		auto [middle, initial] = accumulate(sum);
		auto [a, b] = binary(initial, "fmul ");
		auto inner = product(a, b);
		if (!middle || !inner)
			continue;
		std::array terms{*inner, *middle, *outer};
		std::ranges::sort(terms, {}, [](const Product &term) { return term.coefficient.row; });
		auto [first, lane] = terms[0].coefficient;
		if (terms[1].coefficient != ConstantBufferComponent{{first.slot, first.index + 1}, lane} ||
		    terms[2].coefficient != ConstantBufferComponent{{first.slot, first.index + 2}, lane})
			continue;
		auto [scale, x] = binary(terms[0].normal, "fmul ");
		for (int i = 0; i < 2; ++i, std::swap(scale, x)) {
			auto source = dot_source(squared_length(scale));
			if (!source || (*source)[0] != x)
				continue;
			auto axis = [&](unsigned axis) {
				auto [u, v] = binary(terms[axis].normal, "fmul ");
				return (u == scale && v == (*source)[axis]) || (v == scale && u == (*source)[axis]);
			};
			if (!axis(1) || !axis(2))
				continue;
			std::array normal{terms[0].normal, terms[1].normal, terms[2].normal};
			auto &[found, lanes] = products[{first, normal}];
			if (lanes & (1u << lane))
				return {};
			found.first = first;
			found.normal = normal;
			for (unsigned row = 0; row < 3; ++row) {
				auto load = expression(buffer_source(expression(terms[row].value)));
				if (lanes && found.loads[row] != load)
					return {};
				found.loads[row] = load;
			}
			lanes |= 1u << lane;
			break;
		}
	}
	ShaderCandidates<ConstantBufferRow, DxilNormalTransform> result;
	for (auto &[transform, lanes] : products | std::views::values)
		if (lanes == 3)
			result.add(transform.first, std::move(transform));
	return result;
}

static std::string dxil_row_load(std::string_view load, unsigned index)
{
	return std::format("{}{})", load.substr(0, load.rfind(", i32 ") + 6), index);
}

std::optional<DxilNormalTransform> DxilOutputs::view_transform(const Dx12ShaderInfo &shader,
	std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch) const
{
	auto normal = encoded_half_normal();
	if (!normal)
		return {};
	std::optional<CameraPosition> camera;
	View load;
	for (auto [id, op] : definitions) {
		constexpr View root = "call float @dx.op.unary.f32(i32 24, float ";
		if (!op.starts_with("call float @dx.op.unary.f32("))
			continue;
		auto squared = op.starts_with(root) && op.ends_with(')') ?
			op.substr(root.size(), op.size() - root.size() - 1) : squared_length(id);
		std::optional<float> minimum;
		squared = unclamp_length(squared, minimum);
		if (squared.empty())
			continue;
		auto source = squared_terms(squared);
		if (!source)
			continue;
		CameraPosition candidate{};
		View buffer_id;
		std::array<View, 3> position;
		unsigned lane = 0;
		for (; lane < 3; ++lane) {
			auto [origin, input] = binary((*source)[lane], "fsub ");
			auto component_id = component(shader, origin);
			if (!component_id || component_id->lane != lane || component_id->row.slot >= std::size(shader.cb_bytes))
				break;
			auto row_id = buffer_source(expression(origin));
			if (lane && buffer_id != row_id)
				break;
			buffer_id = row_id;
			candidate.row = component_id->row;
			position[lane] = expression(input);
		}
		if (lane != 3)
			continue;
		unsigned split = 0;
		for (unsigned i = 0; i < shader.input_rows.size(); ++i) {
			auto row = shader.input_rows[i];
			if (row.id == UINT8_MAX)
				continue;
			auto prefix = std::format("call float @dx.op.loadInput.f32(i32 4, i32 {}, i32 {}, i8 ", row.id, row.row);
			if (position[0] == prefix + "0, i32 undef)" && position[1] == prefix + "1, i32 undef)" &&
			    position[2] == prefix + "2, i32 undef)") {
				candidate.inputs = i;
				break;
			}
			auto w = prefix + "3, i32 undef)";
			for (unsigned axis = 0; axis < 3; ++axis)
				if (position[axis] == w) {
					std::get<CameraPosition::Split>(candidate.inputs)[axis] = i;
					split |= 1u << axis;
				}
		}
		if (std::holds_alternative<CameraPosition::Split>(candidate.inputs) && split != 7)
			continue;
		candidate.rows = shader.cb_bytes[candidate.row.slot] / 16;
		if (camera && *camera != candidate)
			return {};
		camera = candidate;
		load = expression(buffer_id);
	}
	if (!camera)
		return {};
	auto basis = InferViewBasis(*shader.declarations, *camera, normal->target, providers, scratch);
	if (!basis)
		return {};
	DxilNormalTransform transform{*basis, normal->components};
	transform.half = true;
	for (unsigned i = 0; i < 3; ++i)
		transform.loads[i] = dxil_row_load(load, basis->index + i);
	return transform;
}

std::optional<DxilOutputs::HalfNormal> DxilOutputs::encoded_half_normal() const
{
	auto half_product = [&](View value, View scale, View component) {
		if (value == scale)
			return component == "2.000000e+00";
		auto [left, right] = binary(value, "fmul ");
		for (int order = 0; order < 2; ++order, std::swap(left, right)) {
			if (left == component && unbias(right, "fmul ") == scale)
				return true;
			if (left == scale) {
				if (unbias(right, "fmul ") == component)
					return true;
				auto factor = DxbcAssembly::number<float>(right);
				auto source = DxbcAssembly::number<float>(component);
				if (factor && source && *factor * 2 == *source)
					return true;
			}
			if (left == "5.000000e-01") {
				auto [a, b] = binary(right, "fmul ");
				if ((a == scale && b == component) || (a == component && b == scale))
					return true;
			}
		}
		return false;
	};
	std::optional<HalfNormal> found;
	for (unsigned index = 0; index < colors.size(); ++index) {
		const auto &target = colors[index];
		std::array<View, 3> half;
		std::ranges::transform(target | std::views::take(3), half.begin(), [&](View id) { return unbias(id, "fadd "); });
		if (std::ranges::contains(half, View{}))
			continue;
		auto [left, right] = binary(half[0], "fmul ");
		auto [a, b] = binary(left, "fmul ");
		auto [c, d] = binary(right, "fmul ");
		for (View scale : {half[0], left, right, a, b, c, d}) {
			auto source = dot_source(squared_length(scale));
			if (!source)
				continue;
			if (!half_product(half[0], scale, (*source)[0]) || !half_product(half[1], scale, (*source)[1]) ||
			    !half_product(half[2], scale, (*source)[2]))
				continue;
			if (found)
				return {};
			found.emplace(index, half);
			break;
		}
	}
	return found;
}

static DxilPatchOutcome inspect_patch(const Dx12ShaderInfo &original, DxilPatched *patched, std::string *why);

static DxilPatchOutcome DxilPatchShader(const Dx12ShaderInfo *shader, std::span<const ShaderRegexGroup *const> groups,
		std::span<const ShaderRegexGroup *const> inferred, std::span<const MaterialAlias> aliases,
		DxilPatched *patched, std::string *why)
{
	std::string original, text, errors;
	if (!Dx12DxcDisassemble(shader->bytecode, shader->size, &original, &errors)) {
		*why = "could not be disassembled: " + errors;
		return Dx12DxcAvailable() ? DxilPatchOutcome::FAILED : DxilPatchOutcome::DEPENDENCY;
	}
	original.erase(std::remove(original.begin(), original.end(), '\r'), original.end());
	text = original;

	std::string declaration_failure, pattern_failure;
	ShaderRegexScratch scratch;
	std::optional<DxilOutputs> outputs;
	auto bind_samplers = [&](std::string &candidate, const ShaderPatch &program, std::string &error) {
		// The draw-time sampler mask only tracks mod bindings. Resolve
		// inherited samplers against the game's space-zero resource table.
		for (unsigned mask = program.inherited_samplers; mask; mask &= mask - 1) {
			const unsigned slot = std::countr_zero(mask);
			if (candidate.contains(std::format("%zz_dxbc_s{} = ", slot)))
				continue;
			unsigned range;
			if (!shader->declarations->contains(std::format("dcl_sampler s{}, mode_default\n", slot)) ||
			    !add_aux_resource(&candidate, slot, true, &range, &error, true) ||
			    !add_handle(&candidate, slot, range, false, true, &error))
				return false;
		}
		return true;
	};
	ShaderPatchInference inference_state;
	uint64_t projected_stores = 0;
	bool atlas_patched = false;
	bool emission_patched = false;
	ColorPatchChain colors(patched->groups, [&](const ShaderPatch &program, auto providers) {
		auto trial = text;
		for (const auto *provider : providers)
			for (const auto &declaration : provider->dxil_declarations)
				if (!add_declaration(&trial, declaration, &declaration_failure, patched->raw_reads))
					return false;
		if (!PatchDxilProgram(trial, shader_entry(trial), *shader, program, patched->groups.size()))
			return false;
		text.swap(trial);
		return true;
	});
	while (!groups.empty()) {
		const auto *group = groups.front();
		groups = groups.subspan(1);
		// Only legacy providers follow their mapping in the explicit cache candidates.
		const auto providers = groups.first(group->projection ?
			std::ranges::find_if(groups, &ShaderRegexGroup::dxil) - groups.begin() : 0);
		groups = groups.subspan(providers.size());
		if (colors.queue(*group))
			continue;
		const bool emission = group->pixel_map && group->pixel_map->kind == PixelMapPatch::Kind::Emission;
		if (emission && emission_patched)
			continue;
		std::string saved = text;
		bool match = true;

		if (group->dxil_atlas && (atlas_patched || !PatchDxilAtlas(&text, shader_entry(text), *group->dxil_atlas)))
			continue;
		for (const DxilDeclaration &declaration : group->dxil_declarations) {
			std::string declaration_error;
			if (!add_declaration(&text, declaration, &declaration_error, patched->raw_reads)) {
				text = saved;
				declaration_failure = declaration_error;
				match = false;
				break;
			}
		}
		if (!match)
			continue;

		if (group->translated && !PatchDxilProgram(text, shader_entry(text), *shader, *group->translated, patched->groups.size())) {
			text = saved;
			continue;
		}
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
		if (match && group->projection && !shader->declarations)
			match = false;
		if (match && group->projection) {
			const auto &projection = *group->projection;
			if ((projection.normal || projection.sample || projection.uv) && !outputs && !outputs.emplace().read(original, *shader)) {
				outputs.reset();
				text.swap(saved);
				continue;
			}
			auto half_normal = projection.normal ? outputs->encoded_half_normal() : std::nullopt;
			if (projection.normal && !half_normal) {
				text.swap(saved);
				continue;
			}
			auto ordinal = patched->groups.size();
			match = ApplyShaderProjections(*shader->declarations, *group, providers, patched->groups, G->IniParamsReg, scratch,
					[&](const ShaderPatch &program) {
				DxilProjectionInputs inputs;
				if (half_normal)
					inputs.half_normal = half_normal->components;
				if (program.reads_sample && !outputs->color_sample(*shader, program.colors.begin()->first, inputs))
					return false;
				auto candidate = text;
				std::string error;
				if (projection.shared) {
					for (auto [kind, reg] : program.resources) {
						const auto declaration = PatchDxilDeclaration({kind, reg});
						const bool occupied = declaration.sampler ? (shader->samplers & (1u << reg)) != 0 :
							(shader->srv[reg / 64] & (1ull << (reg % 64))) != 0;
						if ((occupied && !declaration.uav && !declaration.raw_read) ||
						    !add_declaration(&candidate, declaration, &error, patched->raw_reads))
							return false;
					}
				}
				if (!bind_samplers(candidate, program, error))
					return false;
				if (!program.sample_overrides.empty()) {
					if (!outputs && !outputs.emplace().read(original, *shader)) {
						outputs.reset();
						return false;
					}
					if (!outputs->replace_samples(candidate, *shader, program.sample_overrides))
						return false;
					inference_state.commit(*shader->declarations, program.sample_overrides);
				} else if (!PatchDxilProgram(candidate, shader_entry(candidate), *shader, program, ordinal, inputs))
					return false;
				projected_stores |= program.store_mask();
				text.swap(candidate);
				++ordinal;
				return true;
			});
			if (!match)
				text = std::move(saved);
			continue;
		}
		if (!match) {
			text = saved;
			continue;
		}
		atlas_patched |= bool(group->dxil_atlas);
		emission_patched |= emission;
		patched->groups.push_back(group);
	}

	colors.flush();
	if (!inferred.empty() && shader->stage == DX12_STAGE_VS) {
		if (patched->groups.empty() && outputs.emplace().read(original, *shader)) {
			auto patch = InferVertexPatch(*shader->declarations, original, outputs->vertex_sites(*shader), inferred, scratch);
			if (patch) {
				if (!patch->site.rows.empty())
					outputs->bind_vertex_rows(patch->site, original, *shader);
				auto trial = text;
				if (std::ranges::all_of(patch->program->resources, [&](auto resource) {
					    return add_declaration(&trial, PatchDxilDeclaration(resource), &declaration_failure, patched->raw_reads);
				    }) && PatchDxilProgram(trial, shader_entry(trial), *shader, *patch->program, 0, {.vertex = &patch->site})) {
					text.swap(trial);
					patched->groups.push_back(patch->provider);
				}
			}
		}
	} else if (!inferred.empty()) {
		std::vector<SampleContext> contexts, sequence;
		const bool needs_sequence = std::ranges::contains(inferred, ShaderRegexGroup::SelectSamples, &ShaderRegexGroup::inference);
		const bool needs_transform = std::ranges::contains(inferred, ShaderRegexGroup::TransformNormal, &ShaderRegexGroup::inference);
		const bool needs_unit = std::ranges::contains(inferred, ShaderRegexGroup::NormalizeVector, &ShaderRegexGroup::inference);
		if ((needs_transform || needs_unit || std::ranges::any_of(inferred, &ShaderRegexGroup::infers_samples)) &&
		    (outputs || outputs.emplace().read(original, *shader)))
			contexts = outputs->contexts(*shader, needs_sequence ? &sequence : nullptr);
		SampleContext::link_sequence(sequence, [&](const SampleContext &first, const SampleContext &next, bool consecutive)
				-> std::optional<std::string> {
			auto from = outputs->sample_order[first.sequence], to = outputs->sample_order[next.sequence];
			if (!consecutive)
				return SampleContext::opaque_interval(std::count(from.data(), to.data(), '\n') - 1);
			return sample_operations(from, to);
		});
		auto next_ordinal = patched->groups.size();
		std::vector<GuardSite> guards;
		if (std::ranges::contains(inferred, ShaderRegexGroup::GuardInstruction, &ShaderRegexGroup::inference) &&
		    (outputs || outputs.emplace().read(original, *shader)))
			guards = outputs->guard_sites(original, *shader);
		ShaderCandidates<ConstantBufferRow, DxilNormalTransform> transforms;
		if (needs_transform && outputs) {
			transforms = outputs->normal_transforms(*shader);
			if (transforms.shapes.empty() && std::ranges::contains(inferred, ShaderRegexGroup::InitializeNormal, &ShaderRegexGroup::inference))
				if (auto view = outputs->view_transform(*shader, inferred, scratch))
					transforms.add(view->first, std::move(*view));
		}
		ShaderCandidates<VectorNormalization, std::array<std::string_view, 3>> units;
		if (needs_unit && outputs)
			units = outputs->unit_vectors();
		std::map<ConstantBufferRow, std::string_view> loads;
		if (!units.shapes.empty()) {
			for (auto [id, op] : outputs->definitions)
				if (auto row = outputs->buffer(*shader, id))
					loads.try_emplace(*row, op);
		}
		inference_state.compose(*shader->declarations, contexts, sequence, aliases, guards, transforms.shapes, units.shapes,
			inferred, patched->groups, scratch,
			[&](std::span<const ShaderPatch> programs) {
				auto trial = text;
				std::string error;
				for (auto declaration : programs.front().resources)
					if (!add_declaration(&trial, PatchDxilDeclaration(declaration), &error, patched->raw_reads))
						return false;
				for (const auto &program : programs) {
					if (!bind_samplers(trial, program, error))
						return false;
					if (!program.sample_overrides.empty()) {
						if (!outputs->replace_samples(trial, *shader, program.sample_overrides))
							return false;
					} else {
						DxilProjectionInputs inputs;
						DxilNormalTransform basis{};
						if (program.normalized_basis) {
							basis.first = *program.normalized_basis;
							const auto index = *program.normal_source;
							basis.normal = units.sources[index];
							for (const auto &value : program.values) {
								if (value.op != ShaderPatch::Op::Buffer)
									continue;
								auto &load = basis.loads[value.b - basis.first.index];
								if (!load.empty())
									continue;
								auto row = loads.find({value.a, value.b});
								if (row == loads.end()) {
									if (!units.shapes[index].packed || value.a >= std::size(shader->cb_bytes) || value.b >= shader->cb_bytes[value.a] / 16)
										return false;
									row = loads.lower_bound({value.a, 0});
									if (row == loads.end() || row->first.slot != value.a)
										return false;
								}
								load = dxil_row_load(row->second, value.b);
							}
							inputs.transform = &basis;
						} else if (program.normal_source)
							inputs.transform = &transforms.sources[*program.normal_source];
						if (inputs.transform && !outputs->available_at_return(original, inputs.transform->normal))
							return false;
						if (program.sample_update) {
							auto source = outputs->sample_index->resolve(program.sample_update->source);
							if (!source || !trial.contains(std::format("\n  {} = {}", source->id, outputs->expression(source->id))))
								return false;
							inputs.sample = source->id;
							inputs.sampler = source->lookup.sampler;
							inputs.uv = source->lookup.uv;
							inputs.argument = source->lookup.argument.value_or(std::string_view{});
							if (auto key = program.sample_update->previous) {
								auto first = outputs->sample_index->resolve(*key);
								if (!first || !trial.contains(std::format("\n  {} = {}", first->id, outputs->expression(first->id))))
									return false;
								auto blend = outputs->blends.find(first->id, source->id);
								inputs.blend_samples = {first->id, source->id};
								inputs.blend_results = blend->result;
							}
						}
						if (!PatchDxilProgram(trial, shader_entry(trial), *shader, program, next_ordinal++, inputs))
							return false;
					}
				}
				text.swap(trial);
				return true;
			});
	}
	if (patched->groups.empty())
		if (!declaration_failure.empty()) {
			*why = declaration_failure;
			return DxilPatchOutcome::UNSUPPORTED;
		} else {
			*why = pattern_failure;
			return DxilPatchOutcome::NO_MATCH;
		}
	if (text == original)
		return DxilPatchOutcome::MATCH;
	patch_bindings(patched);
	// A replacement can write an existing game UAV without declaring a new
	// one, so the release guard must cover the original shader as well.
	uint64_t stores = 0;
	if (patched->uav || projected_stores) {
		if (shader->stage != DX12_STAGE_PS) {
			*why = "raw stores require a pixel shader";
			return DxilPatchOutcome::UNSUPPORTED;
		}
		for (const auto *group : patched->groups) {
			if (std::ranges::any_of(group->dxil_patterns, [](const auto &p) { return p.second.do_replace; }) ||
			    (!group->translated && !group->projection_provider && std::ranges::any_of(group->dxil_declarations, &DxilDeclaration::uav))) {
				*why = "writable DXIL UAVs are not enabled in this build";
				return DxilPatchOutcome::UNSUPPORTED;
			}
			if (group->translated)
				stores |= group->translated->store_mask();
		}
	}
	if (patched->uav != stores || shader->has_uav || !shader->reflected) {
		*why = "writable DXIL UAVs are not enabled in this build";
		return DxilPatchOutcome::UNSUPPORTED;
	}
	patched->uav |= projected_stores;
	// ResourceDescriptorHeap/SamplerDescriptorHeap access has no ordinary
	// binding metadata that can prove whether a dynamically selected resource
	// is writable. Refuse to patch such shaders conservatively.
	if (text.find("dx.op.createHandleFromHeap") != std::string::npos
	    || text.find("dx.op.createHandleForLib") != std::string::npos) {
		*why = "directly indexed DXIL descriptor heaps are not enabled in this build";
		return DxilPatchOutcome::UNSUPPORTED;
	}
	if (!renumber_ids(&text, why))
		return DxilPatchOutcome::UNSUPPORTED;
	HRESULT hr;
	if (!Dx12DxcAssemble(text, &patched->bytecode, &errors, &hr)) {
		*why = "could not be assembled or validated: " + errors;
		if (hr == E_INVALIDARG)
			return DxilPatchOutcome::UNSUPPORTED;
		return Dx12DxcCacheIdentity() ? DxilPatchOutcome::FAILED : DxilPatchOutcome::DEPENDENCY;
	}
	return inspect_patch(*shader, patched, why);
}

static DxilPatchOutcome inspect_patch(const Dx12ShaderInfo &original, DxilPatched *patched, std::string *why)
{
	// DxilPattern.Replace can alter resources without InsertDeclarations.
	// Inspect the validated container even when it came from disk.
	Dx12ShaderInfo final_info = {};
	bool no_heap_handles = false;
	if (!Dx12ReflectShaderResources(patched->bytecode.data(), patched->bytecode.size(), &final_info, &no_heap_handles)
	    || final_info.has_uav != bool(patched->uav) || final_info.uav != patched->uav
	    || (patched->uav && final_info.unmasked)) {
		patched->bytecode.clear();
		*why = "the patched shader has a writable UAV or could not be reflected";
		return DxilPatchOutcome::UNSUPPORTED;
	}
	if (!no_heap_handles) {
		std::string assembled, errors;
		if (!Dx12DxcDisassemble(patched->bytecode.data(), patched->bytecode.size(), &assembled, &errors)) {
			patched->bytecode.clear();
			*why = "the patched shader could not be inspected: " + errors;
			return Dx12DxcAvailable() ? DxilPatchOutcome::FAILED : DxilPatchOutcome::DEPENDENCY;
		}
		if (assembled.contains("dx.op.createHandleFromHeap") || assembled.contains("dx.op.createHandleForLib")) {
			patched->bytecode.clear();
			*why = "the patched shader directly indexes a descriptor heap";
			return DxilPatchOutcome::UNSUPPORTED;
		}
	}
	ID3D12ShaderReflection *reflection = NULL;
	if (!Dx12DxcReflect(patched->bytecode.data(), patched->bytecode.size(), &reflection)) {
		patched->bytecode.clear();
		*why = "the patched shader requirements could not be reflected";
		return Dx12DxcAvailable() ? DxilPatchOutcome::FAILED : DxilPatchOutcome::DEPENDENCY;
	}
	UINT64 requirements = reflection->GetRequiresFlags();
	uint64_t raw = 0;
	D3D12_SHADER_DESC desc;
	if (SUCCEEDED(reflection->GetDesc(&desc))) {
		for (UINT i = 0; i < desc.BoundResources; i++) {
			D3D12_SHADER_INPUT_BIND_DESC bind;
			if (FAILED(reflection->GetResourceBindingDesc(i, &bind)) || bind.Space)
				continue;
			if (bind.Type == D3D_SIT_TEXTURE && bind.Dimension == D3D_SRV_DIMENSION_TEXTURE2D &&
					bind.BindPoint < 128 && bind.BindCount == 1) {
				const UINT word = bind.BindPoint / 64;
				patched->retained_textures[word] |= original.srv[word] & (1ull << (bind.BindPoint % 64));
			}
			if (bind.Type == D3D_SIT_UAV_RWBYTEADDRESS && bind.BindCount == 1 && bind.BindPoint < 64)
				raw |= 1ull << bind.BindPoint;
			if (bind.Type == D3D_SIT_SAMPLER && bind.BindPoint < 16 && original.declarations &&
			    !original.declarations->contains(std::format("dcl_sampler s{}, ", bind.BindPoint)))
				final_info.samplers |= 1u << bind.BindPoint;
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
	if (raw != patched->uav) {
		patched->bytecode.clear();
		*why = "the raw UAV bindings differ from the translated stores";
		return DxilPatchOutcome::UNSUPPORTED;
	}
	// A cached match identifies the provider, but only live reads contribute bindings.
	final_info.srv[0] &= ~original.srv[0];
	final_info.srv[1] &= ~original.srv[1];
	patch_bindings(patched, &final_info);
	for (auto binding : patched->raw_reads) {
		if ((patched->uav & (1ull << binding.uav)) && (patched->srv[binding.srv / 64] & (1ull << (binding.srv % 64)))) {
			patched->bytecode.clear();
			*why = "a raw buffer cannot be bound as both a private SRV and a writable UAV";
			return DxilPatchOutcome::UNSUPPORTED;
		}
	}
	if (requirements & (D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING
	    | D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING)) {
		patched->bytecode.clear();
		*why = "the patched shader directly indexes a descriptor heap";
		return DxilPatchOutcome::UNSUPPORTED;
	}
	return DxilPatchOutcome::PATCHED;
}

bool DxilRetryCachedShader(const Dx12ShaderInfo *original, const Dx12ShaderInfo *patched, bool preparing)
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
			const auto &key = found->first;
			if (key.hash != original->hash || key.config != shader_regex_hash || key.reg != G->IniParamsReg)
				return false;
			if (&found->second.shader == patched) {
				materials = key.materials;
				break;
			}
		}
		if (!found->second.loaded_from)
			return false;
		// Only the shim thread can retire the patch and schedule relinking.
		if (preparing)
			return true;
		cached = &found->second;
		file.swap(cached->loaded_from);
		// A draw scope may still refer to the original bytecode.
		cached->retry = std::make_unique<CacheEntry>();
		cached->retired.store(true);
	}
	// The PSO can fail for reasons unrelated to the shader, such as an incompatible layout.
	auto rebuilt = DxilGameShader(original, DxilPatchUse::Prepare, nullptr, materials);
	if (!materials.any())
		Dx12RelinkShader(original);
	if (!rebuilt || cached->bytecode == cached->retry->bytecode)
		return false;
	if (G->dx12_cache_patched_shaders)
		file->discard();
	return true;
}

static bool compatible_ini_params(const Dx12ShaderInfo &shader, unsigned reg)
{
	Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
	if (!Dx12DxcReflect(shader.bytecode, shader.size, &reflection))
		return false;
	D3D12_SHADER_DESC desc;
	if (FAILED(reflection->GetDesc(&desc)))
		return false;
	for (UINT i = 0; i < desc.BoundResources; ++i) {
		D3D12_SHADER_INPUT_BIND_DESC binding;
		if (FAILED(reflection->GetResourceBindingDesc(i, &binding)))
			return false;
		if (!binding.Space && binding.BindPoint == reg && binding.Type == D3D_SIT_TEXTURE)
			return binding.BindCount == 1 && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE1D &&
				binding.ReturnType == D3D_RETURN_TYPE_FLOAT;
	}
	return false;
}

struct DxilShaderPlan {
	DxilPatchState *owner = nullptr;
	std::once_flag classified;
	std::shared_ptr<const ShaderRecords::Replacement> binary;
	std::unique_ptr<Dx12ShaderInfo> fix;
	ShaderPatchEligibility eligibility;
	std::vector<const ShaderRegexGroup*> groups;
	std::atomic<const CacheEntry*> base{}, last{};
	const CacheEntry *linked = nullptr;
	std::unique_ptr<MaterialCallbackPlan<const CacheEntry*>> callbacks;
};

static std::vector<const ShaderRegexGroup*> stage_rules[DX12_STAGE_COUNT];
static std::deque<DxilShaderPlan> shader_plans;
static std::atomic<UINT> base_stages;

bool DxilMayPatchBase(const Dx12ShaderInfo *shader)
{
	// Pipeline creation does not hold the configuration lock.
	return shader && (shader->dxil || ShaderRecords::fixes) && shader->bytecode && (base_stages.load() & (1u << shader->stage))
		&& (!shader->patch_state || shader->patch_state->base_possible.load());
}

static std::optional<unsigned> material_slot(const ShaderRegexGroup &group)
{
	if (group.pixel_map && group.pixel_map->kind != PixelMapPatch::Kind::LegacyCutout)
		return group.pixel_map->mask;
	return {};
}

void DxilCompilePatchRules()
{
	// The configuration writer excludes preparation workers and shim draws.
	UINT stages = 0;
	for (auto &plan : shader_plans) {
		plan.owner->plan.store(nullptr);
		plan.owner->base_possible.store(true);
	}
	shader_plans.clear();
	std::erase_if(cache, [](const auto &item) {
		const auto &[key, entry] = item;
		return key.config != shader_regex_hash || key.reg != G->IniParamsReg ||
			(entry.recovery && (entry.owner.expired() || entry.recovery->failure == ShaderRecovery::Failure::Dependency));
	});
	for (auto &rules : stage_rules)
		rules.clear();
	for (const auto &[name, group] : shader_regex_groups) {
		if (!group.dxil() && !group.inference)
			continue;
		for (int stage = 0; stage < DX12_STAGE_COUNT; ++stage) {
			if (!group_matches_stage(&group, dx12_stage_names[stage]))
				continue;
			stage_rules[stage].push_back(&group);
			if (!material_slot(group))
				stages |= 1u << stage;
		}
	}
	const auto fixes = ShaderRecords::fixes.load();
	for (unsigned stage = 0; stage < DX12_STAGE_COUNT; ++stage) {
		const auto &names = ShaderFingerprint::StageNames;
		auto name = std::ranges::find(names, dx12_stage_names[stage]);
		if (name != std::end(names) && (fixes & (1u << (name - names))))
			stages |= 1u << stage;
	}
	base_stages.store(stages);
}

static void classify_shader(const Dx12ShaderInfo *shader, DxilShaderPlan &plan)
{
	ShaderStats::classifications.add();
	std::optional<bool> shared_ini_params;
	auto conflicts = [&](const DxilDeclaration &d) {
		if (d.raw_read || d.uav)
			return false;
		if (d.sampler)
			return (shader->samplers & (1u << d.reg)) != 0;
		if (!(shader->srv[d.reg / 64] & (1ull << (d.reg % 64))))
			return false;
		// The draw path already binds IniParams at the configured register.
		if (d.reg != unsigned(G->IniParamsReg) || d.dimension != D3D_SRV_DIMENSION_TEXTURE1D)
			return true;
		if (!shared_ini_params)
			shared_ini_params = compatible_ini_params(*shader, d.reg);
		return !*shared_ini_params;
	};
	ShaderRegexScratch scratch;
	for (auto *group : stage_rules[shader->stage]) {
		if (group->fingerprint && !ShaderRecords::Matches(shader->hash, *group->fingerprint))
			continue;
		if (!shader->dxil && (!group->pixel_map || group->pixel_map->kind == PixelMapPatch::Kind::LegacyCutout))
			continue;
		if (group->pixel_map) {
			const auto &patch = *group->pixel_map;
			if (!shader->declarations || !group->patterns.begin()->second.matches(*shader->declarations, scratch) ||
			    (shader->srv[patch.ini / 64] & (1ull << (patch.ini % 64))) ||
			    (shader->srv[patch.mask / 64] & (1ull << (patch.mask % 64))) ||
			    !patch.supports_outputs(shader->bytecode, shader->size, shader->dxil))
				continue;
		} else if (group->translated || group->inference) {
			if (!shader->declarations || (group->translated && !group->translated->matches(*shader->declarations, scratch)) ||
			    (group->inference && !group->inference_matches(*shader->declarations, scratch)) ||
			    std::ranges::any_of(group->dxil_declarations, conflicts))
				continue;
		} else if (group->dxil_atlas ? !DxilAtlasMatches(*group->dxil_atlas, *shader)
		    : group->dx12_match ? !group->dx12_matches(shader) : !group->patterns.empty())
			continue;
		plan.groups.push_back(group);
		if (auto slot = material_slot(*group))
			plan.eligibility.slots.include(*slot);
		else
			plan.eligibility.unconditional = true;
	}
	if (plan.owner && ShaderRecords::fixes) {
		plan.binary = ShaderRecords::LookupFix(shader->hash);
		if (plan.binary) {
			auto fix = std::make_unique<Dx12ShaderInfo>(*shader);
			fix->patch_state = nullptr;
			fix->source = nullptr;
			fix->bindings = nullptr;
			fix->declarations = nullptr;
			fix->bytecode = plan.binary->code.data();
			fix->size = UINT32(plan.binary->code.size());
			fix->hash = fnv_64_buf(fix->bytecode, fix->size);
			plan.fix = std::move(fix);
		}
	}
	if (plan.owner && !plan.fix && !plan.eligibility.unconditional)
		plan.owner->base_possible.store(false);
}

static const CacheEntry *dxil_patch(const Dx12ShaderInfo *shader, DxilPatchUse use, MaterialSlots materials)
{
	if (!shader_regex_dxil_groups || !shader || (!shader->dxil && !ShaderRecords::fixes &&
	    (!materials.any() || shader->stage != DX12_STAGE_PS || shader->has_uav || !shader->reflected)))
		return NULL;
	if ((stage_rules[shader->stage].empty() && !ShaderRecords::fixes) || !shader->bytecode || !shader->size) {
		ShaderStats::rejections.add();
		return nullptr;
	}
	shader = Dx12AnalyzeShader(shader);
	if (!shader)
		return nullptr;
	std::optional<DxilShaderPlan> local;
	auto *plan = shader->patch_state ? shader->patch_state->plan.load() : &local.emplace();
	if (!plan) {
		std::lock_guard guard(cache_mutex);
		plan = shader->patch_state->plan.load();
		if (!plan) {
			plan = &shader_plans.emplace_back();
			plan->owner = shader->patch_state;
			plan->owner->plan.store(plan);
		}
	}
	auto &recent = materials.any() ? plan->last : plan->base;
	if (auto *hit = recent.load(); hit && *hit->materials == materials && !hit->retired.load()) {
		RenderTrace::regex_memory_hit();
		return hit;
	}
	std::call_once(plan->classified, classify_shader, shader, std::ref(*plan));
	if (!plan->eligibility.accepts(materials)) {
		ShaderStats::rejections.add();
		return nullptr;
	}
	ShaderStats::patch_probes.add();
	std::vector<const ShaderRegexGroup*> candidates, inferred;
	for (const auto *group : plan->groups) {
		if (auto slot = material_slot(*group); slot && !materials.contains(*slot))
			continue;
		if (group->inference)
			inferred.push_back(group);
		else
			candidates.push_back(group);
		if (group->projection) {
			for (auto *provider : group->projection->providers)
				if (!provider->fingerprint || ShaderRecords::Matches(shader->hash, *provider->fingerprint))
					candidates.push_back(provider);
			if (candidates.back() == group)
				candidates.pop_back();
		}
	}
	// Disk cache matches are a subsequence of this candidate list.
	const auto explicit_count = candidates.size();
	candidates.append_range(inferred);
	if (candidates.empty())
		return nullptr;
	PatchKey lookup{shader->hash, shader_regex_hash, G->IniParamsReg, materials, shader->checksum, shader->size,
		shader->stage, shader->dxil ? Dx12DxcCacheIdentity() : ShaderCache::fxc_identity()};
	for (auto *group : candidates)
		lookup.rules.emplace_back(group->ini_section, group->text_hash);
	CacheEntry *entry;
	const MaterialSlots *key;
	bool retry;
	{
		std::lock_guard guard(cache_mutex);
		auto item = cache.try_emplace(std::move(lookup)).first;
		key = &item->first.materials;
		auto &first = item->second;
		retry = bool(first.retry);
		entry = retry ? first.retry.get() : &first;
	}
	auto start = ShaderStats::now();
	auto trace_start = RenderTrace::now();
	std::unique_lock build(entry->build);
	if (entry->recovery && entry->owner.lock() != Dx12ShaderOwner(*shader).lock()) {
		entry->recovery.reset();
		entry->complete = false;
	}
	if (!entry->complete) {
		entry->materials = key;
		entry->raw_reads.clear();
		ShaderStats::Timer first_use(use == DxilPatchUse::Prepare ? ShaderStats::dxil_prepare :
			use == DxilPatchUse::Link ? ShaderStats::dxil_link : ShaderStats::dxil_draw);
		Dx12ShaderTimer processing(dx12_shader_stats.processing);
		const char *operation = use == DxilPatchUse::Prepare ? "DX12.PrepareShader" :
			use == DxilPatchUse::Link ? "DX12.LinkShader" : "DX12.DrawShader";
		RenderTrace::Span first(operation, shader->hash, shader->stage);
		DxilPatched patched;
		// Use the same candidate set on cold and cached loads. Private SRVs
		// cannot alias a game register or any other candidate declaration.
		TextureSlots occupied{{shader->srv[0], shader->srv[1]}};
		if (unsigned(G->IniParamsReg) < 128)
			occupied.include(G->IniParamsReg);
		uint64_t reads = 0;
		for (const auto *candidate : candidates)
			for (const auto &d : candidate->dxil_declarations) {
				if (d.raw_read)
					reads |= 1ull << d.reg;
				else if (!d.sampler && !d.uav)
					occupied.include(d.reg);
			}
		if (!shader->unmasked && !shader->unbounded_srv)
			for (unsigned reg = 128; reads && reg--;) {
				if (occupied.contains(reg))
					continue;
				entry->raw_reads.push_back({unsigned(std::countr_zero(reads)), reg});
				reads &= reads - 1;
			}
		patched.raw_reads = entry->raw_reads;
		std::string why;
		DxilPatchCache disk(*shader, candidates, materials);
		bool hit = false;
		if (!retry && disk.file) {
			Dx12ShaderTimer timer(dx12_shader_stats.cache_load);
			RenderTrace::Span cache_read("DX12.ShaderCache", shader->hash, shader->stage);
			hit = disk.load(entry->outcome, patched);
			if (hit && entry->outcome == DxilPatchOutcome::PATCHED) {
				patch_bindings(&patched);
				hit = !patched.uav && !shader->has_uav && shader->reflected
					&& Dx12DxcValidate(patched.bytecode)
					&& inspect_patch(*shader, &patched, &why) == DxilPatchOutcome::PATCHED;
				if (hit)
					entry->loaded_from = std::move(disk.file);
			}
			cache_read.result = hit ? "hit" : "miss";
			if (hit)
				ShaderStats::disk_hits.add();
			if (hit && timer.active())
				dx12_shader_stats.hits.fetch_add(1, std::memory_order_relaxed);
		}
		if (!hit) {
			patched = {};
			patched.raw_reads = entry->raw_reads;
			{
				ShaderStats::Timer patch_timer(ShaderStats::patch);
				RenderTrace::Span patch("DX12.ShaderPatch", shader->hash, shader->stage);
				Dx12ShaderTimer timer(dx12_shader_stats.patch);
				if (shader->dxil) {
					entry->outcome = DxilPatchShader(shader, std::span(candidates).first(explicit_count), inferred, materials.aliases(), &patched, &why);
				} else {
					patched.groups = candidates;
					if (!PatchMaterialDxbc(*shader, patched.groups, patched.bytecode)) {
						why = "the material patch could not be applied to the DXBC shader";
						entry->outcome = DxilPatchOutcome::UNSUPPORTED;
					} else if (patched.groups.empty()) {
						entry->outcome = DxilPatchOutcome::NO_MATCH;
					} else {
						patch_bindings(&patched);
						entry->outcome = DxilPatchOutcome::PATCHED;
					}
				}
			}
			if (!retry && disk.file && resolved(entry->outcome))
				disk.save(patched);
		}
		first.result = entry->outcome == DxilPatchOutcome::PATCHED ? "patched" :
			!resolved(entry->outcome) ? "failed" :
			entry->outcome == DxilPatchOutcome::MATCH ? "match" : "no match";
		if (!resolved(entry->outcome) && G->dx12_dump_hashes)
			Dx12DumpNote("DXIL ShaderRegex patch failed for %016llx: %s\n", shader->hash, why.c_str());
		if (entry->outcome == DxilPatchOutcome::PATCHED && G->dx12_dump_hashes)
			Dx12DumpNote("DXIL ShaderRegex patch succeeded for %016llx\n", shader->hash);
		if (resolved(entry->outcome))
			for (const ShaderRegexGroup *group : patched.groups) {
				entry->groups.push_back(group->ini_section);
				if (G->dx12_dump_hashes && shader->dxil && entry->outcome == DxilPatchOutcome::PATCHED)
					Dx12DumpNote("DXIL %s [%S] for %016llx\n", group->dxil() ? "patched" : "projected", group->ini_section.c_str(), shader->hash);
			}
		if (entry->outcome == DxilPatchOutcome::PATCHED) {
			entry->bytecode.swap(patched.bytecode);
			ShaderStats::variants.add();
			entry->shader = *shader;
			entry->shader.retained_textures = patched.retained_textures;
			entry->shader.patch_state = nullptr;
			entry->shader.source = nullptr;
			entry->shader.bindings = nullptr;
			entry->shader.declarations = nullptr;
			entry->shader.optional_patch_textures = std::ranges::any_of(patched.groups, [](const auto *group) {
				return group->projection || group->translated || group->inference;
			});
			entry->shader.hash = fnv_64_buf(entry->bytecode.data(), entry->bytecode.size());
			entry->shader.size = (UINT32)entry->bytecode.size();
			entry->shader.bytecode = entry->bytecode.data();
			if (shader->stage == DX12_STAGE_PS)
				entry->shader.targets = Dx12ReadPixelTargets(entry->shader.bytecode, entry->shader.size, entry->shader.target_mask);
			entry->shader.uav |= patched.uav;
			entry->shader.samplers |= patched.samplers;
			// A declaration of a register the game's shader has only names it
			entry->added_srv[0] = patched.srv[0] & ~shader->srv[0];
			entry->added_srv[1] = patched.srv[1] & ~shader->srv[1];
			std::erase_if(entry->raw_reads, [&](auto binding) {
				return !(entry->added_srv[binding.srv / 64] & (1ull << (binding.srv % 64)));
			});
			entry->shader.raw_reads = entry->raw_reads;
			entry->shader.has_uav = patched.uav != 0;
			for (UINT reg = 0; reg < 64; reg++)
				if (patched.uav & 1ull << reg) {
					entry->shader.uav_dimension[reg] = D3D12_UAV_DIMENSION_BUFFER;
					entry->shader.uav_buffer[reg] = DX12_BUFFER_RAW;
				}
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
		const auto attempt = entry->recovery ? entry->recovery->attempts + 1 : 1;
		auto queue = Dx12ShaderQueue(*shader);
		if (queue && (entry->outcome == DxilPatchOutcome::FAILED || entry->outcome == DxilPatchOutcome::DEPENDENCY)) {
			ShaderStats::failures.add();
			if (!entry->recovery)
				entry->recovery = std::make_unique<ShaderRecovery::Ticket>(queue);
			entry->owner = Dx12ShaderOwner(*shader);
			entry->recovery->fail(entry->outcome == DxilPatchOutcome::DEPENDENCY
				? ShaderRecovery::Failure::Dependency : ShaderRecovery::Failure::Transient, [entry] {
				ShaderRegexConfigUpdate config;
				auto owner = entry->owner.lock();
				if (!owner || Dx12ShaderQueue(*owner)->lost)
					return;
				entry->complete = false;
				ShaderStats::retries.add();
				auto result = dxil_patch(owner.get(), DxilPatchUse::Link, *entry->materials);
				if (result && resolved(result->outcome)) {
					if (auto current = owner->patch_state->plan.load())
						current->callbacks.reset();
					Dx12RelinkShader(owner.get());
				}
			});
		} else if (entry->recovery) {
			if (resolved(entry->outcome))
				ShaderStats::recovered.add();
			entry->recovery.reset();
		}
		if (queue && (ShaderStats::enabled || RenderTrace::enabled())) {
			const auto material = fnv_64_buf(materials.aliases().data(), materials.aliases().size_bytes(),
				fnv_64_buf(materials.words.data(), sizeof(materials.words)));
			RenderTrace::ShaderEvent event{operation, queue->frame.load(), shader->hash, entry->shader.hash, 0,
				LONG(entry->outcome), attempt, entry->recovery ? entry->recovery->due : 0, queue->pending(), material};
			RenderTrace::shader(event);
			event.operation = "DX12.Match";
			for (const auto &name : entry->groups) {
				event.rule = name.c_str();
				RenderTrace::shader(event);
			}
		}
		entry->complete = true;
	} else {
		RenderTrace::record(trace_start, "DX12.ShaderWait", shader->hash, shader->stage);
		ShaderStats::dxil_wait.elapsed(start);
		RenderTrace::regex_memory_hit();
	}
	if (resolved(entry->outcome))
		recent.store(entry);
	return entry;
}

void DxilBeginMaterialCallbacks(const Dx12ShaderInfo *shader, MaterialSlots materials, MaterialDrawCallbacks &callbacks, DrawCallInfo &info)
{
	ShaderStats::callback_evaluations.add();
	const auto *variant = dxil_patch(shader, DxilPatchUse::Draw, materials);
	if (!variant || variant->groups.empty())
		return;
	const auto *base = dxil_patch(shader, DxilPatchUse::Link, {});
	std::unique_ptr<MaterialCallbackPlan<const CacheEntry*>> local;
	auto &plan = shader->patch_state ? shader->patch_state->plan.load()->callbacks : local;
	callbacks.begin(info, plan, base, variant, base ? std::span(base->groups) : std::span<const std::wstring>{}, variant->groups);
}

std::span<const std::wstring> DxilMatchedGroups(const Dx12ShaderInfo *shader)
{
	const auto *entry = dxil_patch(shader, DxilPatchUse::Link, {});
	if (!entry)
		return {};
	if (shader->patch_state)
		shader->patch_state->plan.load()->linked = entry;
	return entry->groups;
}

const Dx12ShaderInfo* DxilGameShader(const Dx12ShaderInfo *shader, DxilPatchUse use, const UINT64 **added_srv, MaterialSlots materials)
{
	const auto *entry = dxil_patch(shader, use, materials);
	if (!entry || entry->outcome != DxilPatchOutcome::PATCHED) {
		if (ShaderRecords::fixes && shader && shader->patch_state && (!entry || resolved(entry->outcome))) {
			if (auto plan = shader->patch_state->plan.load(); plan && plan->fix) {
				static constexpr UINT64 none[2]{};
				if (added_srv)
					*added_srv = none;
				return plan->fix.get();
			}
		}
		return nullptr;
	}
	if (use == DxilPatchUse::Draw && !materials.any() && shader->patch_state) {
		auto &plan = *shader->patch_state->plan.load();
		if (plan.linked != entry) {
			for (const auto &name : entry->groups) {
				auto group = shader_regex_groups.find(name);
				if (group != shader_regex_groups.end() && group->second.has_callbacks())
					return nullptr;
			}
		}
	}
	if (added_srv)
		*added_srv = entry->added_srv;
	if (use == DxilPatchUse::Draw)
		ShaderStats::selections.add();
	return &entry->shader;
}
