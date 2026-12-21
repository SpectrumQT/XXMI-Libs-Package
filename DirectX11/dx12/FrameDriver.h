#pragma once

#include "PresentPass.h"

class FramePresenter {
public:
	UINT phase_buffer = UINT_MAX;
	virtual bool usable() const = 0;
	virtual bool select_buffer(bool post) = 0;
	virtual bool resolution(UINT &width, UINT &height) const = 0;
	virtual uint64_t submitted_draws() = 0;
	virtual ID3D11Resource *back_buffer() = 0;
	virtual bool buffer_usable(const ShimResource *resource) const = 0;
	virtual bool buffer_used() const = 0;
	virtual void submit(bool post) = 0;
	virtual void refresh_markers() {}
	virtual void prepare_pipelines() {}
	virtual void capture_window() {}
	virtual void frame_ended() {}
	virtual void frame_presented() {}
	virtual void dump_presented() {}
};

void FrameReloadConfig();

// The caller holds the shim lock. A successful begin owns the phase until end.
uint64_t FramePresentBegin(FramePresenter *presenter, bool state_only = false);
void FramePresentEnd(FramePresenter *presenter, uint64_t serial, HRESULT result);
void FramePresenterResized();
void FramePresenterReleased(FramePresenter *presenter);
void FramePresenterReplaced(FramePresenter *old, FramePresenter *replacement);
