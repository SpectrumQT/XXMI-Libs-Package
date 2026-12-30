float4 vs(float3 position : POSITION, float uv : TEXCOORD, float4 weights : BLENDWEIGHT, out float4 color : COLOR) : SV_Position
{
    color = float4(weights.xy, uv, 1);
    return float4(position, 1);
}

float4 ps(float4 position : SV_Position, float4 color : COLOR) : SV_Target
{
    return color;
}
