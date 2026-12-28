/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "forecast-io.h"
#include "text.h"

#include <atom/loop.h>
#include <atom/ui.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

enum { ARGS = 48 };

tam_jtree *forecast_parse(const char *bytes, size_t n) {
    if (bytes == NULL || n == 0 || memchr(bytes, 0, n) != NULL) {
        return NULL;
    }
    tam_jtree *result = tam_jtree_parse_n(bytes, n, 32);
    if (!tam_jtree_is_type(result, TAM_JTREE_OBJECT)) {
        CLEAR(&result, tam_jtree_put);
    }
    return result;
}

tam_jtree *forecast_cache_read(int dir, const char *name, size_t cap,
    bool private) {
    int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    tam_jtree *result = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
        (st.st_mode & (private ? 077 : 022)) == 0 && st.st_size <= (off_t)cap) {
        size_t n;
        OWNED char *bytes = tam_fd_read_all(fd, cap, &n);
        if (bytes != NULL) {
            result = forecast_parse(bytes, n);
        }
    }
    close(fd);
    return result;
}

int forecast_cache_open(const char *path) {
    if (path == NULL) {
        return -1;
    }
    int fd = open(path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) < 0 || st.st_uid != getuid() ||
        (st.st_mode & 077) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Older widgets left caches that others could read, which are never read or
 * written through. The folder is ours, so close it; a loose file is replaced
 * by the private one written below. */
static void make_private(const char *path) {
    int fd = open(path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd < 0) {
        return;
    }
    if (fstat(fd, &st) == 0 && st.st_uid == getuid() && (st.st_mode & 077) != 0) {
        (void)fchmod(fd, 0700);
    }
    close(fd);
}

void forecast_cache_write(const char *path, const char *name, size_t cap,
    tam_jtree *cache) {
    if (path == NULL || !tam_fs_mkdir_p(path, 0700)) {
        return;
    }
    make_private(path);
    int dir = forecast_cache_open(path);
    if (dir < 0) {
        return;
    }
    struct stat st;
    const int status = fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW);
    const bool usable = status == 0 ?
        S_ISREG(st.st_mode) && st.st_uid == getuid() : errno == ENOENT;
    const char *bytes = usable ? tam_jtree_format(cache, TAM_JTREE_COMPACT) : NULL;
    const size_t length = bytes != NULL ? strlen(bytes) : 0;
    uint64_t random;
    if (bytes != NULL && length <= cap && tam_random_bytes(&random, sizeof random) == 0) {
        char tmp[40];
        snprintf(tmp, sizeof tmp, ".forecast-%016llx", (unsigned long long)random);
        int fd = openat(dir, tmp,
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            const bool ok = tam_write_all(fd, bytes, length) == 0 && fsync(fd) == 0;
            if (close(fd) == 0 && ok && renameat(dir, tmp, dir, name) == 0) {
                tam_fs_sync_dirat(dir, ".");
            } else {
                unlinkat(dir, tmp, 0);
            }
        }
    }
    close(dir);
}

tam_exec_proc_t *forecast_start(const char *const args[], int ms, size_t cap,
    bool desktop_helper, tam_exec_done_fn done, void *data) {
    static const char *const base[] = {
        "/usr/bin/env", "-i", "PATH=/usr/bin:/bin", "LC_ALL=C"
    };
    static const char *const kept[] = {
        "HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME",
        "XDG_DATA_HOME", "XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS",
        "WAYLAND_DISPLAY", "DISPLAY", "XDG_CURRENT_DESKTOP"
    };
    const char *argv[ARGS];
    char *owned[ARGS];
    size_t n = 0, made = 0;
    for (size_t i = 0; i < TAM_ARRAY_LEN(base); i++) {
        argv[n++] = base[i];
    }
    if (desktop_helper) {
        for (size_t i = 0; i < TAM_ARRAY_LEN(kept); i++) {
            const char *value = getenv(kept[i]);
            if (value != NULL && *value != '\0') {
                argv[n++] = owned[made++] = format("%s=%s", kept[i], value);
            }
        }
        /* The helper finds its own helpers beside itself. */
        const char *bin = getenv("TAMLINUX_BIN");
        const char *slash = strrchr(args[0], '/');
        OWNED char *beside = args[0][0] == '/' && slash != NULL ?
            strndup(args[0], (size_t)(slash - args[0])) : NULL;
        if (bin == NULL || *bin == '\0') {
            bin = beside;
        }
        if (bin != NULL && *bin == '/') {
            argv[n++] = owned[made++] = format("TAMLINUX_BIN=%s", bin);
            argv[n++] = owned[made++] = format("PATH=%s:/usr/bin:/bin", bin);
        }
    }
    size_t given = 0;
    while (args[given] != NULL && n + given < ARGS - 1) {
        argv[n + given] = args[given];
        given++;
    }
    argv[n + given] = NULL;
    bool ok = args[given] == NULL;
    for (size_t i = 0; i < n; i++) {
        ok = ok && argv[i] != NULL;
    }
    const tam_exec_opts_t opts = {.timeout_ms = ms, .max_output = cap};
    tam_exec_proc_t *job = ok ?
        tam_exec_start(atom_main_loop(), argv, &opts, done, data) : NULL;
    while (made > 0) {
        free(owned[--made]);
    }
    return job;
}

tam_exec_proc_t *forecast_fetch(const char *url, unsigned seconds, size_t cap,
    tam_exec_done_fn done, void *data) {
    char max_time[16], max_bytes[24];
    snprintf(max_time, sizeof max_time, "%u", seconds);
    snprintf(max_bytes, sizeof max_bytes, "%zu", cap);
    const char *args[] = {
        "/usr/bin/curl", "-q", "-gfsS", "--proto", "=https",
        "--connect-timeout", "5", "--max-time", max_time, "--max-filesize",
        max_bytes, "--", url, NULL
    };
    return forecast_start(args, (int)seconds * 1000 + 250, cap, false, done, data);
}

/* The command in dir, if it can run. */
static char *command_in(const char *dir, const char *command) {
    char *path = tam_path_join(dir, command);
    if (path != NULL && access(path, X_OK) != 0) {
        CLEAR(&path, free);
    }
    return path;
}

/* In the order tam-dock looks: where the session says, beside this program,
 * then the installed places. */
char *forecast_helper(const char *command) {
    const char *bin = getenv("TAMLINUX_BIN");
    if (bin != NULL && *bin != '\0' && *bin != '/') {
        return NULL;
    }
    char *path = bin != NULL && *bin != '\0' ? command_in(bin, command) : NULL;
    char self[PATH_MAX];
    const ssize_t length = path == NULL ?
        readlink("/proc/self/exe", self, sizeof self - 1) : -1;
    if (length > 0) {
        self[length] = '\0';
        char *slash = strrchr(self, '/');
        *slash = '\0';
        path = command_in(self, command);
    }
    static const char *const places[] = {
        "/usr/bin/tamlinux", "/usr/lib/tamlinux/current/bin", "/usr/bin"
    };
    for (size_t i = 0; path == NULL && i < TAM_ARRAY_LEN(places); i++) {
        path = command_in(places[i], command);
    }
    const char *home = getenv("HOME");
    if (path == NULL && home != NULL && *home == '/') {
        OWNED char *local = tam_path_join(home, ".local/bin");
        path = local != NULL ? command_in(local, command) : NULL;
    }
    return path;
}

void forecast_watch(tam_watch_t *watcher, const char *folder, const char *path,
    tam_watch_fn changed) {
    if (folder == NULL || path == NULL || !tam_fs_mkdir_p(folder, 0700) ||
        tam_watch_add_file(watcher, path, changed, NULL) < 0) {
        fprintf(stderr, "tam-lets: cannot watch %s: %s\n",
            path != NULL ? path : "a location file", strerror(errno));
    }
}

tam_jtree *key(tam_jtree *object, const char *name) {
    tam_jtree *value = NULL;
    tam_jtree_object_get_ex(object, name, &value);
    return value;
}

tam_jtree *at(tam_jtree *array, size_t i) {
    return tam_jtree_is_type(array, TAM_JTREE_ARRAY) ?
        tam_jtree_array_get_idx(array, i) : NULL;
}

size_t count(tam_jtree *array, size_t limit) {
    return tam_jtree_is_type(array, TAM_JTREE_ARRAY) ?
        MIN(tam_jtree_array_length(array), limit) : 0;
}

const char *str(tam_jtree *value) {
    return tam_jtree_is_type(value, TAM_JTREE_STRING) ?
        tam_jtree_get_string(value) : "";
}

double number(tam_jtree *value) {
    if (tam_jtree_is_type(value, TAM_JTREE_DOUBLE) ||
        tam_jtree_is_type(value, TAM_JTREE_INT)) {
        return tam_jtree_get_double(value);
    }
    const char *text = str(value);
    char *end;
    const double result = strtod(text, &end);
    return end != text && *end == '\0' ? result : NAN;
}

bool coordinates(double lat, double lon) {
    return fabs(lat) <= 90 && fabs(lon) <= 180;
}

char *coordinate_text(double lat, double lon) {
    char a[32], b[32];
    snprintf(a, sizeof a, "%.8f", lat == 0 ? 0 : lat);
    snprintf(b, sizeof b, "%.8f", lon == 0 ? 0 : lon);
    char *parts[] = {a, b};
    for (size_t i = 0; i < TAM_ARRAY_LEN(parts); i++) {
        char *end = parts[i] + strlen(parts[i]) - 1;
        while (*end == '0') {
            *end-- = '\0';
        }
        if (*end == '.') {
            *end = '\0';
        }
    }
    return format("%s,%s", a, b);
}

/* One number with nothing but spaces around it. */
static bool read_number(const char *text, const char *stop, double *out) {
    char *end;
    *out = strtod(text, &end);
    if (end == text) {
        return false;
    }
    while (end < stop && *end == ' ') {
        end++;
    }
    return end == stop;
}

bool read_coordinates(const char *text, double *lat, double *lon) {
    const char *comma = strchr(text, ',');
    return comma != NULL && read_number(text, comma, lat) &&
        read_number(comma + 1, comma + strlen(comma), lon) &&
        coordinates(*lat, *lon);
}
