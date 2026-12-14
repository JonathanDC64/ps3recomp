/*
 * ps3recomp - the portable renderer's GPU layer: the Vulkan backend on a Vulkan 1.1 device
 *
 * The backend records with Vulkan 1.3's calls: dynamic rendering,
 * synchronization2, extended dynamic state, the *2 copies, maintenance4.
 * A 1.1 device has none of them. gpu_vk_legacy_install replaces those
 * entries of the device's volk table with functions made of 1.1 calls (and
 * of the extensions such a device has: timeline semaphores, host query
 * reset), so the recorders stay as they are:
 *
 *   - barriers and submits: synchronization2's structures turned into sync1's;
 *   - the copies: the 1.0 calls, with the regions converted;
 *   - rendering: a VkRenderPass and a VkFramebuffer from a cache;
 *   - pipelines: a render pass compatible with the rendering formats, and
 *     the states 1.1 cannot make dynamic (topology, primitive restart,
 *     depth write) fixed in a variant, made at the first draw that needs it.
 *
 * One device per process: the layer's state is in statics. The recorders
 * call from several threads: the caches are under a mutex, and a command
 * buffer's own state (what a draw needs to pick its variant) is a slot in a
 * fixed table, found by the handle, that only its recorder touches.
 *
 * Built with PS3RECOMP_RSX_HAL and PS3RECOMP_RSX_HAL_VULKAN.
 */
#if defined(PS3RECOMP_RSX_HAL) && defined(PS3RECOMP_RSX_HAL_VULKAN)

#include "gpu_vk_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
#endif

/* ---------------------------------------------------------------------------
 * State
 * -------------------------------------------------------------------------*/

static struct VolkDeviceTable g_real;   /* the table as volk loaded it */
static VkDevice               g_dev;
static uint32_t               g_gs;     /* geometry shaders are on */
static int                    g_log;    /* PS3_PSO_LOG=1 */
static gpu_vk_mutex           g_lock;   /* the caches and maps */
static gpu_vk_mutex           g_vlock;  /* the pipeline variants (made under it) */
static uint32_t               g_nvar;   /* variants made at draw time */
static double                 g_var_ms;

/* What went wrong is said once per kind. */
static int g_said_rp, g_said_fb, g_said_var, g_said_undef, g_said_cb, g_said_vb2, g_said_mem;

static void say_once(int* flag, const char* what)
{
    if (*flag) return;
    *flag = 1;
    printf("[VK] 1.1: %s\n", what);
}

static double now_ms(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#endif
}

static void* dup_mem(const void* p, size_t n)
{
    void* d;
    if (!p || !n) return NULL;
    d = malloc(n);
    if (d) memcpy(d, p, n);
    return d;
}

/* A stack array when it is big enough, else a heap one (kept[] to free). */
static void* arr_take(void* stk, uint32_t cap, uint32_t n, size_t size, void** keep)
{
    if (n <= cap) return stk;
    *keep = malloc((size_t)n * size);
    return *keep;
}

/* ---- Handle maps: a handle to a few numbers (under g_lock) ---- */
#define MAP_BITS 12u
#define MAP_N    (1u << MAP_BITS)

typedef struct hnode {
    uint64_t      key, a, b;
    void*         p;
    uint32_t      c;
    struct hnode* next;
} hnode;

typedef struct hmap { hnode* b[MAP_N]; } hmap;

static hmap g_img;    /* image -> samples (a) */
static hmap g_view;   /* view -> format (a), image (b), c: a framebuffer holds it */
static hmap g_mod;    /* shader module -> records holding it (a), destroy deferred (b) */
static hmap g_rec;    /* pipeline handle (the first variant) -> record (p) */

static uint32_t hidx(uint64_t k)
{
    k *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(k >> (64u - MAP_BITS));
}

static hnode* map_find(hmap* m, uint64_t key)
{
    for (hnode* n = m->b[hidx(key)]; n; n = n->next)
        if (n->key == key) return n;
    return NULL;
}

static hnode* map_add(hmap* m, uint64_t key)
{
    hnode* n = map_find(m, key);
    if (n) return n;
    n = (hnode*)calloc(1, sizeof *n);
    if (!n) return NULL;
    n->key = key;
    n->next = m->b[hidx(key)];
    m->b[hidx(key)] = n;
    return n;
}

static void map_del(hmap* m, uint64_t key)
{
    for (hnode** pp = &m->b[hidx(key)]; *pp; pp = &(*pp)->next) {
        if ((*pp)->key == key) {
            hnode* n = *pp;
            *pp = n->next;
            free(n);
            return;
        }
    }
}

/* ---------------------------------------------------------------------------
 * Synchronization2 to synchronization1
 * -------------------------------------------------------------------------*/

static VkPipelineStageFlags stage1(VkPipelineStageFlags2 s)
{
    VkPipelineStageFlags r = (VkPipelineStageFlags)(s & 0xFFFFFFFFull);
    if (s & (VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT |
             VK_PIPELINE_STAGE_2_RESOLVE_BIT))
        r |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (s & (VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT))
        r |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (s & VK_PIPELINE_STAGE_2_PRE_RASTERIZATION_SHADERS_BIT) {
        r |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        if (g_gs) r |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
    }
    return r;
}

static VkAccessFlags access1(VkAccessFlags2 a)
{
    VkAccessFlags r = (VkAccessFlags)(a & 0xFFFFFFFFull);
    if (a & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT)) r |= VK_ACCESS_SHADER_READ_BIT;
    if (a & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT) r |= VK_ACCESS_SHADER_WRITE_BIT;
    return r;
}

static void legacy_barrier2(VkCommandBuffer cb, const VkDependencyInfo* di)
{
    VkMemoryBarrier m_stk[4];
    VkBufferMemoryBarrier b_stk[GPU_VK_MAX_PENDING];
    VkImageMemoryBarrier i_stk[GPU_VK_MAX_PENDING];
    void* keep[3] = {NULL, NULL, NULL};
    VkMemoryBarrier* m = (VkMemoryBarrier*)arr_take(m_stk, 4, di->memoryBarrierCount, sizeof *m, &keep[0]);
    VkBufferMemoryBarrier* b =
        (VkBufferMemoryBarrier*)arr_take(b_stk, GPU_VK_MAX_PENDING, di->bufferMemoryBarrierCount, sizeof *b, &keep[1]);
    VkImageMemoryBarrier* im =
        (VkImageMemoryBarrier*)arr_take(i_stk, GPU_VK_MAX_PENDING, di->imageMemoryBarrierCount, sizeof *im, &keep[2]);
    VkPipelineStageFlags src = 0, dst = 0;
    if (!m || !b || !im) goto done;
    for (uint32_t i = 0; i < di->memoryBarrierCount; i++) {
        const VkMemoryBarrier2* s = &di->pMemoryBarriers[i];
        memset(&m[i], 0, sizeof m[i]);
        m[i].sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        m[i].srcAccessMask = access1(s->srcAccessMask);
        m[i].dstAccessMask = access1(s->dstAccessMask);
        src |= stage1(s->srcStageMask);
        dst |= stage1(s->dstStageMask);
    }
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount; i++) {
        const VkBufferMemoryBarrier2* s = &di->pBufferMemoryBarriers[i];
        memset(&b[i], 0, sizeof b[i]);
        b[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        b[i].srcAccessMask = access1(s->srcAccessMask);
        b[i].dstAccessMask = access1(s->dstAccessMask);
        b[i].srcQueueFamilyIndex = s->srcQueueFamilyIndex;
        b[i].dstQueueFamilyIndex = s->dstQueueFamilyIndex;
        b[i].buffer = s->buffer;
        b[i].offset = s->offset;
        b[i].size = s->size;
        src |= stage1(s->srcStageMask);
        dst |= stage1(s->dstStageMask);
    }
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++) {
        const VkImageMemoryBarrier2* s = &di->pImageMemoryBarriers[i];
        memset(&im[i], 0, sizeof im[i]);
        im[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        im[i].srcAccessMask = access1(s->srcAccessMask);
        im[i].dstAccessMask = access1(s->dstAccessMask);
        im[i].oldLayout = s->oldLayout;
        im[i].newLayout = s->newLayout;
        im[i].srcQueueFamilyIndex = s->srcQueueFamilyIndex;
        im[i].dstQueueFamilyIndex = s->dstQueueFamilyIndex;
        im[i].image = s->image;
        im[i].subresourceRange = s->subresourceRange;
        src |= stage1(s->srcStageMask);
        dst |= stage1(s->dstStageMask);
    }
    /* An empty mask is not allowed in sync1: nothing to wait for / to block. */
    if (!src) src = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if (!dst) dst = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    g_real.vkCmdPipelineBarrier(cb, src, dst, di->dependencyFlags, di->memoryBarrierCount, m,
                                di->bufferMemoryBarrierCount, b, di->imageMemoryBarrierCount, im);
done:
    for (int i = 0; i < 3; i++) free(keep[i]);
}

static void legacy_timestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 stage, VkQueryPool pool, uint32_t query)
{
    VkPipelineStageFlags s = stage1(stage);
    if (!s) s = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    g_real.vkCmdWriteTimestamp(cb, (VkPipelineStageFlagBits)s, pool, query);
}

/* Each submit on its own: its waits, command buffers and signals, with the
 * timeline values in a VkTimelineSemaphoreSubmitInfo (a binary semaphore's
 * value is ignored). A signal waits for the whole batch: sync1 has no stage
 * for it. The fence goes with the last one. */
static VkResult legacy_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2* si, VkFence fence)
{
    if (!n) return g_real.vkQueueSubmit(q, 0, NULL, fence);
    for (uint32_t k = 0; k < n; k++) {
        const VkSubmitInfo2* s = &si[k];
        VkSemaphore ws_stk[8], ss_stk[8];
        VkPipelineStageFlags wm_stk[8];
        uint64_t wv_stk[8], sv_stk[8];
        VkCommandBuffer cb_stk[8];
        void* keep[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
        VkSemaphore* ws = (VkSemaphore*)arr_take(ws_stk, 8, s->waitSemaphoreInfoCount, sizeof *ws, &keep[0]);
        VkPipelineStageFlags* wm =
            (VkPipelineStageFlags*)arr_take(wm_stk, 8, s->waitSemaphoreInfoCount, sizeof *wm, &keep[1]);
        uint64_t* wv = (uint64_t*)arr_take(wv_stk, 8, s->waitSemaphoreInfoCount, sizeof *wv, &keep[2]);
        VkCommandBuffer* cbs = (VkCommandBuffer*)arr_take(cb_stk, 8, s->commandBufferInfoCount, sizeof *cbs, &keep[3]);
        VkSemaphore* ss = (VkSemaphore*)arr_take(ss_stk, 8, s->signalSemaphoreInfoCount, sizeof *ss, &keep[4]);
        uint64_t* sv = (uint64_t*)arr_take(sv_stk, 8, s->signalSemaphoreInfoCount, sizeof *sv, &keep[5]);
        VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
        if (ws && wm && wv && cbs && ss && sv) {
            for (uint32_t i = 0; i < s->waitSemaphoreInfoCount; i++) {
                const VkSemaphoreSubmitInfo* w = &s->pWaitSemaphoreInfos[i];
                ws[i] = w->semaphore;
                wm[i] = stage1(w->stageMask);
                if (!wm[i]) wm[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                wv[i] = w->value;
            }
            for (uint32_t i = 0; i < s->commandBufferInfoCount; i++) cbs[i] = s->pCommandBufferInfos[i].commandBuffer;
            for (uint32_t i = 0; i < s->signalSemaphoreInfoCount; i++) {
                ss[i] = s->pSignalSemaphoreInfos[i].semaphore;
                sv[i] = s->pSignalSemaphoreInfos[i].value;
            }
            VkTimelineSemaphoreSubmitInfo ti;
            memset(&ti, 0, sizeof ti);
            ti.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            ti.waitSemaphoreValueCount = s->waitSemaphoreInfoCount;
            ti.pWaitSemaphoreValues = wv;
            ti.signalSemaphoreValueCount = s->signalSemaphoreInfoCount;
            ti.pSignalSemaphoreValues = sv;
            VkSubmitInfo si1;
            memset(&si1, 0, sizeof si1);
            si1.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si1.pNext = &ti;
            si1.waitSemaphoreCount = s->waitSemaphoreInfoCount;
            si1.pWaitSemaphores = ws;
            si1.pWaitDstStageMask = wm;
            si1.commandBufferCount = s->commandBufferInfoCount;
            si1.pCommandBuffers = cbs;
            si1.signalSemaphoreCount = s->signalSemaphoreInfoCount;
            si1.pSignalSemaphores = ss;
            r = g_real.vkQueueSubmit(q, 1, &si1, k + 1 == n ? fence : VK_NULL_HANDLE);
        }
        for (int i = 0; i < 6; i++) free(keep[i]);
        if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * The *2 copies and the rest of the small ones
 * -------------------------------------------------------------------------*/

static void legacy_copy_image2(VkCommandBuffer cb, const VkCopyImageInfo2* in)
{
    VkImageCopy stk[16];
    void* keep = NULL;
    VkImageCopy* r = (VkImageCopy*)arr_take(stk, 16, in->regionCount, sizeof *r, &keep);
    if (!r) return;
    for (uint32_t i = 0; i < in->regionCount; i++) {
        const VkImageCopy2* s = &in->pRegions[i];
        r[i].srcSubresource = s->srcSubresource;
        r[i].srcOffset = s->srcOffset;
        r[i].dstSubresource = s->dstSubresource;
        r[i].dstOffset = s->dstOffset;
        r[i].extent = s->extent;
    }
    g_real.vkCmdCopyImage(cb, in->srcImage, in->srcImageLayout, in->dstImage, in->dstImageLayout, in->regionCount, r);
    free(keep);
}

static void legacy_copy_buffer_to_image2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2* in)
{
    VkBufferImageCopy stk[16];
    void* keep = NULL;
    VkBufferImageCopy* r = (VkBufferImageCopy*)arr_take(stk, 16, in->regionCount, sizeof *r, &keep);
    if (!r) return;
    for (uint32_t i = 0; i < in->regionCount; i++) {
        const VkBufferImageCopy2* s = &in->pRegions[i];
        r[i].bufferOffset = s->bufferOffset;
        r[i].bufferRowLength = s->bufferRowLength;
        r[i].bufferImageHeight = s->bufferImageHeight;
        r[i].imageSubresource = s->imageSubresource;
        r[i].imageOffset = s->imageOffset;
        r[i].imageExtent = s->imageExtent;
    }
    g_real.vkCmdCopyBufferToImage(cb, in->srcBuffer, in->dstImage, in->dstImageLayout, in->regionCount, r);
    free(keep);
}

static void legacy_copy_image_to_buffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* in)
{
    VkBufferImageCopy stk[16];
    void* keep = NULL;
    VkBufferImageCopy* r = (VkBufferImageCopy*)arr_take(stk, 16, in->regionCount, sizeof *r, &keep);
    if (!r) return;
    for (uint32_t i = 0; i < in->regionCount; i++) {
        const VkBufferImageCopy2* s = &in->pRegions[i];
        r[i].bufferOffset = s->bufferOffset;
        r[i].bufferRowLength = s->bufferRowLength;
        r[i].bufferImageHeight = s->bufferImageHeight;
        r[i].imageSubresource = s->imageSubresource;
        r[i].imageOffset = s->imageOffset;
        r[i].imageExtent = s->imageExtent;
    }
    g_real.vkCmdCopyImageToBuffer(cb, in->srcImage, in->srcImageLayout, in->dstBuffer, in->regionCount, r);
    free(keep);
}

static void legacy_resolve_image2(VkCommandBuffer cb, const VkResolveImageInfo2* in)
{
    VkImageResolve stk[16];
    void* keep = NULL;
    VkImageResolve* r = (VkImageResolve*)arr_take(stk, 16, in->regionCount, sizeof *r, &keep);
    if (!r) return;
    for (uint32_t i = 0; i < in->regionCount; i++) {
        const VkImageResolve2* s = &in->pRegions[i];
        r[i].srcSubresource = s->srcSubresource;
        r[i].srcOffset = s->srcOffset;
        r[i].dstSubresource = s->dstSubresource;
        r[i].dstOffset = s->dstOffset;
        r[i].extent = s->extent;
    }
    g_real.vkCmdResolveImage(cb, in->srcImage, in->srcImageLayout, in->dstImage, in->dstImageLayout, in->regionCount, r);
    free(keep);
}

/* Vertex buffers 2 only adds sizes and strides. The backend gives no strides
 * (the pipeline has them); a size is a bound the buffer's own range keeps. */
static void legacy_bind_vertex_buffers2(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer* buffers,
                                        const VkDeviceSize* offsets, const VkDeviceSize* sizes,
                                        const VkDeviceSize* strides)
{
    (void)sizes;
    if (strides) say_once(&g_said_vb2, "vertex buffer strides are in the pipeline here; the given ones are ignored");
    g_real.vkCmdBindVertexBuffers(cb, first, count, buffers, offsets);
}

static VkResult legacy_wait_semaphores(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t timeout)
{
    return g_real.vkWaitSemaphoresKHR(d, wi, timeout);
}

static VkResult legacy_signal_semaphore(VkDevice d, const VkSemaphoreSignalInfo* si)
{
    return g_real.vkSignalSemaphoreKHR(d, si);
}

static VkResult legacy_semaphore_counter(VkDevice d, VkSemaphore s, uint64_t* v)
{
    return g_real.vkGetSemaphoreCounterValueKHR(d, s, v);
}

static void legacy_reset_query_pool(VkDevice d, VkQueryPool pool, uint32_t first, uint32_t count)
{
    if (g_real.vkResetQueryPoolEXT) g_real.vkResetQueryPoolEXT(d, pool, first, count);
}

/* maintenance4's question answered with a temporary image. */
static void legacy_image_mem_req(VkDevice d, const VkDeviceImageMemoryRequirements* ir, VkMemoryRequirements2* mr)
{
    VkImage im = VK_NULL_HANDLE;
    memset(&mr->memoryRequirements, 0, sizeof mr->memoryRequirements);
    if (g_real.vkCreateImage(d, ir->pCreateInfo, NULL, &im) != VK_SUCCESS) {
        say_once(&g_said_mem, "no temporary image for a memory size question");
        return;
    }
    g_real.vkGetImageMemoryRequirements(d, im, &mr->memoryRequirements);
    g_real.vkDestroyImage(d, im, NULL);
}

/* ---------------------------------------------------------------------------
 * Render passes and framebuffers
 * -------------------------------------------------------------------------*/

#define RP_COLORS 4u

typedef struct att_key {
    uint32_t format, samples, load, store, sload, sstore, layout;
} att_key;

typedef struct rp_key {
    uint32_t ncol, has_ds;
    att_key  col[RP_COLORS];   /* an unused slot is all zero */
    att_key  ds;
} rp_key;

/* What a framebuffer and a pipeline need of a pass: compatibility (formats, samples, slots). */
typedef struct cp_key {
    uint32_t ncol, has_ds;
    uint32_t col[RP_COLORS][2];
    uint32_t ds[2];
} cp_key;

typedef struct fb_key {
    cp_key   ck;
    uint64_t views[RP_COLORS + 1];
    uint32_t w, h;
} fb_key;

typedef struct rp_node {
    rp_key          key;
    VkRenderPass    pass;
    struct rp_node* next;
} rp_node;

typedef struct fb_node {
    fb_key          key;
    VkFramebuffer   fb;
    struct fb_node* next;
} fb_node;

#define RP_BUCKETS 256u
#define FB_BUCKETS 1024u
static rp_node* g_rp[RP_BUCKETS];
static fb_node* g_fb[FB_BUCKETS];

static uint32_t hash_bytes(const void* p, size_t n)
{
    const uint64_t h = gpu_vk_fnv(GPU_VK_FNV_BASIS, p, n);
    return (uint32_t)(h ^ (h >> 32));
}

static void cp_of(const rp_key* k, cp_key* c)
{
    memset(c, 0, sizeof *c);
    c->ncol = k->ncol;
    c->has_ds = k->has_ds;
    for (uint32_t i = 0; i < k->ncol; i++) {
        c->col[i][0] = k->col[i].format;
        c->col[i][1] = k->col[i].samples;
    }
    c->ds[0] = k->ds.format;
    c->ds[1] = k->ds.samples;
}

static VkRenderPass rp_make(const rp_key* k)
{
    VkAttachmentDescription ad[RP_COLORS + 1];
    VkAttachmentReference ref[RP_COLORS], dref;
    uint32_t na = 0;
    memset(ad, 0, sizeof ad);
    for (uint32_t i = 0; i < k->ncol; i++) {
        const att_key* a = &k->col[i];
        ref[i].attachment = VK_ATTACHMENT_UNUSED;
        ref[i].layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!a->format) continue;
        ad[na].format = (VkFormat)a->format;
        ad[na].samples = (VkSampleCountFlagBits)a->samples;
        ad[na].loadOp = (VkAttachmentLoadOp)a->load;
        ad[na].storeOp = (VkAttachmentStoreOp)a->store;
        ad[na].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ad[na].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ad[na].initialLayout = ad[na].finalLayout = (VkImageLayout)a->layout;
        ref[i].attachment = na;
        ref[i].layout = (VkImageLayout)a->layout;
        na++;
    }
    memset(&dref, 0, sizeof dref);
    dref.attachment = VK_ATTACHMENT_UNUSED;
    if (k->has_ds) {
        const att_key* a = &k->ds;
        ad[na].format = (VkFormat)a->format;
        ad[na].samples = (VkSampleCountFlagBits)a->samples;
        ad[na].loadOp = (VkAttachmentLoadOp)a->load;
        ad[na].storeOp = (VkAttachmentStoreOp)a->store;
        ad[na].stencilLoadOp = (VkAttachmentLoadOp)a->sload;
        ad[na].stencilStoreOp = (VkAttachmentStoreOp)a->sstore;
        ad[na].initialLayout = ad[na].finalLayout = (VkImageLayout)a->layout;
        dref.attachment = na;
        dref.layout = (VkImageLayout)a->layout;
        na++;
    }
    VkSubpassDescription sp;
    memset(&sp, 0, sizeof sp);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = k->ncol;
    sp.pColorAttachments = ref;
    sp.pDepthStencilAttachment = k->has_ds ? &dref : NULL;
    VkRenderPassCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    ci.attachmentCount = na;
    ci.pAttachments = ad;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    VkRenderPass p = VK_NULL_HANDLE;
    if (g_real.vkCreateRenderPass(g_dev, &ci, NULL, &p) != VK_SUCCESS) {
        say_once(&g_said_rp, "a render pass could not be made");
        return VK_NULL_HANDLE;
    }
    return p;
}

/* Under g_lock. */
static VkRenderPass rp_get(const rp_key* k)
{
    const uint32_t h = hash_bytes(k, sizeof *k) % RP_BUCKETS;
    for (rp_node* n = g_rp[h]; n; n = n->next)
        if (!memcmp(&n->key, k, sizeof *k)) return n->pass;
    const VkRenderPass p = rp_make(k);
    if (!p) return VK_NULL_HANDLE;
    rp_node* n = (rp_node*)calloc(1, sizeof *n);
    if (!n) {
        g_real.vkDestroyRenderPass(g_dev, p, NULL);
        return VK_NULL_HANDLE;
    }
    n->key = *k;
    n->pass = p;
    n->next = g_rp[h];
    g_rp[h] = n;
    return p;
}

/* Under g_lock. Any pass of the key's compatibility will do for the framebuffer. */
static VkFramebuffer fb_get(const fb_key* k, VkRenderPass pass, const VkImageView* views, uint32_t nviews)
{
    const uint32_t h = hash_bytes(k, sizeof *k) % FB_BUCKETS;
    for (fb_node* n = g_fb[h]; n; n = n->next)
        if (!memcmp(&n->key, k, sizeof *k)) return n->fb;
    VkFramebufferCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    ci.renderPass = pass;
    ci.attachmentCount = nviews;
    ci.pAttachments = views;
    ci.width = k->w;
    ci.height = k->h;
    ci.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (g_real.vkCreateFramebuffer(g_dev, &ci, NULL, &fb) != VK_SUCCESS) {
        say_once(&g_said_fb, "a framebuffer could not be made");
        return VK_NULL_HANDLE;
    }
    fb_node* n = (fb_node*)calloc(1, sizeof *n);
    if (!n) {
        g_real.vkDestroyFramebuffer(g_dev, fb, NULL);
        return VK_NULL_HANDLE;
    }
    n->key = *k;
    n->fb = fb;
    n->next = g_fb[h];
    g_fb[h] = n;
    for (uint32_t i = 0; i < nviews; i++) {
        hnode* v = map_find(&g_view, (uint64_t)views[i]);
        if (v) v->c = 1;
    }
    return fb;
}

/* Under g_lock: the framebuffers that hold a view go with it. */
static void fb_drop_view(VkImageView view)
{
    for (uint32_t h = 0; h < FB_BUCKETS; h++) {
        for (fb_node** pp = &g_fb[h]; *pp;) {
            fb_node* n = *pp;
            int hit = 0;
            for (uint32_t i = 0; i < RP_COLORS + 1; i++)
                if (n->key.views[i] == (uint64_t)view) hit = 1;
            if (hit) {
                *pp = n->next;
                g_real.vkDestroyFramebuffer(g_dev, n->fb, NULL);
                free(n);
            } else {
                pp = &n->next;
            }
        }
    }
}

/* ---------------------------------------------------------------------------
 * Pipelines and their variants
 * -------------------------------------------------------------------------*/

typedef struct variant {
    uint32_t   topo, restart, dw;
    VkPipeline p;   /* null: it could not be made (not tried again) */
} variant;

typedef struct vrec {
    VkPipeline                                 first;
    VkGraphicsPipelineCreateInfo               gi;   /* its pointers are to the copies below */
    VkPipelineShaderStageCreateInfo*           st;
    char**                                     names;
    VkSpecializationInfo**                     spec;
    VkVertexInputBindingDescription*           vib;
    VkVertexInputAttributeDescription*         via;
    VkPipelineVertexInputStateCreateInfo       vi;
    VkPipelineInputAssemblyStateCreateInfo     ia;
    VkPipelineTessellationStateCreateInfo      tess;
    VkPipelineViewportStateCreateInfo          vp;
    VkViewport*                                vps;
    VkRect2D*                                  scs;
    VkPipelineRasterizationStateCreateInfo     rs;
    VkPipelineMultisampleStateCreateInfo       ms;
    VkSampleMask*                              mask;
    VkPipelineDepthStencilStateCreateInfo      ds;
    VkPipelineColorBlendStateCreateInfo        cb;
    VkPipelineColorBlendAttachmentState*       cba;
    VkPipelineDynamicStateCreateInfo           dy;
    VkDynamicState*                            dys;
    uint32_t                                   dyn_topo, dyn_restart, dyn_dw, static_dw;
    VkPipelineCache                            cache;
    VkShaderModule*                            mods;
    variant*                                   var;
    uint32_t                                   nvar, capvar;
} vrec;

static int topo_is_list(uint32_t t)
{
    return t == VK_PRIMITIVE_TOPOLOGY_POINT_LIST || t == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
           t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || t == VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY ||
           t == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY || t == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
}

/* A shader module is kept while a record holds it. */
static void mod_ref(VkShaderModule m)
{
    gpu_vk_lock(&g_lock);
    hnode* n = map_add(&g_mod, (uint64_t)m);
    if (n) n->a++;
    gpu_vk_unlock(&g_lock);
}

static void mod_unref(VkShaderModule m)
{
    gpu_vk_lock(&g_lock);
    hnode* n = map_find(&g_mod, (uint64_t)m);
    if (n && n->a) n->a--;
    if (n && !n->a) {
        if (n->b) g_real.vkDestroyShaderModule(g_dev, m, NULL);
        map_del(&g_mod, (uint64_t)m);
    }
    gpu_vk_unlock(&g_lock);
}

static void rec_free(vrec* r)
{
    if (r->st) {
        for (uint32_t i = 0; i < r->gi.stageCount; i++) {
            if (r->names) free(r->names[i]);
            if (r->spec && r->spec[i]) {
                free((void*)r->spec[i]->pMapEntries);
                free((void*)r->spec[i]->pData);
                free(r->spec[i]);
            }
        }
    }
    free(r->names);
    free(r->spec);
    free(r->st);
    free(r->vib);
    free(r->via);
    free(r->vps);
    free(r->scs);
    free(r->mask);
    free(r->cba);
    free(r->dys);
    free(r->mods);
    free(r->var);
    free(r);
}

static const VkPipelineRenderingCreateInfo* rendering_info(const VkGraphicsPipelineCreateInfo* gi)
{
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)gi->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) return (const VkPipelineRenderingCreateInfo*)p;
    return NULL;
}

/* The pass a pipeline is made with: formats and samples per slot (the load
 * and store ops, layouts are the pass's own business). */
static VkRenderPass pipe_pass(const VkPipelineRenderingCreateInfo* ri, uint32_t samples)
{
    rp_key k;
    memset(&k, 0, sizeof k);
    k.ncol = ri->colorAttachmentCount > RP_COLORS ? RP_COLORS : ri->colorAttachmentCount;
    for (uint32_t i = 0; i < k.ncol; i++) {
        const VkFormat f = ri->pColorAttachmentFormats[i];
        if (f == VK_FORMAT_UNDEFINED) continue;
        k.col[i].format = (uint32_t)f;
        k.col[i].samples = samples;
        k.col[i].load = VK_ATTACHMENT_LOAD_OP_LOAD;
        k.col[i].store = VK_ATTACHMENT_STORE_OP_STORE;
        k.col[i].sload = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        k.col[i].sstore = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        k.col[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    const VkFormat df = ri->depthAttachmentFormat != VK_FORMAT_UNDEFINED ? ri->depthAttachmentFormat
                                                                         : ri->stencilAttachmentFormat;
    if (df != VK_FORMAT_UNDEFINED) {
        k.has_ds = 1;
        k.ds.format = (uint32_t)df;
        k.ds.samples = samples;
        k.ds.load = k.ds.sload = VK_ATTACHMENT_LOAD_OP_LOAD;
        k.ds.store = k.ds.sstore = VK_ATTACHMENT_STORE_OP_STORE;
        k.ds.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
    gpu_vk_lock(&g_lock);
    const VkRenderPass p = rp_get(&k);
    gpu_vk_unlock(&g_lock);
    return p;
}

/* A deep copy of the create info: the record variants are made from. */
static vrec* rec_make(const VkGraphicsPipelineCreateInfo* gi, VkPipelineCache cache)
{
    vrec* r = (vrec*)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->cache = cache;
    r->gi = *gi;
    r->gi.pNext = NULL;
    r->gi.flags &= (VkPipelineCreateFlags)(VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT |
                                           VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT);
    r->gi.basePipelineHandle = VK_NULL_HANDLE;
    r->gi.basePipelineIndex = -1;
    const uint32_t nst = gi->stageCount;
    r->st = (VkPipelineShaderStageCreateInfo*)dup_mem(gi->pStages, nst * sizeof *r->st);
    r->names = (char**)calloc(nst ? nst : 1, sizeof *r->names);
    r->spec = (VkSpecializationInfo**)calloc(nst ? nst : 1, sizeof *r->spec);
    r->mods = (VkShaderModule*)calloc(nst ? nst : 1, sizeof *r->mods);
    if ((nst && !r->st) || !r->names || !r->spec || !r->mods) goto fail;
    for (uint32_t i = 0; i < nst; i++) {
        r->st[i].pNext = NULL;
        r->names[i] = dup_mem(gi->pStages[i].pName, strlen(gi->pStages[i].pName) + 1);
        r->st[i].pName = r->names[i];
        if (!r->names[i]) goto fail;
        const VkSpecializationInfo* si = gi->pStages[i].pSpecializationInfo;
        r->st[i].pSpecializationInfo = NULL;
        if (si) {
            VkSpecializationInfo* c = (VkSpecializationInfo*)calloc(1, sizeof *c);
            if (!c) goto fail;
            r->spec[i] = c;
            c->mapEntryCount = si->mapEntryCount;
            c->dataSize = si->dataSize;
            c->pMapEntries = (const VkSpecializationMapEntry*)dup_mem(si->pMapEntries, si->mapEntryCount * sizeof(VkSpecializationMapEntry));
            c->pData = dup_mem(si->pData, si->dataSize);
            r->st[i].pSpecializationInfo = c;
        }
        r->mods[i] = gi->pStages[i].module;
    }
    r->gi.pStages = r->st;
    if (gi->pVertexInputState) {
        r->vi = *gi->pVertexInputState;
        r->vi.pNext = NULL;
        r->vib = (VkVertexInputBindingDescription*)dup_mem(r->vi.pVertexBindingDescriptions,
                                                           r->vi.vertexBindingDescriptionCount * sizeof *r->vib);
        r->via = (VkVertexInputAttributeDescription*)dup_mem(r->vi.pVertexAttributeDescriptions,
                                                             r->vi.vertexAttributeDescriptionCount * sizeof *r->via);
        if ((r->vi.vertexBindingDescriptionCount && !r->vib) || (r->vi.vertexAttributeDescriptionCount && !r->via)) goto fail;
        r->vi.pVertexBindingDescriptions = r->vib;
        r->vi.pVertexAttributeDescriptions = r->via;
        r->gi.pVertexInputState = &r->vi;
    }
    if (gi->pInputAssemblyState) {
        r->ia = *gi->pInputAssemblyState;
        r->ia.pNext = NULL;
        r->gi.pInputAssemblyState = &r->ia;
    }
    if (gi->pTessellationState) {
        r->tess = *gi->pTessellationState;
        r->tess.pNext = NULL;
        r->gi.pTessellationState = &r->tess;
    }
    if (gi->pViewportState) {
        r->vp = *gi->pViewportState;
        r->vp.pNext = NULL;
        r->vps = (VkViewport*)dup_mem(r->vp.pViewports, r->vp.viewportCount * sizeof *r->vps);
        r->scs = (VkRect2D*)dup_mem(r->vp.pScissors, r->vp.scissorCount * sizeof *r->scs);
        r->vp.pViewports = r->vps;
        r->vp.pScissors = r->scs;
        r->gi.pViewportState = &r->vp;
    }
    if (gi->pRasterizationState) {
        r->rs = *gi->pRasterizationState;
        r->rs.pNext = NULL;
        r->gi.pRasterizationState = &r->rs;
    }
    if (gi->pMultisampleState) {
        r->ms = *gi->pMultisampleState;
        r->ms.pNext = NULL;
        if (r->ms.pSampleMask) {
            const uint32_t words = ((uint32_t)r->ms.rasterizationSamples + 31u) / 32u;
            r->mask = (VkSampleMask*)dup_mem(r->ms.pSampleMask, words * sizeof *r->mask);
            if (!r->mask) goto fail;
            r->ms.pSampleMask = r->mask;
        }
        r->gi.pMultisampleState = &r->ms;
    }
    if (gi->pDepthStencilState) {
        r->ds = *gi->pDepthStencilState;
        r->ds.pNext = NULL;
        r->gi.pDepthStencilState = &r->ds;
        r->static_dw = r->ds.depthWriteEnable ? 1u : 0u;
    }
    if (gi->pColorBlendState) {
        r->cb = *gi->pColorBlendState;
        r->cb.pNext = NULL;
        r->cba = (VkPipelineColorBlendAttachmentState*)dup_mem(r->cb.pAttachments,
                                                               r->cb.attachmentCount * sizeof *r->cba);
        if (r->cb.attachmentCount && !r->cba) goto fail;
        r->cb.pAttachments = r->cba;
        r->gi.pColorBlendState = &r->cb;
    }
    /* The dynamic states 1.1 lacks are the variants' business. */
    if (gi->pDynamicState) {
        const VkPipelineDynamicStateCreateInfo* d = gi->pDynamicState;
        r->dys = (VkDynamicState*)calloc(d->dynamicStateCount ? d->dynamicStateCount : 1, sizeof *r->dys);
        if (!r->dys) goto fail;
        r->dy = *d;
        r->dy.pNext = NULL;
        r->dy.dynamicStateCount = 0;
        for (uint32_t i = 0; i < d->dynamicStateCount; i++) {
            const VkDynamicState s = d->pDynamicStates[i];
            if (s == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) r->dyn_topo = 1;
            else if (s == VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE) r->dyn_restart = 1;
            else if (s == VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE) r->dyn_dw = 1;
            else r->dys[r->dy.dynamicStateCount++] = s;
        }
        r->dy.pDynamicStates = r->dys;
        r->gi.pDynamicState = &r->dy;
    }
    return r;
fail:
    rec_free(r);
    return NULL;
}

/* One variant of a record. Under g_vlock once the record is shared (variant_get); its creator's thread makes the
 * first without it. The pass is the record's own. */
static VkPipeline variant_make(vrec* r, uint32_t topo, uint32_t restart, uint32_t dw, int at_draw)
{
    VkGraphicsPipelineCreateInfo gi = r->gi;
    VkPipelineInputAssemblyStateCreateInfo ia = r->ia;
    VkPipelineDepthStencilStateCreateInfo ds = r->ds;
    ia.topology = (VkPrimitiveTopology)topo;
    ia.primitiveRestartEnable = restart ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = dw ? VK_TRUE : VK_FALSE;
    if (r->gi.pInputAssemblyState) gi.pInputAssemblyState = &ia;
    if (r->gi.pDepthStencilState) gi.pDepthStencilState = &ds;
    if (r->nvar == r->capvar) {   /* (room first: a pipeline made is always kept, destroyed with the record) */
        const uint32_t nc = r->capvar ? r->capvar * 2u : 4u;
        variant* nv = (variant*)realloc(r->var, nc * sizeof *nv);
        if (!nv) {
            say_once(&g_said_var, "a pipeline variant could not be made");
            return VK_NULL_HANDLE;
        }
        r->var = nv;
        r->capvar = nc;
    }
    VkPipeline p = VK_NULL_HANDLE;
    const double t0 = at_draw && g_log ? now_ms() : 0.0;
    const VkResult res = g_real.vkCreateGraphicsPipelines(g_dev, r->cache, 1, &gi, NULL, &p);
    if (res != VK_SUCCESS) {
        p = VK_NULL_HANDLE;
        say_once(&g_said_var, "a pipeline variant could not be made");
    } else if (at_draw) {
        g_nvar++;
        if (g_log) {
            const double ms = now_ms() - t0;
            g_var_ms += ms;
            printf("[VK] 1.1: variant made: topology %u, restart %u, depth write %u: %.2f ms\n", topo, restart, dw, ms);
        }
    }
    r->var[r->nvar].topo = topo;
    r->var[r->nvar].restart = restart;
    r->var[r->nvar].dw = dw;
    r->var[r->nvar].p = p;
    r->nvar++;
    return p;
}

static VkPipeline variant_get(vrec* r, uint32_t topo, uint32_t restart, uint32_t dw)
{
    gpu_vk_lock(&g_vlock);
    VkPipeline p = VK_NULL_HANDLE;
    int found = 0;
    for (uint32_t i = 0; i < r->nvar; i++) {
        if (r->var[i].topo == topo && r->var[i].restart == restart && r->var[i].dw == dw) {
            p = r->var[i].p;
            found = 1;
            break;
        }
    }
    if (!found) p = variant_make(r, topo, restart, dw, 1);
    gpu_vk_unlock(&g_vlock);
    return p;
}

static VkResult legacy_create_pipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                        const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* alloc,
                                        VkPipeline* out)
{
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        const VkGraphicsPipelineCreateInfo* gi = &infos[i];
        const VkPipelineRenderingCreateInfo* ri = rendering_info(gi);
        out[i] = VK_NULL_HANDLE;
        if (gi->renderPass || !ri) {
            const VkResult r = g_real.vkCreateGraphicsPipelines(d, cache, 1, gi, alloc, &out[i]);
            if (r != VK_SUCCESS && result == VK_SUCCESS) result = r;
            continue;
        }
        const uint32_t samples = gi->pMultisampleState ? (uint32_t)gi->pMultisampleState->rasterizationSamples : 1u;
        const VkRenderPass pass = pipe_pass(ri, samples);
        vrec* r = pass ? rec_make(gi, cache) : NULL;
        if (!r) {
            if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;
            continue;
        }
        r->gi.renderPass = pass;
        r->gi.subpass = 0;
        /* The handle given back: the create info's own topology, restart off, depth write on when it was dynamic. */
        const uint32_t topo = r->gi.pInputAssemblyState ? (uint32_t)r->ia.topology : (uint32_t)VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const uint32_t restart = r->dyn_restart ? 0u : (r->ia.primitiveRestartEnable && !topo_is_list(topo) ? 1u : 0u);
        const uint32_t dw = r->dyn_dw ? 1u : r->static_dw;
        /* No lock: r is this thread's until map_add, so the start's builds run side by side. */
        VkPipeline p = variant_make(r, topo, restart, dw, 0);
        if (!p) {
            rec_free(r);
            if (result == VK_SUCCESS) result = VK_ERROR_INITIALIZATION_FAILED;
            continue;
        }
        r->first = p;
        for (uint32_t k = 0; k < r->gi.stageCount; k++) mod_ref(r->mods[k]);
        gpu_vk_lock(&g_lock);
        hnode* nd = map_add(&g_rec, (uint64_t)p);
        if (nd) nd->p = r;
        gpu_vk_unlock(&g_lock);
        if (!nd) {
            for (uint32_t k = 0; k < r->gi.stageCount; k++) mod_unref(r->mods[k]);
            g_real.vkDestroyPipeline(g_dev, p, NULL);
            rec_free(r);
            if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;
            continue;
        }
        out[i] = p;
    }
    return result;
}

static void rec_destroy(vrec* r)
{
    for (uint32_t i = 0; i < r->nvar; i++)
        if (r->var[i].p) g_real.vkDestroyPipeline(g_dev, r->var[i].p, NULL);
    for (uint32_t i = 0; i < r->gi.stageCount; i++) mod_unref(r->mods[i]);
    rec_free(r);
}

static void legacy_destroy_pipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* alloc)
{
    vrec* r = NULL;
    if (p) {
        gpu_vk_lock(&g_lock);
        hnode* nd = map_find(&g_rec, (uint64_t)p);
        if (nd) {
            r = (vrec*)nd->p;
            map_del(&g_rec, (uint64_t)p);
        }
        gpu_vk_unlock(&g_lock);
    }
    if (r) rec_destroy(r);
    else g_real.vkDestroyPipeline(d, p, alloc);
}

static void legacy_destroy_shader_module(VkDevice d, VkShaderModule m, const VkAllocationCallbacks* alloc)
{
    int keep = 0;
    gpu_vk_lock(&g_lock);
    hnode* n = map_find(&g_mod, (uint64_t)m);
    if (n && n->a) {
        n->b = 1;   /* a record holds it: destroyed when the last goes */
        keep = 1;
    } else if (n) {
        map_del(&g_mod, (uint64_t)m);
    }
    gpu_vk_unlock(&g_lock);
    if (!keep) g_real.vkDestroyShaderModule(d, m, alloc);
}

/* ---------------------------------------------------------------------------
 * Per command buffer state
 * -------------------------------------------------------------------------*/

#define CB_SLOTS 4096u
#define CB_GONE  ((uintptr_t)1)   /* a freed command buffer's slot: taken again, passed over by a search */

typedef struct cb_state {
    VkCommandPool pool; /* the pool it came from (its slot freed with the pool); kept by cb_reset */
    vrec*      rec;     /* the graphics pipeline's record bound last (null: none, or one that is not ours) */
    VkPipeline bound;   /* what the command buffer has bound for real */
    uint32_t   topo, restart, dw;
    uint32_t   dirty;   /* topology, restart, depth write or pipeline changed since the last draw */
    uint32_t   in_pass; /* a render pass is open */
} cb_state;

static volatile uintptr_t g_cb_key[CB_SLOTS];
static cb_state           g_cb[CB_SLOTS];

static uintptr_t key_load(const volatile uintptr_t* p)
{
#ifdef _WIN32
    const uintptr_t v = *p;
    MemoryBarrier();
    return v;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

static void key_store(volatile uintptr_t* p, uintptr_t v)
{
#ifdef _WIN32
    MemoryBarrier();
    *p = v;
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

static uint32_t cb_slot(uintptr_t h)
{
    return (uint32_t)(((uint64_t)h >> 4) * 0x9E3779B97F4A7C15ull >> 52) & (CB_SLOTS - 1u);
}

static cb_state* cb_find(VkCommandBuffer cb)
{
    const uintptr_t h = (uintptr_t)cb;
    uint32_t i = cb_slot(h);
    for (uint32_t n = 0; n < CB_SLOTS; n++, i = (i + 1u) & (CB_SLOTS - 1u)) {
        const uintptr_t k = key_load(&g_cb_key[i]);
        if (k == h) return &g_cb[i];
        if (!k) return NULL;
    }
    return NULL;
}

static void cb_reset(cb_state* s)
{
    const VkCommandPool pool = s->pool;
    memset(s, 0, sizeof *s);
    s->pool = pool;
    s->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    s->dw = 1;
}

/* A command buffer's slot, made if it has none (in a freed one when the search passed one). */
static cb_state* cb_get(VkCommandBuffer cb, VkCommandPool pool)
{
    cb_state* s = cb_find(cb);
    if (s) return s;
    const uintptr_t h = (uintptr_t)cb;
    gpu_vk_lock(&g_lock);
    uint32_t i = cb_slot(h), gone = UINT32_MAX;
    for (uint32_t n = 0; n < CB_SLOTS; n++, i = (i + 1u) & (CB_SLOTS - 1u)) {
        const uintptr_t k = key_load(&g_cb_key[i]);
        if (k == h) {
            s = &g_cb[i];
            break;
        }
        if (k == CB_GONE && gone == UINT32_MAX) gone = i;
        if (!k) break;
    }
    if (!s) {
        if (gone == UINT32_MAX && !key_load(&g_cb_key[i])) gone = i;
        if (gone != UINT32_MAX) {
            g_cb[gone].pool = pool;
            cb_reset(&g_cb[gone]);
            key_store(&g_cb_key[gone], h);
            s = &g_cb[gone];
        }
    }
    gpu_vk_unlock(&g_lock);
    if (!s) say_once(&g_said_cb, "more command buffers than the state table holds");
    return s;
}

/* Under g_lock: a freed command buffer's slot (the search goes on past it). */
static void cb_drop(VkCommandBuffer cb)
{
    const uintptr_t h = (uintptr_t)cb;
    uint32_t i = cb_slot(h);
    for (uint32_t n = 0; n < CB_SLOTS; n++, i = (i + 1u) & (CB_SLOTS - 1u)) {
        const uintptr_t k = key_load(&g_cb_key[i]);
        if (k == h) {
            g_cb[i].pool = VK_NULL_HANDLE;
            key_store(&g_cb_key[i], CB_GONE);
            return;
        }
        if (!k) return;
    }
}

/* Each command buffer has its slot from its allocation, so the slots of freed ones (the one-shot
 * buffers, a swap chain's remade pool) are taken again and the table does not fill. */
static VkResult legacy_allocate_command_buffers(VkDevice d, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out)
{
    const VkResult r = g_real.vkAllocateCommandBuffers(d, ai, out);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < ai->commandBufferCount; i++) cb_get(out[i], ai->commandPool);
    return r;
}

static void legacy_free_command_buffers(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer* cbs)
{
    gpu_vk_lock(&g_lock);
    for (uint32_t i = 0; i < n; i++)
        if (cbs[i]) cb_drop(cbs[i]);
    gpu_vk_unlock(&g_lock);
    g_real.vkFreeCommandBuffers(d, pool, n, cbs);
}

static void legacy_destroy_command_pool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks* alloc)
{
    if (pool) {
        gpu_vk_lock(&g_lock);
        for (uint32_t i = 0; i < CB_SLOTS; i++) {
            const uintptr_t k = key_load(&g_cb_key[i]);
            if (k && k != CB_GONE && g_cb[i].pool == pool) {
                g_cb[i].pool = VK_NULL_HANDLE;
                key_store(&g_cb_key[i], CB_GONE);
            }
        }
        gpu_vk_unlock(&g_lock);
    }
    g_real.vkDestroyCommandPool(d, pool, alloc);
}

static VkResult legacy_begin_command_buffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi)
{
    cb_state* s = cb_get(cb, VK_NULL_HANDLE);
    if (s) cb_reset(s);
    return g_real.vkBeginCommandBuffer(cb, bi);
}

static void legacy_bind_pipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        cb_state* s = cb_find(cb);
        vrec* r = NULL;
        gpu_vk_lock(&g_lock);
        hnode* nd = map_find(&g_rec, (uint64_t)p);
        if (nd) r = (vrec*)nd->p;
        gpu_vk_unlock(&g_lock);
        if (r && s) {
            s->rec = r;
            s->dirty = 1;
            return;   /* bound at the draw, as the right variant */
        }
        if (s) {
            s->rec = NULL;
            s->bound = p;
        }
    }
    g_real.vkCmdBindPipeline(cb, bp, p);
}

static void legacy_set_topology(VkCommandBuffer cb, VkPrimitiveTopology t)
{
    cb_state* s = cb_find(cb);
    if (!s) return;
    s->topo = (uint32_t)t;
    s->dirty = 1;
}

static void legacy_set_restart(VkCommandBuffer cb, VkBool32 on)
{
    cb_state* s = cb_find(cb);
    if (!s) return;
    s->restart = on ? 1u : 0u;
    s->dirty = 1;
}

static void legacy_set_depth_write(VkCommandBuffer cb, VkBool32 on)
{
    cb_state* s = cb_find(cb);
    if (!s) return;
    s->dw = on ? 1u : 0u;
    s->dirty = 1;
}

/* Before a draw: the variant for the state recorded, bound if it is not already. */
static void flush_state(VkCommandBuffer cb, cb_state* s)
{
    vrec* r = s->rec;
    s->dirty = 0;
    if (!r) return;
    uint32_t topo = r->dyn_topo ? s->topo : (uint32_t)r->ia.topology;
    uint32_t restart = r->dyn_restart ? s->restart : (uint32_t)r->ia.primitiveRestartEnable;
    const uint32_t dw = r->dyn_dw ? s->dw : r->static_dw;
    if (topo_is_list(topo)) restart = 0;
    const VkPipeline p = variant_get(r, topo, restart, dw);
    if (!p || p == s->bound) return;
    s->bound = p;
    g_real.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
}

static void legacy_draw(VkCommandBuffer cb, uint32_t vertices, uint32_t instances, uint32_t first_vertex,
                        uint32_t first_instance)
{
    cb_state* s = cb_find(cb);
    if (s && s->dirty) flush_state(cb, s);
    g_real.vkCmdDraw(cb, vertices, instances, first_vertex, first_instance);
}

static void legacy_draw_indexed(VkCommandBuffer cb, uint32_t indices, uint32_t instances, uint32_t first_index,
                                int32_t base_vertex, uint32_t first_instance)
{
    cb_state* s = cb_find(cb);
    if (s && s->dirty) flush_state(cb, s);
    g_real.vkCmdDrawIndexed(cb, indices, instances, first_index, base_vertex, first_instance);
}

/* ---------------------------------------------------------------------------
 * Rendering
 * -------------------------------------------------------------------------*/

static VkAttachmentStoreOp store_of(VkAttachmentStoreOp s)
{
    return s == VK_ATTACHMENT_STORE_OP_NONE ? VK_ATTACHMENT_STORE_OP_STORE : s;
}

static uint32_t layout_of(VkImageLayout l)
{
    if (l == VK_IMAGE_LAYOUT_UNDEFINED) {
        say_once(&g_said_undef, "an attachment came with no layout; GENERAL is used");
        return (uint32_t)VK_IMAGE_LAYOUT_GENERAL;
    }
    return (uint32_t)l;
}

/* Under g_lock: a view's format and its image's samples. */
static int view_info(VkImageView v, uint32_t* format, uint32_t* samples)
{
    const hnode* vn = map_find(&g_view, (uint64_t)v);
    if (!vn) return 0;
    const hnode* in = map_find(&g_img, vn->b);
    *format = (uint32_t)vn->a;
    *samples = in ? (uint32_t)in->a : 1u;
    return 1;
}

static void legacy_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo* ri)
{
    cb_state* s = cb_find(cb);
    rp_key k;
    VkImageView views[RP_COLORS + 1];
    VkClearValue cv[RP_COLORS + 1];
    uint32_t nv = 0, ok = 1;
    memset(&k, 0, sizeof k);
    k.ncol = ri->colorAttachmentCount > RP_COLORS ? RP_COLORS : ri->colorAttachmentCount;
    gpu_vk_lock(&g_lock);
    for (uint32_t i = 0; i < k.ncol && ok; i++) {
        const VkRenderingAttachmentInfo* a = &ri->pColorAttachments[i];
        if (!a->imageView) continue;
        uint32_t f, sm;
        if (!view_info(a->imageView, &f, &sm)) {
            ok = 0;
            break;
        }
        k.col[i].format = f;
        k.col[i].samples = sm;
        k.col[i].load = (uint32_t)a->loadOp;
        k.col[i].store = (uint32_t)store_of(a->storeOp);
        k.col[i].sload = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        k.col[i].sstore = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        k.col[i].layout = layout_of(a->imageLayout);
        views[nv] = a->imageView;
        cv[nv] = a->clearValue;
        nv++;
    }
    const VkRenderingAttachmentInfo* da = ri->pDepthAttachment;
    const VkRenderingAttachmentInfo* sa = ri->pStencilAttachment;
    if (ok && (da || sa)) {
        const VkImageView v = da ? da->imageView : sa->imageView;
        uint32_t f, sm;
        if (v) {
            if (!view_info(v, &f, &sm)) {
                ok = 0;
            } else {
                k.has_ds = 1;
                k.ds.format = f;
                k.ds.samples = sm;
                k.ds.load = da ? (uint32_t)da->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
                k.ds.store = da ? (uint32_t)store_of(da->storeOp) : VK_ATTACHMENT_STORE_OP_STORE;
                k.ds.sload = sa ? (uint32_t)sa->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
                k.ds.sstore = sa ? (uint32_t)store_of(sa->storeOp) : VK_ATTACHMENT_STORE_OP_STORE;
                k.ds.layout = layout_of(da ? da->imageLayout : sa->imageLayout);
                views[nv] = v;
                memset(&cv[nv], 0, sizeof cv[nv]);
                if (da) cv[nv].depthStencil.depth = da->clearValue.depthStencil.depth;
                if (sa) cv[nv].depthStencil.stencil = sa->clearValue.depthStencil.stencil;
                nv++;
            }
        }
    }
    VkRenderPass pass = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (ok) {
        pass = rp_get(&k);
        if (pass) {
            fb_key fk;
            memset(&fk, 0, sizeof fk);
            cp_of(&k, &fk.ck);
            for (uint32_t i = 0; i < nv; i++) fk.views[i] = (uint64_t)views[i];
            fk.w = (uint32_t)ri->renderArea.offset.x + ri->renderArea.extent.width;
            fk.h = (uint32_t)ri->renderArea.offset.y + ri->renderArea.extent.height;
            fb = fb_get(&fk, pass, views, nv);
        }
    } else {
        say_once(&g_said_rp, "a rendering names a view the layer never saw made");
    }
    gpu_vk_unlock(&g_lock);
    if (!fb) {
        if (s) s->in_pass = 0;
        return;
    }
    VkRenderPassBeginInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = pass;
    bi.framebuffer = fb;
    bi.renderArea = ri->renderArea;
    bi.clearValueCount = nv;
    bi.pClearValues = cv;
    g_real.vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    if (s) s->in_pass = 1;
}

static void legacy_end_rendering(VkCommandBuffer cb)
{
    cb_state* s = cb_find(cb);
    if (s) {
        if (!s->in_pass) return;
        s->in_pass = 0;
    }
    g_real.vkCmdEndRenderPass(cb);
}

/* ---- Images and views: what a rendering needs to know of them ---- */

static VkResult legacy_create_image(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* alloc,
                                    VkImage* out)
{
    const VkResult r = g_real.vkCreateImage(d, ci, alloc, out);
    if (r == VK_SUCCESS) {
        gpu_vk_lock(&g_lock);
        hnode* n = map_add(&g_img, (uint64_t)*out);
        if (n) n->a = (uint64_t)ci->samples;
        gpu_vk_unlock(&g_lock);
    }
    return r;
}

static void legacy_destroy_image(VkDevice d, VkImage im, const VkAllocationCallbacks* alloc)
{
    gpu_vk_lock(&g_lock);
    map_del(&g_img, (uint64_t)im);
    gpu_vk_unlock(&g_lock);
    g_real.vkDestroyImage(d, im, alloc);
}

static VkResult legacy_create_image_view(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* alloc,
                                         VkImageView* out)
{
    const VkResult r = g_real.vkCreateImageView(d, ci, alloc, out);
    if (r == VK_SUCCESS) {
        gpu_vk_lock(&g_lock);
        hnode* n = map_add(&g_view, (uint64_t)*out);
        if (n) {
            n->a = (uint64_t)ci->format;
            n->b = (uint64_t)ci->image;
            n->c = 0;
        }
        gpu_vk_unlock(&g_lock);
    }
    return r;
}

static void legacy_destroy_image_view(VkDevice d, VkImageView v, const VkAllocationCallbacks* alloc)
{
    gpu_vk_lock(&g_lock);
    const hnode* n = map_find(&g_view, (uint64_t)v);
    if (n && n->c) fb_drop_view(v);
    map_del(&g_view, (uint64_t)v);
    gpu_vk_unlock(&g_lock);
    g_real.vkDestroyImageView(d, v, alloc);
}

/* ---------------------------------------------------------------------------
 * Install and release
 * -------------------------------------------------------------------------*/

int gpu_vk_legacy_install(gpu_vk_device* dd)
{
    struct VolkDeviceTable* t = &dd->vk;
    /* A 1.2 device (RSX_VK_LEGACY=1) has the timeline and query reset calls in its core, its extensions'
     * names not loaded when they are not enabled. */
    if (!t->vkWaitSemaphoresKHR) t->vkWaitSemaphoresKHR = t->vkWaitSemaphores;
    if (!t->vkSignalSemaphoreKHR) t->vkSignalSemaphoreKHR = t->vkSignalSemaphore;
    if (!t->vkGetSemaphoreCounterValueKHR) t->vkGetSemaphoreCounterValueKHR = t->vkGetSemaphoreCounterValue;
    if (!t->vkResetQueryPoolEXT) t->vkResetQueryPoolEXT = t->vkResetQueryPool;
    /* What the layer is made of must be there. */
    if (!t->vkCmdPipelineBarrier || !t->vkQueueSubmit || !t->vkCmdWriteTimestamp || !t->vkCmdCopyImage ||
        !t->vkCmdCopyBufferToImage || !t->vkCmdCopyImageToBuffer || !t->vkCmdResolveImage ||
        !t->vkCmdBindVertexBuffers || !t->vkCmdBeginRenderPass || !t->vkCmdEndRenderPass || !t->vkCreateRenderPass ||
        !t->vkDestroyRenderPass || !t->vkCreateFramebuffer || !t->vkDestroyFramebuffer ||
        !t->vkWaitSemaphoresKHR || !t->vkGetSemaphoreCounterValueKHR || !t->vkAllocateCommandBuffers ||
        !t->vkFreeCommandBuffers || !t->vkDestroyCommandPool) {
        printf("[VK] 1.1: the device lacks a call the layer is made of\n");
        return 0;
    }
    g_real = *t;
    g_dev = dd->device;
    g_gs = dd->has_gs;
    {
        const char* e = getenv("PS3_PSO_LOG");
        g_log = e && e[0] == '1';
    }
    g_nvar = 0;
    g_var_ms = 0.0;
    gpu_vk_mutex_init(&g_lock);
    gpu_vk_mutex_init(&g_vlock);

    t->vkCmdPipelineBarrier2 = legacy_barrier2;
    t->vkQueueSubmit2 = legacy_submit2;
    t->vkCmdWriteTimestamp2 = legacy_timestamp2;
    t->vkCmdCopyImage2 = legacy_copy_image2;
    t->vkCmdCopyBufferToImage2 = legacy_copy_buffer_to_image2;
    t->vkCmdCopyImageToBuffer2 = legacy_copy_image_to_buffer2;
    t->vkCmdResolveImage2 = legacy_resolve_image2;
    t->vkCmdBindVertexBuffers2 = legacy_bind_vertex_buffers2;
    t->vkWaitSemaphores = legacy_wait_semaphores;
    t->vkSignalSemaphore = legacy_signal_semaphore;
    t->vkGetSemaphoreCounterValue = legacy_semaphore_counter;
    t->vkResetQueryPool = legacy_reset_query_pool;
    t->vkGetDeviceImageMemoryRequirements = legacy_image_mem_req;
    t->vkCmdBeginRendering = legacy_begin_rendering;
    t->vkCmdEndRendering = legacy_end_rendering;
    t->vkCreateGraphicsPipelines = legacy_create_pipelines;
    t->vkCmdBindPipeline = legacy_bind_pipeline;
    t->vkCmdSetPrimitiveTopology = legacy_set_topology;
    t->vkCmdSetPrimitiveRestartEnable = legacy_set_restart;
    t->vkCmdSetDepthWriteEnable = legacy_set_depth_write;
    t->vkCmdDraw = legacy_draw;
    t->vkCmdDrawIndexed = legacy_draw_indexed;
    t->vkBeginCommandBuffer = legacy_begin_command_buffer;
    t->vkAllocateCommandBuffers = legacy_allocate_command_buffers;
    t->vkFreeCommandBuffers = legacy_free_command_buffers;
    t->vkDestroyCommandPool = legacy_destroy_command_pool;
    t->vkDestroyPipeline = legacy_destroy_pipeline;
    t->vkDestroyShaderModule = legacy_destroy_shader_module;
    t->vkCreateImage = legacy_create_image;
    t->vkDestroyImage = legacy_destroy_image;
    t->vkCreateImageView = legacy_create_image_view;
    t->vkDestroyImageView = legacy_destroy_image_view;
    printf("[VK] 1.1: Vulkan 1.3 calls replaced by 1.1 ones (render passes, pipeline variants, sync1)\n");
    return 1;
}

void gpu_vk_legacy_release(gpu_vk_device* dd)
{
    /* The records that are left (the backend destroys its pipelines first). */
    for (uint32_t h = 0; h < MAP_N; h++) {
        while (g_rec.b[h]) {
            vrec* r = (vrec*)g_rec.b[h]->p;
            hnode* n = g_rec.b[h];
            g_rec.b[h] = n->next;
            free(n);
            if (r) rec_destroy(r);
        }
    }
    /* Modules whose destroy was deferred. */
    for (uint32_t h = 0; h < MAP_N; h++) {
        while (g_mod.b[h]) {
            hnode* n = g_mod.b[h];
            g_mod.b[h] = n->next;
            if (n->b) g_real.vkDestroyShaderModule(g_dev, (VkShaderModule)n->key, NULL);
            free(n);
        }
    }
    for (uint32_t h = 0; h < FB_BUCKETS; h++) {
        while (g_fb[h]) {
            fb_node* n = g_fb[h];
            g_fb[h] = n->next;
            g_real.vkDestroyFramebuffer(g_dev, n->fb, NULL);
            free(n);
        }
    }
    for (uint32_t h = 0; h < RP_BUCKETS; h++) {
        while (g_rp[h]) {
            rp_node* n = g_rp[h];
            g_rp[h] = n->next;
            g_real.vkDestroyRenderPass(g_dev, n->pass, NULL);
            free(n);
        }
    }
    hmap* maps[2] = {&g_img, &g_view};
    for (int m = 0; m < 2; m++) {
        for (uint32_t h = 0; h < MAP_N; h++) {
            while (maps[m]->b[h]) {
                hnode* n = maps[m]->b[h];
                maps[m]->b[h] = n->next;
                free(n);
            }
        }
    }
    memset((void*)g_cb_key, 0, sizeof g_cb_key);
    if (g_log) printf("[VK] 1.1: %u pipeline variants made at draw time, %.1f ms in the driver\n", g_nvar, g_var_ms);
    gpu_vk_mutex_fini(&g_vlock);
    gpu_vk_mutex_fini(&g_lock);
    dd->vk = g_real;
}

#endif /* PS3RECOMP_RSX_HAL && PS3RECOMP_RSX_HAL_VULKAN */
