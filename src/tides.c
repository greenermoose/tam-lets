/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fred.tides: the next highs and lows and a 24-hour curve that the pointer
 * and keyboard can scrub. A place near a NOAA tide station shows NOAA's
 * predictions for it; elsewhere the sea level comes from the Open-Meteo
 * Marine model, which cannot follow a tide up a river. It keeps the location
 * file, units and cache it had inside tam-dock.
 *
 * At rest nothing runs. One timer waits for the next request, another for the
 * next minute to refresh the bar, and the kernel reports a changed location
 * file. */
#include "applet.h"
#include "forecast-io.h"
#include "text.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define TIDES_ID "fred.tides"
#define WEATHER_ID "fred.weather"
#define CACHE_FILE "tides-cache.json"
#define WEATHER_CACHE "weather-cache.json"
#define WAVE "\xf3\xb0\x9e\x8d" /* U+F078D, nf-md-waves */
#define BAR_GAP "\xe2\x80\x8a"  /* U+200A, hair space */
#define TIDE_RISING  "\xe2\x96\x82" BAR_GAP "\xe2\x96\x85" BAR_GAP "\xe2\x96\x88" /* ▂ ▅ █ */
#define TIDE_HIGH    "\xe2\x96\x85" BAR_GAP "\xe2\x96\x88" BAR_GAP "\xe2\x96\x85" /* ▅ █ ▅ */
#define TIDE_FALLING "\xe2\x96\x88" BAR_GAP "\xe2\x96\x85" BAR_GAP "\xe2\x96\x82" /* █ ▅ ▂ */
#define TIDE_LOW     "\xe2\x96\x85" BAR_GAP "\xe2\x96\x82" BAR_GAP "\xe2\x96\x85" /* ▅ ▂ ▅ */
#define M_TO_FT 3.280839895
#define STATION_KM 25.0 /* farther than this, a station is not the place */
enum { REPORT_LIMIT = 256 * 1024, SEARCH_LIMIT = 64 * 1024, CACHE_LIMIT = 320 * 1024, WEATHER_LIMIT = 1024 * 1024,
    STATIONS_LIMIT = 4 * 1024 * 1024, STATION_COUNT = 10000, TEXT_LIMIT = 256, SAMPLE_LIMIT = 400, EVENT_LIMIT = 128 };
enum { HOUR = 3600, REFRESH = 3 * HOUR, STALE = 6 * HOUR, BEFORE = 6 * HOUR,
    SPAN = 24 * HOUR, STEP = 15 * 60 };
enum request { REPORT, STATIONS, SEARCH, NOTICE, REQUEST_COUNT };
/* Unknown until the station list has been matched against the place. */
enum source { SOURCE_UNKNOWN, SOURCE_MODEL, SOURCE_NOAA };

struct place {
    char *name, *region;
    double lat, lon;
    bool feet, set;
};

struct tide {
    int64_t t;
    double h;
    bool high;
};

struct panel {
    bool editing, scrubbing;
    int64_t scrub;
    atom_widget *title, *readout, *canvas, *day, *rows, *status, *origin, *units, *edit;
    atom_widget *editor, *entry, *choices, *editor_status;
};

static tam_exec_proc_t *jobs[REQUEST_COUNT];
static struct panel *page;
static struct place place, choices[5];
static bool own_place;
static char *query, *tides_path, *weather_path, *native_cache, *weather_cache;
static tam_watch_t *watcher;
static enum source source;
static char *station_id, *station_name;
static tam_jtree *report;
static int64_t stamp; /* ms since the epoch */
static int64_t start; /* the first sample, seconds since the epoch */
static size_t samples;
static double heights[SAMPLE_LIMIT];
static struct tide events[EVENT_LIMIT];
static size_t event_count;
static int64_t due; /* monotonic ms of the next request, or 0 */
static int due_timer, minute_timer;
static int turn_fd = -1; /* fires at the next wall-clock minute to refresh the bar */
static const char *last_icon;
static char *last_text;
static unsigned retries;
static bool offline, failed;
static void render_panel(void);
static void reload_location(void);
static void tick(void);

/* The model. Times are seconds since the epoch; heights are metres. */

/* Open-Meteo gives wall-clock times at the place; utc_offset_seconds turns
 * them into instants, so a place in another zone lines up with now. */
static bool sample_time(const char *text, double offset, int64_t *out)
{
    int y, mo, d, h, mi, used = 0;
    if (strlen(text) != 16 ||
        sscanf(text, "%4d-%2d-%2dT%2d:%2d%n", &y, &mo, &d, &h, &mi, &used) != 5 || used != 16)
        return false;
    tam_instant_t utc;
    if (tam_datetime_to_instant((tam_datetime_t){
        .year = y, .month = mo, .day = d, .hour = h, .minute = mi}, &utc) != 0)
        return false;
    *out = utc.sec - (int64_t)offset;
    return true;
}

/* Read a payload into a start time and hourly heights. Missing heights are
 * NAN; inland places have no heights at all. */
static bool load_samples(tam_jtree *payload, int64_t *first, double *out, size_t *n)
{
    tam_jtree *hourly = key(payload, "hourly");
    tam_jtree *times = key(hourly, "time"), *levels = key(hourly, "sea_level_height_msl");
    double offset = number(key(payload, "utc_offset_seconds"));
    size_t length = count(times, SAMPLE_LIMIT + 1);
    if (!isfinite(offset) || fabs(offset) > 86400 || length < 3 || length > SAMPLE_LIMIT ||
        count(levels, SAMPLE_LIMIT + 1) != length)
        return false;
    int64_t t0 = 0;
    for (size_t i = 0; i < length; i++) {
        int64_t t;
        if (!sample_time(str(at(times, i)), offset, &t))
            return false;
        if (i == 0)
            t0 = t;
        else if (t != t0 + (int64_t)i * HOUR)
            return false;
        tam_jtree *level = at(levels, i);
        double h = level ? number(level) : NAN;
        if (out)
            out[i] = isfinite(h) && fabs(h) <= 100 ? h : NAN;
    }
    *first = t0;
    *n = length;
    return true;
}

/* A NOAA hi/lo answer, asked for in GMT and metres: turning points in order. */
static bool load_turns(tam_jtree *payload, struct tide *out, size_t *n)
{
    tam_jtree *list = key(payload, "predictions");
    size_t length = count(list, EVENT_LIMIT + 1);
    if (length < 2 || length > EVENT_LIMIT)
        return false;
    int64_t last = INT64_MIN;
    for (size_t i = 0; i < length; i++) {
        tam_jtree *item = at(list, i);
        const char *text = str(key(item, "t")), *type = str(key(item, "type"));
        double h = number(key(item, "v"));
        char iso[17];
        int64_t t;
        if (strlen(text) != 16 || text[10] != ' ')
            return false;
        memcpy(iso, text, sizeof(iso));
        iso[10] = 'T';
        if (!sample_time(iso, 0, &t) || t <= last || !isfinite(h) || fabs(h) > 100 ||
            (*type != 'H' && *type != 'L'))
            return false;
        last = t;
        if (out)
            out[i] = (struct tide){t, h, *type == 'H'};
    }
    *n = length;
    return true;
}

static bool valid_payload(tam_jtree *payload)
{
    int64_t first;
    size_t n;
    if (!payload || tam_jtree_get_boolean(key(payload, "error")))
        return false;
    return source == SOURCE_NOAA ? load_turns(payload, NULL, &n) :
        load_samples(payload, &first, NULL, &n);
}

/* Local extrema of the hourly series, each refined by a parabola through
 * its neighbours for minute-level times. */
static void find_events(void)
{
    event_count = 0;
    for (size_t i = 1; i + 1 < samples && event_count < EVENT_LIMIT; i++) {
        double a = heights[i - 1], b = heights[i], c = heights[i + 1];
        if (!isfinite(a) || !isfinite(b) || !isfinite(c))
            continue;
        bool high = b > a && b >= c, low = b < a && b <= c;
        if (!high && !low)
            continue;
        double denom = a - 2 * b + c;
        double shift = denom == 0 ? 0 : CLAMP((a - c) / (2 * denom), -1, 1);
        events[event_count++] = (struct tide){
            start + (int64_t)i * HOUR + (int64_t)lround(shift * HOUR),
            b - (a - c) * shift / 4, high};
    }
}

static void apply_report(tam_jtree *payload, int64_t when)
{
    int64_t first = 0;
    size_t n = 0;
    if (source == SOURCE_NOAA ? !load_turns(payload, events, &event_count) :
        !load_samples(payload, &first, heights, &n))
        return;
    tam_jtree_put(report);
    report = tam_jtree_get(payload);
    stamp = when;
    start = first;
    samples = n;
    if (source != SOURCE_NOAA)
        find_events();
}

static void clear_report(void)
{
    CLEAR(&report, tam_jtree_put);
    stamp = start = 0;
    samples = event_count = 0;
}

static bool has_heights(void)
{
    if (source == SOURCE_NOAA)
        return event_count > 1;
    for (size_t i = 0; i < samples; i++)
        if (isfinite(heights[i])) return true;
    return false;
}

/* Between two predicted turning points the tide follows half a cosine. */
static double between_turns(double t)
{
    for (size_t i = 0; i + 1 < event_count; i++) {
        if (t < (double)events[i].t || t > (double)events[i + 1].t) continue;
        double f = (t - (double)events[i].t) / (double)(events[i + 1].t - events[i].t);
        return events[i].h + (events[i + 1].h - events[i].h) * (1 - cos(M_PI * f)) / 2;
    }
    return NAN;
}

/* Sea level on the curve: a Catmull-Rom spline through the model's samples. */
static double smooth_at(double t)
{
    if (source == SOURCE_NOAA) return between_turns(t);
    if (samples < 2) return NAN;
    double pos = (t - (double)start) / HOUR;
    if (pos < 0 || pos > (double)samples - 1) return NAN;
    size_t i = (size_t)pos;
    if (i >= samples - 1) i = samples - 2;
    double f = pos - (double)i;
    double p1 = heights[i], p2 = heights[i + 1];
    double p0 = i > 0 ? heights[i - 1] : p1, p3 = i + 2 < samples ? heights[i + 2] : p2;
    return 0.5 * (2 * p1 + (-p0 + p2) * f + (2 * p0 - 5 * p1 + 4 * p2 - p3) * f * f +
        (-p0 + 3 * p1 - 3 * p2 + p3) * f * f * f);
}

/* Sea level at an instant. The stock widget interpolated linearly here
 * and along the spline on its curve, so its readout and curve could
 * disagree by a tenth; both use the spline now. */
static double height_at(int64_t t)
{
    return smooth_at((double)t);
}

static size_t upcoming(int64_t now, const struct tide **out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i < event_count && n < max; i++)
        if (events[i].t > now) out[n++] = &events[i];
    return n;
}

static struct tm local_time(int64_t t)
{
    struct tm local = {0};
    const time_t when = (time_t)t;
    localtime_r(&when, &local);
    return local;
}

static int local_day_offset(int64_t t, int days)
{
    const struct tm local = local_time(t);
    tam_date_t day = {local.tm_year + 1900, local.tm_mon + 1, local.tm_mday};
    if (tam_date_add_days(day, days, &day) != 0) return 0;
    return (int)day.year * 10000 + day.month * 100 + day.day;
}

static int local_day(int64_t t)
{
    return local_day_offset(t, 0);
}

static double today_range(int64_t now)
{
    int today = local_day(now);
    double high = -INFINITY, low = INFINITY;
    for (size_t i = 0; i < event_count; i++) {
        if (local_day(events[i].t) != today) continue;
        if (events[i].high) high = fmax(high, events[i].h);
        else low = fmin(low, events[i].h);
    }
    return isfinite(high) && isfinite(low) ? high - low : NAN;
}

/* Four tides for the cards: today's, or tomorrow's once today's last tide
 * has passed, topped up with the ones that follow. */
static size_t four_tides(int64_t now, const struct tide *out[4], bool *tomorrow)
{
    int today = local_day(now), next_day = local_day_offset(now, 1);
    bool remaining = false, any_tomorrow = false;
    for (size_t i = 0; i < event_count; i++) {
        int day = local_day(events[i].t);
        remaining |= day == today && events[i].t > now;
        any_tomorrow |= day == next_day;
    }
    *tomorrow = !remaining && any_tomorrow;
    int wanted = *tomorrow ? next_day : today;
    size_t n = 0;
    int64_t last = now;
    for (size_t i = 0; i < event_count && n < 4; i++)
        if (local_day(events[i].t) == wanted) {
            out[n++] = &events[i];
            last = events[i].t;
        }
    for (size_t i = 0; i < event_count && n < 4; i++)
        if (events[i].t > last) out[n++] = &events[i];
    return n;
}

/* The highest high and lowest low in the chart window, or the curve's
 * extremes when the window holds no turning point. */
static void chart_extrema(int64_t from, int64_t to, double *high, double *low)
{
    *high = -INFINITY;
    *low = INFINITY;
    for (size_t i = 0; i < event_count; i++) {
        if (events[i].t < from - 1800 || events[i].t > to + 1800) continue;
        if (events[i].high) *high = fmax(*high, events[i].h);
        else *low = fmin(*low, events[i].h);
    }
    if (isfinite(*high) && isfinite(*low)) return;
    for (int64_t t = from; t <= to; t += STEP) {
        double v = smooth_at((double)t);
        if (!isfinite(v)) continue;
        if (!isfinite(*high) || v > *high) *high = v;
        if (!isfinite(*low) || v < *low) *low = v;
    }
}

/* Text. */

static char *height_text(double metres, bool sign, bool unit)
{
    if (!isfinite(metres)) return strdup("");
    double v = place.feet ? metres * M_TO_FT : metres;
    const char *u = unit ? (place.feet ? "ft" : "m") : "";
    if (fabs(v) < 0.05) return format("0.0%s", u);
    return sign ? format("%c%.1f%s", v > 0 ? '+' : '-', fabs(v), u) :
        format("%.1f%s", fabs(v), u);
}

static char *clock_text(int64_t t)
{
    const struct tm local = local_time(t);
    return format("%02d:%02d", local.tm_hour, local.tm_min);
}

/* Four equal-quarter phases across each half-cycle between turning points. */
static const char *bar_icon(int64_t now)
{
    for (size_t i = 0; i + 1 < event_count; i++) {
        if (now < events[i].t || now > events[i + 1].t) continue;
        int64_t span = events[i + 1].t - events[i].t;
        if (span <= 0) continue;
        double f = (double)(now - events[i].t) / (double)span;
        if (f < 0.25) return events[i].high ? TIDE_HIGH : TIDE_LOW;
        if (f >= 0.75) return events[i + 1].high ? TIDE_HIGH : TIDE_LOW;
        return events[i + 1].high ? TIDE_RISING : TIDE_FALLING;
    }
    return WAVE;
}

/* Current tide height (e.g. "+0.2m"), or nothing when now is not covered. */
static char *bar_text(int64_t now)
{
    return height_text(height_at(now), true, true);
}

/* Tell the dock the current tide phase icon and height, skipping duplicate
 * updates, and wait for the next wall-clock minute. The wait is on the wall
 * clock, so it also ends when the computer wakes or the clock is set. */
static void publish(void)
{
    tzset(); /* the time zone can have changed */
    const int64_t now = wall_ms() / 1000;
    const char *icon = bar_icon(now);
    OWNED char *text = bar_text(now);
    if (text && (!same_text(last_icon, icon) || !same_text(last_text, text))) {
        applet_item(icon, text, "normal", true);
        last_icon = icon;
        free(last_text);
        last_text = text;
        text = NULL;
    }
    if (turn_fd < 0) return;
    const int64_t next_min = (now / 60 + 1) * 60;
    const struct itimerspec next = { .it_value.tv_sec = (time_t)next_min };
    if (timerfd_settime(turn_fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &next, NULL) != 0 &&
        errno != ECANCELED)
        fprintf(stderr, "tam-tides: timer: %s\n", strerror(errno));
}

static void turn_passed(int fd, unsigned happened, void *data)
{
    (void)happened;
    (void)data;
    uint64_t times;
    /* A clock that was set reads as ECANCELED; both mean look again. */
    if (read(fd, &times, sizeof(times)) < 0 && errno == EAGAIN) return;
    publish();
}

static char *place_text(void)
{
    if (!place.set) return strdup("");
    const char *name = place.name && *place.name ? place.name : "Pinned location";
    if (strchr(name, ',') || !place.region || !*place.region ||
        !strcasecmp(name, place.region))
        return strdup(name);
    return format("%s, %s", name, place.region);
}

static char *title_text(void)
{
    OWNED char *where = place_text();
    return *where ? format("Tides for %s", where) : strdup("Tides");
}

static const char *trend(int64_t now)
{
    const struct tide *next[1];
    if (!upcoming(now, next, 1)) return "";
    return next[0]->high ? "Rising" : "Falling";
}

static char *briefing(int64_t now)
{
    OWNED char *title = title_text();
    tam_str_t text = tam_str_new(title);
    double current = height_at(now);
    const char *direction = trend(now);
    if (isfinite(current) && *direction) {
        OWNED char *level = height_text(current, true, true);
        text = tam_str_cat_printf(text, "\n%s Level %s (%s)",
            source == SOURCE_NOAA ? "Tide" : "Sea", level, direction);
    }
    const struct tide *next[2];
    size_t n = upcoming(now, next, 2);
    for (size_t i = 0; i < n; i++) {
        OWNED char *level = height_text(next[i]->h, true, true);
        OWNED char *when = clock_text(next[i]->t);
        text = tam_str_cat_printf(text, "\nNext %s Tide %s at %s",
            next[i]->high ? "High" : "Low", level, when);
    }
    if (source == SOURCE_NOAA && report)
        text = tam_str_cat_printf(text, "\nNOAA: %s", station_name);
    char *copy = text ? strndup(text, 4096) : NULL;
    tam_str_free(text);
    return copy;
}

static char *origin_text(void)
{
    if (!report) return strdup("");
    if (source == SOURCE_NOAA)
        return format("NOAA predictions for %s. Heights above mean lower low water.",
            station_name);
    return strdup("Open-Meteo model estimate, not a tide station. Heights above mean sea level.");
}

static const char *status_text(int64_t now)
{
    static char buf[160];
    if (!place.set)
        return "Choose Location to set a coastal place.";
    if (!report) {
        if (jobs[STATIONS] || jobs[REPORT] || (!failed && !offline)) return "Fetching tide forecast…";
        return offline ? "Tide forecast unavailable offline" : "Tide forecast unavailable";
    }
    if (!has_heights())
        return "No sea-level forecast here. Choose a coastal location.";
    if (!isfinite(height_at(now)))
        return "The tide forecast does not cover now.";
    /* Predictions stay good for as long as they cover now. */
    if (source != SOURCE_NOAA && now - stamp / 1000 > STALE) {
        OWNED char *when = clock_text(stamp / 1000);
        snprintf(buf, sizeof(buf), "Tide forecast outdated (updated %s)", when);
        return buf;
    }
    return "";
}

/* Cache. */

static bool cache_entry(tam_jtree *cache, int64_t *when)
{
    double value = number(key(cache, "updatedAt"));
    if (!isfinite(value) || value <= 0 || value > (double)wall_ms() + 60000)
        return false;
    *when = (int64_t)value;
    return true;
}

static void set_station(const char *id, const char *name)
{
    free(station_id);
    free(station_name);
    station_id = strdup(id);
    station_name = plain(name, TEXT_LIMIT);
}

/* Station ids go into a URL. */
static bool station_id_ok(const char *id)
{
    size_t n = strnlen(id, 13);
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)id[i])) return false;
    return n > 0 && n <= 12;
}

/* The cache also remembers which source the place uses, so the station list
 * is read again only when the place changes. */
static void load_cache(void)
{
    int dir = forecast_cache_open(native_cache);
    if (dir < 0)
        return;
    tam_jtree *cache = forecast_cache_read(dir, CACHE_FILE, CACHE_LIMIT, true);
    close(dir);
    int64_t when;
    tam_jtree *payload = key(cache, "data"), *station = key(cache, "station");
    const char *id = str(key(station, "id"));
    if (number(key(cache, "version")) == 2 && query &&
        same_text(str(key(cache, "location")), query) &&
        (!station || station_id_ok(id))) {
        source = station ? SOURCE_NOAA : SOURCE_MODEL;
        if (station) set_station(id, str(key(station, "name")));
        if (cache_entry(cache, &when) && when > stamp && valid_payload(payload))
            apply_report(payload, when);
    }
    tam_jtree_put(cache);
}

static void save_cache(void)
{
    if (!report || !query) return;
    tam_jtree *cache = tam_jtree_new_object();
    tam_jtree_object_add(cache, "version", tam_jtree_new_int(2));
    tam_jtree_object_add(cache, "location", tam_jtree_new_string(query));
    tam_jtree_object_add(cache, "updatedAt", tam_jtree_new_int64(stamp));
    if (source == SOURCE_NOAA) {
        tam_jtree *station = tam_jtree_new_object();
        tam_jtree_object_add(station, "id", tam_jtree_new_string(station_id));
        tam_jtree_object_add(station, "name", tam_jtree_new_string(station_name));
        tam_jtree_object_add(cache, "station", station);
    }
    tam_jtree_object_add(cache, "data", tam_jtree_get(report));
    forecast_cache_write(native_cache, CACHE_FILE, CACHE_LIMIT, cache);
    tam_jtree_put(cache);
}

/* Jobs. */

/* One timer waits for the next request, and none when there is nothing to
 * ask. wait is in milliseconds; below 0 there is no next request. */
static bool due_fired(void *data)
{
    (void)data;
    due_timer = 0;
    due = tam_monotonic_ms();
    tick();
    return false;
}

static void set_due(int64_t wait)
{
    applet_timer_stop(&due_timer);
    due = wait < 0 ? 0 : tam_monotonic_ms() + wait;
    if (wait >= 0 && !offline)
        applet_timer_set(&due_timer, (uint64_t)wait, due_fired);
}

static void cancel(enum request kind)
{
    if (jobs[kind]) {
        tam_exec_finish(jobs[kind]);
        jobs[kind] = NULL;
    }
}

static void finished(tam_exec_result_t *result, void *arg);

static bool start_job(enum request kind, const char *const args[], int ms, size_t cap)
{
    if (jobs[kind]) return false;
    jobs[kind] = forecast_start(args, ms, cap, kind == NOTICE,
        finished, (void *)(intptr_t)kind);
    return jobs[kind] != NULL;
}

static bool curl(enum request kind, const char *url, unsigned seconds, size_t cap)
{
    if (offline || jobs[kind]) return false;
    jobs[kind] = forecast_fetch(url, seconds, cap, finished, (void *)(intptr_t)kind);
    return jobs[kind] != NULL;
}

/* Yesterday to four days out, which covers the chart and tomorrow's cards. */
static char *noaa_url(int64_t now)
{
    const time_t yesterday = (time_t)(now - 24 * HOUR);
    struct tm day;
    char begin[16];
    strftime(begin, sizeof(begin), "%Y%m%d", gmtime_r(&yesterday, &day));
    return format("https://api.tidesandcurrents.noaa.gov/api/prod/datagetter"
        "?product=predictions&station=%s&begin_date=%s&range=120&datum=MLLW"
        "&time_zone=gmt&units=metric&interval=hilo&format=json", station_id, begin);
}

static void tick(void)
{
    if (offline || !query || jobs[REPORT] || jobs[STATIONS] || !due ||
        tam_monotonic_ms() < due) return;
    bool started;
    if (source == SOURCE_UNKNOWN) {
        /* The whole list is matched here, so the place is not sent to NOAA. */
        started = curl(STATIONS, "https://api.tidesandcurrents.noaa.gov/mdapi/prod/webapi/"
            "stations.json?type=tidepredictions", 30, STATIONS_LIMIT);
    } else if (source == SOURCE_NOAA) {
        OWNED char *url = noaa_url(wall_ms() / 1000);
        started = curl(REPORT, url, 10, REPORT_LIMIT);
    } else {
        char *comma = strchr(query, ',');
        OWNED char *lat = strndup(query, (size_t)(comma - query));
        OWNED char *url = format("https://marine-api.open-meteo.com/v1/marine"
            "?latitude=%s&longitude=%s&hourly=sea_level_height_msl&forecast_days=3&timezone=auto",
            lat, comma + 1);
        started = curl(REPORT, url, 10, REPORT_LIMIT);
    }
    set_due(started ? -1 : 60 * 1000);
}

/* Fetch soon, or when the cached forecast reaches its refresh age. */
static void schedule_from_cache(void)
{
    int64_t age = stamp ? wall_ms() - stamp : -1;
    int64_t wait = age >= 0 && age < REFRESH * 1000LL ? REFRESH * 1000LL - age : 0;
    set_due(wait);
}

static void refresh(void)
{
    if (offline || !query) return;
    if (!jobs[REPORT] && !jobs[STATIONS]) {
        retries = 0;
        set_due(0);
    }
    tick();
    render_panel();
}

static void retry_later(void)
{
    int64_t delay = REFRESH;
    if (retries < 3)
        delay = 5LL << retries++;
    else
        retries = 0;
    failed = true;
    set_due(delay * 1000);
}

static void request_finished(tam_jtree *payload)
{
    if (valid_payload(payload)) {
        apply_report(payload, wall_ms());
        save_cache();
        retries = 0;
        failed = false;
        set_due((int64_t)REFRESH * 1000);
    } else {
        retry_later();
    }
    render_panel();
    publish();
}

/* Great-circle distance in kilometres. */
static double distance_km(double lat1, double lon1, double lat2, double lon2)
{
    double rad = M_PI / 180;
    double a = sin((lat2 - lat1) * rad / 2), b = sin((lon2 - lon1) * rad / 2);
    double h = a * a + cos(lat1 * rad) * cos(lat2 * rad) * b * b;
    return 2 * 6371.0 * asin(sqrt(MIN(h, 1.0)));
}

/* Take the nearest station within reach, or the model when there is none.
 * A list that could not be read decides nothing. */
static void stations_finished(tam_jtree *payload)
{
    tam_jtree *list = key(payload, "stations");
    size_t n = count(list, STATION_COUNT);
    if (!n || !query) {
        retry_later();
        render_panel();
        return;
    }
    char *comma = strchr(query, ',');
    double lat = strtod(query, NULL), lon = strtod(comma + 1, NULL);
    double best = STATION_KM;
    tam_jtree *nearest = NULL;
    for (size_t i = 0; i < n; i++) {
        tam_jtree *item = at(list, i);
        double a = number(key(item, "lat")), b = number(key(item, "lng"));
        if (!coordinates(a, b) || !station_id_ok(str(key(item, "id")))) continue;
        double km = distance_km(lat, lon, a, b);
        if (km <= best) {
            best = km;
            nearest = item;
        }
    }
    source = nearest ? SOURCE_NOAA : SOURCE_MODEL;
    if (nearest) set_station(str(key(nearest, "id")), str(key(nearest, "name")));
    retries = 0;
    failed = false;
    set_due(0);
    tick();
    render_panel();
}

/* Location. */

static void place_clear(struct place *p)
{
    CLEAR(&p->name, free);
    CLEAR(&p->region, free);
    p->set = false;
}

static struct place read_place(const char *path)
{
    tam_jtree *config = path ? forecast_cache_read(AT_FDCWD, path, 4096, false) : NULL;
    const char *unit = str(key(config, "unit"));
    struct place p = {
        .name = plain(str(key(config, "name")), TEXT_LIMIT),
        .region = plain(str(key(config, "region")), TEXT_LIMIT),
        .lat = number(key(config, "latitude")),
        .lon = number(key(config, "longitude")),
        .feet = !strcmp(unit, "ft") || !strcmp(unit, "feet") || !strcmp(unit, "imperial"),
    };
    p.set = coordinates(p.lat, p.lon);
    tam_jtree_put(config);
    return p;
}

/* The place weather detected or found by name, from the cache it keeps. The
 * cache says which request it answers, so an old one is not used. */
static struct place weather_area(const struct place *chosen)
{
    struct place area = {0};
    OWNED char *wanted = chosen->set ? coordinate_text(chosen->lat, chosen->lon) :
        url_escape(chosen->name ? chosen->name : "", "!'()*");
    int dir = forecast_cache_open(weather_cache);
    if (dir < 0)
        return area;
    tam_jtree *cache = forecast_cache_read(dir, WEATHER_CACHE, WEATHER_LIMIT, true);
    close(dir);
    tam_jtree *nearest = number(key(cache, "version")) == 1 &&
        same_text(str(key(cache, "locationQuery")), wanted) ?
        at(key(key(key(cache, "report"), "data"), "nearest_area"), 0) : NULL;
    if (nearest) {
        area.name = plain(str(key(at(key(nearest, "areaName"), 0), "value")), TEXT_LIMIT);
        area.region = plain(str(key(at(key(nearest, "region"), 0), "value")), TEXT_LIMIT);
        area.lat = number(key(nearest, "latitude"));
        area.lon = number(key(nearest, "longitude"));
        area.set = coordinates(area.lat, area.lon);
    }
    tam_jtree_put(cache);
    return area;
}

/* Use tides.json when it has coordinates; otherwise follow the weather
 * location, including the one weather detected. */
static void reload_location(void)
{
    struct place next = read_place(tides_path);
    own_place = next.set;
    if (!next.set) {
        place_clear(&next);
        next = read_place(weather_path);
        struct place area = weather_area(&next);
        next.feet = false;
        if (!next.set && area.set) {
            if (!next.name || !*next.name) {
                free(next.name);
                next.name = area.name;
                area.name = NULL;
            }
            next.lat = area.lat;
            next.lon = area.lon;
            next.set = true;
        }
        free(next.region);
        next.region = area.region ? area.region : strdup("");
        area.region = NULL;
        place_clear(&area);
    }
    OWNED char *pin = next.set ? coordinate_text(next.lat, next.lon) : NULL;
    const bool moved = !same_text(pin, query);
    place_clear(&place);
    place = next;
    if (moved) {
        free(query);
        query = pin;
        pin = NULL;
        cancel(REPORT);
        cancel(STATIONS);
        clear_report();
        source = SOURCE_UNKNOWN;
        failed = false;
        retries = 0;
        set_due(-1);
        if (query) {
            load_cache();
            schedule_from_cache();
        }
    }
    tick();
    render_panel();
    publish();
}

static void location_changed(int id, unsigned what, void *data)
{
    (void)id;
    (void)what;
    (void)data;
    reload_location();
}

static bool save_place(const char *name, double lat, double lon, bool feet, const char *region)
{
    if (!tides_path || !coordinates(lat, lon)) return false;
    OWNED char *dir = strndup(tides_path, (size_t)(strrchr(tides_path, '/') - tides_path));
    if (!tam_fs_mkdir_p(dir, 0700)) return false;
    tam_jtree *config = tam_jtree_new_object();
    tam_jtree_object_add(config, "name", tam_jtree_new_string(name ? name : ""));
    tam_jtree_object_add(config, "latitude", tam_jtree_new_double(lat));
    tam_jtree_object_add(config, "longitude", tam_jtree_new_double(lon));
    tam_jtree_object_add(config, "unit", tam_jtree_new_string(feet ? "ft" : "m"));
    if (region && *region)
        tam_jtree_object_add(config, "region", tam_jtree_new_string(region));
    const char *json = tam_jtree_format(config, TAM_JTREE_PRETTY_SPACED);
    OWNED char *text = json ? format("%s\n", json) : NULL;
    tam_jtree_put(config);
    bool ok = text && tam_fs_write_atomic(tides_path, text, strlen(text), 0, 0600) >= 0;
    reload_location();
    return ok;
}

static bool follow_weather(void)
{
    bool ok = tides_path && (unlink(tides_path) == 0 || errno == ENOENT);
    reload_location();
    return ok;
}

/* The panel. */

static int64_t window_start(int64_t now)
{
    return now - BEFORE;
}

struct plot {
    double x0, x1, top, bottom, low, high;
    int64_t from;
    int scale100;
};

/* Where the curve goes inside the canvas, in canvas-relative device
 * pixels, leaving room for the readout, the time labels and the range bar. */
static struct plot plot_area(atom_widget *canvas, struct atom_rect area, struct atom_font *font)
{
    int k = atom_widget_px(canvas, 100);
    int line = font ? font->line_h : atom_widget_px(canvas, 14);
    struct plot p = {
        .x0 = 12.0 * k / 100,
        .x1 = area.w - (12.0 + 46 + 10) * k / 100,
        .top = line + 6.0 * k / 100,
        .bottom = area.h - line - 8.0 * k / 100,
        .from = window_start(wall_ms() / 1000),
        .scale100 = k,
    };
    double low = INFINITY, high = -INFINITY;
    for (int64_t t = p.from; t <= p.from + SPAN; t += 600) {
        double v = smooth_at((double)t);
        if (!isfinite(v)) continue;
        low = fmin(low, v);
        high = fmax(high, v);
    }
    double span = fmax(0.5, high - low);
    p.low = low - span * 0.08;
    p.high = high + span * 0.08;
    return p;
}

static double x_for(const struct plot *p, double t)
{
    return p->x0 + (t - (double)p->from) / SPAN * (p->x1 - p->x0);
}

static double y_for(const struct plot *p, double v)
{
    return p->top + (1 - (v - p->low) / (p->high - p->low)) * (p->bottom - p->top);
}

static atom_color with_alpha(atom_color c, double alpha)
{
    return ((atom_color)lround(CLAMP(alpha, 0, 1) * 255) << 24) | (c & 0xffffffu);
}

static void text_at(struct atom_surface *s, struct atom_font *font, int x, int baseline,
    const char *text, int align, atom_color c)
{
    if (!font || !*text) return;
    size_t len = strlen(text);
    int w = atom_text_width(font, text, len);
    x -= align == 0 ? w / 2 : align > 0 ? w : 0;
    atom_text_draw(s, font, x, baseline, text, len, c);
}

/* Fill under one run of the curve in bands that fade towards the axis,
 * then stroke it. */
static void draw_run(struct atom_surface *s, struct atom_rect a, const struct plot *p,
    const float *xy, size_t n, atom_color accent)
{
    if (n < 2) return;
    OWNED float *area = malloc(sizeof(float) * (size_t)(2 * (n + 2)));
    memcpy(area, xy, 2 * n * sizeof(float));
    area[2 * n] = xy[2 * n - 2];
    area[2 * n + 1] = (float)(a.y + p->bottom);
    area[2 * n + 2] = xy[0];
    area[2 * n + 3] = (float)(a.y + p->bottom);
    const int bands = 8;
    struct atom_rect clip = s->clip;
    for (int b = 0; b < bands; b++) {
        int y0 = a.y + (int)(p->top + (p->bottom - p->top) * b / bands);
        int y1 = a.y + (int)(p->top + (p->bottom - p->top) * (b + 1) / bands);
        if (b == 0) y0 = a.y;
        atom_draw_clip(s, atom_rect_intersect(clip, (struct atom_rect){a.x, y0, a.w, y1 - y0}));
        atom_draw_polygon(s, area, n + 2, with_alpha(accent, 0.25 - 0.23 * b / (bands - 1)));
    }
    s->clip = clip;
    atom_draw_polyline(s, xy, n, 2.0f * p->scale100 / 100, accent);
}

static void draw_curve(atom_widget *canvas, struct atom_surface *s, struct atom_rect a, void *data)
{
    (void)data;
    atom_color fg = atom_widget_color(canvas, "fg"), muted = atom_widget_color(canvas, "muted");
    atom_color accent = atom_widget_color(canvas, "accent"), grid = atom_widget_color(canvas, "grid");
    atom_color bg = atom_widget_color(canvas, "bg");
    atom_draw_rrect(s, a, atom_widget_px(canvas, 4), bg);
    struct atom_font *font = atom_widget_font(canvas, ATOM_FONT_SANS, 12);
    struct atom_font *bold = atom_widget_font(canvas, ATOM_FONT_SANS_BOLD, 12);
    int64_t now = wall_ms() / 1000;
    struct plot p = plot_area(canvas, a, font);
    if (!isfinite(p.low) || p.x1 <= p.x0 || p.bottom <= p.top) return;
    double k = p.scale100 / 100.0;

    /* Grid lines every six hours on the local clock. */
    int64_t offset = local_time(p.from).tm_gmtoff;
    int64_t grid_step = 6 * HOUR;
    int64_t first = ((p.from + offset + grid_step - 1) / grid_step) * grid_step - offset;
    for (int64_t t = first; t <= p.from + SPAN; t += grid_step) {
        int x = a.x + (int)lround(x_for(&p, (double)t));
        atom_draw_fill(s, (struct atom_rect){x, a.y + (int)p.top, MAX(1, (int)k),
            (int)(p.bottom - p.top)}, grid);
        OWNED char *when = clock_text(t);
        text_at(s, font, x, a.y + (int)p.bottom + (font ? font->ascent : 0) + (int)(4 * k),
            when, 0, muted);
    }

    /* The curve, in runs between missing samples. */
    OWNED float *xy = malloc(sizeof(float) * (size_t)(2 * 146));
    size_t n = 0;
    for (int64_t t = p.from; t <= p.from + SPAN; t += 600) {
        double v = smooth_at((double)t);
        if (!isfinite(v)) {
            draw_run(s, a, &p, xy, n, accent);
            n = 0;
            continue;
        }
        xy[2 * n] = (float)(a.x + x_for(&p, (double)t));
        xy[2 * n + 1] = (float)(a.y + y_for(&p, v));
        n++;
    }
    draw_run(s, a, &p, xy, n, accent);

    /* The cursor: now, or the scrubbed time. */
    bool scrubbing = page && page->scrubbing;
    int64_t cursor = scrubbing ? page->scrub : now;
    double value = smooth_at((double)cursor);
    if (isfinite(value) && cursor >= p.from && cursor <= p.from + SPAN) {
        double cx = a.x + x_for(&p, (double)cursor), cy = a.y + y_for(&p, value);
        atom_draw_fill(s, (struct atom_rect){(int)lround(cx - k * 0.75), a.y + (int)p.top,
            MAX(1, (int)lround(1.5 * k)), (int)(p.bottom - p.top)}, scrubbing ? accent : fg);
        atom_draw_disc(s, (float)cx, (float)cy, (float)(6.5 * k), bg);
        atom_draw_disc(s, (float)cx, (float)cy, (float)(4.5 * k), accent);
        OWNED char *when = clock_text(cursor);
        OWNED char *level = height_text(value, true, true);
        OWNED char *readout = scrubbing ? format("%s  %s", when, level) :
            format("NOW  %s  %s", when, level);
        double plot_w = p.x1 - p.x0, rel = cx - a.x - p.x0;
        int align = rel > plot_w * 0.75 ? 1 : rel < plot_w * 0.25 ? -1 : 0;
        text_at(s, bold ? bold : font, (int)cx, a.y + (int)(p.top - 4 * k), readout, align,
            scrubbing ? accent : fg);
    }

    /* The range bar: highest high to lowest low, with the level marked. */
    double high, low;
    chart_extrema(p.from, p.from + SPAN, &high, &low);
    if (!isfinite(high) || !isfinite(low)) return;
    int bar_cx = a.x + (int)(p.x1 + (10 + 23) * k);
    int line = font ? font->line_h : (int)(14 * k);
    int top = a.y + (int)p.top + line / 2, bottom = a.y + (int)p.bottom - line / 2;
    OWNED char *high_text = height_text(high, true, true);
    OWNED char *low_text = height_text(low, true, true);
    text_at(s, font, bar_cx, top - (int)(2 * k), high_text, 0, muted);
    text_at(s, font, bar_cx, bottom + (font ? font->ascent : 0) + (int)(2 * k), low_text, 0, muted);
    int bar_w = MAX(2, (int)lround(6 * k));
    int track_top = top + (int)(4 * k), track_bottom = bottom - (font ? font->ascent : 0) / 2;
    if (track_bottom <= track_top) return;
    atom_draw_rrect(s, (struct atom_rect){bar_cx - bar_w / 2, track_top, bar_w,
        track_bottom - track_top}, bar_w / 2, grid);
    double level = scrubbing ? value : height_at(now);
    if (isfinite(level) && high > low) {
        double frac = CLAMP((level - low) / (high - low), 0, 1);
        double my = track_bottom - frac * (track_bottom - track_top);
        atom_draw_disc(s, (float)bar_cx, (float)my, (float)(4.5 * k), accent);
    }
}

/* The time under x, snapped to now or a turning point within 15 minutes. */
static int64_t time_at(atom_widget *canvas, int x)
{
    struct atom_rect g = atom_geometry(canvas);
    struct plot p = plot_area(canvas, g, atom_widget_font(canvas, ATOM_FONT_SANS, 12));
    int64_t now = wall_ms() / 1000;
    if (p.x1 <= p.x0) return now;
    double frac = CLAMP((x - p.x0) / (p.x1 - p.x0), 0, 1);
    int64_t t = p.from + (int64_t)lround(frac * SPAN);
    int64_t best = now;
    for (size_t i = 0; i < event_count; i++)
        if (llabs(events[i].t - t) < llabs(best - t)) best = events[i].t;
    return llabs(best - t) <= STEP ? best : t;
}

static bool curve_input(atom_widget *canvas, const struct atom_canvas_input *in, void *data)
{
    (void)data;
    if (!page) return false;
    int64_t now = wall_ms() / 1000, from = window_start(now);
    switch (in->type) {
    case ATOM_CANVAS_MOTION:
    case ATOM_CANVAS_PRESS:
        page->scrub = time_at(canvas, in->x);
        page->scrubbing = true;
        break;
    case ATOM_CANVAS_LEAVE:
        page->scrubbing = false;
        break;
    case ATOM_CANVAS_SCROLL:
        return false;
    case ATOM_CANVAS_RELEASE:
        return true;
    case ATOM_CANVAS_KEY:
        if (in->mods) return false;
        if (in->key == ATOM_KEY_LEFT || in->key == ATOM_KEY_RIGHT) {
            int64_t base = page->scrubbing ? page->scrub : now;
            base = (base / STEP) * STEP + (in->key == ATOM_KEY_RIGHT ? STEP :
                base % STEP ? 0 : -STEP);
            page->scrub = CLAMP(base, from, from + SPAN);
            page->scrubbing = true;
        } else if (in->key == ATOM_KEY_HOME) {
            page->scrubbing = false;
        } else {
            return false;
        }
        break;
    }
    atom_canvas_redraw(canvas);
    return true;
}

static void render_panel(void)
{
    if (!page) return;
    tzset(); /* the time zone can have changed */
    int64_t now = wall_ms() / 1000;
    OWNED char *title = title_text();
    atom_label_text_set(page->title, title);
    atom_button_text_set(page->units, place.feet ? "Units: feet" : "Units: meters");
    double current = height_at(now), range = today_range(now);
    const char *direction = trend(now);
    OWNED char *level = height_text(current, true, true);
    OWNED char *span = height_text(range, false, true);
    const bool moving = *direction, known = *level, ranged = *span;
    OWNED char *readout = format("%s%s%s%s%s%s%s%s", moving ? "Tide " : "", direction,
        moving && known ? " · " : "", known ? "Now " : "", level,
        (moving || known) && ranged ? " · " : "", ranged ? "Range today " : "", span);
    atom_label_text_set(page->readout, readout);
    atom_visible_set(page->readout, *readout);
    atom_canvas_redraw(page->canvas);
    atom_visible_set(page->canvas, has_heights());

    const struct tide *cards[4];
    bool tomorrow;
    size_t n = four_tides(now, cards, &tomorrow);
    atom_label_text_set(page->day, tomorrow ? "Tomorrow" : "Today");
    atom_visible_set(page->day, n > 0);
    atom_widget *parent = atom_parent(page->rows);
    atom_del(page->rows);
    page->rows = atom_box_add(parent, ATOM_VERTICAL);
    atom_box_padding_set(page->rows, 0);
    atom_box_spacing_set(page->rows, 2);
    for (size_t i = 0; i < n; i++) {
        OWNED char *when = clock_text(cards[i]->t);
        OWNED char *height = height_text(cards[i]->h, true, true);
        OWNED char *text = format("%s  %s  %s",
            cards[i]->high ? "High" : "Low ", when, height);
        atom_widget *row = atom_label_add(page->rows, text);
        if (row && cards[i]->t <= now) atom_style(row, "muted");
    }
    OWNED char *origin = origin_text();
    atom_label_text_set(page->origin, origin);
    atom_visible_set(page->origin, *origin);
    const char *status = status_text(now);
    atom_label_text_set(page->status, status);
    atom_visible_set(page->status, *status);
}

/* The panel shows the time, so it follows the clock while it is open. */
static bool minute_passed(void *data)
{
    (void)data;
    applet_timer_set(&minute_timer, (uint64_t)(60000 - wall_ms() % 60000), minute_passed);
    render_panel();
    return false;
}

static void notify(void)
{
    tzset();
    OWNED char *command = forecast_helper("tam-notification-send");
    OWNED char *body = briefing(wall_ms() / 1000);
    const char *args[] = {command, "Tides", body, NULL};
    if (command && body) start_job(NOTICE, args, 15000, 4096);
}

/* The location editor. */

static void reset_choices(void)
{
    for (size_t i = 0; i < TAM_ARRAY_LEN(choices); i++)
        place_clear(&choices[i]);
    if (!page) return;
    atom_widget *parent = atom_parent(page->choices);
    atom_del(page->choices);
    page->choices = atom_box_add(parent, ATOM_VERTICAL);
    atom_box_padding_set(page->choices, 0);
}

static void hide_editor(atom_widget *widget, void *arg);

static void save_choice(atom_widget *widget, void *arg)
{
    struct place *chosen = arg;
    bool ok = save_place(chosen->name, chosen->lat, chosen->lon, place.feet, chosen->region);
    if (!page) return;
    if (ok) hide_editor(widget, NULL);
    else atom_label_text_set(page->editor_status, "Could not save location");
}

static void follow_button(atom_widget *widget, void *arg)
{
    (void)arg;
    if (!page) return;
    if (follow_weather()) hide_editor(widget, NULL);
    else atom_label_text_set(page->editor_status, "Could not clear the tide location");
}

static void add_choice(size_t n, const char *name, const char *region, double lat, double lon)
{
    if (!*name || !coordinates(lat, lon)) return;
    choices[n] = (struct place){plain(name, TEXT_LIMIT), plain(region, TEXT_LIMIT), lat, lon, false, true};
    OWNED char *title = *choices[n].region ?
        format("%s, %s", choices[n].name, choices[n].region) : strdup(choices[n].name);
    applet_button(page->choices, title, save_choice, &choices[n]);
}

static void search_results(tam_jtree *response)
{
    tam_jtree *items = key(response, "results");
    size_t n = count(items, TAM_ARRAY_LEN(choices)), shown = 0;
    for (size_t i = 0; i < n; i++) {
        tam_jtree *item = at(items, i);
        const char *region = str(key(item, "admin1"));
        if (!*region) region = str(key(item, "country"));
        add_choice(i, str(key(item, "name")), region,
            number(key(item, "latitude")), number(key(item, "longitude")));
        shown += choices[i].set;
    }
    atom_label_text_set(page->editor_status, shown ? "Choose a beach or harbor" :
        response ? "No locations found" : "Location search failed");
}

static void finished(tam_exec_result_t *result, void *arg)
{
    enum request kind = (enum request)(intptr_t)arg;
    bool ok = result->exit_code == 0 && !result->timed_out && !result->truncated;
    tam_jtree *payload = ok && kind != NOTICE ? forecast_parse(result->stdout_buf, result->stdout_len) : NULL;
    cancel(kind);
    if (kind == REPORT) request_finished(payload);
    if (kind == STATIONS) stations_finished(payload);
    if (kind == SEARCH && page) search_results(payload);
    tam_jtree_put(payload);
}

static void search_changed(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    cancel(SEARCH);
    reset_choices();
    if (page) atom_label_text_set(page->editor_status, "");
}

static void search(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    search_changed(NULL, NULL);
    OWNED char *text = plain(atom_entry_text_get(page->entry), TEXT_LIMIT);
    if (strlen(text) < 2) {
        atom_label_text_set(page->editor_status, "Enter a beach, harbor or town, or coordinates");
        return;
    }
    double lat, lon;
    if (read_coordinates(text, &lat, &lon)) {
        add_choice(0, "Pinned location", "", lat, lon);
        atom_label_text_set(page->editor_status, "Choose Pinned location to save these coordinates");
        return;
    }
    OWNED char *encoded = url_escape(text, "");
    OWNED char *url = format("https://geocoding-api.open-meteo.com/v1/search"
        "?name=%s&count=5&language=en&format=json", encoded);
    bool pending = curl(SEARCH, url, 5, SEARCH_LIMIT);
    atom_label_text_set(page->editor_status, pending ? "Searching…" :
        offline ? "Location search is offline" : "Location search failed");
}

static void show_editor(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    if (!page->editing) {
        page->editing = true;
        atom_visible_set(page->editor, true);
        atom_entry_text_set(page->entry, place.name ? place.name : "");
    }
    atom_label_text_set(page->editor_status, own_place ?
        "This place is set for tides only" : "Tides follow the weather location");
    atom_focus(page->entry);
}

static void hide_editor(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    if (!page) return;
    search_changed(NULL, NULL);
    page->editing = false;
    atom_visible_set(page->editor, false);
    atom_focus(page->edit);
}

static void units_button(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    if (place.set)
        save_place(place.name, place.lat, place.lon, !place.feet, place.region);
}

static void refresh_button(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    refresh();
}

static void notice_button(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    notify();
}

static void panel_destroyed(atom_widget *widget, void *arg)
{
    (void)widget;
    (void)arg;
    CLEAR(&page, free);
    applet_timer_stop(&minute_timer);
    cancel(SEARCH);
    reset_choices();
}

static bool build(atom_widget *parent)
{
    atom_widget *root = atom_box_add(parent, ATOM_VERTICAL);
    if (!root || atom_on(root, ATOM_DESTROY, panel_destroyed, NULL) != 0) {
        atom_del(root);
        return false;
    }
    page = calloc(1, sizeof(*page));
    if (!page) {
        atom_del(root);
        return false;
    }
    atom_expand(root, 1, 1);
    page->title = atom_label_add(root, "");
    atom_style(page->title, "heading");
    atom_label_wrap_set(page->title, true);
    atom_widget *actions = atom_box_add(root, ATOM_HORIZONTAL);
    atom_box_padding_set(actions, 0);
    page->edit = applet_button(actions, "Location", show_editor, NULL);
    page->units = applet_button(actions, "Units: meters", units_button, NULL);
    applet_button(actions, "Refresh", refresh_button, NULL);
    applet_button(actions, "Notify", notice_button, NULL);
    page->editor = atom_box_add(root, ATOM_VERTICAL);
    atom_box_padding_set(page->editor, 0);
    page->entry = atom_entry_add(page->editor);
    atom_entry_placeholder_set(page->entry, "Beach, harbor or town, or latitude, longitude");
    page->editor_status = atom_label_add(page->editor, "");
    atom_label_wrap_set(page->editor_status, true);
    page->choices = atom_box_add(page->editor, ATOM_VERTICAL);
    atom_box_padding_set(page->choices, 0);
    atom_widget *edit_actions = atom_box_add(page->editor, ATOM_HORIZONTAL);
    atom_box_padding_set(edit_actions, 0);
    applet_button(edit_actions, "Search", search, NULL);
    applet_button(edit_actions, "Follow weather", follow_button, NULL);
    applet_button(edit_actions, "Cancel", hide_editor, NULL);
    atom_on(page->entry, ATOM_CHANGED, search_changed, NULL);
    atom_on(page->entry, ATOM_ACTIVATED, search, NULL);
    atom_visible_set(page->editor, false);
    atom_scope_key(page->editor, 0, ATOM_KEY_ESC, hide_editor, NULL);
    page->readout = atom_label_add(root, "");
    atom_label_wrap_set(page->readout, true);
    page->canvas = atom_canvas_add(root, draw_curve, NULL);
    atom_min_size(page->canvas, 280, 136);
    atom_expand(page->canvas, 1, 0);
    atom_canvas_input_set(page->canvas, curve_input, NULL);
    page->day = atom_label_add(root, "Today");
    atom_style(page->day, "small");
    page->rows = atom_box_add(root, ATOM_VERTICAL);
    page->status = atom_label_add(root, "");
    atom_label_wrap_set(page->status, true);
    page->origin = atom_label_add(root, "");
    atom_style(page->origin, "small");
    atom_label_wrap_set(page->origin, true);
    minute_passed(NULL);
    atom_focus(page->edit);
    return true;
}

static void click(bool middle)
{
    if (middle) refresh();
    else notify();
}

static void start_tides(void)
{
    const char *setting = getenv("TAMLINUX_TIDES_OFFLINE");
    offline = setting && !strcmp(setting, "1");
    tides_path = tam_xdg_path(TAM_XDG_STATE, "settings", "tides.json", false);
    weather_path = tam_xdg_path(TAM_XDG_STATE, "settings", "weather.json", false);
    OWNED char *base = tam_xdg_base(TAM_XDG_CACHE);
    if (base) {
        native_cache = tam_path_join(base, TIDES_ID);
        weather_cache = tam_path_join(base, WEATHER_ID);
    }
    OWNED char *settings = tam_xdg_path(TAM_XDG_STATE, "settings", NULL, false);
    OWNED char *report_path = weather_cache ? tam_path_join(weather_cache, WEATHER_CACHE) : NULL;
    watcher = tam_watch_new(atom_main_loop(), 0);
    forecast_watch(watcher, settings, tides_path, location_changed);
    forecast_watch(watcher, settings, weather_path, location_changed);
    forecast_watch(watcher, weather_cache, report_path, location_changed);
    turn_fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    if (turn_fd >= 0 &&
        tam_loop_watch(atom_main_loop(), turn_fd, TAM_FD_READ, turn_passed, NULL) != 0) {
        close(turn_fd);
        turn_fd = -1;
    }
    reload_location();
}

static void stop_tides(void)
{
    for (int i = 0; i < REQUEST_COUNT; i++) cancel(i);
    set_due(-1);
    if (turn_fd >= 0) {
        tam_loop_unwatch(atom_main_loop(), turn_fd);
        close(turn_fd);
        turn_fd = -1;
    }
    CLEAR(&watcher, tam_watch_free);
    clear_report();
    place_clear(&place);
    for (size_t i = 0; i < TAM_ARRAY_LEN(choices); i++) place_clear(&choices[i]);
    CLEAR(&query, free);
    CLEAR(&tides_path, free);
    CLEAR(&weather_path, free);
    CLEAR(&native_cache, free);
    CLEAR(&weather_cache, free);
    CLEAR(&station_id, free);
    CLEAR(&station_name, free);
    last_icon = NULL;
    CLEAR(&last_text, free);
    source = SOURCE_UNKNOWN;
}

const struct applet tides_applet = {
    .name = "tides",
    .process = "tam-tides",
    .id = TIDES_ID,
    .actions = "",
    .width = 400,
    .start = start_tides,
    .stop = stop_tides,
    .panel = build,
    .click = click,
};
