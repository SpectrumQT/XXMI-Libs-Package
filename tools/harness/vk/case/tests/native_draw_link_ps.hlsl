float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0, float4 color : COLOR0,
		nointerpolation uint front : SV_IsFrontFace) : SV_Target
{
	return float4(front ? 8 * uv.x + color.x : 0, 0, 0, 1);
}
