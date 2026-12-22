#pragma once

#include "RasterDiagnostics.h"

#include <memory>

class FramePresenter;

namespace Dx12RasterLog {
struct Readback;
struct Screen {
	uint32_t generation, frame, submissions;
	std::shared_ptr<Readback> pixels;
};

void Write(Screen screen);

namespace Capture {
void Configure(uint32_t generation, bool active);
void SetSession(uint32_t generation);
void Submitted(const Batch &batch);
void Present(FramePresenter &presenter);
void Reset();

void Observe(const Section &section);
void Observe(const Batch &batch);
void Observe(Screen &screen);
}
}
