#define NOMINMAX
#include "Host.h"
#include "Bridge.h"
#include "Content.h"
#include "Input.h"
#include "../cursor.h"
#include "../../log.h"
#include "../../ShaderFingerprint/Fnv.h"

#include <algorithm>
#include <cmath>
#include <dcomp.h>
#include <mutex>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl.h>
#include <WebView2.h>

#pragma comment(lib, "WebView2LoaderStatic.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "version.lib")

namespace WebUI {
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

bool CanDisplay(HWND window)
{
	return GetForegroundWindow() == window && IsWindowVisible(window) && !IsIconic(window);
}

void Placement::restore()
{
	if (file.empty() || x || y)
		return;
	double axes[2];
	if (!GetPrivateProfileStructW(L"PanelPositions.v1", key.c_str(), axes, sizeof(axes), file.c_str()))
		return;
	// An untouched axis follows the authored anchor and offset across resizes.
	for (double value : axes)
		if (value != -1 && !(value >= 0 && value <= 1))
			return;
	if (axes[0] != -1)
		x = axes[0];
	if (axes[1] != -1)
		y = axes[1];
}

void Placement::save() const
{
	if (file.empty())
		return;
	double axes[]{x.value_or(-1), y.value_or(-1)};
	if (!WritePrivateProfileStructW(L"PanelPositions.v1", key.c_str(), axes, sizeof(axes), file.c_str()))
		LogWarningW(L"WebUI: could not save panel position in %ls\n", file.c_str());
}

namespace {
std::mutex worker_lock;
std::shared_ptr<Document> pending;
bool running, shutdown_requested;
DWORD worker_thread;

struct Text {
	LPWSTR value = nullptr;
	~Text() { CoTaskMemFree(value); }
};

struct Profile {
	std::wstring path;
	std::unique_ptr<void, decltype(&CloseHandle)> slot{nullptr, CloseHandle};

	bool acquire()
	{
		Text local;
		std::wstring exe(32768, L'\0');
		auto count = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
		if (!count || count >= exe.size() || FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local.value)))
			return false;
		auto key = std::to_wstring(fnv_64_buf(exe.data(), count * sizeof(wchar_t)));
		for (unsigned i = 0; i < 64; ++i) {
			auto name = key + L"-" + std::to_wstring(i);
			auto handle = CreateMutexW(nullptr, FALSE, (L"Local\\XXMI-WebUI-" + name).c_str());
			auto error = GetLastError();
			slot.reset(handle);
			if (!slot)
				return false;
			if (error != ERROR_ALREADY_EXISTS) {
				path = std::wstring(local.value) + L"\\XXMI\\WebUI\\" + name;
				return true;
			}
		}
		return false;
	}
};

bool pump(DWORD timeout)
{
	MSG message;
	MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
	while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
		if (message.message == WM_QUIT)
			return false;
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	return true;
}

std::wstring script(HMODULE module)
{
	auto resource = FindResourceW(module, L"WEBUI_BRIDGE", RT_RCDATA);
	auto data = resource ? LoadResource(module, resource) : nullptr;
	if (!data)
		return {};
	auto bytes = static_cast<const char *>(LockResource(data));
	auto size = SizeofResource(module, resource);
	std::wstring result(size, L'\0');
	int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, size, result.data(), size);
	result.resize(length);
	return result;
}

class Host : public std::enable_shared_from_this<Host> {
	std::shared_ptr<Document> doc;
	Content content;
	Bridge bridge;
	std::wstring origin, url, bootstrap;
	UINT64 navigation = 0;
	bool suspend_failed = false;
	ComPtr<IDCompositionDevice> device;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual> visual;
	ComPtr<ICoreWebView2Environment3> environment;
	ComPtr<ICoreWebView2CompositionController4> composition;
	ComPtr<ICoreWebView2Controller3> controller;
	ComPtr<ICoreWebView2_22> page;
	RECT bounds{};
	std::optional<POINT> grip;
	bool moved = false;
	POINT position{};
	UINT dpi = 0;

	HRESULT fail(HRESULT hr = E_FAIL)
	{
		doc->failure = FAILED(hr) ? hr : E_FAIL;
		doc->revoked = true;
		return S_OK;
	}

	bool layout(const POINT *origin = nullptr)
	{
		RECT client{};
		if (!CursorBypass_GetClientRect(doc->window, &client) || client.right <= 0 || client.bottom <= 0)
			return false;
		UINT scale = GetDpiForWindow(doc->window);
		if (!scale)
			return false;
		int x = std::min<int>(MulDiv(doc->x, scale, 96), client.right - 1);
		int y = std::min<int>(MulDiv(doc->y, scale, 96), client.bottom - 1);
		int w = std::min<int>(MulDiv(doc->width, scale, 96), client.right - x);
		int h = std::min<int>(MulDiv(doc->height, scale, 96), client.bottom - y);
		if (doc->anchor == Anchor::TopRight || doc->anchor == Anchor::BottomRight)
			x = client.right - x - w;
		if (doc->anchor == Anchor::BottomLeft || doc->anchor == Anchor::BottomRight)
			y = client.bottom - y - h;
		if (doc->anchor == Anchor::Center) {
			x = (client.right - w) / 2;
			y = (client.bottom - h) / 2;
		}
		auto &placement = *doc->placement;
		const int dx = client.right - w, dy = client.bottom - h;
		if (origin) {
			if (dx && origin->x != bounds.left)
				placement.x = std::clamp(double(origin->x) / dx, 0.0, 1.0);
			if (dy && origin->y != bounds.top)
				placement.y = std::clamp(double(origin->y) / dy, 0.0, 1.0);
		}
		if (placement.x)
			x = int(std::round(dx * *placement.x));
		if (placement.y)
			y = int(std::round(dy * *placement.y));
		RECT rect{x, y, x + w, y + h};
		POINT current{};
		if (!ClientToScreen(doc->window, &current))
			return false;
		if (scale == dpi && EqualRect(&rect, &bounds) && current.x == position.x && current.y == position.y) {
			SetBounds(*doc, bounds);
			return true;
		}
		bool resize = scale != dpi || bounds.right - bounds.left != w || bounds.bottom - bounds.top != h;
		if (resize) {
			SetBounds(*doc, {});
			if (FAILED(controller->put_RasterizationScale(double(scale) / 96)) ||
					FAILED(controller->put_Bounds({0, 0, w, h})))
				return false;
		}
		if ((resize || current.x != position.x || current.y != position.y) &&
				FAILED(controller->NotifyParentWindowPositionChanged()))
			return false;
		if (FAILED(visual->SetOffsetX(float(x))) || FAILED(visual->SetOffsetY(float(y))) || FAILED(device->Commit()))
			return false;
		if (origin && (x != bounds.left || y != bounds.top))
			moved = true;
		position = current;
		bounds = rect;
		dpi = scale;
		SetBounds(*doc, bounds);
		return true;
	}

	HRESULT pointer(const Pointer &event)
	{
		POINT local{event.client.x - bounds.left, event.client.y - bounds.top};
		if (grip) {
			if (event.message == WM_MOUSEMOVE || event.message == WM_LBUTTONUP) {
				POINT origin{event.client.x - grip->x, event.client.y - grip->y};
				if (event.movable && !layout(&origin))
					return E_FAIL;
				if (event.message == WM_LBUTTONUP) {
					grip.reset();
					if (std::exchange(moved, false))
						doc->placement->save();
				}
			}
			return S_OK;
		}
		if (event.message == WM_LBUTTONDOWN || event.message == WM_LBUTTONDBLCLK) {
			COREWEBVIEW2_NON_CLIENT_REGION_KIND region;
			auto hr = composition->GetNonClientRegionAtPoint(local, &region);
			if (FAILED(hr))
				return hr;
			if (region == COREWEBVIEW2_NON_CLIENT_REGION_KIND_CAPTION) {
				grip = local;
				return S_OK;
			}
		}
		return composition->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND(event.message),
				COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS(event.keys), UINT(event.delta),
				event.message == WM_MOUSELEAVE ? POINT{} : local);
	}

	HRESULT resource(ICoreWebView2WebResourceRequestedEventArgs *args)
	{
		ComPtr<ICoreWebView2WebResourceRequest> request;
		Text uri, method;
		COREWEBVIEW2_WEB_RESOURCE_CONTEXT context;
		const Asset *asset = nullptr;
		if (!doc->revoked && SUCCEEDED(args->get_Request(&request)) && SUCCEEDED(request->get_Uri(&uri.value)) &&
				SUCCEEDED(request->get_Method(&method.value)) && !wcscmp(method.value, L"GET") &&
				SUCCEEDED(args->get_ResourceContext(&context))) {
			switch (context) {
			case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT:
				if (url == uri.value)
					asset = content.find(origin, uri.value, Kind::Document);
				break;
			case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_STYLESHEET: asset = content.find(origin, uri.value, Kind::Style); break;
			case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE: asset = content.find(origin, uri.value, Kind::Image); break;
			case COREWEBVIEW2_WEB_RESOURCE_CONTEXT_FONT: asset = content.find(origin, uri.value, Kind::Font); break;
			default: break;
			}
		}
		ComPtr<IStream> stream;
		std::wstring headers = L"Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
			L"Content-Security-Policy: default-src 'none'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'; "
			L"script-src 'none'; script-src-attr 'none'; img-src 'self'; style-src 'self'; font-src 'self'; "
			L"connect-src 'none'; worker-src 'none'; object-src 'none'; frame-src 'none'\r\n"
			L"X-DNS-Prefetch-Control: off\r\nContent-Type: ";
		if (asset) {
			stream.Attach(SHCreateMemStream(asset->data.data(), UINT(asset->data.size())));
			headers += asset->mime;
		} else {
			headers += L"text/plain";
		}
		ComPtr<ICoreWebView2WebResourceResponse> response;
		HRESULT hr = environment->CreateWebResourceResponse(stream.Get(), stream ? 200 : 403,
				stream ? L"OK" : L"Forbidden", headers.c_str(), &response);
		if (FAILED(hr) || FAILED(hr = args->put_Response(response.Get())))
			return fail(hr);
		return S_OK;
	}

	HRESULT loaded(ICoreWebView2NavigationCompletedEventArgs *args)
	{
		UINT64 id;
		if (FAILED(args->get_NavigationId(&id)))
			return fail();
		if (id != navigation)
			return S_OK;
		BOOL ok = FALSE;
		Text source;
		if (doc->revoked || FAILED(args->get_IsSuccess(&ok)) || !ok || FAILED(page->get_Source(&source.value)) || url != source.value)
			return fail();
		auto injected = Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
			[weak = weak_from_this()](HRESULT status, LPCWSTR) -> HRESULT {
				if (auto host = weak.lock(); host && !host->doc->revoked) {
					if (FAILED(status) || FAILED(status = host->page->PostWebMessageAsJson(host->bridge.init(*host->doc).c_str())))
						return host->fail(status);
				}
				return S_OK;
			});
		auto hr = page->ExecuteScript(bootstrap.c_str(), injected.Get());
		return FAILED(hr) ? fail(hr) : S_OK;
	}

	HRESULT message(ICoreWebView2WebMessageReceivedEventArgs *args)
	{
		Text source, json;
		if (doc->revoked)
			return S_OK;
		if (FAILED(args->get_Source(&source.value)) || url != source.value || FAILED(args->get_WebMessageAsJson(&json.value))
				|| !bridge.receive(*doc, json.value))
			return fail(E_INVALIDARG);
		if (!doc->ready && bridge.ready) {
			if (!layout() || FAILED(controller->put_IsVisible(TRUE)) || FAILED(device->Commit()))
				return fail();
			doc->ready = true;
		}
		return S_OK;
	}

	bool configure(ICoreWebView2CompositionController *cc)
	{
		ComPtr<ICoreWebView2> core;
		ComPtr<ICoreWebView2Settings> base;
		ComPtr<ICoreWebView2Settings9> settings;
		ComPtr<ICoreWebView2Controller4> drop;
		// IsScriptEnabled(FALSE) also suppresses the injected bridge's message events.
		// Every served document instead forbids page scripts through its response CSP.
		if (!cc || FAILED(cc->QueryInterface(IID_PPV_ARGS(&composition))) ||
				FAILED(composition.As(&controller)) || FAILED(controller->put_IsVisible(FALSE)) ||
				FAILED(controller.As(&drop)) || FAILED(drop->put_AllowExternalDrop(FALSE)) ||
				FAILED(controller->put_DefaultBackgroundColor({0, 0, 0, 0})) ||
				FAILED(controller->put_ShouldDetectMonitorScaleChanges(FALSE)) ||
				FAILED(composition->put_RootVisualTarget(visual.Get())) || !layout() ||
				FAILED(controller->get_CoreWebView2(&core)) || FAILED(core.As(&page)) ||
				FAILED(page->get_Settings(&base)) || FAILED(base.As(&settings)) ||
				FAILED(settings->put_IsNonClientRegionSupportEnabled(TRUE)) ||
				FAILED(settings->put_IsBuiltInErrorPageEnabled(FALSE)) || FAILED(settings->put_IsWebMessageEnabled(TRUE)) ||
				FAILED(settings->put_AreHostObjectsAllowed(FALSE)) || FAILED(settings->put_AreDevToolsEnabled(FALSE)) ||
				FAILED(settings->put_AreDefaultContextMenusEnabled(FALSE)) || FAILED(settings->put_IsStatusBarEnabled(FALSE)) ||
				FAILED(settings->put_AreBrowserAcceleratorKeysEnabled(FALSE)) ||
				FAILED(settings->put_AreDefaultScriptDialogsEnabled(FALSE)) || FAILED(settings->put_IsZoomControlEnabled(FALSE)))
			return false;

		UINT32 browser;
		if (FAILED(page->get_BrowserProcessId(&browser)))
			return false;
		doc->browser = browser;
		EventRegistrationToken token{};
		auto weak = weak_from_this();
		if (FAILED(page->AddWebResourceRequestedFilterWithRequestSourceKinds(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
					COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL)) ||
			FAILED(page->add_WebResourceRequested(Callback<ICoreWebView2WebResourceRequestedEventHandler>(
				[weak](auto *, auto *args) { auto h = weak.lock(); return h ? h->resource(args) : E_ABORT; }).Get(), &token)) ||
			FAILED(page->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
				[weak](auto *, auto *args) {
					auto h = weak.lock();
					Text uri;
					bool allow = h && !h->doc->revoked && !h->navigation && SUCCEEDED(args->get_Uri(&uri.value)) &&
						h->url == uri.value && SUCCEEDED(args->get_NavigationId(&h->navigation));
					return args->put_Cancel(!allow);
				}).Get(), &token)) ||
			FAILED(page->add_FrameNavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
				[](auto *, auto *args) { return args->put_Cancel(TRUE); }).Get(), &token)) ||
			FAILED(page->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
				[](auto *, auto *args) { return args->put_Handled(TRUE); }).Get(), &token)) ||
			FAILED(page->add_PermissionRequested(Callback<ICoreWebView2PermissionRequestedEventHandler>(
				[](auto *, auto *args) { return args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY); }).Get(), &token)) ||
			FAILED(page->add_DownloadStarting(Callback<ICoreWebView2DownloadStartingEventHandler>(
				[](auto *, auto *args) { return args->put_Cancel(TRUE); }).Get(), &token)) ||
			FAILED(page->add_LaunchingExternalUriScheme(Callback<ICoreWebView2LaunchingExternalUriSchemeEventHandler>(
				[](auto *, auto *args) { return args->put_Cancel(TRUE); }).Get(), &token)) ||
			FAILED(page->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
				[weak](auto *, auto *) { auto h = weak.lock(); return h ? h->fail() : S_OK; }).Get(), &token)) ||
			FAILED(page->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
				[weak](auto *, auto *args) { auto h = weak.lock(); return h ? h->message(args) : S_OK; }).Get(), &token)) ||
			FAILED(page->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
				[weak](auto *, auto *args) { auto h = weak.lock(); return h ? h->loaded(args) : S_OK; }).Get(), &token)))
			return false;
		return SUCCEEDED(page->Navigate(url.c_str()));
	}

	HRESULT create_controller()
	{
		auto created = Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
			[weak = weak_from_this()](HRESULT result, ICoreWebView2CompositionController *cc) -> HRESULT {
				auto h = weak.lock();
				if (!h || h->doc->revoked) {
					ComPtr<ICoreWebView2Controller> stale;
					if (cc && SUCCEEDED(cc->QueryInterface(IID_PPV_ARGS(&stale))))
						stale->Close();
					return S_OK;
				}
				if (FAILED(result) || !h->configure(cc))
					return h->fail(result);
				return S_OK;
			});
		auto status = environment->CreateCoreWebView2CompositionController(doc->window, created.Get());
		return FAILED(status) ? fail(status) : S_OK;
	}

	void start(HMODULE module, const std::wstring &profile)
	{
		GUID id{};
		wchar_t text[40];
		if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, 40))
			return (void)fail();
		bridge.token.assign(text + 1, 36);
		std::ranges::transform(bridge.token, bridge.token.begin(), ::towlower);
		origin = L"https://p-" + bridge.token + L".invalid/";
		url = origin + L"index.html";
		bootstrap = script(module);
		if (bootstrap.empty() || !content.load(doc->source, doc->entry))
			return (void)fail(HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
		HRESULT hr;
		if (FAILED(hr = DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&device))) ||
				FAILED(hr = device->CreateTargetForHwnd(doc->window, TRUE, &target)) ||
				FAILED(hr = device->CreateVisual(&visual)) || FAILED(hr = target->SetRoot(visual.Get())))
			return (void)fail(hr);
		if (environment) {
			create_controller();
			return;
		}
		auto ready = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
			[weak = weak_from_this()](HRESULT status, ICoreWebView2Environment *env) -> HRESULT {
				auto h = weak.lock();
				if (!h || h->doc->revoked)
					return S_OK;
				if (FAILED(status) || !env || FAILED(status = env->QueryInterface(IID_PPV_ARGS(&h->environment))))
					return h->fail(status);
				return h->create_controller();
			});
		hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, profile.c_str(), nullptr, ready.Get());
		if (FAILED(hr))
			fail(hr);
	}

	void suspend()
	{
		if (!doc->idle_seconds || FAILED(doc->failure) || FAILED(controller->put_IsVisible(FALSE)))
			return;
		auto done = Callback<ICoreWebView2TrySuspendCompletedHandler>(
			[weak = weak_from_this()](HRESULT status, BOOL suspended) -> HRESULT {
				if (auto h = weak.lock()) {
					h->suspend_failed = FAILED(status) || !suspended;
					h->doc->suspended = !h->suspend_failed;
				}
				return S_OK;
			});
		if (FAILED(page->TrySuspend(done.Get())))
			return;
		auto start = GetTickCount64();
		while (!suspend_failed && SUCCEEDED(doc->failure) && IsWindow(doc->window)) {
			{
				std::lock_guard lock(worker_lock);
				if (pending || shutdown_requested)
					break;
			}
			auto elapsed = GetTickCount64() - start;
			auto limit = doc->idle_seconds * 1000;
			if (elapsed >= limit || (!doc->suspended && elapsed > 2000) ||
					!pump(std::min<DWORD>(DWORD(limit - elapsed), 500)))
				break;
		}
		doc->suspended = false;
	}

public:
	explicit Host(std::shared_ptr<Document> owner) : doc(std::move(owner)) {}

	void run(HMODULE module, const Profile &profile, ComPtr<ICoreWebView2Environment3> &cache)
	{
		environment = std::move(cache);
		doc->thread = GetCurrentThreadId();
		auto start_time = GetTickCount64();
		std::vector<Pointer> pointers;
		if (!doc->revoked) {
			doc->placement->restore();
			start(module, profile.path);
		}
		while (!doc->revoked) {
			if (!pump(20) || !CanDisplay(doc->window))
				doc->revoked = true;
			if (!doc->ready && GetTickCount64() - start_time > 10000)
				fail(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
			if (!doc->ready || doc->revoked)
				continue;
			if (!layout())
				fail(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE));
			TakePointers(*doc, pointers);
			for (auto &event : pointers) {
				if (doc->revoked)
					break;
				auto hr = pointer(event);
				if (FAILED(hr))
					fail(hr);
			}
			Update update;
			while (!doc->revoked && doc->updates.pop(update))
				if (FAILED(page->PostWebMessageAsJson(bridge.encode(update).c_str())))
					fail();
		}
		bool visible = doc->ready.exchange(false);
		Detach(*doc);
		if (moved)
			doc->placement->save();
		if (composition)
			composition->put_RootVisualTarget(nullptr);
		if (target)
			target->SetRoot(nullptr);
		if (device)
			device->Commit();
		target.Reset();
		visual.Reset();
		device.Reset();
		if (visible)
			suspend();
		if (controller)
			controller->Close();
		if (visible && SUCCEEDED(doc->failure))
			cache = environment;
		doc->thread = 0;
	}
};

DWORD WINAPI worker(void *arg)
{
	auto module = static_cast<HMODULE>(arg);
	HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	{
		MSG message;
		PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
		Profile profile;
		ComPtr<ICoreWebView2Environment3> cache;
		bool available = SUCCEEDED(hr) && profile.acquire();
		for (;;) {
			std::shared_ptr<Document> document;
			bool reset;
			{
				std::lock_guard lock(worker_lock);
				if (!pending) {
					worker_thread = 0;
					running = false;
					break;
				}
				worker_thread = GetCurrentThreadId();
				document = std::move(pending);
				reset = std::exchange(shutdown_requested, false);
			}
			if (reset)
				cache.Reset();
			if (available && !document->revoked) {
				std::make_shared<Host>(document)->run(module, profile, cache);
			} else {
				if (!available)
					document->failure = FAILED(hr) ? hr : E_FAIL;
				document->revoked = true;
				Detach(*document);
			}
		}
	}
	if (SUCCEEDED(hr))
		CoUninitialize();
	FreeLibraryAndExitThread(module, 0);
}
}

void Shutdown()
{
	std::lock_guard lock(worker_lock);
	shutdown_requested = true;
	if (worker_thread)
		PostThreadMessageW(worker_thread, WM_NULL, 0, 0);
}

void Start(const std::shared_ptr<Document> &document)
{
	if (!Attach(document)) {
		document->failure = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
		document->revoked = true;
		return;
	}
	std::unique_lock lock(worker_lock);
	auto previous = std::exchange(pending, document);
	if (!running) {
		HMODULE module;
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&worker), &module)) {
			HANDLE thread = CreateThread(nullptr, 0, worker, module, 0, nullptr);
			if (thread) {
				CloseHandle(thread);
				running = true;
			} else {
				document->failure = HRESULT_FROM_WIN32(GetLastError());
				FreeLibrary(module);
			}
		} else {
			document->failure = HRESULT_FROM_WIN32(GetLastError());
		}
	} else if (worker_thread) {
		PostThreadMessageW(worker_thread, WM_NULL, 0, 0);
	}
	if (!running) {
		document->revoked = true;
		pending.reset();
	}
	lock.unlock();
	if (previous)
		Detach(*previous);
	if (document->revoked)
		Detach(*document);
}
}
