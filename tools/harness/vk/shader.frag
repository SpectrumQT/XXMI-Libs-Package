#version 450
#ifdef MATERIAL_SIGNAL
layout(set = 0, binding = 1, std140) uniform UnityPerDraw { mat4 unity_ObjectToWorld; vec4 tint[4]; };
#elif defined(MATERIAL_VIEW)
layout(set = 0, binding = 1, std140) uniform Draw { vec4 frame[5]; };
layout(location = 1) in vec4 extraA;
layout(location = 2) in vec4 extraB;
layout(location = 1) out vec4 viewNormal;
#elif defined(PAIR_SAME) || defined(PAIR_DISTINCT)
layout(set = 0, binding = 1, std140) uniform Draw { vec4 placement; vec4 tint; vec4 rows[3]; };
#elif defined(MATERIAL_UNIT)
layout(set = 0, binding = 1, std140, row_major) uniform Draw { vec4 placement; vec4 tint; mat4 basis; };
#elif defined(MATERIAL_MATRIX) || defined(MATERIAL_LIMITS) || defined(MATERIAL_DITHER)
layout(set = 0, binding = 1, std140) uniform Draw { vec4 placement; vec4 tint; vec4 rows[3]; };
#elif defined(MATERIAL_DYNAMIC) || defined(MATERIAL_REPEAT) || defined(MATERIAL_SCALED) || defined(MATERIAL_PREDICATE) || defined(MATERIAL_COMBINED)
layout(set = 0, binding = 1, std140) uniform Draw { vec4 placement; vec4 tint; };
#endif
layout(set = 1, binding = 0, std140) uniform UnityPerMaterial { vec4 _BaseColor; };
layout(set = 1, binding = 2) uniform texture2D _MainTex;
layout(set = 1, binding = 4) uniform sampler sampler_MainTex;
#ifdef MATERIAL_BIAS
layout(set = 1, binding = 5) uniform texture2DArray layers;
#elif defined(MATERIAL_PAIR) || defined(MATERIAL_DYNAMIC) || defined(MATERIAL_SCALED)
layout(set = 1, binding = 5) uniform texture2D secondTex;
#endif
layout(location = 0) in vec4 vs_COLOR0;
layout(location = 0) out vec4 SV_Target0;
#ifdef UNIT_PARTIAL_OUTPUT
layout(location = 1) out vec2 direction;
#endif
#ifdef MATERIAL_MRT
layout(location = 1) out vec4 SV_Target1;
#endif
#ifdef MATERIAL_NORMAL
layout(location = 1) out vec4 encoded;
vec2 project(vec3 n) { return n.xy / dot(abs(n), vec3(1.0)); }
#endif
void main() {
#ifdef MATERIAL_NORMAL
    encoded.xy = project(normalize(vec3(vs_COLOR0.xy, 2.0)));
#ifdef AMBIGUOUS_NORMAL
    encoded.zw = project(normalize(vs_COLOR0.xyz));
#else
    encoded.zw = vec2(0.0);
#endif
#endif
#ifdef MATERIAL_BIAS
    vec4 a = texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5), -1);
    vec4 layer = texture(sampler2DArray(layers, sampler_MainTex), vec3(0.5, 0.5, 0), 1);
    vec4 b = texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5), 1);
    if (a.r + b.b > 1.25 || layer.a < 0) discard;
    SV_Target0 = (a + b + textureLod(sampler2D(_MainTex, sampler_MainTex), a.xy, 0)) / 3;
#elif defined(MATERIAL_UV)
    vec2 delta = vs_COLOR0.yx + vec2(0.125, 0.25);
    float scaleUV = clamp(vs_COLOR0.x + 0.125, 0.0, 1.0);
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy - delta * scaleUV);
#elif defined(MATERIAL_DECODE)
    vec4 n = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy);
    vec2 xy = vec2(n.r * n[MATERIAL_DECODE], n.g) * 2.0 - 1.0;
    SV_Target0 = vec4(xy, sqrt(1.0 - min(dot(xy, xy), 1.0)), 1.0);
#elif defined(MATERIAL_VIEW)
    vec3 n = normalize(vec3(vs_COLOR0.xy * 0.01, texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy).z + 3));
    viewNormal = vec4(n * 0.5 + 0.5, 1);
    vec3 delta = frame[1].xyz - vec3(extraA.w, extraB.w, vs_COLOR0.w);
    vec3 v = MATERIAL_VIEW == 2 ? vec3(0) : normalize(delta);
    float dist = length(MATERIAL_VIEW == 1 ? delta : frame[1].xyz - vs_COLOR0.xyz);
    SV_Target0 = vec4(v.x - 8, dist + 8, 0, 1);
#elif defined(MATERIAL_OFFSET)
    vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5));
    bool blue = c.b > 0.5, dark = c.g < 0.5;
    if (blue && dark) discard;
    if (fma(c.r, c.a, -1.5) < 0) discard;
    SV_Target0 = vec4(floatBitsToUint(c.b) & 1u, 1, 0, 1);
#elif defined(MATERIAL_DITHER)
    const float thresholds[] = float[](0.125, 0.625, 0.875, 0.375);
    float opacity = rows[0].x * rows[0].y;
    if (opacity < 0.875) {
        uvec2 p = uvec2(gl_FragCoord.xy);
        if (opacity - thresholds[((p.x << 1) & 2) | (p.y & 1)] < 0) discard;
    }
    if (rows[1].x < 0.5) {
        vec4 a = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy, 1);
        vec4 b = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.yx, 1);
        if (a.r < b.g) discard;
    }
    SV_Target0 = vec4(0, 1, 0, 1);
#elif defined(MATERIAL_LIMITS)
    float a = min(rows[1].x, rows[0].x);
    float b = min(rows[2].x, rows[0].y);
    if (a != b) discard;
    SV_Target0 = vec4(a * b, 1 - a * b, 0, 1);
#elif defined(MATERIAL_OUTPUTS)
    vec3 n = normalize(vec3(vs_COLOR0.xy * 0.01, texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy).z + 3));
#if MATERIAL_OUTPUTS > 1
    vec3 v = normalize(vec3(vs_COLOR0.xy + 2.0, vs_COLOR0.x * 0.01));
    SV_Target1 = vec4((MATERIAL_OUTPUTS == 2 ? n : n + v) * 0.5 + 0.5, 1);
    SV_Target0 = vec4(dot((basis * vec4(n, 0)).xyz, v) - 16, 1, 0, 1);
#else
    SV_Target0 = vec4(dot((basis * vec4(n, 0)).xyz, vec3(1)) - 16, 1, 0, 1);
#endif
#elif defined(MATERIAL_UNIT)
    vec3 v = vec3(vs_COLOR0.xy * 0.01, texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy).z + 3);
    float d = dot(v, v);
    float scale = inversesqrt(max(d, 0.125));
    vec3 n = v * scale;
    vec3 w = vec3(vs_COLOR0.xy * 0.01 + 2, vs_COLOR0.y * 0.01);
#ifdef UNIT_PARTIAL_OUTPUT
    direction = normalize(w).xy;
#endif
    float q = dot(w, w);
    float s = inversesqrt(max(q, 0.5));
    float other = dot((basis * vec4(w * s, 0)).xyz, vec3(1)) - q * s;
    SV_Target0 = vec4(dot((basis * vec4(n, 0)).xyz, vec3(1)) - 16, d * scale + 8, other - 16, 1);
#elif defined(MATERIAL_MATRIX)
    vec3 n = vec3(vs_COLOR0.xy * 0.01, texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy).z + 3);
#if MATERIAL_MATRIX == 1
    n = normalize(n);
#endif
    vec4 color = vec4(n, 1);
    if (n.z >= 0) {
        vec2 view = n.y * rows[1].xy;
        view = n.x * rows[0].xy + view;
        view = n.z * rows[2].xy + view;
        vec2 other = n.y * rows[0].xy;
        other = n.x * tint.xy + other;
        other = n.z * rows[1].xy + other;
        color = vec4(view.x - 8, view.y + 8, other.x + other.y - 16, 1);
    }
    SV_Target0 = color;
#elif defined(MATERIAL_PRIOR)
    vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy);
    float q = (min(min(c.g, 1.0), c.r) - 0.333 >= 0.000667) ? 1.0 : 0.0;
    SV_Target0 = vec4(q, 1 - q, 0, 1);
#elif defined(MATERIAL_COMBINED)
    vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy);
    float a = min(c.r, c.g);
    bool valid = c.a > 0.5;
    float q = ((a - 0.333 >= 0.001) && valid) ? 1 : 0;
    if (min(min(c.b, 1.0), tint.y) - 0.333 < 0.0) discard;
    SV_Target0 = vec4(q, 1 - q, 0, 1);
#elif defined(MATERIAL_PREDICATE)
    vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy);
    if (tint.y >= 0.5) discard;
    if (c.b > 0.5) discard;
    SV_Target0 = c;
#elif defined(MATERIAL_GUARD)
    vec4 c = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy);
    if (c.b > 0.5) discard;
    float a = min(c.r, c.g);
    bool valid = c.a > 0.5;
    float q = ((a - 0.333 >= 0.001) && valid) ? 1 : 0;
    SV_Target0 = vec4(q, 1 - q, 0, 1);
#elif defined(MATERIAL_REPEAT)
    float bias = placement.x + tint.x;
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.zy, bias) * 0.25
               + texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy, bias) * 0.75;
#elif defined(MATERIAL_DYNAMIC) || defined(MATERIAL_SCALED)
    float bias = placement.x + tint.x;
    vec2 a = placement.y > 0 ? vs_COLOR0.zw : vs_COLOR0.xy;
#ifdef MATERIAL_SCALED
    vec2 b = vs_COLOR0.xy * tint.z;
#else
    vec2 b = tint.y > 0 ? vs_COLOR0.zw : vs_COLOR0.xy;
#endif
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), a, bias) * 0.25
               + texture(sampler2D(secondTex, sampler_MainTex), b, bias) * 0.75;
#elif defined(PAIR_HIDDEN)
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy) * 0.0625
               + textureLod(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy, 0.0) * 0.0625
               + textureLod(sampler2D(_MainTex, sampler_MainTex), vec2(0.25), 0.0) * 0.125
               + texture(sampler2D(secondTex, sampler_MainTex), vs_COLOR0.xy) * 0.75;
#elif defined(PAIR_SAME) || defined(PAIR_DISTINCT)
    float first = placement.x + tint.x;
#ifdef PAIR_DISTINCT
    float second = placement.x + rows[0].x;
#else
    float second = tint.x + placement.x;
#endif
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy, first) * 0.25
               + texture(sampler2D(secondTex, sampler_MainTex), vs_COLOR0.xy, second) * 0.75;
#elif defined(MATERIAL_PAIR)
    SV_Target0 =
#ifdef MATERIAL_GAP
                 vec4(0.25) -
#endif
                 texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy) * 0.25
               + texture(sampler2D(secondTex, sampler_MainTex), vs_COLOR0.xy) * 0.75;
#elif defined(MATERIAL_MODULATED)
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy) * vec4(0.25);
#elif defined(MATERIAL_DIRECT)
    SV_Target0 = texture(sampler2D(_MainTex, sampler_MainTex), vs_COLOR0.xy);
#elif defined(MATERIAL_BRANCH)
    if (gl_FragCoord.x < 32.0)
        SV_Target0 = vec4(0, 0, 1, 1);
    else
        SV_Target0 = vs_COLOR0 * texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5));
#else
    SV_Target0 = vs_COLOR0 * texture(sampler2D(_MainTex, sampler_MainTex), vec2(0.5));
#endif
#if defined(MATERIAL_MRT) && MATERIAL_OUTPUTS <= 1
    SV_Target1 = vec4(1, 0, 0, 1);
#endif
#ifdef MATERIAL_SIGNAL
    SV_Target0 *= tint[2];
#endif
}
