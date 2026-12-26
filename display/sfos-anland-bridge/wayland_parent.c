/*
 * wayland_parent.c - LD_PRELOAD shim for Sailfish OS Lipstick (Qt 5.6.3)
 *
 * Qt 5.6 and Lipstick both consult WAYLAND_DISPLAY. This shim redirects ONLY
 * Lipstick's own wl_display_connect() (checked via program_invocation_short_name
 * == "lipstick") to SFOS_PARENT_WAYLAND_DISPLAY (our sfos-anland-bridge socket)
 * and unsets SFOS_PARENT_WAYLAND_DISPLAY afterwards so child processes forked
 * directly by Lipstick always connect to Lipstick's compositor socket at
 * WAYLAND_DISPLAY (/run/display/wayland-0).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct wl_display;
typedef struct wl_display *(*wl_connect_fn)(const char *name);

static pthread_mutex_t g_parent_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_saved_parent[512];
static int g_parent_resolved = 0;

struct wl_display *wl_display_connect(const char *name) {
    wl_connect_fn real_connect = (wl_connect_fn)dlsym(RTLD_NEXT, "wl_display_connect");
    if (!real_connect) {
        void *h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (h) real_connect = (wl_connect_fn)dlsym(h, "wl_display_connect");
    }
    if (!real_connect) return NULL;

    if (!program_invocation_short_name ||
        strcmp(program_invocation_short_name, "lipstick") != 0) {
        return real_connect(name);
    }

    char target[sizeof(g_saved_parent)];
    target[0] = '\0';
    pthread_mutex_lock(&g_parent_mu);
    if (!g_parent_resolved) {
        const char *parent = getenv("SFOS_PARENT_WAYLAND_DISPLAY");
        if (parent && *parent) {
            strncpy(g_saved_parent, parent, sizeof(g_saved_parent) - 1);
            g_saved_parent[sizeof(g_saved_parent) - 1] = '\0';
        }
        unsetenv("SFOS_PARENT_WAYLAND_DISPLAY");
        g_parent_resolved = 1;
    }
    if (g_saved_parent[0] != '\0') {
        memcpy(target, g_saved_parent, sizeof(target));
    }
    pthread_mutex_unlock(&g_parent_mu);

    if (target[0] != '\0') {
        return real_connect(target);
    }
    return real_connect(name);
}
