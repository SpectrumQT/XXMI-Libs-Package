#pragma once

#include "CommandList.h"

#include <optional>
#include <string_view>

// An IniParam addressed as `param[index]` or `x[row]`, optionally as a `[first:last]` range.
class IndexedIniParam {
	struct Bound {
		CommandListExpression expression;
		int literal = -1;

		bool Parse(std::wstring_view text, int limit, const wstring* ini_namespace,
				CommandListScope* scope, wstring* error);
		int Resolve(int limit, CommandListState* state, HackerDevice* device);
	};

	Bound first;
	std::optional<Bound> last;
	float DirectX::XMFLOAT4::*component = nullptr;
	wstring name;
	// Resolve() runs every time the command list does, so it warns only once.
	bool warned = false;

	int Row(int index) const;
	int Limit(int rows) const;

public:
	// On failure, error describes the problem for the ini parser to report.
	bool Parse(std::wstring_view target, size_t separator, const wstring* ini_namespace,
			CommandListScope* scope, wstring* error);
	void Reserve() const;
	bool Resolve(CommandListState* state, HackerDevice* device, int* start, int* end);
	float& At(int index) const;
	float Read(CommandListState* state, HackerDevice* device);
};

// Returns the offset of the `[` that opens an index, or 0 if target does not start with one.
size_t IndexedIniParamPrefixLength(std::wstring_view target);

// Returns the offset after the `]` matching the one opened at open, or 0 if unterminated.
size_t ScanIndexedIniParam(std::wstring_view target, size_t open, size_t* separator);

// True for a single `$PoolFoo[first:last]` token.
bool IsPoolVariableRange(std::wstring_view text);

inline constexpr const wchar_t* POOL_VARIABLE_RANGE_ERROR =
	L"A pool variable range is only allowed as `param[a:b] = $PoolFoo[c:d]`: ";

size_t FindIndexedIniParamAssignmentDelimiter(std::wstring_view line, size_t delimiter);

// Evaluates an IniParam assignment, returning false if a nested indexed read failed.
bool EvaluateIniParamAssignment(CommandListExpression& expression, CommandListState* state, float* value);

bool ParseIndexedIniParamAssignment(const wchar_t* section, std::wstring_view key, size_t open,
		wstring* value, CommandList* command_list, const wstring* ini_namespace,
		const CompoundAssignment* compound = nullptr);
