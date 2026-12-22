#include "RasterCapture.h"

#include <deque>
#include <mutex>
#include <unordered_map>
#include <variant>
#include <utility>
#include <span>

#include "../../ThirdPartyLibs/nlohmann/json.hpp"
#include "../ShaderCache.h"
#include "HashDump.h"

namespace Dx12RasterLog {
std::atomic<bool> enabled;

namespace {
using nlohmann::json;
using Entry = std::variant<Section, Batch, Screen>;
std::mutex queue_lock;
std::deque<Entry> entries;
size_t pending_bytes;
uint64_t lost;
bool writing, exhausted;
constexpr size_t queue_limit = 8 << 20;
constexpr size_t file_limit = 128 << 20;

size_t size_of(const Entry &entry)
{
	if (auto *section = std::get_if<Section>(&entry))
		return sizeof(Entry) + section->path.capacity() + section->name.capacity();
	if (std::holds_alternative<Screen>(entry))
		return sizeof(Entry);
	const auto &batch = std::get<Batch>(entry);
	size_t bytes = sizeof(Entry) + batch.draws.capacity() * sizeof(Draw) + batch.builds.capacity() * sizeof(Build);
	for (const auto &draw : batch.draws) {
		for (const auto &texture : draw.textures)
			bytes += texture.name.capacity();
		bytes += draw.candidates.capacity() * sizeof(Candidate) + draw.runs.capacity() * sizeof(draw.runs.front()) +
			draw.materials.capacity() * sizeof(uint32_t) + draw.textures.capacity() * sizeof(Texture) +
			draw.pixel_inputs.capacity() * sizeof(Draw::PixelInput);
	}
	return bytes;
}

// Only the writer accesses the dictionary. A cache eviction never reuses an ID.
struct Trace {
	size_t bytes = 0, dictionary_bytes = 0;
	uint64_t next_id = 0, skipped = 0;
	std::unordered_map<std::string, uint64_t> states;

	uint64_t State(const Draw &draw, std::string &out)
	{
		const auto &pass = draw.pass;
		json state = {{"vs", pass.vs}, {"ps", pass.ps}, {"pipeline", pass.pipeline},
			{"targets", std::span(pass.targets).first(pass.target_count)}, {"depth", pass.depth}, {"viewport", pass.viewport},
			{"start", pass.start}, {"count", pass.count}, {"vertices", draw.vertices}, {"source", draw.source},
			{"runs", draw.runs}, {"run_count", draw.run_count}, {"materials", draw.materials}, {"material_count", draw.material_count},
			{"textures", json::array()}, {"texture_count", draw.texture_count}, {"channel_format", draw.channels},
			{"channel_stride", draw.channel_stride}, {"colors", draw.colors}};
		state["pixel_reads"] = draw.pixel_reads;
		for (const auto &input : draw.pixel_inputs)
			state["pixel_inputs"].push_back({{"slot", input.slot}, {"format", input.format}, {"width", input.width},
				{"height", input.height}, {"hash", input.hash}, {"status", input.status}});
		for (const auto &texture : draw.textures)
			state["textures"].push_back({{"run", texture.run}, {"slot", texture.slot}, {"offset", texture.offset},
				{"hash", texture.hash}, {"generation", texture.generation}, {"serial", texture.serial},
				{"name", texture.name}, {"status", texture.status}});
		for (const auto &candidate : draw.candidates) {
			json match = {{"source", candidate.source}, {"owner", candidate.owner}, {"hash", candidate.hash},
				{"first", candidate.first}, {"count", candidate.count}};
			if (candidate.active)
				match["active"] = *candidate.active;
			state["candidates"].push_back(std::move(match));
		}
		auto key = state.dump(-1, ' ', false, json::error_handler_t::replace);
		if (auto it = states.find(key); it != states.end())
			return it->second;
		if (dictionary_bytes + key.size() > (8 << 20)) {
			states.clear();
			dictionary_bytes = 0;
		}
		dictionary_bytes += key.size();
		states.emplace(std::move(key), ++next_id);
		state["type"] = "state";
		state["id"] = next_id;
		out += state.dump(-1, ' ', false, json::error_handler_t::replace) + '\n';
		return next_id;
	}

	void Append(const Entry &entry, std::string &out)
	{
		if (auto *s = std::get_if<Section>(&entry)) {
			out += json{{"type", "section"}, {"generation", s->generation}, {"source", s->source}, {"owner", s->owner},
				{"hash", s->hash}, {"first", s->first}, {"count", s->count}, {"path", s->path}, {"section", s->name},
				{"pixel_checks", s->pixel_checks}, {"unsupported_pixels", s->unsupported_pixels},
				{"texture_rules", s->texture_rules}, {"pixel_bindings", s->pixel_bindings}}.dump(
					-1, ' ', false, json::error_handler_t::replace) + '\n';
			return;
		}
		const auto &batch = std::get<Batch>(entry);
		const auto previous_id = next_id;
		json result = {{"type", batch.order ? "submission" : "recording"}, {"generation", batch.generation}, {"frame", batch.frame},
			{"order", batch.order}, {"index", batch.index}, {"record", batch.record}, {"mesh_bytes", batch.mesh_bytes},
			{"pose_available", batch.pose_available}};
		for (const auto &build : batch.builds) {
			json row = {{"ordinal", build.ordinal}, {"owner", build.owner}, {"hash", build.hash},
				{"writers", build.writers}, {"sections", build.sections}, {"windows", build.windows},
				{"output_vertices", build.output_vertices}};
			if (build.failure)
				row["failure"] = build.failure;
			if (build.pose_budget)
				row["pose_budget"] = build.pose_budget;
			result["builds"].push_back(std::move(row));
		}
		for (const auto &draw : batch.draws) {
			const auto &binding = draw.binding;
			json row = {{"state", State(draw, out)}, {"ordinal", draw.ordinal}, {"recorded", draw.recorded},
				{"vb", draw.pass.vb}, {"ib", draw.pass.ib}, {"previous", draw.previous}};
			if (draw.retained_view_table)
				row["retained_view_table"] = true;
			if (!draw.prepared) {
				row["outcome"] = batch.order ? "not_prepared" : "unmatched_candidate";
				row["reason"] = draw.fallback;
			} else {
				row["outcome"] = !draw.native ? "unobserved" : *draw.native ? "native" : "private";
				row["bound"] = binding.bound;
				if (binding.reason)
					row["reason"] = binding.reason;
				else if (binding.bound && draw.native.value_or(false))
					row["reason"] = "index_guard";
				else if (!binding.bound)
					row["reason"] = "no_binding";
				if (binding.build_order) {
					row["build"] = binding.build_order;
					row["pose_frame"] = binding.pose_frame;
					row["output_vertices"] = binding.output_vertices;
				}
				if (binding.hidden)
					row["hidden"] = true;
				if (binding.refreshed)
					row["refreshed"] = true;
				if (binding.history)
					row["history"] = true;
			}
			result["draws"].push_back(std::move(row));
		}
		// Reserve the last quarter for new states when a character stays on screen.
		if (bytes >= file_limit * 3 / 4 && previous_id == next_id && batch.frame % 60) {
			++skipped;
			return;
		}
		if (skipped)
			out += json{{"type", "gap"}, {"entries", std::exchange(skipped, 0)}, {"reason", "sampling"}}.dump() + '\n';
		out += result.dump() + '\n';
	}
};

void CALLBACK drain(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	static Trace trace;
	std::unique_lock lock(queue_lock);
	for (;;) {
		if (entries.empty()) {
			writing = false;
			return;
		}
		std::deque<Entry> work;
		work.swap(entries);
		pending_bytes = 0;
		auto dropped = std::exchange(lost, 0);
		lock.unlock();
		std::string out;
		if (!trace.bytes)
			out = json{{"type", "header"}, {"version", 1}}.dump() + '\n';
		static const auto marker = json{{"type", "limit"}}.dump() + '\n';
		bool full = false;
		for (auto &entry : work) {
			const auto before = out.size();
			if (dropped)
				out += json{{"type", "gap"}, {"entries", std::exchange(dropped, 0)}}.dump() + '\n';
			if (!std::holds_alternative<Screen>(entry))
				trace.Append(entry, out);
			if (trace.bytes + out.size() + marker.size() > file_limit) {
				out.resize(before);
				out += marker;
				full = true;
				break;
			}
			std::visit([](auto &value) { Capture::Observe(value); }, entry);
		}
		trace.bytes += out.size();
		if (!out.empty())
			Dx12WriteRayTrace(out, true);
		lock.lock();
		if (full) {
			exhausted = true;
			enabled = false;
			entries.clear();
			pending_bytes = 0;
			writing = false;
			return;
		}
	}
}

void enqueue(Entry entry)
{
	auto bytes = size_of(entry);
	std::lock_guard lock(queue_lock);
	if (!enabled)
		return;
	if (bytes > queue_limit - pending_bytes || (!writing && !ShaderCache::submit_worker(drain))) {
		++lost;
		return;
	}
	writing = true;
	pending_bytes += bytes;
	entries.push_back(std::move(entry));
}
}

void Configure(bool enable)
{
	std::lock_guard lock(queue_lock);
	enabled = enable && !exhausted;
}

void Write(Section section) { enqueue(std::move(section)); }
void Write(Batch batch) { enqueue(std::move(batch)); }
void Write(Screen screen) { enqueue(std::move(screen)); }
}
