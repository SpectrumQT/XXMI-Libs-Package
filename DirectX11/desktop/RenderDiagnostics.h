#pragma once

#include "Protocol.h"
#include "../lod/Observation.h"
#include <atomic>

namespace DesktopDiagnostics {

struct Event {
	const char *stage, *reason;
	const void *list = nullptr, *producer = nullptr, *consumer = nullptr, *fence = nullptr;
	uint64_t required = 0, completed = 0;
	DesktopProtocol::LodDiagnostic lod;
};

extern std::atomic<uint64_t> active;
void Append(uint64_t token, unsigned frame, const Event &event, bool dependency);

inline void Record(const std::atomic<unsigned> &frame, const Event &event, bool dependency = false)
{
	const auto token = active.load(std::memory_order_relaxed);
	if (token && !(token & 2) && (!dependency || (token & 1)))
		Append(token, frame.load(std::memory_order_relaxed), event, dependency);
}

inline void RecordLod(unsigned frame, const LodObservation &entry, const char *reason, unsigned candidates = 0)
{
	const auto token = active.load(std::memory_order_relaxed);
	if (token & 2) {
		Event event{"lod", reason};
		event.lod = {entry.generation, entry.shader, entry.index.hash, entry.output, entry.uv, entry.blend, candidates};
		Append(token, frame, event, true);
	}
}

const char *Request(const DesktopProtocol::RenderDiagnostics &request, DesktopProtocol::RenderDiagnosticState &reply,
	uint32_t connection);
void Advance();
void Disconnect();

}
