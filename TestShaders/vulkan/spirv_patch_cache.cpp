#include <cstdio>
#include <filesystem>
#include <cstdlib>

#include "spirv_patch_cache_fixture.h"
#include "DirectX11/vk/SpirvPatchCache.h"
#include "DirectX11/vk/VkPipelineCache.h"

static CacheTestGlobals settings = {};
CacheTestGlobals *G = &settings;
const char *const dx12_stage_names[DX12_STAGE_COUNT] = { "vs", "ps", "gs", "hs", "ds", "cs" };

uint64_t SpirvToolsIdentity() { return 0x12345678; }
void VkDumpNote(const char *, ...) {}

static void require(bool condition, const char *message)
{
	if (!condition) {
		std::fprintf(stderr, "FAIL: %s (Win32 error %lu)\n", message, GetLastError());
		std::exit(1);
	}
}

static void save(const SpirvPatchCacheKey &key, SpirvPatchOutcome outcome, const SpirvPatched &patched)
{
	SpirvPatchCache cache(key);
	cache.file.save(cache.encode(outcome, patched), {});
}

static void require_rejected(const SpirvPatchCacheKey &key, const char *message)
{
	SpirvPatchOutcome outcome;
	SpirvPatched patched;
	if (SpirvPatchCache(key).load(&outcome, &patched)) {
		std::fprintf(stderr, "FAIL: %s\n", message);
		std::exit(2);
	}
}

static void require_round_trip(const SpirvPatchCacheKey &key, const SpirvPatched &expected)
{
	SpirvPatchOutcome outcome = SpirvPatchOutcome::FAILED;
	SpirvPatched patched;
	save(key, SpirvPatchOutcome::PATCHED, expected);
	require(SpirvPatchCache(key).load(&outcome, &patched), "saved cache must load");
	require(outcome == SpirvPatchOutcome::PATCHED && patched.groups == expected.groups,
		"outcome and group names must round-trip");
	require(patched.code == expected.code && patched.set_words == expected.set_words,
		"code and descriptor-set offsets must round-trip");
	require(patched.declarations == expected.declarations, "declarations must round-trip");
}

static void invalid_cache_path(const wchar_t *, const wchar_t *, const wchar_t *, unsigned, uintptr_t)
{
	require(false, "long cache paths must not invoke the invalid-parameter handler");
}

static void remove_folders(const wchar_t *file, const std::wstring &root)
{
	for (auto path = std::filesystem::path(file).parent_path(); !std::filesystem::equivalent(path, root); path = path.parent_path())
		require(RemoveDirectoryW(path.c_str()) != 0, "cache subdirectory must be empty");
}

static void require_long_paths(const SpirvPatchCacheKey &key, const SpirvPatched &expected, const wchar_t *cached_path)
{
	std::wstring original = settings.SHADER_CACHE_PATH;
	auto suffix = wcslen(cached_path) - original.size();
	require(original.size() + 1 + suffix < MAX_PATH - 2, "fixture root must leave room for a long path");
	auto previous = _set_invalid_parameter_handler(invalid_cache_path);
	for (size_t length : { MAX_PATH - 2 - suffix, size_t(MAX_PATH - 1) }) {
		std::wstring directory = original + L"\\";
		directory.resize(length, L'x');
		require(wcscpy_s(settings.SHADER_CACHE_PATH, directory.c_str()) == 0, "set long cache directory");
		require_round_trip(key, expected);

		SpirvPatchCache readable(key);
		const auto &path = readable.file.filename();
		HANDLE blocker = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		require(blocker != INVALID_HANDLE_VALUE, "block replacement at long path");
		save(key, SpirvPatchOutcome::NO_MATCH, SpirvPatched());
		require(CloseHandle(blocker), "release replacement blocker");
		SpirvPatchOutcome outcome;
		SpirvPatched patched;
		require(readable.load(&outcome, &patched) && outcome == SpirvPatchOutcome::PATCHED
			&& patched.code == expected.code && patched.groups == expected.groups, "failed save must preserve the existing cache");
		readable.drop();
		require(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES, "long cache path must remain deletable");
		auto root = std::filesystem::path(path).parent_path().parent_path().parent_path();
		require(DeleteFileW((root / L"xxmi-usage").c_str()), "remove long path ledger");
		remove_folders(path.c_str(), directory);
		require(RemoveDirectoryW(directory.c_str()), "long path save must leave no temporary files");
	}
	_set_invalid_parameter_handler(previous);
	require(wcscpy_s(settings.SHADER_CACHE_PATH, original.c_str()) == 0, "restore cache directory");
	std::puts("PASS: long temporary and final paths support round-trip, failed replacement and deletion");
}

static PTP_SIMPLE_CALLBACK pending_write;
static HANDLE write_done;

namespace ShaderCache {
static bool defer_write(PTP_SIMPLE_CALLBACK callback)
{
	require(!pending_write, "only one pipeline cache write may be queued");
	pending_write = callback;
	return true;
}
}

#define submit_worker defer_write
#include "DirectX11/vk/VkPipelineCache.cpp"
#undef submit_worker

namespace {
void run_write(const char *message)
{
	require(pending_write, message);
	require(ShaderCache::submit_worker([](PTP_CALLBACK_INSTANCE instance, void *module) {
		SetEventWhenCallbackReturns(instance, write_done);
		pending_write(instance, module);
	}), "start pipeline cache worker");
	require(WaitForSingleObject(write_done, 5000) == WAIT_OBJECT_0, "finish pipeline cache worker");
	pending_write = nullptr;
}

struct PipelineData {
	VkPipelineCacheHeaderVersionOne header;
	uint32_t payload;
};
const PipelineData blob{{sizeof(VkPipelineCacheHeaderVersionOne), VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 1, 2}, 17};
bool reject_data;
unsigned snapshot_queries;
VkResult snapshot_result = VK_SUCCESS;
std::vector<size_t> initial_sizes;

VkResult VKAPI_CALL create_cache(VkDevice, const VkPipelineCacheCreateInfo *info, const VkAllocationCallbacks *, VkPipelineCache *cache)
{
	initial_sizes.push_back(info->initialDataSize);
	if (info->initialDataSize) {
		require(info->initialDataSize == sizeof(blob) && !memcmp(info->pInitialData, &blob, sizeof(blob)), "driver data must round-trip");
		if (reject_data)
			return VK_ERROR_INITIALIZATION_FAILED;
	}
	*cache = (VkPipelineCache)1;
	return VK_SUCCESS;
}

VkResult VKAPI_CALL get_data(VkDevice, VkPipelineCache, size_t *size, void *data)
{
	if (!data)
		++snapshot_queries;
	else {
		if (snapshot_result != VK_SUCCESS)
			return snapshot_result;
		require(*size >= sizeof(blob), "pipeline cache capacity");
		memcpy(data, &blob, sizeof(blob));
	}
	*size = sizeof(blob);
	return VK_SUCCESS;
}

void VKAPI_CALL destroy_cache(VkDevice, VkPipelineCache, const VkAllocationCallbacks *) {}

PFN_vkVoidFunction VKAPI_CALL device_function(VkDevice, const char *name)
{
	if (!strcmp(name, "vkCreatePipelineCache")) return (PFN_vkVoidFunction)create_cache;
	if (!strcmp(name, "vkGetPipelineCacheData")) return (PFN_vkVoidFunction)get_data;
	if (!strcmp(name, "vkDestroyPipelineCache")) return (PFN_vkVoidFunction)destroy_cache;
	return nullptr;
}

void check_pipeline_cache(const wchar_t *directory)
{
	VkPhysicalDeviceProperties props{};
	props.vendorID = 1;
	props.deviceID = 2;
	auto device = (VkDevice)1;
	auto &cache = vk_mod_pipeline_cache;
	auto create = [](VkDevice, VkPipelineCache active, uint32_t, const auto *, const VkAllocationCallbacks *, VkPipeline *out) {
		*out = (VkPipeline)active;
		return VK_SUCCESS;
	};
	VkPipeline pipeline{};
	write_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	require(write_done, "create worker completion event");
	cache.attach(device, device_function, props);
	cache.configure((std::filesystem::path(directory) / L"previous").c_str());
	cache.create(create, device, VkComputePipelineCreateInfo{}, &pipeline);
	require(pipeline != VK_NULL_HANDLE, "mod pipeline must receive the device cache");
	cache.present(0);
	initial_sizes.clear();
	cache.configure(directory);
	VkPipelineCreateFlags2CreateInfoKHR flags{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, &flags};
	VkGraphicsPipelineCreateInfo graphics{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
	cache.create(create, device, graphics, &pipeline);
	require(pipeline != VK_NULL_HANDLE, "ordinary graphics variants must use the cache");
	flags.flags = 0x80000000ULL; // VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR
	cache.create(create, device, graphics, &pipeline);
	require(!pipeline, "pipeline binary capture requires a null cache");

	run_write("queue a write before changing the cache directory");
	require(!snapshot_queries, "a stale worker must not read the replacement cache");
	snapshot_result = VK_INCOMPLETE;
	cache.present(1);
	run_write("schedule the replacement cache on the next frame");
	snapshot_result = VK_SUCCESS;
	auto root = std::filesystem::path(directory) / L"Shaders/v2";
	std::filesystem::create_directories(root);
	HANDLE blocker = CreateFileW((root / L"xxmi-usage").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
	require(blocker != INVALID_HANDLE_VALUE, "block pipeline cache publication");
	cache.present(301);
	run_write("retry incomplete snapshot without another pipeline");
	cache.present(601);
	require(!pending_write, "consecutive failures must delay the next snapshot");
	cache.present(901);
	run_write("retry after the longer delay");
	CloseHandle(blocker);
	cache.detach(false);

	cache.attach(device, device_function, props);
	reject_data = true;
	cache.configure(directory);
	require(initial_sizes == std::vector<size_t>{0, sizeof(blob), 0},
		"retry blocked publication at shutdown and fall back to an empty cache on driver rejection");
	cache.create(create, device, VkComputePipelineCreateInfo{}, &pipeline);
	require(pipeline != VK_NULL_HANDLE, "retry must leave a usable cache");
	cache.configure(nullptr);
	cache.create(create, device, VkComputePipelineCreateInfo{}, &pipeline);
	require(!pipeline, "reload must disable the pipeline cache");
	cache.detach(false);

	props.driverVersion++;
	initial_sizes.clear();
	reject_data = false;
	cache.attach(device, device_function, props);
	cache.configure(directory);
	auto budget = ShaderCache::disk_budget.exchange(sizeof(blob));
	cache.create(create, device, VkComputePipelineCreateInfo{}, &pipeline);
	cache.present(1);
	run_write("query oversized pipeline data");
	ShaderCache::disk_budget = budget;
	cache.configure(directory);
	cache.present(301);
	run_write("resume after increasing the budget without a new pipeline");
	cache.detach(false);
	cache.attach(device, device_function, props);
	cache.configure(directory);
	require(initial_sizes == std::vector<size_t>{0, sizeof(blob)}, "save deferred data under the new budget");

	ShaderCache::disk_budget = 128;
	ShaderCache::File other(directory, ShaderCache::Kind::Pipeline, {});
	require(other.save(std::vector<BYTE>(64), {}) && std::filesystem::is_empty(root / L"Pipeline/Vulkan"),
		"another pipeline cache must evict the Vulkan file under the shared budget");
	ShaderCache::disk_budget = budget;
	cache.create(create, device, VkComputePipelineCreateInfo{}, &pipeline);
	cache.present(1);
	run_write("snapshot unchanged data after eviction");
	CloseHandle(write_done);
	cache.detach(false);
	initial_sizes.clear();
	cache.attach(device, device_function, props);
	cache.configure(directory);
	require(initial_sizes == std::vector<size_t>{sizeof(blob)}, "restore unchanged pipeline data after eviction");
	cache.detach(false);

	props.pipelineCacheUUID[0]++;
	initial_sizes.clear();
	cache.attach(device, device_function, props);
	cache.configure(directory);
	require(initial_sizes == std::vector<size_t>{0}, "a different pipeline cache UUID must start empty");
	cache.detach(false);
	std::filesystem::remove_all(std::filesystem::path(directory) / L"Shaders/v2/Pipeline");
}
}

int wmain(int argc, wchar_t **argv)
{
	require(argc == 2, "supply a new isolated cache directory");
	require(wcslen(argv[1]) < MAX_PATH - 80, "cache directory must fit Win32 cache paths");
	require(CreateDirectoryW(argv[1], NULL) != 0, "cache directory must be new");
	require(wcscpy_s(settings.SHADER_CACHE_PATH, argv[1]) == 0, "copy cache directory");
	check_pipeline_cache(argv[1]);
	settings.vk_cache_patched_shaders = true;
	settings.IniParamsReg = 120;
	require(SpirvPatchCacheEnabled(), "initialize isolated settings");

	SpirvPatchCacheKey key = {};
	key.shader = 0x123456789abcdef0;
	key.code = 42;
	key.stage = DX12_STAGE_PS;
	key.entry = "main";
	key.groups = 17;
	key.declarations = 23;
	key.ini_params = 256;
	SpirvPatched expected;
	expected.code = { 0x07230203, 0x00010000, 0, 5, 0 };
	expected.set_words = { 3 };
	expected.declarations = { { SpirvDeclarationKind::TEXTURE2D, 116 }, { SpirvDeclarationKind::FLOAT_BUFFER, 61 },
		{ SpirvDeclarationKind::RAW_UAV_READ, 5 } };
	expected.groups = { L"mapping", L"provider" };
	require_round_trip(key, expected);
	settings.IniParamsReg++;
	require_rejected(key, "changing the IniParams register must invalidate the patch");
	settings.IniParamsReg--;
	std::puts("PASS: cache Save/Load round-trip and register invalidation");
	auto prior = SpirvPatchCache(key);
	SpirvPatchOutcome prior_outcome;
	SpirvPatched old_patch;
	require(prior.load(&prior_outcome, &old_patch), "load prior revision");
	require_round_trip(key, expected);
	prior.drop();
	require(std::filesystem::is_regular_file(prior.file.filename()), "rejecting an older revision must preserve a concurrent replacement");
	require(DeleteFileW(prior.file.filename().c_str()) != 0, "remove concurrent replacement");
	key.shader++;
	require_round_trip(key, expected);

	auto filename = SpirvPatchCache(key).file.filename();
	auto path = filename.c_str();
	require(std::filesystem::is_regular_file(filename), "find the file written by Save");
	auto entries = std::filesystem::directory_iterator(std::filesystem::path(filename).parent_path());
	require(std::distance(entries, std::filesystem::directory_iterator()) == 1, "exactly one cache file must exist");
	require_long_paths(key, expected, path);

	SpirvPatched bad_index = expected;
	bad_index.set_words = { bad_index.code.size() };
	save(key, SpirvPatchOutcome::PATCHED, bad_index);
	require_rejected(key, "an entry with a descriptor-set word past the code must be rejected");

	save(key, SpirvPatchOutcome::NO_MATCH, SpirvPatched());
	SpirvPatchOutcome no_match;
	SpirvPatched empty;
	require(SpirvPatchCache(key).load(&no_match, &empty) && no_match == SpirvPatchOutcome::NO_MATCH,
		"an entry with no patch must survive the round-trip");

	HANDLE oversized = CreateFileW(path, FILE_APPEND_DATA, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	const BYTE trailer = 0;
	DWORD written;
	require(oversized != INVALID_HANDLE_VALUE &&
		WriteFile(oversized, &trailer, sizeof(trailer), &written, NULL) && written == sizeof(trailer) &&
		CloseHandle(oversized), "append a byte past the cache payload");
	require_rejected(key, "an entry with data past its payload must be rejected");
	require_round_trip(key, expected);
	std::puts("PASS: empty patch, invalid word index and trailing data");

	// Deny deletion through real Windows sharing rules while allowing cache reads.
	HANDLE blocker = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
		NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	require(blocker != INVALID_HANDLE_VALUE, "open cache without FILE_SHARE_DELETE");
	require(!DeleteFileW(path) && GetLastError() == ERROR_SHARING_VIOLATION,
		"real cache deletion must fail with a sharing violation");
	SpirvPatchOutcome outcome;
	SpirvPatched patched;
	SpirvPatchCache readable(key);
	require(readable.load(&outcome, &patched), "deletion blocker must still allow cache reads");
	std::puts("PASS: real deletion is denied while cache reads remain usable");
	readable.drop();
	require(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "Drop must leave the blocked file present");
	require_rejected(key, "Drop must reject a cache entry when DeleteFileW is denied");
	require(CloseHandle(blocker) != 0, "release deletion blocker");
	require(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "file must remain after releasing blocker");
	require_rejected(key, "Drop must reject a cache entry when DeleteFileW is denied");
	std::puts("PASS: Drop rejects the remaining file before and after releasing the deletion blocker");
	require(DeleteFileW(path) != 0, "remove rejected fixture before saving again");
	save(key, SpirvPatchOutcome::PATCHED, expected);
	require(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "Save must recreate the rejected cache file");
	require_rejected(key, "a successful Save must not re-enable a path rejected by Drop");
	std::puts("PASS: successful Save does not re-enable the rejected path in this process");

	SpirvPatchCacheKey other = key;
	other.shader++;
	require_round_trip(other, expected);
	std::puts("PASS: rejecting one path leaves another cache entry usable");
	require(DeleteFileW(path) != 0, "remove blocked fixture after verification");
	SpirvPatchCache last(other);
	require(last.load(&outcome, &patched), "load final entry");
	last.drop();
	require(!SpirvPatchCache(other).load(&outcome, &patched), "successful Drop must remove the other entry");
	auto user_file = std::filesystem::path(path).parent_path() / L"notes.bin";
	require(CloseHandle(CreateFileW(user_file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)),
		"create an unmanaged file");
	ShaderCache::disk_budget = 1024;
	other.shader++;
	auto large = expected;
	large.code.resize(160);
	require_round_trip(other, large);
	auto another = other;
	another.shader++;
	require_round_trip(another, large);
	require(!std::filesystem::exists(SpirvPatchCache(other).file.filename()), "an over-budget write must evict the previous entry");
	require(DeleteFileW(user_file.c_str()), "eviction must preserve unmanaged files");
	require(DeleteFileW(SpirvPatchCache(another).file.filename().c_str()), "remove budget fixture");
	std::puts("PASS: bounded shader storage preserves unrelated files");
	require(DeleteFileW((std::filesystem::path(argv[1]) / L"Shaders/v2/xxmi-usage").c_str()) != 0, "remove cache ledger");
	remove_folders(path, argv[1]);
	require(RemoveDirectoryW(argv[1]) != 0, "isolated cache directory must be empty");
	std::puts("PASS: SPIR-V patch cache deletion-denied regression");
	return 0;
}
