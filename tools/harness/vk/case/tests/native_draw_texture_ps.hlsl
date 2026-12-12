Texture2D<float4> tex : register(t4);
cbuffer Tint : register(b2)
{
	float4 tint;
};

float4 main() : SV_Target
{
	return float4(tex.Load(int3(1, 1, 1)).g + tint.y, 0, 0, 1);
}
