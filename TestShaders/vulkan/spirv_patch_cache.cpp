#include <cstdio>
#include <filesystem>
#include <cstdlib>

#include "spirv_patch_cache_fixture.h"
#include "DirectX11/vk/SpirvPatchCache.h"

static CacheTestGlobals settings = {};
CacheTestGlobals *G = &settings;
HINSTANCE migoto_handle;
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

static void save(const SpirvPatchCacheKey &key, SpirvPatchOutcome outcome, const SpirvPatched &patched, const std::string &groups)
{
	SpirvPatchCache cache(key);
	cache.file.save(cache.encode(outcome, patched, groups), {});
}

static void require_rejected(const SpirvPatchCacheKey &key, const char *message)
{
	SpirvPatchOutcome outcome;
	SpirvPatched patched;
	std::string groups;
	if (SpirvPatchCache(key).load(&outcome, &patched, &groups)) {
		std::fprintf(stderr, "FAIL: %s\n", message);
		std::exit(2);
	}
}

static void require_round_trip(const SpirvPatchCacheKey &key, const SpirvPatched &expected)
{
	SpirvPatchOutcome outcome = SpirvPatchOutcome::FAILED;
	SpirvPatched patched;
	std::string groups;
	save(key, SpirvPatchOutcome::PATCHED, expected, "fixture-group");
	require(SpirvPatchCache(key).load(&outcome, &patched, &groups), "saved cache must load");
	require(outcome == SpirvPatchOutcome::PATCHED && groups == "fixture-group",
		"outcome and group names must round-trip");
	require(patched.code == expected.code && patched.set_words == expected.set_words,
		"code and descriptor-set offsets must round-trip");
	require(patched.declarations.size() == 1
		&& patched.declarations[0].kind == expected.declarations[0].kind
		&& patched.declarations[0].reg == expected.declarations[0].reg,
		"declarations must round-trip");
}

static void invalid_cache_path(const wchar_t *, const wchar_t *, const wchar_t *, unsigned, uintptr_t)
{
	require(false, "long cache paths must not invoke the invalid-parameter handler");
}

static void remove_folders(const wchar_t *file, const std::wstring &root)
{
	for (auto path = std::filesystem::path(file).parent_path(); path != root; path = path.parent_path())
		require(RemoveDirectoryW(path.c_str()) != 0, "cache subdirectory must be empty");
}

static void require_long_paths(const SpirvPatchCacheKey &key, const SpirvPatched &expected, const wchar_t *cached_path)
{
	std::wstring original = settings.SHADER_CACHE_PATH;
	std::wstring directory = original + L"\\";
	auto suffix = wcslen(cached_path) - original.size();
	require(directory.size() + suffix < MAX_PATH - 2, "fixture root must leave room for a long path");
	directory.append(MAX_PATH - 2 - suffix - directory.size(), L'x');
	std::wstring path = directory + (cached_path + original.size());
	require(path.size() < MAX_PATH && path.size() + wcslen(L".1.1.tmp") >= MAX_PATH,
		"final cache path must fit while even the shortest temporary suffix overflows");
	require(std::filesystem::create_directories(std::filesystem::path(path).parent_path()), "create long cache directory");
	require(CopyFileW(cached_path, path.c_str(), TRUE) != 0, "copy existing cache to long directory");
	require(wcscpy_s(settings.SHADER_CACHE_PATH, directory.c_str()) == 0, "set long cache directory");
	auto previous = _set_invalid_parameter_handler(invalid_cache_path);
	save(key, SpirvPatchOutcome::NO_MATCH, SpirvPatched(), "replacement");
	SpirvPatchOutcome outcome;
	SpirvPatched patched;
	std::string groups;
	SpirvPatchCache readable(key);
	require(readable.load(&outcome, &patched, &groups), "long cache path must remain readable");
	require(outcome == SpirvPatchOutcome::PATCHED && patched.code == expected.code && groups == "fixture-group",
		"skipping an oversized temporary path must preserve the existing cache");
	readable.drop();
	require(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES, "long cache path must remain deletable");
	remove_folders(path.c_str(), directory);
	require(RemoveDirectoryW(directory.c_str()) != 0, "skipped save must leave no temporary files");
	std::puts("PASS: oversized temporary path preserves the existing cache without terminating");

	directory.append(MAX_PATH - 1 - directory.size(), L'x');
	require(wcscpy_s(settings.SHADER_CACHE_PATH, directory.c_str()) == 0, "set oversized final cache path");
	require(!SpirvPatchCache(key).load(&outcome, &patched, &groups), "oversized final cache path must not load");
	save(key, SpirvPatchOutcome::PATCHED, expected, "fixture-group");
	SpirvPatchCache(key).drop();
	_set_invalid_parameter_handler(previous);
	require(wcscpy_s(settings.SHADER_CACHE_PATH, original.c_str()) == 0, "restore cache directory");
	require(SpirvPatchCache(key).load(&outcome, &patched, &groups), "normal cache must remain usable after long paths");
	std::puts("PASS: oversized final paths are rejected by Load, Save and Drop without terminating");
}

int wmain(int argc, wchar_t **argv)
{
	require(argc == 2, "supply a new isolated cache directory");
	require(wcslen(argv[1]) < MAX_PATH - 80, "cache directory must fit Win32 cache paths");
	require(CreateDirectoryW(argv[1], NULL) != 0, "cache directory must be new");
	require(wcscpy_s(settings.SHADER_CACHE_PATH, argv[1]) == 0, "copy cache directory");
	settings.vk_cache_patched_shaders = true;
	settings.IniParamsReg = 120;
	migoto_handle = GetModuleHandleW(NULL);
	require(migoto_handle != NULL && SpirvPatchCacheEnabled(), "initialize isolated settings");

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
	expected.declarations = { { SpirvDeclarationKind::TEXTURE2D, 116 } };
	require_round_trip(key, expected);
	settings.IniParamsReg++;
	require_rejected(key, "changing the IniParams register must invalidate the patch");
	settings.IniParamsReg--;
	std::puts("PASS: cache Save/Load round-trip and register invalidation");
	auto prior = SpirvPatchCache(key);
	SpirvPatchOutcome prior_outcome;
	SpirvPatched old_patch;
	std::string old_groups;
	require(prior.load(&prior_outcome, &old_patch, &old_groups), "load prior revision");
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
	save(key, SpirvPatchOutcome::PATCHED, bad_index, "fixture-group");
	require_rejected(key, "an entry with a descriptor-set word past the code must be rejected");

	save(key, SpirvPatchOutcome::NO_MATCH, SpirvPatched(), "");
	SpirvPatchOutcome no_match;
	SpirvPatched empty;
	std::string no_groups;
	require(SpirvPatchCache(key).load(&no_match, &empty, &no_groups) && no_match == SpirvPatchOutcome::NO_MATCH,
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
	std::string groups;
	SpirvPatchCache readable(key);
	require(readable.load(&outcome, &patched, &groups), "deletion blocker must still allow cache reads");
	std::puts("PASS: real deletion is denied while cache reads remain usable");
	readable.drop();
	require(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "Drop must leave the blocked file present");
	require_rejected(key, "Drop must reject a cache entry when DeleteFileW is denied");
	require(CloseHandle(blocker) != 0, "release deletion blocker");
	require(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "file must remain after releasing blocker");
	require_rejected(key, "Drop must reject a cache entry when DeleteFileW is denied");
	std::puts("PASS: Drop rejects the remaining file before and after releasing the deletion blocker");
	require(DeleteFileW(path) != 0, "remove rejected fixture before saving again");
	save(key, SpirvPatchOutcome::PATCHED, expected, "fixture-group");
	require(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "Save must recreate the rejected cache file");
	require_rejected(key, "a successful Save must not re-enable a path rejected by Drop");
	std::puts("PASS: successful Save does not re-enable the rejected path in this process");

	SpirvPatchCacheKey other = key;
	other.shader++;
	require_round_trip(other, expected);
	std::puts("PASS: rejecting one path leaves another cache entry usable");
	require(DeleteFileW(path) != 0, "remove blocked fixture after verification");
	SpirvPatchCache last(other);
	require(last.load(&outcome, &patched, &groups), "load final entry");
	last.drop();
	require(!SpirvPatchCache(other).load(&outcome, &patched, &groups), "successful Drop must remove the other entry");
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
