#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

struct D3D11_INPUT_ELEMENT_DESC;

namespace DesktopAnalysis {
constexpr uint32_t binding_option = 1u << 25;

struct BufferBinding {
	uint32_t frame, draw;
	std::string slot;
	const char *kind;
	uint64_t bytes = 0;
	uint64_t dump_offset = 0;
	uint64_t source_offset = 0;
	uint32_t stride = 0;
	uint32_t layout = 0;
	uint32_t format = 0;
	uint32_t topology = 0;
	int64_t space = -1, binding = -1, dynamic_offset = -1;
};

class BindingBatch {
	struct Element {
		std::string name;
		uint32_t index, format, slot, offset, step;
		bool instance;
		auto operator<=>(const Element &) const = default;
	};
	std::map<std::vector<Element>, uint32_t> layouts;
	std::vector<BufferBinding> rows;
	size_t remaining = 8 << 20;
	bool reserve(size_t bytes);
public:
	uint32_t Layout(std::span<const D3D11_INPUT_ELEMENT_DESC> elements);
	void Add(BufferBinding row);
	bool Write(const std::wstring &path) const;
};

BindingBatch *Bindings();
}
