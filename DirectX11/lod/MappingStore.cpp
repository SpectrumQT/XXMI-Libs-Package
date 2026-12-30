#include "MappingStore.h"

template<class Store>
static std::shared_ptr<Store> load_store(const wchar_t *directory, const ShaderCache::Key &key)
{
	auto store = std::make_shared<Store>(ShaderCache::File(directory, ShaderCache::Kind::Lod, key));
	std::vector<BYTE> data;
	std::vector<uint32_t> groups;
	if ((store->file.pending(data) || store->file.load(data, groups, 0)) && data.size() == sizeof(store->records))
		memcpy(store->records.data(), data.data(), sizeof(store->records));
	return store;
}

static void publish(const auto &store)
{
	std::vector<BYTE> data(sizeof(store.records));
	memcpy(data.data(), store.records.data(), data.size());
	store.file.save_async(std::move(data));
}

std::shared_ptr<LodMappingStore> LodMappingStore::open(const wchar_t *directory, const LodDirect &plan, uint32_t index)
{
	static const uint64_t game = ShaderCache::module_identity(GetModuleHandleW(nullptr));
	if (!game)
		return {};
	const uint64_t slots = plan.slots.position | (plan.slots.uv << 8) | (plan.slots.blend << 16);
	ShaderCache::Key key{(uint64_t(plan.position) << 32) | plan.uv, game, plan.source, (slots << 32) | index, 3, plan.bytes};
	return load_store<LodMappingStore>(directory, key);
}

std::shared_ptr<LodComponentStore> LodComponentStore::open(const wchar_t *directory, const ShaderCache::Key &key)
{
	return load_store<LodComponentStore>(directory, key);
}

bool LodComponentStore::Record::eligible() const
{
	return exclusive >= 32 && exclusive <= source_points && exclusive <= target_points && weights <= exclusive &&
		(exclusive * 4 >= target_points || (exclusive * 10 >= target_points && weights * 2 >= exclusive));
}

bool LodComponentStore::Record::verified() const
{
	return eligible() && (exclusive * 2 >= target_points || (exclusive * 4 >= target_points && weights * 2 >= exclusive));
}

void LodComponentStore::save(const Record &record)
{
	Record *slot = nullptr;
	for (auto &saved : records) {
		if (saved.backend == record.backend && saved.target.hash == record.target.hash && saved.geometry == record.geometry) {
			if (saved == record)
				return;
			slot = &saved;
			break;
		}
		if (!slot && !saved.target.hash)
			slot = &saved;
	}
	if (slot) {
		*slot = record;
		publish(*this);
	}
}

void LodComponentStore::revoke(LodBackend backend, uint32_t index, uint32_t geometry)
{
	bool changed = false;
	for (auto &record : records) {
		if (record.backend == backend && record.target.hash == index && record.geometry == geometry) {
			record = {};
			changed = true;
		}
	}
	if (changed)
		publish(*this);
}

bool LodMappingStore::Record::matches(const LodObservation &entry, const LodIndex &index) const
{
	return source == index && backend == entry.backend && shader == entry.shader &&
		pixel_shader == entry.pixel_shader && stride == entry.stride && uv_stride == entry.uv_stride &&
		blend_stride == entry.blend_stride;
}

void LodMappingStore::restore(const LodObservation &entry, LodTransition<> &transition) const
{
	for (const auto &record : records) {
		if (!record.bytes && record.matches(entry, transition.source))
			if (auto *level = transition.target(record.target)) {
				level->trips = 2;
				level->cached = true;
			}
	}
}

bool LodMappingStore::contains(const LodObservation &source, const LodObservation &compact) const
{
	for (const auto &record : records)
		if (record.matches(source, source.index) && compact.index == record.target &&
		    compact.output == record.position && compact.uv == record.uv &&
		    compact.blend == record.blend && compact.blend_bytes == record.bytes)
			return true;
	return false;
}

void LodMappingStore::save(const LodObservation &entry, const LodIndex &source, const LodIndex &target,
	const LodObservation *compact)
{
	Record next{entry.shader, entry.pixel_shader, source, target,
		entry.stride, entry.uv_stride, entry.blend_stride, entry.backend};
	if (compact) {
		next.position = compact->output;
		next.uv = compact->uv;
		next.blend = compact->blend;
		next.bytes = compact->blend_bytes;
	}
	Record *slot = nullptr;
	for (auto &record : records) {
		if (record.matches(entry, source) && record.target == target && record.bytes == next.bytes) {
			if (record.position == next.position && record.uv == next.uv && record.blend == next.blend)
				return;
			slot = &record;
			break;
		}
		if (!slot && !record.source.hash)
			slot = &record;
	}
	if (!slot)
		return;
	*slot = next;
	publish(*this);
}
