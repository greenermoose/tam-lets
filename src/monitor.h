/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The monitor applet's model: displays, saved layouts and the words for its
 * helpers. monitor.c runs them and draws the panel. */
#ifndef LETS_MONITOR_H
#define LETS_MONITOR_H

#include <stdbool.h>
#include <stddef.h>

enum {
    MON_MAX = 16,
    MON_MAX_PROFILES = 24,
    MON_OUTPUT_LIMIT = 262144,
    MON_TEXT_MIN = 9,
    MON_TEXT_MAX = 18
};

enum mon_align { ALIGN_BOTTOM = 0, ALIGN_CENTER = 1, ALIGN_TOP = 2 };

struct mon_display {
    char name[64];
    char description[160];
    char workspace[32];
    int width, height;
    double refresh_rate;
    int x, y;
    double scale;
    int transform;
    bool enabled;
    bool focused;
    bool dpms;
    bool vrr;
    bool brightness_avail;
    int brightness;
};

struct mon_profile {
    char id[64];
    char name[64];
};

/* Left to right, then by name. */
int monitor_compare(const void *a, const void *b);
/* Set the enabled displays side by side, in their order. */
void monitor_positions(struct mon_display *mons, size_t n, enum mon_align align);
/* The layout as the layout helper reads it. NULL only when memory runs out;
 * the caller frees. */
char *monitor_layout_json(const struct mon_display *mons, size_t n);
/* fred-monitor-state's answer, sorted. False leaves mons and n unchanged. */
bool monitor_parse_state(const char *raw, size_t len,
    struct mon_display mons[MON_MAX], size_t *n);
/* fred-monitor-layout's profile list. False leaves them unchanged. */
bool monitor_parse_profiles(const char *raw, size_t len,
    struct mon_profile profiles[MON_MAX_PROFILES], size_t *n);
/* The size tam-display-text-size printed, or -1. */
int monitor_text_size(const char *raw);
/* What Identify says. The caller frees. */
char *monitor_identify(const struct mon_display *mons, size_t n);

#endif
