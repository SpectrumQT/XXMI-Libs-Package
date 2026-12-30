#pragma once

#include "../ShaderFingerprint/Selector.h"
#include <memory>
#include <unordered_map>
#include <atomic>
#include <stop_token>

namespace ShaderRecords {

extern std::atomic<bool> enabled;
extern std::atomic<bool> capture;
extern std::atomic<bool> pending;
bool SetConfigured(bool active);
void SetDesktop(bool active);
uint32_t ObserveExisting(std::stop_token stop = {});

struct Entry {
	const ShaderFingerprint::Record *record;
	const ShaderFingerprint::Fingerprint *fingerprint;
	bool ambiguous;
};
struct Statistics {
	uint64_t generation = 0, retained = 0;
	uint32_t registered = 0, ready = 0, pending = 0, unsupported = 0, insufficient = 0, ambiguous = 0, dropped = 0;
};
Statistics Snapshot(std::vector<Entry> *entries = nullptr);
uint64_t Generation();
enum class Status { Missing, Pending, Unsupported, Dropped, Ambiguous, Ready };
Status LookupStatus(uint64_t hash);
void LinkCommands();
bool Matches(uint64_t hash, size_t pattern, std::string_view entry = {});
struct Replacement {
	std::vector<uint8_t> code;
	ShaderFingerprint::Features features;
	std::string entry;
};

struct Fix {
	ShaderFingerprint::Mode mode;
	std::optional<uint64_t> hash;
	std::array<std::shared_ptr<const Replacement>, 3> binaries;
};

extern std::atomic<unsigned> fixes;
void Configure(std::shared_ptr<const ShaderFingerprint::Rules> rules, size_t command_count = SIZE_MAX,
	std::vector<Fix> replacements = {});
std::vector<uint64_t> FixHashes();
std::shared_ptr<const Replacement> LookupFix(uint64_t hash, std::string_view entry = {});
struct Change {
	std::vector<size_t> callbacks;
	bool revoke_fix = false;
	bool revoke_patterns = false;
};
std::unordered_map<uint64_t, Change> Collect();
bool IsAmbiguous(uint64_t hash);

void Observe(uint64_t hash, const void *code, size_t size);
void Observe(uint64_t hash, std::span<const uint32_t> code, const char *stage, std::string_view entry);
const ShaderFingerprint::Record *Find(uint64_t hash, std::string_view stage, std::string_view entry = {});
void SetCaptureDirectory(const wchar_t *directory);
void Save(const char *api, unsigned frame, unsigned draw,
	uint64_t hash, const char *stage, std::string_view entry = {});

}
