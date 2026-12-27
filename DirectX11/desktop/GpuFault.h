#pragma once

#include <windows.h>
#include <string>
#include <vector>

std::wstring DesktopFaultDirectory(std::vector<unsigned char> &diagnostics);

class DesktopGpuFault {
	HANDLE out = INVALID_HANDLE_VALUE;
	size_t remaining = 64 * 1024;
	static thread_local DesktopGpuFault *current;
public:
	explicit DesktopGpuFault(const wchar_t *api);
	~DesktopGpuFault();
	DesktopGpuFault(const DesktopGpuFault &) = delete;
	DesktopGpuFault &operator=(const DesktopGpuFault &) = delete;

	static void Note(const char *line);
};
