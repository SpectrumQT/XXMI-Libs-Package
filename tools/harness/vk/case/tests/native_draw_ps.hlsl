float4 main(float4 position : SV_Position, float tex : TEXCOORD1, float color : COLOR0) : SV_Target
{
	return float4(color + 2 * tex, 0, 0, 1);
}
