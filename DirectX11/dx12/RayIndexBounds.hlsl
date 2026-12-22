cbuffer Range : register(b0)
{
    uint firstByte;
    uint count;
    uint width;
    uint threads;
    uint minimum;
    uint maximum;
};
ByteAddressBuffer indices : register(t0);
RWByteAddressBuffer bounds : register(u0);
groupshared uint lowest;
groupshared uint highest;

[RootSignature("RootConstants(num32BitConstants=6, b0), SRV(t0), UAV(u0)")]
[numthreads(128, 1, 1)]
void main(uint lane : SV_GroupIndex, uint id : SV_DispatchThreadID)
{
    if (!lane) {
        lowest = 0xffffffff;
        highest = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    uint low = 0xffffffff;
    uint high = 0;
    for (uint i = id; i < count; i += threads ? threads : 128) {
        uint offset = firstByte + i * width;
        uint value = indices.Load(offset & ~3u);
        if (width == 2)
            value = (value >> ((offset & 2) * 8)) & 0xffff;
        low = min(low, value);
        high = max(high, value);
    }
    InterlockedMin(lowest, low);
    InterlockedMax(highest, high);
    GroupMemoryBarrierWithGroupSync();
    if (!lane) {
        if (!threads)
            bounds.Store2(0, uint2(lowest, highest));
        else {
            // An inverted interval selects limits supplied with the pose after Close.
            uint2 limits = minimum > maximum ? bounds.Load2(8) : uint2(minimum, maximum);
            if (lowest < limits.x || highest > limits.y)
                bounds.InterlockedOr(0, 1);
        }
    }
}
