#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

struct ID3D11DeviceContext;

namespace DesktopAnalysis {
struct PassView {
	std::string slot;
	uint64_t resource;
	uint32_t width = 0, height = 0, format = 0, samples = 0, mip = 0, layer = 0, plane = 0;
	uint64_t offset = 0, bytes = 0;
	auto operator<=>(const PassView &) const = default;
};

struct PassDraw {
	uint32_t frame, draw, execution;
	uint64_t boundary = 0;
	bool partial = true, blended = false, fallback = false;
	std::vector<PassView> views;
	void Buffer(std::string slot, uint64_t resource, uint64_t offset, uint64_t bytes);
	void Context(ID3D11DeviceContext *context, bool compute);
};

class PassBatch {
	// Post commands can append mod draws before the original draw's outcome is known.
	std::deque<PassDraw> draws;
	std::vector<std::vector<uint32_t>> executions;
	std::map<std::string, uint32_t, std::less<>> paths;
	size_t remaining = 32 << 20;
public:
	uint32_t Begin();
	void Hit(const std::string &path);
	void Link(uint32_t frame, uint32_t draw);
	PassDraw *Current();
	bool Write(const std::wstring &path) const;
};

PassBatch *Passes();
extern thread_local uint32_t pass_execution;
}
