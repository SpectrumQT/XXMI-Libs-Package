#include "lock.h"
#include "HackerContext.h"
#include "IniSections.h"
#include "ShaderRegex.h"
#include "ShaderStats.h"
#include "DxbcAssembly.h"
#include "dx12/Bridge.h"
#include "dx12/PipelineRegistry.h"
#include "dx12/ShimContext.h"
#include "vk/VkScope.h"
#include "vk/SpirvConvert.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <bitset>
#include <cmath>
#include <format>
#include <ranges>
#include <sstream>

bool material_effects = false;

struct TextureLayoutGroup {
	struct Destination {
		uint8_t role;
		uint8_t slot;
		std::unique_ptr<CommandListExpression> expression;
		bool sample = false;
		uint32_t selector_hash = 0;
	};
	struct Rule {
		CommandListExpression match;
		uint32_t filter_hash = 0;
		float filter_index = 0;
		bool static_slots = false;
		unsigned first_sample = 0, last_sample = PixelMapPatch::sample_limit - 1;
		std::vector<Destination> destinations;

		float pass() const { return filter_index ? filter_index : 1.f; }

		UINT resolve(const Destination &dest, CommandListState *state, std::span<uint8_t> slots = {}) const
		{
			if (!dest.expression)
				return dest.slot;
			const size_t i = &dest - destinations.data();
			if (i < slots.size() && slots[i] != UINT8_MAX)
				return slots[i];
			const float value = dest.expression->evaluate(state);
			const unsigned first = dest.sample ? first_sample : 0;
			const unsigned last = dest.sample ? last_sample : D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1;
			if (!(value >= first && value <= last && std::floor(value) == value))
				return UINT_MAX;
			const auto slot = static_cast<uint8_t>((dest.sample ? dest.slot : 0) + static_cast<unsigned>(value));
			if (i < slots.size())
				slots[i] = slot;
			return slot;
		}
	};
	CommandListExpression condition;
	uint32_t condition_hash = 0;
	std::vector<Rule> rules;
	std::bitset<32> supplemental_roles;

	void compile();
	const Rule *select(CommandListState *state, std::span<uint8_t> *slots = nullptr);

private:
	static constexpr size_t max_inputs = 16;
	std::vector<CommandListOperand *> inputs;
	uint64_t id = 0;
	bool shader_dependent = false;
	bool cache_condition = false;
};

struct TextureLayout {
	struct Alias {
		uint8_t slot;
		char lane;
	};
	std::array<Alias, MaterialSlots::role_limit> aliases{};
	bool has_aliases = false;
	std::vector<TextureLayoutGroup> groups;
	size_t base_count = 0;

	float bound_pass(const CommandListState *state) const
	{
		const auto &selection = state->mHackerContext->material_selection;
		return selection.layout == this && selection.shader == state->material_shader ? selection.pass : 0.f;
	}

	const TextureLayoutGroup::Rule *select(CommandListState *state, std::span<uint8_t> *slots = nullptr)
	{
		for (auto &group : std::span(groups).first(base_count))
			if (const auto *rule = group.select(state, slots))
				return rule;
		return nullptr;
	}
};

static bool static_pixel_query(const CommandListOperand &operand)
{
	const auto &shader = operand.shader_target;
	if (shader.shader_type != L'p')
		return false;
	using Query = ShaderTargetEvaluationMode;
	switch (shader.evaluation_mode) {
	case Query::DCL_CB_SIZE:
	case Query::DCL_SRV_DIMENSION:
	case Query::DCL_SRV_SET:
	case Query::DCL_SRV_STRIDE:
	case Query::DCL_SRV_SAMPLED:
	case Query::SAMPLE_BIAS:
	case Query::SAMPLE_BIAS_RUN:
	case Query::SAMPLE_AFTER_DISCARD:
	case Query::SAMPLE_IDENTITY:
	case Query::OUTPUT_SAMPLE:
	case Query::BRANCH_PAIR:
	case Query::DCL_SRV_LAST_SLOT:
	case Query::DCL_SRV_SLOT_COUNT:
	case Query::DCL_TARGET_COUNT:
	case Query::SAMPLE_COUNT:
	case Query::DISCARD_COUNT:
		break;
	default:
		return false;
	}
	for (const auto &arg : shader.member_args) {
		if (arg.variable)
			return false;
		if (!arg.expression)
			continue;
		const auto *nested = arg.expression->evaluatable->as_operand;
		if (!nested || nested->type != ParamOverrideType::SHADER || !static_pixel_query(*nested))
			return false;
	}
	return true;
}

// Only prefilter expressions whose inputs are fixed for the lifetime of the shader.
static CommandListExpression *shader_predicate(CommandListExpression &expression)
{
	if (expression.steps.empty()) {
		const auto *operand = expression.evaluatable ? expression.evaluatable->as_operand : nullptr;
		return operand && operand->type == ParamOverrideType::SHADER && static_pixel_query(*operand) ? &expression : nullptr;
	}
	for (const auto &step : expression.steps) {
		if (step.kind == ExpressionStep::Kind::VALUE || step.fast_op)
			continue;
		if (step.kind != ExpressionStep::Kind::CALL || !step.evaluatable->as_operand)
			return nullptr;
		const auto &operand = *step.evaluatable->as_operand;
		if (operand.type != ParamOverrideType::SHADER || !static_pixel_query(operand))
			return nullptr;
	}
	return &expression;
}

void TextureLayoutGroup::compile()
{
	// Include the shader identity only for expressions that depend on its static declarations.
	if (rules.size() == 1 && condition.steps.empty())
		return;
	for (const auto &rule : rules) {
		if (rule.match.steps.empty() && (!rule.match.evaluatable->as_operand ||
		    rule.match.evaluatable->as_operand->type != ParamOverrideType::VALUE))
			return;
		for (const auto &step : rule.match.steps) {
			if (step.kind == ExpressionStep::Kind::VALUE || step.fast_op)
				continue;
			if (step.kind != ExpressionStep::Kind::CALL || !step.evaluatable->as_operand)
				return;
			auto *operand = step.evaluatable->as_operand;
			if (operand->type == ParamOverrideType::SHADER) {
				if (!static_pixel_query(*operand))
					return;
				shader_dependent = true;
				continue;
			}
			const auto &target = operand->texture_filter_target;
			if (operand->type != ParamOverrideType::TEXTURE || target.type != ResourceCopyTargetType::SHADER_RESOURCE ||
			    target.shader_type != L'p' || target.slot_expression)
				return;
			using Mode = ResourceCopyTargetEvaluationMode;
			if (target.evaluation_mode != Mode::RESOURCE_FORMAT && target.evaluation_mode != Mode::RESOURCE_WIDTH &&
			    target.evaluation_mode != Mode::RESOURCE_HEIGHT && target.evaluation_mode != Mode::RESOURCE_MIPS)
				return;
			if (std::ranges::any_of(inputs, [&](const auto *input) {
				const auto &other = input->texture_filter_target;
				return other.slot == target.slot && other.evaluation_mode == target.evaluation_mode;
			}))
				continue;
			if (inputs.size() == max_inputs)
				return;
			inputs.push_back(operand);
		}
	}
	// Resource-dependent rules must not read texture properties before the condition passes.
	if (inputs.empty() && shader_dependent && !condition.steps.empty()) {
		CommandListOperand *draw_type = nullptr;
		cache_condition = std::ranges::all_of(condition.steps, [&](const auto &step) {
			if (step.kind == ExpressionStep::Kind::VALUE || step.fast_op)
				return true;
			if (step.kind != ExpressionStep::Kind::CALL || !step.evaluatable->as_operand)
				return false;
			auto *operand = step.evaluatable->as_operand;
			if (operand->type == ParamOverrideType::DRAW_TYPE) {
				draw_type = operand;
				return true;
			}
			return operand->type == ParamOverrideType::SHADER && static_pixel_query(*operand);
		});
		if (cache_condition && draw_type)
			inputs.push_back(draw_type);
	}
	if (shader_dependent) {
		for (auto &rule : rules)
			rule.static_slots = std::ranges::all_of(rule.destinations, [](const Destination &dest) {
				if (!dest.expression)
					return true;
				return shader_predicate(*dest.expression) != nullptr;
			});
	}
	static std::atomic<uint64_t> next_id{1};
	id = next_id.fetch_add(1, std::memory_order_relaxed);
}

const TextureLayoutGroup::Rule *TextureLayoutGroup::select(CommandListState *state, std::span<uint8_t> *slots)
{
	if (!cache_condition && condition.evaluatable && !condition.evaluate(state))
		return nullptr;
	struct Entry {
		uint64_t id;
		uint64_t shader_hash;
		const ShaderBindings *bindings;
		unsigned control;
		float values[max_inputs];
		const Rule *rule;
		std::array<uint8_t, 16> slots;
	};
	static thread_local Entry entries[64]{};
	Entry *entry = nullptr;
	UINT64 shader_hash = 0;
	if (id && shader_dependent) {
		UINT64 hashes[5];
		state->mHackerContext->GetShaderHashes(hashes);
		shader_hash = hashes[4];
	}
	const auto *bindings = shader_dependent ? state->material_shader : nullptr;
	if (id && (!shader_dependent || shader_hash)) {
		float values[max_inputs];
		for (size_t i = 0; i < inputs.size(); ++i)
			values[i] = inputs[i]->evaluate(state);
		const auto bytes = inputs.size() * sizeof(float);
		entry = &entries[crc32c_hw(static_cast<uint32_t>(id ^ shader_hash), values, bytes) % std::size(entries)];
		const unsigned control = _mm_getcsr() & ~_MM_EXCEPT_MASK;
		if (entry->id == id && entry->shader_hash == shader_hash && entry->bindings == bindings &&
		    entry->control == control && !memcmp(values, entry->values, bytes)) {
			if (slots && entry->rule && entry->rule->static_slots)
				*slots = entry->slots;
			return entry->rule;
		}
		entry->id = id;
		entry->shader_hash = shader_hash;
		entry->bindings = bindings;
		entry->control = control;
		memcpy(entry->values, values, bytes);
	}
	const Rule *selected = nullptr;
	if (!cache_condition || condition.evaluate(state)) {
		const auto found = std::ranges::find_if(rules, [&](auto &rule) { return rule.match.evaluate(state) != 0; });
		if (found != rules.end())
			selected = &*found;
	}
	if (entry) {
		entry->rule = selected;
		if (selected && selected->static_slots) {
			entry->slots.fill(UINT8_MAX);
			if (slots)
				*slots = entry->slots;
		}
	}
	return selected;
}

namespace {
using Microsoft::WRL::ComPtr;
using View = ID3D11ShaderResourceView;

enum Role { Cutout = MaterialSlots::role_limit, Emission, ColorMask, Count };
static_assert(Count == std::numeric_limits<unsigned long>::digits);
constexpr std::wstring_view effect_names[] = { L"cutout", L"emission", L"color_mask" };
std::vector<std::wstring> texture_names;

class TextureRegistration {
	size_t initial_size = texture_names.size();
public:
	~TextureRegistration() { texture_names.resize(initial_size); }
	void commit() { initial_size = texture_names.size(); }

	int add(const std::wstring &name)
	{
		const int existing = MaterialTextureRole(name);
		if (existing >= 0)
			return existing;
		if (texture_names.size() == Cutout || name.empty() || name.ends_with(L"_slot") ||
		    std::ranges::find(effect_names, name) != std::end(effect_names) ||
		    !std::ranges::all_of(name, [](wchar_t c) { return iswalnum(c) || c == L'_'; }))
			return -1;
		texture_names.push_back(name);
		return static_cast<int>(texture_names.size() - 1);
	}
};

struct TexturePolicy {
	struct Selector {
		DXGI_FORMAT format;
		unsigned index;
	};
	std::vector<Selector> slots[Cutout];
	unsigned format_start;
	float bloom_falloff, signal_power;
	bool bloom_curve;

	bool add(const std::wstring &name, const std::wstring &value)
	{
		std::vector<Selector> choices;
		std::wistringstream input(value);
		for (;;) {
			std::wstring kind;
			unsigned index;
			if (!(input >> kind >> index) || index >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
				return false;
			auto format = DXGI_FORMAT_UNKNOWN;
			if (_wcsicmp(kind.c_str(), L"sampled")) {
				format = ParseFormatString(kind.c_str(), true);
				if (format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_FORCE_UINT)
					return false;
			}
			choices.push_back({format, index});
			input >> std::ws;
			if (input.eof())
				break;
			if (input.get() != L',')
				return false;
		}
		TextureRegistration roles;
		const int role = roles.add(name);
		if (role < 0)
			return false;
		slots[role] = std::move(choices);
		roles.commit();
		return true;
	}

	void resolve(CommandListState *state, const ShaderBindings &bindings, unsigned long pending, UINT *destinations) const
	{
		if (bindings.sampled.empty())
			return;
		const auto first = bindings.sampled.front();
		auto *cache = VkScopeMaterialMaps(bindings);
		std::bitset<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> known;
		int formats[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
		auto select = [&](Selector selector) -> UINT {
			if (selector.format == DXGI_FORMAT_UNKNOWN) {
				if (selector.index >= bindings.sampled.size())
					return UINT_MAX;
				const auto slot = bindings.sampled[selector.index];
				return bindings.resources[slot].dimension == D3D_SRV_DIMENSION_TEXTURE2D ? slot : UINT_MAX;
			}
			for (size_t i = format_start; i < bindings.sampled.size(); ++i) {
				const auto slot = bindings.sampled[i];
				const auto &resource = bindings.resources[slot];
				if (resource.set != bindings.resources[first].set)
					break;
				if (resource.dimension != D3D_SRV_DIMENSION_TEXTURE2D)
					continue;
				if (!known[slot]) {
					if (VkInDrawScope())
						formats[slot] = VkScopeOriginalPixelFormat(slot);
					else {
						ResourceCopyTarget target;
						target.type = ResourceCopyTargetType::SHADER_RESOURCE;
						target.shader_type = L'p';
						target.slot = slot;
						formats[slot] = static_cast<int>(target.GetResourceFormat(state));
					}
					known.set(slot);
				}
				if (formats[slot] == selector.format) {
					if (!selector.index)
						return slot;
					--selector.index;
				}
			}
			return UINT_MAX;
		};
		for (; pending; pending &= pending - 1) {
			const auto role = std::countr_zero(pending);
			if (cache && (cache->resolved & (1u << role))) {
				const auto slot = cache->slots[role];
				destinations[role] = slot == UINT8_MAX ? UINT_MAX : slot;
				continue;
			}
			for (auto choice : slots[role])
				if ((destinations[role] = select(choice)) != UINT_MAX)
					break;
			if (cache) {
				cache->slots[role] = static_cast<uint8_t>(destinations[role]);
				cache->resolved |= 1u << role;
			}
		}
	}
};
TexturePolicy policy;
bool material_aliases = false;
std::vector<ShaderRegexGroup *> alias_callbacks;
// The shim lock serializes draws. Nested draws inherit the outer bindings.
std::vector<ShaderRegexGroup *> active_callbacks;
const PixelMapPatch *effects[Count]{};
UINT material_param_start;
struct SampleOverride {
	const PixelMapPatch *patch = nullptr;
	uint32_t filter_hash = 0;
	bool used = false;
};

struct SampleFilter {
	CommandListExpression *condition, *match;
	const TextureLayoutGroup::Rule *rule;
	std::bitset<Count> roles;
};
std::vector<SampleFilter> sample_filters;
SampleOverride sample_overrides[2 * PixelMapPatch::sample_limit];

std::unordered_map<std::wstring, TextureLayout> layouts;

struct ResolvedMaterial {
	struct Binding {
		uint8_t role;
		uint8_t slot;
		int8_t sample;
	};
	Binding destinations[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
	UINT count = 0;
	float pass = 0;
	std::bitset<Count> active;

	void add(unsigned role, UINT slot, int8_t sample = -1)
	{
		destinations[count++] = { static_cast<uint8_t>(role), static_cast<uint8_t>(slot), sample };
		active[role] = true;
	}
};

struct MaterialTexture {
	bool optional = false;
	std::unique_ptr<ResourceCopyOperation> source;
	CommandListExpression slot;
};

struct EmissionSource {
	size_t index;
	UINT slot = UINT_MAX;
	UINT offset = UINT_MAX;
	CommandListExpression red, green, blue, brightness, hue, saturation, value, interpolate, response, damping, condition;

	HackerContext::EmissionState &get(HackerContext *context) const;
	bool read(CommandListState *state, HackerContext::EmissionState &sample, DirectX::XMFLOAT3 &rgb);
};

std::unordered_map<std::wstring, EmissionSource> sources;
uint64_t generation = 0;

HackerContext::EmissionState &EmissionSource::get(HackerContext *context) const
{
	if (context->emission_generation != generation) {
		context->emission_states.clear();
		context->emission_states.resize(sources.size());
		context->emission_generation = generation;
	}
	return context->emission_states[index];
}

EmissionSource *find_source(const std::wstring &value, const std::wstring *ini_namespace)
{
	std::wstring local;
	if (get_namespaced_section_name_lower(&value, ini_namespace, &local)) {
		auto found = sources.find(local);
		if (found != sources.end())
			return &found->second;
	}
	auto found = sources.find(value);
	return found != sources.end() ? &found->second : nullptr;
}

class EmissionCommand final : public CommandListCommand {
public:
	enum class Action { Capture, Clear, Expire };
	EmissionCommand(EmissionSource &source, Action action) : source(source), action(action) {}
	void run(CommandListState *state) override;
private:
	EmissionSource &source;
	Action action;
};

struct Material {
	EmissionSource *emission_source = nullptr;
	const PixelMapPatch *emission_patch = nullptr;
	int bloom_target = -1;
	CommandListExpression sync_brightness_only;
	MaterialTexture textures[Count];
	std::bitset<Count> roles;
	TextureLayout *layout = nullptr;
	CommandListExpression condition;
	CommandListExpression brightness, red, green, blue, threshold, blend, bloom_scale;
	CommandListExpression hue, saturation, value, interpolate;
	const PixelMapPatch *effect(unsigned role) const { return role == Emission ? emission_patch : effects[role]; }
	bool adjusts_hsv() const { return hue.evaluatable || saturation.evaluatable || value.evaluatable; }
	bool resolve(CommandListState *state, const ShaderBindings &bindings, ResolvedMaterial &result);
};

std::unordered_map<std::wstring, Material> materials;

class MaterialCommand final : public CommandListCommand {
public:
	MaterialCommand(Material *material, MaterialPart part) : material(material), part(part) {}
	void run(CommandListState *state) override;
private:
	Material *material;
	MaterialPart part;
};

ShimContext *shim_context(ID3D11DeviceContext1 *context)
{
	return dx12_shim && context == dx12_shim->shim_context ? dx12_shim->shim_context : nullptr;
}

bool EmissionSource::read(CommandListState *state, HackerContext::EmissionState &sample, DirectX::XMFLOAT3 &rgb)
{
	if (slot == UINT_MAX) {
		rgb = {red.evaluate(state), green.evaluate(state), blue.evaluate(state)};
		return true;
	}
	auto *device = state->mOrigContext1;
	if (auto *shim = shim_context(device)) {
		if (!VkInDrawScope())
			return shim->ReadGameConstant(DX12_STAGE_PS, slot, offset, &rgb, sizeof(rgb));
		const auto &stage = shim->mState->stages[DX12_STAGE_PS];
		return !(stage.cb_unbound & (1u << slot)) && (!stage.cbs[slot] || stage.cbs[slot] == VkScopeConstantBuffer(DX12_STAGE_PS, slot)) &&
			VkScopeReadConstant(DX12_STAGE_PS, slot, offset, &rgb, sizeof(rgb), false);
	}

	// Queue one read per frame on D3D11. Only consume a completed copy from a previous frame.
	const auto frame = G->frame_no.load(std::memory_order_relaxed);
	if (sample.queued_frame == frame || device->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return false;
	sample.queued_frame = frame;
	bool ready = false;
	if (sample.pending_offset != UINT_MAX) {
		D3D11_MAPPED_SUBRESOURCE mapped;
		auto hr = device->Map(sample.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
			return false;
		if (SUCCEEDED(hr)) {
			memcpy(&rgb, static_cast<const BYTE*>(mapped.pData) + sample.pending_offset, sizeof(rgb));
			device->Unmap(sample.staging.Get(), 0);
			ready = true;
		}
		sample.pending_offset = UINT_MAX;
	}

	ComPtr<ID3D11Buffer> buffer;
	UINT first = 0, count = 0;
	device->PSGetConstantBuffers1(slot, 1, &buffer, &first, &count);
	if (!buffer || offset / 16 >= count)
		return ready;
	D3D11_BUFFER_DESC desc;
	buffer->GetDesc(&desc);
	UINT64 start = UINT64(first) * 16 + offset;
	if (start + sizeof(rgb) > desc.ByteWidth || desc.ByteWidth > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16)
		return ready;
	if (sample.staging) {
		D3D11_BUFFER_DESC cached;
		sample.staging->GetDesc(&cached);
		if (cached.ByteWidth != desc.ByteWidth)
			sample.staging.Reset();
	}
	if (!sample.staging) {
		D3D11_BUFFER_DESC staging{desc.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
		if (FAILED(state->mOrigDevice1->CreateBuffer(&staging, nullptr, &sample.staging)))
			return ready;
	}
	device->CopyResource(sample.staging.Get(), buffer.Get());
	sample.pending_offset = static_cast<UINT>(start);
	return ready;
}

void EmissionCommand::run(CommandListState *state)
{
	using namespace DirectX;
	if (!state->mHackerContext || (action == Action::Capture && !state->mHackerContext->InDrawCommandLists(state->call_info)))
		return;
	auto &sample = source.get(state->mHackerContext);
	const auto frame = G->frame_no.load(std::memory_order_relaxed);
	if (action != Action::Capture) {
		if (action == Action::Expire && (frame - sample.captured_frame <= 1 || (sample.pending_offset != UINT_MAX && frame - sample.queued_frame <= 1)))
			return;
		sample.color = {};
		sample.pending_offset = UINT_MAX;
		return;
	}
	if (source.condition.evaluatable && !source.condition.evaluate(state))
		return;
	XMFLOAT3 rgb;
	if (!source.read(state, sample, rgb) || !(rgb.x >= 0 && rgb.y >= 0 && rgb.z >= 0))
		return;
	auto input = XMLoadFloat3(&rgb);
	float length = XMVectorGetX(XMVector3Length(input));
	float strength = length * (source.brightness.evaluatable ? source.brightness.evaluate(state) : 1.f);
	float response = source.response.evaluatable ? source.response.evaluate(state) : 1.f;
	float damping = source.damping.evaluatable ? source.damping.evaluate(state) : 1.f;
	if (!(strength >= 0 && std::isfinite(strength) && response >= 0 && response <= 1 && damping >= 0 && damping <= 1))
		return;
	auto normalized = length > 0 ? XMVectorScale(input, 1.f / length) : XMVectorZero();
	if (source.hue.evaluatable || source.saturation.evaluatable || source.value.evaluatable) {
		XMFLOAT3 hsv;
		XMStoreFloat3(&hsv, XMColorRGBToHSV(normalized));
		const float weight = source.interpolate.evaluatable ? source.interpolate.evaluate(state) : 1.f;
		if (source.hue.evaluatable)
			hsv.x += source.hue.evaluate(state) * weight / 360.f;
		if (source.saturation.evaluatable)
			hsv.y += source.saturation.evaluate(state) * weight / 100.f;
		if (source.value.evaluatable)
			hsv.z += source.value.evaluate(state) * weight / 100.f;
		if (!std::isfinite(hsv.x) || !std::isfinite(hsv.y) || !std::isfinite(hsv.z))
			return;
		hsv.x -= std::floor(hsv.x);
		normalized = XMColorHSVToRGB(XMVectorSaturate(XMLoadFloat3(&hsv)));
	}
	auto next = XMVectorSetW(XMVectorScale(normalized, strength), strength);
	XMStoreFloat4(&sample.color, XMVectorLerp(XMLoadFloat4(&sample.color), next, response));
	sample.color.w *= damping;
	sample.captured_frame = frame;
}

void set_texture(HackerContext *context, ID3D11DeviceContext1 *device, UINT slot, View *view, bool command_bound)
{
	if (context->IsDx12ShimContext())
		device->PSSetShaderResources(slot, 1, &view);
	else {
		context->mSlotCache.SetShaderResources(device, L'p', slot, 1, &view);
		context->NoteCommandListSrv(L'p', slot, command_bound);
	}
}

void get_texture(HackerContext *context, ID3D11DeviceContext1 *device, UINT slot, View **view)
{
	if (context->IsDx12ShimContext())
		device->PSGetShaderResources(slot, 1, view);
	else
		context->mSlotCache.GetShaderResources(device, L'p', slot, 1, view);
}

static bool available_patch(CommandListState *state, const ShaderBindings &bindings, const PixelMapPatch *patch)
{
	if (!patch || bindings.resources[patch->mask].type != ShaderResourceType::NONE ||
	    bindings.resources[patch->ini].type != ShaderResourceType::NONE)
		return false;
	if (auto *shim = shim_context(state->mOrigContext1))
		return !shim->mState->stages[DX12_STAGE_PS].srvs[patch->mask];
	return !state->mHackerContext->IsCommandListSrv(L'p', patch->mask);
}

bool Material::resolve(CommandListState *state, const ShaderBindings &bindings, ResolvedMaterial &result)
{
	if (condition.evaluatable && !condition.evaluate(state))
		return false;
	auto pending = roles.to_ulong() & (layout ? (~0ul << Cutout) : ~0ul);
	std::bitset<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> assigned;
	if (layout && !layout->bound_pass(state)) {
		std::span<uint8_t> slot_cache;
		const auto *rule = layout->select(state, &slot_cache);
		if (!rule)
			return false;
		result.pass = rule->pass();
		std::bitset<2 * PixelMapPatch::sample_limit> selected;
		auto add_sample = [&](const TextureLayoutGroup::Rule &selected_rule, const TextureLayoutGroup::Destination &destination) {
			if (!textures[destination.role].source)
				return true;
			const auto selector = selected_rule.resolve(destination, state, slot_cache);
			if (selector == UINT_MAX)
				return false;
			const auto *patch = sample_overrides[selector].patch;
			if (!available_patch(state, bindings, patch))
				return false;
			auto index = patch->sample_index;
			if (patch->bias_only) {
				unsigned biased = 0;
				for (index = 0; index < bindings.samples.size(); ++index)
					if (bindings.samples[index].biased && biased++ == patch->sample_index)
						break;
			}
			if (index >= bindings.samples.size())
				return false;
			const auto key = index < PixelMapPatch::sample_limit ? index : PixelMapPatch::sample_limit + patch->sample_index;
			if (selected[key])
				return false;
			selected.set(key);
			result.add(destination.role, patch->mask, static_cast<int8_t>(selector));
			return true;
		};
		for (const auto &destination : rule->destinations) {
			if (destination.sample) {
				if (!add_sample(*rule, destination))
					return false;
				continue;
			}
			// A local slot replaces all physical destinations for this role on matching passes.
			if (textures[destination.role].slot.evaluatable) {
				pending |= 1ul << destination.role;
				continue;
			}
			const auto slot = rule->resolve(destination, state, slot_cache);
			if (slot == UINT_MAX || assigned[slot] || bindings.resources[slot].dimension != D3D_SRV_DIMENSION_TEXTURE2D)
				return false;
			assigned.set(slot);
			if (textures[destination.role].source)
				result.add(destination.role, slot);
		}
		for (auto &group : std::span(layout->groups).subspan(layout->base_count)) {
			if ((roles & group.supplemental_roles).none())
				continue;
			slot_cache = {};
			if (const auto *extra = group.select(state, &slot_cache))
				for (const auto &destination : extra->destinations)
					if (!add_sample(*extra, destination))
						return false;
		}
	}
	UINT slots[Count];
	unsigned long automatic = 0;
	for (auto remaining = pending; remaining; remaining &= remaining - 1) {
		const auto i = std::countr_zero(remaining);
		slots[i] = UINT_MAX;
		auto &texture = textures[i];
		if (i >= Cutout) {
			auto *patch = effect(i);
			if (!available_patch(state, bindings, patch))
				return false;
			slots[i] = patch->mask;
			continue;
		}
		if (!texture.slot.evaluatable) {
			automatic |= 1ul << i;
			continue;
		}
		const float value = texture.slot.evaluate(state);
		if (value == -1.f)
			continue;
		if (!(value >= 0 && value < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT && std::floor(value) == value))
			return false;
		slots[i] = static_cast<UINT>(value);
	}
	if (automatic)
		policy.resolve(state, bindings, automatic, slots);
	for (auto remaining = pending; remaining; remaining &= remaining - 1) {
		const auto i = std::countr_zero(remaining);
		if (slots[i] == UINT_MAX && (textures[i].slot.evaluatable || textures[i].optional))
			continue;
		const auto slot = slots[i];
		if (slot == UINT_MAX || (i < Cutout && bindings.resources[slot].dimension != D3D_SRV_DIMENSION_TEXTURE2D) ||
		    assigned[slot])
			return false;
		assigned.set(slot);
		if (textures[i].source)
			result.add(i, slot);
	}
	return true;
}

void MaterialCommand::run(CommandListState *state)
{
	auto *context = state->mHackerContext;
	if (!context->InDrawCommandLists(state->call_info))
		return;
	context->RestoreMaterial(state, part);
	invalidate_resolved_resources(state);
	if (!material)
		return;
	const auto *bindings = ResolvePixelShaderBindings(state);
	ResolvedMaterial resolved;
	state->material_shader = bindings;
	if (!bindings || !material->resolve(state, *bindings, resolved)) {
		state->material_shader = nullptr;
		return;
	}
	DirectX::XMFLOAT4 color{}, shift{}, bloom{}, signal{};
	if (resolved.active[Emission] && material->emission_source) {
		signal = material->emission_source->get(context).color;
		resolved.active[Emission] = signal.x || signal.y || signal.z;
	}
	float threshold = 1.f;
	if (resolved.active[Emission]) {
		float brightness = material->brightness.evaluatable ? material->brightness.evaluate(state) : 1.f;
		const float blend = material->blend.evaluatable ? material->blend.evaluate(state) : 0.f;
		if (blend != 0.f && blend != 1.f && blend != 2.f) {
			state->material_shader = nullptr;
			return;
		}
		if (material->emission_source) {
			const double power = static_cast<double>(policy.signal_power) * signal.w * signal.w;
			if (power && brightness != 1.f)
				brightness = static_cast<float>(signal.w * std::log1p(power * brightness * brightness) / std::log1p(power));
			else
				brightness *= signal.w;
			const float peak = (std::max)({1.f, signal.x, signal.y, signal.z});
			signal.x /= peak;
			signal.y /= peak;
			signal.z /= peak;
			signal.w = material->sync_brightness_only.evaluatable && material->sync_brightness_only.evaluate(state)
				? 0.f : blend ? 2.f : 1.f;
		}
		const float red = material->red.evaluatable ? material->red.evaluate(state) : 1.f;
		const float green = material->green.evaluatable ? material->green.evaluate(state) : 1.f;
		const float blue = material->blue.evaluatable ? material->blue.evaluate(state) : 1.f;
		color = {1.f + blend, brightness * red, brightness * green, brightness * blue};
		if (material->emission_patch->bloom_target >= 0) {
			const float scale = material->bloom_scale.evaluatable ? material->bloom_scale.evaluate(state)
				: policy.bloom_curve ? 1.f + std::exp2(-policy.bloom_falloff * brightness) : 1.f;
			bloom = {scale * red, scale * green, scale * blue, scale * brightness};
		}
	}
	if ((resolved.active[Emission] || resolved.active[ColorMask]) && material->adjusts_hsv()) {
		const float weight = material->interpolate.evaluatable ? material->interpolate.evaluate(state) : 1.f;
		if (material->hue.evaluatable)
			shift.x = material->hue.evaluate(state) * weight / 360.f;
		if (material->saturation.evaluatable)
			shift.y = material->saturation.evaluate(state) * weight / 100.f;
		if (material->value.evaluatable)
			shift.z = material->value.evaluate(state) * weight / 100.f;
		shift.w = (shift.x || shift.y || shift.z) ? 1.f : 0.f;
	}
	if (material->threshold.evaluatable)
		threshold = material->threshold.evaluate(state);
	state->material_shader = nullptr;
	if (!(threshold >= 0 && threshold <= 1) || (resolved.active[Emission] &&
	    (!std::isfinite(color.y) || !std::isfinite(color.z) || !std::isfinite(color.w) ||
	     !std::isfinite(bloom.x) || !std::isfinite(bloom.y) || !std::isfinite(bloom.z) || !std::isfinite(bloom.w))) ||
	    !std::isfinite(shift.x) || !std::isfinite(shift.y) || !std::isfinite(shift.z))
		return;

	ComPtr<View> replacements[Count];
	for (auto remaining = resolved.active.to_ulong(); remaining; remaining &= remaining - 1) {
		const auto i = std::countr_zero(remaining);
		DeferredBinding binding;
		material->textures[i].source->RunWithBinding(state, &binding);
		if (!binding.resource && !binding.view && material->textures[i].optional)
			continue;
		if (binding.resource)
			binding.resource->Release();
		if (!binding.view)
			return;
		replacements[i].Attach(static_cast<View*>(binding.view));
		D3D11_SHADER_RESOURCE_VIEW_DESC desc;
		replacements[i]->GetDesc(&desc);
		if (desc.ViewDimension != D3D_SRV_DIMENSION_TEXTURE2D)
			return;
	}
	auto *device = state->mOrigContext1;
	auto *shim = shim_context(device);
	for (auto [role, slot, sample] : std::span(resolved.destinations, resolved.count)) {
		if (!replacements[role])
			continue;
		auto &saved = (role == ColorMask ? context->color_slots :
			role >= Cutout ? context->effect_slots : context->material_slots).emplace_back();
		saved.slot = slot;
		saved.role = role;
		if (sample >= 0) {
			saved.param_index = sample_overrides[sample].patch->index;
			context->MaterialParam(saved.param_index).x = saved.activation = 1.f;
			state->update_params = true;
		} else if (role >= Cutout) {
			const auto &patch = *material->effect(role);
			saved.param_index = patch.index;
			auto &params = context->MaterialParam(patch.index);
			params = role == ColorMask ? shift : role == Emission ? color : DirectX::XMFLOAT4{patch.id, threshold, 0.f, 0.f};
			saved.activation = role == ColorMask ? params.w : params.x;
			if (patch.hsv)
				context->MaterialParam(patch.index + 1) = shift;
			if (patch.bloom_target >= 0)
				context->MaterialParam(patch.bloom_index()) = bloom;
			if (patch.signal)
				context->MaterialParam(patch.signal_index()) = signal;
			state->update_params = true;
		}
		saved.replacement = replacements[role];
		saved.command_bound = context->IsCommandListSrv(L'p', slot);
		if (shim) {
			const auto &stage = shim->mState->stages[DX12_STAGE_PS];
			saved.previous = stage.srvs[slot];
			saved.inherited = !saved.previous && !(stage.srv_unbound[slot / 32] & (1u << (slot % 32)));
		} else {
			get_texture(context, device, slot, saved.previous.GetAddressOf());
		}
		set_texture(context, device, slot, saved.replacement.Get(), true);
	}
	if (resolved.pass && !context->material_slots.empty() && (part == MaterialPart::Textures || part == MaterialPart::All))
		context->material_selection = {material->layout, bindings, resolved.pass};
	invalidate_resolved_resources(state);
}
}

DirectX::XMFLOAT4 &HackerContext::MaterialParam(UINT index)
{
	// The shim reads IniParams directly. D3D11 contexts can record different draws concurrently.
	if (IsDx12ShimContext())
		return G->iniParams[index];
	if (material_params.empty())
		material_params.resize(G->iniParams.size() - material_param_start);
	return material_params[index - material_param_start];
}

void HackerContext::UpdateMaterialBindings(CommandListState *state, UINT first, UINT count, View *const *views)
{
	// D3D11 keeps the patched shader bound even when a command replaces its private SRV.
	for (const auto *slots : { &effect_slots, &color_slots, &material_slots }) {
		for (const auto &saved : *slots) {
			const UINT offset = saved.slot - first;
			if (saved.param_index == UINT_MAX || offset >= count)
				continue;
			auto &params = MaterialParam(saved.param_index);
			auto &activation = saved.role == ColorMask ? params.w : params.x;
			const float value = views[offset] == saved.replacement.Get() ? saved.activation : 0.f;
			if (activation != value) {
				activation = value;
				state->update_params = true;
			}
		}
	}
}

void HackerContext::RestoreMaterial(CommandListState *state, MaterialPart part)
{
	if (part == MaterialPart::All) {
		if (!material_slots.empty())
			RestoreMaterial(state, MaterialPart::Textures);
		if (!effect_slots.empty())
			RestoreMaterial(state, MaterialPart::Effects);
		if (!color_slots.empty())
			RestoreMaterial(state, MaterialPart::Color);
		return;
	}
	auto &slots = part == MaterialPart::Color ? color_slots : part == MaterialPart::Effects ? effect_slots : material_slots;
	if (slots.empty())
		return;
	auto *device = GetPassThroughOrigContext1();
	auto *shim = shim_context(device);
	bool reset_params = false;
	for (auto &saved : slots) {
		const UINT slot = saved.slot;
		if (saved.param_index != UINT_MAX) {
			MaterialParam(saved.param_index) = {};
			reset_params = true;
		}
		// A later explicit ps-t assignment owns the slot until the mod restores it.
		if (shim) {
			if (shim->mState->stages[DX12_STAGE_PS].srvs[slot] != saved.replacement.Get())
				continue;
		} else {
			ComPtr<View> current;
			get_texture(this, device, slot, current.GetAddressOf());
			if (current.Get() != saved.replacement.Get())
				continue;
		}
		set_texture(this, device, slot, saved.previous.Get(), saved.command_bound);
		if (saved.inherited)
			shim->mState->stages[DX12_STAGE_PS].srv_unbound[slot / 32] &= ~(1u << (slot % 32));
	}
	slots.clear();
	if (part == MaterialPart::Textures)
		material_selection = {};
	if (material_slots.empty() && effect_slots.empty() && color_slots.empty())
		material_params.clear();
	if (reset_params) {
		if (state)
			state->update_params = true;
		else
			FlushIniParams();
	}
}

MaterialSlots ActiveMaterialSlots(const ShimStageState &pixel)
{
	MaterialSlots active;
	if (!material_effects && !material_aliases)
		return active;
	auto *context = dx12_shim->hacker_context;
	const auto &selection = context->material_selection;
	const auto *layout = selection.layout;
	const bool project = material_aliases && layout && layout->has_aliases && selection.shader == context->Dx12CurrentShaderBindings(L'p');
	if (!material_effects && !project)
		return active;
	std::array<uint8_t, MaterialSlots::role_limit> physical_slots;
	unsigned bound = 0, repeated = 0;
	for (const auto *slots : { &context->effect_slots, &context->color_slots, &context->material_slots }) {
		for (const auto &saved : *slots) {
			if (pixel.srvs[saved.slot] != saved.replacement.Get())
				continue;
			if (saved.param_index != UINT_MAX) {
				active.include(saved.slot);
			} else if (project && layout->aliases[saved.role].lane) {
				const auto bit = 1u << saved.role;
				repeated |= bound & bit;
				bound |= bit;
				physical_slots[saved.role] = static_cast<uint8_t>(saved.slot);
			}
		}
	}
	for (auto roles = bound & ~repeated; roles; roles &= roles - 1) {
		const auto role = std::countr_zero(roles);
		const auto alias = layout->aliases[role];
		if (selection.shader->resources[alias.slot].type == ShaderResourceType::NONE && !pixel.srvs[alias.slot])
			active.projections[active.count++] = {physical_slots[role], alias.slot, alias.lane};
	}
	return active;
}

bool MaterialCallbacksPending()
{
	if (alias_callbacks.empty() || !active_callbacks.empty())
		return false;
	const auto *layout = dx12_shim->hacker_context->material_selection.layout;
	const auto &pixel = dx12_shim->shim_context->mState->stages[DX12_STAGE_PS];
	return layout && layout->has_aliases && !pixel.shader && !pixel.shader_unbound;
}

float MaterialCallbackFilter()
{
	for (const auto *group : active_callbacks)
		if (group->filter_index != FLT_MAX)
			return group->filter_index;
	return active_callbacks.empty() ? FLT_MAX : 1.f;
}

void MaterialDrawCallbacks::compile(std::vector<ShaderRegexGroup*> &commands, std::span<const std::wstring> base,
		std::span<const std::wstring> matched)
{
	ShaderStats::callback_plans.add();
	commands.clear();
	// The base matches already run through the shader's permanent links.
	for (auto *group : alias_callbacks)
		if (std::ranges::contains(matched, group->ini_section) && !std::ranges::contains(base, group->ini_section))
			commands.push_back(group);
}

void MaterialDrawCallbacks::run(DrawCallInfo &info, const std::vector<ShaderRegexGroup*> &commands)
{
	if (commands.empty())
		return;
	active_callbacks = commands;
	call = &info;
	for (auto *group : active_callbacks)
		RunCommandListInScope(dx12_shim->hacker_device, dx12_shim->hacker_context, &group->command_list, call, false);
}

MaterialDrawCallbacks::~MaterialDrawCallbacks()
{
	if (!call)
		return;
	for (auto *group : active_callbacks)
		RunCommandListInScope(dx12_shim->hacker_device, dx12_shim->hacker_context, &group->post_command_list, call, true);
	active_callbacks.clear();
}

void ResetMaterials(const IniSectionMap &settings)
{
	materials.clear();
	alias_callbacks.clear();
	texture_names.clear();
	policy = {};
	sources.clear();
	++generation;
	sample_filters.clear();
	layouts.clear();
	std::ranges::fill(effects, nullptr);
	for (auto &sample : sample_overrides)
		sample = {};
	material_effects = false;

	if (GetIniBool(L"TexturePolicy", L"automatic_slots", true, nullptr)) {
		policy.format_start = GetIniInt(L"TexturePolicy", L"format_start", 0, nullptr);
		if (policy.format_start >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
			LogWarning("Invalid [TexturePolicy] format_start, format selectors disabled\n");
		for (const auto &[key, value] : settings) {
			auto name = key;
			std::ranges::transform(name, name.begin(), ::towlower);
			if (name.starts_with(L"slot.") && !policy.add(name.substr(5), value))
				LogWarningW(L"Invalid [TexturePolicy] selector: %ls = %ls\n", key.c_str(), value.c_str());
		}
	}
	policy.bloom_falloff = GetIniFloat(L"TexturePolicy", L"bloom_falloff", 0.f, &policy.bloom_curve);
	policy.signal_power = GetIniFloat(L"TexturePolicy", L"signal_power", 0.f, nullptr);
}

int MaterialTextureRole(std::wstring_view name)
{
	const auto found = std::ranges::find(texture_names, name);
	return found != texture_names.end() ? static_cast<int>(found - texture_names.begin()) : -1;
}

TextureLayout *FindTextureLayout(const std::wstring &name, const std::wstring *ini_namespace)
{
	std::wstring local;
	if (ini_namespace && get_namespaced_section_name_lower(&name, ini_namespace, &local)) {
		auto found = layouts.find(local);
		if (found != layouts.end())
			return &found->second;
	}
	auto found = layouts.find(name);
	return found != layouts.end() ? &found->second : nullptr;
}

float MaterialPass(TextureLayout *layout, CommandListState *state)
{
	const auto *previous = state->material_shader;
	if (!previous)
		state->material_shader = ResolvePixelShaderBindings(state);
	float pass = layout->bound_pass(state);
	if (!pass && state->material_shader) {
		if (const auto *rule = layout->select(state))
			pass = rule->pass();
	}
	state->material_shader = previous;
	return pass;
}

bool ParseTextureLayout(const std::wstring &id)
{
	TextureRegistration roles;
	IniSectionVector *lines;
	GetIniSection(&lines, id.c_str());
	TextureLayout layout;
	layout.groups.emplace_back();
	CommandListScope scope;
	scope.emplace_front();
	for (const auto &line : *lines) {
		auto key = line.first, value = line.second;
		std::ranges::transform(key, key.begin(), ascii_tolower);
		std::ranges::transform(value, value.begin(), ::towlower);
		auto &rules = layout.groups.back().rules;
		if (key.starts_with(L"alias.")) {
			const auto role = roles.add(key.substr(6));
			const auto operand = to_utf8(value);
			const auto slot = DxbcAssembly::binding(operand, 't', D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
			const auto lane = DxbcAssembly::swizzle(operand);
			if (role < 0 || layout.aliases[role].lane || !slot || lane.size() != 1 ||
			    !std::string_view("xyzw").contains(lane) ||
			    std::ranges::any_of(layout.aliases, [&](auto alias) { return alias.lane && alias.slot == *slot; }))
				return false;
			layout.aliases[role] = {static_cast<uint8_t>(*slot), lane.front()};
			layout.has_aliases = true;
		} else if (key == L"condition" || key == L"supplement" || key == L"match") {
			if (!rules.empty() && rules.back().destinations.empty())
				return false;
			if (key != L"match") {
				if (key == L"supplement") {
					if (rules.empty())
						return false;
					if (!layout.base_count)
						layout.base_count = layout.groups.size();
				} else if (layout.base_count)
					return false;
				auto &group = rules.empty() ? layout.groups.back() : layout.groups.emplace_back();
				if (group.condition.evaluatable || !group.condition.parse(&value, &line.ini_namespace, &scope))
					return false;
				group.condition_hash = crc32c_hw(0, value.data(), value.size() * sizeof(wchar_t));
			} else {
				auto &rule = rules.emplace_back();
				if (!rule.match.parse(&value, &line.ini_namespace, &scope))
					return false;
				rule.filter_hash = crc32c_hw(layout.groups.back().condition_hash, value.data(), value.size() * sizeof(wchar_t));
			}
		} else if (key == L"sample_range") {
			if (rules.empty() || !rules.back().destinations.empty())
				return false;
			auto &rule = rules.back();
			std::wistringstream range(value);
			wchar_t separator;
			if (!(range >> rule.first_sample >> separator >> rule.last_sample) || separator != L',' ||
			    !range.eof() || rule.first_sample > rule.last_sample || rule.last_sample >= PixelMapPatch::sample_limit)
				return false;
		} else if (key == L"filter_index") {
			if (layout.base_count || rules.empty() || rules.back().filter_index)
				return false;
			auto &filter = rules.back().filter_index;
			if (!TryParseFloatLiteral(value, filter) || !std::isfinite(filter) || filter <= 0.f)
				return false;
		} else {
			ResourceCopyTarget target;
			const int role = roles.add(value);
			if (rules.empty() || role < 0)
				return false;
			auto &destinations = rules.back().destinations;
			const bool biased = key.starts_with(L"ps-bias");
			if (biased || key.starts_with(L"ps-sample")) {
				const auto suffix = key.substr(biased ? 7 : 9);
				unsigned selector = biased ? 0 : PixelMapPatch::sample_limit;
				auto hash = rules.back().filter_hash;
				std::unique_ptr<CommandListExpression> expression;
				if (suffix.starts_with(L"[") && suffix.ends_with(L"]")) {
					const auto index = suffix.substr(1, suffix.size() - 2);
					expression = std::make_unique<CommandListExpression>();
					if (!expression->parse(&index, &line.ini_namespace, &scope) || !shader_predicate(*expression))
						return false;
					hash = crc32c_hw(hash, key.data(), key.size() * sizeof(wchar_t));
					const unsigned range[] = {rules.back().first_sample, rules.back().last_sample};
					hash = crc32c_hw(hash, range, sizeof(range));
				} else {
					wchar_t *end;
					const auto index = wcstoul(suffix.c_str(), &end, 10);
					if (suffix.empty() || !iswdigit(suffix.front()) || *end || index >= PixelMapPatch::sample_limit)
						return false;
					selector += index;
					if (std::ranges::any_of(destinations, [&](const auto &d) { return d.sample && !d.expression && d.slot == selector; }))
						return false;
				}
				destinations.push_back({ static_cast<uint8_t>(role), static_cast<uint8_t>(selector), std::move(expression), true, hash });
				if (layout.base_count)
					layout.groups.back().supplemental_roles.set(role);
				continue;
			}
			if (layout.base_count)
				return false;
			if (!key.starts_with(L"ps-t") ||
			    !target.ParseTarget(key.c_str(), false, &line.ini_namespace, &scope) ||
			    target.type != ResourceCopyTargetType::SHADER_RESOURCE ||
			    target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
				return false;
			if (!target.slot_expression && std::ranges::any_of(destinations, [&](const auto &d) {
				return !d.sample && !d.expression && d.slot == target.slot;
			}))
				return false;
			destinations.push_back({ static_cast<uint8_t>(role), static_cast<uint8_t>(target.slot), std::move(target.slot_expression) });
		}
	}
	if (!layout.base_count)
		layout.base_count = layout.groups.size();
	const auto &last = layout.groups.back().rules;
	if (last.empty() || last.back().destinations.empty())
		return false;
	auto name = id;
	std::ranges::transform(name, name.begin(), ::towlower);
	for (auto &group : layout.groups)
		group.compile();
	layouts.emplace(std::move(name), std::move(layout));
	roles.commit();
	return true;
}

bool ParseEmissionSource(const std::wstring &id)
{
	IniSectionVector *lines;
	GetIniSection(&lines, id.c_str());
	EmissionSource source;
	source.index = sources.size();
	CommandListScope scope;
	scope.emplace_front();
	for (const auto &line : *lines) {
		auto key = line.first, value = line.second;
		std::ranges::transform(key, key.begin(), ascii_tolower);
		std::ranges::transform(value, value.begin(), ::towlower);
		if (key == L"constant") {
			ResourceCopyTarget target;
			if (source.slot != UINT_MAX || !value.starts_with(L"ps-cb") ||
			    !target.ParseTarget(value.c_str(), true, &line.ini_namespace, &scope) || target.slot_expression ||
			    target.type != ResourceCopyTargetType::CONSTANT_BUFFER || target.slot >= SHIM_CBV_SLOTS ||
			    target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
				return false;
			source.slot = target.slot;
			continue;
		}
		if (key == L"vector") {
			wchar_t *end;
			auto index = wcstoul(value.c_str(), &end, 10);
			if (source.offset != UINT_MAX || value.empty() || *end || index >= D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT)
				return false;
			source.offset = index * 16;
			continue;
		}
		CommandListExpression *expression = nullptr;
		if (key == L"condition") expression = &source.condition;
		if (key == L"red") expression = &source.red;
		if (key == L"green") expression = &source.green;
		if (key == L"blue") expression = &source.blue;
		if (key == L"brightness") expression = &source.brightness;
		if (key == L"hue") expression = &source.hue;
		if (key == L"saturation") expression = &source.saturation;
		if (key == L"value") expression = &source.value;
		if (key == L"interpolate") expression = &source.interpolate;
		if (key == L"response") expression = &source.response;
		if (key == L"damping") expression = &source.damping;
		if (!expression || expression->evaluatable || !expression->parse(&value, &line.ini_namespace, &scope))
			return false;
	}
	if (source.slot == UINT_MAX) {
		if (source.offset != UINT_MAX || !source.red.evaluatable || !source.green.evaluatable || !source.blue.evaluatable)
			return false;
	} else if (source.offset == UINT_MAX || source.red.evaluatable || source.green.evaluatable || source.blue.evaluatable)
		return false;
	auto name = id;
	std::ranges::transform(name, name.begin(), ::towlower);
	sources.emplace(std::move(name), std::move(source));
	return true;
}

struct MaterialRegistration {
	TextureRegistration roles;
	std::vector<CustomResource *> resources;

	bool parse(const std::wstring &id, const IniSectionVector &lines, Material &material);
	bool commit();
};

bool MaterialRegistration::parse(const std::wstring &id, const IniSectionVector &lines, Material &material)
{
	if (lines.empty())
		return false;
	CommandListScope scope;
	scope.emplace_front();
	for (const auto &line : lines) {
		auto key = line.first, value = line.second;
		std::ranges::transform(key, key.begin(), ascii_tolower);
		std::ranges::transform(value, value.begin(), ::towlower);
		if (key == L"emission_source") {
			if (material.emission_source || !(material.emission_source = find_source(value, &line.ini_namespace)))
				return false;
			continue;
		}
		if (key == L"layout") {
			if (material.layout || !(material.layout = FindTextureLayout(value, &line.ini_namespace)))
				return false;
			continue;
		}
		if (key == L"bloom_target") {
			if (material.bloom_target >= 0 || value.size() != 1 || value[0] < L'0' || value[0] > L'7')
				return false;
			material.bloom_target = value[0] - L'0';
			continue;
		}
		CommandListExpression *expression = nullptr;
		if (key == L"condition") expression = &material.condition;
		if (key == L"brightness") expression = &material.brightness;
		if (key == L"sync_brightness_only") expression = &material.sync_brightness_only;
		if (key == L"emission_blend") expression = &material.blend;
		if (key == L"bloom_scale") expression = &material.bloom_scale;
		if (key == L"emission_r") expression = &material.red;
		if (key == L"emission_g") expression = &material.green;
		if (key == L"emission_b") expression = &material.blue;
		if (key == L"cutout_threshold") expression = &material.threshold;
		if (key == L"hue") expression = &material.hue;
		if (key == L"saturation") expression = &material.saturation;
		if (key == L"value") expression = &material.value;
		if (key == L"interpolate") expression = &material.interpolate;
		if (expression) {
			if (expression->evaluatable || !expression->parse(&value, &line.ini_namespace, &scope))
				return false;
			continue;
		}
		const bool slot = key.ends_with(L"_slot");
		if (slot)
			key.resize(key.size() - 5);
		const auto effect = std::ranges::find(effect_names, key);
		const int role = effect == std::end(effect_names) ? roles.add(key)
			: Cutout + static_cast<int>(effect - effect_names);
		if (role < 0)
			return false;
		auto &texture = material.textures[role];
		if (slot) {
			if (texture.slot.evaluatable || !texture.slot.parse(&value, &line.ini_namespace, &scope))
				return false;
			continue;
		}
		if (texture.source)
			return false;
		constexpr std::wstring_view optional = L" optional";
		if (value.ends_with(optional)) {
			if (role >= Cutout)
				return false;
			texture.optional = true;
			value.resize(value.size() - optional.size());
			value.resize(value.find_last_not_of(L" \t") + 1);
		}
		auto copy = std::make_unique<ResourceCopyOperation>();
		if (!copy->src.ParseTarget(value.c_str(), true, &line.ini_namespace, &scope) ||
		    copy->src.type != ResourceCopyTargetType::CUSTOM_RESOURCE ||
		    copy->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
			return false;
		auto *resource = copy->src.GetCustomResource(nullptr, true);
		if (!resource || resource->override_type == CustomResourceType::SAMPLER_STATE ||
		    (resource->bind_flags & D3D11_BIND_CONSTANT_BUFFER))
			return false;
		resources.push_back(resource);
		copy->dst.type = ResourceCopyTargetType::SHADER_RESOURCE;
		copy->dst.shader_type = L'p';
		copy->dst.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
		copy->options = ResourceCopyOptions::REFERENCE;
		copy->ini_line = L"[" + id + L"] " + line.raw_line;
		copy->optimise(nullptr);
		texture.source = std::move(copy);
		material.roles.set(role);
	}
	if (material.roles.none())
		return false;
	for (unsigned role = 0; role < Cutout; ++role)
		if (!material.layout && material.textures[role].source && !material.textures[role].slot.evaluatable && policy.slots[role].empty())
			return false;
	if (material.textures[Cutout].slot.evaluatable || material.textures[Emission].slot.evaluatable ||
	    material.textures[ColorMask].slot.evaluatable || (material.textures[ColorMask].source && !material.adjusts_hsv()) ||
	    (material.threshold.evaluatable && !material.textures[Cutout].source) ||
	    ((material.adjusts_hsv() || material.interpolate.evaluatable) && !material.textures[Emission].source && !material.textures[ColorMask].source) ||
	    (material.sync_brightness_only.evaluatable && !material.emission_source) ||
	    ((material.emission_source || material.bloom_target >= 0 || material.brightness.evaluatable ||
	      material.blend.evaluatable || material.bloom_scale.evaluatable || material.red.evaluatable || material.green.evaluatable ||
	      material.blue.evaluatable) && !material.textures[Emission].source))
		return false;
	return true;
}

bool MaterialRegistration::commit()
{
	for (auto *resource : resources)
		if (!resource->AddFlags(D3D11_BIND_SHADER_RESOURCE, static_cast<D3D11_RESOURCE_MISC_FLAG>(0)))
			return false;
	G->pending_dxil_access_stages |= 1u << DX12_STAGE_PS;
	roles.commit();
	return true;
}

bool ParseMaterial(const std::wstring &id)
{
	MaterialRegistration registration;
	IniSectionVector *lines;
	GetIniSection(&lines, id.c_str());
	Material material;
	if (!registration.parse(id, *lines, material))
		return false;
	for (const auto &texture : material.textures)
		if (!texture.source && texture.slot.evaluatable)
			return false;
	if (!registration.commit())
		return false;
	auto name = id;
	std::ranges::transform(name, name.begin(), ::towlower);
	materials.emplace(std::move(name), std::move(material));
	return true;
}

static const PixelMapPatch *install_patch(ShaderRegexGroup &group, const std::wstring &id, const PixelMapPatch &patch,
		std::string_view match, const ShaderRegexPattern &pattern, std::string_view output, uint32_t *hash)
{
	const auto ini = patch.ini, mask = patch.mask;
	group.ini_section = id;
	group.shader_models = { "ps_4_0", "ps_5_0" };
	group.declarations = { std::format("dcl_resource_texture1d (float,float,float,float) t{}", ini),
		std::format("dcl_resource_texture2d (float,float,float,float) t{}", mask) };
	group.pixel_map = patch;
	group.dxil_declarations = { {ini, D3D_SRV_DIMENSION_TEXTURE1D}, {mask, D3D_SRV_DIMENSION_TEXTURE2D} };
	group.text_hash = crc32c_hw(crc32c_hw(0, match.data(), match.size()), pattern.replace.data(), pattern.replace.size());
	if (!output.empty())
		group.text_hash = crc32c_hw(group.text_hash, output.data(), output.size());
	if (patch.kind == PixelMapPatch::Kind::ColorShift)
		group.text_hash = crc32c_hw(group.text_hash, &patch.sample_index, sizeof(patch.sample_index));
	if (patch.kind == PixelMapPatch::Kind::Sample) {
		// DX11 caches negative matches as well as patches, including branch_pair predicates.
		constexpr uint32_t sample_analysis_version = 4;
		const auto key = patch.sample_key();
		const auto filter_hash = sample_overrides[key].filter_hash;
		group.text_hash = crc32c_hw(group.text_hash, &sample_analysis_version, sizeof(sample_analysis_version));
		group.text_hash = crc32c_hw(group.text_hash, &key, sizeof(key));
		group.text_hash = crc32c_hw(group.text_hash, &filter_hash, sizeof(filter_hash));
	}
	group.dx11_hash = group.text_hash;
	*hash = crc32c_hw(*hash, &group.text_hash, sizeof(group.text_hash));
	shader_regex_d3d_groups = shader_regex_dxil_groups = true;
	G->iniParamsReserved = (std::max)(G->iniParamsReserved, static_cast<int>(patch.signal_index() + patch.signal));
	material_effects = true;
	return &*group.pixel_map;
}

static constexpr char texture_sample[] =
	R"(^sample(?:_[bld])?(?:_aoffimmi_indexable\([^)]+\)|_indexable)\(texture2d\)\(float,float,float,float\)\h+)";

static void register_sample_override(unsigned sample, unsigned mask, uint32_t *hash)
{
	PixelMapPatch patch{};
	patch.ini = G->IniParamsReg;
	patch.index = G->iniParamsReserved;
	patch.mask = mask;
	patch.kind = PixelMapPatch::Kind::Sample;
	patch.sample_index = sample % PixelMapPatch::sample_limit;
	patch.bias_only = sample < PixelMapPatch::sample_limit;
	const auto id = std::format(L"~MaterialTexture{:02}", sample);
	auto [it, inserted] = shader_regex_groups.try_emplace(id);
	if (!inserted)
		return;
	auto &group = it->second;
	auto &pattern = group.patterns[L"Sample"];
	std::string header = std::format(
		R"(\A(?![\s\S]*?dcl_resource(?!_texture1d \(float,float,float,float\) t{0}\n)[^\n]*\ht({0}|{1})\b))", patch.ini, mask);
	std::string match = std::format(R"((?<original>(?<start>{}[^\n]*?\h)t\d+(?<tail>\.[xyzw]+,[^\n]*\n)))", texture_sample);
	if (!group.patterns[L"Pattern"].compile(&header) || !pattern.compile(&match) ||
	    !RegisterSpirvMaterialMap(patch, &shader_regex_groups)) {
		shader_regex_groups.erase(it);
		return;
	}
	group.temp_regs = { "gate" };
	pattern.do_replace = true;
	pattern.replace = std::format(
		"ld_indexable(texture1d)(float,float,float,float) ${{gate}}.xyzw, l({}, 0), t{}.xyzw\n"
		"if_nz ${{gate}}.x\n${{start}}t{}${{tail}}else\n${{original}}endif\n", patch.index, patch.ini, mask);
	sample_overrides[sample].patch = install_patch(group, id, patch, header, pattern, match, hash);
}

static const PixelMapPatch *register_material_map(Role role, unsigned mask, unsigned input, unsigned target, int bloom_target, unsigned color_sample, uint32_t *hash,
		std::span<Material *const> emitters = {}, const PixelMapPatch *fallback = nullptr)
{
	const bool emission = role == Emission;
	const bool color = role == ColorMask;
	const unsigned ini = G->IniParamsReg;
	const unsigned index = fallback ? fallback->index : G->iniParamsReserved;
	bool hsv = false, blend = false, signal = false;
	for (const auto *material : emitters) {
		hsv |= material->adjusts_hsv();
		blend |= material->blend.evaluatable != nullptr;
		signal |= material->emission_source != nullptr;
	}
	const PixelMapPatch patch{
		.ini = ini, .index = index, .mask = mask, .input = input, .channel = color ? 0u : 3u, .id = 1.f, .threshold = 1.f,
		.kind = color ? PixelMapPatch::Kind::ColorShift : emission ? PixelMapPatch::Kind::Emission : PixelMapPatch::Kind::Cutout,
		.hsv = hsv, .blend = blend, .target = target, .bloom_target = bloom_target, .sample_index = color_sample, .signal = signal
	};
	// User patterns match the game's original declarations before the built-ins extend them.
	const std::wstring id = emission ? std::format(L"~MaterialEmission{}{}", mask, fallback ? L"Single" : L"")
		: color ? L"~MaterialShift" : L"~MaterialCutout";
	auto [it, inserted] = shader_regex_groups.try_emplace(id);
	if (!inserted)
		return nullptr;
	auto &group = it->second;
	auto &header = group.patterns[L"Pattern"];
	std::string match = R"(\A)";
	if (bloom_target >= 0)
		match += std::format(R"((?=[\s\S]*?dcl_output\ho{}\.xyzw\n))", bloom_target);
	match += std::format(
		R"((?![\s\S]*?dcl_resource(?!_texture1d \(float,float,float,float\) t{0}\n)[^\n]*\ht({0}|{1})\b)(?<head>[\s\S]*?dcl_input_ps\hlinear(?:\h(?:sample|centroid))?\hv{2}\.xyz?w?\n(?:dcl_[^\n]*\n)*))",
		ini, mask, patch.automatic_uv() ? R"(\d+)" : std::to_string(input));
	std::string output;
	if (emission)
		output = std::format(R"(\A(?<body>[\s\S]*?dcl_output\ho{}\.xyzw\n(?:(?!\bret(?:c_\w+)?\b)[\s\S])*)^ret$)", target);
	else if (color)
		output = std::format(R"((?<body>{}(?<source>r\d+)\.xyzw?,[^\n]*\ht\d+\.xyz[xyzw],[^\n]*\n))", texture_sample);
	if (!header.compile(&match) || ((emission || color) && !group.patterns[L"Sample"].compile(&output)) ||
	    !RegisterSpirvMaterialMap(patch, &shader_regex_groups)) {
		shader_regex_groups.erase(it);
		return nullptr;
	}
	auto &pattern = role == Cutout ? header : group.patterns.at(L"Sample");
	pattern.do_replace = true;
	pattern.replace = role == Cutout ? "${head}" : "${body}";
	pattern.replace += std::format(
		"ld_indexable(texture1d)(float,float,float,float) ${{gate}}.xyzw, l({}, 0), t{}.xyzw\n"
		"if_nz ${{gate}}.{}\n"
		"resinfo_indexable(texture2d)(float,float,float,float) ${{size}}.xy, l(0), t{}.xyzw\n"
		"if_nz ${{size}}.x\n"
		"frc ${{uv}}.xy, {}.xyxx\n"
		"mul ${{uv}}.xy, ${{uv}}.xyxx, ${{size}}.xyxx\n"
		"ftou ${{uv}}.xy, ${{uv}}.xyxx\n"
		"mov ${{uv}}.zw, l(0, 0, 0, 0)\n"
		"ld_indexable(texture2d)(float,float,float,float) ${{size}}.xyzw, ${{uv}}.xyzz, t{}.xyzw\n",
		index, ini, color ? "w" : "x", mask, patch.automatic_uv() ? "${texcoord}" : "v" + std::to_string(input), mask);
	group.temp_regs = { "gate", "size", "uv" };
	if (color)
		pattern.replace += "if_nz ${size}.x\nmov ${size}.xyz, ${source}.xyzx\n";
	else if (emission)
		pattern.replace += "if_nz ${size}.w\n";
	if (signal) {
		group.temp_regs.insert("signal");
		pattern.replace += std::format("ld_indexable(texture1d)(float,float,float,float) ${{signal}}.xyzw, l({}, 0), t{}.xyzw\n",
			patch.signal_index(), ini);
		pattern.replace +=
			"if_nz ${signal}.w\n"
			"eq ${uv}.w, ${signal}.w, l(2.000000)\n"
			"max ${uv}.xyz, ${signal}.xyzx, ${size}.xyzx\n"
			"movc ${size}.xyz, ${uv}.wwww, ${uv}.xyzx, ${signal}.xyzx\n"
			"endif\n";
	}
	if (color || hsv) {
		group.temp_regs.insert("sector");
		if (hsv) {
			group.temp_regs.insert("shift");
			pattern.replace += std::format(
				"ld_indexable(texture1d)(float,float,float,float) ${{shift}}.xyzw, l({}, 0), t{}.xyzw\n"
				"if_nz ${{shift}}.w\n", index + 1, ini);
		}
		pattern.replace +=
			"max ${uv}.x, ${size}.x, ${size}.y\n"
			"max ${uv}.x, ${uv}.x, ${size}.z\n"
			"min ${uv}.y, ${size}.x, ${size}.y\n"
			"min ${uv}.y, ${uv}.y, ${size}.z\n"
			"add ${uv}.y, ${uv}.x, -${uv}.y\n"
			"max ${uv}.zw, ${uv}.xyxy, l(0,0,0.000001,0.000001)\n"
			"add ${sector}.xyz, ${size}.yzxy, -${size}.zxyz\n"
			"div ${sector}.xyz, ${sector}.xyzx, ${uv}.wwww\n"
			"add ${sector}.xyz, ${sector}.xyzx, l(0,2.000000,4.000000,0)\n"
			"div ${uv}.y, ${uv}.y, ${uv}.z\n"
			"eq ${uv}.zw, ${uv}.xxxx, ${size}.xyxy\n"
			"movc ${sector}.y, ${uv}.w, ${sector}.y, ${sector}.z\n"
			"movc ${sector}.x, ${uv}.z, ${sector}.x, ${sector}.y\n"
			"div ${sector}.x, ${sector}.x, l(6.000000)\n"
			"add ${sector}.x, ${sector}.x, ${shift}.x\n"
			"add ${sector}.xyz, ${sector}.xxxx, l(0,0.666667,0.333333,0)\n"
			"frc ${sector}.xyz, ${sector}.xyzx\n"
			"mad ${sector}.xyz, ${sector}.xyzx, l(6.000000,6.000000,6.000000,0), l(-3.000000,-3.000000,-3.000000,0)\n"
			"add_sat ${sector}.xyz, |${sector}.xyzx|, l(-1.000000,-1.000000,-1.000000,0)\n"
			"add ${sector}.xyz, ${sector}.xyzx, l(-1.000000,-1.000000,-1.000000,0)\n"
			"add ${uv}.y, ${uv}.y, ${shift}.y\n"
			"max ${uv}.y, ${uv}.y, l(0.000000)\n"
			"add_sat ${uv}.x, ${uv}.x, ${shift}.z\n"
			"mad ${sector}.xyz, ${sector}.xyzx, ${uv}.yyyy, l(1.000000,1.000000,1.000000,0)\n"
			"mul ${size}.xyz, ${sector}.xyzx, ${uv}.xxxx\n";
		if (color)
			substitute_shader_regex_temp(pattern.replace, "shift", "${gate}");
		else
			pattern.replace += "endif\n";
	}
	if (color)
		pattern.replace += "mov ${source}.xyz, ${size}.xyzx\nendif\nendif\nendif\n";
	else if (emission) {
		pattern.replace += "mul ${size}.xyz, ${size}.xyzx, ${size}.wwww\n";
		if (blend) {
			group.temp_regs.insert("mix");
			pattern.replace += "eq ${uv}.xy, ${gate}.xxxx, l(2.000000,3.000000,0,0)\n";
		}
		std::string exports;
		for (int slot : {bloom_target, static_cast<int>(target)}) {
			if (slot < 0)
				continue;
			const bool auxiliary = slot == bloom_target;
			const auto out = "o" + std::to_string(slot);
			const std::string base = auxiliary ? "bloom_base" : "base";
			const auto dest = blend ? "${" + base + "}" : out;
			if (auxiliary) {
				group.temp_regs.insert("bloom");
				pattern.replace += std::format(
					"ld_indexable(texture1d)(float,float,float,float) ${{bloom}}.xyzw, l({}, 0), t{}.xyzw\n"
					"mul ${{bloom}}.xyz, ${{bloom}}.xyzx, ${{size}}.xyzx\n", patch.bloom_index(), ini);
			} else
				pattern.replace += "mul ${size}.xyz, ${size}.xyzx, ${gate}.yzwy\n";
			const std::string value = auxiliary ? "${bloom}" : "${size}";
			const std::string channels = auxiliary ? ".xyzw" : ".xyz";
			if (blend) {
				group.temp_regs.insert(base);
				pattern.replace += std::format(
					"max ${{mix}}{2}, {0}.xyzw, {1}.xyzw\n"
					"movc {1}{2}, ${{uv}}.xxxx, ${{mix}}.xyzw, {1}.xyzw\n"
					"add ${{mix}}{2}, {0}.xyzw, {1}.xyzw\n"
					"movc {0}{2}, ${{uv}}.yyyy, ${{mix}}.xyzw, {1}.xyzw\n", dest, value, channels);
				exports += "mov " + out + ".xyzw, " + dest + ".xyzw\n";
			} else
				pattern.replace += "mov " + dest + channels + ", " + value + ".xyzw\n";
		}
		pattern.replace += "endif\nendif\nendif\n" + exports + "ret";
	} else
		pattern.replace +=
			"lt ${gate}.x, ${size}.w, ${gate}.y\n"
			"discard_nz ${gate}.x\nendif\nendif\n";
	return install_patch(group, id, patch, match, pattern, output, hash);
}

uint64_t MaterialSampleMask(const ShaderBindings &bindings)
{
	CommandListState state;
	state.material_shader = &bindings;
	uint64_t mask = 0;
	for (const auto &filter : sample_filters) {
		if ((filter.condition && !filter.condition->evaluate(&state)) || (filter.match && !filter.match->evaluate(&state)))
			continue;
		for (const auto &dest : filter.rule->destinations) {
			if (!dest.sample || !filter.roles[dest.role])
				continue;
			const auto index = filter.rule->resolve(dest, &state);
			if (index != UINT_MAX && sample_overrides[index].patch)
				mask |= 1ull << index;
		}
	}
	return mask;
}

void RegisterMaterialEffects(uint32_t *hash)
{
	material_aliases = std::ranges::any_of(layouts, [](const auto &item) { return item.second.has_aliases; }) &&
		std::ranges::any_of(shader_regex_groups, [](const auto &item) { return item.second.inference; });
	if (material_aliases)
		for (auto &[name, group] : shader_regex_groups)
			if (group.inference && group.has_callbacks())
				alias_callbacks.push_back(&group);
	material_param_start = G->iniParamsReserved;
	if (G->IniParamsReg < 0 || G->IniParamsReg >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT || materials.empty())
		return;
	const int uv = GetIniInt(L"Rendering", L"material_uv", -1, nullptr);
	const int target = GetIniInt(L"Rendering", L"material_target", 0, nullptr);
	const int bloom = GetIniInt(L"Rendering", L"material_bloom_target", -1, nullptr);
	IniSectionVector *rendering;
	GetIniSection(&rendering, L"Rendering");
	const bool bloom_configured = std::ranges::any_of(*rendering, [](const IniLine &line) {
		return !_wcsicmp(line.first.c_str(), L"material_bloom_target");
	});
	int slot = GetIniInt(L"Rendering", L"material_slot",
		GetIniInt(L"TexturePolicy", L"material_slot", D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1, nullptr), nullptr);
	if (uv < -1 || uv > 30 || target < 0 || target >= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT ||
	    bloom < -1 || bloom >= static_cast<int>(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) || bloom == target ||
	    slot < 2 || slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT) {
		LogInfo("Material: invalid material_uv=%d, material_target=%d, material_bloom_target=%d or material_slot=%d\n", uv, target, bloom, slot);
		return;
	}
	const int color_sample = GetIniInt(L"Rendering", L"material_color_sample", 0, nullptr);
	std::bitset<D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> reserved;
	reserved.set(G->IniParamsReg);
	for (const auto &[id, group] : shader_regex_groups) {
		if (std::ranges::none_of(group.shader_models, [](const auto &model) { return model.starts_with("ps_"); }))
			continue;
		for (const auto &line : group.declarations) {
			unsigned reg;
			if ((sscanf_s(line.c_str(), "dcl_resource_%*s (%*[^)]) t%u", &reg) == 1 ||
			     sscanf_s(line.c_str(), "dcl_resource_%*s t%u", &reg) == 1) && reg < reserved.size())
				reserved.set(reg);
		}
		for (const auto &declaration : group.dxil_declarations)
			if (!declaration.sampler && !declaration.uav)
				reserved.set(declaration.reg);
		for (const auto &declaration : group.spirv_declarations)
			if (declaration.kind == SpirvDeclarationKind::TEXTURE2D)
				reserved.set(declaration.reg);
	}
	auto next_slot = [&] {
		while (slot >= 0 && reserved[slot])
			--slot;
		return slot--;
	};
	for (auto role : { Cutout, Emission, ColorMask }) {
		if (std::ranges::none_of(materials, [role](const auto &entry) {
			return entry.second.textures[role].source != nullptr;
		}))
			continue;
		if (role == ColorMask && static_cast<unsigned>(color_sample) >= PixelMapPatch::sample_limit) {
			LogInfo("Material: invalid material_color_sample=%d\n", color_sample);
			continue;
		}
		if (role == Emission) {
			// Each output configuration owns its activation slot and parameter block.
			std::array<std::vector<Material *>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> groups;
			for (auto &[name, material] : materials) {
				if (!material.textures[Emission].source)
					continue;
				int output = bloom_configured ? bloom : material.bloom_target;
				if (!bloom_configured && (output == target || material.emission_source))
					output = -1;
				groups[output + 1].push_back(&material);
			}
			for (int output = -1; output < static_cast<int>(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT); ++output) {
				auto &emitters = groups[output + 1];
				if (emitters.empty())
					continue;
				const int mask = next_slot();
				if (mask < 0) {
					LogInfo("Material: no texture slot for emission map\n");
					break;
				}
				const auto *patch = register_material_map(role, mask, uv + 1, target, output, color_sample, hash, emitters);
				if (patch && output >= 0 && !bloom_configured)
					register_material_map(role, mask, uv + 1, target, -1, color_sample, hash, emitters, patch);
				for (auto *material : emitters)
					material->emission_patch = patch;
			}
			continue;
		}
		const int mask = next_slot();
		if (mask < 0) {
			LogInfo("Material: no texture slot for material map\n");
			continue;
		}
		effects[role] = register_material_map(role, mask, uv + 1, target, -1, color_sample, hash);
	}
	std::unordered_map<TextureLayout*, std::bitset<Count>> roles;
	for (auto &[name, material] : materials) {
		if (!material.layout)
			continue;
		roles[material.layout] |= material.roles;
	}
	for (auto &[name, layout] : layouts) {
		auto used = roles.find(&layout);
		if (used == roles.end())
			continue;
		for (auto &group : layout.groups) {
			for (auto &rule : group.rules) {
				bool has_samples = false;
				for (const auto &dest : rule.destinations) {
					if (!dest.sample || !used->second[dest.role])
						continue;
					const auto first = dest.expression ? rule.first_sample : 0;
					const auto last = dest.expression ? rule.last_sample : 0;
					for (unsigned i = first; i <= last; ++i) {
						auto &sample = sample_overrides[dest.slot + i];
						sample.used = has_samples = true;
						sample.filter_hash = crc32c_hw(sample.filter_hash, &dest.selector_hash, sizeof(dest.selector_hash));
					}
				}
				if (has_samples)
					sample_filters.push_back({shader_predicate(group.condition), shader_predicate(rule.match), &rule, used->second});
			}
		}
	}
	for (unsigned sample = 0; sample < std::size(sample_overrides); ++sample) {
		if (!sample_overrides[sample].used)
			continue;
		const int mask = next_slot();
		if (mask < 0) {
			LogInfo("Material: no texture slot for sample override %u\n", sample);
			break;
		}
		register_sample_override(sample, mask, hash);
	}
}

CommandListCommand *ParseMaterialCommand(std::wstring_view key, const std::wstring &value, const std::wstring *ini_namespace)
{
	if (key == L"capture_emission" || key == L"clear_emission" || key == L"expire_emission") {
		using Action = EmissionCommand::Action;
		auto *source = find_source(value, ini_namespace);
		auto action = key == L"clear_emission" ? Action::Clear : key == L"expire_emission" ? Action::Expire : Action::Capture;
		return source ? new EmissionCommand(*source, action) : nullptr;
	}
	const auto part = key == L"material_color" ? MaterialPart::Color : key == L"material_effects" ? MaterialPart::Effects :
		key == L"material_textures" ? MaterialPart::Textures : MaterialPart::All;
	if (value == L"null")
		return new MaterialCommand(nullptr, part);
	std::wstring local;
	auto found = materials.end();
	if (get_namespaced_section_name_lower(&value, ini_namespace, &local))
		found = materials.find(local);
	if (found == materials.end())
		found = materials.find(value);
	if (found == materials.end())
		return nullptr;
	for (unsigned i = 0; i < Count; ++i) {
		const auto owner = i == ColorMask ? MaterialPart::Color : i >= Cutout ? MaterialPart::Effects : MaterialPart::Textures;
		if (found->second.textures[i].source && part != MaterialPart::All && part != owner)
			return nullptr;
	}
	return new MaterialCommand(&found->second, part);
}
