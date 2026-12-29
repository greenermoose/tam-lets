/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the private model and cache without a display or network. */
#undef NDEBUG
#include <assert.h>

#include "count-timers.h"
#include "../src/weather.c"

#include <sys/stat.h>

static tam_jtree *fixture(const char *text)
{
    tam_jtree *object = forecast_parse(text, strlen(text));
    assert(object);
    return object;
}

static void unexpected_reply(tam_exec_result_t *result, void *data)
{
    (void)result;
    (void)data;
    assert(!"Superseded request called back");
}

static bool probe_done;
static char *probe_stdout;

static void capture_reply(tam_exec_result_t *result, void *data)
{
    (void)data;
    assert(result && result->exit_code == 0 && !result->timed_out);
    free(probe_stdout);
    probe_stdout = strndup(result->stdout_buf ? result->stdout_buf : "", result->stdout_len);
    probe_done = true;
}

static void write_exec(const char *path, const char *body)
{
    assert(tam_fs_write_atomic(path, body, strlen(body), 0, 0700) == 0);
}

static void wait_job(tam_loop_t *loop, enum request kind)
{
    for (int i = 0; i < 200 && jobs[kind]; i++)
        tam_loop_iterate(loop, 20);
    assert(!jobs[kind]);
}

/* One character from U+E000 to U+F8FF, where the icon fonts keep theirs. */
static bool private_use(const char *text)
{
    const unsigned char *b = (const unsigned char *)text;
    const unsigned value = (b[0] & 0x0fu) << 12 | (b[1] & 0x3fu) << 6 | (b[2] & 0x3fu);
    return strlen(text) == 3 && value >= 0xe000 && value <= 0xf8ff;
}

/* The one line a helper left behind, freed by the caller. */
static char *line_of(const char *path)
{
    char text[128] = "";
    FILE *file = fopen(path, "r");
    assert(file && fgets(text, sizeof(text), file));
    fclose(file);
    return strdup(text);
}

int main(void)
{
    char day[24];
    format_day_label("2026-12-28", false, day, sizeof(day));
    assert(!strcmp(day, "Mon Dec 28"));
    format_day_label("1969-12-31", false, day, sizeof(day));
    assert(!strcmp(day, "Wed Dec 31"));
    format_day_label("2026-02-30", false, day, sizeof(day));
    assert(!strcmp(day, "2026-02-30"));
    double lat, lon;
    assert(read_coordinates("43.5 , -70", &lat, &lon) && lat == 43.5 && lon == -70);
    assert(!read_coordinates("43.5", &lat, &lon) && !read_coordinates("1,2,3", &lat, &lon));
    assert(!read_coordinates("Bath, Maine", &lat, &lon) && !read_coordinates("91,0", &lat, &lon));
    assert(zip_code("04086") && zip_code("04086-1000") && !zip_code("0408x"));
    assert(!coordinates(91, 0) && !coordinates(1, NAN) && coordinates(0, -180));
    assert(forecast_parse("{} extra", 8) == NULL);
    OWNED char *coords = coordinate_text(0.0, -72.5);
    assert(!strcmp(coords, "0,-72.5"));

    /* Bar glyphs are the stock Nerd Font icons, never plain Unicode
     * symbols that tam-atom's fonts lack. */
    assert(!strcmp(condition(3, true).day, "") && !strcmp(condition(119, false).day, ""));
    assert(!strcmp(condition(0, true).day, "") && !strcmp(condition(0, true).night, ""));
    assert(!strcmp(condition(2, true).night, "") && !strcmp(condition(95, true).day, ""));
    assert(!strcmp(condition(317, false).day, "") && !strcmp(condition(NAN, true).day, ""));
    for (int code = -1; code <= 400; code++)
        for (int meteo = 0; meteo < 2; meteo++) {
            struct condition c = condition(code, meteo);
            assert(private_use(c.day) && private_use(c.night));
        }

    /* The bar says the temperature in the chosen unit, or only its icon. */
    struct conditions rain = { .weather = condition(63, true), .temp = 5 };
    unit = 1;
    OWNED char *bar_us = bar_text(&rain);
    unit = -1;
    OWNED char *bar_metric = bar_text(&rain);
    unit = 0;
    rain.temp = NAN;
    OWNED char *bar_none = bar_text(&rain);
    assert(!strcmp(bar_us, "41°F") && !strcmp(bar_metric, "5°C") && !*bar_none);

    reports[FORECAST] = fixture("{\"utc_offset_seconds\":3600,"
        "\"hourly\":{\"time\":[\"2026-01-01T00:00\",\"2026-01-01T02:00\","
        "\"2026-01-01T01:00\",\"2026-01-03T01:00\"],"
        "\"temperature_2m\":[1,2,3,4]},"
        "\"daily\":{\"sunrise\":[\"2026-01-01T01:30\"]}}");
    assert(valid_payload(FORECAST, reports[FORECAST]));
    struct forecast_row rows[260];
    assert(hourly_rows(rows, 1767226800) == 3);
    assert(rows[0].index == 2 && !rows[0].solar && rows[1].solar == 1 && rows[2].index == 1);

    struct panel chart = {0};
    page = &chart;
    populate_panel_data(1767226800);
    assert(chart.hourly_low == 2 && chart.hourly_high == 3);
    assert(chart.hourly_count == 3 && chart.hourly[0].temp_val == 3);
    assert(chart.hourly[1].is_solar && isnan(chart.hourly[1].temp_val));
    assert(chart.hourly[2].temp_val == 2);

    tam_jtree *hourly = key(reports[FORECAST], "hourly");
    tam_jtree_object_add(hourly, "temperature_2m", tam_jtree_parse("[null,null,5]"));
    populate_panel_data(1767226800);
    assert(chart.hourly_low == 5 && chart.hourly_high == 5);
    assert(chart.hourly[0].temp_val == 5 && isnan(chart.hourly[2].temp_val));
    tam_jtree_object_add(hourly, "temperature_2m", NULL);
    populate_panel_data(1767226800);
    assert(!isfinite(chart.hourly_low));
    tam_jtree_object_add(hourly, "temperature_2m", tam_jtree_parse("[1,2,3,4]"));
    page = NULL;

    reports[REPORT] = fixture("{\"current_condition\":[{\"temp_C\":\"0\"}],"
        "\"nearest_area\":[{\"country\":[{\"value\":\"United States\"}]}]}");
    assert(imperial());
    unit = -1;
    OWNED char *metric = temperature(0);
    assert(!imperial() && !strcmp(metric, "0°C"));
    unit = 1;
    OWNED char *fahrenheit = temperature(0);
    assert(!strcmp(fahrenheit, "32°F"));

    OWNED char *dir = strdup("/tmp/tam-lets-weather.XXXXXX");
    assert(dir && mkdtemp(dir));
    native_cache = dir;
    OWNED char *saved = tam_path_join(dir, CACHE_FILE);
    location_path = tam_path_join(dir, "location.json");
    query = strdup("0,-72.5");
    offline = true;
    timestamps[REPORT] = timestamps[FORECAST] = wall_ms() - 3600000;
    assert(strstr(forecast_status(wall_ms()), "outdated"));
    save_cache();
    tam_jtree *old = reports[REPORT];
    request_finished(REPORT, NULL);
    assert(reports[REPORT] == old && failed[REPORT] && retries[REPORT] == 1);

    CLEAR(&reports[REPORT], tam_jtree_put);
    CLEAR(&reports[FORECAST], tam_jtree_put);
    timestamps[REPORT] = timestamps[FORECAST] = 0;
    load_cache(dir);
    assert(reports[REPORT] && reports[FORECAST]);
    tam_jtree *kept = tam_jtree_get(reports[REPORT]);
    assert(chmod(saved, 0644) == 0);
    CLEAR(&reports[REPORT], tam_jtree_put);
    timestamps[REPORT] = 0;
    load_cache(dir);
    assert(!reports[REPORT]);

    /* Saving repairs a loose folder and file, which then read again. */
    assert(chmod(dir, 0755) == 0);
    reports[REPORT] = kept;
    timestamps[REPORT] = wall_ms();
    save_cache();
    struct stat st;
    assert(stat(dir, &st) == 0 && (st.st_mode & 0777) == 0700);
    assert(stat(saved, &st) == 0 && (st.st_mode & 0777) == 0600);
    CLEAR(&reports[REPORT], tam_jtree_put);
    timestamps[REPORT] = 0;
    load_cache(dir);
    assert(reports[REPORT]);

    /* A timer that fires starts one other, not two (B1). Nothing is due, so
     * nothing is requested. */
    const bool was_offline = offline;
    const int64_t was_due[] = {due[REPORT], due[FORECAST]};
    offline = false;
    due[REPORT] = due[FORECAST] = tam_monotonic_ms() + 60000;
    ONE_TIMER(minute_passed(NULL));
    ONE_TIMER(due_fired(NULL));
    offline = was_offline;
    due[REPORT] = was_due[0];
    due[FORECAST] = was_due[1];
    applet_timer_stop(&due_timer);
    applet_timer_stop(&minute_timer);

    const char *location = "{\"name\":\"New city\",\"latitude\":3,\"longitude\":4}";
    assert(tam_fs_write_atomic(location_path, location, strlen(location), 0, 0600) == 0);
    tam_loop_t *loop = atom_main_loop();
    assert(loop);
    const char *args[] = {"/usr/bin/true", NULL};
    jobs[FORECAST] = forecast_start(args, 1000, 4096, false, unexpected_reply, NULL);
    assert(jobs[FORECAST]);
    reload_location();
    assert(!jobs[FORECAST]);
    tam_loop_iterate(loop, 0);
    assert(!strcmp(query, "3,4") && !reports[FORECAST] && !failed[REPORT]);
    struct conditions nothing = current();
    assert(!isfinite(nothing.temp));
    free(nothing.description);

    /* Helper resolution: reject relative TAMLINUX_BIN, resolve staged override,
     * and resolve installed system binaries when TAMLINUX_BIN is unset. */
    OWNED char *bin_dir = tam_path_join(dir, "bin");
    assert(tam_fs_mkdir_p(bin_dir, 0700));
    OWNED char *notice_log = tam_path_join(dir, "notice.log");
    OWNED char *fake_notify = tam_path_join(bin_dir, "tam-notification-send");
    OWNED char *notify_body = format(
        "#!/bin/sh\nprintf '%%s\\n' \"$1\" > '%s'\n", notice_log);
    write_exec(fake_notify, notify_body);

    setenv("TAMLINUX_BIN", "relative/bin", 1);
    assert(forecast_helper("tam-notification-send") == NULL);

    setenv("TAMLINUX_BIN", bin_dir, 1);
    OWNED char *resolved = forecast_helper("tam-notification-send");
    assert(resolved && !strcmp(resolved, fake_notify));

    unsetenv("TAMLINUX_BIN");
    OWNED char *sys_env = forecast_helper("env");
    assert(sys_env && *sys_env == '/' && access(sys_env, X_OK) == 0);

    /* Desktop-helper forecast_start() propagates args[0]'s parent directory
     * into PATH and TAMLINUX_BIN when TAMLINUX_BIN is unset. */
    OWNED char *fake_probe = tam_path_join(bin_dir, "probe-helper");
    write_exec(fake_probe, "#!/bin/sh\nprintf '%s|%s' \"$TAMLINUX_BIN\" \"$PATH\"\n");
    probe_done = false;
    const char *probe_args[] = {fake_probe, NULL};
    tam_exec_proc_t *probe_job = forecast_start(probe_args, 5000, 4096, true, capture_reply, NULL);
    assert(probe_job);
    for (int i = 0; i < 200 && !probe_done; i++)
        tam_loop_iterate(loop, 20);
    assert(probe_done && probe_stdout);
    tam_exec_finish(probe_job);
    OWNED char *expected_prefix = format("%s|%s:", bin_dir, bin_dir);
    assert(!strncmp(probe_stdout, expected_prefix, strlen(expected_prefix)));
    CLEAR(&probe_stdout, free);

    /* A right click runs tam-notification-send and guards a leading '-'. */
    setenv("TAMLINUX_BIN", bin_dir, 1);
    CLEAR(&reports[FORECAST], tam_jtree_put);
    tam_jtree_put(reports[REPORT]);
    reports[REPORT] = fixture("{\"current_condition\":[{\"temp_C\":\"10\"}]}");
    unit = 1;
    CLEAR(&place.name, free);
    place.name = strdup("Fixture City");
    click(false);
    wait_job(loop, NOTICE);
    OWNED char *recorded = line_of(notice_log);
    assert(!strcmp(recorded, "Fixture City 50°F\n"));
    CLEAR(&recorded, free);
    CLEAR(&place.name, free);
    place.name = strdup("-Bay");
    click(false);
    wait_job(loop, NOTICE);
    recorded = line_of(notice_log);
    assert(!strcmp(recorded, "Weather · -Bay 50°F\n"));
    CLEAR(&recorded, free);
    unsetenv("TAMLINUX_BIN");
    CLEAR(&reports[REPORT], tam_jtree_put);

    /* New settings switch units, clamp refreshMinutes, and change the hero, hourly precipitation units, and daily range. */
    reports[REPORT] = fixture("{\"current_condition\":[{\"temp_C\":\"10\",\"FeelsLikeC\":\"8\","
        "\"weatherCode\":\"119\",\"humidity\":\"70\",\"windspeedKmph\":\"16\",\"winddirDegree\":\"90\"}],"
        "\"nearest_area\":[{\"areaName\":[{\"value\":\"Portland\"}],\"region\":[{\"value\":\"Maine\"}],"
        "\"country\":[{\"value\":\"United States\"}],\"latitude\":\"43.66\",\"longitude\":\"-70.26\"}]}");
    reports[FORECAST] = fixture("{\"utc_offset_seconds\":0,"
        "\"current\":{\"temperature_2m\":10,\"apparent_temperature\":8,\"relative_humidity_2m\":70,"
        "\"wind_speed_10m\":16,\"wind_direction_10m\":90,\"weather_code\":3,\"is_day\":1},"
        "\"hourly\":{\"time\":[\"2026-01-01T00:00\"],\"temperature_2m\":[10],"
        "\"weather_code\":[61],\"is_day\":[1],\"precipitation_probability\":[60],\"precipitation\":[2.54]},"
        "\"daily\":{\"time\":[\"2026-01-01\"],\"weather_code\":[61],"
        "\"temperature_2m_max\":[15],\"temperature_2m_min\":[5],\"precipitation_probability_max\":[60]}}");
    CLEAR(&place.name, free);
    place.pinned = false;
    free(query);
    query = strdup("");
    assert(unlink(location_path) == 0);
    struct panel unit_panel = {0};

    tam_jtree *metric_cfg = fixture("{\"unit\":\"metric\",\"refreshMinutes\":0}");
    read_settings(metric_cfg);
    assert(unit == -1 && precip_unit == 0 && !precip_inches() && refresh_minutes == 15);
    page = &unit_panel;
    populate_panel_data(1767225600);
    assert(!strcmp(unit_panel.hero.temp_num, "10") && !strcmp(unit_panel.hero.temp_unit, "°C"));
    assert(strstr(unit_panel.hero.wind, "km/h") && !strcmp(unit_panel.hourly[0].rain_amt, "2.5mm"));
    tam_jtree_put(metric_cfg);

    tam_jtree *metric_in_cfg = fixture("{\"unit\":\"metric\",\"precipitationUnit\":\"in\"}");
    page = NULL;
    read_settings(metric_in_cfg);
    assert(unit == -1 && precip_unit == 1 && precip_inches());
    page = &unit_panel;
    populate_panel_data(1767225600);
    struct conditions cur_c = current();
    free(cur_c.description);
    OWNED char *bar_c = bar_text(&cur_c);
    assert(!strcmp(bar_c, "10°C"));
    assert(!strcmp(unit_panel.hero.temp_num, "10") && !strcmp(unit_panel.hero.temp_unit, "°C"));
    assert(strstr(unit_panel.hero.wind, "km/h") && !strcmp(unit_panel.hourly[0].rain_amt, "0.10\""));
    tam_jtree_put(metric_in_cfg);

    tam_jtree *imp_mm_cfg = fixture("{\"unit\":\"imperial\",\"precipitationUnit\":\"mm\"}");
    page = NULL;
    read_settings(imp_mm_cfg);
    assert(unit == 1 && precip_unit == -1 && !precip_inches());
    page = &unit_panel;
    populate_panel_data(1767225600);
    struct conditions cur_f = current();
    free(cur_f.description);
    OWNED char *bar_f = bar_text(&cur_f);
    assert(!strcmp(bar_f, "50°F"));
    assert(!strcmp(unit_panel.hero.temp_num, "50") && !strcmp(unit_panel.hero.temp_unit, "°F"));
    assert(strstr(unit_panel.hero.wind, "mph") && !strcmp(unit_panel.hourly[0].rain_amt, "2.5mm"));
    tam_jtree_put(imp_mm_cfg);

    tam_jtree *imp_cfg = fixture("{\"unit\":\"imperial\",\"precipitationUnit\":\"bogus\",\"refreshMinutes\":9999}");
    page = NULL;
    read_settings(imp_cfg);
    page = &unit_panel;
    assert(unit == 1 && precip_unit == 0 && precip_inches() && refresh_minutes == 1440);
    populate_panel_data(1767225600);
    assert(!strcmp(unit_panel.hero.temp_num, "50") && !strcmp(unit_panel.hero.temp_unit, "°F"));
    assert(strstr(unit_panel.hero.wind, "mph") && !strcmp(unit_panel.hourly[0].rain_amt, "0.10\""));
    tam_jtree_put(imp_cfg);
    page = NULL;
    read_settings(NULL);
    assert(unit == 0 && precip_unit == 0 && refresh_minutes == 15);

    /* Stock cache fallback loads when native cache is absent. */
    OWNED char *stock_dir = tam_path_join(dir, "stock");
    assert(tam_fs_mkdir_p(stock_dir, 0700));
    stock_cache = stock_dir;
    assert(unlink(saved) == 0);
    timestamps[REPORT] = timestamps[FORECAST] = wall_ms();
    free(query);
    query = strdup("10,20");
    native_cache = stock_dir;
    save_cache();
    native_cache = dir;
    const char *stock_loc = "{\"name\":\"Fallback City\",\"latitude\":10,\"longitude\":20}";
    assert(tam_fs_write_atomic(location_path, stock_loc, strlen(stock_loc), 0, 0600) == 0);
    free(query);
    query = strdup("0,0");
    reload_location();
    assert(!strcmp(query, "10,20") && reports[REPORT] && reports[FORECAST]);

    OWNED char *stock_saved = tam_path_join(stock_dir, CACHE_FILE);
    assert(unlink(location_path) == 0 && unlink(stock_saved) == 0 && rmdir(stock_dir) == 0);
    assert(unlink(notice_log) == 0 && unlink(fake_notify) == 0 && unlink(fake_probe) == 0 && rmdir(bin_dir) == 0);
    assert(rmdir(dir) == 0);
    native_cache = NULL;
    stock_cache = NULL;
    stop_weather();
    puts("weather model, cache, helper and location checks passed");
}
