#pragma once

#include <d3d11_1.h>
#include <util.h>

// A [Resource] with type = Video plays a video file into a texture of its
// own. The file is decoded on a thread of its own, on a D3D11 device of our
// own on the game's adapter, into a few shared textures. Where the resource
// is used, once per frame, the frame its clock is at is copied from one of
// those into its texture, on the device the engine runs on: the game's D3D11
// device, or the D3D12 shim's. The shim of the native Vulkan backend takes
// the frame from the CPU instead: the decoding thread reads each one back.

class CustomResource;

enum class VideoClock {
	INVALID,
	// The frame at the time since launch, as the time keyword has it
	TIME,
	// One frame per game frame from the first use of the resource
	FRAME_NUMBER,
};
static EnumName_t<const wchar_t *, VideoClock> VideoClockNames[] = {
	{L"time", VideoClock::TIME},
	{L"frame_number", VideoClock::FRAME_NUMBER},
	{NULL, VideoClock::INVALID}
};

enum class VideoAlpha {
	INVALID,
	NONE,
	// Colour in the top half of the video, alpha as the luma of the bottom half
	STACKED,
};
static EnumName_t<const wchar_t *, VideoAlpha> VideoAlphaNames[] = {
	{L"none", VideoAlpha::NONE},
	{L"stacked", VideoAlpha::STACKED},
	{NULL, VideoAlpha::INVALID}
};

struct VideoSettings {
	bool loop = true;
	double speed = 1.0;
	VideoClock clock = VideoClock::TIME;
	VideoAlpha alpha = VideoAlpha::NONE;
	unsigned pause_unused_frames = 30;
	// Waits for the exact frame of the clock each frame, for tests
	bool sync = false;
};

struct VideoStream;

class VideoResourceLock {
	SRWLOCK *lock;

public:
	explicit VideoResourceLock(SRWLOCK *lock) : lock(lock)
	{
		if (lock)
			AcquireSRWLockExclusive(lock);
	}

	~VideoResourceLock()
	{
		if (lock)
			ReleaseSRWLockExclusive(lock);
	}

	VideoResourceLock(const VideoResourceLock &) = delete;
	VideoResourceLock &operator=(const VideoResourceLock &) = delete;
};

// Call with the resource's video lock held, including for a cached null binding.
bool VideoOwnsTexture(const CustomResource *resource);
void VideoResolveBinding(const VideoStream *stream, ID3D11Resource *&texture, ID3D11View *&view, ID3D11Device *&device);

// Starts or resumes opening the file. The binding is null until the format
// is known, then zero-filled until a decoded frame is ready. Returns an
// abandoned stream for cleanup outside the resource lock.
VideoStream *VideoSubstantiate(CustomResource *resource, ID3D11Device *device, ID3D11DeviceContext *context,
		D3D11_BIND_FLAG bind_flags, float time, unsigned frame_number);
// For each use of the resource: copies in the frame of the clock, at most once
// per frame_number. On a deferred context the copy waits for VideoFrameEnd.
// Returns a detached failed stream for cleanup outside the resource lock.
VideoStream *VideoRefresh(CustomResource *resource, ID3D11DeviceContext *context, float time, unsigned frame_number);
// At present: releases the streams whose decoding device was removed, which
// are opened again at their next use, and with the immediate context of a
// D3D11 device, makes the copies of the uses on its deferred contexts
void VideoFrameEnd(ID3D11DeviceContext *immediate);
void VideoRelease(VideoStream *stream);
