#pragma once

#include <memory>
#include <string>

#include <Audio.h>

// Sound playback for the command list, over DirectXTK's XAudio2 wrapper.
//
// Nothing here is created until an ini declares a sound:
// a mod that makes no sound pays for no audio device, no mixer and no thread.
// Once created the engine is held for the life of the process,
// since XAudio2 outlives the D3D11 device and has nothing to do with it.
//
// sound_engine_update() belongs once a frame, beside the input dispatch:
// it retires finished one-shots and notices the audio device being pulled out.
//
// A command list usually runs on the game's render thread, with the update,
// but a deferred context can run one from elsewhere,
// so one lock covers the engine and everything it holds.
// The free functions and SoundSection's methods take it,
// bar SoundSection::Preload(), which Declare() calls with it held;
// Sound and Track never take it themselves.
namespace SoundEngine {

	// How far either way a sound can be sped up or slowed down.
	// XAudio2 builds its voices with a maximum frequency ratio of two,
	// and DirectXTK holds a one shot's pitch shift to an octave,
	// so both paths stop at the same place.
	const float min_speed = 0.5f;
	const float max_speed = 2.0f;

	// Volume is a multiplier, and this is as loud as XAudio2 will take:
	const float max_volume = XAUDIO2_MAX_VOLUME_LEVEL;

	// What `SoundFoo->Status` reads as, so the numbers are part of the ini language.
	enum class SoundStatus {
		STOPPED = 0,
		// 1 is not used.
		PLAYING = 2,
		FINISHED = 3,
		FAILED = 4,
	};

	// A decoded wav, held once per path however many ini sections name it.
	class Sound {
	public:
		explicit Sound(std::unique_ptr<DirectX::SoundEffect> effect) : effect(std::move(effect)) {}

		// Fire and forget, for a hit or a click: the engine owns the voice,
		// recycles it when the sound ends, and lets several overlap.
		void PlayOneShot(float volume, float speed, float pan);

		// Whether any play of this sound is still sounding.
		// It is all there is to ask of a one shot:
		// the engine owns those voices, and keeps only this count per sound.
		bool InUse() const;

		size_t Samples() const;      // Length in samples
		size_t Milliseconds() const; // Length in ms

		const WAVEFORMATEX *Format() const;
		// What SubmitSourceBuffer() needs, to play this sound on another voice:
		bool FillSubmitBuffer(XAUDIO2_BUFFER *buffer, XAUDIO2_BUFFER_WMA *wma) const;

	private:
		std::unique_ptr<DirectX::SoundEffect> effect;
	};

	// A sound playing on a voice of its own, which is what a music track needs:
	// it can be stopped and, the point of it, asked where it is.
	// DirectXTK's SoundEffectInstance reports no position,
	// so the voice is allocated from the engine and driven here,
	// where XAudio2's own sample counter is reachable.
	class Track {
	public:
		~Track();

		// start_ms is where in the sound to begin,
		// which is what `play = SoundFoo, 500` asks for.
		// A looping track plays the first pass from there,
		// and then repeats the file's own loop region,
		// or the whole sound if it has none or the offset is past it.
		bool Start(Sound *sound, bool loop, float volume, float speed, double start_ms);
		void Stop();
		// Never FAILED: a failed Start() returns false instead.
		SoundStatus Status() const;

		// Of what is playing now. Start() sets both again.
		void SetVolume(float volume);
		void SetSpeed(float speed);

		// Where the track is in the sound,
		// counted from the samples XAudio2 has actually played:
		// the clock to place notes against, not a frame counter.
		// Includes whatever offset it was started at,
		// and keeps counting past the length of a looping sound.
		double PositionMs() const;

	private:
		IXAudio2SourceVoice *voice = nullptr;
		// The engine generation the voice was made in:
		// it is dead once an engine reset has bumped the count past it.
		uint32_t generation = 0;
		uint32_t rate = 0;
		// SamplesPlayed counts from when the voice was created, across stops,
		// so a position is measured from where the last Start() began:
		uint64_t samples_at_start = 0;
		double start_ms = 0.0;
		bool started = false;

		bool Live() const;
		void DropStale();
	};

	// A [Sound*] section: the wav it names, and how the ini wants it played.
	class SoundSection {
	public:
		SoundSection(const std::wstring &name, const std::wstring &path,
				float volume, float speed, bool loop, bool overlap);

		// play = SoundFoo, or play = SoundFoo, <ms>
		void Play(double start_ms);
		void Stop();

		bool Playing();
		SoundStatus Status();
		double PositionMs();
		double LengthMs();

		float Speed() const;
		float Volume() const;

		// For what is playing now and every later play, with a value inside its range.
		// Plays that overlap belong to the engine and keep the values they started with.
		void SetSpeed(float speed);
		void SetVolume(float volume);

		// Nothing changes this once the section is declared, so it needs no lock:
		bool Overlaps() const { return overlap; }

		// Loads the wav up front, so that no play has to read it in a frame.
		// Called by Declare() with the lock held.
		bool Preload();

	private:
		std::wstring name;
		std::wstring path;
		float volume;
		// A multiplier on the sound's own rate,
		// so it is a pitch shift as much as a tempo change:
		// one voice resampling one buffer is all XAudio2 gives us.
		float speed;
		bool loop;
		// true: every play starts a voice of its own,
		// so hits can overlap, but none of them can be stopped or placed;
		// false: one voice, restarted by each play, which a music track needs.
		bool overlap;

		Sound *sound = nullptr;
		bool load_failed = false;
		// Whether the last play did not start. A stop clears it.
		bool start_failed = false;
		Track track; // Unused while overlap is set

		// The wav, read on the first ask.
		// Preload() makes that the ini being read;
		// a section whose file would not load plays silently.
		Sound *Loaded();
	};

	// Called as the ini is read.
	// The handle is what a play or stop command holds,
	// so that running one is not a name lookup.
	SoundSection *Declare(const std::wstring &name, const std::wstring &path,
			float volume, float speed, bool loop, bool overlap);
	SoundSection *Find(const std::wstring &name);
	// Drops every declaration on an ini reload. Sounds already playing stop,
	// since the sections they belong to are about to be replaced.
	void forget_sounds();

	void sound_engine_update();

	// Whether anything has asked for sound yet, for the log and the overlay:
	bool Started();
}
