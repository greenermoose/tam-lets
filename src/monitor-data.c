/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "monitor.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <tam.h>

int monitor_compare(const void *a, const void *b) {
    const struct mon_display *ma = a, *mb = b;
    if (ma->x != mb->x) {
        return ma->x < mb->x ? -1 : 1;
    }
    return strcmp(ma->name, mb->name);
}

static int logical_w(const struct mon_display *m) {
    double sc = m->scale > 0.1 ? m->scale : 1.0;
    int w = (m->transform & 1) ? m->height : m->width;
    return (int)llround((double)w / sc);
}

static int logical_h(const struct mon_display *m) {
    double sc = m->scale > 0.1 ? m->scale : 1.0;
    int h = (m->transform & 1) ? m->width : m->height;
    return (int)llround((double)h / sc);
}

void monitor_positions(struct mon_display *mons, size_t n, enum mon_align align) {
    int max_h = 0;
    for (size_t i = 0; i < n; i++) {
        if (mons[i].enabled && logical_h(&mons[i]) > max_h) {
            max_h = logical_h(&mons[i]);
        }
    }
    int x = 0;
    for (size_t i = 0; i < n; i++) {
        if (!mons[i].enabled) {
            continue;
        }
        int lh = logical_h(&mons[i]);
        mons[i].x = x;
        mons[i].y = align == ALIGN_TOP ? 0 :
            align == ALIGN_CENTER ? (max_h - lh) / 2 : max_h - lh;
        x += logical_w(&mons[i]);
    }
}

char *monitor_layout_json(const struct mon_display *mons, size_t n) {
    tam_jtree *arr = tam_jtree_new_array();
    for (size_t i = 0; i < n; i++) {
        tam_jtree *o = tam_jtree_new_object();
        tam_jtree_object_add(o, "name", tam_jtree_new_string(mons[i].name));
        tam_jtree_object_add(o, "enabled", tam_jtree_new_boolean(mons[i].enabled));
        tam_jtree_object_add(o, "width", tam_jtree_new_int(mons[i].width));
        tam_jtree_object_add(o, "height", tam_jtree_new_int(mons[i].height));
        tam_jtree_object_add(o, "refreshRate", tam_jtree_new_double(mons[i].refresh_rate));
        tam_jtree_object_add(o, "x", tam_jtree_new_int(mons[i].x));
        tam_jtree_object_add(o, "y", tam_jtree_new_int(mons[i].y));
        tam_jtree_object_add(o, "scale", tam_jtree_new_double(mons[i].scale));
        tam_jtree_object_add(o, "transform", tam_jtree_new_int(mons[i].transform));
        tam_jtree_array_add(arr, o);
    }
    const char *s = tam_jtree_format(arr, TAM_JTREE_COMPACT);
    char *out = strdup(s != NULL ? s : "[]");
    tam_jtree_put(arr);
    return out;
}

static void copy(char *to, size_t size, const char *from) {
    snprintf(to, size, "%s", from);
}

bool monitor_parse_state(const char *raw, size_t len,
    struct mon_display mons[MON_MAX], size_t *count) {
    tam_jtree *doc = tam_jtree_parse_strict(raw, len, TAM_JTREE_OBJECT);
    if (doc == NULL) {
        return false;
    }
    tam_jtree *arr = tam_jtree_object_get(doc, "displays");
    if (!tam_jtree_is_type(arr, TAM_JTREE_ARRAY)) {
        tam_jtree_put(doc);
        return false;
    }
    size_t n = tam_jtree_array_length(arr);
    size_t used = 0;
    for (size_t i = 0; i < n && used < MON_MAX; i++) {
        tam_jtree *d = tam_jtree_array_get_idx(arr, i);
        if (!tam_jtree_is_type(d, TAM_JTREE_OBJECT)) {
            continue;
        }
        const char *name = tam_jtree_str(d, "name", "");
        if (*name == '\0') {
            continue;
        }
        struct mon_display m;
        memset(&m, 0, sizeof m);
        copy(m.name, sizeof m.name, name);
        copy(m.description, sizeof m.description, tam_jtree_str(d, "description", name));
        copy(m.workspace, sizeof m.workspace, tam_jtree_str(d, "workspace", "1"));
        m.width = (int)tam_jtree_num(d, "width", 1920);
        m.height = (int)tam_jtree_num(d, "height", 1080);
        m.refresh_rate = tam_jtree_num(d, "refreshRate", 60.0);
        m.x = (int)tam_jtree_num(d, "x", 0);
        m.y = (int)tam_jtree_num(d, "y", 0);
        m.scale = tam_jtree_num(d, "scale", 1.0);
        if (m.scale <= 0.1) {
            m.scale = 1.0;
        }
        m.transform = (int)tam_jtree_num(d, "transform", 0);
        m.enabled = tam_jtree_get_boolean(tam_jtree_object_get(d, "enabled"));
        m.focused = tam_jtree_get_boolean(tam_jtree_object_get(d, "focused"));
        m.dpms = tam_jtree_get_boolean(tam_jtree_object_get(d, "dpmsStatus"));
        m.vrr = tam_jtree_get_boolean(tam_jtree_object_get(d, "vrr"));
        m.brightness_avail = tam_jtree_get_boolean(tam_jtree_object_get(d, "brightnessAvailable"));
        m.brightness = (int)tam_jtree_num(d, "brightness", 100);
        mons[used++] = m;
    }
    if (used > 1) {
        qsort(mons, used, sizeof mons[0], monitor_compare);
    }
    *count = used;
    tam_jtree_put(doc);
    return true;
}

bool monitor_parse_profiles(const char *raw, size_t len,
    struct mon_profile profiles[MON_MAX_PROFILES], size_t *count) {
    tam_jtree *doc = tam_jtree_parse_strict(raw, len, TAM_JTREE_OBJECT);
    if (doc == NULL) {
        return false;
    }
    tam_jtree *arr = tam_jtree_object_get(doc, "profiles");
    size_t used = 0;
    if (tam_jtree_is_type(arr, TAM_JTREE_ARRAY)) {
        size_t n = tam_jtree_array_length(arr);
        for (size_t i = 0; i < n && used < MON_MAX_PROFILES; i++) {
            tam_jtree *p = tam_jtree_array_get_idx(arr, i);
            const char *id = tam_jtree_str(p, "id", "");
            const char *name = tam_jtree_str(p, "name", id);
            if (*id == '\0') {
                continue;
            }
            copy(profiles[used].id, sizeof profiles[0].id, id);
            copy(profiles[used].name, sizeof profiles[0].name, name);
            used++;
        }
    }
    *count = used;
    tam_jtree_put(doc);
    return true;
}

int monitor_text_size(const char *raw) {
    const char *p = raw != NULL ? strstr(raw, "text size:") : NULL;
    int px = 0;
    if (p != NULL && sscanf(p, "text size: %d", &px) == 1 &&
        px >= MON_TEXT_MIN && px <= MON_TEXT_MAX) {
        return px;
    }
    return -1;
}

char *monitor_identify(const struct mon_display *mons, size_t n) {
    if (mons == NULL || n == 0) {
        return strdup("No connected displays to identify.");
    }
    tam_str_t msg = tam_str_new("Displays: ");
    for (size_t i = 0; i < n; i++) {
        const char *pos = n == 1 ? "Single" :
            i == 0 ? "Left" : i + 1 == n ? "Right" : "Center";
        msg = tam_str_cat_printf(msg, "%s%s = %s", i ? "  |  " : "", pos, mons[i].name);
    }
    char *out = msg != NULL ? strdup(msg) : NULL;
    tam_str_free(msg);
    return out;
}
