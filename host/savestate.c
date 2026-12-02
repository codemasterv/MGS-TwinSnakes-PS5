/* SAVE STATES.
 *
 * Taken and restored at a field boundary in the run loop, which is the one
 * point where nothing recompiled is on the host stack: the dispatcher runs
 * the guest a block at a time from the pc in the CPU state, so the state of
 * the machine is the CPU state, guest memory and the host's device models.
 *
 * What is kept: the CPU state, MEM1, ARAM and the second window, the guest
 * time and decrementer, the special-purpose registers, the hardware models
 * (MMIO), and the GX registers with the embedded buffer. What is NOT kept,
 * on purpose: the memory card (the player's real saves stay as they are on
 * disk), host pointers, and caches the renderer rebuilds by itself.
 *
 * Triggers (see mgs_state_field):
 *   MGS_STATE=<path>        the file (default saves/state.bin beside the card)
 *   touch pad + L3          save (once per press)
 *   touch pad + R3          load (once per press)
 *   MGS_LOAD_STATE=1        load the file once the game has booted
 *   MGS_SAVE_STATE_AT=<n>   save at field n (for testing)
 */
#include "module.h"
#include "platform/mmio.h"
void mgs_video_toast(const char* msg);
void mgs_disc_sync_from_guest(void);
#include "os/os_runtime.h"
#include "os/os_thread.h"
#include "memory/guest.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STATE_MAGIC   "MGSSTATE"
#define STATE_VERSION 1u
#define BLOCK         4096u

uint32_t* mgs_host_spr_file(void);
size_t mgs_display_state_size(void);
void   mgs_display_state_save(uint8_t* out);
void   mgs_display_state_load(const uint8_t* in);
void   mgs_display_gx_drain(void);
void   mgs_ax_forget_history(void);

static int put(FILE* f, const void* p, size_t n) { return fwrite(p, 1, n, f) == n; }
static int get(FILE* f, void* p, size_t n) { return fread(p, 1, n, f) == n; }

/* A region, with all-zero 4 KB blocks left out: most of the second window
 * and much of ARAM are empty, and the file goes from ~72 MB to what is used. */
static int put_region(FILE* f, const uint8_t* p, uint32_t size)
{
    uint32_t nb = (size + BLOCK - 1u) / BLOCK, i;
    uint8_t* map = (uint8_t*)calloc(nb, 1);
    static const uint8_t zero[BLOCK];
    int ok;
    if (!map) return 0;
    for (i = 0; i < nb; ++i) {
        uint32_t n = size - i * BLOCK < BLOCK ? size - i * BLOCK : BLOCK;
        map[i] = memcmp(p + (size_t)i * BLOCK, zero, n) != 0;
    }
    ok = put(f, &size, 4) && put(f, map, nb);
    for (i = 0; ok && i < nb; ++i)
        if (map[i]) {
            uint32_t n = size - i * BLOCK < BLOCK ? size - i * BLOCK : BLOCK;
            ok = put(f, p + (size_t)i * BLOCK, n);
        }
    free(map);
    return ok;
}

static int get_region(FILE* f, uint8_t* p, uint32_t size)
{
    uint32_t have, nb, i;
    uint8_t* map;
    int ok;
    if (!get(f, &have, 4) || have != size) return 0;
    nb = (size + BLOCK - 1u) / BLOCK;
    if (!(map = (uint8_t*)malloc(nb))) return 0;
    ok = get(f, map, nb);
    for (i = 0; ok && i < nb; ++i) {
        uint32_t n = size - i * BLOCK < BLOCK ? size - i * BLOCK : BLOCK;
        if (map[i]) ok = get(f, p + (size_t)i * BLOCK, n);
        else memset(p + (size_t)i * BLOCK, 0, n);
    }
    free(map);
    return ok;
}

typedef struct StateTime {
    uint64_t ticks, dec_deadline;
    uint32_t dec_last;
    int32_t  dec_armed, dec_pending;
} StateTime;

static int save_to(const char* path, void* cpu, uint32_t cpu_size)
{
    MgsRuntime* rt = mgs_runtime_from(NULL);
    MgsMmio* m = mgs_host_mmio();
    size_t ds = mgs_display_state_size();
    uint8_t* disp = (uint8_t*)malloc(ds);
    StateTime t;
    uint32_t v = STATE_VERSION, sizes[4];
    char tmp[1024];
    FILE* f;
    int ok;

    if (!rt || !m || !disp) { free(disp); return 0; }
    mgs_display_gx_drain();
    mgs_display_state_save(disp);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb"))) { free(disp); return 0; }
    memset(&t, 0, sizeof t);
    t.ticks = rt->ticks; t.dec_deadline = rt->dec_deadline;
    t.dec_last = rt->dec_last; t.dec_armed = rt->dec_armed; t.dec_pending = rt->dec_pending;
    sizes[0] = cpu_size; sizes[1] = (uint32_t)sizeof(MgsMmio);
    sizes[2] = (uint32_t)ds; sizes[3] = rt->sched ? (uint32_t)sizeof(MgsScheduler) : 0u;
    ok = put(f, STATE_MAGIC, 8) && put(f, &v, 4) && put(f, sizes, sizeof sizes) &&
         put(f, cpu, cpu_size) && put(f, &t, sizeof t) &&
         put(f, mgs_host_spr_file(), 1024u * 4u) &&
         put(f, m, sizeof *m) && put(f, disp, ds) &&
         (!sizes[3] || put(f, rt->sched, sizes[3])) &&
         put_region(f, rt->mem.ram, GUEST_RAM_SIZE) &&
         put_region(f, rt->mem.aram, GUEST_ARAM_SIZE) &&
         (rt->mem.vmem ? put_region(f, rt->mem.vmem, GUEST_VMEM_SIZE)
                       : put_region(f, (const uint8_t*)"", 0u));
    ok = (fclose(f) == 0) && ok;
    free(disp);
    if (ok) ok = rename(tmp, path) == 0;
    else remove(tmp);
    return ok;
}

static int load_from(const char* path, void* cpu, uint32_t cpu_size)
{
    MgsRuntime* rt = mgs_runtime_from(NULL);
    MgsMmio* m = mgs_host_mmio();
    size_t ds = mgs_display_state_size();
    uint8_t* disp = (uint8_t*)malloc(ds);
    uint8_t* cpu_new = (uint8_t*)malloc(cpu_size);
    MgsMmio* mm = (MgsMmio*)malloc(sizeof *mm);
    MgsScheduler* sc = (MgsScheduler*)calloc(1, sizeof *sc);
    char magic[8];
    uint32_t v = 0, sizes[4];
    StateTime t;
    FILE* f;
    int ok = 0;

    if (!rt || !m || !disp || !cpu_new || !mm || !sc) goto out;
    if (!(f = fopen(path, "rb"))) goto out;
    ok = get(f, magic, 8) && !memcmp(magic, STATE_MAGIC, 8) &&
         get(f, &v, 4) && v == STATE_VERSION && get(f, sizes, sizeof sizes) &&
         sizes[0] == cpu_size && sizes[1] == sizeof(MgsMmio) && sizes[2] == ds &&
         (sizes[3] == 0u || sizes[3] == sizeof(MgsScheduler));
    if (!ok) {
        fprintf(stderr, "[state] %s: not a state from this build\n", path);
        fclose(f); goto out;
    }
    /* Everything is read into scratch first: a short file must not leave
     * the machine half restored. Memory goes straight in, because a failure
     * there is reported and the run stopped by the caller. */
    ok = get(f, cpu_new, cpu_size) && get(f, &t, sizeof t) &&
         get(f, mgs_host_spr_file(), 1024u * 4u) &&
         get(f, mm, sizeof *mm) && get(f, disp, ds) &&
         (!sizes[3] || get(f, sc, sizes[3]));
    if (ok) {
        mgs_display_gx_drain();
        ok = get_region(f, rt->mem.ram, GUEST_RAM_SIZE) &&
             get_region(f, rt->mem.aram, GUEST_ARAM_SIZE) &&
             (rt->mem.vmem ? get_region(f, rt->mem.vmem, GUEST_VMEM_SIZE) : 1);
    }
    fclose(f);
    if (!ok) { fprintf(stderr, "[state] %s: short or damaged\n", path); goto out; }

    /* The guest's registers only. From byte 3400 on the CPU state holds the
     * host's: the external-access and fallback hooks, the RAM pointer, the
     * SPR hooks - addresses in THIS process, which differ in another. */
    memcpy(cpu, cpu_new, cpu_size < 3400u ? cpu_size : 3400u);
    rt->ticks = t.ticks; rt->dec_deadline = t.dec_deadline;
    rt->dec_last = t.dec_last; rt->dec_armed = t.dec_armed; rt->dec_pending = t.dec_pending;
    if (sizes[3] && rt->sched) memcpy(rt->sched, sc, sizeof *sc);
    {   /* The hardware models, keeping what belongs to this process: the
         * card (the player's real saves), pointers, and the live pad. */
        MgsMmio keep = *m;
        *m = *mm;
        m->card = keep.card;
        m->card_ready = keep.card_ready;
        m->exi_mem = keep.exi_mem;
        m->fifo_user = keep.fifo_user;
        m->fifo_sink = keep.fifo_sink;
        m->aram.data = keep.aram.data;
        m->aram.mem = keep.aram.mem;
        m->pad_gate_fn = keep.pad_gate_fn;
        m->pad_buttons = keep.pad_buttons;
        m->pad_forced = keep.pad_forced;
        m->pad_stick_x = keep.pad_stick_x; m->pad_stick_y = keep.pad_stick_y;
        m->pad_script_n = 0u;
        /* MGS_PAD_SCRIPT_KEEP=1: the script runs on from the load, its
         * frames counted from there (driving a saved scene in tests). */
        if (getenv("MGS_PAD_SCRIPT_KEEP")) {
            memcpy(m->pad_script_gate, keep.pad_script_gate, sizeof m->pad_script_gate);
            memcpy(m->pad_script_expect, keep.pad_script_expect, sizeof m->pad_script_expect);
            memcpy(m->pad_script_frame, keep.pad_script_frame, sizeof m->pad_script_frame);
            memcpy(m->pad_script_btn, keep.pad_script_btn, sizeof m->pad_script_btn);
            memcpy(m->pad_script_sx, keep.pad_script_sx, sizeof m->pad_script_sx);
            memcpy(m->pad_script_sy, keep.pad_script_sy, sizeof m->pad_script_sy);
            m->pad_script_n = keep.pad_script_n;
            m->pad_seg_base = 0u;
            m->pad_frame = 0u;
        }
    }
    mgs_display_state_load(disp);
    mgs_ax_forget_history();
    mgs_disc_sync_from_guest();
out:
    free(disp); free(cpu_new); free(mm); free(sc);
    return ok;
}

static const char* state_path(void)
{
    static char buf[1024];
    const char* e = getenv("MGS_STATE");
    const char* card;
    if (e && *e) return e;
    card = getenv("MGS_CARD_PATH");
    if (card && *card) {
        const char* slash = strrchr(card, '/');
        if (slash) {
            snprintf(buf, sizeof buf, "%.*s/state.bin", (int)(slash - card), card);
            return buf;
        }
    }
    return "state.bin";
}

/* Once per field, from the run loop. Returns 1 if a state was loaded (the
 * pc moved; the caller must not use any value it read before). */
/* WIDESCREEN THE GAME CAN SEE.
 *
 * Drawing the 3D wider in the rasteriser left the game's own view at 4:3,
 * and the game culls by that view: doors, items, anything you can interact
 * with vanished at the sides of the picture once its centre left the 4:3
 * area. So the game's camera is widened instead. Its projection scale (the
 * camera's distance at +0x380: the view is 1/dist wide, and the GX
 * projection's x scale is dist itself) is multiplied by 4:3 over the shown
 * aspect, which the game then uses for its culling and its projection
 * alike. That widens the view vertically as well, and the rasteriser undoes
 * only that: draws whose projection carries this camera's scale get their y
 * scaled back (raster.c, g_mgs_cam_dist).
 *
 * The camera is found by its shape (the distance, then the 512x448 screen
 * at +0x398) and checked every dispatch step: the game writes the distance
 * when a camera is set up, and a value that is not the one we wrote is a
 * new one to scale. MGS_NO_WIDE_CAMERA=1 turns this off (the old squeeze). */
static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static float bef(const uint8_t* p) { uint32_t v = be32(p); float f; memcpy(&f, &v, 4); return f; }
static void putf(uint8_t* p, float f) { uint32_t v; memcpy(&v, &f, 4); p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
extern float g_mgs_cam_dist;
static float s_cam_k = -1.0f;
static uint32_t s_cam_at;            /* offset of the camera in MEM1, 0 = unknown */
static uint32_t s_cam_wrote;

static float cam_k(void)
{
    if (s_cam_k < 0.0f) {
        float mgs_widescreen_squeeze(void);
        const char* e = getenv("MGS_NO_WIDE_CAMERA");
        int mgs_projection_hook_on(void);
        s_cam_k = (e && *e && *e != '0') ? 1.0f : mgs_widescreen_squeeze();
        /* The projection hook (main.c) widens the game's views where they
         * are built; the camera distance route is kept only behind
         * MGS_OLD_WIDE_CAMERA=1. */
        if (mgs_projection_hook_on()) s_cam_k = 1.0f;
    }
    return s_cam_k;
}

static int camera_at(const uint8_t* c)
{
    uint32_t w = be32(c + 0x398), h = be32(c + 0x39C);
    float d = bef(c + 0x380);
    return w >= 500u && w <= 700u && h >= 400u && h <= 500u && d > 0.2f && d < 20.0f;
}

void mgs_widecam_step(void);
void mgs_widecam_step(void)
{
    MgsRuntime* rt;
    uint8_t* c;
    if (!s_cam_at) return;
    rt = mgs_runtime_from(NULL);
    if (!rt || !rt->mem.ram) return;
    c = rt->mem.ram + s_cam_at;
    if (be32(c + 0x380) == s_cam_wrote) return;
    if (!camera_at(c)) { s_cam_at = 0; return; }
    {
        float d = bef(c + 0x380) * cam_k();
        putf(c + 0x380, d);
        s_cam_wrote = be32(c + 0x380);
        { void mgs_note_widened_camera(float); mgs_note_widened_camera(d); }
        if (getenv("MGS_DEBUG_CAMERA"))
            fprintf(stderr, "[camera] distance %g -> %g\n", (double)(d / cam_k()), (double)d);
    }
}

/* Each field: find the camera when it is not known. */
static void widecam_field(void)
{
    static unsigned wait;
    MgsRuntime* rt;
    uint32_t o;
    if (s_cam_at || cam_k() == 1.0f) return;
    if (wait) { --wait; return; }
    wait = 15u;
    rt = mgs_runtime_from(NULL);
    if (!rt || !rt->mem.ram) return;
    for (o = 0x100000u; o + 0x3A0u < GUEST_RAM_SIZE; o += 4u)
        if (rt->mem.ram[o + 0x398] == 0 && rt->mem.ram[o + 0x39A] && camera_at(rt->mem.ram + o)) {
            s_cam_at = o; s_cam_wrote = 0;
            if (getenv("MGS_DEBUG_CAMERA"))
                fprintf(stderr, "[camera] at 0x%08X\n", 0x80000000u + o);
            break;
        }
}

int mgs_state_field(void* cpu, uint32_t cpu_size, uint64_t field);
int mgs_state_field(void* cpu, uint32_t cpu_size, uint64_t field)
{
    widecam_field();
    static int init, load_pending;
    static uint64_t save_at;
    static int combo_was;
    MgsMmio* m = mgs_host_mmio();
    int combo, want_save = 0;

    if (!init) {
        const char* e = getenv("MGS_LOAD_STATE");
        init = 1;
        load_pending = e && *e && *e != '0';
        e = getenv("MGS_SAVE_STATE_AT");
        save_at = (e && *e) ? strtoull(e, NULL, 0) : 0u;
    }
    /* Loaded once the game has booted: the audio interface and the DSP are
     * running by then, so the host side the state expects is in place. */
    if (load_pending && field >= 300u) {
        load_pending = 0;
        if (load_from(state_path(), cpu, cpu_size)) {
            mgs_video_toast("STATE LOADED");
            fprintf(stderr, "[state] loaded %s\n", state_path());
            return 1;
        }
        fprintf(stderr, "[state] could not load %s; carrying on\n", state_path());
    }
    {   /* touch pad + L3 saves, touch pad + R3 loads; on the press, once. */
        unsigned mgs_input_hotkeys(void);
        unsigned h = mgs_input_hotkeys();
        combo = (h & 3u) == 3u ? 1 : (h & 5u) == 5u ? 2 : 0;
        (void)m;
    }
    if (combo && combo != combo_was) {
        if (combo == 1) want_save = 1;
        else if (load_from(state_path(), cpu, cpu_size)) {
            combo_was = combo;
            mgs_video_toast("STATE LOADED");
            fprintf(stderr, "[state] loaded %s\n", state_path());
            return 1;
        } else {
            mgs_video_toast("NO STATE TO LOAD");
            fprintf(stderr, "[state] could not load %s\n", state_path());
        }
    }
    combo_was = combo;
    if (save_at && field == save_at) want_save = 1;
    if (want_save) {
        if (save_to(state_path(), cpu, cpu_size)) {
            mgs_video_toast("STATE SAVED");
            fprintf(stderr, "[state] saved %s at field %llu\n", state_path(),
                    (unsigned long long)field);
        } else {
            mgs_video_toast("STATE SAVE FAILED");
            fprintf(stderr, "[state] could not save %s\n", state_path());
        }
    }
    return 0;
}
