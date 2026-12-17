#include "SpirvConvert.h"
#include "../ShaderPatch.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <map>
#include <memory>

#include "VkDump.h"
#include "../IniHandler.h"
#include "../globals.h"

ShaderRegexGroups vk_converted_regex_groups;

namespace {

class Regex {
public:
	explicit Regex(const std::string &pattern, uint32_t options = 0)
	{
		int error;
		PCRE2_SIZE offset;

		code = pcre2_compile((PCRE2_SPTR)pattern.c_str(), pattern.size(), options, &error, &offset, NULL);
	}
	~Regex()
	{
		if (code)
			pcre2_code_free(code);
	}
	Regex(const Regex&) = delete;
	Regex &operator=(const Regex&) = delete;

	bool valid() const { return code != NULL; }

	// Where it matches from the start (or anywhere), with the named groups
	bool match(const std::string &subject, bool anchored, std::map<std::string, std::string> *named = NULL) const
	{
		pcre2_match_data *data;
		bool found;

		if (!code)
			return false;
		data = pcre2_match_data_create_from_pattern(code, NULL);
		found = pcre2_match(code, (PCRE2_SPTR)subject.c_str(), subject.size(), 0, anchored ? PCRE2_ANCHORED : 0, data, NULL) >= 0;
		if (found && named) {
			uint32_t count, entry_size;
			PCRE2_SPTR table;
			PCRE2_SIZE *ovector = pcre2_get_ovector_pointer(data);

			pcre2_pattern_info(code, PCRE2_INFO_NAMECOUNT, &count);
			pcre2_pattern_info(code, PCRE2_INFO_NAMEENTRYSIZE, &entry_size);
			pcre2_pattern_info(code, PCRE2_INFO_NAMETABLE, &table);
			for (uint32_t i = 0; i < count; i++, table += entry_size) {
				unsigned group = table[0] << 8 | table[1];
				if (ovector[2 * group] != PCRE2_UNSET)
					(*named)[(const char*)table + 2] = subject.substr(ovector[2 * group], ovector[2 * group + 1] - ovector[2 * group]);
			}
		}
		pcre2_match_data_free(data);
		return found;
	}

private:
	pcre2_code *code;
};

std::string trim(const std::string &text)
{
	size_t first = text.find_first_not_of(" \t\r\n");
	size_t last = text.find_last_not_of(" \t\r\n");
	return first == text.npos ? "" : text.substr(first, last - first + 1);
}

// Lines without blank lines, comments and the literal \n that ends
// replacement lines, with runs of white space made one space
std::vector<std::string> content(const std::vector<std::string> &lines)
{
	std::vector<std::string> out;

	for (const std::string &raw : lines) {
		std::string line = trim(raw), single;

		if (line.empty() || line[0] == ';')
			continue;
		if (line.size() >= 2 && !line.compare(line.size() - 2, 2, "\\n"))
			line = trim(line.substr(0, line.size() - 2));
		for (char c : line) {
			bool space = c == ' ' || c == '\t';
			if (space && !single.empty() && single.back() == ' ')
				continue;
			single += space ? ' ' : c;
		}
		out.push_back(single);
	}
	return out;
}

std::string join(const std::vector<std::string> &lines, const char *with)
{
	std::string out;

	for (size_t i = 0; i < lines.size(); i++)
		out += (i ? with : "") + lines[i];
	return out;
}

std::string lower(std::string text)
{
	std::transform(text.begin(), text.end(), text.begin(), ::tolower);
	return text;
}

std::string narrow(const std::wstring &text)
{
	return std::string(text.begin(), text.end());
}

void replace_all(std::string *text, const std::string &what, const std::string &with)
{
	for (size_t at = text->find(what); at != text->npos; at = text->find(what, at + with.size()))
		text->replace(at, what.size(), with);
}

// As Python's repr of the float: whole numbers without a fraction
std::string number(const std::string &text)
{
	double value = atof(text.c_str());
	char buf[64];

	if (value == (double)(long long)value)
		return std::to_string((long long)value);
	// The shortest that reads back as the same value
	for (int precision = 1; precision <= 17; precision++) {
		snprintf(buf, sizeof(buf), "%.*g", precision, value);
		if (strtod(buf, NULL) == value)
			break;
	}
	return buf;
}

// The (?=...) parts of a D3D11 pattern that are in no other, as written
std::vector<std::string> lookahead_texts(const std::string &pattern)
{
	std::vector<std::string> parts;

	for (size_t i = pattern.find("(?="); i != pattern.npos; i = pattern.find("(?=", i)) {
		size_t j = i;
		int depth = 0;

		while (j < pattern.size()) {
			if (pattern[j] == '\\') {
				j += 2;
				continue;
			}
			depth += pattern[j] == '(' ? 1 : pattern[j] == ')' ? -1 : 0;
			j++;
			if (!depth)
				break;
		}
		if (j > pattern.size())
			j = pattern.size();
		parts.push_back(pattern.substr(i, j - i));
		i = j;
	}
	return parts;
}

struct Group {
	const ShaderRegexSource *source;
	std::string shader_model;

	explicit Group(const ShaderRegexSource *source) : source(source)
	{
		auto main = source->sections.find(L"");
		if (main == source->sections.end())
			return;
		for (const std::string &line : main->second) {
			size_t equals = line.find('=');
			if (equals != line.npos && lower(trim(line.substr(0, equals))) == "shader_model")
				shader_model = lower(trim(line.substr(equals + 1)));
		}
	}

	const std::vector<std::string> &section(const wchar_t *name) const
	{
		static const std::vector<std::string> none;
		auto found = source->sections.find(name);
		return found == source->sections.end() ? none : found->second;
	}

	bool spirv() const
	{
		return std::any_of(source->sections.begin(), source->sections.end(), [](const auto &entry) {
			return !entry.first.compare(0, 12, L"spirvpattern"); });
	}

	std::vector<std::wstring> replacements() const
	{
		std::vector<std::wstring> out;

		for (const auto &entry : source->sections) {
			if (entry.first.size() >= 8 && !entry.first.compare(entry.first.size() - 8, 8, L".replace"))
				out.push_back(entry.first);
		}
		return out;
	}
};

// A recipe knows one kind of D3D11 patch: match() gives the values that tell
// its uses apart, or none, and write() the SPIR-V version of those.
class Recipe {
public:
	virtual ~Recipe() {}
	virtual const char *name() const = 0;
	virtual bool match(const Group &group, std::vector<std::string> *key) const = 0;
	virtual std::vector<std::string> write(const std::string &name, const std::vector<std::string> &key,
			const std::vector<std::string> &sources) const = 0;
};

std::string sources_list(const std::vector<std::string> &sources)
{
	std::string out;

	for (const std::string &source : sources)
		out += (out.empty() ? "[" : ", [") + source + "]";
	return out;
}

// CutoutMask.ini (Zhuang Fangyi Ink Cheongsam, Liino Moonlit Violet and their
// copies): where an IniParams value equals a mod's id, a mask texture is read at
// the texel under TEXCOORD and the pixel is discarded where a channel of it is
// below a threshold.
class CutoutMask : public Recipe {
	bool dynamic_threshold;
public:
	explicit CutoutMask(bool dynamic_threshold = false) : dynamic_threshold(dynamic_threshold) {}
	const char *name() const override { return "cutout mask"; }

	bool match(const Group &group, std::vector<std::string> *key) const override
	{
		if (group.shader_model.compare(0, 3, "ps_") || group.replacements() != std::vector<std::wstring>{ L"pattern.replace" })
			return false;
		const auto &lines = group.section(L"pattern");
		auto patch = ParseCutoutPatch(lines, group.section(L"pattern.replace"), group.section(L"insertdeclarations"));
		if (!patch)
			return false;
		const auto pattern = join(lines, "");
		// Whether the pattern takes shaders where that input is a float2, a
		// float4 or both
		std::string widths;
		for (int width : { 2, 4 }) {
			std::string line = "dcl_input_ps linear v" + std::to_string(patch->input) + "." + std::string("xyzw", width) + "\n";
			bool all = true;
			for (const std::string &part : lookahead_texts(pattern)) {
				if (part.find("dcl_input_ps") == part.npos)
					continue;
				Regex inner(part.substr(3, part.size() - 4));
				all = all && inner.valid() && inner.match(line, false);
			}
			if (all)
				widths += std::to_string(width);
		}
		if (widths.empty())
			return false;
		// SPIR-V uses a BuiltIn for SV_Position, so Location 0 corresponds to v1.
		*key = { std::to_string(patch->ini), std::to_string(patch->index), std::format("{}", patch->id),
			std::to_string(patch->mask), std::to_string(patch->input - 1), std::to_string(patch->channel),
			std::format("{}", patch->threshold), widths };
		return true;
	}

	std::vector<std::string> write(const std::string &name, const std::vector<std::string> &key,
			const std::vector<std::string> &sources) const override
	{
		const std::string &ini = key[0], &index = key[1], &mod_id = key[2], &mask = key[3], &location = key[4],
			&channel = key[5], &threshold = key[6], &widths = key[7];
		std::vector<std::string> out = { "; " + sources_list(sources) + ": where IniParams x" + index + " is " + mod_id
			+ " and a texture is at ps-t" + mask + ", discards where its " + "xyzw"[atoi(channel.c_str())]
			+ " at the TEXCOORD at Location " + location + " is below " + threshold + "." };

		for (char width : widths) {
			std::string group = "ShaderRegex" + name + "V" + width;
			std::vector<std::string> uv;
			if (width == '2') {
				uv = { "${uv} = OpLoad %zz_v2float %zz_in_loc" + location + "\\n" };
			} else {
				uv = { "${uv4} = OpLoad %zz_v4float %zz_in_loc" + location + "\\n",
					"${uv} = OpVectorShuffle %zz_v2float ${uv4} ${uv4} 0 1\\n" };
			}
			std::vector<std::string> lines = {
				"",
				"[" + group + "]",
				"shader_model = ps_5_0",
				"temps = c0 cindex cid cthreshold pini ini inix on check img size sx sy sum bound fetch uv uv4 frc"
				" sizef scaled coord texel value cut kill end end2 end3",
				"",
				"[" + group + ".InsertDeclarations]",
				"dcl_resource_texture1d (float,float,float,float) t" + ini,
				"dcl_resource_texture2d (float,float,float,float) t" + mask,
				"",
				"[" + group + ".SpirvPatternA]",
				"^%zz_in_loc" + location + " = OpVariable %zz_ptr_Input_v" + width + "float Input$",
				"",
				"[" + group + ".SpirvPatternB]",
				"^@zz_globals$",
				"",
				"[" + group + ".SpirvPatternB.Replace]",
				"${c0} = OpConstant %zz_int 0\\n",
				"${cindex} = OpConstant %zz_int " + index + "\\n",
				"${cid} = OpConstant %zz_float " + mod_id + "\\n",
				dynamic_threshold ? "" : "${cthreshold} = OpConstant %zz_float " + threshold + "\\n",
				"@zz_globals",
				"",
				"[" + group + ".SpirvPatternC]",
				"^@zz_entry$",
				"",
				"[" + group + ".SpirvPatternC.Replace]",
				"${pini} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${c0} ${cindex}\\n",
				"${ini} = OpLoad %zz_v4float ${pini}\\n",
				dynamic_threshold ? "${cthreshold} = OpCompositeExtract %zz_float ${ini} 1\\n" : "",
				"${inix} = OpCompositeExtract %zz_float ${ini} 0\\n",
				"${on} = OpFOrdEqual %zz_bool ${inix} ${cid}\\n",
				"OpSelectionMerge ${end} None\\n",
				"OpBranchConditional ${on} ${check} ${end}\\n",
				"${check} = OpLabel\\n",
				"${img} = OpLoad %zz_image2d_float %t" + mask + "\\n",
				"${size} = OpImageQuerySizeLod %zz_v2int ${img} ${c0}\\n",
				"${sx} = OpCompositeExtract %zz_int ${size} 0\\n",
				"${sy} = OpCompositeExtract %zz_int ${size} 1\\n",
				"${sum} = OpIAdd %zz_int ${sx} ${sy}\\n",
				"${bound} = OpINotEqual %zz_bool ${sum} ${c0}\\n",
				"OpSelectionMerge ${end2} None\\n",
				"OpBranchConditional ${bound} ${fetch} ${end2}\\n",
				"${fetch} = OpLabel\\n",
			};
			lines.insert(lines.end(), uv.begin(), uv.end());
			lines.insert(lines.end(), {
				"${frc} = OpExtInst %zz_v2float %zz_glsl Fract ${uv}\\n",
				"${sizef} = OpConvertSToF %zz_v2float ${size}\\n",
				"${scaled} = OpFMul %zz_v2float ${frc} ${sizef}\\n",
				"${coord} = OpConvertFToS %zz_v2int ${scaled}\\n",
				"${texel} = OpImageFetch %zz_v4float ${img} ${coord} Lod ${c0}\\n",
				"${value} = OpCompositeExtract %zz_float ${texel} " + channel + "\\n",
				"${cut} = OpFOrdLessThan %zz_bool ${value} ${cthreshold}\\n",
				"OpSelectionMerge ${end3} None\\n",
				"OpBranchConditional ${cut} ${kill} ${end3}\\n",
				"${kill} = OpLabel\\n",
				"OpKill\\n",
				"${end3} = OpLabel\\n",
				"OpBranch ${end2}\\n",
				"${end2} = OpLabel\\n",
				"OpBranch ${end}\\n",
				"${end} = OpLabel\\n",
				"@zz_entry",
			});
			out.insert(out.end(), lines.begin(), lines.end());
		}
		return out;
	}
};

// [ShaderRegexSmoothNormalColor] of Si FGO lancer Melusine and its copies:
// where an IniParams value equals a mod's id, the outline vertex shader takes
// the normal it makes of the vertex colour, as it does when the material's
// flag for that (cb3[N].x > 0.5) is on.
class SmoothNormalColor : public Recipe {
public:
	const char *name() const override { return "smooth normal colour"; }

	bool match(const Group &group, std::vector<std::string> *key) const override
	{
		static const Regex body(
			R"(\$\{prefix\}ld_indexable\(texture1d\)\(float,float,float,float\) \$\{(?P<g>\w+)\}\.xyzw, )"
			R"(l\((?P<index>\d+), 0, 0, 0\), t(?P<ini>\d+)\.xyzw\n)"
			R"(eq \$\{(?P=g)\}\.x, \$\{(?P=g)\}\.x, l\((?P<id>[-0-9.]+)\)\n)"
			R"(or \$\{flag\}\.\$\{lane\}, \$\{flag\}\.\$\{lane\}, \$\{(?P=g)\}\.x\z)");
		// What the D3D11 pattern has to find: the flag, then the normal made
		// of the colour's xy and chosen by the flag
		static const char *const needed[] = {
			R"((?P<prefix>.*?^lt (?P<flag>r\d+)\.(?P<lane>[xyzw]), l\(0\.500000\), cb3\[)",
			R"(dp2 (?P<length>(?P<length_reg>r\d+)\.(?P<length_lane>[xyzw])), (?P=color)\.xyxx, (?P=color)\.xyxx\n)",
			R"(sqrt (?P=length), (?P=length)\n)",
			R"(movc (?P<selected>r\d+)\.xyz, (?P=flag)\.(?P=lane){4}, (?P=normal)\.xyzx, (?P=base_normal)\n)",
		};
		std::map<std::string, std::string> m;

		if (group.shader_model.compare(0, 3, "vs_") || group.replacements() != std::vector<std::wstring>{ L"pattern.replace" })
			return false;
		std::string pattern = join(group.section(L"pattern"), "");
		// The same groups written the way Python names them
		std::string normalized;
		for (size_t i = 0; i < pattern.size(); i++) {
			if (!pattern.compare(i, 3, "(?<") && i + 3 < pattern.size() && pattern[i + 3] != '=' && pattern[i + 3] != '!') {
				normalized += "(?P<";
				i += 2;
			} else if (!pattern.compare(i, 3, "\\k<")) {
				size_t end = pattern.find('>', i);
				if (end == pattern.npos) {
					normalized += pattern.substr(i);
					break;
				}
				normalized += "(?P=" + pattern.substr(i + 3, end - i - 3) + ")";
				i = end;
			} else {
				normalized += pattern[i];
			}
		}
		for (const char *part : needed) {
			if (normalized.find(part) == normalized.npos)
				return false;
		}
		std::string replace = join(content(group.section(L"pattern.replace")), "\n");
		replace_all(&replace, "\\n", "\n");
		if (!body.match(trim(replace), true, &m))
			return false;
		if (content(group.section(L"insertdeclarations")) != std::vector<std::string>{
				"dcl_resource_texture1d (float,float,float,float) t" + m["ini"] })
			return false;
		// Which shaders, by what they declare: the same on Vulkan, where the
		// DLL writes the declarations a D3D11 shader would have
		std::string declared;
		for (const std::string &part : lookahead_texts(pattern)) {
			if (part.find("dcl_") != part.npos)
				declared += part;
		}
		if (!Regex("(?ms)" + declared).valid())
			return false;
		*key = { m["ini"], m["index"], number(m["id"]), declared };
		return true;
	}

	std::vector<std::string> write(const std::string &name, const std::vector<std::string> &key,
			const std::vector<std::string> &sources) const override
	{
		const std::string &ini = key[0], &index = key[1], &mod_id = key[2], &declared = key[3];
		std::string group = "ShaderRegex" + name;
		std::vector<std::string> out = {
			"; " + sources_list(sources) + ": where IniParams x" + index + " is " + mod_id
				+ ", the outline vertex shader takes the normal made of the vertex colour as if the material's flag for it were on.",
			"",
			"[" + group + "]",
			"shader_model = vs_5_0",
			"temps = c0 cindex cid was pini ini inix gate",
			"",
		};
		if (!declared.empty())
			out.insert(out.end(), { "[" + group + ".Pattern]", R"((?ms)\A)" + declared, "" });
		out.insert(out.end(), {
			"[" + group + ".InsertDeclarations]",
			"dcl_resource_texture1d (float,float,float,float) t" + ini,
			"",
			"[" + group + ".SpirvPatternA]",
			"^@zz_globals$",
			"",
			"[" + group + ".SpirvPatternA.Replace]",
			"${c0} = OpConstant %zz_int 0\\n",
			"${cindex} = OpConstant %zz_int " + index + "\\n",
			"${cid} = OpConstant %zz_float " + mod_id + "\\n",
			"@zz_globals",
			"",
			// The flag is a float of a uniform block compared to 0.5, and
			// chooses a block that makes the normal of the colour's xy as
			// (x, y, sqrt(1 - saturate(dot(xy, xy))))
			"[" + group + ".SpirvPatternB]",
			R"((?s)\A(?=.*?^(?<half>%\d+) = OpConstant %zz_float 0\.5$))",
			R"((?<prefix>.*?^(?<pw>%\d+) = OpAccessChain %zz_ptr_Uniform_float %\d+ %\d+\n)"
			R"((?<width>%\d+) = OpLoad %zz_float \k<pw>\n))",
			R"((?<flag>%\d+) = OpFOrdGreaterThan %zz_bool \k<width> \k<half>\n)",
			R"((?=OpSelectionMerge (?<merge>%\d+) None\nOpBranchConditional \k<flag> (?<smooth>%\d+) \k<merge>\n)"
			R"(\k<smooth> = OpLabel\n)",
			R"((?<x>%\d+) = OpCompositeExtract %zz_float (?<color>%\d+) 0\n)"
			R"((?<y>%\d+) = OpCompositeExtract %zz_float \k<color> 1\n)",
			R"((?<v>%\d+) = OpCompositeConstruct %zz_v3float \k<x> \k<y> %\d+\n)"
			R"((?<xy>%\d+) = OpVectorShuffle %zz_v2float \k<v> \k<v> 0 1\n)",
			R"((?<dot>%\d+) = OpDot %zz_float \k<xy> \k<xy>\n)"
			R"((?<sat>%\d+) = OpExtInst %zz_float %zz_glsl FClamp \k<dot> %\d+ %\d+\n)",
			R"((?<rest>%\d+) = OpFSub %zz_float %\d+ \k<sat>\n%\d+ = OpExtInst %zz_float %zz_glsl Sqrt \k<rest>\n))",
			"",
			"[" + group + ".SpirvPatternB.Replace]",
			"${prefix}${was} = OpFOrdGreaterThan %zz_bool ${width} ${half}\\n",
			"${pini} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${c0} ${cindex}\\n",
			"${ini} = OpLoad %zz_v4float ${pini}\\n",
			"${inix} = OpCompositeExtract %zz_float ${ini} 0\\n",
			"${gate} = OpFOrdEqual %zz_bool ${inix} ${cid}\\n",
			"${flag} = OpLogicalOr %zz_bool ${was} ${gate}\\n",
		});
		return out;
	}
};

const Recipe *const recipes[] = { new CutoutMask(), new SmoothNormalColor() };

std::wstring folder_of(const std::wstring &file)
{
	size_t slash = file.find_last_of(L"\\/");
	return slash == file.npos ? L"" : file.substr(0, slash);
}

bool same_path(const std::wstring &a, const std::wstring &b)
{
	return !_wcsicmp(a.c_str(), b.c_str());
}

// The groups of the ini lines a recipe wrote, the way IniHandler.cpp reads
// them, under that prefix. Adds none if any fails.
bool build_groups(const SpirvConverted &converted, ShaderRegexGroups *groups, std::string *why, const PixelMapPatch *material = nullptr)
{
	struct Written {
		std::map<std::wstring, std::string> main;
		std::vector<std::string> declarations;
		std::map<std::wstring, std::string> patterns, replacements;
	};
	std::map<std::wstring, Written> written;
	Written *group = NULL;
	std::wstring subsection;

	for (const std::string &raw : converted.lines) {
		std::string line = trim(raw);

		if (line.empty() || line[0] == ';')
			continue;
		if (line[0] == '[' && line.back() == ']') {
			std::wstring section(line.begin() + 1, line.end() - 1);
			size_t dot = section.find(L'.');
			std::wstring name = section.substr(0, dot);

			if (_wcsnicmp(name.c_str(), L"ShaderRegex", 11)) {
				*why = "a section of the conversion is not a ShaderRegex one: " + line;
				return false;
			}
			group = &written[converted.prefix + name.substr(11)];
			subsection = dot == section.npos ? L"" : section.substr(dot + 1);
			continue;
		}
		if (!group) {
			*why = "a line of the conversion is in no section: " + line;
			return false;
		}
		std::wstring lower_sub = subsection;
		std::transform(lower_sub.begin(), lower_sub.end(), lower_sub.begin(), ::towlower);
		if (subsection.empty()) {
			size_t equals = line.find('=');
			if (equals != line.npos) {
				std::string key = lower(trim(line.substr(0, equals)));
				group->main[std::wstring(key.begin(), key.end())] = trim(line.substr(equals + 1));
			}
		} else if (lower_sub == L"insertdeclarations") {
			group->declarations.push_back(line);
		} else if (lower_sub.size() > 8 && !lower_sub.compare(lower_sub.size() - 8, 8, L".replace")) {
			group->replacements[subsection.substr(0, subsection.size() - 8)] += line;
		} else {
			group->patterns[subsection] += line;
		}
	}

	auto words = [](const std::string &text) {
		std::set<std::string> out;
		size_t start = 0;

		while (start < text.size()) {
			size_t end = text.find(' ', start);
			if (end == text.npos)
				end = text.size();
			if (end > start)
				out.insert(text.substr(start, end - start));
			start = end + 1;
		}
		return out;
	};

	auto fail = [&](const std::string &reason) {
		for (auto &entry : written)
			groups->erase(entry.first);
		*why = reason;
		return false;
	};

	for (auto &entry : written) {
		if (groups->count(entry.first))
			return fail("a group of that name is there already: " + narrow(entry.first));
	}
	uint32_t text_hash = 0;
	for (const std::string &line : converted.lines)
		text_hash = crc32c_hw(text_hash, line.data(), line.size() + 1);
	for (auto &entry : written) {
		ShaderRegexGroup &made = (*groups)[entry.first];

		made.ini_section = entry.first;
		made.text_hash = text_hash;
		if (material) {
			made.spirv_material_slot = material->mask;
			if (material->kind == PixelMapPatch::Kind::Sample)
				made.spirv_sample_key = material->sample_key();
			if (material->kind == PixelMapPatch::Kind::ColorShift) {
				made.spirv_color_sample = material->sample_index;
				made.text_hash = crc32c_hw(text_hash, &material->sample_index, sizeof(material->sample_index));
			}
		}
		made.shader_models = words(entry.second.main[L"shader_model"]);
		made.temp_regs = words(entry.second.main[L"temps"]);
		for (const std::string &line : entry.second.declarations) {
			SpirvDeclaration declaration;
			if (!parse_spirv_declaration(line, G->IniParamsReg, &declaration))
				return fail("not a declaration for SPIR-V: " + line);
			made.spirv_declarations.push_back(declaration);
		}
		for (auto &pattern : entry.second.patterns) {
			bool spirv = !_wcsnicmp(pattern.first.c_str(), L"SpirvPattern", 12);
			ShaderRegexPattern &compiled = spirv ? made.spirv_patterns[pattern.first] : made.patterns[pattern.first];
			if (!compiled.compile(&pattern.second))
				return fail("a pattern of the conversion does not compile: " + pattern.second);
			auto replace = entry.second.replacements.find(pattern.first);
			if (replace != entry.second.replacements.end()) {
				compiled.replace = replace->second;
				compiled.do_replace = true;
			}
		}
	}
	return true;
}

}

// ShaderCache begin Cutout
std::optional<PixelMapPatch> ParseCutoutPatch(const std::vector<std::string> &lines,
	const std::vector<std::string> &replacement, const ShaderRegexDeclarations &declarations)
{
	static const Regex body(
		R"(\$\{header\}\n)"
		R"(ld_indexable\(texture1d\)\(float,float,float,float\) \$\{(?P<i>\w+)\}\.xyzw, l\((?P<index>\d+), 0\), t(?P<ini>\d+)\.xyzw\n)"
		R"(eq \$\{(?P=i)\}\.x, \$\{(?P=i)\}\.x, l\((?P<id>[-0-9.]+)\)\n)"
		R"(if_nz \$\{(?P=i)\}\.x\n)"
		R"(resinfo_indexable\(texture2d\)\(float,float,float,float\) \$\{(?P<s>\w+)\}\.xy, l\(0\), t(?P<mask>\d+)\.xyzw\n)"
		R"(add \$\{(?P=s)\}\.z, \$\{(?P=s)\}\.x, \$\{(?P=s)\}\.y\n)"
		R"(if_nz \$\{(?P=s)\}\.z\n)"
		R"(frc \$\{(?P<c>\w+)\}\.xy, v(?P<input>\d+)\.xyxx\n)"
		R"(mul \$\{(?P=c)\}\.xy, \$\{(?P=c)\}\.xyxx, \$\{(?P=s)\}\.xyxx\n)"
		R"(ftou \$\{(?P=c)\}\.xy, \$\{(?P=c)\}\.xyxx\n)"
		R"(mov \$\{(?P=c)\}\.zw, l\(0, 0, 0, 0\)\n)"
		R"(ld_indexable\(texture2d\)\(float,float,float,float\) \$\{(?P<m>\w+)\}\.(?P<channel>[xyzw]), \$\{(?P=c)\}\.xyzz, t(?P=mask)\.xyzw\n)"
		R"(lt \$\{(?P=m)\}\.x, \$\{(?P=m)\}\.(?P=channel), l\((?P<threshold>[-0-9.]+)\)\n)"
		R"(discard_nz \$\{(?P=m)\}\.x\n)"
		R"(endif\n)"
		R"(endif\z)");
	std::map<std::string, std::string> m;

	std::string pattern = join(lines, "");
	if (pattern.find("(?<header>") == pattern.npos)
		return std::nullopt;
	if (!body.match(join(content(replacement), "\n"), true, &m))
		return std::nullopt;
	if (content(declarations) != std::vector<std::string>{
			"dcl_resource_texture1d (float,float,float,float) t" + m["ini"],
			"dcl_resource_texture2d (float,float,float,float) t" + m["mask"] })
		return std::nullopt;
	auto read = [&](const char *field, auto &value) {
		const auto &text = m.at(field);
		const auto end = text.data() + text.size();
		auto result = std::from_chars(text.data(), end, value);
		return result.ec == std::errc() && result.ptr == end;
	};
	PixelMapPatch patch;
	if (!read("ini", patch.ini) || !read("index", patch.index) || !read("id", patch.id) ||
	    !read("mask", patch.mask) || !read("input", patch.input) || !read("threshold", patch.threshold) ||
	    patch.ini >= 128 || patch.mask >= 128 || patch.ini == patch.mask || !patch.input || patch.input >= 32 ||
	    !std::isfinite(patch.id) || !std::isfinite(patch.threshold))
		return std::nullopt;
	patch.channel = static_cast<unsigned>(std::string_view("xyzw").find(m.at("channel")));
	return patch;
}
// ShaderCache end Cutout

void SpirvConvertSources(const std::vector<ShaderRegexSource> &sources, const std::set<std::wstring> &files_with_vulkan_sections,
		std::vector<SpirvConverted> *converted, std::vector<std::pair<std::wstring, std::string>> *not_converted, ShaderRegexGroups *programs,
		std::vector<ShaderRegexGroup *> *providers)
{
	std::vector<std::wstring> files, spirv_folders;

	converted->clear();
	not_converted->clear();
	for (const ShaderRegexSource &source : sources) {
		if (std::none_of(files.begin(), files.end(), [&](const std::wstring &file) { return same_path(file, source.file); }))
			files.push_back(source.file);
		if (Group(&source).spirv())
			spirv_folders.push_back(folder_of(source.file));
	}

	for (const std::wstring &file : files) {
		struct Found {
			const Recipe *recipe;
			std::vector<std::string> key;
			std::vector<std::wstring> from;
			std::wstring prefix;
		};
		std::vector<Found> found;
		std::vector<const ShaderRegexSource*> patches;
		bool own_sections = std::any_of(files_with_vulkan_sections.begin(), files_with_vulkan_sections.end(),
			[&](const std::wstring &other) { return same_path(other, file); });
		bool own_spirv = std::any_of(spirv_folders.begin(), spirv_folders.end(),
			[&](const std::wstring &folder) { return same_path(folder, folder_of(file)); });

		for (const ShaderRegexSource &source : sources) {
			Group group(&source);
			if (same_path(source.file, file) && !group.replacements().empty() && !group.spirv())
				patches.push_back(&source);
		}
		for (const ShaderRegexSource *source : patches) {
			Group group(source);
			std::wstring id = source->prefix + source->name;
			std::vector<std::string> key;
			const Recipe *recipe = NULL;

			auto original = shader_regex_groups.find(id);
			auto route_for = [](const ShaderRegexGroup &group) {
				if (group.inference == ShaderRegexGroup::InsertAfterDeclarations)
					return "header_candidate";
				if (group.inference == ShaderRegexGroup::MatrixProduct)
					return "vertex_matrix_candidate";
				if (group.inference == ShaderRegexGroup::TransformVertex)
					return "vertex_dot_candidate";
				if (group.inference == ShaderRegexGroup::TranslateVertex)
					return "vertex_translation_candidate";
				if (group.inference == ShaderRegexGroup::NormalizeVector)
					return "normalization_candidate";
				if (group.inference == ShaderRegexGroup::TransformNormal || group.inference == ShaderRegexGroup::InitializeNormal)
					return "transform_candidate";
				if (group.inference == ShaderRegexGroup::GuardInstruction)
					return "guard_candidate";
				return group.inference ? "sample_candidate" : group.projection_provider ? "projection_candidate" : "unsupported";
			};
			auto plan = [&](const char *route) {
				if (!G->vk_dump_hashes)
					return;
				const char *dxil = "invalid";
				if (original != shader_regex_groups.end()) {
					const auto &g = original->second;
					dxil = g.translated ? "ir" : g.pixel_map ? "cutout" : g.dxil_atlas ? "atlas" :
						g.dxil() ? "native" : route_for(g);
				}
				VkDumpNote("ShaderPatchPlan [%s] %s %s\n", narrow(id).c_str(), dxil, route);
			};
			if (own_sections) {
				plan("native_file");
				not_converted->push_back({ id, "its ini has sections of its own for Vulkan" });
				continue;
			}
			if (own_spirv) {
				plan("native_folder");
				not_converted->push_back({ id, "its folder has a SPIR-V version of its own" });
				continue;
			}
			for (const Recipe *candidate : recipes) {
				if (candidate->match(group, &key)) {
					recipe = candidate;
					break;
				}
			}
			if (!recipe) {
				if (original != shader_regex_groups.end() && (original->second.translated || original->second.projection_provider)) {
					auto &provider = original->second;
					plan(provider.translated ? "ir" : route_for(provider));
					if (providers && provider.projection_provider)
						providers->push_back(&provider);
					if (provider.translated || provider.inference) {
						auto &dest = (*programs)[id];
						dest.ini_section = id;
						dest.text_hash = provider.text_hash;
						dest.shader_models = provider.shader_models;
						dest.translated = provider.translated;
						dest.inference = provider.inference;
						dest.spirv_declarations = dest.translated ? dest.translated->resources : provider.spirv_declarations;
						continue;
					}
					if (providers)
						continue;
				} else
					plan("unsupported");
				not_converted->push_back({ id, "no conversion knows this patch" });
				continue;
			}
			plan("recipe_candidate");
			auto same = std::find_if(found.begin(), found.end(), [&](const Found &other) {
				return other.recipe == recipe && other.key == key; });
			if (same == found.end()) {
				found.push_back({ recipe, key, {}, source->prefix });
				same = found.end() - 1;
			}
			same->from.push_back(source->name);
		}
		for (const Found &one : found) {
			SpirvConverted made;
			std::vector<std::string> names;

			for (const std::wstring &name : one.from)
				names.push_back("ShaderRegex" + narrow(name));
			made.prefix = one.prefix;
			made.recipe = one.recipe->name();
			for (const std::wstring &name : one.from)
				made.from.push_back(one.prefix + name);
			made.lines = one.recipe->write(narrow(one.from[0]) + "Vulkan", one.key, names);
			converted->push_back(std::move(made));
		}
	}
}

// The color call keeps the game's result ID. Texture overrides target its input.
std::string SpirvColorInput(const std::string &result)
{
	return "%zz_color_input_" + result;
}

static void material_color_groups(const PixelMapPatch &patch, unsigned location, std::vector<std::string> &lines)
{
	const bool color = patch.kind == PixelMapPatch::Kind::ColorShift;
	const bool hsv = color || patch.hsv;
	// Groups run in name order. Try both outputs before the primary-only variant of the same slot.
	const char *effect = color ? "Shift" : patch.bloom_target >= 0 ? "EmissionBloom" : "Emission";
	for (unsigned width : {2, 4}) {
		const std::string group = std::format("[ShaderRegexBuiltinMaterial{}V{}T{}", effect, width, patch.mask);
		lines.insert(lines.end(), {
			group + "]",
			"shader_model = ps_5_0",
			"temps = m zero index off params ini active on img uv4 uv size sizef scaled coord frac texel alpha enabled cond",
			group + ".InsertDeclarations]",
			std::format("dcl_resource_texture1d (float,float,float,float) t{}", patch.ini),
			std::format("dcl_resource_texture2d (float,float,float,float) t{}", patch.mask),
			group + ".SpirvPatternA]",
			std::format("^%zz_in_loc{} = OpVariable %zz_ptr_Input_v{}float Input$", location, width),
			group + ".SpirvPatternB]",
		});
		if (color) {
			const auto input = SpirvColorInput("${result}");
			lines.insert(lines.end(), {
				R"(^%(?<result>\w+) = (?<instruction>OpImageSample(?:Implicit|Explicit)Lod %zz_v4float [^\n]+)$)",
				group + ".SpirvPatternB.Replace]",
				input + " = ${instruction}\\n",
				"%${result} = OpFunctionCall %zz_v4float ${m}_apply_color " + input,
			});
		} else {
			lines.emplace_back(std::format("^%zz_out_loc{} = OpVariable %zz_ptr_Output_v4float Output$", patch.target));
		}
		if (patch.bloom_target >= 0) {
			lines.insert(lines.end(), {
				group + ".SpirvPatternBloom]",
				std::format("^%zz_out_loc{} = OpVariable %zz_ptr_Output_v4float Output$", patch.bloom_target),
			});
		}
		lines.insert(lines.end(), {
			group + ".SpirvPatternC]",
			"^@zz_globals$",
			group + ".SpirvPatternC.Replace]",
			"${zero} = OpConstant %zz_int 0\\n",
			"${index} = OpConstant %zz_int " + std::to_string(patch.index) + "\\n",
			"${off} = OpConstant %zz_float 0\\n",
		});
		lines.emplace_back("${m}_zero = OpConstantComposite %zz_v4float ${off} ${off} ${off} ${off}\\n");
		if (hsv || patch.bloom_target >= 0)
			lines.emplace_back("${m}_one = OpConstant %zz_float 1\\n");
		if (patch.bloom_target >= 0)
			lines.emplace_back("${m}_brow = OpConstant %zz_int " + std::to_string(patch.bloom_index()) + "\\n");
		if (patch.signal)
			lines.emplace_back("${m}_signalrow = OpConstant %zz_int " + std::to_string(patch.signal_index()) + "\\n");
		if (patch.blend || hsv || patch.signal) {
			lines.emplace_back("${m}_two = OpConstant %zz_float 2\\n");
			lines.emplace_back("${m}_three = OpConstant %zz_float 3\\n");
		}
		if (color)
			lines.emplace_back("${m}_type = OpTypeFunction %zz_v4float %zz_v4float\\n");
		if (patch.hsv)
			lines.emplace_back("${m}_row = OpConstant %zz_int " + std::to_string(patch.index + 1) + "\\n");
		if (hsv) {
			lines.insert(lines.end(), {
				"${m}_four = OpConstant %zz_float 4\\n",
				"${m}_six = OpConstant %zz_float 6\\n",
				"${m}_a = OpConstant %zz_float 0.666666667\\n",
				"${m}_b = OpConstant %zz_float 0.333333333\\n",
				"${m}_eps = OpConstant %zz_float 0.000001\\n",
				"${m}_offsets = OpConstantComposite %zz_v4float ${off} ${m}_a ${m}_b ${off}\\n",
				"${m}_center = OpConstantComposite %zz_v4float ${m}_three ${m}_three ${m}_three ${m}_three\\n",
				"${m}_unit = OpConstantComposite %zz_v4float ${m}_one ${m}_one ${m}_one ${m}_one\\n",
			});
		}
		lines.insert(lines.end(), {
			"@zz_globals",
			group + ".SpirvPatternD]",
			color ? R"(^OpFunctionEnd\s*\z)" : "^@zz_entry$",
			group + ".SpirvPatternD.Replace]",
		});
		if (color) {
			lines.insert(lines.end(), {
				"OpFunctionEnd\\n",
				"${m}_apply_color = OpFunction %zz_v4float None ${m}_type\\n",
				"${m}_original = OpFunctionParameter %zz_v4float\\n",
				"${m}_start = OpLabel\\n",
			});
		}
		lines.insert(lines.end(), {
			"${params} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${zero} ${index}\\n",
			"${ini} = OpLoad %zz_v4float ${params}\\n",
			color ? "${active} = OpCompositeExtract %zz_float ${ini} 3\\n" : "${active} = OpCompositeExtract %zz_float ${ini} 0\\n",
			"${on} = OpFOrdNotEqual %zz_bool ${active} ${off}\\n",
			"OpBranch ${m}_check\\n",
			"${m}_check = OpLabel\\n",
			"OpSelectionMerge ${m}_end None\\n",
			"OpBranchConditional ${on} ${m}_fetch ${m}_end\\n",
			"${m}_fetch = OpLabel\\n",
			"${img} = OpLoad %zz_image2d_float %t" + std::to_string(patch.mask) + "\\n",
			"${size} = OpImageQuerySizeLod %zz_v2int ${img} ${zero}\\n",
			std::format("{} = OpLoad %zz_v{}float %zz_in_loc{}\\n", width == 2 ? "${uv}" : "${uv4}", width, location),
		});
		if (width == 4)
			lines.emplace_back("${uv} = OpVectorShuffle %zz_v2float ${uv4} ${uv4} 0 1\\n");
		lines.insert(lines.end(), {
			"${frac} = OpExtInst %zz_v2float %zz_glsl Fract ${uv}\\n",
			"${sizef} = OpConvertSToF %zz_v2float ${size}\\n",
			"${scaled} = OpFMul %zz_v2float ${frac} ${sizef}\\n",
			"${coord} = OpConvertFToS %zz_v2int ${scaled}\\n",
			"${m}_map = OpImageFetch %zz_v4float ${img} ${coord} Lod ${zero}\\n",
			color ? "${alpha} = OpCompositeExtract %zz_float ${m}_map 0\\n" : "${alpha} = OpCompositeExtract %zz_float ${m}_map 3\\n",
		});
		if (patch.signal) {
			lines.insert(lines.end(), {
				"${m}_signalptr = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${zero} ${m}_signalrow\\n",
				"${m}_signal = OpLoad %zz_v4float ${m}_signalptr\\n",
				"${m}_mode = OpCompositeExtract %zz_float ${m}_signal 3\\n",
				"${m}_use = OpFOrdNotEqual %zz_bool ${m}_mode ${off}\\n",
				"${m}_maxsignal = OpFOrdEqual %zz_bool ${m}_mode ${m}_two\\n",
				"${m}_use4 = OpCompositeConstruct %zz_v4bool ${m}_use ${m}_use ${m}_use ${m}_use\\n",
				"${m}_peak4 = OpCompositeConstruct %zz_v4bool ${m}_maxsignal ${m}_maxsignal ${m}_maxsignal ${m}_maxsignal\\n",
				"${m}_upper = OpExtInst %zz_v4float %zz_glsl FMax ${m}_map ${m}_signal\\n",
				"${m}_source = OpSelect %zz_v4float ${m}_peak4 ${m}_upper ${m}_signal\\n",
				"${texel} = OpSelect %zz_v4float ${m}_use4 ${m}_source ${m}_map\\n",
			});
		} else
			lines.emplace_back(color ? "${texel} = OpCopyObject %zz_v4float ${m}_original\\n" : "${texel} = OpCopyObject %zz_v4float ${m}_map\\n");
		if (color) {
			lines.emplace_back("${m}_shift = OpCopyObject %zz_v4float ${ini}\\n");
		} else if (patch.hsv) {
			lines.insert(lines.end(), {
				"${m}_params = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${zero} ${m}_row\\n",
				"${m}_shift = OpLoad %zz_v4float ${m}_params\\n",
			});
		}
		if (hsv) {
			lines.insert(lines.end(), {
				"${m}_dh = OpCompositeExtract %zz_float ${m}_shift 0\\n",
				"${m}_ds = OpCompositeExtract %zz_float ${m}_shift 1\\n",
				"${m}_dv = OpCompositeExtract %zz_float ${m}_shift 2\\n",
				"${m}_enable = OpCompositeExtract %zz_float ${m}_shift 3\\n",
				"${m}_r = OpCompositeExtract %zz_float ${texel} 0\\n",
				"${m}_g = OpCompositeExtract %zz_float ${texel} 1\\n",
				"${m}_b0 = OpCompositeExtract %zz_float ${texel} 2\\n",
				"${m}_mx = OpExtInst %zz_float %zz_glsl FMax ${m}_r ${m}_g\\n",
				"${m}_mn = OpExtInst %zz_float %zz_glsl FMin ${m}_r ${m}_g\\n",
				"${m}_high = OpExtInst %zz_float %zz_glsl FMax ${m}_mx ${m}_b0\\n",
				"${m}_low = OpExtInst %zz_float %zz_glsl FMin ${m}_mn ${m}_b0\\n",
				"${m}_chroma = OpFSub %zz_float ${m}_high ${m}_low\\n",
				"${m}_denom = OpExtInst %zz_float %zz_glsl FMax ${m}_chroma ${m}_eps\\n",
				"${m}_peak = OpExtInst %zz_float %zz_glsl FMax ${m}_high ${m}_eps\\n",
				"${m}_red = OpFOrdEqual %zz_bool ${m}_high ${m}_r\\n",
				"${m}_green = OpFOrdEqual %zz_bool ${m}_high ${m}_g\\n",
				"${m}_gb = OpFSub %zz_float ${m}_g ${m}_b0\\n",
				"${m}_br = OpFSub %zz_float ${m}_b0 ${m}_r\\n",
				"${m}_rg = OpFSub %zz_float ${m}_r ${m}_g\\n",
				"${m}_alt = OpSelect %zz_float ${m}_green ${m}_br ${m}_rg\\n",
				"${m}_delta = OpSelect %zz_float ${m}_red ${m}_gb ${m}_alt\\n",
				"${m}_phasegb = OpSelect %zz_float ${m}_green ${m}_two ${m}_four\\n",
				"${m}_phase = OpSelect %zz_float ${m}_red ${off} ${m}_phasegb\\n",
				"${m}_ratio = OpFDiv %zz_float ${m}_delta ${m}_denom\\n",
				"${m}_sector = OpFAdd %zz_float ${m}_ratio ${m}_phase\\n",
				"${m}_h0 = OpFDiv %zz_float ${m}_sector ${m}_six\\n",
				"${m}_h = OpFAdd %zz_float ${m}_h0 ${m}_dh\\n",
				"${m}_s0 = OpFDiv %zz_float ${m}_chroma ${m}_peak\\n",
				"${m}_s1 = OpFAdd %zz_float ${m}_s0 ${m}_ds\\n",
				"${m}_s = OpExtInst %zz_float %zz_glsl FMax ${m}_s1 ${off}\\n",
				"${m}_v0 = OpFAdd %zz_float ${m}_high ${m}_dv\\n",
				"${m}_v = OpExtInst %zz_float %zz_glsl FClamp ${m}_v0 ${off} ${m}_one\\n",
				"${m}_hues = OpCompositeConstruct %zz_v4float ${m}_h ${m}_h ${m}_h ${m}_h\\n",
				"${m}_split = OpFAdd %zz_v4float ${m}_hues ${m}_offsets\\n",
				"${m}_wrap = OpExtInst %zz_v4float %zz_glsl Fract ${m}_split\\n",
				"${m}_wheel = OpVectorTimesScalar %zz_v4float ${m}_wrap ${m}_six\\n",
				"${m}_offset = OpFSub %zz_v4float ${m}_wheel ${m}_center\\n",
				"${m}_dist = OpExtInst %zz_v4float %zz_glsl FAbs ${m}_offset\\n",
				"${m}_ramp = OpFSub %zz_v4float ${m}_dist ${m}_unit\\n",
				"${m}_clamp = OpExtInst %zz_v4float %zz_glsl FClamp ${m}_ramp ${m}_zero ${m}_unit\\n",
				"${m}_depth = OpFSub %zz_v4float ${m}_unit ${m}_clamp\\n",
				"${m}_sat = OpVectorTimesScalar %zz_v4float ${m}_depth ${m}_s\\n",
				"${m}_result = OpFSub %zz_v4float ${m}_unit ${m}_sat\\n",
				"${m}_rgb = OpVectorTimesScalar %zz_v4float ${m}_result ${m}_v\\n",
				"${m}_apply = OpFOrdNotEqual %zz_bool ${m}_enable ${off}\\n",
				"${m}_cond = OpCompositeConstruct %zz_v4bool ${m}_apply ${m}_apply ${m}_apply ${m}_apply\\n",
				"${m}_adjusted = OpSelect %zz_v4float ${m}_cond ${m}_rgb ${texel}\\n",
			});
		}
		if (color) {
			lines.insert(lines.end(), {
				"${m}_color = OpVectorShuffle %zz_v4float ${m}_adjusted ${texel} 0 1 2 7\\n",
				"${enabled} = OpFOrdNotEqual %zz_bool ${alpha} ${off}\\n",
				"${cond} = OpCompositeConstruct %zz_v4bool ${enabled} ${enabled} ${enabled} ${enabled}\\n",
				"${m}_final = OpSelect %zz_v4float ${cond} ${m}_color ${texel}\\n",
				"OpBranch ${m}_end\\n",
				"${m}_end = OpLabel\\n",
				"${m}_out = OpPhi %zz_v4float ${m}_final ${m}_fetch ${m}_original ${m}_check\\n",
				"OpReturnValue ${m}_out\\n",
				"OpFunctionEnd\\n",
			});
			continue;
		}
		lines.emplace_back(patch.hsv ? "${m}_weighted = OpVectorTimesScalar %zz_v4float ${m}_adjusted ${alpha}\\n" :
			"${m}_weighted = OpVectorTimesScalar %zz_v4float ${texel} ${alpha}\\n");
		lines.insert(lines.end(), {
			"${m}_gain = OpVectorShuffle %zz_v4float ${ini} ${ini} 1 2 3 0\\n",
			"${m}_primary = OpFMul %zz_v4float ${m}_weighted ${m}_gain\\n",
		});
		if (patch.bloom_target >= 0) {
			lines.insert(lines.end(), {
				"${m}_bparams = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${zero} ${m}_brow\\n",
				"${m}_bgain = OpLoad %zz_v4float ${m}_bparams\\n",
				"${m}_brgba = OpCompositeInsert %zz_v4float ${m}_one ${m}_weighted 3\\n",
				"${m}_bloom = OpFMul %zz_v4float ${m}_brgba ${m}_bgain\\n",
			});
		}
		lines.insert(lines.end(), {
			"OpBranch ${m}_end\\n",
			"${m}_end = OpLabel\\n",
			"${m}_alpha = OpPhi %zz_float ${alpha} ${m}_fetch ${off} ${m}_check\\n",
			"${m}_lit = OpPhi %zz_v4float ${m}_primary ${m}_fetch ${m}_zero ${m}_check\\n",
		});
		if (patch.bloom_target >= 0)
			lines.emplace_back("${m}_blit = OpPhi %zz_v4float ${m}_bloom ${m}_fetch ${m}_zero ${m}_check\\n");
		if (patch.blend) {
			lines.insert(lines.end(), {
				"${m}_maximum = OpFOrdEqual %zz_bool ${active} ${m}_two\\n",
				"${m}_add = OpFOrdEqual %zz_bool ${active} ${m}_three\\n",
				"${m}_maskmax = OpCompositeConstruct %zz_v4bool ${m}_maximum ${m}_maximum ${m}_maximum ${m}_maximum\\n",
				"${m}_maskadd = OpCompositeConstruct %zz_v4bool ${m}_add ${m}_add ${m}_add ${m}_add\\n",
			});
		}
		lines.insert(lines.end(), {
			"${enabled} = OpFOrdNotEqual %zz_bool ${m}_alpha ${off}\\n",
			"${cond} = OpCompositeConstruct %zz_v4bool ${enabled} ${enabled} ${enabled} ${enabled}\\n",
			"@zz_entry",
		});
		for (int slot : {static_cast<int>(patch.target), patch.bloom_target}) {
			if (slot < 0)
				continue;
			const bool bloom = slot == patch.bloom_target;
			const auto pattern = group + (bloom ? ".SpirvPatternOutputBloom" : ".SpirvPatternOutputColor");
			const auto output = "%zz_out_loc" + std::to_string(slot);
			const std::string name = bloom ? "${m}_bloom_${store}_" : "${m}_color_${store}_";
			lines.insert(lines.end(), {
				pattern + "]",
				"^OpStore " + output + R"( (?<base>%\w+)(?<access>[^\n]*)$)",
				pattern + ".Replace]",
			});
			std::string value = bloom ? "${m}_blit" : "${m}_lit";
			if (patch.blend) {
				lines.insert(lines.end(), {
					name + "max = OpExtInst %zz_v4float %zz_glsl FMax ${base} " + value + "\\n",
					name + "sum = OpFAdd %zz_v4float ${base} " + value + "\\n",
					name + "selected = OpSelect %zz_v4float ${m}_maskmax " + name + "max " + value + "\\n",
					name + "mix = OpSelect %zz_v4float ${m}_maskadd " + name + "sum " + name + "selected\\n",
				});
				value = name + "mix";
			}
			if (!bloom) {
				lines.emplace_back(name + "rgba = OpVectorShuffle %zz_v4float " + value + " ${base} 0 1 2 7\\n");
				value = name + "rgba";
			}
			lines.emplace_back(name + "output = OpSelect %zz_v4float ${cond} " + value + " ${base}\\n");
			lines.emplace_back("OpStore " + output + " " + name + "output${access}");
		}
	}
}

bool RegisterSpirvMaterialMap(const PixelMapPatch &patch, ShaderRegexGroups *groups)
{
	SpirvConverted converted;
	converted.prefix = L"ShaderRegex";
	const unsigned location = patch.automatic_uv() ? 0 : patch.input - 1;
	if (patch.kind == PixelMapPatch::Kind::Sample) {
		const auto name = std::format("[ShaderRegexBuiltinMaterialTexture{:02}", 2 * PixelMapPatch::sample_limit - 1 - patch.sample_key());
		converted.lines = {
			name + "]",
			"shader_model = ps_5_0",
			"temps = zero index off ptr row flag active condition image combined original replacement",
			name + ".InsertDeclarations]",
			std::format("dcl_resource_texture1d (float,float,float,float) t{}", patch.ini),
			std::format("dcl_resource_texture2d (float,float,float,float) t{}", patch.mask),
			name + ".SpirvPatternSample]",
			R"(^(?<result>%\w+) = (?<op>OpImageSample(?:Implicit|Explicit)Lod %zz_v4float )(?<pair>%\d+)(?<tail> [^\n]*)$)",
			name + ".SpirvPatternSample.Replace]",
			"${original} = ${op}${pair}${tail}\\n",
			"${ptr} = OpAccessChain %zz_ptr_Uniform_v4float %IniParams ${zero} ${index}\\n",
			"${row} = OpLoad %zz_v4float ${ptr}\\n",
			"${flag} = OpCompositeExtract %zz_float ${row} 0\\n",
			"${active} = OpFOrdNotEqual %zz_bool ${flag} ${off}\\n",
			"${condition} = OpCompositeConstruct %zz_v4bool ${active} ${active} ${active} ${active}\\n",
			"${image} = OpLoad %zz_image2d_float %t" + std::to_string(patch.mask) + "\\n",
			"${combined} = OpSampledImage %zz_sampled_image2d_float ${image} ${sampler}\\n",
			"${replacement} = ${op}${combined}${tail}\\n",
			"${result} = OpSelect %zz_v4float ${condition} ${replacement} ${original}",
			name + ".SpirvPatternB]",
			"^@zz_globals$",
			name + ".SpirvPatternB.Replace]",
			"${zero} = OpConstant %zz_int 0\\n",
			"${index} = OpConstant %zz_int " + std::to_string(patch.index) + "\\n",
			"${off} = OpConstant %zz_float 0\\n",
			"@zz_globals",
		};
	} else if (patch.kind == PixelMapPatch::Kind::Emission || patch.kind == PixelMapPatch::Kind::ColorShift)
		material_color_groups(patch, location, converted.lines);
	else
		converted.lines = CutoutMask(true).write("BuiltinMaterialCutout", {
			std::to_string(patch.ini), std::to_string(patch.index), std::format("{}", patch.id),
			std::to_string(patch.mask), std::to_string(location), std::to_string(patch.channel),
			std::format("{}", patch.threshold), "24" }, { "material" });
	std::string why;
	if (build_groups(converted, groups, &why, &patch))
		return true;
	LogInfo("Material: %s\n", why.c_str());
	return false;
}

void VkConvertShaderRegexGroups()
{
	std::vector<ShaderRegexSource> sources;
	std::set<std::wstring> vulkan_files;
	std::vector<SpirvConverted> converted;
	std::vector<std::pair<std::wstring, std::string>> not_converted;
	ShaderRegexGroups groups;
	LARGE_INTEGER start, end, frequency;

	QueryPerformanceCounter(&start);
	GetShaderRegexSources(&sources, &vulkan_files);
	std::vector<ShaderRegexGroup *> providers;
	std::vector<ShaderRegexGroup *> mappings;
	for (auto &[name, group] : shader_regex_groups)
		if (group.spirv() && group.projection)
			mappings.push_back(&group);
	SpirvConvertSources(sources, vulkan_files, &converted, &not_converted, &groups, mappings.empty() ? nullptr : &providers);

	for (const SpirvConverted &one : converted) {
		std::string why, from, to;

		for (const std::wstring &id : one.from)
			from += (from.empty() ? "[" : ", [") + narrow(id) + "]";
		if (!build_groups(one, &groups, &why)) {
			VkDumpNote("*** ShaderRegex: %s could not be converted for Vulkan: %s\n", from.c_str(), why.c_str());
			continue;
		}
		for (const std::string &line : one.lines) {
			if (line.size() > 2 && line[0] == '[' && line.back() == ']' && line.find('.') == line.npos)
				to += (to.empty() ? "[" : ", [") + line.substr(1, line.size() - 2) + "]";
		}
		VkDumpNote("ShaderRegex: %s is used for Vulkan as %s (%s)\n", from.c_str(), to.c_str(), one.recipe.c_str());
	}
	for (const auto &one : not_converted)
		VkDumpNote("ShaderRegex: the D3D11 patch [%s] is not used for Vulkan: %s\n", narrow(one.first).c_str(), one.second.c_str());
	QueryPerformanceCounter(&end);
	QueryPerformanceFrequency(&frequency);
	if (!sources.empty())
		VkDumpNote("ShaderRegex: %u groups looked at for the conversion for Vulkan in %.2f ms\n",
			(unsigned)sources.size(), (end.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart);

	ShaderRegexConfigUpdate update;
	std::ranges::sort(providers, {}, &ShaderRegexGroup::ini_section);
	for (auto *mapping : mappings) {
		auto &matched = mapping->projection->providers;
		matched.clear();
		for (auto *provider : providers)
			if (provider->shader_models.contains(*mapping->shader_models.begin()))
				matched.push_back(provider);
	}
	vk_converted_regex_groups.swap(groups);
}
