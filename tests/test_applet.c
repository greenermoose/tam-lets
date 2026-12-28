/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tam-lets on its end of the connection, with this test in the dock's place.
 * No display is needed: an applet connects to it for its first panel.
 *
 *   test_applet tam-lets */
#undef NDEBUG
#include <assert.h>

#include "applet.h"
#include "text.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *program;

struct started {
    pid_t pid;
    int fd;
    char text[4096];
    size_t length;
};

/* An applet that saves: refresh counts up in its settings. */
static int counted;

static void probe_settings(tam_jtree *entry) {
    counted = tam_jtree_get_int(tam_jtree_object_get(entry, "count"));
}

static void probe_item(void) {
    char text[16];
    snprintf(text, sizeof text, "%d", counted);
    applet_item("", text, "normal", true);
}

static void probe_saved(bool ok) {
    applet_item("", ok ? "saved" : "refused", "normal", true);
}

static void probe_refresh(const char *name) {
    (void)name;
    tam_jtree *values = tam_jtree_new_object();
    tam_jtree_object_add(values, "count", tam_jtree_new_int(counted + 1));
    assert(applet_save(values));
    tam_jtree_put(values);
}

static void probe_stop(void) {
}

static const struct applet probe = {
    .name = "probe",
    .process = "tam-probe",
    .id = "test.probe",
    .actions = "refresh",
    .settings = probe_settings,
    .saved = probe_saved,
    .start = probe_item,
    .stop = probe_stop,
    .action = probe_refresh,
};

/* Start one of the program's applets, or the one above without a name. */
static struct started start(const char *applet) {
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(pair[1], STDIN_FILENO);
        if (applet == NULL) {
            close(pair[0]);
            close(pair[1]);
            _exit(applet_run(&probe, STDIN_FILENO));
        }
        execl(program, program, applet, (char *)NULL);
        _exit(127);
    }
    assert(pid > 0);
    close(pair[1]);
    return (struct started){.pid = pid, .fd = pair[0]};
}

static void say(struct started *applet, const char *line) {
    assert(write(applet->fd, line, strlen(line)) == (ssize_t)strlen(line));
}

/* Read until line has arrived. False when the applet ends first. */
static bool hear(struct started *applet, const char *line) {
    for (;;) {
        applet->text[applet->length] = '\0';
        if (strstr(applet->text, line) != NULL) {
            return true;
        }
        struct pollfd ready = {.fd = applet->fd, .events = POLLIN};
        assert(poll(&ready, 1, 10000) == 1);
        const ssize_t n = read(applet->fd, applet->text + applet->length,
            sizeof applet->text - 1 - applet->length);
        if (n <= 0) {
            return false;
        }
        applet->length += (size_t)n;
    }
}

static int ended(struct started *applet) {
    int status;
    close(applet->fd);
    assert(waitpid(applet->pid, &status, 0) == applet->pid && WIFEXITED(status));
    return WEXITSTATUS(status);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    program = argv[1];
    char home[] = "/tmp/tam-lets-applet.XXXXXX";
    assert(mkdtemp(home) != NULL && setenv("HOME", home, 1) == 0);
    unsetenv("XDG_STATE_HOME");
    unsetenv("XDG_CACHE_HOME");
    setenv("TAMLINUX_TIDES_OFFLINE", "1", 1);
    setenv("TAMLINUX_WEATHER_OFFLINE", "1", 1);
    setenv("WAYLAND_DISPLAY", "no-such-display", 1);

    struct started tides = start("tides");
    say(&tides, "hello\tversion=1\tid=fred.tides\n");
    assert(hear(&tides, "ready\tversion=1\tactions=\n"));
    assert(hear(&tides, "\tstyle=normal\tshown=1\n"));
    char path[64], name[32] = "";
    snprintf(path, sizeof path, "/proc/%d/comm", (int)tides.pid);
    FILE *comm = fopen(path, "r");
    assert(comm != NULL && fgets(name, sizeof name, comm) != NULL);
    fclose(comm);
    assert(strcmp(name, "tam-tides\n") == 0);
    /* Without a display the panel is refused, and the applet goes on. */
    say(&tides, "open\toutput=X\tedge=top\tbar=34\tgap=0\tserial=7\thover=0\tback=0\n");
    assert(hear(&tides, "panel\tserial=7\tstate=closed\n"));
    say(&tides, "later-message\tanything=1\nclick\tbutton=middle\n");
    assert(hear(&tides, "done\n"));
    assert(ended(&tides) == 0);

    /* Settings come with hello and when they change; only the dock saves. */
    struct started saver = start(NULL);
    say(&saver, "hello\tversion=1\tid=test.probe\tsettings={\"count\":4}\n");
    assert(hear(&saver, "ready\tversion=1\tactions=refresh\n"));
    assert(hear(&saver, "\ttext=4\t"));
    say(&saver, "action\tname=refresh\n");
    assert(hear(&saver, "save\tjson={\"count\":5}\n"));
    say(&saver, "settings\tjson={\"count\":5}\nsaved\tok=1\n");
    assert(hear(&saver, "\ttext=saved\t"));
    say(&saver, "action\tname=refresh\n");
    assert(hear(&saver, "save\tjson={\"count\":6}\n"));
    say(&saver, "saved\tok=0\n");
    assert(hear(&saver, "\ttext=refused\t"));
    assert(ended(&saver) == 0);

    /* Weather, with settings and without. */
    struct started weather = start("weather");
    say(&weather, "hello\tversion=1\tid=fred.weather\tsettings={\"unit\":\"metric\"}\n");
    assert(hear(&weather, "ready\tversion=1\tactions=refresh\n"));
    assert(hear(&weather, "\tstyle=normal\tshown=1\n"));
    say(&weather, "settings\tjson={}\nsettings\tjson=nonsense\naction\tname=refresh\n");
    assert(hear(&weather, "done\n"));
    assert(ended(&weather) == 0);

    /* A dock with another version, and one that breaks the rules. */
    struct started other = start("tides");
    say(&other, "hello\tversion=2\tid=fred.tides\n");
    assert(!hear(&other, "ready"));
    assert(ended(&other) == 1);
    other = start("tides");
    say(&other, "hello\tversion=1\tid=fred.tides\n\x01\n");
    assert(!hear(&other, "state="));
    assert(ended(&other) == 1);
    other = start("no-such-applet");
    assert(!hear(&other, "ready"));
    assert(ended(&other) == 2);

    OWNED char *clean = format("rm -r '%s'", home);
    assert(system(clean) == 0);
    puts("applet connection checks passed");
}
