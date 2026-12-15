#include "IniSections.h"
#include "Globals.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <ranges>
#include <set>
#include <sstream>

namespace {
using std::wstring_view;
constexpr WStringInsensitiveEquality iequals;
constexpr wstring_view resource_prefix = L"resource\\rabbitfx\\";
constexpr wstring_view command_prefix = L"commandlist\\rabbitfx\\";
constexpr wstring_view variable_prefix = L"$\\rabbitfx\\";

struct Pass {
	wstring index, filter;
	float value = 0;
};

struct Profile {
	wstring name, core, layout;
	wstring retain, alternate, condition;
	wstring bloom_target, bloom_scale;
	IniSectionMap textures{{L"diffuse", L"diffuse"}, {L"normalmap", L"normal"}, {L"lightmap", L"lightmap"}};
	std::map<wstring, Pass, WStringInsensitiveLess> passes;
	IniSectionMap slots{{L"vk_diffuse", L"diffuse"}, {L"vk_normalmap", L"normal"}, {L"vk_lightmap", L"lightmap"}};
	IniSectionSet variables, commands, preserved_groups;
	bool post_reset = false;
	bool clear_effects = false;
	bool reviewed = false;
	bool embedded = false;
};

struct Usage {
	std::map<wstring, wstring, WStringInsensitiveLess> maps;
	IniSectionSet commands;
	IniSectionSet consumers;
	bool glow = false;
	bool mask = false;
	bool blend = false;
	bool slots = false;
	bool direct = true;
	bool alternate = false;
	size_t calls = 0;
	size_t assignments = 0;
};

wstring lower(wstring text)
{
	std::ranges::transform(text, text.begin(), ::towlower);
	return text;
}

bool starts_with(wstring_view value, wstring_view prefix)
{
	return iequals(value.substr(0, prefix.size()), prefix);
}

bool mentions_rabbitfx(wstring_view line)
{
	for (size_t pos = line.find(L'\\'); pos != line.npos; pos = line.find(L'\\', pos + 1))
		if (starts_with(line.substr(pos), L"\\rabbitfx\\"))
			return true;
	return false;
}

bool identifier(wchar_t c)
{
	return iswalnum(c) || c == L'_';
}

bool parse_profile(const IniSection &section, bool embedded, const std::optional<RabbitFXProvider> &provider, Profile &profile)
{
	if (section.kv_vec.size() != section.kv_map.size())
		return false;
	profile.embedded = embedded;
	for (const auto &[key, value] : section.kv_map) {
		const auto field = lower(key);
		const auto dot = field.find(L'.');
		const auto name = dot == field.npos ? wstring{} : field.substr(dot + 1);
		if (dot != field.npos && (name.empty() || !std::ranges::all_of(name, identifier)))
			return false;
		if (field == L"name") profile.name = value;
		else if (field == L"core") profile.core = value;
		else if (field == L"layout") profile.layout = value;
		else if (field == L"retain") profile.retain = lower(value);
		else if (field == L"alternate") profile.alternate = lower(value);
		else if (field == L"condition") profile.condition = value;
		else if (field == L"reset" && iequals(value, L"post")) profile.post_reset = true;
		else if (field == L"clear" && iequals(value, L"effects")) profile.clear_effects = true;
		else if (field == L"bloom_target" && value.size() == 1 && value[0] >= L'0' && value[0] <= L'7')
			profile.bloom_target = value;
		else if (field == L"bloom_scale") profile.bloom_scale = value;
		else if (field.starts_with(L"texture.")) {
			if (name == L"glowmap" || name == L"fxmap" || !std::ranges::all_of(value, identifier) ||
			    !profile.textures.emplace(name, lower(value)).second)
				return false;
		} else if (field.starts_with(L"slot.")) {
			if (!profile.slots.emplace(name, lower(value)).second)
				return false;
		} else if (field.starts_with(L"pass.") || field.starts_with(L"filter.")) {
			float number;
			if (!TryParseFloatLiteral(value, number) || !std::isfinite(number) || number <= 0.f)
				return false;
			auto &pass = profile.passes[name];
			if (field.starts_with(L"pass.")) {
				pass.index = value;
				pass.value = number;
			} else
				pass.filter = value;
		} else if (embedded && field.starts_with(L"passthrough.")) {
			if (value == L"variable") profile.variables.insert(name);
			else if (value == L"command") profile.commands.insert(name);
			else if (value == L"shaderregex") profile.preserved_groups.insert(name);
			else return false;
		} else if (embedded && (field.starts_with(L"provider.") || field.starts_with(L"lines."))) {
			wchar_t *end;
			const auto hash = wcstoull(value.c_str(), &end, 16);
			if (*end || !hash || value.size() != 16)
				return false;
			if (provider && hash == (field.starts_with(L"provider.") ? provider->file : provider->lines))
				profile.reviewed = true;
		} else
			return false;
	}
	IniSectionSet roles;
	for (const auto &[name, role] : profile.textures)
		if (!roles.insert(role).second)
			return false;
	for (const auto &[name, role] : profile.slots)
		if (!roles.contains(role))
			return false;
	std::set<float> indices;
	for (auto &[name, pass] : profile.passes) {
		if (pass.index.empty() || !indices.insert(pass.value).second)
			return false;
		if (pass.filter.empty())
			pass.filter = pass.index;
	}
	return !profile.name.empty() && (profile.layout.empty() ? embedded && profile.passes.empty() : starts_with(profile.layout, L"TextureLayout")) &&
		profile.alternate.empty() == profile.condition.empty() &&
		(profile.retain.empty() || profile.retain != profile.alternate);
}

bool inspect(const IniLine &line, const Profile &profile, bool installed, Usage &usage)
{
	const auto raw = lower(line.raw_line);
	const auto key = lower(line.first);
	const auto value = lower(line.second);
	wstring_view lhs = key;
	if (lhs.starts_with(L"pre ")) lhs.remove_prefix(4);
	if (lhs.starts_with(L"post ")) lhs.remove_prefix(5);
	if (lhs == L"run" && value.starts_with(command_prefix)) {
		const auto name = value.substr(command_prefix.size());
		if (name.empty())
			return false;
		if (installed && profile.commands.contains(name))
			return true;
		if (name != L"settextures" && name != L"run" && name != L"colorshift" &&
			name != L"clear" && name != L"cleartsr" && name != L"clean" && name != L"cleantextures" &&
			name != profile.retain && name != profile.alternate)
			return false;
		if (name == L"settextures" || name == profile.retain || name == profile.alternate) {
			++usage.calls;
			usage.direct &= key == L"run" && name != profile.alternate;
		}
		usage.commands.insert(name);
		usage.consumers.insert(line.ini_namespace);
		return true;
	}
	if (lhs.starts_with(resource_prefix)) {
		const auto name = lhs.substr(resource_prefix.size());
		if (auto map = profile.textures.find(name); map != profile.textures.end()) {
			usage.maps.emplace(*map);
			usage.alternate |= !profile.condition.empty() &&
				(map->second == L"diffuse" || map->second == L"normal" || map->second == L"lightmap");
			++usage.assignments;
			usage.direct &= lhs == key && value.starts_with(L"ref resource") &&
				value.find_first_of(L" \t", 4) == wstring::npos;
		} else if (name == L"glowmap") {
			usage.glow = true;
		} else if (name == L"fxmap") {
			usage.mask = true;
		} else {
			return false;
		}
		if (value.find(L"\\rabbitfx\\") == wstring::npos)
			return true;
	}
	size_t pos = 0;
	bool variable = false;
	while ((pos = raw.find(variable_prefix, pos)) != wstring::npos) {
		variable = true;
		pos += variable_prefix.size();
		size_t end = pos;
		while (end < raw.size() && (identifier(raw[end]) || raw[end] == L'\\'))
			++end;
		const wstring_view name(raw.data() + pos, end - pos);
		pos = end;
		if (name == L"h" || name == L"s" || name == L"v" || name == L"brightness" || name == L"interpolate")
			continue;
		if (name == L"blendmode" && (!installed || profile.variables.contains(name))) {
			usage.blend = true;
			continue;
		}
		if (profile.slots.contains(name)) {
			if (lhs.starts_with(variable_prefix))
				return false;
			usage.slots = true;
			continue;
		}
		if (profile.passes.contains(wstring(name))) {
			usage.consumers.insert(line.ini_namespace);
			continue;
		}
		if (installed && profile.variables.contains(name))
			continue;
		return false;
	}
	return variable && raw.find(resource_prefix) == wstring::npos && raw.find(command_prefix) == wstring::npos;
}

void replace_line(IniLine &line, wstring key, wstring value)
{
	line.first = std::move(key);
	line.second = std::move(value);
	line.raw_line = line.first + L" = " + line.second;
}

void redirect_slots(wstring &text, const Profile &profile)
{
	const auto original = lower(text);
	size_t pos = 0, copied = 0;
	wstring result;
	while ((pos = original.find(variable_prefix, pos)) != original.npos) {
		const auto start = pos;
		pos += variable_prefix.size();
		size_t end = pos;
		while (end < original.size() && (identifier(original[end]) || original[end] == L'\\'))
			++end;
		const wstring_view name(original.data() + pos, end - pos);
		pos = end;
		auto slot = profile.slots.find(name);
		if (slot == profile.slots.end())
			continue;
		result.append(text, copied, start - copied);
		result.append(L"ps->material_slot(").append(slot->second).append(L")");
		copied = end;
	}
	if (copied)
		text = result.append(text, copied);
}

bool rewrite_pass_comparisons(CommandListEvaluatable *node, const Profile &profile, const wstring &layout, wstring &expression)
{
	auto *op = dynamic_cast<CommandListOperator *>(node);
	if (!op)
		return true;
	auto *left = op->lhs ? op->lhs->as_operand : nullptr;
	auto *right = op->rhs->as_operand;
	if (left && right && (left->token == L"ps" || right->token == L"ps")) {
		auto *shader = left->token == L"ps" ? left : right;
		auto *pass = shader == left ? right : left;
		for (const auto &[name, mapping] : profile.passes) {
			if (pass->token != wstring(variable_prefix) + name &&
			    (pass->type != ParamOverrideType::VALUE || pass->val != mapping.value))
				continue;
			if (op->token != L"==" && op->token != L"!=")
				return false;
			const auto query = L"ps->material_pass(" + layout + L")";
			for (auto *operand : {right, left})
				expression.replace(operand->token_pos, operand->token.size(), operand == shader ? query : mapping.filter);
			return true;
		}
	}
	// Edit the right subtree first so the original token offsets stay valid.
	return rewrite_pass_comparisons(op->rhs.get(), profile, layout, expression) &&
		(!op->lhs || rewrite_pass_comparisons(op->lhs.get(), profile, layout, expression));
}

bool translate_guard(wstring &line, const Profile &profile, const wstring &layout)
{
	const size_t start = line.starts_with(L"if ") ? 3 : line.starts_with(L"elif ") ? 5 : line.starts_with(L"else if ") ? 8 : 0;
	if (start && line.contains(L"ps")) {
		auto expression = line.substr(start);
		auto tree = CommandListExpression::parse_unbound(expression);
		if (!tree || !rewrite_pass_comparisons(tree.get(), profile, layout, expression))
			return false;
		line.replace(start, wstring::npos, expression);
	}
	return std::ranges::none_of(profile.passes, [&](const auto &pass) {
		return line.contains(wstring(variable_prefix) + pass.first);
	});
}

struct DirectCall {
	IniSection *section;
	size_t first, end;
	wstring name;
	IniSection material;
};

std::vector<DirectCall> plan_direct(IniSections &sections, const Usage &usage, const Profile &profile)
{
	std::vector<DirectCall> calls;
	if (!usage.direct || !usage.calls || usage.alternate)
		return calls;

	// Resource selections survive calls across sections. Elide them only if
	// every write is consumed immediately and no call can read another batch.
	size_t consumed = 0;
	for (auto &[id, section] : sections) {
		auto &lines = section.kv_vec;
		for (size_t i = 0; i < lines.size(); ++i) {
			const auto &call = lines[i];
			if (!iequals(call.first, L"run") || iequals(call.ini_namespace, L"RabbitFX") || !starts_with(call.second, command_prefix))
				continue;
			const auto name = wstring_view(call.second).substr(command_prefix.size());
			if (!iequals(name, L"settextures") && !iequals(name, profile.retain))
				continue;
			DirectCall batch{ &section, i, i, L"MaterialXXMIRabbitFX" + std::to_wstring(calls.size()) };
			batch.material.ini_namespace = call.ini_namespace;
			wstring qualified;
			if (!get_namespaced_section_name_lower(&batch.name, &call.ini_namespace, &qualified) ||
				sections.contains(qualified) || sections.contains(batch.name))
				return {};
			IniSectionSet seen;
			while (batch.first) {
				const auto &line = lines[batch.first - 1];
				if (!iequals(line.ini_namespace, call.ini_namespace) || !starts_with(line.first, resource_prefix))
					break;
				const auto map = usage.maps.find(line.first.substr(resource_prefix.size()));
				if (map == usage.maps.end())
					break;
				if (!seen.insert(map->second).second)
					return {};
				auto source = line.second.substr(4);
				wstring local;
				if (!sections.contains(source) && (!get_namespaced_section_name_lower(&source, &line.ini_namespace, &local) || !sections.contains(local)))
					return {};
				auto &field = batch.material.kv_vec.emplace_back(line);
				replace_line(field, map->second, source + L" optional");
				--batch.first;
			}
			// Retained selections require every batch to overwrite all inputs
			// before a previous selection can be elided.
			if (batch.first == i || (usage.commands.contains(profile.retain) && seen.size() != usage.maps.size()))
				return {};
			if (!profile.layout.empty()) {
				auto &field = batch.material.kv_vec.emplace_back(call);
				replace_line(field, L"layout", profile.layout);
			}
			consumed += i - batch.first;
			calls.push_back(std::move(batch));
		}
	}
	if (consumed != usage.assignments || calls.size() != usage.calls)
		return {};
	return calls;
}

void apply_direct(IniSections &sections, std::vector<DirectCall> &calls)
{
	for (auto &batch : std::views::reverse(calls)) {
		wstring qualified;
		get_namespaced_section_name_lower(&batch.name, &batch.material.ini_namespace, &qualified);
		sections.emplace(qualified, std::move(batch.material));
		auto &lines = batch.section->kv_vec;
		replace_line(lines[batch.end], L"material_textures", batch.name);
		lines.erase(lines.begin() + batch.first, lines.begin() + batch.end);
	}
}

wstring adapter(const Usage &usage, const Profile &profile, bool installed, bool direct)
{
	const auto &layout = profile.layout;
	std::wostringstream out;
	out << L"namespace = RabbitFX\n";
	if (!installed) {
		out << L"[Constants]\nglobal $h = 0\nglobal $s = 0\nglobal $v = 0\nglobal $brightness = 1\n"
			L"global $interpolate = 1\nglobal $blendmode = 0\n";
		for (const auto &[name, pass] : profile.passes)
			out << L"global $" << name << L" = " << pass.index << L"\n";
		if (usage.glow)
			out << L"[ResourceGlowMap]\n";
		if (usage.mask)
			out << L"[ResourceFXMap]\n";
		if (!direct)
			for (const auto &[name, role] : usage.maps)
				out << L"[Resource" << name << L"]\n";
	}

	const auto &commands = usage.commands;
	if (usage.calls && !direct) {
		if (!usage.maps.empty()) {
			out << L"[MaterialTextures]\n";
			if (!layout.empty())
				out << L"layout = " << layout << L"\n";
			for (const auto &[name, role] : usage.maps)
				out << role << L" = Resource" << name << L" optional\n";
		}
		if (usage.alternate) {
			out << L"[MaterialAlternate]\ncondition = " << profile.condition << L"\n";
			for (const auto &[name, role] : usage.maps)
				if (role == L"diffuse" || role == L"normal" || role == L"lightmap")
					out << role << L" = Resource" << name << L" optional\n";
		}
		for (const auto &name : commands) {
			if (name != L"settextures" && name != profile.retain && name != profile.alternate)
				continue;
			out << L"[CommandList" << name << L"]\n";
			if (usage.maps.empty())
				out << L"material_textures = null\n";
			else if (usage.alternate && name == profile.alternate)
				out << L"material_textures = MaterialAlternate\n";
			else if (usage.alternate)
				out << L"if " << profile.condition << L"\nmaterial_textures = MaterialAlternate\nelse\nmaterial_textures = MaterialTextures\nendif\n";
			else
				out << L"material_textures = MaterialTextures\n";
			if (name == L"settextures")
				for (const auto &[map, role] : usage.maps)
					out << L"Resource" << map << L" = null\n";
		}
	}

	const bool run = commands.contains(L"run");
	const bool color = commands.contains(L"colorshift");
	const wstring gate = layout.empty() ? L"" : L"layout = " + layout + L"\n";
	const auto hsv = L"hue = $h\nsaturation = $s\nvalue = $v\ninterpolate = $interpolate\n";
	if (run && usage.glow) {
		const wstring emission = wstring(L"emission = ResourceGlowMap\nbrightness = $brightness\n") +
			(profile.bloom_target.empty() ? L"" : L"bloom_target = " + profile.bloom_target + L"\n") +
			(profile.bloom_scale.empty() ? L"" : L"bloom_scale = " + profile.bloom_scale + L"\n") +
			(usage.blend ? L"emission_blend = $blendmode != 0\n" : L"");
		out << L"[MaterialGlow]\n" << gate << emission << hsv;
		if (usage.mask)
			out << L"[MaterialCombined]\n" << gate << emission << hsv << L"cutout = ResourceFXMap\n";
	}
	if (run && usage.mask)
		out << L"[MaterialMask]\n" << gate << L"cutout = ResourceFXMap\n";
	if (color)
		out << L"[MaterialColor]\n" << gate << L"color_mask = ResourceFXMap\n" << hsv;
	if (run) {
		out << L"[CommandListRun]\n";
		if (usage.glow && usage.mask)
			out << L"if ResourceGlowMap !== null && ResourceFXMap !== null\nmaterial_effects = MaterialCombined\n"
				L"elif ResourceGlowMap !== null\nmaterial_effects = MaterialGlow\n"
				L"else\nmaterial_effects = MaterialMask\nendif\n";
		else if (usage.glow)
			out << L"material_effects = MaterialGlow\n";
		else if (usage.mask)
			out << L"material_effects = MaterialMask\n";
		else
			out << L"material_effects = null\n";
		if (usage.glow)
			out << L"ResourceGlowMap = null\n";
	}
	for (auto name : { L"run", L"colorshift" }) {
		if (!commands.contains(name))
			continue;
		if (iequals(name, L"colorshift"))
			out << L"[CommandListColorShift]\nmaterial_color = MaterialColor\n";
		if (usage.mask)
			out << L"ResourceFXMap = null\n";
		out << L"$h = 0\n$s = 0\n$v = 0\n";
		if (profile.post_reset)
			out << L"$brightness = 0\npost $brightness = 1\npost $interpolate = 1\n";
		else
			out << L"$brightness = 1\n$interpolate = 1\n";
		if (usage.blend)
			out << L"$blendmode = 0\n";
	}
	for (auto name : { L"clear", L"cleartsr", L"clean", L"cleantextures" }) {
		if (!commands.contains(name))
			continue;
		out << L"[CommandList" << name << L"]\n";
		const bool textures_only = iequals(name, L"cleantextures") || iequals(name, L"cleartsr");
		const bool effects_only = profile.clear_effects && iequals(name, L"clear");
		if (usage.calls && !effects_only && !iequals(name, L"clean"))
			out << L"material_textures = null\n";
		if (textures_only)
			continue;
		if (effects_only)
			out << L"$h = 0\n$s = 0\n$v = 0\n$brightness = 1\n$interpolate = 1\n";
		if (run)
			out << L"material_effects = null\n";
		if (color)
			out << L"material_color = null\n";
	}
	return out.str();
}
}

void ConfigureRabbitFX(IniSections &sections, std::optional<RabbitFXProvider> provider)
{
	wchar_t mode[32], requested[32];
	GetIniString(L"Rendering", L"rabbitfx_compatibility", L"auto", mode, std::size(mode));
	if (iequals(mode, L"off"))
		return;
	const bool audit = iequals(mode, L"audit");
	if (!audit && !iequals(mode, L"auto")) {
		LogWarningW(L"Unknown rabbitfx_compatibility setting: %ls\n", mode);
		return;
	}
	GetIniString(L"Rendering", L"material_profile", L"auto", requested, std::size(requested));
	const bool automatic = iequals(requested, L"auto");
	const auto defaults = ParseIniDefinitions(ReadIniResource(L"RABBITFX_PROFILES"));
	IniSectionSet namespaces;
	for (const auto &[id, section] : sections)
		if (!section.ini_namespace.empty())
			namespaces.insert(section.ini_namespace);
	std::optional<Profile> profile;
	for (const auto *source : { &defaults, &std::as_const(sections) }) {
		for (auto it = source->lower_bound(L"RabbitFXProfile"); it != source->end() && starts_with(it->first, L"RabbitFXProfile"); ++it) {
			Profile candidate;
			if (!parse_profile(it->second, source == &defaults, provider, candidate)) {
				LogWarningW(L"RabbitFX: invalid profile [%ls], preserving original commands\n", it->first.c_str());
				return;
			}
			if (automatic ? !candidate.reviewed && !namespaces.contains(candidate.core) : !iequals(candidate.name, requested))
				continue;
			if (profile) {
				LogWarning("RabbitFX: conflicting profiles, preserving original commands\n");
				return;
			}
			profile = std::move(candidate);
		}
	}
	if (provider && (!profile || !profile->reviewed)) {
		LogWarning("RabbitFX: unrecognized or multiple providers, preserving original commands\n");
		return;
	}
	Usage usage;
	for (auto &[id, section] : sections) {
		if (iequals(section.ini_namespace, L"RabbitFX"))
			continue;
		for (const auto &line : section.kv_vec) {
			if (!mentions_rabbitfx(line.raw_line) || iequals(line.ini_namespace, L"RabbitFX"))
				continue;
			if (!profile || !inspect(line, *profile, provider.has_value(), usage)) {
				LogWarning("RabbitFX: %s in [%S] %S, preserving original commands\n",
					profile ? "unsupported reference" : "no material profile", id.c_str(), line.raw_line.c_str());
				return;
			}
		}
	}
	if (!usage.calls && !usage.commands.contains(L"run") && !usage.commands.contains(L"colorshift"))
		return;
	if ((usage.commands.contains(L"colorshift") && !usage.mask) || (usage.slots && !usage.calls) ||
		(!usage.maps.empty() && !usage.calls)) {
		LogWarning("RabbitFX: incomplete resource flow, preserving original commands\n");
		return;
	}
	const auto &layout = profile->layout;
	wstring embedded;
	if (!layout.empty() && !sections.contains(layout)) {
		if (profile->embedded)
			embedded = ReadIniResource(profile->name.c_str());
		if (embedded.empty()) {
			LogWarning("RabbitFX: missing %S layout, preserving original commands\n", profile->name.c_str());
			return;
		}
	}
	std::vector<std::pair<IniLine *, wstring>> guards;
	for (auto &[id, section] : sections) {
		for (auto &line : section.kv_vec) {
			if (profile->passes.empty() || !usage.consumers.contains(line.ini_namespace))
				continue;
			auto rewritten = lower(line.raw_line);
			if (!translate_guard(rewritten, *profile, layout)) {
				LogWarning("RabbitFX: unsupported pass condition in [%S] %S, preserving original commands\n",
					id.c_str(), line.raw_line.c_str());
				return;
			}
			if (!iequals(rewritten, line.raw_line))
				guards.emplace_back(&line, std::move(rewritten));
		}
	}
	auto calls = plan_direct(sections, usage, *profile);
	LogInfo("RabbitFX: %s %S, %zu consumers, %zu direct and %zu shared texture calls, %s provider\n",
		audit ? "audit" : "native", profile->name.c_str(), usage.consumers.size(), calls.size(),
		usage.calls - calls.size(), provider ? "installed" : "virtual");
	if (audit)
		return;

	for (auto &[line, rewritten] : guards)
		line->raw_line = std::move(rewritten);
	if (usage.slots) {
		for (auto &[id, section] : sections) {
			for (auto &line : section.kv_vec) {
				if (iequals(line.ini_namespace, L"RabbitFX") || !mentions_rabbitfx(line.raw_line))
					continue;
				redirect_slots(line.first, *profile);
				redirect_slots(line.second, *profile);
				redirect_slots(line.raw_line, *profile);
			}
		}
	}

	apply_direct(sections, calls);
	if (provider) {
		std::erase_if(sections, [&](const auto &entry) {
			const auto &[id, section] = entry;
			if (!iequals(section.ini_namespace, L"RabbitFX"))
				return false;
			if (starts_with(id, command_prefix))
				return usage.commands.contains(id.substr(command_prefix.size()));
			constexpr wstring_view prefix = L"ShaderRegex\\RabbitFX\\";
			return starts_with(id, prefix) && std::ranges::none_of(profile->preserved_groups, [&](const auto &name) {
				return starts_with(wstring_view(id).substr(prefix.size()), name);
			});
		});
	}
	if (!embedded.empty())
		ParseIniExcerpt(std::move(embedded));
	ParseIniExcerpt(adapter(usage, *profile, provider.has_value(), !calls.empty()));
}
