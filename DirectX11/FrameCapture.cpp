#include "ShaderRecords.h"
#include "FrameCapture.h"
#include "desktop/Commands.h"
#include "desktop/Analysis.h"
#include "util.h"
#include "globals.h"
#include "HackerContext.h"
#include "dx12/PresentPass.h"
#include "dx12/DrawPath.h"
#include "vk/shim/VkShimBridge.h"
#include "dx12/ShimObjects.h"
#include "vk/VkScope.h"
#include "Overlay.h"
#include "dx12/FrameDump.h"

#include <DirectXTex.h>
#include <wincodec.h>
#include <algorithm>
#include <bit>
#include <format>
#include <optional>
#include <unordered_map>

using Options = FrameAnalysisOptions;
using Kind = CapturedBuffer::Kind;

struct CpuCapture final : CaptureReadback {
	std::vector<BYTE> bytes;
	std::span<BYTE> Map() override { return bytes; }
};

static std::optional<FrameCapture> capture;
static std::optional<Options> one_shot;
static std::vector<std::wstring> snapshots;
static unsigned idle_presents;
static constexpr unsigned max_idle_presents = 5;

FrameCapture *FrameCapture::Current()
{
	return capture ? &*capture : nullptr;
}

void HackerContext::FrameAnalysisTrigger(Options options)
{
	if (IsDx12ShimContext())
		FrameCapture::Trigger(options);
}

void HackerContext::FrameAnalysisDump(ID3D11Resource *resource, Options options, const wchar_t *target,
		DXGI_FORMAT format, UINT stride, UINT offset)
{
	if (G->analyse_frame && !DesktopAnalysis::Recording() && IsDx12ShimContext())
		FrameCapture::Open(VkInDrawScope() ? "Vulkan" : "D3D12").Command(resource, options, target, format, stride, offset);
}

void FrameCapture::Command(ID3D11Resource *resource, Options formats, const wchar_t *target,
		DXGI_FORMAT format, UINT stride, UINT offset)
{
	const auto saved = options;
	options = formats;
	if (!(options & Options::FMT_BUF_MASK)) {
		options |= Options::FMT_BUF_BIN;
		options |= Options::FMT_BUF_TXT;
	}
	auto name = std::format(L"{:06}.{:03}-{}", number, ++commands, target);
	auto *source = ShimResourceOf(resource);
	if (source->dimension == D3D11_RESOURCE_DIMENSION_BUFFER && offset < source->desc.Width &&
			(source->cpu_only || source->shadow_pending || (source->version && source->version == source->shadow_version))
			&& !source->readback_pending && !source->readback_lost && source->shadow.size() >= source->desc.Width) {
		ShimReadShadow(source);
		if (Reserve(source->desc.Width - offset)) {
			auto result = std::make_shared<CpuCapture>();
			result->bytes.assign(source->shadow.begin() + offset, source->shadow.begin() + source->desc.Width);
			Buffer(name, {Kind::Resource, -1, stride}, std::move(result));
		} else
			Missing(name, "buffer too large");
	} else if (VkInDrawScope())
		VkScopeDump(*this, resource, name, stride, offset);
	else
		Dx12DumpResource(*this, resource, name, format, stride, offset);
	options = saved;
}

void FrameCapture::Trigger(Options options)
{
	if (!G->analyse_frame || DesktopAnalysis::Recording())
		return;
	if (options & Options::PERSIST)
		G->cur_analyse_options = options;
	else
		one_shot = Options(one_shot.value_or(Options::INVALID) | options);
}

FrameCapture &FrameCapture::Open(const char *api)
{
	if (!capture) {
		auto &session = capture.emplace();
		session.path = G->ANALYSIS_PATH;
		Dx12FinishCaptureLog(false);
		wfopen_ensuring_access(&session.log, (session.path + L"\\log.txt").c_str(), L"w");
		if (session.log)
			fprintf(session.log, "%s: commands in recording order\n"
				"analyse_fingerprints=%d dhash_mip_size=%d dhash_allow_rehash=%d track_texture_subresources=%d\n\n",
				api, G->analyse_fingerprints, G->dhash_mip_size, G->dhash_allow_rehash, G->track_texture_subresources);
	}
	return *capture;
}

void FrameCapture::Mesh(DrawCallInfo &call, UINT slots, D3D11_PRIMITIVE_TOPOLOGY topology,
		std::span<const D3D11_INPUT_ELEMENT_DESC> elements,
		const std::function<std::shared_ptr<CaptureReadback>(const CapturedBuffer&)> &copy)
{
	auto mesh = std::make_shared<CapturedMesh>();
	mesh->call = call;
	mesh->topology = topology;
	if (call.IndexCount) {
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		auto *buffer = Dx12ScopeIndexBuffer(&format);
		auto hash = ScopeMeshHash(buffer, call, format, 0);
		if (log)
			fprintf(log, "       ib=%08x\n", hash);
		const bool vertex_text = (options & Options::DUMP_VB) && (options & Options::FMT_BUF_TXT);
		if (((options & Options::DUMP_IB) || vertex_text) && DesktopAnalysis::ReserveResource()) {
			CapturedBuffer desc{Kind::Index, -1, 0, format, mesh};
			Buffer(Name(L"ib", hash), desc, copy(desc));
		}
	}
	if (!elements.empty())
		mesh->layout = std::make_unique<HackerInputLayout>(nullptr, elements.data(), UINT(elements.size()), nullptr, 0);
	for (; slots; slots &= slots - 1) {
		int slot = std::countr_zero(slots);
		UINT stride = 0;
		auto *buffer = Dx12ScopeVertexBuffer(slot, &stride);
		auto hash = ScopeMeshHash(buffer, call, DXGI_FORMAT_UNKNOWN, stride);
		if (log)
			fprintf(log, "       vb%d=%08x\n", slot, hash);
		if ((options & Options::DUMP_VB) && DesktopAnalysis::ReserveResource()) {
			CapturedBuffer desc{Kind::Vertex, slot, stride, DXGI_FORMAT_UNKNOWN, mesh};
			Buffer(Name(L"vb" + std::to_wstring(slot), hash), desc, copy(desc));
		}
	}
}

FrameCapture &FrameCapture::Begin(const char *api, const void *commands, const DrawCallInfo &call, const UINT64 *hashes,
	bool mod, const std::string *entries)
{
	auto &session = Open(api);
	session.options = mod ? G->cur_analyse_options : one_shot.value_or(G->cur_analyse_options);
	if (!mod)
		one_shot.reset();
	if (!(session.options & Options::FMT_BUF_MASK) && (session.options & Options::DUMP_XB_MASK))
		session.options |= Options::FMT_BUF_TXT;
	session.frame = G->def_analyse_options & Options::HOLD ? G->analyse_frame_no : 0;
	++session.number;
	if (auto *passes = DesktopAnalysis::Passes())
		passes->Link(session.frame, session.number);
	const bool matched = DesktopAnalysis::Matches(session.number, hashes, DX12_STAGE_COUNT);
	if (!matched)
		session.options = Options::INVALID;
	else if (DesktopAnalysis::commands)
		DesktopAnalysis::commands->Link(session.frame, session.number, mod);
	session.suffix.clear();
	constexpr Dx12ShaderStage order[] = { DX12_STAGE_VS, DX12_STAGE_HS, DX12_STAGE_DS, DX12_STAGE_GS, DX12_STAGE_PS, DX12_STAGE_CS };
	for (auto stage : order) {
		if (hashes[stage]) {
			wchar_t name[32];
			swprintf_s(name, L"-%S=%016llx", dx12_stage_names[stage], hashes[stage]);
			session.suffix += name;
			if (matched && ShaderRecords::capture.load(std::memory_order_relaxed))
				ShaderRecords::Save(api, session.frame, session.number, hashes[stage],
					dx12_stage_names[stage], entries ? std::string_view(entries[stage]) : std::string_view{});
		}
	}
	if (auto *file = session.log) {
		if (session.frame)
			fprintf(file, "%u.", session.frame);
		fprintf(file, "%06u %s", session.number, mod ? "mod " : "");
		switch (call.type) {
		case DrawCall::Dispatch:
			fprintf(file, "Dispatch(ThreadGroupCountX:%u, ThreadGroupCountY:%u, ThreadGroupCountZ:%u)",
				call.ThreadGroupCountX, call.ThreadGroupCountY, call.ThreadGroupCountZ);
			break;
		case DrawCall::DrawIndexedInstanced:
		case DrawCall::DrawIndexed:
			fprintf(file, "DrawIndexedInstanced(IndexCountPerInstance:%u, InstanceCount:%u, StartIndexLocation:%u, "
				"BaseVertexLocation:%d, StartInstanceLocation:%u)", call.IndexCount, call.InstanceCount,
				call.FirstIndex, INT(call.FirstVertex), call.FirstInstance);
			break;
		case DrawCall::DrawIndexedInstancedIndirect:
			fputs("DrawIndexedInstancedIndirect", file);
			break;
		case DrawCall::DrawInstancedIndirect:
			fputs("DrawInstancedIndirect", file);
			break;
		case DrawCall::DispatchIndirect:
			fputs("DispatchIndirect", file);
			break;
		default:
			fprintf(file, "DrawInstanced(VertexCountPerInstance:%u, InstanceCount:%u, StartVertexLocation:%u, "
				"StartInstanceLocation:%u)", call.VertexCount, call.InstanceCount, call.FirstVertex, call.FirstInstance);
		}
		if (call.skip)
			fputs(" skipped", file);
		fprintf(file, " list=0x%p\n       %S\n", commands, session.suffix.empty() ? L"" : session.suffix.c_str() + 1);
	}
	return session;
}

FrameCapture *FrameCapture::RecordIssued(const char *api, const void *commands, const DrawCallInfo &call, const UINT64 *hashes,
	const std::string *entries)
{
	// Present may have closed the log while the caller waited for the shim lock.
	if (!G->analyse_frame)
		return nullptr;
	DesktopAnalysis::CommandScope trace(true);
	auto &session = Begin(api, commands, call, hashes, false, entries);
	if (DesktopAnalysis::commands)
		DesktopAnalysis::commands->Outcome("issued");
	return &session;
}

std::wstring FrameCapture::Name(const std::wstring &binding, uint32_t hash) const
{
	auto id = std::format(L"{:06}", number);
	if (frame)
		id = std::format(L"{}.{}", frame, id);
	auto stem = options & Options::FILENAME_REG ? binding + L"-" + id : id + L"-" + binding;
	if (hash)
		stem += std::format(L"={:08x}", hash);
	return stem + suffix;
}

bool FrameCapture::Reserve(UINT64 bytes)
{
	if (!DesktopAnalysis::Reserve(bytes))
		return false;
	constexpr UINT64 limit = 512ull << 20;
	if (bytes > limit - reserved) {
		if (log)
			fputs("       Readback budget exceeded (512 MiB per frame)\n", log);
		return false;
	}
	reserved += bytes;
	return true;
}

void FrameCapture::Missing(const std::wstring &name, const char *why)
{
	DesktopAnalysis::Missing(why);
	if (log)
		fprintf(log, "       %S: %s\n", name.c_str(), why);
	++missing;
}

void FrameCapture::Buffer(const std::wstring &name, CapturedBuffer desc, std::shared_ptr<CaptureReadback> data)
{
	if (!data)
		return Missing(name, "buffer range unavailable");
	outputs.push_back({name, std::move(desc), options, std::move(data)});
}

void FrameCapture::Image(const std::wstring &name, CapturedImage desc, std::shared_ptr<CaptureReadback> data)
{
	if (!data)
		return Missing(name, "image unavailable");
	outputs.push_back({name, desc, options, std::move(data)});
}

static bool write_buffer(const std::wstring &stem, const CapturedBuffer &desc, Options formats, std::span<BYTE> data)
{
	const auto size = UINT(data.size());
	if (formats & Options::FMT_BUF_BIN) {
		FILE *file = nullptr;
		wfopen_ensuring_access(&file, (stem + L".buf").c_str(), L"wb");
		if (!file)
			return false;
		auto written = fwrite(data.data(), 1, size, file);
		if (fclose(file) || written != size)
			return false;
		if (!(formats & Options::FMT_BUF_TXT))
			return true;
	}
	auto path = stem + L".txt";
	D3D11_MAPPED_SUBRESOURCE map{data.data()};
	if (desc.kind == Kind::Index) {
		const auto &mesh = *desc.mesh;
		return DumpIBTxt(path.c_str(), &map, size, desc.format, desc.offset, mesh.call.FirstIndex,
			mesh.call.IndexCount, mesh.topology);
	}
	if (desc.kind == Kind::Vertex) {
		const auto &mesh = *desc.mesh;
		return DumpVBTxt(path.c_str(), &map, size, desc.slot, desc.stride, desc.offset, mesh.call.FirstVertex,
			mesh.call.VertexCount, mesh.layout.get(), mesh.topology, &mesh.call);
	}
	const bool constant = desc.kind == Kind::Constant;
	return DumpBufferTxt(path.c_str(), &map, size, constant ? 'c' : '?', constant ? desc.slot : -1, desc.stride, desc.offset);
}

void FrameCapture::QueueBuffer(std::wstring stem, CapturedBuffer desc, Options formats, std::span<BYTE> data)
{
	try {
		DesktopAnalysis::QueueWrite(data.size(), [stem = std::move(stem), desc = std::move(desc), formats,
				bytes = std::vector<BYTE>(data.begin(), data.end())]() mutable {
			return write_buffer(stem, desc, formats, bytes);
		});
	} catch (const std::bad_alloc &) {
		DesktopAnalysis::Missing("buffer copy allocation failed");
	}
}

void FrameCapture::QueueImage(std::wstring stem, CapturedImage image, std::span<BYTE> data, std::vector<std::wstring> links)
{
	try {
		DesktopAnalysis::QueueWrite(data.size(), [path = stem + L".dds", image, links = std::move(links),
				bytes = std::vector<BYTE>(data.begin(), data.end())]() mutable {
			DirectX::Image source{image.width, image.height, image.format, image.row_pitch, bytes.size(), bytes.data()};
			if (FAILED(DirectX::SaveToDDSFile(source, DirectX::DDS_FLAGS_FORCE_DX10_EXT, path.c_str())))
				return false;
			bool saved = true;
			for (const auto &link : links)
				if (!CreateHardLinkW(link.c_str(), path.c_str(), nullptr))
					saved = false;
			return saved;
		});
	} catch (const std::bad_alloc &) {
		DesktopAnalysis::Missing("image copy allocation failed");
	}
}

static bool save_jpeg(const DirectX::Image &image, const wchar_t *filename);

void FrameCapture::Fingerprint(std::shared_ptr<FingerprintReadback> data)
{
	fpos_t pos;
	if (fgetpos(log, &pos) == 0) {
		fingerprints.emplace_back(pos, std::move(data));
		fprintf(log, "%*s", TextureHash::fingerprint_field_size, "");
	}
}

void FrameCapture::Flush()
{
	if (!fingerprints.empty()) {
		fpos_t end;
		if (fgetpos(log, &end) == 0) {
			for (auto &[pos, readback] : fingerprints) {
				auto field = readback->LogField();
				if (!field.empty() && fsetpos(log, &pos) == 0)
					fputs(field.c_str(), log);
			}
			fsetpos(log, &end);
		}
		fingerprints.clear();
	}

	std::unordered_multimap<size_t, Output*> written;
	for (auto &out : outputs) {
		auto data = out.readback->Map();
		if (data.empty()) {
			Missing(out.name, "no completed GPU copy");
			continue;
		}
		const auto stem = path + L"\\" + out.name;
		auto *buffer = std::get_if<CapturedBuffer>(&out.desc);
		if (buffer && buffer->kind == Kind::Index) {
			auto &call = buffer->mesh->call;
			if ((out.formats & Options::DUMP_VB) && (out.formats & Options::FMT_BUF_TXT))
				call.VertexCount = IndexedVertexCount(data, buffer->format, call);
			if (!(out.formats & Options::DUMP_IB))
				continue;
		}
		if (DesktopAnalysis::Active()) {
			if (buffer)
				QueueBuffer(stem, *buffer, out.formats, data);
			else
				QueueImage(stem, std::get<CapturedImage>(out.desc), data);
			continue;
		}
		if (buffer && !buffer->mesh) {
			auto key = std::hash<std::string_view>{}({reinterpret_cast<const char*>(data.data()), data.size()});
			auto [it, end] = written.equal_range(key);
			bool linked = false;
			for (; it != end; ++it) {
				auto &prior = *it->second;
				auto &other = std::get<CapturedBuffer>(prior.desc);
				if (prior.formats != out.formats || other.kind != buffer->kind || other.stride != buffer->stride ||
						(buffer->kind == Kind::Constant && other.slot != buffer->slot) ||
						!std::ranges::equal(data, prior.readback->Map()))
					continue;
				auto link = [&](const wchar_t *extension) {
					return CreateHardLinkW((stem + extension).c_str(), (path + L"\\" + prior.name + extension).c_str(), nullptr);
				};
				linked = (!(out.formats & Options::FMT_BUF_BIN) || link(L".buf")) &&
					(!(out.formats & Options::FMT_BUF_TXT) || link(L".txt"));
				break;
			}
			if (linked)
				continue;
			if (write_buffer(stem, *buffer, out.formats, data))
				written.emplace(key, &out);
			else
				Missing(out.name, "buffer write failed");
		} else if (buffer) {
			if (!write_buffer(stem, *buffer, out.formats, data))
				Missing(out.name, "buffer write failed");
		} else {
			auto &image = std::get<CapturedImage>(out.desc);
			DirectX::Image source{image.width, image.height, image.format, image.row_pitch, data.size(), data.data()};
			bool jpeg = out.formats & Options::FMT_2D_JPS;
			bool automatic = out.formats & Options::FMT_2D_AUTO;
			if (jpeg || automatic) {
				bool saved = save_jpeg(source, (stem + L".jpg").c_str());
				if (jpeg && !saved)
					Missing(out.name, "JPEG write failed");
				if ((saved || !automatic) && !(out.formats & Options::FMT_2D_DDS))
					continue;
			}
			if (FAILED(DirectX::SaveToDDSFile(source, DirectX::DDS_FLAGS_FORCE_DX10_EXT, (stem + L".dds").c_str())))
				Missing(out.name, "DDS write failed");
		}
	}
	outputs.clear();
	reserved = 0;
}

static void write_status(const char *message)
{
	FILE *file = nullptr;
	wfopen_ensuring_access(&file, (std::wstring(G->ANALYSIS_PATH) + L"\\capture_status.txt").c_str(), L"w");
	if (file) {
		fputs(message, file);
		fclose(file);
	}
}

void FrameCapture::Snapshot(const wchar_t *filename)
{
	snapshots.emplace_back(filename);
}

static bool save_jpeg(const DirectX::Image &image, const wchar_t *filename)
{
	if (!EnsureCOM())
		return false;
	DirectX::ScratchImage converted;
	const auto *rgb = &image;
	if (image.format != DXGI_FORMAT_R8G8B8A8_UNORM && image.format != DXGI_FORMAT_B8G8R8A8_UNORM) {
		if (FAILED(DirectX::Convert(image, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, converted)))
			return false;
		rgb = converted.GetImage(0, 0, 0);
	}
	return SUCCEEDED(DirectX::SaveToWICFile(*rgb, DirectX::WIC_FLAGS_NONE, GUID_ContainerFormatJpeg, filename));
}

void FrameCapture::BeforeOverlay()
{
	if (snapshots.empty())
		return;
	Microsoft::WRL::ComPtr<ID3D11Resource> back;
	back.Attach(Dx12ShimBackBuffer());
	auto *r = ShimResourceOf(back.Get());
	DirectX::ScratchImage captured;
	bool ready = false;
	if (r && r->desc.DepthOrArraySize == 1 && SUCCEEDED(captured.Initialize2D(r->desc.Format,
			r->desc.Width, r->desc.Height, 1, 1))) {
		if (r->vk)
			ready = VkShimReadPresentImage(r, captured.GetPixels(), captured.GetPixelsSize());
		else if (r->resource && r->present_queue)
			ready = Dx12ReadPresentImage(r, captured.GetPixels(), captured.GetImage(0, 0, 0)->rowPitch, captured.GetPixelsSize());
	}
	for (auto &name : snapshots)
		if (!ready || !save_jpeg(*captured.GetImage(0, 0, 0), name.c_str()))
			LogOverlayW(LOG_NOTICE, L"Unable to capture the back buffer for %ls\n", name.c_str());
	snapshots.clear();
}

void FrameCapture::Advance()
{
	if (!G->analyse_frame)
		return;
	// A D3D12 present can precede the first Vulkan command recorded after arming.
	if (!capture && ++idle_presents < max_idle_presents)
		return;
	if (DesktopAnalysis::Recording()) {
		DesktopAnalysis::Advance();
		idle_presents = 0;
		one_shot.reset();
		return;
	}
	if (!capture) {
		write_status("No draw or dispatch was recorded during the capture window.\n");
		LogOverlay(LOG_NOTICE, "Frame analysis: no draw or dispatch within %u presents\n", max_idle_presents);
	} else if (G->def_analyse_options & Options::HOLD) {
		++G->analyse_frame_no;
		return;
	}
	G->analyse_frame = false;
	ShaderRecords::SetCaptureDirectory(nullptr);
	idle_presents = 0;
	one_shot.reset();
}

void FrameCapture::Cancel()
{
	if (!capture)
		write_status("Frame analysis was aborted before a draw or dispatch was recorded.\n");
	G->analyse_frame = false;
	ShaderRecords::SetCaptureDirectory(nullptr);
	idle_presents = 0;
	one_shot.reset();
}

void FrameCapture::Presented()
{
	if (!capture) {
		Dx12FinishCaptureLog(true);
		return;
	}
	auto &session = *capture;
	// A D3D12 present can arrive while Vulkan is still recording the next frame.
	const bool active = G->analyse_frame && session.path == G->ANALYSIS_PATH;
	if (active && (!(G->def_analyse_options & Options::HOLD) || session.frame == G->analyse_frame_no))
		return;
	session.Flush();
	Dx12FlushCapture(session);
	if (active) {
		session.number = 0;
		return;
	}
	if (!session.log)
		DesktopAnalysis::LogClosed(false);
	Dx12EndCaptureLog(session.log);
	if (!DesktopAnalysis::Active())
		LogOverlayW(LOG_INFO, L"Frame analysis saved to %ls, %u resources unavailable\n", session.path.c_str(), session.missing);
	capture.reset();
}
