#pragma once

#include "Fnv.h"
#include <array>
#include <optional>

namespace ShaderFingerprint {
struct TextureAccess {
	enum Field : unsigned { Gather, Slice, Lod, Offset, Count };
	std::array<uint64_t, Count> keys{};
	uint32_t unknown = 0;
	bool reads_complete = true;
	bool operator==(const TextureAccess &) const = default;

	void offset(uint32_t read_index, std::array<uint32_t, 3> values)
	{
		if (values == std::array<uint32_t, 3>{} || (unknown & (1u << Offset)))
			return;
		const uint32_t words[] = {read_index, values[0], values[1], values[2]};
		keys[Offset] = fnv_64_buf(words, sizeof(words), keys[Offset]);
	}

	void record(Field field, std::optional<uint32_t> value)
	{
		if (!value) {
			unknown |= 1u << field;
			keys[field] = 0;
		} else if (!(unknown & (1u << field))) {
			const uint32_t words[] = {field + 1, *value};
			keys[field] = fnv_64_buf(words, sizeof(words), keys[field]);
		}
	}

	bool conflicts(const TextureAccess &other) const
	{
		if (!reads_complete || !other.reads_complete)
			return false;
		for (unsigned i = 0; i < Count; ++i)
			if (!((unknown | other.unknown) & (1u << i)) && keys[i] != other.keys[i])
				return true;
		return false;
	}

	bool valid() const
	{
		for (unsigned i = 0; i < Count; ++i)
			if ((unknown & (1u << i)) && keys[i])
				return false;
		return !(unknown >> Count);
	}
};
}
