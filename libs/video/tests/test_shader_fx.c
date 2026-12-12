/*
 * test_shader_fx -- rsxc_shader_fx, the effects-quality variants of a
 * fragment program's text (RSX_FX; the port's "Effects quality: High" row).
 *
 *   test_shader_fx [--verbose]
 *
 * On short texts shaped like the two programs the variants are made for
 * (rsx_fx_texts.h): BOX turns the one tap of unit 0 into a call of
 * rsx_fx_box, with the helper before main and N and F as literals (with
 * FXV_ALL, every unit-0 tap of a program, e.g. 16, the helper once, which
 * reads the game's texel grid instead of a box); LINE turns
 * the taps along the line into calls of rsx_fx_line (the first, rsx_fx_line1,
 * also takes the centre's coordinate), declares the step as main's first
 * statement and keeps the centre tap. Each returns the samples it changed. A
 * variant of 0, a shape the variant does not expect, a scale of 100% or less
 * and a buffer too small for the longer text all return 0 and leave the text
 * byte for byte as it was. Whether the variant texts compile is
 * test_gpu_sc_spv's (glslang). Nothing here comes from a game. Exit 0 when
 * everything holds.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsxcore/rsxc_shader.h"
#include "rsx_fx_texts.h"

/* What the runtime library expects from a game's loader. */
uint8_t* vm_base = NULL;

#define CAP (64u * 1024u)

static int g_verbose;
static unsigned long g_checks, g_fail;
static const char* g_ctx = "";

#define CHECK(cond, ...) do { \
        g_checks++; \
        if (!(cond)) { g_fail++; printf("FAIL [%s] ", g_ctx); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

static int count_of(const char* hay, const char* needle)
{
    int n = 0;
    for (const char* p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}

/* text with every `from` replaced by `to`, in a new buffer. */
static char* replaced(const char* text, const char* from, const char* to)
{
    char* out = (char*)calloc(1, CAP);
    size_t o = 0;
    const size_t fl = strlen(from), tl = strlen(to);
    for (const char* p = text; *p; ) {
        if (!strncmp(p, from, fl)) { memcpy(out + o, to, tl); o += tl; p += fl; }
        else out[o++] = *p++;
    }
    return out;
}

static char* load(const char* text)
{
    char* b = (char*)calloc(1, CAP);
    memcpy(b, text, strlen(text) + 1);
    return b;
}

/* fx on a copy: the result, and whether the text stayed as it was. */
static int run(const char* text, u32 cap, u32 fxv, char** out)
{
    char* b = load(text);
    const int k = rsxc_shader_fx(b, cap, fxv);
    *out = b;
    return k;
}

static void expect_untouched(const char* what, const char* text, u32 cap, u32 fxv)
{
    char* b;
    g_ctx = what;
    const int k = run(text, cap, fxv, &b);
    CHECK(k == 0, "changed %d samples, expected 0", k);
    CHECK(!strcmp(b, text), "the text changed");
    free(b);
}

static void test_box(void)
{
    static const struct { u32 pct; const char* f; unsigned n; } cases[] = {
        { 101, "2.0200", 2 }, { 150, "3.0000", 2 }, { 200, "4.0000", 2 }, { 300, "6.0000", 3 },
        { 450, "9.0000", 5 }, { 800, "16.0000", 8 },
    };
    for (unsigned c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        char what[64];
        snprintf(what, sizeof what, "box %u%%", cases[c].pct);
        g_ctx = what;
        char* b;
        const int k = run(k_fx_box_text, CAP, FXV_BOX | cases[c].pct, &b);
        CHECK(k == 1, "changed %d, expected 1", k);
        CHECK(!strstr(b, "rsx_tex[0].Sample("), "the tap is still a Sample");
        CHECK(count_of(b, "rsx_fx_box(rsx_tex[0], rsx_samp[0], ((input.tc1).xyzw).xy * rsx_texscale[0].xy)") == 1,
              "the call is not as expected");
        char want[64];
        snprintf(want, sizeof want, "(%s / %u.0) / float2(w, h)", cases[c].f, cases[c].n);
        CHECK(strstr(b, want) != NULL, "the helper lacks '%s'", want);
        snprintf(want, sizeof want, "i < %u; i++", cases[c].n);
        CHECK(strstr(b, want) != NULL, "the helper lacks '%s'", want);
        snprintf(want, sizeof want, "return a / %u.0;", cases[c].n * cases[c].n);
        CHECK(strstr(b, want) != NULL, "the helper lacks '%s'", want);
        const char* hp = strstr(b, "float4 rsx_fx_box(");
        const char* mp = strstr(b, "float4 main(");
        CHECK(hp && mp && hp < mp, "the helper is not before main");
        CHECK(strstr(b, "SampleLevel") != NULL, "no SampleLevel");
        /* the rest of the text is as it was: everything from main's line on, but the call */
        CHECK(strstr(b, "float4 _o = r[0];") != NULL, "the body changed");
        /* a second variant of the changed text finds no tap to change */
        char* b2 = load(b);
        CHECK(rsxc_shader_fx(b2, CAP, FXV_BOX | cases[c].pct) == 0, "the variant of a variant changed it");
        CHECK(!strcmp(b, b2), "the variant of a variant is not the same text");
        free(b2);
        free(b);
    }
    /* the other spellings of unit 0 */
    {
        char* a = replaced(k_fx_box_text, "rsx_tex[0].Sample(rsx_samp[0],", "rsx_tex0.Sample(rsx_samp[0],");
        char* b;
        g_ctx = "box, rsx_tex0";
        CHECK(run(a, CAP, FXV_BOX | 200u, &b) == 1, "rsx_tex0 not changed");
        CHECK(strstr(b, "rsx_fx_box(rsx_tex0, rsx_samp[0], ") != NULL, "rsx_tex0's call");
        free(b);
        char* c = replaced(a, "rsx_samp[0]", "rsx_samp0");
        g_ctx = "box, rsx_samp0";
        CHECK(run(c, CAP, FXV_BOX | 200u, &b) == 1, "rsx_samp0 not changed");
        CHECK(strstr(b, "rsx_fx_box(rsx_tex0, rsx_samp0, ") != NULL, "rsx_samp0's call");
        free(b); free(a); free(c);
    }
    /* a swizzle after the tap, and parentheses in the coordinate, stay */
    {
        char* a = replaced(k_fx_box_text, "((input.tc1).xyzw).xy * rsx_texscale[0].xy);",
                           "(float4(((input.tc1).xy), 0.0, 1.0)).xy * rsx_texscale[0].xy)).xyzw;");
        char* a2 = replaced(a, "rsx_tex[0].Sample(", "(rsx_tex[0].Sample(");
        char* b;
        g_ctx = "box, parentheses";
        CHECK(run(a2, CAP, FXV_BOX | 200u, &b) == 1, "not changed");
        CHECK(strstr(b, "(float4(((input.tc1).xy), 0.0, 1.0)).xy * rsx_texscale[0].xy)).xyzw;") != NULL,
              "the coordinate or what follows changed");
        free(b); free(a); free(a2);
    }
}

static void test_line(void)
{
    char* b;
    g_ctx = "line";
    const int k = run(k_fx_line_text, CAP, FXV_LINE, &b);
    CHECK(k == 7, "changed %d, expected 7", k);
    CHECK(count_of(b, "rsx_fx_line1(") == 1 + 1, "rsx_fx_line1: %d (its definition and one call)", count_of(b, "rsx_fx_line1("));
    CHECK(count_of(b, "rsx_fx_line(") == 6 + 2, "rsx_fx_line: %d (its definition, rsx_fx_line1's call and six taps)",
          count_of(b, "rsx_fx_line("));
    CHECK(count_of(b, ", _fx_d)") == 7, "_fx_d is passed %d times, not 7", count_of(b, ", _fx_d)"));
    CHECK(count_of(b, "rsx_tex0.Sample(") == 1, "%d unit-0 Sample calls left, the centre's alone", count_of(b, "rsx_tex0.Sample("));
    CHECK(strstr(b, "rsx_tex0.Sample(rsx_samp[0], ((input.tc1).xyzw).xy * rsx_texscale[0].xy);\n    float4 _o") != NULL,
          "the centre tap changed");
    CHECK(strstr(b, "rsx_tex1.Sample(rsx_samp[1], ((input.tc0).xyzw).xy * rsx_texscale[1].xy)") != NULL,
          "the depth read changed");
    CHECK(count_of(b, "float2 _fx_d = (float2)0;") == 1, "the step is not declared once");
    const char* mp = strstr(b, "float4 main(PSInput input) : SV_TARGET {\n    float2 _fx_d = (float2)0;");
    CHECK(mp != NULL, "the step is not main's first statement");
    const char* hp = strstr(b, "float4 rsx_fx_line(");
    CHECK(hp && mp && hp < mp, "the helpers are not before main");
    /* the first tap, in text order, takes the centre's coordinate and writes the step */
    const char* first = strstr(b, "rsx_fx_line1(rsx_tex0, rsx_samp[0], (r[2]).xy * rsx_texscale[0].xy, "
                                  "((input.tc1).xyzw).xy * rsx_texscale[0].xy, _fx_d)");
    const char* second = strstr(mp ? mp : b, "rsx_fx_line(rsx_tex0");
    CHECK(first != NULL, "the first tap is not the one that writes the step");
    CHECK(first && second && first < second, "the first tap is not first");
    free(b);

    /* texture and sampler spelled the other ways */
    {
        char* a = replaced(k_fx_line_text, "rsx_samp[0]", "rsx_samp0");
        g_ctx = "line, rsx_samp0";
        CHECK(run(a, CAP, FXV_LINE, &b) == 7, "rsx_samp0 not changed");
        free(b); free(a);
    }
}

static void test_shapes(void)
{
    char* t;
    /* nothing asked */
    expect_untouched("fxv 0", k_fx_box_text, CAP, 0);
    expect_untouched("fxv 0, line", k_fx_line_text, CAP, 0);
    expect_untouched("an unknown bit", k_fx_box_text, CAP, 0x10000000u | 200u);
    expect_untouched("all without box", k_fx_box_text, CAP, FXV_ALL | 200u);
    /* BOX: the scale at or below 100%, none, or past 800% */
    expect_untouched("box 100%", k_fx_box_text, CAP, FXV_BOX | 100u);
    expect_untouched("box 0%", k_fx_box_text, CAP, FXV_BOX);
    expect_untouched("box 801%", k_fx_box_text, CAP, FXV_BOX | 801u);
    /* BOX on the program with 8 taps of unit 0; LINE on the one with one */
    expect_untouched("box on the line program", k_fx_line_text, CAP, FXV_BOX | 200u);
    expect_untouched("line on the box program", k_fx_box_text, CAP, FXV_LINE);
    /* LINE with two centre taps, and with none */
    t = replaced(k_fx_line_text, "(r[2]).xy * rsx_texscale[0].xy", "((input.tc2).xyzw).xy * rsx_texscale[0].xy");
    expect_untouched("line, two centres", t, CAP, FXV_LINE);
    free(t);
    t = replaced(k_fx_line_text, "((input.tc1).xyzw).xy * rsx_texscale[0].xy", "(r[1]).xy * rsx_texscale[0].xy");
    expect_untouched("line, no centre", t, CAP, FXV_LINE);
    free(t);
    /* no main */
    t = replaced(k_fx_box_text, "main(", "entry(");
    expect_untouched("no main", t, CAP, FXV_BOX | 200u);
    free(t);
    /* unit 0 read as depth, or as a cube */
    t = replaced(k_fx_box_text, "rsx_tex[0].Sample(", "rsx_d2c(rsx_tex[0].Sample(");
    expect_untouched("unit 0 as depth", t, CAP, FXV_BOX | 200u);
    free(t);
    t = replaced(k_fx_box_text, "Texture2D    rsx_tex[16] : register(t0);\n",
                 "TextureCube rsx_tex0 : register(t0);\n");
    expect_untouched("unit 0 a cube", t, CAP, FXV_BOX | 200u);
    free(t);
    /* a text with no unit-0 tap at all */
    t = replaced(k_fx_box_text, "rsx_tex[0].Sample(rsx_samp[0],", "rsx_tex[3].Sample(rsx_samp[3],");
    expect_untouched("no unit-0 tap", t, CAP, FXV_BOX | 200u);
    expect_untouched("no unit-0 tap, line", t, CAP, FXV_LINE);
    free(t);
    /* NULL and a zero capacity */
    g_ctx = "NULL";
    CHECK(rsxc_shader_fx(NULL, CAP, FXV_BOX | 200u) == 0, "NULL changed");
    expect_untouched("cap 0", k_fx_box_text, 0, FXV_BOX | 200u);
}

/* FXV_ALL: every unit-0 tap becomes the box average, the helper once. */
static void test_all(void)
{
    static const u32 pcts[] = { 150u, 200u, 800u };
    for (unsigned c = 0; c < sizeof pcts / sizeof pcts[0]; c++) {
        char what[64];
        char* b;
        snprintf(what, sizeof what, "all %u%%", pcts[c]);
        g_ctx = what;
        const int k = run(k_fx_spread_text, CAP, FXV_BOX | FXV_ALL | pcts[c], &b);
        CHECK(k == 16, "changed %d, expected 16", k);
        CHECK(!strstr(b, "rsx_tex[0].Sample("), "a tap is still a Sample");
        CHECK(count_of(b, "rsx_fx_box(rsx_tex[0], rsx_samp[0], ") == 16, "%d calls, not 16",
              count_of(b, "rsx_fx_box(rsx_tex[0], rsx_samp[0], "));
        CHECK(count_of(b, "float4 rsx_fx_box(") == 1, "the helper is not made once");
        const char* hp = strstr(b, "float4 rsx_fx_box(");
        const char* mp = strstr(b, "float4 main(");
        CHECK(hp && mp && hp < mp, "the helper is not before main");
        if (hp && mp && hp < mp) {
            /* the helper reads the game's texel grid: its size, m samples a side per game texel */
            static const char* const g[] = { "* 0.666667;", "* 0.500000;", "* 0.125000;" };
            static const char* const m[] = { "x < 1;", "x < 1;", "x < 4;" };
            CHECK(strstr(hp, "floor(p)") && strstr(hp, g[c]) && strstr(hp, m[c]),
                  "the helper is not the game-grid read (%s, %s)", g[c], m[c]);
            /* without the helper, the text is the original with each tap's call renamed */
            char* cut = (char*)calloc(1, CAP);
            memcpy(cut, b, (size_t)(hp - b));
            strcpy(cut + (hp - b), mp);
            char* want = replaced(k_fx_spread_text, "rsx_tex[0].Sample(rsx_samp[0], ",
                                  "rsx_fx_box(rsx_tex[0], rsx_samp[0], ");
            CHECK(!strcmp(cut, want), "the rest of the text changed");
            free(cut); free(want);
        }
        free(b);
    }
    /* BOX alone wants one tap; the scale gate and the wrong shapes are as for BOX */
    expect_untouched("box without all, 16 taps", k_fx_spread_text, CAP, FXV_BOX | 200u);
    expect_untouched("all 100%", k_fx_spread_text, CAP, FXV_BOX | FXV_ALL | 100u);
    expect_untouched("all 801%", k_fx_spread_text, CAP, FXV_BOX | FXV_ALL | 801u);
    {
        char* t = replaced(k_fx_spread_text, "rsx_tex[0].Sample(rsx_samp[0],", "rsx_tex[3].Sample(rsx_samp[3],");
        expect_untouched("all, no unit-0 tap", t, CAP, FXV_BOX | FXV_ALL | 200u);
        free(t);
        t = replaced(k_fx_spread_text, "rsx_tex[0].Sample(", "rsx_d2c(rsx_tex[0].Sample(");
        expect_untouched("all, unit 0 as depth", t, CAP, FXV_BOX | FXV_ALL | 200u);
        free(t);
        /* a tap whose coordinate holds another unit-0 tap: the inner one starts
         * before the outer one's end, so the text stays as it was */
        t = replaced(k_fx_spread_text, "((input.tc0).xyzw).xy * rsx_texscale",
                     "rsx_tex[0].Sample(rsx_samp[0], ((input.tc0).xyzw).xy).xy * rsx_texscale");
        expect_untouched("all, a tap inside a tap", t, CAP, FXV_BOX | FXV_ALL | 200u);
        free(t);
        t = replaced(k_fx_spread_text, "Texture2D    rsx_tex[16] : register(t0);", "TextureCube rsx_tex0 : register(t0);");
        expect_untouched("all, unit 0 a cube", t, CAP, FXV_BOX | FXV_ALL | 200u);
        free(t);
    }
    /* with one tap, ALL is BOX; with the line program's 8 unit-0 taps, all 8 */
    {
        char* b;
        g_ctx = "all, one tap";
        CHECK(run(k_fx_box_text, CAP, FXV_BOX | FXV_ALL | 200u, &b) == 1, "one tap not changed");
        free(b);
        g_ctx = "all, the line program";
        CHECK(run(k_fx_line_text, CAP, FXV_BOX | FXV_ALL | 200u, &b) == 8, "8 taps not changed");
        CHECK(strstr(b, "rsx_tex1.Sample(rsx_samp[1], ") != NULL, "the depth read changed");
        free(b);
    }
    /* a buffer one byte short of the longer text */
    {
        char* full;
        g_ctx = "cap, all";
        CHECK(run(k_fx_spread_text, CAP, FXV_BOX | FXV_ALL | 200u, &full) == 16, "not changed with room");
        const u32 need = (u32)strlen(full) + 1;
        free(full);
        expect_untouched("cap, all", k_fx_spread_text, need - 1, FXV_BOX | FXV_ALL | 200u);
        char* b;
        g_ctx = "cap, all";
        CHECK(run(k_fx_spread_text, need, FXV_BOX | FXV_ALL | 200u, &b) == 16, "not changed with exactly the room");
        free(b);
    }
}

/* The longer text needs a buffer of its size: one byte less and the text is as it was. */
static void test_cap(void)
{
    static const struct { const char* what; const char* text; u32 fxv; } c[] = {
        { "cap, box", k_fx_box_text, FXV_BOX | 300u },
        { "cap, line", k_fx_line_text, FXV_LINE },
    };
    for (unsigned i = 0; i < 2; i++) {
        char* full;
        g_ctx = c[i].what;
        CHECK(run(c[i].text, CAP, c[i].fxv, &full) > 0, "not changed with room");
        const u32 need = (u32)strlen(full) + 1;
        free(full);
        expect_untouched(c[i].what, c[i].text, need - 1, c[i].fxv);
        expect_untouched(c[i].what, c[i].text, (u32)strlen(c[i].text) + 1, c[i].fxv);
        char* b;
        g_ctx = c[i].what;
        CHECK(run(c[i].text, need, c[i].fxv, &b) > 0, "not changed with exactly the room it needs");
        CHECK(strlen(b) + 1 == need, "the length is not the one with room");
        free(b);
    }
}

/* FXV_PCF: each compare tap of a shadow receiver becomes rsx_pcf, with the step and the cells as literals; text
 * without a compare tap, a scale or cells of 0, and a buffer too small leave it as it was. */
static void test_pcf(void)
{
    char* b;
    g_ctx = "pcf 100%";
    CHECK(run(k_fx_pcf_text, CAP, FXV_PCF_MAKE(100, 2, 15), &b) == 2, "not both compare taps");
    CHECK(count_of(b, "rsx_pcf(rsx_tex1, rsx_samp1, (input.tc1).xy, (input.tc1).z).xxxx") == 1, "the TEX form");
    CHECK(count_of(b, "rsx_pcf(rsx_tex1, rsx_samp1, (input.tc2).xy / (input.tc2).w, ") == 1, "the TXP form");
    CHECK(count_of(b, "float rsx_pcf(") == 1, "the helper not once");
    CHECK(strstr(b, "float rsx_pcf(") < strstr(b, " main("), "the helper not before main");
    CHECK(count_of(b, "ts * 1.500000") == 1, "the step at 1x is not 1.5 texels");
    CHECK(count_of(b, "floor(uv * 2.0)") == 1, "the cells");
    CHECK(count_of(b, "rsx_tex0.Sample(rsx_samp0,") == 1, "the colour tap changed");
    free(b);
    g_ctx = "pcf 400%";
    CHECK(run(k_fx_pcf_text, CAP, FXV_PCF_MAKE(400, 2, 15), &b) == 2, "not both compare taps");
    CHECK(count_of(b, "ts * 6.000000") == 1, "the step at 4x is not 6 texels (1.5 game texels)");
    free(b);
    g_ctx = "pcf 1 cell";
    CHECK(run(k_fx_pcf_text, CAP, FXV_PCF_MAKE(200, 1, 10), &b) == 2, "not both compare taps");
    CHECK(count_of(b, "ts * 2.000000") == 1 && count_of(b, "floor(uv * 1.0)") == 1, "step or cells");
    free(b);
    expect_untouched("pcf, no compare tap", k_fx_box_text, CAP, FXV_PCF_MAKE(100, 2, 15));
    expect_untouched("pcf, no compare tap (line)", k_fx_line_text, CAP, FXV_PCF_MAKE(100, 2, 15));
    expect_untouched("pcf, scale 0", k_fx_pcf_text, CAP, FXV_PCF_MAKE(0, 2, 15));
    expect_untouched("pcf, cells 0", k_fx_pcf_text, CAP, FXV_PCF_MAKE(100, 0, 15));
    expect_untouched("pcf, radius 0", k_fx_pcf_text, CAP, FXV_PCF_MAKE(100, 2, 0));
    expect_untouched("pcf off, the receiver", k_fx_pcf_text, CAP, 0);
    g_ctx = "pcf cap";
    CHECK(run(k_fx_pcf_text, CAP, FXV_PCF_MAKE(100, 2, 15), &b) == 2, "not changed with room");
    const u32 need = (u32)strlen(b) + 1;
    free(b);
    expect_untouched("pcf cap", k_fx_pcf_text, need - 1, FXV_PCF_MAKE(100, 2, 15));
    g_ctx = "pcf cap";
    CHECK(run(k_fx_pcf_text, need, FXV_PCF_MAKE(100, 2, 15), &b) == 2, "not changed with exactly the room");
    free(b);
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--verbose")) g_verbose = 1;
    test_box();
    test_line();
    test_shapes();
    test_all();
    test_cap();
    test_pcf();
    if (g_verbose) {
        char* b;
        run(k_fx_box_text, CAP, FXV_BOX | 200u, &b);
        printf("---- box 200%%\n%s", b);
        free(b);
        run(k_fx_line_text, CAP, FXV_LINE, &b);
        printf("---- line\n%s", b);
        free(b);
    }
    printf("test_shader_fx: %lu checks, %lu failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
