/* ---------------------------------------------------------------------------
 * RSX frame capture ("rsxcap") -- a purpose-built GPU debugger. RSX_CAP=start
 * [:count[:stride]] snapshots whole frames to <RSX_CAP_DIR>/frame_NN/: a text
 * manifest of every op (in submission order, with full surface/shader/texture
 * state) plus a BMP of the backbuffer and every offscreen colour RT used that
 * frame. One frame, captured atomically -- no cross-frame guessing.
 * -----------------------------------------------------------------------*/

/* Shared 24-bit BMP writer for readbacks. R8G8B8A8_UNORM straight; the half/
 * float RT formats are |v|-tonemapped so signed/HDR data is visible. */
static void cap_write_bmp(const char* path, const void* mapped, u32 w, u32 h,
                          u32 pitch, gpu_format fmt)
{
    FILE* f = fopen(path, "wb");
    if (!f) return;
    u32 rowb = (w * 3 + 3) & ~3u, datasz = rowb * h;
    u8 hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54; *(u32*)(hdr+14) = 40;
    *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
    *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
    fwrite(hdr, 1, 54, f);
    u8* line = (u8*)malloc(rowb);
    if (line) for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
        const u8* srow = (const u8*)mapped + (u64)y * pitch;
        memset(line, 0, rowb);
        for (u32 x = 0; x < w; x++) {
            float rv, gv, bv;
            if (fmt == GPU_FORMAT_R16G16B16A16_FLOAT) {
                const u16* hp = (const u16*)(srow + (u64)x * 8);
                float v[3];
                for (int c = 0; c < 3; c++) {
                    u16 hv = hp[c]; u32 s = (hv>>15)&1, e = (hv>>10)&0x1F, m = hv&0x3FF; float fv;
                    if (e == 0) fv = (float)m / 16777216.0f;
                    else { u32 fb = (s<<31)|((e-15+127)<<23)|(m<<13); memcpy(&fv,&fb,4); }
                    v[c] = fv;
                }
                rv = v[0]; gv = v[1]; bv = v[2];
            } else if (fmt == GPU_FORMAT_R32G32B32A32_FLOAT) {
                const float* fp = (const float*)(srow + (u64)x * 16);
                rv = fp[0]; gv = fp[1]; bv = fp[2];
            } else {
                const u8* p = srow + (u64)x * 4;
                rv = p[0]/255.0f; gv = p[1]/255.0f; bv = p[2]/255.0f;
            }
            float ar = rv<0?-rv:rv, ag = gv<0?-gv:gv, ab = bv<0?-bv:bv;
            if (ar>1) ar=1; if (ag>1) ag=1; if (ab>1) ab=1;
            line[x*3+0] = (u8)(ab*255.0f);
            line[x*3+1] = (u8)(ag*255.0f);
            line[x*3+2] = (u8)(ar*255.0f);
        }
        fwrite(line, 1, rowb, f);
    }
    free(line);
    fclose(f);
}

/* Copy one GPU resource into a fresh readback buffer and write it as a BMP.
 * Self-contained: waits, resets the frame command list, copies, executes,
 * waits, maps. `prior` is the resource's current tracked state (restored after
 * the copy so the caller's state tracking stays valid). */
/* RSX_HDR_SNAP's file (see HDR output): an "HDRP w h" line, then the RGBA
 * halves (FP16 scRGB), or with HDR10 an "HDRQ w h" line, then the
 * R10G10B10A2 words (PQ, BT.2020); and a line with the brightest value and
 * the share of pixels above paper white (HDR10's decoded to scRGB first). */
static float half_value(u16 v)
{
    const u32 sg = (u32)(v >> 15) << 31, e = (v >> 10) & 0x1Fu, m = v & 0x3FFu;
    if (!e) { const float f = (float)m / 16777216.0f; return sg ? -f : f; }
    const u32 x = e == 31 ? sg | 0x7F800000u | (m << 13) : sg | ((e + 112u) << 23) | (m << 13);
    float f;
    memcpy(&f, &x, 4);
    return f;
}
static int s_cap_raw;
static void cap_write_raw(const char* path, const void* mapped, u32 w, u32 h, u32 pitch, gpu_format fmt)
{
    const int pq = fmt == GPU_FORMAT_R10G10B10A2_UNORM;
    FILE* f = fopen(path, "wb");
    if (f) {
        fprintf(f, "%s %u %u\n", pq ? "HDRQ" : "HDRP", w, h);
        for (u32 y = 0; y < h; y++) fwrite((const u8*)mapped + (u64)y * pitch, pq ? 4 : 8, w, f);
        fclose(f);
    }
    const float white = hdr_white_nits() / hdr_unit_nits();
    float top = 0.0f;
    u64 over = 0;
    for (u32 y = 0; y < h; y++) {
        const u16* row = (const u16*)((const u8*)mapped + (u64)y * pitch);
        const u32* row_q = (const u32*)(const void*)row;
        for (u32 x = 0; x < w; x++) {
            float m = 0.0f, q[3];
            if (pq) {
                const float e[3] = {(float)(row_q[x] & 0x3FFu) / 1023.0f, (float)((row_q[x] >> 10) & 0x3FFu) / 1023.0f,
                                    (float)((row_q[x] >> 20) & 0x3FFu) / 1023.0f};
                hdr_pq_decode(e, hdr_unit_nits(), q);
            }
            for (int c = 0; c < 3; c++) { const float v = pq ? q[c] : half_value(row[x * 4 + c]); if (v > m) m = v; }
            if (m > top) top = m;
            over += m > white * 1.01f;
        }
    }
    printf("[D3D12] HDR snap %s: %ux%u, paper white %.3f (%.0f nits), brightest %.3f (%.0f nits), "
           "%.3f%% of pixels above paper white\n", path, w, h, white, white * 80.0f, top, top * 80.0f,
           100.0 * (double)over / ((double)w * h));
}

/* (Step C6: tex is the GPU layer's handle of the resource; the readback
 * buffer is gpu_buffer_create's, today's committed READBACK buffer in
 * COPY_DEST, and the barriers and the copy are on the recorder begun here.) */
static void cap_readback_write(gpu_texture tex, u32 w, u32 h, gpu_format fmt,
                               gpu_state prior, u32 fi, const char* path)
{
    if (!GPU_VALID(tex) || !w || !h) return;
    u32 bpp = (fmt == GPU_FORMAT_R16G16B16A16_FLOAT) ? 8 :
              (fmt == GPU_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
    u32 pitch = (w * bpp + 255) & ~255u;

    gpu_buffer rb = {0};
    if (!rc_buf_make((u64)pitch * h, 0, GPU_MEM_READBACK, &rb, NULL))
        return;

    wait_for_gpu();
    frame_cmd_begin(fi);

    if (prior != GPU_STATE_COPY_SOURCE)
        gpu_cmd_barrier(s_rc_cmd, tex, prior, GPU_STATE_COPY_SOURCE);

    gpu_footprint fp;
    memset(&fp, 0, sizeof fp);
    fp.format = fmt;
    fp.width = w; fp.height = h; fp.depth = 1; fp.row_pitch = pitch;
    gpu_cmd_copy_tex_to_buf(s_rc_cmd, rb, &fp, tex, 0, NULL);
        /* TEXUP_DBG=1: texture uploads per second. A cache that misses every
         * draw re-uploads megabytes per frame, which is the kind of GPU work
         * that trips a 2-second TDR while looking like nothing in a draw count. */
        { static int td = -1; PS3_KNOB(td, getenv("TEXUP_DBG") ? 1 : 0);
          if (td) { static long long n = 0, bytes = 0; static clock_t t0 = 0;
              n++; bytes += (long long)pitch * h;
              const clock_t now = clock();
              if (!t0) t0 = now;
              if (now - t0 >= CLOCKS_PER_SEC) {
                  fprintf(stderr, "[TEXUP] %lld uploads/s, %.1f MB/s\n",
                          n, bytes / 1048576.0);
                  n = 0; bytes = 0; t0 = now; } } }

    if (prior != GPU_STATE_COPY_SOURCE)
        gpu_cmd_barrier(s_rc_cmd, tex, GPU_STATE_COPY_SOURCE, prior);

    frame_cmd_submit();
    wait_for_gpu();

    void* mp = gpu_buffer_map(s_rc_dev, rb, 0, (u64)pitch * h);   /* Map(0, {0, n}) */
    if (mp) {
        if (s_cap_raw) cap_write_raw(path, mp, w, h, pitch, fmt);
        else cap_write_bmp(path, mp, w, h, pitch, fmt);
        gpu_buffer_unmap(s_rc_dev, rb, 0, 0);   /* Unmap(0, {0, 0}) */
    }
    gpu_buffer_destroy(s_rc_dev, rb, 0);   /* the GPU is idle */
}

static void rsx_capture_frame(u32 fi, u32 ndraws, u32 capidx)
{
    char dir[300]; const char* base = getenv("RSX_CAP_DIR");
    if (!base || !*base) base = "rsxcap";
    CreateDirectoryA(base, NULL);
    snprintf(dir, sizeof dir, "%s/frame_%02u", base, capidx);
    CreateDirectoryA(dir, NULL);
    char path[512];

    /* Manifest: every op in submission order with full state. */
    snprintf(path, sizeof path, "%s/manifest.txt", dir);
    FILE* mf = fopen(path, "w");
    if (mf) {
        fprintf(mf, "frame_count=%llu draws=%u backbuffer=%ux%u\n",
                (unsigned long long)s_d3d.frame_count, ndraws, s_d3d.width, s_d3d.height);
        for (int i = 0; i < MAX_OFF_RTS; i++)
            if (GPU_VALID(s_d3d.off_rt[i].tex) && s_d3d.off_rt[i].used)
                fprintf(mf, "offrt[%d] off=0x%08X %ux%u dxgi=%u\n", i, s_d3d.off_rt[i].off,
                        s_d3d.off_rt[i].w, s_d3d.off_rt[i].h, s_d3d.off_rt[i].dxgi);
        fprintf(mf, "--- ops ---\n");
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &s_d3d.draws[d];
            if (r->is_clear)
                fprintf(mf, "op%03u CLEAR rt=0x%08X mrt=0x%X/0x%X/0x%X cc=(%.3f,%.3f,%.3f,%.3f) "
                            "mask=0x%X z=%.3f ct=0x%X zeta=0x%08X\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->cc[0], r->cc[1], r->cc[2], r->cc[3],
                        r->clr_flags, r->clr_z, r->ctgt, r->zeta);
            else {
                fprintf(mf, "op%03u DRAW  rt=0x%08X mrt=0x%X/0x%X/0x%X vp=%u,%u,%ux%u fp=0x%08X vs=%d "
                            "n=%u cmask=%X blend=%d bk=0x%X t0=0x%08X t1=0x%08X t2=0x%08X t3=0x%08X "
                            "ct=0x%X z=0x%08X zf=%u depth=0x%X cull=%u\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->vp_x, r->vp_y, r->vp_w, r->vp_h,
                        r->fp_addr, r->vs_idx, r->vertex_count, r->cmask, r->blend, r->blend_key,
                        r->tex[0].raw, r->tex[1].raw, r->tex[2].raw, r->tex[3].raw,
                        r->ctgt, r->zeta, r->zfmt, r->depth, r->cull);
                for (int u = 0; u < RSX_FP_UNITS; u++)
                    if (r->tex[u].set)
                        fprintf(mf, "      t%d off=0x%08X fmt=0x%02X (%s%s) %ux%u remap=0x%04X\n", u,
                                r->tex[u].off, r->tex[u].fmt,
                                (r->tex[u].fmt & 0x20) ? "LN" : "SZ",
                                (r->tex[u].fmt & 0x40) ? ",NR" : "",
                                r->tex[u].w, r->tex[u].h, r->tex[u].ctrl1 & 0xFFFF);
            }
        }
        /* Per-draw VP constant banks for the first few offscreen-RT geometry
         * draws: c[0..3] is the projection row-major for most CG VPs; also scan
         * for the largest non-zero slot so a mis-placed MVP is obvious. A draw's
         * bank is its vcb_slot (banks are numbered as written, and VP_CB_REUSE
         * shares them; it was the slot at the draw's index, which a draw that
         * shared one never wrote); parity is post-^1 here (capture is after the
         * frame's vp_parity flip), so read the other half. */
        if (s_rc_vpcb.n) {
            u32 par = (u32)(s_d3d.vp_parity ^ 1);
            fprintf(mf, "--- vp constants (first offscreen geometry draws) ---\n");
            int shown = 0;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS && shown < 4; d++) {
                const D3D12DrawRecord* r = &s_d3d.draws[d];
                if (r->is_clear || !r->rt_off) continue;
                const float* c = (const float*)vpcb_ptr(vpcb_has(r->vcb_slot) ? r->vcb_slot : 0, par);
                int last_nz = -1; float maxabs = 0.0f;
                for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++) {
                    float a = c[i] < 0 ? -c[i] : c[i];
                    if (a > 1e-9f) last_nz = i;
                    if (a > maxabs) maxabs = a;
                }
                fprintf(mf, "op%03u vs=%d lastNZslot=%d maxabs=%.3f\n",
                        d, r->vs_idx, last_nz / 4, maxabs);
                if (shown == 0) {   /* full non-zero slot dump for the 1st draw */
                    for (int s = 0; s <= last_nz / 4; s++) {
                        const float* v = c + s * 4;
                        if ((v[0]||v[1]||v[2]||v[3]))
                            fprintf(mf, "   c[%3d] = %9.4f %9.4f %9.4f %9.4f\n",
                                    s, v[0], v[1], v[2], v[3]);
                    }
                }
                shown++;
            }
        }
        fclose(mf);
    }

    /* Backbuffer (in PRESENT state at capture time) + every used offscreen RT.
     * (Step C6: their handles, s_rc_rt_tex[fi] and r->tex.) */
    snprintf(path, sizeof path, "%s/backbuffer.bmp", dir);
    cap_readback_write(s_rc_rt_tex[fi], s_d3d.host_w, s_d3d.host_h,
                       GPU_FORMAT_R8G8B8A8_UNORM, GPU_STATE_PRESENT, fi, path);
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!GPU_VALID(r->tex) || !r->used) continue;
        snprintf(path, sizeof path, "%s/rt_%08X.bmp", dir, r->off);
        cap_readback_write(r->tex, r->hw, r->hh, r->dxgi, r->st, fi, path);
    }
    printf("[RSXCAP] frame %llu -> %s (%u ops)\n",
           (unsigned long long)s_d3d.frame_count, dir, ndraws);
}

/* Decompile the captured RSX vertex program to HLSL and build the VP PSO
 * (decompiled VS + atlas alpha-test PS). One-shot per program. */
static void compile_vp(void)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st || st->vp_ucode_bytes < 16 || !GPU_VALID(s_d3d.vp_layout)) return;

    static char hlsl[64 * 1024];
    int ni = rsx_vp_decompile(st->vp_ucode, st->vp_ucode_bytes, hlsl, sizeof hlsl);
    /* Does this VP read vp_c[0..3]? Gates the garbage-projection fallback:
     * programs keeping their MVP elsewhere (gcm/cube: c[256..259]) must not
     * have c[0..3] stomped nor the viewport z-lane overridden. */
    s_d3d.vp_uses_c03 = (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
                         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    if (ni <= 0) { printf("[VP] decompile failed (%d)\n", ni); s_d3d.vp_compiled_bytes = st->vp_ucode_bytes; return; }
    if (getenv("VP_DUMP")) {
        FILE* vf = fopen("vp_dump.hlsl", "w");
        if (vf) { fwrite(hlsl, 1, strlen(hlsl), vf); fclose(vf);
                  printf("[VP] dumped vp_dump.hlsl (%d instrs)\n", ni); }
        printf("[VPRAW] first 3 instrs (%u ucode bytes):\n", st->vp_ucode_bytes);
        for (u32 _q = 0; _q < 48 && _q < st->vp_ucode_bytes; _q += 16)
            printf("[VPRAW]  d0=%02X%02X%02X%02X d1=%02X%02X%02X%02X d2=%02X%02X%02X%02X d3=%02X%02X%02X%02X\n",
                st->vp_ucode[_q+0],st->vp_ucode[_q+1],st->vp_ucode[_q+2],st->vp_ucode[_q+3],
                st->vp_ucode[_q+4],st->vp_ucode[_q+5],st->vp_ucode[_q+6],st->vp_ucode[_q+7],
                st->vp_ucode[_q+8],st->vp_ucode[_q+9],st->vp_ucode[_q+10],st->vp_ucode[_q+11],
                st->vp_ucode[_q+12],st->vp_ucode[_q+13],st->vp_ucode[_q+14],st->vp_ucode[_q+15]);
    }

    /* Pixel shader mirrors dbgfont's FP: sample the atlas coverage at TEXCOORD0
     * (VP output o[7]), alpha-test at 0.5, output the vertex color (o[1]). */
    static const char ps[] =
        "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
        "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
        "float4 main(PSIn i):SV_TARGET{ float cov = tex.Sample(smp, i.t0.xy).r;\n"
        "  if (cov <= 0.5) discard; return float4(i.col0.rgb, 1); }\n";

    gpu_shader vb = sc_shader(GPU_SC_VS, hlsl, strlen(hlsl), "vp", NULL, GPU_SC_NO_CACHE);
    if (!GPU_VALID(vb)) { printf("[VP] VS compile FAIL: %s\n", sc_msg("?")); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }
    gpu_shader pb = sc_shader(GPU_SC_PS, ps, sizeof(ps)-1, "vpps", NULL, GPU_SC_NO_CACHE);
    if (!GPU_VALID(pb)) { printf("[VP] PS compile FAIL: %s\n", sc_msg("?")); sc_shader_drop(&vb); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }

    /* The decompiled VS declares inputs a0:ATTR0 .. a15:ATTR15 and the HLSL
     * compiler keeps whichever the program body reads. D3D12 requires EVERY VS
     * input to have a matching input-layout element (by semantic name+index),
     * so declare all 16 ATTR slots. (The old single "POSITION" element matched
     * NO VS input once the decompiler switched to ATTR semantics -> PSO failed
     * with E_INVALIDARG for every VP, blanking cellmark's text and vkcube.)
     * The VP path uploads only attrib0 to vp_vb (one float4/vertex), so every
     * slot reads that same float4 at offset 0; attributes other than position
     * therefore alias attrib0 for now (colours/uv wrong until the VP path
     * uploads multiple attributes), but geometry is correct and the PSO is
     * valid. The pipeline is the GPU layer's (step C3b). */
    gpu_pipeline_desc pd;
    memset(&pd, 0, sizeof pd);   /* zeroed whole: the GPU layer names the pipeline by its bytes */
    pd.layout = s_d3d.vp_layout;
    pd.vs = vb;
    pd.ps = pb;
    pd.vertex.count = 16;
    pd.vertex.stride = 256;
    for (int _e = 0; _e < 16; _e++) {
        strcpy(pd.vertex.attr[_e].semantic, "ATTR");
        pd.vertex.attr[_e].semantic_index = (u32)_e;
        pd.vertex.attr[_e].format = GPU_FORMAT_R32G32B32A32_FLOAT;
        /* 256-byte generic VP vertex: every ATTRi is a float4 slot at i*16
         * (read_vp_vertex converts each enabled RSX attrib by type; disabled
         * slots hold (0,0,0,1)). Covers tiny3d (a0/a3/a8), SDK gcm samples
         * (a0/a1/a2), dbgfont -- no aliasing. */
        pd.vertex.attr[_e].offset = (u32)(_e * 16);
    }
    pd.cull = GPU_CULL_NONE;
    pd.blend.write_mask = GPU_WRITE_ALL;
    pd.sample_mask = UINT_MAX;
    pd.topology_type = GPU_TOPOLOGY_TYPE_TRIANGLE;
    /* Strip draws (vf_strip_native) cut at 0xFFFFFFFF; list draws never hold it. */
    pd.strip_cut = GPU_STRIP_CUT_FFFFFFFF;
    pd.nrt = 1; pd.rt_format[0] = GPU_FORMAT_R8G8B8A8_UNORM;
    pd.ds_format = rc_ds_format();   /* (step V5) */
    /* Depth test ON (LESS_EQUAL, matching the guest's rsxtiny_DepthTestFunc 515 /
     * CELL_GCM_LEQUAL). Without it the cube's faces drew in submission order and
     * back faces overwrote the front -> you saw through the near face to the
     * darker interior. The depth buffer is bound + cleared to 1.0 each frame. */
    pd.depth_test = 1;
    pd.depth_write = 1;
    pd.depth_func = GPU_CMP_LESS_EQUAL;
    pd.samples = 1;
    s_d3d.pipeline_state_vp = rc_pipeline(&pd, NULL);
    HRESULT hr = s_d3d.pipeline_state_vp.v ? S_OK : E_FAIL;

    /* Second PSO: same VS but a COLOUR-only PS (no texture sample, no alpha
     * discard) for untextured 3D geometry (vkcube's cube). The atlas PS above
     * samples a texture and discards where coverage<=0.5, which blanks any draw
     * with no atlas bound. */
    {
        static const char ps_col[] =
            "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
            "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
            "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
            "float4 main(PSIn i):SV_TARGET{ return float4(i.col0.rgb, 1); }\n";
        gpu_shader pcb = sc_shader(GPU_SC_PS, ps_col, sizeof(ps_col)-1, "vppsc", NULL, GPU_SC_NO_CACHE);
        if (GPU_VALID(pcb)) {
            pd.ps = pcb;
            s_d3d.pipeline_state_vp_color = rc_pipeline(&pd, NULL);
            printf(s_d3d.pipeline_state_vp_color.v ? "[VP] colour pipeline ready\n"
                                                   : "[VP] colour PSO FAIL (0x%08lX)\n", (long)E_FAIL);
            sc_shader_drop(&pcb);
        }
    }
    /* Keep the VS for guest-FP PSO builds (vp_get_fp_pso); bump the
     * generation so cached FP PSOs built against the old VS are rebuilt. The
     * old one is freed: its pipelines keep working, and none is being made
     * from it (the pipeline workers run inside psj_finish only). */
    sc_shader_drop(&s_d3d.vp_vs_shader);
    s_d3d.vp_vs_shader = vb;
    s_d3d.vp_gen++;
    sc_shader_drop(&pb);
    s_d3d.vp_compiled_bytes = st->vp_ucode_bytes;
    if (SUCCEEDED(hr)) { s_d3d.vp_ready = 1; printf("[VP] pipeline ready (%d instrs)\n", ni); }
    else {
        printf("[VP] PSO creation FAIL (0x%08lX)\n", hr);
        /* (Today's drain of the debug layer's message queue is not copied
         * (step C6; call map G16): the debug layer is never on here, so the
         * device has no info queue and it printed nothing.) */
    }
}

