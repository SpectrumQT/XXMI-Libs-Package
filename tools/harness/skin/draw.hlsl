#ifdef BINDINGS
cbuffer Place : register(b0) { float4 place[48]; };
float4 vs(float3 p : POSITION) : SV_Position { return float4(p + place[0].xyz + place[47].xyz, 1); }
StructuredBuffer<float4> Game : register(t0);
float4 ps() : SV_Target0 { return float4(0.9 + Game[0].x * 0.0001, 0.6, 0.2, 1); }
#else
#ifdef CAPTURE
RWByteAddressBuffer visible : register(u0);
cbuffer Capture : register(b0) { uint stride; };
float4 vs(float3 p : POSITION, float source : SOURCE, float2 uv : TEXCOORD, out float2 coords : TEXCOORD) : SV_Position
{
    coords = uv;
    uint vertex = uint(source);
    // Repeated indices can invoke the shader concurrently for one vertex.
    uint previous;
    visible.InterlockedExchange(vertex * stride, asuint(p.x), previous);
    visible.InterlockedExchange(vertex * stride + 4, asuint(p.y), previous);
    visible.InterlockedExchange(vertex * stride + 8, asuint(p.z), previous);
    return float4(p, 1);
}
Texture2D<uint> diffuse : register(t0);
Texture2D<uint> detail : register(t1);
Texture2D<uint> reference : register(t2);
float4 ps(float4 position : SV_Position, float2 coords : TEXCOORD) : SV_Target0
{
    uint2 texel = min(uint2(saturate(coords) * 127), 126);
    uint expected = (coords.y > 0.3 ? 0x810000 : 0x800000) | (texel.y << 8) | texel.x;
    uint secondary = detail.Load(int3(texel, 0));
    return diffuse.Load(int3(texel, 0)) == expected && secondary == (expected ^ 0x10000) &&
        reference.Load(int3(texel, 0)) != secondary ? float4(0.9, 0.6, 0.2, 1) : 0;
}
#else
#ifdef MERGED
float4 vs(float3 p : POSITION, float3 modAnchor : NORMAL, float3 gameAnchor : POSITION2) : SV_Position
{
    return float4(p, all(abs(modAnchor - gameAnchor) < 1e-5) ? 1 : -1);
}
#elif defined(UV)
float4 vs(float3 p : POSITION, float uv : TEXCOORD) : SV_Position { return float4(p.xy, uv, 1); }
#elif defined(UNUSED_UV)
float4 vs(float3 p : POSITION, float uv : TEXCOORD, float color : COLOR) : SV_Position { return float4(p.xy, color, 1); }
#elif defined(PLACE)
cbuffer Place : register(b0) { float4 place; };
float4 vs(float3 p : POSITION) : SV_Position { return float4(p + place.xyz, 1); }
#else
float4 vs(float3 p : POSITION) : SV_Position { return float4(p, 1); }
#endif
float4 ps() : SV_Target0 { return float4(0.9, 0.6, 0.2, 1); }
#endif
#endif
