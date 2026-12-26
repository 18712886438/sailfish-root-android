/*
 * fdhelper — a tiny root helper for the "connect with root" mode.
 *
 * The Android app cannot connect() directly to the daemon's unix socket when it
 * lives in a root-only location (under /data/local/Droidspaces/, blocked by
 * SELinux/DAC for untrusted_app). Instead the app launches this helper through
 * `su -c`, the helper (running as root) connects to the daemon socket, then
 * hands the connected fd back to the app over a bridge unix socket the app is
 * listening on (SCM_RIGHTS). Once the fd is in the app's process it can drive
 * the daemon exactly as if it had connected itself.
 *
 *   usage: libfdhelper.so <daemon_socket_path> <bridge_socket_path>
 *
 * A second, side-channel mode lets the app probe socket existence from root
 * context: when the daemon socket lives in a root-only location the app cannot
 * stat() it directly, so it runs the helper via `su -c` just to check the type.
 *
 *   usage: libfdhelper.so <daemon_socket_path> test
 *
 *   exit 0 -> path exists under /data/local/Droidspaces/ and is a unix socket
 *   exit 1 -> anything else (outside allowed prefix / missing / wrong type)
 *
 * It is shipped inside the APK as lib*.so so Android extracts it into the app's
 * nativeLibraryDir with execute permission.
 */
#include <android/log.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "socket_utils.h"

#define TAG "AnlandFdHelper"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

#define ALLOWED_DAEMON_PREFIX "/data/local/Droidspaces"
#define ALLOWED_DAEMON_PREFIX_SLASH "/data/local/Droidspaces/"

static bool has_allowed_droidspaces_prefix(const char *canon_path)
{
    if (!canon_path)
        return false;
    return strcmp(canon_path, ALLOWED_DAEMON_PREFIX) == 0 ||
           strncmp(canon_path, ALLOWED_DAEMON_PREFIX_SLASH,
                   strlen(ALLOWED_DAEMON_PREFIX_SLASH)) == 0;
}

static bool validate_daemon_socket_path(const char *raw_path, char *out_canon, size_t out_sz)
{
    if (!raw_path || raw_path[0] != '/' || !out_canon || out_sz == 0)
        return false;

    for (const unsigned char *p = (const unsigned char *)raw_path; *p; p++) {
        if (*p < 0x20 || *p == 0x7f)
            return false;
    }

    const char *slash = strrchr(raw_path, '/');
    if (!slash)
        return false;
    const char *leaf = slash + 1;
    if (leaf[0] == '\0' || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0)
        return false;

    char parent_raw[PATH_MAX];
    size_t parent_len = (size_t)(slash - raw_path);
    if (parent_len == 0)
        return false; /* root "/" is never under /data/local/Droidspaces */
    if (parent_len >= sizeof(parent_raw))
        return false;
    memcpy(parent_raw, raw_path, parent_len);
    parent_raw[parent_len] = '\0';

    char canon_parent[PATH_MAX];
    if (!realpath(parent_raw, canon_parent))
        return false;
    if (!has_allowed_droidspaces_prefix(canon_parent))
        return false;

    char candidate[PATH_MAX];
    int n = snprintf(candidate, sizeof(candidate), "%s/%s", canon_parent, leaf);
    if (n <= 0 || (size_t)n >= sizeof(candidate))
        return false;

    struct stat lst;
    if (lstat(candidate, &lst) != 0)
        return false;

    const char *final_path = candidate;
    char resolved_leaf[PATH_MAX];
    if (S_ISLNK(lst.st_mode)) {
        if (!realpath(candidate, resolved_leaf))
            return false;
        if (strncmp(resolved_leaf, ALLOWED_DAEMON_PREFIX_SLASH,
                    strlen(ALLOWED_DAEMON_PREFIX_SLASH)) != 0)
            return false;
        if (lstat(resolved_leaf, &lst) != 0)
            return false;
        final_path = resolved_leaf;
    }

    if (!S_ISSOCK(lst.st_mode))
        return false;

    size_t flen = strlen(final_path);
    if (flen >= out_sz || flen >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return false;
    memcpy(out_canon, final_path, flen + 1);
    return true;
}

static bool validate_bridge_socket_path(const char *raw_path)
{
    if (!raw_path || raw_path[0] != '/')
        return false;
    for (const unsigned char *p = (const unsigned char *)raw_path; *p; p++) {
        if (*p < 0x20 || *p == 0x7f)
            return false;
    }
    if (strlen(raw_path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return false;
    struct stat lst;
    if (lstat(raw_path, &lst) != 0 || !S_ISSOCK(lst.st_mode))
        return false;
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        LOGE("usage: %s <daemon_socket> <bridge_socket>", argv[0]);
        LOGE("       %s <daemon_socket> test", argv[0]);
        return 1;
    }

    char canon_daemon[PATH_MAX];
    bool valid_daemon = validate_daemon_socket_path(argv[1], canon_daemon, sizeof(canon_daemon));

    /* Probe mode: report whether the daemon socket exists as a unix socket
     * strictly under /data/local/Droidspaces/. */
    if (strcmp(argv[2], "test") == 0) {
        if (valid_daemon) {
            LOGI("test: '%s' -> '%s' is a valid Droidspaces socket", argv[1], canon_daemon);
            return 0;
        }
        LOGI("test: '%s' rejected or not a socket", argv[1]);
        return 1;
    }

    if (!valid_daemon) {
        LOGE("daemon socket '%s' failed canonical /data/local/Droidspaces/ validation", argv[1]);
        return 2;
    }

    const char *bridge_sock = argv[2];
    if (!validate_bridge_socket_path(bridge_sock)) {
        LOGE("bridge socket '%s' is not a direct unix socket", bridge_sock);
        return 3;
    }

    int dfd = try_connect_unix(canon_daemon);
    if (dfd < 0) {
        LOGE("connect to daemon socket '%s' failed", canon_daemon);
        return 2;
    }

    int bfd = try_connect_unix(bridge_sock);
    if (bfd < 0) {
        LOGE("connect to bridge socket '%s' failed", bridge_sock);
        close(dfd);
        return 3;
    }

    /* The one byte is just a non-empty payload to carry the ancillary fd. */
    char marker = 'F';
    if (send_fds(bfd, &marker, 1, &dfd, 1) < 0) {
        LOGE("send_fds failed");
        close(bfd);
        close(dfd);
        return 4;
    }

    LOGI("passed daemon fd to app");
    close(bfd);   /* fd already queued in the kernel; safe to close */
    close(dfd);
    return 0;
}
