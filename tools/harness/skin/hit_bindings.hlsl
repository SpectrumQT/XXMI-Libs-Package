struct Payload { float opacity; };
ByteAddressBuffer buffers[8] : register(t4, space3);
Texture2D<float4> materials[3] : register(t0);
SamplerState linearSampler : register(s0);
cbuffer Layout : register(b1) { uint use16; uint first; };
StructuredBuffer<uint2> streams : register(t12, space3);

[shader("anyhit")]
void Alpha(inout Payload payload, BuiltInTriangleIntersectionAttributes hit)
{
    uint start = first + 3 * PrimitiveIndex();
    uint vertex;
    if (use16)
        vertex = (buffers[1].Load((start & ~1u) * 2) >> (16 * (start & 1u))) & 65535;
    else
        vertex = buffers[1].Load(start * 4);
    float2 uv = asfloat(buffers[5].Load2(vertex * 24 + 8));
    if (materials[1].SampleLevel(linearSampler, uv, 0).a < payload.opacity)
        IgnoreHit();
}

[shader("closesthit")]
void Select(inout Payload payload, BuiltInTriangleIntersectionAttributes hit)
{
    uint vertex = buffers[first & 7].Load(PrimitiveIndex() * 12);
    uint stream = (streams[0].y >> 8) & 7;
    uint tile = buffers[stream].Load(vertex * 24 + 4) % 3;
    payload.opacity = materials[NonUniformResourceIndex(tile)].Load(int3(0, 0, 0)).a;
}
