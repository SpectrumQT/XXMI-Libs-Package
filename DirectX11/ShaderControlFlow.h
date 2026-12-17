#pragma once

#include <unordered_map>
#include <unordered_set>
#include <vector>

template<typename Block>
struct ShaderControlFlow {
	std::unordered_map<Block, std::vector<Block>> predecessors;

	bool dominates(Block definition, Block use) const
	{
		if (use == definition)
			return true;
		// Every predecessor path back to the entry must pass the definition.
		std::vector pending{use};
		std::unordered_set<Block> visited;
		while (!pending.empty()) {
			const auto current = pending.back();
			pending.pop_back();
			if (!visited.insert(current).second || current == definition)
				continue;
			const auto parents = predecessors.find(current);
			if (parents == predecessors.end() || parents->second.empty())
				return false;
			pending.insert(pending.end(), parents->second.begin(), parents->second.end());
		}
		return visited.contains(definition);
	}
};
