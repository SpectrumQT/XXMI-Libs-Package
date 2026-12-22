// ExecuteIndirect consumes the first 100 bytes of D3D12_DISPATCH_RAYS_DESC.
// The two table addresses become root SRVs. The intervening DWORDs are constants.
ByteAddressBuffer raygen : register(t0);
cbuffer Raygen : register(b0) { uint2 raygenSize; };
ByteAddressBuffer hits : register(t1);
cbuffer Hits : register(b1)
{
    uint2 hitSize : packoffset(c0);
    uint2 hitStride : packoffset(c0.z);
    uint width : packoffset(c2.z);
    uint height : packoffset(c2.w);
    uint depth : packoffset(c3);
};
RWByteAddressBuffer output : register(u0);
cbuffer Capacity : register(b2) { uint capacity; };

[RootSignature("SRV(t0), RootConstants(num32BitConstants=8, b0), SRV(t1), RootConstants(num32BitConstants=13, b1), UAV(u0), RootConstants(num32BitConstants=1, b2)")]
[numthreads(128, 1, 1)]
void main(uint thread : SV_DispatchThreadID)
{
    if (!width || !height || !depth)
        return;
    uint offset = thread * 4;
    if (offset < 4096) {
        if (!raygenSize.y && raygenSize.x <= 4096 && offset + 4 <= raygenSize.x)
            output.Store(offset, raygen.Load(offset));
    } else if (!hitSize.y && hitSize.x <= capacity && !hitStride.y && hitStride.x >= 32 &&
               hitStride.x <= 4096 && offset - 4096 + 4 <= hitSize.x) {
        output.Store(offset, hits.Load(offset - 4096));
    }
}
