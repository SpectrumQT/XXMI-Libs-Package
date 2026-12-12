Texture2D<float4> picture : register(t0);
RWBuffer<float> result : register(u0);

// On white, the notice background (black at 0.75 opacity) is a grey of 0.25;
// what is neither that nor white is the text and its outline
[numthreads(1, 1, 1)]
void main()
{
	uint width, height, x, y;
	picture.GetDimensions(width, height);
	uint shade = 0, ink = 0, top = height, bottom = 0, left = width;
	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			float3 c = picture.Load(int3(x, y, 0)).rgb;
			if (all(c > 0.95))
				continue;
			if (all(abs(c - 0.25) < 0.02)) {
				shade++;
				top = min(top, y);
				bottom = max(bottom, y);
				left = min(left, x);
			} else {
				ink++;
			}
		}
	}
	result[0] = shade;
	result[1] = ink;
	result[2] = top;
	result[3] = bottom;
	result[4] = left;
}
