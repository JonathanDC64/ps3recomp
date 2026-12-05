/*
 * ps3recomp - the RSX shader texts, for the portable renderer (rsxcore)
 *
 * The HLSL the D3D12 renderer (rsx_d3d12_backend.c) compiles for a guest
 * program, built here without D3D12: the same functions, copied line for
 * line, so the same program and draw state give the same text and the same
 * shader cache key (copy_manifest.txt lists the ranges). The static names
 * are the original's; what other files call is exported as rsxc_*.
 * libs/video/tests/test_shader_text_identity.c holds the copies to today's
 * exports byte for byte.
 *
 * Left out: the debug rewrites of a draw's fragment text (FP_ONE, FP_SHOW,
 * FP_IDCOLOR, FP_TEX, FP_KILL, FP_FORCE, FP_SUB) and the dumps (VP_DUMP,
 * RSX_DBG_VP, FP_DUMP, FP_PICK, FP_LIST, CUBEKEYDBG); the draw-state parts
 * (the VS cache and its memo, dr_uvclamp, dr_hdrv and the HDR scene marks),
 * which go with the draw record.
 */
#if defined(PS3RECOMP_RSX_HAL)

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps3emu/ps3_knob.h"
#include "../rsx_commands.h"        /* rsx_state */
#include "../rsx_fp_decompiler.h"
#include "../gpu/gpu_shader.h"      /* the cache directory and key */
#include "rsxc_shader.h"

#ifndef MAX_PATH
#define MAX_PATH 260   /* Windows' value, which the copied buffers are sized by */
#endif
#ifndef RSX_FP_UNITS
#define RSX_FP_UNITS      16
#endif
#ifndef FPCB_KMAX
#define FPCB_KMAX         128
#define PL_MAX_LIGHTS     4     /* rsxc_pl.inc */
#define PL_ID_K           124
#endif

/* The shader cache's directory and key are the compile service's
 * (gpu_shader.c holds the copies of shader_cache_dir and shader_key). */
static const char* shader_cache_dir(void) { return gpu_sc_cache_dir(); }
static u64 shader_key(const char* src, size_t n, const char* profile)
{
    return gpu_sc_key(src, n, profile);
}

static u64 fnv_bytes(u64 h, const void* p, size_t n)
{
    for (size_t i = 0; i < n; i++) { h ^= ((const u8*)p)[i]; h *= 1099511628211ull; }
    return h;
}

/* The debug rewrites below (FP_ONE, FP_SHOW, FP_IDCOLOR, FP_TEX, FP_KILL) edit
 * the colour-0 output of a translated program. Its spelling depends on the
 * decompiler version: "_po.c0 = X;" (older), "float4 _o = X;" (one target) or
 * "float4 _o0 = X;" (several). They anchored on the first only and silently did
 * nothing with the current decompiler. Returns the start of X (or of the whole
 * statement with want_stmt) and sets *end to its ';', or NULL. */
static char* fp_out_anchor(char* hlsl, char** end, int want_stmt)
{
    static const char* const pats[] = { "_po.c0 = ", "float4 _o = ", "float4 _o0 = " };
    for (int i = 0; i < 3; i++) {
        char* rp = strstr(hlsl, pats[i]);
        char* semi = rp ? strchr(rp, ';') : NULL;
        if (semi) { *end = semi; return want_stmt ? rp : rp + strlen(pats[i]); }
    }
    return NULL;
}

/* Replace the colour-0 expression with expr. Returns 1 if it was replaced. */
static int fp_set_out(char* hlsl, size_t cap, const char* expr)
{
    char* semi; char* rp = fp_out_anchor(hlsl, &semi, 0);
    if (!rp) return 0;
    size_t newlen = strlen(expr), tail = strlen(semi) + 1;
    if ((size_t)(rp - hlsl) + newlen + tail >= cap) return 0;
    memmove(rp + newlen, semi, tail);
    memcpy(rp, expr, newlen);
    return 1;
}

/* Insert `ins` in front of the ')' that closes the call whose '(' is at open.
 * Returns the position just past the inserted text, or NULL. */
static char* hlsl_insert_before_close(char* hlsl, size_t cap, char* open, const char* ins)
{
    int depth = 0;
    char* p = open;
    for (; *p; p++) {
        if (*p == '(') depth++;
        else if (*p == ')') { if (--depth == 0) break; }
    }
    if (*p != ')') return NULL;
    const size_t il = strlen(ins), used = strlen(hlsl);
    if (used + il + 1 > cap) return NULL;
    memmove(p + il, p, used - (size_t)(p - hlsl) + 1);
    memcpy(p, ins, il);
    return p + il;
}

/* Wire a decompiled program to this backend's per-draw b1 slot (see
 * VP_FPCB_STRIDE and vp_record_cb):
 *  - its cbuffer declaration becomes the b1 layout (texel scales, alpha test,
 *    inline constants);
 *  - each 2D Sample() coordinate is multiplied by rsx_texscale[unit], which is
 *    1/size for a texture addressed in texels (format bit 0x40) and 1 otherwise;
 *  - the alpha test runs on colour target 0 before returning (D3D12 has no
 *    fixed-function one). Its state is per draw, so the pipeline key does not
 *    need it.
 * The previous decompiler emitted the scale and test itself; the current one
 * leaves them to the backend, and this path had lost both. Returns 0 on
 * failure (buffer too small or an unexpected program shape). */
static int fp_bind_b1(char* hlsl, size_t cap, u32 cube_mask, int buffered)
{
    static const char decl[] =
        "cbuffer PSConstants : register(b1) {\n"
        "    float4 rsx_texscale[16];\n"
        "    float4 rsx_alphatest;   /* x enable, y reference, z function - 0x200 */\n"
        "    float4 fp_constants[128];\n"
        "};\n"
        "bool rsx_alpha_pass(float a) {\n"
        "    const float r = rsx_alphatest.y; const int f = (int)rsx_alphatest.z;\n"
        "    return f == 1 ? a < r : f == 2 ? a == r : f == 3 ? a <= r :\n"
        "           f == 4 ? a > r : f == 5 ? a != r : f == 6 ? a >= r : f == 7;\n"
        "}\n";
    /* Replace the decompiler's declaration, or add ours in front of main. */
    char* at = strstr(hlsl, "cbuffer PSConstants : register(b1) {");
    char* end = at ? strstr(at, "};\n") : NULL;
    if (at && !end) return 0;
    if (!buffered && at) return 0;
    if (!at) {
        at = strstr(hlsl, "float4 main(");
        if (!at) at = strstr(hlsl, "struct PSOutput {");
        if (!at) return 0;
        end = at;
    } else {
        end += 3;
    }
    {
        const size_t dl = sizeof(decl) - 1, used = strlen(hlsl);
        const size_t old = (size_t)(end - at);
        if (used - old + dl + 1 > cap) return 0;
        memmove(at + dl, end, used - (size_t)(end - hlsl) + 1);
        memcpy(at, decl, dl);
    }
    /* Texel scale on every 2D Sample() of each unit. */
    for (u32 u = 0; u < RSX_FP_UNITS; u++) {
        if ((cube_mask >> u) & 1u) continue;
        /* Every spelling the decompiler emits for a 2D unit: a program with a
         * shadow unit declares its samplers one by one (rsx_sampN). */
        char needle[3][48], ins[32];
        snprintf(needle[0], sizeof needle[0], "rsx_tex[%u].Sample(rsx_samp[%u],", u, u);
        snprintf(needle[1], sizeof needle[1], "rsx_tex%u.Sample(rsx_samp[%u],", u, u);
        snprintf(needle[2], sizeof needle[2], "rsx_tex%u.Sample(rsx_samp%u,", u, u);
        snprintf(ins, sizeof ins, " * rsx_texscale[%u].xy", u);
        for (int k = 0; k < 3; k++) {
            char* from = hlsl;
            char* hit;
            while ((hit = strstr(from, needle[k])) != NULL) {
                char* open = strchr(hit, '(');
                from = open ? hlsl_insert_before_close(hlsl, cap, open, ins) : NULL;
                if (!from) return 0;
            }
        }
    }
    /* Alpha test on target 0, just before the final return. */
    {
        char* ret = NULL;
        for (char* p = strstr(hlsl, "    return "); p; p = strstr(p + 1, "    return "))
            ret = p;
        if (!ret) return 0;
        const char* test = strstr(hlsl, "struct PSOutput")
            ? "    if (rsx_alphatest.x > 0.5 && !rsx_alpha_pass(_out.t0.a)) discard;\n"
            : "    if (rsx_alphatest.x > 0.5 && !rsx_alpha_pass(_o.a)) discard;\n";
        if (!strstr(hlsl, "float4 _o = ") && !strstr(hlsl, "PSOutput _out;")) return 0;
        const size_t tl = strlen(test), used = strlen(hlsl);
        if (used + tl + 1 > cap) return 0;
        memmove(ret + tl, ret, used - (size_t)(ret - hlsl) + 1);
        memcpy(ret, test, tl);
    }
    return 1;
}

/* The HLSL the draw path compiles for a fragment program: decompiled with its
 * inline constants read from b1 (baked in when there are more than b1 holds),
 * then given the b1 layout. The offline precompiler builds the same text, so
 * its disk-cache entries are the ones a draw looks up. ucode must be readable
 * for RSX_FP_MAX_BYTES. Returns the instruction count, <= 0 on failure;
 * fp_addr is only for the log. */
/* Fragment-program variants this title has compiled, by code hash, in
 * <shader cache>/fp_variants.txt ("hash exp32 cube d2c" per line, hex). The
 * texture kinds a program is bound with (cube, shadow, depth-as-colour) are
 * draw state that a Cg binary does not record, so the precompiler reads this
 * list to rebuild every variant a run has needed: a cache emptied by a
 * decompiler or driver update is refilled whole before the next boot. */
typedef struct { u32 hash, exp32, cube, d2c; } FPVariant;
static FPVariant* s_fpv = NULL;
static int s_fpv_n = 0, s_fpv_cap = 0, s_fpv_loaded = 0;
static int fpv_find(u32 hash, u32 exp32, u32 cube, u32 d2c)
{
    for (int i = 0; i < s_fpv_n; i++)
        if (s_fpv[i].hash == hash && s_fpv[i].exp32 == exp32 && s_fpv[i].cube == cube &&
            s_fpv[i].d2c == d2c) return 1;
    return 0;
}
static void fpv_add(u32 hash, u32 exp32, u32 cube, u32 d2c)
{
    if (s_fpv_n == s_fpv_cap) {
        const int cap = s_fpv_cap ? s_fpv_cap * 2 : 256;
        FPVariant* g = (FPVariant*)realloc(s_fpv, sizeof(FPVariant) * (size_t)cap);
        if (!g) return;
        s_fpv = g; s_fpv_cap = cap;
    }
    s_fpv[s_fpv_n].hash = hash; s_fpv[s_fpv_n].exp32 = exp32;
    s_fpv[s_fpv_n].cube = cube; s_fpv[s_fpv_n].d2c = d2c; s_fpv_n++;
}
static void fpv_load(void)
{
    if (s_fpv_loaded) return;
    s_fpv_loaded = 1;
    if (!shader_cache_dir()[0]) return;
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%s/fp_variants.txt", shader_cache_dir());
    FILE* f = fopen(path, "r");
    if (!f) return;
    unsigned h, e, c, d;
    while (fscanf(f, "%x %x %x %x", &h, &e, &c, &d) == 4)
        if (!fpv_find(h, e, c, d)) fpv_add(h, e, c, d);
    fclose(f);
}
static void fpv_note(const u8* ucode, u32 exp32, u32 cube, u32 d2c)
{
    fpv_load();
    const u32 hash = rsx_fp_code_hash(ucode, RSX_FP_MAX_BYTES);
    if (!shader_cache_dir()[0] || fpv_find(hash, exp32, cube, d2c)) return;
    fpv_add(hash, exp32, cube, d2c);
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%s/fp_variants.txt", shader_cache_dir());
    FILE* f = fopen(path, "a");
    if (f) { fprintf(f, "%08x %x %x %x\n", hash, exp32, cube, d2c); fclose(f); }
}

/* fp_build_hlsl's last program had more constants than b1 holds, so they
 * are in its text: a pipeline the pipeline index cannot make again from
 * the game's files, which hold other values. */
static int s_fp_baked;
/* RSX_LIGHT_SHADOWS (rsxc_pl.inc, docs/158 4.3): the host's table of the
 * programs with point lights. rsxc_light_row_make turns a program's slots,
 * as ucode byte offsets, into fp_constants indices; rsxc_light_table_set
 * keeps a sorted copy, published once (the draw path reads it from the FIFO
 * thread). */
static rsxc_light_row* volatile s_lt_rows;
static volatile u32 s_lt_n;
static u8* s_lt_flags;   /* per row: 1 the receiver edit was made, 2 it was skipped or failed (a variant) */
int rsxc_light_row_make(const uint8_t* ucode, uint32_t usz, int n, const uint32_t (*offs)[4], rsxc_light_row* out)
{
    if (!ucode || !out || !offs || n < 1 || n > 4) return 0;
    u32 at[FPCB_KMAX];
    const int nk = rsx_fp_const_offsets(ucode, usz, at, FPCB_KMAX);
    if (nk > FPCB_KMAX) return 0;
    memset(out, 0, sizeof *out);
    out->hash = rsx_fp_code_hash(ucode, usz);
    out->n = (uint8_t)n;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < 4; j++) {
            int k = 0;
            while (k < nk && at[k] != offs[i][j]) k++;
            if (k == nk) return 0;
            out->k[i][j] = (uint8_t)k;
        }
    return 1;
}
static int lt_cmp(const void* a, const void* b)
{
    const u32 x = ((const rsxc_light_row*)a)->hash, y = ((const rsxc_light_row*)b)->hash;
    return x < y ? -1 : x > y;
}
void rsxc_light_table_set(const rsxc_light_row* rows, uint32_t n)
{
    rsxc_light_row* t = n ? (rsxc_light_row*)malloc(n * sizeof *t) : NULL;
    if (n && !t) return;
    if (n) {
        memcpy(t, rows, n * sizeof *t);
        qsort(t, n, sizeof *t, lt_cmp);
    }
    if (s_lt_rows) {   /* once: the draw path reads it without a lock */
        free(t);
        fprintf(stderr, "[LIGHTSHADOWS] the light table is set already; this one is not used\n");
        return;
    }
    u8* fl = n ? (u8*)calloc(n, 1) : NULL;
    if (n && !fl) { free(t); return; }
    for (u32 i = 0; i < n; i++)
        if (t[i].n > 4) t[i].n = 4;
    s_lt_flags = fl;
    s_lt_n = n;
    s_lt_rows = t;
}
/* The row of a hash, or -1. */
static int lt_find(uint32_t hash)
{
    const rsxc_light_row* r = s_lt_rows;
    u32 lo = 0, hi = r ? s_lt_n : 0;
    while (lo < hi) {
        const u32 mid = (lo + hi) / 2;
        if (r[mid].hash < hash) lo = mid + 1; else hi = mid;
    }
    return r && lo < s_lt_n && r[lo].hash == hash ? (int)lo : -1;
}
int rsxc_light_edited(uint32_t hash)
{
    const int i = lt_find(hash);
    return i >= 0 && s_lt_flags[i] == 1;
}
/* 1 when a draw of the program should ask for the edited text: it has a row
 * and no variant of it has been skipped or has failed. */
int rsxc_light_wants(uint32_t hash)
{
    const int i = lt_find(hash);
    return i >= 0 && !(s_lt_flags[i] & 2);
}
/* The table's programs with the edit made, skipped or failed, and not yet tried. */
void rsxc_light_stats(int* edited, int* skipped, int* untried)
{
    int e = 0, s = 0, u = 0;
    for (u32 i = 0; s_lt_flags && i < s_lt_n; i++) {
        if (s_lt_flags[i] & 2) s++; else if (s_lt_flags[i] & 1) e++; else u++;
    }
    if (edited) *edited = e;
    if (skipped) *skipped = s;
    if (untried) *untried = u;
}
int rsxc_light_table_size(void) { return s_lt_rows ? (int)s_lt_n : 0; }
int rsxc_light_lookup(uint32_t hash, uint8_t (*k)[4])
{
    const int i = lt_find(hash);
    if (i < 0) return 0;
    memcpy(k, s_lt_rows[i].k, sizeof s_lt_rows[i].k);
    return s_lt_rows[i].n;
}

/* The knob RSX_LIGHT_SHADOWS, 0-2 (rsxc_pl.inc); 0 while there is no table. */
int rsxc_light_mode(void)
{
    static int v = 0;
    PS3_KNOB(v, ps3_env_int("RSX_LIGHT_SHADOWS", 0));
    return (v <= 0 || !rsxc_light_table_size()) ? 0 : v >= 2 ? 2 : 1;
}

/* The receivers' edit, made when fp_build_hlsl is asked for it (ls: a draw's
 * edited variant, rsxc_pipeline.inc, or the start's pass with the knob on);
 * a program's plain text and its edited text are two cache entries, so the
 * knob never flushes the pipelines. Every program in the
 * table: each light's colour slots (both of id 0x74+n, xyz only: .w is the
 * falloff end) are multiplied by its visibility from the cube atlas at unit
 * 15, which no point-lit program samples (checked: a program that declares
 * unit 15 otherwise, or samples it, is left alone). The light is matched to
 * its cube by colour and end, the cubes' lights being at fp_constants[124 +
 * i]: a program with more inline constants than 124 is left alone. The atlas
 * is 3 faces wide and 2 per light high. Soft edges: a tent R texels wide
 * each way, over 2R x 2R texels (R 3, 2 on integrated GPUs: the loads of
 * the earlier bilinear 2x2 at 3x3 points 3 texels apart, without their
 * steps, which showed as stripes along a long shadow, 12-05), and a full
 * shadow takes all of the light (60% before 12-05: too faint by a fire).
 * RSX_LIGHT_SHADOWS_SOFT (R, 0 or 1 = the plain 2x2, at most 4) and
 * _STRENGTH (percent) are read at program build. */
int rsxc_pl_spread = 9;
static int str_insert(char* hlsl, size_t cap, char* at, const char* s)
{
    const size_t sl = strlen(s), used = strlen(hlsl);
    if (used + sl + 1 > cap) return 0;
    memmove(at + sl, at, used - (size_t)(at - hlsl) + 1);
    memcpy(at, s, sl);
    return 1;
}
static int fp_lightshadows_edit(char* hlsl, size_t cap, const u8 (*k)[4], int n);
static int fp_inject_lightshadows(char* hlsl, size_t cap, const u8* ucode, u32 fp_addr)
{
    if (!rsxc_light_table_size()) return 1;
    u8 k[4][4];
    const u32 h = rsx_fp_code_hash(ucode, RSX_FP_MAX_BYTES);
    const int n = rsxc_light_lookup(h, k), row = lt_find(h);
    if (n <= 0 || row < 0) return 1;
    u32 at[FPCB_KMAX];
    if (rsx_fp_const_offsets(ucode, RSX_FP_MAX_BYTES, at, FPCB_KMAX) > PL_ID_K) { s_lt_flags[row] |= 2; return 1; }
    /* Unit 15 takes the atlas. A program with only 2D units declares them as
     * one array (rsx_fp_decompiler.c): it becomes 15 and a lone unit 15, when
     * the program does not use unit 15. */
    static const char arr[] = "Texture2D    rsx_tex[16] : register(t0);\n";
    char* ad = strstr(hlsl, arr);
    static int skipped;
    if (ad ? strstr(hlsl, "rsx_tex[15]") != NULL
           : ((!strstr(hlsl, "Texture2D   rsx_tex15 : register(t15);") && !strstr(hlsl, "Texture2D rsx_tex15 : register(t15);"))
              || strstr(hlsl, "rsx_tex15.") || strstr(hlsl, "rsx_tex["))) {
        if (skipped < 4 && ++skipped) fprintf(stderr, "[LIGHTSHADOWS] fp=0x%X: unit 15 not free, no shadows\n", fp_addr);
        s_lt_flags[row] |= 2;
        return 1;
    }
    /* On a copy: a text that would not fit stays as it was (unshadowed). */
    char* w = (char*)malloc(cap);
    int ok = w != NULL;
    if (ok) {
        memcpy(w, hlsl, strlen(hlsl) + 1);
        ok = fp_lightshadows_edit(w, cap, (const u8 (*)[4])k, n);
        if (ok) memcpy(hlsl, w, strlen(w) + 1);
    }
    free(w);
    s_lt_flags[row] |= ok ? 1 : 2;
    static int said;
    if (said < 2 && ++said)
        fprintf(stderr, "[LIGHTSHADOWS] fp=0x%X: receiver edit, %d lights%s\n", fp_addr, n, ok ? "" : ": did not fit, no shadows");
    return 1;
}
static int fp_lightshadows_edit(char* hlsl, size_t cap, const u8 (*k)[4], int n)
{
    static const char arr[] = "Texture2D    rsx_tex[16] : register(t0);\n";
    char* ad = strstr(hlsl, arr);
    if (ad) {
        strstr(ad, "[16]")[2] = '5';   /* rsx_tex[16] -> rsx_tex[15] */
        if (!str_insert(hlsl, cap, ad + sizeof arr - 1, "Texture2D   rsx_tex15 : register(t15);\n")) return 0;
    }
    /* Light i's colour slots: fp_constants[c] -> (fp_constants[c] * pl_vi) */
    for (int i = 0; i < n; i++)
        for (int s = 2; s < 4; s++) {
            if (s == 3 && k[i][3] == k[i][2]) break;
            char from[32], to[48];
            snprintf(from, sizeof from, "fp_constants[%u]", k[i][s]);
            snprintf(to, sizeof to, "(fp_constants[%u] * pl_v%d)", k[i][s], i);
            const size_t fl = strlen(from), tl = strlen(to);
            for (char* p = strstr(hlsl, from); p; p = strstr(p, from)) {
                if (p[fl] >= '0' && p[fl] <= '9') { p += fl; continue; }
                const size_t used = strlen(hlsl);
                if (used - fl + tl + 1 > cap) return 0;
                memmove(p + tl, p + fl, used - (size_t)(p + fl - hlsl) + 1);
                memcpy(p, to, tl);
                p += tl;
            }
        }
    static int soft = -1, strength = -1;
    PS3_KNOB(soft, ps3_env_int("RSX_LIGHT_SHADOWS_SOFT", 3));
    PS3_KNOB(strength, ps3_env_int("RSX_LIGHT_SHADOWS_STRENGTH", 100));
    const int r = soft < 1 ? 1 : soft > 4 ? 4 : (rsxc_pl_spread == 4 && soft > 2) ? 2 : soft;
    const int st = strength < 0 ? 0 : strength > 100 ? 100 : strength;
    char fn[4096];
    snprintf(fn, sizeof fn,
        "static const float3 pl_R[6] = { float3(0,0,-1), float3(0,0,1), float3(1,0,0), float3(1,0,0), float3(1,0,0), float3(-1,0,0) };\n"
        "static const float3 pl_U[6] = { float3(0,1,0), float3(0,1,0), float3(0,0,-1), float3(0,0,1), float3(0,1,0), float3(0,1,0) };\n"
        "float pl_cube_vis(float3 p, float4 lp, float4 lc) {\n"
        "    int li = -1;\n"
        "    [unroll] for (int i = 0; i < %d; i++)\n"
        "        if (li < 0 && fp_constants[%d + i].w > 0.0 && all(abs(float4(lp.xyz, lc.w) - fp_constants[%d + i]) <= 1e-3 * (1.0 + abs(fp_constants[%d + i])))) li = i;\n"
        "    if (li < 0) return 1.0;\n"
        "    const float end = lc.w;\n"
        "    const float3 v = p - lp.xyz;\n"
        "    if (dot(v, v) >= end * end) return 1.0;\n"
        "    const float3 a = abs(v);\n"
        "    int f; float vz;\n"
        "    if (a.x >= a.y && a.x >= a.z) { f = v.x > 0 ? 0 : 1; vz = a.x; }\n"
        "    else if (a.y >= a.z) { f = v.y > 0 ? 2 : 3; vz = a.y; }\n"
        "    else { f = v.z > 0 ? 4 : 5; vz = a.z; }\n"
        "    if (vz < 0.3) return 1.0;\n"
        "    const float2 ndc = float2(dot(v, pl_R[f]), dot(v, pl_U[f])) / vz;\n"
        "    const float2 uv = saturate(float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5));\n"
        "    float w, h; rsx_tex15.GetDimensions(w, h);\n"
        "    const float fsz = w / 3.0;\n"
        "    const float2 fs = float2(fsz, fsz);\n"
        "    const float2 c0 = float2(f %% 3, li * 2 + f / 3) * fs;\n"
        "    const float2 pf0 = c0 + uv * fs - 0.5;\n"
        "    const float n = 0.3, fa = end + 1.0;\n"
        "    const float A = fa / (fa - n), B = -n * fa / (fa - n);\n"
        "    const float2 t = pf0 - floor(pf0), b = floor(pf0) - %d.0;\n"
        "    float sum = 0.0;\n"
        "    [unroll] for (int j = 0; j < %d; j++) {\n"
        "        const float wy = %d.0 - abs(t.y + %d.0 - j);\n"
        "        [unroll] for (int i = 0; i < %d; i++) {\n"
        "            const float wx = %d.0 - abs(t.x + %d.0 - i);\n"
        "            const int2 px = int2(clamp(b + float2(i, j), c0, c0 + fs - 1.0));\n"
        "            const float d = rsx_tex15.Load(int3(px, 0)).x;\n"
        "            sum += wx * wy * ((d >= 1.0 || B / (d - A) + 0.05 >= vz) ? 1.0 : 0.0);\n"
        "        }\n"
        "    }\n"
        "    return lerp(1.0, sum / %d.0, %d.0 / 100.0);\n"
        "}\n", PL_MAX_LIGHTS, PL_ID_K, PL_ID_K, PL_ID_K, r - 1, 2 * r, r, r - 1, 2 * r, r, r - 1, r * r * r * r, st);
    char* m = strstr(hlsl, "main(PSInput input)");
    if (!m) return 0;
    char* line = m;
    while (line > hlsl && line[-1] != '\n') line--;
    if (!str_insert(hlsl, cap, line, fn)) return 0;
    m = strstr(hlsl, "main(PSInput input)");
    char* body = m ? strchr(m, '{') : NULL;
    char* nl = body ? strchr(body, '\n') : NULL;
    if (!nl) return 0;
    for (int i = n - 1; i >= 0; i--) {
        char v[192];
        snprintf(v, sizeof v, "    const float4 pl_v%d = float4((float3)pl_cube_vis(input.tc0.xyz, fp_constants[%u], "
                 "fp_constants[%u]), 1.0);\n", i, k[i][0], k[i][2]);
        if (!str_insert(hlsl, cap, nl + 1, v)) return 0;
    }
    return 1;
}

static int fp_build_hlsl(const u8* ucode, int exp32, u32 cube_mask, u32 d2c_mask,
                         char* hlsl, size_t cap, u32 fp_addr, int note, int ls)
{
    /* Only the units the program samples: the masks come from whatever the
     * draw has bound, and a cube or depth texture left on an unused unit
     * would otherwise change the text (and the cache entry) for nothing. */
    { const u32 used = rsx_fp_texture_units(ucode, RSX_FP_MAX_BYTES);
      cube_mask &= used | (used << 16); d2c_mask &= used; }
    if (note) fpv_note(ucode, exp32 ? 1u : 0u, cube_mask, d2c_mask);
    u32 kcount = 0;
    int n = rsx_fp_decompile_buffered_ex2(ucode, RSX_FP_MAX_BYTES, exp32 ? 0x40u : 0u, cube_mask,
                                          d2c_mask, hlsl, (u32)cap, &kcount);
    int buffered = n > 0 && kcount <= FPCB_KMAX;
    s_fp_baked = n > 0 && !buffered;
    if (n > 0 && !buffered) {
        /* More constants than b1 holds: bake them, as before. */
        static int said = 0;
        if (said < 4 && ++said)
            fprintf(stderr, "[FP] fp=0x%X has %u inline constants (b1 holds %d); "
                            "compiled with them baked in%c", fp_addr, kcount, FPCB_KMAX, 10);
        n = rsx_fp_decompile_ex2(ucode, RSX_FP_MAX_BYTES, exp32 ? 0x40u : 0u, cube_mask,
                                 d2c_mask, hlsl, (u32)cap);
    }
    if (n <= 0) { static int _e=0; if(_e < 16 && ++_e) printf("[FP] decompile fail (fp=0x%08X)\n", fp_addr); return n; }
    if (!fp_bind_b1(hlsl, cap, cube_mask, buffered)) {
        static int _e=0; if(_e < 16 && ++_e) printf("[FP] b1 binding failed (fp=0x%08X)\n", fp_addr);
        return 0;
    }
    if (ls && !fp_inject_lightshadows(hlsl, cap, ucode, fp_addr)) {   /* RSX_LIGHT_SHADOWS */
        static int _e=0; if(_e < 16 && ++_e) printf("[FP] light shadows edit failed (fp=0x%08X)\n", fp_addr);
        return 0;
    }
    return n;
}

/* RSX_WRITE_COLOR_LOG: guest ranges of the fragment programs drawn with,
 * so a write-back that lands on live ucode is reported. */
static u32 s_fp_seen[512][2]; static int s_fp_seen_n;
static void fp_seen_note(u32 ea, u32 len)
{
    for (int i = 0; i < s_fp_seen_n; i++) if (s_fp_seen[i][0] == ea) return;
    if (s_fp_seen_n < 512) { s_fp_seen[s_fp_seen_n][0] = ea; s_fp_seen[s_fp_seen_n][1] = len; s_fp_seen_n++; }
}

/* rsx_fp_code_hash of the program at guest offset `off`, and its size. The
 * PSO lookup needs it for every draw, and hashing (a byte-serial FNV) plus
 * sizing the program was ~12% of the render thread at Boletarian Palace's
 * 6k draws. A program is re-hashed only when its bytes differ from the copy
 * kept with the last hash: equal bytes up to the old size mean the same END
 * instruction, so the same size and the same hash. RSX_FP_HASH_MEMO=0 hashes
 * every time. */
typedef struct { u32 off, size, hash, units; u8* bytes; } FpHashMemo;
static FpHashMemo s_fph[1024];
static u32 fp_hash_at(u32 off, u32* size_out)
{
    extern uint8_t* vm_base;
    const u8* up = vm_base + off;
    static int en = -1;
    PS3_KNOB(en, ps3_env_int("RSX_FP_HASH_MEMO", 1));
    FpHashMemo* m = &s_fph[((off >> 4) * 2654435761u) >> 22];
    if (en && m->bytes && m->off == off && !memcmp(m->bytes, up, m->size)) {
        *size_out = m->size;
        return m->hash;
    }
    u32 usz = rsx_fp_program_size(up, RSX_FP_MAX_BYTES);
    if (usz == 0) usz = 64;
    const u32 h = rsx_fp_code_hash(up, RSX_FP_MAX_BYTES);
    fp_seen_note(off, usz);
    if (en) {
        u8* b = (m->bytes && m->size >= usz) ? m->bytes : (u8*)realloc(m->bytes, usz);
        if (b) { memcpy(b, up, usz); m->bytes = b; m->off = off; m->size = usz; m->hash = h;
                 m->units = rsx_fp_texture_units(up, RSX_FP_MAX_BYTES); }
    }
    *size_out = usz;
    return h;
}
/* The texture units the program at guest offset `off` samples, from
 * fp_hash_at's memo: render_frame binds only those. Every draw looked up all
 * sixteen units' textures (and render targets, and depth surfaces), ~14 a
 * draw at the Palace where its programs sample two or three, and that was
 * most of the frame's SRV time. */
static u32 fp_units_at(u32 off)
{
    extern uint8_t* vm_base;
    u32 usz;
    (void)fp_hash_at(off, &usz);
    const FpHashMemo* m = &s_fph[((off >> 4) * 2654435761u) >> 22];
    if (m->bytes && m->off == off && !memcmp(m->bytes, vm_base + off, m->size))
        return m->units;
    return rsx_fp_texture_units(vm_base + off, RSX_FP_MAX_BYTES);
}
/* RSX_SCALE: sprite edges sampled as at 1x.
 *
 * The HUD and menus are built from quads cut out of texture atlases. At 1x a
 * quad drawn 1:1 puts each pixel centre on a texel centre, so linear filtering
 * never reaches past the sprite's edge. On a target drawn at 2x the outermost
 * pixel centre is a quarter texel from the edge, and the filter blends in the
 * atlas's next sprite: thin bright or dark lines along panel edges, between
 * the pieces of a framed window, around icons.
 *
 * For a draw without a depth test on a scaled target, the pipeline gets a
 * geometry shader that hands each triangle's texture-coordinate bounds to the
 * pixel shader (flat), for triangles whose vertices all have w = 1 (drawn in
 * screen space, as 2D is; for others the bounds are unlimited). The pixel
 * shader then keeps each coordinate half a guest pixel inside those bounds,
 * which is where the 1x pixel centre nearest the edge samples. Half a guest
 * pixel in texture units is half the coordinate's change over one guest pixel:
 * fwidth over a host pixel times the scale. For art drawn larger than 1:1 that
 * is less than half a texel, so a coordinate the program samples a unit with
 * keeps at least that unit's rsx_texscale[unit].zw from the edge: half a texel,
 * plus half an image texel on a port's enlarged image (uvclamp_margin). Art
 * drawn 1:1 or smaller keeps the half guest pixel. A quad split into two triangles
 * gives both the quad's bounds, so its diagonal is not clamped. Interiors are
 * untouched. RSX_SCALE_UVCLAMP=0 turns it off. Below 100% the draw also
 * reads its mipmapped textures at their 1x level of detail (dr_lod_pct). At
 * 100% it is off unless RSX_UVCLAMP_1X=1 (a resized HUD, dr_uvclamp).
 *
 * The scale reaches the shader as a constant (rsx_alphatest.w, vp_record_cb),
 * not in its text: one shader and one pipeline serve every scale, so a
 * precompile at any scale (rsx_shader_precompile, RSX_PRECOMPILE_2D) builds the
 * shader a scaled draw looks up, and a change of scale compiles nothing. */
/* (dr_uvclamp, which picks the draws, goes with the draw record.) */
/* The geometry shader's source, as uvclamp_gs compiles it (gs_5_0, "main",
 * flags 0, not through the disk cache). */
static const char* uvclamp_gs_src(size_t* len)
{
    static const char src[] =
        "struct V {\n"
        "    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
        "    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
        "};\n"
        "struct G {\n"
        "    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
        "    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
        "    nointerpolation float4 b0:UVBOUND0; nointerpolation float4 b1:UVBOUND1;\n"
        "    nointerpolation float4 b2:UVBOUND2; nointerpolation float4 b3:UVBOUND3;\n"
        "    nointerpolation float4 b4:UVBOUND4; nointerpolation float4 b5:UVBOUND5;\n"
        "    nointerpolation float4 b6:UVBOUND6; nointerpolation float4 b7:UVBOUND7;\n"
        "};\n"
        "float4 bnd(float2 a, float2 b, float2 c, bool on) {\n"
        "    return on ? float4(min(min(a, b), c), max(max(a, b), c)) : float4(-1e30, -1e30, 1e30, 1e30);\n"
        "}\n"
        "[maxvertexcount(3)]\n"
        "void main(triangle V v[3], inout TriangleStream<G> s) {\n"
        "    const bool on = v[0].pos.w == 1.0 && v[1].pos.w == 1.0 && v[2].pos.w == 1.0;\n"
        "    G o;\n"
        "    o.b0 = bnd(v[0].t0.xy, v[1].t0.xy, v[2].t0.xy, on); o.b1 = bnd(v[0].t1.xy, v[1].t1.xy, v[2].t1.xy, on);\n"
        "    o.b2 = bnd(v[0].t2.xy, v[1].t2.xy, v[2].t2.xy, on); o.b3 = bnd(v[0].t3.xy, v[1].t3.xy, v[2].t3.xy, on);\n"
        "    o.b4 = bnd(v[0].t4.xy, v[1].t4.xy, v[2].t4.xy, on); o.b5 = bnd(v[0].t5.xy, v[1].t5.xy, v[2].t5.xy, on);\n"
        "    o.b6 = bnd(v[0].t6.xy, v[1].t6.xy, v[2].t6.xy, on); o.b7 = bnd(v[0].t7.xy, v[1].t7.xy, v[2].t7.xy, on);\n"
        "    [unroll] for (int i = 0; i < 3; i++) {\n"
        "        o.pos = v[i].pos; o.col0 = v[i].col0; o.col1 = v[i].col1; o.fog = v[i].fog;\n"
        "        o.t0 = v[i].t0; o.t1 = v[i].t1; o.t2 = v[i].t2; o.t3 = v[i].t3; o.t4 = v[i].t4;\n"
        "        o.t5 = v[i].t5; o.t6 = v[i].t6; o.t7 = v[i].t7; o.t8 = v[i].t8; o.t9 = v[i].t9;\n"
        "        s.Append(o);\n"
        "    }\n"
        "}\n";
    if (len) *len = sizeof src - 1;
    return src;
}

/* The unit a program samples with input.tc<i> itself as the coordinate (the
 * decompiler's "rsx_samp[U], ((input.tcI)." or "rsx_sampU, ((input.tcI)."),
 * or -1. A coordinate first worked on in a temporary, or read with a modifier,
 * is not followed: its clamp keeps the half guest pixel alone. */
static int fp_tc_unit(const char* hlsl, int i)
{
    char tc[24];
    const int tl = snprintf(tc, sizeof tc, "((input.tc%d).", i);
    for (const char* p = strstr(hlsl, "rsx_samp"); p; p = strstr(p + 1, "rsx_samp")) {
        const char* q = p + 8;
        if (*q == '[') q++;
        if (*q < '0' || *q > '9') continue;
        char* e;
        const long u = strtol(q, &e, 10);
        if (*e == ']') e++;
        if (strncmp(e, ", ", 2) || strncmp(e + 2, tc, (size_t)tl)) continue;
        if (u >= 0 && u < RSX_FP_UNITS) return (int)u;
    }
    return -1;
}

/* The pixel-shader half of the above, on a translated program's HLSL: the
 * bounds as inputs after TEXCOORD9 (declared here if the program did not read
 * it, so the inputs line up with the geometry shader's outputs), and the clamp
 * at the top of main, half the scale from rsx_alphatest.w, and at least the
 * sampled unit's rsx_texscale[unit].zw (uvclamp_margin). Returns 0, leaving
 * hlsl as it was, if an anchor is missing or the buffer is too small. */
static int fp_inject_uvclamp(char* hlsl, size_t cap)
{
    static const char tc7[] =
        "float4 tc4:TEXCOORD4; float4 tc5:TEXCOORD5; float4 tc6:TEXCOORD6; float4 tc7:TEXCOORD7;\n";
    char* in = strstr(hlsl, tc7);
    char* m = strstr(hlsl, "main(PSInput input)");
    char* body = m ? strchr(m, '{') : NULL;
    if (!in || !body || body < in) return 0;
    /* The program's own TEXCOORD8/9, if it reads them, come right after TEXCOORD7. */
    static const char tc9[] = "float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n";
    char* after_in = in + sizeof tc7 - 1;
    const char* next = after_in + strspn(after_in, " ");
    const int has9 = !strncmp(next, tc9, sizeof tc9 - 1);
    if (has9) after_in = (char*)next + sizeof tc9 - 1;
    char decl[1024];
    snprintf(decl, sizeof decl, "%s"
        "    nointerpolation float4 uvb0:UVBOUND0; nointerpolation float4 uvb1:UVBOUND1;\n"
        "    nointerpolation float4 uvb2:UVBOUND2; nointerpolation float4 uvb3:UVBOUND3;\n"
        "    nointerpolation float4 uvb4:UVBOUND4; nointerpolation float4 uvb5:UVBOUND5;\n"
        "    nointerpolation float4 uvb6:UVBOUND6; nointerpolation float4 uvb7:UVBOUND7;\n",
        has9 ? "" : "    float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n");
    char code[2560];
    const int has_ts = strstr(hlsl, "float4 rsx_texscale[16];") != NULL;
    int n = snprintf(code, sizeof code, "\n    { const float k = rsx_alphatest.w;   /* half the scale: half a guest pixel, in host pixels */\n");
    for (int i = 0; i < 8; i++) {
        const int u = has_ts ? fp_tc_unit(hlsl, i) : -1;
        char h[96];
        if (u >= 0)
            snprintf(h, sizeof h, "max(k * fwidth(input.tc%d.xy), rsx_texscale[%d].zw)", i, u);
        else
            snprintf(h, sizeof h, "k * fwidth(input.tc%d.xy)", i);
        n += snprintf(code + n, sizeof code - (size_t)n,
            "      { const float2 h = %s;"
            " input.tc%d.xy = clamp(input.tc%d.xy, input.uvb%d.xy + h, input.uvb%d.zw - h); }\n",
            h, i, i, i, i);
    }
    snprintf(code + n, sizeof code - (size_t)n, "    }\n");
    const size_t len = strlen(hlsl), dl = strlen(decl), cl = strlen(code);
    if (len + dl + cl + 1 > cap) return 0;
    const size_t body_off = (size_t)(body + 1 - hlsl) + dl;
    memmove(after_in + dl, after_in, len - (size_t)(after_in - hlsl) + 1);
    memcpy(after_in, decl, dl);
    char* b = hlsl + body_off;
    memmove(b + cl, b, strlen(b) + 1);
    memcpy(b, code, cl);
    return 1;
}

/* Kind 4: the geometry half in the vertex shader, for a GPU without geometry
 * shaders (RSX_CLAMP_FORM=vs). The draw is a triangle list of 3 n vertices
 * with no index buffer (SV_VertexID from 0), and vertex 3t + c is corner c
 * of triangle t. The shader runs the guest program on all three corners of
 * its triangle, so every corner hands the pixel shader uvclamp_gs's bounds,
 * with the same values whichever vertex the GPU takes flat attributes from,
 * and outputs its own corner as the program did. The pixel half is
 * fp_inject_uvclamp's, unchanged.
 *
 * The corners come from a table the core writes for the draw (t20, b2 its
 * byte offset): three vertex numbers a triangle. The plain form (kind 0's
 * program) reads the corners' 16 attributes from t20 too, 256 bytes a vertex
 * as the input layout has them; b2 with its top bit set is a draw with no
 * table, whose corners are the vertices from b2's low bits on. The fetch form
 * (kind 2's) keeps its own fetch: the table starts with the draw's attribute
 * records' offset (vf_desc), then the triples of guest vertex numbers.
 * Returns 0, leaving hlsl as it was, if an anchor is missing or the buffer is
 * too small. */
static int vs_inject_uvclamp(char* hlsl, size_t cap, int fetch)
{
    static const char entry[] = "VSOutput main(VSInput input) {\n";
    static const char vfd[] = "cbuffer VFDraw : register(b2) { uint vf_desc; };\n";
    static const char vfd4[] = "cbuffer VFDraw : register(b2) { uint uvc_tab; };\nstatic uint vf_desc;\n";
    char* m = strstr(hlsl, entry);
    char* d = fetch ? strstr(hlsl, vfd) : NULL;
    if (!m || strstr(m + 1, entry) || (fetch && (!d || d > m))) return 0;
    char tail[8192];
    int n = 0;
    if (fetch)
        n += snprintf(tail + n, sizeof tail - (size_t)n,
            "VSInput uvc_in(uint i) { VSInput r; r.vid = i; return r; }\n");
    else {
        n += snprintf(tail + n, sizeof tail - (size_t)n,
            "ByteAddressBuffer vf_raw : register(t20);\n"
            "cbuffer VFDraw : register(b2) { uint uvc_tab; };\n"
            "VSInput uvc_in(uint i) {\n"
            "    VSInput r;\n"
            "    const uint a = i * 256u;\n");
        for (int k = 0; k < 16; k++)
            n += snprintf(tail + n, sizeof tail - (size_t)n,
                "    r.a%d = asfloat(vf_raw.Load4(a + %du));\n", k, k * 16);
        n += snprintf(tail + n, sizeof tail - (size_t)n, "    return r;\n}\n");
    }
    n += snprintf(tail + n, sizeof tail - (size_t)n,
        "struct UVCOut {\n"
        "    float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "    float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "    float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7;\n"
        "    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n"
        "    nointerpolation float4 b0:UVBOUND0; nointerpolation float4 b1:UVBOUND1;\n"
        "    nointerpolation float4 b2:UVBOUND2; nointerpolation float4 b3:UVBOUND3;\n"
        "    nointerpolation float4 b4:UVBOUND4; nointerpolation float4 b5:UVBOUND5;\n"
        "    nointerpolation float4 b6:UVBOUND6; nointerpolation float4 b7:UVBOUND7;\n"
        "};\n"
        "float4 uvc_bnd(float2 a, float2 b, float2 c, bool on) {\n"
        "    return on ? float4(min(min(a, b), c), max(max(a, b), c)) : float4(-1e30, -1e30, 1e30, 1e30);\n"
        "}\n"
        "UVCOut main(uint vid : SV_VertexID) {\n"
        "    const uint t = vid / 3u, c = vid - t * 3u;\n");
    if (fetch)
        n += snprintf(tail + n, sizeof tail - (size_t)n,
            "    vf_desc = vf_raw.Load(uvc_tab);\n"
            "    const uint ta = uvc_tab + 16u + t * 12u;\n"
            "    const uint3 ix = uint3(vf_raw.Load(ta), vf_raw.Load(ta + 4u), vf_raw.Load(ta + 8u));\n");
    else
        n += snprintf(tail + n, sizeof tail - (size_t)n,
            "    uint3 ix;\n"
            "    if (uvc_tab >= 0x80000000u) ix = (uvc_tab - 0x80000000u) + t * 3u + uint3(0u, 1u, 2u);\n"
            "    else { const uint ta = uvc_tab + t * 12u;\n"
            "           ix = uint3(vf_raw.Load(ta), vf_raw.Load(ta + 4u), vf_raw.Load(ta + 8u)); }\n");
    n += snprintf(tail + n, sizeof tail - (size_t)n,
        "    const VSOutput v0 = vp_main(uvc_in(ix.x));\n"
        "    const VSOutput v1 = vp_main(uvc_in(ix.y));\n"
        "    const VSOutput v2 = vp_main(uvc_in(ix.z));\n"
        "    VSOutput v = v2;\n"
        "    if (c == 0u) v = v0; else if (c == 1u) v = v1;\n"
        "    const bool on = v0.pos.w == 1.0 && v1.pos.w == 1.0 && v2.pos.w == 1.0;\n"
        "    UVCOut o;\n"
        "    o.pos = v.pos; o.col0 = v.col0; o.col1 = v.col1; o.fog = v.fog;\n"
        "    o.t0 = v.t0; o.t1 = v.t1; o.t2 = v.t2; o.t3 = v.t3; o.t4 = v.t4;\n"
        "    o.t5 = v.t5; o.t6 = v.t6; o.t7 = v.t7; o.t8 = v.t8; o.t9 = v.t9;\n"
        "    o.b0 = uvc_bnd(v0.t0.xy, v1.t0.xy, v2.t0.xy, on); o.b1 = uvc_bnd(v0.t1.xy, v1.t1.xy, v2.t1.xy, on);\n"
        "    o.b2 = uvc_bnd(v0.t2.xy, v1.t2.xy, v2.t2.xy, on); o.b3 = uvc_bnd(v0.t3.xy, v1.t3.xy, v2.t3.xy, on);\n"
        "    o.b4 = uvc_bnd(v0.t4.xy, v1.t4.xy, v2.t4.xy, on); o.b5 = uvc_bnd(v0.t5.xy, v1.t5.xy, v2.t5.xy, on);\n"
        "    o.b6 = uvc_bnd(v0.t6.xy, v1.t6.xy, v2.t6.xy, on); o.b7 = uvc_bnd(v0.t7.xy, v1.t7.xy, v2.t7.xy, on);\n"
        "    return o;\n"
        "}\n");
    if (n <= 0 || (size_t)n >= sizeof tail) return 0;
    const size_t len = strlen(hlsl), grow = (fetch ? sizeof vfd4 - sizeof vfd : 0) + 3 + (size_t)n;
    if (len + grow + 1 > cap) return 0;
    if (fetch) {   /* b2 is the table now; vf_desc is read from it */
        memmove(d + sizeof vfd4 - 1, d + sizeof vfd - 1, len - (size_t)(d - hlsl) - (sizeof vfd - 1) + 1);
        memcpy(d, vfd4, sizeof vfd4 - 1);
        m += sizeof vfd4 - sizeof vfd;
    }
    m += 9;   /* "VSOutput " */
    memmove(m + 3, m, strlen(m) + 1);
    memcpy(m, "vp_", 3);
    memcpy(hlsl + strlen(hlsl), tail, (size_t)n + 1);
    return 1;
}

/* n bytes of s put in at `at` (in hlsl, cap bytes); NULL when they do not fit. */
static char* txt_ins(char* hlsl, size_t cap, char* at, const char* s, size_t n)
{
    const size_t used = strlen(hlsl);
    if (used + n + 1 > cap) return NULL;
    memmove(at + n, at, used - (size_t)(at - hlsl) + 1);
    memcpy(at, s, n);
    return at + n;
}

/* RSX_MV (rsxc_mv.inc): a vertex text (rsxc_vs_text's, either form) that also
 * gives where its vertex was in the last scene. Its b0 is two banks, bank_f4
 * float4s apart: the draw's constants, then its match's, which the body runs
 * on a second time first (the compiler keeps only what that position needs).
 * The body has no return of its own; with flow control it is one loop.
 * Out.mv0 and Out.mv1 are the two clip positions, after TEXCOORD9, so a
 * pixel shader that reads fewer outputs still links. 0 leaves the text as
 * it was. */
static int vs_inject_mv(char* hlsl, size_t cap, u32 bank_f4)
{
    static const char cbuf[] = "cbuffer VPConst : register(b0) {\n";
    static const char cb_last[] = "    float4 vp_posoffset;\n";
    static const char vso[] = "struct VSOutput {\n";
    static const char vso_last[] = "    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n";
    static const char entry[] = "VSOutput main(VSInput input) {\n";
    static const char body0[] = "    float4 r[32]; float4 o[16];\n";
    static const char body1[] = "    VSOutput Out;\n";
    static const char ret[] = "    return Out;\n}\n";
    static const char pre[] = "    float4 _mvp;\n    {\n";
    static const char post[] = "    _mvp = o[0];\n    }\n";
    static const char fin[] =
        "    Out.mv0 = Out.pos;\n"
        "    Out.mv1 = float4(_mvp.xyz * vp_pposscale.xyz + _mvp.w * vp_pposoffset.xyz, _mvp.w);\n";
    static const char outs[] = "    float4 mv0:MVCUR; float4 mv1:MVPREV;\n";
    if (bank_f4 < 514u) return 0;
    char* c = strstr(hlsl, cbuf);
    char* ce = c ? strstr(c, cb_last) : NULL;
    char* v = strstr(hlsl, vso);
    char* ve = v ? strstr(v, vso_last) : NULL;
    char* m = strstr(hlsl, entry);
    if (!ce || !ve || !m || strstr(m + 1, entry) || ce > m || ve > m) return 0;
    char* b0 = strstr(m, body0);
    char* b1 = b0 ? strstr(b0, body1) : NULL;
    char* r = b1 ? strstr(b1, ret) : NULL;
    if (!r || strstr(r + 1, ret)) return 0;
    char cb[160];
    const int cn = snprintf(cb, sizeof cb, "    float4 _mvpad[%u];\n    float4 vp_p[512];\n"
                            "    float4 vp_pposscale;\n    float4 vp_pposoffset;\n", bank_f4 - 514u);
    if (cn <= 0 || (size_t)cn >= sizeof cb) return 0;
    const size_t seg = (size_t)(b1 - b0);
    const size_t grow = sizeof pre - 1 + seg + sizeof post - 1;
    if (strlen(hlsl) + grow + (sizeof fin - 1) + (size_t)cn + (sizeof outs - 1) + 1 > cap) return 0;
    /* From the end back, so the places found stay where they are. */
    txt_ins(hlsl, cap, r, fin, sizeof fin - 1);
    memmove(b0 + grow, b0, strlen(b0) + 1);   /* the body once more, in front, on vp_p */
    memcpy(b0, pre, sizeof pre - 1);
    char* cp = b0 + sizeof pre - 1;
    memcpy(cp, b0 + grow, seg);
    memcpy(cp + seg, post, sizeof post - 1);
    for (char* p = cp; (p = strstr(p, "vp_c[")) != NULL && p < cp + seg; p += 5) p[3] = 'p';
    char* first = ce < ve ? ce : ve;
    char* second = ce < ve ? ve : ce;
    if (second == ce) txt_ins(hlsl, cap, ce + sizeof cb_last - 1, cb, (size_t)cn);
    else              txt_ins(hlsl, cap, ve + sizeof vso_last - 1, outs, sizeof outs - 1);
    if (first == ce)  txt_ins(hlsl, cap, ce + sizeof cb_last - 1, cb, (size_t)cn);
    else              txt_ins(hlsl, cap, ve + sizeof vso_last - 1, outs, sizeof outs - 1);
    return 1;
}

/* RSX_MV: a fragment text's motion-vector form. Its main becomes _mvmain; a
 * new main writes that colour (target 0's, of a text with several) to target
 * 0 and the pixel's motion to target 1: where it is now less where it was in
 * the last scene, as fractions of the target, y down. (Its draw binds one
 * target: a text's other targets went nowhere.) PSInput takes TEXCOORD8/9
 * when it lacks them, then the vertex twin's MVCUR and MVPREV, so the two
 * signatures match. Apply it last. 0 leaves the text as it was.
 * blended: the draw blends by its own alpha (source alpha, one minus source alpha), and the velocity
 * target takes the same blend. The velocity's alpha is then 1 where the colour's is half or more and 0
 * where it is less, so the target keeps what is under it there and takes the velocity whole elsewhere
 * (a blend of the two would mix a velocity with MV_UNSET, the far fill, into one that is neither). */
static int fp_inject_mv(char* hlsl, size_t cap, int blended)
{
    static const char psi[] = "struct PSInput {\n";
    static const char tc89[] = "    float4 tc8:TEXCOORD8; float4 tc9:TEXCOORD9;\n";
    static const char ins[] = "    float4 mv0:MVCUR; float4 mv1:MVPREV;\n";
    static const char* const main0[2] = { "float4 main(PSInput input) : SV_TARGET {\n",
                                          "PSOutput main(PSInput input) {\n" };
    static const char* const main1[2] = { "float4 _mvmain(PSInput input) {\n",
                                          "PSOutput _mvmain(PSInput input) {\n" };
    static const char tail0[] =
        "struct MVOutput { float4 t0 : SV_TARGET0; float4 mv : SV_TARGET1; };\n"
        "MVOutput main(PSInput input) {\n"
        "    MVOutput _r;\n";
    static const char* const tail1[2] = { "    _r.t0 = _mvmain(input);\n",
                                          "    _r.t0 = _mvmain(input).t0;\n" };
    static const char tail2[] =
        "    const float2 _v = (input.mv0.xy / input.mv0.w - input.mv1.xy / input.mv1.w) * float2(0.5, -0.5);\n"
        "    _r.mv = (input.mv1.w > 1e-5 && all(_v == _v)) ? float4(_v, 0.0, 0.0) : (float4)0;\n"
        "    return _r;\n"
        "}\n";
    static const char tail2b[] =
        "    const float2 _v = (input.mv0.xy / input.mv0.w - input.mv1.xy / input.mv1.w) * float2(0.5, -0.5);\n"
        "    _r.mv = (input.mv1.w > 1e-5 && all(_v == _v)) ? float4(_v, 0.0, 0.0) : (float4)0;\n"
        "    _r.mv.w = _r.t0.a >= 0.5 ? 1.0 : 0.0;\n"
        "    return _r;\n"
        "}\n";
    const char* const tail2s = blended ? tail2b : tail2;
    char* p = strstr(hlsl, psi);
    char* pe = p ? strstr(p, "};\n") : NULL;
    if (!pe || strstr(hlsl, "MVCUR")) return 0;
    int f = 0;
    char* m = strstr(hlsl, main0[0]);
    if (!m) { f = 1; m = strstr(hlsl, main0[1]); }
    const size_t l0 = strlen(main0[f]), l1 = strlen(main1[f]);
    if (!m || m < pe || strstr(m + 1, main0[f])) return 0;
    const char* q = strstr(p, "TEXCOORD8");
    const int has89 = q && q < pe;
    const size_t grow = (has89 ? 0 : sizeof tc89 - 1) + sizeof ins - 1 + (l1 > l0 ? l1 - l0 : 0) +
                        sizeof tail0 - 1 + strlen(tail1[f]) + strlen(tail2s);
    if (strlen(hlsl) + grow + 1 > cap) return 0;
    /* main first (after PSInput; the new name is no longer), then PSInput's end. */
    memmove(m + l1, m + l0, strlen(m + l0) + 1);
    memcpy(m, main1[f], l1);
    strcat(hlsl, tail0);
    strcat(hlsl, tail1[f]);
    strcat(hlsl, tail2s);
    if (!has89) pe = txt_ins(hlsl, cap, pe, tc89, sizeof tc89 - 1);
    txt_ins(hlsl, cap, pe, ins, sizeof ins - 1);
    return 1;
}

/* The HDR variant of a draw (PSO key): a named scene program drawing into T
 * (its clamp limit's float bits), or a draw into an unpromoted target that
 * samples a promoted one (HDRV_SAT and the units). */
#define HDRV_SAT 0x80000000u

/* The variant's text: each clamp to [0, 1] becomes a clamp to [0, limit], or
 * none for the largest half float. Returns how many it changed. */
static int fp_hdr_unclamp(char* hlsl, size_t cap, u32 hdrv)
{
    static const char sat[] = " _v = saturate(_v);";
    float l;
    memcpy(&l, &hdrv, 4);
    char with[64] = "";
    if (l < 65504.0f) snprintf(with, sizeof with, " _v = clamp(_v, 0.0, %.9g);", l);
    const size_t sl = sizeof sat - 1, wl = strlen(with);
    int k = 0;
    for (char* q = strstr(hlsl, sat); q; q = strstr(q + wl, sat), k++) {
        if (strlen(hlsl) - sl + wl + 1 > cap) break;
        memmove(q + wl, q + sl, strlen(q + sl) + 1);
        memcpy(q, with, wl);
    }
    return k;
}

/* The variant of a draw into an unpromoted target (HDRV_SAT): each sample of
 * the units in mask, promoted targets, clamped to [0, 1]. Returns how many. */
static int fp_hdr_sat_units(char* hlsl, size_t cap, u32 mask)
{
    int k = 0;
    for (u32 u = 0; u < RSX_FP_UNITS; u++) {
        if (!((mask >> u) & 1u)) continue;
        char needle[3][48];
        snprintf(needle[0], sizeof needle[0], "rsx_tex[%u].Sample(rsx_samp[%u],", u, u);
        snprintf(needle[1], sizeof needle[1], "rsx_tex%u.Sample(rsx_samp[%u],", u, u);
        snprintf(needle[2], sizeof needle[2], "rsx_tex%u.Sample(rsx_samp%u,", u, u);
        for (int i = 0; i < 3; i++) {
            char* from = hlsl;
            char* hit;
            while ((hit = strstr(from, needle[i])) != NULL) {
                char* close = hlsl_insert_before_close(hlsl, cap, strchr(hit, '('), "");
                const size_t used = strlen(hlsl);
                if (!close || used + 10 + 1 > cap) return k;
                memmove(close + 2, close + 1, used - (size_t)(close + 1 - hlsl) + 1);   /* ")" after it */
                close[1] = ')';
                memmove(hit + 9, hit, used + 1 - (size_t)(hit - hlsl) + 1);            /* "saturate(" before */
                memcpy(hit, "saturate(", 9);
                from = close + 11;
                k++;
            }
        }
    }
    return k;
}

/* A fragment program's text in HDR variant hdrv (dr_hdrv), as vp_get_fp_pso
 * makes it; the pipeline index's build (rsx_shader_precompile.c) makes its
 * rows' texts with it too. Returns how many clamps or samples it changed. */
int rsxc_shader_hdr(char* hlsl, u32 cap, u32 hdrv)
{
    if (!hlsl || !hdrv) return 0;
    return (hdrv & HDRV_SAT) ? fp_hdr_sat_units(hlsl, cap, hdrv & ~HDRV_SAT) : fp_hdr_unclamp(hlsl, cap, hdrv);
}

/* The effects-quality variants (RSX_FX; dr_fxv in rsxc_fp.inc). Above 100%
 * render scale the post chain's taps, made for the guest's pixels, read too
 * little of the host target: Demon's Souls's one-tap shrink (fp 0xB41801:
 * 1280x720 into the 640x360 depth-of-field target) hits 2 of every 2s host
 * texels and shimmers; the depth of field's blur passes (fp 0xB41881,
 * 0xB41C81) take taps two game texels apart and read every other host texel;
 * and the camera motion blur's 7 taps (fp 0xB40D01, a step each from the
 * pixel) fall many pixels apart and show as steps. The variants add samples
 * and average them; SampleLevel in the helpers, as a render target has no
 * mips (the same as Sample) and a gradient may not be taken in a loop. */
typedef struct {
    size_t at, tex_len;     /* the texture's token, e.g. rsx_tex[0], rsx_tex0 */
    size_t samp, samp_len;  /* the sampler's, rsx_samp[0] or rsx_samp0 */
    size_t co, ce;          /* the coordinate expression; ce is the Sample's ")" */
} FxHit;
#define FX_HITS 24

/* Unit 0's samples in text order. -1 if there are more than FX_HITS or one
 * cannot be rewritten (its unit is a depth read or has no 2D colour type). */
static int fx_find(const char* h, FxHit* out)
{
    static const char* const k_pat[3] = {
        "rsx_tex[0].Sample(rsx_samp[0],", "rsx_tex0.Sample(rsx_samp[0],", "rsx_tex0.Sample(rsx_samp0,"
    };
    int n = 0;
    if (strstr(h, "TextureCube rsx_tex0 ") || strstr(h, "<float> rsx_tex0 ")) return -1;
    for (int k = 0; k < 3; k++) {
        for (const char* p = strstr(h, k_pat[k]); p; p = strstr(p + 1, k_pat[k])) {
            if (n == FX_HITS) return -1;
            FxHit x;
            memset(&x, 0, sizeof x);
            x.at = (size_t)(p - h);
            if (x.at >= 8 && !memcmp(h + x.at - 8, "rsx_d2c(", 8)) return -1;
            const char* dot = strchr(p, '.');
            x.tex_len = (size_t)(dot - p);
            const char* open = dot + 7;   /* the Sample's "(" */
            x.samp = (size_t)(open + 1 - h);
            const char* comma = strchr(open, ',');
            x.samp_len = (size_t)(comma - (open + 1));
            const char* c = comma + 1;
            while (*c == ' ') c++;
            x.co = (size_t)(c - h);
            int depth = 1;
            const char* q = open + 1;
            for (; *q && depth; q++) depth += (*q == '(') - (*q == ')');
            if (depth) return -1;
            x.ce = (size_t)(q - 1 - h);
            int at = n++;   /* insertion by position */
            while (at > 0 && out[at - 1].at > x.at) { out[at] = out[at - 1]; at--; }
            out[at] = x;
        }
    }
    return n;
}

typedef struct { char* p; size_t n, cap; int bad; } FxOut;
static void fx_put(FxOut* o, const char* s, size_t n)
{
    if (o->bad || o->n >= o->cap || n >= o->cap - o->n) { o->bad = 1; return; }   /* room for n and the 0 */
    memcpy(o->p + o->n, s, n);
    o->n += n;
}
static void fx_puts(FxOut* o, const char* s) { fx_put(o, s, strlen(s)); }

/* The text rewritten in one pass into a copy, which replaces it only when it
 * fit in cap: up to main's line, the helpers, main's line to its opening
 * brace (and the step's declaration after it, if decl), then each hit as the
 * call the variant names. kind[i]: 0 keep, 1 box, 2 line (the first: it also
 * writes the step), 3 line. c: the centre's coordinate expression, for 2.
 * Returns how many it changed, 0 with the text as it was. */
static int fx_build(char* hlsl, u32 cap, const FxHit* h, int nh, const int* kind, const char* helpers,
                    const char* c, size_t clen, int decl)
{
    const char* m = strstr(hlsl, " main(");
    if (!m) return 0;
    const char* brace = strchr(m, '{');
    if (!brace || (size_t)(brace - hlsl) >= h[0].at) return 0;
    const char* ls = m;
    while (ls > hlsl && ls[-1] != '\n') ls--;
    char* buf = (char*)malloc(cap);
    if (!buf) return 0;
    FxOut o = { buf, 0, cap, 0 };
    fx_put(&o, hlsl, (size_t)(ls - hlsl));
    fx_puts(&o, helpers);
    fx_put(&o, ls, (size_t)(brace + 1 - ls));
    if (decl) fx_puts(&o, "\n    float2 _fx_d = (float2)0;");
    size_t at = (size_t)(brace + 1 - hlsl);
    int k = 0;
    for (int i = 0; i < nh; i++) {
        if (!kind[i]) continue;
        if (h[i].at < at) { o.bad = 1; break; }   /* inside the last one's coordinate: leave the text */
        fx_put(&o, hlsl + at, h[i].at - at);
        fx_puts(&o, kind[i] == 1 ? "rsx_fx_box(" : kind[i] == 2 ? "rsx_fx_line1(" : "rsx_fx_line(");
        fx_put(&o, hlsl + h[i].at, h[i].tex_len);
        fx_puts(&o, ", ");
        fx_put(&o, hlsl + h[i].samp, h[i].samp_len);
        fx_puts(&o, ", ");
        fx_put(&o, hlsl + h[i].co, h[i].ce - h[i].co);
        if (kind[i] == 2) { fx_puts(&o, ", "); fx_put(&o, c, clen); }
        fx_puts(&o, kind[i] == 1 ? ")" : ", _fx_d)");
        at = h[i].ce + 1;
        k++;
    }
    fx_put(&o, hlsl + at, strlen(hlsl + at));
    if (!o.bad) {
        memcpy(hlsl, buf, o.n);
        hlsl[o.n] = 0;
    }
    free(buf);
    return o.bad ? 0 : k;
}

static const char k_fx_line[] =
    "float4 rsx_fx_line(Texture2D t, SamplerState s, float2 uv, float2 d)\n"
    "{\n"
    "    float w, h;\n"
    "    t.GetDimensions(w, h);\n"
    "    const int m = (int)clamp(ceil(length(d * float2(w, h))), 1.0, 8.0);\n"
    "    float4 a = (float4)0;\n"
    "    [loop] for (int j = 0; j < m; j++) a += t.SampleLevel(s, uv + d * ((j + 0.5) / m - 0.5), 0);\n"
    "    return a / m;\n"
    "}\n"
    "float4 rsx_fx_line1(Texture2D t, SamplerState s, float2 uv, float2 c, out float2 d)\n"
    "{\n"
    "    d = uv - c;\n"
    "    return rsx_fx_line(t, s, uv, d);\n"
    "}\n";

/* The soft shadow edge variant (FXV_PCF; RSX_SHADOW_SOFT, dr_pcfv in
 * rsxc_fp.inc): every depth-compare tap the decompiler wrote,
 * "rsx_texN.SampleCmpLevelZero(rsx_sampN, ", becomes "rsx_pcf(rsx_texN,
 * rsx_sampN, " (a shadow unit's sampler is declared on its own): nine
 * compare taps on a 3x3 grid turned by atan(1/2), so the steps of an edge
 * don't line up with the texel rows, weighted 1-2-1 a side.
 * The grid's step is FXV_PCF_RADIUS tenths of a game texel, so the kernel
 * covers the same piece of the world at every atlas size; at the game's size
 * it is that many texels. Each of the nine reads its step as a box of compare
 * taps (m a side, m the step in host texels rounded up, at most 4), so the
 * taps meet at every atlas size. Each tap is clamped inside the atlas cell (of
 * FXV_PCF_CELLS a side) the centre falls in, half a texel from its edge, so a
 * cascade never reads its neighbour. A coordinate outside the texture keeps
 * the one tap, so the sampler's own address mode answers as before. Text
 * without such a tap is left as it was; so is text that would not fit. */
static int fx_pcf(char* hlsl, u32 cap, u32 fxv)
{
    static const char k_tap[] = ".SampleCmpLevelZero(rsx_samp";   /* rsx_sampN for a shadow unit */
    if (!strstr(hlsl, k_tap)) return 0;
    const u32 pct = FXV_PCF_PCT(fxv), cells = FXV_PCF_CELLS(fxv), rad = FXV_PCF_RADIUS(fxv);
    if (pct < 25 || pct > 800 || cells < 1 || rad < 1) return 0;
    /* the 3x3 grid turned by atan(1/2): (x, y) -> (x c - y s, x s + y c), weights 1-2-1 a side */
    const double c = 0.894427191, sn = 0.447213595;
    char taps[640];
    int tn = 0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            const int wt = (2 - (x < 0 ? -x : x)) * (2 - (y < 0 ? -y : y));
            tn += snprintf(taps + tn, sizeof taps - (size_t)tn, "%s float3(%.6f, %.6f, %.4f)",
                           tn ? "," : "", x * c - y * sn, x * sn + y * c, wt / 16.0);
        }
    /* Each of the nine reads its whole step: an m x m box of compare taps at most one host texel apart, so the
     * bilinear compares meet and the edge is one ramp, not nine copies of it with flat bands between (a step
     * above a texel left gaps: measured, the edge's luma gradient rose instead of falling). m stops at 4 (144
     * taps at a 4x atlas with the default step); integrated GPUs keep their atlas at 2x, so m <= 2 there. */
    const double step = rad / 10.0 * pct / 100.0;   /* host texels */
    u32 mb = (u32)(step + 0.999);
    if (mb < 1) mb = 1;
    if (mb > 4) mb = 4;
    /* A tap away from the centre compares the receiver's own depth at that spot, not the centre's: the depth's
     * slope across the shadow map, from the screen derivatives (the receiver plane), clamped so a silhouette
     * can't throw it far. Without it a sloped surface shaded itself under the wider kernel (measured: the
     * gradient in lit areas rose with the radius, the look of acne). */
    char helper[2400];
    const int hn = snprintf(helper, sizeof helper,
        "float rsx_pcf(Texture2D<float> t, SamplerComparisonState s, float2 uv, float z)\n"
        "{\n"
        "    const float3 rdx = ddx(float3(uv, z)), rdy = ddy(float3(uv, z));\n"
        "    const float rdet = rdx.x * rdy.y - rdx.y * rdy.x;\n"
        "    const float2 zb = abs(rdet) > 1e-20 ?\n"
        "        float2(rdy.y * rdx.z - rdx.y * rdy.z, rdx.x * rdy.z - rdy.x * rdx.z) / rdet : (float2)0;\n"
        "    if (any(uv != saturate(uv))) return t.SampleCmpLevelZero(s, uv, z);\n"
        "    float w, h;\n"
        "    t.GetDimensions(w, h);\n"
        "    const float2 ts = 1.0 / float2(w, h);\n"
        "    const float2 c0 = min(floor(uv * %u.0), %u.0) / %u.0;\n"
        "    const float2 lo = c0 + ts * 0.5, hi = c0 + 1.0 / %u.0 - ts * 0.5;\n"
        "    const float2 d = ts * %.6f;\n"
        "    static const float3 k[9] = {%s };\n"
        "    float sum = 0.0;\n"
        "    [unroll] for (int i = 0; i < 9; i++)\n"
        "        [unroll] for (int j = 0; j < %u; j++) {\n"
        "            const float2 q = uv + k[i].xy * d + (float2(j %% %u, j / %u) + 0.5 - 0.5 * %u.0) * (d / %u.0);\n"
        "            const float2 qc = clamp(q, lo, hi);\n"
        "            sum += k[i].z * t.SampleCmpLevelZero(s, qc, z + clamp(dot(qc - uv, zb), -0.01, 0.01));\n"
        "        }\n"
        "    return sum / %u.0;\n"
        "}\n", cells, cells - 1, cells, cells, step, taps, mb * mb, mb, mb, mb, mb, mb * mb);
    if (hn <= 0 || hn >= (int)sizeof helper) return 0;
    const char* m = strstr(hlsl, " main(");
    if (!m) return 0;
    const char* ls = m;
    while (ls > hlsl && ls[-1] != '\n') ls--;
    if (strstr(hlsl, k_tap) < m) return 0;   /* a tap before main: not the decompiler's shape */
    char* buf = (char*)malloc(cap);
    if (!buf) return 0;
    FxOut o = { buf, 0, cap, 0 };
    fx_put(&o, hlsl, (size_t)(ls - hlsl));
    fx_puts(&o, helper);
    const char* at = ls;
    int k = 0;
    for (const char* p = strstr(ls, k_tap); p; p = strstr(p + 1, k_tap)) {
        const char* tex = p;   /* back over the texture's name, rsx_texN */
        while (tex > at && (tex[-1] == '_' || (tex[-1] >= 'a' && tex[-1] <= 'z') || (tex[-1] >= '0' && tex[-1] <= '9')))
            tex--;
        if (p - tex < 8 || memcmp(tex, "rsx_tex", 7)) { o.bad = 1; break; }
        fx_put(&o, at, (size_t)(tex - at));
        fx_puts(&o, "rsx_pcf(");
        fx_put(&o, tex, (size_t)(p - tex));
        fx_puts(&o, ", ");
        at = p + strlen(".SampleCmpLevelZero(");   /* the sampler and the rest as they were */
        k++;
    }
    fx_puts(&o, at);
    if (o.bad || o.n >= cap || !k) { free(buf); return 0; }
    memcpy(hlsl, buf, o.n);
    hlsl[o.n] = 0;
    free(buf);
    return k;
}

/* A fragment program's text in effects-quality variant fxv (dr_fxv), as
 * vp_get_fp_pso makes it; the pipeline index's build makes its rows' texts
 * with it too. A program that is not the shape the variant expects (BOX: one
 * unit-0 tap, or with FXV_ALL any number; LINE: one centre tap, whose coordinate starts with the
 * interpolant, and at least one other) is left as it was. Returns how many
 * samples it changed. */
int rsxc_shader_fx(char* hlsl, u32 cap, u32 fxv)
{
    if (hlsl && cap && (fxv & FXV_PCF)) return fx_pcf(hlsl, cap, fxv);
    if (!hlsl || !cap || !(fxv & (FXV_BOX | FXV_LINE))) return 0;
    FxHit h[FX_HITS];
    const int nh = fx_find(hlsl, h);
    if (nh < 1) return 0;
    int kind[FX_HITS];
    memset(kind, 0, sizeof kind);
    if (fxv & FXV_BOX) {
        const u32 pct = fxv & 0xFFFFu;
        const int all = (fxv & FXV_ALL) != 0;   /* every tap, not the one */
        if ((!all && nh != 1) || pct <= 100 || pct > 800) return 0;
        char helper[1024];
        if (all) {
            /* A same-size blur's taps (RSX_FX_SPREAD_FP) sit two game texels apart, and the
             * game's bilinear filter reads both, so its blur has no gaps. Scaled, each pixel's
             * taps land on host texel centres: a box in whole-texel steps reads only odd
             * offsets and lets a dot grid through. So read the texture as the game's size
             * would: the four game texels around uv, each the average of its square of host
             * texels (m samples a side, one up to 200%), blended bilinearly. Four samples a
             * tap up to 200%; no gaps at any scale. The named programs filter bilinearly. */
            const u32 m = (pct + 199) / 200;
            snprintf(helper, sizeof helper,
                "float4 rsx_fx_box(Texture2D t, SamplerState s, float2 uv)\n"
                "{\n"
                "    float w, h;\n"
                "    t.GetDimensions(w, h);\n"
                "    const float2 g = float2(w, h) * %.6f;\n"
                "    const float2 p = uv * g - 0.5;\n"
                "    const float2 i = floor(p);\n"
                "    const float2 f = p - i;\n"
                "    float4 c[4];\n"
                "    [unroll] for (int k = 0; k < 4; k++) {\n"
                "        const float2 q = (i + float2(k & 1, k >> 1) + 0.5) / g;\n"
                "        float4 a = (float4)0;\n"
                "        [unroll] for (int x = 0; x < %u; x++)\n"
                "            [unroll] for (int y = 0; y < %u; y++)\n"
                "                a += t.SampleLevel(s, q + (float2(x, y) + 0.5 - 0.5 * %u.0) / (g * %u.0), 0);\n"
                "        c[k] = a / %u.0;\n"
                "    }\n"
                "    return lerp(lerp(c[0], c[1], f.x), lerp(c[2], c[3], f.x), f.y);\n"
                "}\n", 100.0 / pct, m, m, m, m, m * m);
            for (int i = 0; i < nh; i++) kind[i] = 1;
            return fx_build(hlsl, cap, h, nh, kind, helper, NULL, 0, 0);
        }
        const u32 n = (pct + 99) / 100;   /* taps a side, over the game-size tap's area */
        snprintf(helper, sizeof helper,
            "float4 rsx_fx_box(Texture2D t, SamplerState s, float2 uv)\n"
            "{\n"
            "    float w, h;\n"
            "    t.GetDimensions(w, h);\n"
            "    const float2 d = (%.4f / %u.0) / float2(w, h);\n"
            "    float4 a = (float4)0;\n"
            "    [unroll] for (int i = 0; i < %u; i++)\n"
            "        [unroll] for (int j = 0; j < %u; j++)\n"
            "            a += t.SampleLevel(s, uv + (float2(i, j) + 0.5 - 0.5 * %u.0) * d, 0);\n"
            "    return a / %u.0;\n"
            "}\n", 2.0 * pct / 100.0, n, n, n, n, n * n);
        kind[0] = 1;
        return fx_build(hlsl, cap, h, nh, kind, helper, NULL, 0, 0);
    }
    int centre = -1;
    for (int i = 0; i < nh; i++)
        if (!strncmp(hlsl + h[i].co, "((input.", 8)) {
            if (centre >= 0) return 0;
            centre = i;
        }
    if (centre < 0 || nh < 2) return 0;
    int first = 1;
    for (int i = 0; i < nh; i++) {
        if (i == centre) continue;
        kind[i] = first ? 2 : 3;
        first = 0;
    }
    const size_t clen = h[centre].ce - h[centre].co;
    char* c = (char*)malloc(clen + 1);
    if (!c) return 0;
    memcpy(c, hlsl + h[centre].co, clen);
    c[clen] = 0;
    const int k = fx_build(hlsl, cap, h, nh, kind, k_fx_line, c, clen, 1);
    free(c);
    return k;
}

/* Hash + compile the CURRENT rsx_state vertex program into the VS cache;
 * returns the cache slot (or -1). Called at draw-record time so each draw
 * carries the VP that was loaded when it was submitted. */
static u32 vp_hash_ucode(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h ? h : 1u;
}

/* vp_get_vs_mode (rsx_d3d12_backend.c) without its cache, in two halves:
 * vp_vs_locate finds the program the state has loaded at its start and keys
 * it, which is all the cache's lookup needs; vp_vs_text makes the text a
 * miss compiles. VP_START_OFF, VP_W_ONE and VP_BYPASS read as they do there.
 * The VS cache, its memo (RSX_VP_MEMO) and the dumps (VP_DUMP, RSX_DBG_VP)
 * stay with the caller. */
static int vp_vs_locate(const rsx_state* st, int fetch, rsxc_vs_program* vp)
{
    extern u32 rsx_vp_program_size_instrs(const u8*, u32);
    if (!st || st->vp_ucode_bytes < 16) return -1;
    /* Start at the instruction SET_TRANSFORM_PROGRAM_START selects, not at 0.
     * The microcode store holds every resident program -- this title keeps its
     * scene, fluid, caustics and droplet programs in it at once -- so
     * decompiling from 0 ran the scene's transform for every draw. That is why
     * the fluid's 114300 vertices rasterized nothing: they were being pushed
     * through the wrong program.
     * VP_START_OFF=1 restores the old always-from-zero behaviour. */
    u32 vstart = 0;
    { static int off = -1; PS3_KNOB(off, getenv("VP_START_OFF") ? 1 : 0);
      if (!off) vstart = st->transform_program_start * 16u; }
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u8* vuc = st->vp_ucode + vstart;
    u32 vlen = avail;
    /* Key the program by its own instructions, up to its end bit. The store
     * holds every resident program, so hashing to the end of the store made
     * each program's key change whenever any program after it was uploaded. */
    int vend = 0;
    { const u32 instrs = rsx_vp_program_size_instrs(vuc, vlen);
      if (instrs) { vlen = instrs * 16u; vend = 1; } }
    u32 hash = vp_hash_ucode(vuc, vlen);
    if (fetch) hash ^= 0x9E3779B9u;
    vp->code = vuc;
    vp->vstart = vstart;
    vp->vlen = vlen;
    vp->end = vend;
    vp->hash = hash;
    return 0;
}

static int vp_vs_text(const rsxc_vs_program* vp, int fetch, char* hlsl, u32 cap, int* uses_c03)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    extern int rsx_vp_decompile_fetch(const uint8_t*, u32, char*, u32);
    const u8* vuc = vp->code;
    const u32 vlen = vp->vlen;
    int ni = fetch ? rsx_vp_decompile_fetch(vuc, vlen, hlsl, cap)
                   : rsx_vp_decompile(vuc, vlen, hlsl, cap);
    if (ni <= 0) return ni;
    /* VP_BYPASS=1: replace the guest transform with a direct map of attribute 0
     * into clip space. If geometry appears with this on, everything from the
     * input layout through raster/depth/present is sound and the fault is the
     * transform (constants or the decompiled program); if it stays blank, the
     * fault is upstream of the shader -- the attribute binding itself. Patched
     * in place, space-padded to the original length so offsets stay valid. */
    /* VP_W_ONE=1: keep the guest transform but force the clip-space w to 1.
     * Different from VP_BYPASS, which replaces the whole position: this tests
     * only the hypothesis that w is wrong. This title's VP ends
     *   { float4 _v = (float4)((vp_c[467]).xxxx); o[0].w = _v.w; }
     * with c467 = (-1, 1, 0, 0), so w = -1 and the clipper discards every
     * vertex. Patched in place, space-padded so offsets stay valid. */
    if (getenv("VP_W_ONE")) {
        static const char anchor[] = "o[0].w = _v.w;";
        static const char repl[]   = "o[0].w = 1.0;";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (getenv("VP_BYPASS")) {
        static const char anchor[] =
            "Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);";
        static const char repl[] = "Out.pos = float4(v[0].xy * 0.5, 0.5, 1.0);";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (uses_c03)
        *uses_c03 =
        (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    return ni;
}

/* Offline warm-up of the shader disk cache (rsx_shader_precompile). */
int rsxc_shader_hlsl(int fragment, const u8* ucode, u32 ucode_len, u32 vp_start_slot,
                          int exp32, u32 cube_mask, u32 d2c_mask, char* out, u32 cap)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    extern int rsx_vp_decompile_fetch(const uint8_t*, u32, char*, u32);
    extern u32 rsx_vp_program_size_instrs(const u8*, u32);
    extern void rsx_vp_set_branch_base(u32);
    if (!ucode || !out || cap < 2) return 0;
    if (fragment == 1 || fragment == 3) {
        /* The decompiler may read up to RSX_FP_MAX_BYTES, as it does from
         * guest memory; give it a zero tail. */
        u8* buf = (u8*)calloc(1, RSX_FP_MAX_BYTES);
        if (!buf) return 0;
        memcpy(buf, ucode, ucode_len < RSX_FP_MAX_BYTES ? ucode_len : RSX_FP_MAX_BYTES);
        /* (Never the receiver edit: the start's passes and the index make the
         * plain texts, which a lit draw takes while its edited one builds in
         * the background; they would otherwise be missing, and the draw would
         * compile them on the spot. The edited ones come from the manifest.) */
        int n = fp_build_hlsl(buf, exp32, cube_mask, d2c_mask, out, cap, 0, 0, 0);
        free(buf);
        /* 3: as a draw without a depth test on a scaled target has it (the
         * sprite-edge clamp, vp_get_fp_pso). */
        if (fragment == 3 && n > 0 && !fp_inject_uvclamp(out, cap)) n = 0;
        return n;
    }
    /* The binary holds big-endian words; rsx_state keeps the words
     * SET_TRANSFORM_PROGRAM delivered, little-endian. Then as vp_get_vs_mode:
     * trimmed to the END instruction, branch targets made relative to the
     * slot the program is loaded at. */
    u32 vlen = ucode_len & ~3u;
    u8* w = (u8*)malloc(vlen ? vlen : 4);
    if (!w) return 0;
    for (u32 i = 0; i < vlen; i += 4) {
        w[i] = ucode[i + 3]; w[i + 1] = ucode[i + 2]; w[i + 2] = ucode[i + 1]; w[i + 3] = ucode[i];
    }
    { const u32 instrs = rsx_vp_program_size_instrs(w, vlen);
      if (instrs) vlen = instrs * 16u; }
    rsx_vp_set_branch_base(vp_start_slot);
    int n = fragment == 2 || fragment == 5 ? rsx_vp_decompile_fetch(w, vlen, out, cap)
                                           : rsx_vp_decompile(w, vlen, out, cap);
    rsx_vp_set_branch_base(0);
    free(w);
    /* 4, 5: kind 0's or 2's with the sprite-edge clamp (vs_inject_uvclamp). */
    if (fragment >= 4 && n > 0 && !vs_inject_uvclamp(out, cap, fragment == 5)) n = 0;
    return n;
}

/* The pipeline index's fingerprint of a program, from its ucode as a Cg
 * binary holds it (big-endian words): what pso_index_note takes from the
 * guest. A fragment program: rsx_fp_code_hash64. A vertex program: FNV-1a 64
 * of its words as the transform program store holds them (little-endian), up
 * to its END instruction. */
u64 rsxc_program_hash64(int fragment, const u8* ucode, u32 ucode_len)
{
    extern u32 rsx_vp_program_size_instrs(const u8*, u32);
    if (!ucode || !ucode_len) return 0;
    if (fragment) {
        u8* buf = (u8*)calloc(1, RSX_FP_MAX_BYTES);
        if (!buf) return 0;
        memcpy(buf, ucode, ucode_len < RSX_FP_MAX_BYTES ? ucode_len : RSX_FP_MAX_BYTES);
        const u64 h = rsx_fp_code_hash64(buf, RSX_FP_MAX_BYTES);
        free(buf);
        return h;
    }
    u32 vlen = ucode_len & ~3u;
    u8* w = (u8*)malloc(vlen ? vlen : 4);
    if (!w) return 0;
    for (u32 i = 0; i < vlen; i += 4) {
        w[i] = ucode[i + 3]; w[i + 1] = ucode[i + 2]; w[i + 2] = ucode[i + 1]; w[i + 3] = ucode[i];
    }
    { const u32 instrs = rsx_vp_program_size_instrs(w, vlen);
      if (instrs) vlen = instrs * 16u; }
    const u64 h = fnv_bytes(14695981039346656037ull, w, vlen);
    free(w);
    return h;
}

u64 rsxc_shader_key(int fragment, const char* hlsl)
{
    const char* profile = fragment ? "ps_5_0" : "vs_5_0";
    return hlsl ? shader_key(hlsl, strlen(hlsl), profile) : 0;
}

int rsxc_shader_fp_variants(const u8* ucode, u32 ucode_len, u32* out, int max)
{
    u8* buf = (u8*)calloc(1, RSX_FP_MAX_BYTES);
    if (!buf) return 0;
    memcpy(buf, ucode, ucode_len < RSX_FP_MAX_BYTES ? ucode_len : RSX_FP_MAX_BYTES);
    const u32 hash = rsx_fp_code_hash(buf, RSX_FP_MAX_BYTES);
    free(buf);
    fpv_load();
    int n = 0;
    for (int i = 0; i < s_fpv_n && n < max; i++)
        if (s_fpv[i].hash == hash) {
            out[n * 3 + 0] = s_fpv[i].exp32; out[n * 3 + 1] = s_fpv[i].cube;
            out[n * 3 + 2] = s_fpv[i].d2c; n++;
        }
    return n;
}

/* The draw path's entry points (rsxc_shader.h), over the copies above. */
int rsxc_fp_build_hlsl(const u8* ucode, int exp32, u32 cube_mask, u32 d2c_mask,
                       char* hlsl, size_t cap, u32 fp_addr, int note, int ls)
{
    return fp_build_hlsl(ucode, exp32, cube_mask, d2c_mask, hlsl, cap, fp_addr, note, ls);
}
int rsxc_fp_baked(void) { return s_fp_baked; }
int rsxc_fp_inject_uvclamp(char* hlsl, size_t cap) { return fp_inject_uvclamp(hlsl, cap); }
/* The camera cut test, apart from the state so a unit test can run it (libs/video/tests/test_mv_cut.c;
 * rsxc_mv.inc's mv_cm_pick calls it).
 * co: the cosine of the camera's turn since the last batch, sn: its step (m); pdeg, pstep: the last batch's turn
 * (degrees) and step, 0 after a cut or none; rate: 1 for a base of 60 fps or more, 2 for 30 (the limits at 25
 * degrees and 2 m are a batch's at 60: a base of 30 turns twice as far in one batch), at most 3.
 * At rate 1 the limits are those two. At more, they are scaled by the rate, but only while the camera was already
 * moving (the last batch turned 6 degrees or stepped 0.25 m) and this batch's turn and step are about what a
 * continuing move gives: at most twice the last one's plus 6 degrees, plus 0.5 m. A stick turn ramps up over
 * several batches; a shot change, a warp or a load starts from rest or jumps in one, and is caught as before.
 * Returns 1 for a cut; *widened is set to 1 if the unscaled limits would have called it one. */
int rsxc_mv_cut(double co, double sn, double pdeg, double pstep, int rate, int* widened)
{
    const int was = co < RSXC_MV_CUT_COS || sn > RSXC_MV_CUT_STEP;
    int cut = was;
    if (was && rate > 1 && (pdeg >= 6.0 || pstep >= 0.25)) {
        const double deg = acos(co < -1.0 ? -1.0 : co > 1.0 ? 1.0 : co) * 57.29578;
        if (deg <= 2.0 * pdeg + 6.0 && sn <= 2.0 * pstep + 0.5)
            cut = co < cos((rate > 3 ? 3 : rate) * 25.0 / 57.29578) || sn > RSXC_MV_CUT_STEP * (rate > 3 ? 3 : rate);
    }
    if (widened) *widened = was && !cut;
    return cut;
}

/* The pairing reach (rsxc_shader.h): a speed, not a length. The guard was set at 5 m a scene; an object that
 * moves that far in a 60th moves twice as far in a 30th, so a base of 30 fps lost its real matches past 5 m
 * (they fell to the camera's motion: a fast enemy ghosts). Clamped to 1..2 60ths, as the camera cut's rate. */
float rsxc_mv_reach(double dt)
{
    double r = dt * 60.0;
    /* (no time, NaN, or a 60 fps frame with the jitter of the clock it was read from: the plain reach) */
    if (!(r >= RSXC_MV_REACH_SLACK)) r = 1.0;
    else if (r > 2.0) r = 2.0;
    return (float)(RSXC_MV_JUMP * r);
}

int rsxc_vs_inject_uvclamp(char* hlsl, size_t cap, int fetch) { return vs_inject_uvclamp(hlsl, cap, fetch); }
int rsxc_vs_inject_mv(char* hlsl, size_t cap, u32 bank_f4) { return vs_inject_mv(hlsl, cap, bank_f4); }
int rsxc_fp_inject_mv(char* hlsl, size_t cap, int blended) { return fp_inject_mv(hlsl, cap, blended); }
const char* rsxc_uvclamp_gs_hlsl(size_t* len) { return uvclamp_gs_src(len); }
char* rsxc_fp_out_anchor(char* hlsl, char** end, int want_stmt) { return fp_out_anchor(hlsl, end, want_stmt); }
int rsxc_fp_set_out(char* hlsl, size_t cap, const char* expr) { return fp_set_out(hlsl, cap, expr); }
u32 rsxc_fp_hash_at(u32 off, u32* size_out) { return fp_hash_at(off, size_out); }
u32 rsxc_fp_units_at(u32 off) { return fp_units_at(off); }
int rsxc_fp_seen(int i, u32* ea, u32* len)
{
    if (i < 0 || i >= s_fp_seen_n) return s_fp_seen_n;
    if (ea) *ea = s_fp_seen[i][0];
    if (len) *len = s_fp_seen[i][1];
    return s_fp_seen_n;
}
int rsxc_vs_locate(const struct rsx_state* st, int fetch, rsxc_vs_program* vp)
{
    return vp ? vp_vs_locate(st, fetch, vp) : -1;
}
int rsxc_vs_text(const rsxc_vs_program* vp, int fetch, char* hlsl, u32 cap, int* uses_c03)
{
    return vp && vp->code && hlsl ? vp_vs_text(vp, fetch, hlsl, cap, uses_c03) : -1;
}
u64 rsxc_vs_code64(const rsxc_vs_program* vp)
{
    return vp && vp->code ? fnv_bytes(14695981039346656037ull, vp->code, vp->vlen) : 0;
}

#else
typedef int rsxc_shader_off;   /* (a file with no declaration is not ISO C) */
#endif /* PS3RECOMP_RSX_HAL */
