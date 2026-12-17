#include "RenderTrace.h"

namespace RenderTrace {
TRACELOGGING_DEFINE_PROVIDER(provider, "XXMI.Render",
	(0xd1bd9d26, 0x2fd1, 0x408a, 0x9e, 0xaa, 0x57, 0x0a, 0xb0, 0xe3, 0x46, 0x5c));

void attach()
{
	TraceLoggingRegister(provider);
}

void detach()
{
	TraceLoggingUnregister(provider);
}

void record(LONGLONG start, const char *operation, UINT64 id, UINT64 value, const char *result)
{
	if (!start)
		return;
	LARGE_INTEGER end, frequency;
	QueryPerformanceCounter(&end);
	QueryPerformanceFrequency(&frequency);
	TraceLoggingWrite(provider, "RenderSpan",
		TraceLoggingLevel(WINEVENT_LEVEL_INFO),
		TraceLoggingString(operation, "Operation"),
		TraceLoggingUInt64(id, "Object"),
		TraceLoggingUInt64(value, "Value"),
		TraceLoggingUInt64((end.QuadPart - start) * 1000000 / frequency.QuadPart, "DurationUs"),
		TraceLoggingString(result, "Result"));
}
}
