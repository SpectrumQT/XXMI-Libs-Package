# Shader fingerprint selection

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

## Version 1 policy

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
  key and binding table. The operation count, two 64-bit layout keys,
  optional 64-bit access and common keys, binding triples, operation words
  and low 32 bits of the FNV-1 checksum follow. Each triple stores a slot
  (0–127 for views and 128–141 for constant buffers), a shape or byte
  size and a read profile or structured stride. The low 16 bits of the
  texture profile count samples and gathers, the high 16 count loads.
  The maximum length is 36269 characters. Older tokens retain their
  matching behavior and cannot specify slot mappings.
- Extraction and summary cost O(n log n) including sorting, with O(n)
  temporary storage. Comparing two summaries takes O(n + m) time and
  constant extra space. All limits and scores apply to original shaders.

## DX11 runtime comparison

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
