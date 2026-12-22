cbuffer Copy : register(b0)
{
    uint firstByte;
    uint bytes;
};
ByteAddressBuffer source : register(t0);
RWByteAddressBuffer destination : register(u0);

[RootSignature("RootConstants(num32BitConstants=2, b0), SRV(t0), UAV(u0)")]
[numthreads(128, 1, 1)]
void main(uint thread : SV_DispatchThreadID)
{
    uint offset = thread * 4;
    if (offset < bytes)
        destination.Store(offset, source.Load(firstByte + offset));
}
