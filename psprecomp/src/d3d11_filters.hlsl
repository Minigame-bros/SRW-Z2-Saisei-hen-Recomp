Texture2D tex : register(t0);
SamplerState samp_point  : register(s0);
SamplerState samp_linear : register(s1);

cbuffer FilterParams : register(b0) {
    float2 tex_size;  /* 480, 272 */
    float2 out_size;  /* viewport w, h */
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

static float luma(float3 c) {
    return dot(c, float3(0.299, 0.587, 0.114));
}

/* 0: Sharp Bilinear (integer pre-scale + linear edge anti-aliasing) */
float4 ps_sharp(PSIn i) : SV_Target {
    float2 p = i.uv * tex_size;
    float2 pf = floor(p);
    float2 f = p - pf - 0.5;
    float2 scale = max(out_size / tex_size, 1.0);
    float2 sf = clamp(f * scale, -0.5, 0.5);
    float2 uv_sharp = (pf + 0.5 + sf) / tex_size;
    return tex.Sample(samp_linear, uv_sharp);
}

/* 1: Nearest-neighbor */
float4 ps_nearest(PSIn i) : SV_Target {
    return tex.Sample(samp_point, i.uv);
}

/* 2: Standard Bilinear */
float4 ps_bilinear(PSIn i) : SV_Target {
    return tex.Sample(samp_linear, i.uv);
}

/* 3: Edge-directed pixel art upscaler (xBR-style directional smoothing) */
float4 ps_xbrz(PSIn i) : SV_Target {
    float2 inv = 1.0 / tex_size;
    float2 p = i.uv * tex_size;
    float2 fp = frac(p) - 0.5;
    float2 tc = (floor(p) + 0.5) * inv;

    float3 C  = tex.Sample(samp_point, tc).rgb;
    float3 N  = tex.Sample(samp_point, tc + float2( 0, -1) * inv).rgb;
    float3 S  = tex.Sample(samp_point, tc + float2( 0,  1) * inv).rgb;
    float3 W  = tex.Sample(samp_point, tc + float2(-1,  0) * inv).rgb;
    float3 E  = tex.Sample(samp_point, tc + float2( 1,  0) * inv).rgb;
    float3 NW = tex.Sample(samp_point, tc + float2(-1, -1) * inv).rgb;
    float3 NE = tex.Sample(samp_point, tc + float2( 1, -1) * inv).rgb;
    float3 SW = tex.Sample(samp_point, tc + float2(-1,  1) * inv).rgb;
    float3 SE = tex.Sample(samp_point, tc + float2( 1,  1) * inv).rgb;

    float c  = luma(C);
    float n  = luma(N),  s  = luma(S),  w  = luma(W),  e  = luma(E);
    float nw = luma(NW), ne = luma(NE), sw = luma(SW), se = luma(SE);

    /* Quadrant-local neighbors relative to subpixel (fp.x, fp.y) */
    float sx = fp.x >= 0.0 ? 1.0 : -1.0;
    float sy = fp.y >= 0.0 ? 1.0 : -1.0;
    float2 qf = abs(fp);

    float3 H  = sx > 0.0 ? E : W;
    float3 V  = sy > 0.0 ? S : N;
    float3 D  = (sx > 0.0) ? (sy > 0.0 ? SE : NE) : (sy > 0.0 ? SW : NW);
    float3 H2 = sx > 0.0 ? W : E;
    float3 V2 = sy > 0.0 ? N : S;

    float h  = luma(H),  v  = luma(V),  d  = luma(D);
    float h2 = luma(H2), v2 = luma(V2);

    /* Edge weights: blend C toward H/V when H and V form a diagonal corner */
    float eq_hv  = saturate(1.0 - abs(h - v) * 6.0);
    float diff_c = saturate((abs(c - h) + abs(c - v)) * 3.0 - 0.15);
    float same_d = saturate(1.0 - abs(d - c) * 5.0);
    float cont_diag = saturate((abs(h - h2) + abs(v - v2)) * 2.5);

    float corner = eq_hv * diff_c * cont_diag * (1.0 - same_d * 0.6);

    float2 scale = max(out_size / tex_size, 1.0);
    float aa = 1.0 / max(scale.x, 1.0);
    float diag_dist = qf.x + qf.y - 0.5;
    float blend = corner * smoothstep(-aa, aa, diag_dist);

    float3 edge_col = 0.5 * (H + V);
    /* Subtle sharp-bilinear anti-aliasing on non-diagonal edges */
    float2 sf = clamp(fp * scale, -0.5, 0.5);
    float3 sb = tex.Sample(samp_linear, (floor(p) + 0.5 + sf) * inv).rgb;
    float3 out_col = lerp(sb, edge_col, blend * 0.85);
    return float4(out_col, 1.0);
}

/* 4: Lanczos2 + Contrast Adaptive Sharpening (FSR-style HD crispness) */
static float lanczos2(float x) {
    if (abs(x) < 1e-4) return 1.0;
    if (abs(x) >= 2.0) return 0.0;
    float px = 3.14159265 * x;
    return (sin(px) * sin(px * 0.5)) / (px * px * 0.5);
}

float4 ps_fsr(PSIn i) : SV_Target {
    float2 inv = 1.0 / tex_size;
    float2 p = i.uv * tex_size - 0.5;
    float2 fp = floor(p);
    float2 f = p - fp;

    float3 col = 0.0;
    float wsum = 0.0;
    float3 cmin = 1.0, cmax = 0.0;

    [unroll]
    for (int y = -1; y <= 2; y++) {
        float wy = lanczos2((float)y - f.y);
        [unroll]
        for (int x = -1; x <= 2; x++) {
            float wx = lanczos2((float)x - f.x);
            float w = wx * wy;
            float3 s = tex.Sample(samp_point, (fp + float2(x, y) + 0.5) * inv).rgb;
            col += s * w;
            wsum += w;
            if (x >= 0 && x <= 1 && y >= 0 && y <= 1) {
                cmin = min(cmin, s);
                cmax = max(cmax, s);
            }
        }
    }
    col = clamp(col / max(wsum, 1e-4), cmin, cmax);

    /* RCAS-style local contrast sharpening */
    float3 N = tex.Sample(samp_linear, i.uv + float2( 0, -1) * inv * 0.5).rgb;
    float3 S = tex.Sample(samp_linear, i.uv + float2( 0,  1) * inv * 0.5).rgb;
    float3 W = tex.Sample(samp_linear, i.uv + float2(-1,  0) * inv * 0.5).rgb;
    float3 E = tex.Sample(samp_linear, i.uv + float2( 1,  0) * inv * 0.5).rgb;
    float3 ring = 0.25 * (N + S + W + E);
    float3 sharp = col + (col - ring) * 0.35;
    return float4(saturate(sharp), 1.0);
}
