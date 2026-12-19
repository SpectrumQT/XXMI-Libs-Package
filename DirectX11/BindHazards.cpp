#include "BindHazards.h"

#include <cwchar>
#include <typeinfo>

#include "CommandList.h"

struct SlotDescription {
	std::wstring name;
	bool is_output;
};

static std::optional<SlotDescription> describe_slot(const ResourceCopyTarget &target)
{
	if (target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return std::nullopt;

	std::wstring stage(1, target.shader_type);
	std::wstring index = std::to_wstring(target.slot);

	switch (target.type) {
	case ResourceCopyTargetType::SHADER_RESOURCE:
		return SlotDescription{ stage + L"s-t" + index, false };
	case ResourceCopyTargetType::CONSTANT_BUFFER:
		return SlotDescription{ stage + L"s-cb" + index, false };
	case ResourceCopyTargetType::VERTEX_BUFFER:
		return SlotDescription{ L"vb" + index, false };
	case ResourceCopyTargetType::INDEX_BUFFER:
		return SlotDescription{ L"ib", false };
	case ResourceCopyTargetType::RENDER_TARGET:
		return SlotDescription{ L"o" + index, true };
	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		return SlotDescription{ L"od", true };
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		return SlotDescription{ stage + L"s-u" + index, true };
	case ResourceCopyTargetType::STREAM_OUTPUT:
		return SlotDescription{ L"so" + index, true };
	}

	return std::nullopt;
}

// The element is only known at run time, so the pool template would stand in for every element.
static bool has_dynamic_pool_index(const ResourceCopyTarget &target)
{
	return target.pool_dynamic_index_expression != nullptr;
}

static CustomResource* static_custom_resource_of(ResourceCopyTarget &target)
{
	if (target.type != ResourceCopyTargetType::CUSTOM_RESOURCE
			|| target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return nullptr;

	return target.GetCustomResource(nullptr);
}

std::optional<BindConflict> BindHazardTracker::OnCommand(CommandListCommand &command)
{
	// Slot ranges, slot filters and restores bind slots the tracker cannot name;
	// pool copies replace element resources or proxies behind their names.
	if (dynamic_cast<SlotRangeCopyOperation*>(&command)
			|| dynamic_cast<PoolRangeCopyOperation*>(&command)
			|| dynamic_cast<PoolCopyOperation*>(&command)
			|| (dynamic_cast<ResourceCopyOperation*>(&command) && typeid(command) != typeid(ResourceCopyOperation))) {
		Reset();
		return std::nullopt;
	}

	ResourceCopyOperation *copy = dynamic_cast<ResourceCopyOperation*>(&command);
	if (!copy)
		return std::nullopt;

	return OnCopy(*copy);
}

std::optional<BindConflict> BindHazardTracker::OnCopy(ResourceCopyOperation &copy)
{
	if (has_dynamic_pool_index(copy.dst) || has_dynamic_pool_index(copy.src)) {
		Reset();
		return std::nullopt;
	}

	if (CustomResource *assigned = static_custom_resource_of(copy.dst)) {
		OnResourceAssigned(assigned->name);
		return std::nullopt;
	}

	// The slot is only known at run time, or the bind only happens for some sources.
	if (copy.dst.slot_expression || (copy.options & ResourceCopyOptions::UNLESS_NULL)) {
		Reset();
		return std::nullopt;
	}

	CustomResource *src = static_custom_resource_of(copy.src);
	if (src && (copy.options & ResourceCopyOptions::REFERENCE))
		return OnSlotBind(copy.dst, src->name);

	OnSlotUnbind(copy.dst);
	return std::nullopt;
}

std::optional<BindConflict> BindHazardTracker::OnSlotBind(ResourceCopyTarget &slot, const std::wstring &resource_name)
{
	std::optional<SlotDescription> slot_description = describe_slot(slot);
	if (!slot_description)
		return std::nullopt;

	const std::wstring &name = slot_description->name;
	bool is_output = slot_description->is_output;
	SlotClass slot_class = is_output ? SlotClass::OUTPUT : SlotClass::INPUT;
	std::optional<BindConflict> conflict;

	for (const auto &entry : bindings) {
		if (entry.second.resource != resource_name || entry.second.slot_class == slot_class)
			continue;

		conflict = BindConflict{ resource_name, is_output ? entry.first : name, is_output ? name : entry.first };
		break;
	}

	bindings[name] = Binding{ slot_class, resource_name };

	return conflict;
}

void BindHazardTracker::OnSlotUnbind(ResourceCopyTarget &slot)
{
	if (std::optional<SlotDescription> slot_description = describe_slot(slot))
		bindings.erase(slot_description->name);
}

void BindHazardTracker::OnResourceAssigned(const std::wstring &resource_name)
{
	for (auto it = bindings.begin(); it != bindings.end();) {
		if (it->second.resource == resource_name)
			it = bindings.erase(it);
		else
			++it;
	}
}

void BindHazardTracker::Reset()
{
	bindings.clear();
}

bool IsBindHazardBarrier(const wchar_t *key, const std::wstring &line)
{
	static const wchar_t *const flow_control_prefixes[] = { L"if ", L"elif ", L"else if " };

	for (const wchar_t *prefix : flow_control_prefixes) {
		if (!line.compare(0, wcslen(prefix), prefix))
			return true;
	}

	if (line == L"else" || line == L"endif")
		return true;

	// These run other command lists, whose binds are not followed.
	return !wcscmp(key, L"run") || !wcscmp(key, L"checktextureoverride");
}
