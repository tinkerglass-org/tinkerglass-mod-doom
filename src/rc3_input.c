#define _GNU_SOURCE
#include "rc3_input.h"

#include <ctype.h>
#include <dirent.h>
#include <elf.h>
#ifndef NT_PRSTATUS
#define NT_PRSTATUS 1
#endif
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__)
#include <sys/ptrace.h>
#include <linux/ptrace.h>
#endif
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NRF_SOF         0x96
#define NRF_LEN         0x14
#define NRF_SLOT_OFFSET 0x20
#define NRF_COPY_LEN    64
#define MAX_TIDS        512
#define RC3_WORKER_RT_PRIO 10

#ifndef PTRACE_O_TRACESYSGOOD
#define PTRACE_O_TRACESYSGOOD 0x00000001
#endif
#ifndef PTRACE_EVENT_STOP
#define PTRACE_EVENT_STOP 128
#endif
#ifndef __WNOTHREAD
#define __WNOTHREAD 0x20000000
#endif

#if defined(__aarch64__)
static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#endif

static uint16_t extract_u11_lsb(const uint8_t *p, size_t len, int bitstart) {
    uint16_t v = 0;
    for (int i = 0; i < 11; i++) {
        int bp = bitstart + i;
        size_t b = (size_t)(bp / 8);
        int bit = bp % 8;
        if (b < len) v |= (uint16_t)(((p[b] >> bit) & 1u) << i);
    }
    return v;
}

bool rc3_decode_nrf_frame(const uint8_t *buf, size_t len, uint64_t t_ns, rc3_state_t *out) {
    if (!buf || !out || len < NRF_LEN) return false;

    const uint8_t *frame = NULL;
    if (buf[0] == NRF_SOF && buf[1] == NRF_LEN) {
        frame = buf;
    } else if (len >= NRF_SLOT_OFFSET + NRF_LEN &&
               buf[NRF_SLOT_OFFSET] == NRF_SOF && buf[NRF_SLOT_OFFSET + 1] == NRF_LEN) {
        frame = buf + NRF_SLOT_OFFSET;
    } else {
        for (size_t i = 0; i + NRF_LEN <= len; i++) {
            if (buf[i] == NRF_SOF && buf[i + 1] == NRF_LEN) {
                frame = buf + i;
                break;
            }
        }
    }
    if (!frame) return false;

    /* Additive checksum: sum(frame[5..19]) & 0xFF == frame[3] (frame[4] excluded) */
    uint8_t sum = 0;
    for (int i = 5; i < NRF_LEN; i++) sum = (uint8_t)(sum + frame[i]);
    if (sum != frame[3]) return false;

    const uint8_t *payload = frame + 4;
    out->t_ns      = t_ns;
    out->roll      = extract_u11_lsb(payload, 16, 32);
    out->pitch     = extract_u11_lsb(payload, 16, 43);
    out->throttle  = extract_u11_lsb(payload, 16, 54);
    out->yaw       = extract_u11_lsb(payload, 16, 65);
    out->wheel     = extract_u11_lsb(payload, 16, 76);
    out->sw2       = frame[18];
    out->sw1       = frame[19];
    out->connected = true;
    return true;
}

typedef struct {
    pid_t     tid;
    bool      attached;
    bool      in_syscall;
    bool      saw_fd;
    uintptr_t buf_ptr;
    size_t    len;
    bool      capturing;
} rc3_tid_t;

typedef struct {
    rc3_tid_t entries[MAX_TIDS];
    size_t    count;
} rc3_tid_table_t;

struct rc3_handle {
    char             proc_name[128];
    char             nrf_dev[256];
    double           prune_after_s;
    bool             auto_retry;
    atomic_bool      stop_req;
    atomic_bool      done;
    pthread_t        thread;
    bool             started;

    pthread_mutex_t  state_mtx;
    rc3_state_t      latest;
    uint64_t         last_polled_frame;
};

static void wake_handler(int sig) { (void)sig; }

/* Mark the link as lost so consumers release held keys instead of acting on stale sticks. */
static void publish_disconnected(rc3_handle_t *h) {
    pthread_mutex_lock(&h->state_mtx);
    h->latest.connected = false;
    h->latest.attached_tids = 0;
    pthread_mutex_unlock(&h->state_mtx);
}

#if defined(__aarch64__)

static rc3_tid_t *tid_get_or_add(rc3_tid_table_t *tbl, pid_t tid, bool *created) {
    if (created) *created = false;
    rc3_tid_t *free_slot = NULL;
    for (size_t i = 0; i < tbl->count; i++) {
        if (tbl->entries[i].tid == tid && tbl->entries[i].attached) return &tbl->entries[i];
        if (!tbl->entries[i].attached && !free_slot) free_slot = &tbl->entries[i];
    }
    rc3_tid_t *s = free_slot;
    if (!s) {
        if (tbl->count >= MAX_TIDS) return NULL;
        s = &tbl->entries[tbl->count++];
    }
    memset(s, 0, sizeof(*s));
    s->tid = tid;
    if (created) *created = true;
    return s;
}

static uint32_t count_attached(const rc3_tid_table_t *tbl) {
    uint32_t n = 0;
    for (size_t i = 0; i < tbl->count; i++) {
        if (tbl->entries[i].attached) n++;
    }
    return n;
}

static pid_t find_pid_by_name(const char *name) {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *ent;
    pid_t found = -1;
    while ((ent = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)ent->d_name[0])) continue;
        pid_t pid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (pid <= 0) continue;

        char path[256], comm[256] = {0};
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        FILE *f = fopen(path, "r");
        if (f) {
            if (fgets(comm, sizeof(comm), f)) {
                size_t l = strlen(comm);
                while (l > 0 && (comm[l - 1] == '\n' || comm[l - 1] == '\r')) comm[--l] = '\0';
            }
            fclose(f);
        }
        bool match = (strcmp(comm, name) == 0);
        if (!match) {
            snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
            f = fopen(path, "rb");
            if (f) {
                char cmd[512] = {0};
                size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
                fclose(f);
                if (n > 0) {
                    const char *base = strrchr(cmd, '/');
                    base = base ? base + 1 : cmd;
                    if (strcmp(base, name) == 0 || strcmp(cmd, name) == 0) match = true;
                }
            }
        }
        if (match) { found = pid; break; }
    }
    closedir(d);
    return found;
}

static int find_fd_for_path(pid_t pid, const char *dev_path) {
    char dirp[128];
    snprintf(dirp, sizeof(dirp), "/proc/%d/fd", pid);
    DIR *d = opendir(dirp);
    if (!d) return -1;
    struct dirent *ent;
    int res = -1;
    while ((ent = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)ent->d_name[0])) continue;
        char lp[512], tgt[256];
        snprintf(lp, sizeof(lp), "%s/%s", dirp, ent->d_name);
        ssize_t n = readlink(lp, tgt, sizeof(tgt) - 1);
        if (n > 0) {
            tgt[n] = '\0';
            if (strcmp(tgt, dev_path) == 0) { res = atoi(ent->d_name); break; }
        }
    }
    closedir(d);
    return res;
}

static ssize_t read_tracee_mem(pid_t tid, uintptr_t remote_addr, void *dst, size_t len) {
    if (len == 0 || remote_addr == 0) return 0;
    struct iovec loc = { dst, len }, rem = { (void *)remote_addr, len };
    ssize_t n = process_vm_readv(tid, &loc, 1, &rem, 1, 0);
    if (n >= 0) return n;

    uint8_t *out = (uint8_t *)dst;
    size_t copied = 0;
    while (copied < len) {
        errno = 0;
        long word = ptrace(PTRACE_PEEKDATA, tid, (void *)(remote_addr + copied), NULL);
        if (word == -1 && errno != 0) break;
        size_t chunk = sizeof(word);
        if (copied + chunk > len) chunk = len - copied;
        memcpy(out + copied, &word, chunk);
        copied += chunk;
    }
    return (ssize_t)copied;
}

/* 1 = entry, 0 = exit, -1 = unsupported (kernel < 5.3 or headers lack it). */
static int query_syscall_direction(pid_t tid) {
#ifdef PTRACE_GET_SYSCALL_INFO
    struct ptrace_syscall_info info;
    memset(&info, 0, sizeof(info));
    if (ptrace(PTRACE_GET_SYSCALL_INFO, tid, sizeof(info), &info) >= 0) {
        if (info.op == PTRACE_SYSCALL_INFO_ENTRY) return 1;
        if (info.op == PTRACE_SYSCALL_INFO_EXIT) return 0;
    }
#else
    (void)tid;
#endif
    return -1;
}

static bool detach_tid(rc3_tid_t *t) {
    if (!t->attached) return true;
    for (int r = 0; r < 3; r++) {
        if (ptrace(PTRACE_INTERRUPT, t->tid, 0, 0) < 0 && errno == ESRCH) { t->attached = false; return true; }
        int st = 0;
        pid_t w = 0;
        struct timespec req = { .tv_sec = 0, .tv_nsec = 2 * 1000 * 1000 };
        for (int a = 0; a < 50; a++) {
            w = waitpid(t->tid, &st, __WALL | WNOHANG);
            if (w != 0) break;
            nanosleep(&req, NULL);
        }
        if (w < 0 && errno == ECHILD) { t->attached = false; return true; }
        if (w == t->tid) {
            if (WIFEXITED(st) || WIFSIGNALED(st)) { t->attached = false; return true; }
            int sig = 0;
            if (WIFSTOPPED(st)) {
                int s = WSTOPSIG(st), ev = (st >> 16) & 0xffff;
                if (ev == 0 && !(s & 0x80) && s != SIGTRAP) sig = s;
            }
            if (ptrace(PTRACE_DETACH, t->tid, 0, sig) == 0 || errno == ESRCH) { t->attached = false; return true; }
        }
    }
    if (ptrace(PTRACE_DETACH, t->tid, 0, 0) == 0 || errno == ESRCH) { t->attached = false; return true; }
    return false;
}

static void seed_threads(pid_t pid, rc3_tid_table_t *tbl) {
    char tdir[128];
    snprintf(tdir, sizeof(tdir), "/proc/%d/task", pid);
    DIR *d = opendir(tdir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)ent->d_name[0])) continue;
        pid_t tid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (tid <= 0) continue;
        bool created = false;
        rc3_tid_t *st = tid_get_or_add(tbl, tid, &created);
        if (!st || st->attached) continue;
        if (ptrace(PTRACE_SEIZE, tid, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACECLONE) == 0) {
            st->attached = true;
            ptrace(PTRACE_INTERRUPT, tid, 0, 0);
        }
    }
    closedir(d);
}

static void boost_worker_priority(void) {
    /* The tracee is stalled until this thread resumes it, so keep it from being starved by render threads. */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = RC3_WORKER_RT_PRIO;
    if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != 0) {
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
    }
}

static void *rc3_worker(void *arg) {
    rc3_handle_t *h = (rc3_handle_t *)arg;

    boost_worker_priority();

    while (!atomic_load(&h->stop_req)) {
        pid_t pid = find_pid_by_name(h->proc_name);
        int target_fd = (pid > 0) ? find_fd_for_path(pid, h->nrf_dev) : -1;
        if (pid <= 0 || target_fd < 0) {
            publish_disconnected(h);
            if (!h->auto_retry) break;
            struct timespec slp = { .tv_sec = 0, .tv_nsec = 250 * 1000 * 1000 };
            nanosleep(&slp, NULL);
            continue;
        }

        rc3_tid_table_t tids;
        memset(&tids, 0, sizeof(tids));
        seed_threads(pid, &tids);
        if (count_attached(&tids) == 0) {
            publish_disconnected(h);
            if (!h->auto_retry) break;
            struct timespec slp = { .tv_sec = 0, .tv_nsec = 250 * 1000 * 1000 };
            nanosleep(&slp, NULL);
            continue;
        }

        uint64_t start_ns = mono_ns();
        bool pruned = (h->prune_after_s <= 0.0);
        int syscall_info_supported = -1;
        uint8_t buf[NRF_COPY_LEN];

        while (!atomic_load(&h->stop_req)) {
            int status = 0;
            /* Blocking wait; woken by SIGUSR1 (rc3_stop re-sends until we exit).
             * __WNOTHREAD: only reap this thread's own tracees, never other children of the process. */
            pid_t w = waitpid(-1, &status, __WALL | __WNOTHREAD);
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }

            uint64_t t_stop = mono_ns();
            bool created = false;
            rc3_tid_t *st = tid_get_or_add(&tids, w, &created);
            if (st && created) { st->attached = true; st->in_syscall = false; }

            if (WIFEXITED(status) || WIFSIGNALED(status)) {
                if (st) st->attached = false;
                if (w == pid) break;
                continue;
            }

            if (WIFSTOPPED(status)) {
                int sig = WSTOPSIG(status);
                int ev = (status >> 16) & 0xffff;
                size_t got = 0;

                if ((sig & 0x80) && st) {
                    struct user_regs_struct regs;
                    struct iovec io = { .iov_base = &regs, .iov_len = sizeof(regs) };
                    if (ptrace(PTRACE_GETREGSET, w, (void *)NT_PRSTATUS, &io) == 0) {
                        /* Direction: PTRACE_GET_SYSCALL_INFO (5.3+), else arm64 x7 (0=entry, 1=exit), else toggle. */
                        int dir = -1;
                        if (syscall_info_supported != 0) {
                            dir = query_syscall_direction(w);
                            syscall_info_supported = (dir >= 0) ? 1 : 0;
                        }
                        if (dir < 0) {
                            uint64_t x7 = (uint64_t)regs.regs[7];
                            if (x7 <= 1) dir = (x7 == 0) ? 1 : 0;
                        }
                        bool is_entry = (dir >= 0) ? (dir == 1) : !st->in_syscall;

                        if (is_entry) {
                            st->capturing = false;
                            if ((uint64_t)regs.regs[8] == __NR_read && (int)regs.regs[0] == target_fd) {
                                st->saw_fd = true;
                                st->capturing = true;
                                st->buf_ptr = (uintptr_t)regs.regs[1];
                                st->len = (size_t)regs.regs[2];
                            }
                            st->in_syscall = true;
                        } else {
                            int64_t ret = (int64_t)regs.regs[0];
                            if (st->capturing && ret > 0) {
                                size_t want = (size_t)ret;
                                if (want > NRF_COPY_LEN) want = NRF_COPY_LEN;
                                if (want > st->len) want = st->len;
                                ssize_t n = read_tracee_mem(w, st->buf_ptr, buf, want);
                                if (n > 0) got = (size_t)n;
                            }
                            st->capturing = false;
                            st->in_syscall = false;
                        }
                    } else {
                        st->in_syscall = !st->in_syscall;
                        st->capturing = false;
                    }

                    /* Resume tracee BEFORE decoding/locking */
                    ptrace(PTRACE_SYSCALL, w, 0, 0);
                    uint64_t stop_ns = mono_ns() - t_stop;

                    if (got > 0) {
                        rc3_state_t dec;
                        memset(&dec, 0, sizeof(dec));
                        bool ok = rc3_decode_nrf_frame(buf, got, t_stop, &dec);
                        pthread_mutex_lock(&h->state_mtx);
                        h->latest.last_stop_ns = stop_ns;
                        if (stop_ns > h->latest.max_stop_ns) h->latest.max_stop_ns = stop_ns;
                        h->latest.attached_tids = count_attached(&tids);
                        if (ok) {
                            dec.frame_count   = h->latest.frame_count + 1;
                            dec.bad_frames    = h->latest.bad_frames;
                            dec.last_stop_ns  = h->latest.last_stop_ns;
                            dec.max_stop_ns   = h->latest.max_stop_ns;
                            dec.attached_tids = h->latest.attached_tids;
                            h->latest = dec;
                        } else {
                            h->latest.bad_frames++;
                        }
                        pthread_mutex_unlock(&h->state_mtx);
                    }
                } else if (ev == PTRACE_EVENT_CLONE || ev == PTRACE_EVENT_STOP) {
                    ptrace(PTRACE_SYSCALL, w, 0, 0);
                } else {
                    ptrace(PTRACE_SYSCALL, w, 0, (sig == SIGTRAP) ? 0 : sig);
                }
            }

            if (!pruned && (double)(mono_ns() - start_ns) / 1e9 >= h->prune_after_s) {
                bool any_sender = false;
                for (size_t i = 0; i < tids.count; i++) {
                    if (tids.entries[i].attached && tids.entries[i].saw_fd) any_sender = true;
                }
                if (any_sender) {
                    for (size_t i = 0; i < tids.count; i++) {
                        if (tids.entries[i].attached && !tids.entries[i].saw_fd) {
                            detach_tid(&tids.entries[i]);
                        }
                    }
                    pruned = true;
                }
            }
        }

        publish_disconnected(h);
        for (size_t i = 0; i < tids.count; i++) detach_tid(&tids.entries[i]);
        if (!h->auto_retry) break;
    }

    publish_disconnected(h);
    atomic_store(&h->done, true);
    return NULL;
}

#else
static void *rc3_worker(void *arg) {
    rc3_handle_t *h = (rc3_handle_t *)arg;
    atomic_store(&h->done, true);
    return NULL;
}
#endif

rc3_handle_t *rc3_start(const rc3_config_t *cfg) {
    rc3_handle_t *h = (rc3_handle_t *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    snprintf(h->proc_name, sizeof(h->proc_name), "%s",
             (cfg && cfg->proc_name) ? cfg->proc_name : "dji_gfsk_agent");
    snprintf(h->nrf_dev, sizeof(h->nrf_dev), "%s",
             (cfg && cfg->nrf_dev_path) ? cfg->nrf_dev_path : "/dev/slave_nrf52810_rx");
    h->prune_after_s = (cfg && cfg->prune_after_s >= 0.0) ? cfg->prune_after_s : 1.0;
    h->auto_retry = cfg ? cfg->auto_retry : true;
    atomic_init(&h->stop_req, false);
    atomic_init(&h->done, false);
    pthread_mutex_init(&h->state_mtx, NULL);

    /* Install non-SA_RESTART SIGUSR1 handler so rc3_stop() wakes blocking waitpid() */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = wake_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);

    if (pthread_create(&h->thread, NULL, rc3_worker, h) != 0) {
        pthread_mutex_destroy(&h->state_mtx);
        free(h);
        return NULL;
    }
    h->started = true;
    return h;
}

bool rc3_poll(rc3_handle_t *h, rc3_state_t *out) {
    if (!h || !out) return false;
    pthread_mutex_lock(&h->state_mtx);
    *out = h->latest;
    bool fresh = (h->latest.frame_count != h->last_polled_frame);
    h->last_polled_frame = h->latest.frame_count;
    pthread_mutex_unlock(&h->state_mtx);
    return fresh;
}

void rc3_stop(rc3_handle_t *h) {
    if (!h) return;
    if (h->started) {
        atomic_store(&h->stop_req, true);
        /* A single SIGUSR1 can be lost if it lands just before waitpid() blocks; keep nudging until the worker exits. */
        for (int i = 0; i < 400 && !atomic_load(&h->done); i++) {
            pthread_kill(h->thread, SIGUSR1);
            struct timespec req = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
            nanosleep(&req, NULL);
        }
        if (!atomic_load(&h->done)) {
            /* Worker is stuck; do not hang the caller or free memory it may still touch. */
            pthread_detach(h->thread);
            h->started = false;
            return;
        }
        pthread_join(h->thread, NULL);
        h->started = false;
    }
    pthread_mutex_destroy(&h->state_mtx);
    free(h);
}
