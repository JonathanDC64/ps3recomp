/* Driver pipelines on disk. The .dxbc cache above saves FXC, but every new
 * PSO still has the driver compile DXBC to GPU code: 0.1 ms when the driver's
 * own cache has it, 7-20 ms when it does not, and a new area asks for a dozen
 * in one frame (PERF=1 "pipelines created"). The driver's cache belongs to the
 * executable, so a rebuilt exe starts cold. Ours, in the shader cache dir:
 *
 *   gpu/d3d12/pipelines.lib  the GPU layer's pipeline library
 *                    (gpu_pipeline_cache_load/save; on D3D12 a D3D12
 *                    pipeline library), in the instance's folder
 *                    (rc_be_lib_dir): the compiled pipelines, named by
 *                    the GPU layer's hash of the whole description (call map
 *                    G9), so it is not the d3d12 route's pso_library.bin,
 *                    which this route never reads or writes. Only good for the
 *                    driver and GPU that wrote it; another one fails to load.
 *   gpu/d3d12/pipelines.n    how many manifest records the saved library holds.
 *   gpu/d3d12/index.built    the pipeline index's build mark (rsxc_pipeline.inc).
 *   pso_manifest.bin every pipeline ever created, as a description that can
 *                    be rebuilt without the guest (fixed-size records): the
 *                    d3d12 route's file, with the same records (the
 *                    instance file's: rc_be_pso_record, the D3D12
 *                    description the backend makes of a pipeline, today's).
 *   pso_blobs/       the shader bytecode those records name, by content hash.
 *   gpu/manifest.bin the neutral manifest (step P3S, below): the guest-FP
 *                    pipelines as the pipeline index's rows, on every
 *                    backend; gpu/<dir>/<library file>.n counts the records
 *                    the library holds.
 *
 * At startup, worker threads build every manifest record the library does not
 * hold yet (all of them after a driver update), before the title asks for
 * them; a draw then only loads its pipeline from the library. A pipeline no
 * session has met yet is still compiled on first use, once.
 * PS3_PSO_LIBRARY=0 turns all of it off; PS3_PSO_PREBUILD=0 keeps the library
 * but skips the startup build. */
static int           s_pso_lib_on;          /* the GPU layer has its library (pso_lib_open) */
static volatile LONG s_pso_lib_new;         /* pipelines stored since the last save */
static volatile LONG s_pso_lib_saving;
static volatile LONG s_pso_man_pending;     /* manifest records queued or being written */
static volatile LONG s_mvb_live;            /* RSX_MV_BG: twins queued or built, not yet taken (rsxc_fp.inc) */
static u32           s_pso_lib_quiet;       /* presents since the last store */
static volatile LONG s_pso_lib_hits, s_pso_lib_live;   /* draws: loaded / compiled */
static SRWLOCK       s_pso_man_lock = SRWLOCK_INIT;   /* the manifest's names and file (pso_manifest_write) */

#define PSO_REC_MAGIC 0x314F5350u           /* "PSO1" */
typedef struct {
    u32 magic, size;
    u64 name, vs_hash, ps_hash;
    u32 vs_len, ps_len, nel, pad;
    rc_be_pso_desc d;   /* the backend's description of it (the instance file's) */
} pso_rec;
static pso_rec*      s_pso_man;             /* records read at startup */
static u32           s_pso_man_n;           /* records in the file (read + appended) */
static u32           s_pso_man_read;
static u64*          s_pso_names;           /* open-addressed set of record names */
static u32           s_pso_names_cap, s_pso_names_n;
static u32           s_pso_lib_have;        /* records the loaded library holds */
static volatile LONG s_pso_pre_next, s_pso_pre_live, s_pso_pre_built, s_pso_pre_had, s_pso_pre_abort;
static int           s_pso_pre_started;
static double        s_pso_pre_t0;

/* A pipeline's name, its record's body and its shaders' code are the
 * instance file's (rc_be_pso_name, rc_be_pso_record, rc_be_pso_unrecord:
 * on D3D12 today's pso_desc_key of the D3D12 description, step C8b). */
static void pso_path(char* out, size_t n, const char* leaf)
{
    snprintf(out, n, "%s/%s", shader_cache_dir(), leaf);
}
/* Through a temporary name and a rename, so a crash or a second process never
 * leaves a half-written file under the real name. */
static int pso_write_file(const char* path, const void* p, size_t n)
{
    char tmp[MAX_PATH + 64];
    snprintf(tmp, sizeof tmp, "%s.%lu.%lu.tmp", path, (unsigned long)GetCurrentProcessId(),
             (unsigned long)GetCurrentThreadId());
    FILE* f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(p, 1, n, f) == n;
    if (fclose(f)) ok = 0;
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp); return 0; }
    return 1;
}
static void* pso_read_file(const char* path, long* n)
{
    *n = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    void* p = sz > 0 ? malloc((size_t)sz) : NULL;
    if (p && fread(p, 1, (size_t)sz, f) != (size_t)sz) { free(p); p = NULL; }
    fclose(f);
    if (p) *n = sz;
    return p;
}
static int pso_names_has(u64 k)
{
    if (!s_pso_names_cap) return 0;
    for (u32 i = (u32)k & (s_pso_names_cap - 1); s_pso_names[i]; i = (i + 1) & (s_pso_names_cap - 1))
        if (s_pso_names[i] == k) return 1;
    return 0;
}
static void pso_names_add(u64 k)
{
    if (!k || pso_names_has(k)) return;
    if ((s_pso_names_n + 1) * 2 > s_pso_names_cap) {
        const u32 cap = s_pso_names_cap ? s_pso_names_cap * 2 : 4096;
        u64* old = s_pso_names; const u32 ocap = s_pso_names_cap;
        u64* nw = (u64*)calloc(cap, sizeof(u64));
        if (!nw) return;
        s_pso_names = nw; s_pso_names_cap = cap;
        for (u32 i = 0; i < ocap; i++)
            if (old[i])
                for (u32 j = (u32)old[i] & (cap - 1);; j = (j + 1) & (cap - 1))
                    if (!nw[j]) { nw[j] = old[i]; break; }
        free(old);
    }
    for (u32 i = (u32)k & (s_pso_names_cap - 1);; i = (i + 1) & (s_pso_names_cap - 1))
        if (!s_pso_names[i]) { s_pso_names[i] = k; s_pso_names_n++; return; }
}
/* The GPU layer's library's files (step C3b): <shader cache>/gpu/d3d12/.
 * Step VC2: under the compile service's folder, the shader cache's on
 * D3D12; Vulkan, which keeps none of today's files (rc_be_cache_files 0),
 * keeps its own there all the same (gpu/spv/, and gpu/vulkan/ here). */
static void pso_lib_path(char* out, size_t n, const char* leaf)
{
    snprintf(out, n, "%s/gpu/%s/%s", gpu_sc_cache_dir(), rc_be_lib_dir, leaf);
}
static long pso_file_size(const char* path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa)) return 0;
    return (long)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
}
/* ---- The neutral manifest (step P3S) ----
 * <cache>/gpu/manifest.bin, in the compile service's folder: every guest-FP
 * pipeline the new path has made, on any backend, in the shape of the
 * pipeline index's rows once the pass has found their programs: the keys K
 * of its two shader texts (gpu_sc_key, one K for a text on every target)
 * and the draw state vp_fp_desc makes it from. Fixed-size records,
 * appended. pso_manifest.bin's records are D3D12 descriptions in today's
 * file; these name no API, so Vulkan builds from them as well.
 *
 * Recording: a guest-FP pipeline's record is added once the pipeline is
 * made (pso_create_cached), and an index row's once it is built
 * (pxi_build_one); the records the file does not have are appended off the
 * render thread (gm_tick), at a library save and at the shutdown.
 * Building: at the start, after pso_manifest.bin's build, worker threads
 * build the records the library does not hold yet (gm_build_start, as the
 * index's rows: pxi_build_one), then the index's. <library file>.n beside
 * the library counts the records it held when it was saved; it moves on
 * only after a build that built every record it was given. A record whose
 * shaders this target's cache does not have (one written on another
 * backend, for texts this one never compiled) is not built. On with the
 * library (PS3_PSO_LIBRARY); PS3_PSO_PREBUILD=0 skips the build. */
#define GM_REC_MAGIC 0x314D4E47u            /* "GNM1" */
typedef struct {
    u32 magic, size;
    u64 vs_key, ps_key;                     /* K of the vertex and the pixel shader's texts */
    u32 fetch, clamp, blend, nrt, rtfmt, cmask, cull, depth;   /* clamp: 1 the GS form, 2 kind 4 */
} gm_rec;
static int           s_gm_on;
static SRWLOCK       s_gm_lock = SRWLOCK_INIT;        /* the names, the records to write, s_gm_n */
static SRWLOCK       s_gm_file_lock = SRWLOCK_INIT;   /* the file */
static gm_rec*       s_gm;                  /* records read at the start */
static u32           s_gm_read, s_gm_have;  /* read; of those, the loaded library's (<library>.n) */
static u32           s_gm_n;                /* records in the file (read + written) */
static gm_rec*       s_gm_pend;             /* records not written yet */
static u32           s_gm_pend_n, s_gm_pend_cap, s_gm_quiet;
static u64*          s_gm_names;            /* open-addressed set of record names */
static u32           s_gm_names_cap, s_gm_names_n;
static volatile LONG s_gm_writing;
/* The start's build of the records (rsxc_pipeline.inc). */
static volatile LONG s_gmb_live, s_gmb_next, s_gmb_built, s_gmb_had, s_gmb_failed;
/* Threads still in the build's loop: the last one out finishes the build
 * (s_gmb_complete) before it leaves s_gmb_live, which the shutdown's save and
 * pso_lib_tick wait on. Likewise s_pxb_run and index.built. */
static volatile LONG s_gmb_run;
static int           s_gmb_started, s_gmb_complete;
static double        s_gmb_t0;
static void gm_build_start(void);

static void gm_path(char* out, size_t n) { snprintf(out, n, "%s/gpu/manifest.bin", gpu_sc_cache_dir()); }
/* <library file>.n in the library's folder. */
static void gm_count_path(char* out, size_t n)
{
    char leaf[128];
    snprintf(leaf, sizeof leaf, "%s.n", rc_be_lib_file(s_rc_dev));
    pso_lib_path(out, n, leaf);
}
static u64 gm_name(const gm_rec* r)
{
    const u64 h = fnv_bytes(14695981039346656037ull, &r->vs_key, sizeof *r - offsetof(gm_rec, vs_key));
    return h ? h : 1;
}
/* 1 if the name is new (and now in the set). With s_gm_lock. */
static int gm_names_add(u64 k)
{
    if ((s_gm_names_n + 1) * 2 > s_gm_names_cap) {
        const u32 cap = s_gm_names_cap ? s_gm_names_cap * 2 : 4096;
        u64* nw = (u64*)calloc(cap, sizeof(u64));
        if (!nw) return 0;
        for (u32 i = 0; i < s_gm_names_cap; i++)
            if (s_gm_names[i])
                for (u32 j = (u32)s_gm_names[i] & (cap - 1);; j = (j + 1) & (cap - 1))
                    if (!nw[j]) { nw[j] = s_gm_names[i]; break; }
        free(s_gm_names);
        s_gm_names = nw; s_gm_names_cap = cap;
    }
    u32 i = (u32)k & (s_gm_names_cap - 1);
    for (; s_gm_names[i]; i = (i + 1) & (s_gm_names_cap - 1))
        if (s_gm_names[i] == k) return 0;
    s_gm_names[i] = k; s_gm_names_n++;
    return 1;
}
/* The file, read when the library is opened (loaded: the file's library is
 * this device's). Whole records only; a torn tail is cut off. */
static void gm_open(int loaded)
{
    s_gm_on = 1;
    char mp[MAX_PATH + 32];
    gm_path(mp, sizeof mp);
    long mn = 0;
    gm_rec* m = (gm_rec*)pso_read_file(mp, &mn);
    u32 cnt = 0;
    if (m) {
        const u32 whole = (u32)(mn / (long)sizeof(gm_rec));
        while (cnt < whole && m[cnt].magic == GM_REC_MAGIC && m[cnt].size == sizeof(gm_rec)) cnt++;
        if ((long)cnt * (long)sizeof(gm_rec) != mn) {
            printf("[D3D12] pipeline manifest gpu/manifest.bin: keeping the first %u whole records\n", cnt);
            pso_write_file(mp, m, (size_t)cnt * sizeof(gm_rec));
        }
        for (u32 i = 0; i < cnt; i++) gm_names_add(gm_name(&m[i]));
    }
    s_gm = m; s_gm_read = s_gm_n = cnt;
    /* GPU_CAP_PIPELINES_KEPT (a Mac's drivers): the library's file keeps no
     * compiled code, so every record is built at the start and kept for its
     * draw (gm_build_start), the ones the count says are in it too. */
    if (loaded && !(s_rc_dev->caps.bits & GPU_CAP_PIPELINES_KEPT)) {
        char np[MAX_PATH + 160];
        gm_count_path(np, sizeof np);
        FILE* f = fopen(np, "rb");
        unsigned have = 0;
        if (f) { if (fscanf(f, "%u", &have) != 1) have = 0; fclose(f); }
        s_gm_have = have < cnt ? have : cnt;
    }
    printf("[D3D12] pipeline manifest gpu/manifest.bin: %u records, %u to build\n", cnt, cnt - s_gm_have);
}
/* A pipeline's record, once the pipeline is made (a record with no magic
 * is none). Thread-safe. */
static void gm_add(const gm_rec* r)
{
    if (!s_gm_on || !r || r->magic != GM_REC_MAGIC) return;
    const u64 k = gm_name(r);
    AcquireSRWLockExclusive(&s_gm_lock);
    if (gm_names_add(k)) {
        if (s_gm_pend_n == s_gm_pend_cap) {
            const u32 cap = s_gm_pend_cap ? s_gm_pend_cap * 2 : 256;
            gm_rec* g = (gm_rec*)realloc(s_gm_pend, sizeof *g * cap);
            if (g) { s_gm_pend = g; s_gm_pend_cap = cap; }
        }
        if (s_gm_pend_n < s_gm_pend_cap) s_gm_pend[s_gm_pend_n++] = *r;
        s_gm_quiet = 0;
    }
    ReleaseSRWLockExclusive(&s_gm_lock);
}
/* The records not written yet, to the end of the file. */
static void gm_flush(void)
{
    AcquireSRWLockExclusive(&s_gm_file_lock);
    AcquireSRWLockExclusive(&s_gm_lock);
    gm_rec* const t = s_gm_pend;
    const u32 n = s_gm_pend_n;
    s_gm_pend = NULL; s_gm_pend_n = s_gm_pend_cap = 0;
    ReleaseSRWLockExclusive(&s_gm_lock);
    u32 put = 0;
    if (n) {
        char mp[MAX_PATH + 32];
        gm_path(mp, sizeof mp);
        FILE* f = fopen(mp, "ab");
        if (f) {
            put = (u32)fwrite(t, sizeof *t, n, f);
            fclose(f);
        }
    }
    free(t);
    AcquireSRWLockExclusive(&s_gm_lock);
    s_gm_n += put;
    ReleaseSRWLockExclusive(&s_gm_lock);
    ReleaseSRWLockExclusive(&s_gm_file_lock);
}
static DWORD WINAPI gm_flush_thread(LPVOID unused)
{
    (void)unused;
    gm_flush();
    InterlockedExchange(&s_gm_writing, 0);
    return 0;
}
/* Once per present (pso_lib_tick): new records are written once 240
 * presents have passed with none. */
static void gm_tick(void)
{
    if (!s_gm_pend_n || ++s_gm_quiet < 240) return;
    s_gm_quiet = 0;
    if (InterlockedCompareExchange(&s_gm_writing, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, gm_flush_thread, NULL, 0, NULL);
        if (t) CloseHandle(t); else InterlockedExchange(&s_gm_writing, 0);
    }
}

/* The library is the GPU layer's (gpu_pipeline_create loads from it and
 * stores in it): its file read here, before any pipeline is made, or a new
 * one when the file is another driver's or GPU's, or there is none. */
static void pso_lib_open(void)
{
    if (!ps3_env_int("PS3_PSO_LIBRARY", 1) || !gpu_sc_cache_dir()[0]) return;
    if (!(s_rc_dev->caps.bits & GPU_CAP_PIPELINE_CACHE)) return;   /* (on D3D12: no Device1) */
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%s/gpu", gpu_sc_cache_dir());
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof path, "%s/gpu/%s", gpu_sc_cache_dir(), rc_be_lib_dir);
    CreateDirectoryA(path, NULL);
    pso_lib_path(path, sizeof path, rc_be_lib_file(s_rc_dev));   /* (step VC2: the instance file's name) */
    const long n = pso_file_size(path);
    /* Step C3c: no library possible (today's s_pso_lib NULL) leaves it all
     * off, the manifest unread; else the file's library, or a new one. */
    const int lib = gpu_pipeline_cache_load(s_rc_dev, path);
    if (lib == GPU_PIPELINE_CACHE_NONE) return;
    const int loaded = lib == GPU_PIPELINE_CACHE_LOADED;
    s_pso_lib_on = 1;
    gm_open(loaded);   /* (step P3S: the neutral manifest, on every backend) */
    if (!rc_be_cache_files) {   /* (step VC2: Vulkan: the pipeline cache alone, no manifest) */
        /* GPU_CAP_PIPELINES_KEPT (a Mac's drivers): the index's pipelines are
         * kept only in this process (gm_open's note), so the index is built
         * at every start, and a mark an earlier build wrote is dropped. */
        if (!loaded || (s_rc_dev->caps.bits & GPU_CAP_PIPELINES_KEPT)) {
            char ip[MAX_PATH + 32];
            pso_lib_path(ip, sizeof ip, "index.built");
            DeleteFileA(ip);
        }
        printf("[D3D12] pipeline library: %s (%ld KB), %s\n", loaded ? "loaded" : "new", n >> 10,
               rc_be_lib_file(s_rc_dev));
        return;
    }

    /* The manifest: whole records only; a torn tail is cut off. */
    char mp[MAX_PATH + 32];
    pso_path(mp, sizeof mp, "pso_manifest.bin");
    long mn = 0;
    pso_rec* m = (pso_rec*)pso_read_file(mp, &mn);
    u32 cnt = 0;
    if (m) {
        const u32 whole = (u32)(mn / (long)sizeof(pso_rec));
        while (cnt < whole && m[cnt].magic == PSO_REC_MAGIC && m[cnt].size == sizeof(pso_rec)) cnt++;
        if ((long)cnt * (long)sizeof(pso_rec) != mn) {
            printf("[D3D12] pipeline manifest: keeping the first %u whole records\n", cnt);
            pso_write_file(mp, m, (size_t)cnt * sizeof(pso_rec));
        }
        for (u32 i = 0; i < cnt; i++) pso_names_add(m[i].name);
    }
    s_pso_man = m; s_pso_man_n = s_pso_man_read = cnt;
    if (loaded) {
        char np[MAX_PATH + 32];
        pso_lib_path(np, sizeof np, "pipelines.n");
        FILE* f = fopen(np, "rb");
        unsigned have = 0;
        if (f) { if (fscanf(f, "%u", &have) != 1) have = 0; fclose(f); }
        s_pso_lib_have = have < cnt ? have : cnt;
    } else {
        /* A new library (none yet, or another driver's): the pipeline index's
         * pipelines with a geometry shader are in no manifest, so the index is
         * built again. The start's shader pass may have looked already; then
         * the next start does it. (This route's mark is its own and today's
         * pso_index.built is left alone; step P3S: the dxbc target's pass
         * reads this one, rsx_shader_precompile_index_built.) */
        char ip[MAX_PATH + 32];
        pso_lib_path(ip, sizeof ip, "index.built");
        DeleteFileA(ip);
    }
    printf("[D3D12] pipeline library: %s (%ld KB), %u known pipelines, %u to build\n",
           loaded ? "loaded" : "new", n >> 10, cnt, cnt - s_pso_lib_have);
}
/* The pipeline index (defined with vp_fp_desc). */
static volatile LONG s_pxb_live;      /* index build threads running */
static volatile LONG s_pxb_run;       /* of those, still in the loop (s_gmb_run) */
static volatile LONG s_pxr_writing;   /* a thread writing new rows */
static void pso_index_flush(void);
static void pso_index_tick(void);
static void pso_index_build_start(void);
/* gpu_pipeline_cache_save writes the library (Serialize can fail when a
 * pipeline is stored between sizing and writing; it tries again, sizing
 * again). pipelines.n follows the library, so after a crash between the two
 * it only undercounts, and the next startup's build finds those pipelines in
 * the library (pso_prebuild_one). */
static void pso_lib_save(void)
{
    const double t0 = perf_now();
    const LONG pending = s_pso_lib_new;
    AcquireSRWLockShared(&s_pso_man_lock);
    const u32 recs = s_pso_man_n;
    ReleaseSRWLockShared(&s_pso_man_lock);
    /* Step P3S: the neutral manifest's records written first, so its count
     * names only records whose pipelines were made before the library is
     * read below; the start's count again while its build has not built
     * every record it was given. */
    gm_flush();
    AcquireSRWLockShared(&s_gm_lock);
    const u32 gm_recs = s_gmb_complete ? s_gm_n : s_gm_have;
    ReleaseSRWLockShared(&s_gm_lock);
    char path[MAX_PATH + 32];
    pso_lib_path(path, sizeof path, rc_be_lib_file(s_rc_dev));   /* (step VC2: the instance file's name) */
    const int saved = gpu_pipeline_cache_save(s_rc_dev, path);   /* (2: the file held them already) */
    if (!saved) return;
    char np[MAX_PATH + 160], txt[16];
    pso_lib_path(np, sizeof np, "pipelines.n");
    if (rc_be_cache_files)   /* (step VC2: no manifest on Vulkan, so no count of its records) */
        pso_write_file(np, txt, (size_t)snprintf(txt, sizeof txt, "%u", recs));
    gm_count_path(np, sizeof np);
    pso_write_file(np, txt, (size_t)snprintf(txt, sizeof txt, "%u", gm_recs));
    InterlockedExchangeAdd(&s_pso_lib_new, -pending);
    printf("[D3D12] pipeline library saved: %lu KB, %u pipelines; draws so far: %u loaded, %u compiled (%.0f ms%s)\n",
           (unsigned long)(pso_file_size(path) >> 10), recs, (unsigned)s_pso_lib_hits, (unsigned)s_pso_lib_live,
           (perf_now() - t0) * 1000.0, saved == 2 ? ", the file had them" : "");
}
static DWORD WINAPI pso_lib_save_thread(LPVOID unused)
{
    (void)unused;
    pso_lib_save();
    pso_index_flush();
    InterlockedExchange(&s_pso_lib_saving, 0);
    return 0;
}
/* Keep a pipeline's description and shaders so a later startup can build it.
 * The record and copies of its two shaders go to a thread of its own, which
 * writes them (pso_blobs/, pso_manifest.bin): where the pipeline was built,
 * on the render thread or one of psj's workers, no file is touched, and
 * psj's workers do not wait on each other's writes. A record still queued
 * when the game closes is written by rc_backend_shutdown
 * (pso_manifest_flush). One that is lost only means a later startup does
 * not build that pipeline ahead: the library still has it. */
typedef struct PsoManItem {
    struct PsoManItem* next;
    pso_rec r;
    void* sh[2];                        /* VS, PS */
} PsoManItem;
static struct {
    SRWLOCK            lk;
    CONDITION_VARIABLE cv;
    PsoManItem        *head, *tail;
    int                started;
} s_pso_manq = { SRWLOCK_INIT, CONDITION_VARIABLE_INIT };

static void pso_manifest_write(PsoManItem* it)
{
    pso_rec* r = &it->r;
    const u64 hs[2] = { r->vs_hash, r->ps_hash };
    const u32 ls[2] = { r->vs_len, r->ps_len };
    char dir[MAX_PATH + 32];
    pso_path(dir, sizeof dir, "pso_blobs");
    CreateDirectoryA(dir, NULL);
    for (int i = 0; i < 2; i++) {
        char bp[MAX_PATH + 64];
        snprintf(bp, sizeof bp, "%s/%016llx.dxbc", dir, (unsigned long long)hs[i]);
        if (GetFileAttributesA(bp) == INVALID_FILE_ATTRIBUTES && !pso_write_file(bp, it->sh[i], ls[i]))
            return;
    }
    char mp[MAX_PATH + 32];
    pso_path(mp, sizeof mp, "pso_manifest.bin");
    AcquireSRWLockExclusive(&s_pso_man_lock);
    if (!pso_names_has(r->name)) {
        FILE* f = fopen(mp, "ab");
        if (f) {
            if (fwrite(r, sizeof *r, 1, f) == 1) { pso_names_add(r->name); s_pso_man_n++; }
            fclose(f);
        }
    }
    ReleaseSRWLockExclusive(&s_pso_man_lock);
}

static PsoManItem* pso_manifest_pop(int wait)
{
    AcquireSRWLockExclusive(&s_pso_manq.lk);
    while (wait && !s_pso_manq.head)
        SleepConditionVariableSRW(&s_pso_manq.cv, &s_pso_manq.lk, INFINITE, 0);
    PsoManItem* it = s_pso_manq.head;
    if (it) {
        s_pso_manq.head = it->next;
        if (!s_pso_manq.head) s_pso_manq.tail = NULL;
    }
    ReleaseSRWLockExclusive(&s_pso_manq.lk);
    return it;
}

static void pso_manifest_done(PsoManItem* it)
{
    pso_manifest_write(it);
    free(it->sh[0]); free(it->sh[1]); free(it);
    InterlockedDecrement(&s_pso_man_pending);
}

static DWORD WINAPI pso_manifest_thread(LPVOID unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) pso_manifest_done(pso_manifest_pop(1));
}

static void pso_manifest_flush(void)
{
    for (PsoManItem* it; (it = pso_manifest_pop(0)) != NULL; ) pso_manifest_done(it);
}

static void pso_manifest_add(const gpu_pipeline_desc* pd)
{
    /* Step V5: with either form for a missing feature (rc_forms_pick) the
     * pipelines are ones the d3d12 route never makes (kind 4's, D32S8's), and
     * the manifest is that route's file too: they go into the library only. */
    if (s_uvc_vs || s_rc_d32) return;
    PsoManItem* it = (PsoManItem*)calloc(1, sizeof *it);
    if (!it) return;
    pso_rec* r = &it->r;
    const void* code[2] = { NULL, NULL };
    u32 len[2] = { 0, 0 };
    if (!rc_be_pso_record(s_rc_dev, pd, s_vp_root_hash, &r->name, &r->d, &r->nel, code, len)) {
        free(it);   /* (a pipeline no record holds) */
        return;
    }
    r->magic = PSO_REC_MAGIC; r->size = sizeof *r;
    u64* hs[2] = { &r->vs_hash, &r->ps_hash };
    u32* ls[2] = { &r->vs_len, &r->ps_len };
    for (int i = 0; i < 2; i++) {
        *hs[i] = fnv_bytes(14695981039346656037ull, code[i], len[i]);
        *ls[i] = len[i];
        it->sh[i] = malloc(len[i] ? len[i] : 1);
        if (!it->sh[i]) { free(it->sh[0]); free(it); return; }
        memcpy(it->sh[i], code[i], len[i]);
    }
    InterlockedIncrement(&s_pso_man_pending);
    AcquireSRWLockExclusive(&s_pso_manq.lk);
    if (s_pso_manq.tail) s_pso_manq.tail->next = it; else s_pso_manq.head = it;
    s_pso_manq.tail = it;
    int start = 0;
    if (!s_pso_manq.started) { s_pso_manq.started = 1; start = 1; }
    ReleaseSRWLockExclusive(&s_pso_manq.lk);
    WakeConditionVariable(&s_pso_manq.cv);
    if (start) {
        HANDLE h = CreateThread(NULL, 0, pso_manifest_thread, NULL, 0, NULL);
        if (h) CloseHandle(h);
        else {   /* no thread: write here, as before */
            AcquireSRWLockExclusive(&s_pso_manq.lk);
            s_pso_manq.started = 0;
            ReleaseSRWLockExclusive(&s_pso_manq.lk);
            pso_manifest_flush();
        }
    }
}
/* A manifest record as the GPU layer's description: the inverse of the
 * record the instance makes of vp_fp_desc's (rc_be_pso_unrecord), so the
 * record's pipeline gets the name a draw's gets. 0 for a record no
 * vp_fp_desc makes. */
static int pso_rec_desc(const pso_rec* r, gpu_shader vs, gpu_shader ps, gpu_pipeline_desc* pd)
{
    if (!rc_be_pso_unrecord(&r->d, r->nel, pd)) return 0;   /* (pd zeroed whole first) */
    pd->layout = s_d3d.vp_layout;
    pd->vs = vs;
    pd->ps = ps;
    return 1;
}

/* Step C3c: a pipeline made only to be stored in the library
 * (GPU_PIPELINE_STORE_ONLY), as today's startup and index builds release
 * theirs once stored (pso_prebuild_one, pxi_build_one): the GPU layer loads
 * it, or compiles and stores it, then frees it, so it is not resident beside
 * the one a draw later loads. GPU_PIPELINE_LOADED (the library had it),
 * _STORED (new in it), _COMPILED (another thread stored it first) or
 * _FAILED. Thread-safe. */
static volatile LONG s_rc_pipe_store_only;   /* those made (LOADED, STORED or COMPILED) */
static uint32_t rc_pipeline_store(const gpu_pipeline_desc* d)
{
    uint32_t how = GPU_PIPELINE_FAILED;
    (void)gpu_pipeline_create(s_rc_dev, d, GPU_PIPELINE_STORE_ONLY, &how);
    if (how != GPU_PIPELINE_FAILED) InterlockedIncrement(&s_rc_pipe_store_only);
    return how;
}

/* One startup build: the record's shaders from pso_blobs, its description
 * back together, and its name checked against the rebuilt description (the
 * D3D12 one the GPU layer makes of it). 1: built, 2: the library had it, 0:
 * not built. */
static int pso_prebuild_one(const pso_rec* r)
{
    char dir[MAX_PATH + 32];
    pso_path(dir, sizeof dir, "pso_blobs");
    void* blob[2] = { NULL, NULL }; long len[2] = { 0, 0 };
    const u64 hs[2] = { r->vs_hash, r->ps_hash };
    const u32 ls[2] = { r->vs_len, r->ps_len };
    gpu_shader sh[2] = { {0}, {0} };
    uint32_t how = GPU_PIPELINE_FAILED;
    int ok = 0;
    for (int i = 0; i < 2; i++) {
        char bp[MAX_PATH + 64];
        snprintf(bp, sizeof bp, "%s/%016llx.dxbc", dir, (unsigned long long)hs[i]);
        blob[i] = pso_read_file(bp, &len[i]);
        if (!blob[i] || (u32)len[i] != ls[i] ||
            fnv_bytes(14695981039346656037ull, blob[i], (size_t)len[i]) != hs[i])
            goto out;
    }
    for (int i = 0; i < 2; i++) {
        gpu_shader_desc sd;
        memset(&sd, 0, sizeof sd);
        sd.stage = i ? GPU_STAGE_PS : GPU_STAGE_VS;
        sd.code = rc_be_shader_code;
        sd.bytes = blob[i];
        sd.size = (size_t)len[i];
        sh[i] = gpu_shader_create(s_rc_dev, &sd);
        if (!GPU_VALID(sh[i])) goto out;
    }
    gpu_pipeline_desc pd;
    if (!pso_rec_desc(r, sh[0], sh[1], &pd)) goto out;
    /* (The instance file's name: another build's layout, or a stale root
     * signature, names it otherwise.) */
    if (rc_be_pso_name(s_rc_dev, &pd, s_vp_root_hash) != r->name) goto out;
    pd.ds_format = rc_ds_format();   /* (step V5: the records are D24S8's; a D32S8 run builds its own) */
    /* A record pipelines.n does not count may be in the library already:
     * one stored while the library was being saved, or a crash between the
     * two files. It is loaded then, not built. Either way only the library
     * keeps it (step C3c). */
    how = rc_pipeline_store(&pd);
    if (how == GPU_PIPELINE_LOADED) ok = 2;
    else if (how != GPU_PIPELINE_FAILED) {
        if (how == GPU_PIPELINE_STORED) InterlockedIncrement(&s_pso_lib_new);   /* stored in the library */
        ok = 1;
    }
out:
    sc_shader_drop(&sh[0]);
    sc_shader_drop(&sh[1]);
    free(blob[0]); free(blob[1]);
    return ok;
}
static DWORD WINAPI pso_prebuild_thread(LPVOID unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        const u32 i = s_pso_lib_have + (u32)(InterlockedIncrement(&s_pso_pre_next) - 1);
        if (i >= s_pso_man_read || s_pso_pre_abort) break;
        const int r = pso_prebuild_one(&s_pso_man[i]);
        if (r) InterlockedIncrement(r == 2 ? &s_pso_pre_had : &s_pso_pre_built);
    }
    if (InterlockedDecrement(&s_pso_pre_live) == 0)
        printf("[D3D12] pipeline prebuild: %ld of %u built, %ld there already, in %.0f ms\n",
               s_pso_pre_built, s_pso_man_read - s_pso_lib_have, s_pso_pre_had,
               1000.0 * (perf_now() - s_pso_pre_t0));
    return 0;
}

/* The warm-up (PS3_PSO_WARM, 1 by default): once the start's builds are
 * done, records the loaded library already held (the ones the prebuild
 * skips, below s_pso_lib_have) are loaded from it once on background
 * threads, and released. A library holds a pipeline, but the driver may
 * still compile it when it is first loaded: after a driver update, or once
 * its own shader cache has dropped it. Measured on an RTX 5070 Ti after a
 * driver update: 30-190 ms for one load, all of them at draws, as hitches.
 *
 * The cost is the shaders', not the pipelines': the first pipeline in the
 * process with a shader took 7-25 ms to load (31-72 ms to create), any
 * other with shaders the driver had seen 0.4 ms (0.56 ms to create). So
 * PS3_PSO_WARM=1 loads one record per shader, the first with a vertex or
 * pixel shader no record before it has: on the dev cache 429 of 6,333
 * records, in 4.1 s instead of 7.4, and the regress route's draws waited no
 * more than with all of them loaded (2 against 7; 32 with none). Each shader
 * the driver has seen also stays in its memory (about 300 KB), and each
 * pipeline about 10 KB: one per shader kept the game ~60 MB smaller than all
 * of them. PS3_PSO_WARM=2 loads every record, 0 none. One the library lacks
 * after all is built and stored, as the prebuild's. */
static volatile LONG s_pso_warm_next, s_pso_warm_live, s_pso_warm_done, s_pso_warm_slow;
static volatile LONG64 s_pso_warm_slow_us;
static int s_pso_warm_started, s_pso_warm_off;   /* (off: nothing to load, or PS3_PSO_WARM=0) */
static double s_pso_warm_t0;
static u32* s_pso_warm_pick;   /* the records to load (PS3_PSO_WARM=1), else all below the count */
static u32 s_pso_warm_n;
#define PSO_WARM_SLOW_US 5000   /* a load this long or longer: the driver compiled it */
/* Adds k to the set t (open addressing, cap a power of two, 0 an empty slot); 1 if it was not in it. */
static int pso_warm_set_add(u64* t, u32 cap, u64 k)
{
    if (!k) k = 1;
    u32 h = (u32)(k ^ (k >> 32)) & (cap - 1);
    while (t[h]) {
        if (t[h] == k) return 0;
        h = (h + 1) & (cap - 1);
    }
    t[h] = k;
    return 1;
}
static DWORD WINAPI pso_warm_thread(LPVOID unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (;;) {
        const u32 j = (u32)(InterlockedIncrement(&s_pso_warm_next) - 1);
        if (j >= s_pso_warm_n || s_pso_pre_abort) break;
        const u32 i = s_pso_warm_pick ? s_pso_warm_pick[j] : j;
        const double t0 = perf_now();
        if (!pso_prebuild_one(&s_pso_man[i])) continue;
        InterlockedIncrement(&s_pso_warm_done);
        const LONG64 us = (LONG64)((perf_now() - t0) * 1e6);
        if (us >= PSO_WARM_SLOW_US) {
            InterlockedIncrement(&s_pso_warm_slow);
            InterlockedAdd64(&s_pso_warm_slow_us, us);
        }
    }
    if (InterlockedDecrement(&s_pso_warm_live) == 0) {
        const u32 all = s_pso_lib_have < s_pso_man_read ? s_pso_lib_have : s_pso_man_read;
        printf("[D3D12] pipeline warm-up: %ld of %u loaded (%s of %u records), in %.0f ms; %ld took %d ms or more "
               "(%.0f ms in all)\n",
               (long)s_pso_warm_done, s_pso_warm_n, s_pso_warm_pick ? "one per shader" : "all", all,
               1000.0 * (perf_now() - s_pso_warm_t0), (long)s_pso_warm_slow, PSO_WARM_SLOW_US / 1000,
               s_pso_warm_slow_us / 1000.0);
        free(s_pso_warm_pick);
        s_pso_warm_pick = NULL;
    }
    return 0;
}
static void pso_warm_start(void)
{
    if (s_pso_warm_started) return;
    s_pso_warm_started = 1;
    const int mode = ps3_env_int("PS3_PSO_WARM", 1);
    if (!s_pso_lib_have || !s_pso_man_read || !mode) { s_pso_warm_off = 1; return; }
    const u32 all = s_pso_lib_have < s_pso_man_read ? s_pso_lib_have : s_pso_man_read;
    s_pso_warm_n = all;
    if (mode == 1) {
        u32 cap = 1024;
        while (cap < all * 2) cap *= 2;
        u64* vs = (u64*)calloc(cap, sizeof *vs);
        u64* ps = (u64*)calloc(cap, sizeof *ps);
        s_pso_warm_pick = vs && ps ? (u32*)malloc(sizeof(u32) * all) : NULL;
        if (s_pso_warm_pick) {
            s_pso_warm_n = 0;
            for (u32 i = 0; i < all; i++) {
                const int a = pso_warm_set_add(vs, cap, s_pso_man[i].vs_hash);
                const int b = pso_warm_set_add(ps, cap, s_pso_man[i].ps_hash);
                if (a || b) s_pso_warm_pick[s_pso_warm_n++] = i;
            }
        }   /* (out of memory: every record, as PS3_PSO_WARM=2) */
        free(vs);
        free(ps);
    }
    SYSTEM_INFO si; GetSystemInfo(&si);
    int nt = (int)si.dwNumberOfProcessors / 4;
    if (nt < 1) nt = 1; if (nt > 4) nt = 4;
    s_pso_warm_t0 = perf_now();
    s_pso_warm_live = nt;
    for (int t = 0; t < nt; t++) {
        HANDLE h = CreateThread(NULL, 0, pso_warm_thread, NULL, 0, NULL);
        if (h) CloseHandle(h); else InterlockedDecrement(&s_pso_warm_live);
    }
}
/* Once per present, on the render thread. Starts the startup build once the
 * root signature exists, then the pipeline index's, and saves in the
 * background once those builds are done, the manifest has every record
 * queued so far (pipelines.n counts its records), and a burst of new
 * pipelines has settled (120 presents with none, or 256 pending). */
/* The pipelines the GPU layer made this run (rc_pipeline), from its library
 * or compiled, and the guest-FP ones' share (pso_create_cached). Step C3c:
 * those are the ones it keeps (resident: today's renderer keeps the same);
 * the startup and index builds' only went into the library
 * (rc_pipeline_store). */
static void pso_count_print(const char* when)
{
    printf("[D3D12] pipelines %s: %ld loaded from the library, %ld compiled; guest FP: %ld loaded, %ld compiled\n",
           when, (long)s_rc_pipe_loaded, (long)s_rc_pipe_made, (long)s_pso_lib_hits, (long)s_pso_lib_live);
    printf("[D3D12] pipelines resident: %ld; only stored in the library: %ld\n",
           (long)(s_rc_pipe_loaded + s_rc_pipe_made), (long)s_rc_pipe_store_only);
}
/* The start's builds, each once the one before it is done: the manifest's
 * once the root signature exists, then the neutral manifest's (step P3S),
 * then the pipeline index's. Each builds only what the library does not
 * have by then. The warm-up starts with the index's, after the neutral
 * manifest's. */
static int s_pso_hold_wide;   /* the start's hold (pso_hold): the game waits, so the builds take more threads */
/* Threads for each of the start's builds: a quarter of the processors (1 to 4), as the game runs beside them; while
 * the hold waits for them, all but two (1 to 6). */
static int pso_build_threads(void)
{
    SYSTEM_INFO si; GetSystemInfo(&si);
    const int n = (int)si.dwNumberOfProcessors;
    const int nt = s_pso_hold_wide ? n - 2 : n / 4, most = s_pso_hold_wide ? 6 : 4;
    return nt < 1 ? 1 : nt > most ? most : nt;
}
static void pso_hold(void);
static void pso_builds_step(void)
{
    if (!s_pso_pre_started && GPU_VALID(s_d3d.vp_layout)) {
        s_pso_pre_started = 1;
        if (s_pso_man_read > s_pso_lib_have && ps3_env_int("PS3_PSO_PREBUILD", 1)) {
            const int nt = pso_build_threads();
            s_pso_pre_t0 = perf_now();
            s_pso_pre_live = nt;
            for (int t = 0; t < nt; t++) {
                HANDLE h = CreateThread(NULL, 0, pso_prebuild_thread, NULL, 0, NULL);
                if (h) CloseHandle(h); else InterlockedDecrement(&s_pso_pre_live);
            }
        }
    }
    if (s_pso_pre_started && !s_pso_pre_live) gm_build_start();
    if (s_gmb_started && !s_gmb_live) { pso_index_build_start(); pso_warm_start(); }
}
static void pso_lib_tick(void)
{
    /* PS3_PSO_LOG=1: those counts after each present that made pipelines (a
     * replay ends without rc_backend_shutdown's line). */
    { static int lg = -1; PS3_KNOB(lg, ps3_env_int("PS3_PSO_LOG", 0));
      static LONG seen = -1;
      const LONG t = s_rc_pipe_loaded + s_rc_pipe_made + s_rc_pipe_store_only;
      if (lg && t != seen) { seen = t; pso_count_print("so far"); } }
    pso_hold();
    if (!s_pso_lib_on) return;
    pso_builds_step();
    pso_index_tick();
    gm_tick();
    if (!s_pso_lib_new || s_pso_lib_saving || s_pso_pre_live || s_gmb_live || s_pxb_live || s_pso_man_pending ||
        s_mvb_live) return;
    if (++s_pso_lib_quiet < 120 && s_pso_lib_new < 256) return;
    if (InterlockedCompareExchange(&s_pso_lib_saving, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, pso_lib_save_thread, NULL, 0, NULL);
        if (t) CloseHandle(t); else InterlockedExchange(&s_pso_lib_saving, 0);
    }
}
/* A guest-FP pipeline (vp_get_fp_pso, psj's workers): the GPU layer's, which
 * loads it from its library or compiles and stores it. One it compiled goes
 * into the manifest under today's name (rc_be_pso_record, on this miss
 * path only). Step P3S: rec, its record in the neutral manifest (no magic:
 * none), is added once it is made, however it was. None on failure.
 * Thread-safe. */
static __declspec(thread) int t_mvb_builder;   /* RSX_MV_BG: set on the background builders (mvb_worker) */
/* The pipeline this thread is making, for the waited lines below: its
 * fragment program, form and pipeline index row (vp_get_fp_pso; a batch's
 * builders take their job's, psj_take). */
static __declspec(thread) char t_pso_what[224];
static gpu_pipeline pso_create_cached(const gpu_pipeline_desc* pd, const gm_rec* rec)
{
    uint32_t how = GPU_PIPELINE_FAILED;
    const double t0 = perf_now();
    const gpu_pipeline pso = rc_pipeline(pd, &how);
    /* A draw that waits this long is a hitch: the first 32 are logged (not
     * the background builders': no draw waits for theirs). */
    { const double ms = (perf_now() - t0) * 1000.0;
      static volatile LONG said;
      if (ms >= 8.0 && !t_mvb_builder && InterlockedIncrement(&said) <= 32)
          printf("[D3D12] a draw waited %.0f ms for a pipeline %s (warm-up %s)%s%s\n", ms,
                 how == GPU_PIPELINE_LOADED ? "loaded from the library" : "compiled",
                 !s_pso_warm_started ? "not started" : s_pso_warm_off ? "off"
                                     : s_pso_warm_live ? "running" : "done",
                 t_pso_what[0] ? ": " : "", t_pso_what); }
    if (!s_pso_lib_on || !pso.v) return pso;
    gm_add(rec);
    if (how == GPU_PIPELINE_LOADED) { InterlockedIncrement(&s_pso_lib_hits); return pso; }
    InterlockedIncrement(&s_pso_lib_live);
    if (how == GPU_PIPELINE_STORED) {   /* new in the library (step C3c: only then, as today's) */
        InterlockedIncrement(&s_pso_lib_new);
        s_pso_lib_quiet = 0;
    }
    pso_manifest_add(pd);
    return pso;
}

