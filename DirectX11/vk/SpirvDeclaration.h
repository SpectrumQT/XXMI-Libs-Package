#pragma once

#include <string>

enum class SpirvDeclarationKind {
	TEXTURE2D,
	INI_PARAMS,
	SAMPLER,
	TEXTURE2DARRAY,
	TEXTURECUBE,
	FLOAT_BUFFER,
	RAW_UAV_READ,
	RAW_UAV_WRITE,
};

struct SpirvDeclaration {
	SpirvDeclarationKind kind;
	unsigned reg;

	bool operator==(const SpirvDeclaration &) const = default;
	bool texture() const {
		return kind == SpirvDeclarationKind::TEXTURE2D || kind == SpirvDeclarationKind::TEXTURE2DARRAY ||
			kind == SpirvDeclarationKind::TEXTURECUBE;
	}
	bool srv() const {
		return texture() || kind == SpirvDeclarationKind::FLOAT_BUFFER;
	}
	const char *image_type() const {
		if (kind == SpirvDeclarationKind::RAW_UAV_WRITE)
			return "storagebuffer_uint";
		if (kind == SpirvDeclarationKind::RAW_UAV_READ)
			return "imagebuffer_uint";
		if (kind == SpirvDeclarationKind::FLOAT_BUFFER)
			return "imagebuffer_float";
		return kind == SpirvDeclarationKind::TEXTURECUBE ? "imagecube_float" :
			kind == SpirvDeclarationKind::TEXTURE2DARRAY ? "image2darray_float" : "image2d_float";
	}
	std::string variable() const {
		switch (kind) {
		case SpirvDeclarationKind::INI_PARAMS: return "IniParams";
		case SpirvDeclarationKind::SAMPLER: return "s" + std::to_string(reg);
		case SpirvDeclarationKind::TEXTURE2DARRAY: return "ta" + std::to_string(reg);
		case SpirvDeclarationKind::TEXTURECUBE: return "tc" + std::to_string(reg);
		case SpirvDeclarationKind::FLOAT_BUFFER: return "tb" + std::to_string(reg);
		case SpirvDeclarationKind::RAW_UAV_READ: return "raw_u" + std::to_string(reg);
		case SpirvDeclarationKind::RAW_UAV_WRITE: return "rw_u" + std::to_string(reg);
		default: return "t" + std::to_string(reg);
		}
	}
};
