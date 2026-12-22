cbuffer Layout : register(b0)
{
    uint argumentBytes;
    uint privateArgsOffset;
    uint raygenBytes;
    uint firstPatch;
    uint hitStride;
    uint patchCount;
    uint instanceOffset;
    uint instanceCount;
    uint guardOffset;
    uint requiredCount;
    uint argumentPrefix;
    uint nativeBytes;
    uint tableBytes;
    uint livePrefix;
    uint contributionOffset;
};
ByteAddressBuffer plan : register(t0);
ByteAddressBuffer arguments : register(t1);
ByteAddressBuffer raygen : register(t2);
ByteAddressBuffer hits : register(t3);
ByteAddressBuffer instances : register(t4);
RWByteAddressBuffer output : register(u0);
groupshared uint mismatch;

// Group zero owns every patched destination. Other groups only copy
// untouched blocks of the native table, including those shared by other rows.
bool patched(uint offset)
{
    if (offset < plan.Load(firstPatch + 4))
        return false;
    uint low = 0, high = patchCount;
    [loop]
    while (high - low > 1) {
        uint mid = (low + high) / 2;
        if (offset < plan.Load(firstPatch + mid * 16 + 4))
            high = mid;
        else
            low = mid;
    }
    return offset - plan.Load(firstPatch + low * 16 + 4) < hitStride;
}

uint writeHit(uint4 patch, uint base)
{
    [branch]
    if (contributionOffset) {
        uint entry = contributionOffset + 8 * (patch.w >> 16);
        if (instances.Load(entry - 4))
            return 1;
        uint contribution = instances.Load(entry);
        [branch]
        if (contribution >= (nativeBytes - patch.x) / hitStride)
            return 1;
        patch.x += contribution * hitStride;
    }
    uint cursor = patch.z;
    uint edit = 0, length = 0;
    [loop]
    for (uint i = 0; i < (patch.w & 0xffff); ++i) {
        uint prefix = plan.Load(cursor);
        cursor += 4;
        uint different = 0;
        [loop]
        for (uint j = 0; j < prefix; j += 4)
            different |= hits.Load(patch.x + j) ^ plan.Load(cursor + j);
        if (!different) {
            if (edit)
                return 1;
            edit = cursor + prefix;
            length = prefix;
        }
        cursor += 2 * prefix;
    }
    if (!edit)
        return 1;
    [loop]
    for (uint k = 0; k < length; k += 4)
        output.Store(base + patch.y + k, plan.Load(edit + k));
    [loop]
    for (uint tail = length; tail < hitStride; tail += 4)
        output.Store(base + patch.y + tail, hits.Load(patch.x + tail));
    return 0;
}

[RootSignature("SRV(t2), RootConstants(num32BitConstants=8, b1), SRV(t3), RootConstants(num32BitConstants=13, b2), "
               "RootConstants(num32BitConstants=15, b0), SRV(t0), SRV(t1), SRV(t4), UAV(u0)")]
[numthreads(64, 1, 1)]
void main(uint lane : SV_GroupIndex, uint group : SV_GroupID)
{
    uint byteOffset = lane * 4;
    // Indirect root SRVs have no bounds. Check both extents before any
    // group reads a record, including groups copying the native prefix.
    [branch]
    if (livePrefix) {
        if (!all(arguments.Load3(88)) || any(arguments.Load2(8) != uint2(raygenBytes, 0)) ||
            (patchCount && any(arguments.Load4(48) != uint4(nativeBytes, 0, hitStride, 0)))) {
            if (!group) {
                if (!lane)
                    output.Store2(0, uint2(1, 0));
                if (byteOffset < argumentBytes)
                    output.Store(8 + byteOffset, arguments.Load(argumentPrefix + byteOffset));
            }
            return;
        }
    }
    // The output replaces the first plan block with counts and a live command.
    // The private hit table follows at the same alignment as the edited command.
    uint liveBytes = livePrefix ? (raygenBytes + 63) & ~63u : 0;
    if (group) {
        for (uint i = (group - 1) * 64 + lane; i < tableBytes / 16; i += 65534 * 64) {
            if (patched(i * 16))
                continue;
            uint4 words = 0;
            [branch]
            if (i * 16 < nativeBytes)
                words = hits.Load4(i * 16);
            output.Store4(privateArgsOffset + liveBytes + i * 16, words);
        }
        return;
    }
    if (!lane)
        mismatch = guardOffset && instances.Load(guardOffset) ? 1 : 0;
    GroupMemoryBarrierWithGroupSync();
    uint different = 0;
    uint original = 0, replacement = 0;
    if (byteOffset < argumentBytes) {
        original = arguments.Load(argumentPrefix + byteOffset);
        replacement = original;
        // Live raygen and hit addresses supplied the root SRVs above.
        // Miss and callable tables still require an exact match.
        if (byteOffset < argumentBytes - 12) {
            if (!livePrefix || !patchCount || (byteOffset >= 8 && (byteOffset < 40 || byteOffset >= 48)))
                different = original ^ plan.Load(byteOffset);
            replacement = plan.Load(privateArgsOffset + byteOffset);
        }
    }
    uint raygenOffset = 2 * privateArgsOffset;
    for (uint i = lane * 4; i < raygenBytes; i += 256) {
        uint word = raygen.Load(i);
        if (!livePrefix || i < livePrefix) {
            different |= word ^ plan.Load(raygenOffset + i);
            if (livePrefix)
                word = plan.Load(raygenOffset + liveBytes + i);
        }
        if (livePrefix)
            output.Store(privateArgsOffset + i, word);
    }
    for (uint j = lane; j < patchCount; j += 64)
        different |= writeHit(plan.Load4(firstPatch + j * 16), privateArgsOffset + liveBytes);
    for (uint row = lane; row < instanceCount; row += 64) {
        uint expected = plan.Load(instanceOffset + row * 4);
        uint2 actual = instances.Load2(row * 64 + 48);
        uint mask = actual.x & 0xff000000;
        different |= mask & ~expected;
        if (mask)
            different |= (actual.y ^ expected) & 0x00ffffff;
    }
    for (uint k = lane; k < requiredCount; k += 64) {
        uint4 check = plan.Load4(instanceOffset + instanceCount * 4 + k * 16);
        uint offset = check.x * 64;
        if (instances.Load(offset + 48) & check.y)
            different |= any(instances.Load2(offset + 56) != check.zw);
    }
    if (different)
        InterlockedOr(mismatch, 1);
    GroupMemoryBarrierWithGroupSync();
    if (byteOffset < argumentBytes)
        output.Store(8 + byteOffset, mismatch ? original : replacement);
    if (!lane)
        output.Store2(0, uint2(mismatch, 1 - mismatch));
}
