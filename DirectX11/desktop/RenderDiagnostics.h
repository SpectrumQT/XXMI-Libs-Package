#pragma once

#include "Protocol.h"
#include <atomic>

namespace DesktopDiagnostics {

struct Event {
	const char *stage, *reason;
	const void *list = nullptr, *producer = nullptr, *consumer = nullptr, *fence = nullptr;
	uint64_t required = 0, completed = 0;
};

extern std::atomic<uint64_t> active;
void Append(uint64_t token, unsigned frame, const Event &event, bool dependency);

inline void Record(const std::atomic<unsigned> &frame, const Event &event, bool dependency = false)
{
	const auto token = active.load(std::memory_order_relaxed);
	if (token && (!dependency || (token & 1)))
		Append(token, frame.load(std::memory_order_relaxed), event, dependency);
}

const char *Request(const DesktopProtocol::RenderDiagnostics &request, DesktopProtocol::RenderDiagnosticState &reply,
	uint32_t connection);
void Advance();
void Disconnect();

}
