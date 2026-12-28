#pragma once

#include "DrawCallInfo.h"
#include "HackerInputLayout.h"

#include <cstdio>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

enum class FrameAnalysisOptions;

struct CapturedMesh {
	DrawCallInfo call;
	D3D11_PRIMITIVE_TOPOLOGY topology{};
	std::unique_ptr<HackerInputLayout> layout;
};

struct CapturedBuffer {
	enum class Kind { Index, Vertex, Constant, Resource };
	Kind kind;
	int slot = -1;
	UINT stride = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	std::shared_ptr<CapturedMesh> mesh;
	UINT offset = 0;
};

struct CapturedImage {
	DXGI_FORMAT format;
	UINT width, height;
	size_t row_pitch;
};

class CaptureReadback {
public:
	virtual ~CaptureReadback() = default;
	virtual std::span<BYTE> Map() = 0;
};

class FingerprintReadback {
public:
	virtual ~FingerprintReadback() = default;
	virtual std::string LogField() = 0;
};

class FrameCapture {
public:
	static void QueueBuffer(std::wstring stem, CapturedBuffer desc, FrameAnalysisOptions formats, std::span<BYTE> data);
	static void QueueImage(std::wstring stem, CapturedImage image, std::span<BYTE> data, std::vector<std::wstring> links = {});
	static void Snapshot(const wchar_t *filename);
	static void BeforeOverlay();
	static void Advance();
	static void Presented();
	static void Cancel();
	static void Trigger(FrameAnalysisOptions options);
	static FrameCapture &Begin(const char *api, const void *commands, const DrawCallInfo &call, const UINT64 *hashes,
		bool mod = false, const std::string *entries = nullptr);
	static FrameCapture *RecordIssued(const char *api, const void *commands, const DrawCallInfo &call, const UINT64 *hashes,
		const std::string *entries = nullptr);
	static FrameCapture *Current();
	static FrameCapture &Open(const char *api);
	void Command(ID3D11Resource *resource, FrameAnalysisOptions formats, const wchar_t *target, DXGI_FORMAT format, UINT stride, UINT offset);
	void Mesh(DrawCallInfo &call, UINT slots, D3D11_PRIMITIVE_TOPOLOGY topology,
		std::span<const D3D11_INPUT_ELEMENT_DESC> elements,
		const std::function<std::shared_ptr<CaptureReadback>(const CapturedBuffer&)> &copy);

	FILE *log = nullptr;
	std::wstring path;
	FrameAnalysisOptions options{};
	UINT frame = 0;
	UINT number = 0;
	std::wstring Name(const std::wstring &binding, uint32_t hash = 0) const;
	void Buffer(const std::wstring &name, CapturedBuffer desc, std::shared_ptr<CaptureReadback> data);
	void Fingerprint(std::shared_ptr<FingerprintReadback> data);
	void Image(const std::wstring &name, CapturedImage desc, std::shared_ptr<CaptureReadback> data);
	bool Reserve(UINT64 bytes);
	void Missing(const std::wstring &name, const char *why);

private:
	std::wstring suffix;
	UINT missing = 0;
	UINT commands = 0;
	UINT64 reserved = 0;
	struct Output {
		std::wstring name;
		std::variant<CapturedBuffer, CapturedImage> desc;
		FrameAnalysisOptions formats;
		std::shared_ptr<CaptureReadback> readback;
	};
	std::vector<Output> outputs;
	std::vector<std::pair<fpos_t, std::shared_ptr<FingerprintReadback>>> fingerprints;
	void Flush();
};

UINT IndexedVertexCount(std::span<const BYTE> data, DXGI_FORMAT format, const DrawCallInfo &call);
bool DumpBufferTxt(const wchar_t *filename, D3D11_MAPPED_SUBRESOURCE *map,
		UINT size, char type, int idx, UINT stride, UINT offset);
bool DumpVBTxt(const wchar_t *filename, D3D11_MAPPED_SUBRESOURCE *map,
		UINT size, int slot, UINT stride, UINT offset, UINT first, UINT count, HackerInputLayout *layout,
		D3D11_PRIMITIVE_TOPOLOGY topology, const DrawCallInfo *call_info);
bool DumpIBTxt(const wchar_t *filename, D3D11_MAPPED_SUBRESOURCE *map,
		UINT size, DXGI_FORMAT format, UINT offset, UINT first, UINT count, D3D11_PRIMITIVE_TOPOLOGY topology);
