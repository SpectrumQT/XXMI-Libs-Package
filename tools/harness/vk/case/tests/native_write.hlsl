cbuffer Parameters : register(b2)
{
	float4 first;
	float4 second;
};

RWStructuredBuffer<float2> pairs : register(u1);
RWTexture2D<float4> pixels : register(u2);
RWStructuredBuffer<float4> vectors : register(u3);

[numthreads(2, 2, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.y == 0) {
		pairs[id.x] = float2(first.x + id.x, second.y - id.x);
		vectors[id.x] = second + id.x;
	}
	pixels[id.xy] = float4(id.x, id.y, id.x + 4 * id.y, 1);
}
