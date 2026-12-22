cbuffer Count : register(b0) { uint count; uint guardOffset; uint rows; uint remapOffset; uint addressMode; };
ByteAddressBuffer patches : register(t0);
RWByteAddressBuffer instances : register(u0);
groupshared uint matches[64];
groupshared uint candidate[64];
static const uint groupSize = 512;

[RootSignature("RootConstants(num32BitConstants=5, b0), SRV(t0), UAV(u0)")]
[numthreads(groupSize, 1, 1)]
void main(uint index : SV_DispatchThreadID)
{
    // A unique-address search uses exactly one group. Inactive rows
    // cannot contribute hits and do not disambiguate two active copies.
    bool rejected = guardOffset && instances.Load(guardOffset);
    if (rows) {
        if (index < 64) {
            matches[index] = 0;
            candidate[index] = 0;
        }
        GroupMemoryBarrierWithGroupSync();
        uint searches = addressMode ? count : 1;
        for (uint row = index; !rejected && row < rows; row += groupSize) {
            uint offset = row * 64;
            uint4 instance = instances.Load4(offset + 48);
            if (!(instance.x >> 24))
                continue;
            for (uint k = 0; k < searches; ++k) {
                if (all(instance.zw == patches.Load2(k * 80 + 56))) {
                    uint previous;
                    InterlockedAdd(matches[k], 1, previous);
                    if (!previous)
                        candidate[k] = offset;
                    break;
                }
            }
        }
        AllMemoryBarrierWithGroupSync();
        if (remapOffset || addressMode) {
            if (index >= searches)
                return;
            uint entry = index * 80;
            bool valid = matches[index] == 1;
            uint dst = valid ? candidate[index] : 0;
            if (remapOffset) {
                uint flags = valid ? instances.Load(dst + 52) : 0;
                uint contribution = flags & 0x00ffffff;
                valid = valid && (addressMode || contribution == (patches.Load(entry + 52) & 0x00ffffff));
                instances.Store2(remapOffset + index * 8, uint2(valid ? 0 : 1, valid ? contribution : 0));
                if (valid)
                    instances.Store(dst + 52, (flags & 0xff000000) | (patches.Load(entry + 76) & 0x00ffffff));
            }
            if (valid)
                instances.Store2(dst + 56, patches.Load2(entry + 64));
            return;
        }
        if (!index) {
            // Status-only traversal can use one instance per geometry.
            // Mask every extra row when the original instance is ambiguous.
            uint src = matches[0] == 1 ? candidate[0] : 0;
            for (uint k = 1; k < count; ++k) {
                uint dst = (rows + k - 1) * 64;
                [unroll] for (uint i = 0; i < 48; i += 16)
                    instances.Store4(dst + i, instances.Load4(src + i));
                instances.Store2(dst + 48, matches[0] == 1 ? instances.Load2(src + 48) : uint2(0, 0));
                instances.Store2(dst + 56, patches.Load2(k * 80 + 64));
            }
            if (matches[0] == 1)
                instances.Store2(candidate[0] + 56, patches.Load2(64));
        }
        return;
    }
    if (rejected || index >= count)
        return;
    uint entry = index * 80;
    uint dst = patches.Load(entry + 72) * 64;
    // Upload rows may change after Close. Each row falls back independently.
    [unroll] for (uint i = 0; i < 64; i += 16)
        if (any(instances.Load4(dst + i) != patches.Load4(entry + i)))
            return;
    instances.Store(dst + 52, patches.Load(entry + 76));
    instances.Store2(dst + 56, patches.Load2(entry + 64));
}
