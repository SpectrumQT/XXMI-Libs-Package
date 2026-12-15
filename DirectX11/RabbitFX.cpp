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
constexpr auto texture_settings = L"RabbitFXTextures";

struct Pass {
	wstring index, filter;
	float value = 0;
};

enum class Cleanup { All, Textures, Effects, ResetEffects };

struct Profile {
	wstring name, core, layout;
	wstring retain, alternate, condition, fallback;
	wstring bloom_target, bloom_scale;
	IniSectionMap textures, slots;
	IniSectionSet alternate_roles;
	std::map<wstring, Pass, WStringInsensitiveLess> passes;
	std::map<wstring, Cleanup, WStringInsensitiveLess> cleanup;
	IniSectionSet variables, commands, preserved_groups;
	bool post_reset = false;
	bool reviewed = false;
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

bool parse_profile(const IniSection &section, const std::optional<RabbitFXProvider> &provider, Profile &profile)
{
	if (section.kv_vec.size() != section.kv_map.size())
		return false;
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
		else if (field == L"alternate_roles") {
			std::wistringstream roles(lower(value));
			for (wstring role; roles >> role;)
				if (!profile.alternate_roles.insert(role).second)
					return false;
		} else if (field == L"condition") profile.condition = value;
		else if (field == L"fallback") profile.fallback = value;
		else if (field == L"reset" && iequals(value, L"post")) profile.post_reset = true;
		else if (field.starts_with(L"cleanup.")) {
			if (name == L"settextures" || name == L"run" || name == L"colorshift")
				return false;
			if (iequals(value, L"all")) profile.cleanup.emplace(name, Cleanup::All);
			else if (iequals(value, L"textures")) profile.cleanup.emplace(name, Cleanup::Textures);
			else if (iequals(value, L"effects")) profile.cleanup.emplace(name, Cleanup::Effects);
			else if (iequals(value, L"reset_effects")) profile.cleanup.emplace(name, Cleanup::ResetEffects);
			else return false;
		} else if (field == L"bloom_target" && value.size() == 1 && value[0] >= L'0' && value[0] <= L'7')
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
		} else if (field.starts_with(L"passthrough.")) {
			if (value == L"variable") profile.variables.insert(name);
			else if (value == L"command") profile.commands.insert(name);
			else if (value == L"shaderregex") profile.preserved_groups.insert(name);
			else return false;
		} else if (field.starts_with(L"provider.") || field.starts_with(L"lines.")) {
			wchar_t *end;
			const auto hash = wcstoull(value.c_str(), &end, 16);
			if (*end || !hash || value.size() != 16 || value.find_first_not_of(L"0123456789abcdefABCDEF") != wstring::npos)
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
	for (const auto &role : profile.alternate_roles)
		if (!roles.contains(role))
			return false;
	std::set<float> indices;
	for (auto &[name, pass] : profile.passes) {
		if (pass.index.empty() || !indices.insert(pass.value).second)
			return false;
		if (pass.filter.empty())
			pass.filter = pass.index;
	}
	return !profile.name.empty() && (profile.layout.empty() ? profile.passes.empty() && profile.fallback.empty() : starts_with(profile.layout, L"TextureLayout")) &&
		profile.alternate.empty() == profile.condition.empty() && profile.alternate.empty() == profile.alternate_roles.empty() &&
		(profile.fallback.empty() || !profile.alternate.empty()) &&
		!profile.cleanup.contains(profile.retain) && !profile.cleanup.contains(profile.alternate) &&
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
			!profile.cleanup.contains(name) &&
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
			usage.alternate |= profile.alternate_roles.contains(map->second);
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
		if (MaterialTextureRole(slot->second) < 0)
			result.append(L"(-1)");
		else
			result.append(L"ps->material_slot(").append(slot->second).append(L")");
		copied = end;
	}
	if (copied)
		text = result.append(text, copied);
}

bool rewrite_pass_comparisons(CommandListEvaluatable *node, const Profile &profile, const wstring &layout, wstring &expression, bool numeric)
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
			    (!numeric || pass->type != ParamOverrideType::VALUE || pass->val != mapping.value))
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
	return rewrite_pass_comparisons(op->rhs.get(), profile, layout, expression, numeric) &&
		(!op->lhs || rewrite_pass_comparisons(op->lhs.get(), profile, layout, expression, numeric));
}

bool translate_guard(wstring &line, const Profile &profile, const wstring &layout, bool numeric)
{
	const size_t start = line.starts_with(L"if ") ? 3 : line.starts_with(L"elif ") ? 5 : line.starts_with(L"else if ") ? 8 : 0;
	if (start && line.contains(L"ps")) {
		auto expression = line.substr(start);
		auto tree = CommandListExpression::parse_unbound(expression);
		if (!tree || !rewrite_pass_comparisons(tree.get(), profile, layout, expression, numeric))
			return false;
		line.replace(start, wstring::npos, expression);
	}
	return std::ranges::none_of(profile.passes, [&](const auto &pass) {
		return line.contains(wstring(variable_prefix) + pass.first);
	});
}

// Walk the reverse call graph so aliases and cycles don't require repeated scans.
std::unordered_set<const IniLine *> rabbitfx_calls(const IniSections &sections, const Usage &usage)
{
	struct Caller {
		const wstring *section;
		const IniLine *line;
	};
	std::unordered_multimap<wstring, Caller, WStringInsensitiveHash, WStringInsensitiveEquality> callers;
	for (const auto &[id, section] : sections) {
		if (iequals(section.ini_namespace, L"RabbitFX"))
			continue;
		for (const auto &line : section.kv_vec) {
			if (!iequals(line.first, L"run") && !iequals(line.first, L"pre run") && !iequals(line.first, L"post run"))
				continue;
			if (!starts_with(line.second, L"CommandList"))
				continue;
			wstring local;
			if (!get_namespaced_section_name_lower(&line.second, &line.ini_namespace, &local) || !sections.contains(local))
				local = line.second;
			callers.emplace(std::move(local), Caller{&id, &line});
		}
	}
	std::unordered_set<const IniLine *> calls;
	IniSectionSet visited;
	std::vector<wstring> work;
	for (const auto &name : usage.commands)
		work.push_back(wstring(command_prefix) + name);
	while (!work.empty()) {
		auto id = std::move(work.back());
		work.pop_back();
		if (!visited.insert(id).second)
			continue;
		const auto [first, last] = callers.equal_range(id);
		for (auto it = first; it != last; ++it) {
			calls.insert(it->second.line);
			work.push_back(*it->second.section);
		}
	}
	return calls;
}

bool plan_guards(IniSections &sections, const Profile &profile, const Usage &usage,
		std::vector<std::pair<IniLine *, wstring>> &guards)
{
	if (profile.passes.empty())
		return true;
	const auto calls = rabbitfx_calls(sections, usage);
	for (auto &[id, section] : sections) {
		if (iequals(section.ini_namespace, L"RabbitFX") || starts_with(id, texture_settings))
			continue;
		// A guard controls the rest of its if/elif/else chain, including nested calls.
		std::vector<bool> controlled;
		auto &lines = section.kv_vec;
		for (size_t i = lines.size(); i-- > 0;) {
			auto &line = lines[i];
			const auto &raw = line.raw_line;
			if (iequals(raw, L"endif")) {
				controlled.push_back(false);
				continue;
			}
			const bool first = starts_with(raw, L"if ");
			const bool guard = first || starts_with(raw, L"elif ") || starts_with(raw, L"else if ");
			bool numeric = false;
			if (!controlled.empty()) {
				if (calls.contains(&line))
					controlled.back() = true;
				if (guard)
					numeric = controlled.back();
				if (first) {
					controlled.pop_back();
					if (numeric && !controlled.empty())
						controlled.back() = true;
					// A pass check can also undo the immediately preceding binding.
					if (i && calls.contains(&lines[i - 1]) && i + 1 < lines.size() &&
					    iequals(lines[i + 1].first, L"material_textures") && iequals(lines[i + 1].second, L"null"))
						numeric = true;
				}
			}
			if (!numeric && (!usage.consumers.contains(line.ini_namespace) || !mentions_rabbitfx(raw)))
				continue;
			auto rewritten = lower(raw);
			if (!translate_guard(rewritten, profile, profile.layout, numeric)) {
				LogWarning("RabbitFX: unsupported pass condition in [%S] %S, preserving original commands\n",
					id.c_str(), raw.c_str());
				return false;
			}
			if (!iequals(rewritten, raw))
				guards.emplace_back(&line, std::move(rewritten));
		}
	}
	return true;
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

void apply_direct(std::vector<DirectCall> &calls)
{
	for (auto &batch : std::views::reverse(calls)) {
		auto &lines = batch.section->kv_vec;
		replace_line(lines[batch.end], L"material_textures", batch.name);
		lines.erase(lines.begin() + batch.first, lines.begin() + batch.end);
	}
}

void declare_resources(const Usage &usage, const Profile &profile)
{
	std::wostringstream out;
	out << L"namespace = RabbitFX\n";
	out << L"[Constants]\nglobal $h = 0\nglobal $s = 0\nglobal $v = 0\nglobal $brightness = 1\n"
		L"global $interpolate = 1\nglobal $blendmode = 0\n";
	for (const auto &[name, pass] : profile.passes)
		out << L"global $" << name << L" = " << pass.index << L"\n";
	if (usage.glow)
		out << L"[ResourceGlowMap]\n";
	if (usage.mask)
		out << L"[ResourceFXMap]\n";
	for (const auto &[name, role] : usage.maps)
		out << L"[Resource" << name << L"]\n";
	ParseIniExcerpt(out.str());
}

void texture_adapter(std::wostringstream &out, const Usage &usage, const Profile &profile,
		const wstring &suffix, bool local_layout)
{
	const auto textures = L"MaterialTextures" + suffix;
	const auto alternate = L"MaterialAlternate" + suffix;
	const bool fallback = usage.alternate && !local_layout && !profile.fallback.empty();
	if (!usage.maps.empty()) {
		out << L"[" << textures << L"]\n";
		if (!local_layout && !profile.layout.empty())
			out << L"layout = " << profile.layout << L"\n";
		for (const auto &[name, role] : usage.maps)
			out << role << L" = Resource" << name << L" optional\n";
	}
	if (fallback || (usage.alternate && usage.commands.contains(profile.alternate))) {
		out << L"[" << alternate << L"]\ncondition = " << profile.condition << L"\n";
		for (const auto &[name, role] : usage.maps)
			if (profile.alternate_roles.contains(role))
				out << role << L" = Resource" << name << L" optional\n";
	}
	for (const auto &name : usage.commands) {
		if (name != L"settextures" && name != profile.retain && name != profile.alternate)
			continue;
		out << L"[CommandList" << name << suffix << L"]\n";
		if (usage.maps.empty() || (name == profile.alternate && !usage.alternate))
			out << L"material_textures = null\n";
		else if (name == profile.alternate)
			out << L"material_textures = " << alternate << L"\n";
		else if (fallback && name == L"settextures")
			out << L"if (" << profile.fallback << L") && ps->material_pass(" << profile.layout << L") == 0 && (" << profile.condition
				<< L")\nmaterial_textures = " << alternate << L"\nelse\nmaterial_textures = " << textures << L"\nendif\n";
		else
			out << L"material_textures = " << textures << L"\n";
		if (name == L"settextures")
			for (const auto &[map, role] : usage.maps)
				out << L"Resource" << map << L" = null\n";
	}
}

IniSections adapter(const Usage &usage, const Profile &profile, bool direct)
{
	const auto &layout = profile.layout;
	std::wostringstream out;
	out << L"namespace = RabbitFX\n";
	const auto &commands = usage.commands;
	if (usage.calls && !direct)
		texture_adapter(out, usage, profile, {}, false);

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
	for (const auto &[name, action] : profile.cleanup) {
		if (!commands.contains(name))
			continue;
		out << L"[CommandList" << name << L"]\n";
		if (usage.calls && (action == Cleanup::All || action == Cleanup::Textures))
			out << L"material_textures = null\n";
		if (action == Cleanup::Textures)
			continue;
		if (action == Cleanup::ResetEffects)
			out << L"$h = 0\n$s = 0\n$v = 0\n$brightness = 1\n$interpolate = 1\n";
		if (run)
			out << L"material_effects = null\n";
		if (color)
			out << L"material_color = null\n";
	}
	return ParseIniDefinitions(out.str());
}

IniSections take_materials(IniSections &commands)
{
	IniSections definitions;
	for (auto it = commands.lower_bound(L"Material"); it != commands.end() && starts_with(it->first, L"Material");)
		definitions.insert(commands.extract(it++));
	return definitions;
}

// Keep provider resources and cleanup in RabbitFX. Slot expressions and layouts
// retain the namespace of the INI that calls SetTextures.
void specialize_textures(IniSections &sections, const Usage &usage, const Profile &profile,
		const IniSections &definitions, IniSections &commands, std::vector<DirectCall> &calls)
{
	std::map<wstring, wstring, WStringInsensitiveLess> suffixes;
	for (auto it = sections.lower_bound(texture_settings); it != sections.end() && starts_with(it->first, texture_settings); ++it) {
		const auto &[id, settings] = *it;
		const auto &ns = settings.ini_namespace;
		if (!iequals(id, wstring(texture_settings) + L"\\" + ns + L"\\") || !usage.consumers.contains(ns)) {
			LogWarning("RabbitFX: [%S] requires [RabbitFXTextures] in a calling namespace\n", id.c_str());
			continue;
		}
		const auto suffix = L"XXMILocal" + std::to_wstring(suffixes.size());
		const bool local_layout = settings.kv_map.contains(L"layout");
		IniSections variants, helpers;
		if (calls.empty()) {
			std::wostringstream out;
			out << L"namespace = RabbitFX\n";
			texture_adapter(out, usage, profile, suffix, local_layout);
			helpers = ParseIniDefinitions(out.str());
			variants = take_materials(helpers);
		} else {
			for (const auto &call : calls) {
				if (!iequals(ns, call.section->kv_vec[call.end].ini_namespace))
					continue;
				wstring name;
				get_namespaced_section_name_lower(&call.name, &ns, &name);
				auto &variant = variants.emplace(name + suffix, definitions.at(name)).first->second;
				if (local_layout)
					std::erase_if(variant.kv_vec, [](const IniLine &field) { return iequals(field.first, L"layout"); });
			}
		}
		bool valid = !variants.empty() && !settings.kv_vec.empty() && settings.kv_vec.size() == settings.kv_map.size();
		for (auto line : settings.kv_vec) {
			const auto key = lower(line.first);
			const bool layout = key == L"layout";
			if (!layout) {
				if (!key.ends_with(L"_slot") || std::ranges::none_of(profile.textures, [&](const auto &map) {
					return map.second == wstring_view(key).substr(0, key.size() - 5);
				})) {
					valid = false;
					break;
				}
				if (mentions_rabbitfx(line.second)) {
					Usage references;
					if (!inspect(line, profile, profile.reviewed, references) || !references.consumers.empty()) {
						valid = false;
						break;
					}
					if (references.slots)
						redirect_slots(line.second, profile);
				}
			}
			// The explicit alternate helper keeps its own condition and automatic selectors.
			for (auto &[name, variant] : variants)
				if (!layout || !variant.kv_map.contains(L"condition"))
					variant.kv_vec.push_back(line);
		}
		if (!valid || std::ranges::any_of(helpers, [&](const auto &entry) { return sections.contains(entry.first); }) ||
		    !RegisterMaterialBatch(variants)) {
			LogWarning("RabbitFX: invalid [%S], using the profile defaults for this namespace\n", id.c_str());
			continue;
		}
		commands.merge(helpers);
		suffixes.emplace(ns, suffix);
		LogInfo("RabbitFX: local texture settings for %S\n", ns.c_str());
	}
	if (suffixes.empty())
		return;
	for (auto &call : calls) {
		auto found = suffixes.find(call.section->kv_vec[call.end].ini_namespace);
		if (found != suffixes.end())
			call.name += found->second;
	}
	if (!calls.empty())
		return;
	for (auto &[id, section] : sections) {
		for (auto &line : section.kv_vec) {
			if (!starts_with(line.second, command_prefix) ||
			    (!iequals(line.first, L"run") && !iequals(line.first, L"pre run") && !iequals(line.first, L"post run")))
				continue;
			auto found = suffixes.find(line.ini_namespace);
			if (found != suffixes.end() && commands.contains(line.second + found->second))
				replace_line(line, line.first, line.second + found->second);
		}
	}
}

void apply_rabbitfx(IniSections &sections, const Profile &profile, const Usage &usage, bool installed)
{
	const auto &layout = profile.layout;
	if (!layout.empty() && !FindTextureLayout(lower(layout), nullptr)) {
		LogWarning("RabbitFX: invalid layout, preserving original commands\n");
		return;
	}
	std::vector<std::pair<IniLine *, wstring>> guards;
	if (!plan_guards(sections, profile, usage, guards))
		return;
	if (usage.alternate && !profile.fallback.empty() && usage.commands.contains(L"settextures")) {
		CommandListScope scope;
		scope.emplace_front();
		CommandListExpression condition;
		const wstring ns = L"RabbitFX";
		const auto fallback = lower(profile.fallback);
		if (!condition.parse(&fallback, &ns, &scope)) {
			LogWarning("RabbitFX: invalid fallback condition, preserving original commands\n");
			return;
		}
	}
	auto calls = plan_direct(sections, usage, profile);
	auto commands = adapter(usage, profile, !calls.empty());
	auto definitions = take_materials(commands);
	for (auto &batch : calls) {
		wstring qualified;
		get_namespaced_section_name_lower(&batch.name, &batch.material.ini_namespace, &qualified);
		definitions.emplace(qualified, std::move(batch.material));
	}
	if (!RegisterMaterialBatch(definitions)) {
		LogWarning("RabbitFX: invalid material for %S. Check the texture policy, layouts and resource declarations. Preserving original commands.\n",
			profile.name.c_str());
		return;
	}
	LogInfo("RabbitFX: native %S, %zu consumers, %zu direct and %zu shared texture calls, %s provider\n",
		profile.name.c_str(), usage.consumers.size(), calls.size(), usage.calls - calls.size(), installed ? "installed" : "virtual");

	for (auto &[line, rewritten] : guards)
		line->raw_line = std::move(rewritten);
	if (usage.slots) {
		for (auto &[id, section] : sections) {
			if (starts_with(id, texture_settings))
				continue;
			for (auto &line : section.kv_vec) {
				if (iequals(line.ini_namespace, L"RabbitFX") || !mentions_rabbitfx(line.raw_line))
					continue;
				redirect_slots(line.first, profile);
				redirect_slots(line.second, profile);
				redirect_slots(line.raw_line, profile);
			}
		}
	}

	specialize_textures(sections, usage, profile, definitions, commands, calls);
	apply_direct(calls);
	if (installed) {
		std::erase_if(sections, [&](const auto &entry) {
			const auto &[id, section] = entry;
			if (!iequals(section.ini_namespace, L"RabbitFX"))
				return false;
			if (starts_with(id, command_prefix))
				return commands.contains(id);
			constexpr wstring_view prefix = L"ShaderRegex\\RabbitFX\\";
			return starts_with(id, prefix) && std::ranges::none_of(profile.preserved_groups, [&](const auto &name) {
				return starts_with(wstring_view(id).substr(prefix.size()), name);
			});
		});
	}
	for (const auto &[id, section] : commands)
		explicitCommandListSections.try_emplace(lower(id));
	sections.merge(commands);
}
}

std::function<void()> PrepareRabbitFX(IniSections &sections, std::optional<RabbitFXProvider> provider)
{
	wchar_t mode[32];
	GetIniString(L"Rendering", L"rabbitfx_compatibility", L"auto", mode, std::size(mode));
	if (iequals(mode, L"off"))
		return {};
	const bool audit = iequals(mode, L"audit");
	if (!audit && !iequals(mode, L"auto")) {
		LogWarningW(L"Unknown rabbitfx_compatibility setting: %ls\n", mode);
		return {};
	}
	const auto first = sections.lower_bound(L"RabbitFXProfile");
	const auto &rendering = sections[L"Rendering"].kv_map;
	const auto selection = rendering.find(L"material_profile");
	const bool automatic = selection == rendering.end() || iequals(selection->second, L"auto");
	IniSectionSet namespaces;
	if (automatic && first != sections.end() && starts_with(first->first, L"RabbitFXProfile")) {
		for (const auto &[id, section] : sections)
			if (!section.ini_namespace.empty())
				namespaces.insert(section.ini_namespace);
	}
	std::optional<Profile> profile;
	for (auto it = first; it != sections.end() && starts_with(it->first, L"RabbitFXProfile"); ++it) {
		Profile candidate;
		if (!parse_profile(it->second, provider, candidate)) {
			LogWarningW(L"RabbitFX: invalid profile [%ls], preserving original commands\n", it->first.c_str());
			return {};
		}
		if (automatic ? !candidate.reviewed && !namespaces.contains(candidate.core) : !iequals(candidate.name, selection->second))
			continue;
		if (profile) {
			LogWarning("RabbitFX: conflicting profiles %S and %S, preserving original commands\n",
				profile->name.c_str(), candidate.name.c_str());
			return {};
		}
		profile = std::move(candidate);
	}
	if (provider && profile && !profile->reviewed) {
		LogWarning("RabbitFX: unrecognized or multiple providers (file %016llx, lines %016llx), preserving original commands\n",
			provider->file, provider->lines);
		return {};
	}
	Usage usage;
	for (auto &[id, section] : sections) {
		if (iequals(section.ini_namespace, L"RabbitFX") || starts_with(id, texture_settings))
			continue;
		for (const auto &line : section.kv_vec) {
			if (!mentions_rabbitfx(line.raw_line) || iequals(line.ini_namespace, L"RabbitFX"))
				continue;
			if (!profile) {
				LogWarning("RabbitFX: no matching material profile for [%S]. Check material_profile and install the matching NativeMaterials ZIP under Mods. Preserving original commands.\n", id.c_str());
				return {};
			}
			if (!inspect(line, *profile, provider.has_value(), usage)) {
				LogWarning("RabbitFX: unsupported reference in [%S] %S, preserving original commands\n",
					id.c_str(), line.raw_line.c_str());
				return {};
			}
		}
	}
	if (!usage.calls && !usage.commands.contains(L"run") && !usage.commands.contains(L"colorshift"))
		return {};
	if ((usage.commands.contains(L"colorshift") && !usage.mask) || (usage.slots && !usage.calls) ||
		(!usage.maps.empty() && !usage.calls)) {
		LogWarning("RabbitFX: incomplete resource flow, preserving original commands\n");
		return {};
	}
	const auto &layout = profile->layout;
	if (!layout.empty() && !sections.contains(layout)) {
		LogWarning("RabbitFX: missing [%S] for profile %S, preserving original commands\n",
			layout.c_str(), profile->name.c_str());
		return {};
	}
	if (!sections.contains(L"TexturePolicy") && ((!usage.maps.empty() && layout.empty()) ||
	    (usage.alternate && (!profile->fallback.empty() || usage.commands.contains(profile->alternate))))) {
		LogWarning("RabbitFX: %S needs [TexturePolicy] for automatic slots. Install TexturePolicy.ini from the same release.\n",
			profile->name.c_str());
		return {};
	}
	if (audit) {
		std::vector<std::pair<IniLine *, wstring>> guards;
		if (!plan_guards(sections, *profile, usage, guards))
			return {};
		LogInfo("RabbitFX: audit %S, %zu consumers, %s provider\n", profile->name.c_str(), usage.consumers.size(),
			provider ? "installed" : "virtual");
		return {};
	}
	if (!provider)
		declare_resources(usage, *profile);
	return [&sections, profile = std::move(*profile), usage = std::move(usage), installed = provider.has_value()] {
		apply_rabbitfx(sections, profile, usage, installed);
	};
}
