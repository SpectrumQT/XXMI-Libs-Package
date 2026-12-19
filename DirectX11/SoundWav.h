#pragma once

#include <string>

namespace SoundEngine {

	// Why a wav that DirectXTK refused will not load, in words a mod author can act on.
	// DirectXTK reports its own reason only through OutputDebugString,
	// which a release build drops, so the file is read again here.
	std::wstring describe_wav_problem(const std::wstring &path);
}
