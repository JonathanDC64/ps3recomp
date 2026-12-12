/* --- Guest blend state -> packed PSO key ----------------------------------
 * RSX blend factors/equation carry GL enums; each SFACTOR/DFACTOR/EQUATION
 * word packs (alpha<<16)|colour. The key packs D3D12 enums so the PSO cache
 * distinguishes real blend modes: bit0 enable, [5:1] srcC, [10:6] dstC,
 * [15:11] srcA, [20:16] dstA, [23:21] opC, [26:24] opA. DeferredShading's
 * light accumulation is additive (ONE,ONE) -- the old hardcoded straight-
 * alpha PSO turned each light pass into a screen-blanking flash. */
static u8 gl_blend_factor_gpu(u32 f, int is_alpha)
{
    switch (f & 0xFFFF) {
    case 0x0000: return GPU_BLEND_ZERO;
    case 0x0001: return GPU_BLEND_ONE;
    case 0x0300: return is_alpha ? GPU_BLEND_SRC_ALPHA     : GPU_BLEND_SRC_COLOR;
    case 0x0301: return is_alpha ? GPU_BLEND_INV_SRC_ALPHA : GPU_BLEND_INV_SRC_COLOR;
    case 0x0302: return GPU_BLEND_SRC_ALPHA;
    case 0x0303: return GPU_BLEND_INV_SRC_ALPHA;
    case 0x0304: return GPU_BLEND_DEST_ALPHA;
    case 0x0305: return GPU_BLEND_INV_DEST_ALPHA;
    case 0x0306: return is_alpha ? GPU_BLEND_DEST_ALPHA     : GPU_BLEND_DEST_COLOR;
    case 0x0307: return is_alpha ? GPU_BLEND_INV_DEST_ALPHA : GPU_BLEND_INV_DEST_COLOR;
    case 0x0308: return GPU_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return GPU_BLEND_BLEND_FACTOR;       /* CONSTANT_COLOR   */
    case 0x8002: return GPU_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return GPU_BLEND_BLEND_FACTOR;       /* CONSTANT_ALPHA ~ */
    case 0x8004: return GPU_BLEND_INV_BLEND_FACTOR;
    default:     return GPU_BLEND_ONE;
    }
}
static u8 gl_blend_op_gpu(u32 e)
{
    switch (e & 0xFFFF) {
    case 0x8007: return GPU_BLEND_OP_MIN;
    case 0x8008: return GPU_BLEND_OP_MAX;
    case 0x800A: return GPU_BLEND_OP_SUBTRACT;
    case 0x800B: return GPU_BLEND_OP_REV_SUBTRACT;
    default:     return GPU_BLEND_OP_ADD;   /* 0x8006 FUNC_ADD / unset */
    }
}
/* Pack the guest's face-culling state for the PSO key.
 * bit0 = cull enabled, bit1 = cull FRONT (else BACK), bit2 = front face is CCW,
 * bit3 = depth is clamped, not clipped.
 * RSX/GL enums: CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408;
 * FRONT_FACE CW=0x0900 CCW=0x0901. rsx_commands seeds the reset state, BACK
 * and CCW.
 *
 * Depth: SET_ZMIN_MAX_CONTROL bit 0 clips, bit 4 clamps; clamping wins, and
 * no clipping means clamping (as RPCS3 sets depth clamp). Its reset value
 * clips. The guest pipelines used to clamp always, so a shadow map kept
 * casters outside the light's depth range, squashed onto its near or far
 * plane: the floor above, or things behind the light, threw shadows where
 * nothing stands (issue #286). */
static inline __attribute__((always_inline)) u32 rsx_cull_key(const rsx_state* st)
{
    if (!st) return 0;
    const u32 z = st->zminmax_control;
    u32 k = ((z & 0xF0u) || !(z & 0xFu)) ? 8u : 0u;
    if (!st->cull_face_enable) return k;
    k |= 1u;
    if (st->cull_face == 0x0404u || st->cull_face == 0x0408u) k |= 2u;  /* FRONT */
    if (st->front_face == 0x0901u) k |= 4u;                             /* CCW */
    return k;
}

/* Pack the guest's depth state for the PSO key: bit0 test enabled, bit1
 * writes on, bits 2-4 the compare function (GL enum 0x0200 NEVER .. 0x0207
 * ALWAYS, in the same order as gpu.h's GPU_CMP_* minus one). */
static u32 rsx_depth_key(const rsx_state* st)
{
    if (!st || !st->depth_test_enable) return 0;
    return 1u | (st->depth_mask ? 2u : 0u) | ((st->depth_func & 7u) << 2);
}

static u32 rsx_blend_key(const rsx_state* st, int enable)
{
    { static int _bd = -1; PS3_KNOB(_bd, getenv("BLENDDBG") ? 1 : 0);
      if (_bd) { static u32 seen[32]; static int ns=0;
        u32 sk = (enable?0x80000000u:0u) | (st ? (st->blend_sfactor & 0xFFFFu) : 0u);
        int f=0; for (int k2=0;k2<ns;k2++) if (seen[k2]==sk) f=1;
        if (!f && ns<32) { seen[ns++]=sk;
            fprintf(stderr, "[BLEND] enable=%d sfactor=0x%X dfactor=0x%X%c", enable,
                    st?st->blend_sfactor:0, st?st->blend_dfactor:0, 10); } } }
    if (!enable) return 0;
    /* Factors never programmed: keep the legacy straight-alpha behaviour
     * (dbgfont-style text enables blending without setting factors). */
    if (!st || (st->blend_sfactor == 0 && st->blend_dfactor == 0))
        return 1u
             | ((u32)GPU_BLEND_SRC_ALPHA     << 1)
             | ((u32)GPU_BLEND_INV_SRC_ALPHA << 6)
             | ((u32)GPU_BLEND_ONE           << 11)
             | ((u32)GPU_BLEND_INV_SRC_ALPHA << 16)
             | ((u32)GPU_BLEND_OP_ADD << 21) | ((u32)GPU_BLEND_OP_ADD << 24);
    return 1u
         | ((u32)gl_blend_factor_gpu(st->blend_sfactor,       0) << 1)
         | ((u32)gl_blend_factor_gpu(st->blend_dfactor,       0) << 6)
         | ((u32)gl_blend_factor_gpu(st->blend_sfactor >> 16, 1) << 11)
         | ((u32)gl_blend_factor_gpu(st->blend_dfactor >> 16, 1) << 16)
         | ((u32)gl_blend_op_gpu(st->blend_equation)       << 21)
         | ((u32)gl_blend_op_gpu(st->blend_equation >> 16) << 24);
}

/* Bound colour target count for a draw record: 1 (target A) + the contiguous
 * prefix of MRT B/C/D offsets. */
/* RSX depth texture formats (base, LN/UN stripped): DEPTH24_D8, its float
 * variant, DEPTH16, DEPTH16_FLOAT. They sample a depth surface. */
static int rsx_fmt_is_depth(u32 basef) { return basef >= 0x90 && basef <= 0x93; }

/* A unit samples with a depth comparison (a shadow map) when it holds a depth
 * format and its TEXTURE_ADDRESS zfunc [31:28] is a real test -- NEVER (0)
 * and ALWAYS (7) give constant results, so RSX reads the depth instead. */
static int dr_unit_shadow(const D3D12DrawRecord* dr, int u)
{
    if (!dr || !dr->tex[u].set || !rsx_fmt_is_depth(dr->tex[u].fmt & 0x9F)) return 0;
    const u32 zf = (dr->tex[u].addr >> 28) & 0xF;
    return zf > 0 && zf < 7;
}

static u32 dr_shadow_mask(const D3D12DrawRecord* dr)
{
    u32 m = 0;
    for (int u = 0; u < RSX_FP_UNITS; u++) if (dr_unit_shadow(dr, u)) m |= 1u << u;
    return m;
}

/* Colour targets bound for a draw: 0 for a depth-only pass (colour target
 * NONE, as Demon's Souls's shadow cascades), else A plus any MRTs. */
static int dr_num_rts(const D3D12DrawRecord* dr)
{
    if (dr->ctgt == 0) return 0;
    int n = 1;
    while (n < 4 && dr->rt_mrt[n - 1]) n++;
    return n;
}

/* Which of a draw's texture units are cube textures, as a bit mask; bits
 * 16-31 mark the units sampled with a depth comparison (dr_shadow_mask). The
 * decompiler takes both from this one word, and it is part of the PSO key. */
static u32 dr_cube_mask(const D3D12DrawRecord* dr)
{
    /* ON by default (RSX_CUBE_TEX=0 to disable). This was off while the cube path
     * cost 2262 PSO misses per 20 frames and 0.38 fps -- both caused by inline
     * fragment-program constants baking into the shader source. With those
     * constants hoisted into b1 the cube path costs 0 PSO misses, and with the
     * per-face stride fixed (each face is a whole mip pyramid, not one mip-0
     * image) all six faces decode as clean environment art. */
    static int en = -1;
    PS3_KNOB(en, ps3_env_int("RSX_CUBE_TEX", 1));
    const u32 sh = dr_shadow_mask(dr) << 16;
    if (!en) return sh;
    u32 m = 0;
    for (int u = 0; u < RSX_FP_UNITS; u++) if (dr->tex[u].set && dr->tex[u].cube) m |= 1u << u;
    return m | sh;
}

/* The guest-FP PSO cache is looked up for every draw, and holds thousands of
 * keys once a level has been played: a scan of the whole array per draw was a
 * measurable part of the render thread's frame at 6k draws. Bucketed by
 * fp_addr. */
#define VP_FP_BUCKETS 4096
static int s_vp_fp_head[VP_FP_BUCKETS];
static u32 vp_fp_bucket(u32 fp_addr) { return ((fp_addr >> 4) * 2654435761u) >> 20; }

/* Append a finished (or failed: pso none) key to the guest-FP PSO cache. */
static gpu_pipeline vp_fp_insert(const VPFPEntry* e)
{
    if (s_d3d.vp_fp_n >= s_d3d.vp_fp_cap) {
        const int cap = s_d3d.vp_fp_cap ? s_d3d.vp_fp_cap * 2 : VP_FP_CACHE_INIT;
        VPFPEntry* grown = (VPFPEntry*)realloc(s_d3d.vp_fp, sizeof(VPFPEntry) * (size_t)cap);
        if (!grown) return e->pso;              /* uncached, still usable */
        s_d3d.vp_fp = grown; s_d3d.vp_fp_cap = cap;
    }
    const int idx = s_d3d.vp_fp_n++;
    s_d3d.vp_fp[idx] = *e;
    VPFPEntry* n = &s_d3d.vp_fp[idx];
    int* head = &s_vp_fp_head[vp_fp_bucket(e->fp_addr)];
    n->next = *head - 1;     /* heads are stored +1 so 0 means empty */
    *head = idx + 1;
    return e->pso;
}

/* The entry with exactly this key, or NULL. Entries are only appended, so a
 * bucket's chain stays valid as the array grows. */
static VPFPEntry* vp_fp_find(const VPFPEntry* k)
{
    for (int i = s_vp_fp_head[vp_fp_bucket(k->fp_addr)] - 1; i >= 0; i = s_d3d.vp_fp[i].next) {
        VPFPEntry* q = &s_d3d.vp_fp[i];
        if (q->fp_addr == k->fp_addr && q->vs_idx == k->vs_idx &&
            q->vs_hash == k->vs_hash && q->gen == k->gen &&
            q->blend == k->blend && q->nrt == k->nrt &&
            q->rtfmt == k->rtfmt && q->exp32 == k->exp32 &&
            q->ucode_hash == k->ucode_hash && q->cmask == k->cmask &&
            q->cull == k->cull && q->depth == k->depth &&
            q->cube_mask == k->cube_mask && q->d2c_mask == k->d2c_mask &&
            q->uvclamp == k->uvclamp && q->hdrv == k->hdrv && q->fxv == k->fxv &&
            q->mv == k->mv && q->vlay == k->vlay)
            return q;
    }
    return NULL;
}

/* PSO_THREADS=<n> (live; default half the processors less one, at most 7;
 * 0 = off): the pipelines a frame's draw pre-pass finds missing are built on
 * n worker threads and the render thread together, at the end of the
 * pre-pass (psj_finish), instead of one after another as each draw asks. A
 * miss costs about 2 ms on a PC whose driver has seen the shaders (7-20 ms
 * when it has not), and on a first start a camera turn brings tens at once:
 * 32 in one Tutorial frame took 55 ms in a row. The frames are the same,
 * since every pipeline exists before the draw loop records anything either
 * way; only the wait is shorter. The decompile stays on the render thread
 * (guest memory); the workers compile the pixel shader through the shader
 * cache (PSO_JOBS_PS below), build the pipeline, load it from the library or
 * store it there, and add it to the manifest (pso_create_cached). Step C3b: a
 * job holds a gpu_pipeline_desc; its vertex shader (the VS cache's, or
 * vp_vs_shader) and the uvclamp GS are never freed while a batch builds, and
 * its pixel shader is its own, freed in psj_finish once the pipeline is made
 * (gpu_pipeline_create is thread-safe).
 *
 * PSO_JOBS_PS (live; default 1; 0 = on the render thread, as before): the
 * job takes the pixel shader's text and compiles it itself, as the
 * background builder's jobs do (rsxc_fp.inc's mvb_worker). On the Retroid
 * (Mali-G77) the shader cache's load and the module took about a quarter
 * of a millisecond a pipeline, on the render thread one after another: 28 ms
 * of the Nexus arrival's frame (103 pipelines). A text that does not
 * compile leaves the entry without a pipeline, as before (its draws are
 * skipped). */
#define PSJ_MAX 256
#define PSJ_THREADS_MAX 15
typedef struct {
    gpu_pipeline_desc pd;
    gpu_shader ps;                      /* the job's own, freed in psj_finish */
    char* hlsl;                         /* PSO_JOBS_PS: ps's text, compiled by the job (pd.ps then), else NULL */
    size_t hlsl_n;
    gm_rec rec;                         /* step P3S: its neutral manifest record (pso_create_cached) */
    int entry;                          /* its VPFPEntry */
    gpu_pipeline pso;
    char what[sizeof t_pso_what];       /* which pipeline, for the waited lines (vp_get_fp_pso's) */
} PsjJob;
static PsjJob s_psj[PSJ_MAX];
static int s_psj_n;                     /* jobs this frame (render thread) */
static int s_psj_defer;                 /* set during the draw pre-pass */
static int s_psj_last = -1;             /* vp_get_fp_pso: the pending entry it returned none for */
static struct { u32 draw; int entry; } s_psj_fix[MAX_DRAWS];   /* draws to fill in */
static int s_psj_fix_n;
static struct {
    SRWLOCK            lk;
    CONDITION_VARIABLE cv;              /* workers: a new batch */
    CONDITION_VARIABLE done;            /* the render thread: the last job is built */
    u32                gen;             /* one per batch */
    LONG               n;               /* jobs; 0 while they are rewritten */
    int                want, started;
} s_psjp = { SRWLOCK_INIT, CONDITION_VARIABLE_INIT, CONDITION_VARIABLE_INIT };   /* gen..want under lk */
static volatile LONG s_psj_next, s_psj_left, s_psj_busy;

static int psj_threads(void)
{
    static int want = -2;
    PS3_KNOB(want, ps3_env_int("PSO_THREADS", -1));
    if (want >= 0) return want < PSJ_THREADS_MAX ? want : PSJ_THREADS_MAX;
    static int dflt = -1;
    if (dflt < 0) {
        SYSTEM_INFO si; GetSystemInfo(&si);
        dflt = (int)si.dwNumberOfProcessors / 2 - 1;
        if (dflt < 1) dflt = 1;
        if (dflt > 7) dflt = 7;
    }
    return dflt;
}

/* Builds jobs from the batch of n until none is left. */
static void psj_take(LONG n)
{
    for (LONG i; (i = InterlockedIncrement(&s_psj_next) - 1) < n; ) {
        PsjJob* j = &s_psj[i];
        memcpy(t_pso_what, j->what, sizeof t_pso_what);
        if (j->hlsl) {   /* (PSO_JOBS_PS: its pixel shader first; none if it fails) */
            j->ps = shader_compile_cached(j->hlsl, j->hlsl_n, "guest_fp", "ps_5_0");
            j->pd.ps = j->ps;
            if (!GPU_VALID(j->ps)) {
                static volatile LONG said;
                if (InterlockedIncrement(&said) <= 16)
                    printf("[FP] PS compile FAIL (%s): %s\n", j->what, sc_msg("?"));
            }
            free(j->hlsl);
            j->hlsl = NULL;
        }
        j->pso = GPU_VALID(j->pd.ps) ? pso_create_cached(&j->pd, &j->rec) : k_rc_no_pipe;
        if (InterlockedDecrement(&s_psj_left) == 0) {
            AcquireSRWLockExclusive(&s_psjp.lk);   /* the render thread waits or has not looked yet */
            ReleaseSRWLockExclusive(&s_psjp.lk);
            WakeAllConditionVariable(&s_psjp.done);
        }
    }
}

/* RSX_BG_LITTLE (diagnostic, default 0): where a phone has big and little cores, 1 keeps the background
 * builders (RSX_MV_BG, RSX_VRAW_BG) on the little ones, 2 the pipeline jobs as well, so that a build does not
 * take a big core from the game's threads. Their draws keep the form they have until the build lands, as now. */
#include "../../../runtime/platform/plat.h"   /* plat_thread_slow_cpus */
static void bg_little(int level)
{
    static int lv = -1;
    PS3_KNOB(lv, ps3_env_int("RSX_BG_LITTLE", 0));
    if (lv < level) return;
    const int n = plat_thread_slow_cpus();
    static volatile LONG said;
    if (n && InterlockedIncrement(&said) <= 2)
        printf("[RSX] RSX_BG_LITTLE=%d: a background %s on the %d slowest CPUs%c", lv,
               level > 1 ? "pipeline job" : "builder", n, 10);
}

static DWORD WINAPI psj_worker(LPVOID arg)
{
    const int me = (int)(intptr_t)arg;
    u32 seen = 0;
    bg_little(2);
    for (;;) {
        AcquireSRWLockExclusive(&s_psjp.lk);
        while (s_psjp.gen == seen)
            SleepConditionVariableSRW(&s_psjp.cv, &s_psjp.lk, INFINITE, 0);
        seen = s_psjp.gen;
        const LONG n = me < s_psjp.want ? s_psjp.n : 0;
        InterlockedIncrement(&s_psj_busy);   /* under lk: see psj_finish */
        ReleaseSRWLockExclusive(&s_psjp.lk);
        if (n) psj_take(n);
        InterlockedDecrement(&s_psj_busy);
    }
}

/* vp_get_fp_pso in the pre-pass, on a miss: the key goes into the cache as
 * pending and the pipeline into this frame's batch, which takes the caller's
 * ps (pd's pixel shader), or with hlsl its text to compile (PSO_JOBS_PS; ps
 * none then), with its record (rec). The entry's index, or -1 (full: build
 * it now). */
static int psj_add(const gpu_pipeline_desc* pd, gpu_shader ps, const char* hlsl, const gm_rec* rec,
                   const VPFPEntry* key)
{
    if (s_psj_n >= PSJ_MAX) return -1;
    char* text = NULL;
    size_t tn = 0;
    if (hlsl) {
        tn = strlen(hlsl);
        if (!(text = (char*)malloc(tn + 1))) return -1;
        memcpy(text, hlsl, tn + 1);
    }
    const int at = s_d3d.vp_fp_n;
    VPFPEntry e = *key;
    e.pso = k_rc_no_pipe; e.pending = 1;
    vp_fp_insert(&e);
    if (s_d3d.vp_fp_n != at + 1) { free(text); return -1; }   /* the cache could not grow */
    PsjJob* j = &s_psj[s_psj_n++];
    j->pd = *pd;
    j->ps = ps;
    j->hlsl = text;
    j->hlsl_n = tn;
    j->rec = *rec;
    memcpy(j->what, t_pso_what, sizeof j->what);
    j->entry = at;
    j->pso = k_rc_no_pipe;
    return at;
}

/* PSO_JOBS_PS (above): whether the pre-pass's batch compiles its pixel
 * shaders. */
static int psj_ps_on(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("PSO_JOBS_PS", 1));
    return on != 0;
}

/* vp_get_fp_pso's pixel shader on the render thread: compiled from hlsl
 * into *pb, timed for the slow-frame line. 0 (said) if it did not
 * compile. */
static int vp_fp_ps(gpu_shader* pb, const char* hlsl, u32 fp_addr)
{
    const double t0 = perf_on() ? perf_now() : 0.0;
    *pb = shader_compile_cached(hlsl, strlen(hlsl), "guest_fp", "ps_5_0");
    if (t0 > 0.0) s_perf_pm_sc += perf_now() - t0;
    if (GPU_VALID(*pb)) return 1;
    static int said = 0;
    if (said < 16 && ++said) printf("[FP] PS compile FAIL (fp=0x%08X): %s\n", fp_addr, sc_msg("?"));
    return 0;
}

/* End of the draw pre-pass: build the batch, then give its pipelines to
 * their cache entries and to the draws that asked for them. */
static void psj_finish(void)
{
    const LONG n = s_psj_n;
    if (!n) { s_psj_fix_n = 0; return; }
    const double t0 = perf_now();
    int use = psj_threads();
    if (use > n - 1) use = n - 1;           /* the render thread builds one too */
    while (s_psjp.started < use) {
        HANDLE h = CreateThread(NULL, 0, psj_worker, (LPVOID)(intptr_t)s_psjp.started, 0, NULL);
        if (!h) break;
        CloseHandle(h);
        s_psjp.started++;
    }
    if (use > s_psjp.started) use = s_psjp.started;
    /* The last batch's workers are done building, but one may still be in
     * its job loop, and one that wakes late must find no jobs: a worker
     * raises busy under lk, as it reads n. */
    AcquireSRWLockExclusive(&s_psjp.lk);
    s_psjp.n = 0;
    ReleaseSRWLockExclusive(&s_psjp.lk);
    while (s_psj_busy) YieldProcessor();
    s_psj_next = 0;
    s_psj_left = n;
    AcquireSRWLockExclusive(&s_psjp.lk);
    s_psjp.want = use; s_psjp.n = n; s_psjp.gen++;
    ReleaseSRWLockExclusive(&s_psjp.lk);
    if (use > 0) WakeAllConditionVariable(&s_psjp.cv);
    psj_take(n);
    AcquireSRWLockExclusive(&s_psjp.lk);
    while (s_psj_left > 0) SleepConditionVariableSRW(&s_psjp.done, &s_psjp.lk, INFINITE, 0);
    ReleaseSRWLockExclusive(&s_psjp.lk);
    int failed = 0;
    for (LONG i = 0; i < n; i++) {
        PsjJob* j = &s_psj[i];
        VPFPEntry* e = &s_d3d.vp_fp[j->entry];
        e->pso = j->pso;
        e->pending = 0;
        if (!j->pso.v) {
            static int said = 0;
            failed++;
            if (said < 16 && ++said) printf("[FP] PSO FAIL (fp=0x%08X)\n", e->fp_addr);
        }
        sc_shader_drop(&j->ps);
    }
    for (int k = 0; k < s_psj_fix_n; k++)
        s_d3d.draws[s_psj_fix[k].draw].pso = s_d3d.vp_fp[s_psj_fix[k].entry].pso;
    const double ms = (perf_now() - t0) * 1000.0;
    if (perf_on()) { s_perf_cpso += ms / 1000.0; s_perf_cpso_n += (int)n; }
    { static int said = 0;
      if (said < 3 && ++said)
          printf("[D3D12] %ld missing pipelines built on %d threads in %.1f ms%s (PSO_THREADS)\n",
                 (long)n, use + 1, ms, failed ? ", some failed" : ""); }
    s_psj_n = 0;
    s_psj_fix_n = 0;
}

/* RSX_MV_BG (default 1, live; 0: as before): a missing motion-vector twin
 * is built on a background thread instead of in the frame's batch. Its draws
 * keep their plain pipeline meanwhile (no velocity of their own, as when a
 * twin cannot be made) and take the twin from the first pre-pass after it is
 * built. Nothing builds twins at the start (the pipeline index and the
 * neutral manifest leave them out), so turning ambient occlusion or motion
 * vectors on, or reaching a new area with them on, brought tens of twins in
 * one frame at 20-47 ms each, and the frame waited for all of them. The
 * builder compiles a twin's shaders too (hlsl, and vtext for a vertex
 * program whose motion-vector form is not made yet): on the render thread
 * they cost 20-200 ms a program in a place not seen before. The twins'
 * vertex shaders are never freed (the VS cache only grows: mvb_collect gives
 * the slot its form), and each job owns its pixel shader, freed on the
 * render thread (mvb_collect).
 * RSX_SHADOW_SOFT's variants (FXV_PCF, dr_pcfv) take the same road, their
 * text compiled there too (hlsl): with the knob turned on, every program that
 * samples a shadow map wants its variant at once (about 200 in Boletaria, up
 * to 185 ms each, the load and the first turns of the camera stalling for
 * seconds). Until one is built its draws keep the original program
 * (vp_get_fp_pso), the edges hard for those frames. */
#define MVB_MAX 512
typedef struct {
    gpu_pipeline_desc pd;
    gpu_shader ps;
    gm_rec rec;
    char* hlsl;                         /* the pixel shader's text to compile first (pd.ps then), else NULL */
    size_t hlsl_n;
    char* vtext;                        /* RSX_MV: the vertex program's motion-vector form to compile first (pd.vs
                                         * then), else NULL */
    size_t vtext_n;
    int vslot;                          /* its VS cache slot (vtext's), else -1 */
    int vraw;                           /* RSX_VRAW_BG: vtext is the slot's raw form (vsr), the whole job (entry -1) */
    gpu_shader vs;                      /* vtext compiled: the slot's from mvb_collect */
    int entry;                          /* its VPFPEntry, pending 2 until taken; -1: a vertex shader only */
    gpu_pipeline pso;
    volatile LONG state;                /* 0 free, 1 queued, 2 building, 3 built */
} MvbJob;
static MvbJob s_mvb[MVB_MAX];
static HANDLE s_mvb_sem;                /* one count per queued job */
static int s_mvb_threads;               /* -1: none could start */
static int s_mvb_pass;                  /* set during the draw pre-pass */

static int mvb_on(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_MV_BG", 1));
    return on;
}

static DWORD WINAPI mvb_worker(LPVOID arg)
{
    (void)arg;
    t_mvb_builder = 1;
    bg_little(1);
    for (;;) {
        WaitForSingleObject(s_mvb_sem, INFINITE);
        for (int i = 0; i < MVB_MAX; i++) {
            MvbJob* j = &s_mvb[i];
            if (j->state != 1 || InterlockedCompareExchange(&j->state, 2, 1) != 1) continue;
            if (j->vtext) {   /* (a twin's vertex program without its motion-vector form yet: that first) */
                j->vs = sc_shader(GPU_SC_VS, j->vtext, j->vtext_n, j->vraw ? "guest_vp2" : "guest_vpmv", NULL, 0);
                free(j->vtext);
                j->vtext = NULL;
                j->pd.vs = j->vs;
                if (!GPU_VALID(j->vs)) {
                    static int said;
                    if (said < 4 && ++said)
                        printf("[VP] %s: slot %d's %s form did not build%s%s%c", j->vraw ? "RSX_VRAW" : "RSX_MV",
                               j->vslot, j->vraw ? "raw" : "motion-vector", t_sc_msg[0] ? ": " : "", t_sc_msg, 10);
                }
            }
            if (j->entry < 0)
                ;   /* (a raw form's vertex shader alone) */
            else if (j->vslot >= 0 && !GPU_VALID(j->vs))
                j->pso = k_rc_no_pipe;   /* (no twin) */
            else if (j->hlsl) {   /* (a soft-edge variant or a twin: its text first; none if it fails) */
                j->ps = shader_compile_cached(j->hlsl, j->hlsl_n, "guest_fp", "ps_5_0");
                j->pd.ps = j->ps;
                j->pso = GPU_VALID(j->ps) ? pso_create_cached(&j->pd, &j->rec) : k_rc_no_pipe;
            } else
                j->pso = pso_create_cached(&j->pd, &j->rec);
            free(j->hlsl);
            j->hlsl = NULL;
            InterlockedExchange(&j->state, 3);
            break;
        }
    }
}

/* vp_get_fp_pso in the pre-pass, on a twin's miss: the key goes into the
 * cache as pending in the background (2) and the pipeline to the builders.
 * 1 if queued (the caller returns none and the draw keeps its plain
 * pipeline), 0 if not (the frame's batch builds it, as before). hlsl: the
 * pixel shader's text, compiled by the builder (copied; pd.ps none and ps
 * none), else NULL. vtext: VS cache slot vslot's motion-vector form, compiled
 * by the builder first (pd.vs none; the job takes it when queued, else it
 * stays the caller's), else NULL. */
static int mvb_can(void) { return s_mvb_pass && s_mvb_threads >= 0 && mvb_on(); }
/* The builders, started at their first job: 1 if there are some. */
static int mvb_start(void)
{
    if (s_mvb_threads < 0) return 0;
    if (!s_mvb_threads) {
        if (!s_mvb_sem && !(s_mvb_sem = CreateSemaphoreW(NULL, 0, MVB_MAX, NULL))) { s_mvb_threads = -1; return 0; }
        const int want = psj_threads() > 1 ? 2 : 1;   /* below normal: the game's threads come first */
        for (int t = 0; t < want; t++) {
            HANDLE h = CreateThread(NULL, 0, mvb_worker, NULL, 0, NULL);
            if (!h) break;
            SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(h);
            s_mvb_threads++;
        }
        if (!s_mvb_threads) { s_mvb_threads = -1; return 0; }
    }
    return 1;
}
static int mvb_add(const gpu_pipeline_desc* pd, gpu_shader ps, const gm_rec* rec, const VPFPEntry* key,
                   const char* hlsl, int vslot, char* vtext)
{
    if (!s_mvb_pass || !mvb_on() || !mvb_start()) return 0;
    int slot = -1;
    for (int i = 0; i < MVB_MAX; i++)
        if (s_mvb[i].state == 0) { slot = i; break; }
    if (slot < 0) return 0;
    char* text = NULL;
    const size_t tn = hlsl ? strlen(hlsl) : 0;
    if (hlsl && !(text = (char*)malloc(tn + 1))) return 0;
    if (text) memcpy(text, hlsl, tn + 1);
    const int at = s_d3d.vp_fp_n;
    VPFPEntry e = *key;
    e.pso = k_rc_no_pipe; e.pending = 2;
    vp_fp_insert(&e);
    if (s_d3d.vp_fp_n != at + 1) { free(text); return 0; }   /* the cache could not grow */
    MvbJob* j = &s_mvb[slot];
    j->pd = *pd;
    j->ps = ps;
    j->rec = *rec;
    j->hlsl = text;
    j->hlsl_n = tn;
    j->vtext = vtext;
    j->vtext_n = vtext ? strlen(vtext) : 0;
    j->vslot = vtext ? vslot : -1;
    j->vraw = 0;
    j->vs = (gpu_shader){0};
    j->entry = at;
    j->pso = k_rc_no_pipe;
    InterlockedIncrement(&s_mvb_live);
    InterlockedExchange(&j->state, 1);
    ReleaseSemaphore(s_mvb_sem, 1, NULL);
    if (key->fxv & FXV_PCF) {
        static int said;
        if (said < 1 && ++said)
            printf("[D3D12] RSX_SHADOW_SOFT: the soft-edge variants build in the background; their draws keep "
                   "the original shadow until then (RSX_MV_BG)%c", 10);
    } else if (key->vlay) {
        static int said;
        if (said < 1 && ++said)
            printf("[D3D12] RSX_VRAW: raw forms build in the background; their draws keep the fetch pipeline "
                   "until then (RSX_VRAW_BG)%c", 10);
    } else {
        static int said;
        if (said < 1 && ++said)
            printf("[D3D12] RSX_MV: twins build in the background; their draws keep the plain pipeline until then (RSX_MV_BG)%c", 10);
    }
    return 1;
}

/* RSX_VRAW_BG: VS cache slot vslot's raw form, its text (copied) compiled
 * by the builders; mvb_collect gives the slot it (vsr), and until then the
 * program's draws keep the fetch form. At draw-record time, on the thread
 * the pre-pass runs on. 1 if queued (vsr_bg is the caller's to set). */
static int mvb_add_vs(int vslot, const char* text)
{
    if (!mvb_on() || !mvb_start()) return 0;
    int slot = -1;
    for (int i = 0; i < MVB_MAX; i++)
        if (s_mvb[i].state == 0) { slot = i; break; }
    if (slot < 0) return 0;
    const size_t tn = strlen(text);
    char* copy = (char*)malloc(tn + 1);
    if (!copy) return 0;
    memcpy(copy, text, tn + 1);
    MvbJob* j = &s_mvb[slot];
    memset(&j->pd, 0, sizeof j->pd);
    memset(&j->rec, 0, sizeof j->rec);
    j->ps = (gpu_shader){0};
    j->hlsl = NULL;
    j->hlsl_n = 0;
    j->vtext = copy;
    j->vtext_n = tn;
    j->vslot = vslot;
    j->vraw = 1;
    j->vs = (gpu_shader){0};
    j->entry = -1;
    j->pso = k_rc_no_pipe;
    InterlockedIncrement(&s_mvb_live);
    InterlockedExchange(&j->state, 1);
    ReleaseSemaphore(s_mvb_sem, 1, NULL);
    { static int said;
      if (said < 1 && ++said)
          printf("[VP] RSX_VRAW: raw vertex shaders compile in the background; their draws keep the fetch form "
                 "until then (RSX_VRAW_BG)%c", 10); }
    return 1;
}

/* Before the draw pre-pass, on the render thread: the built twins into their
 * cache entries (a failed one stays none, and its draws plain), and the raw
 * forms' vertex shaders into their slots (a failed one none: the fetch form). */
static void mvb_collect(void)
{
    if (!s_mvb_live) return;
    int took = 0, vtook = 0;
    for (int i = 0; i < MVB_MAX; i++) {
        MvbJob* j = &s_mvb[i];
        if (j->state != 3) continue;
        if (j->entry >= 0) {
            VPFPEntry* e = &s_d3d.vp_fp[j->entry];
            e->pso = j->pso;
            e->pending = 0;
            if (!j->pso.v) {
                static int said;
                if (said < 16 && ++said)
                    printf("[FP] PSO FAIL (fp=0x%08X, %s)%c", e->fp_addr,
                           (e->fxv & FXV_PCF) ? "soft-edge variant; drawn with the original"
                           : e->vlay ? "raw form; drawn with the fetch pipeline" : "motion-vector twin", 10);
            }
            took++;
        } else
            vtook++;
        if (j->vslot >= 0) {   /* (the slot's form from now: none if it failed, as mv_vs) */
            VPVSEntry* const ve = &s_d3d.vp_vs[j->vslot];
            if (j->vraw) {
                ve->vsr = j->vs;
                ve->vsr_bg = 0;
            } else {
                ve->vsm = j->vs;
                ve->vsm_bg = 0;
                free(ve->vsm_code);
                ve->vsm_code = NULL;
            }
            j->vs = (gpu_shader){0};
            j->vslot = -1;
        }
        sc_shader_drop(&j->ps);
        InterlockedExchange(&j->state, 0);
        InterlockedDecrement(&s_mvb_live);
    }
    { static int said;
      if (took && said < 3 && ++said) printf("[D3D12] %d pipelines built in the background (RSX_MV_BG)%c", took, 10); }
    { static int said;
      if (vtook && said < 3 && ++said)
          printf("[VP] %d raw vertex shaders compiled in the background (RSX_VRAW_BG)%c", vtook, 10); }
}

/* The fragment programs' texts are rsxc_shader.c's (step C3a): the b1
 * binding, the variants list (fp_variants.txt), the program memo, the
 * sprite-edge clamp's pixel half and the HDR variants. These keep the names
 * the draw path calls them by. The debug rewrites (FP_ONE, FP_SHOW,
 * FP_IDCOLOR, FP_TEX, FP_KILL) edit the colour-0 output: fp_out_anchor finds
 * it (with want_stmt, the whole statement) and sets *end to its ';';
 * fp_set_out replaces it (1 if it did). */
static char* fp_out_anchor(char* hlsl, char** end, int want_stmt) { return rsxc_fp_out_anchor(hlsl, end, want_stmt); }
static int fp_set_out(char* hlsl, size_t cap, const char* expr) { return rsxc_fp_set_out(hlsl, cap, expr); }

/* Knobs baked into a pipeline when it is built. The cache keys don't hold
 * them, so after the console changes one of them every pipeline is rebuilt
 * (vp_gen); other setenvs leave the cache alone. */
static void vp_pso_knobs_check(void)
{
    static unsigned seen_gen = 0, sig = 0;
    if (seen_gen == ps3_env_gen) return;
    seen_gen = ps3_env_gen;
    static const char* const names[] = {
        "CULL_OFF", "CULL_FLIP", "DEPTH_OFF", "CMASK_FORCE", "FP_CONSTBUF", "FP_FORCE",
        "FP_IDCOLOR", "FP_KILL", "FP_OFF", "FP_ONE", "FP_PICK", "FP_SHOW", "FP_SUB",
        "FP_TEX", "FP_TEX_FP", "FP_TEX_UV", NULL };
    unsigned h = 2166136261u;
    for (int i = 0; names[i]; i++) {
        const char* v = getenv(names[i]);
        for (const char* c = v ? v : ""; *c; c++) h = (h ^ (unsigned char)*c) * 16777619u;
        h = (h ^ 0xFFu) * 16777619u;
    }
    if (sig && h != sig) {
        s_d3d.vp_gen++;
        fprintf(stderr, "[D3D12] pipeline knobs changed: rebuilding pipelines%c", 10);
    }
    sig = h;
}

/* The HLSL the draw path compiles for a fragment program, its variant noted
 * in fp_variants.txt with note = 1 when the backend has cache files
 * (rsxc_fp_build_hlsl; rsxc_fp_baked() says whether its constants are in
 * its text). */
static int fp_build_hlsl(const u8* ucode, int exp32, u32 cube_mask, u32 d2c_mask,
                         char* hlsl, size_t cap, u32 fp_addr, int note)
{
    return rsxc_fp_build_hlsl(ucode, exp32, cube_mask, d2c_mask, hlsl, cap, fp_addr, note && rc_be_cache_files);
}

/* rsx_fp_code_hash of the program at guest offset `off` and its size, and
 * the texture units it samples, memoised (rsxc_fp_hash_at, rsxc_fp_units_at):
 * the PSO lookup and the SRV binding need them for every draw. */
static u32 fp_hash_at(u32 off, u32* size_out) { return rsxc_fp_hash_at(off, size_out); }
static u32 fp_units_at(u32 off) { return rsxc_fp_units_at(off); }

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
 * fwidth over a host pixel times the scale. A quad split into two triangles
 * gives both the quad's bounds, so its diagonal is not clamped. Interiors are
 * untouched. RSX_SCALE_UVCLAMP=0 turns it off. Below 100% the draw also
 * reads its mipmapped textures at their 1x level of detail (dr_lod_pct).
 *
 * At 100% the clamp is off, unless RSX_UVCLAMP_1X=1 (live; a title sets it
 * while it draws 2D art at another size than its own, such as a resized HUD,
 * whose edges get the same lines at any scale). Every draw on any target is
 * then a candidate, as all targets are 1:1. The margin is still half a guest
 * pixel: for art drawn at half size that is one texel, which keeps the
 * filter inside the sprite, and for art drawn 1:1 it is the edge texel's
 * centre, where 1:1 already samples. Art drawn larger than 1:1 keeps half a
 * texel instead (rsx_texscale[unit].zw, uvclamp_margin).
 *
 * The scale reaches the shader as a constant (rsx_alphatest.w, vp_record_cb),
 * not in its text: one shader and one pipeline serve every scale, so a
 * precompile at any scale (rsx_shader_precompile, RSX_PRECOMPILE_2D) builds the
 * shader a scaled draw looks up, and a change of scale compiles nothing. */
static u32 dr_uvclamp(const D3D12DrawRecord* dr)
{
    static int en = -1, at1x = -1;
    PS3_KNOB(en, ps3_env_int("RSX_SCALE_UVCLAMP", 1));
    PS3_KNOB(at1x, ps3_env_int("RSX_UVCLAMP_1X", 0));
    const u32 pct = rsx_scale_pct();
    if (!en || (pct == 100 && !at1x) || (dr->depth & 1u)) return 0;
    if (dr->rt_off && pct != 100) {   /* an offscreen target: scaled unless it is small (rt_host_dim) */
        const u32 w = dr->rt_w ? dr->rt_w : s_d3d.width, h = dr->rt_h ? dr->rt_h : s_d3d.height;
        if (rt_host_dim(w, h, w) == w && rt_host_dim(w, h, h) == h) return 0;
    }
    return pct;
}

/* The geometry half: rsxc_uvclamp_gs_hlsl's source, compiled once (gs_5_0,
 * not through the disk cache) into a shader that is never freed. The pixel
 * half is fp_inject_uvclamp's (rsxc_fp_inject_uvclamp): the bounds as inputs
 * after TEXCOORD9 and the clamp at the top of main; 0 leaves the text as it
 * was. */
static gpu_shader uvclamp_gs(void)
{
    static gpu_shader gs;
    static int tried = 0;
    if (tried) return gs;
    tried = 1;
    size_t n = 0;
    const char* src = rsxc_uvclamp_gs_hlsl(&n);
    gs = sc_shader(GPU_SC_GS, src, n, "uvclamp_gs", NULL, GPU_SC_NO_CACHE);
    if (!GPU_VALID(gs) && t_sc_msg[0]) fprintf(stderr, "[D3D12] RSX_SCALE_UVCLAMP: %s%c", t_sc_msg, 10);
    return gs;
}
static int fp_inject_uvclamp(char* hlsl, size_t cap) { return rsxc_fp_inject_uvclamp(hlsl, cap); }

/* Step V5: the geometry half in the vertex shader, for a device without
 * geometry shaders (s_uvc_vs: RSX_CLAMP_FORM=vs). The vertex shader is VS
 * cache slot i's program in kind 4 (rsxc_vs_inject_uvclamp), made from the
 * copy of its bytes at its first clamp draw (the frame's pre-pass) and never
 * freed; none if it does not build, and the draw then has no clamp, as when
 * fp_inject_uvclamp fails. */
static gpu_shader uvc_vs4(int i)
{
    if (i < 0 || i >= s_d3d.vp_vs_n) return (gpu_shader){0};
    VPVSEntry* e = &s_d3d.vp_vs[i];
    if (GPU_VALID(e->vs4) || !e->vs4_code) return e->vs4;
    static char hlsl[262144];
    rsxc_vs_program vp;
    memset(&vp, 0, sizeof vp);
    vp.code = e->vs4_code; vp.vlen = e->vs4_len; vp.vstart = e->start * 16u; vp.hash = e->hash;
    if (rsxc_vs_text(&vp, e->fetch, hlsl, sizeof hlsl, NULL) > 0 &&
        rsxc_vs_inject_uvclamp(hlsl, sizeof hlsl, e->fetch))
        e->vs4 = sc_shader(GPU_SC_VS, hlsl, strlen(hlsl), "guest_vp4", NULL, 0);
    if (GPU_VALID(e->vs4)) e->vs4_key = rsxc_shader_key(0, hlsl);   /* (step P3S: the neutral manifest's) */
    if (!GPU_VALID(e->vs4)) {
        static int said;
        if (said < 4 && ++said)
            printf("[VP] RSX_CLAMP_FORM=vs: slot %d's clamp form did not build%s%s\n", i,
                   t_sc_msg[0] ? ": " : "", t_sc_msg);
    }
    free(e->vs4_code);
    e->vs4_code = NULL;
    return e->vs4;
}

/* RSX_MV: VS cache slot i's program in its motion-vector form
 * (rsxc_vs_inject_mv: b0 is the draw's bank and the next, its match's
 * constants), made from the copy of its bytes at its first twin draw and
 * never freed; none if it does not build, and the draw then has no twin.
 * mv_vs_make: its text into s_mv_vs_hlsl (the render thread's). */
static char s_mv_vs_hlsl[262144];
static int mv_vs_make(const VPVSEntry* e)
{
    rsxc_vs_program vp;
    memset(&vp, 0, sizeof vp);
    vp.code = e->vsm_code; vp.vlen = e->vsm_len; vp.vstart = e->start * 16u; vp.hash = e->hash;
    return rsxc_vs_text(&vp, e->fetch, s_mv_vs_hlsl, sizeof s_mv_vs_hlsl, NULL) > 0 &&
           rsxc_vs_inject_mv(s_mv_vs_hlsl, sizeof s_mv_vs_hlsl, VP_CB_STRIDE / 16u);
}
static gpu_shader mv_vs(int i)
{
    if (i < 0 || i >= s_d3d.vp_vs_n) return (gpu_shader){0};
    VPVSEntry* e = &s_d3d.vp_vs[i];
    if (GPU_VALID(e->vsm) || !e->vsm_code) return e->vsm;
    if (mv_vs_make(e))
        e->vsm = sc_shader(GPU_SC_VS, s_mv_vs_hlsl, strlen(s_mv_vs_hlsl), "guest_vpmv", NULL, 0);
    if (!GPU_VALID(e->vsm)) {
        static int said;
        if (said < 4 && ++said)
            printf("[VP] RSX_MV: slot %d's motion-vector form did not build%s%s%c", i,
                   t_sc_msg[0] ? ": " : "", t_sc_msg, 10);
    }
    free(e->vsm_code);
    e->vsm_code = NULL;
    return e->vsm;
}
/* RSX_MV_BG: slot i's motion-vector form's text for the builder (mvb_add),
 * malloc'd; NULL when it is made already, being made, or its text cannot be
 * made (mv_vs then says so). */
static char* mv_vs_text(int i)
{
    if (i < 0 || i >= s_d3d.vp_vs_n) return NULL;
    const VPVSEntry* e = &s_d3d.vp_vs[i];
    if (GPU_VALID(e->vsm) || !e->vsm_code || e->vsm_bg || !mv_vs_make(e)) return NULL;
    const size_t n = strlen(s_mv_vs_hlsl);
    char* const t = (char*)malloc(n + 1);
    if (t) memcpy(t, s_mv_vs_hlsl, n + 1);
    return t;
}

/* Step V5: a kind-4 draw's corners (the table rsxc_vs_inject_uvclamp reads),
 * after the frame's own data in the ring its vertex shader reads at t20:
 * vp_vb for a draw of converted vertices, vf_buf for a fetch draw (there
 * after the draw's attribute records' offset). Three vertex numbers a
 * triangle, in the order the input assembler gives the geometry shader: a
 * list's own, and a strip's (fetch 2) triangle i of a run between cuts as
 * (i, i+1, i+2), or (i, i+2, i+1) for odd i. The indices are read back from
 * vp_ib, which is write-combined and slow to read, but only for these draws,
 * a 2D pass's. A draw of converted vertices with no indices needs no table
 * (b2's top bit). Sets uvc_tab (b2) and uvc_n (vertices to draw); 0 when
 * the chunk of the draw has no room left after the frame's data in it. */
static int uvc_table(D3D12DrawRecord* dr)
{
    /* (In the chunk of vp_vb that holds the draw's vertices: t20 is that
     * chunk's half, rc_arena.) 256: VP_VERT_STRIDE (rsxc_vertex.inc). */
    const u32 base = (u32)(rc_arena_local(&s_vb, dr->vb_byte_offset) / 256u);
    if (!dr->fetch && !dr->index_count) {
        if (base >= 0x80000000u) return 0;
        dr->uvc_tab = 0x80000000u | base;
        dr->uvc_n = dr->vertex_count - dr->vertex_count % 3u;
        return 1;
    }
    if (!s_d3d.vp_ib_mapped) return 0;
    const u32* ib = (const u32*)s_d3d.vp_ib_mapped + (u64)s_d3d.vp_parity * s_vp_icap + dr->ib_first;
    const u32 ni = dr->index_count;
    const u32 head = dr->fetch ? 16u : 0u;   /* the fetch draw's vf_desc, padded */
    const u64 most = dr->fetch == 2 ? (ni > 2 ? 3ull * (ni - 2) : 0) : ni - ni % 3u;   /* corners */
    u8* dst;
    u32 at;
    u32 lo = 0;   /* the start of the fetch draw's chunk (virtual) */
    u32 vf_k = RC_ARENA_MAX;   /* an earlier chunk of vf_buf the table goes in */
    if (dr->fetch) {
        /* In the chunk that holds the draw's records (t20 is that chunk's
         * half), after the frame's data there: the chunk the frame writes
         * in (s_vf_off; s_vf_wp is its half), or an earlier one's end. */
        lo = dr->fdesc >> s_vf_shift << s_vf_shift;
        if (!s_vf_cap) return 0;
        if (lo == s_vf_lo) {
            if ((u64)s_vf_off + head + most * 4 > s_vf_end) return 0;
            at = s_vf_off - lo;
            dst = s_vf_wp + at;
        } else {
            vf_k = lo >> s_vf_shift;
            if (vf_k >= s_vf.n || s_vf.used[vf_k] + head + most * 4 > s_vf_cap) return 0;
            at = (u32)s_vf.used[vf_k];
            dst = rc_arena_ptr(&s_vf, lo) + at;
        }
    } else {
        /* After the frame's vertices in the chunk that holds the draw's (the
         * table and the vertices it numbers share t20): that chunk's end this
         * frame (rc_arena used); none when it has no room left. */
        const u64 units = (most * 4 + 255u) / 256u;
        s_vp_want += units;
        const u32 k = rc_arena_chunk(&s_vb, dr->vb_byte_offset);
        if (k >= RC_ARENA_MAX || k >= s_vb.n || s_vb.used[k] + units * 256u > s_vb.half) return 0;
        const u64 from = (u64)k * s_vb.half + s_vb.used[k];
        if (rc_arena_fit(&s_vb, from, units * 256u) != from) return 0;
        at = (u32)(from - (u64)k * s_vb.half);
        dst = rc_arena_ptr(&s_vb, from);
        /* (the chunks' place, if in this one: past the table too) */
        const u64 past = from + units * 256u;
        if (s_d3d.vp_vb_offset < s_vb_big) {
            if (rc_arena_chunk(&s_vb, s_d3d.vp_vb_offset) == k && s_d3d.vp_vb_offset < past)
                s_d3d.vp_vb_offset = (u32)past;
        } else if (rc_arena_chunk(&s_vb, s_vb_cursor) == k && s_vb_cursor < past)
            s_vb_cursor = past;
    }
    u32* o = (u32*)(dst + head);
    u32 n = 0;
    if (dr->fetch == 2) {
        u32 m = 0, p0 = 0, p1 = 0;
        for (u32 k = 0; k < ni; k++) {
            const u32 ix = ib[k];
            if (ix == 0xFFFFFFFFu) { m = 0; continue; }   /* a cut (vf_strip_native) */
            if (m >= 2) {
                const u32 odd = (m - 2) & 1u;
                o[n] = p0; o[n + 1] = odd ? ix : p1; o[n + 2] = odd ? p1 : ix;
                n += 3;
            }
            p0 = p1; p1 = ix; m++;
        }
    } else {
        const u32 add = dr->fetch ? 0 : base;   /* converted vertices: numbered from the draw's first */
        n = (u32)most;
        for (u32 k = 0; k < n; k++) o[k] = ib[k] + add;
    }
    if (dr->fetch) {
        const u32 h[4] = { dr->fdesc - lo, 0, 0, 0 };   /* (in the chunk, as the draw's push) */
        memcpy(dst, h, sizeof h);
        if (vf_k < RC_ARENA_MAX) s_vf.used[vf_k] = at + head + n * 4;
        else s_vf_off += head + n * 4;
    }
    dr->uvc_tab = at;
    dr->uvc_n = n;
    return 1;
}

/* RSX_HDR_SCENE_FP (see HDR output): the clamp limit for this program, 0 if it
 * is not named; with fp 0, how many are named. */
#define HDR_SCENE_MAX 8
static int off_rt_find(u32 off);
static float hdr_scene_limit(u32 fp)
{
    static u32 s_fp[HDR_SCENE_MAX];
    static float s_lim[HDR_SCENE_MAX];
    static int n;
    static unsigned gen;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        n = 0;
        const char* e = getenv("RSX_HDR_SCENE_FP");
        while (e && *e && n < HDR_SCENE_MAX) {
            char* end = NULL;
            const unsigned long v = strtoul(e, &end, 16);
            if (end == e) break;
            float l = 0.0f;
            if (*end == ':') l = strtof(end + 1, &end);
            if (v) { s_fp[n] = (u32)v; s_lim[n] = l > 0.0f ? l : 65504.0f; n++; }
            e = end;
            while (*e == ',' || *e == ' ') e++;
        }
    }
    if (!fp) return (float)n;
    for (int i = 0; i < n; i++) if (s_fp[i] == fp) return s_lim[i];
    return 0.0f;
}

/* The HDR variant of a draw (PSO key): a named scene program drawing into T
 * (its clamp limit's float bits), or a draw into an unpromoted target that
 * samples a promoted one (HDRV_SAT and the units). */
#define HDRV_SAT 0x80000000u
static u32 dr_hdrv(const D3D12DrawRecord* dr)
{
    if (!s_hdr.stage_b || !s_hdr.t_off) return 0;
    int promoted = dr->rt_off && dr->rt_off == s_hdr.t_off;
    for (int i = 0; i < 4; i++) promoted |= dr->rt_off && dr->rt_off == s_hdr.x_off[i];
    if (!promoted) {
        u32 mask = 0;
        for (int u = 0; u < RSX_FP_UNITS; u++) {
            const int k = dr->tex_rt[u];
            if (k >= 0 && GPU_VALID(s_d3d.off_rt[k].tex) && s_d3d.off_rt[k].dxgi != s_d3d.off_rt[k].gdxgi)
                mask |= 1u << u;
        }
        return mask ? HDRV_SAT | mask : 0;
    }
    if (dr->rt_off != s_hdr.t_off) return 0;
    const float l = hdr_scene_limit(dr->fp_addr);
    if (l <= 0.0f) return 0;
    u32 b;
    memcpy(&b, &l, 4);
    return b;
}

/* A fragment program's text in HDR variant hdrv (dr_hdrv), as vp_get_fp_pso
 * makes it (rsxc_shader_hdr); also the route's shader_hdr. Returns how many
 * clamps or samples it changed. */
static int rc_shader_hdr(char* hlsl, u32 cap, u32 hdrv) { return rsxc_shader_hdr(hlsl, cap, hdrv); }

/* RSX_FX_BOX_FP=<hex fp>[,...], RSX_FX_LINE_FP=<hex fp>[,...] and
 * RSX_FX_SPREAD_FP=<hex fp>[,...] (live; the port names 0xB41801, 0xB40D01 and
 * 0xB41881,0xB41C81): the programs that get each effects-quality variant while
 * RSX_FX is on. 1 if fp is in list w (FX_BOX, FX_LINE, FX_SPREAD). */
#define FX_FP_MAX 8
enum { FX_BOX, FX_LINE, FX_SPREAD, FX_LISTS };
static int fx_fp_named(int w, u32 fp)
{
    static const char* const k_name[FX_LISTS] = { "RSX_FX_BOX_FP", "RSX_FX_LINE_FP", "RSX_FX_SPREAD_FP" };
    static u32 s_fp[FX_LISTS][FX_FP_MAX];
    static int n[FX_LISTS];
    static unsigned gen[FX_LISTS];
    if (gen[w] != ps3_env_gen) {
        gen[w] = ps3_env_gen;
        n[w] = 0;
        const char* e = getenv(k_name[w]);
        while (e && *e && n[w] < FX_FP_MAX) {
            char* end = NULL;
            const unsigned long v = strtoul(e, &end, 16);
            if (end == e) break;
            if (v) s_fp[w][n[w]++] = (u32)v;
            e = end;
            while (*e == ',' || *e == ' ') e++;
        }
    }
    for (int i = 0; i < n[w]; i++) if (s_fp[w][i] == fp) return 1;
    return 0;
}

/* The effects-quality variant of a draw (PSO key; RSX_FX): 0 with RSX_FX off,
 * for a program not named, or when the target it samples (unit 0) is not
 * scaled above 100% (then the game's taps already meet).
 * LINE (a line blur with few taps): FXV_LINE.
 * SPREAD (the depth-of-field blur passes, taps 2 game texels apart): a named
 * program whose unit-0 source is scaled above 100%: FXV_BOX and FXV_ALL (every
 * tap) with the source's scale in percent (at most 800); otherwise 0.
 * BOX (the one-tap shrink): a named program that shrinks the target it samples
 * (unit 0) 2:1 or more at its guest size. How many host texels its tap spans
 * is the source's scale over the destination's, s_eff (the destination: the
 * scale rt_host_dim gives a target of the draw's guest viewport size):
 * FXV_BOX and s_eff in percent (at most 800) when it is above 100, else 0, as
 * the tap then reads one texel's worth of the destination's. */
/* RSX_SHADOW_SOFT=1 (live, default 0; a port's "Shadow edges: Soft" row):
 * soft shadow edges. A draw that samples a shadow map (dr_shadow_mask) gets
 * the program's FXV_PCF variant (fx_pcf in rsxc_shader.c): each compare tap
 * a rotated 9-tap filter whose step is RSX_SHADOW_SOFT_RADIUS (default 10)
 * tenths of a guest texel, so the same piece of the world at every shadow
 * resolution (RSX_SHADOW_SCALE, or the render scale the map follows without
 * it); the taps stay in their cell of an atlas RSX_SHADOW_SOFT_CELLS (default
 * 1, the whole map; the port names Demon's Souls's 2x2 of cascades) a side.
 * The scale is the first shadow unit's surface's (tex_z, from the pre-pass);
 * a draw with no depth surface bound on a shadow unit gets no variant.
 * 0 with the knob off, so no variant and no text change. Integrated GPUs keep
 * their atlas cap (RSX_SHADOW_MAX, zeta_shadow_pct), which bounds the step. */
static u32 zeta_scale_pct(int slot);   /* rsxc_targets.inc */
static u32 dr_pcfv(const D3D12DrawRecord* dr)
{
    static int on = 0, cells = 1, rad = 10;
    PS3_KNOB(on, ps3_env_int("RSX_SHADOW_SOFT", 0) != 0);
    if (!on || !dr->fp_addr) return 0;
    const u32 m = dr_shadow_mask(dr);
    if (!m) return 0;
    PS3_KNOB(cells, ps3_env_int("RSX_SHADOW_SOFT_CELLS", 1));
    PS3_KNOB(rad, ps3_env_int("RSX_SHADOW_SOFT_RADIUS", 10));
    u32 pct = 0;   /* (tex_z: only the units the program samples, so stale state on another unit is no shadow) */
    for (int u = 0; u < RSX_FP_UNITS; u++)
        if (((m >> u) & 1u) && dr->tex_z[u] >= 0) { pct = zeta_scale_pct(dr->tex_z[u]); break; }
    if (!pct) return 0;
    if (pct < 25) pct = 25;
    if (pct > 800) pct = 800;
    return FXV_PCF_MAKE(pct, cells < 1 ? 1 : cells > 15 ? 15 : cells, rad < 1 ? 1 : rad > 255 ? 255 : rad);
}

static u32 dr_fxv(const D3D12DrawRecord* dr)
{
    { const u32 pv = dr_pcfv(dr); if (pv) return pv; }   /* (no shadow-sampling program is a post-chain one) */
    if (!rsx_fx_on() || !dr->fp_addr) return 0;
    const int line = fx_fp_named(FX_LINE, dr->fp_addr);
    const int spread = !line && fx_fp_named(FX_SPREAD, dr->fp_addr);
    if (!line && !spread && !fx_fp_named(FX_BOX, dr->fp_addr)) return 0;
    const int k = dr->tex_rt[0];
    if (k < 0 || k >= MAX_OFF_RTS || !GPU_VALID(s_d3d.off_rt[k].tex)) return 0;
    const OffRT* r = &s_d3d.off_rt[k];
    if (!r->w || !r->h || (!line && (!dr->vp_w || !dr->vp_h))) return 0;
    const u32 pct = (u32)(((u64)off_rt_own_hw(r) * 100 + r->w / 2) / r->w);
    if (pct <= 100) return 0;
    if (line) return FXV_LINE;
    if (spread) return FXV_BOX | FXV_ALL | (pct > 800 ? 800u : pct);
    if ((u64)dr->vp_w * 2 > r->w || (u64)dr->vp_h * 2 > r->h) return 0;
    const u32 dst = rt_host_dim(dr->vp_w, dr->vp_h, 100);
    const u32 eff = dst ? (u32)(((u64)pct * 100 + dst / 2) / dst) : 0;
    if (eff <= 100) return 0;
    return FXV_BOX | (eff > 800 ? 800u : eff);
}

/* A fragment program's text in effects-quality variant fxv (dr_fxv), as
 * vp_get_fp_pso makes it (rsxc_shader_fx). Returns how many samples it
 * changed. */
static int rc_shader_fx(char* hlsl, u32 cap, u32 fxv) { return rsxc_shader_fx(hlsl, cap, fxv); }

/* At a batch's start, before any target is made: the targets promoted in this
 * batch, as the last batch found them. */
static void hdr_batch_start(void)
{
    s_hdr.frame_t = -1;
    if (!s_hdr.active || hdr_scene_limit(0) <= 0.0f) {
        if (s_hdr.stage_b) printf("[D3D12] HDR: the game's highlights off\n");
        s_hdr.stage_b = 0;
        s_hdr.t_off = s_hdr.next_t = 0;
        memset(s_hdr.x_off, 0, sizeof s_hdr.x_off);
        memset(s_hdr.next_x, 0, sizeof s_hdr.next_x);
        return;
    }
    if (!s_hdr.stage_b) printf("[D3D12] HDR: the game's highlights on\n");
    s_hdr.stage_b = 1;
    if (s_hdr.t_off != s_hdr.next_t || memcmp(s_hdr.x_off, s_hdr.next_x, sizeof s_hdr.x_off)) {
        s_hdr.t_off = s_hdr.next_t;
        memcpy(s_hdr.x_off, s_hdr.next_x, sizeof s_hdr.x_off);
        printf("[D3D12] HDR: FP16 scene target 0x%X, copies 0x%X 0x%X 0x%X 0x%X\n", s_hdr.t_off,
               s_hdr.x_off[0], s_hdr.x_off[1], s_hdr.x_off[2], s_hdr.x_off[3]);
    }
}

/* After the pre-pass (draw records, tex_rt), before the replay: T and the
 * targets T is copied into after a named scene program, for the next batch,
 * and T's slot for this batch's blit. The display copy as aa_pick finds it:
 * the last draw into a display buffer that writes colour and samples a
 * target; T is the largest target it samples, at the display's size. */
static void hdr_mark_scan(const D3D12DrawRecord* draws, u32 ndraws)
{
    if (!s_hdr.stage_b) return;
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    int t = -1;
    u32 dc = 0;
    for (u32 d = n; d-- > 0; ) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->rt_off || !(dr->cmask & 7u)) continue;
        u64 best = 0;
        for (int u = 0; u < RSX_FP_UNITS; u++) {
            const int k = dr->tex_rt[u];
            if (k < 0) continue;
            const u64 a = (u64)s_d3d.off_rt[k].w * s_d3d.off_rt[k].h;
            if (a > best) { best = a; t = k; }
        }
        if (t >= 0) { dc = d; break; }
    }
    if (t < 0) return;   /* not a frame that shows the scene: the marks stay */
    const OffRT* T = &s_d3d.off_rt[t];
    if (T->w != s_d3d.width || T->h != s_d3d.height || T->gdxgi != GPU_FORMAT_R8G8B8A8_UNORM) return;
    if (T->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT) s_hdr.frame_t = t;
    u32 x[4] = {0, 0, 0, 0};
    int nx = 0, after = 0;
    for (u32 d = 0; d < dc; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear) continue;
        if (!after) {
            if (dr->rt_off == T->off && hdr_scene_limit(dr->fp_addr) > 0.0f) after = 1;
            continue;
        }
        if (!dr->rt_off || dr->rt_off == T->off) continue;
        for (int u = 0; u < RSX_FP_UNITS; u++) {
            if (dr->tex_rt[u] != t) continue;
            const int k = off_rt_find(dr->rt_off);
            int seen = 0;
            for (int i = 0; i < nx; i++) seen |= x[i] == dr->rt_off;
            if (k >= 0 && !seen && nx < 4 && s_d3d.off_rt[k].w == T->w && s_d3d.off_rt[k].h == T->h &&
                s_d3d.off_rt[k].gdxgi == GPU_FORMAT_R8G8B8A8_UNORM)
                x[nx++] = dr->rt_off;
            break;
        }
    }
    if (!after) return;   /* no named program in this frame: the marks stay */
    s_hdr.next_t = T->off;
    memcpy(s_hdr.next_x, x, sizeof x);
}

