#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <span>
#include <vector>

class HackerDevice;

namespace ModAudio {
enum class Trigger { Rising, Falling, Change, WhileTrue };
enum class Retrigger { Ignore, Restart, Overlap };

struct Settings {
	bool enabled = true;
	float volume = 1;
	unsigned voices = 32;
	size_t cache_bytes = 64 << 20;
};

struct Levels {
	float volume = 1, rate = 1;
};

struct Sound {
	std::wstring path;
	Levels levels;
	unsigned fade_in = 0, fade_out = 0, smooth = 0;
	float fade_ms = 60;
	bool compatible = false, dynamic = false;
	unsigned instances = 4, cooldown = 0;
	Trigger trigger = Trigger::Rising;
	Retrigger retrigger = Retrigger::Ignore;
	bool loop = false, preload = false, once_per_frame = true, play_on_load = false;
};

struct Edge {
	std::atomic<uint64_t> previous{UINT64_MAX};
	bool fire(bool value, Trigger trigger, bool play_on_load, unsigned epoch);
};

struct Session;

class Command {
	std::shared_ptr<Session> session;
	unsigned index;
	std::atomic<uint64_t> last_draw{UINT64_MAX};
	Edge edge;

public:
	explicit Command(unsigned index);
	bool enabled() const { return session != nullptr; }
	void play(float gain, bool draw, unsigned frame, float rate = 1, Levels modulation = {});
	void stop(unsigned duration = UINT32_MAX);
	void trigger(bool value, bool draw, unsigned frame, Levels modulation = {});
};

void Cancel();
void StopAll();
void Configure(Settings settings, std::vector<Sound> sounds);
bool BeginFrame();
std::span<const unsigned> ActiveModulations();
void UpdateLevels(unsigned index, Levels value);
bool ConditionFired(unsigned index, bool value);
void UpdateCondition(unsigned index, bool value, Levels modulation = {});
void Frame(HackerDevice *device);
void ResetCommands();
bool RegisterSound(const std::wstring &name, unsigned index, const std::wstring &condition,
		const std::wstring &ini_namespace, const std::wstring &volume, const std::wstring &rate);
}
