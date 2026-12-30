#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <array>
#include <atomic>
#include <bitset>
#include <optional>
#include <mutex>
#include <memory>
#include "Discovery.h"
#include "Geometry.h"

enum class SkinRole;
struct TextureOverride;
class CustomResource;
class ResourceCopyOperation;
class CommandListVariable;

struct LodDeclaration {
	std::wstring group;
	const CustomResource *reference = nullptr;
	const CustomResource *bone_map = nullptr;
	std::vector<const CustomResource *> source_poses, target_poses;
	std::vector<const CustomResource *> source_parts, target_parts;
	int level = -1;
	int slot = -1;
	SkinRole role{};
	bool enabled = true;
};

struct LodDirect {
	const TextureOverride *index;
	const CustomResource *weights;
	uint32_t position, uv, blend;
	uint32_t source, bytes;
	LodSlots slots{};
	std::shared_ptr<CustomResource> translated;
	std::shared_ptr<TextureOverride> command;
	uint64_t required = 0, part = 0;
	uint32_t index_count = 0, index_width = 0;
	std::shared_ptr<struct LodMappingStore> store;
	std::shared_ptr<const LodBytes> replacement;
	const TextureOverride *section = nullptr;
};

struct LodComponentSource {
	LodIndex index;
	uint32_t geometry, uv_stride, blend_stride, bytes;
	bool operator==(const LodComponentSource &) const = default;
};

struct LodSkin {
	const TextureOverride *section;
	const CustomResource *positions;
	const CustomResource *weights;
	uint32_t vertices;
	uint32_t owner;
	uint32_t action;
	uint32_t bones;
	uint32_t available;
	std::vector<class VariableAssignment *> assignments;
};

struct LodMesh {
	enum class Layout { Indexed, SharedUV, SeparateUV };
	Layout layout = Layout::Indexed;
	const LodSkin *skin = nullptr;
	const TextureOverride *position = nullptr, *uv = nullptr, *weights = nullptr;
	std::array<CustomResource *, 3> vertex_buffers{};
	std::array<std::vector<const TextureOverride *>, 2> parts;
	uint32_t stride, uv_stride, vertices, bones;
	std::shared_ptr<CustomResource> corrected;
	std::shared_ptr<TextureOverride> binding;
	bool matches_skin_draw(const LodIndex &index, uint32_t bytes, uint32_t uv_hash, uint32_t uv_size,
		uint32_t uv_step, uint32_t count, uint32_t primary) const;
};

using LodPalette = std::bitset<4096>;

enum class LodDecision {
	Ready, Incomplete, Incompatible, Ambiguous, Excluded, Budget
};

struct LodPlan {
	LodDecision decision;
	const TextureOverride *blend = nullptr;
	uint32_t candidates = 0;
};

struct LodStream {
	const TextureOverride *section;
	const ResourceCopyOperation *binding;
	const CustomResource *resource;
	uint32_t vertices;
	uint32_t owner;
	SkinRole role;
	bool mesh_only = false;
};

struct LodProgram {
	uint64_t generation;
	std::unordered_map<const TextureOverride *, LodDeclaration> declarations;
	std::unordered_map<uint32_t, LodSkin> skins;
	std::unordered_multimap<uint32_t, LodStream> streams;
	std::unordered_map<uint32_t, std::shared_ptr<const LodDirect>> direct;
	std::shared_ptr<LodSnapshots> snapshots;
	uint32_t largest = 0;
	uint32_t common_slots = UINT32_MAX;
	uint32_t common_dx11_slots = UINT32_MAX;
	void compile_direct();
	bool texture_bindings = false;
	void compile_textures();
	std::shared_ptr<const LodDirect> direct_blend(const LodObservation &entry, const struct DrawCallInfo &call, uintptr_t device, uint32_t frame);
	static bool observing(uint64_t shader, uint32_t bindings)
	{
		if ((bindings & 7) == 7 && indexed_layouts.load(std::memory_order_relaxed))
			return true;
		const auto wanted = observed[shader % observed.size()].load(std::memory_order_relaxed);
		return wanted && (bindings & wanted) == wanted;
	}
	LodSlots slots_for(uint32_t index, uint64_t shader, const DrawCallInfo &call) const;

	bool accepts(const TextureOverride &section, SkinRole role) const;
	void link();
	void compile_meshes();
	void compile_component(TextureOverride &section, CommandListVariable &level);
	static inline std::atomic_bool packed_components{};
	static bool component_layout(uint32_t stride, uint32_t uv, uint32_t blend)
	{
		return stride == 16 && (uv == 8 || uv == 12) && (blend == 4 || blend == 12);
	}
	static uint32_t component_vertex_count(std::span<const uint8_t> indices);
	bool has_components() const { return !components.empty(); }
	void load_components();
	bool tracks_component(uint32_t hash, uint32_t uv_stride) const;
	std::optional<const LodMesh *> component(LodObservation entry, LodBytes data = {});
	const LodMesh *indexed_mesh(const LodObservation &entry);
	std::optional<const LodMesh *> skin_mesh(uint32_t position, uint32_t weights, uint32_t count, uint32_t stride,
		std::span<const uint8_t> positions = {}, std::span<const uint8_t> blend = {}, bool separate_uv = false);
	static inline std::atomic_uint32_t skin_layouts{}, indexed_layouts{};
	static bool observes_skin(uint32_t stride, uint32_t weight_stride)
	{
		return weight_stride == 32 && (skin_layouts.load(std::memory_order_relaxed) & (1u << (stride % 32)));
	}
	bool indexed() const { return !direct.empty() || has_indexed_meshes; }
	LodPlan resolve(const LodObservation &entry, uint32_t bones);
	std::unordered_multimap<uint32_t, const LodSkin *> by_owner;

	void submit(std::span<const LodObservation> entries, uintptr_t device, uint32_t frame, uintptr_t queue = 0);
	void retire()
	{
		std::lock_guard lock(mutex);
		retired = true;
		skin_layouts = indexed_layouts = 0;
		packed_components = false;
		for (auto &mask : observed)
			mask.store(0, std::memory_order_relaxed);
	}

private:
	struct Component {
		uint32_t count, uv_stride, blend_stride;
		struct Source {
			LodComponentSource identity{};
			uint32_t points = 0;
			bool conflict = false;
		};
		std::array<Source, 3> sources{};
		std::shared_ptr<struct LodComponentStore> store;
		LodMesh replacement;
	};
	struct Match {
		const Component *component = nullptr;
		uint32_t revision = 0;
		LodIndex index{};
		uint32_t blend_stride = 0, bytes = 0;
		bool conflict = false;
	};
	std::unordered_map<uint32_t, Component> components;
	struct MissCache {
		static constexpr size_t capacity = 4096;
		struct Miss {
			uint64_t key;
			uint32_t revision;
		};
		std::vector<Miss> entries;
		static size_t slot(uint64_t key) { return (key ^ (key >> 32)) % capacity; }
		bool contains(uint64_t key, uint32_t revision = 1) const
		{
			if (entries.empty())
				return false;
			const auto &miss = entries[slot(key)];
			return miss.key == key && miss.revision == revision;
		}
		void remember(uint64_t key, uint32_t revision = 1)
		{
			if (entries.empty())
				entries.resize(capacity);
			entries[slot(key)] = {key, revision};
		}
	};
	struct ComponentCache {
		static constexpr size_t vertex_limit = 1000000;
		struct Pending {
			Component *source;
			uint32_t vertices, uv_stride;
			std::shared_ptr<const LodBytes> position, uv, blend;
			LodBytes packed;
		};
		struct Streams {
			std::array<uint32_t, 3> hashes;
			uint32_t geometry, bytes, uv_stride, blend_stride;
		};
		std::unordered_map<uint32_t, Streams> streams;
		std::vector<Pending> pending;
		uint32_t pending_vertices = 0;
		struct Point {
			const Component *source;
			uint64_t weights;
		};
		std::unordered_multimap<uint64_t, Point> vertices;
		std::unordered_map<uint64_t, Match> matches;
		MissCache misses;
		std::atomic_uint32_t revision{1};
		bool exhausted = false;
		void index(const Pending &input, LodBackend backend);
	};
	std::array<ComponentCache, 3> component_cache;
	std::optional<const LodMesh *> cached_component(const LodObservation &entry, const ComponentCache &cache) const;
	const LodMesh *match_component(const LodObservation &entry, ComponentCache &cache,
		std::span<const uint8_t> positions, std::span<const uint8_t> uv, std::span<const uint8_t> weights);
	bool has_indexed_meshes = false;
	const LodMesh *identify(std::span<const uint8_t> positions, std::span<const uint8_t> weights,
		uint32_t stride, LodMesh::Layout layout);
	struct MeshSource {
		LodMesh mesh;
		LodPalette palette;
		LodBytes weights;
		std::unordered_map<LodPalette, LodMesh> corrected;
	};
	std::vector<MeshSource> meshes;
	uint32_t corrected_bytes = 0;
	std::unordered_multimap<uint64_t, uint32_t> landmarks;
	std::unordered_map<uint64_t, const LodMesh *> indexed_cache;
	MissCache indexed_misses;
	struct SkinMatch {
		uint32_t count, stride;
		const LodMesh *mesh;
	};
	std::array<std::unordered_map<uint64_t, SkinMatch>, 2> skin_matches;
	struct Compact : LodLevel {
		LodObservation target{};
		std::shared_ptr<LodDirect> plan;
		bool rejected = false;
	};
	struct Variant {
		LodObservation source{};
		uintptr_t device = 0, queue = 0;
		LodTransition<Compact> transition;
	};
	std::unordered_map<uint64_t, Variant> variants;
	uint32_t variant_bytes = 0;
	uint32_t variant_frame = 0;
	bool check_level(LodLevel &level, const LodObservation &source, const LodObservation &target,
		const std::shared_ptr<const LodBytes> &replacement, uint32_t frame);
	void observe_variant(const LodObservation &entry, uintptr_t device, uintptr_t queue, uint32_t frame);
	std::shared_ptr<const LodDirect> variant(const LodObservation &entry, const DrawCallInfo &call, uintptr_t device, uint32_t frame);
	static inline std::array<std::atomic_uint32_t, 256> observed;
	std::array<std::atomic<const LodDirect *>, 256> anchors{};
	std::atomic_bool retired{};
	LodPlan compile(const LodObservation &entry, uint32_t bones) const;
	struct CachedPlan {
		LodObservation entry;
		uint32_t bones;
		LodPlan plan;
	};
	std::unordered_multimap<size_t, CachedPlan> plans;
	struct Submission {
		LodObservation entry;
		uintptr_t device, queue;
		LodTransition<> transition;
		uint64_t parts, completed;
		uint32_t part_frame, blend;
	};
	mutable std::mutex mutex;
	std::array<Submission, 1024> history{};

	size_t slot(const LodObservation &entry) const
	{
		return (entry.output ^ entry.uv ^ entry.position_serial ^ entry.shader ^ entry.pixel_shader) % history.size();
	}
};
