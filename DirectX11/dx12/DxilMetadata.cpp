#include "DxilMetadata.h"
#include "../../ShaderFingerprint/Fnv.h"

#include <algorithm>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

// DXIL is LLVM 3.7 bitcode. This reads as much of the bitstream as it takes
// to read signature IDs from dx.entryPoints and buffer sizes and strides from
// dx.resources:
//
//   !dx.resources = !{ !{ SRVs, UAVs, CBuffers, Samplers } }
//   CBuffers = !{ !{ i32 id, T* undef, !"name", i32 space, i32 register,
//                    i32 count, i32 bytes, tags }, ... }
//
// An i32 in metadata refers to a constant of the module by its number among
// the module's values, so the global values and constants have to be counted
// as well. For patch inspection the module symbol table also supplies the
// names of the functions, including the DXIL intrinsics.
//
// The shader comes from the game: every read is bounds checked and anything
// unexpected makes the whole thing fail.

namespace {

const unsigned END_BLOCK = 0, ENTER_SUBBLOCK = 1, DEFINE_ABBREV = 2, UNABBREV_RECORD = 3;
const unsigned BLOCKINFO_BLOCK = 0, MODULE_BLOCK = 8, CONSTANTS_BLOCK = 11, VALUE_SYMTAB_BLOCK = 14, METADATA_BLOCK = 15;
const unsigned FUNCTION_BLOCK = 12, TYPE_BLOCK = 17;
const unsigned TYPE_COUNT = 1, TYPE_VOID = 2, TYPE_NAME = 19, TYPE_FUNCTION = 21;
const unsigned VST_CODE_ENTRY = 1;
const unsigned BLOCKINFO_SETBID = 1;
const unsigned MODULE_VERSION = 1, MODULE_GLOBALVAR = 7, MODULE_FUNCTION = 8, MODULE_ALIAS = 9;
const unsigned CST_SETTYPE = 1, CST_NULL = 2, CST_INTEGER = 4, CST_FLOAT = 6, CST_AGGREGATE = 7, CST_CAST = 11, CAST_BITCAST = 11;
const unsigned CST_GEP = 12, CST_INBOUNDS_GEP = 20;
const unsigned METADATA_STRING = 1, METADATA_VALUE = 2, METADATA_NODE = 3, METADATA_NAME = 4, METADATA_DISTINCT_NODE = 5,
	METADATA_KIND = 6, METADATA_NAMED_NODE = 10;
const UINT DXIL_RAW_BUFFER = 11, DXIL_STRUCTURED_BUFFER = 12, DXIL_ACCELERATION_STRUCTURE = 16;
const UINT DXIL_ELEMENT_TYPE_TAG = 0, DXIL_ELEMENT_STRIDE_TAG = 1;
const UINT DXIL_SEMANTIC_VERTEX_ID = 1, DXIL_SEMANTIC_TARGET = 16;
const UINT DXIL_CREATE_HANDLE = 57, DXIL_TRACE_RAY = 157, DXIL_ALLOCATE_RAY_QUERY = 178, DXIL_TRACE_RAY_INLINE = 179,
	DXIL_COMMITTED_CONTRIBUTION = 215, DXIL_ANNOTATE_HANDLE = 216, DXIL_CREATE_HANDLE_FROM_BINDING = 217;

const size_t MAX_RECORD = 1 << 20;
const unsigned MAX_DEPTH = 8;

enum Encoding { ENC_LITERAL, ENC_FIXED, ENC_VBR, ENC_ARRAY, ENC_CHAR6, ENC_BLOB };

struct AbbrevOp {
	Encoding encoding;
	UINT64 value;
};
typedef std::vector<AbbrevOp> Abbrev;

struct MetadataEntry {
	enum Kind { OTHER, STRING, VALUE, NODE } kind;
	std::string string;
	UINT64 value;
	std::vector<UINT64> operands;
};

// Follow the integer address expressions of a skin cache dispatch or vertex fetch.
// SSA IDs keep unrelated triples (for example morph deltas) separate.
struct SkinAccess {
	enum Operation { Thread, VertexID, ConstantRow, Word, Vertex, Pair, Triple, VertexTriple, SixFloats,
		Stride, Step, Blend, Packed, Shifted, Bone, Rows, LastChannel, Clamped, ChannelBase, Channel, Masked };
	struct Value {
		Operation op;
		UINT word = 0;
		UINT reg = 0;
		UINT offset = 0;
		UINT parameter_word = 0;
	};
	std::map<UINT64, Value> values;
	std::map<UINT64, std::pair<UINT, UINT>> handles;
	std::map<std::pair<UINT, UINT>, UINT> registers;
	std::map<std::pair<UINT, UINT>, UINT> reads, writes, extra_reads;
	std::map<std::pair<UINT, UINT>, UINT> pair_reads, pair_writes;
	std::map<UINT, UINT> palettes;
	std::set<UINT> blend_inputs;
	std::map<UINT, UINT> blends;
	std::set<UINT> counts;
	std::optional<UINT> vertex_id;
	struct Fetch {
		Value address;
		UINT mask = 0;
	};
	std::map<UINT, Fetch> vertex_reads;
	std::set<UINT> other_reads;
	UINT cb, threads;
	bool invalid = false;

	const Value *get(UINT64 id) const
	{
		auto it = values.find(id);
		return it == values.end() ? nullptr : &it->second;
	}

	void instruction(UINT64 result, std::span<const UINT64> ops, const std::optional<UINT> literal)
	{
		if (ops.size() < 3 || !ops[1] || ops[1] > result)
			return;
		const auto *a = get(result - ops[1]);
		if (ops[0] == 26 && ops.size() == 3 && a && ops[2] < 4) {
			if (a->op == ConstantRow)
				values[result] = {Word, a->word + UINT(ops[2]), a->reg};
			else if (a->op == Packed && !ops[2])
				values[result] = *a;
			return;
		}
		if (!ops[2] || ops[2] > result || ops.size() < 4)
			return;
		const auto *b = get(result - ops[2]);
		if (ops[0] == 28 && ops[3] == 36 && a && a->op == Thread && b && b->op == Word)
			counts.insert(b->word); // icmp ult
		if (ops[0] != 2)
			return;
		if (b && (b->op == Word || b->op == Stride) && a && (a->op == Thread || a->op == VertexID || a->op == Step))
			std::swap(a, b);
		if (!a)
			return;
		switch (ops[3]) {
		case 0: // add
			if (a->op == Clamped && b && b->op == ChannelBase)
				std::swap(a, b);
			if (vertex_id && a->op == Word && literal == UINT_MAX)
				values[result] = {LastChannel, a->word, a->reg};
			else if (a->op == ChannelBase && b && b->op == Clamped && b->word == a->parameter_word && b->reg == a->reg)
				values[result] = {Channel, a->word, a->reg, b->offset, a->parameter_word};
			else if (a->op == Word && b && (b->op == Thread || b->op == VertexID))
				values[result] = {Vertex, a->word, a->reg};
			else if (a->op == Word && b && b->op == Step)
				values[result] = {Blend, a->word, b->word};
			else if ((a->op == Pair || a->op == SixFloats) && !a->offset && literal && *literal < (a->op == Pair ? 2u : 6u))
				values[result] = {a->op, a->word, a->reg, *literal};
			else if ((a->op == Triple || a->op == VertexTriple || a->op == Rows || a->op == Blend) && !a->offset && literal && *literal < 4)
				values[result] = {a->op, a->word, a->reg, *literal};
			break;
		case 2: // mul
			if (a->op == Word && b && b->op == Vertex)
				std::swap(a, b);
			if (vertex_id && a->op == Vertex && b && b->op == Word && a->reg == b->reg)
				values[result] = {ChannelBase, a->word, a->reg, 0, b->word};
			else if (a->op == Vertex && literal == 2)
				values[result] = {Pair, a->word, a->reg};
			else if (a->op == VertexID && literal == 3)
				values[result] = {VertexTriple};
			else if (a->op == Vertex && literal == 3)
				values[result] = {Triple, a->word, a->reg};
			else if (a->op == Vertex && literal == 6)
				values[result] = {SixFloats, a->word};
			else if (a->op == Bone && literal == 3)
				values[result] = {Rows, a->word, a->reg};
			else if (a->op == Stride && b && b->op == Thread)
				values[result] = {Step, a->word};
			break;
		case 7: // shl
			if (a->op == Vertex && literal == 1)
				values[result] = {Pair, a->word, a->reg};
			break;
		case 8: // lshr
			if (a->op == Word && literal == 2)
				values[result] = {Stride, a->word};
			else if (a->op == Packed && (literal == 8 || literal == 16 || literal == 24))
				values[result] = {literal == 24 ? Bone : Shifted, a->word, a->reg};
			break;
		case 10: // and
			if (a->op == Word && b && b->op == Vertex)
				std::swap(a, b);
			if (vertex_id && a->op == Vertex && b && b->op == Word && a->reg == b->reg)
				values[result] = {Masked, a->word, a->reg, 0, b->word};
			else if ((a->op == Packed || a->op == Shifted) && literal == 255)
				values[result] = {Bone, a->word, a->reg};
			break;
		case 11: // The low bit of an even base is always zero.
			if ((a->op == Pair || a->op == SixFloats) && !a->offset && literal == 1)
				values[result] = {a->op, a->word, a->reg, 1};
			break;
		}
	}

	void access(UINT64 result, UINT64 handle, UINT64 index, bool store)
	{
		auto it = handles.find(handle);
		if (it == handles.end() || it->second.first != UINT(store))
			return;
		const auto *address = get(index);
		const UINT reg = it->second.second;
		if (vertex_id && !store) {
			if (!address || (address->op != VertexTriple && address->op != Pair && address->op != Channel && address->op != Masked)) {
				other_reads.insert(reg);
				return;
			}
			auto &fetch = vertex_reads.try_emplace(reg, Fetch{*address}).first->second;
			auto &base = fetch.address;
			if (base.op != address->op || base.word != address->word || base.reg != address->reg ||
					base.parameter_word != address->parameter_word)
				other_reads.insert(reg);
			fetch.mask |= 1u << address->offset;
			return;
		}
		if (!address)
			return;
		if (address->op == Pair)
			(store ? pair_writes : pair_reads)[{reg, address->word}] |= 1u << address->offset;
		else if (address->op == Triple)
			(store ? writes : reads)[{reg, address->word}] |= 1u << address->offset;
		else if (!store && address->op == SixFloats)
			extra_reads[{reg, address->word}] |= 1u << address->offset;
		else if (!store && address->op == Blend) {
			if (!blends.empty() && (!blends.contains(address->word) || blends.at(address->word) != address->reg))
				invalid = true;
			blends[address->word] = address->reg;
			values[result] = {Packed, address->word, reg};
		} else if (!store && address->op == Rows) {
			palettes[reg] |= 1u << address->offset;
			blend_inputs.insert(address->reg);
		}
	}

	std::shared_ptr<const DxilVertexFetch> fetch() const
	{
		DxilVertexFetch result;
		for (const auto &[reg, read] : vertex_reads) {
			if (other_reads.contains(reg))
				continue;
			auto &base = read.address;
			if (base.op == VertexTriple && read.mask == 7) {
				if (result.xyz)
					return {};
				result.xyz = reg;
			} else if (base.op == Pair && read.mask == 3) {
				if (result.pair)
					return {};
				result.pair = DxilVertexFetch::Pair{reg, base.reg, base.word};
			}
		}
		for (const auto &[reg, read] : vertex_reads) {
			auto &base = read.address;
			if (!result.pair || other_reads.contains(reg) || base.reg != result.pair->cb || base.word != result.pair->word)
				continue;
			if (base.op == Channel) {
				if (result.channels)
					return {};
				result.channels = DxilVertexFetch::Channels{reg, base.parameter_word, read.mask};
			} else if (base.op == Masked) {
				if (result.masked)
					return {};
				result.masked = DxilVertexFetch::Masked{reg, base.parameter_word};
			}
		}
		return result.xyz || result.pair ? std::make_shared<DxilVertexFetch>(result) : nullptr;
	}

	std::shared_ptr<const DxilSkinCache> layout() const
	{
		if (invalid || counts.size() != 1 || writes.size() != 1 || blends.size() != 1 ||
				blend_inputs.size() != 1 || palettes.size() != 1 || palettes.begin()->second != 7 ||
				writes.begin()->second != 7)
			return {};
		auto [output, first] = writes.begin()->first;
		auto [blend, stride] = *blends.begin();
		auto layout = std::make_shared<DxilSkinCache>(DxilSkinCache{cb, threads, UINT_MAX, first, *counts.begin(),
			blend, stride, *blend_inputs.begin(), palettes.begin()->first, output, {}});
		if (!extra_reads.empty()) {
			if (extra_reads.size() != 1 || extra_reads.begin()->second != 0x3f)
				return {};
			auto [reg, input] = extra_reads.begin()->first;
			layout->extra = DxilSkinCache::ExtraStream{reg, input};
		}
		for (const auto &[binding, lanes] : reads) {
			if (lanes != 7)
				continue;
			auto [reg, input] = binding;
			if (!layout->positions.empty() && layout->input_first != input)
				return {};
			layout->input_first = input;
			layout->positions.push_back(reg);
		}
		if (!pair_reads.empty() || !pair_writes.empty()) {
			if (pair_reads.size() != 1 || pair_writes.size() != 1)
				return {};
			auto [src, in_lanes] = *pair_reads.begin();
			auto [dst, out_lanes] = *pair_writes.begin();
			if (in_lanes != 3 || out_lanes != 3 || src.second != layout->input_first || dst.second != first)
				return {};
			layout->vectors = DxilSkinCache::VectorStreams{src.first, dst.first};
		}
		return layout->positions.empty() ? nullptr : layout;
	}
};

// Keep the whole descriptor range for dynamic indices. A selector identifies
// the input field, not its value when the shader runs.
struct PrimitiveAccess {
	using Selector = DxilRayLibrary::Selector;
	struct Range {
		UINT space, reg, count;
		bool structured = false;
		UINT64 descriptor_inputs = 0;
		std::optional<Selector> selector;
	};
	struct Element {
		UINT64 array;
		UINT index;
	};
	const std::map<UINT64, Range> &globals;
	const std::map<UINT64, Element> &elements;
	std::map<UINT64, Range> resources;
	std::map<UINT64, Selector> loads, words;
	std::map<UINT64, UINT64> sources;
	std::vector<DxilRayLibrary::Read> reads;
	bool overflow = false;

	void resource(UINT64 result, UINT64 from)
	{
		if (auto it = resources.find(from); it != resources.end())
			resources.emplace(result, it->second);
		else if (auto global = globals.find(from); global != globals.end())
			resources.emplace(result, global->second);
		else if (auto element = elements.find(from); element != elements.end()) {
			auto [array, index] = element->second;
			auto range = globals.find(array);
			if (range != globals.end() && index < range->second.count && index <= UINT_MAX - range->second.reg)
				resources.emplace(result, Range{range->second.space, range->second.reg + index, 1, range->second.structured});
		}
	}

	UINT64 input(UINT64 result, UINT64 delta) const
	{
		if (!delta || delta > result)
			return 0;
		auto it = sources.find(result - delta);
		return it == sources.end() ? 0 : it->second;
	}

	UINT64 inputs(UINT64 result, std::span<const UINT64> operands) const
	{
		UINT64 mask = 0;
		for (auto delta : operands)
			mask |= input(result, delta);
		return mask;
	}

	void instruction(UINT64 result, std::span<const UINT64> ops, std::optional<UINT> literal)
	{
		if (ops.size() < 3)
			return;
		if (ops[0] == 20 || ops[0] == 4 || ops[0] == 30 || ops[0] == 43) {
			// load and getelementptr, including the explicit source type form.
			size_t base = ops[0] == 43 ? 3 : 1;
			if (ops.size() > base && ops[base] <= result)
				resource(result, result - ops[base]);
			if (ops[0] != 20 && ops.size() == base + 3 && literal == 0 && ops.back() <= result) {
				auto binding = resources.find(result);
				if (binding != resources.end() && binding->second.count > 1) {
					binding->second.descriptor_inputs = input(result, ops.back());
					if (auto word = words.find(result - ops.back()); word != words.end())
						binding->second.selector = word->second;
				}
			}
			return;
		}
		if (ops[0] == 26 && ops.size() == 3 && ops[1] <= result && ops[2] < 4) {
			if (auto load = loads.find(result - ops[1]); load != loads.end() && load->second.offset <= UINT_MAX - 12) {
				auto field = load->second;
				field.offset += UINT(ops[2]) * 4;
				words.emplace(result, field);
			}
		} else if (ops[0] == 2 && ops.size() >= 4 && literal && ops[1] <= result) {
			auto word = words.find(result - ops[1]);
			if (word != words.end()) {
				auto field = word->second;
				if (ops[3] == 10) {
					field.mask &= *literal;
					words.emplace(result, field);
				} else if (ops[3] == 8 && *literal < 32 - field.shift) {
					field.shift += *literal;
					field.mask >>= *literal;
					words.emplace(result, field);
				}
			}
		}
		if (sources.empty() || overflow)
			return;
		UINT64 mask = 0;
		switch (ops[0]) {
		case 2: case 29: // binary and select (both values, not the condition)
			if (ops[1] <= result)
				mask = inputs(result, ops.subspan(1, 2));
			break;
		case 3: case 6: case 26: // cast, extractelement and extractvalue
			if (ops[0] != 26 || ops[2] < 4)
				mask = input(result, ops[1]);
			break;
		case 16: // PHI uses signed relative IDs. Ignore loop back edges.
			for (size_t i = 2; i + 1 < ops.size(); i += 2) {
				if (!(ops[i] & 1))
					mask |= input(result, ops[i] >> 1);
			}
			break;
		}
		if (mask)
			sources.emplace(result, mask);
	}

	void call(UINT64 result, UINT opcode, std::span<const UINT64> args, bool i32,
			std::optional<UINT> element, std::optional<UINT> offset)
	{
		if (opcode == 161 && args.size() == 1) {
			sources.emplace(result, 1);
			return;
		}
		if ((opcode == 160 || opcode == DXIL_ANNOTATE_HANDLE) && args.size() >= 2) {
			resource(result, result - args[1]);
			return;
		}
		if (i32 && element && (opcode == 59 || opcode == 68 || opcode == 139)) {
			auto binding = resources.find(result - args[1]);
			if (binding != resources.end() && binding->second.count == 1) {
				const auto &range = binding->second;
				if (opcode == 59 || (range.structured && offset))
					loads.emplace(result, Selector{opcode == 59, range.space, range.reg, *element, opcode == 59 ? 0u : *offset});
			}
		}
		if (sources.empty() || overflow)
			return;
		if ((opcode >= 6 && opcode <= 56) || opcode == 131) {
			if (auto mask = inputs(result, args.subspan(1)))
				sources.emplace(result, mask);
			return;
		}
		std::span<const UINT64> coordinates;
		if ((opcode == 68 || opcode == 139) && args.size() >= 4)
			coordinates = args.subspan(2, 2);
		else if (opcode >= 60 && opcode <= 65 && args.size() >= 7)
			coordinates = args.subspan(3, 4);
		else if (opcode == 66 && args.size() >= 6)
			coordinates = args.subspan(3, 3);
		else
			return;
		auto mask = inputs(result, coordinates);
		auto binding = resources.find(result - args[1]);
		if (binding == resources.end())
			return;
		const auto &range = binding->second;
		mask |= range.descriptor_inputs;
		if (!mask)
			return;
		DxilRayLibrary::Read read{opcode, range.space, range.reg, range.count, mask, range.descriptor_inputs, range.selector};
		size_t index = std::ranges::find(reads, read) - reads.begin();
		if (index == reads.size()) {
			if (index == 63) {
				overflow = true;
				return;
			}
			reads.push_back(read);
		}
		sources.emplace(result, 2ull << index);
	}
};

struct FingerprintOperations {
	std::vector<uint32_t> &instructions;
	const Dx12DxilResources &bindings;
	DxilTextureAccess &textures;
	DxilInstructionSink *sink;
	uint32_t texture_read = 0;
	struct Handle {
		UINT kind, space, reg;
	};
	std::unordered_map<UINT64, Handle> handles;
	struct Type {
		DxilNumber number = DxilNumber::Unknown;
		UINT64 element = UINT64_MAX;
		std::vector<UINT64> members;
	};
	std::vector<Type> types;
	std::vector<UINT64> value_types;
	UINT64 constant_type = UINT64_MAX;

	void set_type(UINT64 id, UINT64 type)
	{
		if (id >= value_types.size())
			value_types.resize(id + 1, UINT64_MAX);
		value_types[id] = type;
	}

	UINT64 operand_type(UINT64 result, UINT64 delta) const
	{
		return delta && delta <= result && result - delta < value_types.size() ?
			value_types[result - delta] : UINT64_MAX;
	}

	// SSA IDs are local to the bitcode. Only mix the expressions feeding resource reads.
	std::vector<uint64_t> sources;
	uint64_t access = 0;

	uint64_t source(UINT64 result, UINT64 delta) const
	{
		return delta && delta <= result && result - delta < sources.size() ? sources[result - delta] : 0;
	}

	void define(UINT64 id, UINT64 op, UINT64 a, UINT64 b = 0)
	{
		const UINT64 expression[] = {op, a, b};
		sources.resize(id + 1);
		sources[id] = fnv_64_buf(expression, sizeof(expression));
	}

	void read(UINT64 result)
	{
		access = fnv_64_buf(&sources[result], sizeof(uint64_t), access);
	}
};

struct RayCalls {
	FingerprintOperations *operations = nullptr;
	SkinAccess *skin = nullptr;
	struct Section {
		UINT64 pos, end;
		unsigned width;
	};
	Section types{}, body{};
	struct Library {
		std::vector<UINT64> definitions;
		std::map<UINT64, std::string> symbols;
		std::vector<Section> bodies;
		DxilRayLibrary output;
		bool mesh = false, primitive = false;
		std::map<UINT64, UINT64> bitcasts;
		std::map<UINT64, PrimitiveAccess::Element> elements;
		std::optional<PrimitiveAccess> access;
		UINT64 current = 0;
	};
	Library *library = nullptr;
	bool relative = false, unsupported = false;
	std::map<UINT64, UINT64> functions;
	std::set<UINT64> intrinsics;
	std::optional<UINT64> entry;
	std::map<UINT64, std::array<UINT64, 4>> aggregates;
	struct SceneRange {
		UINT id, space, base, count;
	};
	std::vector<SceneRange> scenes;
	struct Signature {
		UINT64 result, arguments;
	};
	UINT64 type_count = 0, void_type = UINT64_MAX, results = 0;
	std::map<UINT64, Signature> signatures;
	std::map<UINT64, DxilRayQuery::Binding> handles;
	std::map<UINT64, DxilRayQuery> queries;
};

struct Reader {
	std::span<const BYTE> data;
	UINT64 bits;
	UINT64 pos;
	bool failed;

	std::map<unsigned, std::vector<Abbrev>> block_info;

	// Whether a value of the module is an integer constant, and which
	std::vector<bool> value_known;
	std::vector<INT64> values;
	std::vector<MetadataEntry> metadata;
	std::map<std::string, std::vector<UINT64>> named;
	bool inspect_symbols, saw_function;
	bool trace_rays, inline_query, buffer_store;
	RayCalls *rays;
	std::set<UINT64> unnamed_functions;

	UINT64 fixed(unsigned width)
	{
		UINT64 value = 0;
		unsigned i;

		if (width > 64 || pos + width > bits) {
			failed = true;
			return 0;
		}
		for (i = 0; i < width; i++, pos++)
			value |= (UINT64)((data[pos >> 3] >> (pos & 7)) & 1) << i;
		return value;
	}

	UINT64 vbr(unsigned width)
	{
		UINT64 value = 0, piece, high = 1ull << (width - 1);
		unsigned shift = 0;

		do {
			piece = fixed(width);
			if (shift < 64)
				value |= (piece & (high - 1)) << shift;
			shift += width - 1;
		} while ((piece & high) && !failed && shift < 128);
		return value;
	}

	void align()
	{
		pos = (pos + 31) & ~31ull;
		if (pos > bits)
			failed = true;
	}

	bool define_abbrev(Abbrev *abbrev)
	{
		UINT64 count = vbr(5), i;
		AbbrevOp op;

		for (i = 0; i < count && !failed; i++) {
			if (fixed(1)) {
				op.encoding = ENC_LITERAL;
				op.value = vbr(8);
			} else {
				op.value = 0;
				switch (fixed(3)) {
				case 1: op.encoding = ENC_FIXED; op.value = vbr(5); break;
				case 2: op.encoding = ENC_VBR; op.value = vbr(5); break;
				case 3: op.encoding = ENC_ARRAY; break;
				case 4: op.encoding = ENC_CHAR6; break;
				case 5: op.encoding = ENC_BLOB; break;
				default: failed = true; break;
				}
				if (op.encoding == ENC_VBR && !op.value)
					failed = true;
			}
			abbrev->push_back(op);
		}
		return !failed;
	}

	UINT64 scalar(const AbbrevOp &op)
	{
		static const char char6[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";

		switch (op.encoding) {
		case ENC_LITERAL: return op.value;
		case ENC_FIXED: return fixed((unsigned)op.value);
		case ENC_VBR: return vbr((unsigned)op.value);
		case ENC_CHAR6: return (BYTE)char6[fixed(6)];
		default: failed = true; return 0;
		}
	}

	bool record(unsigned id, const std::vector<Abbrev> &abbrevs, std::vector<UINT64> *ops)
	{
		UINT64 count, i;
		size_t n;

		ops->clear();

		if (id == UNABBREV_RECORD) {
			ops->push_back(vbr(6));
			count = vbr(6);
			if (count > MAX_RECORD)
				failed = true;
			for (i = 0; i < count && !failed; i++)
				ops->push_back(vbr(6));
			return !failed;
		}

		if (id - 4 >= abbrevs.size()) {
			failed = true;
			return false;
		}
		const Abbrev &abbrev = abbrevs[id - 4];

		for (n = 0; n < abbrev.size() && !failed; n++) {
			switch (abbrev[n].encoding) {
			case ENC_ARRAY:
				// The encoding of the elements is the operand
				// after, which is the last one
				if (n + 2 != abbrev.size()) {
					failed = true;
					break;
				}
				count = vbr(6);
				if (count > MAX_RECORD)
					failed = true;
				for (i = 0; i < count && !failed; i++)
					ops->push_back(scalar(abbrev[n + 1]));
				n++;
				break;
			case ENC_BLOB:
				count = vbr(6);
				align();
				if (count > MAX_RECORD || pos + count * 8 > bits) {
					failed = true;
					break;
				}
				for (i = 0; i < count; i++)
					ops->push_back(data[(pos >> 3) + i]);
				pos += count * 8;
				align();
				break;
			default:
				ops->push_back(scalar(abbrev[n]));
				break;
			}
		}
		return !failed && !ops->empty();
	}

	void module_record(const std::vector<UINT64> &ops)
	{
		if (rays && ops[0] == MODULE_VERSION)
			rays->relative = ops.size() == 2 && ops[1] == 1;
		if (rays && ops[0] == MODULE_FUNCTION && ops.size() >= 4) {
			rays->functions.emplace(values.size(), ops[1]);
			if (!ops[3] && rays->library)
				rays->library->definitions.push_back(values.size());
			else if (!ops[3]) {
				if (rays->entry)
					rays->unsupported = true;
				rays->entry = ops[1];
			}
		}
		if (inspect_symbols && ops[0] == MODULE_FUNCTION) {
			saw_function = true;
			unnamed_functions.insert(values.size());
		}
		if (ops[0] == MODULE_GLOBALVAR || ops[0] == MODULE_FUNCTION || ops[0] == MODULE_ALIAS) {
			value_known.push_back(false);
			values.push_back(0);
		}
	}

	void symbol_record(const std::vector<UINT64> &ops)
	{
		if (ops[0] != VST_CODE_ENTRY || ops.size() < 3) {
			inspect_symbols = false;
			return;
		}
		// DXC writes [record code, module value ID, name bytes...].
		auto name = std::span(ops).subspan(2);
		if (rays && rays->operations && std::ranges::starts_with(name, std::string_view("dx.op.")))
			rays->intrinsics.insert(ops[1]);
		if (rays && rays->library) {
			if (rays->functions.contains(ops[1])) {
				auto &symbol = rays->library->symbols[ops[1]];
				for (auto byte : name) {
					if (byte > UINT8_MAX) {
						rays->unsupported = true;
						return;
					}
					symbol.push_back(static_cast<char>(byte));
				}
				if (std::ranges::starts_with(name, std::string_view("dx.op.traceRay.")))
					rays->intrinsics.insert(ops[1]);
				if (rays->library->mesh && symbol == "dx.op.primitiveIndex.i32")
					rays->library->primitive = true;
			}
			return;
		}
		if (trace_rays && std::ranges::equal(name, std::string_view("dx.op.rayQuery_TraceRayInline")))
			inline_query = true;
		if (trace_rays && std::ranges::equal(name, std::string_view("dx.op.bufferStore.f32")))
			buffer_store = true;
		if (rays && rays->skin && (std::ranges::equal(name, std::string_view("dx.op.threadId.i32")) ||
				std::ranges::equal(name, std::string_view("dx.op.loadInput.i32")) ||
				std::ranges::equal(name, std::string_view("dx.op.binary.i32")) ||
				std::ranges::equal(name, std::string_view("dx.op.cbufferLoadLegacy.i32")) ||
				std::ranges::equal(name, std::string_view("dx.op.bufferLoad.i32")) ||
				std::ranges::equal(name, std::string_view("dx.op.bufferLoad.f32")) ||
				std::ranges::equal(name, std::string_view("dx.op.bufferStore.f32"))))
			rays->intrinsics.insert(ops[1]);
		if (rays && (std::ranges::starts_with(name, std::string_view("dx.op.rayQuery_")) ||
				std::ranges::starts_with(name, std::string_view("dx.op.allocateRayQuery")) ||
				std::ranges::equal(name, std::string_view("dx.op.createHandle")) ||
				std::ranges::equal(name, std::string_view("dx.op.createHandleFromBinding")) ||
				std::ranges::equal(name, std::string_view("dx.op.annotateHandle"))))
			rays->intrinsics.insert(ops[1]);
		if (std::ranges::contains_subrange(name, std::string_view("dx.op.createHandleFromHeap"))
		    || std::ranges::contains_subrange(name, std::string_view("dx.op.createHandleForLib")))
			inspect_symbols = false;
		unnamed_functions.erase(ops[1]);
	}

	void constants_record(const std::vector<UINT64> &ops)
	{
		if (ops[0] == CST_SETTYPE) {
			if (rays && rays->operations)
				rays->operations->constant_type = ops.size() == 2 ? ops[1] : UINT64_MAX;
			return;
		}
		if (rays && rays->operations)
			rays->operations->set_type(values.size(), rays->operations->constant_type);
		if (rays && rays->operations && (ops[0] == CST_FLOAT || ops[0] == CST_INTEGER) && ops.size() == 2)
			rays->operations->define(values.size(), ops[0], ops[1]);
		if (rays && rays->operations && rays->operations->sink) {
			auto sink = rays->operations->sink;
			if (ops[0] == CST_NULL)
				sink->literal(values.size(), 0);
			else if (ops[0] == CST_FLOAT && ops.size() == 2 && ops[1] <= UINT_MAX)
				sink->literal(values.size(), UINT(ops[1]));
			else if (ops[0] == CST_INTEGER && ops.size() == 2 && (ops[1] >> 1) <= UINT_MAX)
				sink->literal(values.size(), (ops[1] & 1) ? 0u - UINT(ops[1] >> 1) : UINT(ops[1] >> 1));
		}
		if (rays && ops[0] == CST_AGGREGATE && ops.size() == 5)
			rays->aggregates[values.size()] = {ops[1], ops[2], ops[3], ops[4]};
		if (rays && rays->library && rays->library->mesh) {
			auto &lib = *rays->library;
			// SM 6.6 library metadata casts global handles to typed resource pointers.
			if (!lib.access && ops[0] == CST_CAST && ops.size() == 4 && ops[1] == CAST_BITCAST && ops[3] < values.size())
				lib.bitcasts.emplace(values.size(), ops[3]);
			// Constant GEP encodes type/value pairs, optionally preceded by the source type.
			if ((ops[0] == CST_GEP || ops[0] == CST_INBOUNDS_GEP) && (ops.size() == 7 || ops.size() == 8)) {
				auto base = ops[ops.size() - 5];
				auto index = constant(ops.back());
				if (base < values.size() && constant(ops[ops.size() - 3]) == 0 && index)
					lib.elements.emplace(values.size(), PrimitiveAccess::Element{base, *index});
			}
		}

		if (ops[0] == CST_INTEGER && ops.size() >= 2) {
			value_known.push_back(true);
			// The sign is in the lowest bit
			values.push_back((ops[1] & 1) ? -(INT64)(ops[1] >> 1) : (INT64)(ops[1] >> 1));
		} else if (ops[0] == CST_NULL) {
			// How a zero is written, of any type
			value_known.push_back(true);
			values.push_back(0);
		} else {
			value_known.push_back(false);
			values.push_back(ops[0] == CST_FLOAT && ops.size() == 2 ? ops[1] : 0);
		}
	}

	std::optional<UINT> constant(UINT64 id) const
	{
		if (id < values.size() && value_known[id])
			return UINT(values[id]);
		return {};
	}

	// LLVM numbers only instructions with a result. A miscount would bind
	// every subsequent relative operand to the wrong SSA value.
	bool instruction(std::span<const UINT64> ops)
	{
		auto &scan = *rays;
		const UINT64 result = values.size() + scan.results;
		UINT64 binop[5];
		if (auto *fp = scan.operations; fp && ops[0] != 34 && ops[0] != 33 && ops[0] != 35) {
			UINT64 type = ops.size() > 1 ? fp->operand_type(result, ops[1]) : UINT64_MAX;
			// LLVM BINOP encodes a type after a forward first operand. Its relative ID wraps at 32 bits.
			if (ops[0] == 2 && ops.size() >= 2 && ops[1] > result) {
				if (ops[1] > UINT32_MAX || ops.size() < 5 || ops.size() > 6 || ops[2] >= scan.type_count)
					return false;
				type = ops[2];
				binop[0] = ops[0];
				binop[1] = ops[1];
				std::copy(ops.begin() + 3, ops.end(), binop + 2);
				ops = {binop, ops.size() - 1};
			}
			// Both BINOP operands have the same type, including when one producer is untracked.
			if (ops[0] == 2 && type == UINT64_MAX && ops.size() >= 4)
				type = fp->operand_type(result, ops[2]);
			if (ops[0] == 20 || ops[0] == 6) {
				const bool forward = ops.size() > 2 && ops[1] > result;
				const auto source = forward ? ops[2] : type;
				const size_t first = forward ? 3 : 2;
				// A typed LOAD puts the result type before alignment and volatility.
				if (ops[0] == 20 && ops.size() == first + 3)
					fp->set_type(result, ops[first]);
				else if (source < fp->types.size())
					fp->set_type(result, fp->types[source].element);
			} else if (ops[0] == 16 && ops.size() > 1)
				fp->set_type(result, ops[1]);
			else if (ops[0] == 3 && ops.size() >= 4)
				fp->set_type(result, ops[ops.size() - 2]);
			else if (ops[0] == 2 || ops[0] == 29 || ops[0] == 5)
				fp->set_type(result, type);
			else if (ops[0] == 26 && ops.size() == 3 && type < fp->types.size()) {
				const auto &members = fp->types[type].members;
				if (ops[2] < members.size())
					fp->set_type(result, members[ops[2]]);
			}
			const auto number = type < fp->types.size() ? fp->types[type].number : DxilNumber::Unknown;
			if (fp->sink)
				fp->sink->instruction(result, ops, number);
			// LLVM EXTRACTVAL uses a relative aggregate ID followed by literal indices.
			if (ops[0] == 26 && ops.size() == 3 && ops[2] < 4) {
				if (auto producer = fp->source(result, ops[1])) {
					fp->define(result, 26, producer, ops[2]);
					fp->read(result);
				}
			}
			if (ops[0] == 2) {
				if (ops.size() < 4 || ops.size() > 5 || ops[3] > 255 || (ops.size() == 5 && ops[4] > 0xffff))
					return false;
				const auto flags = ops.size() == 5 ? UINT(ops[4]) : 0;
				const UINT base = number == DxilNumber::Floating ? 256 : number == DxilNumber::Integer ? 0x4000 : 0x4100;
				const UINT op = UINT(base + ops[3]) | (flags << 16);
				fp->instructions.push_back(op);
				fp->define(result, op, fp->source(result, ops[1]), fp->source(result, ops[2]));
			} else if ((ops[0] == 3 || ops[0] == 28) && ops.size() >= 4) {
				if (ops[0] == 28 && ops[1] > result && ops.size() < 5)
					return false;
				const UINT64 detail = ops[0] == 3 ? ops.back() : ops[ops[1] > result ? 4 : 3];
				if (detail > 0xffff)
					return false;
				fp->instructions.push_back(UINT(ops[0]) | (UINT(detail) << 16));
			} else
				fp->instructions.push_back(UINT(ops[0]));
		}
		if (scan.library && scan.library->access) {
			const size_t operand = ops[0] == 43 ? 4 : 2;
			scan.library->access->instruction(result, ops, ops.size() > operand && ops[operand] <= result ?
				constant(result - ops[operand]) : std::nullopt);
		}
		if (scan.skin && (ops[0] == 2 || ops[0] == 26 || ops[0] == 28))
			scan.skin->instruction(result, ops, ops.size() > 2 && ops[2] <= result ? constant(result - ops[2]) : std::nullopt);
		switch (ops[0]) {
		case 1: case 10: case 11: case 12: case 15: case 24: case 33: case 35: case 36: case 42: case 44: case 45:
			return true;
		case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 16:
		case 19: case 20: case 26: case 27: case 28: case 29: case 30: case 37: case 38: case 41: case 43: case 46:
			++scan.results;
			return true;
		case 34:
			break;
		default:
			return false;
		}
		if (ops.size() < 4)
			return false;
		const bool explicit_type = (ops[2] & (1 << 15)) != 0;
		const size_t target = explicit_type ? 4 : 3;
		if (target >= ops.size() || ops[target] > result)
			return false;
		auto fn = scan.functions.find(result - ops[target]);
		if (fn == scan.functions.end() || (explicit_type && ops[3] != fn->second))
			return false;
		auto sig = scan.signatures.find(fn->second);
		auto args = ops.subspan(target + 1);
		if (sig == scan.signatures.end() || args.size() != sig->second.arguments)
			return false;
		if (sig->second.result != scan.void_type)
			++scan.results;
		if (auto *fp = scan.operations) {
			if (!scan.intrinsics.contains(fn->first) || args.empty() || !args.front() || args.front() > result)
				return false;
			auto op = constant(result - args.front());
			if (!op || *op > 0xffff)
				return false;
			if (sig->second.result != scan.void_type)
				fp->set_type(result, sig->second.result);
			const UINT code = 512 + *op;
			fp->instructions.push_back(code);
			auto literal = [&](size_t i) {
				return args[i] <= result ? constant(result - args[i]).value_or(UINT_MAX) : UINT_MAX;
			};
			if (*op == DXIL_CREATE_HANDLE && args.size() == 5 && literal(4) == 0) {
				const auto kind = literal(1), index = literal(3);
				auto range = fp->textures.ranges.find({kind, literal(2)});
				if (range != fp->textures.ranges.end() && index >= range->second.first &&
						index - range->second.first < range->second.count)
					fp->handles.emplace(result, FingerprintOperations::Handle{kind, range->second.space, index});
			}
			if (*op == DXIL_CREATE_HANDLE_FROM_BINDING && args.size() == 4 && literal(3) == 0) {
				const auto index = literal(2);
				auto binding = res_bind(result - args[1]);
				if (binding && index != UINT_MAX && index >= binding->lower && index <= binding->upper)
					fp->handles.emplace(result, FingerprintOperations::Handle{binding->kind, binding->space, index});
			}
			if (*op == DXIL_ANNOTATE_HANDLE && args.size() == 3 && args[1] <= result) {
				if (auto it = fp->handles.find(result - args[1]); it != fp->handles.end())
					fp->handles.emplace(result, it->second);
			}
			UINT texture = UINT_MAX;
			if (((*op >= 60 && *op <= 66) || *op == 72 || *op == 73 || *op == 74) && args.size() > 1) {
				auto it = fp->handles.find(result - args[1]);
				if (it != fp->handles.end() && it->second.kind == 0 && !it->second.space &&
						it->second.reg < fp->textures.reads.size()) {
					texture = it->second.reg;
					if (*op != 72)
						fp->textures.reads[texture] += *op == 66 ? 65536 : 1;
				} else if (*op != 72 && (it == fp->handles.end() || it->second.kind != 1))
					fp->textures.access.reads_complete = false;
			}
			if (texture != UINT_MAX && *op != 72) {
				using Access = ShaderFingerprint::TextureAccess;
				auto &access = fp->textures.access;
				auto bits = [&](size_t i) -> std::optional<uint32_t> {
					if (i >= args.size() || !args[i] || args[i] > result)
						return {};
					auto id = result - args[i];
					if (id < values.size() && (value_known[id] || fp->source(result, args[i])))
						return UINT(values[id]);
					return {};
				};
				const auto dim = fp->bindings.srv_dimensions[texture];
				const bool gather = *op == 73 || *op == 74;
				if (gather)
					access.record(Access::Gather, bits(9));
				if (*op == 62)
					access.record(Access::Lod, bits(10));
				if (dim == D3D_SRV_DIMENSION_TEXTURE1DARRAY || dim == D3D_SRV_DIMENSION_TEXTURE2DARRAY ||
						dim == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY || dim == D3D_SRV_DIMENSION_TEXTURECUBEARRAY)
					access.record(Access::Slice, bits(dim == D3D_SRV_DIMENSION_TEXTURE1DARRAY ? 4 :
						dim == D3D_SRV_DIMENSION_TEXTURECUBEARRAY ? 6 : 5));
				const unsigned axes = dim == D3D_SRV_DIMENSION_TEXTURE3D ? 3 :
					dim == D3D_SRV_DIMENSION_TEXTURE1D || dim == D3D_SRV_DIMENSION_TEXTURE1DARRAY ? 1 :
					dim == D3D_SRV_DIMENSION_TEXTURE2D || dim == D3D_SRV_DIMENSION_TEXTURE2DARRAY ||
					dim == D3D_SRV_DIMENSION_TEXTURE2DMS || dim == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY ? 2 : 0;
				std::array<uint32_t, 3> offsets{};
				for (unsigned i = 0; i < axes; ++i) {
					auto value = bits((*op == 66 ? 6 : 7) + i);
					if (!value)
						access.record(Access::Offset, {});
					else
						offsets[i] = *value;
				}
				access.offset(fp->texture_read++, offsets);
			}
			if (fp->sink)
				fp->sink->intrinsic(result, *op, args, texture);
			if (*op == 4 && args.size() >= 4)
				fp->define(result, code, literal(1), (UINT64(literal(2)) << 32) | literal(3));
			else if ((*op == 58 || *op == 59) && args.size() >= 3) {
				fp->define(result, code, literal(2));
				fp->read(result);
			} else if (*op >= 60 && *op <= 66 && args.size() >= 5) {
				fp->define(result, code, fp->source(result, args[3]), fp->source(result, args[4]));
				fp->read(result);
			} else if (*op == 68 || *op == 139)
				fp->define(result, code, 0);
			return true;
		}
		if (!scan.intrinsics.contains(fn->first)) {
			if (scan.library && scan.library->access && sig->second.result != scan.void_type &&
					!args.empty() && std::ranges::all_of(args, [result](UINT64 delta) { return delta && delta <= result; })) {
				const auto symbol = scan.library->symbols.find(fn->first);
				if (symbol != scan.library->symbols.end() && symbol->second.starts_with("dx.op.")) {
					if (auto op = constant(result - args.front()))
						scan.library->access->call(result, *op, args, symbol->second.ends_with(".i32"),
							args.size() > 2 ? constant(result - args[2]) : std::nullopt,
							args.size() > 3 ? constant(result - args[3]) : std::nullopt);
				}
			}
			return true;
		}
		if (args.size() < 2 || std::ranges::any_of(args, [result](UINT64 delta) { return !delta || delta > result; }))
			return false;
		auto arg = [&](size_t i) { return result - args[i]; };
		auto opcode = constant(arg(0));
		if (!opcode)
			return false;
		if (scan.library) {
			auto &lib = *scan.library;
			auto name = lib.symbols.find(lib.current);
			if (*opcode != DXIL_TRACE_RAY || args.size() != 16 || name == lib.symbols.end() || lib.output.calls.size() >= 256)
				return false;
			lib.output.calls.push_back({name->second, constant(arg(2)), constant(arg(3)), constant(arg(4)),
				constant(arg(5)), constant(arg(6))});
			return true;
		}
		if (auto *skin = scan.skin) {
			if (*opcode == DXIL_CREATE_HANDLE && args.size() == 5 && constant(arg(4)) == 0) {
				auto kind = constant(arg(1)), range = constant(arg(2));
				if (kind && range) {
					auto slot = skin->registers.find({*kind, *range});
					if (slot != skin->registers.end() && constant(arg(3)) == slot->second)
						skin->handles[result] = {*kind, slot->second};
				}
			} else if (*opcode == 4 && args.size() == 5 && skin->vertex_id && constant(arg(1)) == skin->vertex_id &&
					constant(arg(2)) == 0 && constant(arg(3)) == 0) {
				skin->values[result] = {SkinAccess::VertexID};
			} else if (*opcode == 40 && args.size() == 3 && skin->vertex_id) { // UMin(channel, width - 1)
				auto channel = constant(arg(1));
				auto *last = skin->get(arg(2));
				if (channel && *channel < 32 && last && last->op == SkinAccess::LastChannel)
					skin->values[result] = {SkinAccess::Clamped, last->word, last->reg, *channel};
			} else if (*opcode == 93 && args.size() == 2 && constant(arg(1)) == 0) {
				skin->values[result] = {SkinAccess::Thread};
			} else if (*opcode == 59 && args.size() == 3) {
				auto handle = skin->handles.find(arg(1));
				auto row = constant(arg(2));
				if (handle != skin->handles.end() && handle->second.first == 2 && row && *row < 16 &&
						(skin->vertex_id || handle->second.second == skin->cb))
					skin->values[result] = {SkinAccess::ConstantRow, *row * 4, handle->second.second};
			} else if ((*opcode == 68 && args.size() == 4) || (*opcode == 69 && args.size() == 9)) {
				skin->access(result, arg(1), arg(2), *opcode == 69);
			}
			return true;
		}
		if (*opcode == DXIL_CREATE_HANDLE || *opcode == DXIL_CREATE_HANDLE_FROM_BINDING) {
			// SM 6.5 refers to a metadata range ID. SM 6.6 carries
			// {lower, upper, space, class} on createHandleFromBinding.
			const bool legacy = *opcode == DXIL_CREATE_HANDLE;
			if (args.size() != (legacy ? 5 : 4))
				return false;
			auto index = constant(arg(legacy ? 3 : 2));
			if (!index || constant(arg(args.size() - 1)) != 0)
				return true;
			for (const auto &range : scan.scenes) {
				if (*index < range.base || *index - range.base >= range.count)
					continue;
				if (legacy) {
					if (constant(arg(1)) != 0 || constant(arg(2)) != range.id)
						continue;
				} else {
					auto binding = res_bind(arg(1));
					if (!binding || binding->kind || binding->space != range.space || binding->lower != range.base ||
							binding->upper != range.base + range.count - 1)
						continue;
				}
				if (!scan.handles.emplace(result, DxilRayQuery::Binding{range.space, *index}).second)
					return false;
			}
			return true;
		}
		if (*opcode == DXIL_ANNOTATE_HANDLE) {
			if (auto handle = scan.handles.find(arg(1)); handle != scan.handles.end())
				scan.handles.emplace(result, handle->second);
			return true;
		}
		if (*opcode == DXIL_ALLOCATE_RAY_QUERY) {
			if (scan.queries.size() >= 16)
				return false;
			scan.queries[result].constant_flags = constant(arg(1));
			return true;
		}
		auto it = scan.queries.find(arg(1));
		if (it == scan.queries.end() || *opcode < DXIL_TRACE_RAY_INLINE || *opcode > DXIL_COMMITTED_CONTRIBUTION)
			return false;
		auto &query = it->second;
		if (*opcode == DXIL_TRACE_RAY_INLINE) {
			if (args.size() != 13 || !query.operations.empty())
				return false;
			if (auto handle = scan.handles.find(arg(2)); handle != scan.handles.end())
				query.scene = handle->second;
			query.flags = constant(arg(3));
			query.mask = constant(arg(4));
		} else if (query.operations.empty()) {
			return false;
		}
		if (!std::ranges::contains(query.operations, *opcode))
			query.operations.push_back(*opcode);
		return true;
	}

	struct ResBind {
		UINT lower, upper, space, kind;
	};

	std::optional<ResBind> res_bind(UINT64 id) const
	{
		// DXC emits a zeroinitializer for the singleton t0 in space 0.
		if (constant(id) == 0)
			return ResBind{};
		auto it = rays->aggregates.find(id);
		if (it == rays->aggregates.end())
			return {};
		auto &[a, b, c, d] = it->second;
		auto lower = constant(a), upper = constant(b), space = constant(c), kind = constant(d);
		if (!lower || !upper || !space || !kind)
			return {};
		return ResBind{*lower, *upper, *space, *kind};
	}

	bool read_section(unsigned id, RayCalls::Section section)
	{
		pos = section.pos;
		bits = section.end;
		return section.width && block(id, section.width, 2) && pos == bits;
	}

	bool read_entry()
	{
		auto &scan = *rays;
		if (scan.unsupported || !scan.relative || !scan.entry || !read_section(TYPE_BLOCK, scan.types))
			return {};
		auto sig = scan.signatures.find(*scan.entry);
		return sig != scan.signatures.end() && !sig->second.arguments && scan.void_type != UINT64_MAX &&
			read_section(FUNCTION_BLOCK, scan.body);
	}

	std::vector<DxilRayQuery> read_queries()
	{
		if (!read_entry())
			return {};
		std::vector<DxilRayQuery> result;
		for (auto &[_, query] : rays->queries) {
			if (query.operations.empty())
				return {};
			result.push_back(std::move(query));
		}
		return result;
	}

	std::string pending_name;

	void metadata_record(const std::vector<UINT64> &ops)
	{
		MetadataEntry entry;
		size_t i;

		switch (ops[0]) {
		case METADATA_NAME:
			pending_name.clear();
			for (i = 1; i < ops.size(); i++)
				pending_name.push_back((char)ops[i]);
			return;
		case METADATA_NAMED_NODE:
			named[pending_name].assign(ops.begin() + 1, ops.end());
			return;
		case METADATA_KIND:
			return;
		case METADATA_STRING:
			entry.kind = MetadataEntry::STRING;
			for (i = 1; i < ops.size(); i++)
				entry.string.push_back((char)ops[i]);
			break;
		case METADATA_VALUE:
			entry.kind = ops.size() >= 3 ? MetadataEntry::VALUE : MetadataEntry::OTHER;
			entry.value = ops.size() >= 3 ? ops[2] : 0;
			break;
		case METADATA_NODE:
		case METADATA_DISTINCT_NODE:
			entry.kind = MetadataEntry::NODE;
			entry.operands.assign(ops.begin() + 1, ops.end());
			break;
		default:
			// Debug information. It still has a number.
			entry.kind = MetadataEntry::OTHER;
			break;
		}
		metadata.push_back(entry);
	}

	// Reads the block whose header has just been read
	bool block(unsigned block_id, unsigned width, unsigned depth)
	{
		std::vector<Abbrev> abbrevs;
		std::vector<UINT64> ops;
		unsigned id, child, child_width, info_target = ~0u;
		UINT64 words;

		auto info = block_info.find(block_id);
		if (info != block_info.end())
			abbrevs = info->second;

		while (!failed) {
			if (pos >= bits)
				return depth == 0;

			id = (unsigned)fixed(width);
			switch (id) {
			case END_BLOCK:
				align();
				return !failed;
			case ENTER_SUBBLOCK:
				child = (unsigned)vbr(8);
				child_width = (unsigned)vbr(4);
				align();
				words = fixed(32);
				if (failed || !child_width || pos + words * 32 > bits) {
					failed = true;
					break;
				}
				if (rays && block_id == MODULE_BLOCK && (child == FUNCTION_BLOCK || child == TYPE_BLOCK)) {
					auto &section = child == TYPE_BLOCK ? rays->types :
						rays->library ? rays->library->bodies.emplace_back() : rays->body;
					if (section.width || child_width > 32)
						rays->unsupported = true;
					section = {pos, pos + words * 32, child_width};
				}
				if (depth < MAX_DEPTH && (child == BLOCKINFO_BLOCK
				    || (block_id == FUNCTION_BLOCK && child == CONSTANTS_BLOCK)
				    || (block_id == ~0u && child == MODULE_BLOCK)
				    || (block_id == MODULE_BLOCK && (child == CONSTANTS_BLOCK
				        || (child == METADATA_BLOCK && (!rays || (rays->library && rays->library->mesh)))
				        || ((inspect_symbols || trace_rays || rays) && child == VALUE_SYMTAB_BLOCK))))) {
					if (!block(child, child_width, depth + 1))
						failed = true;
				} else {
					pos += words * 32;
				}
				break;
			case DEFINE_ABBREV: {
				Abbrev abbrev;
				if (!define_abbrev(&abbrev))
					break;
				if (block_id == BLOCKINFO_BLOCK) {
					if (info_target == ~0u)
						failed = true;
					else
						block_info[info_target].push_back(abbrev);
				} else {
					abbrevs.push_back(abbrev);
				}
				break;
			}
			default:
				if (!record(id, abbrevs, &ops))
					break;
				switch (block_id) {
				case BLOCKINFO_BLOCK:
					if (ops[0] == BLOCKINFO_SETBID && ops.size() >= 2)
						info_target = (unsigned)ops[1];
					break;
				case MODULE_BLOCK: module_record(ops); break;
				case VALUE_SYMTAB_BLOCK: symbol_record(ops); break;
				case CONSTANTS_BLOCK: constants_record(ops); break;
				case TYPE_BLOCK:
					if (ops[0] == TYPE_COUNT || ops[0] == TYPE_NAME)
						break;
					if (auto *fp = rays->operations) {
						auto &type = fp->types.emplace_back();
						switch (ops[0]) {
						case 3: case 4: case 10: // float, double, half
							type.number = DxilNumber::Floating;
							break;
						case 7:
							type.number = DxilNumber::Integer;
							break;
						case 8: // Pointer
							if (ops.size() >= 2)
								type.element = ops[1];
							break;
						case 12: // Vector
							if (ops.size() == 3)
								type.element = ops[2];
							break;
						case 18: case 20: // Anonymous and named structs
							if (ops.size() > 2)
								type.members.assign(ops.begin() + 2, ops.end());
							break;
						}
					}
					if (ops[0] == TYPE_VOID)
						rays->void_type = rays->type_count;
					if (ops[0] == TYPE_FUNCTION && ops.size() >= 3 && !ops[1])
						rays->signatures.emplace(rays->type_count, RayCalls::Signature{ops[2], ops.size() - 3});
					++rays->type_count;
					break;
				case FUNCTION_BLOCK:
					if (!instruction(ops))
						return false;
					break;
				case METADATA_BLOCK: metadata_record(ops); break;
				}
				break;
			}
		}
		return false;
	}

	// operand is as in a node: one more than the number of the entry, 0
	// for null
	const MetadataEntry* node(UINT64 operand)
	{
		if (!operand || operand > metadata.size() || metadata[operand - 1].kind != MetadataEntry::NODE)
			return NULL;
		return &metadata[operand - 1];
	}

	bool integer(UINT64 operand, UINT *value)
	{
		const MetadataEntry *entry;

		if (!operand || operand > metadata.size())
			return false;
		entry = &metadata[operand - 1];
		if (entry->kind != MetadataEntry::VALUE || entry->value >= values.size() || !value_known[entry->value])
			return false;
		*value = (UINT)values[entry->value];
		return true;
	}

	UINT resource_property(const MetadataEntry *tags, UINT property)
	{
		if (tags)
			for (auto pair : tags->operands | std::views::chunk(2)) {
				UINT tag, value;
				if (pair.size() == 2 && integer(pair[0], &tag) && tag == property && integer(pair[1], &value))
					return value;
			}
		return 0;
	}

	const MetadataEntry *entry_point()
	{
		auto entries = named.find("dx.entryPoints");
		if (entries == named.end() || entries->second.size() != 1)
			return nullptr;
		return node(entries->second.front() + 1);
	}

	std::optional<bool> early_depth_stencil()
	{
		constexpr UINT shader_flags = 0, force_early_depth_stencil = 1u << 3;
		const auto *entry = entry_point();
		if (!entry || entry->operands.size() < 5)
			return {};
		if (!entry->operands[4])
			return false;
		const auto *properties = node(entry->operands[4]);
		if (!properties)
			return {};
		for (auto pair : properties->operands | std::views::chunk(2)) {
			UINT tag, flags;
			if (pair.size() != 2 || !integer(pair[0], &tag))
				return {};
			if (tag == shader_flags) {
				if (!integer(pair[1], &flags))
					return {};
				return (flags & force_early_depth_stencil) != 0;
			}
		}
		return false;
	}

	uint64_t execution(UINT kind)
	{
		// dx.entryPoints properties: GSState, DSState, HSState, NumThreads.
		constexpr UINT tags[] = {0, 0, 1, 3, 2, 4};
		constexpr size_t sizes[] = {0, 0, 5, 7, 2, 3};
		const auto *entry = entry_point();
		const auto *properties = entry && entry->operands.size() >= 5 ? node(entry->operands[4]) : nullptr;
		if (!properties || kind < 2 || kind >= std::size(tags))
			return 0;
		uint64_t hash = 0;
		for (auto pair : properties->operands | std::views::chunk(2)) {
			UINT tag;
			if (pair.size() != 2 || !integer(pair[0], &tag))
				return 0;
			if (tag != tags[kind])
				continue;
			const auto *state = node(pair[1]);
			if (hash || !state || state->operands.size() != sizes[kind])
				return 0;
			// HSState begins with the patch function reference and ends with a float tessellation limit.
			for (size_t i = kind == 3; i < state->operands.size(); ++i) {
				UINT value;
				auto id = state->operands[i];
				if (kind == 3 && i == 6) {
					if (!id || id > metadata.size() || metadata[id - 1].kind != MetadataEntry::VALUE ||
							metadata[id - 1].value >= values.size())
						return 0;
					value = UINT(values[metadata[id - 1].value]);
				} else if (!integer(id, &value))
					return 0;
				if (!value)
					return 0;
				hash = fnv_64_buf(&value, sizeof(value), hash);
			}
		}
		return hash;
	}

	UINT threads_x()
	{
		const auto *entry = entry_point();
		const auto *properties = entry && entry->operands.size() >= 5 ? node(entry->operands[4]) : nullptr;
		if (!properties)
			return 0;
		for (auto pair : properties->operands | std::views::chunk(2)) {
			UINT tag, x, y, z;
			if (pair.size() != 2 || !integer(pair[0], &tag) || tag != 4)
				continue;
			const auto *group = node(pair[1]);
			if (group && group->operands.size() == 3 && integer(group->operands[0], &x) && x <= 1024 &&
					integer(group->operands[1], &y) && y == 1 && integer(group->operands[2], &z) && z == 1)
				return x;
		}
		return 0;
	}

	// ISG1 and OSG1 list registers. DXIL instructions address a signature element
	// by ID and a row within it, so an array can occupy several registers.
	const MetadataEntry *signature()
	{
		const auto *entry = entry_point();
		if (!entry || entry->operands.size() < 3)
			return nullptr;
		return node(entry->operands[2]);
	}

	DxilInputRows input_rows(const MetadataEntry *inputs, std::map<UINT, DxilSignature::Element> *layout = nullptr)
	{
		DxilInputRows result{};
		if (!inputs)
			return result;
		for (auto operand : inputs->operands) {
			const auto *element = node(operand);
			UINT id, rows, start, column, interpolation;
			if (!element || element->operands.size() < 10 || !integer(element->operands[0], &id) ||
			    !integer(element->operands[5], &interpolation) || interpolation > UINT8_MAX ||
			    !integer(element->operands[6], &rows) || !integer(element->operands[8], &start) ||
			    !integer(element->operands[9], &column))
				return {};
			if (layout && start < result.size()) {
				UINT width;
				if (!rows || rows > result.size() - start || column >= 4 ||
					!integer(element->operands[7], &width) || !width || width > 4 - column ||
					!layout->emplace(id, DxilSignature::Element{BYTE(start), BYTE(rows), BYTE(column), BYTE(width), BYTE(interpolation)}).second) {
					layout->clear();
					return {};
				}
			}
			if (column || start >= result.size())
				continue;
			if (id >= UINT8_MAX || rows > result.size() - start)
				return {};
			for (UINT row = 0; row < rows; ++row)
				result[start + row] = {static_cast<BYTE>(id), static_cast<BYTE>(row), static_cast<BYTE>(interpolation)};
		}
		return result;
	}

	DxilTargetIds target_ids(const MetadataEntry *outputs)
	{
		if (!outputs)
			return {};
		DxilTargetIds result{};
		for (auto operand : outputs->operands) {
			const auto *element = node(operand);
			UINT kind, id, target;
			if (!element || element->operands.size() < 5 || !integer(element->operands[3], &kind))
				return {};
			if (kind != DXIL_SEMANTIC_TARGET)
				continue;
			const auto *indices = node(element->operands[4]);
			if (!indices || indices->operands.size() != 1 || !integer(indices->operands.front(), &target) ||
			    target >= result.size() || result[target] || !integer(element->operands[0], &id) ||
			    id > UINT8_MAX || std::ranges::contains(result, id))
				return {};
			result[target] = static_cast<BYTE>(id);
		}
		return result;
	}
};

static UINT32 load32(const BYTE *data)
{
	UINT32 value;

	memcpy(&value, data, sizeof(value));
	return value;
}

}

DxilRayQuery::Access DxilRayQuery::Classify() const
{
	// StateScalar is shared by status, geometry and primitive reads. The
	// first operand of each DXIL call distinguishes the actual operation.
	if (!std::ranges::contains(operations, DXIL_TRACE_RAY_INLINE) || !std::ranges::contains(operations, 180u))
		return Access::Unresolved;
	bool status = false, distance = false, attributes = false, other = false;
	for (UINT op : operations) {
		switch (op) {
		case DXIL_TRACE_RAY_INLINE: case 180:
			break;
		case 184:
			status = true;
			break;
		case 200:
			distance = true;
			break;
		case 188: case 189: case 192: case 194: case 207: case 208: case 209: case 210: case 211: case 212: case 215:
			attributes = true;
			break;
		case 181: case 182: case 183: case 185: case 186: case 187: case 190: case 191:
		case 193: case 199: case 201: case 202: case 203: case 204: case 205: case 206: case 214:
			return Access::CandidateHandling;
		default:
			other = true;
		}
	}
	if (attributes)
		return Access::HitAttributes;
	if (other)
		return Access::Unresolved;
	if (distance)
		return Access::Distance;
	return status ? Access::Status : Access::Unresolved;
}

static bool read_module(std::span<const BYTE> data, Reader &reader)
{
	UINT64 offset, length;

	// Program header: version, size in words, "DXIL", version of DXIL,
	// then offset and size of the bitcode, the offset counting from "DXIL"
	if (data.size() < 24 || memcmp(data.data() + 8, "DXIL", 4))
		return false;
	offset = (UINT64)load32(data.data() + 16) + 8;
	length = load32(data.data() + 20);
	if (offset > data.size() || length > data.size() - offset || length < 4)
		return false;

	reader.data = data.subspan(static_cast<size_t>(offset), static_cast<size_t>(length));
	reader.bits = length * 8;
	if (reader.fixed(32) != 0xdec04342)
		return false;
	return reader.block(~0u, 2, 0);
}

bool Dx12ReadDxilOperations(std::span<const BYTE> program, std::vector<uint32_t> &operations, uint64_t &access,
	const Dx12DxilResources &bindings, DxilTextureAccess &textures, DxilInstructionSink *sink)
{
	RayCalls calls;
	FingerprintOperations fingerprint{operations, bindings, textures, sink};
	calls.operations = &fingerprint;
	Reader reader = {};
	reader.rays = &calls;
	// A hull shader has both the control point and the patch constant function.
	std::optional<RayCalls::Library> hull;
	if (program.size() >= 4 && load32(program.data()) >> 16 == 3)
		calls.library = &hull.emplace();
	if (!read_module(program, reader))
		return false;
	if (!calls.library) {
		if (!reader.read_entry())
			return false;
	} else {
		if (calls.unsupported || !calls.relative || hull->bodies.size() != 2 || hull->definitions.size() != 2 ||
				!reader.read_section(TYPE_BLOCK, calls.types))
			return false;
		const size_t globals = reader.values.size();
		const auto sources = fingerprint.sources;
		for (size_t i = 0; i < hull->bodies.size(); ++i) {
			auto sig = calls.signatures.find(calls.functions.at(hull->definitions[i]));
			if (sig == calls.signatures.end() || sig->second.arguments || sig->second.result != calls.void_type)
				return false;
			reader.values.resize(globals);
			reader.value_known.resize(globals);
			calls.results = 0;
			fingerprint.sources = sources;
			fingerprint.value_types.resize(globals, UINT64_MAX);
			fingerprint.handles.clear();
			if (!reader.read_section(FUNCTION_BLOCK, hull->bodies[i]))
				return false;
		}
	}
	access = fingerprint.access;
	return true;
}

std::optional<DxilRayLibrary> Dx12ReadRayLibrary(std::span<const BYTE> program, bool mesh)
{
	RayCalls::Library library;
	library.mesh = mesh;
	RayCalls scan;
	scan.library = &library;
	Reader reader = {};
	reader.rays = &scan;
	if (!read_module(program, reader) || scan.unsupported || !scan.relative ||
			library.definitions.size() != library.bodies.size() || !reader.read_section(TYPE_BLOCK, scan.types))
		return {};
	// Missing data-flow edges do not prove that a hit shader ignores primitive IDs.
	library.output.standard_hit_indexing = !scan.functions.empty() &&
		library.symbols.size() == scan.functions.size() &&
		std::ranges::none_of(library.symbols, [](const auto &entry) {
			const auto &name = entry.second;
			return name.starts_with("dx.op.rayQuery_") || name.starts_with("dx.op.hitObject");
		});
	library.output.uses_geometry_index = std::ranges::any_of(library.symbols, [](const auto &entry) {
		return entry.second.starts_with("dx.op.geometryIndex");
	});
	library.output.independent_of_primitive_index = library.output.standard_hit_indexing &&
		std::ranges::none_of(library.symbols, [](const auto &entry) {
			return entry.second.starts_with("dx.op.primitiveIndex");
		});
	if (scan.intrinsics.empty() && !library.primitive)
		return std::move(library.output);
	std::map<UINT64, PrimitiveAccess::Range> bindings;
	if (library.primitive) {
		auto named = reader.named.find("dx.resources");
		auto *resources = named != reader.named.end() && named->second.size() == 1 ? reader.node(named->second[0] + 1) : nullptr;
		for (UINT table : {0u, 2u}) {
			auto *list = resources && resources->operands.size() > table ? reader.node(resources->operands[table]) : nullptr;
			if (!list)
				continue;
			for (auto operand : list->operands) {
				auto *binding = reader.node(operand);
				if (!binding || binding->operands.size() < 6)
					continue;
				auto &fields = binding->operands;
				PrimitiveAccess::Range range;
				if (!fields[1] || fields[1] > reader.metadata.size() || !reader.integer(fields[3], &range.space) ||
						!reader.integer(fields[4], &range.reg) || !reader.integer(fields[5], &range.count) || !range.count)
					continue;
				const auto &value = reader.metadata[fields[1] - 1];
				if (value.kind == MetadataEntry::VALUE && value.value < reader.values.size()) {
					auto cast = library.bitcasts.find(value.value);
					UINT kind;
					range.structured = !table && fields.size() > 6 && reader.integer(fields[6], &kind) && kind == DXIL_STRUCTURED_BUFFER;
					bindings.emplace(cast == library.bitcasts.end() ? value.value : cast->second, range);
				}
			}
		}
	}
	const auto globals = reader.values.size();
	for (size_t i = 0; i < library.bodies.size(); ++i) {
		library.current = library.definitions[i];
		const auto type = scan.signatures.find(scan.functions.at(library.current));
		if (type == scan.signatures.end() || scan.void_type == UINT64_MAX)
			return {};
		// SSA numbering restarts with the module values, formal arguments
		// and function-local constants for each definition in the library.
		reader.values.resize(globals);
		reader.value_known.resize(globals);
		reader.values.resize(globals + type->second.arguments);
		reader.value_known.resize(reader.values.size(), false);
		scan.results = 0;
		if (!bindings.empty()) {
			library.elements.erase(library.elements.lower_bound(globals), library.elements.end());
			library.access.emplace(bindings, library.elements);
		}
		if (!reader.read_section(FUNCTION_BLOCK, library.bodies[i]))
			return {};
		if (library.access && !library.access->overflow && !library.access->reads.empty()) {
			if (auto symbol = library.symbols.find(library.current); symbol != library.symbols.end())
				library.output.primitive_reads.emplace(symbol->second, std::move(library.access->reads));
		}
	}
	return std::move(library.output);
}

bool Dx12ReadDxilResources(std::span<const BYTE> data, Dx12DxilResources *result, bool *no_heap_handles, bool trace_rays,
	DxilInputRows *output_rows, DxilStageInfo *stage, DxilSignature *layout, DxilTextureAccess *textures)
{
	Dx12DxilResources found;
	const MetadataEntry *resources, *list, *buffer;
	Dx12DxilCBuffer cbuffer;
	Reader reader = {};
	reader.inspect_symbols = no_heap_handles != nullptr;
	reader.trace_rays = trace_rays;
	if (!read_module(data, reader))
		return false;
	if (stage && !(stage->execution = reader.execution(load32(data.data()) >> 16)))
		return false;
	if (no_heap_handles)
		*no_heap_handles = reader.inspect_symbols && reader.saw_function && reader.unnamed_functions.empty();
	std::vector<RayCalls::SceneRange> scenes;
	std::optional<UINT> vertex_id;

	if ((load32(data.data()) >> 16) == 0) {
		if (auto early = reader.early_depth_stencil())
			found.early_depth_stencil = *early;
		else
			found.complete = false;
	}
	if (const auto *signature = reader.signature(); signature && signature->operands.size() >= 2) {
		const auto *inputs = reader.node(signature->operands[0]);
		found.input_rows = reader.input_rows(inputs, layout ? &layout->inputs : nullptr);
		if (trace_rays && inputs && (load32(data.data()) >> 16) == 1) {
			for (auto operand : inputs->operands) {
				const auto *element = reader.node(operand);
				UINT semantic, id;
				if (element && element->operands.size() >= 4 && reader.integer(element->operands[3], &semantic) &&
						semantic == DXIL_SEMANTIC_VERTEX_ID && reader.integer(element->operands[0], &id))
					vertex_id = id;
			}
		}
		found.target_ids = reader.target_ids(reader.node(signature->operands[1]));
		if (output_rows || layout) {
			auto rows = reader.input_rows(reader.node(signature->operands[1]), layout ? &layout->outputs : nullptr);
			if (output_rows)
				*output_rows = rows;
		}
	}
	auto named = reader.named.find("dx.resources");
	if (named == reader.named.end()) {
		// A shader without any resources
		if (reader.inline_query)
			found.queries = std::make_shared<std::vector<DxilRayQuery>>();
		*result = std::move(found);
		return true;
	}
	// A named node lists entries by their number
	if (named->second.empty() || !(resources = reader.node(named->second[0] + 1)) || resources->operands.size() < 3)
		return false;

	list = reader.node(resources->operands[2]);
	if (list) {
		for (UINT64 operand : list->operands) {
			buffer = reader.node(operand);
			if (!buffer || buffer->operands.size() < 7
			    || !reader.integer(buffer->operands[3], &cbuffer.space)
			    || !reader.integer(buffer->operands[4], &cbuffer.reg)
			    || !reader.integer(buffer->operands[5], &cbuffer.count)
			    || !reader.integer(buffer->operands[6], &cbuffer.bytes))
				return false;
			found.cbuffers.push_back(cbuffer);
		}
	}

	if (resources->operands.size() > 3 && (list = reader.node(resources->operands[3]))) {
		for (UINT64 operand : list->operands) {
			const auto *sampler = reader.node(operand);
			UINT space, first, count, kind;
			if (sampler && sampler->operands.size() >= 7 &&
			    reader.integer(sampler->operands[3], &space) && !space &&
			    reader.integer(sampler->operands[4], &first) &&
			    reader.integer(sampler->operands[5], &count) &&
			    reader.integer(sampler->operands[6], &kind)) {
				found.samplers.declare(first, count, kind);
				if (first >= found.samplers.slots.size() || !count || count > found.samplers.slots.size() - first || kind > 2)
					found.complete = false;
			} else
				found.complete = false;
		}
	}

	for (UINT i = 0; i < 2; i++) {
		list = reader.node(resources->operands[i]);
		if (!list)
			continue;
		// The resource kind is at operand 6. The tag list follows two SRV
		// fields or four UAV fields.
		const size_t tag_list = i ? 10 : 8;
		for (UINT64 operand : list->operands) {
			buffer = reader.node(operand);
			UINT kind;
			Dx12DxilStructuredBuffer binding = {};
			if (!buffer || buffer->operands.size() < 7 ||
			    !reader.integer(buffer->operands[3], &binding.space) ||
			    !reader.integer(buffer->operands[4], &binding.reg) ||
			    !reader.integer(buffer->operands[5], &binding.count) ||
			    !reader.integer(buffer->operands[6], &kind)) {
				found.complete = false;
				continue;
			}
			if (textures) {
				UINT id;
				if (!reader.integer(buffer->operands[0], &id) ||
					!textures->ranges.emplace(std::pair{i, id}, DxilTextureAccess::Range{binding.space, binding.reg, binding.count}).second)
					textures->access.reads_complete = false;
			}
			const MetadataEntry *tags = buffer->operands.size() > tag_list ? reader.node(buffer->operands[tag_list]) : nullptr;
			if (!i && kind == DXIL_RAW_BUFFER && binding.count == 1) {
				found.raw_srvs.push_back({binding.space, binding.reg});
				continue;
			}
			if (kind != DXIL_STRUCTURED_BUFFER) {
				if (reader.inline_query && !i && kind == DXIL_ACCELERATION_STRUCTURE && binding.count && binding.count != UINT_MAX &&
						binding.reg <= UINT_MAX - (binding.count - 1)) {
					UINT id;
					if (reader.integer(buffer->operands[0], &id))
						scenes.push_back({id, binding.space, binding.reg, binding.count});
				}
				// DXIL ResourceKind orders the array forms after the non-array textures.
				static constexpr BYTE dimensions[] = { 0, D3D12_SRV_DIMENSION_TEXTURE1D, D3D12_SRV_DIMENSION_TEXTURE2D,
					D3D12_SRV_DIMENSION_TEXTURE2DMS, D3D12_SRV_DIMENSION_TEXTURE3D, D3D12_SRV_DIMENSION_TEXTURECUBE,
					D3D12_SRV_DIMENSION_TEXTURE1DARRAY, D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
					D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY, D3D12_SRV_DIMENSION_TEXTURECUBEARRAY, D3D12_SRV_DIMENSION_BUFFER };
				if (i && stage && binding.count == 1 && (kind == DXIL_RAW_BUFFER || (kind && kind < ARRAYSIZE(dimensions)))) {
					UINT coherent, counter, ordered;
					if (buffer->operands.size() < 10 || !reader.integer(buffer->operands[7], &coherent) ||
						!reader.integer(buffer->operands[8], &counter) || counter || !reader.integer(buffer->operands[9], &ordered))
						return false;
					const bool raw = kind == DXIL_RAW_BUFFER;
					stage->uavs.push_back({binding.space, binding.reg, raw ? UINT(D3D12_SRV_DIMENSION_BUFFER) : UINT(dimensions[kind]),
						raw ? 0 : reader.resource_property(tags, DXIL_ELEMENT_TYPE_TAG), coherent != 0, ordered != 0});
					if (!raw && !stage->uavs.back().component)
						found.complete = false;
				} else if (!i && !binding.space && kind < ARRAYSIZE(dimensions)) {
					if (!kind || !binding.count || binding.reg >= found.srv_dimensions.size() ||
							binding.count > found.srv_dimensions.size() - binding.reg)
						found.complete = false;
					const auto component = reader.resource_property(tags, DXIL_ELEMENT_TYPE_TAG);
					UINT samples = 0;
					if ((dimensions[kind] == D3D12_SRV_DIMENSION_TEXTURE2DMS || dimensions[kind] == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) &&
							(buffer->operands.size() <= 7 || !reader.integer(buffer->operands[7], &samples) || samples > UINT8_MAX))
						found.complete = false;
					for (UINT slot = binding.reg; slot < found.srv_dimensions.size() && slot - binding.reg < binding.count; ++slot) {
						found.srv_dimensions[slot] = dimensions[kind];
						found.srv_component_types[slot] = component <= UINT8_MAX ? BYTE(component) : 0;
						found.srv_sample_counts[slot] = BYTE(samples);
					}
				} else
					found.complete = false;
				continue;
			}
			binding.stride = reader.resource_property(tags, DXIL_ELEMENT_STRIDE_TAG);
			if (!binding.stride) {
				found.complete = false;
				continue;
			}
			binding.uav = i != 0;
			if (binding.uav) {
				UINT coherent, counter, ordered;
				if (buffer->operands.size() < 10 || !reader.integer(buffer->operands[7], &coherent) || !reader.integer(buffer->operands[8], &counter) ||
						!reader.integer(buffer->operands[9], &ordered))
					found.complete = false;
				else {
					binding.globally_coherent = coherent != 0;
					binding.has_counter = counter != 0;
					binding.rasterizer_ordered = ordered != 0;
				}
			}
			found.structured.push_back(binding);
		}
	}
	const UINT threads = reader.buffer_store && !reader.inline_query && found.cbuffers.size() == 1 &&
		!found.cbuffers.front().space && found.cbuffers.front().count == 1 &&
		found.cbuffers.front().bytes <= 256 ? reader.threads_x() : 0;
	if (reader.inline_query || threads || vertex_id) {
		RayCalls calls;
		calls.scenes = std::move(scenes);
		SkinAccess skin{};
		if (!reader.inline_query && (threads || vertex_id)) {
			skin.vertex_id = vertex_id;
			skin.threads = threads;
			if (threads)
				skin.cb = found.cbuffers.front().reg;
			for (UINT kind = 0; kind < 3; ++kind) {
				const auto *bindings = reader.node(resources->operands[kind]);
				if (!bindings)
					continue;
				for (auto operand : bindings->operands) {
					const auto *binding = reader.node(operand);
					UINT id, space, reg, count, type;
					if (binding && binding->operands.size() >= 7 && reader.integer(binding->operands[0], &id) &&
							reader.integer(binding->operands[3], &space) && !space && reader.integer(binding->operands[4], &reg) &&
							reader.integer(binding->operands[5], &count) && count == 1 &&
							(kind == 2 || (reader.integer(binding->operands[6], &type) && type == 10)))
						skin.registers.emplace(std::pair{kind, id}, reg);
				}
			}
			calls.skin = &skin;
		}
		Reader code = {};
		code.data = reader.data;
		code.bits = reader.bits;
		code.pos = 32;
		code.rays = &calls;
		bool valid = code.block(~0u, 2, 0);
		if (reader.inline_query) {
			auto queries = std::make_shared<std::vector<DxilRayQuery>>();
			if (valid)
				*queries = code.read_queries();
			found.queries = std::move(queries);
		} else if (valid && code.read_entry()) {
			if (vertex_id)
				found.vertex_fetch = skin.fetch();
			else
				found.skin_cache = skin.layout();
		}
	}
	*result = std::move(found);
	return true;
}
