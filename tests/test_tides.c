/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the tide model, cache and location without a display or network. */
#undef NDEBUG
#include <assert.h>

#include "count-timers.h"
#include "../src/tides.c"

static void unexpected_reply(tam_exec_result_t *result, void *data)
{
    (void)result;
    (void)data;
    assert(!"Superseded request called back");
}

/* A payload of n hourly samples from t0 (UTC), as Open-Meteo would send
 * for a place offset seconds east of UTC. */
static tam_jtree *marine(int64_t t0, int offset, size_t n, double (*level)(size_t))
{
    tam_jtree *times = tam_jtree_new_array(), *levels = tam_jtree_new_array();
    for (size_t i = 0; i < n; i++) {
        const time_t when = (time_t)(t0 + (int64_t)i * HOUR + offset);
        struct tm wall;
        char text[32];
        strftime(text, sizeof(text), "%Y-%m-%dT%H:%M", gmtime_r(&when, &wall));
        tam_jtree_array_add(times, tam_jtree_new_string(text));
        double v = level(i);
        tam_jtree_array_add(levels, isnan(v) ? NULL : tam_jtree_new_double(v));
    }
    tam_jtree *hourly = tam_jtree_new_object(), *payload = tam_jtree_new_object();
    tam_jtree_object_add(hourly, "time", times);
    tam_jtree_object_add(hourly, "sea_level_height_msl", levels);
    tam_jtree_object_add(payload, "utc_offset_seconds", tam_jtree_new_int(offset));
    tam_jtree_object_add(payload, "hourly", hourly);
    return payload;
}

/* A semidiurnal tide: period 12 h 25 min, amplitude 1.5 m. */
static double wave(size_t i)
{
    return 1.5 * cos(2 * M_PI * (double)i / 12.4167);
}

static double nothing(size_t i)
{
    (void)i;
    return NAN;
}

/* A new private folder. */
static char *scratch(void)
{
    const char *tmp = getenv("TMPDIR");
    char *dir = format("%s/tam-lets-test.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    assert(dir && mkdtemp(dir));
    return dir;
}

/* The nearest station within reach wins; NOAA's turns drive the model. */
static void noaa_checks(void)
{
    query = strdup("43.99591,-69.8731");
    source = SOURCE_UNKNOWN;
    offline = true;
    tam_jtree *none = forecast_parse("{}", 2);
    stations_finished(none);
    assert(source == SOURCE_UNKNOWN && failed);
    tam_jtree_put(none);
    const char *far = "{\"stations\":[{\"id\":\"1\",\"name\":\"Far\",\"lat\":41,\"lng\":-70}]}";
    tam_jtree *list = forecast_parse(far, strlen(far));
    stations_finished(list);
    assert(source == SOURCE_MODEL && !failed);
    tam_jtree_put(list);
    const char *near = "{\"stations\":["
        "{\"id\":\"8417271\",\"name\":\"Sturgeon Island\",\"lat\":43.9817,\"lng\":-69.835},"
        "{\"id\":\"8417391\",\"name\":\"Cathance River\",\"lat\":44.0083,\"lng\":-69.895},"
        "{\"id\":\"a&b\",\"name\":\"Bad\",\"lat\":43.99591,\"lng\":-69.8731}]}";
    source = SOURCE_UNKNOWN;
    list = forecast_parse(near, strlen(near));
    stations_finished(list);
    assert(source == SOURCE_NOAA && !strcmp(station_id, "8417391"));
    tam_jtree_put(list);

    const char *turns = "{\"predictions\":["
        "{\"t\":\"2026-12-26 07:43\",\"v\":\"2.0\",\"type\":\"H\"},"
        "{\"t\":\"2026-12-26 13:43\",\"v\":\"0.0\",\"type\":\"L\"}]}";
    tam_jtree *payload = forecast_parse(turns, strlen(turns));
    assert(valid_payload(payload));
    int64_t high;
    assert(sample_time("2026-12-26T07:43", 0, &high));
    apply_report(payload, high * 1000);
    assert(event_count == 2 && events[0].t == high && events[0].high && !events[1].high);
    assert(fabs(height_at(high) - 2.0) < 1e-9 && fabs(height_at(high + 3 * HOUR) - 1.0) < 1e-9);
    assert(isnan(height_at(high - 60)) && has_heights());
    /* The bar shows a 3-bar phase icon and the current height, or the wave
     * fallback and empty text outside predicted turning points. */
    OWNED char *outside_before = bar_text(high - 60);
    assert(!strcmp(bar_icon(high - 60), WAVE) && !*outside_before);
    OWNED char *at_high = bar_text(high);
    assert(!strcmp(bar_icon(high), TIDE_HIGH) && !strcmp(at_high, "+2.0m"));
    OWNED char *at_mid = bar_text(high + 3 * HOUR);
    assert(!strcmp(bar_icon(high + 3 * HOUR), TIDE_FALLING) && !strcmp(at_mid, "+1.0m"));
    tam_jtree_put(payload);

    /* Check all four equal-quarter phases across L -> H -> L and feet units. */
    const char *cycle = "{\"predictions\":["
        "{\"t\":\"2026-12-26 01:43\",\"v\":\"0.0\",\"type\":\"L\"},"
        "{\"t\":\"2026-12-26 07:43\",\"v\":\"2.0\",\"type\":\"H\"},"
        "{\"t\":\"2026-12-26 13:43\",\"v\":\"-0.2\",\"type\":\"L\"}]}";
    payload = forecast_parse(cycle, strlen(cycle));
    assert(valid_payload(payload));
    int64_t low1, low2;
    assert(sample_time("2026-12-26T01:43", 0, &low1) &&
        sample_time("2026-12-26T13:43", 0, &low2));
    apply_report(payload, high * 1000);
    OWNED char *t_before = bar_text(low1 - 60);
    assert(!strcmp(bar_icon(low1 - 60), WAVE) && !*t_before);
    OWNED char *t_low1 = bar_text(low1);
    assert(!strcmp(bar_icon(low1), TIDE_LOW) && !strcmp(t_low1, "0.0m"));
    assert(!strcmp(bar_icon(low1 + 90 * 60 - 1), TIDE_LOW));
    assert(!strcmp(bar_icon(low1 + 90 * 60), TIDE_RISING));
    OWNED char *t_rise = bar_text(low1 + 3 * HOUR);
    assert(!strcmp(bar_icon(low1 + 3 * HOUR), TIDE_RISING) && !strcmp(t_rise, "+1.0m"));
    assert(!strcmp(bar_icon(low1 + 270 * 60 - 1), TIDE_RISING));
    assert(!strcmp(bar_icon(low1 + 270 * 60), TIDE_HIGH));
    OWNED char *t_high = bar_text(high);
    assert(!strcmp(bar_icon(high), TIDE_HIGH) && !strcmp(t_high, "+2.0m"));
    assert(!strcmp(bar_icon(high + 90 * 60 - 1), TIDE_HIGH));
    assert(!strcmp(bar_icon(high + 90 * 60), TIDE_FALLING));
    OWNED char *t_fall = bar_text(high + 3 * HOUR);
    assert(!strcmp(bar_icon(high + 3 * HOUR), TIDE_FALLING) && !strcmp(t_fall, "+0.9m"));
    assert(!strcmp(bar_icon(high + 270 * 60 - 1), TIDE_FALLING));
    assert(!strcmp(bar_icon(high + 270 * 60), TIDE_LOW));
    OWNED char *t_low2 = bar_text(low2);
    assert(!strcmp(bar_icon(low2), TIDE_LOW) && !strcmp(t_low2, "-0.2m"));
    OWNED char *t_after = bar_text(low2 + 60);
    assert(!strcmp(bar_icon(low2 + 60), WAVE) && !*t_after);
    place.feet = true;
    OWNED char *t_feet = bar_text(high);
    assert(!strcmp(t_feet, "+6.6ft"));
    place.feet = false;

    place.set = true;
    assert(!strcmp(status_text(high + STALE + HOUR - 2 * HOUR), ""));
    OWNED char *origin = origin_text();
    assert(strstr(origin, "NOAA predictions for Cathance River"));
    tam_jtree_put(payload);
    const char *error = "{\"error\":{\"message\":\"No data\"}}";
    payload = forecast_parse(error, strlen(error));
    assert(!valid_payload(payload));
    tam_jtree_put(payload);

    /* The cache brings back the station with its predictions. */
    OWNED char *dir = scratch();
    native_cache = tam_path_join(dir, "fred.tides");
    OWNED char *saved = tam_path_join(native_cache, CACHE_FILE);
    save_cache();
    clear_report();
    source = SOURCE_UNKNOWN;
    set_station("", "");
    load_cache();
    assert(source == SOURCE_NOAA && !strcmp(station_id, "8417391") && event_count == 3);
    assert(unlink(saved) == 0 && rmdir(native_cache) == 0 && rmdir(dir) == 0);
    clear_report();
    source = SOURCE_UNKNOWN;
    place.set = offline = failed = false;
    due = 0;
    CLEAR(&native_cache, free);
    CLEAR(&query, free);
}

static void write_text(const char *path, const char *text)
{
    assert(tam_fs_write_atomic(path, text, strlen(text), 0, 0600) == 0);
}

int main(void)
{
    noaa_checks();

    struct panel panel = { .scrubbing = true, .scrub = 123 };
    const struct atom_canvas_input scroll = { .type = ATOM_CANVAS_SCROLL };
    page = &panel;
    assert(!curve_input(NULL, &scroll, NULL));
    assert(panel.scrubbing && panel.scrub == 123);

    /* Keyboard scrub: Right/Left step 15 min clamped to window, Home resets,
     * modifiers and unknown keys are ignored, Leave resets, Release consumes. */
    int64_t t_now = wall_ms() / 1000;
    int64_t win_from = window_start(t_now);
    int64_t win_to = win_from + SPAN;
    panel.scrubbing = false;
    panel.scrub = 0;
    const struct atom_canvas_input mod_key = { .type = ATOM_CANVAS_KEY, .key = ATOM_KEY_RIGHT, .mods = 1 };
    assert(!curve_input(NULL, &mod_key, NULL) && !panel.scrubbing);
    const struct atom_canvas_input other_key = { .type = ATOM_CANVAS_KEY, .key = ATOM_KEY_ESC };
    assert(!curve_input(NULL, &other_key, NULL) && !panel.scrubbing);
    const struct atom_canvas_input key_right = { .type = ATOM_CANVAS_KEY, .key = ATOM_KEY_RIGHT };
    assert(curve_input(NULL, &key_right, NULL) && panel.scrubbing);
    assert(panel.scrub >= t_now && panel.scrub <= t_now + STEP && panel.scrub % STEP == 0);
    int64_t stepped = panel.scrub;
    assert(curve_input(NULL, &key_right, NULL) && panel.scrub == stepped + STEP);
    const struct atom_canvas_input key_left = { .type = ATOM_CANVAS_KEY, .key = ATOM_KEY_LEFT };
    assert(curve_input(NULL, &key_left, NULL) && panel.scrub == stepped);
    /* Clamp at upper and lower window bounds. */
    panel.scrub = win_to;
    assert(curve_input(NULL, &key_right, NULL) && panel.scrub <= win_to + 2 && panel.scrub >= win_to);
    panel.scrub = win_from;
    assert(curve_input(NULL, &key_left, NULL) && panel.scrub >= win_from && panel.scrub <= win_from + 2);
    const struct atom_canvas_input key_home = { .type = ATOM_CANVAS_KEY, .key = ATOM_KEY_HOME };
    assert(curve_input(NULL, &key_home, NULL) && !panel.scrubbing);
    panel.scrubbing = true;
    const struct atom_canvas_input leave = { .type = ATOM_CANVAS_LEAVE };
    assert(curve_input(NULL, &leave, NULL) && !panel.scrubbing);
    const struct atom_canvas_input release = { .type = ATOM_CANVAS_RELEASE };
    assert(curve_input(NULL, &release, NULL));
    page = NULL;

    /* Times convert from the place's wall clock to instants. */
    int64_t t;
    assert(sample_time("2026-01-01T05:00", -18000, &t) && t == 1767261600);
    assert(!sample_time("2026-01-01T05:00Z", 0, &t) && !sample_time("2026-1-1T5:00", 0, &t));

    int64_t now = wall_ms() / 1000;
    int64_t t0 = (now / HOUR) * HOUR - 12 * HOUR;
    tam_jtree *payload = marine(t0, -18000, 72, wave);
    assert(valid_payload(payload));
    apply_report(payload, now * 1000);
    assert(start == t0 && samples == 72);

    /* Turning points land within a minute of the true ones. */
    assert(event_count >= 10);
    for (size_t i = 0; i < event_count; i++) {
        double cycles = (double)(events[i].t - t0) / HOUR / 12.4167;
        double nearest = round(cycles * 2) / 2;
        assert(fabs(cycles - nearest) * 12.4167 * 60 < 1.0);
        assert(events[i].high == (fmod(nearest, 1.0) == 0));
        assert(fabs(fabs(events[i].h) - 1.5) < 0.01);
    }
    assert(fabs(height_at(t0) - 1.5) < 1e-9 && isnan(height_at(t0 - 60)));
    assert(fabs(smooth_at((double)t0 + 2 * HOUR) - wave(2)) < 1e-9);
    assert(fabs(today_range(now) - 3.0) < 0.02);
    const struct tide *next[2];
    assert(upcoming(now, next, 2) == 2 && next[0]->t > now && next[1]->t > next[0]->t);
    assert(!strcmp(trend(now), next[0]->high ? "Rising" : "Falling"));
    const char *model_icon = bar_icon(now);
    assert(!strcmp(model_icon, TIDE_LOW) || !strcmp(model_icon, TIDE_RISING) ||
        !strcmp(model_icon, TIDE_HIGH) || !strcmp(model_icon, TIDE_FALLING));
    OWNED char *model_bar = bar_text(now);
    assert(*model_bar && model_bar[strlen(model_bar) - 1] == 'm');
    const struct tide *cards[4];
    bool tomorrow;
    assert(four_tides(now, cards, &tomorrow) == 4);
    for (int i = 1; i < 4; i++) assert(cards[i]->t > cards[i - 1]->t);
    double high, low;
    chart_extrema(now - BEFORE, now - BEFORE + SPAN, &high, &low);
    assert(fabs(high - 1.5) < 0.01 && fabs(low + 1.5) < 0.01);

    /* chart_extrema() falls back to spline sampling when no turning points fall in the window. */
    size_t saved_events = event_count;
    event_count = 0;
    chart_extrema(now - BEFORE, now - BEFORE + SPAN, &high, &low);
    assert(isfinite(high) && isfinite(low) && high > 1.3 && low < -1.3);
    event_count = saved_events;

    /* four_tides() rolls over to tomorrow once today's last tide has passed. */
    int64_t last_today = 0;
    int today_ymd = local_day(now);
    for (size_t i = 0; i < event_count; i++)
        if (local_day(events[i].t) == today_ymd)
            last_today = events[i].t;
    if (last_today > 0 && local_day(last_today + 60) == today_ymd) {
        const struct tide *next_cards[4];
        bool rolled = false;
        size_t nc = four_tides(last_today + 60, next_cards, &rolled);
        assert(nc > 0 && rolled);
        assert(local_day(next_cards[0]->t) == local_day_offset(now, 1));
    }

    /* Heights: sign, the zero rule and feet. */
    place.feet = false;
    OWNED char *up = height_text(1.234, true, true), *zero = height_text(-0.04, true, true);
    OWNED char *down = height_text(-0.5, true, false), *range = height_text(-2.0, false, true);
    assert(!strcmp(up, "+1.2m") && !strcmp(zero, "0.0m") && !strcmp(down, "-0.5"));
    assert(!strcmp(range, "2.0m"));
    place.feet = true;
    OWNED char *feet = height_text(1.0, true, true);
    assert(!strcmp(feet, "+3.3ft"));
    place.feet = false;

    /* Rejected payloads: uneven arrays, gaps in time, wild offsets. */
    tam_jtree *bad = marine(t0, 0, 10, wave);
    tam_jtree_array_del_idx(key(key(bad, "hourly"), "sea_level_height_msl"), 9, 1);
    assert(!valid_payload(bad));
    tam_jtree_put(bad);
    bad = marine(t0, 0, 10, wave);
    tam_jtree_array_put_idx(key(key(bad, "hourly"), "time"), 4,
        tam_jtree_new_string("2000-01-01T00:00"));
    assert(!valid_payload(bad));
    tam_jtree_put(bad);
    bad = marine(t0, 0, 10, wave);
    tam_jtree_object_add(bad, "utc_offset_seconds", tam_jtree_new_int(90000));
    assert(!valid_payload(bad));
    tam_jtree_put(bad);
    /* An inland place is valid but has no heights; status_text() reports edge states. */
    tam_jtree *inland = marine(t0, 0, 10, nothing);
    assert(valid_payload(inland));
    place.set = true;
    apply_report(inland, now * 1000);
    assert(!strcmp(status_text(now), "No sea-level forecast here. Choose a coastal location."));
    tam_jtree_put(inland);
    /* Restore coastal payload and check out-of-range and outdated status messages. */
    apply_report(payload, (now - STALE - 600) * 1000);
    assert(strstr(status_text(now), "Tide forecast outdated (updated ") != NULL);
    assert(!strcmp(status_text(t0 - 3600), "The tide forecast does not cover now."));
    apply_report(payload, now * 1000);
    assert(!strcmp(status_text(now), ""));
    place.set = false;

    /* The private cache round-trips and is refused once readable by others. */
    OWNED char *dir = scratch();
    native_cache = tam_path_join(dir, "fred.tides");
    OWNED char *saved = tam_path_join(native_cache, CACHE_FILE);
    query = strdup("43.9,-69.9");
    save_cache();
    clear_report();
    load_cache();
    assert(report && samples == 72 && stamp == now * 1000);
    clear_report();
    free(query);
    query = strdup("1,2");
    load_cache();
    assert(!report);
    free(query);
    query = strdup("43.9,-69.9");
    assert(chmod(saved, 0644) == 0);
    load_cache();
    assert(!report);

    /* Saving repairs a loose folder and file. */
    assert(chmod(native_cache, 0755) == 0);
    apply_report(payload, now * 1000);
    save_cache();
    struct stat st;
    assert(stat(native_cache, &st) == 0 && (st.st_mode & 0777) == 0700);
    assert(stat(saved, &st) == 0 && (st.st_mode & 0777) == 0600);
    clear_report();
    load_cache();
    assert(report);
    clear_report();

    tam_jtree_put(payload);

    /* tides.json wins over weather.json; following weather drops it. */
    tides_path = tam_path_join(dir, "tides.json");
    weather_path = tam_path_join(dir, "weather.json");
    weather_cache = tam_path_join(dir, "fred.weather");
    offline = true;
    write_text(weather_path, "{\"name\":\"Portland\",\"latitude\":43.66,\"longitude\":-70.25}");
    reload_location();
    assert(place.set && !own_place && !strcmp(query, "43.66,-70.25") && !place.feet);
    write_text(tides_path, "{\"name\":\"Bath\",\"latitude\":43.9,\"longitude\":-69.8,"
        "\"unit\":\"feet\",\"region\":\"Maine\"}");
    reload_location();
    assert(own_place && place.feet && !strcmp(query, "43.9,-69.8"));
    OWNED char *title = title_text();
    assert(!strcmp(title, "Tides for Bath, Maine"));
    assert(save_place("Harpswell", 43.8, -69.98, false, "Maine"));
    assert(own_place && !place.feet && !strcmp(query, "43.8,-69.98"));
    tam_jtree *written = forecast_cache_read(AT_FDCWD, tides_path, 4096, true);
    assert(!strcmp(str(key(written, "unit")), "m") && !strcmp(str(key(written, "region")), "Maine"));
    tam_jtree_put(written);
    write_text(tides_path, "{\"name\":\"Harpswell\",\"latitude\":43.8,\"longitude\":-69.98,\"unit\":\"imperial\"}");
    reload_location();
    assert(own_place && place.feet);
    assert(follow_weather() && !own_place && !strcmp(query, "43.66,-70.25"));

    /* Without weather coordinates, the detected weather area is used. */
    assert(unlink(weather_path) == 0);
    const char *area = "{\"version\":1,\"locationQuery\":\"\",\"report\":{\"data\":{\"nearest_area\":[{"
        "\"areaName\":[{\"value\":\"Fixture Harbor\"}],\"region\":[{\"value\":\"Maine\"}],"
        "\"latitude\":\"43.900\",\"longitude\":\"-69.900\"}]}}}";
    OWNED char *area_file = tam_path_join(weather_cache, WEATHER_CACHE);
    assert(mkdir(weather_cache, 0700) == 0);
    write_text(area_file, area);
    reload_location();
    assert(place.set && !strcmp(place.name, "Fixture Harbor") && !strcmp(query, "43.9,-69.9"));
    OWNED char *area_title = title_text();
    assert(!strcmp(area_title, "Tides for Fixture Harbor, Maine"));
    /* A report for the place before the last change is not used. */
    write_text(weather_path, "{\"name\":\"Elsewhere\"}");
    reload_location();
    assert(!place.set);
    assert(unlink(area_file) == 0 && rmdir(weather_cache) == 0);
    reload_location();
    assert(!place.set && !query && !strcmp(status_text(now), "Choose Location to set a coastal place."));

    /* A timer that fires starts one other, not two (B1). */
    const bool was_offline = offline;
    offline = false;
    ONE_TIMER(minute_passed(NULL));
    ONE_TIMER(set_due(60000));
    offline = was_offline;
    set_due(-1);
    applet_timer_stop(&minute_timer);

    /* A location change cancels the request for the old place. */
    write_text(weather_path, "{\"name\":\"Portland\",\"latitude\":43.66,\"longitude\":-70.25}");
    reload_location();
    tam_loop_t *loop = atom_main_loop();
    assert(loop);
    const char *args[] = {"/usr/bin/true", NULL};
    jobs[REPORT] = forecast_start(args, 1000, 4096, false, unexpected_reply, NULL);
    assert(jobs[REPORT]);
    write_text(tides_path, "{\"name\":\"Bath\",\"latitude\":43.9,\"longitude\":-69.8}");
    reload_location();
    assert(!jobs[REPORT] && !strcmp(query, "43.9,-69.8") && !report);
    tam_loop_iterate(loop, 0);

    /* A right press runs the tam-notification-send beside it with the title "Tides" and the briefing. */
    OWNED char *bin_dir = tam_path_join(dir, "bin");
    assert(tam_fs_mkdir_p(bin_dir, 0700));
    OWNED char *fake_notice = tam_path_join(bin_dir, "tam-notification-send");
    OWNED char *notice_out = tam_path_join(dir, "notice.txt");
    OWNED char *script = format("#!/bin/sh\nprintf '%%s\\n%%s\\n' \"$1\" \"$2\" > '%s'\n", notice_out);
    assert(tam_fs_write_atomic(fake_notice, script, strlen(script), 0, 0700) == 0);
    tam_jtree *notify_payload = marine(t0, -18000, 72, wave);
    apply_report(notify_payload, now * 1000);
    tam_jtree_put(notify_payload);
    assert(setenv("TAMLINUX_BIN", bin_dir, 1) == 0);
    click(false);
    for (int i = 0; i < 200 && jobs[NOTICE]; i++)
        tam_loop_iterate(loop, 10);
    assert(!jobs[NOTICE]);
    assert(unsetenv("TAMLINUX_BIN") == 0);
    size_t length;
    OWNED char *notice_text = tam_fs_read(notice_out, 4096, &length);
    const char *begins = "Tides\nTides for Bath\nSea Level ";
    assert(notice_text && !strncmp(notice_text, begins, strlen(begins)));
    assert(strstr(notice_text, "Next High Tide ") || strstr(notice_text, "Next Low Tide "));
    assert(unlink(notice_out) == 0 && unlink(fake_notice) == 0 && rmdir(bin_dir) == 0);

    assert(unlink(tides_path) == 0 && unlink(weather_path) == 0 && unlink(saved) == 0);
    assert(rmdir(native_cache) == 0 && rmdir(dir) == 0);
    stop_tides();
    puts("tides model, cache and location checks passed");
}
