#ifndef RC3_INPUT_H
#define RC3_INPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RC3_STICK_MIN    364
#define RC3_STICK_CENTER 1024
#define RC3_STICK_MAX    1684

typedef struct {
    uint64_t t_ns;        /* CLOCK_MONOTONIC timestamp of frame */
    uint64_t frame_count; /* Monotonic decoded frame counter */
    uint64_t bad_frames;  /* Rejected / bad-checksum frames */
    uint64_t last_stop_ns;/* Last ptrace stop duration (ns) */
    uint64_t max_stop_ns; /* Worst-case ptrace stop duration (ns) */
    uint32_t attached_tids;
    uint16_t roll;        /* 11-bit raw (364..1684, center 1024) */
    uint16_t pitch;       /* 11-bit raw (364..1684, center 1024) */
    uint16_t throttle;    /* 11-bit raw (364..1684, rest ~364) */
    uint16_t yaw;         /* 11-bit raw (364..1684, center 1024) */
    uint16_t wheel;       /* 11-bit raw (364..1684, center 1024) */
    uint8_t  sw1;         /* Raw frame[19] switch byte */
    uint8_t  sw2;         /* Raw frame[18] switch byte */
    bool     connected;   /* True once at least one valid frame received */
} rc3_state_t;

typedef struct {
    const char *proc_name;     /* Default: "dji_gfsk_agent" */
    const char *nrf_dev_path;  /* Default: "/dev/slave_nrf52810_rx" */
    double      prune_after_s; /* Default: 1.0 (detach non-reading threads) */
    bool        auto_retry;    /* Default: true (retry if agent restarts) */
} rc3_config_t;

typedef struct rc3_handle rc3_handle_t;

static inline float rc3_norm_signed(uint16_t raw) {
    float v = ((float)raw - (float)RC3_STICK_CENTER) / (float)(RC3_STICK_MAX - RC3_STICK_CENTER);
    if (v < -1.0f) return -1.0f;
    if (v >  1.0f) return  1.0f;
    return v;
}

static inline float rc3_norm_unit(uint16_t raw) {
    float v = ((float)raw - (float)RC3_STICK_MIN) / (float)(RC3_STICK_MAX - RC3_STICK_MIN);
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

/* Pure decoder for a 0x96 0x14 frame buffer (offset 0 or +0x20). Host-testable. */
bool rc3_decode_nrf_frame(const uint8_t *buf, size_t len, uint64_t t_ns, rc3_state_t *out);

/* Start background blocking-waitpid ptrace reader thread (aarch64 Linux/Android). */
rc3_handle_t *rc3_start(const rc3_config_t *cfg);

/* Non-blocking O(1) snapshot for game loops (e.g. Doom I_StartTic).
 * Always writes latest state to *out; returns true if frame_count advanced. */
bool rc3_poll(rc3_handle_t *h, rc3_state_t *out);

/* Interrupt background thread, cleanly PTRACE_DETACH all threads, and join. */
void rc3_stop(rc3_handle_t *h);

#ifdef __cplusplus
}
#endif

#endif /* RC3_INPUT_H */
