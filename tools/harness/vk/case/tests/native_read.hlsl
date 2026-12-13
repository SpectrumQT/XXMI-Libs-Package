cbuffer Parameters : register(b2)
{
	float4 first;
	float4 second;
};

Texture2D<float4> pixels : register(t1);
StructuredBuffer<float2> pairs : register(t2);
StructuredBuffer<float4> vectors : register(t3);
Texture2D<float4> dds : register(t4);
StructuredBuffer<float4> fileBuffer : register(t5);
Buffer<float> probe : register(t7);
SamplerState defaultSampler : register(s3);
RWBuffer<float> result : register(u0);

[numthreads(1, 1, 1)]
void main()
{
	result[0] = pairs[1].x;
	result[1] = pairs[3].y;
	result[2] = pixels.Load(int3(2, 3, 0)).z;
	result[3] = first.x;
	result[4] = second.y;
	result[5] = dds.SampleLevel(defaultSampler, float2(0.375, 0.375), 1).g;
	result[6] = dds.SampleLevel(defaultSampler, float2(-1, 0.375), 1).g;
	result[7] = probe[1];
	result[8] = vectors[2].w;
	result[9] = fileBuffer[22].x + 2 * fileBuffer[38].y;
}
