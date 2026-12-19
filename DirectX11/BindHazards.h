#pragma once

#include <map>
#include <optional>
#include <string>

class CommandListCommand;
class ResourceCopyOperation;
class ResourceCopyTarget;

// A resource bound as an input and as an output at once.
// D3D11 keeps the output and unbinds the input, which the slot cache cannot see.
struct BindConflict {
	std::wstring resource;
	std::wstring input_slot;
	std::wstring output_slot;
};

// Follows which custom resource each input and output slot holds
// while the commands of one command list are parsed in order.
// Anything it cannot follow with certainty empties it, so a conflict is never reported by mistake.
class BindHazardTracker {
public:
	// Updates the tracker for a freshly parsed command; reports the conflict a bind of a slot creates.
	std::optional<BindConflict> OnCommand(CommandListCommand &command);

	void Reset();

private:
	enum class SlotClass { INPUT, OUTPUT };

	struct Binding {
		SlotClass slot_class;
		std::wstring resource;
	};

	std::optional<BindConflict> OnCopy(ResourceCopyOperation &copy);
	std::optional<BindConflict> OnSlotBind(ResourceCopyTarget &slot, const std::wstring &resource_name);
	void OnSlotUnbind(ResourceCopyTarget &slot);
	void OnResourceAssigned(const std::wstring &resource_name);

	// Keyed by slot name, e.g. "ps-t2" or "o0".
	std::map<std::wstring, Binding> bindings;
};

// Lines after which the slots may hold something else, or which only some draws run.
bool IsBindHazardBarrier(const wchar_t *key, const std::wstring &line);
