#pragma once

// The messages of the desktop channel and their wire encoding, as
// docs/desktop-channel.md defines them. This file does not depend on the rest
// of the DLL, so the vector test in tools/harness builds it on its own.

#include <stdint.h>
#include <string.h>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace DesktopProtocol {

const uint16_t VERSION = 1;
// A whole frame, length field included
const uint32_t MAX_FRAME_SIZE = 4 << 20;
const uint32_t HEADER_SIZE = 12;

enum class MessageType : uint16_t {
	Hello       = 0x0001,
	HelloReply  = 0x0002,
	Ping        = 0x0003,
	Pong        = 0x0004,
	Error       = 0x00FF,
	GetVars     = 0x0010,
	VarsReply   = 0x0011,
	SetVars     = 0x0012,
	VarsApplied = 0x0013,
	BeginTrial  = 0x0014,
	EndTrial    = 0x0015,
	TrialState  = 0x0016,
	Event       = 0x0020,
	GetToggleLocks    = 0x0030,
	ToggleLocks       = 0x0031,
	SetToggleLock     = 0x0032,
	ToggleLockApplied = 0x0033,
	GetActiveMods     = 0x0040,
	ActiveModsReply   = 0x0041,
	GetKeyBindings    = 0x0050,
	KeyBindingsReply  = 0x0051,
	WatchVars         = 0x0052,
	WatchVarsReply    = 0x0053,
	VarChanged        = 0x0054,
	TriggerBinding    = 0x0055,
	BindingTriggered  = 0x0056,
	GetTriggerBindings = 0x0057,
	TriggerBindingsReply = 0x0058,
	GetSweepBindings = 0x0059,
	SweepBindingsReply = 0x005A,
	ReloadConfig      = 0x0060,
	ReloadQueued      = 0x0061,
	GetDiagnostics    = 0x0062,
	DiagnosticsReply  = 0x0063,
	Hunt              = 0x0070,
	HuntState         = 0x0071,
	Analyse           = 0x0072,
	AnalysisState     = 0x0073,
	Profile           = 0x0074,
	ProfileState      = 0x0075,
	RenderDiagnostics = 0x0076,
	RenderDiagnosticState = 0x0077,
	ShaderAnalysis = 0x0078,
	ShaderAnalysisState = 0x0079,
	ShaderQuery = 0x007A,
	ShaderCompare = 0x007B,
	ShaderRule = 0x007C,
	ShaderPage = 0x007D,
	ShaderArtifact = 0x007E,
	ShaderCancelRequest = 0x007F,
	PickArm     = 0x0100,
	PickArmed   = 0x0101,
	PickResult  = 0x0102,
	PickFailed  = 0x0103,
	OverlaySurface    = 0x0200,
	OverlaySetTexture = 0x0201,
	OverlayTextureSet = 0x0202,
	OverlayFrame      = 0x0203,
	OverlayCapture    = 0x0204,
	OverlayCaptured   = 0x0205,
	OverlayInput      = 0x0206,
};

enum RenderApi : uint8_t {
	RENDER_D3D11  = 1,
	RENDER_D3D12  = 2,
	RENDER_VULKAN = 3,
};

const uint64_t CAPABILITY_VARS         = 1ull << 0;
const uint64_t CAPABILITY_PICK_D3D11   = 1ull << 1;
const uint64_t CAPABILITY_OVERLAY      = 1ull << 2;
const uint64_t CAPABILITY_TOGGLE_LOCK  = 1ull << 3;
const uint64_t CAPABILITY_ACTIVE_MODS  = 1ull << 4;
const uint64_t CAPABILITY_KEY_BINDINGS = 1ull << 5;
const uint64_t CAPABILITY_RELOAD       = 1ull << 6;
const uint64_t CAPABILITY_TRIAL        = 1ull << 7;
const uint64_t CAPABILITY_SHARED_WATCH = 1ull << 8;
const uint64_t CAPABILITY_HUNTING      = 1ull << 9;
const uint64_t CAPABILITY_ANALYSIS     = 1ull << 10;
const uint64_t CAPABILITY_PROFILE      = 1ull << 11;
const uint64_t CAPABILITY_TRIGGER_BINDING = 1ull << 12;
const uint64_t CAPABILITY_SWEEP_BINDINGS = 1ull << 13;
const uint64_t CAPABILITY_BINDING_RESULT = 1ull << 14;
// Bit 15 was used by the development build that returned full snapshots.
const uint64_t CAPABILITY_RENDER_DIAGNOSTICS = 1ull << 16;

const uint64_t CAPABILITY_SHADER_ANALYSIS = 1ull << 17;
const uint64_t CAPABILITY_LOD_DIAGNOSTICS = 1ull << 18;

enum BindingAction : uint8_t {
	BINDING_PRESS = 1,
	BINDING_NEXT,
	BINDING_PREVIOUS,
	BINDING_HOLD,
	BINDING_RELEASE,
	BINDING_CHECK,
};

enum KeyBindingKind : uint8_t {
	KEY_ACTIVATE = 1,
	KEY_HOLD     = 2,
	KEY_TOGGLE   = 3,
	KEY_CYCLE    = 4,
};

enum WatchVarsMode : uint8_t {
	WATCH_OFF       = 0,
	WATCH_KEY_BOUND = 1,
	WATCH_EXPLICIT  = 2,
	WATCH_ADDITIONAL = 3,
	WATCH_CLEAR_ADDITIONAL = 4,
};

enum VarChangeSource : uint8_t {
	VAR_CHANGE_KEY    = 1,
	VAR_CHANGE_SCRIPT = 2,
	VAR_CHANGE_DESKTOP = 3,
};

const uint8_t RELOAD_FLAG_WIPE_USER_CONFIG = 1 << 0;

enum DiagnosticLevel : uint8_t {
	DIAG_INFO    = 1,
	DIAG_NOTICE  = 2,
	DIAG_WARNING = 3,
	DIAG_ERROR   = 4,
};

enum EventKind : uint16_t {
	EVENT_RELOADED            = 1,
	EVENT_SHUTDOWN            = 2,
	EVENT_TOGGLE_LOCK_BLOCKED = 3,
	EVENT_QUEUE_OVERFLOW       = 4,
	EVENT_TRIAL_ENDED          = 5,
	EVENT_HUNTING_CHANGED      = 6,
	EVENT_ANALYSIS_CHANGED     = 7,
};

const uint8_t TRIGGER_DESKTOP = 1;
const uint8_t TRIGGER_KEY     = 2;

const uint32_t PICK_HITS_OVERFLOW    = 1 << 0;
const uint32_t PICK_DEFERRED_SKIPPED = 1 << 1;

const uint8_t HIT_DEPTH_PASSED = 1 << 0;
const uint8_t HIT_FRONT_FACE = 1 << 1;

const uint8_t ORIGIN_GAME         = 1;
const uint8_t ORIGIN_COMMAND_LIST = 2;

enum DrawCallType : uint8_t {
	CALL_DRAW                             = 1,
	CALL_DRAW_INDEXED                     = 2,
	CALL_DRAW_INSTANCED                   = 3,
	CALL_DRAW_INDEXED_INSTANCED           = 4,
	CALL_DRAW_AUTO                        = 5,
	CALL_DRAW_INSTANCED_INDIRECT          = 6,
	CALL_DRAW_INDEXED_INSTANCED_INDIRECT  = 7,
};

const uint8_t OVERRIDE_TEXTURE = 1;
const uint8_t OVERRIDE_SHADER  = 2;

enum OverlayTextureKind : uint8_t {
	OVERLAY_NONE    = 0,
	OVERLAY_KMT     = 1,
	OVERLAY_SECTION = 2,
};

// The header of an OVERLAY_SECTION mapping: u64 seq, u32 width, u32 height,
// u32 stride, then the rows
const uint32_t OVERLAY_SECTION_HEADER = 20;

enum OverlayCursor : uint8_t {
	CURSOR_ARROW       = 0,
	CURSOR_IBEAM       = 1,
	CURSOR_HAND        = 2,
	CURSOR_SIZE_WE     = 3,
	CURSOR_SIZE_NS     = 4,
	CURSOR_NOT_ALLOWED = 5,
	CURSOR_WAIT        = 6,
};

enum OverlayInputKind : uint8_t {
	INPUT_MOVE          = 1,
	INPUT_BUTTON        = 2,
	INPUT_WHEEL         = 3,
	INPUT_KEY           = 4,
	INPUT_CHAR          = 5,
	INPUT_CAPTURE_ENDED = 6,
};

enum OverlayButton : uint8_t {
	BUTTON_LEFT    = 1,
	BUTTON_RIGHT   = 2,
	BUTTON_MIDDLE  = 3,
	BUTTON_BACK    = 4,
	BUTTON_FORWARD = 5,
};

const uint32_t MOD_SHIFT_BIT = 1 << 0;
const uint32_t MOD_CTRL_BIT  = 1 << 1;
const uint32_t MOD_ALT_BIT   = 1 << 2;
const uint32_t MOD_WIN_BIT   = 1 << 3;

struct Hello {
	std::string client;
	uint16_t min_version = 0, max_version = 0;
};

struct HelloReply {
	uint16_t version = 0;
	std::string dll_version;
	uint32_t pid = 0;
	std::string exe_path;
	std::string importer_folder;
	uint8_t render_api = 0;
	uint64_t capabilities = 0;
};

struct Ping { uint64_t nonce = 0; };
struct Pong { uint64_t nonce = 0; };

struct Error {
	std::string code;
	std::string detail;
};

struct GetVars { std::vector<std::string> names; };

struct Var {
	std::string name;
	bool exists = false;
	float value = 0;
};

struct VarsReply { std::vector<Var> values; };

struct Assign {
	std::string name;
	float value = 0;
};

struct SetVars { std::vector<Assign> vars; };

struct BeginTrial : SetVars {
	uint64_t id = 0;
	uint32_t duration_ms = 0;
};

struct EndTrial { uint64_t id = 0; };

enum TrialStatus : uint8_t {
	TRIAL_ACTIVE = 1,
	TRIAL_ENDED = 2,
	TRIAL_EXPIRED = 3,
	TRIAL_RELOADED = 4,
};

struct TrialState {
	uint64_t id = 0;
	uint64_t frame = 0;
	uint8_t status = 0;
	std::vector<std::string> preserved;
};

struct GetToggleLocks {};
struct ToggleLocks { std::vector<std::string> directories; };
struct SetToggleLock { std::string directory; bool locked; };
using ToggleLockApplied = SetToggleLock;

struct GetActiveMods { uint32_t window_frames = 0; };

struct ActiveMod {
	std::string ini_path;
	uint64_t last_frame = 0;
	uint32_t hit_count = 0;
};

struct ActiveConflict {
	uint8_t kind = 0;
	uint64_t hash = 0;
	uint64_t last_frame = 0;
	std::vector<std::string> ini_paths;
};

struct ActiveModsReply {
	uint64_t frame = 0;
	std::vector<ActiveMod> mods;
	std::vector<ActiveConflict> conflicts;
};

struct GetKeyBindings {
	bool active_only = false;
	uint32_t window_frames = 0;
};

struct KeyBindingVar {
	std::string name;
	float current_value = 0;
	std::vector<float> cycle_values;
};

struct KeyBinding {
	uint64_t id = 0;
	bool transitioning = false;
	bool conditional = false;
	std::string section;
	std::string ini_path;
	uint8_t kind = 0;
	bool active = false;
	bool condition_met = false;
	bool toggle_locked = false;
	std::vector<std::string> keys;
	std::vector<std::string> back_keys;
	int32_t current_index = -1;
	std::vector<KeyBindingVar> vars;
};

struct KeyBindingsReply {
	uint64_t frame = 0;
	std::vector<KeyBinding> bindings;
};

struct TriggerBindingsReply : KeyBindingsReply {};
struct SweepBindingsReply : TriggerBindingsReply {};

struct TriggerBinding {
	uint64_t id;
	uint64_t operation;
	uint8_t action;
	uint32_t hold_ms;
	int32_t expected_index;
};

struct BindingTriggered {
	uint64_t frame;
	int32_t before;
	int32_t after;
	bool transitioning;
};

struct WatchVars {
	uint8_t mode = 0;
	std::vector<std::string> names;
};

struct WatchVarsReply {
	uint8_t mode = 0;
	uint32_t watched_count = 0;
};

struct VarChange {
	std::string name;
	float old_value = 0;
	float new_value = 0;
	std::string ini_path;
	std::string key_section;
	bool has_cycle_max = false;
	float cycle_max = 0;
};

struct VarChanged {
	uint64_t frame = 0;
	uint8_t source = 0;
	std::vector<VarChange> changes;
};

struct ReloadConfig { uint8_t flags = 0; };
struct ReloadQueued { uint64_t frame = 0; };
struct GetDiagnostics {};

struct Diagnostic {
	uint8_t level = 0;
	std::string ini_path;
	uint32_t line = 0;
	std::string section;
	std::string message;
};

struct DiagnosticsReply {
	uint64_t reload_frame = 0;
	uint32_t load_duration_ms = 0;
	uint32_t loaded_inis = 0;
	std::vector<Diagnostic> diagnostics;
};

struct VarsApplied {
	uint64_t frame = 0;
	std::vector<Var> values;
};

struct Event {
	uint16_t kind = 0;
	uint64_t frame = 0;
};

enum HuntAction : uint8_t {
	HUNT_QUERY, HUNT_BEGIN, HUNT_ENABLE, HUNT_DISABLE, HUNT_NEXT, HUNT_PREVIOUS,
	HUNT_SELECT, HUNT_MARK, HUNT_MODE, HUNT_END, HUNT_CLEAR,
};

enum HuntKind : uint8_t {
	HUNT_ALL, HUNT_VS, HUNT_HS, HUNT_DS, HUNT_GS, HUNT_PS, HUNT_CS, HUNT_IB, HUNT_VB, HUNT_RT,
};

enum AnalysisAction : uint8_t { ANALYSIS_QUERY, ANALYSIS_BEGIN, ANALYSIS_CANCEL };
enum AnalysisPhase : uint8_t {
	ANALYSIS_IDLE, ANALYSIS_RECORDING, ANALYSIS_SAVING, ANALYSIS_COMPLETE,
	ANALYSIS_PARTIAL, ANALYSIS_FAILED, ANALYSIS_CANCELLED, ANALYSIS_EXTERNAL,
};

struct HuntTarget {
	uint8_t kind = 0;
	uint64_t value = 0;
};

struct Hunt {
	uint8_t action = 0;
	uint8_t kind = 0;
	uint8_t mode = 0;
	uint64_t id = 0;
	uint64_t target = 0;
	uint32_t offset = 0;
	uint16_t limit = 0;
};

struct HuntState {
	uint64_t frame = 0;
	bool enabled = false;
	bool busy = false;
	uint8_t mode = 0;
	uint16_t supported = 0;
	uint32_t total = 0;
	std::vector<HuntTarget> selected;
	std::vector<HuntTarget> visited;
	std::vector<HuntTarget> related;
	bool truncated = false;
};

struct Analyse {
	uint8_t action = 0;
	uint64_t id = 0;
	uint16_t frames = 0;
	uint32_t options = 0;
	uint32_t first_draw = 0;
	uint32_t last_draw = 0;
	uint64_t shader = 0;
	uint16_t max_resources = 0;
	uint16_t readback_mb = 0;
};

struct AnalysisState {
	uint64_t frame = 0;
	bool ready = false;
	uint8_t phase = 0;
	uint32_t options = 0;
	uint16_t requested = 0;
	uint16_t recorded = 0;
	uint32_t draws = 0;
	uint32_t matched = 0;
	uint32_t resources = 0;
	uint32_t missing = 0;
	uint64_t reserved_bytes = 0;
	std::string directory;
	std::string detail;
};

enum ProfileAction : uint8_t { PROFILE_QUERY, PROFILE_BEGIN, PROFILE_STOP, PROFILE_CANCEL };
enum ProfilePhase : uint8_t { PROFILE_IDLE, PROFILE_WARMUP, PROFILE_RECORDING, PROFILE_DRAINING,
	PROFILE_COMPLETE, PROFILE_CANCELLED, PROFILE_EXPIRED };
enum ProfileOptions : uint8_t { PROFILE_THREAD_CPU = 1, PROFILE_DETAIL = 2 };

struct ShaderRow {
	uint64_t id = 0;
	uint64_t hash = 0;
	std::string stage;
	std::string format;
	std::string entry;
	std::string status;
	uint32_t operations = 0;
	bool portable = false;
	uint32_t textures = 0;
	uint32_t samplers = 0;
	uint32_t constants = 0;
	bool resources_known = false;
	uint32_t structured = 0, raw = 0, storage = 0;
	std::string outputs;
	bool strict = false;
	bool family = false;
	std::string decision;
	uint16_t operation_overlap = 0;
	uint16_t triple_overlap = 0;
};

struct ShaderSlot {
	uint32_t logical = 0;
	uint32_t physical = 0;
};

struct ShaderAnalysis {
	uint8_t action = 0;
	uint64_t id = 0;
};

struct ShaderCancelRequest {
	uint32_t target = 0;
};

enum ShaderScan : uint8_t { SCAN_NOT_STARTED, SCAN_COLLECTING, SCAN_COMPLETE, SCAN_CANCELLED, SCAN_FAILED };

struct ShaderAnalysisState {
	bool active = false;
	uint8_t scan = SCAN_NOT_STARTED;
	uint64_t generation = 0;
	uint32_t registered = 0;
	uint32_t ready = 0;
	uint32_t pending = 0;
	uint32_t unsupported = 0;
	uint32_t insufficient = 0;
	uint32_t ambiguous = 0;
	uint32_t dropped = 0;
	uint32_t missing = 0;
	uint64_t retained = 0;
};

struct ShaderQuery {
	uint64_t upload = 0;
	uint64_t generation = 0;
	uint64_t reference = 0;
	uint64_t hash = 0;
	std::string stage;
	std::string format;
	uint8_t mode = 0;
	bool near_matches = false;
	bool inspect = false;
	std::string outputs;
	std::string resources;
	std::string cb_bytes;
	uint32_t offset = 0;
	uint16_t limit = 0;
	std::vector<uint64_t> scope;
};

struct ShaderCompare {
	uint64_t upload = 0;
	uint64_t reference = 0;
	uint64_t candidate = 0;
	std::string slots;
};

struct ShaderRule {
	uint64_t upload = 0;
	uint64_t generation = 0;
	uint8_t mode = 0;
	bool validate = false;
	uint32_t offset = 0;
	uint16_t limit = 0;
	std::vector<uint64_t> include;
	std::vector<uint64_t> exclude;
	std::vector<uint64_t> review;
	std::vector<uint64_t> scope;
};

struct ShaderPage {
	uint64_t generation = 0;
	uint64_t artifact = 0;
	uint32_t size = 0;
	uint32_t evaluated = 0;
	uint32_t total = 0;
	uint32_t expected = 0;
	uint32_t inconclusive = 0;
	bool incomplete = false;
	std::string stage;
	bool tested = false;
	std::string outputs;
	std::string resources;
	uint32_t cb_bytes = 0;
	uint32_t cb_used = 0;
	std::vector<ShaderRow> rows;
	std::vector<ShaderSlot> mappings;
};

struct ShaderArtifact {
	uint64_t id = 0;
	uint32_t size = 0;
	uint32_t offset = 0;
	std::vector<uint8_t> data;
};

enum RenderDiagnosticAction : uint8_t { DIAG_QUERY, DIAG_BEGIN, DIAG_END, DIAG_CANCEL };
enum RenderDiagnosticMode : uint8_t { DIAG_FAILURES = 1, DIAG_DEPENDENCIES = 2, DIAG_LOD = 3 };

struct RenderDiagnostics {
	uint8_t action = 0;
	uint64_t id = 0;
	uint8_t mode = 0;
	uint32_t duration_ms = 0;
	uint64_t after = 0;
	uint16_t limit = 0;
	bool queues = false;
};

struct RenderReason {
	std::string stage, reason;
	uint16_t count;
};

struct LodDiagnostic {
	uint64_t generation = 0, shader = 0;
	uint32_t index = 0, output = 0, uv = 0, blend = 0, candidates = 0;
};

struct RenderEvent {
	uint64_t sequence = 0, frame = 0;
	uint32_t elapsed_ms = 0;
	std::string stage, reason;
	uint32_t list = 0, producer = 0, consumer = 0, fence = 0;
	uint64_t required = 0, completed = 0;
	LodDiagnostic lod;
};

struct RenderDiagnosticState {
	uint8_t mode = 0;
	bool recording = false;
	uint32_t elapsed_ms = 0;
	uint64_t failures = 0, dependencies = 0;
	uint64_t next_after = 0;
	bool more = false;
	std::vector<RenderReason> reasons;
	std::vector<RenderEvent> events;
};

struct Profile {
	uint8_t action = 0;
	uint64_t id = 0;
	uint16_t frames = 0;
	uint16_t warmup = 0;
	uint32_t duration_ms = 0;
	uint8_t flags = 0;
	uint16_t offset = 0;
	uint16_t limit = 0;
};

struct ProfileFrame {
	uint64_t frame = 0;
	uint64_t interval_ns = 0;
	uint32_t draws = 0;
	uint16_t main_category = 0;
	uint64_t main_ns = 0;
};

struct ProfileMetric {
	uint8_t kind = 0;
	uint16_t category = 0;
	std::string name;
	uint64_t calls = 0;
	uint64_t total_ns = 0;
	uint64_t bytes = 0;
};

struct ProfileState {
	uint8_t phase = 0;
	uint8_t flags = 0;
	uint16_t warmed = 0;
	uint16_t recorded = 0;
	uint64_t cpu_ns = 0;
	bool cpu_valid = false;
	bool truncated = false;
	uint32_t incomplete_gpu = 0;
	uint16_t offset = 0;
	std::vector<ProfileFrame> samples;
	std::vector<ProfileMetric> metrics;
};

struct PickArm {
	uint8_t cursor = 0;
	float x = 0, y = 0;
};

struct PickArmed { uint64_t capture_id = 0; };

struct PickFailed {
	uint64_t capture_id = 0;
	std::string code;
	std::string detail;
};

struct Hit {
	uint32_t record = 0;
	uint32_t primitive = 0;
	float depth = 0;
	uint8_t flags = 0;
};

struct Buffer {
	uint32_t hash = 0, orig_hash = 0;
	bool has_region = false;
	uint32_t region_hash = 0;
	uint32_t offset = 0;
	uint32_t format_or_stride = 0;
};

struct VertexBuffer {
	uint8_t slot = 0;
	Buffer buffer;
};

struct Shader {
	uint64_t hash = 0;
	bool replaced = false;
};

struct Texture {
	uint8_t stage = 0, slot = 0;
	uint32_t hash = 0, orig_hash = 0;
	uint8_t dimension = 0;
	uint32_t width = 0, height = 0, format = 0;
};

struct Surface {
	uint32_t hash = 0, width = 0, height = 0, format = 0;
};

struct Target {
	uint8_t slot = 0;
	Surface surface;
};

struct Override {
	uint8_t kind = 0;
	std::string section;
	std::string ini_path;
};

struct CommandOrigin {
	std::string section;
	std::string ini_path;
	std::string line;
};

struct Record {
	uint32_t id = 0;
	uint8_t origin = 0;
	uint32_t draw_number = 0;
	uint8_t call = 0;
	uint32_t count = 0, instances = 0, start = 0;
	int32_t base_vertex = 0;
	uint32_t start_instance = 0;
	uint8_t topology = 0;
	uint8_t depth_func = 0;
	bool has_ib = false;
	Buffer ib;
	std::vector<VertexBuffer> vbs;
	Shader shaders[5];
	std::vector<Texture> srvs;
	std::vector<Target> rts;
	bool has_ds = false;
	Surface ds;
	std::vector<Override> overrides;
	// Only when origin is ORIGIN_COMMAND_LIST
	CommandOrigin command_list;
};

struct PickResult {
	uint64_t capture_id = 0;
	uint64_t frame = 0;
	uint8_t trigger = 0;
	uint32_t window_width = 0, window_height = 0;
	float cursor_x = 0, cursor_y = 0;
	uint32_t flags = 0;
	uint32_t hit_total = 0;
	std::vector<Hit> hits;
	std::vector<Record> records;
};

struct OverlaySurface {
	uint32_t hwnd = 0, width = 0, height = 0, dpi = 0;
	uint32_t luid_low = 0;
	int32_t luid_high = 0;
};

struct OverlaySetTexture {
	uint8_t kind = 0;
	uint32_t handle = 0;
	std::string section;
	uint32_t width = 0, height = 0;
};

struct OverlayTextureSet {};

struct OverlayFrame { uint64_t seq = 0; };

struct OverlayCapture {
	bool capture = false;
	uint8_t cursor = 0;
};

struct OverlayCaptured {};

struct OverlayInput {
	uint8_t kind = 0;
	int32_t x = 0, y = 0;
	uint8_t button = 0;
	bool down = false;
	int16_t delta = 0;
	uint16_t vk = 0, scan = 0;
	uint32_t mods = 0;
	uint32_t rune = 0;
};

// Encodes payloads. The first value that cannot be encoded (a string over
// 65535 bytes or not UTF-8, a list over its count's width) makes failed stick.
class Writer {
public:
	std::vector<uint8_t> buf;
	bool failed = false;

	void u8(const char*, uint8_t v) { buf.push_back(v); }
	void u16(const char*, uint16_t v) { put(&v, 2); }
	void i16(const char*, int16_t v) { put(&v, 2); }
	void u32(const char*, uint32_t v) { put(&v, 4); }
	void u64(const char*, uint64_t v) { put(&v, 8); }
	void i32(const char*, int32_t v) { put(&v, 4); }
	void f32(const char*, float v) { put(&v, 4); }
	void boolean(const char*, bool v) { buf.push_back(v ? 1 : 0); }
	void str(const char*, const std::string &v);
	void check(bool ok) { if (!ok) failed = true; }

	template <class F> void object(const char*, F fn) { fn(); }
	template <class F> void optional(const char*, bool present, F fn)
	{
		boolean(NULL, present);
		if (present)
			fn();
	}
	template <class F> void conditional(const char*, bool present, F fn)
	{
		if (present)
			fn();
	}
	// Elements of `count_bytes` count width, each at least min_size bytes
	// on the wire (min_size only matters to the Reader)
	template <class T, class F> void list(const char*, int count_bytes, size_t, std::vector<T> &v, F fn)
	{
		uint64_t limit = count_bytes == 1 ? 0xff : count_bytes == 2 ? 0xffff : 0xffffffff;
		if (v.size() > limit) {
			failed = true;
			return;
		}
		if (count_bytes == 1)
			u8(NULL, (uint8_t)v.size());
		else if (count_bytes == 2)
			u16(NULL, (uint16_t)v.size());
		else
			u32(NULL, (uint32_t)v.size());
		for (T &e : v)
			fn(e);
	}
	template <class T, class F> void fixed(const char*, T *v, size_t n, F fn)
	{
		for (size_t i = 0; i < n; i++)
			fn(v[i]);
	}

private:
	void put(const void *v, size_t n)
	{
		buf.append_range(std::span(static_cast<const uint8_t*>(v), n));
	}
};

// Decodes a payload. The first short read or invalid value makes failed stick
// and every later read gives zero.
class Reader {
	std::span<const uint8_t> remaining;

public:
	bool failed = false;

	Reader(const uint8_t *data, size_t size) : remaining(data, size) {}

	void u8(const char*, uint8_t &v) { take(&v, 1); }
	void u16(const char*, uint16_t &v) { take(&v, 2); }
	void i16(const char*, int16_t &v) { take(&v, 2); }
	void u32(const char*, uint32_t &v) { take(&v, 4); }
	void u64(const char*, uint64_t &v) { take(&v, 8); }
	void i32(const char*, int32_t &v) { take(&v, 4); }
	void f32(const char*, float &v) { take(&v, 4); }
	void boolean(const char*, bool &v);
	void str(const char*, std::string &v);
	void check(bool ok) { if (!ok) failed = true; }

	template <class F> void object(const char*, F fn) { fn(); }
	template <class F> void optional(const char*, bool &present, F fn)
	{
		boolean(NULL, present);
		if (present)
			fn();
	}
	template <class F> void conditional(const char*, bool present, F fn)
	{
		if (present)
			fn();
	}
	template <class T, class F> void list(const char*, int count_bytes, size_t min_size, std::vector<T> &v, F fn)
	{
		uint32_t n = 0;
		if (count_bytes == 1) {
			uint8_t c = 0;
			u8(NULL, c);
			n = c;
		} else if (count_bytes == 2) {
			uint16_t c = 0;
			u16(NULL, c);
			n = c;
		} else {
			u32(NULL, n);
		}
		// Bound the count by the bytes left, so that a corrupt count
		// cannot make us allocate far more than the frame holds
		if (failed || (uint64_t)n * min_size > remaining.size()) {
			failed = true;
			v.clear();
			return;
		}
		v.resize(n);
		for (T &e : v) {
			if (failed)
				break;
			fn(e);
		}
	}
	template <class T, class F> void fixed(const char*, T *v, size_t n, F fn)
	{
		for (size_t i = 0; i < n; i++)
			fn(v[i]);
	}

	// True when the payload was read without error and to its end
	bool finish() { return !failed && remaining.empty(); }

private:
	void take(void *v, size_t n)
	{
		if (failed || remaining.size() < n) {
			failed = true;
			memset(v, 0, n);
			return;
		}
		memcpy(v, remaining.data(), n);
		remaining = remaining.subspan(n);
	}
};

bool ValidUtf8(const char *s, size_t n);

// The fields of each message in wire order. The names are those of the JSON of
// the test vectors.
template <class S> void Serialize(S &s, Hello &m)
{
	s.str("client", m.client);
	s.u16("minVersion", m.min_version);
	s.u16("maxVersion", m.max_version);
}

template <class S> void Serialize(S &s, HelloReply &m)
{
	s.u16("version", m.version);
	s.str("dllVersion", m.dll_version);
	s.u32("pid", m.pid);
	s.str("exePath", m.exe_path);
	s.str("importerFolder", m.importer_folder);
	s.u8("renderApi", m.render_api);
	s.u64("capabilities", m.capabilities);
}

template <class S> void Serialize(S &s, Ping &m) { s.u64("nonce", m.nonce); }
template <class S> void Serialize(S &s, Pong &m) { s.u64("nonce", m.nonce); }

template <class S> void Serialize(S &s, Error &m)
{
	s.str("code", m.code);
	s.str("detail", m.detail);
}

template <class S> void Serialize(S &s, GetVars &m)
{
	s.list("names", 2, 2, m.names, [&](std::string &name) { s.str(NULL, name); });
}

template <class S> void Serialize(S &, GetToggleLocks &) {}

template <class S> void Serialize(S &s, ToggleLocks &m)
{
	s.list("directories", 2, 2, m.directories, [&](std::string &directory) { s.str(NULL, directory); });
}

template <class S> void Serialize(S &s, SetToggleLock &m)
{
	s.str("directory", m.directory);
	s.boolean("locked", m.locked);
}

template <class S> void Serialize(S &s, GetActiveMods &m)
{
	s.u32("windowFrames", m.window_frames);
}

template <class S> void Serialize(S &s, ActiveModsReply &m)
{
	s.u64("frame", m.frame);
	s.list("mods", 2, 14, m.mods, [&](ActiveMod &item) {
		s.object(NULL, [&] {
			s.str("iniPath", item.ini_path);
			s.u64("lastFrame", item.last_frame);
			s.u32("hitCount", item.hit_count);
		});
	});
	s.list("conflicts", 2, 19, m.conflicts, [&](ActiveConflict &c) {
		s.object(NULL, [&] {
			s.u8("kind", c.kind);
			s.u64("hash", c.hash);
			s.u64("lastFrame", c.last_frame);
			s.list("iniPaths", 2, 2, c.ini_paths, [&](std::string &path) { s.str(NULL, path); });
		});
	});
}

template <class S> void Serialize(S &s, GetKeyBindings &m)
{
	s.boolean("activeOnly", m.active_only);
	s.u32("windowFrames", m.window_frames);
}

template <class S> void SerializeBindings(S &s, KeyBindingsReply &m, MessageType type)
{
	s.u64("frame", m.frame);
	s.list("bindings", 2, 15, m.bindings, [&](KeyBinding &b) {
		s.object(NULL, [&] {
			if (type != MessageType::KeyBindingsReply) {
				s.u64("id", b.id);
				s.boolean("transitioning", b.transitioning);
			}
			if (type == MessageType::SweepBindingsReply)
				s.boolean("conditional", b.conditional);
			s.str("section", b.section);
			s.str("iniPath", b.ini_path);
			s.u8("kind", b.kind);
			s.boolean("active", b.active);
			s.boolean("conditionMet", b.condition_met);
			s.boolean("toggleLocked", b.toggle_locked);
			s.list("keys", 1, 2, b.keys, [&](std::string &key) { s.str(NULL, key); });
			s.list("backKeys", 1, 2, b.back_keys, [&](std::string &key) { s.str(NULL, key); });
			s.i32("currentIndex", b.current_index);
			s.list("vars", 1, 8, b.vars, [&](KeyBindingVar &v) {
				s.object(NULL, [&] {
					s.str("name", v.name);
					s.f32("currentValue", v.current_value);
					s.list("cycleValues", 2, 4, v.cycle_values, [&](float &val) { s.f32(NULL, val); });
				});
			});
		});
	});
}

template <class S> void Serialize(S &s, KeyBindingsReply &m) { SerializeBindings(s, m, MessageType::KeyBindingsReply); }
template <class S> void Serialize(S &s, TriggerBindingsReply &m) { SerializeBindings(s, m, MessageType::TriggerBindingsReply); }
template <class S> void Serialize(S &s, SweepBindingsReply &m) { SerializeBindings(s, m, MessageType::SweepBindingsReply); }

template <class S> void Serialize(S &s, TriggerBinding &m)
{
	s.u64("id", m.id);
	s.u64("operation", m.operation);
	s.u8("action", m.action);
	s.u32("holdMs", m.hold_ms);
	s.i32("expectedIndex", m.expected_index);
}

template <class S> void Serialize(S &s, BindingTriggered &m)
{
	s.u64("frame", m.frame);
	s.i32("before", m.before);
	s.i32("after", m.after);
	s.boolean("transitioning", m.transitioning);
}

template <class S> void Serialize(S &s, WatchVars &m)
{
	s.u8("mode", m.mode);
	s.list("names", 2, 2, m.names, [&](std::string &name) { s.str(NULL, name); });
}

template <class S> void Serialize(S &s, WatchVarsReply &m)
{
	s.u8("mode", m.mode);
	s.u32("watchedCount", m.watched_count);
}

template <class S> void Serialize(S &s, VarChanged &m)
{
	s.u64("frame", m.frame);
	s.u8("source", m.source);
	s.list("changes", 2, 15, m.changes, [&](VarChange &c) {
		s.object(NULL, [&] {
			s.str("name", c.name);
			s.f32("oldValue", c.old_value);
			s.f32("newValue", c.new_value);
			s.str("iniPath", c.ini_path);
			s.str("keySection", c.key_section);
			s.optional("cycleMax", c.has_cycle_max, [&] { s.f32("cycleMax", c.cycle_max); });
		});
	});
}

template <class S> void Serialize(S &s, ReloadConfig &m) { s.u8("flags", m.flags); }
template <class S> void Serialize(S &s, ReloadQueued &m) { s.u64("frame", m.frame); }
template <class S> void Serialize(S &, GetDiagnostics &) {}

template <class S> void Serialize(S &s, DiagnosticsReply &m)
{
	s.u64("reloadFrame", m.reload_frame);
	s.u32("loadDurationMs", m.load_duration_ms);
	s.u32("loadedInis", m.loaded_inis);
	s.list("diagnostics", 2, 11, m.diagnostics, [&](Diagnostic &d) {
		s.object(NULL, [&] {
			s.u8("level", d.level);
			s.str("iniPath", d.ini_path);
			s.u32("line", d.line);
			s.str("section", d.section);
			s.str("message", d.message);
		});
	});
}

template <class S> void SerializeHuntTargets(S &s, const char *name, std::vector<HuntTarget> &targets)
{
	s.list(name, 2, 9, targets, [&](HuntTarget &target) {
		s.object(NULL, [&] {
			s.u8("kind", target.kind);
			s.u64("value", target.value);
		});
	});
}

template <class S> void Serialize(S &s, Hunt &m)
{
	s.u8("action", m.action);
	s.u8("kind", m.kind);
	s.u8("mode", m.mode);
	s.u64("id", m.id);
	s.u64("target", m.target);
	s.u32("offset", m.offset);
	s.u16("limit", m.limit);
}

template <class S> void Serialize(S &s, HuntState &m)
{
	s.u64("frame", m.frame);
	s.boolean("enabled", m.enabled);
	s.boolean("busy", m.busy);
	s.u8("mode", m.mode);
	s.u16("supported", m.supported);
	s.u32("total", m.total);
	SerializeHuntTargets(s, "selected", m.selected);
	SerializeHuntTargets(s, "visited", m.visited);
	SerializeHuntTargets(s, "related", m.related);
	s.boolean("truncated", m.truncated);
}

template <class S> void Serialize(S &s, Analyse &m)
{
	s.u8("action", m.action);
	s.u64("id", m.id);
	s.u16("frames", m.frames);
	s.u32("options", m.options);
	s.u32("firstDraw", m.first_draw);
	s.u32("lastDraw", m.last_draw);
	s.u64("shader", m.shader);
	s.u16("maxResources", m.max_resources);
	s.u16("readbackMB", m.readback_mb);
}

template <class S> void Serialize(S &s, AnalysisState &m)
{
	s.u64("frame", m.frame);
	s.boolean("ready", m.ready);
	s.u8("phase", m.phase);
	s.u32("options", m.options);
	s.u16("requested", m.requested);
	s.u16("recorded", m.recorded);
	s.u32("draws", m.draws);
	s.u32("matched", m.matched);
	s.u32("resources", m.resources);
	s.u32("missing", m.missing);
	s.u64("reservedBytes", m.reserved_bytes);
	s.str("directory", m.directory);
	s.str("detail", m.detail);
}

template <class S> void Serialize(S &s, ShaderAnalysis &m)
{
	s.u8("action", m.action);
	s.u64("id", m.id);
}

template <class S> void Serialize(S &s, ShaderCancelRequest &m)
{
	s.u32("target", m.target);
}

template <class S> void Serialize(S &s, ShaderAnalysisState &m)
{
	s.boolean("active", m.active);
	s.u8("scan", m.scan);
	s.u64("generation", m.generation);
	s.u32("registered", m.registered);
	s.u32("ready", m.ready);
	s.u32("pending", m.pending);
	s.u32("unsupported", m.unsupported);
	s.u32("insufficient", m.insufficient);
	s.u32("ambiguous", m.ambiguous);
	s.u32("dropped", m.dropped);
	s.u32("missing", m.missing);
	s.u64("retained", m.retained);
}

template <class S> void Serialize(S &s, ShaderQuery &m)
{
	s.u64("upload", m.upload);
	s.u64("generation", m.generation);
	s.u64("reference", m.reference);
	s.u64("hash", m.hash);
	s.str("stage", m.stage);
	s.str("format", m.format);
	s.u8("mode", m.mode);
	s.boolean("near", m.near_matches);
	s.boolean("inspect", m.inspect);
	s.str("outputs", m.outputs);
	s.str("resources", m.resources);
	s.str("cbBytes", m.cb_bytes);
	s.u32("offset", m.offset);
	s.u16("limit", m.limit);
	s.list("scope", 2, 8, m.scope, [&](uint64_t &item) {
		s.u64(nullptr, item);
	});
}

template <class S> void Serialize(S &s, ShaderCompare &m)
{
	s.u64("upload", m.upload);
	s.u64("reference", m.reference);
	s.u64("candidate", m.candidate);
	s.str("slots", m.slots);
}

template <class S> void Serialize(S &s, ShaderRule &m)
{
	s.u64("upload", m.upload);
	s.u64("generation", m.generation);
	s.u8("mode", m.mode);
	s.boolean("validate", m.validate);
	s.u32("offset", m.offset);
	s.u16("limit", m.limit);
	s.list("include", 2, 8, m.include, [&](uint64_t &item) {
		s.u64(nullptr, item);
	});
	s.list("exclude", 2, 8, m.exclude, [&](uint64_t &item) {
		s.u64(nullptr, item);
	});
	s.list("review", 2, 8, m.review, [&](uint64_t &item) {
		s.u64(nullptr, item);
	});
	s.list("scope", 2, 8, m.scope, [&](uint64_t &item) {
		s.u64(nullptr, item);
	});
}

template <class S> void Serialize(S &s, ShaderPage &m)
{
	s.u64("generation", m.generation);
	s.u64("artifact", m.artifact);
	s.u32("size", m.size);
	s.u32("evaluated", m.evaluated);
	s.u32("total", m.total);
	s.u32("expected", m.expected);
	s.u32("inconclusive", m.inconclusive);
	s.boolean("incomplete", m.incomplete);
	s.str("stage", m.stage);
	s.boolean("tested", m.tested);
	s.str("outputs", m.outputs);
	s.str("resources", m.resources);
	s.u32("cbBytes", m.cb_bytes);
	s.u32("cbUsed", m.cb_used);
	s.list("rows", 2, 64, m.rows, [&](ShaderRow &item) {
		s.object(nullptr, [&] {
			s.u64("id", item.id);
			s.u64("hash", item.hash);
			s.str("stage", item.stage);
			s.str("format", item.format);
			s.str("entry", item.entry);
			s.str("status", item.status);
			s.u32("operations", item.operations);
			s.boolean("portable", item.portable);
			s.u32("textures", item.textures);
			s.u32("samplers", item.samplers);
			s.u32("constants", item.constants);
			s.boolean("resourcesKnown", item.resources_known);
			s.u32("structured", item.structured);
			s.u32("raw", item.raw);
			s.u32("storage", item.storage);
			s.str("outputs", item.outputs);
			s.boolean("strict", item.strict);
			s.boolean("family", item.family);
			s.str("decision", item.decision);
			s.u16("operationOverlap", item.operation_overlap);
			s.u16("tripleOverlap", item.triple_overlap);
		});
	});
	s.list("mappings", 2, 8, m.mappings, [&](ShaderSlot &item) {
		s.object(nullptr, [&] {
			s.u32("logical", item.logical);
			s.u32("physical", item.physical);
		});
	});
}

template <class S> void Serialize(S &s, ShaderArtifact &m)
{
	s.u64("id", m.id);
	s.u32("size", m.size);
	s.u32("offset", m.offset);
	s.list("data", 4, 1, m.data, [&](uint8_t &item) {
		s.u8(nullptr, item);
	});
}

template <class S> void Serialize(S &s, RenderDiagnostics &m)
{
	s.u8("action", m.action);
	s.u64("id", m.id);
	s.u8("mode", m.mode);
	s.u32("durationMS", m.duration_ms);
	s.u64("after", m.after);
	s.u16("limit", m.limit);
	s.boolean("queues", m.queues);
}

template <class S> void Serialize(S &s, RenderDiagnosticState &m)
{
	s.u8("mode", m.mode);
	s.boolean("recording", m.recording);
	s.u32("elapsedMS", m.elapsed_ms);
	s.u64("failures", m.failures);
	s.u64("dependencies", m.dependencies);
	s.u64("nextAfter", m.next_after);
	s.boolean("more", m.more);
	s.list("reasons", 2, 6, m.reasons, [&](RenderReason &r) {
		s.object(NULL, [&] {
			s.str("stage", r.stage);
			s.str("reason", r.reason);
			s.u16("count", r.count);
		});
	});
	s.list("events", 2, 56, m.events, [&](RenderEvent &e) {
		s.object(NULL, [&] {
			s.u64("sequence", e.sequence);
			s.u64("frame", e.frame);
			s.u32("elapsedMS", e.elapsed_ms);
			s.str("stage", e.stage);
			s.str("reason", e.reason);
			s.u32("list", e.list);
			s.u32("producer", e.producer);
			s.u32("consumer", e.consumer);
			s.u32("fence", e.fence);
			s.u64("required", e.required);
			s.u64("completed", e.completed);
			if (m.mode == DIAG_LOD) {
				s.u64("generation", e.lod.generation);
				s.u64("shader", e.lod.shader);
				s.u32("index", e.lod.index);
				s.u32("output", e.lod.output);
				s.u32("uv", e.lod.uv);
				s.u32("blend", e.lod.blend);
				s.u32("candidates", e.lod.candidates);
			}
		});
	});
}

template <class S> void Serialize(S &s, Profile &m)
{
	s.u8("action", m.action);
	s.u64("id", m.id);
	s.u16("frames", m.frames);
	s.u16("warmup", m.warmup);
	s.u32("durationMS", m.duration_ms);
	s.u8("flags", m.flags);
	s.u16("offset", m.offset);
	s.u16("limit", m.limit);
}

template <class S> void Serialize(S &s, ProfileFrame &m)
{
	s.u64("frame", m.frame);
	s.u64("intervalNS", m.interval_ns);
	s.u32("draws", m.draws);
	s.u16("mainCategory", m.main_category);
	s.u64("mainNS", m.main_ns);
}

template <class S> void Serialize(S &s, ProfileMetric &m)
{
	s.u8("kind", m.kind);
	s.u16("category", m.category);
	s.str("name", m.name);
	s.u64("calls", m.calls);
	s.u64("totalNS", m.total_ns);
	s.u64("bytes", m.bytes);
}

template <class S> void Serialize(S &s, ProfileState &m)
{
	s.u8("phase", m.phase);
	s.u8("flags", m.flags);
	s.u16("warmed", m.warmed);
	s.u16("recorded", m.recorded);
	s.u64("cpuNS", m.cpu_ns);
	s.boolean("cpuValid", m.cpu_valid);
	s.boolean("truncated", m.truncated);
	s.u32("incompleteGPU", m.incomplete_gpu);
	s.u16("offset", m.offset);
	s.list("samples", 2, 30, m.samples, [&](ProfileFrame &item) {
		s.object(NULL, [&] { Serialize(s, item); });
	});
	s.list("metrics", 2, 29, m.metrics, [&](ProfileMetric &item) {
		s.object(NULL, [&] { Serialize(s, item); });
	});
}

template <class S> void SerializeVars(S &s, std::vector<Var> &values)
{
	s.list("values", 2, 7, values, [&](Var &v) {
		s.object(NULL, [&] {
			s.str("name", v.name);
			s.boolean("exists", v.exists);
			s.f32("value", v.value);
		});
	});
}

template <class S> void Serialize(S &s, VarsReply &m) { SerializeVars(s, m.values); }

template <class S> void Serialize(S &s, SetVars &m)
{
	s.list("vars", 2, 6, m.vars, [&](Assign &v) {
		s.object(NULL, [&] {
			s.str("name", v.name);
			s.f32("value", v.value);
		});
	});
}

template <class S> void Serialize(S &s, BeginTrial &m)
{
	s.u64("id", m.id);
	s.u32("durationMs", m.duration_ms);
	Serialize(s, static_cast<SetVars&>(m));
}

template <class S> void Serialize(S &s, EndTrial &m) { s.u64("id", m.id); }

template <class S> void Serialize(S &s, TrialState &m)
{
	s.u64("id", m.id);
	s.u64("frame", m.frame);
	s.u8("status", m.status);
	s.list("preserved", 2, 2, m.preserved, [&](std::string &name) { s.str(NULL, name); });
}

template <class S> void Serialize(S &s, VarsApplied &m)
{
	s.u64("frame", m.frame);
	SerializeVars(s, m.values);
}

template <class S> void Serialize(S &s, Event &m)
{
	s.u16("kind", m.kind);
	s.u64("frame", m.frame);
}

template <class S> void Serialize(S &s, PickArm &m)
{
	s.u8("cursor", m.cursor);
	s.f32("x", m.x);
	s.f32("y", m.y);
}

template <class S> void Serialize(S &s, PickArmed &m) { s.u64("captureId", m.capture_id); }

template <class S> void Serialize(S &s, PickFailed &m)
{
	s.u64("captureId", m.capture_id);
	s.str("code", m.code);
	s.str("detail", m.detail);
}

template <class S> void SerializeBuffer(S &s, Buffer &b)
{
	s.u32("hash", b.hash);
	s.u32("origHash", b.orig_hash);
	s.boolean("hasRegion", b.has_region);
	s.u32("regionHash", b.region_hash);
	s.u32("offset", b.offset);
	s.u32("formatOrStride", b.format_or_stride);
}

template <class S> void SerializeSurface(S &s, Surface &t)
{
	s.u32("hash", t.hash);
	s.u32("width", t.width);
	s.u32("height", t.height);
	s.u32("format", t.format);
}

template <class S> void SerializeRecord(S &s, Record &r)
{
	s.u32("id", r.id);
	s.u8("origin", r.origin);
	s.check(r.origin == ORIGIN_GAME || r.origin == ORIGIN_COMMAND_LIST);
	s.u32("drawNumber", r.draw_number);
	s.u8("call", r.call);
	s.u32("count", r.count);
	s.u32("instances", r.instances);
	s.u32("start", r.start);
	s.i32("baseVertex", r.base_vertex);
	s.u32("startInstance", r.start_instance);
	s.u8("topology", r.topology);
	s.u8("depthFunc", r.depth_func);
	s.optional("ib", r.has_ib, [&] { s.object("ib", [&] { SerializeBuffer(s, r.ib); }); });
	s.list("vbs", 1, 22, r.vbs, [&](VertexBuffer &vb) {
		s.object(NULL, [&] {
			s.u8("slot", vb.slot);
			SerializeBuffer(s, vb.buffer);
		});
	});
	s.fixed("shaders", r.shaders, 5, [&](Shader &shader) {
		s.object(NULL, [&] {
			s.u64("hash", shader.hash);
			s.boolean("replaced", shader.replaced);
		});
	});
	s.list("srvs", 2, 23, r.srvs, [&](Texture &t) {
		s.object(NULL, [&] {
			s.u8("stage", t.stage);
			s.u8("slot", t.slot);
			s.u32("hash", t.hash);
			s.u32("origHash", t.orig_hash);
			s.u8("dimension", t.dimension);
			s.u32("width", t.width);
			s.u32("height", t.height);
			s.u32("format", t.format);
		});
	});
	s.list("rts", 1, 17, r.rts, [&](Target &t) {
		s.object(NULL, [&] {
			s.u8("slot", t.slot);
			SerializeSurface(s, t.surface);
		});
	});
	s.optional("ds", r.has_ds, [&] { s.object("ds", [&] { SerializeSurface(s, r.ds); }); });
	s.list("overrides", 2, 5, r.overrides, [&](Override &o) {
		s.object(NULL, [&] {
			s.u8("kind", o.kind);
			s.str("section", o.section);
			s.str("iniPath", o.ini_path);
		});
	});
	s.conditional("commandList", r.origin == ORIGIN_COMMAND_LIST, [&] {
		s.object("commandList", [&] {
			s.str("section", r.command_list.section);
			s.str("iniPath", r.command_list.ini_path);
			s.str("line", r.command_list.line);
		});
	});
}

template <class S> void Serialize(S &s, PickResult &m)
{
	s.u64("captureId", m.capture_id);
	s.u64("frame", m.frame);
	s.u8("trigger", m.trigger);
	s.u32("windowWidth", m.window_width);
	s.u32("windowHeight", m.window_height);
	s.f32("cursorX", m.cursor_x);
	s.f32("cursorY", m.cursor_y);
	s.u32("flags", m.flags);
	s.u32("hitTotal", m.hit_total);
	s.list("hits", 2, 13, m.hits, [&](Hit &h) {
		s.object(NULL, [&] {
			s.u32("record", h.record);
			s.u32("primitive", h.primitive);
			s.f32("depth", h.depth);
			s.u8("flags", h.flags);
		});
	});
	s.list("records", 2, 85, m.records, [&](Record &r) {
		s.object(NULL, [&] { SerializeRecord(s, r); });
	});
}

template <class S> void Serialize(S &s, OverlaySurface &m)
{
	s.u32("hwnd", m.hwnd);
	s.u32("width", m.width);
	s.u32("height", m.height);
	s.u32("dpi", m.dpi);
	s.u32("luidLow", m.luid_low);
	s.i32("luidHigh", m.luid_high);
}

template <class S> void Serialize(S &s, OverlaySetTexture &m)
{
	s.u8("kind", m.kind);
	s.u32("handle", m.handle);
	s.str("section", m.section);
	s.u32("width", m.width);
	s.u32("height", m.height);
}

template <class S> void Serialize(S&, OverlayTextureSet&) {}

template <class S> void Serialize(S &s, OverlayFrame &m) { s.u64("seq", m.seq); }

template <class S> void Serialize(S &s, OverlayCapture &m)
{
	s.boolean("capture", m.capture);
	s.u8("cursor", m.cursor);
}

template <class S> void Serialize(S&, OverlayCaptured&) {}

template <class S> void Serialize(S &s, OverlayInput &m)
{
	s.u8("kind", m.kind);
	s.i32("x", m.x);
	s.i32("y", m.y);
	s.u8("button", m.button);
	s.boolean("down", m.down);
	s.i16("delta", m.delta);
	s.u16("vk", m.vk);
	s.u16("scan", m.scan);
	s.u32("mods", m.mods);
	s.u32("rune", m.rune);
}

// A whole frame of a message. False if the message cannot be encoded or the
// frame would be over MAX_FRAME_SIZE.
template <class M> bool EncodeFrame(MessageType type, uint32_t request_id, M &message, std::vector<uint8_t> *frame)
{
	Writer w;
	w.buf.resize(HEADER_SIZE);
	Serialize(w, message);
	if (w.failed || w.buf.size() > MAX_FRAME_SIZE)
		return false;
	uint32_t length = (uint32_t)w.buf.size() - 4;
	uint16_t t = std::to_underlying(type), flags = 0;
	memcpy(&w.buf[0], &length, 4);
	memcpy(&w.buf[4], &t, 2);
	memcpy(&w.buf[6], &flags, 2);
	memcpy(&w.buf[8], &request_id, 4);
	frame->swap(w.buf);
	return true;
}

// Decodes a payload that has to be consumed exactly
template <class M> bool DecodePayload(const uint8_t *payload, size_t size, M *message)
{
	Reader r(payload, size);
	Serialize(r, *message);
	return r.finish();
}

struct FrameHeader {
	uint32_t payload_size;
	uint16_t type;
	uint32_t request_id;
};

// False for a length below 8, a frame over MAX_FRAME_SIZE or nonzero flags,
// which close the connection
bool ParseHeader(const uint8_t header[HEADER_SIZE], FrameHeader *out);

} // namespace DesktopProtocol
