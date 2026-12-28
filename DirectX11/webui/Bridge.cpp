#include "../../ThirdPartyLibs/nlohmann/json.hpp"
#include "Bridge.h"
#include "../../util.h"

namespace WebUI {
using nlohmann::json;

static json state(uint32_t id, Value value)
{
	return {{"id", id}, {"rev", value.revision}, {"value", value.number},
		{"valid", value.valid}, {"writable", value.writable}};
}

std::wstring Bridge::init(const Document &doc) const
{
	json controls = json::array(), actions = json::array(), values = json::array();
	for (auto &c : doc.controls) {
		auto &d = c.domain;
		uint32_t id = uint32_t(controls.size());
		controls.push_back({{"id", id}, {"alias", to_utf8(c.alias)}, {"min", d.minimum}, {"step", d.step},
			{"ticks", d.ticks}, {"choices", d.choices}});
		values.push_back(state(id, doc.initial[id]));
	}
	for (auto &a : doc.actions)
		actions.push_back(to_utf8(a));
	return from_utf8(json{{"v", 1}, {"op", "init"}, {"doc", to_utf8(token)}, {"controls", controls},
		{"actions", actions}, {"values", values}}.dump());
}

std::wstring Bridge::encode(const Update &update) const
{
	static const char *names[] = {"patch", "applied", "unchanged", "conflict", "locked", "invalid", "resync"};
	json values = json::array();
	for (auto &[id, value] : update.values)
		values.push_back(state(id, value));
	return from_utf8(json{{"v", 1}, {"op", update.status == Status::Patch ? "patch" : "result"},
		{"doc", to_utf8(token)}, {"seq", update.sequence}, {"status", names[int(update.status)]}, {"values", values}}.dump());
}

bool Bridge::receive(Document &doc, std::wstring_view message)
{
	if (doc.revoked || message.size() > 4096)
		return false;
	auto raw = to_utf8(message);
	if (raw.size() > 4096)
		return false;
	auto data = json::parse(raw, nullptr, false);
	if (!data.is_object() || !data.contains("v") || data["v"] != 1 || !data.contains("doc") ||
			data["doc"] != to_utf8(token) || !data.contains("op"))
		return false;
	auto &op = data["op"];
	if (!ready) {
		ready = op == "ready" && data.size() == 3;
		return ready;
	}
	if (op == "close" && data.size() == 3) {
		doc.revoked = true;
		return true;
	}
	if (op == "sync" && data.size() == 3)
		return doc.requests.push({Operation::Sync});
	auto number = [&](const char *key) {
		auto it = data.find(key);
		return it != data.end() && it->is_number_unsigned() && it->get<uint64_t>() <= UINT32_MAX;
	};
	if (!number("seq") || !number("id") || data["seq"] == 0)
		return false;
	Request request{Operation::Invoke, data["seq"], data["id"]};
	if (op == "commit" && data.size() == 7 && request.id < doc.controls.size() && number("rev")) {
		request.operation = Operation::Commit;
		request.revision = data["rev"];
		auto &domain = doc.controls[request.id].domain;
		auto selection = data.find(domain.step ? "tick" : "choice");
		if (!domain.writable() || selection == data.end() || !selection->is_number_integer() ||
				selection->get<double>() < INT_MIN || selection->get<double>() > INT_MAX)
			return false;
		request.selection = selection->get<int>();
	} else if (op != "invoke" || data.size() != 5 || request.id >= doc.actions.size()) {
		return false;
	}
	return doc.requests.push(request);
}
}
