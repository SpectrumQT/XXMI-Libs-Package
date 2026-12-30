#pragma once

#include <d3d11_1.h>
#include <atomic>
#include <ctime>
#include <vector>
#include <set>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <optional>

#include "util_min.h"
#include "DirectXMath.h"
#include "util.h"
#include "DecompileHLSL.h"

#include "ResourceHash.h"
#include "ResourceLoading.h"
#include "ShaderRegex.h"
#include "CommandList.h"
#include "profiling.h"
#include "lock.h"

extern HINSTANCE migoto_handle;

static EnumName_t<const wchar_t*, LogVerbosity> LogVerbosityNames[] = {
	{L"disabled", LogVerbosity::DISABLED},
	{L"warning",  LogVerbosity::WARNING},
	{L"info",     LogVerbosity::INFO},
	{L"debug",    LogVerbosity::DEBUG},
	{NULL,        LogVerbosity::INVALID} // End of list marker
};

// Resolve circular include dependency between Globals.h ->
// CommandList.h -> HackerContext.h -> Globals.h
class CommandListCommand;
class CommandList;


enum HuntingMode {
	HUNTING_MODE_DISABLED = 0,
	HUNTING_MODE_ENABLED = 1,
	HUNTING_MODE_SOFT_DISABLED = 2,
};

enum class MarkingMode {
	SKIP,
	ORIGINAL,
	PINK,
	MONO,

	INVALID, // Must be last - used for next_marking_mode
};
static EnumName_t<const wchar_t *, MarkingMode> MarkingModeNames[] = {
	{L"skip", MarkingMode::SKIP},
	{L"mono", MarkingMode::MONO},
	{L"original", MarkingMode::ORIGINAL},
	{L"pink", MarkingMode::PINK},
	{NULL, MarkingMode::INVALID} // End of list marker
};

enum class MarkingAction {
	INVALID    = 0,
	CLIPBOARD  = 0x0000001,
	HLSL       = 0x0000002,
	ASM        = 0x0000004,
	REGEX      = 0x0000008,
	DUMP_MASK  = 0x000000e, // HLSL, Assembly and/or ShaderRegex is selected
	MONO_SS    = 0x0000010,
	SS_IF_PINK = 0x0000040,
	FINGERPRINT = 0x0000080,

	DEFAULT    = 0x0000003,
};
SENSIBLE_ENUM(MarkingAction);
static EnumName_t<const wchar_t *, MarkingAction> MarkingActionNames[] = {
	{L"hlsl", MarkingAction::HLSL},
	{L"asm", MarkingAction::ASM},
	{L"assembly", MarkingAction::ASM},
	{L"regex", MarkingAction::REGEX},
	{L"ShaderRegex", MarkingAction::REGEX},
	{L"clipboard", MarkingAction::CLIPBOARD},
	{L"fingerprint", MarkingAction::FINGERPRINT},
	{L"mono_snapshot", MarkingAction::MONO_SS},
	{L"snapshot_if_pink", MarkingAction::SS_IF_PINK},
	{NULL, MarkingAction::INVALID} // End of list marker
};

enum class ShaderHashType {
	INVALID = -1,
	FNV,
	EMBEDDED,
	BYTECODE,
};
static EnumName_t<const wchar_t *, ShaderHashType> ShaderHashNames[] = {
	{L"3dmigoto", ShaderHashType::FNV},
	{L"embedded", ShaderHashType::EMBEDDED},
	{L"bytecode", ShaderHashType::BYTECODE},
	{NULL, ShaderHashType::INVALID} // End of list marker
};

// Strategy: This OriginalShaderInfo record and associated map is to allow us to keep track of every
//	pixelshader and vertexshader that are compiled from hlsl text from the ShaderFixes
//	folder.  This keeps track of the original shader information using the ID3D11VertexShader*
//	or ID3D11PixelShader* as a master key to the key map.
//	We are using the base class of ID3D11DeviceChild* since both descend from that, and that allows
//	us to use the same structure for Pixel and Vertex shaders both.

// Info saved about originally overridden shaders passed in by the game in CreateVertexShader or
// CreatePixelShader that have been loaded as HLSL
//	shaderType is "vs" or "ps" or maybe later "gs" (type wstring for file name use)
//	shaderModel is only filled in when a shader is replaced.  (type string for old D3 API use)
//	linkage is passed as a parameter, seems to be rarely if ever used.
//	byteCode is the original shader byte code passed in by game, or recompiled by override.
//	timeStamp allows reloading/recompiling only modified shaders
//	replacement is either ID3D11VertexShader or ID3D11PixelShader
//  found is used to revert shaders that are deleted from ShaderFixes
//  infoText is shown in the OSD when the shader is actively selected.
struct OriginalShaderInfo
{
	UINT64 hash;
	std::wstring shaderType;
	std::string shaderModel;
	ID3D11ClassLinkage* linkage;
	ID3DBlob* byteCode;
	FILETIME timeStamp;
	ID3D11DeviceChild* replacement;
	bool found;
	bool deferred_replacement_candidate;
	bool deferred_replacement_processed;
	// Set when replacement was patched by ShaderRegex, with the
	// shader_regex_hash of the sections it was patched under, so that a
	// config reload that leaves those sections alone can keep it:
	bool replacement_from_regex = false;
	bool replacement_from_fingerprint = false;
	bool restore_original = false;
	uint32_t replacement_regex_hash = 0;
	std::wstring infoText;
};

// Call this after any CreateXXXShader call to ensure that all references to
// the handle have been removed in the event that it has been reused:
void CleanupShaderMaps(ID3D11DeviceChild *handle);

// Key is the overridden shader that was given back to the game at CreateVertexShader (vs or ps)
typedef std::unordered_map<ID3D11DeviceChild *, OriginalShaderInfo> ShaderReloadMap;

// TODO: We can probably merge this into ShaderReloadMap
typedef std::unordered_map<ID3D11DeviceChild *, ID3D11DeviceChild *> ShaderReplacementMap;

// Key is shader, value is hash key.
typedef std::unordered_map<ID3D11DeviceChild *, UINT64> ShaderMap;

enum class FrameAnalysisOptions {
	INVALID         = 0,

	// Bind selection:
	DUMP_RT         = 0x00000001,
	DUMP_DEPTH      = 0x00000002,
	DUMP_SRV        = 0x00000004,
	DUMP_CB         = 0x00000008,
	DUMP_VB         = 0x00000010,
	DUMP_IB         = 0x00000020,

	// Format selection:
	FMT_2D_AUTO     = 0x00000040,
	FMT_2D_JPS      = 0x00000080,
	FMT_2D_DDS      = 0x00000100,
	FMT_BUF_BIN     = 0x00000200,
	FMT_BUF_TXT     = 0x00000400,
	FMT_DESC        = 0x00000800,

	// Masks:
	DUMP_XB_MASK    = 0x00000038, // CB+VB+IB, to check if a user specified any of these
	FMT_2D_MASK     = 0x000009c0, // Mask of Texture2D formats
	FMT_BUF_MASK    = 0x00000e00, // Mask of Buffer formats

	// Legacy bind + format combo options:
	DUMP_RT_JPS     = 0x00000081,
	DUMP_RT_DDS     = 0x00000301,
	DUMP_DEPTH_JPS  = 0x00000082,
	DUMP_DEPTH_DDS  = 0x00000302,
	DUMP_TEX_JPS    = 0x00000084,
	DUMP_TEX_DDS    = 0x00000304,
	DUMP_CB_TXT     = 0x00000408,
	DUMP_VB_TXT     = 0x00000410,
	DUMP_IB_TXT     = 0x00000420,

	// Misc options:
	CLEAR_RT        = 0x00001000,
	FILENAME_REG    = 0x00002000,
	FILENAME_HANDLE = 0x00004000,
	PERSIST         = 0x00008000, // Used by shader/texture triggers
	MONO            = 0x00020000,
	STEREO_MASK     = 0x00030000,
	HOLD            = 0x00040000,
	DUMP_ON_UNMAP   = 0x00080000,
	DUMP_ON_UPDATE  = 0x00100000,
	SHARE_DEDUPED   = 0x00200000,
	DEFRD_CTX_IMM   = 0x00400000,
	DEFRD_CTX_DELAY = 0x00800000,
	DEFRD_CTX_MASK  = 0x00c00000,
	SYMLINK         = 0x01000000,
	DEPRECATED      = (signed)0x80000000,
};
SENSIBLE_ENUM(FrameAnalysisOptions);
static EnumName_t<const wchar_t *, FrameAnalysisOptions> FrameAnalysisOptionNames[] = {
	// Bind flag selection:
	{L"dump_rt", FrameAnalysisOptions::DUMP_RT},
	{L"dump_depth", FrameAnalysisOptions::DUMP_DEPTH},
	{L"dump_tex", FrameAnalysisOptions::DUMP_SRV},
	{L"dump_cb", FrameAnalysisOptions::DUMP_CB},
	{L"dump_vb", FrameAnalysisOptions::DUMP_VB},
	{L"dump_ib", FrameAnalysisOptions::DUMP_IB},

	// Texture2D format selection:
	{L"jps", FrameAnalysisOptions::FMT_2D_JPS},
	{L"jpg", FrameAnalysisOptions::FMT_2D_JPS},
	{L"jpeg", FrameAnalysisOptions::FMT_2D_JPS},
	{L"dds", FrameAnalysisOptions::FMT_2D_DDS},
	{L"jps_dds", FrameAnalysisOptions::FMT_2D_AUTO},
	{L"jpg_dds", FrameAnalysisOptions::FMT_2D_AUTO},
	{L"jpeg_dds", FrameAnalysisOptions::FMT_2D_AUTO},

	// Buffer format selection:
	{L"buf", FrameAnalysisOptions::FMT_BUF_BIN},
	{L"txt", FrameAnalysisOptions::FMT_BUF_TXT},

	{L"desc", FrameAnalysisOptions::FMT_DESC},

	// Misc options:
	{L"clear_rt", FrameAnalysisOptions::CLEAR_RT},
	{L"persist", FrameAnalysisOptions::PERSIST},
	{L"mono", FrameAnalysisOptions::MONO},
	{L"filename_reg", FrameAnalysisOptions::FILENAME_REG},
	{L"filename_handle", FrameAnalysisOptions::FILENAME_HANDLE},
	{L"log", FrameAnalysisOptions::DEPRECATED}, // Left in the list for backwards compatibility, but this is now always enabled
	{L"hold", FrameAnalysisOptions::HOLD},
	{L"dump_on_unmap", FrameAnalysisOptions::DUMP_ON_UNMAP},
	{L"dump_on_update", FrameAnalysisOptions::DUMP_ON_UPDATE},
	{L"deferred_ctx_immediate", FrameAnalysisOptions::DEFRD_CTX_IMM},
	{L"deferred_ctx_accurate", FrameAnalysisOptions::DEFRD_CTX_DELAY},
	{L"share_dupes", FrameAnalysisOptions::SHARE_DEDUPED},
	{L"symlink", FrameAnalysisOptions::SYMLINK},

	// Legacy combo options:
	{L"dump_rt_jps", FrameAnalysisOptions::DUMP_RT_JPS},
	{L"dump_rt_dds", FrameAnalysisOptions::DUMP_RT_DDS},
	{L"dump_depth_jps", FrameAnalysisOptions::DUMP_DEPTH_JPS}, // Doesn't work yet
	{L"dump_depth_dds", FrameAnalysisOptions::DUMP_DEPTH_DDS},
	{L"dump_tex_jps", FrameAnalysisOptions::DUMP_TEX_JPS},
	{L"dump_tex_dds", FrameAnalysisOptions::DUMP_TEX_DDS},
	{L"dump_cb_txt", FrameAnalysisOptions::DUMP_CB_TXT},
	{L"dump_vb_txt", FrameAnalysisOptions::DUMP_VB_TXT},
	{L"dump_ib_txt", FrameAnalysisOptions::DUMP_IB_TXT},

	{NULL, FrameAnalysisOptions::INVALID} // End of list marker
};

enum class DepthBufferFilter {
	INVALID = -1,
	NONE,
	DEPTH_ACTIVE,
	DEPTH_INACTIVE,
};
static EnumName_t<const wchar_t *, DepthBufferFilter> DepthBufferFilterNames[] = {
	{L"none", DepthBufferFilter::NONE},
	{L"depth_active", DepthBufferFilter::DEPTH_ACTIVE},
	{L"depth_inactive", DepthBufferFilter::DEPTH_INACTIVE},
	{NULL, DepthBufferFilter::INVALID} // End of list marker
};

struct ShaderOverride {
	struct DrawChecks {
		CommandListCheckedSlots slots{};
		bool only_checks;
	};
	std::unique_ptr<DrawChecks> draw_checks;

	std::wstring first_ini_section;
	DepthBufferFilter depth_filter;
	char model[20]; // More than long enough for even ps_4_0_level_9_0
	int allow_duplicate_hashes;
	float filter_index, backup_filter_index;
	float shader_regex_filter = FLT_MAX;
	float fingerprint_filter = FLT_MAX;
	float effective_filter() const { return filter_index != FLT_MAX ? filter_index : fingerprint_filter; }

	CommandList command_list;
	CommandList post_command_list;

	uint64_t desktop_hash = 0;
	std::vector<uint32_t> desktop_ini_ids;

	ShaderOverride() :
		depth_filter(DepthBufferFilter::NONE),
		allow_duplicate_hashes(1),
		filter_index(FLT_MAX),
		backup_filter_index(FLT_MAX)
	{
		model[0] = '\0';
	}
};
typedef std::unordered_map<UINT64, struct ShaderOverride> ShaderOverrideMap;

enum class SkinRole {
	NONE, POSITION, BLEND, OUTPUT, INDEX, TEXCOORD
};

struct Dx12SkinCandidate {
	uint32_t position, ib, texcoord;
	const TextureOverride *override;
	const ResourceCopyOperation *binding = nullptr;
	bool unconditional = false;
	uint32_t original_position = 0;
	bool shared_directory = false;
	bool native_weights = false;
	uint32_t vertices = 0;
	uint64_t spare_uv_vertices = UINT64_MAX;
	bool operator==(const Dx12SkinCandidate &) const = default;
};

struct Dx12SkinCandidateGroupRef {
	size_t group;
	uint32_t capacity_bytes;
};

struct SkinBlendOverride {
	uint32_t output, blend;
	bool palette_only;
	bool operator==(const SkinBlendOverride &) const = default;
};

struct Dx12InferredSkinCandidates {
	std::vector<std::vector<Dx12SkinCandidate>> groups;
	std::unordered_map<uint32_t, std::vector<Dx12SkinCandidateGroupRef>> outputs;
	std::unordered_map<uint32_t, std::vector<const CustomResource *>> position_resources;
	uint64_t generation = 0;
};

struct TextureOverride {
	std::wstring ini_section;
	std::wstring dx12_skin_group;
	SkinRole dx12_skin_role = SkinRole::NONE;
	int format;
	int width;
	int height;
	float width_multiply;
	float height_multiply;
	int override_byte_width;
	int override_num_elements;
	std::vector<int> iterations;
	bool expand_region_copy;
	bool deny_cpu_read;
	float filter_index;
	float backup_filter_index;

	bool has_draw_context_match;
	bool has_match_priority;
	int priority;
	FuzzyMatch match_first_vertex;
	FuzzyMatch match_first_index;
	FuzzyMatch match_first_instance;
	FuzzyMatch match_vertex_count;
	FuzzyMatch match_index_count;
	FuzzyMatch match_instance_count;

	CommandList command_list;
	CommandList post_command_list;

	std::optional<uint32_t> desktop_hash;
	uint32_t desktop_ini_id = 0;

	bool allows_duplicate_hash() const { return has_draw_context_match || has_match_priority; }

	TextureOverride() :
		format(-1),
		width(-1),
		height(-1),
		width_multiply(1.0),
		height_multiply(1.0),
		override_byte_width(-1),
		override_num_elements(-1),
		expand_region_copy(false),
		deny_cpu_read(false),
		filter_index(FLT_MAX),
		has_draw_context_match(false),
		has_match_priority(false),
		priority(0)
	{}
};

typedef std::unordered_map<ID3D11Resource *, ResourceHandleInfo> ResourceMap;

// The TextureOverrideList will be sorted because we want multiple
// [TextureOverrides] that share the same hash (differentiated by draw context
// matching) to always be processed in the same order for consistent results.
// We can't use a std::set to enforce this ordering, as that makes the
// TextureOverrides const, but there are a few places we modify it. Instead, we
// will sort it in the ini parser when we create the list.
typedef std::vector<struct TextureOverride> TextureOverrideList;
typedef std::unordered_map<uint32_t, TextureOverrideList> TextureOverrideMap;

// We use this when collecting resource info for ShaderUsage.txt to take a
// snapshot of the resource handle, hash and original hash. We used to just
// save the resource handle, but that was problematic since handles can get
// reused, and so we could record the wrong hash in the ShaderUsage.txt
struct ResourceSnapshot
{
	ID3D11Resource *handle;
	uint32_t hash;
	uint32_t orig_hash;

	ResourceSnapshot(ID3D11Resource *handle, uint32_t hash, uint32_t orig_hash):
		handle(handle), hash(hash), orig_hash(orig_hash)
	{}
};
static inline bool operator<(const ResourceSnapshot &lhs, const ResourceSnapshot &rhs)
{
	if (lhs.orig_hash != rhs.orig_hash)
		return (lhs.orig_hash < rhs.orig_hash);
	if (lhs.hash != rhs.hash)
		return (lhs.hash < rhs.hash);
	return (lhs.handle < rhs.handle);
}

struct ShaderInfoData
{
	// All are std::map or std::set so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::map<int, std::set<ResourceSnapshot>> ResourceRegisters;
	std::set<UINT64> PeerShaders;
	std::vector<std::set<ResourceSnapshot>> RenderTargets;
	std::map<int, std::set<ResourceSnapshot>> UAVs;
	std::set<ResourceSnapshot> DepthTargets;
};

enum class GetResolutionFrom {
	INVALID       = -1,
	SWAP_CHAIN,
	DEPTH_STENCIL,
};
static EnumName_t<const wchar_t *, GetResolutionFrom> GetResolutionFromNames[] = {
	{L"swap_chain", GetResolutionFrom::SWAP_CHAIN},
	{L"depth_stencil", GetResolutionFrom::DEPTH_STENCIL},
	{NULL, GetResolutionFrom::INVALID} // End of list marker
};

struct ResolutionInfo
{
	int width, height;
	GetResolutionFrom from;

	ResolutionInfo() :
		from(GetResolutionFrom::INVALID),
		width(-1),
		height(-1)
	{}
};

enum class AsyncQueryType
{
	QUERY,
	PREDICATE,
	COUNTER,
};

enum class InputDisableScope: int8_t {
	INVALID = -1,
	NONE    = 0,
	MODS    = 1,
	ALL     = 2,
};
static EnumName_t<const wchar_t*, InputDisableScope> InputDisableScopeNames[] = {
	{L"mods", InputDisableScope::MODS},
	{L"all", InputDisableScope::ALL},

	{NULL, InputDisableScope::INVALID} // End of list marker
};

// Which key persistent variables declared by ini files that override their
// namespace are saved under in d3dx_user.ini:
enum class PersistentVariableKey: int8_t {
	INVALID   = -1,
	NAMESPACE = 0, // $\<namespace>\<var>, shared by every copy of the mod
	PATH      = 1, // $\<path of declaring ini>\<var>, unique per copy
};
static EnumName_t<const wchar_t*, PersistentVariableKey> PersistentVariableKeyNames[] = {
	{L"namespace", PersistentVariableKey::NAMESPACE},
	{L"path", PersistentVariableKey::PATH},

	{NULL, PersistentVariableKey::INVALID} // End of list marker
};

struct Globals
{
	std::string gDefaultLocale;
	bool bIntendedTargetExe;
	bool gReloadConfigPending;
	bool gConfigInitialized;
	bool gWipeUserConfig;
	bool gShowWarnings;
	bool dump_all_profiles;

	bool clear_unknown_settings = true;
	PersistentVariableKey persistent_variable_key = PersistentVariableKey::NAMESPACE;
	uint32_t current_unknown_settings_hash = 0;
	uint32_t last_unknown_settings_hash = 0;

	uint64_t ticks_at_launch;
	uint64_t gSystemTickCount;
	std::atomic<float> gTime;
	float gFrameTime;
	float gSettingsSaveTime;

	FPSCounter gFPSCounter{ 0.1f, 1.0f };

	std::wstring additionalForegroundWindowTitle;
	const std::wstring gDefaultNamespace = L"d3dx.ini";

	wchar_t SHADER_PATH[MAX_PATH];
	wchar_t SHADER_CACHE_PATH[MAX_PATH];
	wchar_t CHAIN_DLL_PATH[MAX_PATH];
	std::atomic<int> load_library_redirect;

	std::wstring user_config;
	bool user_config_dirty;

	
	bool enable_check_interface;
	int enable_create_device;
	bool enable_platform_update;
	bool force_multithreaded_device;

	int GAME_INTERNAL_WIDTH; // this variable stores the resolution width provided by the game (required for the upscaling feature)
	int GAME_INTERNAL_HEIGHT; // this variable stores the resolution height provided by the game (required for the upscaling feature)
	int SCREEN_WIDTH;
	int SCREEN_HEIGHT;
	int SCREEN_REFRESH;
	int SCREEN_FULLSCREEN;
	int SCREEN_UPSCALING;
	int UPSCALE_MODE;
	int FILTER_REFRESH[11];
	bool SCREEN_ALLOW_COMMANDS;
	bool upscaling_hooks_armed;
	bool upscaling_command_list_using_explicit_bb_flip;
	bool bb_is_upscaling_bb;
	bool implicit_post_checktextureoverride_used;

	MarkingMode marking_mode;
	MarkingAction marking_actions;

	UINT hunting;
	int overlay_buffer_hash_lifetime;
	bool fix_enabled;
	bool config_reloadable;
	bool show_original_enabled;
	time_t huntTime;
	bool verbose_overlay;
	bool suppress_overlay;

	bool deferred_contexts_enabled;

	bool frame_analysis_registered;
	std::atomic<bool> analyse_frame;
	unsigned analyse_frame_no;
	wchar_t ANALYSIS_PATH[MAX_PATH];
	FrameAnalysisOptions def_analyse_options, cur_analyse_options;
	std::unordered_set<void*> frame_analysis_seen_rts;
	bool dump_mips = true;

	ShaderHashType shader_hash_type;
	bool extended_rendering;
	unsigned pending_dxil_access_stages = 0;
	bool dx12_dump_hashes;
	bool dx12_debug_layer;
	bool dx12_dred;
	UINT dx12_stall_dump_seconds;
	bool dx12_evict_idle;
	UINT dx12_evict_idle_seconds;
	UINT dx12_evict_budget_percent;
	UINT dx12_defer_upload_hash;
	bool vk_dump_hashes;
	bool vk_native_backend;
	bool vk_buffers_first;
	bool vk_cache_patched_shaders;
	bool vk_cache_pipelines = true;
	bool dx12_cache_patched_shaders;
	bool dx12_cache_pipelines = true;
	bool track_region_hashes;
	DataCacheBindFlags cache_resource_data = (DataCacheBindFlags)0;
	bool track_implicit_index_buffers;
	// Set while parsing TextureOverride sections when any of them asks for
	// behaviour that has to be checked on hot per-call paths (buffer
	// resizing, UAV resizing, expand_region_copy, deny_cpu_read). Those
	// paths can then skip their resource lookups entirely when nothing uses
	// the option:
	bool any_override_byte_width;
	bool any_override_num_elements;
	bool any_expand_region_copy;
	bool any_deny_cpu_read;
	bool allow_buffer_resize;
	int texture_hash_version;
	int dhash_mip_size = 0;
	bool dhash_allow_rehash = false;
	bool analyse_fingerprints = false;
	// Which mips of each Texture2D hold uploaded data, for picking the mip
	// a dhash is computed from: needed by ps-t[Filter] lines, by
	// ->HammingDistance and by the dhash written in frame analysis logs.
	// Never switched back off: uploads made while it was off are not
	// tracked, and their textures would never get a dhash
	bool track_texture_subresources = false;
	int EXPORT_HLSL;		// 0=off, 1=HLSL only, 2=HLSL+OriginalASM, 3= HLSL+OriginalASM+recompiledASM
	bool EXPORT_SHADERS, EXPORT_FIXED, EXPORT_BINARY, CACHE_SHADERS, SCISSOR_DISABLE;
	bool strict_shader_cache = false;
	int track_texture_updates;
	bool match_lower_mip_textures;
	bool assemble_signature_comments;
	bool disassemble_undecipherable_custom_data;
	bool patch_cb_offsets;
	int recursive_include;
	unsigned shader_precompile_limit;
	uint32_t ZBufferHashToInject;
	DecompilerSettings decompiler_settings;
	bool DumpUsage;
	bool ENABLE_TUNE;
	float gTuneValue[4], gTuneStep;

	std::vector<DirectX::XMFLOAT4> iniParams;
	int iniParamsReserved;
	int IniParamsReg;

	ResolutionInfo mResolutionInfo;
	CommandList present_command_list;
	CommandList post_present_command_list;
	CommandList clear_rtv_command_list;
	CommandList post_clear_rtv_command_list;
	CommandList clear_dsv_command_list;
	CommandList post_clear_dsv_command_list;
	CommandList clear_uav_float_command_list;
	CommandList post_clear_uav_float_command_list;
	CommandList clear_uav_uint_command_list;
	CommandList post_clear_uav_uint_command_list;
	CommandList constants_command_list;
	CommandList post_constants_command_list;
	bool constants_run;
	std::atomic<unsigned> frame_no;
	HWND hWnd; // To translate mouse coordinates to the window
	bool hide_cursor;
	bool cursor_upscaling_bypass;
	bool check_foreground_window;
	InputDisableScope input_disable_scope;
	bool disable_input;
	int gDllInitializationDelay;
	int gSettingsAutoSaveInterval;
	int gConfigInitializationDelay;
	bool gSkipEarlyIncludesLoad;
	int gFallbackScreenWidth;
	int gFallbackScreenHeight;
	bool gForceDetectColorSpace;
	bool share_duplicate_resources;
	bool prefetch_resource_files;
	bool cache_wic_textures = false;

	CRITICAL_SECTION mCriticalSection;

	std::set<uint32_t> gVisitedVertexBufferSlotIds;
	INT gSelectedVertexBufferSlotId;
	bool gResetSelectedVertexBufferSlotId;
	DrawCallInfo gSelectedIndexBufferDrawInfo;
	DrawCallInfo gSelectedVertexBufferDrawInfo;

	float mVisitedBuffersLastPurgeTime;
	std::unordered_map<uint32_t, unsigned> mVisitedIndexBuffersLastSeenFrame;
	std::unordered_map<uint32_t, unsigned> mVisitedVertexBuffersLastSeenFrame;

	std::set<uint32_t> mVisitedIndexBuffers;		        // std::set is sorted for consistent order while hunting
	uint32_t mSelectedIndexBuffer;
	int mSelectedIndexBufferPos;
	std::set<UINT64> mSelectedIndexBuffer_VertexShader;		// std::set so that shaders used with an index buffer will be sorted in log when marked
	std::set<UINT64> mSelectedIndexBuffer_PixelShader;		// std::set so that shaders used with an index buffer will be sorted in log when marked

	std::set<uint32_t> mVisitedVertexBuffers;		        // std::set is sorted for consistent order while hunting
	uint32_t mSelectedVertexBuffer;
	int mSelectedVertexBufferPos;
	std::set<UINT64> mSelectedVertexBuffer_VertexShader;	// std::set so that shaders used with an index buffer will be sorted in log when marked
	std::set<UINT64> mSelectedVertexBuffer_PixelShader;		// std::set so that shaders used with an index buffer will be sorted in log when marked

	std::set<UINT64> mVisitedVertexShaders;					// Only shaders seen since last hunting timeout; std::set for consistent order while hunting
	UINT64 mSelectedVertexShader;				 			// Hash.  -1 now for unselected state. The shader selected using Input object.
	int mSelectedVertexShaderPos;							// -1 for unselected state.
	std::set<uint32_t> mSelectedVertexShader_IndexBuffer;	// std::set so that index buffers used with a shader will be sorted in log when marked
	std::set<uint32_t> mSelectedVertexShader_VertexBuffer;	// std::set so that index buffers used with a shader will be sorted in log when marked

	std::set<UINT64> mVisitedPixelShaders;					// std::set is sorted for consistent order while hunting
	UINT64 mSelectedPixelShader;							// Hash.  -1 now for unselected state.
	int mSelectedPixelShaderPos;							// -1 for unselected state.
	std::set<uint32_t> mSelectedPixelShader_IndexBuffer;	// std::set so that index buffers used with a shader will be sorted in log when marked
	std::set<uint32_t> mSelectedPixelShader_VertexBuffer;	// std::set so that index buffers used with a shader will be sorted in log when marked
	ID3D11PixelShader* mPinkingShader;						// Special pixels shader to mark a selection with hot pink.

	ShaderMap mShaders;										// All shaders ever registered with CreateXXXShader
	ShaderReloadMap mReloadedShaders;						// Shaders that were reloaded live from ShaderFixes
	ShaderReplacementMap mOriginalShaders;					// When MarkingMode=Original, switch to original. Also used for show_original and shader reversion
	// Bumped whenever shaders that already went through deferred ShaderRegex
	// analysis can become candidates for it again (config reload, shaders
	// reverted from ShaderFixes). Contexts only recheck a bound shader for
	// deferred analysis when it is bound, so this tells them to recheck the
	// shaders that are still bound from before:
	unsigned deferred_shader_generation;
	// Bumped after every insertion into or clearing of mShaderOverrideMap,
	// to invalidate the lookups each context caches for its draw calls
	// (HackerContext::LookupShaderOverride):
	unsigned shader_override_generation;
	// Bumped whenever an entry is added to or taken out of mShaders or
	// mReloadedShaders, see HackerContext::LookupShaderHandle():
	unsigned shader_handle_generation;
	static constexpr unsigned resource_cache_size = 1u << 11;
	static unsigned ResourceCacheIndex(ID3D11Resource *resource)
	{
		return ((uint64_t)(uintptr_t)resource * 0x9E3779B97F4A7C15ull) >> 53;
	}
	std::atomic_uint resource_erase_generation[resource_cache_size]{};

	std::set<UINT64> mVisitedComputeShaders;
	UINT64 mSelectedComputeShader;
	int mSelectedComputeShaderPos;

	std::set<UINT64> mVisitedGeometryShaders;
	UINT64 mSelectedGeometryShader;
	int mSelectedGeometryShaderPos;

	std::set<UINT64> mVisitedDomainShaders;
	UINT64 mSelectedDomainShader;
	int mSelectedDomainShaderPos;

	std::set<UINT64> mVisitedHullShaders;
	UINT64 mSelectedHullShader;
	int mSelectedHullShaderPos;

	ShaderOverrideMap mShaderOverrideMap;
	TextureOverrideMap mTextureOverrideMap;
	std::shared_ptr<struct LodProgram> lod_program;
	std::unordered_map<const TextureOverride*, PaletteDeclaration> dx12_palette_ranges;
	std::shared_ptr<struct PaletteMeshCache> dx12_palette_meshes;
	std::unordered_map<UINT, PaletteDeclaration::Registration> dx12_skin_registrations;
	Dx12InferredSkinCandidates dx12_inferred_skin_candidates;
	std::unordered_map<uint32_t, SkinBlendOverride> skin_blend_by_texcoord;
	FuzzyTextureOverrides mFuzzyTextureOverrides;
	std::array<std::vector<const FuzzyMatchResourceDesc *>, D3D11_RESOURCE_DIMENSION_TEXTURE3D + 1> fuzzy_texture_overrides_by_dimension;
	CRITICAL_SECTION resource_creation_overrides_lock;

	CRITICAL_SECTION mShaderBindingsLock;
	std::unordered_map<UINT64, ShaderBindings> mShaderBindingsCache;
	// What a shader made from other bytecode than the game's declares, which
	// mShaderBindingsCache does not say: the structured and raw buffer t slots of
	// each ShaderFixes and ShaderRegex replacement. Under mShaderBindingsLock.
	std::unordered_map<ID3D11DeviceChild *, std::array<UINT64, 2>> mReplacementBufferSrvSlots;

	unordered_map<uint32_t, TextureOverrideFuzzyMatches> mTextureOverrideDrawIndexMap;  // Contains hash+TextureOverrides pairs indexed by match_index_count
	unordered_map<uint32_t, TextureOverrideFuzzyMatches> mTextureOverrideDrawVertexMap; // Contains hash+TextureOverrides pairs indexed by match_vertex_count

	// Statistics
	///////////////////////////////////////////////////////////////////////
	//                                                                   //
	//                  <==============================>                 //
	//                  < AB-BA TYPE DEADLOCK WARNING! >                 //
	//                  <==============================>                 //
	//                                                                   //
	// mResources is now protected by its own lock.                      //
	//                                                                   //
	// Never call into DirectX while holding g->mResourcesLock. DirectX  //
	// can take a lock of it's own, introducing a locking dependency. At //
	// other times DirectX can call into our resource release tracker    //
	// with their lock held, and we take the G->mResourcesLock, which    //
	// is another locking order dependency in the other direction,       //
	// leading to an AB-BA type deadlock.                                //
	//                                                                   //
	// If you ever need to obtain both mCriticalSection and              //
	// mResourcesLock simultaneously, be sure to take mCriticalSection   //
	// first so as not to introduce a three way AB-BC-CA deadlock.       //
	//                                                                   //
	// It's recommended to enable debug_locks=1 when working on any code //
	// dealing with these locks to detect ordering violations that have  //
	// the potential to lead to a deadlock if the timing is unfortunate. //
	//                                                                   //
	///////////////////////////////////////////////////////////////////////
	CRITICAL_SECTION mResourcesLock;
	ResourceMap mResources;

	// Guards insertion into and lookup in mResourceInfo, so that the
	// threads the game creates resources on do not queue up behind the
	// render thread's mCriticalSection for it. Entries are never removed
	// and never written again once inserted from resource creation; the
	// hash contamination fields are changed under mCriticalSection as
	// before. Take after mCriticalSection when both are needed, and do
	// not call into DirectX while holding it:
	CRITICAL_SECTION mResourceInfoLock;

	std::unordered_map<ID3D11Asynchronous*, AsyncQueryType> mQueryTypes;

	// These five items work with the *original* resource hash:
	ResourceInfoMap mResourceInfo;
	std::set<uint32_t> mRenderTargetInfo;					// std::set so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::set<uint32_t> mUnorderedAccessInfo;				// std::set so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::set<uint32_t> mDepthTargetInfo;					// std::set so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::set<uint32_t> mShaderResourceInfo;					// std::set so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::set<uint32_t> mCopiedResourceInfo;					// std::set so that ShaderUsage.txt is sorted - lookup time is O(log N)

	std::set<ID3D11Resource *> mVisitedRenderTargets;						// std::set is sorted for consistent order while hunting
	ID3D11Resource *mSelectedRenderTarget;
	int mSelectedRenderTargetPos;
	// Snapshot of all targets for selection.
	ID3D11Resource *mSelectedRenderTargetSnapshot;
	std::set<ID3D11Resource *> mSelectedRenderTargetSnapshotList;			// std::set so that render targets will be sorted in log when marked
	// Relations
	std::map<UINT64, ShaderInfoData> mVertexShaderInfo;			// std::map so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::map<UINT64, ShaderInfoData> mHullShaderInfo;			// std::map so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::map<UINT64, ShaderInfoData> mDomainShaderInfo;			// std::map so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::map<UINT64, ShaderInfoData> mGeometryShaderInfo;		// std::map so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::map<UINT64, ShaderInfoData> mPixelShaderInfo;			// std::map so that ShaderUsage.txt is sorted - lookup time is O(log N)
	std::map<UINT64, ShaderInfoData> mComputeShaderInfo;		// std::map so that ShaderUsage.txt is sorted - lookup time is O(log N)

	Globals() :

		mSelectedRenderTargetSnapshot(0),
		mSelectedRenderTargetPos(-1),
		mSelectedRenderTarget((ID3D11Resource *)-1),
		mSelectedPixelShader(-1),
		mSelectedPixelShaderPos(-1),
		mSelectedVertexShader(-1),
		mSelectedVertexShaderPos(-1),
		mSelectedIndexBuffer(-1),
		mSelectedIndexBufferPos(-1),
		mSelectedVertexBuffer(-1),
		mSelectedVertexBufferPos(-1),
		mSelectedComputeShader(-1),
		mSelectedComputeShaderPos(-1),
		mSelectedGeometryShader(-1),
		mSelectedGeometryShaderPos(-1),
		mSelectedDomainShader(-1),
		mSelectedDomainShaderPos(-1),
		mSelectedHullShader(-1),
		mSelectedHullShaderPos(-1),
		mPinkingShader(0),
		deferred_shader_generation(0),
		shader_override_generation(1), // 0 marks unused cache entries
		shader_handle_generation(1), // likewise

		hunting(HUNTING_MODE_DISABLED),
		overlay_buffer_hash_lifetime(-1),
		fix_enabled(true),
		config_reloadable(false),
		show_original_enabled(false),
		huntTime(0),
		verbose_overlay(false),
		suppress_overlay(false),
		gSelectedVertexBufferSlotId(-1),
		gResetSelectedVertexBufferSlotId(false),

		deferred_contexts_enabled(true),

		frame_analysis_registered(false),
		analyse_frame(false),
		analyse_frame_no(0),
		def_analyse_options(FrameAnalysisOptions::INVALID),
		cur_analyse_options(FrameAnalysisOptions::INVALID),

		shader_hash_type(ShaderHashType::FNV),
		extended_rendering(true),
		dx12_dump_hashes(false),
		dx12_debug_layer(false),
		dx12_dred(false),
		dx12_stall_dump_seconds(0),
		dx12_evict_idle(true),
		dx12_evict_idle_seconds(10),
		dx12_evict_budget_percent(75),
		dx12_defer_upload_hash(1),
		vk_dump_hashes(false),
		vk_native_backend(false),
		vk_buffers_first(false),
		vk_cache_patched_shaders(true),
		dx12_cache_patched_shaders(true),
		track_region_hashes(false),
		track_implicit_index_buffers(false),
		any_override_byte_width(false),
		any_override_num_elements(false),
		any_expand_region_copy(false),
		any_deny_cpu_read(false),
		allow_buffer_resize(true),
		texture_hash_version(0),
		match_lower_mip_textures(false),
		EXPORT_SHADERS(false),
		EXPORT_HLSL(0),
		EXPORT_FIXED(false),
		EXPORT_BINARY(false),
		CACHE_SHADERS(true),
		DumpUsage(false),
		ENABLE_TUNE(false),
		gTuneStep(0.001f),

		iniParamsReserved(0),

		constants_run(false),
		frame_no(0),
		hWnd(NULL),
		hide_cursor(false),
		cursor_upscaling_bypass(true),
		check_foreground_window(false),
		disable_input(false),
		input_disable_scope(InputDisableScope::INVALID),

		GAME_INTERNAL_WIDTH(1), // it gonna be used by mouse pos hook in case of softwaremouse is on and it can be called before
		GAME_INTERNAL_HEIGHT(1),//  the swap chain is created and the proper data set to avoid errors in the hooked winapi functions
		SCREEN_WIDTH(-1),
		SCREEN_HEIGHT(-1),
		SCREEN_REFRESH(-1),
		SCREEN_FULLSCREEN(0),
		SCREEN_ALLOW_COMMANDS(false),
		upscaling_hooks_armed(true),
		upscaling_command_list_using_explicit_bb_flip(false),
		bb_is_upscaling_bb(false),
		implicit_post_checktextureoverride_used(false),

		marking_mode(MarkingMode::INVALID),
		marking_actions(MarkingAction::INVALID),
		ZBufferHashToInject(0),
		SCISSOR_DISABLE(0),

		load_library_redirect(2),
		enable_check_interface(false),
		enable_create_device(0),
		enable_platform_update(false),
		force_multithreaded_device(false),
		bIntendedTargetExe(false),
		gReloadConfigPending(false),
		gConfigInitialized(false),
		gWipeUserConfig(false),
		user_config_dirty(false),
		gShowWarnings(true),
		gDllInitializationDelay(0),
		gSettingsAutoSaveInterval(0),
		gConfigInitializationDelay(0),
		gSkipEarlyIncludesLoad(true),
		gFallbackScreenWidth(0),
		gFallbackScreenHeight(0),
		gForceDetectColorSpace(false),
		share_duplicate_resources(true),
		prefetch_resource_files(true),
		dump_all_profiles(false),
		gSystemTickCount(0),
		gTime(0),
		gFrameTime(0)
	{
		int i;

		// Sized for a large game up front so that the maps the render
		// thread looks up on every draw call do not rehash under their
		// locks while the game is streaming resources in:
		mResources.reserve(1 << 17);
		mShaders.reserve(1 << 14);
		mReloadedShaders.reserve(1 << 14);

		SHADER_PATH[0] = 0;
		SHADER_CACHE_PATH[0] = 0;
		CHAIN_DLL_PATH[0] = 0;

		ANALYSIS_PATH[0] = 0;

		for (i = 0; i < 4; i++)
			gTuneValue[i] = 1.0f;

		for (i = 0; i < 11; i++)
			FILTER_REFRESH[i] = 0;

		ticks_at_launch = GetSystemTicks();
	}
};

// Everything in this struct has a unique copy per thread. It would be vastly
// simpler to just use the "thread_local" keyword, but MSDN warns that it can
// interfere with delay loading DLLs (without any detail as to what it means by
// that), so to err on the side of caution I'm using the old Win32 TLS API. We
// are using a structure to ensure we only consume a single TLS slot since they
// are limited, regardless of how many thread local variables we might want in
// the future. Use the below accessor function to get a pointer to this
// structure for the current thread.
struct TLS
{
	// This is set before calling into a DirectX function known to be
	// problematic if hooks are in use that can lead to one of our
	// functions being called unexpectedly if DirectX (or a third party
	// tool sitting between us and DirectX) has implemented the function we
	// are calling in terms of other hooked functions. We check if it is
	// set from any function known to be one called by DirectX and call
	// straight through to the original function if it is set.
	//
	// This is very much a band-aid solution to one of the fundamental
	// problems associated with hooking, but unfortunately hooking is a
	// reality we cannot avoid and in many cases a necessary evil to solve
	// certain problems. This is not a complete solution - it protects
	// against known cases where a function we call can manage to call back
	// into us, but does not protect against unknown cases of the same
	// problem, or cases where we call a function that has been hooked by a
	// third party tool (which we can use other strategies to avoid, such
	// as the unhookable UnhookableCreateDevice).
	bool hooking_quirk_protection;

	LockStack locks_held;

	bool com_initialized;

	// The innermost Profiling::Spike::SelfTime open on this thread
	void *spike_self_time;

	// What GetResourceHandleInfo() found in G->mResources on this thread.
	// Only entries it found are kept: they stay where they are until
	// erased, which G->resource_erase_generation tells. Part of this
	// structure because it is freed without its destructor running. A set
	// keeps the last two entries made in it, the newer one first.
	ID3D11Buffer *region_buffer = nullptr;
	ResourceHandleInfo *region_info = nullptr;
	uint64_t region_generation = 0;
	struct ResourceHandleCacheSet {
		ID3D11Resource *resource[2];
		struct ResourceHandleInfo *info[2];
		unsigned generation[2];
	} resource_handle_cache[Globals::resource_cache_size];

	TLS() :
		hooking_quirk_protection(false),
		com_initialized(false),
		spike_self_time(NULL),
		resource_handle_cache()
	{}
};

extern DWORD tls_idx;
static struct TLS* get_tls()
{
	TLS* tls = (TLS*)TlsGetValue(tls_idx);

	if (!tls)
	{
		tls = new TLS();
		TlsSetValue(tls_idx, tls);
	}

	return tls;
}

inline bool EnsureCOM()
{
	TLS* tls = get_tls();

	if (tls->com_initialized)
		return true;

	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

	if (hr == RPC_E_CHANGED_MODE)
		return true;

	if (FAILED(hr))
		return false;

	tls->com_initialized = (hr == S_OK);

	return true;
}

extern Globals *G;

static inline ShaderMap::iterator lookup_shader_hash(ID3D11DeviceChild *shader)
{
	return Profiling::lookup_map(G->mShaders, shader, &Profiling::shader_hash_lookup_overhead);
}

static inline ShaderReloadMap::iterator lookup_reloaded_shader(ID3D11DeviceChild *shader)
{
	return Profiling::lookup_map(G->mReloadedShaders, shader, &Profiling::shader_reload_lookup_overhead);
}

static inline ShaderReplacementMap::iterator lookup_original_shader(ID3D11DeviceChild *shader)
{
	return Profiling::lookup_map(G->mOriginalShaders, shader, &Profiling::shader_original_lookup_overhead);
}

static inline ShaderOverrideMap::iterator lookup_shaderoverride(UINT64 hash)
{
	return Profiling::lookup_map(G->mShaderOverrideMap, hash, &Profiling::shaderoverride_lookup_overhead);
}

static inline ResourceMap::iterator lookup_resource_handle_info(ID3D11Resource *resource)
{
	return Profiling::lookup_map(G->mResources, resource, &Profiling::texture_handle_info_lookup_overhead);
}

static inline TextureOverrideMap::iterator lookup_textureoverride(uint32_t hash)
{
	return Profiling::lookup_map(G->mTextureOverrideMap, hash, &Profiling::textureoverride_lookup_overhead);
}
