/*
 * High-level DJI FPV RC3 Doom input adapter.
 * Translates raw rc3_input.h snapshots into Doom movement, action, weapon,
 * and yaw-look commands while holding the last received RC3 state between updates.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "rc3_doom.h"
#include "rc3_input.h"

#include <string.h>
#include <time.h>

enum {
    RC3_K_UP = 0,
    RC3_K_DOWN,
    RC3_K_STRAFE_L,
    RC3_K_STRAFE_R,
    RC3_K_FIRE,
    RC3_K_USE,
    RC3_K_COUNT
};

static rc3_handle_t   *g_rc3_handle = NULL;
static int             g_rc3_held[RC3_K_COUNT];
static unsigned char   g_rc3_held_code[RC3_K_COUNT];
static int             g_rc3_wheel_dir = 0;
static int64_t         g_rc3_wheel_at = 0;
static int             g_rc3_lsh_prev = 0;
static int64_t         g_rc3_lsh_last_at = 0;
static float           g_rc3_yaw_accum = 0.0f;
static int64_t         g_rc3_last_step_ms = 0;

int64_t rc3_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void rc3_set_key(int slot, unsigned char code, int want_down, rc3_key_cb_t emit_key) {
    if (g_rc3_held[slot] == want_down) return;
    g_rc3_held[slot] = want_down;
    g_rc3_held_code[slot] = code;
    if (emit_key) emit_key(want_down, code);
}

int rc3_open(void) {
    if (g_rc3_handle) return 0;

    memset(g_rc3_held, 0, sizeof g_rc3_held);
    memset(g_rc3_held_code, 0, sizeof g_rc3_held_code);
    g_rc3_wheel_dir = 0;
    g_rc3_wheel_at = 0;
    g_rc3_lsh_prev = 0;
    g_rc3_lsh_last_at = 0;
    g_rc3_yaw_accum = 0.0f;
    g_rc3_last_step_ms = 0;

    g_rc3_handle = rc3_start(NULL);
    return g_rc3_handle ? 0 : -1;
}

void rc3_close(void) {
    if (g_rc3_handle) {
        rc3_stop(g_rc3_handle);
        g_rc3_handle = NULL;
    }
    memset(g_rc3_held, 0, sizeof g_rc3_held);
    g_rc3_wheel_dir = 0;
    g_rc3_lsh_prev = 0;
}

void rc3_release_all(rc3_key_cb_t emit_key) {
    for (int i = 0; i < RC3_K_COUNT; i++) {
        if (g_rc3_held[i]) {
            g_rc3_held[i] = 0;
            if (emit_key) emit_key(0, g_rc3_held_code[i]);
        }
    }
    g_rc3_wheel_dir = 0;
    g_rc3_lsh_prev = 0;
}

void rc3_reset_yaw(void) {
    g_rc3_yaw_accum = 0.0f;
    g_rc3_last_step_ms = 0;
}

void rc3_step(
    int64_t now_ms,
    int yaw_mode,
    float sens_scale,
    const rc3_keymap_t *km,
    rc3_key_cb_t emit_key,
    float *yaw_delta_out,
    int *jump_req
) {
    if (!g_rc3_handle || !km) {
        rc3_release_all(emit_key);
        g_rc3_last_step_ms = now_ms;
        return;
    }

    rc3_state_t st;
    memset(&st, 0, sizeof st);
    /* rc3_poll() always copies h->latest into st; its bool return is edge-triggered.
     * Gate on st.connected to hold the last received RC3 state between updates. */
    (void)rc3_poll(g_rc3_handle, &st);
    if (!st.connected) {
        rc3_release_all(emit_key);
        g_rc3_last_step_ms = now_ms;
        return;
    }

    int roll_d  = (int)st.roll - RC3_CENTER;
    int pitch_d = (int)st.pitch - RC3_CENTER;
    int yaw_d   = (int)st.yaw - RC3_CENTER;
    int wheel_d = (int)st.wheel - RC3_CENTER;

    /* Decode switch bits from raw frame[19] (sw1) */
    int rsh = (st.sw1 & 0x01u) != 0;
    int lsh = (st.sw1 & 0x10u) != 0;

    /* Movement: Roll = strafe left/right, Pitch = forward/back, Throttle = ignored */
    rc3_set_key(RC3_K_STRAFE_L, km->strafe_l, roll_d < -RC3_DEADZONE, emit_key);
    rc3_set_key(RC3_K_STRAFE_R, km->strafe_r, roll_d >  RC3_DEADZONE, emit_key);
    rc3_set_key(RC3_K_UP,       km->up,       pitch_d >  RC3_DEADZONE, emit_key);
    rc3_set_key(RC3_K_DOWN,     km->down,     pitch_d < -RC3_DEADZONE, emit_key);

    /* Right shoulder = Fire */
    rc3_set_key(RC3_K_FIRE, km->fire, rsh, emit_key);

    /* Left shoulder = Use (tap/hold), double-tap = Jump */
    rc3_set_key(RC3_K_USE, km->use, lsh, emit_key);
    if (lsh && !g_rc3_lsh_prev) {
        if (jump_req && g_rc3_lsh_last_at > 0 && (now_ms - g_rc3_lsh_last_at) <= RC3_LSHOULDER_DBL_MS) {
            *jump_req = 1;
            g_rc3_lsh_last_at = 0;
        } else {
            g_rc3_lsh_last_at = now_ms;
        }
    }
    g_rc3_lsh_prev = lsh;

    /* Wheel = Prev / Next weapon with hysteresis + repeat cooldown */
    int wdir = 0;
    if (wheel_d > RC3_WHEEL_THRESH) wdir = 1;
    else if (wheel_d < -RC3_WHEEL_THRESH) wdir = -1;
    else if (wheel_d > -RC3_WHEEL_REARM && wheel_d < RC3_WHEEL_REARM) g_rc3_wheel_dir = 0;

    if (wdir != 0 && (wdir != g_rc3_wheel_dir || (now_ms - g_rc3_wheel_at) >= RC3_WHEEL_REPEAT_MS)) {
        unsigned char wkey = (wdir > 0) ? km->next_weapon : km->prev_weapon;
        if (emit_key) {
            emit_key(1, wkey);
            emit_key(0, wkey);
        }
        g_rc3_wheel_dir = wdir;
        g_rc3_wheel_at = now_ms;
    }

    /* Yaw look mode: integrate proportional turn rate into dg_yaw_delta */
    if (yaw_mode && yaw_delta_out) {
        float dt = 0.0f;
        if (g_rc3_last_step_ms > 0 && now_ms > g_rc3_last_step_ms) {
            dt = (float)(now_ms - g_rc3_last_step_ms) / 1000.0f;
            if (dt > 0.1f) dt = 0.1f;
        }
        int eff = 0;
        if (yaw_d > RC3_YAW_DEADZONE) eff = yaw_d - RC3_YAW_DEADZONE;
        else if (yaw_d < -RC3_YAW_DEADZONE) eff = yaw_d + RC3_YAW_DEADZONE;

        float norm = (float)eff / (float)(RC3_STICK_SPAN - RC3_YAW_DEADZONE);
        if (norm > 1.0f) norm = 1.0f;
        if (norm < -1.0f) norm = -1.0f;

        g_rc3_yaw_accum += norm * RC3_YAW_RATE_DPS * sens_scale * dt;
        *yaw_delta_out = g_rc3_yaw_accum;
    }

    g_rc3_last_step_ms = now_ms;
}
