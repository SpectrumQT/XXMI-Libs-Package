#pragma once

#include <d3d11_1.h>
#include <bitset>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

// These values can now be exposed through draw_type and their values should
// not be changed. Any additions should be added to the end of the list.
enum class DrawCall {
	Invalid                      = 0,
	Draw                         = 1,
	DrawIndexed                  = 2,
	DrawInstanced                = 3,
	DrawIndexedInstanced         = 4,
	DrawInstancedIndirect        = 5,
	DrawIndexedInstancedIndirect = 6,
	DrawAuto                     = 7,
	Dispatch                     = 8,
	DispatchIndirect             = 9,
};

struct DrawCallInfo
{
	DrawCall type;

	UINT VertexCount, IndexCount, InstanceCount;
	UINT FirstVertex, FirstIndex, FirstInstance;
	UINT ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ;

	ID3D11Buffer **indirect_buffer;
	UINT args_offset;

	bool skip, hunting_skip;

	DrawCallInfo() :
		type(DrawCall::Invalid),
		VertexCount(0),
		IndexCount(0),
		InstanceCount(0),
		FirstVertex(0),
		FirstIndex(0),
		FirstInstance(0),
		ThreadGroupCountX(0),
		ThreadGroupCountY(0),
		ThreadGroupCountZ(0),
		indirect_buffer(NULL),
		args_offset(0),
		skip(false),
		hunting_skip(false)
	{}

	DrawCallInfo(DrawCall type,
			UINT VertexCount, UINT IndexCount, UINT InstanceCount,
			UINT FirstVertex, UINT FirstIndex, UINT FirstInstance,
			ID3D11Buffer **indirect_buffer, UINT args_offset,
			UINT ThreadGroupCountX = 0, UINT ThreadGroupCountY = 0, UINT ThreadGroupCountZ = 0) :
		type(type),
		VertexCount(VertexCount),
		IndexCount(IndexCount),
		InstanceCount(InstanceCount),
		FirstVertex(FirstVertex),
		FirstIndex(FirstIndex),
		FirstInstance(FirstInstance),
		ThreadGroupCountX(ThreadGroupCountX),
		ThreadGroupCountY(ThreadGroupCountY),
		ThreadGroupCountZ(ThreadGroupCountZ),
		indirect_buffer(indirect_buffer),
		args_offset(args_offset),
		skip(false),
		hunting_skip(false)
	{}
};

struct ModDraw {
	UINT count, instances, start;
	INT base_vertex;
	UINT start_instance;
	bool operator==(const ModDraw &) const = default;

	DrawCallInfo call_info(bool indexed) const
	{
		return {indexed ? DrawCall::DrawIndexedInstanced : DrawCall::DrawInstanced,
			indexed ? 0 : count, indexed ? count : 0, instances, indexed ? base_vertex : start,
			indexed ? start : 0, start_instance, nullptr, 0};
	}
};

namespace Dx12Ray { struct SkinFiles; }

struct ProjectedDraws {
	using Groups = std::bitset<1024>;
	struct Stream {
		UINT slot, source, stride, vertices;
		DXGI_FORMAT format;
	};
	struct Mesh {
		UINT source, width, indices;
		UINT blend_source = 0;
		UINT map_offset = 0, map_width = 0;
		std::vector<Stream> streams;
		std::shared_ptr<const Dx12Ray::SkinFiles> files;
	};
	std::vector<ModDraw> draws;
	std::vector<UINT> materials;
	std::shared_ptr<const Mesh> mesh;
	std::vector<std::pair<INT64, INT64>> bounds;
	std::optional<Groups> blend_groups;
	std::optional<bool> mod_enabled;
	bool hidden = false;
	std::optional<float> mesh_scale;
};

