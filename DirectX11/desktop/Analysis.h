#pragma once

#include "Protocol.h"
#include "Bindings.h"
#include "Passes.h"
#include <functional>

class HackerDevice;
class FrameAnalysisContext;

namespace DesktopAnalysis {
const char *Hunting(HackerDevice *device, const DesktopProtocol::Hunt &command,
	DesktopProtocol::HuntState &reply, uint32_t connection);
void UpdateHunting(uint32_t connection);
void EndHunting();

const char *Analysis(HackerDevice *device, const DesktopProtocol::Analyse &command,
	DesktopProtocol::AnalysisState &reply, uint32_t connection);
void UpdateAnalysis(uint32_t connection);
void CancelAnalysis();
bool Start(const wchar_t *subdir, bool configured_directory);
bool Active();
bool Recording();
bool IncludesContext(const FrameAnalysisContext *context);
void Advance();
void LogClosed(bool success);
void QueueWrite(size_t bytes, std::move_only_function<bool()> write);
bool Matches(uint32_t draw, const uint64_t *hashes, size_t count);
bool Reserve(uint64_t bytes);
bool ReserveResource();
void Missing(const char *reason);
}
