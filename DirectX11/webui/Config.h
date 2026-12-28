#pragma once

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class CommandListVariable;
class ExplicitCommandListSection;
struct IniSection;

namespace WebUI {
enum class Anchor { TopLeft, TopRight, BottomLeft, BottomRight, Center };

struct Domain {
	double minimum = 0;
	double step = 0;
	int ticks = 0;
	std::vector<int> choices;

	bool writable() const { return step || !choices.empty(); }
	float value(int tick) const { return float(minimum + tick * step); }
	double nearest_tick(float value) const { return std::round((value - minimum) / step); }
};

struct Action {
	std::wstring name;
	ExplicitCommandListSection *target = nullptr;
	std::vector<CommandListVariable *> writes;
};

struct Binding {
	std::wstring alias;
	CommandListVariable *variable = nullptr;
	Domain domain;
	Action callback;
};

// Fractions of the available travel. Only the WebView2 worker accesses these
// values, including when a new document reopens the same configured panel.
struct Placement {
	std::optional<double> x, y;
	std::wstring file, key;

	void restore();
	void save() const;
};

struct Panel {
	std::wstring section, source, ini_namespace, entry;
	Anchor anchor = Anchor::TopLeft;
	std::shared_ptr<Placement> placement = std::make_shared<Placement>();
	int width = 0, height = 0, x = 0, y = 0;
	CommandListVariable *visible = nullptr;
	std::vector<Binding> bindings;
	std::vector<Action> actions;
	std::vector<std::wstring> directories;
};

void BeginConfig(bool enabled, int idle_seconds);
void NoteOwner(const std::wstring &ini_namespace, const std::wstring &path);
void InvalidateDeclaration(const std::wstring &name);
void ParsePanel(const std::wstring &name, const IniSection &section, const std::wstring &source);
void FinishConfig();
void FinalizeActions();
extern std::vector<Panel> panels;
extern unsigned idle_seconds;
}
