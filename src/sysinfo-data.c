/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What fred.sysinfo reads from the kernel, lspci and its private cache. It
 * came from tam-dock 0.4.72 and keeps that cache. */
#include "sysinfo.h"
#include "forecast-io.h"
#include "text.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <glob.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <math.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

enum { STATIC_CACHE_S = 300, CACHE_BYTES = 65536, FILE_BYTES = 1 << 20 };

/* ---------------- Text, lists and files ---------------- */

/* Owned strings in the order they were added. */
struct list {
    char **at;
    size_t len;
};

/* Takes item; NULL adds nothing. */
static void list_add(struct list *list, char *item) {
    char **at = item == NULL ? NULL :
        realloc(list->at, (list->len + 1) * sizeof *at);
    if (at == NULL) {
        free(item);
        return;
    }
    list->at = at;
    at[list->len++] = item;
}

static void list_free(struct list *list) {
    for (size_t i = 0; i < list->len; i++) {
        free(list->at[i]);
    }
    free(list->at);
    *list = (struct list){0};
}

static bool list_has(const struct list *list, const char *item) {
    for (size_t i = 0; i < list->len; i++) {
        if (strcmp(list->at[i], item) == 0) {
            return true;
        }
    }
    return false;
}

static int by_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The names in a folder, sorted. */
static struct list names_in(const char *path) {
    struct list names = {0};
    DIR *dir = opendir(path);
    struct dirent *entry;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
            list_add(&names, strdup(entry->d_name));
        }
    }
    if (dir != NULL) {
        closedir(dir);
    }
    if (names.len > 1) {
        qsort(names.at, names.len, sizeof *names.at, by_name);
    }
    return names;
}

static bool starts(const char *text, const char *prefix) {
    return strncmp(text, prefix, strlen(prefix)) == 0;
}

static char *strip(char *text) {
    const size_t start = strspn(text, " \t\n\v\f\r");
    size_t length = strlen(text + start);
    memmove(text, text + start, length + 1);
    while (length > 0 && isspace((unsigned char)text[length - 1])) {
        text[--length] = '\0';
    }
    return text;
}

/* Runs of space become one, and none is left at either end. */
static char *join_spaced(const char *s) {
    char *out = malloc(strlen(s) + 1);
    size_t n = 0;
    bool space = false;
    for (; out != NULL && *s != '\0'; s++) {
        if (isspace((unsigned char)*s)) {
            space = n > 0;
            continue;
        }
        if (space) {
            out[n++] = ' ';
            space = false;
        }
        out[n++] = *s;
    }
    if (out != NULL) {
        out[n] = '\0';
    }
    return out;
}

/* The file without surrounding space, or fallback. */
static char *read_trim(const char *path, const char *fallback) {
    char *text = path != NULL ? tam_fs_read(path, FILE_BYTES, NULL) : NULL;
    return text != NULL ? strip(text) : strdup(fallback);
}

static char *read_child(const char *dir, const char *name, const char *fallback) {
    OWNED char *path = format("%s/%s", dir, name);
    return read_trim(path, fallback);
}

static bool is_directory(const char *path) {
    struct stat info;
    return path != NULL && stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static double parse_double(const char *s, double fallback) {
    char *end = NULL;
    const double v = strtod(s, &end);
    return end == s ? fallback : v;
}

static long parse_long(const char *s, long fallback) {
    char *end = NULL;
    const long v = strtol(s, &end, 10);
    return end == s ? fallback : v;
}

/* "a, b" in out, which holds size bytes. */
static void append(char *out, size_t size, const char *separator,
    const char *item) {
    const size_t used = strlen(out);
    snprintf(out + used, size - used, "%s%s", used > 0 ? separator : "", item);
}

/* ---------------- Private cache ---------------- */

static char *cache_path(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime != NULL && *runtime != '\0' && is_directory(runtime)) {
        return format("%s/tamlinux/sysinfo", runtime);
    }
    const char *cache = getenv("XDG_CACHE_HOME");
    if (cache != NULL && *cache != '\0') {
        return format("%s/tamlinux/sysinfo", cache);
    }
    const char *home = getenv("HOME");
    return home != NULL && *home != '\0' ?
        format("%s/.cache/tamlinux/sysinfo", home) : NULL;
}

/* A cached object no older than max_age seconds, or NULL. */
static tam_jtree *cache_read(const char *name, double max_age) {
    OWNED char *path = cache_path();
    const int dir = forecast_cache_open(path);
    if (dir < 0) {
        return NULL;
    }
    struct stat st;
    tam_jtree *doc = fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        time(NULL) - st.st_mtime <= max_age ?
        forecast_cache_read(dir, name, CACHE_BYTES, true) : NULL;
    close(dir);
    return doc;
}

static void cache_write(const char *name, tam_jtree *doc) {
    OWNED char *path = cache_path();
    forecast_cache_write(path, name, CACHE_BYTES, doc);
}

/* ---------------- Values ---------------- */

bool sysinfo_number(tam_jtree *object, const char *name, double *value) {
    tam_jtree *v = tam_jtree_object_get(object, name);
    if (!tam_jtree_is_type(v, TAM_JTREE_DOUBLE) &&
        !tam_jtree_is_type(v, TAM_JTREE_INT)) {
        return false;
    }
    *value = tam_jtree_get_double(v);
    return true;
}

char *sysinfo_uptime(double seconds) {
    const int hours = (int)(seconds / 3600.0);
    const int minutes = (int)(fmod(seconds, 3600.0) / 60.0);
    if (hours >= 24) {
        return format("%dd %dh %dm", hours / 24, hours % 24, minutes);
    }
    return format("%dh %dm", hours, minutes);
}

double sysinfo_cpu_usage(const double *previous, const double *current, size_t n) {
    if (previous == NULL || current == NULL || n < 4) {
        return -1.0;
    }
    const double idle = (current[3] - previous[3]) +
        (n > 4 ? current[4] - previous[4] : 0.0);
    double total = 0.0;
    for (size_t i = 0; i < n; i++) {
        total += current[i] - previous[i];
    }
    if (total <= 0.0) {
        return -1.0;
    }
    return CLAMP((1.0 - idle / total) * 100.0, 0.0, 100.0);
}

static void set_str(tam_jtree *obj, const char *name, const char *value) {
    tam_jtree_object_add(obj, name, tam_jtree_new_string(value != NULL ? value : ""));
}

static void set_int(tam_jtree *obj, const char *name, int value) {
    tam_jtree_object_add(obj, name, tam_jtree_new_int(value));
}

static void set_double(tam_jtree *obj, const char *name, double value) {
    tam_jtree_object_add(obj, name, tam_jtree_new_double(value));
}

static void set_null(tam_jtree *obj, const char *name) {
    tam_jtree_object_add(obj, name, tam_jtree_new_null());
}

/* A copy of object's member, or null. */
static void set_copy(tam_jtree *obj, const char *name, tam_jtree *from,
    const char *member) {
    tam_jtree *v = tam_jtree_object_get(from, member);
    tam_jtree_object_add(obj, name, v != NULL ? tam_jtree_get(v) : tam_jtree_new_null());
}

/* ---------------- Hardware that does not change ---------------- */

static void short_cpu_model(char *model, size_t size) {
    static const char *const junk[] = {
        "(R)", "(TM)", "Core(TM)", "Processor", "CPU",
        "with Radeon Graphics", "with Radeon Vega Graphics",
        "Dual-Core", "Quad-Core", "Octa-Core", "Hexa-Core"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(junk); i++) {
        char *hit;
        while ((hit = strcasestr(model, junk[i])) != NULL) {
            const size_t n = strlen(junk[i]);
            memmove(hit, hit + n, strlen(hit + n) + 1);
        }
    }
    OWNED char *clean = join_spaced(model);
    const char *from = clean != NULL ? clean : "";
    if (starts(from, "AMD ")) {
        from += 4;
    } else if (starts(from, "Intel ")) {
        from += 6;
    }
    snprintf(model, size, "%s", from);
}

/* Each glob match, in order. */
static struct list matches(const char *pattern) {
    struct list found = {0};
    glob_t g = {0};
    if (glob(pattern, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            list_add(&found, strdup(g.gl_pathv[i]));
        }
    }
    globfree(&g);
    return found;
}

static int core_count(void) {
    struct list paths = matches("/sys/devices/system/cpu/cpu[0-9]*/topology/core_id");
    struct list ids = {0};
    for (size_t i = 0; i < paths.len; i++) {
        char *id = read_trim(paths.at[i], "");
        if (id != NULL && *id != '\0' && !list_has(&ids, id)) {
            list_add(&ids, id);
        } else {
            free(id);
        }
    }
    const int count = (int)ids.len;
    list_free(&ids);
    list_free(&paths);
    return count;
}

/* The total of each cache level, such as "512K / 4M / 16M". */
static void cache_sizes(char *out, size_t size) {
    struct list paths = matches("/sys/devices/system/cpu/cpu[0-9]*/cache/index*");
    struct list seen = {0};
    long totals[10] = {0};
    for (size_t i = 0; i < paths.len; i++) {
        OWNED char *level = read_child(paths.at[i], "level", "");
        OWNED char *bytes = read_child(paths.at[i], "size", "");
        OWNED char *id = read_child(paths.at[i], "id", "");
        if (level == NULL || bytes == NULL || id == NULL || *level == '\0' ||
            *bytes == '\0') {
            continue;
        }
        /* CPUs that share a cache name it by the same level and id. */
        char *cache = format("%s:%s", level,
            *id != '\0' ? id : strrchr(paths.at[i], '/') + 1);
        if (cache == NULL || list_has(&seen, cache)) {
            free(cache);
            continue;
        }
        list_add(&seen, cache);
        int number = 0;
        char unit = 'K';
        const long at = parse_long(level, 0);
        if (sscanf(bytes, "%d%c", &number, &unit) >= 1 && at > 0 && at < 10 &&
            number > 0) {
            const long one = toupper((unsigned char)unit) == 'M' ? 1024 * 1024 :
                toupper((unsigned char)unit) == 'K' ? 1024 : 1;
            totals[at] += number * one;
        }
    }
    list_free(&seen);
    list_free(&paths);
    out[0] = '\0';
    for (size_t i = 1; i < 10; i++) {
        if (totals[i] == 0) {
            continue;
        }
        char one[24];
        if (totals[i] >= 1024 * 1024) {
            snprintf(one, sizeof one, "%ldM", lround(totals[i] / (1024.0 * 1024.0)));
        } else {
            snprintf(one, sizeof one, "%ldK", lround(totals[i] / 1024.0));
        }
        append(out, size, " / ", one);
    }
    if (out[0] == '\0') {
        snprintf(out, size, "--");
    }
}

static tam_jtree *cpu_static(void) {
    tam_jtree *cpu = tam_jtree_new_object();
    char full[256] = "Generic CPU";
    int threads = 0;
    OWNED char *cpuinfo = tam_fs_read("/proc/cpuinfo", FILE_BYTES, NULL);
    bool named = false;
    for (char *rest = cpuinfo, *line; (line = strsep(&rest, "\n")) != NULL; ) {
        if (starts(line, "processor")) {
            threads++;
        }
        const char *colon = strchr(line, ':');
        if (!named && colon != NULL && (starts(line, "model name") ||
            starts(line, "Processor") || starts(line, "Model"))) {
            snprintf(full, sizeof full, "%s", colon + 1);
            strip(full);
            named = true;
        }
    }
    if (threads <= 0) {
        threads = (int)sysconf(_SC_NPROCESSORS_ONLN);
    }
    int cores = core_count();
    if (cores <= 0) {
        cores = threads;
    }
    char model[256];
    snprintf(model, sizeof model, "%s", full);
    short_cpu_model(model, sizeof model);
    char caches[128];
    cache_sizes(caches, sizeof caches);
    OWNED char *low = read_trim(
        "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", "400000");
    OWNED char *high = read_trim(
        "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "4000000");
    struct utsname uts;
    uname(&uts);
    OWNED char *topology = format("%dC / %dT", cores, threads);

    set_str(cpu, "model", *model != '\0' ? model : full);
    set_str(cpu, "full_model", full);
    set_int(cpu, "cores", cores);
    set_int(cpu, "threads", threads);
    set_str(cpu, "topology", topology);
    set_str(cpu, "architecture", uts.machine);
    set_str(cpu, "cache", caches);
    set_int(cpu, "min_limit_mhz", (int)lround(parse_double(low, 400000) / 1000.0));
    set_int(cpu, "max_limit_mhz", (int)lround(parse_double(high, 4000000) / 1000.0));
    return cpu;
}

static tam_jtree *dmi_static(void) {
    static const struct {
        int code;
        const char *name;
    } chassis_names[] = {
        { 1, "Other" }, { 2, "Unknown" }, { 3, "Desktop" }, { 8, "Portable" },
        { 9, "Laptop" }, { 10, "Notebook" }, { 31, "Convertible" }, { 34, "Mini PC" },
    };
    static const char base[] = "/sys/class/dmi/id";
    tam_jtree *system = tam_jtree_new_object();
    OWNED char *vendor = read_child(base, "sys_vendor", "Unknown Vendor");
    OWNED char *product = read_child(base, "product_name", "Standard PC");
    OWNED char *board = read_child(base, "board_name", "Motherboard");
    OWNED char *bios = read_child(base, "bios_version", "--");
    OWNED char *date = read_child(base, "bios_date", "--");
    OWNED char *ec = read_child(base, "ec_firmware_release", "");
    OWNED char *type = read_child(base, "chassis_type", "3");
    const int code = type != NULL ? (int)parse_long(type, 3) : 3;
    const char *name = "Desktop";
    for (size_t i = 0; i < TAM_ARRAY_LEN(chassis_names); i++) {
        if (chassis_names[i].code == code) {
            name = chassis_names[i].name;
        }
    }
    struct utsname uts;
    uname(&uts);
    OWNED char *version = ec != NULL && *ec != '\0' ? format("v%s", ec) : strdup("--");
    OWNED char *chassis = format("%s (%s)", name, uts.machine);
    set_str(system, "vendor", vendor);
    set_str(system, "product", product);
    set_str(system, "board", board);
    set_str(system, "bios_version", bios);
    set_str(system, "bios_date", date);
    set_str(system, "ec_version", version);
    set_str(system, "chassis", chassis);
    return system;
}

/* The disk that holds "/", as its name under /sys/block. */
static void root_disk(char *disk, size_t size) {
    disk[0] = '\0';
    char device[256] = "";
    OWNED char *mounts = tam_fs_read("/proc/mounts", FILE_BYTES, NULL);
    for (char *rest = mounts, *line; (line = strsep(&rest, "\n")) != NULL; ) {
        char from[256], at[8];
        if (sscanf(line, "%255s %7s", from, at) == 2 && strcmp(at, "/") == 0) {
            snprintf(device, sizeof device, "%s", from);
            break;
        }
    }
    if (!starts(device, "/dev/")) {
        return;
    }
    char link[PATH_MAX];
    const ssize_t length = readlink(device, link, sizeof link - 1);
    link[length > 0 ? length : 0] = '\0';
    const char *base = strrchr(length > 0 ? link : device, '/');
    base = base != NULL ? base + 1 : link;
    OWNED char *slaves = format("/sys/block/%s/slaves", base);
    if (is_directory(slaves)) {
        struct list under = names_in(slaves);
        snprintf(disk, size, "%.*s", (int)size - 1, under.len > 0 ? under.at[0] : "");
        list_free(&under);
    } else {
        snprintf(disk, size, "%.*s", (int)size - 1, base);
    }
    /* Without the partition: nvme0n1p2 is nvme0n1, sda2 is sda. */
    if (starts(disk, "nvme")) {
        disk[strcspn(disk, "p")] = '\0';
    } else {
        size_t n = 0;
        while (isalpha((unsigned char)disk[n])) {
            n++;
        }
        disk[n] = '\0';
    }
}

static char *disk_model(const char *disk) {
    OWNED char *path = format("/sys/block/%s/device/model", disk);
    return read_trim(path, "");
}

static char *root_disk_model(void) {
    char disk[128];
    root_disk(disk, sizeof disk);
    char *model = *disk != '\0' ? disk_model(disk) : NULL;
    if (model == NULL || *model == '\0') {
        struct list blocks = names_in("/sys/block");
        for (size_t i = 0; i < blocks.len && (model == NULL || *model == '\0'); i++) {
            const char *name = blocks.at[i];
            if ((starts(name, "nvme") || starts(name, "sd")) &&
                strchr(name, 'p') == NULL) {
                free(model);
                model = disk_model(name);
            }
        }
        list_free(&blocks);
    }
    char *clean = join_spaced(model != NULL && *model != '\0' ? model : "System Drive");
    free(model);
    if (clean != NULL && strcasestr(clean, "KINGSTON OM3PGP4") != NULL) {
        free(clean);
        return strdup("Kingston OM3PGP4 (1TB NVMe)");
    }
    return clean;
}

static char *clean_pci_name(const char *vendor, const char *device) {
    static const struct {
        const char *from, *to;
    } words[] = {
        { "Semiconductor Co., Ltd.", "" }, { "Semiconductor Co.,Ltd.", "" },
        { "Corporation", "" }, { "Advanced Micro Devices, Inc. [AMD/ATI]", "AMD" },
        { "Advanced Micro Devices, Inc. [AMD]", "AMD" },
        { "Advanced Micro Devices, Inc.", "AMD" }, { "Intel(R)", "Intel" },
        { "(802.11ax)", "" }, { "[Typhoon Peak]", "" }, { "2x2", "" },
        { "Controller", "" },
    };
    static const struct {
        const char *part, *name;
    } known[] = {
        { "RTL8125", "Realtek RTL8125 2.5GbE" }, { "AX210", "Intel Wi-Fi 6E AX210" },
        { "Lucienne", "AMD Radeon Vega (Lucienne)" }, { "HDMI/DP Audio", "AMD HD Audio" },
        { "HD Audio", "AMD HD Audio" },
    };
    OWNED char *text = *vendor != '\0' && strcasestr(device, vendor) != NULL ?
        strdup(device) : format("%s %s", vendor, device);
    if (text == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < TAM_ARRAY_LEN(words); i++) {
        char *hit;
        while ((hit = strcasestr(text, words[i].from)) != NULL) {
            const size_t length = strlen(words[i].to);
            memcpy(hit, words[i].to, length);
            memset(hit + length, ' ', strlen(words[i].from) - length);
        }
    }
    char *out = join_spaced(text);
    for (size_t i = 0; out != NULL && i < TAM_ARRAY_LEN(known); i++) {
        if (strstr(out, known[i].part) != NULL) {
            free(out);
            return strdup(known[i].name);
        }
    }
    return out;
}

/* The next field of an "lspci -mm" line, plain or quoted, or NULL. */
static char *mm_field(const char **line) {
    const char *p = *line;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p == '\0') {
        return NULL;
    }
    const bool quoted = *p == '"';
    p += quoted;
    char *field = malloc(strlen(p) + 1);
    size_t n = 0;
    while (field != NULL && *p != '\0' &&
        (quoted ? *p != '"' : !isspace((unsigned char)*p))) {
        if (quoted && *p == '\\' && p[1] != '\0') {
            p++;
        }
        field[n++] = *p++;
    }
    if (field != NULL) {
        field[n] = '\0';
    }
    *line = p + (quoted && *p == '"');
    return field;
}

static tam_jtree *pci_static(void) {
    struct list eth = {0}, wifi = {0}, gpu = {0}, audio = {0};
    if (access("/usr/bin/lspci", X_OK) == 0) {
        const char *argv[] = { "/usr/bin/env", "-i", "PATH=/usr/bin:/bin",
            "LC_ALL=C.UTF-8", "/usr/bin/lspci", "-mm", NULL };
        const tam_exec_opts_t options = { .timeout_ms = 1500, .max_output = CACHE_BYTES };
        tam_exec_result_t result = tam_exec_opts(argv, &options);
        char *rest = result.exit_code == 0 ? result.stdout_buf : NULL;
        for (char *line; (line = strsep(&rest, "\n")) != NULL; ) {
            const char *at = line;
            OWNED char *slot = mm_field(&at);
            OWNED char *class = mm_field(&at);
            OWNED char *vendor = mm_field(&at);
            OWNED char *device = mm_field(&at);
            if (slot == NULL || class == NULL || vendor == NULL || device == NULL) {
                continue;
            }
            struct list *into = strstr(class, "Ethernet") ? &eth :
                strstr(class, "Network controller") || strstr(class, "Wireless") ? &wifi :
                strstr(class, "VGA") || strstr(class, "3D") || strstr(class, "Display") ? &gpu :
                strstr(class, "Audio") ? &audio : NULL;
            if (into != NULL) {
                list_add(into, clean_pci_name(vendor, device));
            }
        }
        tam_exec_result_free(&result);
    }
    /* Like adapters are counted: "2x Realtek RTL8125 2.5GbE". */
    char ethernet[512] = "";
    for (size_t i = 0; i < eth.len; i++) {
        bool seen = false;
        size_t count_of = 1;
        for (size_t j = 0; j < eth.len; j++) {
            if (j != i && strcmp(eth.at[i], eth.at[j]) == 0) {
                seen = seen || j < i;
                count_of++;
            }
        }
        if (seen) {
            continue;
        }
        OWNED char *one = count_of > 1 ? format("%zux %s", count_of, eth.at[i]) :
            strdup(eth.at[i]);
        if (one != NULL) {
            append(ethernet, sizeof ethernet, ", ", one);
        }
    }
    tam_jtree *pci = tam_jtree_new_object();
    set_str(pci, "ethernet", *ethernet != '\0' ? ethernet : "--");
    set_str(pci, "wifi", wifi.len > 0 ? wifi.at[0] : "--");
    set_str(pci, "graphics", gpu.len > 0 ? gpu.at[0] : "Integrated Graphics");
    set_str(pci, "audio", audio.len > 0 ? audio.at[0] : "HD Audio");
    list_free(&eth);
    list_free(&wifi);
    list_free(&gpu);
    list_free(&audio);
    return pci;
}

static tam_jtree *static_data(bool force) {
    if (!force) {
        tam_jtree *cached = cache_read("static_cache.json", STATIC_CACHE_S);
        if (tam_jtree_object_get(cached, "cpu") != NULL &&
            tam_jtree_object_get(cached, "system") != NULL) {
            return cached;
        }
        tam_jtree_put(cached);
    }
    tam_jtree *data = tam_jtree_new_object();
    tam_jtree_object_add(data, "cpu", cpu_static());
    tam_jtree_object_add(data, "system", dmi_static());
    OWNED char *disk = root_disk_model();
    set_str(data, "storage_model", disk);
    tam_jtree_object_add(data, "pci", pci_static());
    cache_write("static_cache.json", data);
    return data;
}

/* ---------------- What changes ---------------- */

static char *power_profile(const char *profile) {
    if (profile != NULL && *profile != '\0') {
        return strdup(profile);
    }
    char *sysfs = read_trim("/sys/firmware/acpi/platform_profile", "");
    if (sysfs != NULL && *sysfs != '\0') {
        return sysfs;
    }
    free(sysfs);
    OWNED char *state = read_trim("/var/lib/power-profiles-daemon/state.ini", "");
    for (char *rest = state, *line; (line = strsep(&rest, "\n")) != NULL; ) {
        while (isspace((unsigned char)*line)) {
            line++;
        }
        if (starts(line, "Profile=")) {
            return strdup(line + 8);
        }
    }
    return strdup("balanced");
}

enum { STAT_FIELDS = 7 };

static size_t read_cpu_times(double out[STAT_FIELDS]) {
    OWNED char *stat = read_trim("/proc/stat", "");
    if (stat == NULL || !starts(stat, "cpu ")) {
        return 0;
    }
    const char *p = stat + 4;
    size_t n = 0;
    while (n < STAT_FIELDS) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        char *end = NULL;
        const double v = *p != '\n' ? strtod(p, &end) : 0;
        if (end == NULL || end == p) {
            break;
        }
        out[n++] = v;
        p = end;
    }
    return n;
}

static double now_seconds(void) {
    return wall_ms() / 1000.0;
}

/* Busy since the last reading, or over a short wait when there is none. */
static double cpu_usage_now(void) {
    double current[STAT_FIELDS] = {0};
    size_t n = read_cpu_times(current);
    double usage = -1.0, now = now_seconds();
    tam_jtree *old = cache_read("cpu_stat.json", 60);
    tam_jtree *values = tam_jtree_object_get(old, "vals");
    const double elapsed = now - tam_jtree_num(old, "time", 0);
    if (n >= 4 && tam_jtree_is_type(values, TAM_JTREE_ARRAY) && elapsed >= 0.05 &&
        elapsed <= 60.0) {
        const size_t use = MIN(tam_jtree_array_length(values), n);
        double previous[STAT_FIELDS] = {0};
        for (size_t i = 0; i < use; i++) {
            previous[i] = tam_jtree_get_double(tam_jtree_array_get_idx(values, i));
        }
        usage = sysinfo_cpu_usage(previous, current, use);
    }
    tam_jtree_put(old);
    if (usage < 0.0 && n >= 4) {
        const struct timespec wait = { .tv_nsec = 40 * 1000 * 1000 };
        nanosleep(&wait, NULL);
        double later[STAT_FIELDS] = {0};
        const size_t again = read_cpu_times(later);
        usage = sysinfo_cpu_usage(current, later, MIN(n, again));
        memcpy(current, later, sizeof current);
        n = again;
        now = now_seconds();
    }
    tam_jtree *store = tam_jtree_new_object();
    tam_jtree *list = tam_jtree_new_array();
    for (size_t i = 0; i < n; i++) {
        tam_jtree_array_add(list, tam_jtree_new_double(current[i]));
    }
    tam_jtree_object_add(store, "vals", list);
    set_double(store, "time", now);
    cache_write("cpu_stat.json", store);
    tam_jtree_put(store);
    return MAX(usage, 0.0);
}

static tam_jtree *dynamic_cpu(tam_jtree *fixed, const char *profile) {
    tam_jtree *cpu = tam_jtree_new_object();
    tam_jtree_object_foreach(fixed, name, value) {
        tam_jtree_object_add(cpu, name, tam_jtree_get(value));
    }
    struct list paths = matches(
        "/sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq");
    double sum = 0, low = 0, high = 0;
    size_t read = 0;
    for (size_t i = 0; i < paths.len; i++) {
        OWNED char *raw = read_trim(paths.at[i], "");
        const double mhz = raw != NULL ? parse_double(raw, 0) / 1000.0 : 0;
        if (mhz <= 0) {
            continue;
        }
        low = read == 0 ? mhz : MIN(low, mhz);
        high = MAX(high, mhz);
        sum += mhz;
        read++;
    }
    list_free(&paths);
    OWNED char *governor = read_trim(
        "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "performance");
    set_int(cpu, "avg_freq_mhz", read > 0 ? (int)lround(sum / read) : 0);
    set_int(cpu, "min_freq_mhz", (int)lround(low));
    set_int(cpu, "max_freq_mhz", (int)lround(high));
    set_str(cpu, "governor", governor);
    set_double(cpu, "usage_percent", round(cpu_usage_now() * 10.0) / 10.0);
    struct sysinfo si;
    const double scale = (double)(1UL << SI_LOAD_SHIFT);
    OWNED char *load = sysinfo(&si) == 0 ? format("%.2f, %.2f, %.2f",
        si.loads[0] / scale, si.loads[1] / scale, si.loads[2] / scale) :
        strdup("0.00, 0.00, 0.00");
    set_str(cpu, "load_avg", load);
    OWNED char *active = power_profile(profile);
    set_str(cpu, "power_profile", active);
    return cpu;
}

/* A sensor's number divided by unit, to one part in ten; 0 when unread. */
static double sensor(const char *dir, const char *name, double unit) {
    OWNED char *raw = read_child(dir, name, "");
    return raw != NULL ? round(parse_long(raw, 0) / unit * 10.0) / 10.0 : 0;
}

static bool one_of(const char *name, const char *const list[], size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (strcmp(name, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void scan_hwmon(tam_jtree *temps, tam_jtree *gpu) {
    static const char *const cpus[] = {
        "k10temp", "zenpower", "coretemp", "cpu_thermal", "soc_thermal"
    };
    static const char *const gpus[] = { "amdgpu", "nouveau", "i915", "xe", "nvidia" };
    static const char *const sensors[] = { "cpu", "gpu", "nvme", "wifi", "lan1", "lan2" };
    static const char *const readings[] = { "power_w", "clock_mhz", "voltage_v" };
    for (size_t i = 0; i < TAM_ARRAY_LEN(sensors); i++) {
        set_null(temps, sensors[i]);
    }
    for (size_t i = 0; i < TAM_ARRAY_LEN(readings); i++) {
        set_null(gpu, readings[i]);
    }
    int lans = 0;
    struct list entries = names_in("/sys/class/hwmon");
    for (size_t i = 0; i < entries.len; i++) {
        OWNED char *path = format("/sys/class/hwmon/%s", entries.at[i]);
        OWNED char *name = path != NULL ? read_child(path, "name", "") : NULL;
        if (name == NULL) {
            continue;
        }
        if (one_of(name, cpus, TAM_ARRAY_LEN(cpus))) {
            struct list files = names_in(path);
            for (size_t j = 0; j < files.len; j++) {
                const char *file = files.at[j];
                const size_t length = strlen(file);
                if (!starts(file, "temp") || length < 6 ||
                    strcmp(file + length - 6, "_input") != 0) {
                    continue;
                }
                const double value = sensor(path, file, 1000);
                if (value > 0) {
                    set_double(temps, "cpu", value);
                    break;
                }
            }
            list_free(&files);
        } else if (one_of(name, gpus, TAM_ARRAY_LEN(gpus))) {
            const double value = sensor(path, "temp1_input", 1000);
            if (value > 0) {
                set_double(temps, "gpu", value);
            }
            OWNED char *power = read_child(path, "power1_input", "");
            if (power == NULL || *power == '\0') {
                free(power);
                power = read_child(path, "power1_average", "");
            }
            if (power != NULL && *power != '\0') {
                set_double(gpu, "power_w",
                    round(parse_long(power, 0) / 1000000.0 * 10.0) / 10.0);
            }
            OWNED char *clock = read_child(path, "freq1_input", "");
            if (clock != NULL && *clock != '\0') {
                set_int(gpu, "clock_mhz", (int)lround(parse_long(clock, 0) / 1000000.0));
            }
            OWNED char *volts = read_child(path, "in0_input", "");
            if (volts != NULL && *volts != '\0') {
                set_double(gpu, "voltage_v",
                    round(parse_long(volts, 0) / 1000.0 * 100.0) / 100.0);
            }
        } else {
            const double value = sensor(path, "temp1_input", 1000);
            if (value <= 0) {
                continue;
            }
            double unused;
            if (strcmp(name, "nvme") == 0) {
                set_double(temps, "nvme", value);
            } else if (starts(name, "iwlwifi")) {
                set_double(temps, "wifi", value);
            } else if (starts(name, "r8169") || starts(name, "e1000") ||
                starts(name, "igc")) {
                if (lans < 2) {
                    set_double(temps, lans++ == 0 ? "lan1" : "lan2", value);
                }
            } else if (starts(name, "acpitz") &&
                !sysinfo_number(temps, "cpu", &unused)) {
                set_double(temps, "cpu", value);
            }
        }
    }
    list_free(&entries);
}

static double tenths(double value) {
    return round(value * 10.0) / 10.0;
}

static void memory_storage(tam_jtree *memory, tam_jtree *storage, const char *model) {
    long total = 0, available = 0, swap_total = 0, swap_free = 0;
    OWNED char *meminfo = tam_fs_read("/proc/meminfo", FILE_BYTES, NULL);
    for (char *rest = meminfo, *line; (line = strsep(&rest, "\n")) != NULL; ) {
        char name[64];
        long value = 0;
        if (sscanf(line, "%63[^:]: %ld", name, &value) != 2) {
            continue;
        }
        if (strcmp(name, "MemTotal") == 0) {
            total = value;
        } else if (strcmp(name, "MemAvailable") == 0) {
            available = value;
        } else if (strcmp(name, "SwapTotal") == 0) {
            swap_total = value;
        } else if (strcmp(name, "SwapFree") == 0) {
            swap_free = value;
        }
    }
    const long used = total - available, swap_used = swap_total - swap_free;
    const double gib = 1024.0 * 1024.0;
    set_double(memory, "total_gb", tenths(total / gib));
    set_double(memory, "used_gb", tenths(used / gib));
    set_double(memory, "avail_gb", tenths(available / gib));
    set_double(memory, "used_percent", total ? tenths(used * 100.0 / total) : 0.0);
    set_double(memory, "swap_total_gb", tenths(swap_total / gib));
    set_double(memory, "swap_used_gb", tenths(swap_used / gib));
    set_double(memory, "swap_used_percent",
        swap_total ? tenths(swap_used * 100.0 / swap_total) : 0.0);

    struct statvfs st;
    double size = 0, free_space = 0, taken = 0;
    if (statvfs("/", &st) == 0) {
        size = tenths(st.f_blocks * (double)st.f_frsize / (gib * 1024.0));
        free_space = tenths(st.f_bavail * (double)st.f_frsize / (gib * 1024.0));
        taken = tenths(size - free_space);
    }
    set_str(storage, "model", model);
    set_double(storage, "total_gb", size);
    set_double(storage, "used_gb", taken);
    set_double(storage, "free_gb", free_space);
    set_double(storage, "used_percent", size > 0 ? tenths(taken * 100.0 / size) : 0.0);
}

/* The interface that has carried the most, from the kernel's link list. */
static bool busiest_link(char best[64], int64_t *best_rx, int64_t *best_tx) {
    const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) {
        return false;
    }
    const struct timeval limit = { .tv_usec = 200000 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    const struct sockaddr_nl address = { .nl_family = AF_NETLINK };
    struct {
        struct nlmsghdr header;
        struct ifinfomsg link;
    } request = {
        .header = { .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)),
            .nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
            .nlmsg_seq = 1 },
        .link = { .ifi_family = AF_UNSPEC },
    };
    if (bind(fd, (const struct sockaddr *)&address, sizeof address) != 0 ||
        send(fd, &request, request.header.nlmsg_len, 0) < 0) {
        close(fd);
        return false;
    }
    _Alignas(struct nlmsghdr) char buffer[32768];
    int64_t most = -1;
    bool done = false;
    while (!done) {
        ssize_t length = recv(fd, buffer, sizeof buffer, 0);
        if (length <= 0) {
            break;
        }
        for (struct nlmsghdr *nh = (struct nlmsghdr *)buffer;
             NLMSG_OK(nh, (size_t)length); nh = NLMSG_NEXT(nh, length)) {
            if (nh->nlmsg_type == NLMSG_DONE || nh->nlmsg_type == NLMSG_ERROR) {
                done = true;
                break;
            }
            if (nh->nlmsg_type != RTM_NEWLINK) {
                continue;
            }
            struct ifinfomsg *link = NLMSG_DATA(nh);
            int left = (int)IFLA_PAYLOAD(nh);
            const char *name = NULL;
            bool counted = false;
            struct rtnl_link_stats64 stats = {0};
            for (struct rtattr *rta = IFLA_RTA(link); RTA_OK(rta, left);
                 rta = RTA_NEXT(rta, left)) {
                if (rta->rta_type == IFLA_IFNAME) {
                    name = RTA_DATA(rta);
                } else if (rta->rta_type == IFLA_STATS64 &&
                    RTA_PAYLOAD(rta) >= sizeof stats) {
                    memcpy(&stats, RTA_DATA(rta), sizeof stats);
                    counted = true;
                }
            }
            if (name == NULL || *name == '\0' || !counted || strcmp(name, "lo") == 0 ||
                starts(name, "veth") || starts(name, "br-")) {
                continue;
            }
            const int64_t carried = (int64_t)(stats.rx_bytes + stats.tx_bytes);
            if (carried > most) {
                most = carried;
                snprintf(best, 64, "%s", name);
                *best_rx = (int64_t)stats.rx_bytes;
                *best_tx = (int64_t)stats.tx_bytes;
            }
        }
    }
    close(fd);
    return most >= 0;
}

static tam_jtree *network(void) {
    tam_jtree *net = tam_jtree_new_object();
    static const char *const unknown[] = {
        "iface", "rx_kbps", "tx_kbps", "rx_bytes", "tx_bytes"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(unknown); i++) {
        set_null(net, unknown[i]);
    }
    char name[64] = "";
    int64_t rx = 0, tx = 0;
    const bool found = busiest_link(name, &rx, &tx);
    tam_jtree_object_add(net, "available", tam_jtree_new_boolean(found));
    if (!found) {
        return net;
    }
    set_str(net, "iface", name);
    tam_jtree_object_add(net, "rx_bytes", tam_jtree_new_int64(rx));
    tam_jtree_object_add(net, "tx_bytes", tam_jtree_new_int64(tx));
    const double now = now_seconds();
    tam_jtree *old = cache_read("network-counters.json", 30);
    if (old != NULL && strcmp(tam_jtree_str(old, "iface", ""), name) == 0) {
        const double elapsed = MAX(now - tam_jtree_num(old, "t", 0), 0.05);
        const int64_t before_rx = tam_jtree_get_int64(tam_jtree_object_get(old, "rx"));
        const int64_t before_tx = tam_jtree_get_int64(tam_jtree_object_get(old, "tx"));
        set_double(net, "rx_kbps", tenths(MAX(rx - before_rx, 0) / 1024.0 / elapsed));
        set_double(net, "tx_kbps", tenths(MAX(tx - before_tx, 0) / 1024.0 / elapsed));
    }
    tam_jtree_put(old);
    tam_jtree *store = tam_jtree_new_object();
    set_str(store, "iface", name);
    tam_jtree_object_add(store, "rx", tam_jtree_new_int64(rx));
    tam_jtree_object_add(store, "tx", tam_jtree_new_int64(tx));
    set_double(store, "t", now);
    cache_write("network-counters.json", store);
    tam_jtree_put(store);
    return net;
}

static tam_jtree *usb_peripherals(void) {
    tam_jtree *found = tam_jtree_new_array();
    struct list seen = {0};
    struct list devices = names_in("/sys/bus/usb/devices");
    for (size_t i = 0; i < devices.len; i++) {
        if (!isdigit((unsigned char)devices.at[i][0])) {
            continue;
        }
        OWNED char *base = format("/sys/bus/usb/devices/%s", devices.at[i]);
        OWNED char *product = base != NULL ? read_child(base, "product", "") : NULL;
        OWNED char *maker = base != NULL ? read_child(base, "manufacturer", "") : NULL;
        if (product == NULL || maker == NULL || *product == '\0') {
            continue;
        }
        OWNED char *named = *maker != '\0' && strcasestr(product, maker) == NULL ?
            format("%s %s", maker, product) : strdup(product);
        char *clean = named != NULL ? join_spaced(named) : NULL;
        if (clean == NULL || *clean == '\0' || strstr(clean, "Host Controller") != NULL ||
            strcasestr(clean, "root hub") != NULL || list_has(&seen, clean)) {
            free(clean);
            continue;
        }
        tam_jtree_array_add(found, tam_jtree_new_string(clean));
        list_add(&seen, clean);
    }
    list_free(&devices);
    list_free(&seen);
    return found;
}

tam_jtree *sysinfo_probe(const char *profile, bool force) {
    tam_jtree *fixed = static_data(force);
    tam_jtree *pci = tam_jtree_object_get(fixed, "pci");
    tam_jtree *out = tam_jtree_new_object();

    tam_jtree *system = tam_jtree_new_object();
    tam_jtree_object_foreach(tam_jtree_object_get(fixed, "system"), name, value) {
        tam_jtree_object_add(system, name, tam_jtree_get(value));
    }
    struct sysinfo si;
    OWNED char *uptime = sysinfo_uptime(
        sysinfo(&si) == 0 && si.uptime >= 0 ? (double)si.uptime : 0.0);
    set_str(system, "uptime", uptime);
    struct utsname uts;
    uname(&uts);
    uts.release[strcspn(uts.release, "-")] = '\0';
    OWNED char *kernel = format("Linux %s", uts.release);
    set_str(system, "kernel", kernel);
    tam_jtree_object_add(out, "system", system);

    tam_jtree *cpu = dynamic_cpu(tam_jtree_object_get(fixed, "cpu"), profile);
    tam_jtree *temps = tam_jtree_new_object();
    tam_jtree *readings = tam_jtree_new_object();
    scan_hwmon(temps, readings);
    set_copy(cpu, "temp_c", temps, "cpu");
    tam_jtree_object_add(out, "cpu", cpu);
    tam_jtree_object_add(out, "temperatures", temps);

    tam_jtree *gpu = tam_jtree_new_object();
    set_str(gpu, "model", tam_jtree_str(pci, "graphics", "Integrated Graphics"));
    set_copy(gpu, "temp_c", temps, "gpu");
    tam_jtree_object_foreach(readings, reading, amount) {
        tam_jtree_object_add(gpu, reading, tam_jtree_get(amount));
    }
    tam_jtree_put(readings);
    tam_jtree_object_add(out, "gpu", gpu);

    tam_jtree *memory = tam_jtree_new_object();
    tam_jtree *storage = tam_jtree_new_object();
    memory_storage(memory, storage,
        tam_jtree_str(fixed, "storage_model", "System Drive"));
    tam_jtree_object_add(out, "memory", memory);
    tam_jtree_object_add(out, "storage", storage);
    tam_jtree_object_add(out, "network", network());

    tam_jtree *io = tam_jtree_new_object();
    set_str(io, "ethernet", tam_jtree_str(pci, "ethernet", "--"));
    set_str(io, "wifi", tam_jtree_str(pci, "wifi", "--"));
    set_str(io, "graphics", tam_jtree_str(pci, "graphics", "Integrated Graphics"));
    set_str(io, "audio", tam_jtree_str(pci, "audio", "HD Audio"));
    tam_jtree_object_add(io, "usb_peripherals", usb_peripherals());
    tam_jtree_object_add(out, "io", io);
    tam_jtree_put(fixed);
    return out;
}
