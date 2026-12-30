#include "ShaderRecords.h"
#include "../ShaderFingerprint/Container.h"
#include "dx12/Dxc.h"
#include "vk/Spirv.h"
#include "vk/SpirvTools.h"
#include "IniSections.h"
#include "ModAudio.h"
#include "ShaderStats.h"
#include "RenderTrace.h"
#include "ResourceLoading.h"
#include "ShaderCache.h"
#include "lod/Program.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <list>
#include <deque>
#include <ranges>
#include <charconv>
#include <iterator>
#include <string>
#include <strsafe.h>
#include <fstream>
#include <filesystem>
#include <sstream>
#include <system_error>
#include <memory>
#include <optional>
#include <tuple>
#include <pcre2.h>

#include "log.h"
#include <wrl/client.h>
#include "Globals.h"
#include "GpuWatch.h"
#include "Override.h"
#include "BindHazards.h"
#include "Hunting.h"
#include "ShaderRegex.h"
#include "cursor.h"
#include "dx12/Bridge.h"
#include "dx12/DxilAtlas.h"
#include "dx12/DxilPatch.h"
#include "ShaderPatch.h"
#include "DxbcAssembly.h"
#include "dx12/HashDump.h"
#include "dx12/IndexBuffer.h"
#include "dx12/RayTrace.h"
#include "dx12/PipelineRegistry.h"
#include "vk/VkDrawPath.h"
#include "desktop/Channel.h"
#include "webui/Config.h"
#include <chrono>
#include <mutex>
#include <atomic>

#include "vector"
#include <locale>
#include <cmath>
#include <limits>
#include <cwctype>

#define INI_FILENAME L"d3dx.ini"

// List all the section prefixes which may contain a command list here and
// whether they are a prefix or an exact match. Listing a section here will not
// automatically treat it as a command list (call ParseCommandList on it to do
// that), but will mean that it will not be checked for duplicate keys (since
// it is legal for a command list to contain duplicate keys).
//
// Keys within these sections that are not part of the command list must be
// explicitly whitelisted, and these keys will be checked for duplicates by
// ParseCommandList.
//
// ParseCommandList will terminate the program if it is called on a section not
// listed here to make sure we never forget to update this.
struct Section {
	const wchar_t *section;
	bool prefix;
};
static Section CommandListSections[] = {
	{L"TextureOverride", true},
	{L"CommandList", true},
	{L"Constants", false},
	{L"Present", false},
	{L"ShaderOverride", true},
	{L"FingerprintOverride", true},
	{L"FingerprintFix", true},
	{L"CustomShader", true},
	{L"ShaderRegex", true},
	{L"FingerprintRegex", true},
	{L"BuiltInCommandList", true},
	{L"BuiltInCustomShader", true},
	{L"ClearRenderTargetView", false},
	{L"ClearDepthStencilView", false},
	{L"ClearUnorderedAccessViewUint", false},
	{L"ClearUnorderedAccessViewFloat", false},
};

// List all remaining sections so we can verify that every section listed in
// the d3dx.ini is valid and warn about any typos. As above, the boolean value
// indicates that this is a prefix, false if it is an exact match. No need to
// list a section in both lists - put it above if it is a command list section,
// and in this list if it is not:
static Section RegularSections[] = {
	{L"WebUI", true},
	{L"TextureLayout", true},
	{L"TexturePolicy", false},
	{L"Material", true},
	{L"Sound", true},
	{L"Audio", false},
	{L"EmissionSource", true},
	{L"Pool", true},
	{L"Resource", true},
	{L"Filter", true},
	{L"Key", true},
	{L"Include", true}, // Prefix so that it may be namespaced to allow included files to include more files with relative paths
	{L"Preset", true},
	{L"Hunting", false},
	{L"Desktop", false},
	{L"Logging", false},
	{L"System", false},
	{L"Input", false},
	{L"Device", false},
	{L"Rendering", false},
	{L"Loader", false},
	{L"Profile", false},
	{L"Stereo", false},
	{L"ConvergenceMap", false},
};

// List of sections that will not trigger a warning if they contain a line
// without an equals sign. All command lists are also permitted this privilege
// to allow for cleaner flow control syntax (if/else/endif)
static Section AllowLinesWithoutEquals[] = {
	{L"ShaderRegex", true},
	{L"Profile", false},
};

static bool whitelisted_duplicate_key(const wchar_t *section, const wchar_t *key)
{
	// FIXME: Make this declarative
	if (!_wcsnicmp(section, L"key", 3)) {
		if (!_wcsicmp(key, L"key") || !_wcsicmp(key, L"back"))
			return true;
	}

	if (!_wcsnicmp(section, L"TextureLayout", 13))
		return !_wcsicmp(key, L"sample_range") || !_wcsicmp(key, L"match") || !_wcsicmp(key, L"filter_index") ||
			!_wcsicmp(key, L"condition") || !_wcsicmp(key, L"supplement") ||
			!_wcsnicmp(key, L"ps-t", 4) || !_wcsnicmp(key, L"ps-sample", 9) || !_wcsnicmp(key, L"ps-bias", 7);

	if (!_wcsicmp(section, L"include"))
		return true;

	return false;
}

static bool SectionInList(const wchar_t *section, Section section_list[], int list_size)
{
	size_t len;
	int i;

	for (i = 0; i < list_size; i++) {
		if (section_list[i].prefix) {
			len = wcslen(section_list[i].section);
			if (!_wcsnicmp(section, section_list[i].section, len))
				return true;
		} else {
			if (!_wcsicmp(section, section_list[i].section))
				return true;
		}
	}

	return false;
}

static bool IsCommandListSection(const wchar_t *section)
{
	return SectionInList(section, CommandListSections, ARRAYSIZE(CommandListSections));
}

static bool IsRegularSection(const wchar_t *section)
{
	return SectionInList(section, RegularSections, ARRAYSIZE(RegularSections));
}

static bool DoesSectionAllowLinesWithoutEquals(const wchar_t *section)
{
	return SectionInList(section, AllowLinesWithoutEquals, ARRAYSIZE(AllowLinesWithoutEquals))
		|| IsCommandListSection(section);
}

static const wchar_t* SectionPrefixFromList(const wchar_t *section, Section section_list[], int list_size)
{
	size_t len;
	int i;

	for (i = 0; i < list_size; i++) {
		if (section_list[i].prefix) {
			len = wcslen(section_list[i].section);
			if (!_wcsnicmp(section, section_list[i].section, len))
				return section_list[i].section;
		}
	}

	return nullptr;
}

static const wchar_t* SectionPrefix(const wchar_t *section)
{
	const wchar_t *ret;

	ret = SectionPrefixFromList(section, CommandListSections, ARRAYSIZE(CommandListSections));
	if (!ret)
		ret = SectionPrefixFromList(section, RegularSections, ARRAYSIZE(RegularSections));
	return ret;
}

IniSections ini_sections;
std::unordered_set<wstring> recursive_includes;

// Paths of ini files that overrode their namespace, referenced by
// IniLine::ini_path. Node based so the pointers survive insertions, and
// cleared together with ini_sections:
static std::unordered_set<wstring> overridden_ini_paths;

// Returns an iterator to the first element in a set that does not begin with
// prefix in a case insensitive way. Combined with set::lower_bound, this can
// be used to iterate over all elements in the sections set that begin with a
// given prefix.
static IniSections::iterator prefix_upper_bound(IniSections &sections, const wstring &prefix)
{
	IniSections::iterator i;

	for (i = sections.lower_bound(prefix); i != sections.end(); i++) {
		if (_wcsnicmp(i->first.c_str(), prefix.c_str(), prefix.length()) > 0)
			return i;
	}

	return sections.end();
}

// We now emit a single warning tone after the config file is [re]loaded to get
// the shaderhackers attention if something needs to be addressed, since their
// eyes may be focussed elsewhere and may miss the notification message[s].
static bool ini_warned = false;
#define IniWarning(fmt, ...) do { \
	ini_warned = true; \
	LogOverlay(LOG_WARNING, fmt, __VA_ARGS__); \
} while (0)
#define IniWarningW(fmt, ...) do { \
	ini_warned = true; \
	LogOverlayW(LOG_WARNING, fmt, __VA_ARGS__); \
} while (0)
#define IniWarningBeep() do { \
	ini_warned = true; \
} while (0)

static void emit_ini_warning_tone()
{
	if (!ini_warned)
		return;
	ini_warned = false;
	if (G->gShowWarnings)
		BeepFailure();
}

bool get_namespaced_section_name(const wstring *section, const wstring *ini_namespace, wstring *ret)
{
	const wchar_t *section_prefix = SectionPrefix(section->c_str());
	if (!section_prefix)
		return false;

	*ret = wstring(section_prefix) + wstring(L"\\") + *ini_namespace +
		wstring(L"\\") + section->substr(wcslen(section_prefix));
	return true;
}

bool get_namespaced_section_name_lower(const wstring *section, const wstring *ini_namespace, wstring *ret)
{
	bool rc;

	rc = get_namespaced_section_name(section, ini_namespace, ret);
	if (rc)
		std::transform(ret->begin(), ret->end(), ret->begin(), ::towlower);
	return rc;
}

wstring get_namespaced_var_name_lower(const wstring& low_name, const wstring* ini_namespace)
{
	wstring ret = L"$\\" + *ini_namespace + L'\\';
	auto namespace_begin = ret.begin() + 2;  // Skip "$\\"
	std::transform(namespace_begin, namespace_begin + ini_namespace->size(), namespace_begin, ::towlower);
	ret.append(low_name, 1, wstring::npos);
	return ret;
}

struct IniSectionScope {
	static inline thread_local const IniSectionScope *current = nullptr;
	const IniSectionScope *previous = current;
	const wchar_t *name;
	IniSection *section;

	explicit IniSectionScope(IniSections::value_type &entry)
		: name(entry.first.c_str()), section(&entry.second) { current = this; }
	explicit IniSectionScope(const wstring &id)
		: name(id.c_str()), section(find(name)) { current = this; }
	~IniSectionScope() { current = previous; }

	static IniSection *find(const wchar_t *name)
	{
		// Parser IDs can also come from lower-cased preset and shader maps.
		if (current && current->name == name)
			return current->section;
		auto it = ini_sections.find(name);
		return it == ini_sections.end() ? nullptr : &it->second;
	}
};

bool get_section_namespace(const wchar_t *section, wstring *ret)
{
	auto entry = IniSectionScope::find(section);
	if (!entry)
		return false;
	*ret = entry->ini_namespace;
	return !ret->empty();
}

static const wstring &ini_section_path(const IniSection &entry)
{
	return entry.ini_path.empty() ? entry.ini_namespace : entry.ini_path;
}

wstring GetIniSectionSource(const wchar_t *section)
{
	auto entry = IniSectionScope::find(section);
	if (!entry)
		return L"";
	const wstring &path = ini_section_path(*entry);
	return path.empty() ? INI_FILENAME : path;
}

static size_t get_section_namespace_endpos(const wchar_t *section)
{
	const wchar_t *section_prefix;
	wstring ini_namespace;

	section_prefix = SectionPrefix(section);
	if (!section_prefix)
		return 0;

	if (!get_section_namespace(section, &ini_namespace))
		return wcslen(section_prefix);

	return wcslen(section_prefix) + ini_namespace.length() + 2;
}

static wstring ini_section_directory(const IniSection *entry)
{
	if (!entry)
		return {};
	const wstring &path = ini_section_path(*entry);
	const auto slash = path.rfind(L'\\');
	return slash == wstring::npos ? wstring() : path.substr(0, slash + 1);
}

const wstring &migoto_directory()
{
	static const wstring dir = [] {
		vector<wchar_t> buf(32768);
		DWORD len = GetModuleFileName(migoto_handle, buf.data(), (DWORD)buf.size());
		wstring path(buf.data(), len < buf.size() ? len : 0);
		size_t slash = path.rfind(L'\\');

		return slash == wstring::npos ? wstring() : path.substr(0, slash + 1);
	}();
	return dir;
}

bool ResolveConfigFilePath(const wstring &namespace_path, const wchar_t *filename, wstring *path,
		const std::unordered_set<wstring> *included_files)
{
	const wstring &dir = migoto_directory();

	path->clear();
	if (dir.empty())
		return false;

	if (!namespace_path.empty()) {
		*path = long_path_for_open(dir + namespace_path + filename);
		if ((included_files && included_files->contains(*path)) || GetFileAttributes(path->c_str()) != INVALID_FILE_ATTRIBUTES)
			return true;
	}

	*path = long_path_for_open(dir + filename);
	return true;
}

// Returns the section name re-namespaced with the path of the ini file that
// declared it, lower cased. Only succeeds for sections of files that overrode
// their namespace, since the result would otherwise equal the section name.
static bool get_section_path_keyed_name_lower(const wchar_t *section, wstring *ret)
{
	auto entry = IniSectionScope::find(section);
	if (!entry || entry->ini_path.empty())
		return false;

	wstring bare_section = wstring(SectionPrefix(section)) + (section + get_section_namespace_endpos(section));
	return get_namespaced_section_name_lower(&bare_section, &entry->ini_path, ret);
}

static void ParseIniSectionLine(wstring *wline, wstring *section,
		int *warn_duplicates, bool *warn_lines_without_equals,
		IniSection **section_entry, const wstring *ini_namespace,
		const wstring *ini_path, bool capture_diagnostics)
{
	bool allow_duplicate_sections = false;
	size_t first, last;
	bool namespaced_section = false;

	*warn_duplicates = 1;
	*warn_lines_without_equals = true;
	*section_entry = NULL;

	// To match the behaviour of GetPrivateProfileString, we use up until
	// the first ] as the section name. If there is no ] character, we use
	// the rest of the line.
	last = wline->find(L']');
	if (last == wline->npos)
		last = wline->length();

	// Strip whitespace:
	first = wline->find_first_not_of(L" \t", 1);
	last = wline->find_last_not_of(L" \t", last - 1);
	*section = wline->substr(first, last - first + 1);

	// Config files aside from the main one are namespaced to reduce the
	// potential of mod conflicts. Only sections that have prefixes can be
	// namespaced, since global sections are always global, but we do allow
	// these config files to append/override values in global sections:
	if (!ini_namespace->empty()) {
		if (get_namespaced_section_name(section, ini_namespace, section)) {
			namespaced_section = true;
		} else {
			allow_duplicate_sections = true;
			*warn_duplicates = 2;
		}
	}

	// If we find a duplicate section we only parse the first one to match
	// the behaviour of GetPrivateProfileString. We might actually want to
	// think about forgetting conforming to the old API as there is some
	// advantage to being able to append additional values to a previous
	// section to help organise the d3dx.ini into functional sections, and
	// we did get a feature request to that effect at one point. If we do
	// that though, we risk confusion if the user didn't realise they
	// already had a second section of the same name, which isn't ideal -
	// my thinking was that the user would have to e.g.  explicitly mark a
	// section as continued elsewhere.  Also, if we do that keep in mind
	// that some types of sections are considered duplicates if their hash
	// key matches, which would have to be handled elsewhere.  For now,
	// continue warning about duplicate sections and match the old
	// behaviour.
	// the behaviour of GetPrivateProfileString.
	if (capture_diagnostics)
		DesktopChannelSetParseSection(section->c_str());
	std::pair<IniSections::iterator, bool> result = ini_sections.emplace(*section, IniSection{});

	if (!result.second && !allow_duplicate_sections) {
		WebUI::InvalidateDeclaration(*section);
		IniWarningW(L"Duplicate section found\n - [%ls]\n", section->c_str());
		section->clear();
		return;
	}

	IniSection* entry = &result.first->second;
	*section_entry = entry;

	// Record the namespace so we can use it later when looking up any
	// referenced sections. Only for namespaced sections, not global
	// sections:
	if (namespaced_section)
		entry->ini_namespace = *ini_namespace;
	// A key can opt into the global namespace and still belong to a mod folder.
	if (*ini_path != *ini_namespace && (namespaced_section || !_wcsnicmp(section->c_str(), L"Key", 3)))
		entry->ini_path = *ini_path;

	// Sections that utilise a command list are allowed to have duplicate
	// keys, while other sections are not. The command list parser will
	// still check for duplicate keys that are not part of the command list.
	if (IsCommandListSection(section->c_str())) {
		if (*warn_duplicates == 1)
			*warn_duplicates = 0;
	} else if (!IsRegularSection(section->c_str())) {
		IniWarningW(L"Unknown section type\n - [%ls] @ [%ls]\n", section->c_str(), ini_namespace->c_str());
	}

	if (DoesSectionAllowLinesWithoutEquals(section->c_str()))
		*warn_lines_without_equals = false;
}

bool check_include_condition(wstring *val, const wstring *ini_namespace)
{
	CommandListExpression condition;
	wstring sbuf(*val);
	float ret;

	// Expressions are case insensitive:
	std::transform(sbuf.begin(), sbuf.end(), sbuf.begin(), ::towlower);

	if (!condition.parse(&sbuf, ini_namespace, NULL)) {
		IniWarningW(L"Unable to parse include condition: %ls\n - [%ls]\n", val->c_str(), ini_namespace->c_str());
		return false;
	}

	if (!condition.static_evaluate(&ret, StaticEvaluation::INCLUDE_CONDITION)) {
		IniWarningW(L"Include condition could not be statically evaluated: %ls\n - [%ls]\n", val->c_str(), ini_namespace->c_str());
		return false;
	}

	if (!ret)
		LogInfo("        condition = false, skipping \"%S\"\n", ini_namespace->c_str());

	return !!ret;
}

static bool ParseIniPreamble(wstring *wline, wstring *ini_namespace)
{
	size_t first, last, delim;
	wstring key, val;

	LogInfo("      %S\n", wline->c_str());

	// Key / Val pair
	delim = wline->find(L"=");
	if (delim != wline->npos) {
		// Strip whitespace around delimiter:
		last = wline->find_last_not_of(L" \t", delim - 1);
		key = wline->substr(0, last + 1);
		first = wline->find_first_not_of(L" \t", delim + 1);
		if (first != wline->npos)
			val = wline->substr(first);

		if (!_wcsicmp(key.c_str(), L"condition")) {
			return check_include_condition(&val, ini_namespace);
		}

		if (!_wcsicmp(key.c_str(), L"namespace")) {
			LogInfo("        Renaming namespace \"%S\" -> \"%S\"\n", ini_namespace->c_str(), val.c_str());
			*ini_namespace = val;
			return true;
		}
	}

	IniWarningW(L"Entry outside of section: %ls\n - [%ls]\n", wline->c_str(), ini_namespace->c_str());
	return true;
}

static void ParseIniKeyValLine(wstring *wline, wstring *section,
		int warn_duplicates, bool warn_lines_without_equals,
		IniSection *section_entry, const wstring *ini_namespace,
		const wstring *ini_path)
{
	size_t first, last, delim;
	wstring key, val;
	bool inserted;

	if (section->empty() || section_entry == NULL) {
		IniWarningW(L"Entry outside of section: %ls\n - [%ls]\n", wline->c_str(), ini_namespace->c_str());
		return;
	}

	// Key / Val pair
	delim = wline->find(L"=");
	if (delim != wline->npos) {
		// Strip whitespace around delimiter:
		last = wline->find_last_not_of(L" \t", delim - 1);
		key = wline->substr(0, last + 1);
		first = wline->find_first_not_of(L" \t", delim + 1);

		if (first != wline->npos)
			val = wline->substr(first);
		else {
			WebUI::InvalidateDeclaration(*section);
			IniWarningW(L"No value found for: \"%ls\"\n - [%ls] @ [%ls]\n", wline->c_str(), section->c_str(), ini_namespace->c_str());
			// Retain explicit empty settings for automatic material selection without overriding valid values.
			if (!_wcsicmp(section->c_str(), L"Rendering"))
				section_entry->kv_vec.emplace_back(key, val, *wline, *ini_namespace, ini_path);
			return;
		}

		if (warn_duplicates == 2) {
			// Recursively loaded config files are permitted to
			// override values from the main d3dx.ini:
			section_entry->kv_map[key] = val;
		} else {
			// Only the first item with a given key is inserted to
			// match the behaviour of GetPrivateProfileString for
			// duplicate keys within a single section:
			inserted = section_entry->kv_map.emplace(key, val).second;

			if ((warn_duplicates == 1) && !inserted && !whitelisted_duplicate_key(section->c_str(), key.c_str())) {
				IniWarningW(L"Duplicate key found: %ls\n - [%ls] @ [%ls]\n", key.c_str(), section->c_str(), ini_namespace->c_str());
			}
		}
	} else {
		// No = on line, don't store in key lookup maps to
		// match the behaviour of GetPrivateProfileString, but
		// we will store it in the section vector structure for the
		// profile parser to process.
		if (warn_lines_without_equals) {
			WebUI::InvalidateDeclaration(*section);
			IniWarningW(L"Malformed line: \"%ls\"\n - [%ls] @ [%ls]\n", wline->c_str(), section->c_str(), ini_namespace->c_str());
			return;
		}
	}

	section_entry->kv_vec.emplace_back(key, val, *wline, *ini_namespace, ini_path);
}

static uint32_t loaded_ini_files_count = 0;

struct DesktopParseContextGuard {
	~DesktopParseContextGuard() { DesktopChannelSetParseFile(nullptr); }
};

static void ParseIniStream(wistream *stream, const wstring *_ini_namespace, const wchar_t *source_path = nullptr)
{
	DesktopParseContextGuard parse_context_guard;
	bool capture_diagnostics = DesktopChannelCapturingDiagnostics();
	if (capture_diagnostics)
		DesktopChannelSetParseFile(source_path);
	string aline;
	wstring wline, section, ini_path;
	uint32_t line_no = 0;

	size_t first, last;
	size_t line_start = 0;
	IniSectionVector *section_vector = NULL;
	IniSection* section_entry = NULL;

	int warn_duplicates = 1;
	bool warn_lines_without_equals = true;
	wstring ini_namespace;
	bool preamble = true;
	// Set once the preamble ends if the file overrode its namespace:
	const wstring *line_ini_path = NULL;

	// Simplify code further on by translating NULL to "" here:
	if (_ini_namespace)
		ini_namespace = *_ini_namespace;
	else
		ini_namespace = L"";
	ini_path = ini_namespace;

	while (std::getline(*stream, wline)) {
		line_no++;
		if (capture_diagnostics)
			DesktopChannelSetParseLine(line_no);
		// Strip preceding and trailing whitespace:
		first = wline.find_first_not_of(L" \t");
		last = wline.find_last_not_of(L" \t");

		if (first == wline.npos)
			continue;

		wline = wline.substr(first, last - first + 1);

		// Comments are lines that start with a semicolon as the first
		// non-whitespace character that we want to skip over (note
		// that a semicolon appearing in the middle of a line is *NOT*
		// a comment in an ini file. It might be tempting to treat them
		// as comments since a lot of people do seem to try to do that,
		// but there may be cases where a semicolon is part of valid
		// syntax and I am hesitant to change that underlying handling
		// here, at least not without auditing most of the d3dx.ini
		// files already in the wild. Let's at least try not to add any
		// new syntax that includes semicolons anyway!)
		if (wline[0] == L';')
			continue;

		// Section?
		if (wline[0] == L'[') {
			if (preamble) {
				preamble = false;
				WebUI::NoteOwner(ini_namespace, ini_path);
				// The namespace can only be renamed in the
				// preamble, so the path override is final now:
				if (ini_path != ini_namespace)
					line_ini_path = &*overridden_ini_paths.insert(ini_path).first;
			}
			ParseIniSectionLine(&wline, &section, &warn_duplicates,
					    &warn_lines_without_equals,
					    &section_entry, &ini_namespace,
					    &ini_path, capture_diagnostics);
			continue;
		}

		if (preamble) {
			if (!ParseIniPreamble(&wline, &ini_namespace))
				return;
			continue;
		}

		ParseIniKeyValLine(&wline, &section, warn_duplicates,
				   warn_lines_without_equals, section_entry,
				   &ini_namespace, line_ini_path);
	}
}

void ParseIniExcerpt(std::wstring text)
{
	std::wistringstream stream(std::move(text));
	ParseIniStream(&stream, nullptr);
}

static bool ReadIniFileBytes(const wchar_t *ini, string *bytes)
{
	// Text mode so CRLF line endings are translated as before.
	FILE *f = _wfsopen(long_path_for_open(ini).c_str(), L"rt", _SH_DENYNO);
	if (!f)
		return false;

	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		bytes->append(buf, n);
	fclose(f);

	return true;
}

static size_t Utf8BomLength(const string &bytes)
{
	if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF)
		return 3;
	return 0;
}

// Parse the ini file into data structures. We used to use the
// GetPrivateProfile family of Windows API calls to parse the ini file, but
// they have the disadvantage that they open and parse the whole ini file every
// time they are called, which can lead to lengthy ini files taking a long time
// to parse (e.g. Dreamfall Chapters takes around 1 minute 45). By reading the
// ini file once we can drastically reduce that time.
//
// I considered using a third party library to provide this, but eventually
// decided against it - ini files are relatively simple and easy to parse
// ourselves, and we don't strictly adhere to the ini spec since we allow for
// repeated keys and lines without equals signs, and the order of lines is
// important in some sections. We could rely on the Windows APIs to provide
// these guarantees because Microsoft is highly unlikely to change their
// behaviour, but the same cannot be said of a third party library. Therefore,
// let's just do it ourselves to be sure it meets our requirements.
//
// NOTE: If adding any debugging / logging into this routine and expect to see
// it, make sure you delay calling it until after the log file has been opened!
static void ParseNamespacedIniFile(const wchar_t *ini, const wstring *ini_namespace)
{
	const wchar_t *source_path = ini_namespace ? ini_namespace->c_str() : INI_FILENAME;
	string bytes;
	if (!ReadIniFileBytes(ini, &bytes)) {
		DesktopParseContextGuard parse_context_guard;
		if (DesktopChannelCapturingDiagnostics())
			DesktopChannelSetParseFile(source_path);
		LogOverlay(LOG_WARNING, "  Error opening %S\n", ini);
		return;
	}

	const char *start = bytes.data() + Utf8BomLength(bytes);
	std::wistringstream stream(utf8_to_wstring(start, bytes.data() + bytes.size()));
	loaded_ini_files_count++;
	ParseIniStream(&stream, ini_namespace, source_path);
}

static void ParseIniFile(const wchar_t *ini)
{
	ini_sections.clear();
	overridden_ini_paths.clear();
	loaded_ini_files_count = 0;

	return ParseNamespacedIniFile(ini, NULL);
}

static void InsertBuiltInIniSections()
{
	static const wchar_t text[] =
		L"[BuiltInCustomShaderDisableScissorClipping]\n"
		L"scissor_enable = false\n"
		L"rasterizer_state_merge = true\n"
		L"draw = from_caller\n"
		L"handling = skip\n"

		L"[BuiltInCustomShaderEnableScissorClipping]\n"
		L"scissor_enable = true\n"
		L"rasterizer_state_merge = true\n"
		L"draw = from_caller\n"
		L"handling = skip\n"

		L"[BuiltInCommandListUnbindAllRenderTargets]\n"
		L"o0 = null\n"
		L"o1 = null\n"
		L"o2 = null\n"
		L"o3 = null\n"
		L"o4 = null\n"
		L"o5 = null\n"
		L"o6 = null\n"
		L"o7 = null\n"
		L"oD = null\n"
	;

	ParseIniExcerpt(text);
}

static pcre2_code* glob_to_regex(const wstring &pattern)
{
	PCRE2_UCHAR *converted = NULL;
	PCRE2_SIZE blength = 0;
	pcre2_code *regex = NULL;
	string apattern(pattern.begin(), pattern.end());
	PCRE2_SIZE err_off;
	int err;

	if (pcre2_pattern_convert((PCRE2_SPTR)apattern.c_str(),
				apattern.length(), PCRE2_CONVERT_GLOB,
				&converted, &blength, NULL)) {
		LogInfo("Bad pattern: exclude_recursive=%S\n", pattern.c_str());
		return NULL;
	}

	regex = pcre2_compile(converted, blength, PCRE2_CASELESS, &err, &err_off, NULL);
	if (!regex)
		LogInfo("WARNING: exclude_recursive PCRE2 regex compilation failed");

	pcre2_converted_pattern_free(converted);
	return regex;
}

struct ExcludePattern {
	std::unique_ptr<pcre2_code, decltype(&pcre2_code_free)> regex;
	std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)> match;

	explicit ExcludePattern(pcre2_code *code)
		: regex(code, pcre2_code_free),
		  match(pcre2_match_data_create_from_pattern(code, nullptr), pcre2_match_data_free) {}
};

static bool matches_globbing_vector(std::wstring_view filename, const vector<ExcludePattern> &patterns)
{
	if (patterns.empty())
		return false;

	const string name = to_utf8(filename);
	for (const auto &pattern : patterns) {
		if (pcre2_match(pattern.regex.get(), (PCRE2_SPTR)name.data(), name.size(), 0, 0, pattern.match.get(), nullptr) > 0)
			return true;
	}
	return false;
}

static void ParseIniFilesRecursive(wchar_t *migoto_path, const wstring &rel_path, const vector<ExcludePattern> &exclude,
		std::unordered_set<wstring> &included_files)
{
	std::set<wstring, WStringInsensitiveLess> ini_files, directories;
	WIN32_FIND_DATA find_data;
	HANDLE hFind;
	wstring search_path, ini_path, ini_namespace;

	const wstring directory = wstring(migoto_path) + rel_path + L"\\";
	search_path = directory + L"*";
	LogInfo("    Searching \"%S\"\n", search_path.c_str());

	// We want to make sure the order will be consistent in case of any
	// interactions between mods, so we read the entire directory, sort it
	// in a case insensitive manner, then process the matching files &
	// directories in the same order every time

	hFind = FindFirstFile(long_path_for_open(search_path).c_str(), &find_data);
	if (hFind == INVALID_HANDLE_VALUE) {
		LogInfo("    Recursive include path \"%S\" not found\n", search_path.c_str());
		return;
	}

	do {
		const std::wstring_view name(find_data.cFileName);
		const bool is_directory = (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (!is_directory && !name.ends_with(L".ini")) {
			if (!(find_data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
				included_files.insert(long_path_for_open(directory + find_data.cFileName));
			continue;
		}
		if (name == L"." || name == L"..")
			continue;
		if (matches_globbing_vector(name, exclude)) {
			LogInfo("    Excluding \"%S\"\n", find_data.cFileName);
			continue;
		}

		(is_directory ? directories : ini_files).emplace(name);
	} while (FindNextFile(hFind, &find_data));

	FindClose(hFind);

	for (const wstring &i: ini_files) {
		ini_namespace = rel_path + wstring(L"\\") + i;
		ini_path = directory + i;
		LogInfo("    Processing \"%S\"\n", ini_path.c_str());
		ParseNamespacedIniFile(ini_path.c_str(), &ini_namespace);
	}

	for (const wstring &i: directories) {
		ini_namespace = rel_path + wstring(L"\\") + i;
		ParseIniFilesRecursive(migoto_path, ini_namespace, exclude, included_files);
	}
}

void GetIniSection(IniSectionVector **key_vals, const wchar_t *section)
{
	static IniSectionVector empty_section_vector;
	auto entry = IniSectionScope::find(section);
	if (!entry)
		LogDebug("WARNING: GetIniSection() called on a section not in the ini_sections map: %S\n", section);
	*key_vals = entry ? &entry->kv_vec : &empty_section_vector;
}

const std::wstring& GetIniSectionNamespace(const wchar_t* section)
{
	auto entry = IniSectionScope::find(section);
	return entry && !entry->ini_namespace.empty() ? entry->ini_namespace : G->gDefaultNamespace;
}

const std::wstring& GetIniNamespace(const wchar_t* section, const wstring* override)
{
	return override ? *override : GetIniSectionNamespace(section);
}

static const wstring *GetIniWstring(const wchar_t *section, const wchar_t *key)
{
	auto entry = IniSectionScope::find(section);
	if (!entry)
		return nullptr;
	const auto &values = entry->kv_map;
	auto it = values.find(key);
	return it == values.end() ? nullptr : &it->second;
}

int GetIniString(const wchar_t *section, const wchar_t *key, const wchar_t *def,
	wchar_t *ret, unsigned size)
{
	const auto *value = GetIniWstring(section, key);
	if (value) {
		if (wcsncpy_s(ret, size, value->c_str(), _TRUNCATE)) {
			IniWarningW(L"\"%ls=%ls\" too long\n - [%ls]\n", key, value->c_str(), section);
			return size - 1;
		}
	} else if (def) {
		if (wcscpy_s(ret, size, def))
			DoubleBeepExit();
	} else {
		ret[0] = L'\0';
		return 0;
	}
	return (int)wcslen(ret);
}

bool GetIniString(const wchar_t *section, const wchar_t *key, const wchar_t *def, std::string *ret)
{
	if (!ret) {
		LogInfo("BUG: Misuse of GetIniString()\n");
		DoubleBeepExit();
	}

	const auto *value = GetIniWstring(section, key);
	const std::wstring_view text = value ? std::wstring_view(*value) : std::wstring_view(def ? def : L"");
	ret->assign(text.begin(), text.end());
	return value != nullptr;
}

// For sections that allow the same key to be used multiple times with
// different values, fills out a vector with all values of the key
static std::vector<std::wstring> GetIniStringMultipleKeys(const wchar_t *section, const wchar_t *key)
{
	std::vector<std::wstring> ret;
	IniSectionVector *sv = NULL;
	IniSectionVector::iterator entry;

	GetIniSection(&sv, section);
	for (entry = sv->begin(); entry < sv->end(); entry++) {
		if (!_wcsicmp(key, entry->first.c_str()))
			ret.push_back(entry->second);
	}

	return ret;
}

// Helper functions to parse common types and log their values. TODO: Convert
// more of this file to use these where appropriate
int GetIniStringAndLog(const wchar_t *section, const wchar_t *key,
		const wchar_t *def, wchar_t *ret, unsigned size)
{
	int rc = GetIniString(section, key, def, ret, size);

	if (rc)
		LogInfo("  %S=%S\n", key, ret);

	return rc;
}

static bool GetIniStringAndLog(const wchar_t *section, const wchar_t *key,
		const wchar_t *def, std::string *ret)
{
	bool rc = GetIniString(section, key, def, ret);

	if (rc)
		LogInfo("  %S=%s\n", key, ret->c_str());

	return rc;
}

inline std::wstring NormalizeString(const std::wstring& value)
{
	std::wstring normalized = value;
	std::transform(normalized.begin(), normalized.end(), normalized.begin(), towlower);
	return normalized;
}

bool ParseBinaryLiterals(std::wstring_view input, size_t start, uint64_t& out, size_t& length)
{
	uint64_t value = 0;
	length = 0;

	for (; start < input.size(); ++start, ++length)
	{
		const wchar_t c = input[start];

		if (c != L'0' && c != L'1')
			break;

		// uint64_t can hold at most 64 binary digits.
		if (length >= 64)
			return false;

		value <<= 1;

		if (c == L'1')
			value |= 1;
	}

	if (length == 0)
		return false;

	out = value;
	return true;
}

template<typename T, typename Converter>
bool ParseIniExpression(
	const wstring* ini_namespace_override,
	const wchar_t* section,
	const wchar_t* key,
	const wstring& value,
	T& out,
	bool warn,
	Converter&& convert,
	bool normalize = true)
{
	const wstring& ini_namespace = GetIniNamespace(section, ini_namespace_override);

	// Expression parsing is case-insensitive.
	const wstring& expression_text = normalize ? NormalizeString(value) : value;

	CommandListExpression expression;

	if (!expression.parse(&expression_text, &ini_namespace, nullptr))
	{
		if (warn)
		{
			IniWarningW(
				L"Unable to parse %ls expression for \"%ls\": \"%ls\"\n"
				L" - [%ls] @ [%ls]\n",
				IniValueTypeName<T>::value, key, value.c_str(),
				section, ini_namespace.c_str());
		}
		return false;
	}

	float expression_value;

	if (!expression.static_evaluate(&expression_value, StaticEvaluation::CONFIG_VALUE))
	{
		if (warn)
		{
			IniWarningW(
				L"%ls expression for \"%ls\" cannot be statically evaluated: \"%ls\"\n"
				L" - [%ls] @ [%ls]\n",
				IniValueTypeName<T>::value, key, value.c_str(),
				section, ini_namespace.c_str());
		}
		return false;
	}

	if (!convert(expression_value, out))
	{
		if (warn)
		{
			IniWarningW(
				L"Expression result \"%f\" for \"%ls\" %ls conversion is invalid: \"%ls\"\n"
				L" - [%ls] @ [%ls]\n",
				expression_value, key, IniValueTypeName<T>::value, value.c_str(),
				section, ini_namespace.c_str());
		}
		return false;
	}

	return true;
}

inline void SetFound(bool* found, bool value) noexcept
{
	if (found)
		*found = value;
}

template<typename T, typename Parser, typename Logger>
T GetIniValue(
	const wchar_t* section,
	const wchar_t* key,
	T def,
	bool* found,
	bool warn,
	Parser&& parser,
	Logger&& logger)
{
	SetFound(found, false);

	const wstring* val = GetIniWstring(section, key);
	if (!val)
		return def;

	if (val->empty())
	{
		if (warn)
		{
			IniWarningW(
				L"Unable to parse %ls value for \"%ls\" from empty string\n"
				L" - [%ls] @ [%ls]\n",
				IniValueTypeName<T>::value, key,
				section, GetIniSectionNamespace(section).c_str());
		}
		return def;
	}

	T result{};
	if (!parser(section, key, *val, result, warn, nullptr))
		return def;

	SetFound(found, true);

	logger(key, result);

	return result;
}

inline bool ConvertExpressionToFloat(float expr, float& out) noexcept
{
	// Preserve the evaluated IEEE-754 value, including NaN and ±infinity.
	out = expr;
	return true;
}

// std::from_chars only accepts narrow characters.
// Numeric literals are pure ASCII once the leading whitespace is skipped,
// so a value containing anything else is left to the expression parser.
// The whitespace set is iswspace, as wcstoll and wcstof used,
// and a single '+' is dropped since from_chars rejects it.
static bool NarrowNumericLiteral(const wstring& val, std::string& out)
{
	out.clear();
	out.reserve(val.size());

	size_t i = 0;
	while (i < val.size() && std::iswspace(val[i]))
		i++;

	for (; i < val.size(); i++)
	{
		if (val[i] > 0x7F)
			return false;
		out.push_back(static_cast<char>(val[i]));
	}

	// Leave the '+' of "+-5" or "++5" in place so from_chars rejects them.
	if (out.size() > 1 && out[0] == '+' && out[1] != '+' && out[1] != '-')
		out.erase(0, 1);

	return true;
}

// Returns true for a whole-string literal and sets ec from from_chars.
// An empty value counts as zero. On result_out_of_range, out is left untouched:
// ParseIntValue saturates it, and TryParseFloatLiteral falls back to wcstof.
// Returns false for anything else.
template <typename T, typename... Args>
static bool TryParseNumericLiteral(const wstring& val, std::string& narrow, T& out, std::errc& ec, Args... args)
{
	// wcstoll and wcstof read an empty value as a literal zero.
	if (val.empty())
	{
		out = T{};
		ec = std::errc{};
		narrow.clear();
		return true;
	}

	if (!NarrowNumericLiteral(val, narrow))
		return false;

	const char* first = narrow.data();
	const char* last = first + narrow.size();
	auto result = std::from_chars(first, last, out, args...);
	ec = result.ec;

	return result.ptr == last && ec != std::errc::invalid_argument;
}

// wcstof, with out-of-range results set here rather than left to the CRT:
// overflow is ±infinity, and underflow keeps the ±0 or denormal wcstof gives.
// MSVC documents HUGE_VALF as the largest representable float,
// so ±infinity on overflow is not taken for granted.
float WcstofWithInfinity(const wchar_t* str, wchar_t** end)
{
	errno = 0;
	float out = std::wcstof(str, end);

	// An underflow result is below 1 in magnitude, an overflow result is not:
	if (errno == ERANGE && std::fabs(out) >= 1.0f)
		out = std::copysign(std::numeric_limits<float>::infinity(), out);

	return out;
}

// Hex floats (0x1p3) have no from_chars equivalent without stripping the prefix,
// so anything it rejects gets the wcstof it replaced; this keeps the accepted set.
// It also serves out_of_range literals: from_chars gives no value for them,
// and no way to tell overflow from underflow.
static bool TryParseFloatWithWcstof(const wstring& val, float& out)
{
	wchar_t* end = nullptr;
	out = WcstofWithInfinity(val.c_str(), &end);

	return *end == L'\0';
}

// Whole-string literal only: for callers that must not use the expression parser.
bool TryParseFloatLiteral(const wstring& val, float& out)
{
	std::string narrow;
	std::errc ec;

	if (TryParseNumericLiteral(val, narrow, out, ec) && ec != std::errc::result_out_of_range)
		return true;

	return TryParseFloatWithWcstof(val, out);
}

bool ParseFloatValue(const wchar_t* section, const wchar_t* key, const wstring& val, float& out, bool warn = true, const wstring* ini_namespace_override = nullptr)
{
	if (TryParseFloatLiteral(val, out))
		return true;

	return ParseIniExpression(ini_namespace_override, section, key, val, out, warn, ConvertExpressionToFloat);
}

inline void LogIniFloat(const wchar_t* key, float value)
{
	LogInfoW(L"  %ls=%f\n", key, value);
}

float GetIniFloat(const wchar_t* section, const wchar_t* key, float def, bool* found)
{
	return GetIniValue(section, key, def, found, true, ParseFloatValue, LogIniFloat);
}

inline bool ConvertExpressionToInt(float expr, int& out) noexcept
{
	// Saturate infinities and out-of-range values. Map NaN to zero.
	if (std::isnan(expr))
		out = 0;
	else if (expr <= static_cast<float>(INT_MIN))
		out = INT_MIN;
	else if (expr >= static_cast<float>(INT_MAX))
		out = INT_MAX;
	else
		out = static_cast<int>(expr);

	return true;
}

bool ParseIntValue(const wchar_t* section, const wchar_t* key, const wstring& val, int& out, bool warn = false, const wstring* ini_namespace_override = nullptr)
{
	std::string narrow;
	std::errc ec;
	long long n = 0;

	if (TryParseNumericLiteral(val, narrow, n, ec, 10))
	{
		if (ec == std::errc::result_out_of_range)
		{
			// Saturate integer literal overflow.
			out = (narrow[0] == '-') ? INT_MIN : INT_MAX;
		}
		else
		{
			if (n < INT_MIN)
				out = INT_MIN;
			else if (n > INT_MAX)
				out = INT_MAX;
			else
				out = static_cast<int>(n);
		}
		return true;
	}

	return ParseIniExpression(ini_namespace_override, section, key, val, out, warn, ConvertExpressionToInt);
}

inline void LogIniInt(const wchar_t* key, int value)
{
	LogInfoW(L"  %ls=%d\n", key, value);
}

int GetIniInt(const wchar_t* section, const wchar_t* key, int def, bool* found, bool warn)
{
	return GetIniValue<int>(section, key, def, found, warn, ParseIntValue, LogIniInt);
}

inline bool ConvertExpressionToBool(float expr, bool& out) noexcept
{
	// NaN is false; all other non-zero values (including ±infinity) are true.
	out = !std::isnan(expr) && expr != 0.0f;
	return true;
}

bool ParseBoolValue(const wchar_t* section, const wchar_t* key, const wstring& val, bool& out, bool warn = false, const wstring* ini_namespace_override = nullptr)
{
	wstring normalized = NormalizeString(val);

	if (normalized == L"1" || normalized == L"true" || normalized == L"yes" || normalized == L"on")
	{
		out = true;
		return true;
	}

	if (normalized == L"0" || normalized == L"false" || normalized == L"no" || normalized == L"off")
	{
		out = false;
		return true;
	}

	return ParseIniExpression(ini_namespace_override, section, key, normalized, out, warn, ConvertExpressionToBool, false);
}

inline void LogIniBool(const wchar_t* key, bool value)
{
	LogInfoW(L"  %ls=%d\n", key, value ? 1 : 0);
}

bool GetIniBool(const wchar_t* section, const wchar_t* key, bool def, bool* found, bool warn)
{
	return GetIniValue<bool>(section, key, def, found, warn, ParseBoolValue, LogIniBool);
}

static UINT64 GetIniHash(const wchar_t *section, const wchar_t *key, UINT64 def, bool *found)
{
	std::string val;
	UINT64 ret = def;
	int len;

	if (found)
		*found = false;

	if (GetIniString(section, key, NULL, &val)) {
		if (sscanf_s(val.c_str(), "%16llx%n", &ret, &len) != 1 || len != val.length()) {
			wstring ini_namespace = ini_sections[section].ini_namespace;
			IniWarningW(L"Hash parse error: %ls=%S\n - [%ls] @ [%ls]\n", key, val.c_str(), section, ini_namespace.c_str());
			ret = def;
		} else {
			if (found)
				*found = true;
			LogInfo("  %S=%016llx\n", key, ret);
		}
	}

	return ret;
}

static int GetIniHexString(const wchar_t *section, const wchar_t *key, int def, bool *found)
{
	std::string val;
	int ret = def;
	int len;

	if (found)
		*found = false;

	if (GetIniString(section, key, NULL, &val)) {
		if (sscanf_s(val.c_str(), "%x%n", &ret, &len) != 1 || len != val.length()) {
			wstring ini_namespace = ini_sections[section].ini_namespace;
			IniWarningW(L"Hex string parse error: %ls=%S\n - [%ls] @ [%ls]\n", key, val.c_str(), section, ini_namespace.c_str());
			ret = def;
		} else {
			if (found)
				*found = true;
			LogInfo("  %S=%x\n", key, ret);
		}
	}

	return ret;
}

// VS2013 BUG WORKAROUND: Make sure this class has a unique type name!
class EnumParseError: public exception {} enumParseError;

static int ParseEnum(wchar_t *str, const wchar_t *prefix, const wchar_t *const names[], int names_len, int first)
{
	size_t prefix_len;
	const wchar_t *ptr = str;
	int i;

	if (prefix) {
		prefix_len = wcslen(prefix);
		if (!_wcsnicmp(ptr, prefix, prefix_len))
			ptr += prefix_len;
	}

	for (i = first; i < names_len; i++) {
		if (!_wcsicmp(ptr, names[i]))
			return i;
	}

	throw enumParseError;
}

static int GetIniEnum(const wchar_t *section, const wchar_t *key, int def, bool *found,
		const wchar_t *prefix, const wchar_t *const names[], int names_len, int first)
{
	wchar_t val[MAX_PATH];
	int ret = def;

	if (found)
		*found = false;

	if (GetIniString(section, key, 0, val, MAX_PATH)) {
		try {
			ret = ParseEnum(val, prefix, names, names_len, first);
			if (found)
				*found = true;
			LogInfo("  %S=%S\n", key, val);
		} catch (EnumParseError) {
			IniWarningW(L"Unrecognised Enum: %ls=%ls\n - [%ls]\n", key, val, section);
		}
	}

	return ret;
}

// wchar_t* specialisation. Has character limit
// Want to remove this eventually, though since MarkingMode uses it and
// the DirectXTK API uses wide characters we might keep it around.
template <class T1, class T>
T GetIniEnumClass(const wchar_t *section, const wchar_t *key, T def, bool *found,
		struct EnumName_t<const wchar_t *, T> *enum_names)
{
	wchar_t val[MAX_PATH];
	T ret = def;
	bool tmp_found;

	if (found)
		*found = false;

	if (GetIniString(section, key, 0, val, MAX_PATH)) {
		ret = lookup_enum_val<const wchar_t *, T>(enum_names, val, def, &tmp_found);
		if (tmp_found) {
			if (found)
				*found = tmp_found;
			LogInfo("  %S=%S\n", key, val);
		} else {
			IniWarningW(L"Unknown Enum: %ls=%ls\n - [%ls]\n", key, val, section);
		}
	}

	return ret;
}

template <class T>
T GetIniEnumClass(const wchar_t *section, const wchar_t *key, T def, bool *found,
		struct EnumName_t<const wchar_t *, T> *enum_names)
{
	return GetIniEnumClass<const wchar_t *, T>(section, key, def, found, enum_names);
}

// char* specialisation of the above. No character limit
template <class T1, class T>
T GetIniEnumClass(const wchar_t *section, const wchar_t *key, T def, bool *found,
		struct EnumName_t<const char *, T> *enum_names)
{
	string val;
	T ret = def;
	bool tmp_found;

	if (found)
		*found = false;

	if (GetIniString(section, key, 0, &val)) {
		ret = lookup_enum_val<const char *, T>(enum_names, val.c_str(), def, &tmp_found);
		if (tmp_found) {
			if (found)
				*found = tmp_found;
			LogInfo("  %S=%s\n", key, val.c_str());
		} else {
			IniWarningW(L"Unknown Enum: %ls=%S\n - [%ls]\n", key, val.c_str(), section);
		}
	}

	return ret;
}

// Explicit template expansion is necessary to generate these functions for
// the compiler to generate them so they can be used from other source files:
template TransitionType GetIniEnumClass<const char *, TransitionType>(const wchar_t *section, const wchar_t *key, TransitionType def, bool *found,
		struct EnumName_t<const char *, TransitionType> *enum_names);
template MarkingMode GetIniEnumClass<const wchar_t *, MarkingMode>(const wchar_t *section, const wchar_t *key, MarkingMode def, bool *found,
		struct EnumName_t<const wchar_t *, MarkingMode> *enum_names);

// For options that used to be booleans and are now integers. Boolean values
// (0/1/true/false/yes/no/on/off) will continue retuning 0/1 for backwards
// compatibility and integers will return the integer value
static int GetIniBoolOrInt(const wchar_t *section, const wchar_t *key, int def, bool *found)
{
	int ret;
	bool tmp_found;

	ret = GetIniBool(section, key, !!def, &tmp_found, false);
	if (tmp_found) {
		if (found)
			*found = tmp_found;
		return ret;
	}

	return GetIniInt(section, key, def, found, false);
}

// For options that used to be booleans or integers and are now enums. Boolean
// values (0/1/true/false/yes/no/on/off) will continue retuning 0/1 for
// backwards compatibility, integers will return the integer value (provided it
// is within the range of the enum), otherwise the enum will be used.
static int GetIniBoolIntOrEnum(const wchar_t *section, const wchar_t *key, int def, bool *found,
		const wchar_t *prefix, const wchar_t *const names[], int names_len, int first)
{
	int ret;
	bool tmp_found;

	ret = GetIniEnum(section, key, def, &tmp_found, prefix, names, names_len, first);

	if (tmp_found && ret >= 0 && ret < names_len) {
		if (found)
			*found = tmp_found;
		return ret;
	}

	return GetIniBoolOrInt(section, key, def, found);
}

static void GetUserConfigPath(const wchar_t *migoto_path)
{
	std::string tmp;
	wstring rel_path;

	GetIniString(L"Include", L"user_config", L"d3dx_user.ini", &tmp);
	rel_path = wstring(tmp.begin(), tmp.end()); // TODO: Sort out wide character mess
	if (tmp[1] != ':' && tmp[0] != '\\')
		G->user_config = wstring(migoto_path) + rel_path;
	else
		G->user_config = rel_path;
}

static void ParseIncludedIniFiles(std::unordered_set<wstring> &included_files)
{
	IniSections include_sections;
	IniSections::iterator lower, upper, i;
	const wstring *section_id;
	IniSectionVector *section = NULL;
	IniSectionVector::iterator entry;
	wstring *key, *val;
	std::unordered_set<wstring> seen;
	wstring namespace_path, rel_path, ini_path;
	wchar_t migoto_path[MAX_PATH];

	recursive_includes.clear();

	GetModuleFileName(migoto_handle, migoto_path, MAX_PATH);
	wcsrchr(migoto_path, L'\\')[1] = 0;

	// Grab the user_config path before the below code removes it from the
	// ini_sections data structure:
	GetUserConfigPath(migoto_path);

	// Do this before removing [Include] from ini_sections. TODO: Allow
	// recursively included files to modify the exclude mid-recursion:
	vector<ExcludePattern> exclude;
	for (const auto &pattern : GetIniStringMultipleKeys(L"Include", L"exclude_recursive")) {
		if (auto regex = glob_to_regex(pattern))
			exclude.emplace_back(regex);
	}

	do {
		// To safely allow included files to include more files, we
		// transfer the includes we currently know about into a
		// separate data structure and remove them from the global
		// ini_sections data structure. Then, after parsing more
		// included files anything new in the ini_sections data
		// will be included from one of the newly parsed files. We
		// repeat this process until no more include files appear.
		lower = ini_sections.lower_bound(wstring(L"Include"));
		upper = prefix_upper_bound(ini_sections, wstring(L"Include"));
		include_sections.clear();
		include_sections.insert(lower, upper);
		ini_sections.erase(lower, upper);

		for (i = include_sections.begin(); i != include_sections.end(); i++) {
			section_id = &i->first;
			LogInfo("[%S]\n", section_id->c_str());

			namespace_path = ini_section_directory(&i->second);
			section = &i->second.kv_vec;

			for (entry = section->begin(); entry < section->end(); entry++) {
				key = &entry->first;
				val = &entry->second;

				LogInfo("  %S=%S\n", key->c_str(), val->c_str());

				rel_path = namespace_path + *val;

				// This is not a strong protection against including the same file multiple times,
				// but it is intended to ensure that this do while loop will eventually terminate.
				if (seen.count(rel_path)) {
					IniWarningW(L"File included multiple times: %ls\n - [%ls]\n", rel_path.c_str(), section_id->c_str());
					continue;
				}

				seen.insert(rel_path);

				switch (key->size())
				{
				case 7: // include
					if (!wcscmp(key->c_str(), L"include")) {
						ini_path = wstring(migoto_path) + rel_path;
						ParseNamespacedIniFile(ini_path.c_str(), &rel_path);
						continue;
					}
					break;

				case 11: // user_config
					if (!wcscmp(key->c_str(), L"user_config")) {
						// Handled below
						continue;
					}
					break;

				case 17: // include_recursive / exclude_recursive
					if (key->c_str()[0] == L'i') {
						if (!wcscmp(key->c_str(), L"include_recursive")) {
							ParseIniFilesRecursive(migoto_path, rel_path, exclude, included_files);
							continue;
						}
					}
					else if (key->c_str()[0] == L'e') {
						if (!wcscmp(key->c_str(), L"exclude_recursive")) {
							// Handled above
							continue;
						}
					}
					break;
				}

				IniWarningW(L"Unrecognised entry: %ls=%ls\n - [%ls] @ [%ls]\n",
					key->c_str(), val->c_str(), section_id->c_str(), namespace_path.c_str());
			}
		}
	} while (!include_sections.empty());
}

// The settings a config reload could not save, parsed in place of the stale file
static std::optional<std::string> unsaved_user_config;

static void ParsePersistentSettings()
{
	if (unsaved_user_config) {
		std::wistringstream stream(from_utf8(*unsaved_user_config));
		ParseIniStream(&stream, &G->user_config, G->user_config.c_str());
		return;
	}

	DWORD attrib = GetFileAttributes(G->user_config.c_str());
	if (attrib == INVALID_FILE_ATTRIBUTES)
		return;
	ParseNamespacedIniFile(G->user_config.c_str(), &G->user_config);
}

bool starts_with_any(const std::wstring& str, const std::unordered_set<std::wstring>& prefixes)
{
	return std::any_of(prefixes.begin(), prefixes.end(),
		[&](const std::wstring& prefix) {
			return str.starts_with(prefix);
		});
}

static void RegisterPresetKeyBindings()
{
	KeyOverrideType type;
	shared_ptr<KeyOverrideBase> preset;
	int delay, release_delay;
	IniSections::iterator lower, upper, i;
	vector<wstring> keys;
	vector<wstring> back;
	const wstring &module_dir = migoto_directory();
	const wstring dll_dir = module_dir.empty() ? wstring() : full_path_name(module_dir);

	lower = ini_sections.lower_bound(wstring(L"Key"));
	upper = prefix_upper_bound(ini_sections, wstring(L"Key"));

	for (i = lower; i != upper; i++) {
		IniSectionScope scope(*i);
		const wchar_t *id = i->first.c_str();

		LogInfo("[%S]\n", id);

		keys = GetIniStringMultipleKeys(id, L"Key");
		back = GetIniStringMultipleKeys(id, L"Back");
		if (keys.empty() && back.empty()) {
			IniWarningW(L"Missing Key=\n - [%ls]\n", id);
			continue;
		}

		type = GetIniEnumClass(id, L"type", KeyOverrideType::ACTIVATE, NULL, KeyOverrideTypeNames);

		delay = GetIniInt(id, L"delay", 0, NULL);
		release_delay = GetIniInt(id, L"release_delay", 0, NULL);

		// Only keys declared by INIs from "recursive_includes" paths should be disabled by "input_disable_mode = mods".
		const wstring &ini_path = ini_section_path(i->second);
		bool is_mod = starts_with_any(ini_path, recursive_includes);
		InputDisableScope input_disable_scope = is_mod ? InputDisableScope::MODS : InputDisableScope::ALL;

		shared_ptr<vector<wstring>> toggle_lock_directories;
		if (!dll_dir.empty() && !ini_path.empty()) {
			// The user config keeps its open path. Included INI paths are relative to the DLL.
			wstring path = full_path_name(ini_path == G->user_config ? ini_path : dll_dir + ini_path);
			if (path.size() > dll_dir.size() && CompareStringOrdinal(path.c_str(), (int)dll_dir.size(),
					dll_dir.c_str(), (int)dll_dir.size(), TRUE) == CSTR_EQUAL) {
				for (size_t slash = path.rfind(L'\\'); slash != wstring::npos && slash > dll_dir.size();
						slash = path.rfind(L'\\', slash - 1)) {
					if (!toggle_lock_directories)
						toggle_lock_directories = make_shared<vector<wstring>>();
					toggle_lock_directories->push_back(path.substr(dll_dir.size(), slash - dll_dir.size()));
				}
			}
		}

		if (type == KeyOverrideType::CYCLE) {
			shared_ptr<KeyOverrideCycle> cycle_preset = make_shared<KeyOverrideCycle>();
			shared_ptr<KeyOverrideCycleBack> cycle_back = make_shared<KeyOverrideCycleBack>(cycle_preset);
			preset = cycle_preset;
			for (wstring key : back)
				RegisterKeyBinding(L"Back", key.c_str(), cycle_back, 0, delay, release_delay, input_disable_scope, toggle_lock_directories);
		} else {
			preset = make_shared<KeyOverride>(type);
		}

		preset->ParseIniSection(id);
		DesktopChannelRegisterKeyBinding(i->first, ini_path, type, keys, back, toggle_lock_directories, preset);

		for (wstring key : keys)
			RegisterKeyBinding(L"Key", key.c_str(), preset, 0, delay, release_delay, input_disable_scope, toggle_lock_directories);
	}
}

static void EnumeratePresetOverrideSections()
{
	wstring preset_id;
	IniSections::iterator lower, upper, i;

	presetOverrides.clear();

	lower = ini_sections.lower_bound(wstring(L"Preset"));
	upper = prefix_upper_bound(ini_sections, wstring(L"Preset"));

	for (i = lower; i != upper; i++) {
		const wchar_t *id = i->first.c_str();

		// Convert to lower case
		preset_id = id;
		std::transform(preset_id.begin(), preset_id.end(), preset_id.begin(), ::towlower);

		// Construct a preset in the global list:
		presetOverrides[preset_id];
	}
}

static void ParsePresetOverrideSections()
{
	PresetOverrideMap::iterator i;
	PresetOverride *preset;

	for (i = begin(presetOverrides); i != end(presetOverrides); i++) {
		IniSectionScope scope(i->first);
		const wchar_t *id = i->first.c_str();
		preset = &i->second;

		LogInfo("[%S]\n", id);

		// Read parameters from ini
		preset->ParseIniSection(id);
		preset->unique_triggers_required = GetIniInt(id, L"unique_triggers_required", 0, NULL);
	}
}

static const char* type_to_format(float type)
{
	return "%f%n";
}

static const char* type_to_format(unsigned int type)
{
	return "%u%n";
}

static const char* type_to_format(signed int type)
{
	return "%i%n";
}

static const char* type_to_format(unsigned short type)
{
	return "%hu%n";
}

static const char* type_to_format(signed short type)
{
	return "%hi%n";
}

static const char* type_to_format(unsigned char type)
{
	return "%hhu%n";
}

static const char* type_to_format(signed char type)
{
	return "%hhi%n";
}

template <typename T>
static std::vector<T> string_to_typed_array(std::istringstream *tokens)
{
	std::string token;
	std::vector<T> list;
	T val = 0;
	int ret, len;
	unsigned uval;

	while (std::getline(*tokens, token, ' ')) {
		if (token.empty())
			continue;

		ret = sscanf_s(token.c_str(), "0x%x%n", &uval, &len);
		if (ret != 0 && ret != EOF && len == token.length()) {
			// Reinterpret the 32bit unsigned integer as whatever
			// type we are supposed to be returning.
			// Classic endian bug: This conversion only works in
			// little-endian when converting to a smaller type
			list.push_back(*(T*)&uval);
			continue;
		}

		ret = sscanf_s(token.c_str(), type_to_format(val), &val, &len);
		if (ret != 0 && ret != EOF && len == token.length()) {
			list.push_back(val);
			continue;
		}

		IniWarningW(L"String-to-typed-array parse error: %S\n", token.c_str());
	}

	return list;
}

template <typename T>
static void ConstructInitialData(CustomResource *custom_resource, std::istringstream *tokens)
{
	std::vector<T> vals;

	vals = string_to_typed_array<T>(tokens);

	// We use malloc() here because the custom resource may realloc() the
	// buffer to the correct size when substantiating:
	custom_resource->initial_data_size = sizeof(T) * vals.size();
	custom_resource->initial_data = malloc(custom_resource->initial_data_size);
	if (!custom_resource->initial_data) {
		IniWarning("ERROR allocating initial data\n");
		return;
	}

	memcpy(custom_resource->initial_data, vals.data(), custom_resource->initial_data_size);
}


static void ConstructInitialDataNorm(CustomResource *custom_resource, std::istringstream *tokens, int bytes, bool snorm)
{
	std::vector<float> vals;
	union {
		void *union_buf;
		unsigned short *unorm16_buf;
		signed short *snorm16_buf;
		unsigned char *unorm8_buf;
		signed char *snorm8_buf;
	};
	unsigned i;
	float val;

	vals = string_to_typed_array<float>(tokens);

	// We use malloc() here because the custom resource may realloc() the
	// buffer to the correct size when substantiating:
	custom_resource->initial_data_size = bytes * vals.size();
	custom_resource->initial_data = malloc(custom_resource->initial_data_size);
	if (!custom_resource->initial_data) {
		IniWarning("ERROR allocating initial data\n");
		return;
	}

	union_buf = custom_resource->initial_data;

	for (i = 0; i < vals.size(); i++) {
		val = vals[i];

		if (isnan(val)) {
			IniWarning("Special value unsupported as normalized integer: %f\n", val);
			val = 0;
		} else if (snorm) {
			if (val < -1.0 || val > 1.0)
				IniWarning("Value out of [-1, +1] range: %f\n", val);
			val = max(min(val, 1.0f), -1.0f);
		} else {
			if (val < 0.0 || val > 1.0)
				IniWarning("Value out of [0, +1] range: %f\n", val);
			val = max(min(val, 1.0f), 0.0f);
		}

		if (bytes == 2) {
			if (snorm)
				snorm16_buf[i] = (signed short)(val * 0x7fff);
			else
				unorm16_buf[i] = (unsigned short)(val * 0xffff);
		} else {
			if (snorm)
				snorm8_buf[i] = (signed char)(val * 0x7f);
			else
				unorm8_buf[i] = (unsigned char)(val * 0xff);
		}
	}
}

static void ConstructInitialDataString(CustomResource *custom_resource, std::string *data)
{
	// Currently this requires a byte array format, though we could
	// possibly add utf32 (... or the worst-of-all-worlds utf16) in the
	// future to support text shaders with international character support.
	// The format cannot currently be specified inline, though we will
	// allow it to be implied if not specified.
	switch(custom_resource->override_format) {
	case (DXGI_FORMAT)-1:
		custom_resource->format = DXGI_FORMAT_R8_UINT;
		// Fall through
	case DXGI_FORMAT_R8_UINT:
	case DXGI_FORMAT_R8_SINT:
		custom_resource->initial_data_size = data->length() - 2;
		custom_resource->initial_data = malloc(custom_resource->initial_data_size);
		if (!custom_resource->initial_data) {
			IniWarning("ERROR allocating initial data\n");
			return;
		}
		memcpy(custom_resource->initial_data, data->c_str() + 1, custom_resource->initial_data_size);
		return;
	default:
		IniWarning("Unsupported format for specifying initial data as text\n");
		return;
	}
}

static void ParseResourceInitialData(CustomResource *custom_resource, const wchar_t *section)
{
	std::string setting, token;
	int format_size = 0;
	int format_type = 0;
	DXGI_FORMAT format;

	if (!GetIniStringAndLog(section, L"data", NULL, &setting))
		return;

	std::istringstream tokens(setting);

	switch (custom_resource->override_type) {
		case CustomResourceType::BUFFER:
		case CustomResourceType::STRUCTURED_BUFFER:
		case CustomResourceType::RAW_BUFFER:
			break;
		default:
			IniWarningW(L"Initial data currently only supported on buffers\n - [%ls]\n", section);
			// TODO: Support Textures as well (remember to fill out row/depth pitch)
			return;
	}

	if (!custom_resource->filename.empty()) {
		IniWarningW(L"Initial data and filename cannot be used together\n - [%ls]\n", section);
		return;
	}

	// Check for text data:
	if (setting.length() >= 2 && setting.front() == '"' && setting.back() == '"')
		return ConstructInitialDataString(custom_resource, &setting);

	// The format can be specified inline as the first entry in the data
	// line, or separately as its own setting. Specifying it inline is
	// mostly intended for structured buffers, where the resource doesn't
	// have one format, but we might still want to specify initial data,
	// and we will need a format for that. Later we might expand this to
	// allow formats to be specified elsewhere in the data line to switch
	// parsing formats on the fly for more complex structured buffers.
	// e.g. data = R32_FLOAT 1 2 3 4
	std::getline(tokens, token, ' ');
	format = ParseFormatString(token.c_str(), false);
	if (format == (DXGI_FORMAT)-1) {
		format = custom_resource->override_format;
		tokens.seekg(0);
	}

	switch (format) {
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R32G32B32_FLOAT:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R32_FLOAT:
		ConstructInitialData<float>(custom_resource, &tokens);
		break;

	case DXGI_FORMAT_R32G32B32A32_UINT:
	case DXGI_FORMAT_R32G32B32_UINT:
	case DXGI_FORMAT_R32G32_UINT:
	case DXGI_FORMAT_R32_UINT:
		ConstructInitialData<unsigned int>(custom_resource, &tokens);
		break;

	case DXGI_FORMAT_R32G32B32A32_SINT:
	case DXGI_FORMAT_R32G32B32_SINT:
	case DXGI_FORMAT_R32G32_SINT:
	case DXGI_FORMAT_R32_SINT:
		ConstructInitialData<signed int>(custom_resource, &tokens);
		break;

	// TODO: 16-bit floats:
	// case DXGI_FORMAT_R16G16B16A16_FLOAT:
	// case DXGI_FORMAT_R16G16_FLOAT:
	// case DXGI_FORMAT_R16_FLOAT:
	// 	break;

	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_D16_UNORM:
	case DXGI_FORMAT_R16_UNORM:
		ConstructInitialDataNorm(custom_resource, &tokens, 2, false);
		break;

	case DXGI_FORMAT_R16G16B16A16_SNORM:
	case DXGI_FORMAT_R16G16_SNORM:
	case DXGI_FORMAT_R16_SNORM:
		ConstructInitialDataNorm(custom_resource, &tokens, 2, true);
		break;

	case DXGI_FORMAT_R16G16B16A16_UINT:
	case DXGI_FORMAT_R16G16_UINT:
	case DXGI_FORMAT_R16_UINT:
		ConstructInitialData<unsigned short>(custom_resource, &tokens);
		break;

	case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R16G16_SINT:
	case DXGI_FORMAT_R16_SINT:
		ConstructInitialData<signed short>(custom_resource, &tokens);
		break;

	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_A8_UNORM:
	case DXGI_FORMAT_R8G8_B8G8_UNORM:
	case DXGI_FORMAT_G8R8_G8B8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	// TODO: Not positive if I want to auto-expand the unused field to 0,
	// or parse it like the A8 versions. Putting off the decision:
	//	case DXGI_FORMAT_B8G8R8X8_UNORM:
	//	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		ConstructInitialDataNorm(custom_resource, &tokens, 1, false);
		break;

	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R8_SNORM:
		ConstructInitialDataNorm(custom_resource, &tokens, 1, true);
		break;

	case DXGI_FORMAT_R8G8B8A8_UINT:
	case DXGI_FORMAT_R8G8_UINT:
	case DXGI_FORMAT_R8_UINT:
		ConstructInitialData<unsigned char>(custom_resource, &tokens);
		break;

	case DXGI_FORMAT_R8G8B8A8_SINT:
	case DXGI_FORMAT_R8G8_SINT:
	case DXGI_FORMAT_R8_SINT:
		ConstructInitialData<signed char>(custom_resource, &tokens);
		break;

	// TODO: case DXGI_FORMAT_R1_UNORM:

	default:
		IniWarningW(L"Unsupported format %S for specifying initial data\n - [%ls]\n", token.c_str(), section);
		return;
	}
}

static void ParseResourceSamplerState(CustomResource *custom_resource, const wchar_t *section);
static void ParseResourceVideo(CustomResource *custom_resource, const wchar_t *section);

static CustomResource* ParseResourceSection(const wchar_t* section_name, const wchar_t* resource_id_suffix,
		const std::unordered_set<wstring> &included_files)
{
	wchar_t setting[MAX_PATH];

	wstring resource_id(section_name);
	if (resource_id_suffix != nullptr) {
		resource_id += L"_";
		resource_id += resource_id_suffix;
	}

	// Convert section name to lower case so our keys will be consistent in the unordered_map:
	std::transform(resource_id.begin(), resource_id.end(), resource_id.begin(), ::towlower);

	// Empty Resource sections are valid (think of them as a
	// sort of variable declaration), so explicitly construct a
	// CustomResource for each one. Use the [] operator so the
	// default constructor will be used:
	CustomResource* custom_resource = &customResources[resource_id];
	custom_resource->name = resource_id;
	custom_resource->pool_index = -2;

	custom_resource->max_copies_per_frame = GetIniInt(section_name, L"max_copies_per_frame", 0, NULL);

	if (GetIniStringAndLog(section_name, L"filename", 0, setting, MAX_PATH)) {
		// If this section was not in the main d3dx.ini, look
		// for a file relative to the config it came from
		// first, then try relative to the 3DMigoto directory:
		wstring path;
		const wstring namespace_path = ini_section_directory(IniSectionScope::find(section_name));
		if (ResolveConfigFilePath(namespace_path, setting, &path, &included_files))
			custom_resource->filename = path;
		else
			LogOverlay(LOG_DIRE, "ParseResourceSection: cannot find the 3DMigoto directory\n");
	}

	custom_resource->override_type = GetIniEnumClass(section_name, L"type", CustomResourceType::INVALID, NULL, CustomResourceTypeNames);

	if (custom_resource->override_type == CustomResourceType::SAMPLER_STATE) {
		if (resource_id_suffix) {
			IniWarningW(L"type = SamplerState is only supported in [Resource] sections\n - [%ls]\n", section_name);
			custom_resource->override_type = CustomResourceType::INVALID;
		} else {
			if (!custom_resource->filename.empty()) {
				IniWarningW(L"A SamplerState cannot be loaded from a file, filename ignored\n - [%ls]\n", section_name);
				custom_resource->filename.clear();
			}
			ParseResourceSamplerState(custom_resource, section_name);
			return custom_resource;
		}
	}

	if (custom_resource->override_type == CustomResourceType::VIDEO) {
		if (resource_id_suffix) {
			IniWarningW(L"type = Video is only supported in [Resource] sections\n - [%ls]\n", section_name);
			custom_resource->override_type = CustomResourceType::INVALID;
		} else {
			ParseResourceVideo(custom_resource, section_name);
			return custom_resource;
		}
	}

	if (GetIniString(section_name, L"format", 0, setting, MAX_PATH)) {
		custom_resource->override_format = ParseFormatString(setting, true);
		if (custom_resource->override_format == (DXGI_FORMAT)-1) {
			IniWarningW(L"Unknown format \"%ls\"\n - [%ls]\n", setting, section_name);
		} else {
			LogInfo("  format=%s\n", TexFormatStr(custom_resource->override_format));
		}
	}

	custom_resource->override_color_space = GetIniEnumClass(section_name, L"color_space", CustomColorSpace::DEFAULT, NULL, CustomColorSpaceNames);
	custom_resource->override_width = GetIniInt(section_name, L"width", -1, NULL);
	custom_resource->override_height = GetIniInt(section_name, L"height", -1, NULL);
	custom_resource->override_depth = GetIniInt(section_name, L"depth", -1, NULL);
	custom_resource->override_mips = GetIniInt(section_name, L"mips", -1, NULL);
	custom_resource->override_array = GetIniInt(section_name, L"array", -1, NULL);
	custom_resource->override_msaa = GetIniInt(section_name, L"msaa", -1, NULL);
	custom_resource->override_msaa_quality = GetIniInt(section_name, L"msaa_quality", -1, NULL);
	custom_resource->override_byte_width = GetIniInt(section_name, L"byte_width", -1, NULL);
	custom_resource->override_stride = GetIniInt(section_name, L"stride", -1, NULL);

	custom_resource->width_multiply = GetIniFloat(section_name, L"width_multiply", 1.0f, NULL);
	custom_resource->height_multiply = GetIniFloat(section_name, L"height_multiply", 1.0f, NULL);

	if (GetIniStringAndLog(section_name, L"bind_flags", 0, setting, MAX_PATH)) {
		custom_resource->override_bind_flags = parse_enum_option_string<const wchar_t*, CustomResourceBindFlags, wchar_t*>
			(CustomResourceBindFlagNames, setting, NULL);
	}

	if (GetIniStringAndLog(section_name, L"misc_flags", 0, setting, MAX_PATH)) {
		custom_resource->override_misc_flags = parse_enum_option_string<const wchar_t*, ResourceMiscFlags, wchar_t*>
			(ResourceMiscFlagNames, setting, NULL);
	}

	ParseResourceInitialData(custom_resource, section_name);

	return custom_resource;
}

static CustomResourcePool* ParseResourcePoolSection(const wchar_t* section_name, const std::unordered_set<wstring> &included_files)
{
	int pool_size = GetIniInt(section_name, L"pool_size", 1, NULL);

	if (pool_size < 1)
		return nullptr;

	wstring pool_id = section_name;
	std::transform(pool_id.begin(), pool_id.end(), pool_id.begin(), ::towlower);

	CustomResourcePool* pool = &customResourcePools[pool_id];

	pool->name = pool_id;

	pool->index_type = GetIniEnumClass(section_name, L"pool_index_type", PoolIndexType::RING, NULL, PoolIndexTypeNames);
	pool->lazy_initialization = GetIniBool(section_name, L"pool_lazy_initialization", true, NULL);
	pool->element_type_switch_reset = GetIniBool(section_name, L"pool_element_type_switch_reset", true, NULL);
	pool->allocate_slot_on_missing = GetIniBool(section_name, L"pool_allocate_slot_on_missing", false, NULL);
	
	int expiration_timeout_frames = GetIniInt(section_name, L"pool_expiration_timeout_frames", -1, NULL);
	if (expiration_timeout_frames >= 0)
		pool->expiration_timeout_frames = (unsigned)expiration_timeout_frames;
	pool->reset_expired_elements = GetIniBool(section_name, L"pool_expiration_reset_elements", true, NULL);
	pool->read_refreshes_expiration = GetIniBool(section_name, L"pool_expiration_refresh_on_read", false, NULL);
	
	int spatial_radius = GetIniInt(section_name, L"pool_spatial_radius", 1, NULL);
	if (spatial_radius < 1) {
		IniWarningW(L"Specified spatial radius \"%d\" is below minimum \"1\".\n - [%ls]\n", spatial_radius, pool->name.c_str());
		spatial_radius = 1;
	}
	pool->spatial_radius = spatial_radius;

	pool->resource_template = ParseResourceSection(section_name, L"template", included_files);

	pool->resource_template->pool = pool;
	pool->resource_template->pool_index = -1;

	bool persist_variables = GetIniBool(section_name, L"pool_persist_variables", false, NULL);
	if (persist_variables && pool->index_type != PoolIndexType::RING) {
		persist_variables = false;
		IniWarningW(L"Pool variables persistence is not supported for \"%ls\" index type (\"ring\" index only feature).\n - [%ls]\n",
			lookup_enum_name(PoolIndexTypeNames, pool->index_type), pool->name.c_str());
	}

	pool->variable_template = std::make_unique<CommandListVariable> (
		pool_id + L"_template",
		GetIniFloat(section_name, L"pool_variable_default_value", 0, NULL),
		persist_variables ? VariableFlags::PERSIST : VariableFlags::NONE
	);

	// Persistent pool variables of a file that overrode its namespace get
	// a second d3dx_user.ini key derived from the file path, like globals
	// declared in [Constants] (see persistent_variable_key):
	if (persist_variables && get_section_path_keyed_name_lower(section_name, &pool->persist_path_name))
		custom_resource_pool_path_keys[pool->persist_path_name] = pool;

	pool->Initialize(pool_size);

	return pool;
}

static ModAudio::Settings ParseAudioSettings()
{
	ModAudio::Settings settings;
	settings.enabled = GetIniBool(L"Audio", L"enabled", true, nullptr);
	settings.volume = GetIniFloat(L"Audio", L"master_volume", 1, nullptr);
	if (!std::isfinite(settings.volume) || settings.volume < 0 || settings.volume > 1) {
		IniWarningW(L"Invalid [Audio] master_volume\n");
		settings.volume = 1;
	}
	settings.voices = std::clamp(GetIniInt(L"Audio", L"max_voices", 32, nullptr), 1, 256);
	settings.cache_bytes = size_t(std::clamp(GetIniInt(L"Audio", L"cache_limit_mb", 64, nullptr), 1, 4096)) << 20;

	return settings;
}

static void ParseSoundSections(ModAudio::Settings settings, const std::unordered_set<wstring> &included_files,
		std::vector<IniSections::iterator> &sections)
{
	using namespace ModAudio;
	std::vector<Sound> sounds;
	for (auto it = ini_sections.lower_bound(L"Sound"), end = prefix_upper_bound(ini_sections, L"Sound"); it != end; ++it)
		sections.push_back(it);
	for (auto it : sections) {
		IniSectionScope scope(it->first);
		auto section = it->first.c_str();
		const auto &values = it->second.kv_map;
		auto value = [&](const wchar_t *key) {
			auto pos = values.find(key);
			return pos == values.end() ? wstring() : pos->second;
		};
		Sound sound;
		auto file = value(L"filename");
		auto extension = std::filesystem::path(file).extension().wstring();
		if (file.empty() || file.find(L':') != wstring::npos || file.front() == L'\\' || file.front() == L'/' ||
				(_wcsicmp(extension.c_str(), L".wav") && _wcsicmp(extension.c_str(), L".mp3")) ||
				!ResolveConfigFilePath(ini_section_directory(&it->second), file.c_str(), &sound.path, &included_files)) {
			IniWarningW(L"Expected a relative MP3 or WAV filename in [%ls]\n", section);
			continue;
		}
		sound.loop = GetIniBool(section, L"loop", false, nullptr);
		if (!_wcsnicmp(section, L"Resource", 8)) {
			sound.compatible = true;
			sound.preload = true;
			sound.once_per_frame = false;
			sound.fade_ms = GetIniFloat(section, L"fade_ms", 60, nullptr);
			sound.retrigger = sound.loop ? Retrigger::Ignore : Retrigger::Overlap;
			sound.instances = UINT_MAX;
			if (!std::isfinite(sound.fade_ms) || sound.fade_ms < 0) {
				IniWarningW(L"Invalid fade_ms in [%ls]\n", section);
				continue;
			}
			RegisterSound(it->first, (unsigned)sounds.size(), {}, it->second.ini_namespace, {}, {});
			sounds.push_back(std::move(sound));
			continue;
		}
		static EnumName_t<const wchar_t *, Trigger> triggers[] = {
			{L"rising", Trigger::Rising}, {L"falling", Trigger::Falling},
			{L"change", Trigger::Change}, {L"while_true", Trigger::WhileTrue}, {}
		};
		static EnumName_t<const wchar_t *, Retrigger> policies[] = {
			{L"ignore", Retrigger::Ignore}, {L"restart", Retrigger::Restart}, {L"overlap", Retrigger::Overlap}, {}
		};
		bool has_trigger, has_policy;
		sound.trigger = GetIniEnumClass(section, L"trigger", Trigger::Rising, &has_trigger, triggers);
		sound.retrigger = GetIniEnumClass(section, L"retrigger", Retrigger::Ignore, &has_policy, policies);
		if ((!has_trigger && values.contains(L"trigger")) || (!has_policy && values.contains(L"retrigger")))
			continue;
		auto level = [&](const wchar_t *key, float &literal, wstring &expression) {
			if (!values.contains(key))
				return true;
			expression = value(key);
			float number;
			if (TryParseFloatLiteral(expression, number)) {
				literal = number;
				expression.clear();
				return std::isfinite(number);
			}
			std::transform(expression.begin(), expression.end(), expression.begin(), ::towlower);
			return !expression.empty();
		};
		wstring volume, rate;
		int fade_in = GetIniInt(section, L"fade_in_ms", 0, nullptr);
		int fade_out = GetIniInt(section, L"fade_out_ms", 0, nullptr);
		int smooth = GetIniInt(section, L"smooth_ms", 0, nullptr);
		sound.preload = GetIniBool(section, L"preload", false, nullptr);
		sound.once_per_frame = GetIniBool(section, L"once_per_frame", true, nullptr);
		sound.play_on_load = GetIniBool(section, L"play_on_load", false, nullptr);
		int instances = GetIniInt(section, L"max_instances", 4, nullptr);
		int cooldown = GetIniInt(section, L"cooldown", 0, nullptr);
		auto condition = value(L"condition");
		std::transform(condition.begin(), condition.end(), condition.begin(), ::towlower);
		if (!level(L"volume", sound.levels.volume, volume) || !level(L"rate", sound.levels.rate, rate) ||
				sound.levels.volume < 0 || sound.levels.volume > 4 || fade_in < 0 || fade_out < 0 || smooth < 0 ||
				instances <= 0 || cooldown < 0 ||
				(sound.loop && sound.retrigger == Retrigger::Overlap) ||
				(condition.empty() && (has_trigger || values.contains(L"condition"))) ||
				!RegisterSound(it->first, (unsigned)sounds.size(), condition, it->second.ini_namespace, volume, rate)) {
			IniWarningW(L"Invalid sound settings or condition in [%ls]\n", section);
			continue;
		}
		sound.dynamic = !volume.empty() || !rate.empty();
		sound.fade_in = fade_in;
		sound.fade_out = fade_out;
		sound.smooth = smooth;
		sound.instances = instances;
		sound.cooldown = cooldown;
		sounds.push_back(std::move(sound));
	}
	Configure(settings, std::move(sounds));
}

static void ParseResourceSections(const std::unordered_set<wstring> &included_files, ModAudio::Settings audio_settings)
{
	// Edges point at entries of the maps cleared below:
	ClearDeferredBindFlags();
	customResourcePools.clear();
	custom_resource_pool_path_keys.clear();
	customResources.clear();
	ReleaseSharedFileResources();

	IniSections::iterator lower = ini_sections.lower_bound(wstring(L"Pool"));
	IniSections::iterator upper = prefix_upper_bound(ini_sections, wstring(L"Pool"));

	for (IniSections::iterator i = lower; i != upper; i++) {
		IniSectionScope scope(*i);
		const wstring &section_name = i->first;

		LogInfoW(L"[%s]\n", section_name.c_str());

		ParseResourcePoolSection(section_name.c_str(), included_files);
	}

	std::vector<IniSections::iterator> sounds;
	lower = ini_sections.lower_bound(wstring(L"Resource"));
	upper = prefix_upper_bound(ini_sections, wstring(L"Resource"));

	for (IniSections::iterator i = lower; i != upper; i++) {
		IniSectionScope scope(*i);
		const wstring &section_name = i->first;

		LogInfoW(L"[%s]\n", section_name.c_str());

		auto type = i->second.kv_map.find(L"type");
		if (type != i->second.kv_map.end() && !_wcsicmp(type->second.c_str(), L"sound"))
			sounds.push_back(i);
		else
			ParseResourceSection(section_name.c_str(), nullptr, included_files);
	}
	ParseSoundSections(audio_settings, included_files, sounds);
}

static ResourceFilter* ParseFilterSection(const wchar_t* section_name)
{
	wchar_t setting[MAX_PATH];

	wstring filter_id(section_name);

	// Convert section name to lower case so our keys will be consistent in the unordered_map:
	std::transform(filter_id.begin(), filter_id.end(), filter_id.begin(), ::towlower);

	ResourceFilter* filter = &resourceFilters[filter_id];
	filter->name = filter_id;

	if (GetIniString(section_name, L"match_format", 0, setting, MAX_PATH)) {
		filter->match_format = ParseFormatString(setting, true);
		if (filter->match_format == (DXGI_FORMAT)-1) {
			IniWarningW(L"Unknown match_format \"%ls\"\n - [%ls]\n", setting, section_name);
		}
		else {
			LogInfo("  match_format=%s\n", TexFormatStr(filter->match_format));
			filter->is_empty = false;
		}
	}

	const auto *fingerprint = GetIniWstring(section_name, L"match_fingerprint");
	const auto *distance = GetIniWstring(section_name, L"match_distance");
	if (fingerprint || distance) {
		if (fingerprint)
			filter->match_fingerprint = TextureFingerprint::parse(*fingerprint);
		if (distance) {
			if (distance->empty() || distance->find_first_not_of(L"0123456789") != wstring::npos)
				filter->match_distance = -1;
			else
				filter->match_distance = int(wcstol(distance->c_str(), nullptr, 10));
		} else if (filter->match_fingerprint) {
			filter->match_distance = filter->match_fingerprint->default_distance();
		}
		if (!filter->match_fingerprint || filter->match_distance < 0 ||
			filter->match_distance > int(TextureFingerprint::max_distance) ||
			GetIniWstring(section_name, L"match_dhash") || GetIniWstring(section_name, L"match_confidence") ||
			filter->match_format == DXGI_FORMAT(-1)) {
			IniWarningW(L"Invalid fingerprint filter or incompatible dHash settings\n - [%ls]\n", section_name);
			filter->match_distance = -1;
		}
		filter->is_empty = false;
		return filter;
	}

	bool found = false;
	filter->match_dhash = GetIniHash(section_name, L"match_dhash", 0, &found);
	if (found)
		filter->is_empty = false;

	filter->match_confidence = GetIniFloat(section_name, L"match_confidence", 0.75f, &found);
	filter->match_confidence = min(max(0.0f, filter->match_confidence), 1.0f);
	if (found)
		filter->is_empty = false;

	return filter;
}

static void ParseFilterSections()
{
	resourceFilters.clear();

	IniSections::iterator lower = ini_sections.lower_bound(wstring(L"Filter"));
	IniSections::iterator upper = prefix_upper_bound(ini_sections, wstring(L"Filter"));

	for (IniSections::iterator i = lower; i != upper; i++) {
		IniSectionScope scope(*i);
		const wstring &section_name = i->first;

		LogInfoW(L"[%s]\n", section_name.c_str());

		ParseFilterSection(section_name.c_str());
	}
}

static bool ParseCommandListLine(const wchar_t *ini_section,
		const wchar_t *lhs, wstring *rhs, wstring *raw_line,
		CommandList *command_list,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	if (ParseCommandListVariableAssignment(ini_section, lhs, rhs, raw_line, command_list, pre_command_list, post_command_list, ini_namespace))
		return true;

	if (raw_line && !explicit_command_list &&
		ParseCommandListFlowControl(ini_section, raw_line, pre_command_list, post_command_list, ini_namespace))
		return true;

	if (ParseCommandListGeneralCommands(ini_section, lhs, rhs, explicit_command_list, pre_command_list, post_command_list, ini_namespace))
		return true;

	if (ParseCommandListIniParamOverride(ini_section, lhs, rhs, command_list, ini_namespace))
		return true;

	if (ParseCommandListResourceCopyTargetDirective(ini_section, lhs, rhs, command_list, ini_namespace))
		return true;

	if (ParseCommandListResourceFilterTargetDirective(ini_section, lhs, rhs, command_list, ini_namespace))
		return true;

	return false;
}

static bool ParseCommandListLine(const wchar_t *ini_section,
		const wchar_t *lhs, const wchar_t *rhs, wstring *raw_line,
		CommandList *command_list,
		const wstring *ini_namespace)
{
	wstring srhs = wstring(rhs);

	return ParseCommandListLine(ini_section, lhs, &srhs, raw_line, command_list, command_list, NULL, NULL, ini_namespace);
}

static void WarnBindConflict(BindHazardTracker &tracker, CommandList *command_list, size_t old_count,
		const wchar_t *section, const wstring &ini_namespace)
{
	if (command_list->commands.size() <= old_count)
		return;

	std::optional<BindConflict> conflict = tracker.OnCommand(*command_list->commands.back());
	if (!conflict)
		return;

	IniWarningW(L"%ls bound as input %ls and output %ls, the input bind will be dropped\n - [%ls] @ [%ls]\n",
			conflict->resource.c_str(), conflict->input_slot.c_str(), conflict->output_slot.c_str(),
			section, ini_namespace.c_str());
}

// This tries to parse each line in a section in order as part of a command
// list. A list of keys that may be parsed elsewhere can be passed in so that
// it can warn about unrecognised keys and detect duplicate keys that aren't
// part of the command list.
static void ParseCommandList(const wchar_t *id,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wchar_t *const whitelist[], bool register_command_lists=true)
{
	IniSectionVector *section = NULL;
	IniSectionVector::iterator entry;
	wstring *key, *val, *raw_line;
	const wchar_t *key_ptr;
	CommandList *command_list, *explicit_command_list;
	IniSectionSet whitelisted_keys;
	CommandListScope scope;
	BindHazardTracker pre_hazards, post_hazards;
	int i;

	// Safety check to make sure we are keeping the command list section
	// list up to date:
	if (!IsCommandListSection(id)) {
		LogInfoW(L"BUG: ParseCommandList() called on a section not in the CommandListSections list: %s\n", id);
		DoubleBeepExit();
	}

	scope.emplace_front();

	LogDebug("Registering command list: %S\n", id);
	pre_command_list->ini_section = id;
	pre_command_list->post = false;
	pre_command_list->scope = &scope;
	if (register_command_lists)
		registered_command_lists.push_back(pre_command_list);
	if (post_command_list) {
		post_command_list->ini_section = id;
		post_command_list->post = true;
		post_command_list->scope = &scope;
		if (register_command_lists)
			registered_command_lists.push_back(post_command_list);
	}

	GetIniSection(&section, id);
	for (entry = section->begin(); entry < section->end(); entry++) {
		key = &entry->first;
		val = &entry->second;
		raw_line = &entry->raw_line;

		// Convert key + val to lower case since ini files are supposed
		// to be case insensitive:
		std::transform(key->begin(), key->end(), key->begin(), ::towlower);
		std::transform(val->begin(), val->end(), val->begin(), ::towlower);
		std::transform(raw_line->begin(), raw_line->end(), raw_line->begin(), ::towlower);

		// Skip any whitelisted entries that are parsed elsewhere.
		if (whitelist) {
			for (i = 0; whitelist[i]; i++) {
				if (!key->compare(whitelist[i]))
					break;
			}
			if (whitelist[i]) {
				// Entry is whitelisted and will be parsed
				// elsewhere. Sections with command lists are
				// allowed duplicate keys *except for these
				// whitelisted entries*, so check for
				// duplicates here:
				if (!whitelisted_keys.insert(*key).second && !(*key == L"match_fingerprint" && !_wcsnicmp(id, L"Fingerprint", 11)))
					IniWarningW(L"Duplicate non-command list key found: %ls\n - [%ls]\n", key->c_str(), id);

				continue;
			}
		}

		command_list = pre_command_list;
		explicit_command_list = NULL;
		key_ptr = key->c_str();
		if (post_command_list) {
			if (!key->compare(0, 5, L"post ")) {
				key_ptr += 5;
				command_list = post_command_list;
				explicit_command_list = post_command_list;
			} else if (!key->compare(0, 4, L"pre ")) {
				key_ptr += 4;
				explicit_command_list = pre_command_list;
			}
		}

		size_t command_count = command_list->commands.size();

		if (ParseCommandListLine(id, key_ptr, val, raw_line, command_list, explicit_command_list, pre_command_list, post_command_list, &entry->ini_namespace)) {
			LogInfoW(L"  %ls\n", raw_line->c_str());

			if (IsBindHazardBarrier(key_ptr, *raw_line)) {
				pre_hazards.Reset();
				post_hazards.Reset();
			}

			WarnBindConflict(command_list == pre_command_list ? pre_hazards : post_hazards, command_list, command_count, id, entry->ini_namespace);
			continue;
		}

		// Unknown d3dx_user.ini entries warning is handled by ShowUnknownSettingsNotification.
		if (entry->ini_namespace == G->user_config && !G->user_config.empty())
			continue;

		WebUI::InvalidateDeclaration(id);
		IniWarningW(L"Unrecognised entry: %ls\n - [%ls] @ [%ls]\n", raw_line->c_str(), id, entry->ini_namespace.c_str());
	}

	// Don't need the scope objects once parsing is complete. If all
	// if/endifs were balanced correctly we should be back to the initial
	// scope, so warn if we aren't:


	if (std::distance(begin(scope), end(scope)) != 1) {
		IniWarningW(L"Scope unbalanced\n - [%ls]\n", id);
	}

	pre_command_list->scope = NULL;
	if (post_command_list)
		post_command_list->scope = NULL;
}

CommandListVariable* RegisterGlobalVariable(wstring& name, float* fval, VariableFlags flags)
{
	std::pair<CommandListVariables::iterator, bool> inserted = command_list_globals.emplace(name, CommandListVariable{ name, *fval, flags });
	if (!inserted.second) {
		return nullptr;
	}

	if (flags & VariableFlags::PERSIST)
		persistent_variables.emplace_back(&inserted.first->second);

	if (!fval)
		LogInfo("  global %S\n", name.c_str());
	else
		LogInfo("  global %S=%f\n", name.c_str(), *fval);

	return &inserted.first->second;
}

static void ParseConstantsSection()
{
	VariableFlags flags;
	IniSectionVector* section = NULL;
	wstring* key, * val, name;
	const wchar_t* name_pos;
	const wstring* ini_namespace;

	// The naming on this one is historical - [Constants] used to define
	// iniParams that couldn't change, then later we allowed them to be
	// changed by key inputs and this became the initial state, and now
	// this is implemented as a command list run on immediate context
	// creation & config reload, which allows it to be used for any one
	// time initialisation.
	LogInfo("[Constants]\n");

	// We pass this section in two stages - the first pass is only looking
	// for global variable declarations, and the second pass is as any
	// other command list (with one extra flag to tell it not to warn about
	// the "global" keyword). The reason for this is so that a global
	// variable defined in an included config file can be set from the
	// [Constants] section in the main d3dx.ini or potentially another
	// config file (d3dx_user.ini?). This covers cases such as setting the
	// 3dvision2sbs mode, but still ensures that setting the variable will
	// throw an error if 3dvision2sbs.ini was not included.

	command_list_globals.clear();
	persistent_variables.clear();
	persistent_variable_path_keys.clear();
	GetIniSection(&section, L"Constants");

	// Process Globals while Compacting the Vector in-place.
	//
	// Previously each Global was Removed with vector::erase(), which
	// Shifted every Following IniLine and therefore repeatedly Assigned
	// it's Four WStrings. Instead, move each Non-Global Entry down once and
	// Re:Size the Vector after the Pass.
	size_t write_index = 0;

	for (size_t read_index = 0; read_index < section->size(); ++read_index)
	{
		IniLine& entry = (*section)[read_index];

		key = &entry.first;
		val = &entry.second;
		ini_namespace = &entry.ini_namespace;

		// The Variable Name will either be in the Key if this Line
		// also includes an assignment, or in raw_line if it does not:
		if (!key->empty())
			name = *key;
		else
			name = entry.raw_line;

		// Convert Variable Name to Lower Case since Ini Files are
		// supposed to be Case Insensitive:
		for (wchar_t& c : name)
			c = ascii_tolower(c);

		// Globals do not Support Pre/Post since they are Declarations
		// with Static Initialisers where Pre/Post doesn't make sense
		// (and [Constants] doesn't Support them as yet either)

		flags = parse_enum_option_string_prefix<const wchar_t*, VariableFlags>
			(VariableFlagNames, name.c_str(), &name_pos);

		if (!(flags & VariableFlags::GLOBAL))
		{
			// Keep Non-Global Entries in their Original Order.
			// Move instead of Copy so the WStrings are Transferred
			// without Allocating/Copying their Contents.
			if (write_index != read_index)
				(*section)[write_index] = std::move(entry);

			++write_index;
			continue;
		}

		name = name_pos;

		if (!valid_variable_name(name)) {
			IniWarningW(L"Illegal Global Variable Name: \"%ls\"\n - [Constants] @ [%ls]\n", name.c_str(), ini_namespace->c_str());
			continue;
		}

		// Persistent variables declared by a file that overrode its
		// namespace get a second d3dx_user.ini key derived from the
		// file path, so copies of the mod can keep separate values:
		wstring path_name;
		if ((flags & VariableFlags::PERSIST) && entry.ini_path)
			path_name = get_namespaced_var_name_lower(name, entry.ini_path);

		if (!ini_namespace->empty())
			name = get_namespaced_var_name_lower(name, ini_namespace);

		// Initialisation is Optional and Deferred until the Command List is Run.
		// If the Initialiser is Present and Simple.
		float fval = 0.0f;
		if (!val->empty())
		{
			if (!ParseFloatValue(L"Constants", key->c_str(), *val, fval, true, ini_namespace))
				continue;
		}

		CommandListVariable* var = RegisterGlobalVariable(name, &fval, flags);
		if (!var) {
			WebUI::InvalidateDeclaration(name);
			IniWarningW(L"Redeclaration of %ls\n - [Constants] @ [%ls]\n", name.c_str(), ini_namespace->c_str());
			continue;
		}

		if (!path_name.empty()) {
			var->persist_path_name = path_name;
			persistent_variable_path_keys[path_name] = var;
		}

		// Global Entries are Intentionally not Copied into the Compacted
		// Vector, so they will not be Processed during the Second Pass.
	}

	// Remove the Trailing Entries left behind by the Compacting Pass.
	section->erase(section->begin() + write_index, section->end());
}

static const wchar_t *const true_false_overrule[] = {
	L"false", // GetIniBoolIntOrEnum will also accept 0/false/no/off
	L"true", // GetIniBoolIntOrEnum will also accept 1/true/yes/on
	L"overrule", // GetIniBoolIntOrEnum will also accept 2
};

static void check_shaderoverride_duplicates(bool duplicate, const wchar_t *id, ShaderOverride *override, UINT64 hash)
{
	int allow_duplicates;

	// Options to permit ShaderOverride sections with duplicate hashes.
	// This has to be explicitly opted in to and the section names still
	// have to be unique (or namespaced), and Note that you won't get
	// warnings of duplicate settings between the sections, but at least we
	// try not to clobber their values from earlier sections with the
	// defaults.
	allow_duplicates = GetIniBoolIntOrEnum(id, L"allow_duplicate_hash", 0, NULL,
			NULL, true_false_overrule, ARRAYSIZE(true_false_overrule), 0);

	if (allow_duplicates == 2 || override->allow_duplicate_hashes == 2) {
		// Overrule - one section said it doesn't care if any other
		// sections have the same hash. Mostly for use with third party
		// mods where a mod author may not be able to change another
		// mod directly, but has confirmed that the two are ok to work
		// together. Far from perfect since it might allow other actual
		// conflicts to go through unchecked, but a reasonable
		// compromise.
		allow_duplicates = 2;
	} else {
		// Cooperative - all sections sharing the same hash must opt in
		// and will warn if even one section does not. This is intended
		// that scripts will set this flag on any sections they create
		// so that if a user creates a ShaderOverride with the same
		// hash they will get a warning at first, but can choose to
		// allow it so that they can add their own commands without
		// having to merge them with the section from the script,
		// allowing all the auto generated sections to be grouped
		// together. The section names still have to be distinct, which
		// offers protection against scripts adding multiple identical
		// sections if run multiple times.
		allow_duplicates = allow_duplicates && override->allow_duplicate_hashes;
	}

	if (duplicate && !allow_duplicates) {
		IniWarningW(L"Possible Mod Conflict: Duplicate ShaderOverride hash=%16llx\n"
			   "[%ls]\n"
			   "[%ls]\n"
			   "If this is intentional, add allow_duplicate_hash=true or allow_duplicate_hash=overrule to suppress warning\n",
			   hash, override->first_ini_section.c_str(), id);
	}

	override->allow_duplicate_hashes = allow_duplicates;
}

static void warn_deprecated_shaderoverride_options(const wchar_t *id, ShaderOverride *override)
{
	if (override->depth_filter != DepthBufferFilter::NONE) {
	        LogOverlay(LOG_NOTICE, "NOTICE: [%S] used deprecated depth_filter option. Consider texture filtering for more flexibility:\n"
	                               "\n"
	                               "[%S]\n"
	                               "x = oD\n"
	                               "\n"
	                               "In the shader:\n"
	                               "if (asint(IniParams[0].x) == asint(-0.0)) {\n"
	                               "    // No depth buffer bound\n"
	                               "} else {\n"
	                               "    // Depth buffer bound\n"
	                               "}\n"
	                               "\n"
	                               "Or in assembly:\n"
	                               "dcl_resource_texture1d (float,float,float,float) t120\n"
	                               "ld_indexable(texture1d)(float,float,float,float) r0.x, l(0, 0, 0, 0), t120.xyzw\n"
	                               "ieq r0.x, r0.x, l(0x80000000)\n"
	                               "if_nz r0.x\n"
	                               "    // No depth buffer bound\n"
	                               "else\n"
	                               "    // Depth buffer bound\n"
	                               "endif\n"
	                        , id, id);
	}
}

// List of keys in [ShaderOverride] sections that are processed in this
// function. Used by ParseCommandList to find any unrecognised lines.
const wchar_t *const ShaderOverrideIniKeys[] = {
	L"hash",
	L"hash_dx12",
	L"hash_vulkan",
	L"allow_duplicate_hash",
	L"depth_filter",
	L"model",
	L"disable_scissor",
	L"filter_index",
	NULL
};
static bool dx12_hashes_provisional;

bool IniDx12HashesProvisional()
{
	return dx12_hashes_provisional;
}

static constexpr const wchar_t *FingerprintKeys[] = {
	L"hash", L"hash_dx12", L"hash_vulkan", L"match_mode", L"match_fingerprint",
	L"match_outputs", L"match_resources", L"match_cb_bytes", L"match_cb_used", L"filter_index",
	L"match_vs_fingerprint", L"match_hs_fingerprint", L"match_ds_fingerprint", L"match_gs_fingerprint",
	L"match_ps_fingerprint", L"map_resources", nullptr
};

static std::optional<ShaderFingerprint::Selector> ParseFingerprintSelector(const wchar_t *id, const IniSection &section,
	std::vector<ShaderFingerprint::Selector> *companions = nullptr,
	std::vector<ShaderFingerprint::Binding> *bindings = nullptr)
{
	IniSectionSet seen;
	for (const auto &line : section.kv_vec) {
		const auto *key = line.first.c_str();
		bool selector = !_wcsnicmp(key, L"match_", 6) || !_wcsnicmp(key, L"hash", 4) || !_wcsnicmp(key, L"map_", 4);
		bool known = false;
		for (auto name : FingerprintKeys)
			if (name && !_wcsicmp(key, name))
				known = true;
		if ((selector && !known) || (known && (line.second.empty() ||
				(_wcsicmp(key, L"match_fingerprint") && !seen.insert(key).second))))
			return {};
	}
	auto ascii = [](const wstring &value) {
		std::string result;
		for (wchar_t c : value)
			result += c < 128 ? char(towlower(c)) : '?';
		return result;
	};
	auto value = [&](const wchar_t *name, const char *fallback = "") -> std::string {
		auto *text = GetIniWstring(id, name);
		return text ? ascii(*text) : std::string(fallback);
	};
	std::vector<std::string> tokens;
	for (auto &token : GetIniStringMultipleKeys(id, L"match_fingerprint"))
		tokens.push_back(ascii(token));
	std::optional<uint64_t> hash;
	for (const auto *key : {L"hash", L"hash_dx12", L"hash_vulkan"}) {
		if (!seen.contains(key))
			continue;
		bool found = false;
		auto candidate = GetIniHash(id, key, 0, &found);
		if (!found)
			return {};
		if (!_wcsicmp(key, L"hash") || (!_wcsicmp(key, L"hash_dx12") && dx12_shim) ||
				(!_wcsicmp(key, L"hash_vulkan") && vk_mods_active))
			hash = candidate;
		if (G->extended_rendering && !dx12_shim && !vk_mods_active && _wcsicmp(key, L"hash"))
			dx12_hashes_provisional = true;
	}
	const auto mode = value(L"match_mode", "strict");
	auto primary = ShaderFingerprint::ParseSelector(tokens, mode, value(L"match_outputs"),
		value(L"match_resources"), value(L"match_cb_bytes"), value(L"match_cb_used"), hash);
	if (seen.contains(L"map_resources")) {
		if (!primary || !bindings || seen.contains(L"filter_index") || !tokens.front().starts_with(ShaderFingerprint::TokenPrefix))
			return {};
		auto selected = ShaderFingerprint::SelectBindings(primary->references.front(), value(L"map_resources"));
		if (!selected)
			return {};
		*bindings = std::move(*selected);
	}
	constexpr const wchar_t *stages[] = {L"match_vs_fingerprint", L"match_hs_fingerprint",
		L"match_ds_fingerprint", L"match_gs_fingerprint", L"match_ps_fingerprint"};
	for (size_t i = 0; i < std::size(stages); ++i) {
		if (!seen.contains(stages[i]))
			continue;
		if (!primary || !companions || seen.contains(L"filter_index"))
			return {};
		const auto stage = ShaderFingerprint::Stage(i);
		auto source = primary->references.front().stage;
		if (source == ShaderFingerprint::Stage::Compute || source == stage)
			return {};
		const auto token = value(stages[i]);
		auto selector = ShaderFingerprint::ParseSelector({&token, 1}, mode, {}, {}, {}, {}, {});
		if (!selector || selector->references.front().stage != stage)
			return {};
		companions->push_back(std::move(*selector));
	}
	return primary;
}

struct FingerprintCallback {
	ShaderFingerprint::Mode mode;
	ShaderFingerprint::Stage stage;
	std::vector<ShaderFingerprint::Binding> bindings;
	std::vector<RunLinkedCommandList::Companion> companions;
	float filter;
	CommandList pre, post;
	std::shared_ptr<RunLinkedCommandList> pre_link, post_link;
};
static std::deque<FingerprintCallback> fingerprint_callbacks;

static std::shared_ptr<const ShaderRecords::Replacement> LoadFingerprintFix(
	const wstring &path, ShaderFingerprint::Format format, ShaderFingerprint::Stage stage)
{
	using namespace ShaderFingerprint;
	std::ifstream input(std::filesystem::path(path), std::ios::binary | std::ios::ate);
	const auto length = std::streamoff(input.tellg());
	if (length < 20 || length > 16 * 1024 * 1024 || length % 4)
		return {};
	auto fix = std::make_shared<ShaderRecords::Replacement>();
	auto &code = fix->code;
	code.resize(size_t(length));
	if (!input.seekg(0).read(reinterpret_cast<char *>(code.data()), length))
		return {};
	std::optional<Features> features;
	if (format == Format::SPIRV) {
		std::span words(reinterpret_cast<const uint32_t *>(code.data()), code.size() / 4);
		std::string error;
		if (!SpirvValidate(words.data(), words.size(), SPIRV_LAYOUT_STRICT, &error))
			return {};
		SpirvInfo info{};
		SpirvReflect(words.data(), words.size(), &info);
		if (!info.valid || info.entry_count != 1)
			return {};
		fix->entry = std::move(info.entry);
		features = AnalyzeSpirv(words, stage, fix->entry);
	} else {
		ShaderContainer::Blob container{code.data(), code.size()}, part;
		UINT32 size;
		if (!ShaderContainer::read32(container, 24, &size) || size != code.size() ||
			ShaderContainer::find_part(container, "RTS0", &part))
			return {};
		features = AnalyzeD3D(code);
		if (format == Format::DXIL && !Dx12DxcValidate(code))
			return {};
	}
	if (!features || features->format != format || features->stage != stage ||
		!features->resources_known || features->specialized)
		return {};
	fix->features = std::move(*features);
	return fix;
}

static void ParseFingerprintSections(std::vector<ShaderFingerprint::Selector> patterns)
{
	const wstring prefix = L"FingerprintOverride";
	fingerprint_callbacks.clear();
	std::vector<ShaderFingerprint::Selector> selectors;
	auto end = prefix_upper_bound(ini_sections, prefix);
	for (auto i = ini_sections.lower_bound(prefix); i != end; ++i) {
		IniSectionScope scope(*i);
		auto id = i->first.c_str();
		std::vector<ShaderFingerprint::Selector> companions;
		std::vector<ShaderFingerprint::Binding> bindings;
		auto selector = ParseFingerprintSelector(id, i->second, &companions, &bindings);
		if (!selector) {
			IniWarningW(L"Invalid or unsupported fingerprint selector in [%ls]\n", id);
			continue;
		}
		auto &callback = fingerprint_callbacks.emplace_back();
		for (auto &companion : companions) {
			callback.companions.emplace_back(unsigned(companion.references.front().stage), patterns.size());
			patterns.push_back(std::move(companion));
		}
		callback.mode = selector->mode;
		callback.stage = selector->references.front().stage;
		callback.bindings = std::move(bindings);
		callback.filter = GetIniFloat(id, L"filter_index", FLT_MAX, nullptr);
		ParseCommandList(id, &callback.pre, &callback.post, FingerprintKeys);
		selectors.push_back(std::move(*selector));
	}
	const size_t command_count = selectors.size();
	std::vector<ShaderRecords::Fix> fixes;
	const wstring fix_prefix = L"FingerprintFix";
	end = prefix_upper_bound(ini_sections, fix_prefix);
	for (auto i = ini_sections.lower_bound(fix_prefix); i != end; ++i) {
		IniSectionScope scope(*i);
		auto id = i->first.c_str();
		auto selector = ParseFingerprintSelector(id, i->second);
		const wchar_t *keys[] = {L"replace_dxbc", L"replace_dxil", L"replace_spirv"};
		IniSectionSet seen;
		bool valid = true;
		for (const auto &line : i->second.kv_vec) {
			auto key = line.first.c_str();
			if (std::ranges::any_of(keys, [&](auto name) { return !_wcsicmp(key, name); })) {
				valid &= !line.second.empty() && seen.insert(key).second;
			} else if (!_wcsicmp(key, L"filter_index") ||
					!std::ranges::any_of(FingerprintKeys, [&](auto name) { return name && !_wcsicmp(key, name); })) {
				valid = false;
			}
		}
		if (!valid || !selector || seen.empty()) {
			IniWarningW(L"Invalid fingerprint fix in [%ls]\n", id);
			continue;
		}
		auto &fix = fixes.emplace_back();
		fix.mode = selector->mode;
		fix.hash = selector->hash;
		for (size_t j = 0; j < std::size(keys); ++j) {
			auto file = GetIniWstring(id, keys[j]);
			if (!file)
				continue;
			wstring path;
			if (ResolveConfigFilePath(ini_section_directory(&i->second), file->c_str(), &path))
				fix.binaries[j] = LoadFingerprintFix(path, ShaderFingerprint::Format(j), selector->references.front().stage);
			if (!fix.binaries[j])
				IniWarningW(L"Cannot load or validate %ls in [%ls]\n", file->c_str(), id);
		}
		selectors.push_back(std::move(*selector));
	}
	selectors.append_range(std::move(patterns) | std::views::as_rvalue);
	const bool observe = !selectors.empty() || ShaderRecords::capture || (G->marking_actions & MarkingAction::FINGERPRINT);
	const bool was_enabled = ShaderRecords::SetConfigured(observe);
	ShaderRecords::Configure(selectors.empty() ? nullptr : std::make_shared<ShaderFingerprint::Rules>(std::move(selectors)),
		command_count, std::move(fixes));
	if (observe && !was_enabled)
		ShaderRecords::ObserveExisting();
}

uint32_t ShaderRecords::ObserveExisting(std::stop_token stop)
{
	uint32_t missing = 0;
	std::vector<UINT64> unretained;
	std::vector<std::pair<UINT64, Microsoft::WRL::ComPtr<ID3DBlob>>> blobs;
	{
		CriticalSectionGuard(&G->mCriticalSection);
		blobs.reserve(G->mReloadedShaders.size());
		unretained.reserve(G->mShaders.size());
		for (const auto &[handle, hash] : G->mShaders) {
			if (stop.stop_requested())
				return 0;
			auto it = G->mReloadedShaders.find(handle);
			if (it != G->mReloadedShaders.end() && it->second.hash == hash && it->second.byteCode)
				blobs.emplace_back(hash, it->second.byteCode);
			else
				unretained.push_back(hash);
		}
	}
	for (const auto &[hash, blob] : blobs) {
		if (stop.stop_requested())
			return missing;
		Observe(hash, blob->GetBufferPointer(), blob->GetBufferSize());
	}
	std::ranges::sort(unretained);
	unretained.erase(std::ranges::unique(unretained).begin(), unretained.end());
	for (auto hash : unretained) {
		if (stop.stop_requested())
			return missing;
		missing += LookupStatus(hash) == Status::Missing;
	}
	std::vector<std::shared_ptr<const Dx12ShaderInfo>> shaders;
	Dx12GetShaders(0, &shaders);
	for (const auto &shader : shaders) {
		if (stop.stop_requested())
			return missing;
		if (shader->bytecode)
			Observe(shader->hash, shader->bytecode, shader->size);
		else
			++missing;
	}
	return missing + VkObserveExistingShaders(stop);
}

static void RestoreDeferredShader(OriginalShaderInfo &shader)
{
	if (shader.replacement)
		shader.replacement->Release();
	shader.replacement = nullptr;
	shader.replacement_from_regex = shader.replacement_from_fingerprint = false;
	shader.restore_original = true;
}

void ShaderRecords::LinkCommands()
{
	using Source = RunLinkedCommandList::Source;
	CriticalSectionGuard(&G->mCriticalSection);
	for (auto &[hash, change] : Collect()) {
		if (!dx12_shim && (change.revoke_fix || change.revoke_patterns)) {
			if (change.revoke_patterns)
				invalidate_shader_regex(hash);
			for (auto &[handle, shader] : G->mReloadedShaders) {
				if (shader.hash != hash || !shader.deferred_replacement_candidate)
					continue;
				if (shader.replacement_from_fingerprint || (change.revoke_patterns && shader.replacement_from_regex))
					RestoreDeferredShader(shader);
				shader.deferred_replacement_processed = false;
			}
			++G->deferred_shader_generation;
		}
		auto &ids = change.callbacks;
		if (ids.empty() && !G->mShaderOverrideMap.contains(hash)) {
			++G->shader_override_generation;
			continue;
		}
		auto &target = G->mShaderOverrideMap[hash];
		target.draw_checks.reset();
		target.fingerprint_filter = FLT_MAX;
		++G->shader_override_generation;
		if (ids.empty()) {
			if (change.revoke_patterns && target.backup_filter_index == FLT_MAX)
				target.filter_index = target.shader_regex_filter;
			for (auto *list : {&target.command_list, &target.post_command_list}) {
				if (std::erase_if(list->commands, [&](const auto &command) {
						auto link = dynamic_cast<RunLinkedCommandList *>(command.get());
						return link && (link->source == Source::FingerprintOverride ||
							(change.revoke_patterns && link->source == Source::FingerprintRegex));
					}))
					list->program.reset();
			}
			// AfterDraw may still hold the post list. Keep the node until reload.
			if (target.first_ini_section.empty() && target.filter_index == FLT_MAX &&
					target.command_list.commands.empty() && target.post_command_list.commands.empty())
				target.command_list.ini_section.clear();
			continue;
		}
		if (target.command_list.ini_section.empty()) {
			target.command_list.ini_section = fingerprint_callbacks[ids.front()].pre.ini_section + L".Match";
			target.post_command_list.ini_section = target.command_list.ini_section;
			target.post_command_list.post = true;
		}
		auto append = [](CommandList &list, CommandList &source, std::shared_ptr<RunLinkedCommandList> &cached,
				const FingerprintCallback &callback, const std::vector<ShaderFingerprint::SlotMapping> &mappings) {
			auto link = cached;
			if (!link) {
				if (source.noop())
					return;
				link = std::make_shared<RunLinkedCommandList>(&source, Source::FingerprintOverride);
				link->companions = callback.companions;
				if (mappings.empty())
					cached = link;
				else {
					link->mapped_stage = ShaderFingerprint::StageNames[size_t(callback.stage)].front();
					link->mappings = mappings;
				}
				link->ini_line = L"[" + source.ini_section + L"] run = linked command list";
			}
			list.AppendLink(link);
		};
		bool resolved = false;
		for (auto mode : {ShaderFingerprint::Mode::Strict, ShaderFingerprint::Mode::Family}) {
			float filter = FLT_MAX;
			bool conflict = false;
			for (auto id : ids) {
				auto &callback = fingerprint_callbacks[id];
				if (callback.mode != mode)
					continue;
				std::vector<ShaderFingerprint::SlotMapping> mappings;
				if (!callback.bindings.empty()) {
					auto record = Find(hash, ShaderFingerprint::StageNames[size_t(callback.stage)]);
					if (!record)
						continue;
					auto resolved_slots = ShaderFingerprint::MapBindings(callback.bindings, record->features);
					if (!resolved_slots)
						continue;
					mappings = std::move(*resolved_slots);
				}
				append(target.command_list, callback.pre, callback.pre_link, callback, mappings);
				append(target.post_command_list, callback.post, callback.post_link, callback, mappings);
				if (callback.filter != FLT_MAX) {
					conflict |= filter != FLT_MAX && filter != callback.filter;
					filter = callback.filter;
				}
			}
			if (!resolved && filter != FLT_MAX) {
				resolved = true;
				if (conflict)
					LogInfo("Conflicting shader fingerprint filters for %016llx\n", hash);
				else
					target.fingerprint_filter = filter;
			}
		}
	}
}

static void ParseShaderOverrideSections()
{
	IniSections::iterator lower, upper, i;
	wchar_t setting[MAX_PATH];
	const wchar_t *id;
	ShaderOverride *override;
	UINT64 hash;
	bool duplicate, found;
	bool disable_scissor;
	const bool vulkan = vk_mods_active;
	const bool dx12 = dx12_shim != nullptr;

	// Lock entire routine. This can be re-inited live.  These shaderoverrides
	// are unlikely to be changing much, but for consistency.
	//  We actually already lock the entire config reload, so this is redundant -DSS
	EnterCriticalSectionPretty(&G->mCriticalSection);

	G->mShaderOverrideMap.clear();
	G->shader_override_generation++;
	dx12_hashes_provisional = false;

	lower = ini_sections.lower_bound(wstring(L"ShaderOverride"));
	upper = prefix_upper_bound(ini_sections, wstring(L"ShaderOverride"));
	for (i = lower; i != upper; i++) {
		IniSectionScope scope(*i);
		id = i->first.c_str();

		LogInfo("[%S]\n", id);

		hash = GetIniHash(id, L"Hash", 0, &found);
		bool found_dx12, found_vulkan;
		const auto hash_dx12 = GetIniHash(id, L"hash_dx12", 0, &found_dx12);
		const auto hash_vulkan = GetIniHash(id, L"hash_vulkan", 0, &found_vulkan);
		if (vulkan && found_vulkan) {
			hash = hash_vulkan;
		} else if (dx12 && found_dx12) {
			hash = hash_dx12;
		} else if (found_dx12 || found_vulkan) {
			if (!dx12 && !vulkan && G->extended_rendering)
				dx12_hashes_provisional = true;
			if (!found)
				continue;
		} else if (!found) {
			IniWarningW(L"Section missing Hash=\n - [%ls]\n", id);
			continue;
		}

		duplicate = !!G->mShaderOverrideMap.count(hash);
		override = &G->mShaderOverrideMap[hash];
		override->desktop_hash = hash;
		uint32_t ini_id = DesktopChannelRegisterIniPath(GetIniSectionSource(id));
		if (ini_id && std::find(override->desktop_ini_ids.begin(), override->desktop_ini_ids.end(), ini_id) == override->desktop_ini_ids.end())
			override->desktop_ini_ids.push_back(ini_id);
		G->shader_override_generation++;
		if (!duplicate)
			override->first_ini_section = id;

		check_shaderoverride_duplicates(duplicate, id, override, hash);

		override->depth_filter = GetIniEnumClass(id, L"depth_filter", DepthBufferFilter::NONE, NULL, DepthBufferFilterNames);

		// Superior partner shader filtering that also supports a bound/unbound case
		override->filter_index = GetIniFloat(id, L"filter_index", FLT_MAX, NULL);
		// Backup version not affected by ShaderRegex:
		override->backup_filter_index = override->filter_index;

		if (GetIniStringAndLog(id, L"model", 0, setting, MAX_PATH)) {
			wcstombs(override->model, setting, ARRAYSIZE(override->model));
			override->model[ARRAYSIZE(override->model) - 1] = '\0';
		}

		ParseCommandList(id, &override->command_list, &override->post_command_list, ShaderOverrideIniKeys);

		// For backwards compatibility with Nier Automata fix,
		// translate disable_scissor into an equivalent command list:
		disable_scissor = GetIniBool(id, L"disable_scissor", false, &found);
		if (found) {
			wstring ini_namespace;
			get_section_namespace(id, &ini_namespace);

			if (disable_scissor)
				ParseCommandListLine(id, L"run", L"builtincustomshaderdisablescissorclipping", NULL, &override->command_list, &ini_namespace);
			else
				ParseCommandListLine(id, L"run", L"builtincustomshaderenablescissorclipping", NULL, &override->command_list, &ini_namespace);
		}

		warn_deprecated_shaderoverride_options(id, override);
	}
	LeaveCriticalSection(&G->mCriticalSection);
}

// ShaderCache begin Regex
// Oh C++, do you really not have a .split() in your standard library?
static std::vector<std::wstring> split_string(const std::wstring *str, wchar_t sep)
{
	std::wistringstream tokens(*str);
	std::wstring token;
	std::vector<std::wstring> list;

	while (std::getline(tokens, token, sep))
		list.push_back(token);

	return list;
}
static std::vector<std::string> split_string(const std::string *str, char sep)
{
	std::istringstream tokens(*str);
	std::string token;
	std::vector<std::string> list;

	while (std::getline(tokens, token, sep))
		list.push_back(token);

	return list;
}

static uint64_t hash_ini_section(const wstring &name, const IniSectionVector &lines)
{
	// A pattern line may be identical to the next section's name without brackets.
	const uint64_t count = lines.size();
	uint64_t hash = fnv_64_buf(name.c_str(), (name.size() + 1) * sizeof(wchar_t));
	hash = fnv_64_buf(&count, sizeof(count), hash);
	for (const auto &entry : lines)
		hash = fnv_64_buf(entry.raw_line.c_str(), (entry.raw_line.size() + 1) * sizeof(wchar_t), hash);
	return hash;
}

// List of keys in [ShaderRegex] sections that are processed in this
// function. Used by ParseCommandList to find any unrecognised lines.
const wchar_t *const ShaderRegexIniKeys[] = {
	L"shader_model",
	L"temps",
	L"filter_index",
	L"dx12_fallback_for",
	L"dx12_projection",
	L"spirv_projection",
	L"projection_normal",
	L"projection_sample",
	L"projection_uv",
	L"dx12_match_registers",
	L"dx12_match_render_targets",
	L"dx12_match_cb0_size", L"dx12_match_cb1_size", L"dx12_match_cb2_size", L"dx12_match_cb3_size",
	L"dx12_match_cb4_size", L"dx12_match_cb5_size", L"dx12_match_cb6_size", L"dx12_match_cb7_size",
	L"dx12_match_cb8_size", L"dx12_match_cb9_size", L"dx12_match_cb10_size", L"dx12_match_cb11_size",
	L"dx12_match_cb12_size", L"dx12_match_cb13_size", L"dx12_match_cb14_size", L"dx12_match_cb15_size",
	// L"type" =asm/hlsl? I'd rather not encourage autofixes on HLSL
	//         shaders, because there is too much potential for trouble
	NULL
};

static void parse_fuzzy_numeric_match_expression(const wchar_t *setting, FuzzyMatch *matcher);

// The patterns of a group cannot be matched against the DXIL of a D3D12 game,
// so a group says with these what such a shader has to declare instead
static void parse_shader_regex_dx12_matches(const wchar_t *section, ShaderRegexGroup *regex_group)
{
	wchar_t setting[MAX_PATH], key[32];
	std::string registers;
	unsigned reg, i;
	int len;

	if (GetIniStringAndLog(section, L"dx12_match_registers", NULL, &registers)) {
		regex_group->dx12_match = true;
		for (const std::string &name : split_string(&registers, ' ')) {
			if (name.empty())
				continue;
			len = 0;
			if (sscanf_s(name.c_str() + 1, "%u%n", &reg, &len) != 1 || (size_t)len != name.size() - 1)
				reg = UINT_MAX;
			if ((name[0] == 't' || name[0] == 'T') && reg < 128)
				regex_group->dx12_srv[reg / 64] |= 1ull << (reg % 64);
			else if ((name[0] == 'b' || name[0] == 'B') && reg < 64)
				regex_group->dx12_cbv |= 1ull << reg;
			else if ((name[0] == 'u' || name[0] == 'U') && reg < 64)
				regex_group->dx12_uav |= 1ull << reg;
			else
				IniWarningW(L"Not a register (t0-t127, b0-b63, u0-u63): %S\n - [%ls]\n", name.c_str(), section);
		}
	}
	if (GetIniStringAndLog(section, L"dx12_match_render_targets", 0, setting, MAX_PATH)) {
		regex_group->dx12_match = true;
		parse_fuzzy_numeric_match_expression(setting, &regex_group->dx12_targets);
	}
	for (i = 0; i < ARRAYSIZE(regex_group->dx12_cb_bytes); i++) {
		swprintf_s(key, ARRAYSIZE(key), L"dx12_match_cb%u_size", i);
		if (GetIniStringAndLog(section, key, 0, setting, MAX_PATH)) {
			regex_group->dx12_match = true;
			parse_fuzzy_numeric_match_expression(setting, &regex_group->dx12_cb_bytes[i]);
		}
	}
}
static bool parse_shader_regex_header(const std::wstring *section_id, ShaderRegexGroup *regex_group)
{
	std::string setting;

	if (!GetIniStringAndLog(section_id->c_str(), L"shader_model", NULL, &setting)) {
		IniWarningW(L"RegEx section missing shader_model\n - [%ls]\n", section_id->c_str());
		return false;
	}
	regex_group->shader_models = std::ranges::to<std::set<std::string>>(split_string(&setting, ' '));

	if (GetIniStringAndLog(section_id->c_str(), L"temps", NULL, &setting))
		regex_group->temp_regs = std::ranges::to<std::set<std::string>>(split_string(&setting, ' '));

	regex_group->ini_section = *section_id;
	parse_shader_regex_dx12_matches(section_id->c_str(), regex_group);
	return true;
}

static bool parse_shader_regex_section_main(const std::wstring *section_id, ShaderRegexGroup *regex_group,
		std::vector<ShaderFingerprint::Selector> &fingerprints)
{
	if (!parse_shader_regex_header(section_id, regex_group))
		return false;
	regex_group->filter_index = GetIniFloat(section_id->c_str(), L"filter_index", FLT_MAX, NULL);

	const auto *keys = ShaderRegexIniKeys;
	std::vector<const wchar_t *> combined;
	if (!_wcsnicmp(section_id->c_str(), L"FingerprintRegex", 16)) {
		auto selector = ParseFingerprintSelector(section_id->c_str(), ini_sections.at(*section_id));
		if (!selector)
			return false;
		regex_group->fingerprint = fingerprints.size();
		fingerprints.push_back(std::move(*selector));
		combined.assign(std::begin(ShaderRegexIniKeys), std::end(ShaderRegexIniKeys) - 1);
		combined.insert(combined.end(), std::begin(FingerprintKeys), std::end(FingerprintKeys));
		keys = combined.data();
	}
	ParseCommandList(section_id->c_str(), &regex_group->command_list, &regex_group->post_command_list, keys);
	return true;
}

static bool parse_shader_regex_section_pattern(const std::wstring *section_id, const std::wstring *pattern_id, ShaderRegexGroup *regex_group,
		ShaderRegexPatterns *patterns)
{
	IniSectionVector *section = NULL;
	IniSectionVector::iterator entry;
	ShaderRegexPattern *regex_pattern;
	std::wstring *wline;
	std::string aline, pattern;

	GetIniSection(&section, section_id->c_str());
	for (entry = section->begin(); entry < section->end(); entry++) {
		// FIXME: ini parser shouldn't be converting to wide characters
		// in the first place, but we have to change types all over the
		// place to fix that, which is a large and risky refactoring
		// job for another day
		wline = &entry->raw_line;
		aline = std::string(wline->begin(), wline->end());
		LogInfo("  %s\n", aline.c_str());
		pattern.append(aline);
	}

	// We also want to show the final pattern used for the regex with all
	// the newlines, blank lines, initial whitespace and ini file comments
	// stripped, so that if there is a problem the user can see exactly
	// what we used. This will look ugly, but will make errors like missing
	// \n or \s+ easier to spot.
	LogInfo("--------- final pcre2 regex pattern used after ini parsing ---------\n");
	LogInfo("%s\n", pattern.c_str());
	LogInfo("--------------------------------------------------------------------\n");

	if (regex_group->fingerprint && pattern.empty()) {
		IniWarningW(L"Empty fingerprint pattern in [%ls]\n", section_id->c_str());
		return false;
	}
	regex_pattern = &(*patterns)[*pattern_id];
	if (!regex_pattern->compile(&pattern))
		return false;

	if (regex_pattern->named_group_overlaps(regex_group->temp_regs)) {
		IniWarningW(L"Named capture group overlaps with temp regs!\n - [%ls]\n", section_id->c_str());
		return false;
	}

	// TODO: Log the final computed value of PCRE2_INFO_ALLOPTIONS

	return true;
}

static bool parse_shader_regex_section_declarations(const std::wstring *section_id, ShaderRegexGroup *regex_group)
{
	IniSectionVector *section = NULL;
	IniSectionVector::iterator entry;
	std::wstring *wline;
	std::string aline;

	GetIniSection(&section, section_id->c_str());
	for (entry = section->begin(); entry < section->end(); entry++) {
		// FIXME: ini parser shouldn't be converting to wide characters
		// in the first place, but we have to change types all over the
		// place to fix that, which is a large and risky refactoring
		// job for another day
		wline = &entry->raw_line;
		aline = std::string(wline->begin(), wline->end());
		LogInfo("  %s\n", aline.c_str());
		regex_group->declarations.push_back(aline);
	}

	return true;
}

static bool parse_shader_regex_section_replace(const std::wstring *section_id, const std::wstring *pattern_id, ShaderRegexPatterns *patterns)
{
	IniSectionVector *section = NULL;
	IniSectionVector::iterator entry;
	ShaderRegexPattern *regex_pattern;
	std::wstring *wline;
	std::string aline;

	try {
		regex_pattern = &patterns->at(*pattern_id);
	} catch (std::out_of_range) {
		IniWarningW(L"Missing corresponding pattern section\n - [%ls]\n", section_id->c_str());
		return false;
	}

	GetIniSection(&section, section_id->c_str());
	for (entry = section->begin(); entry < section->end(); entry++) {
		// FIXME: ini parser shouldn't be converting to wide characters
		// in the first place, but we have to change types all over the
		// place to fix that, which is a large and risky refactoring
		// job for another day
		wline = &entry->raw_line;
		aline = std::string(wline->begin(), wline->end());
		LogInfo("  %s\n", aline.c_str());
		regex_pattern->replace.append(aline);
	}

	// Similar to above we want to see the final substitution string after
	// ini parsing, especially to help spot missing newlines. TODO: Add an
	// option to automatically add newlines after every ini line.
	LogInfo("--------- final pcre2 replace string used after ini parsing ---------\n");
	LogInfo("%s\n", regex_pattern->replace.c_str());
	LogInfo("---------------------------------------------------------------------\n");

	regex_pattern->do_replace = true;
	return true;
}

static std::vector<std::string> shader_regex_lines(const IniSection &section)
{
	std::vector<std::string> lines;
	lines.reserve(section.kv_vec.size());
	for (const auto &line : section.kv_vec)
		lines.emplace_back(line.raw_line.begin(), line.raw_line.end());
	return lines;
}

static ShaderRegexGroup* get_regex_group(std::wstring *regex_id, bool allow_creation)
{
	if (allow_creation)
		return &shader_regex_groups[*regex_id];

	try {
		return &shader_regex_groups.at(*regex_id);
	} catch (std::out_of_range) {
		IniWarningW(L"Missing section\n - [%ls]\n", regex_id->c_str());
		return NULL;
	}
}

// Bo3b: 
//   If we have a bad parse, we could wind up with a dangling half-baked
//	 command list that would crash. Now also clearing them on error exit.
static void delete_regex_group(std::wstring* regex_id)
{
	ShaderRegexGroups::iterator i;

	i = shader_regex_groups.find(*regex_id);
	if (i != shader_regex_groups.end())
	{
		auto it = std::find(registered_command_lists.begin(), registered_command_lists.end(), &i->second.command_list);
		if (it != registered_command_lists.end())
			registered_command_lists.erase(it);
		it = std::find(registered_command_lists.begin(), registered_command_lists.end(), &i->second.post_command_list);
		if (it != registered_command_lists.end())
			registered_command_lists.erase(it);

		i->second.command_list.clear();
		i->second.post_command_list.clear();
	}
	shader_regex_groups.erase(i);
}

// The declarations a SPIR-V shader can be given, see vk/SpirvPatch.h, and
// what the rest of a group for those may have
static bool parse_shader_regex_spirv_group(const std::wstring *section_id, ShaderRegexGroup *regex_group)
{
	for (auto &pattern : regex_group->patterns) {
		if (pattern.second.do_replace) {
			IniWarningW(L"A ShaderRegex group with SpirvPattern can only match with Pattern, not replace\n - [%ls]\n", section_id->c_str());
			return false;
		}
	}
	if (!regex_group->fingerprint && (!regex_group->command_list.noop() || !regex_group->post_command_list.noop() || regex_group->filter_index != FLT_MAX))
		IniWarningW(L"Commands and filter_index of a ShaderRegex group with SpirvPattern are not run\n - [%ls]\n", section_id->c_str());

	regex_group->spirv_declarations.clear();
	for (const std::string &line : regex_group->declarations) {
		SpirvDeclaration declaration;

		if (!parse_spirv_declaration(line, G->IniParamsReg, &declaration)) {
			IniWarningW(L"Unsupported SPIR-V resource declaration %S\n - [%ls]\n", line.c_str(), section_id->c_str());
			return false;
		}
		if (std::none_of(regex_group->spirv_declarations.begin(), regex_group->spirv_declarations.end(),
				[&](const SpirvDeclaration &other) { return other.kind == declaration.kind && other.reg == declaration.reg; }))
			regex_group->spirv_declarations.push_back(declaration);
	}
	regex_group->declarations.clear();
	return true;
}

// Keep InsertDeclarations as the original D3D11 lines for groups that also
// have Pattern subsections, and collect DXIL resource declarations.
static bool parse_shader_regex_dxil_group(const std::wstring *section_id, ShaderRegexGroup *regex_group)
{
	if (regex_group->spirv()) {
		IniWarningW(L"A ShaderRegex group cannot contain both SpirvPattern and DxilPattern subsections\n - [%ls]\n", section_id->c_str());
		return false;
	}
	for (const std::string &model : regex_group->shader_models) {
		if (!_strnicmp(model.c_str(), "cs_", 3)) {
			IniWarningW(L"DXIL ShaderRegex currently supports graphics shaders only\n - [%ls]\n", section_id->c_str());
			return false;
		}
	}

	regex_group->dxil_declarations.clear();
	for (const std::string &line : regex_group->declarations) {
		DxilDeclaration declaration;
		const bool dxil_srv = !_strnicmp(line.c_str(), "texture2d", 9)
			|| !_strnicmp(line.c_str(), "texture1d", 9) || !_strnicmp(line.c_str(), "buffer<", 7);
		const bool legacy_srv = !_strnicmp(line.c_str(), "dcl_resource_texture2d", 22)
			|| !_strnicmp(line.c_str(), "dcl_resource_texture1d", 22);

		bool raw_uav = !_strnicmp(line.c_str(), "dcl_uav_raw", 11);
		bool sampler = !_strnicmp(line.c_str(), "dcl_sampler", 11);
		if (!dxil_srv && !legacy_srv && !raw_uav && !sampler)
			continue;
		if (!parse_dxil_declaration(line, &declaration)) {
			IniWarningW(L"A DXIL declaration must name a supported register, not: %S\n - [%ls]\n",
				line.c_str(), section_id->c_str());
			return false;
		}
		if (!regex_group->patterns.empty() && dxil_srv) {
			IniWarningW(L"A group with legacy Pattern subsections must use D3D11 declaration syntax in InsertDeclarations\n - [%ls]\n",
				section_id->c_str());
			return false;
		}
		if (std::none_of(regex_group->dxil_declarations.begin(), regex_group->dxil_declarations.end(),
				[&](const DxilDeclaration &other) { return other.reg == declaration.reg && other.uav == declaration.uav && other.sampler == declaration.sampler; }))
			regex_group->dxil_declarations.push_back(declaration);
	}
	return true;
}

static bool resolve_dxil_fallback(const wstring &target, ShaderRegexGroup &fallback)
{
	auto section = ini_sections.find(target);
	if (section == ini_sections.end())
		return false;
	auto it = shader_regex_groups.find(section->first);
	if (it == shader_regex_groups.end())
		return false;
	const auto &provider = it->second;
	if (provider.dxil() || provider.spirv() || provider.dx12_match || provider.patterns.empty() ||
	    std::ranges::none_of(provider.patterns, [](const auto &p) { return p.second.do_replace; }) || !std::ranges::includes(provider.shader_models, fallback.shader_models) ||
	    provider.declarations != fallback.declarations)
		return false;
	if (auto code = GetIniWstring(fallback.ini_section.c_str(), L"dx12_projection")) {
		if (code->empty() || !fallback.shader_models.contains("ps_5_0"))
			return false;
		fallback.projection.emplace(std::string(code->begin(), code->end()), std::vector{ &provider }, false);
	}
	return true;
}

static bool resolve_shared_projection(ShaderRegexGroup &mapping, const wstring &code)
{
	if (code.empty() || !mapping.dx12_match || !mapping.declarations.empty() ||
	    mapping.shader_models.size() != 1 || !(mapping.shader_models.contains("ps_5_0") || mapping.shader_models.contains("vs_5_0"))) {
		IniWarningW(L"Shared dx12_projection requires ps_5_0 or vs_5_0, DX12 match keys and no InsertDeclarations\n - [%ls]\n", mapping.ini_section.c_str());
		return false;
	}
	auto &projection = mapping.projection.emplace();
	projection.assembly.assign(code.begin(), code.end());
	projection.shared = true;
	for (auto &[name, provider] : shader_regex_groups) {
		if (provider.projection_provider && provider.shader_models.contains(*mapping.shader_models.begin()))
			projection.providers.push_back(&provider);
	}
	return !projection.providers.empty();
}

static auto ActiveShaderRegexSections(const wstring &prefix = L"ShaderRegex")
{
	return std::ranges::subrange(ini_sections.lower_bound(prefix), prefix_upper_bound(ini_sections, prefix));
}

static bool parse_projection_inputs(const wstring &id, ShaderRegexGroup::Projection &inputs)
{
	auto bind = [&](const wchar_t *key, std::optional<unsigned> &target) {
		const auto *value = GetIniWstring(id.c_str(), key);
		if (!value)
			return true;
		std::string reg(value->begin(), value->end());
		auto slot = DxbcAssembly::binding(reg, 'r', 4096);
		if (!slot || *value != L"r" + std::to_wstring(*slot) ||
		    slot == inputs.normal || slot == inputs.sample || slot == inputs.uv) {
			IniWarningW(L"%ls requires a distinct unmasked temporary register\n - [%ls]\n", key, id.c_str());
			return false;
		}
		target = slot;
		return true;
	};
	return bind(L"projection_normal", inputs.normal) && bind(L"projection_sample", inputs.sample) &&
		bind(L"projection_uv", inputs.uv);
}

static bool parse_projection_provider(ShaderRegexGroup &group, bool unified_shader)
{
	auto reject = [&](const char *reason) {
		if (G->vk_dump_hashes || G->dx12_dump_hashes)
			LogInfo("ShaderProjectionReject [%S] %s\n", group.ini_section.c_str(), reason);
		return false;
	};
	const bool pixel = group.shader_models.contains("ps_5_0") &&
		std::ranges::all_of(group.shader_models, [](const auto &model) { return model.starts_with("ps_"); });
	const bool vertex = group.shader_models.size() == 1 && group.shader_models.contains("vs_5_0");
	if (group.dxil() || std::ranges::none_of(group.patterns, [](const auto &p) { return p.second.do_replace; }))
		return false;
	if (group.dx12_match)
		return reject("dx12_match");
	if (!(pixel || vertex))
		return reject("shader_model");
	std::vector<SpirvDeclaration> resources;
	if (const auto *unsupported = ParsePatchResources(group, G->IniParamsReg, resources))
		return reject(unsupported);
	if (vertex && std::ranges::any_of(resources, [](auto resource) {
			return resource.kind != SpirvDeclarationKind::INI_PARAMS && resource.kind != SpirvDeclarationKind::FLOAT_BUFFER;
		}))
		return reject("vertex_resources");
	group.spirv_declarations = std::move(resources);
	group.projection_provider = true;
	if (unified_shader) {
		group.prepare_inference();
	} else {
		G->pending_dxil_access_stages |= 1u << (vertex ? DX12_STAGE_VS : DX12_STAGE_PS);
	}
	return true;
}

static uint32_t ParseShaderRegexSections(bool unified_shader, ShaderRegexGroup::CandidatePolicy policy,
		std::vector<ShaderFingerprint::Selector> &fingerprints)
{
	const std::wstring *section_id;
	std::wstring section_prefix, section_suffix;
	std::vector<std::wstring> subsection_names;
	ShaderRegexGroup *regex_group;
	ShaderRegexGroups::iterator j;
	size_t namespace_endpos = 0;
	uint32_t hash = 0;

	shader_regex_groups.clear();

	// Hash any settings that may alter assembly or otherwise have an
	// effect on ShaderRegex to invalidate the cache if these change:
	hash = crc32c_hw(hash, &G->assemble_signature_comments, sizeof(G->assemble_signature_comments));
	hash = crc32c_hw(hash, &G->disassemble_undecipherable_custom_data, sizeof(G->disassemble_undecipherable_custom_data));
	hash = crc32c_hw(hash, &G->patch_cb_offsets, sizeof(G->patch_cb_offsets));
	const uint32_t settings = hash;
	hash = crc32c_hw(hash, &unified_shader, sizeof(unified_shader));
	if (unified_shader)
		hash = crc32c_hw(hash, &policy, sizeof(policy));
	hash = crc32c_hw(hash, &G->strict_shader_cache, sizeof(G->strict_shader_cache));

	auto sections = std::array{ActiveShaderRegexSections(), ActiveShaderRegexSections(L"FingerprintRegex")};
	for (auto &entry : sections | std::views::join) {
		IniSectionScope scope(entry);
		section_id = &entry.first;
		LogInfo("[%S]\n", section_id->c_str());

		const auto section_hash = hash_ini_section(*section_id, entry.second.kv_vec);
		hash = crc32c_hw(hash, &section_hash, sizeof(section_hash));

		// namespaced sections may have a dot in the namespace, so we
		// only split the string after the namespace text
		namespace_endpos = get_section_namespace_endpos(section_id->c_str());
		section_prefix = section_id->substr(0, namespace_endpos);
		section_suffix = section_id->substr(namespace_endpos);
		subsection_names = split_string(&section_suffix, L'.');
		if (subsection_names.size())
			subsection_names[0] = section_prefix + subsection_names[0];
		else
			subsection_names.push_back(section_prefix);

		regex_group = get_regex_group(&subsection_names[0], subsection_names.size() == 1);
		if (!regex_group)
			continue;
		regex_group->text_hash = crc32c_hw(regex_group->text_hash, &section_hash, sizeof(section_hash));
		// Commands and filter_index are linked from the current main section.
		// Only the model, temps and subsection inputs determine the DXBC patch.
		if (subsection_names.size() > 1 || !_wcsnicmp(section_id->c_str(), L"FingerprintRegex", 16))
			regex_group->dx11_hash = fnv_64_buf(&section_hash, sizeof(section_hash), regex_group->dx11_hash);

		switch (subsection_names.size()) {
			case 1:
				if (parse_shader_regex_section_main(section_id, regex_group, fingerprints))
					continue;
				break;
			case 2:
				if (!_wcsnicmp(subsection_names[1].c_str(), L"Pattern", 7)) {
					if (parse_shader_regex_section_pattern(section_id, &subsection_names[1], regex_group, &regex_group->patterns))
						continue;
				} else if (!_wcsnicmp(subsection_names[1].c_str(), L"SpirvPattern", 12)) {
					if (parse_shader_regex_section_pattern(section_id, &subsection_names[1], regex_group, &regex_group->spirv_patterns))
						continue;
				} else if (!_wcsnicmp(subsection_names[1].c_str(), L"DxilPattern", 11)) {
					if (parse_shader_regex_section_pattern(section_id, &subsection_names[1], regex_group, &regex_group->dxil_patterns))
						continue;
				} else if (!_wcsicmp(subsection_names[1].c_str(), L"InsertDeclarations")) {
					if (parse_shader_regex_section_declarations(section_id, regex_group))
						continue;
				}
				break;
			case 3:
				if (!_wcsnicmp(subsection_names[1].c_str(), L"Pattern", 7)
				 && !_wcsicmp(subsection_names[2].c_str(), L"Replace")) {
					if (parse_shader_regex_section_replace(section_id, &subsection_names[1], &regex_group->patterns))
						continue;
				} else if (!_wcsnicmp(subsection_names[1].c_str(), L"SpirvPattern", 12)
				 && !_wcsicmp(subsection_names[2].c_str(), L"Replace")) {
					if (parse_shader_regex_section_replace(section_id, &subsection_names[1], &regex_group->spirv_patterns))
						continue;
				} else if (!_wcsnicmp(subsection_names[1].c_str(), L"DxilPattern", 11)
				 && !_wcsicmp(subsection_names[2].c_str(), L"Replace")) {
					if (parse_shader_regex_section_replace(section_id, &subsection_names[1], &regex_group->dxil_patterns))
						continue;
				}
				break;
		}


		// We delete the whole regex data structure if any of the subsections
		// are not present, or fail to parse or compile so that we don't end up
		// applying an incomplete regex to any shaders.
		IniWarningW(L"Disabling entire shader regex group\n - [%ls]\n", subsection_names[0].c_str());
		delete_regex_group(&subsection_names[0]);
	}

	shader_regex_d3d_groups = false;
	shader_regex_dxil_groups = false;
	for (j = shader_regex_groups.begin(); j != shader_regex_groups.end();) {
		auto current = j++;
		std::wstring regex_id = current->first;
		bool valid = true;

		if (current->second.fingerprint && current->second.patterns.empty() && !current->second.dxil() && !current->second.spirv()) {
			IniWarningW(L"FingerprintRegex requires a pattern in [%ls]\n", regex_id.c_str());
			delete_regex_group(&regex_id);
			continue;
		}
		const auto *spirv_projection = GetIniWstring(regex_id.c_str(), L"spirv_projection");
		if ((current->second.shader_models.contains("vs_5_0") ||
		    (!spirv_projection && !GetIniWstring(regex_id.c_str(), L"dx12_projection"))) &&
		    (GetIniWstring(regex_id.c_str(), L"projection_normal") || GetIniWstring(regex_id.c_str(), L"projection_sample") ||
		     GetIniWstring(regex_id.c_str(), L"projection_uv"))) {
			IniWarningW(L"Normal, sample and UV mappings require a pixel shader with dx12_projection or spirv_projection\n - [%ls]\n", regex_id.c_str());
			valid = false;
		} else if (spirv_projection && (spirv_projection->empty() || !current->second.spirv() ||
		    current->second.dx12_match || current->second.shader_models.size() != 1 ||
		    !(current->second.shader_models.contains("ps_5_0") || current->second.shader_models.contains("vs_5_0")))) {
			IniWarningW(L"spirv_projection requires ps_5_0 or vs_5_0 and a SpirvPattern without DX12 match keys\n - [%ls]\n", regex_id.c_str());
			valid = false;
		} else if ((GetIniWstring(regex_id.c_str(), L"dx12_projection") || GetIniWstring(regex_id.c_str(), L"dx12_fallback_for")) &&
		    (current->second.dxil_patterns.empty() || !current->second.patterns.empty())) {
			IniWarningW(L"dx12_projection and dx12_fallback_for require a DXIL-only group\n - [%ls]\n", regex_id.c_str());
			valid = false;
		} else if (current->second.spirv() && current->second.dxil()) {
			IniWarningW(L"A ShaderRegex group cannot contain both SpirvPattern and DxilPattern subsections\n - [%ls]\n", regex_id.c_str());
			valid = false;
		} else if (current->second.spirv()) {
			valid = parse_shader_regex_spirv_group(&regex_id, &current->second);
			if (valid && spirv_projection) {
				auto &projection = current->second.projection.emplace();
				projection.assembly.assign(spirv_projection->begin(), spirv_projection->end());
				projection.shared = true;
			}
		} else if (current->second.dxil()) {
			valid = parse_shader_regex_dxil_group(&regex_id, &current->second);
			if (valid && !current->second.patterns.empty())
				shader_regex_d3d_groups = true;
		} else {
			shader_regex_d3d_groups = true;
			const auto &patterns = current->second.patterns;
			auto pattern = patterns.size() == 1 ? ini_sections.find(regex_id + L"." + patterns.begin()->first) : ini_sections.end();
			if (pattern != ini_sections.end() && current->second.shader_models.count("ps_5_0")) {
				auto lines = shader_regex_lines(pattern->second);
				auto &group = current->second;
				if (group.patterns.size() == 1 && !group.dx12_match && group.declarations.size() == 2) {
					auto replacement = ini_sections.find(pattern->first + L".Replace");
					if (replacement != ini_sections.end()) {
						auto body = shader_regex_lines(replacement->second);
						group.pixel_map = ParseCutoutPatch(lines, body, group.declarations);
						if (group.pixel_map && group.pixel_map->ini != static_cast<unsigned>(G->IniParamsReg))
							group.pixel_map.reset();
					}
				}
				if (group.pixel_map) {
					group.dxil_declarations = { {group.pixel_map->ini, D3D_SRV_DIMENSION_TEXTURE1D},
						{group.pixel_map->mask, D3D_SRV_DIMENSION_TEXTURE2D} };
				}
				if (group.pixel_map || ParseDxilAtlas(lines, &group)) {
					LogInfo("ShaderRegex: [%S] %s can be converted for DX12\n", regex_id.c_str(),
						group.pixel_map ? "cutout mask" : "material atlas");
				} else if (unified_shader) {
					group.translated = CompileShaderPatch(group, lines, G->IniParamsReg);
				}
			}
			auto &group = current->second;
			if (group.translated)
				group.dxil_declarations.assign_range(group.translated->resources | std::views::transform(PatchDxilDeclaration));
			else if (parse_projection_provider(group, unified_shader)) {
				if (group.infers_samples() || group.inference == ShaderRegexGroup::NormalizeVector ||
				    group.inference == ShaderRegexGroup::TransformNormal) {
					group.candidate_policy = policy;
					group.text_hash = crc32c_hw(group.text_hash, &policy, sizeof(policy));
				}
				group.dxil_declarations.assign_range(group.spirv_declarations | std::views::transform(PatchDxilDeclaration));
				if (group.inference)
					shader_regex_dxil_groups = true;
			}
		}

		if (!valid) {
			IniWarningW(L"Disabling entire shader regex group\n - [%ls]\n", regex_id.c_str());
			delete_regex_group(&regex_id);
		}
	}

	// Resolve dependencies after automatic DXIL conversions, regardless of namespace order.
	for (j = shader_regex_groups.begin(); j != shader_regex_groups.end();) {
		auto current = j++;
		auto &group = current->second;
		if (!group.dxil() && !group.projection)
			continue;
		const auto *target = GetIniWstring(current->first.c_str(), L"dx12_fallback_for");
		const auto *projection = GetIniWstring(current->first.c_str(), L"dx12_projection");
		if (target ? !resolve_dxil_fallback(*target, current->second) :
		    projection && !resolve_shared_projection(current->second, *projection)) {
			auto id = current->first;
			delete_regex_group(&id);
			continue;
		}
		if (group.projection && !parse_projection_inputs(current->first, *group.projection)) {
			auto id = current->first;
			delete_regex_group(&id);
			continue;
		}
		if (group.dxil())
			shader_regex_dxil_groups = true;
	}

	shader_regex_hash = hash;
	return settings;
}
// ShaderCache end Regex

void GetShaderRegexSources(std::vector<ShaderRegexSource> *groups, std::set<wstring> *files_with_vulkan_sections)
{
	std::map<wstring, size_t, WStringInsensitiveLess> by_id;

	groups->clear();
	files_with_vulkan_sections->clear();
	for (auto &entry : ini_sections) {
		const wstring &file = ini_section_path(entry.second);
		wstring lower = entry.first;
		size_t pos;

		// The namespace of a file without one is its path, which may say Vulkan
		if (!entry.second.ini_namespace.empty() && (pos = lower.find(entry.second.ini_namespace)) != lower.npos)
			lower.erase(pos, entry.second.ini_namespace.length());
		std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
		if (lower.find(L"vulkan") != lower.npos)
			files_with_vulkan_sections->insert(file);
	}
	for (const auto &[section_id, section] : ActiveShaderRegexSections()) {
		size_t namespace_endpos = get_section_namespace_endpos(section_id.c_str());
		wstring suffix = section_id.substr(namespace_endpos);
		size_t dot = suffix.find(L'.');
		wstring name = suffix.substr(0, dot);
		wstring id = section_id.substr(0, namespace_endpos) + name;
		wstring subsection = dot == suffix.npos ? L"" : suffix.substr(dot + 1);

		auto found = by_id.find(id);
		if (found == by_id.end()) {
			found = by_id.emplace(id, groups->size()).first;
			groups->emplace_back();
			groups->back().prefix = section_id.substr(0, namespace_endpos);
			groups->back().name = name;
			groups->back().file = ini_section_path(section);
		}
		std::transform(subsection.begin(), subsection.end(), subsection.begin(), ::towlower);
		std::vector<std::string> &lines = (*groups)[found->second].sections[subsection];
		for (const IniLine &line : section.kv_vec)
			lines.push_back(std::string(line.raw_line.begin(), line.raw_line.end()));
	}
}

// For fuzzy matching instead of using hash. Using terms consistent
// with [Resource] section. TODO: Consider providing MS naming aliases.
// If any of these appear in a section that also contains a hash= the parser
// will issue an error, since hash is always a specific match they cannot be
// mixed. Macro so this can be included in multiple string lists.
#define TEXTURE_OVERRIDE_FUZZY_MATCHES \
	L"match_type", \
	L"match_usage", \
	L"match_bind_flags", \
	L"match_cpu_access_flags", \
	L"match_misc_flags", \
	L"match_byte_width", \
	L"match_stride", \
	L"match_mips", \
	L"match_format", \
	L"match_width", \
	L"match_height", \
	L"match_depth", \
	L"match_array", \
	L"match_msaa", \
	L"match_msaa_quality"

// These match the draw context, and may be used in conjunction with either
// hash or fuzzy description matching:
#define TEXTURE_OVERRIDE_DRAW_CALL_MATCHES \
	L"match_first_vertex", \
	L"match_first_index", \
	L"match_first_instance", \
	L"match_vertex_count", \
	L"match_index_count", \
	L"match_instance_count"

// List of keys in [TextureOverride] sections that are processed in this
// function. Used by ParseCommandList to find any unrecognised lines.
const wchar_t *const TextureOverrideIniKeys[] = {
	L"hash",
	L"format",
	L"width",
	L"height",
	L"width_multiply",
	L"height_multiply",
	L"override_byte_stride",
	L"override_vertex_count",
	L"uav_byte_stride",
	L"iteration",
	L"filter_index",
	L"expand_region_copy",
	L"deny_cpu_read",
	L"match_priority",
	L"dx12_skin_group",
	L"dx12_skin_role",
	L"auto_lod",
	L"lod_group",
	L"lod_level",
	L"lod_role",
	L"lod_slot",
	L"lod_reference",
	L"lod_bone_map",
	L"lod_source_poses",
	L"lod_target_poses",
	L"lod_source_parts",
	L"lod_target_parts",
	TEXTURE_OVERRIDE_FUZZY_MATCHES,
	TEXTURE_OVERRIDE_DRAW_CALL_MATCHES,
	NULL
};
// List of keys for fuzzy matching that cannot be used together with hash:
const wchar_t *const TextureOverrideFuzzyMatchesIniKeys[] = {
	TEXTURE_OVERRIDE_FUZZY_MATCHES,
	NULL
};

static void parse_fuzzy_numeric_match_expression_error(const wchar_t *text)
{
	IniWarningW(L"Unable to parse expression - must be in the simple form:\n"
	           "    [ operator ] value | field_name [ * field_name ] [ * multiplier ] [ / divider ]\n"
	           "    Parse error on text: \"%ls\"\n", text);
}

static bool parse_fuzzy_field_name(const wchar_t **ptr, FuzzyMatchOperandType *field_type)
{
	bool ret;

	// whitespace
	for (; **ptr == L' '; ++*ptr);

	if (!wcsncmp(*ptr, L"width", 5)) {
		*field_type = FuzzyMatchOperandType::WIDTH;
		*ptr += 5;
	} else if (!wcsncmp(*ptr, L"height", 6)) {
		*field_type = FuzzyMatchOperandType::HEIGHT;
		*ptr += 6;
	} else if (!wcsncmp(*ptr, L"depth", 5)) {
		*field_type = FuzzyMatchOperandType::DEPTH;
		*ptr += 5;
	} else if (!wcsncmp(*ptr, L"array", 5)) {
		*field_type = FuzzyMatchOperandType::ARRAY;
		*ptr += 5;
	} else if (!wcsncmp(*ptr, L"res_width", 9)) {
		*field_type = FuzzyMatchOperandType::RES_WIDTH;
		*ptr += 9;
	} else if (!wcsncmp(*ptr, L"res_height", 10)) {
		*field_type = FuzzyMatchOperandType::RES_HEIGHT;
		*ptr += 10;
	}

	// Check field name terminated by whitespace
	ret = (**ptr == L'\0' || **ptr == L' ');

	// whitespace
	for (; **ptr == L' '; ++*ptr);

	return ret;
}

static void parse_fuzzy_numeric_match_expression(const wchar_t *setting, FuzzyMatch *matcher)
{
	const wchar_t *ptr = setting;
	int ret, len;

	// For now we're just supporting fairly simple expressions in the form:
	//
	//   [ operator ] ( value | ( field_name [ * multiplier ] [ / divider ] ) )
	//
	//     operator   =   "=" | "!" | "<" | ">" | "<=" | ">="
	//     field_name =   "width" | "height" | "depth" | "array" | "res_width" | "res_height"
	//     value, multiplier and divider are integers.
	//
	// That should be enough to match most things we need, including aspect
	// ratios, downsampled resources, etc. We can add a full expression
	// parser later if we really want.

	// operator. Make sure to check <= before < because of overlapping prefix:
	if (!wcsncmp(ptr, L"<=", 2)) {
		matcher->op = FuzzyMatchOp::LESS_EQUAL;
		ptr += 2;
	} else if (!wcsncmp(ptr, L">=", 2)) {
		matcher->op = FuzzyMatchOp::GREATER_EQUAL;
		ptr += 2;
	} else if (!wcsncmp(ptr, L"=", 1)) {
		matcher->op = FuzzyMatchOp::EQUAL;
		ptr++;
	} else if (!wcsncmp(ptr, L"!", 1)) {
		matcher->op = FuzzyMatchOp::NOT_EQUAL;
		ptr++;
	} else if (!wcsncmp(ptr, L"<", 1)) {
		matcher->op = FuzzyMatchOp::LESS;
		ptr++;
	} else if (!wcsncmp(ptr, L">", 1)) {
		matcher->op = FuzzyMatchOp::GREATER;
		ptr++;
	} else {
		matcher->op = FuzzyMatchOp::EQUAL;
	}

	// whitespace
	for (; *ptr == L' '; ptr++);

	// Try parsing remaining string as integer. Has to reach end of string.
	ret = swscanf_s(ptr, L"%u%n", &matcher->val, &len);
	if (ret != 0 && ret != EOF && len == wcslen(ptr))
		return;

	// field_name
	if (!parse_fuzzy_field_name(&ptr, &matcher->rhs_type1))
		return parse_fuzzy_numeric_match_expression_error(ptr);

	// numerator
	if (*ptr == L'*') {
		ret = swscanf_s(++ptr, L"%u%n", &matcher->numerator, &len);
		if (ret != 0 && ret != EOF) {
			ptr += len;
		} else {
			// No numerator (yet?). Check for 2nd named field? In
			// RE7: 'match_byte_width = res_width * res_height'
			if (!parse_fuzzy_field_name(&ptr, &matcher->rhs_type2))
				return parse_fuzzy_numeric_match_expression_error(ptr);

			// numerator?
			if (*ptr == L'*') {
				ret = swscanf_s(++ptr, L"%u%n", &matcher->numerator, &len);
				if (ret == 0 || ret == EOF)
					return parse_fuzzy_numeric_match_expression_error(ptr);
				ptr += len;
			}
		}
	}

	// whitespace
	for (; *ptr == L' '; ptr++);

	// denominator
	if (*ptr == L'/') {
		ret = swscanf_s(++ptr, L"%u%n", &matcher->denominator, &len);
		if (ret == 0 || ret == EOF)
			return parse_fuzzy_numeric_match_expression_error(ptr);
		if (matcher->denominator == 0) {
			matcher->denominator = 1;
			IniWarningW(L"Denominator is zero: %ls\n", ptr);
			return;
		}
		ptr += len;
	}

	if (*ptr)
		return parse_fuzzy_numeric_match_expression_error(ptr);
}

static void parse_texture_override_common(const wchar_t *id, TextureOverride *override, bool register_command_lists)
{
	wchar_t setting[MAX_PATH];
	bool found;

	// Priority can be used for both fuzzy resource description matching
	// and draw context matching. It can also indicate that a duplicate
	// hash is intentional, since it defines an order between the sections.
	override->priority = GetIniInt(id, L"match_priority", 0, &found);
	if (found)
		override->has_match_priority = true;

	override->format = GetIniInt(id, L"Format", -1, NULL);
	override->width = GetIniInt(id, L"Width", -1, NULL);
	override->height = GetIniInt(id, L"Height", -1, NULL);
	override->width_multiply = GetIniFloat(id, L"width_multiply", 1.0f, NULL);
	override->height_multiply = GetIniFloat(id, L"height_multiply", 1.0f, NULL);

	if (G->allow_buffer_resize) 
	{
		// Handle buffer resize aka vertex limit raise feature.
		int override_vertex_count = GetIniInt(id, L"override_vertex_count", -1, &found);
		if (override_vertex_count > 0) {
			// Ensure that stride is specified.
			int override_byte_stride = GetIniInt(id, L"override_byte_stride", -1, NULL);
			if (override_byte_stride <= 0) {
				LogOverlayW(LOG_DIRE, L"Failed to detect stride for override_vertex_count=%d, please set override_byte_stride!\n - [%ls]\n", override_vertex_count, override->ini_section.c_str());
				return;
			}
			// Override buffer size according to section params.
			override->override_byte_width = override_byte_stride * override_vertex_count;

			// Handle UAV resize
			int uav_byte_stride = GetIniInt(id, L"uav_byte_stride", -1, &found);
			if (uav_byte_stride > 0) {
				// Use StructureByteStride override (useful when actual buffer stride is different from the one declared by a game)
				override->override_num_elements = override_vertex_count * override_byte_stride / uav_byte_stride;
			} else {
				// Use VertexCount override
				override->override_num_elements = override_vertex_count;
			}
		} else if (wcsstr(override->ini_section.c_str(), L"VertexLimitRaise") != 0) {
			// Fall back to ~8MB buffer to mimic original GIMI behaviour if `VertexLimitRaise` keyword is found in the section header.
			override->override_byte_width = 8800000;
		} else {
			// Do not override original buffer size.
			override->override_byte_width = -1;
		}
	}
	
	if (GetIniString(id, L"Iteration", 0, setting, MAX_PATH))
	{
		// TODO: This supports more iterations than the
		// ShaderOverride iteration parameter, and it's not
		// clear why there is a difference. This seems like the
		// better way, but should change it to use my list
		// parsing code rather than hard coding a maximum of 10
		// supported iterations.
		override->iterations.clear();
		override->iterations.push_back(0);
		int id[10] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		swscanf_s(setting, L"%d,%d,%d,%d,%d,%d,%d,%d,%d,%d", id + 0, id + 1, id + 2, id + 3, id + 4, id + 5, id + 6, id + 7, id + 8, id + 9);
		for (int j = 0; j < 10; ++j)
		{
			if (id[j] <= 0) break;
			override->iterations.push_back(id[j]);
			LogInfo("  Iteration=%d\n", id[j]);
		}
	}

	override->filter_index = GetIniFloat(id, L"filter_index", FLT_MAX, NULL);

	override->expand_region_copy = GetIniBool(id, L"expand_region_copy", false, NULL);
	override->deny_cpu_read = GetIniBool(id, L"deny_cpu_read", false, NULL);

	// Draw call context matching:
	if (GetIniStringAndLog(id, L"match_first_vertex", 0, setting, MAX_PATH)) {
		parse_fuzzy_numeric_match_expression(setting, &override->match_first_vertex);
		override->has_draw_context_match = true;
	}
	if (GetIniStringAndLog(id, L"match_first_index", 0, setting, MAX_PATH)) {
		parse_fuzzy_numeric_match_expression(setting, &override->match_first_index);
		override->has_draw_context_match = true;
	}
	if (GetIniStringAndLog(id, L"match_first_instance", 0, setting, MAX_PATH)) {
		parse_fuzzy_numeric_match_expression(setting, &override->match_first_instance);
		override->has_draw_context_match = true;
	}
	if (GetIniStringAndLog(id, L"match_vertex_count", 0, setting, MAX_PATH)) {
		parse_fuzzy_numeric_match_expression(setting, &override->match_vertex_count);
		override->has_draw_context_match = true;
	}
	if (GetIniStringAndLog(id, L"match_index_count", 0, setting, MAX_PATH)) {
		parse_fuzzy_numeric_match_expression(setting, &override->match_index_count);
		override->has_draw_context_match = true;
	}
	if (GetIniStringAndLog(id, L"match_instance_count", 0, setting, MAX_PATH)) {
		parse_fuzzy_numeric_match_expression(setting, &override->match_instance_count);
		override->has_draw_context_match = true;
	}

	ParseCommandList(id, &override->command_list, &override->post_command_list, TextureOverrideIniKeys, register_command_lists);
}

static bool texture_override_section_has_fuzzy_match_keys(const IniSection &section)
{
	for (int i = 0; TextureOverrideFuzzyMatchesIniKeys[i]; i++) {
		if (section.kv_map.contains(TextureOverrideFuzzyMatchesIniKeys[i]))
			return true;
	}

	return false;
}

template <class T>
static bool parse_masked_flags_field(const wstring setting, unsigned *val, unsigned *mask,
		struct EnumName_t<const wchar_t *, T> *enum_names)
{
	std::vector<std::wstring> tokens;
	std::wstring token;
	int ret, len1, len2;
	unsigned i;
	bool use_mask = false;
	bool set;
	unsigned tmp;

	// Allow empty strings and 0 to indicate it matches 0 / 0xffffffff:
	if (!setting.size() || !setting.compare(L"0")) {
		*val = 0;
		*mask = 0xffffffff;
		LogInfo("    Using: 0x%08x / 0x%08x\n", *val, *mask);
		return true;
	}

	// Try parsing the field as a hex string with an optional mask:
	ret = swscanf_s(setting.c_str(), L"0x%x%n / 0x%x%n", val, &len1, mask, &len2);
	if (ret != 0 && ret != EOF && (len1 == setting.length() || len2 == setting.length())) {
		if (ret == 2)
			*mask = 0xffffffff;
		LogInfo("    Using: 0x%08x / 0x%08x\n", *val, *mask);
		return true;
	}

	tokens = split_string(&setting, L' ');
	*val = 0;
	*mask = 0;

	for (i = 0; i < tokens.size(); i++) {
		if (tokens[i][0] == L'+') {
			token = tokens[i].substr(1);
			use_mask = true;
			set = true;
		} else if (tokens[i][0] == L'-') {
			token = tokens[i].substr(1);
			use_mask = true;
			set = false;
		} else {
			token = tokens[i];
			set = true;
		}

		tmp = (unsigned)lookup_enum_val<const wchar_t*, T>
			(enum_names, token.c_str(), (T)0);

		if (!tmp) {
			IniWarningW(L"Invalid flag %ls\n", token.c_str());
			return false;
		}

		if ((*mask & tmp) == tmp) {
			IniWarningW(L"Duplicate flag %ls\n", token.c_str());
			return false;
		}

		*mask |= tmp;
		if (set)
			*val |= tmp;
	}

	if (!use_mask)
		*mask = 0xffffffff;
	LogInfo("    Using: 0x%08x / 0x%08x\n", *val, *mask);

	return true;
}

static void parse_texture_override_fuzzy_match(const wchar_t *section, FuzzyTextureOverrides &overrides)
{
	FuzzyMatchResourceDesc *fuzzy;
	wchar_t setting[MAX_PATH];
	bool found;
	int ival;

	fuzzy = new FuzzyMatchResourceDesc(section);

	ival = GetIniEnum(section, L"match_type",
			D3D11_RESOURCE_DIMENSION_UNKNOWN, &found,
			L"D3D11_RESOURCE_DIMENSION_", ResourceDimensions,
			ARRAYSIZE(ResourceDimensions), 1);
	fuzzy->set_resource_type((D3D11_RESOURCE_DIMENSION)ival);

	// We always use match_usage=default if it is not explicitly specified,
	// since forcing the stereo mode doesn't make much sense for other
	// usage types and forcing immutable resources to mono/stereo is
	// suspected, though not confirmed of possibly contributing to some
	// driver crashes, and this shouldn't hurt if that is not the case:
	// https://forums.geforce.com/default/topic/1029242/3d-vision/mass-effect-andromeda-100-plus-10-3d-vision-ready-fix/post/5279617/#5279617
	//
	// If someone needs to match a different usage type they can always
	// explicitly specify it, or match by hash.
	ival = GetIniEnum(section, L"match_usage",
			D3D11_USAGE_DEFAULT, &found, L"D3D11_USAGE_",
			ResourceUsage, ARRAYSIZE(ResourceUsage), 0);
	fuzzy->Usage.op = FuzzyMatchOp::EQUAL;
	fuzzy->Usage.val = ival;

	// Flags
	if (GetIniStringAndLog(section, L"match_bind_flags", 0, setting, MAX_PATH)) {
		if (parse_masked_flags_field(setting, &fuzzy->BindFlags.val, &fuzzy->BindFlags.mask, CustomResourceBindFlagNames)) {
			fuzzy->BindFlags.op = FuzzyMatchOp::EQUAL;
		}
	}
	if (GetIniStringAndLog(section, L"match_cpu_access_flags", 0, setting, MAX_PATH)) {
		if (parse_masked_flags_field(setting, &fuzzy->CPUAccessFlags.val, &fuzzy->CPUAccessFlags.mask, ResourceCPUAccessFlagNames)) {
			fuzzy->CPUAccessFlags.op = FuzzyMatchOp::EQUAL;
		}
	}
	if (GetIniStringAndLog(section, L"match_misc_flags", 0, setting, MAX_PATH)) {
		if (parse_masked_flags_field(setting, &fuzzy->MiscFlags.val, &fuzzy->MiscFlags.mask, ResourceMiscFlagNames)) {
			fuzzy->MiscFlags.op = FuzzyMatchOp::EQUAL;
		}
	}

	// Format string
	if (GetIniStringAndLog(section, L"match_format", 0, setting, MAX_PATH)) {
		fuzzy->Format.val = ParseFormatString(setting, true);
		if (fuzzy->Format.val == (DXGI_FORMAT)-1)
			IniWarningW(L"Unknown format \"%ls\"\n", setting);
		else
			fuzzy->Format.op = FuzzyMatchOp::EQUAL;
	}

	// Simple numeric expressions:
	if (GetIniStringAndLog(section, L"match_byte_width", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->ByteWidth);
	if (GetIniStringAndLog(section, L"match_stride", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->StructureByteStride);
	if (GetIniStringAndLog(section, L"match_mips", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->MipLevels);
	if (GetIniStringAndLog(section, L"match_width", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->Width);
	if (GetIniStringAndLog(section, L"match_height", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->Height);
	if (GetIniStringAndLog(section, L"match_depth", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->Depth);
	if (GetIniStringAndLog(section, L"match_array", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->ArraySize);
	if (GetIniStringAndLog(section, L"match_msaa", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->SampleDesc_Count);
	if (GetIniStringAndLog(section, L"match_msaa_quality", 0, setting, MAX_PATH))
		parse_fuzzy_numeric_match_expression(setting, &fuzzy->SampleDesc_Quality);

	if (!fuzzy->update_types_matched()) {
		IniWarningW(L"Section can never match any resources\n - [%ls]\n", section);
		delete fuzzy;
		return;
	}

	parse_texture_override_common(section, fuzzy->texture_override, true);
	fuzzy->texture_override->desktop_ini_id = DesktopChannelRegisterIniPath(GetIniSectionSource(section));

	if (!overrides.insert(std::shared_ptr<FuzzyMatchResourceDesc>(fuzzy)).second) {
		IniWarning("BUG: Unexpected error inserting fuzzy texture override\n");
		DoubleBeepExit();
	}
}

static void warn_if_duplicate_texture_hash(const TextureOverride *override, uint32_t hash, const TextureOverrideList &overrides)
{
	if (override->allows_duplicate_hash())
		return;

	for (const auto &other : overrides) {
		if (&other == override)
			continue;

		// Duplicate hashes are permitted (or at least not warned about) for:
		// 1. Fuzzy resource description matching (no hash - will have bailed above)
		// 2. Draw context matching
		// 3. Whenever a match_priority has been specified
		if (other.allows_duplicate_hash())
			continue;

		IniWarningW(L"Possible Mod Conflict: Duplicate TextureOverride hash=%08lx\n"
			   "[%ls]\n"
			   "[%ls]\n"
			   "If this is intentional, add a match_priority=n to suppress warning and disambiguate order\n",
			   hash, other.ini_section.c_str(), override->ini_section.c_str());
	}
}

static void index_byte_width_override(TextureOverride* override, uint32_t hash, map<uint32_t, int>& max_byte_width_map)
{
	map<uint32_t, int>::iterator max_byte_width;

	max_byte_width = max_byte_width_map.find(hash);
	if (max_byte_width == max_byte_width_map.end() || max_byte_width->second < override->override_byte_width) {
		max_byte_width_map[hash] = override->override_byte_width;
	}
}

static void update_byte_width_overrides(map<uint32_t, int>& max_byte_width_map, TextureOverrideMap &overrides)
{
	map<uint32_t, int>::iterator max_byte_width;

	TextureOverrideMap::iterator i;
	TextureOverrideList::iterator j;
	TextureOverride* t;

	for (max_byte_width = max_byte_width_map.begin(); max_byte_width != max_byte_width_map.end(); max_byte_width++) {
		//IniWarningW(L"Evaluated target size for %08lx buffer: %d", max_byte_width->first, max_byte_width->second);

		i = overrides.find(max_byte_width->first);

		if (i == overrides.end())
			return;

		for (j = i->second.begin(); j != i->second.end(); j++) {
			t = &(*j);
			if (t->override_byte_width < max_byte_width->second) {
				//IniWarningW(L"Updated target size for %08lx buffer: %d -> %d\n - [%ls]\n", max_byte_width->first, t->override_byte_width, max_byte_width->second, t->ini_section.c_str());
				t->override_byte_width = max_byte_width->second;
			}
			//else {
			//	IniWarningW(L"Skipped target size update for %08lx buffer (%d -> %d)!\n - [%ls]\n", max_byte_width->first, t->override_byte_width, max_byte_width->second, t->ini_section.c_str());
			//}
		}
	}
}

struct SkinPositionLayout {
	int count;
	bool native_weights;
	auto operator<=>(const SkinPositionLayout &) const = default;
};

struct SkinPosition {
	const CustomResource *vertices;
	SkinPositionLayout layout;
	bool operator==(const SkinPosition &) const = default;
};

struct SkinBinding {
	const ResourceCopyOperation *command;
	const CustomResource *resource;
	bool index;
	bool unconditional;
	int index_count;
};

struct SkinOverrideCommands {
	std::vector<SkinPosition> positions;
	std::map<std::pair<const ResourceCopyOperation *, bool>, SkinBinding> bindings;
	const CustomResource *draw_texcoord = nullptr;
	const CustomResource *weights = nullptr;
	bool conflicting_weights = false;
	unsigned ib_writes = 0, uv_writes = 0;
	bool vb0_written = false;
};

enum class SkinWeights { NATIVE, REPLACEMENT, UNKNOWN };

struct SkinInputState {
	const CustomResource *vertices = nullptr;
	SkinWeights weights = SkinWeights::NATIVE;
	std::map<const CustomResource *, const CustomResource *> references;
	auto operator<=>(const SkinInputState &) const = default;
};

using SkinInputs = std::set<SkinInputState>;

struct SkinCommandScan {
	std::array<const CommandList *, MAX_COMMAND_LIST_RECURSION + 1> stack;
	std::unordered_map<const CommandList *, unsigned> unchanged_depth;
	size_t effects = 0;
};

static bool static_draw_count(DrawCommand *draw, int *count, unsigned start_arg = 1)
{
	float value, start;
	if (!draw->args[0].static_evaluate(&value) || value <= 0 || value >= (float)INT_MAX || value != floorf(value)
	    || !draw->args[start_arg].static_evaluate(&start) || start != 0)
		return false;
	*count = (int)value;
	return true;
}

static bool static_skin_draw_count(DrawCommand *draw, int *count)
{
	if (draw->type == DrawCommandType::DRAW)
		return static_draw_count(draw, count);
	float instances, first_instance;
	return draw->type == DrawCommandType::DRAW_INSTANCED
		&& draw->args[1].static_evaluate(&instances) && instances == 1
		&& draw->args[3].static_evaluate(&first_instance) && first_instance == 0
		&& static_draw_count(draw, count, 2);
}

static bool is_skin_file_buffer(const CustomResource *resource)
{
	return resource && !resource->filename.empty() && resource->override_type == CustomResourceType::BUFFER;
}

static const CustomResource *skin_file_source(const SkinInputState &input, const CustomResource *resource)
{
	const auto ref = input.references.find(resource);
	if (ref != input.references.end())
		return ref->second;
	return is_skin_file_buffer(resource) ? resource : nullptr;
}

static SkinInputs merge_skin_branches(SkinInputs yes, SkinInputs no)
{
	constexpr size_t reference_state_limit = 64;
	yes.merge(no);
	if (yes.size() <= reference_state_limit)
		return yes;

	// Independent reference assignments can multiply paths without changing
	// the bound skin inputs. Keep only file sources that those paths agree on.
	std::map<std::pair<const CustomResource *, SkinWeights>, SkinInputState> merged;
	for (const auto &input : yes) {
		auto [entry, inserted] = merged.try_emplace(std::pair{ input.vertices, input.weights }, input);
		if (inserted)
			continue;
		auto &known = entry->second.references;
		for (auto &[resource, source] : known) {
			if (source != skin_file_source(input, resource))
				source = nullptr;
		}
		for (const auto &[resource, source] : input.references) {
			if (source != (is_skin_file_buffer(resource) ? resource : nullptr))
				known.try_emplace(resource, nullptr);
		}
	}

	SkinInputs inputs;
	for (auto &[layout, input] : merged) {
		std::erase_if(input.references, [](const auto &ref) {
			return !ref.second && !is_skin_file_buffer(ref.first);
		});
		inputs.insert(std::move(input));
	}
	return inputs;
}

static SkinInputs scan_skin_commands(const CommandList &list, SkinInputs inputs,
		SkinOverrideCommands *found, SkinCommandScan &scan, unsigned depth = 0)
{
	auto &stack = scan.stack;
	if (depth > MAX_COMMAND_LIST_RECURSION || std::find(stack.begin(), stack.begin() + depth, &list) != stack.begin() + depth) {
		++scan.effects;
		return {};
	}
	stack[depth] = &list;
	bool unconditional = depth == 0 && !list.post;
	const CustomResource *texcoord = nullptr;
	bool bound_weights = false;
	for (size_t i = 0; i < list.commands.size() && !inputs.empty(); ++i) {
		auto *command = list.commands[i].get();
		if (const auto *copy = dynamic_cast<const ResourceCopyOperation *>(command)) {
			const auto &dst = copy->dst;
			const bool this_slot = dst.type == ResourceCopyTargetType::THIS_RESOURCE;
			const bool index = this_slot || dst.type == ResourceCopyTargetType::INDEX_BUFFER;
			const bool vertex = dst.type == ResourceCopyTargetType::VERTEX_BUFFER;
			const bool dynamic_slot = this_slot || (vertex && (dst.slot_expression || dst.IsRange()));
			const bool uv = dynamic_slot || (vertex && dst.slot == 1);
			const bool skin_input = dynamic_slot || (vertex && (dst.slot == 0 || dst.slot == 2));
			if (index || uv || skin_input)
				++scan.effects;
			found->ib_writes += index;
			found->uv_writes += uv;
			found->vb0_written |= dynamic_slot || (vertex && dst.slot == 0);
			const auto *source = copy->src.StaticCustomResource();
			if (dynamic_slot || (vertex && dst.slot == 1))
				texcoord = !dynamic_slot && is_skin_file_buffer(source) ? source : nullptr;
			if (dynamic_slot || (vertex && dst.slot == 2)) {
				bound_weights = !dynamic_slot && is_skin_file_buffer(source);
				found->conflicting_weights |= !bound_weights || (found->weights && found->weights != source);
				found->weights = source;
			}
			const auto *destination = dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE ? dst.StaticCustomResource() : nullptr;
			if (index || uv) {
				int index_count = 0;
				if (index && i + 1 < list.commands.size()) {
					auto *draw = dynamic_cast<DrawCommand *>(list.commands[i + 1].get());
					float base;
					if (draw && draw->type == DrawCommandType::DRAW_INDEXED
					    && draw->args[2].static_evaluate(&base) && base == 0)
						static_draw_count(draw, &index_count);
				}
				for (const auto &input : inputs) {
					const auto *resource = skin_file_source(input, source);
					const bool direct_binding = unconditional && !dynamic_slot && resource == source;
					for (const bool is_index : { false, true }) {
						if (is_index ? !index : !uv)
							continue;
						auto [binding, added] = found->bindings.try_emplace(std::pair{copy, is_index},
							SkinBinding{ copy, resource, is_index, direct_binding, is_index ? index_count : 0 });
						if (!added) {
							if (binding->second.resource != resource)
								binding->second.resource = nullptr;
							binding->second.unconditional &= direct_binding;
						}
					}
				}
			}
			if (skin_input || destination) {
				SkinInputs next;
				for (auto input : inputs) {
					const auto *resource = skin_file_source(input, source);
					if (destination) {
						const bool reference = (copy->options & ResourceCopyOptions::REFERENCE)
							&& copy->src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE;
						if ((reference && resource) || is_skin_file_buffer(destination))
							input.references[destination] = reference ? resource : nullptr;
						else
							input.references.erase(destination);
					} else if (dynamic_slot) {
						input.vertices = nullptr;
						input.weights = SkinWeights::UNKNOWN;
					} else if (dst.slot == 0) {
						// A shape-key result can replace the base positions without changing
						// their layout. This proves palette compatibility, not mesh identity.
						if (input.vertices && source && source->override_type == CustomResourceType::RAW_BUFFER &&
						    (copy->options & ResourceCopyOptions::UNLESS_NULL) &&
						    source->filename == input.vertices->filename && source->override_stride == input.vertices->override_stride)
							input.vertices = source;
						else
							input.vertices = resource;
					} else {
						input.weights = resource ? SkinWeights::REPLACEMENT : SkinWeights::UNKNOWN;
					}
					next.insert(std::move(input));
				}
				inputs = std::move(next);
			}
		} else if (auto *branch = dynamic_cast<IfCommand *>(command)) {
			const auto &yes_list = list.post ? branch->true_commands_post : branch->true_commands_pre;
			const auto &no_list = list.post ? branch->false_commands_post : branch->false_commands_pre;
			float condition;
			if (branch->expression.static_evaluate(&condition)) {
				inputs = scan_skin_commands(condition ? *yes_list : *no_list, std::move(inputs), found, scan, depth + 1);
			} else {
				auto yes = scan_skin_commands(*yes_list, inputs, found, scan, depth + 1);
				auto no = scan_skin_commands(*no_list, std::move(inputs), found, scan, depth + 1);
				inputs = merge_skin_branches(std::move(yes), std::move(no));
			}
			unconditional = false;
		} else if (auto *draw = dynamic_cast<DrawCommand *>(command)) {
			int count;
			if (static_skin_draw_count(draw, &count)) {
				++scan.effects;
				for (const auto &input : inputs)
					if (input.vertices && input.weights != SkinWeights::UNKNOWN)
						found->positions.push_back({ input.vertices, { count, input.weights == SkinWeights::NATIVE } });
			}
		} else if (const auto *run = dynamic_cast<const RunExplicitCommandList *>(command)) {
			// A shared list may be called by hundreds of branches. With no
			// incoming references, its reference assignments are independent
			// of the bound vertices and weights. Reuse only complete scans
			// that left both the inputs and the collected evidence untouched.
			auto visit = [&](const CommandList &target) {
				const bool independent = inputs.size() == 1 && inputs.begin()->references.empty();
				if (independent) {
					auto it = scan.unchanged_depth.find(&target);
					if (it != scan.unchanged_depth.end() && depth + 1 <= it->second)
						return;
				}
				const auto before = scan.effects;
				inputs = scan_skin_commands(target, std::move(inputs), found, scan, depth + 1);
				if (independent && before == scan.effects && inputs.size() == 1 && inputs.begin()->references.empty())
					scan.unchanged_depth[&target] = depth + 1;
			};
			const auto &section = *run->command_list_section;
			if (!list.post || run->run_pre_and_post_together)
				visit(section.command_list);
			if (list.post || run->run_pre_and_post_together)
				visit(section.post_command_list);
			unconditional = false;
		} else if (dynamic_cast<const AbortCommand *>(command)) {
			++scan.effects;
			return {};
		} else if (!dynamic_cast<const SkipCommand *>(command)) {
			unconditional = false;
			const auto *check = dynamic_cast<const CheckTextureOverrideCommand *>(command);
			if (check && check->target.type == ResourceCopyTargetType::INDEX_BUFFER && texcoord && bound_weights)
				found->draw_texcoord = texcoord;
			if (dynamic_cast<const RunCustomShaderCommand *>(command) || check) {
				++scan.effects;
				++found->ib_writes;
				++found->uv_writes;
				found->vb0_written = true;
				inputs = { { nullptr, SkinWeights::UNKNOWN } };
			}
		}
	}
	return inputs;
}

static bool same_skin_position(const TextureOverride &a, const TextureOverride &b)
{
	if (!a.post_command_list.commands.empty() || !b.post_command_list.commands.empty()
	    || a.has_draw_context_match || b.has_draw_context_match
	    || std::tie(a.override_byte_width, a.override_num_elements, a.expand_region_copy, a.deny_cpu_read, a.filter_index, a.iterations)
	       != std::tie(b.override_byte_width, b.override_num_elements, b.expand_region_copy, b.deny_cpu_read, b.filter_index, b.iterations))
		return false;
	// Only collapse aliases whose commands have the same observable effects.
	return std::ranges::equal(a.command_list.commands, b.command_list.commands, [](const auto &left, const auto &right) {
		if (dynamic_cast<const SkipCommand *>(left.get()))
			return dynamic_cast<const SkipCommand *>(right.get()) != nullptr;
		if (const auto *copy = dynamic_cast<const ResourceCopyOperation *>(left.get())) {
			const auto *other = dynamic_cast<const ResourceCopyOperation *>(right.get());
			return other && copy->options == other->options && copy->src.StaticCustomResource()
				&& copy->src.StaticCustomResource() == other->src.StaticCustomResource()
				&& copy->src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && other->src.type == copy->src.type
				&& copy->src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && other->src.evaluation_mode == copy->src.evaluation_mode
				&& copy->dst.type == ResourceCopyTargetType::VERTEX_BUFFER && other->dst.type == copy->dst.type
				&& !copy->dst.slot_expression && !other->dst.slot_expression && !copy->dst.IsRange() && !other->dst.IsRange()
				&& copy->dst.slot == other->dst.slot;
		}
		auto *draw = dynamic_cast<DrawCommand *>(left.get());
		auto *other = dynamic_cast<DrawCommand *>(right.get());
		int count, other_count;
		return draw && other && other->type == draw->type
			&& static_skin_draw_count(draw, &count) && static_skin_draw_count(other, &other_count) && count == other_count;
	});
}

struct SkinBindingSize {
	uint64_t minimum_vertices = 0;
	uint64_t uv_vertices = 0;
};

static std::pair<UINT, UINT> index_extrema(const uint8_t *data, UINT count, UINT width)
{
	UINT low = UINT_MAX, high = 0;
	for (UINT i = 0; i < count; ++i, data += width) {
		UINT vertex = 0;
		memcpy(&vertex, data, width);
		low = (std::min)(low, vertex);
		high = (std::max)(high, vertex);
	}
	return {low, high};
}

static SkinBindingSize skin_binding_size(const SkinBinding &binding)
{
	const auto &copy = *binding.command;
	const auto &resource = *binding.resource;
	if (resource.written_by_command_list || resource.override_byte_width > 0
	    || copy.src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return {};
	int stride = resource.override_stride;
	if (binding.index) {
		if (!binding.index_count)
			return {};
		stride = Dx12IndexWidth(resource.override_format);
	}
	if (stride <= 0)
		return {};

	const uint64_t expected = (uint64_t)binding.index_count * stride;
	// A link's attributes describe the link, but the binding uses its target.
	WIN32_FILE_ATTRIBUTE_DATA attrs;
	if (GetFileAttributesExW(resource.filename.c_str(), GetFileExInfoStandard, &attrs)
			&& !(attrs.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
		const uint64_t bytes = (uint64_t)attrs.nFileSizeHigh << 32 | attrs.nFileSizeLow;
		if (!binding.index)
			return { 0, bytes % stride ? 0 : bytes / stride };
		if (bytes != expected)
			return {};
	}

	FileContents file;
	if (!file.open(resource.filename.c_str()))
		return {};
	if (!binding.index)
		return { 0, file.identity.size % stride ? 0 : file.identity.size / stride };
	if (file.identity.size != expected || !file.read())
		return {};
	const auto last_vertex = index_extrema(file.data, binding.index_count, stride).second;
	// A strip-cut value is indistinguishable here from an out-of-range index.
	if (last_vertex == (stride == 2 ? UINT16_MAX : UINT32_MAX))
		return {};
	return { (uint64_t)last_vertex + 1 };
}

struct SkinCandidateHash {
	size_t operator()(const Dx12SkinCandidate &candidate) const
	{
		const uint64_t fields[] = {
			candidate.position, candidate.ib, candidate.texcoord,
			reinterpret_cast<uintptr_t>(candidate.override), reinterpret_cast<uintptr_t>(candidate.binding),
			candidate.unconditional, candidate.original_position, candidate.shared_directory,
			candidate.native_weights, candidate.vertices, candidate.spare_uv_vertices,
		};
		return crc32c_hw(0, fields, sizeof(fields));
	}
};

bool LodProgram::accepts(const TextureOverride &section, SkinRole role) const
{
	const auto it = declarations.find(&section);
	return it == declarations.end() || (it->second.enabled &&
		(it->second.role == SkinRole::NONE || it->second.role == role));
}

static uint32_t lod_vertices(const CustomResource &resource)
{
	if (!is_skin_file_buffer(&resource) || resource.written_by_command_list ||
	    resource.override_byte_width > 0 || resource.override_stride <= 0)
		return 0;
	FileContents file;
	if (!file.open(resource.filename.c_str()) || file.identity.size > UINT32_MAX ||
	    file.identity.size % resource.override_stride)
		return 0;
	return uint32_t(file.identity.size / resource.override_stride);
}

static uint32_t lod_bone_count(const CustomResource &weights, uint32_t vertices)
{
	struct Vertex {
		float weights[4];
		uint32_t indices[4];
	};
	FileContents file;
	if (weights.override_stride != sizeof(Vertex) || !file.open(weights.filename.c_str()) ||
	    file.identity.size < uint64_t(vertices) * sizeof(Vertex) || file.identity.size > 32 * 1024 * 1024 || !file.read())
		return 0;
	uint32_t highest = 0;
	for (uint32_t i = 0; i < vertices; ++i) {
		Vertex vertex;
		memcpy(&vertex, file.data + i * sizeof(Vertex), sizeof(Vertex));
		float sum = 0;
		for (int j = 0; j < 4; ++j) {
			const float weight = vertex.weights[j];
			if (!(weight >= 0 && weight <= 1))
				return 0;
			sum += weight;
			highest = (std::max)(highest, vertex.indices[j]);
		}
		if (sum < 0.99f || sum > 1.01f)
			return 0;
	}
	return highest + 1;
}

static void infer_skin_candidates(const TextureOverrideMap &texture_overrides, LodProgram *lod)
{
	if (!G->extended_rendering && !lod)
		return;

	const bool native = Dx12IsD3D11Game();
	struct SkinNamespace {
		std::map<uint32_t, uint32_t> outputs;
		std::map<const CustomResource *, uint32_t> texcoords;
		struct Blend {
			const CustomResource *texcoord;
			int count, stride;
			bool palette_only;
		};
		std::map<uint32_t, Blend> blends;
		std::map<uint32_t, std::map<SkinPositionLayout, std::set<wstring, WStringInsensitiveLess>>> positions;
		std::vector<std::pair<const TextureOverride *, SkinBinding>> bindings;
	};
	const auto asset_directory = [](const CustomResource *resource) {
		return std::filesystem::path(resource->filename).lexically_normal().parent_path().wstring();
	};
	std::map<wstring, SkinNamespace, WStringInsensitiveLess> namespaces;
	auto &candidates = G->dx12_inferred_skin_candidates;

	SkinCommandScan scan;
	std::map<wstring, uint32_t, WStringInsensitiveLess> owners;
	std::map<std::tuple<const CustomResource *, bool, int>, SkinBindingSize> sizes;
	const auto binding_size = [&](const SkinBinding &binding) {
		if (!lod)
			return skin_binding_size(binding);
		if (binding.command->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
			return SkinBindingSize{};
		auto [it, added] = sizes.try_emplace(std::tuple{binding.resource, binding.index, binding.index_count});
		if (added)
			it->second = skin_binding_size(binding);
		return it->second;
	};
	std::unordered_map<const CustomResource *, uint32_t> vertex_counts;
	std::map<std::pair<const CustomResource *, uint32_t>, uint32_t> bone_counts;
	const auto vertices_in = [&](const CustomResource *resource) {
		auto [entry, added] = vertex_counts.try_emplace(resource);
		if (added)
			entry->second = lod_vertices(*resource);
		return entry->second;
	};
	for (const auto &[hash, overrides] : texture_overrides) {
		for (const auto &override : overrides) {
			const auto role = override.dx12_skin_role;
			if (role != SkinRole::NONE && role != SkinRole::POSITION)
				continue;
			const bool resize = override.override_byte_width > 0 && override.override_num_elements >= 0;
			const bool without_commands = override.command_list.commands.empty() && override.post_command_list.commands.empty();
			SkinOverrideCommands commands;
			if (!without_commands) {
				auto inputs = scan_skin_commands(override.command_list, SkinInputs{ {} }, &commands, scan);
				if (inputs.empty())
					inputs.insert(SkinInputState{ nullptr, SkinWeights::UNKNOWN });
				scan_skin_commands(override.post_command_list, std::move(inputs), &commands, scan);
			}
			if (lod && hash && role == SkinRole::NONE && (resize || commands.vb0_written || commands.weights ||
			    !commands.positions.empty() || !commands.bindings.empty())) {
				const auto &name = ini_sections.at(override.ini_section).ini_namespace;
				const auto owner = owners.try_emplace(name, uint32_t(owners.size())).first->second;
				if (overrides.size() == 1 && !override.has_draw_context_match && override.command_list.commands.size() == 1 &&
				    override.post_command_list.commands.empty() && !lod->declarations.contains(&override)) {
					auto *copy = dynamic_cast<const ResourceCopyOperation *>(override.command_list.commands.front().get());
					if (copy && copy->dst.type == ResourceCopyTargetType::VERTEX_BUFFER && !copy->dst.slot_expression &&
					    !copy->dst.IsRange() && (copy->dst.slot == 0 || copy->dst.slot == 2) &&
					    !(copy->options & ResourceCopyOptions::COPY_MASK) && copy->src.StaticCustomResource()) {
						const auto *resource = copy->src.StaticCustomResource();
						if (const auto count = vertices_in(resource)) {
							lod->streams.emplace(hash, LodStream{&override, copy, resource, count, owner,
								copy->dst.slot ? SkinRole::BLEND : SkinRole::POSITION});
							lod->largest = 4u << 20;
						}
					}
				}
				if (resize && without_commands && overrides.size() == 1 && lod->accepts(override, SkinRole::OUTPUT))
					lod->streams.emplace(hash, LodStream{ &override, nullptr, nullptr,
						uint32_t(override.override_num_elements), owner, SkinRole::OUTPUT });
				if (overrides.size() == 1 && !override.allows_duplicate_hash() &&
				    !commands.conflicting_weights && commands.weights && commands.positions.size() == 1) {
					const auto &[position, layout] = commands.positions.front();
					const auto count = uint32_t(layout.count);
					const auto available = (std::min)({count, vertices_in(position), vertices_in(commands.weights)});
					if (!layout.native_weights && available) {
						auto [entry, added] = bone_counts.try_emplace({commands.weights, available});
						if (added)
							entry->second = lod_bone_count(*commands.weights, available);
						lod->skins.emplace(hash, LodSkin{ &override, position, commands.weights, count, owner, 0, entry->second, available });
						lod->largest = 4u << 20;
					}
				}
				for (const auto &[key, binding] : commands.bindings) {
					auto type = binding.index ? SkinRole::INDEX : SkinRole::TEXCOORD;
					const auto &pre = override.command_list.commands;
					if (!binding.index && binding.resource && binding.resource->override_stride == 32 &&
					    pre.size() == 3 && binding.command == pre[1].get() &&
					    dynamic_cast<SkipCommand *>(pre.front().get())) {
						auto *draw = dynamic_cast<DrawCommand *>(pre.back().get());
						int count;
						if (!draw || draw->type != DrawCommandType::DRAW || !static_draw_count(draw, &count) ||
						    !binding.unconditional || binding.command->StaticFileReference() != binding.resource ||
						    vertices_in(binding.resource) != uint32_t(count) ||
						    overrides.size() != 1 || !override.post_command_list.commands.empty())
							continue;
						type = SkinRole::BLEND;
					}
					if (!binding.resource || !lod->accepts(override, type))
						continue;
					// A preceding material call can make the scan conservative. A full mesh replays
					// that call in order, but an isolated Blend repair cannot assume it ran.
					const bool isolated = binding.unconditional && !commands.vb0_written &&
						(binding.index ? commands.ib_writes : commands.uv_writes) == 1;
					if (!isolated && (!binding.index || binding.command->src.StaticCustomResource() != binding.resource ||
					    binding.command->dst.type != ResourceCopyTargetType::INDEX_BUFFER ||
					    std::ranges::count_if(commands.bindings, [](const auto &item) { return item.second.index; }) != 1 ||
					    !std::ranges::any_of(override.command_list.commands, [&](const auto &op) { return op.get() == binding.command; })))
						continue;
					const auto size = binding_size(binding);
					auto count = binding.index ? size.minimum_vertices : size.uv_vertices;
					if (binding.index && !count && !binding.index_count) {
						FileContents file;
						const auto width = Dx12IndexWidth(binding.resource->override_format);
						if (width && !binding.resource->written_by_command_list && binding.resource->override_byte_width <= 0 &&
						    file.open(binding.resource->filename.c_str()) && file.identity.size && file.identity.size <= (8u << 20) &&
						    file.identity.size % (3 * width) == 0 && file.read())
							count = uint64_t(index_extrema(file.data, uint32_t(file.identity.size / width), width).second) + 1;
					}
					if (count && count <= UINT32_MAX)
						lod->streams.emplace(hash, LodStream{ &override, binding.command, binding.resource, uint32_t(count), owner, type,
							type == SkinRole::BLEND || !isolated || (binding.index && !binding.index_count) });
				}
			}
			if (!G->extended_rendering)
				continue;
			// Branches can retain different resource references at the same weighted draw.
			if (role == SkinRole::NONE && commands.draw_texcoord && !commands.conflicting_weights &&
			    !commands.positions.empty() && !commands.positions.front().layout.native_weights &&
			    overrides.size() == 1 && !override.has_draw_context_match &&
			    std::ranges::all_of(commands.positions, [&](const auto &p) { return p == commands.positions.front(); })) {
				const auto &[vertices, layout] = commands.positions.front();
				auto &assets = namespaces[ini_sections.at(override.ini_section).ini_namespace];
				assets.blends.emplace(hash, SkinNamespace::Blend{commands.draw_texcoord, layout.count,
					vertices->override_stride, vertices->override_type == CustomResourceType::RAW_BUFFER});
			}
			std::erase_if(commands.positions, [](const SkinPosition &position) {
				return position.vertices->override_type == CustomResourceType::RAW_BUFFER;
			});
			if (!native && !commands.positions.empty()) {
				auto &resources = candidates.position_resources[hash];
				for (const auto &position : commands.positions)
					if (std::ranges::find(resources, position.vertices) == resources.end())
						resources.push_back(position.vertices);
			}
			if (role == SkinRole::POSITION)
				continue;
			if (!resize && !without_commands && commands.positions.empty() && commands.bindings.empty())
				continue;
			auto &assets = namespaces[ini_sections.at(override.ini_section).ini_namespace];
			if (resize)
				assets.outputs[hash] = override.override_byte_width;
			else if (without_commands)
				assets.outputs.try_emplace(hash, 0);
			for (const auto &position : commands.positions)
				assets.positions[hash][position.layout].insert(asset_directory(position.vertices));
			for (auto &[command, binding] : commands.bindings) {
				if (!binding.resource)
					continue;
				binding.unconditional &= !commands.vb0_written && (binding.index ? commands.ib_writes : commands.uv_writes) == 1;
				if (!binding.index && binding.unconditional && overrides.size() == 1 && !override.has_draw_context_match) {
					auto [uv, unique] = assets.texcoords.emplace(binding.resource, hash);
					if (!unique)
						uv->second = 0;
				}
				assets.bindings.emplace_back(&override, binding);
			}
		}
	}

	for (const auto &[name, assets] : namespaces) {
		if (assets.outputs.empty())
			continue;
		// A split UV override identifies the same replacement on the skin and indexed paths.
		// Require a unique stream-output resize for the exact replacement layout.
		for (const auto &[blend, binding] : assets.blends) {
			auto uv = assets.texcoords.find(binding.texcoord);
			if (uv == assets.texcoords.end() || !uv->second || binding.stride <= 0)
				continue;
			const auto count = binding.count;
			uint32_t output = 0;
			for (const auto &[hash, bytes] : assets.outputs) {
				if (bytes != uint64_t(count) * binding.stride || texture_overrides.at(hash).size() != 1 ||
				    texture_overrides.at(hash).front().override_num_elements != count)
					continue;
				if (output) {
					output = 0;
					break;
				}
				output = hash;
			}
			if (output) {
				SkinBlendOverride match{output, blend, binding.palette_only};
				auto [entry, added] = G->skin_blend_by_texcoord.emplace(uv->second, match);
				if (!added && entry->second != match)
					entry->second = {};
			}
		}
		if (native || assets.positions.empty())
			continue;
		std::vector<Dx12SkinCandidate> group;
		std::unordered_set<Dx12SkinCandidate, SkinCandidateHash> seen;
		for (const auto &[override, binding] : assets.bindings) {
			const auto size = assets.positions.size() > 1 ? binding_size(binding) : SkinBindingSize{};
			const auto directory = asset_directory(binding.resource);
			std::map<uint32_t, uint32_t> compatible;
			for (const auto &[hash, counts] : assets.positions) {
				if ((uint64_t)counts.rbegin()->first.count < size.minimum_vertices)
					continue;
				const auto &sections = texture_overrides.at(hash);
				const auto equivalent = std::ranges::find_if(compatible, [&](const auto &entry) {
					const auto &other = texture_overrides.at(entry.second);
					return sections.size() == 1 && other.size() == 1 && same_skin_position(sections.front(), other.front());
				});
				compatible.emplace(hash, equivalent == compatible.end() ? hash : equivalent->second);
			}

			const bool index = binding.index;
			const uint32_t evidence_hash = *override->desktop_hash;
			for (const auto &[position, alias] : compatible) {
				Dx12SkinCandidate candidate = { alias, index ? evidence_hash : 0, index ? 0 : evidence_hash,
					override, binding.command, binding.unconditional, position == alias ? 0 : position };
				for (const auto &[layout, directories] : assets.positions.at(position)) {
					if ((uint64_t)layout.count < size.minimum_vertices)
						continue;
					candidate.vertices = layout.count;
					candidate.native_weights = layout.native_weights;
					candidate.shared_directory = directories.contains(directory);
					// A UV buffer can cover a subset of the positions, or have spare entries.
					candidate.spare_uv_vertices = (uint64_t)layout.count <= size.uv_vertices ? size.uv_vertices - layout.count : UINT64_MAX;
					if (seen.insert(candidate).second)
						group.push_back(candidate);
				}
			}
		}
		if (group.empty())
			continue;
		const size_t group_index = candidates.groups.size();
		candidates.groups.push_back(std::move(group));
		for (const auto &[hash, byte_width] : assets.outputs)
			candidates.outputs[hash].push_back({ group_index, byte_width });
	}
}

static EnumName_t<const wchar_t *, SkinRole> skin_roles[] = {
	{ L"position", SkinRole::POSITION },
	{ L"blend", SkinRole::BLEND },
	{ L"output", SkinRole::OUTPUT },
	{ L"index", SkinRole::INDEX },
	{ L"texcoord", SkinRole::TEXCOORD },
	{ NULL, SkinRole::NONE },
};

static void parse_lod_declaration(LodProgram &program, const TextureOverride &section)
{
	IniSectionScope current(section.ini_section);
	const auto *id = section.ini_section.c_str();
	const auto *group = GetIniWstring(id, L"lod_group");
	const auto *role = GetIniWstring(id, L"lod_role");
	const auto *slot = GetIniWstring(id, L"lod_slot");
	const auto *level = GetIniWstring(id, L"lod_level");
	const auto *enabled = GetIniWstring(id, L"auto_lod");
	const auto *reference = GetIniWstring(id, L"lod_reference");
	const auto *bone_map = GetIniWstring(id, L"lod_bone_map");
	const auto *source_poses = GetIniWstring(id, L"lod_source_poses");
	const auto *target_poses = GetIniWstring(id, L"lod_target_poses");
	const auto *source_parts = GetIniWstring(id, L"lod_source_parts");
	const auto *target_parts = GetIniWstring(id, L"lod_target_parts");
	const bool advanced = reference || bone_map || source_parts || target_parts || source_poses || target_poses;
	if (!group && !role && !level && !enabled && !advanced && !slot)
		return;

	auto &declaration = program.declarations[&section];
	if (enabled && !GetIniBool(id, L"auto_lod", false, nullptr)) {
		declaration.enabled = false;
		return;
	}
	if (group) {
		if (group->empty() || group->contains(L'\\')) {
			IniWarningW(L"Invalid lod_group in [%ls]. Automatic LOD disabled for this section.\n", id);
			declaration.enabled = false;
			return;
		}
		get_section_namespace(id, &declaration.group);
		declaration.group += L'\\' + *group;
		std::ranges::transform(declaration.group, declaration.group.begin(), towlower);
	}
	if (level) {
		declaration.level = GetIniInt(id, L"lod_level", -1, nullptr);
		if (declaration.level < 0) {
			IniWarningW(L"Expected a non-negative lod_level in [%ls].\n", id);
			declaration.enabled = false;
		}
	}
	if (role) {
		declaration.role = GetIniEnumClass(id, L"lod_role", SkinRole::NONE, nullptr, skin_roles);
		if (declaration.role == SkinRole::NONE)
			declaration.enabled = false;
	}
	if (slot) {
		declaration.slot = GetIniInt(id, L"lod_slot", -1, nullptr);
		if (declaration.slot < 0 || declaration.slot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
		    (declaration.role != SkinRole::POSITION && declaration.role != SkinRole::TEXCOORD)) {
			IniWarningW(L"Expected a vertex slot for a position or texcoord anchor in [%ls].\n", id);
			declaration.enabled = false;
		}
	}
	if (advanced) {
		wstring ns;
		get_section_namespace(id, &ns);
		const auto resource = [&](wstring name) -> const CustomResource * {
			wstring key;
			std::ranges::transform(name, name.begin(), towlower);
			if (!get_namespaced_section_name_lower(&name, &ns, &key))
				key = name;
			auto found = customResources.find(key);
			return found == customResources.end() ? nullptr : &found->second;
		};
		const auto resources = [&](const wstring *list, std::vector<const CustomResource *> &out) {
			if (!list)
				return true;
			std::wistringstream stream(*list);
			for (wstring name; stream >> name;) {
				const auto *part = resource(name);
				if (!part || out.size() == 64)
					return false;
				out.push_back(part);
			}
			return !out.empty();
		};
		declaration.reference = reference ? resource(*reference) : nullptr;
		declaration.bone_map = bone_map ? resource(*bone_map) : nullptr;
		if (declaration.role != SkinRole::BLEND || declaration.group.empty() ||
		    !declaration.reference || (bone_map && !declaration.bone_map) || bool(source_parts) != bool(target_parts) ||
		    !resources(source_parts, declaration.source_parts) || !resources(target_parts, declaration.target_parts) ||
		    !resources(source_poses, declaration.source_poses) || !resources(target_poses, declaration.target_poses) ||
		    ((source_poses || target_poses) && (bone_map || declaration.source_poses.size() != 3 ||
		    declaration.target_poses.size() != 3))) {
			IniWarningW(L"Invalid LOD resource declaration in [%ls].\n", id);
			declaration.enabled = false;
		}
	}
}

static void ParseTextureOverrideSections()
{
	IniSections::iterator lower, upper, i;
	const wchar_t *id;
	TextureOverride *override;
	uint32_t hash;
	bool found;
	TextureOverrideMap texture_overrides;
	FuzzyTextureOverrides fuzzy_overrides;
	decltype(G->fuzzy_texture_overrides_by_dimension) fuzzy_by_dimension;
	map<uint32_t, int> max_byte_width_map;
	std::shared_ptr<LodProgram> lod;
	if (GetIniBool(L"Rendering", L"auto_lod", false, nullptr))
		lod = std::make_shared<LodProgram>();

	// Lock entire routine, this can be re-inited.  These shaderoverrides
	// are unlikely to be changing much, but for consistency.
	//  We actually already lock the entire config reload, so this is redundant -DSS
	EnterCriticalSectionPretty(&G->mCriticalSection);

	G->dx12_inferred_skin_candidates.outputs.clear();
	G->skin_blend_by_texcoord.clear();
	G->dx12_inferred_skin_candidates.groups.clear();
	G->dx12_inferred_skin_candidates.position_resources.clear();

	lower = ini_sections.lower_bound(wstring(L"TextureOverride"));
	upper = prefix_upper_bound(ini_sections, wstring(L"TextureOverride"));

	for (i = lower; i != upper; i++) {
		IniSectionScope scope(*i);
		id = i->first.c_str();

		LogInfo("[%S]\n", id);

		hash = (uint32_t)GetIniHash(id, L"Hash", 0, &found);
		if (!found) {
			if (texture_override_section_has_fuzzy_match_keys(i->second)) {
				parse_texture_override_fuzzy_match(id, fuzzy_overrides);
				continue;
			}

			IniWarningW(L"Section missing Hash= or valid match options\n - [%ls]\n", id);
			continue;
		}

		if (texture_override_section_has_fuzzy_match_keys(i->second))
			IniWarningW(L"Cannot use hash= and match options together!\n - [%ls]\n", id);

		auto &overrides = texture_overrides[hash];
		override = &overrides.emplace_back();
		override->ini_section = id;
		override->desktop_hash = hash;
		override->desktop_ini_id = DesktopChannelRegisterIniPath(GetIniSectionSource(id));

		const wstring *skin_group = GetIniWstring(id, L"dx12_skin_group");
		const auto skin_role = GetIniEnumClass(id, L"dx12_skin_role", SkinRole::NONE, NULL, skin_roles);
		if (skin_group || skin_role != SkinRole::NONE) {
			if (!skin_group || skin_group->empty() || skin_group->contains(L'\\') || skin_role == SkinRole::NONE) {
				IniWarningW(L"DX12 skinning requires dx12_skin_group and a valid dx12_skin_role\n - [%ls]\n", id);
			} else {
				override->dx12_skin_role = skin_role;
				get_section_namespace(id, &override->dx12_skin_group);
				override->dx12_skin_group += L'\\' + *skin_group;
				std::transform(override->dx12_skin_group.begin(), override->dx12_skin_group.end(),
					override->dx12_skin_group.begin(), towlower);
			}
		}

		// Important that we do *not* register the command lists yet:
		parse_texture_override_common(id, override, false);

		// Warn if same hash is used two or more times in sections that
		// do not have a draw context match or match_priority:
		warn_if_duplicate_texture_hash(override, hash, overrides);

		// Record the largest `override_byte_width` value for the hash.
		if (override->override_byte_width != -1) {
			index_byte_width_override(override, hash, max_byte_width_map);
		}
	}

	// Apply the largest per-hash buffer size overrides to all relevant TextureOverride sections.
	update_byte_width_overrides(max_byte_width_map, texture_overrides);

	for (auto &tolkv : texture_overrides) {
		// Sort the TextureOverride sections sharing the same hash to
		// ensure we get consistent results when processing them.
		// TextureOverrideLess will sort by priority first and ini
		// section name second. We can't use a std::set to keep this
		// sorted, because std::set makes it const, but the
		// TextureOverride will be mutated later and that just becomes
		// a horrible mess. We could do a more efficient insertion
		// sort, but given this cost is only paid on launch and config
		// reload I'd rather keep the sorting down here at the end:
		std::sort(tolkv.second.begin(), tolkv.second.end(), TextureOverrideLess);

		// We cannot register the non-fuzzy TextureOverride command
		// lists automatically when parsing them like we do for other
		// command lists, because the command lists will move around in
		// memory as more TextureOverride sections are added to the
		// vector, and again when the vector is sorted... Thanks C++
		//
		// Might be worthwhile considering changing the data structure
		// to hold pointers so it can rearrange the pointers however it
		// likes without changing the TextureOverrides they point to,
		// similar to how the CommandList data structures work.
		const bool single_model = lod && std::ranges::count_if(tolkv.second,
			[](const TextureOverride &section) { return !section.has_match_priority; }) == 1;
		for (TextureOverride &to : tolkv.second) {
			if (lod) {
				parse_lod_declaration(*lod, to);
				if (single_model && !to.has_match_priority && to.match_index_count.op == FuzzyMatchOp::EQUAL &&
				    !lod->declarations.contains(&to)) {
					const auto &name = ini_sections.at(to.ini_section).ini_namespace;
					auto level = command_list_globals.find(get_namespaced_var_name_lower(L"$lod_level", &name));
					if (level != command_list_globals.end() && level->second.flags == VariableFlags::GLOBAL)
						lod->compile_component(to, level->second);
				}
				if (tolkv.second.size() != 1) {
					auto tag = lod->declarations.find(&to);
					if (tag != lod->declarations.end() && tag->second.role == SkinRole::BLEND)
						tag->second.enabled = false;
				}
			}
			registered_command_lists.push_back(&to.command_list);
			registered_command_lists.push_back(&to.post_command_list);
		}
	}

	infer_skin_candidates(texture_overrides, lod.get());
	if (lod)
		lod->compile_direct();
	++G->dx12_inferred_skin_candidates.generation;
	if (lod)
		lod->generation = G->dx12_inferred_skin_candidates.generation;

	// Note whether any TextureOverride uses one of the options that the hot
	// resource and copy paths would otherwise have to look up on every call.
	// This has to happen after update_byte_width_overrides(), which can
	// propagate a byte width to other sections sharing the same hash, and it
	// has to cover fuzzy overrides as well since they participate in the same
	// matching:
	G->any_override_byte_width = false;
	G->any_override_num_elements = false;
	G->any_expand_region_copy = false;
	G->any_deny_cpu_read = false;

	auto note_resource_overrides = [](const TextureOverride &to) {
		if (to.override_byte_width != -1)
			G->any_override_byte_width = true;
		if (to.override_num_elements != -1)
			G->any_override_num_elements = true;
		if (to.expand_region_copy)
			G->any_expand_region_copy = true;
		if (to.deny_cpu_read)
			G->any_deny_cpu_read = true;
	};

	for (auto &tolkv : texture_overrides) {
		for (TextureOverride &to : tolkv.second)
			note_resource_overrides(to);
	}
	for (const auto &tof : fuzzy_overrides) {
		if (tof->matches_buffer)
			fuzzy_by_dimension[D3D11_RESOURCE_DIMENSION_BUFFER].push_back(tof.get());
		if (tof->matches_tex1d)
			fuzzy_by_dimension[D3D11_RESOURCE_DIMENSION_TEXTURE1D].push_back(tof.get());
		if (tof->matches_tex2d)
			fuzzy_by_dimension[D3D11_RESOURCE_DIMENSION_TEXTURE2D].push_back(tof.get());
		if (tof->matches_tex3d)
			fuzzy_by_dimension[D3D11_RESOURCE_DIMENSION_TEXTURE3D].push_back(tof.get());
		note_resource_overrides(*tof->texture_override);
	}

	// Creation threads keep using the previous rules while the new configuration is parsed.
	{
		CriticalSectionGuard(&G->resource_creation_overrides_lock);
		G->mTextureOverrideMap.swap(texture_overrides);
		if (lod) {
			// Immutable uploads can precede the first Present that loads mod includes.
			if (!G->gConfigInitialized && G->gSkipEarlyIncludesLoad)
				lod->largest = 4u << 20;
			if (lod->largest) {
				if (G->lod_program)
					lod->snapshots = G->lod_program->snapshots;
				if (!lod->snapshots)
					lod->snapshots = std::make_shared<LodSnapshots>();
			}
		}
		if (G->lod_program)
			G->lod_program->retire();
		LodSnapshots::activate(lod ? lod->snapshots : nullptr, lod ? lod->largest : 0);
		G->lod_program = std::move(lod);
		G->mFuzzyTextureOverrides.swap(fuzzy_overrides);
		G->fuzzy_texture_overrides_by_dimension.swap(fuzzy_by_dimension);
	}
	InvalidateTextureOverrideCandidates();
	LeaveCriticalSection(&G->mCriticalSection);
}

// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476088(v=vs.85).aspx
static const wchar_t *const BlendOPs[] = {
	L"",
	L"ADD",
	L"SUBTRACT",
	L"REV_SUBTRACT",
	L"MIN",
	L"MAX",
};

// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476086(v=vs.85).aspx
static const wchar_t *const BlendFactors[] = {
	L"",
	L"ZERO",
	L"ONE",
	L"SRC_COLOR",
	L"INV_SRC_COLOR",
	L"SRC_ALPHA",
	L"INV_SRC_ALPHA",
	L"DEST_ALPHA",
	L"INV_DEST_ALPHA",
	L"DEST_COLOR",
	L"INV_DEST_COLOR",
	L"SRC_ALPHA_SAT",
	L"",
	L"",
	L"BLEND_FACTOR",
	L"INV_BLEND_FACTOR",
	L"SRC1_COLOR",
	L"INV_SRC1_COLOR",
	L"SRC1_ALPHA",
	L"INV_SRC1_ALPHA",
};

static void ParseBlendOp(wchar_t *key, wchar_t *val, D3D11_BLEND_OP *op, D3D11_BLEND *src, D3D11_BLEND *dst)
{
	wchar_t op_buf[32], src_buf[32], dst_buf[32];
	int i;

	i = swscanf_s(val, L"%s %s %s",
			op_buf, (unsigned)ARRAYSIZE(op_buf),
			src_buf, (unsigned)ARRAYSIZE(src_buf),
			dst_buf, (unsigned)ARRAYSIZE(dst_buf));
	if (i != 3) {
		IniWarningW(L"Unrecognised %ls=%ls\n", key, val);
		return;
	}

	try {
		*op = (D3D11_BLEND_OP)ParseEnum(op_buf, L"D3D11_BLEND_OP_", BlendOPs, ARRAYSIZE(BlendOPs), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised blend operation %ls\n", op_buf);
	}

	try {
		*src = (D3D11_BLEND)ParseEnum(src_buf, L"D3D11_BLEND_", BlendFactors, ARRAYSIZE(BlendFactors), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised blend source factor %ls\n", src_buf);
	}

	try {
		*dst = (D3D11_BLEND)ParseEnum(dst_buf, L"D3D11_BLEND_", BlendFactors, ARRAYSIZE(BlendFactors), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised blend destination factor %ls\n", dst_buf);
	}
}

static bool ParseBlendRenderTarget(
		D3D11_RENDER_TARGET_BLEND_DESC *desc,
		D3D11_RENDER_TARGET_BLEND_DESC *mask,
		const wchar_t *section, int index)
{
	wchar_t setting[MAX_PATH];
	bool override = false;
	wchar_t key[32];
	bool found;

	wcscpy(key, L"blend");
	if (index >= 0)
		swprintf_s(key, ARRAYSIZE(key), L"blend[%i]", index);
	if (GetIniStringAndLog(section, key, 0, setting, MAX_PATH)) {
		override = true;

		// Special value to disable blending:
		if (!_wcsicmp(setting, L"disable")) {
			desc->BlendEnable = false;
			mask->BlendEnable = 0;
			return true;
		}

		ParseBlendOp(key, setting,
				&desc->BlendOp,
				&desc->SrcBlend,
				&desc->DestBlend);
		mask->BlendOp = (D3D11_BLEND_OP)0;
		mask->SrcBlend = (D3D11_BLEND)0;
		mask->DestBlend = (D3D11_BLEND)0;
	}

	wcscpy(key, L"alpha");
	if (index >= 0)
		swprintf_s(key, ARRAYSIZE(key), L"alpha[%i]", index);
	if (GetIniStringAndLog(section, key, 0, setting, MAX_PATH)) {
		override = true;
		ParseBlendOp(key, setting,
				&desc->BlendOpAlpha,
				&desc->SrcBlendAlpha,
				&desc->DestBlendAlpha);
		mask->BlendOpAlpha = (D3D11_BLEND_OP)0;
		mask->SrcBlendAlpha = (D3D11_BLEND)0;
		mask->DestBlendAlpha = (D3D11_BLEND)0;
	}

	wcscpy(key, L"mask");
	if (index >= 0)
		swprintf_s(key, ARRAYSIZE(key), L"mask[%i]", index);
	desc->RenderTargetWriteMask = GetIniHexString(section, key, desc->RenderTargetWriteMask, &found);
	if (found) {
		override = true;
		mask->RenderTargetWriteMask = 0;
	}

	if (override) {
		desc->BlendEnable = true;
		mask->BlendEnable = 0;
	}

	return override;
}

static void ParseBlendState(CustomShader *shader, const wchar_t *section)
{
	D3D11_BLEND_DESC *desc = &shader->blend_desc;
	D3D11_BLEND_DESC *mask = &shader->blend_mask;
	wchar_t key[32];
	int i;
	bool found;

	memset(desc, 0, sizeof(D3D11_BLEND_DESC));
	memset(mask, 0xff, sizeof(D3D11_BLEND_DESC));

	// Set a default blend state for any missing values:
	desc->IndependentBlendEnable = false;
	desc->RenderTarget[0].BlendEnable = false;
	desc->RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	desc->RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
	desc->RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	desc->RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	desc->RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
	desc->RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	desc->RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

	// Any blend states that are specified without a render target index
	// are propagated to all render targets:
	if (ParseBlendRenderTarget(&desc->RenderTarget[0], &mask->RenderTarget[0], section, -1))
		shader->blend_override = 1;
	for (i = 1; i < 8; i++) {
		memcpy(&desc->RenderTarget[i], &desc->RenderTarget[0], sizeof(D3D11_RENDER_TARGET_BLEND_DESC));
		memcpy(&mask->RenderTarget[i], &mask->RenderTarget[0], sizeof(D3D11_RENDER_TARGET_BLEND_DESC));
	}

	// We check all render targets again with the [%i] syntax. We do the
	// first one again since the last time was for default, while this is
	// for the specific target:
	for (i = 0; i < 8; i++) {
		if (ParseBlendRenderTarget(&desc->RenderTarget[i], &mask->RenderTarget[i], section, i)) {
			shader->blend_override = 1;
			desc->IndependentBlendEnable = true;
			mask->IndependentBlendEnable = 0;
		}
	}

	desc->AlphaToCoverageEnable = GetIniBool(section, L"alpha_to_coverage", false, &found);
	if (found) {
		shader->blend_override = 1;
		mask->AlphaToCoverageEnable = 0;
	}

	for (i = 0; i < 4; i++) {
		swprintf_s(key, ARRAYSIZE(key), L"blend_factor[%i]", i);
		shader->blend_factor[i] = GetIniFloat(section, key, 0.0f, &found);
		if (found) {
			shader->blend_override = 1;
			shader->blend_factor_merge_mask[i] = 0;
		}
	}

	shader->blend_sample_mask = GetIniHexString(section, L"sample_mask", 0xffffffff, &found);
	if (found) {
		shader->blend_override = 1;
		shader->blend_sample_mask_merge_mask = 0;
	}

	if (GetIniBool(section, L"blend_state_merge", false, NULL))
		shader->blend_override = 2;
}

// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476113(v=vs.85).aspx
static const wchar_t *const DepthWriteMasks[] = {
	L"ZERO",
	L"ALL",
};


// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476101(v=vs.85).aspx
static const wchar_t *const ComparisonFuncs[] = {
	L"",
	L"NEVER",
	L"LESS",
	L"EQUAL",
	L"LESS_EQUAL",
	L"GREATER",
	L"NOT_EQUAL",
	L"GREATER_EQUAL",
	L"ALWAYS",
};

static const wchar_t *const SamplerFilters[] = {
	L"POINT",
	L"LINEAR",
	L"ANISOTROPIC",
};

static const wchar_t *const TextureAddressModes[] = {
	L"",
	L"WRAP",
	L"MIRROR",
	L"CLAMP",
	L"BORDER",
	L"MIRROR_ONCE",
};

static void ParseResourceVideo(CustomResource *custom_resource, const wchar_t *section)
{
	VideoSettings *settings = &custom_resource->video_settings;
	int pause;

	if (custom_resource->filename.empty())
		IniWarningW(L"type = Video needs a filename\n - [%ls]\n", section);

	custom_resource->override_color_space = GetIniEnumClass(section, L"color_space", CustomColorSpace::SRGB, NULL, CustomColorSpaceNames);
	settings->loop = GetIniBool(section, L"loop", true, NULL);
	settings->speed = GetIniFloat(section, L"speed", 1.0f, NULL);
	if (!std::isfinite(settings->speed) || settings->speed <= 0) {
		settings->speed = 1.0;
		IniWarningW(L"speed must be greater than 0, using 1\n - [%ls]\n", section);
	} else if (settings->speed > 100) {
		settings->speed = 100.0;
		IniWarningW(L"speed is at most 100, using 100\n - [%ls]\n", section);
	}
	settings->clock = GetIniEnumClass(section, L"clock", VideoClock::TIME, NULL, VideoClockNames);
	settings->alpha = GetIniEnumClass(section, L"alpha", VideoAlpha::NONE, NULL, VideoAlphaNames);
	pause = GetIniInt(section, L"pause_unused_frames", 30, NULL);
	settings->pause_unused_frames = pause < 1 ? 1 : pause;
	settings->sync = GetIniBool(section, L"sync", false, NULL);
}

static void ParseResourceSamplerState(CustomResource *custom_resource, const wchar_t *section)
{
	D3D11_TEXTURE_ADDRESS_MODE address;
	wchar_t setting[MAX_PATH];
	D3D11_SAMPLER_DESC *desc;
	bool comparison;
	int filter, anisotropy;

	custom_resource->sampler = std::make_unique<CustomSamplerState>();
	desc = &custom_resource->sampler->desc;

	filter = GetIniEnum(section, L"filter", 1, NULL, NULL, SamplerFilters, ARRAYSIZE(SamplerFilters), 0);
	desc->ComparisonFunc = (D3D11_COMPARISON_FUNC)GetIniEnum(section, L"comparison", D3D11_COMPARISON_NEVER, &comparison,
			L"D3D11_COMPARISON_", ComparisonFuncs, ARRAYSIZE(ComparisonFuncs), 1);
	switch (filter) {
		case 0:
			desc->Filter = comparison ? D3D11_FILTER_COMPARISON_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_POINT;
			break;
		case 1:
			desc->Filter = comparison ? D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			break;
		case 2:
			desc->Filter = comparison ? D3D11_FILTER_COMPARISON_ANISOTROPIC : D3D11_FILTER_ANISOTROPIC;
			break;
	}

	address = (D3D11_TEXTURE_ADDRESS_MODE)GetIniEnum(section, L"address", D3D11_TEXTURE_ADDRESS_CLAMP, NULL,
			L"D3D11_TEXTURE_ADDRESS_", TextureAddressModes, ARRAYSIZE(TextureAddressModes), 1);
	desc->AddressU = (D3D11_TEXTURE_ADDRESS_MODE)GetIniEnum(section, L"address_u", address, NULL,
			L"D3D11_TEXTURE_ADDRESS_", TextureAddressModes, ARRAYSIZE(TextureAddressModes), 1);
	desc->AddressV = (D3D11_TEXTURE_ADDRESS_MODE)GetIniEnum(section, L"address_v", address, NULL,
			L"D3D11_TEXTURE_ADDRESS_", TextureAddressModes, ARRAYSIZE(TextureAddressModes), 1);
	desc->AddressW = (D3D11_TEXTURE_ADDRESS_MODE)GetIniEnum(section, L"address_w", address, NULL,
			L"D3D11_TEXTURE_ADDRESS_", TextureAddressModes, ARRAYSIZE(TextureAddressModes), 1);

	anisotropy = GetIniInt(section, L"max_anisotropy", desc->Filter == D3D11_FILTER_ANISOTROPIC
			|| desc->Filter == D3D11_FILTER_COMPARISON_ANISOTROPIC ? 16 : 1, NULL);
	if (anisotropy < 1 || anisotropy > D3D11_REQ_MAXANISOTROPY) {
		IniWarningW(L"max_anisotropy goes from 1 to %d\n - [%ls]\n", D3D11_REQ_MAXANISOTROPY, section);
		anisotropy = anisotropy < 1 ? 1 : D3D11_REQ_MAXANISOTROPY;
	}
	desc->MaxAnisotropy = anisotropy;

	desc->MipLODBias = GetIniFloat(section, L"mip_lod_bias", 0.0f, NULL);
	desc->MinLOD = GetIniFloat(section, L"min_lod", 0.0f, NULL);
	desc->MaxLOD = GetIniFloat(section, L"max_lod", D3D11_FLOAT32_MAX, NULL);

	if (GetIniStringAndLog(section, L"border_color", 0, setting, MAX_PATH)) {
		float color[4];
		int len = 0;

		if (swscanf_s(setting, L"%f %f %f %f%n", &color[0], &color[1], &color[2], &color[3], &len) == 4 && !setting[len])
			memcpy(desc->BorderColor, color, sizeof(color));
		else
			IniWarningW(L"border_color takes four numbers: %ls\n - [%ls]\n", setting, section);
	}
}

// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476219(v=vs.85).aspx
static const wchar_t *const StencilOps[] = {
	L"",
	L"KEEP",
	L"ZERO",
	L"REPLACE",
	L"INCR_SAT",
	L"DECR_SAT",
	L"INVERT",
	L"INCR",
	L"DECR",
};

static void ParseStencilOp(wchar_t *key, wchar_t *val, D3D11_DEPTH_STENCILOP_DESC *desc)
{
	wchar_t func_buf[32], both_pass_buf[32], depth_fail_buf[32], stencil_fail_buf[32];
	int i;

	i = swscanf_s(val, L"%s %s %s %s",
			func_buf, (unsigned)ARRAYSIZE(func_buf),
			both_pass_buf, (unsigned)ARRAYSIZE(both_pass_buf),
			depth_fail_buf, (unsigned)ARRAYSIZE(depth_fail_buf),
			stencil_fail_buf, (unsigned)ARRAYSIZE(stencil_fail_buf));
	if (i != 4) {
		IniWarningW(L"Unrecognised %ls=%ls\n", key, val);
		return;
	}

	try {
		desc->StencilFunc = (D3D11_COMPARISON_FUNC)ParseEnum(func_buf, L"D3D11_COMPARISON_", ComparisonFuncs, ARRAYSIZE(ComparisonFuncs), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised stencil function %ls\n", func_buf);
	}

	try {
		desc->StencilPassOp = (D3D11_STENCIL_OP)ParseEnum(both_pass_buf, L"D3D11_STENCIL_OP_", StencilOps, ARRAYSIZE(StencilOps), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised stencil + depth pass operation %ls\n", both_pass_buf);
	}

	try {
		desc->StencilDepthFailOp = (D3D11_STENCIL_OP)ParseEnum(depth_fail_buf, L"D3D11_STENCIL_OP_", StencilOps, ARRAYSIZE(StencilOps), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised stencil pass / depth fail operation %ls\n", depth_fail_buf);
	}

	try {
		desc->StencilFailOp = (D3D11_STENCIL_OP)ParseEnum(stencil_fail_buf, L"D3D11_STENCIL_OP_", StencilOps, ARRAYSIZE(StencilOps), 1);
	} catch (EnumParseError) {
		IniWarningW(L"Unrecognised stencil fail operation %ls\n", stencil_fail_buf);
	}
}

static void ParseDepthStencilState(CustomShader *shader, const wchar_t *section)
{
	D3D11_DEPTH_STENCIL_DESC *desc = &shader->depth_stencil_desc;
	D3D11_DEPTH_STENCIL_DESC *mask = &shader->depth_stencil_mask;
	wchar_t setting[MAX_PATH];
	wchar_t key[32];
	bool found;

	memset(desc, 0, sizeof(D3D11_DEPTH_STENCIL_DESC));
	memset(mask, 0xff, sizeof(D3D11_DEPTH_STENCIL_DESC));

	// Set a default stencil state for any missing values:
	desc->StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
	desc->StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
	desc->FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
	desc->FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
	desc->FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
	desc->BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
	desc->BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
	desc->BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;

	desc->DepthEnable = GetIniBool(section, L"depth_enable", true, &found);
	if (found) {
		shader->depth_stencil_override = 1;
		mask->DepthEnable = 0;
	}

	desc->DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)GetIniEnum(section, L"depth_write_mask", D3D11_DEPTH_WRITE_MASK_ALL, &found,
			L"D3D11_DEPTH_WRITE_MASK_", DepthWriteMasks, ARRAYSIZE(DepthWriteMasks), 0);
	if (found) {
		shader->depth_stencil_override = 1;
		mask->DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)0;
	}

	desc->DepthFunc = (D3D11_COMPARISON_FUNC)GetIniEnum(section, L"depth_func", D3D11_COMPARISON_LESS, &found,
			L"D3D11_COMPARISON_", ComparisonFuncs, ARRAYSIZE(ComparisonFuncs), 1);
	if (found) {
		shader->depth_stencil_override = 1;
		mask->DepthFunc = (D3D11_COMPARISON_FUNC)0;
	}

	desc->StencilEnable = GetIniBool(section, L"stencil_enable", false, &found);
	if (found) {
		shader->depth_stencil_override = 1;
		mask->StencilEnable = 0;
	}

	desc->StencilReadMask = GetIniHexString(section, L"stencil_read_mask", D3D11_DEFAULT_STENCIL_READ_MASK, &found);
	if (found) {
		shader->depth_stencil_override = 1;
		mask->StencilReadMask = 0;
	}

	desc->StencilWriteMask = GetIniHexString(section, L"stencil_write_mask", D3D11_DEFAULT_STENCIL_WRITE_MASK, &found);
	if (found) {
		shader->depth_stencil_override = 1;
		mask->StencilWriteMask = 0;
	}

	if (GetIniStringAndLog(section, L"stencil_front", 0, setting, MAX_PATH)) {
		shader->depth_stencil_override = 1;
		ParseStencilOp(key, setting, &desc->FrontFace);
		memset(&mask->FrontFace, 0, sizeof(D3D11_DEPTH_STENCILOP_DESC));
	}

	if (GetIniStringAndLog(section, L"stencil_back", 0, setting, MAX_PATH)) {
		shader->depth_stencil_override = 1;
		ParseStencilOp(key, setting, &desc->BackFace);
		memset(&mask->BackFace, 0, sizeof(D3D11_DEPTH_STENCILOP_DESC));
	}

	shader->stencil_ref = GetIniInt(section, L"stencil_ref", 0, &found);
	if (found) {
		shader->depth_stencil_override = 1;
		shader->stencil_ref_mask = 0;
	}

	if (GetIniBool(section, L"depth_stencil_state_merge", false, NULL))
		shader->depth_stencil_override = 2;
}

// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476131(v=vs.85).aspx
static const wchar_t *const FillModes[] = {
	L"",
	L"",
	L"WIREFRAME",
	L"SOLID",
};

// https://msdn.microsoft.com/en-us/library/windows/desktop/ff476108(v=vs.85).aspx
static const wchar_t *const CullModes[] = {
	L"",
	L"NONE",
	L"FRONT",
	L"BACK",
};

// Actually a bool
static const wchar_t *const FrontDirection[] = {
	L"Clockwise",
	L"CounterClockwise",
};

static void ParseRSState(CustomShader *shader, const wchar_t *section)
{
	D3D11_RASTERIZER_DESC *desc = &shader->rs_desc;
	D3D11_RASTERIZER_DESC *mask = &shader->rs_mask;
	bool found;

	memset(mask, 0xff, sizeof(D3D11_RASTERIZER_DESC));

	desc->FillMode = (D3D11_FILL_MODE)GetIniEnum(section, L"fill", D3D11_FILL_SOLID, &found,
			L"D3D11_FILL_", FillModes, ARRAYSIZE(FillModes), 2);
	if (found) {
		shader->rs_override = 1;
		mask->FillMode = (D3D11_FILL_MODE)0;
	}

	desc->CullMode = (D3D11_CULL_MODE)GetIniEnum(section, L"cull", D3D11_CULL_BACK, &found,
			L"D3D11_CULL_", CullModes, ARRAYSIZE(CullModes), 1);
	if (found) {
		shader->rs_override = 1;
		mask->CullMode = (D3D11_CULL_MODE)0;
	}

	desc->FrontCounterClockwise = (BOOL)GetIniEnum(section, L"front", 0, &found,
			NULL, FrontDirection, ARRAYSIZE(FrontDirection), 0);
	if (found) {
		shader->rs_override = 1;
		mask->FrontCounterClockwise = 0;
	}

	desc->DepthBias = GetIniInt(section, L"depth_bias", 0, &found);
	if (found) {
		shader->rs_override = 1;
		mask->DepthBias = 0;
	}

	desc->DepthBiasClamp = GetIniFloat(section, L"depth_bias_clamp", 0, &found);
	if (found) {
		shader->rs_override = 1;
		mask->DepthBiasClamp = 0;
	}

	desc->SlopeScaledDepthBias = GetIniFloat(section, L"slope_scaled_depth_bias", 0, &found);
	if (found) {
		shader->rs_override = 1;
		mask->SlopeScaledDepthBias = 0;
	}

	desc->DepthClipEnable = GetIniBool(section, L"depth_clip_enable", true, &found);
	if (found) {
		shader->rs_override = 1;
		mask->DepthClipEnable = 0;
	}

	desc->ScissorEnable = GetIniBool(section, L"scissor_enable", false, &found);
	if (found) {
		shader->rs_override = 1;
		mask->ScissorEnable = 0;
	}

	desc->MultisampleEnable = GetIniBool(section, L"multisample_enable", false, &found);
	if (found) {
		shader->rs_override = 1;
		mask->MultisampleEnable = 0;
	}

	desc->AntialiasedLineEnable = GetIniBool(section, L"antialiased_line_enable", false, &found);
	if (found) {
		shader->rs_override = 1;
		mask->AntialiasedLineEnable = 0;
	}

	if (GetIniBool(section, L"rasterizer_state_merge", false, NULL))
		shader->rs_override = 2;
}

struct PrimitiveTopology {
	const wchar_t *name;
	int val;
};

static struct PrimitiveTopology PrimitiveTopologies[] = {
	{ L"UNDEFINED", 0},
	{ L"POINT_LIST", 1},
	{ L"LINE_LIST", 2},
	{ L"LINE_STRIP", 3},
	{ L"TRIANGLE_LIST", 4},
	{ L"TRIANGLE_STRIP", 5},
	{ L"LINE_LIST_ADJ", 10},
	{ L"LINE_STRIP_ADJ", 11},
	{ L"TRIANGLE_LIST_ADJ", 12},
	{ L"TRIANGLE_STRIP_ADJ", 13},
	{ L"1_CONTROL_POINT_PATCH_LIST", 33},
	{ L"2_CONTROL_POINT_PATCH_LIST", 34},
	{ L"3_CONTROL_POINT_PATCH_LIST", 35},
	{ L"4_CONTROL_POINT_PATCH_LIST", 36},
	{ L"5_CONTROL_POINT_PATCH_LIST", 37},
	{ L"6_CONTROL_POINT_PATCH_LIST", 38},
	{ L"7_CONTROL_POINT_PATCH_LIST", 39},
	{ L"8_CONTROL_POINT_PATCH_LIST", 40},
	{ L"9_CONTROL_POINT_PATCH_LIST", 41},
	{ L"10_CONTROL_POINT_PATCH_LIST", 42},
	{ L"11_CONTROL_POINT_PATCH_LIST", 43},
	{ L"12_CONTROL_POINT_PATCH_LIST", 44},
	{ L"13_CONTROL_POINT_PATCH_LIST", 45},
	{ L"14_CONTROL_POINT_PATCH_LIST", 46},
	{ L"15_CONTROL_POINT_PATCH_LIST", 47},
	{ L"16_CONTROL_POINT_PATCH_LIST", 48},
	{ L"17_CONTROL_POINT_PATCH_LIST", 49},
	{ L"18_CONTROL_POINT_PATCH_LIST", 50},
	{ L"19_CONTROL_POINT_PATCH_LIST", 51},
	{ L"20_CONTROL_POINT_PATCH_LIST", 52},
	{ L"21_CONTROL_POINT_PATCH_LIST", 53},
	{ L"22_CONTROL_POINT_PATCH_LIST", 54},
	{ L"23_CONTROL_POINT_PATCH_LIST", 55},
	{ L"24_CONTROL_POINT_PATCH_LIST", 56},
	{ L"25_CONTROL_POINT_PATCH_LIST", 57},
	{ L"26_CONTROL_POINT_PATCH_LIST", 58},
	{ L"27_CONTROL_POINT_PATCH_LIST", 59},
	{ L"28_CONTROL_POINT_PATCH_LIST", 60},
	{ L"29_CONTROL_POINT_PATCH_LIST", 61},
	{ L"30_CONTROL_POINT_PATCH_LIST", 62},
	{ L"31_CONTROL_POINT_PATCH_LIST", 63},
	{ L"32_CONTROL_POINT_PATCH_LIST", 64},
};

static void ParseTopology(CustomShader *shader, const wchar_t *section)
{
	const wchar_t *prefix = L"D3D11_PRIMITIVE_TOPOLOGY_";
	size_t prefix_len;
	wchar_t val[MAX_PATH];
	wchar_t *ptr;
	int i;

	shader->topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

	if (!GetIniStringAndLog(section, L"topology", 0, val, MAX_PATH))
		return;

	prefix_len = wcslen(prefix);
	ptr = val;
	if (!_wcsnicmp(ptr, prefix, prefix_len))
		ptr += prefix_len;


	for (i = 1; i < ARRAYSIZE(PrimitiveTopologies); i++) {
		if (!_wcsicmp(ptr, PrimitiveTopologies[i].name)) {
			shader->topology = (D3D11_PRIMITIVE_TOPOLOGY)PrimitiveTopologies[i].val;
			return;
		}

	}

	IniWarningW(L"Unrecognised primitive topology=%ls\n - [%ls]\n", val, section);
}

static void ParseSamplerState(CustomShader *shader, const wchar_t *section)
{
	D3D11_SAMPLER_DESC* desc = &shader->sampler_desc;
	wchar_t setting[MAX_PATH];

	memset(desc, 0, sizeof(D3D11_SAMPLER_DESC));

	//TODO: do not really understand the difference between normal and comparison filter 
	// and how they are depending on the comparison func. 
	// just used one ==> need further reconsideration
	desc->Filter = D3D11_FILTER_COMPARISON_ANISOTROPIC;
	desc->AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc->AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc->AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc->MipLODBias = 0.0f;
	desc->MaxAnisotropy = 1;
	desc->ComparisonFunc = D3D11_COMPARISON_ALWAYS;
	desc->BorderColor[0] = 0;
	desc->BorderColor[1] = 0;
	desc->BorderColor[2] = 0;
	desc->BorderColor[3] = 0;
	desc->MinLOD = 0;
	desc->MaxLOD = 1;

	if (GetIniStringAndLog(section, L"sampler", 0, setting, MAX_PATH))
	{
		if (!_wcsicmp(setting, L"null"))
			return;

		if (!_wcsicmp(setting, L"point_filter"))
		{
			desc->Filter = D3D11_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT;
			shader->sampler_override = 1;
			return;
		}

		if (!_wcsicmp(setting, L"linear_filter"))
		{
			desc->Filter = D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR;
			shader->sampler_override = 1;
			return;
		}

		if (!_wcsicmp(setting, L"anisotropic_filter"))
		{
			desc->Filter = D3D11_FILTER_COMPARISON_ANISOTROPIC;
			desc->MaxAnisotropy = 16; // TODO: is 16 necessary or maybe it should be provided by the config ini?
			shader->sampler_override = 1;
			return;
		}

		IniWarningW(L"Unknown sampler \"%ls\"\n - [%ls]\n", setting, section);
	}
}


// List of keys in [CustomShader] sections that are processed in this
// function. Used by ParseCommandList to find any unrecognised lines.
const wchar_t *const CustomShaderIniKeys[] = {
	L"vs", L"hs", L"ds", L"gs", L"ps", L"cs",
	L"max_executions_per_frame", L"flags",
	// OM Blend State overrides:
	L"blend", L"alpha", L"mask",
	L"blend[0]", L"blend[1]", L"blend[2]", L"blend[3]",
	L"blend[4]", L"blend[5]", L"blend[6]", L"blend[7]",
	L"alpha[0]", L"alpha[1]", L"alpha[2]", L"alpha[3]",
	L"alpha[4]", L"alpha[5]", L"alpha[6]", L"alpha[7]",
	L"mask[0]", L"mask[1]", L"mask[2]", L"mask[3]",
	L"mask[4]", L"mask[5]", L"mask[6]", L"mask[7]",
	L"alpha_to_coverage", L"sample_mask",
	L"blend_factor[0]", L"blend_factor[1]",
	L"blend_factor[2]", L"blend_factor[3]",
	L"blend_state_merge",
	// OM Depth Stencil State overrides:
	L"depth_enable", L"depth_write_mask", L"depth_func",
	L"stencil_enable", L"stencil_read_mask", L"stencil_write_mask",
	L"stencil_front", L"stencil_back", L"stencil_ref",
	L"depth_stencil_state_merge",
	// RS State overrides:
	L"fill", L"cull", L"front", L"depth_bias", L"depth_bias_clamp",
	L"slope_scaled_depth_bias", L"depth_clip_enable", L"scissor_enable",
	L"multisample_enable", L"antialiased_line_enable",
	L"rasterizer_state_merge",
	// IA State overrides:
	L"topology",
	// Sampler State overrides. Only point, linear and anisotropic
	// filtering for ps-s0: a [Resource] with type = SamplerState bound with
	// ps-s0 = ... and the like does the rest.
	L"sampler",
	NULL
};
static void _EnumerateCustomShaderSections(IniSections::iterator lower, IniSections::iterator upper)
{
	IniSections::iterator i;
	wstring shader_id;

	for (i = lower; i != upper; i++) {
		// Convert section name to lower case so our keys will be
		// consistent in the unordered_map:
		shader_id = i->first;
		std::transform(shader_id.begin(), shader_id.end(), shader_id.begin(), ::towlower);

		// Construct a custom shader in the global list:
		customShaders[shader_id];
	}
}
static void EnumerateCustomShaderSections()
{
	IniSections::iterator lower, upper;

	customShaders.clear();

	lower = ini_sections.lower_bound(wstring(L"BuiltInCustomShader"));
	upper = prefix_upper_bound(ini_sections, wstring(L"BuiltInCustomShader"));
	_EnumerateCustomShaderSections(lower, upper);

	lower = ini_sections.lower_bound(wstring(L"CustomShader"));
	upper = prefix_upper_bound(ini_sections, wstring(L"CustomShader"));
	_EnumerateCustomShaderSections(lower, upper);
}
static void ParseCustomShaderSections(bool parallel)
{
	wchar_t setting[MAX_PATH];
	std::unordered_set<CustomShader*> failed;
	for (auto &[id, shader] : customShaders) {
		IniSectionScope scope(id);
		LogInfoW(L"[%s]\n", id.c_str());
		if (GetIniStringAndLog(id.c_str(), L"flags", 0, setting, MAX_PATH)) {
			shader.compile_flags = parse_enum_option_string<const wchar_t *, D3DCompileFlags, wchar_t*>
				(D3DCompileFlagNames, setting, NULL);
		}
		const auto namespace_path = ini_section_directory(scope.section);
		for (const auto *key : {L"vs", L"hs", L"ds", L"gs", L"ps", L"cs"})
			if (GetIniString(id.c_str(), key, 0, setting, MAX_PATH) &&
			    !shader.set_source(char(*key), setting, namespace_path))
				failed.insert(&shader);
	}

	CustomShader::compile_all(parallel, failed);
	for (auto &[id, shader] : customShaders) {
		// [Constants] can already reference the section. Leave a failed shader's lists empty.
		if (failed.contains(&shader)) {
			IniWarningBeep();
			continue;
		}
		IniSectionScope scope(id);
		const auto *shader_id = id.c_str();
		auto *custom_shader = &shader;
		ParseBlendState(custom_shader, shader_id);
		ParseDepthStencilState(custom_shader, shader_id);
		ParseRSState(custom_shader, shader_id);
		ParseTopology(custom_shader, shader_id);
		ParseSamplerState(custom_shader, shader_id);

		custom_shader->max_executions_per_frame =
			GetIniInt(shader_id, L"max_executions_per_frame", 0, NULL);

		ParseCommandList(shader_id, &custom_shader->command_list, &custom_shader->post_command_list, CustomShaderIniKeys);
		custom_shader->find_sampler_slots();
	}
	CustomShader::prune_compile_cache();
}

// "Explicit" means that this parses command lists sections that are
// *explicitly* called [CommandList*], as opposed to other sections that are
// implicitly command lists (such as ShaderOverride, Present, etc).
static void _EnumerateExplicitCommandListSections(IniSections::iterator lower, IniSections::iterator upper)
{
	IniSections::iterator i;
	wstring section_id;

	for (i = lower; i != upper; i++) {
		// Convert section name to lower case so our keys will be
		// consistent in the unordered_map:
		section_id = i->first;
		std::transform(section_id.begin(), section_id.end(), section_id.begin(), ::towlower);

		// Construct an explicit command list section in the global list:
		explicitCommandListSections[section_id];
	}
}
static void EnumerateExplicitCommandListSections()
{
	IniSections::iterator lower, upper;

	explicitCommandListSections.clear();

	lower = ini_sections.lower_bound(wstring(L"BuiltInCommandList"));
	upper = prefix_upper_bound(ini_sections, wstring(L"BuiltInCommandList"));
	_EnumerateExplicitCommandListSections(lower, upper);

	lower = ini_sections.lower_bound(wstring(L"CommandList"));
	upper = prefix_upper_bound(ini_sections, wstring(L"CommandList"));
	_EnumerateExplicitCommandListSections(lower, upper);
}

static void ParseExplicitCommandListSections()
{
	ExplicitCommandListSections::iterator i;
	ExplicitCommandListSection *command_list_section;
	const wstring *section_id;

	for (i = explicitCommandListSections.begin(); i != explicitCommandListSections.end(); i++) {
		IniSectionScope scope(i->first);
		section_id = &i->first;
		command_list_section = &i->second;

		// FIXME: This will be logged in lower case. It would be better
		// to use the original case, but not a big deal:
		LogInfoW(L"[%s]\n", section_id->c_str());
		ParseCommandList(section_id->c_str(), &command_list_section->command_list, &command_list_section->post_command_list, NULL);
	}
}

void FlagConfigReload(HackerDevice *device, void *private_data)
{
	// When we reload the configuration, we are going to clear the existing
	// key bindings and reassign them. Naturally this is not a safe thing
	// to do from inside a key binding callback, so we just set a flag and
	// do this after the input subsystem has finished dispatching calls.
	G->gReloadConfigPending = true;

	// We defer wiping the user config (if requested) until the reload in
	// case something marks the user config as dirty between now and then:
	G->gWipeUserConfig = !!private_data;
}

void ToggleInput(HackerDevice *device, void *private_data)
{
	G->disable_input = !G->disable_input;
	if (G->disable_input)
		ClearMouseRegions();
	LogOverlayW(LOG_INFO, L"> %ls %ls key bindings\n", G->disable_input ? L"Disabled" : L"Enabled", lookup_enum_name(InputDisableScopeNames, G->input_disable_scope));
}

static void ToggleFullScreen(HackerDevice *device, void *private_data)
{
	// SCREEN_FULLSCREEN has several options now, so to preserve the
	// current setting when toggled off we negate it:
	G->SCREEN_FULLSCREEN = -G->SCREEN_FULLSCREEN;
	LogInfo("> full screen forcing toggled to %d (will not take effect until next mode switch)\n", G->SCREEN_FULLSCREEN);
}

static void ForceFullScreen(HackerDevice *device, void *private_data)
{
	HackerSwapChain *mHackerSwapChain = device->GetHackerSwapChain();
	IDXGISwapChain1 *swap_chain;

	LogInfo("> Switching to exclusive full screen mode\n");

	if (!mHackerSwapChain) {
		LogOverlay(LOG_DIRE, "force_full_screen_on_key: Unable to find swap chain\n");
		return;
	}

	swap_chain = mHackerSwapChain->GetOrigSwapChain1();

	swap_chain->SetFullscreenState(TRUE, NULL);
	swap_chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
}

static void warn_of_conflicting_d3dx(wchar_t *dll_ini_path)
{
	wchar_t exe_ini_path[MAX_PATH];
	DWORD attrib;

	if (!GetModuleFileName(NULL, exe_ini_path, MAX_PATH))
		return;
	wcsrchr(exe_ini_path, L'\\')[1] = 0;
	wcscat(exe_ini_path, L"d3dx.ini");

	if (!wcscmp(dll_ini_path, exe_ini_path))
		return;

	attrib = GetFileAttributes(exe_ini_path);
	if (attrib == INVALID_FILE_ATTRIBUTES)
		return;

	LogOverlay(LOG_WARNING, "Detected a conflicting d3dx.ini in the game directory that is not being used.\n"
			"Using this configuration: %S\n", dll_ini_path);
}

struct PaletteSources {
	PaletteDeclaration *range;
	PaletteDeclaration::Files files;
	std::wstring ini_namespace;
};

struct PaletteMeshCache {
	struct Entry {
		std::vector<PaletteSources> sections;
		std::list<Entry*>::iterator position;
		std::optional<UINT> bytes;
	};
	std::unordered_map<const CustomResource*, Entry> meshes;
	std::map<const CustomResource*, UINT> ids;
	std::list<Entry*> recent;
	UINT bytes = 0;
	static constexpr UINT capacity = 128 << 20;
};

template<size_t N, class T = BYTE>
static ProjectedDraws::Groups selected_blend_groups(const ModDraw &draw, const BYTE *indices, UINT width,
		const BYTE *blends, std::span<const UINT16> full_groups, bool remapped)
{
	ProjectedDraws::Groups groups;
	bool unweighted = false;
	for (UINT i = 0; i < draw.count; ++i) {
		UINT index = 0;
		memcpy(&index, indices + i * width, width);
		Dx12Ray::PackedBlend<N, T> blend;
		const size_t vertex = INT64(index) + draw.base_vertex;
		memcpy(&blend, blends + vertex * sizeof(blend), sizeof(blend));
		UINT sum = 0;
		for (size_t j = 0; j < N; ++j) {
			if (blend.weights[j]) {
				const UINT group = full_groups.empty() ? blend.groups[j] : full_groups[vertex * N + j];
				if (group >= groups.size() || (!remapped && group != blend.groups[j]))
					return {};
				groups.set(group);
				sum += blend.weights[j];
			}
		}
		// An entirely unweighted triangle collapses to one point in the skin shader.
		if (i % 3 == 0)
			unweighted = !sum;
		if (sum != (unweighted ? 0u : (std::numeric_limits<T>::max)()))
			return {};
	}
	return groups;
}

struct SkinSources {
	const CustomResource *position, *blends, *vectors, *channels, *colors;
	const CustomResource *shape_ids, *shape_offsets;
	const CustomResource *full_groups, *forward, *reverse;
	auto operator<=>(const SkinSources &) const = default;
};

static bool whole_file(const CustomResource *source)
{
	return is_skin_file_buffer(source) && !source->written_by_command_list &&
		source->override_byte_width == -1 && source->override_array == -1 &&
		!(source->bind_flags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT));
}

static std::shared_ptr<Dx12Ray::SkinFiles> snapshot_skin(const SkinSources &sources,
		const FileContents &indices, const FileContents &blends, const ProjectedDraws::Stream &stream, UINT &budget)
{
	const UINT64 bytes = UINT64(stream.vertices) * 12;
	const UINT64 total = indices.size + blends.size + bytes;
	FileContents input;
	if (total > budget || !input.open(sources.position->filename.c_str()) || input.identity.size != bytes)
		return {};
	auto skin = std::make_shared<Dx12Ray::SkinFiles>();
	UINT available = budget - UINT(total);
	if (sources.full_groups || sources.forward || sources.reverse) {
		auto read_groups = [&](const CustomResource *source, std::vector<UINT16> &values, UINT64 expected) {
			FileContents file;
			if (!whole_file(source) || source->override_format != DXGI_FORMAT_R16_UINT ||
					!file.open(source->filename.c_str()))
				return false;
			const auto length = file.identity.size;
			if (!length || length > available || (expected ? length != expected : length % (512 * sizeof(UINT16))))
				return false;
			values.resize(length / sizeof(UINT16));
			available -= UINT(length);
			return file.read_into(reinterpret_cast<BYTE*>(values.data()), 0, length);
		};
		if (!read_groups(sources.full_groups, skin->full_groups, blends.size) ||
				!read_groups(sources.forward, skin->forward, 0) ||
				!read_groups(sources.reverse, skin->reverse, skin->forward.size() * sizeof(UINT16)))
			return {};
	}
	if (sources.shape_ids || sources.shape_offsets) {
		const auto *ids = sources.shape_ids;
		const auto *offsets = sources.shape_offsets;
		FileContents vertices, deltas;
		if (!whole_file(ids) || !whole_file(offsets) ||
				ids->override_format != DXGI_FORMAT_R32_UINT || ids->override_stride != 4 ||
				offsets->override_format != DXGI_FORMAT_R16_FLOAT || offsets->override_stride != 2 ||
				!vertices.open(ids->filename.c_str()) || !deltas.open(offsets->filename.c_str()))
			return {};
		const auto length = vertices.identity.size;
		if (!length || length > available || length % sizeof(UINT) || deltas.identity.size != length * 3)
			return {};
		std::vector<UINT> values(length / sizeof(UINT));
		if (!vertices.read_into(reinterpret_cast<BYTE*>(values.data()), 0, length))
			return {};
		skin->shape_vertices.resize(stream.vertices);
		for (UINT vertex : values) {
			if (vertex >= stream.vertices)
				return {};
			skin->shape_vertices[vertex] = true;
		}
		available -= UINT(length);
	}
	skin->positions.resize(size_t(stream.vertices) * 3);
	if (!input.read_into(reinterpret_cast<BYTE*>(skin->positions.data()), 0, bytes))
		return {};
	skin->indices.assign(indices.data, indices.data + indices.size);
	if (stream.stride == 32)
		skin->blends.emplace<2>();
	else if (stream.stride == 16)
		skin->blends.emplace<1>();
	std::visit([&](auto &values) {
		values.resize(stream.vertices);
		memcpy(values.data(), blends.data, blends.size);
	}, skin->blends);
	budget = available;
	auto attribute = [&](const CustomResource *source) -> std::optional<Dx12Ray::SkinFiles::Attribute> {
		if (!source)
			return {};
		FileContents file;
		const UINT stride = source->override_stride;
		const UINT64 length = UINT64(stream.vertices) * stride;
		if (length > budget || !file.open(source->filename.c_str()) || file.identity.size != length)
			return {};
		std::vector<BYTE> data(length);
		if (!file.read_into(data.data(), 0, length))
			return {};
		budget -= UINT(length);
		return Dx12Ray::SkinFiles::Attribute{std::move(data), source->override_format, stride};
	};
	skin->vectors = attribute(sources.vectors);
	skin->channels = attribute(sources.channels);
	skin->colors = attribute(sources.colors);
	return skin;
}

static UINT inspect_palette_mesh(const CustomResource *ib, std::span<const PaletteSources> sections,
		std::map<const CustomResource*, UINT> &ids)
{
	auto id = [&](const CustomResource *resource) {
		return ids.try_emplace(resource, UINT(ids.size() + 1)).first->second;
	};
	std::map<const CustomResource*, UINT> sizes;
	UINT snapshot_bytes = PaletteMeshCache::capacity;
	UINT remaining_indices = 32 << 20, remaining_blends = 128 << 20;
	const UINT width = Dx12IndexWidth(ib->override_format);
	FileContents indices;
	if (!width || !whole_file(ib) || !indices.open(ib->filename.c_str()) ||
			indices.identity.size > snapshot_bytes || indices.identity.size % width || !indices.read())
		return 0;
	const UINT count = UINT(indices.size / width);
	std::map<const CustomResource*, FileContents> blends;
	std::map<SkinSources, std::shared_ptr<Dx12Ray::SkinFiles>> snapshots;
	for (const auto &[range, files, ini_namespace] : sections) {
		auto mesh = std::make_shared<ProjectedDraws::Mesh>();
		mesh->source = id(ib);
		mesh->width = width;
		mesh->indices = count;
		for (const auto &[slot, source] : files.streams) {
			if (!whole_file(source) || source->override_stride <= 0)
				break;
			const UINT stride = source->override_stride;
			auto [size, inserted] = sizes.try_emplace(source);
			if (inserted) {
				FileContents file;
				if (file.open(source->filename.c_str()) && file.identity.size <= UINT_MAX && !(file.identity.size % stride))
					size->second = UINT(file.identity.size / stride);
			}
			if (!size->second)
				break;
			auto format = source->override_format == (DXGI_FORMAT)-1 ? DXGI_FORMAT_UNKNOWN : source->override_format;
			mesh->streams.push_back({slot, id(source), stride, size->second, format});
		}
		if (mesh->streams.size() != files.streams.size())
			continue;
		const auto packed = [](const ProjectedDraws::Stream &stream) {
			return (stream.format == DXGI_FORMAT_R8_UINT && (stream.stride == 8 || stream.stride == 16)) ||
				(stream.format == DXGI_FORMAT_R16_UINT && stream.stride == 32);
		};
		const BYTE *data = nullptr;
		UINT blend_stride = 0;
		if (std::ranges::count_if(mesh->streams, packed) == 1) {
			const auto &stream = *std::ranges::find_if(mesh->streams, packed);
			auto *source = files.streams.at(stream.slot);
			auto [it, inserted] = blends.try_emplace(source);
			auto &file = it->second;
			if (inserted && file.open(source->filename.c_str()) && file.identity.size <= remaining_blends &&
					file.identity.size == UINT64(stream.vertices) * stream.stride && file.read())
				remaining_blends -= UINT(file.size);
			if (file.valid()) {
				mesh->blend_source = stream.source;
				data = file.data;
				blend_stride = stream.stride;
				auto unique = [&](auto accepts) -> const CustomResource* {
					const CustomResource *found = nullptr;
					for (const auto &s : mesh->streams) {
						if (s.vertices != stream.vertices || !accepts(s.format, s.stride))
							continue;
						if (found)
							return nullptr;
						found = files.streams.at(s.slot);
					}
					return found;
				};
				auto local_resource = [&](const std::wstring &section) -> const CustomResource* {
					std::wstring key;
					if (!get_namespaced_section_name_lower(&section, &ini_namespace, &key))
						return nullptr;
					auto found = customResources.find(key);
					return found == customResources.end() ? nullptr : &found->second;
				};
				if (files.blend_override && (blend_stride == 32 || files.blend_override != local_resource(L"ResourceBlendBufferOverride")))
					continue;
				const SkinSources sources{
					unique([](auto format, UINT stride) { return format == DXGI_FORMAT_R32G32B32_FLOAT && stride == 12; }),
					source,
					unique([](auto format, UINT stride) { return format == DXGI_FORMAT_R8G8B8A8_SNORM && stride == 8; }),
					unique([](auto format, UINT stride) { return (format == DXGI_FORMAT_R16G16_FLOAT && !(stride % 4)) ||
						(format == DXGI_FORMAT_R32G32_FLOAT && !(stride % 8)); }),
					unique([](auto format, UINT stride) { return format == DXGI_FORMAT_R8G8B8A8_UNORM && stride == 4; }),
					local_resource(L"ResourceShapeKeyVertexIdBuffer"),
					local_resource(L"ResourceShapeKeyVertexOffsetBuffer"),
					files.blend_override ? local_resource(L"ResourceBlendRemapVertexVGBuffer") : nullptr,
					files.blend_override ? local_resource(L"ResourceBlendRemapForwardBuffer") : nullptr,
					files.blend_override ? local_resource(L"ResourceBlendRemapReverseBuffer") : nullptr};
				if (sources.position) {
					auto [entry, fresh] = snapshots.try_emplace(sources);
					if (fresh)
						entry->second = snapshot_skin(sources, indices, file, stream, snapshot_bytes);
					mesh->files = entry->second;
				}
			}
		}
		std::span<const UINT16> full_groups;
		if (files.blend_override) {
			if (!mesh->files || mesh->files->full_groups.empty())
				continue;
			full_groups = mesh->files->full_groups;
		}
		ProjectedDraws::Groups used;
		bool complete = true;
		for (auto &run : range->runs) {
			run.blend_groups.reset();
			auto draw = run.draw;
			// Only project whole backed triangles. Keep the original command intact.
			if (range->registration && mesh->files && draw.start < count && draw.count > count - draw.start &&
					draw.count % 3 == 0 && (count - draw.start) % 3 == 0)
				draw.count = count - draw.start;
			if (draw.start >= count || draw.count > count - draw.start || draw.count > remaining_indices) {
				complete = false;
				break;
			}
			remaining_indices -= draw.count;
			const auto *start = indices.data + draw.start * width;
			auto [low, high] = index_extrema(start, draw.count, width);
			run.bounds = {INT64(low) + draw.base_vertex, INT64(high) + draw.base_vertex};
			if (data && run.bounds.first >= 0 && std::ranges::all_of(mesh->streams, [&](const auto &stream) {
					return run.bounds.second < stream.vertices;
				}))
				run.blend_groups = blend_stride == 32 ? selected_blend_groups<8, UINT16>(draw, start, width, data, {}, false)
					: blend_stride == 8 ? selected_blend_groups<4>(draw, start, width, data, full_groups, files.remapped)
					: selected_blend_groups<8>(draw, start, width, data, full_groups, files.remapped);
			used |= run.blend_groups;
		}
		if (!complete)
			continue;
		if (files.remapped) {
			// A row is usable only when every weighted group round-trips
			// through the importer's byte-sized local palette.
			const auto &forward = mesh->files->forward;
			const auto &reverse = mesh->files->reverse;
			for (UINT size : {1024u, 512u}) {
				if (forward.size() % size)
					continue;
				for (UINT offset = 0; offset < forward.size(); offset += size) {
					UINT group = 0;
					for (; group < used.size(); ++group) {
						if (!used.test(group))
							continue;
						if (group >= size || reverse[offset + group] > UINT8_MAX ||
								forward[offset + reverse[offset + group]] != group)
							break;
					}
					if (group == used.size()) {
						mesh->map_offset = offset;
						mesh->map_width = size;
						break;
					}
				}
				if (mesh->map_width)
					break;
			}
			if (!mesh->map_width)
				continue;
		}
		range->mesh = std::move(mesh);
	}
	return PaletteMeshCache::capacity - snapshot_bytes;
}

// Both projection sites hold the configuration lock. Closed lists keep
// their selected meshes alive independently of the cache.
void PaletteDeclaration::PrepareMesh() const
{
	auto &cache = *G->dx12_palette_meshes;
	auto &entry = cache.meshes.at(index_file);
	if (entry.bytes) {
		cache.recent.splice(cache.recent.begin(), cache.recent, entry.position);
		return;
	}
	entry.bytes = inspect_palette_mesh(index_file, entry.sections, cache.ids);
	entry.position = cache.recent.insert(cache.recent.begin(), &entry);
	cache.bytes += *entry.bytes;
	while (cache.bytes > PaletteMeshCache::capacity) {
		auto *old = cache.recent.back();
		cache.recent.pop_back();
		cache.bytes -= *old->bytes;
		old->bytes.reset();
		for (auto &section : old->sections)
			section.range->mesh.reset();
	}
}

static IfCommand *wwmi_enabled_branch(CommandListCommand *command, const CommandListVariable *enabled)
{
	auto *branch = dynamic_cast<IfCommand*>(command);
	auto *condition = branch ? branch->expression.evaluatable.get() : nullptr;
	if (!condition || !condition->as_operand || condition->as_operand->type != ParamOverrideType::VARIABLE ||
			condition->as_operand->var_ftarget != &enabled->fval ||
			(branch->false_commands_pre && !branch->false_commands_pre->ResolveCommandList()->commands.empty()))
		return nullptr;
	return branch;
}

static std::optional<PaletteDeclaration::Registration> wwmi_registration(CommandList &list, const std::wstring &name, PaletteDeclaration &range)
{
	if (name.empty() || list.commands.size() < 2)
		return {};
	auto detected = command_list_globals.find(get_namespaced_var_name_lower(L"$object_detected", &name));
	auto enabled = command_list_globals.find(get_namespaced_var_name_lower(L"$mod_enabled", &name));
	if (detected == command_list_globals.end() || enabled == command_list_globals.end() ||
			detected->second.flags != VariableFlags::GLOBAL || enabled->second.flags != VariableFlags::GLOBAL)
		return {};
	for (size_t i = 1; i < list.commands.size(); ++i) {
		auto *marker = dynamic_cast<VariableAssignment*>(list.commands[i - 1].get());
		float value;
		if (!marker || marker->var != &detected->second || !marker->expression.static_evaluate(&value) || value != 1)
			continue;
		auto *branch = wwmi_enabled_branch(list.commands[i].get(), &enabled->second);
		if (!branch)
			continue;
		CommandListSkinSection(branch->true_commands_pre.get(), name, range);
		if (i + 1 < list.commands.size()) {
			if (!range.skip_when_empty)
				CommandListSkinSection(&list, name, range);
			if (!range.skip_when_empty)
				return {};
		}
		range.detects_object = true;
		return PaletteDeclaration::Registration{&detected->second, &enabled->second};
	}
	return {};
}

static std::unordered_map<const CustomResource*, const CustomResource*> shape_key_sources()
{
	using Type = ResourceCopyTargetType;
	std::unordered_map<const CustomResource*, const CustomResource*> sources;
	auto applier = customShaders.find(L"customshader\\wwmiv1\\shapekeyapplier");
	if (applier == customShaders.end())
		return sources;
	// Older exporters bind a copy of the applier output as the position stream.
	// Recover the file only from the matching SRV, UAV, applier and copy sequence.
	for (auto &[name, section] : explicitCommandListSections) {
		const auto &commands = section.command_list.ResolveCommandList()->commands;
		for (size_t i = 2; i + 1 < commands.size(); ++i) {
			auto *run = dynamic_cast<RunCustomShaderCommand*>(commands[i].get());
			if (!run || run->custom_shader != &applier->second)
				continue;
			auto *input = dynamic_cast<ResourceCopyOperation*>(commands[i - 2].get());
			auto *output = dynamic_cast<ResourceCopyOperation*>(commands[i - 1].get());
			auto *copy = dynamic_cast<ResourceCopyOperation*>(commands[i + 1].get());
			if (!input || !output || !copy || input->dst.type != Type::SHADER_RESOURCE || input->dst.shader_type != L'c' ||
					output->dst.type != Type::UNORDERED_ACCESS_VIEW || output->dst.shader_type != L'c' ||
					copy->options != ResourceCopyOptions::COPY || output->options != ResourceCopyOptions::REFERENCE)
				continue;
			auto *source = input->StaticFileReference();
			auto *buffer = output->src.StaticCustomResource();
			auto *target = copy->dst.StaticCustomResource();
			if (!source || source->override_format != DXGI_FORMAT_R32G32B32_FLOAT || source->override_stride != 12 ||
					!buffer || buffer != copy->src.StaticCustomResource() || !target || !target->filename.empty())
				continue;
			auto [it, inserted] = sources.try_emplace(target, source);
			if (!inserted && it->second != source)
				it->second = nullptr;
		}
	}
	return sources;
}

void BuildTextureOverrideDrawMaps()
{
	G->mTextureOverrideDrawIndexMap.clear();
	G->mTextureOverrideDrawVertexMap.clear();
	G->dx12_palette_meshes.reset();
	G->dx12_palette_ranges.clear();
	G->dx12_skin_registrations.clear();
	if (!G->track_region_hashes && !dx12_track_rays)
		return;

	auto offset = command_list_globals.find(L"$\\wwmiv1\\vg_offset");
	auto count = command_list_globals.find(L"$\\wwmiv1\\vg_count");
	auto scale = command_list_globals.find(L"$\\wwmiv1\\custom_mesh_scale");
	auto merger = customShaders.find(L"customshader\\wwmiv1\\skeletonmerger");
	PaletteDeclaration::Inputs inputs{
		offset == command_list_globals.end() ? nullptr : &offset->second,
		count == command_list_globals.end() ? nullptr : &count->second,
		scale == command_list_globals.end() ? nullptr : &scale->second,
		merger == customShaders.end() ? nullptr : &merger->second,
	};
	bool palettes = dx12_track_rays && inputs.offset && inputs.count;
	std::map<std::wstring_view, UINT> owners;
	std::unordered_map<const CustomResource*, const CustomResource*> rest_positions;
	if (palettes && dx12_track_ray_meshes) {
		G->dx12_palette_meshes = std::make_shared<PaletteMeshCache>();
		rest_positions = shape_key_sources();
	}
	for (auto& pair : G->mTextureOverrideMap)
	{
		uint32_t hash = pair.first;
		TextureOverrideList& list = pair.second;

		for (TextureOverride& ov : list)
		{
			if (ov.match_index_count.op == FuzzyMatchOp::EQUAL && ov.match_index_count.rhs_type1 == FuzzyMatchOperandType::VALUE) {
				G->mTextureOverrideDrawIndexMap[ov.match_index_count.val].emplace_back(TextureOverrideFuzzyMatch{ hash, const_cast<TextureOverride*>(&ov) });
				PaletteDeclaration range{};
				PaletteDeclaration::Files files;
				if (palettes && CommandListPaletteRange(&ov.command_list, inputs, range, files)) {
					const auto &name = ini_sections.at(ov.ini_section).ini_namespace;
					range.owner = owners.try_emplace(name, UINT(owners.size() + 1)).first->second;
					if (dx12_track_ray_meshes) {
						if (auto registration = wwmi_registration(ov.command_list, name, range); registration && (!range.runs.empty() || (range.skip_when_empty && range.skip_only)))
							range.registration = &G->dx12_skin_registrations.try_emplace(range.owner, *registration).first->second;
					}
					auto &stored = G->dx12_palette_ranges.emplace(&ov, std::move(range)).first->second;
					if (dx12_track_ray_meshes && (!stored.runs.empty() || stored.skip_only) && files.indices && !files.streams.empty()) {
						stored.index_file = files.indices;
						for (auto &[slot, stream] : files.streams) {
							auto position = rest_positions.find(stream);
							if (position != rest_positions.end() && position->second)
								stream = position->second;
						}
						G->dx12_palette_meshes->meshes[files.indices].sections.push_back({&stored, std::move(files), name});
					}
				}
				continue;
			}
			if (ov.match_vertex_count.op == FuzzyMatchOp::EQUAL && ov.match_vertex_count.rhs_type1 == FuzzyMatchOperandType::VALUE) {
				G->mTextureOverrideDrawVertexMap[ov.match_vertex_count.val].emplace_back(TextureOverrideFuzzyMatch{ hash, const_cast<TextureOverride*>(&ov) });
				continue;
			}
		}
	}
	if (!G->dx12_skin_registrations.empty()) {
		// Prefer the unique drawn mesh for a skip-only section. Standalone
		// skips can provide their own streams without issuing a draw.
		std::unordered_map<UINT, const PaletteDeclaration*> sources;
		for (auto &[key, range] : G->dx12_palette_ranges) {
			const auto &commands = key->command_list.commands;
			if (!range.registration && (range.index_file || range.skip_only) && !commands.empty()) {
				auto owner = G->dx12_skin_registrations.find(range.owner);
				if (owner != G->dx12_skin_registrations.end()) {
					auto *branch = wwmi_enabled_branch(commands.back().get(), owner->second.enabled);
					if (branch) {
						CommandListSkinSection(branch->true_commands_pre.get(), ini_sections.at(key->ini_section).ini_namespace, range);
						if (range.skip_only ? range.skip_when_empty : range.index_file != nullptr)
							range.registration = &owner->second;
					}
				}
			}
			if (!range.registration || !range.index_file || range.skip_only)
				continue;
			auto [it, inserted] = sources.try_emplace(range.owner, &range);
			if (!inserted && it->second && it->second->index_file != range.index_file)
				it->second = nullptr;
		}
		for (auto &[key, range] : G->dx12_palette_ranges)
			if (range.registration && range.skip_only)
				range.skip_source = sources[range.owner];
		auto registration_for = [&](const TextureOverride &ov) -> PaletteDeclaration::Registration* {
			auto section = ini_sections.find(ov.ini_section);
			if (section == ini_sections.end())
				return nullptr;
			auto owner = owners.find(section->second.ini_namespace);
			if (owner == owners.end())
				return nullptr;
			auto it = G->dx12_skin_registrations.find(owner->second);
			return it == G->dx12_skin_registrations.end() ? nullptr : &it->second;
		};
		for (const auto &filter : G->mFuzzyTextureOverrides) {
			const auto &ov = *filter->texture_override;
			if (!filter->matches_tex2d || ov.filter_index == FLT_MAX || !ov.iterations.empty() ||
					ov.match_vertex_count.op != FuzzyMatchOp::ALWAYS || ov.match_first_vertex.op != FuzzyMatchOp::ALWAYS ||
					ov.match_instance_count.op != FuzzyMatchOp::ALWAYS || ov.match_first_instance.op != FuzzyMatchOp::ALWAYS)
				continue;
			if (auto *registration = registration_for(ov))
				registration->filters.push_back(filter.get());
		}
		for (auto &[hash, list] : G->mTextureOverrideMap) {
			// Keep the importer's priority order within each mesh owner.
			std::unordered_set<PaletteDeclaration::Registration*> unsupported;
			for (auto &ov : list) {
				auto *registration = registration_for(ov);
				if (!registration || unsupported.contains(registration))
					continue;
				auto texture = PaletteDeclaration::Texture::FromOverride(ov, registration->detected);
				if (!texture) {
					registration->textures.erase(hash);
					unsupported.insert(registration);
					continue;
				}
				auto [rule, inserted] = registration->textures.try_emplace(hash, std::move(*texture));
				if (!inserted)
					std::ranges::move(texture->choices, std::back_inserter(rule->second.choices));
			}
		}
	}
	if (Dx12RasterLog::enabled) {
		for (const auto &[hash, list] : G->mTextureOverrideMap)
			for (const auto &ov : list)
				if (auto it = G->dx12_palette_ranges.find(&ov); it != G->dx12_palette_ranges.end())
					Dx12TraceRasterSection(ov, ini_section_path(ini_sections.at(ov.ini_section)), hash, it->second);
	}
}

void LoadConfigFile(bool parallel_shaders)
{
	CriticalSectionGuard(&G->mCriticalSection);
	ModAudio::Cancel();
	ModAudio::ResetCommands();
	G->pending_dxil_access_stages = 0;
	wchar_t iniFile[MAX_PATH], logFilename[MAX_PATH];
	wchar_t setting[MAX_PATH];

	setlocale(LC_CTYPE, "en_US.UTF-8");

	if (!GetModuleFileName(migoto_handle, iniFile, MAX_PATH))
		DoubleBeepExit();
	wcsrchr(iniFile, L'\\')[1] = 0;
	wcscpy(logFilename, iniFile);
	wcscat(iniFile, INI_FILENAME);
	wcscat(logFilename, L"d3d11_log.txt");
	warn_of_conflicting_d3dx(iniFile);

	// Log all settings that are _enabled_, in order, 
	// so that there is no question what settings we are using.

	// [Logging]

	gLogVerbosity = LogVerbosity::INVALID;

	// GetPrivateProfileString is used because we need to initialize LogFile before using GetIni* helpers.
	static wchar_t log_level[MAX_PATH] = { 0 };
	GetPrivateProfileString(L"Logging", L"log_level", L"", log_level, MAX_PATH, iniFile);
	bool log_level_specified = log_level[0] != L'\0';

	bool init_log_file = false;
	if (log_level_specified)
	{
		// New: `log_level` takes precedence over legacy options.
		gLogVerbosity = lookup_enum_val(LogVerbosityNames, static_cast<const wchar_t*>(log_level), LogVerbosity::INVALID);
		if (gLogVerbosity != LogVerbosity::INVALID)
		{
			init_log_file = gLogVerbosity != LogVerbosity::DISABLED;
		}
	}

	if (gLogVerbosity == LogVerbosity::INVALID)
	{
		// Handle legacy `calls` option.
		bool log_calls = GetPrivateProfileInt(L"Logging", L"calls", 0, iniFile);
		if (log_calls)
		{
			init_log_file = true;  // `calls` option historically toggles logging.
			gLogVerbosity = LogVerbosity::INFO;
		}

		// Handle legacy `debug` option.
		bool log_debug = GetPrivateProfileInt(L"Logging", L"debug", 0, iniFile);
		if (log_debug && log_calls)  // `debug` option historically relies on `calls = 1` set.
		{
			gLogVerbosity = LogVerbosity::DEBUG;
		}
	}

	if (init_log_file)
	{
		if (!LogFile)
			LogFile = _wfsopen(logFilename, L"w", _SH_DENYNO);

		if (!LogFile)
			gLogVerbosity = LogVerbosity::DISABLED;
	}

	if (gLogVerbosity == LogVerbosity::INVALID)
		gLogVerbosity = LogVerbosity::DISABLED;

	if (gLogVerbosity != LogVerbosity::DISABLED)
	{
		LogWarning("\nD3D11 DLL starting init - v %s - %s\n", VER_FILE_VERSION_STR, LogTime().c_str());

		wchar_t our_path[MAX_PATH], exe_path[MAX_PATH];
		GetModuleFileName(migoto_handle, our_path, MAX_PATH);
		GetModuleFileName(NULL, exe_path, MAX_PATH);

		LogWarning("Game path: %S\n", exe_path);
		LogWarning("3DMigoto path: %S\n\n", our_path);

		LogInfoW(L"----------- " INI_FILENAME L" settings -----------\n");

		LogInfo("[Logging]\n");
		LogInfoW(L"  log_level=%ls\n", lookup_enum_name(LogVerbosityNames, gLogVerbosity));
	}

	gLogDebug = gLogVerbosity == LogVerbosity::DEBUG;

	DesktopChannelBeginConfigLoad();
	ParseIniFile(iniFile);
	const auto audio_settings = ParseAudioSettings();
	// Only the primary INI controls WebUI settings.
	WebUI::BeginConfig(GetIniBool(L"System", L"enable_web_ui", true, nullptr),
		GetIniInt(L"System", L"web_ui_idle_seconds", 30, nullptr));
	InsertBuiltInIniSections();

	// Unbuffered logging to remove need for fflush calls, and r/w access to make it easy
	// to open active files.
	if (LogFile && GetIniBool(L"Logging", L"unbuffered", false, NULL))
	{
		int unbuffered = setvbuf(LogFile, NULL, _IONBF, 0);
		LogInfo("    unbuffered return: %d\n", unbuffered);
	}

	// Set the CPU affinity based upon d3dx.ini setting.  Useful for debugging and shader hunting in AC3.
	if (GetIniBool(L"Logging", L"force_cpu_affinity", false, NULL))
	{
		DWORD one = 0x01;
		BOOL affinity = SetProcessAffinityMask(GetCurrentProcess(), one);
		LogInfo("    force_cpu_affinity return: %s\n", affinity ? "true" : "false");
	}

	// If specified in Logging section, wait for Attach to Debugger.
	int debugger = GetIniInt(L"Logging", L"waitfordebugger", 0, NULL);
	if (debugger > 0)
	{
		do
		{
			Sleep(250);
		} while (!IsDebuggerPresent());
		if (debugger > 1)
			__debugbreak();
	}

	debugger = GetIniInt(L"Logging", L"crash", false, NULL);
	if (debugger)
		install_crash_handler(debugger);

	G->dump_all_profiles = GetIniBool(L"Logging", L"dump_all_profiles", false, NULL);

	if (GetIniBool(L"Logging", L"debug_locks", false, NULL))
		enable_lock_dependency_checks();

	wcsrchr(logFilename, L'\\')[1] = 0;
	Profiling::Spike::init(GetIniFloat(L"Logging", L"spike_log_threshold", 0, NULL),
			GetIniFloat(L"Logging", L"spike_log_relative", 0, NULL),
			GetIniBool(L"Logging", L"spike_log_command_detail", false, NULL), logFilename);
	GpuWatch::init(GetIniInt(L"Logging", L"gpu_watch", 0, NULL), GetIniBool(L"Logging", L"gpu_watch_debug_layer", false, NULL), GetIniBool(L"Logging", L"gpu_watch_aftermath", false, NULL), logFilename);

	G->gShowWarnings = GetIniBool(L"Logging", L"show_warnings", true, NULL);

	// [Include]
	LogInfo("[Include]\n");

	// Allows to delay DLL initialization by given ms count
	G->gDllInitializationDelay = GetIniInt(L"System", L"dll_initialization_delay", 0, NULL);

	// If enabled, prevents loading of includes during initialization
	G->gSkipEarlyIncludesLoad = GetIniBool(L"System", L"skip_early_includes_load", true, NULL);

	// Allows to delay initial config reload (any negative number disables it)
	G->gConfigInitializationDelay = GetIniInt(L"System", L"config_initialization_delay", 0, NULL);
	if (G->gConfigInitializationDelay < 0) {
		G->gConfigInitialized = true;
	}

	// Reuse exact file names from this load's directory enumeration only.
	std::unordered_set<wstring> included_files;
	// Heap tracking must be configured before deferred includes load on the first Present.
	const bool ray_profile = std::ranges::any_of(GetIniStringMultipleKeys(L"Include", L"include"), [](const auto &file) {
		const auto importer = std::filesystem::path(file).lexically_normal().parent_path();
		if (_wcsicmp(importer.parent_path().filename().c_str(), L"Core"))
			return false;
		const auto name = importer.filename();
		return !_wcsicmp(name.c_str(), L"WWMI") || !_wcsicmp(name.c_str(), L"ZZMI");
	});
	const bool load_includes = G->gConfigInitialized || !G->gSkipEarlyIncludesLoad;
	if (load_includes) {
		ParseIncludedIniFiles(included_files);
		// User config is loaded very last to allow it to override all other ini files.
		ParsePersistentSettings();
	}

	// [System]
	LogInfo("[System]\n");
	GetIniStringAndLog(L"System", L"proxy_d3d11", 0, G->CHAIN_DLL_PATH, MAX_PATH);	
	G->load_library_redirect = GetIniInt(L"System", L"load_library_redirect", 2, NULL);

	G->enable_check_interface = GetIniBool(L"System", L"allow_check_interface", false, NULL);
	G->enable_create_device = GetIniInt(L"System", L"allow_create_device", 0, NULL);
	G->enable_platform_update = GetIniBool(L"System", L"allow_platform_update", false, NULL);
	G->force_multithreaded_device = GetIniBool(L"System", L"force_multithreaded_device", false, NULL);
	// TODO: Enable this by default if wider testing goes well:
	G->check_foreground_window = GetIniBool(L"System", L"check_foreground_window", false, NULL);

	// Allows to change interval between persistent vars autosaving to d3dx_user.ini (any negative number to disable it)
	G->gSettingsAutoSaveInterval = GetIniInt(L"System", L"settings_auto_save_interval", 60, NULL);
	if (G->gSettingsAutoSaveInterval < 0) {
		G->gSettingsAutoSaveInterval = 2147483647;
	}

	// Controls whether saved values of persistent variables should be cleared when source mods are no longer detected (disabled or removed).
	G->clear_unknown_settings = GetIniBool(L"System", L"clear_unknown_settings", true, NULL);

	// Controls whether persistent variables of mods that override their namespace are saved under the namespace or the ini file path.
	G->persistent_variable_key = GetIniEnumClass(L"System", L"persistent_variable_key", PersistentVariableKey::NAMESPACE, NULL, PersistentVariableKeyNames);

	// Allows to configure fallback screen resolution to be used as return for `window_width` and `window_height`
	G->gFallbackScreenWidth = GetIniInt(L"System", L"screen_width", 1920, NULL);
	if (G->gFallbackScreenWidth < 640 || G->gFallbackScreenWidth > 15360) {
		G->gFallbackScreenWidth = 1920;
	}
	G->gFallbackScreenHeight = GetIniInt(L"System", L"screen_height", 1080, NULL);
	if (G->gFallbackScreenHeight < 480 || G->gFallbackScreenHeight > 8640) {
		G->gFallbackScreenHeight = 1080;
	}

	G->gForceDetectColorSpace = GetIniBool(L"System", L"force_detect_color_space", false, NULL);

	// [Input]
	LogInfo("[Input]\n");
	RegisterIniKeyBinding(L"Input", L"toggle_input", ToggleInput, NULL, 0, NULL);
	bool disable_input_initialized = G->input_disable_scope != InputDisableScope::INVALID;
	G->input_disable_scope = GetIniEnumClass(L"Input", L"input_disable_mode", InputDisableScope::MODS, NULL, InputDisableScopeNames);
	if (!disable_input_initialized)
		G->disable_input = !GetIniBool(L"Input", L"input", true, NULL);

	// [Device] (DXGI parameters)
	LogInfo("[Device]\n");
	G->SCREEN_WIDTH = GetIniInt(L"Device", L"width", -1, NULL);
	G->SCREEN_HEIGHT = GetIniInt(L"Device", L"height", -1, NULL);
	G->SCREEN_REFRESH = GetIniInt(L"Device", L"refresh_rate", -1, NULL);
	G->SCREEN_UPSCALING = GetIniInt(L"Device", L"upscaling", 0, NULL);
	G->UPSCALE_MODE = GetIniInt(L"Device", L"upscale_mode", 0, NULL);

	if (GetIniStringAndLog(L"Device", L"filter_refresh_rate", 0, setting, MAX_PATH))
	{
		swscanf_s(setting, L"%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
			G->FILTER_REFRESH + 0, G->FILTER_REFRESH + 1, G->FILTER_REFRESH + 2, G->FILTER_REFRESH + 3, 
			G->FILTER_REFRESH + 4, G->FILTER_REFRESH + 5, G->FILTER_REFRESH + 6, G->FILTER_REFRESH + 7, 
			G->FILTER_REFRESH + 8, G->FILTER_REFRESH + 9);
	}

	G->SCREEN_FULLSCREEN = GetIniInt(L"Device", L"full_screen", -1, NULL);
	RegisterIniKeyBinding(L"Device", L"toggle_full_screen", ToggleFullScreen, NULL, 0, NULL);
	RegisterIniKeyBinding(L"Device", L"force_full_screen_on_key", ForceFullScreen, NULL, 0, NULL);
	G->SCREEN_ALLOW_COMMANDS = GetIniBool(L"Device", L"allow_windowcommands", false, NULL);

	G->mResolutionInfo.from = GetIniEnumClass(L"Device", L"get_resolution_from", GetResolutionFrom::INVALID, NULL, GetResolutionFromNames);

	G->hide_cursor = GetIniBool(L"Device", L"hide_cursor", false, NULL);
	G->cursor_upscaling_bypass = GetIniBool(L"Device", L"cursor_upscaling_bypass", true, NULL);

	// [Rendering]
	LogInfo("[Rendering]\n");

	G->shader_hash_type = GetIniEnumClass(L"Rendering", L"shader_hash", ShaderHashType::FNV, NULL, ShaderHashNames);
	G->texture_hash_version = GetIniInt(L"Rendering", L"texture_hash", 0, NULL);
	G->extended_rendering = GetIniBool(L"Rendering", L"extended_rendering", true, NULL);
	const bool unified_shader = GetIniBool(L"Rendering", L"unified_shader", true, NULL);
	ShaderRegexGroup::CandidatePolicy candidate_policy;
	auto read_threshold = [](const wchar_t *key, uint8_t &value) {
		int setting = GetIniInt(L"Rendering", key, value, nullptr);
		if (setting < 0 || setting > 100)
			IniWarningW(L"[Rendering] %ls=%d is outside 0-100, using %u\n", key, setting, unsigned(value));
		else
			value = uint8_t(setting);
	};
	read_threshold(L"unified_shader_min_score", candidate_policy.min_score);
	read_threshold(L"unified_shader_min_margin", candidate_policy.min_margin);
	G->dx12_dump_hashes = GetIniBool(L"Hunting", L"dx12_dump_hashes", false, NULL);
	Dx12ConfigureHashCollection(G->dx12_dump_hashes, gLogDebug);
	bool ray_setting;
	const int ray_mode = GetIniValue<int>(L"Rendering", L"dx12_ray_tracing", ray_profile ? 2 : 0, &ray_setting, true,
		[](const wchar_t *section, const wchar_t *key, const wstring &value, int &mode, bool warn, const wstring *ns) {
			if (value == L"2") {
				mode = 2;
				return true;
			}
			bool enabled;
			if (!ParseBoolValue(section, key, value, enabled, warn, ns))
				return false;
			mode = enabled;
			return true;
		}, LogIniInt);
	const bool runtime = ray_mode != 0;
	const bool trace = GetIniBool(L"Hunting", L"dx12_trace_rays", false, nullptr);
	const bool trace_meshes = trace && GetIniBool(L"Hunting", L"dx12_trace_ray_meshes", false, nullptr);
	const bool allow_overrides = runtime || (!ray_setting && trace_meshes);
	Dx12ConfigureRayTrace({
		.automatic = ray_mode == 2,
		.trace = trace,
		.trace_meshes = trace_meshes,
		.visibility = allow_overrides && GetIniBool(L"Hunting", L"dx12_ray_visibility", runtime, nullptr),
		.materials = allow_overrides && GetIniBool(L"Hunting", L"dx12_ray_materials", runtime, nullptr),
		.registration = allow_overrides && GetIniBool(L"Hunting", L"dx12_ray_registration", runtime, nullptr),
		.raster = allow_overrides && GetIniBool(L"Hunting", L"dx12_ray_raster", runtime, nullptr),
		.diagnostics = GetIniBool(L"Hunting", L"dx12_ray_diagnostics", false, nullptr),
		.capture = GetIniBool(L"Hunting", L"dx12_ray_capture", false, nullptr),
	});
	G->vk_dump_hashes = GetIniBool(L"Hunting", L"vk_dump_hashes", false, NULL);
	GetIniStringAndLog(L"Rendering", L"vk_backend", L"native", setting, MAX_PATH);
	G->vk_native_backend = !!_wcsicmp(setting, L"d3d12");
	if (G->vk_native_backend && _wcsicmp(setting, L"native"))
		IniWarningW(L"Unknown vk_backend %ls, using native\n", setting);
	G->vk_buffers_first = GetIniBool(L"Rendering", L"vk_buffers_first", false, NULL);
	G->vk_cache_patched_shaders = GetIniBool(L"Rendering", L"vk_cache_patched_shaders", true, NULL);
	G->vk_cache_pipelines = GetIniBool(L"Rendering", L"vk_cache_pipelines", true, NULL);
	G->dx12_cache_pipelines = GetIniBool(L"Rendering", L"dx12_cache_pipelines", true, NULL);
	G->dx12_cache_patched_shaders = GetIniBool(L"Rendering", L"dx12_cache_patched_shaders", true, NULL);
	G->dx12_debug_layer = GetIniBool(L"Rendering", L"dx12_debug_layer", false, NULL);
	G->dx12_dred = GetIniBool(L"Rendering", L"dx12_dred", false, NULL);
	G->dx12_stall_dump_seconds = max(0, GetIniInt(L"Rendering", L"dx12_stall_dump_seconds", 0, NULL));
	G->dx12_evict_idle = GetIniBool(L"Rendering", L"dx12_evict_idle", true, NULL);
	G->dx12_evict_idle_seconds = max(0, GetIniInt(L"Rendering", L"dx12_evict_idle_seconds", 10, NULL));
	G->dx12_evict_budget_percent = min(max(0, GetIniInt(L"Rendering", L"dx12_evict_budget_percent", 75, NULL)), 1000);
	// 2 defers every upload, for testing the deferred path where uploads read fast
	G->dx12_defer_upload_hash = min(max(0, GetIniInt(L"Rendering", L"dx12_defer_upload_hash", 1, NULL)), 2);

	G->analyse_fingerprints = GetIniBool(L"Rendering", L"analyse_fingerprints", false, NULL);
	G->dhash_mip_size = GetIniInt(L"Rendering", L"dhash_mip_size", 256, NULL);
	G->dhash_allow_rehash = GetIniBool(L"Rendering", L"dhash_allow_rehash", false, NULL);

	if (GetIniStringAndLog(L"Rendering", L"override_directory", 0, G->SHADER_PATH, MAX_PATH))
	{
		while (G->SHADER_PATH[wcslen(G->SHADER_PATH) - 1] == L' ')
			G->SHADER_PATH[wcslen(G->SHADER_PATH) - 1] = 0;
		if (G->SHADER_PATH[1] != ':' && G->SHADER_PATH[0] != '\\')
		{
			GetModuleFileName(migoto_handle, setting, MAX_PATH);
			wcsrchr(setting, L'\\')[1] = 0;
			wcscat(setting, G->SHADER_PATH);
			wcscpy(G->SHADER_PATH, setting);
		}
		// Create directory?
		CreateDirectoryEnsuringAccess(G->SHADER_PATH);
	}
	if (GetIniStringAndLog(L"Rendering", L"cache_directory", 0, G->SHADER_CACHE_PATH, MAX_PATH))
	{
		while (G->SHADER_CACHE_PATH[wcslen(G->SHADER_CACHE_PATH) - 1] == L' ')
			G->SHADER_CACHE_PATH[wcslen(G->SHADER_CACHE_PATH) - 1] = 0;
		if (G->SHADER_CACHE_PATH[1] != ':' && G->SHADER_CACHE_PATH[0] != '\\')
		{
			GetModuleFileName(migoto_handle, setting, MAX_PATH);
			wcsrchr(setting, L'\\')[1] = 0;
			wcscat(setting, G->SHADER_CACHE_PATH);
			wcscpy(G->SHADER_CACHE_PATH, setting);
		}
		// Create directory?
		CreateDirectoryEnsuringAccess(G->SHADER_CACHE_PATH);
	}

	ShaderStats::enabled = GetIniBool(L"Logging", L"shader_cache_stats", false, NULL);
	G->CACHE_SHADERS = GetIniBool(L"Rendering", L"cache_shaders", true, NULL);
	G->strict_shader_cache = GetIniInt(L"Rendering", L"shader_cache_policy", 1, NULL) != 1;
	static uint64_t identity = 0;
	if (G->strict_shader_cache && !identity) {
		identity = ShaderCache::module_identity(migoto_handle);
		if (!identity) {
			G->CACHE_SHADERS = false;
			G->dx12_cache_patched_shaders = false;
			G->vk_cache_patched_shaders = false;
			LogInfo("Strict shader cache disabled until reload: unable to identify the DLL\n");
		}
	}
	ShaderCache::strict_build = G->strict_shader_cache ? identity : 0;
	LogInfo("Shader cache policy: %s\n", G->strict_shader_cache ? "strict" : "compatible");
	ConfigureResourceStats(GetIniBool(L"Logging", L"resource_memory_stats", false, NULL));
	ShaderCache::disk_budget = uint64_t(std::clamp(GetIniInt(L"Rendering", L"shader_cache_size_mb", 512, NULL), 1, 16384)) << 20;
	ShaderCache::memory_budget = uint64_t(std::clamp(GetIniInt(L"Rendering", L"shader_cache_memory_mb", 128, NULL), 0, 4096)) << 20;
	set_shader_regex_background(GetIniInt(L"Rendering", L"shader_regex_background", 0, NULL));
	G->share_duplicate_resources = GetIniBool(L"Rendering", L"share_duplicate_resources", true, NULL);
	ConfigureResourceCache(std::clamp(GetIniInt(L"Rendering", L"resource_cache_mb", -1, NULL), -1, 4096),
		std::clamp(GetIniInt(L"Rendering", L"resource_evict_budget_percent", 90, NULL), 0, 100),
		std::clamp(GetIniInt(L"Rendering", L"resource_evict_idle_seconds", 15, NULL), 1, 3600),
		std::clamp(GetIniInt(L"Rendering", L"resource_cache_seconds", 30, NULL), 1, 3600));
	G->prefetch_resource_files = GetIniBool(L"Rendering", L"prefetch_resource_files", true, NULL);
	if (load_includes) {
		const int budget = GetIniBool(L"Rendering", L"cache_wic_textures", true, NULL)
			? std::clamp(GetIniInt(L"Rendering", L"wic_cache_size_mb", 768, NULL), 0, 16384) : 0;
		G->cache_wic_textures = budget > 0;
		ConfigureWicCache(G->SHADER_CACHE_PATH, budget);
	}
	G->SCISSOR_DISABLE = GetIniBool(L"Rendering", L"rasterizer_disable_scissor", false, NULL);
	G->track_texture_updates = GetIniBoolOrInt(L"Rendering", L"track_texture_updates", 0, NULL);
	G->match_lower_mip_textures = GetIniBool(L"Rendering", L"match_lower_mip_textures", false, NULL);

	if (GetIniStringAndLog(L"Rendering", L"cache_resource_data", 0, setting, MAX_PATH)) {
		if (wcscmp(setting, L"none") == 0)
			G->cache_resource_data = DataCacheBindFlags::INVALID;
		else
			G->cache_resource_data = parse_enum_option_string<const wchar_t*, DataCacheBindFlags, wchar_t*>
				(DataCacheBindFlagNames, setting, NULL);
	}

	G->track_region_hashes = GetIniBool(L"Rendering", L"track_region_hashes", false, NULL);
	// Force enable IB and VB data caching, since efficient region hashing requires data to be in RAM.
	if (G->track_region_hashes) {
		G->cache_resource_data |= DataCacheBindFlags::INDEX_BUFFER;
		G->cache_resource_data |= DataCacheBindFlags::VERTEX_BUFFER;
		// CB caching is not really required, but lets keep it there until everyone gets updated EFMI and XXMI Launcher.
		G->cache_resource_data |= DataCacheBindFlags::CONSTANT_BUFFER;  // TODO: Remove after a grace period.
	}

	G->track_implicit_index_buffers = GetIniBool(L"Rendering", L"track_implicit_index_buffers", false, NULL);
	G->allow_buffer_resize = GetIniBool(L"Rendering", L"allow_buffer_resize", true, NULL);
	G->assemble_signature_comments = GetIniBool(L"Rendering", L"assemble_signature_comments", false, NULL);
	G->disassemble_undecipherable_custom_data = GetIniBool(L"Rendering", L"disassemble_undecipherable_custom_data", false, NULL);
	G->patch_cb_offsets = GetIniBool(L"Rendering", L"patch_assembly_cb_offsets", false, NULL);
	G->shader_precompile_limit = std::clamp(GetIniInt(L"Rendering", L"shader_precompile_limit", 32, NULL), 0, 256);
	G->recursive_include = GetIniBoolOrInt(L"Rendering", L"recursive_include", false, NULL);

	G->EXPORT_FIXED = GetIniBool(L"Rendering", L"export_fixed", false, NULL);
	G->EXPORT_SHADERS = GetIniBool(L"Rendering", L"export_shaders", false, NULL);
	G->EXPORT_HLSL = GetIniInt(L"Rendering", L"export_hlsl", 0, NULL);
	G->EXPORT_BINARY = GetIniBool(L"Rendering", L"export_binary", false, NULL);
	G->DumpUsage = GetIniBool(L"Rendering", L"dump_usage", false, NULL);

	G->IniParamsReg = GetIniInt(L"Rendering", L"ini_params", 120, NULL);
	G->decompiler_settings.IniParamsReg = G->IniParamsReg;
	if (G->IniParamsReg >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
		IniWarningW(L"Option ini_params=%i out of range\n - [%ls]\n", G->IniParamsReg, INI_FILENAME);
		G->IniParamsReg = -1;
	}

	// Automatic section
	G->decompiler_settings.fixSvPosition = GetIniBool(L"Rendering", L"fix_sv_position", false, NULL);
	G->decompiler_settings.recompileVs = GetIniBool(L"Rendering", L"recompile_all_vs", false, NULL);
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_DepthTexture1", 0, setting, MAX_PATH))
	{
		char buf[MAX_PATH];
		wcstombs(buf, setting, MAX_PATH);
		char *end = RightStripA(buf);
		G->decompiler_settings.ZRepair_DepthTextureReg1 = *end; *(end - 1) = 0;
		char *start = buf; while (isspace(*start)) start++;
		G->decompiler_settings.ZRepair_DepthTexture1 = start;
	}
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_DepthTexture2", 0, setting, MAX_PATH))
	{
		char buf[MAX_PATH];
		wcstombs(buf, setting, MAX_PATH);
		char *end = RightStripA(buf);
		G->decompiler_settings.ZRepair_DepthTextureReg2 = *end; *(end - 1) = 0;
		char *start = buf; while (isspace(*start)) start++;
		G->decompiler_settings.ZRepair_DepthTexture2 = start;
	}
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_ZPosCalc1", 0, setting, MAX_PATH))
		G->decompiler_settings.ZRepair_ZPosCalc1 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_ZPosCalc2", 0, setting, MAX_PATH))
		G->decompiler_settings.ZRepair_ZPosCalc2 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_PositionTexture", 0, setting, MAX_PATH))
		G->decompiler_settings.ZRepair_PositionTexture = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_PositionCalc", 0, setting, MAX_PATH))
		G->decompiler_settings.ZRepair_WorldPosCalc = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_Dependencies1", 0, setting, MAX_PATH))
	{
		char buf[MAX_PATH];
		wcstombs(buf, setting, MAX_PATH);
		char *start = buf; while (isspace(*start)) ++start;
		while (*start)
		{
			char *end = start; while (*end != ',' && *end && *end != ' ') ++end;
			G->decompiler_settings.ZRepair_Dependencies1.push_back(string(start, end));
			start = end; if (*start == ',') ++start;
		}
	}
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_Dependencies2", 0, setting, MAX_PATH))
	{
		char buf[MAX_PATH];
		wcstombs(buf, setting, MAX_PATH);
		char *start = buf; while (isspace(*start)) ++start;
		while (*start)
		{
			char *end = start; while (*end != ',' && *end && *end != ' ') ++end;
			G->decompiler_settings.ZRepair_Dependencies2.push_back(string(start, end));
			start = end; if (*start == ',') ++start;
		}
	}
	if (GetIniStringAndLog(L"Rendering", L"fix_InvTransform", 0, setting, MAX_PATH))
	{
		char buf[MAX_PATH];
		wcstombs(buf, setting, MAX_PATH);
		char *start = buf; while (isspace(*start)) ++start;
		while (*start)
		{
			char *end = start; while (*end != ',' && *end && *end != ' ') ++end;
			G->decompiler_settings.InvTransforms.push_back(string(start, end));
			start = end; if (*start == ',') ++start;
		}
	}
	if (GetIniStringAndLog(L"Rendering", L"fix_ZRepair_DepthTextureHash", 0, setting, MAX_PATH))
	{
		uint32_t hash;
		swscanf_s(setting, L"%08lx", &hash);
		G->ZBufferHashToInject = hash;
		G->decompiler_settings.ZRepair_DepthBuffer = !!G->ZBufferHashToInject;
	}
	if (GetIniStringAndLog(L"Rendering", L"fix_BackProjectionTransform1", 0, setting, MAX_PATH))
		G->decompiler_settings.BackProject_Vector1 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_BackProjectionTransform2", 0, setting, MAX_PATH))
		G->decompiler_settings.BackProject_Vector2 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ObjectPosition1", 0, setting, MAX_PATH))
		G->decompiler_settings.ObjectPos_ID1 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ObjectPosition2", 0, setting, MAX_PATH))
		G->decompiler_settings.ObjectPos_ID2 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ObjectPosition1Multiplier", 0, setting, MAX_PATH))
		G->decompiler_settings.ObjectPos_MUL1 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_ObjectPosition2Multiplier", 0, setting, MAX_PATH))
		G->decompiler_settings.ObjectPos_MUL2 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_MatrixOperand1", 0, setting, MAX_PATH))
		G->decompiler_settings.MatrixPos_ID1 = readStringParameter(setting);
	if (GetIniStringAndLog(L"Rendering", L"fix_MatrixOperand1Multiplier", 0, setting, MAX_PATH))
		G->decompiler_settings.MatrixPos_MUL1 = readStringParameter(setting);

	if (GetIniString(L"System", L"additional_foreground_window", nullptr, setting, MAX_PATH))
		G->additionalForegroundWindowTitle = setting;

	// [Hunting]
	ParseHuntingSection();
	ShaderRecords::capture = GetIniBool(L"Hunting", L"capture_shader_fingerprints", false, nullptr);

	ParseDesktopSection();

	// Must be done prior to parsing any command list sections, as every
	// section registered in this set will be a candidate for optimisation:
	registered_command_lists.clear();
	G->implicit_post_checktextureoverride_used = false;

	// Splitting the enumeration of these sections out from parsing them as
	// they can be referenced from other command list sections, keys and
	// presets (via the run command), including sections of the same type.
	// Most of the other sections don't need this so long as we parse them
	// in an appropriate order so that sections that can be referred to are
	// parsed before sections that can refer to them (e.g. Resource
	// sections are parsed before all command list sections for this
	// reason), but these are special since they can both refer to other
	// sections and be referred to by other sections, and we don't want the
	// parse order to determine if the reference will work or not.
	EnumerateCustomShaderSections();
	EnumerateExplicitCommandListSections();
	// Splitting enumeration of presets out, because [Constants] could
	// theoretically use a preset (however unlikely), but needs to be
	// parsed before presets to allocate any global variables that
	// [Preset]s may refer to:
	EnumeratePresetOverrideSections();

	// This is the only command list we permit to allocate global variables,
	// so we parse it before all other command lists, key bindings and
	// presets that may use those variables.
	ParseConstantsSection();
	wchar_t spike_mod_variable[MAX_PATH];
	GetIniString(L"Logging", L"spike_log_mod_state", L"", spike_mod_variable, ARRAYSIZE(spike_mod_variable));
	Profiling::Spike::configure_mod_state(spike_mod_variable);

	// Must be done before any command lists that may refer to them:
	ParseFilterSections();
	if (G->hunting != HUNTING_MODE_DISABLED)
		G->track_texture_subresources = true;
	ParseResourceSections(included_files, audio_settings);

	ResetMaterials(ini_sections[L"TexturePolicy"].kv_map);
	for (auto it = ini_sections.lower_bound(L"TextureLayout"), end = prefix_upper_bound(ini_sections, L"TextureLayout"); it != end; ++it) {
		IniSectionScope scope(it->first);
		if (!ParseTextureLayout(it->first))
			IniWarningW(L"Invalid texture layout\n - [%ls]\n", it->first.c_str());
	}
	for (auto it = ini_sections.lower_bound(L"EmissionSource"), end = prefix_upper_bound(ini_sections, L"EmissionSource"); it != end; ++it) {
		IniSectionScope scope(it->first);
		if (!ParseEmissionSource(it->first))
			IniWarningW(L"Invalid emission source\n - [%ls]\n", it->first.c_str());
	}
	for (auto it = ini_sections.lower_bound(L"Material"), end = prefix_upper_bound(ini_sections, L"Material"); it != end; ++it) {
		IniSectionScope scope(it->first);
		if (!ParseMaterial(it->first))
			IniWarningW(L"Invalid material definition\n - [%ls]\n", it->first.c_str());
	}

	// Second pass for the Constants command list:
	G->constants_command_list.clear();
	G->post_constants_command_list.clear();
	ParseCommandList(L"Constants", &G->constants_command_list, &G->post_constants_command_list, NULL);

	// Must be done after [Constants] has allocated global variables:
	RegisterPresetKeyBindings();
	ParsePresetOverrideSections();

	// Used to have to do CustomShaders before other command lists in case
	// any failed and had their sections erased, but no longer matters.
	ParseCustomShaderSections(parallel_shaders);
	ParseExplicitCommandListSections();
	for (auto it = ini_sections.lower_bound(L"WebUI"), end = prefix_upper_bound(ini_sections, L"WebUI"); it != end; ++it) {
		IniSectionScope scope(*it);
		WebUI::ParsePanel(it->first, it->second, ini_section_path(it->second));
	}

	ParseShaderOverrideSections();
	std::vector<ShaderFingerprint::Selector> fingerprints;
	const auto shader_regex_settings = ParseShaderRegexSections(unified_shader, candidate_policy, fingerprints);
	ParseFingerprintSections(std::move(fingerprints));
	ParseTextureOverrideSections();

	LogInfo("[Present]\n");
	G->present_command_list.clear();
	G->post_present_command_list.clear();
	ParseCommandList(L"Present", &G->present_command_list, &G->post_present_command_list, NULL);

	LogInfo("[ClearRenderTargetView]\n");
	G->clear_rtv_command_list.clear();
	G->post_clear_rtv_command_list.clear();
	ParseCommandList(L"ClearRenderTargetView", &G->clear_rtv_command_list, &G->post_clear_rtv_command_list, NULL);

	LogInfo("[ClearDepthStencilView]\n");
	G->clear_dsv_command_list.clear();
	G->post_clear_dsv_command_list.clear();
	ParseCommandList(L"ClearDepthStencilView", &G->clear_dsv_command_list, &G->post_clear_dsv_command_list, NULL);

	LogInfo("[ClearUnorderedAccessViewUint]\n");
	G->clear_uav_uint_command_list.clear();
	G->post_clear_uav_uint_command_list.clear();
	ParseCommandList(L"ClearUnorderedAccessViewUint", &G->clear_uav_uint_command_list, &G->post_clear_uav_uint_command_list, NULL);

	LogInfo("[ClearUnorderedAccessViewFloat]\n");
	G->clear_uav_float_command_list.clear();
	G->post_clear_uav_float_command_list.clear();
	ParseCommandList(L"ClearUnorderedAccessViewFloat", &G->clear_uav_float_command_list, &G->post_clear_uav_float_command_list, NULL);

	// Materials allocate their private IniParams after the last command list.
	RegisterMaterialEffects(&shader_regex_hash);
	if (ShaderRecords::fixes)
		shader_regex_dxil_groups = true;
	index_shader_regex_groups(shader_regex_settings);
	DxilCompilePatchRules();
	LogInfo("ShaderRegex hash: %08x\n", shader_regex_hash);

	// Every command list is parsed now, so bind flags can be resolved
	// through chains of custom resource references:
	PropagateDeferredBindFlags();
	WebUI::FinishConfig();
	if (G->lod_program)
		G->lod_program->compile_textures();
	BuildTextureOverrideDrawMaps();

	LogInfo("\n");

	if (G->hide_cursor || G->SCREEN_UPSCALING)
		InstallMouseHooks(G->hide_cursor);

	SnapshotShaderFixes();
	StartResourceFilePrefetch(migoto_directory(), GetIniBool(L"Rendering", L"prefetch_resource_opens", true, NULL));

	setlocale(LC_CTYPE, G->gDefaultLocale.c_str());

	dx12_patch_queue_limit = shader_regex_dxil_groups ? G->shader_precompile_limit : 0;
	dx12_access_stages.store(G->pending_dxil_access_stages);
	DesktopChannelEndConfigLoad(loaded_ini_files_count);
	emit_ini_warning_tone();
}

static void ResetUnknownSettingsCache()
{
	unknown_variables.clear();
	G->last_unknown_settings_hash = G->current_unknown_settings_hash;
	G->current_unknown_settings_hash = 0;
}

void RegisterUnknownSetting(const wchar_t* name, const float value)
{
	unknown_variables[name] = value;
}

uint32_t HashUnknownSettings()
{
	uint32_t hash = 0;

	for (const auto& entry : unknown_variables)
	{
		hash = crc32c_hw(hash, entry.first.data(), entry.first.size() * sizeof(wchar_t));
		hash = crc32c_hw(hash, &entry.second, sizeof(entry.second));
	}

	return hash;
}

// Report unknown persistent variables found during the most recent config load.
static void ShowUnknownSettingsNotification()
{
	if (unknown_variables.empty())
		return;

	const auto it = unknown_variables.begin();

	const wchar_t* cleanup_message = G->clear_unknown_settings
		? L" Unknown settings clean-up will remove them from d3dx_user.ini on next config reload\n"
		L" To disable unknown settings clean-up, set \"clear_unknown_settings = 0\" inside d3dx.ini and restart the game\n"
		: L" Unknown settings clean-up is disabled, so they will stay in d3dx_user.ini\n"
		L" To enable unknown settings clean-up, set \"clear_unknown_settings = 1\" inside d3dx.ini and restart the game\n";

	LogOverlayW(LOG_WARNING,
		L"NOTICE: Detected %d unknown user settings in d3dx_user.ini\n"
		L" This is normal if you removed/changed any mods\n"
		L"%ls"
		L" Press %ls to reload the config now, or %ls to reset all settings to default\n"
		L" The first unrecognised entry was: \"%ls = %f\"\n",
		unknown_variables.size(),
		cleanup_message,
		user_friendly_ini_key_binding(L"Hunting", L"reload_config").c_str(),
		user_friendly_ini_key_binding(L"Hunting", L"wipe_user_config").c_str(),
		it->first.c_str(),
		it->second);

	for (auto& entry : unknown_variables)
		LogWarningW(L"Unrecognised persistent variable: %ls = %f\n", entry.first.c_str(), entry.second);
}

// Key a persistent variable is written under in d3dx_user.ini, as selected by
// the persistent_variable_key setting. Loading accepts both keys regardless.
const wstring& persistent_variable_save_name(const CommandListVariable* var)
{
	if (G->persistent_variable_key == PersistentVariableKey::PATH && !var->persist_path_name.empty())
		return var->persist_path_name;
	return var->name;
}

// d3dx_user.ini is written by the periodic autosave on a short lived thread,
// so that creating the file (security attributes, antivirus) does not land
// in a frame, and synchronously around config reloads. Every writer takes a
// ticket on the thread that decided the file's content and, under the lock,
// writes only while no later ticket has been written, so a background save
// that started earlier can never overwrite a newer synchronous one. The lock
// is held for the whole write, so a synchronous writer also waits for a
// background write in progress, and a config reload that follows reads a
// complete file. A ticket counts as written only once its file is complete:
// a failed write leaves the earlier ticket in place, so that the next
// synchronous save does not skip it, and sets the retry flag for the
// autosave. The file is written to a temporary and renamed over the old one,
// so that a process exit in the middle of a save leaves the previous
// settings intact:
static std::mutex user_config_write_lock;
static std::atomic<unsigned> user_config_tickets{0};
static unsigned user_config_written_ticket = 0; // Guarded by user_config_write_lock
static std::atomic<bool> user_config_save_failed{false};

static std::wstring UserConfigTempPath()
{
	return G->user_config + L".tmp";
}

static void FormatPersistentSetting(std::string *text, const wstring &name, float value)
{
	char fval[64];
	int len;

	len = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), (int)name.size(), NULL, 0, NULL, NULL);
	if (len > 0) {
		size_t start = text->size();
		text->resize(start + len);
		WideCharToMultiByte(CP_UTF8, 0, name.c_str(), (int)name.size(), &(*text)[start], len, NULL, NULL);
	}

	_snprintf_s(fval, sizeof(fval), _TRUNCATE, " = %.9g\n", value);
	*text += fval;
}

static std::string FormatPersistentSettings()
{
	std::string text =
		"; AUTOMATICALLY GENERATED FILE - DO NOT EDIT\n"
		";\n"
		"; 3DMigoto will overwrite this file whenever any persistent settings are\n"
		"; altered by hot key or command list. Tag global variables with the \"persist\"\n"
		"; keyword to save them in this file. Use the post keyword in the [Constants]\n"
		"; command list if you need to do any intialisation after this file is loaded.\n"
		";\n"
		"[Constants]\n";

	for (auto global : persistent_variables)
		FormatPersistentSetting(&text, persistent_variable_save_name(global), DesktopPersistentValue(global));

	return text;
}

static std::string FormatUnknownPersistentSettings()
{
	std::string text;

	for (auto& entry : unknown_variables)
		FormatPersistentSetting(&text, entry.first, entry.second);

	return text;
}

static bool WriteTextFile(const wchar_t *path, const std::string &text)
{
	FILE* f;
	bool ok;

	wfopen_ensuring_access(&f, path, L"w");
	if (!f)
		return false;

	ok = fwrite(text.data(), 1, text.size(), f) == text.size();
	return fclose(f) == 0 && ok;
}

// Caller holds user_config_write_lock:
static bool ReplaceUserConfigLocked(const std::string &text)
{
	std::wstring tmp = UserConfigTempPath();

	if (WriteTextFile(tmp.c_str(), text)
	 && MoveFileEx(tmp.c_str(), G->user_config.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		return true;

	LogWarning("Unable to save settings in %S\n", G->user_config.c_str());
	DeleteFile(tmp.c_str());
	return false;
}

static void WriteUserConfigWithTicket(const std::string &text, unsigned ticket)
{
	std::lock_guard<std::mutex> guard(user_config_write_lock);

	if ((int)(ticket - user_config_written_ticket) <= 0) {
		LogInfo("Skipping superseded save of user settings\n");
		return;
	}

	LogInfo("Saving user settings to %S\n", G->user_config.c_str());
	if (ReplaceUserConfigLocked(text))
		user_config_written_ticket = ticket;
	else
		user_config_save_failed = true;
}

static bool SavePersistentSettings(bool force = false)
{
	G->gSettingsSaveTime = G->gTime.load(std::memory_order_relaxed);

	std::lock_guard<std::mutex> guard(user_config_write_lock);

	// Also written while the latest background save has not landed yet or
	// has failed, so that a config reload that follows reads the current
	// values:
	if (!force && !G->user_config_dirty && user_config_written_ticket == user_config_tickets)
		return true;

	unsigned ticket = ++user_config_tickets;

	LogInfo("Saving user settings to %S\n", G->user_config.c_str());
	if (!ReplaceUserConfigLocked(FormatPersistentSettings() + FormatUnknownPersistentSettings())) {
		user_config_save_failed = true;
		return false;
	}

	user_config_written_ticket = ticket;
	user_config_save_failed = false;
	G->user_config_dirty = false;
	return true;
}

struct UserConfigSave {
	std::string text;
	unsigned ticket;
	HMODULE module;
};

static DWORD WINAPI UserConfigSaveThread(void *param)
{
	UserConfigSave *save = (UserConfigSave*)param;
	HMODULE module = save->module;

	WriteUserConfigWithTicket(save->text, save->ticket);
	delete save;

	// Releases the reference that kept this DLL mapped while the thread
	// was running its code, without returning into it:
	FreeLibraryAndExitThread(module, 0);
}

// The periodic autosave: the file is formatted on the calling thread, where
// the variables are consistent, and written on a thread of its own:
void SavePersistentSettingsInBackground()
{
	G->gSettingsSaveTime = G->gTime.load(std::memory_order_relaxed);

	bool retry = user_config_save_failed.exchange(false);
	if (!G->user_config_dirty && !retry)
		return;

	UserConfigSave *save = new UserConfigSave{ FormatPersistentSettings() + FormatUnknownPersistentSettings(), ++user_config_tickets, NULL };
	G->user_config_dirty = false;

	// The thread owns a reference to this DLL, taken before it starts, so
	// that a dynamic unload cannot unmap the code it runs:
	HANDLE thread = NULL;
	if (GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&UserConfigSaveThread, &save->module))
		thread = CreateThread(NULL, 0, UserConfigSaveThread, save, 0, NULL);
	if (thread) {
		CloseHandle(thread);
		return;
	}

	if (save->module)
		FreeLibrary(save->module);
	WriteUserConfigWithTicket(save->text, save->ticket);
	delete save;
}

// Called when the DLL is unloaded. No save thread can be running on a dynamic
// unload, since each holds a reference to the DLL. On process exit they have
// been terminated already, possibly in the middle of a write: d3dx_user.ini
// itself is intact, since it is only ever replaced by a complete file, and
// the temporary file such a save left behind is removed where possible (the
// next save overwrites it otherwise):
void CleanUpPersistentSettingsSaves()
{
	if (!G->user_config.empty())
		DeleteFile(UserConfigTempPath().c_str());
}

// Handle unknown persistent variables discovered by LoadConfigFile().
//
// If clear_unknown_settings is disabled, unknown variables are always appended
// to d3dx_user.ini so they are permanently preserved across config reloads.
//
// If clear_unknown_settings is enabled, unknown variables are given one reload
// grace period: they are appended to d3dx_user.ini when first encountered, so
// they can become recognised after the next reload. If they are still unknown
// on that next reload, they are considered stale and are removed instead.
static void HandleUnknownPersistentSettings()
{
	if (unknown_variables.empty())
		return;

	if (!G->clear_unknown_settings)
	{
		// Cleanup is disabled: keep unknown settings permanently.

		// Write d3dx_user.ini only if unknown settings changed since last config reload.
		if (G->current_unknown_settings_hash != G->last_unknown_settings_hash)
			SavePersistentSettings(true);
		ShowUnknownSettingsNotification();
		return;
	}

	// If the unknown settings have remained unchanged across a reload,
	// consider them stale and remove them.
	if (G->current_unknown_settings_hash == G->last_unknown_settings_hash)
	{
		auto previous_unknown = std::move(unknown_variables);
		unknown_variables.clear();
		if (SavePersistentSettings(true))
			LogOverlayW(LOG_WARNING, L"> Cleared %zu unknown user settings from d3dx_user.ini\n", previous_unknown.size());
		else
			unknown_variables = std::move(previous_unknown);
	}
	else
	{
		// First time we've seen these unknown settings: do nothing.
		// Before config reload we've already saved them to d3dx_user.ini.
		// This way they get a chance to become recognised again.
	}

	ShowUnknownSettingsNotification();
}

// Delete the entire persistent user config, including any unknown variables
// retained from previous config loads.
static bool WipeUserConfig()
{
	G->gWipeUserConfig = false;

	std::lock_guard<std::mutex> guard(user_config_write_lock);
	if (!DeleteFileW(G->user_config.c_str())) {
		const DWORD error = GetLastError();
		if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
			LogOverlayW(LOG_WARNING, L"> Config reload canceled: could not delete persistent settings\n");
			return false;
		}
	}
	user_config_written_ticket = ++user_config_tickets;
	user_config_save_failed = false;
	G->user_config_dirty = false;

	unknown_variables.clear();
	G->current_unknown_settings_hash = 0;
	G->last_unknown_settings_hash = 0;

	LogOverlayW(LOG_INFO, L"> Wiped user config file d3dx_user.ini\n");
	return true;
}

static void MarkAllShadersDeferredUnprocessed(HackerDevice *device)
{
	ShaderReloadMap::iterator i;

	drop_stale_shader_regex_results();

	for (i = G->mReloadedShaders.begin(); i != G->mReloadedShaders.end(); i++) {
		// Whenever we reload the config we clear the processed flag on
		// all auto patched shaders to ensure that they will be
		// re-patched using the current patterns in the d3dx.ini. This
		// is separate from the deferred_replacement_candidate flag,
		// which will be set in the shader reload routine for any
		// shaders that have been removed from disk, and removed from
		// any that are loaded from disk:
		auto &shader = i->second;
		if (shader.replacement_from_fingerprint || (shader.replacement_from_regex &&
				shader.replacement_regex_hash != shader_regex_hash))
			RestoreDeferredShader(shader);
		if (shader.deferred_replacement_processed && shader.deferred_replacement_candidate && !G->EXPORT_FIXED)
			prewarm_shader_regex(device->GetPassThroughOrigDevice1(), shader.hash, shader.shaderType.c_str(), shader.byteCode, shader.linkage);
		shader.deferred_replacement_processed = false;
	}

	// Contexts only look for unprocessed shaders when they are bound, so
	// make them recheck the shaders that are still bound from before:
	G->deferred_shader_generation++;
}

bool ReloadConfig(HackerDevice *device)
{
	auto start = std::chrono::high_resolution_clock::now();
	Profiling::Spike::Scope spike(Profiling::Spike::CONFIG_RELOAD, L"ReloadConfig");
	RenderTrace::Span reload("Config.Reload");

	HackerContext *mHackerContext = device->GetHackerContext();

	{
		// Serialize config reload against other threads that may access the global
		// configuration state. ReloadConfig() replaces/clears many global structures,
		// so they must not be observed in a partially reloaded state.
		CriticalSectionGuard(&G->mCriticalSection);
		ShaderRegexConfigUpdate shader_regex_config_update;

		// Clears any notices currently displayed on the overlay. This ensures
		// that any notices that haven't timed out yet (e.g. from a previous
		// failed reload attempt) are removed so that the only messages
		// displayed will be relevant to the current reload attempt.
		//
		// The shader reload is separate and will also attempt to clear old
		// notices - ClearNotices() itself will ensure that only the first one
		// of these actually takes effect in the current frame.
		ClearNotices();

		G->gReloadConfigPending = false;
		if (G->gWipeUserConfig && !WipeUserConfig())
			return false;
		if (!SavePersistentSettings()) {
			LogOverlayW(LOG_WARNING, L"> Could not save persistent settings, reloading with the unsaved values\n");
			unsaved_user_config = FormatPersistentSettings() + FormatUnknownPersistentSettings();
		}

		// Clear the key bindings. There may be other things that need to be
		// cleared as well, but for the sake of clarity I'd rather clear as
		// many as possible inside LoadConfigFile() where they are set.
		ClearKeyBindings();

		LogWarningW(
			L"\n\n"
			L"------------------------------------------------------------------------------------------------------\n"
			L" Reloading " INI_FILENAME L"...\n"
			L"------------------------------------------------------------------------------------------------------\n"
		);

		G->iniParamsReserved = 0;

		// Clear active command lists set, as the pointers in this set will
		// become invalid as the config is reloaded:
		clear_command_list_profiling();

		// Reset the counters on the global parameter save area:
		OverrideSave.Reset(device);

		// Reset unknown variables map, so LoadConfigFile() could detect them from scratch.
		ResetUnknownSettingsCache();

		// Parse d3dx.ini and all includes.
		const auto previous_cache_flags = G->cache_resource_data;
		reload.id = shader_regex_hash;
		LoadConfigFile(true);
		reload.value = shader_regex_hash;
		unsaved_user_config.reset();
		if (previous_cache_flags != G->cache_resource_data) {
			CriticalSectionGuard(&G->mResourcesLock);
			for (auto &entry : G->mResources) {
				auto &info = entry.second;
				if (info.type == D3D11_RESOURCE_DIMENSION_BUFFER &&
						bool(info.buffer_desc.BindFlags & (UINT)previous_cache_flags) !=
						bool(info.buffer_desc.BindFlags & (UINT)G->cache_resource_data))
					info.ClearDataCache();
			}
		}

		G->current_unknown_settings_hash = HashUnknownSettings();

		setlocale(LC_CTYPE, "en_US.UTF-8");

		optimise_command_lists(device);

		MarkAllShadersDeferredUnprocessed(device);
	}

	// Execute the [Constants] command list in the immediate context to
	// initialise iniParams and perform any other custom initialisation the
	// user may have defined:
	if (mHackerContext) {
		if (G->iniParams.size() != G->iniParamsReserved) {
			LogInfo("  Resizing IniParams from %Ii to %d\n", G->iniParams.size(), G->iniParamsReserved);
			device->CreateIniParamResources();
			mHackerContext->Bind3DMigotoResources();
		}

		mHackerContext->InitIniParams();
	} else {
		// We used to use GetImmediateContext here, which would ensure
		// that the HackerContext had been created if it didn't exist
		// for some reason, but that doesn't work in the case of
		// hooking. I'm not positive we actually needed that (and if we
		// did the [Present] command list would also be broken), so
		// rather than continue to use it, issue a warning if the
		// HackerContext doesn't exist.
		LogOverlay(LOG_DIRE, "BUG: No HackerContext at ReloadConfig - please report this\n");
	}

	// Handle unknown persistent variables discovered by LoadConfigFile().
	// This is done after [Constants] initialization so that the current reload
	// has fully established which variables are recognised before deciding
	// whether unknown variables should be retained or removed.
	{
		CriticalSectionGuard(&G->mCriticalSection);
		HandleUnknownPersistentSettings();
	}

	setlocale(LC_CTYPE, G->gDefaultLocale.c_str());

	auto stop = std::chrono::high_resolution_clock::now();
	std::chrono::duration<float> duration = stop - start;

	LogOverlayW(LOG_INFO, L"> Reloaded config in %.3fs\n", duration.count());

	DesktopChannelReloaded();
	return true;
}

// D3D12 and native Vulkan can load the deferred includes before the
// rendering host exists. The host runs [Constants] when it is created.
void LoadSkippedIncludes()
{
	CriticalSectionGuard(&G->mCriticalSection);
	ShaderRegexConfigUpdate shader_regex_config_update;

	if (G->gConfigInitialized)
		return;
	G->gConfigInitialized = true;

	ClearKeyBindings();
	G->iniParamsReserved = 0;
	clear_command_list_profiling();
	ResetUnknownSettingsCache();

	LoadConfigFile(true);

	// A temporary D3D11 device may have run only the initial [Constants],
	// before the mod declarations and saved assignments were loaded.
	G->constants_run = false;
	G->current_unknown_settings_hash = HashUnknownSettings();
}
