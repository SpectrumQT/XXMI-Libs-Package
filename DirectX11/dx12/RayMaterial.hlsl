#include "RaySurface.hlsli"

cbuffer Probe : register(b0)
{
    uint2 bottom;
    uint rows;
    uint slot;
    uint uvStride;
    uint uvOffset;
    uint halfPrecision;
    uint runs;
    uint positionStride;
    uint first;
};

RaytracingAccelerationStructure scene : register(t0);
ByteAddressBuffer instances : register(t1);
ByteAddressBuffer packed : register(t2);
ByteAddressBuffer coordinates : register(t3);
ByteAddressBuffer positions : register(t4);
#ifdef UINT_MAP
Texture2D<uint> maps[] : register(t5);
#else
Texture2D<float4> maps[] : register(t5);
#endif
RWByteAddressBuffer output : register(u0);
groupshared uint row;
groupshared uint matches;

float3 world(float3 position)
{
    float4 local = float4(position, 1);
    uint base = row * 64;
    return float3(dot(asfloat(instances.Load4(base)), local),
                  dot(asfloat(instances.Load4(base + 16)), local),
                  dot(asfloat(instances.Load4(base + 32)), local));
}

// Each group checks the first triangle of every run in one material column.
[RootSignature("RootConstants(num32BitConstants=10,b0), SRV(t0), SRV(t1), SRV(t2), "
               "DescriptorTable(SRV(t3,numDescriptors=unbounded)), UAV(u0)")]
[numthreads(64, 1, 1)]
void main(uint run : SV_GroupIndex)
{
    if (!run)
        matches = 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint i = run; i < rows; i += 64) {
        if ((instances.Load(i * 64 + 48) >> 24) && all(instances.Load2(i * 64 + 56) == bottom)) {
            uint previous;
            InterlockedAdd(matches, 1, previous);
            if (!previous)
                row = i;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (run >= runs)
        return;
    uint dst = (first + run) * 32;
    uint primitive = packed.Load(4 + 4 * run);
    output.Store4(dst, uint4(0, primitive, 0, 0));
    output.Store4(dst + 16, 0);
    if (matches != 1)
        return;
    uint3 vertices = ReadRaySurface(packed, primitive).vertices;
    float3 a = world(asfloat(positions.Load3(vertices.x * positionStride)));
    float3 b = world(asfloat(positions.Load3(vertices.y * positionStride)));
    float3 c = world(asfloat(positions.Load3(vertices.z * positionStride)));
    float3 normal = cross(b - a, c - a);
    float3 center = (a + b + c) / 3;
    float distance = length(b - a) * 0.01;
    float magnitude = length(normal);
    if (!all(isfinite(center)) || !isfinite(magnitude) || magnitude <= 0 || !isfinite(distance) || distance <= 0) {
        output.Store(dst, 1);
        return;
    }
    RayDesc ray;
    ray.Direction = -normal / magnitude;
    ray.Origin = center - ray.Direction * distance;
    ray.TMin = 0;
    ray.TMax = distance * 2;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, 0, 255, ray);
    while (query.Proceed()) {}
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
        output.Store(dst, 2);
        return;
    }
    if (query.CommittedInstanceIndex() != row || query.CommittedGeometryIndex() != slot ||
        query.CommittedPrimitiveIndex() != primitive) {
        output.Store(dst, 3);
        return;
    }
    RaySurface hit = ReadRaySurface(packed, query.CommittedPrimitiveIndex());
    RayUV layout = {uvStride, uvOffset, halfPrecision};
    float2 uv = InterpolateRayUV(coordinates, layout, hit.vertices, query.CommittedTriangleBarycentrics());
    if (!all(isfinite(uv)) || hit.material != run) {
        output.Store(dst, 4);
        return;
    }
    uint2 size;
    maps[NonUniformResourceIndex(hit.material)].GetDimensions(size.x, size.y);
    uint2 texel = min(uint2(saturate(uv) * size), size - 1);
    output.Store4(dst, uint4(5, primitive, texel));
#ifdef UINT_MAP
    output.Store(dst + 16, maps[NonUniformResourceIndex(hit.material)].Load(int3(texel, 0)));
#else
    output.Store4(dst + 16, asuint(maps[NonUniformResourceIndex(hit.material)].Load(int3(texel, 0))));
#endif
}
