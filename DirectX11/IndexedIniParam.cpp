// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "IndexedIniParam.h"

#include <algorithm>
#include "HackerDevice.h"
#include "HackerContext.h"
#include "IniHandler.h"
#include "log.h"

static constexpr int FLOATS_PER_ROW = 4;
static constexpr size_t COMPONENT_NAME_LENGTH = 1;
static constexpr std::wstring_view PARAM_NAME = L"param";
static constexpr std::wstring_view POOL_KEYWORD = L"pool";
static constexpr std::wstring_view RESOURCE_KEYWORD = L"resource";

size_t IndexedIniParamPrefixLength(std::wstring_view target)
{
	if (target.size() > PARAM_NAME.size() && target[PARAM_NAME.size()] == L'[' &&
		!_wcsnicmp(target.data(), PARAM_NAME.data(), PARAM_NAME.size()))
		return PARAM_NAME.size();

	if (target.size() > COMPONENT_NAME_LENGTH && target[COMPONENT_NAME_LENGTH] == L'[' &&
		std::wstring_view(L"xyzwXYZW").find(target[0]) != std::wstring_view::npos)
		return COMPONENT_NAME_LENGTH;

	return 0;
}

static bool KeywordPrecedes(std::wstring_view target, size_t pos, std::wstring_view keyword)
{
	return pos > keyword.size() &&
		!_wcsnicmp(target.data() + pos - keyword.size(), keyword.data(), keyword.size());
}

static bool StartsIniParamIndexNamespace(std::wstring_view target, size_t pos)
{
	if (target[pos] != L'\\')
		return false;

	// Resource and pool references can put their type prefix before the namespace.
	if (KeywordPrecedes(target, pos, POOL_KEYWORD))
		pos -= POOL_KEYWORD.size();
	else if (KeywordPrecedes(target, pos, RESOURCE_KEYWORD))
		pos -= RESOURCE_KEYWORD.size();

	wchar_t previous = target[pos - 1];
	return is_operator_char(previous) || iswspace(previous) ||
		std::wstring_view(L"$@#,:").find(previous) != std::wstring_view::npos;
}

size_t ScanIndexedIniParam(std::wstring_view target, size_t open, size_t* separator)
{
	size_t brackets = 1;
	size_t parentheses = 0;

	*separator = std::wstring_view::npos;

	for (size_t i = open + 1; i < target.size(); ++i) {
		// Explicit parent namespaces may contain bracket or separator characters.
		if (StartsIniParamIndexNamespace(target, i)) {
			size_t end = target.find(L'\\', i + 1);
			if (end != std::wstring_view::npos) {
				i = end;
				continue;
			}
		}

		switch (target[i]) {
			case L'[':
				++brackets;
				break;
			case L']':
				if (--brackets == 0)
					return i + 1;
				break;
			case L'(':
				++parentheses;
				break;
			case L')':
				if (parentheses)
					--parentheses;
				break;
			case L':':
				if (brackets == 1 && parentheses == 0 && *separator == std::wstring_view::npos)
					*separator = i;
				break;
		}
	}

	return 0;
}

bool IsPoolVariableRange(std::wstring_view text)
{
	size_t open = text.find(L'[');
	if (!text.starts_with(L"$pool") || open == std::wstring_view::npos)
		return false;

	size_t separator;
	return ScanIndexedIniParam(text, open, &separator) == text.size() && separator != std::wstring_view::npos;
}

size_t FindIndexedIniParamAssignmentDelimiter(std::wstring_view line, size_t delimiter)
{
	size_t prefix = TimingPrefixLength(line);

	auto target = line.substr(prefix);
	size_t open = IndexedIniParamPrefixLength(target);
	if (!open || prefix + open >= delimiter)
		return delimiter;

	size_t separator;
	size_t end = ScanIndexedIniParam(target, open, &separator);
	// An equality or comparison inside an index is part of the assignment target.
	if (end && delimiter < prefix + end)
		return line.find(L'=', prefix + end);

	return delimiter;
}

bool EvaluateIniParamAssignment(CommandListExpression& expression, CommandListState* state, float* value)
{
	unsigned invalid_reads = state->invalid_ini_param_reads;
	*value = expression.evaluate(state);
	return invalid_reads == state->invalid_ini_param_reads;
}

static int CheckedIniParamIndex(float value, int limit)
{
	// Validate before converting to int, including for NaN and infinity.
	return value >= 0 && value < static_cast<float>(limit) ? static_cast<int>(value) : -1;
}

bool IndexedIniParam::Bound::Parse(std::wstring_view text, int limit,
		const wstring* ini_namespace, CommandListScope* scope, wstring* error)
{
	size_t first = text.find_first_not_of(L" \t");
	if (first == std::wstring_view::npos) {
		*error = L"Empty IniParam index";
		return false;
	}

	size_t last = text.find_last_not_of(L" \t");
	wstring source(text.substr(first, last - first + 1));

	if (!expression.parse(&source, ini_namespace, scope)) {
		*error = L"Invalid IniParam index expression";
		return false;
	}

	CommandListOperand number(0);
	size_t length;

	if (!number.parse_float(source, ini_namespace, scope, length) || length != source.size())
		return true;

	literal = CheckedIniParamIndex(number.val, limit);
	if (literal < 0) {
		*error = L"IniParam index " + source + L" is out of range, valid indices are 0 to " +
			std::to_wstring(limit - 1);
		return false;
	}

	expression.evaluatable.reset();
	return true;
}

int IndexedIniParam::Bound::Resolve(int limit, CommandListState* state, HackerDevice* device)
{
	if (expression.evaluatable)
		return CheckedIniParamIndex(expression.evaluate(state, device), limit);

	return literal < limit ? literal : -1;
}

int IndexedIniParam::Row(int index) const
{
	return component ? index : index / FLOATS_PER_ROW;
}

int IndexedIniParam::Limit(int rows) const
{
	return component ? rows : rows * FLOATS_PER_ROW;
}

bool IndexedIniParam::Parse(std::wstring_view target, size_t separator,
		const wstring* ini_namespace, CommandListScope* scope, wstring* error)
{
	size_t open = IndexedIniParamPrefixLength(target);
	size_t start = open + 1;
	size_t end = target.size() - 1;

	name.assign(target);
	if (open == COMPONENT_NAME_LENGTH) {
		int row;
		wchar_t channel[] = {target[0], L'\0'};
		if (!ParseIniParamName(channel, &row, &component)) {
			*error = L"Unknown IniParam component";
			return false;
		}
	}

	int limit = Limit(D3D11_REQ_TEXTURE1D_U_DIMENSION);

	if (separator == std::wstring_view::npos)
		return first.Parse(target.substr(start, end - start), limit, ini_namespace, scope, error);

	last.emplace();
	if (!first.Parse(target.substr(start, separator - start), limit, ini_namespace, scope, error) ||
		!last->Parse(target.substr(separator + 1, end - separator - 1), limit, ini_namespace, scope, error))
		return false;

	if (last->literal >= 0 && first.literal > last->literal) {
		*error = L"Reversed IniParam range, the first index is greater than the last";
		return false;
	}

	return true;
}

void IndexedIniParam::Reserve() const
{
	int highest = last ? std::max(first.literal, last->literal) : first.literal;
	if (highest >= 0)
		G->iniParamsReserved = std::max(G->iniParamsReserved, Row(highest) + 1);
}

bool IndexedIniParam::Resolve(CommandListState* state, HackerDevice* device, int* start, int* end)
{
	size_t rows = std::min<size_t>(G->iniParams.size(), D3D11_REQ_TEXTURE1D_U_DIMENSION);
	int limit = Limit(static_cast<int>(rows));
	unsigned invalid_reads = state ? state->invalid_ini_param_reads : 0;

	*start = first.Resolve(limit, state, device);
	*end = last ? last->Resolve(limit, state, device) : *start;

	if (state && invalid_reads != state->invalid_ini_param_reads)
		return false;

	if (*start >= 0 && *end >= *start)
		return true;

	if (!warned) {
		warned = true;
		LogOverlayW(LOG_WARNING, L"IniParam target %ls is out of range or reversed (%d indices available)\n",
				name.c_str(), limit);
	}
	return false;
}

float& IndexedIniParam::At(int index) const
{
	static constexpr float DirectX::XMFLOAT4::*components[FLOATS_PER_ROW] = {
		&DirectX::XMFLOAT4::x, &DirectX::XMFLOAT4::y,
		&DirectX::XMFLOAT4::z, &DirectX::XMFLOAT4::w,
	};
	auto member = component ? component : components[index % FLOATS_PER_ROW];
	return G->iniParams[Row(index)].*member;
}

float IndexedIniParam::Read(CommandListState* state, HackerDevice* device)
{
	// Device-only conditions also need to track failed reads inside an index expression.
	if (!state && first.expression.evaluatable) {
		CommandListState condition_state;
		condition_state.mHackerDevice = device;
		return Read(&condition_state, device);
	}

	int index, end;

	if (Resolve(state, device, &index, &end))
		return At(index);

	if (state)
		++state->invalid_ini_param_reads;

	return 0;
}

// Stands in for the target when the operator of a compound assignment is parsed on its own.
static const wstring COMPOUND_PLACEHOLDER_TARGET = L"0";

class IndexedIniParamAssignment : public AssignmentCommand {
public:
	IndexedIniParam target;
	// Set for a compound assignment, where expression is only the right hand side.
	std::shared_ptr<CommandListOperator> compound_operator;

	// A range needs the right hand side evaluated once and the operator applied to each element,
	// so parse "0 op (rhs)" and keep the operator apart from the right hand side.
	bool ParseCompound(const CompoundAssignment& compound, wstring* value,
			const wstring* ini_namespace, CommandListScope* scope)
	{
		if (!expression.parse_compound(&COMPOUND_PLACEHOLDER_TARGET, &compound.op, value, ini_namespace, scope))
			return false;

		compound_operator = std::dynamic_pointer_cast<CommandListOperator>(expression.evaluatable);
		if (!compound_operator) {
			LogOverlayW(LOG_DIRE, L"BUG: Compound assignment %ls did not parse to an operator\n", compound.line.c_str());
			return false;
		}

		expression.evaluatable = compound_operator->rhs;
		return true;
	}

	void run(CommandListState* state) override
	{
		int first, last;

		COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

		if (!target.Resolve(state, nullptr, &first, &last))
			return;

		float value;
		if (!EvaluateIniParamAssignment(expression, state, &value))
			return;

		float result = value;
		for (int i = first; i <= last; ++i) {
			float& dest = target.At(i);
			result = compound_operator ? compound_operator->evaluate(dest, value) : value;
			state->update_params |= (dest != result);
			dest = result;
		}

		if (G->analyse_frame)
			COMMAND_LIST_LOG(state, "  ini param override = %s\n", log_float(result).c_str());
	}
};

// param[208:223] = $PoolFoo[0:15]
class IniParamRangeCopy : public CommandListCommand {
	bool ResolveSource(CommandListState* state, int* first, unsigned* count)
	{
		unsigned invalid_reads = state->invalid_ini_param_reads;
		return source.ResolveRange(state, first, count, true) && invalid_reads == state->invalid_ini_param_reads;
	}

public:
	IndexedIniParam target;
	ResourceCopyTarget source;

	bool optimise(HackerDevice* device) override
	{
		bool ret = source.range_start->optimise(device);
		return source.range_end->optimise(device) || ret;
	}

	void run(CommandListState* state) override
	{
		int source_first, first, last;
		unsigned source_count;

		COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

		if (!ResolveSource(state, &source_first, &source_count) || !target.Resolve(state, nullptr, &first, &last))
			return;

		unsigned count = last - first + 1;
		if (count != source_count) {
			LogOverlayW(LOG_WARNING, L"Pool range sizes differ (%u vs %u)\n - [%ls]\n", count, source_count, ini_line.c_str());
			return;
		}

		for (int i = 0; i < static_cast<int>(count); ++i) {
			// Range bounds are element indices on every pool type, so skip the fifo and spatial key lookup.
			float value = source.custom_resource_pool->GetVariable(static_cast<float>(source_first + i), false, true, false)->fval;

			float& dest = target.At(first + i);
			state->update_params |= (dest != value);
			dest = value;

			if (G->analyse_frame)
				COMMAND_LIST_LOG(state, "  ini param override = %s\n", log_float(value).c_str());
		}
	}
};

static bool CheckIndexedIniParamKey(std::wstring_view key, size_t open, size_t* separator, wstring* error)
{
	size_t end = ScanIndexedIniParam(key, open, separator);

	if (!end)
		*error = L"Unterminated IniParam index";
	else if (end != key.size())
		*error = L"Unexpected text after the IniParam index";

	return end == key.size();
}

static bool ParseIniParamRangeCopy(const wchar_t* section, std::wstring_view key, IndexedIniParam& target,
		const wstring& value, CommandList* command_list, const wstring* ini_namespace)
{
	auto copy = std::make_shared<IniParamRangeCopy>();
	wstring line = wstring(key) + L" = " + value;

	// ParseTarget() accepts a pool range only for resources, which is the same text without the "$".
	if (!copy->source.ParseTarget(value.c_str() + 1, true, ini_namespace, command_list->scope, true, true)) {
		LogOverlayW(LOG_WARNING, L"Invalid pool variable range: %ls\n - [%ls] @ [%ls]\n",
				line.c_str(), section, ini_namespace->c_str());
		return false;
	}

	copy->target = std::move(target);
	copy->target.Reserve();
	copy->ini_line = L"[" + wstring(section) + L"] " + line;
	command_list->commands.push_back(std::move(copy));
	return true;
}

bool ParseIndexedIniParamAssignment(const wchar_t* section, std::wstring_view key, size_t open,
		wstring* value, CommandList* command_list, const wstring* ini_namespace,
		const CompoundAssignment* compound)
{
	size_t separator;
	wstring error;
	auto param = std::make_shared<IndexedIniParamAssignment>();

	if (!CheckIndexedIniParamKey(key, open, &separator, &error) ||
		!param->target.Parse(key, separator, ini_namespace, command_list->scope, &error)) {
		LogOverlayW(LOG_WARNING, L"%ls: %ls\n - [%ls] @ [%ls]\n",
				error.c_str(), wstring(key).c_str(), section, ini_namespace->c_str());
		return false;
	}

	if (!compound && separator != std::wstring_view::npos && IsPoolVariableRange(*value))
		return ParseIniParamRangeCopy(section, key, param->target, *value, command_list, ini_namespace);

	bool parsed = compound ?
		param->ParseCompound(*compound, value, ini_namespace, command_list->scope) :
		param->expression.parse(value, ini_namespace, command_list->scope);
	if (!parsed)
		return false;

	param->target.Reserve();
	param->ini_line = L"[" + wstring(section) + L"] " +
		(compound ? compound->line : wstring(key) + L" = " + *value);
	command_list->commands.push_back(std::move(param));
	return true;
}
