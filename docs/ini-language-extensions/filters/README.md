# Filters

A `[Filter...]` section selects textures from the current pixel shader's resource slots. A [resource](../resources/README.md) supplies the replacement.

## Compatibility

| Feature | [Upstream XXMI](../README.md#upstream-xxmi-syntax) | This fork |
| --- | --- | --- |
| [dHash matching](texture-filtering.md) with `match_dhash` and `match_confidence` | D3D11 | D3D11, D3D12, Vulkan |
| [RGBA matching](fingerprints.md) with `match_fingerprint` and `match_distance` | Unavailable | D3D11, D3D12, Vulkan |
| [Format restriction](filter-declaration.md#dxgi-format) with `match_format` | dHash | dHash and RGBA |

Use dHash for a mod that must also run on upstream XXMI. Use an RGBA fingerprint when a difference in channel values matters even if the textures have similar patterns. The fork resolves [D3D12 and Vulkan requests](texture-filtering.md#direct3d-12-and-vulkan) asynchronously, so the first draw can still use the original texture.

## Topics

- [RGBA fingerprints](fingerprints.md) — capture, matching rules and the v1 binary format.
- [Declaration](filter-declaration.md) — how to define a Filter and specify its matching criteria.
- [Metadata](filter-metadata.md) — metadata exposed by Filter sections.
- [Operations](filter-operations.md) — operations for applying and working with Filter matches.
- [Texture Filtering](texture-filtering.md) — practical guide to replacing textures using Filters.
- [Texture Filtering — Advanced](texture-filtering-advanced.md) — dHash similarity, Hamming distance, and confidence tuning.
