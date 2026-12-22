#include "RasterCapture.h"

#include "Bridge.h"
#include "FrameDriver.h"
#include "ShimObjects.h"
#include "DrawPath.h"

#include <DirectXTex.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>

#include "../../ThirdPartyLibs/nlohmann/json.hpp"

extern HINSTANCE migoto_handle;

namespace Dx12RasterLog {
struct Readback {
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
};
}

namespace Dx12RasterLog::Capture {
namespace {
std::atomic<uint32_t> section_generation;
std::atomic<uint32_t> generation;
std::atomic<uint32_t> finished;
std::mutex submission_lock;
uint32_t submitted_frame, submissions;

// The presenter owns the pool. A queued screen holds its slot until the worker
// has read it. Only completed copies may cross to the worker.
std::array<std::shared_ptr<Readback>, 4> pool;
struct Pending {
	Screen screen;
	UINT64 fence;
};
std::deque<Pending> pending;
bool successor;

bool Copy(ShimResource &source, Readback &slot)
{
	if (!source.resource)
		return false;
	const auto desc = source.resource->GetDesc();
	if (desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1)
		return false;
	switch (desc.Format) {
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		break;
	default:
		return false;
	}
	const auto &layout = slot.layout.Footprint;
	if (!slot.resource || layout.Width != desc.Width || layout.Height != desc.Height || layout.Format != desc.Format) {
		auto *device = dx12_shim->device;
		UINT64 bytes;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
		device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
		if (!bytes || bytes > (64ull << 20))
			return false;
		slot.layout = footprint;
		D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
		D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
			DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
		if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(slot.resource.ReleaseAndGetAddressOf()))))
			return false;
	}
	D3D12_TEXTURE_COPY_LOCATION from{source.resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
	D3D12_TEXTURE_COPY_LOCATION to{slot.resource.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
	to.PlacedFootprint = slot.layout;
	Dx12ShimSetState(&source, D3D12_RESOURCE_STATE_COPY_SOURCE);
	Dx12ShimList()->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
	return true;
}
}

void Configure(uint32_t value, bool active)
{
	section_generation = value;
	SetSession(active ? value : 0);
}

void SetSession(uint32_t value)
{
	std::lock_guard lock(submission_lock);
	generation = value;
	submissions = 0;
}

void Submitted(const Batch &batch)
{
	if (!generation)
		return;
	std::lock_guard lock(submission_lock);
	if (generation != batch.generation || finished == batch.generation)
		return;
	if (submitted_frame != batch.frame) {
		submitted_frame = batch.frame;
		submissions = 0;
	}
	++submissions;
}

void Reset()
{
	for (auto &copy : pending)
		if (copy.fence && !Dx12ShimFenceReached(copy.fence))
			Dx12ShimDeferRelease(copy.screen.pixels->resource.Get());
	pending.clear();
	pool = {};
	successor = false;
}

void Present(FramePresenter &presenter)
{
	const auto config = generation.load();
	if (!config || finished == config || !enabled || dx12_mods_disabled) {
		if (!pending.empty() || pool.front())
			Reset();
		return;
	}

	while (!pending.empty()) {
		auto &copy = pending.front();
		if (copy.fence && !Dx12ShimFenceReached(copy.fence))
			break;
		if (copy.fence && Dx12ShimSubmissionDiscarded(copy.fence))
			copy.screen.pixels.reset();
		if (copy.screen.generation == config)
			Write(std::move(copy.screen));
		pending.pop_front();
	}

	const UINT frame = dx12_frame;
	UINT count = 0;
	{
		std::lock_guard lock(submission_lock);
		if (submitted_frame == frame)
			count = std::exchange(submissions, 0);
	}
	if (!count && !successor)
		return;
	successor = count != 0;
	if (pending.size() >= 8)
		return;
	auto &copy = pending.emplace_back(Screen{config, frame, count}, 0);
	for (auto &slot : pool) {
		if (slot.use_count() > 1)
			continue;
		if (!slot)
			slot = std::make_shared<Readback>();
		Microsoft::WRL::ComPtr<ID3D11Resource> buffer;
		buffer.Attach(presenter.back_buffer());
		if (buffer && Copy(*ShimResourceOf(buffer.Get()), *slot)) {
			copy.screen.pixels = slot;
			copy.fence = Dx12ShimPendingFence();
		}
		break;
	}
}

namespace {
using nlohmann::json;
namespace fs = std::filesystem;

struct Image {
	UINT width = 0, height = 0;
	std::vector<uint32_t> pixels;
	std::string file;
};

Image Thumbnail(const Readback &copy)
{
	const auto &src = copy.layout.Footprint;
	const double scale = (std::min)({1.0, 640.0 / src.Width, 360.0 / src.Height});
	Image image{(std::max)(1u, UINT(src.Width * scale)), (std::max)(1u, UINT(src.Height * scale))};
	image.pixels.resize(image.width * image.height);
	BYTE *data;
	if (FAILED(copy.resource->Map(0, nullptr, reinterpret_cast<void **>(&data))))
		return {};
	const bool bgra = src.Format == DXGI_FORMAT_B8G8R8A8_UNORM || src.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	for (UINT y = 0; y < image.height; ++y) {
		const auto *row = reinterpret_cast<const UINT *>(data + copy.layout.Offset + (y * src.Height / image.height) * src.RowPitch);
		auto *out = image.pixels.data() + y * image.width;
		for (UINT x = 0; x < image.width; ++x) {
			UINT column = x * src.Width / image.width;
			UINT rgb;
			if (src.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
				using namespace DirectX;
				using namespace DirectX::PackedVector;
				XMUBYTEN4 color;
				XMStoreUByteN4(&color, XMColorRGBToSRGB(XMLoadHalf4(reinterpret_cast<const XMHALF4 *>(row) + column)));
				rgb = color.v;
			} else {
				rgb = row[column];
				if (bgra)
					rgb = ((rgb & 255) << 16) | (rgb & 0xff00) | ((rgb >> 16) & 255);
				else if (src.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
					rgb = ((rgb >> 2) & 255) | ((rgb >> 4) & 0xff00) | ((rgb >> 6) & 0xff0000);
			}
			out[x] = rgb | 0xff000000;
		}
	}
	D3D12_RANGE written{};
	copy.resource->Unmap(0, &written);
	return image;
}

struct Counts {
	UINT native = 0, replaced = 0, unobserved = 0, unprepared = 0, textures = 0, failures = 0;

	void Add(const Counts &other)
	{
		native += other.native;
		replaced += other.replaced;
		unobserved += other.unobserved;
		unprepared += other.unprepared;
		textures += other.textures;
		failures += other.failures;
	}

	json Report() const
	{
		return {{"native", native}, {"private", replaced}, {"unobserved", unobserved},
			{"not_prepared", unprepared}, {"texture_failures", textures}, {"build_failures", failures}};
	}
};

struct Frame {
	UINT frame = 0, received = 0;
	std::optional<UINT> expected;
	Image image;
	Counts draws;
	std::map<UINT, Counts> totals;
	std::set<UINT> owners;
	std::set<std::string> reasons;
	bool active_native = false;
	json submissions = json::array();
};

bool Changed(const Image &before, const Image &current)
{
	if (before.pixels.empty() || before.width != current.width || before.height != current.height)
		return false;
	size_t changed = 0;
	for (size_t i = 0; i < current.pixels.size(); i += 4) {
		const auto *a = reinterpret_cast<const BYTE *>(&before.pixels[i]);
		const auto *b = reinterpret_cast<const BYTE *>(&current.pixels[i]);
		if (abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2]) > 120)
			++changed;
	}
	return changed * 4 > current.pixels.size() / 10;
}

// INI sections belong to the configuration and survive automatic session restarts.
UINT paths_generation;
std::map<UINT, std::set<std::string>> paths;

struct Session {
	UINT config = 0, events = 0, images = 0, missing = 0, incomplete = 0, late = 0, consecutive = 0;
	fs::path directory;
	std::map<UINT, Counts> totals;
	std::map<UINT, Frame> frames;
	std::map<std::string, UINT> last;
	Frame previous;
	std::set<UINT> observed_owners;
	UINT owner_since = 0, samples = 0;
	bool pending_owner = false, sampled_owner = false;
	bool started = false;

	bool Open()
	{
		if (started)
			return !directory.empty();
		started = true;
		wchar_t module[MAX_PATH];
		const DWORD length = GetModuleFileNameW(migoto_handle, module, MAX_PATH);
		if (!length || length >= MAX_PATH)
			return false;
		FILETIME now;
		GetSystemTimeAsFileTime(&now);
		auto name = std::to_string((UINT64(now.dwHighDateTime) << 32) | now.dwLowDateTime) + "-" +
			std::to_string(GetCurrentProcessId()) + "-" + std::to_string(config);
		auto path = fs::path(module).parent_path() / "dx12_diagnostics" / name;
		std::error_code error;
		if (!fs::create_directories(path / "frames", error))
			return false;
		directory = std::move(path);
		return true;
	}

	json Save(Frame &sample)
	{
		auto &image = sample.image;
		if (image.pixels.empty())
			return nullptr;
		if (image.file.empty()) {
			if (images >= 96)
				return nullptr;
			auto file = "frames/" + std::to_string(sample.frame) + ".png";
			DirectX::Image view{image.width, image.height, DXGI_FORMAT_R8G8B8A8_UNORM,
				image.width * 4, image.pixels.size() * 4, reinterpret_cast<BYTE *>(image.pixels.data())};
			auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			const auto result = DirectX::SaveToWICFile(view, DirectX::WIC_FLAGS_NONE,
				DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), (directory / file).c_str());
			if (SUCCEEDED(com))
				CoUninitialize();
			if (FAILED(result))
				return nullptr;
			++images;
			image.file = std::move(file);
		}
		return {{"frame", sample.frame}, {"file", image.file}};
	}

	void Summary(UINT frame)
	{
		json owners = json::array();
		for (auto &[owner, counts] : totals) {
			auto entry = counts.Report();
			entry["owner"] = owner;
			entry["paths"] = paths_generation == section_generation ? json(paths[owner]) : json::array();
			owners.push_back(std::move(entry));
		}
		json summary = {{"generation", config}, {"last_frame", frame}, {"events", events}, {"images", images},
			{"missing_images", missing}, {"incomplete_frames", incomplete}, {"late_batches", late},
			{"owners", std::move(owners)}};
		auto temp = directory / "summary.tmp";
		std::ofstream stream(temp);
		stream << summary.dump(2, ' ', false, json::error_handler_t::replace);
		stream.close();
		if (stream)
			MoveFileExW(temp.c_str(), (directory / "summary.json").c_str(), MOVEFILE_REPLACE_EXISTING);
	}

	void Finish(Frame &current, Frame *next)
	{
		const UINT frame = current.frame;
		if (!Open()) {
			finished = config;
			return;
		}
		for (const auto &[owner, counts] : current.totals)
			totals[owner].Add(counts);
		if (current.image.pixels.empty())
			++missing;
		const bool complete = current.expected == current.received;
		const bool adjacent = previous.expected && previous.frame + 1 == frame;
		const bool comparable = adjacent && complete && previous.expected == previous.received;
		auto &draws = current.draws;
		std::vector<std::string> triggers;
		auto trigger = [&](const char *key, UINT interval) {
			auto found = last.find(key);
			if (found == last.end() || frame - found->second >= interval) {
				last[key] = frame;
				triggers.emplace_back(key);
			}
		};
		if (!complete) {
			++incomplete;
			trigger("incomplete", 300);
		}
		if (current.received) {
			// Build-only and generated frames can alternate with character draws.
			if (!current.owners.empty() && current.owners != observed_owners) {
				observed_owners = current.owners;
				owner_since = frame;
				pending_owner = true;
				sampled_owner = false;
			}
			if (draws.native && draws.replaced)
				trigger("mixed", 60);
			const bool inactive_only = current.reasons.size() == 1 && current.reasons.contains("mod_inactive");
			if (draws.failures || (!inactive_only && (draws.unprepared || !current.reasons.empty())))
				trigger("fallback", 60);
			if (inactive_only && comparable && current.owners == previous.owners && previous.draws.replaced && !draws.replaced)
				trigger("became_inactive", 60);
			if (draws.textures)
				trigger("texture", 60);
			if (comparable && current.owners == previous.owners) {
				if (previous.draws.replaced && draws.native && !draws.replaced && !previous.draws.native)
					trigger("to_native", 30);
				else if (previous.draws.native && draws.replaced && !draws.native && !previous.draws.replaced)
					trigger("to_private", 30);
				else if ((draws.replaced || draws.native) && draws.native == previous.draws.native &&
						draws.replaced == previous.draws.replaced && Changed(previous.image, current.image))
					trigger("visual_change", 300);
			}
		}
		if (!comparable || previous.owners != current.owners)
			consecutive = 0;
		consecutive = current.active_native && complete ? consecutive + 1 : 0;
		if (consecutive >= 3)
			trigger("active_native", 120);

		const bool incident = !triggers.empty();
		if (!current.owners.empty() && frame - owner_since >= 12 && samples < 44 && !current.image.pixels.empty()) {
			if (pending_owner) {
				triggers.emplace_back("owners_changed");
				pending_owner = false;
				last["sample"] = frame;
			} else if (!sampled_owner && frame - last["sample"] >= 600) {
				triggers.emplace_back("sample");
				sampled_owner = true;
			}
		}
		if (!triggers.empty()) {
			if (!incident)
				++samples;
			json event = {{"frame", frame}, {"generation", config}, {"triggers", triggers},
				{"owners", current.owners}, {"counts", draws.Report()}, {"reasons", current.reasons},
				{"submissions", current.submissions}, {"complete", complete},
				{"current", Save(current)}, {"before", incident && adjacent ? Save(previous) : json(nullptr)},
				{"after", incident && next && next->frame == frame + 1 ? Save(*next) : json(nullptr)}};
			std::ofstream stream(directory / "timeline.jsonl", std::ios::app);
			stream << event.dump(-1, ' ', false, json::error_handler_t::replace) << '\n';
			stream.close();
			if (stream)
				++events;
			if (!stream || events >= 64 || images >= 96)
				finished = config;
			Summary(frame);
		} else if (frame % 120 == 0)
			Summary(frame);
	}

	void Drain()
	{
		while (!frames.empty() && finished != config) {
			auto it = frames.begin();
			auto &current = it->second;
			auto next = std::next(it);
			const bool expired = frames.rbegin()->first - it->first >= 8;
			if (!expired && (current.expected != current.received || next == frames.end() || !next->second.expected))
				break;
			Finish(current, next == frames.end() ? nullptr : &next->second);
			previous = std::move(current);
			frames.erase(it);
		}
	}
};

Session session;

bool Active(UINT config)
{
	if (!config || config != generation || finished == config)
		return false;
	if (session.config != config) {
		session = {};
		session.config = config;
	}
	return true;
}
}

void Observe(const Section &section)
{
	if (!section.generation || section.generation != section_generation)
		return;
	if (paths_generation != section.generation) {
		paths.clear();
		paths_generation = section.generation;
	}
	paths[section.owner].insert(section.path);
}

void Observe(const Batch &batch)
{
	if (!batch.order || !Active(batch.generation))
		return;
	if (session.started && batch.frame <= session.previous.frame) {
		++session.late;
		return;
	}
	auto &frame = session.frames.try_emplace(batch.frame, batch.frame).first->second;
	++frame.received;
	if (frame.submissions.size() < 64)
		frame.submissions.push_back({{"order", batch.order}, {"index", batch.index}, {"record", batch.record}});
	for (auto &build : batch.builds) {
		if (build.failure) {
			frame.reasons.insert(build.failure);
			++frame.draws.failures;
			++frame.totals[build.owner].failures;
		}
	}
	for (auto &draw : batch.draws) {
		const Candidate *match = nullptr;
		for (auto &candidate : draw.candidates) {
			if (draw.source && candidate.source == draw.source) {
				match = &candidate;
				break;
			}
		}
		if (!match && !draw.source && draw.candidates.size() == 1)
			match = &draw.candidates.front();
		if (match) {
			frame.owners.insert(match->owner);
			frame.active_native |= match->active.value_or(false) && draw.native.value_or(false);
		}
		auto count = [&](UINT Counts::*field) {
			++(frame.draws.*field);
			if (match)
				++(frame.totals[match->owner].*field);
		};
		count(!draw.prepared ? &Counts::unprepared : !draw.native ? &Counts::unobserved :
			*draw.native ? &Counts::native : &Counts::replaced);
		const auto reason = draw.prepared ? draw.binding.reason : draw.fallback;
		if (reason)
			frame.reasons.insert(reason);
		for (auto &texture : draw.textures)
			if (!strcmp(texture.status, "stale_view") || !strcmp(texture.status, "unavailable"))
				count(&Counts::textures);
	}
	session.Drain();
}

void Observe(Screen &screen)
{
	if (!Active(screen.generation) || (session.started && screen.frame <= session.previous.frame))
		return;
	auto &frame = session.frames.try_emplace(screen.frame, screen.frame).first->second;
	frame.expected = screen.submissions;
	if (screen.pixels) {
		frame.image = Thumbnail(*screen.pixels);
		screen.pixels.reset();
	}
	session.Drain();
}
}
