#include "../../../../../DirectX11/desktop/RenderDiagnostics.h"
#include <cstdio>

uint32_t DesktopChannelConnection() { return 1; }

int main()
{
	using namespace DesktopProtocol;
	using namespace DesktopDiagnostics;
	RenderDiagnosticState start, result;
	if (Request({ DIAG_BEGIN, 1, DIAG_DEPENDENCIES, 120000 }, start, 1))
		return 1;
	std::atomic<unsigned> frame{1};
	for (unsigned i = 1; i <= 4355; ++i) {
		frame.store(i);
		if (i == 1)
			DesktopDiagnostics::Record(frame, {"queue", "wait_failed"});
		else if (i == 4 || i > 4100)
			DesktopDiagnostics::Record(frame, {"prepare", "pending_write"});
		else
			DesktopDiagnostics::Record(frame, {"dependency", "published"}, true);
	}
	RenderDiagnosticState summary;
	if (Request({ DIAG_QUERY, 1 }, summary, 1) || !summary.events.empty()) {
		fprintf(stderr, "Summary returned %zu events\n", summary.events.size());
		return 1;
	}
	if (Request({ DIAG_END, 1 }, result, 1) || result.failures != 257 || result.dependencies != 4098 ||
			!result.events.empty() || result.reasons.size() != 2)
		return 1;
	for (const auto &reason : result.reasons)
		if (reason.count != (reason.stage == "dependency" ? 4096 : 256))
			return 1;
	for (bool queues : {false, true}) {
		RenderDiagnostics query{ DIAG_QUERY, 1, 0, 0, 0, 127, queues };
		uint64_t expected = queues ? 5 : 4;
		for (;;) {
			RenderDiagnosticState page;
			if (Request(query, page, 1) || page.events.size() > query.limit ||
					(page.more && (page.events.size() != query.limit || page.next_after <= query.after)))
				return 1;
			for (const auto &event : page.events) {
				if (event.sequence != expected || event.frame != expected ||
						event.stage != (expected >= 5 && expected <= 4100 ? "dependency" : "prepare")) {
					fprintf(stderr, "Unexpected event at %llu\n", expected);
					return 1;
				}
				++expected;
			}
			if (!page.more) {
				if (page.next_after != 4355 || expected != (queues ? 4101 : 4356))
					return 1;
				break;
			}
			query.after = page.next_after;
		}
	}
	RenderDiagnosticState lod, page, queues;
	if (Request({DIAG_BEGIN, 2, DIAG_LOD, 5000}, lod, 1))
		return 1;
	DesktopDiagnostics::Record(frame, {"queue", "wait_failed"});
	RecordLod(45, {7, 8, {9}, 10, 11, 12}, "ambiguous", 2);
	if (Request({DIAG_QUERY, 2, 0, 0, 0, 1}, page, 1) || page.failures || page.dependencies != 1 ||
	    page.events.size() != 1 || page.events.front().lod.blend != 12 || page.events.front().lod.candidates != 2 ||
	    Request({DIAG_QUERY, 2, 0, 0, 0, 1, true}, queues, 1) || !queues.events.empty() || queues.next_after != 1)
		return 1;
}
