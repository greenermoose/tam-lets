/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tam-lets NAME runs one applet for tam-dock. All applets share this program
 * file; each runs in a process of its own. */
#include "applet.h"

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <tam.h>

static const struct applet *const applets[] = {&agents_applet, &calendar_applet,
    &monitor_applet, &sysinfo_applet, &tides_applet, &weather_applet};

static int usage(FILE *out) {
    fputs("usage: tam-lets APPLET | --version | --help\n"
        "tam-dock starts each applet in its layout. Applets:\n", out);
    for (size_t i = 0; i < TAM_ARRAY_LEN(applets); i++) {
        fprintf(out, "  %-10s %s\n", applets[i]->name, applets[i]->id);
    }
    return out == stdout ? 0 : 2;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        return usage(stderr);
    }
    if (strcmp(argv[1], "--version") == 0) {
        puts("tam-lets " LETS_VERSION);
        return 0;
    }
    if (strcmp(argv[1], "--help") == 0) {
        return usage(stdout);
    }
    const struct applet *applet = NULL;
    for (size_t i = 0; i < TAM_ARRAY_LEN(applets); i++) {
        if (strcmp(argv[1], applets[i]->name) == 0) {
            applet = applets[i];
        }
    }
    if (applet == NULL) {
        return usage(stderr);
    }
    /* The dock gives the connection as standard input. */
    int type = 0;
    socklen_t size = sizeof type;
    if (getsockopt(STDIN_FILENO, SOL_SOCKET, SO_TYPE, &type, &size) != 0 ||
        type != SOCK_STREAM) {
        fputs("tam-lets: tam-dock starts the applets; add one to its layout\n", stderr);
        return 2;
    }
    return applet_run(applet, STDIN_FILENO);
}
