cbuffer GizmoConstants : register(b0) {
    float4x4 proj;
};

struct VSIn {
    float2 pos   : POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR0;
};

struct VSOut {
    float4 pos   : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float4 color : COLOR0;
};

Texture2D<float4> tex_ui : register(t0);
SamplerState      samp_ui : register(s0);

VSOut VSMain(VSIn inp) {
    VSOut o;
    o.pos = mul(proj, float4(inp.pos, 0.0, 1.0));
    o.uv = inp.uv;
    o.color = inp.color;
    return o;
}

float4 PSMain(VSOut inp) : SV_Target {
    return inp.color * tex_ui.Sample(samp_ui, inp.uv);
}
