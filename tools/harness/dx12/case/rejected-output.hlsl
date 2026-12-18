#ifdef COMPUTE_SHADER
Texture2D<float4> source : register(t0);
RWTexture2D<float4> unbound : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    unbound[id.xy] = source[id.xy];
}
#else
float4 main() : SV_Target
{
    return float4(1, 0, 1, 1);
}
#endif
