#ifdef VERTEX_SHADER
float4 main(uint id : SV_VertexID) : SV_Position
{
    return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1);
}
#else
Texture2D<float4> nearColor : register(t20);
Texture2D<float4> nearSecond : register(t21);
Texture2D<float4> nearMask : register(t22);
Texture2D<float> nearDepth : register(t23);
Texture2D<float4> farColor : register(t24);
Texture2D<float4> farSecond : register(t25);
Texture2D<float4> farMask : register(t26);
Texture2D<float> farDepth : register(t27);
Texture2D<float> scene : register(t28);
Texture2D<float4> snapshot : register(t29);

float4 main(float4 p : SV_Position) : SV_Target
{
    uint width, height;
    snapshot.GetDimensions(width, height);
    if (width != 320 || height != 180 || snapshot[uint2(319, 179)].r != 1)
        return float4(0, 1, 0, 1);
    uint2 xy = p.xy;
    float a = nearDepth[xy], b = farDepth[xy];
    float4 color = float4(nearColor[xy].r, nearSecond[xy].g, farColor[xy].r, farSecond[xy].g);
    if (nearMask[xy].b != 1 || farMask[xy].b != 0 ||
        abs(a - 0.75) > 0.0000001 || abs(b - 0.25) > 0.0000001 ||
        abs(nearMask[xy].g - scene[xy]) > 0.003 || abs(farMask[xy].g - a) > 0.003 ||
        abs(nearMask[xy].r - a) > 0.003 || abs(farMask[xy].r - b) > 0.003 ||
        any(abs(color - float4(a, 1 - a, b, 1 - b)) > 0.003))
        return float4(1, 0, 1, 1);
    return float4(color.r, scene[xy] > b ? 0 : color.a, 0, 0.5);
}
#endif
