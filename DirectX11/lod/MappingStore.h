#pragma once

#include "Program.h"
#include "../ShaderCache.h"

struct LodMappingStore {
	struct Record {
		uint64_t shader, pixel_shader;
		LodIndex source, target;
		uint32_t stride, uv_stride, blend_stride;
		LodBackend backend;
		uint32_t position, uv, blend, bytes;

		bool matches(const LodObservation &entry, const LodIndex &index) const;
	};
	static_assert(sizeof(Record) == 96);

	ShaderCache::File file;
	std::array<Record, LodLevel::limit> records{};
	static_assert(sizeof(records) <= 1024);

	static std::shared_ptr<LodMappingStore> open(const wchar_t *directory, const LodDirect &plan, uint32_t index);
	void restore(const LodObservation &entry, LodTransition<> &transition) const;
	bool contains(const LodObservation &source, const LodObservation &compact) const;
	void save(const LodObservation &entry, const LodIndex &source, const LodIndex &target,
		const LodObservation *compact = nullptr);
};

struct LodComponentStore {
	struct Record {
		LodComponentSource source;
		LodIndex target;
		LodBackend backend;
		uint32_t geometry, blend_stride, bytes;
		uint32_t source_points, target_points, exclusive, weights;
		bool eligible() const;
		bool verified() const;
		bool operator==(const Record &) const = default;
	};
	static_assert(sizeof(Record) == 96);

	ShaderCache::File file;
	std::array<Record, LodLevel::limit> records{};
	static std::shared_ptr<LodComponentStore> open(const wchar_t *directory, const ShaderCache::Key &key);
	void save(const Record &record);
	void revoke(LodBackend backend, uint32_t index, uint32_t geometry);
};
