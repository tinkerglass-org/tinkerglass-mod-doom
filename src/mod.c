/*
 * Doom on the DJI Goggles 3, optionally in stereoscopic 3D.
 *
 * The screen and the buttons come from tg_ui. Head aim comes from the hub IMU,
 * and optional RC Motion 3 input comes from wheel_keys / ext_touch / ext_key.
 * Doom itself is doomgeneric, drawing 320x200; in 2D mode this scales 5x into
 * 1920x1080 on VOP0, and in 3D mode (timing 1901, 1280x720@60 per VOP) this
 * scales 3x (960x600) directly from Doom's 8-bit indexed buffer into fixed
 * 1280x720 (stride 1280) NV12 ION buffers on VOP0 (left) and VOP1 (right)
 * using a precomputed BT.709 YUV palette LUT, with (0, 0) hardware offsets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>

#include "doomgeneric.h"
#include "dg_look.h"
#include "rc_raw.h"

/* Doom key codes (doomkeys.h). Not that header: it redefines KEY_* from linux/input.h. */
#define DOOM_UP 0xad
#define DOOM_DOWN 0xaf
#define DOOM_LEFT 0xac
#define DOOM_RIGHT 0xae
#define DOOM_STRAFE_L 0xa0
#define DOOM_STRAFE_R 0xa1
#define DOOM_USE 0xa2
#define DOOM_FIRE 0xa3
/* Doom has no default keys for these two; main() binds them to keys Doom does not use. */
#define DOOM_PREV_WEAPON '['
#define DOOM_NEXT_WEAPON ']'
extern int key_prevweapon, key_nextweapon;   /* m_controls.c */
#include "tg_hub.h"
#include "tg_ui.h"
#include "tgc.h"
#include "tg_doom_contract.h"
#include "ui_internal.h"

/* 2D mode: 1920x1080 on VOP0 (5x scale -> 1600x1000). */
#define SCALE_2D 5
#define VIEW_W_2D (DOOMGENERIC_RESX * SCALE_2D)
#define VIEW_H_2D (DOOMGENERIC_RESY * SCALE_2D)
#define VIEW_X_2D ((TG_UI_W - VIEW_W_2D) / 2)
#define VIEW_Y_2D ((TG_UI_H - VIEW_H_2D) / 2)

/* 3D mode (timing 1901): 1280x720@59.91 per VOP.
 * Both menus and gameplay use fixed 1280x720 NV12 (stride 1280) at (0, 0) so
 * plane geometry and blend offsets never change mid-stream. */
#define STEREO_TIMING_3D 1901
#define STEREO_TIMING_2D_NATIVE 2011
#define STEREO_W 1280
#define STEREO_H 720
#define STEREO_STRIDE 1280 /* 256-byte aligned (5 * 256) */
#define STEREO_LUMA (STEREO_STRIDE * STEREO_H)
#define STEREO_NV12_BYTES (STEREO_LUMA + STEREO_LUMA / 2)
#define SCALE_3D 3
#define VIEW_W_3D (DOOMGENERIC_RESX * SCALE_3D) /* 960 */
#define VIEW_H_3D (DOOMGENERIC_RESY * SCALE_3D) /* 600 */
#define VIEW_X_3D ((STEREO_W - VIEW_W_3D) / 2)  /* 160 */
#define VIEW_Y_3D ((STEREO_H - VIEW_H_3D) / 2)  /* 60 */

#define DOOM_SBAR_Y 168
#define STEREO_HIT_PX 2       /* even for NV12 4:2:0 chroma alignment */

#define FRM_DESC_SZ 0x330
#define FRM_MEM 0x20
#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))

#define MOD_ID "doom"
#define LOG_TAG "doom"

int dg_look_head = 1;          /* engine: continuous yaw/pitch (any mode but Stick and RC3) */
float dg_yaw_delta;
float dg_pitch_deg;
int dg_recenter;
const char *dg_message;
unsigned dg_yaw_base;
int dg_yaw_base_valid;
int dg_jump_req;

/* Stereo state read by the engine. Off until the Stereo 3D option turns it on. */
int dg_stereo_enabled;
int dg_stereo_eye;
int dg_stereo_ipd = 4;
int dg_stereo_swap_eyes;
int dg_have_stereo_left;
int dg_sbar_visible = 1;

/* How the view is aimed. Stick L/R strafes in every mode except Stick (there it turns).
 * Motion is the controller's raw yaw (rc_raw.c; up/down ignored), low-passed. RC3 is the FPV
 * Remote Controller 3: its sticks turn and walk, there is no aim. */
enum { LOOK_HEAD, LOOK_MOTION, LOOK_STICK, LOOK_RC3, LOOK_N };
static const char *const LOOK_NAME[LOOK_N] = { "Head", "Motion", "Stick", "RC3" };
#define MOTION_SMOOTH 0.12f   /* how fast filtered yaw follows the raw value */

static tg_ui *g_ui;
static volatile sig_atomic_t g_quit;
static int g_pause;
static int g_skill = 3;
static int g_episode = 1;
static int g_sens = 5;
static int g_look = LOOK_HEAD;
static int g_hub = -1;
static int g_have_ref;
static float g_yaw_ref;
static float g_last_yaw;
static float g_last_pitch;
static int g_have_sample;
static float g_m_ref_ang;                  /* recenter of the controller's yaw */
static int g_m_ref;
static float g_m_yaw_filt;                 /* smoothed Motion yaw */
static int g_m_filt;
static int radio_motion_live;   /* Motion 3 frames come: its joystick, wheel and yaw are read from them */
static int g_back_down;
static int g_back_in_menu;     /* the Back that opened the pause menu is still down */
static int g_use_down;
static int64_t g_use_until;
static int64_t g_back_at;
static int64_t g_back_last_at;
static int64_t g_jump_gate_ms;   /* Back presses before this are not part of a double tap */
#define MENU_HOLD_MS 600
#define BACK_DBL_MS 350
#define USE_HOLD_MS 120
#define TARGET_FRAME_US 16700 /* ~59.88 Hz, just under the 59.91 Hz display refresh */

static unsigned char g_q_key[64];
static unsigned char g_q_down[64];
static int g_qh, g_qt;

enum { RADIO_LEFT_SLOT = 8, RADIO_RIGHT_SLOT, HELD_COUNT };   /* after tg_ui's keys */
static unsigned char g_held_key[HELD_COUNT];
static int g_held[HELD_COUNT];

static const char *SKILL[] = { "Too young to die", "Not too rough", "Hurt me plenty", "Ultra-Violence", "Nightmare" };

/* ---- DJI Goggles 3 stereoscopic display (VOP0 + VOP1 @ 1280x720, timing 1901) ---- */

typedef int (*pop_cb_t)(void *inst, int8_t plane, void *fb, void *user);

typedef struct __attribute__((packed)) {
    uint32_t res, fmt, bitdepth;
} disp_timing_t;

typedef struct __attribute__((packed)) {
    uint8_t enable, glb_alpha_en, pre_blend, _pad0;
    uint32_t glb_alpha_val;
    uint8_t alg, order, _pad1[2];
    uint32_t pos;
    int32_t hoffset, voffset;
} disp_blend_t;

static struct {
    int (*initialize)(void *cfg);
    void *attach_disp;
    int (*device_open)(const char *name, void *cfg, void **h);
    int (*mem_alloc)(void *ion, void **mem, uint32_t size, uint32_t align, uint32_t a5, uint32_t a6);
    int (*mem_map)(void *mem, void **va);
    int (*display_open)(void *dev, void **disp, uint8_t vop);
    int (*aquire_plane)(void *disp, uint8_t mode, int8_t *plane);
    int (*release_plane)(void *disp, int8_t plane);
    int (*register_frame_cycle_callback)(void *disp, int8_t plane, pop_cb_t cb, void *user);
    int (*push_frame)(void *disp, int8_t plane, void *fb);
    int (*blending_set)(void *disp, int8_t plane, void *cfg);
    int (*timing_set)(void *disp, void *cfg);
} S;

static struct {
    int ready;
    int failed;            /* stereo_init() gave up: stay in 2D */
    int timing_failed;     /* the 3D timing was refused; a later try may work */
    int fails;             /* eye pairs the display refused in a row */
    int timing_on;
    void *disp[2];
    int8_t plane[2];
    void *desc[2][UI_FRAMES];
    uint8_t *va[2][UI_FRAMES];
    int busy[2][UI_FRAMES];
    int dirty_margins[2][UI_FRAMES];
    int last_ox[2][UI_FRAMES];
    uint64_t seq[2][UI_FRAMES];
    uint64_t next_seq[2];
    int blend_valid[2];
    int blend_en[2];
    pthread_mutex_t mu;
} g_st;

static void stereo_close(void);

static int stereo_load_hal(void) {
    static int done;
    if (done) return done > 0 ? 0 : -1;
    done = -1;
    void *h = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) return -1;
#define L(f, n) do { *(void **)&S.f = dlsym(h, n); if (!S.f) return -1; } while (0)
    L(initialize, "duss_hal_initialize");
    S.attach_disp = dlsym(h, "duss_hal_attach_disp");
    L(device_open, "duss_hal_device_open");
    L(mem_alloc, "duss_hal_mem_alloc");
    L(mem_map, "duss_hal_mem_map");
    L(display_open, "duss_hal_display_open");
    L(aquire_plane, "duss_hal_display_aquire_plane");
    L(release_plane, "duss_hal_display_release_plane");
    L(register_frame_cycle_callback, "duss_hal_display_register_frame_cycle_callback");
    L(push_frame, "duss_hal_display_push_frame");
    L(blending_set, "duss_hal_display_plane_blending_set");
    L(timing_set, "duss_hal_display_timing_set");
#undef L
    done = 1;
    return 0;
}

static int vop0_is_3d_timing(void) {
    FILE *f = fopen("/proc/display/timing", "r");
    if (!f) return 0;
    char l[256];
    int is_3d = 0;
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "VOP 0:", 6)) {
            is_3d = strstr(l, " 1901 ") != NULL;
            break;
        }
    }
    fclose(f);
    return is_3d;
}

/* dji_arhome draws the Motion controller's cursor and AR home on VOP0 gfx1 in 1920x1080, which
 * scrambles the picture at 3D timing (1280x720), and core.display does not hide that plane.
 * So the service stays stopped while Doom runs. */
static int g_arhome_stopped;

static void arhome_restore(void) {
    rc_raw_stop();                 /* detach from the radio process first */
    if (!g_arhome_stopped) return;
    if (__system_property_set("dji.arhome_service", "1") != 0)
        tgc_log('W', LOG_TAG, "cannot restart dji_arhome");
    g_arhome_stopped = 0;
}

static void arhome_stop(void) {
    char en[PROP_VALUE_MAX];
    if (__system_property_get("dji.arhome_service", en) <= 0 || strcmp(en, "1")) return;
    if (__system_property_set("dji.arhome_service", "0") != 0) {
        tgc_log('W', LOG_TAG, "cannot stop dji_arhome");
        return;
    }
    g_arhome_stopped = 1;
    atexit(arhome_restore);
}

/* Reset VOP0 to 2D timing if a previous stereo session was killed with SIGKILL. */
static void stereo_reset_stale_3d(void) {
    if (!vop0_is_3d_timing()) return;
    pid_t p = fork();
    if (p == 0) {
        if (stereo_load_hal() < 0) _exit(2);
        struct { uint32_t ver, flags; void *attach[16]; } cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.attach[0] = S.attach_disp;
        if (S.initialize(&cfg) != 0) _exit(6);
        void *dev = NULL, *disp = NULL;
        uint32_t zero = 0;
        if (S.device_open("/dev/dji_display", &zero, &dev) != 0) _exit(3);
        if (S.display_open(dev, &disp, 0) != 0) _exit(4);
        disp_timing_t t1 = { STEREO_TIMING_2D_NATIVE, 0, 0 };
        if (S.timing_set(disp, &t1) == 0) _exit(0);
        disp_timing_t t0 = { 0, 0, 0 };
        _exit(S.timing_set(disp, &t0) == 0 ? 0 : 5);
    }
    int st = -1;
    if (p > 0) waitpid(p, &st, 0);
    tgc_log('I', LOG_TAG, "stale 3D timing reset: %s",
            p > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "ok" : "failed");
}

/* 0 if the plane is blended as asked. */
static int stereo_vop_blend(int v, int enable) {
    if (!g_st.disp[v] || !S.blending_set) return 0;
    if (g_st.blend_valid[v] && g_st.blend_en[v] == enable)
        return 0;
    disp_blend_t b = { 0 };
    if (enable) {
        b.enable = 1;
        b.glb_alpha_en = 1;
        b.glb_alpha_val = 255;
    }
    if (S.blending_set(g_st.disp[v], g_st.plane[v], &b) != 0) {
        tgc_log('W', LOG_TAG, "stereo: vop %d blending_set(%d) failed", v, enable);
        return -1;
    }
    g_st.blend_valid[v] = 1;
    g_st.blend_en[v] = enable;
    return 0;
}

static void stereo_mark_margins_dirty(void) {
    for (int v = 0; v < 2; v++)
        for (int i = 0; i < UI_FRAMES; i++)
            g_st.dirty_margins[v][i] = 1;
}

static void stereo_reset_slots(void) {
    pthread_mutex_lock(&g_st.mu);
    memset(g_st.busy, 0, sizeof g_st.busy);
    pthread_mutex_unlock(&g_st.mu);
}

/* Returns 0 if VOP0 is confirmed back in 2D timing, -1 if restoration failed
 * (leaving g_st.timing_on set so cleanup can retry on exit). */
static int stereo_timing_off(void) {
    if (!g_st.timing_on || !g_st.disp[0] || !S.timing_set) return 0;
    g_st.blend_valid[0] = g_st.blend_valid[1] = 0;
    stereo_vop_blend(1, 0);
    stereo_vop_blend(0, 0);
    disp_timing_t t1 = { STEREO_TIMING_2D_NATIVE, 0, 0 };
    int r = S.timing_set(g_st.disp[0], &t1);
    if (r == 0 && !vop0_is_3d_timing()) {
        g_st.timing_on = 0;
        tgc_log('I', LOG_TAG, "stereo: VOP0 restored to 2D native timing (%d)", STEREO_TIMING_2D_NATIVE);
        return 0;
    }
    tgc_log('W', LOG_TAG, "stereo: VOP0 timing_set(%d) -> %d (3d=%d), retrying 0",
            STEREO_TIMING_2D_NATIVE, r, vop0_is_3d_timing());
    disp_timing_t t0 = { 0, 0, 0 };
    r = S.timing_set(g_st.disp[0], &t0);
    int still_3d = vop0_is_3d_timing();
    if (r == 0 && !still_3d) {
        g_st.timing_on = 0;
        tgc_log('I', LOG_TAG, "stereo: VOP0 timing_set(0) -> ok");
        return 0;
    }
    tgc_log('E', LOG_TAG, "stereo: VOP0 2D restore failed (r=%d, 3d=%d)", r, still_3d);
    return -1;
}

static void on_term_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static void reclaim_vop(int v, void *fb) {
    pthread_mutex_lock(&g_st.mu);
    uint64_t pop_seq = 0;
    for (int i = 0; i < UI_FRAMES; i++) {
        if (g_st.desc[v][i] == fb) {
            pop_seq = g_st.seq[v][i];
            g_st.busy[v][i] = 0;
            break;
        }
    }
    if (pop_seq > 0) {
        for (int i = 0; i < UI_FRAMES; i++) {
            if (g_st.busy[v][i] && g_st.seq[v][i] < pop_seq)
                g_st.busy[v][i] = 0;
        }
    }
    pthread_mutex_unlock(&g_st.mu);
}

static int on_pop_vop0(void *inst, int8_t plane, void *fb, void *user) {
    (void)inst; (void)plane; (void)user;
    reclaim_vop(0, fb);
    tg_ui *ui = g_ui;
    if (ui) {
        pthread_mutex_lock(&ui->mu);
        for (int i = 0; i < UI_FRAMES; i++) {
            if (ui->desc[i] == fb) ui->busy[i] = 0;
        }
        pthread_mutex_unlock(&ui->mu);
    }
    return 0;
}

static int on_pop_vop1(void *inst, int8_t plane, void *fb, void *user) {
    (void)inst; (void)plane; (void)user;
    reclaim_vop(1, fb);
    return 0;
}

static void set_desc_geom(void *d, uint32_t w, uint32_t h, uint32_t stride) {
    uint32_t luma = stride * h;
    U32(d, 0x28) = 2;
    U32(d, 0x38) = w;
    U32(d, 0x3c) = h;
    U32(d, 0x40) = stride;
    U32(d, 0x4c) = h;
    U32(d, 0x50) = luma;
    U32(d, 0x5c) = stride;
    U32(d, 0x60) = luma;
    U32(d, 0x68) = h / 2;
    U32(d, 0x6c) = luma / 2;
    U32(d, 0xb0) = 2;
}

static void release_vop_slot(int v, int slot) {
    pthread_mutex_lock(&g_st.mu);
    g_st.busy[v][slot] = 0;
    pthread_mutex_unlock(&g_st.mu);
}

static int acquire_vop_slot(int v) {
    int slot = -1;
    for (int t = 0; t < 50 && slot < 0; t++) {
        pthread_mutex_lock(&g_st.mu);
        for (int i = 0; i < UI_FRAMES; i++) {
            if (!g_st.busy[v][i]) {
                slot = i;
                g_st.busy[v][i] = 1;
                g_st.seq[v][i] = ++g_st.next_seq[v];
                break;
            }
        }
        pthread_mutex_unlock(&g_st.mu);
        if (slot < 0) usleep(2000);
    }
    return slot;
}

static int push_vop_slot(int v, int slot) {
    int r = S.push_frame(g_st.disp[v], g_st.plane[v], g_st.desc[v][slot]);
    if (r != 0)
        release_vop_slot(v, slot);
    return r;
}

static int submit_eye_pair(int s0, int s1) {
    int r0 = push_vop_slot(0, s0);
    int r1 = push_vop_slot(1, s1);
    int b0 = r0 == 0 ? stereo_vop_blend(0, 1) : 0;
    int b1 = r1 == 0 ? stereo_vop_blend(1, 1) : 0;
    if (r0 != 0 || r1 != 0 || b0 != 0 || b1 != 0) {
        tgc_log('W', LOG_TAG, "stereo: eye-pair push incomplete (vop0=%d vop1=%d blend=%d,%d)", r0, r1, b0, b1);
        return -1;
    }
    return 0;
}

/* Downscale 1920x1080 BGRA (g_ui->px) directly to 1280x720 NV12 in ION. */
static void downscale_1080_to_nv12_720(const uint32_t *src, uint8_t *out) {
    uint8_t *uv = out + STEREO_LUMA;
    for (int y = 0; y < STEREO_H; y += 2) {
        const uint32_t *r0 = src + (size_t)((y * 3) / 2) * TG_UI_W;
        const uint32_t *r1 = src + (size_t)(((y + 1) * 3) / 2) * TG_UI_W;
        uint8_t *y0 = out + (size_t)y * STEREO_STRIDE;
        uint8_t *y1 = y0 + STEREO_STRIDE;
        uint8_t *c = uv + (size_t)(y / 2) * STEREO_STRIDE;
        for (int x = 0; x < STEREO_W; x += 2) {
            int sx0 = (x * 3) / 2, sx1 = ((x + 1) * 3) / 2;
            const uint32_t q[4] = { r0[sx0], r0[sx1], r1[sx0], r1[sx1] };
            uint8_t *dst[4] = { &y0[x], &y0[x + 1], &y1[x], &y1[x + 1] };
            int rs = 0, gs = 0, bs = 0;
            for (int k = 0; k < 4; k++) {
                int r = (q[k] >> 16) & 255, g = (q[k] >> 8) & 255, b = q[k] & 255;
                *dst[k] = (uint8_t)(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
                rs += r; gs += g; bs += b;
            }
            rs >>= 2; gs >>= 2; bs >>= 2;
            c[x] = (uint8_t)(128 + ((-26 * rs - 87 * gs + 112 * bs + 128) >> 8));
            c[x + 1] = (uint8_t)(128 + ((112 * rs - 102 * gs - 10 * bs + 128) >> 8));
        }
    }
}

static int stereo_set_timing(int on) {
    if (!g_st.ready || !g_st.disp[0] || !S.timing_set) return -1;
    if (on && !g_st.timing_on) {
        g_st.blend_valid[0] = g_st.blend_valid[1] = 0;
        stereo_reset_slots();
        disp_timing_t t = { STEREO_TIMING_3D, 0, 0 };
        if (S.timing_set(g_st.disp[0], &t) == 0) {
            g_st.timing_on = 1;
            g_st.timing_failed = 0;
            tgc_log('I', LOG_TAG, "stereo 3D timing on (%d, 1280x720/eye)", STEREO_TIMING_3D);
            return 0;
        }
        stereo_vop_blend(1, 0);
        g_st.timing_failed = 1;
        tgc_log('W', LOG_TAG, "stereo 3D timing_set(%d) failed", STEREO_TIMING_3D);
        return -1;
    } else if (!on && g_st.timing_on) {
        if (stereo_timing_off() != 0)
            return -1;
        stereo_reset_slots();
        stereo_vop_blend(0, 1);
    }
    return 0;
}

static void stereo_fail_cleanup(void) {
    if (g_st.disp[1] && S.release_plane) {
        stereo_vop_blend(1, 0);
        S.release_plane(g_st.disp[1], g_st.plane[1]);
    }
    g_st.disp[1] = NULL;
    g_st.ready = 0;
    g_st.failed = 1;
    dg_stereo_enabled = 0;
}

/* Every allocation is kept in g_st as soon as it exists: duss_hal_mem_free is not used
 * (ui.c explains why), so a failed setup keeps what it got and a later try reuses it. */
static int alloc_vop_frames(tg_ui *ui, int v) {
    for (int i = 0; i < UI_FRAMES; i++) {
        void *d = g_st.desc[v][i];
        if (!d) {
            d = calloc(1, FRM_DESC_SZ);
            if (!d) {
                tgc_log('W', LOG_TAG, "stereo: vop %d descriptor %d failed", v, i);
                return -1;
            }
            g_st.desc[v][i] = d;
        }
        if (!PTR(d, FRM_MEM) &&
            S.mem_alloc(ui->ion, (void **)((uint8_t *)d + FRM_MEM), STEREO_NV12_BYTES, 0x80, 0, 0) != 0) {
            tgc_log('W', LOG_TAG, "stereo: vop %d ION alloc %d failed", v, i);
            return -1;
        }
        if (!g_st.va[v][i]) {
            void *va = NULL;
            S.mem_map(PTR(d, FRM_MEM), &va);
            if (!va) {
                tgc_log('W', LOG_TAG, "stereo: vop %d ION map %d failed", v, i);
                return -1;
            }
            g_st.va[v][i] = va;
            memset(va, 16, STEREO_LUMA);
            memset((uint8_t *)va + STEREO_LUMA, 128, STEREO_LUMA / 2);
            set_desc_geom(d, STEREO_W, STEREO_H, STEREO_STRIDE);
        }
        g_st.dirty_margins[v][i] = 0;
        g_st.last_ox[v][i] = -1;
    }
    return 0;
}

static void stereo_init(tg_ui *ui) {
    if (!ui || !ui->dev || !ui->ion || !ui->disp) {
        g_st.failed = 1;
        dg_stereo_enabled = 0;
        return;
    }
    if (stereo_load_hal() < 0) {
        tgc_log('W', LOG_TAG, "stereo: HAL symbols unavailable, falling back to 2D");
        g_st.failed = 1;
        dg_stereo_enabled = 0;
        return;
    }
    pthread_mutex_init(&g_st.mu, NULL);
    g_st.disp[0] = ui->disp;
    g_st.plane[0] = ui->plane;
    if (alloc_vop_frames(ui, 0) < 0 || alloc_vop_frames(ui, 1) < 0) {
        stereo_fail_cleanup();
        return;
    }
    if (S.display_open(ui->dev, &g_st.disp[1], 1) != 0) {
        tgc_log('W', LOG_TAG, "stereo: display_open(vop 1) failed");
        stereo_fail_cleanup();
        return;
    }
    g_st.plane[1] = 4;
    if (S.aquire_plane(g_st.disp[1], 6, &g_st.plane[1]) != 0) {
        tgc_log('W', LOG_TAG, "stereo: acquire VIDEO0 on vop 1 failed");
        g_st.disp[1] = NULL;
        stereo_fail_cleanup();
        return;
    }
    stereo_vop_blend(1, 0);
    /* Register VOP1 first so VOP0's tg_ui callback is untouched if VOP1 fails. */
    if (S.register_frame_cycle_callback(g_st.disp[1], g_st.plane[1], on_pop_vop1, NULL) != 0) {
        tgc_log('W', LOG_TAG, "stereo: vop 1 frame-cycle callback failed, staying in 2D");
        stereo_fail_cleanup();
        return;
    }
    if (S.register_frame_cycle_callback(g_st.disp[0], g_st.plane[0], on_pop_vop0, NULL) != 0) {
        tgc_log('W', LOG_TAG, "stereo: vop 0 frame-cycle callback failed, staying in 2D");
        stereo_fail_cleanup();
        return;
    }

    g_st.ready = 1;
    atexit(stereo_close);
}

/* The VOP1 plane, its buffers and the frame callbacks are set up on the first
 * enable, so a run with Stereo 3D off never touches them. */
static int stereo_probe(void) {
    for (int t = 0; t < 5; t++) {
        int s0 = acquire_vop_slot(0);
        int s1 = acquire_vop_slot(1);
        if (s0 >= 0 && s1 >= 0) {
            if (submit_eye_pair(s0, s1) == 0) return 0;
        } else {
            if (s0 >= 0) release_vop_slot(0, s0);
            if (s1 >= 0) release_vop_slot(1, s1);
        }
        usleep(20000);
    }
    return -1;
}

/* On counts only once both planes took a frame; if they do not, 2D stays and Unavailable shows. */
static int stereo_enable(int on) {
    if (on && !g_st.ready && !g_st.failed) stereo_init(g_ui);
    if (stereo_set_timing(on) != 0) return -1;
    if (on && stereo_probe() != 0) {
        tgc_log('W', LOG_TAG, "stereo: the display took no eye pair, staying in 2D");
        stereo_set_timing(0);
        g_st.timing_failed = 1;
        return -1;
    }
    return 0;
}

#define STEREO_FAIL_LIMIT 30
/* Feed every pair's outcome here. A display that keeps refusing them ends 3D for this run
 * (the saved choice stays); returns 1 once that happened. */
static int stereo_note(int ok) {
    if (ok) {
        g_st.fails = 0;
        return 0;
    }
    if (++g_st.fails < STEREO_FAIL_LIMIT) return 0;
    g_st.fails = 0;
    tgc_log('W', LOG_TAG, "stereo: the display keeps refusing frames, back to 2D");
    dg_stereo_enabled = 0;
    stereo_set_timing(0);
    g_st.timing_failed = 1;
    return 1;
}

static void stereo_close(void) {
    if (!g_st.ready && !g_st.timing_on && !g_st.disp[1]) return;
    g_st.blend_valid[0] = g_st.blend_valid[1] = 0;
    stereo_vop_blend(1, 0);
    stereo_vop_blend(0, 0);
    if (g_st.disp[1] && S.release_plane) {
        int r = S.release_plane(g_st.disp[1], g_st.plane[1]);
        if (r != 0) tgc_log('W', LOG_TAG, "stereo: release_plane(vop 1) -> %d", r);
        g_st.disp[1] = NULL;
    }
    stereo_timing_off();
    g_st.ready = 0;
}

static void ui_close_safe(void) {
    tg_ui *ui = g_ui;
    g_ui = NULL;
    if (ui) tg_ui_close(ui);
}

/* Returns 1 if presented, 0 if slot acquisition or eye-pair push failed. */
static int present_mono(void) {
    if (g_st.timing_on && g_st.ready) {
        ui_state_flush(g_ui);   /* tg_ui_present() would, and host tools read this */
        int s0 = acquire_vop_slot(0);
        int s1 = acquire_vop_slot(1);
        if (s0 >= 0 && s1 >= 0) {
            downscale_1080_to_nv12_720(tg_ui_pixels(g_ui), g_st.va[0][s0]);
            memcpy(g_st.va[1][s1], g_st.va[0][s0], STEREO_NV12_BYTES);
            g_st.dirty_margins[0][s0] = 1;
            g_st.dirty_margins[1][s1] = 1;
            int ok = submit_eye_pair(s0, s1) == 0;
            if (stereo_note(ok)) {
                tg_ui_present(g_ui);
                return 1;
            }
            return ok;
        }
        if (s0 >= 0) release_vop_slot(0, s0);
        if (s1 >= 0) release_vop_slot(1, s1);
        if (stereo_note(0)) {
            tg_ui_present(g_ui);
            return 1;
        }
        return 0;
    }
    tg_ui_present(g_ui);
    return 1;
}

static int look_hub(void) { return g_look == LOOK_HEAD; }
static int look_pad(void) { return g_look == LOOK_MOTION; }
static int look_fixed(void) { return g_look == LOOK_STICK || g_look == LOOK_RC3; }   /* no aim */
static int look_strafe(void) { return !look_fixed(); }

static void enqueue(int down, unsigned char key) {
    int next = (g_qt + 1) % 64;
    if (next == g_qh) return;
    g_q_key[g_qt] = key;
    g_q_down[g_qt] = (unsigned char)(down ? 1 : 0);
    g_qt = next;
}

static void release_held(void) {
    for (int i = 0; i < HELD_COUNT; i++) {
        if (!g_held[i]) continue;
        enqueue(0, g_held_key[i]);
        g_held[i] = 0;
    }
}

static float wrap_deg(float d) {
    while (d > 180.f) d -= 360.f;
    while (d < -180.f) d += 360.f;
    return d;
}

static float sens_scale(void) {
    float s = g_sens / 5.f;
    if (s < 0.2f) s = 0.2f;
    return s;
}

static void apply_sample(float yaw, float pitch) {
    g_last_yaw = yaw;
    g_last_pitch = pitch;
    g_have_sample = 1;
    if (!g_have_ref) {
        g_yaw_ref = yaw;
        g_have_ref = 1;
        dg_recenter = 1;
    }
}

static int controller_yaw(float *deg) {
    rc_raw_frame f;
    if (!radio_motion_live || !rc_raw_get(&f)) return 0;
    *deg = f.yaw_deg;
    return 1;
}

/* Build dg_yaw_delta / dg_pitch_deg from the active look sources. */
static void look_compose(void) {
    float yaw = 0, pitch = 0;
    float s = sens_scale();
    if (look_hub() && g_have_ref) {
        yaw = wrap_deg(g_last_yaw - g_yaw_ref) * s;
        pitch = g_last_pitch * s;
    }
    float ang;
    if (look_pad()) {
        if (controller_yaw(&ang)) {
            if (!g_m_ref) {
                g_m_ref_ang = ang;
                g_m_ref = 1;
                g_m_yaw_filt = 0;
                g_m_filt = 1;
                dg_recenter = 1;
            }
            float myaw = (ang - g_m_ref_ang) * sens_scale();   /* 1:1 at sensitivity 5 */
            if (!g_m_filt) {
                g_m_yaw_filt = myaw;
                g_m_filt = 1;
            } else {
                g_m_yaw_filt += (myaw - g_m_yaw_filt) * MOTION_SMOOTH;
            }
        }
        yaw = g_m_filt ? g_m_yaw_filt : 0;   /* left/right only; kept while no Motion 3 frames come */
        pitch = 0;
    }
    if (look_fixed()) {
        yaw = 0;
        pitch = 0;
    }
    dg_yaw_delta = yaw;
    dg_pitch_deg = pitch;
}

static void hub_close(void) {
    if (g_hub >= 0) tg_hub_close(g_hub);
    g_hub = -1;
}

static int hub_open(void) {
    int st;
    tg_hub_welcome w;
    if (g_hub >= 0) return 0;
    g_hub = tg_hub_open(MOD_ID, &w, &st);
    if (g_hub < 0) {
        tgc_log('W', "doom", "hub: %s", tg_hub_strerror(st));
        return -1;
    }
    st = tg_hub_subscribe(g_hub, TG_HUB_TOPIC_IMU);
    if (st != TG_HUB_OK) {
        tgc_log('W', "doom", "imu: %s", tg_hub_strerror(st));
        hub_close();
        return -1;
    }
    tgc_log('I', "doom", "imu on");
    return 0;
}

static void hub_poll(void) {
    if (g_hub < 0) return;
    for (;;) {
        tg_hub_msg m;
        int r = tg_hub_recv(g_hub, &m, 0);
        if (r == 0) return;
        if (r < 0) {
            tgc_log('W', "doom", "imu dropped");
            hub_close();
            return;
        }
        if (m.hdr.type == TG_HUB_SAMPLE && m.hdr.topic == TG_HUB_TOPIC_IMU) {
            float yaw, pitch, roll;
            tg_hub_imu_ypr(&m.u.imu, &yaw, &pitch, &roll);
            apply_sample(yaw, pitch);
        }
    }
}

/* Makes where the head or controller points now the straight-ahead of the view, and keeps the
 * view where it is: the facing the game has now (dg_recenter) is the forward direction. For a
 * start, a new look mode and a level change. */
static void recenter(void) {
    if (look_hub()) hub_poll();
    if (g_have_sample) g_yaw_ref = g_last_yaw;
    g_have_ref = g_have_sample;
    float ang;
    if (controller_yaw(&ang)) {
        g_m_ref_ang = ang;
        g_m_ref = 1;
        g_m_yaw_filt = 0;
        g_m_filt = 1;
    } else {
        g_m_ref = 0;
        g_m_filt = 0;
    }
    look_compose();
    dg_recenter = 1;
}

#define RECENTER_BEFORE_MS 200   /* pressing the wheel moves the controller: use where it was before */

/* The player's recenter (wheel click, pause menu): the view turns back to the forward direction
 * (dg_yaw_base, where the game faced when the aim last started from zero) and where the head or
 * controller points now becomes straight ahead, as in VR. */
static void view_recenter(void) {
    float was = dg_yaw_delta;
    if (look_hub()) hub_poll();
    if (g_have_sample) g_yaw_ref = g_last_yaw;
    g_have_ref = g_have_sample;
    float ang;
    int have = (radio_motion_live && rc_raw_yaw_ago(RECENTER_BEFORE_MS, &ang)) || controller_yaw(&ang);
    if (have) {
        g_m_ref_ang = ang;
        g_m_ref = 1;
        g_m_yaw_filt = 0;
        g_m_filt = 1;
    } else {
        g_m_ref = 0;
        g_m_filt = 0;
    }
    look_compose();
    dg_message = "Recentered";
    tgc_log('I', LOG_TAG, "recenter: look %s, view was %.1f deg off forward, controller yaw %s%.1f", LOOK_NAME[g_look],
            was, have ? "" : "none ", have ? ang : 0.f);
}

static void set_look(int mode) {
    if (mode < 0) mode = LOOK_N - 1;
    if (mode >= LOOK_N) mode = 0;
    release_held();               /* the slots are rebuilt for the new mode on the next poll */
    g_look = mode;
    dg_look_head = !look_fixed();
    if (look_hub()) {
        if (hub_open() == 0) recenter();
        else look_compose();
    } else {
        hub_close();
        if (g_look == LOOK_MOTION) {
            g_m_ref = 0;               /* next pointer sample is straight ahead */
            g_m_filt = 0;
        }
        look_compose();
    }
}

static int64_t g_cfg_poll_at;
static int g_stereo_rejected = -1;   /* a stereo value the app asked for and could not be applied */

/* core.settings writes the options to the config file; take the live ones over while
 * running. Call it between frames. 1 if something changed. */
static int cfg_poll(void) {
    int64_t now = tgc_mono_ms();
    char v[32];
    int changed = 0;
    if (now < g_cfg_poll_at) return 0;
    g_cfg_poll_at = now + 500;
    if (tgc_cfg_get(MOD_ID, "look", v, sizeof v) >= 0) {
        int want = g_look;
        for (int i = 0; i < LOOK_N; i++)
            if (!strcmp(v, LOOK_NAME[i])) { want = i; break; }
        if (want != g_look) {
            set_look(want);
            changed = 1;
        }
    }
    if (tgc_cfg_get(MOD_ID, "sensitivity", v, sizeof v) >= 0) {
        int n = atoi(v);
        if (n >= 1 && n <= 10 && n != g_sens) {
            g_sens = n;
            look_compose();
            changed = 1;
        }
    }
    if (tgc_cfg_get(MOD_ID, "swap_eyes", v, sizeof v) >= 0) {
        int want = strcmp(v, "Swapped") == 0;
        if (want != dg_stereo_swap_eyes) {
            dg_stereo_swap_eyes = want;
            stereo_mark_margins_dirty();
            changed = 1;
        }
    }
    if (tgc_cfg_get(MOD_ID, "ipd", v, sizeof v) >= 0) {
        int n = atoi(v);
        if (n >= 1 && n <= 10 && n != dg_stereo_ipd) {
            dg_stereo_ipd = n;
            changed = 1;
        }
    }
    if (tgc_cfg_get(MOD_ID, "stereo", v, sizeof v) >= 0) {
        int want = strcmp(v, "On") == 0;
        if (want == dg_stereo_enabled) {
            g_stereo_rejected = -1;
        } else if (want != g_stereo_rejected) {
            if (!g_st.failed && stereo_enable(want) == 0) {
                dg_stereo_enabled = want;
                changed = 1;
            } else {
                g_stereo_rejected = want;
            }
        }
    }
    return changed;
}

static void load_cfg(void) {
    char v[32];
    if (tgc_cfg_get(MOD_ID, "look", v, sizeof v) >= 0) {
        g_look = LOOK_HEAD;
        for (int i = 0; i < LOOK_N; i++)
            if (!strcmp(v, LOOK_NAME[i])) { g_look = i; break; }
        if (!strcmp(v, "Head+Motion")) g_look = LOOK_HEAD;   /* removed */
    }
    dg_look_head = !look_fixed();
    if (tgc_cfg_get(MOD_ID, "sensitivity", v, sizeof v) >= 0) {
        int n = atoi(v);
        if (n >= 1 && n <= 10) g_sens = n;
    }
    if (tgc_cfg_get(MOD_ID, "stereo", v, sizeof v) >= 0)
        dg_stereo_enabled = strcmp(v, "On") == 0;
    if (tgc_cfg_get(MOD_ID, "ipd", v, sizeof v) >= 0) {
        int n = atoi(v);
        if (n >= 1 && n <= 10) dg_stereo_ipd = n;
    }
    if (tgc_cfg_get(MOD_ID, "swap_eyes", v, sizeof v) >= 0)
        dg_stereo_swap_eyes = strcmp(v, "Swapped") == 0;
}

static int bundled_iwad(char *out, size_t n) {
    char exe[512];
    ssize_t r = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (r <= 0 || (size_t)r >= sizeof exe) return 0;
    exe[r] = 0;
    char *slash = strrchr(exe, '/');
    if (!slash) return 0;
    *slash = 0;
    slash = strrchr(exe, '/');
    if (!slash) return 0;
    *slash = 0;
    snprintf(out, n, "%s/assets/doom1.wad", exe);
    return access(out, R_OK) == 0;
}

static int find_iwad(char *out, size_t n) {
    const char *dir = getenv("TG_DATA_DIR");
    const char *names[] = {
        "iwad.wad", "doom1.wad", "DOOM1.WAD", "freedoom1.wad", "freedoom2.wad",
        "doom.wad", "DOOM.WAD", "doom2.wad", "DOOM2.WAD", NULL
    };
    if (!dir || !*dir) dir = "/data/vendor/tinkerglass/data/" MOD_ID;
    for (int i = 0; names[i]; i++) {
        snprintf(out, n, "%s/%s", dir, names[i]);
        if (access(out, R_OK) == 0) return 1;
    }
    if (bundled_iwad(out, n)) return 1;
    snprintf(out, n, "%s/iwad.wad", dir);
    return 0;
}

static int lump_named(const unsigned char *n, const char *want) {
    size_t len = strlen(want);
    if (len > 8 || strncasecmp((const char *)n, want, len) != 0) return 0;
    for (size_t i = len; i < 8; i++) if (n[i] != 0 && n[i] != ' ') return 0;
    return 1;
}

/* The app stores every upload as iwad.wad. Doom II, TNT and Plutonia all
 * contain MAP01, so the filename cannot separate them. TNT has REDTNT2,
 * Plutonia has CAMO1. */
static const char *wad_pack(const char *path) {
    FILE *f = fopen(path, "rb");
    unsigned char hdr[12];
    int32_t nlumps, offs;
    int tnt = 0, plut = 0;
    if (!f) return NULL;
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "IWAD", 4) != 0) {
        fclose(f);
        return NULL;
    }
    memcpy(&nlumps, hdr + 4, 4);
    memcpy(&offs, hdr + 8, 4);
    if (nlumps < 1 || nlumps > 20000 || fseek(f, offs, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    for (int32_t i = 0; i < nlumps; i++) {
        unsigned char ent[16];
        if (fread(ent, 1, 16, f) != 16) break;
        if (lump_named(ent + 8, "REDTNT2")) tnt = 1;
        else if (lump_named(ent + 8, "CAMO1")) plut = 1;
    }
    fclose(f);
    if (tnt) return "tnt";
    if (plut) return "plutonia";
    return NULL;
}

/* tg dev snap writes a request file; the UI toolkit answers it from tg_ui_key,
 * which this loop does not use, so answer it here. */
static void answer_snap(void) {
    char req[TGC_PATH_MAX], buf[16] = "";
    if (!g_ui) return;
    ui_state_poll(g_ui);
    tgc_join(req, sizeof req, TG_PATH_RUN, TG_FILE_SCREENCAP_REQ);
    if (access(req, F_OK) != 0) return;
    long n = tgc_read(req, buf, sizeof buf);
    unlink(req);
    int s = n > 0 ? atoi(buf) : 1;
    if (s != 2 && s != 4) s = 1;
    int w = TG_UI_W / s, h = TG_UI_H / s;
    uint32_t *o = malloc((size_t)w * h * 4);
    if (!o) return;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            unsigned sum[4] = { 0, 0, 0, 0 };
            for (int dy = 0; dy < s; dy++) {
                for (int dx = 0; dx < s; dx++) {
                    uint32_t p = g_ui->px[(size_t)(y * s + dy) * TG_UI_W + x * s + dx];
                    for (int c = 0; c < 4; c++) sum[c] += (p >> (8 * c)) & 255;
                }
            }
            uint32_t v = 0;
            for (int c = 0; c < 4; c++) v |= (sum[c] / (unsigned)(s * s)) << (8 * c);
            o[(size_t)y * w + x] = v;
        }
    }
    char outp[TGC_PATH_MAX];
    tgc_join(outp, sizeof outp, TG_PATH_RUN, TG_FILE_SCREENCAP);
    tgc_write_atomic(outp, o, (size_t)w * h * 4, 0644);
    free(o);
}

/* Convert the live 320x200 indexed gameplay frame into g_ui->px only when a
 * screencap request is pending (zero overhead during normal gameplay). */
static void answer_snap_indexed(const uint8_t *idx) {
    char req[TGC_PATH_MAX];
    if (!g_ui || !idx) return;
    tgc_join(req, sizeof req, TG_PATH_RUN, TG_FILE_SCREENCAP_REQ);
    if (access(req, F_OK) != 0) return;
    uint32_t *px = tg_ui_pixels(g_ui);
    memset(px, 0, (size_t)TG_UI_W * TG_UI_H * 4);
    for (int y = 0; y < DOOMGENERIC_RESY; y++) {
        uint32_t *row = px + (size_t)(VIEW_Y_2D + y * SCALE_2D) * TG_UI_W + VIEW_X_2D;
        const uint8_t *src = idx + (size_t)y * DOOMGENERIC_RESX;
        for (int x = 0; x < DOOMGENERIC_RESX; x++) {
            uint32_t p = dg_pal_bgra[src[x]];
            uint32_t *d = row + x * SCALE_2D;
            for (int k = 0; k < SCALE_2D; k++) d[k] = p;
        }
        for (int k = 1; k < SCALE_2D; k++)
            memcpy(row + (size_t)k * TG_UI_W, row, (size_t)VIEW_W_2D * 4);
    }
    answer_snap();
}

static const struct { const char *dev; int code; int key; } KEYMAP[] = {
    { TG_KEY_UP_DEV, TG_KEY_UP_CODE, TG_UI_UP },
    { TG_KEY_DOWN_DEV, TG_KEY_DOWN_CODE, TG_UI_DOWN },
    { TG_KEY_LEFT_DEV, TG_KEY_LEFT_CODE, TG_UI_LEFT },
    { TG_KEY_RIGHT_DEV, TG_KEY_RIGHT_CODE, TG_UI_RIGHT },
    { TG_KEY_OK_DEV, TG_KEY_OK_CODE, TG_UI_OK },
    { TG_KEY_BACK_DEV, TG_KEY_BACK_CODE, TG_UI_BACK },
};

#ifdef input_event_sec
#define EV_MS(e) ((int64_t)(e)->input_event_sec * 1000 + (e)->input_event_usec / 1000)
#else
#define EV_MS(e) ((int64_t)(e)->time.tv_sec * 1000 + (e)->time.tv_usec / 1000)
#endif

/* ---- the stick --------------------------------------------------------------
 * What the stick sends (recorded on fw 01.00.1600, sampled every 60 ms): it is
 * in one direction at a time, never two. Moving from one direction straight to
 * another sends only the press of the new one. The release comes when the stick
 * returns to the middle, and only for the direction it was in last. So a
 * direction left sideways stays down in the kernel, and the kernel then drops
 * that key's next press as a repeat of a key that is already down: the stick
 * can go back there, or be pushed there again, without any event.
 *
 * Two things follow. Reading: a press means the stick is there now, a release
 * means it is in the middle and nothing is held. Repairing: the key the stick
 * left gets the release it never got, written into the input device, so its
 * next press arrives. That write comes back to us as an event, which is not
 * the stick returning to the middle; g_echo counts those.
 *
 * Forward plus strafe: the stick cannot say both, so the direction it came
 * from stays held as long as the new one is at a right angle to it, until the
 * stick goes back there or to the middle. */
#define STICK_HEAL_MS 50      /* under one sample: the stick cannot have moved on yet */
#define STICK_LINGER_MS 150   /* a diagonal that flips between its two directions stays one */
static int g_inj_fd = -1;
static int g_k_down[8];       /* the kernel's key state as the events imply it, by TG_UI_* */
static int g_echo[8];
static int g_cur, g_combo, g_linger;
static int64_t g_linger_until;
static const int STICK[4] = { TG_UI_UP, TG_UI_DOWN, TG_UI_LEFT, TG_UI_RIGHT };

static int stick_dir(int key) {
    return key == TG_UI_UP || key == TG_UI_DOWN || key == TG_UI_LEFT || key == TG_UI_RIGHT;
}

static int stick_opposite(int a, int b) {
    return (a == TG_UI_UP && b == TG_UI_DOWN) || (a == TG_UI_DOWN && b == TG_UI_UP) ||
           (a == TG_UI_LEFT && b == TG_UI_RIGHT) || (a == TG_UI_RIGHT && b == TG_UI_LEFT);
}

static int stick_code(int key) {
    for (size_t k = 0; k < sizeof KEYMAP / sizeof KEYMAP[0]; k++)
        if (KEYMAP[k].key == key) return KEYMAP[k].code;
    return -1;
}

/* How long ago the kernel stamped this event. The clock is the wall clock
 * unless someone changed it; whichever fits is taken. */
static long ev_age_ms(const struct input_event *ev) {
    static const clockid_t clocks[2] = { CLOCK_REALTIME, CLOCK_MONOTONIC };
    int64_t t = EV_MS(ev);
    long best = -1;
    for (int i = 0; i < 2; i++) {
        struct timespec ts;
        if (clock_gettime(clocks[i], &ts) != 0) continue;
        int64_t d = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 - t;
        if (d < 0 && d > -20) d = 0;
        if (d >= 0 && (best < 0 || d < best)) best = (long)d;
    }
    return best < 0 ? 1000000 : best;
}

static void stick_inject_release(int key) {
    struct input_event ev[2];
    int code = stick_code(key);
    if (g_inj_fd < 0 || code < 0) return;
    memset(ev, 0, sizeof ev);
    ev[0].type = EV_KEY;
    ev[0].code = (unsigned short)code;
    ev[1].type = EV_SYN;
    ev[1].code = SYN_REPORT;
    if (write(g_inj_fd, ev, sizeof ev) != (ssize_t)sizeof ev) {
        tgc_log('W', "doom", "stick: release of key %d not written (%s); a direction can miss a press", code, strerror(errno));
        close(g_inj_fd);
        g_inj_fd = -1;
        return;
    }
    g_k_down[key] = 0;
    g_echo[key]++;
}

/* Release every direction the kernel still holds except `keep`. */
static void stick_heal(int keep) {
    for (int i = 0; i < 4; i++)
        if (STICK[i] != keep && g_k_down[STICK[i]]) stick_inject_release(STICK[i]);
}

/* Keys left down before we started are unknown: release all four once. */
static void stick_open(void) {
    char p[64];
    snprintf(p, sizeof p, "%s/%s", TG_PATH_INPUT_DIR, TG_KEY_UP_DEV);
    g_inj_fd = open(p, O_WRONLY | O_CLOEXEC | O_NONBLOCK);
    if (g_inj_fd < 0) {
        tgc_log('W', "doom", "stick: %s not writable (%s); a direction can miss a press", p, strerror(errno));
        return;
    }
    for (int i = 0; i < 4; i++) stick_inject_release(STICK[i]);
}

/* One stick key event. 1 = it was our own release coming back: not for the caller. */
static int stick_event(int key, const struct input_event *ev) {
    if (ev->value == 0) {
        g_k_down[key] = 0;
        if (g_echo[key] > 0) {
            g_echo[key]--;
            return 1;
        }
        g_cur = g_combo = g_linger = 0;
        stick_heal(0);
        return 0;
    }
    if (ev->value != 1) return 0;
    g_echo[key] = 0;       /* a release of ours would have come before this press */
    g_k_down[key] = 1;
    if (key != g_cur) {
        if (key == g_combo) {              /* back where it came from: the other one ends */
            g_linger = g_cur;
            g_linger_until = tgc_mono_ms() + STICK_LINGER_MS;
            g_combo = 0;
        } else if (g_cur && !stick_opposite(g_cur, key)) {
            g_combo = g_cur;
        }
        g_cur = key;
        if (g_linger == key) g_linger = 0;
    }
    if (ev_age_ms(ev) < STICK_HEAL_MS) stick_heal(key);
    return 0;
}

/* ---- the motion controller --------------------------------------------------
 * What an RC Motion 3 sends to the goggles with the drone off (recorded on fw
 * 01.00.1600). It arrives as input devices of its own, found by name: their
 * numbers depend on when the controller connected.
 *
 *   wheel_keys  the joystick as four keys with real presses and releases, two
 *               at once on a diagonal (so none of the stick's repairs); the
 *               dial as one 10 ms press per detent, a different key for each
 *               direction; and one button
 *   ext_touch   the pointer as positions, about 200 a second, and the trigger
 *               as a contact: ABS_MT_TRACKING_ID 0, then -1 when it is let go
 *   ext_key     a Back key
 *
 * Here the joystick is the stick, the trigger is fire (and OK in menus), the
 * button and Back are Back, and the dial is two keys of its own. The pointer
 * is not used. A joystick click sends nothing of its own.
 *
 * Nobody reads while a level loads, and the pointer fills its device's queue
 * within a second. The kernel then drops events and says so (SYN_DROPPED);
 * what was held on that device counts as let go, because its release may be
 * among the dropped ones and the state cannot be asked for (no EVIOCG* under
 * enforcing). */
#define PAD_DIAL_A 8          /* after tg_ui's keys: one detent of the dial */
#define PAD_DIAL_B 9
#define PAD_FIRE   10         /* the trigger: fire in the game, OK in menus */
#define PAD_RECENTER 13       /* the wheel's click (11 and 12 are the radio's, below) */
#define PAD_SCAN_MS 3000
enum { PAD_KEYS, PAD_TOUCH, PAD_BACK, PAD_N };
static const char *const PAD_NAME[PAD_N] = { "wheel_keys", "ext_touch", "ext_key" };
static int g_pad_fd[PAD_N] = { -1, -1, -1 };
static int g_pad_off;         /* the device names cannot be read: no controller */
static int64_t g_pad_scan_at;
static int g_pad_lost;        /* a controller device went away: look for it again during play */
static int g_pad_dir[8];      /* joystick directions held, by TG_UI_* */
static int g_pad_fire;        /* trigger held */
static int g_ok_glass;        /* the goggles' stick click held */
static int g_pad_back[PAD_N]; /* this device's Back held */

static int g_pend_key[32], g_pend_val[32];
static int64_t g_pend_ms[32];
static int64_t g_ev_ms;        /* when the event raw_event() returned last happened */
static int g_pend_h, g_pend_t;

/* The time the kernel stamped the event, on the tgc_mono_ms() clock. Events that wait
 * through a level's melt wipe are read in one batch, so the read time says nothing. */
static int64_t ev_ms(const struct input_event *ev) {
    long age = ev_age_ms(ev);
    return tgc_mono_ms() - (age >= 1000000 ? 0 : age);
}

static void pend_at(int key, int value, int64_t ms) {
    int next = (g_pend_t + 1) % 32;
    if (next == g_pend_h) return;
    g_pend_key[g_pend_t] = key;
    g_pend_val[g_pend_t] = value;
    g_pend_ms[g_pend_t] = ms;
    g_pend_t = next;
}

static void pend(int key, int value) {
    pend_at(key, value, tgc_mono_ms());
}

static int pend_pop(int *key, int *value) {
    if (g_pend_h == g_pend_t) return 0;
    *key = g_pend_key[g_pend_h];
    *value = g_pend_val[g_pend_h];
    g_ev_ms = g_pend_ms[g_pend_h];
    g_pend_h = (g_pend_h + 1) % 32;
    return 1;
}

/* Look for the controller's devices that are not open yet. */
static void pad_scan(void) {
    int64_t now = tgc_mono_ms();
    int missing = 0;
    for (int j = 0; j < PAD_N; j++) missing += g_pad_fd[j] < 0;
    if (!missing) g_pad_lost = 0;
    if (g_pad_off || !missing || now < g_pad_scan_at) return;
    g_pad_scan_at = now + PAD_SCAN_MS;
    for (int i = 0; i < 16; i++) {
        char p[64], name[64];
        snprintf(p, sizeof p, "%s/event%d", TG_PATH_INPUT_DIR, i);
        int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) continue;
        memset(name, 0, sizeof name);
        if (ioctl(fd, EVIOCGNAME(sizeof name - 1), name) < 0) {
            tgc_log('W', "doom", "controller: name of %s not readable (%s); no controller", p, strerror(errno));
            g_pad_off = 1;
            close(fd);
            return;
        }
        for (int j = 0; j < PAD_N; j++) {
            if (g_pad_fd[j] >= 0 || strcmp(name, PAD_NAME[j])) continue;
            g_pad_fd[j] = fd;
            fd = -1;
            tgc_log('I', "doom", "controller: %s is %s", name, p);
            break;
        }
        if (fd >= 0) close(fd);
    }
}

/* Whatever this device held is let go: it went away, or the kernel dropped events. */
static void pad_let_go(int which) {
    if (which == PAD_KEYS) {
        for (int i = 0; i < 4; i++) {
            if (!g_pad_dir[STICK[i]]) continue;
            g_pad_dir[STICK[i]] = 0;
            pend(STICK[i], 0);
        }
    }
    if (which == PAD_TOUCH && g_pad_fire) {
        g_pad_fire = 0;
        pend(PAD_FIRE, 0);
    }
    if (g_pad_back[which]) {       /* forgotten, not released: a release would be a tap */
        g_pad_back[which] = 0;
        g_back_down = 0;
    }
}

static void pad_back(int which, const struct input_event *ev) {
    g_pad_back[which] = ev->value;
    pend_at(TG_UI_BACK, ev->value, ev_ms(ev));
}

static void pad_event(int which, const struct input_event *ev) {
    if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
        pad_let_go(which);
        return;
    }
    if (which == PAD_KEYS && radio_motion_live) return;   /* the same joystick, wheel and click, from the frames */
    if (which == PAD_TOUCH) {
        if (ev->type != EV_ABS || ev->code != ABS_MT_TRACKING_ID) return;
        int down = ev->value >= 0;
        if (down == g_pad_fire) return;
        g_pad_fire = down;
        pend(PAD_FIRE, down);
        return;
    }
    if (ev->type != EV_KEY || (ev->value != 0 && ev->value != 1)) return;
    if (which == PAD_BACK) {
        if (ev->code == KEY_BACK) pad_back(which, ev);
        return;
    }
    int dir = ev->code == TG_CTRL_KEY_UP_CODE ? TG_UI_UP :
              ev->code == TG_CTRL_KEY_DOWN_CODE ? TG_UI_DOWN :
              ev->code == TG_CTRL_KEY_LEFT_CODE ? TG_UI_LEFT :
              ev->code == TG_CTRL_KEY_RIGHT_CODE ? TG_UI_RIGHT : 0;
    if (dir) {
        g_pad_dir[dir] = ev->value;
        pend(dir, ev->value);
    } else if (ev->code == TG_CTRL_KEY_BUTTON_CODE) {
        if (ev->value == 1) pend(PAD_RECENTER, 1);   /* the wheel's click */
    } else if (ev->value == 1 && ev->code == TG_CTRL_KEY_DIAL_A_CODE) {
        pend(PAD_DIAL_A, 1);
    } else if (ev->value == 1 && ev->code == TG_CTRL_KEY_DIAL_B_CODE) {
        pend(PAD_DIAL_B, 1);
    }
}

/* Everything this device has queued. */
static void pad_read(int which) {
    struct input_event ev[64];
    for (;;) {
        ssize_t r = read(g_pad_fd[which], ev, sizeof ev);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) return;
        if (r <= 0) {              /* the controller went off: its device is gone */
            tgc_log('I', "doom", "controller: %s gone", PAD_NAME[which]);
            close(g_pad_fd[which]);
            g_pad_fd[which] = -1;
            g_pad_lost = 1;
            pad_let_go(which);
            return;
        }
        size_t n = (size_t)r / sizeof ev[0];
        for (size_t i = 0; i < n; i++) pad_event(which, &ev[i]);
        if (n < sizeof ev / sizeof ev[0]) return;
    }
}

/* ---- the controller's radio frames (rc_raw.c) -------------------------------------------
 * The Motion 3 is read from them whole: its trigger lever is the throttle channel (pulled it goes
 * up: fire), its Back button pushes it down, the joystick is two 8-bit axes with DJI's own
 * thresholds, and the wheel (counter-clockwise, clockwise, click) three bits of one pulse a frame
 * each, which rc_raw.c counts. Fire and Back used to arrive as ext_touch and ext_key, which
 * dji_arhome writes and which is stopped while Doom runs; the joystick and wheel as `wheel_keys`,
 * which still serves as the fallback for the joystick, wheel turns and click when no radio frames
 * come (ptrace refused, no agent), and is ignored while they do. The FPV Remote
 * Controller 3 (look RC3) is read the same way: right stick turns and walks, left stick strafes,
 * the dial changes weapon, C1 pauses, Shutter/Record fires and Pause/RTH uses. Frames come at
 * about 200 a second; with none for TG_CTRL_RAW_STALE_MS everything is let go. */
#define RADIO_USE  11
#define RADIO_MENU 12
static int radio_fire, radio_back;      /* held */
static int radio_dir[8];                /* RC3 right stick directions held, by TG_UI_* */
static int radio_x, radio_y, radio_side, radio_dial;
static int radio_armed;                 /* a Motion 3: its stick mode is the Motion 3's and its throttle has been seen at rest */
static int64_t radio_live_since;
static int64_t radio_tap_until;         /* a Shutter tap is held as fire until then */
#define FIRE_TAP_MS 100                 /* longer than a Doom tic (29 ms), so a short press is not missed */

/* -1, 0 or 1 for a channel centred at 1024; it lets go at a smaller deflection than it takes. */
static int radio_axis(int v, int held) {
    int d = v - 1024;
    if (d > (held > 0 ? TG_CTRL_RAW_RC3_DEFLECT_OFF : TG_CTRL_RAW_RC3_DEFLECT_ON)) return 1;
    if (d < -(held < 0 ? TG_CTRL_RAW_RC3_DEFLECT_OFF : TG_CTRL_RAW_RC3_DEFLECT_ON)) return -1;
    return 0;
}

/* Called from raw_event(), so a frame waits for the next poll: up to 80 ms in a menu, a game frame in play. */
static void radio_poll(void) {
    rc_raw_frame f;
    int live = rc_raw_get(&f) && tgc_mono_ms() - f.ms < TG_CTRL_RAW_STALE_MS;
    int rc3 = live && g_look == LOOK_RC3;
    int fire = 0, x = 0, y = 0, side = 0, dial = 0;
    uint32_t pressed = 0;
    int ccw, cw, click;
    rc_raw_take(&ccw, &cw, &click, &pressed);
    if (!live) {
        radio_armed = 0;
        radio_live_since = 0;
    } else if (!radio_live_since) {
        radio_live_since = tgc_mono_ms();
    }
    int64_t back_ms[16];
    int back_val[16];
    int nback = rc_raw_take_back(back_ms, back_val, 16);
    /* An RC3 rests its throttle at the bottom, which reads as Back held, and moves it through the
     * middle: only a controller in the Motion 3's stick mode whose throttle was seen at rest in
     * the middle is taken for a Motion 3. */
    if (live && !rc3 && !radio_armed) {
        int mode = (int)(f.buttons >> TG_CTRL_RAW_MODE_SHIFT) & 7;
        if (mode == TG_CTRL_RAW_MOTION_MODE && abs(f.throttle - TG_CTRL_RAW_MOTION_REST) <= TG_CTRL_RAW_MOTION_REST_TOL)
            radio_armed = 1;
        else if (tgc_mono_ms() - radio_live_since > 2000) {
            static int warned;
            if (!warned)
                tgc_log('W', LOG_TAG, "radio frames are no Motion 3's (stick mode %d, throttle %d): ignored; select RC3 for the FPV Remote Controller 3",
                        mode, f.throttle);
            warned = 1;
        }
    }
    int motion = live && !rc3 && radio_armed;
    if (motion && !radio_motion_live) pad_let_go(PAD_KEYS);   /* wheel_keys' releases are dropped from now on */
    radio_motion_live = motion;
    if (radio_motion_live) {
        fire = f.throttle > (radio_fire ? TG_CTRL_RAW_FIRE_OFF : TG_CTRL_RAW_FIRE_ON);
        /* DJI's thresholds, no hysteresis; y is up when positive */
        x = f.joy_x < TG_CTRL_RAW_JOY_LOW ? -1 : f.joy_x > TG_CTRL_RAW_JOY_HIGH ? 1 : 0;
        y = f.joy_y > TG_CTRL_RAW_JOY_HIGH ? 1 : f.joy_y < TG_CTRL_RAW_JOY_LOW ? -1 : 0;
        for (int i = 0; i < (cw < 4 ? cw : 4); i++) pend(PAD_DIAL_A, 1);      /* clockwise: previous weapon */
        for (int i = 0; i < (ccw < 4 ? ccw : 4); i++) pend(PAD_DIAL_B, 1);
        if (click) pend(PAD_RECENTER, 1);
    }
    if (rc3) {
        x = radio_axis(f.roll, radio_x);
        y = radio_axis(f.pitch, radio_y);
        side = radio_axis(f.yaw, radio_side);
        dial = radio_axis(f.wheel, radio_dial);
        fire = (int)(f.buttons >> TG_CTRL_RAW_RC3_SHUTTER_BIT) & 1;
        /* a tap can be over before this poll: its rise is kept as fire for a while */
        if (pressed & (1u << TG_CTRL_RAW_RC3_SHUTTER_BIT)) radio_tap_until = tgc_mono_ms() + FIRE_TAP_MS;
        fire |= tgc_mono_ms() < radio_tap_until;
    } else {
        radio_tap_until = 0;
        pressed = 0;
    }

    if (fire != radio_fire) {
        radio_fire = fire;
        g_pad_fire = fire;
        pend(PAD_FIRE, fire);
    }
    /* Back keeps the time the frame carrying its transition was read: a press that begins during a
     * level's wipe stays one, however late it is polled. */
    for (int i = 0; radio_motion_live && i < nback; i++) {
        radio_back = back_val[i];
        g_pad_back[PAD_BACK] = back_val[i];
        pend_at(TG_UI_BACK, back_val[i], back_ms[i]);
    }
    if (!radio_motion_live && radio_back) {
        radio_back = 0;
        g_pad_back[PAD_BACK] = 0;
        if (live) pend(TG_UI_BACK, 0);
        else g_back_down = 0;               /* forgotten, not released: a release would be a tap */
    }
    radio_x = x;
    radio_y = y;
    radio_side = side;
    for (int i = 0; i < 4; i++) {
        int d = STICK[i];
        int down = d == TG_UI_LEFT ? x < 0 : d == TG_UI_RIGHT ? x > 0 : d == TG_UI_UP ? y > 0 : y < 0;
        if (radio_dir[d] == down) continue;
        radio_dir[d] = down;
        pend(d, down);
    }
    if (dial && dial != radio_dial) pend(dial < 0 ? PAD_DIAL_A : PAD_DIAL_B, 1);
    radio_dial = dial;
    if (pressed & (1u << TG_CTRL_RAW_RC3_C1_BIT)) pend(RADIO_MENU, 1);
    if (pressed & (1u << TG_CTRL_RAW_RC3_PAUSE_BIT)) pend(RADIO_USE, 1);
}

/* One decoded button event. Stick, OK and Back pass the evdev value through:
 * 1 press, 0 release, 2 repeat. In the game a short Back opens doors and a held
 * Back opens the pause menu; that split is not done here. The controller's
 * events come the same way, as the keys it stands for or as PAD_DIAL_*. */
static int raw_event(int timeout_ms, int *tgkey, int *value) {
    static const char *devs[2] = { TG_KEY_BACK_DEV, TG_KEY_UP_DEV };
    int64_t end = tgc_mono_ms() + timeout_ms;
    if (!g_ui || g_ui->key_fd[0] < 0) return 0;
    for (;;) {
        radio_poll();
        if (pend_pop(tgkey, value)) return 1;
        /* Scanning /dev/input/event* every few seconds hitches the 60 Hz loop, so play only
         * rescans for a controller it has lost. */
        if (timeout_ms > 0 || g_pad_lost) pad_scan();
        int wait = 0;
        if (timeout_ms > 0) {
            int64_t left = end - tgc_mono_ms();
            if (left <= 0) return 0;
            wait = (int)left;
        }
        struct pollfd pf[2 + PAD_N] = {
            { g_ui->key_fd[0], POLLIN, 0 },
            { g_ui->key_fd[1], POLLIN, 0 },
        };
        int which[2 + PAD_N], nfd = 2;
        for (int j = 0; j < PAD_N; j++) {
            if (g_pad_fd[j] < 0) continue;
            pf[nfd] = (struct pollfd){ g_pad_fd[j], POLLIN, 0 };
            which[nfd++] = j;
        }
        int r = poll(pf, (nfds_t)nfd, wait);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            /* a release of ours is in the stick's queue before the write returns: none left to wait for */
            if (r == 0) memset(g_echo, 0, sizeof g_echo);
            if (timeout_ms <= 0 || tgc_mono_ms() >= end) return 0;
            continue;
        }
        for (int i = 2; i < nfd; i++)
            if (pf[i].revents & (POLLIN | POLLERR | POLLHUP)) pad_read(which[i]);
        for (int i = 0; i < 2; i++) {
            if (!(pf[i].revents & POLLIN)) continue;
            struct input_event ev;
            if (read(g_ui->key_fd[i], &ev, sizeof ev) != (ssize_t)sizeof ev) continue;
            if (ev.type != EV_KEY) continue;
            for (size_t k = 0; k < sizeof KEYMAP / sizeof KEYMAP[0]; k++) {
                if (strcmp(KEYMAP[k].dev, devs[i]) || KEYMAP[k].code != ev.code) continue;
                if (stick_dir(KEYMAP[k].key) && stick_event(KEYMAP[k].key, &ev)) break;
                *tgkey = KEYMAP[k].key;
                *value = ev.value;
                g_ev_ms = ev_ms(&ev);
                return 1;
            }
        }
    }
}

static int doom_for(int key) {
    switch (key) {
    case TG_UI_UP: return DOOM_UP;
    case TG_UI_DOWN: return DOOM_DOWN;
    case TG_UI_LEFT: return look_strafe() ? DOOM_STRAFE_L : DOOM_LEFT;
    case TG_UI_RIGHT: return look_strafe() ? DOOM_STRAFE_R : DOOM_RIGHT;
    case TG_UI_OK: return DOOM_FIRE;
    default: return 0;
    }
}

static void set_held(int slot, unsigned char doom, int down) {
    if (slot < 0 || slot >= HELD_COUNT) return;
    if (down) {
        if (g_held[slot] && g_held_key[slot] == doom) return;
        if (g_held[slot]) enqueue(0, g_held_key[slot]);
        g_held[slot] = 1;
        g_held_key[slot] = doom;
        enqueue(1, doom);
    } else if (g_held[slot]) {
        g_held[slot] = 0;
        enqueue(0, g_held_key[slot]);
    }
}

/* Doom samples use once per 35 Hz tic, and the keys are read at 60 Hz. The
 * release waits USE_HOLD_MS after Doom has taken the press (g_use_until stays 0
 * until DG_GetKey() hands it over), so one tic always sees BT_USE. */
static void use_tap(void) {
    if (!g_use_down) {
        g_use_down = 1;
        g_use_until = 0;
        enqueue(1, DOOM_USE);
    } else if (g_use_until) {
        g_use_until = tgc_mono_ms() + USE_HOLD_MS;
    }
}

/* Doom changes weapon on the press alone, so the release can follow at once. */
static void weapon_tap(unsigned char doom) {
    enqueue(1, doom);
    enqueue(0, doom);
}

/* Doom's movement keys follow where the stick is (see "the stick" above), and
 * the controller's joystick, which says by itself what it holds. */
static void stick_apply(void) {
    if (g_linger && tgc_mono_ms() >= g_linger_until) g_linger = 0;
    for (int i = 0; i < 4; i++) {
        int d = STICK[i];
        if (d == g_cur || d == g_combo || d == g_linger || g_pad_dir[d] || radio_dir[d]) set_held(d, (unsigned char)doom_for(d), 1);
        else set_held(d, 0, 0);
    }
}

static void poll_game_keys(void) {
    if (g_pause) return;                   /* the menu wants what is queued */
    int key, value;
    while (raw_event(0, &key, &value)) {
        if (key == RADIO_MENU) {
            g_back_down = g_back_in_menu = 0;
            g_pause = 1;
            release_held();
            return;
        }
        if (key == RADIO_USE) {
            use_tap();
            continue;
        }
        if (key == PAD_RECENTER) {
            view_recenter();
            continue;
        }
        if (key == TG_UI_BACK) {           /* a tap uses, a hold pauses */
            if (value == 1) {
                g_back_down = 1;
                g_back_at = tgc_mono_ms();
                if (g_ev_ms < g_jump_gate_ms) {
                    /* happened during a level load or its wipe */
                } else if (g_back_last_at > 0 && llabs(g_ev_ms - g_back_last_at) <= BACK_DBL_MS) {
                    dg_jump_req = 1;
                    g_back_last_at = 0;
                } else {
                    g_back_last_at = g_ev_ms;
                }
            } else if (value == 0 && g_back_down) {
                g_back_down = 0;
                use_tap();
            }
            continue;
        }
        if (stick_dir(key)) continue;      /* raw_event keeps the stick's and the joystick's state */
        if (key == PAD_DIAL_A || key == PAD_DIAL_B) {
            weapon_tap(key == PAD_DIAL_A ? DOOM_PREV_WEAPON : DOOM_NEXT_WEAPON);
            continue;
        }
        if (key == TG_UI_OK) {             /* stick click; the trigger updates g_pad_fire itself */
            g_ok_glass = value == 1 || value == 2;
            continue;
        }
        if (key == PAD_FIRE) continue;     /* g_pad_fire already set */
        int doom = doom_for(key);
        if (!doom) continue;
        set_held(key, doom, value == 1 || value == 2);
    }
    stick_apply();
    set_held(RADIO_LEFT_SLOT, DOOM_STRAFE_L, radio_side < 0);
    set_held(RADIO_RIGHT_SLOT, DOOM_STRAFE_R, radio_side > 0);
    set_held(TG_UI_OK, DOOM_FIRE, g_ok_glass || g_pad_fire);
    if (g_use_down && g_use_until && tgc_mono_ms() >= g_use_until) {
        g_use_down = 0;
        enqueue(0, DOOM_USE);
    }
    if (g_back_down && tgc_mono_ms() - g_back_at >= MENU_HOLD_MS) {
        g_back_down = 0;
        g_back_in_menu = 1;
        g_pause = 1;
        release_held();
    }
}

/* 1 if the frame reached the display. */
static int draw_menu(const char *title, const char *subtitle, const tg_ui_item *items, int n, int sel) {
    const tg_ui_tab tab = { .label = "Doom", .icon = TG_ICON_APPS };
    const tg_ui_screen screen = { .tabs = &tab, .ntabs = 1, .tab = 0, .focus = 1,
                                  .head = { .title = title, .status = subtitle },
                                  .items = items, .n = n, .sel = sel,
                                  .hint = n > 3 ? "LEFT/RIGHT  change" : NULL };
    tg_ui_pane(g_ui, &screen);
    int ok = present_mono();
    answer_snap();
    return ok;
}

/* 1 = start or resume, 0 = leave the app. `pause_menu` is the in-game one. */
static int run_menu(int pause_menu, int have_iwad) {
    static char ep_txt[4], skill_txt[24];
    int sel = 0;
    int dirty = 1;
    const int n = pause_menu ? 3 : 4;
    if (!pause_menu && tgc_mono_ms() - g_ui->opened_ms < 400) {
        draw_menu("Doom", "One moment", NULL, 0, 0);
        while (tgc_mono_ms() - g_ui->opened_ms < 400 && !g_quit) usleep(20000);
        int k, v;
        while (raw_event(0, &k, &v)) {}
    }
    for (;;) {
        if (g_quit) return 0;
        snprintf(ep_txt, sizeof ep_txt, "%d", g_episode);
        snprintf(skill_txt, sizeof skill_txt, "%s", SKILL[g_skill - 1]);
        tg_ui_item items[4];
        memset(items, 0, sizeof items);
        if (pause_menu) {
            items[0] = (tg_ui_item){ "Continue", NULL, NULL, TG_ITEM_ACTION };
            items[1] = (tg_ui_item){ "Recenter", "Zero the view here", NULL, TG_ITEM_ACTION };
            items[2] = (tg_ui_item){ "Quit", NULL, NULL, TG_ITEM_ACTION };
        } else {
            items[0] = (tg_ui_item){ "Play", have_iwad ? NULL : "No IWAD", NULL, TG_ITEM_ACTION };
            items[1] = (tg_ui_item){ "Episode", NULL, ep_txt, TG_ITEM_CHOICE };
            items[2] = (tg_ui_item){ "Skill", NULL, skill_txt, TG_ITEM_CHOICE };
            items[3] = (tg_ui_item){ "Quit", NULL, NULL, TG_ITEM_ACTION };
        }
        const char *sub = pause_menu ? "Paused"
            : "OK / trigger: fire. Back tap: doors. Back hold: menu.";
        if (dirty || !g_st.timing_on) {
            if (draw_menu("Doom", sub, items, n, sel)) dirty = 0;
        } else {
            answer_snap();
        }

        int key, value;
        if (!raw_event(80, &key, &value)) {
            if (cfg_poll()) dirty = 1;
            continue;
        }
        dirty = 1;
        if (key == RADIO_MENU) {
            if (pause_menu) return 1;
            continue;
        }
        if (key == RADIO_USE) continue;
        if (key == PAD_RECENTER) {
            if (pause_menu) view_recenter();
            continue;
        }
        if (key == PAD_DIAL_A) key = TG_UI_UP;           /* the dial scrolls the list */
        else if (key == PAD_DIAL_B) key = TG_UI_DOWN;
        else if (key == PAD_FIRE) key = TG_UI_OK;        /* the trigger confirms */
        if (key == TG_UI_BACK) {
            if (value == 1) g_back_in_menu = 0;
            else if (value == 0 && g_back_in_menu) g_back_in_menu = 0;   /* letting go of the hold that opened this */
            else if (value == 0) return pause_menu ? 1 : 0;
            continue;
        }
        if (key == TG_UI_EXIT) return 0;
        if (value != 1 && value != 2) continue;
        if (value == 2 && (key == TG_UI_OK || key == TG_UI_BACK)) continue;
        if (key == TG_UI_UP) { sel = (sel + n - 1) % n; continue; }
        if (key == TG_UI_DOWN) { sel = (sel + 1) % n; continue; }

        int dir = key == TG_UI_RIGHT ? 1 : key == TG_UI_LEFT ? -1 : 0;
        int ok = key == TG_UI_OK && value == 1;
        if (pause_menu) {
            if (sel == 0 && ok) return 1;
            if (sel == 1 && ok) { view_recenter(); continue; }
            if (sel == 2 && ok) return 0;
        } else {
            if (sel == 0 && ok) {
                if (!have_iwad) {
                    tg_ui_message(g_ui, "No IWAD", "The shareware WAD is missing. Or upload an IWAD in the app.");
                    int shown = present_mono();
                    answer_snap();
                    for (;;) {
                        int k, v;
                        if (g_quit) return 0;
                        if (raw_event(200, &k, &v)) break;
                        if (!shown) shown = present_mono();
                        answer_snap();
                    }
                    continue;
                }
                return 1;
            }
            if (sel == 1 && dir) {
                g_episode += dir;
                if (g_episode < 1) g_episode = 4;
                if (g_episode > 4) g_episode = 1;
            }
            if (sel == 2 && dir) {
                g_skill += dir;
                if (g_skill < 1) g_skill = 5;
                if (g_skill > 5) g_skill = 1;
            }
            if (sel == 3 && ok) return 0;
        }
    }
}

static void blit_frame(void) {
    uint32_t *px = tg_ui_pixels(g_ui);
    memset(px, 0, (size_t)TG_UI_W * TG_UI_H * 4);
    if (!DG_ScreenBuffer) return;
    for (int y = 0; y < DOOMGENERIC_RESY; y++) {
        uint32_t *row = px + (size_t)(VIEW_Y_2D + y * SCALE_2D) * TG_UI_W + VIEW_X_2D;
        const pixel_t *src = DG_ScreenBuffer + (size_t)y * DOOMGENERIC_RESX;
        for (int x = 0; x < DOOMGENERIC_RESX; x++) {
            uint32_t p = src[x] | 0xFF000000u;
            uint32_t *d = row + x * SCALE_2D;
            for (int k = 0; k < SCALE_2D; k++) d[k] = p;
        }
        for (int k = 1; k < SCALE_2D; k++)
            memcpy(row + (size_t)k * TG_UI_W, row, (size_t)VIEW_W_2D * 4);
    }
}

static void blit_idx_nv12_720(int v, int slot, const uint8_t *idx, int eye_sign) {
    uint8_t *va = g_st.va[v][slot];
    int ox = VIEW_X_3D - eye_sign * STEREO_HIT_PX;
    if (g_st.dirty_margins[v][slot] || g_st.last_ox[v][slot] != ox) {
        memset(va, 16, STEREO_LUMA);
        memset(va + STEREO_LUMA, 128, STEREO_LUMA / 2);
        g_st.dirty_margins[v][slot] = 0;
        g_st.last_ox[v][slot] = ox;
    }
    uint8_t *uv_base = va + STEREO_LUMA;
    int sbar_shift = dg_sbar_visible ? (-eye_sign * (3 + dg_stereo_ipd / 2)) : 0;

    for (int sy = 0; sy < DOOMGENERIC_RESY; sy += 2) {
        const uint8_t *s0 = idx + (size_t)sy * DOOMGENERIC_RESX;
        const uint8_t *s1 = s0 + DOOMGENERIC_RESX;
        int dy = VIEW_Y_3D + sy * SCALE_3D;
        int shift = (sy >= DOOM_SBAR_Y) ? sbar_shift : 0;

        uint8_t *y0 = va + (size_t)dy * STEREO_STRIDE + ox;
        uint8_t *y3 = y0 + (size_t)3 * STEREO_STRIDE;
        uint8_t *c0 = uv_base + (size_t)(dy / 2) * STEREO_STRIDE + ox;
        uint8_t *c1 = c0 + STEREO_STRIDE;
        uint8_t *c2 = c1 + STEREO_STRIDE;

        for (int sx = 0; sx < DOOMGENERIC_RESX; sx += 2) {
            int ix0 = sx - shift;
            int ix1 = ix0 + 1;
            int in0 = (unsigned)ix0 < DOOMGENERIC_RESX;
            int in1 = (unsigned)ix1 < DOOMGENERIC_RESX;

            uint8_t l00 = in0 ? dg_pal_y[s0[ix0]] : 16;
            uint8_t l01 = in1 ? dg_pal_y[s0[ix1]] : 16;
            uint8_t l10 = in0 ? dg_pal_y[s1[ix0]] : 16;
            uint8_t l11 = in1 ? dg_pal_y[s1[ix1]] : 16;

            int dx = sx * SCALE_3D;
            y0[dx] = l00; y0[dx + 1] = l00; y0[dx + 2] = l00;
            y0[dx + 3] = l01; y0[dx + 4] = l01; y0[dx + 5] = l01;
            y3[dx] = l10; y3[dx + 1] = l10; y3[dx + 2] = l10;
            y3[dx + 3] = l11; y3[dx + 4] = l11; y3[dx + 5] = l11;

            int u00 = in0 ? dg_pal_u[s0[ix0]] : 128, v00 = in0 ? dg_pal_v[s0[ix0]] : 128;
            int u01 = in1 ? dg_pal_u[s0[ix1]] : 128, v01 = in1 ? dg_pal_v[s0[ix1]] : 128;
            int u10 = in0 ? dg_pal_u[s1[ix0]] : 128, v10 = in0 ? dg_pal_v[s1[ix0]] : 128;
            int u11 = in1 ? dg_pal_u[s1[ix1]] : 128, v11 = in1 ? dg_pal_v[s1[ix1]] : 128;

            c0[dx]     = (uint8_t)u00;
            c0[dx + 1] = (uint8_t)v00;
            c0[dx + 2] = (uint8_t)((u00 + u01) >> 1);
            c0[dx + 3] = (uint8_t)((v00 + v01) >> 1);
            c0[dx + 4] = (uint8_t)u01;
            c0[dx + 5] = (uint8_t)v01;

            c1[dx]     = (uint8_t)((u00 + u10) >> 1);
            c1[dx + 1] = (uint8_t)((v00 + v10) >> 1);
            c1[dx + 2] = (uint8_t)((u00 + u01 + u10 + u11) >> 2);
            c1[dx + 3] = (uint8_t)((v00 + v01 + v10 + v11) >> 2);
            c1[dx + 4] = (uint8_t)((u01 + u11) >> 1);
            c1[dx + 5] = (uint8_t)((v01 + v11) >> 1);

            c2[dx]     = (uint8_t)u10;
            c2[dx + 1] = (uint8_t)v10;
            c2[dx + 2] = (uint8_t)((u10 + u11) >> 1);
            c2[dx + 3] = (uint8_t)((v10 + v11) >> 1);
            c2[dx + 4] = (uint8_t)u11;
            c2[dx + 5] = (uint8_t)v11;
        }
        memcpy(y0 + STEREO_STRIDE, y0, VIEW_W_3D);
        memcpy(y0 + 2 * STEREO_STRIDE, y0, VIEW_W_3D);
        memcpy(y3 + STEREO_STRIDE, y3, VIEW_W_3D);
        memcpy(y3 + 2 * STEREO_STRIDE, y3, VIEW_W_3D);
    }
}

void DG_Init(void) {}

void DG_JumpGate(void) {
    g_jump_gate_ms = tgc_mono_ms();
    g_back_last_at = 0;
}

void DG_PollHeadLook(void) {
    if (look_hub()) hub_poll();
    if (g_pad_fd[PAD_TOUCH] >= 0) pad_read(PAD_TOUCH);
    look_compose();
    poll_game_keys();
}

void DG_DrawFrame(void) {
    if (!g_ui) return;
    blit_frame();
    tg_ui_present(g_ui);
    answer_snap();
}

int DG_DrawMonoIndexed(const unsigned char *idx) {
    if (!g_ui || !g_st.timing_on || !g_st.ready) return 0;
    int ok = 0;
    int s0 = acquire_vop_slot(0);
    int s1 = acquire_vop_slot(1);
    if (s0 >= 0 && s1 >= 0) {
        blit_idx_nv12_720(0, s0, idx, 0);
        blit_idx_nv12_720(1, s1, idx, 0);
        ok = submit_eye_pair(s0, s1) == 0;
    } else {
        if (s0 >= 0) release_vop_slot(0, s0);
        if (s1 >= 0) release_vop_slot(1, s1);
    }
    if (stereo_note(ok)) return 0;
    answer_snap_indexed(idx);
    return 1;
}

int DG_DrawStereoIndexed(const unsigned char *left, const unsigned char *right) {
    if (!g_ui || !g_st.timing_on || !g_st.ready) return 0;
    const unsigned char *vop0_src = dg_stereo_swap_eyes ? right : left;
    const unsigned char *vop1_src = dg_stereo_swap_eyes ? left : right;
    int vop0_sign = dg_stereo_swap_eyes ? 1 : -1;
    int vop1_sign = dg_stereo_swap_eyes ? -1 : 1;

    int ok = 0;
    int s0 = acquire_vop_slot(0);
    int s1 = acquire_vop_slot(1);
    if (s0 >= 0 && s1 >= 0) {
        blit_idx_nv12_720(0, s0, vop0_src, vop0_sign);
        blit_idx_nv12_720(1, s1, vop1_src, vop1_sign);
        ok = submit_eye_pair(s0, s1) == 0;
    } else {
        if (s0 >= 0) release_vop_slot(0, s0);
        if (s1 >= 0) release_vop_slot(1, s1);
    }
    if (stereo_note(ok)) return 0;
    /* Capture the left eye for stereo screencaps. */
    answer_snap_indexed(left);
    return 1;
}


void DG_SleepMs(uint32_t ms) { usleep(ms * 1000); }

static int64_t mono_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

uint32_t DG_GetTicksMs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000u + t.tv_nsec / 1000000u);
}

int DG_GetKey(int *pressed, unsigned char *key) {
    static int batch;
    if (!batch) {
        batch = 1;
        DG_PollHeadLook();
    }
    if (g_qh == g_qt) {
        batch = 0;
        return 0;
    }
    *pressed = g_q_down[g_qh];
    *key = g_q_key[g_qh];
    if (*pressed && *key == DOOM_USE) g_use_until = tgc_mono_ms() + USE_HOLD_MS;
    g_qh = (g_qh + 1) % 64;
    return 1;
}

void DG_SetWindowTitle(const char *title) { (void)title; }

int main(void) {
    char iwad[512];
    int have;
    signal(SIGINT, on_term_signal);    /* a stop ends the game normally, and so restarts dji_arhome */
    signal(SIGTERM, on_term_signal);
    stereo_reset_stale_3d();
    arhome_stop();
    g_ui = tg_ui_open("doom");
    if (!g_ui) {
        tgc_log('E', "doom", "no screen");
        return 1;
    }
    signal(SIGINT, on_term_signal);    /* tg_ui_open() has set its own */
    signal(SIGTERM, on_term_signal);
#ifdef TG_MOTION_WHEEL_DEV       /* tg_ui reads the Motion 3 itself since SDK 1.9.0; Doom does that here */
    tg_ui_motion(g_ui, 0);
#endif
    load_cfg();
    if (dg_stereo_enabled && stereo_enable(1) != 0) dg_stereo_enabled = 0;
    stick_open();
    rc_raw_want(1);
    have = find_iwad(iwad, sizeof iwad);
    tgc_log('I', "doom", "iwad %s (%s)", iwad, have ? "ok" : "missing");
    set_look(g_look);
    if (!run_menu(0, have)) {
        hub_close();
        stereo_close();
        ui_close_safe();
        return 0;
    }
    set_look(g_look);
    if (look_hub() && g_hub < 0) hub_open();
    {
        const char *data = getenv("TG_DATA_DIR");
        if (!data || !*data) data = "/data/vendor/tinkerglass/data/" MOD_ID;
        tgc_mkdirs(data, 0771);
        if (chdir(data) != 0) tgc_log('W', "doom", "chdir %s: %s", data, strerror(errno));
    }
    /* myargv keeps this array for the whole run, so it stays for the process. */
    {
        static char skill[8], episode[8];
        static char *argv[12];
        const char *pack = wad_pack(iwad);
        int argc = 9;
        snprintf(skill, sizeof skill, "%d", g_skill);
        snprintf(episode, sizeof episode, "%d", g_episode);
        argv[0] = MOD_ID;
        argv[1] = "-iwad";
        argv[2] = iwad;
        argv[3] = "-skill";
        argv[4] = skill;
        argv[5] = "-warp";
        argv[6] = episode;
        argv[7] = "1";
        argv[8] = "-nosound";
        if (pack) {
            argv[9] = "-pack";
            argv[10] = (char *)pack;
            argv[11] = NULL;
            argc = 11;
        } else {
            argv[9] = NULL;
        }
        tgc_log('I', "doom", "start skill %s episode %s look %s stereo %s ipd %d swap %d pack %s",
                skill, episode, LOOK_NAME[g_look], dg_stereo_enabled ? "on" : "off",
                dg_stereo_ipd, dg_stereo_swap_eyes, pack ? pack : "auto");
        doomgeneric_Create(argc, argv);
        /* the dial has no Doom defaults; bind after Create (M_LoadDefaults runs there) */
        key_prevweapon = DOOM_PREV_WEAPON;
        key_nextweapon = DOOM_NEXT_WEAPON;
    }
    int64_t next_frame = mono_us();
    while (!g_quit) {
        if (g_pause) {
            g_pause = 0;
            if (!run_menu(1, 1)) g_quit = 1;
            next_frame = mono_us();
        }
        if (!g_quit) {
            cfg_poll();
            DG_PollHeadLook();
            doomgeneric_Tick();
            next_frame += TARGET_FRAME_US;
            int64_t now = mono_us();
            if (next_frame > now) usleep((useconds_t)(next_frame - now));
            else if (now - next_frame > TARGET_FRAME_US * 4) next_frame = now;
        }
    }
    hub_close();
    stereo_close();
    ui_close_safe();
    return 0;
}
