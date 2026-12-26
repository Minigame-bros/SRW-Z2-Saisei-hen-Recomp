/* PSP GE Hardware Backend Shaders (D3D11, vs_4_0 / ps_4_0) */

cbuffer GeParams : register(b0) {
    float4 tex_info;    /* xy = inv_tex_size (1/w, 1/h), z = tex_enable, w = clear_mode */
    uint4  tex_cfg;     /* x = tex_func (0..4), y = tex_alpha, z = tex_double, w = absdiff_blend */
    float4 tex_env;     /* rgb = TEC color, a = 1 */
    uint4  atest_cfg;   /* x = enable, y = func (0..7), z = ref (0..255), w = mask (0..255) */
    uint4  ctest_cfg;   /* x = enable, y = func (0..3), z = ref (24-bit), w = mask (24-bit) */
};

Texture2D    ge_tex     : register(t0);
Texture2D    ge_dst_tex : register(t1);
SamplerState ge_samp    : register(s0);

struct VSIn {
    float2 pos   : POSITION;   /* screen pixels: x in 0..480, y in 0..272 */
    float  z     : DEPTH0;     /* 0..65535 */
    float4 color : COLOR0;     /* UNORM RGBA */
    float2 uv    : TEXCOORD0;  /* texels */
};

struct PSIn {
    float4 pos   : SV_Position;
    float4 color : COLOR0;
    float2 uv    : TEXCOORD0;
};

PSIn ge_vs(VSIn v) {
    PSIn o;
    /* Map 0..480 -> -1..+1, 0..272 -> +1..-1, z 0..65535 -> 0..1 */
    o.pos.x = v.pos.x * (2.0 / 480.0) - 1.0;
    o.pos.y = 1.0 - v.pos.y * (2.0 / 272.0);
    o.pos.z = saturate(v.z / 65535.0);
    o.pos.w = 1.0;
    o.color = v.color;
    o.uv    = v.uv * tex_info.xy;
    return o;
}

static bool alpha_test_pass(uint a, uint func, uint ref, uint mask) {
    uint am = a & mask;
    uint rm = ref & mask;
    if (func == 0) return false;
    if (func == 1) return true;
    if (func == 2) return am == rm;
    if (func == 3) return am != rm;
    if (func == 4) return am <  rm;
    if (func == 5) return am <= rm;
    if (func == 6) return am >  rm;
    return am >= rm;
}

static bool color_test_pass(uint3 rgb, uint func, uint ref24, uint mask24) {
    uint r_ref = (ref24      ) & 0xFFu;
    uint g_ref = (ref24 >>  8) & 0xFFu;
    uint b_ref = (ref24 >> 16) & 0xFFu;
    uint r_msk = (mask24      ) & 0xFFu;
    uint g_msk = (mask24 >>  8) & 0xFFu;
    uint b_msk = (mask24 >> 16) & 0xFFu;
    bool eq = ((rgb.r & r_msk) == (r_ref & r_msk)) &&
              ((rgb.g & g_msk) == (g_ref & g_msk)) &&
              ((rgb.b & b_msk) == (b_ref & b_msk));
    if (func == 0) return false;
    if (func == 1) return true;
    if (func == 2) return eq;
    return !eq;
}

float4 ge_ps(PSIn i) : SV_Target {
    if (tex_info.w > 0.5) {
        return i.color;
    }

    float4 c = i.color;

    if (tex_info.z > 0.5) {
        float4 t = ge_tex.Sample(ge_samp, i.uv);
        uint tf = tex_cfg.x;
        uint ta = tex_cfg.y;
        uint td = tex_cfg.z;

        float3 rgb;
        float  a;
        if (tf == 0) { /* MODULATE */
            rgb = t.rgb * c.rgb;
            a   = (ta != 0) ? (t.a * c.a) : c.a;
        } else if (tf == 1) { /* DECAL */
            if (ta != 0) {
                rgb = lerp(c.rgb, t.rgb, t.a);
            } else {
                rgb = t.rgb;
            }
            a = c.a;
        } else if (tf == 2) { /* BLEND */
            rgb = lerp(c.rgb, tex_env.rgb, t.rgb);
            a   = (ta != 0) ? (t.a * c.a) : c.a;
        } else if (tf == 3) { /* REPLACE */
            rgb = t.rgb;
            a   = (ta != 0) ? t.a : c.a;
        } else { /* ADD */
            rgb = c.rgb + t.rgb;
            a   = (ta != 0) ? (t.a * c.a) : c.a;
        }

        if (td != 0) {
            rgb *= 2.0;
        }
        c = float4(saturate(rgb), saturate(a));
    }

    if (atest_cfg.x != 0) {
        uint a8 = (uint)(saturate(c.a) * 255.0 + 0.5);
        if (!alpha_test_pass(a8, atest_cfg.y, atest_cfg.z, atest_cfg.w)) {
            discard;
        }
    }

    if (ctest_cfg.x != 0) {
        uint3 rgb8 = (uint3)(saturate(c.rgb) * 255.0 + 0.5);
        if (!color_test_pass(rgb8, ctest_cfg.y, ctest_cfg.z, ctest_cfg.w)) {
            discard;
        }
    }

    if (tex_cfg.w != 0) {
        int3 xy = int3((int2)i.pos.xy, 0);
        float4 dst = ge_dst_tex.Load(xy);
        c.rgb = abs(c.rgb - dst.rgb);
        c.a = dst.a;
    }

    return c;
}
