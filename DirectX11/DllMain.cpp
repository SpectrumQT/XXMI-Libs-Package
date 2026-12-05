#include "DllMain.h"

#include <locale>
#include <chrono>
#include <thread>
#include <delayimp.h> // Delay-load helpers

#include "util_min.h"
#include "log.h"
#include "IniConfig.h"
#include "Globals.h"
#include "IniHandler.h"
#include "SoundEngine.h"
#include "ReShadeRuntime.hpp"

// The Log file and the Globals are both used globally, and these are the actual
// definitions of the variables.  All other uses will be via the extern in the 
// globals.h and log.h files.

// Globals used to be allocated on the heap, which is pointless given that it
// is global, and fragile given that we now have a second entry point for the
// profile helper that does not use the same init paths as the regular dll.
// Statically allocate it as StaticG and point the old G pointer to it to avoid
// needing to change every reference.
Globals StaticG;
Globals* G = &StaticG;

FILE* LogFile = 0;		// off by default.
bool gLogDebug = false;
LogVerbosity gLogVerbosity = LogVerbosity::INVALID;

// This critical section must be held to avoid race conditions when creating
// any resource. The nvapi functions used to set the resource creation mode
// affect global state, so if multiple threads are creating resources
// simultaneously it is possible for a StereoMode override or stereo/mono copy
// on one thread to affect another. This should be taken before setting the
// surface creation mode and released only after it has been restored. If the
// creation mode is not being set it should still be taken around the actual
// CreateXXX call.
CRITICAL_SECTION resource_creation_mode_lock;

HMODULE migoto_handle = nullptr;

std::filesystem::path gDllPath;
std::filesystem::path gExePath;

IniConfig gConfig;

static bool path_component_equal(const std::filesystem::path& a, const std::filesystem::path& b)
{
	return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

static bool path_equal(const std::filesystem::path& a, const std::filesystem::path& b)
{
	const auto lhs = a.lexically_normal();
	const auto rhs = b.lexically_normal();

	auto i = lhs.begin();
	auto j = rhs.begin();

	for (; i != lhs.end() && j != rhs.end(); ++i, ++j) {
		if (!path_component_equal(*i, *j))
			return false;
	}

	return i == lhs.end() && j == rhs.end();
}

static bool matches_exe_name(
	const std::optional<std::string_view>& setting,
	const std::filesystem::path& exe_basename)
{
	if (!setting || setting->empty())
		return false;

	const auto name = std::filesystem::u8path(
		setting->begin(), setting->end()
	);

	// Settings must contain filenames, not paths.
	if (name.has_root_path() || name.has_parent_path())
		return false;

	return path_component_equal(exe_basename, name);
}

static bool verify_intended_target()
{
	// Allow DLL loading into an executable in the same directory.
	if (path_equal(gDllPath.parent_path(), gExePath.parent_path()))
		return true;

	const auto exe_basename = gExePath.filename();

	// Allow DLL loading when started by the configured loader.
	if (matches_exe_name(gConfig.get("Loader", "loader"), exe_basename))
		return true;

	// Allow DLL loading into the configured target process.
	if (matches_exe_name(gConfig.get("Loader", "target"), exe_basename))
		return true;

	return false;
}

// This function checks if 3DMigoto is running in the intended executable - it
// is similar to verify_intended_target() that we use in DllMain to bail out of
// unwanted executables when using the 3DMigoto loader, and uses the same
// [Loader]target ini setting (because adding a second setting would be
// confusing). But in this case we could be loaded from the game directory so
// we can't simply unload outselves and still need to pass d3d11.dll exported
// functions through to the original. We just will skip wrapping/hooking the
// device/context or intercepting the swap chain.
static bool verify_intended_target_late()
{
	wchar_t exe_path[MAX_PATH];
	wchar_t target[MAX_PATH];
	size_t target_len, exe_len;

	if (!GetIniBool(L"Loader", L"check_target_even_without_loader", false, NULL))
		return true;

	if (GetIniString(L"Loader", L"Target", NULL, target, MAX_PATH) == 0)
		return true;

	if (!GetModuleFileName(NULL, exe_path, MAX_PATH))
		return false;

	// If we are loading into an application with a generic name like
	// "game.exe" we may want to check part of the directory structure as well,
	// so we will do the comparison using the end of the full executable path.
	target_len = wcslen(target);
	exe_len = wcslen(exe_path);
	if (exe_len < target_len)
		return false;

	// Unless we are matching a full path we do expect the match be immediately
	// following a directory separator, even if this was not explicitly stated
	// in the target string:
	if (target[0] != L'\\' && exe_len > target_len && exe_path[exe_len - target_len - 1] != L'\\')
		return false;

	return !_wcsicmp(exe_path + exe_len - target_len, target);
}

void InitializeDLL()
{
	static std::once_flag init_flag;

	std::call_once(init_flag, []()
	{
		InitializeCriticalSectionPretty(&G->mCriticalSection);
		InitializeCriticalSectionPretty(&G->mResourcesLock);
		InitializeCriticalSectionPretty(&resource_creation_mode_lock);
		InitializeCriticalSectionPretty(&G->mShaderBindingsLock);

		const char* default_locale = setlocale(LC_CTYPE, nullptr);
		G->gDefaultLocale = default_locale ? default_locale : "";

		LoadConfigFile();

		G->bIntendedTargetExe = verify_intended_target_late();
		if (!G->bIntendedTargetExe) {
			LogInfo("Executable does not match [Loader]Target setting, disabling core functionality\n");
			return false;
		}

		if (G->gDllInitializationDelay > 0) {
			LogInfo("Delaying DLL initialization by %dms...\n", G->gDllInitializationDelay);
			this_thread::sleep_for(chrono::milliseconds(G->gDllInitializationDelay));
		}

		LogInfo("\n***  D3D11 DLL successfully initialized.  ***\n\n");
	});
}

BOOL WINAPI DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpvReserved)
{
	switch (fdwReason)
	{
		case DLL_PROCESS_ATTACH:
			migoto_handle = hModule;

			gDllPath = get_module_path(hModule);
			gExePath = get_module_path(nullptr);

			if (gDllPath.empty() || gExePath.empty())
				return false;

			if (!gConfig.load(gDllPath.parent_path() / "d3dx.ini"))
				return false;

			InitializeGraphicsHooks();

			if (!verify_intended_target())
				return false;

			InstallGraphicsHooks();

			break;

		case DLL_PROCESS_DETACH:
			// Process termination: Windows will reclaim process resources.
			if (lpvReserved != nullptr)
				break;

			// Silence anything still playing before the process tears down:
			SoundEngine::sound_engine_shutdown();
			UninstallGraphicsHooks();
			break;

		case DLL_THREAD_ATTACH:
			// Do thread-specific initialization.
			break;

		case DLL_THREAD_DETACH:
			// Do thread-specific cleanup.
			break;
	}

	return true;
}

static FARPROC WINAPI DliNotifyHook2(unsigned dliNotify, PDelayLoadInfo pdli)
{
	if (dliNotify == dliNotePreLoadLibrary && _stricmp(pdli->szDll, "D3DCompiler_47.dll") == 0)
	{
		// Prefer loading up-to-date system D3DCompiler DLL over local variants
		// Do not check system path when running in Wine though, since the D3DCompiler DLL there does not support various features
		if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") == nullptr)
		{
			const HMODULE d3dcompiler_47_module = LoadLibraryW((get_system_path() / L"D3DCompiler_47.dll").c_str());
			return reinterpret_cast<FARPROC>(d3dcompiler_47_module);
		}

		if (const HMODULE d3dcompiler_47_module = LoadLibraryW(L"D3DCompiler_47.dll"))
		{
			return reinterpret_cast<FARPROC>(d3dcompiler_47_module);
		}

		// Fall back to older D3DCompiler version
		if (const HMODULE d3dcompiler_43_module = LoadLibraryW(L"D3DCompiler_43.dll"))
		{
			return reinterpret_cast<FARPROC>(d3dcompiler_43_module);
		}
	}

	return nullptr;
}

// See https://learn.microsoft.com/cpp/build/reference/understanding-the-helper-function
extern "C" const PfnDliHook __pfnDliNotifyHook2 = DliNotifyHook2;

// This callback proc allows us to hook into any application we need. It is
// installed from an external program (of matching bit size) with code like:
//
// HMODULE module = LoadLibraryA("d3d11.dll");
// HOOKPROC fn = (HOOKPROC)GetProcAddress(module, "CBTProc");
// HHOOK hook = SetWindowsHookEx(WH_CBT, fn, module, 0);
// ... launch the game ...
// UnhookWindowsHookEx(hook);
//
// If it loads us named d3d11.dll it seems we may actually be able to just work
// with no further heroics (confirmed in Unity games at least), but beware that
// we will be hooked into *every* application, including core OS components,
// which we may want to bail from in DllMain.
//
// This method can even get us into Windows Store apps, if the external program
// installing the hook has the permissions to do so (UIAccess=true, digitally
// signed by a trusted root certificate, run from Program Files), but beware
// that by itself is not enough for us to be functional inside a Windows Store
// app - we don't automatically intercept the real d3d11.dll, and any attempt
// to breach the container (say, by accessing one of our files outside of where
// the container allows) may result in us being mercilessly killed.

// Keep track of whether this process has pinned the DLL.
// 0 = Not checked
// 1 = Successfully pinned
// -1 = Not the target process
static volatile LONG g_module_pin_state = 0;

static void PinDllForTargetProcess()
{
    // Already processed in this process?
    if (InterlockedCompareExchange(&g_module_pin_state, 0, 0) != 0)
        return;

    const auto exe_basename = gExePath.filename();

    // Only pin the DLL in the intended game process.
    if (!matches_exe_name(gConfig.get("Loader", "target"), exe_basename))
    {
        InterlockedCompareExchange(&g_module_pin_state, -1, 0);
        return;
    }

    // Ensure only one thread performs the pin operation.
    if (InterlockedCompareExchange(&g_module_pin_state, 1, 0) != 0)
        return;

    HMODULE pinned_module = nullptr;

    if (!GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_PIN |
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&PinDllForTargetProcess),
        &pinned_module))
    {
        InterlockedExchange(&g_module_pin_state, 0);
    }
}

LRESULT CALLBACK CBTProc(_In_ int nCode, _In_ WPARAM wParam, _In_ LPARAM lParam)
{
	PinDllForTargetProcess();
	return CallNextHookEx(0, nCode, wParam, lParam);
}