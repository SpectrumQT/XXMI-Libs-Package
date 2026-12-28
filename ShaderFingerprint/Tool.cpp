#include "Selector.h"
#include <map>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ShaderFingerprint;
namespace fs = std::filesystem;

static Record read_record(const fs::path &path)
{
	std::ifstream file(path, std::ios::binary | std::ios::ate);
	const std::streamoff size = file.tellg();
	if (size <= 0 || size > MaxRecordBytes)
		throw std::runtime_error("missing or oversized record");
	std::string text(size_t(size), '\0');
	file.seekg(0);
	if (file.read(text.data(), size))
		if (auto record = Decode(text))
			return std::move(*record);
	throw std::runtime_error("invalid or unsupported record");
}


enum class Label { Include, Exclude, Review };

struct Example {
	fs::path path;
	Label label;
	Record record;
	std::optional<Fingerprint> fingerprint;
};

static std::string generate(Stage stage, std::span<const Example> examples)
{
	std::vector<std::string> tokens;
	std::array<uint8_t, 8> outputs{};
	std::array<std::optional<uint32_t>, 6> counts;
	std::optional<uint32_t> bytes, used;
	for (const auto &example : examples) {
		auto &f = example.record.features;
		if (example.label != Label::Include || f.stage != stage)
			continue;
		std::array<uint8_t, 8> masks{};
		for (const auto &field : f.outputs)
			if (stage == Stage::Pixel && field.location < masks.size())
				masks[field.location] = field.mask;
		if (tokens.empty())
			outputs = masks;
		else
			for (size_t i = 0; i < masks.size(); ++i)
				if (outputs[i] != masks[i])
					outputs[i] = 0;
		for (size_t i = 0; i < counts.size(); ++i) {
			const auto count = uint32_t(std::ranges::count(f.resources, Kind(i), &Resource::kind));
			if (tokens.empty())
				counts[i] = count;
			else if (count != counts[i])
				counts[i].reset();
		}
		if (counts[0] == 1u) {
			auto &cb = *std::ranges::find(f.resources, Kind::Constants, &Resource::kind);
			if (tokens.empty()) {
				bytes = cb.bytes;
				used = cb.used;
			} else {
				if (bytes != cb.bytes)
					bytes.reset();
				if (used != cb.used)
					used.reset();
			}
		} else {
			bytes.reset();
			used.reset();
		}
		tokens.push_back(Token(f));
	}
	if (tokens.empty())
		return {};
	std::ranges::sort(tokens);
	tokens.erase(std::ranges::unique(tokens).begin(), tokens.end());
	if (tokens.size() > 64)
		throw std::runtime_error("split this stage into families of at most 64 distinct references");

	std::string fields, resources;
	for (size_t i = 0; i < outputs.size(); ++i) {
		if (!outputs[i])
			continue;
		fields += std::format("{}o{}.", fields.empty() ? "" : " ", i);
		for (unsigned bit = 0; bit < 4; ++bit)
			if (outputs[i] & (1u << bit))
				fields += "xyzw"[bit];
	}
	constexpr std::string_view names[] = {"cb", "sampler", "texture", "structured", "raw", "storage"};
	for (size_t i = 0; i < counts.size(); ++i)
		if (counts[i].value_or(0))
			resources += std::format("{}{}={}", resources.empty() ? "" : " ", names[i], *counts[i]);
	const auto declared = bytes.value_or(0) ? std::to_string(*bytes) : "";
	const auto accessed = used ? std::to_string(*used) : "";
	const auto token = FamilyToken(tokens);
	const auto rule = ParseSelector({&token, 1}, "family", fields, resources, declared, accessed, {});
	if (!rule)
		throw std::runtime_error("generated selector failed to parse");
	bool valid = true;
	size_t excluded = 0;
	for (const auto &example : examples) {
		if (example.record.features.stage != stage)
			continue;
		const bool layout = rule->matches_layout(example.record.features);
		Result result{Decision::Insufficient};
		if (example.fingerprint)
			result = layout ? Compare(*example.fingerprint, rule->references, Mode::Family) : Result{Decision::Structure};
		constexpr const char *labels[] = {"include", "exclude", "review"};
		constexpr const char *reasons[] = {"insufficient", "layout", "operations", "native", "common"};
		const auto path = example.path.u8string();
		std::cout << std::format("{} {} {} {} {} {}\n", labels[size_t(example.label)],
			result.accepted() ? "match" : "reject", reasons[size_t(result.decision)], result.operations,
			result.triples, std::string_view(reinterpret_cast<const char *>(path.data()), path.size()));
		if (example.label == Label::Include)
			valid &= result.accepted();
		if (example.label == Label::Exclude) {
			valid &= !result.accepted() && example.fingerprint.has_value();
			++excluded;
		}
	}
	if (!valid)
		throw std::runtime_error("unresolved examples, split the family or supply stronger evidence");
	if (!excluded)
		std::cerr << "No same-stage exclusions. False positives are untested.\n";

	std::string name(StageNames[size_t(stage)]);
	for (char &c : name)
		c = char(std::toupper(c));
	std::string ini = std::format("[FingerprintOverrideFamily{}]\nmatch_mode = family\nmatch_fingerprint = {}\n", name, token);
	if (!fields.empty())
		ini += "match_outputs = " + fields + "\n";
	if (!resources.empty())
		ini += "match_resources = " + resources + "\n";
	if (!declared.empty())
		ini += "match_cb_bytes = " + declared + "\n";
	if (!accessed.empty())
		ini += "match_cb_used = " + accessed + "\n";
	return ini + "\n";
}

int wmain(int argc, wchar_t **argv) try
{
	const bool family = argc >= 5 && std::wstring_view(argv[1]) == L"family";
	if (!family && (argc < 3 || std::wstring_view(argv[1]) != L"replay"))
		throw std::runtime_error("usage: ShaderFingerprintTool replay <paths...> | family <new.ini> --include <paths...> [--exclude <paths...>] [--review <paths...>]");
	std::map<fs::path, Label> paths;
	std::optional<Label> label;
	if (!family)
		label = Label::Review;
	for (int i = family ? 3 : 2; i < argc; ++i) {
		const std::wstring_view arg = argv[i];
		if (family && arg.starts_with(L"--")) {
			if (arg == L"--include")
				label = Label::Include;
			else if (arg == L"--exclude")
				label = Label::Exclude;
			else if (arg == L"--review")
				label = Label::Review;
			else
				throw std::runtime_error("unknown example label");
			if (i + 1 == argc || std::wstring_view(argv[i + 1]).starts_with(L"--"))
				throw std::runtime_error("missing example after label");
			continue;
		}
		if (!label)
			throw std::runtime_error("missing label before example");
		auto add = [&](const fs::path &path) {
			auto [it, inserted] = paths.emplace(fs::canonical(path), *label);
			if (!inserted && it->second != *label)
				throw std::runtime_error("conflicting labels for one record");
		};
		if (fs::is_directory(argv[i])) {
			bool found = false;
			for (const auto &item : fs::directory_iterator(argv[i])) {
				if (item.path().extension() == ".sfc") {
					add(item.path());
					found = true;
				}
			}
			if (!found)
				throw std::runtime_error("no shader records in directory");
		} else
			add(argv[i]);
	}
	std::vector<Example> examples;
	for (const auto &[path, role] : paths) {
		auto record = read_record(path);
		if (family) {
			auto fingerprint = Summarize(record.features);
			if (role == Label::Include && !fingerprint)
				throw std::runtime_error("unsupported inclusion");
			examples.emplace_back(path, role, std::move(record), std::move(fingerprint));
		} else {
			const auto token = Token(record.features);
			std::cout << std::format("{} {:016x} {} {}\n", record.id, record.hash, record.entry, token.empty() ? "insufficient" : token);
		}
	}
	if (family) {
		std::string ini;
		for (size_t i = 0; i < std::size(StageNames); ++i)
			ini += generate(Stage(i), examples);
		if (ini.empty())
			throw std::runtime_error("missing supported inclusions");
		std::ofstream output(argv[2], std::ios::out | std::ios::noreplace);
		if (!output)
			throw std::runtime_error("cannot create new output, choose an unused path");
		output << ini;
		output.close();
		if (!output)
			throw std::runtime_error("failed to write output");
	}
	return 0;
} catch (const std::exception &error) {
	std::cerr << error.what() << '\n';
	return 1;
}
