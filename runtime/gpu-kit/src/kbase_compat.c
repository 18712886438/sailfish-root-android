/*
 * libsfoskbase.so - Mali kbase userspace compatibility shim for PanVK on
 * MediaTek / ARM Valhall v10+ (/dev/mali0) in Sailfish OS 5.2 Droidspaces.
 *
 * Adapted from zixing131/sailfish-arm64-apk (kbase_compat.c):
 *   1. Verifies fd S_ISCHR + st_rdev matches /dev/mali0 before intercepting
 *      any ioctl or mmap so non-Mali fds never trigger false interception.
 *   2. Calls KBASE_IOCTL_MEM_EXEC_INIT (nr=38) before KBASE_IOCTL_MEM_JIT_INIT (nr=14)
 *      so 5.10 kbase reserves the executable VA zone instead of returning EPERM.
 *   3. Retries 24-byte KBASE_IOCTL_CS_TILER_HEAP_INIT (nr=48, kbase 1.13+) with
 *      the 16-byte layout on ENOTTY (MT6895/Dimensity CSF 1.18 compat).
 *   4. Reads hardware scoreboard_slot_count from CS_GET_GLB_IFACE (nr=51); on
 *      Valhall v10 GPUs with 8 scoreboards (G610/G710), clamps 16-bit 0xffff
 *      wait_mask in CSF ring WAIT/FLUSH_CACHE2 instructions to (1<<sb_slots)-1
 *      before CS_INSERT advances, purging unmapped/closed rings via interposed
 *      munmap() and close().
 *   5. Accelerates >=1 MiB WSI readback copies on non-IO-coherent Mali GPUs via
 *      a 6-thread work-stealing memcpy pool, gated on g_kbase_active and reset
 *      across fork() via pthread_atfork() for fork-without-exec Sailfish boosters.
 */
#undef _FORTIFY_SOURCE
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef int (*ioctl_fn_t)(int, unsigned long, ...);
typedef int (*close_fn_t)(int);
typedef void *(*mmap_fn_t)(void *, size_t, int, int, int, off_t);
typedef void *(*mmap64_fn_t)(void *, size_t, int, int, int, int64_t);
typedef int (*munmap_fn_t)(void *, size_t);
typedef int (*mutex_init_fn_t)(pthread_mutex_t *, const pthread_mutexattr_t *);
typedef int (*mutex_destroy_fn_t)(pthread_mutex_t *);
typedef int (*mutex_unlock_fn_t)(pthread_mutex_t *);

#define KBASE_IOCTL_TYPE            0x80u
#define KBASE_NR_MEM_JIT_INIT       14u
#define KBASE_NR_CS_QUEUE_REGISTER  36u
#define KBASE_NR_CS_QUEUE_KICK      37u
#define KBASE_NR_MEM_EXEC_INIT      38u
#define KBASE_NR_CS_QUEUE_BIND      39u
#define KBASE_NR_CS_QUEUE_TERMINATE 41u
#define KBASE_NR_CS_TILER_HEAP_INIT 48u
#define KBASE_NR_CS_GET_GLB_IFACE   51u

#define KBASE_EXEC_ZONE_PAGES       (1ULL << 20)

#define CS_OP_WAIT                  0x03u
#define CS_OP_FLUSH_CACHE2          0x24u
#define CS_OP_ERROR_BARRIER         0x2fu

#define MAX_RINGS                   64
#define MAX_CSF_LOCKS               16
#define MAX_EXEC_FDS                32

struct RingEntry {
    int fd;
    uint64_t va;
    uint32_t size;
    uint64_t bind_handle;
    void *io_base;
    size_t io_size;
    volatile const uint64_t *input_page;
};

struct ExecFdEntry {
    int fd;
    int done;
};

static volatile int g_spin = 0;
static struct RingEntry g_rings[MAX_RINGS];
static int g_ring_count = 0;
static struct ExecFdEntry g_exec_fds[MAX_EXEC_FDS];
static int g_exec_fds_inited = 0;
static pthread_mutex_t *g_csf_locks[MAX_CSF_LOCKS];
static pthread_mutex_t *g_csf_lock0 = NULL;
static volatile int g_csf_lock_count = 0;
static volatile uint32_t g_sb_mask = 0xffffu;
static volatile int g_kbase_active = 0;

static dev_t g_mali_rdev = 0;
static volatile int g_has_mali_rdev = 0;

static _Thread_local int g_expect_csf_lock = 0;
static _Thread_local uint64_t g_expect_csf_deadline_ns = 0;

static inline void spin_lock(void) {
    while (__atomic_test_and_set(&g_spin, __ATOMIC_ACQUIRE)) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
}

static inline void spin_unlock(void) {
    __atomic_clear(&g_spin, __ATOMIC_RELEASE);
}

static uint64_t kb_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void ensure_exec_fds_init_locked(void) {
    if (!g_exec_fds_inited) {
        for (int i = 0; i < MAX_EXEC_FDS; ++i) {
            g_exec_fds[i].fd = -1;
            g_exec_fds[i].done = 0;
        }
        g_exec_fds_inited = 1;
    }
}

static int is_mali_fd(int fd) {
    if (fd < 0)
        return 0;
    if (!__atomic_load_n(&g_has_mali_rdev, __ATOMIC_ACQUIRE)) {
        struct stat mst;
        if (stat("/dev/mali0", &mst) != 0 || !S_ISCHR(mst.st_mode))
            return 0;
        spin_lock();
        g_mali_rdev = mst.st_rdev;
        __atomic_store_n(&g_has_mali_rdev, 1, __ATOMIC_RELEASE);
        spin_unlock();
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode))
        return 0;
    return st.st_rdev == g_mali_rdev;
}

static ioctl_fn_t get_real_ioctl(void) {
    static ioctl_fn_t fn = NULL;
    if (!fn) fn = (ioctl_fn_t)dlsym(RTLD_NEXT, "ioctl");
    return fn;
}

static void record_exec_done(int fd, int done) {
    if (fd < 0) return;
    spin_lock();
    ensure_exec_fds_init_locked();
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        if (g_exec_fds[i].fd == fd) {
            g_exec_fds[i].done = done;
            spin_unlock();
            return;
        }
    }
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        if (g_exec_fds[i].fd < 0) {
            g_exec_fds[i].fd = fd;
            g_exec_fds[i].done = done;
            break;
        }
    }
    spin_unlock();
}

static int consume_exec_done(int fd) {
    if (fd < 0) return 0;
    int was_done = 0;
    spin_lock();
    ensure_exec_fds_init_locked();
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        if (g_exec_fds[i].fd == fd) {
            was_done = g_exec_fds[i].done;
            g_exec_fds[i].done = 0;
            break;
        }
    }
    spin_unlock();
    return was_done;
}

static void register_csf_lock(pthread_mutex_t *mu) {
    if (!mu) return;
    spin_lock();
    for (int i = 0; i < g_csf_lock_count; ++i) {
        if (g_csf_locks[i] == mu) {
            spin_unlock();
            return;
        }
    }
    if (g_csf_lock_count < MAX_CSF_LOCKS) {
        __atomic_store_n(&g_csf_locks[g_csf_lock_count], mu, __ATOMIC_RELEASE);
        int next = g_csf_lock_count + 1;
        __atomic_store_n(&g_csf_lock_count, next, __ATOMIC_RELEASE);
        if (next == 1) __atomic_store_n(&g_csf_lock0, mu, __ATOMIC_RELEASE);
    }
    spin_unlock();
}

static void unregister_csf_lock(pthread_mutex_t *mu) {
    if (!mu || __atomic_load_n(&g_csf_lock_count, __ATOMIC_RELAXED) == 0) return;
    spin_lock();
    for (int i = 0; i < g_csf_lock_count; ++i) {
        if (g_csf_locks[i] == mu) {
            pthread_mutex_t *last = g_csf_locks[g_csf_lock_count - 1];
            __atomic_store_n(&g_csf_locks[i], last, __ATOMIC_RELEASE);
            int next = g_csf_lock_count - 1;
            __atomic_store_n(&g_csf_lock_count, next, __ATOMIC_RELEASE);
            __atomic_store_n(&g_csf_lock0, next > 0 ? g_csf_locks[0] : NULL, __ATOMIC_RELEASE);
            break;
        }
    }
    spin_unlock();
}

static inline int is_csf_lock(pthread_mutex_t *mu) {
    pthread_mutex_t *l0 = __atomic_load_n(&g_csf_lock0, __ATOMIC_RELAXED);
    if (__builtin_expect(mu == l0 && l0 != NULL, 0)) return 1;
    int n = __atomic_load_n(&g_csf_lock_count, __ATOMIC_ACQUIRE);
    if (__builtin_expect(n <= 1, 1)) return 0;
    for (int i = 1; i < n; ++i) {
        if (__builtin_expect(__atomic_load_n(&g_csf_locks[i], __ATOMIC_RELAXED) == mu, 0)) return 1;
    }
    return 0;
}

static void register_ring(int fd, uint64_t va, uint32_t size) {
    if (fd < 0 || !va || !size) return;
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].va == va) {
            g_rings[i].fd = fd;
            g_rings[i].size = size;
            g_rings[i].bind_handle = 0;
            g_rings[i].io_base = NULL;
            g_rings[i].io_size = 0;
            g_rings[i].input_page = NULL;
            spin_unlock();
            return;
        }
    }
    if (g_ring_count < MAX_RINGS) {
        g_rings[g_ring_count].fd = fd;
        g_rings[g_ring_count].va = va;
        g_rings[g_ring_count].size = size;
        g_rings[g_ring_count].bind_handle = 0;
        g_rings[g_ring_count].io_base = NULL;
        g_rings[g_ring_count].io_size = 0;
        g_rings[g_ring_count].input_page = NULL;
        __atomic_store_n(&g_ring_count, g_ring_count + 1, __ATOMIC_RELEASE);
    }
    spin_unlock();
}

static void set_ring_bind_handle(int fd, uint64_t va, uint64_t handle) {
    if (fd < 0 || !va || !handle) return;
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].fd == fd && g_rings[i].va == va) {
            g_rings[i].bind_handle = handle;
            break;
        }
    }
    spin_unlock();
}

static void attach_ring_io(int fd, uint64_t handle, void *io_base, size_t io_size) {
    if (fd < 0 || !handle || !io_base || io_base == MAP_FAILED || io_size < 2u * 4096u)
        return;
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].fd == fd && g_rings[i].bind_handle == handle) {
            g_rings[i].io_base = io_base;
            g_rings[i].io_size = io_size;
            g_rings[i].input_page = (volatile const uint64_t *)((const uint8_t *)io_base + 4096);
            g_rings[i].bind_handle = 0;
            break;
        }
    }
    spin_unlock();
}

static void unregister_ring(int fd, uint64_t va) {
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        if (g_rings[i].va == va && (fd < 0 || g_rings[i].fd == fd)) {
            int next = g_ring_count - 1;
            g_rings[i] = g_rings[next];
            __atomic_store_n(&g_ring_count, next, __ATOMIC_RELEASE);
            break;
        }
    }
    spin_unlock();
}

static inline int ranges_overlap(uintptr_t a0, uintptr_t a1, uintptr_t b0, uintptr_t b1) {
    return a0 < b1 && b0 < a1;
}

static void purge_rings_for_munmap(void *addr, size_t len) {
    if (!addr || len == 0) return;
    uintptr_t u0 = (uintptr_t)addr;
    uintptr_t u1 = (UINTPTR_MAX - u0 < len) ? UINTPTR_MAX : (u0 + len);
    spin_lock();
    int i = 0;
    while (i < g_ring_count) {
        struct RingEntry *re = &g_rings[i];
        uintptr_t r0 = (uintptr_t)re->va;
        uintptr_t r1 = (UINTPTR_MAX - r0 < re->size) ? UINTPTR_MAX : (r0 + re->size);
        if (ranges_overlap(u0, u1, r0, r1)) {
            int next = g_ring_count - 1;
            g_rings[i] = g_rings[next];
            __atomic_store_n(&g_ring_count, next, __ATOMIC_RELEASE);
            continue;
        }
        if (re->io_base && re->io_size > 0) {
            uintptr_t io0 = (uintptr_t)re->io_base;
            uintptr_t io1 = (UINTPTR_MAX - io0 < re->io_size) ? UINTPTR_MAX : (io0 + re->io_size);
            if (ranges_overlap(u0, u1, io0, io1)) {
                re->io_base = NULL;
                re->io_size = 0;
                re->input_page = NULL;
            }
        }
        ++i;
    }
    spin_unlock();
}

static void patch_ring_incremental(const struct RingEntry *re, uint32_t valid_mask) {
    if (!re->va || re->size < 8 || valid_mask >= 0xffffu) return;
    const uint64_t clear_bits = ((uint64_t)(~valid_mask & 0xffffu)) << 16;
    volatile uint64_t *ins = (volatile uint64_t *)(uintptr_t)re->va;
    const size_t n = re->size / 8u;
    const size_t mask = n - 1u;
    const int pow2 = (n & mask) == 0;
    int patched = 0;

    if (re->input_page) {
        const uint64_t cur_insert = re->input_page[0];
        const size_t start = (size_t)((cur_insert / 8u) % n);
        const size_t limit = n < 2048u ? n : 2048u;
        int zeros = 0;
        for (size_t k = 0; k < limit; ++k) {
            const size_t idx = pow2 ? ((start + k) & mask) : ((start + k) % n);
            const uint64_t w = ins[idx];
            if (w == 0) {
                if (++zeros >= 4) break;
                continue;
            }
            zeros = 0;
            const unsigned op = (unsigned)(w >> 56);
            if ((op == CS_OP_WAIT || op == CS_OP_FLUSH_CACHE2) && (w & clear_bits)) {
                ins[idx] = w & ~clear_bits;
                patched = 1;
            } else if (op == CS_OP_ERROR_BARRIER) {
                break;
            }
        }
    } else {
        for (size_t i = 0; i < n; ++i) {
            const uint64_t w = ins[i];
            const unsigned op = (unsigned)(w >> 56);
            if ((op == CS_OP_WAIT || op == CS_OP_FLUSH_CACHE2) && (w & clear_bits)) {
                ins[i] = w & ~clear_bits;
                patched = 1;
            }
        }
    }
    if (patched) __sync_synchronize();
}

static void patch_all_rings(uint32_t valid_mask) {
    if (valid_mask >= 0xffffu) return;
    /* Hold spin_lock across patching so concurrent munmap()/close() waits before
     * unmapping any active ring VA or input_page. */
    spin_lock();
    for (int i = 0; i < g_ring_count; ++i) {
        patch_ring_incremental(&g_rings[i], valid_mask);
    }
    spin_unlock();
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    static mmap_fn_t real_mmap = NULL;
    if (!real_mmap) real_mmap = (mmap_fn_t)dlsym(RTLD_NEXT, "mmap");
    void *p = real_mmap ? real_mmap(addr, len, prot, flags, fd, off) : MAP_FAILED;
    if (p != MAP_FAILED && fd >= 0 && len == 3u * 4096u && off > 0 &&
        __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED) < 0xffffu && is_mali_fd(fd)) {
        attach_ring_io(fd, (uint64_t)off, p, len);
    }
    return p;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    static mmap64_fn_t real_mmap64 = NULL;
    if (!real_mmap64) real_mmap64 = (mmap64_fn_t)dlsym(RTLD_NEXT, "mmap64");
    void *p = real_mmap64 ? real_mmap64(addr, len, prot, flags, fd, off) : MAP_FAILED;
    if (p != MAP_FAILED && fd >= 0 && len == 3u * 4096u && off > 0 &&
        __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED) < 0xffffu && is_mali_fd(fd)) {
        attach_ring_io(fd, (uint64_t)off, p, len);
    }
    return p;
}

int munmap(void *addr, size_t len) {
    static munmap_fn_t real_munmap = NULL;
    if (!real_munmap) real_munmap = (munmap_fn_t)dlsym(RTLD_NEXT, "munmap");
    if (__builtin_expect(__atomic_load_n(&g_kbase_active, __ATOMIC_RELAXED) != 0 &&
                         __atomic_load_n(&g_ring_count, __ATOMIC_RELAXED) > 0, 0)) {
        purge_rings_for_munmap(addr, len);
    }
    return real_munmap ? real_munmap(addr, len) : -1;
}

int pthread_mutex_init(pthread_mutex_t *mu, const pthread_mutexattr_t *attr) {
    static mutex_init_fn_t real_init = NULL;
    if (!real_init) real_init = (mutex_init_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_init");
    int expect = g_expect_csf_lock;
    uint64_t deadline = g_expect_csf_deadline_ns;
    if (__builtin_expect(expect != 0, 0)) {
        g_expect_csf_lock = 0;
        g_expect_csf_deadline_ns = 0;
    }
    int r = real_init ? real_init(mu, attr) : ENOSYS;
    if (r == 0 && __builtin_expect(expect != 0, 0)) {
        uint64_t now = kb_now_ns();
        if (deadline == 0 || (now > 0 && now <= deadline)) {
            Dl_info dli;
            if (dladdr(__builtin_return_address(0), &dli) && dli.dli_fname &&
                (strstr(dli.dli_fname, "panfrost") || strstr(dli.dli_fname, "vulkan"))) {
                register_csf_lock(mu);
            }
        }
    }
    return r;
}

int pthread_mutex_destroy(pthread_mutex_t *mu) {
    static mutex_destroy_fn_t real_destroy = NULL;
    if (!real_destroy) real_destroy = (mutex_destroy_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_destroy");
    if (__builtin_expect(__atomic_load_n(&g_csf_lock_count, __ATOMIC_RELAXED) != 0, 0)) {
        unregister_csf_lock(mu);
    }
    return real_destroy ? real_destroy(mu) : ENOSYS;
}

#define KB_COPY_WORKERS 5
#define KB_COPY_STRIPE  (64u * 1024u)

typedef void *(*kb_memcpy_fn_t)(void *, const void *, size_t);
static kb_memcpy_fn_t g_real_memcpy = NULL;
static mutex_unlock_fn_t g_real_mutex_unlock = NULL;

struct KbParCopy {
    pthread_t threads[KB_COPY_WORKERS];
    pthread_mutex_t call_mu;
    pthread_mutex_t mu;
    pthread_cond_t go;
    pthread_cond_t done;
    pid_t pid;
    int started;
    int initialized;
    unsigned int gen;
    int remaining;
    unsigned char *dst;
    const unsigned char *src;
    size_t total;
    size_t cursor;
};

static struct KbParCopy g_kb_copy = {
    .call_mu = PTHREAD_MUTEX_INITIALIZER,
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .go = PTHREAD_COND_INITIALIZER,
    .done = PTHREAD_COND_INITIALIZER,
};

static _Thread_local int g_in_kb_copy = 0;
static _Thread_local int g_in_resolve = 0;

static void kb_atfork_child(void) {
    /* Reset all locks, rings, fd tables, and condvars/mutexes in child after fork()
     * so neither fork-before-exec nor fork-without-exec Sailfish boosters can ever
     * deadlock on an inherited spinlock/mutex or corrupt futex waiter counts. */
    __atomic_clear(&g_spin, __ATOMIC_RELAXED);
    g_ring_count = 0;
    memset(g_rings, 0, sizeof(g_rings));
    for (int i = 0; i < MAX_EXEC_FDS; ++i) {
        g_exec_fds[i].fd = -1;
        g_exec_fds[i].done = 0;
    }
    g_exec_fds_inited = 1;
    g_csf_lock_count = 0;
    g_csf_lock0 = NULL;
    memset(g_csf_locks, 0, sizeof(g_csf_locks));
    g_expect_csf_lock = 0;
    g_expect_csf_deadline_ns = 0;
    g_kbase_active = 0;
    g_in_kb_copy = 0;
    g_in_resolve = 0;

    memset(&g_kb_copy, 0, sizeof(g_kb_copy));
    g_kb_copy.call_mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    g_kb_copy.mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    g_kb_copy.go = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    g_kb_copy.done = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
}

__attribute__((constructor)) static void kbase_compat_init(void) {
    spin_lock();
    ensure_exec_fds_init_locked();
    spin_unlock();
    pthread_atfork(NULL, NULL, kb_atfork_child);
}

static void *kb_memcpy_fallback(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void kb_copy_run(unsigned char *d, const unsigned char *s, size_t total) {
    kb_memcpy_fn_t fn = g_real_memcpy;
    for (;;) {
        size_t begin = __atomic_fetch_add(&g_kb_copy.cursor, KB_COPY_STRIPE, __ATOMIC_RELAXED);
        if (begin >= total) break;
        size_t len = (total - begin < KB_COPY_STRIPE) ? (total - begin) : KB_COPY_STRIPE;
        fn(d + begin, s + begin, len);
    }
}

static void *kb_copy_worker(void *arg) {
    (void)arg;
    unsigned int seen = 0;
    pthread_mutex_lock(&g_kb_copy.mu);
    for (;;) {
        while (g_kb_copy.gen == seen) pthread_cond_wait(&g_kb_copy.go, &g_kb_copy.mu);
        seen = g_kb_copy.gen;
        unsigned char *d = g_kb_copy.dst;
        const unsigned char *s = g_kb_copy.src;
        size_t total = g_kb_copy.total;
        g_real_mutex_unlock(&g_kb_copy.mu);
        kb_copy_run(d, s, total);
        pthread_mutex_lock(&g_kb_copy.mu);
        if (--g_kb_copy.remaining == 0) pthread_cond_signal(&g_kb_copy.done);
    }
    return NULL;
}

static void kb_copy_ensure_started(void) {
    pid_t cur = getpid();
    if (__builtin_expect(g_kb_copy.initialized && g_kb_copy.pid == cur, 1)) return;
    pthread_mutex_lock(&g_kb_copy.mu);
    if (!g_kb_copy.initialized || g_kb_copy.pid != cur) {
        g_kb_copy.pid = cur;
        g_kb_copy.started = 0;
        g_kb_copy.gen = 0;
        g_kb_copy.remaining = 0;
        pthread_attr_t attr;
        int has_attr = (pthread_attr_init(&attr) == 0);
        if (has_attr) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        for (int i = 0; i < KB_COPY_WORKERS; ++i) {
            if (pthread_create(&g_kb_copy.threads[i], has_attr ? &attr : NULL, kb_copy_worker, NULL) == 0)
                g_kb_copy.started++;
            else
                break;
        }
        if (has_attr) pthread_attr_destroy(&attr);
        g_kb_copy.initialized = 1;
    }
    g_real_mutex_unlock(&g_kb_copy.mu);
}

void *memcpy(void *dst, const void *src, size_t n) {
    if (__builtin_expect(!g_real_memcpy, 0)) {
        if (g_in_resolve) return kb_memcpy_fallback(dst, src, n);
        g_in_resolve = 1;
        g_real_memcpy = (kb_memcpy_fn_t)dlsym(RTLD_NEXT, "memcpy");
        g_real_mutex_unlock = (mutex_unlock_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_unlock");
        g_in_resolve = 0;
        if (!g_real_memcpy) return kb_memcpy_fallback(dst, src, n);
    }
    if (__builtin_expect(n >= (1u << 20) &&
                         __atomic_load_n(&g_kbase_active, __ATOMIC_RELAXED) != 0 &&
                         !g_in_kb_copy && g_real_mutex_unlock != NULL, 0)) {
        unsigned char *d = (unsigned char *)dst;
        const unsigned char *s = (const unsigned char *)src;
        if (d + n <= s || s + n <= d) {
            g_in_kb_copy = 1;
            if (pthread_mutex_trylock(&g_kb_copy.call_mu) == 0) {
                kb_copy_ensure_started();
                if (g_kb_copy.started > 0) {
                    pthread_mutex_lock(&g_kb_copy.mu);
                    g_kb_copy.dst = d;
                    g_kb_copy.src = s;
                    g_kb_copy.total = n;
                    __atomic_store_n(&g_kb_copy.cursor, 0, __ATOMIC_RELAXED);
                    g_kb_copy.remaining = g_kb_copy.started;
                    g_kb_copy.gen++;
                    pthread_cond_broadcast(&g_kb_copy.go);
                    g_real_mutex_unlock(&g_kb_copy.mu);
                    kb_copy_run(d, s, n);
                    pthread_mutex_lock(&g_kb_copy.mu);
                    while (g_kb_copy.remaining > 0) pthread_cond_wait(&g_kb_copy.done, &g_kb_copy.mu);
                    g_real_mutex_unlock(&g_kb_copy.mu);
                } else {
                    g_real_memcpy(dst, src, n);
                }
                g_real_mutex_unlock(&g_kb_copy.call_mu);
            } else {
                g_real_memcpy(dst, src, n);
            }
            g_in_kb_copy = 0;
            return dst;
        }
    }
    return g_real_memcpy(dst, src, n);
}

int pthread_mutex_unlock(pthread_mutex_t *mu) {
    static mutex_unlock_fn_t real_unlock = NULL;
    if (!real_unlock) real_unlock = (mutex_unlock_fn_t)dlsym(RTLD_NEXT, "pthread_mutex_unlock");
    uint32_t sb_mask = __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED);
    if (__builtin_expect(sb_mask < 0xffffu && is_csf_lock(mu), 0)) {
        patch_all_rings(sb_mask);
    }
    return real_unlock ? real_unlock(mu) : ENOSYS;
}

int close(int fd) {
    static close_fn_t real_close = NULL;
    if (!real_close) real_close = (close_fn_t)dlsym(RTLD_NEXT, "close");
    if (fd >= 0 && __atomic_load_n(&g_kbase_active, __ATOMIC_RELAXED) != 0) {
        g_expect_csf_lock = 0;
        g_expect_csf_deadline_ns = 0;
        spin_lock();
        ensure_exec_fds_init_locked();
        for (int i = 0; i < MAX_EXEC_FDS; ++i) {
            if (g_exec_fds[i].fd == fd) {
                g_exec_fds[i].fd = -1;
                g_exec_fds[i].done = 0;
            }
        }
        int r = 0;
        while (r < g_ring_count) {
            if (g_rings[r].fd == fd) {
                int next = g_ring_count - 1;
                g_rings[r] = g_rings[next];
                __atomic_store_n(&g_ring_count, next, __ATOMIC_RELEASE);
                continue;
            }
            ++r;
        }
        spin_unlock();
    }
    return real_close ? real_close(fd) : -1;
}

int ioctl(int fd, unsigned long req, ...) {
    ioctl_fn_t real_ioctl = get_real_ioctl();
    if (!real_ioctl) {
        errno = ENOSYS;
        return -1;
    }

    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    const unsigned type = (unsigned)((req >> 8) & 0xffu);
    if (type != KBASE_IOCTL_TYPE || !is_mali_fd(fd)) {
        return real_ioctl(fd, req, arg);
    }

    g_expect_csf_lock = 0;
    g_expect_csf_deadline_ns = 0;
    __atomic_store_n(&g_kbase_active, 1, __ATOMIC_RELAXED);
    const unsigned nr = (unsigned)(req & 0xffu);
    const unsigned sz = (unsigned)((req >> 16) & 0x3fffu);

    if (nr == KBASE_NR_MEM_JIT_INIT && arg) {
        uint64_t exec_pages = KBASE_EXEC_ZONE_PAGES;
        unsigned long exec_req = _IOW(KBASE_IOCTL_TYPE, KBASE_NR_MEM_EXEC_INIT, uint64_t);
        if (real_ioctl(fd, exec_req, &exec_pages) == 0) {
            record_exec_done(fd, 1);
        }
        return real_ioctl(fd, req, arg);
    }
    if (nr == KBASE_NR_MEM_EXEC_INIT && consume_exec_done(fd)) {
        return 0;
    }

    if (nr == KBASE_NR_CS_QUEUE_REGISTER && arg && sz >= 12) {
        uint64_t va = 0;
        uint32_t bsz = 0;
        memcpy(&va, arg, sizeof(va));
        memcpy(&bsz, (const char *)arg + 8, sizeof(bsz));
        int r = real_ioctl(fd, req, arg);
        if (r == 0) register_ring(fd, va, bsz);
        return r;
    }
    if (nr == KBASE_NR_CS_QUEUE_BIND && arg && sz >= 8) {
        uint64_t va = 0;
        memcpy(&va, arg, sizeof(va));
        int r = real_ioctl(fd, req, arg);
        if (r == 0) {
            uint64_t mmap_handle = 0;
            memcpy(&mmap_handle, arg, sizeof(mmap_handle));
            set_ring_bind_handle(fd, va, mmap_handle);
        }
        return r;
    }
    if (nr == KBASE_NR_CS_QUEUE_TERMINATE && arg && sz >= 8) {
        uint64_t va = 0;
        memcpy(&va, arg, sizeof(va));
        unregister_ring(fd, va);
        return real_ioctl(fd, req, arg);
    }
    if (nr == KBASE_NR_CS_QUEUE_KICK && arg && sz >= 8) {
        if (__builtin_expect(__atomic_load_n(&g_csf_lock_count, __ATOMIC_RELAXED) == 0, 0)) {
            uint32_t sb_mask = __atomic_load_n(&g_sb_mask, __ATOMIC_RELAXED);
            if (sb_mask < 0xffffu) patch_all_rings(sb_mask);
        }
        return real_ioctl(fd, req, arg);
    }

    if (nr == KBASE_NR_CS_GET_GLB_IFACE && arg && sz >= 24) {
        uint32_t max_streams = 0;
        uint64_t streams_ptr = 0;
        memcpy(&max_streams, (const char *)arg + 4, sizeof(max_streams));
        memcpy(&streams_ptr, (const char *)arg + 16, sizeof(streams_ptr));
        int r = real_ioctl(fd, req, arg);
        if (r == 0 && max_streams > 0 && streams_ptr != 0) {
            uint32_t total_streams = 0;
            memcpy(&total_streams, (const char *)arg + 16, sizeof(total_streams));
            if (total_streams > 0) {
                uint32_t cs_features = 0;
                memcpy(&cs_features, (const void *)(uintptr_t)streams_ptr, sizeof(cs_features));
                uint32_t sb_slots = (cs_features >> 8) & 0xffu;
                if (sb_slots > 0 && sb_slots < 16) {
                    __atomic_store_n(&g_sb_mask, (1u << sb_slots) - 1u, __ATOMIC_RELEASE);
                    g_expect_csf_deadline_ns = kb_now_ns() + 100000000ULL;
                    g_expect_csf_lock = 1;
                }
            }
        }
        return r;
    }

    int r = real_ioctl(fd, req, arg);
    if (r < 0 && errno == ENOTTY && nr == KBASE_NR_CS_TILER_HEAP_INIT && sz == 24) {
        unsigned long req16 = (req & ~(0x3fffUL << 16)) | (16UL << 16);
        return real_ioctl(fd, req16, arg);
    }
    return r;
}
