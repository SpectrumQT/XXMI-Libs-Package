Texture2D<float4> source : register(t0);

#ifdef COMPUTE_SHADER
RWTexture2D<float4> tint : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    tint[id.xy] = float4(1, source.Load(int3(id.xy, 0)).gb, 1);
}
#endif

#ifdef VERTEX_SHADER
float4 main(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1);
}
#endif

#ifdef PIXEL_SHADER
float4 main(float4 p : SV_Position) : SV_Target
{
    return source.Load(int3(p.xy, 0));
}
#endif
