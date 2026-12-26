#include "SoundEngine.h"
#include "SoundOffset.h"
#include "SoundWav.h"

#include "globals.h"
#include "Overlay.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace SoundEngine {

	// The lock over the engine, the sounds it loaded and the sections below.
	// Which functions take it is laid out in the header;
	// everything static here assumes it is already held.
	static std::mutex &lock()
	{
		static std::mutex mutex;
		return mutex;
	}

	// Destroyed by the CRT on FreeLibrary, under the loader lock.
	// An explicit shutdown from DllMain was deliberately removed upstream,
	// and no safe point is left to put it back.
	static std::unique_ptr<DirectX::AudioEngine> engine;
	static std::unordered_map<std::wstring, std::unique_ptr<Sound>> sounds;
	static std::unordered_map<std::wstring, std::unique_ptr<SoundSection>> sections;
	// Set once the engine has been asked for, whether or not it came up:
	// a machine with no audio device must not be asked again every frame.
	static bool attempted = false;
	// Counts the engine resets, since a reset takes every voice down with it.
	static uint32_t engine_generation = 0;
	// True from a logged reset failure until the next successful reset,
	// so the retries do not log the same outage again.
	static bool reset_failure_logged = false;
	// When the last reset was tried, to space out the retries:
	static LARGE_INTEGER last_reset = {};
	// A reset builds a new XAudio2, which is too much for every frame.
	static constexpr double device_retry_ms = 1000.0;

	// Both maps below are keyed in lower case:
	// an ini may name a sound in whatever case it likes, as it may a resource,
	// and a path on Windows is case insensitive as well.
	static std::wstring key_of(const std::wstring &name)
	{
		std::wstring key(name);

		std::transform(key.begin(), key.end(), key.begin(), ::towlower);
		return key;
	}

	// Milliseconds the performance counter has advanced since `from`.
	static double elapsed_ms(const LARGE_INTEGER &from)
	{
		LARGE_INTEGER now, freq;

		QueryPerformanceCounter(&now);
		QueryPerformanceFrequency(&freq);

		return (double)(now.QuadPart - from.QuadPart) * 1000.0 / (double)freq.QuadPart;
	}

	static DirectX::AudioEngine *get_engine()
	{
		LARGE_INTEGER before;

		if (attempted)
			return engine.get();

		attempted = true;

		QueryPerformanceCounter(&before);

		DirectX::AUDIO_ENGINE_FLAGS flags = DirectX::AudioEngine_Default;
#if _DEBUG
		flags = flags | DirectX::AudioEngine_Debug;
#endif

		try {
			engine = std::make_unique<DirectX::AudioEngine>(flags);
		} catch (const std::exception &e) {
			LogInfo("Sound: audio engine unavailable: %s\n", e.what());
			return NULL;
		}

		// No audio device is not an error:
		// DirectXTK runs silent, and sound_engine_update() asks for a device again.
		LogInfo("Sound: audio engine started in %.1fms%s\n", elapsed_ms(before),
				engine->IsAudioDevicePresent() ? "" : " (no audio device, silent)");
		return engine.get();
	}

	bool Started()
	{
		std::lock_guard<std::mutex> held(lock());

		return !!engine;
	}

	// The wav at this path, loaded on the first ask and cached.
	// NULL with a logged reason if it will not load,
	// so that a missing file is a silent sound rather than a dead mod.
	static Sound *load_locked(const std::wstring &path)
	{
		LARGE_INTEGER before;
		std::wstring key = key_of(path);

		auto cached = sounds.find(key);
		if (cached != sounds.end())
			return cached->second.get();

		DirectX::AudioEngine *audio = get_engine();
		if (!audio)
			return NULL;

		QueryPerformanceCounter(&before);

		std::unique_ptr<DirectX::SoundEffect> effect;
		try {
			effect = std::make_unique<DirectX::SoundEffect>(audio, path.c_str());
		} catch (const std::exception &e) {
			LogOverlayW(LOG_NOTICE, L"Sound: cannot load %ls: %ls\n", path.c_str(), describe_wav_problem(path).c_str());
			LogInfo("Sound: %s\n", e.what());
			// Remembered as unloadable:
			// a per draw call sound must not open a missing file every frame.
			sounds.emplace(key, nullptr);
			return NULL;
		}

		LogInfo("Sound: loaded %S: %zu ms of audio, read in %.1fms\n",
				path.c_str(), effect->GetSampleDurationMS(), elapsed_ms(before));

		auto added = sounds.emplace(key, std::make_unique<Sound>(std::move(effect)));
		return added.first->second.get();
	}

	// Counted before the reset, which destroys the old XAudio2 and its voices:
	// a Track that sees the new count drops its voice without touching it.
	// The failure is logged once per outage, as the update retries until a reset succeeds.
	static void reset_engine()
	{
		const char *failure = "no audio device";
		std::string what;

		engine_generation++;
		QueryPerformanceCounter(&last_reset);

		try {
			if (engine->Reset()) {
				reset_failure_logged = false;
				return;
			}
		} catch (const std::exception &e) {
			what = e.what();
			failure = what.c_str();
		}

		if (!reset_failure_logged)
			LogInfo("Sound: cannot reset the audio engine: %s\n", failure);
		reset_failure_logged = true;
	}

	// Update() throws if its wait on the voice events fails,
	// which must not unwind into the game's Present().
	// Such a failure is no lost device, so there is nothing to reset.
	static bool update_engine()
	{
		static bool failure_logged = false;

		try {
			return engine->Update();
		} catch (const std::exception &e) {
			if (!failure_logged)
				LogInfo("Sound: cannot update the audio engine: %s\n", e.what());
			failure_logged = true;
			return true;
		}
	}

	void sound_engine_update()
	{
		std::lock_guard<std::mutex> held(lock());

		if (!engine)
			return;

		if (update_engine())
			return;

		// Update() returns false when the device is lost, and for as long as there is none.
		// Reset() takes whatever device is there now:
		// the sounds themselves stay loaded either way.
		if (engine->IsCriticalError()) {
			LogInfo("Sound: audio device lost, resetting\n");
			reset_engine();
			return;
		}

		if (!engine->IsAudioDevicePresent() && elapsed_ms(last_reset) >= device_retry_ms)
			reset_engine();
	}

	SoundSection *Declare(const std::wstring &name, const std::wstring &path,
			float volume, float speed, bool loop, bool overlap)
	{
		std::lock_guard<std::mutex> held(lock());

		auto added = sections.emplace(key_of(name), std::make_unique<SoundSection>(name, path, volume, speed, loop, overlap));
		SoundSection *section = added.first->second.get();

		// The engine and the file are wanted now, while the ini is being read:
		// a device opening and a file being read are a few ms either way,
		// and the first play is inside a frame, where that is a hitch.
		section->Preload();

		return section;
	}

	SoundSection *Find(const std::wstring &name)
	{
		std::lock_guard<std::mutex> held(lock());

		auto found = sections.find(key_of(name));
		return found == sections.end() ? NULL : found->second.get();
	}

	void forget_sounds()
	{
		std::lock_guard<std::mutex> held(lock());

		// The sections own the voices,
		// so they go before the sounds those voices are playing.
		// Commands of the old lists hold a SoundSection* until later in the same load,
		// which is safe as it is for custom resources:
		// the reload runs under the lock on the Present thread, and destroying a command does not touch its section.
		sections.clear();
		sounds.clear();

		// A failed start is tried again, once per reload:
		attempted = !!engine;
	}

	SoundSection::SoundSection(const std::wstring &name, const std::wstring &path,
			float volume, float speed, bool loop, bool overlap) :
		name(name),
		path(path),
		volume(volume),
		speed(speed),
		loop(loop),
		overlap(overlap)
	{
	}

	bool SoundSection::Preload()
	{
		return !!Loaded();
	}

	Sound *SoundSection::Loaded()
	{
		if (sound || load_failed)
			return sound;

		sound = load_locked(path);
		load_failed = !sound;
		return sound;
	}

	void SoundSection::Play(double start_ms)
	{
		std::lock_guard<std::mutex> held(lock());

		Sound *loaded = Loaded();
		if (!loaded)
			return;

		if (overlap) {
			// Nothing to seek or restart:
			// each play is its own voice, which the engine takes back at the end.
			loaded->PlayOneShot(volume, speed, 0.0f);
			return;
		}

		start_failed = !track.Start(loaded, loop, volume, speed, start_ms);
		if (start_failed)
			LogInfo("Sound: cannot play %S\n", name.c_str());
	}

	float SoundSection::Speed() const
	{
		std::lock_guard<std::mutex> held(lock());

		return speed;
	}

	float SoundSection::Volume() const
	{
		std::lock_guard<std::mutex> held(lock());

		return volume;
	}

	void SoundSection::SetSpeed(float speed)
	{
		std::lock_guard<std::mutex> held(lock());

		this->speed = speed;
		track.SetSpeed(speed);
	}

	void SoundSection::SetVolume(float volume)
	{
		std::lock_guard<std::mutex> held(lock());

		this->volume = volume;
		track.SetVolume(volume);
	}

	void SoundSection::Stop()
	{
		std::lock_guard<std::mutex> held(lock());

		start_failed = false;

		if (!overlap)
			track.Stop();
	}

	bool SoundSection::Playing()
	{
		return Status() == SoundStatus::PLAYING;
	}

	SoundStatus SoundSection::Status()
	{
		std::lock_guard<std::mutex> held(lock());

		// A one shot has no voice of its own to ask,
		// so the engine's count of the plays still sounding stands in.
		// That count belongs to the wav rather than to this section,
		// so two sections naming one file answer for each other.
		if (overlap)
			return sound && sound->InUse() ? SoundStatus::PLAYING : SoundStatus::STOPPED;

		if (load_failed || start_failed)
			return SoundStatus::FAILED;

		return track.Status();
	}

	double SoundSection::PositionMs()
	{
		std::lock_guard<std::mutex> held(lock());

		return overlap ? 0.0 : track.PositionMs();
	}

	double SoundSection::LengthMs()
	{
		std::lock_guard<std::mutex> held(lock());

		Sound *loaded = Loaded();
		return loaded ? (double)loaded->Milliseconds() : 0.0;
	}

	void Sound::PlayOneShot(float volume, float speed, float pan)
	{
		// DirectXTK asks for the speed as a shift in octaves,
		// which is the same resampling the other way around:
		float pitch = speed == 1.0f ? 0.0f : log2f(speed);

		// DirectXTK throws when it cannot get a voice:
		// a sound too many, not a reason to take the game down with us.
		try {
			effect->Play(volume, pitch, pan);
		} catch (const std::exception &e) {
			LogInfo("Sound: cannot play one shot: %s\n", e.what());
		}
	}

	bool Sound::InUse() const
	{
		return effect->IsInUse();
	}

	size_t Sound::Samples() const
	{
		return effect->GetSampleDuration();
	}

	size_t Sound::Milliseconds() const
	{
		return effect->GetSampleDurationMS();
	}

	const WAVEFORMATEX *Sound::Format() const
	{
		return effect->GetFormat();
	}

	bool Sound::FillSubmitBuffer(XAUDIO2_BUFFER *buffer, XAUDIO2_BUFFER_WMA *wma) const
	{
		return effect->FillSubmitBuffer(*buffer, *wma);
	}

	Track::~Track()
	{
		Stop();

		if (Live() && engine)
			engine->DestroyVoice(voice);
	}

	bool Track::Start(Sound *sound, bool loop, float volume, float speed, double start_ms)
	{
		XAUDIO2_BUFFER buffer = {};
		XAUDIO2_BUFFER_WMA wma = {};
		XAUDIO2_VOICE_STATE voice_state;

		if (!sound)
			return false;

		Stop();

		if (!engine)
			return false;

		if (!voice) {
			// Throws once the engine is out of instance voices:
			// a mod with too many sounds, not a reason to take the game down.
			try {
				engine->AllocateVoice(sound->Format(), DirectX::SoundEffectInstance_Default, false, &voice);
			} catch (const std::exception &e) {
				LogInfo("Sound: cannot allocate a voice: %s\n", e.what());
				return false;
			}

			if (!voice)
				return false;

			generation = engine_generation;
			rate = sound->Format()->nSamplesPerSec;
		}

		// A voice counts the samples it has played since it was created,
		// across stops and starts, so the position is measured from here:
		voice->GetState(&voice_state);
		samples_at_start = voice_state.SamplesPlayed;

		bool have_wma = sound->FillSubmitBuffer(&buffer, &wma);
		buffer.LoopCount = loop ? XAUDIO2_LOOP_INFINITE : 0;

		// Where in the sound to begin, in samples:
		if (start_ms != 0.0) {
			UINT32 begin;

			// Outside the sound would be rejected by XAudio2,
			// so it reads as "from the start" instead:
			if (offset_to_sample(start_ms, rate, sound->Samples(), &begin)) {
				buffer.PlayBegin = begin;
				buffer.PlayLength = 0; // To the end
			} else {
				LogInfo("Sound: start offset %g ms is outside the sound, playing from the start\n", start_ms);
				start_ms = 0.0;
			}
		}
		this->start_ms = start_ms;

		drop_unusable_loop_region(loop, buffer.PlayBegin, sound->Samples(), &buffer.LoopBegin, &buffer.LoopLength);

		HRESULT hr = voice->SubmitSourceBuffer(&buffer, have_wma ? &wma : NULL);
		if (FAILED(hr)) {
			LogInfo("Sound: cannot queue the sound: 0x%08x\n", (unsigned)hr);
			return false;
		}

		voice->SetVolume(volume);
		// SamplesPlayed counts the buffer's own samples, not the mixer's,
		// so the position stays in the sound's own time whatever the speed:
		voice->SetFrequencyRatio(speed);

		hr = voice->Start(0);
		if (FAILED(hr)) {
			LogInfo("Sound: cannot start the voice: 0x%08x\n", (unsigned)hr);
			// Stop() would not flush a voice that never started,
			// and the queued buffer would play on the next Start():
			voice->FlushSourceBuffers();
			return false;
		}

		started = true;
		return true;
	}

	// A voice from before an engine reset belongs to an XAudio2 that is gone:
	// it must not be touched at all, not even to be destroyed.
	bool Track::Live() const
	{
		return voice && generation == engine_generation;
	}

	void Track::DropStale()
	{
		if (voice && !Live()) {
			voice = nullptr;
			started = false;
		}
	}

	void Track::Stop()
	{
		DropStale();

		if (!voice || !started)
			return;

		voice->Stop(0);
		voice->FlushSourceBuffers();
		started = false;
	}

	void Track::SetVolume(float volume)
	{
		if (Live())
			voice->SetVolume(volume);
	}

	void Track::SetSpeed(float speed)
	{
		if (Live())
			voice->SetFrequencyRatio(speed);
	}

	SoundStatus Track::Status() const
	{
		XAUDIO2_VOICE_STATE voice_state;

		if (!Live() || !started)
			return SoundStatus::STOPPED;

		voice->GetState(&voice_state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
		return voice_state.BuffersQueued > 0 ? SoundStatus::PLAYING : SoundStatus::FINISHED;
	}

	double Track::PositionMs() const
	{
		XAUDIO2_VOICE_STATE voice_state;

		if (!Live() || !started || !rate)
			return 0.0;

		voice->GetState(&voice_state);
		return start_ms + (double)(voice_state.SamplesPlayed - samples_at_start) * 1000.0 / (double)rate;
	}
}
