#include "CmdState.h"

void Dx12ResetCmdState(Dx12CmdState *state, ID3D12PipelineState *pipeline)
{
	memset(state, 0, sizeof(*state));
	state->pipeline = pipeline;
	state->blend_factor[0] = state->blend_factor[1] = state->blend_factor[2] = state->blend_factor[3] = 1.0f;
}

static const D3D12_SHADER_VISIBILITY stage_visibility[DX12_STAGE_COUNT] = {
	D3D12_SHADER_VISIBILITY_VERTEX,
	D3D12_SHADER_VISIBILITY_PIXEL,
	D3D12_SHADER_VISIBILITY_GEOMETRY,
	D3D12_SHADER_VISIBILITY_HULL,
	D3D12_SHADER_VISIBILITY_DOMAIN,
	D3D12_SHADER_VISIBILITY_ALL,
};

bool Dx12ResolveRootConstants(const Dx12CmdState &state, const Dx12RootSignatureInfo &signature, Dx12ShaderStage stage,
		UINT reg, UINT *index)
{
	const auto &arguments = stage == DX12_STAGE_CS ? state.compute : state.graphics;
	if (!arguments.constants_set)
		return false;
	for (UINT i = 0; i < signature.parameters.size(); ++i) {
		const auto &parameter = signature.parameters[i];
		if (parameter.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || parameter.space || parameter.reg != reg ||
		    (parameter.visibility != D3D12_SHADER_VISIBILITY_ALL && parameter.visibility != stage_visibility[stage]))
			continue;
		*index = i;
		return (arguments.constants_set & parameter.constant_mask(0, parameter.constant_count)) != 0;
	}
	return false;
}

bool Dx12ReadRootConstants(const Dx12CmdState &state, const Dx12RootSignatureInfo &signature, Dx12ShaderStage stage,
		UINT reg, UINT offset, void *data, UINT bytes)
{
	UINT index;
	if (!bytes || !Dx12ResolveRootConstants(state, signature, stage, reg, &index))
		return false;
	const auto &parameter = signature.parameters[index];
	const UINT size = parameter.constant_count * sizeof(UINT);
	if (bytes > size || offset > size - bytes)
		return false;
	const UINT first = offset / sizeof(UINT);
	const UINT last = (offset + bytes - 1) / sizeof(UINT);
	const auto mask = parameter.constant_mask(first, last - first + 1);
	const auto &arguments = stage == DX12_STAGE_CS ? state.compute : state.graphics;
	if ((arguments.constants_set & mask) != mask)
		return false;
	memcpy(data, reinterpret_cast<const BYTE*>(arguments.constants + parameter.constant_offset) + offset, bytes);
	return true;
}

bool Dx12LocateRegister(const Dx12RootSignatureInfo *signature, Dx12ShaderStage stage, D3D12_DESCRIPTOR_RANGE_TYPE type,
		UINT space, UINT reg, Dx12RegisterLocation *location)
{
	D3D12_ROOT_PARAMETER_TYPE descriptor_type;
	size_t i;

	switch (type) {
		case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: descriptor_type = D3D12_ROOT_PARAMETER_TYPE_SRV; break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: descriptor_type = D3D12_ROOT_PARAMETER_TYPE_UAV; break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: descriptor_type = D3D12_ROOT_PARAMETER_TYPE_CBV; break;
		// Samplers are only in tables, and only asked about to tell why a
		// shader of a mod was refused: the static ones are not known
		case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER: descriptor_type = (D3D12_ROOT_PARAMETER_TYPE)-1; break;
		default: return false;
	}

	for (i = 0; i < signature->parameters.size() && i < DX12_MAX_ROOT_ARGUMENTS; i++) {
		const Dx12RootParameter *parameter = &signature->parameters[i];

		if (parameter->visibility != D3D12_SHADER_VISIBILITY_ALL && parameter->visibility != stage_visibility[stage])
			continue;

		if (parameter->type == descriptor_type) {
			if (parameter->space != space || parameter->reg != reg)
				continue;
			location->parameter = (UINT)i;
			location->table = false;
			location->offset = 0;
			return true;
		}

		if (parameter->type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			continue;

		for (const Dx12RootRange &range : parameter->ranges) {
			if (range.type != type || range.space != space || reg < range.base || reg - range.base >= range.count)
				continue;
			if (reg - range.base > UINT_MAX - range.offset)
				return false;
			location->parameter = (UINT)i;
			location->table = true;
			location->offset = range.offset + (reg - range.base);
			return true;
		}
	}

	return false;
}

bool Dx12LocateRegister(const Dx12RootSignatureInfo *signature, Dx12ShaderStage stage, D3D12_DESCRIPTOR_RANGE_TYPE type,
		UINT reg, Dx12RegisterLocation *location)
{
	if (reg > UINT8_MAX || (UINT)type > D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
		return Dx12LocateRegister(signature, stage, type, 0, reg, location);

	// Recording threads may populate the same slot concurrently. A collision
	// only evicts the previous key; the key and offset are published together.
	static_assert(std::atomic<Dx12RootSignatureInfo::RegisterEntry>::is_always_lock_free);
	auto &slot = signature->registers[(reg ^ (stage << 3) ^ (type << 4)) % std::size(signature->registers)];
	const auto entry = slot.load(std::memory_order_relaxed);
	if (entry.stage == stage && entry.type == type && entry.reg == reg) {
		if (entry.parameter == DX12_MAX_ROOT_ARGUMENTS)
			return false;
		location->parameter = entry.parameter;
		location->table = signature->parameters[entry.parameter].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		location->offset = entry.offset;
		return true;
	}

	const bool found = Dx12LocateRegister(signature, stage, type, 0, reg, location);
	slot.store({found ? location->offset : 0, (BYTE)stage, (BYTE)type, (BYTE)reg,
		(BYTE)(found ? location->parameter : DX12_MAX_ROOT_ARGUMENTS)}, std::memory_order_relaxed);
	return found;
}

bool Dx12ResolveRegister(const Dx12CmdState *state, const Dx12RootSignatureInfo *signature, Dx12ShaderStage stage,
		D3D12_DESCRIPTOR_RANGE_TYPE type, UINT reg, Dx12DescriptorSlot *view, UINT16 *stride)
{
	const Dx12RootArguments *arguments = stage == DX12_STAGE_CS ? &state->compute : &state->graphics;
	const Dx12DescriptorSlot *slot;
	Dx12RegisterLocation location;

	if (!Dx12LocateRegister(signature, stage, type, reg, &location))
		return false;
	if (!(arguments->set & (1ull << location.parameter)))
		return false;

	if (!location.table) {
		if (stride)
			*stride = 0;
		memset(view, 0, sizeof(*view));
		view->kind = type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? DX12_VIEW_SRV
			: type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? DX12_VIEW_UAV : DX12_VIEW_CBV;
		view->offset = arguments->values[location.parameter];
		return true;
	}

	slot = Dx12SlotFromGpuHandle(state->view_heap, arguments->values[location.parameter], location.offset);
	if (!slot)
		return false;
	*view = state->view_heap->ReadSlot(slot, stride);
	return view->kind != DX12_VIEW_NONE;
}

bool Dx12ResolveRegister(const Dx12CmdState *state, Dx12ShaderStage stage, D3D12_DESCRIPTOR_RANGE_TYPE type,
		UINT reg, Dx12DescriptorSlot *view)
{
	const Dx12RootArguments *arguments = stage == DX12_STAGE_CS ? &state->compute : &state->graphics;
	const Dx12RootSignatureInfo *signature = arguments->signature ? Dx12FindRootSignature(arguments->signature) : NULL;

	return signature && Dx12ResolveRegister(state, signature, stage, type, reg, view);
}
