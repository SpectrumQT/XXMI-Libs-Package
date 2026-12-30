#include "ShaderAnalysis.h"
#include "../ShaderRecords.h"
#include "../../ShaderFingerprint/RuleGeneration.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <variant>

namespace DesktopShaders {
namespace {
using namespace DesktopProtocol;
using namespace ShaderFingerprint;
using ShaderRecords::Entry;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t chunk_size = 256 << 10;
constexpr size_t max_upload = 32 << 20;
constexpr uint64_t external = 1ull << 63;

struct Failure {
	const char *code;
};

void require(bool ok, const char *code = "MALFORMED")
{
	if (!ok)
		throw Failure{code};
}

struct Snapshot {
	ShaderRecords::Statistics stats;
	std::vector<Entry> entries;
	std::unordered_map<uint64_t, size_t> ids;
	std::unordered_multimap<uint64_t, size_t> layouts, common, semantics, hashes;
	std::array<std::array<std::vector<size_t>, 3>, std::size(StageNames)> formats;

	void refresh()
	{
		if (stats.generation == ShaderRecords::Generation())
			return;
		Snapshot next;
		next.stats = ShaderRecords::Snapshot(&next.entries);
		require(next.entries.size() <= 131072, "SHADER_INDEX_LIMIT");
		std::ranges::sort(next.entries, {}, [](const Entry &e) { return e.record->id; });
		for (size_t i = 0; i < next.entries.size(); ++i) {
			const auto &[record, fp, ambiguous] = next.entries[i];
			next.ids.emplace(record->id, i);
			next.hashes.emplace(record->hash, i);
			if (!fp || ambiguous)
				continue;
			next.formats[size_t(fp->stage)][size_t(fp->format)].push_back(i);
			next.layouts.emplace(fp->layout, i);
			if (fp->common)
				next.common.emplace(fp->common, i);
			if (fp->semantic_key)
				next.semantics.emplace(fp->semantic_key, i);
		}
		*this = std::move(next);
	}
};

struct Imported {
	ShaderFingerprint::Record record;
	std::optional<Fingerprint> fingerprint;
};

struct Transfer {
	uint64_t id = 0;
	uint32_t size = 0;
	std::string bytes;
};

struct Request {
	uint32_t request_id;
	std::variant<ShaderAnalysis, ShaderQuery, ShaderCompare, ShaderRule, ShaderArtifact> message;
	bool cancelled = false;
};

ShaderRow describe(uint64_t id, Entry entry)
{
	const auto &f = entry.record->features;
	constexpr const char *formats[] = {"dxbc", "dxil", "spirv"};
	ShaderRow row;
	row.id = id;
	row.hash = entry.record->hash;
	row.stage = StageNames[size_t(f.stage)];
	row.format = formats[size_t(f.format)];
	row.entry = entry.record->entry;
	row.status = entry.ambiguous ? "ambiguous" : entry.fingerprint ? "ready" : "insufficient";
	row.operations = uint32_t(f.operations.size());
	row.portable = entry.fingerprint && entry.fingerprint->portable;
	row.resources_known = f.resources_known;
	if (f.stage == Stage::Pixel) {
		std::array<uint8_t, 8> masks{};
		for (const auto &field : f.outputs)
			if (field.location < masks.size())
				masks[field.location] = field.mask;
		row.outputs = FormatOutputs(masks);
	}
	for (const auto &resource : f.resources) {
		row.textures += resource.kind == Kind::Texture;
		row.samplers += resource.kind == Kind::Sampler;
		row.constants += resource.kind == Kind::Constants;
		row.structured += resource.kind == Kind::Structured;
		row.raw += resource.kind == Kind::Raw;
		row.storage += resource.kind == Kind::Storage;
	}
	return row;
}

void set_similarity(ShaderRow &row, const Fingerprint &target, std::span<const Fingerprint> refs, Mode mode, Result result)
{
	row.strict = (mode == Mode::Strict ? result : Compare(target, refs, Mode::Strict)).accepted();
	row.family = (mode == Mode::Family ? result : Compare(target, refs, Mode::Family)).accepted();
	constexpr const char *names[] = {"insufficient", "structure", "operations", "native", "common"};
	row.decision = names[size_t(result.decision)];
	row.operation_overlap = result.operations;
	row.triple_overlap = result.triples;
}

ShaderAnalysisState status(bool active, ShaderScan scan, uint32_t missing)
{
	const auto s = ShaderRecords::Snapshot();
	return {active, scan, s.generation, s.registered, s.ready, s.pending, s.unsupported,
		s.insufficient, s.ambiguous, s.dropped, missing, s.retained};
}

bool live(uint64_t id)
{
	return id && !(id & external);
}

class Session {
	uint32_t connection;
	Reply send;
	Snapshot snapshot;
	std::vector<Imported> imports;
	Transfer upload, download;
	uint64_t next_artifact = 1;
	uint64_t active = 0;
	std::atomic<uint32_t> missing = 0;
	std::atomic<ShaderScan> scan_state = SCAN_NOT_STARTED;
	Clock::time_point expires = Clock::time_point::max();
	std::jthread collector;
	std::mutex mutex;
	std::condition_variable_any wake;
	std::deque<Request> queue;
	uint32_t running = 0;
	std::atomic<bool> cancelled = false;
	std::jthread worker;

	void end()
	{
		if (std::exchange(active, 0)) {
			ShaderRecords::SetDesktop(false);
			collector = {};
		}
		expires = Clock::time_point::max();
	}

	ShaderAnalysisState process(const ShaderAnalysis &request)
	{
		if (request.action == 1) {
			require(request.id != 0);
			require(!active, "BUSY");
			active = request.id;
			missing = 0;
			scan_state = SCAN_COLLECTING;
			ShaderRecords::SetDesktop(true);
			try {
				collector = std::jthread([this](std::stop_token stop) {
					try {
						missing = ShaderRecords::ObserveExisting(stop);
						scan_state = stop.stop_requested() ? SCAN_CANCELLED : SCAN_COMPLETE;
					} catch (...) {
						scan_state = SCAN_FAILED;
					}
				});
			} catch (...) {
				scan_state = SCAN_FAILED;
				end();
				throw;
			}
			expires = Clock::now() + 5min;
		} else if (request.action == 2 || request.action == 3) {
			require(request.id && request.id == active, "UNKNOWN_SHADER_ANALYSIS");
			end();
		} else {
			require(!request.action);
			require(!request.id || request.id == active, "UNKNOWN_SHADER_ANALYSIS");
		}
		const auto scan = scan_state.load();
		return status(active != 0, scan, missing.load());
	}

	ShaderArtifact process(const ShaderArtifact &part)
	{
		require(part.id && part.data.size() <= chunk_size);
		if (!part.data.empty()) {
			require(part.size <= max_upload && part.offset < part.size && part.data.size() <= part.size - part.offset);
			if (!part.offset)
				upload = {part.id, part.size};
			require(part.id == upload.id && part.size == upload.size && part.offset == upload.bytes.size());
			upload.bytes.append_range(part.data);
			return {part.id, part.size, uint32_t(upload.bytes.size())};
		}
		require(part.id == download.id && part.size == download.size && part.offset < part.size, "UNKNOWN_ARTIFACT");
		ShaderArtifact result{part.id, part.size, part.offset};
		result.data.append_range(std::string_view(download.bytes).substr(part.offset, chunk_size));
		if (part.offset + result.data.size() == part.size)
			download = {};
		return result;
	}

	void prepare(ShaderPage &page, uint64_t id, uint64_t generation, bool runtime)
	{
		if (runtime) {
			const auto scan = scan_state.load();
			snapshot.refresh();
			const auto &s = snapshot.stats;
			require(!generation || s.generation == generation, "STALE_SNAPSHOT");
			page.generation = s.generation;
			page.incomplete = !active || scan != SCAN_COMPLETE || missing || s.insufficient || s.ambiguous ||
				s.dropped || s.unsupported || s.pending || !s.registered;
		}
		if (!id)
			return;
		auto data = std::exchange(upload, {});
		require(id == data.id && data.size == data.bytes.size(), "INCOMPLETE_UPLOAD");
		std::string_view bytes(data.bytes);
		while (!bytes.empty()) {
			check_cancel();
			require(bytes.size() >= 4 && imports.size() < 8192);
			uint32_t size;
			memcpy(&size, bytes.data(), 4);
			bytes.remove_prefix(4);
			require(size <= bytes.size() && size <= MaxRecordBytes);
			auto record = Decode(bytes.substr(0, size));
			require(record.has_value(), "UNSUPPORTED_SHADER_RECORD");
			auto fp = Summarize(record->features);
			imports.emplace_back(std::move(*record), std::move(fp));
			bytes.remove_prefix(size);
		}
	}

	void check_cancel() const
	{
		require(!cancelled && !worker.get_stop_token().stop_requested(), "CANCELLED");
	}

	Entry lookup(uint64_t id) const
	{
		if (id & external) {
			require((id ^ external) < imports.size(), "UNKNOWN_SHADER");
			const auto &item = imports[id ^ external];
			return {&item.record, item.fingerprint ? &*item.fingerprint : nullptr, false};
		}
		auto i = snapshot.ids.find(id);
		require(i != snapshot.ids.end(), "UNKNOWN_SHADER");
		return snapshot.entries[i->second];
	}

	Entry reference(uint64_t id) const
	{
		auto entry = lookup(id);
		require(!entry.ambiguous, "AMBIGUOUS_SHADER");
		require(entry.fingerprint != nullptr, "INSUFFICIENT_SHADER");
		return entry;
	}

	void output(ShaderPage &page, std::string bytes)
	{
		require(bytes.size() <= 8 << 20, "RESPONSE_TOO_LARGE");
		download = {next_artifact++, uint32_t(bytes.size()), std::move(bytes)};
		page.artifact = download.id;
		page.size = download.size;
	}

	template<class Match> void scan(ShaderPage &page, const std::vector<uint64_t> &scope, uint64_t hash,
		std::span<const Fingerprint> references, uint32_t offset, uint16_t limit, Match match)
	{
		require(limit && limit <= 200);
		auto visit = [&](uint64_t id, Entry entry) {
			check_cancel();
			++page.evaluated;
			if (!entry.fingerprint || entry.ambiguous)
				++page.inconclusive;
			auto row = match(id, entry);
			if (!row)
				return;
			if (page.total++ >= offset && page.rows.size() < limit)
				page.rows.push_back(std::move(*row));
		};
		if (!scope.empty()) {
			page.incomplete = false;
			std::unordered_set<uint64_t> seen;
			for (auto id : scope)
				if (seen.insert(id).second)
					visit(id, lookup(id));
		} else if (hash || !references.empty()) {
			std::unordered_set<size_t> candidates;
			auto add = [&](const auto &index, uint64_t key) {
				for (auto [i, end] = index.equal_range(key); i != end; ++i)
					candidates.insert(i->second);
			};
			if (hash)
				add(snapshot.hashes, hash);
			else {
				// Match indexes omit cross-format pairs with no common key, including inconclusive comparisons.
				const auto &formats = snapshot.formats[size_t(references.front().stage)];
				for (size_t i = 0; i < formats.size(); ++i)
					if (std::ranges::find(references, Format(i), &Fingerprint::format) == references.end())
						candidates.insert_range(formats[i]);
				for (const auto &fp : references) {
					add(snapshot.layouts, fp.layout);
					if (fp.common) add(snapshot.common, fp.common);
					if (fp.semantic_key) add(snapshot.semantics, fp.semantic_key);
				}
			}
			std::vector<size_t> sorted(candidates.begin(), candidates.end());
			std::ranges::sort(sorted);
			for (auto i : sorted)
				visit(snapshot.entries[i].record->id, snapshot.entries[i]);
		} else {
			for (auto entry : snapshot.entries)
				visit(entry.record->id, entry);
		}
		page.incomplete |= page.inconclusive != 0;
	}

	ShaderPage process(const ShaderQuery &q)
	{
		ShaderPage page;
		prepare(page, q.upload, q.generation, q.scope.empty() || live(q.reference) || std::ranges::any_of(q.scope, live));
		require(q.mode <= 1 && (!q.inspect || (q.hash && !q.reference && !q.offset && q.scope.empty())));
		std::span<const Fingerprint> refs;
		if (q.reference)
			refs = {reference(q.reference).fingerprint, 1};
		Layout filters;
		require(ParseConstraints(filters, q.outputs, q.resources, q.cb_bytes, {}), "INVALID_CONSTRAINTS");
		scan(page, q.scope, q.hash, refs, q.offset, q.limit, [&](uint64_t id, Entry entry) -> std::optional<ShaderRow> {
			const auto &f = entry.record->features;
			if ((q.hash && entry.record->hash != q.hash) || (!q.stage.empty() && q.stage != StageNames[size_t(f.stage)]) ||
				!filters.matches_layout(f) || (!q.outputs.empty() && f.stage != Stage::Pixel))
				return {};
			auto row = describe(id, entry);
			if (!q.format.empty() && row.format != q.format)
				return {};
			if (!refs.empty()) {
				if (!entry.fingerprint || entry.ambiguous || f.stage != refs.front().stage)
					return {};
				const auto result = Compare(*entry.fingerprint, refs, Mode(q.mode));
				page.inconclusive += result.decision == Decision::Insufficient;
				if (!result.accepted() && !(q.near_matches && result.decision == Decision::Operations))
					return {};
				set_similarity(row, *entry.fingerprint, refs, Mode(q.mode), result);
			}
			return row;
		});
		if (q.inspect) {
			switch (ShaderRecords::LookupStatus(q.hash)) {
			case ShaderRecords::Status::Dropped: throw Failure{"BUDGET_EXCEEDED"};
			case ShaderRecords::Status::Pending: throw Failure{"SHADER_PENDING"};
			case ShaderRecords::Status::Unsupported: throw Failure{"UNSUPPORTED_SHADER"};
			case ShaderRecords::Status::Ambiguous: throw Failure{"AMBIGUOUS_SHADER"};
			case ShaderRecords::Status::Missing: throw Failure{"NOT_COLLECTED"};
			case ShaderRecords::Status::Ready: break;
			}
			if (page.total == 1)
				output(page, Encode(*lookup(page.rows.front().id).record));
		}
		return page;
	}

	ShaderPage process(const ShaderCompare &q)
	{
		ShaderPage page;
		prepare(page, q.upload, 0, live(q.reference) || live(q.candidate));
		auto ref = reference(q.reference), target = reference(q.candidate);
		require(ref.record->features.stage == target.record->features.stage, "STAGE_MISMATCH");
		page.rows = {describe(q.reference, ref), describe(q.candidate, target)};
		std::span<const Fingerprint> refs{ref.fingerprint, 1};
		set_similarity(page.rows.back(), *target.fingerprint, refs, Mode::Family, Compare(*target.fingerprint, refs, Mode::Family));
		auto map_slot = [&](uint32_t slot) {
			auto physical = MapBinding(*ref.fingerprint, *target.fingerprint, slot);
			page.mappings.push_back({slot, physical.value_or(UINT32_MAX)});
		};
		if (q.slots == "*") {
			for (const auto &binding : ref.fingerprint->bindings)
				map_slot(binding.slot);
		} else if (!q.slots.empty()) {
			auto slots = ParseBindingSlots(q.slots);
			require(slots.has_value());
			for (auto slot : *slots)
				map_slot(slot);
		}
		return page;
	}

	ShaderPage process(const ShaderRule &q)
	{
		ShaderPage page;
		prepare(page, q.upload, q.generation, (q.validate && q.scope.empty()) || std::ranges::any_of(q.scope, live) ||
			std::ranges::any_of(q.include, live) || std::ranges::any_of(q.exclude, live) || std::ranges::any_of(q.review, live));
		require(q.mode <= 1 && !q.include.empty() && q.include.size() <= 64 && q.exclude.size() + q.review.size() <= 512);
		std::vector<Example> examples;
		std::unordered_map<uint64_t, Label> labels;
		auto add = [&](const auto &ids, Label label) {
			for (auto id : ids) {
				check_cancel();
				auto [it, inserted] = labels.emplace(id, label);
				require(it->second == label, "CONFLICTING_LABELS");
				if (!inserted)
					continue;
				auto entry = label == Label::Review ? lookup(id) : reference(id);
				examples.emplace_back(label, *entry.record, entry.ambiguous ? nullptr : entry.fingerprint);
			}
		};
		add(q.include, Label::Include);
		add(q.exclude, Label::Exclude);
		add(q.review, Label::Review);
		auto rule = GenerateRule(Mode(q.mode), examples);
		require(rule.valid, "UNRESOLVED_EXAMPLES");
		const auto &selector = rule.selector;
		page.stage = StageNames[size_t(selector.references.front().stage)];
		page.tested = rule.tested_exclusions;
		page.outputs = rule.outputs;
		page.resources = rule.resources;
		page.cb_bytes = selector.declared.value_or(0);
		page.cb_used = selector.used.value_or(0);
		if (!q.validate) {
			output(page, std::move(rule.body));
			page.evaluated = uint32_t(examples.size());
			for (auto id : q.review) {
				auto entry = lookup(id);
				auto row = describe(id, entry);
				if (entry.fingerprint && !entry.ambiguous) {
					if (selector.matches_layout(entry.record->features))
						set_similarity(row, *entry.fingerprint, selector.references, selector.mode,
							Compare(*entry.fingerprint, selector.references, selector.mode));
					else
						row.decision = "layout";
				}
				page.total += q.mode ? row.family : row.strict;
				page.rows.push_back(std::move(row));
			}
		} else {
			scan(page, q.scope, 0, selector.references, q.offset, q.limit, [&](uint64_t id, Entry entry) -> std::optional<ShaderRow> {
				if (entry.ambiguous || !entry.fingerprint || !selector.matches_layout(entry.record->features))
					return {};
				const auto result = Compare(*entry.fingerprint, selector.references, selector.mode);
				page.inconclusive += result.decision == Decision::Insufficient;
				if (!result.accepted())
					return {};
				auto row = describe(id, entry);
				set_similarity(row, *entry.fingerprint, selector.references, selector.mode, result);
				if (std::ranges::any_of(examples, [&](const Example &example) {
					const auto &r = example.record;
					return example.label == Label::Include && r.hash == entry.record->hash && r.entry == entry.record->entry &&
						r.features == entry.record->features;
				}))
					++page.expected;
				return row;
			});
		}
		return page;
	}

	void execute(Request &request)
	{
		std::vector<uint8_t> frame;
		auto fail = [&](const char *code, const char *detail = "") {
			Error error{code, detail};
			EncodeFrame(MessageType::Error, request.request_id, error, &frame);
		};
		try {
			check_cancel();
			std::visit([&](const auto &message) {
				auto result = process(message);
				MessageType type;
				if constexpr (std::is_same_v<decltype(result), ShaderPage>) {
					check_cancel();
					require(!result.generation || result.generation == ShaderRecords::Generation(), "STALE_SNAPSHOT");
					type = MessageType::ShaderPage;
				} else if constexpr (std::is_same_v<decltype(result), ShaderArtifact>) {
					type = MessageType::ShaderArtifact;
				} else {
					type = MessageType::ShaderAnalysisState;
				}
				require(EncodeFrame(type, request.request_id, result, &frame), "RESPONSE_TOO_LARGE");
			}, request.message);
		} catch (Failure error) {
			fail(error.code);
		} catch (const std::runtime_error &error) {
			fail("INVALID_SHADER_RULE", error.what());
		} catch (...) {
			fail("SHADER_ANALYSIS_FAILED");
		}
		imports.clear();
		send(connection, std::move(frame));
	}

	void run(std::stop_token stop)
	{
		while (!stop.stop_requested()) {
			std::unique_lock lock(mutex);
			wake.wait_until(lock, stop, std::min(expires, Clock::now() + 60s), [&] { return !queue.empty(); });
			if (stop.stop_requested())
				break;
			if (Clock::now() >= expires) {
				lock.unlock();
				end();
				continue;
			}
			if (queue.empty()) {
				lock.unlock();
				if (!active)
					snapshot = {};
				continue;
			}
			auto request = std::move(queue.front());
			queue.pop_front();
			running = request.request_id;
			cancelled = request.cancelled;
			lock.unlock();
			execute(request);
			lock.lock();
			running = 0;
		}
		end();
	}

public:
	Session(uint32_t connection, Reply send) : connection(connection), send(send),
		worker([this](std::stop_token stop) { run(stop); }) {}

	void cancel(uint32_t target)
	{
		std::lock_guard guard(mutex);
		if (target == running)
			cancelled = true;
		else if (auto it = std::ranges::find(queue, target, &Request::request_id); it != queue.end())
			it->cancelled = true;
	}

	bool submit(Request request)
	{
		std::lock_guard guard(mutex);
		if (queue.size() >= 8)
			return false;
		queue.push_back(std::move(request));
		wake.notify_one();
		return true;
	}
};

// Owned only by the pipe thread; disconnect joins the worker before serving the next client.
thread_local std::unique_ptr<Session> session;
}

bool Submit(uint32_t connection, const FrameHeader &header, const uint8_t *payload, Reply send)
{
	Request request{header.request_id};
	switch (MessageType(header.type)) {
	case MessageType::ShaderAnalysis: break;
	case MessageType::ShaderQuery: request.message.emplace<ShaderQuery>(); break;
	case MessageType::ShaderCompare: request.message.emplace<ShaderCompare>(); break;
	case MessageType::ShaderRule: request.message.emplace<ShaderRule>(); break;
	case MessageType::ShaderArtifact: request.message.emplace<ShaderArtifact>(); break;
	default: return false;
	}
	if (header.payload_size > 600 << 10 || !std::visit([&](auto &m) {
		return DecodePayload(payload, header.payload_size, &m);
	}, request.message)) {
		Error error{"MALFORMED", "ShaderAnalysis"};
		std::vector<uint8_t> frame;
		EncodeFrame(MessageType::Error, header.request_id, error, &frame);
		send(connection, std::move(frame));
		return true;
	}
	if (!session) {
		if (auto *control = std::get_if<ShaderAnalysis>(&request.message); control && !control->action && !control->id) {
			auto result = status(false, SCAN_NOT_STARTED, 0);
			std::vector<uint8_t> frame;
			EncodeFrame(MessageType::ShaderAnalysisState, header.request_id, result, &frame);
			send(connection, std::move(frame));
			return true;
		}
		session = std::make_unique<Session>(connection, send);
	}
	return session->submit(std::move(request));
}

void CancelRequest(uint32_t target)
{
	if (session)
		session->cancel(target);
}

void Disconnect()
{
	session.reset();
}
}
