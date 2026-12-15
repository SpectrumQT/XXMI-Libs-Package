#version 450
#ifdef MATERIAL_SIGNAL
layout(set = 0, binding = 1, std140) uniform UnityPerDraw { mat4 unity_ObjectToWorld; vec4 tint[4]; };
#endif
layout(set = 1, binding = 0, std140) uniform UnityPerMaterial { vec4 _BaseColor; };
layout(set = 1, binding = 2) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
#ifdef MATERIAL_BIAS
layout(set = 1, binding = 5) uniform texture2DArray layers;
#endif
layout(location = 0) in vec4 vs_COLOR0;
layout(location = 0) out vec4 SV_Target0;
#ifdef MATERIAL_MRT
layout(location = 1) out vec4 SV_Target1;
#endif
void main() {
#ifdef MATERIAL_BIAS
    vec4 a = texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5), -1);
    vec4 layer = texture(sampler2DArray(layers, sampler_MainTex), vec3(0.5, 0.5, 0), 1);
    vec4 b = texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5), 1);
    if (a.r + b.b > 1.25 || layer.a < 0) discard;
    SV_Target0 = (a + b + textureLod(sampler2D(_MainTex, sampler_MainTex), a.xy, 0)) / 3;
#elif defined(MATERIAL_DIRECT)
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5));
#elif defined(MATERIAL_BRANCH)
    if (gl_FragCoord.x < 32.0)
        SV_Target0 = vec4(0, 0, 1, 1);
    else
        SV_Target0 = vs_COLOR0 * texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5));
#else
    SV_Target0 = vs_COLOR0 * texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5));
#endif
#ifdef MATERIAL_MRT
    SV_Target1 = vec4(1, 0, 0, 1);
#endif
#ifdef MATERIAL_SIGNAL
    SV_Target0 *= tint[2];
#endif
}
