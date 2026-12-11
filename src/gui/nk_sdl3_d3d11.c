#pragma warning(push, 0)
#define NK_IMPLEMENTATION
#include "nk_shared.h"
#pragma warning(pop)

#include "nk_sdl3_d3d11.h"
#include "s3_log.h"

#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAFE_REL(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

typedef struct S3NkVertex {
    float pos[2];
    float uv[2];
    uint8_t col[4];
} S3NkVertex;

static void clip_copy(nk_handle usr, const char *text, int len) {
    (void)usr;
    if (!text || len <= 0) return;
    char *tmp = (char *)malloc((size_t)len + 1);
    if (!tmp) return;
    memcpy(tmp, text, (size_t)len);
    tmp[len] = '\0';
    SDL_SetClipboardText(tmp);
    free(tmp);
}

static void clip_paste(nk_handle usr, struct nk_text_edit *edit) {
    (void)usr;
    char *txt = SDL_GetClipboardText();
    if (txt) {
        nk_textedit_paste(edit, txt, (int)strlen(txt));
        SDL_free(txt);
    }
}

S3Result s3_nk_init(S3NuklearBackend *nk, SDL_Window *window, S3D3D11Context *d3d,
                    const char *shaders_dir, float dpi_scale) {
    if (!nk || !window || !d3d) return S3_ERR_INVALID_ARG;
    memset(nk, 0, sizeof(*nk));
    nk->window = window;
    nk->d3d = d3d;
    if (dpi_scale < 1.0f) dpi_scale = 1.0f;
    nk->dpi_scale = dpi_scale;

    nk_init_default(&nk->ctx, 0);
    nk->ctx.clip.copy = clip_copy;
    nk->ctx.clip.paste = clip_paste;
    nk->ctx.clip.userdata = nk_handle_ptr(0);
    nk_buffer_init_default(&nk->cmds);

    /* Load typography per DESIGN_SYSTEM.md */
    nk_font_atlas_init_default(&nk->atlas);
    nk_font_atlas_begin(&nk->atlas);

    const char *segoe = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char *segoe_sb = "C:\\Windows\\Fonts\\seguisb.ttf";
    const char *cascadia = "C:\\Windows\\Fonts\\cascadiamono.ttf";
    const char *consola = "C:\\Windows\\Fonts\\consola.ttf";

    if (s3_file_exists(segoe)) {
        nk->font_body = nk_font_atlas_add_from_file(&nk->atlas, segoe, 14.0f * dpi_scale, NULL);
        nk->font_caption = nk_font_atlas_add_from_file(&nk->atlas, segoe, 11.5f * dpi_scale, NULL);
    }
    if (s3_file_exists(segoe_sb)) {
        nk->font_h1 = nk_font_atlas_add_from_file(&nk->atlas, segoe_sb, 15.5f * dpi_scale, NULL);
    } else if (nk->font_body) {
        nk->font_h1 = nk->font_body;
    }
    if (s3_file_exists(cascadia)) {
        nk->font_mono = nk_font_atlas_add_from_file(&nk->atlas, cascadia, 13.0f * dpi_scale, NULL);
    } else if (s3_file_exists(consola)) {
        nk->font_mono = nk_font_atlas_add_from_file(&nk->atlas, consola, 13.0f * dpi_scale, NULL);
    }

    if (!nk->font_body) {
        nk->font_body = nk_font_atlas_add_default(&nk->atlas, 13.0f * dpi_scale, NULL);
    }
    if (!nk->font_h1) nk->font_h1 = nk->font_body;
    if (!nk->font_caption) nk->font_caption = nk->font_body;
    if (!nk->font_mono) nk->font_mono = nk->font_body;

    int fw = 0, fh = 0;
    const void *img = nk_font_atlas_bake(&nk->atlas, &fw, &fh, NK_FONT_ATLAS_RGBA32);

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)fw;
    td.Height = (UINT)fh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init_d = { img, (UINT)(fw * 4), 0 };
    d3d->device->lpVtbl->CreateTexture2D(d3d->device, &td, &init_d, &nk->font_tex);
    if (nk->font_tex) {
        d3d->device->lpVtbl->CreateShaderResourceView(d3d->device, (ID3D11Resource *)nk->font_tex, NULL, &nk->font_srv);
    }

    nk_font_atlas_end(&nk->atlas, nk_handle_ptr(nk->font_srv), &nk->null_tex);
    if (dpi_scale > 1.01f) {
        if (nk->font_body) nk->font_body->handle.height /= dpi_scale;
        if (nk->font_h1 && nk->font_h1 != nk->font_body) nk->font_h1->handle.height /= dpi_scale;
        if (nk->font_caption && nk->font_caption != nk->font_body) nk->font_caption->handle.height /= dpi_scale;
        if (nk->font_mono && nk->font_mono != nk->font_body) nk->font_mono->handle.height /= dpi_scale;
    }
    nk_style_set_font(&nk->ctx, &nk->font_body->handle);

    /* Compile overlay_gizmo.hlsl for Nuklear 2D rendering */
    char p_gizmo[S3_MAX_PATH_UTF8];
    snprintf(p_gizmo, sizeof(p_gizmo), "%s\\overlay_gizmo.hlsl", shaders_dir);
    wchar_t wpath[S3_MAX_PATH_UTF8];
    s3_utf8_to_wide(p_gizmo, wpath, S3_MAX_PATH_UTF8);

    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    if (SUCCEEDED(D3DCompileFromFile(wpath, NULL, NULL, "VSMain", "vs_5_0", 0, 0, &vsb, &err)) && vsb) {
        d3d->device->lpVtbl->CreateVertexShader(
            d3d->device, vsb->lpVtbl->GetBufferPointer(vsb),
            vsb->lpVtbl->GetBufferSize(vsb), NULL, &nk->vs);
        D3D11_INPUT_ELEMENT_DESC ied[3] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, (UINT)offsetof(S3NkVertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, (UINT)offsetof(S3NkVertex, uv), D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, (UINT)offsetof(S3NkVertex, col), D3D11_INPUT_PER_VERTEX_DATA, 0 }
        };
        d3d->device->lpVtbl->CreateInputLayout(
            d3d->device, ied, 3,
            vsb->lpVtbl->GetBufferPointer(vsb), vsb->lpVtbl->GetBufferSize(vsb),
            &nk->layout);
    }
    SAFE_REL(err);
    SAFE_REL(vsb);

    if (SUCCEEDED(D3DCompileFromFile(wpath, NULL, NULL, "PSMain", "ps_5_0", 0, 0, &psb, &err)) && psb) {
        d3d->device->lpVtbl->CreatePixelShader(
            d3d->device, psb->lpVtbl->GetBufferPointer(psb),
            psb->lpVtbl->GetBufferSize(psb), NULL, &nk->ps);
    }
    SAFE_REL(err);
    SAFE_REL(psb);

    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = sizeof(float) * 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    d3d->device->lpVtbl->CreateBuffer(d3d->device, &cbd, NULL, &nk->cb_proj);

    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    d3d->device->lpVtbl->CreateBlendState(d3d->device, &bd, &nk->blend_state);

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = TRUE;
    rd.DepthClipEnable = TRUE;
    d3d->device->lpVtbl->CreateRasterizerState(d3d->device, &rd, &nk->scissor_rs);

    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    d3d->device->lpVtbl->CreateSamplerState(d3d->device, &sd, &nk->font_samp);

    SDL_StartTextInput(window);
    return S3_OK;
}

void s3_nk_shutdown(S3NuklearBackend *nk) {
    if (!nk) return;
    SDL_StopTextInput(nk->window);
    SAFE_REL(nk->font_samp);
    SAFE_REL(nk->scissor_rs);
    SAFE_REL(nk->blend_state);
    SAFE_REL(nk->ib);
    SAFE_REL(nk->vb);
    SAFE_REL(nk->cb_proj);
    SAFE_REL(nk->layout);
    SAFE_REL(nk->ps);
    SAFE_REL(nk->vs);
    SAFE_REL(nk->font_srv);
    SAFE_REL(nk->font_tex);
    nk_font_atlas_clear(&nk->atlas);
    nk_buffer_free(&nk->cmds);
    nk_free(&nk->ctx);
}

void s3_nk_begin_input(S3NuklearBackend *nk) {
    nk_input_begin(&nk->ctx);
}

bool s3_nk_handle_sdl_event(S3NuklearBackend *nk, const SDL_Event *ev) {
    struct nk_context *ctx = &nk->ctx;
    switch (ev->type) {
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_KEY_DOWN: {
        int down = (ev->type == SDL_EVENT_KEY_DOWN);
        SDL_Keycode sym = ev->key.key;
        SDL_Keymod mod = ev->key.mod;
        int ctrl = (mod & SDL_KMOD_CTRL) != 0;
        if (sym == SDLK_RSHIFT || sym == SDLK_LSHIFT) nk_input_key(ctx, NK_KEY_SHIFT, down);
        else if (sym == SDLK_DELETE) nk_input_key(ctx, NK_KEY_DEL, down);
        else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER) nk_input_key(ctx, NK_KEY_ENTER, down);
        else if (sym == SDLK_TAB) nk_input_key(ctx, NK_KEY_TAB, down);
        else if (sym == SDLK_BACKSPACE) nk_input_key(ctx, NK_KEY_BACKSPACE, down);
        else if (sym == SDLK_HOME) { nk_input_key(ctx, NK_KEY_TEXT_START, down); nk_input_key(ctx, NK_KEY_SCROLL_START, down); }
        else if (sym == SDLK_END) { nk_input_key(ctx, NK_KEY_TEXT_END, down); nk_input_key(ctx, NK_KEY_SCROLL_END, down); }
        else if (sym == SDLK_UP) nk_input_key(ctx, NK_KEY_UP, down);
        else if (sym == SDLK_DOWN) nk_input_key(ctx, NK_KEY_DOWN, down);
        else if (sym == SDLK_LEFT) {
            if (ctrl) nk_input_key(ctx, NK_KEY_TEXT_WORD_LEFT, down);
            else nk_input_key(ctx, NK_KEY_LEFT, down);
        } else if (sym == SDLK_RIGHT) {
            if (ctrl) nk_input_key(ctx, NK_KEY_TEXT_WORD_RIGHT, down);
            else nk_input_key(ctx, NK_KEY_RIGHT, down);
        } else if (ctrl && sym == SDLK_C) nk_input_key(ctx, NK_KEY_COPY, down);
        else if (ctrl && sym == SDLK_V) nk_input_key(ctx, NK_KEY_PASTE, down);
        else if (ctrl && sym == SDLK_X) nk_input_key(ctx, NK_KEY_CUT, down);
        else if (ctrl && sym == SDLK_A) nk_input_key(ctx, NK_KEY_TEXT_SELECT_ALL, down);
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {
        const char *p = ev->text.text;
        while (*p) {
            nk_rune cp = 0;
            int n = nk_utf_decode(p, &cp, 4);
            if (n <= 0) break;
            nk_input_unicode(ctx, cp);
            p += n;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        nk_input_motion(ctx, (int)ev->motion.x, (int)ev->motion.y);
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        int down = (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        int x = (int)ev->button.x;
        int y = (int)ev->button.y;
        if (ev->button.button == SDL_BUTTON_LEFT) {
            if (ev->button.clicks == 2) nk_input_button(ctx, NK_BUTTON_DOUBLE, x, y, down);
            nk_input_button(ctx, NK_BUTTON_LEFT, x, y, down);
        } else if (ev->button.button == SDL_BUTTON_MIDDLE) {
            nk_input_button(ctx, NK_BUTTON_MIDDLE, x, y, down);
        } else if (ev->button.button == SDL_BUTTON_RIGHT) {
            nk_input_button(ctx, NK_BUTTON_RIGHT, x, y, down);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        nk_input_scroll(ctx, nk_vec2(ev->wheel.x, ev->wheel.y));
        return true;
    default:
        return false;
    }
}

void s3_nk_end_input(S3NuklearBackend *nk) {
    nk_input_end(&nk->ctx);
}

void s3_nk_render(S3NuklearBackend *nk, float logical_w, float logical_h) {
    S3D3D11Context *d3d = nk->d3d;
    ID3D11DeviceContext *ctx = d3d->ctx;

    /* Prepare orthographic projection matrix in logical coords mapped onto physical swapchain */
    float w = logical_w > 1.0f ? logical_w : (float)d3d->win_w;
    float h = logical_h > 1.0f ? logical_h : (float)d3d->win_h;
    float sx = (float)d3d->win_w / w;
    float sy = (float)d3d->win_h / h;
    float ortho[4][4] = {
        { 2.0f / w,  0.0f,       0.0f, 0.0f },
        { 0.0f,     -2.0f / h,   0.0f, 0.0f },
        { 0.0f,      0.0f,       0.5f, 0.0f },
        { -1.0f,     1.0f,       0.5f, 1.0f }
    };
    D3D11_MAPPED_SUBRESOURCE ms;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)nk->cb_proj, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
        memcpy(ms.pData, ortho, sizeof(ortho));
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)nk->cb_proj, 0);
    }

    size_t max_vb = 1024u * 1024u;
    size_t max_ib = 512u * 1024u;
    if (!nk->vb || nk->vb_size < max_vb) {
        SAFE_REL(nk->vb);
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = (UINT)max_vb;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d3d->device->lpVtbl->CreateBuffer(d3d->device, &bd, NULL, &nk->vb);
        nk->vb_size = max_vb;
    }
    if (!nk->ib || nk->ib_size < max_ib) {
        SAFE_REL(nk->ib);
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = (UINT)max_ib;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d3d->device->lpVtbl->CreateBuffer(d3d->device, &bd, NULL, &nk->ib);
        nk->ib_size = max_ib;
    }

    D3D11_MAPPED_SUBRESOURCE vms, ims;
    if (FAILED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)nk->vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &vms)) ||
        FAILED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)nk->ib, 0, D3D11_MAP_WRITE_DISCARD, 0, &ims))) {
        nk_clear(&nk->ctx);
        return;
    }

    static const struct nk_draw_vertex_layout_element vlayout[] = {
        { NK_VERTEX_POSITION, NK_FORMAT_FLOAT, NK_OFFSETOF(S3NkVertex, pos) },
        { NK_VERTEX_TEXCOORD, NK_FORMAT_FLOAT, NK_OFFSETOF(S3NkVertex, uv) },
        { NK_VERTEX_COLOR,    NK_FORMAT_R8G8B8A8, NK_OFFSETOF(S3NkVertex, col) },
        { NK_VERTEX_LAYOUT_END }
    };

    struct nk_convert_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.vertex_layout = vlayout;
    cfg.vertex_size = sizeof(S3NkVertex);
    cfg.vertex_alignment = NK_ALIGNOF(S3NkVertex);
    cfg.tex_null = nk->null_tex;
    cfg.circle_segment_count = 22;
    cfg.curve_segment_count = 22;
    cfg.arc_segment_count = 22;
    cfg.global_alpha = 1.0f;
    cfg.shape_AA = NK_ANTI_ALIASING_ON;
    cfg.line_AA = NK_ANTI_ALIASING_ON;

    struct nk_buffer vbuf, ibuf;
    nk_buffer_init_fixed(&vbuf, vms.pData, nk->vb_size);
    nk_buffer_init_fixed(&ibuf, ims.pData, nk->ib_size);
    nk_convert(&nk->ctx, &nk->cmds, &vbuf, &ibuf, &cfg);

    ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)nk->vb, 0);
    ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)nk->ib, 0);

    UINT stride = sizeof(S3NkVertex);
    UINT offset = 0;
    float blend_factor[4] = { 0, 0, 0, 0 };
    ctx->lpVtbl->IASetInputLayout(ctx, nk->layout);
    ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &nk->vb, &stride, &offset);
    ctx->lpVtbl->IASetIndexBuffer(ctx, nk->ib, DXGI_FORMAT_R16_UINT, 0);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->lpVtbl->VSSetShader(ctx, nk->vs, NULL, 0);
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &nk->cb_proj);
    ctx->lpVtbl->PSSetShader(ctx, nk->ps, NULL, 0);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &nk->font_samp);
    ctx->lpVtbl->OMSetBlendState(ctx, nk->blend_state, blend_factor, 0xFFFFFFFFu);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, d3d->ds_disabled, 0);
    ctx->lpVtbl->RSSetState(ctx, nk->scissor_rs);

    UINT idx_offset = 0;
    const struct nk_draw_command *cmd = NULL;
    nk_draw_foreach(cmd, &nk->ctx, &nk->cmds) {
        if (!cmd->elem_count) continue;
        D3D11_RECT sc;
        sc.left = (LONG)(cmd->clip_rect.x * sx);
        sc.top = (LONG)(cmd->clip_rect.y * sy);
        sc.right = (LONG)((cmd->clip_rect.x + cmd->clip_rect.w) * sx + 0.5f);
        sc.bottom = (LONG)((cmd->clip_rect.y + cmd->clip_rect.h) * sy + 0.5f);
        if (sc.left < 0) sc.left = 0;
        if (sc.top < 0) sc.top = 0;
        if (sc.right > d3d->win_w) sc.right = d3d->win_w;
        if (sc.bottom > d3d->win_h) sc.bottom = d3d->win_h;
        if (sc.right <= sc.left || sc.bottom <= sc.top) {
            idx_offset += cmd->elem_count;
            continue;
        }
        ID3D11ShaderResourceView *srv = (ID3D11ShaderResourceView *)cmd->texture.ptr;
        if (!srv) srv = nk->font_srv;
        ctx->lpVtbl->RSSetScissorRects(ctx, 1, &sc);
        ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &srv);
        ctx->lpVtbl->DrawIndexed(ctx, cmd->elem_count, idx_offset, 0);
        idx_offset += cmd->elem_count;
    }

    ID3D11ShaderResourceView *null_srv = NULL;
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &null_srv);
    nk_clear(&nk->ctx);
    nk_buffer_clear(&nk->cmds);
}
