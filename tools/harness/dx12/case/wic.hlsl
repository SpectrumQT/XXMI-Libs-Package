Texture2D<float4> linearImage : register(t0);
Texture2D<float4> srgbImage : register(t1);
RWStructuredBuffer<float4> target : register(u2);

[numthreads(1, 1, 1)]
void main()
{
    target[0] = float4(round(linearImage.Load(int3(16, 16, 0)).r * 255),
                       round(srgbImage.Load(int3(16, 16, 0)).r * 255), 0, 0);
}
