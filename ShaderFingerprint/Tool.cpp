#include "RuleGeneration.h"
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

struct Input {
	fs::path path;
	Label label;
	Record record;
	std::optional<Fingerprint> fingerprint;
};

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
	std::vector<Input> examples;
	for (const auto &[path, role] : paths) {
		auto record = read_record(path);
		if (family) {
			auto fingerprint = Summarize(record.features);
			examples.emplace_back(path, role, std::move(record), std::move(fingerprint));
		} else {
			const auto token = Token(record.features);
			std::cout << std::format("{} {:016x} {} {}\n", record.id, record.hash, record.entry, token.empty() ? "insufficient" : token);
		}
	}
	if (family) {
		std::string ini;
		for (size_t i = 0; i < std::size(StageNames); ++i) {
			std::vector<Example> group;
			std::vector<fs::path> files;
			for (const auto &input : examples) {
				if (input.record.features.stage != Stage(i))
					continue;
				group.emplace_back(input.label, input.record, input.fingerprint ? &*input.fingerprint : nullptr);
				files.push_back(input.path);
			}
			if (std::ranges::none_of(group, [](const auto &e) { return e.label == Label::Include; }))
				continue;
			auto rule = GenerateRule(Mode::Family, group);
			constexpr const char *labels[] = {"include", "exclude", "review"};
			constexpr const char *reasons[] = {"insufficient", "layout", "operations", "native", "common"};
			for (size_t j = 0; j < group.size(); ++j) {
				const auto &result = rule.results[j];
				const auto path = files[j].u8string();
				std::cout << std::format("{} {} {} {} {} {}\n", labels[size_t(group[j].label)],
					result.accepted() ? "match" : "reject", reasons[size_t(result.decision)], result.operations,
					result.triples, std::string_view(reinterpret_cast<const char *>(path.data()), path.size()));
			}
			if (!rule.valid)
				throw std::runtime_error("unresolved examples, split the family or supply stronger evidence");
			if (!rule.tested_exclusions)
				std::cerr << "No same-stage exclusions. False positives are untested.\n";
			std::string name(StageNames[i]);
			for (char &c : name)
				c = char(std::toupper(c));
			ini += "[FingerprintOverrideFamily" + name + "]\n" + rule.body + "\n";
		}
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
