Texture2D<float4> target : register(t0);
RWBuffer<float> pixels : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	pixels[8 * id.y + id.x] = target.Load(int3(id.xy, 0)).r;
}
