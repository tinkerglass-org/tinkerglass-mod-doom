#ifndef RC3_PROTO_MAP_H
#define RC3_PROTO_MAP_H

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "rc3_input.h"
#include "../rc_proto.h"

/* Same field mapping as gfsk_rc_decode.c so reader.c / read_rc.py work unchanged. */
static inline void rc3_to_frame_out(const rc3_state_t *st, rc_frame_out_t *out) {
    memset(out, 0, sizeof(*out));
    out->seq        = st->frame_count;
    out->roll       = st->roll;
    out->pitch      = st->pitch;
    out->throttle   = st->throttle;
    out->yaw        = st->yaw;
    out->wheel      = st->wheel;
    out->r_3pos_raw = (uint8_t)(st->sw2 & 0x0Cu);
    out->r_shoulder = (uint8_t)((st->sw1 & 0x01u) ? 1u : 0u);
    out->l_3pos     = (uint8_t)((st->sw1 & 0x0Cu) >> 2);
    out->l_shoulder = (uint8_t)((st->sw1 & 0x10u) ? 1u : 0u);
    out->chk_ok     = 1u;
}

/* JSONL line identical in shape to gfsk_rc_decode.c -j output. */
static inline int rc3_frame_out_to_json(const rc_frame_out_t *o, char *dst, size_t cap) {
    return snprintf(dst, cap,
        "{\"seq\":%" PRIu64 ",\"chk_ok\":%u,\"roll\":%u,\"pitch\":%u,"
        "\"throttle\":%u,\"yaw\":%u,\"wheel\":%u,\"r_3pos_raw\":%u,"
        "\"r_shoulder\":%u,\"l_3pos\":%u,\"l_shoulder\":%u}\n",
        o->seq, (unsigned)o->chk_ok, (unsigned)o->roll, (unsigned)o->pitch,
        (unsigned)o->throttle, (unsigned)o->yaw, (unsigned)o->wheel,
        (unsigned)o->r_3pos_raw, (unsigned)o->r_shoulder,
        (unsigned)o->l_3pos, (unsigned)o->l_shoulder);
}

#endif
