#pragma once

#include <Windows.h>
#include <immintrin.h>
#include <cstdint>

namespace CommandSimd {
enum class Width { Scalar, SSE2, AVX2, AVX512 };

// The harness can cap the width without enabling instructions the OS cannot save.
inline const Width width = [] {
	wchar_t cap[16]{};
	if (GetEnvironmentVariableW(L"XXMI_COMMAND_SIMD", cap, _countof(cap)) < _countof(cap)) {
		if (!_wcsicmp(cap, L"scalar"))
			return Width::Scalar;
		if (!_wcsicmp(cap, L"sse2"))
			return Width::SSE2;
	} else {
		cap[0] = 0;
	}
	if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE))
		return Width::SSE2;
	return IsProcessorFeaturePresent(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && _wcsicmp(cap, L"avx2")
		? Width::AVX512 : Width::AVX2;
}();

template<class T>
__declspec(noinline) unsigned compare512(const T *a, const T *b)
{
	const auto left = _mm512_loadu_si512(a);
	const auto right = _mm512_loadu_si512(b);
	if constexpr (sizeof(T) == 4)
		return _mm512_cmpneq_epi32_mask(left, right);
	else
		return _mm512_cmpneq_epi64_mask(left, right);
}

template<class T>
__declspec(noinline) unsigned compare256(const T *a, const T *b)
{
	const auto left = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a));
	const auto right = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b));
	if constexpr (sizeof(T) == 4)
		return 0xff ^ _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(left, right)));
	else
		return 0xf ^ _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(left, right)));
}

// One bit per input, at most 32. Compare representations, including signed zero.
template<class T>
unsigned differences(const T *a, const T *b, unsigned count)
{
	static_assert(sizeof(T) == 4 || sizeof(T) == 8);
	unsigned mask = 0, i = 0;
	if (width == Width::AVX512)
		for (; i + 64 / sizeof(T) <= count; i += 64 / sizeof(T))
			mask |= compare512(a + i, b + i) << i;
	if (width >= Width::AVX2)
		for (; i + 32 / sizeof(T) <= count; i += 32 / sizeof(T))
			mask |= compare256(a + i, b + i) << i;
	if (width >= Width::SSE2) {
		for (; i + 16 / sizeof(T) <= count; i += 16 / sizeof(T)) {
			auto left = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
			auto right = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
			unsigned diff = 0xf ^ _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(left, right)));
			if constexpr (sizeof(T) == 8)
				diff = (diff & 3 ? 1 : 0) | (diff & 12 ? 2 : 0);
			mask |= diff << i;
		}
	}
	for (; i < count; ++i)
		mask |= unsigned(a[i] != b[i]) << i;
	return mask;
}
}
