/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What an applet gives, and the frame that connects it to tam-dock
 * (arch/connection.md). */
#ifndef LETS_APPLET_H
#define LETS_APPLET_H

#include <atom/atom.h>
#include <stdbool.h>

struct applet {
    const char *name;     /* on the command line, such as "tides" */
    const char *process;  /* in a process list; at most 15 bytes */
    const char *id;       /* the widget in the dock's layout */
    const char *actions;  /* calls it accepts, separated by commas */
    int width;            /* least panel width, logical */

    /* Begin and end the work that runs without a panel. start sends the
     * first item. */
    void (*start)(void);
    void (*stop)(void);
    /* Build the panel in parent. It goes when parent is deleted. */
    bool (*panel)(atom_widget *parent);
    /* The middle or right button on the bar item. NULL when it does nothing. */
    void (*click)(bool middle);
    /* One of the calls in actions. */
    void (*action)(const char *name);
};

extern const struct applet tides_applet;

/* Say how the bar shows this applet. style is "normal" or "alert". */
void applet_item(const char *icon, const char *text, const char *style,
    bool shown);
/* Run until the dock closes the connection on descriptor fd. Returns the
 * exit status. */
int applet_run(const struct applet *applet, int fd);

#endif
