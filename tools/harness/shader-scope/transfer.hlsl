cbuffer Scene : register(b0) { float4 scene[4]; }
cbuffer Object : register(b1) { float4 model[4]; }
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 extra : TEXCOORD1; };
VSOut vs(float3 pos : POSITION, float2 uv : TEXCOORD0) {
    precise float4 local = pos.y * model[1];
    local = mad(model[0], pos.xxxx, local);
    local = mad(model[2], pos.zzzz, local);
    local = local + model[3];
    precise float4 clip = local.y * scene[1];
    clip = mad(scene[0], local.xxxx, clip);
    clip = mad(scene[2], TRANSFER == 2 ? local.xxxx : local.zzzz, clip);
    VSOut o;
    o.pos = mad(scene[3], local.wwww, clip);
    o.uv = TRANSFER == 3 ? uv.yx : uv;
    o.extra = TRANSFER == 4 ? 1 : 0;
    return o;
}
#ifndef DISCARD_TEST
float4 ps(VSOut i) : SV_Target { return float4(i.uv, 1, 1) + i.extra; }
#endif
