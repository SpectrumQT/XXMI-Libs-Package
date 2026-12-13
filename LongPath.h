#pragma once

#include <windows.h>
#include <string>

static std::wstring strip_long_path_prefix(const std::wstring &path)
{
	if (path.starts_with(L"\\\\?\\UNC\\"))
		return L"\\\\" + path.substr(8);
	if (path.starts_with(L"\\\\?\\"))
		return path.substr(4);
	return path;
}

// The full path with backslashes and no . or .. components, without the \\?\
// form, of any length. The path without that form when it cannot be made.
static std::wstring full_path_name(const std::wstring &path)
{
	std::wstring plain = strip_long_path_prefix(path), full;
	DWORD len, got;

	len = GetFullPathNameW(plain.c_str(), 0, NULL, NULL);
	if (!len)
		return plain;
	full.resize(len);
	got = GetFullPathNameW(plain.c_str(), len, &full[0], NULL);
	if (!got || got >= len)
		return plain;
	full.resize(got);
	return full;
}

// A path of MAX_PATH or more characters only opens in the \\?\ form, which
// takes a full path with backslashes and no . or .. components
static std::wstring long_path_for_open(const std::wstring &path)
{
	std::wstring full;

	if (path.size() < MAX_PATH)
		return path;
	full = full_path_name(path);
	if (full.size() < MAX_PATH)
		return full;
	if (!full.compare(0, 2, L"\\\\"))
		return L"\\\\?\\UNC\\" + full.substr(2);
	return L"\\\\?\\" + full;
}
