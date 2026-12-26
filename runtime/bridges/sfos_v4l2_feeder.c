/*
 * sfos-v4l2-feeder: Feeds live YUV420P frames from Android SailfishCameraBridge
 * (/run/sfos-bridge/camera.sock) into a v4l2loopback device (/dev/video10, /dev/video11)
 * on demand so Sailfish Browser (WebRTC), GStreamer v4l2src, FFmpeg, and any Linux app
 * can use real Android front/rear cameras as standard V4L2 video capture devices without
 * keeping Camera2 active when no V4L2 consumer is streaming.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

/* v4l2loopback private consumer-count event (matches lkm/v4l2loopback/v4l2loopback.c) */
#ifndef V4L2LOOPBACK_EVENT_BASE
#define V4L2LOOPBACK_EVENT_BASE (V4L2_EVENT_PRIVATE_START)
#endif
#ifndef V4L2LOOPBACK_EVENT_OFFSET
#define V4L2LOOPBACK_EVENT_OFFSET 0x08E00000
#endif
#ifndef V4L2_EVENT_PRI_CLIENT_USAGE
#define V4L2_EVENT_PRI_CLIENT_USAGE (V4L2LOOPBACK_EVENT_BASE + V4L2LOOPBACK_EVENT_OFFSET + 1)
struct v4l2_event_client_usage {
    __u32 count;
};
#endif

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) {
    (void)s;
    g_stop = 1;
}

struct lens_info {
    uint8_t face;
    uint16_t angle, pw, ph, jw, jh, vw, vh;
    uint8_t focus;
};

static bool is_valid_preview_dim(uint16_t w, uint16_t h) {
    if (w < 2U || w > 4096U || h < 2U || h > 4096U) return false;
    if ((w & 1U) != 0U || (h & 1U) != 0U) return false;
    const uint64_t yuv_bytes = ((uint64_t)w * (uint64_t)h * 3ULL) / 2ULL;
    return yuv_bytes > 0ULL && yuv_bytes <= 0x00ffffffULL;
}

static bool is_valid_angle(uint16_t angle) {
    return angle == 0U || angle == 90U || angle == 180U || angle == 270U;
}

static int read_lens(const char *path, int want_idx, struct lens_info *out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint8_t cnt = 0;
    if (fread(&cnt, 1, 1, fp) != 1 || cnt == 0 || cnt > 16 || want_idx < 0 || want_idx >= (int)cnt) {
        fclose(fp);
        return -1;
    }
    uint8_t rec[16];
    for (int i = 0; i <= want_idx; i++) {
        if (fread(rec, 1, 16, fp) != 16) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);

    out->face  = rec[0];
    out->angle = (uint16_t)(((uint16_t)rec[1] << 8) | rec[2]);
    out->pw    = (uint16_t)(((uint16_t)rec[3] << 8) | rec[4]);
    out->ph    = (uint16_t)(((uint16_t)rec[5] << 8) | rec[6]);
    out->jw    = (uint16_t)(((uint16_t)rec[7] << 8) | rec[8]);
    out->jh    = (uint16_t)(((uint16_t)rec[9] << 8) | rec[10]);
    out->vw    = (uint16_t)(((uint16_t)rec[11] << 8) | rec[12]);
    out->vh    = (uint16_t)(((uint16_t)rec[13] << 8) | rec[14]);
    out->focus = rec[15];

    if ((out->face != 1U && out->face != 2U) ||
        !is_valid_angle(out->angle) ||
        !is_valid_preview_dim(out->pw, out->ph)) {
        return -1;
    }
    return 0;
}

static void rotate_plane_cw(const uint8_t *src, size_t sw, size_t sh, uint8_t *dst, uint16_t angle) {
    if (angle == 0U) {
        memcpy(dst, src, sw * sh);
        return;
    }
    if (angle == 180U) {
        for (size_t y = 0; y < sh; y++) {
            const uint8_t *srow = src + (sh - 1U - y) * sw;
            uint8_t *drow = dst + y * sw;
            for (size_t x = 0; x < sw; x++) drow[x] = srow[sw - 1U - x];
        }
        return;
    }
    const size_t dw = sh;
    const size_t dh = sw;
    if (angle == 90U) {
        for (size_t y = 0; y < dh; y++) {
            uint8_t *drow = dst + y * dw;
            const uint8_t *scol = src + y;
            for (size_t x = 0; x < dw; x++) drow[x] = scol[(sh - 1U - x) * sw];
        }
        return;
    }
    /* angle == 270U */
    for (size_t y = 0; y < dh; y++) {
        uint8_t *drow = dst + y * dw;
        const uint8_t *scol = src + (sw - 1U - y);
        for (size_t x = 0; x < dw; x++) drow[x] = scol[x * sw];
    }
}

static int read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n && !g_stop) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) {
                if (g_stop) return -1;
                continue;
            }
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return got == n ? 0 : -1;
}

static int write_exact(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n && !g_stop) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w < 0) {
            if (errno == EINTR) {
                if (g_stop) return -1;
                continue;
            }
            return -1;
        }
        if (w == 0) return -1;
        sent += (size_t)w;
    }
    return sent == n ? 0 : -1;
}

static int connect_cam_sock(const char *sock_path, uint8_t lens_idx) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(su.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(su.sun_path, sock_path, strlen(sock_path) + 1);
    if (connect(fd, (struct sockaddr *)&su, sizeof(su)) != 0) {
        close(fd);
        return -1;
    }
    /* Bit 6 (0x40) marks low-priority V4L2 background feeder so native jolla-camera takes precedence */
    uint8_t hello = (uint8_t)((lens_idx & 0x3fU) | 0x40U);
    if (write_exact(fd, &hello, 1) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void drain_usage_events(int vfd, uint32_t *consumers) {
    struct pollfd pfd;
    pfd.fd = vfd;
    pfd.events = POLLPRI;
    while (!g_stop) {
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 0);
        if (pr <= 0 || !(pfd.revents & POLLPRI)) break;
        struct v4l2_event ev;
        memset(&ev, 0, sizeof(ev));
        if (ioctl(vfd, VIDIOC_DQEVENT, &ev) < 0) break;
        if (ev.type == V4L2_EVENT_PRI_CLIENT_USAGE) {
            const struct v4l2_event_client_usage *cu =
                    (const struct v4l2_event_client_usage *)&ev.u;
            *consumers = cu->count;
        }
    }
}

/* Fallback consumer check via /proc/<pid>/fd when V4L2_EVENT_PRI_CLIENT_USAGE is unsupported */
static bool has_external_proc_opener(dev_t target_rdev) {
    if (target_rdev == 0) return false;
    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) return false;
    const pid_t self = getpid();
    bool found = false;
    struct dirent *pde;
    while (!found && (pde = readdir(proc_dir)) != NULL) {
        if (!isdigit((unsigned char)pde->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(pde->d_name);
        if (pid <= 0 || pid == self) continue;
        char fddir_path[64];
        snprintf(fddir_path, sizeof(fddir_path), "/proc/%d/fd", (int)pid);
        DIR *fd_dir = opendir(fddir_path);
        if (!fd_dir) continue;
        const int dfd = dirfd(fd_dir);
        struct dirent *fde;
        while (dfd >= 0 && (fde = readdir(fd_dir)) != NULL) {
            if (fde->d_name[0] == '.') continue;
            struct stat st;
            if (fstatat(dfd, fde->d_name, &st, 0) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == target_rdev) {
                found = true;
                break;
            }
        }
        closedir(fd_dir);
    }
    closedir(proc_dir);
    return found;
}

static void sleep_interruptible_ms(int ms) {
    struct pollfd dummy;
    memset(&dummy, 0, sizeof(dummy));
    dummy.fd = -1;
    (void)poll(NULL, 0, ms);
    (void)dummy;
}

int main(int argc, char **argv) {
    const char *dev_path  = argc > 1 ? argv[1] : "/dev/video10";
    int lens_idx          = argc > 2 ? atoi(argv[2]) : 0;
    int max_frames        = argc > 3 ? atoi(argv[3]) : 0; /* 0 = on-demand daemon */
    const char *meta_path = "/run/sfos-bridge/cameras.bin";
    const char *sock_path = "/run/sfos-bridge/camera.sock";

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do NOT set SA_RESTART: SIGTERM/SIGINT must interrupt blocking syscalls */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    struct lens_info lens;
    memset(&lens, 0, sizeof(lens));
    while (!g_stop && read_lens(meta_path, lens_idx, &lens) != 0) {
        sleep_interruptible_ms(500);
    }
    if (g_stop) return 0;

    int vfd = open(dev_path, O_RDWR | O_CLOEXEC);
    if (vfd < 0) {
        fprintf(stderr, "sfos-v4l2-feeder: open(%s) failed: %s\n", dev_path, strerror(errno));
        return 1;
    }

    struct stat dev_st;
    dev_t dev_rdev = 0;
    if (fstat(vfd, &dev_st) == 0 && S_ISCHR(dev_st.st_mode)) {
        dev_rdev = dev_st.st_rdev;
    }

    const bool swap_wh = (lens.angle == 90U || lens.angle == 270U);
    const uint32_t out_w = swap_wh ? (uint32_t)lens.ph : (uint32_t)lens.pw;
    const uint32_t out_h = swap_wh ? (uint32_t)lens.pw : (uint32_t)lens.ph;
    const size_t yb = (size_t)lens.pw * (size_t)lens.ph;
    const size_t uvb = (size_t)(lens.pw / 2U) * (size_t)(lens.ph / 2U);
    const size_t frame_bytes = yb + 2U * uvb;

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width        = out_w;
    fmt.fmt.pix.height       = out_h;
    fmt.fmt.pix.pixelformat  = V4L2_PIX_FMT_YUV420;
    fmt.fmt.pix.field        = V4L2_FIELD_NONE;
    fmt.fmt.pix.bytesperline = out_w;
    fmt.fmt.pix.sizeimage    = (uint32_t)frame_bytes;
    if (ioctl(vfd, VIDIOC_S_FMT, &fmt) < 0) {
        fprintf(stderr, "sfos-v4l2-feeder: VIDIOC_S_FMT(%s, %ux%u YU12) failed: %s\n",
                dev_path, out_w, out_h, strerror(errno));
        close(vfd);
        return 1;
    }
    if (fmt.fmt.pix.width != out_w ||
        fmt.fmt.pix.height != out_h ||
        fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUV420 ||
        fmt.fmt.pix.bytesperline != out_w ||
        fmt.fmt.pix.sizeimage != (uint32_t)frame_bytes) {
        fprintf(stderr,
                "sfos-v4l2-feeder: VIDIOC_S_FMT(%s) negotiated mismatched format "
                "(got %ux%u fourcc=0x%08x stride=%u size=%u, expected %ux%u fourcc=0x%08x stride=%u size=%zu)\n",
                dev_path, fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.pixelformat,
                fmt.fmt.pix.bytesperline, fmt.fmt.pix.sizeimage,
                out_w, out_h, (unsigned)V4L2_PIX_FMT_YUV420, out_w, frame_bytes);
        close(vfd);
        return 1;
    }

    uint8_t *frame = (uint8_t *)malloc(frame_bytes);
    uint8_t *rotated = (lens.angle != 0U) ? (uint8_t *)malloc(frame_bytes) : NULL;
    if (!frame || (lens.angle != 0U && !rotated)) {
        free(frame);
        free(rotated);
        close(vfd);
        return 1;
    }

    /* Prime v4l2loopback with 1 neutral black frame (Y=16, U=128, V=128) so exclusive_caps=1
     * exposes V4L2_CAP_VIDEO_CAPTURE + negotiated dimensions to WebRTC/GStreamer while idle,
     * without connecting to camera.sock or powering on Android Camera2. */
    memset(frame, 16, yb);
    memset(frame + yb, 128, 2U * uvb);
    if (write(vfd, frame, frame_bytes) != (ssize_t)frame_bytes) {
        fprintf(stderr, "sfos-v4l2-feeder: initial prime write(%s) failed: %s\n",
                dev_path, strerror(errno));
    }

    bool use_usage_events = false;
    uint32_t consumers = 0;
    if (max_frames <= 0) {
        struct v4l2_event_subscription sub;
        memset(&sub, 0, sizeof(sub));
        sub.type = V4L2_EVENT_PRI_CLIENT_USAGE;
        sub.flags = V4L2_EVENT_SUB_FL_SEND_INITIAL;
        if (ioctl(vfd, VIDIOC_SUBSCRIBE_EVENT, &sub) == 0) {
            use_usage_events = true;
            drain_usage_events(vfd, &consumers);
        }
    }

    fprintf(stderr, "sfos-v4l2-feeder: ready on %s (%ux%u YUV420P lens=%d rot=%u on_demand=%s)\n",
            dev_path, out_w, out_h, lens_idx, lens.angle,
            max_frames > 0 ? "oneshot" : (use_usage_events ? "v4l2_event" : "proc_scan"));

    int count = 0;
    while (!g_stop && (max_frames <= 0 || count < max_frames)) {
        if (max_frames <= 0) {
            if (use_usage_events) {
                drain_usage_events(vfd, &consumers);
                while (!g_stop && consumers == 0) {
                    struct pollfd pfd;
                    pfd.fd = vfd;
                    pfd.events = POLLPRI;
                    pfd.revents = 0;
                    int pr = poll(&pfd, 1, -1);
                    if (pr < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    drain_usage_events(vfd, &consumers);
                }
            } else {
                while (!g_stop && !has_external_proc_opener(dev_rdev)) {
                    sleep_interruptible_ms(500);
                }
                consumers = g_stop ? 0U : 1U;
            }
            if (g_stop || consumers == 0) continue;
        }

        int sfd = connect_cam_sock(sock_path, (uint8_t)lens_idx);
        if (sfd < 0) {
            sleep_interruptible_ms(800);
            continue;
        }

        int conn_frames = 0;
        while (!g_stop && (max_frames <= 0 || count < max_frames)) {
            if (max_frames <= 0) {
                if (use_usage_events) {
                    drain_usage_events(vfd, &consumers);
                    if (consumers == 0) {
                        fprintf(stderr, "sfos-v4l2-feeder: V4L2 consumer closed %s, releasing Android camera\n",
                                dev_path);
                        break;
                    }
                } else if ((conn_frames % 15) == 0 && !has_external_proc_opener(dev_rdev)) {
                    consumers = 0;
                    fprintf(stderr, "sfos-v4l2-feeder: V4L2 consumer closed %s, releasing Android camera\n",
                            dev_path);
                    break;
                }
            }

            uint8_t cmd = 0;
            if (write_exact(sfd, &cmd, 1) != 0) break;
            uint32_t hdr_be = 0;
            if (read_exact(sfd, &hdr_be, 4) != 0) break;
            uint32_t sz = ntohl(hdr_be) & 0x00ffffffu;
            if ((size_t)sz != frame_bytes) break;
            if (read_exact(sfd, frame, frame_bytes) != 0) break;

            const uint8_t *out_buf = frame;
            if (lens.angle != 0U && rotated) {
                rotate_plane_cw(frame, lens.pw, lens.ph, rotated, lens.angle);
                rotate_plane_cw(frame + yb, lens.pw / 2U, lens.ph / 2U, rotated + yb, lens.angle);
                rotate_plane_cw(frame + yb + uvb, lens.pw / 2U, lens.ph / 2U, rotated + yb + uvb, lens.angle);
                out_buf = rotated;
            }
            if (conn_frames == 0) {
                fprintf(stderr, "sfos-v4l2-feeder: streaming Android lens %d -> %s\n", lens_idx, dev_path);
            }
            ssize_t w = write(vfd, out_buf, frame_bytes);
            if (w != (ssize_t)frame_bytes) {
                if (w < 0 && errno == EINTR && g_stop) break;
                fprintf(stderr, "sfos-v4l2-feeder: write(%s) returned %zd (%s)\n",
                        dev_path, w, strerror(errno));
                break;
            }
            conn_frames++;
            count++;
        }
        close(sfd);

        /* Back off only if consumer still active and we were preempted by native jolla-camera */
        if (max_frames <= 0 && !g_stop && consumers > 0) {
            sleep_interruptible_ms(conn_frames == 0 ? 1200 : 400);
        }
    }

    fprintf(stderr, "sfos-v4l2-feeder: exiting after %d frame(s) on %s\n", count, dev_path);
    free(rotated);
    free(frame);
    close(vfd);
    return 0;
}
