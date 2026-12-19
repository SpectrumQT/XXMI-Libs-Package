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
}
