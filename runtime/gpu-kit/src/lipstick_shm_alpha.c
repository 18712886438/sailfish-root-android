/*
 * liblipstick-shm-alpha.so - Safe LD_PRELOAD shim for Sailfish OS 5.2
 * Lipstick compositor when child apps render via ANGLE-over-Vulkan (Turnip /
 * PanVK) with MESA_VK_WSI_DEBUG=sw.
 *
 * Mesa's Vulkan Wayland WSI tags ANGLE's alpha-bearing wl_shm swapchain buffers
 * as WL_SHM_FORMAT_XRGB8888 (1) because ANGLE uses VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
 * even though the alpha channel contains real premultiplied alpha from Qt Silica,
 * maliit-server keyboard overlay, and sailfish-browser's transparent Qt chrome
 * layered over Gecko's WebView surface.
 *
 * IMPORTANT ([A-M5]): Pure software wl_shm clients (Cairo RGB24, Pixman x8r8g8b8,
 * GStreamer/SDL software sinks) write 0x00RRGGBB into XRGB8888 buffers expecting
 * opaque alpha. Globally rewriting all XRGB8888 buffers would turn 0x00RRGGBB
 * software clients invisible. We therefore:
 *   1. Track which wl_shm_buffer* instances originate from Wayland clients that
 *      actually loaded libangle-* (checked once per client via wl_client_get_credentials
 *      PID + /proc/<pid>/maps). Non-ANGLE clients ALWAYS retain XRGB8888 (opaque).
 *   2. Even for ANGLE processes, sample pixels inside wl_shm_buffer_begin_access /
 *      end_access and refuse to upgrade if any sampled pixel violates premultiplied
 *      alpha (A == 0 with RGB != 0, i.e. 0x00RRGGBB).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

struct wl_resource;
struct wl_client;
struct wl_shm_buffer;

typedef struct wl_shm_buffer *(*shm_get_fn_t)(struct wl_resource *);
typedef uint32_t (*shm_get_fmt_fn_t)(struct wl_shm_buffer *);
typedef int32_t (*shm_get_dim_fn_t)(struct wl_shm_buffer *);
typedef void *(*shm_get_data_fn_t)(struct wl_shm_buffer *);
typedef void (*shm_access_fn_t)(struct wl_shm_buffer *);
typedef struct wl_client *(*res_get_client_fn_t)(struct wl_resource *);
typedef void (*client_get_cred_fn_t)(struct wl_client *, pid_t *, uid_t *, gid_t *);

#define CLIENT_CACHE_SIZE 64
#define BUFFER_CACHE_SIZE 128

struct ClientAngleEntry {
    struct wl_client *client;
    pid_t pid;
    int is_angle;
};

struct BufferAngleEntry {
    struct wl_shm_buffer *buf;
    int is_angle;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct ClientAngleEntry g_clients[CLIENT_CACHE_SIZE];
static unsigned int g_client_rr = 0;
static struct BufferAngleEntry g_buffers[BUFFER_CACHE_SIZE];
static unsigned int g_buffer_rr = 0;
static int g_enabled = -1;

static shm_get_fn_t g_real_shm_get = NULL;
static shm_get_fmt_fn_t g_real_get_fmt = NULL;
static shm_get_dim_fn_t g_real_get_w = NULL;
static shm_get_dim_fn_t g_real_get_h = NULL;
static shm_get_dim_fn_t g_real_get_stride = NULL;
static shm_get_data_fn_t g_real_get_data = NULL;
static shm_access_fn_t g_real_begin_access = NULL;
static shm_access_fn_t g_real_end_access = NULL;
static res_get_client_fn_t g_real_res_get_client = NULL;
static client_get_cred_fn_t g_real_client_get_cred = NULL;
static int g_syms_resolved = 0;

static void resolve_syms(void) {
    if (__atomic_load_n(&g_syms_resolved, __ATOMIC_ACQUIRE))
        return;
    pthread_mutex_lock(&g_mu);
    if (!g_syms_resolved) {
        g_real_shm_get = (shm_get_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_get");
        g_real_get_fmt = (shm_get_fmt_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_get_format");
        g_real_get_w = (shm_get_dim_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_get_width");
        g_real_get_h = (shm_get_dim_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_get_height");
        g_real_get_stride = (shm_get_dim_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_get_stride");
        g_real_get_data = (shm_get_data_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_get_data");
        g_real_begin_access = (shm_access_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_begin_access");
        g_real_end_access = (shm_access_fn_t)dlsym(RTLD_NEXT, "wl_shm_buffer_end_access");
        g_real_res_get_client = (res_get_client_fn_t)dlsym(RTLD_NEXT, "wl_resource_get_client");
        g_real_client_get_cred = (client_get_cred_fn_t)dlsym(RTLD_NEXT, "wl_client_get_credentials");
        const char *env = getenv("SFOS_SHM_ALPHA_FIX");
        g_enabled = (!env || env[0] != '0') ? 1 : 0;
        __atomic_store_n(&g_syms_resolved, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_mu);
}

static int probe_pid_uses_angle(pid_t pid) {
    if (pid <= 0)
        return 0;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)pid);
    FILE *fp = fopen(path, "r");
    if (!fp)
        return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "libangle-gles.so") || strstr(line, "libangle-wayland.so") ||
            strstr(line, "libangle-egl.so")) {
            found = 1;
            break;
        }
    }
    fclose(fp);
    return found;
}

static int lookup_or_probe_client(struct wl_client *client, pid_t pid) {
    if (!client || pid <= 0)
        return 0;
    pthread_mutex_lock(&g_mu);
    for (unsigned int i = 0; i < CLIENT_CACHE_SIZE; ++i) {
        if (g_clients[i].client == client && g_clients[i].pid == pid) {
            int res = g_clients[i].is_angle;
            pthread_mutex_unlock(&g_mu);
            return res;
        }
    }
    pthread_mutex_unlock(&g_mu);

    int is_angle = probe_pid_uses_angle(pid);

    pthread_mutex_lock(&g_mu);
    unsigned int idx = (g_client_rr++) % CLIENT_CACHE_SIZE;
    g_clients[idx].client = client;
    g_clients[idx].pid = pid;
    g_clients[idx].is_angle = is_angle;
    pthread_mutex_unlock(&g_mu);
    return is_angle;
}

static void record_buffer_origin(struct wl_shm_buffer *buf, int is_angle) {
    if (!buf)
        return;
    pthread_mutex_lock(&g_mu);
    for (unsigned int i = 0; i < BUFFER_CACHE_SIZE; ++i) {
        if (g_buffers[i].buf == buf) {
            g_buffers[i].is_angle = is_angle;
            pthread_mutex_unlock(&g_mu);
            return;
        }
    }
    unsigned int idx = (g_buffer_rr++) % BUFFER_CACHE_SIZE;
    g_buffers[idx].buf = buf;
    g_buffers[idx].is_angle = is_angle;
    pthread_mutex_unlock(&g_mu);
}

static int is_known_angle_buffer(struct wl_shm_buffer *buf) {
    if (!buf)
        return 0;
    int res = 0;
    pthread_mutex_lock(&g_mu);
    for (unsigned int i = 0; i < BUFFER_CACHE_SIZE; ++i) {
        if (g_buffers[i].buf == buf) {
            res = g_buffers[i].is_angle;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return res;
}

static int buffer_has_unpremultiplied_0rgb(struct wl_shm_buffer *buf) {
    if (!g_real_get_w || !g_real_get_h || !g_real_get_stride ||
        !g_real_get_data || !g_real_begin_access || !g_real_end_access)
        return 0;
    int32_t w = g_real_get_w(buf);
    int32_t h = g_real_get_h(buf);
    int32_t stride = g_real_get_stride(buf);
    if (w <= 0 || h <= 0 || stride < w * 4)
        return 0;

    int found_0rgb = 0;
    g_real_begin_access(buf);
    const uint8_t *base = (const uint8_t *)g_real_get_data(buf);
    if (base) {
        int32_t step_y = h > 16 ? (h / 16) : 1;
        int32_t step_x = w > 16 ? (w / 16) : 1;
        for (int32_t y = 0; y < h && !found_0rgb; y += step_y) {
            const uint32_t *row = (const uint32_t *)(base + (size_t)y * (size_t)stride);
            for (int32_t x = 0; x < w; x += step_x) {
                uint32_t px = row[x];
                if ((px >> 24) == 0u && (px & 0x00ffffffu) != 0u) {
                    found_0rgb = 1;
                    break;
                }
            }
        }
    }
    g_real_end_access(buf);
    return found_0rgb;
}

struct wl_shm_buffer *wl_shm_buffer_get(struct wl_resource *resource) {
    resolve_syms();
    if (!g_real_shm_get || !resource)
        return NULL;
    struct wl_shm_buffer *buf = g_real_shm_get(resource);
    if (buf && g_enabled > 0 && g_real_res_get_client && g_real_client_get_cred) {
        struct wl_client *client = g_real_res_get_client(resource);
        pid_t pid = 0;
        uid_t uid = 0;
        gid_t gid = 0;
        if (client) {
            g_real_client_get_cred(client, &pid, &uid, &gid);
            int is_angle = lookup_or_probe_client(client, pid);
            record_buffer_origin(buf, is_angle);
        }
    }
    return buf;
}

uint32_t wl_shm_buffer_get_format(struct wl_shm_buffer *buffer) {
    resolve_syms();
    uint32_t fmt = g_real_get_fmt ? g_real_get_fmt(buffer) : 0u;
    if (g_enabled > 0 && fmt == 1u && is_known_angle_buffer(buffer) &&
        !buffer_has_unpremultiplied_0rgb(buffer)) {
        return 0u; /* WL_SHM_FORMAT_XRGB8888 -> WL_SHM_FORMAT_ARGB8888 */
    }
    return fmt;
}
