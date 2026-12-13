#pragma once

#include <windows.h>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ShaderCache {
enum class Kind : uint32_t { DX11, DX12, Vulkan, DXBC, DXIL, SPIRV };

struct Key {
	uint64_t source, environment, configuration, variant;
	uint32_t stage, source_size;
	bool operator==(const Key &) const = default;
};

class File {
	Kind kind;
	Key key;
	std::wstring path;
public:
	File(const wchar_t *directory, Kind kind, Key key);
	bool load(std::vector<BYTE> &code, std::vector<uint32_t> &groups, size_t candidates) const;
	bool save(std::span<const BYTE> code, std::span<const uint32_t> groups) const;
};
}
