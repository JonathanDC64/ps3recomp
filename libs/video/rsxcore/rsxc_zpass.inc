/* -------------------------------------------------------------------------
 * Occlusion queries (NV4097 ZPASS pixel counts)
 *
 * A title counts the samples an object would cover -- the sun's probe quad,
 * say -- between CLEAR_REPORT_VALUE and GET_REPORT, with
 * SET_ZPASS_PIXEL_COUNT_ENABLE on, and reads the count back with
 * cellGcmGetReport. Answering "visible" every time drew Demon's Souls's sun
 * flare through walls. Each draw made while counting is on gets a D3D12
 * occlusion query; once the GPU has finished the frame the counts are summed
 * between the clear and the report, in stream order, and stored in the report.
 * The answer lands a frame later than on hardware, which a flare fading in
 * and out does not notice.
 *
 * Events are recorded with the record index they precede (draw_count at the
 * time), and draws are matched by cb_slot, their record index, so the debug
 * passes that reorder records do not move a query. RSX_ZPASS=0 goes back to
 * reporting "visible" (read at init).
 * -----------------------------------------------------------------------*/
extern void (*g_rsx_report_hook)(u32 method, u32 data);
#define ZQ_MAX     256    /* counted draws per batch */
#define ZQ_EV_MAX  256    /* report events per batch */
enum { ZQ_OFF = 0, ZQ_ON = 1, ZQ_CLEAR = 2, ZQ_REPORT = 3 };
/* The query pool and its readback buffers (one per parity half) are the GPU
 * layer's (step C5b), kept for the device's life, and bound by their handles
 * (step C7). s_zq_made: all are made (step C8a: in place of the native
 * pointers' test). */
static gpu_query_pool   s_zq_pool;
static gpu_buffer       s_zq_rb_buf[2];
static int              s_zq_made;
static int  s_zq_on;                       /* counting enabled, as of the stream */
static int  s_zq_on_start;                 /* ... when the current batch began */
typedef struct { u32 at, kind, idx; } RcZqEv;
static RcZqEv s_zq_ev[ZQ_EV_MAX];
static int  s_zq_nev;
/* A batch's queries are in its parity half (the batch's j->par): queries
 * [par * ZQ_MAX, + ZQ_MAX) of the pool, their counts at par * ZQ_MAX in the
 * readback buffer, and these. A half is used again two batches on, after
 * render_frame's end has waited for its last batch (batch_wait) and stored
 * that batch's reports (zq_store_done). */
static u32  s_zq_rec[2][ZQ_MAX];           /* cb_slot of each query issued */
static float s_zq_area[2][ZQ_MAX];         /* its target's host/guest pixel ratio (RSX_SCALE) */
static int  s_zq_n[2];                     /* queries the half's batch issued */
static u64  s_zq_acc;                      /* samples since the last clear */
/* The batches whose reports are not stored yet, oldest first; their events
 * are s_zq_ev's first s_zq_pq_ev. gpu: the batch counted draws, so its
 * reports wait for its GPU work. Two at most: the last batch, and the one
 * before it until render_frame's end has waited for it. */
typedef struct { u32 par; int nev, gpu; } RcZqPend;
static RcZqPend s_zq_pq[2];
static int  s_zq_pqn, s_zq_pq_ev;

/* RSX_ZPASS_DEFER (default 1): a batch with counted draws stores its reports
 * once the GPU has finished it, seen without waiting: when the stream reaches
 * a later ZPASS GET_REPORT, at a later render_frame's start, or at the end of
 * the next render_frame, which waits for the batch anyway (batch_wait). So
 * on frames that probe the sun (Demon's Souls, with the sky in view) the GPU
 * still runs one batch while the next is recorded (RSX_FRAMES_IN_FLIGHT).
 * The game reads the count after a semaphore released right after the
 * probe's GET_REPORT: the previous probe's when the GPU has finished that
 * frame by then, else the one before it.
 * 2 waits for the GPU at the next batch's first GET_REPORT, or at its start
 * when none comes first, much as from 2026-11-01 to 12-11 (each wait is for
 * the queued batches only, not a drain of everything): then the GPU sat idle
 * while the rest of each probing frame was walked and recorded, which cost
 * Demon's Souls 45 fps against 58 with the probe off on a GPU busy 13-16 ms a
 * frame. 0 waits right after the batch's submit. */
static int zq_defer_mode(void)
{
    static int mode = -1;
    PS3_KNOB(mode, ps3_env_int("RSX_ZPASS_DEFER", 1));
    return mode;
}

static void zq_finish(u32 par, int nev);

/* The oldest queued batch's reports, stored; its events go. */
static void zq_store_oldest(void)
{
    const RcZqPend e = s_zq_pq[0];
    if (--s_zq_pqn) s_zq_pq[0] = s_zq_pq[1];
    s_zq_pq_ev -= e.nev;
    zq_finish(e.par, e.nev);
}

/* The queued batches' reports, oldest first, while the GPU has finished
 * theirs (wait: waiting for it, 2 s at most each as batch_wait). Nothing
 * while a replay runs (RSX_RF_THREAD) unless waiting: it uses the GPU
 * objects, and its batch's fence is set at its end (rf_tail). FIFO thread. */
static void zq_store_done(int wait)
{
    if (!s_zq_pqn) return;
    if (InterlockedCompareExchange(&s_rf_busy, 0, 0)) {
        if (!wait) return;
        rf_join();
    }
    while (s_zq_pqn) {
        if (s_zq_pq[0].gpu) {
            if (wait) batch_wait(s_zq_pq[0].par);
            else if (!batch_done(s_zq_pq[0].par)) break;
        }
        zq_store_oldest();
    }
}

/* Before a batch issues queries in half par: the reports of the batch that
 * used it last, stored (render_frame's end has waited for it already, so
 * this does not wait unless something else held them up). */
static void zq_half_free(u32 par)
{
    for (int i = 0; i < s_zq_pqn; i++)
        if (s_zq_pq[i].par == par) {
            rf_join();
            while (i-- >= 0) {
                if (s_zq_pq[0].gpu) batch_wait(s_zq_pq[0].par);
                zq_store_oldest();
            }
            return;
        }
}

/* A batch's end, on the FIFO thread, once its fence is set (s_batch_fence:
 * rf_tail's end, or for a threaded batch its replay's, which zq_store_done
 * leaves alone while it runs): its reports queue behind the earlier
 * batches' (gpu: it counted draws), or are stored now if it counted none and
 * nothing is queued. Counting is then as it stands at the batch's end. */
static void zq_batch_end(u32 par, int gpu)
{
    const int nev = s_zq_nev - s_zq_pq_ev;
    s_zq_on_start = s_zq_on;
    if (!gpu && !s_zq_pqn) {
        zq_finish(par, nev);
        return;
    }
    if (s_zq_pqn == 2) {   /* (not expected: render_frame's end waits for the batch before last) */
        rf_join();
        if (s_zq_pq[0].gpu) batch_wait(s_zq_pq[0].par);
        zq_store_oldest();
    }
    s_zq_pq[s_zq_pqn].par = par;
    s_zq_pq[s_zq_pqn].nev = nev;
    s_zq_pq[s_zq_pqn].gpu = gpu;
    s_zq_pqn++;
    s_zq_pq_ev += nev;
}

static void zq_hook(u32 method, u32 data)
{
    u32 kind, idx = 0;
    if (method == 0x17CC) { s_zq_on = data != 0; kind = s_zq_on ? ZQ_ON : ZQ_OFF; }
    else if (method == 0x17C8) { if (data != 1) return; kind = ZQ_CLEAR; }
    else { if ((data >> 24) != 1) return; kind = ZQ_REPORT; idx = (data & 0xFFFFFFu) / 16u; }
    /* A report the title can read next: the earlier batches' are stored
     * first, those the GPU has finished (all of them, waiting, with 2). */
    if (kind == ZQ_REPORT && s_zq_pqn) zq_store_done(zq_defer_mode() == 2);
    if (s_zq_nev < ZQ_EV_MAX) {
        s_zq_ev[s_zq_nev].at = s_d3d.draw_count;
        s_zq_ev[s_zq_nev].kind = kind;
        s_zq_ev[s_zq_nev].idx = idx;
        s_zq_nev++;
    }
}

/* Was counting on when record `slot` was made, by events ev[0..nev)? */
static int zq_counted_in(const RcZqEv* ev, int nev, int on_start, u32 slot)
{
    int on = on_start;
    for (int i = 0; i < nev && ev[i].at <= slot; i++)
        if (ev[i].kind <= ZQ_ON) on = (int)ev[i].kind;
    return on;
}

static int zq_ready(void)
{
    if (s_zq_made) return 1;
    /* An OCCLUSION heap of 2 * ZQ_MAX, half of it per parity half, and per
     * parity half a READBACK buffer of ZQ_MAX counts in COPY_DEST. Any
     * failing is tried again next time (what was made is kept: pools and
     * buffers live as long as the device). */
    if (!GPU_VALID(s_zq_pool)) s_zq_pool = gpu_query_pool_create(s_rc_dev, GPU_QUERY_OCCLUSION, 2 * ZQ_MAX);
    if (!GPU_VALID(s_zq_pool)) return 0;
    for (int h = 0; h < 2; h++)
        if (!GPU_VALID(s_zq_rb_buf[h])) {
            gpu_buffer_desc bd;
            memset(&bd, 0, sizeof bd);
            bd.size = ZQ_MAX * sizeof(u64);
            bd.use = GPU_USE_QUERY | GPU_USE_COPY_DST;
            bd.memory = GPU_MEM_READBACK;
            bd.state = GPU_STATE_COPY_DEST;
            s_zq_rb_buf[h] = gpu_buffer_create(s_rc_dev, &bd);
            if (!GPU_VALID(s_zq_rb_buf[h])) return 0;
        }
    s_zq_made = 1;
    return 1;
}

/* After the batch's GPU work is complete: sum the counts of its queries (half
 * par's) in stream order and store each report. The batch's events are
 * s_zq_ev's first nev; any after them are later batches' (RSX_ZPASS_DEFER),
 * which move up. ZPASS_LOG=<n> prints the first n stored values. */
static void zq_finish(u32 par, int nev)
{
    const int n = s_zq_n[par];
    if (!nev && !n) return;
    u64 cnt[ZQ_MAX];
    memset(cnt, 0, sizeof cnt);
    if (n) {
        /* The GPU layer's map and unmap (step C5b): today's Map(0, {0, n})
         * and Unmap(0, {0, 0}). */
        const void* mp = gpu_buffer_map(s_rc_dev, s_zq_rb_buf[par], 0, (u64)n * sizeof(u64));
        if (mp) {
            memcpy(cnt, mp, (size_t)n * sizeof(u64));
            gpu_buffer_unmap(s_rc_dev, s_zq_rb_buf[par], 0, 0);
        }
        /* A target scaled up covers more samples, and one scaled down (RSX_SCALE
         * below 100) fewer: report what the guest's size would, rounded up so a
         * sliver that showed is never reported as hidden. */
        for (int i = 0; i < n; i++)
            if (s_zq_area[par][i] > 0.0f && s_zq_area[par][i] != 1.0f && cnt[i])
                cnt[i] = (u64)ceil((double)cnt[i] / s_zq_area[par][i]);
    }
    extern void cellGcm_report_store(u32 index, u32 value);
    static int logn = -1, logged = 0;
    PS3_KNOB(logn, ps3_env_int("ZPASS_LOG", 0));
    int qi = 0;
    for (int e = 0; e < nev; e++) {
        for (; qi < n && s_zq_rec[par][qi] < s_zq_ev[e].at; qi++) s_zq_acc += cnt[qi];
        if (s_zq_ev[e].kind == ZQ_CLEAR) s_zq_acc = 0;
        else if (s_zq_ev[e].kind == ZQ_REPORT) {
            const u32 v = s_zq_acc > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)s_zq_acc;
            cellGcm_report_store(s_zq_ev[e].idx, v);
            if (logged < logn) { logged++;
                fprintf(stderr, "[ZPASS] report %u = %u (%d queries this batch)%c",
                        s_zq_ev[e].idx, v, n, 10); }
        }
    }
    for (; qi < n; qi++) s_zq_acc += cnt[qi];
    s_zq_nev -= nev;
    if (s_zq_nev) memmove(s_zq_ev, s_zq_ev + nev, (size_t)s_zq_nev * sizeof s_zq_ev[0]);
    s_zq_n[par] = 0;
}

