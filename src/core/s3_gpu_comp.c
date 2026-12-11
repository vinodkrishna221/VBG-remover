#include "s3_gpu_comp.h"
#include "s3_log.h"

#pragma warning(push, 0)
#include <d3d11.h>
#include <d3dcompiler.h>
#pragma warning(pop)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAFE_REL(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

typedef struct align_cb_edge {
    float texel_size[2];
    float mask_texel_size[2];
    int32_t guided_radius;
    float guided_eps;
    float erode_dilate_px;
    float feather_px;
    float temporal_smooth;
    int32_t has_prev_alpha;
    int32_t has_mask;
    float pad0;
} CBEdgeParams;

typedef struct align_cb_comp {
    float solid_rgba[4];
    float overlay_tint_rgba[4];
    float src_size[2];
    float bg_size[2];
    float texel_size[2];
    int32_t bg_mode;
    int32_t media_fit;
    int32_t view_mode;
    int32_t invert_mask;
    float blur_radius;
    float bg_desaturate;
    float bg_dim;
    float despill_strength;
    float split_pos;
    int32_t has_bg_media;
    int32_t export_alpha;
    float pad1;
} CBCompParams;

typedef struct align_cb_blit {
    float src_size[2];
    float out_size[2];
    int32_t aspect_mode;
    int32_t fill_transparent;
    int32_t stacked_matte;
    int32_t invert_alpha;
} CBBlitParams;

struct S3GpuComp {
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    ID3D11SamplerState *samp_linear;
    ID3D11RasterizerState *rs_nocull;
    ID3D11DepthStencilState *ds_disabled;

    ID3D11VertexShader *vs_fullscreen;
    ID3D11PixelShader *ps_guided;
    ID3D11PixelShader *ps_composite;
    ID3D11PixelShader *ps_blit;
    ID3D11Buffer *cb_edge;
    ID3D11Buffer *cb_comp;
    ID3D11Buffer *cb_blit;

    ID3D11Texture2D *src_tex;
    ID3D11ShaderResourceView *src_srv;
    int32_t src_w;
    int32_t src_h;

    ID3D11Texture2D *mask_cur_tex;
    ID3D11ShaderResourceView *mask_cur_srv;
    ID3D11Texture2D *mask_prev_tex;
    ID3D11ShaderResourceView *mask_prev_srv;
    int32_t mask_w;
    int32_t mask_h;

    ID3D11Texture2D *bg_media_tex;
    ID3D11ShaderResourceView *bg_media_srv;
    int32_t bg_media_w;
    int32_t bg_media_h;

    ID3D11Texture2D *refined_alpha_tex;
    ID3D11RenderTargetView *refined_alpha_rtv;
    ID3D11ShaderResourceView *refined_alpha_srv;

    ID3D11Texture2D *composite_tex;
    ID3D11RenderTargetView *composite_rtv;
    ID3D11ShaderResourceView *composite_srv;

    ID3D11Texture2D *export_tex;
    ID3D11RenderTargetView *export_rtv;
    ID3D11Texture2D *staging_tex;
    int32_t enc_w;
    int32_t enc_h;
};

static const char *k_blit_hlsl =
    "cbuffer BlitParams : register(b0) {\n"
    "    float2 src_size;\n"
    "    float2 out_size;\n"
    "    int aspect_mode;\n"
    "    int fill_transparent;\n"
    "    int stacked_matte;\n"
    "    int invert_alpha;\n"
    "};\n"
    "Texture2D<float4> tex_comp  : register(t0);\n"
    "Texture2D<float>  tex_alpha : register(t1);\n"
    "SamplerState      samp_lin  : register(s0);\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float4 PSMain(VSOut inp) : SV_Target {\n"
    "    bool bottom = (stacked_matte != 0) && (inp.uv.y >= 0.5);\n"
    "    float2 puv = inp.uv;\n"
    "    if (stacked_matte != 0) {\n"
    "        puv.y = bottom ? (inp.uv.y - 0.5) * 2.0 : inp.uv.y * 2.0;\n"
    "    }\n"
    "    float2 suv = puv;\n"
    "    float sar = src_size.x / max(1.0, src_size.y);\n"
    "    float dar = out_size.x / max(1.0, out_size.y);\n"
    "    if (aspect_mode == 0) {\n"
    "        if (sar > dar) suv.y = (puv.y - 0.5) * (sar / dar) + 0.5;\n"
    "        else           suv.x = (puv.x - 0.5) * (dar / sar) + 0.5;\n"
    "    } else if (aspect_mode == 1) {\n"
    "        if (sar > dar) suv.x = (puv.x - 0.5) * (dar / sar) + 0.5;\n"
    "        else           suv.y = (puv.y - 0.5) * (sar / dar) + 0.5;\n"
    "    } else if (aspect_mode == 3) {\n"
    "        suv = (puv * out_size - 0.5 * out_size) / src_size + 0.5;\n"
    "    }\n"
    "    if (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0) {\n"
    "        return float4(0.0, 0.0, 0.0, fill_transparent != 0 ? 0.0 : 1.0);\n"
    "    }\n"
    "    if (bottom) {\n"
    "        float a = tex_alpha.SampleLevel(samp_lin, suv, 0).r;\n"
    "        if (invert_alpha != 0) a = 1.0 - a;\n"
    "        return float4(a, a, a, 1.0);\n"
    "    }\n"
    "    float4 c = tex_comp.SampleLevel(samp_lin, suv, 0);\n"
    "    if (stacked_matte != 0) c.a = 1.0;\n"
    "    return c;\n"
    "}\n";

static const char *k_guided_fallback =
    "cbuffer EdgeParams : register(b0) {\n"
    "    float2 texel_size; float2 mask_texel_size;\n"
    "    int guided_radius; float guided_eps; float erode_dilate_px; float feather_px;\n"
    "    float temporal_smooth; int has_prev_alpha; int has_mask; float _pad0;\n"
    "};\n"
    "Texture2D<float4> tex_src : register(t0);\n"
    "Texture2D<float> tex_mask_cur : register(t1);\n"
    "Texture2D<float> tex_mask_prev : register(t2);\n"
    "SamplerState samp_linear : register(s0);\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut VSMain(uint vid : SV_VertexID) {\n"
    "    VSOut o; float2 uv = float2((vid << 1) & 2, vid & 2);\n"
    "    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "    o.uv = uv; return o;\n"
    "}\n"
    "float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float PSMain(VSOut inp) : SV_Target {\n"
    "    if (has_mask == 0) return 1.0;\n"
    "    float center_m = tex_mask_cur.SampleLevel(samp_linear, inp.uv, 0).r;\n"
    "    float center_l = luma(tex_src.SampleLevel(samp_linear, inp.uv, 0).rgb);\n"
    "    int r = clamp(guided_radius, 0, 12); float alpha = center_m;\n"
    "    if (r > 0) {\n"
    "        int step = (r > 4) ? 2 : 1;\n"
    "        float sum_I = 0.0, sum_P = 0.0, sum_II = 0.0, sum_IP = 0.0, count = 0.0;\n"
    "        for (int dy = -r; dy <= r; dy += step) {\n"
    "            for (int dx = -r; dx <= r; dx += step) {\n"
    "                float2 uv = saturate(inp.uv + float2((float)dx, (float)dy) * texel_size);\n"
    "                float I = luma(tex_src.SampleLevel(samp_linear, uv, 0).rgb);\n"
    "                float P = tex_mask_cur.SampleLevel(samp_linear, uv, 0).r;\n"
    "                sum_I += I; sum_P += P; sum_II += I * I; sum_IP += I * P; count += 1.0;\n"
    "            }\n"
    "        }\n"
    "        float mI = sum_I / count, mP = sum_P / count, mII = sum_II / count, mIP = sum_IP / count;\n"
    "        float a = (mIP - mI * mP) / (max(0.0, mII - mI * mI) + max(guided_eps, 0.0001));\n"
    "        alpha = saturate(a * center_l + (mP - a * mI));\n"
    "    }\n"
    "    if (abs(erode_dilate_px) > 0.05 || feather_px > 0.25) {\n"
    "        float rad = max(abs(erode_dilate_px), feather_px), sum_f = 0.0, w_sum = 0.0;\n"
    "        for (int dy = -2; dy <= 2; ++dy) for (int dx = -2; dx <= 2; ++dx) {\n"
    "            float2 uv = saturate(inp.uv + float2((float)dx, (float)dy) * rad * 0.5 * texel_size);\n"
    "            float w = 1.0 / (1.0 + (float)(dx * dx + dy * dy));\n"
    "            sum_f += tex_mask_cur.SampleLevel(samp_linear, uv, 0).r * w; w_sum += w;\n"
    "        }\n"
    "        float bias = clamp(-erode_dilate_px * 0.04, -0.4, 0.4);\n"
    "        float soft = saturate(((sum_f / w_sum) - (0.5 + bias)) * (1.0 / max(0.15, feather_px * 0.08)) + 0.5);\n"
    "        alpha = lerp(alpha, soft, saturate(0.35 + feather_px * 0.04));\n"
    "    }\n"
    "    if (has_prev_alpha != 0 && temporal_smooth > 0.01) {\n"
    "        float pa = tex_mask_prev.SampleLevel(samp_linear, inp.uv, 0).r;\n"
    "        if (abs(alpha - pa) < 0.35) alpha = lerp(alpha, pa, saturate(temporal_smooth));\n"
    "    }\n"
    "    return saturate(alpha);\n"
    "}\n";

static const char *k_comp_fallback =
    "cbuffer CompositeParams : register(b0) {\n"
    "    float4 solid_rgba; float4 overlay_tint_rgba;\n"
    "    float2 src_size; float2 bg_size; float2 texel_size;\n"
    "    int bg_mode; int media_fit; int view_mode; int invert_mask;\n"
    "    float blur_radius; float bg_desaturate; float bg_dim; float despill_strength;\n"
    "    float split_pos; int has_bg_media; int export_alpha; float _pad1;\n"
    "};\n"
    "Texture2D<float4> tex_src : register(t0);\n"
    "Texture2D<float> tex_alpha : register(t1);\n"
    "Texture2D<float4> tex_bg_media : register(t2);\n"
    "SamplerState samp_linear : register(s0);\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float3 sample_blur_bg(float2 uv) {\n"
    "    if (blur_radius <= 0.5) return tex_src.SampleLevel(samp_linear, uv, 0).rgb;\n"
    "    static const float2 taps[12] = {\n"
    "        float2(-0.326,-0.405),float2(-0.840,-0.073),float2(-0.695,0.457),\n"
    "        float2(-0.203,0.620),float2(0.962,-0.194),float2(0.473,-0.480),\n"
    "        float2(0.519,0.767),float2(0.185,-0.893),float2(0.507,0.064),\n"
    "        float2(0.896,0.412),float2(-0.321,-0.932),float2(-0.791,-0.597)\n"
    "    };\n"
    "    float3 acc = tex_src.SampleLevel(samp_linear, uv, 0).rgb;\n"
    "    float2 step_uv = blur_radius * texel_size;\n"
    "    for (int i = 0; i < 12; ++i) acc += tex_src.SampleLevel(samp_linear, saturate(uv + taps[i] * step_uv), 0).rgb;\n"
    "    return acc / 13.0;\n"
    "}\n"
    "float3 sample_custom_media(float2 uv) {\n"
    "    if (has_bg_media == 0 || bg_size.x <= 1.0 || bg_size.y <= 1.0) return float3(0.0, 0.0, 0.0);\n"
    "    float2 muv = uv;\n"
    "    if (media_fit != 2) {\n"
    "        float sar = src_size.x / max(1.0, src_size.y), bar = bg_size.x / max(1.0, bg_size.y);\n"
    "        if (media_fit == 0) { if (bar > sar) muv.x = (uv.x - 0.5)*(sar/bar)+0.5; else muv.y = (uv.y - 0.5)*(bar/sar)+0.5; }\n"
    "        else { if (bar > sar) muv.y = (uv.y - 0.5)*(bar/sar)+0.5; else muv.x = (uv.x - 0.5)*(sar/bar)+0.5;\n"
    "               if (muv.x < 0.0 || muv.x > 1.0 || muv.y < 0.0 || muv.y > 1.0) return float3(0.0, 0.0, 0.0); }\n"
    "    }\n"
    "    return tex_bg_media.SampleLevel(samp_linear, saturate(muv), 0).rgb;\n"
    "}\n"
    "float4 PSMain(VSOut inp) : SV_Target {\n"
    "    float3 fg = tex_src.SampleLevel(samp_linear, inp.uv, 0).rgb;\n"
    "    float a = tex_alpha.SampleLevel(samp_linear, inp.uv, 0).r;\n"
    "    if (invert_mask != 0 || bg_mode == 4) a = 1.0 - a;\n"
    "    if (despill_strength > 0.01 && a > 0.02 && a < 0.98) {\n"
    "        float avg_rb = 0.5 * (fg.r + fg.b);\n"
    "        if (fg.g > avg_rb) fg.g -= (fg.g - avg_rb) * despill_strength * (1.0 - a);\n"
    "    }\n"
    "    if (bg_mode == 0) return float4(fg, a);\n"
    "    if (bg_mode == 4) return float4(fg * a, a);\n"
    "    float3 bg_rgb = float3(0.0, 0.0, 0.0);\n"
    "    if (bg_mode == 1) bg_rgb = solid_rgba.rgb;\n"
    "    else if (bg_mode == 2) {\n"
    "        bg_rgb = sample_blur_bg(inp.uv);\n"
    "        if (bg_desaturate > 0.01) { float l = dot(bg_rgb, float3(0.2126,0.7152,0.0722)); bg_rgb = lerp(bg_rgb, float3(l,l,l), saturate(bg_desaturate)); }\n"
    "        bg_rgb *= (1.0 - saturate(bg_dim));\n"
    "    } else if (bg_mode == 3) bg_rgb = sample_custom_media(inp.uv);\n"
    "    return float4(lerp(bg_rgb, fg, a), 1.0);\n"
    "}\n";

static HRESULT compile_shader_file_or_mem(const char *path_utf8, const char *fallback_src,
                                          const char *entry, const char *target, ID3DBlob **out_blob) {
    ID3DBlob *err = NULL;
    HRESULT hr = E_FAIL;
    if (path_utf8 && s3_file_exists(path_utf8)) {
        wchar_t wpath[S3_MAX_PATH_UTF8];
        s3_utf8_to_wide(path_utf8, wpath, S3_MAX_PATH_UTF8);
        hr = D3DCompileFromFile(wpath, NULL, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                entry, target, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                0, out_blob, &err);
    }
    if (FAILED(hr) && fallback_src) {
        SAFE_REL(err);
        hr = D3DCompile(fallback_src, strlen(fallback_src), "embedded.hlsl", NULL, NULL,
                        entry, target, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
                        0, out_blob, &err);
    }
    if (FAILED(hr) && err) {
        S3_LOGE("gpu_comp", "HLSL compile error (%s): %s", entry, (const char *)err->lpVtbl->GetBufferPointer(err));
    }
    SAFE_REL(err);
    return hr;
}

static void find_shaders_dir(const char *hint, char out_dir[S3_MAX_PATH_UTF8]) {
    if (hint && hint[0]) {
        char p[S3_MAX_PATH_UTF8];
        snprintf(p, sizeof(p), "%s\\guided_filter.hlsl", hint);
        if (s3_file_exists(p)) {
            snprintf(out_dir, S3_MAX_PATH_UTF8, "%s", hint);
            return;
        }
    }
    wchar_t wexe[S3_MAX_PATH_UTF8] = { 0 };
    GetModuleFileNameW(NULL, wexe, S3_MAX_PATH_UTF8);
    char exe_dir[S3_MAX_PATH_UTF8] = { 0 };
    s3_wide_to_utf8(wexe, exe_dir, S3_MAX_PATH_UTF8);
    char *slash = strrchr(exe_dir, '\\');
    if (slash) *slash = '\0';

    const char *rels[4] = { "shaders", "..\\shaders", "..\\..\\shaders", "..\\..\\..\\shaders" };
    for (int i = 0; i < 4; ++i) {
        char cand[S3_MAX_PATH_UTF8];
        snprintf(cand, sizeof(cand), "%s\\%s\\guided_filter.hlsl", exe_dir, rels[i]);
        if (s3_file_exists(cand)) {
            snprintf(out_dir, S3_MAX_PATH_UTF8, "%s\\%s", exe_dir, rels[i]);
            return;
        }
    }
    snprintf(out_dir, S3_MAX_PATH_UTF8, "shaders");
}

static void create_dyn_tex(ID3D11Device *dev, int32_t w, int32_t h, DXGI_FORMAT fmt,
                           ID3D11Texture2D **tex, ID3D11ShaderResourceView **srv) {
    SAFE_REL(*srv);
    SAFE_REL(*tex);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (SUCCEEDED(dev->lpVtbl->CreateTexture2D(dev, &td, NULL, tex)) && *tex) {
        dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)(*tex), NULL, srv);
    }
}

static void create_rt_tex(ID3D11Device *dev, int32_t w, int32_t h, DXGI_FORMAT fmt,
                          ID3D11Texture2D **tex, ID3D11RenderTargetView **rtv,
                          ID3D11ShaderResourceView **srv) {
    if (srv) SAFE_REL(*srv);
    if (rtv) SAFE_REL(*rtv);
    if (tex) SAFE_REL(*tex);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | (srv ? D3D11_BIND_SHADER_RESOURCE : 0);
    if (SUCCEEDED(dev->lpVtbl->CreateTexture2D(dev, &td, NULL, tex)) && *tex) {
        dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)(*tex), NULL, rtv);
        if (srv) dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)(*tex), NULL, srv);
    }
}

static void create_staging_tex(ID3D11Device *dev, int32_t w, int32_t h, DXGI_FORMAT fmt,
                               ID3D11Texture2D **tex) {
    SAFE_REL(*tex);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->lpVtbl->CreateTexture2D(dev, &td, NULL, tex);
}

static void upload_tex(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                       const uint8_t *src, int32_t row_bytes, int32_t h) {
    if (!tex || !src) return;
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        if ((int32_t)ms.RowPitch == row_bytes) {
            memcpy(ms.pData, src, (size_t)row_bytes * (size_t)h);
        } else {
            for (int32_t y = 0; y < h; ++y) {
                memcpy((uint8_t *)ms.pData + (size_t)y * ms.RowPitch,
                       src + (size_t)y * (size_t)row_bytes,
                       (size_t)row_bytes);
            }
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)tex, 0);
    }
}

S3Result s3_gpu_comp_create(const char *shaders_dir, S3GpuComp **out_gpu) {
    if (!out_gpu) return S3_ERR_INVALID_ARG;
    *out_gpu = NULL;

    S3GpuComp *g = (S3GpuComp *)calloc(1, sizeof(S3GpuComp));
    if (!g) return S3_ERR_NOMEM;

    D3D_FEATURE_LEVEL fl_req[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL fl_got = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                 fl_req, 2, D3D11_SDK_VERSION,
                                 &g->device, &fl_got, &g->ctx))) {
        free(g);
        return S3_ERR_UNSUPPORTED;
    }

    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g->device->lpVtbl->CreateSamplerState(g->device, &sd, &g->samp_linear);

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    g->device->lpVtbl->CreateRasterizerState(g->device, &rd, &g->rs_nocull);

    D3D11_DEPTH_STENCIL_DESC dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.DepthEnable = FALSE;
    g->device->lpVtbl->CreateDepthStencilState(g->device, &dsd, &g->ds_disabled);

    char sdir[S3_MAX_PATH_UTF8];
    find_shaders_dir(shaders_dir, sdir);
    char p_guided[S3_MAX_PATH_UTF8], p_comp[S3_MAX_PATH_UTF8];
    snprintf(p_guided, sizeof(p_guided), "%s\\guided_filter.hlsl", sdir);
    snprintf(p_comp, sizeof(p_comp), "%s\\bg_composite.hlsl", sdir);

    ID3DBlob *vs_b = NULL, *ps_g = NULL, *ps_c = NULL, *ps_b = NULL;
    if (SUCCEEDED(compile_shader_file_or_mem(p_guided, k_guided_fallback, "VSMain", "vs_5_0", &vs_b)) && vs_b) {
        g->device->lpVtbl->CreateVertexShader(
            g->device, vs_b->lpVtbl->GetBufferPointer(vs_b),
            vs_b->lpVtbl->GetBufferSize(vs_b), NULL, &g->vs_fullscreen);
        SAFE_REL(vs_b);
    }
    if (SUCCEEDED(compile_shader_file_or_mem(p_guided, k_guided_fallback, "PSMain", "ps_5_0", &ps_g)) && ps_g) {
        g->device->lpVtbl->CreatePixelShader(
            g->device, ps_g->lpVtbl->GetBufferPointer(ps_g),
            ps_g->lpVtbl->GetBufferSize(ps_g), NULL, &g->ps_guided);
        SAFE_REL(ps_g);
    }
    if (SUCCEEDED(compile_shader_file_or_mem(p_comp, k_comp_fallback, "PSMain", "ps_5_0", &ps_c)) && ps_c) {
        g->device->lpVtbl->CreatePixelShader(
            g->device, ps_c->lpVtbl->GetBufferPointer(ps_c),
            ps_c->lpVtbl->GetBufferSize(ps_c), NULL, &g->ps_composite);
        SAFE_REL(ps_c);
    }
    if (SUCCEEDED(compile_shader_file_or_mem(NULL, k_blit_hlsl, "PSMain", "ps_5_0", &ps_b)) && ps_b) {
        g->device->lpVtbl->CreatePixelShader(
            g->device, ps_b->lpVtbl->GetBufferPointer(ps_b),
            ps_b->lpVtbl->GetBufferSize(ps_b), NULL, &g->ps_blit);
        SAFE_REL(ps_b);
    }

    if (!g->vs_fullscreen || !g->ps_guided || !g->ps_composite || !g->ps_blit) {
        s3_gpu_comp_destroy(g);
        return S3_ERR_UNSUPPORTED;
    }

    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = (sizeof(CBEdgeParams) + 15) & ~15u;
    g->device->lpVtbl->CreateBuffer(g->device, &bd, NULL, &g->cb_edge);
    bd.ByteWidth = (sizeof(CBCompParams) + 15) & ~15u;
    g->device->lpVtbl->CreateBuffer(g->device, &bd, NULL, &g->cb_comp);
    bd.ByteWidth = (sizeof(CBBlitParams) + 15) & ~15u;
    g->device->lpVtbl->CreateBuffer(g->device, &bd, NULL, &g->cb_blit);

    *out_gpu = g;
    return S3_OK;
}

void s3_gpu_comp_destroy(S3GpuComp *g) {
    if (!g) return;
    SAFE_REL(g->staging_tex);
    SAFE_REL(g->export_rtv);
    SAFE_REL(g->export_tex);
    SAFE_REL(g->composite_srv);
    SAFE_REL(g->composite_rtv);
    SAFE_REL(g->composite_tex);
    SAFE_REL(g->refined_alpha_srv);
    SAFE_REL(g->refined_alpha_rtv);
    SAFE_REL(g->refined_alpha_tex);
    SAFE_REL(g->bg_media_srv);
    SAFE_REL(g->bg_media_tex);
    SAFE_REL(g->mask_prev_srv);
    SAFE_REL(g->mask_prev_tex);
    SAFE_REL(g->mask_cur_srv);
    SAFE_REL(g->mask_cur_tex);
    SAFE_REL(g->src_srv);
    SAFE_REL(g->src_tex);
    SAFE_REL(g->cb_blit);
    SAFE_REL(g->cb_comp);
    SAFE_REL(g->cb_edge);
    SAFE_REL(g->ps_blit);
    SAFE_REL(g->ps_composite);
    SAFE_REL(g->ps_guided);
    SAFE_REL(g->vs_fullscreen);
    SAFE_REL(g->ds_disabled);
    SAFE_REL(g->rs_nocull);
    SAFE_REL(g->samp_linear);
    SAFE_REL(g->ctx);
    SAFE_REL(g->device);
    free(g);
}

S3Result s3_gpu_comp_process_frame(S3GpuComp *g,
                                   const uint8_t *src_rgba,
                                   int32_t src_w,
                                   int32_t src_h,
                                   const uint8_t *mask_u8,
                                   int32_t mask_w,
                                   int32_t mask_h,
                                   const S3BgConfig *bg,
                                   const S3EdgeConfig *edge,
                                   const uint8_t *bg_media_rgba,
                                   int32_t bg_media_w,
                                   int32_t bg_media_h,
                                   bool bg_media_changed,
                                   int32_t out_w,
                                   int32_t out_h,
                                   int32_t enc_w,
                                   int32_t enc_h,
                                   S3AspectMode aspect_mode,
                                   bool stacked_matte,
                                   bool has_prev_mask,
                                   uint8_t *out_scaled_rgba) {
    if (!g || !src_rgba || !bg || !edge || !out_scaled_rgba || src_w <= 0 || src_h <= 0) {
        return S3_ERR_INVALID_ARG;
    }

    if (g->src_w != src_w || g->src_h != src_h || !g->src_tex) {
        create_dyn_tex(g->device, src_w, src_h, DXGI_FORMAT_R8G8B8A8_UNORM, &g->src_tex, &g->src_srv);
        create_rt_tex(g->device, src_w, src_h, DXGI_FORMAT_R8_UNORM,
                      &g->refined_alpha_tex, &g->refined_alpha_rtv, &g->refined_alpha_srv);
        create_rt_tex(g->device, src_w, src_h, DXGI_FORMAT_R8G8B8A8_UNORM,
                      &g->composite_tex, &g->composite_rtv, &g->composite_srv);
        g->src_w = src_w;
        g->src_h = src_h;
    }
    if (g->enc_w != enc_w || g->enc_h != enc_h || !g->staging_tex) {
        create_rt_tex(g->device, enc_w, enc_h, DXGI_FORMAT_R8G8B8A8_UNORM,
                      &g->export_tex, &g->export_rtv, NULL);
        create_staging_tex(g->device, enc_w, enc_h, DXGI_FORMAT_R8G8B8A8_UNORM, &g->staging_tex);
        g->enc_w = enc_w;
        g->enc_h = enc_h;
    }
    if (!g->src_tex || !g->refined_alpha_rtv || !g->composite_rtv || !g->staging_tex) {
        return S3_ERR_NOMEM;
    }

    upload_tex(g->ctx, g->src_tex, src_rgba, src_w * 4, src_h);

    bool has_mask = (mask_u8 != NULL && mask_w > 0 && mask_h > 0);
    if (has_mask) {
        if (g->mask_w != mask_w || g->mask_h != mask_h || !g->mask_cur_tex) {
            create_dyn_tex(g->device, mask_w, mask_h, DXGI_FORMAT_R8_UNORM, &g->mask_cur_tex, &g->mask_cur_srv);
            create_dyn_tex(g->device, mask_w, mask_h, DXGI_FORMAT_R8_UNORM, &g->mask_prev_tex, &g->mask_prev_srv);
            g->mask_w = mask_w;
            g->mask_h = mask_h;
            has_prev_mask = false;
        } else if (has_prev_mask && g->mask_cur_tex && g->mask_prev_tex) {
            g->ctx->lpVtbl->CopyResource(g->ctx,
                                         (ID3D11Resource *)g->mask_prev_tex,
                                         (ID3D11Resource *)g->mask_cur_tex);
        }
        upload_tex(g->ctx, g->mask_cur_tex, mask_u8, mask_w, mask_h);
    }

    if (bg->mode == S3_BG_CUSTOM_MEDIA && bg_media_rgba && bg_media_w > 0 && bg_media_h > 0) {
        if (g->bg_media_w != bg_media_w || g->bg_media_h != bg_media_h || !g->bg_media_tex) {
            create_dyn_tex(g->device, bg_media_w, bg_media_h, DXGI_FORMAT_R8G8B8A8_UNORM,
                           &g->bg_media_tex, &g->bg_media_srv);
            g->bg_media_w = bg_media_w;
            g->bg_media_h = bg_media_h;
            bg_media_changed = true;
        }
        if (bg_media_changed) {
            upload_tex(g->ctx, g->bg_media_tex, bg_media_rgba, bg_media_w * 4, bg_media_h);
        }
    }

    ID3D11DeviceContext *ctx = g->ctx;
    D3D11_VIEWPORT vp_src = { 0.0f, 0.0f, (float)src_w, (float)src_h, 0.0f, 1.0f };
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp_src);
    ctx->lpVtbl->RSSetState(ctx, g->rs_nocull);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, g->ds_disabled, 0);
    ctx->lpVtbl->OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ctx->lpVtbl->IASetInputLayout(ctx, NULL);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    /* Pass 1: Guided Filter & Edge Refinement */
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)g->cb_edge, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        CBEdgeParams *ep = (CBEdgeParams *)ms.pData;
        ep->texel_size[0] = 1.0f / (float)src_w;
        ep->texel_size[1] = 1.0f / (float)src_h;
        ep->mask_texel_size[0] = g->mask_w > 0 ? (1.0f / (float)g->mask_w) : ep->texel_size[0];
        ep->mask_texel_size[1] = g->mask_h > 0 ? (1.0f / (float)g->mask_h) : ep->texel_size[1];
        ep->guided_radius = edge->guided_radius;
        ep->guided_eps = edge->guided_eps;
        ep->erode_dilate_px = edge->erode_dilate_px;
        ep->feather_px = edge->feather_px;
        ep->temporal_smooth = edge->temporal_smooth;
        ep->has_prev_alpha = (has_mask && has_prev_mask && g->mask_prev_srv) ? 1 : 0;
        ep->has_mask = (has_mask && g->mask_cur_srv) ? 1 : 0;
        ep->pad0 = 0.0f;
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)g->cb_edge, 0);
    }

    ID3D11ShaderResourceView *edge_srvs[3] = { g->src_srv, g->mask_cur_srv, g->mask_prev_srv };
    ID3D11ShaderResourceView *null_srvs[3] = { NULL, NULL, NULL };
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &g->refined_alpha_rtv, NULL);
    ctx->lpVtbl->VSSetShader(ctx, g->vs_fullscreen, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, g->ps_guided, NULL, 0);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &g->cb_edge);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, edge_srvs);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &g->samp_linear);
    ctx->lpVtbl->Draw(ctx, 3, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, null_srvs);

    /* Pass 2: Background Composite (export_alpha = 1) */
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)g->cb_comp, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        CBCompParams *cp = (CBCompParams *)ms.pData;
        memcpy(cp->solid_rgba, bg->solid_rgba, sizeof(cp->solid_rgba));
        memset(cp->overlay_tint_rgba, 0, sizeof(cp->overlay_tint_rgba));
        cp->src_size[0] = (float)src_w;
        cp->src_size[1] = (float)src_h;
        cp->bg_size[0] = (float)g->bg_media_w;
        cp->bg_size[1] = (float)g->bg_media_h;
        cp->texel_size[0] = 1.0f / (float)src_w;
        cp->texel_size[1] = 1.0f / (float)src_h;
        cp->bg_mode = (int32_t)bg->mode;
        cp->media_fit = (int32_t)bg->media_fit;
        cp->view_mode = 0;
        cp->invert_mask = bg->invert_mask ? 1 : 0;
        cp->blur_radius = bg->blur_radius;
        cp->bg_desaturate = bg->bg_desaturate;
        cp->bg_dim = bg->bg_dim;
        cp->despill_strength = edge->despill_strength;
        cp->split_pos = 0.5f;
        cp->has_bg_media = g->bg_media_srv ? 1 : 0;
        cp->export_alpha = 1;
        cp->pad1 = 0.0f;
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)g->cb_comp, 0);
    }

    ID3D11ShaderResourceView *comp_srvs[3] = { g->src_srv, g->refined_alpha_srv, g->bg_media_srv };
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &g->composite_rtv, NULL);
    ctx->lpVtbl->PSSetShader(ctx, g->ps_composite, NULL, 0);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &g->cb_comp);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, comp_srvs);
    ctx->lpVtbl->Draw(ctx, 3, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, null_srvs);

    ID3D11Texture2D *readback_src = g->composite_tex;

    /* Pass 3: GPU Aspect Scale / Stacked Matte if needed */
    if (stacked_matte || enc_w != src_w || enc_h != src_h) {
        D3D11_VIEWPORT vp_enc = { 0.0f, 0.0f, (float)enc_w, (float)enc_h, 0.0f, 1.0f };
        ctx->lpVtbl->RSSetViewports(ctx, 1, &vp_enc);

        if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)g->cb_blit, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            CBBlitParams *bp = (CBBlitParams *)ms.pData;
            bp->src_size[0] = (float)src_w;
            bp->src_size[1] = (float)src_h;
            bp->out_size[0] = (float)out_w;
            bp->out_size[1] = (float)out_h;
            bp->aspect_mode = (int32_t)aspect_mode;
            bp->fill_transparent = (bg->mode == S3_BG_TRANSPARENT && !stacked_matte) ? 1 : 0;
            bp->stacked_matte = stacked_matte ? 1 : 0;
            bp->invert_alpha = (bg->invert_mask || bg->mode == S3_BG_INVERT_OBJECT) ? 1 : 0;
            ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)g->cb_blit, 0);
        }

        ID3D11ShaderResourceView *blit_srvs[2] = { g->composite_srv, g->refined_alpha_srv };
        ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &g->export_rtv, NULL);
        ctx->lpVtbl->PSSetShader(ctx, g->ps_blit, NULL, 0);
        ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &g->cb_blit);
        ctx->lpVtbl->PSSetShaderResources(ctx, 0, 2, blit_srvs);
        ctx->lpVtbl->Draw(ctx, 3, 0);
        ctx->lpVtbl->PSSetShaderResources(ctx, 0, 2, null_srvs);
        readback_src = g->export_tex;
    }

    /* Read back final enc_w x enc_h RGBA frame */
    ctx->lpVtbl->OMSetRenderTargets(ctx, 0, NULL, NULL);
    ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)g->staging_tex, (ID3D11Resource *)readback_src);

    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)g->staging_tex, 0, D3D11_MAP_READ, 0, &ms))) {
        size_t row_bytes = (size_t)enc_w * 4u;
        if (ms.RowPitch == row_bytes) {
            memcpy(out_scaled_rgba, ms.pData, row_bytes * (size_t)enc_h);
        } else {
            for (int32_t y = 0; y < enc_h; ++y) {
                memcpy(out_scaled_rgba + (size_t)y * row_bytes,
                       (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch,
                       row_bytes);
            }
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)g->staging_tex, 0);
    } else {
        return S3_ERR_UNSUPPORTED;
    }

    return S3_OK;
}
