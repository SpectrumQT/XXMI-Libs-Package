#include "../../ThirdPartyLibs/nlohmann/json.hpp"
#include "Commands.h"
#include "Analysis.h"
#include "Channel.h"

#include <algorithm>
#include <charconv>
#include <fstream>

namespace DesktopAnalysis {
thread_local CommandBatch *commands;

bool CommandBatch::reserve(size_t bytes)
{
	if (remaining > bytes && events.size() < 100000) {
		remaining -= bytes;
		return true;
	}
	remaining = 0;
	return false;
}

void CommandBatch::begin()
{
	checkpoint = remaining;
	cursor = depth = 0;
	executions.push_back({++next, uint32_t(events.size())});
}

void CommandBatch::end()
{
	auto &run = executions.back();
	if (run.draws.empty()) {
		for (auto it : pending)
			definitions.erase(it);
		remaining = checkpoint;
		events.resize(run.start);
		executions.pop_back();
	} else {
		if (!remaining && checkpoint)
			Missing("command trace limit reached");
		run.end = uint32_t(events.size());
	}
	pending.clear();
}

void CommandBatch::Link(uint32_t frame, uint32_t draw, bool mod)
{
	if (reserve(128))
		executions.back().draws.push_back({frame, draw, mod});
	else if (checkpoint && executions.back().draws.empty()) {
		Missing("command trace limit reached");
		checkpoint = 0;
	}
}

void CommandBatch::Enter(const std::wstring &line, bool post, const std::wstring *section)
{
	if (!reserve(160))
		return;
	std::wstring name;
	if (section)
		name = section->substr(0, 256);
	else if (line.starts_with(L"[")) {
		auto end = line.find(L"] ");
		if (end != std::wstring::npos)
			name = line.substr(1, (std::min)(end - 1, size_t(256)));
	}
	auto key = std::make_pair(std::move(name), line.substr(0, 1024));
	auto [it, inserted] = definitions.try_emplace(std::move(key), uint32_t(definitions.size() + 1));
	if (inserted && !reserve(80 + 3 * (it->first.first.size() + it->first.second.size()))) {
		definitions.erase(it);
		return;
	}
	if (inserted)
		pending.push_back(it);
	events.push_back({it->second, cursor, depth++, post});
	cursor = uint32_t(events.size()) - executions.back().start;
}

void CommandBatch::Result(const char *result)
{
	if (remaining && cursor)
		events[executions.back().start + cursor - 1].result = result;
}

void CommandBatch::Assign(float value)
{
	if (remaining && cursor) {
		auto &event = events[executions.back().start + cursor - 1];
		event.value = value;
		event.assigned = true;
	}
}

void CommandBatch::Bind(std::string slot, const char *result)
{
	if (remaining && cursor) {
		auto &event = events[executions.back().start + cursor - 1];
		event.slot = std::move(slot);
		event.result = result;
	}
}

void CommandBatch::Outcome(const char *outcome)
{
	executions.back().outcome = outcome;
}

bool CommandBatch::Write(const std::wstring &path) const
{
	using nlohmann::json;
	std::ofstream file((path + L"\\commands.jsonl").c_str(), std::ios::binary);
	size_t budget = 16 << 20;
	auto emit = [&](json &&data) {
		data["version"] = 1;
		auto line = data.dump();
		if (line.size() + 1 > budget)
			return false;
		budget -= line.size() + 1;
		file << line << '\n';
		return file.good();
	};
	for (const auto &[key, id] : definitions)
		if (!emit({{"id", id}, {"section", DesktopUtf8(key.first.c_str())}, {"text", DesktopUtf8(key.second.c_str())}}))
			return false;
	for (const auto &run : executions) {
		for (auto &d : run.draws)
			if (!emit({{"execution", run.id}, {"frame", d.frame}, {"draw", d.number},
					{"mod", d.mod}, {"outcome", run.outcome}, {"count", run.end - run.start}}))
				return false;
		for (uint32_t i = run.start; i < run.end; ++i) {
			const auto &e = events[i];
			json row = {{"definition", e.definition}, {"parent", e.parent}, {"depth", e.depth}, {"post", e.post}};
			if (e.result) row["result"] = e.result;
			if (!e.slot.empty()) row["slot"] = e.slot;
			if (e.assigned) {
				char value[64];
				auto converted = std::to_chars(value, value + sizeof(value), e.value);
				row["value"] = std::string(value, converted.ptr);
			}
			if (!emit(std::move(row)))
				return false;
		}
	}
	file.close();
	return file.good();
}
}
