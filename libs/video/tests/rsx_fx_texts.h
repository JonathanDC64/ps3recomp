/*
 * rsx_fx_texts.h -- two fragment program texts shaped like the ones the
 * effects-quality variants (RSX_FX, rsxc_shader_fx) are made for, for
 * test_shader_fx.c and test_gpu_sc_spv.c. Written as the decompiler and
 * fp_bind_b1 write them (the declarations, the sample's texel scale), with
 * nothing from a game.
 *
 *   k_fx_box_text   fp 0xB41801's shape: one tap of unit 0 at an interpolant.
 *   k_fx_spread_text  fp 0xB41881's shape (a depth-of-field blur pass): 16 taps
 *                   of unit 0, 8 at the interpolants (.xy and .zw of tc0-tc3),
 *                   8 more at those plus constants.
 *   k_fx_line_text  fp 0xB40D01's shape: a depth read on unit 1, 7 taps of
 *                   unit 0 along a line, then the centre tap, with the
 *                   textures declared one by one (rsx_tex0).
 *   k_fx_pcf_text   a shadow receiver's shape (FXV_PCF): a colour tap of
 *                   unit 0 and two depth-compare taps of unit 1 (the TEX and
 *                   the TXP forms), the samplers declared one by one as the
 *                   decompiler does once a unit compares (rsx_samp1).
 */
#ifndef RSX_FX_TEXTS_H
#define RSX_FX_TEXTS_H

#define FX_TEST_HEAD \
    "struct PSInput {\n" \
    "    float4 position : SV_POSITION; float4 col0 : COLOR0; float4 col1 : COLOR1;\n" \
    "    float4 fog : FOG;\n" \
    "    float4 tc0:TEXCOORD0; float4 tc1:TEXCOORD1; float4 tc2:TEXCOORD2; float4 tc3:TEXCOORD3;\n" \
    "    float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n" \
    "};\n"

#define FX_TEST_TAIL_DECL \
    "SamplerState rsx_samp[16] : register(s0);\n" \
    "cbuffer PSConstants : register(b1) {\n" \
    "    float4 rsx_texscale[16];\n" \
    "    float4 rsx_alphatest;   /* x enable, y reference, z function - 0x200 */\n" \
    "    float4 fp_constants[128];\n" \
    "};\n"

static const char k_fx_box_text[] =
    FX_TEST_HEAD
    "Texture2D    rsx_tex[16] : register(t0);\n"
    FX_TEST_TAIL_DECL
    "float4 main(PSInput input) : SV_TARGET {\n"
    "    float4 r[48]; float4 h[48];\n"
    "    r[0] = rsx_tex[0].Sample(rsx_samp[0], ((input.tc1).xyzw).xy * rsx_texscale[0].xy);\n"
    "    float4 _o = r[0];\n"
    "    return (_o == _o) ? _o : (float4)0;\n"
    "}\n";

#define FX_TEST_TAP(k) \
    "    r[2] = float4(r[1].zw + r[1].xy * " #k ".0, 0.0, 0.0);\n" \
    "    r[3] += rsx_tex0.Sample(rsx_samp[0], (r[2]).xy * rsx_texscale[0].xy);\n"

static const char k_fx_line_text[] =
    FX_TEST_HEAD
    "Texture2D   rsx_tex0 : register(t0);\n"
    "Texture2D<float> rsx_tex1 : register(t1);\n"
    "Texture2D   rsx_tex2 : register(t2);\n"
    "float4 rsx_d2c(float d) {\n"
    "    const uint v = (uint)round(saturate(d) * 16777215.0);\n"
    "    return float4((v >> 8) & 255u, v & 255u, 0u, (v >> 16) & 255u) / 255.0;\n"
    "}\n"
    FX_TEST_TAIL_DECL
    "float4 main(PSInput input) : SV_TARGET {\n"
    "    float4 r[48]; float4 h[48];\n"
    "    r[0] = rsx_d2c(rsx_tex1.Sample(rsx_samp[1], ((input.tc0).xyzw).xy * rsx_texscale[1].xy));\n"
    "    r[1] = float4(input.tc1.xy * 0.001, input.tc1.xy) * r[0].x;\n"
    "    r[3] = (float4)0;\n"
    FX_TEST_TAP(1) FX_TEST_TAP(2) FX_TEST_TAP(3) FX_TEST_TAP(4) FX_TEST_TAP(5) FX_TEST_TAP(6) FX_TEST_TAP(7)
    "    r[3] += rsx_tex0.Sample(rsx_samp[0], ((input.tc1).xyzw).xy * rsx_texscale[0].xy);\n"
    "    float4 _o = r[3] / 8.0;\n"
    "    return (_o == _o) ? _o : (float4)0;\n"
    "}\n";


#define FX_TEST_SPREAD_TAP(c) \
    "    r[1] += rsx_tex[0].Sample(rsx_samp[0], " c " * rsx_texscale[0].xy);\n"
#define FX_TEST_SPREAD_TAPS(t) \
    FX_TEST_SPREAD_TAP("((input.tc" #t ").xyzw).xy") FX_TEST_SPREAD_TAP("((input.tc" #t ").zwzz).xy")

static const char k_fx_spread_text[] =
    FX_TEST_HEAD
    "Texture2D    rsx_tex[16] : register(t0);\n"
    FX_TEST_TAIL_DECL
    "float4 main(PSInput input) : SV_TARGET {\n"
    "    float4 r[48]; float4 h[48];\n"
    "    r[1] = (float4)0;\n"
    FX_TEST_SPREAD_TAPS(0) FX_TEST_SPREAD_TAPS(1) FX_TEST_SPREAD_TAPS(2) FX_TEST_SPREAD_TAPS(3)
    "    r[0] = input.tc0 + fp_constants[0];\n"
    FX_TEST_SPREAD_TAP("((r[0]).xyzw).xy") FX_TEST_SPREAD_TAP("((r[0]).zwzz).xy")
    "    r[0] = input.tc1 + fp_constants[1];\n"
    FX_TEST_SPREAD_TAP("((r[0]).xyzw).xy") FX_TEST_SPREAD_TAP("((r[0]).zwzz).xy")
    "    r[0] = input.tc2 + fp_constants[2];\n"
    FX_TEST_SPREAD_TAP("((r[0]).xyzw).xy") FX_TEST_SPREAD_TAP("((r[0]).zwzz).xy")
    "    r[0] = input.tc3 + fp_constants[3];\n"
    FX_TEST_SPREAD_TAP("((r[0]).xyzw).xy") FX_TEST_SPREAD_TAP("((r[0]).zwzz).xy")
    "    float4 _o = r[1] / 16.0;\n"
    "    return (_o == _o) ? _o : (float4)0;\n"
    "}\n";

static const char k_fx_pcf_text[] =
    FX_TEST_HEAD
    "Texture2D   rsx_tex0 : register(t0);\n"
    "Texture2D<float> rsx_tex1 : register(t1);\n"
    "SamplerState rsx_samp0 : register(s0);\n"
    "SamplerComparisonState rsx_samp1 : register(s1);\n"
    "cbuffer PSConstants : register(b1) {\n"
    "    float4 rsx_texscale[16];\n"
    "    float4 rsx_alphatest;   /* x enable, y reference, z function - 0x200 */\n"
    "    float4 fp_constants[128];\n"
    "};\n"
    "float4 main(PSInput input) : SV_TARGET {\n"
    "    float4 r[48]; float4 h[48];\n"
    "    r[0] = rsx_tex0.Sample(rsx_samp0, ((input.tc0).xyzw).xy * rsx_texscale[0].xy);\n"
    "    r[1] = rsx_tex1.SampleCmpLevelZero(rsx_samp1, (input.tc1).xy, (input.tc1).z).xxxx;\n"
    "    r[2] = rsx_tex1.SampleCmpLevelZero(rsx_samp1, (input.tc2).xy / (input.tc2).w, "
    "(input.tc2).z / (input.tc2).w).xxxx;\n"
    "    float4 _o = r[0] * (r[1] + r[2]) * 0.5;\n"
    "    return (_o == _o) ? _o : (float4)0;\n"
    "}\n";

#endif
