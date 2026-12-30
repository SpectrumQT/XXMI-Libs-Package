#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <optional>
#include "../../common/lod.h"

using Microsoft::WRL::ComPtr;

static unsigned failures;

static void require(HRESULT result, const char *operation)
{
	if (FAILED(result)) {
		std::fprintf(stderr, "%s failed: 0x%08x\n", operation, static_cast<unsigned>(result));
		std::exit(1);
	}
}

static void expect(bool result, const char *contract)
{
	std::printf("%s %s\n", result ? "PASS" : "FAIL", contract);
	if (!result)
		++failures;
}

static auto input_layout(ID3D11Device *device)
{
	constexpr char source[] = "float4 main(float4 position : POSITION) : SV_Position { return position; }";
	ComPtr<ID3DBlob> signature;
	require(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "vs_4_0",
			0, 0, signature.GetAddressOf(), nullptr), "compile input signature");

	const D3D11_INPUT_ELEMENT_DESC element =
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
	ComPtr<ID3D11InputLayout> layout;
	require(device->CreateInputLayout(&element, 1, signature->GetBufferPointer(), signature->GetBufferSize(),
			layout.GetAddressOf()), "create input layout");
	return layout;
}

static auto current_layout(ID3D11DeviceContext *context)
{
	ComPtr<ID3D11InputLayout> layout;
	context->IAGetInputLayout(layout.GetAddressOf());
	return layout;
}

static void check_resets(ID3D11Device *device, ID3D11DeviceContext *context)
{
	const auto layout = input_layout(device);

	context->IASetInputLayout(layout.Get());
	context->ClearState();
	expect(!current_layout(context), "ClearState clears the tracked input layout");

	ComPtr<ID3D11DeviceContext> deferred;
	require(device->CreateDeferredContext(0, deferred.GetAddressOf()), "create deferred context");
	deferred->IASetInputLayout(layout.Get());
	ComPtr<ID3D11CommandList> commands;
	require(deferred->FinishCommandList(FALSE, commands.GetAddressOf()), "finish command list");
	expect(!current_layout(deferred.Get()), "FinishCommandList(FALSE) clears the tracked input layout");

	context->IASetInputLayout(layout.Get());
	context->ExecuteCommandList(commands.Get(), TRUE);
	expect(current_layout(context).Get() == layout.Get(), "ExecuteCommandList(TRUE) preserves the input layout");
	context->ExecuteCommandList(commands.Get(), FALSE);
	expect(!current_layout(context), "ExecuteCommandList(FALSE) clears the tracked input layout");
}

static void check_swap(ID3D11Device *device, ID3D11DeviceContext1 *context)
{
	ComPtr<ID3D11Device1> device1;
	require(device->QueryInterface(IID_PPV_ARGS(device1.GetAddressOf())), "query device1");

	const auto first = input_layout(device);
	const auto second = input_layout(device);

	constexpr D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	ComPtr<ID3DDeviceContextState> alternate;
	require(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
			nullptr, alternate.GetAddressOf()), "create alternate context state");

	context->IASetInputLayout(first.Get());
	ComPtr<ID3DDeviceContextState> original;
	context->SwapDeviceContextState(alternate.Get(), original.GetAddressOf());
	expect(!current_layout(context), "fresh context state has no input layout");
	if (!original)
		std::exit(1);

	context->IASetInputLayout(second.Get());
	context->SwapDeviceContextState(original.Get(), nullptr);
	expect(current_layout(context).Get() == first.Get(), "switching back restores the original layout");
	context->SwapDeviceContextState(alternate.Get(), nullptr);
	expect(current_layout(context).Get() == second.Get(), "a switch without an output pointer still saves the layout");
	context->SwapDeviceContextState(nullptr, nullptr);
	expect(current_layout(context).Get() == second.Get(), "a null context state leaves the layout bound");
}

static void check_constant_buffer_ranges(ID3D11Device *device, ID3D11DeviceContext1 *context)
{
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = 512;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	ComPtr<ID3D11Buffer> buffer;
	require(device->CreateBuffer(&desc, nullptr, buffer.GetAddressOf()), "create constant buffer");

	constexpr UINT first = 16, count = 16;
	auto *binding = buffer.Get();
	context->VSSetConstantBuffers1(0, 1, &binding, &first, &count);
	ComPtr<ID3D11Buffer> bound;
	UINT bound_first = 0, bound_count = 0;
	context->VSGetConstantBuffers1(0, 1, bound.GetAddressOf(), &bound_first, &bound_count);
	expect(bound.Get() == buffer.Get() && bound_first == first && bound_count == count,
			"the context wrapper forwards D3D11.1 constant buffer ranges");
}

enum class LodCase { Direct, Split, Skin, SeparateUV };

template<unsigned Count = 4>
static void check_lod(ID3D11Device *device, ID3D11DeviceContext *context, IDXGISwapChain *swap, UINT base, LodCase mode = LodCase::Direct)
{
	const bool separate_uv = mode == LodCase::SeparateUV;
	const bool skin = mode == LodCase::Skin || separate_uv;
	const bool split = mode == LodCase::Split;
	const auto buffer = [&](const auto &values, UINT bind) {
		D3D11_BUFFER_DESC desc{sizeof(values), skin ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE, bind};
		D3D11_SUBRESOURCE_DATA data{values};
		ComPtr<ID3D11Buffer> result;
		require(device->CreateBuffer(&desc, &data, &result), "create LOD input");
		return result;
	};
	constexpr char source[] = "float4 main(float3 p:POSITION,float4 w:BLENDWEIGHT,uint4 b:BLENDINDICES):SV_Position"
		"{return float4(w.xy,b.xy);}";
	constexpr char skin_source[] = "cbuffer Pose:register(b7){float shift;};"
		"float4 main(float3 p:POSITION,float4 w:BLENDWEIGHT,uint4 b:BLENDINDICES):SV_Position"
		"{return float4(w.x+shift,w.y,b.x,p.x);}";
	ComPtr<ID3DBlob> code;
	require(D3DCompile(skin ? skin_source : source, skin ? sizeof(skin_source)-1 : sizeof(source)-1,
		nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &code, nullptr), "compile LOD shader");
	ComPtr<ID3D11VertexShader> shader;
	require(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader), "create LOD shader");
	D3D11_INPUT_ELEMENT_DESC elements[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, base},
		{"BLENDWEIGHT", 0, split ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT, base + 2},
		{"BLENDINDICES", 0, split ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32G32B32A32_UINT, split ? 1u : base + 2, split ? 0u : 16u}
	};
	if (separate_uv)
		elements[1].InputSlot = elements[2].InputSlot = 1;
	ComPtr<ID3D11InputLayout> layout;
	require(device->CreateInputLayout(elements, 3, code->GetBufferPointer(), code->GetBufferSize(), &layout), "create LOD layout");
	D3D11_SO_DECLARATION_ENTRY output{0, "SV_Position", 0, 0, 4, 0};
	ComPtr<ID3D11GeometryShader> capture;
	const UINT output_stride = 16;
	require(device->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(),
		&output, 1, &output_stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &capture), "capture LOD vertex output");
	context->GSSetShader(capture.Get(), nullptr, 0);
	const UINT bytes = (split ? 42 : 6) * output_stride;
	D3D11_BUFFER_DESC desc{bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT};
	ComPtr<ID3D11Buffer> stream, readback;
	require(device->CreateBuffer(&desc, nullptr, &stream), "create LOD output");
	desc = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
	require(device->CreateBuffer(&desc, nullptr, &readback), "create LOD readback");
	context->IASetInputLayout(layout.Get());
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(shader.Get(), nullptr, 0);
	if (skin) {
		struct {
			float positions[40][4];
			UINT uv[40];
			float weights[40][8];
			uint16_t indices[6];
		} mesh;
		std::ifstream file("Mods/streams.buf", std::ios::binary);
		if (!file.read(reinterpret_cast<char *>(&mesh), sizeof(mesh)))
			std::exit(1);
		const auto positions = buffer(mesh.positions, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		struct PackedUV {
			float uv;
			uint16_t indices[4];
			float weights[4];
		};
		const PackedUV original_uv[40]{{.75f, {2, 3}, {.625f}}};
		const auto uv = separate_uv ? buffer(original_uv, D3D11_BIND_VERTEX_BUFFER) : buffer(mesh.uv, D3D11_BIND_VERTEX_BUFFER);
		ComPtr<ID3D11InputLayout> draw_layout, history_layout, extended_layout, packed_layout;
		ComPtr<ID3D11VertexShader> draw_shader, history_shader, extended_shader, packed_shader;
		if (separate_uv) {
			D3D11_INPUT_ELEMENT_DESC inputs[4] = {
				{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0},
				{"TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 1},
				{"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 2}
			};
			const auto compile_draw = [&](const auto &source, UINT count, ComPtr<ID3D11VertexShader> &vs, ComPtr<ID3D11InputLayout> &input) {
				ComPtr<ID3DBlob> blob;
				require(D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0,
					&blob, nullptr), "compile indexed shader");
				require(device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &vs), "create indexed shader");
				require(device->CreateInputLayout(inputs, count, blob->GetBufferPointer(), blob->GetBufferSize(), &input), "create indexed layout");
			};
			compile_draw("float4 main(float4 p:POSITION,float uv:TEXCOORD):SV_Position{return float4(uv,0,0,p.x);}",
				2, draw_shader, draw_layout);
			compile_draw("float4 main(float4 p:POSITION,float uv:TEXCOORD,float3 old:NORMAL):SV_Position{return float4(uv,old.x,0,p.x);}",
				3, history_shader, history_layout);
			inputs[2] = {"TEXCOORD", 1, DXGI_FORMAT_R16G16_UINT, 1, D3D11_APPEND_ALIGNED_ELEMENT};
			compile_draw("float4 main(float4 p:POSITION,float uv:TEXCOORD,uint2 extra:TEXCOORD1):SV_Position{return float4(uv,extra.x,0,p.x);}",
				3, extended_shader, extended_layout);
			inputs[2] = {"TEXCOORD", 1, DXGI_FORMAT_R16G16B16A16_UINT, 1, 4};
			inputs[3] = {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, D3D11_APPEND_ALIGNED_ELEMENT};
			compile_draw("float4 main(float4 p:POSITION,float uv:TEXCOORD,uint4 b:TEXCOORD1,float4 w:TEXCOORD2):SV_Position"
				"{return float4(uv,w.x+b.y,0,p.x);}", 4, packed_shader, packed_layout);
		}
		const auto weights = buffer(mesh.weights, D3D11_BIND_VERTEX_BUFFER);
		const auto indices = buffer(mesh.indices, D3D11_BIND_INDEX_BUFFER);
		ID3D11Buffer *streams[]{positions.Get(), uv.Get(), weights.Get()};
		const UINT strides[]{16, separate_uv ? UINT(sizeof(PackedUV)) : 4u, 32}, offsets[3]{};
		ComPtr<ID3D11Buffer> skinned;
		desc = {sizeof(mesh.positions), D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER};
		require(device->CreateBuffer(&desc, nullptr, &skinned), "create skin buffer");
		const auto skin_mesh = [&] {
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
			context->VSSetShader(shader.Get(), nullptr, 0);
			context->IASetInputLayout(layout.Get());
			if (separate_uv) {
				context->IASetVertexBuffers(0, 1, streams, strides, offsets);
				context->IASetVertexBuffers(1, 1, streams + 2, strides + 2, offsets);
			} else {
				context->IASetVertexBuffers(0, 3, streams, strides, offsets);
			}
			context->SOSetTargets(1, skinned.GetAddressOf(), offsets);
			context->Draw(40, 0);
			context->SOSetTargets(0, nullptr, nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			context->IASetVertexBuffers(0, 1, skinned.GetAddressOf(), strides, offsets);
			if (separate_uv) {
				context->VSSetShader(draw_shader.Get(), nullptr, 0);
				context->IASetInputLayout(draw_layout.Get());
				context->IASetVertexBuffers(1, 1, streams + 1, strides + 1, offsets);
			}
			context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
		};
		const auto check_draw = [&](UINT count, float attribute, float position, const char *contract,
			std::optional<float> second = {}) {
			context->SOSetTargets(1, stream.GetAddressOf(), offsets);
			context->DrawIndexed(count, 0, 0);
			context->SOSetTargets(0, nullptr, nullptr);
			context->CopyResource(readback.Get(), stream.Get());
			D3D11_MAPPED_SUBRESOURCE mapped;
			require(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read skinned LOD");
			const auto *vertex = static_cast<const float *>(mapped.pData);
			expect(vertex[0] == attribute && vertex[3] == position && (!second || vertex[1] == *second), contract);
			context->Unmap(readback.Get(), 0);
		};
		skin_mesh();
		check_draw(6, .25f, .25f, separate_uv ? "indexed draw reads replacement skin and separate UVs" : "first draw reads replacement skin and weights");
		if (separate_uv) {
			context->VSSetShader(extended_shader.Get(), nullptr, 0);
			context->IASetInputLayout(extended_layout.Get());
			check_draw(6, .75f, .75f, "an appended UV outside the replacement stride keeps the original streams", 2.f);

			context->VSSetShader(packed_shader.Get(), nullptr, 0);
			context->IASetInputLayout(packed_layout.Get());
			check_draw(6, .25f, .25f, "packed indices and weights come from the replacement blend stream", 1.25f);
			check_draw(3, .75f, .75f, "a partial draw reads the original packed layout", 3.625f);

			context->IASetVertexBuffers(2, 1, streams, strides, offsets);
			skin_mesh();
			check_draw(6, .25f, .25f, "unused vb2 does not affect two-stream skinning");
			skin_mesh();
			const PackedUV other_uv[40]{{.5f}};
			const auto other = buffer(other_uv, D3D11_BIND_VERTEX_BUFFER);
			context->IASetVertexBuffers(1, 1, other.GetAddressOf(), strides + 1, offsets);
			context->VSSetShader(history_shader.Get(), nullptr, 0);
			context->IASetInputLayout(history_layout.Get());
			check_draw(6, .5f, .75f, "missing history keeps the original streams", -.5f);
			context->IASetVertexBuffers(1, 1, uv.GetAddressOf(), strides + 1, offsets);
			context->VSSetShader(draw_shader.Get(), nullptr, 0);
			context->IASetInputLayout(draw_layout.Get());
			check_draw(6, .25f, .25f, "a rejected history pass does not lock the UVs of a two-stream draw");
		}
		check_draw(3, .75f, .75f, "partial draw still reads the original vertex streams");
		if (separate_uv) {
			skin_mesh();
			context->VSSetShader(history_shader.Get(), nullptr, 0);
			context->IASetInputLayout(history_layout.Get());
			check_draw(6, .75f, .75f, "a history-only pass starts on the original pose", -.5f);
			ComPtr<ID3D11Buffer> previous = std::move(skinned);
			require(device->CreateBuffer(&desc, nullptr, &skinned), "create second skin output");
			require(swap->Present(0, 0), "advance skin frame");
			const float shift[4]{.25f};
			const auto pose = buffer(shift, D3D11_BIND_CONSTANT_BUFFER);
			context->VSSetConstantBuffers(7, 1, pose.GetAddressOf());
			skin_mesh();
			ID3D11Buffer *empty = nullptr;
			context->VSSetConstantBuffers(7, 1, &empty);

			context->VSSetShader(history_shader.Get(), nullptr, 0);
			context->IASetInputLayout(history_layout.Get());
			context->IASetVertexBuffers(2, 1, previous.GetAddressOf(), strides, offsets);
			check_draw(6, .25f, .5f, "vb2 reads the replacement from the previous pose", .25f);
			context->UpdateSubresource(previous.Get(), 0, nullptr, mesh.positions, 0, 0);
			check_draw(6, .75f, 1.f, "overwriting history keeps all original streams", -.5f);
			context->VSSetShader(draw_shader.Get(), nullptr, 0);
			context->IASetInputLayout(draw_layout.Get());
		}
		for (auto &position : mesh.positions)
			position[0] = .5f;
		context->UpdateSubresource(skinned.Get(), 0, nullptr, mesh.positions, 0, 0);
		check_draw(6, .75f, .5f, "a later write supersedes the skin output");
		context->UpdateSubresource(positions.Get(), 0, nullptr, mesh.positions, 0, 0);
		skin_mesh();
		check_draw(6, .75f, .75f, "a rewritten input cannot reuse its creation hash");
		return;
	}
	if (split) {
		std::ifstream file("Mods/streams.buf", std::ios::binary);
		const auto draw = [&](const auto &mesh, std::optional<float> expected = {}) {
			const auto positions = buffer(mesh.positions, D3D11_BIND_VERTEX_BUFFER);
			const auto uv = buffer(mesh.uv, D3D11_BIND_VERTEX_BUFFER);
			const auto weights = buffer(mesh.weights, D3D11_BIND_VERTEX_BUFFER);
			const auto indices = buffer(mesh.indices, D3D11_BIND_INDEX_BUFFER);
			ID3D11Buffer *streams[]{positions.Get(), uv.Get(), weights.Get()};
			const UINT strides[]{16, sizeof(mesh.uv[0]), 12}, offsets[3]{};
			context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
			context->IASetVertexBuffers(0, 3, streams, strides, offsets);
			context->SOSetTargets(1, stream.GetAddressOf(), offsets);
			context->DrawIndexed(42, 0, 0);
			context->SOSetTargets(0, nullptr, nullptr);
			if (!expected)
				return;
			context->CopyResource(readback.Get(), stream.Get());
			D3D11_MAPPED_SUBRESOURCE mapped;
			require(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read split LOD");
			expect(*static_cast<const float *>(mapped.pData) == *expected, "split LOD selects weights by geometry");
			context->Unmap(readback.Get(), 0);
		};
		draw(SplitLodInputs<3>(file), .75f);
		SplitLodInputs<2> far_mesh(file);
		auto unrelated = far_mesh;
		for (auto &uv : unrelated.uv)
			uv[0] = 1;
		draw(unrelated, .75f);
		// Vary two streams independently to fill the miss cache without exhausting snapshots.
		for (unsigned i = 0; i < 4096; ++i) {
			unrelated.uv[0][0] = float(2 + i / 64);
			unrelated.indices[0] = 4 + i % 8;
			unrelated.indices[1] = 12 + (i / 8) % 8;
			draw(unrelated);
		}
		draw(far_mesh, .25f);
		draw(far_mesh, .75f);
		return;
	}
	LodInputs<Count> mesh;
	const auto positions = buffer(mesh.positions, D3D11_BIND_VERTEX_BUFFER);
	const auto uv = buffer(mesh.uv, D3D11_BIND_VERTEX_BUFFER);
	const auto weights = buffer(mesh.weights, D3D11_BIND_VERTEX_BUFFER);
	const auto indices = buffer(mesh.indices, D3D11_BIND_INDEX_BUFFER);
	context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
	ID3D11Buffer *streams[]{positions.Get(), uv.Get(), weights.Get()};
	const UINT strides[]{12, 4, 32}, offsets[]{0, 0, 0};
	context->IASetVertexBuffers(base, 3, streams, strides, offsets);
	if constexpr (Count != 40)
		context->DrawIndexed(3, 0, 0);
	for (unsigned i = 0; i < (Count == 4 ? 4 : 3); ++i) {
		if (i == 3) {
			// The previous position buffer is still bound, but the layout reads another slot.
			elements[0].InputSlot = base + 3;
			ComPtr<ID3D11InputLayout> other;
			require(device->CreateInputLayout(elements, 3, code->GetBufferPointer(), code->GetBufferSize(), &other),
				"create alternate position layout");
			context->IASetVertexBuffers(base + 3, 1, streams, strides, offsets);
			context->IASetInputLayout(other.Get());
		}
		context->SOSetTargets(1, stream.GetAddressOf(), offsets);
		context->DrawIndexed(i == 2 ? 3 : 6, 0, 0);
		context->SOSetTargets(0, nullptr, nullptr);
		ComPtr<ID3D11Buffer> actual;
		context->IAGetVertexBuffers(base + 2, 1, &actual, nullptr, nullptr);
		expect(actual.Get() == weights.Get(), "LOD restores original weights");
		context->CopyResource(readback.Get(), stream.Get());
		D3D11_MAPPED_SUBRESOURCE mapped;
		require(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read LOD vertex output");
		const auto *vertex = static_cast<const float *>(mapped.pData);
		const auto weight = i == 1 ? .25f : .75f;
		expect(vertex[0] == weight && vertex[1] == 1 - weight && vertex[2] == 0 && vertex[3] == 1,
			i == 3 ? "LOD ignores slots missing from the input layout" : "LOD applies the translated palette only to the matching draw");
		context->Unmap(readback.Get(), 0);
	}
	context->IASetInputLayout(layout.Get());
	if constexpr (Count == 40)
		return;
	if constexpr (Count == 4) {
		if (base) {
			for (unsigned i = 0; i < 601; ++i)
				require(swap->Present(0, 0), "expire LOD history");
		} else {
			for (unsigned i = 0; i < 2048; ++i) {
				const UINT other[]{i, 12345};
				buffer(other, D3D11_BIND_VERTEX_BUFFER);
			}
		}
	}
	const auto compact = [&](const auto &values) {
		char data[(Count == 6 ? 4 : 3) * sizeof(values[0])]{};
		compact_lod(data, values);
		return buffer(data, D3D11_BIND_VERTEX_BUFFER);
	};
	const auto p = compact(mesh.positions), t = compact(mesh.uv), w = compact(mesh.weights);
	const uint16_t triangle[]{0, 1, 2};
	const auto ib = buffer(triangle, D3D11_BIND_INDEX_BUFFER);
	ID3D11Buffer *reduced[]{p.Get(), t.Get(), w.Get()};
	for (unsigned frame = 0; frame < 64; ++frame) {
		require(swap->Present(0, 0), "advance LOD frame");
		if (Count == 4 && !base && frame == 16) {
			// The first two trips had no source bytes. Upload identical data without rebinding.
			buffer(mesh.positions, D3D11_BIND_VERTEX_BUFFER);
			buffer(mesh.uv, D3D11_BIND_VERTEX_BUFFER);
			buffer(mesh.weights, D3D11_BIND_VERTEX_BUFFER);
			buffer(mesh.indices, D3D11_BIND_INDEX_BUFFER);
		}
		const bool use_compact = (frame / 2) % 2;
		context->IASetIndexBuffer(use_compact ? ib.Get() : indices.Get(), DXGI_FORMAT_R16_UINT, 0);
		context->IASetVertexBuffers(base, 3, use_compact ? reduced : streams, strides, offsets);
		context->SOSetTargets(1, stream.GetAddressOf(), offsets);
		context->DrawIndexed(use_compact ? 3 : 6, 0, 0);
		context->SOSetTargets(0, nullptr, nullptr);
	}
	context->CopyResource(readback.Get(), stream.Get());
	D3D11_MAPPED_SUBRESOURCE mapped;
	require(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read compact LOD");
	const auto *v = static_cast<const float *>(mapped.pData);
	expect(v[0] == .5f && v[1] == .5f && v[2] == 0 && v[3] == 1 && v[4] == .25f && v[8] == .25f,
		"compact LOD reorders translated weights by original vertex");
	context->Unmap(readback.Get(), 0);
}

int wmain(int argc, wchar_t **argv)
{
	if ((argc != 2 && argc != 3) || !SetCurrentDirectoryW(argv[1]))
		return 1;
	const HMODULE module = LoadLibraryW(L".\\d3d11.dll");
	if (!module)
		return 1;
	const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(GetProcAddress(module, "D3D11CreateDeviceAndSwapChain"));
	if (!create)
		return 1;

	D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<IDXGISwapChain> swap;
	DXGI_SWAP_CHAIN_DESC desc{};
	desc.OutputWindow = CreateWindowW(L"STATIC", L"LOD", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
	desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = desc.SampleDesc.Count = 1;
	desc.Windowed = TRUE;
	require(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
			&desc, &swap, &device, nullptr, &context), "create WARP device");

	ComPtr<ID3D11DeviceContext1> context1;
	require(context->QueryInterface(IID_PPV_ARGS(context1.GetAddressOf())), "query context1");
	check_resets(device.Get(), context.Get());
	check_constant_buffer_ranges(device.Get(), context1.Get());
	check_swap(device.Get(), context1.Get());
	if (argc == 3 && !wcscmp(argv[2], L"skin"))
		check_lod(device.Get(), context.Get(), swap.Get(), 0, LodCase::Skin);
	else if (argc == 3 && !wcscmp(argv[2], L"separate-uv"))
		check_lod(device.Get(), context.Get(), swap.Get(), 0, LodCase::SeparateUV);
	else if (argc == 3 && !wcscmp(argv[2], L"split"))
		check_lod(device.Get(), context.Get(), swap.Get(), 0, LodCase::Split);
	else if (argc == 3 && !wcscmp(argv[2], L"automatic"))
		check_lod<40>(device.Get(), context.Get(), swap.Get(), 0);
	else if (argc == 3 && !wcscmp(argv[2], L"padded"))
		check_lod<6>(device.Get(), context.Get(), swap.Get(), 0);
	else
		check_lod(device.Get(), context.Get(), swap.Get(), argc == 3 ? 3 : 0);
	swap.Reset();
	DestroyWindow(desc.OutputWindow);
	return failures ? 2 : 0;
}
