/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RC_RAW_H
#define RC_RAW_H

#include <stdint.h>

/* The newest radio frame of the controller (RC Motion 3 or FPV Remote Controller 3). */
typedef struct {
    int roll, pitch, throttle, yaw, wheel;   /* the five 11-bit channels */
    uint32_t buttons;                        /* frame bytes 16..19 */
    float yaw_deg;                           /* yaw since the first frame, continuous past ±180 */
    int64_t ms;                              /* tgc_mono_ms() when it was read */
    int joy_x, joy_y;                        /* the Motion 3's joystick, 8 bits each, centre 128 */
    int wheel_click;                         /* the Motion 3's wheel pressed */
} rc_raw_frame;

/* Start reading (1). Stopping: rc_raw_stop. */
void rc_raw_want(int on);
/* Stop reading and detach from the radio process (waits up to 1 s). */
void rc_raw_stop(void);
/* What happened since the last call: the Motion 3's wheel pulses (counter-clockwise, clockwise,
 * click presses) and the button word bits that went from 0 to 1. A pulse or tap can be one 5 ms
 * frame long, so they are counted as they come. */
void rc_raw_take(int *ccw, int *cw, int *click, uint32_t *rise);
/* The Motion 3's Back transitions (throttle thresholds with hysteresis) since the last call, oldest
 * first, with the time each frame carrying one was read: a button held across polls must keep the
 * time it went down. Up to `max` are returned; value is 1 down, 0 up. */
int rc_raw_take_back(int64_t *ms, int *value, int max);
/* The newest frame; 0 while there has been none. */
int rc_raw_get(rc_raw_frame *out);
/* The yaw (as yaw_deg) of the newest frame at least `ms` old; 0 if there is none that old. */
int rc_raw_yaw_ago(int ms, float *deg);

#endif
