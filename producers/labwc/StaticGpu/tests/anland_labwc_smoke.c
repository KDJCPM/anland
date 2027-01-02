/*
 * End-to-end smoke test for the static Anland build of labwc.
 *
 * The test plays the Android-side Anland consumer: it starts an Anland display
 * daemon, connects with libdisplay_consumer, hands it one CPU-mappable
 * 640x480 dmabuf, then spawns the labwc binary under test as the Anland
 * producer.  It verifies that the static labwc
 *   1. connects to the daemon and picks up the consumer's buffer pool,
 *   2. creates its XKB keymap (the old static build failed here with
 *      "Failed to allocate shm file for keymap" when /dev/shm was missing),
 *   3. paints a first frame into the consumer's dmabuf and signals the fence,
 *   4. stays alive for ~1 second after the first frame (no segfault), and
 *   5. exits on SIGTERM without a crash signature in its log.
 *
 * Android/Termux containers have no writable /dev/shm, while CI containers
 * usually do (Docker mounts a tmpfs there).  The test therefore prepares a
 * private mount namespace in the labwc child and makes /dev/shm unusable
 * before exec'ing labwc:
 *   unshare(CLONE_NEWNS) -> make / private -> umount2("/dev/shm", MNT_DETACH)
 * If a writable /dev/shm directory remains (Docker leaves the mountpoint
 * directory behind, and root can still create files there), a read-only tmpfs
 * is overmounted on /dev/shm inside the child namespace so shm_open() really
 * fails unless the static build's fallback is present.  If unprivileged
 * execution prevents the namespace/mount setup, the test prints a clear
 * warning and continues; it still checks the keymap/shm/crash log signatures.
 *
 * The test has no dependencies beyond libc, pthreads and the Anland consumer /
 * daemon libraries.  Exit status is 0 on success and non-zero on failure; on
 * failure the tail of the labwc log is printed on stderr.
 *
 * Usage:
 *   anland_labwc_smoke <labwc_binary> [socket_path] [xdg_runtime_dir]
 *
 * With no optional arguments the test creates /tmp/anland-labwc-smoke-XXXXXX
 * containing the daemon socket, XDG_RUNTIME_DIR, HOME and config directories.
 * If socket_path is an existing directory it is treated as the base directory
 * (<socket_path>/display.sock and <socket_path>/xdg).  Missing parent
 * directories for explicitly supplied paths are created and removed again when
 * they did not exist before the test.
 *
 * Environment notes:
 *   - Anland wire format 1 (HAL RGBA_8888) is used, as required by the Anland
 *     display protocol; the producer maps it to DRM_FORMAT_ABGR8888.
 *   - labwc is started without any --backend argument.  The Anland backend is
 *     selected through ANLAND_SOCKET (as in the static build's session
 *     contract).
 *   - XKB_CONFIG_ROOT is taken from the environment if set, otherwise from
 *     <labwc dir>/xkb (the packaged layout), otherwise /usr/share/X11/xkb.
 *   - WLR_RENDERER defaults to pixman (pure-static build); the hybrid build can
 *     set ANLAND_SMOKE_WLR_RENDERER=auto to exercise auto GPU-then-pixman
 *     fallback with the same harness.
 *   - libdisplay_consumer's wait_render_done() has a fixed 5 s deadline on a
 *     daemon-backed channel.  The harness therefore uses a 10 s readiness
 *     gate for the consumer session before waiting for the first frame; the
 *     native labwc reconnect tick is 200 ms so the first frame normally
 *     arrives in well under a second.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "display_consumer.h"
#include "display_daemon.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Consumer side geometry and format.  The Anland wire format is Android HAL:
 * 1 == RGBA_8888 (mapped by the producer to DRM_FORMAT_ABGR8888). */
#define SMOKE_WIDTH 640u
#define SMOKE_HEIGHT 480u
#define SMOKE_STRIDE (SMOKE_WIDTH * 4u)
#define SMOKE_HAL_FORMAT 1u
#define SMOKE_REFRESH 60000u
#define SMOKE_BUFFER_BYTES ((size_t)SMOKE_STRIDE * (size_t)SMOKE_HEIGHT)

/* Timing / retry budgets. */
#define SMOKE_HANDSHAKE_TIMEOUT_MS 10000
#define SMOKE_FIRST_FRAME_TIMEOUT_MS 10000
#define SMOKE_STABILITY_MS 1000
#define SMOKE_FENCE_TIMEOUT_MS 2000
#define SMOKE_TERM_TIMEOUT_MS 3000
#define SMOKE_LOG_TAIL_BYTES 8192
#define SMOKE_LOG_MAX_BYTES (4u * 1024u * 1024u)
#define SMOKE_MAX_CREATED_DIRS 32
#define SMOKE_MAX_XDG_ENTRIES 256

/* ------------------------------------------------------------------ state */

static char *g_labwc_binary;
static char g_tmpdir[PATH_MAX];
static char g_socket[PATH_MAX];
static char g_xdg[PATH_MAX];
static char g_config_dir[PATH_MAX];
static char g_xkb_root[PATH_MAX];
static char g_log_path[PATH_MAX];

static bool g_have_tmpdir;
static bool g_own_xdg;
static char g_created_dirs[SMOKE_MAX_CREATED_DIRS][PATH_MAX];
static int g_created_dir_count;
static bool g_cleaned;

static pid_t g_child = -1;
static int g_child_status;
static bool g_daemon_thread_started;
static daemon_ctx *g_daemon;
static pthread_t g_daemon_thread;
static display_ctx *g_consumer;

static int g_memfd = -1;
static uint32_t *g_map;
static size_t g_map_size;
static uint32_t *g_frame;
static size_t g_frame_nonzero;

static char **g_envp;
static int g_envc;

/* Entries that existed in a caller-provided XDG_RUNTIME_DIR before launch, so
 * newly created wayland-N sockets and lock files can be removed on teardown. */
static char g_xdg_before[SMOKE_MAX_XDG_ENTRIES][NAME_MAX + 1];
static int g_xdg_before_count;
static bool g_xdg_snapshot_valid;
static bool g_xdg_snapshot_overflow;

static bool g_shm_isolated;
static bool g_log_saw_consumer_connected;

extern char **environ;

/* ------------------------------------------------------- diagnostics/exit */

static void note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("anland_labwc_smoke: ", stdout);
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    fflush(stdout);
    va_end(ap);
}

static void usage(FILE *to)
{
    fprintf(to,
            "Usage: anland_labwc_smoke <labwc_binary> [socket_path] [xdg_runtime_dir]\n"
            "\n"
            "End-to-end smoke test for the static Anland labwc build.\n"
            "Runs an Anland display daemon + consumer in-process, spawns labwc with\n"
            "/dev/shm made unusable in a private mount namespace, verifies that the\n"
            "keymap is created, a first frame is rendered and the compositor stays\n"
            "alive without crashing.\n"
            "\n"
            "  labwc_binary     static labwc executable under test\n"
            "  socket_path      Anland daemon socket path (default: <tmp>/display.sock)\n"
            "                   If an existing directory is given, <dir>/display.sock\n"
            "                   is used.\n"
            "  xdg_runtime_dir  XDG_RUNTIME_DIR for labwc (default: <tmp>/xdg)\n"
            "\n"
            "Exits 0 on PASS and non-zero on failure (printing the labwc log tail).\n"
            "If mount-namespace isolation of /dev/shm is unavailable, a warning is\n"
            "printed and the test continues against the current environment.\n"
            "Run as root with CAP_SYS_ADMIN (or in docker --privileged) so that\n"
            "/dev/shm is really unusable and the static shm_open fix is exercised.\n"
            "\n"
            "Environment:\n"
            "  ANLAND_SMOKE_WLR_RENDERER  WLR_RENDERER passed to labwc (default:\n"
            "                             pixman; auto exercises the GPU attempt then\n"
            "                             pixman fallback path).\n");
}

/* Print the last chunk of the labwc log to stderr; safe to call when the log
 * was never created or is empty. */
static void dump_log_tail(void)
{
    if (!g_log_path[0])
        return;

    int fd = open(g_log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "anland_labwc_smoke: (labwc log %s unavailable: %s)\n",
                g_log_path, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        fprintf(stderr, "anland_labwc_smoke: (cannot stat labwc log %s)\n",
                g_log_path);
        return;
    }
    off_t size = st.st_size;
    off_t start = size > SMOKE_LOG_TAIL_BYTES ? size - SMOKE_LOG_TAIL_BYTES
                                               : 0;
    if (lseek(fd, start, SEEK_SET) < 0) {
        close(fd);
        fprintf(stderr, "anland_labwc_smoke: (cannot seek labwc log %s)\n",
                g_log_path);
        return;
    }

    fprintf(stderr,
            "----- labwc log tail (%lld bytes shown of %lld, %s) -----\n",
            (long long)(size - start), (long long)size, g_log_path);
    char buf[4096];
    int last = '\n';
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            (void)fwrite(buf, 1, (size_t)n, stderr);
            last = (unsigned char)buf[n - 1];
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            fprintf(stderr, "\nanland_labwc_smoke: (read labwc log: %s)\n",
                    strerror(errno));
            break;
        }
    }
    close(fd);
    if (last != '\n')
        fputc('\n', stderr);
    fprintf(stderr, "----- end labwc log tail -----\n");
    fflush(stderr);
}

static void fail_now(const char *file, int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "anland_labwc_smoke: FAIL %s:%d: ", file, line);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    dump_log_tail();
    fflush(stderr);
    exit(EXIT_FAILURE);
}

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond))                                                           \
            fail_now(__FILE__, __LINE__, __VA_ARGS__);                         \
    } while (0)

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static const char *signal_label(int sig)
{
    switch (sig) {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGBUS:
        return "SIGBUS";
    case SIGABRT:
        return "SIGABRT";
    case SIGILL:
        return "SIGILL";
    case SIGFPE:
        return "SIGFPE";
    case SIGSYS:
        return "SIGSYS";
    case SIGTERM:
        return "SIGTERM";
    case SIGKILL:
        return "SIGKILL";
    case SIGINT:
        return "SIGINT";
    default:
        return "unknown";
    }
}

static void format_status(int status, char *buf, size_t size)
{
    if (WIFEXITED(status))
        snprintf(buf, size, "exit code %d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        snprintf(buf, size, "signal %d (%s)", WTERMSIG(status),
                 signal_label(WTERMSIG(status)));
    else
        snprintf(buf, size, "status 0x%x", (unsigned)status);
}

static bool status_is_crash(int status)
{
    if (!WIFSIGNALED(status))
        return false;
    switch (WTERMSIG(status)) {
    case SIGSEGV:
    case SIGBUS:
    case SIGABRT:
    case SIGILL:
    case SIGFPE:
    case SIGSYS:
        return true;
    default:
        return false;
    }
}

/* --------------------------------------------------------- path utilities */

static bool path_is_dir(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool path_is_regular(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool path_dirname(const char *path, char *out, size_t cap)
{
    size_t n = strlen(path);
    if (n == 0 || n >= cap)
        return false;
    memcpy(out, path, n + 1);
    char *slash = strrchr(out, '/');
    if (!slash) {
        if (cap < 2)
            return false;
        out[0] = '.';
        out[1] = '\0';
    } else if (slash == out) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    return true;
}

static void track_created_dir(const char *path)
{
    if (g_created_dir_count >= SMOKE_MAX_CREATED_DIRS)
        return;
    if (strlen(path) >= sizeof(g_created_dirs[0]))
        return;
    snprintf(g_created_dirs[g_created_dir_count], sizeof(g_created_dirs[0]),
             "%s", path);
    g_created_dir_count++;
}

/* mkdir -p, recording every directory this call actually created so cleanup
 * can remove exactly those (and never a pre-existing caller directory). */
static int mkdir_p_tracked(const char *path)
{
    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }
    char buf[PATH_MAX];
    if (strlen(path) >= sizeof(buf)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(buf, path);

    size_t len = strlen(buf);
    while (len > 1 && buf[len - 1] == '/')
        buf[--len] = '\0';

    for (char *p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (buf[0] && mkdir(buf, 0700) == 0)
            track_created_dir(buf);
        else if (errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(buf, 0700) == 0)
        track_created_dir(buf);
    else if (errno != EEXIST)
        return -1;

    struct stat st;
    if (stat(buf, &st) != 0)
        return -1;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

/* Remove a directory tree that the test itself created.  Never call this on a
 * caller-owned directory; symlinks are unlinked rather than followed. */
static void remove_tree(const char *path)
{
    if (!path || !*path || !strcmp(path, "/") || !strcmp(path, ".") ||
        !strcmp(path, ".."))
        return;

    struct stat st;
    if (lstat(path, &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }

    DIR *dir = opendir(path);
    if (!dir) {
        (void)rmdir(path);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n > 0 && (size_t)n < sizeof(child))
            remove_tree(child);
    }
    closedir(dir);
    (void)rmdir(path);
}

static void ensure_socket_parent(const char *sock_path)
{
    char parent[PATH_MAX];
    if (!path_dirname(sock_path, parent, sizeof(parent)))
        fail_now(__FILE__, __LINE__, "socket path is too long: %s", sock_path);
    if (!strcmp(parent, "/") || !strcmp(parent, "."))
        return;
    if (mkdir_p_tracked(parent) != 0)
        fail_now(__FILE__, __LINE__, "cannot create socket directory '%s': %s",
                 parent, strerror(errno));
}

/* Resolve the XKB data root: explicit environment wins, then an xkb/ sibling
 * of the labwc binary (the packaged layout), then the system tree. */
static void resolve_xkb_root(const char *binary)
{
    const char *env = getenv("XKB_CONFIG_ROOT");
    if (env && *env) {
        CHECK(path_is_dir(env), "XKB_CONFIG_ROOT='%s' is not a directory", env);
        int n = snprintf(g_xkb_root, sizeof(g_xkb_root), "%s", env);
        CHECK(n > 0 && (size_t)n < sizeof(g_xkb_root),
              "XKB_CONFIG_ROOT path is too long");
        return;
    }

    char dirs[3][PATH_MAX];
    int ndirs = 0;
    if (!path_dirname(binary, dirs[ndirs], sizeof(dirs[0])))
        fail_now(__FILE__, __LINE__, "labwc binary path is too long: %s",
                 binary);
    ndirs++;
    char resolved[PATH_MAX];
    if (realpath(binary, resolved) != NULL) {
        char rdir[PATH_MAX];
        if (path_dirname(resolved, rdir, sizeof(rdir)) &&
            strcmp(rdir, dirs[0]) != 0 && ndirs < (int)(sizeof(dirs) / sizeof(dirs[0]))) {
            snprintf(dirs[ndirs], sizeof(dirs[0]), "%s", rdir);
            ndirs++;
        }
    }

    for (int i = 0; i < ndirs; i++) {
        char candidate[PATH_MAX];
        char rules[PATH_MAX];
        int n = snprintf(candidate, sizeof(candidate), "%s/xkb", dirs[i]);
        if (n <= 0 || (size_t)n >= sizeof(candidate))
            continue;
        n = snprintf(rules, sizeof(rules), "%s/rules/evdev.xml", candidate);
        if (n <= 0 || (size_t)n >= sizeof(rules))
            continue;
        if (path_is_dir(candidate) && path_is_regular(rules)) {
            snprintf(g_xkb_root, sizeof(g_xkb_root), "%s", candidate);
            return;
        }
    }

    if (path_is_dir("/usr/share/X11/xkb") &&
        path_is_regular("/usr/share/X11/xkb/rules/evdev.xml")) {
        snprintf(g_xkb_root, sizeof(g_xkb_root), "%s", "/usr/share/X11/xkb");
        return;
    }

    fail_now(__FILE__, __LINE__,
             "cannot locate XKB config data: no xkb/rules/evdev.xml next to "
             "'%s' and no /usr/share/X11/xkb; set XKB_CONFIG_ROOT",
             binary);
}

/* --------------------------------------------- caller-provided XDG entries */

static void snapshot_xdg_entries(void)
{
    g_xdg_before_count = 0;
    g_xdg_snapshot_overflow = false;
    g_xdg_snapshot_valid = false;
    DIR *dir = opendir(g_xdg);
    if (!dir)
        return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (g_xdg_before_count >= SMOKE_MAX_XDG_ENTRIES) {
            g_xdg_snapshot_overflow = true;
            break;
        }
        snprintf(g_xdg_before[g_xdg_before_count],
                 sizeof(g_xdg_before[0]), "%s", ent->d_name);
        g_xdg_before_count++;
    }
    closedir(dir);
    if (!g_xdg_snapshot_overflow)
        g_xdg_snapshot_valid = true;
}

static bool xdg_entry_was_present(const char *name)
{
    for (int i = 0; i < g_xdg_before_count; i++) {
        if (!strcmp(g_xdg_before[i], name))
            return true;
    }
    return false;
}

/* Remove wayland-* sockets/lock files that labwc created in a caller-owned
 * XDG_RUNTIME_DIR; files that existed before the test are never touched. */
static void remove_new_xdg_entries(void)
{
    if (!g_xdg_snapshot_valid || !g_xdg[0] || g_own_xdg)
        return;
    DIR *dir = opendir(g_xdg);
    if (!dir)
        return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (xdg_entry_was_present(ent->d_name))
            continue;
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", g_xdg, ent->d_name);
        if (n > 0 && (size_t)n < sizeof(path))
            (void)unlink(path);
    }
    closedir(dir);
}

/* ------------------------------------------------------ process management */

/* Reap the child if it already exited; returns true and stores its wait status
 * in *status_out.  Never blocks. */
static bool child_reap_nonblocking(int *status_out)
{
    if (g_child <= 0)
        return false;
    int status = 0;
    pid_t w;
    do {
        w = waitpid(g_child, &status, WNOHANG);
    } while (w < 0 && errno == EINTR);

    if (w == g_child) {
        g_child_status = status;
        g_child = -1;
        if (status_out)
            *status_out = status;
        return true;
    }
    if (w < 0 && errno == ECHILD) {
        /* Someone already reaped it; we cannot know the status. */
        g_child = -1;
        if (status_out)
            *status_out = g_child_status;
        return true;
    }
    return false;
}

/* Ask labwc to exit and reap it, escalating to SIGKILL after a timeout.  Sets
 * *killed_by_us when the SIGKILL escalation was needed. */
static int stop_labwc_process(bool *killed_by_us)
{
    if (killed_by_us)
        *killed_by_us = false;
    if (g_child <= 0)
        return g_child_status;

    pid_t pid = g_child;
    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, WNOHANG);
    } while (w < 0 && errno == EINTR);
    if (w == pid) {
        g_child = -1;
        g_child_status = status;
        return status;
    }
    if (w < 0 && errno == ECHILD) {
        g_child = -1;
        return g_child_status;
    }

    (void)kill(pid, SIGTERM);
    int64_t deadline = now_ms() + SMOKE_TERM_TIMEOUT_MS;
    while (now_ms() < deadline) {
        do {
            w = waitpid(pid, &status, WNOHANG);
        } while (w < 0 && errno == EINTR);
        if (w == pid) {
            g_child = -1;
            g_child_status = status;
            return status;
        }
        if (w < 0 && errno == ECHILD) {
            g_child = -1;
            return g_child_status;
        }
        usleep(20000);
    }

    if (killed_by_us)
        *killed_by_us = true;
    fprintf(stderr,
            "anland_labwc_smoke: warning: labwc pid %d did not exit within "
            "%d ms of SIGTERM; sending SIGKILL\n",
            (int)pid, SMOKE_TERM_TIMEOUT_MS);
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    g_child = -1;
    g_child_status = status;
    return status;
}

static void free_envp(void)
{
    if (!g_envp)
        return;
    for (int i = 0; i < g_envc; i++)
        free(g_envp[i]);
    free(g_envp);
    g_envp = NULL;
    g_envc = 0;
}

/* Idempotent teardown, also registered with atexit so failure paths clean up. */
static void cleanup_all(void)
{
    if (g_cleaned)
        return;
    g_cleaned = true;

    (void)stop_labwc_process(NULL);

    if (g_daemon) {
        daemon_stop(g_daemon);
        if (g_consumer) {
            display_ctx *ctx = g_consumer;
            g_consumer = NULL;
            disconnect(ctx);
        }
        if (g_daemon_thread_started) {
            (void)pthread_join(g_daemon_thread, NULL);
            g_daemon_thread_started = false;
        }
        daemon_destroy(g_daemon);
        g_daemon = NULL;
    } else if (g_consumer) {
        display_ctx *ctx = g_consumer;
        g_consumer = NULL;
        disconnect(ctx);
    }

    if (g_socket[0])
        (void)unlink(g_socket);
    if (g_log_path[0])
        (void)unlink(g_log_path);

    remove_new_xdg_entries();
    if (g_xdg[0] && g_own_xdg)
        remove_tree(g_xdg);

    for (int i = g_created_dir_count - 1; i >= 0; i--) {
        if (g_created_dirs[i][0])
            (void)rmdir(g_created_dirs[i]);
        g_created_dirs[i][0] = '\0';
    }
    g_created_dir_count = 0;

    if (g_have_tmpdir) {
        remove_tree(g_tmpdir);
        g_have_tmpdir = false;
    }

    if (g_map) {
        (void)munmap(g_map, g_map_size);
        g_map = NULL;
    }
    if (g_memfd >= 0) {
        close(g_memfd);
        g_memfd = -1;
    }
    free(g_frame);
    g_frame = NULL;
    free_envp();
}

/* -------------------------------------------------------- child environment */

static bool env_has_key(const char *entry, const char *key)
{
    size_t n = strlen(key);
    return !strncmp(entry, key, n) && entry[n] == '=';
}

static void env_append(const char *fmt, ...)
{
    char buf[PATH_MAX + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    CHECK(n > 0 && (size_t)n < sizeof(buf),
          "child environment entry is too long (key format: %s)", fmt);
    char *copy = strdup(buf);
    CHECK(copy, "out of memory building child environment");
    g_envp[g_envc++] = copy;
    g_envp[g_envc] = NULL;
}

/* Build the exact environment for labwc before fork() so the child only needs
 * async-signal-safe calls between fork() and execve(). */
static void build_child_env(void)
{
    static const char *const drop[] = {
        "ANLAND_SOCKET",
        "XDG_RUNTIME_DIR",
        "HOME",
        "XKB_CONFIG_ROOT",
        "XKB_CONFIG_EXTRA_PATH",
        "LABWC_CONFIG_DIR",
        "XDG_CONFIG_HOME",
        "WLR_RENDERER",
        "ANLAND_SMOKE_WLR_RENDERER",
    };
    size_t inherited = 0;
    if (environ) {
        while (environ[inherited])
            inherited++;
    }
    size_t capacity = inherited + 12;
    g_envp = calloc(capacity, sizeof(*g_envp));
    CHECK(g_envp, "out of memory building child environment");
    g_envc = 0;

    for (size_t i = 0; i < inherited; i++) {
        bool skip = false;
        for (size_t j = 0; j < sizeof(drop) / sizeof(drop[0]); j++) {
            if (env_has_key(environ[i], drop[j])) {
                skip = true;
                break;
            }
        }
        if (skip)
            continue;
        char *copy = strdup(environ[i]);
        CHECK(copy, "out of memory copying environment entry");
        g_envp[g_envc++] = copy;
    }
    g_envp[g_envc] = NULL;

    env_append("ANLAND_SOCKET=%s", g_socket);
    env_append("XDG_RUNTIME_DIR=%s", g_xdg);
    env_append("HOME=%s", g_tmpdir);
    env_append("XKB_CONFIG_ROOT=%s", g_xkb_root);
    env_append("LABWC_CONFIG_DIR=%s", g_config_dir);
    env_append("XDG_CONFIG_HOME=%s", g_config_dir);
    /* Default to pixman for the pure-static build.  ANLAND_SMOKE_WLR_RENDERER
     * lets the hybrid static-GPU workflow exercise auto mode (GPU attempt then
     * pixman fallback) with the same harness. */
    const char *renderer = getenv("ANLAND_SMOKE_WLR_RENDERER");
    if (!renderer || !*renderer) {
        renderer = "pixman";
    }
    env_append("WLR_RENDERER=%s", renderer);
}

/* ------------------------------------------------ child mount-namespace setup */

/* Result of the /dev/shm isolation attempted in the labwc child. */
struct shm_setup {
    int32_t unshare_errno;
    int32_t private_errno;
    int32_t umount_errno;
    int32_t umount_skipped;
    int32_t overmount_errno;
    int32_t overmounted;
    int32_t shm_absent;
    int32_t probe_ok;
};

/* Runs in the forked child BEFORE execve(); must stay async-signal-safe: only
 * raw syscalls and stack memory.  It gives the child its own mount namespace,
 * detaches /dev/shm, and if a writable residual directory remains (Docker
 * leaves /dev/shm behind after umount and root can write into it), overmounts
 * it with a read-only tmpfs.  Any failure is reported to the parent through
 * the setup pipe and does not stop the child from running labwc. */
static void setup_shm_isolation(struct shm_setup *out)
{
    memset(out, 0, sizeof(*out));
    struct stat st;

    if (unshare(CLONE_NEWNS) != 0) {
        out->unshare_errno = errno;
        goto probe;
    }
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
        out->private_errno = errno;
        goto probe;
    }

    errno = 0;
    if (umount2("/dev/shm", MNT_DETACH) != 0) {
        if (errno == ENOENT || errno == EINVAL)
            out->umount_skipped = 1; /* absent or not a mount point */
        else
            out->umount_errno = errno;
    }

    if (stat("/dev/shm", &st) != 0 || !S_ISDIR(st.st_mode)) {
        out->shm_absent = 1;
        goto probe;
    }

    /* A root-run test can still create files in the underlying /dev/shm
     * directory after umount; overmount it read-only so shm_open() fails. */
    if (mount("tmpfs", "/dev/shm", "tmpfs",
              MS_RDONLY | MS_NOSUID | MS_NODEV, "size=64k") != 0) {
        out->overmount_errno = errno;
    } else {
        out->overmounted = 1;
    }

probe:
    /* Verify that shm_open()-style creation in /dev/shm really fails now. */
    {
        int fd = open("/dev/shm/.anland_labwc_smoke_probe",
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                      0600);
        if (fd >= 0) {
            out->probe_ok = 1;
            close(fd);
            (void)unlink("/dev/shm/.anland_labwc_smoke_probe");
        }
    }
}

/* Report the child's /dev/shm isolation result; unavailable isolation is a
 * warning, not a test failure (see the file header). */
static void report_shm_isolation(const struct shm_setup *s)
{
    if (!s->probe_ok) {
        g_shm_isolated = true;
        if (s->shm_absent) {
            note("shm isolation: /dev/shm is absent in the labwc child "
                 "(matches Android)");
        } else if (s->overmounted) {
            note("shm isolation: /dev/shm detached and overmounted read-only "
                 "in the labwc child mount namespace");
        } else {
            note("shm isolation: /dev/shm is not usable for file creation in "
                 "the labwc child");
        }
        return;
    }

    g_shm_isolated = false;
    if (s->unshare_errno) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: unshare(CLONE_NEWNS) failed: %s; "
                "/dev/shm is still usable, so the static shm_open fallback may "
                "not be exercised. Run as root with CAP_SYS_ADMIN (for example "
                "docker --privileged) to make the test cover it.\n",
                strerror(s->unshare_errno));
    } else if (s->private_errno) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: could not make / a private mount "
                "namespace: %s; /dev/shm was left untouched and the static "
                "shm_open fallback may not be exercised.\n",
                strerror(s->private_errno));
    } else if (s->overmount_errno) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: /dev/shm remained writable after "
                "umount and a read-only tmpfs overmount failed: %s; the static "
                "shm_open fallback may not be exercised.\n",
                strerror(s->overmount_errno));
    } else {
        fprintf(stderr,
                "anland_labwc_smoke: warning: /dev/shm is still writable after "
                "the namespace setup; the static shm_open fallback may not be "
                "exercised.\n");
    }
    fflush(stderr);
}

static ssize_t read_pipe_exact(int fd, void *buf, size_t size)
{
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, (char *)buf + got, size - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            return -1;
        }
    }
    return (ssize_t)got;
}

static void spawn_labwc(void)
{
    /* labwc selects the Anland backend from ANLAND_SOCKET; no CLI options are
     * passed, exactly like the packaged launcher runs it. */
    char *child_argv[] = {g_labwc_binary, NULL};

    build_child_env();

    int log_fd = open(g_log_path,
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    CHECK(log_fd >= 0, "cannot open labwc log '%s': %s", g_log_path,
          strerror(errno));

    /* CLOEXEC pipe: the child writes the shm-isolation result and, on execve
     * failure, its errno; a successful exec closes the write end. */
    int setup_pipe[2];
    CHECK(pipe2(setup_pipe, O_CLOEXEC) == 0, "pipe2 failed: %s",
          strerror(errno));

    pid_t pid = fork();
    CHECK(pid >= 0, "fork failed: %s", strerror(errno));

    if (pid == 0) {
        /* Child: only async-signal-safe operations before execve(). */
        close(setup_pipe[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        (void)dup2(log_fd, STDOUT_FILENO);
        (void)dup2(log_fd, STDERR_FILENO);
        if (log_fd > STDERR_FILENO)
            close(log_fd);
        /* Avoid leaving an orphaned compositor if the test process dies. */
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);

        struct shm_setup setup;
        setup_shm_isolation(&setup);
        ssize_t reported = write(setup_pipe[1], &setup, sizeof(setup));
        (void)reported;

        execve(g_labwc_binary, child_argv, g_envp);
        int err = errno;
        ssize_t reported_err = write(setup_pipe[1], &err, sizeof(err));
        (void)reported_err;
        _exit(127);
    }

    g_child = pid;
    close(log_fd);
    close(setup_pipe[1]);

    struct shm_setup setup;
    memset(&setup, 0, sizeof(setup));
    ssize_t got = read_pipe_exact(setup_pipe[0], &setup, sizeof(setup));
    if (got != (ssize_t)sizeof(setup)) {
        close(setup_pipe[0]);
        fail_now(__FILE__, __LINE__,
                 "labwc child exited during /dev/shm namespace setup before "
                 "execve (only %zd of %zu setup bytes received)", got,
                 sizeof(setup));
    }

    int exec_errno = 0;
    ssize_t got_err = read_pipe_exact(setup_pipe[0], &exec_errno,
                                      sizeof(exec_errno));
    close(setup_pipe[0]);

    if (got_err == (ssize_t)sizeof(exec_errno)) {
        /* execve failed; the child will exit(127).  Reap it before reporting. */
        int wstatus = 0;
        while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
        }
        g_child = -1;
        fail_now(__FILE__, __LINE__, "execve('%s') failed: %s", g_labwc_binary,
                 strerror(exec_errno));
    }
    if (got_err < 0) {
        fail_now(__FILE__, __LINE__,
                 "reading exec status from labwc child failed: %s",
                 strerror(errno));
    }

    report_shm_isolation(&setup);
    note("spawned labwc pid=%d (log: %s)", (int)pid, g_log_path);
}

/* --------------------------------------------------------------- log checks */

/* Every signature below indicates a startup/keymap/shm/render failure of the
 * static labwc build.  Avoid generic "Failed" patterns: the static build may
 * legitimately log unrelated optional-feature messages. */
static const char *const g_log_failure_markers[] = {
    "Failed to allocate shm file for keymap",
    "Failed to allocate shm file for format table",
    "Failed to allocate shm file",
    "Failed to create XKB state",
    "failed to create xkb keymap",
    "cannot set keymap",
    "Segmentation fault",
    "Bus error",
    "Aborted",
    "unable to create Anland backend",
    "unable to create backend",
    "unable to start the wlroots backend",
    "unable to open wayland socket",
    "Failed to build output state",
};

/* Read the whole log (capped) into a malloc'd NUL-terminated buffer. */
static char *read_log(size_t *size_out)
{
    *size_out = 0;
    int fd = open(g_log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return NULL;
    }
    size_t size = (size_t)st.st_size;
    if (size > SMOKE_LOG_MAX_BYTES)
        size = SMOKE_LOG_MAX_BYTES;
    char *buf = malloc(size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, buf + got, size - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(fd);
    buf[got] = '\0';
    *size_out = got;
    return buf;
}

/* Return true when the log contains a failure signature; desc receives the
 * marker and the offending log line. */
static bool log_has_failure(char *desc, size_t desc_size)
{
    size_t len = 0;
    char *buf = read_log(&len);
    if (!buf)
        return false;
    for (size_t i = 0;
         i < sizeof(g_log_failure_markers) / sizeof(g_log_failure_markers[0]);
         i++) {
        const char *marker = g_log_failure_markers[i];
        char *match = strstr(buf, marker);
        if (!match)
            continue;
        char *start = match;
        while (start > buf && start[-1] != '\n')
            start--;
        char *end = match;
        while (*end && *end != '\n' && *end != '\r')
            end++;
        size_t n = (size_t)(end - start);
        if (n > 300)
            n = 300;
        snprintf(desc, desc_size, "'%s' in log line: %.*s", marker, (int)n,
                 start);
        free(buf);
        return true;
    }
    free(buf);
    return false;
}

static bool log_contains(const char *needle)
{
    size_t len = 0;
    char *buf = read_log(&len);
    bool found = buf && strstr(buf, needle) != NULL;
    free(buf);
    return found;
}

static void check_log_or_fail(void)
{
    char desc[512];
    if (log_has_failure(desc, sizeof(desc)))
        fail_now(__FILE__, __LINE__, "labwc log reports a failure: %s", desc);
}

/* Wait (up to timeout_ms) for labwc to report that it picked up the consumer
 * session.  This gives slow startups a 10 s budget before the consumer
 * library's fixed 5 s render-fence wait begins.  Failure to observe the
 * message is not fatal: the first-frame wait below still decides. */
static bool wait_for_consumer_connected(int timeout_ms)
{
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        check_log_or_fail();
        int wstatus = 0;
        if (child_reap_nonblocking(&wstatus)) {
            check_log_or_fail();
            char sbuf[64];
            format_status(wstatus, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "labwc exited before establishing the Anland consumer "
                     "session (%s)",
                     sbuf);
        }
        if (log_contains("consumer connected")) {
            g_log_saw_consumer_connected = true;
            return true;
        }
        if (now_ms() >= deadline)
            return false;
        usleep(20000);
    }
}

/* ------------------------------------------------------------ pixel checks */

static size_t count_nonzero(const uint32_t *pixels, size_t count)
{
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (pixels[i] != 0)
            n++;
    }
    return n;
}

static uint64_t fnv1a(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < size; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* The render fence may be -1 (CPU/synchronous or memfd without exportable
 * sync-file support) or an owned fd.  Wait briefly for a valid fence to
 * signal so a GPU-side producer cannot race our pixel read. */
static void finish_fence(int fence)
{
    if (fence < 0)
        return;
    struct pollfd pfd = {.fd = fence, .events = POLLIN};
    int rc;
    do {
        rc = poll(&pfd, 1, SMOKE_FENCE_TIMEOUT_MS);
    } while (rc < 0 && errno == EINTR);
    if (rc == 0) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: render fence %d was not "
                "signalled within %d ms; reading the buffer anyway\n",
                fence, SMOKE_FENCE_TIMEOUT_MS);
    } else if (rc < 0) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: poll(render fence %d) failed: "
                "%s; reading the buffer anyway\n",
                fence, strerror(errno));
    } else if (pfd.revents & POLLNVAL) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: render fence %d became invalid\n",
                fence);
    }
    close(fence);
}

/* --------------------------------------------------------------- daemon */

static void *daemon_thread_main(void *arg)
{
    daemon_run(arg);
    return NULL;
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    atexit(cleanup_all);

    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        usage(stdout);
        return EXIT_SUCCESS;
    }
    if (argc < 2 || argc > 4) {
        usage(stderr);
        return EXIT_FAILURE;
    }

    g_labwc_binary = argv[1];
    CHECK(g_labwc_binary[0] != '\0', "labwc_binary path is empty");
    CHECK(access(g_labwc_binary, X_OK) == 0,
          "labwc_binary '%s' is not executable: %s", g_labwc_binary,
          strerror(errno));

    char tmpl[] = "/tmp/anland-labwc-smoke-XXXXXX";
    CHECK(mkdtemp(tmpl) != NULL, "mkdtemp failed: %s", strerror(errno));
    int n = snprintf(g_tmpdir, sizeof(g_tmpdir), "%s", tmpl);
    CHECK(n > 0 && (size_t)n < sizeof(g_tmpdir), "temp directory path too long");
    g_have_tmpdir = true;

    /* Resolve optional socket_path / xdg_runtime_dir.  An existing directory as
     * the second argument is interpreted as a base directory. */
    bool base_dir = false;
    if (argc >= 3 && argv[2][0]) {
        if (path_is_dir(argv[2])) {
            base_dir = true;
            n = snprintf(g_socket, sizeof(g_socket), "%s/display.sock", argv[2]);
            CHECK(n > 0 && (size_t)n < sizeof(g_socket), "socket path too long");
        } else {
            n = snprintf(g_socket, sizeof(g_socket), "%s", argv[2]);
            CHECK(n > 0 && (size_t)n < sizeof(g_socket), "socket path too long");
        }
    }
    if (argc >= 4 && argv[3][0]) {
        n = snprintf(g_xdg, sizeof(g_xdg), "%s", argv[3]);
        CHECK(n > 0 && (size_t)n < sizeof(g_xdg),
              "XDG runtime dir path too long");
    } else if (base_dir) {
        n = snprintf(g_xdg, sizeof(g_xdg), "%s/xdg", argv[2]);
        CHECK(n > 0 && (size_t)n < sizeof(g_xdg),
              "XDG runtime dir path too long");
    }
    if (!g_socket[0]) {
        n = snprintf(g_socket, sizeof(g_socket), "%s/display.sock", g_tmpdir);
        CHECK(n > 0 && (size_t)n < sizeof(g_socket), "socket path too long");
    }
    if (!g_xdg[0]) {
        n = snprintf(g_xdg, sizeof(g_xdg), "%s/xdg", g_tmpdir);
        CHECK(n > 0 && (size_t)n < sizeof(g_xdg),
              "XDG runtime dir path too long");
    }
    n = snprintf(g_config_dir, sizeof(g_config_dir), "%s/config", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(g_config_dir), "config path too long");
    n = snprintf(g_log_path, sizeof(g_log_path), "%s/labwc.log", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(g_log_path), "labwc log path too long");

    const size_t sun_max = sizeof(((struct sockaddr_un *)0)->sun_path);
    CHECK(strlen(g_socket) < sun_max,
          "socket path is too long for sockaddr_un (%zu >= %zu): %s",
          strlen(g_socket), sun_max, g_socket);

    /* Never let daemon_create() unlink a caller's regular file. */
    struct stat sock_st;
    if (lstat(g_socket, &sock_st) == 0 && !S_ISSOCK(sock_st.st_mode))
        fail_now(__FILE__, __LINE__,
                 "refusing to replace existing non-socket path '%s'", g_socket);

    struct stat st;
    bool xdg_existed = stat(g_xdg, &st) == 0;
    CHECK(mkdir_p_tracked(g_xdg) == 0,
          "cannot create XDG_RUNTIME_DIR '%s': %s", g_xdg, strerror(errno));
    CHECK(stat(g_xdg, &st) == 0 && S_ISDIR(st.st_mode),
          "XDG_RUNTIME_DIR '%s' is not a directory", g_xdg);
    g_own_xdg = !xdg_existed;
    if (g_own_xdg)
        (void)chmod(g_xdg, 0700);
    ensure_socket_parent(g_socket);
    CHECK(mkdir_p_tracked(g_config_dir) == 0,
          "cannot create config dir '%s': %s", g_config_dir, strerror(errno));

    /* libwayland requires an absolute XDG_RUNTIME_DIR; normalise a relative
     * caller-supplied path now that the directory exists. */
    char resolved_xdg[PATH_MAX];
    CHECK(realpath(g_xdg, resolved_xdg) != NULL,
          "cannot resolve XDG_RUNTIME_DIR '%s': %s", g_xdg, strerror(errno));
    n = snprintf(g_xdg, sizeof(g_xdg), "%s", resolved_xdg);
    CHECK(n > 0 && (size_t)n < sizeof(g_xdg), "XDG runtime dir path too long");
    CHECK(strlen(g_xdg) + strlen("/wayland-0") < sun_max,
          "XDG_RUNTIME_DIR '%s' is too long for a Wayland socket path", g_xdg);

    resolve_xkb_root(g_labwc_binary);

    note("labwc_binary: %s", g_labwc_binary);
    note("socket: %s", g_socket);
    note("XDG_RUNTIME_DIR: %s", g_xdg);
    note("HOME: %s", g_tmpdir);
    note("XDG_CONFIG_HOME / LABWC_CONFIG_DIR: %s", g_config_dir);
    note("XKB_CONFIG_ROOT: %s", g_xkb_root);
    note("temp dir: %s", g_tmpdir);

    /* Start the Anland display daemon. */
    CHECK(daemon_create(&g_daemon, g_socket) == 0,
          "daemon_create(%s) failed: %s", g_socket, strerror(errno));
    CHECK(pthread_create(&g_daemon_thread, NULL, daemon_thread_main, g_daemon) ==
              0,
          "pthread_create(daemon) failed: %s", strerror(errno));
    g_daemon_thread_started = true;
    note("daemon thread started");

    /* Consumer handshake: connect, declare the HAL mode, deposit one dmabuf. */
    CHECK(connect_to_deamon(&g_consumer, g_socket) == 0,
          "connect_to_deamon(%s) failed: %s", g_socket, strerror(errno));
    note("consumer connected");
    CHECK(set_screen_info(g_consumer, SMOKE_WIDTH, SMOKE_HEIGHT,
                          SMOKE_HAL_FORMAT, SMOKE_REFRESH) == 0,
          "set_screen_info(640x480 HAL_RGBA8888@60000) failed: %s",
          strerror(errno));

    g_memfd = memfd_create("anland-labwc-smoke-buffer", MFD_CLOEXEC);
    CHECK(g_memfd >= 0, "memfd_create failed: %s", strerror(errno));
    g_map_size = SMOKE_BUFFER_BYTES;
    CHECK(ftruncate(g_memfd, (off_t)g_map_size) == 0,
          "ftruncate(%zu) failed: %s", g_map_size, strerror(errno));
    void *mapped = mmap(NULL, g_map_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                        g_memfd, 0);
    CHECK(mapped != MAP_FAILED, "mmap(%zu) failed: %s", g_map_size,
          strerror(errno));
    g_map = mapped;
    memset(g_map, 0, g_map_size);

    struct buf_info info;
    memset(&info, 0, sizeof(info));
    info.stride = SMOKE_STRIDE;
    info.width = SMOKE_WIDTH;
    info.height = SMOKE_HEIGHT;
    info.format = SMOKE_HAL_FORMAT;
    info.modifier = 0;
    info.offset = 0;
    int bufs[1] = {g_memfd};
    CHECK(push_dmabufs(g_consumer, bufs, &info, 1) == 0,
          "push_dmabufs failed: %s", strerror(errno));
    note("consumer offered 1 dmabuf: %ux%u HAL_RGBA8888 stride=%u (%zu bytes)",
         SMOKE_WIDTH, SMOKE_HEIGHT, SMOKE_STRIDE, g_map_size);

    g_frame = calloc(1, g_map_size);
    CHECK(g_frame, "out of memory allocating frame buffer");

    /* Snapshot a caller-owned XDG_RUNTIME_DIR so Wayland sockets/locks created
     * by labwc can be removed on teardown without touching pre-existing files. */
    if (!g_own_xdg)
        snapshot_xdg_entries();

    /* Spawn labwc as the Anland producer. */
    spawn_labwc();

    /* The daemon only sends CTRL_MSG_FDS_READY to the consumer once the
     * producer has requested fds, and the producer cannot finish its session
     * setup until the consumer's buffer pool arrives.  Keep calling
     * select_dmabuf() until the consumer channel becomes ACTIVE; the call that
     * activates it also arms the first render target. */
    int64_t deadline = now_ms() + SMOKE_HANDSHAKE_TIMEOUT_MS;
    bool active = false;
    for (;;) {
        int rc = select_dmabuf(g_consumer, 0);
        CHECK(rc == 0,
              "select_dmabuf failed while waiting for the labwc producer: %s",
              rc < 0 ? strerror(errno) : "channel not ready");
        check_log_or_fail();
        int wstatus = 0;
        if (child_reap_nonblocking(&wstatus)) {
            check_log_or_fail();
            char sbuf[64];
            format_status(wstatus, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "labwc exited before completing the Anland handshake "
                     "(%s)",
                     sbuf);
        }
        if (get_data_fd(g_consumer) >= 0) {
            active = true;
            break;
        }
        if (now_ms() >= deadline) {
            fail_now(__FILE__, __LINE__,
                     "timed out after %d ms waiting for labwc to pick up the "
                     "Anland consumer fds (consumer channel never became "
                     "active)",
                     SMOKE_HANDSHAKE_TIMEOUT_MS);
        }
        usleep(10000);
    }
    CHECK(active,
          "internal error: handshake loop exited without an active channel");
    note("Anland handshake complete (consumer channel active)");

    /* Give labwc's reconnect timer a bounded window to import the buffers and
     * announce the output before starting the consumer library's fixed 5 s
     * render-fence wait.  The marker is informative, not required. */
    if (wait_for_consumer_connected(SMOKE_FIRST_FRAME_TIMEOUT_MS)) {
        note("labwc reported the Anland consumer connection");
    } else {
        fprintf(stderr,
                "anland_labwc_smoke: warning: did not observe 'consumer "
                "connected' in the labwc log within %d ms; waiting for the "
                "first frame anyway\n",
                SMOKE_FIRST_FRAME_TIMEOUT_MS);
    }

    /* ---- first frame ------------------------------------------------ */
    int fence = -1;
    int waited = wait_render_done(g_consumer, -1, &fence);
    if (waited != 1) {
        /* Prefer a concrete log signature (keymap/shm/crash) over a timeout. */
        check_log_or_fail();
        int wstatus = 0;
        if (child_reap_nonblocking(&wstatus)) {
            check_log_or_fail();
            char sbuf[64];
            format_status(wstatus, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "labwc exited before presenting its first frame (%s)",
                     sbuf);
        }
        fail_now(__FILE__, __LINE__,
                 "waiting for the first frame failed: wait_render_done "
                 "returned %d (expected 1, errno=%d: %s); the consumer "
                 "library's fixed 5 s render-fence deadline expired",
                 waited, errno, strerror(errno));
    }
    finish_fence(fence);
    memcpy(g_frame, g_map, g_map_size);

    check_log_or_fail();
    {
        int wstatus = 0;
        if (child_reap_nonblocking(&wstatus)) {
            check_log_or_fail();
            char sbuf[64];
            format_status(wstatus, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "labwc exited right after presenting its first frame "
                     "(%s)",
                     sbuf);
        }
    }

    const size_t total_pixels = (size_t)SMOKE_WIDTH * (size_t)SMOKE_HEIGHT;
    g_frame_nonzero = count_nonzero(g_frame, total_pixels);
    note("first frame: %zu/%zu non-zero pixels, first pixel=0x%08x, "
         "hash=%016llx",
         g_frame_nonzero, total_pixels, g_frame[0],
         (unsigned long long)fnv1a(g_frame, g_map_size));
    if (g_frame_nonzero == 0) {
        fail_now(__FILE__, __LINE__,
                 "first frame is entirely zero; labwc signalled the frame "
                 "but did not paint into the consumer dmabuf");
    }

    /* ---- stability window: labwc must not crash after the first frame ---- */
    int64_t stable_until = now_ms() + SMOKE_STABILITY_MS;
    while (now_ms() < stable_until) {
        check_log_or_fail();
        int wstatus = 0;
        if (child_reap_nonblocking(&wstatus)) {
            check_log_or_fail();
            char sbuf[64];
            format_status(wstatus, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "labwc exited within %d ms after presenting its first "
                     "frame (%s)",
                     SMOKE_STABILITY_MS, sbuf);
        }
        usleep(50000);
    }
    check_log_or_fail();
    {
        int wstatus = 0;
        if (child_reap_nonblocking(&wstatus)) {
            check_log_or_fail();
            char sbuf[64];
            format_status(wstatus, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "labwc exited at the end of the %d ms stability window "
                     "(%s)",
                     SMOKE_STABILITY_MS, sbuf);
        }
    }
    note("labwc still alive %d ms after the first frame", SMOKE_STABILITY_MS);

    /* ---- teardown ---------------------------------------------------- */
    int wstatus = 0;
    if (child_reap_nonblocking(&wstatus)) {
        check_log_or_fail();
        char sbuf[64];
        format_status(wstatus, sbuf, sizeof(sbuf));
        fail_now(__FILE__, __LINE__,
                 "labwc exited unexpectedly before teardown (%s)", sbuf);
    }

    bool killed_by_us = false;
    wstatus = stop_labwc_process(&killed_by_us);
    char status_buf[64];
    format_status(wstatus, status_buf, sizeof(status_buf));
    if (killed_by_us) {
        fprintf(stderr,
                "anland_labwc_smoke: warning: labwc needed SIGKILL after %d ms "
                "(%s)\n",
                SMOKE_TERM_TIMEOUT_MS, status_buf);
    } else {
        note("stopped labwc (%s)", status_buf);
    }

    /* Late log failures (for example a crash during shutdown) still fail. */
    check_log_or_fail();

    if (!killed_by_us) {
        if (status_is_crash(wstatus)) {
            fail_now(__FILE__, __LINE__,
                     "labwc terminated with a crash signal during teardown "
                     "(%s)",
                     status_buf);
        }
        if (WIFSIGNALED(wstatus) && WTERMSIG(wstatus) != SIGTERM) {
            fail_now(__FILE__, __LINE__,
                     "labwc terminated with unexpected signal %d (%s)",
                     WTERMSIG(wstatus), signal_label(WTERMSIG(wstatus)));
        }
        if (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) != 0) {
            fail_now(__FILE__, __LINE__,
                     "labwc exited with non-zero status %d after SIGTERM",
                     WEXITSTATUS(wstatus));
        }
    }

    cleanup_all();
    note("PASS: labwc connected, created its keymap, rendered a %zu/%zu "
         "non-zero first frame and stayed alive %d ms without a crash "
         "(shm isolation: %s%s)",
         g_frame_nonzero, total_pixels, SMOKE_STABILITY_MS,
         g_shm_isolated ? "enforced" : "NOT enforced",
         g_log_saw_consumer_connected ? "" : ", consumer marker not observed");
    return EXIT_SUCCESS;
}
