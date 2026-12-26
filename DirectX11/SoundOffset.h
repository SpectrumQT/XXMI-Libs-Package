#pragma once

#include <cstddef>
#include <cstdint>

namespace SoundEngine {

	// The sample a start offset in milliseconds lands on,
	// or false if it lies outside the sound: negative, not a number, or past the end.
	// Worked out in double because an ini expression can give any float,
	// and casting one that is out of range to an integer is undefined.
	inline bool offset_to_sample(double start_ms, uint32_t rate, size_t length, uint32_t *sample)
	{
		double position = start_ms * rate / 1000.0;

		if (!(position >= 0.0) || !(position < (double)length))
			return false;

		*sample = (uint32_t)position;
		return true;
	}

	// Drops a wav's own loop region, in samples, where a play cannot use it,
	// which makes a looping play repeat the whole sound.
	// XAudio2 refuses the whole buffer for a region on a play that does not loop,
	// one that ends past the data, or one that ends at or before the first sample played.
	inline void drop_unusable_loop_region(bool loop, uint32_t play_begin, size_t samples, uint32_t *begin, uint32_t *length)
	{
		uint64_t end = (uint64_t)*begin + *length;

		if (loop && *length && end <= samples && play_begin < end)
			return;

		*begin = 0;
		*length = 0;
	}
}
