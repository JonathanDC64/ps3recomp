/*
 * ps3recomp - the RSX shader texts, for the portable renderer (rsxcore)
 *
 * The HLSL today's D3D12 renderer compiles for a guest program, built
 * without any graphics API (rsxc_shader.c, copied from rsx_d3d12_backend.c).
 * Same program and draw state, same text, so the same shader cache key K:
 * the new path's D3D12 backend shares today's .dxbc files.
 *
 * Built only with PS3RECOMP_RSX_HAL.
 */
#ifndef PS3RECOMP_RSXC_SHADER_H
#define PS3RECOMP_RSXC_SHADER_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct rsx_state;

/* Today's offline exports, renamed (rsx_d3d12_backend.h has the contracts):
 *  rsxc_shader_hlsl   rsx_d3d12_shader_hlsl: kind 0 vertex, 1 fragment,
 *                     2 vertex in fetch form, 3 fragment with the sprite-edge
 *                     clamp. Returns the instruction count, <= 0 on failure.
 *                     Not thread-safe (the decompilers' statics). The new
 *                     path's own kinds (no export has them): 4 vertex and 5
 *                     vertex in fetch form, with the clamp's geometry half
 *                     (rsxc_vs_inject_uvclamp), for a GPU without geometry
 *                     shaders; their key is a vertex shader's
 *                     (rsxc_shader_key(0, ...)).
 *  rsxc_shader_hdr    rsx_d3d12_shader_hdr: the HDR variant hdrv, in place.
 *  rsxc_shader_fx     (no export has it) the effects-quality variant fxv, in
 *                     place; see FXV_BOX, FXV_LINE and FXV_PCF.
 *  rsxc_shader_key    rsx_d3d12_shader_key: the .dxbc cache key of a text.
 *  rsxc_program_hash64  rsx_d3d12_program_hash64: the pipeline index's
 *                     fingerprint of a program.
 *  rsxc_shader_fp_variants  rsx_d3d12_shader_fp_variants: the cache's
 *                     fp_variants.txt entries for a fragment program. */
int rsxc_shader_hlsl(int fragment, const u8* ucode, u32 ucode_len, u32 vp_start_slot,
                     int exp32, u32 cube_mask, u32 d2c_mask, char* out, u32 cap);
int rsxc_shader_hdr(char* hlsl, u32 cap, u32 hdrv);

/* The effects-quality variants of a fragment program (RSX_FX, dr_fxv in
 * rsxc_fp.inc; a port's "Effects quality: High" row): fxv is 0, or
 * one of these, with BOX's low 16 bits the scale of the target it reads, in
 * percent (101-800). rsxc_shader_fx rewrites the text in place and returns
 * how many samples it changed; 0, with the text as it was, when fxv is 0, the
 * program is not the shape the variant expects, or the text would not fit
 * in cap.
 *   FXV_BOX   a program with one tap of unit 0 (the shrink into the
 *             depth-of-field and bloom targets): that tap averages the
 *             host texels the tap covers at the game's size.
 *   FXV_ALL   with FXV_BOX: every unit-0 tap of the program becomes the
 *             average (the depth-of-field blur passes, whose 16 taps lie
 *             2 game texels apart and so skip host texels at 200%), not
 *             only a program with one; the helper is made once.
 *   FXV_LINE  a program with one centre tap of unit 0 (its coordinate is the
 *             interpolant's) and taps along a line from it (the camera
 *             motion blur's): each tap averages a short run along that line
 *             as far as the line's step is long in host texels. */
#define FXV_BOX  0x01000000u
#define FXV_LINE 0x02000000u
#define FXV_ALL  0x04000000u
/* FXV_PCF (RSX_SHADOW_SOFT, dr_pcfv in rsxc_fp.inc; a port's "Shadow edges:
 * Soft" row), apart from the three above: every depth-compare tap of the
 * program becomes a rotated 9-tap filter (fx_pcf in rsxc_shader.c). Its low
 * 12 bits are the shadow map's host size over its guest size in percent
 * (25-800), bits 12-15 the atlas cells a side (1-15), bits 16-23 the kernel's
 * step in tenths of a guest texel (1-255). */
#define FXV_PCF  0x08000000u
#define FXV_PCF_MAKE(pct, cells, rad) (FXV_PCF | ((u32)(pct) & 0xFFFu) | (((u32)(cells) & 0xFu) << 12) |                                        (((u32)(rad) & 0xFFu) << 16))
#define FXV_PCF_PCT(v)    ((v) & 0xFFFu)
#define FXV_PCF_CELLS(v)  (((v) >> 12) & 0xFu)
#define FXV_PCF_RADIUS(v) (((v) >> 16) & 0xFFu)
int rsxc_shader_fx(char* hlsl, u32 cap, u32 fxv);
u64 rsxc_shader_key(int fragment, const char* hlsl);
u64 rsxc_program_hash64(int fragment, const u8* ucode, u32 ucode_len);
int rsxc_shader_fp_variants(const u8* ucode, u32 ucode_len, u32* out, int max);

/* The draw path's pieces.
 *  rsxc_fp_build_hlsl   fp_build_hlsl: a fragment program's text, its
 *                       inline constants from b1 (ucode readable for
 *                       RSX_FP_MAX_BYTES); note = 1 records the variant in
 *                       fp_variants.txt; ls = 1 makes the light shadows'
 *                       receiver edit where the program has one (RSX_LIGHT_SHADOWS,
 *                       below; its text then has pl_cube_vis). Returns the
 *                       instruction count.
 *  rsxc_fp_baked        1 if the last one had more constants than b1 holds
 *                       (baked into its text).
 *  rsxc_fp_inject_uvclamp  the pixel half of the sprite-edge clamp; 0 leaves
 *                       the text as it was.
 *  rsxc_uvclamp_gs_hlsl the geometry half's source (gs_5_0, entry "main").
 *  rsxc_vs_inject_uvclamp  kind 4: a vertex text (rsxc_vs_text's, fetch
 *                       form or not) made to do the geometry half itself, for
 *                       a draw the core turns into a list of triangles read
 *                       from a table (rsxc_shader.c says how); 0 leaves the
 *                       text as it was.
 *  rsxc_fp_out_anchor / rsxc_fp_set_out  colour 0's expression, for the
 *                       debug rewrites.
 *  rsxc_fp_hash_at / rsxc_fp_units_at  rsx_fp_code_hash, size and sampled
 *                       units of the program at a guest offset, memoised.
 *  rsxc_fp_seen         the guest ranges rsxc_fp_hash_at has seen (for the
 *                       write-back's RSX_WRITE_COLOR_LOG): entry i into
 *                       *ea and *len; returns how many there are. */
int rsxc_fp_build_hlsl(const u8* ucode, int exp32, u32 cube_mask, u32 d2c_mask,
                       char* hlsl, size_t cap, u32 fp_addr, int note, int ls);
int rsxc_fp_baked(void);
int rsxc_fp_inject_uvclamp(char* hlsl, size_t cap);
const char* rsxc_uvclamp_gs_hlsl(size_t* len);
int rsxc_vs_inject_uvclamp(char* hlsl, size_t cap, int fetch);
/* RSX_MV (rsxc_mv.inc): a vertex text that also outputs the clip position
 * from a second bank in b0, bank_f4 float4s on (MVCUR, MVPREV), and a
 * single-target fragment text that writes the motion between them to
 * target 1. 0 leaves the text as it was. */
int rsxc_vs_inject_mv(char* hlsl, size_t cap, u32 bank_f4);
int rsxc_fp_inject_mv(char* hlsl, size_t cap, int blended);
/* RSX_MV's camera cut test (rsxc_mv.inc's mv_cm_pick; the unit test is libs/video/tests/test_mv_cut.c): the limits
 * at 60 fps are 25 degrees and 2 m a batch. rsxc_mv_cut (rsxc_shader.c) says what a rate of 2 (a base of 30 fps) does
 * to them. 1 for a cut; *widened is set if the plain limits would have cut where it did not. */
#define RSXC_MV_CUT_COS  0.9063f
#define RSXC_MV_CUT_STEP 2.0f
int rsxc_mv_cut(double co, double sn, double pdeg, double pstep, int rate, int* widened);
/* RSX_MV_REACH (rsxc_mv.inc's mv_reach; tested in test_mv_cut.c): how far (m) from where a draw stood in the last
 * scene its match may be: RSXC_MV_JUMP at 60 fps or more, scaled by the time between the two scenes up to twice
 * that at 30 fps or less (dt in seconds; 0 or less: no time known, the 60 fps reach). The knob is on by default.
 * A gap under RSXC_MV_REACH_SLACK 60ths (up to 18.3 ms) counts as a 60 fps one: a frame's timer noise at 60 fps
 * leaves the reach alone. */
#define RSXC_MV_JUMP 5.0f
#define RSXC_MV_REACH_SLACK 1.1
float rsxc_mv_reach(double dt);
char* rsxc_fp_out_anchor(char* hlsl, char** end, int want_stmt);
int rsxc_fp_set_out(char* hlsl, size_t cap, const char* expr);
u32 rsxc_fp_hash_at(u32 off, u32* size_out);
u32 rsxc_fp_units_at(u32 off);
int rsxc_fp_seen(int i, u32* ea, u32* len);

/* RSX_LIGHT_SHADOWS (rsxc_pl.inc): the host's table of the fragment programs
 * with point lights, by rsx_fp_code_hash; k[i] = light i's fp_constants
 * indices: its two position slots (xyz position, w falloff scale) and its two
 * colour slots (xyz colour, w falloff end).
 *  rsxc_light_row_make   one program's row, from its ucode (usz bytes) and,
 *                        for each of its n lights (1-4), the ucode byte
 *                        offsets of those four inline constants. 0 when an
 *                        offset is not one of the program's constants.
 *  rsxc_light_table_set  the table (copied), once, before rendering starts;
 *                        a later call is ignored. With none, the knob does
 *                        nothing.
 *  rsxc_light_table_size / rsxc_light_lookup  its size; a program's row (n, or
 *                        0 when it has none).
 *  rsxc_light_edited     1 when the program's text has the receiver edit (it
 *                        is skipped for a program that uses unit 15 or more
 *                        than 124 constants): only then do its draws get the
 *                        atlas and the cubes' lights.
 *  rsxc_light_wants      1 when a draw of the program should ask for the
 *                        edited text (it has a row, and the edit has not been
 *                        skipped or failed for it).
 *  rsxc_light_stats      the table's programs with the edit made / skipped or
 *                        failed / not tried yet. */
typedef struct rsxc_light_row { uint32_t hash; uint8_t n; uint8_t k[4][4]; } rsxc_light_row;
int rsxc_light_row_make(const uint8_t* ucode, uint32_t usz, int n, const uint32_t (*offs)[4], rsxc_light_row* out);
void rsxc_light_table_set(const rsxc_light_row* rows, uint32_t n);
int rsxc_light_table_size(void);
int rsxc_light_lookup(uint32_t hash, uint8_t (*k)[4]);
int rsxc_light_edited(uint32_t hash);
int rsxc_light_wants(uint32_t hash);
void rsxc_light_stats(int* edited, int* skipped, int* untried);
int rsxc_light_mode(void);    /* RSX_LIGHT_SHADOWS, 0-2; 0 without a table */
extern int rsxc_pl_spread;   /* the soft edge's points: 9, or 4 on integrated GPUs */

/* A vertex program as the state holds it at its transform program start. */
typedef struct rsxc_vs_program {
    const u8* code;   /* in the state's store, from the start slot */
    u32 vstart;       /* its byte offset there */
    u32 vlen;         /* its bytes, to its END instruction (all that follow without one) */
    int end;          /* 1 if it has an END instruction */
    u32 hash;         /* the VS cache's key: FNV-1a 32 of the bytes, salted for fetch form */
} rsxc_vs_program;

/* rsxc_vs_locate: find and key the state's program (0, -1 if there is none).
 * rsxc_vs_text: its text, as vp_get_vs_mode compiles it (today's buffer is
 * 262144 bytes); *uses_c03 = 1 if it reads vp_c[0..3]. Returns the
 * instruction count, <= 0 on failure.
 * rsxc_vs_code64: FNV-1a 64 of its bytes (the pipeline index's fingerprint). */
int rsxc_vs_locate(const struct rsx_state* st, int fetch, rsxc_vs_program* vp);
int rsxc_vs_text(const rsxc_vs_program* vp, int fetch, char* hlsl, u32 cap, int* uses_c03);
u64 rsxc_vs_code64(const rsxc_vs_program* vp);

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSXC_SHADER_H */
