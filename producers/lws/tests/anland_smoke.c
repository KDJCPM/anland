/*
 * End-to-end smoke test for the Lws Anland display backend.
 *
 * This program plays the role of the Android-side Anland display consumer: it
 * starts an Anland display daemon, connects to it with libdisplay_consumer,
 * hands it one CPU-mappable dmabuf, and then spawns the Lws binary under test
 * as the Anland producer.  It drives Lws over the Anland data channel (render
 * target selection + input events) and inspects the pixels Lws wrote into the
 * consumer buffer.
 *
 * Sequence:
 *   1. Create the daemon socket / XDG_RUNTIME_DIR, start the daemon thread,
 *      connect the consumer, set 640x480 XRGB8888 @ 60000, register a single
 *      zero-filled 640x480x4 memfd dmabuf.
 *   2. Spawn: <lws_binary> --backend=anland --socket lws-smoke
 *             --runtime-dir <xdg>
 *      with ANLAND_SOCKET=<socket>, LWS_ANLAND_WAIT_MS=10000 and
 *      XDG_RUNTIME_DIR=<xdg>; stdout/stderr go to a log file.
 *   3. Select buffer 0 and wait for Lws's first frame.  The initial Lws canvas
 *      must not be all zero.
 *   4. Inject INPUT_TYPE_POINTER_MOTION at (100,100) and render the next
 *      frame; it must differ from frame 1 (the software cursor appears).
 *   5. Inject Ctrl+End (KEY_LEFTCTRL down, KEY_END down/up, KEY_LEFTCTRL up)
 *      and render the next frame; it must differ from frame 2 (the recent
 *      tasks overview opens).
 *   6. SIGTERM Lws (SIGKILL after a timeout), stop the daemon, disconnect the
 *      consumer, remove the temporary directories and report PASS.
 *
 * The test has no dependencies beyond libc, pthreads and the Anland consumer /
 * daemon libraries.  Exit status is 0 on success and non-zero on failure; on
 * failure the tail of the Lws log is printed on stderr.
 *
 * Usage:
 *   anland_smoke <lws_binary> [socket_path] [xdg_runtime_dir]
 *
 * With no optional arguments the test creates its own directory under /tmp and
 * places both the daemon socket and XDG_RUNTIME_DIR inside it.  If socket_path
 * is an existing directory it is treated as the base directory:
 *   <socket_path>/display.sock and <socket_path>/xdg.
 * Missing parent directories for explicitly supplied paths are created and
 * removed again when they did not exist before the test.
 *
 * Environment note: this test assumes the Lws Anland backend behaves like the
 * other Lws producers: each select_dmabuf()/buffer-ready event produces one
 * frame whose render fence is sent on the Anland fence channel, and input
 * events are evdev-style keycodes plus buffer-pixel pointer coordinates.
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
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Consumer side geometry and format.  Keep format in sync with the Lws
 * backend's supported XRGB8888 path; DRM_FORMAT_XRGB8888 == fourcc('X','R','2','4'). */
#define SMOKE_WIDTH 640u
#define SMOKE_HEIGHT 480u
#define SMOKE_STRIDE (SMOKE_WIDTH * 4u)
#define SMOKE_FORMAT 0x34325258u /* DRM_FORMAT_XRGB8888 */
#define SMOKE_REFRESH 60000u
#define SMOKE_BUFFER_BYTES ((size_t)SMOKE_STRIDE * (size_t)SMOKE_HEIGHT)

/* Linux evdev keycodes, matching Lws's internal seat key handling. */
#define SMOKE_KEY_LEFTCTRL 29u
#define SMOKE_KEY_END 107u

/* Timing / retry budgets.  The frame retries exist only to absorb the benign
 * race between our select_dmabuf() and Lws reading the just-written input
 * event; they do not mask a missing frame or a disconnected producer. */
#define SMOKE_HANDSHAKE_TIMEOUT_MS 20000
#define SMOKE_FRAME_ATTEMPTS 4
#define SMOKE_SETTLE_MS 150
#define SMOKE_FENCE_TIMEOUT_MS 2000
#define SMOKE_TERM_TIMEOUT_MS 3000
#define SMOKE_LOG_TAIL_BYTES 8192
#define SMOKE_MAX_CREATED_DIRS 32

/* ------------------------------------------------------------------ state */

static char *g_lws_binary;
static char g_tmpdir[PATH_MAX];
static char g_socket[PATH_MAX];
static char g_xdg[PATH_MAX];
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

static uint32_t *g_frame1;
static uint32_t *g_frame2;
static uint32_t *g_frame3;

static char **g_envp;
static int g_envc;

extern char **environ;

/* ------------------------------------------------------- diagnostics/exit */

static void note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("anland_smoke: ", stdout);
    vfprintf(stdout, fmt, ap);
    fputc('\n', stdout);
    fflush(stdout);
    va_end(ap);
}

static void usage(FILE *to)
{
    fprintf(to,
            "Usage: anland_smoke <lws_binary> [socket_path] [xdg_runtime_dir]\n"
            "\n"
            "End-to-end smoke test for the Lws Anland backend.\n"
            "Runs an Anland display daemon + consumer in-process, spawns the Lws\n"
            "binary as the Anland producer, and checks initial rendering, the\n"
            "software cursor after pointer motion, and the recent-tasks overview\n"
            "after Ctrl+End.\n"
            "\n"
            "  lws_binary       Lws executable (or Anland launcher script) under test\n"
            "  socket_path      Anland daemon socket path (default: <tmp>/display.sock)\n"
            "                   If an existing directory is given, <dir>/display.sock\n"
            "                   is used.\n"
            "  xdg_runtime_dir  XDG_RUNTIME_DIR for Lws (default: <tmp>/xdg)\n"
            "\n"
            "Exits 0 on PASS and non-zero on failure (printing the Lws log tail).\n");
}

/* Print the last chunk of the Lws log to stderr; safe to call when the log was
 * never created or is empty. */
static void dump_log_tail(void)
{
    if (!g_log_path[0])
        return;

    int fd = open(g_log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "anland_smoke: (Lws log %s unavailable: %s)\n",
                g_log_path, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        fprintf(stderr, "anland_smoke: (cannot stat Lws log %s)\n", g_log_path);
        return;
    }
    off_t size = st.st_size;
    off_t start = size > SMOKE_LOG_TAIL_BYTES ? size - SMOKE_LOG_TAIL_BYTES
                                               : 0;
    if (lseek(fd, start, SEEK_SET) < 0) {
        close(fd);
        fprintf(stderr, "anland_smoke: (cannot seek Lws log %s)\n", g_log_path);
        return;
    }

    fprintf(stderr,
            "----- Lws log tail (%lld bytes shown of %lld, %s) -----\n",
            (long long)(size - start), (long long)size, g_log_path);
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            (void)fwrite(buf, 1, (size_t)n, stderr);
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            fprintf(stderr, "\nanland_smoke: (read Lws log: %s)\n",
                    strerror(errno));
            break;
        }
    }
    close(fd);
    if (size > 0 && buf[0] != '\n')
        fputc('\n', stderr);
    fprintf(stderr, "----- end Lws log tail -----\n");
    fflush(stderr);
}

static void fail_now(const char *file, int line, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "anland_smoke: FAIL %s:%d: ", file, line);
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

static void format_status(int status, char *buf, size_t size)
{
    if (WIFEXITED(status))
        snprintf(buf, size, "exit code %d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        snprintf(buf, size, "signal %d", WTERMSIG(status));
    else
        snprintf(buf, size, "status 0x%x", (unsigned)status);
}

/* --------------------------------------------------------- path utilities */

static bool path_is_dir(const char *path)
{
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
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
    if (stat(buf, &st) != 0) {
        return -1;
    }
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
    if (strlen(sock_path) >= sizeof(parent))
        fail_now(__FILE__, __LINE__, "socket path is too long: %s", sock_path);
    strcpy(parent, sock_path);
    char *slash = strrchr(parent, '/');
    if (!slash)
        return; /* relative path in the current directory */
    if (slash == parent) {
        slash[1] = '\0'; /* parent is "/" */
    } else {
        *slash = '\0';
    }
    if (!strcmp(parent, "/") || !strcmp(parent, "."))
        return;
    if (mkdir_p_tracked(parent) != 0)
        fail_now(__FILE__, __LINE__, "cannot create socket directory '%s': %s",
                 parent, strerror(errno));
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

/* Ask Lws to exit and reap it, escalating to SIGKILL after a timeout. */
static int stop_lws_process(void)
{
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

    fprintf(stderr,
            "anland_smoke: warning: Lws pid %d ignored SIGTERM for %d ms; "
            "sending SIGKILL\n",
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

    (void)stop_lws_process();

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

    if (g_xdg[0]) {
        char p[PATH_MAX];
        int n = snprintf(p, sizeof(p), "%s/lws-smoke", g_xdg);
        if (n > 0 && (size_t)n < sizeof(p))
            (void)unlink(p);
        n = snprintf(p, sizeof(p), "%s/lws-smoke.lock", g_xdg);
        if (n > 0 && (size_t)n < sizeof(p))
            (void)unlink(p);
        if (g_own_xdg)
            remove_tree(g_xdg);
    }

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
    free(g_frame1);
    g_frame1 = NULL;
    free(g_frame2);
    g_frame2 = NULL;
    free(g_frame3);
    g_frame3 = NULL;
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

/* Build the exact environment for Lws before fork() so the child only needs
 * async-signal-safe calls between fork() and execve(). */
static void build_child_env(void)
{
    static const char *const drop[] = {
        "ANLAND_SOCKET",
        "LWS_ANLAND_WAIT_MS",
        "XDG_RUNTIME_DIR",
        "LWS_BACKEND",
    };
    size_t inherited = 0;
    if (environ) {
        while (environ[inherited])
            inherited++;
    }
    size_t capacity = inherited + 8;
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
    env_append("LWS_ANLAND_WAIT_MS=%d", 10000);
    env_append("XDG_RUNTIME_DIR=%s", g_xdg);
}

static void spawn_lws(void)
{
    /* argv is prepared before fork; literals are writable arrays in C. */
    char *child_argv[] = {
        g_lws_binary,
        "--backend=anland",
        "--socket",
        "lws-smoke",
        "--runtime-dir",
        g_xdg,
        NULL,
    };

    build_child_env();

    int log_fd = open(g_log_path,
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    CHECK(log_fd >= 0, "cannot open Lws log '%s': %s", g_log_path,
          strerror(errno));

    /* CLOEXEC pipe: the child reports an execve() errno, or closes it on
     * successful exec. */
    int errpipe[2];
    CHECK(pipe2(errpipe, O_CLOEXEC) == 0, "pipe2 failed: %s", strerror(errno));

    pid_t pid = fork();
    CHECK(pid >= 0, "fork failed: %s", strerror(errno));

    if (pid == 0) {
        /* Child: only async-signal-safe operations before execve(). */
        close(errpipe[0]);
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
        /* Avoid leaving an orphaned compositor if the test crashes. */
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        execve(g_lws_binary, child_argv, g_envp);
        int err = errno;
        ssize_t reported = write(errpipe[1], &err, sizeof(err));
        (void)reported;
        _exit(127);
    }

    g_child = pid;
    close(log_fd);
    close(errpipe[1]);

    int exec_errno = 0;
    ssize_t n;
    do {
        n = read(errpipe[0], &exec_errno, sizeof(exec_errno));
    } while (n < 0 && errno == EINTR);
    close(errpipe[0]);

    if (n == (ssize_t)sizeof(exec_errno)) {
        /* exec failed; the child will exit(127).  Reap it before reporting. */
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        g_child = -1;
        fail_now(__FILE__, __LINE__, "execve('%s') failed: %s", g_lws_binary,
                 strerror(exec_errno));
    }

    note("spawned Lws pid=%d (log: %s)", (int)pid, g_log_path);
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

/* Count differing pixels and report their bounding box.  width*height pixels
 * are compared; the caller guarantees tightly packed rows. */
static size_t count_diff(const uint32_t *a, const uint32_t *b, int width,
                         int height, int *out_x0, int *out_y0, int *out_x1,
                         int *out_y1)
{
    size_t diff = 0;
    int min_x = width, min_y = height, max_x = -1, max_y = -1;
    for (int y = 0; y < height; y++) {
        const uint32_t *rowa = a + (size_t)y * (size_t)width;
        const uint32_t *rowb = b + (size_t)y * (size_t)width;
        for (int x = 0; x < width; x++) {
            if (rowa[x] == rowb[x])
                continue;
            diff++;
            if (x < min_x)
                min_x = x;
            if (x > max_x)
                max_x = x;
            if (y < min_y)
                min_y = y;
            if (y > max_y)
                max_y = y;
        }
    }
    if (out_x0)
        *out_x0 = min_x;
    if (out_y0)
        *out_y0 = min_y;
    if (out_x1)
        *out_x1 = max_x;
    if (out_y1)
        *out_y1 = max_y;
    return diff;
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
                "anland_smoke: warning: render fence %d was not signalled "
                "within %d ms; reading the buffer anyway\n",
                fence, SMOKE_FENCE_TIMEOUT_MS);
    } else if (rc < 0) {
        fprintf(stderr,
                "anland_smoke: warning: poll(render fence %d) failed: %s; "
                "reading the buffer anyway\n",
                fence, strerror(errno));
    } else if (pfd.revents & POLLNVAL) {
        fprintf(stderr,
                "anland_smoke: warning: render fence %d became invalid\n",
                fence);
    }
    close(fence);
}

/* Arm buffer 0, wait for the producer's render-done message, then copy the
 * consumer buffer into out. */
static void capture_frame(uint32_t *out, const char *label)
{
    CHECK(get_data_fd(g_consumer) >= 0,
          "consumer channel is not active before frame '%s'", label);

    int rc = select_dmabuf(g_consumer, 0);
    CHECK(rc == 0, "select_dmabuf(frame '%s') failed: %s", label,
          rc < 0 ? strerror(errno) : "channel not ready");
    CHECK(get_data_fd(g_consumer) >= 0,
          "consumer channel was lost while selecting frame '%s'", label);

    int fence = -1;
    int waited = wait_render_done(g_consumer, -1, &fence);
    CHECK(waited == 1,
          "wait_render_done(frame '%s') returned %d (expected 1, errno=%d: %s)",
          label, waited, errno, strerror(errno));
    finish_fence(fence);

    memcpy(out, g_map, g_map_size);
}

/* Wait for a frame that differs from baseline.  Input is delivered on the
 * Anland data channel while the render target is selected separately, so Lws
 * may legitimately render the target once before it has consumed the input;
 * retry a few target selections (without re-sending input) before failing. */
static bool wait_changed_frame(const uint32_t *baseline, uint32_t *out,
                               const char *what, bool pointer_case)
{
    const size_t total = (size_t)SMOKE_WIDTH * (size_t)SMOKE_HEIGHT;
    size_t last_diff = 0;

    for (int attempt = 1; attempt <= SMOKE_FRAME_ATTEMPTS; attempt++) {
        usleep(SMOKE_SETTLE_MS * 1000);
        capture_frame(out, what);

        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        last_diff = count_diff(baseline, out, (int)SMOKE_WIDTH,
                               (int)SMOKE_HEIGHT, &x0, &y0, &x1, &y1);
        if (last_diff > 0) {
            note("frame after %s: %zu/%zu pixels changed (bbox x=%d..%d "
                 "y=%d..%d), hash=%016llx",
                 what, last_diff, total, x0, x1, y0, y1,
                 (unsigned long long)fnv1a(out, g_map_size));
            if (pointer_case) {
                /* Informational: the cursor hotspot should be near (100,100).
                 * Keep the hard assertion to "the frame changed"; only warn if
                 * the change looks global or far away. */
                if (last_diff > 4096u || x1 < 60 || y1 < 60 || x0 > 240 ||
                    y0 > 240) {
                    fprintf(stderr,
                            "anland_smoke: warning: pointer-induced change is "
                            "not localized around (100,100): changed=%zu bbox "
                            "x=%d..%d y=%d..%d\n",
                            last_diff, x0, x1, y0, y1);
                }
            }
            return true;
        }
        fprintf(stderr,
                "anland_smoke: note: %s produced no pixel change on attempt "
                "%d/%d; Lws may still be consuming the input event\n",
                what, attempt, SMOKE_FRAME_ATTEMPTS);
    }
    return false;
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

    g_lws_binary = argv[1];
    CHECK(g_lws_binary[0] != '\0', "lws_binary path is empty");
    CHECK(access(g_lws_binary, X_OK) == 0,
          "lws_binary '%s' is not executable: %s", g_lws_binary,
          strerror(errno));

    char tmpl[] = "/tmp/anland-lws-smoke-XXXXXX";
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
        CHECK(n > 0 && (size_t)n < sizeof(g_xdg), "XDG runtime dir path too long");
    } else if (base_dir) {
        n = snprintf(g_xdg, sizeof(g_xdg), "%s/xdg", argv[2]);
        CHECK(n > 0 && (size_t)n < sizeof(g_xdg), "XDG runtime dir path too long");
    }
    if (!g_socket[0]) {
        n = snprintf(g_socket, sizeof(g_socket), "%s/display.sock", g_tmpdir);
        CHECK(n > 0 && (size_t)n < sizeof(g_socket), "socket path too long");
    }
    if (!g_xdg[0]) {
        n = snprintf(g_xdg, sizeof(g_xdg), "%s/xdg", g_tmpdir);
        CHECK(n > 0 && (size_t)n < sizeof(g_xdg), "XDG runtime dir path too long");
    }

    const size_t sun_max = sizeof(((struct sockaddr_un *)0)->sun_path);
    CHECK(strlen(g_socket) < sun_max,
          "socket path is too long for sockaddr_un (%zu >= %zu): %s",
          strlen(g_socket), sun_max, g_socket);
    n = snprintf(g_log_path, sizeof(g_log_path), "%s/lws.log", g_tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof(g_log_path), "Lws log path too long");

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

    note("lws_binary: %s", g_lws_binary);
    note("socket: %s", g_socket);
    note("XDG_RUNTIME_DIR: %s", g_xdg);
    note("temp dir: %s", g_tmpdir);

    /* Start the Anland display daemon. */
    CHECK(daemon_create(&g_daemon, g_socket) == 0,
          "daemon_create(%s) failed: %s", g_socket, strerror(errno));
    CHECK(pthread_create(&g_daemon_thread, NULL, daemon_thread_main, g_daemon) == 0,
          "pthread_create(daemon) failed: %s", strerror(errno));
    g_daemon_thread_started = true;
    note("daemon thread started");

    /* Consumer handshake: connect, declare the mode, deposit one dmabuf. */
    CHECK(connect_to_deamon(&g_consumer, g_socket) == 0,
          "connect_to_deamon(%s) failed: %s", g_socket, strerror(errno));
    note("consumer connected");

    CHECK(set_screen_info(g_consumer, SMOKE_WIDTH, SMOKE_HEIGHT, SMOKE_FORMAT,
                          SMOKE_REFRESH) == 0,
          "set_screen_info(640x480 XRGB8888@60000) failed: %s",
          strerror(errno));

    g_memfd = memfd_create("anland-smoke-buffer", MFD_CLOEXEC);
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
    info.format = SMOKE_FORMAT;
    info.modifier = 0;
    info.offset = 0;
    int bufs[1] = {g_memfd};
    CHECK(push_dmabufs(g_consumer, bufs, &info, 1) == 0,
          "push_dmabufs failed: %s", strerror(errno));
    note("consumer offered 1 dmabuf: %ux%u XRGB8888 stride=%u (%zu bytes)",
         SMOKE_WIDTH, SMOKE_HEIGHT, SMOKE_STRIDE, g_map_size);

    g_frame1 = calloc(1, g_map_size);
    g_frame2 = calloc(1, g_map_size);
    g_frame3 = calloc(1, g_map_size);
    CHECK(g_frame1 && g_frame2 && g_frame3, "out of memory allocating frames");

    /* Spawn Lws as the Anland producer. */
    spawn_lws();

    /* The daemon only sends CTRL_MSG_FDS_READY to the consumer once the
     * producer has issued PICKUP_FDS, and the producer cannot finish its own
     * startup until the consumer's buffer pool arrives.  Keep calling
     * select_dmabuf() until the consumer channel becomes ACTIVE; the call that
     * activates it also arms the first frame. */
    int64_t deadline = now_ms() + SMOKE_HANDSHAKE_TIMEOUT_MS;
    bool active = false;
    for (;;) {
        int rc = select_dmabuf(g_consumer, 0);
        CHECK(rc == 0,
              "select_dmabuf failed while waiting for the Lws producer: %s",
              rc < 0 ? strerror(errno) : "channel not ready");
        if (get_data_fd(g_consumer) >= 0) {
            active = true;
            break;
        }
        int status = 0;
        if (child_reap_nonblocking(&status)) {
            char sbuf[64];
            format_status(status, sbuf, sizeof(sbuf));
            fail_now(__FILE__, __LINE__,
                     "Lws exited before completing the Anland handshake (%s)",
                     sbuf);
        }
        if (now_ms() >= deadline) {
            fail_now(__FILE__, __LINE__,
                     "timed out after %d ms waiting for Lws to connect to the "
                     "Anland daemon (consumer channel never became active)",
                     SMOKE_HANDSHAKE_TIMEOUT_MS);
        }
        usleep(10000);
    }
    CHECK(active, "internal error: handshake loop exited without an active channel");
    note("Anland handshake complete (consumer channel active)");

    /* ---- frame 1: initial Lws canvas ---------------------------------- */
    int fence = -1;
    int waited = wait_render_done(g_consumer, -1, &fence);
    CHECK(waited == 1,
          "wait_render_done(frame 1) returned %d (expected 1, errno=%d: %s)",
          waited, errno, strerror(errno));
    finish_fence(fence);
    memcpy(g_frame1, g_map, g_map_size);

    const size_t total_pixels = (size_t)SMOKE_WIDTH * (size_t)SMOKE_HEIGHT;
    size_t nonzero = count_nonzero(g_frame1, total_pixels);
    note("frame 1 (initial): %zu/%zu non-zero pixels, hash=%016llx", nonzero,
         total_pixels, (unsigned long long)fnv1a(g_frame1, g_map_size));
    CHECK(nonzero > 0,
          "initial frame is entirely zero; Lws did not render into the "
          "consumer dmabuf");

    /* ---- frame 2: pointer motion -> software cursor -------------------- */
    struct InputEvent event;
    memset(&event, 0, sizeof(event));
    event.type = INPUT_TYPE_POINTER_MOTION;
    event.pointer_motion.x = 100.0f;
    event.pointer_motion.y = 100.0f;
    event.pointer_motion.dx = 0.0f;
    event.pointer_motion.dy = 0.0f;
    CHECK(push_input_event(g_consumer, &event) == 0,
          "push_input_event(POINTER_MOTION 100,100) failed: %s",
          strerror(errno));
    note("injected INPUT_TYPE_POINTER_MOTION x=100 y=100 dx=0 dy=0");

    if (!wait_changed_frame(g_frame1, g_frame2,
                            "pointer motion (expected software cursor at "
                            "100,100)",
                            true)) {
        fail_now(__FILE__, __LINE__,
                 "pointer motion did not change the rendered frame after %d "
                 "attempts; expected the software cursor to appear at (100,100)",
                 SMOKE_FRAME_ATTEMPTS);
    }
    note("frame 2 differs from frame 1: pointer input reached the compositor");

    /* ---- frame 3: Ctrl+End -> recent-tasks overview -------------------- */
    static const struct {
        uint32_t code;
        int32_t action;
        const char *name;
    } keys[] = {
        {SMOKE_KEY_LEFTCTRL, INPUT_ACTION_DOWN, "KEY_LEFTCTRL down"},
        {SMOKE_KEY_END, INPUT_ACTION_DOWN, "KEY_END down"},
        {SMOKE_KEY_END, INPUT_ACTION_UP, "KEY_END up"},
        {SMOKE_KEY_LEFTCTRL, INPUT_ACTION_UP, "KEY_LEFTCTRL up"},
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        memset(&event, 0, sizeof(event));
        event.type = INPUT_TYPE_KEY;
        event.key.action = keys[i].action;
        event.key.keycode = (int32_t)keys[i].code;
        CHECK(push_input_event(g_consumer, &event) == 0,
              "push_input_event(%s) failed: %s", keys[i].name, strerror(errno));
        note("injected INPUT_TYPE_KEY %s (code %u action %d)", keys[i].name,
             keys[i].code, keys[i].action);
    }

    if (!wait_changed_frame(g_frame2, g_frame3,
                            "Ctrl+End (expected recent-tasks overview)",
                            false)) {
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        size_t vs_first = count_diff(g_frame1, g_frame3, (int)SMOKE_WIDTH,
                                     (int)SMOKE_HEIGHT, &x0, &y0, &x1, &y1);
        fail_now(__FILE__, __LINE__,
                 "Ctrl+End did not change the rendered frame relative to the "
                 "pointer frame after %d attempts (third-vs-first diff=%zu "
                 "pixels); expected the recent-tasks overview to open",
                 SMOKE_FRAME_ATTEMPTS, vs_first);
    }
    note("frame 3 differs from frame 2: Ctrl+End input reached the compositor");

    /* If Lws already exited while all frames were delivered, that is a bug
     * worth failing on; otherwise ask it to terminate cleanly. */
    int status = 0;
    if (child_reap_nonblocking(&status)) {
        char sbuf[64];
        format_status(status, sbuf, sizeof(sbuf));
        fail_now(__FILE__, __LINE__,
                 "Lws exited unexpectedly before teardown (%s)", sbuf);
    }
    status = stop_lws_process();
    char status_buf[64];
    format_status(status, status_buf, sizeof(status_buf));
    note("stopped Lws (%s)", status_buf);

    cleanup_all();
    note("PASS: initial frame, pointer cursor and Ctrl+End overview verified");
    return EXIT_SUCCESS;
}
