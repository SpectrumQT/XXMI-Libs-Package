cbuffer Skin : register(b0)
{
    uint count;
    uint stride;
    uint deltaStride;
    float scale;
    uint vectorOffset;
    uint compact;
};
ByteAddressBuffer positions : register(t0);
ByteAddressBuffer selected : register(t1);
ByteAddressBuffer palette : register(t2);
ByteAddressBuffer deltas : register(t3);
ByteAddressBuffer vectors : register(t4);
RWByteAddressBuffer result : register(u0);

float4 unpackSnorm8(uint value)
{
    int4 bytes = int4(value << 24, value << 16, value << 8, value) >> 24;
    return max(-1.0, float4(bytes) * (1.0 / 127.0));
}

uint2 packSnorm16(float4 value)
{
    uint4 words = asuint(int4(round(clamp(value, -1.0, 1.0) * 32767.0)));
    return (words.xz & 0xffff) | (words.yw << 16);
}

float3 unitDirection(float3 direction)
{
    float lengthSquared = dot(direction, direction);
    return lengthSquared > 0 ? direction * rsqrt(lengthSquared) : 0;
}

[RootSignature("RootConstants(num32BitConstants=6, b0), SRV(t0), SRV(t1), SRV(t2), SRV(t3), SRV(t4), UAV(u0)")]
[numthreads(64, 1, 1)]
void main(uint index : SV_DispatchThreadID)
{
    if (index >= count)
        return;
    uint vertex = selected.Load(index * 28);
    uint4 groups = selected.Load4(index * 28 + 4);
    uint2 weights = selected.Load2(index * 28 + 20);
    float4 position = float4(asfloat(positions.Load3(vertex * stride)), 1);
    if (deltaStride)
        position.xyz += asfloat(deltas.Load3(vertex * deltaStride));
    float4 x = 0, y = 0, z = 0;
    [unroll] for (uint i = 0; i < 8; i++) {
        uint shift = (i & 3) * 8;
        uint weight = (weights[i >> 2] >> shift) & 255;
        if (weight) {
            uint row = ((groups[i >> 1] >> ((i & 1) * 16)) & 65535) * 48;
            float factor = weight * (scale / 255.0);
            x += asfloat(palette.Load4(row)) * factor;
            y += asfloat(palette.Load4(row + 16)) * factor;
            z += asfloat(palette.Load4(row + 32)) * factor;
        }
    }
    uint outputVertex = compact ? index : vertex;
    result.Store3(outputVertex * 12, asuint(float3(dot(x, position), dot(y, position), dot(z, position))));
    if (vectorOffset) {
        uint2 packed = vectors.Load2(vertex * 8);
        float4 tangent = unpackSnorm8(packed.x);
        float4 normal = unpackSnorm8(packed.y);
        if (deltaStride) {
            normal.xyz = unitDirection(normal.xyz + asfloat(deltas.Load3(vertex * deltaStride + 12)));
            tangent.xyz = any(normal.xyz) ?
                unitDirection(tangent.xyz - dot(tangent.xyz, normal.xyz) * normal.xyz) : 0;
        }
        float3x3 basis = float3x3(x.xyz, y.xyz, z.xyz);
        tangent.xyz = unitDirection(mul(basis, tangent.xyz));
        normal.xyz = unitDirection(mul(basis, normal.xyz));
        result.Store4(vectorOffset + outputVertex * 16, uint4(packSnorm16(tangent), packSnorm16(normal)));
    }
}
