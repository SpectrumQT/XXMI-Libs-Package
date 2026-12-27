#include "../../ThirdPartyLibs/nlohmann/json.hpp"
#include "Bindings.h"
#include "Analysis.h"
#include "../HackerDevice.h"
#include "../globals.h"

#include <array>
#include <fstream>

namespace DesktopAnalysis {

bool BindingBatch::reserve(size_t bytes)
{
	if (bytes <= remaining) {
		remaining -= bytes;
		return true;
	}
	if (remaining)
		Missing("binding metadata limit reached");
	remaining = 0;
	return false;
}

uint32_t BindingBatch::Layout(std::span<const D3D11_INPUT_ELEMENT_DESC> elements)
{
	if (elements.empty() || !remaining)
		return 0;
	std::vector<Element> layout;
	std::array<unsigned, 32> next{};
	size_t bytes = 96;
	for (const auto &e : elements) {
		if (!e.SemanticName || e.InputSlot >= next.size() || layout.size() >= 32 || strnlen(e.SemanticName, 257) > 256) {
			Missing("unsupported input layout");
			return 0;
		}
		unsigned size = dxgi_format_size(e.Format);
		unsigned offset = e.AlignedByteOffset;
		if (offset == D3D11_APPEND_ALIGNED_ELEMENT) {
			if (!size) {
				Missing("unknown aligned format");
				return 0;
			}
			unsigned align = (std::min)(size, 4u);
			offset = (next[e.InputSlot] + align - 1) / align * align;
		}
		next[e.InputSlot] = offset + size;
		layout.push_back({e.SemanticName, e.SemanticIndex, unsigned(e.Format), e.InputSlot, offset,
			e.InstanceDataStepRate, e.InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA});
		bytes += 224 + layout.back().name.size();
	}
	if (auto found = layouts.find(layout); found != layouts.end())
		return found->second;
	if (!reserve(bytes))
		return 0;
	auto id = uint32_t(layouts.size() + 1);
	layouts.emplace(std::move(layout), id);
	return id;
}

void BindingBatch::Add(BufferBinding row)
{
	if (reserve(256 + row.slot.size()))
		rows.push_back(std::move(row));
}

bool BindingBatch::Write(const std::wstring &path) const
{
	using nlohmann::json;
	std::ofstream file((path + L"\\bindings.jsonl").c_str(), std::ios::binary);
	size_t budget = 8 << 20;
	auto emit = [&](json &&data) {
		data["version"] = 1;
		auto line = data.dump();
		if (line.size() + 1 > budget)
			return false;
		budget -= line.size() + 1;
		file << line << '\n';
		return file.good();
	};
	for (const auto &[layout, id] : layouts) {
		auto elements = json::array();
		for (const auto &e : layout)
			elements.push_back({{"semantic", e.name}, {"index", e.index}, {"slot", e.slot},
				{"format", TexFormatStr(e.format)}, {"offset", e.offset}, {"step", e.step},
				{"class", e.instance ? "per-instance" : "per-vertex"}});
		if (!emit({{"layout", id}, {"elements", std::move(elements)}}))
			return false;
	}
	for (const auto &r : rows) {
		json row = {{"frame", r.frame}, {"draw", r.draw}, {"slot", r.slot}, {"kind", r.kind},
			{"bytes", r.bytes}, {"dump_offset", r.dump_offset}, {"source_offset", r.source_offset}};
		if (r.stride) row["stride"] = r.stride;
		if (r.layout) row["layout"] = r.layout;
		if (r.format) row["format"] = TexFormatStr(r.format);
		if (r.topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) row["topology"] = "trianglelist";
		if (r.topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) row["topology"] = "trianglestrip";
		if (r.space >= 0) row["space"] = r.space;
		if (r.binding >= 0) row["binding"] = r.binding;
		if (r.dynamic_offset >= 0) row["dynamic_offset"] = r.dynamic_offset;
		if (!emit(std::move(row)))
			return false;
	}
	file.close();
	return file.good();
}

}
