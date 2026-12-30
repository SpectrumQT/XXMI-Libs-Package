#include "ShaderRecords.h"
#include "ShaderCache.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace ShaderRecords {
using namespace ShaderFingerprint;

std::atomic<bool> enabled, capture, pending;
std::atomic<unsigned> fixes;

namespace {
struct Original {
	std::vector<uint8_t> code;
	std::string entry;
	std::optional<Stage> stage;
	std::once_flag once;
	std::optional<Record> record;
	std::optional<Fingerprint> fingerprint;
	bool ready = false, dropped = false;
};

std::mutex registry;
std::unordered_multimap<uint64_t, Original> originals;
std::unordered_set<uint64_t> ambiguous;
size_t retained = 0;
bool configured = false, desktop = false;
uint64_t generation = 1;

bool reserve(size_t bytes)
{
	const auto budget = ShaderCache::memory_budget.load(std::memory_order_relaxed);
	if (bytes > budget || retained > budget - bytes) {
		++ShaderCache::dropped;
		return false;
	}
	retained += bytes;
	return true;
}

size_t analysis_bytes(const Original &source)
{
	const auto &f = source.record->features;
	size_t size = source.record->entry.size() + f.operations.capacity() * sizeof(uint32_t)
		+ f.resources.capacity() * sizeof(Resource) + f.uses.capacity() * sizeof(ResourceUse);
	for (const auto &resource : f.resources) {
		size += resource.uniforms.members.capacity() * sizeof(SpirvUniform);
		size += resource.uniforms.matrices.capacity() * sizeof(SpirvMatrix);
		for (const auto &member : resource.uniforms.members)
			size += member.arrays.capacity() * sizeof(SpirvArray);
		for (const auto &matrix : resource.uniforms.matrices)
			size += matrix.arrays.capacity() * sizeof(SpirvArray);
	}
	for (const auto *fields : {&f.inputs, &f.outputs}) {
		size += fields->capacity() * sizeof(Interface);
		for (const auto &field : *fields)
			size += field.semantic.size();
	}
	if (const auto &fp = source.fingerprint)
		size += fp->distribution.capacity() * sizeof(uint32_t) + fp->triples.capacity() * sizeof(uint64_t)
			+ fp->bindings.capacity() * sizeof(ShaderFingerprint::Binding)
			+ fp->roles.capacity() * sizeof(ShaderFingerprint::TextureRole);
	return size;
}

struct Configuration {
	std::shared_ptr<const Rules> selectors;
	size_t command_count;
	std::vector<Fix> replacements;
};
std::shared_ptr<const Configuration> rules;
std::unordered_map<uint64_t, std::shared_ptr<const Replacement>> selected;

std::unordered_map<uint64_t, std::vector<size_t>> matched_patterns;
std::unordered_map<uint64_t, Change> changes;

bool compatible(const Record &original, const Replacement &replacement)
{
	const auto &a = original.features;
	const auto &b = replacement.features;
	return a.stage == b.stage && a.format == b.format && original.entry == replacement.entry &&
		a.resources_known && b.resources_known && !a.specialized && !b.specialized &&
		a.execution == b.execution && a.inputs == b.inputs && a.outputs == b.outputs && a.resources == b.resources;
}

void evaluate(uint64_t hash, const Original &source, const std::shared_ptr<const Configuration> &snapshot)
{
	std::vector<size_t> ids;
	if (source.fingerprint)
		ids = snapshot->selectors->match(*source.record, *source.fingerprint);
	// One index covers callbacks, fixes and pattern gates, in that order.
	const auto offset = snapshot->command_count + snapshot->replacements.size();
	auto first = std::ranges::lower_bound(ids, snapshot->command_count);
	auto last = std::lower_bound(first, ids.end(), offset);
	std::vector<size_t> patterns(last, ids.end());
	for (auto &pattern : patterns)
		pattern -= offset;
	std::shared_ptr<const Replacement> winner;
	int priority = 0;
	for (auto id = first; id != last; ++id) {
		const auto &fix = snapshot->replacements[*id - snapshot->command_count];
		const int rank = fix.hash == hash ? 3 : fix.mode == Mode::Strict ? 2 : 1;
		const auto &binary = fix.binaries[size_t(source.record->features.format)];
		if (rank > priority) {
			priority = rank;
			winner = binary;
		} else if (rank == priority && (!binary || (winner && winner->code != binary->code))) {
			winner.reset();
		}
	}
	ids.erase(first, ids.end());
	if (winner && (winner->code == source.code || !compatible(*source.record, *winner)))
		winner.reset();
	std::lock_guard guard(registry);
	if (snapshot != rules || originals.count(hash) != 1 || ambiguous.contains(hash))
		return;
	if (!patterns.empty())
		matched_patterns[hash] = std::move(patterns);
	if (!ids.empty() || winner) {
		if (winner)
			selected[hash] = std::move(winner);
		changes[hash].callbacks = std::move(ids);
		pending.store(true, std::memory_order_release);
	}
}

void observe(uint64_t hash, std::span<const uint8_t> code, std::optional<Stage> stage, std::string_view entry)
{
	Original *source = nullptr;
	{
		std::lock_guard guard(registry);
		if (ambiguous.contains(hash))
			return;
		auto [first, last] = originals.equal_range(hash);
		for (; first != last; ++first) {
			auto &candidate = first->second;
			if (candidate.stage == stage && candidate.entry == entry && std::ranges::equal(candidate.code, code)) {
				source = &candidate;
				break;
			}
		}
		if (!source) {
			const bool collision = originals.contains(hash);
			if (collision && rules) {
				auto &change = changes[hash];
				change.callbacks.clear();
				change.revoke_fix |= selected.erase(hash) != 0;
				change.revoke_patterns |= matched_patterns.erase(hash) != 0;
				pending.store(true, std::memory_order_release);
			}
			if (!reserve(sizeof(Original) + code.size() + entry.size())) {
				// A later, smaller binary can share this public hash.
				ambiguous.insert(hash);
				++generation;
				return;
			}
			source = &originals.emplace(std::piecewise_construct, std::forward_as_tuple(hash), std::tuple{})->second;
			++generation;
			source->stage = stage;
			source->entry = entry;
			source->code.assign(code.begin(), code.end());
		}
	}
	std::call_once(source->once, [&] {
		static std::atomic<uint64_t> next = 1;
		auto features = stage ? AnalyzeSpirv({reinterpret_cast<const uint32_t *>(code.data()), code.size() / 4}, *stage, entry)
			: AnalyzeD3D(code);
		if (features) {
			source->fingerprint = Summarize(*features);
			source->record.emplace(next.fetch_add(1), hash, std::string(entry), std::move(*features));
		}
		const auto bytes = source->record ? analysis_bytes(*source) : 0;
		std::shared_ptr<const Configuration> snapshot;
		{
			std::lock_guard guard(registry);
			if (bytes && !reserve(bytes)) {
				source->dropped = true;
				source->record.reset();
				source->fingerprint.reset();
			}
			source->ready = true;
			++generation;
			snapshot = rules;
		}
		if (snapshot)
			evaluate(hash, *source, snapshot);
	});
}
}

bool SetConfigured(bool active)
{
	std::lock_guard guard(registry);
	const bool previous = std::exchange(configured, active);
	enabled = configured || desktop;
	return previous;
}

void SetDesktop(bool active)
{
	std::lock_guard guard(registry);
	desktop = active;
	enabled = configured || desktop;
}

uint64_t Generation()
{
	std::lock_guard guard(registry);
	return generation;
}

Status LookupStatus(uint64_t hash)
{
	std::lock_guard guard(registry);
	if (ambiguous.contains(hash))
		return Status::Dropped;
	auto [i, last] = originals.equal_range(hash);
	if (i == last)
		return Status::Missing;
	if (std::next(i) != last)
		return Status::Ambiguous;
	const auto &source = i->second;
	if (!source.ready)
		return Status::Pending;
	if (source.dropped)
		return Status::Dropped;
	return source.record ? Status::Ready : Status::Unsupported;
}

Statistics Snapshot(std::vector<Entry> *entries)
{
	std::lock_guard guard(registry);
	Statistics stats{generation, retained};
	stats.dropped = uint32_t(ambiguous.size());
	stats.registered = uint32_t(originals.size());
	if (entries)
		entries->reserve(originals.size());
	for (auto i = originals.begin(); i != originals.end();) {
		auto last = originals.equal_range(i->first).second;
		const bool collision = ambiguous.contains(i->first) || std::next(i) != last;
		for (; i != last; ++i) {
			const auto &source = i->second;
			if (!source.ready) {
				++stats.pending;
				continue;
			}
			if (collision) ++stats.ambiguous;
			else if (source.dropped) ++stats.dropped;
			else if (!source.record) ++stats.unsupported;
			else if (!source.fingerprint) ++stats.insufficient;
			else ++stats.ready;
			// Published records are immutable and retained until process exit.
			if (entries && source.record)
				entries->push_back({&*source.record, source.fingerprint ? &*source.fingerprint : nullptr, collision});
		}
	}
	return stats;
}

std::vector<uint64_t> FixHashes()
{
	std::lock_guard guard(registry);
	std::vector<uint64_t> hashes;
	for (const auto &[hash, binary] : selected)
		if (originals.count(hash) == 1)
			hashes.push_back(hash);
	return hashes;
}

std::shared_ptr<const Replacement> LookupFix(uint64_t hash, std::string_view entry)
{
	std::lock_guard guard(registry);
	auto i = selected.find(hash);
	if (i == selected.end() || originals.count(hash) != 1 || i->second->entry != entry)
		return {};
	return i->second;
}

void Configure(std::shared_ptr<const Rules> selectors, size_t command_count, std::vector<Fix> replacements)
{
	unsigned stages = 0;
	for (const auto &fix : replacements)
		for (const auto &binary : fix.binaries)
			if (binary)
				stages |= 1u << unsigned(binary->features.stage);
	auto snapshot = selectors ? std::make_shared<const Configuration>(std::move(selectors), command_count,
		std::move(replacements)) : nullptr;
	std::vector<std::pair<uint64_t, const Original *>> known;
	{
		std::lock_guard guard(registry);
		rules = snapshot;
		fixes = snapshot ? stages : 0;
		selected.clear();
		matched_patterns.clear();
		// Reload rebuilds callback lists but may reuse cached patches before the next draw.
		std::erase_if(changes, [](const auto &item) {
			return !item.second.revoke_patterns && !item.second.revoke_fix;
		});
		pending = !changes.empty();
		if (snapshot)
			for (const auto &[hash, source] : originals)
				if (source.ready)
					known.emplace_back(hash, &source);
	}
	for (auto [hash, source] : known)
		evaluate(hash, *source, snapshot);
}

bool IsAmbiguous(uint64_t hash)
{
	std::lock_guard guard(registry);
	return ambiguous.contains(hash) || originals.count(hash) > 1;
}

std::unordered_map<uint64_t, Change> Collect()
{
	std::lock_guard guard(registry);
	pending = false;
	return std::exchange(changes, {});
}

void Observe(uint64_t hash, const void *code, size_t size)
{
	observe(hash, {static_cast<const uint8_t *>(code), size}, {}, {});
}

void Observe(uint64_t hash, std::span<const uint32_t> code, const char *stage, std::string_view entry)
{
	auto found = std::ranges::find(StageNames, stage);
	if (found != std::end(StageNames))
		observe(hash, {reinterpret_cast<const uint8_t *>(code.data()), code.size_bytes()}, Stage(found - StageNames), entry);
}

static const Original *lookup(uint64_t hash, std::string_view stage, std::string_view entry)
{
	std::lock_guard guard(registry);
	if (ambiguous.contains(hash))
		return nullptr;
	auto [first, last] = originals.equal_range(hash);
	const Original *result = nullptr;
	for (; first != last; ++first) {
		auto &candidate = first->second;
		if ((!entry.empty() && candidate.entry != entry) || (candidate.stage && StageNames[size_t(*candidate.stage)] != stage))
			continue;
		if (!candidate.ready || !candidate.record)
			return nullptr;
		if (stage != StageNames[size_t(candidate.record->features.stage)])
			continue;
		if (result)
			return nullptr;
		result = &candidate;
	}
	return result;
}

const Record *Find(uint64_t hash, std::string_view stage, std::string_view entry)
{
	auto source = lookup(hash, stage, entry);
	return source ? &*source->record : nullptr;
}

bool Matches(uint64_t hash, size_t pattern, std::string_view entry)
{
	std::lock_guard guard(registry);
	auto found = matched_patterns.find(hash);
	if (found == matched_patterns.end() || ambiguous.contains(hash) || originals.count(hash) != 1)
		return false;
	return (entry.empty() || originals.find(hash)->second.entry == entry) &&
		std::ranges::binary_search(found->second, pattern);
}

namespace {
std::mutex writer;
std::filesystem::path folder;
std::unordered_set<uint64_t> saved;
std::ofstream draws;
}

void SetCaptureDirectory(const wchar_t *directory)
{
	std::lock_guard guard(writer);
	draws = {};
	saved.clear();
	if (directory && capture.load(std::memory_order_relaxed)) {
		folder = directory;
		draws.open(folder / "shader-draws.tsv");
	}
}

void Save(const char *api, unsigned frame, unsigned draw, uint64_t hash,
	const char *stage, std::string_view entry)
{
	const auto *record = Find(hash, stage, entry);
	if (!record)
		return;
	std::lock_guard guard(writer);
	if (!draws.is_open())
		return;
	if (!saved.contains(record->id)) {
		auto data = Encode(*record);
		if (data.size() > MaxRecordBytes)
			return;
		std::ofstream file(folder / std::format("shader-{}.sfc", record->id), std::ios::binary);
		file.write(data.data(), data.size());
		file.close();
		if (!file)
			return;
		saved.insert(record->id);
	}
	draws << std::format("{}\t{}\t{}\t{}\t{}\n", api, frame, draw, stage, record->id);
}

}
