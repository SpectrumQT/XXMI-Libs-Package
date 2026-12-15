#pragma once

#include "IniHandler.h"
#include <functional>
#include <map>
#include <optional>

// Case insensitive version of less comparitor. This is used to create case
// insensitive sets of section names in the ini so we can detect duplicate
// sections that vary only by case, e.g. [Key1] and [KEY1], as these are
// treated equivelent by the GetPrivateProfileXXX APIs. It also means that the
// set will be sorted in a case insensitive manner making it easy to iterate
// over all section names starting with a given case insensitive prefix.
struct WStringInsensitiveLess {
	using is_transparent = void;

	bool operator()(const wstring &x, const wstring &y) const { return _wcsicmp(x.c_str(), y.c_str()) < 0; }
	bool operator()(const wchar_t *x, const wstring &y) const { return _wcsicmp(x, y.c_str()) < 0; }
	bool operator()(const wstring &x, const wchar_t *y) const { return _wcsicmp(x.c_str(), y) < 0; }
};

struct WStringInsensitiveHash {
	using is_transparent = void;

	size_t operator()(std::wstring_view key) const
	{
		size_t hash = 14695981039346656037ULL;
		for (wchar_t c : key) {
			wchar_t lower = c < 128 ? ascii_tolower(c) : ::towlower(c);
			hash = (hash ^ lower) * FNV_64_PRIME;
		}
		return hash;
	}
};

struct WStringInsensitiveEquality {
	using is_transparent = void;

	bool operator()(std::wstring_view x, std::wstring_view y) const
	{
		return x.size() == y.size() && _wcsnicmp(x.data(), y.data(), x.size()) == 0;
	}
};

// Unsorted maps for fast case insensitive key lookups by name
typedef std::unordered_map<wstring, wstring, WStringInsensitiveHash, WStringInsensitiveEquality> IniSectionMap;
typedef std::unordered_set<wstring, WStringInsensitiveHash, WStringInsensitiveEquality> IniSectionSet;

struct IniSection {
	IniSectionMap kv_map;
	IniSectionVector kv_vec;

	// Stores the ini namespace/path that this section came from. ini_path
	// is only set if a shader overrides it's namespace so we can still
	// find shaders & resources loaded from disk next to the ini. Note that
	// there is also an ini_namespace in the IniLine structure for global
	// sections where the namespacing can be per-line:
	wstring ini_namespace;
	wstring ini_path;
};

// std::map is used so this is sorted for iterating over a prefix:
typedef std::map<wstring, IniSection, WStringInsensitiveLess> IniSections;

void ParseIniExcerpt(std::wstring text);
struct RabbitFXProvider {
	uint64_t file;
	uint64_t lines;
};

void ResetMaterials(const IniSectionMap &settings);
IniSections ParseIniDefinitions(std::wstring text);
bool RegisterMaterialBatch(const IniSections &definitions);
std::function<void()> PrepareRabbitFX(IniSections &sections, std::optional<RabbitFXProvider> provider);
