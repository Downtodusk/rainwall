// Hand-written shaders for sokol_gfx: GLSL 410 (desktop GL, used by the
// Linux test harness) and HLSL 4.0 (D3D11, the Windows build). Metal comes
// with the macOS port.
//
// Coordinate conventions shared by both backends:
// - sprite positions are device pixels, y down; the vertex shader maps them
//   to clip space with y up.
// - v_tc in the composite shader is top-down (0,0 = top-left), like the
//   original texCoord(). Image textures have v = 0 at the top row in both GL
//   and D3D11. Render targets differ (GL stores them bottom-up), so the
//   water map lookup flips y on GL via fs_params[3].z.
#pragma once
#include "sokol_gfx.h"

enum { SPRITE_MODE_DROP = 0, SPRITE_MODE_ELLIPSE = 1, SPRITE_MODE_SOLID = 2 };

// composite textures, in bind-slot order
enum {
    TEX_WATER_DROPS, TEX_WATER_DROPLETS,
    TEX_FG_A, TEX_BG_A, TEX_FG_B, TEX_BG_B, TEX_FG_FLASH, TEX_BG_FLASH,
    TEX_COMPOSITE_COUNT
};

typedef struct sprite_vs_params { float p[4]; } sprite_vs_params;   // 2/w, 2/h, mode, 0
typedef struct composite_fs_params { float p[4][4]; } composite_fs_params;

// ------------------------------------------------------------------ GLSL ---
static const char* sprite_vs_glsl =
    "#version 410\n"
    "uniform vec4 vs_params[1];\n"
    "layout(location=0) in vec2 a_pos;\n"
    "layout(location=1) in vec4 a_rect;\n"
    "layout(location=2) in float a_param;\n"
    "out vec2 v_uv;\n"
    "out float v_param;\n"
    "out float v_mode;\n"
    "void main() {\n"
    "  vec2 p = a_rect.xy + a_pos * a_rect.zw;\n"
    "  gl_Position = vec4(p.x * vs_params[0].x - 1.0, 1.0 - p.y * vs_params[0].y, 0.0, 1.0);\n"
    "  v_uv = a_pos;\n"
    "  v_param = a_param;\n"
    "  v_mode = vs_params[0].z;\n"
    "}\n";

static const char* sprite_fs_glsl =
    "#version 410\n"
    "uniform sampler2D drop_color;\n"
    "uniform sampler2D drop_alpha;\n"
    "in vec2 v_uv;\n"
    "in float v_param;\n"
    "in float v_mode;\n"
    "layout(location=0) out vec4 frag_color;\n"
    "void main() {\n"
    "  if (v_mode < 0.5) {\n"
    "    vec4 c = texture(drop_color, v_uv);\n"
    "    float a = texture(drop_alpha, v_uv).a;\n"
    "    float b = 1.0 - (1.0 - c.b) * (1.0 - v_param);\n"  // canvas 'screen' with (0,0,n)
    "    frag_color = vec4(vec3(c.r, c.g, b) * a, a);\n"     // premultiplied
    "  } else if (v_mode < 1.5) {\n"
    "    float d = length(v_uv * 2.0 - 1.0);\n"
    "    frag_color = vec4(0.0, 0.0, 0.0, clamp((1.0 - d) * 64.0, 0.0, 1.0));\n"
    "  } else {\n"
    "    frag_color = vec4(0.0, 0.0, 0.0, v_param);\n"
    "  }\n"
    "}\n";

static const char* composite_vs_glsl =
    "#version 410\n"
    "layout(location=0) in vec2 a_pos;\n"
    "out vec2 v_tc;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_pos.x * 2.0 - 1.0, 1.0 - a_pos.y * 2.0, 0.0, 1.0);\n"
    "  v_tc = a_pos;\n"
    "}\n";

#define COMPOSITE_FS_BODY \
    "vec2 pixel() { return 1.0 / P0.xy; }\n" \
    "vec2 par(float v) { return P0.zw * pixel() * v; }\n" \
    "vec2 scaled_tc(vec2 tc) {\n" \
    "  float ratio = P0.x / P0.y;\n" \
    "  vec2 scale = vec2(1.0, 1.0); vec2 offset = vec2(0.0, 0.0);\n" \
    "  float rd = ratio - P1.z;\n" \
    "  if (rd >= 0.0) { scale.y = 1.0 + rd; offset.y = rd / 2.0; }\n" \
    "  else { scale.x = 1.0 - rd; offset.x = -rd / 2.0; }\n" \
    "  return (tc + offset) / scale;\n" \
    "}\n" \
    "vec4 water(vec2 uv) {\n" \
    "  if (P3.z > 0.5) uv.y = 1.0 - uv.y;\n" \
    "  vec4 a = SAMPLE(water_drops, uv);\n" \
    "  vec4 b = SAMPLE(water_droplets, uv);\n" \
    "  vec4 p = a + b * (1.0 - a.a);\n" \
    "  return vec4(p.rgb / max(p.a, 0.00001), p.a);\n" \
    "}\n" \
    "vec4 fg_water(vec2 tc) {\n" \
    "  float p2 = P1.x * 2.0;\n" \
    "  vec2 scale = (P0.xy + vec2(p2, p2)) / P0.xy;\n" \
    "  vec2 stc = tc / scale;\n" \
    "  vec2 offset = (1.0 - 1.0 / scale) / 2.0;\n" \
    "  return water(stc + offset + par(P1.x));\n" \
    "}\n" \
    "vec4 sample_bg(vec2 uv) {\n" \
    "  vec4 c = SAMPLE(bg_a, uv);\n" \
    "  if (P3.x > 0.0) c = mix(c, SAMPLE(bg_b, uv), P3.x);\n" \
    "  if (P3.y > 0.0) c = mix(c, SAMPLE(bg_flash, uv), P3.y);\n" \
    "  return c;\n" \
    "}\n" \
    "vec4 sample_fg(vec2 uv) {\n" \
    "  vec4 c = SAMPLE(fg_a, uv);\n" \
    "  if (P3.x > 0.0) c = mix(c, SAMPLE(fg_b, uv), P3.x);\n" \
    "  if (P3.y > 0.0) c = mix(c, SAMPLE(fg_flash, uv), P3.y);\n" \
    "  return c;\n" \
    "}\n" \
    "vec4 shade(vec2 tc) {\n" \
    "  vec2 stc = scaled_tc(tc);\n" \
    "  vec4 bg = sample_bg(stc + par(P1.y));\n" \
    "  vec4 cur = fg_water(tc);\n" \
    "  float d = cur.b;\n" \
    "  float a = clamp(cur.a * P2.z - P2.w, 0.0, 1.0);\n" \
    "  vec2 refraction = (vec2(cur.g, cur.r) - 0.5) * 2.0;\n" \
    "  vec2 rpos = stc + pixel() * refraction * (P1.w + d * P2.x) + par(P1.y - P1.x);\n" \
    "  vec4 tex = sample_fg(rpos);\n" \
    "  return vec4(mix(bg.rgb, tex.rgb * P2.y, a), 1.0);\n" \
    "}\n"

static const char* composite_fs_glsl =
    "#version 410\n"
    "uniform vec4 fs_params[4];\n"
    "#define P0 fs_params[0]\n"   // resolution.xy, parallax.xy
    "#define P1 fs_params[1]\n"   // parallaxFg, parallaxBg, textureRatio, minRefraction
    "#define P2 fs_params[2]\n"   // refractionDelta, brightness, alphaMultiply, alphaSubtract
    "#define P3 fs_params[3]\n"   // weatherBlend, flash, flipWaterY, 0
    "#define SAMPLE(t, uv) textureLod(t, uv, 0.0)\n"
    "uniform sampler2D water_drops;\n"
    "uniform sampler2D water_droplets;\n"
    "uniform sampler2D fg_a;\n"
    "uniform sampler2D bg_a;\n"
    "uniform sampler2D fg_b;\n"
    "uniform sampler2D bg_b;\n"
    "uniform sampler2D fg_flash;\n"
    "uniform sampler2D bg_flash;\n"
    "in vec2 v_tc;\n"
    "layout(location=0) out vec4 frag_color;\n"
    COMPOSITE_FS_BODY
    "void main() { frag_color = shade(v_tc); }\n";

// ------------------------------------------------------------------ HLSL ---
static const char* sprite_vs_hlsl =
    "cbuffer params : register(b0) { float4 vs_params[1]; };\n"
    "struct vs_in { float2 pos : TEXCOORD0; float4 rect : TEXCOORD1; float param : TEXCOORD2; };\n"
    "struct vs_out { float2 uv : TEXCOORD0; float param : TEXCOORD1; float mode : TEXCOORD2; float4 pos : SV_Position; };\n"
    "vs_out main(vs_in i) {\n"
    "  vs_out o;\n"
    "  float2 p = i.rect.xy + i.pos * i.rect.zw;\n"
    "  o.pos = float4(p.x * vs_params[0].x - 1.0, 1.0 - p.y * vs_params[0].y, 0.0, 1.0);\n"
    "  o.uv = i.pos;\n"
    "  o.param = i.param;\n"
    "  o.mode = vs_params[0].z;\n"
    "  return o;\n"
    "}\n";

static const char* sprite_fs_hlsl =
    "Texture2D<float4> drop_color : register(t0);\n"
    "Texture2D<float4> drop_alpha : register(t1);\n"
    "SamplerState smp : register(s0);\n"
    "float4 main(float2 uv : TEXCOORD0, float param : TEXCOORD1, float mode : TEXCOORD2) : SV_Target0 {\n"
    "  if (mode < 0.5) {\n"
    "    float4 c = drop_color.Sample(smp, uv);\n"
    "    float a = drop_alpha.Sample(smp, uv).a;\n"
    "    float b = 1.0 - (1.0 - c.b) * (1.0 - param);\n"
    "    return float4(float3(c.r, c.g, b) * a, a);\n"
    "  } else if (mode < 1.5) {\n"
    "    float d = length(uv * 2.0 - 1.0);\n"
    "    return float4(0.0, 0.0, 0.0, saturate((1.0 - d) * 64.0));\n"
    "  }\n"
    "  return float4(0.0, 0.0, 0.0, param);\n"
    "}\n";

static const char* composite_vs_hlsl =
    "struct vs_out { float2 tc : TEXCOORD0; float4 pos : SV_Position; };\n"
    "vs_out main(float2 pos : TEXCOORD0) {\n"
    "  vs_out o;\n"
    "  o.pos = float4(pos.x * 2.0 - 1.0, 1.0 - pos.y * 2.0, 0.0, 1.0);\n"
    "  o.tc = pos;\n"
    "  return o;\n"
    "}\n";

static const char* composite_fs_hlsl =
    "cbuffer params : register(b0) { float4 fs_params[4]; };\n"
    "#define P0 fs_params[0]\n"
    "#define P1 fs_params[1]\n"
    "#define P2 fs_params[2]\n"
    "#define P3 fs_params[3]\n"
    "#define vec2 float2\n"
    "#define vec3 float3\n"
    "#define vec4 float4\n"
    "#define mix lerp\n"
    "#define SAMPLE(t, uv) t.SampleLevel(smp, uv, 0.0)\n"
    "Texture2D<float4> water_drops : register(t0);\n"
    "Texture2D<float4> water_droplets : register(t1);\n"
    "Texture2D<float4> fg_a : register(t2);\n"
    "Texture2D<float4> bg_a : register(t3);\n"
    "Texture2D<float4> fg_b : register(t4);\n"
    "Texture2D<float4> bg_b : register(t5);\n"
    "Texture2D<float4> fg_flash : register(t6);\n"
    "Texture2D<float4> bg_flash : register(t7);\n"
    "SamplerState smp : register(s0);\n"
    COMPOSITE_FS_BODY
    "float4 main(float2 tc : TEXCOORD0) : SV_Target0 { return shade(tc); }\n";

// -------------------------------------------------------------- descriptors ---
static inline bool shader_backend_is_d3d11(void) { return sg_query_backend() == SG_BACKEND_D3D11; }

static inline sg_shader make_sprite_shader(void) {
    const bool d3d = shader_backend_is_d3d11();
    sg_shader_desc d = {0};
    d.label = "sprite";
    d.vertex_func.source = d3d ? sprite_vs_hlsl : sprite_vs_glsl;
    d.fragment_func.source = d3d ? sprite_fs_hlsl : sprite_fs_glsl;
    const char* attr_names[3] = { "a_pos", "a_rect", "a_param" };
    for (int i = 0; i < 3; i++) {
        d.attrs[i].base_type = SG_SHADERATTRBASETYPE_FLOAT;
        d.attrs[i].glsl_name = attr_names[i];
        d.attrs[i].hlsl_sem_name = "TEXCOORD";
        d.attrs[i].hlsl_sem_index = (uint8_t)i;
    }
    d.uniform_blocks[0].stage = SG_SHADERSTAGE_VERTEX;
    d.uniform_blocks[0].size = sizeof(sprite_vs_params);
    d.uniform_blocks[0].hlsl_register_b_n = 0;
    d.uniform_blocks[0].layout = SG_UNIFORMLAYOUT_STD140;
    d.uniform_blocks[0].glsl_uniforms[0].type = SG_UNIFORMTYPE_FLOAT4;
    d.uniform_blocks[0].glsl_uniforms[0].array_count = 1;
    d.uniform_blocks[0].glsl_uniforms[0].glsl_name = "vs_params";
    const char* tex_names[2] = { "drop_color", "drop_alpha" };
    for (int i = 0; i < 2; i++) {
        d.views[i].texture.stage = SG_SHADERSTAGE_FRAGMENT;
        d.views[i].texture.image_type = SG_IMAGETYPE_2D;
        d.views[i].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
        d.views[i].texture.hlsl_register_t_n = (uint8_t)i;
        d.texture_sampler_pairs[i].stage = SG_SHADERSTAGE_FRAGMENT;
        d.texture_sampler_pairs[i].view_slot = (uint8_t)i;
        d.texture_sampler_pairs[i].sampler_slot = 0;
        d.texture_sampler_pairs[i].glsl_name = tex_names[i];
    }
    d.samplers[0].stage = SG_SHADERSTAGE_FRAGMENT;
    d.samplers[0].sampler_type = SG_SAMPLERTYPE_FILTERING;
    d.samplers[0].hlsl_register_s_n = 0;
    return sg_make_shader(&d);
}

static inline sg_shader make_composite_shader(void) {
    const bool d3d = shader_backend_is_d3d11();
    sg_shader_desc d = {0};
    d.label = "composite";
    d.vertex_func.source = d3d ? composite_vs_hlsl : composite_vs_glsl;
    d.fragment_func.source = d3d ? composite_fs_hlsl : composite_fs_glsl;
    d.attrs[0].base_type = SG_SHADERATTRBASETYPE_FLOAT;
    d.attrs[0].glsl_name = "a_pos";
    d.attrs[0].hlsl_sem_name = "TEXCOORD";
    d.attrs[0].hlsl_sem_index = 0;
    d.uniform_blocks[0].stage = SG_SHADERSTAGE_FRAGMENT;
    d.uniform_blocks[0].size = sizeof(composite_fs_params);
    d.uniform_blocks[0].hlsl_register_b_n = 0;
    d.uniform_blocks[0].layout = SG_UNIFORMLAYOUT_STD140;
    d.uniform_blocks[0].glsl_uniforms[0].type = SG_UNIFORMTYPE_FLOAT4;
    d.uniform_blocks[0].glsl_uniforms[0].array_count = 4;
    d.uniform_blocks[0].glsl_uniforms[0].glsl_name = "fs_params";
    const char* tex_names[TEX_COMPOSITE_COUNT] = {
        "water_drops", "water_droplets", "fg_a", "bg_a", "fg_b", "bg_b", "fg_flash", "bg_flash"
    };
    for (int i = 0; i < TEX_COMPOSITE_COUNT; i++) {
        d.views[i].texture.stage = SG_SHADERSTAGE_FRAGMENT;
        d.views[i].texture.image_type = SG_IMAGETYPE_2D;
        d.views[i].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
        d.views[i].texture.hlsl_register_t_n = (uint8_t)i;
        d.texture_sampler_pairs[i].stage = SG_SHADERSTAGE_FRAGMENT;
        d.texture_sampler_pairs[i].view_slot = (uint8_t)i;
        d.texture_sampler_pairs[i].sampler_slot = 0;
        d.texture_sampler_pairs[i].glsl_name = tex_names[i];
    }
    d.samplers[0].stage = SG_SHADERSTAGE_FRAGMENT;
    d.samplers[0].sampler_type = SG_SAMPLERTYPE_FILTERING;
    d.samplers[0].hlsl_register_s_n = 0;
    return sg_make_shader(&d);
}
