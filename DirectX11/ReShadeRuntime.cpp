#include "ReShadeRuntime.hpp"

#include "util.h"
#include "IniConfig.h"

extern HMODULE migoto_handle;

extern std::filesystem::path gDllPath;
extern std::filesystem::path gExePath;

extern IniConfig gConfig;

bool InitializeHooksLog()
{
    const auto log_directory = g_reshade_dll_path.parent_path();
    auto log_path = log_directory / L"com_log.txt";

    std::error_code ec;

    if (reshade::log::open_log_file(log_path, ec))
        return true;

    auto last_error = ec;

    for (int i = 1; i <= 10; ++i)
    {
        std::error_code exists_ec;

        if (!std::filesystem::exists(log_path, exists_ec) || exists_ec)
            break;

        log_path = log_directory / (L"com_log" + std::to_wstring(i) + L".txt");

        if (reshade::log::open_log_file(log_path, ec))
            return true;

        last_error = ec;
    }

    return false;
}

void InitializeGraphicsHooks()
{
    g_module_handle = migoto_handle;

    g_reshade_dll_path = gDllPath;
    g_target_executable_path = gExePath;

    const auto log_level = gConfig.get("Logging", "log_level");

    if (!log_level || iequals(*log_level, "disabled"))
        return;

    if (!InitializeHooksLog())
        return;

    reshade::log::message(reshade::log::level::info,
        "Initializing XXMI DLL loading...\n"
        "  XXMI DLL Path: '%s'\n"
        "  Target Exe Path: '%s'",
        g_reshade_dll_path.u8string().c_str(),
        g_target_executable_path.u8string().c_str()
    );
}

void InstallGraphicsHooks()
{
    reshade::log::message(reshade::log::level::info, "Installing graphics hooks...");

    const std::filesystem::path module_name = g_reshade_dll_path.stem();

    const bool is_d3d = _wcsnicmp(module_name.c_str(), L"d3d", 3) == 0;
    const bool is_dxgi = _wcsicmp(module_name.c_str(), L"dxgi") == 0;
    const bool is_opengl = _wcsicmp(module_name.c_str(), L"opengl32") == 0;
    const bool is_dinput = _wcsnicmp(module_name.c_str(), L"dinput", 6) == 0;
    const bool is_asi = g_reshade_dll_path.extension() == L".asi";

    // UWP apps do not have write access to the application directory, so never default the base path to it for them
    const bool default_base_to_target_executable_path = !is_d3d && !is_dxgi && !is_opengl && !is_dinput && !is_asi && !is_uwp_app();

    g_reshade_base_path = get_base_path(default_base_to_target_executable_path);

    std::filesystem::path export_module_path;
    const auto get_target_path = [](bool any, const wchar_t* dll) { return any ? dll : get_system_path() / dll; };

    reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_dxgi, L"d3d11.dll"));
    //reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_dxgi, L"d3d12.dll"));
    reshade::hooks::register_module(get_target_path(!export_module_path.empty() && is_d3d && !is_dxgi, L"dxgi.dll"));

    reshade::log::message(reshade::log::level::info, "Graphics hooks installation complete");
}

void UninstallGraphicsHooks()
{
    reshade::hooks::uninstall();
    reshade::log::message(reshade::log::level::info, "Graphics hooks uninstallation complete");
}

// Apply all queued hooks.
bool InstallQueuedHooks()
{
    if (!reshade::hook::apply_queued_actions())
    {
        LogInfo("Failed to apply queued hooks\n");
        return false;
    }

    return true;
}