/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the calendar's model and its event helper without a display. */
#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/calendar.c"
#include <fcntl.h>

static int birth(const char *text)
{
    tam_jtree *v = text ? tam_jtree_new_string(text) : NULL;
    const int year = calendar_birth_year(v, 2026);
    tam_jtree_put(v);
    return year;
}

static int span(const char *text)
{
    tam_jtree *v = text ? tam_jtree_new_string(text) : NULL;
    const int years = calendar_life_expectancy(v);
    tam_jtree_put(v);
    return years;
}

static void settings(void)
{
    assert(birth(" 1980 ") == 1980 && birth(NULL) == 0);
    tam_jtree *v = tam_jtree_new_int(1980);
    assert(calendar_birth_year(v, 2026) == 1980);
    tam_jtree_put(v);
    const char *bad_years[] = { "2027", "1905", "80", "19801", "198a", "" };
    for (size_t i = 0; i < TAM_ARRAY_LEN(bad_years); i++)
        assert(birth(bad_years[i]) == 0);
    assert(span(NULL) == 90 && span("85") == 85);
    const char *bad_spans[] = { "0", "151", "-5", "8.5", "x" };
    for (size_t i = 0; i < TAM_ARRAY_LEN(bad_spans); i++)
        assert(span(bad_spans[i]) == 90);
    assert(calendar_year_progress(2026, 1, 1) == 0);
    const double last = calendar_year_progress(2024, 12, 31);
    assert(last > 365.0 / 366 - 1e-9 && last < 365.0 / 366 + 1e-9);
    assert(calendar_year_progress(2025, 2, 29) == 0);
    assert(calendar_life_progress(45, 90) == 0.5);
    assert(calendar_life_progress(0, 90) == 0 && calendar_life_progress(200, 90) == 0 + 1);
    tam_jtree *entry = tam_jtree_parse("{\"weekStartDay\":\"Sun\"}");
    assert(calendar_week_start(entry) == 0);
    tam_jtree_put(entry);
    entry = tam_jtree_parse("{\"weekStartDay\":\" monday \"}");
    assert(calendar_week_start(entry) == 1);
    tam_jtree_put(entry);
    entry = tam_jtree_parse("{\"weekStartDay\":8}");
    assert(calendar_week_start(entry) == 1);
    tam_jtree_put(entry);
}

static void dates(void)
{
    tam_date_t date;
    assert(calendar_day("2024-02-29", &date) && date.day == 29);
    assert(!calendar_day("2025-02-29", NULL) && !calendar_day("2026-13-01", NULL));
    assert(!calendar_day("2026-1-01", NULL) && !calendar_day(NULL, NULL));
    char key[11], text[64];
    calendar_key(date, key);
    assert(!strcmp(key, "2024-02-29"));
    calendar_long_date((tam_date_t){2026, 12, 1}, true, text, sizeof text);
    assert(!strcmp(text, "Tuesday, December 1, 2026"));
    calendar_long_date((tam_date_t){2027, 1, 3}, false, text, sizeof text);
    assert(!strcmp(text, "Sunday, January 3"));
    /* ISO weeks across the turn of the year. */
    assert(calendar_iso_week((tam_date_t){2021, 1, 1}) == 53);
    assert(calendar_iso_week((tam_date_t){2024, 12, 30}) == 1);
    assert(calendar_iso_week((tam_date_t){2026, 12, 28}) == 53);
}

static void words(void)
{
    const char *argv[4];
    assert(calendar_journal_args("2024-02-29", true, argv) && !strcmp(argv[0], "add") &&
        !strcmp(argv[1], "--date") && !strcmp(argv[2], "2024-02-29") && !argv[3]);
    assert(calendar_journal_args("2026-11-30", false, argv) && !strcmp(argv[0], "write"));
    assert(!calendar_journal_args("--date", false, argv));

    assert(calendar_meeting_url_ok("https://meet.example.com/abc-defg"));
    assert(!calendar_meeting_url_ok("javascript:alert(1)"));
    assert(!calendar_meeting_url_ok("https://a b"));
    assert(!calendar_meeting_url_ok("https://a\"b"));
    assert(!calendar_meeting_url_ok("file:///etc/passwd"));
    char long_url[2050];
    memset(long_url, 'a', 2049);
    long_url[2049] = '\0';
    memcpy(long_url, "https://", 8);
    assert(!calendar_meeting_url_ok(long_url));
    long_url[2048] = '\0';
    assert(calendar_meeting_url_ok(long_url));

    assert(calendar_time_ok("00:00") && calendar_time_ok("23:59"));
    assert(!calendar_time_ok("24:00") && !calendar_time_ok("9:00") && !calendar_time_ok("12:60"));

    char *add[CALENDAR_ADD_WORDS];
    assert(calendar_add_args("2026-12-01", "  -Standup ", false, "", "10:30", " Room 4 ", add));
    assert(!strcmp(add[0], "add") && !strcmp(add[1], "--date=2026-12-01") &&
        !strcmp(add[2], "--summary=-Standup") && !strcmp(add[3], "--start-time=09:00") &&
        !strcmp(add[4], "--end-time=10:30") && !strcmp(add[5], "--location=Room 4") && !add[6]);
    calendar_words_free(add);
    assert(calendar_add_args("2026-12-01", "Holiday", true, "bad", "bad", "", add));
    assert(!strcmp(add[3], "--all-day") && !add[4]);
    calendar_words_free(add);
    assert(!calendar_add_args("2026-12-01", "   ", false, NULL, NULL, NULL, add));
    assert(!calendar_add_args("2026-12-01", "x", false, "25:00", "10:00", NULL, add));
    assert(!calendar_add_args("2026-02-30", "x", true, NULL, NULL, NULL, add));
    char long_title[514];
    memset(long_title, 'x', 513);
    long_title[513] = '\0';
    assert(!calendar_add_args("2026-12-01", long_title, true, NULL, NULL, NULL, add));

    assert(calendar_same_path("/a/b/local.ics", "/a//./c/../b/local.ics"));
    assert(!calendar_same_path("/a/b/other.ics", "/a/b/local.ics"));
    assert(!calendar_same_path("local.ics", "local.ics") && !calendar_same_path(NULL, "/a"));
}

static void agenda(void)
{
    tam_jtree *events = tam_jtree_parse("["
        "{\"summary\":\"Standup\",\"timeStr\":\"09:00 \u2013 09:15\",\"account\":\"Work\","
        "\"dateKey\":\"2026-12-01\",\"meetingUrl\":\"https://meet.example.com/x\","
        "\"location\":\"https://meet.example.com/x\"},"
        "{\"summary\":\"Holiday\",\"allDay\":true,\"account\":\"Home\","
        "\"dateKey\":\"2026-11-30\",\"endDateKey\":\"2026-12-02\",\"location\":\"Beach\"}]");
    OWNED char *all = calendar_markdown(events, "2026-12-01", NULL);
    assert(!strcmp(all, "### Tuesday, December 1, 2026\n\n"
        "- **09:00 \u2013 09:15**: Standup ([Join](https://meet.example.com/x))\n"
        "- **All Day**: Holiday \u2014 Beach\n"));
    OWNED char *home = calendar_markdown(events, "2026-12-01", "Home");
    assert(!strcmp(home, "### Tuesday, December 1, 2026\n\n- **All Day**: Holiday \u2014 Beach\n"));
    OWNED char *none = calendar_markdown(events, "2026-12-05", NULL);
    assert(!strcmp(none, "### Saturday, December 5, 2026\n\n_No events scheduled._\n"));
    assert(!calendar_markdown(events, "bad", NULL));
    assert(calendar_event_on_day(tam_jtree_array_get_idx(events, 1), "2026-12-02"));
    assert(!calendar_event_on_day(tam_jtree_array_get_idx(events, 1), "2026-12-03"));
    tam_jtree_put(events);
}

/* Only a private events file in a private folder is read. */
static void cache_reading(void)
{
    char dir[] = "/tmp/tam-lets-calendar.XXXXXX";
    assert(mkdtemp(dir));
    OWNED char *file = format("%s/events.json", dir);
    assert(!calendar_read_cache(dir) && !calendar_read_cache(NULL));
    assert(tam_fs_write_atomic(file, "{", 1, 0, 0600) == 0);
    assert(!calendar_read_cache(dir));
    assert(tam_fs_write_atomic(file, "{\"events\":[]}", 13, 0, 0600) == 0);
    tam_jtree *doc = calendar_read_cache(dir);
    assert(doc);
    tam_jtree_put(doc);
    assert(chmod(file, 0644) == 0 && !calendar_read_cache(dir));
    assert(chmod(file, 0600) == 0 && truncate(file, 4 * 1024 * 1024 + 1) == 0);
    assert(!calendar_read_cache(dir));
    assert(unlink(file) == 0 && rmdir(dir) == 0);
}

/* Wait for the helper that start_manage ran. */
static void finish_manage(void)
{
    while (manage != NULL)
        assert(tam_loop_iterate(atom_main_loop(), 20000) >= 0);
}

/* The panel's own add and delete, with the real helper and the dock's
 * fetcher, in private folders. */
static void events_edited(void)
{
    char dir[] = "/tmp/tam-lets-manage.XXXXXX";
    assert(mkdtemp(dir));
    char cwd[4096];
    assert(getcwd(cwd, sizeof cwd));
    OWNED char *plugins = format("%s/plugins", dir);
    OWNED char *clock = format("%s/fred.clock", plugins);
    OWNED char *manage_from = format("%s/src/plugins/fred.clock/manage-event.lua", cwd);
    OWNED char *fetch_from = format("%s/../tam-twig/src/desktop/plugins/fred.clock/fetch-events.lua", cwd);
    OWNED char *manage_to = format("%s/manage-event.lua", clock);
    OWNED char *fetch_to = format("%s/fetch-events.lua", clock);
    assert(tam_fs_mkdir_p(clock, 0700));
    assert(symlink(manage_from, manage_to) == 0 && symlink(fetch_from, fetch_to) == 0);
    setenv("TAMLINUX_PLUGINS_DIR", plugins, 1);
    setenv("HOME", dir, 1);
    setenv("XDG_CONFIG_HOME", dir, 1);
    setenv("XDG_CACHE_HOME", dir, 1);
    /* Nothing may reach the desktop this test runs on. */
    setenv("TAMLINUX_BIN", dir, 1);
    unsetenv("DBUS_SESSION_BUS_ADDRESS");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_RUNTIME_DIR");

    struct agenda form = {0};
    char *words[CALENDAR_ADD_WORDS];
    assert(calendar_add_args("2026-12-28", "Panel Review", false, "16:00", "16:30", "Room 2", words));
    assert(start_manage(&form, words, "Event Added", "Panel Review"));
    calendar_words_free(words);
    finish_manage();
    OWNED char *ics = format("%s/tamlinux/clock/local.ics", dir);
    OWNED char *added = tam_fs_read(ics, 65536, NULL);
    assert(added && strstr(added, "SUMMARY:Panel Review") && strstr(added, "LOCATION:Room 2"));

    OWNED char *uid = NULL;
    const char *line = strstr(added, "\nUID:");
    assert(line);
    uid = format("--uid=%.*s", (int)strcspn(line + 5, "\r\n"), line + 5);
    char *const tail[] = { "delete", uid, NULL };
    assert(start_manage(&form, tail, "Event Deleted", "Local event removed"));
    finish_manage();
    OWNED char *removed = tam_fs_read(ics, 65536, NULL);
    assert(removed && !strstr(removed, "Panel Review"));
    free(form.message);
    calendar_stop();
    const int tmp = open("/tmp", O_RDONLY | O_DIRECTORY);
    assert(tmp >= 0 && tam_fs_remove_tree(tmp, dir + strlen("/tmp/")) == 0);
    close(tmp);
}

int main(void)
{
    settings();
    dates();
    words();
    agenda();
    cache_reading();
    events_edited();
    puts("calendar: ok");
    return 0;
}
