#version 450

layout(location = 0) in vec2 frag_texcoord;
layout(location = 1) in vec4 frag_color;
layout(location = 2) in vec3 frag_specular;
layout(location = 3) in float frag_fog;
layout(location = 4) flat in vec4 frag_uv_rect;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D guest_texture;

// False for pipelines of draws without an alpha test (texture_params.w 0):
// the discard below is then compiled out, so tiled GPUs keep their early
// depth test and hidden surface removal for them.
layout(constant_id = 0) const bool kAlphaTest = true;

layout(push_constant) uniform Push {
    mat4 transform;
    vec4 viewport;
    vec4 texture_params; // x: texture enabled (+2 clamp u, +4 clamp v), y: texture function, z: alpha ref, w: alpha func
    vec4 uv_transform;
    vec4 view_z;
} push;

// Only the fog colour is read here; the block is described in ge.vert.
layout(set = 1, binding = 0) uniform Environment {
    vec4 ambient;
    vec4 fog;
    vec4 fog_color;
} lighting;

void main() {
    vec4 color = frag_color;
    if (push.texture_params.x > 0.5) {
        vec2 uv = clamp(frag_texcoord, frag_uv_rect.xy, frag_uv_rect.zw);
        // The GE's clamp wrap mode, per axis (texture_params.x bits 1 and 2):
        // the sampler repeats, so the coordinate stays between the centres of
        // the edge texels, which is what clamping to the edge samples.
        int flags = int(push.texture_params.x + 0.5);
        if ((flags & 6) != 0) {
            vec2 half_texel = 0.5 / vec2(textureSize(guest_texture, 0));
            if ((flags & 2) != 0) uv.x = clamp(uv.x, half_texel.x, 1.0 - half_texel.x);
            if ((flags & 4) != 0) uv.y = clamp(uv.y, half_texel.y, 1.0 - half_texel.y);
        }
        vec4 texel = texture(guest_texture, uv);
        // texture_params.y: the GE's texture function (bits 0-2), whether
        // alpha comes from the texture (TCC, bit 3) and colour doubling (bit 4).
        int packed = int(push.texture_params.y + 0.5);
        int function = packed & 7;
        bool texture_alpha = (packed & 8) != 0;
        bool doubled = (packed & 16) != 0;
        float alpha = texture_alpha ? color.a * texel.a : color.a;
        if (function == 0) {          // modulate
            color = vec4(color.rgb * texel.rgb, alpha);
        } else if (function == 1) {   // decal
            color = vec4(mix(color.rgb, texel.rgb, texture_alpha ? texel.a : 1.0), color.a);
        } else if (function == 2) {   // blend
            color = vec4(mix(color.rgb, texel.rgb, texel.rgb), alpha);
        } else if (function == 4) {   // add
            color = vec4(color.rgb + texel.rgb, alpha);
        } else {                      // replace and the reserved functions
            color = vec4(texel.rgb, texture_alpha ? texel.a : color.a);
        }
        if (doubled) color.rgb *= 2.0;
        color.rgb = min(color.rgb, vec3(1.0));
    }

    // A separate specular term is added after texturing, then fog blends
    // towards its colour; neither touches alpha.
    color.rgb = min(color.rgb + frag_specular, vec3(1.0));
    if ((int(push.viewport.w + 0.5) & 1) != 0) color.rgb = mix(lighting.fog_color.rgb, color.rgb, clamp(frag_fog, 0.0, 1.0));

    // PSP alpha test, evaluated per fragment.
    if (!kAlphaTest) {
        out_color = color;
        return;
    }
    int alpha_function = int(push.texture_params.w + 0.5);
    float reference = push.texture_params.z / 255.0;
    float alpha = color.a;
    bool passed = true;
    // GE comparisons: 0 never, 1 always, then equal, not equal, less,
    // less or equal, greater, greater or equal.
    if (alpha_function == 0) passed = false;                     // never
    else if (alpha_function == 1) passed = true;                 // always
    else if (alpha_function == 2) passed = abs(alpha - reference) < 0.002;
    else if (alpha_function == 3) passed = abs(alpha - reference) >= 0.002;
    else if (alpha_function == 4) passed = alpha < reference;
    else if (alpha_function == 5) passed = alpha <= reference;
    else if (alpha_function == 6) passed = alpha > reference;
    else if (alpha_function == 7) passed = alpha >= reference;
    if (!passed) discard;

    out_color = color;
}
