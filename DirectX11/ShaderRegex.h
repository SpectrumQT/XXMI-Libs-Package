#pragma once

#include "CommandList.h"
#include "vk/SpirvDeclaration.h"

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <pcre2.h>

bool get_shader_model_from_bytecode(const void* data, size_t size, std::string* out_model);

enum class ShaderConstantBufferType : uint8_t
{
	NONE              = 0,
	IMMEDIATE_INDEXED = 1,
	DYNAMIC_INDEXED   = 2
};

struct ShaderConstantBuffer
{
	ShaderConstantBufferType type = ShaderConstantBufferType::NONE;
	uint32_t size = 0;
	int32_t set = -1;
};

enum class ShaderResourceType : uint8_t
{
	NONE       = 0,
	TYPED      = 1,
	STRUCTURED = 2,
	RAW        = 3
};

struct ShaderResource
{
	ShaderResourceType type = ShaderResourceType::NONE;

	// Always D3D_SRV_DIMENSION_BUFFEREX for ShaderResourceType::RAW.
	// Always D3D_SRV_DIMENSION_BUFFER for ShaderResourceType::STRUCTURED.
	D3D_SRV_DIMENSION dimension = D3D_SRV_DIMENSION_UNKNOWN;

	// Only meaningful for ShaderResourceType::STRUCTURED.
	uint32_t stride = 0;

	// The descriptor set a Vulkan shader has it in, -1 otherwise
	int32_t set = -1;
};

struct ShaderSlotRange
{
	uint32_t first = 0;
	uint32_t last = 0;
	uint32_t count = 0;

	void include(uint32_t slot) noexcept
	{
		if (count == 0)
			first = last = slot;

		if (slot < first)
			first = slot;

		if (slot > last)
			last = slot;

		++count;
	}
};

struct ShaderSample
{
	uint32_t discards;
	uint8_t slot;
	bool biased;
	int8_t identity_swizzle = -1;
	uint8_t conditional_outputs = 0;
	uint8_t direct_outputs = 0;
};

struct ShaderBindings
{
	uint32_t target_count = 0;
	std::array<ShaderConstantBuffer, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> constant_buffers{};
	std::array<ShaderResource, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> resources{};
	// The registers of the textures the code samples, in the order it first
	// does, when the shader analysis can identify them.
	std::vector<uint8_t> sampled;
	struct TextureRange {
		uint8_t first, count;
	};
	std::vector<TextureRange> texture_ranges;
	void index_texture_ranges();
	// Includes repeated, non-comparison 2D samples in instruction order.
	std::vector<ShaderSample> samples;
	uint32_t discard_count = 0;

	ShaderSlotRange constant_buffer_slots{};
	ShaderSlotRange resource_slots{};
};

struct OriginalShaderInfo;

std::string disassemble_shader_regex(const void *data, size_t size);
bool apply_shader_regex_groups(std::string *asm_text, const wchar_t *shader_type, const std::string &shader_model,
		std::span<const BYTE> bytecode, UINT64 hash, std::wstring *tagline, std::vector<uint32_t> *match_ids_out = nullptr,
		std::vector<uint64_t> *sample_sources = nullptr);
bool unlink_shader_regex_command_lists_and_filter_index(UINT64 shader_hash);
struct Dx12ShaderInfo;
struct ShaderRegexLinks {
	bool linked = false;
	bool classified = false;
};
ShaderRegexLinks link_shader_regex_groups(const char *stage, UINT64 hash, const std::string *declarations,
	const Dx12ShaderInfo *dx12 = nullptr, std::span<const std::wstring> matches = {});

// Works out and applies the ShaderRegex outcome for one shader registered in
// G->mReloadedShaders: links the command lists of the matched groups to its
// ShaderOverride and, when it is patched, creates the replacement shader on
// device unless the one it already has was patched under the current
// ShaderRegex sections. Returns true when a ShaderRegex replacement is in
// place afterwards. With shader_regex_background enabled the outcome may not
// be known yet, or the replacement not created yet: pending is set then and
// the caller has to call again later. Call with G->mCriticalSection held.
bool apply_shader_regex_to_shader(ID3D11Device *device, OriginalShaderInfo *orig_info, bool *pending);

// [Rendering] shader_regex_background, see the comment in ShaderRegex.cpp:
void set_shader_regex_background(int mode);

// Starts on a shader's ShaderRegex outcome in the background as soon as the
// game has created it, ahead of the first draw that needs it:
void prewarm_shader_regex(ID3D11Device *device, UINT64 hash, const wchar_t *shader_type,
		ID3DBlob *bytecode, ID3D11ClassLinkage *linkage);

// Keeps the background threads out of the ShaderRegex sections and the
// settings their analysis reads while a config reload replaces them:
class ShaderRegexConfigUpdate {
public:
	ShaderRegexConfigUpdate();
	~ShaderRegexConfigUpdate();
};

// And for other threads of their own reading the sections while it does not
class ShaderRegexConfigRead {
public:
	ShaderRegexConfigRead();
	~ShaderRegexConfigRead();
};

// Config reload: forgets the results of the previous ShaderRegex sections.
// Call with G->mCriticalSection held.
void drop_stale_shader_regex_results();

typedef std::set<std::string> ShaderRegexTemps;
typedef std::set<std::string> ShaderRegexModels;

struct ShaderRegexScratch {
	std::unique_ptr<pcre2_match_data, decltype(&pcre2_match_data_free)> data{nullptr, pcre2_match_data_free};
	std::vector<PCRE2_UCHAR> output;

	pcre2_match_data *match_data(pcre2_code *pattern);
};

class ShaderRegexPattern {
public:
	pcre2_code *regex;
	std::string replace;

	bool do_replace;
	bool mentions_sample = false;
	bool mentions_transform = false;
	bool mentions_translation = false;
	bool mentions_matrix_product = false;
	bool mentions_dot_transform = false;
	bool mentions_normalization = false;
	bool mentions_limit = false;
	bool guards_buffer_limits() const;
	bool mentions_discard = false;
	bool mentions_discard_offset = false;
	bool mentions_temps = false;
	bool mentions_dither = false;

	// These will be used later when we implement our own advanced
	// substitution to allow matches to be used between multiple patterns
	// in the one regex group, and to apply some (very) simple arithmetic
	// to convert byte offsets to constant buffer indexes and vice versa
	std::set<std::string> named_capture_groups;

	ShaderRegexPattern();
	~ShaderRegexPattern();

	bool compile(std::string *pattern);
	bool named_group_overlaps(ShaderRegexTemps &other_set);
	bool matches(const std::string &text, ShaderRegexScratch &scratch, bool partial = false) const;
	// With the temps already substituted in that
	bool patch_with(std::string *asm_text, const std::string &replace, ShaderRegexScratch &scratch,
		std::string *before = nullptr) const;
};

// $temp and ${temp} in a replacement
void substitute_shader_regex_temp(std::string &replacement, const std::string &temp, const std::string &with);

// These are sorted to make sure we get consistent results between runs
// in case the user does something that winds up depending on the order:
typedef std::map<std::wstring, ShaderRegexPattern> ShaderRegexPatterns;
typedef std::vector<std::string> ShaderRegexDeclarations;

// A line of InsertDeclarations, as a D3D11 shader would have it
bool parse_spirv_declaration(const std::string &line, int ini_params_reg, SpirvDeclaration *declaration);

// Resources DXIL shader patterns may add in register space 0. The patcher
// creates their DXIL metadata and handles.
struct DxilDeclaration {
	unsigned reg;
	unsigned dimension;
	bool uav;
	bool sampler;
	bool uint_buffer;
	bool raw_read = false;
};

bool parse_dxil_declaration(const std::string &line, DxilDeclaration *declaration);

struct TextureSlots {
	std::array<uint64_t, 2> words{};
	auto operator<=>(const TextureSlots &) const = default;
	bool any() const { return words[0] || words[1]; }
	void include(unsigned slot) { words[slot / 64] |= 1ull << (slot % 64); }
	bool contains(unsigned slot) const { return words[slot / 64] & (1ull << (slot % 64)); }
};

struct ShaderPatchEligibility {
	TextureSlots slots;
	bool unconditional = false;

	bool accepts(const TextureSlots &materials) const
	{
		return unconditional || (slots.words[0] & materials.words[0]) || (slots.words[1] & materials.words[1]);
	}
};

struct MaterialAlias {
	uint8_t texture, slot;
	char lane;
	auto operator<=>(const MaterialAlias &) const = default;
};

struct MaterialSlots : TextureSlots {
	static constexpr unsigned role_limit = 29;
	std::array<MaterialAlias, role_limit> projections{};
	uint8_t count = 0;
	auto operator<=>(const MaterialSlots &) const = default;
	bool any() const { return count || TextureSlots::any(); }
	std::span<const MaterialAlias> aliases() const { return std::span(projections).first(count); }
};

struct ShimStageState;
MaterialSlots ActiveMaterialSlots(const ShimStageState &pixel);

bool MaterialCallbacksPending();
float MaterialCallbackFilter();

class ShaderRegexGroup;

template<class Program>
struct MaterialCallbackPlan {
	Program base, variant;
	std::vector<ShaderRegexGroup*> commands;
};

class MaterialDrawCallbacks {
	DrawCallInfo *call = nullptr;
	static void compile(std::vector<ShaderRegexGroup*> &commands, std::span<const std::wstring> base,
		std::span<const std::wstring> matched);
	void run(DrawCallInfo &info, const std::vector<ShaderRegexGroup*> &commands);
public:
	MaterialDrawCallbacks() = default;
	MaterialDrawCallbacks(const MaterialDrawCallbacks &) = delete;
	MaterialDrawCallbacks &operator=(const MaterialDrawCallbacks &) = delete;
	template<class Program>
	void begin(DrawCallInfo &info, std::unique_ptr<MaterialCallbackPlan<Program>> &plan,
			const Program &base, const Program &variant, std::span<const std::wstring> base_groups,
			std::span<const std::wstring> matched)
	{
		if (!plan || plan->base != base || plan->variant != variant) {
			if (!plan)
				plan = std::make_unique<MaterialCallbackPlan<Program>>();
			plan->base = base;
			plan->variant = variant;
			compile(plan->commands, base_groups, matched);
		}
		run(info, plan->commands);
	}
	~MaterialDrawCallbacks();
};

struct PixelMapPatch {
	unsigned ini, index, mask, input, channel;
	float id, threshold;
	enum class Kind { LegacyCutout, Cutout, Emission, ColorShift, Sample } kind = Kind::LegacyCutout;
	bool hsv = false;
	bool blend = false;
	unsigned target = 0;
	int bloom_target = -1;
	unsigned sample_index = 0;
	bool bias_only = false;
	static constexpr unsigned sample_limit = 32;
	unsigned sample_key() const { return sample_index + (bias_only ? 0 : sample_limit); }
	bool targets_sample() const { return kind == Kind::Sample || kind == Kind::ColorShift; }
	bool signal = false;
	unsigned bloom_index() const { return index + 1 + hsv; }
	unsigned signal_index() const { return bloom_index() + (bloom_target >= 0); }
	bool supports_outputs(const void *bytecode, size_t size, bool dxil) const;
	bool automatic_uv() const { return kind != Kind::LegacyCutout && kind != Kind::Sample && input == 0; }
};
std::optional<PixelMapPatch> ParseCutoutPatch(const std::vector<std::string> &pattern,
	const std::vector<std::string> &replacement, const ShaderRegexDeclarations &declarations);

struct DxilAtlas;
struct ShaderPatch;

struct ConstantBufferRow {
	unsigned slot, index;
	auto operator<=>(const ConstantBufferRow &) const = default;
};

struct VertexSource {
	struct Key {
		std::array<uint8_t, 32> inputs{};
		ConstantBufferRow scale;
		auto operator<=>(const Key &) const = default;
	};
	enum class Lanes : uint32_t { Conflict, XY, XYZ, SelectedXYZ, IndexedZ };
	Key key;
	Lanes lanes;
	unsigned index_slot = 0;
	bool operator==(const VertexSource &) const = default;
};

class ShaderRegexGroup {
public:
	std::wstring ini_section;

	ShaderRegexPatterns patterns;

	// SpirvPattern* subsections, applied by name to the text of a Vulkan
	// game's SPIR-V shader. A group with any is for those alone, and its
	// Pattern subsections (which may not replace) only say which shaders,
	// by what they declare as a D3D11 one would. The other paths leave it
	// alone.
	ShaderRegexPatterns spirv_patterns;
	std::vector<SpirvDeclaration> spirv_declarations;
	std::optional<unsigned> spirv_material_slot;
	std::optional<unsigned> spirv_sample_key;
	std::optional<unsigned> spirv_color_sample;

	// DxilPattern* subsections rewrite the DXC disassembly of a D3D12 game's
	// DXIL shader. InsertDeclarations may add shader resources in space 0.
	ShaderRegexPatterns dxil_patterns;
	std::vector<DxilDeclaration> dxil_declarations;
	std::shared_ptr<const DxilAtlas> dxil_atlas;
	std::shared_ptr<const ShaderPatch> translated;
	struct Projection {
		std::string assembly;
		std::vector<const ShaderRegexGroup *> providers;
		bool shared;
		std::optional<unsigned> normal, sample, uv;
	};
	std::optional<Projection> projection;
	std::optional<PixelMapPatch> pixel_map;
	bool projection_provider = false;
	enum Inference : uint8_t { NoInference, SelectTexture, UpdateSample, InsertAfterDeclarations, GuardInstruction, TransformNormal, InitializeNormal, NormalizeVector, TranslateVertex, TransformVertex, MatrixProduct, SelectSamples };
	Inference inference = NoInference;
	struct CandidatePolicy {
		uint8_t min_score = 85;
		uint8_t min_margin = 15;
	};
	CandidatePolicy candidate_policy;
	struct IniComponent {
		unsigned row;
		char lane;
		bool operator==(const IniComponent &) const = default;
	};
	std::optional<IniComponent> guard_input;
	std::optional<unsigned> inferred_ini_row;
	std::vector<VertexSource> vertex_sources;
	uint64_t guard_source = 0;
	struct SampleObservation {
		uint64_t context = 0;
		uint64_t snapshot = 0;
		uint64_t accumulated = 0;

		void merge(uint64_t signature) {
			if (signature)
				accumulated = accumulated && accumulated != signature ? UINT64_MAX : signature;
		}
	};
	SampleObservation sample_observation;
	bool observes_sample() const {
		return inference == UpdateSample || (inference == SelectTexture && spirv_declarations.size() == 1);
	}
	bool needs_guard_source() const;

	ShaderRegexDeclarations declarations;
	ShaderRegexModels shader_models;
	ShaderRegexTemps temp_regs;
	float filter_index;

	// The dx12_match_* keys: registers of space 0 the shader of a D3D12
	// game has to declare (t0-t127, b0-b63, u0-u63), how many render
	// targets it writes and how many bytes its constant buffers have
	bool dx12_match;
	UINT64 dx12_srv[2], dx12_cbv, dx12_uav;
	FuzzyMatch dx12_targets;
	FuzzyMatch dx12_cb_bytes[16];

	// Section contents, including subsections, for the SPIR-V and DXIL patch caches.
	uint32_t text_hash;
	uint64_t dx11_hash = 0;

	CommandList command_list;
	CommandList post_command_list;
	std::shared_ptr<RunLinkedCommandList> link;
	std::shared_ptr<RunLinkedCommandList> post_link;

	bool spirv() const { return !spirv_patterns.empty(); }
	bool dxil() const { return translated || pixel_map || dxil_atlas || !dxil_patterns.empty(); }
	void apply_regex_patterns(std::string *asm_text, bool *match, bool *patch, ShaderRegexScratch &scratch, UINT texcoord,
		std::span<const std::string> samples, uint64_t *sample_source_out = nullptr) const;
	void link_command_lists_and_filter_index(UINT64 shader_hash);
	bool declaration_only() const;
	Inference infer_patch() const;
	void prepare_inference();
	bool infers_samples() const { return inference == SelectTexture || inference == UpdateSample || inference == SelectSamples; }
	bool inference_matches(const std::string &header, ShaderRegexScratch &scratch) const;
	bool has_callbacks();
	bool dx12_matches(const Dx12ShaderInfo *shader) const;

	ShaderRegexGroup() :
		filter_index(FLT_MAX),
		dx12_match(false),
		dx12_srv(),
		dx12_cbv(0),
		dx12_uav(0),
		text_hash(0)
	{}
};

// Sorted to make sure that we always apply the regex patterns in a consistent
// order, in case the user writes multiple patterns that depend on each other:
typedef std::map<std::wstring, ShaderRegexGroup> ShaderRegexGroups;
extern ShaderRegexGroups shader_regex_groups;
// Whether any of them is for D3D11 or D3D12 shaders: those with SpirvPattern
// subsections are not
extern bool shader_regex_d3d_groups;
extern bool shader_regex_dxil_groups;
extern bool material_effects;
uint64_t MaterialSampleMask(const ShaderBindings &bindings);
bool PatchMaterialDxbc(const Dx12ShaderInfo &shader, std::vector<const ShaderRegexGroup*> &groups, std::vector<BYTE> &bytecode);
void index_shader_regex_groups(uint32_t settings);

// This hash is of all ShaderRegex sections and is used to determine if a
// cached shader is still valid and to avoid discarding regex patched shaders:
extern uint32_t shader_regex_hash;
