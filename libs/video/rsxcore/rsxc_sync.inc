/* ---------------------------------------------------------------------------
 * Frame sync helpers
 * -----------------------------------------------------------------------*/

/* With the breadcrumbs knob (rc_be_breadcrumbs): on the first device
 * removal, the reason, the command history
 * around the last completed breadcrumb and the page-fault address, printed by
 * the GPU layer (gpu_fault_report: today's dred_list and dred_report, in the
 * D3D12 backend), once. */
static void dred_report(const char* where)
{
    if (s_rc_dev) gpu_fault_report(s_rc_dev, where);
}

/* The replay thread (RSX_RF_THREAD; rsxc_frame.inc): s_rf_busy from the
 * hand-off until the replay is done. */
static SRWLOCK s_rf_lk = SRWLOCK_INIT;
static CONDITION_VARIABLE s_rf_cv = CONDITION_VARIABLE_INIT;
static volatile LONG s_rf_busy;
static HANDLE s_rf_thread;   /* (its id, s_rf_tid: rsxc_state.inc) */
static double s_rf_join_ms;   /* the FIFO thread's waits for the replay, for GCM_RATES */

/* Until the last batch's replay is done. Every user of the GPU objects on the
 * FIFO thread (or any other but the replay thread itself) comes through here
 * first. Not bounded, as a Present stuck in a driver isn't on the FIFO thread
 * either; never silent. */
static void rf_join(void)
{
    if (!InterlockedCompareExchange(&s_rf_busy, 0, 0)) return;
    if (s_rf_tid && GetCurrentThreadId() == s_rf_tid) return;
    LARGE_INTEGER a, b, f;
    QueryPerformanceCounter(&a);
    AcquireSRWLockExclusive(&s_rf_lk);
    for (int s = 0; s_rf_busy; )
        if (!SleepConditionVariableSRW(&s_rf_cv, &s_rf_lk, 2000, 0) && s_rf_busy) {
            s += 2;
            printf("[rsx] waiting %d s for the replay thread\n", s);
        }
    ReleaseSRWLockExclusive(&s_rf_lk);
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    s_rf_join_ms += (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
}

static void wait_for_gpu(void)
{
    rf_join();
    const gpu_fence want = gpu_signal(s_rc_dev);
    /* NEVER wait unbounded here: this runs on the vblank ticker, which also
     * drives the guest's vblank handlers, the FIFO drain, and the fence
     * publication. A device removal (TDR) leaves the D3D12 fence unsignaled
     * forever and an INFINITE wait silently froze the ENTIRE emulation --
     * observed on LBP as a boot that died the moment the 2048x2048
     * offscreen RT was created (last log line), every guest thread parked.
     * Degrade loudly instead: bounded waits + the removal reason, then
     * carry on (subsequent D3D calls fail visibly but the game keeps
     * running headless). */
    const double t0 = perf_now();
    for (int tries = 0; tries < 3; tries++) {
        if (!gpu_fence_wait(s_rc_dev, want, 2000))
            break;
        const u32 rr = gpu_lost(s_rc_dev);
        printf("[D3D12] wait_for_gpu STUCK %ds: want %llu got %llu removed=0x%08lX\n",
               2 * (tries + 1),
               (unsigned long long)want,
               (unsigned long long)gpu_fence_completed(s_rc_dev),
               (unsigned long)rr);
        fflush(stdout);
        if (rr != 0 /* S_OK: device still alive, keep waiting a bit */)
            break;
    }
    rc_wait_note(RC_WAIT_GPU, t0);
}

/* RSX_FRAMES_IN_FLIGHT (read once; the default is the backend's,
 * rc_be_frames_in_flight): 1 lets the GPU run one batch while the next is
 * recorded and submitted, 0 drains the GPU at the start of every batch, as
 * before 2026-11-06. With it on, what a batch writes for the GPU is in its
 * parity half (s_rf_par: the vertex, index and constant rings, the texture
 * staging, the per-draw texture tables, the write-back's readback buffers),
 * and a half is written again only after the batch before last, its last
 * user, is done (batch_wait at render_frame's end). The last batch's
 * write-back copies are stored once its GPU work is done, at the next
 * render_frame's start or the one after (wb_store_done), or earlier, after a
 * wait, when the pre-pass would drop their target or read the memory they
 * land in (wb_land_target, wb_land_range). */
static int frames_in_flight_on(void)
{
    static int on = -1;
    if (on < 0) on = ps3_env_int("RSX_FRAMES_IN_FLIGHT", rc_be_frames_in_flight()) != 0;
    return on;
}

/* The fence ending each parity half's last batch (set at render_frame's end;
 * 0 before any), the last batch's, and the half the batch render_frame is
 * drawing writes (set at its start, s_d3d.vp_parity then). */
static gpu_fence s_batch_fence[2];
static gpu_fence s_last_batch_fence;
static u32 s_rf_par;

/* The half whose texture staging, readback buffers and per-draw windows the
 * batch uses (set with s_rf_par): s_rf_par with frames in flight, else always
 * half 0. Without them the GPU is drained at each batch's start and the last
 * batch's write-back copies are stored before anything is written again
 * (render_frame, wb_store_done), so one of each does, as before 2026-11-06,
 * and the second half's are never made: Demon's Souls kept ~40 MB of RAM and
 * ~8 MB of video memory that way on the D3D12 route, measured while its
 * frames in flight were off by default. What is not memory (the write-back
 * queues, the fences, the post passes' few descriptors) stays per parity
 * half. */
static u32 s_rf_buf;

/* Has the GPU finished half par's last batch? Does not wait. */
static int batch_done(u32 par)
{
    return gpu_fence_completed(s_rc_dev) >= s_batch_fence[par];
}

/* Until the GPU has finished half par's last batch (2 s at most, as
 * frame_slot_wait). */
static void batch_wait(u32 par)
{
    if (batch_done(par)) return;
    const double t0 = perf_now();
    const int late = fg_wait_gpu(s_batch_fence[par], 2000);
    rc_wait_note(RC_WAIT_GPU, t0);
    if (late)
        printf("[rsx] batch wait STUCK 2s: want %llu got %llu removed=0x%08lX\n",
               (unsigned long long)s_batch_fence[par],
               (unsigned long long)gpu_fence_completed(s_rc_dev), (unsigned long)gpu_lost(s_rc_dev));
}

/* The last batch's write-back copies, landed in guest memory early, before
 * the pre-pass reads what they write (rsxc_writeback.inc): a target's before
 * it is dropped, and those landing in [addr, addr + len) before a target's
 * first upload or a texture's reads that memory. Each waits for the last
 * batch first, if it has queued copies that apply. FIFO thread (render_frame's
 * pre-pass). */
static void wb_land_target(int slot);
static void wb_land_range(u32 addr, u64 len);

/* RSX_HANG_GPU_AT_FRAME=<n> (a test): the first indexed draw of the n-th
 * batch is drawn over and over, about 4G vertices in all, so the GPU takes
 * far longer than Windows' 2 s and the driver resets it, as it does for a
 * GPU that hangs; then the breadcrumbs show what they say of a real hang (a
 * removed device, as RSX_LOSE_DEVICE_AT_FRAME makes, has no command
 * history). It resets the adapter: run it on a GPU no display needs
 * (CELLMARK_IGPU=1). Read once. */
static UINT hang_test_instances(u32 index_count)
{
    static int at = -1, fired = 0;
    if (at < 0) {
        const char* e = getenv("RSX_HANG_GPU_AT_FRAME");
        at = e ? atoi(e) : 0;
    }
    if (at <= 0 || fired || s_rf_serial < (u32)at) return 1;
    fired = 1;
    const UINT n = 0xFFFFFFFFu / (index_count ? index_count : 1u);
    fprintf(stderr, "[D3D12] RSX_HANG_GPU_AT_FRAME: a draw %u times over in batch %u%c", n, s_rf_serial, 10);
    return n;
}

/* RSX_LOSE_DEVICE_AT_FRAME=<n> (a test): the device is removed on purpose
 * (the instance file's rc_be_lose_device: on D3D12, RemoveDevice) at
 * the n-th frame, as a driver reset would lose it, to see what follows: the
 * log line, the host's dialog. Read once. */
static void lose_device_test(void)
{
    static int at = -1, frames = 0;
    if (at < 0) {
        const char* e = getenv("RSX_LOSE_DEVICE_AT_FRAME");
        at = e ? atoi(e) : 0;
    }
    if (at <= 0 || ++frames != at) return;
    rc_be_lose_device(s_rc_dev, frames);
}

/* The end of a frame: a point on the timeline for its slot, the swap chain's
 * next buffer, and a wait (2 s at most) until the GPU is done with that
 * buffer's slot's use before this frame. When the buffer does not change
 * (RSX_PRESENT=0 presents nothing) that is the frame before, which may still
 * be running with frames in flight (RSX_FRAMES_IN_FLIGHT; without them
 * render_frame's opening wait_for_gpu has seen it through). The GPU runs this
 * frame while the next batch records. The batch's vertices go to the other
 * parity half, and frame_cmd_begin waits for the slot before its recorder is
 * reset. */
/* The GPU's own time for a problem report: while g_rsx_gpu_times_want is set the
 * backend's timestamps are on (gpu_times_on), and the totals so far go to
 * the waits set (gpu_busy_ns, gpu_busy_n), as with RSX_GPU_TIMES. Normal play
 * pays nothing. Then RSX_GPU_TIMES=1 or 2 (gpu/gpu_times.h): every 600 batches (render_frame
 * calls), the GPU's own time from the backend's timestamps, a game frame
 * (the title's flips that drew: s_pc_flip_render) or, with no flips (a
 * replay), a batch. The stamps are read a few batches late, so a window is
 * the one before, shifted:
 *   [gpu-times] 300 frames: gpu 0.612 ms a frame (600 batches, 1200 recordings)
 *   [gpu-times] 600 batches: gpu 0.306 ms a batch (600 recordings) */
static void gpu_times_note(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_GPU_TIMES", 0));
    const int want = g_rsx_gpu_times_want != 0;
    static int had;
    if (want != had) {
        gpu_times_on(s_rc_dev, want);
        had = want;
    }
    if (want || on > 0) {
        u64 gn = 0;
        const u64 gns = gpu_gpu_ns(s_rc_dev, &gn);
        rsx_waits* const w = rc_waits_mine();
        w->gpu_busy_ns = gns;
        w->gpu_busy_n = gn;
    }
    if (on <= 0) return;
    static u32 batches, flips0;
    static u64 ns0, n0;
    if (++batches < 600) return;
    u64 n = 0;
    const u64 ns = gpu_gpu_ns(s_rc_dev, &n);
    const u32 flips = s_pc_flip_render - flips0;
    if (n > n0 && flips)
        printf("[gpu-times] %u frames: gpu %.3f ms a frame (%u batches, %llu recordings)\n", flips,
               1e-6 * (double)(ns - ns0) / flips, batches, (unsigned long long)(n - n0));
    else if (n > n0)
        printf("[gpu-times] %u batches: gpu %.3f ms a batch (%llu recordings)\n", batches,
               1e-6 * (double)(ns - ns0) / batches, (unsigned long long)(n - n0));
    ns0 = ns;
    n0 = n;
    flips0 = s_pc_flip_render;
    batches = 0;
}

static void move_to_next_frame(void)
{
    const u32 prev = s_d3d.frame_index;
    const gpu_fence mine = gpu_signal(s_rc_dev);
    gpu_times_note();

    rc_acquire();   /* (step VC1: the image, and the slot it falls in) */

    lose_device_test();
    frame_slot_wait(s_d3d.frame_index);
    s_rc_frame_fence[prev] = mine;
    rsx_waits* const w = rc_waits_mine();
    w->batches++;
    w->measured = 1;
}
