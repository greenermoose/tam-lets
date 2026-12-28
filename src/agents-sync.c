/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Merging the usage of several computers. Each writes a snapshot of its own
 * records, without limits or balances, into a folder that something else
 * keeps in step, and reads everybody's. */
#include "agents.h"
#include "text.h"

#include <ctype.h>
#include <dirent.h>
#include <pwd.h>
#include <stdio.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

bool parse_sync_enabled(tam_jtree *value) {
    if (tam_jtree_is_type(value, TAM_JTREE_BOOL)) {
        return tam_jtree_get_boolean(value);
    }
    if (!tam_jtree_is_type(value, TAM_JTREE_STRING)) {
        return false;
    }
    OWNED char *s = plain(tam_jtree_get_string(value), 16);
    static const char *const on[] = {"on", "enabled", "true", "yes", "1"};
    for (size_t i = 0; s != NULL && i < TAM_ARRAY_LEN(on); i++) {
        if (strcasecmp(s, on[i]) == 0) {
            return true;
        }
    }
    return false;
}

static const char *home_dir(void) {
    const char *home = getenv("HOME");
    if (home == NULL || *home == '\0') {
        const struct passwd *user = getpwuid(getuid());
        home = user != NULL ? user->pw_dir : "/";
    }
    return home;
}

static char *expand_path(const char *raw) {
    OWNED char *s = plain(raw, 4096);
    if (s == NULL || *s == '\0') {
        return strdup("");
    }
    if (strcmp(s, "~") == 0) {
        return strdup(home_dir());
    }
    if (strncmp(s, "~/", 2) == 0) {
        return tam_path_join(home_dir(), s + 2);
    }
    if (strncmp(s, "$HOME/", 6) == 0) {
        return tam_path_join(home_dir(), s + 6);
    }
    return *s != '/' ? tam_path_join(home_dir(), s) : strdup(s);
}

/* A name fit for a file: letters, digits, "_", "." and "-", at most limit. */
static char *sanitize(const char *raw, const char *fallback, size_t limit) {
    char *out = malloc(strlen(raw) + 1);
    if (out == NULL) {
        return NULL;
    }
    size_t n = 0;
    bool dash = false;
    for (const char *p = raw; *p != '\0'; p++) {
        if ((isascii((unsigned char)*p) && isalnum((unsigned char)*p)) ||
            strchr("_.-", *p) != NULL) {
            out[n++] = *p;
            dash = false;
        } else if (!dash) {
            out[n++] = '-';
            dash = true;
        }
    }
    size_t start = 0;
    while (start < n && strchr("._-", out[start]) != NULL) {
        start++;
    }
    while (n > start && strchr("._-", out[n - 1]) != NULL) {
        n--;
    }
    char *name = n > start ? strndup(out + start, MIN(n - start, limit)) :
        strndup(fallback, limit);
    free(out);
    return name;
}

static char *device_id(const char *raw) {
    if (raw != NULL && *raw != '\0') {
        return sanitize(raw, "device", 80);
    }
    char name[256] = "";
    const char *host = getenv("HOSTNAME");
    if (host == NULL || *host == '\0') {
        gethostname(name, sizeof name - 1);
        host = name;
    }
    return sanitize(host, "device", 80);
}

static bool json_name(const char *name) {
    const size_t n = strlen(name);
    return n >= 5 && strcmp(name + n - 5, ".json") == 0;
}

static char *snapshot_name(const char *file, const char *device) {
    OWNED char *id = device_id(device);
    if (id == NULL) {
        return NULL;
    }
    const char *base = file != NULL && *file != '\0' ? file : id;
    const char *slash = strrchr(base, '/');
    OWNED char *clean = sanitize(slash != NULL ? slash + 1 : base, id, 95);
    return clean == NULL ? NULL : format("%s%s", clean, json_name(clean) ? "" : ".json");
}

/* Sum what each computer did; numbers of a whole account are not summed. */
static void combine(tam_jtree *into, const char *name, tam_jtree *from,
    const char *from_name, bool additive) {
    const int64_t current = json_i64(into, name), value = json_i64(from, from_name);
    tam_jtree_object_add(into, name,
        tam_jtree_new_int64(additive ? current + value : MAX(current, value)));
}

/* The member of object called name, made empty by make if it is missing. */
static tam_jtree *member_of(tam_jtree *object, const char *name,
    tam_jtree *(*make)(void)) {
    tam_jtree *value = tam_jtree_object_get(object, name);
    if (value == NULL) {
        value = make();
        tam_jtree_object_add(object, name, value);
    }
    return value;
}

static void set_flag(tam_jtree *object, const char *name, bool value) {
    tam_jtree_object_add(object, name, tam_jtree_new_boolean(value));
}

static void merge_provider(tam_jtree *into, tam_jtree *stats, const char *device,
    char dates[7][16]) {
    set_flag(member_of(into, "devices", tam_jtree_new_object), device, true);
    const char *name = tam_jtree_str(stats, "providerName", "");
    if (*name != '\0' && *tam_jtree_str(into, "providerName", "") == '\0') {
        tam_jtree_object_add(into, "providerName", tam_jtree_new_string(name));
    }
    static const struct { const char *name; bool fallback; } any[] = {
        {"ready", false}, {"hasLocalStats", true}, {"hasPromptStats", true}
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(any); i++) {
        set_flag(into, any[i].name, json_flag(into, any[i].name, false) ||
            json_flag(stats, any[i].name, any[i].fallback));
    }
    set_flag(into, "tokensAvailable", json_flag(into, "tokensAvailable", true) &&
        json_flag(stats, "tokensAvailable", true));
    const bool additive = strcmp(tam_jtree_str(stats, "scope", "device"), "account") != 0;
    static const char *const sums[] = {
        "todayPrompts", "todaySessions", "todayTotalTokens", "totalPrompts", "totalSessions"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(sums); i++) {
        combine(into, sums[i], stats, sums[i], additive);
    }
    combine(into, "activeDays", stats, "activeDays", false);

    tam_jtree *active = tam_jtree_object_get(stats, "activeDates");
    size_t n = tam_jtree_is_type(active, TAM_JTREE_ARRAY) ?
        tam_jtree_array_length(active) : 0;
    for (size_t i = 0; i < n; i++) {
        tam_jtree *day = tam_jtree_array_get_idx(active, i);
        if (tam_jtree_is_type(day, TAM_JTREE_STRING)) {
            set_flag(member_of(into, "activeDates", tam_jtree_new_object),
                tam_jtree_get_string(day), true);
        }
    }

    tam_jtree *recent = tam_jtree_object_get(stats, "recentDays");
    tam_jtree *days = member_of(into, "recent", tam_jtree_new_object);
    n = tam_jtree_is_type(recent, TAM_JTREE_ARRAY) ? tam_jtree_array_length(recent) : 0;
    for (size_t i = 0; i < n; i++) {
        tam_jtree *day = tam_jtree_array_get_idx(recent, i);
        const char *date = tam_jtree_str(day, "date", "");
        for (int k = 0; k < 7; k++) {
            if (strcmp(date, dates[k]) == 0) {
                combine(days, dates[k], day, "messageCount", additive);
            }
        }
    }

    tam_jtree *usage = tam_jtree_object_get(stats, "modelUsage");
    tam_jtree *models = member_of(into, "modelUsage", tam_jtree_new_object);
    if (!tam_jtree_is_type(usage, TAM_JTREE_OBJECT)) {
        return;
    }
    static const char *const fields[] = {
        "inputTokens", "outputTokens", "cacheReadInputTokens", "cacheCreationInputTokens"
    };
    tam_jtree_object_foreach(usage, model, bucket) {
        if (!tam_jtree_is_type(bucket, TAM_JTREE_OBJECT)) {
            continue;
        }
        tam_jtree *total = member_of(models, model, tam_jtree_new_object);
        for (size_t f = 0; f < TAM_ARRAY_LEN(fields); f++) {
            combine(total, fields[f], bucket, fields[f], additive);
        }
    }
}

tam_jtree *aggregate_snapshots(const tam_vec_t *snapshots, int64_t current_ms) {
    char dates[7][16];
    const time_t now = (time_t)(current_ms / 1000);
    for (int i = 0; i < 7; i++) {
        struct tm tm;
        dates[i][0] = '\0';
        if (localtime_r(&now, &tm) != NULL) {
            tm.tm_mday += i - 6;
            tm.tm_hour = 12;
            tm.tm_isdst = -1;
            mktime(&tm);
            strftime(dates[i], sizeof dates[i], "%Y-%m-%d", &tm);
        }
    }

    tam_jtree *providers = tam_jtree_new_object();
    tam_jtree *devices = tam_jtree_new_object();
    for (size_t i = 0; i < snapshots->len; i++) {
        tam_jtree *snapshot = *TAM_VEC_GET(snapshots, tam_jtree *, i);
        OWNED char *device = device_id(tam_jtree_str(snapshot, "deviceId", "device"));
        if (device == NULL) {
            continue;
        }
        set_flag(devices, device, true);
        tam_jtree *theirs = tam_jtree_object_get(snapshot, "providers");
        if (!tam_jtree_is_type(theirs, TAM_JTREE_OBJECT)) {
            continue;
        }
        tam_jtree_object_foreach(theirs, id, stats) {
            if (tam_jtree_is_type(stats, TAM_JTREE_OBJECT)) {
                merge_provider(member_of(providers, id, tam_jtree_new_object),
                    stats, device, dates);
            }
        }
    }

    /* Turn the sets collected above into the counts and days of a record. */
    tam_jtree_object_foreach(providers, id, p) {
        const int count = (int)tam_jtree_object_length(tam_jtree_object_get(p, "devices"));
        const int64_t dated = (int64_t)tam_jtree_object_length(
            tam_jtree_object_get(p, "activeDates"));
        tam_jtree_object_add(p, "providerId", tam_jtree_new_string(id));
        if (*tam_jtree_str(p, "providerName", "") == '\0') {
            tam_jtree_object_add(p, "providerName", tam_jtree_new_string(id));
        }
        set_flag(p, "ready", json_flag(p, "ready", false) || count > 0);
        tam_jtree_object_add(p, "activeDays",
            tam_jtree_new_int64(MAX(json_i64(p, "activeDays"), dated)));
        tam_jtree_object_add(p, "deviceCount", tam_jtree_new_int(count));
        tam_jtree *days = tam_jtree_new_array();
        for (int d = 0; d < 7; d++) {
            tam_jtree *day = tam_jtree_new_object();
            tam_jtree_object_add(day, "date", tam_jtree_new_string(dates[d]));
            tam_jtree_object_add(day, "messageCount", tam_jtree_new_int64(
                json_i64(tam_jtree_object_get(p, "recent"), dates[d])));
            tam_jtree_array_add(days, day);
        }
        tam_jtree_object_add(p, "recentDays", days);
    }

    tam_jtree *out = tam_jtree_new_object();
    tam_jtree_object_add(out, "schemaVersion", tam_jtree_new_int(1));
    tam_jtree_object_add(out, "deviceCount",
        tam_jtree_new_int((int)tam_jtree_object_length(devices)));
    tam_jtree_object_add(out, "providers", providers);
    tam_jtree_put(devices);
    return out;
}

static bool write_snapshot(const char *path, const char *device,
    const tam_vec_t *records, tam_jtree *disabled) {
    tam_jtree *snapshot = tam_jtree_new_object();
    tam_jtree *providers = tam_jtree_new_object();
    tam_jtree_object_add(snapshot, "schemaVersion", tam_jtree_new_int(1));
    tam_jtree_object_add(snapshot, "deviceId", tam_jtree_new_string(device));
    for (size_t i = 0; i < records->len; i++) {
        const struct local_record *r = *TAM_VEC_GET(records, struct local_record *, i);
        tam_jtree *copy = tam_jtree_object_get(disabled, r->id) != NULL ? NULL :
            tam_jtree_clone(r->doc);
        if (copy != NULL) {
            tam_jtree_object_del(copy, "limits");
            tam_jtree_object_del(copy, "balance");
            tam_jtree_object_add(copy, "providerId", tam_jtree_new_string(r->id));
            tam_jtree_object_add(copy, "providerName",
                tam_jtree_new_string(tam_jtree_str(r->doc, "name", r->id)));
            tam_jtree_object_add(providers, r->id, copy);
        }
    }
    tam_jtree_object_add(snapshot, "providers", providers);
    const char *json = tam_jtree_format(snapshot, TAM_JTREE_PRETTY);
    OWNED char *bytes = json != NULL ? format("%s\n", json) : NULL;
    const bool ok = bytes != NULL &&
        tam_fs_write_atomic(path, bytes, strlen(bytes), 0, 0600) >= 0;
    tam_jtree_put(snapshot);
    return ok;
}

void sync_run(const struct sync_settings *sync, const tam_vec_t *records,
    tam_jtree *disabled, tam_jtree **merged, const char **status) {
    *status = NULL;
    if (!sync->enabled || sync->dir == NULL || *sync->dir == '\0') {
        tam_jtree_put(*merged);
        *merged = NULL;
        return;
    }
    OWNED char *dir = expand_path(sync->dir);
    if (dir == NULL || *dir == '\0' || !tam_fs_mkdir_p(dir, 0700)) {
        *status = "Usage sync mkdir failed";
        return;
    }
    OWNED char *name = snapshot_name(sync->file, sync->device);
    OWNED char *device = device_id(sync->device);
    OWNED char *path = name != NULL ? tam_path_join(dir, name) : NULL;
    if (path == NULL || device == NULL ||
        !write_snapshot(path, device, records, disabled)) {
        *status = "Usage sync write failed";
    }

    DIR *folder = opendir(dir);
    if (folder == NULL) {
        if (*status == NULL) {
            *status = "Usage sync scan failed";
        }
        return;
    }
    tam_vec_t snapshots = TAM_VEC_INIT(tam_jtree *);
    for (struct dirent *e; (e = readdir(folder)) != NULL; ) {
        if (e->d_name[0] == '.' || !json_name(e->d_name)) {
            continue;
        }
        OWNED char *full = tam_path_join(dir, e->d_name);
        tam_jtree *doc = full == NULL ? NULL :
            tam_jtree_read_file(full, AGENTS_JSON_LIMIT, TAM_JTREE_OBJECT, NULL);
        if (doc != NULL && tam_jtree_object_get(doc, "providers") != NULL) {
            TAM_VEC_PUSH(&snapshots, tam_jtree *, doc);
        } else {
            tam_jtree_put(doc);
        }
    }
    closedir(folder);
    tam_jtree_put(*merged);
    *merged = aggregate_snapshots(&snapshots, wall_ms());
    for (size_t i = 0; i < snapshots.len; i++) {
        tam_jtree_put(*TAM_VEC_GET(&snapshots, tam_jtree *, i));
    }
    tam_vec_free(&snapshots);
}
