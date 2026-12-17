#include "HookedDXGI.h"
#include "D3D11Wrapper.h"
#include "util_min.h"
#include "globals.h"
#include "dx12/Bridge.h"
#include "dx12/Dx12Hooks.h"
#include "vk/VkHooks.h"
#include "desktop/Channel.h"
#include "HookSupport.h"
#include "RenderTrace.h"

HINSTANCE migoto_handle;

// ----------------------------------------------------------------------------
// We need access to the LoadLibrary call to fix the problem of nvapi.dll
// bypassing our local patches to the d3d11, when it does GetSystemDirectory to
// get System32, and directly access ..\System32\d3d11.dll
//
// These hooks are installed from DLLMain, where there are a lot of
// restrictions on what can be called. Avoid everything possible. Anything that
// might change the load order of the dlls will make it crash or hang.
//
// Specifically- we cannot legally call LoadLibrary here.
// For libraries we need at DLLMain load time, they need to be linked to the
// d3d11.dll directly using the appropriate .lib file.
// ----------------------------------------------------------------------------

// Use this logging when at DLLMain which is too early to do anything with the file system.
static void LogHooking(const char *fmt, ...)
{
#if _DEBUG
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	OutputDebugStringA(buf);
#else
	(void)fmt;
#endif
}

static FunctionHook d3d11_create_device_hook = { "D3D11CreateDevice", (void**)&_D3D11CreateDevice };
static FunctionHook d3d11_create_device_and_swap_chain_hook = { "D3D11CreateDeviceAndSwapChain", (void**)&_D3D11CreateDeviceAndSwapChain };
static FunctionHook load_library_ex_w_hook = { "LoadLibraryExW", (void**)&fnOrigLoadLibraryExW, (void*)Hooked_LoadLibraryExW };
static FunctionHook create_dxgi_factory_hook = { "CreateDXGIFactory", (void**)&fnOrigCreateDXGIFactory, (void*)Hooked_CreateDXGIFactory };
static FunctionHook create_dxgi_factory1_hook = { "CreateDXGIFactory1", (void**)&fnOrigCreateDXGIFactory1, (void*)Hooked_CreateDXGIFactory1 };
static FunctionHook create_dxgi_factory2_hook = { "CreateDXGIFactory2", (void**)&fnOrigCreateDXGIFactory2, (void*)Hooked_CreateDXGIFactory2 };

static bool hooks_initialized;

struct _UNICODE_STRING;
static LONG (NTAPI *orig_ldr_load_dll)(PCWSTR, ULONG *, const _UNICODE_STRING *, void **);

static LONG NTAPI Hooked_LdrLoadDll(PCWSTR search_path, ULONG *flags, const _UNICODE_STRING *name, void **module)
{
	LONG status = orig_ldr_load_dll(search_path, flags, name, module);
	if (status >= 0) {
		DWORD error = GetLastError();
		Dx12HookExports();
		VkHookExports();
		SetLastError(error);
	}
	return status;
}

static FunctionHook ldr_load_dll_hook = { "LdrLoadDll", (void**)&orig_ldr_load_dll, (void*)Hooked_LdrLoadDll };

static void* find_pinned_export(const wchar_t *module_name, const char *name)
{
	void *address = FindPinnedExport(module_name, name);
	if (!address)
		LogHooking("*** Failed to get address of %S!%s\n", module_name, name);
	return address;
}

static bool create_hook(FunctionHook *hook, void *target)
{
	if (CreateFunctionHook(hook, target))
		return true;
	LogHooking("*** Failed to hook %s\n", hook->name);
	return false;
}

// ----------------------------------------------------------------------------
// Object			OS				DXGI version	Feature level
// IDXGIFactory		Win7			1.0				11.0
// IDXGIFactory1	Win7			1.0				11.0
// IDXGIFactory2	Platform update	1.2				11.1
// IDXGIFactory3	Win8.1			1.3
// IDXGIFactory4					1.4
// IDXGIFactory5					1.5
//
// IDXGIFactory2 is *not* exported until Win8.1 DLLs, and is specifically
// not part of a Win7 platform_update runtime.
//
// kernel32's LoadLibraryExW only jumps to kernelbase's, where LoadLibraryW and
// the callers that import it from the API sets end up too.

static bool InstallDllMainHooks(HINSTANCE our_dll)
{
	void *create_device = NULL, *create_device_and_swap_chain = NULL;
	void *load_library_ex_w, *create_factory, *create_factory1, *create_factory2;
	bool ok = true;

	// Hook d3d11.dll if we are loaded via injection either under a
	// different name, or just not as the primary d3d11.dll. If d3d11.dll
	// isn't loaded yet, D3D11CreateDevice is not hooked.
	if (our_dll != GetModuleHandleA("d3d11.dll")) {
		LogHooking("Hooking d3d11.dll...\n");
		create_device = find_pinned_export(L"d3d11.dll", "D3D11CreateDevice");
		create_device_and_swap_chain = find_pinned_export(L"d3d11.dll", "D3D11CreateDeviceAndSwapChain");
	}
	load_library_ex_w = FindExport(GetModuleHandleW(L"kernelbase.dll"), "LoadLibraryExW");
	if (!load_library_ex_w)
		load_library_ex_w = find_pinned_export(L"kernel32.dll", "LoadLibraryExW");
	create_factory = find_pinned_export(L"dxgi.dll", "CreateDXGIFactory");
	create_factory1 = find_pinned_export(L"dxgi.dll", "CreateDXGIFactory1");
	create_factory2 = find_pinned_export(L"dxgi.dll", "CreateDXGIFactory2");

	// Directly using D3D11CreateDeviceAndSwapChain was giving an
	// unresolved external - looks like the function signature doesn't
	// quite match the prototype in the Win 10 SDK. Whatever - it's
	// compatible, so just use GetProcAddress() rather than fight it.
	d3d11_create_device_hook.replacement = (void*)D3D11CreateDevice;
	d3d11_create_device_and_swap_chain_hook.replacement = (void*)GetProcAddress(our_dll, "D3D11CreateDeviceAndSwapChain");

	// Steam installs its overlay on return from LoadLibraryExW.
	wchar_t overlay_id[2];
	bool steam_overlay = GetEnvironmentVariableW(L"SteamOverlayGameId", overlay_id, ARRAYSIZE(overlay_id))
		|| GetLastError() != ERROR_ENVVAR_NOT_FOUND;
	void *ldr_load_dll = steam_overlay ? nullptr : FindExport(GetModuleHandleW(L"ntdll.dll"), "LdrLoadDll");

	HookLockGuard hook_lock;
	if (create_device) {
		create_hook(&d3d11_create_device_hook, create_device);
		create_hook(&d3d11_create_device_and_swap_chain_hook, create_device_and_swap_chain);
	}
	ok = create_hook(&load_library_ex_w_hook, load_library_ex_w);
	if (ok) {
		bool factory = create_hook(&create_dxgi_factory_hook, create_factory);
		bool factory1 = create_hook(&create_dxgi_factory1_hook, create_factory1);
		// Both exports can lead to one function, which takes only one hook.
		// That hook then sees the calls of both.
		if (factory && !factory1)
			factory1 = ShareFunctionHook(&create_dxgi_factory1_hook, &create_dxgi_factory_hook, create_factory1);
		else if (factory1 && !factory)
			factory = ShareFunctionHook(&create_dxgi_factory_hook, &create_dxgi_factory1_hook, create_factory);
		ok = factory && factory1;
	}
	// We do not care if this fails - this function does not exist on Win7
	if (ok && create_factory2)
		create_hook(&create_dxgi_factory2_hook, create_factory2);

	if (ok && ldr_load_dll)
		create_hook(&ldr_load_dll_hook, ldr_load_dll);

	return ApplyFunctionHooks() && ok;
}


// ----------------------------------------------------------------------------
static void RemoveHooks(bool process_terminating)
{
	if (!hooks_initialized || process_terminating)
		return;
	remove_vtable_hooks();
	RemoveFunctionHooks();
}

// ----------------------------------------------------------------------------

static bool verify_intended_target(HINSTANCE our_dll)
{
	wchar_t our_path[MAX_PATH], exe_path[MAX_PATH];
	wchar_t *our_basename, *exe_basename;
	DWORD filesize, readsize;
	bool rc = false;
	char *buf;
	const char *section;
	char target[MAX_PATH], loader[MAX_PATH];
	wchar_t target_w[MAX_PATH], loader_w[MAX_PATH];
	size_t target_len, exe_len;
	HANDLE f;

	if (!GetModuleFileName(our_dll, our_path, MAX_PATH))
		return false;
	if (!GetModuleFileName(NULL, exe_path, MAX_PATH))
		return false;

	our_basename = wcsrchr(our_path, L'\\');
	exe_basename = wcsrchr(exe_path, L'\\');
	if (!our_basename || !exe_basename)
		return false;

	*(our_basename++) = L'\0';
	*(exe_basename++) = L'\0';

	// If our DLL is located in the same directory as the exe than we are
	// either in the common case where are being loaded out of the game
	// directory, or this is the instance of the DLL loaded into the
	// injector app, and we are okay with being loaded.
	if (!_wcsicmp(our_path, exe_path))
		return true;

	// Allow our DLL to load if it's located in directory somewhere inside exe's directory tree
	// It opens up possibilities for more complex file structure of injector apps
	if (wcswcs(our_path, exe_path)) {
		return true;
	}

	LogHooking("3DMigoto loaded from outside game directory\n"
	           "Exe directory: \"%S\" basename: \"%S\"\n"
	           "Our directory: \"%S\" basename: \"%S\"\n",
		   exe_path, exe_basename, our_path, our_basename);
	 
	// Restore the path separator so we can include game directories in the
	// comparison in the event that the game's executable name is too
	// generic to match by itself:
	*(exe_basename-1) = L'\\';

	// Check if we are being loaded as the profile helper. In this case we
	// are loaded via rundll32, so we are not going to be in the same
	// directory as the exe and the above check will have failed, but we
	// also don't want to blanket pass rundll32 since the injector approach
	// could get us into unrelated rundlls the same as anything else.
	// For this case we will check if the command line contains our profile
	// helper entry point. We won't bother with any further checks if it
	// doesn't match, because the profile helper is the only reason we
	// would ever want to be running inside rundll.
	if (!_wcsicmp(exe_basename, L"rundll32.exe"))
		return !!wcsstr(GetCommandLine(), L",Install3DMigotoDriverProfile ");

	// Otherwise we are being loaded into some random task, and we need to
	// filter ourselves out of any tasks that are not the intended target
	// so that we don't cause any unintended side effects, and so that our
	// DLL doesn't get locked by random tasks making it a pain to update
	// during development, or for an end user to delete.
	//
	// To check if we are the intended task we are going to open the
	// d3dx.ini in the directory where our DLL is located (i.e. the one
	// shipped with the injector), find the [Loader] section and locate
	// the target setting to verify that it matches this executable.
	//
	// We need to be careful not to do anything that could trigger a
	// LoadLibrary since we are still running in DllMain, so rather than
	// use our main config load function we will use a minimal parser here
	// that restricts itself to Kernel32.dll API calls and the statically
	// linked standard library that should be fairly safe, and will be
	// faster than the main parser since we aren't populating our data
	// structures as yet, so we can bail out of unwanted targets sooner.

	wcsncat_s(our_path, MAX_PATH, L"\\d3dx.ini", _TRUNCATE);
	f = CreateFile(our_path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return false;

	filesize = GetFileSize(f, NULL);
	buf = new char[filesize + 1];
	if (!buf)
		goto out_close;

	if (!ReadFile(f, buf, filesize, &readsize, 0) || filesize != readsize)
		goto out_free;

	buf[filesize] = '\0';

	section = find_ini_section_lite(buf, "loader");
	if (!section)
		goto out_free;

	// Allow our DLL to load from any location as long as it's loaded by specified loader exe
	if (find_ini_setting_lite(section, "loader", loader, MAX_PATH)) {
		if (MultiByteToWideChar(CP_UTF8, 0, loader, -1, loader_w, MAX_PATH)) {
			if (!_wcsicmp(exe_basename, loader_w)) {
				rc = true;
				goto out_free;
			}
		}
	}

	if (!find_ini_setting_lite(section, "target", target, MAX_PATH))
		goto out_free;

	// Convert to UTF16 to match the Win32 API in case there are any
	// non-ASCII characters somewhere in the path:
	if (!MultiByteToWideChar(CP_UTF8, 0, target, -1, target_w, MAX_PATH))
		goto out_free;

	// If we are injecting into an application with a generic name like
	// "game.exe" we may want to check part of the directory structure as
	// well, so we will do the comparison using the end of the full
	// executable path.
	target_len = wcslen(target_w);
	exe_len = wcslen(exe_path);
	if (exe_len < target_len)
		goto out_free;

	// Unless we are matching a full path we do expect the match be
	// immediately following a directory separator, even if this was
	// not explicitly stated in the target string:
	if (target_w[0] != L'\\' && exe_len > target_len && exe_path[exe_len - target_len - 1] != L'\\')
		goto out_free;

	rc = !_wcsicmp(exe_path + exe_len - target_len, target_w);

	if (rc) {
		// Bump our refcount so we don't get unloaded if the injector
		// application exits before the game has started initialising DirectX
		HMODULE handle = NULL;
		GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
				(LPCWSTR)verify_intended_target, &handle);
	}

out_free:
	delete [] buf;
out_close:
	CloseHandle(f);
	return rc;
}


// ----------------------------------------------------------------------------
// Now doing hooking for every build, x32 and x64.  Release and Debug.
// Originally created to solve a problem Nvidia introduced by changing the
// dll search path, this is also now used for DXGI Present hooking.
//
// If we return false here, then the game will error out and not run.


DWORD tls_idx = TLS_OUT_OF_INDEXES;

BOOL WINAPI DllMain(
	_In_  HINSTANCE hinstDLL,
	_In_  DWORD fdwReason,
	_In_  LPVOID lpvReserved)
{
	switch (fdwReason)
	{
		case DLL_PROCESS_ATTACH:
			migoto_handle = hinstDLL;

			// If we are loaded via injection we will end up in
			// every newly task in the system. We don't want that,
			// so bail early if this is not the intended target
			if (!verify_intended_target(hinstDLL))
				return false;

			tls_idx = TlsAlloc();
			if (tls_idx == TLS_OUT_OF_INDEXES)
				return false;

			hooks_initialized = true;

			// Removed here as well: a failed attach may be followed
			// by a detach that counts as process termination.
			if (!InstallDllMainHooks(hinstDLL)) {
				RemoveHooks(false);
				hooks_initialized = false;
				return false;
			}

			Dx12HookExports();
			VkHookExports();
			RenderTrace::attach();

			break;

		case DLL_PROCESS_DETACH:
			RenderTrace::detach();
			// At process exit wait hooks remain installed while other DLLs
			// detach, even after the profiler's static storage is destroyed.
			if (lpvReserved)
				Profiling::Spike::threshold = 0;
			dx12_unloading = true;
			DesktopChannelDetach(lpvReserved != NULL);
			RemoveHooks(lpvReserved != NULL);
			if (tls_idx != TLS_OUT_OF_INDEXES) {
				// FIXME: If we are being dynamically unloaded
				// (lpvReserved == NULL), we should delete the
				// TLS structure from all other threads, but we
				// don't have an easy way to get that at the
				// moment. On program termination (lpvReserved
				// != NULL) we are not permitted to do that, so
				// for now just release the TLS structure from
				// the current thread (if allocated) and
				// release the TLS index allocated for the DLL.
				delete TlsGetValue(tls_idx);
				TlsFree(tls_idx);
			}
			DestroyDLL();
			break;

		case DLL_THREAD_ATTACH:
			// Do thread-specific initialization.

			// We could allocate a TLS structure here, but why
			// bother? This isn't called for threads that already
			// exist when we were attached and get_tls() will
			// allocate the structure on demand as needed.

			break;

		case DLL_THREAD_DETACH:
			// Do thread-specific cleanup.
			delete TlsGetValue(tls_idx);
			break;
	}

	return true;
}
