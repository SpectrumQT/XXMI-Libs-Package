#include "../../../DirectX11/dx12/RayMesh.h"
#include "../../../DirectX11/dx12/SkinMeshTracker.h"
#include "../../../DirectX11/dx12/DxilMetadata.h"
#include "query_bindings.h"
#include "hit_bindings.h"

#include <cassert>
#include <dxcapi.h>

using namespace Dx12Ray;

struct Dx12Ray::SceneStorage {};

static auto *producer = reinterpret_cast<ID3D12CommandQueue*>(1);
static auto *consumer = reinterpret_cast<ID3D12CommandQueue*>(2);

bool Dx12QueueAfter(ID3D12CommandQueue *queue, ID3D12CommandQueue *writer, UINT64 order)
{
	return queue == writer || (queue == consumer && writer == producer && order == 1);
}

int main()
{
	{
		SkinMeshTracker tracker;
		tracker.Reset(2);
		const SkinMesh mesh{100, 1, 200, 2, 3, 12, 4, 42};
		const SkinObservation write{2, 1024, 3, 36, 12, mesh};
		const SkinObservation fetch{2, 1024, 3, 36, 12, SkinTexcoord{300, 4, 12, 4, 17, 18}};
		const SkinObservation adjacent{2, 1060, 3, 4, 0, std::nullopt};
		const SkinObservation partial{2, 1056, 3, 4, 0, std::nullopt};
		const SkinObservation overwritten[] = {write, partial, fetch};
		tracker.Submit(overwritten, producer, 1, 1);
		assert(!tracker.Lookup(mesh, 1));
		const SkinObservation restored[] = {partial, write, adjacent, fetch};
		tracker.Submit(restored, producer, 1, 1);
		assert(tracker.Lookup(mesh, 1));

		auto stale = write;
		stale.generation = 1;
		std::vector<SkinObservation> overflow(SkinMeshTracker::limit + 1, stale);
		tracker.Submit(overflow, producer, 2, 1);
		assert(tracker.Lookup(mesh, 1));
		overflow.assign(overflow.size(), write);
		tracker.Submit(overflow, producer, 3, 1);
		assert(!tracker.Lookup(mesh, 1));

		auto indexed = fetch;
		auto &uv = std::get<SkinTexcoord>(indexed.binding);
		uv.index = {123, 0, 3, 1, 2};
		tracker.Submit({&write, 1}, producer, 4, 2);
		tracker.Submit({&indexed, 1}, consumer, 5, 2);
		assert(!tracker.Lookup(mesh, 2));
		tracker.Submit({&indexed, 1}, producer, 6, 2);
		assert(tracker.Lookup(mesh, 2)->index == uv.index);
		uv.index.hash = 456;
		tracker.Submit({&indexed, 1}, producer, 7, 2);
		const auto conflict = tracker.Lookup(mesh, 2);
		assert(conflict && !conflict->index.hash);
		tracker.Reset(3);
		tracker.Submit({&indexed, 1}, producer, 8, 2);
		assert(!tracker.Lookup(mesh, 2));
		auto next_write = write;
		next_write.generation = indexed.generation = 3;
		uv.primary_count = uv.index.count;
		tracker.Submit({&next_write, 1}, producer, 9, 3);
		tracker.Submit({&indexed, 1}, producer, 10, 3);
		uv.primary_count = uv.index.count = 6;
		tracker.Submit({&indexed, 1}, producer, 11, 3);
		const auto different_range = tracker.Lookup(mesh, 3);
		assert(different_range && different_range->SameView(uv) && !different_range->index.hash);
	}

	GeometryHistory layouts;
	using Change = GeometryHistory::Change;
	const Change earlier[] = {{{12, 65536}, {}, 4}, {{13, 131072}, {12, 65536}}};
	layouts.Submit(earlier, {producer, 1}, 1);
	const Change replay[] = {
		{{14, 196608}, {99, 65536}}, {{15, 262144}, {}, 0, 1},
		{{12, 65536}, {}, 2}, {{13, 131072}}, {{15, 262144}, {}, 0, 2}};
	auto captured = layouts.Submit(replay, {consumer, 2}, 1);
	assert(captured.at(1).size() == 2 && captured.at(1)[1].bottom.resource == 13 && captured.at(1)[1].count == 4);
	assert(captured.at(2).size() == 1 && captured.at(2)[0].count == 2);
	const Change sample[] = {{{15, 262144}, {}, 0, 1}};
	assert(layouts.Submit(sample, {producer, 3}, 1).at(1).empty());
	assert(layouts.Submit(sample, {consumer, 4}, 2).at(1).empty());

	Microsoft::WRL::ComPtr<IDxcUtils> utils;
	assert(SUCCEEDED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))));
	DxcBuffer shader{query_bindings, sizeof(query_bindings)};
	void *part;
	UINT size;
	assert(SUCCEEDED(utils->GetDxilContainerPart(&shader, DXC_PART_DXIL, &part, &size)));
	Dx12DxilResources resources;
	assert(Dx12ReadDxilResources({static_cast<const BYTE*>(part), size}, &resources, nullptr, true));
	assert(resources.queries && resources.queries->size() == 2);
	const auto &primary = resources.queries->front();
	const auto &dynamic = resources.queries->back();
	assert(primary.scene && !primary.scene->space && !primary.scene->reg);
	assert(primary.constant_flags == 1 && primary.mask == 255 && primary.Classify() == DxilRayQuery::Access::Distance);
	assert(!dynamic.scene && !dynamic.mask && dynamic.Classify() == DxilRayQuery::Access::CandidateHandling);

	DxcBuffer hit{hit_bindings, sizeof(hit_bindings)};
	assert(SUCCEEDED(utils->GetDxilContainerPart(&hit, DXC_PART_DXIL, &part, &size)));
	auto library = Dx12ReadRayLibrary({static_cast<const BYTE*>(part), size}, true);
	assert(library && library->primitive_reads.size() == 2);
	const std::vector<DxilRayLibrary::Read> alpha{
		{139, 3, 5, 1, 1}, {139, 3, 9, 1, 3}, {62, 0, 1, 1, 4}};
	for (const auto &[name, reads] : library->primitive_reads) {
		if (name.find("Alpha") != std::string::npos) {
			assert(reads == alpha);
			continue;
		}
		const std::vector<DxilRayLibrary::Read> selected{
			{139, 3, 4, 8, 1, 0, DxilRayLibrary::Selector{true, 0, 1, 0, 4, 0, 7}},
			{139, 3, 4, 8, 2, 0, DxilRayLibrary::Selector{false, 3, 12, 0, 4, 8, 7}},
			{66, 0, 0, 3, 4, 4}};
		assert(reads == selected);
	}

	Draw game{{1024, 400, 40}, {4096, 48, DXGI_FORMAT_R16_UINT}, 3, 6, 1};
	Geometry geometry = game.Key(10, 11).value();
	assert(geometry.vertices.address == 1064 && geometry.indices.address == 4102);
	Pose pose{{10, 1064}, 8192, 20, 40};
	Draw first{{8192, 800, 40}, {16384, 120, DXGI_FORMAT_R32_UINT}, 3, 6, -1};
	Draw second{first.vertices, {32768, 96, DXGI_FORMAT_R16_UINT}, 18, 9, 4};
	Surface draw{geometry, 1, {first, second}};
	Recording skin{1, {{1, Skin{pose, 3}}, {2, Write{10, 3}}}};
	Bottom build{{12, 65536}, 0, 1};
	Recording scene{1, {{1, build}, {2, Barrier{12}}, {3, Top{}}, {4, draw}}, {{geometry, 2}}};
	History history;
	auto live = [](Range) { return true; };
	history.Submit(skin, {producer, 1}, 1, 1);
	auto pending_skin = history;
	assert(pending_skin.Submit(scene, {consumer, 2}, 2, 1).at(0).candidates.size() == 1);
	assert(pending_skin.Submit(scene, {consumer, 3}, 3, 1).at(0).candidates.empty());
	{
		History rotating;
		auto storage = std::make_shared<SceneStorage>();
		auto submit = [&](UINT frame, Range vertices, bool overwrite) {
			auto input = geometry;
			input.vertices = vertices;
			auto output = pose;
			output.native = vertices;
			Surface surface{input, 1, {first, second}};
			surface.replacement = storage;
			Bottom bottom{{12, 65536}, 0, 1, true, {}, 1};
			Top top{{13, 73728}, {14, 81920}, 1, storage};
			Recording commands{1, {{1, Skin{output, 3}}, {2, Write{vertices.resource, 3}}, {3, surface},
				{4, bottom}, {5, Barrier{12}}, {6, top}, {7, Barrier{13}}}, {{input, 0}}};
			if (overwrite)
				commands.commands.push_back({8, Write{20}});
			rotating.Submit(commands, {consumer, frame * 2u}, frame, 1);
			auto scene = rotating.Resolve({consumer, frame * 2u + 1}, top.result.address, frame, {1}, live);
			assert(scene && scene->objects.size() == 1);
			return scene->objects.front().alternate_positions;
		};
		const Range other{20, 4000};
		assert(submit(1, geometry.vertices, false) == Range{});
		assert(submit(2, other, false) == geometry.vertices);
		assert(submit(3, geometry.vertices, true) == Range{});
	}
	{
		History hidden;
		auto storage = std::make_shared<SceneStorage>();
		Top top{{13, 73728}, {14, 81920}, 1, storage};
		Bottom bottom{{12, 65536}, 0, 1, true, {}, 1};
		Surface skip{geometry, 1, {}, false, true};
		Recording commands{1, {{1, bottom}, {2, Barrier{12}}, {3, top}, {4, Barrier{13}}}, {{geometry, 0}}};
		hidden.Submit(commands, {consumer, 1}, 1, 1);
		hidden.Submit({1, {{1, skip}}}, {consumer, 2}, 1, 1);
		auto resolved = hidden.Resolve({consumer, 3}, top.result.address, 1, {1}, live);
		assert(resolved && resolved->objects.empty() && resolved->hidden_bottoms == std::vector{bottom.result});

		Recording reuse{1, {{1, top}, {2, Barrier{13}}}};
		hidden.Submit(reuse, {consumer, 4}, 4, 1);
		resolved = hidden.Resolve({consumer, 5}, top.result.address, 4, {1}, live);
		assert(resolved && resolved->hidden_bottoms == std::vector{bottom.result});
		Surface native{geometry, 1, {}, true};
		for (Command change : std::vector<Command>{native, Write{10}, Write{11}, Write{12}, Invalidate{}}) {
			auto revoked = hidden;
			revoked.Submit({1, {{1, change}}}, {consumer, 6}, 4, 1);
			assert(!revoked.Resolve({consumer, 7}, top.result.address, 4, {1}, live));
		}
		assert(!hidden.Resolve({consumer, 6, 0, 2}, top.result.address, 4, {1, {{1, Write{12}}}}, live));
		assert(!hidden.Resolve({consumer, 7}, top.result.address, 4, {1}, [](Range r) { return r.resource != 12; }));
		assert(!hidden.Resolve({consumer, 8}, top.result.address, 4, {1}, live));

		auto early = commands;
		early.commands.insert(early.commands.begin(), {0, skip});
		auto unchanged = [&](const Recording &input) {
			History unmatched;
			unmatched.Submit(input, {consumer, 1}, 1, 1);
			return !unmatched.Resolve({consumer, 2}, top.result.address, 1, {1}, live);
		};
		auto stream = early;
		stream.triangles[0].geometry.vertices.resource = 20;
		assert(unchanged(stream));
		stream.triangles[0].geometry = geometry;
		stream.triangles[0].geometry.vertices.address += 40;
		assert(unchanged(stream));
		auto partial = early;
		std::get<Bottom>(partial.commands[1].command).geometry_count = 2;
		assert(unchanged(partial));
		auto second = geometry;
		second.indices.address += 12;
		partial.triangles.push_back({second, 1});
		std::get<Bottom>(partial.commands[1].command).triangle_count = 2;
		assert(unchanged(partial));
		auto missing_barrier = early;
		missing_barrier.commands.erase(missing_barrier.commands.begin() + 2);
		assert(unchanged(missing_barrier));
		auto conflict = early;
		conflict.commands.insert(conflict.commands.begin(), {0, native});
		assert(unchanged(conflict));
		conflict.commands.insert(conflict.commands.begin() + 1, {0, Write{10}});
		History rewritten;
		rewritten.Submit(conflict, {consumer, 1}, 1, 1);
		assert(rewritten.Resolve({consumer, 2}, top.result.address, 1, {1}, live));

		History auxiliary;
		auxiliary.Submit(skin, {consumer, 1}, 1, 1);
		auxiliary.Submit({1, {{1, Surface{geometry, 1, {}, true, false, true}}, {2, Write{11}}}}, {consumer, 2}, 1, 1);
		auxiliary.Submit(early, {consumer, 3}, 1, 1);
		resolved = auxiliary.Resolve({consumer, 4}, top.result.address, 1, {1}, live);
		assert(resolved && resolved->hidden_bottoms == std::vector{bottom.result});

		History late;
		late.Submit(commands, {consumer, 1}, 1, 1);
		late.Submit({1, {{1, native}, {2, Surface{second, 2, {}, false, true}}}}, {consumer, 2}, 1, 1);
		assert(!late.Resolve({consumer, 3}, top.result.address, 1, {1}, live));
		late.Submit({1, {{1, skip}}}, {consumer, 4}, 1, 1);
		assert(!late.Resolve({consumer, 5}, top.result.address, 1, {1}, live));

		History unordered;
		unordered.Submit(commands, {consumer, 1}, 1, 1);
		unordered.Submit({1, {{1, skip}}}, {producer, 2}, 1, 1);
		assert(!unordered.Resolve({consumer, 3}, top.result.address, 1, {1}, live));
		History complete;
		partial.commands.push_back({5, Surface{second, 2, {}, false, true}});
		complete.Submit(partial, {consumer, 1}, 1, 1);
		resolved = complete.Resolve({consumer, 2}, top.result.address, 1, {1}, live);
		assert(resolved && resolved->hidden_bottoms == std::vector{bottom.result});
		reuse.generation = 2;
		complete.Submit(reuse, {consumer, 3}, 2, 2);
		assert(!complete.Resolve({consumer, 4}, top.result.address, 2, {2}, live));
		History rebuilt;
		rebuilt.Submit(early, {consumer, 1}, 1, 1);
		assert(rebuilt.Resolve({consumer, 2}, top.result.address, 1, {1}, live));
		rebuilt.Submit(commands, {consumer, 3}, 2, 1);
		assert(!rebuilt.Resolve({consumer, 4}, top.result.address, 2, {1}, live));
	}
	auto initial = history.Submit(scene, {consumer, 2}, 1, 1);
	auto &candidate = initial.at(0).candidates.at(0);
	const std::vector<IndexRun> runs{{16396, 4, 6, 0, -1}, {32804, 2, 9, 2, 4}};
	assert(candidate.slot == 2 && candidate.match->selected.value().runs == runs);
	auto selected = candidate.match->selected.value();
	{
		RasterHistory raster;
		auto rotated = geometry;
		rotated.vertices = {20, 4000};
		const BufferSpan rest{{30, 6000}, 240}, ib{geometry.indices, geometry.IndexBytes()};
		const Location pass{consumer, 2, 1, 3};
		assert(raster.Begin(10, 1, 1));
		raster.Insert({geometry, rest, ib, 0, 20, 0, {producer, 1, 0, 5}, {}, {}, 9});
		assert(raster.Begin(11, 1, 2));
		assert(raster.Resolve(pass, geometry, rotated.vertices).current);
		assert(raster.Resolve(pass, geometry, rotated.vertices, 10).current);
		raster.Insert({rotated, rest, ib, 0, 20, 0, {consumer, 2, 1, 2}});
		assert(!raster.Resolve({consumer, 2, 1, 1}, rotated, geometry.vertices).current);
		auto pair = raster.Resolve(pass, rotated, geometry.vertices);
		assert(pair.current && pair.previous && pair.previous->build.order == 1);
		assert(!raster.Resolve(pass, rotated, {20, 1064}).previous);
		raster.Apply({20});
		assert(!raster.Resolve(pass, geometry, rotated.vertices).current);
		raster.Insert({rotated, rest, ib, 0, 20, 0, {consumer, 2, 1, 2}});
		raster.Apply({10});
		pair = raster.Resolve(pass, rotated, geometry.vertices);
		assert(pair.current && !pair.previous);
		raster.Apply({20});
		assert(!raster.Resolve(pass, rotated, geometry.vertices).current);
		assert(raster.Begin(12, 1, 3));
		raster.Insert({geometry, rest, ib, 0, 20, 0, {consumer, 3, 0, 2}});
		assert(!raster.Resolve({consumer, 3, 1}, geometry, rotated.vertices).previous);
		raster.Apply({11});
		assert(!raster.Resolve({consumer, 3, 1}, geometry, {}).current);
	}
	{
		RasterHistory raster;
		auto a = geometry, b = geometry;
		a.stride = b.stride = 12;
		b.vertices = {20, 4000};
		b.indices.address += a.IndexBytes();
		const BufferSpan rest{{a.indices.resource, 6000}, 240}, ib{a.indices, a.IndexBytes() + b.IndexBytes()};
		assert(raster.Begin(10, 1, 1));
		raster.Insert({a, rest, ib, 0, 8, 0, {producer, 1, 0, 1}});
		raster.Insert({b, rest, ib, 8, 12, 1, {producer, 1, 0, 1}});
		std::swap(a.vertices, b.vertices);
		assert(raster.Begin(11, 1, 2));
		raster.Apply({a.vertices.resource, 1, a.vertices.address, 8 * 12});
		raster.Apply({b.vertices.resource, 2, b.vertices.address + 8 * 12, 12 * 12});
		const Location draw{consumer, 2, 1, 3};
		raster.Insert({a, rest, ib, 0, 8, 0, {consumer, 2, 0, 2}});
		raster.Insert({b, rest, ib, 8, 12, 1, {consumer, 2, 0, 2}});
		raster.Apply({a.indices.resource, 0, ib.start.address + ib.bytes, 48});
		raster.Apply({a.indices.resource, 0, rest.start.address - 48, 48});
		assert(raster.Resolve(draw, a, b.vertices).previous);
		assert(raster.Resolve(draw, b, a.vertices).previous);
		raster.Apply({a.vertices.resource, 1, a.vertices.address + 8 * 12, 12});
		assert(raster.Resolve(draw, a, b.vertices).current);
		assert(!raster.Resolve(draw, b, a.vertices).previous);
		raster.Apply({a.vertices.resource, 1, a.vertices.address + 7 * 12, 2 * 12});
		assert(!raster.Resolve(draw, a, b.vertices).current);
		assert(raster.Resolve(draw, b, {}).current);
		raster.Apply({a.indices.resource, 0, a.indices.address - 3, 4});
		assert(!raster.Resolve(draw, b, {}).current);
	}
	{
		RasterHistory raster;
		auto next = geometry;
		next.vertices = {20, 4000};
		const BufferSpan source{{30, 6000}, 240}, ib{geometry.indices, geometry.IndexBytes()};
		assert(raster.Begin(10, 1, 1));
		raster.Insert({geometry, source, ib, 0, 20, 0, {producer, 1, 0, 1}, {}, {}, 10});
		raster.Advance(11, 1);
		assert(raster.Begin(12, 1, 2));
		const Location draw{consumer, 2, 1};
		assert(!raster.Resolve(draw, geometry, next.vertices).current);
		raster.Insert({next, source, ib, 0, 20, 0, {consumer, 2, 0, 1}, {}, {}, 12});
		assert(raster.Resolve(draw, next, geometry.vertices).previous);
		raster.Apply({geometry.vertices.resource});
		auto pair = raster.Resolve(draw, next, geometry.vertices);
		assert(pair.current && !pair.previous);
		pair.current->last_bound = 12;
		for (UINT frame = 13; frame <= 16; ++frame) {
			assert(raster.Begin(frame, 1, frame));
			auto current_only = raster.Resolve({consumer, frame}, next, {});
			assert(bool(current_only.current) == (frame == 13));
			auto retained = raster.Resolve({consumer, frame}, next, geometry.vertices);
			assert(retained.current && !retained.previous);
			retained.current->last_bound = frame;
		}
		raster.Apply({source.start.resource});
		assert(!raster.Resolve({consumer, 16}, next, geometry.vertices).current);
	}
	UINT wide[] = {0, 0, 0, 1, 2, 3, 2, 3, 4};
	UINT16 narrow[27] = {};
	narrow[18] = 15;
	narrow[26] = 2;
	std::span<const BYTE> a{reinterpret_cast<const BYTE*>(wide), sizeof(wide)};
	std::span<const BYTE> b{reinterpret_cast<const BYTE*>(narrow), sizeof(narrow)};
	IndexKey key_a{1, 3, 12, 4, 6, pose.count, -1};
	IndexKey key_b{2, 4, 36, 2, 9, pose.count, 4};
	selected.runs[0].packed = IndexBlock::Create(key_a, a).value();
	selected.runs[1].packed = IndexBlock::Create(key_b, b).value();
	UINT packed[15];
	assert(selected.CopyIndices(pose.count, packed));
	assert(packed[0] == 0 && packed[5] == 3 && packed[6] == 19 && packed[7] == 4 && packed[14] == 6);
	wide[3] = 0;
	assert(!IndexBlock::Create(key_a, a));
	wide[3] = 1;
	narrow[18] = 16;
	auto outside = IndexBlock::Create(key_b, b);
	assert(!outside && outside.error().reason == IndexError::VertexRange && outside.error().vertex == 20);
	narrow[18] = 15;
	assert(!IndexBlock::Create(key_b, b.first(sizeof(narrow) - 1)));
	auto changed = selected;
	++key_b.version;
	changed.runs[1].packed = IndexBlock::Create(key_b, b).value();
	assert(changed != selected);
	auto stale = first;
	stale.skin = 1;
	assert(!selected.Add(pose, stale));

	Recording consume{1, {{1, Top{}}}};
	for (Command overwrite : {Command{Write{10}}, Command{Write{11}}, Command{Write{12}}, Command{Invalidate{}}}) {
		auto copy = history;
		copy.Submit({1, {{1, overwrite}}}, {consumer, 3}, 1, 1);
		assert(copy.Submit(consume, {consumer, 4}, 1, 1).at(0).candidates.empty());
	}
	auto unordered = history;
	unordered.Submit(skin, {producer, 3}, 1, 1);
	assert(unordered.Submit(scene, {consumer, 4}, 1, 1).at(0).candidates.empty());
	assert(history.Submit(scene, {consumer, 5}, 1, 2).empty());
	consume.generation = 2;
	assert(history.Submit(consume, {consumer, 6}, 1, 2).at(0).candidates.empty());

	History split;
	split.Submit(skin, {producer, 1}, 1, 1);
	split.Submit({1, {{1, build}}, scene.triangles}, {producer, 1, 1}, 1, 1);
	split.Submit({1, {{1, Barrier{12}}}}, {consumer, 3}, 1, 1);
	assert(split.Submit({1, {{1, Top{}}}}, {producer, 4}, 1, 1).at(0).candidates.empty());
}
