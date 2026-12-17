#pragma once

#include "../ShaderControlFlow.h"

#include <regex>
#include <string_view>

struct DxilControlFlow : ShaderControlFlow<std::string_view> {
	std::string_view block = "0";

	bool read_label(std::string_view line)
	{
		if (line.empty() || line.front() == ' ')
			return true;
		static const std::regex block_pattern(R"(^(?:; <label>:([0-9]+)|([^ \t;]+):)[ \t]*(?:; (?:preds = (.*)|No predecessors!))?$)");
		std::match_results<std::string_view::const_iterator> match;
		if (!std::regex_match(line.begin(), line.end(), match, block_pattern))
			return !line.starts_with("; <label>:");
		const auto &label = match[1].matched ? match[1] : match[2];
		block = {label.first, label.second};
		auto &parents = predecessors[block];
		std::string_view remaining(match[3].first, match[3].second);
		while (remaining.starts_with('%')) {
			const auto separator = remaining.find(", ");
			parents.push_back(remaining.substr(1, separator == remaining.npos ? separator : separator - 1));
			if (separator == remaining.npos)
				break;
			remaining.remove_prefix(separator + 2);
		}
		return true;
	}
};
