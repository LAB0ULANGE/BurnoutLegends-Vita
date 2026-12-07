// The GE renderer's shaders (GLSL), shared by the GL path (ge_gl.cpp) and the
// own GXM renderer, which translates them to Cg (gxm_shaders.cpp). Moved here
// from ge_gl.cpp on 2026-11-23 (step 4), text unchanged.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

namespace burnout::gl::shaders {


inline const char *const kVertexShader = R"(
attribute vec3 a_position;   // PSP formats as stored, scaled here
attribute vec2 a_texcoord;
attribute vec4 a_color;      // 8888 normalised, or the raw 16-bit value in x
attribute vec3 a_normal;
uniform mat4 u_world;
uniform mat4 u_world_view;
uniform mat4 u_projection;
uniform vec4 u_viewport;   // scale x, scale y, centre x - offset x, centre y - offset y
uniform vec4 u_depth;      // scale z, centre z, through (1/0), fog enabled (1/0)
uniform vec4 u_target;     // render target width, height
uniform vec4 u_fog;        // PSP fog end, fog scale
uniform vec4 u_format;     // position, texcoord, normal scales; colour format (0 constant, 4-6 16-bit, 7 8888)
uniform vec4 u_texgen;     // mode (0 scale/offset, 1 matrix, 2 shade map, 3 through), source, unsigned z, lit
uniform vec4 u_uvscale;    // u/v scale and offset (through: 1/width, 1/height)
uniform mat4 u_texmatrix;
uniform vec4 u_shade[2];   // shade map light directions
uniform vec4 u_lighting[30];
varying vec3 v_texcoord;
varying vec4 v_color;
varying float v_fog;

vec4 vertex_color() {
    float f = u_format.w;
    if (f < 3.5 || f > 6.5) return a_color;
    float v = a_color.x;
    if (f < 4.5) return vec4(mod(v, 32.0) / 31.0, mod(floor(v / 32.0), 64.0) / 63.0, floor(v / 2048.0) / 31.0, 1.0);
    if (f < 5.5)
        return vec4(mod(v, 32.0) / 31.0, mod(floor(v / 32.0), 32.0) / 31.0, mod(floor(v / 1024.0), 32.0) / 31.0,
                    floor(v / 32768.0));
    return vec4(mod(v, 16.0), mod(floor(v / 16.0), 16.0), mod(floor(v / 256.0), 16.0), floor(v / 4096.0)) / 15.0;
}

vec3 unit(vec3 v) {
    float l = length(v);
    return l > 0.0 ? v / l : vec3(0.0, 0.0, 1.0);
}

float power(float x, float y) {
    return x > 0.0 ? pow(x, y) : (y == 0.0 ? 1.0 : 0.0);
}

// PSP vertex lighting; u_lighting: [0] material from vertex colour (x ambient,
// y diffuse, z specular), w specular power; [1] emissive; [2] global ambient;
// [3-5] material ambient, diffuse, specular; then six per light: vector and
// type (w < 0: off), attenuation and computation, spot direction and cutoff,
// ambient and spot exponent, diffuse, specular.
vec4 light(vec4 vertex, vec3 position, vec3 normal) {
    vec4 info = u_lighting[0];
    vec4 ambient = info.x > 0.5 ? vertex : u_lighting[3];
    vec4 diffuse = info.y > 0.5 ? vertex : u_lighting[4];
    vec4 specular = info.z > 0.5 ? vertex : u_lighting[5];
    vec4 result = vec4(u_lighting[1].rgb + ambient.rgb * u_lighting[2].rgb, ambient.a * u_lighting[2].a);
    for (int l = 0; l < 4; ++l) {
        vec4 l0 = u_lighting[6 + l * 6];
        if (l0.w > -0.5) {
            vec4 l1 = u_lighting[7 + l * 6];
            vec4 l2 = u_lighting[8 + l * 6];
            vec4 l3 = u_lighting[9 + l * 6];
            vec3 to_light = l0.xyz;
            float factor = 1.0;
            if (l0.w > 0.5) {
                to_light -= position;
                float distance = length(to_light);
                float d = l1.x + l1.y * distance + l1.z * distance * distance;
                factor = d > 0.0 ? clamp(1.0 / d, 0.0, 1.0) : 0.0;
                to_light = unit(to_light);
            }
            if (l0.w > 1.5) {
                float spot = dot(l2.xyz, to_light);
                factor *= spot >= l2.w ? max(0.0, power(max(spot, 0.0), l3.w)) : 0.0;
            }
            result.rgb += l3.rgb * ambient.rgb * factor;
            float lambert = dot(to_light, normal);
            if (l1.w > 1.5) lambert = power(max(lambert, 0.0), info.w);
            if (lambert > 0.0) result.rgb += u_lighting[10 + l * 6].rgb * diffuse.rgb * factor * lambert;
            if (l1.w > 0.5 && l1.w < 1.5 && lambert >= 0.0) {
                vec3 half_vector = unit(to_light + vec3(0.0, 0.0, 1.0));
                float sp = power(max(dot(half_vector, normal), 0.0), info.w);
                result.rgb += u_lighting[11 + l * 6].rgb * specular.rgb * factor * sp;
            }
        }
    }
    return clamp(result, 0.0, 1.0);
}

void main() {
    vec3 position = a_position * u_format.x;
    vec3 normal = a_normal * u_format.z;
    vec2 texcoord = a_texcoord * u_format.y;
    vec4 color = vertex_color();
    vec3 screen;
    float w = 1.0;
    v_fog = 1.0;
    if (u_depth.z > 0.5) {
        if (u_texgen.z > 0.5 && position.z < 0.0) position.z += 65536.0;
        screen = position;
    } else {
        vec4 view = u_world_view * vec4(position, 1.0);
        vec4 clip = u_projection * view;
        w = clip.w;
        vec3 ndc = clip.xyz / clip.w;
        screen = vec3(ndc.xy * u_viewport.xy + u_viewport.zw, ndc.z * u_depth.x + u_depth.y);
        if (u_depth.w > 0.5) v_fog = clamp((view.z + u_fog.x) * u_fog.y, 0.0, 1.0);
    }
    // Depth 0 or 65535 (the car showroom draws with a flat depth range) lands
    // just inside the clip volume, not on its edge (the Vita clipped it).
    gl_Position = vec4((screen.x / u_target.x * 2.0 - 1.0) * w, (1.0 - screen.y / u_target.y * 2.0) * w,
                       (screen.z / 65535.0 * 2.0 - 1.0) * 0.99998 * w, w);
    if (u_texgen.w > 0.5)
        color = light(color, (u_world * vec4(position, 1.0)).xyz, unit((u_world * vec4(normal, 0.0)).xyz));
    v_color = color;
    float mode = u_texgen.x;
    if (mode > 2.5) {
        v_texcoord = vec3(texcoord * u_uvscale.xy, 1.0);
    } else if (mode > 1.5) {
        vec3 n = unit((u_world * vec4(normal, 0.0)).xyz);
        v_texcoord = vec3((1.0 + dot(n, u_shade[0].xyz)) * 0.5, (1.0 + dot(n, u_shade[1].xyz)) * 0.5, 1.0);
    } else if (mode > 0.5) {
        float source = u_texgen.y;
        vec3 s = position;
        if (source > 2.5) s = normal;
        else if (source > 1.5) s = unit(normal);
        else if (source > 0.5) s = vec3(texcoord, 0.0);
        v_texcoord = (u_texmatrix * vec4(s, 1.0)).xyz;
    } else {
        v_texcoord = vec3(texcoord * u_uvscale.xy + u_uvscale.zw, 1.0);
    }
}
)";

inline const char *const kFragmentShader = R"(
uniform sampler2D u_texture;
uniform vec4 u_texmap;     // texcoord scale u, v, offset u, v
uniform vec4 u_texenv;     // textured, function, use texture alpha, colour doubling
uniform vec4 u_envcolor;
uniform vec4 u_alpha;      // alpha test function, reference, enabled
uniform vec4 u_fogcolor;
uniform vec4 u_blendfix;   // rgb scale for a fixed source factor, w: enabled
uniform vec4 u_alphaout;   // x: replace alpha with y
uniform vec4 u_colortest;  // colour test reference (0-255), w: function (1 = off)
uniform vec4 u_colormask;  // channels the colour test compares (0 or 1)
varying vec3 v_texcoord;
varying vec4 v_color;
varying float v_fog;
void main() {
    vec4 c = v_color;
    if (u_texenv.x > 0.5) {
        vec2 uv = v_texcoord.xy / v_texcoord.z * u_texmap.xy + u_texmap.zw;
        vec4 t = texture2D(u_texture, uv);
        float f = u_texenv.y;
        bool tcc = u_texenv.z > 0.5;
        if (f < 0.5) {
            c = vec4(c.rgb * t.rgb, tcc ? c.a * t.a : c.a);
        } else if (f < 1.5) {
            c = vec4(tcc ? mix(c.rgb, t.rgb, t.a) : t.rgb, c.a);
        } else if (f < 2.5) {
            c = vec4(mix(c.rgb, u_envcolor.rgb, t.rgb), tcc ? c.a * t.a : c.a);
        } else if (f < 3.5) {
            c = vec4(t.rgb, tcc ? t.a : c.a);
        } else {
            c = vec4(min(c.rgb + t.rgb, 1.0), tcc ? c.a * t.a : c.a);
        }
        if (u_texenv.w > 0.5) c.rgb = min(c.rgb * 2.0, 1.0);
    }
    c.rgb = mix(u_fogcolor.rgb, c.rgb, v_fog);
    if (u_colortest.w < 0.5 || u_colortest.w > 1.5) {
        bool equal_rgb = all(equal(floor(c.rgb * 255.0 + 0.5) * u_colormask.rgb, u_colortest.rgb * u_colormask.rgb));
        if (u_colortest.w < 0.5 || (u_colortest.w < 2.5 ? !equal_rgb : equal_rgb)) discard;
    }
    if (u_alpha.z > 0.5) {
        float a = floor(c.a * 255.0 + 0.5);
        float r = u_alpha.y;
        float func = u_alpha.x;
        bool keep = true;
        if (func < 0.5) keep = false;
        else if (func < 1.5) keep = true;
        else if (func < 2.5) keep = a == r;
        else if (func < 3.5) keep = a != r;
        else if (func < 4.5) keep = a < r;
        else if (func < 5.5) keep = a <= r;
        else if (func < 6.5) keep = a > r;
        else keep = a >= r;
        if (!keep) discard;
    }
    if (u_blendfix.w > 0.5) c.rgb *= u_blendfix.rgb;
    if (u_alphaout.x > 0.5) c.a = u_alphaout.y;
    gl_FragColor = c;
}
)";

// The same pipeline specialised by preprocessor defines (see variant_defines):
// one small program per combination of modes the game uses, with no branches
// on uniforms and, unless the texture matrix projects, the texture
// coordinates finished per vertex so the fragment shader samples them
// directly. The SGX runs these much faster than the shaders above, which
// remain the fallback.
inline const char *const kVariantVertexShader = R"(
attribute vec3 a_position;
attribute vec2 a_texcoord;
attribute vec4 a_color;
attribute vec3 a_normal;
#if SKIN
// tex137 (native cars): six 8-bit weights (x/128) and the GE bone matrices
// (4x3 rows) as three columns each: column j = (r0[j], r1[j], r2[j], r3[j]).
// gxm7: a_weights1.z is the vertex batch first column (merged batches of
// one sub-object, 8 at most: batch x 18).
attribute vec4 a_weights0;
attribute vec4 a_weights1;
uniform vec4 u_bones[144];
#endif
uniform mat4 u_world;
uniform mat4 u_world_view;
uniform mat4 u_projection;
uniform vec4 u_viewport;
uniform vec4 u_depth;
uniform vec4 u_target;
uniform vec4 u_fog;
uniform vec4 u_format;
uniform vec4 u_texgen;
uniform vec4 u_uvscale;
uniform vec4 u_texmap;
uniform mat4 u_texmatrix;
uniform vec4 u_shade[2];
uniform vec4 u_lighting[30];
#if TEXTURED
#if PROJECTIVE
varying vec3 v_texcoord;
#else
varying vec2 v_texcoord;
#endif
#endif
varying vec4 v_color;
#if FOG
varying float v_fog;
#endif

vec3 unit(vec3 v) {
    float l = length(v);
    return l > 0.0 ? v / l : vec3(0.0, 0.0, 1.0);
}

float power(float x, float y) {
    return x > 0.0 ? pow(x, y) : (y == 0.0 ? 1.0 : 0.0);
}

#if LIT
vec4 light(vec4 vertex, vec3 position, vec3 normal) {
    vec4 info = u_lighting[0];
    vec4 ambient = info.x > 0.5 ? vertex : u_lighting[3];
    vec4 diffuse = info.y > 0.5 ? vertex : u_lighting[4];
    vec4 specular = info.z > 0.5 ? vertex : u_lighting[5];
    vec4 result = vec4(u_lighting[1].rgb + ambient.rgb * u_lighting[2].rgb, ambient.a * u_lighting[2].a);
    for (int l = 0; l < 4; ++l) {
        vec4 l0 = u_lighting[6 + l * 6];
        if (l0.w > -0.5) {
            vec4 l1 = u_lighting[7 + l * 6];
            vec4 l2 = u_lighting[8 + l * 6];
            vec4 l3 = u_lighting[9 + l * 6];
            vec3 to_light = l0.xyz;
            float factor = 1.0;
            if (l0.w > 0.5) {
                to_light -= position;
                float distance = length(to_light);
                float d = l1.x + l1.y * distance + l1.z * distance * distance;
                factor = d > 0.0 ? clamp(1.0 / d, 0.0, 1.0) : 0.0;
                to_light = unit(to_light);
            }
            if (l0.w > 1.5) {
                float spot = dot(l2.xyz, to_light);
                factor *= spot >= l2.w ? max(0.0, power(max(spot, 0.0), l3.w)) : 0.0;
            }
            result.rgb += l3.rgb * ambient.rgb * factor;
            float lambert = dot(to_light, normal);
            if (l1.w > 1.5) lambert = power(max(lambert, 0.0), info.w);
            if (lambert > 0.0) result.rgb += u_lighting[10 + l * 6].rgb * diffuse.rgb * factor * lambert;
            if (l1.w > 0.5 && l1.w < 1.5 && lambert >= 0.0) {
                vec3 half_vector = unit(to_light + vec3(0.0, 0.0, 1.0));
                float sp = power(max(dot(half_vector, normal), 0.0), info.w);
                result.rgb += u_lighting[11 + l * 6].rgb * specular.rgb * factor * sp;
            }
        }
    }
    return clamp(result, 0.0, 1.0);
}
#endif

void main() {
    vec3 position = a_position * u_format.x;
    vec3 normal = a_normal * u_format.z;
#if SKIN
    {
        // As the PSP: the bones blended by weight, then applied once.
        vec4 w0 = a_weights0 * (1.0 / 128.0);
        vec2 w1 = a_weights1.xy * (1.0 / 128.0);
        int b = int(a_weights1.z + 0.5);
        vec4 c0 = u_bones[b] * w0.x + u_bones[b + 3] * w0.y + u_bones[b + 6] * w0.z + u_bones[b + 9] * w0.w + u_bones[b + 12] * w1.x + u_bones[b + 15] * w1.y;
        vec4 c1 = u_bones[b + 1] * w0.x + u_bones[b + 4] * w0.y + u_bones[b + 7] * w0.z + u_bones[b + 10] * w0.w + u_bones[b + 13] * w1.x + u_bones[b + 16] * w1.y;
        vec4 c2 = u_bones[b + 2] * w0.x + u_bones[b + 5] * w0.y + u_bones[b + 8] * w0.z + u_bones[b + 11] * w0.w + u_bones[b + 14] * w1.x + u_bones[b + 17] * w1.y;
        vec4 p4 = vec4(position, 1.0);
        vec4 n4 = vec4(normal, 0.0);
        position = vec3(dot(p4, c0), dot(p4, c1), dot(p4, c2));
        normal = vec3(dot(n4, c0), dot(n4, c1), dot(n4, c2));
    }
#endif
#if COLFMT == 4
    float v = a_color.x;
    vec4 color = vec4(mod(v, 32.0) / 31.0, mod(floor(v / 32.0), 64.0) / 63.0, floor(v / 2048.0) / 31.0, 1.0);
#elif COLFMT == 5
    float v = a_color.x;
    vec4 color = vec4(mod(v, 32.0) / 31.0, mod(floor(v / 32.0), 32.0) / 31.0, mod(floor(v / 1024.0), 32.0) / 31.0,
                      floor(v / 32768.0));
#elif COLFMT == 6
    float v = a_color.x;
    vec4 color = vec4(mod(v, 16.0), mod(floor(v / 16.0), 16.0), mod(floor(v / 256.0), 16.0), floor(v / 4096.0)) / 15.0;
#else
    vec4 color = a_color;
#endif
#if THROUGH
    if (u_texgen.z > 0.5 && position.z < 0.0) position.z += 65536.0;
    vec3 screen = position;
    float w = 1.0;
#else
    vec4 view = u_world_view * vec4(position, 1.0);
    vec4 clip = u_projection * view;
    float w = clip.w;
    vec3 ndc = clip.xyz / clip.w;
    vec3 screen = vec3(ndc.xy * u_viewport.xy + u_viewport.zw, ndc.z * u_depth.x + u_depth.y);
#if FOG
    v_fog = clamp((view.z + u_fog.x) * u_fog.y, 0.0, 1.0);
#endif
#endif
    // Depth 0 or 65535 (the car showroom draws with a flat depth range) lands
    // just inside the clip volume, not on its edge (the Vita clipped it).
    gl_Position = vec4((screen.x / u_target.x * 2.0 - 1.0) * w, (1.0 - screen.y / u_target.y * 2.0) * w,
                       (screen.z / 65535.0 * 2.0 - 1.0) * 0.99998 * w, w);
#if PSPCULL && !THROUGH
    // Test (PC only, PSPRECOMP_BURNOUT_PSP_CULL=1): the PSP's GE draws no
    // primitive with a vertex behind the eye or out of the depth range,
    // where a GPU clips it: a NaN position makes the GPU drop the triangle.
    if (w <= 0.0 || screen.z < 0.0 || screen.z > 65535.0) {
        float zero = u_depth.x * 0.0;
        gl_Position = vec4(zero / zero);
    }
#endif
#if LIT
    color = light(color, (u_world * vec4(position, 1.0)).xyz, unit((u_world * vec4(normal, 0.0)).xyz));
#endif
    v_color = color;
#if TEXTURED
    vec2 texcoord = a_texcoord * u_format.y;
#if TEXGEN == 3
    vec2 t = texcoord * u_uvscale.xy;
#elif TEXGEN == 2
    vec3 n = unit((u_world * vec4(normal, 0.0)).xyz);
    vec2 t = vec2((1.0 + dot(n, u_shade[0].xyz)) * 0.5, (1.0 + dot(n, u_shade[1].xyz)) * 0.5);
#elif TEXGEN == 1
#if SOURCE == 3
    vec3 s = normal;
#elif SOURCE == 2
    vec3 s = unit(normal);
#elif SOURCE == 1
    vec3 s = vec3(texcoord, 0.0);
#else
    vec3 s = position;
#endif
    v_texcoord = (u_texmatrix * vec4(s, 1.0)).xyz;
#else
    vec2 t = texcoord * u_uvscale.xy + u_uvscale.zw;
#endif
#if !PROJECTIVE
    v_texcoord = t * u_texmap.xy + u_texmap.zw;
#endif
#endif
}
)";

inline const char *const kVariantFragmentShader = R"(
uniform sampler2D u_texture;
uniform vec4 u_texmap;
uniform vec4 u_envcolor;
uniform vec4 u_alpha;
uniform vec4 u_fogcolor;
uniform vec4 u_blendfix;
uniform vec4 u_alphaout;
uniform vec4 u_colortest;
uniform vec4 u_colormask;
#if TEXTURED
#if PROJECTIVE
varying vec3 v_texcoord;
#else
varying vec2 v_texcoord;
#endif
#endif
varying vec4 v_color;
#if FOG
varying float v_fog;
#endif
// Colour arithmetic: half precision on the Vita (the Cg translation defines
// GXM_CG; its header maps hvec4 to half4), full precision elsewhere.
#ifndef GXM_CG
#define hvec4 vec4
#define hvec3 vec3
#define hfloat float
#endif
void main() {
    hvec4 c = hvec4(v_color);
#if TEXTURED
#if PROJECTIVE
    hvec4 t = hvec4(texture2D(u_texture, v_texcoord.xy / v_texcoord.z * u_texmap.xy + u_texmap.zw));
#else
    hvec4 t = hvec4(texture2D(u_texture, v_texcoord));
#endif
#if TCC
    hfloat ta = t.a;
#else
    hfloat ta = hfloat(1.0);
#endif
#if TEXFUNC == 0
    c = hvec4(c.rgb * t.rgb, c.a * ta);
#elif TEXFUNC == 1
#if TCC
    c = hvec4(mix(c.rgb, t.rgb, t.a), c.a);
#else
    c = hvec4(t.rgb, c.a);
#endif
#elif TEXFUNC == 2
    c = hvec4(mix(c.rgb, hvec3(u_envcolor.rgb), t.rgb), c.a * ta);
#elif TEXFUNC == 3
#if TCC
    c = t;
#else
    c = hvec4(t.rgb, c.a);
#endif
#else
    c = hvec4(min(c.rgb + t.rgb, hvec3(1.0)), c.a * ta);
#endif
#if DOUBLE
    c.rgb = min(c.rgb * hfloat(2.0), hvec3(1.0));
#endif
#endif
#if ATFAST
    // floor(a * 255 + 0.5) > r  <=>  a * 255 >= r + 0.5 (GREATER);
    // >= r  <=>  a * 255 >= r - 0.5 (GEQUAL); u_alpha.w holds that bound.
    if (c.a * 255.0 < u_alpha.w) discard;
#endif
#if FOG
    c.rgb = mix(hvec3(u_fogcolor.rgb), c.rgb, hfloat(v_fog));
#endif
#if CTEST
    bool equal_rgb = all(equal(floor(c.rgb * 255.0 + 0.5) * u_colormask.rgb, u_colortest.rgb * u_colormask.rgb));
#if CTFUNC == 0
    discard;
#elif CTFUNC == 2
    if (!equal_rgb) discard;
#else
    if (equal_rgb) discard;
#endif
#endif
#if ATEST && !ATFAST
    float a = floor(c.a * 255.0 + 0.5);
    float r = u_alpha.y;
#if ATFUNC == 0
    bool fail = true;
#elif ATFUNC == 2
    bool fail = a != r;
#elif ATFUNC == 3
    bool fail = a == r;
#elif ATFUNC == 4
    bool fail = a >= r;
#elif ATFUNC == 5
    bool fail = a > r;
#elif ATFUNC == 6
    bool fail = a <= r;
#else
    bool fail = a < r;
#endif
#if ATBLEND
    // Opaque draw: blending with a 0/1 alpha gives the alpha test's colours
    // without a discard (a punch-through object stalls the Vita's GPU).
    c.a = fail ? 0.0 : 1.0;
#else
    if (fail) discard;
#endif
#endif
#if BLENDFIX
    c.rgb *= hvec3(u_blendfix.rgb);
#endif
#if ALPHAOUT
    c.a = hfloat(u_alphaout.y);
#endif
    gl_FragColor = vec4(c);
}
)";

inline const char *const kPresentVertexShader = R"(
attribute vec2 a_position;
attribute vec2 a_texcoord;
varying vec2 v_texcoord;
void main() {
    gl_Position = vec4(a_position, 0.0, 1.0);
    v_texcoord = a_texcoord;
}
)";

// A picture with its own transparency (the Signature photo, set_photo).
inline const char *const kPhotoFragmentShader = R"(
uniform sampler2D u_texture;
varying vec2 v_texcoord;
void main() {
    gl_FragColor = texture2D(u_texture, v_texcoord);
}
)";

// The light anti-aliasing's vertex shader (2026-11-26): the four diagonal
// coordinates are varyings, so the Vita's GPU fetches all five samples before
// the fragment shader runs (a coordinate computed in the fragment shader is a
// dependent read on the PowerVR: ~4 ms a frame at 960x544).
inline const char *const kPresentLiteVertexShader = R"(
attribute vec2 a_position;
attribute vec2 a_texcoord;
varying vec2 v_texcoord;
varying vec2 v_nw;
varying vec2 v_ne;
varying vec2 v_sw;
varying vec2 v_se;
void main() {
    gl_Position = vec4(a_position, 0.0, 1.0);
    v_texcoord = a_texcoord;
    vec2 t = vec2(TEXEL_X, TEXEL_Y) * 0.5;
    v_nw = a_texcoord + vec2(-t.x, -t.y);
    v_ne = a_texcoord + vec2(t.x, -t.y);
    v_sw = a_texcoord + vec2(-t.x, t.y);
    v_se = a_texcoord + vec2(t.x, t.y);
}
)";

inline const char *const kPresentFragmentShader = R"(
uniform sampler2D u_texture;
varying vec2 v_texcoord;
#ifndef GXM_CG
#define hvec3 vec3
#define hfloat float
#endif
#if FXAA == 2
varying vec2 v_nw;
varying vec2 v_ne;
varying vec2 v_sw;
varying vec2 v_se;
#endif
void main() {
#if FXAA == 2
    // Light anti-aliasing (5 taps, no dependent reads): the four diagonal
    // samples sit half a texel away, so the bilinear unit averages 2x2
    // texels each (a 3x3 tent around the pixel). Where the local contrast is
    // high (an edge) the pixel moves toward that blur; flat areas and fine
    // texture detail of low contrast are left as they are. The coordinates
    // come from kPresentLiteVertexShader.
    // (Colour arithmetic in half precision on the Vita, as the draw shader.)
    hvec3 m = hvec3(texture2D(u_texture, v_texcoord).rgb);
    hvec3 nw = hvec3(texture2D(u_texture, v_nw).rgb);
    hvec3 ne = hvec3(texture2D(u_texture, v_ne).rgb);
    hvec3 sw = hvec3(texture2D(u_texture, v_sw).rgb);
    hvec3 se = hvec3(texture2D(u_texture, v_se).rgb);
    hvec3 w = hvec3(0.299, 0.587, 0.114);
    hfloat lnw = dot(nw, w), lne = dot(ne, w), lsw = dot(sw, w), lse = dot(se, w), lm = dot(m, w);
    hfloat lmin = min(lm, min(min(lnw, lne), min(lsw, lse)));
    hfloat lmax = max(lm, max(max(lnw, lne), max(lsw, lse)));
    hfloat edge = clamp((lmax - lmin) * hfloat(4.0) - hfloat(0.15), hfloat(0.0), hfloat(0.8));
    gl_FragColor = vec4(vec3(mix(m, (nw + ne + sw + se) * hfloat(0.25), edge)), 1.0);
#elif FXAA
    // FXAA (the console variant, 9 taps): edges found from the luma of the
    // four diagonal neighbours, blended along them.
    vec2 t = vec2(TEXEL_X, TEXEL_Y);
    vec3 nw = texture2D(u_texture, v_texcoord + vec2(-1.0, -1.0) * t).rgb;
    vec3 ne = texture2D(u_texture, v_texcoord + vec2(1.0, -1.0) * t).rgb;
    vec3 sw = texture2D(u_texture, v_texcoord + vec2(-1.0, 1.0) * t).rgb;
    vec3 se = texture2D(u_texture, v_texcoord + vec2(1.0, 1.0) * t).rgb;
    vec3 m = texture2D(u_texture, v_texcoord).rgb;
    vec3 w = vec3(0.299, 0.587, 0.114);
    float lnw = dot(nw, w), lne = dot(ne, w), lsw = dot(sw, w), lse = dot(se, w), lm = dot(m, w);
    float lmin = min(lm, min(min(lnw, lne), min(lsw, lse)));
    float lmax = max(lm, max(max(lnw, lne), max(lsw, lse)));
    vec2 dir = vec2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));
    float reduce = max((lnw + lne + lsw + lse) * (0.25 * 0.125), 1.0 / 128.0);
    float rcp_min = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * rcp_min, vec2(-8.0), vec2(8.0)) * t;
    vec3 a = 0.5 * (texture2D(u_texture, v_texcoord + dir * (1.0 / 3.0 - 0.5)).rgb +
                    texture2D(u_texture, v_texcoord + dir * (2.0 / 3.0 - 0.5)).rgb);
    vec3 b = a * 0.5 + 0.25 * (texture2D(u_texture, v_texcoord - dir * 0.5).rgb + texture2D(u_texture, v_texcoord + dir * 0.5).rgb);
    float lb = dot(b, w);
    gl_FragColor = vec4((lb < lmin || lb > lmax) ? a : b, 1.0);
#elif SHARPEN
    // Unsharp mask against the four neighbouring texels: the picture keeps
    // its edges as it is enlarged to the screen.
    vec3 c = texture2D(u_texture, v_texcoord).rgb;
    vec3 n = texture2D(u_texture, v_texcoord + vec2(TEXEL_X, 0.0)).rgb + texture2D(u_texture, v_texcoord - vec2(TEXEL_X, 0.0)).rgb +
             texture2D(u_texture, v_texcoord + vec2(0.0, TEXEL_Y)).rgb + texture2D(u_texture, v_texcoord - vec2(0.0, TEXEL_Y)).rgb;
    gl_FragColor = vec4(clamp(c + STRENGTH * (c - 0.25 * n), 0.0, 1.0), 1.0);
#else
    gl_FragColor = vec4(texture2D(u_texture, v_texcoord).rgb, 1.0);
#endif
}
)";

// Our overlay (the Bonus menu): shapes and text in screen pixels.
inline const char *const kOverlayVertexShader = R"(
attribute vec2 a_position;
attribute vec2 a_texcoord;
attribute vec4 a_color;
varying vec2 v_texcoord;
varying vec4 v_color;
void main() {
    gl_Position = vec4(a_position.x / 480.0 - 1.0, 1.0 - a_position.y / 272.0, 0.0, 1.0);
    v_texcoord = a_texcoord;
    v_color = a_color;
}
)";

inline const char *const kOverlayFragmentShader = R"(
uniform sampler2D u_texture;
varying vec2 v_texcoord;
varying vec4 v_color;
void main() {
    gl_FragColor = vec4(v_color.rgb, v_color.a * texture2D(u_texture, v_texcoord).a);
}
)";

inline std::string variant_defines(std::uint32_t key) {
    const auto bits = [&](int at, int width) { return (key >> at) & ((1u << width) - 1u); };
    const std::pair<const char *, std::uint32_t> defines[]{
        {"THROUGH", bits(0, 1)},    {"LIT", bits(1, 1)},     {"TEXGEN", bits(2, 2)},  {"SOURCE", bits(4, 2)},
        {"COLFMT", bits(6, 3)},     {"FOG", bits(9, 1)},     {"TEXTURED", bits(10, 1)}, {"TEXFUNC", bits(11, 3)},
        {"TCC", bits(14, 1)},       {"DOUBLE", bits(15, 1)}, {"PROJECTIVE", bits(16, 1)}, {"ATEST", bits(17, 1)},
        {"ATFUNC", bits(18, 3)},    {"BLENDFIX", bits(21, 1)}, {"ALPHAOUT", bits(22, 1)}, {"CTEST", bits(23, 1)},
        {"CTFUNC", bits(24, 2)},    {"ATBLEND", bits(26, 1)},
        {"ATFAST", bits(27, 1)},    {"SKIN", bits(28, 1)}};
    std::string text;
    for (const auto &[name, value] : defines) text += "#define " + std::string(name) + " " + std::to_string(value) + "\n";
#if !defined(__vita__)
    static const bool psp_cull = std::getenv("PSPRECOMP_BURNOUT_PSP_CULL") != nullptr;
    if (psp_cull) text += "#define PSPCULL 1\n";
#endif
    return text;
}

// Variants the races use, compiled while the game boots rather than on
// first use in a race (each costs the Vita's shader compiler a moment).
inline constexpr std::uint32_t kKnownVariants[]{
    0x000000u, 0x000001u, 0x000002u, 0x000340u, 0x00040Du, 0x004400u, 0x00440Du, 0x004740u,
    0x005C00u, 0x005C02u, 0x00C602u, 0x01C626u, 0x024400u, 0x1A0000u, 0x1A4400u, 0x1A4540u,
    0x1A4740u, 0x1E440Du, 0x1E4540u, 0x21C626u, 0x62C602u, 0x7AC602u, 0x380040Du, 0x404740u, 0x005E00u, 0x000200u,
    // Met in free play on the US tracks (gl-47 log, 0.6-1.7 s each mid-race).
    0x605C00u, 0x600000u, 0x605C02u, 0x600002u, 0x7EC602u, 0x1E4400u, 0x7E5C00u, 0x7E0000u,
    // Compiled mid-race by 0.0.1 on a fresh install (a 5.4 s freeze at the
    // start of the first race, shader_variants.txt of the test console).
    0x60C602u, 0x41A4740u, 0x81A4740u, 0x81A4400u, 0x81E4540u, 0x81E440Du, 0x87AC602u, 0x004540u, 0x81E4400u, 0x81A4540u,
    0x87E5C00u,  // Waterfront, 0.0.2 test
    // Native cars (SKIN, tex137): 4 compiled mid-race at Silver Lake by
    // 0.0.83-gxm1 (2.6 s each, freezes the player felt), the other 4 the
    // same car keys with the bones in the shader.
    0x1000C602u, 0x1021C626u, 0x1060C602u, 0x187AC602u, 0x1001C626u, 0x1062C602u, 0x107AC602u, 0x107EC602u,
    // Compiled mid-race at Silver Lake by 0.0.83-gxm25 (a 10.4 s freeze, the
    // player's car invisible meanwhile).
    0x183AC602u};

}  // namespace burnout::gl::shaders
