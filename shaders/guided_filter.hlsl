cbuffer EdgeParams : register(b0) {
    float2 texel_size;       /* 1.0 / src_width, 1.0 / src_height */
    float2 mask_texel_size;  /* 1.0 / mask_width, 1.0 / mask_height */
    int guided_radius;
    float guided_eps;
    float erode_dilate_px;
    float feather_px;
    float temporal_smooth;
    int has_prev_alpha;
    int has_mask;
    float _pad0;
};

Texture2D<float4> tex_src       : register(t0);
Texture2D<float>  tex_mask_cur  : register(t1);
Texture2D<float>  tex_mask_prev : register(t2);
SamplerState      samp_linear   : register(s0);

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

float luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float PSMain(VSOut inp) : SV_Target {
    if (has_mask == 0) {
        return 1.0;
    }

    float center_m = tex_mask_cur.SampleLevel(samp_linear, inp.uv, 0).r;
    float center_l = luma(tex_src.SampleLevel(samp_linear, inp.uv, 0).rgb);

    /* Fast strided guided filter window for real-time 4K preview */
    int r = clamp(guided_radius, 0, 12);
    float alpha = center_m;
    if (r > 0) {
        int step = (r > 4) ? 2 : 1;
        float sum_I = 0.0, sum_P = 0.0, sum_II = 0.0, sum_IP = 0.0;
        float count = 0.0;
        for (int dy = -r; dy <= r; dy += step) {
            for (int dx = -r; dx <= r; dx += step) {
                float2 off = float2((float)dx, (float)dy) * texel_size;
                float2 uv = saturate(inp.uv + off);
                float I = luma(tex_src.SampleLevel(samp_linear, uv, 0).rgb);
                float P = tex_mask_cur.SampleLevel(samp_linear, uv, 0).r;
                sum_I  += I;
                sum_P  += P;
                sum_II += I * I;
                sum_IP += I * P;
                count  += 1.0;
            }
        }
        float mean_I  = sum_I / count;
        float mean_P  = sum_P / count;
        float mean_II = sum_II / count;
        float mean_IP = sum_IP / count;
        float var_I   = max(0.0, mean_II - mean_I * mean_I);
        float cov_IP  = mean_IP - mean_I * mean_P;
        float a = cov_IP / (var_I + max(guided_eps, 0.0001));
        float b = mean_P - a * mean_I;
        alpha = saturate(a * center_l + b);
    }

    /* Erode / dilate threshold + feather */
    if (abs(erode_dilate_px) > 0.05 || feather_px > 0.25) {
        float rad = max(abs(erode_dilate_px), feather_px);
        float sum_f = 0.0;
        float w_sum = 0.0;
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                float2 uv = saturate(inp.uv + float2((float)dx, (float)dy) * rad * 0.5 * texel_size);
                float w = 1.0 / (1.0 + (float)(dx * dx + dy * dy));
                sum_f += tex_mask_cur.SampleLevel(samp_linear, uv, 0).r * w;
                w_sum += w;
            }
        }
        float smooth_m = sum_f / w_sum;
        float bias = clamp(-erode_dilate_px * 0.04, -0.4, 0.4);
        float soft = saturate((smooth_m - (0.5 + bias)) * (1.0 / max(0.15, feather_px * 0.08)) + 0.5);
        alpha = lerp(alpha, soft, saturate(0.35 + feather_px * 0.04));
    }

    if (has_prev_alpha != 0 && temporal_smooth > 0.01) {
        float prev_a = tex_mask_prev.SampleLevel(samp_linear, inp.uv, 0).r;
        if (abs(alpha - prev_a) < 0.35) {
            alpha = lerp(alpha, prev_a, saturate(temporal_smooth));
        }
    }

    return saturate(alpha);
}
