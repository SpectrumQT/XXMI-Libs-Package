#include "IniSections.h"
#include "Globals.h"
#include "log.h"

#include <algorithm>
#include <bitset>
#include <ranges>
#include <sstream>

namespace {
using std::wstring_view;
constexpr WStringInsensitiveEquality iequals;
constexpr wstring_view resource_prefix = L"resource\\rabbitfx\\";
constexpr wstring_view command_prefix = L"commandlist\\rabbitfx\\";
constexpr wstring_view variable_prefix = L"$\\rabbitfx\\";

struct Profile {
	const wchar_t *name;
	const wchar_t *core;
	const wchar_t *pass;
	const wchar_t *index;
};

constexpr Profile zzmi{L"ZZMI", L"ZZMIv1", L"rabbitfxfilter", L"172187.1"};
constexpr Profile wwmi{L"WWMI", L"WWMIv1", L"rabbitfxid", L"1718.1"};
constexpr Profile efmi{L"EFMI", L"EFMIv1", L"rabbitfxmain", L"1718.1"};
constexpr Profile generic{L"generic", L"", L"", L""};

// Only retire shader groups from reviewed providers. A fork may use the
// same entry points while performing unrelated work in its command lists.
const Profile *known_provider(uint64_t hash)
{
	switch (hash) {
	case 0x5dc3924407a002dd: // 7.10
	case 0x7c0c5b44c7f8e1fb: // 7.9
		return &zzmi;
	case 0x07353a0986f9d412: // 8.5
	case 0x6f81fb9dc979246f: // DX11 + DX12
		return &wwmi;
	case 0x691492a36bed4448: // 2.8
	case 0x7f945eb43ccf1768: // 2.8 + Vulkan
		return &efmi;
	default:
		return nullptr;
	}
}

struct Texture {
	const wchar_t *name;
	const wchar_t *role;
	const Profile *profile = nullptr;
};

constexpr Texture textures[] = {
	{L"diffuse", L"diffuse"}, {L"normalmap", L"normal"}, {L"lightmap", L"lightmap"},
	{L"materialmap", L"material_map"}, {L"charfxmap0", L"char_fx0", &zzmi},
	{L"charfxmap1", L"char_fx1", &zzmi}, {L"cutoutmap", L"cutout_map", &wwmi},
	{L"specialmap", L"special", &wwmi}, {L"rainmap", L"rain", &efmi},
	{L"discardmap", L"discard_map", &efmi}
};

const Texture *texture(wstring_view name)
{
	for (const auto &entry : textures)
		if (name == entry.name)
			return &entry;
	return nullptr;
}

struct Usage {
	std::bitset<std::size(textures)> maps;
	IniSectionSet commands;
	IniSectionSet consumers;
	bool glow = false;
	bool mask = false;
	bool blend = false;
	bool slots = false;
	bool direct = true;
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
	return iswalnum(c) || c == L'_' || c == L'\\';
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
		if (name == L"addexception" && installed && &profile == &zzmi)
			return true;
		if (name != L"settextures" && name != L"run" && name != L"colorshift" &&
			name != L"clear" && name != L"cleartsr" && name != L"clean" && name != L"cleantextures" &&
			!(name == L"settexturesdx12" && &profile == &wwmi) &&
			!(name == L"settexturesvulkan" && &profile == &efmi))
			return false;
		if (name.starts_with(L"settextures")) {
			++usage.calls;
			usage.direct &= key == L"run" && name != L"settexturesvulkan";
		}
		usage.commands.insert(name);
		usage.consumers.insert(line.ini_namespace);
		return true;
	}
	if (lhs.starts_with(resource_prefix)) {
		const auto name = lhs.substr(resource_prefix.size());
		if (const auto *map = texture(name)) {
			if ((map->profile && map->profile != &profile) ||
				(name == L"materialmap" && &profile != &wwmi && &profile != &zzmi))
				return false;
			usage.maps.set(map - textures);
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
		while (end < raw.size() && identifier(raw[end]))
			++end;
		const wstring_view name(raw.data() + pos, end - pos);
		pos = end;
		if (name == L"h" || name == L"s" || name == L"v" || name == L"brightness" || name == L"interpolate")
			continue;
		if (name == L"blendmode" && (!installed || &profile == &zzmi)) {
			usage.blend = true;
			continue;
		}
		if (name == L"vk_diffuse" || name == L"vk_lightmap" || name == L"vk_normalmap") {
			if (lhs.starts_with(variable_prefix))
				return false;
			usage.slots = true;
			continue;
		}
		if ((&profile != &generic && name == profile.pass) || (&profile == &efmi && name == L"rabbitfxshadow")) {
			usage.consumers.insert(line.ini_namespace);
			continue;
		}
		if (installed && (name == L"censor" || (&profile == &wwmi && (name == L"menu" || name == L"motorbike"))))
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

void redirect_slots(wstring &text)
{
	const auto original = lower(text);
	size_t pos = 0, copied = 0;
	wstring result;
	while ((pos = original.find(variable_prefix, pos)) != original.npos) {
		const auto start = pos;
		pos += variable_prefix.size();
		size_t end = pos;
		while (end < original.size() && identifier(original[end]))
			++end;
		const wstring_view name(original.data() + pos, end - pos);
		pos = end;
		if (!name.starts_with(L"vk_"))
			continue;
		result.append(text, copied, start - copied);
		result.append(L"ps->material_slot(").append(name == L"vk_normalmap" ? L"normal" : name.substr(3)).append(L")");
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
		const wchar_t *index = nullptr;
		if (pass->token == wstring(variable_prefix) + profile.pass ||
			(pass->type == ParamOverrideType::VALUE && pass->val == wcstof(profile.index, nullptr)))
			index = &profile == &zzmi ? L"1" : profile.index;
		else if (&profile == &efmi && (pass->token == L"$\\rabbitfx\\rabbitfxshadow" || pass->val == 1718.2f))
			index = L"1718.2";
		if (index) {
			if (op->token != L"==" && op->token != L"!=")
				return false;
			const auto query = L"ps->material_pass(" + layout + L")";
			for (auto *operand : {right, left})
				expression.replace(operand->token_pos, operand->token.size(), operand == shader ? query : index);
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
	if (start) {
		auto expression = line.substr(start);
		auto tree = CommandListExpression::parse_unbound(expression);
		if (!tree || !rewrite_pass_comparisons(tree.get(), profile, layout, expression))
			return false;
		line.replace(start, wstring::npos, expression);
	}
	return !line.contains(L"$\\rabbitfx\\rabbitfx");
}

std::wstring read_profile(const Profile &profile)
{
	auto data = FindResourceW(migoto_handle, profile.name, RT_RCDATA);
	if (!data)
		return {};
	const auto *bytes = static_cast<const char *>(LockResource(LoadResource(migoto_handle, data)));
	if (!bytes)
		return {};
	auto text = utf8_to_wstring(bytes, bytes + SizeofResource(migoto_handle, data));
	std::erase(text, L'\r');
	return text;
}

struct DirectCall {
	IniSection *section;
	size_t first, end;
	wstring name;
	IniSection material;
};

std::vector<DirectCall> plan_direct(IniSections &sections, const Usage &usage, const wstring &layout)
{
	std::vector<DirectCall> calls;
	if (!usage.direct || !usage.calls)
		return calls;

	// Resource selections survive calls across sections. Elide them only if
	// every write is consumed immediately and no call can read another batch.
	size_t consumed = 0;
	for (auto &[id, section] : sections) {
		auto &lines = section.kv_vec;
		for (size_t i = 0; i < lines.size(); ++i) {
			const auto &call = lines[i];
			if (!iequals(call.first, L"run") || iequals(call.ini_namespace, L"RabbitFX") ||
				(!iequals(call.second, L"commandlist\\rabbitfx\\settextures") &&
				 !iequals(call.second, L"commandlist\\rabbitfx\\settexturesdx12")))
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
				const auto *map = texture(lower(line.first.substr(resource_prefix.size())));
				if (!map)
					break;
				if (!seen.insert(map->role).second)
					return {};
				auto source = line.second.substr(4);
				wstring local;
				if (!sections.contains(source) && (!get_namespaced_section_name_lower(&source, &line.ini_namespace, &local) || !sections.contains(local)))
					return {};
				auto &field = batch.material.kv_vec.emplace_back(line);
				replace_line(field, map->role, source + L" optional");
				--batch.first;
			}
			// DX12 retains the selection. Every batch must overwrite all inputs
			// before a previous selection can be elided.
			if (batch.first == i || (usage.commands.contains(L"settexturesdx12") && seen.size() != usage.maps.count()))
				return {};
			if (!layout.empty()) {
				auto &field = batch.material.kv_vec.emplace_back(call);
				replace_line(field, L"layout", layout);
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

wstring adapter(const Usage &usage, const Profile &profile, bool installed, bool direct, const wstring &layout)
{
	std::wostringstream out;
	out << L"namespace = RabbitFX\n";
	if (!installed) {
		out << L"[Constants]\nglobal $h = 0\nglobal $s = 0\nglobal $v = 0\nglobal $brightness = 1\n"
			L"global $interpolate = 1\nglobal $blendmode = 0\n";
		if (!layout.empty())
			out << L"global $" << profile.pass << L" = " << profile.index << L"\n";
		if (&profile == &efmi)
			out << L"global $rabbitfxshadow = 1718.2\n";
		if (usage.glow)
			out << L"[ResourceGlowMap]\n";
		if (usage.mask)
			out << L"[ResourceFXMap]\n";
		for (size_t i = 0; i < std::size(textures); ++i)
			if (!direct && usage.maps[i])
				out << L"[Resource" << textures[i].name << L"]\n";
	}

	const auto &commands = usage.commands;
	if (usage.calls && !direct) {
		const bool vulkan = &profile == &efmi && (usage.maps[0] || usage.maps[1] || usage.maps[2]);
		if (usage.maps.any()) {
			out << L"[MaterialTextures]\n";
			if (!layout.empty())
				out << L"layout = " << layout << L"\n";
			for (size_t i = 0; i < std::size(textures); ++i)
				if (usage.maps[i])
					out << textures[i].role << L" = Resource" << textures[i].name << L" optional\n";
		}
		if (vulkan) {
			out << L"[MaterialVulkan]\ncondition = ps->srv_set(ps->srv_sampled(0)) == 1\n";
			for (size_t i = 0; i < 3; ++i)
				if (usage.maps[i])
					out << textures[i].role << L" = Resource" << textures[i].name << L" optional\n";
		}
		for (auto name : { L"settextures", L"settexturesdx12", L"settexturesvulkan" }) {
			if (!commands.contains(name))
				continue;
			out << L"[CommandList" << name << L"]\n";
			if (!usage.maps.any())
				out << L"material_textures = null\n";
			else if (vulkan && iequals(name, L"settexturesvulkan"))
				out << L"material_textures = MaterialVulkan\n";
			else if (vulkan)
				out << L"if ps->srv_sampled(0) >= 0 && ps->srv_set(ps->srv_sampled(0)) == 1\n"
					L"material_textures = MaterialVulkan\nelse\nmaterial_textures = MaterialTextures\nendif\n";
			else
				out << L"material_textures = MaterialTextures\n";
			if (iequals(name, L"settextures"))
				for (size_t i = 0; i < std::size(textures); ++i)
					if (usage.maps[i])
						out << L"Resource" << textures[i].name << L" = null\n";
		}
	}

	const bool run = commands.contains(L"run");
	const bool color = commands.contains(L"colorshift");
	const wstring gate = layout.empty() ? L"" : L"layout = " + layout + L"\n";
	const auto hsv = L"hue = $h\nsaturation = $s\nvalue = $v\ninterpolate = $interpolate\n";
	if (run && usage.glow) {
		const wstring emission = wstring(L"emission = ResourceGlowMap\nbrightness = $brightness\n") +
			(&profile == &zzmi ? L"bloom_target = 1\n" : L"") +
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
		if (&profile == &wwmi)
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
		const bool wwmi_clear = &profile == &wwmi && iequals(name, L"clear");
		if (usage.calls && !wwmi_clear && !iequals(name, L"clean"))
			out << L"material_textures = null\n";
		if (textures_only)
			continue;
		if (wwmi_clear)
			out << L"$h = 0\n$s = 0\n$v = 0\n$brightness = 1\n$interpolate = 1\n";
		if (run)
			out << L"material_effects = null\n";
		if (color)
			out << L"material_color = null\n";
	}
	return out.str();
}
}

void ConfigureRabbitFX(IniSections &sections, std::optional<uint64_t> provider)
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
	const auto *profile = provider ? known_provider(*provider) : nullptr;
	if (provider && !profile) {
		LogWarning("RabbitFX: unrecognized or multiple providers, preserving original commands\n");
		return;
	}
	GetIniString(L"Rendering", L"material_profile", L"auto", requested, std::size(requested));
	if (!iequals(requested, L"auto")) {
		const Profile *selected = nullptr;
		for (auto *candidate : { &zzmi, &wwmi, &efmi, &generic })
			if (iequals(candidate->name, requested))
				selected = candidate;
		if (!selected || (profile && profile != selected)) {
			LogWarningW(L"Unknown or incompatible material profile: %ls\n", requested);
			return;
		}
		profile = selected;
	} else {
		for (const auto &[id, section] : sections) {
			for (auto *candidate : { &zzmi, &wwmi, &efmi }) {
				if (!iequals(section.ini_namespace, candidate->core))
					continue;
				if (profile && profile != candidate) {
					LogWarning("RabbitFX: conflicting Core and provider profiles, preserving original commands\n");
					return;
				}
				profile = candidate;
			}
		}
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
		(usage.maps.any() && !usage.calls)) {
		LogWarning("RabbitFX: incomplete resource flow, preserving original commands\n");
		return;
	}
	wstring layout, embedded;
	if (profile != &generic) {
		layout = wstring(L"TextureLayout\\") + profile->name + L"_Materials\\Character";
		if (!sections.contains(layout)) {
			embedded = read_profile(*profile);
			if (embedded.empty()) {
				LogWarning("RabbitFX: missing embedded %S layout, preserving original commands\n", profile->name);
				return;
			}
		}
	}
	// EFMI can select a different layout at draw time by descriptor set.
	if (profile == &efmi)
		usage.direct = false;
	std::vector<std::pair<IniLine *, wstring>> guards;
	for (auto &[id, section] : sections) {
		for (auto &line : section.kv_vec) {
			if (!usage.consumers.contains(line.ini_namespace))
				continue;
			const bool numeric = line.raw_line.contains(profile->index) || (profile == &efmi && line.raw_line.contains(L"1718.2"));
			if (layout.empty() || (!numeric && !mentions_rabbitfx(line.raw_line)))
				continue;
			auto rewritten = lower(line.raw_line);
			if (!numeric && !rewritten.contains(L"$\\rabbitfx\\rabbitfx"))
				continue;
			if (!translate_guard(rewritten, *profile, layout)) {
				LogWarning("RabbitFX: unsupported pass condition in [%S] %S, preserving original commands\n",
					id.c_str(), line.raw_line.c_str());
				return;
			}
			if (!iequals(rewritten, line.raw_line))
				guards.emplace_back(&line, std::move(rewritten));
		}
	}
	auto calls = plan_direct(sections, usage, layout);
	LogInfo("RabbitFX: %s %S, %zu consumers, %zu direct and %zu shared texture calls, %s provider\n",
		audit ? "audit" : "native", profile->name, usage.consumers.size(), calls.size(),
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
				redirect_slots(line.first);
				redirect_slots(line.second);
				redirect_slots(line.raw_line);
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
			return starts_with(id, L"ShaderRegex\\RabbitFX\\") && !starts_with(id, L"ShaderRegex\\RabbitFX\\SoundTattooCensorFilter") &&
				!starts_with(id, L"ShaderRegex\\RabbitFX\\CensorFilter");
		});
	}
	if (!embedded.empty())
		ParseIniExcerpt(std::move(embedded));
	ParseIniExcerpt(adapter(usage, *profile, provider.has_value(), !calls.empty(), layout));
}
