#pragma once

#include <windows.h>
#include <vector>

namespace ShaderContainer {
struct Blob {
	const BYTE *data;
	size_t size;
};

inline bool read32(Blob blob, size_t offset, UINT32 *value)
{
	if (offset > blob.size || blob.size - offset < 4)
		return false;
	memcpy(value, blob.data + offset, 4);
	return true;
}

inline bool find_part(Blob container, const char *fourcc, Blob *part)
{
	UINT32 count, offset, size, i;

	if (!container.data || container.size < 32 || memcmp(container.data, "DXBC", 4))
		return false;
	if (!read32(container, 28, &count) || count > 256)
		return false;

	for (i = 0; i < count; i++) {
		if (!read32(container, 32 + (size_t)i * 4, &offset) || !read32(container, (size_t)offset + 4, &size))
			return false;
		if (memcmp(container.data + offset, fourcc, 4))
			continue;
		if (container.size - offset - 8 < size)
			return false;
		part->data = container.data + offset + 8;
		part->size = size;
		return true;
	}

	return false;
}
}

struct Dx12SignatureElement {
	char name[64];
	UINT index;
	// Bit per component, x first
	UINT mask;
	UINT read_write_mask;
	UINT reg;
	UINT system_value;
	UINT component_type;
	UINT stream, precision;
};

enum class SignatureKind { Input, Output, AllStreams, Patch };
// The elements of the signature parts in full: name, index, system value,
// component type, register, mask, read/write mask. The *SG1 form has a
// stream number in front and a minimum precision after. OSG5, the output of
// a DXBC geometry shader with streams, has only the stream number in front.
// The rasterized output signature only includes stream zero.
inline bool Dx12ReadSignature(const void *bytecode, size_t size, SignatureKind kind, std::vector<Dx12SignatureElement> *elements)
{
	ShaderContainer::Blob container = { (const BYTE*)bytecode, size }, part;
	const bool output = kind == SignatureKind::Output || kind == SignatureKind::AllStreams;
	const bool patch = kind == SignatureKind::Patch;
	UINT32 count, offset, value, i;
	size_t entry, base;
	bool stream_first;

	elements->clear();
	if (ShaderContainer::find_part(container, patch ? "PSG1" : output ? "OSG1" : "ISG1", &part)) {
		entry = 32;
		stream_first = true;
	} else if (ShaderContainer::find_part(container, patch ? "PCSG" : output ? "OSGN" : "ISGN", &part)) {
		entry = 24;
		stream_first = false;
	} else if (output && ShaderContainer::find_part(container, "OSG5", &part)) {
		entry = 28;
		stream_first = true;
	} else {
		return false;
	}

	if (!ShaderContainer::read32(part, 0, &count) || count > 64)
		return false;
	for (i = 0; i < count; i++) {
		Dx12SignatureElement element = {};

		base = 8 + i * entry + (stream_first ? 4 : 0);
		if (stream_first && !ShaderContainer::read32(part, base - 4, &element.stream))
			return false;
		if (kind == SignatureKind::Output && element.stream != 0)
			continue;
		if (entry == 32 && !ShaderContainer::read32(part, base + 24, &element.precision))
			return false;
		if (!ShaderContainer::read32(part, base, &offset) || offset >= part.size)
			return false;
		const size_t capacity = sizeof(element.name) - 1;
		strncpy_s(element.name, (const char*)part.data + offset, part.size - offset < capacity ? part.size - offset : capacity);
		if (!ShaderContainer::read32(part, base + 4, &element.index) || !ShaderContainer::read32(part, base + 8, &element.system_value)
		    || !ShaderContainer::read32(part, base + 12, &element.component_type) || !ShaderContainer::read32(part, base + 16, &element.reg)
		    || !ShaderContainer::read32(part, base + 20, &value))
			return false;
		element.mask = value & 0xff;
		element.read_write_mask = (value >> 8) & 0xff;
		elements->push_back(element);
	}
	return true;
}

inline bool Dx12ReadSignature(const void *bytecode, size_t size, bool output, std::vector<Dx12SignatureElement> *elements)
{
	return Dx12ReadSignature(bytecode, size, output ? SignatureKind::Output : SignatureKind::Input, elements);
}
