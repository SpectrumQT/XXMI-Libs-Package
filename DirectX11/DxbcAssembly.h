#pragma once

#include <charconv>
#include <cmath>
#include <optional>
#include <string_view>
#include <type_traits>
#include <vector>

namespace DxbcAssembly {

struct AssemblyInstruction {
	std::string_view opcode;
	std::vector<std::string_view> operands;
};

inline std::string_view trim(std::string_view text)
{
	const auto first = text.find_first_not_of(" \t");
	return first == text.npos ? std::string_view() : text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

inline AssemblyInstruction assembly_instruction(std::string_view line)
{
	line = trim(line);
	const auto space = line.find_first_of(" \t");
	AssemblyInstruction instruction{line.substr(0, space), {}};
	if (space == line.npos)
		return instruction;
	line = trim(line.substr(space + 1));
	size_t first = 0;
	int depth = 0;
	for (size_t index = 0; index < line.size(); index++) {
		if (line[index] == '(')
			depth++;
		else if (line[index] == ')')
			depth--;
		else if (line[index] == ',' && depth == 0) {
			instruction.operands.push_back(trim(line.substr(first, index - first)));
			first = index + 1;
		}
	}
	instruction.operands.push_back(trim(line.substr(first)));
	return instruction;
}

template <typename Number>
std::optional<Number> number(std::string_view token)
{
	token = trim(token);
	if (token.empty())
		return std::nullopt;
	Number value;
	const auto end = token.data() + token.size();
	const auto result = std::from_chars(token.data(), end, value);
	if (result.ec != std::errc() || result.ptr != end)
		return std::nullopt;
	return value;
}

template <typename Number>
std::optional<Number> literal(std::string_view token, unsigned component = 0)
{
	if (!token.starts_with("l(") || !token.ends_with(')'))
		return std::nullopt;
	token = token.substr(2, token.size() - 3);
	for (unsigned index = 0; index < component; index++) {
		auto comma = token.find(',');
		if (comma == token.npos)
			return std::nullopt;
		token.remove_prefix(comma + 1);
	}
	auto value = number<Number>(token.substr(0, token.find(',')));
	if constexpr (std::is_floating_point_v<Number>) {
		if (value && !std::isfinite(*value))
			return std::nullopt;
	}
	return value;
}

inline std::optional<unsigned> binding(std::string_view operand, char prefix, unsigned limit)
{
	if (operand.empty() || operand.front() != prefix)
		return std::nullopt;
	auto slot = number<unsigned>(operand.substr(1, operand.find('.') - 1));
	return slot && *slot < limit ? slot : std::nullopt;
}

inline std::string_view reg(std::string_view operand)
{
	return operand.substr(0, operand.find('.'));
}

inline std::string_view swizzle(std::string_view operand)
{
	const auto dot = operand.find('.');
	return dot == operand.npos ? std::string_view() : operand.substr(dot + 1);
}

}
