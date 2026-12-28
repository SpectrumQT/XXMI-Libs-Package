#ifdef SYNC
[numthreads(8, 1, 1)]
void syncCS()
{
    GroupMemoryBarrierWithGroupSync();
}
#elif defined(DISPATCH)
cbuffer Batch : register(b0) { uint4 batch[66]; }
RWBuffer<uint> offsets : register(u0);
#ifdef WIDE
[numthreads(2, 1, 1)]
#else
[numthreads(1, 1, 1)]
#endif
void dispatchCS(uint3 id : SV_DispatchThreadID)
{
    if (!id.x && !id.y) {
        uint value = batch[65].y;
#ifdef REPLACE
        if (value == 703)
            value = 1404;
#endif
        offsets[0] = value;
    }
}
#elif defined(COMPUTE)
StructuredBuffer<float4> source : register(t0);
RWStructuredBuffer<float4> result : register(u1);
#ifdef VARIANT
[numthreads(8, 8, 1)]
#else
[numthreads(64, 1, 1)]
#endif
void stageCS(uint3 id : SV_DispatchThreadID)
{
    result[id.x] = saturate(source[id.x] * source[id.x + 1] + 0.25);
}
#else
struct Vertex {
    float4 position : SV_Position;
};

#ifdef VARIANT
[maxvertexcount(4)]
#else
[maxvertexcount(3)]
#endif
void stageGS(triangle Vertex vertices[3], inout TriangleStream<Vertex> stream)
{
    for (uint i = 0; i < 3; ++i)
        stream.Append(vertices[i]);
}

struct Patch {
    float edges[3] : SV_TessFactor;
    float inside : SV_InsideTessFactor;
};

Patch constants(InputPatch<Vertex, 3> vertices)
{
    Patch patch = { 1, 1, 1, 2 };
    return patch;
}

[domain("tri")]
#ifdef VARIANT
[partitioning("fractional_even")]
#else
[partitioning("integer")]
#endif
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("constants")]
Vertex stageHS(InputPatch<Vertex, 3> vertices, uint i : SV_OutputControlPointID)
{
    return vertices[i];
}

[domain("tri")]
#ifdef VARIANT
Vertex stageDS(Patch patch, float3 uvw : SV_DomainLocation, const OutputPatch<Vertex, 4> vertices)
#else
Vertex stageDS(Patch patch, float3 uvw : SV_DomainLocation, const OutputPatch<Vertex, 3> vertices)
#endif
{
    Vertex v;
    v.position = vertices[0].position * uvw.x + vertices[1].position * uvw.y + vertices[2].position * uvw.z;
    return v;
}
#endif
