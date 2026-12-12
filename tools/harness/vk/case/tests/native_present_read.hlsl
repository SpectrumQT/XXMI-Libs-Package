Texture2D<float4> picture : register(t0);
RWBuffer<float> result : register(u0);

[numthreads(1, 1, 1)]
void main()
{
	uint width, height;
	picture.GetDimensions(width, height);
	float4 left = picture.Load(int3(width / 4, height / 2, 0));
	float4 right = picture.Load(int3(3 * width / 4, height / 2, 0));
	result[0] = width * 8192 + height * 8 + 2 * left.r + right.g;
}
