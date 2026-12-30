#include "RenderDiagnostics.h"
#include "Channel.h"

#include <windows.h>
#include <algorithm>
#include <map>
#include <memory>
#include <ranges>
#include <string_view>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace DesktopDiagnostics {
using namespace DesktopProtocol;

std::atomic<uint64_t> active;
static std::mutex lock;
static uint64_t generation;
static std::atomic<uint64_t> next_expiry;

struct Sample {
	uint64_t sequence;
	unsigned frame, elapsed;
	Event event;
};

struct History {
	std::vector<Sample> samples;
	uint64_t count = 0;

	explicit History(size_t capacity) : samples(capacity) {}

	size_t Size() const { return (std::min)(size_t(count), samples.size()); }

	const Sample &At(size_t index) const
	{
		return samples[(count - Size() + index) % samples.size()];
	}

	size_t After(uint64_t sequence) const
	{
		auto indices = std::views::iota(size_t{}, Size());
		const auto first = std::ranges::upper_bound(indices, sequence, {}, [this](size_t i) {
			return At(i).sequence;
		});
		return first == indices.end() ? Size() : *first;
	}
};

struct Run {
	uint64_t id, start, stop;
	uint8_t mode;
	History failures{256}, dependencies;
	std::unordered_map<const void*, uint32_t> ids;
	std::map<std::pair<std::string_view, std::string_view>, uint16_t> reasons;

	Run(const RenderDiagnostics &request, uint64_t now)
		: id(request.id), start(now), stop(now + request.duration_ms), mode(request.mode),
		  dependencies(mode != DIAG_FAILURES ? 4096 : 0) {}
};

static std::unique_ptr<Run> run;

static void expire(uint64_t now)
{
	if (run && now >= run->stop) {
		active.store(0, std::memory_order_relaxed);
		if (now - run->stop >= 300000) {
			run.reset();
			next_expiry.store(0);
		} else
			next_expiry.store(run->stop + 300000);
	}
}

void Append(uint64_t token, unsigned frame, const Event &event, bool dependency)
{
	std::lock_guard guard(lock);
	const auto now = GetTickCount64();
	expire(now);
	if (token != active.load(std::memory_order_relaxed))
		return;
	auto &history = dependency ? run->dependencies : run->failures;
	auto &sample = history.samples[history.count % history.samples.size()];
	++run->reasons[{event.stage, event.reason}];
	if (history.count >= history.samples.size()) {
		auto prior = run->reasons.find({sample.event.stage, sample.event.reason});
		if (!--prior->second)
			run->reasons.erase(prior);
	}
	++history.count;
	sample = { run->failures.count + run->dependencies.count, frame, unsigned(now - run->start), event };
}

void Advance()
{
	const auto deadline = next_expiry.load(std::memory_order_relaxed);
	if (!deadline || GetTickCount64() < deadline)
		return;
	std::lock_guard guard(lock);
	expire(GetTickCount64());
}

void Disconnect()
{
	std::lock_guard guard(lock);
	active.store(0, std::memory_order_relaxed);
	run.reset();
	next_expiry.store(0);
}

const char *Request(const RenderDiagnostics &request, RenderDiagnosticState &reply,
	uint32_t connection)
{
	std::lock_guard guard(lock);
	if (connection != DesktopChannelConnection())
		return "DISCONNECTED";
	if (request.limit > 128 || (request.action != DIAG_QUERY && (request.after || request.limit || request.queues)))
		return "INVALID_ARGUMENT";
	const auto now = GetTickCount64();
	expire(now);
	if (request.action == DIAG_BEGIN) {
		if (active.load())
			return "BUSY";
		if ((request.mode != DIAG_FAILURES && request.mode != DIAG_DEPENDENCIES && request.mode != DIAG_LOD)
				|| !request.duration_ms || request.duration_ms > 120000)
			return "INVALID_ARGUMENT";
		run = std::make_unique<Run>(request, now);
		next_expiry.store(run->stop);
		// An in-flight writer from the previous run must not enter the next one.
		active.store((++generation << 2) | (request.mode - 1), std::memory_order_relaxed);
	} else if (!run || request.id != run->id) {
		return "UNKNOWN_DIAGNOSTICS";
	} else if (request.action == DIAG_CANCEL) {
		active.store(0, std::memory_order_relaxed);
		run.reset();
		next_expiry.store(0);
		return nullptr;
	} else if (request.action == DIAG_END && active.exchange(0)) {
		run->stop = now;
		next_expiry.store(now + 300000);
	}
	reply.mode = run->mode;
	reply.recording = active.load() != 0;
	reply.elapsed_ms = unsigned((reply.recording ? now : run->stop) - run->start);
	reply.failures = run->failures.count;
	reply.dependencies = run->dependencies.count;
	reply.reasons.reserve(run->reasons.size());
	for (const auto &[key, count] : run->reasons)
		reply.reasons.push_back({std::string(key.first), std::string(key.second), count});
	if (!request.limit)
		return nullptr;

	reply.next_after = request.after;
	auto identify = [](const void *object) -> uint32_t {
		if (!object)
			return 0;
		auto &ids = run->ids;
		auto found = ids.find(object);
		if (found != ids.end())
			return found->second;
		if (ids.size() >= 4096)
			return 0;
		return ids.emplace(object, uint32_t(ids.size() + 1)).first->second;
	};
	const auto &failures = run->failures;
	const auto &dependencies = run->dependencies;
	reply.events.reserve(request.limit);
	size_t f = failures.After(request.after), d = dependencies.After(request.after);
	while (f < failures.Size() || d < dependencies.Size()) {
		const bool failure = d == dependencies.Size() ||
			(f < failures.Size() && failures.At(f).sequence < dependencies.At(d).sequence);
		const auto &s = failure ? failures.At(f++) : dependencies.At(d++);
		const auto &e = s.event;
		if (request.queues && (run->mode == DIAG_LOD ||
		    (failure && std::string_view(e.stage) != "queue" && std::string_view(e.stage) != "cannot_wait"))) {
			reply.next_after = s.sequence;
			continue;
		}
		if (reply.events.size() == request.limit) {
			reply.more = true;
			break;
		}
		reply.next_after = s.sequence;
		reply.events.push_back({ s.sequence, s.frame, s.elapsed, e.stage, e.reason, identify(e.list),
			identify(e.producer), identify(e.consumer), identify(e.fence), e.required, e.completed, e.lod });
	}
	return nullptr;
}

}
