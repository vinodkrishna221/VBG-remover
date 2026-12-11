#ifndef S3_D3D11_CTX_H
#define S3_D3D11_CTX_H

#include "s3_types.h"
#include <d3d11.h>
#include <dxgi1_2.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3D3D11Context {
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain1 *swapchain;
    ID3D11RenderTargetView *backbuffer_rtv;
    int32_t win_w;
    int32_t win_h;

    /* Common sampler & state */
    ID3D11SamplerState *samp_linear;
    ID3D11RasterizerState *rs_nocull;
    ID3D11DepthStencilState *ds_disabled;

    /* Video & mask textures */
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
    bool has_prev_mask;

    ID3D11Texture2D *bg_media_tex;
    ID3D11ShaderResourceView *bg_media_srv;
    int32_t bg_media_w;
    int32_t bg_media_h;

    /* Intermediate refined alpha & final composite render targets */
    ID3D11Texture2D *refined_alpha_tex;
    ID3D11RenderTargetView *refined_alpha_rtv;
    ID3D11ShaderResourceView *refined_alpha_srv;

    ID3D11Texture2D *composite_tex;
    ID3D11RenderTargetView *composite_rtv;
    ID3D11ShaderResourceView *composite_srv;

    /* Shaders & constant buffers */
    ID3D11VertexShader *vs_fullscreen;
    ID3D11PixelShader *ps_guided;
    ID3D11PixelShader *ps_composite;
    ID3D11Buffer *cb_edge;
    ID3D11Buffer *cb_comp;
} S3D3D11Context;

S3Result s3_d3d11_create(HWND hwnd, int32_t width, int32_t height,
                         const char *shaders_dir, S3D3D11Context **out_d3d);
void s3_d3d11_destroy(S3D3D11Context *d3d);
void s3_d3d11_resize(S3D3D11Context *d3d, int32_t width, int32_t height);

/* Upload full-res source RGBA8 frame, optional canonical R8 mask, and optional BG media RGBA8 */
void s3_d3d11_upload_source_rgba(S3D3D11Context *d3d, const uint8_t *rgba, int32_t w, int32_t h);
void s3_d3d11_upload_mask_r8(S3D3D11Context *d3d, const uint8_t *mask, int32_t mw, int32_t mh);
void s3_d3d11_upload_bg_media_rgba(S3D3D11Context *d3d, const uint8_t *rgba, int32_t bw, int32_t bh);
void s3_d3d11_clear_bg_media(S3D3D11Context *d3d);

/* Execute guided edge refinement + background composite passes into composite_srv */
void s3_d3d11_render_composite(S3D3D11Context *d3d,
                               bool has_mask,
                               const S3BgConfig *bg,
                               const S3EdgeConfig *edge,
                               uint32_t overlay_color_rgba,
                               int32_t view_mode,
                               float split_pos);

void s3_d3d11_begin_ui_pass(S3D3D11Context *d3d);
void s3_d3d11_present(S3D3D11Context *d3d);

#ifdef __cplusplus
}
#endif

#endif /* S3_D3D11_CTX_H */
