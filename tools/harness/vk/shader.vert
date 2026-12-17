#version 450
layout(set = 0, binding = 1, std140) uniform UnityPerDraw { mat4 unity_ObjectToWorld; vec4 tint[4]; };
layout(set = 0, binding = 2, std430) readonly buffer Bones { vec4 bones[]; };
layout(location = 0) in vec3 in_POSITION0;
layout(location = 1) in vec4 in_COLOR0;
layout(location = 2) in uvec4 in_BLENDINDICES0;
layout(location = 0) out vec4 vs_COLOR0;
#ifdef MATERIAL_VIEW
layout(location = 1) out vec4 extraA;
layout(location = 2) out vec4 extraB;
#endif
void main() {
    gl_Position = vec4(in_POSITION0, 1.0);
#ifdef MATERIAL_PRODUCT
    vec4 p = gl_Position;
    precise vec4 world = vec4(dot(unity_ObjectToWorld[0], p), dot(unity_ObjectToWorld[1], p),
                              dot(unity_ObjectToWorld[2], p), dot(tint[3], p));
#ifdef MATERIAL_SELECTED
    bool hide = tint[2].x < 0.0;
    world.x = mix(world.x, 0.0, hide);
    world.y = mix(world.y, 0.0, hide);
    world.z = mix(world.z, 0.0, hide);
#endif
    precise vec4 product = unity_ObjectToWorld[1] * world.y;
    product += unity_ObjectToWorld[0] * world.x;
    product += unity_ObjectToWorld[2] * world.z;
    product += unity_ObjectToWorld[3] * world.w;
    product.y += product.z - p.z;
    gl_Position = vec4(product.xyz, product.w + 1.0);
#elif defined(MATERIAL_DOT)
    vec4 p = gl_Position;
    vec4 second = unity_ObjectToWorld[1];
    if (p.x > second.y + 2.0)
        p.y += tint[0].x;
    precise vec4 world = vec4(dot(unity_ObjectToWorld[0], p), dot(second, p),
                              dot(unity_ObjectToWorld[2], p), dot(tint[3], p));
    vec3 weights = vec3(tint[1].w, tint[2].w, tint[3].w);
    gl_Position = vec4(world.x, dot(weights, MATERIAL_DOT == 1 ? world.xyz : world.zyx), world.z, world.w + 1.0);
#elif defined(MATERIAL_TRANSLATION)
    precise vec4 local = gl_Position * tint[2];
    precise vec4 world = local + tint[3];
    precise vec4 result = world.y * unity_ObjectToWorld[1] + vec4(world.x, local.y, world.zw);
    result.y *= 0.5;
#if MATERIAL_TRANSLATION > 1
    precise vec4 local2 = MATERIAL_TRANSLATION == 2 ? result * tint[2] : gl_Position * tint[2].wzyx;
    precise vec4 world2 = local2 + tint[3];
    precise vec4 result2 = world2.y * unity_ObjectToWorld[1] + vec4(world2.x, local2.y, world2.zw);
    result2.y *= 0.5;
    gl_Position = (result + result2) * 0.5;
#else
    gl_Position = result;
#endif
#endif
    vs_COLOR0 = in_COLOR0 * tint[2] + bones[1 + (in_BLENDINDICES0.x >> 8)];
#ifdef MATERIAL_VIEW
    extraA = in_POSITION0.xyzz;
    extraB = in_COLOR0;
#endif
}
