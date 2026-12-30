#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>

template<unsigned Count = 4>
struct LodInputs {
	float positions[Count][3];
	uint32_t uv[Count];
	float weights[Count][8];
	uint16_t indices[6];

	LodInputs()
	{
		std::ifstream file("Mods/streams.buf", std::ios::binary);
		if (!file.read(reinterpret_cast<char *>(this), sizeof(*this)))
			std::exit(1);
	}
};

template<unsigned UvFloats>
struct SplitLodInputs {
	float positions[40][4];
	float uv[40][UvFloats];
	float weights[40][3];
	uint16_t indices[42];

	explicit SplitLodInputs(std::ifstream &file)
	{
		if (!file.read(reinterpret_cast<char *>(this), sizeof(*this)))
			std::exit(1);
	}
};

template<class T, size_t Count>
void compact_lod(void *output, const T (&data)[Count])
{
	for (unsigned i = 0; i < 3; ++i)
		memcpy(static_cast<char *>(output) + i * sizeof(T), &data[(i + 2) % 3], sizeof(T));
}
