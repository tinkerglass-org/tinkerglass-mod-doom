/*
 * High-level DJI FPV RC3 Doom input adapter.
 * Wraps the low-level rc3_input.h backend and exposes the Doom key/yaw
 * mapping contract expected by doomgeneric_tg.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef RC3_DOOM_H
#define RC3_DOOM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RC3_CENTER           1024
#define RC3_STICK_SPAN       660
#define RC3_DEADZONE         120
#define RC3_YAW_DEADZONE     80
#define RC3_WHEEL_THRESH     180
#define RC3_WHEEL_REARM      80
#define RC3_WHEEL_REPEAT_MS  280
#define RC3_LSHOULDER_DBL_MS 350
#define RC3_TIMEOUT_MS       250
#define RC3_YAW_RATE_DPS     140.0f

typedef void (*rc3_key_cb_t)(int down, unsigned char key);

typedef struct {
    unsigned char up;
    unsigned char down;
    unsigned char strafe_l;
    unsigned char strafe_r;
    unsigned char fire;
    unsigned char use;
    unsigned char prev_weapon;
    unsigned char next_weapon;
} rc3_keymap_t;

/* Monotonic timestamp in milliseconds for rc3_step(). */
int64_t rc3_now_ms(void);

/* Start the RC3 backend reader. Returns 0 on success, -1 on failure. */
int rc3_open(void);

/* Stop the RC3 backend reader and clear internal state. */
void rc3_close(void);

/* Release any Doom keys currently held by RC3 (call on pause or exit). */
void rc3_release_all(rc3_key_cb_t emit_key);

/* Reset integrated yaw angle (call on recenter or mode switch). */
void rc3_reset_yaw(void);

/*
 * Poll RC3 and emit Doom movement/action keys + optional yaw-look integration.
 * - yaw_mode: 1 when LOOK_RC3 is active (integrates yaw into *yaw_delta_out).
 * - sens_scale: sensitivity multiplier (e.g. g_sens / 5.0f).
 * - jump_req: set to 1 on double-tap of left shoulder.
 */
void rc3_step(
    int64_t now_ms,
    int yaw_mode,
    float sens_scale,
    const rc3_keymap_t *km,
    rc3_key_cb_t emit_key,
    float *yaw_delta_out,
    int *jump_req
);

#ifdef __cplusplus
}
#endif

#endif /* RC3_DOOM_H */
