#pragma once

#include "../../../DirectX11/dx12/RayScene.h"
#include "../../../DirectX11/dx12/PipelineRegistry.h"
#include <dxcapi.h>

static D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC game_mesh(ID3D12Resource *vertices, ID3D12Resource *indices)
{
	D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC tri = {};
	tri.VertexBuffer = {vertices->GetGPUVirtualAddress(), sizeof(Vertex)};
	tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	tri.VertexCount = GAME_VERTICES;
	tri.IndexBuffer = indices->GetGPUVirtualAddress();
	tri.IndexFormat = DXGI_FORMAT_R32_UINT;
	tri.IndexCount = GAME_INDICES;
	return tri;
}

static void build_scene_level(ID3D12Device5 *dxr, ID3D12GraphicsCommandList4 *list,
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &build,
		Microsoft::WRL::ComPtr<ID3D12Resource> &result, Microsoft::WRL::ComPtr<ID3D12Resource> &scratch)
{
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes = {};
	dxr->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &sizes);
	result.Attach(create_buffer(sizes.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true));
	scratch.Attach(create_buffer((std::max)(sizes.ScratchDataSizeInBytes, sizes.UpdateScratchDataSizeInBytes), D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
	build.DestAccelerationStructureData = result->GetGPUVirtualAddress();
	build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
	list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = result.Get();
	list->ResourceBarrier(1, &barrier);
}

struct VisibilityProbe {
	bool dual_blas = false;
	static constexpr UINT bytes = 9 * 2 * sizeof(float);
	Microsoft::WRL::ComPtr<ID3D12Resource> bottom, top, bottom_scratch, top_scratch, rows, output, readback;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> dispatch;
	Microsoft::WRL::ComPtr<ID3D12Resource> arguments, planes, accessory, accessory_scratch;

	void Build(ID3D12GraphicsCommandList *commands, ID3D12Resource *vertices, ID3D12Resource *indices, bool partial,
			float x, ID3D12Resource *other = nullptr, bool parts = false, ID3D12Resource *alternate = nullptr,
			ID3D12Resource *cell_indices = nullptr, bool split_blas = false)
	{
		Microsoft::WRL::ComPtr<ID3D12Device5> dxr;
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> list;
		CHECK(device->QueryInterface(IID_PPV_ARGS(&dxr)));
		CHECK(commands->QueryInterface(IID_PPV_ARGS(&list)));
		transition(commands, vertices, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transition(commands, indices, D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		D3D12_RAYTRACING_GEOMETRY_DESC geometry[4] = {};
		geometry[0].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		geometry[0].Triangles = game_mesh(vertices, indices);
		if (partial)
			geometry[0].Triangles.IndexCount -= 3;
		for (UINT i = 1; i < ARRAYSIZE(geometry); ++i) {
			geometry[i] = geometry[0];
			geometry[i].Triangles.IndexBuffer += (7 * (GX - 1) + i - 1) * 6 * sizeof(UINT);
			geometry[i].Triangles.IndexCount = 6;
		}
		if (alternate) {
			transition(commands, alternate, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			geometry[1].Triangles.VertexBuffer.StartAddress = alternate->GetGPUVirtualAddress();
			geometry[1].Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
			geometry[1].Triangles.IndexBuffer = cell_indices->GetGPUVirtualAddress() + sizeof(UINT16);
		}
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blas = {}, tlas = {};
		blas.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		blas.Inputs.NumDescs = parts && !split_blas ? ARRAYSIZE(geometry) : 1;
		blas.Inputs.pGeometryDescs = geometry;
		if (parts)
			blas.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
		if (split_blas || dual_blas) {
			auto separate = blas;
			separate.Inputs.NumDescs = 1;
			separate.Inputs.pGeometryDescs = dual_blas ? geometry : &geometry[1];
			build_scene_level(dxr.Get(), list.Get(), separate, accessory, accessory_scratch);
		}
		build_scene_level(dxr.Get(), list.Get(), blas, bottom, bottom_scratch);
		if (parts) {
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			barrier.UAV.pResource = bottom_scratch.Get();
			list->ResourceBarrier(1, &barrier);
			blas.SourceAccelerationStructureData = blas.DestAccelerationStructureData;
			blas.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
			list->BuildRaytracingAccelerationStructure(&blas, 0, nullptr);
			barrier.UAV.pResource = bottom.Get();
			list->ResourceBarrier(1, &barrier);
		}

		if (alternate)
			transition(commands, alternate, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		D3D12_RAYTRACING_INSTANCE_DESC row = {};
		row.Transform[0][0] = row.Transform[1][1] = row.Transform[2][2] = 1;
		row.Transform[0][3] = x;
		row.InstanceMask = 255;
		row.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
		row.AccelerationStructure = blas.DestAccelerationStructureData;
		const UINT count = other ? (parts ? 14250 : 67) : (split_blas || dual_blas) ? 2 : 1;
		std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances(count, row);
		if (other) {
			instances.front().AccelerationStructure = other->GetGPUVirtualAddress();
			instances.front().Transform[0][3] = 2;
			for (UINT i = 1; i + 1 < count; ++i)
				instances[i].InstanceMask = 0;
		}
		if (split_blas || dual_blas) {
			auto &extra = instances[count - 2];
			extra.InstanceContributionToHitGroupIndex = dual_blas ? 3 : 0;
			extra.AccelerationStructure = accessory->GetGPUVirtualAddress();
			extra.Transform[0][3] = 4;
			extra.InstanceMask = 255;
		}
		rows.Attach(create_buffer(count * sizeof(row), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		void *data;
		CHECK(rows->Map(0, nullptr, &data));
		memcpy(data, instances.data(), count * sizeof(row));
		rows->Unmap(0, nullptr);
		tlas.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		tlas.Inputs.NumDescs = count;
		tlas.Inputs.InstanceDescs = rows->GetGPUVirtualAddress();
		build_scene_level(dxr.Get(), list.Get(), tlas, top, top_scratch);
	}

	void TraceParts(ID3D12CommandAllocator *allocator, bool primitives, ID3D12Resource *diffuse,
			ID3D12Resource *vertices = nullptr, ID3D12Resource *indices = nullptr)
	{
		using Microsoft::WRL::ComPtr;
		ComPtr<ID3D12Device5> dxr;
		ComPtr<ID3D12GraphicsCommandList4> list;
		CHECK(device->QueryInterface(IID_PPV_ARGS(&dxr)));
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list)));
		D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 13, 2}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3}};
		D3D12_ROOT_PARAMETER params[2] = {};
		for (UINT i = 0; i < 2; ++i) {
			params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[i].DescriptorTable = {1, ranges + i};
		}
		D3D12_ROOT_SIGNATURE_DESC local = {2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE}, global = {};
		ComPtr<ID3D12RootSignature> bindings, empty;
		bindings.Attach(root_signature(&local));
		empty.Attach(root_signature(&global));
		auto code = read_file(vertices ? "surface.cso" : primitives ? "primitives.cso" : "parts.cso");
		D3D12_EXPORT_DESC exports[] = {{L"TraceParts"}, {L"ReadPart"}, {L"SelectPart"}, {L"MissPart"}};
		D3D12_DXIL_LIBRARY_DESC lib = {{code.data(), code.size()}, ARRAYSIZE(exports), exports};
		D3D12_RAYTRACING_SHADER_CONFIG config = {4, 8};
		D3D12_RAYTRACING_PIPELINE_CONFIG pipe = {1};
		D3D12_HIT_GROUP_DESC hit = {L"Part", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"SelectPart", L"ReadPart"};
		D3D12_DESCRIPTOR_RANGE material = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, vertices ? 4u : 1u};
		D3D12_ROOT_PARAMETER texture = {};
		texture.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		texture.DescriptorTable = {1, &material};
		D3D12_ROOT_SIGNATURE_DESC surface = {1, &texture, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE};
		ComPtr<ID3D12RootSignature> hit_root;
		hit_root.Attach(root_signature(&surface));
		LPCWSTR name = L"TraceParts", part = L"Part";
		D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION hit_binding = {nullptr, 1, &part};
		D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION association = {nullptr, 1, &name};
		D3D12_STATE_SUBOBJECT objects[] = {
			{D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib},
			{D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hit},
			{D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &config},
			{D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipe},
			{D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, empty.GetAddressOf()},
			{D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, bindings.GetAddressOf()},
			{D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &association},
			{D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, hit_root.GetAddressOf()},
			{D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &hit_binding}};
		association.pSubobjectToAssociate = objects + 5;
		hit_binding.pSubobjectToAssociate = objects + 7;
		D3D12_STATE_OBJECT_DESC desc = {D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, ARRAYSIZE(objects), objects};
		ComPtr<ID3D12StateObject> state;
		ComPtr<ID3D12StateObjectProperties> props;
		CHECK(dxr->CreateStateObject(&desc, IID_PPV_ARGS(&state)));
		CHECK(state.As(&props));

		ComPtr<ID3D12Resource> upload, table, args;
		upload.Attach(create_buffer(384 + sizeof(D3D12_DISPATCH_RAYS_DESC), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		table.Attach(create_buffer(384, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
		args.Attach(create_buffer(sizeof(D3D12_DISPATCH_RAYS_DESC), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
		const auto base = table->GetGPUVirtualAddress();
		const auto uav = heap->GetGPUDescriptorHandleForHeapStart();
		const D3D12_GPU_DESCRIPTOR_HANDLE srv{uav.ptr + view_size};
		BYTE *data;
		CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&data)));
		memcpy(data, props->GetShaderIdentifier(name), 32);
		memcpy(data + 32, &srv, 8);
		memcpy(data + 40, &uav, 8);
		memcpy(data + 64, props->GetShaderIdentifier(L"MissPart"), 32);
		D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
		view.Format = DXGI_FORMAT_R32_UINT;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(diffuse, &view, {heap->GetCPUDescriptorHandleForHeapStart().ptr + 4 * view_size});
		ComPtr<ID3D12Resource> coordinates;
		if (vertices) {
			transition(list.Get(), vertices, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			transition(list.Get(), indices, D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			coordinates.Attach(create_buffer(GAME_VERTICES * 24, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
			auto handle = heap->GetCPUDescriptorHandleForHeapStart();
			handle.ptr += 5 * view_size;
			for (auto *resource : {vertices, coordinates.Get(), indices}) {
				view.Format = DXGI_FORMAT_R32_TYPELESS;
				view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				view.Buffer = {0, UINT(resource->GetDesc().Width / 4), 0, D3D12_BUFFER_SRV_FLAG_RAW};
				device->CreateShaderResourceView(resource, &view, handle);
				handle.ptr += view_size;
			}
		}
		const UINT64 material_table = uav.ptr + 4 * view_size;
		for (UINT i = 0; i < 4; ++i) {
			memcpy(data + 128 + 64 * i, props->GetShaderIdentifier(part), 32);
			memcpy(data + 160 + 64 * i, &material_table, 8);
		}
		D3D12_DISPATCH_RAYS_DESC rays = {{base, 64}, {base + 64, 32, 32}, {base + 128, 256, 64}, {}, 4, 1, 1};
		if (vertices ? dual_blas : accessory != nullptr)
			rays.Width = 5;
		memcpy(data + 384, &rays, sizeof(rays));
		upload->Unmap(0, nullptr);
		D3D12_INDIRECT_ARGUMENT_DESC action = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS};
		D3D12_COMMAND_SIGNATURE_DESC commands = {sizeof(rays), 1, &action};
		ComPtr<ID3D12CommandSignature> signature;
		CHECK(device->CreateCommandSignature(&commands, nullptr, IID_PPV_ARGS(&signature)));
		list->CopyBufferRegion(table.Get(), 0, upload.Get(), 0, 384);
		list->CopyBufferRegion(args.Get(), 0, upload.Get(), 384, 88);
		list->CopyBufferRegion(args.Get(), 88, upload.Get(), 472, 16);
		transition(list.Get(), table.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transition(list.Get(), args.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetComputeRootSignature(empty.Get());
		list->SetPipelineState1(state.Get());
		list->ExecuteIndirect(signature.Get(), 1, args.Get(), 0, nullptr, 0);
		if (vertices) {
			transition(list.Get(), indices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_INDEX_BUFFER);
			transition(list.Get(), vertices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		}
		transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, rays.Width * sizeof(float));
		transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->SetComputeRootSignature(root.Get());
		list->SetComputeRootDescriptorTable(0, srv);
		list->SetComputeRootDescriptorTable(1, uav);
		list->SetPipelineState(pipeline.Get());
		DispatchIndirect(list.Get(), false);
		transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), rays.Width * sizeof(float), output.Get(), 0, sizeof(float));
		transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		CHECK(list->Close());
		ID3D12CommandList *call = list.Get();
		queue->ExecuteCommandLists(1, &call);
		wait_for(signal());
		float *result;
		CHECK(readback->Map(0, nullptr, reinterpret_cast<void**>(&result)));
		printf("indirect %s: %.0f %.0f %.0f %.0f, inline: %.0f\n", vertices ? "surface" : primitives ? "primitives" : "parts",
			result[0], result[1], result[2], result[3], result[rays.Width]);
		if (rays.Width == 5)
			printf("second %s: %.0f\n", vertices ? "surface" : "cell", result[4]);
		readback->Unmap(0, nullptr);
	}

	void ShareAfterClose()
	{
		const UINT64 address = bottom->GetGPUVirtualAddress();
		BYTE *data;
		D3D12_RANGE no_read = {};
		CHECK(rows->Map(0, &no_read, reinterpret_cast<void**>(&data)));
		memcpy(data + offsetof(D3D12_RAYTRACING_INSTANCE_DESC, AccelerationStructure), &address, sizeof(address));
		rows->Unmap(0, nullptr);
	}

	void SetScene(ID3D12Resource *scene)
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
		desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		desc.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
		desc.RaytracingAccelerationStructure.Location = scene->GetGPUVirtualAddress();
		auto slot = heap->GetCPUDescriptorHandleForHeapStart();
		slot.ptr += 2 * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		device->CreateShaderResourceView(nullptr, &desc, slot);
	}

	void DispatchIndirect(ID3D12GraphicsCommandList *list, bool copy)
	{
		D3D12_DISPATCH_ARGUMENTS groups[] = {{0, 0, 0}, {1, 1, 1}};
		if (!dispatch) {
			D3D12_INDIRECT_ARGUMENT_DESC action = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
			D3D12_COMMAND_SIGNATURE_DESC command = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &action};
			CHECK(device->CreateCommandSignature(&command, nullptr, IID_PPV_ARGS(&dispatch)));
			arguments.Attach(create_buffer(sizeof(groups), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
			void *data;
			CHECK(arguments->Map(0, nullptr, &data));
			memcpy(data, groups, sizeof(groups));
			arguments->Unmap(0, nullptr);
		}
		if (copy)
			list->CopyBufferRegion(readback.Get(), 0, arguments.Get(), 0, sizeof(groups));
		list->ExecuteIndirect(dispatch.Get(), 1, arguments.Get(), sizeof(D3D12_DISPATCH_ARGUMENTS), nullptr, 0);
	}

	void Record(ID3D12GraphicsCommandList *list, bool table, bool indirect, bool split)
	{
		D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 0};
		D3D12_DESCRIPTOR_RANGE scene = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 13, 2};
		D3D12_ROOT_PARAMETER params[2] = {};
		if (table) {
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[0].DescriptorTable = {1, &scene};
		} else {
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[0].Descriptor = {14, 2};
		}
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable = {1, &range};
		D3D12_ROOT_SIGNATURE_DESC signature = {ARRAYSIZE(params), params};
		root.Attach(root_signature(&signature));
		auto shader = read_file(!table ? "visibility.cso" : indirect ? "visibility_front.cso" : "visibility_back.cso");
		D3D12_COMPUTE_PIPELINE_STATE_DESC compute = {};
		compute.pRootSignature = root.Get();
		compute.CS = {shader.data(), shader.size()};
		CHECK(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pipeline)));
		D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		CHECK(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
		output.Attach(create_buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
		readback.Attach(create_buffer(2 * bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST));
		D3D12_UNORDERED_ACCESS_VIEW_DESC view = {};
		view.Format = DXGI_FORMAT_R32_FLOAT;
		view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		view.Buffer.NumElements = bytes / sizeof(float);
		device->CreateUnorderedAccessView(output.Get(), nullptr, &view, heap->GetCPUDescriptorHandleForHeapStart());
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetComputeRootSignature(root.Get());
		if (table) {
			const float limits[] = {0, 2};
			planes.Attach(create_buffer(sizeof(limits), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
			void *mapped;
			CHECK(planes->Map(0, nullptr, &mapped));
			memcpy(mapped, limits, sizeof(limits));
			planes->Unmap(0, nullptr);
			for (UINT i = 0; i < 2; ++i) {
				D3D12_SHADER_RESOURCE_VIEW_DESC plane = {};
				plane.Format = DXGI_FORMAT_R32_FLOAT;
				plane.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				plane.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				plane.Buffer.FirstElement = i;
				plane.Buffer.NumElements = 1;
				auto slot = heap->GetCPUDescriptorHandleForHeapStart();
				slot.ptr += (1 + i * 2) * device->GetDescriptorHandleIncrementSize(desc.Type);
				device->CreateShaderResourceView(planes.Get(), &plane, slot);
			}
			SetScene(top.Get());
			auto handle = heap->GetGPUDescriptorHandleForHeapStart();
			handle.ptr += device->GetDescriptorHandleIncrementSize(desc.Type);
			list->SetComputeRootDescriptorTable(0, handle);
		} else {
			list->SetComputeRootShaderResourceView(0, top->GetGPUVirtualAddress());
		}
		list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
		list->SetPipelineState(pipeline.Get());
		// No application rebind after the copy breaks the eligible sequence.
		for (UINT i = 0; i < 2; ++i) {
			if (!i && indirect)
				DispatchIndirect(list, split);
			else
				list->Dispatch(1, 1, 1);
			transition(list, output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->CopyBufferRegion(readback.Get(), i * bytes, output.Get(), 0, bytes);
			transition(list, output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		}
	}

	void Report()
	{
		float *hits;
		CHECK(readback->Map(0, nullptr, reinterpret_cast<void**>(&hits)));
		const auto *second = hits + bytes / sizeof(float);
		printf("visibility square/bar: %.0f %.0f then %.0f %.0f, translated square: %.0f %.0f\n",
			hits[0], hits[2], second[0], second[2], hits[6], second[6]);
		printf("visibility moved bar: %.0f %.0f\n", hits[8], second[8]);
		if (planes)
			printf("visibility left cell: %.0f %.0f\n", hits[4], second[4]);
		readback->Unmap(0, nullptr);
	}
};

struct PaletteProbe {
	static constexpr UINT fetch_stride = 96;
	std::unique_ptr<Dx12Ray::SkinnedMesh> current, previous, partial;
	std::unique_ptr<Dx12Ray::SkinRaster> replay;
	Dx12Ray::RasterStreams streams_in;
	std::unique_ptr<Dx12Ray::IndexBounds> bounds;
	std::unique_ptr<Dx12Ray::SkinGuard> guards[2];
	Microsoft::WRL::ComPtr<ID3D12QueryHeap> stats;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> raster_allocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> raster_list;
	UINT expected_indices, partial_indices, stats_offset;
	Microsoft::WRL::ComPtr<ID3D12Resource> readback, observed, indices, attributes, fetched;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root, fetch_root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline, fetch_pipeline;
	std::vector<bool> used, direct;

	void Draw(ID3D12Device5 *dxr, ID3D12GraphicsCommandList4 *list, const Dx12Ray::Selection &selection,
			const Dx12Ray::VertexStream &positions, UINT64 &budget)
	{
		D3D12_ROOT_PARAMETER argument = {};
		argument.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		D3D12_ROOT_SIGNATURE_DESC signature = {1, &argument};
		signature.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		root.Attach(root_signature(&signature));
		D3D12_INPUT_ELEMENT_DESC layout[] = {
			{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0},
			{"TANGENT", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 1},
			{"NORMAL", 0, DXGI_FORMAT_R16G16B16A16_SNORM, 1, 8},
			{"POSITION", 1, DXGI_FORMAT_R32G32B32_FLOAT, 2},
			{"TANGENT", 1, DXGI_FORMAT_R16G16B16A16_SNORM, 3},
			{"NORMAL", 1, DXGI_FORMAT_R16G16B16A16_SNORM, 3, 8},
		};
		auto vs = read_file("pose_vs.cso");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
		desc.pRootSignature = root.Get();
		desc.VS = {vs.data(), vs.size()};
		desc.InputLayout = {layout, ARRAYSIZE(layout)};
		desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		desc.SampleMask = UINT_MAX;
		desc.SampleDesc.Count = 1;
		desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
		indices.Attach(create_buffer(selection.indices * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		UINT *packed;
		CHECK(indices->Map(0, nullptr, (void**)&packed));
		if (!selection.CopyIndices(UINT(used.size()), {packed, selection.indices}))
			ExitProcess(1);
		indices->Unmap(0, nullptr);
		D3D12_INDEX_BUFFER_VIEW ib = {indices->GetGPUVirtualAddress(), selection.indices * 4, DXGI_FORMAT_R32_UINT};
		D3D12_VERTEX_BUFFER_VIEW streams[] = {current->Positions(), current->Vectors(), previous->Positions(), previous->Vectors()};
		D3D12_VIEWPORT viewport = {0, 0, 1, 1, 0, 1};
		D3D12_RECT scissor = {0, 0, 1, 1};
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &scissor);
		list->SetPipelineState(pipeline.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->SetGraphicsRootUnorderedAccessView(0, observed->GetGPUVirtualAddress());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->IASetIndexBuffer(&ib);
		list->IASetVertexBuffers(0, ARRAYSIZE(streams), streams);
		list->DrawIndexedInstanced(selection.indices, 1, 0, 0, 0);

		using namespace Dx12Ray;
		D3D12_DESCRIPTOR_RANGE ranges[] = {
			{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 5, 0, 2},
			{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 7, 0, 0},
		};
		D3D12_ROOT_PARAMETER params[3] = {argument};
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[1].Descriptor.ShaderRegister = 3;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable = {ARRAYSIZE(ranges), ranges};
		signature.NumParameters = ARRAYSIZE(params);
		signature.pParameters = params;
		fetch_root.Attach(root_signature(&signature));
		vs = read_file("fetch_vs.cso");
		desc.VS = {vs.data(), vs.size()};
		desc.pRootSignature = fetch_root.Get();
		desc.InputLayout.NumElements = 1;
		CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&fetch_pipeline)));
		Microsoft::WRL::ComPtr<IDxcUtils> utils;
		CHECK(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
		DxcBuffer shader{vs.data(), vs.size()};
		void *part;
		UINT size;
		CHECK(utils->GetDxilContainerPart(&shader, DXC_PART_DXIL, &part, &size));
		Dx12DxilResources resources;
		if (!Dx12ReadDxilResources({static_cast<const BYTE*>(part), size}, &resources, nullptr, true) || !resources.vertex_fetch)
			ExitProcess(1);
		const auto &fetch = *resources.vertex_fetch;
		UINT count = UINT(used.size());
		constexpr UINT uv_offset = 288;
		const UINT color_offset = uv_offset + count * 16;
		attributes.Attach(create_buffer(color_offset + count * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		UINT words[] = {1, 17, 1, 0};
		UINT16 native_indices[] = {65535, 2, 2, 2, 3, 3, 3, 0, 1, 1, 1, 0};
		BYTE *data;
		CHECK(attributes->Map(0, nullptr, (void**)&data));
		memcpy(data, words, sizeof(words));
		memcpy(data + 256, native_indices, sizeof(native_indices));
		for (UINT i = 0; i < count; ++i) {
			float uv[] = {float(i), 0.25f, float(i + 100), 0.5f};
			memcpy(data + uv_offset + i * 16, uv, sizeof(uv));
			for (UINT c = 0; c < 4; ++c)
				data[color_offset + i * 4 + c] = BYTE(i + c * 47);
		}
		attributes->Unmap(0, nullptr);
		auto base = attributes->GetGPUVirtualAddress();
		ChannelStream channels{{attributes.Get(), {base + uv_offset, count * 16, 16}}, DXGI_FORMAT_R32G32_FLOAT};
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
		auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
		auto srv = [&](ID3D12Resource *buffer, DXGI_FORMAT format, UINT64 first, UINT elements) {
			D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Format = format;
			view.Buffer.FirstElement = first;
			view.Buffer.NumElements = elements;
			device->CreateShaderResourceView(buffer, &view, cpu);
			cpu.ptr += view_size;
		};
		srv(attributes.Get(), channels.format, uv_offset / 8, count * 2);
		srv(attributes.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, color_offset / 4, 1);
		srv(previous->Resource(), DXGI_FORMAT_R16G16B16A16_SNORM,
			(previous->Vectors().BufferLocation - previous->Resource()->GetGPUVirtualAddress()) / 8, count * 2);
		srv(current->Resource(), DXGI_FORMAT_R32_FLOAT, 0, count * 3);
		RasterBindings native{previous->Positions(), {base + 256, sizeof(native_indices), DXGI_FORMAT_R16_UINT},
			heap->GetGPUDescriptorHandleForHeapStart(), base};
		Dx12RootRange bindings[ARRAYSIZE(ranges)];
		for (UINT i = 0; i < ARRAYSIZE(ranges); ++i) {
			const auto &r = ranges[i];
			bindings[i] = {r.RangeType, r.BaseShaderRegister, r.NumDescriptors, r.RegisterSpace,
				D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, r.OffsetInDescriptorsFromTableStart};
		}
		RasterTable table{heap.Get(), 4, bindings, 2, 1};
		auto overlap = table;
		overlap.start = 2;
		streams_in = {channels, VertexStream{attributes.Get(), {base + color_offset, count * 4, 4}}};
		auto truncated = streams_in;
		truncated.channels->stream.view.SizeInBytes -= 16;
		auto short_colors = streams_in;
		short_colors.rgba8->view.SizeInBytes -= 4;
		auto remaining = budget;
		const UINT limits[] = {1, 0, 1};
		auto prepare = [&](const RasterStreams &streams, const RasterTable &layout) {
			return SkinRaster::Prepare(dxr, positions, limits, fetch, RasterFormat::From(streams, count),
				attributes.Get(), sizeof(words), layout, native, budget);
		};
		if (prepare(streams_in, overlap) || prepare(truncated, table) || prepare(short_colors, table) ||
				prepare({channels}, table) || budget != remaining)
			ExitProcess(1);
		replay = prepare(streams_in, table);
		if (!replay || replay->BindPose(dxr, current.get(), current.get(), streams_in) ||
				replay->BindPose(dxr, current.get(), partial.get(), streams_in)) {
			fprintf(stderr, "Failed to prepare vertex fetch replay\n");
			ExitProcess(1);
		}
		bounds = IndexBounds::Create(dxr);
		SkinWindow windows[] = {{1, 3, -2, 0, 1, native.positions}, {4, 3, 0, 3, 1, native.positions},
			{8, 3, 0, 1, 1, native.positions}};
		guards[0] = SkinGuard::Prepare(dxr, attributes.Get(), native.indices, windows, *replay, budget);
		// Only the last index of the hidden section escapes its writer.
		windows[1].first_index = 5;
		guards[1] = SkinGuard::Prepare(dxr, attributes.Get(), native.indices, windows, *replay, budget);
		if (!bounds || !guards[0] || !guards[1])
			ExitProcess(1);
		for (auto &guard : guards)
			guard->Record(list, *bounds);
		D3D12_QUERY_HEAP_DESC queries = {D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 2};
		CHECK(dxr->CreateQueryHeap(&queries, IID_PPV_ARGS(&stats)));
		expected_indices = selection.indices;
		fetched.Attach(create_buffer(count * 3 * fetch_stride, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
		list->SetDescriptorHeaps(1, heap.GetAddressOf());
		list->SetGraphicsRootSignature(fetch_root.Get());
		list->SetPipelineState(fetch_pipeline.Get());
		list->SetGraphicsRootConstantBufferView(1, native.constants);
		list->SetGraphicsRootDescriptorTable(2, native.table);
		list->IASetVertexBuffers(0, 1, &native.positions);
		list->IASetIndexBuffer(&native.indices);
		for (UINT pass = 0; pass < ARRAYSIZE(guards); ++pass) {
			list->SetGraphicsRootUnorderedAccessView(0, fetched->GetGPUVirtualAddress() + pass * count * fetch_stride);
			list->BeginQuery(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, pass);
			for (UINT section = 0; section < ARRAYSIZE(windows); ++section)
				if (!replay->Record(list, *guards[pass], section))
					ExitProcess(1);
			list->EndQuery(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, pass);
		}
		list->SetGraphicsRootUnorderedAccessView(0, fetched->GetGPUVirtualAddress() + 2 * count * fetch_stride);
		list->DrawIndexedInstanced(3, 1, 8, 0, 0);
	}

	void Record(ID3D12Device5 *dxr, ID3D12GraphicsCommandList4 *build, ID3D12Resource *captured,
			const Dx12Ray::Selection &selection, UINT64 &budget)
	{
		using namespace Dx12Ray;
		auto vertices = read_file("Mods\\skin\\pos.buf");
		UINT count = UINT(vertices.size() / sizeof(Vertex));
		used.resize(count);
		for (const auto &run : selection.runs)
			for (UINT vertex : run.packed->Values())
				used.at(vertex) = true;
		Selection parts[2];
		for (UINT i = 0; i < 2; ++i) {
			auto &run = parts[i].runs.emplace_back(selection.runs.at(i));
			run.first_primitive = 0;
			parts[i].indices = run.count;
		}
		direct.resize(count);
		std::vector<PackedBlend<4>> local(count);
		for (UINT i : parts[0].runs[0].packed->Values()) {
			direct[i] = true;
			local[i] = {{BYTE(4 + i % 252)}, {255}};
		}
		const UINT16 forward[] = {300,301,302,303,0,1,2,3};
		UINT16 reverse[304] = {};
		for (UINT i = 0; i < ARRAYSIZE(forward); ++i)
			reverse[forward[i]] = UINT16(i);
		std::vector<PackedBlend<8>> blends(count);
		std::vector<UINT16> groups(count * 8, UINT16_MAX);
		for (UINT i : parts[1].runs[0].packed->Values()) {
			blends[i] = i % 2 ? PackedBlend<8>{{1}, {255}} :
				PackedBlend<8>{{0,1,2,3,4,5,6,7}, {1,2,4,8,16,32,64,128}};
			for (UINT j = 0; j < 8; ++j)
				if (blends[i].weights[j])
					groups[i * 8 + j] = forward[blends[i].groups[j]];
		}
		SkinSlot sections[] = {SkinSection{parts[0], local}, Hidden{}, SkinSection{parts[1], blends, forward, groups, reverse}};
		auto weights = SkinWeights::Create(dxr, sections, budget);
		if (!weights) {
			fprintf(stderr, "Skin selection rejected a hidden section between two visible sections\n");
			ExitProcess(1);
		}
		SkinSlot visible[] = {Hidden{}, Hidden{}, sections[2]};
		auto subset = SkinWeights::Create(dxr, visible, budget);
		partial_indices = parts[1].indices;
		reverse[301] = 0;
		if (SkinWeights::Create(dxr, sections, budget)) {
			fprintf(stderr, "Accepted inconsistent blend and skeleton remaps\n");
			ExitProcess(1);
		}
		auto program = SkinProgram::Create(dxr);
		const UINT first = 16;
		const UINT matrices = 260;
		const UINT source_offset = first + 2 * matrices * 48;
		Microsoft::WRL::ComPtr<ID3D12Resource> source;
		UINT delta_offset = source_offset + UINT(vertices.size());
		UINT vector_offset = delta_offset + count * 24;
		source.Attach(create_buffer(vector_offset + count * 8, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		BYTE *data;
		CHECK(source->Map(0, nullptr, (void**)&data));
		memcpy(data + source_offset, vertices.data(), vertices.size());
		for (UINT i = 0; i < count; ++i) {
			float delta[] = {0.125f, -0.1f, i * 0.001f, i == 1 ? 0.0f : 1.0f, 0, 0};
			memcpy(data + delta_offset + i * sizeof(delta), delta, sizeof(delta));
			signed char vectors[] = {static_cast<signed char>(!i ? 0 : i % 2 ? -128 : 127),0,0,-127,
				0,0,static_cast<signed char>(i == 1 ? 0 : 127),127};
			memcpy(data + vector_offset + i * sizeof(vectors), vectors, sizeof(vectors));
		}
		for (UINT i = 0; i < matrices; ++i) {
			float shift = i == 0 ? 0.125f : i == 1 ? -0.0625f : 0;
			float now[] = {2,0,0,0.8f + shift, 0,2,0,0, 0,0,2,0};
			float before[] = {0,-2,0,(i < 256 ? i : i - 252) * 0.02f, 2,0,0,0, 0,0,1,0};
			memcpy(data + first + i * 48, now, sizeof(now));
			memcpy(data + first + (matrices + i) * 48, before, sizeof(before));
		}
		source->Unmap(0, nullptr);
		const UINT prefix = 32;
		Microsoft::WRL::ComPtr<ID3D12Resource> producer;
		producer.Attach(create_buffer(prefix + vertices.size(), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON));
		const auto address = producer->GetGPUVirtualAddress() + prefix;
		VertexStream delta{producer, {address, count * 24, 24}};
		build->CopyBufferRegion(producer.Get(), prefix, source.Get(), delta_offset, delta.view.SizeInBytes);
		transition(build, producer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		auto previous_delta = delta.Capture(dxr, build, count, budget);
		if (!previous_delta)
			ExitProcess(1);
		transition(build, producer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		build->CopyBufferRegion(producer.Get(), prefix, source.Get(), source_offset, vertices.size());
		transition(build, producer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		VertexStream xyz{producer, {address, UINT(vertices.size()), sizeof(Vertex)}};
		VertexStream vectors{source.Get(), {source->GetGPUVirtualAddress() + vector_offset, count * 8, 8}};
		PaletteWindow windows[] = {{source.Get(), first, 0, 256}, {source.Get(), first + 256 * 48, 300, 4}};
		if (SkinnedMesh::Prepare(dxr, program, weights, {xyz}, {windows + 1, 1}, 0.5f, budget)) {
			fprintf(stderr, "Accepted an incomplete merged palette\n");
			ExitProcess(1);
		}
		current = SkinnedMesh::Prepare(dxr, program, weights, {xyz, {}, vectors}, windows, 0.5f, budget);
		partial = SkinnedMesh::Prepare(dxr, program, subset, {xyz, {}, vectors}, windows, 0.5f, budget);
		for (auto &window : windows)
			window.offset += matrices * 48;
		previous = SkinnedMesh::Prepare(dxr, program, weights, {xyz, previous_delta, vectors}, windows, 0.5f, budget);
		if (!current || !previous || !partial)
			ExitProcess(1);
		current->Record(build);
		previous->Record(build);
		partial->Record(build);
		// Predicated draws invalidate the analyzer's writer history. Submit them after all ray consumers.
		CHECK(dxr->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&raster_allocator)));
		CHECK(dxr->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, raster_allocator.Get(), nullptr, IID_PPV_ARGS(&raster_list)));
		auto *list = raster_list.Get();
		UINT bytes = count * 12;
		observed.Attach(create_buffer(count * 88, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
		Draw(dxr, list, selection, xyz, budget);
		UINT fetch_offset = bytes + count * 88, fetch_bytes = (count + 1) * 2 * fetch_stride;
		stats_offset = (fetch_offset + fetch_bytes + 7) & ~7u;
		readback.Attach(create_buffer(stats_offset + 2 * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
			D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST));
		list->ResolveQueryData(stats.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 2, readback.Get(), stats_offset);
		transition(list, captured, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), 0, captured, 0, bytes);
		transition(list, captured, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transition(list, observed.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), bytes, observed.Get(), 0, count * 88);
		transition(list, fetched.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), fetch_offset, fetched.Get(), 0, fetch_bytes);
		CHECK(list->Close());
		if (!replay->BindPose(dxr, current.get(), previous.get(), streams_in))
			ExitProcess(1);
	}

	enum class PosePair { Forward, Reverse, Missing, Partial };

	void Verify(UINT tag, PosePair pair)
	{
		float *positions;
		CHECK(readback->Map(0, nullptr, (void**)&positions));
		const float *poses = positions + used.size() * 3;
		auto fetch = [&](size_t pass, size_t vertex) {
			return poses + used.size() * 22 + (pass * used.size() + vertex) * (fetch_stride / sizeof(float));
		};
		const UINT layout[] = {0, 2, UINT_MAX}, native[] = {1, 1, 0};
		for (UINT i = 0; i < used.size(); ++i) {
			if (!used[i] || pair == PosePair::Missing || (pair == PosePair::Partial && direct[i]))
				continue;
			const float *raster = positions + i * 3;
			const float *now = poses + i * 22;
			const float *actual = fetch(0, i);
			if (memcmp(actual + 20, layout, sizeof(layout))) {
				fprintf(stderr, "Incorrect vertex origin, channel count or color mask at %u\n", i);
				ExitProcess(1);
			}
			for (UINT c = 0; c < 4; ++c) {
				if (std::round(actual[16 + c] * 255) != BYTE(i + c * 47)) {
					fprintf(stderr, "Vertex color mismatch at %u.%u: %g\n", i, c, actual[16 + c]);
					ExitProcess(1);
				}
			}
			const bool reverse = pair == PosePair::Reverse;
			const auto *xyz = now + (reverse ? 3 : 0);
			const auto *history = now + (reverse ? 0 : 3);
			const auto *vectors = now + (reverse ? 14 : 6);
			if (!std::equal(xyz, xyz + 3, actual) || !std::equal(history, history + 3, actual + 3) ||
					!std::equal(vectors, vectors + 8, actual + 6)) {
				fprintf(stderr, "Submitted pose mismatch at vertex %u, X %g expected %g, previous X %g expected %g\n",
					i, actual[0], xyz[0], actual[3], history[0]);
				ExitProcess(1);
			}
			if (actual[14] != i + 100 || actual[15] != tag + 0.5f) {
				fprintf(stderr, "Vertex fetch mismatch at %u, tagged UV %g expected %g\n", i, actual[15], tag + 0.5f);
				ExitProcess(1);
			}
			const float *before = now + 3;
			float group = direct[i] ? float(4 + i % 252) : i % 2 ? 5.0f : (4 + 10 + 24 + 56 + 32 + 128 + 384) / 255.0f;
			float expected[] = {0.1f - raster[1] + group * 0.01f, raster[0] - 0.4f + 0.125f, (raster[2] + i * 0.001f) * 0.5f};
			for (UINT j = 0; j < 3; ++j) {
				if (!(std::abs(now[j] - raster[j]) < 1e-5f && std::abs(before[j] - expected[j]) < 1e-5f)) {
					fprintf(stderr, "Pose mismatch at %u.%u: current %g expected %g, previous %g expected %g\n",
						i, j, now[j], raster[j], before[j], expected[j]);
					ExitProcess(1);
				}
			}
			float sign = !i ? 0.0f : i % 2 ? -1.0f : 1.0f;
			float direction = 1.0f / std::sqrt(5.0f);
			float unchanged[] = {sign,0,0,-1, 0,0,i == 1 ? 0.0f : 1.0f,1};
			float rotated[] = {0,sign * 2 * direction,-sign * direction,-1, 0,2 * direction,direction,1};
			if (i == 1)
				rotated[1] = rotated[2] = rotated[5] = rotated[6] = 0;
			for (UINT j = 0; j < 8; ++j) {
				if (now[6 + j] != unchanged[j] || !(std::abs(now[14 + j] - rotated[j]) <= 1.0f / 32767)) {
					fprintf(stderr, "Vector mismatch at vertex %u, component %u\n", i, j);
					ExitProcess(1);
				}
			}
		}
		const float *fallback = fetch(1, 1);
		const float *guard = fetch(2, 1);
		D3D12_QUERY_DATA_PIPELINE_STATISTICS draws[2];
		memcpy(draws, reinterpret_cast<const BYTE*>(positions) + stats_offset, sizeof(draws));
		const UINT expected = pair == PosePair::Missing ? 9 : pair == PosePair::Partial ? partial_indices : expected_indices;
		if (draws[0].IAVertices != expected || draws[1].IAVertices != 9 ||
				(pair == PosePair::Missing && memcmp(fallback, fetch(0, 1), 23 * sizeof(float))) ||
				!std::equal(guard, guard + 20, fallback) || memcmp(fallback + 20, native, sizeof(native))) {
			fprintf(stderr, "Guarded skin draws consumed %llu and %llu indices, expected %u and 9\n",
				draws[0].IAVertices, draws[1].IAVertices, expected);
			ExitProcess(1);
		}
		const float *vertex = poses + 22;
		if (memcmp(guard + 20, native, sizeof(native)) || !std::equal(vertex + 3, vertex + 6, guard) || !std::equal(vertex, vertex + 3, guard + 3) ||
				guard[14] != 1 || guard[15] != tag + 0.25f || guard[16] != 0 || std::round(guard[19] * 255) != 141) {
			fprintf(stderr, "Native vertex bindings were not restored\n");
			ExitProcess(1);
		}
		readback->Unmap(0, nullptr);
	}
};

struct HitTexture {
	Microsoft::WRL::ComPtr<ID3D12Resource> original, detail, bands[2], upload;
	Dx12Ray::HitCoordinates channels;
	std::vector<UINT> tiles;
	static constexpr UINT side = 127, pitch = 128;
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};

	HitTexture()
	{
		view.Format = DXGI_FORMAT_R32_UINT;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = 1;
	}

	void Record(ID3D12GraphicsCommandList *list, UINT vertices, std::span<const D3D12_INPUT_ELEMENT_DESC> layout)
	{
		auto payload = read_file("Mods\\skin\\tiles.buf");
		auto coordinates = read_file("Mods\\skin\\uv.buf");
		if (payload.size() != side * side * 2 * sizeof(UINT) || coordinates.size() != (vertices + 1) * 24)
			ExitProcess(1);
		tiles.resize(side * side * 2);
		memcpy(tiles.data(), payload.data(), payload.size());
		Microsoft::WRL::ComPtr<ID3D12Resource> uv;
		const UINT prefix = 48;
		uv.Attach(create_buffer(prefix + coordinates.size(), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		BYTE *mapped;
		CHECK(uv->Map(0, nullptr, (void**)&mapped));
		memset(mapped, 0, prefix);
		memcpy(mapped + prefix, coordinates.data(), coordinates.size());
		uv->Unmap(0, nullptr);
		Dx12Ray::VertexStream stream{uv.Get(), {uv->GetGPUVirtualAddress() + prefix, UINT(coordinates.size()), 24}};
		for (const auto &input : layout)
			if (!strcmp(input.SemanticName, "TEXCOORD"))
				channels.Add(input.SemanticIndex, input.Format, input.AlignedByteOffset, stream, vertices);
		--stream.view.SizeInBytes;
		channels.Add(2, DXGI_FORMAT_R16G16_FLOAT, 20, stream, vertices + 1);
		if (channels.Channels().size() != 2 || channels.Channels().contains(2)) {
			fprintf(stderr, "Incorrect hit coordinate coverage for %u vertices\n", vertices);
			ExitProcess(1);
		}

		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = side;
		desc.Height = side;
		desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32_UINT;
		D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&original)));
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&detail)));
		for (auto &band : bands)
			CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&band)));
		upload.Attach(create_buffer(pitch * sizeof(UINT) * side * 2, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		Fill(0x400000);
		Copy(list, original.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		Copy(list, detail.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}

	void Copy(ID3D12GraphicsCommandList *list, ID3D12Resource *destination, UINT band, D3D12_RESOURCE_STATES state)
	{
		auto desc = destination->GetDesc();
		D3D12_TEXTURE_COPY_LOCATION source = {upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
		source.PlacedFootprint.Offset = band * pitch * sizeof(UINT) * side;
		source.PlacedFootprint.Footprint = {desc.Format, side, desc.Height, 1, pitch * sizeof(UINT)};
		D3D12_TEXTURE_COPY_LOCATION target = {destination, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
		list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
		transition(list, destination, D3D12_RESOURCE_STATE_COPY_DEST, state);
	}

	void Fill(UINT mask)
	{
		UINT *pixels;
		CHECK(upload->Map(0, nullptr, (void**)&pixels));
		for (UINT y = 0; y < side * 2; ++y)
			for (UINT x = 0; x < side; ++x)
				pixels[y * pitch + x] = tiles[y * side + x] ^ (y < side ? mask : 0);
		upload->Unmap(0, nullptr);
	}
};

struct CacheFrame {
	Microsoft::WRL::ComPtr<ID3D12Resource> rest, positions, held;
	UINT index = 0;
	bool guards = false;
	bool present_before_recording = false;
	bool present_before_submission = false;
};

// The same list is replayed with different instance data written after Close.
// Its rays probe the game's square and the position of the mod's bar.
static void check_rays(ID3D12Resource *vertices, ID3D12Resource *indices, ID3D12Resource *cache_indices,
		const Dx12Ray::VertexStream &capture, bool palette_rays, HitTexture &texture, bool toggle_pose, UINT delayed_presents,
		bool written_deltas, bool search_hits, CacheFrame *frame = nullptr)
{
	auto *captured = capture.buffer.Get();
	using Microsoft::WRL::ComPtr;
	ComPtr<ID3D12Device5> dxr;
	CHECK(device->QueryInterface(IID_PPV_ARGS(&dxr)));
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = {};
	CHECK(dxr->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
	if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
		printf("FAILED: hardware DXR 1.1 required\n");
		ExitProcess(1);
	}
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList4> list;
	CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
	CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

	D3D12_DESCRIPTOR_RANGE range = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 14, 1 };
	D3D12_ROOT_PARAMETER parameters[8] = {};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable = {1, &range};
	D3D12_DESCRIPTOR_RANGE inline_output = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 3, 0};
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[1].DescriptorTable = {1, &inline_output};
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[2].Descriptor.ShaderRegister = 2;
	// The sampled dispatch exceeds the diagnostic SRV budget with all writes known.
	const bool large_reads = frame && frame->index == 0;
	D3D12_DESCRIPTOR_RANGE input_ranges[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 8, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7, 0, 4},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 6, 0, 6},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, 5},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 18, 0, 12},
	};
	parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	const bool extra_stream = palette_rays || written_deltas;
	// At the end of a heap only the unused tail of the vertex table is absent.
	parameters[3].DescriptorTable = {frame && frame->index == 3 ? 5u : extra_stream || frame ? 4u : 3u, input_ranges};
	UINT materials[] = {0, 0, 0, 0xe02010, 0x1040f0, 0, 0, 0};
	const Dx12Ray::TextureView source_view{UINT(texture.view.Format), texture.view.Texture2D.MostDetailedMip,
		texture.view.Texture2D.MipLevels, 0, texture.view.Shader4ComponentMapping};
	parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[4].Constants = {4, 0, ARRAYSIZE(materials)};
	parameters[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	parameters[5].Descriptor.ShaderRegister = 12;
	D3D12_DESCRIPTOR_RANGE shadows = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, large_reads ? 257u : 1u, 14, 2, 1};
	parameters[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[6].DescriptorTable = {1, &shadows};
	D3D12_DESCRIPTOR_RANGE diffuse = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0};
	parameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	parameters[7].DescriptorTable = {1, &diffuse};
	D3D12_ROOT_SIGNATURE_DESC signature = {ARRAYSIZE(parameters), parameters};
	signature.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	ComPtr<ID3DBlob> blob;
	ComPtr<ID3D12RootSignature> root;
	CHECK(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
	auto writer = read_file(extra_stream ? "positions_extra.cso" : "positions.cso");
	D3D12_COMPUTE_PIPELINE_STATE_DESC write_desc = {};
	write_desc.pRootSignature = root.Get();
	write_desc.CS = {writer.data(), writer.size()};
	ComPtr<ID3D12PipelineState> write_pso;
	CHECK(device->CreateComputePipelineState(&write_desc, IID_PPV_ARGS(&write_pso)));
	ComPtr<ID3D12PipelineState> deform_pso;
	if (frame && frame->index < 4) {
		auto shader = read_file("positions_extra.cso");
		write_desc.CS = {shader.data(), shader.size()};
		CHECK(device->CreateComputePipelineState(&write_desc, IID_PPV_ARGS(&deform_pso)));
	}
	ComPtr<ID3D12Resource> positions, inputs, rest;
	const bool previous = frame && frame->rest;
	const UINT vertex_count = frame ? 6 : 3;
	const UINT vertex_bytes = vertex_count * 12;
	if (previous)
		rest = frame->rest;
	else
		rest.Attach(create_buffer(16 + vertex_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
	positions.Attach(create_buffer(12 + vertex_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
	inputs.Attach(create_buffer(search_hits ? 1792 : 1280, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
	BYTE *data;
	CHECK(inputs->Map(0, nullptr, (void**)&data));
	const float matrix[12] = {1,0,0,2.5f, 0,1,0,0, 0,0,1,0};
	const UINT16 order[] = {0, 1, 2};
	const float triangle[] = {-0.3f,-0.5f,1, 0.3f,-0.5f,1, 0,0.5f,1};
	const bool single_window = captured && !palette_rays;
	const UINT windows[][6] = {{single_window ? 3u : 2u, 0, 0, 0, 16, written_deltas || frame ? 0u : 1u},
		{frame ? 3u : 1u, frame ? 12u : 8u, frame ? 3u : 2u, frame ? 3u : 2u, 16, 3}};
	const float identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
	memcpy(data + 112, identity, sizeof(identity));
	memset(data + 160, 0, 48);
	constexpr UINT tint = 0x551122;
	memcpy(data + 208, &tint, sizeof(tint));
	memcpy(data, matrix, sizeof(matrix));
	memcpy(data + 48, order, sizeof(order));
	memcpy(data + 64, triangle, sizeof(triangle));
	memcpy(data + 256, windows[0], sizeof(windows[0]));
	memset(data + 320, 0, 120);
	const float normal_delta[] = {-0.0f, 0, 0, 0, 0, -0.5f};
	memcpy(data + 392, normal_delta, sizeof(normal_delta));
	memset(data + 448, 0, 32);
	memcpy(data + 512, windows[1], sizeof(windows[1]));
	if (frame && frame->guards && frame->index == 18)
		memset(data + 512 + 3 * sizeof(UINT), 0, sizeof(UINT));
	const UINT streamFlags[] = {0x200, 0x300};
	memcpy(data + 256 + 28, streamFlags, sizeof(UINT));
	for (UINT base : {512u, 1024u})
		memcpy(data + base + 28, streamFlags + 1, sizeof(UINT));
	const UINT origin[] = {0, 2, 17, 0};
	memcpy(data + 768, origin, sizeof(origin));
	if (frame) {
		memcpy(data + 1024, triangle, sizeof(triangle));
		memcpy(data + 1024 + sizeof(triangle), triangle, sizeof(triangle));
		memset(data + 160, 0, vertex_count * 16);
		memset(data + 320, 0, vertex_count * 24);
		memset(data + 576, 0, vertex_count * 8);
		const D3D12_DISPATCH_ARGUMENTS groups = {1, 1, 1};
		memcpy(data + 1200, &groups, sizeof(groups));
	}
	inputs->Unmap(0, nullptr);
	ComPtr<ID3D12DescriptorHeap> position_heap, samplers;
	D3D12_DESCRIPTOR_HEAP_DESC position_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, (previous ? 16u : 9u) + diffuse.NumDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	if (large_reads)
		position_desc.NumDescriptors += shadows.NumDescriptors;
	CHECK(device->CreateDescriptorHeap(&position_desc, IID_PPV_ARGS(&position_heap)));
	D3D12_UNORDERED_ACCESS_VIEW_DESC position_view = {};
	position_view.Format = DXGI_FORMAT_R32_FLOAT;
	position_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	position_view.Buffer.FirstElement = 3;
	position_view.Buffer.NumElements = vertex_count * 3;
	device->CreateUnorderedAccessView(positions.Get(), nullptr, &position_view, position_heap->GetCPUDescriptorHandleForHeapStart());
	auto rest_cpu = position_heap->GetCPUDescriptorHandleForHeapStart();
	auto rest_gpu = position_heap->GetGPUDescriptorHandleForHeapStart();
	rest_cpu.ptr += device->GetDescriptorHandleIncrementSize(position_desc.Type);
	rest_gpu.ptr += device->GetDescriptorHandleIncrementSize(position_desc.Type);
	D3D12_SHADER_RESOURCE_VIEW_DESC rest_view = {};
	rest_view.Format = DXGI_FORMAT_R32_FLOAT;
	rest_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	rest_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	auto extra_view = rest_view;
	auto extra_cpu = rest_cpu;
	extra_view.Buffer.FirstElement = 80;
	extra_view.Buffer.NumElements = frame ? vertex_count * 6 : 24;
	device->CreateShaderResourceView(inputs.Get(), &extra_view, extra_cpu);
	rest_cpu.ptr += device->GetDescriptorHandleIncrementSize(position_desc.Type);
	rest_view.Buffer.FirstElement = 4;
	rest_view.Buffer.NumElements = vertex_count * 3;
	device->CreateShaderResourceView(rest.Get(), &rest_view, rest_cpu);
	auto palette_cpu = rest_cpu;
	palette_cpu.ptr += device->GetDescriptorHandleIncrementSize(position_desc.Type);
	auto palette = rest_view;
	palette.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	palette.Buffer.FirstElement = 7;
	palette.Buffer.NumElements = 3;
	device->CreateShaderResourceView(inputs.Get(), &palette, palette_cpu);
	rest_cpu = palette_cpu;
	rest_cpu.ptr += device->GetDescriptorHandleIncrementSize(position_desc.Type);
	rest_view.Format = DXGI_FORMAT_R32_UINT;
	rest_view.Buffer.FirstElement = 40;
	rest_view.Buffer.NumElements = vertex_count * 4;
	device->CreateShaderResourceView(inputs.Get(), &rest_view, rest_cpu);
	ComPtr<ID3D12Resource> vector_output;
	auto bind_vectors = [&](UINT input_shift, UINT output_shift) {
		const UINT increment = device->GetDescriptorHandleIncrementSize(position_desc.Type);
		auto handle = rest_cpu;
		handle.ptr += increment;
		auto input = rest_view;
		input.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
		input.Buffer.FirstElement = (frame ? 144 : 112) + input_shift;
		input.Buffer.NumElements = vertex_count * 2;
		device->CreateShaderResourceView(inputs.Get(), &input, handle);
		if (!vector_output)
			return;
		handle.ptr += increment;
		auto output = position_view;
		output.Format = DXGI_FORMAT_R16G16B16A16_SNORM;
		output.Buffer.FirstElement = 2 + output_shift;
		output.Buffer.NumElements = vertex_count * 2;
		device->CreateUnorderedAccessView(vector_output.Get(), nullptr, &output, handle);
	};
	if (extra_stream || frame)
		vector_output.Attach(create_buffer(32 + vertex_count * 16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
	bind_vectors(0, 0);
	ComPtr<ID3D12Resource> alternate_positions;
	if (frame && frame->index == 7) {
		alternate_positions.Attach(create_buffer(12 + vertex_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
		auto handle = position_heap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += 8 * view_size;
		device->CreateUnorderedAccessView(alternate_positions.Get(), nullptr, &position_view, handle);
	}
	ComPtr<ID3D12Resource> deltas;
	ComPtr<ID3D12PipelineState> delta_pso;
	auto delta_gpu = position_heap->GetGPUDescriptorHandleForHeapStart();
	if (written_deltas) {
		auto shader = read_file("positions.cso");
		write_desc.CS = {shader.data(), shader.size()};
		CHECK(device->CreateComputePipelineState(&write_desc, IID_PPV_ARGS(&delta_pso)));
		deltas.Attach(create_buffer(96, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
		auto delta_cpu = position_heap->GetCPUDescriptorHandleForHeapStart();
		const UINT offset = 8 * device->GetDescriptorHandleIncrementSize(position_desc.Type);
		delta_cpu.ptr += offset;
		delta_gpu.ptr += offset;
		auto output = position_view;
		output.Buffer.NumElements = 18;
		device->CreateUnorderedAccessView(deltas.Get(), nullptr, &output, delta_cpu);
		extra_view.Buffer.FirstElement = output.Buffer.FirstElement;
		extra_view.Buffer.NumElements = output.Buffer.NumElements;
		device->CreateShaderResourceView(deltas.Get(), &extra_view, extra_cpu);
	}
	auto color_view = rest_view;
	color_view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	color_view.Buffer.FirstElement = frame ? 144 : 112;
	color_view.Buffer.NumElements = vertex_count;
	auto color_cpu = rest_cpu;
	color_cpu.ptr += 3 * view_size;
	device->CreateShaderResourceView(inputs.Get(), &color_view, color_cpu);
	for (bool discard : {true, false}) {
		if (!previous) {
			list->CopyBufferRegion(rest.Get(), 16, inputs.Get(), frame ? 1024 : 64, vertex_bytes);
			transition(list.Get(), rest.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		list->SetDescriptorHeaps(1, position_heap.GetAddressOf());
		list->SetComputeRootSignature(root.Get());
		list->SetComputeRootDescriptorTable(3, rest_gpu);
		if (written_deltas) {
			list->SetPipelineState(delta_pso.Get());
			list->SetComputeRootDescriptorTable(1, delta_gpu);
			list->SetComputeRootConstantBufferView(2, inputs->GetGPUVirtualAddress() + 256);
			list->Dispatch(2, 1, 1);
			transition(list.Get(), deltas.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		list->SetPipelineState(write_pso.Get());
		list->SetComputeRootDescriptorTable(1, position_heap->GetGPUDescriptorHandleForHeapStart());
		for (UINT i = 0; i < (single_window && !frame ? 1u : 2u); ++i) {
			// Submit the two writers in reverse vertex order.
			const UINT section = frame ? 1 - i : i;
			const UINT offset = (section + 1) * 256;
			if (frame)
				list->SetPipelineState(deform_pso && section == 1 - frame->index / 2 ? deform_pso.Get() : write_pso.Get());
			list->SetComputeRootConstantBufferView(2, inputs->GetGPUVirtualAddress() + offset);
			list->Dispatch(single_window ? 2 : 1, 1, 1);
			if (alternate_positions && section == 1) {
				// The engine also writes this section to the other position buffer.
				const auto base = position_heap->GetGPUDescriptorHandleForHeapStart();
				list->SetComputeRootDescriptorTable(1, {base.ptr + 8 * view_size});
				list->Dispatch(2, 1, 1);
				list->SetComputeRootDescriptorTable(1, base);
			}
		}
		if (written_deltas)
			transition(list.Get(), deltas.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (discard) {
			CHECK(list->Close());
			CHECK(list->Reset(allocator.Get(), nullptr));
		}
	}
	transition(list.Get(), positions.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	// The build list can start before the presentation that precedes its BLAS.
	if (frame && frame->index == 9)
		CHECK(swap_chain->Present(0, 0));

	D3D12_RAYTRACING_GEOMETRY_DESC geometry[2] = {};
	geometry[0].Flags = geometry[1].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	auto &extra = geometry[0].Triangles;
	extra.Transform3x4 = inputs->GetGPUVirtualAddress();
	extra.VertexBuffer = {positions->GetGPUVirtualAddress() + 12, 12};
	extra.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	extra.VertexCount = vertex_count;
	extra.IndexCount = 3;
	const UINT index_bytes = frame ? 2 * sizeof(order) : sizeof(order);
	extra.IndexBuffer = cache_indices ? cache_indices->GetGPUVirtualAddress() + cache_indices->GetDesc().Width - index_bytes :
		inputs->GetGPUVirtualAddress() + 48;
	extra.IndexFormat = DXGI_FORMAT_R16_UINT;
	if (frame) {
		geometry[1].Triangles = extra;
		geometry[1].Triangles.IndexBuffer += sizeof(order);
		if (alternate_positions) {
			transition(list.Get(), alternate_positions.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			geometry[1].Triangles.VertexBuffer.StartAddress = alternate_positions->GetGPUVirtualAddress() + 12;
		}
	} else
		geometry[1].Triangles = game_mesh(vertices, indices);
	ComPtr<ID3D12Resource> rows;
	ComPtr<ID3D12Heap> row_heap;
	D3D12_HEAP_DESC placement = {};
	placement.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	placement.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
	placement.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	CHECK(device->CreateHeap(&placement, IID_PPV_ARGS(&row_heap)));
	D3D12_RESOURCE_DESC buffer = {};
	buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer.Width = 3 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
	buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
	buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	CHECK(device->CreatePlacedResource(row_heap.Get(), 0, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&rows)));
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom = {}, top = {};
	bottom.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	bottom.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
	bottom.Inputs.NumDescs = ARRAYSIZE(geometry);
	bottom.Inputs.pGeometryDescs = geometry;
	top.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	top.Inputs.NumDescs = captured ? 3 : 2;
	top.Inputs.InstanceDescs = rows->GetGPUVirtualAddress();
	ComPtr<ID3D12Resource> results[2], scratch[2];
	transition(list.Get(), vertices, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	transition(list.Get(), indices, D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	for (auto *build : {&bottom, &top}) {
		if (frame && build == &top)
			break;
		auto i = build == &top;
		build_scene_level(dxr.Get(), list.Get(), *build, results[i], scratch[i]);
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		if (build == &bottom) {
			barrier.UAV.pResource = scratch[i].Get();
			list->ResourceBarrier(1, &barrier);
			if (cache_indices && cache_indices->GetDesc().Width > sizeof(order)) {
				// Rewrite only the prefix. The update reads the same triangle without COPY_SOURCE.
				const auto reads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDEX_BUFFER;
				transition(list.Get(), cache_indices, reads, D3D12_RESOURCE_STATE_COPY_DEST);
				list->CopyBufferRegion(cache_indices, 0, inputs.Get(), 48, sizeof(UINT16));
				transition(list.Get(), cache_indices, D3D12_RESOURCE_STATE_COPY_DEST, reads);
			}
			build->SourceAccelerationStructureData = build->DestAccelerationStructureData;
			build->Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
			list->BuildRaytracingAccelerationStructure(build, 0, nullptr);
			barrier.UAV.pResource = results[i].Get();
			list->ResourceBarrier(1, &barrier);
		}
	}
	D3D12_RAYTRACING_INSTANCE_DESC row = {};
	row.Transform[0][0] = row.Transform[1][1] = row.Transform[2][2] = 1;
	row.AccelerationStructure = bottom.DestAccelerationStructureData;
	row.InstanceMask = 255;
	row.InstanceID = 17;
	row.InstanceContributionToHitGroupIndex = captured ? 0 : 578;
	auto third = row;
	third.InstanceID = 55;
	third.Transform[0][3] = 6;
	std::unique_ptr<Dx12Ray::BottomLevel> producer, split;
	ComPtr<ID3D12Resource> live_rows;
	ComPtr<ID3D12CommandAllocator> build_allocator;
	ComPtr<ID3D12GraphicsCommandList4> build_list;
	std::unique_ptr<Dx12Ray::PrivateScene> scene, material_scene;
	const auto read_rows = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	PaletteProbe skin;
	if (captured && !frame) {
		auto ib = read_file("Mods\\skin\\ib.buf");
		auto draws = read_file("Mods\\skin\\draws.buf");
		D3D12_DRAW_INDEXED_ARGUMENTS arguments[2];
		if (draws.size() != sizeof(arguments))
			ExitProcess(1);
		memcpy(arguments, draws.data(), sizeof(arguments));
		Dx12Ray::Draw draw{capture.view,
			{UINT64(ib.data()), UINT(ib.size()), DXGI_FORMAT_R16_UINT}};
		Dx12Ray::Pose pose{{}, draw.vertices.BufferLocation, draw.vertices.SizeInBytes / draw.vertices.StrideInBytes,
			draw.vertices.StrideInBytes};
		Dx12Ray::Selection selection;
		for (UINT i = 0; i < ARRAYSIZE(arguments); ++i) {
			draw.start = arguments[i].StartIndexLocation;
			draw.count = arguments[i].IndexCountPerInstance;
			draw.base = arguments[i].BaseVertexLocation;
			draw.packed = Dx12Ray::IndexBlock::Create({1, 0, draw.start * 2, 2, draw.count, pose.count, draw.base},
				{reinterpret_cast<const BYTE*>(ib.data()), ib.size()}).value();
			if (!draw.packed || !selection.Add(pose, draw))
				ExitProcess(1);
		}
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&build_allocator)));
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, build_allocator.Get(), nullptr, IID_PPV_ARGS(&build_list)));
		UINT64 budget = 16 << 20;
		if (palette_rays)
			skin.Record(dxr.Get(), build_list.Get(), captured, selection, budget);
		Dx12Ray::Replacement surfaces[] = {
			{0, Dx12Ray::Hidden{}},
			{1, Dx12Ray::TriangleMesh{palette_rays ? skin.current->Resource() : captured,
				palette_rays ? skin.current->Positions() : draw.vertices, selection, true}},
		};
		materials[0] = row.InstanceID;
		materials[1] = surfaces[1].slot;
		materials[2] = selection.runs[1].first_primitive;
		std::vector<Dx12Ray::MaterialTexture> runs[] = {
			{{1, 2, 0, texture.bands[0], texture.view, source_view}, {4, 3, 1, texture.bands[1], texture.view, source_view},
			 {5, 3, 2, texture.bands[1], texture.view, source_view}},
			{{1, 3, 0, texture.bands[1], texture.view, source_view}, {4, 2, 1, texture.bands[0], texture.view, source_view},
			 {5, 3, 2, texture.bands[1], texture.view, source_view}},
		};
		runs[1].push_back({6, 2, 3, texture.bands[0], texture.view, source_view});
		auto bindings = std::make_shared<Dx12Ray::HitMaterials>(runs, texture.channels);
		runs[1][2].view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, 2, 3);
		for (auto &run : runs) {
			run[0].slot = 4;
			run.erase(run.begin() + 1);
		}
		bindings->Merge({runs, std::move(texture.channels)});
		if (palette_rays) {
			surfaces[1].slot = 0;
			producer = Dx12Ray::BottomLevel::Prepare(dxr.Get(), {}, {surfaces + 1, 1}, budget);
		} else {
			surfaces[1].materials = bindings;
			producer = Dx12Ray::BottomLevel::Prepare(dxr.Get(), geometry, surfaces, budget);
		}
		if (!producer)
			ExitProcess(1);
		if (palette_rays) {
			Dx12Ray::VertexStream stream{skin.current->Resource(), skin.current->Positions()};
			auto snapshot = stream.Capture(dxr.Get(), build_list.Get(), pose.count, budget);
			if (!snapshot)
				ExitProcess(1);
			surfaces[1].slot = materials[1];
			surfaces[1].materials = std::move(bindings);
			auto &captured_mesh = surfaces[1].surface.emplace<Dx12Ray::CapturedMesh>(*producer, *snapshot);
			if (search_hits) {
				captured_mesh.layout = Dx12Ray::CapturedMesh::Layout::PerDraw16;
				split = Dx12Ray::BottomLevel::Prepare(dxr.Get(), geometry, surfaces, budget);
				if (!split)
					ExitProcess(1);
				captured_mesh.layout = Dx12Ray::CapturedMesh::Layout::Packed;
			}
			producer = Dx12Ray::BottomLevel::Prepare(dxr.Get(), geometry, surfaces, budget);
			if (!producer)
				ExitProcess(1);
		}
		materials[5] = UINT(producer->Address());
		materials[6] = UINT(producer->Address() >> 32);
		Dx12Ray::InstanceInput instances{rows.Get(), 0, top.Inputs.NumDescs};
		Dx12Ray::InstancePatch patches[] = {{0, row, *producer}, {0, third, *producer}};
		if (Dx12Ray::PrivateScene::Prepare(dxr.Get(), instances, patches, budget))
			ExitProcess(1);
		patches[1].row = 2;
		scene = Dx12Ray::PrivateScene::Prepare(dxr.Get(), instances, patches, budget, skin.guards[0].get());
		if (!scene)
			ExitProcess(1);
		producer->Record(build_list.Get());
		CHECK(build_list->Close());
		ID3D12CommandList *builds[] = {build_list.Get()};
		queue->ExecuteCommandLists(1, builds);
		if (palette_rays)
			skin.guards[0]->Record(list.Get(), *skin.bounds);
		scene->Record(list.Get());
		transition(list.Get(), scene->Instances(), D3D12_RESOURCE_STATE_COPY_DEST, read_rows);
		if (palette_rays) {
			patches[0].private_contribution = 2;
			Dx12Ray::Range hidden[65];
			if (search_hits) {
				// Culled addresses must not consume live contributions or require hit records.
				for (UINT i = 0; i < ARRAYSIZE(hidden); ++i)
					hidden[i] = {1, row.AccelerationStructure + (i + 1) * D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT};
				instances.hidden = hidden;
				live_rows.Attach(create_buffer(rows->GetDesc().Width, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
				instances.buffer = live_rows.Get();
				patches[0].private_contribution = 4;
				patches[0].match = Dx12Ray::InstancePatch::Match::LiveContribution;
				patches[0].expected.Transform[0][3] = 9;
			}
			Dx12Ray::InstancePatch target{0, patches[0].expected, split ? *split : *producer, patches[0].match, patches[0].private_contribution};
			material_scene = Dx12Ray::PrivateScene::Prepare(dxr.Get(), instances, {&target, 1}, budget,
				skin.guards[0].get(), std::move(split));
			if (!material_scene)
				ExitProcess(1);
			material_scene->Record(list.Get());
			transition(list.Get(), material_scene->Instances(), D3D12_RESOURCE_STATE_COPY_DEST, read_rows);
		}
	}
	const UINT64 material_rows = (scene ? scene->Instances() : rows.Get())->GetGPUVirtualAddress();
	D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics = {};
	graphics.pRootSignature = root.Get();
	graphics.SampleMask = UINT_MAX;
	graphics.SampleDesc.Count = 1;
	graphics.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	graphics.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	graphics.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	ComPtr<ID3D12DescriptorHeap> clear_heap;
	if (frame && frame->guards && (frame->index == 3 || frame->index == 17)) {
		D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
		CHECK(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&clear_heap)));
		auto cpu = clear_heap->GetCPUDescriptorHandleForHeapStart();
		device->CreateUnorderedAccessView(positions.Get(), nullptr, &position_view, cpu);
		const float zero[4] = {};
		const D3D12_RECT z = {2, 0, 3, 1};
		transition(list.Get(), positions.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ClearUnorderedAccessViewFloat(position_heap->GetGPUDescriptorHandleForHeapStart(), cpu, positions.Get(), zero, 1, &z);
		transition(list.Get(), positions.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
	const bool late_output = frame && frame->guards && frame->index == 6;
	ComPtr<ID3D12CommandSignature> indirect_writer;
	if (frame && (large_reads || frame->index == 5 || frame->index == 6)) {
		D3D12_INDIRECT_ARGUMENT_DESC action = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
		D3D12_COMMAND_SIGNATURE_DESC command = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &action};
		CHECK(device->CreateCommandSignature(&command, nullptr, IID_PPV_ARGS(&indirect_writer)));
		const bool overwrite = frame->index == 6;
		auto output = position_heap->GetGPUDescriptorHandleForHeapStart();
		if (overwrite)
			transition(list.Get(), positions.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (!overwrite || late_output) {
			auto handle = position_heap->GetCPUDescriptorHandleForHeapStart();
			handle.ptr += 8 * view_size;
			output.ptr += 8 * view_size;
			device->CreateUnorderedAccessView(vector_output.Get(), nullptr, &position_view, handle);
		}
		list->SetComputeRootDescriptorTable(1, output);
		if (large_reads) {
			list->SetComputeRootDescriptorTable(6, rest_gpu);
			list->Dispatch(1, 1, 1);
		} else
			list->ExecuteIndirect(indirect_writer.Get(), 1, inputs.Get(), 1200, nullptr, 0);
		if (overwrite)
			transition(list.Get(), positions.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
	if (frame && (frame->present_before_recording || frame->present_before_submission)) {
		CHECK(list->Close());
		if (late_output) {
			auto handle = position_heap->GetCPUDescriptorHandleForHeapStart();
			handle.ptr += 8 * view_size;
			device->CreateUnorderedAccessView(positions.Get(), nullptr, &position_view, handle);
		}
		ID3D12CommandList *builds[] = {list.Get()};
		queue->ExecuteCommandLists(1, builds);
		wait_for(signal());
		if (frame->present_before_recording)
			CHECK(swap_chain->Present(0, 0));
		CHECK(list->Reset(allocator.Get(), nullptr));
	}
	auto cache_vs = read_file(frame && (frame->index == 4 || frame->index == 10) ? "cache_current.cso" : "cache_vs.cso");
	graphics.VS = {cache_vs.data(), cache_vs.size()};
	auto cache_ps = read_file("cache_ps.cso");
	if (frame) {
		graphics.PS = {cache_ps.data(), cache_ps.size()};
		graphics.NumRenderTargets = 1;
		graphics.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		graphics.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}
	D3D12_INPUT_ELEMENT_DESC input = {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT};
	graphics.InputLayout = {&input, 1};
	ComPtr<ID3D12PipelineState> cache_pso;
	CHECK(device->CreateGraphicsPipelineState(&graphics, IID_PPV_ARGS(&cache_pso)));
	// Reuse the same native pose across changes to the mod's selected index ranges.
	const bool held = frame && frame->index >= 12 && frame->index <= 15;
	auto *draw_positions = held ? frame->held.Get() : positions.Get();
	transition(list.Get(), draw_positions, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	D3D12_VERTEX_BUFFER_VIEW cache_vb = {draw_positions->GetGPUVirtualAddress() + 12, vertex_bytes, 12};
	D3D12_INDEX_BUFFER_VIEW cache_ib = {extra.IndexBuffer, index_bytes, DXGI_FORMAT_R16_UINT};
	list->SetPipelineState(cache_pso.Get());
	list->SetGraphicsRootSignature(root.Get());
	ComPtr<ID3D12DescriptorHeap> previous_heap;
	if (frame && frame->guards && frame->index == 1) {
		CHECK(device->CreateDescriptorHeap(&position_desc, IID_PPV_ARGS(&previous_heap)));
		device->CreateUnorderedAccessView(positions.Get(), nullptr, &position_view, previous_heap->GetCPUDescriptorHandleForHeapStart());
		list->SetDescriptorHeaps(1, previous_heap.GetAddressOf());
		list->SetComputeRootSignature(root.Get());
		list->SetComputeRootDescriptorTable(1, previous_heap->GetGPUDescriptorHandleForHeapStart());
	}
	list->SetDescriptorHeaps(1, position_heap.GetAddressOf());
	list->SetGraphicsRootConstantBufferView(2, inputs->GetGPUVirtualAddress() + 768);
	auto cache_gpu = rest_gpu;
	if (previous) {
		const auto step = device->GetDescriptorHandleIncrementSize(position_desc.Type);
		cache_gpu.ptr += 8 * step;
		auto handle = position_heap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += 9 * step;
		device->CreateShaderResourceView(inputs.Get(), &extra_view, handle);
		handle.ptr += step;
		auto xyz = extra_view;
		xyz.Buffer.FirstElement = 3;
		xyz.Buffer.NumElements = vertex_count * 3;
		device->CreateShaderResourceView(frame->positions.Get(), &xyz, handle);
		handle.ptr += step;
		device->CreateShaderResourceView(inputs.Get(), &palette, handle);
		handle.ptr += step;
		device->CreateShaderResourceView(inputs.Get(), &rest_view, handle);
		handle.ptr += step;
		auto vectors = color_view;
		vectors.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
		vectors.Buffer.NumElements = vertex_count * 2;
		device->CreateShaderResourceView(inputs.Get(), &vectors, handle);
		handle.ptr += 2 * step;
		device->CreateShaderResourceView(inputs.Get(), &color_view, handle);
	}
	list->SetGraphicsRootDescriptorTable(3, cache_gpu);
	if (frame) {
		auto cpu = position_heap->GetCPUDescriptorHandleForHeapStart();
		auto gpu = position_heap->GetGPUDescriptorHandleForHeapStart();
		const UINT offset = (position_desc.NumDescriptors - diffuse.NumDescriptors) * view_size;
		device->CreateShaderResourceView(texture.original.Get(), &texture.view, {cpu.ptr + offset});
		for (UINT i = 1; i < diffuse.NumDescriptors; ++i)
			device->CreateShaderResourceView(nullptr, &texture.view, {cpu.ptr + offset + i * view_size});
		list->SetGraphicsRootDescriptorTable(7, {gpu.ptr + offset});
	}
	constexpr UINT probes = 9;
	D3D12_VIEWPORT viewport = {0, 0, probes, 1, 0, 1};
	D3D12_RECT scissor = {0, 0, probes, 1};
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->IASetVertexBuffers(0, 1, &cache_vb);
	list->IASetIndexBuffer(&cache_ib);
	ComPtr<ID3D12QueryHeap> draw_query;
	ComPtr<ID3D12Resource> statistics;
	const UINT back = (swap_chain->GetCurrentBackBufferIndex() + UINT(frame && frame->present_before_submission)) % BACK_BUFFERS;
	auto *target = back_buffers[back];
	if (frame) {
		auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
		rtv.ptr += back * rtv_size;
		transition(list.Get(), target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
		list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		const float background[4] = {};
		list->ClearRenderTargetView(rtv, background, 0, nullptr);
		D3D12_VIEWPORT spot = {0, 0, 1, 1, 0, 1};
		list->RSSetViewports(1, &spot);
		D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
		CHECK(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&draw_query)));
		statistics.Attach(create_buffer(1024, D3D12_HEAP_TYPE_READBACK,
			D3D12_RESOURCE_STATE_COPY_DEST));
		list->BeginQuery(draw_query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
	}
	list->DrawIndexedInstanced(3, 1, 0, 0, 0);
	if (frame) {
		if (frame->index == 2) {
			D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
			CHECK(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&samplers)));
			ID3D12DescriptorHeap *heaps[] = {position_heap.Get(), samplers.Get()};
			list->SetDescriptorHeaps(2, heaps);
			const auto base = position_heap->GetGPUDescriptorHandleForHeapStart();
			list->SetGraphicsRootDescriptorTable(7, {base.ptr + (position_desc.NumDescriptors - diffuse.NumDescriptors) * view_size});
		}
		D3D12_VIEWPORT second = {1, 0, 1, 1, 0, 1};
		list->RSSetViewports(1, &second);
		if (alternate_positions) {
			transition(list.Get(), alternate_positions.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			cache_vb.BufferLocation = geometry[1].Triangles.VertexBuffer.StartAddress;
			list->IASetVertexBuffers(0, 1, &cache_vb);
		}
		list->DrawIndexedInstanced(3, 1, 3, 0, 0);
		list->EndQuery(draw_query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
		list->ResolveQueryData(draw_query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, statistics.Get(), 0);
		transition(list.Get(), target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION src = {target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
		D3D12_TEXTURE_COPY_LOCATION dst = {statistics.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
		dst.PlacedFootprint = {512, {DXGI_FORMAT_R8G8B8A8_UNORM, 2, 1, 1, 256}};
		D3D12_BOX pixel = {0, 0, 0, 2, 1, 1};
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, &pixel);
		transition(list.Get(), target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
	}
	if (!frame)
		transition(list.Get(), rest.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
	transition(list.Get(), draw_positions, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
		frame ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	transition(list.Get(), vertices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	transition(list.Get(), indices, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
	transition(list.Get(), indices, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDEX_BUFFER);
	if (frame) {
		CHECK(list->Close());
		if (frame->present_before_submission) {
			CHECK(swap_chain->Present(0, 0));
			// Replace the typed null effect view after recording. The old material no longer owns it.
			auto cpu = position_heap->GetCPUDescriptorHandleForHeapStart();
			cpu.ptr += (position_desc.NumDescriptors - diffuse.NumDescriptors + 1) * view_size;
			device->CreateShaderResourceView(texture.original.Get(), &texture.view, cpu);
		}
		ComPtr<ID3D12GraphicsCommandList> prefix;
		if (frame->guards && frame->index == 19) {
			CHECK(inputs->Map(0, nullptr, (void**)&data));
			memcpy(data + 256 + 3 * sizeof(UINT), &windows[1][3], sizeof(UINT));
			inputs->Unmap(0, nullptr);
		}
		if (frame->guards && (frame->index == 5 || frame->index == 15 || frame->index == 21)) {
			CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&prefix)));
			if (frame->index == 5)
				transition(prefix.Get(), cache_indices, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDEX_BUFFER);
			else {
				const bool source = frame->index == 21;
				auto *target = source ? rest.Get() : draw_positions;
				transition(prefix.Get(), target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
				prefix->CopyBufferRegion(target, source ? 16 : 12, inputs.Get(), source ? 64 : 1024, vertex_bytes);
				transition(prefix.Get(), target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			CHECK(prefix->Close());
		}
		ID3D12CommandList *draws[] = {prefix.Get(), list.Get()};
		queue->ExecuteCommandLists(prefix ? 2 : 1, prefix ? draws : draws + 1);
		wait_for(signal());
		D3D12_QUERY_DATA_PIPELINE_STATISTICS *counts;
		CHECK(statistics->Map(0, nullptr, (void**)&counts));
		const BYTE *rgb = reinterpret_cast<const BYTE*>(counts) + 512;
		printf("cache triangles: %llu colors: %u %u %u %u %u %u\n", counts->IAPrimitives,
			rgb[0], rgb[1], rgb[2], rgb[4], rgb[5], rgb[6]);
		statistics->Unmap(0, nullptr);
		frame->rest = rest;
		if (frame->index == 11)
			frame->held = positions;
		else if (!held)
			frame->positions = positions;
		++frame->index;
		return;
	}

	ComPtr<ID3D12RootSignature> global_root, local_root;
	D3D12_DESCRIPTOR_RANGE outputs = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0};
	parameters[1].DescriptorTable = {1, &outputs};
	D3D12_ROOT_SIGNATURE_DESC global_signature = {2, &parameters[4]};
	D3D12_ROOT_SIGNATURE_DESC scene_signature = {2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE};
	CHECK(D3D12SerializeRootSignature(&global_signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&global_root)));
	CHECK(D3D12SerializeRootSignature(&scene_signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&local_root)));
	D3D12_DESCRIPTOR_RANGE offsets[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 8, 0, 1},
		{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 3, 0, 4},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 16, 0, 50},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 7, 0, 24},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 14, 0, 40},
	};
	D3D12_DESCRIPTOR_RANGE streams = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 11, 3};
	D3D12_ROOT_PARAMETER hit_parameters[4] = {};
	hit_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	hit_parameters[0].DescriptorTable = {palette_rays ? UINT(ARRAYSIZE(offsets)) : 3u, offsets};
	hit_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	hit_parameters[1].Descriptor.ShaderRegister = 13;
	hit_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	hit_parameters[2].DescriptorTable = {1, &streams};
	hit_parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	hit_parameters[3].Constants = {5, 0, scene ? 2u : 16u};
	D3D12_ROOT_SIGNATURE_DESC hit_signature = {ARRAYSIZE(hit_parameters), hit_parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE};
	ComPtr<ID3D12RootSignature> hit_root;
	CHECK(D3D12SerializeRootSignature(&hit_signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr));
	CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&hit_root)));
	auto code = read_file(search_hits ? "rays_draw.cso" : palette_rays ? "rays_structured.cso" :
		single_window ? "rays_cbv.cso" : "rays.cso");
	D3D12_EXPORT_DESC exports[] = {{L"Trace"}, {L"TraceNative"}, {L"TraceMaterials"}, {L"Miss"}, {L"Hit"}};
	D3D12_DXIL_LIBRARY_DESC library = {{code.data(), code.size()}, ARRAYSIZE(exports), exports};
	D3D12_HIT_GROUP_DESC group = {L"Surface", D3D12_HIT_GROUP_TYPE_TRIANGLES, nullptr, L"Hit"};
	D3D12_RAYTRACING_SHADER_CONFIG config = {20, 8};
	D3D12_RAYTRACING_PIPELINE_CONFIG pipeline = {1};
	D3D12_GLOBAL_ROOT_SIGNATURE global = {global_root.Get()};
	D3D12_LOCAL_ROOT_SIGNATURE local = {local_root.Get()};
	D3D12_LOCAL_ROOT_SIGNATURE hit_local = {hit_root.Get()};
	LPCWSTR surface = L"Surface";
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION hit_binding = {nullptr, 1, &surface};
	LPCWSTR raygens[] = {L"Trace", L"TraceNative", L"TraceMaterials"};
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION binding = {nullptr, ARRAYSIZE(raygens), raygens};
	D3D12_STATE_SUBOBJECT objects[] = {
		{D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &library},
		{D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &group},
		{D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &config},
		{D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipeline},
		{D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global},
		{D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &local},
		{D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &binding},
		{D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &hit_local},
		{D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION, &hit_binding},
	};
	binding.pSubobjectToAssociate = &objects[ARRAYSIZE(objects) - 4];
	hit_binding.pSubobjectToAssociate = &objects[ARRAYSIZE(objects) - 2];
	D3D12_STATE_OBJECT_DESC desc = {D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, ARRAYSIZE(objects), objects};
	ComPtr<ID3D12StateObject> state;
	ComPtr<ID3D12StateObjectProperties> props;
	CHECK(dxr->CreateStateObject(&desc, IID_PPV_ARGS(&state)));
	CHECK(state.As(&props));
	ComPtr<ID3D12Resource> upload_table, table, output, readback;
	constexpr UINT bytes = 2 * probes * sizeof(UINT);
	enum Pass : UINT { Direct, Indirect, Compute, NativeRaygen, Pixel, NativeCompute, LateCompute,
		GuardDirect, GuardIndirect, GuardMask, PassCount };
	const UINT pass_count = !scene ? NativeRaygen : PassCount;
	const UINT hit_stride = scene ? 64 : 128;
	const UINT hit_offset = 256 + row.InstanceContributionToHitGroupIndex * hit_stride;
	const UINT table_bytes = hit_offset + hit_stride;
	upload_table.Attach(create_buffer(table_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
	table.Attach(create_buffer(4096 + table_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
	output.Attach(create_buffer(bytes + 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
	readback.Attach(create_buffer(bytes * PassCount + (PassCount - GuardDirect) * 4, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST));
	auto save = [&](Pass pass) {
		transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyBufferRegion(readback.Get(), pass * bytes, output.Get(), 0, bytes);
		if (pass >= GuardDirect)
			list->CopyBufferRegion(readback.Get(), PassCount * bytes + (pass - GuardDirect) * 4, output.Get(), bytes, 4);
		transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	};
	D3D12_DESCRIPTOR_HEAP_DESC heap = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
	ComPtr<ID3D12DescriptorHeap> cpu, gpu;
	CHECK(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&cpu)));
	heap.NumDescriptors = search_hits ? 168 : 66;
	heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	CHECK(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&gpu)));
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
	view.RaytracingAccelerationStructure.Location = top.DestAccelerationStructureData;
	device->CreateShaderResourceView(nullptr, &view, cpu->GetCPUDescriptorHandleForHeapStart());
	device->CopyDescriptorsSimple(1, gpu->GetCPUDescriptorHandleForHeapStart(), cpu->GetCPUDescriptorHandleForHeapStart(), heap.Type);
	auto native = gpu->GetGPUDescriptorHandleForHeapStart();
	const auto increment = device->GetDescriptorHandleIncrementSize(heap.Type);
	auto cpu_slot = [&](UINT index) {
		return D3D12_CPU_DESCRIPTOR_HANDLE{gpu->GetCPUDescriptorHandleForHeapStart().ptr + index * increment};
	};
	auto gpu_slot = [&](UINT index) {
		return D3D12_GPU_DESCRIPTOR_HANDLE{native.ptr + index * increment};
	};
	constexpr UINT original_table = 2, private_table = 7, alternate_table = 12;
	ComPtr<ID3D12Resource> stream_buffer;
	if (search_hits)
		stream_buffer.Attach(create_buffer(32, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON));
	D3D12_SHADER_RESOURCE_VIEW_DESC selector = {};
	if (palette_rays) {
		auto staging = cpu->GetCPUDescriptorHandleForHeapStart();
		selector.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		selector.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		for (UINT slot : {original_table, private_table, alternate_table}) {
			selector.Buffer = {(slot == private_table ? 1024ull : 256ull) / 8 + 2, 2, 8};
			const bool separate = stream_buffer && slot == original_table;
			if (separate)
				selector.Buffer.FirstElement = 2;
			device->CreateShaderResourceView(separate ? stream_buffer.Get() : inputs.Get(), &selector, staging);
			device->CopyDescriptorsSimple(1, cpu_slot(slot + 24), staging, heap.Type);
			device->CreateShaderResourceView(slot == original_table ? texture.detail.Get() : nullptr, &texture.view, cpu_slot(slot + 40));
			device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(slot + 41));
		}
		device->CreateShaderResourceView(nullptr, &view, staging);
	}
	auto offsets_gpu = gpu_slot(original_table);
	auto offsets_cpu = cpu_slot(original_table + 1);
	rest_view.Buffer.NumElements = 1;
	device->CreateShaderResourceView(inputs.Get(), &rest_view, offsets_cpu);
	if (scene) {
		texture.Fill(0);
		for (UINT i = 0; i < ARRAYSIZE(texture.bands); ++i)
			texture.Copy(list.Get(), texture.bands[i].Get(), i, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}
	device->CreateShaderResourceView(texture.original.Get(), &texture.view, cpu_slot(original_table + 2));
	device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(original_table + 3));
	D3D12_CONSTANT_BUFFER_VIEW_DESC material_info = {inputs->GetGPUVirtualAddress() + 256, 256};
	device->CreateConstantBufferView(&material_info, cpu_slot(original_table + 4));
	constexpr UINT native_streams = 20, private_streams = 22;
	D3D12_SHADER_RESOURCE_VIEW_DESC raw = {};
	raw.Format = DXGI_FORMAT_R32_TYPELESS;
	raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	raw.Buffer.NumElements = 1;
	for (UINT slot : {original_table, alternate_table})
		device->CreateShaderResourceView(nullptr, &raw, cpu_slot(slot + 50));
	device->CreateShaderResourceView(inputs.Get(), &raw, cpu_slot(native_streams));
	raw.Buffer.FirstElement = 4;
	device->CreateShaderResourceView(inputs.Get(), &raw, cpu_slot(native_streams + 1));
	auto output_handle = gpu_slot(64);
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
	uav.Format = DXGI_FORMAT_R32_TYPELESS;
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer.NumElements = 2 * probes + 1;
	uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	device->CreateUnorderedAccessView(nullptr, nullptr, &uav, cpu_slot(64));
	const auto ray_output = uav;
	auto inline_handle = gpu_slot(65);
	uav.Format = DXGI_FORMAT_R32_FLOAT;
	uav.Buffer.NumElements = 2 * probes;
	uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
	device->CreateUnorderedAccessView(output.Get(), nullptr, &uav, cpu_slot(65));
	ComPtr<ID3D12Resource> visibility;
	auto handle = gpu_slot(1);
	if (scene) {
		view.RaytracingAccelerationStructure.Location = scene->Address();
		device->CreateShaderResourceView(nullptr, &view, cpu_slot(1));
	}
	visibility.Attach(create_buffer(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
	CHECK(upload_table->Map(0, nullptr, (void**)&data));
	memcpy(data, props->GetShaderIdentifier(L"Trace"), 32);
	memcpy(data + 32, &handle, sizeof(handle));
	memcpy(data + 40, &output_handle, sizeof(output_handle));
	memcpy(data + 64, props->GetShaderIdentifier(L"Miss"), 32);
	memset(data + 256, 0, table_bytes - 256);
	memcpy(data + hit_offset, props->GetShaderIdentifier(L"Surface"), 32);
	memcpy(data + hit_offset + 32, &offsets_gpu, sizeof(offsets_gpu));
	const UINT64 empty_data[] = {inputs->GetGPUVirtualAddress(), gpu_slot(native_streams).ptr, 0};
	memcpy(data + hit_offset + 40, empty_data, sizeof(empty_data));
	if (search_hits)
		memcpy(data + 128, data, 64);
	memcpy(data + 192, props->GetShaderIdentifier(L"TraceNative"), 32);
	memcpy(data + 224, &native, sizeof(native));
	memcpy(data + 232, &output_handle, sizeof(output_handle));
	upload_table->Unmap(0, nullptr);
	list->CopyBufferRegion(table.Get(), 4096, upload_table.Get(), 0, table_bytes);
	transition(list.Get(), table.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	list->SetDescriptorHeaps(1, gpu.GetAddressOf());
	list->SetComputeRootSignature(global_root.Get());
	list->SetComputeRoot32BitConstants(0, ARRAYSIZE(materials), materials, 0);
	list->SetComputeRootShaderResourceView(1, material_rows);
	list->SetPipelineState1(state.Get());
	UINT64 addr = table->GetGPUVirtualAddress() + 4096;
	D3D12_DISPATCH_RAYS_DESC rays = {{addr, 64}, {addr + 64, 32, 32}, {addr + 256, table_bytes - 256, hit_stride}, {}, probes, 1, 1};
	list->DispatchRays(&rays);
	save(Direct);
	if (scene) {
		auto other = rays;
		other.RayGenerationShaderRecord.StartAddress += 192;
		list->SetComputeRoot32BitConstant(0, 0, 0);
		list->DispatchRays(&other);
		save(NativeRaygen);
		list->SetComputeRoot32BitConstant(0, materials[0], 0);
	}
	ComPtr<ID3D12CommandSignature> indirect;
	D3D12_INDIRECT_ARGUMENT_DESC action = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS};
	D3D12_COMMAND_SIGNATURE_DESC commands = {sizeof(rays), 1, &action};
	CHECK(device->CreateCommandSignature(&commands, nullptr, IID_PPV_ARGS(&indirect)));
	ComPtr<ID3D12Resource> persistent_hits;
	ComPtr<ID3D12CommandAllocator> hit_allocator;
	ComPtr<ID3D12GraphicsCommandList> hit_upload;
	if (stream_buffer) {
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&hit_allocator)));
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, hit_allocator.Get(), nullptr, IID_PPV_ARGS(&hit_upload)));
		hit_upload->CopyBufferRegion(stream_buffer.Get(), 16, inputs.Get(), 272, 16);
		transition(hit_upload.Get(), stream_buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		CHECK(hit_upload->Close());
	} else if (!scene) {
		// The dispatch list has no copy or transition identifying this table before use.
		persistent_hits.Attach(create_buffer(4096 + rays.HitGroupTable.SizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&hit_allocator)));
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, hit_allocator.Get(), nullptr, IID_PPV_ARGS(&hit_upload)));
		hit_upload->CopyBufferRegion(persistent_hits.Get(), 4096, upload_table.Get(), 256, rays.HitGroupTable.SizeInBytes);
		transition(hit_upload.Get(), persistent_hits.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		CHECK(hit_upload->Close());
		rays.HitGroupTable.StartAddress = persistent_hits->GetGPUVirtualAddress() + 4096;
	}
	ComPtr<ID3D12Resource> source, arguments;
	const UINT64 ray_offset = persistent_hits ? sizeof(rays) : 0;
	source.Attach(create_buffer(2 * sizeof(rays), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
	arguments.Attach(create_buffer(2 * sizeof(rays), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
	CHECK(source->Map(0, nullptr, (void**)&data));
	if (persistent_hits) {
		auto empty = rays;
		empty.Width = 0;
		memcpy(data, &empty, sizeof(empty));
	}
	memcpy(data + ray_offset, &rays, sizeof(rays));
	source->Unmap(0, nullptr);
	if (search_hits) {
		constexpr auto prefix = offsetof(D3D12_DISPATCH_RAYS_DESC, Width);
		list->CopyBufferRegion(arguments.Get(), 0, source.Get(), 0, prefix);
		list->CopyBufferRegion(arguments.Get(), prefix, source.Get(), prefix, sizeof(rays) - prefix);
	} else {
		list->CopyResource(arguments.Get(), source.Get());
	}
	transition(list.Get(), arguments.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
	if (persistent_hits)
		list->ExecuteIndirect(indirect.Get(), 1, arguments.Get(), 0, nullptr, 0);
	list->ExecuteIndirect(indirect.Get(), 1, arguments.Get(), ray_offset, nullptr, 0);
	if (persistent_hits)
		transition(list.Get(), persistent_hits.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
	save(Indirect);
	transition(list.Get(), arguments.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
	ComPtr<ID3D12Resource> guard_upload, guard_table;
	std::optional<Dx12Ray::HitSurface> hit_surface, draws[2];
	std::unique_ptr<Dx12Ray::GuardedDispatch> guarded[PassCount - GuardDirect];
	D3D12_DISPATCH_RAYS_DESC expected = rays;
	BYTE records[320] = {};
	Dx12Ray::LocalBinding draw_bindings[2][3];
	const UINT table_storage = search_hits ? 2 * sizeof(records) : sizeof(records);
	auto alternate = gpu_slot(alternate_table);
	if (scene) {
		auto tint_gpu = gpu_slot(private_table);
		auto tint_view = rest_view;
		tint_view.Buffer.FirstElement = 52;
		device->CreateShaderResourceView(inputs.Get(), &tint_view, cpu_slot(private_table + 1));
		const UINT slot = materials[1], channel = palette_rays ? 0 : 1;
		const Dx12Ray::HitTextureRange maps[] = {{1, private_table + 2, source_view}, {4, private_table + 40, source_view}};
		const Dx12Ray::HitTable target{gpu.Get(), {maps, palette_rays ? 2u : 1u}, ARRAYSIZE(texture.bands),
			private_streams + 1, private_table + 50};
		hit_surface = producer->WriteHitSurface(device, slot, channel, target);
		if (!hit_surface)
			ExitProcess(1);
		auto overlap = target;
		overlap.coordinates = maps[0].start + 1;
		if (producer->WriteHitSurface(device, slot, channel, overlap))
			ExitProcess(1);
		overlap = target;
		overlap.positions = target.coordinates;
		if (producer->WriteHitSurface(device, slot, channel, overlap))
			ExitProcess(1);
		Dx12Ray::HitTextureRange rejected[] = {{4, maps[0].start, source_view}, {5, maps[1].start, source_view}};
		auto invalid = target;
		invalid.textures = rejected;
		if (producer->WriteHitSurface(device, slot, channel, invalid))
			ExitProcess(1);
		rejected[1] = {1, maps[0].start + 1, source_view};
		if (producer->WriteHitSurface(device, slot, channel, invalid))
			ExitProcess(1);
		rejected[1] = {1, maps[1].start, source_view};
		rejected[1].source.mapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1, 0, 2, 3);
		if (producer->WriteHitSurface(device, slot, channel, invalid)) {
			fprintf(stderr, "Accepted a hit view with a different component mapping\n");
			ExitProcess(1);
		}
		raw.Buffer.FirstElement = 0;
		device->CreateShaderResourceView(nullptr, &raw, cpu_slot(private_streams));
		CHECK(inputs->Map(0, nullptr, (void**)&data));
		memcpy(data + 1024, &hit_surface->layout, sizeof(hit_surface->layout));
		inputs->Unmap(0, nullptr);
		D3D12_CONSTANT_BUFFER_VIEW_DESC private_info = {inputs->GetGPUVirtualAddress() + 1024, 256};
		device->CreateConstantBufferView(&private_info, cpu_slot(private_table + 4));
		device->CreateShaderResourceView(inputs.Get(), &rest_view, cpu_slot(alternate_table + 1));
		device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(alternate_table + 2));
		device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(alternate_table + 3));
		device->CreateConstantBufferView(&material_info, cpu_slot(alternate_table + 4));

		guard_upload.Attach(create_buffer(table_storage + 2 * sizeof(expected), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		guard_table.Attach(create_buffer(table_storage, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST));
		auto base = guard_table->GetGPUVirtualAddress();
		expected.RayGenerationShaderRecord = {base, 64};
		expected.HitGroupTable = {base + 64, search_hits ? 256u : 128u, 64};
		memcpy(records, props->GetShaderIdentifier(L"TraceMaterials"), 32);
		memcpy(records + 32, &native, sizeof(native));
		memcpy(records + 40, &output_handle, sizeof(output_handle));
		for (UINT offset : {64u, 128u}) {
			memcpy(records + offset, props->GetShaderIdentifier(L"Surface"), 32);
			memcpy(records + offset + 32, &offsets_gpu, sizeof(offsets_gpu));
			memcpy(records + offset + 40, empty_data, sizeof(empty_data));
		}
		if (search_hits)
			memcpy(records + 192, records + 64, 128);
		list->CopyBufferRegion(guard_table.Get(), 0, guard_upload.Get(), 0, table_storage);
		list->CopyBufferRegion(arguments.Get(), 0, guard_upload.Get(), table_storage, 2 * sizeof(expected));
		transition(list.Get(), guard_table.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transition(list.Get(), arguments.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		auto program = Dx12Ray::DispatchProgram::Create(dxr.Get());
		UINT64 budget = 1 << 20;
		Dx12Ray::LocalBinding as_binding{32, handle.ptr};
		Dx12Ray::LocalBinding hit_bindings[] = {{32, tint_gpu.ptr}, {40, hit_surface->address},
			{48, gpu_slot(private_streams).ptr}, {56, 1}};
		Dx12Ray::ShaderRecord rg{{records, 64}, {&as_binding, 1}};
		Dx12Ray::ShaderRecord native_hit{{records + 64, 64}, {}}, surface_hit{{records + 128, 64}, hit_bindings};
		Dx12Ray::HitRecord geometry_records[] = {{}, {{&surface_hit, 1}}};
		Dx12Ray::HitRecord unchanged[2] = {};
		Dx12Ray::HitInstance users[] = {{255, 0, geometry_records}, {255, 0, unchanged}, {255, 0, geometry_records}};
		Dx12Ray::HitInstance masked[] = {{255, 0, {}}, {255, 0, {}}, {255, 0, {}}};
		Dx12Ray::HitTrace traces[] = {{0, 0, 0, masked}, {255, 0, 1, users}};
		Dx12Ray::DispatchInput input{expected, *scene, guard_table.Get(), guard_table.Get()};
		if (Dx12Ray::GuardedDispatch::Prepare(dxr.Get(), program, input, rg, traces, budget)) {
			fprintf(stderr, "Shared material changed for a native user\n");
			ExitProcess(1);
		}
		users[1].geometry = geometry_records;
		if (Dx12Ray::GuardedDispatch::Prepare(dxr.Get(), program, input, rg, traces, budget)) {
			fprintf(stderr, "A required material row had no replacement BLAS\n");
			ExitProcess(1);
		}
		// The hit shader excludes both siblings by ID and resolved BLAS address.
		users[1].access = users[2].access = Dx12Ray::HitInstance::Access::ShaderChecksAddress;
		Dx12Ray::HitTrace shared[] = {{255, 1, 0, users}};
		if (Dx12Ray::GuardedDispatch::Prepare(dxr.Get(), program, input, rg, shared, budget)) {
			fprintf(stderr, "A zero multiplier aliased an unchanged geometry\n");
			ExitProcess(1);
		}
		if (material_scene) {
			view.RaytracingAccelerationStructure.Location = material_scene->Address();
			device->CreateShaderResourceView(nullptr, &view, cpu_slot(63));
			as_binding.value = gpu_slot(63).ptr;
			geometry_records[0].variants = {&native_hit, 1};
			users[1] = {255, 0, unchanged};
			users[2] = {255, 0, {}, Dx12Ray::HitInstance::Access::NativeTable};
		}
		Dx12Ray::HitRecord per_draw[3] = {geometry_records[0]};
		Dx12Ray::ShaderRecord variants[2][2];
		BYTE rotated[56];
		if (search_hits) {
			const auto *bottom = material_scene->Combined();
			memcpy(rotated, records + 128, sizeof(rotated));
			const UINT64 pair[] = {alternate.ptr, inputs->GetGPUVirtualAddress() + 256};
			memcpy(rotated + 32, pair, sizeof(pair));
			for (UINT i = 0; i < ARRAYSIZE(draws); ++i) {
				const UINT table = 66 + i * 51;
				device->CreateShaderResourceView(texture.bands[1].Get(), &texture.view, cpu_slot(table + 40));
				const Dx12Ray::HitTextureRange textures[] = {{1, table + 2, source_view}, {6, table + 40, source_view}};
				draws[i] = bottom->WriteHitSurface(device, slot + i, channel, {gpu.Get(), textures, 1, table + 19, table + 50});
				if (!draws[i] || !draws[i]->index_offset)
					ExitProcess(1);
				device->CreateShaderResourceView(inputs.Get(), &tint_view, cpu_slot(table + 1));
				device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(table + 3));
				device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(table + 41));
				const UINT offset = 1280 + 256 * i;
				const UINT draw_info[] = {*draws[i]->index_offset, slot};
				CHECK(inputs->Map(0, nullptr, (void**)&data));
				memcpy(data + offset, &draws[i]->layout, sizeof(draws[i]->layout));
				memcpy(data + offset + sizeof(draws[i]->layout), draw_info, sizeof(draw_info));
				inputs->Unmap(0, nullptr);
				D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {inputs->GetGPUVirtualAddress() + offset, 256};
				device->CreateConstantBufferView(&cbv, cpu_slot(table + 4));
				device->CreateShaderResourceView(nullptr, &raw, cpu_slot(table + 18));
				selector.Buffer.FirstElement = 1024 / 8 + 2;
				device->CreateShaderResourceView(inputs.Get(), &selector, cpu_slot(table + 24));
				auto &bindings = draw_bindings[i];
				bindings[0] = {32, gpu_slot(table).ptr};
				bindings[1] = {40, draws[i]->address};
				bindings[2] = {48, gpu_slot(table + 18).ptr};
				variants[i][0] = {surface_hit.expected.first(sizeof(rotated)), bindings};
				variants[i][1] = {rotated, bindings};
				per_draw[i + 1].variants = variants[i];
			}
			users[0].geometry = per_draw;
			for (auto &trace : traces)
				trace.instances = trace.instances.first(1);
		}
		const auto &dispatch_scene = material_scene ? *material_scene : *scene;
		Dx12Ray::DispatchInput dispatch_input{expected, dispatch_scene, guard_table.Get(), guard_table.Get()};
		for (UINT i = 0; GuardDirect + i < pass_count; ++i) {
			auto pass = Pass(GuardDirect + i);
			if (pass == GuardMask && search_hits) {
				variants[0][1] = variants[0][0];
			} else if (pass == GuardMask) {
				users[2] = {0, 0, unchanged};
				masked[2].mask = 0;
			}
			if (pass == GuardIndirect || pass == GuardMask) {
				dispatch_input.arguments = arguments.Get();
				dispatch_input.argument_offset = pass == GuardIndirect ? 0 : sizeof(expected);
				dispatch_input.argument_state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
			}
			if (search_hits && pass != GuardDirect) {
				guarded[i] = Dx12Ray::GuardedDispatch::PrepareIndirect(dxr.Get(), program, arguments.Get(),
					dispatch_input.argument_offset, budget, 7 * 64);
				if (guarded[i] && pass == GuardMask &&
						!guarded[i]->BindHits(expected, dispatch_scene, {rg.expected.first(40), rg.changes}, traces))
					ExitProcess(1);
			} else {
				guarded[i] = Dx12Ray::GuardedDispatch::Prepare(dxr.Get(), program, dispatch_input, rg, traces, budget);
			}
			if (!guarded[i]) {
				fprintf(stderr, "Failed to prepare hit records for the reachable trace site\n");
				ExitProcess(1);
			}
			transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyBufferRegion(output.Get(), bytes, inputs.Get(), 160, 4);
			transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			guarded[i]->Record(list.Get(), [&] {
				list->SetComputeRootSignature(global_root.Get());
				list->SetComputeRoot32BitConstants(0, ARRAYSIZE(materials), materials, 0);
				if (search_hits) {
					const UINT64 address = dispatch_scene.Combined()->Address();
					list->SetComputeRoot32BitConstants(0, 2, &address, 5);
				}
				list->SetComputeRoot32BitConstant(0, bytes, 7);
				list->SetComputeRootShaderResourceView(1, dispatch_scene.Instances()->GetGPUVirtualAddress());
				list->SetPipelineState1(state.Get());
			});
			save(pass);
		}
		transition(list.Get(), arguments.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
		transition(list.Get(), guard_table.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		if (material_scene)
			transition(list.Get(), material_scene->Instances(), read_rows, D3D12_RESOURCE_STATE_COPY_DEST);
		for (auto &band : texture.bands) {
			transition(list.Get(), band.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
			band.Reset();
		}
	}
	auto query = read_file("query.cso");
	D3D12_COMPUTE_PIPELINE_STATE_DESC compute = {};
	compute.pRootSignature = root.Get();
	compute.CS = {query.data(), query.size()};
	ComPtr<ID3D12PipelineState> pso;
	CHECK(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&pso)));
	list->SetPipelineState(pso.Get());
	list->SetComputeRootSignature(root.Get());
	list->SetComputeRootDescriptorTable(0, scene ? handle : native);
	list->SetComputeRootDescriptorTable(1, inline_handle);
	list->SetComputeRootConstantBufferView(2, visibility->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstants(4, ARRAYSIZE(materials), materials, 0);
	list->SetComputeRootShaderResourceView(5, material_rows);
	list->Dispatch(1, 1, 1);
	save(Compute);
	transition(list.Get(), table.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
	ComPtr<ID3D12PipelineState> pixel, shadow;
	ComPtr<ID3D12CommandSignature> dispatch;
	ComPtr<ID3D12Resource> groups;
	auto late_cpu = gpu->GetCPUDescriptorHandleForHeapStart();
	if (scene) {
		auto vs = read_file("query_vs.cso"), ps = read_file("query_ps.cso");
		graphics.InputLayout = {};
		graphics.VS = {vs.data(), vs.size()};
		graphics.PS = {ps.data(), ps.size()};
		CHECK(device->CreateGraphicsPipelineState(&graphics, IID_PPV_ARGS(&pixel)));
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		list->SetPipelineState(pixel.Get());
		list->SetGraphicsRootSignature(global_root.Get());
		list->SetGraphicsRootSignature(root.Get());
		list->SetGraphicsRootDescriptorTable(0, handle);
		list->SetGraphicsRootDescriptorTable(1, inline_handle);
		list->SetGraphicsRootConstantBufferView(2, visibility->GetGPUVirtualAddress());
		list->SetGraphicsRoot32BitConstants(4, ARRAYSIZE(materials), materials, 0);
		list->SetGraphicsRootShaderResourceView(5, material_rows);
		list->DrawInstanced(3, 1, 0, 0);
		save(Pixel);
		list->SetPipelineState(pso.Get());
		list->SetComputeRootDescriptorTable(0, native);
		list->SetComputeRoot32BitConstant(4, 0, 0);
		list->Dispatch(1, 1, 1);
		save(NativeCompute);
		late_cpu.ptr += handle.ptr - native.ptr + shadows.OffsetInDescriptorsFromTableStart *
			device->GetDescriptorHandleIncrementSize(heap.Type);
		device->CopyDescriptorsSimple(1, late_cpu, cpu->GetCPUDescriptorHandleForHeapStart(), heap.Type);
		auto visibility_query = read_file("visibility.cso");
		compute.CS = {visibility_query.data(), visibility_query.size()};
		CHECK(device->CreateComputePipelineState(&compute, IID_PPV_ARGS(&shadow)));
		list->SetPipelineState(shadow.Get());
		list->SetComputeRootDescriptorTable(6, handle);
		D3D12_DISPATCH_ARGUMENTS grid = {1, 1, 1};
		groups.Attach(create_buffer(sizeof(grid), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
		CHECK(groups->Map(0, nullptr, (void**)&data));
		memcpy(data, &grid, sizeof(grid));
		groups->Unmap(0, nullptr);
		action.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
		commands.ByteStride = sizeof(grid);
		CHECK(device->CreateCommandSignature(&commands, nullptr, IID_PPV_ARGS(&dispatch)));
		list->ExecuteIndirect(dispatch.Get(), 1, groups.Get(), 0, nullptr, 0);
		save(LateCompute);
		transition(list.Get(), scene->Instances(), read_rows, D3D12_RESOURCE_STATE_COPY_DEST);
	}
	CHECK(list->Close());
	if (!scene)
		device->CopyDescriptorsSimple(1, cpu_slot(1), cpu->GetCPUDescriptorHandleForHeapStart(), heap.Type);
	device->CreateUnorderedAccessView(output.Get(), nullptr, &ray_output, cpu_slot(64));
	if (search_hits)
		device->CreateUnorderedAccessView(output.Get(), nullptr, &ray_output, cpu_slot(61));

	ComPtr<ID3D12CommandQueue> ray_queue;
	ComPtr<ID3D12Fence> completion;
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&ray_queue)));
	CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completion)));
	CHECK(ray_queue->Wait(fence, signal()));
	UINT64 replay = 0;
	for (UINT iteration : {17u, 18u, 19u, 20u, 23u, 31u, 47u}) {
		const bool reject_replay = iteration == 20;
		const UINT sample = reject_replay ? 19 : iteration;
		if ((reject_replay && !search_hits) || (!scene && sample == 47) || (!palette_rays && (sample == 18 || sample == 19)))
			continue;
		if (search_hits) {
			const UINT64 address = addr + (sample == 19 ? 128 : 0);
			CHECK(source->Map(0, nullptr, (void**)&data));
			memcpy(data, &address, sizeof(address));
			source->Unmap(0, nullptr);
		}
		const bool invalid_indices = sample == 18;
		if (toggle_pose && replay)
			CHECK(swap_chain->Present(0, 0));
		const UINT id = sample <= 19 ? 17 : sample;
		const UINT texture_mask = sample == 19 ? 0x201008 : 0;
		const UINT live_tint = 0x220044;
		if (invalid_indices || sample == 19) {
			CHECK(skin.attributes->Map(0, nullptr, (void**)&data));
			const UINT16 last = invalid_indices ? 0 : 3;
			memcpy(data + 256 + 6 * sizeof(UINT16), &last, sizeof(last));
			skin.attributes->Unmap(0, nullptr);
		}
		if (invalid_indices || sample == 19 || id == 47) {
			CHECK(inputs->Map(0, nullptr, (void**)&data));
			const UINT marker = invalid_indices || id == 47 ? tint | 0x80000000 : tint;
			memcpy(data + 208, &marker, sizeof(marker));
			inputs->Unmap(0, nullptr);
		}
		if (sample == 18) {
			CHECK(inputs->Map(0, nullptr, (void**)&data));
			const float delta[] = {0.0001f, -0.0001f, 0, 0.25f, 0, 0};
			memcpy(data + 368, delta, sizeof(delta));
			inputs->Unmap(0, nullptr);
		}
		if (sample == 19) {
			CHECK(inputs->Map(0, nullptr, (void**)&data));
			const UINT extra_start = 0;
			memcpy(data + 256 + 5 * sizeof(UINT), &extra_start, sizeof(extra_start));
			inputs->Unmap(0, nullptr);
		}
		if (palette_rays && (sample == 19 || sample == 23))
			texture.Fill(texture_mask);
		if (!scene && id == 31) {
			palette.Buffer.NumElements = 6;
			device->CreateShaderResourceView(inputs.Get(), &palette, palette_cpu);
		}
		if (palette_rays && id != 17) {
			if (id == 31) {
				selector.Buffer.FirstElement = 512 / selector.Buffer.StructureByteStride + 2;
				device->CreateShaderResourceView(inputs.Get(), &selector, cpu_slot(original_table + 24));
			}
			extra_view.Buffer.FirstElement = id == 23 ? 86 : 80;
			device->CreateShaderResourceView(inputs.Get(), &extra_view, extra_cpu);
			bind_vectors(id == 31 ? 2 : 0, id == 47 ? 2 : 0);
		}
		if (id == 23) {
			if (!scene) {
				CHECK(upload_table->Map(0, nullptr, (void**)&data));
				const UINT stream = 1;
				memcpy(data + hit_offset + 56 + 3 * 16, &stream, sizeof(stream));
				upload_table->Unmap(0, nullptr);
			}
			CHECK(inputs->Map(0, nullptr, (void**)&data));
			const UINT layout[] = {UINT_MAX, 4, 29};
			memcpy(data + 256 + 28, streamFlags + 1, sizeof(UINT));
			memcpy(data + 768, layout, sizeof(layout));
			inputs->Unmap(0, nullptr);
			if (single_window) {
				const float shift = 0.05f;
				CHECK(inputs->Map(0, nullptr, (void**)&data));
				memcpy(data + 112 + 3 * sizeof(float), &shift, sizeof(shift));
				inputs->Unmap(0, nullptr);
			}
			rest_view.Buffer.FirstElement++;
			device->CreateShaderResourceView(inputs.Get(), &rest_view, offsets_cpu);
			material_info.BufferLocation += 256;
			device->CreateConstantBufferView(&material_info, cpu_slot(original_table + 4));
			device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(original_table + 2));
			if (palette_rays)
				device->CreateShaderResourceView(nullptr, &texture.view, cpu_slot(original_table + 40));
		}
		const UINT indirect_width = sample == 19 || id == 47 ? probes - 1 : probes;
		if (scene) {
			auto actual = expected;
			actual.Width = indirect_width;
			CHECK(guard_upload->Map(0, nullptr, (void**)&data));
			memcpy(data, records, sizeof(records));
			if (id == 23)
				memcpy(data, props->GetShaderIdentifier(L"TraceNative"), 32);
			if (id == 31)
				memcpy(data + 160, &alternate, sizeof(alternate));
			if (id == 47) {
				actual.RayGenerationShaderRecord.StartAddress = addr + 192;
				if (search_hits)
					actual.RayGenerationShaderRecord.SizeInBytes = 48;
			}
			if (search_hits && sample == 19) {
				memcpy(data + sizeof(records), records, sizeof(records));
				const UINT64 pair[] = {alternate.ptr, inputs->GetGPUVirtualAddress() + 256};
				memcpy(data + sizeof(records) + 288, pair, sizeof(pair));
				memcpy(data + sizeof(records) + 312, &live_tint, sizeof(live_tint));
				const auto live_output = gpu_slot(61);
				memcpy(data + sizeof(records) + 40, &live_output, sizeof(live_output));
				actual.RayGenerationShaderRecord.StartAddress += sizeof(records);
				actual.HitGroupTable.StartAddress += sizeof(records);
			}
			if (search_hits) {
				// The rotated descriptor and its companion address become known after Close.
				const BYTE *prefix = sample == 19 ? data + sizeof(records) + 256 : records + 128;
				Dx12Ray::ShaderRecord hit[] = {{{records + 64, 64}, {}},
					{{prefix, 56}, draw_bindings[0]}, {{prefix, 56}, draw_bindings[1]}};
				Dx12Ray::HitRecord slots[] = {{{hit, 1}}, {{hit + 1, 1}}, {{hit + 2, 1}}};
				Dx12Ray::HitInstance target{255, 0, slots};
				Dx12Ray::HitTrace trace{255, 0, 1, {&target, 1}};
				Dx12Ray::LocalBinding table_binding{32, gpu_slot(63).ptr};
				auto binding = actual;
				if (reject_replay)
					binding.HitGroupTable.StrideInBytes = 32;
				if (guarded[GuardIndirect - GuardDirect]->BindHits(binding, *material_scene,
						{{records, 40}, {&table_binding, 1}}, {&trace, 1}) == reject_replay)
					ExitProcess(1);
			}
			memcpy(data + table_storage, &actual, sizeof(actual));
			memcpy(data + table_storage + sizeof(actual), &expected, sizeof(expected));
			guard_upload->Unmap(0, nullptr);
			view.RaytracingAccelerationStructure.Location = id == 17 ? scene->Address() : top.DestAccelerationStructureData;
			device->CreateShaderResourceView(nullptr, &view, late_cpu);
		}
		row.InstanceID = captured && id >= 31 ? 17 : id;
		row.Transform[2][3] = id == 47 ? 0.1f : 0;
		auto second = row;
		second.InstanceID = 42;
		second.Transform[0][3] = 2;
		second.InstanceMask = (search_hits ? id == 47 : id == 31) ? 255 : 0;
		third.InstanceMask = captured && (search_hits ? sample == 17 : id == 17 || id == 31) ? 255 : 0;
		third.Transform[2][3] = id == 17 ? 0.1f : 0;
		CHECK(rows->Map(0, nullptr, (void**)&data));
		memcpy(data, &row, sizeof(row));
		memcpy(data + sizeof(row), &second, sizeof(second));
		memcpy(data + 2 * sizeof(row), &third, sizeof(third));
		rows->Unmap(0, nullptr);
		if (live_rows) {
			auto active = row;
			active.InstanceContributionToHitGroupIndex = sample == 19 ? 2 : 0;
			CHECK(live_rows->Map(0, nullptr, (void**)&data));
			memcpy(data, &active, sizeof(row));
			memcpy(data + sizeof(row), &second, sizeof(second));
			memcpy(data + 2 * sizeof(row), &third, sizeof(third));
			live_rows->Unmap(0, nullptr);
		}
		CHECK(visibility->Map(0, nullptr, (void**)&data));
		memcpy(data, &id, sizeof(id));
		visibility->Unmap(0, nullptr);
		const bool same_batch = stream_buffer && reject_replay;
		if (hit_upload && !same_batch) {
			ID3D12CommandList *uploads[] = {hit_upload.Get()};
			ray_queue->ExecuteCommandLists(1, uploads);
		}
		ID3D12CommandList *lists[] = {hit_upload.Get(), list.Get()};
		ComPtr<ID3D12Fence> gate;
		if (delayed_presents && id == 47) {
			CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
			CHECK(ray_queue->Wait(gate.Get(), 1));
		}
		ray_queue->ExecuteCommandLists(same_batch ? 2 : 1, same_batch ? lists : lists + 1);
		CHECK(ray_queue->Signal(completion.Get(), ++replay));
		if (gate) {
			for (UINT i = 0; i < delayed_presents; ++i)
				CHECK(swap_chain->Present(0, 0));
			CHECK(gate->Signal(1));
		}
		CHECK(queue->Wait(completion.Get(), replay));
		wait_for(signal());
		build_list.Reset();
		build_allocator.Reset();
		producer.reset();
		UINT *values;
		CHECK(readback->Map(0, nullptr, (void**)&values));
		UINT other = second.InstanceMask ? second.InstanceID : 0;
		UINT sibling = third.InstanceMask ? third.InstanceID : 0;
		UINT original[probes] = {row.InstanceID, 0, row.InstanceID, other, 0, 0, 0, sibling, 0};
		UINT animated[probes] = {0, 0, 0, other, row.InstanceID, row.InstanceID, 0,
			id == 17 ? sibling : 0, id == 31 ? sibling : 0};
		const char *names[] = {"direct", "indirect", "compute", "native raygen", "pixel", "native compute", "late compute",
			"guard direct", "guard indirect", "guard mask"};
		for (UINT pass = 0; pass < pass_count; ++pass) {
			bool checked = pass >= GuardDirect;
			const UINT expected_rays = pass == GuardIndirect ? indirect_width : probes;
			if (checked && values[PassCount * probes * 2 + pass - GuardDirect] != expected_rays) {
				fprintf(stderr, "Ray count error in %s, expected %u\n", names[pass], expected_rays);
				ExitProcess(1);
			}
			bool replaced = scene && !invalid_indices && (id == 17 || id == 31) && pass != NativeRaygen && pass != NativeCompute && pass != GuardMask &&
				((pass != LateCompute && !checked) || id == 17) && !(checked && search_hits && sibling) &&
				!(reject_replay && pass == GuardIndirect);
			auto expected = replaced ? animated : original;
			bool alternate_raygen = checked && (id == 23 || (id == 47 && pass == GuardIndirect));
			UINT tag = pass == Pixel ? 512 : pass == NativeRaygen || alternate_raygen ? 256 : 0;
			printf("%s:", names[pass]);
			for (UINT i = 0; i < expected_rays; ++i) {
				const UINT *pair = values + (pass * probes + i) * 2;
				float hit[2];
				if (pass == Direct || pass == Indirect || pass == NativeRaygen || checked) {
					hit[0] = float(pair[0]);
					hit[1] = float(pair[1]);
				} else {
					memcpy(hit, pair, sizeof(hit));
				}
				UINT color = expected[i] ? 0x808080 : 0;
				if (replaced && pass != LateCompute && (i == 4 || i == 5)) {
					// The second UV channel mirrors u = .525 across the texture.
					UINT texel = (i == 4 ? 0x814200 : 0x800f00) | (palette_rays ? 66 : 60);
					color = checked ? texel ^ (i == 4 ? texture_mask : 0) ^ tint : materials[i - 1];
					if (search_hits && pass == GuardIndirect && sample == 19)
						color ^= live_tint;
					if (checked && palette_rays)
						color ^= (i == 4 ? 0x804200 : 0x810f00 ^ texture_mask) >> 8;
				}
				printf(" %.0f", hit[0] - tag);
				UINT expected_hit = pass == LateCompute ? UINT(expected[i] != 0) : expected[i];
				if (hit[0] != expected_hit + tag || hit[1] != color) {
					printf(" expected %u, color %.0f expected %u\n", expected_hit, hit[1], color);
					fflush(stdout);
					ExitProcess(1);
				}
			}
			printf("\n");
		}
		readback->Unmap(0, nullptr);
	}
	if (palette_rays) {
		ID3D12CommandList *draws[] = {skin.raster_list.Get()};
		using Pair = PaletteProbe::PosePair;
		UINT tag = 5;
		for (auto pair : {Pair::Forward, Pair::Reverse, Pair::Missing, Pair::Partial, Pair::Forward}) {
			tag += 18;
			const auto *pose = pair == Pair::Partial ? skin.partial.get() : pair == Pair::Reverse ? skin.previous.get() : skin.current.get();
			const auto *history = pair == Pair::Reverse ? skin.current.get() : skin.previous.get();
			if (skin.replay->BindPose(device, pose, pair == Pair::Missing ? nullptr : history, skin.streams_in) != (pair != Pair::Missing)) {
				fprintf(stderr, "Unexpected pose selection for replay %u\n", UINT(pair));
				ExitProcess(1);
			}
			CHECK(skin.attributes->Map(0, nullptr, (void**)&data));
			memcpy(data + sizeof(UINT), &tag, sizeof(tag));
			skin.attributes->Unmap(0, nullptr);
			queue->ExecuteCommandLists(1, draws);
			wait_for(signal());
			skin.Verify(tag, pair);
		}
	}
}
