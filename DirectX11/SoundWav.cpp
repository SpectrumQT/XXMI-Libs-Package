#include "SoundWav.h"

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace SoundEngine {

	// Everything below is reached only once DirectXTK has refused a file.
	// It reports its own reason through OutputDebugString,
	// which a release build drops,
	// so the file is read again here, in words a mod author can act on.

	static uint16_t read16(const std::vector<uint8_t> &buf, size_t pos)
	{
		return (uint16_t)(buf[pos] | (buf[pos + 1] << 8));
	}

	static uint32_t read32(const std::vector<uint8_t> &buf, size_t pos)
	{
		return (uint32_t)buf[pos] | ((uint32_t)buf[pos + 1] << 8) |
			((uint32_t)buf[pos + 2] << 16) | ((uint32_t)buf[pos + 3] << 24);
	}

	static constexpr uint32_t fourcc(char a, char b, char c, char d)
	{
		return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) |
			((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
	}

	// The front of the file, which is as much as its headers need.
	static bool read_head(const std::wstring &path, std::vector<uint8_t> *head, DWORD *error)
	{
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		DWORD read = 0;

		if (file == INVALID_HANDLE_VALUE) {
			*error = GetLastError();
			return false;
		}

		head->resize(64 * 1024);

		if (!ReadFile(file, head->data(), (DWORD)head->size(), &read, NULL))
			*error = GetLastError();

		CloseHandle(file);
		head->resize(read);

		return !*error;
	}

	// As much of a wav header as judging the file needs.
	struct WavHead {
		uint16_t format = 0;
		uint16_t channels = 0;
		uint16_t bits = 0;
		uint32_t rate = 0;
		bool fmt_chunk = false;
		bool data_chunk = false;
	};

	static WavHead scan_wav_chunks(const std::vector<uint8_t> &head)
	{
		WavHead wav;
		size_t pos = 12; // Past "RIFF" <size> "WAVE"

		while (pos + 8 <= head.size()) {
			uint32_t id = read32(head, pos);
			uint32_t size = read32(head, pos + 4);

			pos += 8;

			if (id == fourcc('d', 'a', 't', 'a'))
				wav.data_chunk = true;

			if (id == fourcc('f', 'm', 't', ' ') && pos + 16 <= head.size()) {
				wav.fmt_chunk = true;
				wav.format = read16(head, pos);
				wav.channels = read16(head, pos + 2);
				wav.rate = read32(head, pos + 4);
				wav.bits = read16(head, pos + 14);

				// An extensible header names its real format elsewhere:
				// the first field of the subformat GUID.
				if (wav.format == 0xfffe && pos + 28 <= head.size())
					wav.format = (uint16_t)read32(head, pos + 24);
			}

			// Widened first: a size of all ones would wrap the step to zero.
			pos += (size_t)size + (size & 1);
		}

		return wav;
	}

	// The formats likely to turn up in a file called .wav,
	// of which DirectXTK takes PCM, IEEE float and MS ADPCM.
	// NULL for one not worth naming.
	static const wchar_t *format_name(uint16_t format)
	{
		switch (format) {
			case 0x0001: return L"PCM";
			case 0x0002: return L"MS ADPCM";
			case 0x0003: return L"IEEE float";
			case 0x0006: return L"A-law";
			case 0x0007: return L"mu-law";
			case 0x0011: return L"IMA ADPCM";
			case 0x0055: return L"MP3";
			case 0x0161: return L"WMA";
			case 0x0162: return L"WMA Pro";
			case 0x2000: return L"AC-3";
			case 0x674f:
			case 0x6771: return L"Vorbis";
			case 0xf1ac: return L"FLAC";
		}

		return NULL;
	}

	// A file named .wav that is really something else is the usual reason,
	// so say what it looks like rather than leaving the author to guess.
	static const wchar_t *wrong_format_hint(const std::vector<uint8_t> &head)
	{
		if (head.size() >= 3 && !memcmp(head.data(), "ID3", 3))
			return L", it looks like an MP3";

		// An AAC frame has the same sync bits, but its layer is 0.
		if (head.size() >= 2 && head[0] == 0xff && (head[1] & 0xe0) == 0xe0 && (head[1] & 0x06) != 0)
			return L", it looks like an MP3";

		if (head.size() >= 2 && head[0] == 0xff && (head[1] & 0xf6) == 0xf0)
			return L", it looks like an AAC";

		if (head.size() >= 4 && !memcmp(head.data(), "\x30\x26\xb2\x75", 4))
			return L", it looks like a WMA";

		if (head.size() >= 4 && !memcmp(head.data(), "OggS", 4))
			return L", it looks like an Ogg";

		if (head.size() >= 4 && !memcmp(head.data(), "fLaC", 4))
			return L", it looks like a FLAC";

		if (head.size() >= 12 && !memcmp(head.data() + 4, "ftyp", 4))
			return L", it looks like an MP4 or M4A";

		return L"";
	}

	std::wstring describe_wav_problem(const std::wstring &path)
	{
		std::vector<uint8_t> head;
		DWORD error = 0;
		wchar_t detail[192];

		if (!read_head(path, &head, &error)) {
			swprintf_s(detail, L"it cannot be read (error %u)", error);
			return detail;
		}

		if (head.size() < 44)
			return L"it is too short to hold a wav header";

		if (read32(head, 0) != fourcc('R', 'I', 'F', 'F') || read32(head, 8) != fourcc('W', 'A', 'V', 'E'))
			return std::wstring(L"it is not a RIFF WAVE file") + wrong_format_hint(head);

		WavHead wav = scan_wav_chunks(head);

		if (!wav.fmt_chunk)
			return L"it has no fmt chunk";

		if (!wav.data_chunk)
			return L"it has no data chunk";

		const wchar_t *name = format_name(wav.format);

		// A supported format and a rejected file leaves the data itself:
		// truncated, or longer than the header says.
		if (wav.format == 0x0001 || wav.format == 0x0002 || wav.format == 0x0003) {
			swprintf_s(detail, L"its header reads as %ls, %u channels, %u-bit, %u Hz, so the file itself is damaged",
					name, wav.channels, wav.bits, wav.rate);
			return detail;
		}

		if (name)
			swprintf_s(detail, L"it holds %ls data, which XAudio2 does not take - convert it to 16-bit PCM", name);
		else
			swprintf_s(detail, L"its format tag %u is not one XAudio2 takes - convert it to 16-bit PCM", wav.format);

		return detail;
	}
}
