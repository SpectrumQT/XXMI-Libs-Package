#include "../../../ThirdPartyLibs/nlohmann/json.hpp"
#include "../../../DirectX11/Globals.h"
#include "../../../DirectX11/webui/Runtime.h"
#include "../../../DirectX11/webui/Host.h"
#include "../../../DirectX11/webui/Bridge.h"
#include "../../../DirectX11/webui/Content.h"

#ifdef WEBUI_REAL_HOST
#include <dcomp.h>
#include <wrl.h>
#else
void WebUI::Shutdown() {}

bool WebUI::CanDisplay(HWND window)
{
	return IsWindow(window);
}

void WebUI::Start(const std::shared_ptr<Document> &doc)
{
	doc->ready = true;
}
#endif

extern "C" __declspec(dllexport) const char *WebUIProbe(const char *command)
{
	using nlohmann::json;
	static std::string response;
	json result = json::object();
#ifdef WEBUI_REAL_HOST
	static std::shared_ptr<WebUI::Document> last;
	if (auto doc = WebUI::Current())
		last = doc;
	HWND window = GetForegroundWindow();
	result["window"] = reinterpret_cast<uintptr_t>(window);
	if (!strncmp(command, "policy", 6) && !WebUI::panels.empty()) {
		auto &panel = WebUI::panels.front();
		WebUI::Content assets;
		const std::wstring origin = L"https://example.invalid/";
		result["assets"] = assets.load(panel.source, panel.entry) &&
			assets.find(origin, origin + L"theme.css", WebUI::Kind::Style) &&
			!assets.find(origin, L"https://foreign.invalid/theme.css", WebUI::Kind::Style) &&
			!assets.find(origin, origin + L"index.html", WebUI::Kind::Image) &&
			!assets.find(origin, origin + L"other.ini", WebUI::Kind::Style);
		WebUI::Document isolated;
		WebUI::Bridge bridge;
		bridge.token = L"one";
		isolated.actions.emplace_back(L"reset");
		result["messages"] = bridge.receive(isolated, LR"({"v":1,"doc":"one","op":"ready"})") &&
			!bridge.receive(isolated, LR"({"v":1,"doc":"two","op":"close"})") &&
			!bridge.receive(isolated, LR"({"v":1,"doc":"one","op":"invoke","seq":1,"id":-1})") &&
			!bridge.receive(isolated, LR"({"v":1,"doc":"one","op":"invoke","seq":1,"id":1})") &&
			bridge.receive(isolated, LR"({"v":1,"doc":"one","op":"invoke","seq":1,"id":0})");
	}
	if (!strncmp(command, "occupy", 6)) {
		static Microsoft::WRL::ComPtr<IDCompositionDevice> device;
		static Microsoft::WRL::ComPtr<IDCompositionTarget> target;
		result["occupied"] = SUCCEEDED(DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&device))) &&
			SUCCEEDED(device->CreateTargetForHwnd(window, TRUE, &target));
	}
	if (last) {
		result["source"] = to_utf8(last->source);
		result["active"] = bool(WebUI::Current());
		result["captured"] = GetCapture() == window;
		result["ready"] = bool(last->ready);
		result["revoked"] = bool(last->revoked);
		result["failure"] = last->failure.load();
		result["worker"] = last->thread.load();
		result["suspended"] = last->suspended.load();
		result["browser"] = last->browser.load();
		result["generation"] = last->generation;
	}
#else
	if (strncmp(command, "state", 5)) {
		auto doc = WebUI::Current();
		if (!doc)
			return "{}";
		result["document"] = doc->generation;
		auto input = json::parse(command);
		if (input.contains("sync")) {
			result["accepted"] = doc->requests.push({WebUI::Operation::Sync});
		} else if (input.contains("seq")) {
			WebUI::Request request{input.contains("value") ? WebUI::Operation::Commit : WebUI::Operation::Invoke,
				input.at("seq"), input.at("id"), input.value("revision", 0u), input.value("value", 0)};
			result["accepted"] = doc->requests.push(request);
		}
		WebUI::Update update;
		while (doc->updates.pop(update)) {
			static const char *names[] = {"patch", "applied", "unchanged", "conflict", "locked", "invalid", "resync"};
			if (update.status != WebUI::Status::Patch)
				result["results"].push_back({update.sequence, names[int(update.status)]});
		}
		response = result.dump();
		return response.c_str();
	}
#endif
	for (auto &p : WebUI::panels) {
		auto &item = result[to_utf8(p.ini_namespace)];
		item["source"] = to_utf8(p.source);
		item["visible"] = to_utf8(p.visible->name);
		for (auto &b : p.bindings) {
			auto &binding = item["bindings"][to_utf8(b.alias)];
			binding["name"] = to_utf8(b.variable->name);
			binding["value"] = b.variable->fval;
			binding["choices"] = b.domain.choices;
			binding["ticks"] = b.domain.ticks;
			binding["callback"] = b.callback.target != nullptr;
		}
		for (auto &a : p.actions)
			item["actions"].push_back(to_utf8(a.name));
	}
	response = result.dump();
	return response.c_str();
}
