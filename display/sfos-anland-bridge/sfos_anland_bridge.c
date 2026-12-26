/*
 * sfos_anland_bridge.c - Zero-copy Wayland server bridging Sailfish OS 5.2
 * Lipstick (Qt 5.6.3 wl_shell / xdg_wm_base / zwp_linux_dmabuf_v1 / wl_shm)
 * directly to Android SurfaceFlinger via Anland V3 (libdisplay_producer).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <linux/ioctl.h>
#ifndef DMA_BUF_IOCTL_SYNC
struct dma_buf_sync {
    uint64_t flags;
};
#define DMA_BUF_SYNC_READ  (1ULL << 0)
#define DMA_BUF_SYNC_WRITE (2ULL << 0)
#define DMA_BUF_SYNC_RW    (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START (0ULL << 2)
#define DMA_BUF_SYNC_END   (1ULL << 2)
#define DMA_BUF_BASE       'b'
#define DMA_BUF_IOCTL_SYNC _IOW(DMA_BUF_BASE, 0, struct dma_buf_sync)
#endif
#include <wayland-server.h>

#include "anland/display_producer.h"
#include "anland/protocol.h"

/* ---------------- DRM / EGL / GLES2 minimal definitions ---------------- */
#ifndef DRM_FORMAT_ARGB8888
#define DRM_FORMAT_ARGB8888 0x34325241U /* 'AR24' */
#define DRM_FORMAT_XRGB8888 0x34325258U /* 'XR24' */
#define DRM_FORMAT_ABGR8888 0x34324241U /* 'AB24' */
#define DRM_FORMAT_XBGR8888 0x34324258U /* 'XB24' */
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void *EGLDisplay;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLConfig;
typedef void *EGLImageKHR;
typedef void *EGLSyncKHR;
typedef void *EGLClientBuffer;
typedef intptr_t EGLAttrib;

#define EGL_FALSE 0
#define EGL_TRUE  1
#define EGL_NONE  0x3038
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_IMAGE_KHR ((EGLImageKHR)0)
#define EGL_NO_SYNC_KHR ((EGLSyncKHR)0)
#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_OPENGL_ES2_BIT 0x0004
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_OPENGL_ES_API 0x30A0
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#define EGL_NO_NATIVE_FENCE_FD_ANDROID -1

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef char GLchar;
typedef float GLfloat;
typedef unsigned char GLboolean;

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_LINEAR 0x2601
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_TRIANGLE_STRIP 0x0005
#define GL_FLOAT 0x1406
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03

struct gpu_api {
    bool ready;
    bool has_unpack_row_length;
    void *egl_lib;
    void *gl_lib;
    EGLDisplay dpy;
    EGLContext ctx;
    EGLSurface surf;

    EGLDisplay (*eglGetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
    EGLDisplay (*eglGetDisplay)(void *);
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*eglBindAPI)(EGLenum);
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLSurface (*eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    void *(*eglGetProcAddress)(const char *);
    EGLImageKHR (*eglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
    EGLBoolean (*eglDestroyImageKHR)(EGLDisplay, EGLImageKHR);
    EGLSyncKHR (*eglCreateSyncKHR)(EGLDisplay, EGLenum, const EGLint *);
    EGLBoolean (*eglDestroySyncKHR)(EGLDisplay, EGLSyncKHR);
    int (*eglDupNativeFenceFDANDROID)(EGLDisplay, EGLSyncKHR);

    const unsigned char *(*glGetString)(GLenum);
    void (*glGenTextures)(GLsizei, GLuint *);
    void (*glDeleteTextures)(GLsizei, const GLuint *);
    void (*glBindTexture)(GLenum, GLuint);
    void (*glActiveTexture)(GLenum);
    void (*glTexParameteri)(GLenum, GLenum, GLint);
    void (*glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (*glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void (*glPixelStorei)(GLenum, GLint);
    void (*glEGLImageTargetTexture2DOES)(GLenum, void *);
    void (*glGenFramebuffers)(GLsizei, GLuint *);
    void (*glDeleteFramebuffers)(GLsizei, const GLuint *);
    void (*glBindFramebuffer)(GLenum, GLuint);
    void (*glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*glCheckFramebufferStatus)(GLenum);
    GLuint (*glCreateShader)(GLenum);
    void (*glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (*glCompileShader)(GLuint);
    void (*glGetShaderiv)(GLuint, GLenum, GLint *);
    GLuint (*glCreateProgram)(void);
    void (*glAttachShader)(GLuint, GLuint);
    void (*glLinkProgram)(GLuint);
    void (*glGetProgramiv)(GLuint, GLenum, GLint *);
    void (*glUseProgram)(GLuint);
    GLint (*glGetUniformLocation)(GLuint, const GLchar *);
    GLint (*glGetAttribLocation)(GLuint, const GLchar *);
    void (*glUniform1i)(GLint, GLint);
    void (*glEnableVertexAttribArray)(GLuint);
    void (*glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
    void (*glViewport)(GLint, GLint, GLsizei, GLsizei);
    void (*glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
    void (*glClear)(unsigned int);
    void (*glDrawArrays)(GLenum, GLint, GLsizei);
    void (*glFlush)(void);
    void (*glFinish)(void);

    GLuint prog;
    GLint loc_pos;
    GLint loc_uv;
    GLint loc_tex;
    GLint loc_swizzle;
    GLint loc_flipy;
    GLuint shm_tex;
    int shm_tex_w;
    int shm_tex_h;
};

/* ---------------- Inline Wayland protocol definitions ---------------- */
/* 1) zwp_linux_dmabuf_v1 / zwp_linux_buffer_params_v1 (v3) */
struct dmabuf_buffer {
    struct wl_resource *resource;
    int fd;
    uint32_t width;
    uint32_t height;
    uint32_t offset;
    uint32_t stride;
    uint32_t format;
    uint64_t modifier;
    uint32_t flags;
    EGLImageKHR egl_image;
    GLuint gl_tex;
    void *mapped;
    size_t map_size;
};

struct dmabuf_params {
    struct wl_resource *resource;
    struct bridge *b;
    int fd;
    uint32_t offset;
    uint32_t stride;
    uint64_t modifier;
    bool has_plane0;
    bool used;
};

enum zwp_linux_buffer_params_v1_error {
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED = 0,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX = 1,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET = 2,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE = 3,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT = 4,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS = 5,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS = 6,
    ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER = 7,
};

static const struct wl_interface zwp_linux_buffer_params_v1_interface;
static const struct wl_interface zwp_linux_dmabuf_v1_interface;

static const struct wl_interface *dmabuf_types[] = {
    NULL, NULL, NULL, NULL, NULL, NULL,
    &zwp_linux_buffer_params_v1_interface,
    &wl_buffer_interface,
};

static const struct wl_message zwp_linux_dmabuf_v1_requests[] = {
    { "destroy", "", dmabuf_types + 0 },
    { "create_params", "n", dmabuf_types + 6 },
};
static const struct wl_message zwp_linux_dmabuf_v1_events[] = {
    { "format", "u", dmabuf_types + 0 },
    { "modifier", "3uuu", dmabuf_types + 0 },
};
static const struct wl_interface zwp_linux_dmabuf_v1_interface = {
    "zwp_linux_dmabuf_v1", 3,
    2, zwp_linux_dmabuf_v1_requests,
    2, zwp_linux_dmabuf_v1_events,
};

static const struct wl_message zwp_linux_buffer_params_v1_requests[] = {
    { "destroy", "", dmabuf_types + 0 },
    { "add", "huuuuu", dmabuf_types + 0 },
    { "create", "iiuu", dmabuf_types + 0 },
    { "create_immed", "2niiuu", dmabuf_types + 7 },
};
static const struct wl_message zwp_linux_buffer_params_v1_events[] = {
    { "created", "n", dmabuf_types + 7 },
    { "failed", "", dmabuf_types + 0 },
};
static const struct wl_interface zwp_linux_buffer_params_v1_interface = {
    "zwp_linux_buffer_params_v1", 3,
    4, zwp_linux_buffer_params_v1_requests,
    2, zwp_linux_buffer_params_v1_events,
};

/* 2) xdg_wm_base / xdg_surface / xdg_toplevel (v2) */
static const struct wl_interface xdg_positioner_interface;
static const struct wl_interface xdg_surface_interface;
static const struct wl_interface xdg_toplevel_interface;
static const struct wl_interface xdg_popup_interface;
static const struct wl_interface xdg_wm_base_interface;

static const struct wl_interface *xdg_types[] = {
    NULL, NULL, NULL, NULL,
    &xdg_positioner_interface,
    &xdg_surface_interface,
    &wl_surface_interface,
    &xdg_toplevel_interface,
    &xdg_popup_interface,
    &wl_seat_interface,
    &wl_output_interface,
};

static const struct wl_message xdg_positioner_requests[] = {
    { "destroy", "", xdg_types + 0 },
    { "set_size", "ii", xdg_types + 0 },
    { "set_anchor_rect", "iiii", xdg_types + 0 },
    { "set_anchor", "u", xdg_types + 0 },
    { "set_gravity", "u", xdg_types + 0 },
    { "set_constraint_adjustment", "u", xdg_types + 0 },
    { "set_offset", "ii", xdg_types + 0 },
};
static const struct wl_interface xdg_positioner_interface = {
    "xdg_positioner", 2, 7, xdg_positioner_requests, 0, NULL,
};

static const struct wl_message xdg_wm_base_requests[] = {
    { "destroy", "", xdg_types + 0 },
    { "create_positioner", "n", xdg_types + 4 },
    { "get_xdg_surface", "no", xdg_types + 5 },
    { "pong", "u", xdg_types + 0 },
};
static const struct wl_message xdg_wm_base_events[] = {
    { "ping", "u", xdg_types + 0 },
};
static const struct wl_interface xdg_wm_base_interface = {
    "xdg_wm_base", 2, 4, xdg_wm_base_requests, 1, xdg_wm_base_events,
};

static const struct wl_message xdg_surface_requests[] = {
    { "destroy", "", xdg_types + 0 },
    { "get_toplevel", "n", xdg_types + 7 },
    { "get_popup", "n?oo", xdg_types + 8 },
    { "set_window_geometry", "iiii", xdg_types + 0 },
    { "ack_configure", "u", xdg_types + 0 },
};
static const struct wl_message xdg_surface_events[] = {
    { "configure", "u", xdg_types + 0 },
};
static const struct wl_interface xdg_surface_interface = {
    "xdg_surface", 2, 5, xdg_surface_requests, 1, xdg_surface_events,
};

static const struct wl_message xdg_toplevel_requests[] = {
    { "destroy", "", xdg_types + 0 },
    { "set_parent", "?o", xdg_types + 7 },
    { "set_title", "s", xdg_types + 0 },
    { "set_app_id", "s", xdg_types + 0 },
    { "show_window_menu", "ouii", xdg_types + 9 },
    { "move", "ou", xdg_types + 9 },
    { "resize", "ouu", xdg_types + 9 },
    { "set_max_size", "ii", xdg_types + 0 },
    { "set_min_size", "ii", xdg_types + 0 },
    { "set_maximized", "", xdg_types + 0 },
    { "unset_maximized", "", xdg_types + 0 },
    { "set_fullscreen", "?o", xdg_types + 10 },
    { "unset_fullscreen", "", xdg_types + 0 },
    { "set_minimized", "", xdg_types + 0 },
};
static const struct wl_message xdg_toplevel_events[] = {
    { "configure", "iia", xdg_types + 0 },
    { "close", "", xdg_types + 0 },
};
static const struct wl_interface xdg_toplevel_interface = {
    "xdg_toplevel", 2, 14, xdg_toplevel_requests, 2, xdg_toplevel_events,
};

static const struct wl_message xdg_popup_requests[] = {
    { "destroy", "", xdg_types + 0 },
    { "grab", "ou", xdg_types + 9 },
};
static const struct wl_message xdg_popup_events[] = {
    { "configure", "iiii", xdg_types + 0 },
    { "popup_done", "", xdg_types + 0 },
};
static const struct wl_interface xdg_popup_interface = {
    "xdg_popup", 2, 2, xdg_popup_requests, 2, xdg_popup_events,
};

struct xdg_pos_state {
    int32_t width;
    int32_t height;
    int32_t x;
    int32_t y;
};

/* ---------------- Core bridge state ---------------- */
struct anland_slot {
    int fd;
    struct buf_info info;
    void *mapped;
    size_t map_size;
    EGLImageKHR egl_image;
    GLuint gl_tex;
    GLuint fbo;
};

struct frame_cb {
    struct wl_list link;
    struct wl_resource *res;
};

struct surface {
    struct wl_list link;
    struct bridge *b;
    struct wl_resource *res;
    struct wl_resource *shell_res;
    struct wl_resource *xdg_surf_res;
    struct wl_resource *xdg_top_res;
    struct wl_resource *xdg_popup_res;

    struct wl_resource *pending_buf;
    struct wl_listener pending_buf_destroy;
    bool pending_buf_has_listener;
    bool has_pending_attach;

    struct wl_resource *current_buf;
    struct wl_listener current_buf_destroy;
    bool current_buf_has_listener;
    bool current_buf_released;
    bool has_committed_buf;

    struct wl_list pending_cbs;
    struct wl_list committed_cbs;
    bool dirty;
    int width;
    int height;
};

struct client_res {
    struct wl_list link;
    struct wl_resource *res;
    struct wl_resource *focused_surf;
    uint64_t sent_clip_seq;
};

#define CLIP_MAX_BYTES (1024u * 1024u)
#define CLIP_MAX_MIMES 32
#define CLIP_MAX_WRITERS 8
#define CLIP_IO_TIMEOUT_MS 3000
#define CTL_MAX_CLIENTS 8
#define CTL_IO_TIMEOUT_MS 2000
#define CTL_CLIPSET_IDLE_MS 40
#define EVDEV_KEY_HOMEPAGE 172
#define EVDEV_KEY_DASHBOARD 204
#define SWITCHER_TOUCH_ID 30
#define SWITCHER_SWIPE_STEPS 8
#define SWITCHER_STEP_MS 14

struct data_source {
    struct bridge *b;
    struct wl_resource *res;
    char *mimes[CLIP_MAX_MIMES];
    int mime_count;
    bool is_selection;
};

struct data_offer {
    struct bridge *b;
    struct wl_resource *res;
    char *data;
    size_t len;
};

struct clip_reader {
    struct wl_list link;
    struct bridge *b;
    int fd;
    struct wl_event_source *ev_src;
    struct wl_event_source *timer_src;
    char *buf;
    size_t len;
    size_t cap;
};

struct clip_writer {
    struct wl_list link;
    struct bridge *b;
    int fd;
    struct wl_event_source *ev_src;
    struct wl_event_source *timer_src;
    char *buf;
    size_t len;
    size_t off;
};

struct ctl_client {
    struct wl_list link;
    struct bridge *b;
    int fd;
    struct wl_event_source *ev_src;
    struct wl_event_source *timer_src;
    char *rx_buf;
    size_t rx_len;
    size_t rx_cap;
    char *tx_buf;
    size_t tx_len;
    size_t tx_off;
    bool writing;
};

#define LAT_RING_SIZE 256

struct bridge {
    struct wl_display *dpy;
    struct wl_event_loop *loop;
    const char *anland_sock;
    const char *wl_sock_name;
    bool force_mmap;
    uint32_t keepalive_ms;

    display_ctx *anland;
    struct wl_event_source *ready_src;
    struct wl_event_source *data_src;
    struct wl_event_source *timer_src;
    bool anland_connected;
    bool buffer_ready_pending;
    bool data_want_write;

    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t refresh_mhz;

    int slot_count;
    struct anland_slot slots[MAX_BUFS];
    bool gpu_slots_ready;
    struct gpu_api gpu;

    struct wl_list surfaces;
    struct surface *active_surface;
    struct wl_list outputs;
    struct wl_list touch_resources;
    struct wl_list kbd_resources;
    struct wl_list ptr_resources;
    struct wl_list data_devices;

    /* Two-way Wayland clipboard (Android <-> Sailfish Lipstick) */
    struct data_source *client_sel;
    char *host_clip_data;
    size_t host_clip_len;
    char *prev_host_clip_data;
    size_t prev_host_clip_len;
    uint64_t host_clip_time_ns;
    uint64_t last_offer_sent_ns;
    uint64_t host_clip_seq;
    uint64_t reasserted_clip_seq;
    char *last_sailfish_clip;
    size_t last_sailfish_clip_len;
    char *pending_android_clip;
    size_t pending_android_clip_len;
    struct wl_list clip_readers;
    struct wl_list clip_writers;
    int clip_writer_count;

    /* Immutable last-frame snapshot for instant zero-black lock/unlock restore */
    GLuint last_frame_tex;
    GLuint last_frame_fbo;
    uint32_t last_frame_w;
    uint32_t last_frame_h;
    bool has_last_frame_gpu;
    uint8_t *last_frame_cpu;
    size_t last_frame_cpu_size;
    uint32_t last_frame_cpu_w;
    uint32_t last_frame_cpu_h;
    uint32_t last_frame_cpu_stride;
    bool has_last_frame_cpu;
    bool need_initial_present;
    bool updated_while_disconnected;
    uint64_t last_mce_wake_ns;

    /* Synthetic Sailfish Switcher edge-swipe state */
    struct wl_event_source *switcher_timer;
    bool switcher_active;
    bool switcher_from_right;
    int switcher_step;

    /* Local control socket for CLI / bridge triggers */
    int ctl_fd;
    struct wl_event_source *ctl_src;
    struct wl_list ctl_clients;
    int ctl_client_count;
    char ctl_path[512];

    struct wl_listener client_created_listener;
    struct wl_event_source *sigchld_src;

    bool touch_down[32];
    int keymap_fd;
    size_t keymap_size;

    /* Telemetry & idle keepalive */
    uint64_t frames_presented;
    uint64_t last_stats_ns;
    uint64_t last_stats_frames;
    uint64_t last_present_ns;
    int last_slot_idx;
    uint64_t lat_us[LAT_RING_SIZE];
    uint32_t lat_pos;
    uint32_t lat_count;
    const char *last_buf_kind;
};

static volatile sig_atomic_t g_stop = 0;
static struct bridge *g_bridge = NULL;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint32_t now_ms(void) {
    return (uint32_t)(now_ns() / 1000000ULL);
}

static void on_sig(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_stop = 1;
        if (g_bridge && g_bridge->dpy)
            wl_display_terminate(g_bridge->dpy);
    }
}

static uint32_t hal_to_drm_format(uint32_t hal) {
    switch (hal) {
    case 1:  return DRM_FORMAT_ABGR8888; /* HAL_PIXEL_FORMAT_RGBA_8888 */
    case 2:  return DRM_FORMAT_XBGR8888; /* HAL_PIXEL_FORMAT_RGBX_8888 */
    case 5:  return DRM_FORMAT_ARGB8888; /* HAL_PIXEL_FORMAT_BGRA_8888 */
    default: return DRM_FORMAT_ABGR8888;
    }
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void log_telemetry(struct bridge *b, bool force) {
    uint64_t t = now_ns();
    if (!b->last_stats_ns) {
        b->last_stats_ns = t;
        return;
    }
    double dt = (double)(t - b->last_stats_ns) / 1e9;
    if (!force && dt < 5.0) return;
    uint64_t df = b->frames_presented - b->last_stats_frames;
    if (df == 0 && !force) {
        b->last_stats_ns = t;
        return;
    }
    double fps = dt > 0.0 ? (double)df / dt : 0.0;
    uint64_t p50 = 0, p95 = 0;
    if (b->lat_count > 0) {
        uint32_t n = b->lat_count > LAT_RING_SIZE ? LAT_RING_SIZE : b->lat_count;
        uint64_t tmp[LAT_RING_SIZE];
        memcpy(tmp, b->lat_us, n * sizeof(uint64_t));
        qsort(tmp, n, sizeof(uint64_t), cmp_u64);
        p50 = tmp[n / 2];
        p95 = tmp[(n * 95) / 100];
    }
    fprintf(stderr,
            "SFOS_ANLAND_STATS fps=%.1f frames=%llu total=%llu present_p50_us=%llu present_p95_us=%llu tier=%s buf=%s res=%ux%u hz=%u\n",
            fps, (unsigned long long)df, (unsigned long long)b->frames_presented,
            (unsigned long long)p50, (unsigned long long)p95,
            b->gpu_slots_ready ? "GPU_DMABUF" : "MMAP_NEON",
            b->last_buf_kind ? b->last_buf_kind : "none",
            b->width, b->height, (b->refresh_mhz ? b->refresh_mhz : 60000) / 1000u);
    fflush(stderr);
    b->last_stats_ns = t;
    b->last_stats_frames = b->frames_presented;
}

/* ---------------- GPU EGL/GLES2 DMA-BUF backend ---------------- */
static bool gpu_init(struct gpu_api *g) {
    memset(g, 0, sizeof(*g));
    g->egl_lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g->egl_lib) g->egl_lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    g->gl_lib = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!g->gl_lib) g->gl_lib = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    if (!g->egl_lib || !g->gl_lib) return false;

#define LOAD_EGL(fn) g->fn = dlsym(g->egl_lib, #fn)
#define LOAD_GL(fn)  g->fn = dlsym(g->gl_lib, #fn)
    LOAD_EGL(eglGetPlatformDisplay);
    LOAD_EGL(eglGetDisplay);
    LOAD_EGL(eglInitialize);
    LOAD_EGL(eglBindAPI);
    LOAD_EGL(eglChooseConfig);
    LOAD_EGL(eglCreateContext);
    LOAD_EGL(eglCreatePbufferSurface);
    LOAD_EGL(eglMakeCurrent);
    LOAD_EGL(eglGetProcAddress);
    if (!g->eglInitialize || !g->eglCreateContext || !g->eglMakeCurrent || !g->eglGetProcAddress)
        return false;

    if (g->eglGetPlatformDisplay)
        g->dpy = g->eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (!g->dpy && g->eglGetDisplay)
        g->dpy = g->eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!g->dpy) return false;

    EGLint maj = 0, min = 0;
    if (!g->eglInitialize(g->dpy, &maj, &min)) return false;
    if (g->eglBindAPI) g->eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_NONE
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!g->eglChooseConfig(g->dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        const EGLint fallback_attrs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
        if (!g->eglChooseConfig(g->dpy, fallback_attrs, &cfg, 1, &ncfg) || ncfg < 1)
            return false;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    g->ctx = g->eglCreateContext(g->dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (!g->ctx) return false;

    if (!g->eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx)) {
        const EGLint pb_attrs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        g->surf = g->eglCreatePbufferSurface ? g->eglCreatePbufferSurface(g->dpy, cfg, pb_attrs) : EGL_NO_SURFACE;
        if (!g->surf || !g->eglMakeCurrent(g->dpy, g->surf, g->surf, g->ctx))
            return false;
    }

    g->eglCreateImageKHR = g->eglGetProcAddress("eglCreateImageKHR");
    g->eglDestroyImageKHR = g->eglGetProcAddress("eglDestroyImageKHR");
    g->eglCreateSyncKHR = g->eglGetProcAddress("eglCreateSyncKHR");
    g->eglDestroySyncKHR = g->eglGetProcAddress("eglDestroySyncKHR");
    g->eglDupNativeFenceFDANDROID = g->eglGetProcAddress("eglDupNativeFenceFDANDROID");
    g->glEGLImageTargetTexture2DOES = g->eglGetProcAddress("glEGLImageTargetTexture2DOES");

    LOAD_GL(glGetString);
    LOAD_GL(glGenTextures);
    LOAD_GL(glDeleteTextures);
    LOAD_GL(glBindTexture);
    LOAD_GL(glActiveTexture);
    LOAD_GL(glTexParameteri);
    LOAD_GL(glTexImage2D);
    LOAD_GL(glTexSubImage2D);
    LOAD_GL(glPixelStorei);
    LOAD_GL(glGenFramebuffers);
    LOAD_GL(glDeleteFramebuffers);
    LOAD_GL(glBindFramebuffer);
    LOAD_GL(glFramebufferTexture2D);
    LOAD_GL(glCheckFramebufferStatus);
    LOAD_GL(glCreateShader);
    LOAD_GL(glShaderSource);
    LOAD_GL(glCompileShader);
    LOAD_GL(glGetShaderiv);
    LOAD_GL(glCreateProgram);
    LOAD_GL(glAttachShader);
    LOAD_GL(glLinkProgram);
    LOAD_GL(glGetProgramiv);
    LOAD_GL(glUseProgram);
    LOAD_GL(glGetUniformLocation);
    LOAD_GL(glGetAttribLocation);
    LOAD_GL(glUniform1i);
    LOAD_GL(glEnableVertexAttribArray);
    LOAD_GL(glVertexAttribPointer);
    LOAD_GL(glViewport);
    LOAD_GL(glClearColor);
    LOAD_GL(glClear);
    LOAD_GL(glDrawArrays);
    LOAD_GL(glFlush);
    LOAD_GL(glFinish);
#undef LOAD_EGL
#undef LOAD_GL

    if (!g->eglCreateImageKHR || !g->glEGLImageTargetTexture2DOES || !g->glGenFramebuffers)
        return false;

    const char *vsrc =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUv;\n"
        "uniform int uFlipY;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  vUv = vec2(aUv.x, uFlipY != 0 ? (1.0 - aUv.y) : aUv.y);\n"
        "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";
    const char *fsrc =
        "precision mediump float;\n"
        "uniform sampler2D uTex;\n"
        "uniform int uSwizzle;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  vec4 c = texture2D(uTex, vUv);\n"
        "  if (uSwizzle == 1) c = c.bgra;\n"
        "  else if (uSwizzle == 2) c = vec4(c.bgr, 1.0);\n"
        "  else if (uSwizzle == 3) c = vec4(c.rgb, 1.0);\n"
        "  gl_FragColor = c;\n"
        "}\n";

    GLuint vs = g->glCreateShader(GL_VERTEX_SHADER);
    g->glShaderSource(vs, 1, &vsrc, NULL);
    g->glCompileShader(vs);
    GLint ok = 0;
    g->glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) return false;

    GLuint fs = g->glCreateShader(GL_FRAGMENT_SHADER);
    g->glShaderSource(fs, 1, &fsrc, NULL);
    g->glCompileShader(fs);
    g->glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (!ok) return false;

    g->prog = g->glCreateProgram();
    g->glAttachShader(g->prog, vs);
    g->glAttachShader(g->prog, fs);
    g->glLinkProgram(g->prog);
    g->glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
    if (!ok) return false;

    g->loc_pos = g->glGetAttribLocation(g->prog, "aPos");
    g->loc_uv = g->glGetAttribLocation(g->prog, "aUv");
    g->loc_tex = g->glGetUniformLocation(g->prog, "uTex");
    g->loc_swizzle = g->glGetUniformLocation(g->prog, "uSwizzle");
    g->loc_flipy = g->glGetUniformLocation(g->prog, "uFlipY");

    const char *rend = g->glGetString ? (const char *)g->glGetString(GL_RENDERER) : "unknown";
    const char *ver_s = g->glGetString ? (const char *)g->glGetString(GL_VERSION) : NULL;
    const char *ext_s = g->glGetString ? (const char *)g->glGetString(GL_EXTENSIONS) : NULL;
    g->has_unpack_row_length =
        (ver_s && strstr(ver_s, "OpenGL ES 3.")) ||
        (ext_s && strstr(ext_s, "GL_EXT_unpack_subimage"));
    fprintf(stderr, "sfos-anland-bridge: EGL %d.%d initialized, GL_RENDERER=%s unpack_row_len=%d\n",
            maj, min, rend ? rend : "?", g->has_unpack_row_length ? 1 : 0);
    g->ready = true;
    return true;
}

static EGLImageKHR gpu_import_dmabuf(struct gpu_api *g, int fd, uint32_t w, uint32_t h,
                                     uint32_t drm_fmt, uint32_t offset, uint32_t stride,
                                     uint64_t modifier) {
    EGLint attrs[24];
    int n = 0;
    attrs[n++] = EGL_WIDTH;  attrs[n++] = (EGLint)w;
    attrs[n++] = EGL_HEIGHT; attrs[n++] = (EGLint)h;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT; attrs[n++] = (EGLint)drm_fmt;
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT; attrs[n++] = fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[n++] = (EGLint)offset;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT; attrs[n++] = (EGLint)stride;
    if (modifier != DRM_FORMAT_MOD_INVALID) {
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; attrs[n++] = (EGLint)(modifier & 0xffffffffULL);
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; attrs[n++] = (EGLint)(modifier >> 32);
    }
    attrs[n++] = EGL_NONE;
    EGLImageKHR img = g->eglCreateImageKHR(g->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (!img && modifier != DRM_FORMAT_MOD_INVALID) {
        /* Retry without explicit modifier for drivers that prefer implicit linear */
        attrs[12] = EGL_NONE;
        img = g->eglCreateImageKHR(g->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    }
    return img;
}

/* ---------------- NEON pixel copy (mmap DMA-BUF Tier 2) ---------------- */
static void copy_row_bgra_to_rgba(uint8_t *dst, const uint8_t *src, uint32_t width, bool force_opaque) {
    uint32_t x = 0;
#if defined(__aarch64__)
    for (; x + 16 <= width; x += 16) {
        uint8x16x4_t px = vld4q_u8(src + x * 4);
        uint8x16x4_t out;
        out.val[0] = px.val[2];
        out.val[1] = px.val[1];
        out.val[2] = px.val[0];
        out.val[3] = force_opaque ? vdupq_n_u8(0xff) : px.val[3];
        vst4q_u8(dst + x * 4, out);
    }
#endif
    for (; x < width; x++) {
        dst[x * 4 + 0] = src[x * 4 + 2];
        dst[x * 4 + 1] = src[x * 4 + 1];
        dst[x * 4 + 2] = src[x * 4 + 0];
        dst[x * 4 + 3] = force_opaque ? 0xff : src[x * 4 + 3];
    }
}

static void fill_opaque_black_pixels(uint8_t *dst, uint32_t pixel_count) {
    for (uint32_t x = 0; x < pixel_count; x++) {
        dst[x * 4 + 0] = 0x00;
        dst[x * 4 + 1] = 0x00;
        dst[x * 4 + 2] = 0x00;
        dst[x * 4 + 3] = 0xff;
    }
}

static void copy_image_to_slot_mmap(struct anland_slot *slot,
                                    const uint8_t *src, uint32_t sw, uint32_t sh,
                                    uint32_t src_stride, bool bgra_to_rgba, bool force_opaque) {
    if (!slot->mapped || !src) return;
    struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
    ioctl(slot->fd, DMA_BUF_IOCTL_SYNC, &sync);

    uint32_t cw = sw < slot->info.width ? sw : slot->info.width;
    uint32_t ch = sh < slot->info.height ? sh : slot->info.height;
    uint8_t *dst_base = (uint8_t *)slot->mapped + slot->info.offset;
    uint32_t dst_stride = slot->info.stride;

    if (!bgra_to_rgba && !force_opaque && dst_stride == src_stride &&
        cw == sw && cw == slot->info.width) {
        memcpy(dst_base, src, (size_t)ch * dst_stride);
    } else {
        for (uint32_t y = 0; y < ch; y++) {
            uint8_t *d = dst_base + (size_t)y * dst_stride;
            const uint8_t *s = src + (size_t)y * src_stride;
            if (bgra_to_rgba)
                copy_row_bgra_to_rgba(d, s, cw, force_opaque);
            else {
                memcpy(d, s, (size_t)cw * 4);
                if (force_opaque) {
                    for (uint32_t x = 0; x < cw; x++) d[x * 4 + 3] = 0xff;
                }
            }
            if (cw < slot->info.width) {
                fill_opaque_black_pixels(d + (size_t)cw * 4, slot->info.width - cw);
            }
        }
    }
    if (ch < slot->info.height) {
        for (uint32_t y = ch; y < slot->info.height; y++) {
            fill_opaque_black_pixels(dst_base + (size_t)y * dst_stride, slot->info.width);
        }
    }

    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    ioctl(slot->fd, DMA_BUF_IOCTL_SYNC, &sync);
}

static bool validate_dmabuf_plane(int fd, uint32_t width, uint32_t height,
                                  uint32_t offset, uint32_t stride,
                                  size_t *out_map_size, uint32_t *out_err) {
    if (fd < 0 || width == 0 || height == 0 || width > 16384u || height > 16384u) {
        if (out_err) *out_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS;
        return false;
    }
    uint64_t min_stride = (uint64_t)width * 4ULL;
    if ((uint64_t)stride < min_stride) {
        if (out_err) *out_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS;
        return false;
    }
    uint64_t body = (uint64_t)stride * (uint64_t)height;
    if (body / (uint64_t)height != (uint64_t)stride ||
        UINT64_MAX - (uint64_t)offset < body) {
        if (out_err) *out_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS;
        return false;
    }
    uint64_t total = (uint64_t)offset + body;
    if (total == 0 || total > (uint64_t)SIZE_MAX || total > (256ULL << 20)) {
        if (out_err) *out_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS;
        return false;
    }
    off_t end = lseek(fd, 0, SEEK_END);
    if (end >= 0) {
        (void)lseek(fd, 0, SEEK_SET);
    } else {
        struct stat st;
        if (fstat(fd, &st) < 0 || st.st_size <= 0) {
            if (out_err) *out_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS;
            return false;
        }
        end = st.st_size;
    }
    if ((uint64_t)end < total) {
        if (out_err) *out_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS;
        return false;
    }
    if (out_map_size)
        *out_map_size = (size_t)total;
    return true;
}

/* ---------------- Anland slot management ---------------- */
static void release_last_frame_snapshot(struct bridge *b) {
    if (b->gpu.ready) {
        if (b->last_frame_fbo) {
            b->gpu.glDeleteFramebuffers(1, &b->last_frame_fbo);
            b->last_frame_fbo = 0;
        }
        if (b->last_frame_tex) {
            b->gpu.glDeleteTextures(1, &b->last_frame_tex);
            b->last_frame_tex = 0;
        }
    }
    b->last_frame_w = 0;
    b->last_frame_h = 0;
    b->has_last_frame_gpu = false;
    free(b->last_frame_cpu);
    b->last_frame_cpu = NULL;
    b->last_frame_cpu_size = 0;
    b->last_frame_cpu_w = 0;
    b->last_frame_cpu_h = 0;
    b->last_frame_cpu_stride = 0;
    b->has_last_frame_cpu = false;
}

static void capture_last_frame_snapshot(struct bridge *b) {
    if (!b || b->last_slot_idx < 0 || b->last_slot_idx >= b->slot_count)
        return;
    struct anland_slot *src = &b->slots[b->last_slot_idx];
    uint32_t w = src->info.width;
    uint32_t h = src->info.height;
    if (w == 0 || h == 0)
        return;

    if (b->gpu_slots_ready && b->gpu.ready && src->gl_tex) {
        struct gpu_api *g = &b->gpu;
        if (!b->last_frame_tex || b->last_frame_w != w || b->last_frame_h != h) {
            if (b->last_frame_fbo) {
                g->glDeleteFramebuffers(1, &b->last_frame_fbo);
                b->last_frame_fbo = 0;
            }
            if (b->last_frame_tex) {
                g->glDeleteTextures(1, &b->last_frame_tex);
                b->last_frame_tex = 0;
            }
            g->glGenTextures(1, &b->last_frame_tex);
            g->glBindTexture(GL_TEXTURE_2D, b->last_frame_tex);
            g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            g->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0,
                            GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            g->glGenFramebuffers(1, &b->last_frame_fbo);
            g->glBindFramebuffer(GL_FRAMEBUFFER, b->last_frame_fbo);
            g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                      GL_TEXTURE_2D, b->last_frame_tex, 0);
            if (g->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
                g->glDeleteFramebuffers(1, &b->last_frame_fbo);
                g->glDeleteTextures(1, &b->last_frame_tex);
                b->last_frame_fbo = 0;
                b->last_frame_tex = 0;
                b->has_last_frame_gpu = false;
                return;
            }
            b->last_frame_w = w;
            b->last_frame_h = h;
        }
        static const GLfloat verts[] = {
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
            -1.0f,  1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
        };
        g->glBindFramebuffer(GL_FRAMEBUFFER, b->last_frame_fbo);
        g->glViewport(0, 0, (GLsizei)w, (GLsizei)h);
        g->glUseProgram(g->prog);
        g->glActiveTexture(GL_TEXTURE0);
        g->glBindTexture(GL_TEXTURE_2D, src->gl_tex);
        g->glUniform1i(g->loc_tex, 0);
        g->glUniform1i(g->loc_swizzle, 0);
        g->glUniform1i(g->loc_flipy, 0);
        g->glEnableVertexAttribArray((GLuint)g->loc_pos);
        g->glEnableVertexAttribArray((GLuint)g->loc_uv);
        g->glVertexAttribPointer((GLuint)g->loc_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), verts);
        g->glVertexAttribPointer((GLuint)g->loc_uv, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), verts + 2);
        g->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        /* Ensure GPU finishes reading src->gl_tex before release_anland_slots destroys it. */
        g->glFinish();
        b->has_last_frame_gpu = true;
        b->has_last_frame_cpu = false;
        return;
    }

    if (src->mapped && src->info.stride >= w * 4u) {
        size_t bytes = (size_t)src->info.stride * (size_t)h;
        if (src->info.offset + bytes <= src->map_size && bytes > 0 && bytes <= (64u << 20)) {
            if (b->last_frame_cpu_size < bytes) {
                uint8_t *nb = realloc(b->last_frame_cpu, bytes);
                if (!nb) return;
                b->last_frame_cpu = nb;
                b->last_frame_cpu_size = bytes;
            }
            struct dma_buf_sync s_rd = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
            ioctl(src->fd, DMA_BUF_IOCTL_SYNC, &s_rd);
            memcpy(b->last_frame_cpu, (const uint8_t *)src->mapped + src->info.offset, bytes);
            s_rd.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            ioctl(src->fd, DMA_BUF_IOCTL_SYNC, &s_rd);
            b->last_frame_cpu_w = w;
            b->last_frame_cpu_h = h;
            b->last_frame_cpu_stride = src->info.stride;
            b->has_last_frame_cpu = true;
            b->has_last_frame_gpu = false;
        }
    }
}

static void release_anland_slots(struct bridge *b) {
    for (int i = 0; i < b->slot_count; i++) {
        struct anland_slot *s = &b->slots[i];
        if (b->gpu.ready) {
            if (s->fbo) b->gpu.glDeleteFramebuffers(1, &s->fbo);
            if (s->gl_tex) b->gpu.glDeleteTextures(1, &s->gl_tex);
            if (s->egl_image) b->gpu.eglDestroyImageKHR(b->gpu.dpy, s->egl_image);
        }
        if (s->mapped && s->mapped != MAP_FAILED)
            munmap(s->mapped, s->map_size);
        if (s->fd >= 0)
            close(s->fd);
        memset(s, 0, sizeof(*s));
        s->fd = -1;
    }
    b->slot_count = 0;
    b->gpu_slots_ready = false;
}

static void broadcast_output_geometry(struct bridge *b) {
    uint32_t w = b->width ? b->width : 1220;
    uint32_t h = b->height ? b->height : 2712;
    uint32_t mhz = b->refresh_mhz ? b->refresh_mhz : 60000;
    int32_t phys_w = (int32_t)((double)w * 25.4 / 446.0);
    int32_t phys_h = (int32_t)((double)h * 25.4 / 446.0);

    struct client_res *cr;
    wl_list_for_each(cr, &b->outputs, link) {
        wl_output_send_geometry(cr->res, 0, 0, phys_w, phys_h,
                                WL_OUTPUT_SUBPIXEL_NONE, "Anland", "Sailfish",
                                WL_OUTPUT_TRANSFORM_NORMAL);
        wl_output_send_mode(cr->res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                            (int32_t)w, (int32_t)h, (int32_t)mhz);
        if (wl_resource_get_version(cr->res) >= 2) {
            wl_output_send_scale(cr->res, 1);
            wl_output_send_done(cr->res);
        }
    }

    struct surface *sf;
    wl_list_for_each(sf, &b->surfaces, link) {
        if (sf->shell_res)
            wl_shell_surface_send_configure(sf->shell_res, 0, (int32_t)w, (int32_t)h);
        if (sf->xdg_top_res && sf->xdg_surf_res) {
            struct wl_array states;
            wl_array_init(&states);
            uint32_t *st = wl_array_add(&states, 2 * sizeof(uint32_t));
            if (st) {
                st[0] = 2; /* FULLSCREEN */
                st[1] = 4; /* ACTIVATED */
                wl_resource_post_event(sf->xdg_top_res, 0, (int32_t)w, (int32_t)h, &states);
                wl_resource_post_event(sf->xdg_surf_res, 0, wl_display_next_serial(b->dpy));
            }
            wl_array_release(&states);
        }
    }
}

static bool import_anland_slots(struct bridge *b) {
    release_anland_slots(b);
    int n = get_buf_count(b->anland);
    if (n <= 0 || n > MAX_BUFS) return false;

    bool all_gpu_ok = b->gpu.ready && !b->force_mmap;
    for (int i = 0; i < n; i++) {
        struct anland_slot *s = &b->slots[i];
        s->fd = -1;
        int fd = get_dmabuf_fd_at(b->anland, i);
        if (fd < 0 || get_dmabuf_info_at(b->anland, i, &s->info) < 0) {
            release_anland_slots(b);
            return false;
        }
        s->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (s->fd < 0) {
            release_anland_slots(b);
            return false;
        }
        if (!validate_dmabuf_plane(s->fd, s->info.width, s->info.height,
                                   s->info.offset, s->info.stride, &s->map_size, NULL)) {
            fprintf(stderr, "sfos-anland-bridge: rejected invalid Anland slot %d (%ux%u stride=%u off=%u)\n",
                    i, s->info.width, s->info.height, s->info.stride, s->info.offset);
            close(s->fd);
            s->fd = -1;
            release_anland_slots(b);
            return false;
        }
        s->mapped = mmap(NULL, s->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, 0);
        if (s->mapped == MAP_FAILED) s->mapped = NULL;

        if (all_gpu_ok) {
            uint32_t drm_fmt = hal_to_drm_format(s->info.format);
            s->egl_image = gpu_import_dmabuf(&b->gpu, s->fd, s->info.width, s->info.height,
                                             drm_fmt, s->info.offset, s->info.stride,
                                             s->info.modifier);
            if (!s->egl_image) {
                all_gpu_ok = false;
            } else {
                b->gpu.glGenTextures(1, &s->gl_tex);
                b->gpu.glBindTexture(GL_TEXTURE_2D, s->gl_tex);
                b->gpu.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                b->gpu.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                b->gpu.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, s->egl_image);
                b->gpu.glGenFramebuffers(1, &s->fbo);
                b->gpu.glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
                b->gpu.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->gl_tex, 0);
                if (b->gpu.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                    all_gpu_ok = false;
                b->gpu.glBindFramebuffer(GL_FRAMEBUFFER, 0);
            }
        }
        b->slot_count = i + 1;
    }

    if (!all_gpu_ok) {
        for (int i = 0; i < b->slot_count; i++) {
            struct anland_slot *s = &b->slots[i];
            if (b->gpu.ready) {
                if (s->fbo) { b->gpu.glDeleteFramebuffers(1, &s->fbo); s->fbo = 0; }
                if (s->gl_tex) { b->gpu.glDeleteTextures(1, &s->gl_tex); s->gl_tex = 0; }
                if (s->egl_image) { b->gpu.eglDestroyImageKHR(b->gpu.dpy, s->egl_image); s->egl_image = EGL_NO_IMAGE_KHR; }
            }
            if (!s->mapped) {
                fprintf(stderr, "sfos-anland-bridge: slot %d failed both GPU import and CPU mmap\n", i);
                release_anland_slots(b);
                return false;
            }
        }
    }

    uint32_t prev_w = b->width;
    uint32_t prev_h = b->height;
    b->gpu_slots_ready = all_gpu_ok;
    if (b->slot_count > 0) {
        b->width = b->slots[0].info.width;
        b->height = b->slots[0].info.height;
        b->format = b->slots[0].info.format;
    }
    fprintf(stderr, "sfos-anland-bridge: imported %d Anland DMA-BUFs (%ux%u stride=%u fmt=%u) tier=%s\n",
            b->slot_count, b->width, b->height,
            b->slots[0].info.stride, b->slots[0].info.format,
            b->gpu_slots_ready ? "GPU_DMABUF" : "MMAP_NEON");
    fflush(stderr);
    if (b->width != prev_w || b->height != prev_h ||
        (!b->has_last_frame_gpu && !b->has_last_frame_cpu)) {
        broadcast_output_geometry(b);
    }
    return true;
}

/* ---------------- Presentation ---------------- */
static void fire_frame_callbacks(struct surface *sf) {
    struct frame_cb *cb, *tmp;
    uint32_t ms = now_ms();
    wl_list_for_each_safe(cb, tmp, &sf->committed_cbs, link) {
        wl_callback_send_done(cb->res, ms);
        wl_resource_destroy(cb->res);
    }
}

static bool present_gpu_tex(struct bridge *b, struct anland_slot *slot, GLuint src_tex, int swizzle, int flipy) {
    struct gpu_api *g = &b->gpu;
    static const GLfloat verts[] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f,
    };
    g->glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
    g->glViewport(0, 0, (GLsizei)slot->info.width, (GLsizei)slot->info.height);
    g->glUseProgram(g->prog);
    g->glActiveTexture(GL_TEXTURE0);
    g->glBindTexture(GL_TEXTURE_2D, src_tex);
    g->glUniform1i(g->loc_tex, 0);
    g->glUniform1i(g->loc_swizzle, swizzle);
    g->glUniform1i(g->loc_flipy, flipy);
    g->glEnableVertexAttribArray((GLuint)g->loc_pos);
    g->glEnableVertexAttribArray((GLuint)g->loc_uv);
    g->glVertexAttribPointer((GLuint)g->loc_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), verts);
    g->glVertexAttribPointer((GLuint)g->loc_uv, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), verts + 2);
    g->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);

    int fence_fd = -1;
    if (g->eglCreateSyncKHR && g->eglDupNativeFenceFDANDROID) {
        EGLSyncKHR sync = g->eglCreateSyncKHR(g->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
        if (sync != EGL_NO_SYNC_KHR) {
            g->glFlush();
            fence_fd = g->eglDupNativeFenceFDANDROID(g->dpy, sync);
            g->eglDestroySyncKHR(g->dpy, sync);
        }
    }
    if (fence_fd < 0)
        g->glFinish();
    set_render_fence(b->anland, fence_fd);
    return trigger_refresh(b->anland) == 0;
}

static bool is_dmabuf_resource(struct wl_resource *res);

static bool clear_slot_black(struct bridge *b, struct anland_slot *slot) {
    if (!b || !slot)
        return false;
    if (b->gpu_slots_ready && b->gpu.ready && slot->fbo) {
        struct gpu_api *g = &b->gpu;
        g->glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
        g->glViewport(0, 0, (GLsizei)slot->info.width, (GLsizei)slot->info.height);
        g->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        g->glClear(GL_COLOR_BUFFER_BIT);
        g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        int fence_fd = -1;
        if (g->eglCreateSyncKHR && g->eglDupNativeFenceFDANDROID) {
            EGLSyncKHR sync = g->eglCreateSyncKHR(g->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
            if (sync != EGL_NO_SYNC_KHR) {
                g->glFlush();
                fence_fd = g->eglDupNativeFenceFDANDROID(g->dpy, sync);
                g->eglDestroySyncKHR(g->dpy, sync);
            }
        }
        if (fence_fd < 0)
            g->glFinish();
        set_render_fence(b->anland, fence_fd);
        return trigger_refresh(b->anland) == 0;
    }
    if (slot->mapped) {
        struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
        ioctl(slot->fd, DMA_BUF_IOCTL_SYNC, &sync);
        uint8_t *dst_base = (uint8_t *)slot->mapped + slot->info.offset;
        for (uint32_t y = 0; y < slot->info.height; y++) {
            fill_opaque_black_pixels(dst_base + (size_t)y * slot->info.stride, slot->info.width);
        }
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
        ioctl(slot->fd, DMA_BUF_IOCTL_SYNC, &sync);
        set_render_fence(b->anland, -1);
        return trigger_refresh(b->anland) == 0;
    }
    return false;
}

static bool orientation_mismatched(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0 || sw == sh || dw == dh)
        return false;
    return (sw < sh) != (dw < dh);
}

static bool present_last_frame_snapshot(struct bridge *b, struct anland_slot *slot) {
    if (b->gpu_slots_ready && b->has_last_frame_gpu && b->last_frame_tex) {
        if (b->last_frame_w != slot->info.width || b->last_frame_h != slot->info.height)
            return clear_slot_black(b, slot);
        return present_gpu_tex(b, slot, b->last_frame_tex, 0, 0);
    }
    if (slot->mapped && b->has_last_frame_cpu && b->last_frame_cpu) {
        if (b->last_frame_cpu_w != slot->info.width || b->last_frame_cpu_h != slot->info.height)
            return clear_slot_black(b, slot);
        copy_image_to_slot_mmap(slot, b->last_frame_cpu,
                                b->last_frame_cpu_w, b->last_frame_cpu_h,
                                b->last_frame_cpu_stride, false, false);
        set_render_fence(b->anland, -1);
        return trigger_refresh(b->anland) == 0;
    }
    return false;
}

static bool present_surface_buffer(struct bridge *b, struct surface *sf, struct anland_slot *slot) {
    if (!sf || !sf->current_buf)
        return false;
    bool ok = false;

    if (is_dmabuf_resource(sf->current_buf)) {
        struct dmabuf_buffer *db = wl_resource_get_user_data(sf->current_buf);
        if (!db) return false;
        b->last_buf_kind = "dmabuf";
        if (orientation_mismatched(db->width, db->height, slot->info.width, slot->info.height))
            return clear_slot_black(b, slot);
        if (b->gpu_slots_ready) {
            if (!db->egl_image) {
                db->egl_image = gpu_import_dmabuf(&b->gpu, db->fd, db->width, db->height,
                                                  db->format, db->offset, db->stride, db->modifier);
                if (db->egl_image) {
                    b->gpu.glGenTextures(1, &db->gl_tex);
                    b->gpu.glBindTexture(GL_TEXTURE_2D, db->gl_tex);
                    b->gpu.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    b->gpu.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    b->gpu.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, db->egl_image);
                }
            }
            if (db->gl_tex) {
                /* Both EGLImage textures (src dmabuf and dst Anland gralloc FBO)
                 * share row-0-at-top memory orientation in GLES2 FBO rendering,
                 * so only flip Y when ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT is set. */
                int flipy = (db->flags & 1) ? 1 : 0;
                ok = present_gpu_tex(b, slot, db->gl_tex, 0, flipy);
            }
        }
        if (!ok && slot->mapped) {
            if (!db->mapped) {
                if (!validate_dmabuf_plane(db->fd, db->width, db->height,
                                           db->offset, db->stride, &db->map_size, NULL))
                    return false;
                db->mapped = mmap(NULL, db->map_size, PROT_READ, MAP_SHARED, db->fd, 0);
                if (db->mapped == MAP_FAILED) db->mapped = NULL;
            }
            if (db->mapped) {
                struct dma_buf_sync s_in = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
                ioctl(db->fd, DMA_BUF_IOCTL_SYNC, &s_in);
                bool bgra = (db->format == DRM_FORMAT_ARGB8888 || db->format == DRM_FORMAT_XRGB8888);
                bool opaque = (db->format == DRM_FORMAT_XRGB8888 || db->format == DRM_FORMAT_XBGR8888);
                copy_image_to_slot_mmap(slot, (const uint8_t *)db->mapped + db->offset,
                                        db->width, db->height, db->stride, bgra, opaque);
                s_in.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                ioctl(db->fd, DMA_BUF_IOCTL_SYNC, &s_in);
                set_render_fence(b->anland, -1);
                ok = (trigger_refresh(b->anland) == 0);
            }
        }
    } else {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(sf->current_buf);
        if (shm) {
            b->last_buf_kind = "shm";
            int sw = wl_shm_buffer_get_width(shm);
            int sh = wl_shm_buffer_get_height(shm);
            int stride = wl_shm_buffer_get_stride(shm);
            if (sw <= 0 || sh <= 0 || (int64_t)stride < (int64_t)sw * 4)
                return false;
            if (orientation_mismatched((uint32_t)sw, (uint32_t)sh, slot->info.width, slot->info.height))
                return clear_slot_black(b, slot);
            uint32_t fmt = wl_shm_buffer_get_format(shm);
            bool bgra = (fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888);
            bool opaque = (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_XBGR8888);

            wl_shm_buffer_begin_access(shm);
            const uint8_t *pixels = wl_shm_buffer_get_data(shm);
            if (b->gpu_slots_ready && pixels) {
                struct gpu_api *g = &b->gpu;
                bool tight = (stride == sw * 4);
                bool padded_ok = (stride > sw * 4 && (stride % 4) == 0 &&
                                  g->has_unpack_row_length && g->glPixelStorei != NULL);
                if (tight || padded_ok) {
                    if (!g->shm_tex) {
                        g->glGenTextures(1, &g->shm_tex);
                        g->glBindTexture(GL_TEXTURE_2D, g->shm_tex);
                        g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                        g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                        g->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    }
                    g->glBindTexture(GL_TEXTURE_2D, g->shm_tex);
                    if (padded_ok)
                        g->glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
                    if (g->shm_tex_w != sw || g->shm_tex_h != sh) {
                        g->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, sw, sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                        g->shm_tex_w = sw;
                        g->shm_tex_h = sh;
                    } else {
                        g->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, sw, sh, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                    }
                    if (padded_ok)
                        g->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                    int swz = bgra ? (opaque ? 2 : 1) : (opaque ? 3 : 0);
                    ok = present_gpu_tex(b, slot, g->shm_tex, swz, 1);
                }
            }
            if (!ok && slot->mapped && pixels) {
                copy_image_to_slot_mmap(slot, pixels, (uint32_t)sw, (uint32_t)sh, (uint32_t)stride, bgra, opaque);
                set_render_fence(b->anland, -1);
                ok = (trigger_refresh(b->anland) == 0);
            }
            wl_shm_buffer_end_access(shm);
        }
    }
    return ok;
}

static void try_present(struct bridge *b) {
    if (!b->anland_connected || !b->buffer_ready_pending)
        return;
    struct surface *sf = b->active_surface;
    bool have_snapshot = b->has_last_frame_gpu || b->has_last_frame_cpu;
    bool want_surface = sf && sf->current_buf && (sf->dirty || b->need_initial_present);
    bool want_snapshot = b->need_initial_present && have_snapshot;
    if (!want_surface && !want_snapshot)
        return;

    int idx = get_selected_idx(b->anland);
    if (idx < 0 || idx >= b->slot_count) return;
    struct anland_slot *slot = &b->slots[idx];

    uint64_t t0 = now_ns();
    bool ok = false;
    bool was_initial = b->need_initial_present;
    const char *src_kind = "none";

    /* On reconnect after static screen (no client commits while locked), prefer our
     * immutable snapshot when dimensions match so we never read a Mesa-recycled buffer;
     * when Lipstick committed a newer frame while disconnected, present current_buf first. */
    bool prefer_snapshot = was_initial && want_snapshot && !b->updated_while_disconnected &&
                           ((b->gpu_slots_ready && b->has_last_frame_gpu &&
                             b->last_frame_w == slot->info.width && b->last_frame_h == slot->info.height) ||
                            (!b->gpu_slots_ready && b->has_last_frame_cpu &&
                             b->last_frame_cpu_w == slot->info.width && b->last_frame_cpu_h == slot->info.height));

    if (prefer_snapshot) {
        ok = present_last_frame_snapshot(b, slot);
        if (ok) src_kind = "snapshot";
    }
    if (!ok && want_surface) {
        ok = present_surface_buffer(b, sf, slot);
        if (ok) src_kind = "current_buf";
    }
    if (!ok && want_snapshot && !prefer_snapshot) {
        ok = present_last_frame_snapshot(b, slot);
        if (ok) src_kind = "snapshot_fallback";
    }

    if (ok) {
        uint64_t t1 = now_ns();
        uint64_t dt_us = (t1 - t0) / 1000ULL;
        b->lat_us[b->lat_pos] = dt_us;
        b->lat_pos = (b->lat_pos + 1) % LAT_RING_SIZE;
        if (b->lat_count < LAT_RING_SIZE) b->lat_count++;
        b->frames_presented++;
        b->last_present_ns = t1;
        b->last_slot_idx = idx;
        b->buffer_ready_pending = false;
        b->need_initial_present = false;
        b->updated_while_disconnected = false;
        if (sf) {
            sf->dirty = false;
            fire_frame_callbacks(sf);
            if (sf->current_buf && !sf->current_buf_released) {
                wl_buffer_send_release(sf->current_buf);
                sf->current_buf_released = true;
            }
            wl_display_flush_clients(b->dpy);
        }
        if (was_initial) {
            fprintf(stderr, "sfos-anland-bridge: restored frame on reconnect src=%s slot=%d res=%ux%u tier=%s\n",
                    src_kind, idx, slot->info.width, slot->info.height,
                    b->gpu_slots_ready ? "GPU_DMABUF" : "MMAP_NEON");
            fflush(stderr);
        }
        log_telemetry(b, false);
    }
}

/* Re-present the most recently rendered slot when Lipstick is idle so Anland's
 * 5-second wait_render_done() watchdog on primary displays never drops the
 * channel during static screens. */
static void present_idle_keepalive(struct bridge *b) {
    if (!b->anland_connected || !b->buffer_ready_pending)
        return;
    if (b->last_slot_idx < 0 || b->last_slot_idx >= b->slot_count)
        return;
    int idx = get_selected_idx(b->anland);
    if (idx < 0 || idx >= b->slot_count)
        return;
    if (b->last_slot_idx != idx) {
        struct anland_slot *src = &b->slots[b->last_slot_idx];
        struct anland_slot *dst = &b->slots[idx];
        if (b->gpu_slots_ready && src->gl_tex && dst->fbo) {
            if (present_gpu_tex(b, dst, src->gl_tex, 0, 0)) {
                b->buffer_ready_pending = false;
                b->last_present_ns = now_ns();
                b->last_slot_idx = idx;
            }
            return;
        }
        if (!src->mapped || !dst->mapped)
            return;
        size_t copy_bytes = src->map_size < dst->map_size ? src->map_size : dst->map_size;
        struct dma_buf_sync s_rd = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
        struct dma_buf_sync s_wr = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
        ioctl(src->fd, DMA_BUF_IOCTL_SYNC, &s_rd);
        ioctl(dst->fd, DMA_BUF_IOCTL_SYNC, &s_wr);
        memcpy(dst->mapped, src->mapped, copy_bytes);
        s_wr.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
        s_rd.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        ioctl(dst->fd, DMA_BUF_IOCTL_SYNC, &s_wr);
        ioctl(src->fd, DMA_BUF_IOCTL_SYNC, &s_rd);
    } else {
        struct anland_slot *cur = &b->slots[idx];
        if (!(b->gpu_slots_ready && cur->gl_tex && cur->fbo) && !cur->mapped)
            return;
    }
    set_render_fence(b->anland, -1);
    if (trigger_refresh(b->anland) == 0) {
        b->buffer_ready_pending = false;
        b->last_present_ns = now_ns();
        b->last_slot_idx = idx;
    }
}

/* ---------------- Forward declarations (clipboard / focus / switcher) ---------------- */
static void ensure_keyboard_focus(struct bridge *b, struct surface *sf);
static void sync_host_clipboard_for_client(struct bridge *b, struct wl_client *c);
static void handle_android_clipboard(struct bridge *b, const char *data, size_t len);
static void pump_anland_output(struct bridge *b);
static void flush_pending_android_clipboard(struct bridge *b);
static void start_switcher_swipe(struct bridge *b, bool from_right, const char *source);
static void stop_switcher_swipe(struct bridge *b);
static void cleanup_clipboard_io(struct bridge *b);

/* Async non-blocking MCE display wake/unlock on Anland consumer reconnect. */
static void wake_sailfish_mce_async(struct bridge *b) {
    uint64_t t = now_ns();
    if (b->last_mce_wake_ns && (t - b->last_mce_wake_ns) < 1000000000ULL)
        return;
    b->last_mce_wake_ns = t;
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        signal(SIGCHLD, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execl("/bin/sh", "sh", "-c",
              "dbus-send --system --type=method_call --dest=com.nokia.mce /com/nokia/mce/request "
              "com.nokia.mce.request.req_display_state_on; "
              "dbus-send --system --type=method_call --dest=com.nokia.mce /com/nokia/mce/request "
              "com.nokia.mce.request.req_tklock_mode_change string:unlocked; "
              "dbus-send --system --type=method_call --dest=com.nokia.mce /com/nokia/mce/request "
              "com.nokia.mce.request.req_display_blanking_pause",
              (char *)NULL);
        _exit(127);
    }
}

/* ---------------- Input forwarding (Anland -> Wayland wl_seat) ---------------- */
static void forward_input_event(struct bridge *b, const struct InputEvent *ev) {
    struct surface *sf = b->active_surface;
    uint32_t t = now_ms();

    switch (ev->type) {
    case INPUT_TYPE_TOUCH: {
        if (!sf) break;
        int32_t id = ev->touch.pointer_id;
        if (id < 0 || id >= 32) break;
        wl_fixed_t fx = wl_fixed_from_double(ev->touch.x);
        wl_fixed_t fy = wl_fixed_from_double(ev->touch.y);
        if (ev->touch.action == INPUT_ACTION_DOWN)
            ensure_keyboard_focus(b, sf);
        struct client_res *cr;
        wl_list_for_each(cr, &b->touch_resources, link) {
            if (wl_resource_get_client(cr->res) != wl_resource_get_client(sf->res))
                continue;
            if (ev->touch.action == INPUT_ACTION_DOWN) {
                uint32_t ser = wl_display_next_serial(b->dpy);
                wl_touch_send_down(cr->res, ser, t, sf->res, id, fx, fy);
                b->touch_down[id] = true;
            } else if (ev->touch.action == INPUT_ACTION_MOVE) {
                if (!b->touch_down[id]) {
                    uint32_t ser = wl_display_next_serial(b->dpy);
                    wl_touch_send_down(cr->res, ser, t, sf->res, id, fx, fy);
                    b->touch_down[id] = true;
                } else {
                    wl_touch_send_motion(cr->res, t, id, fx, fy);
                }
            } else if (ev->touch.action == INPUT_ACTION_UP) {
                uint32_t ser = wl_display_next_serial(b->dpy);
                wl_touch_send_up(cr->res, ser, t, id);
                b->touch_down[id] = false;
            } else {
                wl_touch_send_cancel(cr->res);
                memset(b->touch_down, 0, sizeof(b->touch_down));
            }
        }
        break;
    }
    case INPUT_TYPE_TOUCH_FRAME: {
        struct client_res *cr;
        wl_list_for_each(cr, &b->touch_resources, link)
            wl_touch_send_frame(cr->res);
        break;
    }
    case INPUT_TYPE_KEY: {
        /* Dedicated Sailfish Switcher trigger keys from Android edge-back gesture:
         * KEY_HOMEPAGE (172) -> left-edge Switcher swipe
         * KEY_DASHBOARD (204) -> right-edge Switcher swipe */
        if (ev->key.keycode == EVDEV_KEY_HOMEPAGE || ev->key.keycode == EVDEV_KEY_DASHBOARD) {
            if (ev->key.action == INPUT_ACTION_DOWN) {
                start_switcher_swipe(b, ev->key.keycode == EVDEV_KEY_DASHBOARD, "anland_key");
            }
            break;
        }
        if (!sf) break;
        ensure_keyboard_focus(b, sf);
        uint32_t ser = wl_display_next_serial(b->dpy);
        /* Anland sends INPUT_ACTION_DOWN (0) on key press, INPUT_ACTION_UP (1) on release. */
        uint32_t state = (ev->key.action == INPUT_ACTION_DOWN)
                ? WL_KEYBOARD_KEY_STATE_PRESSED
                : WL_KEYBOARD_KEY_STATE_RELEASED;
        struct client_res *cr;
        wl_list_for_each(cr, &b->kbd_resources, link) {
            if (wl_resource_get_client(cr->res) != wl_resource_get_client(sf->res))
                continue;
            wl_keyboard_send_key(cr->res, ser, t, (uint32_t)ev->key.keycode, state);
        }
        break;
    }
    case INPUT_TYPE_POINTER_MOTION: {
        if (!sf) break;
        struct client_res *cr;
        wl_list_for_each(cr, &b->ptr_resources, link) {
            if (wl_resource_get_client(cr->res) != wl_resource_get_client(sf->res))
                continue;
            wl_pointer_send_motion(cr->res, t, wl_fixed_from_double(ev->pointer_motion.x),
                                   wl_fixed_from_double(ev->pointer_motion.y));
        }
        break;
    }
    case INPUT_TYPE_POINTER_BUTTON: {
        if (!sf) break;
        uint32_t ser = wl_display_next_serial(b->dpy);
        struct client_res *cr;
        wl_list_for_each(cr, &b->ptr_resources, link) {
            if (wl_resource_get_client(cr->res) != wl_resource_get_client(sf->res))
                continue;
            wl_pointer_send_button(cr->res, ser, t, ev->pointer_button.button,
                                   ev->pointer_button.pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                                              : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        break;
    }
    case INPUT_TYPE_DISPLAY_REFRESH:
        if (ev->display.refresh_mhz >= 30000 && ev->display.refresh_mhz <= 240000) {
            b->refresh_mhz = ev->display.refresh_mhz;
            broadcast_output_geometry(b);
        }
        break;
    case INPUT_TYPE_CLIPBOARD: {
        uint32_t sz = ev->clipboard.size;
        if (sz == 0) {
            handle_android_clipboard(b, "", 0);
        } else if (sz <= CLIP_MAX_BYTES) {
            char *buf = malloc((size_t)sz + 1);
            if (buf) {
                if (poll_input_event_extend_data(b->anland, buf, sz, 500) == 1) {
                    buf[sz] = '\0';
                    handle_android_clipboard(b, buf, sz);
                }
                free(buf);
            }
        } else if (sz <= (4u << 20)) {
            char *buf = malloc(sz);
            if (buf) {
                poll_input_event_extend_data(b->anland, buf, sz, 500);
                free(buf);
            }
        }
        break;
    }
    case INPUT_TYPE_TEXT_INPUT: {
        uint32_t sz = ev->text_input.size;
        if (sz > 0 && sz <= (4u << 20)) {
            char *buf = malloc(sz + 1);
            if (buf) {
                poll_input_event_extend_data(b->anland, buf, sz, 200);
                free(buf);
            }
        }
        break;
    }
    case INPUT_TYPE_RESOURCE: {
        if (ev->resource.fdnum > 0 && ev->resource.fdnum <= 16) {
            int fds[16], got = 0;
            if (poll_input_event_extend_fds(b->anland, fds, (int)ev->resource.fdnum, &got, 200) > 0) {
                for (int i = 0; i < got; i++) close(fds[i]);
            }
        }
        break;
    }
    default:
        break;
    }
}

/* ---------------- Anland connection & event-loop hooks ---------------- */
static void detach_anland_sources(struct bridge *b) {
    bool was_connected = b->anland_connected;
    if (was_connected && b->slot_count > 0 && b->last_slot_idx >= 0) {
        capture_last_frame_snapshot(b);
    }
    if (b->ready_src) { wl_event_source_remove(b->ready_src); b->ready_src = NULL; }
    if (b->data_src)  { wl_event_source_remove(b->data_src);  b->data_src = NULL; }
    b->anland_connected = false;
    b->buffer_ready_pending = false;
    b->need_initial_present = false;
    if (was_connected)
        b->updated_while_disconnected = false;
    b->data_want_write = false;
    b->last_slot_idx = -1;
    release_anland_slots(b);
    if (was_connected && b->timer_src) {
        wl_event_source_timer_update(b->timer_src, 15);
    }
}

/* CRITICAL: Called BEFORE libdisplay_producer closes buf_ready_efd / data_fd,
 * so wl_event_source_remove() cleanly deletes them from epoll before close(). */
static void on_anland_pre_release(void *ud) {
    struct bridge *b = ud;
    detach_anland_sources(b);
}

static void on_anland_fallback(void *ud) {
    struct bridge *b = ud;
    fprintf(stderr, "sfos-anland-bridge: Anland consumer disconnected, entering fallback\n");
    fflush(stderr);
    detach_anland_sources(b);
}

static int on_ready_fd(int fd, uint32_t mask, void *ud) {
    struct bridge *b = ud;
    if (!b->anland || !b->anland_connected || fd != get_buffer_ready_fd(b->anland))
        return 0;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        force_fallback(b->anland);
        return 0;
    }
    uint64_t v = 0;
    if (read(fd, &v, sizeof(v)) == (ssize_t)sizeof(v) && v > 0) {
        b->buffer_ready_pending = true;
        try_present(b);
    }
    return 0;
}

static int on_data_fd(int fd, uint32_t mask, void *ud) {
    struct bridge *b = ud;
    if (!b->anland || !b->anland_connected || fd != get_data_fd(b->anland))
        return 0;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        force_fallback(b->anland);
        return 0;
    }
    if (mask & WL_EVENT_WRITABLE) {
        pump_anland_output(b);
        if (!b->anland || !b->anland_connected)
            return 0;
    }
    if (!(mask & WL_EVENT_READABLE))
        return 0;
    bool got_input = false;
    for (int i = 0; i < 64; i++) {
        if (!b->anland || !b->anland_connected)
            break;
        struct InputEvent ev;
        int rc = poll_input_event(b->anland, &ev, 0);
        if (rc == 1) {
            forward_input_event(b, &ev);
            got_input = true;
        } else if (rc == 0) {
            break;
        } else {
            force_fallback(b->anland);
            break;
        }
    }
    if (got_input)
        wl_display_flush_clients(b->dpy);
    return 0;
}

static bool read_bridge_viewport_env(uint32_t *out_w, uint32_t *out_h, uint32_t *out_mhz) {
    FILE *fp = fopen("/run/sfos-bridge/display_geometry.env", "r");
    if (!fp) return false;
    uint32_t w = 0, h = 0, mhz = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        unsigned val = 0;
        if (sscanf(line, "SFOS_VIEWPORT_W=%u", &val) == 1 && val >= 120 && val <= 8192)
            w = val;
        else if (sscanf(line, "SFOS_VIEWPORT_H=%u", &val) == 1 && val >= 120 && val <= 8192)
            h = val;
        else if (sscanf(line, "SFOS_REFRESH_MHZ=%u", &val) == 1 && val >= 30000 && val <= 240000)
            mhz = val;
    }
    fclose(fp);
    if (out_mhz && mhz) *out_mhz = mhz;
    if (w && h) {
        *out_w = w;
        *out_h = h;
        return true;
    }
    return false;
}

static int on_anland_timer(void *ud) {
    struct bridge *b = ud;
    if (!b->anland_connected) {
        uint32_t ew = 0, eh = 0, emhz = 0;
        if (read_bridge_viewport_env(&ew, &eh, &emhz) &&
            (ew != b->width || eh != b->height || (emhz && emhz != b->refresh_mhz))) {
            b->width = ew;
            b->height = eh;
            if (emhz) b->refresh_mhz = emhz;
            broadcast_output_geometry(b);
        }
    }
    if (!b->anland || !is_daemon_alive(b->anland)) {
        if (b->anland) {
            detach_anland_sources(b);
            disconnect(b->anland);
            b->anland = NULL;
        }
        if (connect_to_deamon_deferred(&b->anland, b->anland_sock) == 0) {
            set_pre_release_callback(b->anland, on_anland_pre_release, b);
            set_fallback_callback(b->anland, on_anland_fallback, b);
            uint32_t w = 0, h = 0, fmt = 0, ref = 0;
            if (get_screen_info(b->anland, &w, &h, &fmt, &ref) == 0 && w && h) {
                bool changed = (w != b->width || h != b->height);
                b->width = w;
                b->height = h;
                b->format = fmt;
                b->refresh_mhz = ref ? ref : 60000;
                if (changed) broadcast_output_geometry(b);
            }
            fprintf(stderr, "sfos-anland-bridge: connected to daemon %s (%ux%u)\n",
                    b->anland_sock, b->width, b->height);
            fflush(stderr);
        }
    }
    if (b->anland && is_fallback(b->anland)) {
        if (try_exit_fallback(b->anland) == 0) {
            uint32_t w = 0, h = 0, fmt = 0, ref = 0;
            if (get_screen_info(b->anland, &w, &h, &fmt, &ref) == 0 && w && h) {
                bool changed = (w != b->width || h != b->height);
                b->width = w;
                b->height = h;
                b->format = fmt;
                b->refresh_mhz = ref ? ref : 60000;
                if (changed) broadcast_output_geometry(b);
            }
            detach_anland_sources(b);
            if (import_anland_slots(b)) {
                int rfd = get_buffer_ready_fd(b->anland);
                int dfd = get_data_fd(b->anland);
                if (rfd >= 0)
                    b->ready_src = wl_event_loop_add_fd(b->loop, rfd, WL_EVENT_READABLE, on_ready_fd, b);
                if (dfd >= 0)
                    b->data_src = wl_event_loop_add_fd(b->loop, dfd, WL_EVENT_READABLE, on_data_fd, b);
                b->anland_connected = true;
                b->need_initial_present = true;
                wake_sailfish_mce_async(b);
                flush_pending_android_clipboard(b);
                if (b->active_surface) {
                    b->active_surface->dirty = true;
                    /* Unstick any frame callback that waited across disconnect. */
                    fire_frame_callbacks(b->active_surface);
                    wl_display_flush_clients(b->dpy);
                }
                if (rfd >= 0) {
                    uint64_t v = 0;
                    if (read(rfd, &v, sizeof(v)) == (ssize_t)sizeof(v) && v > 0)
                        b->buffer_ready_pending = true;
                }
                try_present(b);
            } else {
                force_fallback(b->anland);
            }
        }
    }
    if (b->anland_connected && b->anland && pending_output_bytes(b->anland) > 0) {
        pump_anland_output(b);
    }
    /* Optional idle keepalive (disabled by default when using our unified
     * Anland consumer which waits cleanly on idle static frames without 5s drops). */
    if (b->anland_connected && b->buffer_ready_pending) {
        bool want_surface = b->active_surface && b->active_surface->dirty && b->active_surface->current_buf;
        bool want_initial = b->need_initial_present &&
                            (b->has_last_frame_gpu || b->has_last_frame_cpu ||
                             (b->active_surface && b->active_surface->current_buf));
        if (want_surface || want_initial) {
            try_present(b);
        } else if (b->keepalive_ms > 0 && b->last_present_ns &&
                   (now_ns() - b->last_present_ns) >= (uint64_t)b->keepalive_ms * 1000000ULL) {
            present_idle_keepalive(b);
        }
    }
    /* Keep client frame callbacks ticking gently while headless (no consumer attached),
     * while retaining active_surface's latest current_buf unreleased so reconnect
     * never reads post-release client memory. */
    if (!b->anland_connected && b->active_surface) {
        fire_frame_callbacks(b->active_surface);
        wl_display_flush_clients(b->dpy);
    }
    int next_ms = b->anland_connected ? 250 :
                  ((b->anland && get_data_fd(b->anland) >= 0) ? 5 : 25);
    wl_event_source_timer_update(b->timer_src, next_ms);
    return 0;
}

/* ---------------- Wayland zwp_linux_dmabuf_v1 implementation ---------------- */
static void dmabuf_buffer_destroy(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    wl_resource_destroy(res);
}
static const struct wl_buffer_interface dmabuf_buf_impl = {
    .destroy = dmabuf_buffer_destroy,
};

static bool is_dmabuf_resource(struct wl_resource *res) {
    return res && wl_resource_instance_of(res, &wl_buffer_interface, &dmabuf_buf_impl);
}

static void dmabuf_buf_destructor(struct wl_resource *res) {
    struct dmabuf_buffer *db = wl_resource_get_user_data(res);
    if (!db) return;
    if (g_bridge && g_bridge->gpu.ready) {
        if (db->gl_tex) g_bridge->gpu.glDeleteTextures(1, &db->gl_tex);
        if (db->egl_image) g_bridge->gpu.eglDestroyImageKHR(g_bridge->gpu.dpy, db->egl_image);
    }
    if (db->mapped && db->mapped != MAP_FAILED) munmap(db->mapped, db->map_size);
    if (db->fd >= 0) close(db->fd);
    free(db);
}

static bool client_is_authorized(struct wl_client *c) {
    if (!c) return false;
    pid_t pid = -1;
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    wl_client_get_credentials(c, &pid, &uid, &gid);
    return (uid == 0 || uid == 100000);
}

static void on_wl_client_created(struct wl_listener *l, void *data) {
    (void)l;
    struct wl_client *client = data;
    if (!client_is_authorized(client)) {
        pid_t pid = -1;
        uid_t uid = (uid_t)-1;
        gid_t gid = (gid_t)-1;
        wl_client_get_credentials(client, &pid, &uid, &gid);
        fprintf(stderr, "sfos-anland-bridge: rejected unauthorized Wayland client uid=%u gid=%u pid=%d\n",
                (unsigned)uid, (unsigned)gid, (int)pid);
        fflush(stderr);
        wl_client_destroy(client);
    }
}

static bool can_claim_active_surface(struct bridge *b, struct surface *sf) {
    if (!b || !sf || !sf->res) return false;
    struct wl_client *new_c = wl_resource_get_client(sf->res);
    if (!client_is_authorized(new_c)) return false;
    if (!b->active_surface || b->active_surface == sf) return true;
    /* Prevent secondary Wayland clients from hijacking an active mapped Lipstick surface. */
    if (b->active_surface->res && b->active_surface->has_committed_buf) {
        struct wl_client *cur_c = wl_resource_get_client(b->active_surface->res);
        if (cur_c && cur_c != new_c)
            return false;
    }
    return true;
}

static void params_destroy(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    wl_resource_destroy(res);
}
static void params_add(struct wl_client *c, struct wl_resource *res, int32_t fd,
                       uint32_t plane_idx, uint32_t offset, uint32_t stride,
                       uint32_t mod_hi, uint32_t mod_lo) {
    (void)c;
    struct dmabuf_params *p = wl_resource_get_user_data(res);
    if (!p || p->used) {
        close(fd);
        if (p && p->used)
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                                   "params already used");
        return;
    }
    if (plane_idx == 0) {
        if (p->has_plane0) {
            close(fd);
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                                   "plane 0 already set");
            return;
        }
        p->fd = fd;
        p->offset = offset;
        p->stride = stride;
        p->modifier = ((uint64_t)mod_hi << 32) | (uint64_t)mod_lo;
        p->has_plane0 = true;
    } else {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                               "only single-plane formats supported");
    }
}
static void params_do_create(struct wl_client *c, struct wl_resource *res,
                             uint32_t buf_id, int32_t w, int32_t h,
                             uint32_t fmt, uint32_t flags, bool immed) {
    struct dmabuf_params *p = wl_resource_get_user_data(res);
    if (!p) return;
    if (p->used) {
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params already used");
        return;
    }
    p->used = true;
    if (!p->has_plane0 || p->fd < 0) {
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                               "missing plane 0");
        return;
    }
    size_t verified_map_size = 0;
    uint32_t val_err = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS;
    if (w <= 0 || h <= 0 ||
        !validate_dmabuf_plane(p->fd, (uint32_t)w, (uint32_t)h,
                               p->offset, p->stride, &verified_map_size, &val_err)) {
        close(p->fd);
        p->fd = -1;
        if (immed) {
            wl_resource_post_error(res, val_err, "invalid dmabuf dimensions, stride, or size");
        } else {
            wl_resource_post_event(res, 1); /* failed */
        }
        return;
    }
    struct dmabuf_buffer *db = calloc(1, sizeof(*db));
    if (!db) {
        close(p->fd);
        p->fd = -1;
        wl_client_post_no_memory(c);
        return;
    }
    db->fd = p->fd;
    p->fd = -1;
    db->width = (uint32_t)w;
    db->height = (uint32_t)h;
    db->offset = p->offset;
    db->stride = p->stride;
    db->format = fmt;
    db->modifier = p->modifier;
    db->flags = flags;
    db->map_size = verified_map_size;
    db->resource = wl_resource_create(c, &wl_buffer_interface, 1, buf_id);
    if (!db->resource) {
        close(db->fd);
        free(db);
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(db->resource, &dmabuf_buf_impl, db, dmabuf_buf_destructor);
    if (!immed)
        wl_resource_post_event(res, 0, db->resource); /* created */
}
static void params_create(struct wl_client *c, struct wl_resource *res,
                          int32_t w, int32_t h, uint32_t fmt, uint32_t flags) {
    params_do_create(c, res, 0, w, h, fmt, flags, false);
}
static void params_create_immed(struct wl_client *c, struct wl_resource *res,
                                uint32_t buf_id, int32_t w, int32_t h,
                                uint32_t fmt, uint32_t flags) {
    params_do_create(c, res, buf_id, w, h, fmt, flags, true);
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*add)(struct wl_client *, struct wl_resource *, int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*create)(struct wl_client *, struct wl_resource *, int32_t, int32_t, uint32_t, uint32_t);
    void (*create_immed)(struct wl_client *, struct wl_resource *, uint32_t, int32_t, int32_t, uint32_t, uint32_t);
} dmabuf_params_impl = {
    params_destroy, params_add, params_create, params_create_immed
};

static void params_destructor(struct wl_resource *res) {
    struct dmabuf_params *p = wl_resource_get_user_data(res);
    if (p) {
        if (p->fd >= 0) close(p->fd);
        free(p);
    }
}
static void dmabuf_destroy(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    wl_resource_destroy(res);
}
static void dmabuf_create_params(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct bridge *b = wl_resource_get_user_data(res);
    struct dmabuf_params *p = calloc(1, sizeof(*p));
    if (!p) { wl_client_post_no_memory(c); return; }
    p->b = b;
    p->fd = -1;
    p->resource = wl_resource_create(c, &zwp_linux_buffer_params_v1_interface,
                                     wl_resource_get_version(res), id);
    if (!p->resource) {
        free(p);
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(p->resource, &dmabuf_params_impl, p, params_destructor);
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*create_params)(struct wl_client *, struct wl_resource *, uint32_t);
} dmabuf_impl = { dmabuf_destroy, dmabuf_create_params };

static void bind_dmabuf(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct wl_resource *res = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, ver < 3 ? ver : 3, id);
    if (!res) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(res, &dmabuf_impl, data, NULL);
    static const uint32_t fmts[] = {
        DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
        DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888,
    };
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        wl_resource_post_event(res, 0, fmts[i]); /* format */
        if (ver >= 3) {
            wl_resource_post_event(res, 1, fmts[i], 0u, 0u); /* LINEAR */
            wl_resource_post_event(res, 1, fmts[i],
                                   (uint32_t)(DRM_FORMAT_MOD_INVALID >> 32),
                                   (uint32_t)(DRM_FORMAT_MOD_INVALID & 0xffffffffU));
        }
    }
}

/* ---------------- Wayland wl_compositor / wl_surface / wl_shell / xdg ---------------- */
static void frame_cb_destructor(struct wl_resource *res) {
    struct frame_cb *cb = wl_resource_get_user_data(res);
    if (cb) { wl_list_remove(&cb->link); free(cb); }
}

static void on_pending_buf_destroy(struct wl_listener *l, void *data) {
    (void)data;
    struct surface *sf = wl_container_of(l, sf, pending_buf_destroy);
    sf->pending_buf = NULL;
    sf->pending_buf_has_listener = false;
}

static void on_buf_destroy(struct wl_listener *l, void *data) {
    (void)data;
    struct surface *sf = wl_container_of(l, sf, current_buf_destroy);
    sf->current_buf = NULL;
    sf->current_buf_has_listener = false;
    sf->current_buf_released = true;
}

static void surf_destroy(struct wl_client *c, struct wl_resource *res) { (void)c; wl_resource_destroy(res); }
static void surf_attach(struct wl_client *c, struct wl_resource *res, struct wl_resource *buf, int32_t x, int32_t y) {
    (void)c; (void)x; (void)y;
    struct surface *sf = wl_resource_get_user_data(res);
    if (!sf) return;
    if (sf->pending_buf_has_listener) {
        wl_list_remove(&sf->pending_buf_destroy.link);
        sf->pending_buf_has_listener = false;
    }
    sf->pending_buf = buf;
    sf->has_pending_attach = true;
    if (buf) {
        sf->pending_buf_destroy.notify = on_pending_buf_destroy;
        wl_resource_add_destroy_listener(buf, &sf->pending_buf_destroy);
        sf->pending_buf_has_listener = true;
    }
}
static void surf_damage(struct wl_client *c, struct wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)x; (void)y; (void)w; (void)h;
    struct surface *sf = wl_resource_get_user_data(res);
    if (sf) sf->dirty = true;
}
static void surf_frame(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct surface *sf = wl_resource_get_user_data(res);
    if (!sf) return;
    struct frame_cb *cb = calloc(1, sizeof(*cb));
    if (!cb) { wl_client_post_no_memory(c); return; }
    cb->res = wl_resource_create(c, &wl_callback_interface, 1, id);
    if (!cb->res) {
        free(cb);
        wl_client_post_no_memory(c);
        return;
    }
    wl_list_insert(sf->pending_cbs.prev, &cb->link);
    wl_resource_set_implementation(cb->res, NULL, cb, frame_cb_destructor);
}
static void surf_set_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) { (void)c;(void)r;(void)reg; }
static void surf_set_input(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) { (void)c;(void)r;(void)reg; }
static void surf_set_transform(struct wl_client *c, struct wl_resource *r, int32_t t) { (void)c;(void)r;(void)t; }
static void surf_set_scale(struct wl_client *c, struct wl_resource *r, int32_t s) { (void)c;(void)r;(void)s; }
static void surf_damage_buf(struct wl_client *c, struct wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h) {
    surf_damage(c, res, x, y, w, h);
}
static void surf_commit(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    struct surface *sf = wl_resource_get_user_data(res);
    if (!sf) return;
    struct bridge *b = sf->b;

    if (sf->has_pending_attach) {
        if (sf->pending_buf_has_listener) {
            wl_list_remove(&sf->pending_buf_destroy.link);
            sf->pending_buf_has_listener = false;
        }
        sf->has_pending_attach = false;

        if (sf->pending_buf) {
            if (sf->current_buf && sf->current_buf != sf->pending_buf && !sf->current_buf_released) {
                wl_buffer_send_release(sf->current_buf);
                sf->current_buf_released = true;
            }
            if (sf->current_buf_has_listener) {
                wl_list_remove(&sf->current_buf_destroy.link);
                sf->current_buf_has_listener = false;
            }
            sf->current_buf = sf->pending_buf;
            sf->pending_buf = NULL;
            sf->current_buf_released = false;
            sf->current_buf_destroy.notify = on_buf_destroy;
            wl_resource_add_destroy_listener(sf->current_buf, &sf->current_buf_destroy);
            sf->current_buf_has_listener = true;
            sf->dirty = true;

            int bw = 0, bh = 0;
            if (is_dmabuf_resource(sf->current_buf)) {
                struct dmabuf_buffer *db = wl_resource_get_user_data(sf->current_buf);
                if (db) { bw = (int)db->width; bh = (int)db->height; }
            } else {
                struct wl_shm_buffer *shm = wl_shm_buffer_get(sf->current_buf);
                if (shm) { bw = wl_shm_buffer_get_width(shm); bh = wl_shm_buffer_get_height(shm); }
            }
            if (bw > 0 && bh > 0) {
                sf->width = bw;
                sf->height = bh;
            }

            bool is_main_window = (sf->shell_res != NULL || sf->xdg_top_res != NULL ||
                                   (bw >= 64 && bh >= 64));
            if (is_main_window && can_claim_active_surface(b, sf)) {
                sf->has_committed_buf = true;
                b->active_surface = sf;
                if (!b->anland_connected)
                    b->updated_while_disconnected = true;
                ensure_keyboard_focus(b, sf);
                sync_host_clipboard_for_client(b, wl_resource_get_client(sf->res));
            }
        } else {
            /* attach(NULL) + commit() (or pending_buf destroyed before commit):
             * detach and release current_buf cleanly. */
            if (sf->current_buf) {
                if (!sf->current_buf_released) {
                    wl_buffer_send_release(sf->current_buf);
                    sf->current_buf_released = true;
                }
                if (sf->current_buf_has_listener) {
                    wl_list_remove(&sf->current_buf_destroy.link);
                    sf->current_buf_has_listener = false;
                }
                sf->current_buf = NULL;
            }
            sf->has_committed_buf = false;
            sf->dirty = false;
            sf->width = 0;
            sf->height = 0;
        }
    }

    wl_list_insert_list(sf->committed_cbs.prev, &sf->pending_cbs);
    wl_list_init(&sf->pending_cbs);

    if (b->anland_connected) {
        if (sf == b->active_surface) {
            try_present(b);
        } else {
            fire_frame_callbacks(sf);
            if (sf->current_buf && !sf->current_buf_released) {
                wl_buffer_send_release(sf->current_buf);
                sf->current_buf_released = true;
                sf->dirty = false;
            }
        }
    } else {
        fire_frame_callbacks(sf);
        /* Keep active_surface's latest current_buf unreleased while disconnected
         * so reconnect presents an immutable buffer; release secondary surfaces promptly. */
        if (sf != b->active_surface && sf->current_buf && !sf->current_buf_released) {
            wl_buffer_send_release(sf->current_buf);
            sf->current_buf_released = true;
            sf->dirty = false;
        }
        wl_display_flush_clients(b->dpy);
    }
}
static const struct wl_surface_interface surf_impl = {
    .destroy = surf_destroy,
    .attach = surf_attach,
    .damage = surf_damage,
    .frame = surf_frame,
    .set_opaque_region = surf_set_opaque,
    .set_input_region = surf_set_input,
    .commit = surf_commit,
    .set_buffer_transform = surf_set_transform,
    .set_buffer_scale = surf_set_scale,
    .damage_buffer = surf_damage_buf,
};

static void surf_destructor(struct wl_resource *res) {
    struct surface *sf = wl_resource_get_user_data(res);
    if (!sf) return;
    struct client_res *kcr;
    wl_list_for_each(kcr, &sf->b->kbd_resources, link) {
        if (kcr->focused_surf == res)
            kcr->focused_surf = NULL;
    }
    if (sf->b->active_surface == sf) {
        stop_switcher_swipe(sf->b);
        sf->b->active_surface = NULL;
        struct surface *cand;
        wl_list_for_each(cand, &sf->b->surfaces, link) {
            if (cand != sf && cand->res && client_is_authorized(wl_resource_get_client(cand->res)) &&
                (cand->shell_res || cand->xdg_top_res || cand->has_committed_buf)) {
                sf->b->active_surface = cand;
                break;
            }
        }
    }
    if (sf->pending_buf_has_listener) {
        wl_list_remove(&sf->pending_buf_destroy.link);
        sf->pending_buf_has_listener = false;
    }
    if (sf->current_buf_has_listener) {
        wl_list_remove(&sf->current_buf_destroy.link);
        sf->current_buf_has_listener = false;
    }
    struct frame_cb *cb, *tmp;
    wl_list_for_each_safe(cb, tmp, &sf->pending_cbs, link) wl_resource_destroy(cb->res);
    wl_list_for_each_safe(cb, tmp, &sf->committed_cbs, link) wl_resource_destroy(cb->res);
    wl_list_remove(&sf->link);
    free(sf);
}

static void reg_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void reg_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void reg_sub(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static const struct wl_region_interface region_impl = { reg_destroy, reg_add, reg_sub };

static void comp_create_surface(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct bridge *b = wl_resource_get_user_data(res);
    struct surface *sf = calloc(1, sizeof(*sf));
    if (!sf) { wl_client_post_no_memory(c); return; }
    sf->b = b;
    wl_list_init(&sf->pending_cbs);
    wl_list_init(&sf->committed_cbs);
    sf->res = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(res), id);
    if (!sf->res) {
        free(sf);
        wl_client_post_no_memory(c);
        return;
    }
    wl_list_insert(b->surfaces.prev, &sf->link);
    wl_resource_set_implementation(sf->res, &surf_impl, sf, surf_destructor);
}
static void comp_create_region(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    (void)res;
    struct wl_resource *r = wl_resource_create(c, &wl_region_interface, 1, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &region_impl, NULL, NULL);
}
static const struct wl_compositor_interface comp_impl = { comp_create_surface, comp_create_region };
static void bind_compositor(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, ver < 4 ? ver : 4, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &comp_impl, data, NULL);
}

/* wl_shell (Qt 5.6.3 / Sailfish Lipstick) */
static void sh_pong(struct wl_client *c, struct wl_resource *r, uint32_t s) { (void)c;(void)r;(void)s; }
static void sh_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *st, uint32_t s) { (void)c;(void)r;(void)st;(void)s; }
static void sh_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *st, uint32_t s, uint32_t e) { (void)c;(void)r;(void)st;(void)s;(void)e; }
static void sh_set_toplevel(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct surface *sf = wl_resource_get_user_data(r);
    if (sf) {
        if (can_claim_active_surface(sf->b, sf)) {
            sf->b->active_surface = sf;
            ensure_keyboard_focus(sf->b, sf);
        }
        uint32_t w = sf->b->width ? sf->b->width : 1220;
        uint32_t h = sf->b->height ? sf->b->height : 2712;
        wl_shell_surface_send_configure(r, 0, (int32_t)w, (int32_t)h);
    }
}
static void sh_set_transient(struct wl_client *c, struct wl_resource *r, struct wl_resource *p, int32_t x, int32_t y, uint32_t f) { (void)c;(void)r;(void)p;(void)x;(void)y;(void)f; }
static void sh_set_fullscreen(struct wl_client *c, struct wl_resource *r, uint32_t m, uint32_t fr, struct wl_resource *o) { (void)m;(void)fr;(void)o; sh_set_toplevel(c, r); }
static void sh_set_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *st, uint32_t s, struct wl_resource *p, int32_t x, int32_t y, uint32_t f) { (void)c;(void)r;(void)st;(void)s;(void)p;(void)x;(void)y;(void)f; }
static void sh_set_maximized(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { (void)o; sh_set_toplevel(c, r); }
static void sh_set_title(struct wl_client *c, struct wl_resource *r, const char *t) { (void)c;(void)r;(void)t; }
static void sh_set_class(struct wl_client *c, struct wl_resource *r, const char *cl) { (void)c;(void)r;(void)cl; }
static const struct wl_shell_surface_interface shell_surf_impl = {
    sh_pong, sh_move, sh_resize, sh_set_toplevel, sh_set_transient,
    sh_set_fullscreen, sh_set_popup, sh_set_maximized, sh_set_title, sh_set_class,
};
static void sh_surf_destructor(struct wl_resource *r) {
    struct surface *sf = wl_resource_get_user_data(r);
    if (sf && sf->shell_res == r) sf->shell_res = NULL;
}
static void shell_get_shell_surface(struct wl_client *c, struct wl_resource *res, uint32_t id, struct wl_resource *surf_res) {
    (void)res;
    struct surface *sf = wl_resource_get_user_data(surf_res);
    struct wl_resource *r = wl_resource_create(c, &wl_shell_surface_interface, 1, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &shell_surf_impl, sf, sh_surf_destructor);
    if (sf) sf->shell_res = r;
}
static const struct wl_shell_interface shell_impl = { shell_get_shell_surface };
static void bind_shell(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    (void)ver;
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct wl_resource *r = wl_resource_create(c, &wl_shell_interface, 1, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &shell_impl, data, NULL);
}

/* xdg_wm_base (modern Wayland clients - properly typed implementations, no function-pointer cast UB) */
static void xdg_noop(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void xdg_noop_obj(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { (void)c;(void)r;(void)o; }
static void xdg_noop_str(struct wl_client *c, struct wl_resource *r, const char *s) { (void)c;(void)r;(void)s; }
static void xdg_noop_u(struct wl_client *c, struct wl_resource *r, uint32_t u) { (void)c;(void)r;(void)u; }
static void xdg_noop_ii(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b) { (void)c;(void)r;(void)a;(void)b; }
static void xdg_noop_iiii(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b, int32_t w, int32_t h) { (void)c;(void)r;(void)a;(void)b;(void)w;(void)h; }
static void xdg_noop_ou(struct wl_client *c, struct wl_resource *r, struct wl_resource *o, uint32_t u) { (void)c;(void)r;(void)o;(void)u; }
static void xdg_noop_ouu(struct wl_client *c, struct wl_resource *r, struct wl_resource *o, uint32_t u1, uint32_t u2) { (void)c;(void)r;(void)o;(void)u1;(void)u2; }
static void xdg_noop_ouii(struct wl_client *c, struct wl_resource *r, struct wl_resource *o, uint32_t u, int32_t x, int32_t y) { (void)c;(void)r;(void)o;(void)u;(void)x;(void)y; }
static void xdg_destroy_res(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }

static void xdg_pos_destructor(struct wl_resource *r) {
    struct xdg_pos_state *ps = wl_resource_get_user_data(r);
    free(ps);
}
static void xdg_pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
    (void)c;
    struct xdg_pos_state *ps = wl_resource_get_user_data(r);
    if (ps) { ps->width = w; ps->height = h; }
}
static void xdg_pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)w; (void)h;
    struct xdg_pos_state *ps = wl_resource_get_user_data(r);
    if (ps) { ps->x = x; ps->y = y; }
}
static void xdg_pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
    (void)c;
    struct xdg_pos_state *ps = wl_resource_get_user_data(r);
    if (ps) { ps->x += x; ps->y += y; }
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*set_size)(struct wl_client *, struct wl_resource *, int32_t, int32_t);
    void (*set_anchor_rect)(struct wl_client *, struct wl_resource *, int32_t, int32_t, int32_t, int32_t);
    void (*set_anchor)(struct wl_client *, struct wl_resource *, uint32_t);
    void (*set_gravity)(struct wl_client *, struct wl_resource *, uint32_t);
    void (*set_constraint_adjustment)(struct wl_client *, struct wl_resource *, uint32_t);
    void (*set_offset)(struct wl_client *, struct wl_resource *, int32_t, int32_t);
} xdg_positioner_impl = {
    xdg_destroy_res, xdg_pos_set_size, xdg_pos_set_anchor_rect,
    xdg_noop_u, xdg_noop_u, xdg_noop_u, xdg_pos_set_offset,
};

static void xdg_wm_create_positioner(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct xdg_pos_state *ps = calloc(1, sizeof(*ps));
    if (!ps) { wl_client_post_no_memory(c); return; }
    ps->width = 64;
    ps->height = 64;
    struct wl_resource *pos = wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(r), id);
    if (!pos) {
        free(ps);
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(pos, &xdg_positioner_impl, ps, xdg_pos_destructor);
}

static void xdg_popup_destructor(struct wl_resource *r) {
    struct surface *sf = wl_resource_get_user_data(r);
    if (sf && sf->xdg_popup_res == r) sf->xdg_popup_res = NULL;
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*grab)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t);
} xdg_popup_impl = {
    xdg_destroy_res, xdg_noop_ou,
};

static void xdg_surf_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                               struct wl_resource *parent, struct wl_resource *positioner) {
    (void)parent;
    struct surface *sf = wl_resource_get_user_data(r);
    struct wl_resource *pop = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(r), id);
    if (!pop) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(pop, &xdg_popup_impl, sf, xdg_popup_destructor);
    int32_t px = 0, py = 0, pw = 64, ph = 64;
    if (positioner) {
        struct xdg_pos_state *ps = wl_resource_get_user_data(positioner);
        if (ps) {
            px = ps->x;
            py = ps->y;
            if (ps->width > 0) pw = ps->width;
            if (ps->height > 0) ph = ps->height;
        }
    }
    if (sf) {
        sf->xdg_popup_res = pop;
        wl_resource_post_event(pop, 0, px, py, pw, ph); /* xdg_popup.configure */
        wl_resource_post_event(r, 0, wl_display_next_serial(sf->b->dpy)); /* xdg_surface.configure */
    }
}

static void xdg_top_destructor(struct wl_resource *r) {
    struct surface *sf = wl_resource_get_user_data(r);
    if (sf && sf->xdg_top_res == r) sf->xdg_top_res = NULL;
}
static void xdg_surf_destructor(struct wl_resource *r) {
    struct surface *sf = wl_resource_get_user_data(r);
    if (sf && sf->xdg_surf_res == r) sf->xdg_surf_res = NULL;
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*set_parent)(struct wl_client *, struct wl_resource *, struct wl_resource *);
    void (*set_title)(struct wl_client *, struct wl_resource *, const char *);
    void (*set_app_id)(struct wl_client *, struct wl_resource *, const char *);
    void (*show_window_menu)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t, int32_t, int32_t);
    void (*move)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t);
    void (*resize)(struct wl_client *, struct wl_resource *, struct wl_resource *, uint32_t, uint32_t);
    void (*set_max_size)(struct wl_client *, struct wl_resource *, int32_t, int32_t);
    void (*set_min_size)(struct wl_client *, struct wl_resource *, int32_t, int32_t);
    void (*set_maximized)(struct wl_client *, struct wl_resource *);
    void (*unset_maximized)(struct wl_client *, struct wl_resource *);
    void (*set_fullscreen)(struct wl_client *, struct wl_resource *, struct wl_resource *);
    void (*unset_fullscreen)(struct wl_client *, struct wl_resource *);
    void (*set_minimized)(struct wl_client *, struct wl_resource *);
} xdg_top_impl = {
    xdg_destroy_res, xdg_noop_obj, xdg_noop_str, xdg_noop_str,
    xdg_noop_ouii, xdg_noop_ou, xdg_noop_ouu, xdg_noop_ii,
    xdg_noop_ii, xdg_noop, xdg_noop, xdg_noop_obj, xdg_noop, xdg_noop,
};
static void xdg_surf_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct surface *sf = wl_resource_get_user_data(r);
    struct wl_resource *top = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(r), id);
    if (!top) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(top, &xdg_top_impl, sf, xdg_top_destructor);
    if (sf) {
        sf->xdg_top_res = top;
        if (can_claim_active_surface(sf->b, sf)) {
            sf->b->active_surface = sf;
            ensure_keyboard_focus(sf->b, sf);
        }
        uint32_t w = sf->b->width ? sf->b->width : 1220;
        uint32_t h = sf->b->height ? sf->b->height : 2712;
        struct wl_array states;
        wl_array_init(&states);
        uint32_t *st = wl_array_add(&states, 2 * sizeof(uint32_t));
        if (st) {
            st[0] = 2; st[1] = 4;
            wl_resource_post_event(top, 0, (int32_t)w, (int32_t)h, &states);
            wl_resource_post_event(r, 0, wl_display_next_serial(sf->b->dpy));
        }
        wl_array_release(&states);
    }
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*get_toplevel)(struct wl_client *, struct wl_resource *, uint32_t);
    void (*get_popup)(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *, struct wl_resource *);
    void (*set_window_geometry)(struct wl_client *, struct wl_resource *, int32_t, int32_t, int32_t, int32_t);
    void (*ack_configure)(struct wl_client *, struct wl_resource *, uint32_t);
} xdg_surf_impl = { xdg_destroy_res, xdg_surf_get_toplevel, xdg_surf_get_popup, xdg_noop_iiii, xdg_noop_u };

static void xdg_wm_get_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf_res) {
    struct surface *sf = wl_resource_get_user_data(surf_res);
    struct wl_resource *xs = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
    if (!xs) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(xs, &xdg_surf_impl, sf, xdg_surf_destructor);
    if (sf) sf->xdg_surf_res = xs;
}
static const struct {
    void (*destroy)(struct wl_client *, struct wl_resource *);
    void (*create_positioner)(struct wl_client *, struct wl_resource *, uint32_t);
    void (*get_xdg_surface)(struct wl_client *, struct wl_resource *, uint32_t, struct wl_resource *);
    void (*pong)(struct wl_client *, struct wl_resource *, uint32_t);
} xdg_wm_impl = { xdg_destroy_res, xdg_wm_create_positioner, xdg_wm_get_surface, xdg_noop_u };
static void bind_xdg(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, ver < 2 ? ver : 2, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &xdg_wm_impl, data, NULL);
}

/* wl_output & wl_seat */
static void client_res_destructor(struct wl_resource *res) {
    struct client_res *cr = wl_resource_get_user_data(res);
    if (cr) { wl_list_remove(&cr->link); free(cr); }
}

static void bind_output(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct bridge *b = data;
    struct client_res *cr = calloc(1, sizeof(*cr));
    if (!cr) { wl_client_post_no_memory(c); return; }
    cr->res = wl_resource_create(c, &wl_output_interface, ver < 2 ? ver : 2, id);
    if (!cr->res) {
        free(cr);
        wl_client_post_no_memory(c);
        return;
    }
    wl_list_insert(b->outputs.prev, &cr->link);
    wl_resource_set_implementation(cr->res, NULL, cr, client_res_destructor);
    uint32_t w = b->width ? b->width : 1220;
    uint32_t h = b->height ? b->height : 2712;
    uint32_t mhz = b->refresh_mhz ? b->refresh_mhz : 60000;
    wl_output_send_geometry(cr->res, 0, 0, (int32_t)(w * 25.4 / 446.0), (int32_t)(h * 25.4 / 446.0),
                            WL_OUTPUT_SUBPIXEL_NONE, "Anland", "Sailfish", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(cr->res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, (int32_t)w, (int32_t)h, (int32_t)mhz);
    if (ver >= 2) {
        wl_output_send_scale(cr->res, 1);
        wl_output_send_done(cr->res);
    }
}

static void seat_res_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_touch_interface touch_impl = { seat_res_release };
static const struct wl_keyboard_interface kbd_impl = { seat_res_release };
static void ptr_set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t s, struct wl_resource *sf, int32_t x, int32_t y) { (void)c;(void)r;(void)s;(void)sf;(void)x;(void)y; }
static const struct wl_pointer_interface ptr_impl = { ptr_set_cursor, seat_res_release };

static void seat_get_pointer(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct bridge *b = wl_resource_get_user_data(res);
    struct client_res *cr = calloc(1, sizeof(*cr));
    if (!cr) { wl_client_post_no_memory(c); return; }
    cr->res = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(res), id);
    if (!cr->res) {
        free(cr);
        wl_client_post_no_memory(c);
        return;
    }
    wl_list_insert(b->ptr_resources.prev, &cr->link);
    wl_resource_set_implementation(cr->res, &ptr_impl, cr, client_res_destructor);
}
static void seat_get_keyboard(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct bridge *b = wl_resource_get_user_data(res);
    struct client_res *cr = calloc(1, sizeof(*cr));
    if (!cr) { wl_client_post_no_memory(c); return; }
    cr->res = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(res), id);
    if (!cr->res) {
        free(cr);
        wl_client_post_no_memory(c);
        return;
    }
    wl_list_insert(b->kbd_resources.prev, &cr->link);
    wl_resource_set_implementation(cr->res, &kbd_impl, cr, client_res_destructor);
    if (b->keymap_fd >= 0)
        wl_keyboard_send_keymap(cr->res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, b->keymap_fd, (uint32_t)b->keymap_size);
    else
        wl_keyboard_send_keymap(cr->res, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, -1, 0);
    if (wl_resource_get_version(cr->res) >= 4)
        wl_keyboard_send_repeat_info(cr->res, 25, 400);
    if (b->active_surface)
        ensure_keyboard_focus(b, b->active_surface);
}
static void seat_get_touch(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct bridge *b = wl_resource_get_user_data(res);
    struct client_res *cr = calloc(1, sizeof(*cr));
    if (!cr) { wl_client_post_no_memory(c); return; }
    cr->res = wl_resource_create(c, &wl_touch_interface, wl_resource_get_version(res), id);
    if (!cr->res) {
        free(cr);
        wl_client_post_no_memory(c);
        return;
    }
    wl_list_insert(b->touch_resources.prev, &cr->link);
    wl_resource_set_implementation(cr->res, &touch_impl, cr, client_res_destructor);
}
static void seat_release(struct wl_client *c, struct wl_resource *res) { (void)c; wl_resource_destroy(res); }
static const struct wl_seat_interface seat_impl = { seat_get_pointer, seat_get_keyboard, seat_get_touch, seat_release };

static void bind_seat(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, ver < 5 ? ver : 5, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &seat_impl, data, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_TOUCH | WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
    if (ver >= 2) wl_seat_send_name(r, "seat0");
}

static int create_minimal_keymap(size_t *out_size) {
    static const char km[] =
        "xkb_keymap {\n"
        "  xkb_keycodes {\n"
        "    minimum = 8; maximum = 255;\n"
        "    <ESC>  = 9;  <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
        "    <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19; <AE11> = 20;\n"
        "    <AE12> = 21; <BKSP> = 22; <TAB>  = 23;\n"
        "    <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28; <AD06> = 29;\n"
        "    <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33; <AD11> = 34; <AD12> = 35;\n"
        "    <RTRN> = 36; <LCTL> = 37;\n"
        "    <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42; <AC06> = 43;\n"
        "    <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47; <AC11> = 48; <TLDE> = 49;\n"
        "    <LFSH> = 50; <BKSL> = 51;\n"
        "    <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56; <AB06> = 57;\n"
        "    <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61; <RTSH> = 62;\n"
        "    <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
        "    <UP>   = 111; <LEFT> = 113; <RGHT> = 114; <DOWN> = 116; <DELE> = 119;\n"
        "    <BACK> = 166; <HOMP> = 180;\n"
        "  };\n"
        "  xkb_types {\n"
        "    type \"ONE_LEVEL\" { modifiers = none; };\n"
        "    type \"TWO_LEVEL\" { modifiers = Shift; map[Shift] = Level2; level_name[Level1] = \"Base\"; level_name[Level2] = \"Shift\"; };\n"
        "    type \"ALPHABETIC\" { modifiers = Shift+Lock; map[Shift] = Level2; map[Lock] = Level2; level_name[Level1] = \"Base\"; level_name[Level2] = \"Caps\"; };\n"
        "  };\n"
        "  xkb_compatibility { interpret Any { action = NoAction(); }; };\n"
        "  xkb_symbols {\n"
        "    key <ESC>  { [ Escape ] }; key <BKSP> { [ BackSpace ] }; key <TAB>  { [ Tab ] };\n"
        "    key <RTRN> { [ Return ] }; key <SPCE> { [ space ] };     key <DELE> { [ Delete ] };\n"
        "    key <UP>   { [ Up ] };     key <DOWN> { [ Down ] };      key <LEFT> { [ Left ] }; key <RGHT> { [ Right ] };\n"
        "    key <BACK> { [ XF86Back ] }; key <HOMP> { [ XF86HomePage ] };\n"
        "    key <LFSH> { [ Shift_L ] }; key <RTSH> { [ Shift_R ] };  key <LCTL> { [ Control_L ] }; key <LALT> { [ Alt_L ] };\n"
        "    key <CAPS> { [ Caps_Lock ] };\n"
        "    key <AE01> { [ 1, exclam ] };     key <AE02> { [ 2, at ] };          key <AE03> { [ 3, numbersign ] };\n"
        "    key <AE04> { [ 4, dollar ] };     key <AE05> { [ 5, percent ] };     key <AE06> { [ 6, asciicircum ] };\n"
        "    key <AE07> { [ 7, ampersand ] };  key <AE08> { [ 8, asterisk ] };    key <AE09> { [ 9, parenleft ] };\n"
        "    key <AE10> { [ 0, parenright ] }; key <AE11> { [ minus, underscore ] }; key <AE12> { [ equal, plus ] };\n"
        "    key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] }; key <AD04> { [ r, R ] }; key <AD05> { [ t, T ] };\n"
        "    key <AD06> { [ y, Y ] }; key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] }; key <AD09> { [ o, O ] }; key <AD10> { [ p, P ] };\n"
        "    key <AD11> { [ bracketleft, braceleft ] }; key <AD12> { [ bracketright, braceright ] };\n"
        "    key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] }; key <AC04> { [ f, F ] }; key <AC05> { [ g, G ] };\n"
        "    key <AC06> { [ h, H ] }; key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] }; key <AC09> { [ l, L ] };\n"
        "    key <AC10> { [ semicolon, colon ] }; key <AC11> { [ apostrophe, quotedbl ] }; key <TLDE> { [ grave, asciitilde ] };\n"
        "    key <BKSL> { [ backslash, bar ] };\n"
        "    key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] }; key <AB04> { [ v, V ] }; key <AB05> { [ b, B ] };\n"
        "    key <AB06> { [ n, N ] }; key <AB07> { [ m, M ] }; key <AB08> { [ comma, less ] }; key <AB09> { [ period, greater ] };\n"
        "    key <AB10> { [ slash, question ] };\n"
        "    modifier_map Shift { <LFSH>, <RTSH> };\n"
        "    modifier_map Control { <LCTL> };\n"
        "    modifier_map Mod1 { <LALT> };\n"
        "    modifier_map Lock { <CAPS> };\n"
        "  };\n"
        "};\n";
    int fd = (int)syscall(SYS_memfd_create, "sfos-keymap", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (write(fd, km, sizeof(km)) != (ssize_t)sizeof(km)) { close(fd); return -1; }
    lseek(fd, 0, SEEK_SET);
    *out_size = sizeof(km);
    return fd;
}

/* ---------------- Keyboard focus helper ---------------- */
static bool client_ready_for_clipboard(struct bridge *b, struct wl_client *c) {
    if (!b || !c || !b->active_surface || !b->active_surface->res)
        return false;
    if (!b->active_surface->has_committed_buf)
        return false;
    if (wl_resource_get_client(b->active_surface->res) != c)
        return false;
    struct client_res *cr;
    wl_list_for_each(cr, &b->kbd_resources, link) {
        if (wl_resource_get_client(cr->res) == c &&
            cr->focused_surf == b->active_surface->res)
            return true;
    }
    return false;
}

static void ensure_keyboard_focus(struct bridge *b, struct surface *sf) {
    if (!b || !sf || !sf->res) return;
    if (!sf->shell_res && !sf->xdg_top_res && !sf->has_committed_buf)
        return;
    struct wl_client *target = wl_resource_get_client(sf->res);
    bool entered = false;
    struct client_res *cr;
    wl_list_for_each(cr, &b->kbd_resources, link) {
        if (wl_resource_get_client(cr->res) != target)
            continue;
        if (cr->focused_surf == sf->res)
            continue;
        if (cr->focused_surf) {
            wl_keyboard_send_leave(cr->res, wl_display_next_serial(b->dpy), cr->focused_surf);
        }
        struct wl_array keys;
        wl_array_init(&keys);
        uint32_t ser = wl_display_next_serial(b->dpy);
        wl_keyboard_send_enter(cr->res, ser, sf->res, &keys);
        wl_array_release(&keys);
        wl_keyboard_send_modifiers(cr->res, wl_display_next_serial(b->dpy), 0, 0, 0, 0);
        cr->focused_surf = sf->res;
        entered = true;
    }
    if (entered && sf->has_committed_buf) {
        sync_host_clipboard_for_client(b, target);
    }
}

/* ---------------- Two-way Wayland clipboard (wl_data_device_manager v3) ---------------- */
static void pump_anland_output(struct bridge *b) {
    if (!b || !b->anland || !b->anland_connected)
        return;
    int rc = flush_queued_output(b->anland);
    if (rc == 1) {
        if (b->data_src && !b->data_want_write) {
            wl_event_source_fd_update(b->data_src, WL_EVENT_READABLE | WL_EVENT_WRITABLE);
            b->data_want_write = true;
        }
    } else if (rc == 0) {
        if (b->data_src && b->data_want_write) {
            wl_event_source_fd_update(b->data_src, WL_EVENT_READABLE);
            b->data_want_write = false;
        }
    }
}

static void send_clipboard_to_android(struct bridge *b, const char *data, size_t len) {
    if (!b || !data || len == 0)
        return;
    if (len > CLIP_MAX_BYTES)
        len = CLIP_MAX_BYTES;

    char *copy = malloc(len + 1);
    if (copy) {
        memcpy(copy, data, len);
        copy[len] = '\0';
        free(b->last_sailfish_clip);
        b->last_sailfish_clip = copy;
        b->last_sailfish_clip_len = len;
    }

    if (!b->anland || !b->anland_connected) {
        char *pend = malloc(len + 1);
        if (pend) {
            memcpy(pend, data, len);
            pend[len] = '\0';
            free(b->pending_android_clip);
            b->pending_android_clip = pend;
            b->pending_android_clip_len = len;
        }
        fprintf(stderr, "SFOS_CLIP_TO_ANDROID bytes=%zu deferred=1\n", len);
        fflush(stderr);
        return;
    }

    if (queue_clipboard(b->anland, data, len) == 0) {
        pump_anland_output(b);
        fprintf(stderr, "SFOS_CLIP_TO_ANDROID bytes=%zu queued=1\n", len);
    } else {
        fprintf(stderr, "SFOS_CLIP_TO_ANDROID bytes=%zu queued=0 errno=%d\n", len, errno);
    }
    fflush(stderr);
}

static void flush_pending_android_clipboard(struct bridge *b) {
    if (!b || !b->pending_android_clip || b->pending_android_clip_len == 0)
        return;
    char *buf = b->pending_android_clip;
    size_t len = b->pending_android_clip_len;
    b->pending_android_clip = NULL;
    b->pending_android_clip_len = 0;
    send_clipboard_to_android(b, buf, len);
    free(buf);
}

static void clip_writer_destroy(struct clip_writer *w) {
    if (!w) return;
    if (w->b && w->b->clip_writer_count > 0)
        w->b->clip_writer_count--;
    if (w->ev_src) wl_event_source_remove(w->ev_src);
    if (w->timer_src) wl_event_source_remove(w->timer_src);
    if (w->fd >= 0) close(w->fd);
    free(w->buf);
    wl_list_remove(&w->link);
    free(w);
}

static int on_clip_writer_timeout(void *ud) {
    struct clip_writer *w = ud;
    clip_writer_destroy(w);
    return 0;
}

static int on_clip_writer_fd(int fd, uint32_t mask, void *ud) {
    struct clip_writer *w = ud;
    if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
        clip_writer_destroy(w);
        return 0;
    }
    while (w->off < w->len) {
        ssize_t n = write(fd, w->buf + w->off, w->len - w->off);
        if (n > 0) {
            w->off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        } else {
            clip_writer_destroy(w);
            return 0;
        }
    }
    clip_writer_destroy(w);
    return 0;
}

static void clip_reader_destroy(struct clip_reader *r) {
    if (!r) return;
    if (r->ev_src) wl_event_source_remove(r->ev_src);
    if (r->timer_src) wl_event_source_remove(r->timer_src);
    if (r->fd >= 0) close(r->fd);
    free(r->buf);
    wl_list_remove(&r->link);
    free(r);
}

static bool clip_bytes_equal(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return false;
    if (alen == 0) return true;
    return a && b && memcmp(a, b, alen) == 0;
}

static void clip_replace_buf(char **dst, size_t *dst_len, const char *src, size_t len) {
    free(*dst);
    *dst = NULL;
    *dst_len = 0;
    if (len > 0 && src) {
        char *copy = malloc(len + 1);
        if (copy) {
            memcpy(copy, src, len);
            copy[len] = '\0';
            *dst = copy;
            *dst_len = len;
        }
    }
}

static int push_host_selection_to_ready_devices(struct bridge *b);

static void clip_reader_finish(struct clip_reader *r) {
    struct bridge *b = r->b;
    if (r->len > 0 && r->buf) {
        uint64_t now = now_ns();
        /* 1) Exact match against what Android already holds: harmless echo from
         *    Lipstick's nested QWaylandCompositor adopting our wl_data_offer. */
        if (b->host_clip_data &&
            clip_bytes_equal(r->buf, r->len, b->host_clip_data, b->host_clip_len)) {
            clip_replace_buf(&b->last_sailfish_clip, &b->last_sailfish_clip_len, r->buf, r->len);
            clip_reader_destroy(r);
            return;
        }
        /* 2) Stale-previous echo right after pushing a newer Android offer:
         *    suppress clobbering Android and re-assert the newer offer once. */
        if (b->prev_host_clip_data && b->last_offer_sent_ns &&
            (now - b->last_offer_sent_ns) < 600000000ULL &&
            clip_bytes_equal(r->buf, r->len, b->prev_host_clip_data, b->prev_host_clip_len)) {
            fprintf(stderr, "SFOS_CLIP_STALE_ECHO_SUPPRESSED stale=%zu host=%zu\n",
                    r->len, b->host_clip_len);
            fflush(stderr);
            if (b->host_clip_data && b->host_clip_len > 0 &&
                b->reasserted_clip_seq != b->host_clip_seq) {
                b->reasserted_clip_seq = b->host_clip_seq;
                push_host_selection_to_ready_devices(b);
            }
            clip_reader_destroy(r);
            return;
        }
        /* 3) Genuine new Sailfish selection: update canonical bridge state & forward to Android. */
        clip_replace_buf(&b->prev_host_clip_data, &b->prev_host_clip_len,
                         b->host_clip_data, b->host_clip_len);
        clip_replace_buf(&b->host_clip_data, &b->host_clip_len, r->buf, r->len);
        b->host_clip_time_ns = now;
        b->host_clip_seq++;
        send_clipboard_to_android(b, r->buf, r->len);
    }
    clip_reader_destroy(r);
}

static int on_clip_reader_timeout(void *ud) {
    struct clip_reader *r = ud;
    /* Never push partial/truncated clipboard payloads to Android on timeout. */
    clip_reader_destroy(r);
    return 0;
}

static int on_clip_reader_fd(int fd, uint32_t mask, void *ud) {
    struct clip_reader *r = ud;
    char tmp[8192];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            size_t avail = CLIP_MAX_BYTES - r->len;
            size_t take = (size_t)n < avail ? (size_t)n : avail;
            if (take > 0) {
                if (r->len + take + 1 > r->cap) {
                    size_t ncap = r->cap ? r->cap * 2 : 4096;
                    while (ncap < r->len + take + 1) ncap *= 2;
                    if (ncap > CLIP_MAX_BYTES + 1) ncap = CLIP_MAX_BYTES + 1;
                    char *nbuf = realloc(r->buf, ncap);
                    if (!nbuf) {
                        clip_reader_destroy(r);
                        return 0;
                    }
                    r->buf = nbuf;
                    r->cap = ncap;
                }
                memcpy(r->buf + r->len, tmp, take);
                r->len += take;
                r->buf[r->len] = '\0';
            }
            if (r->len >= CLIP_MAX_BYTES) {
                clip_reader_finish(r);
                return 0;
            }
        } else if (n == 0) {
            clip_reader_finish(r);
            return 0;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (mask & WL_EVENT_ERROR) {
                clip_reader_destroy(r);
                return 0;
            }
            return 0;
        } else {
            clip_reader_destroy(r);
            return 0;
        }
    }
}

static void cleanup_clipboard_io(struct bridge *b) {
    struct clip_reader *r, *rt;
    wl_list_for_each_safe(r, rt, &b->clip_readers, link)
        clip_reader_destroy(r);
    struct clip_writer *w, *wt;
    wl_list_for_each_safe(w, wt, &b->clip_writers, link)
        clip_writer_destroy(w);
    free(b->host_clip_data); b->host_clip_data = NULL; b->host_clip_len = 0;
    free(b->prev_host_clip_data); b->prev_host_clip_data = NULL; b->prev_host_clip_len = 0;
    free(b->last_sailfish_clip); b->last_sailfish_clip = NULL; b->last_sailfish_clip_len = 0;
    free(b->pending_android_clip); b->pending_android_clip = NULL; b->pending_android_clip_len = 0;
}

static bool mime_is_supported_text(const char *mime) {
    if (!mime) return false;
    return !strcmp(mime, "text/plain;charset=utf-8") ||
           !strcmp(mime, "text/plain;charset=UTF-8") ||
           !strcmp(mime, "text/plain") ||
           !strcmp(mime, "UTF8_STRING") ||
           !strcmp(mime, "STRING") ||
           !strcmp(mime, "TEXT") ||
           !strncmp(mime, "text/plain;", 11);
}

static void offer_accept(struct wl_client *c, struct wl_resource *res, uint32_t serial, const char *mime) {
    (void)c; (void)res; (void)serial; (void)mime;
}

static void offer_receive(struct wl_client *c, struct wl_resource *res, const char *mime, int32_t fd) {
    (void)c;
    struct data_offer *offer = wl_resource_get_user_data(res);
    if (!offer || !offer->data || offer->len == 0 || !mime_is_supported_text(mime)) {
        close(fd);
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    size_t off = 0;
    while (off < offer->len) {
        ssize_t n = write(fd, offer->data + off, offer->len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            while (offer->b->clip_writer_count >= CLIP_MAX_WRITERS &&
                   !wl_list_empty(&offer->b->clip_writers)) {
                struct clip_writer *oldest = wl_container_of(offer->b->clip_writers.next, oldest, link);
                clip_writer_destroy(oldest);
            }
            struct clip_writer *w = calloc(1, sizeof(*w));
            if (!w) { close(fd); return; }
            size_t rem = offer->len - off;
            w->buf = malloc(rem);
            if (!w->buf) { free(w); close(fd); return; }
            memcpy(w->buf, offer->data + off, rem);
            w->b = offer->b;
            w->fd = fd;
            w->len = rem;
            w->off = 0;
            wl_list_insert(offer->b->clip_writers.prev, &w->link);
            offer->b->clip_writer_count++;
            w->ev_src = wl_event_loop_add_fd(offer->b->loop, fd, WL_EVENT_WRITABLE, on_clip_writer_fd, w);
            w->timer_src = wl_event_loop_add_timer(offer->b->loop, on_clip_writer_timeout, w);
            if (w->timer_src) wl_event_source_timer_update(w->timer_src, CLIP_IO_TIMEOUT_MS);
            if (!w->ev_src) clip_writer_destroy(w);
            return;
        } else {
            break;
        }
    }
    close(fd);
}

static void offer_destroy(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    wl_resource_destroy(res);
}

static void offer_finish(struct wl_client *c, struct wl_resource *res) {
    (void)c; (void)res;
}

static void offer_set_actions(struct wl_client *c, struct wl_resource *res,
                              uint32_t dnd_actions, uint32_t preferred_action) {
    (void)c; (void)res; (void)dnd_actions; (void)preferred_action;
}

static const struct wl_data_offer_interface data_offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = offer_destroy,
    .finish = offer_finish,
    .set_actions = offer_set_actions,
};

static void data_offer_destructor(struct wl_resource *res) {
    struct data_offer *offer = wl_resource_get_user_data(res);
    if (!offer) return;
    free(offer->data);
    free(offer);
}

static void send_host_offer_to_device(struct bridge *b, struct wl_resource *dd_res) {
    if (!b || !dd_res) return;
    if (!b->host_clip_data || b->host_clip_len == 0) {
        wl_data_device_send_selection(dd_res, NULL);
        return;
    }
    struct data_offer *offer = calloc(1, sizeof(*offer));
    if (!offer) return;
    offer->data = malloc(b->host_clip_len + 1);
    if (!offer->data) { free(offer); return; }
    memcpy(offer->data, b->host_clip_data, b->host_clip_len);
    offer->data[b->host_clip_len] = '\0';
    offer->len = b->host_clip_len;
    offer->b = b;

    uint32_t ver = wl_resource_get_version(dd_res);
    if (ver > 3) ver = 3;
    offer->res = wl_resource_create(wl_resource_get_client(dd_res), &wl_data_offer_interface, ver, 0);
    if (!offer->res) {
        free(offer->data);
        free(offer);
        return;
    }
    wl_resource_set_implementation(offer->res, &data_offer_impl, offer, data_offer_destructor);
    wl_data_device_send_data_offer(dd_res, offer->res);
    wl_data_offer_send_offer(offer->res, "text/plain;charset=utf-8");
    wl_data_offer_send_offer(offer->res, "text/plain");
    wl_data_offer_send_offer(offer->res, "UTF8_STRING");
    wl_data_device_send_selection(dd_res, offer->res);
}

static int push_host_selection_to_ready_devices(struct bridge *b) {
    if (!b) return 0;
    uint64_t now = now_ns();
    b->last_offer_sent_ns = now;
    b->host_clip_time_ns = now;

    /* Qt 5.6.3 QWaylandClipboard::mimeData() checks m_selectionSource before
     * m_selectionOffer, and LipstickCompositor::clipboardDataChanged() reacts to
     * QPlatformClipboard::emitChanged() synchronously by calling overrideSelection().
     *
     * CRITICAL ORDER:
     * 1) Install the NEW wl_data_offer via wl_data_device.selection(offer_NEW) FIRST
     *    (or selection(NULL) if Android clipboard was cleared). While m_selectionSource
     *    still holds Lipstick's m_retainedSelection, clipboardDataChanged() is a no-op
     *    (mimeData == m_retainedSelection).
     * 2) THEN cancel the previous client wl_data_source via wl_data_source.cancelled().
     *    QWaylandDataDevice::selectionSourceCancelled() clears m_selectionSource and
     *    emits emitChanged(); clipboardDataChanged() now reads our ALREADY-installed
     *    offer_NEW (never empty, never the stale previous offer!) and updates Maliit
     *    and all Sailfish clients atomically without ping-pong. */
    int sent_devices = 0;
    struct client_res *cr;
    wl_list_for_each(cr, &b->data_devices, link) {
        if (!client_ready_for_clipboard(b, wl_resource_get_client(cr->res)))
            continue;
        send_host_offer_to_device(b, cr->res);
        cr->sent_clip_seq = b->host_clip_seq;
        sent_devices++;
    }

    if (b->client_sel) {
        struct data_source *old = b->client_sel;
        b->client_sel = NULL;
        old->is_selection = false;
        if (old->res) wl_data_source_send_cancelled(old->res);
    }

    wl_display_flush_clients(b->dpy);
    return sent_devices;
}

static void sync_host_clipboard_for_client(struct bridge *b, struct wl_client *c) {
    if (!b || !c || b->client_sel || !b->host_clip_data || b->host_clip_len == 0)
        return;
    if (!client_ready_for_clipboard(b, c))
        return;
    int sent = 0;
    struct client_res *cr;
    wl_list_for_each(cr, &b->data_devices, link) {
        if (wl_resource_get_client(cr->res) != c)
            continue;
        if (cr->sent_clip_seq == b->host_clip_seq)
            continue;
        send_host_offer_to_device(b, cr->res);
        cr->sent_clip_seq = b->host_clip_seq;
        sent++;
    }
    if (sent > 0) {
        uint64_t now = now_ns();
        b->host_clip_time_ns = now;
        b->last_offer_sent_ns = now;
        wl_display_flush_clients(b->dpy);
        fprintf(stderr, "SFOS_CLIP_SYNC_ON_FOCUS bytes=%zu devices=%d\n", b->host_clip_len, sent);
        fflush(stderr);
    }
}

static void handle_android_clipboard(struct bridge *b, const char *data, size_t len) {
    if (!b) return;
    if (len > CLIP_MAX_BYTES) len = CLIP_MAX_BYTES;

    /* Avoid redundant Wayland clipboard churn on lock/unlock & app-switch reconnects
     * when Android re-pushes the exact same clipboard bytes already active in Sailfish.
     * b->host_clip_data is kept in sync for both Android->Sailfish and Sailfish->Android
     * updates, so it is the single source of truth for unchanged detection. */
    bool same_as_host = (b->host_clip_seq > 0) &&
                        clip_bytes_equal(data, len, b->host_clip_data, b->host_clip_len);
    if (same_as_host) {
        int synced = 0;
        if (!b->client_sel && b->host_clip_data && b->host_clip_len > 0) {
            struct client_res *cr;
            wl_list_for_each(cr, &b->data_devices, link) {
                if (!client_ready_for_clipboard(b, wl_resource_get_client(cr->res)))
                    continue;
                if (cr->sent_clip_seq == b->host_clip_seq)
                    continue;
                send_host_offer_to_device(b, cr->res);
                cr->sent_clip_seq = b->host_clip_seq;
                synced++;
            }
            if (synced > 0) {
                uint64_t now = now_ns();
                b->host_clip_time_ns = now;
                b->last_offer_sent_ns = now;
                wl_display_flush_clients(b->dpy);
            }
        }
        fprintf(stderr, "SFOS_CLIP_FROM_ANDROID bytes=%zu unchanged=1 devices=%d\n", len, synced);
        fflush(stderr);
        return;
    }

    /* Save previous active clipboard so any immediate stale echo from Lipstick is suppressed,
     * and clear stale last_sailfish_clip now that Android owns the newest clipboard. */
    if (b->host_clip_data && b->host_clip_len > 0) {
        clip_replace_buf(&b->prev_host_clip_data, &b->prev_host_clip_len,
                         b->host_clip_data, b->host_clip_len);
    }
    clip_replace_buf(&b->last_sailfish_clip, &b->last_sailfish_clip_len, NULL, 0);

    clip_replace_buf(&b->host_clip_data, &b->host_clip_len, data, len);
    b->host_clip_seq++;
    int sent_devices = push_host_selection_to_ready_devices(b);
    fprintf(stderr, "SFOS_CLIP_FROM_ANDROID bytes=%zu devices=%d\n", b->host_clip_len, sent_devices);
    fflush(stderr);
}

static void data_source_offer(struct wl_client *c, struct wl_resource *res, const char *mime) {
    (void)c;
    struct data_source *src = wl_resource_get_user_data(res);
    if (!src || !mime || src->mime_count >= CLIP_MAX_MIMES) return;
    for (int i = 0; i < src->mime_count; i++) {
        if (!strcmp(src->mimes[i], mime)) return;
    }
    char *dup = strdup(mime);
    if (dup) src->mimes[src->mime_count++] = dup;
}

static void data_source_destroy(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    wl_resource_destroy(res);
}

static void data_source_set_actions(struct wl_client *c, struct wl_resource *res, uint32_t actions) {
    (void)c; (void)res; (void)actions;
}

static const struct wl_data_source_interface data_source_impl = {
    .offer = data_source_offer,
    .destroy = data_source_destroy,
    .set_actions = data_source_set_actions,
};

static void data_source_destructor(struct wl_resource *res) {
    struct data_source *src = wl_resource_get_user_data(res);
    if (!src) return;
    if (src->b && src->b->client_sel == src)
        src->b->client_sel = NULL;
    for (int i = 0; i < src->mime_count; i++)
        free(src->mimes[i]);
    free(src);
}

static const char *choose_source_text_mime(const struct data_source *src) {
    static const char *const preferred[] = {
        "text/plain;charset=utf-8",
        "text/plain;charset=UTF-8",
        "UTF8_STRING",
        "text/plain",
        "STRING",
        "TEXT",
    };
    for (size_t p = 0; p < sizeof(preferred) / sizeof(preferred[0]); p++) {
        for (int i = 0; i < src->mime_count; i++) {
            if (!strcmp(src->mimes[i], preferred[p]))
                return src->mimes[i];
        }
    }
    for (int i = 0; i < src->mime_count; i++) {
        if (!strncmp(src->mimes[i], "text/plain;", 11))
            return src->mimes[i];
    }
    return NULL;
}

static void data_device_start_drag(struct wl_client *c, struct wl_resource *res,
                                   struct wl_resource *source, struct wl_resource *origin,
                                   struct wl_resource *icon, uint32_t serial) {
    (void)c; (void)res; (void)source; (void)origin; (void)icon; (void)serial;
}

static void data_device_set_selection(struct wl_client *c, struct wl_resource *res,
                                      struct wl_resource *source_res, uint32_t serial) {
    (void)c; (void)serial;
    struct client_res *cr = wl_resource_get_user_data(res);
    if (!cr || !g_bridge) return;
    struct bridge *b = g_bridge;

    struct data_source *new_src = source_res ? wl_resource_get_user_data(source_res) : NULL;
    if (b->client_sel && b->client_sel != new_src) {
        struct data_source *old = b->client_sel;
        b->client_sel = NULL;
        old->is_selection = false;
        /* Only send cancelled to a *different* client; when the same client replaces
         * its own selection source, Qt 5.6.3 QWaylandDataDevice::selectionSourceCancelled()
         * blindly deletes m_selectionSource without checking sender()! */
        if (old->res && wl_resource_get_client(old->res) != c)
            wl_data_source_send_cancelled(old->res);
    }

    /* Drop any stale in-flight reader so rapid copy/clear operations deliver only the latest. */
    struct clip_reader *old_r, *tmp_r;
    wl_list_for_each_safe(old_r, tmp_r, &b->clip_readers, link)
        clip_reader_destroy(old_r);

    if (!new_src) {
        b->client_sel = NULL;
        if (b->host_clip_data || b->host_clip_len > 0) {
            clip_replace_buf(&b->prev_host_clip_data, &b->prev_host_clip_len,
                             b->host_clip_data, b->host_clip_len);
            clip_replace_buf(&b->host_clip_data, &b->host_clip_len, NULL, 0);
            b->host_clip_seq++;
        }
        clip_replace_buf(&b->last_sailfish_clip, &b->last_sailfish_clip_len, NULL, 0);
        return;
    }

    b->client_sel = new_src;
    new_src->is_selection = true;

    const char *mime = choose_source_text_mime(new_src);
    if (!mime) {
        if (b->host_clip_data || b->host_clip_len > 0) {
            clip_replace_buf(&b->prev_host_clip_data, &b->prev_host_clip_len,
                             b->host_clip_data, b->host_clip_len);
            clip_replace_buf(&b->host_clip_data, &b->host_clip_len, NULL, 0);
            b->host_clip_seq++;
        }
        clip_replace_buf(&b->last_sailfish_clip, &b->last_sailfish_clip_len, NULL, 0);
        return;
    }

    int pfd[2] = { -1, -1 };
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) < 0)
        return;

    struct clip_reader *r = calloc(1, sizeof(*r));
    if (!r) {
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    r->b = b;
    r->fd = pfd[0];
    wl_list_insert(b->clip_readers.prev, &r->link);
    r->ev_src = wl_event_loop_add_fd(b->loop, pfd[0], WL_EVENT_READABLE, on_clip_reader_fd, r);
    r->timer_src = wl_event_loop_add_timer(b->loop, on_clip_reader_timeout, r);
    if (!r->ev_src) {
        close(pfd[1]);
        clip_reader_destroy(r);
        return;
    }
    if (r->timer_src) wl_event_source_timer_update(r->timer_src, CLIP_IO_TIMEOUT_MS);

    wl_data_source_send_send(new_src->res, mime, pfd[1]);
    close(pfd[1]);
    wl_display_flush_clients(b->dpy);
}

static void data_device_release(struct wl_client *c, struct wl_resource *res) {
    (void)c;
    wl_resource_destroy(res);
}

static const struct wl_data_device_interface data_device_impl = {
    .start_drag = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release = data_device_release,
};

static void ddm_create_data_source(struct wl_client *c, struct wl_resource *res, uint32_t id) {
    struct bridge *b = wl_resource_get_user_data(res);
    struct data_source *src = calloc(1, sizeof(*src));
    if (!src) { wl_client_post_no_memory(c); return; }
    src->b = b;
    src->res = wl_resource_create(c, &wl_data_source_interface, wl_resource_get_version(res), id);
    if (!src->res) { free(src); wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(src->res, &data_source_impl, src, data_source_destructor);
}

static void ddm_get_data_device(struct wl_client *c, struct wl_resource *res,
                                uint32_t id, struct wl_resource *seat_res) {
    (void)seat_res;
    struct bridge *b = wl_resource_get_user_data(res);
    struct client_res *cr = calloc(1, sizeof(*cr));
    if (!cr) { wl_client_post_no_memory(c); return; }
    cr->res = wl_resource_create(c, &wl_data_device_interface, wl_resource_get_version(res), id);
    if (!cr->res) { free(cr); wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(cr->res, &data_device_impl, cr, client_res_destructor);
    wl_list_insert(b->data_devices.prev, &cr->link);
    /* Wayland wl_data_device spec & Qt 5.6.3 QWaylandClient safety:
     * NEVER emit wl_data_device.selection during initial get_data_device() roundtrip
     * before QWaylandIntegration finishes initializing QWaylandClipboard and the client
     * commits a toplevel surface with keyboard focus (doing so crashes lipstick with SEGV). */
    sync_host_clipboard_for_client(b, c);
}

static const struct wl_data_device_manager_interface data_device_manager_impl = {
    .create_data_source = ddm_create_data_source,
    .get_data_device = ddm_get_data_device,
};

static void bind_data_device_manager(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    if (!client_is_authorized(c)) {
        wl_client_post_implementation_error(c, "unauthorized uid");
        return;
    }
    struct wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, ver < 3 ? ver : 3, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &data_device_manager_impl, data, NULL);
}

/* ---------------- Synthetic Sailfish Switcher edge-swipe ---------------- */
static void send_synth_touch(struct bridge *b, int kind, double x, double y) {
    struct surface *sf = b->active_surface;
    if (!sf || !sf->res) return;
    struct wl_client *target = wl_resource_get_client(sf->res);
    uint32_t t = now_ms();
    wl_fixed_t fx = wl_fixed_from_double(x);
    wl_fixed_t fy = wl_fixed_from_double(y);

    struct client_res *cr;
    wl_list_for_each(cr, &b->touch_resources, link) {
        if (wl_resource_get_client(cr->res) != target)
            continue;
        if (kind == INPUT_ACTION_DOWN) {
            wl_touch_send_down(cr->res, wl_display_next_serial(b->dpy), t, sf->res, SWITCHER_TOUCH_ID, fx, fy);
        } else if (kind == INPUT_ACTION_MOVE) {
            wl_touch_send_motion(cr->res, t, SWITCHER_TOUCH_ID, fx, fy);
        } else if (kind == INPUT_ACTION_UP) {
            wl_touch_send_up(cr->res, wl_display_next_serial(b->dpy), t, SWITCHER_TOUCH_ID);
        }
        wl_touch_send_frame(cr->res);
    }
    wl_display_flush_clients(b->dpy);
}

static void stop_switcher_swipe(struct bridge *b) {
    if (!b) return;
    if (b->switcher_timer)
        wl_event_source_timer_update(b->switcher_timer, 0);
    b->switcher_active = false;
    b->switcher_step = 0;
}

static int on_switcher_timer(void *ud) {
    struct bridge *b = ud;
    if (!b->switcher_active || !b->active_surface) {
        stop_switcher_swipe(b);
        return 0;
    }
    double w = b->width ? (double)b->width : 1080.0;
    double h = b->height ? (double)b->height : 2400.0;
    double y = h * 0.5;
    double x0 = b->switcher_from_right ? (w - 2.0) : 2.0;
    double x1 = b->switcher_from_right ? (w * 0.40) : (w * 0.60);

    b->switcher_step++;
    if (b->switcher_step < SWITCHER_SWIPE_STEPS) {
        double frac = (double)b->switcher_step / (double)(SWITCHER_SWIPE_STEPS - 1);
        double ease = 1.0 - (1.0 - frac) * (1.0 - frac);
        double x = x0 + (x1 - x0) * ease;
        send_synth_touch(b, INPUT_ACTION_MOVE, x, y);
        wl_event_source_timer_update(b->switcher_timer, SWITCHER_STEP_MS);
    } else {
        send_synth_touch(b, INPUT_ACTION_UP, x1, y);
        stop_switcher_swipe(b);
    }
    return 0;
}

static void start_switcher_swipe(struct bridge *b, bool from_right, const char *source) {
    if (!b || !b->active_surface) return;
    if (b->switcher_active) return;

    /* Cancel any held real touches first so Lipstick's PeekFilter receives a clean edge swipe. */
    bool had_real_touch = false;
    for (int i = 0; i < 32; i++) {
        if (b->touch_down[i]) { had_real_touch = true; break; }
    }
    if (had_real_touch) {
        struct client_res *cr;
        wl_list_for_each(cr, &b->touch_resources, link) {
            wl_touch_send_cancel(cr->res);
            wl_touch_send_frame(cr->res);
        }
        memset(b->touch_down, 0, sizeof(b->touch_down));
    }

    if (!b->switcher_timer)
        b->switcher_timer = wl_event_loop_add_timer(b->loop, on_switcher_timer, b);
    if (!b->switcher_timer) return;

    double w = b->width ? (double)b->width : 1080.0;
    double h = b->height ? (double)b->height : 2400.0;
    double x0 = from_right ? (w - 2.0) : 2.0;
    double y = h * 0.5;

    b->switcher_active = true;
    b->switcher_from_right = from_right;
    b->switcher_step = 0;
    fprintf(stderr, "SFOS_SWITCHER_TRIGGER source=%s edge=%s res=%ux%u\n",
            source ? source : "unknown", from_right ? "right" : "left", b->width, b->height);
    fflush(stderr);
    send_synth_touch(b, INPUT_ACTION_DOWN, x0, y);
    wl_event_source_timer_update(b->switcher_timer, SWITCHER_STEP_MS);
}

/* ---------------- Local Unix control socket (async non-blocking, root-only) ---------------- */
static void ctl_client_destroy(struct ctl_client *cc) {
    if (!cc) return;
    if (cc->b && cc->b->ctl_client_count > 0)
        cc->b->ctl_client_count--;
    if (cc->ev_src) wl_event_source_remove(cc->ev_src);
    if (cc->timer_src) wl_event_source_remove(cc->timer_src);
    if (cc->fd >= 0) close(cc->fd);
    free(cc->rx_buf);
    free(cc->tx_buf);
    wl_list_remove(&cc->link);
    free(cc);
}

static void cleanup_ctl_clients(struct bridge *b) {
    struct ctl_client *cc, *tmp;
    wl_list_for_each_safe(cc, tmp, &b->ctl_clients, link)
        ctl_client_destroy(cc);
}

static void ctl_client_pump_write(struct ctl_client *cc) {
    while (cc->tx_off < cc->tx_len) {
        ssize_t n = write(cc->fd, cc->tx_buf + cc->tx_off, cc->tx_len - cc->tx_off);
        if (n > 0) {
            cc->tx_off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (cc->ev_src)
                wl_event_source_fd_update(cc->ev_src, WL_EVENT_WRITABLE);
            if (cc->timer_src)
                wl_event_source_timer_update(cc->timer_src, CTL_IO_TIMEOUT_MS);
            return;
        } else {
            ctl_client_destroy(cc);
            return;
        }
    }
    ctl_client_destroy(cc);
}

static void ctl_client_dispatch(struct ctl_client *cc) {
    if (!cc || cc->writing) return;
    cc->writing = true;
    struct bridge *b = cc->b;

    char *cmd = cc->rx_buf ? cc->rx_buf : "";
    size_t total = cc->rx_len;
    /* Strip at most one trailing protocol newline (\r\n or \n) so multiline
     * clip-set payloads preserve legitimate content newlines. */
    if (total > 0 && cmd[total - 1] == '\n') {
        cmd[--total] = '\0';
        if (total > 0 && cmd[total - 1] == '\r')
            cmd[--total] = '\0';
    } else if (total > 0 && cmd[total - 1] == '\r') {
        cmd[--total] = '\0';
    }

    const char *resp = NULL;
    size_t resp_len = 0;

    if (!strcmp(cmd, "switcher") || !strcmp(cmd, "switcher-left")) {
        start_switcher_swipe(b, false, "ctl_sock");
        resp = "OK switcher-left\n";
        resp_len = 17;
    } else if (!strcmp(cmd, "switcher-right")) {
        start_switcher_swipe(b, true, "ctl_sock");
        resp = "OK switcher-right\n";
        resp_len = 18;
    } else if (!strncmp(cmd, "clip-set ", 9)) {
        handle_android_clipboard(b, cmd + 9, total - 9);
        resp = "OK clip-set\n";
        resp_len = 12;
    } else if (!strcmp(cmd, "clip-get")) {
        if (b->last_sailfish_clip && b->last_sailfish_clip_len > 0) {
            resp = b->last_sailfish_clip;
            resp_len = b->last_sailfish_clip_len;
        } else if (b->host_clip_data && b->host_clip_len > 0) {
            resp = b->host_clip_data;
            resp_len = b->host_clip_len;
        } else {
            resp = "";
            resp_len = 0;
        }
    } else {
        resp = "ERR unknown\n";
        resp_len = 12;
    }

    if (resp_len == 0) {
        ctl_client_destroy(cc);
        return;
    }
    cc->tx_buf = malloc(resp_len);
    if (!cc->tx_buf) {
        ctl_client_destroy(cc);
        return;
    }
    memcpy(cc->tx_buf, resp, resp_len);
    cc->tx_len = resp_len;
    cc->tx_off = 0;
    ctl_client_pump_write(cc);
}

static int on_ctl_client_timeout(void *ud) {
    struct ctl_client *cc = ud;
    if (!cc->writing && cc->rx_buf && cc->rx_len >= 9 &&
        !strncmp(cc->rx_buf, "clip-set ", 9) && cc->rx_buf[cc->rx_len - 1] == '\n') {
        ctl_client_dispatch(cc);
        return 0;
    }
    ctl_client_destroy(cc);
    return 0;
}

static int on_ctl_client_fd(int fd, uint32_t mask, void *ud) {
    struct ctl_client *cc = ud;
    if (mask & WL_EVENT_ERROR) {
        ctl_client_destroy(cc);
        return 0;
    }
    if (cc->writing) {
        if (mask & WL_EVENT_HANGUP) {
            ctl_client_destroy(cc);
            return 0;
        }
        if (mask & WL_EVENT_WRITABLE)
            ctl_client_pump_write(cc);
        return 0;
    }

    const size_t max_cmd = CLIP_MAX_BYTES + 64u;
    char tmp[8192];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            size_t avail = max_cmd - cc->rx_len;
            size_t take = (size_t)n < avail ? (size_t)n : avail;
            if (take > 0) {
                if (cc->rx_len + take + 1 > cc->rx_cap) {
                    size_t ncap = cc->rx_cap ? cc->rx_cap * 2 : 4096;
                    while (ncap < cc->rx_len + take + 1) ncap *= 2;
                    if (ncap > max_cmd + 1) ncap = max_cmd + 1;
                    char *nb = realloc(cc->rx_buf, ncap);
                    if (!nb) {
                        ctl_client_destroy(cc);
                        return 0;
                    }
                    cc->rx_buf = nb;
                    cc->rx_cap = ncap;
                }
                memcpy(cc->rx_buf + cc->rx_len, tmp, take);
                cc->rx_len += take;
                cc->rx_buf[cc->rx_len] = '\0';
            }
            if (cc->rx_len >= max_cmd) {
                ctl_client_dispatch(cc);
                return 0;
            }
        } else if (n == 0) {
            ctl_client_dispatch(cc);
            return 0;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (cc->rx_buf && cc->rx_len > 0) {
                if (strncmp(cc->rx_buf, "clip-set ", 9) != 0 &&
                    memchr(cc->rx_buf, '\n', cc->rx_len) != NULL) {
                    ctl_client_dispatch(cc);
                    return 0;
                }
                if (!strncmp(cc->rx_buf, "clip-set ", 9) &&
                    cc->rx_buf[cc->rx_len - 1] == '\n' && cc->timer_src) {
                    wl_event_source_timer_update(cc->timer_src, CTL_CLIPSET_IDLE_MS);
                }
            }
            return 0;
        } else {
            ctl_client_destroy(cc);
            return 0;
        }
    }
}

static int on_ctl_fd(int fd, uint32_t mask, void *ud) {
    struct bridge *b = ud;
    if (!(mask & WL_EVENT_READABLE)) return 0;
    for (int iter = 0; iter < 8; iter++) {
        int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
            clen != sizeof(cred) || cred.uid != 0) {
            close(cfd);
            continue;
        }
        while (b->ctl_client_count >= CTL_MAX_CLIENTS && !wl_list_empty(&b->ctl_clients)) {
            struct ctl_client *oldest = wl_container_of(b->ctl_clients.next, oldest, link);
            ctl_client_destroy(oldest);
        }
        struct ctl_client *cc = calloc(1, sizeof(*cc));
        if (!cc) {
            close(cfd);
            continue;
        }
        cc->b = b;
        cc->fd = cfd;
        wl_list_insert(b->ctl_clients.prev, &cc->link);
        b->ctl_client_count++;
        cc->ev_src = wl_event_loop_add_fd(b->loop, cfd, WL_EVENT_READABLE, on_ctl_client_fd, cc);
        cc->timer_src = wl_event_loop_add_timer(b->loop, on_ctl_client_timeout, cc);
        if (!cc->ev_src) {
            ctl_client_destroy(cc);
            continue;
        }
        if (cc->timer_src)
            wl_event_source_timer_update(cc->timer_src, CTL_IO_TIMEOUT_MS);
    }
    return 0;
}

static void init_control_socket(struct bridge *b) {
    b->ctl_fd = -1;
    b->ctl_path[0] = '\0';
    if (b->wl_sock_name && b->wl_sock_name[0] == '/') {
        const char *slash = strrchr(b->wl_sock_name, '/');
        if (slash && slash > b->wl_sock_name) {
            size_t dlen = (size_t)(slash - b->wl_sock_name);
            if (dlen < sizeof(b->ctl_path) - 16) {
                memcpy(b->ctl_path, b->wl_sock_name, dlen);
                snprintf(b->ctl_path + dlen, sizeof(b->ctl_path) - dlen, "/control.sock");
            }
        }
    }
    if (!b->ctl_path[0]) {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (rt && *rt)
            snprintf(b->ctl_path, sizeof(b->ctl_path), "%s/control.sock", rt);
        else
            snprintf(b->ctl_path, sizeof(b->ctl_path), "/run/sfos-anland/control.sock");
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(b->ctl_path) >= sizeof(sa.sun_path)) {
        close(fd);
        return;
    }
    strcpy(sa.sun_path, b->ctl_path);
    unlink(b->ctl_path);
    mode_t old_umask = umask(0077);
    int bind_rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
    umask(old_umask);
    if (bind_rc < 0) {
        close(fd);
        return;
    }
    (void)chown(b->ctl_path, 0, 0);
    if (chmod(b->ctl_path, 0600) < 0 || listen(fd, 8) < 0) {
        close(fd);
        unlink(b->ctl_path);
        return;
    }
    b->ctl_fd = fd;
    b->ctl_src = wl_event_loop_add_fd(b->loop, fd, WL_EVENT_READABLE, on_ctl_fd, b);
}

static int on_sigchld(int sig, void *ud) {
    (void)sig; (void)ud;
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    return 0;
}

static void harden_runtime_dir_and_socket(const char *wl_sock_name, bool pre_socket) {
    char rt_dir[512];
    char spath[512];
    rt_dir[0] = '\0';
    spath[0] = '\0';

    if (wl_sock_name && wl_sock_name[0] == '/') {
        snprintf(spath, sizeof(spath), "%s", wl_sock_name);
        const char *slash = strrchr(wl_sock_name, '/');
        if (slash && slash > wl_sock_name) {
            size_t dlen = (size_t)(slash - wl_sock_name);
            if (dlen < sizeof(rt_dir)) {
                memcpy(rt_dir, wl_sock_name, dlen);
                rt_dir[dlen] = '\0';
            }
        }
    } else {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !*rt)
            rt = "/run/sfos-anland";
        snprintf(rt_dir, sizeof(rt_dir), "%s", rt);
        if (wl_sock_name && *wl_sock_name)
            snprintf(spath, sizeof(spath), "%s/%s", rt, wl_sock_name);
    }

    if (pre_socket && rt_dir[0]) {
        mkdir(rt_dir, 0750);
        (void)chown(rt_dir, 0, 100000);
        (void)chmod(rt_dir, 0750);
    } else if (!pre_socket) {
        if (rt_dir[0]) {
            (void)chown(rt_dir, 0, 100000);
            (void)chmod(rt_dir, 0750);
        }
        if (spath[0]) {
            (void)chown(spath, 0, 100000);
            (void)chmod(spath, 0660);
        }
    }
}

int main(int argc, char **argv) {
    struct bridge b;
    memset(&b, 0, sizeof(b));
    b.anland_sock = "/run/display.sock";
    b.wl_sock_name = "wayland-anland";
    b.width = 1080;
    b.height = 2400;
    b.refresh_mhz = 60000;
    read_bridge_viewport_env(&b.width, &b.height, &b.refresh_mhz);
    b.keymap_fd = -1;
    b.ctl_fd = -1;
    b.last_slot_idx = -1;
    for (int i = 0; i < MAX_BUFS; i++) b.slots[i].fd = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--anland-sock") && i + 1 < argc) b.anland_sock = argv[++i];
        else if (!strcmp(argv[i], "--wayland-name") && i + 1 < argc) b.wl_sock_name = argv[++i];
        else if (!strcmp(argv[i], "--mmap")) b.force_mmap = true;
        else if (!strcmp(argv[i], "--keepalive-ms") && i + 1 < argc) b.keepalive_ms = (uint32_t)atoi(argv[++i]);
    }

    g_bridge = &b;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    wl_list_init(&b.surfaces);
    wl_list_init(&b.outputs);
    wl_list_init(&b.touch_resources);
    wl_list_init(&b.kbd_resources);
    wl_list_init(&b.ptr_resources);
    wl_list_init(&b.data_devices);
    wl_list_init(&b.clip_readers);
    wl_list_init(&b.clip_writers);
    wl_list_init(&b.ctl_clients);

    b.keymap_fd = create_minimal_keymap(&b.keymap_size);
    if (!b.force_mmap) {
        if (!gpu_init(&b.gpu))
            fprintf(stderr, "sfos-anland-bridge: surfaceless EGL unavailable, using direct MMAP_NEON DMA-BUF tier\n");
    }

    b.dpy = wl_display_create();
    if (!b.dpy) {
        fprintf(stderr, "sfos-anland-bridge: wl_display_create failed\n");
        return 1;
    }
    b.loop = wl_display_get_event_loop(b.dpy);
    b.sigchld_src = wl_event_loop_add_signal(b.loop, SIGCHLD, on_sigchld, &b);
    b.client_created_listener.notify = on_wl_client_created;
    wl_display_add_client_created_listener(b.dpy, &b.client_created_listener);

    wl_global_create(b.dpy, &wl_compositor_interface, 4, &b, bind_compositor);
    wl_global_create(b.dpy, &wl_shell_interface, 1, &b, bind_shell);
    wl_global_create(b.dpy, &xdg_wm_base_interface, 2, &b, bind_xdg);
    wl_global_create(b.dpy, &zwp_linux_dmabuf_v1_interface, 3, &b, bind_dmabuf);
    wl_global_create(b.dpy, &wl_output_interface, 2, &b, bind_output);
    wl_global_create(b.dpy, &wl_seat_interface, 5, &b, bind_seat);
    wl_global_create(b.dpy, &wl_data_device_manager_interface, 3, &b, bind_data_device_manager);
    wl_display_init_shm(b.dpy);
    wl_display_add_shm_format(b.dpy, WL_SHM_FORMAT_ABGR8888);
    wl_display_add_shm_format(b.dpy, WL_SHM_FORMAT_XBGR8888);

    harden_runtime_dir_and_socket(b.wl_sock_name, true);
    if (wl_display_add_socket(b.dpy, b.wl_sock_name) != 0) {
        fprintf(stderr, "sfos-anland-bridge: wl_display_add_socket(%s) failed: %s\n",
                b.wl_sock_name, strerror(errno));
        return 1;
    }
    harden_runtime_dir_and_socket(b.wl_sock_name, false);

    init_control_socket(&b);

    b.timer_src = wl_event_loop_add_timer(b.loop, on_anland_timer, &b);
    on_anland_timer(&b);

    fprintf(stderr, "sfos-anland-bridge: ready on WAYLAND_DISPLAY=%s (anland=%s ctl=%s)\n",
            b.wl_sock_name, b.anland_sock, b.ctl_fd >= 0 ? b.ctl_path : "none");
    fflush(stderr);

    wl_display_run(b.dpy);

    log_telemetry(&b, true);
    stop_switcher_swipe(&b);
    if (b.switcher_timer) wl_event_source_remove(b.switcher_timer);
    cleanup_ctl_clients(&b);
    if (b.ctl_src) wl_event_source_remove(b.ctl_src);
    if (b.ctl_fd >= 0) {
        close(b.ctl_fd);
        if (b.ctl_path[0]) unlink(b.ctl_path);
    }
    if (b.sigchld_src) wl_event_source_remove(b.sigchld_src);
    wl_list_remove(&b.client_created_listener.link);
    cleanup_clipboard_io(&b);
    detach_anland_sources(&b);
    release_last_frame_snapshot(&b);
    if (b.anland) disconnect(b.anland);
    if (b.keymap_fd >= 0) close(b.keymap_fd);
    wl_display_destroy(b.dpy);
    return 0;
}
