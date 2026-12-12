cbuffer Placement : register(b2)
{
	float4 scaleOffset;
	float4 parameters;
};

struct Vertex
{
	float4 position : SV_Position;
	float tex : TEXCOORD1;
	float color : COLOR0;
};

Vertex main(uint id : SV_VertexID, uint instance : SV_InstanceID)
{
	float2 corner = float2((id & 1) ? 1 : -1, (id & 2) ? -1 : 1);
	Vertex v;
	v.position = float4(corner * scaleOffset.xy + scaleOffset.zw, parameters.x, 1);
	v.position.x += instance * parameters.z;
	v.tex = 2;
	v.color = parameters.y + instance;
	return v;
}
