#include "DirectX11/ShaderRecords.h"
#include "DirectX11/ShaderCache.h"
#include <algorithm>
#include <chrono>
#include <thread>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ShaderFingerprint;
namespace fs = std::filesystem;

static bool measure;

static Features analyze(const fs::path &path, Stage stage, std::string_view entry)
{
	std::ifstream file(path, std::ios::binary | std::ios::ate);
	const std::streamoff size = file.tellg();
	if (size <= 0 || size % 4 != 0)
		throw std::runtime_error(path.string());
	std::vector<uint32_t> words(size_t(size) / 4);
	file.seekg(0);
	if (!file.read(reinterpret_cast<char *>(words.data()), size))
		throw std::runtime_error("read failed");
	const std::span bytes(reinterpret_cast<const uint8_t *>(words.data()), size_t(size));
	bool spirv = path.extension() == ".spirv";
	auto result = spirv ? AnalyzeSpirv(words, stage, entry) : AnalyzeD3D(bytes);
	if (path.filename() == "day.dxbc" || path.filename() == "discard.dxbc")
		ShaderRecords::Observe(17, bytes.data(), bytes.size());
	if (!result || result->stage != stage)
		throw std::runtime_error("unreadable shader or incorrect stage: " + path.string());
	const auto token = Token(*result);
	const auto ref = ParseToken(token);
	const auto target = Summarize(*result);
	const Record captured{1, 0, spirv ? std::string(entry) : "", *result};
	if (Decode(Encode(captured)) != captured)
		throw std::runtime_error("lost features during replay: " + path.string());
	if (!ref || !target || !Compare(*target, {&*ref, 1}, Mode::Strict).accepted() ||
		ParseToken(token.substr(0, token.size() - 2)) || ParseToken(token + "00000000") ||
		ParseToken("sfp2-" + token.substr(5)))
		throw std::runtime_error("invalid token round trip: " + path.string());
	if (measure) {
		using clock = std::chrono::steady_clock;
		const auto start = clock::now();
		for (unsigned i = 0; i < 100; ++i) {
			auto extracted = spirv ? AnalyzeSpirv(words, stage, entry) : AnalyzeD3D(bytes);
			if (!extracted || !Summarize(*extracted))
				throw std::runtime_error("inconsistent extraction");
		}
		const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start);
		std::cout << path.filename().string() << '\t' << elapsed.count() / 100 << '\t' << token << '\t'
			<< Encode(captured) << '\n';
	}
	if (spirv ? AnalyzeSpirv(std::span(words).first(words.size() - 1), stage, entry) :
			AnalyzeD3D(bytes.first(bytes.size() - 1)))
		throw std::runtime_error("accepted truncated shader: " + path.string());
	return std::move(*result);
}

static Fingerprint fingerprint(const Features &features)
{
	return ParseToken(Token(features)).value();
}

int wmain(int argc, wchar_t **argv) try
{
	measure = argc == 3 && std::wstring_view(argv[2]) == L"--measure";
	if (!measure && argc != 2)
		throw std::runtime_error("expected the fingerprint_cases.py output directory");
	fs::path root = argv[1];
	std::string incompatible;
	auto observe = [&](const char *name) {
		std::ifstream file(root / name, std::ios::binary);
		std::vector<uint8_t> code(std::istreambuf_iterator<char>(file), {});
		ShaderRecords::Observe(18, code.data(), code.size());
	};
	const auto budget = ShaderCache::memory_budget.exchange(0);
	observe("day.dxbc");
	ShaderCache::memory_budget = budget;
	observe("stripped.dxbc");
	if (!ShaderRecords::IsAmbiguous(18) || ShaderRecords::Find(18, "ps"))
		incompatible += " dropped original";
	for (const std::string suffix : {".dxbc", ".dxil", ".spirv"}) {
		auto distinguish = [&](std::string name, Stage stage, const char *entry) {
			const auto a = analyze(root / (name + "-0" + suffix), stage, entry);
			const auto b = analyze(root / (name + "-1" + suffix), stage, entry);
			const auto left = fingerprint(a), right = fingerprint(b);
			const auto target_a = Summarize(a).value(), target_b = Summarize(b).value();
			for (auto mode : {Mode::Strict, Mode::Family})
				if (Compare(target_a, {&right, 1}, mode).accepted() || Compare(target_b, {&left, 1}, mode).accepted())
					incompatible += " " + name + suffix + (mode == Mode::Strict ? " (Strict)" : " (Family)");
		};
		distinguish("row", Stage::Compute, "rowCS");
		for (std::string name : {"gather", "slice", "lod", "offset", "offsetOrder", "reads"})
			distinguish(name, Stage::Pixel, (name + "PS").c_str());
		if (suffix == ".dxbc") {
			distinguish("long", Stage::Pixel, "longPS");
			distinguish("precision", Stage::Pixel, "precisionPS");
		}
		if (suffix == ".dxil")
			distinguish("cubeOffset", Stage::Pixel, "cubeOffsetPS");
		if (suffix == ".spirv") {
			const auto sync = analyze(root / "sync.spirv", Stage::Compute, "main");
			for (uint32_t width : {8u, 16u}) {
				// BuiltIn WorkgroupSize (width, 1, 1) takes precedence over LocalSize (8, 1, 1).
				const uint32_t compute[] = {
					0x07230203, 0x10000, 0, 12, 0,
					0x20011, 1, 0x3000e, 0, 1, 0x5000f, 5, 1, 0x6e69616d, 0,
					0x60010, 1, 17, 8, 1, 1, 0x40047, 2, 11, 25,
					0x20013, 3, 0x30021, 4, 3, 0x40015, 5, 32, 0, 0x40017, 6, 5, 3,
					0x4002b, 5, 7, width, 0x4002b, 5, 8, 1, 0x4002b, 5, 9, 2, 0x4002b, 5, 10, 264,
					0x6002c, 6, 2, 7, 8, 8, 0x50036, 3, 1, 0, 4, 0x200f8, 11,
					0x400e0, 9, 9, 10, 0x100fd, 0x10038,
				};
				auto shader = AnalyzeSpirv(compute, Stage::Compute, "main");
				if (!shader || (shader->execution == sync.execution) != (width == 8))
					throw std::runtime_error("wrong SPIR-V WorkgroupSize");
			}
		} else {
			auto dispatch = analyze(root / ("dispatch" + suffix), Stage::Compute, "dispatchCS");
			// A valid dispatch.dxbc token from before the required texture access block.
			const std::string old = "sfp1-050010000600000026acb6192d3f5dfa3701e912e3e1f48e8000000020040000"
				"0000000020000000010000001f000400a4000000150000003e000000fdd91655";
			const std::string members[] = {Token(dispatch), old};
			const auto mixed = FamilyToken(members);
			if (ParseToken(old) || ParseSelector({&mixed, 1}, "family", {}, {}, {}, {}, 17))
				incompatible += " obsolete v1 reference";
		}
		for (auto [stage, name, entry] : {std::tuple{Stage::Compute, "cs", "stageCS"},
				{Stage::Geometry, "gs", "stageGS"}, {Stage::Hull, "hs", "stageHS"}, {Stage::Domain, "ds", "stageDS"}}) {
			auto source = analyze(root / (name + suffix), stage, entry);
			auto variant = analyze(root / (name + ("-variant" + suffix)), stage, entry);
			if (stage == Stage::Compute && suffix == ".dxil") {
				auto large = source;
				large.operations.resize(MaxComputeInstructions, source.operations.back());
				if (!ParseToken(Token(large)))
					throw std::runtime_error("large compute token failed to round trip");
				large.operations.push_back(0);
				if (Summarize(large))
					throw std::runtime_error("oversized compute shader was accepted");
			}
			auto token = Token(source);
			auto selector = ParseSelector({&token, 1}, "family", {}, stage == Stage::Compute ? "storage=1" : "", {}, {}, {});
			if (!selector || !selector->matches({1, 1, "", source}, fingerprint(source)) ||
					selector->matches({2, 2, "", variant}, fingerprint(variant)))
				incompatible += " stage execution mismatch " + (name + suffix);
		}
		for (const auto &[name, entry] : {std::pair{"quad", "quadVS"}, {"plain", "plainPS"},
				{"plain-vertex", "plainVS"}, {"cut", "cutPS"}, {"split", "splitPS"},
				{"weightedLoads", "weightedLoadsPS"}, {"product", "productPS"}}) {
			const auto stage = std::string_view(entry).ends_with("VS") ? Stage::Vertex : Stage::Pixel;
			const auto ref = fingerprint(analyze(root / (name + suffix), stage, entry));
			for (const std::string other : {".dxbc", ".dxil", ".spirv"}) {
				auto target = analyze(root / (name + other), stage, entry);
				Selector rule;
				rule.references.push_back(ref);
				if (Rules({rule}).match({1, 0, "", target}, fingerprint(target)) != std::vector<size_t>{0})
					incompatible += " missing " + std::string(name) + suffix + other;
				for (const auto &changed : {"quad-default", "cut-uv", "cut-color"}) {
					if (!std::string_view(changed).starts_with(name))
						continue;
					auto negative = fingerprint(analyze(root / (changed + other), stage, entry));
					if (Compare(negative, {&ref, 1}, Mode::Family).accepted())
						incompatible += " false match " + std::string(changed) + suffix + other;
				}
				if (std::string_view(name) == "plain-vertex")
					continue;
				auto variant = analyze(root / (std::string(name) + "-variant" + other), stage, entry);
				if (std::string_view(name) == "split") {
					const auto changed = analyze(root / ("interleaved" + other), Stage::Pixel, entry);
					const auto candidate = Summarize(changed).value();
					if (Compare(candidate, {&ref, 1}, Mode::Strict).accepted() ||
							!Rules({rule}).match({1, 0, "", changed}, candidate).empty())
						incompatible += " interleaved texture channels " + suffix + other;
					const auto mixed = fingerprint(analyze(root / ("filtered" + other), Stage::Pixel, "layersPS"));
					if (Compare(mixed, {&ref, 1}, Mode::Family).accepted())
						incompatible += " different texture contributions " + suffix + other;
					auto selected = SelectBindings(ref, suffix == ".spirv" ? "t0" : "t1");
					auto mapped = selected ? MapBindings(*selected, variant) : std::nullopt;
					if (!mapped || mapped->front().physical != (other == ".spirv" ? 1u : 4u))
						incompatible += " output role " + suffix + other;
					auto single = ref;
					single.bindings.resize(1);
					auto unique = SelectBindings(single, suffix == ".spirv" ? "t0" : "t1");
					auto expanded = unique ? MapBindings(*unique, variant) : std::nullopt;
					if (!expanded || expanded->front().physical != (other == ".spirv" ? 1u : 4u))
						incompatible += " new competing slot " + suffix + other;
					variant.uses.front().outputs = 0;
					if (selected && MapBindings(*selected, variant))
						incompatible += " ambiguous output role " + suffix + other;
				} else {
					const auto changed = fingerprint(variant);
					if (Compare(changed, {&ref, 1}, Mode::Strict).accepted() || Compare(changed, {&ref, 1}, Mode::Family).accepted())
						incompatible += " false match " + std::string(name) + suffix + other;
				}
			}
		}
		const auto load = analyze(root / ("load" + suffix), Stage::Pixel, "loadPS");
		const auto integer = analyze(root / ("uint-load" + suffix), Stage::Pixel, "loadPS");
		const auto flat = analyze(root / ("flat" + suffix), Stage::Pixel, "loadPS");
		const auto reference = fingerprint(load);
		if (load.resources == integer.resources)
			incompatible += " texture type" + suffix;
		if (load.inputs == flat.inputs || Compare(fingerprint(flat), {&reference, 1}, Mode::Family).accepted())
			incompatible += " interpolation" + suffix;
		const auto prop = fingerprint(analyze(root / ("prop" + suffix), Stage::Vertex, "propVS"));
		const auto original = analyze(root / ("music" + suffix), Stage::Pixel, "musicPS");
		const auto music = fingerprint(original);
		if (suffix == ".dxbc") {
			auto swapped = original;
			auto second = original.resources.front();
			second.slot = 1;
			second.bytes += 256;
			swapped.resources.insert(swapped.resources.begin() + 1, second);
			auto before = fingerprint(swapped);
			std::swap(swapped.resources[0].bytes, swapped.resources[1].bytes);
			if (!Compare(fingerprint(swapped), {&before, 1}, Mode::Strict).accepted())
				incompatible += " reordered constant buffers";
			swapped.resources[0].bytes += 16;
			if (Compare(fingerprint(swapped), {&before, 1}, Mode::Family).accepted())
				incompatible += " changed constant buffer size";
		}
		const auto layers = fingerprint(analyze(root / ("layers" + suffix), Stage::Pixel, "layersPS"));
		const auto filtered = fingerprint(analyze(root / ("filtered" + suffix), Stage::Pixel, "layersPS"));
		auto roles = SelectBindings(layers, suffix == ".spirv" ? "t0 t1" : "t1 t4");
		if (!roles || SelectBindings(filtered, suffix == ".spirv" ? "t0" : "t1"))
			throw std::runtime_error("indistinguishable texture reads: " + suffix);
		auto check_resource = [&](const char *first, const char *second, const char *entry) {
			auto a = analyze(root / (first + suffix), Stage::Pixel, entry);
			auto b = analyze(root / (second + suffix), Stage::Pixel, entry);
			const auto ref = fingerprint(a);
			if (a.resources == b.resources || Compare(fingerprint(b), {&ref, 1}, Mode::Family).accepted())
				incompatible += " " + std::string(second) + suffix;
		};
		auto comparison = analyze(root / ("comparison" + suffix), Stage::Pixel, "musicPS");
		if (comparison.resources == original.resources)
			incompatible += " comparison sampler" + suffix;
		const auto tint = fingerprint(analyze(root / ("tint-0.5" + suffix), Stage::Pixel, "tintPS"));
		const auto brighter = fingerprint(analyze(root / ("tint-0.75" + suffix), Stage::Pixel, "tintPS"));
		if (!Compare(brighter, {&tint, 1}, Mode::Family).accepted() || Compare(brighter, {&tint, 1}, Mode::Strict).accepted())
			incompatible += " native tint " + suffix;
		const auto blur = fingerprint(analyze(root / ("blur-xy" + suffix), Stage::Pixel, "blurPS"));
		const auto other_axis = fingerprint(analyze(root / ("blur-yx" + suffix), Stage::Pixel, "blurPS"));
		if (Compare(blur, {&other_axis, 1}, Mode::Family).accepted())
			incompatible += " sample coordinates " + suffix;
		{
			const auto atlas = fingerprint(analyze(root / ("atlas-4" + suffix), Stage::Pixel, "atlasPS"));
			const auto other = fingerprint(analyze(root / ("atlas-6" + suffix), Stage::Pixel, "atlasPS"));
			if (Compare(other, {&atlas, 1}, Mode::Strict).accepted() || Compare(other, {&atlas, 1}, Mode::Family).accepted())
				incompatible += " changed atlas coordinates";
			const auto opacity = fingerprint(analyze(root / ("atlas-opacity" + suffix), Stage::Pixel, "atlasPS"));
			if (Compare(opacity, {&atlas, 1}, Mode::Family).accepted())
				incompatible += " changed opacity source";
		}
		if (suffix != ".spirv") {
			const auto clip = fingerprint(analyze(root / ("clipDistance" + suffix), Stage::Pixel, "clipDistancePS"));
			const auto swapped = fingerprint(analyze(root / ("clipDistance-variant" + suffix), Stage::Pixel, "clipDistancePS"));
			if (Compare(swapped, {&clip, 1}, Mode::Strict).accepted() || Compare(swapped, {&clip, 1}, Mode::Family).accepted())
				incompatible += " clip distance input " + suffix;
			const auto clipped = fingerprint(analyze(root / ("split-alpha" + suffix), Stage::Pixel, "splitPS"));
			if (!SelectBindings(clipped, "t1 t4"))
				incompatible += " clipped roles " + suffix;
			if (suffix == ".dxbc") {
				const auto packed = fingerprint(analyze(root / "packed.dxbc", Stage::Pixel, "packedPS"));
				auto target = fingerprint(analyze(root / "packed.dxil", Stage::Pixel, "packedPS"));
				if (Compare(target, {&packed, 1}, Mode::Strict).decision != Decision::Common)
					incompatible += " packed input or nonzero color target";
			}
			analyze(root / ("triangle" + suffix), Stage::Vertex, "triangleVS");
			analyze(root / ("shifted" + suffix), Stage::Pixel, "musicPS");
			const auto red = fingerprint(analyze(root / ("channel-r" + suffix), Stage::Pixel, "channelPS"));
			const auto green = fingerprint(analyze(root / ("channel-g" + suffix), Stage::Pixel, "channelPS"));
			if (Compare(green, {&red, 1}, Mode::Family).accepted())
				incompatible += " sampled channel" + suffix;
			if (suffix == ".dxil") {
				const auto dimensions = analyze(root / "dimensions.dxil", Stage::Compute, "dimensionsCS");
				for (auto name : {"mixed.dxil", "mixed66.dxil"}) {
					const auto mixed = analyze(root / name, Stage::Compute, "mixedCS");
					if (mixed.uses.size() != 1 || mixed.uses.front().slot != 0 || mixed.uses.front().reads != (1u << 16))
						incompatible += " SRV reads with UAV load " + std::string(name);
				}
				if (!SelectBindings(fingerprint(dimensions), "t1 t4"))
					incompatible += " texture roles after UAV GetDimensions";
				const auto lookup = analyze(root / "lookup.dxil", Stage::Pixel, "lookupPS");
				if (!std::ranges::any_of(lookup.operations, [](auto op) { return (op & 0xffff) == 256; }))
					incompatible += " untyped table addition";
				const auto raw = analyze(root / "raw.dxil", Stage::Vertex, "fetchVS");
				if (std::ranges::count(raw.resources, Kind::Raw, &Resource::kind) != 1)
					throw std::runtime_error("missing raw vertex stream");
			}
			check_resource("msaa2", "msaa4", "msaaPS");
			if (suffix == ".dxil")
				for (auto name : {"counter", "ordered", "coherent"})
					check_resource("storage", name, "storagePS");
		} else {
			check_resource("ssbo-runtime", "ssbo-offset", "main");
			check_resource("ssbo-runtime", "ssbo-one", "main");
			check_resource("ssbo-one", "ssbo-four", "main");
			check_resource("ssbo-one", "ssbo-vec3", "main");
			check_resource("ubo-column", "ubo-row", "main");
			check_resource("ubo-base", "ubo-shifted", "main");
			const auto row = analyze(root / "ubo-row.spirv", Stage::Pixel, "main");
			if (row.resources.at(0).bytes != 64 || row.resources[0].used != 64u)
				incompatible += " row-major access range";
			const auto secondary = analyze(root / "secondary.spirv", Stage::Pixel, "musicPS");
			const auto output = fingerprint(secondary);
			if (secondary.outputs == original.outputs || output.portable || Compare(output, {&music, 1}, Mode::Family).accepted())
				incompatible += " secondary output";
		}
		const auto day = analyze(root / ("day" + suffix), Stage::Pixel, "mapPS");
		const auto map = fingerprint(day);
		if (suffix == ".dxbc") {
			const auto sample = fingerprint(analyze(root / "sample.dxil", Stage::Pixel, "mapPS"));
			if (Compare(sample, {&map, 1}, Mode::Strict).accepted())
				incompatible += " sample-frequency input";
			const std::string tokens[] = {Token(day), Token(day)};
			auto accepted = ParseSelector(tokens, "strict", "o3.xyzw", "", "", "", 17);
			auto rejected = ParseSelector(tokens, "strict", "o3.xyz", "", "", "", 17);
			if (!accepted || !rejected)
				throw std::runtime_error("cannot parse original selectors");
			ShaderRecords::Configure(std::make_shared<Rules>(std::vector{*accepted}));
			ShaderRecords::Configure(std::make_shared<Rules>(std::vector{*rejected}));
			if (!ShaderRecords::Collect().empty())
				throw std::runtime_error("stale match survived configuration change");
			ShaderRecords::Configure(std::make_shared<Rules>(std::vector{*accepted}));
			if (ShaderRecords::Collect().at(17).callbacks != std::vector<size_t>{0})
				throw std::runtime_error("reload lost or duplicated the retained original");
		}
		if (day.outputs.size() != 4 || day.outputs[3].location != 3 || day.outputs[3].mask != 15 ||
				day.discards || day.samples != 0u || !day.resources_known || !day.resources.empty())
			throw std::runtime_error("incorrect map interface " + suffix);
		if (suffix == ".dxbc") {
			const auto *record = ShaderRecords::Find(17, "ps");
			if (!record || record->features != day || Decode(Encode(*record)) != *record)
				throw std::runtime_error("captured features did not survive replay");
		}
		if (suffix == ".dxbc" && day != analyze(root / "stripped.dxbc", Stage::Pixel, "mapPS"))
			throw std::runtime_error("stripping metadata changed shader features");
		if (suffix != ".spirv") {
			const auto dim = fingerprint(analyze(root / ("color-0.5" + suffix), Stage::Pixel, "mapPS"));
			const auto bright = fingerprint(analyze(root / ("color-0.75" + suffix), Stage::Pixel, "mapPS"));
			if (!Compare(bright, {&dim, 1}, Mode::Family).accepted() || Compare(bright, {&dim, 1}, Mode::Strict).accepted())
				incompatible += " single output scale " + suffix;
			const auto changed = fingerprint(analyze(root / ("other-light" + suffix), Stage::Pixel, "mapPS"));
			if (Compare(changed, {&map, 1}, Mode::Family).accepted())
				incompatible += " changed output multiplier " + suffix;
		}
		const auto night = fingerprint(analyze(root / ("night" + suffix), Stage::Pixel, "mapPS"));
		for (const std::string variant : {"night", "update", "partial", "discard"}) {
			const auto shader = analyze(root / (variant + suffix), Stage::Pixel, "mapPS");
			const bool member = variant == "night" || variant == "update";
			const auto result = Compare(fingerprint(shader), {&map, 1}, Mode::Family);
			if (variant == "update" && !Compare(fingerprint(shader), {&night, 1}, Mode::Family).accepted())
				incompatible += " missed family variant " + suffix;
			if (result.accepted() != member || Compare(fingerprint(shader), {&map, 1}, Mode::Strict).accepted())
				throw std::runtime_error("wrong map family: " + variant + suffix);
			if ((shader.discards != 0) != (variant == std::string_view("discard")) ||
					shader.outputs.size() != 4 || shader.outputs[3].mask != (variant == std::string_view("partial") ? 7 : 15))
				throw std::runtime_error("lost output mask or discard in " + variant + suffix);
		}
		if (suffix == ".dxbc" && !ShaderRecords::Collect().at(17).callbacks.empty())
			throw std::runtime_error("collision kept a fingerprint callback");
		if (ShaderRecords::Find(17, "ps"))
			throw std::runtime_error("ambiguous original selected by public hash");
		for (const std::string variant : {"music", "masked", "effect"}) {
			const auto shader = analyze(root / (variant + suffix), Stage::Pixel,
				variant == std::string_view("effect") ? "effectPS" : "musicPS");
			if (Compare(fingerprint(shader), {&music, 1}, Mode::Family).accepted() != (variant == "music"))
				throw std::runtime_error("wrong music family: " + variant + suffix);
			if (!shader.resources_known || shader.resources.size() != 3 || shader.samples != 1u ||
					(shader.discards != 0) != (variant == std::string_view("masked")))
				throw std::runtime_error("lost resource or sampling operation in " + variant + suffix);
		}
		for (const std::string variant : {"prop", "precise", "instance"}) {
			auto shader = analyze(root / (variant + suffix), Stage::Vertex, "propVS");
			if (suffix == ".spirv" && variant == "instance") {
				const auto vertex = analyze(root / "vertex-index.spirv", Stage::Vertex, "propVS");
				const auto instanced = fingerprint(shader);
				if (shader.inputs == vertex.inputs || Compare(fingerprint(vertex), {&instanced, 1}, Mode::Family).accepted())
					incompatible += " vertex/instance index";
			}
			if (suffix == ".spirv" && (shader.outputs.size() != 1 ||
					shader.outputs.front().semantic != "sv_position" || shader.outputs.front().mask != 15))
				throw std::runtime_error("missing SPIR-V position output");
			if (Compare(fingerprint(shader), {&prop, 1}, Mode::Family).accepted() != (variant == "prop"))
				throw std::runtime_error("wrong transform family: " + variant + suffix);
			if (shader.resources.size() != 1 || shader.resources[0].kind != Kind::Constants)
				throw std::runtime_error("missing transform buffer in " + variant + suffix);
			const auto &cb = shader.resources[0];
			if (suffix == ".spirv" && variant == std::string_view("prop") &&
					(cb.bytes != 512 || cb.used != 64u))
				throw std::runtime_error("declared and accessed ranges conflated");
		}
		for (const std::string other : {".dxbc", ".dxil", ".spirv"}) {
			if (other == suffix)
				continue;
			const auto cross = fingerprint(analyze(root / ("day" + other), Stage::Pixel, "mapPS"));
			auto target = analyze(root / ("layers" + other), Stage::Pixel, "layersPS");
			auto mapped = MapBindings(*roles, target);
			if (!mapped || mapped->size() != 2 || mapped->at(0).physical != (other == ".spirv" ? 0u : 1u) ||
					mapped->at(1).physical != (other == ".spirv" ? 1u : 4u) ||
					MapBindings(*roles, analyze(root / ("filtered" + other), Stage::Pixel, "layersPS")))
				throw std::runtime_error("wrong sample/load mapping: " + suffix + other);
			for (const std::string name : {"prop", "precise", "instance"}) {
				auto transform = fingerprint(analyze(root / (name + other), Stage::Vertex, "propVS"));
				if (Compare(transform, {&prop, 1}, Mode::Strict).accepted() != (name == "prop"))
					incompatible += " cross-format " + name + suffix + other;
			}
			const auto changed_tint = fingerprint(analyze(root / ("tint-0.75" + other), Stage::Pixel, "tintPS"));
			if (Compare(changed_tint, {&tint, 1}, Mode::Family).accepted())
				incompatible += " cross-format tint " + suffix + other;
			const auto fetched = fingerprint(analyze(root / ("load" + other), Stage::Pixel, "loadPS"));
			const auto ref_load = fingerprint(load);
			if (Compare(fetched, {&ref_load, 1}, Mode::Strict).decision != Decision::Common)
				incompatible += " cross-format load" + suffix + other;
			for (const auto &[name, entry] : {std::pair{"night", "mapPS"}, {"discard", "mapPS"}, {"masked", "musicPS"},
					{"effect", "effectPS"}, {"blur-xy", "blurPS"}, {"tint-0.5", "tintPS"}}) {
				const auto source = fingerprint(analyze(root / (name + suffix), Stage::Pixel, entry));
				const auto same = fingerprint(analyze(root / (name + other), Stage::Pixel, entry));
				if (Compare(same, {&source, 1}, Mode::Strict).decision != Decision::Common)
					incompatible += " lost traced output " + (name + suffix + other);
			}
			if (other != ".spirv") {
				const Fingerprint examples[] = {map, night};
				auto update = fingerprint(analyze(root / ("update" + other), Stage::Pixel, "mapPS"));
				const auto light = fingerprint(analyze(root / ("other-light" + other), Stage::Pixel, "mapPS"));
				const auto mask = fingerprint(analyze(root / ("other-mask" + other), Stage::Pixel, "musicPS"));
				if (!Compare(update, examples, Mode::Family).accepted() || Compare(light, examples, Mode::Family).accepted() ||
					Compare(light, {&map, 1}, Mode::Strict).accepted() || Compare(mask, {&music, 1}, Mode::Strict).accepted())
					incompatible += " different output or CB component " + suffix + other;
				const auto coverage = fingerprint(analyze(root / ("coverage" + other), Stage::Pixel, "mapPS"));
				if (Compare(coverage, {&map, 1}, Mode::Strict).accepted())
					incompatible += " coverage" + other;
				if (suffix != ".spirv") {
					const auto same = fingerprint(analyze(root / ("coverage" + suffix), Stage::Pixel, "mapPS"));
					const auto inner = fingerprint(analyze(root / ("inner-coverage" + suffix), Stage::Pixel, "mapPS"));
					if (Compare(coverage, {&same, 1}, Mode::Strict).decision != Decision::Common ||
							Compare(coverage, {&inner, 1}, Mode::Family).accepted())
						incompatible += " coverage mode" + suffix;
				}
			}
			if (Compare(cross, {&map, 1}, Mode::Strict).decision != Decision::Common)
				throw std::runtime_error("lost portable map layout");
			const auto alternative = fingerprint(analyze(root / ("discard" + other), Stage::Pixel, "mapPS"));
			const Fingerprint refs[] = {map, alternative};
			if (Compare(cross, refs, Mode::Family).accepted())
				throw std::runtime_error("ignored failing native reference");
			const auto ui = fingerprint(analyze(root / ("music" + other), Stage::Pixel, "musicPS"));
			const auto effect = fingerprint(analyze(root / ("effect" + other), Stage::Pixel, "effectPS"));
			if (!Compare(ui, {&music, 1}, Mode::Strict).accepted() || Compare(effect, {&music, 1}, Mode::Family).accepted())
				throw std::runtime_error("wrong cross-format UI match: " + other);
		}
		std::cout << suffix << " passed\n";
	}

	if (!incompatible.empty())
		throw std::runtime_error("undistinguished interfaces:" + incompatible);

	// Two fragment entries with different output locations in a single module.
	const uint32_t module[] = {
		0x07230203, 0x10000, 0, 13, 0,
		0x20011, 1, 0x3000e, 0, 1,
		0x5000f, 4, 7, 'a', 5, 0x5000f, 4, 9, 'b', 6,
		0x30010, 7, 7, 0x30010, 9, 7,
		0x40047, 5, 30, 0, 0x40047, 6, 30, 1,
		0x20013, 1, 0x30021, 2, 1, 0x30016, 3, 32, 0x40020, 4, 3, 3,
		0x4003b, 4, 5, 3, 0x4003b, 4, 6, 3, 0x4002b, 3, 11, 0,
		0x50036, 1, 7, 0, 2, 0x200f8, 8, 0x3003e, 5, 11, 0x100fd, 0x10038,
		0x50036, 1, 9, 0, 2, 0x200f8, 10, 0x3003e, 6, 11, 0x100fd, 0x10038,
	};
	const auto a = AnalyzeSpirv(module, Stage::Pixel, "a");
	const auto b = AnalyzeSpirv(module, Stage::Pixel, "b");
	if (!a || !b || a->outputs.size() != 1 || b->outputs.size() != 1 ||
			a->outputs[0].location != 0 || b->outputs[0].location != 1 ||
			AnalyzeSpirv(module, Stage::Pixel, "missing") || AnalyzeSpirv(module, Stage::Vertex, "a"))
		throw std::runtime_error("wrong SPIR-V entry point");
	{
		std::vector<std::jthread> readers;
		for (unsigned i = 0; i < 8; ++i)
			readers.emplace_back([&, i] { ShaderRecords::Observe(23, module, "ps", i % 2 ? "a" : "b"); });
	}
	const auto *first = ShaderRecords::Find(23, "ps", "a");
	const auto *second = ShaderRecords::Find(23, "ps", "b");
	if (!first || !second || first->features != *a || second->features != *b || ShaderRecords::Find(23, "ps"))
		throw std::runtime_error("concurrent entry registration lost distinct originals");
	std::vector<uint32_t> specialized(std::begin(module), std::end(module));
	*std::ranges::find(specialized, 0x4002bu) = 0x40032u; // OpSpecConstant
	auto variant = AnalyzeSpirv(specialized, Stage::Pixel, "a");
	if (!variant || !variant->specialized || variant->resources_known)
		throw std::runtime_error("specialization treated as a fixed resource layout");
	return 0;
} catch (const std::exception &e) {
	std::cerr << e.what() << '\n';
	return 1;
}
