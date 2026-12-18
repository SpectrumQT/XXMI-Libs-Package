float4 main(float2 uv : TEXCOORD0) : SV_Position
{
    return float4(2 * uv - 1, 0, 1);
}
