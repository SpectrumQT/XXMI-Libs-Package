# Shader fingerprint selection

## Version 1 selection and limits

Version 1 uses `sfp1-` for individual tokens, `sff1-` for Family tokens
and version 1 for `.sfc` records. An unsupported token version invalidates
the whole selector, including mixed lists and rules with a hash.
The stage limits are 5–4096 operations for VS and PS, 3–4096 for HS, DS
and GS and 3–8192 for CS. A record has a 4 MiB limit. The individual
token parser accepts at most 71,613 characters and a Family has at most
64 references.

### Required texture access data

Regenerate all tokens and captures with the matching DLL and tool. Bit 25
of header word 0 is mandatory. The header has seven 32-bit words. Word 6
uses bits 0–3 for nonzero Gather, slice, explicit LOD and offset keys, bits
8–11 for unknown fields in the same order and bit 16 for incomplete
texture read counts. Each present key occupies two words after the optional
access and common keys, before the semantic summary. Unknown fields cannot
also have a key. The `.sfc` record requires `features.textures`.

The offset key hashes each nonzero offset with the zero-based index of
its texture read. An omitted offset and an explicit zero both advance
the index without contributing a key. DXIL cube and cube-array samples
ignore unused offset arguments.

The matcher sorts texture roles by shape, packed reads and output mask.
For a recognized 1D parameter texture, the comparison uses the distinct
index count. Binding selection retains the physical load count. The role
comparison runs before common or semantic acceptance and costs O(T) for T
textures, with no per-comparison allocation. Measurements below predate
this layout unless otherwise noted.

The semantic summary includes a sixth 64-bit key, for native Family
color scaling, immediately before the distinct load count.
Bit 23 covers traced 2D loads across formats. Bit 24 adds a
32-bit input dependency mask and eight 64-bit color expression keys
after the distinct load count. Each mask bit identifies one output lane
that depends on an input. Zero color keys indicate absent outputs.
Binding rows retain physical slots. Matching sorts resource properties
independently of those slots. A known output dependency can separate
texture roles even when the exact arithmetic cannot be reconstructed.

### Texture access regression and cost

The 260-shader regression suite includes ten inputs outside the timing
run. They cover DXBC minimum precision, moving an offset between two
samples in all three formats, and DXIL 2D offsets alongside cube and
cube-array samples. Both Strict and Family check each pair in both directions.

The 250-shader timing corpus retains all 207 earlier inputs. The 43 additional
inputs cover mixed DXIL SRV and UAV reads, static buffer rows, texture
operands, read distributions and output masks. The 2,302-operation DXBC
pixel shader varies only the final constant buffer row. The two output
mask sets are `{3, 12}` and `{5, 10}`. The same UV feeds both textures.

The tables compare `c60180ee` with the required texture access layout.
Both x64 builds used MSVC `/O2 /MT` and the same shader binaries. Nine
runs per build alternated order. The first table uses the 199 filenames
that both versions of `features.exe --measure` timed. Each sample averages
100 extractions and summaries. Values are medians per filename, then
medians across filenames in each format.

| Format | Inputs | Before (µs) | After (µs) | Token characters before / after | Record bytes before / after |
| --- | ---: | ---: | ---: | ---: | ---: |
| DXBC | 66 | 3.87 | 3.41 | 301 / 309 | 917 / 981 |
| DXIL | 73 | 43.29 | 38.56 | 469 / 477 | 910 / 974 |
| SPIR-V | 60 | 7.94 | 7.23 | 321 / 329 | 781.5 / 845.5 |

Each selection sample averages 50,000 calls to `Rules::match` on a
prepared target. Each Strict rule has one identical reference, so every
rule matches. The table gives median nanoseconds per call, before / after.

| Target | 1 rule | 16 rules | 64 rules |
| --- | ---: | ---: | ---: |
| `split.dxbc` | 96.5 / 85 | 734 / 734.5 | 2,564.5 / 2,798.5 |
| `layers.dxil` | 117 / 110 | 1,054 / 1,014 | 3,812 / 3,860 |
| `split.spirv` | 101 / 95 | 941 / 923 | 3,518 / 3,730.5 |

For these three targets the combined size of `Features`, `Fingerprint`
and the allocated fingerprint vector capacities increased by 200 bytes
per target. This estimate excludes allocator overhead and dynamic feature
storage. Timings vary across runs. These synthetic workloads do not
measure game frame time or the frequency of incorrect matches in games.

### Controlled comparison

Compile the 12 entries in `CASES` from `fingerprint_cases.py`, plus `quad`,
`cut`, `plain`, `split`, `layers`, `filtered`, `other-light`, `other-mask`,
`cut-color`, `cut-uv`, `quad-default`, `plain-variant` and `shifted` from
`fingerprint.hlsl`. Use FXC SM5, DXC SM6 and DXC SPIR-V at O3. Compare
each same-stage ordered pair with one reference per rule. Both the
baseline (`f68f1dbd`) and v1 summarized all 75 binaries. For each build, indexed
selection agreed with direct comparison on all 7,650 decisions across
Strict and Family.

| Pair group | Pairs per mode | Baseline Strict | v1 Strict | Baseline Family | v1 Family |
| --- | ---: | ---: | ---: | ---: | ---: |
| Same binary | 75 | 75 | 75 | 75 | 75 |
| Same configuration across formats | 150 | 144 | 150 | 144 | 150 |
| Different configurations within a format | 1,200 | 22 | 6 | 50 | 24 |
| Different configurations across formats | 2,400 | 72 | 12 | 120 | 12 |

Counts are selections. Different configurations can intentionally match.
The baseline missed six cross-format pairs in each mode, all for `effectPS`.
Version 1 traces the threshold and interpolation in all three formats.
The 12 cross-format selections between different configurations in v1
all move the UI texture register. Native
Family also accepts all directed day, night and update pairs. Across
formats the changing color output requires at least two examples that
demonstrate the variation, with three or more unchanged full outputs.

A focused negative set pairs day with changed lighting, music with a
different mask component, cut with changed UV and changed color, plain
with its swizzle variant and quad with a different default. In each
mode, the baseline accepted 5 of 18 native and 12 of 36 cross-format negatives.
Version 1 accepted none. The nine positive controls (day, music, quad,
cut, plain, split, layers, load and prop) retained all 27 self matches
and 54 directed cross-format matches. These fixtures informed the design.
They do not estimate accuracy across game updates.

Additional cases cover SPIR-V atlas addresses and scalar uniform loads,
two samples of the same texture with different offsets, a DXIL lookup
table and conditional discard before writing split texture channels.
The native tint cases change a positive RGB factor from 0.5 to 0.75.
The single-output UI cases must still reject that change in Strict and
across formats. The multi-output cases keep the same input dependencies.
FXC repacks one scalar write into a vector multiply. A native Family rule
may accept that packing change with complete matching scale-independent
expressions, at least three unchanged color outputs and identical counts
of unmodified ADD, MUL and MAD, with only MOV and RET otherwise.

A separate local x64 Release timing check used the same 153 binaries
in both builds. For each file take the median of the reported 100-run
in-memory extraction and summary averages, then the median across files.
The measurements exclude compilation, device creation, I/O and rendering.

| Format | Binaries | Baseline microseconds | v1 microseconds |
| --- | ---: | ---: | ---: |
| DXBC | 50 | 2.10 | 2.54 |
| DXIL | 54 | 27.64 | 29.25 |
| SPIR-V | 49 | 4.25 | 5.05 |

### Family experiments

The 75 O3 to O1 same-configuration checks all matched in Family in the
baseline and final runs. Optimizer settings can produce identical bytes.
With an intermediate extractor, sorting DXIL access keys retained
50 selections among the 1,200 different native pairs. Ignoring the access
key raised this to 56, admitting different texture contributions and
mask components. Dropping the constant read count as well gave the same
56. Removing SSA load, extraction and interface operations before scoring
lost legitimate day variants in DXIL and SPIR-V and left one O1 pair
below the minimum length. Keep ordered reads, the constant read check
and overlap thresholds of 750 and 625 per thousand. The final 24 native
Family selections reflect output and access evidence changes.

### DXIL size experiment

These limit trials used an earlier extractor before the additional
Family key. Their serialized sizes refer to that build.
The previously observed 4,374- and 5,108-operation shaders were unavailable.
Use a synthetic precise multiply-add chain with one changed multiplier at
iteration 120. The default limit accepts 4,096 operations and refuses
4,098. A trial limit of 6,144 separated the untextured pairs at 4,376,
5,110 and 6,144 operations and refused 6,146. Analysis and summary of
one member averaged 873 microseconds at 4,096 and 1,173 at 6,144 in a
local 15-iteration Release run. The token grew from 32,917 to 49,301
characters and the JSON record from 16,878 to 25,070 bytes. Both round
tripped. Operation and triple storage grows by 24 KiB per maximum-size
reference, excluding allocator overhead. The graph still stops at
32,768 nodes.

When the same chain multiplied a sample from one texture without a
constant buffer, the trial accepted both changed multipliers in Strict
at 4,385 and 5,119 operations. Neither had a complete output expression
key for this profile. Keep the 4,096 limit for graphics stages. The
higher limit had measurable costs and admitted incorrect selections.

## Historical development results

Run `check_features.bat` on the [reference cases](README.md#shader-fingerprint-reference-cases),
then run `python measure_features.py bin/features.exe <case-directory>` here.
The executable uses the DLL's static library. The Python script compares candidate
filters on identical feature vectors. It compares each reference against
each evaluation row of the same format. The four positives include one
metadata-only copy and three compilations of one source update. The 53
negatives include other stages. Replaying the same split with one reference
per Family in the standalone tool produced four matches, 28 same-stage
rejections and 25 pairs excluded by stage. These counts describe this
synthetic set only.

| Cumulative filter | True positives | False positives | False negatives |
| --- | ---: | ---: | ---: |
| Output shape, resource kinds and dimensions, sample and discard counts | 4 | 9 | 0 |
| Operation counts | 4 | 3 | 0 |
| Ordered triples | 4 | 1 | 0 |
| Active interface channels | 4 | 0 | 0 |

Using 128 or 256 SimHash bits in place of the triple multiset and accepting
up to one quarter of the bits differing gave 4 true and 2 false positives
each before channel checks. The direct comparison retains multiplicity.
The active mask distinguishes a declared but unused instance ID from one
read by the shader. These measurements predate resource access checks.
Equal operation neighborhoods can hide different constants or operand choices.

| Format | Median analysis and summary per binary, microseconds | Token characters |
| --- | ---: | ---: |
| DXBC | 0.8 | 101–157 |
| DXIL | 24.8 | 229–541 |
| SPIR-V | 2.0 | 173–309 |

Local x64 Release, 100 warm in-memory iterations per binary, including
feature extraction and sorting. Times exclude I/O, compilation and graphics
device creation. These measurements do not predict load time in a game.

## ZZMI D3D12 capture replay

Four captures contained 305 distinct records and 6,186 draws with both
VS and PS references, including mod draws. The replay used 17 original
DXIL binaries to refresh selected records and retained the captured
features for the rest. Each refreshed record had the original operation
stream and input and output signatures.

| Check | Before | After |
| --- | ---: | ---: |
| Eligible vertex shaders | 109/114 | 114/114 |
| Eligible pixel shaders | 161/167 | 161/167 |
| Draws with two eligible stages | 4,677 | 5,305 |
| Draws per capture selected by a shared VS, then constrained by a PS | 27 | 2 |

The five recovered vertex shaders each read a raw SRV. Four excluded
pixel shaders had only two operations each. The other two exceeded
the 4,096-operation limit with 4,374 and 5,108 operations.

Five selected pixel shader pairs previously matched in Family mode, including two
Strict matches. Re-extraction separated all five pairs in both directions.
The paired rule retained both intended draws in each capture. These
results measure selection on a single game build. They do not estimate
precision or recall across updates.

### Cross-format and slot mapping checks

A later replay covered 3,714 records from 13 ZZMI D3D12 captures. Of 307
distinct hashes, 277 supported selection. All 3,315 eligible records accepted
their earlier tokens in Strict mode. Comparing old and regenerated references
on the same runtime preserved all 78,938 same-stage, same-format decisions
across Strict and Family.

For each distinct eligible shader, rotate constant buffer slots by three
modulo 14 and SRVs by five modulo 128. The replay resolved 790 slots
(667 constant buffers and 123 views) on 258 shaders to the expected
positions. It declined 496 ambiguous slots. These older records contain
declarations without per-texture read counts.

Re-extracting locally cached compiled shaders supplied the read profiles.
Among 502 eligible DXBC and 265 eligible DXIL binaries, 1,129 texture
bindings had tracked reads. Rotating SRVs by seven mapped 634 DXBC and
292 DXIL bindings to their expected slots. Of these, 88 and 2 respectively
needed read profiles to distinguish identical shapes. Both rotations
simulate binding changes. The captures contain no observed game update.

Separately, compile installed standalone mod HLSL with FXC SM5, DXC SM6
and DXC SPIR-V using the same stage and entry point. Count both directions
for each available pair of eligible binaries. The previous portable path
selected none of these same-source pairs.

| Format pair | VS matches / comparisons | PS matches / comparisons |
| --- | ---: | ---: |
| DXBC and DXIL | 28 / 48 | 4 / 48 |
| DXBC and SPIR-V | 0 / 48 | 6 / 48 |
| DXIL and SPIR-V | 0 / 48 | 4 / 54 |

Of 7,212 comparisons between different source files, 44 selected a VS.
In all 44 the two files compiled to identical bytes in the target format.
This sample does not establish a general false-positive rate. Repeated
loads in SPIR-V can prevent a VS match even when the source is identical.
The separate transform and direct-load fixtures exercise all six directed
format pairs per stage.

### Semantic comparison

The shared expression graph is built during shader analysis. The DXBC
reader tracks register components, write masks and swizzles. The DXIL
and SPIR-V readers resolve SSA values and supported phi nodes. The graph
normalizes vector lanes, commutative add and multiply, multiply-add and
selected constant expressions. Temporary IDs and physical texture slots
do not enter the cross-format expression keys. The graph stops at 32,768
entries including the unknown value. Only compact summaries survive
analysis.

- Constant 1D loads require one known source and mip zero. The semantic
  VS profile compares the distinct indices, switch labels, default
  values, constant output lanes and directly loaded output components.
  It retains the original read counts for binding checks.
- The cutout PS profile requires one sample, known input and sample
  comparisons, all discard conditions and tracked output values.
  It supports a two-value merge and includes the comparisons and
  sample coordinate expressions. It does not prove general control-flow
  equivalence.
- Straight-line shaders without resources need an input, arithmetic
  and a complete single output. For textures, a reverse traversal
  collects the output channels that depend on each read. The mapper
  uses these masks only to separate otherwise identical reference
  profiles and declines unresolved or ambiguous mappings.
- Native format selection still takes priority. Differences in known
  coordinate sets, switch outputs, cutout expressions or resource-free
  output expressions reject a candidate before operation overlap.
  Unsupported evidence cannot create a new semantic match.

Recompiling the same installed ZZMI mod sources with FXC SM5, DXC SM6
and DXC SPIR-V gave the following Strict results. Each pair is counted
in both directions. The baseline uses the earlier keys on the same
binaries. The selector index returned every accepted comparison.

| Format pair | Earlier matches | With semantic evidence | Comparisons |
| --- | ---: | ---: | ---: |
| DXBC and DXIL | 32 | 36 | 96 |
| DXBC and SPIR-V | 6 | 18 | 96 |
| DXIL and SPIR-V | 4 | 16 | 102 |
| Total | 42 | 70 | 294 |

The 28 additional same-source matches comprise 16 VS and 12 PS
comparisons. The earlier 42 matches were retained. Among 7,212
different-source comparisons the number selected rose from 44 to 72.
In every selection, compiling the reference source to the target format
produced the exact target bytes. These duplicates cannot distinguish
source intent. The corpus informed the feature design and provides no
independent estimate of false positives or resilience across game updates.

Replaying all 3,714 older capture records produced byte-identical tool
output, including 3,315 eligible tokens. This checks compatibility.
The new evidence comes from reanalyzing binaries and cannot be recovered
from older feature records alone.

For a rendering check, compile a resource-free color shader and a variant
with exchanged input components. Use a reference from each other format
with `handling = skip`. All six directions selected the original and
retained the variant. DX11 and DX12 checked 256 pixels per draw. Vulkan
compared picture checksums with the original and an exact-hash skip.

The following local Release x64 measurements use the original reference,
training and evaluation fixtures. Each run times 100 in-memory analyses
and summaries per binary. The table gives the median of four per-format
medians per build, alternating build order.

| Format | Earlier analysis (µs) | Semantic analysis (µs) |
| --- | ---: | ---: |
| DXBC | 0.84 | 2.35 |
| DXIL | 32.51 | 37.06 |
| SPIR-V | 2.39 | 4.99 |

These figures include extraction, expression tracing and summary
construction. They exclude compilation, I/O, draw dispatch and GPU work.

### Additional offline checks

The expanded corpus used standalone HLSL from ZZMI, APMI, EFMI, GIMI,
SRMI and WWMI. Deduplicate by source contents across profiles, starting
with ZZMI. Exclude disabled directories, includes and files larger than
500,000 bytes. Compile `main` with the corresponding `VERTEX_SHADER` or
`PIXEL_SHADER` define. Use FXC SM5, DXC SM6 and DXC SPIR-V at O3.
The SPIR-V build uses DX layout, a texture shift of 16 and a sampler
shift of 160 in set zero. Of 114 source and stage combinations attempted,
103 compiled in all three formats. 291 individual binaries supported
selection. The local source files and binaries are not part of the tests.

| Same-source directed comparisons | P1 Strict | P2 Strict |
| --- | ---: | ---: |
| ZZMI | 42 / 294 | 70 / 294 |
| Five additional profiles | 24 / 274 | 30 / 274 |
| Combined | 66 / 568 | 100 / 568 |

Among 27,708 other-source comparisons across formats, P2 selected
252. In all 252, compiling the reference source in the target format
produced the same bytes as the target. P1 also selected 180 pairs with
different target bytes. Differences included UV case assignments and
parameter indices. Distinct bytecode is a reason for review, not proof
that the shaders have different roles.

To probe sensitivity to compilation, compare each O3 reference with its
same-format recompilation. Count only eligible targets whose bytes changed.
The O1 comparison has 93 DXBC and 41 DXIL targets. The SPIR-V binaries
were unchanged. Disabling optimization left four SPIR-V targets ineligible.

| Recompilation | Strict | Family | Other-source pairs with distinct target bytes | Strict selections | Family selections |
| --- | ---: | ---: | ---: | ---: | ---: |
| O1 | 120 / 134 | 130 / 134 | 5,925 | 0 | 6 |
| Od | 2 / 287 | 8 / 287 | 13,300 | 0 | 0 |

The six O1 Family selections differ by an alpha multiplier. The O1
check also exposed two DXBC atlas shaders with different grid sizes.
Tracing the X, Y and mip expressions rejected both directions in Strict
and Family. Tracing 1D parameter loads separately from 2D fetches rejected
two more Family selections with different parameter indices. Both
checks require fresh evidence on both sides. No compiler setting
substitutes for comparisons across actual game updates.

## Historical selection policy and token layout

- Accept VS and PS with known resources, typed interface masks and 5 to
  4096 normalized operations. Five covers the shortest reference and
  supplies three neighborhoods. The upper bound limits a reference to
  about 48 KiB of sorted counts and triple keys. The largest fixture has
  60 operations in the original synthetic set.
- For same-format candidates require matching layout, semantics, active
  channels and buffer ranges, independent of binding numbers. Compare
  sorted multisets of operations and of FNV-1 keys for consecutive triples.
  Divide each intersection count by the larger multiset size. Strict
  requires identical operation counts and at least 90% triple overlap.
  Family requires at least 75% and 62.5% respectively. The training
  day/night pair retains at least 77.7% and 62.5% across formats.
  These are initial limits with little data near the boundaries.
- Use common evidence only without a native reference for that stage.
  The original PS path accepts three full color outputs or a full color
  output with sampling, constants and a clamp. Strict checks clamp presence.
  The additional key covers position transforms, vertex ID with control
  flow and direct texture loads, and color PS programs with direct loads
  or repeated sampling. It normalizes a leading position register and
  compares interface masks, types, interpolation, system inputs, resources,
  sample and load counts, arithmetic, switch, precision and clamp evidence.
  Vector and scalar instruction counts are estimates. Matching provides
  no guarantee of equivalent output or replacement compatibility.
- For native matches, require equal DXIL constant buffer read counts and
  equal resource access keys when the reference supplies one. DXBC records
  texture swizzles and SPIR-V records direct component extractions. DXIL
  tracks selected load components, constant buffer offsets and the first
  two sample coordinates through input columns, floating-point constants
  and binary operations. Untracked producers contribute zero. This is
  partial data flow information and cannot establish semantic equivalence.
- An individual token starts with `sfp1-` and uses lowercase hex for
  little-endian 32-bit words. The first word contains the stage byte,
  format byte and portable and clamp bits at positions 16 and 17.
  Bits 18, 19 and 20 indicate the optional resource access key, common
  key and binding table. Bits 21 and 22 indicate a semantic summary and
  extended binding rows. Bit 23 indicates a DXBC texel address key.
  The operation count, two 64-bit layout keys,
  optional 64-bit access and common keys, optional semantic summary,
  optional 64-bit texel address key, binding rows, operation words
  and low 32 bits of the FNV-1 checksum
  follow. The summary contains five 64-bit keys for semantic selection,
  coordinates, switch outputs, discard predicates and output expressions,
  followed by a 32-bit distinct load count. Each row stores a slot
  (0–127 for views and 128–141 for constant buffers), a shape or byte
  size and a read profile or structured stride. The low 16 bits of the
  texture profile count samples and gathers, the high 16 count loads.
  Extended rows append a 64-bit output mask, with bit `4 * slot + lane`
  identifying an output component. Zero denotes missing evidence.
  The maximum length is 38,645 characters. Tokens without a binding
  table cannot specify slot mappings. This development layout used the
  same prefix as v1. Regenerate these references from the original shaders.
- Extraction and summary cost O(n log n) including sorting, with O(n)
  temporary storage. Comparing two summaries takes O(n + m) time and
  constant extra space. All limits and scores apply to original shaders.

## P2 lookup, dispatch and reload checks

An isolated x64 Release probe used 277 eligible original records from
the ZZMI captures. It selected evenly spaced references in hash order
and repeated the full set 100 times per run. The following medians of
nine runs exclude token parsing, extraction, rule construction and draw
execution. Hash membership uses a plain 64-bit unordered map as a
baseline. The indexed selector uses `Rules::match` and returns all
matching rule IDs, including multiple matches. Neither number represents
the cached lookup inside a draw.

| References | Hash membership (ns) | P2 indexed Strict match (ns) |
| ---: | ---: | ---: |
| 1 | 3.3 | 23.8 |
| 32 | 3.9 | 77.0 |
| 128 | 2.6 | 293.5 |

With one matching cross-format reference, the quad, cutout and
resource-free fixtures took 72–78 ns per indexed selection. These
include allocation of the result vector. The DLL links callbacks in
advance. To measure steady-state dispatch separately, the hardware
DX11 CPU harness submitted 1,544 draws per frame with 400 scenery
objects, 48 materials, three passes and 60 UI draws. Each configuration
ran six times with alternating order, 1,400 frames and 200 warmup frames.
Times are the medians of per-run percentiles for the draw loop, excluding
Present. The timed rules only set a filter index.

| Configuration | p50 ms | p95 ms | p99 ms | WARP F10 ms |
| --- | ---: | ---: | ---: | ---: |
| P2 disabled rules | 0.2876 | 0.4101 | 0.4763 | 1.987 |
| P2 hash | 0.2955 | 0.4109 | 0.4761 | 1.941 |
| P1 Strict | 0.2979 | 0.4020 | 0.4861 | 1.987 |
| P2 Strict | 0.3053 | 0.4254 | 0.5042 | 2.179 |
| P1 Family | 0.3094 | 0.4228 | 0.5097 | 2.099 |
| P2 Family | 0.3089 | 0.4295 | 0.5126 | 1.883 |
| P1 Family with 999 extra constraints | 0.3146 | 0.4548 | 0.5164 | 27.704 |
| P2 Family with 999 extra constraints | 0.3029 | 0.4260 | 0.5152 | 29.524 |

P2 Strict frame medians ranged from 0.2904 to 0.3087 ms and hash
medians from 0.2899 to 0.2979 ms. The overlap and background load
limit interpretation of small differences. F10 times cover seven
reload Presents after one warmup in a separate WARP process. The
additional constraints all use the same token and require an absent
output. A separate skip check on a smaller scene selected two draws
for hash and Strict and six for Family, consistently across builds.

A WARP replay cycled through P2 Strict, Family, a rejected layout,
P1 Strict, hash and an empty configuration five times. All 180 frames
after the 30 reloads had the expected draw counts. A separate atlas
render check skipped the reference while preserving the original pixels
for both the tile-width and opacity-index variants in both modes.

## Earlier DX11 runtime comparison

These local measurements used a Release x64 build and the DX11 CPU harness
on an RTX 4070 SUPER. Each configuration ran eight times, reversing order
on alternating runs. Each run requested 1,400 frames, 200 warmup frames,
400 scenery objects, 48 materials, three passes and 60 UI draws.
The table shows medians of the per-run percentiles supplied by the harness
timings file, and the median of the sampled process peak working sets.
F10 is the median of five reload Presents in a separate WARP process.

| Configuration | p50 ms | p95 ms | p99 ms | Peak MiB | F10 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Base f411b1ba | 0.2545 | 0.2756 | 0.3902 | 85.9 | 1.984 |
| No fingerprint rules | 0.2553 | 0.2751 | 0.3921 | 86.5 | 1.993 |
| Hash filter | 0.2651 | 0.2854 | 0.4107 | 86.2 | 2.266 |
| Strict | 0.2871 | 0.3082 | 0.4454 | 87.4 | 2.015 |
| Family | 0.2776 | 0.2995 | 0.4323 | 86.0 | 1.984 |
| Family with 999 additional constraints | 0.2745 | 0.3049 | 0.4648 | 90.7 | 12.965 |
| Capture enabled, outside a capture window | 0.2542 | 0.2855 | 0.3889 | 86.6 | 1.953 |

The filter used a pixel shader from the harness capture with a 133-character
token and four draw references. The large configuration added 999 sections
with the same token and a failing output constraint. Re-evaluation and INI
parsing contribute to reload time. The command path reads published links.
The regular expression gate also uses precomputed decisions after integration
review. These runs exercised filters only, before that gate refactor.

Base frame medians ranged from 0.2499 to 0.2694 ms. The disabled median
lies inside that range. GPU regression tests ran concurrently, so small
differences and tail timings are noisy. These results do not measure game
startup, on-disk capture traffic or first-use graphics pipeline latency.
No game update pairs were available. On the synthetic evaluation set the
final filter recovered 4/4 positives with 4/4 accepted pairs correct.
Three of those positives are different binary formats of the same edit.
