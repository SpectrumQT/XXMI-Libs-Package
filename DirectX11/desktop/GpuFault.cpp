#include "GpuFault.h"
#include "../../LongPath.h"

#include <algorithm>
#include <cstdio>

thread_local DesktopGpuFault *DesktopGpuFault::current = nullptr;

DesktopGpuFault::DesktopGpuFault(const wchar_t *api)
{
	if (current)
		return;
	std::vector<unsigned char> frame;
	std::wstring directory = DesktopFaultDirectory(frame);
	if (directory.empty())
		return;

	FILETIME time;
	GetSystemTimePreciseAsFileTime(&time);
	ULARGE_INTEGER ticks{ time.dwLowDateTime, time.dwHighDateTime };
	DWORD pid = GetCurrentProcessId();
	auto path = long_path_for_open(directory + L"desktop_gpu_fault_" + api + L".bin");
	auto staging = path + L"." + std::to_wstring(pid) + L"." + std::to_wstring(ticks.QuadPart) + L".tmp";
	out = CreateFileW(staging.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
			nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (out == INVALID_HANDLE_VALUE)
		return;

	char header[128];
	int length = sprintf_s(header, "XXMI_GPU_FAULT 1 %lu %llu %zu\n", pid, ticks.QuadPart, frame.size());
	DWORD written;
	// Publish before asking for DRED or driver data. Device loss can end the process mid-report.
	if (length <= 0 || !WriteFile(out, header, length, &written, nullptr) || written != (DWORD)length
			|| (!frame.empty() && (!WriteFile(out, frame.data(), (DWORD)frame.size(), &written, nullptr) || written != frame.size()))
			|| !MoveFileExW(staging.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		CloseHandle(out);
		out = INVALID_HANDLE_VALUE;
		DeleteFileW(staging.c_str());
		return;
	}
	current = this;
}

DesktopGpuFault::~DesktopGpuFault()
{
	if (out != INVALID_HANDLE_VALUE) {
		current = nullptr;
		CloseHandle(out);
	}
}

void DesktopGpuFault::Note(const char *line)
{
	if (!current || !current->remaining)
		return;
	size_t count = (std::min)(strlen(line), current->remaining);
	current->remaining -= count;
	DWORD written;
	WriteFile(current->out, line, (DWORD)count, &written, nullptr);
}
