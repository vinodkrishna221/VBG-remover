#ifndef S3_NK_SDL3_D3D11_H
#define S3_NK_SDL3_D3D11_H

#include "d3d11_ctx.h"
#include "nk_shared.h"
#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct S3NuklearBackend {
    struct nk_context ctx;
    struct nk_font_atlas atlas;
    struct nk_buffer cmds;
    struct nk_draw_null_texture null_tex;

    struct nk_font *font_body;
    struct nk_font *font_h1;
    struct nk_font *font_caption;
    struct nk_font *font_mono;

    SDL_Window *window;
    S3D3D11Context *d3d;
    float dpi_scale;

    ID3D11Texture2D *font_tex;
    ID3D11ShaderResourceView *font_srv;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11InputLayout *layout;
    ID3D11Buffer *cb_proj;
    ID3D11Buffer *vb;
    ID3D11Buffer *ib;
    size_t vb_size;
    size_t ib_size;
    ID3D11BlendState *blend_state;
    ID3D11RasterizerState *scissor_rs;
    ID3D11SamplerState *font_samp;
} S3NuklearBackend;

S3Result s3_nk_init(S3NuklearBackend *nk, SDL_Window *window, S3D3D11Context *d3d,
                    const char *shaders_dir, float dpi_scale);
void s3_nk_shutdown(S3NuklearBackend *nk);

void s3_nk_begin_input(S3NuklearBackend *nk);
bool s3_nk_handle_sdl_event(S3NuklearBackend *nk, const SDL_Event *ev);
void s3_nk_end_input(S3NuklearBackend *nk);

void s3_nk_render(S3NuklearBackend *nk, float logical_w, float logical_h);

#ifdef __cplusplus
}
#endif

#endif /* S3_NK_SDL3_D3D11_H */
