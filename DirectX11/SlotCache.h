#pragma once

#include <d3d11_1.h>
#include <bitset>

// What the command list runtime believes the shader resource (t) and constant buffer (cb) slots hold,
// kept between the D3D11 context and the INI runtime:
// reads are answered from it after the first, and writes stay in it until the pipeline needs them.
//
// Each slot has a current value, which is what the runtime sees,
// and the value the context is known to hold, if it has been read or written since the cache was last emptied.
// A slot is dirty while the two differ, or while the current one was set without the context's being known.
//
// The runtime flushes it before anything that reads what is bound,
// and empties it at the end of every top level run, so nothing outside a run sees it.
// While held (see SlotCacheHold) that happens when the hold ends instead.
class SlotCache {
public:
	SlotCache();
	~SlotCache();
	SlotCache(const SlotCache&) = delete;
	SlotCache& operator=(const SlotCache&) = delete;

	// Every view comes back AddRef'd, null for a slot that is empty.
	// The slots of a stage or range that does not exist come back null and are reported as a bug.
	void GetShaderResources(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
			ID3D11ShaderResourceView **views);

	// Windows are given in constants of 16 bytes, as XXGetConstantBuffers1 gives them.
	// A buffer bound whole, rather than with a window, comes back with both at 0.
	void GetConstantBuffers(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
			ID3D11Buffer **buffers, UINT *cb_first, UINT *cb_counts);

	// A slot last confirmed before the outputs last changed is written to the context at once,
	// since the context may have unbound its view when it became an output.
	void SetShaderResources(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
			ID3D11ShaderResourceView *const *views);

	// A slot with a window count of 0 binds its whole buffer.
	// A driver may refuse to support constant buffer offsetting, so a window is only sent where one was asked for.
	void SetConstantBuffers(wchar_t shader_type, UINT first, UINT count, ID3D11Buffer *const *buffers,
			const UINT *cb_first, const UINT *cb_counts);

	// Whether the runtime would accept all of these in one call:
	// it drops the whole call if any buffer or window in it is invalid.
	// Windows are given as in SetConstantBuffers.
	static bool CanBindConstantBuffers(UINT count, ID3D11Buffer *const *buffers, const UINT *cb_first, const UINT *cb_counts);

	// Told of each slot dropped from the cache behind the caller's back,
	// so that it can drop what it derived from the old value.
	class DropListener {
	public:
		virtual void OnSlotDropped(wchar_t shader_type, unsigned slot) = 0;
	};

	// Sends every dirty slot to the context, one call per contiguous run of them.
	// A constant buffer the runtime may have rejected is dropped from the cache and reported.
	void Flush(ID3D11DeviceContext1 *context, DropListener &listener);

	// For after the outputs of the context changed, which Flush must have preceded:
	// binding a render target, depth target, UAV or stream output unbinds whatever view of the same resource is bound.
	// Which slots that hit is not asked: every shader resource slot confirmed before this is distrusted.
	void OnOutputsChanged();

	// Drops everything, pending writes included, so Flush first.
	void Reset();

	bool IsHeld() const { return hold_depth > 0; }

private:
	static const unsigned STAGE_COUNT = 6;
	static const unsigned SRV_SLOT_COUNT = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
	static const unsigned CB_SLOT_COUNT = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;

	struct ConstantBuffer {
		ID3D11Buffer *buffer;
		UINT first;
		UINT count;
		// False when the buffer is bound whole, in which case first and count are unused.
		bool region;
		// Whether the runtime accepts this on its own and in a call with others, which is fixed when it is recorded.
		bool shareable;
	};

	// A pointer is owned, and non-null, only while its bit in has (current) or known (context) is set.
	template <typename Slot, unsigned N>
	struct Table {
		Slot current[N];
		Slot context[N];
		std::bitset<N> has;
		std::bitset<N> known;
		std::bitset<N> dirty;
	};

	struct Stage {
		Table<ID3D11ShaderResourceView*, SRV_SLOT_COUNT> srv;
		// The output generation at which each slot's context value was last confirmed.
		uint32_t srv_generation[SRV_SLOT_COUNT];
		Table<ConstantBuffer, CB_SLOT_COUNT> cb;
	};

	// The helpers of SlotCache.cpp that work on the tables.
	struct Helpers;

	Stage stages[STAGE_COUNT];

	uint32_t output_generation;

	unsigned hold_depth;

	friend class SlotCacheHold;

	// The index of the stage in stages, or -1 when the stage or the range does not exist.
	static int FindStage(wchar_t shader_type, UINT first, UINT count, unsigned slot_count);
	void FillShaderResources(ID3D11DeviceContext1 *context, int index, UINT first, UINT count);
	void FillConstantBuffers(ID3D11DeviceContext1 *context, int index, UINT first, UINT count);
	void FlushShaderResources(ID3D11DeviceContext1 *context, int index);
	void FlushConstantBuffers(ID3D11DeviceContext1 *context, int index, DropListener &listener);
};

// Keeps the binds of the top level runs made while it lives in the cache,
// and flushes and empties it when the outermost hold ends.
class SlotCacheHold {
public:
	SlotCacheHold(SlotCache &cache, ID3D11DeviceContext1 *context);
	~SlotCacheHold();
	SlotCacheHold(const SlotCacheHold&) = delete;
	SlotCacheHold& operator=(const SlotCacheHold&) = delete;

private:
	SlotCache &cache;
	ID3D11DeviceContext1 *context;
};
