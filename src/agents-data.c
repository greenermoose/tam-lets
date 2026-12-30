/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The usage records and what the panel says about them. */
#include "agents.h"
#include "text.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <strings.h>
#include <time.h>

int64_t json_i64(tam_jtree *object, const char *name) {
    const double v = tam_jtree_num(object, name, 0.0);
    return isfinite(v) ? (int64_t)llround(v) : 0;
}

bool json_flag(tam_jtree *object, const char *name, bool fallback) {
    tam_jtree *v = tam_jtree_object_get(object, name);
    return tam_jtree_is_type(v, TAM_JTREE_BOOL) ? tam_jtree_get_boolean(v) : fallback;
}

/* n digits at *at, or -1. */
static int digits(const char **at, int n) {
    int value = 0;
    for (int i = 0; i < n; i++, ++*at) {
        if (!isdigit((unsigned char)**at)) {
            return -1;
        }
        value = value * 10 + (**at - '0');
    }
    return value;
}

static bool skip(const char **at, char c) {
    if (**at != c) {
        return false;
    }
    ++*at;
    return true;
}

/* An ISO 8601 date and time with its zone, such as 2030-01-05T12:30:00Z or
 * 2030-01-05T12:30:00.5+02:00, in milliseconds since the epoch; -1 when the
 * text is something else. */
int64_t parse_iso_ms(const char *iso) {
    if (iso == NULL) {
        return -1;
    }
    const char *at = iso;
    const int year = digits(&at, 4);
    const int month = skip(&at, '-') ? digits(&at, 2) : -1;
    const int day = skip(&at, '-') ? digits(&at, 2) : -1;
    if (year < 0 || month < 1 || month > 12 || day < 1 || day > 31 ||
        !(skip(&at, 'T') || skip(&at, ' '))) {
        return -1;
    }
    const int hour = digits(&at, 2);
    const int minute = skip(&at, ':') ? digits(&at, 2) : -1;
    const int second = skip(&at, ':') ? digits(&at, 2) : -1;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) {
        return -1;
    }
    int ms = 0;
    if (skip(&at, '.') || skip(&at, ',')) {
        for (int scale = 100; isdigit((unsigned char)*at); at++, scale /= 10) {
            ms += (*at - '0') * scale;
        }
    }
    int offset = 0;
    if (!skip(&at, 'Z')) {
        const int sign = *at == '+' ? 1 : *at == '-' ? -1 : 0;
        at += sign != 0;
        const int hours = sign != 0 ? digits(&at, 2) : -1;
        if (hours < 0) {
            return -1;
        }
        skip(&at, ':');
        const int minutes = isdigit((unsigned char)*at) ? digits(&at, 2) : 0;
        if (minutes < 0) {
            return -1;
        }
        offset = sign * (hours * 60 + minutes) * 60;
    }
    if (*at != '\0') {
        return -1;
    }
    struct tm tm = {.tm_year = year - 1900, .tm_mon = month - 1, .tm_mday = day,
        .tm_hour = hour, .tm_min = minute, .tm_sec = second};
    const time_t seconds = timegm(&tm);
    if (tm.tm_mday != day && second != 60) {
        return -1; /* such as February 30 */
    }
    return ((int64_t)seconds - offset) * 1000 + ms;
}

char *format_token_count(int64_t n) {
    if (n >= 1000000000LL) {
        return format("%.1fB", (double)n / 1e9);
    }
    if (n >= 1000000LL) {
        return format("%.1fM", (double)n / 1e6);
    }
    if (n >= 1000LL) {
        return format("%.1fK", (double)n / 1e3);
    }
    return format("%lld", (long long)(n < 0 ? 0 : n));
}

/* Append word to the text of at most size bytes, after a space or a dot. */
static void add_word(char *out, size_t size, const char *word, char between) {
    const size_t used = strlen(out);
    if (used + 1 < size) {
        snprintf(out + used, size - used, "%.*s%s", used > 0, (char[]){between, '\0'}, word);
    }
}

/* "claude-opus-4-8-20261101" is "Opus 4.8". */
char *friendly_model_name(const char *id) {
    if (id == NULL || *id == '\0') {
        return strdup("Unknown");
    }
    const char *start = strncmp(id, "claude-", 7) == 0 ? id + 7 : id;
    size_t length = strlen(start);
    if (length > 9 && start[length - 9] == '-') {
        size_t i = length - 8;
        while (i < length && isdigit((unsigned char)start[i])) {
            i++;
        }
        if (i == length) {
            length -= 9;
        }
    }
    char out[128] = "", version[64] = "", word[64];
    for (size_t from = 0; from < length; ) {
        const char *dash = memchr(start + from, '-', length - from);
        const size_t end = dash != NULL ? (size_t)(dash - start) : length;
        snprintf(word, sizeof word, "%.*s", (int)(end - from), start + from);
        from = end + 1;
        if (*word == '\0') {
            continue;
        }
        if (isdigit((unsigned char)*word)) {
            add_word(version, sizeof version, word, '.');
            continue;
        }
        if (*version != '\0') {
            add_word(out, sizeof out, version, ' ');
            *version = '\0';
        }
        if (strcmp(word, "gpt") == 0) {
            strcpy(word, "GPT");
        } else if (strcmp(word, "deepseek") == 0) {
            strcpy(word, "DeepSeek");
        } else {
            *word = (char)toupper((unsigned char)*word);
        }
        add_word(out, sizeof out, word, ' ');
    }
    if (*version != '\0') {
        add_word(out, sizeof out, version, ' ');
    }
    return strdup(*out != '\0' ? out : "Unknown");
}

/* Whether the text names a number of hours or minutes, such as "5-hour",
 * "90 min" or "5h". */
static bool has_duration(const char *lower) {
    static const char *const units[] = {"hour", "h", "minutes", "minute", "mins", "min", "m"};
    for (const char *at = lower; *at != '\0'; at++) {
        if (!isdigit((unsigned char)*at)) {
            continue;
        }
        const char *unit = at + 1;
        while (isspace((unsigned char)*unit)) {
            unit++;
        }
        unit += *unit == '-';
        while (isspace((unsigned char)*unit)) {
            unit++;
        }
        for (size_t i = 0; i < TAM_ARRAY_LEN(units); i++) {
            const size_t n = strlen(units[i]);
            if (strncmp(unit, units[i], n) == 0 &&
                !isalnum((unsigned char)unit[n]) && unit[n] != '_') {
                return true;
            }
        }
    }
    return false;
}

char *window_title(const char *label, const char *explicit_title) {
    if (explicit_title != NULL && *explicit_title != '\0') {
        return strdup(explicit_title);
    }
    label = label != NULL ? label : "";
    OWNED char *lower = strdup(label);
    for (char *p = lower; p != NULL && *p != '\0'; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    if (lower == NULL) {
        return NULL;
    }
    if (strstr(lower, "month") != NULL) {
        return strdup("Monthly");
    }
    if (strstr(lower, "week") != NULL || strstr(lower, "7-day") != NULL ||
        strstr(lower, "seven") != NULL || strstr(lower, "30-day") != NULL) {
        return strdup("Weekly");
    }
    if (strstr(lower, "session") != NULL || has_duration(lower)) {
        return strdup("Session");
    }
    size_t end = strcspn(label, "(");
    while (end > 0 && isspace((unsigned char)label[end - 1])) {
        end--;
    }
    while (end > 0 && isspace((unsigned char)*label)) {
        label++;
        end--;
    }
    return end > 0 ? strndup(label, end) : strdup("Limit");
}

/* ms as local time written by strftime, or "". */
static char *local_text(int64_t ms, const char *how) {
    const time_t seconds = (time_t)(ms / 1000);
    struct tm tm;
    char text[32] = "";
    if (localtime_r(&seconds, &tm) != NULL) {
        strftime(text, sizeof text, how, &tm);
    }
    return strdup(text);
}

char *format_timestamp(const char *iso) {
    const int64_t ms = parse_iso_ms(iso);
    return ms < 0 ? strdup("") : local_text(ms, "%Y-%m-%d %H:%M");
}

char *date_text(int64_t ms) {
    return local_text(ms, "%Y-%m-%d");
}

char *reset_line(const char *reset_at, int64_t reset_ms, int64_t current_ms) {
    if (reset_at == NULL || *reset_at == '\0' || reset_ms <= current_ms) {
        return strdup("");
    }
    const long long total = (reset_ms - current_ms) / 60000;
    const long long days = total / 1440;
    const long long hours = (total % 1440) / 60;
    const long long minutes = MAX(1, total % 60);
    OWNED char *stamp = format_timestamp(reset_at);
    if (days > 0) {
        return format("Resets in %lldd %lldh %lldm at %s", days, hours, minutes, stamp);
    }
    if (hours > 0) {
        return format("Resets in %lldh %lldm at %s", hours, minutes, stamp);
    }
    return format("Resets in %lldm at %s", minutes, stamp);
}

char *format_money(double value, const char *currency) {
    if (!isfinite(value)) {
        value = 0.0;
    }
    char code[16];
    snprintf(code, sizeof code, "%s", currency != NULL && *currency != '\0' ? currency : "USD");
    for (char *p = code; *p != '\0'; p++) {
        *p = (char)toupper((unsigned char)*p);
    }
    if (strcmp(code, "USD") == 0) {
        return format("$%.2f", value);
    }
    if (strcmp(code, "EUR") == 0) {
        return format("\xe2\x82\xac%.2f", value);
    }
    if (strcmp(code, "GBP") == 0) {
        return format("\xc2\xa3%.2f", value);
    }
    return format("%s %.2f", code, value);
}

void day_label_and_tooltip(const struct provider *p, const struct day_row *day,
    bool is_today, char *short_out, size_t short_size, char **tip_out) {
    static const char *const names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    int year = 0, month = 0, mday = 0;
    OWNED char *label = NULL;
    const char *name = day->date;
    if (sscanf(day->date, "%d-%d-%d", &year, &month, &mday) == 3) {
        struct tm tm = {.tm_year = year - 1900, .tm_mon = month - 1,
            .tm_mday = mday, .tm_hour = 12, .tm_isdst = -1};
        if (mktime(&tm) != (time_t)-1 && tm.tm_mon == month - 1 && tm.tm_mday == mday) {
            name = names[tm.tm_wday];
            label = format("%s %d/%d", name, month, mday);
        }
    }
    snprintf(short_out, short_size, "%s", is_today ? "Today" : name);
    if (label == NULL) {
        label = strdup(day->date);
    }
    const long long n = day->count;
    if (!p->tokens_available) {
        *tip_out = is_today ?
            format("%s \xc2\xb7 %lld prompts \xc2\xb7 %lld sessions", label, n,
                (long long)p->today_sessions) :
            format("%s \xc2\xb7 %lld prompts", label, n);
        return;
    }
    OWNED char *tokens = format_token_count(day->count);
    *tip_out = is_today && p->has_prompt_stats ?
        format("%s \xc2\xb7 %s tokens \xc2\xb7 %lld prompts \xc2\xb7 %lld sessions",
            label, tokens, (long long)p->today_prompts, (long long)p->today_sessions) :
        format("%s \xc2\xb7 %s tokens", label, tokens);
}

void provider_free(struct provider *p) {
    if (p == NULL) {
        return;
    }
    for (size_t i = 0; i < p->limits.len; i++) {
        struct limit_window *w = TAM_VEC_GET(&p->limits, struct limit_window, i);
        free(w->title);
        free(w->reset_at);
    }
    for (size_t i = 0; i < p->models.len; i++) {
        free(TAM_VEC_GET(&p->models, struct model_row, i)->name);
    }
    tam_vec_free(&p->limits);
    tam_vec_free(&p->recent_days);
    tam_vec_free(&p->models);
    free(p->id);
    free(p->name);
    free(p->tier_label);
    free(p->usage_status);
    free(p->auth_help);
    free(p->limits_updated_at);
    free(p);
}

bool provider_has_data(const struct provider *p) {
    return p->total_prompts > 0 || p->total_sessions > 0 || p->active_days > 0 ||
        p->today_prompts > 0 || p->today_sessions > 0 ||
        p->limits.len > 0 || p->balance.present;
}

const struct limit_window *binding_window(const struct provider *p) {
    const struct limit_window *best = NULL;
    for (size_t i = 0; p != NULL && i < p->limits.len; i++) {
        const struct limit_window *w = TAM_VEC_GET(&p->limits, struct limit_window, i);
        if (best == NULL || w->percent > best->percent) {
            best = w;
        }
    }
    return best;
}

enum limit_period window_period(const char *label) {
    if (label == NULL || *label == '\0') {
        return LIMIT_PERIOD_OTHER;
    }
    OWNED char *lower = strdup(label);
    if (lower == NULL) {
        return LIMIT_PERIOD_OTHER;
    }
    for (char *p = lower; *p != '\0'; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    if (strstr(lower, "month") != NULL || strstr(lower, "billing") != NULL ||
        strstr(lower, "30-day") != NULL) {
        return LIMIT_PERIOD_MONTHLY;
    }
    if (strstr(lower, "week") != NULL || strstr(lower, "7-day") != NULL ||
        strstr(lower, "seven") != NULL) {
        return LIMIT_PERIOD_WEEKLY;
    }
    if (strstr(lower, "session") != NULL || strstr(lower, "daily") != NULL ||
        has_duration(lower)) {
        return LIMIT_PERIOD_SHORT;
    }
    return LIMIT_PERIOD_OTHER;
}

bool provider_remaining_pct(const struct provider *p, double *out_pct) {
    if (p == NULL || p->limits.len == 0) {
        return false;
    }
    enum limit_period best_period = LIMIT_PERIOD_OTHER;
    double lowest_remaining = 100.0;
    bool found = false;
    for (size_t i = 0; i < p->limits.len; i++) {
        const struct limit_window *w = TAM_VEC_GET(&p->limits, struct limit_window, i);
        if (!isfinite(w->percent)) {
            continue;
        }
        const double remaining = CLAMP(1.0 - w->percent, 0.0, 1.0) * 100.0;
        if (!found || w->period < best_period ||
            (w->period == best_period && remaining < lowest_remaining)) {
            best_period = w->period;
            lowest_remaining = remaining;
            found = true;
        }
    }
    if (!found) {
        return false;
    }
    if (out_pct != NULL) {
        *out_pct = lowest_remaining;
    }
    return true;
}

bool aggregate_remaining_pct(const tam_vec_t *providers, double *out_avg,
    size_t *out_count) {
    double sum = 0.0;
    size_t count = 0;
    for (size_t i = 0; providers != NULL && i < providers->len; i++) {
        const struct provider *p = *TAM_VEC_GET(providers, struct provider *, i);
        double pct = 0.0;
        if (provider_remaining_pct(p, &pct)) {
            sum += pct;
            count++;
        }
    }
    if (out_count != NULL) {
        *out_count = count;
    }
    if (count == 0) {
        return false;
    }
    if (out_avg != NULL) {
        *out_avg = sum / (double)count;
    }
    return true;
}

static int lerp_channel(int a, int b, double t) {
    return (int)llround((double)a + (double)(b - a) * CLAMP(t, 0.0, 1.0));
}

void remaining_color_hex(double avg_pct, char out[8]) {
    const double pct = CLAMP(isfinite(avg_pct) ? avg_pct : 0.0, 0.0, 100.0);
    int r, g, b;
    if (pct >= 60.0) {
        r = 0x00; g = 0xe6; b = 0x76;
    } else if (pct >= 20.0) {
        const double t = (60.0 - pct) / 40.0;
        r = lerp_channel(0x00, 0xff, t);
        g = lerp_channel(0xe6, 0xd6, t);
        b = lerp_channel(0x76, 0x00, t);
    } else {
        const double t = (20.0 - pct) / 20.0;
        r = lerp_channel(0xff, 0xff, t);
        g = lerp_channel(0xd6, 0x2a, t);
        b = lerp_channel(0x00, 0x2a, t);
    }
    snprintf(out, 8, "#%02x%02x%02x", r, g, b);
}

bool provider_balance_alarming(const struct provider *p) {
    return p != NULL && p->balance.present && p->balance.funded > 0.0 &&
        p->balance.remaining / p->balance.funded <= 0.1;
}

bool provider_alarming(const struct provider *p) {
    const struct limit_window *w = binding_window(p);
    return (w != NULL && w->percent >= 0.9) || provider_balance_alarming(p);
}

static int compare_models(const void *a, const void *b) {
    const struct model_row *first = a, *second = b;
    if (first->total != second->total) {
        return second->total > first->total ? 1 : -1;
    }
    return strcmp(first->name, second->name);
}

/* Limits and balance stay per account and are never merged across devices. */
static void read_limits(struct provider *p, tam_jtree *record, int64_t current_ms) {
    tam_jtree *limits = tam_jtree_object_get(record, "limits");
    const size_t n = tam_jtree_is_type(limits, TAM_JTREE_ARRAY) ?
        tam_jtree_array_length(limits) : 0;
    for (size_t i = 0; i < n; i++) {
        tam_jtree *entry = tam_jtree_array_get_idx(limits, i);
        const double percent = tam_jtree_num(entry, "percent", -1.0);
        const char *resets = tam_jtree_str(entry, "resetsAt", "");
        const int64_t ms = parse_iso_ms(resets);
        if ((ms > 0 && ms <= current_ms) || (p->limits_stale && ms <= current_ms) ||
            !(percent >= 0.0)) {
            continue;
        }
        const char *label = tam_jtree_str(entry, "label", "");
        const struct limit_window w = {
            .title = window_title(label, tam_jtree_str(entry, "title", "")),
            .percent = percent,
            .reset_at = strdup(resets),
            .reset_ms = ms,
            .period = window_period(label),
        };
        tam_vec_push(&p->limits, &w);
    }
    /* Shortest time-out first, preserving collector order within the same period. */
    for (size_t i = 1; i < p->limits.len; i++) {
        struct limit_window key = *TAM_VEC_GET(&p->limits, struct limit_window, i);
        size_t j = i;
        while (j > 0 && TAM_VEC_GET(&p->limits, struct limit_window, j - 1)->period > key.period) {
            *TAM_VEC_GET(&p->limits, struct limit_window, j) =
                *TAM_VEC_GET(&p->limits, struct limit_window, j - 1);
            j--;
        }
        *TAM_VEC_GET(&p->limits, struct limit_window, j) = key;
    }
    tam_jtree *balance = tam_jtree_object_get(record, "balance");
    const double remaining = tam_jtree_num(balance, "remaining", -1.0);
    if (tam_jtree_is_type(balance, TAM_JTREE_OBJECT) && isfinite(remaining) &&
        remaining >= 0.0) {
        const double funded = tam_jtree_num(balance, "funded", 0.0);
        const double spent = tam_jtree_num(balance, "spent", 0.0);
        p->balance.present = true;
        p->balance.remaining = remaining;
        p->balance.funded = funded > 0.0 ? funded : 0.0;
        p->balance.spent = spent > 0.0 ? spent : 0.0;
        p->balance.estimated = json_flag(balance, "estimated", false);
        snprintf(p->balance.currency, sizeof p->balance.currency, "%s",
            tam_jtree_str(balance, "currency", "USD"));
    }
}

struct provider *provider_build(tam_jtree *record, tam_jtree *synced,
    int synced_devices, int64_t current_ms) {
    const char *id = tam_jtree_str(record, "id", "");
    struct provider *p = *id != '\0' ? calloc(1, sizeof *p) : NULL;
    if (p == NULL) {
        return NULL;
    }
    p->id = strdup(id);
    const char *name = tam_jtree_str(record, "name", "");
    if (*name == '\0' && synced != NULL) {
        name = tam_jtree_str(synced, "providerName", "");
    }
    p->name = strdup(*name != '\0' ? name : id);
    p->tier_label = strdup(tam_jtree_str(record, "tierLabel", ""));
    p->usage_status = strdup(tam_jtree_str(record, "usageStatusText", ""));
    p->auth_help = strdup(tam_jtree_str(record, "authHelpText", ""));
    p->limits_stale = json_flag(record, "limitsStale", false);
    p->limits_updated_at = strdup(tam_jtree_str(record, "limitsUpdatedAt", ""));
    p->limits = TAM_VEC_INIT(struct limit_window);
    p->recent_days = TAM_VEC_INIT(struct day_row);
    p->models = TAM_VEC_INIT(struct model_row);
    read_limits(p, record, current_ms);

    tam_jtree *from = synced != NULL ? synced : record;
    p->sync_enabled = synced != NULL;
    p->sync_device_count = synced != NULL ? synced_devices : 0;
    p->has_prompt_stats = json_flag(from, "hasPromptStats", true);
    p->tokens_available = json_flag(from, "tokensAvailable", true);
    p->today_prompts = json_i64(from, "todayPrompts");
    p->today_sessions = json_i64(from, "todaySessions");
    p->total_prompts = json_i64(from, "totalPrompts");
    p->total_sessions = json_i64(from, "totalSessions");
    p->active_days = json_i64(from, "activeDays");

    tam_jtree *days = tam_jtree_object_get(from, "recentDays");
    const size_t n = tam_jtree_is_type(days, TAM_JTREE_ARRAY) ?
        tam_jtree_array_length(days) : 0;
    for (size_t i = 0; i < n; i++) {
        tam_jtree *day = tam_jtree_array_get_idx(days, i);
        struct day_row row = {.count = json_i64(day, "messageCount")};
        snprintf(row.date, sizeof row.date, "%s", tam_jtree_str(day, "date", ""));
        tam_vec_push(&p->recent_days, &row);
    }

    tam_jtree *usage = tam_jtree_object_get(from, "modelUsage");
    if (tam_jtree_is_type(usage, TAM_JTREE_OBJECT)) {
        tam_jtree_object_foreach(usage, model, bucket) {
            if (!tam_jtree_is_type(bucket, TAM_JTREE_OBJECT)) {
                continue;
            }
            struct model_row row = {
                .name = friendly_model_name(model),
                .input = json_i64(bucket, "inputTokens"),
                .output = json_i64(bucket, "outputTokens"),
                .cache_read = json_i64(bucket, "cacheReadInputTokens"),
                .cache_write = json_i64(bucket, "cacheCreationInputTokens"),
            };
            row.total = row.input + row.output + row.cache_read + row.cache_write;
            tam_vec_push(&p->models, &row);
        }
        if (p->models.len > 0) {
            qsort(p->models.data, p->models.len, p->models.elem_size, compare_models);
        }
        while (p->models.len > MAX_MODEL_ROWS) {
            struct model_row row;
            tam_vec_pop(&p->models, &row);
            free(row.name);
        }
    }
    return p;
}

static void record_free(struct local_record *r) {
    free(r->id);
    tam_jtree_put(r->doc);
    free(r);
}

void records_free(tam_vec_t *records) {
    for (size_t i = 0; i < records->len; i++) {
        record_free(*TAM_VEC_GET(records, struct local_record *, i));
    }
    tam_vec_free(records);
}

static int compare_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* A file that did not change, or cannot be read just now, keeps its record. */
bool records_rescan(tam_vec_t *records, const char *dir) {
    tam_vec_t names = TAM_VEC_INIT(char *);
    DIR *folder = dir != NULL ? opendir(dir) : NULL;
    for (struct dirent *e; folder != NULL && (e = readdir(folder)) != NULL; ) {
        const size_t n = strlen(e->d_name);
        if (e->d_name[0] != '.' && n > 5 && strcmp(e->d_name + n - 5, ".json") == 0) {
            TAM_VEC_PUSH(&names, char *, strndup(e->d_name, n - 5));
        }
    }
    if (folder != NULL) {
        closedir(folder);
    }
    if (names.len > 0) {
        qsort(names.data, names.len, names.elem_size, compare_names);
    }

    bool changed = false;
    tam_vec_t next = TAM_VEC_INIT(struct local_record *);
    for (size_t i = 0; i < names.len; i++) {
        char *id = *TAM_VEC_GET(&names, char *, i);
        struct local_record **slot = NULL;
        for (size_t j = 0; j < records->len; j++) {
            struct local_record **r = TAM_VEC_GET(records, struct local_record *, j);
            if (*r != NULL && strcmp((*r)->id, id) == 0) {
                slot = r;
                break;
            }
        }
        OWNED char *path = format("%s/%s.json", dir, id);
        struct stat stamp = slot != NULL ? (*slot)->stamp : (struct stat){0};
        tam_jtree *doc = path == NULL ? NULL :
            tam_jtree_read_file(path, AGENTS_JSON_LIMIT, TAM_JTREE_OBJECT, &stamp);
        struct stat now;
        if (doc != NULL) {
            struct local_record *r = calloc(1, sizeof *r);
            if (r != NULL) {
                *r = (struct local_record){strdup(id), stamp, doc};
                TAM_VEC_PUSH(&next, struct local_record *, r);
                changed = true;
            }
        } else if (slot != NULL) {
            if (path != NULL && stat(path, &now) == 0 &&
                tam_fs_unchanged(&now, &(*slot)->stamp)) {
                TAM_VEC_PUSH(&next, struct local_record *, *slot);
                *slot = NULL;
            } else {
                changed = true;
            }
        }
        free(id);
    }
    tam_vec_free(&names);
    changed = changed || next.len != records->len;
    for (size_t i = 0; i < records->len; i++) {
        struct local_record *r = *TAM_VEC_GET(records, struct local_record *, i);
        if (r != NULL) {
            record_free(r);
        }
    }
    tam_vec_free(records);
    *records = next;
    return changed;
}
