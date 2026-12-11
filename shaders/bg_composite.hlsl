cbuffer CompositeParams : register(b0) {
    float4 solid_rgba;
    float4 overlay_tint_rgba;
    float2 src_size;
    float2 bg_size;
    float2 texel_size;
    int bg_mode;         /* 0=Transparent, 1=Solid, 2=Blur, 3=Media, 4=Invert */
    int media_fit;       /* 0=Cover, 1=Contain, 2=Stretch */
    int view_mode;       /* 0=Composite, 1=Alpha B&W, 2=Mask Tint, 3=Split Wipe */
    int invert_mask;
    float blur_radius;
    float bg_desaturate;
    float bg_dim;
    float despill_strength;
    float split_pos;     /* [0..1] horizontal divider for Split Wipe */
    int has_bg_media;
    int export_alpha;
    float _pad1;
};

Texture2D<float4> tex_src      : register(t0);
Texture2D<float>  tex_alpha    : register(t1);
Texture2D<float4> tex_bg_media : register(t2);
SamplerState      samp_linear  : register(s0);

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

float3 sample_blur_bg(float2 uv) {
    if (blur_radius <= 0.5) {
        return tex_src.SampleLevel(samp_linear, uv, 0).rgb;
    }
    static const float2 taps[12] = {
        float2(-0.326, -0.405), float2(-0.840, -0.073), float2(-0.695,  0.457),
        float2(-0.203,  0.620), float2( 0.962, -0.194), float2( 0.473, -0.480),
        float2( 0.519,  0.767), float2( 0.185, -0.893), float2( 0.507,  0.064),
        float2( 0.896,  0.412), float2(-0.321, -0.932), float2(-0.791, -0.597)
    };
    float3 acc = tex_src.SampleLevel(samp_linear, uv, 0).rgb;
    float2 step_uv = blur_radius * texel_size;
    for (int i = 0; i < 12; ++i) {
        acc += tex_src.SampleLevel(samp_linear, saturate(uv + taps[i] * step_uv), 0).rgb;
    }
    return acc / 13.0;
}

float3 sample_custom_media(float2 uv) {
    if (has_bg_media == 0 || bg_size.x <= 1.0 || bg_size.y <= 1.0) {
        return float3(0.05, 0.06, 0.08);
    }
    float2 muv = uv;
    if (media_fit != 2) {
        float sar = src_size.x / max(1.0, src_size.y);
        float bar = bg_size.x / max(1.0, bg_size.y);
        if (media_fit == 0) { /* Cover */
            if (bar > sar) muv.x = (uv.x - 0.5) * (sar / bar) + 0.5;
            else           muv.y = (uv.y - 0.5) * (bar / sar) + 0.5;
        } else { /* Contain */
            if (bar > sar) muv.y = (uv.y - 0.5) * (bar / sar) + 0.5;
            else           muv.x = (uv.x - 0.5) * (sar / bar) + 0.5;
            if (muv.x < 0.0 || muv.x > 1.0 || muv.y < 0.0 || muv.y > 1.0) {
                return float3(0.0, 0.0, 0.0);
            }
        }
    }
    return tex_bg_media.SampleLevel(samp_linear, saturate(muv), 0).rgb;
}

float3 screen_checkerboard(float2 screen_px) {
    int2 cell = int2(floor(screen_px / 16.0));
    int parity = (cell.x + cell.y) & 1;
    float3 tile_a = float3(24.0 / 255.0, 28.0 / 255.0, 34.0 / 255.0);  /* #181C22 */
    float3 tile_b = float3(33.0 / 255.0, 39.0 / 255.0, 48.0 / 255.0);  /* #212730 */
    return (parity == 0) ? tile_a : tile_b;
}

float4 PSMain(VSOut inp) : SV_Target {
    float3 fg = tex_src.SampleLevel(samp_linear, inp.uv, 0).rgb;
    float a = tex_alpha.SampleLevel(samp_linear, inp.uv, 0).r;
    if (invert_mask != 0 || bg_mode == 4) {
        a = 1.0 - a;
    }

    /* Split wipe: left shows original source, right shows processed composite */
    if (view_mode == 3 && inp.uv.x < split_pos) {
        return float4(fg, 1.0);
    }
    if (view_mode == 3 && abs(inp.uv.x - split_pos) < texel_size.x * 2.0) {
        return float4(0.133, 0.827, 0.933, 1.0); /* #22D3EE divider */
    }

    if (view_mode == 1) {
        return float4(a, a, a, 1.0);
    }

    if (view_mode == 2) {
        /* Subject overlay tint + edge contour highlight */
        float ax = tex_alpha.SampleLevel(samp_linear, inp.uv + float2(texel_size.x * 2.0, 0.0), 0).r;
        float ay = tex_alpha.SampleLevel(samp_linear, inp.uv + float2(0.0, texel_size.y * 2.0), 0).r;
        float edge = saturate(abs(a - ax) + abs(a - ay)) * 3.0;
        float3 tinted = lerp(fg * 0.55, lerp(fg, overlay_tint_rgba.rgb, 0.40), a);
        tinted = lerp(tinted, overlay_tint_rgba.rgb, saturate(edge));
        return float4(tinted, 1.0);
    }

    /* Color despill on semi-transparent edges */
    if (despill_strength > 0.01 && a > 0.02 && a < 0.98) {
        float avg_rb = 0.5 * (fg.r + fg.b);
        if (fg.g > avg_rb) {
            fg.g -= (fg.g - avg_rb) * despill_strength * (1.0 - a);
        }
    }

    if (export_alpha != 0 && bg_mode == 0) {
        return float4(fg, a);
    }
    if (export_alpha != 0 && bg_mode == 4) {
        return float4(fg * a, a);
    }

    float3 bg_rgb = screen_checkerboard(inp.pos.xy);
    if (bg_mode == 1) {
        bg_rgb = solid_rgba.rgb;
    } else if (bg_mode == 2) {
        bg_rgb = sample_blur_bg(inp.uv);
        if (bg_desaturate > 0.01) {
            float l = dot(bg_rgb, float3(0.2126, 0.7152, 0.0722));
            bg_rgb = lerp(bg_rgb, float3(l, l, l), saturate(bg_desaturate));
        }
        bg_rgb *= (1.0 - saturate(bg_dim));
    } else if (bg_mode == 3) {
        bg_rgb = sample_custom_media(inp.uv);
    }

    float3 out_rgb = lerp(bg_rgb, fg, a);
    return float4(out_rgb, 1.0);
}
