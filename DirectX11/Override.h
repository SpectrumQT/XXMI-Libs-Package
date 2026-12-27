#pragma once

#include <DirectXMath.h>
#include <d3d11_1.h>
#include <memory>
#include <vector>

#include "util.h"
#include "Input.h"
#include "HackerDevice.h"

enum class KeyOverrideType {
	INVALID = -1,
	ACTIVATE,
	HOLD,
	TOGGLE,
	CYCLE,
};
static EnumName_t<const wchar_t *, KeyOverrideType> KeyOverrideTypeNames[] = {
	{L"activate", KeyOverrideType::ACTIVATE},
	{L"hold", KeyOverrideType::HOLD},
	{L"toggle", KeyOverrideType::TOGGLE},
	{L"cycle", KeyOverrideType::CYCLE},
	{NULL, KeyOverrideType::INVALID} // End of list marker
};

enum class TransitionType {
	INVALID = -1,
	LINEAR,
	COSINE,
};
static EnumName_t<const char *, TransitionType> TransitionTypeNames[] = {
	{"linear", TransitionType::LINEAR},
	{"cosine", TransitionType::COSINE},
	{NULL, TransitionType::INVALID} // End of list marker
};

struct OverrideParam
{
	int idx;
	float DirectX::XMFLOAT4::*component;

	OverrideParam(int idx, float DirectX::XMFLOAT4::*component)
	{
		this->idx = idx;
		this->component = component;
	}

	char chr() const
	{
		// Oh come on C++, a pointer to member is just an offset you
		// could test directly... Fine, let's dance:
		switch ((uintptr_t)&((DirectX::XMFLOAT4*)(NULL)->*component)) {
			case (offsetof(DirectX::XMFLOAT4, x)): return 'x';
			case (offsetof(DirectX::XMFLOAT4, y)): return 'y';
			case (offsetof(DirectX::XMFLOAT4, z)): return 'z';
			case (offsetof(DirectX::XMFLOAT4, w)): return 'w';
		}
		return '?';
	};
};
static inline bool operator<(const OverrideParam &lhs, const OverrideParam &rhs)
{
	if (lhs.idx != rhs.idx)
		return (lhs.idx < rhs.idx);
	return ((uintptr_t)&((DirectX::XMFLOAT4*)(NULL)->*(lhs.component)) <
	        (uintptr_t)&((DirectX::XMFLOAT4*)(NULL)->*(rhs.component)));
}
typedef std::map<OverrideParam, float> OverrideParams;
typedef std::map<CommandListVariable*, float> OverrideVars;

class OverrideBase
{
public:
	virtual void ParseIniSection(LPCWSTR section) = 0;
};

struct DesktopKeySource
{
	std::string ini_path;
	std::string section;
	OverrideVars cycle_maxima;
};

class KeyOverrideBase;

class Override : public virtual OverrideBase
{
private:
	int transition, release_transition;
	TransitionType transition_type, release_transition_type;

	bool is_conditional;
	CommandListExpression condition;

	CommandList activate_command_list;
	CommandList deactivate_command_list;

protected:
	bool active;

public:
	OverrideParams mOverrideParams;
	OverrideVars mOverrideVars;

	OverrideParams mSavedParams;
	OverrideVars mSavedVars;

	Override();
	Override(OverrideParams *params, OverrideVars *vars, int transition, int release_transition,
		 TransitionType transition_type,
		 TransitionType release_transition_type,
		 bool is_conditional, CommandListExpression condition,
		 CommandList activate_command_list, CommandList deactivate_command_list) :
		transition(transition),
		release_transition(release_transition),
		transition_type(transition_type),
		release_transition_type(release_transition_type),
		is_conditional(is_conditional),
		condition(condition),
		activate_command_list(activate_command_list),
		deactivate_command_list(deactivate_command_list)
	{
		mOverrideParams = *params;
		mOverrideVars = *vars;
	}

	void ParseIniSection(LPCWSTR section) override;

	void Activate(HackerDevice *device, bool override_has_deactivate_condition, const KeyOverrideBase *key = nullptr);
	void Deactivate(HackerDevice *device, const KeyOverrideBase *key = nullptr);
	void Toggle(HackerDevice *device, const KeyOverrideBase *key);
	bool HasCondition() const { return is_conditional; }
	bool ConditionMet(HackerDevice *device);
	bool MatchesCurrent(HackerDevice *device);
};

struct DesktopKeyVarInfo
{
	std::wstring name;
	float current_value = 0;
	std::vector<float> cycle_values;
};

struct DesktopKeyInfo
{
	bool active;
	bool condition_met;
	bool conditional;
	int32_t current_index;
	std::vector<DesktopKeyVarInfo> vars;
};

class KeyOverrideBase : public virtual OverrideBase, public InputListener
{
public:
	std::shared_ptr<const DesktopKeySource> desktop_source;

	virtual DesktopKeyInfo DescribeForDesktop(HackerDevice *device) = 0;
	virtual void CollectVars(std::vector<CommandListVariable*> &out) = 0;
	virtual void CollectCycleMaxima(OverrideVars &out) const {}
};

#pragma warning(suppress : 4250) // Suppress ParseIniSection inheritance via dominance warning
class KeyOverride : public KeyOverrideBase, public Override
{
private:
	KeyOverrideType type;
	bool desktop_hold = false;

public:
	void SetDesktopHold(HackerDevice *device, bool down);
	bool DesktopHeld() const { return desktop_hold; }
	KeyOverride(KeyOverrideType type) :
		Override(),
		type(type)
	{}
	KeyOverride(KeyOverrideType type, OverrideParams *params, OverrideVars *vars,
			int transition, int release_transition,
			TransitionType transition_type,
			TransitionType release_transition_type,
			bool is_conditional, CommandListExpression condition,
			CommandList activate_command_list, CommandList deactivate_command_list) :
		Override(params, vars,
				transition, release_transition,
				transition_type, release_transition_type,
				is_conditional, condition,
				activate_command_list, deactivate_command_list),
		type(type)
	{}

	void DownEvent(HackerDevice *device);
	void UpEvent(HackerDevice *device);
	bool CanHandleDownEvent(HackerDevice *device) override;
	DesktopKeyInfo DescribeForDesktop(HackerDevice *device) override;
	void CollectVars(std::vector<CommandListVariable*> &out) override;
#pragma warning(suppress : 4250) // Suppress ParseIniSection inheritance via dominance warning
};

class KeyOverrideCycle : public KeyOverrideBase
{
private:
	std::vector<class KeyOverride> presets;
	int current;
	bool wrap;
	bool smart;
public:
	KeyOverrideCycle() :
		current(-1),
		wrap(true),
		smart(true)
	{}

	void ParseIniSection(LPCWSTR section) override;
	void DownEvent(HackerDevice *device);
	void BackEvent(HackerDevice *device);
	bool CanHandleDownEvent(HackerDevice *device) override;
	bool CanHandleBackEvent(HackerDevice *device);
	void UpdateCurrent(HackerDevice *device);
	DesktopKeyInfo DescribeForDesktop(HackerDevice *device) override;
	void CollectVars(std::vector<CommandListVariable*> &out) override;
private:
	void CollectCycleMaxima(OverrideVars &out) const override;
	int FindCurrent(HackerDevice *device);
	int NextIndex(HackerDevice *device, bool back);
};

class KeyOverrideCycleBack : public InputListener
{
	shared_ptr<KeyOverrideCycle> cycle;
public:
	KeyOverrideCycleBack(shared_ptr<KeyOverrideCycle> cycle) :
		cycle(cycle)
	{}

	void DownEvent(HackerDevice *device);
	bool CanHandleDownEvent(HackerDevice *device) override;
};

class PresetOverride : public Override
{
private:
	bool triggered;
	bool excluded;
	unordered_set<CommandListCommand*> triggers_this_frame;

public:
	PresetOverride() :
		Override(),
		triggered(false),
		excluded(false),
		unique_triggers_required(0)
	{}

	void Trigger(CommandListCommand *triggered_from);
	void Exclude();
	void Update(HackerDevice *device);

	unsigned unique_triggers_required;
};

// Sorted map so that if multiple presets affect the same thing the results
// will be consistent:
typedef std::map<std::wstring, class PresetOverride> PresetOverrideMap;
extern PresetOverrideMap presetOverrides;

struct OverrideTransitionParam
{
	float start;
	float target;
	ULONGLONG activation_time;
	int time;
	TransitionType transition_type;

	std::shared_ptr<const DesktopKeySource> key;

	OverrideTransitionParam() :
		start(FLT_MAX),
		target(FLT_MAX),
		activation_time(0),
		time(-1),
		transition_type(TransitionType::LINEAR)
	{}
};

struct OverrideVariableTransition : OverrideTransitionParam
{
	bool desktop_release = false;
};

class OverrideTransition
{
public:
	std::map<OverrideParam, OverrideTransitionParam> params;
	std::map<CommandListVariable*, OverrideVariableTransition> vars;
	bool defer_gpu_commands = false;
	std::vector<std::pair<CommandList*, bool>> deferred_commands;

	void RunCommands(HackerDevice *device, CommandList *list, bool post);
	void RunDeferredCommands(HackerDevice *device);
	void ScheduleTransition(HackerDevice *wrapper,
			OverrideParams *targets, OverrideVars *vars,
			int time, TransitionType transition_type, const KeyOverrideBase *key);
	void UpdatePresets(HackerDevice *wrapper);
	void UpdateTransitions(HackerDevice *wrapper);
	void Stop();
};

// This struct + class provides a global save for each of the overridable
// parameters. It is used to ensure that after all toggle and hold type
// bindings are released that the final value that is restored matches the
// original value. The local saves in each individual override do not guarantee
// this.
class OverrideGlobalSaveParam
{
private:
	float save;
	int refcount;
public:
	OverrideGlobalSaveParam();

	float Reset();
	void Save(float val);
	int Restore(float *val);
};

class OverrideGlobalSave
{
public:
	std::map<OverrideParam, OverrideGlobalSaveParam> params;
	std::map<CommandListVariable*, OverrideGlobalSaveParam> vars;

	void Reset(HackerDevice* wrapper);
	void Save(HackerDevice *wrapper, Override *preset);
	void Restore(Override *preset);
};

// We only use a single transition instance to simplify the edge cases and
// answer what happens when we have overlapping transitions - there can only be
// one active transition for each parameter.
extern OverrideTransition CurrentTransition;
extern OverrideGlobalSave OverrideSave;
