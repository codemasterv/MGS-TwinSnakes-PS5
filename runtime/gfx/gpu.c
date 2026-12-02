#include "gpu.h"
#include "../gx/texpack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t s_frames, s_readbacks, s_bytes;

#if defined(MGS_HAVE_SDL3)
#include <SDL3/SDL.h>

static SDL_GPUDevice*         s_dev;
/* The upload format for decoded texels. See upload_texture: B8G8R8A8 is a
 * straight memcpy of what the decoder already produced; R8G8B8A8 is the
 * fallback and costs a per-pixel shuffle. Probed once, at device creation. */
static SDL_GPUTextureFormat   s_tex_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
static SDL_GPUTexture*        s_colour;
static SDL_GPUTexture*        s_depth;
/* MSAA (MGS_MSAA=1/2/4/8, default 4): the draws go to s_colour_ms and every
 * render pass resolves into s_colour, which is what copies and readback read.
 * Smooths polygon edges at the GameCube's own resolution. */
static SDL_GPUTexture*        s_colour_ms;
/* The depth as colour (see gx.frag's out_z), for copies of the embedded
 * buffer in its Z24 format; multisampled and resolved like the colour. */
static SDL_GPUTexture*        s_zcol;
static SDL_GPUTexture*        s_zcol_ms;
static SDL_GPUSampleCount     s_samples = SDL_GPU_SAMPLECOUNT_1;
static SDL_GPUTransferBuffer* s_readback;
static unsigned               s_w, s_h;
/* INTERNAL RESOLUTION (MGS_RES_SCALE, 1-4; 2 on the PS5). The targets are
 * s_scale times the GameCube's 640x528 and geometry, which arrives in
 * normalised device coordinates, lands at that resolution unchanged. The
 * game still sees a 640x528 embedded buffer: every readback is averaged
 * back down, and a copy to a texture becomes a texture s_scale times as big
 * (texture coordinates are normalised, so it samples the same). The frame
 * the screen shows is taken from the full-resolution picture. */
static unsigned               s_scale = 1u;
static uint32_t*              s_hi;          /* last readback, full resolution */
static unsigned               s_hi_w, s_hi_h, s_hi_rx, s_hi_ry;
static SDL_Mutex*             s_xfb_lock;
static const char*            s_driver;
static SDL_GPUShader*         s_vs;
static SDL_GPUShader*         s_fs;
static SDL_GPUSampler*        s_sampler;
static SDL_GPUBuffer*         s_vbuf;
static unsigned               s_vbuf_verts;
static SDL_GPUTexture*        s_white;
static SDL_GPUTextureFormat   s_depth_format;
/* The colour target's format, which a GPU-resident copy must share. */
static SDL_GPUTextureFormat   s_colour_format;
static uint64_t              s_gpu_copies;
uint64_t mgs_gpu_copies(void);
uint64_t mgs_gpu_copies(void) { return s_gpu_copies; }

/* One sampler per (wrap_s, wrap_t, filter). Eighteen at most, built on
 * first sight and kept - a sampler object is cheap and there is no reason
 * to rebuild one. */
#define SAMPLER_SLOTS 18u
static SDL_GPUSampler* s_samplers[SAMPLER_SLOTS];

static int                    s_tev_shader;  /* gxtev.frag, not gx.frag */

/* WHERE THE FRAME ACTUALLY GOES, in nanoseconds.
 *
 * Ben's MangoHud shows 15 fps at 68 ms a frame with the GPU at 15% and the
 * CPU at 7%: nothing is saturated, so the time is being spent WAITING. The
 * readback's fence is the obvious suspect - and it is a suspect rather than
 * a conclusion until the two halves are timed separately, because "obvious"
 * has been wrong three times today. MGS_TIME_GPU=1. */
static uint64_t s_ns_submit, s_ns_fence, s_ns_map, s_n_submit, s_n_fence;
static int      s_time_gpu = -1;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int timing_on(void)
{
    if (s_time_gpu < 0) s_time_gpu = getenv("MGS_TIME_GPU") != NULL;
    return s_time_gpu;
}

/* One pipeline per distinct state. There are only a handful in this game -
 * the histogram in the exit report shows two blend configurations and one
 * depth mode across ten million triangles - so a small linear cache is the
 * right shape, and a miss is rare enough that building one is not a cost
 * worth hiding. */
#define PIPE_SLOTS 96u

static struct {
    MgsGpuState                st;
    SDL_GPUGraphicsPipeline*   pipe;
    int                        used;
} s_pipes[PIPE_SLOTS];
static uint64_t s_pipe_builds;

static int state_eq(const MgsGpuState* a, const MgsGpuState* b)
{
    return a->blend_enable == b->blend_enable &&
           a->blend_src == b->blend_src && a->blend_dst == b->blend_dst &&
           a->blend_sub == b->blend_sub &&
           a->depth_test == b->depth_test &&
           a->depth_write == b->depth_write &&
           a->depth_func == b->depth_func &&
           a->colour_write == b->colour_write &&
           a->alpha_write == b->alpha_write &&
           a->xform == b->xform && a->cull == b->cull &&
           a->front_cw == b->front_cw;
}


/* The embedded buffer is 640x528 of ARGB. The colour target matches it so a
 * readback is a memcpy with a channel swizzle rather than a rescale, which
 * is what makes the GPU path comparable to the software one PIXEL FOR
 * PIXEL - the only way to tell a shader bug from a state bug. */
int mgs_gpu_init(unsigned width, unsigned height)
{
    SDL_GPUTextureCreateInfo ci;
    SDL_GPUTransferBufferCreateInfo tb;

    if (s_dev) return 1;
    if (!width || !height) return 0;
    if (getenv("MGS_NO_GPU")) return 0;

    /* The GPU API needs the video subsystem, even for offscreen work: SDL
     * keeps the device alongside its display handling. It does NOT need a
     * window, which is what lets a headless run render and read back. */
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        fprintf(stderr, "[gpu] no video subsystem: %s\n", SDL_GetError());
        return 0;
    }

    /* SPIR-V only for now: that is what shaderc produces and what the
     * Vulkan and (through SDL) the other backends accept. Naming no driver
     * lets SDL choose. */
    /* NEVER let a failed assertion open a dialog. SDL's debug device turns
     * its internal assertions into a modal window on the user's desktop,
     * which is not what anyone running a headless test or a long batch job
     * wants - and it happened. The message still reaches stderr. */
    SDL_SetHint(SDL_HINT_ASSERT, "ignore");

    s_dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV,
                                getenv("MGS_GPU_DEBUG") != NULL, NULL);
    if (!s_dev) {
        /* Again without the optional Vulkan 1.0 features SDL asks for by
         * default - anisotropy, depth clamp, clip distances, first-instance
         * indirect draws. The GX pipeline uses none of them, and a driver
         * that lacks one (RADV on the PS5 is one candidate) should still get
         * the GPU renderer rather than the software one. */
        SDL_PropertiesID p = SDL_CreateProperties();
        fprintf(stderr, "[gpu] no device with the default features (%s); "
                        "trying without the optional ones\n", SDL_GetError());
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN,
                               getenv("MGS_GPU_DEBUG") != NULL);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, false);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, false);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
        s_dev = SDL_CreateGPUDeviceWithProperties(p);
        SDL_DestroyProperties(p);
    }
    if (!s_dev) {
        fprintf(stderr, "[gpu] no device: %s\n", SDL_GetError());
        return 0;
    }
    s_driver = SDL_GetGPUDeviceDriver(s_dev);
    if (SDL_GPUTextureSupportsFormat(s_dev,
            SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
            SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER))
        s_tex_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    else
        fprintf(stderr, "[gpu] no B8G8R8A8 sampler format; texture uploads "
                        "will shuffle bytes per pixel\n");

    {
        const char* e = getenv("MGS_RES_SCALE");
        /* 1 by default: on the PS5 every readback of a bigger picture
         * stalls the game (2x and 3x measured far below full speed). */
        s_scale = 1u;
        if (e && *e) s_scale = (unsigned)strtoul(e, NULL, 10);
        if (s_scale < 1u) s_scale = 1u;
        if (s_scale > 4u) s_scale = 4u;
    }
    s_w = width; s_h = height;
    width *= s_scale; height *= s_scale;
    memset(&ci, 0, sizeof ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    s_colour_format = ci.format;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = width;
    ci.height = height;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    s_colour = SDL_CreateGPUTexture(s_dev, &ci);
    s_zcol = SDL_CreateGPUTexture(s_dev, &ci);

    {
        const char* e = getenv("MGS_MSAA");
        unsigned want = (e && *e) ? (unsigned)strtoul(e, NULL, 10) : 4u;
        s_samples = want >= 8u ? SDL_GPU_SAMPLECOUNT_8 :
                    want >= 4u ? SDL_GPU_SAMPLECOUNT_4 :
                    want >= 2u ? SDL_GPU_SAMPLECOUNT_2 : SDL_GPU_SAMPLECOUNT_1;
        while (s_samples != SDL_GPU_SAMPLECOUNT_1 &&
               !SDL_GPUTextureSupportsSampleCount(s_dev, s_colour_format, s_samples))
            s_samples = (SDL_GPUSampleCount)(s_samples - 1);
        if (s_samples != SDL_GPU_SAMPLECOUNT_1) {
            SDL_GPUTextureCreateInfo mi = ci;
            mi.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            mi.sample_count = s_samples;
            s_colour_ms = SDL_CreateGPUTexture(s_dev, &mi);
            s_zcol_ms = SDL_CreateGPUTexture(s_dev, &mi);
            if (!s_colour_ms || !s_zcol_ms) s_samples = SDL_GPU_SAMPLECOUNT_1;
        }
    }

    /* ASK WHETHER THE FORMAT IS SUPPORTED, rather than creating one and
     * reading the failure. Creating an unsupported combination trips an
     * SDL assertion - "For 2D textures: the format is unsupported for the
     * given usage" - which under a debug device opens a modal dialog, and
     * under a release device just returns NULL with the reason buried.
     *
     * The GameCube's depth buffer is 24-bit, so D24S8 is the closer match
     * and is asked for first; D32_FLOAT is the usual alternative. */
    ci.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    ci.format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    if (!SDL_GPUTextureSupportsFormat(s_dev, ci.format,
                                      SDL_GPU_TEXTURETYPE_2D, ci.usage))
        ci.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    s_depth_format = ci.format;
    ci.sample_count = s_samples;
    if (s_samples != SDL_GPU_SAMPLECOUNT_1 &&
        !SDL_GPUTextureSupportsSampleCount(s_dev, ci.format, s_samples)) {
        if (s_colour_ms) SDL_ReleaseGPUTexture(s_dev, s_colour_ms);
        if (s_zcol_ms) SDL_ReleaseGPUTexture(s_dev, s_zcol_ms);
        s_colour_ms = NULL; s_zcol_ms = NULL;
        s_samples = ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    }
    s_depth = SDL_CreateGPUTexture(s_dev, &ci);

    memset(&tb, 0, sizeof tb);
    tb.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    tb.size = width * height * 4u;
    s_readback = SDL_CreateGPUTransferBuffer(s_dev, &tb);

    if (s_samples == SDL_GPU_SAMPLECOUNT_1 && s_zcol_ms) {
        SDL_ReleaseGPUTexture(s_dev, s_zcol_ms); s_zcol_ms = NULL;
    }
    if (!s_colour || !s_depth || !s_readback || !s_zcol) {
        fprintf(stderr, "[gpu] targets failed: %s\n", SDL_GetError());
        mgs_gpu_shutdown();
        return 0;
    }
    if (!s_xfb_lock) s_xfb_lock = SDL_CreateMutex();
    fprintf(stderr, "[gpu] %s, %ux%u colour + depth (%ux the GameCube's, MGS_RES_SCALE), "
            "%ux MSAA (MGS_MSAA)\n",
            s_driver ? s_driver : "?", width, height, s_scale, 1u << (unsigned)s_samples);
    return 1;
}

void mgs_gpu_shutdown(void)
{
    if (!s_dev) return;
    if (s_vbuf) SDL_ReleaseGPUBuffer(s_dev, s_vbuf);
    if (s_sampler) SDL_ReleaseGPUSampler(s_dev, s_sampler);
    {   unsigned pi2;
        for (pi2 = 0; pi2 < PIPE_SLOTS; ++pi2)
            if (s_pipes[pi2].pipe)
                SDL_ReleaseGPUGraphicsPipeline(s_dev, s_pipes[pi2].pipe);
        memset(s_pipes, 0, sizeof s_pipes);
    }
    if (s_vs) SDL_ReleaseGPUShader(s_dev, s_vs);
    {   unsigned si;
        for (si = 0; si < SAMPLER_SLOTS; ++si)
            if (s_samplers[si]) {
                SDL_ReleaseGPUSampler(s_dev, s_samplers[si]);
                s_samplers[si] = NULL;
            }
    }
    if (s_white) SDL_ReleaseGPUTexture(s_dev, s_white);
    if (s_fs) SDL_ReleaseGPUShader(s_dev, s_fs);
    if (s_readback) SDL_ReleaseGPUTransferBuffer(s_dev, s_readback);
    if (s_depth) SDL_ReleaseGPUTexture(s_dev, s_depth);
    if (s_colour) SDL_ReleaseGPUTexture(s_dev, s_colour);
    if (s_colour_ms) SDL_ReleaseGPUTexture(s_dev, s_colour_ms);
    s_colour_ms = NULL; s_samples = SDL_GPU_SAMPLECOUNT_1;
    SDL_DestroyGPUDevice(s_dev);
    s_dev = NULL; s_colour = NULL; s_depth = NULL; s_readback = NULL;
    s_vs = NULL; s_fs = NULL; s_sampler = NULL; s_vbuf = NULL; s_vbuf_verts = 0;
    s_white = NULL;
}

/* ONE COMMAND BUFFER PER FRAME, NOT ONE PER BATCH.
 *
 * Every batch used to acquire a command buffer, record into it and submit
 * it. A submit is a kernel call to the graphics driver, and at 40-56
 * batches a frame that put `ioctl` at 4.5% of the whole program - more than
 * the renderer's own arithmetic - with the transfer-buffer create/destroy
 * around it adding mmap and munmap on top.
 *
 * So the command buffer is kept open and every batch records into the same
 * one. It is submitted when something needs the result: a readback, the
 * start of a frame, or the retire list filling up. Passes still bracket
 * each batch, which is allowed - a command buffer may hold any number of
 * copy and render passes in sequence.
 *
 * Two things this has to get right. The vertex buffer is shared between
 * batches, so an upload now happens while an earlier draw may not have run
 * yet: SDL_UploadToGPUBuffer is asked to CYCLE it, which is exactly what
 * that flag is for. And transfer buffers and one-shot textures may not be
 * released until the command buffer they are recorded into has been
 * submitted, so they go on a retire list instead of being freed inline. */
static SDL_GPUCommandBuffer* s_cmd;
/* The staging buffer for vertices, kept across batches. See the note where
 * it is mapped. */
static SDL_GPUTransferBuffer* s_vtx_xfer;
static Uint32                 s_vtx_xfer_bytes;
/* Batches recorded into the current command buffer, and how many are worth
 * holding before handing it over. See mgs_gpu_batch_flush. */
#define SUBMIT_EVERY 8u
static unsigned      s_since_submit;
/* Grows instead of forcing a submit when full: a submit in the middle of
 * recording a queued draw would free textures that draw still needs. */
typedef struct RetireEntry {
    SDL_GPUTransferBuffer* xfer;
    SDL_GPUTexture*        tex;
} RetireEntry;
static RetireEntry* s_retire;
static unsigned s_retire_n, s_retire_cap;

static SDL_GPUCommandBuffer* gpu_cmd(void)
{
    if (!s_cmd) s_cmd = SDL_AcquireGPUCommandBuffer(s_dev);
    return s_cmd;
}

/* TEXTURES AND STAGING BUFFERS ARE RECYCLED, NOT REMADE.
 *
 * Every upload created a texture and a transfer buffer, and every retire
 * destroyed them: in a busy cutscene a third of the render thread went to
 * the driver allocating and freeing (gdb: VULKAN_CreateTexture under
 * upload_texture). Retired ones of a known size go to a bin and the next
 * upload of that size takes one. Reuse is safe because uploads into them
 * use SDL's cycle flag: if the GPU is still reading the old contents, SDL
 * gives the upload fresh backing memory instead of overwriting them. */
#define RECYCLE_REG 4096u
#define RECYCLE_BIN 96u
static struct { void* obj; unsigned a, b; } s_reg[RECYCLE_REG];   /* tex: w,h  xfer: bytes,0 */
static unsigned s_reg_n;
static struct { void* obj; unsigned a, b; int is_tex; } s_bin[RECYCLE_BIN];
static unsigned s_bin_n;

static void reg_note(void* obj, unsigned a, unsigned b)
{
    unsigned i;
    for (i = 0; i < s_reg_n; ++i) if (!s_reg[i].obj) break;
    if (i == s_reg_n) { if (s_reg_n >= RECYCLE_REG) return; ++s_reg_n; }
    s_reg[i].obj = obj; s_reg[i].a = a; s_reg[i].b = b;
}

static int reg_take(void* obj, unsigned* a, unsigned* b)
{
    unsigned i;
    for (i = 0; i < s_reg_n; ++i)
        if (s_reg[i].obj == obj) { *a = s_reg[i].a; *b = s_reg[i].b; return 1; }
    return 0;
}

static void* bin_take(int is_tex, unsigned a, unsigned b)
{
    unsigned i;
    for (i = 0; i < s_bin_n; ++i)
        if (s_bin[i].is_tex == is_tex && s_bin[i].a == a && s_bin[i].b == b) {
            void* o = s_bin[i].obj;
            s_bin[i] = s_bin[--s_bin_n];
            return o;
        }
    return NULL;
}

/* 1 if kept for reuse. */
static int bin_put(int is_tex, void* obj)
{
    unsigned a, b;
    if (!reg_take(obj, &a, &b) || s_bin_n >= RECYCLE_BIN) {
        unsigned i;
        for (i = 0; i < s_reg_n; ++i) if (s_reg[i].obj == obj) s_reg[i].obj = NULL;
        return 0;
    }
    s_bin[s_bin_n].obj = obj; s_bin[s_bin_n].a = a; s_bin[s_bin_n].b = b;
    s_bin[s_bin_n].is_tex = is_tex; ++s_bin_n;
    return 1;
}

static void gpu_retire_all(void)
{
    unsigned i;
    for (i = 0; i < s_retire_n; ++i) {
        if (s_retire[i].tex && !bin_put(1, s_retire[i].tex))
            SDL_ReleaseGPUTexture(s_dev, s_retire[i].tex);
        if (s_retire[i].xfer && !bin_put(0, s_retire[i].xfer))
            SDL_ReleaseGPUTransferBuffer(s_dev, s_retire[i].xfer);
    }
    s_retire_n = 0;
}

static void gpu_retire(SDL_GPUTransferBuffer* x, SDL_GPUTexture* t)
{
    if (!x && !t) return;
    if (s_retire_n >= s_retire_cap) {
        unsigned nc = s_retire_cap ? s_retire_cap * 2u : 1024u;
        RetireEntry* n = (RetireEntry*)realloc(s_retire, nc * sizeof *n);
        if (!n) return;            /* leak rather than free something live */
        s_retire = n; s_retire_cap = nc;
    }
    s_retire[s_retire_n].xfer = x;
    s_retire[s_retire_n].tex  = t;
    ++s_retire_n;
}

static void gpu_queue_flush(void);
static void gpu_retire_all(void);
static void gpu_retire_all_after_frame(void) { gpu_retire_all(); }

void mgs_gpu_submit(void)
{
    SDL_GPUCommandBuffer* c;
    gpu_queue_flush();
    c = s_cmd;
    s_since_submit = 0;
    if (!c) { gpu_retire_all(); return; }
    s_cmd = NULL;
    {
        uint64_t t0 = timing_on() ? now_ns() : 0ull;
        SDL_SubmitGPUCommandBuffer(c);
        if (timing_on()) { s_ns_submit += now_ns() - t0; ++s_n_submit; }
    }
    gpu_retire_all();
}

const char* mgs_gpu_driver(void) { return s_dev ? s_driver : NULL; }
int mgs_gpu_ready(void) { return s_dev != NULL; }

/* The colour attachment of every render pass: the multisampled target,
 * resolved into s_colour at the end of the pass, or s_colour itself. */
/* RESOLVED ONLY WHEN READ.
 *
 * Every batch's pass used to end in RESOLVE_AND_STORE: a full-screen 4x
 * resolve of both targets per batch, hundreds a frame, and the depth-as-
 * colour target doubled it. Heavy scenes slowed down and starved the audio.
 * Passes now just store the multisampled targets and mark them dirty; the
 * resolve is one empty pass, run by whatever needs the single-sample copy
 * (a copy to a texture, the readback). */
static int s_dirty_colour, s_dirty_z;

static void gpu_resolve(int colour, int z)
{
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUColorTargetInfo ct[2];
    SDL_GPURenderPass* pass;
    unsigned n = 0;
    if (!s_colour_ms) return;
    gpu_queue_flush();
    colour = colour && s_dirty_colour;
    z = z && s_dirty_z;
    if (!colour && !z) return;
    cmd = gpu_cmd();
    if (!cmd) return;
    memset(ct, 0, sizeof ct);
    if (colour) {
        ct[n].texture = s_colour_ms; ct[n].resolve_texture = s_colour;
        ct[n].load_op = SDL_GPU_LOADOP_LOAD;
        ct[n].store_op = SDL_GPU_STOREOP_RESOLVE_AND_STORE; ++n;
    }
    if (z) {
        ct[n].texture = s_zcol_ms; ct[n].resolve_texture = s_zcol;
        ct[n].load_op = SDL_GPU_LOADOP_LOAD;
        ct[n].store_op = SDL_GPU_STOREOP_RESOLVE_AND_STORE; ++n;
    }
    pass = SDL_BeginGPURenderPass(cmd, ct, n, NULL);
    if (pass) SDL_EndGPURenderPass(pass);
    if (colour) s_dirty_colour = 0;
    if (z) s_dirty_z = 0;
}

static void gpu_colour_target(SDL_GPUColorTargetInfo* ct)
{
    /* ct[0] the picture, ct[1] the depth as colour. */
    if (s_colour_ms) {
        ct[0].texture = s_colour_ms;
        ct[0].store_op = SDL_GPU_STOREOP_STORE;
        ct[1].texture = s_zcol_ms;
        ct[1].store_op = SDL_GPU_STOREOP_STORE;
        s_dirty_colour = s_dirty_z = 1;
    } else {
        ct[0].texture = s_colour;
        ct[0].store_op = SDL_GPU_STOREOP_STORE;
        ct[1].texture = s_zcol;
        ct[1].store_op = SDL_GPU_STOREOP_STORE;
    }
}

void mgs_gpu_clear(uint32_t argb)
{
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUColorTargetInfo ct[2];
    SDL_GPUDepthStencilTargetInfo ds;
    SDL_GPURenderPass* pass;

    if (!s_dev) return;
    gpu_queue_flush();
    cmd = gpu_cmd();
    if (!cmd) return;

    memset(ct, 0, sizeof ct);
    gpu_colour_target(ct);
    ct[0].clear_color.r = (float)((argb >> 16) & 0xFFu) / 255.0f;
    ct[0].clear_color.g = (float)((argb >> 8) & 0xFFu) / 255.0f;
    ct[0].clear_color.b = (float)(argb & 0xFFu) / 255.0f;
    ct[0].clear_color.a = (float)((argb >> 24) & 0xFFu) / 255.0f;
    ct[0].load_op = SDL_GPU_LOADOP_CLEAR;
    ct[1].clear_color.r = ct[1].clear_color.g = ct[1].clear_color.b = ct[1].clear_color.a = 1.0f;
    ct[1].load_op = SDL_GPU_LOADOP_CLEAR;

    memset(&ds, 0, sizeof ds);
    ds.texture = s_depth;
    ds.clear_depth = 1.0f;
    ds.load_op = SDL_GPU_LOADOP_CLEAR;
    ds.store_op = SDL_GPU_STOREOP_STORE;
    ds.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    ds.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;

    pass = SDL_BeginGPURenderPass(cmd, ct, 2, &ds);
    if (pass) SDL_EndGPURenderPass(pass);
    ++s_frames;
}

/* ---- the base pipeline ------------------------------------------------ */

#if defined(MGS_HAVE_SHADERS)
static const Uint32 k_vert_spv[] =
#include "gx.vert.inc"
;
static const Uint32 k_frag_spv[] =
#include "gx.frag.inc"
;
static const Uint32 k_tev_spv[] =
#include "gxtev.frag.inc"
;
#endif
#if defined(MGS_HAVE_SHADERS) && defined(__has_include)
#if __has_include("gxxf.vert.inc")
#define MGS_HAVE_XF_SHADER 1
static const Uint32 k_xvert_spv[] =
#include "gxxf.vert.inc"
;
#endif
#endif
static SDL_GPUShader* s_xvs;    /* gxxf.vert, the transform-on-GPU path */

static SDL_GPUShader* load_shader(SDL_GPUShaderStage stage,
                                  const Uint32* code, size_t bytes,
                                  Uint32 samplers, Uint32 uniforms)
{
    SDL_GPUShaderCreateInfo si;
    memset(&si, 0, sizeof si);
    si.code = (const Uint8*)code;
    si.code_size = bytes;
    si.entrypoint = "main";
    si.format = SDL_GPU_SHADERFORMAT_SPIRV;
    si.stage = stage;
    si.num_samplers = samplers;
    /* DECLARED, OR THE BLOCK IS NOT THERE. SDL builds the pipeline layout
     * from these counts, not from the SPIR-V: leave it at zero and the
     * uniform buffer has nowhere to bind, which is the same quiet failure
     * as the set-2 sampler mistake - the draw is accepted and every value
     * in the block reads zero. */
    si.num_uniform_buffers = uniforms;
    return SDL_CreateGPUShader(s_dev, &si);
}

/* GX blend factors, in the rasteriser's own numbering.
 *
 * The ids are shared between the two operands and named relative to the
 * OTHER one: 2 is "the other operand's colour" and 3 is one minus it, so
 * GX_BL_SRCCLR and GX_BL_DSTCLR are the same number read from opposite
 * sides. Which side is being translated therefore decides the answer. */
static SDL_GPUBlendFactor gx_factor(unsigned id, int for_src)
{
    switch (id) {
        case 0: return SDL_GPU_BLENDFACTOR_ZERO;
        case 1: return SDL_GPU_BLENDFACTOR_ONE;
        case 2: return for_src ? SDL_GPU_BLENDFACTOR_DST_COLOR
                               : SDL_GPU_BLENDFACTOR_SRC_COLOR;
        case 3: return for_src ? SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR
                               : SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
        case 4: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        case 5: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        case 6: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
        default: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    }
}

/* GX depth comparisons, as `depth_passes` in raster.c encodes them. */
static SDL_GPUCompareOp gx_compare(unsigned f)
{
    switch (f) {
        case 0: return SDL_GPU_COMPAREOP_NEVER;
        case 1: return SDL_GPU_COMPAREOP_LESS;
        case 2: return SDL_GPU_COMPAREOP_EQUAL;
        case 3: return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
        case 4: return SDL_GPU_COMPAREOP_GREATER;
        case 5: return SDL_GPU_COMPAREOP_NOT_EQUAL;
        case 6: return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
        default: return SDL_GPU_COMPAREOP_ALWAYS;
    }
}

static SDL_GPUGraphicsPipeline* pipeline_for(const MgsGpuState* st);

static int build_pipeline(void)
{
#if !defined(MGS_HAVE_SHADERS)
    return 0;
#else
    SDL_GPUSamplerCreateInfo sa;

    if (s_fs) return 1;
    s_vs = load_shader(SDL_GPU_SHADERSTAGE_VERTEX, k_vert_spv,
                       sizeof k_vert_spv, 0, 0);
    /* THE COMBINER, unless it is switched off. MGS_GPU_NOTEV=1 falls back
     * to the base shader - the rasterised colour times one texture - which
     * is what this path drew before the combiner existed. It is here to
     * bisect a fault between "the combiner is wrong" and "everything else
     * on this path is wrong", which is not a distinction a screenshot
     * makes. */
    s_tev_shader = getenv("MGS_GPU_NOTEV") == NULL;
    s_fs = s_tev_shader
         ? load_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, k_tev_spv,
                       sizeof k_tev_spv, MGS_GPU_TEX_UNITS, 1)
         : load_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, k_frag_spv,
                       sizeof k_frag_spv, MGS_GPU_TEX_UNITS, 0);
    if (!s_vs || !s_fs) {
        fprintf(stderr, "[gpu] shader: %s\n", SDL_GetError());
        return 0;
    }
#if defined(MGS_HAVE_XF_SHADER)
    if (s_tev_shader && !(getenv("MGS_GPU_XFORM") && getenv("MGS_GPU_XFORM")[0] == '0')) {
        s_xvs = load_shader(SDL_GPU_SHADERSTAGE_VERTEX, k_xvert_spv,
                            sizeof k_xvert_spv, 0, 1);
        if (!s_xvs) fprintf(stderr, "[gpu] transform shader: %s\n", SDL_GetError());
    }
#endif

    memset(&sa, 0, sizeof sa);
    /* NEAREST and REPEAT is the DEFAULT sampler, used where a draw binds
     * nothing. Every bound texture gets one chosen from its own wrap modes
     * and filter - see sampler_for. A single device-wide sampler made a
     * clamped texture wrap at its edges. */
    sa.min_filter = SDL_GPU_FILTER_NEAREST;
    sa.mag_filter = SDL_GPU_FILTER_NEAREST;
    sa.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sa.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    sa.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    sa.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    s_sampler = SDL_CreateGPUSampler(s_dev, &sa);
    return s_sampler != NULL;
#endif
}

/* GX's wrap modes: 0 clamp, 1 repeat, 2 mirror. Anything else is repeat,
 * which is the hardware's own behaviour for the unused fourth value. */
static SDL_GPUSamplerAddressMode gx_wrap(unsigned m)
{
    switch (m) {
        case 0u: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        case 2u: return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
        default: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    }
}

static SDL_GPUSampler* sampler_for(unsigned ws, unsigned wt, int bilinear)
{
    unsigned idx;
    if (ws > 2u) ws = 1u;
    if (wt > 2u) wt = 1u;
    idx = (ws * 3u + wt) * 2u + (bilinear ? 1u : 0u);
    if (idx >= SAMPLER_SLOTS) return s_sampler;
    if (!s_samplers[idx]) {
        SDL_GPUSamplerCreateInfo sa;
        SDL_GPUFilter f = bilinear ? SDL_GPU_FILTER_LINEAR
                                   : SDL_GPU_FILTER_NEAREST;
        memset(&sa, 0, sizeof sa);
        sa.min_filter = f;
        sa.mag_filter = f;
        sa.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        sa.address_mode_u = gx_wrap(ws);
        sa.address_mode_v = gx_wrap(wt);
        sa.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        s_samplers[idx] = SDL_CreateGPUSampler(s_dev, &sa);
        if (!s_samplers[idx]) return s_sampler;
    }
    return s_samplers[idx];
}

/* The pipeline for one draw state, built on first sight and kept. */
static SDL_GPUGraphicsPipeline* pipeline_for(const MgsGpuState* st)
{
#if !defined(MGS_HAVE_SHADERS)
    (void)st; return NULL;
#else
    SDL_GPUGraphicsPipelineCreateInfo pi;
    SDL_GPUVertexBufferDescription vb;
    SDL_GPUVertexAttribute at[6];
    SDL_GPUColorTargetDescription ct;
    unsigned i, victim = PIPE_SLOTS;

    for (i = 0; i < PIPE_SLOTS; ++i) {
        if (s_pipes[i].used && state_eq(&s_pipes[i].st, st))
            return s_pipes[i].pipe;
        if (!s_pipes[i].used && victim == PIPE_SLOTS) victim = i;
    }
    if (victim == PIPE_SLOTS) return s_pipes[0].pipe;   /* full: reuse */

    memset(&vb, 0, sizeof vb);
    vb.slot = 0;
    vb.pitch = sizeof(MgsGpuVertex);
    vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;

    memset(at, 0, sizeof at);
    at[0].location = 0; at[0].buffer_slot = 0;
    at[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4; at[0].offset = 0;
    at[1].location = 1; at[1].buffer_slot = 0;
    at[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4; at[1].offset = 16;
    at[2].location = 2; at[2].buffer_slot = 0;
    at[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3; at[2].offset = 32;
    at[3].location = 3; at[3].buffer_slot = 0;
    at[3].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3; at[3].offset = 44;
    at[4].location = 4; at[4].buffer_slot = 0;
    at[4].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3; at[4].offset = 56;
    at[5].location = 5; at[5].buffer_slot = 0;
    at[5].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3; at[5].offset = 68;

    memset(&ct, 0, sizeof ct);
    ct.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    if (st->blend_enable) {
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = gx_factor(st->blend_src, 1);
        ct.blend_state.dst_color_blendfactor = gx_factor(st->blend_dst, 0);
        /* GX's subtract mode is dst - src and IGNORES the factors, which is
         * why it is a blend OP here and not a pair of factors. */
        ct.blend_state.color_blend_op = st->blend_sub
            ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
        ct.blend_state.src_alpha_blendfactor = gx_factor(st->blend_src, 1);
        ct.blend_state.dst_alpha_blendfactor = gx_factor(st->blend_dst, 0);
        ct.blend_state.alpha_blend_op = st->blend_sub
            ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
    }
    if (!st->colour_write || !st->alpha_write) {
        /* The game turns colour writes off to lay down depth only, and
         * masks alpha separately - GX has two bits, not one. Without this
         * the depth-only draws paint over the picture, and a colour-only
         * draw overwrites the alpha that the next blend reads. */
        Uint8 m = 0;
        if (st->colour_write) m |= (Uint8)(SDL_GPU_COLORCOMPONENT_R |
                                           SDL_GPU_COLORCOMPONENT_G |
                                           SDL_GPU_COLORCOMPONENT_B);
        if (st->alpha_write)  m |= (Uint8)SDL_GPU_COLORCOMPONENT_A;
        ct.blend_state.enable_color_write_mask = true;
        ct.blend_state.color_write_mask = m;
    }

    memset(&pi, 0, sizeof pi);
    pi.vertex_shader = s_vs;
    pi.fragment_shader = s_fs;
    pi.vertex_input_state.vertex_buffer_descriptions = &vb;
    pi.vertex_input_state.num_vertex_buffers = 1;
    pi.vertex_input_state.vertex_attributes = at;
    pi.vertex_input_state.num_vertex_attributes = 6;
    if (st->xform) {
        /* gxxf.vert's raw vertex: see MgsGpuXVertex. */
        static SDL_GPUVertexAttribute xa[11];
        static const struct { Uint32 off; SDL_GPUVertexElementFormat f; } k[11] = {
            { 0,  SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3 },
            { 12, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3 },
            { 24, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3 },
            { 36, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3 },
            { 48, SDL_GPU_VERTEXELEMENTFORMAT_UINT },
            { 52, SDL_GPU_VERTEXELEMENTFORMAT_UINT },
            { 56, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 },
            { 72, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 },
            { 88, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 },
            { 104, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 },
            { 120, SDL_GPU_VERTEXELEMENTFORMAT_UINT3 },
        };
        unsigned q;
        for (q = 0; q < 11u; ++q) {
            memset(&xa[q], 0, sizeof xa[q]);
            xa[q].location = q; xa[q].buffer_slot = 0;
            xa[q].format = k[q].f; xa[q].offset = k[q].off;
        }
        vb.pitch = sizeof(MgsGpuXVertex);
        pi.vertex_shader = s_xvs;
        pi.vertex_input_state.vertex_attributes = xa;
        pi.vertex_input_state.num_vertex_attributes = 11;
    }
    pi.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    /* GX culls by the sign of the triangle's area and the rasteriser has
     * already expanded strips and fans with the hardware's winding, so the
     * host must not cull again on its own idea of facing. */
    pi.rasterizer_state.cull_mode = st->cull == 1u ? SDL_GPU_CULLMODE_FRONT
                                  : st->cull == 2u ? SDL_GPU_CULLMODE_BACK
                                  : SDL_GPU_CULLMODE_NONE;
    pi.rasterizer_state.front_face = st->front_cw ? SDL_GPU_FRONTFACE_CLOCKWISE
                                                  : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
    pi.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    {
        static SDL_GPUColorTargetDescription two[2];
        two[0] = ct;
        memset(&two[1], 0, sizeof two[1]);
        two[1].format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        two[1].blend_state.enable_color_write_mask = true;
        two[1].blend_state.color_write_mask = st->depth_write
            ? (Uint8)(SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G |
                      SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A) : (Uint8)0;
        pi.target_info.color_target_descriptions = two;
        pi.target_info.num_color_targets = 2;
    }
    pi.target_info.has_depth_stencil_target = true;
    pi.target_info.depth_stencil_format = s_depth_format;
    pi.multisample_state.sample_count = s_samples;
    pi.depth_stencil_state.enable_depth_test = st->depth_test != 0;
    pi.depth_stencil_state.enable_depth_write = st->depth_write != 0;
    pi.depth_stencil_state.compare_op = gx_compare(st->depth_func);

    s_pipes[victim].pipe = SDL_CreateGPUGraphicsPipeline(s_dev, &pi);
    if (!s_pipes[victim].pipe) {
        fprintf(stderr, "[gpu] pipeline: %s\n", SDL_GetError());
        return NULL;
    }
    s_pipes[victim].st = *st;
    s_pipes[victim].used = 1;
    ++s_pipe_builds;
    if (getenv("MGS_TRACE_PIPES"))
        fprintf(stderr, "[gpu] pipeline %llu: xform %u cull %u cw %u blend %u %u/%u z %u%u%u\n",
                (unsigned long long)s_pipe_builds, st->xform, st->cull, st->front_cw,
                st->blend_enable, st->blend_src, st->blend_dst, st->depth_test,
                st->depth_write, st->depth_func);
    return s_pipes[victim].pipe;
#endif
}

/* Upload an RGBA8 image into a new texture, ON A COPY PASS THE CALLER
 * OWNS.
 *
 * The first version gave the upload its own command buffer and submitted it
 * before the draw's. Everything looked right and the texture sampled as
 * ZERO: the geometry appeared, in black, because `texture()` returned
 * vec4(0). Uploading and drawing in ONE command buffer is SDL's documented
 * pattern and removes the question of what is ordered against what.
 *
 * A NULL image gives a single white texel so an untextured draw uses the
 * same pipeline. */
static SDL_GPUTexture* upload_texture(SDL_GPUCopyPass* pass,
                                      SDL_GPUTransferBuffer** xfer_out,
                                      const uint32_t* px, unsigned w,
                                      unsigned h)
{
    SDL_GPUTextureCreateInfo ci;
    SDL_GPUTransferBufferCreateInfo tb;
    SDL_GPUTransferBuffer* xfer;
    SDL_GPUTextureTransferInfo src;
    SDL_GPUTextureRegion dst;
    SDL_GPUTexture* tex;
    uint32_t white = 0xFFFFFFFFu;
    void* map;

    if (!px || !w || !h) { px = &white; w = 1; h = 1; }

    memset(&ci, 0, sizeof ci);
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    /* B8G8R8A8, WHICH IS WHAT OUR TEXELS ALREADY ARE.
     *
     * A decoded texel is a uint32_t 0xAARRGGBB, and on a little-endian host
     * that sits in memory as BB GG RR AA - which is exactly B8G8R8A8_UNORM.
     * Declaring the texture R8G8B8A8 meant every upload ran a per-pixel
     * shuffle to reorder bytes that were already in the right order: 229,000
     * iterations for a 512x448 surface, and 2% of the whole program. With
     * the format that matches, the upload is a memcpy.
     *
     * The shader needs no change: the format describes the memory layout, so
     * the sampler still returns the same RGBA. */
    ci.format = s_tex_format;
    ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = w; ci.height = h;
    ci.layer_count_or_depth = 1; ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    tex = (SDL_GPUTexture*)bin_take(1, w, h);
    if (!tex) {
        tex = SDL_CreateGPUTexture(s_dev, &ci);
        if (!tex) return NULL;
        reg_note(tex, w, h);
    }

    memset(&tb, 0, sizeof tb);
    tb.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    tb.size = w * h * 4u;
    xfer = (SDL_GPUTransferBuffer*)bin_take(0, tb.size, 0);
    if (!xfer) {
        xfer = SDL_CreateGPUTransferBuffer(s_dev, &tb);
        if (!xfer) { SDL_ReleaseGPUTexture(s_dev, tex); return NULL; }
        reg_note(xfer, tb.size, 0);
    }

    map = SDL_MapGPUTransferBuffer(s_dev, xfer, true);
    if (map) {
        if (s_tex_format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM) {
            memcpy(map, px, (size_t)w * h * 4u);
        } else {
            /* The driver does not take B8G8R8A8, so the bytes have to be
             * reordered after all. Kept so an unusual device still draws. */
            unsigned i2;
            uint8_t* o = (uint8_t*)map;
            for (i2 = 0; i2 < w * h; ++i2) {      /* ARGB in, RGBA8 out */
                uint32_t c = px[i2];
                o[i2 * 4u + 0u] = (uint8_t)((c >> 16) & 0xFFu);
                o[i2 * 4u + 1u] = (uint8_t)((c >> 8) & 0xFFu);
                o[i2 * 4u + 2u] = (uint8_t)(c & 0xFFu);
                o[i2 * 4u + 3u] = (uint8_t)((c >> 24) & 0xFFu);
            }
        }
        SDL_UnmapGPUTransferBuffer(s_dev, xfer);
    }

    memset(&src, 0, sizeof src);
    src.transfer_buffer = xfer;
    src.pixels_per_row = w;
    src.rows_per_layer = h;
    memset(&dst, 0, sizeof dst);
    dst.texture = tex;
    dst.w = w; dst.h = h; dst.d = 1;
    SDL_UploadToGPUTexture(pass, &src, &dst, true);

    *xfer_out = xfer;
    return tex;
}

/* ---- the texture cache, GPU side --------------------------------------
 *
 * The decoded-texel cache in gx/texture.c answers "what does this texture
 * look like"; this one answers "is it already on the GPU". They are
 * different questions with different lifetimes: a texture can be a cache
 * hit on the CPU side and still need uploading the first time the GPU sees
 * it.
 *
 * Keyed on the CONTENT hash the CPU cache already computes, so the same art
 * bound from two addresses uploads once, and a video frame that genuinely
 * changed gets a new entry rather than a stale one.
 */
/* 256 was too few: the hallway binds more than that in a frame, so the
 * least recently used was always the next one needed and ~90 textures were
 * uploaded again every frame (4,400 per 50 frames, the GPU's readback
 * waiting behind them). Now 2048, held to a byte budget (MGS_GPU_TEX_MB,
 * default 512), and found through an index instead of a scan per bind. */
#define GPU_TEX_SLOTS 2048u
#define GPU_TEX_INDEX 8192u

static uint16_t s_gidx[GPU_TEX_INDEX];      /* key hash -> slot + 1 */
static uint64_t s_gtex_bytes, s_gtex_budget;

static struct {
    uint64_t        key;
    SDL_GPUTexture* tex;
    uint64_t        used;
    uint64_t        bytes;
    uint32_t        copy_addr;   /* a render-to-texture copy's destination, else 0 */
    unsigned        copy_w, copy_h;
} s_gtex[GPU_TEX_SLOTS];

/* THE NEXT COPY'S DESTINATION. A copy to an address makes every earlier
 * copy to it dead - the game samples the newest - so its texture is taken
 * over in place instead of a new one being made. Making and destroying a
 * Vulkan texture per copy was most of the render thread's time in busy
 * cutscenes (gdb: VULKAN_CreateTexture/DestroyTexture in 60% of samples). */
static uint32_t s_next_copy_addr;
void mgs_gpu_next_copy_addr(uint32_t addr) { s_next_copy_addr = addr & 0x01FFFFFFu; }
static uint64_t s_gtex_clock;
static uint64_t s_uploads, s_cache_hits;

/* COPY TEXTURES ARE KEPT, NOT REMADE.
 *
 * Every render-to-texture copy made a texture and the copy it replaced was
 * destroyed: several Vulkan allocations and frees a frame, and the frees
 * landed in the submit that the render thread waits on - a third of its
 * time in the hallway. A replaced copy's texture now goes back to a pool,
 * and the next copy of the same size takes it. Safe because a copy only
 * happens after every queued draw has been recorded (gpu_queue_flush), so
 * anything that sampled the old contents is ahead of the new copy in the
 * same queue. */
#define COPY_POOL 32u
static struct { SDL_GPUTexture* tex; unsigned w, h; int free_; } s_cpool[COPY_POOL];

static SDL_GPUTexture* copy_pool_take(unsigned w, unsigned h)
{
    unsigned i;
    for (i = 0; i < COPY_POOL; ++i)
        if (s_cpool[i].tex && s_cpool[i].free_ && s_cpool[i].w == w && s_cpool[i].h == h) {
            s_cpool[i].free_ = 0;
            return s_cpool[i].tex;
        }
    return NULL;
}

static void copy_pool_note(SDL_GPUTexture* t, unsigned w, unsigned h)
{
    unsigned i;
    for (i = 0; i < COPY_POOL; ++i)
        if (!s_cpool[i].tex) { s_cpool[i].tex = t; s_cpool[i].w = w; s_cpool[i].h = h; s_cpool[i].free_ = 0; return; }
}

/* 1 if the texture belongs to the pool (and is now free for reuse). */
static int copy_pool_give(SDL_GPUTexture* t)
{
    unsigned i;
    for (i = 0; i < COPY_POOL; ++i)
        if (s_cpool[i].tex == t) { s_cpool[i].free_ = 1; return 1; }
    return 0;
}

static unsigned gidx_of(uint64_t key)
{
    key ^= key >> 29; key *= 0xBF58476D1CE4E5B9ull; key ^= key >> 32;
    return (unsigned)(key & (GPU_TEX_INDEX - 1u));
}

/* Make room for `need` more bytes: the least recently used go first, the
 * ones not used for a while only (a draw this frame may still need them). */
static void gtex_keep_budget(uint64_t need)
{
    if (!s_gtex_budget) {
        const char* e = getenv("MGS_GPU_TEX_MB");
        uint64_t mb = e && *e ? strtoull(e, NULL, 10) : (mgs_texpack_active() ? 2048u : 512u);
        if (mb < 64u) mb = 64u;
        s_gtex_budget = mb << 20;
    }
    while (s_gtex_bytes + need > s_gtex_budget) {
        unsigned i, v = GPU_TEX_SLOTS;
        uint64_t oldest = ~0ull;
        for (i = 0; i < GPU_TEX_SLOTS; ++i)
            if (s_gtex[i].tex && s_gtex[i].key && s_gtex[i].used < oldest) {
                oldest = s_gtex[i].used; v = i;
            }
        if (v == GPU_TEX_SLOTS || s_gtex_clock - oldest < 512u) break;
        {
            unsigned pi;
            for (pi = 0; pi < COPY_POOL; ++pi)
                if (s_cpool[pi].tex == s_gtex[v].tex) s_cpool[pi].tex = NULL;
        }
        gpu_retire(NULL, s_gtex[v].tex);
        s_gtex_bytes -= s_gtex[v].bytes;
        s_gtex[v].tex = NULL;
        s_gtex[v].key = 0;
        s_gtex[v].bytes = 0;
    }
}

static SDL_GPUTexture* cached_texture(SDL_GPUCopyPass* pass,
                                      SDL_GPUTransferBuffer** xfer_out,
                                      const uint32_t* px, unsigned w,
                                      unsigned h, uint64_t key)
{
    unsigned i, victim = 0;
    uint64_t oldest = ~0ull;

    *xfer_out = NULL;
    /* NOTHING BOUND: one white texel, made once.
     *
     * The shader samples all four units unconditionally, so an untextured
     * unit still needs a texture - and uploading a fresh 1x1 for each of
     * them on every draw is what took the upload count from 9,748 to
     * 85,591 the moment there were four units instead of one. It is the
     * same texel every time; there is no reason for it to be a different
     * object every time. */
    if (!px || !w || !h) {
        if (!s_white) {
            SDL_GPUTransferBuffer* wx = NULL;
            s_white = upload_texture(pass, &wx, NULL, 0, 0);
            if (wx) SDL_ReleaseGPUTransferBuffer(s_dev, wx);
            ++s_uploads;
        }
        return s_white;
    }
    if (key) {
        unsigned h = gidx_of(key), si = s_gidx[h];
        if (si && s_gtex[si - 1u].tex && s_gtex[si - 1u].key == key) {
            s_gtex[si - 1u].used = ++s_gtex_clock;
            ++s_cache_hits;
            return s_gtex[si - 1u].tex;
        }
        for (i = 0; i < GPU_TEX_SLOTS; ++i) {
            if (s_gtex[i].tex && s_gtex[i].key == key) {
                s_gtex[i].used = ++s_gtex_clock;
                s_gidx[h] = (uint16_t)(i + 1u);
                ++s_cache_hits;
                return s_gtex[i].tex;
            }
        }
    }
    gtex_keep_budget((uint64_t)w * h * 4u);
    for (i = 0; i < GPU_TEX_SLOTS; ++i) {
        if (!s_gtex[i].tex) { victim = i; oldest = 0; break; }
        if (s_gtex[i].used < oldest) { oldest = s_gtex[i].used; victim = i; }
    }
    {
        SDL_GPUTexture* t = upload_texture(pass, xfer_out, px, w, h);
        if (!t) return NULL;
        ++s_uploads;
        if (key) {
            if (s_gtex[victim].tex) {
                unsigned pi;
                for (pi = 0; pi < COPY_POOL; ++pi)
                    if (s_cpool[pi].tex == s_gtex[victim].tex) s_cpool[pi].tex = NULL;
                gpu_retire(NULL, s_gtex[victim].tex);   /* a queued draw may use it */
            }
            s_gtex_bytes -= s_gtex[victim].tex ? s_gtex[victim].bytes : 0u;
            s_gtex[victim].tex = t;
            s_gtex[victim].key = key;
            s_gtex[victim].used = ++s_gtex_clock;
            s_gtex[victim].copy_addr = 0;
            s_gtex[victim].bytes = (uint64_t)w * h * 4u;
            s_gtex_bytes += s_gtex[victim].bytes;
            s_gidx[gidx_of(key)] = (uint16_t)(victim + 1u);
        }
        return t;
    }
}

/* ONE COPY PASS AND ONE RENDER PASS FOR MANY BATCHES.
 *
 * Every batch used to be a copy pass (its vertices, its textures) followed
 * by a render pass of one draw. Each switch between the two is a barrier -
 * on the PS5's driver a cache flush and a wait - and a frame has hundreds of
 * batches, which is where the time went in busy scenes. Batches are now
 * queued: textures are uploaded into a copy pass kept open while they
 * arrive (their texels are only valid now), vertices are gathered on the
 * CPU, and when something needs the picture - a copy, a clear, a readback,
 * the end of the frame - one upload and one render pass record them all. */
typedef struct QueuedDraw {
    SDL_GPUGraphicsPipeline* pipe;
    Uint32                   first, count;
    int                      xform;    /* indexed raw vertices, gxxf.vert */
    unsigned                 xf;       /* index into s_qxf */
    uint64_t                 xf_key, tev_key;
    SDL_GPUTexture*          tex[MGS_GPU_TEX_UNITS];
    SDL_GPUSampler*          smp[MGS_GPU_TEX_UNITS];
    unsigned                 tev;      /* index into s_qtev */
} QueuedDraw;
static QueuedDraw*      s_q;
static unsigned         s_qn, s_qcap;
static MgsGpuVertex*    s_qv;
static unsigned         s_qvn, s_qvcap;
static MgsGpuTev*       s_qtev;
static unsigned         s_qtevn, s_qtevcap;
static SDL_GPUCopyPass* s_qcp;
/* The transform-on-GPU path's share of the queue. */
static MgsGpuXVertex*   s_qxv;
static unsigned         s_qxvn, s_qxvcap;
static uint32_t*        s_qi;
static unsigned         s_qin, s_qicap;
static MgsGpuXf*        s_qxf;
static unsigned         s_qxfn, s_qxfcap;
static SDL_GPUBuffer*         s_xvbuf;
static unsigned               s_xvbuf_verts;
static SDL_GPUBuffer*         s_ibuf;
static unsigned               s_ibuf_n;
static SDL_GPUTransferBuffer* s_xvtx_xfer;
static Uint32                 s_xvtx_xfer_bytes;
static SDL_GPUTransferBuffer* s_idx_xfer;
static Uint32                 s_idx_xfer_bytes;
uint64_t g_mgs_gpu_xdraws, g_mgs_gpu_xmerged;
#define s_xdraws g_mgs_gpu_xdraws
#define s_xmerged g_mgs_gpu_xmerged

/* A buffer of at least `bytes`, and a transfer buffer to fill it from,
 * grown (never shrunk) as the queue needs. */
static int ensure_buffer(SDL_GPUBuffer** b, unsigned* have, unsigned want,
                         SDL_GPUBufferUsageFlags usage,
                         SDL_GPUTransferBuffer** x, Uint32* xbytes)
{
    if (*have < want) {
        SDL_GPUBufferCreateInfo bi;
        unsigned n = want < 262144u ? 262144u : want * 2u;
        if (*b) SDL_ReleaseGPUBuffer(s_dev, *b);
        memset(&bi, 0, sizeof bi);
        bi.usage = usage;
        bi.size = (Uint32)n;
        *b = SDL_CreateGPUBuffer(s_dev, &bi);
        *have = *b ? n : 0u;
    }
    if (*xbytes < *have) {
        SDL_GPUTransferBufferCreateInfo tb;
        if (*x) SDL_ReleaseGPUTransferBuffer(s_dev, *x);
        memset(&tb, 0, sizeof tb);
        tb.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tb.size = (Uint32)*have;
        *x = SDL_CreateGPUTransferBuffer(s_dev, &tb);
        *xbytes = *x ? tb.size : 0u;
    }
    return *b && *x;
}

static int upload_buffer(SDL_GPUTransferBuffer* x, SDL_GPUBuffer* b,
                         const void* data, Uint32 bytes)
{
    SDL_GPUTransferBufferLocation src;
    SDL_GPUBufferRegion dst;
    void* map;
    if (!bytes) return 1;
    map = SDL_MapGPUTransferBuffer(s_dev, x, true);
    if (!map) return 0;
    memcpy(map, data, bytes);
    SDL_UnmapGPUTransferBuffer(s_dev, x);
    memset(&src, 0, sizeof src);
    src.transfer_buffer = x;
    memset(&dst, 0, sizeof dst);
    dst.buffer = b;
    dst.size = bytes;
    SDL_UploadToGPUBuffer(s_qcp, &src, &dst, true);
    return 1;
}
#define QUEUE_MAX_DRAWS 4096u
#define QUEUE_MAX_VERTS (1u << 20)

static int grow(void** p, unsigned* cap, unsigned need, size_t elem)
{
    unsigned nc;
    void* n;
    if (need <= *cap) return 1;
    nc = *cap ? *cap : 256u;
    while (nc < need) nc *= 2u;
    n = realloc(*p, (size_t)nc * elem);
    if (!n) return 0;
    *p = n; *cap = nc;
    return 1;
}

static void gpu_queue_flush(void)
{
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUColorTargetInfo ct[2];
    SDL_GPURenderPass* pass;
    SDL_GPUBufferBinding bind;
    SDL_GPUTextureSamplerBinding tsb[MGS_GPU_TEX_UNITS];
    SDL_GPUGraphicsPipeline* bound = NULL;
    unsigned i, u, last_tev = ~0u;
    Uint32 vbytes;

    if (!s_dev) return;
    cmd = s_cmd;
    if (!s_qn) {
        if (s_qcp) { SDL_EndGPUCopyPass(s_qcp); s_qcp = NULL; }
        return;
    }
    if (!cmd || !s_qcp) { s_qn = s_qvn = s_qtevn = s_qxvn = s_qin = s_qxfn = 0; return; }

    vbytes = (Uint32)(s_qvn * sizeof(MgsGpuVertex));
    if (s_vbuf_verts < s_qvn) {
        SDL_GPUBufferCreateInfo bi;
        unsigned want = s_qvn < 65536u ? 65536u : s_qvn;
        if (s_vbuf) SDL_ReleaseGPUBuffer(s_dev, s_vbuf);
        memset(&bi, 0, sizeof bi);
        bi.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        bi.size = (Uint32)(want * sizeof(MgsGpuVertex));
        s_vbuf = SDL_CreateGPUBuffer(s_dev, &bi);
        s_vbuf_verts = s_vbuf ? want : 0u;
    }
    if (s_vtx_xfer_bytes < vbytes) {
        SDL_GPUTransferBufferCreateInfo tb;
        if (s_vtx_xfer) SDL_ReleaseGPUTransferBuffer(s_dev, s_vtx_xfer);
        memset(&tb, 0, sizeof tb);
        tb.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        tb.size = s_vbuf_verts * (Uint32)sizeof(MgsGpuVertex);
        s_vtx_xfer = SDL_CreateGPUTransferBuffer(s_dev, &tb);
        s_vtx_xfer_bytes = s_vtx_xfer ? tb.size : 0u;
    }
    if (s_vbuf && s_vtx_xfer) {
        SDL_GPUTransferBufferLocation src;
        SDL_GPUBufferRegion dst;
        void* map = SDL_MapGPUTransferBuffer(s_dev, s_vtx_xfer, true);
        if (map) memcpy(map, s_qv, vbytes);
        SDL_UnmapGPUTransferBuffer(s_dev, s_vtx_xfer);
        memset(&src, 0, sizeof src);
        src.transfer_buffer = s_vtx_xfer;
        memset(&dst, 0, sizeof dst);
        dst.buffer = s_vbuf;
        dst.size = vbytes;
        SDL_UploadToGPUBuffer(s_qcp, &src, &dst, true);
    }
    if (s_qxvn) {
        if (!ensure_buffer(&s_xvbuf, &s_xvbuf_verts, s_qxvn * (unsigned)sizeof(MgsGpuXVertex),
                           SDL_GPU_BUFFERUSAGE_VERTEX, &s_xvtx_xfer, &s_xvtx_xfer_bytes) ||
            !ensure_buffer(&s_ibuf, &s_ibuf_n, s_qin * 4u,
                           SDL_GPU_BUFFERUSAGE_INDEX, &s_idx_xfer, &s_idx_xfer_bytes) ||
            !upload_buffer(s_xvtx_xfer, s_xvbuf, s_qxv, (Uint32)(s_qxvn * sizeof(MgsGpuXVertex))) ||
            !upload_buffer(s_idx_xfer, s_ibuf, s_qi, (Uint32)(s_qin * 4u))) {
            SDL_EndGPUCopyPass(s_qcp);
            s_qcp = NULL;
            s_qn = s_qvn = s_qtevn = s_qxvn = s_qin = s_qxfn = 0;
            return;
        }
    }
    SDL_EndGPUCopyPass(s_qcp);
    s_qcp = NULL;
    if (!s_vbuf || !s_vtx_xfer) { s_qn = s_qvn = s_qtevn = s_qxvn = s_qin = s_qxfn = 0; return; }

    memset(ct, 0, sizeof ct);
    gpu_colour_target(ct);
    ct[0].load_op = SDL_GPU_LOADOP_LOAD;
    ct[1].load_op = SDL_GPU_LOADOP_LOAD;
    {
        SDL_GPUDepthStencilTargetInfo ds;
        memset(&ds, 0, sizeof ds);
        ds.texture = s_depth;
        ds.load_op = SDL_GPU_LOADOP_LOAD;
        ds.store_op = SDL_GPU_STOREOP_STORE;
        ds.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        ds.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        pass = SDL_BeginGPURenderPass(cmd, ct, 2, &ds);
    }
    if (pass) {
        memset(&bind, 0, sizeof bind);
        bind.buffer = s_vbuf;
        unsigned last_xf = ~0u;
        int bound_tex_valid = 0;
        memset(tsb, 0, sizeof tsb);
        for (i = 0; i < s_qn; ++i) {
            const QueuedDraw* d = &s_q[i];
            if (d->pipe != bound) {
                SDL_BindGPUGraphicsPipeline(pass, d->pipe);
                if (d->xform) {
                    SDL_GPUBufferBinding xb, ib;
                    memset(&xb, 0, sizeof xb);
                    xb.buffer = s_xvbuf;
                    memset(&ib, 0, sizeof ib);
                    ib.buffer = s_ibuf;
                    SDL_BindGPUVertexBuffers(pass, 0, &xb, 1);
                    SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                } else
                    SDL_BindGPUVertexBuffers(pass, 0, &bind, 1);
                bound = d->pipe;
            }
            if (d->xform && d->xf != last_xf) {
                SDL_PushGPUVertexUniformData(cmd, 0, &s_qxf[d->xf],
                                             (Uint32)sizeof(MgsGpuXf));
                last_xf = d->xf;
            }
            {   /* Only when they change: most draws keep their textures. */
                int same = (i > 0u && bound_tex_valid);
                for (u = 0; u < MGS_GPU_TEX_UNITS; ++u) {
                    if (tsb[u].texture != d->tex[u] || tsb[u].sampler != d->smp[u]) same = 0;
                    tsb[u].texture = d->tex[u];
                    tsb[u].sampler = d->smp[u];
                }
                if (!same) SDL_BindGPUFragmentSamplers(pass, 0, tsb, MGS_GPU_TEX_UNITS);
                bound_tex_valid = 1;
            }
            if (s_tev_shader && d->tev != last_tev) {
                SDL_PushGPUFragmentUniformData(cmd, 0, &s_qtev[d->tev],
                                               (Uint32)sizeof(MgsGpuTev));
                last_tev = d->tev;
            }
            if (d->xform)
                SDL_DrawGPUIndexedPrimitives(pass, d->count, 1, d->first, 0, 0);
            else
                SDL_DrawGPUPrimitives(pass, d->count, 1, d->first, 0);
        }
        SDL_EndGPURenderPass(pass);
    }
    s_qn = s_qvn = s_qtevn = s_qxvn = s_qin = s_qxfn = 0;
    /* Hand the work over now: the GPU draws this while the CPU gathers the
     * next lot, and flushes are few - a handful a frame. */
    {
        SDL_GPUCommandBuffer* c = s_cmd;
        s_cmd = NULL;
        s_since_submit = 0;
        if (c) {
            uint64_t t0 = timing_on() ? now_ns() : 0ull;
            SDL_SubmitGPUCommandBuffer(c);
            if (timing_on()) { s_ns_submit += now_ns() - t0; ++s_n_submit; }
        }
        gpu_retire_all();
    }
}

static int mgs_gpu_draw_keyed(const MgsGpuVertex* verts, unsigned count,
                              const MgsGpuBind* binds,
                              const MgsGpuState* st, const MgsGpuTev* tv)
{
    static const MgsGpuTev k_default;   /* zeroed: unconfigured */
    SDL_GPUGraphicsPipeline* pipe;
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUTexture* t[MGS_GPU_TEX_UNITS];
    SDL_GPUTransferBuffer* tex_xfer[MGS_GPU_TEX_UNITS];
    QueuedDraw* d;
    unsigned u;
    int all_bound = 1;

    if (!s_dev || !verts || count < 3u) return 0;
    {   /* MGS_GPU_NULL: everything up to the GPU, nothing sent - for timing
         * the CPU side of the draw on a machine whose GPU is software. */
        static int nul = -1;
        if (nul < 0) nul = getenv("MGS_GPU_NULL") != NULL;
        if (nul) return 1;
    }
    if (!build_pipeline()) return 0;
    pipe = pipeline_for(st);
    if (!pipe) return 0;
    if (s_qn >= QUEUE_MAX_DRAWS || s_qvn + count > QUEUE_MAX_VERTS) gpu_queue_flush();
    if (!grow((void**)&s_q, &s_qcap, s_qn + 1u, sizeof *s_q) ||
        !grow((void**)&s_qv, &s_qvcap, s_qvn + count, sizeof *s_qv) ||
        !grow((void**)&s_qtev, &s_qtevcap, s_qtevn + 1u, sizeof *s_qtev))
        return 0;

    cmd = gpu_cmd();
    if (!cmd) return 0;
    if (!s_qcp) s_qcp = SDL_BeginGPUCopyPass(cmd);
    if (!s_qcp) return 0;
    for (u = 0; u < MGS_GPU_TEX_UNITS; ++u) {
        tex_xfer[u] = NULL;
        t[u] = cached_texture(s_qcp, &tex_xfer[u], binds[u].texels,
                              binds[u].w, binds[u].h, binds[u].key);
        if (!t[u]) all_bound = 0;
        /* Freed after the submit, which is after the draw that uses it. */
        gpu_retire(tex_xfer[u],
                   (t[u] && t[u] != s_white && !binds[u].key) ? t[u] : NULL);
    }
    if (!all_bound) return 0;

    d = &s_q[s_qn];
    d->pipe = pipe;
    d->first = s_qvn;
    d->count = count;
    d->xform = 0;
    for (u = 0; u < MGS_GPU_TEX_UNITS; ++u) {
        d->tex[u] = t[u];
        d->smp[u] = binds[u].texels
                  ? sampler_for(binds[u].wrap_s, binds[u].wrap_t, binds[u].bilinear)
                  : s_sampler;
    }
    if (s_qtevn && memcmp(&s_qtev[s_qtevn - 1u], tv ? tv : &k_default, sizeof(MgsGpuTev)) == 0) {
        d->tev = s_qtevn - 1u;
    } else {
        s_qtev[s_qtevn] = tv ? *tv : k_default;
        d->tev = s_qtevn++;
    }
    memcpy(&s_qv[s_qvn], verts, (size_t)count * sizeof *verts);
    s_qvn += count;
    ++s_qn;
    s_dirty_colour = s_dirty_z = s_colour_ms ? 1 : 0;
    ++s_frames;
    return 1;
}

int mgs_gpu_xform_available(void)
{
    if (!s_dev || !build_pipeline()) return 0;
    return s_xvs != NULL;
}

int mgs_gpu_xdraw(const MgsGpuXVertex* verts, unsigned nverts,
                  const uint32_t* idx, unsigned nidx,
                  const MgsGpuBind* binds, const MgsGpuState* st,
                  const MgsGpuTev* tv, uint64_t tev_key,
                  const MgsGpuXf* xf, uint64_t xf_key)
{
    static const MgsGpuTev k_default;
    SDL_GPUGraphicsPipeline* pipe;
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUTexture* t[MGS_GPU_TEX_UNITS];
    SDL_GPUSampler* smp[MGS_GPU_TEX_UNITS];
    SDL_GPUTransferBuffer* tex_xfer[MGS_GPU_TEX_UNITS];
    QueuedDraw* d;
    unsigned u, i, base;
    int all_bound = 1;

    if (!s_dev || !verts || !idx || nidx < 3u || !xf) return 0;

    {
        static int nul = -1;
        if (nul < 0) nul = getenv("MGS_GPU_NULL") != NULL;
        if (nul) return 1;
    }
    if (!build_pipeline() || !s_xvs) return 0;
    /* Anything gathered on the per-triangle path was submitted before this
     * and must be drawn before it. */
    mgs_gpu_batch_flush();
    pipe = pipeline_for(st);
    if (!pipe) return 0;
    if (s_qn >= QUEUE_MAX_DRAWS || s_qxvn + nverts > QUEUE_MAX_VERTS ||
        s_qin + nidx > QUEUE_MAX_VERTS * 2u)
        gpu_queue_flush();
    if (!grow((void**)&s_q, &s_qcap, s_qn + 1u, sizeof *s_q) ||
        !grow((void**)&s_qxv, &s_qxvcap, s_qxvn + nverts, sizeof *s_qxv) ||
        !grow((void**)&s_qi, &s_qicap, s_qin + nidx, sizeof *s_qi) ||
        !grow((void**)&s_qxf, &s_qxfcap, s_qxfn + 1u, sizeof *s_qxf) ||
        !grow((void**)&s_qtev, &s_qtevcap, s_qtevn + 1u, sizeof *s_qtev))
        return 0;

    cmd = gpu_cmd();
    if (!cmd) return 0;
    if (!s_qcp) s_qcp = SDL_BeginGPUCopyPass(cmd);
    if (!s_qcp) return 0;
    for (u = 0; u < MGS_GPU_TEX_UNITS; ++u) {
        tex_xfer[u] = NULL;
        t[u] = cached_texture(s_qcp, &tex_xfer[u], binds[u].texels,
                              binds[u].w, binds[u].h, binds[u].key);
        if (!t[u]) all_bound = 0;
        gpu_retire(tex_xfer[u],
                   (t[u] && t[u] != s_white && !binds[u].key) ? t[u] : NULL);
        smp[u] = binds[u].texels
               ? sampler_for(binds[u].wrap_s, binds[u].wrap_t, binds[u].bilinear)
               : s_sampler;
    }
    if (!all_bound) return 0;

    base = s_qxvn;
    memcpy(&s_qxv[s_qxvn], verts, (size_t)nverts * sizeof *verts);
    s_qxvn += nverts;

    /* THE SAME DRAW AS THE ONE BEFORE IT: one more run of indices. */
    if (s_qn) {
        QueuedDraw* p = &s_q[s_qn - 1u];
        int same = p->xform && p->pipe == pipe && p->xf_key == xf_key &&
                   p->tev_key == tev_key && p->first + p->count == s_qin;
        for (u = 0; same && u < MGS_GPU_TEX_UNITS; ++u)
            if (p->tex[u] != t[u] || p->smp[u] != smp[u]) same = 0;
        if (same) {
            for (i = 0; i < nidx; ++i) s_qi[s_qin + i] = base + idx[i];
            s_qin += nidx;
            p->count += nidx;
            ++s_xmerged;
            s_dirty_colour = s_dirty_z = s_colour_ms ? 1 : 0;
            return 1;
        }
    }

    d = &s_q[s_qn];
    d->pipe = pipe;
    d->xform = 1;
    d->first = s_qin;
    d->count = nidx;
    d->xf_key = xf_key;
    d->tev_key = tev_key;
    for (u = 0; u < MGS_GPU_TEX_UNITS; ++u) { d->tex[u] = t[u]; d->smp[u] = smp[u]; }
    if (s_qtevn && memcmp(&s_qtev[s_qtevn - 1u], tv ? tv : &k_default, sizeof(MgsGpuTev)) == 0) {
        d->tev = s_qtevn - 1u;
    } else {
        s_qtev[s_qtevn] = tv ? *tv : k_default;
        d->tev = s_qtevn++;
    }
    {
        unsigned j;
        for (j = s_qn; j > 0u; --j)
            if (s_q[j - 1u].xform) break;
        if (j > 0u && s_q[j - 1u].xf_key == xf_key) d->xf = s_q[j - 1u].xf;
        else { s_qxf[s_qxfn] = *xf; d->xf = s_qxfn++; }
    }
    for (i = 0; i < nidx; ++i) s_qi[s_qin + i] = base + idx[i];
    s_qin += nidx;
    ++s_qn;
    ++s_xdraws;
    s_dirty_colour = s_dirty_z = s_colour_ms ? 1 : 0;
    ++s_frames;
    return 1;
}

int mgs_gpu_draw(const MgsGpuVertex* verts, unsigned count,
                 const uint32_t* tex, unsigned tex_w, unsigned tex_h)
{
    /* The plain entry point, for the test: opaque, depth on, less-or-equal,
     * which is the power-on state. */
    MgsGpuState st;
    MgsGpuBind  binds[MGS_GPU_TEX_UNITS];
    memset(&st, 0, sizeof st);
    memset(binds, 0, sizeof binds);
    binds[0].texels = tex; binds[0].w = tex_w; binds[0].h = tex_h;
    st.depth_test = 1; st.depth_write = 1; st.depth_func = 3;
    st.colour_write = 1; st.alpha_write = 1;
    return mgs_gpu_draw_keyed(verts, count, binds, &st, NULL);
}

/* ---- batching --------------------------------------------------------- */

#define BATCH_MAX 65536u        /* vertices, so 21,845 triangles */

static MgsGpuVertex* s_batch;
static unsigned      s_batch_n;
static MgsGpuBind    s_batch_binds[MGS_GPU_TEX_UNITS];
static MgsGpuState   s_batch_state;
static int           s_batch_has;
static uint64_t      s_batch_tris, s_batch_flushes;
static MgsGpuTev     s_batch_tev;
static uint64_t      s_batch_tev_key;
static int           s_batch_tev_has;

static int binds_eq(const MgsGpuBind* a, const MgsGpuBind* b)
{
    unsigned u;
    for (u = 0; u < MGS_GPU_TEX_UNITS; ++u) {
        /* The KEY, not the pointer: the same art bound twice is one upload,
         * and a re-decoded video frame is a different one at the same
         * address. A key of 0 means nothing is bound, and then the pointer
         * has to agree too - both NULL - or two different untextured units
         * would look equal. */
        if (a[u].key != b[u].key) return 0;
        if (!a[u].key && a[u].texels != b[u].texels) return 0;
        /* And how it is sampled: the sampler is bound with the texture, so
         * the same art with a different wrap mode is a different draw. */
        if (a[u].wrap_s != b[u].wrap_s || a[u].wrap_t != b[u].wrap_t ||
            a[u].bilinear != b[u].bilinear) return 0;
    }
    return 1;
}

void mgs_gpu_batch_flush(void)
{
    if (!s_dev || !s_batch_n) { s_batch_n = 0; s_batch_has = 0; return; }
    mgs_gpu_draw_keyed(s_batch, s_batch_n, s_batch_binds, &s_batch_state,
                       s_batch_tev_has ? &s_batch_tev : NULL);
    s_batch_tris += s_batch_n / 3u;
    ++s_batch_flushes;
    s_batch_n = 0;
    s_batch_has = 0;

    /* KEEP THE GPU WORKING WHILE THE CPU RECORDS.
     *
     * One command buffer per batch made a kernel call per batch: 4.5% of
     * the program in `ioctl`. Holding a single buffer for the whole frame
     * removed that, and cost as much again at the other end - nothing was
     * submitted until the readback, so the GPU sat idle through the frame
     * and the fence then waited for all of it. Readback went from 133 ms
     * per fifty frames to 284 ms and the frame rate did not move.
     *
     * So: submit every few batches. The GPU has work in flight while the
     * CPU records the next batches, and the kernel calls still drop by
     * most of the original factor. */

}

void mgs_gpu_batch_tri(const MgsGpuVertex* a, const MgsGpuVertex* b,
                       const MgsGpuVertex* c,
                       const MgsGpuBind* binds, const MgsGpuState* state,
                       const MgsGpuTev* tev, uint64_t tev_key)
{
    if (!s_dev) return;
    if (!s_batch) {
        s_batch = (MgsGpuVertex*)malloc(BATCH_MAX * sizeof(MgsGpuVertex));
        if (!s_batch) return;
    }
    /* ANY of the four textures changing ends this batch, as does a change
     * of draw state, of combiner, or a full batch.
     *
     * The state has to be part of that test because blending and the depth
     * comparison are baked into the pipeline object; the combiner has to be
     * because it is pushed once per draw. Comparing the combiner BLOCK
     * would be 900 bytes against twelve million triangles a run, so it is
     * compared by a key hashed from the block itself - equal keys mean
     * equal blocks by construction rather than by luck. */
    if (s_batch_has && (!binds_eq(s_batch_binds, binds) ||
                        !state_eq(&s_batch_state, state) ||
                        tev_key != s_batch_tev_key ||
                        s_batch_n + 3u > BATCH_MAX))
        mgs_gpu_batch_flush();

    memcpy(s_batch_binds, binds, sizeof s_batch_binds);
    s_batch_state = *state; s_batch_has = 1;
    if (tev_key != s_batch_tev_key || !s_batch_tev_has) {
        if (tev) { s_batch_tev = *tev; s_batch_tev_has = 1; }
        else     { s_batch_tev_has = 0; }
        s_batch_tev_key = tev_key;
    }
    s_batch[s_batch_n++] = *a;
    s_batch[s_batch_n++] = *b;
    s_batch[s_batch_n++] = *c;
}

static int s_copy_from_depth;
void mgs_gpu_next_copy_from_depth(int on);
void mgs_gpu_next_copy_from_depth(int on) { s_copy_from_depth = on; }

int mgs_gpu_copy_to_texture(unsigned x, unsigned y, unsigned w, unsigned h,
                            uint64_t key)
{
    /* A COPY TO A TEXTURE THAT NEVER LEAVES THE GPU.
     *
     * Every render-to-texture copy used to be read back through a fence,
     * encoded into guest memory as RGBA8 tiles, snapshotted, decoded again
     * when the game bound it, and uploaded again: 80% of the readback stall
     * - about five a frame - for texels that were on the GPU to begin
     * with. Here the rectangle is copied GPU to GPU into a texture of its
     * own and filed in the texture cache under the key the lookup will ask
     * for (mgs_tex_efb_key), so the draw that samples it binds it directly.
     *
     * Recorded after the draws in the same command buffer, so it copies
     * exactly what they produced. Returns 0 if it could not, and the caller
     * falls back to the readback path. */
    SDL_GPUTextureCreateInfo ci;
    SDL_GPUTexture* t;
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUCopyPass* cp;
    SDL_GPUTextureLocation src, dst;
    unsigned i, victim = 0;
    uint64_t oldest = ~0ull;
    uint32_t reuse_addr = 0;

    if (!s_dev || !s_colour || !w || !h || !key) return 0;
    if (x >= s_w || y >= s_h) return 0;
    if (w > s_w - x) w = s_w - x;
    if (h > s_h - y) h = s_h - y;

    mgs_gpu_batch_flush();
    gpu_queue_flush();
    gpu_resolve(!s_copy_from_depth, s_copy_from_depth);
    x *= s_scale; y *= s_scale; w *= s_scale; h *= s_scale;
    t = NULL;
    {
        uint32_t ca = s_next_copy_addr;
        s_next_copy_addr = 0;
        if (ca) {
            for (i = 0; i < GPU_TEX_SLOTS; ++i)
                if (s_gtex[i].tex && s_gtex[i].copy_addr == ca &&
                    s_gtex[i].copy_w == w && s_gtex[i].copy_h == h) {
                    /* Take it over: the slot keeps its texture, under the new key. */
                    t = s_gtex[i].tex;
                    s_gtex[i].tex = NULL;
                    s_gtex[i].key = 0;
                    s_gtex[i].copy_addr = 0;
                    s_gtex_bytes -= s_gtex[i].bytes;
                    s_gtex[i].bytes = 0;
                    break;
                }
        }
        reuse_addr = ca;
    }
    if (!t) t = copy_pool_take(w, h);
    if (!t) {
        memset(&ci, 0, sizeof ci);
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = s_colour_format;
        ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = w; ci.height = h;
        ci.layer_count_or_depth = 1; ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        t = SDL_CreateGPUTexture(s_dev, &ci);
        if (!t) return 0;
        copy_pool_note(t, w, h);
    }
    cmd = gpu_cmd();
    if (!cmd) { SDL_ReleaseGPUTexture(s_dev, t); return 0; }
    cp = SDL_BeginGPUCopyPass(cmd);
    if (!cp) { SDL_ReleaseGPUTexture(s_dev, t); return 0; }
    memset(&src, 0, sizeof src);
    memset(&dst, 0, sizeof dst);
    src.texture = s_copy_from_depth ? s_zcol : s_colour; src.x = x; src.y = y;
    s_copy_from_depth = 0;
    dst.texture = t;
    SDL_CopyGPUTextureToTexture(cp, &src, &dst, w, h, 1, false);
    SDL_EndGPUCopyPass(cp);

    /* Into the cache, replacing anything already filed under this key and
     * otherwise the least recently used entry. Releasing an entry that a
     * recorded draw still samples is safe: SDL frees it once the command
     * buffers using it have finished. */
    for (i = 0; i < GPU_TEX_SLOTS; ++i)
        if (s_gtex[i].tex && s_gtex[i].key == key) { victim = i; oldest = 0; break; }
    if (oldest) {
        for (i = 0; i < GPU_TEX_SLOTS; ++i) {
            if (!s_gtex[i].tex) { victim = i; break; }
            if (s_gtex[i].used < oldest) { oldest = s_gtex[i].used; victim = i; }
        }
    }
    if (s_gtex[victim].tex && !copy_pool_give(s_gtex[victim].tex))
        gpu_retire(NULL, s_gtex[victim].tex);
    if (s_gtex[victim].tex) s_gtex_bytes -= s_gtex[victim].bytes;
    s_gtex[victim].bytes = (uint64_t)w * h * 4u;
    s_gtex_bytes += s_gtex[victim].bytes;
    s_gidx[gidx_of(key)] = (uint16_t)(victim + 1u);
    s_gtex[victim].tex = t;
    s_gtex[victim].key = key;
    s_gtex[victim].used = ++s_gtex_clock;
    s_gtex[victim].copy_addr = reuse_addr;
    s_gtex[victim].copy_w = w;
    s_gtex[victim].copy_h = h;
    ++s_gpu_copies;
    return 1;
}

void mgs_gpu_clear_rect(unsigned x, unsigned y, unsigned w, unsigned h,
                        uint32_t argb, uint32_t z24,
                        int colour, int alpha, int depth)
{
    /* THE CLEAR A COPY ASKS FOR: its own rectangle, its own masks.
     *
     * Only the copy to the framebuffer used to clear the GPU's target, and
     * it cleared all of it. A copy to a TEXTURE with the clear bit left the
     * previous pass's colour and depth in place, so the next render-to-
     * texture pass drew over, and depth-tested against, whatever was there
     * - geometry lost behind depths that no longer existed.
     *
     * The hardware clears the copied rectangle only, and only the channels
     * whose update enables are set (colour and alpha from BP 0x41, depth
     * from ZMODE), to the clear colour and the 24-bit clear depth. Drawn as
     * a quad through the ordinary batch path, with the depth test set to
     * always and blending off, so it is ordered with the draws around it by
     * construction. */
    MgsGpuVertex q[6];
    MgsGpuBind   binds[MGS_GPU_TEX_UNITS];
    MgsGpuState  st;
    MgsGpuTev    tev;
    float x0, y0, x1, y1, zz, cr, cg, cb, ca;
    unsigned i;

    if (!s_dev || !w || !h || (!colour && !alpha && !depth)) return;
    x0 = (float)x / (float)s_w * 2.0f - 1.0f;
    x1 = (float)(x + w) / (float)s_w * 2.0f - 1.0f;
    y0 = 1.0f - (float)y / (float)s_h * 2.0f;
    y1 = 1.0f - (float)(y + h) / (float)s_h * 2.0f;
    zz = (float)(z24 & 0xFFFFFFu) / 16777215.0f;
    cr = (float)((argb >> 16) & 0xFFu) / 255.0f;
    cg = (float)((argb >> 8) & 0xFFu) / 255.0f;
    cb = (float)(argb & 0xFFu) / 255.0f;
    ca = (float)((argb >> 24) & 0xFFu) / 255.0f;

    memset(q, 0, sizeof q);
    q[0].x = x0; q[0].y = y0;  q[1].x = x1; q[1].y = y0;  q[2].x = x0; q[2].y = y1;
    q[3].x = x1; q[3].y = y0;  q[4].x = x1; q[4].y = y1;  q[5].x = x0; q[5].y = y1;
    for (i = 0; i < 6u; ++i) {
        q[i].z = zz; q[i].w = 1.0f;
        q[i].r = cr; q[i].g = cg; q[i].b = cb; q[i].a = ca;
    }
    memset(binds, 0, sizeof binds);
    memset(&st, 0, sizeof st);
    memset(&tev, 0, sizeof tev);          /* unconfigured: vertex colour */
    st.depth_test = 1; st.depth_func = 7; /* always */
    st.depth_write = depth ? 1u : 0u;
    st.colour_write = colour ? 1u : 0u;
    st.alpha_write = alpha ? 1u : 0u;
    mgs_gpu_batch_tri(&q[0], &q[1], &q[2], binds, &st, &tev, 0xC1EA5ull);
    mgs_gpu_batch_tri(&q[3], &q[4], &q[5], binds, &st, &tev, 0xC1EA5ull);
    mgs_gpu_batch_flush();
}

void mgs_gpu_begin_frame(uint32_t clear_argb, int do_clear)
{
    if (!s_dev) return;
    mgs_gpu_batch_flush();
    if (do_clear) mgs_gpu_clear(clear_argb);
    /* Hand the frame to the driver. Without this the command buffer only
     * ever closes on a readback, and a frame with none would keep growing
     * and keep its retire list alive. */
    mgs_gpu_submit();
}

int mgs_gpu_read_back(uint32_t* argb, unsigned width, unsigned height,
                      unsigned stride)
{
    return mgs_gpu_read_back_rect(argb, 0u, 0u, width, height, stride);
}

/* THE FRAME, ONE FRAME LATE, SO THE CPU NEVER WAITS FOR THE GPU.
 *
 * Reading the finished frame back waited on a fence for everything the GPU
 * had been given: the CPU sat idle while the GPU drew, then the GPU sat
 * idle while the CPU built the next frame. A frame cost the two added
 * together, and the busy hallways went over 16 ms. Now the download is
 * recorded and submitted, and what is handed back is the PREVIOUS frame's,
 * which has long finished. The picture is one frame behind; the two sides
 * run side by side. Only at 1x (the default) and only for the frame copy;
 * MGS_SYNC_READBACK=1 puts the old wait back. */
static void convert_rows(const uint8_t* mapped, uint32_t* argb, unsigned rx,
                         unsigned ry, unsigned width, unsigned height,
                         unsigned stride)
{
    unsigned y, x;
    for (y = 0; y < height; ++y) {
        const uint8_t* row = mapped + (size_t)y * width * 4u;
        uint32_t* out = argb + (size_t)(y + ry) * stride + rx;
        for (x = 0; x < width; ++x)
            out[x] = ((uint32_t)row[x * 4u + 3u] << 24) |
                     ((uint32_t)row[x * 4u + 0u] << 16) |
                     ((uint32_t)row[x * 4u + 1u] << 8) |
                      (uint32_t)row[x * 4u + 2u];
    }
}

int mgs_gpu_read_back_frame_late(uint32_t* argb, unsigned rx, unsigned ry,
                                 unsigned width, unsigned height, unsigned stride);
int mgs_gpu_read_back_frame_late(uint32_t* argb, unsigned rx, unsigned ry,
                                 unsigned width, unsigned height, unsigned stride)
{
    static SDL_GPUTransferBuffer* rb[2];
    static SDL_GPUFence* fence[2];
    static unsigned rr[2][4];          /* rx, ry, width, height */
    static unsigned cur;
    static int sync = -1;
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUCopyPass* pass;
    SDL_GPUTextureRegion src;
    SDL_GPUTextureTransferInfo dst;
    unsigned prev;

    if (sync < 0) sync = getenv("MGS_SYNC_READBACK") != NULL;
    { static int nul = -1; if (nul < 0) nul = getenv("MGS_GPU_NULL") != NULL; if (nul) return 1; }
    if (sync || s_scale != 1u)
        return mgs_gpu_read_back_rect(argb, rx, ry, width, height, stride);
    if (!s_dev || !argb) return 0;
    if (rx >= s_w || ry >= s_h) return 0;
    if (width > s_w - rx) width = s_w - rx;
    if (height > s_h - ry) height = s_h - ry;
    if (!width || !height) return 0;

    if (!rb[cur]) {
        SDL_GPUTransferBufferCreateInfo tb;
        memset(&tb, 0, sizeof tb);
        tb.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tb.size = s_w * s_h * 4u;
        rb[cur] = SDL_CreateGPUTransferBuffer(s_dev, &tb);
        if (!rb[cur]) return mgs_gpu_read_back_rect(argb, rx, ry, width, height, stride);
    }
    mgs_gpu_batch_flush();
    gpu_queue_flush();
    gpu_resolve(1, 0);
    cmd = gpu_cmd();
    if (!cmd) return 0;
    memset(&src, 0, sizeof src);
    src.texture = s_colour;
    src.x = rx; src.y = ry; src.w = width; src.h = height; src.d = 1;
    memset(&dst, 0, sizeof dst);
    dst.transfer_buffer = rb[cur];
    dst.pixels_per_row = width;
    dst.rows_per_layer = height;
    pass = SDL_BeginGPUCopyPass(cmd);
    if (!pass) { mgs_gpu_submit(); return 0; }
    SDL_DownloadFromGPUTexture(pass, &src, &dst);
    SDL_EndGPUCopyPass(pass);
    s_cmd = NULL;
    fence[cur] = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    rr[cur][0] = rx; rr[cur][1] = ry; rr[cur][2] = width; rr[cur][3] = height;

    prev = cur ^ 1u;
    if (!fence[prev]) prev = cur;        /* the first frame: wait for it */
    if (fence[prev]) {
        uint64_t t0 = timing_on() ? now_ns() : 0ull;
        const uint8_t* mapped;
        SDL_WaitForGPUFences(s_dev, true, &fence[prev], 1);
        SDL_ReleaseGPUFence(s_dev, fence[prev]);
        fence[prev] = NULL;
        if (timing_on()) { s_ns_fence += now_ns() - t0; ++s_n_fence; }
        mapped = (const uint8_t*)SDL_MapGPUTransferBuffer(s_dev, rb[prev], false);
        if (mapped) {
            convert_rows(mapped, argb, rr[prev][0], rr[prev][1], rr[prev][2],
                         rr[prev][3], stride);
            SDL_UnmapGPUTransferBuffer(s_dev, rb[prev]);
        }
    }
    /* Freed only after the frame they belong to has run: the retire list
     * holds this frame's transfer buffers, and the oldest fence we keep is
     * the frame before. Waiting on it above is what makes that true. */
    gpu_retire_all_after_frame();
    cur ^= 1u;
    return 1;
}

int mgs_gpu_read_back_rect(uint32_t* argb, unsigned rx, unsigned ry,
                           unsigned width, unsigned height, unsigned stride)
{
    SDL_GPUCommandBuffer* cmd;
    SDL_GPUCopyPass* pass;
    SDL_GPUTextureRegion src;
    SDL_GPUTextureTransferInfo dst;
    SDL_GPUFence* fence;
    const uint8_t* mapped;
    unsigned y, x;

    if (!s_dev || !argb) return 0;
    if (rx >= s_w || ry >= s_h) return 0;
    if (width > s_w - rx) width = s_w - rx;
    if (height > s_h - ry) height = s_h - ry;
    if (!width || !height) return 0;

    /* THE SAME COMMAND BUFFER THE DRAWS WENT INTO.
     *
     * A readback on a command buffer of its own would be submitted while
     * the frame's draws were still sitting unsubmitted in another, and
     * would download the picture from before them. Recording the download
     * at the end of the open buffer orders it after every draw by
     * construction, and costs one submit rather than two. */
    mgs_gpu_batch_flush();
    gpu_queue_flush();
    gpu_resolve(1, 0);
    cmd = gpu_cmd();
    if (!cmd) return 0;

    memset(&src, 0, sizeof src);
    src.texture = s_colour;
    src.x = rx * s_scale; src.y = ry * s_scale;
    src.w = width * s_scale; src.h = height * s_scale; src.d = 1;

    /* The transfer buffer is laid out for the REGION, not for the target:
     * `pixels_per_row` is the region's width, so row n starts at
     * n * width * 4 and not at n * s_w * 4. Getting this wrong reads a
     * sheared picture, which looks like a rasteriser fault. */
    memset(&dst, 0, sizeof dst);
    dst.transfer_buffer = s_readback;
    dst.pixels_per_row = width * s_scale;
    dst.rows_per_layer = height * s_scale;

    pass = SDL_BeginGPUCopyPass(cmd);
    if (!pass) { mgs_gpu_submit(); return 0; }
    SDL_DownloadFromGPUTexture(pass, &src, &dst);
    SDL_EndGPUCopyPass(pass);

    /* A fence, not a guess. The download is on the GPU timeline and reading
     * the transfer buffer before it lands gives whatever was there before -
     * which would look exactly like a rendering bug. */
    {
        uint64_t t0 = timing_on() ? now_ns() : 0ull;
        s_cmd = NULL;               /* this submit consumes it */
        fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fence) { gpu_retire_all(); return 0; }
        SDL_WaitForGPUFences(s_dev, true, &fence, 1);
        SDL_ReleaseGPUFence(s_dev, fence);
        gpu_retire_all();
        if (timing_on()) { s_ns_fence += now_ns() - t0; ++s_n_fence; }
    }

    mapped = (const uint8_t*)SDL_MapGPUTransferBuffer(s_dev, s_readback, false);
    if (!mapped) return 0;
    /* R8G8B8A8 on the wire, ARGB in the embedded buffer. */
    if (s_scale == 1u) {
        for (y = 0; y < height; ++y) {
            const uint8_t* row = mapped + (size_t)y * width * 4u;
            uint32_t* out = argb + (size_t)(y + ry) * stride + rx;
            for (x = 0; x < width; ++x) {
                out[x] = ((uint32_t)row[x * 4u + 3u] << 24) |
                         ((uint32_t)row[x * 4u + 0u] << 16) |
                         ((uint32_t)row[x * 4u + 1u] << 8) |
                          (uint32_t)row[x * 4u + 2u];
            }
        }
    } else {
        /* Kept at full resolution for the screen, and averaged down for
         * the game, which only ever sees a 640x528 buffer. */
        const unsigned S = s_scale, hw = width * S, hh = height * S;
        const size_t need = (size_t)hw * hh;
        static size_t have;
        if (need > have) {
            free(s_hi); s_hi = (uint32_t*)malloc(need * 4u);
            have = s_hi ? need : 0u;
        }
        if (s_hi) {
            for (y = 0; y < hh; ++y) {
                const uint8_t* row = mapped + (size_t)y * hw * 4u;
                uint32_t* out = s_hi + (size_t)y * hw;
                for (x = 0; x < hw; ++x)
                    out[x] = ((uint32_t)row[x * 4u + 3u] << 24) |
                             ((uint32_t)row[x * 4u + 0u] << 16) |
                             ((uint32_t)row[x * 4u + 1u] << 8) |
                              (uint32_t)row[x * 4u + 2u];
            }
            s_hi_w = hw; s_hi_h = hh; s_hi_rx = rx; s_hi_ry = ry;
        }
        for (y = 0; y < height; ++y) {
            uint32_t* out = argb + (size_t)(y + ry) * stride + rx;
            for (x = 0; x < width; ++x) {
                unsigned a = 0, r = 0, g = 0, b = 0, i, j;
                for (j = 0; j < S; ++j) {
                    const uint8_t* p = mapped + ((size_t)(y * S + j) * hw + x * S) * 4u;
                    for (i = 0; i < S; ++i, p += 4) {
                        r += p[0]; g += p[1]; b += p[2]; a += p[3];
                    }
                }
                i = S * S;
                out[x] = ((a / i) << 24) | ((r / i) << 16) | ((g / i) << 8) | (b / i);
            }
        }
    }
    SDL_UnmapGPUTransferBuffer(s_dev, s_readback);
    ++s_readbacks;
    s_bytes += (uint64_t)width * height * 4u * s_scale * s_scale;
    return 1;
}

/* THE FRAME COPY AT FULL RESOLUTION. Called right after a framebuffer copy
 * whose pixels the last readback fetched: the copy's rectangle is cut out
 * of that readback and kept, with a signature of what the copy wrote to the
 * game's framebuffer, so the presenter can tell whether the frame it is
 * about to show is this one (a movie writes the framebuffer directly). */
/* Three of them, by signature: shown one flip late (host main.c), the frame
 * the presenter wants is usually the one BEFORE the latest copy, and with
 * one slot it found the newer one there every other frame and fell back
 * to the 640-wide picture - which sits half a line apart from the full
 * one, so the screen bobbed up and down like an interlaced picture. */
#define XFB_HI_SLOTS 3u
static struct { uint32_t* px; unsigned w, h; size_t cap; uint64_t sig; uint64_t age; } s_xh[XFB_HI_SLOTS];
static uint64_t s_xh_clock;

void mgs_gpu_xfb_snapshot(unsigned bx, unsigned by, unsigned bw, unsigned bh, uint64_t sig)
{
    unsigned S = s_scale, y, ox, oy, w, h, i, v = 0;
    if (S == 1u || !s_hi || !s_xfb_lock) return;
    if (bx < s_hi_rx || by < s_hi_ry) return;
    ox = (bx - s_hi_rx) * S; oy = (by - s_hi_ry) * S;
    w = bw * S; h = bh * S;
    if (ox + w > s_hi_w || oy + h > s_hi_h) return;
    SDL_LockMutex(s_xfb_lock);
    for (i = 1; i < XFB_HI_SLOTS; ++i)
        if (s_xh[i].age < s_xh[v].age) v = i;
    if ((size_t)w * h > s_xh[v].cap) {
        free(s_xh[v].px);
        s_xh[v].px = (uint32_t*)malloc((size_t)w * h * 4u);
        s_xh[v].cap = s_xh[v].px ? (size_t)w * h : 0u;
    }
    if (s_xh[v].px) {
        for (y = 0; y < h; ++y)
            memcpy(s_xh[v].px + (size_t)y * w, s_hi + (size_t)(oy + y) * s_hi_w + ox, (size_t)w * 4u);
        s_xh[v].w = w; s_xh[v].h = h; s_xh[v].sig = sig; s_xh[v].age = ++s_xh_clock;
    }
    SDL_UnlockMutex(s_xfb_lock);
}

/* Copies the full-resolution frame into `dst` if one has signature `sig`. */
int mgs_gpu_xfb_take(uint64_t sig, uint32_t** dst, size_t* cap, unsigned* w, unsigned* h)
{
    int ok = 0;
    unsigned i;
    if (s_scale == 1u || !s_xfb_lock) return 0;
    SDL_LockMutex(s_xfb_lock);
    for (i = 0; i < XFB_HI_SLOTS; ++i) {
        size_t n;
        if (!s_xh[i].px || s_xh[i].sig != sig || !s_xh[i].w || !s_xh[i].h) continue;
        n = (size_t)s_xh[i].w * s_xh[i].h;
        if (n > *cap) {
            free(*dst); *dst = (uint32_t*)malloc(n * 4u);
            *cap = *dst ? n : 0u;
        }
        if (*dst) {
            memcpy(*dst, s_xh[i].px, n * 4u);
            *w = s_xh[i].w; *h = s_xh[i].h; ok = 1;
        }
        break;
    }
    SDL_UnlockMutex(s_xfb_lock);
    return ok;
}

#else  /* built without SDL3 */

int  mgs_gpu_init(unsigned w, unsigned h) { (void)w; (void)h; return 0; }
void mgs_gpu_shutdown(void) { }
const char* mgs_gpu_driver(void) { return NULL; }
int  mgs_gpu_ready(void) { return 0; }
void mgs_gpu_clear(uint32_t argb) { (void)argb; }
int  mgs_gpu_read_back(uint32_t* a, unsigned w, unsigned h, unsigned s)
{ (void)a; (void)w; (void)h; (void)s; return 0; }
int  mgs_gpu_read_back_rect(uint32_t* a, unsigned x, unsigned y,
                            unsigned w, unsigned h, unsigned s)
{ (void)a; (void)x; (void)y; (void)w; (void)h; (void)s; return 0; }
int  mgs_gpu_draw(const MgsGpuVertex* v, unsigned n, const uint32_t* t,
                  unsigned w, unsigned h)
{ (void)v; (void)n; (void)t; (void)w; (void)h; return 0; }
void mgs_gpu_batch_tri(const MgsGpuVertex* a, const MgsGpuVertex* b,
                       const MgsGpuVertex* c, const MgsGpuBind* bi,
                       const MgsGpuState* st, const MgsGpuTev* tv, uint64_t tk)
{ (void)a; (void)b; (void)c; (void)bi; (void)st; (void)tv; (void)tk; }
void mgs_gpu_batch_flush(void) { }
int mgs_gpu_xform_available(void) { return 0; }
int mgs_gpu_xdraw(const MgsGpuXVertex* v, unsigned nv, const uint32_t* i, unsigned ni,
                  const MgsGpuBind* b, const MgsGpuState* st, const MgsGpuTev* t,
                  uint64_t tk, const MgsGpuXf* x, uint64_t xk)
{ (void)v; (void)nv; (void)i; (void)ni; (void)b; (void)st; (void)t; (void)tk; (void)x; (void)xk; return 0; }
void mgs_gpu_submit(void) { }
void mgs_gpu_begin_frame(uint32_t c, int d) { (void)c; (void)d; }
int mgs_gpu_copy_to_texture(unsigned x, unsigned y, unsigned w, unsigned h,
                            uint64_t key)
{ (void)x; (void)y; (void)w; (void)h; (void)key; return 0; }
uint64_t mgs_gpu_copies(void) { return 0; }
void mgs_gpu_next_copy_from_depth(int on) { (void)on; }
void mgs_gpu_xfb_snapshot(unsigned bx, unsigned by, unsigned bw, unsigned bh, uint64_t sig)
{ (void)bx; (void)by; (void)bw; (void)bh; (void)sig; }
int mgs_gpu_xfb_take(uint64_t sig, uint32_t** dst, size_t* cap, unsigned* w, unsigned* h)
{ (void)sig; (void)dst; (void)cap; (void)w; (void)h; return 0; }
void mgs_gpu_clear_rect(unsigned x, unsigned y, unsigned w, unsigned h,
                        uint32_t argb, uint32_t z24, int c, int a, int d)
{ (void)x; (void)y; (void)w; (void)h; (void)argb; (void)z24;
  (void)c; (void)a; (void)d; }

#endif

void mgs_gpu_batch_stats(uint64_t* tris, uint64_t* flushes,
                         uint64_t* uploads, uint64_t* cache_hits)
{
#if defined(MGS_HAVE_SDL3)
    if (tris) *tris = s_batch_tris;
    if (flushes) *flushes = s_batch_flushes;
    if (uploads) *uploads = s_uploads;
    if (cache_hits) *cache_hits = s_cache_hits;
#else
    if (tris) *tris = 0; if (flushes) *flushes = 0;
    if (uploads) *uploads = 0; if (cache_hits) *cache_hits = 0;
#endif
}

void mgs_gpu_timing(uint64_t* ns_submit, uint64_t* n_submit,
                    uint64_t* ns_fence, uint64_t* n_fence);
void mgs_gpu_timing(uint64_t* ns_submit, uint64_t* n_submit,
                    uint64_t* ns_fence, uint64_t* n_fence)
{
#if defined(MGS_HAVE_SDL3)
    if (ns_submit) *ns_submit = s_ns_submit;
    if (n_submit)  *n_submit  = s_n_submit;
    if (ns_fence)  *ns_fence  = s_ns_fence;
    if (n_fence)   *n_fence   = s_n_fence;
#else
    if (ns_submit) *ns_submit = 0;
    if (n_submit)  *n_submit  = 0;
    if (ns_fence)  *ns_fence  = 0;
    if (n_fence)   *n_fence   = 0;
#endif
}

void mgs_gpu_stats(uint64_t* frames, uint64_t* readbacks, uint64_t* bytes)
{
    if (frames) *frames = s_frames;
    if (readbacks) *readbacks = s_readbacks;
    if (bytes) *bytes = s_bytes;
}
