#include "../IniSections.h"
#include "../Globals.h"
#include "Runtime.h"
#include "Host.h"
#include "../../ShaderFingerprint/Fnv.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>

namespace WebUI {
std::vector<Panel> panels;
static bool enabled;
unsigned idle_seconds;
static IniSectionSet owners, ambiguous, invalid;

void BeginConfig(bool active, int idle)
{
	Reset();
	Shutdown();
	idle_seconds = std::clamp(idle, 0, 300);
	enabled = active;
	panels.clear();
	owners.clear();
	ambiguous.clear();
	invalid.clear();
}

void NoteOwner(const wstring &ini_namespace, const wstring &path)
{
	if (enabled && !ini_namespace.empty() && !path.empty() && !owners.insert(ini_namespace).second)
		ambiguous.insert(ini_namespace);
}

void InvalidateDeclaration(const wstring &name)
{
	if (enabled)
		invalid.insert(name);
}

static bool numbers(const wstring &input, std::vector<double> &out)
{
	// Match the decimal syntax regardless of the game's current locale.
	if (input.find_first_not_of(L"0123456789.,-+eE \t") != wstring::npos)
		return false;
	std::string bytes = to_utf8(input);
	const char *p = bytes.data(), *end = p + bytes.size();
	do {
		while (p != end && (*p == ' ' || *p == '\t')) ++p;
		double value;
		auto [next, ec] = std::from_chars(p, end, value);
		if (ec != std::errc{} || !std::isfinite(value) || out.size() == 256)
			return false;
		out.push_back(value);
		p = next;
		while (p != end && (*p == ' ' || *p == '\t')) ++p;
		if (p == end)
			return true;
	} while (*p++ == ',');
	return false;
}

static bool domain(const wstring &input, bool range, Domain &d)
{
	std::vector<double> v;
	if (!numbers(input, v))
		return false;
	if (!range) {
		if (v.size() < 2)
			return false;
		for (double n : v) {
			if (n != std::trunc(n) || std::abs(n) > 16777216 || std::ranges::find(d.choices, int(n)) != d.choices.end())
				return false;
			d.choices.push_back(int(n));
		}
		return true;
	}
	if (v.size() != 3 || v[0] >= v[1] || v[2] <= 0 || !std::isfinite(float(v[0])) || !std::isfinite(float(v[1])))
		return false;
	double count = (v[1] - v[0]) / v[2];
	if (!(count >= 0.999999999 && count <= 1000000.000000001) || std::abs(count - std::round(count)) > 1e-9)
		return false;
	d.minimum = v[0];
	d.step = v[2];
	d.ticks = int(std::round(count));
	float previous = -std::numeric_limits<float>::infinity();
	for (int tick = 0; tick <= d.ticks; ++tick) {
		float value = d.value(tick);
		if (value <= previous || d.nearest_tick(value) != tick)
			return false;
		previous = value;
	}
	return previous == float(v[1]);
}

static bool geometry(const wstring &input, int &x, int &y, int minimum)
{
	std::vector<double> v;
	if (!numbers(input, v) || v.size() != 2)
		return false;
	for (double n : v)
		if (n < minimum || n > 32768 || n != std::trunc(n))
			return false;
	x = int(v[0]);
	y = int(v[1]);
	return true;
}

static CommandListVariable *resolve_variable(wstring name, const wstring &ns)
{
	std::ranges::transform(name, name.begin(), [](wchar_t c) { return ascii_tolower(c); });
	if (!valid_variable_name(name))
		return nullptr;
	auto it = command_list_globals.find(get_namespaced_var_name_lower(name, &ns));
	return it == command_list_globals.end() || invalid.contains(it->first) ? nullptr : &it->second;
}

static bool resolve_action(const wstring &name, const Panel &panel, Action &action)
{
	wstring key;
	if (name.size() <= 11 || _wcsnicmp(name.c_str(), L"CommandList", 11) || name.find_first_of(L"\\/") != wstring::npos
			|| !get_namespaced_section_name_lower(&name, &panel.ini_namespace, &key) || invalid.contains(key))
		return false;
	auto it = explicitCommandListSections.find(key);
	if (it == explicitCommandListSections.end() || _wcsicmp(GetIniSectionSource(key.c_str()).c_str(), panel.source.c_str()))
		return false;
	action.target = &it->second;
	return true;
}

static wstring parse(Panel &p, const IniSection &s)
{
	const auto &ns = p.ini_namespace;
	if (ns.empty() || !owners.contains(ns) || ambiguous.contains(ns) || invalid.contains(p.section)
			|| std::filesystem::path(p.source).has_root_path() || p.source == G->user_config
			|| p.section.size() <= 7 + ns.size() || s.kv_map.size() != s.kv_vec.size())
		return L"invalid, duplicate or ambiguous declaration";
	auto field = [&](const wstring &key) -> wstring {
		auto it = s.kv_map.find(key);
		return it == s.kv_map.end() ? L"" : it->second;
	};
	if (field(L"version") != L"1")
		return L"expected version = 1";
	p.entry = field(L"entry");
	std::filesystem::path path(p.entry);
	if (!path.has_parent_path() || path.has_root_path() || path.extension() != L".html"
			|| p.entry.find_first_of(L":?#%") != wstring::npos)
		return L"invalid HTML entry";
	for (const auto &part : path)
		if (part.empty() || part.native().back() == L' ' || part.native().back() == L'.')
			return L"invalid entry directory";
	p.visible = resolve_variable(field(L"visible"), ns);
	if (!p.visible || p.visible->flags != VariableFlags::GLOBAL || p.visible->fval != 0)
		return L"visible requires a local writable non-persistent global initialized to zero";
	if (!geometry(field(L"size"), p.width, p.height, 1))
		return L"invalid size";
	if (s.kv_map.contains(L"offset") && !geometry(field(L"offset"), p.x, p.y, 0))
		return L"invalid offset";
	auto anchor = field(L"anchor");
	if (anchor == L"top-right") p.anchor = Anchor::TopRight;
	else if (anchor == L"bottom-right") p.anchor = Anchor::BottomRight;
	else if (anchor == L"bottom-left") p.anchor = Anchor::BottomLeft;
	else if (anchor == L"center" && !p.x && !p.y) p.anchor = Anchor::Center;
	else if (!anchor.empty() && anchor != L"top-left") return L"invalid anchor or center offset";

	std::unordered_set<CommandListVariable*> used{p.visible};
	std::map<wstring, std::set<wstring>> aliases;
	for (const auto &[original, value] : s.kv_map) {
		auto key = original;
		std::transform(key.begin(), std::ranges::find(key, L'.'), key.begin(), ascii_tolower);
		if (key == L"persist_position") {
			if (value != L"0" && value != L"1")
				return L"persist_position must be 0 or 1";
			if (value == L"1") {
				auto name = p.section;
				std::ranges::transform(name, name.begin(), ::towlower);
				p.placement->key = std::to_wstring(fnv_64_buf(name.data(), name.size() * sizeof(wchar_t)));
				p.placement->file = G->user_config + L".webui";
			}
			continue;
		}
		if (key == L"version" || key == L"entry" || key == L"visible" || key == L"anchor" || key == L"offset" || key == L"size")
			continue;
		auto dot = key.find(L'.');
		if (dot == wstring::npos)
			return L"unknown field " + original;
		auto alias = key.substr(dot + 1);
		if (alias.empty() || alias.size() > 48 || alias[0] < L'a' || alias[0] > L'z'
				|| alias.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789_") != wstring::npos)
			return L"invalid alias " + original;
		aliases[alias].insert(key.substr(0, dot));
	}
	for (auto &[id, keys] : aliases) {
		if (keys.erase(L"action")) {
			auto &action = p.actions.emplace_back();
			action.name = id;
			if (!keys.empty() || !resolve_action(field(L"action." + id), p, action))
				return L"invalid action " + id;
			continue;
		}
		auto &b = p.bindings.emplace_back();
		b.alias = id;
		bool write = keys.erase(L"bind") != 0;
		if (!write && !keys.erase(L"read"))
			return L"missing bind or read for " + id;
		b.variable = resolve_variable(field((write ? L"bind." : L"read.") + id), ns);
		if (!b.variable || !used.insert(b.variable).second || (write && (b.variable->flags & VariableFlags::LOCKED)))
			return L"unknown, duplicate or locked binding " + id;
		if (write) {
			bool range = keys.erase(L"range") != 0;
			if ((!range && !keys.erase(L"choices")) || !domain(field((range ? L"range." : L"choices.") + id), range, b.domain))
				return L"invalid domain for " + id;
			if (keys.erase(L"on_commit")) {
				b.callback.name = id;
				if (!resolve_action(field(L"on_commit." + id), p, b.callback))
					return L"invalid on_commit for " + id;
			}
		}
		if (!keys.empty())
			return L"unexpected field " + *keys.begin() + L"." + id;
	}
	if (p.bindings.size() > 128 || p.actions.size() > 32)
		return L"too many bindings or actions";
	return {};
}

void ParsePanel(const wstring &name, const IniSection &section, const wstring &source)
{
	if (!enabled)
		return;
	Panel panel;
	panel.section = name;
	panel.source = source;
	panel.ini_namespace = section.ini_namespace;
	auto error = parse(panel, section);
	if (!error.empty()) {
		LogOverlayW(LOG_WARNING, L"WebUI [%ls] @ %ls: %ls\n", name.c_str(), source.c_str(), error.c_str());
		return;
	}
	panels.push_back(std::move(panel));
}

// Validate the original tree before dead branches and adjacent writes are merged.
// Count calls at every use site so a shared sub-list cannot hide unbounded work.
struct ActionCheck {
	const Panel &panel;
	Action &action;
	const std::unordered_map<const float *, CommandListVariable *> &globals;
	unsigned remaining = 256;
	wstring error;

	bool local(CommandListVariable *v) const
	{
		if (!v || !globals.contains(&v->fval) || invalid.contains(v->name))
			return false;
		auto split = v->name.rfind(L'\\');
		return split == panel.ini_namespace.size() + 2 &&
			!_wcsnicmp(v->name.c_str() + 2, panel.ini_namespace.c_str(), panel.ini_namespace.size());
	}

	bool expression(const CommandListEvaluatable *node)
	{
		if (!node)
			return true;
		if (!remaining)
			return false;
		--remaining;
		if (auto op = dynamic_cast<const CommandListOperator *>(node))
			return expression(op->lhs.get()) && expression(op->rhs.get());
		auto operand = dynamic_cast<const CommandListOperand *>(node);
		if (!operand)
			return false;
		if (operand->type == ParamOverrideType::VALUE)
			return std::isfinite(operand->val);
		if (operand->type != ParamOverrideType::VARIABLE)
			return false;
		auto it = globals.find(operand->var_ftarget);
		return it != globals.end() && local(it->second);
	}

	bool list(CommandList *commands, bool post)
	{
		if (!commands)
			return true;
		if (commands->runtime_populated || commands->ResolveCommandList() != commands)
			return false;
		for (auto &command : commands->commands) {
			if (!remaining)
				return false;
			--remaining;
			error = command->ini_line;
			if (auto assignment = dynamic_cast<VariableAssignment *>(command.get())) {
				auto *v = assignment->var;
				if (post || !local(v) || (v->flags & VariableFlags::LOCKED) || !expression(assignment->expression.evaluatable.get()))
					return false;
				if (std::ranges::find(action.writes, v) == action.writes.end())
					action.writes.push_back(v);
			} else if (auto branch = dynamic_cast<IfCommand *>(command.get())) {
				if (!expression(branch->expression.evaluatable.get()) ||
						!list((post ? branch->true_commands_post : branch->true_commands_pre).get(), post) ||
						!list((post ? branch->false_commands_post : branch->false_commands_pre).get(), post))
					return false;
			} else if (auto run = dynamic_cast<RunExplicitCommandList *>(command.get())) {
				auto *target = run->command_list_section;
				if (!target || run->run_pre_and_post_together)
					return false;
				auto &name = target->command_list.ini_section;
				if (invalid.contains(name) || _wcsicmp(GetIniSectionSource(name.c_str()).c_str(), panel.source.c_str()) ||
						!list(post ? &target->post_command_list : &target->command_list, post))
					return false;
			} else {
				return false;
			}
		}
		return true;
	}
};

static void validate_actions(bool optimized)
{
	if (panels.empty())
		return;
	std::unordered_map<const float *, CommandListVariable *> globals;
	if (!optimized)
		for (auto &[key, var] : command_list_globals)
			globals.emplace(&var.fval, &var);
	std::erase_if(panels, [&](Panel &p) {
		auto allowed = [&](Action &a) {
			if (!a.target)
				return true;
			auto &list = a.target->command_list;
			auto &post = a.target->post_command_list;
			ActionCheck check{p, a, globals};
			if (optimized ? (CommandListIsFrameStateOnly(&list) && post.noop())
					: (check.list(&list, false) && check.list(&post, true) && !a.writes.empty()))
				return true;
			LogOverlayW(LOG_WARNING, L"WebUI [%ls] @ %ls: unsupported action %ls in [%ls] %ls\n",
					p.section.c_str(), p.source.c_str(), a.name.c_str(), list.ini_section.c_str(), check.error.c_str());
			return false;
		};
		for (auto &binding : p.bindings)
			if (!allowed(binding.callback))
				return true;
		return !std::ranges::all_of(p.actions, allowed);
	});
}

void FinalizeActions()
{
	validate_actions(true);
}

void FinishConfig()
{
	validate_actions(false);
	std::unordered_map<CommandListVariable*, size_t> counts;
	for (auto &p : panels)
		++counts[p.visible];
	std::erase_if(panels, [&](const Panel &p) {
		if (counts.at(p.visible) == 1)
			return false;
		LogOverlayW(LOG_WARNING, L"WebUI [%ls] @ %ls: shared visibility flag\n", p.section.c_str(), p.source.c_str());
		return true;
	});
	std::ranges::sort(panels, [](const Panel &a, const Panel &b) {
		int order = _wcsicmp(a.source.c_str(), b.source.c_str());
		return order ? order < 0 : _wcsicmp(a.section.c_str(), b.section.c_str()) < 0;
	});
	for (auto &p : panels) {
		auto directory = std::filesystem::path(p.source).lexically_normal().parent_path();
		for (; !directory.empty() && directory.has_relative_path(); directory = directory.parent_path())
			p.directories.push_back(directory.native());
		LogInfoW(L"WebUI [%ls] @ %ls: %zu bindings, %zu actions\n", p.section.c_str(), p.source.c_str(), p.bindings.size(), p.actions.size());
	}
	enabled = false;
	owners.clear();
	ambiguous.clear();
	invalid.clear();
}
}
