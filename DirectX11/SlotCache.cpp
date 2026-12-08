#include "SlotCache.h"

#include <algorithm>

#include "log.h"
#include "profiling.h"

enum StageIndex { VS, HS, DS, GS, PS, CS };

static const wchar_t STAGE_LETTERS[] = L"vhdgpc";

static int stage_index(wchar_t shader_type)
{
	for (int i = 0; STAGE_LETTERS[i]; i++) {
		if (STAGE_LETTERS[i] == shader_type)
			return i;
	}

	return -1;
}

#pragma region ContextCalls

// D3D11 splits the pipeline per shader stage,
// as six near-identical methods where one with a stage argument would have done.
// A stage is spelled out here once, for every caller of the cache.

static void context_get_shader_resources(ID3D11DeviceContext1 *context, int index, UINT first, UINT count,
		ID3D11ShaderResourceView **views)
{
	switch (index) {
		case VS: context->VSGetShaderResources(first, count, views); break;
		case HS: context->HSGetShaderResources(first, count, views); break;
		case DS: context->DSGetShaderResources(first, count, views); break;
		case GS: context->GSGetShaderResources(first, count, views); break;
		case PS: context->PSGetShaderResources(first, count, views); break;
		case CS: context->CSGetShaderResources(first, count, views); break;
	}
}

static void context_set_shader_resources(ID3D11DeviceContext1 *context, int index, UINT first, UINT count,
		ID3D11ShaderResourceView *const *views)
{
	switch (index) {
		case VS: context->VSSetShaderResources(first, count, views); break;
		case HS: context->HSSetShaderResources(first, count, views); break;
		case DS: context->DSSetShaderResources(first, count, views); break;
		case GS: context->GSSetShaderResources(first, count, views); break;
		case PS: context->PSSetShaderResources(first, count, views); break;
		case CS: context->CSSetShaderResources(first, count, views); break;
	}

	Profiling::shader_resource_bind_calls++;
	Profiling::shader_resource_slots_bound += count;
}

static void context_get_constant_buffers(ID3D11DeviceContext1 *context, int index, UINT first, UINT count,
		ID3D11Buffer **buffers, UINT *cb_first, UINT *cb_counts)
{
	switch (index) {
		case VS: context->VSGetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case HS: context->HSGetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case DS: context->DSGetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case GS: context->GSGetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case PS: context->PSGetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case CS: context->CSGetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
	}
}

static void context_set_constant_buffers(ID3D11DeviceContext1 *context, int index, UINT first, UINT count,
		ID3D11Buffer *const *buffers)
{
	switch (index) {
		case VS: context->VSSetConstantBuffers(first, count, buffers); break;
		case HS: context->HSSetConstantBuffers(first, count, buffers); break;
		case DS: context->DSSetConstantBuffers(first, count, buffers); break;
		case GS: context->GSSetConstantBuffers(first, count, buffers); break;
		case PS: context->PSSetConstantBuffers(first, count, buffers); break;
		case CS: context->CSSetConstantBuffers(first, count, buffers); break;
	}

	Profiling::constant_buffer_bind_calls++;
	Profiling::constant_buffer_slots_bound += count;
}

// Binds a window of each buffer rather than all of it.
static void context_set_constant_buffer_regions(ID3D11DeviceContext1 *context, int index, UINT first, UINT count,
		ID3D11Buffer *const *buffers, const UINT *cb_first, const UINT *cb_counts)
{
	switch (index) {
		case VS: context->VSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case HS: context->HSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case DS: context->DSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case GS: context->GSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case PS: context->PSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case CS: context->CSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
	}

	Profiling::constant_buffer_bind_calls++;
	Profiling::constant_buffer_slots_bound += count;
}

// The outputs are what a draw writes to, and what a view in a t slot must not alias.
static void context_get_outputs(ID3D11DeviceContext1 *context, ID3D11RenderTargetView **rtvs, ID3D11DepthStencilView **dsv,
		ID3D11UnorderedAccessView **om_uavs, ID3D11UnorderedAccessView **cs_uavs, ID3D11Buffer **so_targets)
{
	context->OMGetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv,
			0, D3D11_PS_CS_UAV_REGISTER_COUNT, om_uavs);
	context->CSGetUnorderedAccessViews(0, D3D11_1_UAV_SLOT_COUNT, cs_uavs);
	context->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, so_targets);
}

#pragma endregion ContextCalls

struct SlotCache::Helpers {
#pragma region SlotValues

	static void add_ref(ID3D11ShaderResourceView *view) { if (view) view->AddRef(); }
	static void release(ID3D11ShaderResourceView *view) { if (view) view->Release(); }
	static bool same(ID3D11ShaderResourceView *a, ID3D11ShaderResourceView *b) { return a == b; }

	static void add_ref(ID3D11Buffer *buffer) { if (buffer) buffer->AddRef(); }
	static void release(ID3D11Buffer *buffer) { if (buffer) buffer->Release(); }

	static void add_ref(const ConstantBuffer &cb) { add_ref(cb.buffer); }
	static void release(const ConstantBuffer &cb) { release(cb.buffer); }

	static bool same(const ConstantBuffer &a, const ConstantBuffer &b)
	{
		if (a.buffer != b.buffer || a.region != b.region)
			return false;

		return !a.region || (a.first == b.first && a.count == b.count);
	}

	static ConstantBuffer make_constant_buffer(ID3D11Buffer *buffer, UINT first, UINT count)
	{
		ConstantBuffer cb = { buffer, first, count, count != 0, false };

		cb.shareable = can_share_call(cb);

		return cb;
	}

	// The buffer's description, or false for anything that is not a buffer a constant buffer slot takes.
	// The type is asked before the description:
	// the pointer may come from a cast of any resource.
	static bool constant_buffer_desc(ID3D11Buffer *buffer, D3D11_BUFFER_DESC *desc)
	{
		D3D11_RESOURCE_DIMENSION dimension;
		buffer->GetType(&dimension);
		if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
			return false;

		buffer->GetDesc(desc);

		return desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER;
	}

	// A window is given in constants, and both ends must be multiples of 16 of them.
	static bool valid_window(UINT first, UINT count)
	{
		return !(first % 16) && !(count % 16) && count && count <= D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
	}

	// The runtime drops the whole call if any one buffer or window in it is invalid,
	// so what it would reject, or what this cannot tell is valid, is bound on its own.
	static bool can_share_call(const ConstantBuffer &cb)
	{
		if (cb.region && !valid_window(cb.first, cb.count))
			return false;

		if (!cb.buffer)
			return true;

		D3D11_BUFFER_DESC desc;
		if (!constant_buffer_desc(cb.buffer, &desc))
			return false;

		return !cb.region || (uint64_t)cb.first + cb.count <= desc.ByteWidth / 16;
	}

#pragma endregion SlotValues

#pragma region Tables

	// The new reference first: the one being replaced may be this very one.
	template <typename Slot>
	static void assign(Slot &dst, const Slot &src)
	{
		add_ref(src);
		Slot old = dst;
		dst = src;
		release(old);
	}

	template <typename Slot, unsigned N>
	static void set_current(SlotCache::Table<Slot, N> &table, unsigned i, const Slot &slot)
	{
		assign(table.current[i], slot);
		table.has.set(i);
		table.dirty[i] = !(table.known[i] && same(table.context[i], slot));
	}

	// For a value just read from the context: both sides hold it.
	template <typename Slot, unsigned N>
	static void set_both(SlotCache::Table<Slot, N> &table, unsigned i, const Slot &slot)
	{
		assign(table.current[i], slot);
		assign(table.context[i], slot);
		table.has.set(i);
		table.known.set(i);
		table.dirty.reset(i);
	}

	template <typename Slot, unsigned N>
	static void mark_flushed(SlotCache::Table<Slot, N> &table, unsigned i)
	{
		assign(table.context[i], table.current[i]);
		table.known.set(i);
		table.dirty.reset(i);
	}

	// The masks and pointers are cleared before the references go,
	// so a release that ends up back here finds nothing left to release.
	template <typename Slot, unsigned N>
	static void drop(SlotCache::Table<Slot, N> &table, unsigned i)
	{
		Slot current = table.current[i];
		Slot context = table.context[i];

		table.current[i] = Slot();
		table.context[i] = Slot();
		table.has.reset(i);
		table.known.reset(i);
		table.dirty.reset(i);

		release(current);
		release(context);
	}

	template <typename Slot, unsigned N>
	static void drop_all(SlotCache::Table<Slot, N> &table)
	{
		if (!table.has.any() && !table.known.any())
			return;

		for (unsigned i = 0; i < N; i++) {
			if (table.has[i] || table.known[i])
				drop(table, i);
		}
	}

	// Calls fetch(first, count) for each contiguous run of slots in the range that have no current value.
	template <typename Slot, unsigned N, typename Fetch>
	static void fill_missing(const SlotCache::Table<Slot, N> &table, unsigned first, unsigned count, Fetch fetch)
	{
		unsigned i = first;
		unsigned end = first + count;

		while (i < end) {
			if (table.has[i]) {
				i++;
				continue;
			}

			unsigned run_end = i + 1;
			while (run_end < end && !table.has[run_end])
				run_end++;

			fetch(i, run_end - i);
			i = run_end;
		}
	}

	template <typename Slot, unsigned N>
	static unsigned dirty_run_end(const SlotCache::Table<Slot, N> &table, unsigned first)
	{
		unsigned end = first + 1;

		while (end < N && table.dirty[end])
			end++;

		return end;
	}

	// Slots bound with and without a window are different calls, so a run ends where that changes.
	// A slot that cannot share a call is a run of its own.
	static unsigned constant_buffer_run_end(const SlotCache::Table<ConstantBuffer, SlotCache::CB_SLOT_COUNT> &table, unsigned first)
	{
		if (!table.current[first].shareable)
			return first + 1;

		unsigned end = first + 1;

		while (end < SlotCache::CB_SLOT_COUNT && table.dirty[end]
				&& table.current[end].region == table.current[first].region
				&& table.current[end].shareable)
			end++;

		return end;
	}

	static void gather_constant_buffers(const SlotCache::Table<ConstantBuffer, SlotCache::CB_SLOT_COUNT> &table, unsigned first, unsigned end,
			ID3D11Buffer **buffers, UINT *cb_first, UINT *cb_counts)
	{
		for (unsigned i = first; i < end; i++) {
			buffers[i - first] = table.current[i].buffer;
			cb_first[i - first] = table.current[i].first;
			cb_counts[i - first] = table.current[i].count;
		}
	}

#pragma endregion Tables

#pragma region Outputs

	// The resource is only compared, never used, so the reference is not kept.
	static ID3D11Resource *identity(ID3D11View *view)
	{
		ID3D11Resource *resource = nullptr;

		view->GetResource(&resource);
		release(resource);

		return resource;
	}

	static void release(ID3D11Resource *resource) { if (resource) resource->Release(); }

	template <typename View>
	static void add_output(SlotCache &cache, View *view)
	{
		if (!view)
			return;

		cache.outputs[cache.output_count++] = identity(view);
		view->Release();
	}

	template <typename View, unsigned N>
	static void add_outputs(SlotCache &cache, View *const (&views)[N])
	{
		for (View *view : views)
			add_output(cache, view);
	}

	static bool is_output(const SlotCache &cache, ID3D11View *view)
	{
		if (!view)
			return false;

		ID3D11Resource *resource = identity(view);

		return std::find(cache.outputs, cache.outputs + cache.output_count, resource) != cache.outputs + cache.output_count;
	}

	// Both values are checked: the current one may not have reached the context yet, and the context's may be replaced.
	static bool conflicts(const SlotCache &cache, const SlotCache::Table<ID3D11ShaderResourceView*, SlotCache::SRV_SLOT_COUNT> &table, unsigned i)
	{
		return (table.has[i] && is_output(cache, table.current[i]))
			|| (table.known[i] && is_output(cache, table.context[i]));
	}

#pragma endregion Outputs
};

SlotCache::SlotCache() :
	stages(),
	outputs(),
	output_count(0),
	outputs_known(false)
{
}

SlotCache::~SlotCache()
{
	Reset();
}

int SlotCache::FindStage(wchar_t shader_type, UINT first, UINT count, unsigned slot_count)
{
	int index = stage_index(shader_type);

	if (index < 0) {
		LogOverlay(LOG_DIRE, "BUG: Unknown shader type: \"%C\"\n", shader_type);
		return -1;
	}

	if (first > slot_count || count > slot_count - first) {
		LogOverlay(LOG_DIRE, "BUG: Slots %u..%u of \"%C\" are out of range\n", first, first + count, shader_type);
		return -1;
	}

	return index;
}

void SlotCache::GetShaderResources(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11ShaderResourceView **views)
{
	int index = FindStage(shader_type, first, count, SRV_SLOT_COUNT);
	if (index < 0) {
		std::fill_n(views, count, nullptr);
		return;
	}

	FillShaderResources(context, index, first, count);

	Table<ID3D11ShaderResourceView*, SRV_SLOT_COUNT> &table = stages[index].srv;
	for (UINT i = 0; i < count; i++) {
		views[i] = table.current[first + i];
		Helpers::add_ref(views[i]);
	}
}

void SlotCache::GetConstantBuffers(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11Buffer **buffers, UINT *cb_first, UINT *cb_counts)
{
	int index = FindStage(shader_type, first, count, CB_SLOT_COUNT);
	if (index < 0) {
		std::fill_n(buffers, count, nullptr);
		std::fill_n(cb_first, count, 0);
		std::fill_n(cb_counts, count, 0);
		return;
	}

	FillConstantBuffers(context, index, first, count);

	Table<ConstantBuffer, CB_SLOT_COUNT> &table = stages[index].cb;
	for (UINT i = 0; i < count; i++) {
		const ConstantBuffer &cb = table.current[first + i];

		buffers[i] = cb.buffer;
		Helpers::add_ref(cb);
		cb_first[i] = cb.region ? cb.first : 0;
		cb_counts[i] = cb.region ? cb.count : 0;
	}
}

void SlotCache::SetShaderResources(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11ShaderResourceView *const *views)
{
	int index = FindStage(shader_type, first, count, SRV_SLOT_COUNT);
	if (index < 0)
		return;

	for (UINT i = 0; i < count; i++) {
		if (IsOutput(context, views[i])) {
			// D3D resolves output/SRV hazards (overlapping subresources, read-only depth) by its own rules,
			// which are not emulated here: it is asked, and its answer is read back when needed.
			context_set_shader_resources(context, index, first + i, 1, &views[i]);
			Helpers::drop(stages[index].srv, first + i);
			continue;
		}

		Helpers::set_current(stages[index].srv, first + i, views[i]);
	}
}

void SlotCache::SetConstantBuffers(wchar_t shader_type, UINT first, UINT count, ID3D11Buffer *const *buffers,
		const UINT *cb_first, const UINT *cb_counts)
{
	int index = FindStage(shader_type, first, count, CB_SLOT_COUNT);
	if (index < 0)
		return;

	for (UINT i = 0; i < count; i++)
		Helpers::set_current(stages[index].cb, first + i, Helpers::make_constant_buffer(buffers[i], cb_first[i], cb_counts[i]));
}

bool SlotCache::CanBindConstantBuffers(UINT count, ID3D11Buffer *const *buffers, const UINT *cb_first, const UINT *cb_counts)
{
	for (UINT i = 0; i < count; i++) {
		if (!Helpers::make_constant_buffer(buffers[i], cb_first[i], cb_counts[i]).shareable)
			return false;
	}

	return true;
}

void SlotCache::FillShaderResources(ID3D11DeviceContext1 *context, int index, UINT first, UINT count)
{
	Table<ID3D11ShaderResourceView*, SRV_SLOT_COUNT> &table = stages[index].srv;

	Helpers::fill_missing(table, first, count, [&](unsigned run_first, unsigned run_count) {
		ID3D11ShaderResourceView *views[SRV_SLOT_COUNT] = {};

		context_get_shader_resources(context, index, run_first, run_count, views);

		for (unsigned i = 0; i < run_count; i++) {
			Helpers::set_both(table, run_first + i, views[i]);
			Helpers::release(views[i]);
		}
	});
}

void SlotCache::FillConstantBuffers(ID3D11DeviceContext1 *context, int index, UINT first, UINT count)
{
	Table<ConstantBuffer, CB_SLOT_COUNT> &table = stages[index].cb;

	Helpers::fill_missing(table, first, count, [&](unsigned run_first, unsigned run_count) {
		ID3D11Buffer *buffers[CB_SLOT_COUNT] = {};
		UINT cb_first[CB_SLOT_COUNT] = {};
		UINT cb_counts[CB_SLOT_COUNT] = {};

		context_get_constant_buffers(context, index, run_first, run_count, buffers, cb_first, cb_counts);

		for (unsigned i = 0; i < run_count; i++) {
			// What the context reports is a window whichever call bound it, and is kept as one:
			Helpers::set_both(table, run_first + i, ConstantBuffer{ buffers[i], cb_first[i], cb_counts[i], true, true });
			Helpers::release(buffers[i]);
		}
	});
}

void SlotCache::Flush(ID3D11DeviceContext1 *context, DropListener &listener)
{
	for (int index = 0; index < static_cast<int>(STAGE_COUNT); index++) {
		if (stages[index].srv.dirty.any())
			FlushShaderResources(context, index);
		if (stages[index].cb.dirty.any())
			FlushConstantBuffers(context, index, listener);
	}
}

// Gaps are never filled in: that would need the slot's binding, and a slot nobody wrote must stay as it is.
void SlotCache::FlushShaderResources(ID3D11DeviceContext1 *context, int index)
{
	Table<ID3D11ShaderResourceView*, SRV_SLOT_COUNT> &table = stages[index].srv;

	for (unsigned first = 0; first < SRV_SLOT_COUNT; first++) {
		if (!table.dirty[first])
			continue;

		unsigned end = Helpers::dirty_run_end(table, first);

		context_set_shader_resources(context, index, first, end - first, &table.current[first]);

		for (unsigned i = first; i < end; i++)
			Helpers::mark_flushed(table, i);

		first = end - 1;
	}
}

void SlotCache::FlushConstantBuffers(ID3D11DeviceContext1 *context, int index, DropListener &listener)
{
	Table<ConstantBuffer, CB_SLOT_COUNT> &table = stages[index].cb;

	for (unsigned first = 0; first < CB_SLOT_COUNT; first++) {
		if (!table.dirty[first])
			continue;

		bool shareable = table.current[first].shareable;
		unsigned end = Helpers::constant_buffer_run_end(table, first);

		ID3D11Buffer *buffers[CB_SLOT_COUNT];
		UINT cb_first[CB_SLOT_COUNT];
		UINT cb_counts[CB_SLOT_COUNT];

		Helpers::gather_constant_buffers(table, first, end, buffers, cb_first, cb_counts);

		if (table.current[first].region)
			context_set_constant_buffer_regions(context, index, first, end - first, buffers, cb_first, cb_counts);
		else
			context_set_constant_buffers(context, index, first, end - first, buffers);

		// The runtime may have rejected a bind it was handed alone, so what it holds is not known:
		for (unsigned i = first; i < end; i++) {
			if (shareable) {
				Helpers::mark_flushed(table, i);
				continue;
			}

			Helpers::drop(table, i);
			listener.OnSlotDropped(SlotKind::CONSTANT_BUFFER, STAGE_LETTERS[index], i);
		}

		first = end - 1;
	}
}

void SlotCache::QueryOutputs(ID3D11DeviceContext1 *context)
{
	ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView *dsv = nullptr;
	ID3D11UnorderedAccessView *om_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
	ID3D11UnorderedAccessView *cs_uavs[D3D11_1_UAV_SLOT_COUNT] = {};
	ID3D11Buffer *so_targets[D3D11_SO_BUFFER_SLOT_COUNT] = {};

	context_get_outputs(context, rtvs, &dsv, om_uavs, cs_uavs, so_targets);

	output_count = 0;
	Helpers::add_outputs(*this, rtvs);
	Helpers::add_output(*this, dsv);
	Helpers::add_outputs(*this, om_uavs);
	Helpers::add_outputs(*this, cs_uavs);
	for (ID3D11Buffer *target : so_targets) {
		if (!target)
			continue;

		outputs[output_count++] = target;
		target->Release();
	}

	outputs_known = true;
}

bool SlotCache::IsOutput(ID3D11DeviceContext1 *context, ID3D11View *view)
{
	if (!view)
		return false;

	if (!outputs_known)
		QueryOutputs(context);

	return Helpers::is_output(*this, view);
}

void SlotCache::OnOutputsChanged(ID3D11DeviceContext1 *context, DropListener &listener)
{
	QueryOutputs(context);

	if (!output_count)
		return;

	for (int index = 0; index < static_cast<int>(STAGE_COUNT); index++) {
		Table<ID3D11ShaderResourceView*, SRV_SLOT_COUNT> &table = stages[index].srv;

		for (unsigned i = 0; i < SRV_SLOT_COUNT; i++) {
			if (!Helpers::conflicts(*this, table, i))
				continue;

			Helpers::drop(table, i);
			listener.OnSlotDropped(SlotKind::SHADER_RESOURCE, STAGE_LETTERS[index], i);
		}
	}
}

void SlotCache::Reset()
{
	output_count = 0;
	outputs_known = false;

	for (Stage &stage : stages) {
		Helpers::drop_all(stage.srv);
		Helpers::drop_all(stage.cb);
	}
}
