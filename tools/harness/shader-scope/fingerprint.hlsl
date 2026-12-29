cbuffer Transform : register(b0) {
    float4 rows[32];
}
#ifdef SHIFTED
Texture2D image : register(t5);
#else
Texture2D image : register(t1);
#endif
#ifdef RAW_VS
ByteAddressBuffer stream : register(t0);
float4 fetchVS(uint id : SV_VertexID) : SV_Position {
    return asfloat(stream.Load4(id * 16)) * rows[0] + rows[1];
}
#endif

float4 triangleVS(uint id : SV_VertexID) : SV_Position {
    return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0.5, 1);
}
#ifdef COMPARISON
SamplerComparisonState linearSampler : register(s2);
#else
SamplerState linearSampler : register(s2);
#endif

#ifdef EARLY
[earlydepthstencil]
#endif
float4 mapPS(float4 pos : SV_Position, out float4 normal : SV_Target1,
#ifdef SAMPLE_INDEX
             uint sampleIndex : SV_SampleIndex,
#elif defined(COVERAGE)
             uint coverage : COVERAGE,
#endif
#ifdef DEPTH
             out float depth : SV_Depth,
#endif
             out float4 material : SV_Target2,
#ifdef PARTIAL
             out float3 light : SV_Target3
#else
             out float4 light : SV_Target3
#endif
) : SV_Target0 {
    float2 uv = pos.xy / 16;
#ifdef DEPTH
    depth = 0.3;
#endif
    normal = float4(uv, 0, 1);
    material = normal.yxwz;
#ifdef PARTIAL
    light = material.xyz;
#else
#ifdef OTHER_LIGHT
    light = material * 0.75;
#else
    light = material * 0.5;
#endif
#endif
#ifdef EARLY
    clip(uv.x - 0.5);
    return float4(0, 0, 1, 1);
#elif defined(OTHER_PASS)
    clip(uv.x - 0.5);
    return float4(0, 1, 0, 1);
#elif defined(SAMPLE_INDEX)
    return float4(sampleIndex + 1, 0, 0, 1);
#elif defined(COVERAGE)
    return float4(coverage + 1, 0, 0, 1);
#elif defined(COLOR_SCALE)
    return float4(uv.x * COLOR_SCALE, 0, 0, 1);
#elif defined(NIGHT)
    return float4(0, 0, saturate(uv.x * 0.75 + 0.25), 1);
#elif defined(UPDATE)
    return float4(saturate(uv.y + 1), 0, 0, 1);
#else
    return float4(1, 0, 0, 1);
#endif
}

#ifdef SECONDARY
[[vk::location(0), vk::index(1)]]
#endif
float4 musicPS(float2 uv : TEXCOORD0) : SV_Target0 {
#ifdef OTHER_MASK
    float2 mask = saturate((rows[0].zw - rows[0].xy - abs(uv)) * rows[1].xy);
#else
    float2 mask = saturate((rows[0].zw - rows[0].xy - abs(uv)) * rows[1].zw);
#endif
#ifdef COMPARISON
    float value = image.SampleCmpLevelZero(linearSampler, uv, 0.4);
    return float4(0, 1, value * mask.x * mask.y, 1);
#else
    float4 color = image.Sample(linearSampler, uv);
#ifdef OTHER_PASS
    clip(color.a - mask.y);
    return color * mask.x;
#else
    return color * mask.x * mask.y;
#endif
#endif
}

#ifndef COMPARISON
Texture1D<float4> parameters : register(t8);
struct QuadVertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR;
};
QuadVertex quadVS(uint id : SV_VertexID) {
    QuadVertex v;
    float2 origin = parameters[3].zw * 2 - 1;
    float2 size = parameters[3].xy * 2;
    switch (id) {
    case 0:
        v.position.xy = origin + size;
#ifdef FLIP
        v.uv = float2(0.25, 1);
#else
        v.uv = float2(1, 1);
#endif
        break;
    case 1: v.position.xy = origin + float2(size.x, 0); v.uv = float2(1, 0); break;
    case 2: v.position.xy = origin + float2(0, size.y); v.uv = float2(0, 1); break;
    case 3: v.position.xy = origin; v.uv = 0; break;
    default:
        v.position.xy = 0;
#ifdef OTHER_DEFAULT
        v.uv = float2(0.75, 0);
#else
        v.uv = 0;
#endif
        break;
    }
    v.position.zw = float2(0, 1);
    v.color = parameters[6];
    return v;
}

float4 packedPS(float2 a : TEXCOORD0, float2 b : TEXCOORD1) : SV_Target1 {
    float2 uv = a * b + b.yx;
    float4 v = float4(uv * a, uv * b);
    return (v * v.wxyz + v.zwxy) * (v + v.yxwz);
}

float4 plainPS(float4 color : COLOR, float4 tint : TEXCOORD0) : SV_Target {
#ifdef SWAP
    color = color.bgra;
#endif
    float4 v = color * tint + tint.wxyz;
    return (v * color + v.wxyz) * (v + tint);
}

float4 plainVS(float4 p : POSITION, float4 delta : TEXCOORD0) : SV_Position {
    float4 v = p * delta + p.wxyz;
    return (v * delta + v.wxyz) * (v + p);
}

float4 cutPS(float2 uv : TEXCOORD0, float4 color : COLOR) : SV_Target {
#ifdef HIGH_THRESHOLD
    if (color.w < 0.375) discard;
#else
    if (color.w < 0.125) discard;
#endif
#ifdef OTHER_UV
    uv = uv.yx;
#endif
    float a = image.Sample(linearSampler, uv * parameters[2].xy).x;
    if (a < 0.25) discard;
#ifdef OTHER_COLOR
    color = color.bgra;
#endif
    return color * a;
}

Texture2D overlay : register(t4);
#ifdef VARIANT
float4 readsPS(float2 uv : TEXCOORD0) : SV_Target {
    float4 a = image.Sample(linearSampler, uv), b = overlay.Sample(linearSampler, uv);
    return a * b + image.Sample(linearSampler, uv + 0.25)
#if VARIANT
        + overlay.Sample(linearSampler, uv - 0.25);
#else
        + image.Sample(linearSampler, uv - 0.25);
#endif
}
Texture2DArray layers : register(t0);
float4 shade(float4 color, float2 uv) {
    return saturate(color * uv.x + 0.125) * uv.y + sin(uv.x);
}
float4 gatherPS(float2 uv : TEXCOORD0) : SV_Target {
#if VARIANT
    return shade(image.GatherGreen(linearSampler, uv), uv);
#else
    return shade(image.GatherRed(linearSampler, uv), uv);
#endif
}
float4 slicePS(float2 uv : TEXCOORD0) : SV_Target {
    return shade(layers.Sample(linearSampler, float3(uv, VARIANT)), uv);
}
float4 lodPS(float2 uv : TEXCOORD0) : SV_Target {
    return shade(image.SampleLevel(linearSampler, uv, 1 + VARIANT), uv);
}
float4 offsetPS(float2 uv : TEXCOORD0) : SV_Target {
    return shade(image.Sample(linearSampler, uv, int2(VARIANT, 1 - VARIANT)), uv);
}
float4 offsetOrderPS(float2 uv : TEXCOORD0) : SV_Target {
#if VARIANT
    float4 a = image.Sample(linearSampler, uv, int2(1, 0));
    float4 b = image.Sample(linearSampler, uv * 2);
#else
    float4 a = image.Sample(linearSampler, uv);
    float4 b = image.Sample(linearSampler, uv * 2, int2(1, 0));
#endif
    return saturate(a * 0.5 + b * uv.x);
}
TextureCube environment : register(t2);
TextureCubeArray probes : register(t3);
float4 cubeOffsetPS(float2 uv : TEXCOORD0) : SV_Target {
    float4 a = image.Sample(linearSampler, uv, int2(1 + VARIANT, 0));
    return a + environment.Sample(linearSampler, float3(uv, 1))
        + probes.Sample(linearSampler, float4(uv, 1, 0));
}
#endif
#ifdef INTERMEDIATE
float4 precisionPS(float4 uv : TEXCOORD0) : SV_Target {
    INTERMEDIATE a = INTERMEDIATE(uv * uv.x + uv.y);
    INTERMEDIATE b = INTERMEDIATE(a * a + a.z);
    float4 c = float4(b) * uv.z + uv;
    return saturate(c * c + c.x);
}
#endif
#ifdef DIMENSIONS
RWTexture2D<float4> destination : register(u0);
Texture2D<float4> mixedInput : register(t0);
[numthreads(8, 8, 1)]
void mixedCS(uint3 id : SV_DispatchThreadID) {
    destination[id.xy] = mixedInput.Load(int3(id.xy, 0)) + destination.Load(id.xy);
}
[numthreads(8, 8, 1)]
void dimensionsCS(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    destination.GetDimensions(w, h);
    if (id.x < w && id.y < h)
        destination[id.xy] = image.Load(int3(id.xy, 0)) +
            overlay.Load(int3(id.xy, 0)) * overlay.Load(int3(id.xy + 1, 0));
}
#endif
#ifdef ROW
RWTexture2D<float4> rowResult : register(u0);
[numthreads(8, 8, 1)]
void rowCS(uint3 id : SV_DispatchThreadID) {
    rowResult[id.xy] = rows[ROW] + rows[3] * id.x;
}
float4 longPS(float4 x : TEXCOORD0) : SV_Target {
    float4 z = x;
    [unroll] for (int i = 0; i < 460; ++i) {
        [unroll] for (int j = 0; j < 5; ++j)
            z = z * rows[3] + x;
    }
    return z + rows[ROW];
}
#endif
float4 clipDistancePS(float4 dist : SV_ClipDistance0, float4 uv : TEXCOORD0) : SV_Target {
#ifdef SWAP
    float4 v = dist * 0.5 + uv;
#else
    float4 v = uv * 0.5 + dist;
#endif
    return (v * v.wxyz + v.zwxy) * (v + v.yxwz);
}
float4 weightedLoadsPS(float2 uv : TEXCOORD0) : SV_Target {
#ifdef SWAP
    float2 scales = float2(32, 16);
#else
    float2 scales = float2(16, 32);
#endif
    return image.Load(int3(uv * scales.x, 0)) * 0.75 + image.Load(int3(uv * scales.y, 0));
}
float4 productPS(float4 a : TEXCOORD0, float4 b : TEXCOORD1, float4 c : TEXCOORD2) : SV_Target {
#ifdef REGROUP
    precise float4 product = a * (b * c);
#else
    precise float4 product = (a * b) * c;
#endif
    return (product + a) * (product + b);
}
#ifdef COLUMNS
float4 atlasPS(float2 uv : TEXCOORD0) : SV_Target {
    uint w, h;
    image.GetDimensions(w, h);
    if (!w || !h) discard;
    float frame = round(parameters[7].z) / COLUMNS;
    float2 tile = float2(fmod(frame, 1), floor(frame) / 8);
    float4 color = image.Load(int3((tile + uv / float2(COLUMNS, 8)) * float2(w, h), 0));
#ifdef OTHER_OPACITY
    color.a *= parameters[9].w;
#else
    color.a *= parameters[8].w;
#endif
    return color;
}
#endif
float4 splitPS(float2 uv : TEXCOORD0) : SV_Target {
    float4 a = image.Sample(linearSampler, uv);
    float4 b = overlay.Sample(linearSampler, uv);
#ifdef ALPHA_TEST
    if (a.w < 0.5) discard;
#endif
#ifdef REVERSE
    return (float4(b.xy, a.zw) * 0.5 + 0.125) * uv.x;
#elif defined(INTERLEAVE)
    return (float4(a.x, b.y, a.z, b.w) * 0.5 + 0.125) * uv.x;
#else
    return (float4(a.xy, b.zw) * 0.5 + 0.125) * uv.x;
#endif
}
float4 layersPS(float2 uv : TEXCOORD0) : SV_Target {
#ifdef BOTH_FILTERED
    return image.Sample(linearSampler, uv) * overlay.Sample(linearSampler, abs(uv) + 0.5);
#else
    return image.Sample(linearSampler, uv) * overlay.Load(int3(uv * 16, 0));
#endif
}
#ifdef AXIS
float4 blurPS(float2 uv : TEXCOORD0) : SV_Target {
    float2 offset = rows[0].xy * float2(0.4, 1.25).AXIS;
    return image.Sample(linearSampler, uv + offset) + image.Sample(linearSampler, uv - offset);
}
#endif
#ifdef CHANNEL
float4 channelPS(float2 uv : TEXCOORD0) : SV_Target {
    float mask = image.Sample(linearSampler, uv).CHANNEL;
    float v = saturate(mask * rows[0].x + rows[0].y);
    return float4(v * rows[0].z, v * rows[0].w, v, 1);
}
#endif
#ifdef TINT
float4 tintPS(float2 uv : TEXCOORD0) : SV_Target {
    float4 color = image.Sample(linearSampler, uv);
    float mask = saturate(uv.x * rows[1].w + rows[2].y);
    return float4(color.rgb * mask * TINT, color.a);
}
#endif
#ifdef LOOKUP
float4 lookupPS(float2 uv : TEXCOORD0) : SV_Target {
    static const float weights[4] = {0.125, 0.75, 0.25, 0.5};
    uint i = uint(uv.x) & 3;
    return (weights[i] + weights[i ^ 1]) * uv.y;
}
#endif
float4 effectPS(float2 uv : TEXCOORD0) : SV_Target0 {
    float4 glow = image.Sample(linearSampler, uv * 3.5);
    return lerp(glow, rows[1], step(0.998, glow.a));
}
#endif

#ifdef UINT_LOAD
Texture2D<uint4> source : register(t1);
#else
Texture2D<float4> source : register(t1);
#endif

#ifdef MSAA
Texture2DMS<float4, MSAA> multisampled : register(t1);
float4 msaaPS(float4 p : SV_Position) : SV_Target {
    return multisampled.Load(int2(p.xy), MSAA - 1) * 0.3 + p;
}
#endif

#ifdef STORAGE
#if STORAGE == 2
RasterizerOrderedStructuredBuffer<float4> data : register(u1);
#elif STORAGE == 3
globallycoherent RWStructuredBuffer<float4> data : register(u1);
#else
RWStructuredBuffer<float4> data : register(u1);
#endif
float4 storagePS(float4 p : SV_Position) : SV_Target {
#if STORAGE == 1
    data[data.IncrementCounter()] = p;
#else
    data[0] = p;
#endif
    return p.wzyx * 0.5 + p;
}
#endif

#ifndef INTERPOLATION
#define INTERPOLATION linear
#endif
float4 loadPS(INTERPOLATION float2 uv : TEXCOORD0) : SV_Target0 {
    float value = source.Load(int3(saturate(uv) * 15, 0)).x;
#if defined(UINT_LOAD) || defined(BLUE)
    return float4(0, value, 1, 1);
#else
    return float4(value, 0, 0, 1);
#endif
}

#ifdef VERTEX_INDEX
float4 propVS(float3 p : POSITION, uint instance : SV_VertexID) : SV_Position {
#else
float4 propVS(float3 p : POSITION, uint instance : SV_InstanceID) : SV_Position {
#endif
#ifdef INSTANCED
    uint i = (instance & 7) * 4;
#else
    uint i = 0;
#endif
#ifdef PRECISE
    precise float4 position;
#else
    float4 position;
#endif
    position = p.y * rows[i+1] + p.x * rows[i] + p.z * rows[i+2] + rows[i+3];
    return position;
}
