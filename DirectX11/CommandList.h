#pragma once

#include "../ShaderFingerprint/Match.h"

#include <memory>
#include <optional>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <climits>
#include <string_view>
#include <wrl/client.h>
#include <unordered_map>
#include <unordered_set>
#include <forward_list>
#include <d3d11_1.h>
#include <DirectXMath.h>
#include <util.h>
#include <WICTextureLoader.h>
#include <DDSTextureLoader.h>

#include "DrawCallInfo.h"
#include "ResourceHash.h"
#include "HackerInputLayout.h"
#include "VideoTexture.h"
#include "WindowInput.h"

// Used to prevent typos leading to infinite recursion (or at least overflowing
// the real stack) due to a section running itself or a circular reference. 64
// should be more than generous - I don't want it to be too low and stifle
// people's imagination, but I'd be very surprised if anyone ever has a
// legitimate need to exceed this:
#define MAX_COMMAND_LIST_RECURSION 256

// Forward declarations instead of #includes to resolve circular includes (we
// include Hacker*.h, which includes Globals.h, which includes us):
class HackerDevice;
class HackerContext;
enum class FrameAnalysisOptions;
class ResourceCopyTarget;
class ResourceCopyOperation;
class ResourceFilterTarget;
struct VkBufferBinding;
struct CheckTextureOverrideBatchBindings;
struct ResolvedResource;
class SlotCache;

struct InputLayoutElementOverride {
	struct Match {
		std::string semantic_name;                // empty = wildcard
		UINT semantic_index = UINT32_MAX;         // UINT32_MAX = wildcard
		UINT input_slot = UINT32_MAX;             // UINT32_MAX = wildcard
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // UNKNOWN = wildcard
		UINT format_byte_size = UINT32_MAX;       // UINT32_MAX = wildcard
		UINT aligned_byte_offset = UINT32_MAX;    // UINT32_MAX = wildcard
	} match;
	struct Replace {
		std::string semantic_name;                // empty = don't change
		UINT semantic_index = UINT32_MAX;         // UINT32_MAX = don't change
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // DXGI_FORMAT_UNKNOWN = don't change
		UINT aligned_byte_offset = UINT32_MAX;   // UINT32_MAX = don't change
	} replace;
};

struct CommandListFrame {
	unsigned number;
	float time;
	float frame_time;
	// Stands in for FRAME_NUMBER in max_executions_per_frame and
	// max_copies_per_frame when not 0: each picture frame generation
	// presents is a frame of its own for those
	unsigned limit_frame = 0;
	bool replay = false, first_picture = false;
};

// How [Present] runs when the game's frame and the pictures presented for it
// are apart (dx12/PresentPass.cpp). The boundary pass runs frame state
// commands and sound events that need no picture resources. The presentation
// pass, for each picture, runs everything.
enum class CommandListPass : uint8_t {
	NORMAL,
	BOUNDARY,
	PRESENTATION,
};

struct PixelSlotMap {
	unsigned logical, physical, count;

	unsigned resolve(unsigned slot) const
	{
		return slot >= logical && slot - logical < count ? physical + (slot - logical) : slot;
	}
	unsigned resolve_range(unsigned first, unsigned size) const
	{
		if (!count || first >= logical + count || first + size <= logical)
			return first;
		if (first < logical || first + size > logical + count)
			return UINT_MAX;
		return physical + (first - logical);
	}
	bool operator==(const PixelSlotMap &) const = default;
};

struct PresentInput {
	const PresentWindow &window;
	WheelDeltas &wheel;
	std::vector<MouseRegion> regions;
};

class CommandListState {
public:
	const class RunLinkedCommandList *binding_scope = nullptr;
	const PixelSlotMap *pixel_slots = nullptr;
	struct LodTextureBindings *lod_textures = nullptr;
	unsigned resolve_srv_range(wchar_t stage, unsigned first, unsigned count) const;
	const struct ShaderBindings *material_shader = nullptr;
	HackerDevice *mHackerDevice;
	HackerContext *mHackerContext;
	ID3D11Device1 *mOrigDevice1;
	ID3D11DeviceContext1 *mOrigContext1;
	class ShimContext *shim = nullptr;
	// The context's t and cb slots, as the run sees them:
	SlotCache *slot_cache;

	// Used to avoid querying the render target dimensions twice in the
	// common case we are going to store both width & height in separate
	// ini params:
	float rt_width, rt_height;
	DrawCallInfo *call_info;
	bool post;
	const CommandListFrame *frame = nullptr;
	CommandListPass pass = CommandListPass::NORMAL;
	PresentInput *present = nullptr;
	bool aborted;

	bool scissor_valid;
	D3D11_RECT scissor_rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];

	// If set this resource is in some way related to the command list
	// invocation - a constant buffer we are analysing, a render target
	// being cleared, etc.
	ResourceCopyTarget *this_target;
	const TextureOverride *texture_override = nullptr;
	uint32_t checked_texcoord = 0;
	ID3D11Resource **resource;
	ID3D11View *view;
	bool view_resource_pending = false;
	std::vector<InputLayoutElementOverride*> input_layout_overrides;

	// TODO: Cursor info and resources would be better off being cached
	// somewhere that is updated at most once per frame rather than once
	// per command list execution, and we would ideally skip the resource
	// creation if the cursor is unchanged.
	bool cursor_sampled = false;
	CURSORINFO cursor_info{sizeof(CURSORINFO)};
	POINT cursor_window_coords;
	ICONINFO cursor_info_ex;
	ID3D11Texture2D *cursor_mask_tex;
	ID3D11Texture2D *cursor_color_tex;
	ID3D11ShaderResourceView *cursor_mask_view;
	ID3D11ShaderResourceView *cursor_color_view;
	RECT window_rect;

	// Resources resolved by a property read or a filter index comparison during a run,
	// in storage ResolvedResourceScope owns for the length of that run.
	ResolvedResource *resolved_resources;
	unsigned resolved_count;
	unsigned resolved_capacity;

	int recursion;
	int extra_indent;
	LARGE_INTEGER profiling_time_recursive;

	// Anything that needs to be updated at the end of the command list:
	bool update_params;
	CheckTextureOverrideBatchBindings *active_check_texture_bindings = nullptr;

	CommandListState();
	~CommandListState();
};

enum class ResourceCopyTargetType : uint32_t;

class CommandListCommand {
public:
	wstring ini_line;

	// For performance metrics:
	LARGE_INTEGER pre_time_spent;
	LARGE_INTEGER post_time_spent;
	unsigned pre_executions;
	unsigned post_executions;
	unsigned profiling_generation = 0;

	// Set by the few commands whose own run() cannot change what is bound
	// to the pipeline (the commands of any command lists they call into
	// are checked one by one). Running any other command forgets the
	// checktextureoverride results HackerContext remembers for the current
	// draw call, see HackerContext::NoteCheckTextureOverrideResult():
	bool leaves_bindings_alone = false;
	// Set by the optimiser for a command that does bind, but provably only
	// to the slots below and without doing anything else to the pipeline
	// or to resource contents (a reference to a custom resource or null
	// assigned to t, cb, vb or ib slots). Running it only forgets what is
	// remembered for those slots, see note_bound_slots():
	bool binds_known_slots = false;
	ResourceCopyTargetType bound_type = (ResourceCopyTargetType)0;
	wchar_t bound_shader_type = L'\0';
	unsigned bound_first_slot = 0;
	unsigned bound_slot_count = 0;
	// Commands eligible for the frame boundary must not read GPU contents.
	// Sound events emitted there are suppressed on replay. The commands of
	// command lists it calls into are judged one by one.
	bool frame_state = false;

	virtual ~CommandListCommand() {};

	virtual void run(CommandListState*) = 0;
	virtual bool optimise(HackerDevice *device) { return false; }
	virtual bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) { return false; }
};

int MaterialTextureRole(std::wstring_view name);
bool ParseTextureLayout(const std::wstring &id);
struct TextureLayout *FindTextureLayout(const std::wstring &name, const std::wstring *ini_namespace);
float MaterialPass(TextureLayout *layout, CommandListState *state);
void RegisterMaterialEffects(uint32_t *hash);
bool ParseEmissionSource(const std::wstring &id);
bool ParseMaterial(const std::wstring &id);
enum class MaterialPart { All, Textures, Effects, Color };
CommandListCommand *ParseMaterialCommand(std::wstring_view key, const std::wstring &value, const std::wstring *ini_namespace);
const struct ShaderBindings *ResolvePixelShaderBindings(CommandListState *state);
void invalidate_resolved_resources(CommandListState *state);

enum class VariableFlags {
	NONE            = 0,
	GLOBAL          = 0x00000001,
	PERSIST         = 0x00000002,
	LOCKED          = 0x00000004,
	LOCAL_PRE_INITIALIZER = 0x00000008,
	INVALID         = (signed)0xffffffff,
};
SENSIBLE_ENUM(VariableFlags);
static EnumName_t<const wchar_t *, VariableFlags> VariableFlagNames[] = {
	{L"global",  VariableFlags::GLOBAL},
	{L"persist", VariableFlags::PERSIST},
	{L"locked",  VariableFlags::LOCKED},

	{NULL,       VariableFlags::INVALID} // End of list marker
};

class CommandListVariable {
public:
	wstring name;
	// TODO: Additional types, such as hash
	float fval;
	VariableFlags flags;

	// Alternative d3dx_user.ini key derived from the path of the ini file
	// that declared the variable. Only set for persistent variables declared
	// in a file that overrode its namespace, in which case "name" is keyed by
	// that namespace and would be shared by every copy of the mod.
	wstring persist_path_name;

	CommandListVariable(wstring name, float fval, VariableFlags flags) :
		name(name), fval(fval), flags(flags)
	{}

	void CopyStateFrom(const CommandListVariable& src)
	{
		fval = src.fval;
		flags = src.flags;
	}
};

typedef std::unordered_map<std::wstring, class CommandListVariable> CommandListVariables;
extern CommandListVariables command_list_globals;
extern std::vector<CommandListVariable*> persistent_variables;
// Global variables indexed by their persist_path_name, so d3dx_user.ini
// entries saved under either key can be resolved. Pool variables are resolved
// through their pool instead (see custom_resource_pool_path_keys):
extern std::unordered_map<std::wstring, CommandListVariable*> persistent_variable_path_keys;
extern std::map<std::wstring, float> unknown_variables;

// While set, every write of a variable by a command list first notes what the
// variable held, so the writes can be undone (dx12/PresentPass.cpp: the
// presents frame generation adds repeat the frame's [Present] and keep none of
// what it wrote). Only set with the lock of dx12/Bridge.h held, which every
// run of command lists in a game where it can be set holds as well.
typedef std::vector<std::pair<float*, float>> VariableWriteLog;
extern VariableWriteLog *variable_write_log;
// While set as well, the variables written by commands that only the
// presentation pass runs (CommandListPass), which it keeps rather than undo
extern std::vector<float*> *variable_keep_log;
using ParamKeepLog = std::vector<std::pair<int, float DirectX::XMFLOAT4::*>>;
extern ParamKeepLog *param_keep_log;
extern unsigned presentation_owned_depth;
extern thread_local bool dx12_skin_variable_tracking;
void Dx12NoteSkinVariableWrite(float *value);
static inline void LogVariableWrite(float *fval)
{
	if (dx12_skin_variable_tracking)
		Dx12NoteSkinVariableWrite(fval);
	if (variable_write_log) {
		variable_write_log->emplace_back(fval, *fval);
		if (variable_keep_log && presentation_owned_depth)
			variable_keep_log->push_back(fval);
	}
}

// The scope object is used to declare local variables in a command list. The
// multiple levels are to isolate variables declared inside if blocks from
// being accessed in a parent or sibling scope, while allowing variables
// declared in a parent scope to be used in an if block. This scope object is
// only used during command list parsing - once allocated the commands and
// operands referencing these variables will point directly to the variable
// objects to avoid slow lookups at runtime, and the scope object will be
// cleared to save memory (with some refactoring we could potentially even
// remove it from the CommandList class altogether).
typedef std::forward_list<std::unordered_map<std::wstring, CommandListVariable*>> CommandListScope;

struct MaterialCondition {
	unsigned cb = UINT_MAX;
	unsigned vectors = 0;
	struct Texture {
		unsigned slot;
		DXGI_FORMAT format;
		bool operator==(const Texture &) const = default;
	};
	std::vector<Texture> textures;

	bool operator==(const MaterialCondition &) const = default;
	bool read(class CommandListEvaluatable *node);
};

class CommandList {
public:
	std::vector<MaterialCondition> material_conditions;
	CommandList *material_peer = nullptr;
	bool material_scope() const { return material_peer || !material_conditions.empty(); }
	// Using vector of pointers to allow mixed types, and shared_ptr to handle
	// destruction of each object:
	typedef std::vector<std::shared_ptr<CommandListCommand>> Commands;
	Commands commands;
	std::shared_ptr<const struct CommandProgram> program;

	// For local/static variables. These are only used in the main pre
	// command list as the post command list and any sub command lists (if
	// blocks, etc) shares the same local variables and scope object as the
	// pre list. static_vars used to hold the variables in the pre command
	// list so they can be freed along with the command list, but at
	// runtime they are accessed directly by pointer. forward_list is used
	// because it doesn't invalidate pointers on insertion like vectors do.
	std::forward_list<CommandListVariable> static_vars;
	CommandListScope *scope;

	// For performance metrics:
	wstring ini_section;
	bool post;
	LARGE_INTEGER time_spent_inclusive;
	LARGE_INTEGER time_spent_exclusive;
	unsigned executions;
	unsigned profiling_generation = 0;

	bool branch_body = false;
	bool runtime_populated = false;

	void clear();
	void Compile();
	void AppendLink(const std::shared_ptr<class RunLinkedCommandList> &entry);

	bool SetSourceCommandList(CommandList* source);
	CommandList* ResolveCommandList();
	bool noop();

	CommandList() :
		post(false),
		scope(NULL)
	{}

private:
	CommandList* source_command_list = nullptr;
};

extern std::vector<CommandList*> registered_command_lists;
extern std::unordered_set<CommandList*> command_lists_profiling;
extern std::unordered_set<CommandListCommand*> command_lists_cmd_profiling;
void clear_command_list_profiling();

struct InitialTexturesSnapshot
{
	static constexpr UINT SLOT_COUNT = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;

	// Initial SRVs captured at the beginning of the draw.
	// Non-null means that the slot is eligible for matching.
	std::array<ID3D11ShaderResourceView*, SLOT_COUNT> initial_textures{};

	struct Match {
		unsigned distance = UINT_MAX;
		bool fingerprint = false;
	};
	std::array<Match, SLOT_COUNT> accepted{};
	using Queries = std::array<TextureHashQuery, SLOT_COUNT>;
	std::unique_ptr<Queries> dhashes, fingerprints;
	std::array<DXGI_FORMAT, SLOT_COUNT> srv_format{};

	bool active = false;
	unsigned frame_number = 0;
	unsigned call_number = 0;

	UINT first_srv_slot = 0;
	UINT last_srv_slot = 0;

	~InitialTexturesSnapshot();
	void Clear();
	void ResetMatches();

	void SnapshotInitialTextures(CommandListState* state);
};

// Forward declaration to avoid circular reference since Override.h includes
// HackerDevice.h includes HackerContext.h includes CommandList.h
class PresetOverride;

class PresetCommand : public CommandListCommand {
public:
	PresetOverride *preset;
	bool exclude;

	PresetCommand() :
		preset(NULL),
		exclude(false)
	{}

	void run(CommandListState*) override;
};

class ExplicitCommandListSection
{
public:
	CommandList command_list;
	CommandList post_command_list;
};

typedef std::unordered_map<std::wstring, class ExplicitCommandListSection> ExplicitCommandListSections;
extern ExplicitCommandListSections explicitCommandListSections;

class RunExplicitCommandList : public CommandListCommand {
public:
	ExplicitCommandListSection *command_list_section;
	bool run_pre_and_post_together;

	RunExplicitCommandList() :
		command_list_section(NULL),
		run_pre_and_post_together(false)
	{
		// Key and preset wrappers are not part of the INI command list optimiser.
		frame_state = true;
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};

// XXX: If this is ever used for a purpose other than ShaderRegex in the future
// make sure the unlink_command_lists_and_filter_index function won't break
// whatever it is you are using it for.
class RunLinkedCommandList : public CommandListCommand {
public:
	struct Companion {
		unsigned stage;
		size_t selector;
	};
	std::vector<Companion> companions;
	wchar_t mapped_stage = 0;
	std::vector<ShaderFingerprint::SlotMapping> mappings;
	bool scoped() const { return !companions.empty() || !mappings.empty(); }
	enum class Source { ShaderRegex, FingerprintRegex, FingerprintOverride };
	CommandList *link;
	Source source;

	RunLinkedCommandList(CommandList *link, Source source) :
		link(link), source(source)
	{
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};

// https://msdn.microsoft.com/en-us/library/windows/desktop/gg615083(v=vs.85).aspx
enum class D3DCompileFlags {
	DEBUG                              = (1 << 0),
	SKIP_VALIDATION                    = (1 << 1),
	SKIP_OPTIMIZATION                  = (1 << 2),
	PACK_MATRIX_ROW_MAJOR              = (1 << 3),
	PACK_MATRIX_COLUMN_MAJOR           = (1 << 4),
	PARTIAL_PRECISION                  = (1 << 5),
	FORCE_VS_SOFTWARE_NO_OPT           = (1 << 6),
	FORCE_PS_SOFTWARE_NO_OPT           = (1 << 7),
	NO_PRESHADER                       = (1 << 8),
	AVOID_FLOW_CONTROL                 = (1 << 9),
	PREFER_FLOW_CONTROL                = (1 << 10),
	ENABLE_STRICTNESS                  = (1 << 11),
	ENABLE_BACKWARDS_COMPATIBILITY     = (1 << 12),
	IEEE_STRICTNESS                    = (1 << 13),
	OPTIMIZATION_LEVEL0                = (1 << 14),
	OPTIMIZATION_LEVEL1                = 0,
	OPTIMIZATION_LEVEL2                = ((1 << 14) | (1 << 15)),
	OPTIMIZATION_LEVEL3                = (1 << 15),
	WARNINGS_ARE_ERRORS                = (1 << 18),
	RESOURCES_MAY_ALIAS                = (1 << 19),
	ENABLE_UNBOUNDED_DESCRIPTOR_TABLES = (1 << 20),
	ALL_RESOURCES_BOUND                = (1 << 21),
	INVALID                            = (signed)0xffffffff,
};
SENSIBLE_ENUM(D3DCompileFlags);
static EnumName_t<const wchar_t *, D3DCompileFlags> D3DCompileFlagNames[] = {
	{L"debug", D3DCompileFlags::DEBUG},
	{L"skip_validation", D3DCompileFlags::SKIP_VALIDATION},
	{L"skip_optimization", D3DCompileFlags::SKIP_OPTIMIZATION},
	{L"pack_matrix_row_major", D3DCompileFlags::PACK_MATRIX_ROW_MAJOR},
	{L"pack_matrix_column_major", D3DCompileFlags::PACK_MATRIX_COLUMN_MAJOR},
	{L"partial_precision", D3DCompileFlags::PARTIAL_PRECISION},
	{L"force_vs_software_no_opt", D3DCompileFlags::FORCE_VS_SOFTWARE_NO_OPT},
	{L"force_ps_software_no_opt", D3DCompileFlags::FORCE_PS_SOFTWARE_NO_OPT},
	{L"no_preshader", D3DCompileFlags::NO_PRESHADER},
	{L"avoid_flow_control", D3DCompileFlags::AVOID_FLOW_CONTROL},
	{L"prefer_flow_control", D3DCompileFlags::PREFER_FLOW_CONTROL},
	{L"enable_strictness", D3DCompileFlags::ENABLE_STRICTNESS},
	{L"enable_backwards_compatibility", D3DCompileFlags::ENABLE_BACKWARDS_COMPATIBILITY},
	{L"ieee_strictness", D3DCompileFlags::IEEE_STRICTNESS},
	{L"optimization_level0", D3DCompileFlags::OPTIMIZATION_LEVEL0},
	{L"optimization_level1", D3DCompileFlags::OPTIMIZATION_LEVEL1},
	{L"optimization_level2", D3DCompileFlags::OPTIMIZATION_LEVEL2},
	{L"optimization_level3", D3DCompileFlags::OPTIMIZATION_LEVEL3},
	{L"warnings_are_errors", D3DCompileFlags::WARNINGS_ARE_ERRORS},
	// d3dcompiler47 only, but they won't hurt and adding them now means we
	// can use them when we do migrate later:
	{L"resources_may_alias", D3DCompileFlags::RESOURCES_MAY_ALIAS},
	{L"enable_unbounded_descriptor_tables", D3DCompileFlags::ENABLE_UNBOUNDED_DESCRIPTOR_TABLES},
	{L"all_resources_bound", D3DCompileFlags::ALL_RESOURCES_BOUND},
	{NULL, D3DCompileFlags::INVALID} // End of list marker
};

enum class ShimShaderRestore : uint8_t {
	NONE,
	COMPUTE_UAV,
	OUTPUTS,
	OUTPUTS_AND_VIEWPORTS,
};

class CustomShader
{
public:
	bool vs_override, hs_override, ds_override, gs_override, ps_override, cs_override;
	D3DCompileFlags compile_flags;
	ID3D11VertexShader *vs;
	ID3D11HullShader *hs;
	ID3D11DomainShader *ds;
	ID3D11GeometryShader *gs;
	ID3D11PixelShader *ps;
	ID3D11ComputeShader *cs;

	ID3DBlob *vs_bytecode, *hs_bytecode, *ds_bytecode;
	ID3DBlob *gs_bytecode, *ps_bytecode, *cs_bytecode;
	// The HLSL those were compiled from, for compiling again to DXIL or SPIR-V
	wstring vs_source, hs_source, ds_source, gs_source, ps_source, cs_source;

	int blend_override;
	D3D11_BLEND_DESC blend_desc;
	D3D11_BLEND_DESC blend_mask;
	ID3D11BlendState *blend_state;
	FLOAT blend_factor[4], blend_factor_merge_mask[4];
	UINT blend_sample_mask, blend_sample_mask_merge_mask;

	int depth_stencil_override;
	D3D11_DEPTH_STENCIL_DESC depth_stencil_desc;
	D3D11_DEPTH_STENCIL_DESC depth_stencil_mask;
	ID3D11DepthStencilState *depth_stencil_state;
	UINT stencil_ref, stencil_ref_mask;

	int rs_override;
	D3D11_RASTERIZER_DESC rs_desc;
	D3D11_RASTERIZER_DESC rs_mask;
	ID3D11RasterizerState *rs_state;

	int sampler_override;
	D3D11_SAMPLER_DESC sampler_desc;
	ID3D11SamplerState* sampler_state;

	// Slots the *-s# lines of this section bind, one bit a slot for each
	// stage (vs, hs, ds, gs, ps, cs). Running the section puts back what
	// was there before.
	UINT16 sampler_slots[6];

	// See HackerContext::mCustomShaderSrvSlots
	UINT64 buffer_srv_slots[6][2] = {};

	D3D11_PRIMITIVE_TOPOLOGY topology;

	CommandList command_list;
	CommandList post_command_list;

	bool substantiated;
	bool dxc_added;
	ShimShaderRestore shim_restore = ShimShaderRestore::OUTPUTS_AND_VIEWPORTS;
	bool compute_only = false;
	std::unique_ptr<struct Dx12ComputeCache> compute_cache;

	int max_executions_per_frame;
	unsigned frame_no;
	int executions_this_frame;

	CustomShader();
	~CustomShader();

	bool set_source(char type, const wchar_t *filename, const wstring &namespace_path);
	static void compile_all(bool parallel, std::unordered_set<CustomShader*> &failed);
	static void prune_compile_cache();
	static void prepare_dxc_shaders();
	void substantiate(ID3D11Device *mOrigDevice);
	void add_dxc_shaders(ID3D11Device *mOrigDevice);
	// Fills sampler_slots in, once the section's command lists are parsed
	void find_sampler_slots();

	void merge_blend_states(ID3D11BlendState *state, FLOAT blend_factor[4], UINT sample_mask, ID3D11Device *mOrigDevice);
	void merge_depth_stencil_states(ID3D11DepthStencilState *state, UINT stencil_ref, ID3D11Device *mOrigDevice);
	void merge_rasterizer_states(ID3D11RasterizerState *state, ID3D11Device *mOrigDevice);
};

typedef std::unordered_map<std::wstring, class CustomShader> CustomShaders;
extern CustomShaders customShaders;
void CommandListCollectPresentShaders(std::vector<CustomShader*> &shaders);
// Changes each time a config load has compiled the shaders of customShaders
extern std::atomic<unsigned> custom_shaders_generation;

class RunCustomShaderCommand : public CommandListCommand {
public:
	CustomShader *custom_shader;

	RunCustomShaderCommand() :
		custom_shader(NULL)
	{}

	void run(CommandListState*) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};

class SkipCommand : public CommandListCommand {
public:
	wstring ini_section;

	SkipCommand(wstring section) :
		ini_section(section)
	{}

	void run(CommandListState*) override;
};

// Handling=abort aborts the current command list, and any command lists that
// called it. e.g. it can be used in conjunction with checktextureoverride = oD
// to abort command list execution if a specific depth target is in use.
class AbortCommand : public CommandListCommand {
public:
	wstring ini_section;

	AbortCommand(wstring section) :
		ini_section(section)
	{}

	void run(CommandListState*) override;
};


enum class CustomResourceType {
	INVALID,
	BUFFER,
	STRUCTURED_BUFFER,
	RAW_BUFFER,
	TEXTURE1D,
	TEXTURE2D,
	TEXTURE3D,
	CUBE,
	SAMPLER_STATE,
	VIDEO,
};
static EnumName_t<const wchar_t *, CustomResourceType> CustomResourceTypeNames[] = {
	// Use the same names as HLSL here since they are what shaderhackers
	// will see in the shaders, even if some of these have no distinction
	// from our point of view, or are just a misc flag:
	{L"Buffer", CustomResourceType::BUFFER},
	{L"StructuredBuffer", CustomResourceType::STRUCTURED_BUFFER},
	{L"AppendStructuredBuffer", CustomResourceType::STRUCTURED_BUFFER},
	{L"ConsumeStructuredBuffer", CustomResourceType::STRUCTURED_BUFFER},
	{L"ByteAddressBuffer", CustomResourceType::RAW_BUFFER},
	{L"Texture1D", CustomResourceType::TEXTURE1D},
	{L"Texture2D", CustomResourceType::TEXTURE2D},
	{L"Texture3D", CustomResourceType::TEXTURE3D},
	{L"TextureCube", CustomResourceType::CUBE},
	// RW variants are identical to the above (it's the usage that counts):
	{L"RWBuffer", CustomResourceType::BUFFER},
	{L"RWStructuredBuffer", CustomResourceType::STRUCTURED_BUFFER},
	{L"RWByteAddressBuffer", CustomResourceType::RAW_BUFFER},
	{L"RWTexture1D", CustomResourceType::TEXTURE1D},
	{L"RWTexture2D", CustomResourceType::TEXTURE2D},
	{L"RWTexture3D", CustomResourceType::TEXTURE3D},
	// Not a resource, only for the *-s# slots:
	{L"SamplerState", CustomResourceType::SAMPLER_STATE},
	// A Texture2D the frames of a video file are played into:
	{L"Video", CustomResourceType::VIDEO},

	{NULL, CustomResourceType::INVALID} // End of list marker
};

enum class CustomColorSpace {
	DEFAULT = DirectX::WIC_LOADER_FLAGS::WIC_LOADER_DEFAULT,
	SRGB    = DirectX::WIC_LOADER_FLAGS::WIC_LOADER_FORCE_SRGB,
	LINEAR  = DirectX::WIC_LOADER_FLAGS::WIC_LOADER_IGNORE_SRGB,
};
static EnumName_t<const wchar_t *, CustomColorSpace> CustomColorSpaceNames[] = {
	{L"sRGB", CustomColorSpace::SRGB},
	{L"Linear", CustomColorSpace::LINEAR},

	{NULL, CustomColorSpace::DEFAULT} // End of list marker
};

// The bind flags are usually set automatically, but there are cases where
// these can be used to influence driver heuristics (e.g. a buffer that
// includes a render target or UAV bind flag may be stereoised), so we allow
// them to be set manually as well. If specified these will *replace* the bind
// flags 3DMigoto sets automatically - if you use these, you presumably know
// what you are doing. This enumeration is essentially the same as
// D3D11_BIND_FLAG, but this allows us to use parse_enum_option_string.
enum class CustomResourceBindFlags {
	INVALID         = 0x00000000,
	VERTEX_BUFFER   = D3D11_BIND_VERTEX_BUFFER,
	INDEX_BUFFER    = D3D11_BIND_INDEX_BUFFER,
	CONSTANT_BUFFER = D3D11_BIND_CONSTANT_BUFFER,
	SHADER_RESOURCE = D3D11_BIND_SHADER_RESOURCE,
	STREAM_OUTPUT   = D3D11_BIND_STREAM_OUTPUT,
	RENDER_TARGET   = D3D11_BIND_RENDER_TARGET,
	DEPTH_STENCIL   = D3D11_BIND_DEPTH_STENCIL,
	UNORDERED_ACCESS= D3D11_BIND_UNORDERED_ACCESS,
	DECODER         = D3D11_BIND_DECODER,
	VIDEO_ENCODER   = D3D11_BIND_VIDEO_ENCODER,
};
SENSIBLE_ENUM(CustomResourceBindFlags);
static EnumName_t<const wchar_t *, CustomResourceBindFlags> CustomResourceBindFlagNames[] = {
	{L"vertex_buffer", CustomResourceBindFlags::VERTEX_BUFFER},
	{L"index_buffer", CustomResourceBindFlags::INDEX_BUFFER},
	{L"constant_buffer", CustomResourceBindFlags::CONSTANT_BUFFER},
	{L"shader_resource", CustomResourceBindFlags::SHADER_RESOURCE},
	{L"stream_output", CustomResourceBindFlags::STREAM_OUTPUT},
	{L"render_target", CustomResourceBindFlags::RENDER_TARGET},
	{L"depth_stencil", CustomResourceBindFlags::DEPTH_STENCIL},
	{L"unordered_access", CustomResourceBindFlags::UNORDERED_ACCESS},
	{L"decoder", CustomResourceBindFlags::DECODER},
	{L"video_encoder", CustomResourceBindFlags::VIDEO_ENCODER},
	{NULL, CustomResourceBindFlags::INVALID} // End of list marker
};

enum class DataCacheBindFlags {
	INVALID = 0x00000000,
	VERTEX_BUFFER = D3D11_BIND_VERTEX_BUFFER,
	INDEX_BUFFER = D3D11_BIND_INDEX_BUFFER,
	CONSTANT_BUFFER = D3D11_BIND_CONSTANT_BUFFER,

	ALL_MASK = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER,
};
SENSIBLE_ENUM(DataCacheBindFlags);
static EnumName_t<const wchar_t*, DataCacheBindFlags> DataCacheBindFlagNames[] = {
	{L"vertex_buffer", DataCacheBindFlags::VERTEX_BUFFER},
	{L"index_buffer", DataCacheBindFlags::INDEX_BUFFER},
	{L"constant_buffer", DataCacheBindFlags::CONSTANT_BUFFER},
	{L"all", DataCacheBindFlags::ALL_MASK},
	{NULL, DataCacheBindFlags::INVALID} // End of list marker
};

class ResourceFilter
{
public:
	wstring name;
	bool is_empty = true;

	uint64_t match_dhash = 0;
	DXGI_FORMAT match_format = DXGI_FORMAT_UNKNOWN;
	float match_confidence = 0.75f;
	std::optional<TextureFingerprint> match_fingerprint;
	int match_distance = 0;

	ResourceFilter* ResolveFilter();
	bool SetSource(ResourceFilter* source);
	void CopyMetadataFrom(const ResourceFilter& src);

private:
	ResourceFilter* source_filter = nullptr;
};

typedef std::unordered_map<std::wstring, class ResourceFilter> ResourceFilters;
extern ResourceFilters resourceFilters;

// The ResourcePool holds a pool of cached resources for when a single copy
// operation or a custom resource may be copied to from multiple distinct
// incompatible resources (e.g. they may have differing sizes). This saves us
// from having to destroy the old cache and create a new one any time the game
// switches.
//
// The hash we are using is crc32c for the moment, which I think should (though
// I have not verified) produce distinct hashes for all distinct permutations
// of resource types and descriptions. We don't explicitly introduce any
// variations for different resource types, instead relying on the fact that
// the description size of each resource type is unique - and it would be
// highly unusual (though not forbidden) to mix different resource types in a
// single pool anyway.
typedef unordered_map<uint32_t, pair<ID3D11Resource*, ID3D11Device*>> ResourcePoolCache;
class ResourcePool
{
public:
	ResourcePoolCache cache;

	~ResourcePool();

	void emplace(uint32_t hash, ID3D11Resource *resource, ID3D11Device *device);
};

class CustomResourcePool;

// What a [Resource] section with type = SamplerState holds instead of a
// resource. The sampler is made the first time it is bound, for the device of
// the command list binding it.
class CustomSamplerState
{
public:
	D3D11_SAMPLER_DESC desc;

	CustomSamplerState();
	~CustomSamplerState();

	// NULL (with a warning the first time) if the device refused the
	// description
	ID3D11SamplerState* Get(ID3D11Device *device, const wstring &name);

private:
	ID3D11SamplerState *state = nullptr;
	// Set after state, see Get()
	std::atomic<ID3D11Device*> device{nullptr};
	bool warned = false;
};

class CustomResource
{
public:
	wstring name;

	ID3D11Resource *resource;
	std::unique_ptr<ResourceHandleInfo> handle_info;
	ID3D11Resource *hash_reference = nullptr; // Borrowed from resource.
	UINT hash_reference_size = 0;
	UINT hash_offset = 0;
	ResourcePool resource_pool;
	ID3D11Device *device;
	ID3D11View *view;
	bool is_null;
	std::shared_ptr<VkBufferBinding> vk_buffer_binding;
	// See SaveCustomResourceForUndo
	unsigned saved_in_undo_epoch = 0;

	D3D11_BIND_FLAG bind_flags;
	D3D11_RESOURCE_MISC_FLAG misc_flags;

	UINT stride;
	UINT offset;
	UINT buf_size;
	DXGI_FORMAT format;

	UINT source_stride;

	int max_copies_per_frame;
	unsigned frame_no;
	int copies_this_frame;

	CustomResourcePool* pool;
	int pool_index;

	wstring filename;
	bool substantiated;
	// Set while parsing for every resource some command list assigns,
	// copies or clears into. Such a resource may not share a GPU resource
	// loaded from a file with another section, see ShareableFromFile():
	bool written_by_command_list;
	unsigned parsed_targets = 0;
	bool has_shader_copy = false;
	SRWLOCK file_buffer_mutex = SRWLOCK_INIT;
	std::unique_ptr<struct FileShaderBuffer> file_buffer;

	// Used to override description when copying or synthesise resources
	// from scratch:
	CustomResourceType override_type;
	CustomResourceBindFlags override_bind_flags;
	ResourceMiscFlags override_misc_flags;
	DXGI_FORMAT override_format;
	CustomColorSpace override_color_space;
	int override_width;
	int override_height;
	int override_depth;
	int override_mips;
	int override_array;
	int override_msaa;
	int override_msaa_quality;
	int override_byte_width;
	int override_stride;

	float width_multiply;
	float height_multiply;

	void *initial_data;
	size_t initial_data_size;

	// Only for override_type SAMPLER_STATE
	std::unique_ptr<CustomSamplerState> sampler;

	// Only for override_type VIDEO
	VideoSettings video_settings;
	VideoStream *video = nullptr;
	bool video_binding_overridden = false;
	unsigned video_retries = 0;
	std::chrono::steady_clock::time_point video_retry_due = {};
	SRWLOCK video_mutex = SRWLOCK_INIT;

	CustomResource();
	~CustomResource();

	bool IsShaderCopySource() const
	{
		return has_shader_copy && parsed_targets == 1 && override_type == CustomResourceType::BUFFER && !filename.empty();
	}

	bool AddFlags(D3D11_BIND_FLAG extra_bind_flags, D3D11_RESOURCE_MISC_FLAG extra_misc_flags, bool recursive = true);
	void InitializeHandleInfo(void* data, size_t data_size);
	void SetHashReference(ID3D11Resource *source, UINT origin, UINT size);
	void SetHandleInfo(ID3D11Resource *source, size_t offset, size_t data_size, CustomResource *source_custom, UINT origin);
	void CopyHashStateFrom(const CustomResource &src);
	ResourceHandleInfo* GetHandleInfo();
	void Substantiate(ID3D11Device *mOrigDevice, D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags);
	void OverrideBufferDesc(D3D11_BUFFER_DESC *desc);
	void OverrideTexDesc(D3D11_TEXTURE1D_DESC *desc);
	void OverrideTexDesc(D3D11_TEXTURE2D_DESC *desc);
	void OverrideTexDesc(D3D11_TEXTURE3D_DESC *desc);
	void OverrideOutOfBandInfo(DXGI_FORMAT *format, UINT *stride);
	void ResetRuntimeState();
	VideoStream *ResetVideoRuntimeState();
	VideoResourceLock LockVideo();
	void CopyMetadataFrom(const CustomResource& src);
	void expire(ID3D11Device *mOrigDevice1, ID3D11DeviceContext *mOrigContext1);

private:
	ID3D11Resource *LoadFile(ID3D11Device *device, bool buffer, bool allow_direct = true);
	ID3D11Resource *RestoreBuffer(ID3D11Device *device);
	bool ShareableFromFile(D3D11_BIND_FLAG effective_bind_flags);
	D3D11_BUFFER_DESC BufferDesc(UINT size);
	ID3D11Buffer *CreateBuffer(ID3D11Device *device, const D3D11_BUFFER_DESC &desc, const void *data);
	ID3D11Buffer *SubstantiateBuffer(ID3D11Device *device);
	void SubstantiateTexture1D(ID3D11Device *mOrigDevice);
	void SubstantiateTexture2D(ID3D11Device *mOrigDevice);
	void SubstantiateTexture3D(ID3D11Device *mOrigDevice);
};

typedef std::unordered_map<std::wstring, class CustomResource> CustomResources;
extern CustomResources customResources;

// ps-s0 = ResourceSampler / ps-s0 = null. A sampler is not an ID3D11Resource,
// so the *-s# slots are a target of their own rather than one of
// ResourceCopyOperation's.
class SamplerBindCommand : public CommandListCommand {
public:
	wchar_t shader_type = L'\0';
	unsigned slot = 0;
	// NULL to unbind
	CustomResource *resource = nullptr;

	void run(CommandListState*) override;
};

enum class PoolIndexType : uint8_t {
	INVALID          = 0b00000000,

	// Direct Index Types
	RING             = 0b00000001,
	STATIC           = 0b00000010,

	// Index Table Based Types
	FIFO             = 0b00000100,
	SPATIAL          = 0b00001000,

	INDEX_TABLE_MASK = 0b00001100,
};
SENSIBLE_ENUM(PoolIndexType);

static EnumName_t<const wchar_t*, PoolIndexType> PoolIndexTypeNames[] = {
	{L"ring",    PoolIndexType::RING},
	{L"fifo",    PoolIndexType::FIFO},
	{L"static",  PoolIndexType::STATIC},
	{L"spatial", PoolIndexType::SPATIAL},
	{NULL, PoolIndexType::INVALID} // End of list marker
};

struct PoolElement
{
	enum class Type
	{
		None,
		Resource,
		Variable,
		Mixed,
	};

	enum class ResetType
	{
		All,
		Resource,
		Variable
	};

	Type type = Type::None;
	CustomResource* resource = nullptr;      // Lifetime managed by global resource registry `customResources`.
	CommandListVariable* variable = nullptr; // Lifetime managed by global variable registry `command_list_globals`.
};

struct PoolSlot
{
	uint32_t key = UINT32_MAX;
	unsigned last_update_frame = UINT32_MAX;
};

class CustomResourcePool
{
public:
	wstring name;

	// Pool name re-namespaced with the path of the declaring ini file. Only
	// set for pools with persistent variables declared in a file that
	// overrode its namespace, so each copy of the mod can keep its own
	// saved values in d3dx_user.ini (see persistent_variable_key):
	wstring persist_path_name;

	PoolIndexType index_type = PoolIndexType::RING;
	bool lazy_initialization = true;
	bool element_type_switch_reset = true;
	bool allocate_slot_on_missing = false;
	unsigned expiration_timeout_frames = UINT32_MAX;
	bool reset_expired_elements = false;
	bool read_refreshes_expiration = false;
	uint32_t spatial_radius = 0;

	CustomResource* resource_template = nullptr;
	std::unique_ptr<CommandListVariable> variable_template;

	void Initialize(size_t pool_size);
	bool PropagateFlags(D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags);

	size_t GetElementIndex(float id, bool use_ring_index, bool is_assignment);
	CustomResource* GetResource(float id, bool template_lookup, bool use_ring_index, bool is_assignment);
	CustomResource* GetLocalResource(float id, bool use_ring_index, bool is_assignment);
	uint32_t GetSlotKey(size_t slot) const;
	CommandListVariable* GetVariable(float id, bool template_lookup, bool use_ring_index, bool is_assignment);
	size_t GetPoolSize();
	unsigned GetLastUpdateFrame(float id, bool use_ring_index);

	bool SetSourcePool(CustomResourcePool* source);
	CustomResourcePool* ResolvePool();
	void CopyMetadataFrom(const CustomResourcePool& other);

	void ResetElements(PoolElement::ResetType reset_type = PoolElement::ResetType::All);
	void ResetPool(bool reset_elements = true);

	// The slots of a pool as they were before it was first touched while
	// pool_undo_log was set. The elements keep their variables and
	// resources, which are registered by name and cannot be made again.
	struct SavedState {
		CustomResourcePool *source_pool;
		std::vector<PoolElement::Type> types;
		std::unique_ptr<FlatHashMap<uint32_t, size_t>> index_map;
		std::vector<PoolSlot> index_table;
		size_t last_replacement_index;
		unsigned last_expiration_run;
	};
	void SaveStateForUndo();
	void RestoreState(const SavedState &state);

private:
	unsigned saved_in_undo_epoch = 0;

	void InitializeResource(size_t pool_index);
	void InitializeVariable(size_t pool_index);

	void AssignSlot(size_t slot, uint32_t key, bool is_assignment);
	void SwitchElementType(PoolElement& element, PoolElement::Type new_type);

	void ResetResource(CustomResource* custom_resource);
	void ResetVariable(CommandListVariable* variable);
	void ResetElement(size_t pool_index, PoolElement::ResetType reset_type = PoolElement::ResetType::All);

	void PostponeExpiration(PoolSlot& pool_slot, bool is_assignment);
	void ExpireElements();

	CustomResourcePool* source_pool = nullptr;

	size_t pool_size = 0;

	std::vector<PoolElement> elements;

	std::unique_ptr <FlatHashMap<uint32_t, size_t>> index_map; // O(1) lookup of key -> pool_index
	std::vector<PoolSlot> index_table; // O(1) lookup of pool_index -> key currently occupying slot

	size_t last_replacement_index = 0; // Ring pointer for FIFO eviction
	unsigned last_expiration_run = UINT32_MAX;
};

typedef std::unordered_map<std::wstring, CustomResourcePool> CustomResourcePools;
extern CustomResourcePools customResourcePools;

// Like variable_write_log, for the slots of pools. pool_undo_epoch is moved
// on each time the log starts over.
typedef std::vector<std::pair<CustomResourcePool*, CustomResourcePool::SavedState>> PoolUndoLog;
extern PoolUndoLog *pool_undo_log;
extern unsigned pool_undo_epoch;

// Like pool_undo_log, for what custom resources refer to, noted the first time
// a reference or null is assigned to one in a pool_undo_epoch. A saved state
// holds references of its own until ReleaseCustomResourceStates.
struct CustomResourceSavedState {
	CustomResource *custom_resource;
	ID3D11Resource *resource;
	ID3D11View *view;
	ID3D11Device *device;
	UINT stride;
	UINT source_stride;
	UINT offset;
	UINT buf_size;
	DXGI_FORMAT format;
	bool is_null;
	bool video_texture;
	bool video_binding_overridden;
	std::shared_ptr<VkBufferBinding> vk_buffer_binding;
	ID3D11Resource *hash_reference;
	UINT hash_reference_size;
	UINT hash_offset;
	std::shared_ptr<uint8_t[]> cached_data;
	size_t cached_data_offset;
	size_t cached_data_size;
};
typedef std::vector<CustomResourceSavedState> CustomResourceUndoLog;
extern CustomResourceUndoLog *custom_resource_undo_log;
struct PresentationResource {
	CustomResource *resource;
	uint32_t pool_key;

	CustomResource *Resolve() const;
};
extern std::vector<PresentationResource> *custom_resource_keep_log;
void SaveCustomResourceForUndo(CustomResource *custom_resource);
CustomResourceSavedState SaveCustomResourceState(CustomResource *custom_resource);
void RestoreCustomResource(const CustomResourceSavedState &state);
void ReleaseCustomResourceStates(CustomResourceUndoLog &log);

// Lookups of spatial pools outside the cell of any slot: given the slot of a
// nearby cell, given none within the radius, and how many of those had one
// within twice the radius. For vk_report.txt, read and cleared together
struct SpatialPoolMisses
{
	unsigned nearby, outside, within_twice;
};
SpatialPoolMisses TakeSpatialPoolMisses();

// Pools indexed by their persist_path_name, so d3dx_user.ini entries of pool
// variables saved under the path key can be resolved:
extern std::unordered_map<std::wstring, CustomResourcePool*> custom_resource_pool_path_keys;

// Bind flags of a custom resource referenced into another custom resource or
// pool depend on where that destination is referenced in turn, which may be
// parsed later (section parse order is arbitrary). Edges are collected while
// parsing and resolved to a fixed point once every command list is parsed.
void ClearDeferredBindFlags();
void PropagateDeferredBindFlags();

// Forward declaration since TextureOverride also contains a command list
struct TextureOverride;

enum class ResourceCopyTargetType : uint32_t {
	INVALID                = 0b00000000000000000000000000000000, // 0x00000000

	// D3D resources
	EMPTY                  = 0b00000000000000000000000000000001, // 0x00000001
	CONSTANT_BUFFER        = 0b00000000000000000000000000000010, // 0x00000002
	SHADER_RESOURCE        = 0b00000000000000000000000000000100, // 0x00000004
	// SAMPLER             = 0b00000000000000000000000000001000, // 0x00000008
	VERTEX_BUFFER          = 0b00000000000000000000000000010000, // 0x00000010
	INDEX_BUFFER           = 0b00000000000000000000000000100000, // 0x00000020
	STREAM_OUTPUT          = 0b00000000000000000000000001000000, // 0x00000040
	RENDER_TARGET          = 0b00000000000000000000000010000000, // 0x00000080
	DEPTH_STENCIL_TARGET   = 0b00000000000000000000000100000000, // 0x00000100
	UNORDERED_ACCESS_VIEW  = 0b00000000000000000000001000000000, // 0x00000200
	CUSTOM_RESOURCE        = 0b00000000000000000000010000000000, // 0x00000400

	D3D_RESOURCE_MASK      = 0b00000000000000000000011111111110, // 0x000007FE

	// Swap chains
	SWAP_CHAIN             = 0b00000000000000000000100000000000, // 0x00000800 - Meaning depends on whether or not upscaling has run yet this frame
	REAL_SWAP_CHAIN        = 0b00000000000000000001000000000000, // 0x00001000 - need this for upscaling used with "r_bb"
	FAKE_SWAP_CHAIN        = 0b00000000000000000010000000000000, // 0x00002000 - need this for upscaling used with "f_bb"
	
	SWAP_CHAIN_MASK        = 0b00000000000000000011100000000000, // 0x00003800

	// Special resources / pseudo-resources
	INI_PARAMS             = 0b00000000000000000100000000000000, // 0x00004000
	CURSOR_MASK            = 0b00000000000000001000000000000000, // 0x00008000
	CURSOR_COLOR           = 0b00000000000000010000000000000000, // 0x00010000
	THIS_RESOURCE          = 0b00000000000000100000000000000000, // 0x00020000
	POOL                   = 0b00000000000001000000000000000000, // 0x00040000
	CPU                    = 0b00000000000010000000000000000000, // 0x00080000
	VARIABLE               = 0b00000000000100000000000000000000, // 0x00100000

	SPECIAL_RESOURCE_MASK  = 0b00000000000111111100000000000000, // 0x001FC000

};
SENSIBLE_ENUM(ResourceCopyTargetType);
static EnumName_t<const wchar_t*, ResourceCopyTargetType> ResourceCopyTargetTypeNames[] = {
	{L"Empty", ResourceCopyTargetType::EMPTY},
	{L"ConstantBuffer", ResourceCopyTargetType::CONSTANT_BUFFER},
	{L"ShaderResource", ResourceCopyTargetType::SHADER_RESOURCE},
	{L"VertexBuffer", ResourceCopyTargetType::VERTEX_BUFFER},
	{L"IndexBuffer", ResourceCopyTargetType::INDEX_BUFFER},
	{L"StreamOutput", ResourceCopyTargetType::STREAM_OUTPUT},
	{L"RenderTarget", ResourceCopyTargetType::RENDER_TARGET},
	{L"DepthStencilTarget", ResourceCopyTargetType::DEPTH_STENCIL_TARGET},
	{L"UnorderedAccessView", ResourceCopyTargetType::UNORDERED_ACCESS_VIEW},
	{L"CustomResource", ResourceCopyTargetType::CUSTOM_RESOURCE},
	{L"IniParams", ResourceCopyTargetType::INI_PARAMS},
	{L"CursorMask", ResourceCopyTargetType::CURSOR_MASK},
	{L"CursorColor", ResourceCopyTargetType::CURSOR_COLOR},
	{L"ThisResource", ResourceCopyTargetType::THIS_RESOURCE},
	{L"Pool", ResourceCopyTargetType::POOL},
	{L"SwapChain", ResourceCopyTargetType::SWAP_CHAIN},
	{L"RealSwapChain", ResourceCopyTargetType::REAL_SWAP_CHAIN},
	{L"FakeSwapChain", ResourceCopyTargetType::FAKE_SWAP_CHAIN},
	{L"CPU", ResourceCopyTargetType::CPU},

	{NULL, ResourceCopyTargetType::INVALID} // End of list marker
};

enum class ResourceCopyTargetEvaluationMode : uint32_t {
	INVALID                   = 0b00000000000000000000000000000000,

	// RESOURCE
	RESOURCE                  = 0b00000000000000000000000000000001,
	RESOURCE_IDENTITY         = 0b00000000000000000000000000000010,
	RESOURCE_STRIDE           = 0b00000000000000000000000000000100,
	RESOURCE_SOURCE_STRIDE    = 0b00000000000000000000000000001000,
	RESOURCE_SIZE             = 0b00000000000000000000000000010000,
	RESOURCE_OFFSET           = 0b00000000000000000000000000100000,
	RESOURCE_REGION_HASH      = 0b00000000000000000000000001000000,
	RESOURCE_SPATIAL_HASH     = 0b00000000000000000000000010000000,
	RESOURCE_REGION           = 0b00000000000000000000000100000000,
	RESOURCE_FORMAT           = 0b00000000000000000000001000000000,
	RESOURCE_WIDTH            = 0b00000000000000000000010000000000,
	RESOURCE_HEIGHT           = 0b00000000000000000000100000000000,
	RESOURCE_ARRAY            = 0b00000000000000000001000000000000,
	RESOURCE_MIPS             = 0b00000000000000000010000000000000,
	RESOURCE_BIND_FLAGS       = 0b00000000000000000100000000000000,
	RESOURCE_UINT             = 0b00000000000000001000000000000000,
	RESOURCE_HAMMING_DISTANCE = 0b00000000000000010000000000000000,
	RESOURCE_FLOAT            = 0b00000000000000100000000000000000,
	RESOURCE_FINGERPRINT_DISTANCE = 1u << 30,
	RESOURCE_MASK             = 0b01000000000000111111111111111111,

	// POOL
	POOL_IDENTITY             = 0b00000000000001000000000000000000,
	POOL_SIZE                 = 0b00000000000010000000000000000000,
	POOL_INDEX                = 0b00000000000100000000000000000000,
	POOL_FULL_RANGE_RESOURCE  = 0b00000000001000000000000000000000,
	POOL_FULL_RANGE_VARIABLE  = 0b00000000010000000000000000000000,
	POOL_LAST_FRAME           = 0b00000000100000000000000000000000,
	POOL_RANGE                = 0b00000001000000000000000000000000, // PoolFoo[$a:$b]

	POOL_MASK                 = 0b00000001111111000000000000000000,

	// VARIABLE
	VARIABLE                  = 0b00000010000000000000000000000000,

	// LAYOUT
	LAYOUT_ELEMENT_FORMAT     = 0b00000100000000000000000000000000,
	LAYOUT_ELEMENT_OFFSET     = 0b00001000000000000000000000000000,

	// PIPELINE SLOT
	SLOT_RANGE                = 0b00010000000000000000000000000000, // ps-t[$a:$b]
	SLOT_FILTER               = 0b00100000000000000000000000000000, // ps-t[FilterA]
};
SENSIBLE_ENUM(ResourceCopyTargetEvaluationMode);
static EnumName_t<const wchar_t*, ResourceCopyTargetEvaluationMode> ResourceCopyTargetEvaluationModeNames[] = {
	{L"Resource", ResourceCopyTargetEvaluationMode::RESOURCE},
	{L"ResourceIdentity", ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY},
	{L"ResourceStride", ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE},
	{L"ResourceSourceStride", ResourceCopyTargetEvaluationMode::RESOURCE_SOURCE_STRIDE},
	{L"ResourceSize", ResourceCopyTargetEvaluationMode::RESOURCE_SIZE},
	{L"ResourceOffset", ResourceCopyTargetEvaluationMode::RESOURCE_OFFSET},
	{L"ResourceRegionHash", ResourceCopyTargetEvaluationMode::RESOURCE_REGION_HASH},
	{L"ResourceSpatialHash", ResourceCopyTargetEvaluationMode::RESOURCE_SPATIAL_HASH},
	{L"ResourceFormat", ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT},
	{L"ResourceWidth", ResourceCopyTargetEvaluationMode::RESOURCE_WIDTH},
	{L"ResourceHeight", ResourceCopyTargetEvaluationMode::RESOURCE_HEIGHT},
	{L"ResourceArray", ResourceCopyTargetEvaluationMode::RESOURCE_ARRAY},
	{L"ResourceMips", ResourceCopyTargetEvaluationMode::RESOURCE_MIPS},
	{L"ResourceFingerprintDistance", ResourceCopyTargetEvaluationMode::RESOURCE_FINGERPRINT_DISTANCE},
	{L"ResourceHammingDistance", ResourceCopyTargetEvaluationMode::RESOURCE_HAMMING_DISTANCE},
	{L"ResourceBindFlags", ResourceCopyTargetEvaluationMode::RESOURCE_BIND_FLAGS},
	{L"ResourceUint", ResourceCopyTargetEvaluationMode::RESOURCE_UINT},
	{L"ResourceFloat", ResourceCopyTargetEvaluationMode::RESOURCE_FLOAT},

	{L"PoolIdentity", ResourceCopyTargetEvaluationMode::POOL_IDENTITY},
	{L"PoolSize", ResourceCopyTargetEvaluationMode::POOL_SIZE},
	{L"PoolIndex", ResourceCopyTargetEvaluationMode::POOL_INDEX},
	{L"PoolFullRangeResource", ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_RESOURCE},
	{L"PoolFullRangeVariable", ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE},
	{L"PoolRange", ResourceCopyTargetEvaluationMode::POOL_RANGE},
	{L"SlotRange", ResourceCopyTargetEvaluationMode::SLOT_RANGE},

	{L"Variable", ResourceCopyTargetEvaluationMode::VARIABLE},

	{L"LayoutElementFormat", ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT},
	{L"LayoutElementOffset", ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET},

	{NULL, ResourceCopyTargetEvaluationMode::INVALID} // End of list marker
};

class CommandListExpression;

struct MemberArg
{
	enum class Type {
		None = 0,
		Float,
		Signed,
		Unsigned,
		String,
		Hash,
		Resource,
		Filter,
	};

	MemberArg();
	~MemberArg();
	MemberArg(MemberArg&&) noexcept;
	MemberArg& operator=(MemberArg&&) noexcept;

	Type type = Type::None;
	float constant_value = 0.0f;
	const float *variable = nullptr;

	unique_ptr<CommandListExpression> expression;

	std::wstring constant_string;
	uint64_t constant_hash = 0;
	std::unique_ptr<ResourceCopyTarget> resource;
	std::unique_ptr<ResourceFilterTarget> filter;

	float GetValue(CommandListState* state);
	const std::wstring& GetString() const;
};

enum class IniParserResult : uint8_t {
	TOKEN_NOT_FOUND = 0,
	TOKEN_FOUND = 1,
	SYNTAX_ERROR = 2,
};


class SyntaxTarget
{
public:
	static constexpr size_t MAX_MEMBER_ARGS_COUNT = 4;
	std::array<MemberArg, MAX_MEMBER_ARGS_COUNT> member_args{};

private:
	static IniParserResult extract_arguments(const wchar_t* target, size_t& length, const wchar_t*& args_start, const wchar_t*& args_end);
	static bool suffix_equals(const wchar_t* str, size_t len, const wchar_t* suffix, size_t suffix_len);

protected:

    template<typename Mode>
    struct MemberInfo {
        const wchar_t* keyword;
        size_t len;
        Mode mode;
        std::array<MemberArg::Type, MAX_MEMBER_ARGS_COUNT> args{};

        size_t num_args() const
        {
            size_t n = 0;
            while (n < args.size() && args[n] != MemberArg::Type::None)
                ++n;
            return n;
        }
    };

    template<typename Mode>
    bool ParseMemberArguments(
        const MemberInfo<Mode>& member,
        const wchar_t* args_start,
        const wchar_t* args_end,
        const wstring* ini_namespace,
        CommandListScope* scope);

	template<typename Mode, size_t N>
	IniParserResult ParseTargetMember(
		const MemberInfo<Mode>(&members)[N],
		const wchar_t*& target,
		size_t& length,
		wstring& temp_target,
		Mode& evaluation_mode,
		const wstring* ini_namespace,
		CommandListScope* scope);
};


enum class ShaderTargetEvaluationMode : uint32_t {
	INVALID            = 0b00000000000000000000000000000000,

	SHADER             = 0b00000000000000000000000000000001,

	DCL_CB_MASK        = 0b00000000000000000000000000000010,
	DCL_CB_TYPE        = 0b00000000000000000000000000000100,
	DCL_CB_SIZE        = 0b00000000000000000000000000001000,

	DCL_SRV_MASK       = 0b00000000000000000000000000010000,
	DCL_SRV_TYPE       = 0b00000000000000000000000000100000,
	DCL_SRV_DIMENSION  = 0b00000000000000000000000001000000,
	DCL_SRV_STRIDE     = 0b00000000000000000000000010000000,
	DCL_SRV_SAMPLED    = 0b00000000000000000000000100000000,
	DCL_SRV_SET        = 0b00000000000000000000001000000000,
	DCL_SRV_ORIGINAL_FORMAT = 0b00000000000000000000010000000000,

	DCL_CB_SLOT_COUNT  = 0b00000000000000000000100000000000,
	DCL_CB_FIRST_SLOT  = 0b00000000000000000001000000000000,
	DCL_CB_LAST_SLOT   = 0b00000000000000000010000000000000,

	DCL_SRV_SLOT_COUNT = 0b00000000000000000100000000000000,
	DCL_SRV_FIRST_SLOT = 0b00000000000000001000000000000000,
	DCL_SRV_LAST_SLOT  = 0b00000000000000010000000000000000,
	DCL_TARGET_COUNT   = 0b00000000000000100000000000000000,
	MATERIAL_SLOT      = 0b00000000000001000000000000000000,
	SAMPLE_BIAS        = 0b00000000000010000000000000000000,
	SAMPLE_BIAS_RUN    = 0b00000000000100000000000000000000,
	DISCARD_COUNT      = 0b00000000001000000000000000000000,
	MATERIAL_PASS      = 0b00000000010000000000000000000000,
	SAMPLE_AFTER_DISCARD = 0b00000000100000000000000000000000,
	SAMPLE_IDENTITY    = 0b00000001000000000000000000000000,
	BRANCH_PAIR        = 0b00000010000000000000000000000000,
	OUTPUT_SAMPLE      = 0b00000100000000000000000000000000,
	SAMPLE_COUNT       = 0b00001000000000000000000000000000,
};
SENSIBLE_ENUM(ShaderTargetEvaluationMode);
//static EnumName_t<const wchar_t*, ShaderTargetEvaluationMode> ShaderTargetEvaluationModeNames[] = {
//	{L"Shader", ShaderTargetEvaluationMode::SHADER},
//
//	{NULL, ShaderTargetEvaluationMode::INVALID} // End of list marker
//};


class ShaderTarget : public SyntaxTarget
{
public:
	using MemberInfo = SyntaxTarget::MemberInfo<ShaderTargetEvaluationMode>;

	ShaderTargetEvaluationMode evaluation_mode = ShaderTargetEvaluationMode::SHADER;
	struct TextureLayout *layout = nullptr;
	wchar_t shader_type = L'\0';

	bool ParseTarget(const wchar_t* target, bool is_source, const wstring* ini_namespace, CommandListScope* scope);

private:
	IniParserResult ParseTargetMember(const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope);
	IniParserResult ParseShaderPipelineSlot(const wchar_t*& target, size_t length, bool is_source);
};


// A resource and how to read it: the view it came from,
// plus the buffer layout that neither of them always knows on its own.
// A structured buffer's stride comes from the resource,
// a typed buffer's from the view's format,
// a constant buffer's region from the call that bound it.
// The copy pipeline passes all of this around as one value:
// every stage either forwards it untouched, or fills in what was still unknown.
struct ResourceCopyInfo {
	ID3D11Resource *resource = nullptr;
	ID3D11View *view = nullptr;
	UINT stride = 0;
	UINT offset = 0; // In bytes
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	UINT size = 0;   // In bytes

	ResourceCopyInfo() {}
	ResourceCopyInfo(ID3D11Resource *resource, ID3D11View *view, UINT stride = 0, UINT offset = 0,
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, UINT size = 0) :
		resource(resource), view(view), stride(stride), offset(offset), format(format), size(size)
	{}

	// Adopts the layout of the other side of the copy;
	// keeps the resource, view and size of this one:
	void TakeLayoutFrom(const ResourceCopyInfo &other)
	{
		stride = other.stride;
		offset = other.offset;
		format = other.format;
	}
};

// D3D11 keeps a resource's description behind a GetDesc() of its own per dimension,
// with no field in common between the four.
// This reads whichever one applies into the shape the <target>->Property accessors below ask about,
// so that each of them is left with only the property it is for.
struct ResourceDescInfo {
	static ResourceDescInfo Describe(ID3D11Resource *resource);
	D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
	UINT width = 0;       // ByteWidth for a buffer
	UINT height = 0;      // 1 for a 1D texture, 0 for a buffer
	UINT array_size = 0;  // 1D and 2D textures only
	UINT mip_levels = 0;  // Textures only
	UINT depth = 1;
	UINT samples = 1;
	UINT stride = 0;      // StructureByteStride, buffers only
	UINT bind_flags = 0;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // Buffers have none

	bool is_buffer() const { return dimension == D3D11_RESOURCE_DIMENSION_BUFFER; }
	// A 3D texture has depth where the other two have an array size,
	// so it is not one of these:
	bool has_array() const
	{
		return dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D
			|| dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D;
	}
	bool is_texture() const
	{
		return has_array() || dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
	}
};

// What two property reads have to agree on to be reading the same resource.
// Not the ResourceCopyTarget itself:
// every operand of an expression holds its own copy of the target it reads,
// so `ps-t0->Width` and `ps-t0->Height` arrive as two targets naming one slot.
// Every field is a plain member of the target, so building a key resolves nothing and costs nothing.
struct ResolvedResourceKey {
	ResourceCopyTargetType type = ResourceCopyTargetType::INVALID;
	wchar_t shader_type = L'\0';
	unsigned slot = 0;
	// A custom resource named directly, or indexed statically (PoolFoo[0]):
	const CustomResource *custom_resource = nullptr;
	// A bare pool, which answers for its template, and tells two of them apart:
	const CustomResourcePool *pool = nullptr;

	bool operator==(const ResolvedResourceKey &other) const
	{
		return type == other.type && shader_type == other.shader_type
			&& slot == other.slot && custom_resource == other.custom_resource
			&& pool == other.pool;
	}
};

// A target resolved to what it holds, with the description read off it at most once however many properties ask,
// and the texture filter index worked out at most once however many conditions compare it.
// Owns the references it resolved.
struct ResolvedResource {
	ResolvedResource() = default;
	ResolvedResource(const ResolvedResource &) = delete;
	ResolvedResource &operator=(const ResolvedResource &) = delete;

	ResolvedResourceKey key;
	ResourceCopyInfo info;

	// Only once info.resource is known to be there:
	// a target with nothing bound resolves to no resource, and has no description to read:
	const ResourceDescInfo &Description();

	// What `o0 == 1234` compares:
	// the filter_index of the highest priority [TextureOverride] matching this resource,
	// which costs a handle info lookup, the global lock and a walk of its candidates to work out.
	// Filled by the first condition that asks, read by the rest.
	bool FilterIndex(float *filter_index) const;
	void SetFilterIndex(float filter_index);

	void Release();

private:
	ResourceDescInfo desc;
	bool described = false;
	float filter = 0.0f;
	bool filtered = false;
};

// A resolve made for one read, which the read is finished with at the end of its scope:
// released here unless it is one the run keeps.
class ResolvedResourceRead {
public:
	ResolvedResourceRead(ResourceCopyTarget &target, CommandListState *state, CustomResource *custom_resource = nullptr);
	~ResolvedResourceRead();
	ResolvedResourceRead(const ResolvedResourceRead &) = delete;
	ResolvedResourceRead &operator=(const ResolvedResourceRead &) = delete;

	ResolvedResource *operator->() { return resolved; }
	ResolvedResource &operator*() { return *resolved; }

private:
	// Where a resolve goes when the run has no cache to keep it in:
	ResolvedResource local;
	ResolvedResource *resolved;
};

class ResourceCopyTarget : public SyntaxTarget
{
public:
    using MemberInfo = SyntaxTarget::MemberInfo<ResourceCopyTargetEvaluationMode>;

	ResourceCopyTarget();
	~ResourceCopyTarget();
	ResourceCopyTarget(ResourceCopyTarget&&) noexcept;
	ResourceCopyTarget& operator=(ResourceCopyTarget&&) noexcept;

	ResourceCopyTargetType type = ResourceCopyTargetType::INVALID;
	ResourceCopyTargetEvaluationMode evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
	wchar_t shader_type = L'\0';
	unsigned slot = 0;
	uint32_t lod_texture = 0;

	CustomResourcePool* custom_resource_pool = nullptr;
	std::unique_ptr<CommandListExpression> pool_dynamic_index_expression;

	// Pipeline slot given as an expression (ps-t[$i]); slot is resolved
	// at runtime and must stay below max_slot:
	std::unique_ptr<CommandListExpression> slot_expression;
	unsigned max_slot = 0;

	// Inclusive bounds for SLOT_RANGE (ps-t[$a:$b]) and POOL_RANGE
	// (PoolFoo[$a:$b]) targets. Null for a bare "ps-t" / "PoolFoo" side,
	// which inherits the other side's bounds:
	std::unique_ptr<CommandListExpression> range_start;
	std::unique_ptr<CommandListExpression> range_end;

	ResourceFilter* slot_filter = nullptr;

	bool forbid_view_cache = false;

	// allow_range: accept ps-t[$a:$b] / PoolFoo[$a:$b] / bare ps-t targets,
	// only meaningful for commands that iterate the range.
	bool ParseTarget(const wchar_t *target, bool is_source, const wstring *ini_namespace, CommandListScope* scope, bool allow_custom = true, bool allow_range = false);
	bool IsRange() const;

	// Slot for this draw, or UINT_MAX (with a warning) if a dynamic slot
	// expression is out of range:
	unsigned ResolveSlot(CommandListState *state);
	// Range bounds for this draw; false (with a warning) if invalid. Pool
	// bounds may be negative or past the end, they wrap like PoolFoo[-1]:
	bool ResolveRange(CommandListState *state, int *first, unsigned *count);
	// Pool size or slot count, whichever bounds this target's range:
	unsigned RangeLimit();

	void SetCustomResource(CustomResource* resource);
	// The section a target names, not one picked from a pool
	CustomResource* StaticCustomResource() const { return static_custom_resource; }

	template<typename StaticT, typename Getter>
	StaticT* GetPoolObject(StaticT* static_object, CommandListState* state, bool is_assignment, Getter getter);

	CustomResource* GetCustomResource(CommandListState* state, bool is_assignment = false);
	CommandListVariable* GetPoolVariable(CommandListState* state, bool is_assignment = false);
	ResourceFilter* GetSlotFilter() { return slot_filter ? slot_filter->ResolveFilter() : nullptr; };

	// What the target holds right now, with the layout it is bound with filled into info.
	// The caller owns a reference on the resource returned and on info->view,
	// and info->resource is left alone.
	// dst is only used to substantiate a custom resource with the bind flags its destination needs.
	// resolved_custom is the custom resource the caller has already resolved,
	// so that a dynamic pool index (PoolFoo[$i]) is evaluated once, not twice.
	ID3D11Resource *GetResource(CommandListState *state, ResourceCopyInfo *info, ResourceCopyTarget *dst=NULL,
			CustomResource *resolved_custom=NULL);
	void SetResource(CommandListState *state, const ResourceCopyInfo &binding, const UINT *source_stride = nullptr,
			const ResourceCopyOperation *operation = nullptr);

	void FindTextureOverrides(
			CommandListState *state,
			bool *resource_found,
			TextureOverrideMatches *matches);
	// The same matching, for a resource already resolved,
	// which is how a filter index comparison gets at it without resolving again:
	void MatchTextureOverrides(CommandListState *state, const ResourceCopyInfo &info, TextureOverrideMatches *matches);
	float TextureFilterIndex(CommandListState *state);

	float GetResourceId(CommandListState* state);
	float GetPoolId();
	float GetResourceStride(CommandListState* state);
	float GetResourceSize(CommandListState* state);
	float GetResourceOffset(CommandListState* state);
	float GetResourceRegionHash(CommandListState* state);
	float GetResourceSpatialHash(CommandListState* state);
	float GetResourceConstant(CommandListState* state, bool as_float);
	float GetResourceFormat(CommandListState* state);
	float GetResourceWidth(CommandListState* state);
	float GetResourceHeight(CommandListState* state);
	float GetResourceArray(CommandListState* state);
	float GetResourceMips(CommandListState* state);
	float GetResourceTextureDistance(CommandListState* state);
	D3D11_BIND_FLAG GetResourceBindFlags(CommandListState *state);
	float GetPoolElementLastFrame(CommandListState* state);

	D3D11_BIND_FLAG BindFlags(CommandListState *state, D3D11_RESOURCE_MISC_FLAG *misc_flags=NULL);

private:
	friend class ResolvedResourceRead;

	// What every <target>->Property accessor shares.
	// ResourceProperty() resolves the target, hands read() the resource, and releases what it resolved;
	// TryResolvePropertyMetadata() checks whether the property lookup can proceed;
	// BufferRegionOffset() is where in a buffer slot the contents start.
	template <typename ReadProperty>
	float ResourceProperty(CommandListState *state, ReadProperty read, CustomResource *custom_resource = nullptr);
	ResolvedResource *ResolveForProperty(CommandListState *state, ResolvedResource *local, CustomResource *custom_resource = nullptr);
	bool TryResolvePropertyMetadata(CommandListState *state, CustomResource **custom_resource);
	UINT BufferRegionOffset(CommandListState *state, const ResourceCopyInfo &info);

	void StoreInCustomResource(CommandListState *state, const ResourceCopyInfo &binding, const UINT *source_stride);

	bool AcceptParsedTarget(IniParserResult ret, bool allow_range) const;
	bool ParseRangeBounds(const wstring& text, size_t colon, const wstring* ini_namespace, CommandListScope* scope);
	IniParserResult ParseTargetPrefix(const wchar_t*& target, size_t& length);
	IniParserResult ParseTargetMember(const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope);
	IniParserResult ParseTargetPipelineSlot(const wchar_t*& target, size_t length, bool is_source, const wstring* ini_namespace, CommandListScope* scope);
	IniParserResult ParseTargetSlotExpression(const wchar_t* text, size_t length, const wstring* ini_namespace, CommandListScope* scope);
	IniParserResult ParseTargetCustomResource(const wchar_t*& target, size_t length, const wstring* ini_namespace, CommandListScope* scope);
	IniParserResult ParseTargetPool(const wchar_t*& target, size_t length, const wstring* ini_namespace, CommandListScope* scope, bool is_source);

	CustomResource* static_custom_resource = nullptr;  // Read access should go via GetCustomResource
	CommandListVariable* static_pool_variable = nullptr;
};

enum class ResourceCopyOptions {
	INVALID         = 0b0000000000000000,

	COPY            = 0b0000000000000001,
	RESOLVE_MSAA    = 0b0000000000001000,
	COPY_DESC       = 0b0000000010000000,
	REFERENCE       = 0b0000000000000010,
	
	COPY_MASK       = 0b0000000011001001, // Anything that implies a copy
	COPY_TYPE_MASK  = 0b0000000011001011, // Anything that implies a copy or a reference

	UNLESS_NULL     = 0b0000000000000100,
	MONO            = 0b0000000000100000,
	SET_VIEWPORT    = 0b0000000100000000,
	NO_VIEW_CACHE   = 0b0000001000000000,
	RAW_VIEW        = 0b0000010000000000,
	
	UNKNOWN         = 0b1000000000000000, // Parsing encountered unknown options
};
SENSIBLE_ENUM(ResourceCopyOptions);
static EnumName_t<const wchar_t *, ResourceCopyOptions> ResourceCopyOptionNames[] = {
	{L"copy", ResourceCopyOptions::COPY},
	{L"ref", ResourceCopyOptions::REFERENCE},
	{L"reference", ResourceCopyOptions::REFERENCE},
	{L"copy_desc", ResourceCopyOptions::COPY_DESC},
	{L"copy_description", ResourceCopyOptions::COPY_DESC},
	{L"unless_null", ResourceCopyOptions::UNLESS_NULL},
	{L"mono", ResourceCopyOptions::MONO},
	{L"set_viewport", ResourceCopyOptions::SET_VIEWPORT},
	{L"no_view_cache", ResourceCopyOptions::NO_VIEW_CACHE},
	{L"raw", ResourceCopyOptions::RAW_VIEW},

	// This one currently depends on device support for resolving the
	// given texture format (D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE), and
	// currently has no fallback, so we can't rely on it - don't encourage
	// people to use it and don't document it. TODO: Implement a fallback
	// using a shader to resolve any unsupported formats.
	{L"resolve_msaa", ResourceCopyOptions::RESOLVE_MSAA},

	{NULL, ResourceCopyOptions::INVALID} // End of list marker
};
// TODO: Add support for more behaviour modifiers, here's a few ideas
// off the top of my head - I don't intend to implement all these
// unless we have a proven need for them or maybe if they are trivial
// and have real potential to be useful later. For now they are just
// food for thought:
//
// view_format= - override DXGI Format when creating a view
// if_dest_is_null - only perform the operation if the destination is not currently assigned
// if_dest_is_compatible - only perform the operation if the destination exists, and is compatible with the source
// if_dest_is_null_or_incompatible - only perform the operation if the destination is not currently assigned, or is incompatible
// copy_subresource_region=... - Use copy_subresource_region instead of copy_resource
// mip_map, array, etc. - create a view that exposes only part of the resource
// overwrite - instead of creating a new resource for a copy operation, overwrite the resource already assigned to the destination (if it exists and is compatible)


enum class ResourceFilterTargetType : uint32_t {
	INVALID = 0b00000000000000000000000000000000,

	FILTER = 0b00000000000000000000000000000001,
	EMPTY = 0b00000000000000000000000000000010,
};
SENSIBLE_ENUM(ResourceFilterTargetType);
static EnumName_t<const wchar_t*, ResourceFilterTargetType> ResourceFilterTypeNames[] = {
	{L"Filter", ResourceFilterTargetType::FILTER},
	{L"Empty", ResourceFilterTargetType::EMPTY},

	{NULL, ResourceFilterTargetType::INVALID} // End of list marker
};

enum class ResourceFilterTargetEvaluationMode : uint32_t {
	INVALID         = 0b00000000000000000000000000000000,

	FILTER_IDENTITY = 0b00000000000000000000000000000001,
	FORMAT          = 0b00000000000000000000000000000010,
	CONFIDENCE      = 0b00000000000000000000000000000100,
};
SENSIBLE_ENUM(ResourceFilterTargetEvaluationMode);
static EnumName_t<const wchar_t*, ResourceFilterTargetEvaluationMode> ResourceFilterTargetEvaluationModeNames[] = {
	{L"FilterIdentity", ResourceFilterTargetEvaluationMode::FILTER_IDENTITY},
	{L"Format", ResourceFilterTargetEvaluationMode::FORMAT},
	{L"Confidence", ResourceFilterTargetEvaluationMode::CONFIDENCE},

	{NULL, ResourceFilterTargetEvaluationMode::INVALID} // End of list marker
};

class ResourceFilterTarget : public SyntaxTarget
{
public:
	using MemberInfo = SyntaxTarget::MemberInfo<ResourceFilterTargetEvaluationMode>;

	ResourceFilterTargetType type = ResourceFilterTargetType::INVALID;
	ResourceFilterTargetEvaluationMode evaluation_mode = ResourceFilterTargetEvaluationMode::INVALID;

	bool ParseTarget(const wchar_t* target, bool is_source, const wstring* ini_namespace, CommandListScope* scope);
	ResourceFilter* GetFilter() { return filter ? filter->ResolveFilter() : nullptr; }

	float GetFilterId(CommandListState* state);

	ResourceFilter* filter = nullptr;

private:
	IniParserResult ParseTargetPrefix(const wchar_t*& target, size_t& length);
	IniParserResult ParseTargetMember(const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope);
};


class ResourceFilterCopyOperation : public CommandListCommand {
public:
	ResourceFilterTarget src;
	ResourceFilterTarget dst;
	ResourceCopyOptions options;

	void CopyFilterToFilter(CommandListState* state);

	void run(CommandListState*) override;

private:
	ResourceFilter* failed_root = nullptr;
};


// What a ResourceCopyOperation would have bound to its destination slot,
// collected by a batch so several slots can be set with one call. The
// references are owned by the batch.
struct DeferredBinding {
	ID3D11Resource *resource = nullptr;
	ID3D11View *view = nullptr;
	UINT offset = 0;   // Constant buffers only, in bytes
	UINT size = 0;
	bool assigned = false; // false: unless_null kept the current binding
};

// Which side of a batchable copy the batch owns:
// a bind batch drives the destination slot, a fetch batch reads the source.
// Everything in the optimiser that differs between the two is selected by this.
enum class BatchDirection {
	Bind,
	Fetch,
};

// Where a copy keeps the resource and view it creates between runs.
// Normally they live in the ResourceCopyOperation, so each line gets its own.
// A copy to a custom resource caches them on the custom resource instead,
// so that several lines copying to the same destination share one resource.
struct ResourceCopyCache {
	CustomResource *source = nullptr;
	D3D11_RESOURCE_DIMENSION source_dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
	UINT view_byte_count = 0;
	UINT source_stride = 0;
	bool source_region = false;
	bool video_destination = false;
	Microsoft::WRL::ComPtr<ID3D11Resource> video_resource;
	Microsoft::WRL::ComPtr<ID3D11View> video_view;
	CustomResource *custom_resource = nullptr; // Only a custom resource destination has one
	ID3D11Resource **resource = nullptr;
	ID3D11Device **device = nullptr;           // Only a custom resource records it
	ResourcePool *pool = nullptr;
	ID3D11View **view = nullptr;
};

class ResourceCopyOperation : public CommandListCommand {
public:
	ResourceCopyTarget src;
	ResourceCopyTarget dst;
	ResourceCopyOptions options;

	const CustomResource *fixed_source = nullptr;
	ID3D11Resource *cached_resource;
	ResourcePool resource_pool;
	ID3D11View *cached_view;

	// The view this operation last failed to create with E_INVALIDARG. The
	// same call for the same resource fails the same way, and a failed view
	// creation costs microseconds in the runtime: a mod that binds a buffer
	// without a format to a t slot would otherwise try again every draw.
	// Holds a reference so that the address cannot pass to another resource.
	struct FailedView {
		ID3D11Resource *resource;
		ResourceCopyTargetType type;
		UINT stride, offset, size;
		DXGI_FORMAT format;
		ResourceCopyOptions options;
	} failed_view = {};

	ResourceCopyOperation();
	~ResourceCopyOperation();
	CustomResource *StaticFileReference() const;

	bool CopyResourceToResource(CommandListState* state, const ResourceCopyInfo& src_info, DeferredBinding *deferred = nullptr);
	void CopyResourceToPool(CommandListState* state, const ResourceCopyInfo& src_info, DeferredBinding *deferred = nullptr);
	// Copies a resolved source to the destination,
	// then releases what the caller got from GetResource():
	void CopyResolvedSource(CommandListState* state, const ResourceCopyInfo& src_info, DeferredBinding *deferred = nullptr);

	void run(CommandListState*) override;
	bool optimise(HackerDevice *device) override;
	virtual void RunWithBinding(CommandListState *state, DeferredBinding *deferred);
	// Used by ShaderResourceFetchBatch, which fetched the source itself:
	virtual void RunWithSource(CommandListState* state, ID3D11Resource* src_resource, ID3D11View* src_view);
	// The slot a batch groups this operation by.
	// A folded if/elif/else chain overrides it:
	// the slot it drives is its branches', not its own.
	virtual const ResourceCopyTarget& BatchTarget(BatchDirection direction) const;
	virtual bool IsBatchable() const { return !dst.lod_texture; }

private:
	// src_info by value: each destination refines its own copy of it.
	bool CopyResourceToTarget(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo src_info, DeferredBinding *deferred);

	// The stages of CopyResourceToTarget(), in the order it runs them:
	bool PrepareDestination(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo* src_info, ResourceCopyCache* cache);
	bool WithinCopyBudget(CommandListState* state, CustomResource* custom_resource);
	void LogBindFlags(CommandListState* state, ResourceCopyTarget& dst_target, const ResourceCopyCache& cache, const ResourceCopyInfo& src_info);
	bool CopyToCachedResource(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo* src_info, const ResourceCopyCache& cache, ResourceCopyInfo* dst_info);
	void ReferenceSource(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo* src_info, const ResourceCopyCache& cache, ResourceCopyInfo* dst_info);
	bool BindCopyResult(CommandListState* state, ResourceCopyTarget& dst_target, const ResourceCopyInfo& src_info, ResourceCopyCache& cache, ResourceCopyInfo* dst_info, DeferredBinding *deferred);
	void SetOrDeferResource(CommandListState* state, ResourceCopyTarget& dst_target, const ResourceCopyInfo& binding, DeferredBinding *deferred);
	bool TryBindReference(CommandListState *state, DeferredBinding *deferred);
	ResourceCopyTargetType ViewTargetType(CommandListState *state, const ResourceCopyTarget &target) const;
	bool RepeatsFailedView(CommandListState *state, const ResourceCopyTarget &target, ID3D11Resource *resource, UINT stride, UINT offset, DXGI_FORMAT format, UINT size) const;
	void NoteFailedView(CommandListState *state, const ResourceCopyTarget &target, ID3D11Resource *resource, UINT stride, UINT offset, DXGI_FORMAT format, UINT size);
};

// Adjacent resource copies between a contiguous range of shader resource
// slots and custom resources, merged by the optimiser into a single
// XXGet/SetShaderResources call. The operations still resolve their own
// views and run in ini order, so duplicate slots and unless_null keep their
// sequential meaning.
class ShaderResourceBatch : public CommandListCommand {
public:
	wchar_t shader_type = L'\0';
	unsigned first_slot = 0;
	unsigned count = 0;
	// Bind only: at least one operation is unless_null, so the batch reads
	// the current bindings of its whole range first and only overwrites the
	// slots whose operation actually assigned something. Everything else
	// (unless_null slots with a null source, gaps between slots) is written
	// back as it was:
	bool prefetch_current_bindings = false;
	std::vector<std::shared_ptr<ResourceCopyOperation>> operations;
};

// "<stage>-tN = ref ResourceFoo" lines: one XXSetShaderResources
class ShaderResourceBindBatch : public ShaderResourceBatch {
public:
	bool null_only = false;
	bool fixed_references = false;
	void run(CommandListState*) override;

private:
	bool TryBindReferences(CommandListState *state, unsigned first);
};

// "ResourceFoo = ref <stage>-tN" lines: one XXGetShaderResources
class ShaderResourceFetchBatch : public ShaderResourceBatch {
public:
	void run(CommandListState*) override;
};

// One branch of an if/elif/else chain folded into a ConditionalSlotCopyOperation:
// condition is NULL for the unconditional terminal branch,
// the else, or the "no branch taken" sentinel below.
// op is NULL when that branch makes no assignment at all:
// a missing else leaves the current binding, the same as unless_null.
struct ConditionalSlotBranch {
	class IfCommand *condition;
	std::shared_ptr<ResourceCopyOperation> op;
};

// A chain of if/elif/else where every reachable branch targets the same slot,
// always a fixed one, folded by the optimiser into a single operation.
// It can then sit inside a ShaderResourceBindBatch/FetchBatch,
// instead of acting as a hard break.
//
// The conditions are evaluated at run time, and whichever branch matched runs.
// Its own dst/src are never used:
// the copy belongs to the branch, and the batch groups by BatchTarget().
class ConditionalSlotCopyOperation : public ResourceCopyOperation {
public:
	BatchDirection direction = BatchDirection::Bind;
	std::vector<ConditionalSlotBranch> branches;
	// The chain this was folded from, held for two reasons:
	// `branches` borrows the original conditions,
	// and an operation left out of a batch goes back in as the chain itself:
	std::shared_ptr<CommandListCommand> source_if;

	void RunWithBinding(CommandListState *state, DeferredBinding *deferred) override;
	void RunWithSource(CommandListState* state, ID3D11Resource* src_resource, ID3D11View* src_view) override;
	const ResourceCopyTarget& BatchTarget(BatchDirection direction) const override;

private:
	// The branch whose condition holds, or NULL when no branch is taken:
	ConditionalSlotBranch* MatchingBranch(CommandListState *state);
};

void merge_shader_resource_batches(CommandList *command_list);

// "<stage>-t[$a:$b] = ref PoolFoo[$c:$d]" / "= ref ResourceFoo" / "= null" and
struct SlotRangeBindings;

// "PoolFoo[$c:$d] = ref <stage>-t[$a:$b]" for t, u and cb slots. Bounds are
// evaluated per run and the whole range goes through one XXGet/Set call.
class SlotRangeCopyOperation : public CommandListCommand {
public:
	ResourceCopyTarget src;
	ResourceCopyTarget dst;
	ResourceCopyOptions options = ResourceCopyOptions::INVALID;

	~SlotRangeCopyOperation();

	void run(CommandListState*) override;
	bool optimise(HackerDevice *device) override;

private:
	// One cached view per slot for binds that need a view of the slot's
	// type created for the source resource:
	std::vector<ID3D11View*> cached_views;
	// Plain ref copies are done inline; anything else runs a regular
	// single slot operation per slot and only shares the bind call:
	std::vector<std::unique_ptr<ResourceCopyOperation>> slot_ops;

	bool UsesSlotOps() const;
	ResourceCopyOperation* SlotOp(unsigned index, unsigned slot);
	void RunBind(CommandListState *state, unsigned first, unsigned count, int pool_first);
	void RunFetch(CommandListState *state, unsigned first, unsigned count, int pool_first);
	// One slot of the range each, index into the bindings and slot on the
	// pipeline. The fetch pair borrows the slot's resource from the caller:
	void BindSlotOp(CommandListState *state, SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *source);
	void BindSlotRef(CommandListState *state, SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *source);
	void FetchSlotOp(CommandListState *state, const SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *element, ID3D11Resource *resource);
	void FetchSlotRef(CommandListState *state, const SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *element, ID3D11Resource *resource);
	ID3D11View* ViewForSlot(CommandListState *state, unsigned index, ID3D11Resource *resource, ID3D11View *src_view);
};


class PoolRangeCopyOperation final : public CommandListCommand {
public:
	ResourceCopyTarget src;
	ResourceCopyTarget dst;
	ResourceCopyOptions options = ResourceCopyOptions::INVALID;

	void run(CommandListState *state) override;
	bool optimise(HackerDevice *device) override;
};

class PoolCopyOperation : public CommandListCommand {
public:
	ResourceCopyTarget src;
	ResourceCopyTarget dst;
	ResourceCopyOptions options;

	void CopyPoolToPool(CommandListState* state);

	void run(CommandListState*) override;

private:
	CustomResourcePool* failed_root = nullptr;
};

class SnapshotInitialTexturesOperation : public CommandListCommand
{
public:
	void run(CommandListState* state) override;
};

class RestoreInitialTexturesOperation : public ResourceCopyOperation
{
public:
	RestoreInitialTexturesOperation();

	void run(CommandListState* state) override;

	bool IsBatchable() const override { return false; }
};

class SlotFilterOperation : public ResourceCopyOperation
{
public:
	static constexpr UINT SLOT_COUNT = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;

	void OverrideMatchingTextures(CommandListState* state);

	void run(CommandListState*) override;

	bool IsBatchable() const override { return false; }
};

class LayoutElementOperation : public CommandListCommand {
public:
	ResourceCopyTarget dst;
	InputLayoutElementOverride override;

	LayoutElementOperation() {};
	~LayoutElementOperation() {};

	void run(CommandListState*) override;
};

class ResourceStagingOperation : public ResourceCopyOperation {
public:
	bool staging;

	ResourceStagingOperation();

	HRESULT map(CommandListState *state, D3D11_MAPPED_SUBRESOURCE *map);
	void unmap(CommandListState *state);
};

class CommandListToken {
public:
	wstring token;
	size_t token_pos;

	CommandListToken(size_t token_pos, wstring token=L"") :
		token_pos(token_pos), token(token)
	{}
	virtual ~CommandListToken() {}; // Because C++
};

// Expression nodes that are evaluatable - nodes start off as non-evaluatable
// tokens and are later transformed into evaluatable operators and operands
// that inherit from this class.
class CommandListOperand;

enum class StaticEvaluation {
	CONSTANT,
	INCLUDE_CONDITION,
	CONFIG_VALUE,
};

class CommandListEvaluatable {
public:
	// The object itself where it is an operand, for whoever evaluates it
	// to read a constant or a variable without a call, see
	// evaluate_operand_or_call():
	CommandListOperand *as_operand = NULL;

	virtual ~CommandListEvaluatable() {}; // Because C++

	virtual float evaluate(CommandListState *state, HackerDevice *device=NULL) = 0;
	virtual bool static_evaluate(float *ret, StaticEvaluation mode = StaticEvaluation::CONSTANT) = 0;
	virtual bool optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement) = 0;
};

// Indicates that this node can be used as an operand, checked when
// transforming operators to bind adjacent operands. Includes groups of syntax
// that as a whole could be an operand, such as everything between parenthesis,
// and even (transformed) operators. Essentially, everything that is or will
// eventually become evaluatable
class CommandListOperandBase {
public:
};

// Indicates this node requires finalisation - replaces syntax parsing trees
// with evaluatable operands and operators
class CommandListFinalisable {
public:
	virtual std::shared_ptr<CommandListEvaluatable> finalise() = 0;
};

// Signifies that a node contains other syntax trees that can be walked over.
// Keeping things simple by just returning a vector of contained syntax trees
// that the caller can iterate over - note that this vector will not iterate
// over all the tokens in those syntax trees, just the trees themselves.
// Alternatives are implementing our own iterator, or the visitor pattern.
class CommandListWalkable {
public:
	typedef std::vector<std::shared_ptr<CommandListWalkable>> Walk;
	virtual Walk walk() = 0;
};

class CommandListSyntaxTree :
	public CommandListToken,
	public CommandListOperandBase,
	public CommandListFinalisable,
	public CommandListWalkable {
public:
	typedef std::vector<std::shared_ptr<CommandListToken>> Tokens;
	Tokens tokens;

	CommandListSyntaxTree(size_t token_pos) :
		CommandListToken(token_pos)
	{}
	std::shared_ptr<CommandListEvaluatable> finalise() override;
	Walk walk() override;
};

// Placeholder for operator tokens from the tokenisation stage. These will all
// be transformed into proper operators later in the expression parsing, and
// there should be none left in the final tree.
class CommandListOperatorToken : public CommandListToken {
public:
	CommandListOperatorToken(size_t token_pos, wstring token=L"") :
		CommandListToken(token_pos, token)
	{}
};

// Base class for operators. Subclass this and provide a static pattern and
// concrete evaluate function to implement an operator, then use the factory
// template below to transform matching operator tokens into these.
class CommandListOperator :
	public CommandListOperatorToken,
	public CommandListEvaluatable,
	public CommandListFinalisable,
	public CommandListOperandBase,
	public CommandListWalkable {
public:
	std::shared_ptr<CommandListToken> lhs_tree;
	std::shared_ptr<CommandListToken> rhs_tree;
	std::shared_ptr<CommandListEvaluatable> lhs;
	std::shared_ptr<CommandListEvaluatable> rhs;

	CommandListOperator(
			std::shared_ptr<CommandListToken> lhs,
			CommandListOperatorToken &t,
			std::shared_ptr<CommandListToken> rhs
		) : CommandListOperatorToken(t), lhs_tree(lhs), rhs_tree(rhs)
	{}

	std::shared_ptr<CommandListEvaluatable> finalise() override;
	float evaluate(CommandListState *state, HackerDevice *device=NULL) override;
	bool static_evaluate(float *ret, StaticEvaluation mode = StaticEvaluation::CONSTANT) override;
	bool optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement) override;
	Walk walk() override;

	static const wchar_t* pattern() { return L"<IMPLEMENT ME>"; }
	virtual float evaluate(float lhs, float rhs) = 0;
};

// Abstract base factory class for defining operators. Statically instantiate
// the template below for each implemented operator.
class CommandListOperatorFactoryBase {
public:
	virtual const wchar_t* pattern() = 0;
	virtual std::shared_ptr<CommandListOperator> create(
			std::shared_ptr<CommandListToken> lhs,
			CommandListOperatorToken &t,
			std::shared_ptr<CommandListToken> rhs) = 0;
};

// Template factory class for defining operators. Statically instantiate this
// and pass it in a list to transform_operators to transform all matching
// operator tokens in the syntax tree into fully fledged operators
template <class T>
class CommandListOperatorFactory : public CommandListOperatorFactoryBase {
public:
	const wchar_t* pattern() override {
		return T::pattern();
	}

	std::shared_ptr<CommandListOperator> create(
			std::shared_ptr<CommandListToken> lhs,
			CommandListOperatorToken &t,
			std::shared_ptr<CommandListToken> rhs) override
	{
		return std::make_shared<T>(lhs, t, rhs);
	}
};

enum class ParamOverrideType {
	INVALID,
	VALUE,
	INI_PARAM,
	VARIABLE,
	RT_WIDTH,
	RT_HEIGHT,
	RES_WIDTH,
	RES_HEIGHT,
	WINDOW_WIDTH,
	WINDOW_HEIGHT,
	TEXTURE,	// Needs shader type and slot number specified in
	SHADER,		// [ShaderOverride]. [TextureOverride] sections can
			// specify filter_index=N to define the value passed in
			// here. Special values for no [TextureOverride]
			// section = 0.0, or [TextureOverride] with no
			// filter_index = 1.0
	VERTEX_COUNT,
	INDEX_COUNT,
	INSTANCE_COUNT,
	FIRST_VERTEX,
	FIRST_INDEX,
	FIRST_INSTANCE,
	THREAD_GROUP_COUNT_X,
	THREAD_GROUP_COUNT_Y,
	THREAD_GROUP_COUNT_Z,
	INDIRECT_OFFSET,
	DRAW_TYPE,
	CURSOR_VISIBLE,
	CURSOR_SCREEN_X, // Cursor in screen coordinates in pixels
	CURSOR_SCREEN_Y,
	CURSOR_WINDOW_X, // Cursor in window client area coordinates in pixels
	CURSOR_WINDOW_Y,
	CURSOR_X,        // Cursor position scaled so that client area is the range [0:1]
	CURSOR_Y,
	CURSOR_HOTSPOT_X,
	CURSOR_HOTSPOT_Y,
	TIME,
	SCISSOR_LEFT,   // May have an optional scissor rectangle index
	SCISSOR_TOP,    // specified, which is parsed in code, or not -
	SCISSOR_RIGHT,  // in which case it will match the keyword list
	SCISSOR_BOTTOM,
	HUNTING,
	FRAME_ANALYSIS,
	EFFECTIVE_DPI, // For calculating UI scaling factor on 4K+. Note not the same thing as raw DPI.
	SLI,
	STEREO_ACTIVE,
	STEREO_AVAILABLE,
	FRAME_NUMBER,
	DRAW_NUMBER,
	DISPATCH_NUMBER,
	FRAME_TIME,
	FPS,
	DX12,
	DLL_SAMPLER_SLOTS,
	DLL_GAME_TARGETS,
	DLL_GAME_TEXTURE_COPY,
	RESOURCE_FILTER,
};
static EnumName_t<const wchar_t *, ParamOverrideType> ParamOverrideTypeNames[] = {
	{L"rt_width", ParamOverrideType::RT_WIDTH},
	{L"rt_height", ParamOverrideType::RT_HEIGHT},
	{L"res_width", ParamOverrideType::RES_WIDTH},
	{L"res_height", ParamOverrideType::RES_HEIGHT},
	{L"window_width", ParamOverrideType::WINDOW_WIDTH},
	{L"window_height", ParamOverrideType::WINDOW_HEIGHT},
	{L"vertex_count", ParamOverrideType::VERTEX_COUNT},
	{L"index_count", ParamOverrideType::INDEX_COUNT},
	{L"instance_count", ParamOverrideType::INSTANCE_COUNT},
	{L"first_vertex", ParamOverrideType::FIRST_VERTEX},
	{L"first_index", ParamOverrideType::FIRST_INDEX},
	{L"first_instance", ParamOverrideType::FIRST_INSTANCE},
	{L"thread_group_count_x", ParamOverrideType::THREAD_GROUP_COUNT_X},
	{L"thread_group_count_y", ParamOverrideType::THREAD_GROUP_COUNT_Y},
	{L"thread_group_count_z", ParamOverrideType::THREAD_GROUP_COUNT_Z},
	{L"indirect_offset", ParamOverrideType::INDIRECT_OFFSET},
	{L"draw_type", ParamOverrideType::DRAW_TYPE},
	{L"cursor_showing", ParamOverrideType::CURSOR_VISIBLE},
	{L"cursor_screen_x", ParamOverrideType::CURSOR_SCREEN_X},
	{L"cursor_screen_y", ParamOverrideType::CURSOR_SCREEN_Y},
	{L"cursor_window_x", ParamOverrideType::CURSOR_WINDOW_X},
	{L"cursor_window_y", ParamOverrideType::CURSOR_WINDOW_Y},
	{L"cursor_x", ParamOverrideType::CURSOR_X},
	{L"cursor_y", ParamOverrideType::CURSOR_Y},
	{L"cursor_hotspot_x", ParamOverrideType::CURSOR_HOTSPOT_X},
	{L"cursor_hotspot_y", ParamOverrideType::CURSOR_HOTSPOT_Y},
	{L"time", ParamOverrideType::TIME},
	{L"scissor_left", ParamOverrideType::SCISSOR_LEFT},
	{L"scissor_top", ParamOverrideType::SCISSOR_TOP},
	{L"scissor_right", ParamOverrideType::SCISSOR_RIGHT},
	{L"scissor_bottom", ParamOverrideType::SCISSOR_BOTTOM},
	{L"hunting", ParamOverrideType::HUNTING},
	{L"frame_analysis", ParamOverrideType::FRAME_ANALYSIS},
	{L"effective_dpi", ParamOverrideType::EFFECTIVE_DPI},
	{L"sli", ParamOverrideType::SLI},
	{L"stereo_active", ParamOverrideType::STEREO_ACTIVE},
	{L"stereo_available", ParamOverrideType::STEREO_AVAILABLE},
	{L"frame_number", ParamOverrideType::FRAME_NUMBER},
	{L"draw_number", ParamOverrideType::DRAW_NUMBER},
	{L"dispatch_number", ParamOverrideType::DISPATCH_NUMBER},
	{L"frame_time", ParamOverrideType::FRAME_TIME},
	{L"fps", ParamOverrideType::FPS},
	{L"dx12", ParamOverrideType::DX12},
	{L"dll_game_targets", ParamOverrideType::DLL_GAME_TARGETS},
	{L"dll_game_texture_copy", ParamOverrideType::DLL_GAME_TEXTURE_COPY},
	{L"dll_sampler_slots", ParamOverrideType::DLL_SAMPLER_SLOTS},
	{L"resource_filter", ParamOverrideType::RESOURCE_FILTER},
	{NULL, ParamOverrideType::INVALID} // End of list marker
};
class CommandListOperand :
	public CommandListToken,
	public CommandListOperandBase,
	public CommandListEvaluatable {
	float process_texture_filter(CommandListState*);
	float process_shader_filter(CommandListState*);
	float evaluate_shader_bindings(CommandListState*, const struct ShaderBindings&);
	float process_resource_filter(CommandListState*);
public:
	// TODO: Break up into separate classes for each operand type
	ParamOverrideType type;
	float val;

	// For INI_PARAM type:
	float DirectX::XMFLOAT4::*param_component;
	int param_idx;

	// For VARIABLE type:
	float *var_ftarget;

	// For texture filters:
	ResourceCopyTarget texture_filter_target;
	ShaderTarget shader_target;
	ResourceFilterTarget filter_target;

	// For scissor rectangle:
	unsigned scissor;

	CommandListOperand(size_t pos, wstring token=L"") :
		CommandListToken(pos, token),
		type(ParamOverrideType::INVALID),
		val(FLT_MAX),
		param_component(NULL),
		param_idx(0),
		var_ftarget(NULL),
		scissor(0)
	{
		as_operand = this;
	}

	bool parse_float(std::wstring_view operand, const wstring* ini_namespace, CommandListScope* scope, size_t& out_length);
	bool parse_ini_param(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_variable(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_slot(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_target(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_shader(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_resource_filter(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_scissor(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);
	bool parse_ini_keywords(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope);

	float evaluate(CommandListState *state, HackerDevice *device=NULL) override;
	bool static_evaluate(float *ret, StaticEvaluation mode = StaticEvaluation::CONSTANT) override;
	bool optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement) override;
};

// One step of an expression evaluated as a stack machine, see
// CommandListExpression::compile()
struct ExpressionStep {
	enum class Kind : uint8_t {
		VALUE,
		VARIABLE,
		CALL,
		UNARY,
		BINARY,
	};

	Kind kind;
	// For UNARY and BINARY, which operator, where it is one that
	// evaluate() applies without a virtual call, else 0
	uint8_t fast_op;
	float value;
	union {
		const float *variable;
		CommandListEvaluatable *evaluatable;
		CommandListOperator *op;
	};
};

// Holds the resolves made during one command list run,
// so that every property read and every texture filter comparison of one resource shares a single resolve of it.
class ResolvedResourceScope {
public:
	explicit ResolvedResourceScope(CommandListState *state);
	~ResolvedResourceScope();
	ResolvedResourceScope(const ResolvedResourceScope &) = delete;
	ResolvedResourceScope &operator=(const ResolvedResourceScope &) = delete;

private:
	// A run reads a handful of distinct things: vb0, vb2, so0, a couple of slots, a custom resource or two.
	// Past that, a resolve happens as it did before rather than evicting anything.
	ResolvedResource resolved[8];
	CommandListState *owner;
};

class CommandListExpression {
public:
	std::shared_ptr<CommandListEvaluatable> evaluatable;
	// The tree of evaluatable in the order it is evaluated, kept in one
	// block: walking the nodes of the tree took a cache miss each. Empty
	// where the tree is evaluated as it is. Points into the tree, which
	// evaluatable keeps.
	std::vector<ExpressionStep> steps;

	bool parse(const wstring *expression, const wstring *ini_namespace, CommandListScope *scope);
	static std::shared_ptr<CommandListEvaluatable> parse_unbound(const wstring &expression);
	float evaluate(CommandListState *state, HackerDevice *device=NULL);
	bool static_evaluate(float *ret, StaticEvaluation mode = StaticEvaluation::CONSTANT);
	bool optimise(HackerDevice *device);

private:
	void compile();
};

class AssignmentCommand : public CommandListCommand {
public:
	CommandListExpression expression;

	bool optimise(HackerDevice *device) override;
};

class ParamOverride : public AssignmentCommand {
public:
	int param_idx;
	float DirectX::XMFLOAT4::*param_component;

	ParamOverride() :
		param_idx(-1),
		param_component(NULL)
	{
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
};

class VariableAssignment : public AssignmentCommand {
public:
	CommandListVariable *var;

	VariableAssignment() :
		var(NULL)
	{
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
};

// A run of adjacent "$variable = <constant>" / "x = <constant>" lines. Mods
// reset their variables this way, and with a few hundred mods installed the
// [Present] command list alone holds thousands of them. Run one by one each
// costs a walk from the command to its expression to the operand, all of it
// memory that has gone cold since the previous frame, whereas the values laid
// out side by side in here are read in a single pass.
class ConstantAssignmentBatch : public CommandListCommand {
public:
	struct Assignment {
		// Variable to assign, or NULL for the ini param below:
		CommandListVariable *var;
		int param_idx;
		float DirectX::XMFLOAT4::*param_component;
		float val;
	};

	std::vector<Assignment> assignments;
	// The merged lines, which run in place of the above while they have
	// lines of their own to write to the frame analysis or debug log:
	std::vector<std::shared_ptr<AssignmentCommand>> commands;

	ConstantAssignmentBatch()
	{
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
};

void merge_constant_assignment_batches(CommandList *command_list);

class PoolVariableOperation : public AssignmentCommand {
public:
	ResourceCopyTarget dst;

	void SetVariableValue(CommandListState* state, CommandListVariable* dst, float value);
	void SetAllPoolVariables(CommandListState* state, float value);

	bool optimise(HackerDevice* device) override;
	void run(CommandListState*) override;
};

class IfCommand : public CommandListCommand {
public:
	CommandListExpression expression;
	// What is left of expression to be a guard of, see
	// CommandListOnlyChecksTextureOverrides()
	CommandListExpression undecided_on_game_draw;
	bool pre_finalised, post_finalised;
	bool has_nested_else_if;
	wstring section;

	bool static_evaluated = false;
	bool is_static = false;
	float static_val = 0.0f;

	// Commands cannot statically contain command lists, because the
	// command may be optimised out and the command list freed while we are
	// still in the middle of optimisations. These are dynamically
	// allocated, and also stored in a second data structure until
	// optimisations are complete
	std::shared_ptr<CommandList> true_commands_pre;
	std::shared_ptr<CommandList> true_commands_post;
	std::shared_ptr<CommandList> false_commands_pre;
	std::shared_ptr<CommandList> false_commands_post;

	IfCommand(const wchar_t *section);

	void run(CommandListState*) override;
	bool optimise(HackerDevice *device) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};

class ElseIfCommand : public IfCommand {
public:
	ElseIfCommand(const wchar_t *section) :
		IfCommand(section)
	{}
};

class CommandPlaceholder : public CommandListCommand {
public:
	void run(CommandListState*) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};
class ElsePlaceholder : public CommandPlaceholder {
};

// Only fixed pipeline targets participate in the per-draw cache.
struct TextureCheckSlot {
	uint16_t type;
	wchar_t shader_type;
	unsigned slot;

	explicit TextureCheckSlot(const ResourceCopyTarget &target)
		: type(static_cast<uint16_t>(target.type)), shader_type(target.shader_type), slot(target.slot) {}
	TextureCheckSlot() = default;

	bool operator==(TextureCheckSlot other) const
	{
		return std::bit_cast<uint64_t>(*this) == std::bit_cast<uint64_t>(other);
	}
};
static_assert(static_cast<uint32_t>(ResourceCopyTargetType::D3D_RESOURCE_MASK) <= UINT16_MAX);

class CheckTextureOverrideCommand : public CommandListCommand {
public:
	// For processing command lists in TextureOverride sections:
	ResourceCopyTarget target;
	bool run_pre_and_post_together;
	bool static_slot = false;
	int8_t srv_stage_index = -1;

	CheckTextureOverrideCommand() :
		run_pre_and_post_together(false)
	{
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
	bool optimise(HackerDevice *device) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;

	// Runs the command lists of the TextureOverride sections that matched.
	// "this" refers to checked in them, or to the command's target if NULL:
	void RunMatches(CommandListState *state, TextureOverrideMatches &matches, ResourceCopyTarget *checked = NULL);
	// Checks every slot or pool element of a range target in turn:
	void RunRange(CommandListState *state);
	// Fills in what this slot matched earlier in the draw call, if
	// HackerContext still remembers. False if it has to be looked up:
	bool RecallMatches(CommandListState *state, TextureCheckSlot slot, TextureOverrideMatches *matches);
};

// A run of adjacent "checktextureoverride = <slot>" lines for t, vb and ib
// slots. These tend to come several to a command list that runs for a large
// share of all draw calls and nearly always match nothing, so rather than
// each line asking DirectX for its own slot, the slots of a kind are read
// with one XXGetShaderResources / IAGetVertexBuffers call for the lot.
class CheckTextureOverrideBatch : public CommandListCommand {
public:
	// One call into DirectX, filling count entries from first_binding on:
	struct Fetch {
		ResourceCopyTargetType type;
		wchar_t shader_type;
		int8_t srv_stage_index;
		unsigned first_slot;
		unsigned count;
		unsigned first_binding;
	};
	// One of the merged lines, and where its slot ends up:
	struct Check {
		std::shared_ptr<CheckTextureOverrideCommand> command;
		TextureCheckSlot slot;
		unsigned binding;
		uint8_t fetch;
		uint8_t refetch_first;
		uint8_t refetch_count;
		bool repeated;
	};
	// Slots read by all fetches of a batch together. Also bounds the number
	// of fetches, which run() relies on to track them in a bitmask:
	static const unsigned MAX_BINDINGS = 32;

	std::vector<Fetch> fetches;
	std::vector<Check> checks;

	CheckTextureOverrideBatch()
	{
		leaves_bindings_alone = true;
	}

	void run(CommandListState*) override;
};

void merge_check_texture_override_batches(CommandList *command_list);
void note_bound_slots(CommandList *command_list);

enum class DrawCommandType {
	INVALID,
	DRAW,
	DRAW_AUTO,
	DRAW_INDEXED,
	DRAW_INDEXED_INSTANCED,
	DRAW_INDEXED_INSTANCED_INDIRECT,
	DRAW_INSTANCED,
	DRAW_INSTANCED_INDIRECT,
	DISPATCH,
	DISPATCH_INDIRECT,

	// 3DMigoto special draw commands:
	FROM_CALLER,
	AUTO_VERTEX_COUNT,
	AUTO_INDEX_COUNT,
	AUTO_INDEX_INSTANCE_COUNT,
};

class DrawCommand : public CommandListCommand {
public:
	wstring ini_section;
	DrawCommandType type;

	CommandListExpression args[5];
	ResourceCopyTarget indirect_buffer;

	DrawCommand() :
		type(DrawCommandType::INVALID)
	{}

	void do_indirect_draw_call(CommandListState *state, const char *name,
		void (__stdcall ID3D11DeviceContext::*IndirectDrawCall)(THIS_
		ID3D11Buffer *pBufferForArgs,
		UINT AlignedByteOffsetForArgs));
	inline void eval_args(int nargs, INT result[5], CommandListState *state);
	void run(CommandListState*) override;
};

class StoreCommand : public CommandListCommand {
public:
	explicit StoreCommand(bool asynchronous);
	~StoreCommand() override;
	struct Readback;
	unique_ptr<Readback> async;

	ResourceCopyTarget src;
	CommandListVariable* var = nullptr;
	ResourceCopyTarget pool_var;
	unique_ptr<CommandListExpression> offset_expression;

	wstring ini_section;

	void run(CommandListState*) override;

	bool CalculateCopyRegion(
		const D3D11_BUFFER_DESC& desc,
		const UINT value_size,
		UINT64 value_byte_offset,
		UINT64* copy_offset,
		UINT64* copy_size,
		UINT* value_offset);
	bool ReadValueFromGPU(
		HackerContext* hacker_context,
		ID3D11DeviceContext* orig_context,
		ID3D11Resource* src_resource,
		UINT64 copy_offset,
		UINT64 copy_size,
		UINT value_offset,
		float& value);
	bool TryReadValueFromCache(ID3D11Resource* resource, UINT64 byte_offset, float& value);
	void SetOutputValue(CommandListState* state, float value);
};

class ClearViewCommand : public CommandListCommand {
public:
	ResourceCopyTarget target;

	FLOAT dsv_depth;
	UINT8 dsv_stencil;

	// If neither "depth" or "stencil" are specified, both will be used:
	bool clear_depth;
	bool clear_stencil;

	// fval is used for RTV colours and UAVs when clearing them with
	// floating point values. uval is used for UAVs if nothing looked like
	// a float.
	FLOAT fval[4];
	UINT uval[4];
	bool clear_uav_uint;

	ClearViewCommand();

	ID3D11View* create_best_view(ID3D11Resource *resource, CommandListState *state, ResourceCopyInfo info);
	void clear_unknown_view(ID3D11View*, CommandListState *state);

	void run(CommandListState*) override;
};

class ResetPerFrameLimitsCommand : public CommandListCommand {
public:
	CustomShader *shader;
	CustomResource *resource;

	ResetPerFrameLimitsCommand() :
		shader(NULL),
		resource(NULL)
	{}

	void run(CommandListState*) override;
};

class FrameAnalysisChangeOptionsCommand : public CommandListCommand {
public:
	FrameAnalysisOptions analyse_options;

	FrameAnalysisChangeOptionsCommand(wstring *val);

	void run(CommandListState*) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};

class FrameAnalysisDumpCommand : public CommandListCommand {
public:
	ResourceCopyTarget target;
	wstring target_name;
	FrameAnalysisOptions analyse_options;

	void run(CommandListState*) override;
	bool noop(bool post, bool ignore_cto_pre, bool ignore_cto_post) override;
};

class UpscalingFlipBBCommand : public CommandListCommand {
public:
	wstring ini_section;

	UpscalingFlipBBCommand(wstring section);
	~UpscalingFlipBBCommand();

	void run(CommandListState*) override;
};

class Draw3DMigotoOverlayCommand : public CommandListCommand {
public:
	wstring ini_section;

	Draw3DMigotoOverlayCommand(const wchar_t *section) :
		ini_section(section)
	{}

	void run(CommandListState*) override;
};

class CopyCommandListCommand : public CommandListCommand
{
public:
	ExplicitCommandListSection* dst;
	ExplicitCommandListSection* src;

	virtual void run(CommandListState* state) override;

private:
	CommandList* failed_root = nullptr;
};

// Sends the slot cache's pending binds, and empties it once the scope is over.
void FlushSlotCache(HackerContext *mHackerContext);
void EndSlotCacheScope(HackerContext *mHackerContext);
// Leaves the cache to the caller, which owns the scope: the draw and dispatch paths.
void RunCommandListInScope(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list, DrawCallInfo *call_info,
		bool post, const CommandListFrame *frame = nullptr,
		CommandListPass pass = CommandListPass::NORMAL);
void RunPresentCommandList(HackerDevice *device, HackerContext *context,
		const PresentWindow &window, WheelDeltas wheel, const CommandListFrame *frame = nullptr,
		CommandListPass pass = CommandListPass::NORMAL);
void RunCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list, DrawCallInfo *call_info,
		bool post, const CommandListFrame *frame = nullptr,
		CommandListPass pass = CommandListPass::NORMAL);
// Whether every command the list runs, through the command lists it calls,
// has frame_state set. first_other is given the first command found without.
bool CommandListIsFrameStateOnly(CommandList *list, const CommandListCommand **first_other = nullptr);
// The local variables of the list and of the command lists and custom shaders
// it calls into, which live in those lists rather than command_list_globals
void CommandListCollectLocalVariables(CommandList *list, std::vector<float*> &locals);
void CommandListSkinSection(CommandList *enabled, const std::wstring &ini_namespace, PaletteDeclaration &range);
bool CommandListPaletteRange(CommandList *list, const PaletteDeclaration::Inputs &inputs,
		PaletteDeclaration &range, PaletteDeclaration::Files &files);

// An assignment that changes nothing while what it assigns to has the value
// already
struct CommandListCheckedAssignment {
	// The variable assigned to, or NULL for the ini param below
	CommandListVariable *var;
	int param_idx;
	float DirectX::XMFLOAT4::*param_component;
	// What is assigned, which depends on nothing but IniParams and global
	// variables, or NULL for val
	CommandListExpression *expression;
	float val;

	bool operator==(const CommandListCheckedAssignment &other) const
	{
		return var == other.var && param_idx == other.param_idx && param_component == other.param_component
			&& expression == other.expression && std::bit_cast<uint32_t>(val) == std::bit_cast<uint32_t>(other.val);
	}
};

// The slots a command list may run checktextureoverride on, see
// CommandListOnlyChecksTextureOverrides():
struct CommandListCheckedSlots {
	bool dx12_graphics;
	// Each expression has two bits (true, false). A slot keeps only the bits
	// common to all paths that check it, including calls from other lists.
	using Conditions = uint16_t;
	CommandListExpression *conditions[sizeof(Conditions) * CHAR_BIT / 2];
	unsigned condition_count;
	Conditions path;
	Conditions vb_conditions[32], ib_conditions;
	UINT vbs;
	bool ib;
	struct Register {
		wchar_t shader_type;
		Conditions conditions;
		unsigned slot;
	};
	unsigned cb_count;
	Register cbs[8];
	unsigned texture_count;
	Register textures[16];
	// Besides the checks the list may assign these, so it only does
	// nothing while they would change nothing
	unsigned assignment_count;
	CommandListCheckedAssignment assignments[8];
	// Conditions that have to evaluate to non-zero (or to zero) for the
	// list to do no more than that. Each depends on nothing but IniParams
	// and variables, so it can be evaluated outside of a draw call and
	// holds until something assigns to those.
	unsigned guard_count;
	struct {
		CommandListExpression *expression;
		bool nonzero;
	} guards[8];
};

// Whether running the command list can do nothing but look up the
// TextureOverride sections of fixed vertex, index and constant buffer and
// texture slots, as long as the guards hold and its assignments are of the
// values already in place (all added to slots). If none of those slots holds
// something a TextureOverride section could match, running the list has no
// effect: the D3D12 and Vulkan draw paths use this to skip draws of the game.
// Frame analysis dumps count as nothing, which the caller has to make sure of.
//
// A local declared with a pre initializer can be recomputed on the next
// invocation. Other locals can carry a value across draws and need the
// same assignment checks as globals.
bool CommandListOnlyChecksTextureOverrides(CommandList *command_list, CommandListCheckedSlots *slots, unsigned depth = 0);
void RunResourceCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list, ID3D11Resource **resource,
		bool post);
void RunViewCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list, ID3D11View *view,
		bool post);

bool ParseRunExplicitCommandList(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace);

bool ParseCommandListGeneralCommands(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace);
bool ParseCommandListIniParamOverride(const wchar_t *section,
		const wchar_t *key, wstring *val, CommandList *command_list,
		const wstring *ini_namespace);
bool ParseCommandListVariableAssignment(const wchar_t *section,
		const wchar_t *key, wstring *val, const wstring *raw_line,
		CommandList *command_list, CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace);
bool ParseCommandListResourceCopyTargetDirective(const wchar_t *section,
		const wchar_t *key, wstring *val, CommandList *command_list,
		const wstring *ini_namespace);
bool ParseCommandListResourceFilterTargetDirective(const wchar_t* section,
		const wchar_t* key, wstring* val, CommandList* command_list,
		const wstring* ini_namespace);
bool ParseCommandListFlowControl(const wchar_t *section, const wstring *line,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace);
void optimise_command_lists(HackerDevice *device);
DXGI_FORMAT MakeTypeless(DXGI_FORMAT fmt);
bool parse_command_list_var_name(const wstring &name, const wstring *ini_namespace, CommandListVariable **target);
bool valid_variable_name(const wstring &name);

enum class SeparatorMode
{
	Comma,
	Space,
};

class CommandArgumentReader
{
public:
	enum class PeekMode
	{
		// Stops at whitespace or commas. Used for individual tokens such as identifiers, variables, enums and numeric values.
		Token,
		// Stops only at commas, allowing embedded whitespace. Used for parsing expressions that may contain spaces.
		Argument,
	};

	CommandArgumentReader(const wchar_t* command, const wstring& input, const wchar_t* section, const wstring* ini_namespace, CommandListScope* scope) :
		m_command(command),
		m_input(input),
		m_pos(0),
		m_section(section),
		m_ini_namespace(ini_namespace),
		m_scope(scope)
	{
		LogDebugW(L"Parsing `%ls` arguments: \"%ls\"\n", m_command, m_input.c_str());
	}

	bool PeekToken(wstring* token, PeekMode mode = PeekMode::Token);
	bool ConsumeToken();
	bool GetToken(wstring* token, PeekMode mode = PeekMode::Token);

	template<typename T>
	bool GetEnum(const EnumName_t<const wchar_t*, T>* names, T invalid, T* out);
	bool GetVariable(CommandListVariable*& out, bool is_source, PeekMode mode = PeekMode::Token);
	bool GetTarget(ResourceCopyTarget* out, bool is_source, PeekMode mode = PeekMode::Token, bool validate = true, bool allow_range = false);
	bool GetFilter(ResourceFilterTarget* out, bool is_source, PeekMode mode = PeekMode::Token, bool validate = true);
	bool GetFloat(float* out);
	bool GetHash(uint64_t* out);
	bool GetExpression(unique_ptr<CommandListExpression>* out);

	bool ConsumeSeparator(SeparatorMode separator_mode);
	bool Finished();

	const wstring& Error() const { return m_error; }
	size_t ErrorPosition() const { return m_error_pos; }
	bool Fail() const;

private:
	const wchar_t* m_section;
	const wstring* m_ini_namespace;
	CommandListScope* m_scope;
	const wchar_t* m_command;

	const wstring& m_input;
	size_t m_pos;

	wstring m_peek_token;
	size_t m_peek_start_pos = 0;
	size_t m_peek_end_pos = 0;
	bool m_has_peek_token = false;
	PeekMode m_peek_mode = PeekMode::Token;

	wstring m_error;
	size_t m_error_pos = 0;

	void SetError(const wstring& error, size_t pos);
	void SkipWhitespace();

	// token_end_pos points to the first character after the token, before any separators or whitespace.
	bool GetTokenInternal(size_t pos, wstring* token, size_t* token_trimmed_end_pos = nullptr, PeekMode mode = PeekMode::Token);
};
