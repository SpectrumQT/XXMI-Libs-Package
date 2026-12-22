#ifdef TRACE_PARTS
RaytracingAccelerationStructure parts : register(t14, space2);
RWBuffer<float> hits : register(u3);
struct Result { uint slot; };

[shader("raygeneration")]
void TraceParts()
{
    uint i = DispatchRaysIndex().x;
#ifdef TRACE_SURFACE
    const float2 points[] = {float2(-0.49, 0.01), float2(0.71, -0.15), float2(1.51, 0.01), float2(0.71, 0.01), float2(4.71, 0.01)};
    RayDesc ray = {float3(points[i], 0), 0, float3(0, 0, 1), 2};
#else
    const float positions[] = {-0.49, -0.784, 1.51, 0.71};
    RayDesc ray = {float3(positions[i], 0.01, 0), 0, float3(0, 0, 1), 2};
#endif
    Result result = (Result)0;
    TraceRay(parts, RAY_FLAG_FORCE_NON_OPAQUE, 255, 0, 1, 0, ray, result);
    hits[i] = result.slot;
}

[shader("anyhit")]
void SelectPart(inout Result result, BuiltInTriangleIntersectionAttributes attr)
{
#ifndef TRACE_SURFACE
    // The native square overlaps the small cells.
    if (GeometryIndex() != uint(DispatchRaysIndex().x == 1))
        IgnoreHit();
#endif
}

#ifdef TRACE_SURFACE
ByteAddressBuffer streams[2] : register(t1);
ByteAddressBuffer triangles : register(t3);
#endif
Texture2D<uint> diffuse : register(t0);

[shader("closesthit")]
void ReadPart(inout Result result, BuiltInTriangleIntersectionAttributes attr)
{
#ifdef TRACE_SURFACE
    uint vertex = triangles.Load(12 * PrimitiveIndex());
    float x = asfloat(streams[0].Load(40 * vertex));
    float v = asfloat(streams[1].Load(24 * vertex + 12));
    uint texel = diffuse.Load(int3(0, 0, 0));
    result.slot = x < 0 ? 1 : (abs(x - 0.71) < 0.02 && abs(v * 0.4 - 0.2 - WorldRayOrigin().y) < 0.02 ?
        (texel == 0x810000 ? 3 : texel == 0x800000 ? 2 : 4) : 5);
#elif defined(PART_PRIMITIVES)
    result.slot = PrimitiveIndex() + 1 + (diffuse.Load(int3(0, 0, 0)) == 0x800000 ? 1000 : 0);
#else
    result.slot = GeometryIndex() + 1;
#endif
}

[shader("miss")]
void MissPart(inout Result result)
{
    result.slot = 0;
}
#elif defined(FETCH_POSE)
Buffer<snorm float4> vectors : register(t5);
Buffer<float> previous : register(t6);
Buffer<float2> channels : register(t7);
Buffer<float4> colors : register(t8);
cbuffer Layout : register(b3) { uint width; uint tag; uint first; uint colorMask; };
RWByteAddressBuffer observed : register(u0);

float4 FetchPose(float3 position : POSITION, uint id : SV_VertexID) : SV_Position
{
    uint start = id * 3;
    float3 old = float3(previous[start], previous[start + 1], previous[start + 2]);
    uint index = id + first;
    float4 tangent = vectors[2 * index];
    float4 normal = vectors[2 * index + 1];
    float2 uv = channels[index * width + min(3u, width - 1)];
    float4 color = colors[index & colorMask];
    uint address = id * 96;
    uint ignored;
    [unroll] for (uint i = 0; i < 3; ++i) {
        observed.InterlockedExchange(address + i * 4, asuint(position[i]), ignored);
        observed.InterlockedExchange(address + 12 + i * 4, asuint(old[i]), ignored);
    }
    [unroll] for (uint j = 0; j < 4; ++j) {
        observed.InterlockedExchange(address + 24 + j * 4, asuint(tangent[j]), ignored);
        observed.InterlockedExchange(address + 40 + j * 4, asuint(normal[j]), ignored);
        observed.InterlockedExchange(address + 64 + j * 4, asuint(color[j]), ignored);
    }
    observed.InterlockedExchange(address + 56, asuint(uv.x), ignored);
    observed.InterlockedExchange(address + 60, asuint(uv.y + tag), ignored);
    observed.InterlockedExchange(address + 80, first, ignored);
    observed.InterlockedExchange(address + 84, width, ignored);
    observed.InterlockedExchange(address + 88, colorMask, ignored);
    return float4(position, 1);
}
#elif defined(POSE_VERTEX)
RWByteAddressBuffer observed : register(u0);

float4 PoseVertex(float3 position : POSITION, float4 tangent : TANGENT, float4 normal : NORMAL,
                  float3 previous : POSITION1, float4 oldTangent : TANGENT1, float4 oldNormal : NORMAL1,
                  uint index : SV_VertexID) : SV_Position
{
    // Adjacent triangles can invoke the same vertex concurrently.
    uint address = index * 88;
    uint previousValue;
    [unroll] for (uint i = 0; i < 3; ++i) {
        observed.InterlockedExchange(address + i * 4, asuint(position[i]), previousValue);
        observed.InterlockedExchange(address + 12 + i * 4, asuint(previous[i]), previousValue);
    }
    [unroll] for (uint j = 0; j < 4; ++j) {
        observed.InterlockedExchange(address + 24 + j * 4, asuint(tangent[j]), previousValue);
        observed.InterlockedExchange(address + 40 + j * 4, asuint(normal[j]), previousValue);
        observed.InterlockedExchange(address + 56 + j * 4, asuint(oldTangent[j]), previousValue);
        observed.InterlockedExchange(address + 72 + j * 4, asuint(oldNormal[j]), previousValue);
    }
    return float4(position, 1);
}
#elif defined(CACHE_VERTEX)
Buffer<float> xyz : register(t9);
Buffer<snorm float4> attributes : register(t7);
Buffer<float> channels : register(t8);
Buffer<float4> colors : register(t6);
cbuffer Origin : register(b2) { uint colorMask; uint width; uint reserved; uint first; };
float4 CacheVertex(float3 vertex : POSITION, uint id : SV_VertexID,
        out float4 color : COLOR, out float4 pose : TEXCOORD) : SV_Position
{
    uint start = id * 3;
    uint index = id + first;
    uint pair = index * 2;
    float a = channels[index * width + min(0u, width - 1)];
    float b = channels[index * width + min(3u, width - 1)];
#ifdef CURRENT_ONLY
    float3 other = vertex;
#else
    float3 other = float3(xyz[start], xyz[start + 1], xyz[start + 2]);
#endif
    color = colors[colorMask & index];
    pose = float4(other - vertex + attributes[pair].xyz + attributes[pair + 1].xyz, a + b);
    return float4(vertex.xy, 0.5, 1);
}
Texture2D<uint> diffuse : register(t0);
Texture2D<uint> effect : register(t1);
float4 CachePixel(float4 position : SV_Position, float4 color : COLOR, float4 pose : TEXCOORD) : SV_Target
{
    float4 result = all(abs(pose - float4(1, 0, 1, 0.25)) < 0.001) ? color : float4(1, 0, 0, 1);
    if (diffuse.Load(int3(0, 0, 0)) == 0x810000)
        result = result.bgra;
    if (diffuse.Load(int3(0, 0, 0)) == 0)
        result.r = 91.0 / 255.0;
    if (effect.Load(int3(0, 0, 0)) == 0x800000)
        result.b = 1;
    return result;
}
#elif defined(POSITIONS)
#ifdef EXTRA_STREAM
Buffer<float> extra : register(t8);
Buffer<snorm float4> vectors : register(t7);
RWBuffer<snorm float4> skinnedVectors : register(u4);
#endif
Buffer<float> rest : register(t9);
Buffer<float4> bones : register(t10);
Buffer<uint> blend : register(t11);
RWBuffer<float> positions : register(u3);
cbuffer Window : register(b2) {
    uint count; uint blendStart; uint dst; uint src; uint stride;
#ifdef EXTRA_STREAM
    uint extraStart;
#endif
};

[numthreads(2, 1, 1)]
void WritePositions(uint thread : SV_DispatchThreadID)
{
    if (thread >= count)
        return;
    uint start = (src + thread) * 3;
    float4 vertex = float4(rest[start], rest[start + 1], rest[start + 2], 1);
#ifdef EXTRA_STREAM
    uint base = (extraStart + thread) * 6;
    vertex.xyz += float3(extra[base], extra[base + 1], extra[base + 2]);
    uint input = (src + thread) * 2;
    uint output = (dst + thread) * 2;
    skinnedVectors[output] = vectors[input];
    skinnedVectors[output + 1] = vectors[input + 1] + float4(extra[base + 3], extra[base + 4], extra[base + 5], 0);
#endif
    uint row = (blend[blendStart + thread * (stride >> 2)] & 255) * 3;
    [unroll] for (uint i = 0; i < 3; i++)
        positions[(dst + thread) * 3 + i] = dot(bones[row + i], vertex);
}
#else
RaytracingAccelerationStructure scene : register(t14, space1);
RaytracingAccelerationStructure occluders : register(t14, space2);
#ifdef CULL
Buffer<float> nearPlane : register(t13, space2);
Buffer<float> farPlane : register(t15, space2);
#endif
ByteAddressBuffer instances : register(t12);
cbuffer Materials : register(b4)
{
    uint selectedID;
    uint slot;
    uint boundary;
    uint upper;
    uint lower;
    uint2 replacement;
    uint counter;
};

struct Payload { uint id, geometry, primitive, row, tint; };

uint Color(Payload hit)
{
    if (!hit.id)
        return 0;
    if (hit.id != selectedID || hit.geometry != slot || (counter && !hit.tint) ||
        any(instances.Load2(hit.row * 64 + 56) != replacement))
        return 0x808080;
    return counter ? hit.tint : (hit.primitive < boundary ? upper : lower);
}

#ifdef INLINE_QUERY
RWBuffer<float> results : register(u3);
cbuffer Visibility : register(b2) { uint mask; };
#else
RWByteAddressBuffer results : register(u0);
#endif
void Probe(uint index, uint tag, uint multiplier = 0)
{
    const float x[] = {-0.49, 0.31, 2.5, 1.51, 0.71, 0.71, 0.71, 5.51, 6.71};
    RayDesc ray;
    ray.Origin = float3(x[index], index == 5 ? -0.15 : index == 6 ? -0.08 : 0.01, 0);
    ray.Direction = float3(0, 0, 1);
    ray.TMin = 0;
    ray.TMax = 2;
    Payload value = (Payload)0;
#ifdef VISIBILITY_ONLY
#ifdef CULL
    if (index == 2)
        ray.Origin.x = -0.784;
    ray.TMin = nearPlane[0];
    ray.TMax = farPlane[0];
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES |
        RAY_FLAG_SKIP_CLOSEST_HIT_SHADER | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | CULL> shadow;
    shadow.TraceRayInline(occluders, RAY_FLAG_NONE, 4, ray);
#else
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> shadow;
    shadow.TraceRayInline(occluders, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, 255, ray);
#endif
    while (shadow.Proceed()) {}
    bool hit = shadow.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    results[2 * index] = hit;
    results[2 * index + 1] = hit ? 0x808080 : 0;
#elif defined(INLINE_QUERY)
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, mask, ray);
    while (query.Proceed()) {}
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        value.id = query.CommittedInstanceID();
        value.row = query.CommittedInstanceIndex();
        value.geometry = query.CommittedGeometryIndex();
        value.primitive = query.CommittedPrimitiveIndex();
    }
    results[2 * index] = value.id + tag;
    results[2 * index + 1] = Color(value);
#else
    if (counter)
        results.InterlockedAdd(counter, 1);
    TraceRay(scene, RAY_FLAG_NONE, 255, 0, multiplier, 0, ray, value);
    results.Store2(index * 8, uint2(value.id + tag, Color(value)));
#endif
}

#ifdef INLINE_QUERY
[numthreads(9, 1, 1)]
void Query(uint index : SV_GroupIndex)
{
    Probe(index, 0);
}

float4 Fullscreen(uint vertex : SV_VertexID) : SV_Position
{
    return float4(vertex == 1 ? 3 : -1, vertex == 2 ? 3 : -1, 0, 1);
}

void Pixel(float4 position : SV_Position)
{
    Probe(uint(position.x), 512);
}
#else
[shader("raygeneration")]
void Trace()
{
    Probe(DispatchRaysIndex().x, 0);
}

[shader("raygeneration")]
void TraceNative()
{
    Probe(DispatchRaysIndex().x, 256);
}

[shader("raygeneration")]
void TraceMaterials()
{
    Probe(DispatchRaysIndex().x, 0, 1);
}

#include "../../../DirectX11/dx12/RaySurface.hlsli"
Buffer<uint> materialTint : register(t8);
Texture2D<uint> diffuse[2] : register(t9);
ByteAddressBuffer surfaceData : register(t13);
ByteAddressBuffer uvData[2] : register(t11, space3);
cbuffer Materials : register(b3) { RayUV coordinates; uint materialCount; uint positionStride; uint2 drawInfo; uint streamFlags; };
ByteAddressBuffer hitPositions : register(t16);
#if STRUCTURED_STREAM
#if DRAW_SURFACE
cbuffer Draw : register(b5) { uint liveTint; };
#endif
StructuredBuffer<uint2> streams : register(t7);
Texture2D<uint> detail[2] : register(t14);
#elif !CBV_STREAM
cbuffer Stream : register(b5) { uint activeStream : packoffset(c3.x); };
#endif

[shader("closesthit")]
void Hit(inout Payload value, BuiltInTriangleIntersectionAttributes hit)
{
    value.id = InstanceID();
    value.row = InstanceIndex();
    value.geometry = GeometryIndex();
    value.primitive = PrimitiveIndex();
    uint tint = materialTint[0];
#if STRUCTURED_STREAM
    if (counter && tint && value.id != selectedID)
        value.id |= 0x80000000;
#endif
    // Mark a private hit table used during native fallback, even when the row kept its original BLAS.
    value.id |= tint & 0x80000000;
#if DRAW_SURFACE
    if (tint)
        value.geometry = drawInfo.y;
#endif
    if (tint && value.id == selectedID && value.geometry == slot &&
        all(instances.Load2(value.row * 64 + 56) == replacement)) {
#if DRAW_SURFACE
        RaySurface surface;
        uint start = drawInfo.x + 6 * value.primitive;
        uint2 pair = surfaceData.Load2(start & ~3u);
        surface.vertices = (start & 2) ? uint3(pair.x >> 16, pair.y & 65535, pair.y >> 16)
                                      : uint3(pair.x & 65535, pair.x >> 16, pair.y & 65535);
        tint ^= liveTint;
        surface.material = 0;
#else
        RaySurface surface = ReadRaySurface(surfaceData, value.primitive);
        if (surface.material >= min(materialCount, 2u))
            return;
#endif
#if STRUCTURED_STREAM
        uint activeStream = (streams[1].y >> 8) & 1;
#elif CBV_STREAM
        uint activeStream = (streamFlags >> 8) & 1;
#endif
        float2 uv = InterpolateRayUV(uvData[activeStream], coordinates, surface.vertices, hit.barycentrics);
        uint2 texel = min(uint2(saturate(uv) * 127), 126);
        value.tint = diffuse[NonUniformResourceIndex(surface.material)].Load(int3(texel, 0)) ^ tint;
#if STRUCTURED_STREAM
        value.tint ^= detail[NonUniformResourceIndex(surface.material)].Load(int3(texel, 0)) >> 8;
#endif
        float3 position = InterpolateRayPosition(hitPositions, positionStride, surface.vertices, hit.barycentrics);
        float3 intersection = ObjectRayOrigin() + RayTCurrent() * ObjectRayDirection();
        if (!all(abs(position - intersection) < 1e-4f))
            value.tint = 0;
    }
}

[shader("miss")]
void Miss(inout Payload value)
{
    value.id = 0;
}
#endif
#endif
