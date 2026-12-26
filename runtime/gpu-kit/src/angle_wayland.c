/*
 * libangle-wayland.so - ANGLE Vulkan-on-Wayland EGL wrapper for Sailfish OS 5.2
 * (Qt 5.6.3 Silica, maliit-server, Gecko 115 EmbedLite / WebRender).
 *
 * Adapted from zixing131/sailfish-arm64-apk (angle-wayland.c) for Droidspaces
 * Root containers with real setgid Sailfish boosters/sailjail (AT_SECURE=1).
 *
 * Key behaviors:
 *   1. Routes Qt 5.6 eglGetDisplay(wl_display) and Gecko dlopen("libEGL.so")
 *      through ANGLE's Vulkan-on-Wayland platform display so Qt and Gecko share
 *      the exact same EGLDisplay.
 *   2. Resolves libangle-egl.so via absolute path /opt/sfos-gpu/angle/lib/libangle-egl.so
 *      first so AT_SECURE=1 (setgid sailjail / booster-*) always succeeds.
 *   3. Seeds safe Vulkan/Wayland WSI defaults (ANGLE_DEFAULT_PLATFORM=vulkan,
 *      MESA_VK_WSI_DEBUG=sw[,linear], MESA_VK_WSI_PRESENT_MODE=mailbox) via
 *      setenv(..., 0) if unset, so manual CLI launches work identically to systemd.
 *   4. Upgrades GLES 2.0 requests to GLES 3.0 with fallback to original attribs
 *      (dynamically allocating arbitrary attrib_list lengths without truncation).
 *   5. Pairs thread-local non-WebGL GLES 3.0 contexts (Gecko RenderThread
 *      SingletonGL + offscreen WebRender GLContext with share=NULL) into the same
 *      EGL share group under g_share_mu without TOCTOU, cleaning up slots on
 *      eglDestroyContext, eglTerminate, and thread exit (TLS destructor).
 *   6. Filters EGL_ANGLE_* client extensions from eglQueryString(EGL_NO_DISPLAY,
 *      EGL_EXTENSIONS) so Gecko 115 takes the Linux Wayland GLES 3 path rather
 *      than Windows D3D11 ANGLE codepaths.
 *   7. Disables ANGLE internal swap-interval FIFO wait (Lipstick wl_surface_frame
 *      owns VSync) and never sleeps in eglSwapBuffers on Qt's basic render loop.
 */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE 0x3450
#endif
#ifndef EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE
#define EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE 0x348F
#endif
#ifndef EGL_PLATFORM_WAYLAND_KHR
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#endif
#ifndef EGL_PLATFORM_WAYLAND_EXT
#define EGL_PLATFORM_WAYLAND_EXT 0x31D8
#endif
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

#ifndef SFOS_ANGLE_EGL_DEFAULT_PATH
#define SFOS_ANGLE_EGL_DEFAULT_PATH "/opt/sfos-gpu/angle/lib/libangle-egl.so"
#endif

#define SHARED_GLES3_SLOTS 32

typedef const GLubyte *(*gl_get_string_fn_t)(GLenum);

static pthread_mutex_t g_init_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_dpy_mu = PTHREAD_MUTEX_INITIALIZER;
static void *g_angle_egl = NULL;
static PFNEGLGETPROCADDRESSPROC g_real_gpa = NULL;
static PFNEGLGETPLATFORMDISPLAYPROC g_real_get_platform_display = NULL;
static PFNEGLGETPLATFORMDISPLAYEXTPROC g_real_get_platform_display_ext = NULL;
static PFNEGLSWAPINTERVALPROC g_real_swap_interval = NULL;
static PFNEGLSWAPBUFFERSPROC g_real_swap_buffers = NULL;
static EGLNativeDisplayType g_cached_wl_display = (EGLNativeDisplayType)0;
static EGLDisplay g_cached_egl_display = EGL_NO_DISPLAY;

struct SharedGles3Slot {
    long tid;
    EGLDisplay dpy;
    EGLContext ctx;
    EGLConfig cfg;
};
static pthread_mutex_t g_share_mu = PTHREAD_MUTEX_INITIALIZER;
static struct SharedGles3Slot g_shared_gles3[SHARED_GLES3_SLOTS];
static pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_tls_key;
static int g_tls_key_ok = 0;

static long cur_tid(void) { return (long)syscall(SYS_gettid); }

static void on_thread_exit_cleanup(void *val) {
    long tid = (long)(intptr_t)val;
    if (tid <= 0) return;
    pthread_mutex_lock(&g_share_mu);
    for (size_t i = 0; i < SHARED_GLES3_SLOTS; ++i) {
        if (g_shared_gles3[i].ctx != EGL_NO_CONTEXT && g_shared_gles3[i].tid == tid) {
            g_shared_gles3[i].tid = 0;
            g_shared_gles3[i].dpy = EGL_NO_DISPLAY;
            g_shared_gles3[i].ctx = EGL_NO_CONTEXT;
            g_shared_gles3[i].cfg = NULL;
        }
    }
    pthread_mutex_unlock(&g_share_mu);
}

static void init_tls_key(void) {
    if (pthread_key_create(&g_tls_key, on_thread_exit_cleanup) == 0) {
        g_tls_key_ok = 1;
    }
}

static int detect_panvk_driver(void) {
    const char *drv = getenv("SFOS_GPU_DRIVER");
    if (drv && strcmp(drv, "panvk") == 0) return 1;
    FILE *f = fopen("/run/sfos-gpu/driver", "r");
    if (!f) return 0;
    char buf[32] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return 0;
    return strncmp(buf, "panvk", 5) == 0;
}

static void seed_default_env(void) {
    setenv("ANGLE_DEFAULT_PLATFORM", "vulkan", 0);
    setenv("MESA_VK_WSI_PRESENT_MODE", "mailbox", 0);
    if (!getenv("MESA_VK_WSI_DEBUG")) {
        setenv("MESA_VK_WSI_DEBUG", detect_panvk_driver() ? "sw,linear" : "sw", 0);
    }
}

static void *angle_egl_handle(void) {
    if (g_angle_egl) return g_angle_egl;
    pthread_mutex_lock(&g_init_mu);
    if (!g_angle_egl) {
        seed_default_env();
        /* Prefer absolute trusted path so AT_SECURE=1 setgid boosters/sailjail always resolve it */
        g_angle_egl = dlopen(SFOS_ANGLE_EGL_DEFAULT_PATH, RTLD_NOW | RTLD_LOCAL);
        if (!g_angle_egl) {
            g_angle_egl = dlopen("libangle-egl.so", RTLD_NOW | RTLD_LOCAL);
        }
        if (g_angle_egl) {
            g_real_gpa = (PFNEGLGETPROCADDRESSPROC)dlsym(g_angle_egl, "eglGetProcAddress");
            g_real_get_platform_display = (PFNEGLGETPLATFORMDISPLAYPROC)dlsym(g_angle_egl, "eglGetPlatformDisplay");
            g_real_get_platform_display_ext = (PFNEGLGETPLATFORMDISPLAYEXTPROC)dlsym(g_angle_egl, "eglGetPlatformDisplayEXT");
            g_real_swap_interval = (PFNEGLSWAPINTERVALPROC)dlsym(g_angle_egl, "eglSwapInterval");
            g_real_swap_buffers = (PFNEGLSWAPBUFFERSPROC)dlsym(g_angle_egl, "eglSwapBuffers");
        }
    }
    pthread_mutex_unlock(&g_init_mu);
    return g_angle_egl;
}

static void *angle_sym(const char *name) {
    void *h = angle_egl_handle();
    if (!h) return NULL;
    void *p = dlsym(h, name);
    if (!p && g_real_gpa) p = (void *)g_real_gpa(name);
    return p;
}

__attribute__((constructor)) static void angle_wayland_init(void) {
    angle_egl_handle();
}

static int has_cached_wl_display(void) {
    pthread_mutex_lock(&g_dpy_mu);
    int has = (g_cached_wl_display != (EGLNativeDisplayType)0);
    pthread_mutex_unlock(&g_dpy_mu);
    return has;
}

static EGLDisplay get_angle_wayland_display(void *native_display) {
    angle_egl_handle();
    if (!g_real_get_platform_display) return EGL_NO_DISPLAY;

    void *resolved_native = native_display;
    pthread_mutex_lock(&g_dpy_mu);
    if (resolved_native) {
        g_cached_wl_display = (EGLNativeDisplayType)resolved_native;
    } else if (g_cached_wl_display != (EGLNativeDisplayType)0) {
        resolved_native = (void *)g_cached_wl_display;
    }
    pthread_mutex_unlock(&g_dpy_mu);

    const EGLAttrib attrs[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
        EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE, EGL_PLATFORM_WAYLAND_KHR,
        EGL_NONE
    };
    EGLDisplay dpy = g_real_get_platform_display(EGL_PLATFORM_ANGLE_ANGLE, resolved_native, attrs);
    if (dpy != EGL_NO_DISPLAY && resolved_native != NULL) {
        pthread_mutex_lock(&g_dpy_mu);
        if (g_cached_wl_display == (EGLNativeDisplayType)resolved_native) {
            g_cached_egl_display = dpy;
        }
        pthread_mutex_unlock(&g_dpy_mu);
    }
    return dpy;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType display) {
    return get_angle_wayland_display((void *)display);
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list) {
    if (platform == EGL_PLATFORM_WAYLAND_KHR ||
        (platform == EGL_PLATFORM_SURFACELESS_MESA && (native_display != NULL || has_cached_wl_display()))) {
        return get_angle_wayland_display(native_display);
    }
    angle_egl_handle();
    if (!g_real_get_platform_display) return EGL_NO_DISPLAY;
    return g_real_get_platform_display(platform, native_display, attrib_list);
}

EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list) {
    if (platform == EGL_PLATFORM_WAYLAND_EXT ||
        (platform == EGL_PLATFORM_SURFACELESS_MESA && (native_display != NULL || has_cached_wl_display()))) {
        return get_angle_wayland_display(native_display);
    }
    angle_egl_handle();
    if (!g_real_get_platform_display_ext) return EGL_NO_DISPLAY;
    return g_real_get_platform_display_ext(platform, native_display, attrib_list);
}

EGLBoolean eglTerminate(EGLDisplay dpy) {
    typedef EGLBoolean (*fn_t)(EGLDisplay);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglTerminate");

    if (dpy != EGL_NO_DISPLAY) {
        pthread_mutex_lock(&g_share_mu);
        for (size_t i = 0; i < SHARED_GLES3_SLOTS; ++i) {
            if (g_shared_gles3[i].dpy == dpy) {
                g_shared_gles3[i].tid = 0;
                g_shared_gles3[i].dpy = EGL_NO_DISPLAY;
                g_shared_gles3[i].ctx = EGL_NO_CONTEXT;
                g_shared_gles3[i].cfg = NULL;
            }
        }
        pthread_mutex_unlock(&g_share_mu);

        pthread_mutex_lock(&g_dpy_mu);
        if (g_cached_egl_display == dpy || g_cached_egl_display == EGL_NO_DISPLAY) {
            g_cached_wl_display = (EGLNativeDisplayType)0;
            g_cached_egl_display = EGL_NO_DISPLAY;
        }
        pthread_mutex_unlock(&g_dpy_mu);
    }

    return fn ? fn(dpy) : EGL_FALSE;
}

EGLBoolean eglSwapInterval(EGLDisplay d, EGLint interval) {
    (void)interval;
    angle_egl_handle();
    return g_real_swap_interval ? g_real_swap_interval(d, 0) : EGL_TRUE;
}

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

static void sleep_us(long long us) {
    if (us <= 0) return;
    struct timespec ts;
    ts.tv_sec = us / 1000000LL;
    ts.tv_nsec = (us % 1000000LL) * 1000LL;
    nanosleep(&ts, NULL);
}

EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s) {
    struct SurfacePace {
        EGLSurface surf;
        long long next_deadline;
    };
    static _Thread_local int reported, init_pace;
    static _Thread_local long long clamp_us;
    static _Thread_local struct SurfacePace pace_slots[8];
    static _Thread_local int pace_rr;

    angle_egl_handle();
    if (!init_pace) {
        init_pace = 1;
        const char *no_sleep = getenv("SFOS_NO_SWAP_SLEEP");
        const char *loop = getenv("QSG_RENDER_LOOP");
        if ((no_sleep && no_sleep[0] == '1') || (loop && strcmp(loop, "basic") == 0)) {
            clamp_us = 0;
        } else {
            const char *ref = getenv("SFOS_REFRESH_MHZ");
            long long mhz = ref ? atoll(ref) : 120000LL;
            if (mhz < 60000LL) mhz = 60000LL;
            if (mhz > 144000LL) mhz = 144000LL;
            long long target_us = 1000000000LL / mhz;
            clamp_us = target_us > 3500 ? (target_us - 1500) : target_us;
        }
    }
    if (!g_real_swap_buffers || !g_real_swap_buffers(d, s)) return EGL_FALSE;
    if (!reported) {
        gl_get_string_fn_t get_str = (gl_get_string_fn_t)(g_real_gpa ? g_real_gpa("glGetString") : NULL);
        if (!get_str) get_str = (gl_get_string_fn_t)dlsym(RTLD_DEFAULT, "glGetString");
        const GLubyte *renderer = get_str ? get_str(GL_RENDERER) : NULL;
        if (renderer) {
            fprintf(stderr, "SFOS_GPU_SWAP=%s\n", (const char *)renderer);
            fflush(stderr);
            reported = 1;
        }
    }
    if (clamp_us > 0) {
        struct SurfacePace *slot = NULL;
        for (int i = 0; i < 8; ++i) {
            if (pace_slots[i].surf == s) { slot = &pace_slots[i]; break; }
            if (!slot && pace_slots[i].surf == EGL_NO_SURFACE) slot = &pace_slots[i];
        }
        if (!slot) {
            slot = &pace_slots[pace_rr & 7];
            pace_rr++;
            slot->next_deadline = 0;
        }
        slot->surf = s;
        long long t1 = now_us();
        if (!slot->next_deadline || t1 - slot->next_deadline > clamp_us * 2) {
            slot->next_deadline = t1 + clamp_us;
        } else {
            long long rem = slot->next_deadline - t1;
            if (rem > 500) sleep_us(rem - 250);
            long long after = now_us();
            slot->next_deadline += clamp_us;
            if (slot->next_deadline < after) slot->next_deadline = after + clamp_us;
        }
    }
    return EGL_TRUE;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list) {
    typedef EGLContext (*fn_t)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglCreateContext");
    if (!fn) return EGL_NO_CONTEXT;

    pthread_once(&g_tls_once, init_tls_key);

    EGLContext c = EGL_NO_CONTEXT;
    int want_es2 = 0, req_major = 1, has_webgl_flags = 0;
    EGLint stack_upgraded[34];
    EGLint *upgraded = stack_upgraded;
    EGLint *heap_upgraded = NULL;

    if (attrib_list) {
        size_t total_elems = 0;
        while (attrib_list[total_elems] != EGL_NONE) {
            total_elems += 2;
        }
        if (total_elems + 1 > sizeof(stack_upgraded) / sizeof(stack_upgraded[0])) {
            heap_upgraded = (EGLint *)malloc((total_elems + 1) * sizeof(EGLint));
            if (heap_upgraded) {
                upgraded = heap_upgraded;
            } else {
                /* On OOM, fall back directly to caller's unmodified attrib_list */
                return fn(dpy, config, share_context, attrib_list);
            }
        }
        for (size_t n = 0; n < total_elems; n += 2) {
            EGLint k = attrib_list[n];
            EGLint v = attrib_list[n + 1];
            upgraded[n] = k;
            upgraded[n + 1] = v;
            if (k == EGL_CONTEXT_CLIENT_VERSION) {
                req_major = v;
                if (req_major == 2) {
                    upgraded[n + 1] = 3;
                    want_es2 = 1;
                }
            } else if (k == EGL_CONTEXT_MINOR_VERSION && want_es2) {
                upgraded[n + 1] = 0;
            } else if (k == 0x31b3 || k == 0x31bd || k == 0x30fc || k == 0x33ac) {
                has_webgl_flags = 1;
            }
        }
        upgraded[total_elems] = EGL_NONE;
    }

    long tid = cur_tid();
    EGLConfig used_cfg = config;
    int track_share_group = (!want_es2 && req_major >= 3 && !has_webgl_flags && share_context == EGL_NO_CONTEXT);

    if (want_es2) {
        c = fn(dpy, config, share_context, upgraded);
        if (c == EGL_NO_CONTEXT) {
            c = fn(dpy, config, share_context, attrib_list);
        }
    } else if (track_share_group) {
        /* Hold g_share_mu across lookup, ANGLE eglCreateContext, and slot registration
         * so cross-thread eglDestroyContext / eglTerminate can never race peer_ctx. */
        pthread_mutex_lock(&g_share_mu);
        EGLContext peer_ctx = EGL_NO_CONTEXT;
        EGLConfig peer_cfg = NULL;
        int exists = 0;
        int free_idx = -1;
        for (size_t i = 0; i < SHARED_GLES3_SLOTS; ++i) {
            if (g_shared_gles3[i].ctx != EGL_NO_CONTEXT && g_shared_gles3[i].tid == tid &&
                g_shared_gles3[i].dpy == dpy) {
                peer_ctx = g_shared_gles3[i].ctx;
                peer_cfg = g_shared_gles3[i].cfg;
                exists = 1;
                break;
            }
            if (free_idx < 0 && g_shared_gles3[i].ctx == EGL_NO_CONTEXT) {
                free_idx = (int)i;
            }
        }
        if (peer_ctx != EGL_NO_CONTEXT) {
            c = fn(dpy, config, peer_ctx, attrib_list);
            if (c == EGL_NO_CONTEXT && config == NULL && peer_cfg != NULL) {
                used_cfg = peer_cfg;
                c = fn(dpy, used_cfg, peer_ctx, attrib_list);
            }
            if (c == EGL_NO_CONTEXT) {
                used_cfg = config;
            }
        }
        if (c == EGL_NO_CONTEXT) {
            c = fn(dpy, config, share_context, attrib_list);
        }
        if (c != EGL_NO_CONTEXT && !exists && free_idx >= 0) {
            g_shared_gles3[free_idx].tid = tid;
            g_shared_gles3[free_idx].dpy = dpy;
            g_shared_gles3[free_idx].ctx = c;
            g_shared_gles3[free_idx].cfg = used_cfg;
            if (g_tls_key_ok) {
                pthread_setspecific(g_tls_key, (void *)(intptr_t)tid);
            }
        }
        pthread_mutex_unlock(&g_share_mu);
    } else {
        c = fn(dpy, config, share_context, attrib_list);
    }

    free(heap_upgraded);
    return c;
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    typedef EGLBoolean (*fn_t)(EGLDisplay, EGLContext);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglDestroyContext");
    if (ctx != EGL_NO_CONTEXT) {
        pthread_mutex_lock(&g_share_mu);
        for (size_t i = 0; i < SHARED_GLES3_SLOTS; ++i) {
            if (g_shared_gles3[i].ctx == ctx && g_shared_gles3[i].dpy == dpy) {
                g_shared_gles3[i].tid = 0;
                g_shared_gles3[i].dpy = EGL_NO_DISPLAY;
                g_shared_gles3[i].ctx = EGL_NO_CONTEXT;
                g_shared_gles3[i].cfg = NULL;
            }
        }
        pthread_mutex_unlock(&g_share_mu);
    }
    return fn ? fn(dpy, ctx) : EGL_FALSE;
}

const char *eglQueryString(EGLDisplay dpy, EGLint name) {
    typedef const char *(*fn_t)(EGLDisplay, EGLint);
    static fn_t fn = NULL;
    if (!fn) fn = (fn_t)angle_sym("eglQueryString");
    const char *s = fn ? fn(dpy, name) : NULL;
    if (s && dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS && strstr(s, "EGL_ANGLE_platform_angle")) {
        static char filtered[2048];
        static int built = 0;
        pthread_mutex_lock(&g_init_mu);
        if (!built) {
            char *dst = filtered;
            size_t rem = sizeof(filtered) - 1;
            const char *p = s;
            while (*p) {
                while (*p == ' ') p++;
                const char *start = p;
                while (*p && *p != ' ') p++;
                size_t len = (size_t)(p - start);
                if (len == 0) break;
                if (len >= 10 && strncmp(start, "EGL_ANGLE_", 10) == 0) continue;
                if (len + 1 >= rem) break;
                if (dst != filtered) { *dst++ = ' '; rem--; }
                memcpy(dst, start, len);
                dst += len;
                rem -= len;
            }
            *dst = '\0';
            built = 1;
        }
        pthread_mutex_unlock(&g_init_mu);
        s = filtered;
    }
    return s;
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname) {
    if (!procname) return NULL;
    if (strcmp(procname, "eglGetDisplay") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetDisplay;
    if (strcmp(procname, "eglGetPlatformDisplay") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplay;
    if (strcmp(procname, "eglGetPlatformDisplayEXT") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplayEXT;
    if (strcmp(procname, "eglTerminate") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglTerminate;
    if (strcmp(procname, "eglSwapInterval") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglSwapInterval;
    if (strcmp(procname, "eglSwapBuffers") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglSwapBuffers;
    if (strcmp(procname, "eglGetProcAddress") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglGetProcAddress;
    if (strcmp(procname, "eglCreateContext") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglCreateContext;
    if (strcmp(procname, "eglDestroyContext") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglDestroyContext;
    if (strcmp(procname, "eglQueryString") == 0)
        return (__eglMustCastToProperFunctionPointerType)eglQueryString;
    angle_egl_handle();
    if (!g_real_gpa) return NULL;
    return g_real_gpa(procname);
}

#define FWD(ret, name, params, args, fallback) \
ret name params { \
    typedef ret (*fn_t) params; \
    static fn_t fn = NULL; \
    if (!fn) fn = (fn_t)angle_sym(#name); \
    return fn ? fn args : (fallback); \
}

FWD(EGLBoolean, eglInitialize, (EGLDisplay dpy, EGLint *major, EGLint *minor), (dpy, major, minor), EGL_FALSE)
FWD(EGLint, eglGetError, (void), (), EGL_NOT_INITIALIZED)
FWD(EGLBoolean, eglGetConfigs, (EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config), (dpy, configs, config_size, num_config), EGL_FALSE)
FWD(EGLBoolean, eglChooseConfig, (EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config), (dpy, attrib_list, configs, config_size, num_config), EGL_FALSE)
FWD(EGLBoolean, eglGetConfigAttrib, (EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value), (dpy, config, attribute, value), EGL_FALSE)
FWD(EGLSurface, eglCreateWindowSurface, (EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list), (dpy, config, win, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePbufferSurface, (EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list), (dpy, config, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePixmapSurface, (EGLDisplay dpy, EGLConfig config, EGLNativePixmapType pixmap, const EGLint *attrib_list), (dpy, config, pixmap, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePbufferFromClientBuffer, (EGLDisplay dpy, EGLenum buftype, EGLClientBuffer buffer, EGLConfig config, const EGLint *attrib_list), (dpy, buftype, buffer, config, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformWindowSurface, (EGLDisplay dpy, EGLConfig config, void *native_window, const EGLAttrib *attrib_list), (dpy, config, native_window, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformWindowSurfaceEXT, (EGLDisplay dpy, EGLConfig config, void *native_window, const EGLint *attrib_list), (dpy, config, native_window, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformPixmapSurface, (EGLDisplay dpy, EGLConfig config, void *native_pixmap, const EGLAttrib *attrib_list), (dpy, config, native_pixmap, attrib_list), EGL_NO_SURFACE)
FWD(EGLSurface, eglCreatePlatformPixmapSurfaceEXT, (EGLDisplay dpy, EGLConfig config, void *native_pixmap, const EGLint *attrib_list), (dpy, config, native_pixmap, attrib_list), EGL_NO_SURFACE)
FWD(EGLBoolean, eglDestroySurface, (EGLDisplay dpy, EGLSurface surface), (dpy, surface), EGL_FALSE)
FWD(EGLBoolean, eglQuerySurface, (EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value), (dpy, surface, attribute, value), EGL_FALSE)
FWD(EGLBoolean, eglSurfaceAttrib, (EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value), (dpy, surface, attribute, value), EGL_FALSE)
FWD(EGLBoolean, eglBindAPI, (EGLenum api), (api), EGL_FALSE)
FWD(EGLenum, eglQueryAPI, (void), (), EGL_NONE)
FWD(EGLBoolean, eglWaitClient, (void), (), EGL_FALSE)
FWD(EGLBoolean, eglWaitGL, (void), (), EGL_FALSE)
FWD(EGLBoolean, eglWaitNative, (EGLint engine), (engine), EGL_FALSE)
FWD(EGLBoolean, eglReleaseThread, (void), (), EGL_FALSE)
FWD(EGLBoolean, eglBindTexImage, (EGLDisplay dpy, EGLSurface surface, EGLint buffer), (dpy, surface, buffer), EGL_FALSE)
FWD(EGLBoolean, eglReleaseTexImage, (EGLDisplay dpy, EGLSurface surface, EGLint buffer), (dpy, surface, buffer), EGL_FALSE)
FWD(EGLBoolean, eglCopyBuffers, (EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target), (dpy, surface, target), EGL_FALSE)
FWD(EGLBoolean, eglMakeCurrent, (EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx), (dpy, draw, read, ctx), EGL_FALSE)
FWD(EGLContext, eglGetCurrentContext, (void), (), EGL_NO_CONTEXT)
FWD(EGLSurface, eglGetCurrentSurface, (EGLint readdraw), (readdraw), EGL_NO_SURFACE)
FWD(EGLDisplay, eglGetCurrentDisplay, (void), (), EGL_NO_DISPLAY)
FWD(EGLBoolean, eglQueryContext, (EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint *value), (dpy, ctx, attribute, value), EGL_FALSE)
FWD(EGLSync, eglCreateSync, (EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list), (dpy, type, attrib_list), EGL_NO_SYNC)
FWD(EGLBoolean, eglDestroySync, (EGLDisplay dpy, EGLSync sync), (dpy, sync), EGL_FALSE)
FWD(EGLint, eglClientWaitSync, (EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout), (dpy, sync, flags, timeout), EGL_FALSE)
FWD(EGLBoolean, eglGetSyncAttrib, (EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib *value), (dpy, sync, attribute, value), EGL_FALSE)
FWD(EGLBoolean, eglWaitSync, (EGLDisplay dpy, EGLSync sync, EGLint flags), (dpy, sync, flags), EGL_FALSE)
FWD(EGLImage, eglCreateImage, (EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLAttrib *attrib_list), (dpy, ctx, target, buffer, attrib_list), EGL_NO_IMAGE)
FWD(EGLBoolean, eglDestroyImage, (EGLDisplay dpy, EGLImage image), (dpy, image), EGL_FALSE)
FWD(EGLImageKHR, eglCreateImageKHR, (EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list), (dpy, ctx, target, buffer, attrib_list), EGL_NO_IMAGE_KHR)
FWD(EGLBoolean, eglDestroyImageKHR, (EGLDisplay dpy, EGLImageKHR image), (dpy, image), EGL_FALSE)
FWD(EGLSyncKHR, eglCreateSyncKHR, (EGLDisplay dpy, EGLenum type, const EGLint *attrib_list), (dpy, type, attrib_list), EGL_NO_SYNC_KHR)
FWD(EGLBoolean, eglDestroySyncKHR, (EGLDisplay dpy, EGLSyncKHR sync), (dpy, sync), EGL_FALSE)
FWD(EGLint, eglClientWaitSyncKHR, (EGLDisplay dpy, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout), (dpy, sync, flags, timeout), EGL_FALSE)
FWD(EGLBoolean, eglGetSyncAttribKHR, (EGLDisplay dpy, EGLSyncKHR sync, EGLint attribute, EGLint *value), (dpy, sync, attribute, value), EGL_FALSE)
FWD(EGLint, eglWaitSyncKHR, (EGLDisplay dpy, EGLSyncKHR sync, EGLint flags), (dpy, sync, flags), EGL_FALSE)
FWD(EGLBoolean, eglSwapBuffersWithDamageKHR, (EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects), EGL_FALSE)
FWD(EGLBoolean, eglSetDamageRegionKHR, (EGLDisplay dpy, EGLSurface surface, EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects), EGL_FALSE)
