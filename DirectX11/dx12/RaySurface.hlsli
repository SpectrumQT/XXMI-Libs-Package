struct RaySurface
{
    uint material;
    uint3 vertices;
};

// HitSurface::address points to the run count, first primitive of each run
// in draw order and the same R32 indices used to build this BLAS slot.
RaySurface ReadRaySurface(ByteAddressBuffer data, uint primitive)
{
    uint count = data.Load(0);
    uint first = 0, end = count;
    while (end - first > 1) {
        uint mid = (first + end) / 2;
        if (data.Load(4 + mid * 4) <= primitive)
            first = mid;
        else
            end = mid;
    }
    RaySurface surface;
    surface.material = first;
    surface.vertices = data.Load3(4 + count * 4 + primitive * 12);
    return surface;
}

float3 InterpolateRayPosition(ByteAddressBuffer stream, uint stride, uint3 vertices, float2 barycentrics)
{
    float3 a = asfloat(stream.Load3(vertices.x * stride));
    float3 b = asfloat(stream.Load3(vertices.y * stride));
    float3 c = asfloat(stream.Load3(vertices.z * stride));
    return a + (b - a) * barycentrics.x + (c - a) * barycentrics.y;
}

struct RayUV
{
    uint stride;
    uint offset;
    uint halfPrecision;
};

float2 ReadRayUV(ByteAddressBuffer stream, RayUV layout, uint vertex)
{
    uint address = vertex * layout.stride + layout.offset;
    if (layout.halfPrecision) {
        uint pair = stream.Load(address);
        return f16tof32(uint2(pair, pair >> 16));
    }
    return asfloat(stream.Load2(address));
}

float2 InterpolateRayUV(ByteAddressBuffer stream, RayUV layout, uint3 vertices, float2 barycentrics)
{
    float2 a = ReadRayUV(stream, layout, vertices.x);
    float2 b = ReadRayUV(stream, layout, vertices.y);
    float2 c = ReadRayUV(stream, layout, vertices.z);
    return a + (b - a) * barycentrics.x + (c - a) * barycentrics.y;
}
