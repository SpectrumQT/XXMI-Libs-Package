#pragma once

#include <xaudio2.h>
#include <cstdio>
#include <memory>

namespace ModAudio {
struct IXAudio2SourceVoice {
	float volume = 1, rate = 1, limit = 1;
	bool loop = false, playing = false;
	unsigned attempt = 0;

	HRESULT SetVolume(float gain)
	{
		if (playing && gain != volume)
			fprintf(stderr, "gain %g\n", gain);
		volume = gain;
		return S_OK;
	}
	HRESULT SetFrequencyRatio(float value)
	{
		if (value > limit)
			return E_INVALIDARG;
		if (value != rate)
			fprintf(stderr, "rate %g\n", value);
		rate = value;
		return S_OK;
	}
	HRESULT SubmitSourceBuffer(const XAUDIO2_BUFFER *buffer)
	{
		loop = buffer->LoopCount == XAUDIO2_LOOP_INFINITE;
		return S_OK;
	}
	HRESULT Start()
	{
		if (attempt == 2)
			return E_FAIL;
		playing = true;
		fprintf(stderr, "voice %g %u\n", volume, unsigned(loop));
		return S_OK;
	}
	void GetState(XAUDIO2_VOICE_STATE *state, UINT32) const { state->BuffersQueued = loop && playing && attempt != 3; }
	void DestroyVoice()
	{
		if (playing && loop)
			fprintf(stderr, "stop %g\n", volume);
		delete this;
	}
};
}

namespace DirectX {
struct AudioStatistics {};
struct IVoiceNotify {
	virtual ~IVoiceNotify() = default;
	virtual void OnCriticalError() = 0;
	virtual void OnReset() = 0;
	virtual void OnUpdate() = 0;
	virtual void OnTrim() = 0;
	virtual void OnBufferEnd() = 0;
	virtual void OnDestroyParent() noexcept = 0;
	virtual void OnDestroyEngine() noexcept = 0;
	virtual void GatherStatistics(AudioStatistics &) const = 0;
};

struct AudioEngine {
	// Fail creation, fail Start, then lose the first playing voice's buffer.
	unsigned attempt = GetEnvironmentVariableW(L"XXMI_AUDIO_TEST_RECOVERY", nullptr, 0) ? 1 : 0;
	bool Update() { return true; }
	bool Reset() { return true; }
	void SetMasterVolume(float) {}
	void RegisterNotify(IVoiceNotify *, bool) {}
	void UnregisterNotify(IVoiceNotify *, bool, bool) {}
	AudioEngine *GetInterface() { return this; }
	HRESULT CreateSourceVoice(ModAudio::IXAudio2SourceVoice **source, const WAVEFORMATEX *, UINT32, float limit)
	{
		if (attempt == 1) {
			++attempt;
			return E_FAIL;
		}
		*source = new ModAudio::IXAudio2SourceVoice;
		if (attempt)
			(*source)->attempt = attempt++;
		(*source)->limit = limit;
		return S_OK;
	}
};

struct SoundEffect {
	size_t size;
	WAVEFORMATEX format;

	SoundEffect(AudioEngine *, std::unique_ptr<uint8_t[]> &, const WAVEFORMATEX *wave,
			const uint8_t *data, size_t bytes) : size(bytes), format(*wave)
	{
		fprintf(stderr, "pcm %lu %u %u %zu %lu\n", wave->nSamplesPerSec, unsigned(wave->nChannels),
			unsigned(wave->wBitsPerSample), bytes, static_cast<unsigned long>(data[0]));
	}
	size_t GetSampleSizeInBytes() const { return size; }
	const WAVEFORMATEX *GetFormat() const { return &format; }
	void FillSubmitBuffer(XAUDIO2_BUFFER &, XAUDIO2_BUFFER_WMA &) const {}
};
}
