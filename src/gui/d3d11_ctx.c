#include "d3d11_ctx.h"
#include "s3_log.h"

#include <d3dcompiler.h>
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

static HRESULT compile_hlsl(const char *path_utf8, const char *entry, const char *target, ID3DBlob **out_blob) {
    wchar_t wpath[S3_MAX_PATH_UTF8];
    s3_utf8_to_wide(path_utf8, wpath, S3_MAX_PATH_UTF8);
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompileFromFile(wpath, NULL, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                                    entry, target, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                    0, out_blob, &err);
    if (FAILED(hr) && err) {
        S3_LOGE("d3d11", "HLSL compile error (%s:%s): %s",
                path_utf8, entry, (const char *)err->lpVtbl->GetBufferPointer(err));
    }
    SAFE_REL(err);
    return hr;
}

static void create_backbuffer_rtv(S3D3D11Context *d3d) {
    ID3D11Texture2D *bb = NULL;
    if (SUCCEEDED(d3d->swapchain->lpVtbl->GetBuffer(d3d->swapchain, 0, &IID_ID3D11Texture2D, (void **)&bb)) && bb) {
        d3d->device->lpVtbl->CreateRenderTargetView(d3d->device, (ID3D11Resource *)bb, NULL, &d3d->backbuffer_rtv);
        bb->lpVtbl->Release(bb);
    }
}

S3Result s3_d3d11_create(HWND hwnd, int32_t width, int32_t height,
                         const char *shaders_dir, S3D3D11Context **out_d3d) {
    if (!hwnd || !out_d3d) return S3_ERR_INVALID_ARG;
    *out_d3d = NULL;

    S3D3D11Context *d3d = (S3D3D11Context *)calloc(1, sizeof(S3D3D11Context));
    if (!d3d) return S3_ERR_NOMEM;
    d3d->win_w = width > 0 ? width : 1280;
    d3d->win_h = height > 0 ? height : 760;

    D3D_FEATURE_LEVEL fl_req[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL fl_got = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
        fl_req, 2, D3D11_SDK_VERSION,
        &d3d->device, &fl_got, &d3d->ctx);
    if (FAILED(hr)) {
        free(d3d);
        return S3_ERR_UNSUPPORTED;
    }

    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *dxgi_ad = NULL;
    IDXGIFactory2 *dxgi_fac = NULL;
    d3d->device->lpVtbl->QueryInterface(d3d->device, &IID_IDXGIDevice, (void **)&dxgi_dev);
    dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &dxgi_ad);
    dxgi_ad->lpVtbl->GetParent(dxgi_ad, &IID_IDXGIFactory2, (void **)&dxgi_fac);

    DXGI_SWAP_CHAIN_DESC1 scd;
    memset(&scd, 0, sizeof(scd));
    scd.Width = (UINT)d3d->win_w;
    scd.Height = (UINT)d3d->win_h;
    scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    hr = dxgi_fac->lpVtbl->CreateSwapChainForHwnd(dxgi_fac, (IUnknown *)d3d->device, hwnd, &scd, NULL, NULL, &d3d->swapchain);
    SAFE_REL(dxgi_fac);
    SAFE_REL(dxgi_ad);
    SAFE_REL(dxgi_dev);
    if (FAILED(hr) || !d3d->swapchain) {
        s3_d3d11_destroy(d3d);
        return S3_ERR_UNSUPPORTED;
    }
    create_backbuffer_rtv(d3d);

    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    d3d->device->lpVtbl->CreateSamplerState(d3d->device, &sd, &d3d->samp_linear);

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    d3d->device->lpVtbl->CreateRasterizerState(d3d->device, &rd, &d3d->rs_nocull);

    D3D11_DEPTH_STENCIL_DESC dsd;
    memset(&dsd, 0, sizeof(dsd));
    dsd.DepthEnable = FALSE;
    d3d->device->lpVtbl->CreateDepthStencilState(d3d->device, &dsd, &d3d->ds_disabled);

    char p_guided[S3_MAX_PATH_UTF8];
    char p_comp[S3_MAX_PATH_UTF8];
    snprintf(p_guided, sizeof(p_guided), "%s\\guided_filter.hlsl", shaders_dir);
    snprintf(p_comp, sizeof(p_comp), "%s\\bg_composite.hlsl", shaders_dir);

    ID3DBlob *vs_b = NULL, *ps_g = NULL, *ps_c = NULL;
    if (SUCCEEDED(compile_hlsl(p_guided, "VSMain", "vs_5_0", &vs_b)) && vs_b) {
        d3d->device->lpVtbl->CreateVertexShader(
            d3d->device, vs_b->lpVtbl->GetBufferPointer(vs_b),
            vs_b->lpVtbl->GetBufferSize(vs_b), NULL, &d3d->vs_fullscreen);
        SAFE_REL(vs_b);
    }
    if (SUCCEEDED(compile_hlsl(p_guided, "PSMain", "ps_5_0", &ps_g)) && ps_g) {
        d3d->device->lpVtbl->CreatePixelShader(
            d3d->device, ps_g->lpVtbl->GetBufferPointer(ps_g),
            ps_g->lpVtbl->GetBufferSize(ps_g), NULL, &d3d->ps_guided);
        SAFE_REL(ps_g);
    }
    if (SUCCEEDED(compile_hlsl(p_comp, "PSMain", "ps_5_0", &ps_c)) && ps_c) {
        d3d->device->lpVtbl->CreatePixelShader(
            d3d->device, ps_c->lpVtbl->GetBufferPointer(ps_c),
            ps_c->lpVtbl->GetBufferSize(ps_c), NULL, &d3d->ps_composite);
        SAFE_REL(ps_c);
    }

    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = (sizeof(CBEdgeParams) + 15) & ~15u;
    d3d->device->lpVtbl->CreateBuffer(d3d->device, &bd, NULL, &d3d->cb_edge);
    bd.ByteWidth = (sizeof(CBCompParams) + 15) & ~15u;
    d3d->device->lpVtbl->CreateBuffer(d3d->device, &bd, NULL, &d3d->cb_comp);

    *out_d3d = d3d;
    return S3_OK;
}

void s3_d3d11_destroy(S3D3D11Context *d3d) {
    if (!d3d) return;
    SAFE_REL(d3d->cb_comp);
    SAFE_REL(d3d->cb_edge);
    SAFE_REL(d3d->ps_composite);
    SAFE_REL(d3d->ps_guided);
    SAFE_REL(d3d->vs_fullscreen);
    SAFE_REL(d3d->composite_srv);
    SAFE_REL(d3d->composite_rtv);
    SAFE_REL(d3d->composite_tex);
    SAFE_REL(d3d->refined_alpha_srv);
    SAFE_REL(d3d->refined_alpha_rtv);
    SAFE_REL(d3d->refined_alpha_tex);
    SAFE_REL(d3d->bg_media_srv);
    SAFE_REL(d3d->bg_media_tex);
    SAFE_REL(d3d->mask_prev_srv);
    SAFE_REL(d3d->mask_prev_tex);
    SAFE_REL(d3d->mask_cur_srv);
    SAFE_REL(d3d->mask_cur_tex);
    SAFE_REL(d3d->src_srv);
    SAFE_REL(d3d->src_tex);
    SAFE_REL(d3d->ds_disabled);
    SAFE_REL(d3d->rs_nocull);
    SAFE_REL(d3d->samp_linear);
    SAFE_REL(d3d->backbuffer_rtv);
    SAFE_REL(d3d->swapchain);
    SAFE_REL(d3d->ctx);
    SAFE_REL(d3d->device);
    free(d3d);
}

void s3_d3d11_resize(S3D3D11Context *d3d, int32_t width, int32_t height) {
    if (!d3d || width <= 0 || height <= 0) return;
    if (width == d3d->win_w && height == d3d->win_h) return;
    d3d->win_w = width;
    d3d->win_h = height;
    d3d->ctx->lpVtbl->OMSetRenderTargets(d3d->ctx, 0, NULL, NULL);
    SAFE_REL(d3d->backbuffer_rtv);
    d3d->swapchain->lpVtbl->ResizeBuffers(d3d->swapchain, 0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, 0);
    create_backbuffer_rtv(d3d);
}

static void create_dynamic_tex(ID3D11Device *dev, int32_t w, int32_t h, DXGI_FORMAT fmt,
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
    SAFE_REL(*srv);
    SAFE_REL(*rtv);
    SAFE_REL(*tex);
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(dev->lpVtbl->CreateTexture2D(dev, &td, NULL, tex)) && *tex) {
        dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)(*tex), NULL, rtv);
        dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)(*tex), NULL, srv);
    }
}

static void upload_tex_bytes(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
                             const uint8_t *src, int32_t row_bytes, int32_t h) {
    if (!tex || !src) return;
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        for (int32_t y = 0; y < h; ++y) {
            memcpy((uint8_t *)ms.pData + (size_t)y * ms.RowPitch,
                   src + (size_t)y * (size_t)row_bytes,
                   (size_t)row_bytes);
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)tex, 0);
    }
}

void s3_d3d11_upload_source_rgba(S3D3D11Context *d3d, const uint8_t *rgba, int32_t w, int32_t h) {
    if (!d3d || !rgba || w <= 0 || h <= 0) return;
    if (d3d->src_w != w || d3d->src_h != h || !d3d->src_tex) {
        create_dynamic_tex(d3d->device, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, &d3d->src_tex, &d3d->src_srv);
        create_rt_tex(d3d->device, w, h, DXGI_FORMAT_R8_UNORM,
                      &d3d->refined_alpha_tex, &d3d->refined_alpha_rtv, &d3d->refined_alpha_srv);
        create_rt_tex(d3d->device, w, h, DXGI_FORMAT_R8G8B8A8_UNORM,
                      &d3d->composite_tex, &d3d->composite_rtv, &d3d->composite_srv);
        d3d->src_w = w;
        d3d->src_h = h;
    }
    upload_tex_bytes(d3d->ctx, d3d->src_tex, rgba, w * 4, h);
}

void s3_d3d11_upload_mask_r8(S3D3D11Context *d3d, const uint8_t *mask, int32_t mw, int32_t mh) {
    if (!d3d || !mask || mw <= 0 || mh <= 0) return;
    if (d3d->mask_w != mw || d3d->mask_h != mh || !d3d->mask_cur_tex) {
        create_dynamic_tex(d3d->device, mw, mh, DXGI_FORMAT_R8_UNORM, &d3d->mask_cur_tex, &d3d->mask_cur_srv);
        create_dynamic_tex(d3d->device, mw, mh, DXGI_FORMAT_R8_UNORM, &d3d->mask_prev_tex, &d3d->mask_prev_srv);
        d3d->mask_w = mw;
        d3d->mask_h = mh;
        d3d->has_prev_mask = false;
    } else if (d3d->mask_cur_tex && d3d->mask_prev_tex) {
        d3d->ctx->lpVtbl->CopyResource(d3d->ctx,
                                       (ID3D11Resource *)d3d->mask_prev_tex,
                                       (ID3D11Resource *)d3d->mask_cur_tex);
        d3d->has_prev_mask = true;
    }
    upload_tex_bytes(d3d->ctx, d3d->mask_cur_tex, mask, mw, mh);
}

void s3_d3d11_upload_bg_media_rgba(S3D3D11Context *d3d, const uint8_t *rgba, int32_t bw, int32_t bh) {
    if (!d3d || !rgba || bw <= 0 || bh <= 0) return;
    if (d3d->bg_media_w != bw || d3d->bg_media_h != bh || !d3d->bg_media_tex) {
        create_dynamic_tex(d3d->device, bw, bh, DXGI_FORMAT_R8G8B8A8_UNORM, &d3d->bg_media_tex, &d3d->bg_media_srv);
        d3d->bg_media_w = bw;
        d3d->bg_media_h = bh;
    }
    upload_tex_bytes(d3d->ctx, d3d->bg_media_tex, rgba, bw * 4, bh);
}

void s3_d3d11_clear_bg_media(S3D3D11Context *d3d) {
    if (!d3d) return;
    SAFE_REL(d3d->bg_media_srv);
    SAFE_REL(d3d->bg_media_tex);
    d3d->bg_media_w = 0;
    d3d->bg_media_h = 0;
}

void s3_d3d11_render_composite(S3D3D11Context *d3d,
                               bool has_mask,
                               const S3BgConfig *bg,
                               const S3EdgeConfig *edge,
                               uint32_t overlay_color_rgba,
                               int32_t view_mode,
                               float split_pos) {
    if (!d3d || !d3d->src_srv || !d3d->refined_alpha_rtv || !d3d->composite_rtv) return;
    if (!d3d->vs_fullscreen || !d3d->ps_guided || !d3d->ps_composite) return;

    ID3D11DeviceContext *ctx = d3d->ctx;
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)d3d->src_w, (float)d3d->src_h, 0.0f, 1.0f };
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->RSSetState(ctx, d3d->rs_nocull);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, d3d->ds_disabled, 0);
    ctx->lpVtbl->OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ctx->lpVtbl->IASetInputLayout(ctx, NULL);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    /* Pass 1: Guided Filter & Edge Refinement -> refined_alpha_rtv */
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)d3d->cb_edge, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        CBEdgeParams *ep = (CBEdgeParams *)ms.pData;
        ep->texel_size[0] = 1.0f / (float)d3d->src_w;
        ep->texel_size[1] = 1.0f / (float)d3d->src_h;
        ep->mask_texel_size[0] = d3d->mask_w > 0 ? (1.0f / (float)d3d->mask_w) : ep->texel_size[0];
        ep->mask_texel_size[1] = d3d->mask_h > 0 ? (1.0f / (float)d3d->mask_h) : ep->texel_size[1];
        ep->guided_radius = edge->guided_radius;
        ep->guided_eps = edge->guided_eps;
        ep->erode_dilate_px = edge->erode_dilate_px;
        ep->feather_px = edge->feather_px;
        ep->temporal_smooth = edge->temporal_smooth;
        ep->has_prev_alpha = (has_mask && d3d->has_prev_mask) ? 1 : 0;
        ep->has_mask = (has_mask && d3d->mask_cur_srv) ? 1 : 0;
        ep->pad0 = 0.0f;
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)d3d->cb_edge, 0);
    }

    ID3D11ShaderResourceView *edge_srvs[3] = {
        d3d->src_srv, d3d->mask_cur_srv, d3d->mask_prev_srv
    };
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &d3d->refined_alpha_rtv, NULL);
    ctx->lpVtbl->VSSetShader(ctx, d3d->vs_fullscreen, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, d3d->ps_guided, NULL, 0);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &d3d->cb_edge);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, edge_srvs);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &d3d->samp_linear);
    ctx->lpVtbl->Draw(ctx, 3, 0);

    ID3D11ShaderResourceView *null_srvs[3] = { NULL, NULL, NULL };
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, null_srvs);

    /* Pass 2: Background Composite -> composite_rtv */
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)d3d->cb_comp, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        CBCompParams *cp = (CBCompParams *)ms.pData;
        memcpy(cp->solid_rgba, bg->solid_rgba, sizeof(cp->solid_rgba));
        cp->overlay_tint_rgba[0] = (float)((overlay_color_rgba >> 24) & 0xFFu) / 255.0f;
        cp->overlay_tint_rgba[1] = (float)((overlay_color_rgba >> 16) & 0xFFu) / 255.0f;
        cp->overlay_tint_rgba[2] = (float)((overlay_color_rgba >> 8) & 0xFFu) / 255.0f;
        cp->overlay_tint_rgba[3] = 1.0f;
        cp->src_size[0] = (float)d3d->src_w;
        cp->src_size[1] = (float)d3d->src_h;
        cp->bg_size[0] = (float)d3d->bg_media_w;
        cp->bg_size[1] = (float)d3d->bg_media_h;
        cp->texel_size[0] = 1.0f / (float)d3d->src_w;
        cp->texel_size[1] = 1.0f / (float)d3d->src_h;
        cp->bg_mode = (int32_t)bg->mode;
        cp->media_fit = (int32_t)bg->media_fit;
        cp->view_mode = view_mode;
        cp->invert_mask = bg->invert_mask ? 1 : 0;
        cp->blur_radius = bg->blur_radius;
        cp->bg_desaturate = bg->bg_desaturate;
        cp->bg_dim = bg->bg_dim;
        cp->despill_strength = edge->despill_strength;
        cp->split_pos = split_pos;
        cp->has_bg_media = d3d->bg_media_srv ? 1 : 0;
        cp->export_alpha = 0;
        cp->pad1 = 0.0f;
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)d3d->cb_comp, 0);
    }

    ID3D11ShaderResourceView *comp_srvs[3] = {
        d3d->src_srv, d3d->refined_alpha_srv, d3d->bg_media_srv
    };
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &d3d->composite_rtv, NULL);
    ctx->lpVtbl->PSSetShader(ctx, d3d->ps_composite, NULL, 0);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &d3d->cb_comp);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, comp_srvs);
    ctx->lpVtbl->Draw(ctx, 3, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 3, null_srvs);
}

void s3_d3d11_begin_ui_pass(S3D3D11Context *d3d) {
    if (!d3d || !d3d->backbuffer_rtv) return;
    static const float clear_col[4] = { 11.0f / 255.0f, 13.0f / 255.0f, 16.0f / 255.0f, 1.0f };
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)d3d->win_w, (float)d3d->win_h, 0.0f, 1.0f };
    d3d->ctx->lpVtbl->RSSetViewports(d3d->ctx, 1, &vp);
    d3d->ctx->lpVtbl->OMSetRenderTargets(d3d->ctx, 1, &d3d->backbuffer_rtv, NULL);
    d3d->ctx->lpVtbl->ClearRenderTargetView(d3d->ctx, d3d->backbuffer_rtv, clear_col);
}

void s3_d3d11_present(S3D3D11Context *d3d) {
    if (d3d && d3d->swapchain) {
        d3d->swapchain->lpVtbl->Present(d3d->swapchain, 1, 0);
    }
}
