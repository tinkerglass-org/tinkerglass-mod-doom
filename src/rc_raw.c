/* The controller's radio frames (RC Motion 3 or FPV Remote Controller 3), read from DJI's radio process.
 *
 * dji_gfsk_agent reads them from /dev/slave_nrf52810_rx (20-byte frames: 0x96, a u16 length, a u16
 * checksum, a type byte, 13 bytes of payload, about 200 a second). Each frame goes to one reader of
 * the device only, so a second reader would take frames from DJI. We ptrace the agent's reading
 * thread and copy what its read() returns, like github.com/Riebart/dji-fpv-rc-3 does. The tracee is
 * resumed before a frame is decoded, nothing in it is changed, and the kernel detaches us if we die.
 * Frame layout: see RE_CONTROLLERS.md. */
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "rc_raw.h"
#include "tgc.h"
#include "tg_doom_contract.h"

#ifndef PTRACE_GET_SYSCALL_INFO
#define PTRACE_GET_SYSCALL_INFO 0x420e
#endif
#ifndef PTRACE_EVENT_STOP
#define PTRACE_EVENT_STOP 128
#endif
#ifndef PTRACE_LISTEN
#define PTRACE_LISTEN 0x4208
#endif
#ifndef PTRACE_SEIZE
#define PTRACE_SEIZE 0x4206
#endif
#ifndef PTRACE_INTERRUPT
#define PTRACE_INTERRUPT 0x4207
#endif

/* struct ptrace_syscall_info, the parts used */
struct sc_info {
    uint8_t op;                    /* 1 entry, 2 exit */
    uint8_t pad[3];
    uint32_t arch;
    uint64_t ip, sp;
    union {
        struct { uint64_t nr, args[6]; } entry;
        struct { int64_t rval; uint8_t is_error; } exit;
        uint64_t raw[8];
    } u;
};

#define CH_BITS 11
#define COPY_LEN 64                /* the frame sits at offset 0, or 0x20 in a 1031-byte read */

static int g_want, g_running;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static rc_raw_frame g_frame;
static int g_have;
static int32_t g_units;            /* yaw in raw steps, continuous past full turns */
static int g_prev_yaw;
static int64_t g_last_frame_ms;
#define HIST 256                   /* about a second of frames */
static struct { int64_t ms; float yaw; } g_hist[HIST];
static unsigned g_hist_n;
/* wheel pulses last 1..5 ms, one frame: counted here, taken by the game at 60 Hz */
static int g_prev_click, g_prev_ccw, g_prev_cw, g_n_click, g_n_ccw, g_n_cw;
/* button bits that went 0 -> 1 since the game last looked: a tap is shorter than a game frame */
static uint32_t g_prev_buttons, g_rise;
/* Back transitions of the throttle channel, each with its frame's time */
#define BACK_Q 16
static int g_back_held;
static struct { int64_t ms; int value; } g_back_q[BACK_Q];
static int g_back_n;
/* health, logged every 10 s: tracing must not slow the agent */
static unsigned g_stat_frames, g_stat_stops;
static int64_t g_stat_gap_max, g_stat_last_ms, g_stat_stop_max_us, g_stat_at;

static int frame_at(const uint8_t *f) {
    if (f[0] != TG_CTRL_RAW_FRAME_SOF || f[1] != TG_CTRL_RAW_FRAME_LEN) return 0;
    uint16_t sum = 0;
    for (int i = TG_CTRL_RAW_SUM_FROM; i < TG_CTRL_RAW_FRAME_LEN; i++) sum += f[i];
    return sum == (uint16_t)(f[3] | f[4] << 8);
}

/* One frame: the payload is bytes 7..19. */
static void decode(const uint8_t *f) {
    /* a record about once a second that is no channel sample (upstream: "other0"); on the Motion 3
     * its bytes 8..15 and 17 vary, so only these two are matched */
    if (f[7] == 0x01 && f[16] == 0x1c) return;
    uint64_t bits = 0;
    for (int i = 0; i < 8; i++) bits |= (uint64_t)f[TG_CTRL_RAW_CHANNELS_AT + i] << (8 * i);
    int ch[5];
    for (int i = 0; i < 5; i++) ch[i] = (int)(bits >> (CH_BITS * i)) & ((1 << CH_BITS) - 1);
    if (ch[2] == 0) return;
    uint32_t buttons = (uint32_t)f[16] | (uint32_t)f[17] << 8 | (uint32_t)f[18] << 16 | (uint32_t)f[19] << 24;
    /* the Motion 3 sends its wheel as three bits inside what looks like the wheel channel */
    uint32_t w = (uint32_t)f[14] | (uint32_t)f[15] << 8;
    int click = (w >> (TG_CTRL_RAW_WHEEL_CLICK_BIT - 112)) & 1;
    int ccw = (w >> (TG_CTRL_RAW_WHEEL_CCW_BIT - 112)) & 1;
    int cw = (w >> (TG_CTRL_RAW_WHEEL_CW_BIT - 112)) & 1;
    int jx = (int)((((uint32_t)f[15] << 8 | f[14]) >> (TG_CTRL_RAW_JOY_X_BIT - 112)) & 0xff);

    int64_t now = tgc_mono_ms();
    if (g_stat_last_ms && now - g_stat_last_ms > g_stat_gap_max) g_stat_gap_max = now - g_stat_last_ms;
    g_stat_last_ms = now;
    g_stat_frames++;
    pthread_mutex_lock(&g_mu);
    /* First frame, or the controller came back after a silence: its yaw has a new origin, so the
     * view must not jump, and what it held before is no press. */
    if (!g_have || now - g_last_frame_ms > TG_CTRL_RAW_STALE_MS) {
        g_prev_yaw = ch[3];
        g_prev_click = click;
        g_prev_ccw = ccw;
        g_prev_cw = cw;
        g_prev_buttons = buttons;
        g_back_held = ch[2] < TG_CTRL_RAW_BACK_ON;
        g_back_n = 0;
        g_have = 1;
    }
    int back = ch[2] < (g_back_held ? TG_CTRL_RAW_BACK_OFF : TG_CTRL_RAW_BACK_ON);
    if (back != g_back_held && g_back_n < BACK_Q) g_back_q[g_back_n++] = (typeof(g_back_q[0])){ now, back };
    g_back_held = back;
    g_last_frame_ms = now;
    g_rise |= buttons & ~g_prev_buttons;
    g_prev_buttons = buttons;
    int d = ch[3] - g_prev_yaw;
    d -= TG_CTRL_RAW_YAW_PER_TURN * ((d > TG_CTRL_RAW_YAW_PER_TURN / 2) - (d < -TG_CTRL_RAW_YAW_PER_TURN / 2));
    g_prev_yaw = ch[3];
    g_units += d;
    g_n_click += click && !g_prev_click;
    g_n_ccw += ccw && !g_prev_ccw;
    g_n_cw += cw && !g_prev_cw;
    g_prev_click = click;
    g_prev_ccw = ccw;
    g_prev_cw = cw;
    g_frame = (rc_raw_frame){ ch[0], ch[1], ch[2], ch[3], ch[4], buttons,
                              (float)g_units * (360.f / TG_CTRL_RAW_YAW_PER_TURN), now,
                              jx, f[TG_CTRL_RAW_JOY_Y_BYTE], click };
    g_hist[g_hist_n++ % HIST] = (typeof(g_hist[0])){ g_frame.ms, g_frame.yaw_deg };
    pthread_mutex_unlock(&g_mu);
}

/* One read's first bytes. */
static void on_read(const uint8_t *buf, size_t n) {
    const uint8_t *f = NULL;
    if (n >= TG_CTRL_RAW_FRAME_LEN && frame_at(buf)) f = buf;
    else if (n >= 0x20 + TG_CTRL_RAW_FRAME_LEN && frame_at(buf + 0x20)) f = buf + 0x20;
    if (f) decode(f);
}

static void stats_log(int64_t now) {
    if (!g_stat_at) g_stat_at = now;
    if (now - g_stat_at < 10000) return;
    tgc_log('I', "doom", "radio: %u frames in %lld ms, longest gap %lld ms", g_stat_frames,
            (long long)(now - g_stat_at), (long long)g_stat_gap_max);
    if (g_stat_stops)
        tgc_log('I', "doom", "radio: %u stops of the agent's reader thread, slowest handling %lld us", g_stat_stops,
                (long long)g_stat_stop_max_us);
    g_stat_frames = g_stat_stops = 0;
    g_stat_gap_max = g_stat_stop_max_us = 0;
    g_stat_at = now;
}

static int comm_is(const char *path, const char *want) {
    char s[32] = "";
    if (tgc_read(path, s, sizeof s) <= 0) return 0;
    s[strcspn(s, "\n")] = 0;
    return !strcmp(s, want);
}

/* The agent's thread that reads the radio device, and the fd it reads it on. */
static int find_target(pid_t *tid, int *fd) {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    int found = -1;
    for (struct dirent *e; found < 0 && (e = readdir(d));) {
        int pid = atoi(e->d_name);
        char p[96];
        snprintf(p, sizeof p, "/proc/%d/comm", pid);
        if (pid <= 0 || !comm_is(p, TG_CTRL_RAW_PROCESS)) continue;
        snprintf(p, sizeof p, "/proc/%d/task", pid);
        DIR *t = opendir(p);
        for (struct dirent *te; t && found < 0 && (te = readdir(t));) {
            int id = atoi(te->d_name);
            snprintf(p, sizeof p, "/proc/%d/task/%d/comm", pid, id);
            if (id > 0 && comm_is(p, TG_CTRL_RAW_THREAD)) *tid = id, found = pid;
        }
        if (t) closedir(t);
        if (found < 0) continue;
        found = -1;
        snprintf(p, sizeof p, "/proc/%d/fd", pid);
        DIR *fds = opendir(p);
        for (struct dirent *fe; fds && found < 0 && (fe = readdir(fds));) {
            char link[96], target[96];
            snprintf(link, sizeof link, "/proc/%d/fd/%s", pid, fe->d_name);
            ssize_t n = readlink(link, target, sizeof target - 1);
            if (n <= 0) continue;
            target[n] = 0;
            if (!strcmp(target, TG_CTRL_RAW_DEV)) *fd = atoi(fe->d_name), found = pid;
        }
        if (fds) closedir(fds);
    }
    closedir(d);
    return found > 0 ? 0 : -1;
}

/* Returns when the thread is gone or no longer wanted; -1 if it could not be traced. */
static int trace(pid_t tid, int fd) {
    if (ptrace(PTRACE_SEIZE, tid, NULL, (void *)(uintptr_t)PTRACE_O_TRACESYSGOOD) != 0) return -1;
    ptrace(PTRACE_INTERRUPT, tid, NULL, NULL);
    tgc_log('I', "doom", "controller: radio frames from the reads of thread %d of " TG_CTRL_RAW_PROCESS " (fd %d)", tid, fd);
    uint64_t buf = 0;
    int have_entry = 0;
    for (;;) {
        int st;
        if (waitpid(tid, &st, __WALL) < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (!WIFSTOPPED(st)) return 0;
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int sig = WSTOPSIG(st), deliver = 0, listen = 0;
        uint8_t copy[COPY_LEN];
        size_t got = 0;
        if (sig == (SIGTRAP | 0x80)) {
            struct sc_info si;
            if (ptrace(PTRACE_GET_SYSCALL_INFO, tid, (void *)sizeof si, &si) > 0) {
                if (si.op == 1) {
                    have_entry = si.u.entry.nr == __NR_read && (int)si.u.entry.args[0] == fd;
                    buf = si.u.entry.args[1];
                } else if (si.op == 2 && have_entry) {
                    have_entry = 0;
                    if (si.u.exit.rval > 0) {
                        size_t n = (size_t)si.u.exit.rval < COPY_LEN ? (size_t)si.u.exit.rval : COPY_LEN;
                        struct iovec to = { copy, n }, from = { (void *)(uintptr_t)buf, n };
                        ssize_t r = process_vm_readv(tid, &to, 1, &from, 1, 0);
                        if (r > 0) got = (size_t)r;
                    }
                }
            }
        } else if (st >> 16 == PTRACE_EVENT_STOP) {
            listen = sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
        } else {
            deliver = sig;
        }
        int keep = __atomic_load_n(&g_want, __ATOMIC_RELAXED);
        if (!keep) {
            ptrace(PTRACE_DETACH, tid, NULL, (void *)(uintptr_t)deliver);
            return 0;
        }
        ptrace(listen ? PTRACE_LISTEN : PTRACE_SYSCALL, tid, NULL, (void *)(uintptr_t)deliver);
        if (got) on_read(copy, got);
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        int64_t us = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000;
        g_stat_stops++;
        if (us > g_stat_stop_max_us) g_stat_stop_max_us = us;
        stats_log(tgc_mono_ms());
    }
}

static void *run(void *arg) {
    (void)arg;
    sigset_t all;                  /* Doom's handlers belong to the main thread */
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    int warned = 0;
    while (__atomic_load_n(&g_want, __ATOMIC_RELAXED)) {
        pid_t tid = -1;
        int tfd = -1;
        const char *why = NULL;
        if (find_target(&tid, &tfd) < 0) why = "radio process not found";
        else if (trace(tid, tfd) < 0) why = strerror(errno);
        if (why && !warned) {
            tgc_log('W', "doom", "controller: no radio frames (%s)", why);
            warned = 1;
        }
        sleep(1);
    }
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
    return NULL;
}

void rc_raw_want(int on) {
    __atomic_store_n(&g_want, on, __ATOMIC_RELAXED);
    if (!on || __atomic_exchange_n(&g_running, 1, __ATOMIC_ACQ_REL)) return;
    pthread_t t;
    if (pthread_create(&t, NULL, run, NULL) != 0) {
        __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
        return;
    }
    pthread_detach(t);
}

int rc_raw_yaw_ago(int ms, float *deg) {
    int64_t at = tgc_mono_ms() - ms;
    int found = 0;
    pthread_mutex_lock(&g_mu);
    for (unsigned i = 1; i <= HIST && i <= g_hist_n; i++) {
        typeof(g_hist[0]) *h = &g_hist[(g_hist_n - i) % HIST];
        if (h->ms <= at) {
            *deg = h->yaw;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return found;
}

int rc_raw_get(rc_raw_frame *out) {
    pthread_mutex_lock(&g_mu);
    int have = g_have;
    if (have) *out = g_frame;
    pthread_mutex_unlock(&g_mu);
    return have;
}

/* Stops reading and detaches from the agent: waits up to 1 s for that. */
void rc_raw_stop(void) {
    __atomic_store_n(&g_want, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < 100 && __atomic_load_n(&g_running, __ATOMIC_ACQUIRE); i++) usleep(10000);
}

int rc_raw_take_back(int64_t *ms, int *value, int max) {
    pthread_mutex_lock(&g_mu);
    int n = g_back_n < max ? g_back_n : max;
    for (int i = 0; i < n; i++) {
        ms[i] = g_back_q[i].ms;
        value[i] = g_back_q[i].value;
    }
    memmove(g_back_q, g_back_q + n, (size_t)(g_back_n - n) * sizeof g_back_q[0]);
    g_back_n -= n;
    pthread_mutex_unlock(&g_mu);
    return n;
}

void rc_raw_take(int *ccw, int *cw, int *click, uint32_t *rise) {
    pthread_mutex_lock(&g_mu);
    *rise = g_rise;
    g_rise = 0;
    *ccw = g_n_ccw;
    *cw = g_n_cw;
    *click = g_n_click;
    g_n_ccw = g_n_cw = g_n_click = 0;
    pthread_mutex_unlock(&g_mu);
}
