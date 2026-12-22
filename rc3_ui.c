/* Goggles 3 01.00.1600: observe the UI's radio channel updates. */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "tg.h"

TG_MOD("doom");

#define CHANNELS "_ZN14SpecialManager28specialPushChannelsValueToEwEP25hdvt_radio_pack_general_t"
static uint64_t *sample;
typedef void (*push_fn)(void *, const unsigned char *);

__attribute__((visibility("default")))
void rc3_channels(void *, const unsigned char *) __asm__(CHANNELS);

void rc3_channels(void *manager, const unsigned char *packet) {
    static push_fn orig;
    push_fn push = __atomic_load_n(&orig, __ATOMIC_ACQUIRE);
    if (!push) {
        push = (push_fn)dlsym(RTLD_NEXT, CHANNELS);
        if (!push) return;
        __atomic_store_n(&orig, push, __ATOMIC_RELEASE);
    }
    uint64_t *dst = __atomic_load_n(&sample, __ATOMIC_ACQUIRE);
    if (dst && packet) {
        /* Five little-endian 11-bit channels after the packet tag. */
        uint64_t channels;
        memcpy(&channels, packet + 1, sizeof channels);
        __atomic_store_n(dst, channels, __ATOMIC_RELAXED);
        uint32_t buttons;
        memcpy(&buttons, packet + 9, sizeof buttons);
        /* Count short pulses even when the game skips a frame. Single UI
         * producer. The low word advances even with stationary sticks. */
        static unsigned sequence, previous;
        static uint8_t fire, use, menu;
        unsigned pressed = buttons & ~previous;
        previous = buttons;
        if (pressed & (1u << 16)) ++menu;  /* C1 */
        if (pressed & (1u << 24)) ++fire;  /* shutter/record */
        if (pressed & (1u << 28)) ++use;   /* Pause/RTH */
        uint64_t stamp = ((uint64_t)menu << 48) | ((uint64_t)fire << 40) |
                         ((uint64_t)use << 32) | ++sequence;
        __atomic_store_n(dst + 1, stamp, __ATOMIC_RELEASE);
    }
    push(manager, packet);
}

__attribute__((visibility("default")))
int tg_mod_init(const tg_host *host) {
    char dir[256], file[280];
    if (host->path(TG_PATH_KIND_RUN, NULL, dir, sizeof dir) < 0) return 0;
    snprintf(file, sizeof file, "%s/rc3", dir);
    int fd = open(file, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    void *p = MAP_FAILED;
    if (fd >= 0) {
        if (!ftruncate(fd, 16))
            p = mmap(NULL, 16, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
    }
    if (p == MAP_FAILED) TG_LOG(host, TG_WARN, "RC3 shared input unavailable");
    else {
        __atomic_store_n(&sample, (uint64_t *)p, __ATOMIC_RELEASE);
        TG_LOG(host, TG_INFO, "RC3 UI input ready");
    }
    return 0;
}
