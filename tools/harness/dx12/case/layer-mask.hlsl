Texture2D<float> previous : register(t30);
Texture2D<float4> mask : register(t69);
Texture1D<float4> params : register(t120);
SamplerState linearSampler : register(s0);

float4 main(float4 p : SV_Position, bool front : SV_IsFrontFace, out float4 spare : SV_Target2) : SV_Target
{
    spare = 1;
    if (mask.SampleLevel(linearSampler, float2(0.5, 0.5), 0).r != 1 || params[150].x != (front ? 0.75 : 0.25))
        return 0;
    return float4(p.z, previous[uint2(p.xy)], front ? 1 : 0, 1);
}
