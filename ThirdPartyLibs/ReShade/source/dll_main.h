#pragma once

#include "dll_log.hpp"

#include <Windows.h>

extern HINSTANCE g_module_handle;
extern std::filesystem::path g_reshade_dll_path;
extern std::filesystem::path g_reshade_base_path;
extern std::filesystem::path g_target_executable_path;

bool is_uwp_app();
bool is_windows7();

std::filesystem::path get_base_path(bool default_to_target_executable_path = false);
std::filesystem::path get_system_path();
std::filesystem::path get_module_path(HMODULE module);