struct Vertex
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	float2 unusedByPixelShader : TEXCOORD1;
	float4 color : COLOR0;
};

Vertex main(uint id : SV_VertexID)
{
	Vertex v;
	v.position = float4((id & 1) ? 1 : -1, (id & 2) ? -1 : 1, 0.25, 1);
	v.uv = float2(2, 4);
	v.unusedByPixelShader = float2(11, 13);
	v.color = float4(3, 5, 7, 9);
	return v;
}
