#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

struct ID3D12PipelineState;

namespace ShaderCache {
enum class Kind : uint32_t { DX11, DX12, Vulkan, DXBC, DXIL, SPIRV, Pipeline, VulkanPipeline, Evidence, Lod };

bool submit_worker(PTP_SIMPLE_CALLBACK callback);
uint64_t module_identity(HMODULE module);
uint64_t fxc_identity();
inline std::atomic<uint64_t> strict_build{};

inline std::atomic<uint64_t> disk_budget{512ull << 20}, memory_budget{128ull << 20};
inline std::atomic<uint64_t> retained_bytes{}, peak_retained{}, peak_queued{}, dropped{}, merged{}, evicted{};

struct WriteStats {
	std::atomic<uint64_t> ticks{}, writes{}, failures{};
};
inline WriteStats background[size_t(Kind::Lod) + 1];

struct Key {
	uint64_t source, environment, configuration, variant;
	uint32_t stage, source_size;
	bool operator==(const Key &) const = default;
};

struct Write;

class File {
	Kind kind;
	Key key;
	std::wstring path;
	uint64_t revision = 0;
public:
	File(const wchar_t *directory, Kind kind, Key key);
	static size_t max_payload_bytes();
	const std::wstring &filename() const { return path; }
	uint64_t file_id() const { return revision; }
	std::shared_ptr<Write> pending(std::vector<BYTE> &code) const;
	std::shared_ptr<Write> save_async(std::vector<BYTE> code, std::vector<uint32_t> groups = {},
		ID3D12PipelineState *pipeline = nullptr) const;
	bool load(std::vector<BYTE> &code, std::vector<uint32_t> &groups, size_t candidates);
	void discard() const;
	bool save(std::span<const BYTE> code, std::span<const uint32_t> groups) const;
};

struct Write {
	File file;
	std::atomic<bool> failed{};
	explicit Write(const File &file) : file(file) {}
};
}
