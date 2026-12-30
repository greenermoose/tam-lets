/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What an applet gives, and the frame that connects it to tam-dock
 * (arch/connection.md). */
#ifndef LETS_APPLET_H
#define LETS_APPLET_H

#include <atom/atom.h>
#include <stdbool.h>
#include <tam.h>
#include <tam_jtree.h>

struct applet {
    const char *name;     /* on the command line, such as "tides" */
    const char *process;  /* in a process list; at most 15 bytes */
    const char *id;       /* the widget in the dock's layout */
    const char *actions;  /* calls it accepts, separated by commas */
    int width;            /* least panel width, logical */
    /* Draw the panel as the dock draws a popup: a card to its edges. */
    bool popup_look;

    /* The applet's entry in the dock's settings.json, borrowed: once before
     * start, and again when it changes. NULL when it has no settings. */
    void (*settings)(tam_jtree *entry);
    /* What became of applet_save. NULL when the applet never saves. */
    void (*saved)(bool ok);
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

extern const struct applet agents_applet, calendar_applet, sysinfo_applet,
    monitor_applet, tides_applet, weather_applet;

/* Say how the bar shows this applet. style is "normal" or "alert". */
void applet_item(const char *icon, const char *text, const char *style,
    bool shown);
/* Same as applet_item, with an optional "#rrggbb" foreground colour. */
void applet_item_colored(const char *icon, const char *text, const char *style,
    bool shown, const char *color);
/* Same as applet_item, with an optional tide-cycle phase 0..999 (or -1). */
void applet_item_phase(const char *icon, const char *text, const char *style,
    bool shown, int phase);
/* Ask the dock to replace these keys of the applet's entry in settings.json,
 * which only the dock writes. values is borrowed. False when nothing was
 * sent; otherwise settings and saved follow. */
bool applet_save(tam_jtree *values);
/* Tell the dock that a file it reads has changed. */
void applet_changed(void);
/* Close the panel as Escape does. */
void applet_panel_close(void);
/* Add the standard panel header with the close X (and "Back to System"
 * when opened from Settings). Returns the expandable slot for the applet's
 * own header title or controls. */
atom_widget *applet_panel_header(atom_widget *parent);
/* A button that calls cb with data, or NULL. */
atom_widget *applet_button(atom_widget *parent, const char *text, atom_cb cb,
    void *data);
/* Call fn ms from now, instead of what *timer waits for. *timer is 0
 * when nothing waits. fn may set the same timer again; the timer repeats when
 * fn returns true instead. */
static inline void applet_timer_stop(int *timer) {
    tam_loop_timer_cancel(atom_main_loop(), *timer);
    *timer = 0;
}

static inline void applet_timer_set(int *timer, uint64_t ms,
    tam_loop_timer_fn fn) {
    applet_timer_stop(timer);
    const int id = tam_loop_timer(atom_main_loop(), ms, fn, NULL);
    *timer = id > 0 ? id : 0;
}

/* Run until the dock closes the connection on descriptor fd. Returns the
 * exit status. */
int applet_run(const struct applet *applet, int fd);

#endif
