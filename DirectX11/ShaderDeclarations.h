#pragma once

#include <array>
#include <format>
#include <string>
#include <utility>

struct ShaderSamplers {
	enum Mode : unsigned char { None, Default, Comparison, Mono };
	std::array<Mode, 16> slots{};

	// DXBC sampler mode and DXIL sampler kind use the same values 0..2.
	void declare(unsigned first, unsigned count, unsigned mode)
	{
		if (mode > 2)
			return;
		for (unsigned i = first; i < slots.size() && i - first < count; ++i)
			slots[i] = static_cast<Mode>(mode + 1);
	}
};

struct ShaderDeclarations {
	std::string text;

	explicit ShaderDeclarations(const char *stage)
		: text(std::format("{}_5_0\ndcl_globalFlags refactoringAllowed\n", stage)) {}

	void constant_buffer(unsigned slot, unsigned vectors, bool dynamic)
	{
		text += std::format("dcl_constantbuffer CB{}[{}], {}\n", slot, vectors,
			dynamic ? "dynamicIndexed" : "immediateIndexed");
	}

	void sampler(unsigned slot, ShaderSamplers::Mode mode = ShaderSamplers::Default)
	{
		const char *name = mode == ShaderSamplers::Comparison ? "comparison" : mode == ShaderSamplers::Mono ? "mono" : "default";
		text += std::format("dcl_sampler s{}, mode_{}\n", slot, name);
	}

	void structured(unsigned slot, unsigned stride)
	{
		text += std::format("dcl_resource_structured t{}, {}\n", slot, stride);
	}

	void texture(unsigned slot, const char *type)
	{
		text += std::format("dcl_resource_{} (float,float,float,float) t{}\n", type, slot);
	}

	void signature(bool output, bool pixel, unsigned slot, unsigned mask, bool position, bool flat = false)
	{
		static constexpr const char *components[] = {
			"", "x", "y", "xy", "z", "xz", "yz", "xyz", "w", "xw", "yw", "xyw", "zw", "xzw", "yzw", "xyzw"
		};
		const char *op = output ? (position ? "output_siv" : "output")
			: !pixel ? "input" : position ? "input_ps_siv linear noperspective" : flat ? "input_ps constant" : "input_ps linear";
		text += std::format("dcl_{} {}{}.{}{}\n", op, output ? 'o' : 'v', slot, components[mask & 15],
			position ? ", position" : "");
	}

	std::string finish()
	{
		// A declaration-only match needs the delimiter after the final output.
		text += "dcl_temps 1\n";
		return std::move(text);
	}
};
