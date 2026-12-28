/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the monitor applet's model and the programs it starts, without a
 * display. The programs are counted or recorded, never run. */
#undef NDEBUG
#define tam_exec_start test_exec_start
#define tam_spawn_detached test_spawn_detached
#include "../src/monitor.c"

#include <assert.h>
#include <fcntl.h>
#include <sys/stat.h>

static int starts;
static char started[8192];

tam_exec_proc_t *test_exec_start(struct tam_loop *loop, const char *const argv[],
    const tam_exec_opts_t *opts, tam_exec_done_fn done, void *data) {
    (void)loop;
    (void)opts;
    (void)done;
    starts++;
    started[0] = '\0';
    for (size_t i = 0; argv[i] != NULL; i++) {
        strncat(started, argv[i], sizeof started - strlen(started) - 2);
        strcat(started, "\n");
    }
    (void)data;
    return NULL;
}

int test_spawn_detached(const char *const argv[]) {
    (void)argv;
    starts++;
    return 0;
}

static void executable(const char *path) {
    assert(tam_fs_write_atomic(path, "#!/bin/sh\nexit 0\n", 17, 0, 0755) == 0);
    assert(chmod(path, 0755) == 0);
}

static void state_and_alignment(void) {
    const char *json =
        "{\"displays\":["
        "{\"name\":\"HDMI-A-1\",\"width\":1920,\"height\":1080,\"x\":3584,\"y\":72,"
        "\"scale\":1.0,\"enabled\":true},"
        "{\"name\":\"DP-2\",\"width\":1920,\"height\":1080,\"x\":0,\"y\":288,"
        "\"scale\":1.25,\"enabled\":true},"
        "{\"name\":\"DP-1\",\"width\":2560,\"height\":1440,\"x\":1536,\"y\":0,"
        "\"scale\":1.25,\"enabled\":true,\"focused\":true,\"brightness\":71}]}";
    read_state(json, strlen(json));
    assert(live_count == 3);
    assert(strcmp(live_mons[0].name, "DP-2") == 0);
    assert(strcmp(live_mons[1].name, "DP-1") == 0);
    assert(strcmp(live_mons[2].name, "HDMI-A-1") == 0);
    assert(live_mons[1].focused && live_mons[1].brightness == 71);
    read_state("{}", 2);
    assert(live_count == 3);

    monitor_positions(live_mons, live_count, ALIGN_BOTTOM);
    assert(live_mons[0].x == 0 && live_mons[0].y == 288);
    assert(live_mons[1].x == 1536 && live_mons[1].y == 0);
    assert(live_mons[2].x == 3584 && live_mons[2].y == 72);

    OWNED char *out = monitor_layout_json(live_mons, live_count);
    assert(strstr(out, "\"DP-2\"") && strstr(out, "\"DP-1\"") &&
        strstr(out, "\"HDMI-A-1\""));

    OWNED char *none = monitor_identify(NULL, 0);
    OWNED char *one = monitor_identify(live_mons, 1);
    OWNED char *three = monitor_identify(live_mons, 3);
    assert(!strcmp(none, "No connected displays to identify."));
    assert(!strcmp(one, "Displays: Single = DP-2"));
    assert(!strcmp(three,
        "Displays: Left = DP-2  |  Center = DP-1  |  Right = HDMI-A-1"));
}

static void profiles_and_text_size(void) {
    const char *p = "{\"profiles\":[{\"id\":\"user:Default\",\"name\":\"Default\"}]}";
    selected_profile = 5;
    read_profiles(p, strlen(p));
    assert(profile_count == 1 && selected_profile == 0);
    assert(strcmp(profiles[0].id, "user:Default") == 0);
    assert(monitor_text_size("text size: 12 px\ngtk text-scaling-factor: 1.0\n") == 12);
    assert(monitor_text_size("garbage") == -1);
}

static void start_everything(void) {
    char name[] = "DP-9";
    starts = 0;
    refresh_all();
    set_text_size(14);
    set_brightness(name, 40);
    run_dpms(name, false);
    reset_mon_cb(NULL, name);
    run_layout_cmd("preview", NULL, "{}");
    identify_cb(NULL, NULL);
}

static void programs(void) {
    char tmp[] = "/tmp/tam-lets-monitor-XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    OWNED char *plugins = format("%s/fred.monitor", tmp);
    assert(tam_fs_mkdir_p(plugins, 0755));
    static const char *const helpers[] = {
        "fred.monitor/fred-monitor-state", "fred.monitor/fred-monitor-layout",
        "fred.monitor/fred-monitor-reset", "tam-display-text-size",
        "tam-notification-send", "tam-pane"
    };
    for (size_t i = 0; i < TAM_ARRAY_LEN(helpers); i++) {
        OWNED char *path = format("%s/%s", tmp, helpers[i]);
        executable(path);
    }
    setenv("TAMLINUX_PLUGINS_DIR", tmp, 1);
    setenv("TAMLINUX_BIN", tmp, 1);
    setenv("TAMLINUX_COMPOSITOR_COMMANDS", tmp, 1);
    /* A live session exports its own compositor, which would win. */
    unsetenv("TAM_PANE_BIN");

    /* Power goes to the compositor the dock would use, in a closed
     * environment that names the host commands. */
    run_dpms("DP-2", false);
    OWNED char *tail = format("\n%s/tam-pane\nmsg\ndispatch\ndpms\noff\nDP-2\n", tmp);
    assert(strlen(started) > strlen(tail) &&
        !strcmp(started + strlen(started) - strlen(tail), tail));
    OWNED char *commands = format("TAMLINUX_COMPOSITOR_COMMANDS=%s\n", tmp);
    assert(strstr(started, commands) != NULL);
    assert(strstr(started, "TAMLINUX_COMPOSITOR_LIVE_ACTIONS=1\n") != NULL);

    /* Three polls and one program for each of the six actions. */
    start_everything();
    assert(starts == 9);

    OWNED char *fixture = format("%s/state.json", tmp);
    const char *state = "{\"displays\":[{\"name\":\"DP-9\",\"width\":800,"
        "\"height\":600,\"scale\":1.0,\"enabled\":true,\"brightness\":55}]}";
    assert(tam_fs_write_atomic(fixture, state, strlen(state), 0, 0600) == 0);
    setenv("TAMLINUX_MONITOR_OFFLINE", "1", 1);
    setenv("TAMLINUX_MONITOR_FIXTURE", fixture, 1);
    start_everything();
    assert(starts == 0);
    assert(live_count == 1 && !strcmp(live_mons[0].name, "DP-9"));
    assert(live_mons[0].brightness == 40);

    unsetenv("TAMLINUX_MONITOR_OFFLINE");
    unsetenv("TAMLINUX_MONITOR_FIXTURE");
    unsetenv("TAMLINUX_PLUGINS_DIR");
    unsetenv("TAMLINUX_BIN");
    unsetenv("TAMLINUX_COMPOSITOR_COMMANDS");
    const int root = open("/tmp", O_DIRECTORY | O_CLOEXEC);
    assert(root >= 0 && tam_fs_remove_tree(root, tmp + strlen("/tmp/")) == 0);
    close(root);
}

int main(void) {
    state_and_alignment();
    profiles_and_text_size();
    programs();
    puts("monitor: ok");
    return 0;
}
