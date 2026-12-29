/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "calendar.h"
#include "forecast-io.h"
#include "text.h"

#include <inttypes.h>
#include <langinfo.h>
#include <stdio.h>
#include <unistd.h>

#include <tam_uni.h>

enum { CACHE_LIMIT = 4 * 1024 * 1024 };

const char *const calendar_weekdays[7] = {
    "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"
};

static const char *const months[] = {
    "January", "February", "March", "April", "May", "June",
    "July", "August", "September", "October", "November", "December"
};

tam_jtree *calendar_member(tam_jtree *object, const char *name) {
    tam_jtree *value = NULL;
    tam_jtree_object_get_ex(object, name, &value);
    return value;
}

const char *calendar_string(tam_jtree *object, const char *name,
    const char *fallback) {
    tam_jtree *value = calendar_member(object, name);
    if (!tam_jtree_is_type(value, TAM_JTREE_STRING) ||
        (size_t)tam_jtree_get_string_len(value) > 4096) {
        return fallback;
    }
    const char *text = tam_jtree_get_string(value);
    return strlen(text) == (size_t)tam_jtree_get_string_len(value) ? text : fallback;
}

size_t calendar_count(tam_jtree *events) {
    return tam_jtree_is_type(events, TAM_JTREE_ARRAY) ?
        MIN(tam_jtree_array_length(events), (size_t)5000) : 0;
}

static bool digit(char c) {
    return c >= '0' && c <= '9';
}

static bool space(char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

bool calendar_day(const char *key, tam_date_t *date) {
    if (key == NULL || strlen(key) != 10 || key[4] != '-' || key[7] != '-') {
        return false;
    }
    for (int i = 0; i < 10; i++) {
        if (i != 4 && i != 7 && !digit(key[i])) {
            return false;
        }
    }
    const tam_date_t read = {atoi(key), atoi(key + 5), atoi(key + 8)};
    if (read.year < 1 || !tam_date_valid(read)) {
        return false;
    }
    if (date != NULL) {
        *date = read;
    }
    return true;
}

void calendar_key(tam_date_t date, char key[11]) {
    snprintf(key, 11, "%04u-%02u-%02u", (unsigned)date.year % 10000u,
        (unsigned)date.month % 100u, (unsigned)date.day % 100u);
}

const char *calendar_month_name(int month) {
    return month >= 1 && month <= 12 ? months[month - 1] : "";
}

/* 0 is Sunday. */
static int weekday(tam_date_t date) {
    const int day = tam_date_weekday(date);
    return day < 0 ? 0 : day;
}

void calendar_long_date(tam_date_t date, bool year, char *text, size_t size) {
    const int n = snprintf(text, size, "%s, %s %d",
        calendar_weekdays[(weekday(date) + 6) % 7],
        calendar_month_name(date.month), date.day);
    if (year && n > 0 && (size_t)n < size) {
        snprintf(text + n, size - (size_t)n, ", %04d", (int)date.year);
    }
}

/* The week that holds the date's Thursday, counted in that Thursday's year. */
int calendar_iso_week(tam_date_t date) {
    tam_date_t thursday;
    if (tam_date_add_days(date, 3 - (weekday(date) + 6) % 7, &thursday) != 0) {
        return 0;
    }
    const int day = tam_date_day_of_year(thursday);
    return day < 1 ? 0 : (day - 1) / 7 + 1;
}

bool calendar_event_on_day(tam_jtree *event, const char *day) {
    const char *start = calendar_string(event, "dateKey", "");
    const char *end = calendar_string(event, "endDateKey", start);
    return calendar_day(start, NULL) && calendar_day(end, NULL) &&
        strcmp(start, day) <= 0 && strcmp(day, end) <= 0;
}

/* A copy without the spaces around it. */
static char *stripped(const char *text) {
    text = text != NULL ? text : "";
    while (space(*text)) {
        text++;
    }
    size_t n = strlen(text);
    while (n > 0 && space(text[n - 1])) {
        n--;
    }
    return strndup(text, n);
}

int calendar_week_start(tam_jtree *entry) {
    tam_jtree *field = calendar_member(entry, "weekStartDay");
    if (tam_jtree_is_type(field, TAM_JTREE_INT)) {
        const int day = tam_jtree_get_int(field) % 7;
        return (day + 7) % 7;
    }
    OWNED char *name = stripped(calendar_string(entry, "weekStartDay", ""));
    if (name != NULL) {
        for (char *p = name; *p != '\0'; p++) {
            if (*p >= 'A' && *p <= 'Z') {
                *p = (char)(*p - 'A' + 'a');
            }
        }
        for (int i = 0; i < 7; i++) {
            const char *day = calendar_weekdays[(i + 6) % 7];
            if (strcasecmp(name, day) == 0 ||
                (strlen(name) == 3 && strncasecmp(name, day, 3) == 0)) {
                return i;
            }
        }
        char *end;
        const long number = strtol(name, &end, 10);
        if (end != name) {
            return (int)((number % 7 + 7) % 7);
        }
    }
#ifdef __GLIBC__
    const unsigned char *first = (const unsigned char *)nl_langinfo(_NL_TIME_FIRST_WEEKDAY);
    const uintptr_t origin = (uintptr_t)nl_langinfo(_NL_TIME_WEEK_1STDAY);
    if (first != NULL && *first >= 1 && *first <= 7 &&
        (origin == 19971130 || origin == 19971201)) {
        return (*first - 1 + (origin == 19971201)) % 7;
    }
#endif
    return 1;
}

static char *setting_text(tam_jtree *value) {
    if (value == NULL || tam_jtree_is_type(value, TAM_JTREE_NULL)) {
        return strdup("");
    }
    if (tam_jtree_is_type(value, TAM_JTREE_INT)) {
        return format("%" PRId64, tam_jtree_get_int64(value));
    }
    return stripped(tam_jtree_is_type(value, TAM_JTREE_STRING) ?
        tam_jtree_get_string(value) : "?");
}

static bool all_digits(const char *s, size_t max) {
    const size_t n = s != NULL ? strlen(s) : 0;
    if (n < 1 || n > max) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (!digit(s[i])) {
            return false;
        }
    }
    return true;
}

int calendar_birth_year(tam_jtree *value, int current_year) {
    OWNED char *text = setting_text(value);
    if (!all_digits(text, 4) || strlen(text) != 4) {
        return 0;
    }
    const int year = atoi(text);
    return year <= current_year && year >= current_year - 120 ? year : 0;
}

int calendar_life_expectancy(tam_jtree *value) {
    OWNED char *text = setting_text(value);
    if (!all_digits(text, 3)) {
        return 90;
    }
    const int years = atoi(text);
    return years >= 1 && years <= 150 ? years : 90;
}

double calendar_year_progress(int year, int month, int day) {
    const tam_date_t date = {year, month, day};
    if (year < 1 || !tam_date_valid(date)) {
        return 0;
    }
    return (double)(tam_date_day_of_year(date) - 1) / (tam_is_leap_year(year) ? 366 : 365);
}

double calendar_life_progress(int age, int expectancy) {
    if (age <= 0 || expectancy < 1) {
        return 0;
    }
    return MIN(1.0, (double)age / expectancy);
}

bool calendar_journal_args(const char *day, bool quick, const char *argv[4]) {
    if (!calendar_day(day, NULL)) {
        return false;
    }
    argv[0] = quick ? "add" : "write";
    argv[1] = "--date";
    argv[2] = day;
    argv[3] = NULL;
    return true;
}

bool calendar_meeting_url_ok(const char *url) {
    if (url == NULL || strlen(url) > 2048 ||
        (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0)) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)url; *p != '\0'; p++) {
        if (*p <= ' ' || *p == 127 || strchr("\"'<>\\`", *p) != NULL) {
            return false;
        }
    }
    return true;
}

bool calendar_time_ok(const char *t) {
    return t != NULL && strlen(t) == 5 && digit(t[0]) && digit(t[1]) &&
        t[2] == ':' && digit(t[3]) && digit(t[4]) &&
        atoi(t) <= 23 && atoi(t + 3) <= 59;
}

char *calendar_markdown(tam_jtree *events, const char *day, const char *account) {
    tam_date_t date;
    if (!calendar_day(day, &date)) {
        return NULL;
    }
    char title[64];
    calendar_long_date(date, true, title, sizeof title);
    tam_str_t md = tam_str_new("### ");
    md = tam_str_cat_printf(md, "%s\n\n", title);
    bool any = false;
    for (size_t i = 0; i < calendar_count(events); i++) {
        tam_jtree *ev = tam_jtree_array_get_idx(events, i);
        if (!calendar_event_on_day(ev, day) ||
            (account != NULL && strcmp(account, calendar_string(ev, "account", "")) != 0)) {
            continue;
        }
        const char *time_text = calendar_string(ev, "timeStr", "");
        if (*time_text == '\0') {
            time_text = tam_jtree_get_boolean(calendar_member(ev, "allDay")) ? "All Day" : "";
        }
        const char *summary = calendar_string(ev, "summary", "");
        const char *url = calendar_string(ev, "meetingUrl", "");
        const char *location = calendar_string(ev, "location", "");
        md = tam_str_cat_printf(md, "- **%s**: %s", time_text,
            *summary != '\0' ? summary : "Event");
        if (*url != '\0') {
            md = tam_str_cat_printf(md, " ([Join](%s))", url);
        }
        if (*location != '\0' && strcmp(location, url) != 0) {
            md = tam_str_cat_printf(md, " \u2014 %s", location);
        }
        md = tam_str_cat(md, "\n");
        any = true;
    }
    if (!any) {
        md = tam_str_cat(md, "_No events scheduled._\n");
    }
    char *copy = md != NULL ? strdup(md) : NULL;
    tam_str_free(md);
    return copy;
}

/* Valid UTF-8 of at most limit characters. */
static bool text_fits(const char *text, size_t limit) {
    if (!tam_utf8_valid(text, strlen(text))) {
        return false;
    }
    size_t characters = 0;
    for (; *text != '\0'; text++) {
        characters += ((unsigned char)*text & 0xc0) != 0x80;
    }
    return characters <= limit;
}

void calendar_words_free(char *argv[CALENDAR_ADD_WORDS]) {
    for (int i = 0; i < CALENDAR_ADD_WORDS; i++) {
        free(argv[i]);
        argv[i] = NULL;
    }
}

bool calendar_add_args(const char *day, const char *title, bool all_day,
    const char *start, const char *end, const char *location,
    char *argv[CALENDAR_ADD_WORDS]) {
    memset(argv, 0, CALENDAR_ADD_WORDS * sizeof *argv);
    if (!calendar_day(day, NULL) || title == NULL) {
        return false;
    }
    OWNED char *summary = stripped(title);
    OWNED char *place = stripped(location);
    if (summary == NULL || place == NULL || *summary == '\0' ||
        !text_fits(summary, 512) || !text_fits(place, 2048)) {
        return false;
    }
    if (!all_day) {
        start = start != NULL && *start != '\0' ? start : "09:00";
        end = end != NULL && *end != '\0' ? end : "10:00";
        if (!calendar_time_ok(start) || !calendar_time_ok(end)) {
            return false;
        }
    }
    int n = 0;
    argv[n++] = strdup("add");
    argv[n++] = format("--date=%s", day);
    /* The = form keeps a title that starts with a dash from reading as an option. */
    argv[n++] = format("--summary=%s", summary);
    if (all_day) {
        argv[n++] = strdup("--all-day");
    } else {
        argv[n++] = format("--start-time=%s", start);
        argv[n++] = format("--end-time=%s", end);
    }
    if (*place != '\0') {
        argv[n++] = format("--location=%s", place);
    }
    for (int i = 0; i < n; i++) {
        if (argv[i] == NULL) {
            calendar_words_free(argv);
            return false;
        }
    }
    return true;
}

/* The path with "//", "." and ".." worked out, or NULL. */
static char *plain_path(const char *path) {
    char *out = malloc(strlen(path) + 2);
    if (out == NULL) {
        return NULL;
    }
    size_t n = 0;
    while (*path != '\0') {
        while (*path == '/') {
            path++;
        }
        const size_t part = strcspn(path, "/");
        if (part == 2 && path[0] == '.' && path[1] == '.') {
            while (n > 0 && out[--n] != '/') {
            }
        } else if (part > 0 && !(part == 1 && path[0] == '.')) {
            out[n++] = '/';
            memcpy(out + n, path, part);
            n += part;
        }
        path += part;
    }
    out[n] = '\0';
    return out;
}

bool calendar_same_path(const char *a, const char *b) {
    if (a == NULL || b == NULL || *a != '/' || *b != '/') {
        return false;
    }
    OWNED char *first = plain_path(a);
    OWNED char *second = plain_path(b);
    return first != NULL && second != NULL && strcmp(first, second) == 0;
}

tam_jtree *calendar_read_cache(const char *dir) {
    const int folder = forecast_cache_open(dir);
    if (folder < 0) {
        return NULL;
    }
    tam_jtree *doc = forecast_cache_read(folder, "events.json", CACHE_LIMIT, true);
    close(folder);
    if (!tam_jtree_is_type(calendar_member(doc, "events"), TAM_JTREE_ARRAY)) {
        tam_jtree_put(doc);
        doc = NULL;
    }
    return doc;
}
