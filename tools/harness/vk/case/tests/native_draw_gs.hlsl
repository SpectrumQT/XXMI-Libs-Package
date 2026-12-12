struct Vertex
{
	float4 position : SV_Position;
	float tex : TEXCOORD1;
	float color : COLOR0;
};

[maxvertexcount(3)]
void main(triangle Vertex tri[3], inout TriangleStream<Vertex> output)
{
	for (uint i = 0; i < 3; ++i) {
		Vertex v = tri[i];
		v.position.x += 1;
		output.Append(v);
	}
}
